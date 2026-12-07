// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/slab.h>

struct asahi_g17_rt_events {
	struct kthread_worker *worker;
	struct kthread_work work;
	void (*cb)(void *);
	void *ctx;
};

struct asahi_g17_rt_events *asahi_g17_rt_events_create(void (*cb)(void *), void *ctx);
void asahi_g17_rt_events_queue(struct asahi_g17_rt_events *rt);
void *asahi_g17_rt_events_destroy(struct asahi_g17_rt_events *rt);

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
	if (rt)
		kthread_queue_work(rt->worker, &rt->work);
}

void *asahi_g17_rt_events_destroy(struct asahi_g17_rt_events *rt)
{
	void *ctx;

	if (!rt)
		return NULL;
	ctx = rt->ctx;
	kthread_destroy_worker(rt->worker);
	kfree(rt);
	return ctx;
}
