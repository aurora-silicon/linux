/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef AVD_QUEUE_INTERNAL_H_
#define AVD_QUEUE_INTERNAL_H_

#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/limits.h>

#include "avd-queue.h"

/*
 * The next submission number. It never wraps, but a tag holds only its low 28
 * bits, so skip the numbers whose tag would be 0 in slot 0.
 */
static inline u64 avd_seq_next(u64 *seq)
{
	if (!((u32)++*seq << 4))
		++*seq;
	return *seq;
}

/*
 * Caller serializes the pool. A tag repeats only 2^28 submissions later, long
 * after the frame that had it retired.
 */
static inline int avd_slot_reserve(struct avd_frame *f, struct avd_ctx *ctx,
				   u64 seq)
{
	if (f->state != AVD_FRAME_FREE)
		return -EBUSY;
	if (!seq)
		return -EINVAL;
	f->seq = seq;
	f->tag = ((u32)seq << 4) | f->idx;
	f->ctx = ctx;
	f->state = AVD_FRAME_RESERVED;
	f->dep = AVD_DEP_NONE;
	f->status = 0;
	f->hw_failed = false;
	f->vp_done = false;
	f->vp_retired = false;
	f->skip_vp_done = false;
	f->dst_fence = NULL;
	f->prog_words = 0;
	f->codec_priv = NULL;
	return 0;
}

/* A full inbox owns nothing: keep the prepared slot, tag and deadline. */
static inline void avd_slot_submit_result(struct avd_frame *f, int status)
{
	if (status == -EBUSY) {
		f->state = AVD_FRAME_RESERVED;
	} else if (status) {
		f->status = status;
		f->hw_failed = true;
		f->state = AVD_FRAME_DONE;
	}
}

static inline bool avd_slot_complete(struct avd_frame *f, u32 tag, int status)
{
	if (f->state != AVD_FRAME_SUBMITTED || f->tag != tag)
		return false;
	f->status = status;
	/* A frame that finishes after the watchdog blamed it for a reset stays blamed. */
	if (status)
		f->hw_failed = true;
	f->state = AVD_FRAME_DONE;
	return true;
}

static inline bool avd_slot_first(const struct avd_frame *pool,
				  const struct avd_frame *f)
{
	unsigned int i;

	for (i = 0; i < AVD_MAX_FRAMES; i++)
		if (pool[i].state != AVD_FRAME_FREE && pool[i].ctx == f->ctx &&
		    pool[i].seq < f->seq)
			return false;
	return true;
}

static inline bool avd_slot_expired(const struct avd_frame *f, unsigned long now)
{
	return (f->state == AVD_FRAME_SUBMITTED ||
		f->state == AVD_FRAME_RESERVED) && time_after_eq(now, f->deadline);
}

/* Of two overdue frames, the one to blame: one the decoder has, then the one due first. */
static inline bool avd_slot_blamed_before(const struct avd_frame *a,
					  const struct avd_frame *b)
{
	if (a->state != b->state)
		return a->state == AVD_FRAME_SUBMITTED;
	return time_before(a->deadline, b->deadline);
}

/* Posted frames may overlap, but never pass an earlier pending frame. */
static inline bool avd_slot_submit_first(const struct avd_frame *pool,
					 const struct avd_frame *f)
{
	unsigned int i;

	for (i = 0; i < AVD_MAX_FRAMES; i++)
		if ((pool[i].state == AVD_FRAME_RESERVED ||
		     pool[i].state == AVD_FRAME_PREPARING) &&
		    pool[i].ctx == f->ctx && pool[i].seq < f->seq)
			return false;
	return true;
}

static inline bool avd_inbox_full(unsigned int producer, unsigned int consumer)
{
	return ((producer + 1) & 7) == consumer;
}

#define AVD_VP_OVERLAP_HOLD 4U

/*
 * Decide whether a queued frame can safely omit AVDQ_FLAG_VP_DONE.
 * Single-frame non-pipelined playback skips the intermediate VP-done IRQ and
 * runs ops->vp_done() on the single PP completion; pipelined, multi-stream, or
 * recently overlapped contexts keep AVDQ_FLAG_VP_DONE armed so VP parsing
 * continues overlapping PP reconstruction without throughput loss.
 */
static inline bool avd_slot_should_skip_vp_done(bool has_vp_done_cb,
						unsigned int inflight,
						unsigned int ready_src_bufs,
						unsigned int *overlap_hold)
{
	if (!has_vp_done_cb)
		return false;
	if (inflight > 1 || ready_src_bufs > 1) {
		*overlap_hold = AVD_VP_OVERLAP_HOLD;
		return false;
	}
	if (*overlap_hold) {
		(*overlap_hold)--;
		return false;
	}
	return true;
}

static inline void avd_slot_note_retire_queue(unsigned int ready_src_bufs,
					      unsigned int *overlap_hold)
{
	if (ready_src_bufs > 0)
		*overlap_hold = AVD_VP_OVERLAP_HOLD;
}

#ifdef __KERNEL__
struct avd_apple_reply;
struct avd_dev;
struct device;
struct dma_buf;

bool avd_apple_complete_reply(struct avd_dev *avd,
			      const struct avd_apple_reply *reply);
unsigned int avd_frame_collect_dst_dbufs(struct avd_frame *f,
					 struct dma_buf **dbufs);
struct dma_fence *avd_create_dst_fence(struct device *dev,
				       struct dma_buf **dbufs,
				       unsigned int n_dbufs, u64 fence_context,
				       u64 fence_seqno);
void avd_frame_signal_dst_fence(struct avd_frame *f, int status);
#endif

#endif /* AVD_QUEUE_INTERNAL_H_ */
