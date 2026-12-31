// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;

#define BIT(nr) (1U << (nr))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define XE_GUC_ACTION_TLB_INVALIDATION 0x7000
#define XE_GUC_TLB_INVAL_FULL 0x0
#define XE_GUC_TLB_INVAL_GUC 0x3
#define XE_GUC_TLB_INVAL_TYPE_SHIFT 0
#define XE_GUC_TLB_INVAL_MODE_HEAVY 0x0
#define XE_GUC_TLB_INVAL_MODE_SHIFT 8
#define XE_GUC_TLB_INVAL_FLUSH_CACHE BIT(31)
#define MAKE_INVAL_OP(type) \
	(((type) << XE_GUC_TLB_INVAL_TYPE_SHIFT) | \
	 (XE_GUC_TLB_INVAL_MODE_HEAVY << XE_GUC_TLB_INVAL_MODE_SHIFT) | \
	 XE_GUC_TLB_INVAL_FLUSH_CACHE)

#define ERR_PTR(err) ((void *)(intptr_t)(err))

static int g_warn_calls;

#define xe_gt_WARN(gt, cond, fmt, ...) do { \
	(void)(gt); (void)(fmt); \
	if (cond) \
		g_warn_calls++; \
} while (0)

struct xe_guc {
	struct {
		bool enabled;
	} submission_state;
};

struct xe_tlb_inval {
	void *private;
};

struct xe_gt {
	struct xe_tlb_inval tlb_inval;
};

static int g_ggtt_calls;
static int g_full_calls;
static int g_full_ret;
static int g_send_calls;
static int g_send_ret;
static u32 g_last_action[3];
static int g_last_len;

static int send_tlb_inval(struct xe_guc *guc, const u32 *action, int len)
{
	(void)guc;
	g_send_calls++;
	g_last_len = len;
	assert(len == 3);
	memcpy(g_last_action, action, sizeof(g_last_action));
	return g_send_ret;
}

static int xe_tlb_inval_ggtt(struct xe_tlb_inval *tlb_inval)
{
	(void)tlb_inval;
	g_ggtt_calls++;
	return 0;
}

static int __attribute__((unused))
xe_tlb_inval_ggtt_full(struct xe_tlb_inval *tlb_inval)
{
	(void)tlb_inval;
	g_full_calls++;
	return g_full_ret;
}

#include "extracted.c"

int main(void)
{
	struct xe_guc guc = {
		.submission_state = { .enabled = true },
	};
	struct xe_gt gt = {
		.tlb_inval = { .private = &guc },
	};

	/* 1. send_tlb_inval_ggtt_full sends FULL invalidation when submission is active. */
	g_send_calls = 0;
	g_send_ret = 0;
	memset(g_last_action, 0, sizeof(g_last_action));
	assert(send_tlb_inval_ggtt_full(&gt.tlb_inval, 0x42) == 0);
	assert(g_send_calls == 1);
	assert(g_last_len == 3);
	assert(g_last_action[0] == XE_GUC_ACTION_TLB_INVALIDATION);
	assert(g_last_action[1] == 0x42);
	assert(g_last_action[2] == MAKE_INVAL_OP(XE_GUC_TLB_INVAL_FULL));

	/* 2. send_tlb_inval_ggtt_full returns -ECANCELED when submission is inactive. */
	guc.submission_state.enabled = false;
	g_send_calls = 0;
	assert(send_tlb_inval_ggtt_full(&gt.tlb_inval, 0x43) == -ECANCELED);
	assert(g_send_calls == 0);

	/* 3. -ENODEV and -ENOTRECOVERABLE map to -ECANCELED; other errors propagate. */
	guc.submission_state.enabled = true;
	g_send_ret = -ENODEV;
	assert(send_tlb_inval_ggtt_full(&gt.tlb_inval, 0x44) == -ECANCELED);
	g_send_ret = -ENOTRECOVERABLE;
	assert(send_tlb_inval_ggtt_full(&gt.tlb_inval, 0x45) == -ECANCELED);
	g_send_ret = -EIO;
	assert(send_tlb_inval_ggtt_full(&gt.tlb_inval, 0x46) == -EIO);
	g_send_ret = 0;

	/* 4. ggtt_invalidate_gt_tlb invalidates both GuC GGTT and GT engine TLBs. */
	g_ggtt_calls = 0;
	g_full_calls = 0;
	g_full_ret = 0;
	g_warn_calls = 0;
	ggtt_invalidate_gt_tlb(&gt);
	assert(g_ggtt_calls == 1);
	assert(g_full_calls == 1);
	assert(g_warn_calls == 0);

	/* 5. -EOPNOTSUPP from backends without ggtt_full does not warn; real errors do. */
	g_full_ret = -EOPNOTSUPP;
	ggtt_invalidate_gt_tlb(&gt);
	assert(g_warn_calls == 0);
	g_full_ret = -EIO;
	ggtt_invalidate_gt_tlb(&gt);
	assert(g_warn_calls == 1);
	g_full_ret = 0;

	/* 6. NULL gt is a safe no-op. */
	ggtt_invalidate_gt_tlb(NULL);
	assert(g_ggtt_calls == 3);
	assert(g_full_calls == 3);

	puts("ok: xe-ggtt-tlb host tests passed");
	return 0;
}
