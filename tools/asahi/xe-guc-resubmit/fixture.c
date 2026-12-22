// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host fixture for guc_exec_queue_start() in drivers/gpu/drm/xe/xe_guc_submit.c.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;

#define XE_FENCE_INITIAL_SEQNO (-127)
#define MAX_WIDTH 4
#define EXEC_QUEUE_FLAG_KERNEL (1U << 0)
#define KERNEL_JOB_TIMEOUT 5000

struct xe_lrc {
	struct {
		u32 tail;
	} ring;
	u32 hw_ring_head;
	u32 hw_ring_tail;
	s32 seqno;
	int refcount;
};

struct xe_sched_job_ptr {
	u32 head;
	u32 tail;
};

struct xe_sched_job {
	struct xe_sched_job_ptr ptrs[MAX_WIDTH];
};

struct xe_gpu_scheduler {
	struct {
		long timeout;
	} base;
	struct xe_sched_job *first_pending;
	int resubmit_calls;
	int start_calls;
	int resume_tdr_calls;
};

struct xe_guc_exec_queue {
	struct xe_gpu_scheduler sched;
};

struct xe_exec_queue {
	struct xe_guc_exec_queue *guc;
	u16 width;
	u32 flags;
	bool banned;
	struct xe_lrc *lrc[MAX_WIDTH];
};

static bool exec_queue_killed_or_banned_or_wedged(struct xe_exec_queue *q)
{
	return q->banned;
}

static long guc_exec_queue_job_timeout(struct xe_exec_queue *q)
{
	(void)q;
	return KERNEL_JOB_TIMEOUT;
}

static struct xe_sched_job *
xe_sched_first_pending_job(struct xe_gpu_scheduler *sched)
{
	return sched->first_pending;
}

static void trace_xe_exec_queue_resubmit(struct xe_exec_queue *q)
{
	(void)q;
}

static u32 xe_lrc_ring_head(struct xe_lrc *lrc)
{
	assert(lrc);
	return lrc->hw_ring_head;
}

static void xe_lrc_set_ring_head(struct xe_lrc *lrc, u32 head)
{
	assert(lrc);
	lrc->hw_ring_head = head;
}

static void xe_lrc_set_ring_tail(struct xe_lrc *lrc, u32 tail)
{
	assert(lrc);
	lrc->hw_ring_tail = tail;
}

static s32 xe_lrc_seqno(struct xe_lrc *lrc)
{
	assert(lrc);
	return lrc->seqno;
}

static struct xe_lrc *xe_exec_queue_get_lrc(struct xe_exec_queue *q, u16 idx)
{
	struct xe_lrc *lrc;

	assert(idx < q->width);
	lrc = q->lrc[idx];
	if (lrc)
		lrc->refcount++;
	return lrc;
}

static inline void xe_lrc_put(struct xe_lrc *lrc)
{
	if (lrc) {
		assert(lrc->refcount > 0);
		lrc->refcount--;
	}
}

static void xe_sched_resubmit_jobs(struct xe_gpu_scheduler *sched)
{
	sched->resubmit_calls++;
}

static void xe_sched_submission_start(struct xe_gpu_scheduler *sched)
{
	sched->start_calls++;
}

static void xe_sched_submission_resume_tdr(struct xe_gpu_scheduler *sched)
{
	sched->resume_tdr_calls++;
}

#include "extracted.c"

static void test_pending_after_completed_jobs(void)
{
	struct xe_lrc lrc0 = {
		.ring = { .tail = 0x1638 },
		.hw_ring_head = 0x1478,
		.hw_ring_tail = 0x1638,
		.seqno = 68,
		.refcount = 1,
	};
	/* Completed job 1 without switching out: hw_ring_head is still 0. */
	struct xe_lrc lrc1 = {
		.ring = { .tail = 0x120 },
		.hw_ring_head = 0,
		.hw_ring_tail = 0x120,
		.seqno = XE_FENCE_INITIAL_SEQNO,
		.refcount = 1,
	};
	struct xe_sched_job job = {
		.ptrs = {
			[0] = { .head = 0x15c8, .tail = 0x1638 },
			[1] = { .head = 0xa0, .tail = 0x120 },
		},
	};
	struct xe_guc_exec_queue guc_q = {
		.sched = { .first_pending = &job },
	};
	struct xe_exec_queue q = {
		.guc = &guc_q,
		.width = 2,
		.lrc = { &lrc0, &lrc1 },
	};

	guc_exec_queue_start(&q);

	assert(lrc0.ring.tail == 0x15c8);
	assert(lrc0.hw_ring_head == 0x15c8);
	assert(lrc0.hw_ring_tail == 0x15c8);

	assert(lrc1.ring.tail == 0xa0);
	assert(lrc1.hw_ring_head == 0xa0);
	assert(lrc1.hw_ring_tail == 0xa0);

	assert(guc_q.sched.resubmit_calls == 1);
	assert(guc_q.sched.start_calls == 1);
	assert(guc_q.sched.resume_tdr_calls == 1);
}

static void test_pending_first_job_preserves_preamble(void)
{
	/* 8-byte MI_ARB_ENABLE preamble, unstarted. */
	struct xe_lrc lrc8 = {
		.ring = { .tail = 0x80 },
		.hw_ring_head = 0,
		.hw_ring_tail = 0x80,
		.seqno = XE_FENCE_INITIAL_SEQNO - 1,
		.refcount = 1,
	};
	/* 24-byte MI_ARB_ENABLE + COMMON_SLICE_CHICKEN3 preamble, unstarted. */
	struct xe_lrc lrc24 = {
		.ring = { .tail = 0x90 },
		.hw_ring_head = 0,
		.hw_ring_tail = 0x90,
		.seqno = XE_FENCE_INITIAL_SEQNO - 1,
		.refcount = 1,
	};
	struct xe_sched_job job = {
		.ptrs = {
			[0] = { .head = 8, .tail = 0x80 },
			[1] = { .head = 24, .tail = 0x90 },
		},
	};
	struct xe_guc_exec_queue guc_q = {
		.sched = { .first_pending = &job },
	};
	struct xe_exec_queue q = {
		.guc = &guc_q,
		.width = 2,
		.lrc = { &lrc8, &lrc24 },
	};

	guc_exec_queue_start(&q);

	/* Software ring tail rewinds to job head; HW head/tail stay at 0. */
	assert(lrc8.ring.tail == 8);
	assert(lrc8.hw_ring_head == 0);
	assert(lrc8.hw_ring_tail == 0);

	assert(lrc24.ring.tail == 24);
	assert(lrc24.hw_ring_head == 0);
	assert(lrc24.hw_ring_tail == 0);
}

static void test_pending_first_job_after_preamble_consumed(void)
{
	/* First job preempted mid-batch: RING_HEAD already past 0. */
	struct xe_lrc lrc = {
		.ring = { .tail = 0x80 },
		.hw_ring_head = 0x20,
		.hw_ring_tail = 0x80,
		.seqno = XE_FENCE_INITIAL_SEQNO - 1,
		.refcount = 1,
	};
	struct xe_sched_job job = {
		.ptrs = {
			[0] = { .head = 24, .tail = 0x80 },
		},
	};
	struct xe_guc_exec_queue guc_q = {
		.sched = { .first_pending = &job },
	};
	struct xe_exec_queue q = {
		.guc = &guc_q,
		.width = 1,
		.lrc = { &lrc },
	};

	guc_exec_queue_start(&q);

	assert(lrc.ring.tail == 24);
	assert(lrc.hw_ring_head == 24);
	assert(lrc.hw_ring_tail == 24);
}

static void test_idle_queue_completed_advances_ring_head(void)
{
	/* Completed jobs, never switched out (stale RING_HEAD == 0). */
	struct xe_lrc lrc0 = {
		.ring = { .tail = 0x1638 },
		.hw_ring_head = 0,
		.hw_ring_tail = 0x1638,
		.seqno = XE_FENCE_INITIAL_SEQNO,
		.refcount = 1,
	};
	/* Completed jobs, stale RING_HEAD at an earlier completed job. */
	struct xe_lrc lrc1 = {
		.ring = { .tail = 0x1800 },
		.hw_ring_head = 0x1478,
		.hw_ring_tail = 0x1800,
		.seqno = 42,
		.refcount = 1,
	};
	struct xe_guc_exec_queue guc_q = {
		.sched = { .first_pending = NULL },
	};
	struct xe_exec_queue q = {
		.guc = &guc_q,
		.width = 2,
		.lrc = { &lrc0, &lrc1 },
	};

	guc_exec_queue_start(&q);

	assert(lrc0.hw_ring_head == 0x1638);
	assert(lrc0.hw_ring_tail == 0x1638);
	assert(lrc0.refcount == 1);

	assert(lrc1.hw_ring_head == 0x1800);
	assert(lrc1.hw_ring_tail == 0x1800);
	assert(lrc1.refcount == 1);
}

static void test_idle_fresh_queue_preserves_preamble(void)
{
	struct xe_lrc lrc = {
		.ring = { .tail = 24 },
		.hw_ring_head = 0,
		.hw_ring_tail = 0,
		.seqno = XE_FENCE_INITIAL_SEQNO - 1,
		.refcount = 1,
	};
	struct xe_guc_exec_queue guc_q = {
		.sched = { .first_pending = NULL },
	};
	struct xe_exec_queue q = {
		.guc = &guc_q,
		.width = 1,
		.lrc = { &lrc },
	};

	guc_exec_queue_start(&q);

	assert(lrc.hw_ring_head == 0);
	assert(lrc.hw_ring_tail == 0);
	assert(lrc.ring.tail == 24);
	assert(lrc.refcount == 1);
}

static void test_idle_queue_skips_null_lrc_during_init(void)
{
	struct xe_lrc lrc0 = {
		.ring = { .tail = 0x200 },
		.hw_ring_head = 0x100,
		.hw_ring_tail = 0x200,
		.seqno = 5,
		.refcount = 1,
	};
	struct xe_guc_exec_queue guc_q = {
		.sched = { .first_pending = NULL },
	};
	struct xe_exec_queue q = {
		.guc = &guc_q,
		.width = 2,
		.lrc = { &lrc0, NULL },
	};

	guc_exec_queue_start(&q);

	assert(lrc0.hw_ring_head == 0x200);
	assert(lrc0.hw_ring_tail == 0x200);
	assert(lrc0.refcount == 1);
}

static void test_banned_queue_untouched(void)
{
	struct xe_lrc lrc = {
		.ring = { .tail = 0x1638 },
		.hw_ring_head = 0x1478,
		.hw_ring_tail = 0x1638,
		.seqno = 68,
		.refcount = 1,
	};
	struct xe_guc_exec_queue guc_q = {
		.sched = { .first_pending = NULL },
	};
	struct xe_exec_queue q = {
		.guc = &guc_q,
		.width = 1,
		.banned = true,
		.lrc = { &lrc },
	};

	guc_exec_queue_start(&q);

	assert(lrc.hw_ring_head == 0x1478);
	assert(lrc.hw_ring_tail == 0x1638);
	assert(guc_q.sched.resubmit_calls == 0);
	assert(guc_q.sched.start_calls == 1);
	assert(guc_q.sched.resume_tdr_calls == 1);
}

/* A TDR zeroes the timeout. The restart restores it for kernel queues only. */
static void test_kernel_queue_timeout_restored(void)
{
	struct xe_guc_exec_queue guc_q = { 0 };
	struct xe_exec_queue q = {
		.guc = &guc_q,
		.flags = EXEC_QUEUE_FLAG_KERNEL,
	};

	guc_exec_queue_start(&q);
	assert(guc_q.sched.base.timeout == KERNEL_JOB_TIMEOUT);

	guc_q.sched.base.timeout = 0;
	q.flags = 0;
	guc_exec_queue_start(&q);
	assert(guc_q.sched.base.timeout == 0);

	q.flags = EXEC_QUEUE_FLAG_KERNEL;
	q.banned = true;
	guc_exec_queue_start(&q);
	assert(guc_q.sched.base.timeout == 0);
}

int main(void)
{
	test_pending_after_completed_jobs();
	test_pending_first_job_preserves_preamble();
	test_pending_first_job_after_preamble_consumed();
	test_idle_queue_completed_advances_ring_head();
	test_idle_fresh_queue_preserves_preamble();
	test_idle_queue_skips_null_lrc_during_init();
	test_banned_queue_untouched();
	test_kernel_queue_timeout_restored();
	puts("ok: xe-guc-resubmit host tests passed");
	return 0;
}
