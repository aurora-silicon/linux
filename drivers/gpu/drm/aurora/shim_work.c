// SPDX-License-Identifier: GPL-2.0-only
/* Work items, timers and CPU selection. */

#include <linux/arch_topology.h>
#include <linux/cpumask.h>
#include <linux/debug_locks.h>
#include <linux/hrtimer.h>
#include <linux/irq_work.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/lockdep.h>
#include <linux/sched.h>
#include <linux/sched/topology.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>

#include "shim_internal.h"

struct aurora_work_ctx {
	union {
		struct work_struct work;
		struct kthread_work kwork;
	};
	struct kthread_worker *rt_worker;
	spinlock_t rt_lock; /* serializes rt_disabled with kthread_queue_work */
	bool rt_disabled;
	void (*fn)(void *);
	void *ctx;
};

static void aurora_work_trampoline(struct work_struct *w)
{
	struct aurora_work_ctx *item = container_of(w, struct aurora_work_ctx, work);

	if (item->fn)
		item->fn(item->ctx);
}

static void aurora_rt_work_trampoline(struct kthread_work *w)
{
	struct aurora_work_ctx *item = container_of(w, struct aurora_work_ctx, kwork);

	if (item->fn)
		item->fn(item->ctx);
}

/*
 * Sets @mask to the possible CPUs of the highest capacity. Returns whether that is a strict,
 * non-empty subset of the possible CPUs: false where every CPU has the same capacity.
 */
bool aurora_max_capacity_cpus(struct cpumask *mask)
{
	unsigned long top = 0;
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		top = max(top, arch_scale_cpu_capacity(cpu));
	cpumask_clear(mask);
	for_each_possible_cpu(cpu)
		if (arch_scale_cpu_capacity(cpu) == top)
			cpumask_set_cpu(cpu, mask);
	return !cpumask_empty(mask) && !cpumask_equal(mask, cpu_possible_mask);
}

void *aurora_shim_rt_worker_alloc(void)
{
	struct kthread_worker *worker;
	cpumask_var_t top_cpus;

	worker = kthread_create_worker(0, "aurora_rt_ev");
	if (IS_ERR(worker))
		return NULL;
	sched_set_fifo_low(worker->task);
	/*
	 * Event retirement runs on the highest-capacity CPUs where the SoC has smaller ones too,
	 * so a wakeup does not land on an efficiency core while the performance cores are busy.
	 * A preferred affinity (unlike a bound one) follows CPU hotplug and isolation: with none
	 * of these CPUs online the worker runs on the housekeeping CPUs. Without the mask the
	 * worker keeps the default affinity.
	 */
	if (zalloc_cpumask_var(&top_cpus, GFP_KERNEL)) {
		if (aurora_max_capacity_cpus(top_cpus) &&
		    cpumask_intersects(top_cpus, cpu_online_mask))
			kthread_affine_preferred(worker->task, top_cpus);
		free_cpumask_var(top_cpus);
	}
	wake_up_process(worker->task);
	return worker;
}

void aurora_shim_rt_worker_destroy(void *rt_worker)
{
	if (rt_worker)
		kthread_destroy_worker(rt_worker);
}

static struct aurora_work_ctx *aurora_work_alloc_common(void *rt_worker,
							void (*fn)(void *), void *ctx)
{
	struct aurora_work_ctx *item = fn ? kzalloc(sizeof(*item), GFP_KERNEL) : NULL;

	if (!item)
		return NULL;
	item->fn = fn;
	item->ctx = ctx;
	if (rt_worker) {
		spin_lock_init(&item->rt_lock);
		kthread_init_work(&item->kwork, aurora_rt_work_trampoline);
		item->rt_worker = rt_worker;
	} else {
		INIT_WORK(&item->work, aurora_work_trampoline);
	}
	return item;
}

void *aurora_shim_work_alloc(void (*fn)(void *), void *ctx)
{
	return aurora_work_alloc_common(NULL, fn, ctx);
}

void *aurora_shim_work_alloc_rt(void *rt_worker, void (*fn)(void *), void *ctx)
{
	return rt_worker ? aurora_work_alloc_common(rt_worker, fn, ctx) : NULL;
}

/*
 * Pure helper shared by the KUnit test: sets *@mask_out to the bitmask of indices
 * holding the highest capacity in @caps[0..@nr) and returns true iff that is a
 * strict, non-empty subset of all @nr CPUs.
 */
static bool aurora_select_max_cap_mask(const unsigned long *caps,
				       unsigned int nr, u64 *mask_out)
{
	unsigned long max_cap = 0;
	unsigned int i, count = 0;
	u64 mask = 0;

	if (!caps || !nr || nr > 64) {
		if (mask_out)
			*mask_out = 0;
		return false;
	}
	for (i = 0; i < nr; i++)
		max_cap = max(max_cap, caps[i]);
	for (i = 0; i < nr; i++) {
		if (caps[i] == max_cap) {
			mask |= BIT_ULL(i);
			count++;
		}
	}
	if (mask_out)
		*mask_out = mask;
	return count > 0 && count < nr;
}

/*
 * Pick an online CPU of the highest capacity for event/completion work so a
 * submission or IRQ passing through an efficiency core does not pin work there.
 * Returns @cur if it already has maximum capacity (fast path on P-cores and
 * uniform topologies) or -1 if no max-capacity CPU is online.
 */
static int aurora_pick_max_cap_online_cpu(int cur)
{
	unsigned long max_cap = 0;
	int cpu, best = -1;

	for_each_possible_cpu(cpu)
		max_cap = max(max_cap, arch_scale_cpu_capacity(cpu));
	if (cur >= 0 && arch_scale_cpu_capacity(cur) == max_cap)
		return cur;
	for_each_online_cpu(cpu) {
		if (arch_scale_cpu_capacity(cpu) == max_cap) {
			best = cpu;
			if (cpu >= cur)
				break;
		}
	}
	return best;
}

bool aurora_shim_work_queue(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;
	int cur, target;
	bool queued;

	if (!item)
		return false;
	if (item->rt_worker) {
		unsigned long flags;
		bool rt_queued = false;

		spin_lock_irqsave(&item->rt_lock, flags);
		if (!item->rt_disabled)
			rt_queued = kthread_queue_work(item->rt_worker, &item->kwork);
		spin_unlock_irqrestore(&item->rt_lock, flags);
		return rt_queued;
	}
	cur = get_cpu();
	target = aurora_pick_max_cap_online_cpu(cur);
	if (target >= 0 && target != cur)
		queued = schedule_work_on(target, &item->work);
	else
		queued = schedule_work(&item->work);
	put_cpu();
	return queued;
}

void aurora_shim_work_disable(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;

	if (!item)
		return;
	if (item->rt_worker) {
		unsigned long flags;

		spin_lock_irqsave(&item->rt_lock, flags);
		item->rt_disabled = true;
		spin_unlock_irqrestore(&item->rt_lock, flags);
		kthread_cancel_work_sync(&item->kwork);
		return;
	}
	disable_work_sync(&item->work);
}

void aurora_shim_work_flush(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;

	if (!item)
		return;
	if (item->rt_worker) {
		kthread_flush_work(&item->kwork);
		return;
	}
	flush_work(&item->work);
}

void aurora_shim_work_enable(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;

	if (!item)
		return;
	if (item->rt_worker) {
		unsigned long flags;

		spin_lock_irqsave(&item->rt_lock, flags);
		item->rt_disabled = false;
		spin_unlock_irqrestore(&item->rt_lock, flags);
		return;
	}
	enable_work(&item->work);
}

void aurora_shim_work_destroy(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;

	if (!item)
		return;
	if (item->rt_worker) {
		aurora_shim_work_disable(item);
		kfree(item);
		return;
	}
	cancel_work_sync(&item->work);
	kfree(item);
}

struct aurora_dwork_ctx {
	struct delayed_work dwork;
	void (*fn)(void *);
	void *ctx;
};

static void aurora_dwork_trampoline(struct work_struct *w)
{
	struct aurora_dwork_ctx *item =
		container_of(to_delayed_work(w), struct aurora_dwork_ctx, dwork);

	item->fn(item->ctx);
}

void *aurora_shim_delayed_work_alloc(void (*fn)(void *), void *ctx)
{
	struct aurora_dwork_ctx *item;

	if (!fn)
		return NULL;
	item = kzalloc(sizeof(*item), GFP_KERNEL);
	if (!item)
		return NULL;
	INIT_DELAYED_WORK(&item->dwork, aurora_dwork_trampoline);
	item->fn = fn;
	item->ctx = ctx;
	return item;
}

bool aurora_shim_delayed_work_arm(void *dwork_ctx, unsigned int delay_ms)
{
	struct aurora_dwork_ctx *item = dwork_ctx;

	if (!item)
		return false;
	return queue_delayed_work(system_dfl_wq, &item->dwork,
				  msecs_to_jiffies(delay_ms));
}

bool aurora_shim_delayed_work_mod(void *dwork_ctx, unsigned int delay_ms)
{
	struct aurora_dwork_ctx *item = dwork_ctx;

	if (!item)
		return false;
	return mod_delayed_work(system_dfl_wq, &item->dwork,
				msecs_to_jiffies(delay_ms));
}

/* Cancel a pending run and wait for a running one; a later arm queues it again. */
void aurora_shim_delayed_work_cancel(void *dwork_ctx)
{
	struct aurora_dwork_ctx *item = dwork_ctx;

	if (item)
		cancel_delayed_work_sync(&item->dwork);
}

void aurora_shim_delayed_work_destroy(void *dwork_ctx)
{
	struct aurora_dwork_ctx *item = dwork_ctx;

	if (!item)
		return;
	cancel_delayed_work_sync(&item->dwork);
	kfree(item);
}

/*
 * The mailbox passes firmware events on in its primary interrupt handler, with a
 * raw_spinlock_t held (APPLE_RTKIT_RECV_EARLY_RAW). Handling them takes
 * spinlock_t locks: those of the driver, and those of dma_fence, CLPC and the PMP
 * floor. This violates lock nesting. It is not a problem without PREEMPT_RT, where
 * a spinlock_t does not sleep. With PREEMPT_RT the driver does not set the flag,
 * and the events come from the mailbox's interrupt thread. Therefore tell lockdep
 * that a spinlock_t is valid here.
 */
#if defined(CONFIG_PROVE_RAW_LOCK_NESTING) && !defined(CONFIG_PREEMPT_RT)
static DEFINE_WAIT_OVERRIDE_MAP(aurora_recv_early_map, LD_WAIT_CONFIG);

void aurora_shim_recv_early_enter(void)
{
	lock_map_acquire_try(&aurora_recv_early_map);
}

void aurora_shim_recv_early_exit(void)
{
	lock_map_release(&aurora_recv_early_map);
}
#endif

#if IS_BUILTIN(CONFIG_KUNIT)
struct aurora_mbox_irq_test {
	struct irq_work work;
	raw_spinlock_t lock;
	void (*fn)(void *);
	void *ctx;
	bool hardirq;
};

static void aurora_mbox_irq_test_work(struct irq_work *work)
{
	struct aurora_mbox_irq_test *t =
		container_of(work, struct aurora_mbox_irq_test, work);
	unsigned long flags;

	t->hardirq = in_hardirq();
	raw_spin_lock_irqsave(&t->lock, flags);
	t->fn(t->ctx);
	raw_spin_unlock_irqrestore(&t->lock, flags);
}

/*
 * Call @fn as the mailbox calls its client: in hard interrupt context, with a
 * raw_spinlock_t held. Returns -ENODEV if it did not run there, and -EDEADLK if
 * lockdep reported a fault meanwhile (it turns itself off then).
 */
int aurora_shim_mbox_irq_selftest(void (*fn)(void *), void *ctx)
{
	struct aurora_mbox_irq_test t = {
		.work = IRQ_WORK_INIT_HARD(aurora_mbox_irq_test_work),
		.fn = fn,
		.ctx = ctx,
	};
	int lockdep = READ_ONCE(debug_locks);

	raw_spin_lock_init(&t.lock);
	irq_work_queue(&t.work);
	irq_work_sync(&t.work);
	if (!t.hardirq)
		return -ENODEV;
	return READ_ONCE(debug_locks) == lockdep ? 0 : -EDEADLK;
}
#endif

struct aurora_hrtimer_ctx {
	struct hrtimer timer;
	spinlock_t lock;
	u64 (*fn)(void *);
	void *ctx;
	u64 rearm_ns;
	bool in_cb;
	bool disabled;
};

static enum hrtimer_restart aurora_hrtimer_trampoline(struct hrtimer *t)
{
	struct aurora_hrtimer_ctx *item =
		container_of(t, struct aurora_hrtimer_ctx, timer);
	unsigned long flags;
	u64 next_ns;
	bool disabled;

	spin_lock_irqsave(&item->lock, flags);
	disabled = item->disabled;
	item->rearm_ns = 0;
	if (!disabled)
		item->in_cb = true;
	spin_unlock_irqrestore(&item->lock, flags);
	if (disabled)
		return HRTIMER_NORESTART;

	next_ns = item->fn(item->ctx);

	spin_lock_irqsave(&item->lock, flags);
	item->in_cb = false;
	if (item->disabled) {
		item->rearm_ns = 0;
		spin_unlock_irqrestore(&item->lock, flags);
		return HRTIMER_NORESTART;
	}
	if (item->rearm_ns) {
		next_ns = next_ns ? min(next_ns, item->rearm_ns) : item->rearm_ns;
		item->rearm_ns = 0;
	}
	if (!next_ns) {
		spin_unlock_irqrestore(&item->lock, flags);
		return HRTIMER_NORESTART;
	}
	{
		ktime_t rel = ns_to_ktime(next_ns);

		/* A concurrent aurora_shim_hrtimer_arm() before trampoline entry
		 * locked item->lock may have already queued this timer.
		 */
		if (hrtimer_is_queued(t)) {
			if (ktime_compare(hrtimer_expires_remaining(t), rel) > 0)
				hrtimer_start(t, rel, HRTIMER_MODE_REL);
			spin_unlock_irqrestore(&item->lock, flags);
			return HRTIMER_NORESTART;
		}
		hrtimer_forward_now(t, rel);
	}
	spin_unlock_irqrestore(&item->lock, flags);
	return HRTIMER_RESTART;
}

void *aurora_shim_hrtimer_alloc(u64 (*fn)(void *), void *ctx)
{
	struct aurora_hrtimer_ctx *item;

	if (!fn)
		return NULL;
	item = kzalloc(sizeof(*item), GFP_KERNEL);
	if (!item)
		return NULL;
	spin_lock_init(&item->lock);
	/* Not _HARD: @fn and the trampoline take spinlock_t locks. */
	hrtimer_setup(&item->timer, aurora_hrtimer_trampoline, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	item->fn = fn;
	item->ctx = ctx;
	return item;
}

bool aurora_shim_hrtimer_arm(void *timer_ctx, u64 delay_ns)
{
	struct aurora_hrtimer_ctx *item = timer_ctx;
	unsigned long flags;
	bool armed = false;

	if (!item || !delay_ns)
		return false;
	spin_lock_irqsave(&item->lock, flags);
	if (!item->disabled) {
		ktime_t rel = ns_to_ktime(delay_ns);

		if (!hrtimer_active(&item->timer)) {
			item->rearm_ns = 0;
			hrtimer_start(&item->timer, rel, HRTIMER_MODE_REL);
		} else if (hrtimer_is_queued(&item->timer)) {
			if (ktime_compare(hrtimer_expires_remaining(&item->timer), rel) > 0) {
				if (hrtimer_try_to_cancel(&item->timer) >= 0) {
					item->rearm_ns = 0;
					hrtimer_start(&item->timer, rel, HRTIMER_MODE_REL);
				} else if (item->in_cb) {
					/* Callback started racing with cancel: latch rearm_ns. */
					item->rearm_ns = item->rearm_ns ?
						min(item->rearm_ns, delay_ns) : delay_ns;
				} else {
					/* Callback is entering or exiting outside item->lock:
					 * start directly so a NORESTART return cannot drop us.
					 */
					item->rearm_ns = 0;
					hrtimer_start(&item->timer, rel, HRTIMER_MODE_REL);
				}
			}
			/* Else: already queued to fire within <= rel, strictly after the
			 * caller's state publication; leave it untouched without latching
			 * an unnecessary extra rearm_ns.
			 */
		} else if (item->in_cb) {
			/* Callback is currently running and may have already snapshotted
			 * before the caller published new work: latch rearm_ns so returning
			 * NORESTART re-arms instead of dropping the request.
			 */
			item->rearm_ns = item->rearm_ns ?
				min(item->rearm_ns, delay_ns) : delay_ns;
		} else {
			/* Timer is active but outside item->in_cb (either entering before
			 * locking or returning NORESTART/RESTART after unlocking):
			 * rearm_ns may already have been consumed, so start directly.
			 */
			item->rearm_ns = 0;
			hrtimer_start(&item->timer, rel, HRTIMER_MODE_REL);
		}
		armed = true;
	}
	spin_unlock_irqrestore(&item->lock, flags);
	return armed;
}

void aurora_shim_hrtimer_cancel(void *timer_ctx)
{
	struct aurora_hrtimer_ctx *item = timer_ctx;
	unsigned long flags;

	if (!item)
		return;
	spin_lock_irqsave(&item->lock, flags);
	item->rearm_ns = 0;
	spin_unlock_irqrestore(&item->lock, flags);
	hrtimer_cancel(&item->timer);
}

void aurora_shim_hrtimer_disable(void *timer_ctx)
{
	struct aurora_hrtimer_ctx *item = timer_ctx;
	unsigned long flags;

	if (!item)
		return;
	spin_lock_irqsave(&item->lock, flags);
	item->disabled = true;
	item->rearm_ns = 0;
	spin_unlock_irqrestore(&item->lock, flags);
	hrtimer_cancel(&item->timer);
}

void aurora_shim_hrtimer_destroy(void *timer_ctx)
{
	struct aurora_hrtimer_ctx *item = timer_ctx;

	if (!item)
		return;
	aurora_shim_hrtimer_disable(item);
	kfree(item);
}

bool aurora_shim_max_cap_selftest(const unsigned long *caps, unsigned int nr,
				  u64 *mask_out)
{
	return aurora_select_max_cap_mask(caps, nr, mask_out);
}

void aurora_shim_cpu_capacity_bounds(u32 *max_non_top_out, u32 *top_out)
{
	unsigned long top = 0;
	unsigned long non_top = 0;
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		top = max(top, arch_scale_cpu_capacity(cpu));
	for_each_possible_cpu(cpu) {
		unsigned long cap = arch_scale_cpu_capacity(cpu);

		if (cap < top)
			non_top = max(non_top, cap);
	}
	if (max_non_top_out)
		*max_non_top_out = (u32)min_t(unsigned long, non_top,
					      SCHED_CAPACITY_SCALE);
	if (top_out)
		*top_out = (u32)min_t(unsigned long, top, SCHED_CAPACITY_SCALE);
}
