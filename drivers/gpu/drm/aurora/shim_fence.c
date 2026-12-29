// SPDX-License-Identifier: GPL-2.0-only
/* Output fences, timelines, backlogs and progress fences. */

#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/hrtimer.h>
#include <linux/irq_work.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/llist.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/sched/topology.h>
#include <uapi/linux/sched/types.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <drm/drm_syncobj.h>

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
#include <kunit/test.h>
#endif

#include "shim_internal.h"

bool aurora_shim_fence_is_signaled(struct dma_fence *fence)
{
	if (!fence || !dma_fence_is_signaled(fence))
		return false;
	/* Pair with setting SIGNALED_BIT before the caller reads fence->error. */
	smp_rmb();
	return true;
}

#define AURORA_OUT_CHILDREN 8

struct aurora_out {
	/* First: dma_fence_free() frees the whole object. */
	struct dma_fence base;
	spinlock_t lock;
	/* Children not ended yet, plus the arming guard. */
	atomic_t pending;
	struct dma_fence *children[AURORA_OUT_CHILDREN];
	struct aurora_out_cb {
		struct dma_fence_cb cb;
		struct aurora_out *out;
	} cbs[AURORA_OUT_CHILDREN];
	struct irq_work work;
	struct llist_node ready;
	bool kept;
	bool resolved;
	bool exported;
	bool compute_only;
	bool waited;
	bool compute_waited;
	u32 published_vm;
	u64 backlog;
	u8 backlog_lanes;
	u64 backlog_seq;
	struct dma_fence published;
};

static atomic_t aurora_out_waiters = ATOMIC_INIT(0);
static atomic64_t aurora_out_waits = ATOMIC64_INIT(0);
atomic_t aurora_out_compute_waiters = ATOMIC_INIT(0);
atomic64_t aurora_out_compute_waits = ATOMIC64_INIT(0);
static DEFINE_PER_CPU(int, aurora_out_chaining);

static const struct dma_fence_ops aurora_out_ops;
/* The ready list of the completion pass running on this CPU, if any. */
static DEFINE_PER_CPU(struct llist_head *, aurora_out_active);
/* Output fences one completion pass completes itself; more go to irq_work. */
#define AURORA_OUT_BATCH 64
/* base.error while no child reported one (stock's scope keeps it so). */
#define AURORA_OUT_NO_ERROR 1

static const char *aurora_out_driver_name(struct dma_fence *fence)
{
	return "aurora-agx";
}

static const char *aurora_out_timeline_name(struct dma_fence *fence)
{
	return "aurora-kick";
}

static bool aurora_out_signaled(struct dma_fence *fence)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);

	if (atomic_read_acquire(&out->pending))
		return false;
	cmpxchg(&fence->error, AURORA_OUT_NO_ERROR, 0);
	return true;
}

static void aurora_out_unwait_locked(struct aurora_out *out)
{
	if (out->waited) {
		out->waited = false;
		atomic_dec(&aurora_out_waiters);
	}
	if (out->compute_waited) {
		out->compute_waited = false;
		atomic_dec(&aurora_out_compute_waiters);
	}
}

static bool aurora_out_enable_signaling(struct dma_fence *fence)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);

	/* The children's callbacks went in with the fence. */
	if (aurora_out_signaled(fence))
		return false;
	if (out->exported && !__this_cpu_read(aurora_out_chaining) &&
	    !out->waited) {
		out->waited = true;
		atomic_inc(&aurora_out_waiters);
		atomic64_inc(&aurora_out_waits);
		/* A presentation fence can be armed on every redraw. */
		if (out->compute_only) {
			out->compute_waited = true;
			atomic_inc(&aurora_out_compute_waiters);
			atomic64_inc(&aurora_out_compute_waits);
			/*
			 * Pair with aurora_shim_clpc_poke_effort(). Publish
			 * the counters before reading aurora_m5_below_full.
			 */
			smp_mb();
			aurora_clpc_boost_for_waiter();
		}
	}
	return true;
}

static void aurora_out_release(struct dma_fence *fence)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&out->lock, flags);
	aurora_out_unwait_locked(out);
	spin_unlock_irqrestore(&out->lock, flags);

	for (i = 0; i < ARRAY_SIZE(out->children); i++)
		dma_fence_put(out->children[i]);
	dma_fence_free(fence);
}

static const struct dma_fence_ops aurora_out_ops = {
	.get_driver_name = aurora_out_driver_name,
	.get_timeline_name = aurora_out_timeline_name,
	.enable_signaling = aurora_out_enable_signaling,
	.signaled = aurora_out_signaled,
	.release = aurora_out_release,
};

static const char *aurora_out_published_name(struct dma_fence *fence)
{
	return "aurora-publish";
}

/* The published fence holds a reference on its output fence, which embeds it. */
static void aurora_out_published_release(struct dma_fence *fence)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, published);

	dma_fence_put(&out->base);
}

static const struct dma_fence_ops aurora_out_published_ops = {
	.get_driver_name = aurora_out_driver_name,
	.get_timeline_name = aurora_out_published_name,
	.release = aurora_out_published_release,
};

/*
 * Signal @out, whose children all ended, and put the reference completing it held.
 *
 * A signalled output fence needs its children no more. Put them here and not when it is
 * released: a child can be an output fence too, and releasing one inside the release of
 * another nests on the stack. Each output fence completes after its children, so none of
 * them has children of its own left here.
 */
static void aurora_out_complete(struct aurora_out *out)
{
	struct dma_fence *children[AURORA_OUT_CHILDREN];
	unsigned long flags;
	unsigned int i;

	cmpxchg(&out->base.error, AURORA_OUT_NO_ERROR, 0);
	dma_fence_signal(&out->base);
	/* aurora_out_expand() takes its references under the lock. */
	spin_lock_irqsave(&out->lock, flags);
	aurora_out_unwait_locked(out);
	for (i = 0; i < ARRAY_SIZE(children); i++) {
		children[i] = out->children[i];
		out->children[i] = NULL;
	}
	spin_unlock_irqrestore(&out->lock, flags);
	for (i = 0; i < ARRAY_SIZE(children); i++)
		dma_fence_put(children[i]);
	dma_fence_put(&out->base);
}

static void aurora_out_work(struct irq_work *work)
{
	aurora_out_complete(container_of(work, struct aurora_out, work));
}

/* A child of @out ended with @error. The last one queues its completion. */
static void aurora_out_arrived(struct aurora_out *out, int error)
{
	struct llist_head *ready;

	if (error < 0)
		cmpxchg(&out->base.error, AURORA_OUT_NO_ERROR, error);
	if (!atomic_dec_and_test(&out->pending))
		return;
	dma_fence_get(&out->base);
	preempt_disable();
	ready = __this_cpu_read(aurora_out_active);
	if (ready)
		llist_add(&out->ready, ready);
	preempt_enable();
	/* No completion pass runs here to complete it. */
	if (!ready)
		irq_work_queue(&out->work);
}

static void aurora_out_callback(struct dma_fence *child, struct dma_fence_cb *cb)
{
	struct aurora_out *out = container_of(cb, struct aurora_out_cb, cb)->out;

	aurora_out_arrived(out, child->error);
	dma_fence_put(&out->base);
}

void *aurora_shim_out_alloc(void)
{
	struct aurora_out *out = kzalloc(sizeof(*out), GFP_KERNEL);

	if (out) {
		spin_lock_init(&out->lock);
		init_irq_work(&out->work, aurora_out_work);
	}
	return out;
}

/* Free an output fence aurora_shim_out_alloc returned and nothing armed. */
void aurora_shim_out_free(void *prealloc)
{
	kfree(prealloc);
}

struct dma_fence *aurora_shim_out_init(void *prealloc, int error)
{
	struct aurora_out *out = prealloc;

	dma_fence_init(&out->base, &aurora_out_ops, &out->lock,
		       dma_fence_context_alloc(1), 1);
	out->base.error = error ?: AURORA_OUT_NO_ERROR;
	out->kept = false;
	out->resolved = false;
	out->exported = false;
	out->compute_only = false;
	out->waited = false;
	out->compute_waited = false;
	out->backlog = 0;
	out->backlog_lanes = 0;
	out->backlog_seq = 0;
	/* The guard keeps it pending until it is resolved. */
	atomic_set(&out->pending, 1);
	return &out->base;
}

void aurora_shim_out_keep_lanes(struct dma_fence *fence, u32 vm, u64 backlog,
				u8 lanes, u64 seq)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);
	unsigned long flags;

	dma_fence_init(&out->published, &aurora_out_published_ops, &out->lock,
		       dma_fence_context_alloc(1), 1);
	/* Put by the published fence's release. */
	dma_fence_get(&out->base);
	spin_lock_irqsave(&out->lock, flags);
	out->published_vm = vm;
	out->backlog = backlog;
	out->backlog_lanes = lanes & 0x3;
	out->backlog_seq = seq;
	out->kept = true;
	spin_unlock_irqrestore(&out->lock, flags);
}

void aurora_shim_out_keep(struct dma_fence *fence, u32 vm, u64 backlog,
			  u64 seq)
{
	aurora_shim_out_keep_lanes(fence, vm, backlog, 0, seq);
}

struct dma_fence *aurora_shim_out_published(struct dma_fence *fence, u32 vm)
{
	struct aurora_out *out;
	struct dma_fence *p = NULL;
	unsigned long flags;

	if (rcu_access_pointer(fence->ops) != &aurora_out_ops)
		return NULL;
	out = container_of(fence, struct aurora_out, base);
	spin_lock_irqsave(&out->lock, flags);
	if (out->kept && !out->resolved && out->published_vm == vm)
		p = dma_fence_get(&out->published);
	spin_unlock_irqrestore(&out->lock, flags);
	return p;
}

static void aurora_out_collect_nonexported(struct dma_fence *f,
					   struct dma_fence **dst,
					   unsigned int *n,
					   unsigned int reserve,
					   int *err_out,
					   unsigned int depth)
{
	unsigned int limit;

	if (!f || reserve >= AURORA_OUT_CHILDREN)
		return;
	limit = AURORA_OUT_CHILDREN - reserve;
	if (*n >= limit)
		return;
	if (depth < 4 && rcu_access_pointer(f->ops) == &aurora_out_ops) {
		struct aurora_out *sub = container_of(f, struct aurora_out, base);
		struct dma_fence *sub_ch[AURORA_OUT_CHILDREN];
		unsigned int i, sub_n = 0;
		unsigned long flags;
		bool unwrap = false;
		int sub_err = 0;

		spin_lock_irqsave(&sub->lock, flags);
		if (sub->exported && sub->resolved) {
			unwrap = true;
			sub_err = READ_ONCE(sub->base.error);
			for (i = 0; i < ARRAY_SIZE(sub->children); i++) {
				if (sub->children[i])
					sub_ch[sub_n++] = dma_fence_get(sub->children[i]);
			}
		}
		spin_unlock_irqrestore(&sub->lock, flags);

		if (unwrap) {
			if (sub_err < 0 && *err_out >= 0)
				*err_out = sub_err;
			if (*n + sub_n <= limit) {
				for (i = 0; i < sub_n; i++) {
					unsigned int rem = reserve + (sub_n - 1 - i);

					aurora_out_collect_nonexported(sub_ch[i], dst,
								       n, rem, err_out,
								       depth + 1);
					dma_fence_put(sub_ch[i]);
				}
				return;
			}
			for (i = 0; i < sub_n; i++)
				dma_fence_put(sub_ch[i]);
		}
	}
	dst[(*n)++] = dma_fence_get(f);
}

void aurora_shim_out_resolve(struct dma_fence *fence,
			     struct dma_fence *const *in, u32 count, int error)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);
	struct dma_fence *non_null[AURORA_OUT_CHILDREN];
	struct dma_fence *resolved[AURORA_OUT_CHILDREN];
	unsigned long flags;
	unsigned int i, valid = 0, n = 0;
	int eff_err = error;
	bool kept;

	/*
	 * Unwrap exported aurora_out inputs to their non-exported children
	 * before locking out->lock, so internal scope chaining never sets
	 * DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT on an exported fence. Reserve one
	 * slot per remaining sibling input so unwrapping can never drop a
	 * sibling fence when AURORA_OUT_CHILDREN fills up.
	 */
	for (i = 0; i < count && valid < AURORA_OUT_CHILDREN; i++) {
		if (in[i])
			non_null[valid++] = in[i];
	}
	for (i = 0; i < valid; i++)
		aurora_out_collect_nonexported(non_null[i], resolved, &n,
					       valid - 1 - i, &eff_err, 0);

	if (eff_err < 0)
		cmpxchg(&out->base.error, AURORA_OUT_NO_ERROR, eff_err);
	/* aurora_out_expand() reads them under the lock. */
	spin_lock_irqsave(&out->lock, flags);
	for (i = 0; i < n; i++)
		out->children[i] = resolved[i];
	out->resolved = true;
	kept = out->kept;
	spin_unlock_irqrestore(&out->lock, flags);
	/* Its children are set: a waiter on the published fence finds them. */
	if (kept) {
		if (eff_err < 0)
			dma_fence_set_error(&out->published, eff_err);
		dma_fence_signal(&out->published);
		dma_fence_put(&out->published);
	}
	atomic_add(n, &out->pending);
	preempt_disable();
	this_cpu_inc(aurora_out_chaining);
	for (i = 0; i < n; i++) {
		out->cbs[i].out = out;
		dma_fence_get(&out->base);
		if (dma_fence_add_callback(out->children[i], &out->cbs[i].cb,
					   aurora_out_callback)) {
			aurora_out_arrived(out, out->children[i]->error);
			dma_fence_put(&out->base);
		}
	}
	this_cpu_dec(aurora_out_chaining);
	preempt_enable();
	if (atomic_dec_and_test(&out->pending)) {
		/* Every child had ended: nothing else completes it. */
		dma_fence_get(&out->base);
		aurora_out_complete(out);
	}
}

struct dma_fence *aurora_shim_out_arm(void *prealloc,
				      struct dma_fence *const *in, u32 count,
				      int error)
{
	struct dma_fence *fence = aurora_shim_out_init(prealloc, error);

	aurora_shim_out_resolve(fence, in, count, 0);
	return fence;
}

struct dma_fence *aurora_shim_out_arm_exported(void *prealloc,
					       struct dma_fence *const *in,
					       u32 count, int error,
					       bool compute_only)
{
	struct dma_fence *fence = aurora_shim_out_init(prealloc, error);
	struct aurora_out *out = container_of(fence, struct aurora_out, base);

	out->exported = true;
	out->compute_only = compute_only;
	aurora_shim_out_resolve(fence, in, count, 0);
	return fence;
}

void aurora_shim_out_mark_exported(struct dma_fence *fence, bool compute_only)
{
	struct aurora_out *out;
	unsigned long flags;

	if (!fence || rcu_access_pointer(fence->ops) != &aurora_out_ops)
		return;
	out = container_of(fence, struct aurora_out, base);
	spin_lock_irqsave(&out->lock, flags);
	out->exported = true;
	out->compute_only = compute_only;
	spin_unlock_irqrestore(&out->lock, flags);
}

void aurora_shim_out_waiters(u32 *waiters_out, u64 *waits_out)
{
	if (waiters_out)
		*waiters_out = (u32)max(0, atomic_read_acquire(&aurora_out_waiters));
	if (waits_out)
		*waits_out = (u64)atomic64_read_acquire(&aurora_out_waits);
}

void aurora_shim_out_compute_waiters(u32 *waiters_out, u64 *waits_out)
{
	if (waiters_out)
		*waiters_out = (u32)max(0, atomic_read_acquire(&aurora_out_compute_waiters));
	if (waits_out)
		*waits_out = (u64)atomic64_read_acquire(&aurora_out_compute_waits);
}

/*
 * Periodic fallback interval for walking inner_chain when no Aurora node has
 * completed yet (e.g. an external non-Aurora prev fence signaled). Normal
 * completions advance done_seq and trigger GC on the very next arm.
 */
#define AURORA_TIMELINE_GC_INTERVAL 32

struct aurora_timeline {
	spinlock_t lock;
	struct kref ref;
	u64 *completed_ptr;
	u64 completed;
	u64 done_seq;
	u64 last_gc_seq;
	u32 arms_since_gc;
	struct dma_fence *last_chain;
	/* Non-exported mirror chain of inner hardware fences for scope chaining. */
	struct dma_fence *inner_chain;
	struct list_head pending;
};

struct aurora_timeline_node {
	struct list_head link;
	struct dma_fence_cb cb;
	struct dma_fence_cb prev_cb;
	struct dma_fence *prev_fence;
	struct dma_fence_chain *inner_chain_node;
	struct aurora_timeline *tl;
	u64 point;
	atomic_t remaining;
	bool done;
};

static void aurora_timeline_release(struct kref *ref)
{
	struct aurora_timeline *tl =
		container_of(ref, struct aurora_timeline, ref);

	dma_fence_put(tl->last_chain);
	dma_fence_put(tl->inner_chain);
	kfree(tl);
}

void *aurora_shim_timeline_alloc(u64 *completed_ptr)
{
	struct aurora_timeline *tl = kzalloc(sizeof(*tl), GFP_KERNEL);

	if (!tl)
		return NULL;
	spin_lock_init(&tl->lock);
	kref_init(&tl->ref);
	tl->completed_ptr = completed_ptr;
	INIT_LIST_HEAD(&tl->pending);
	return tl;
}

void aurora_shim_timeline_detach(void *p)
{
	struct aurora_timeline *tl = p;
	struct dma_fence *old_chain, *old_inner;
	unsigned long flags;

	if (!tl)
		return;
	spin_lock_irqsave(&tl->lock, flags);
	tl->completed_ptr = NULL;
	old_chain = tl->last_chain;
	tl->last_chain = NULL;
	old_inner = tl->inner_chain;
	tl->inner_chain = NULL;
	spin_unlock_irqrestore(&tl->lock, flags);
	dma_fence_put(old_chain);
	dma_fence_put(old_inner);
	kref_put(&tl->ref, aurora_timeline_release);
}

void *aurora_shim_timeline_node_alloc(void)
{
	struct aurora_timeline_node *node = kzalloc(sizeof(*node), GFP_KERNEL);

	if (!node)
		return NULL;
	node->inner_chain_node = dma_fence_chain_alloc();
	if (!node->inner_chain_node) {
		kfree(node);
		return NULL;
	}
	return node;
}

void aurora_shim_timeline_node_free(void *p)
{
	struct aurora_timeline_node *node = p;

	if (!node)
		return;
	dma_fence_chain_free(node->inner_chain_node);
	kfree(node);
}

static void aurora_timeline_mark_done(struct aurora_timeline_node *node)
{
	struct aurora_timeline *tl = node->tl;
	struct aurora_timeline_node *cur, *tmp;
	unsigned long flags;
	LIST_HEAD(freed);

	spin_lock_irqsave(&tl->lock, flags);
	node->done = true;
	tl->done_seq++;
	list_for_each_entry_safe(cur, tmp, &tl->pending, link) {
		if (!cur->done)
			break;
		if (cur->point > tl->completed)
			tl->completed = cur->point;
		list_move_tail(&cur->link, &freed);
	}
	if (tl->completed_ptr)
		smp_store_release(tl->completed_ptr, tl->completed);
	spin_unlock_irqrestore(&tl->lock, flags);

	list_for_each_entry_safe(cur, tmp, &freed, link) {
		list_del(&cur->link);
		dma_fence_put(cur->prev_fence);
		kfree(cur);
		kref_put(&tl->ref, aurora_timeline_release);
	}
}

static void aurora_timeline_part_done(struct aurora_timeline_node *node)
{
	if (atomic_dec_and_test(&node->remaining))
		aurora_timeline_mark_done(node);
}

static void aurora_timeline_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct aurora_timeline_node *node =
		container_of(cb, struct aurora_timeline_node, cb);

	aurora_timeline_part_done(node);
}

static void aurora_timeline_prev_cb(struct dma_fence *fence,
				    struct dma_fence_cb *cb)
{
	struct aurora_timeline_node *node =
		container_of(cb, struct aurora_timeline_node, prev_cb);

	aurora_timeline_part_done(node);
}

static void aurora_timeline_arm_inner(struct aurora_timeline *tl,
				      struct aurora_timeline_node *node,
				      struct dma_fence *fence,
				      struct dma_fence *prev,
				      struct dma_fence *chain_ref,
				      u64 point)
{
	struct dma_fence *old_chain = NULL;
	struct dma_fence *old_inner = NULL;
	struct dma_fence *drop_prev = NULL;
	struct dma_fence *arm_prev = NULL;
	struct dma_fence_chain *drop_ic = NULL;
	unsigned long flags;
	bool do_gc = false;

	if (!tl || !node || !fence || !point) {
		dma_fence_put(prev);
		dma_fence_put(chain_ref);
		aurora_shim_timeline_node_free(node);
		return;
	}
	node->tl = tl;
	node->point = point;
	node->done = false;
	node->prev_fence = NULL;

	spin_lock_irqsave(&tl->lock, flags);
	if (point <= tl->completed ||
	    (!list_empty(&tl->pending) &&
	     point <= list_last_entry(&tl->pending,
				      struct aurora_timeline_node,
				      link)->point)) {
		spin_unlock_irqrestore(&tl->lock, flags);
		dma_fence_put(prev);
		dma_fence_put(chain_ref);
		aurora_shim_timeline_node_free(node);
		return;
	}
	if (prev && prev != tl->last_chain) {
		arm_prev = prev;
		node->prev_fence = prev;
		atomic_set(&node->remaining, 2);
	} else {
		drop_prev = prev;
		atomic_set(&node->remaining, 1);
	}
	old_inner = tl->inner_chain;
	if (chain_ref && node->inner_chain_node) {
		struct dma_fence_chain *ic = node->inner_chain_node;
		struct dma_fence *prev_inner = NULL;

		node->inner_chain_node = NULL;
		if (prev && prev == tl->last_chain && old_inner)
			prev_inner = dma_fence_get(old_inner);
		else if (prev)
			prev_inner = dma_fence_get(prev);
		dma_fence_chain_init(ic, prev_inner, dma_fence_get(fence), point);
		tl->inner_chain = &ic->base;
	} else {
		drop_ic = node->inner_chain_node;
		node->inner_chain_node = NULL;
		tl->inner_chain = NULL;
	}
	old_chain = tl->last_chain;
	tl->last_chain = chain_ref;
	if (old_inner) {
		if (tl->done_seq != tl->last_gc_seq ||
		    ++tl->arms_since_gc >= AURORA_TIMELINE_GC_INTERVAL) {
			tl->last_gc_seq = tl->done_seq;
			tl->arms_since_gc = 0;
			do_gc = true;
		}
	}
	kref_get(&tl->ref);
	list_add_tail(&node->link, &tl->pending);
	spin_unlock_irqrestore(&tl->lock, flags);

	if (do_gc) {
		struct dma_fence *iter;

		/* Walk the chain once to trigger garbage collection. */
		dma_fence_chain_for_each(iter, old_inner)
			continue;
	}

	dma_fence_put(old_chain);
	dma_fence_put(old_inner);
	dma_fence_put(drop_prev);
	dma_fence_chain_free(drop_ic);

	if (arm_prev) {
		bool done;

		preempt_disable();
		this_cpu_inc(aurora_out_chaining);
		done = dma_fence_add_callback(arm_prev, &node->prev_cb,
					      aurora_timeline_prev_cb) != 0;
		this_cpu_dec(aurora_out_chaining);
		preempt_enable();
		if (done)
			aurora_timeline_part_done(node);
	}

	if (dma_fence_add_callback(fence, &node->cb, aurora_timeline_cb))
		aurora_timeline_part_done(node);
}

void aurora_shim_timeline_arm_syncobj(void *p, void *prealloc,
				      struct drm_syncobj *syncobj,
				      struct dma_fence *chain_fence,
				      struct dma_fence *cb_fence, u64 point)
{
	struct dma_fence *chain_ref = NULL;
	struct dma_fence *prev = NULL;
	struct dma_fence *head = drm_syncobj_fence_get(syncobj);

	if (head) {
		struct dma_fence *found = head;
		struct dma_fence_chain *c = to_dma_fence_chain(found);

		if (c && c->base.seqno == point && c->fence == chain_fence) {
			chain_ref = found;
		} else {
			if (dma_fence_chain_find_seqno(&found, point) == 0 &&
			    found) {
				c = to_dma_fence_chain(found);
				if (c && c->base.seqno == point &&
				    c->fence == chain_fence)
					chain_ref = found;
				else
					prev = found;
			} else {
				dma_fence_put(found);
			}
		}
		if (chain_ref) {
			c = to_dma_fence_chain(chain_ref);
			rcu_read_lock();
			prev = dma_fence_get_rcu_safe(&c->prev);
			rcu_read_unlock();
		}
	}

	aurora_timeline_arm_inner(p, prealloc, cb_fence, prev, chain_ref, point);
}

struct dma_fence *aurora_shim_timeline_scope_prev(void *p,
						  struct dma_fence *prev)
{
	struct aurora_timeline *tl = p;
	struct dma_fence *res = NULL;
	unsigned long flags;

	if (!tl || !prev)
		return NULL;
	spin_lock_irqsave(&tl->lock, flags);
	if (prev == tl->last_chain && tl->inner_chain)
		res = dma_fence_get(tl->inner_chain);
	spin_unlock_irqrestore(&tl->lock, flags);
	return res;
}

/* A fence the backlog's function runs after (aurora_shim_backlog_arm). */
struct aurora_backlog_wait {
	struct dma_fence_cb cb;
	/* The fence the callback was added to, with a reference; NULL for none. */
	struct dma_fence *fence;
	atomic_t fired;
	struct aurora_backlog *b;
};

#define AURORA_BACKLOG_POOL_MAX 16

struct aurora_backlog_pool_entry {
	struct kthread_worker *worker;
	u32 util_min;
};

struct aurora_backlog_pool {
	struct mutex lock;
	struct aurora_backlog_pool_entry entries[AURORA_BACKLOG_POOL_MAX];
	unsigned int count;
	bool draining;
};

struct aurora_backlog {
	struct kthread_work work;
	/* The worker; NULL once stopping. */
	struct kthread_worker *worker;
	struct aurora_backlog_pool *pool;
	u32 util_min;
	spinlock_t lock;
	bool stopping;
	/* One per lane of the queue's backlog, each waiting for its oldest kept part. */
	struct aurora_backlog_wait wait[2];
	void (*fn)(void *);
	void *ctx;
};

static void aurora_backlog_apply_uclamp(struct task_struct *task, u32 util_min)
{
#ifdef CONFIG_UCLAMP_TASK
	u32 floor = min_t(u32, util_min, SCHED_CAPACITY_SCALE);

	if (task->uclamp_req[UCLAMP_MIN].value != floor) {
		struct sched_attr attr = {
			.sched_policy = SCHED_FIFO,
			.sched_priority = 1,
			.sched_flags = SCHED_FLAG_KEEP_ALL |
				       SCHED_FLAG_UTIL_CLAMP_MIN,
			.sched_util_min = floor,
		};

		sched_setattr_nocheck(task, &attr);
	}
#else
	(void)task;
	(void)util_min;
#endif
}

void *aurora_shim_backlog_pool_alloc(void)
{
	struct aurora_backlog_pool *pool = kzalloc(sizeof(*pool), GFP_KERNEL);

	if (!pool)
		return NULL;
	mutex_init(&pool->lock);
	return pool;
}

void aurora_shim_backlog_pool_destroy(void *pool_ptr)
{
	struct aurora_backlog_pool *pool = pool_ptr;
	struct kthread_worker *to_destroy[AURORA_BACKLOG_POOL_MAX];
	unsigned int i, n;

	if (!pool)
		return;
	mutex_lock(&pool->lock);
	pool->draining = true;
	n = pool->count;
	for (i = 0; i < n; i++)
		to_destroy[i] = pool->entries[i].worker;
	pool->count = 0;
	mutex_unlock(&pool->lock);

	for (i = 0; i < n; i++)
		kthread_destroy_worker(to_destroy[i]);
	mutex_destroy(&pool->lock);
	kfree(pool);
}

static void aurora_backlog_work(struct kthread_work *work)
{
	struct aurora_backlog *b = container_of(work, struct aurora_backlog, work);

	b->fn(b->ctx);
}

/* Queue @b's work unless it is stopping, as stock's rt_sub_queue_locked. */
static void aurora_backlog_queue(struct aurora_backlog *b)
{
	unsigned long flags;

	spin_lock_irqsave(&b->lock, flags);
	if (!b->stopping)
		kthread_queue_work(b->worker, &b->work);
	spin_unlock_irqrestore(&b->lock, flags);
}

static void aurora_backlog_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct aurora_backlog_wait *w = container_of(cb, struct aurora_backlog_wait, cb);

	aurora_backlog_queue(w->b);
	atomic_set_release(&w->fired, 1);
}

void *aurora_shim_backlog_alloc_pooled(void *pool_ptr, void (*fn)(void *),
				       void *ctx, u32 util_min)
{
	struct aurora_backlog_pool *pool = pool_ptr;
	struct aurora_backlog *b = kzalloc(sizeof(*b), GFP_KERNEL);
	struct kthread_worker *worker = NULL;
	u32 cur_util = 0;

	if (!b)
		return NULL;
	spin_lock_init(&b->lock);
	b->wait[0].b = b;
	b->wait[1].b = b;
	kthread_init_work(&b->work, aurora_backlog_work);
	b->fn = fn;
	b->ctx = ctx;
	b->pool = pool;
	b->util_min = util_min;

	if (pool) {
		mutex_lock(&pool->lock);
		if (!pool->draining && pool->count > 0) {
			pool->count--;
			worker = pool->entries[pool->count].worker;
			cur_util = pool->entries[pool->count].util_min;
		}
		mutex_unlock(&pool->lock);
	}

	if (worker) {
		b->worker = worker;
		if (cur_util != util_min)
			aurora_backlog_apply_uclamp(worker->task, util_min);
		return b;
	}

	b->worker = kthread_create_worker(0, "aurora_backlog");
	if (IS_ERR(b->worker)) {
		kfree(b);
		return NULL;
	}
	sched_set_fifo_low(b->worker->task);
	{
		cpumask_var_t max_cpus;

		if (zalloc_cpumask_var(&max_cpus, GFP_KERNEL)) {
			if (aurora_max_capacity_cpus(max_cpus) &&
			    cpumask_intersects(max_cpus, cpu_online_mask))
				set_cpus_allowed_ptr(b->worker->task, max_cpus);
			free_cpumask_var(max_cpus);
		}
	}
	if (util_min > 0)
		aurora_backlog_apply_uclamp(b->worker->task, util_min);
	/*
	 * kthread_create_worker() leaves the task unstarted in
	 * TASK_UNINTERRUPTIBLE until its first wakeup; wake it now so an
	 * idle or pooled worker enters kthread_worker_fn() and parks in
	 * TASK_INTERRUPTIBLE instead of tripping hung_task.
	 */
	wake_up_process(b->worker->task);
	return b;
}

void *aurora_shim_backlog_alloc(void (*fn)(void *), void *ctx, u32 util_min)
{
	return aurora_shim_backlog_alloc_pooled(NULL, fn, ctx, util_min);
}

/* Run @backlog's function soon, on its worker. */
void aurora_shim_backlog_kick(void *backlog)
{
	aurora_backlog_queue(backlog);
}

bool aurora_shim_backlog_arm(void *backlog, u32 slot, struct dma_fence *fence)
{
	struct aurora_backlog *b = backlog;
	struct aurora_backlog_wait *w = &b->wait[slot & 1];

	if (w->fence) {
		if (!atomic_read_acquire(&w->fired)) {
			if (w->fence == fence)
				return true;
			/*
			 * If the fence signalled, its callback has returned:
			 * the signaller holds the fence lock across it. The
			 * pass it queued may be this one, so arm @fence too.
			 */
			dma_fence_remove_callback(w->fence, &w->cb);
		}
		dma_fence_put(w->fence);
		w->fence = NULL;
	}
	atomic_set(&w->fired, 0);
	w->fence = dma_fence_get(fence);
	if (dma_fence_add_callback(fence, &w->cb, aurora_backlog_cb)) {
		dma_fence_put(w->fence);
		w->fence = NULL;
		return false;
	}
	return true;
}

void aurora_shim_backlog_stop(void *backlog)
{
	struct aurora_backlog *b = backlog;
	struct aurora_backlog_pool *pool = b->pool;
	struct kthread_worker *worker;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&b->lock, flags);
	b->stopping = true;
	worker = b->worker;
	b->worker = NULL;
	spin_unlock_irqrestore(&b->lock, flags);
	for (i = 0; i < ARRAY_SIZE(b->wait); i++) {
		struct aurora_backlog_wait *w = &b->wait[i];

		if (w->fence) {
			dma_fence_remove_callback(w->fence, &w->cb);
			dma_fence_put(w->fence);
			w->fence = NULL;
		}
	}
	if (worker) {
		bool recycled = false;

		kthread_cancel_work_sync(&b->work);
		if (pool) {
			mutex_lock(&pool->lock);
			if (!pool->draining && pool->count < AURORA_BACKLOG_POOL_MAX) {
				pool->entries[pool->count].worker = worker;
				pool->entries[pool->count].util_min = b->util_min;
				pool->count++;
				recycled = true;
			}
			mutex_unlock(&pool->lock);
		}
		if (!recycled)
			kthread_destroy_worker(worker);
	}
}

/* Free a stopped @backlog. */
void aurora_shim_backlog_free(void *backlog)
{
	kfree(backlog);
}

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
static const char *aurora_backlog_test_name(struct dma_fence *fence)
{
	return "aurora-backlog-test";
}

static const struct dma_fence_ops aurora_backlog_test_ops = {
	.get_driver_name = aurora_backlog_test_name,
	.get_timeline_name = aurora_backlog_test_name,
};

static DEFINE_SPINLOCK(aurora_backlog_test_lock);

static struct dma_fence *aurora_backlog_test_fence(struct kunit *test, u64 seqno)
{
	struct dma_fence *fence = kzalloc(sizeof(*fence), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_init(fence, &aurora_backlog_test_ops,
		       &aurora_backlog_test_lock, 1, seqno);
	return fence;
}

static void aurora_backlog_test_fn(void *ctx)
{
	complete(ctx);
}

static void aurora_backlog_arm_signalled_test(struct kunit *test)
{
	DECLARE_COMPLETION_ONSTACK(ran);
	struct dma_fence *first = aurora_backlog_test_fence(test, 1);
	struct dma_fence *second = aurora_backlog_test_fence(test, 2);
	struct aurora_backlog *b;

	b = aurora_shim_backlog_alloc(aurora_backlog_test_fn, &ran, 0);
	KUNIT_ASSERT_NOT_NULL(test, b);

	KUNIT_EXPECT_TRUE(test, aurora_shim_backlog_arm(b, 0, first));
	dma_fence_signal(first);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ran, HZ), 0);
	reinit_completion(&ran);

	/* The pass runs before the callback that queued it stores this. */
	atomic_set(&b->wait[0].fired, 0);
	KUNIT_EXPECT_TRUE(test, aurora_shim_backlog_arm(b, 0, second));
	KUNIT_EXPECT_PTR_EQ(test, b->wait[0].fence, second);
	dma_fence_signal(second);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ran, HZ), 0);

	aurora_shim_backlog_stop(b);
	aurora_shim_backlog_free(b);
	dma_fence_put(second);
	dma_fence_put(first);
}

static struct kunit_case aurora_backlog_cases[] = {
	KUNIT_CASE(aurora_backlog_arm_signalled_test),
	{}
};

static struct kunit_suite aurora_backlog_suite = {
	.name = "aurora_backlog",
	.test_cases = aurora_backlog_cases,
};

kunit_test_suite(aurora_backlog_suite);
#endif

struct aurora_progress {
	spinlock_t lock;
	/* The fence the next pass signals, with a reference; NULL without waiters. */
	struct dma_fence *fence;
	atomic64_t passes;
	u64 context;
	u64 seqno;
	struct hrtimer timer;
};

struct aurora_progress_fence {
	struct dma_fence base;
	spinlock_t lock;
};

static const char *aurora_progress_timeline_name(struct dma_fence *fence)
{
	return "aurora-progress";
}

static const struct dma_fence_ops aurora_progress_ops = {
	.get_driver_name = aurora_out_driver_name,
	.get_timeline_name = aurora_progress_timeline_name,
};

static void aurora_progress_signal(struct aurora_progress *p)
{
	struct dma_fence *fence;
	unsigned long flags;

	spin_lock_irqsave(&p->lock, flags);
	fence = p->fence;
	WRITE_ONCE(p->fence, NULL);
	if (fence)
		dma_fence_signal(fence);
	spin_unlock_irqrestore(&p->lock, flags);
	dma_fence_put(fence);
}

/*
 * Bounded timeout wake for submission backpressure / ring-room waits (strictly
 * admission timeout enforcement, never fence completion or event retirement).
 */
static enum hrtimer_restart aurora_progress_timer(struct hrtimer *timer)
{
	aurora_progress_signal(container_of(timer, struct aurora_progress, timer));
	return HRTIMER_NORESTART;
}

void *aurora_shim_progress_alloc(void)
{
	struct aurora_progress *p = kzalloc(sizeof(*p), GFP_KERNEL);

	if (p) {
		spin_lock_init(&p->lock);
		p->context = dma_fence_context_alloc(1);
		/* Not _HARD: the callback signals a fence under spinlock_t locks. */
		hrtimer_setup(&p->timer, aurora_progress_timer, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL);
	}
	return p;
}

u64 aurora_shim_progress_observe(void *progress)
{
	struct aurora_progress *p = progress;

	return atomic64_read_acquire(&p->passes);
}

int aurora_shim_progress_wait(void *progress, u64 observed, u64 slice_ns,
			      struct dma_fence **out)
{
	struct aurora_progress *p = progress;
	struct aurora_progress_fence *nf = NULL;
	struct dma_fence *fence;
	unsigned long flags;

	*out = NULL;
	for (;;) {
		if (atomic64_read(&p->passes) != observed) {
			kfree(nf);
			return 1;
		}
		spin_lock_irqsave(&p->lock, flags);
		fence = p->fence;
		if (!fence && nf) {
			spin_lock_init(&nf->lock);
			dma_fence_init(&nf->base, &aurora_progress_ops,
				       &nf->lock, p->context, ++p->seqno);
			/* @p holds the reference init took, until it signals. */
			fence = &nf->base;
			WRITE_ONCE(p->fence, fence);
			nf = NULL;
			hrtimer_start(&p->timer, ns_to_ktime(slice_ns),
				      HRTIMER_MODE_REL);
		}
		if (fence)
			dma_fence_get(fence);
		spin_unlock_irqrestore(&p->lock, flags);
		if (fence) {
			kfree(nf);
			break;
		}
		nf = kzalloc(sizeof(*nf), GFP_NOWAIT);
		if (!nf)
			return -ENOMEM;
	}
	smp_mb();
	if (atomic64_read(&p->passes) != observed) {
		dma_fence_put(fence);
		return 1;
	}
	*out = fence;
	return 0;
}

void aurora_shim_progress_notify(void *progress)
{
	struct aurora_progress *p = progress;

	if (!p)
		return;
	atomic64_inc(&p->passes);
	/* Pairs with the barrier in aurora_shim_progress_wait(). */
	smp_mb__after_atomic();
	if (!READ_ONCE(p->fence))
		return;
	hrtimer_try_to_cancel(&p->timer);
	aurora_progress_signal(p);
}

/* Signal what still waits and free @progress. */
void aurora_shim_progress_free(void *progress)
{
	struct aurora_progress *p = progress;

	if (!p)
		return;
	hrtimer_cancel(&p->timer);
	aurora_progress_signal(p);
	kfree(p);
}

struct aurora_backlog_probe {
	struct completion done;
	int cpus;
	int online;
	int policy;
	int prio;
};

static void aurora_backlog_probe_fn(void *ctx)
{
	struct aurora_backlog_probe *p = ctx;
	cpumask_var_t max_cpus;

	cpus_read_lock();
	p->cpus = cpumask_weight_and(current->cpus_ptr, cpu_online_mask);
	p->online = num_online_cpus();
	if (zalloc_cpumask_var(&max_cpus, GFP_KERNEL)) {
		if (aurora_max_capacity_cpus(max_cpus) &&
		    cpumask_intersects(max_cpus, cpu_online_mask))
			p->online = cpumask_weight_and(max_cpus, cpu_online_mask);
		free_cpumask_var(max_cpus);
	}
	cpus_read_unlock();
	p->policy = current->policy;
	p->prio = current->rt_priority;
	complete(&p->done);
}

int aurora_shim_backlog_selftest(int *cpus, int *policy, int *prio, int *online)
{
	struct aurora_backlog_probe p = {
		.cpus = 0,
		.online = 0,
		.policy = -1,
		.prio = -1,
	};
	void *b;
	int ret = 0;

	init_completion(&p.done);
	b = aurora_shim_backlog_alloc(aurora_backlog_probe_fn, &p, 0);
	if (!b)
		return -ENOMEM;
	aurora_shim_backlog_kick(b);
	if (!wait_for_completion_timeout(&p.done, msecs_to_jiffies(1000)))
		ret = -ETIMEDOUT;
	aurora_shim_backlog_stop(b);
	aurora_shim_backlog_free(b);
	*cpus = p.cpus;
	*online = p.online;
	*policy = p.policy;
	*prio = p.prio;
	return ret;
}

void aurora_shim_signal_draining(struct dma_fence **fences, unsigned int n)
{
	struct llist_head ready = LLIST_HEAD_INIT(ready);
	struct llist_node *nodes, *node, *next;
	unsigned int i, completed = 0;
	unsigned long flags;

	preempt_disable();
	if (__this_cpu_read(aurora_out_active)) {
		for (i = 0; i < n; i++)
			dma_fence_signal(fences[i]);
		preempt_enable();
		return;
	}
	__this_cpu_write(aurora_out_active, &ready);
	for (i = 0; i < n; i++)
		dma_fence_signal(fences[i]);
	for (;;) {
		/* An interrupt must not add to the list after its last empty check. */
		local_irq_save(flags);
		nodes = llist_del_all(&ready);
		if (!nodes)
			__this_cpu_write(aurora_out_active, NULL);
		local_irq_restore(flags);
		if (!nodes)
			break;
		llist_for_each_safe(node, next, nodes) {
			struct aurora_out *out =
				container_of(node, struct aurora_out, ready);

			if (completed == AURORA_OUT_BATCH) {
				irq_work_queue(&out->work);
				continue;
			}
			aurora_out_complete(out);
			completed++;
		}
	}
	preempt_enable();
}

static unsigned int aurora_out_expand(struct dma_fence *fence,
				      struct dma_fence *children[AURORA_OUT_CHILDREN],
				      u64 *backlog, u8 *lanes, u64 *seq)
{
	struct aurora_out *out;
	unsigned long flags;
	unsigned int i, n = 0;

	*backlog = 0;
	*lanes = 0;
	*seq = 0;
	if (rcu_access_pointer(fence->ops) != &aurora_out_ops)
		return 0;
	/* Set once (aurora_shim_out_resolve), cleared once it signalled (aurora_out_complete). */
	out = container_of(fence, struct aurora_out, base);
	spin_lock_irqsave(&out->lock, flags);
	for (i = 0; i < ARRAY_SIZE(out->children); i++)
		if (out->children[i])
			children[n++] = dma_fence_get(out->children[i]);
	if (out->kept && !out->resolved) {
		*backlog = out->backlog;
		*lanes = out->backlog_lanes;
		*seq = out->backlog_seq;
	}
	spin_unlock_irqrestore(&out->lock, flags);
	return n;
}

/* The most leaves aurora_shim_fence_leaves() returns. */
#define AURORA_FENCE_LEAVES_MAX		8

/* Bounds for iterative nested container unwrapping in aurora_shim_fence_leaves(). */
#define AURORA_FENCE_STACK_MAX		32
#define AURORA_FENCE_OUT_WORK_MAX	16
#define AURORA_FENCE_OUT_STEPS_MAX	32
#define AURORA_FENCE_SEEN_MAX		64
#define AURORA_FENCE_VISITS_MAX		256

/*
 * Returns true when an unresolved kept fence (qb, lb, sb) strictly dominates
 * (qa, la, sa) in publication order on the same queue backlog.
 */
static inline bool aurora_kept_backlog_dominates(u64 qa, u8 la, u64 sa,
						 u64 qb, u8 lb, u64 sb)
{
	if (!qa || qa != qb || sb <= sa)
		return false;
	if (!la || !lb)
		return la == lb;
	return (la & lb) == la;
}

/*
 * Returns true when an unresolved two-lane kept fence (q, 0x3, seq) is jointly
 * covered by newer single-lane kept fences (0x1 and 0x2) on the same queue.
 */
static inline bool aurora_kept_backlog_pair_covered(u64 q, u8 lanes, u64 seq,
						    const u64 *backlog,
						    const u8 *bl_lanes,
						    const u64 *bl_seq, int n)
{
	u8 covered = 0;
	int j;

	if (!q || lanes != 0x3)
		return false;
	for (j = 0; j < n; j++) {
		if (backlog[j] == q && bl_lanes[j] && bl_seq[j] > seq) {
			covered |= bl_lanes[j];
			if (covered == 0x3)
				return true;
		}
	}
	return false;
}

static bool aurora_fence_seen_chain(struct dma_fence **seen, unsigned int *n_seen,
				    struct dma_fence *chain)
{
	unsigned int i;

	for (i = 0; i < *n_seen; i++) {
		if (seen[i] == chain)
			return true;
	}
	if (*n_seen < AURORA_FENCE_SEEN_MAX)
		seen[(*n_seen)++] = dma_fence_get(chain);
	return false;
}

int aurora_shim_fence_leaves(struct dma_fence *head, struct dma_fence **out,
			     int capacity)
{
	struct dma_fence *stack[AURORA_FENCE_STACK_MAX];
	struct dma_fence *out_work[AURORA_FENCE_OUT_WORK_MAX];
	struct dma_fence *seen[AURORA_FENCE_SEEN_MAX];
	struct dma_fence *sub[AURORA_OUT_CHILDREN];
	/* The backlog, lane mask, and sequence of each kept output fence in @out, 0 for others. */
	u64 backlog[AURORA_FENCE_LEAVES_MAX], seq[AURORA_FENCE_LEAVES_MAX];
	u8 bl_lanes[AURORA_FENCE_LEAVES_MAX];
	unsigned int sp = 0, n_seen = 0, visits = 0;
	int n = 0, ret = 0;

	if (WARN_ON_ONCE(capacity > AURORA_FENCE_LEAVES_MAX))
		capacity = AURORA_FENCE_LEAVES_MAX;
	if (READ_ONCE(head->error) < 0)
		return -ECANCELED;

	stack[sp++] = dma_fence_get(head);
	while (sp) {
		struct dma_fence *cur = stack[--sp];
		struct dma_fence *last_chain = NULL;
		struct dma_fence_unwrap iter;
		struct dma_fence *f;

		if (READ_ONCE(cur->error) < 0) {
			dma_fence_put(cur);
			ret = -ECANCELED;
			goto err_cleanup;
		}
		dma_fence_unwrap_for_each(f, &iter, cur) {
			unsigned int out_sp, out_steps;
			bool signaled;

			if (iter.chain && iter.chain != last_chain) {
				if (READ_ONCE(iter.chain->error) < 0) {
					dma_fence_put(iter.chain);
					dma_fence_put(cur);
					ret = -ECANCELED;
					goto err_cleanup;
				}
				if (dma_fence_is_chain(iter.chain) &&
				    aurora_fence_seen_chain(seen, &n_seen, iter.chain)) {
					dma_fence_put(iter.chain);
					break;
				}
				last_chain = iter.chain;
			}
			if (++visits > AURORA_FENCE_VISITS_MAX) {
				dma_fence_put(iter.chain);
				dma_fence_put(cur);
				ret = -ENOSPC;
				goto err_cleanup;
			}
			/* The signaled callback may itself publish an error. */
			signaled = aurora_shim_fence_is_signaled(f);
			if (READ_ONCE(f->error) < 0) {
				dma_fence_put(iter.chain);
				dma_fence_put(cur);
				ret = -ECANCELED;
				goto err_cleanup;
			}
			if (signaled)
				continue;

			/*
			 * Unwrap nested aurora_out wrappers depth-first inline so a long
			 * cumulative dma_fence_chain of wrapped outputs never grows the
			 * outer container stack.
			 */
			out_work[0] = dma_fence_get(f);
			out_sp = 1;
			out_steps = 0;

			while (out_sp) {
				struct dma_fence *cur_out = out_work[--out_sp];
				u64 b, s;
				u8 l;
				unsigned int m;
				int j;
				bool merged = false;

				if (cur_out != f &&
				    (dma_fence_is_chain(cur_out) ||
				     dma_fence_is_array(cur_out))) {
					/* A signaled chain can still contain a failed member. */
					if (READ_ONCE(cur_out->error) < 0 ||
					    sp >= AURORA_FENCE_STACK_MAX) {
						ret = READ_ONCE(cur_out->error) < 0 ?
						      -ECANCELED : -ENOSPC;
						dma_fence_put(cur_out);
						while (out_sp)
							dma_fence_put(out_work[--out_sp]);
						dma_fence_put(iter.chain);
						dma_fence_put(cur);
						goto err_cleanup;
					}
					stack[sp++] = cur_out;
					continue;
				}

				if (cur_out != f) {
					bool sub_sig = aurora_shim_fence_is_signaled(cur_out);

					if (READ_ONCE(cur_out->error) < 0) {
						dma_fence_put(cur_out);
						while (out_sp)
							dma_fence_put(out_work[--out_sp]);
						dma_fence_put(iter.chain);
						dma_fence_put(cur);
						ret = -ECANCELED;
						goto err_cleanup;
					}
					if (sub_sig) {
						dma_fence_put(cur_out);
						continue;
					}
				}

				/* @b is non-zero only for an unresolved kept aurora_out. */
				m = aurora_out_expand(cur_out, sub, &b, &l, &s);
				if (m) {
					int f_err = READ_ONCE(cur_out->error);

					out_steps++;
					if (f_err < 0 ||
					    out_steps > AURORA_FENCE_OUT_STEPS_MAX ||
					    out_sp + m > AURORA_FENCE_OUT_WORK_MAX) {
						ret = f_err < 0 ? -ECANCELED : -ENOSPC;
						while (m)
							dma_fence_put(sub[--m]);
						dma_fence_put(cur_out);
						while (out_sp)
							dma_fence_put(out_work[--out_sp]);
						dma_fence_put(iter.chain);
						dma_fence_put(cur);
						goto err_cleanup;
					}
					dma_fence_put(cur_out);
					while (m)
						out_work[out_sp++] = sub[--m];
					continue;
				}

				/* Leaf or unresolved kept aurora_out: re-check signaled/error. */
				if (!b) {
					bool sig_now = aurora_shim_fence_is_signaled(cur_out);

					if (READ_ONCE(cur_out->error) < 0) {
						dma_fence_put(cur_out);
						while (out_sp)
							dma_fence_put(out_work[--out_sp]);
						dma_fence_put(iter.chain);
						dma_fence_put(cur);
						ret = -ECANCELED;
						goto err_cleanup;
					}
					if (sig_now) {
						dma_fence_put(cur_out);
						continue;
					}
				}

				for (j = 0; j < n; j++) {
					if (out[j] == cur_out) {
						merged = true;
						break;
					}
					if (b && aurora_kept_backlog_dominates(
							 b, l, s, backlog[j],
							 bl_lanes[j], seq[j])) {
						merged = true;
						break;
					}
					if (!b && !backlog[j] && cur_out->context &&
					    out[j]->context == cur_out->context) {
						if (dma_fence_is_later(cur_out, out[j]))
							swap(out[j], cur_out);
						merged = true;
						break;
					}
				}
				if (!merged && b &&
				    aurora_kept_backlog_pair_covered(b, l, s, backlog,
								     bl_lanes, seq, n))
					merged = true;
				if (merged) {
					dma_fence_put(cur_out);
					continue;
				}

				if (b) {
					int dst = 0;
					bool replaced = false;

					for (j = 0; j < n; j++) {
						if (aurora_kept_backlog_dominates(
								backlog[j], bl_lanes[j],
								seq[j], b, l, s)) {
							dma_fence_put(out[j]);
							if (!replaced) {
								out[dst] = cur_out;
								backlog[dst] = b;
								bl_lanes[dst] = l;
								seq[dst] = s;
								dst++;
								replaced = true;
							}
						} else {
							if (dst != j) {
								out[dst] = out[j];
								backlog[dst] = backlog[j];
								bl_lanes[dst] = bl_lanes[j];
								seq[dst] = seq[j];
							}
							dst++;
						}
					}
					n = dst;
					if (replaced)
						continue;

					if (l == 0x1 || l == 0x2) {
						u8 other = l ^ 0x3;
						bool replaced_both = false;

						for (j = 0; j < n; j++) {
							int k;
							bool has_other = false;

							if (backlog[j] != b ||
							    bl_lanes[j] != 0x3 ||
							    seq[j] >= s)
								continue;
							for (k = 0; k < n; k++) {
								if (backlog[k] == b &&
								    bl_lanes[k] == other &&
								    seq[k] > seq[j]) {
									has_other = true;
									break;
								}
							}
							if (has_other) {
								dma_fence_put(out[j]);
								out[j] = cur_out;
								backlog[j] = b;
								bl_lanes[j] = l;
								seq[j] = s;
								replaced_both = true;
								break;
							}
						}
						if (replaced_both)
							continue;
					}
				}

				if (n == capacity) {
					dma_fence_put(cur_out);
					while (out_sp)
						dma_fence_put(out_work[--out_sp]);
					dma_fence_put(iter.chain);
					dma_fence_put(cur);
					ret = -ENOSPC;
					goto err_cleanup;
				}
				backlog[n] = b;
				bl_lanes[n] = l;
				seq[n] = s;
				out[n++] = cur_out;
			}
		}
		dma_fence_put(cur);
	}

	while (n_seen)
		dma_fence_put(seen[--n_seen]);
	return n;

err_cleanup:
	while (sp)
		dma_fence_put(stack[--sp]);
	while (n_seen)
		dma_fence_put(seen[--n_seen]);
	while (n)
		dma_fence_put(out[--n]);
	return ret;
}
