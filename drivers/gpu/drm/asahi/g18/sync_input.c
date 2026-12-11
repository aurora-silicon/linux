// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <linux/dma-fence.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/wait.h>

int asahi_g18_wait_foreign_fences(struct dma_fence *head,
				  const struct dma_fence_ops *own);
int asahi_g18_fence_error(struct dma_fence *head);
void asahi_g18_event_wait_init(wait_queue_head_t *wq);
void asahi_g18_event_wake(wait_queue_head_t *wq);
void asahi_g18_event_wait_us(wait_queue_head_t *wq, const u64 *seq,
			     u64 seen, s64 timeout_us);

/*
 * Wait, interruptibly, for every fence of @head, inside chains and arrays
 * too, whose ops are not @own. A signalled fence has no ops left and its
 * wait returns at once. Returns 0 or -ERESTARTSYS.
 */
int asahi_g18_wait_foreign_fences(struct dma_fence *head,
				  const struct dma_fence_ops *own)
{
	struct dma_fence_unwrap cursor;
	struct dma_fence *fence;

	dma_fence_unwrap_for_each(fence, &cursor, head) {
		long error;

		if (rcu_access_pointer(fence->ops) == own)
			continue;
		error = dma_fence_wait(fence, true);
		if (error) {
			/* The walk holds a reference on its container. */
			dma_fence_put(cursor.chain);
			return error;
		}
	}
	return 0;
}

/*
 * The first error of a signalled fence of @head, inside chains and arrays
 * too, or 0. A container does not carry its fences' errors: a
 * dma_fence_chain (a timeline point) never copies them, and a
 * dma_fence_array whose signalling was never enabled clears its pending
 * error when it is found signalled. So each fence the walk reaches is
 * checked itself. Of a timeline, the walk reaches only the head point:
 * dma_fence_chain_walk() unlinks the earlier points that have signalled, and
 * a job's inputs have all signalled when it runs, so an error on an earlier
 * point is not seen.
 */
int asahi_g18_fence_error(struct dma_fence *head)
{
	struct dma_fence_unwrap cursor;
	struct dma_fence *fence;

	dma_fence_unwrap_for_each(fence, &cursor, head) {
		int status = dma_fence_get_status(fence);

		if (status < 0) {
			/* The walk holds a reference on its container. */
			dma_fence_put(cursor.chain);
			return status;
		}
	}
	return 0;
}

/*
 * IRQ-safe RTKit event waitqueue helpers for G18 job retirement.
 *
 * Callers publish an AcqRel increment to @seq before calling
 * asahi_g18_event_wake() from hard-IRQ RTKit callbacks. Waiters snapshot @seq
 * before polling the firmware rings and sleep until @seq advances or
 * @timeout_us elapses.
 */
void asahi_g18_event_wait_init(wait_queue_head_t *wq)
{
	init_waitqueue_head(wq);
}

void asahi_g18_event_wake(wait_queue_head_t *wq)
{
	wake_up_all(wq);
}

void asahi_g18_event_wait_us(wait_queue_head_t *wq, const u64 *seq,
			     u64 seen, s64 timeout_us)
{
	if (timeout_us <= 0)
		return;
	/* Pairs with AcqRel fetch_add in G18EventWait::wake() before wake_up_all(). */
	wait_event_hrtimeout(*wq, smp_load_acquire(seq) != seen,
			     ns_to_ktime((u64)timeout_us * NSEC_PER_USEC));
}
