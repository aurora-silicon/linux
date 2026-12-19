// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;

#define REG_BIT(n) (1U << (n))
#define REG_GENMASK(h, l) (((~0U) - (1U << (l)) + 1) & (~0U >> (31 - (h))))
#define REG_FIELD_PREP(mask, val) (((u32)(val) << __builtin_ctz(mask)) & (mask))
#define __MI_INSTR(op) ((u32)(op) << 23)
#define XE_INSTR_NUM_DW(n) ((u32)((n) - 2))

struct xe_lrc {
	u32 ggtt_addr;
};

static u32 xe_lrc_ggtt_addr(struct xe_lrc *lrc)
{
	return lrc->ggtt_addr;
}

#include "extracted.h"

int main(void)
{
	struct xe_lrc lrc = { .ggtt_addr = 0x00704000U };
	u32 dw[32];
	int n;
	int k;

	assert(RING_CALL_OK == 1);
	assert(AFTER_USER_INTR_OK == 1);
	assert(GUC_WA_OK == 1);
	assert(WA_RULE_OK == 1);
	assert(MAX_JOB_SIZE_DW >= 76);

	memset(dw, 0xaa, sizeof(dw));
	n = emit_ccs_hold_switchout(&lrc, dw, 0);
	assert(n == 17);

	/* Bit-for-bit match to i915 MI_ATOMIC_INLINE | GGTT | CS_STALL | MOVE */
	assert(dw[0] == 0x17c60409U);
	assert(dw[1] == 0x00704540U);
	assert(dw[2] == 0U);
	assert(dw[3] == 1U);
	for (k = 4; k < 12; k++)
		assert(dw[k] == 0U);

	/* 5-DW Gen12+ MI_SEMAPHORE_WAIT | GGTT | POLL | SAD_EQ_SDD, val=0 */
	assert(dw[12] == (MI_SEMAPHORE_WAIT | MI_SEMW_GGTT | MI_SEMW_POLL |
			  MI_SEMW_COMPARE(SAD_EQ_SDD)));
	assert(dw[13] == 0U);
	assert(dw[14] == 0x00704540U);
	assert(dw[15] == 0U);
	assert(dw[16] == 0U);

	puts("xe-dg2-hold-ccs: PASS");
	return 0;
}
