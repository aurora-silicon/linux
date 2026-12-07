// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

struct asahi_g17_rt_events {
	spinlock_t lock;
	bool stopping;
	struct kthread_worker *worker;
	struct kthread_work work;
	void (*cb)(void *);
	void *ctx;
};

struct asahi_g17_rt_events *asahi_g17_rt_events_create(void (*cb)(void *), void *ctx);
void asahi_g17_rt_events_queue(struct asahi_g17_rt_events *rt);
void *asahi_g17_rt_events_stop(struct asahi_g17_rt_events *rt);
void asahi_g17_rt_events_free(struct asahi_g17_rt_events *rt);

static void asahi_g17_rt_events_work(struct kthread_work *work)
{
	struct asahi_g17_rt_events *rt =
		container_of(work, struct asahi_g17_rt_events, work);

	rt->cb(rt->ctx);
}

struct asahi_g17_rt_events *asahi_g17_rt_events_create(void (*cb)(void *), void *ctx)
{
	struct asahi_g17_rt_events *rt;

	rt = kzalloc(sizeof(*rt), GFP_KERNEL);
	if (!rt)
		return NULL;
	spin_lock_init(&rt->lock);
	rt->stopping = false;
	rt->cb = cb;
	rt->ctx = ctx;
	kthread_init_work(&rt->work, asahi_g17_rt_events_work);
	rt->worker = kthread_create_worker(0, "aurora_g17_rt_ev");
	if (IS_ERR(rt->worker)) {
		kfree(rt);
		return NULL;
	}
	sched_set_fifo_low(rt->worker->task);
	wake_up_process(rt->worker->task);
	return rt;
}

void asahi_g17_rt_events_queue(struct asahi_g17_rt_events *rt)
{
	unsigned long flags;

	if (!rt)
		return;
	spin_lock_irqsave(&rt->lock, flags);
	if (!rt->stopping && rt->worker)
		kthread_queue_work(rt->worker, &rt->work);
	spin_unlock_irqrestore(&rt->lock, flags);
}

void *asahi_g17_rt_events_stop(struct asahi_g17_rt_events *rt)
{
	struct kthread_worker *worker;
	void *ctx = NULL;
	unsigned long flags;

	if (!rt)
		return NULL;
	spin_lock_irqsave(&rt->lock, flags);
	rt->stopping = true;
	worker = rt->worker;
	rt->worker = NULL;
	spin_unlock_irqrestore(&rt->lock, flags);
	if (worker) {
		kthread_destroy_worker(worker);
		ctx = rt->ctx;
		rt->ctx = NULL;
	}
	return ctx;
}

void asahi_g17_rt_events_free(struct asahi_g17_rt_events *rt)
{
	if (!rt)
		return;
	asahi_g17_rt_events_stop(rt);
	kfree(rt);
}
