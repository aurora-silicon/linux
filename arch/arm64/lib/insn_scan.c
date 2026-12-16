// SPDX-License-Identifier: GPL-2.0-only
/*
 * Freestanding AArch64 table-driven instruction scanner and architectural
 * VHE translation-control forbidden-instruction table.
 *
 * Compiled into the Linux kernel, host build-time verification tools,
 * and freestanding hypervisor/monitor binaries without kernel or libc
 * dependencies.
 */

#ifdef __KERNEL__
#include <asm/insn_scan.h>
#else
#include "insn_scan.h"
#endif

#define ARM64_INSN_SCAN_ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))

/*
 * Architectural forbidden instructions for an EL2 VHE (HCR_EL2.E2H == 1)
 * host kernel whose translation tables and MMU controls are enforced by a
 * higher-privilege monitor or hypervisor:
 *
 * - _EL1 (op1 = 0) encodings of VHE-redirected registers transparently write
 *   the host _EL2 register at EL2 when E2H == 1, so both _EL1 and _EL2
 *   encodings are included.
 * - _EL12 (op1 = 5) encodings access the architectural EL1 register bank
 *   under VHE, never the host EL2 register bank. With HCR_EL2, VTTBR_EL2,
 *   and VTCR_EL2 protected, EL1 cannot run when TGE == 1 (ERET to EL1 is an
 *   Illegal Exception Return) and can only run under monitor-enforced
 *   stage-2 isolation when KVM enters a guest, where the guest already
 *   controls its own EL1 registers. _EL12 writes are therefore omitted.
 * - FEAT_SRMASK masked aliases (*ALIAS_EL1) redirect to EL2 under VHE and
 *   are included.
 * - FEAT_D128 128-bit MSRR forms for translation table base registers write
 *   the same roots as MSR and are included.
 * - MSR (immediate) PSTATE forms (SPSel, DAIFSet/Clr, PAN, UAO, SSBS, DIT,
 *   TCO, SVCR, ALLINT, PM) do not modify translation tables, permissions,
 *   VBAR, MAIR, stage-2, or HCR_EL2 and are omitted.
 * - SYS DC ISW/IGSW/IGDSW invalidate cache lines by set/way without writeback
 *   or VA permission checks, which could discard dirty monitor or page-table
 *   cache lines; DC CISW cleans before invalidating and DC IVAC checks VA
 *   write permission, so only the set/way invalidate-only forms are included.
 */
static const struct arm64_insn_rule arm64_vhe_sysreg_rules[] = {
	/* Stage-1 Permission Indirection registers (FEAT_S1PIE) */
	ARM64_MSR_RULE("PIRE0_EL1",              3, 0, 10,  2, 2),
	ARM64_MSR_RULE("PIR_EL1",                3, 0, 10,  2, 3),
	ARM64_MSR_RULE("PIRE0_EL2",              3, 4, 10,  2, 2),
	ARM64_MSR_RULE("PIR_EL2",                3, 4, 10,  2, 3),

	/* Stage-1 translation table roots (MSR and FEAT_D128 MSRR) */
	ARM64_MSR_RULE("TTBR0_EL1",              3, 0,  2,  0, 0),
	ARM64_MSR_RULE("TTBR1_EL1",              3, 0,  2,  0, 1),
	ARM64_MSR_RULE("TTBR0_EL2",              3, 4,  2,  0, 0),
	ARM64_MSR_RULE("TTBR1_EL2",              3, 4,  2,  0, 1),
	ARM64_MSRR_RULE("MSRR TTBR0_EL1",        3, 0,  2,  0, 0),
	ARM64_MSRR_RULE("MSRR TTBR1_EL1",        3, 0,  2,  0, 1),
	ARM64_MSRR_RULE("MSRR TTBR0_EL2",        3, 4,  2,  0, 0),
	ARM64_MSRR_RULE("MSRR TTBR1_EL2",        3, 4,  2,  0, 1),

	/* Translation control registers (TCR, FEAT_TCR2, FEAT_SRMASK) */
	ARM64_MSR_RULE("TCR_EL1",                3, 0,  2,  0, 2),
	ARM64_MSR_RULE("TCR_EL2",                3, 4,  2,  0, 2),
	ARM64_MSR_RULE("TCR2_EL1",               3, 0,  2,  0, 3),
	ARM64_MSR_RULE("TCR2_EL2",               3, 4,  2,  0, 3),
	ARM64_MSR_RULE("TCRALIAS_EL1",           3, 0,  2,  7, 6),
	ARM64_MSR_RULE("TCR2ALIAS_EL1",          3, 0,  2,  7, 7),

	/* System control registers (SCTLR, FEAT_SCTLR2, FEAT_SRMASK) */
	ARM64_MSR_RULE("SCTLR_EL1",              3, 0,  1,  0, 0),
	ARM64_MSR_RULE("SCTLR_EL2",              3, 4,  1,  0, 0),
	ARM64_MSR_RULE("SCTLR2_EL1",             3, 0,  1,  0, 3),
	ARM64_MSR_RULE("SCTLR2_EL2",             3, 4,  1,  0, 3),
	ARM64_MSR_RULE("SCTLRALIAS_EL1",         3, 0,  1,  4, 6),
	ARM64_MSR_RULE("SCTLR2ALIAS_EL1",        3, 0,  1,  4, 7),

	/* Exception vector base registers */
	ARM64_MSR_RULE("VBAR_EL1",               3, 0, 12,  0, 0),
	ARM64_MSR_RULE("VBAR_EL2",               3, 4, 12,  0, 0),

	/* Memory attribute indirection registers (MAIR, AMAIR, FEAT_AIE) */
	ARM64_MSR_RULE("MAIR_EL1",               3, 0, 10,  2, 0),
	ARM64_MSR_RULE("MAIR_EL2",               3, 4, 10,  2, 0),
	ARM64_MSR_RULE("MAIR2_EL1",              3, 0, 10,  2, 1),
	ARM64_MSR_RULE("MAIR2_EL2",              3, 4, 10,  1, 1),
	ARM64_MSR_RULE("AMAIR_EL1",              3, 0, 10,  3, 0),
	ARM64_MSR_RULE("AMAIR_EL2",              3, 4, 10,  3, 0),
	ARM64_MSR_RULE("AMAIR2_EL1",             3, 0, 10,  3, 1),
	ARM64_MSR_RULE("AMAIR2_EL2",             3, 4, 10,  3, 1),

	/* Stage-2 translation roots and controls (EL2-only) */
	ARM64_MSR_RULE("VTTBR_EL2",              3, 4,  2,  1, 0),
	ARM64_MSRR_RULE("MSRR VTTBR_EL2",        3, 4,  2,  1, 0),
	ARM64_MSR_RULE("VTCR_EL2",               3, 4,  2,  1, 2),
	ARM64_MSR_RULE("VSTTBR_EL2",             3, 4,  2,  6, 0),
	ARM64_MSRR_RULE("MSRR VSTTBR_EL2",       3, 4,  2,  6, 0),
	ARM64_MSR_RULE("VSTCR_EL2",              3, 4,  2,  6, 2),
	ARM64_MSR_RULE("S2PIR_EL2",              3, 4, 10,  2, 5),

	/* Hypervisor configuration registers (EL2-only) */
	ARM64_MSR_RULE("HCR_EL2",                3, 4,  1,  1, 0),
	ARM64_MSR_RULE("HCRX_EL2",               3, 4,  1,  2, 2),

	/* SYS cache invalidate-only by set/way (no VA permission check) */
	ARM64_SYS_RULE("DC ISW",                 0,  7,  6, 2),
	ARM64_SYS_RULE("DC IGSW",                0,  7,  6, 4),
	ARM64_SYS_RULE("DC IGDSW",               0,  7,  6, 6),
};

const struct arm64_insn_table arm64_vhe_sysreg_forbidden_table = {
	.rules		= arm64_vhe_sysreg_rules,
	.count		= ARM64_INSN_SCAN_ARRAY_SIZE(arm64_vhe_sysreg_rules),
	.fast_mask	= 0xffa00000U,
	.fast_value	= 0xd5000000U,
};

static inline uint32_t arm64_insn_read_le32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

const struct arm64_insn_rule *
arm64_insn_match_table(uint32_t insn, const struct arm64_insn_table *table,
		       uint32_t flag_mask)
{
	size_t i;

	if (!table || !table->rules || !table->count || !flag_mask)
		return NULL;

	if (table->fast_mask &&
	    (insn & table->fast_mask) != table->fast_value)
		return NULL;

	for (i = 0; i < table->count; i++) {
		const struct arm64_insn_rule *rule = &table->rules[i];

		if (!(rule->flags & flag_mask))
			continue;
		if ((insn & rule->mask) == rule->value)
			return rule;
	}

	return NULL;
}

const struct arm64_insn_rule *
arm64_insn_match_tables(uint32_t insn,
			const struct arm64_insn_table *const *tables,
			size_t nr_tables, uint32_t flag_mask)
{
	size_t t;

	if (!tables || !nr_tables || !flag_mask)
		return NULL;

	for (t = 0; t < nr_tables; t++) {
		const struct arm64_insn_rule *rule;

		rule = arm64_insn_match_table(insn, tables[t], flag_mask);
		if (rule)
			return rule;
	}

	return NULL;
}

bool arm64_insn_scan_tables(const void *buf, size_t len,
			    const struct arm64_insn_table *const *tables,
			    size_t nr_tables, uint32_t flag_mask,
			    struct arm64_insn_scan_hit *hit)
{
	const uint8_t *bytes = (const uint8_t *)buf;
	size_t off;

	if (!buf || !tables || !nr_tables || !flag_mask)
		return false;

	for (off = 0; off + 4 <= len; off += 4) {
		uint32_t insn = arm64_insn_read_le32(bytes + off);
		const struct arm64_insn_rule *rule;

		rule = arm64_insn_match_tables(insn, tables, nr_tables,
					       flag_mask);
		if (rule) {
			if (hit) {
				hit->offset = off;
				hit->insn = insn;
				hit->rule = rule;
			}
			return true;
		}
	}

	return false;
}

bool arm64_insn_scan_table(const void *buf, size_t len,
			   const struct arm64_insn_table *table,
			   uint32_t flag_mask,
			   struct arm64_insn_scan_hit *hit)
{
	return arm64_insn_scan_tables(buf, len, &table, 1, flag_mask, hit);
}
