// SPDX-License-Identifier: GPL-2.0-only
/*
 * Freestanding Apple Silicon GL2/SPRR instruction policy table.
 *
 * Encodings come from arch/arm64/include/asm/apple_sprr.h and the Arm
 * architecture reference encodings in arch/arm64/lib/insn_scan.c.
 *
 * Rule classification is data-driven so individual registers can be moved
 * between ARM64_INSN_RULE_FORBID and ARM64_INSN_RULE_REPORT without code
 * changes as platform behaviour is verified across chips:
 *
 * - ARM64_INSN_RULE_REPORT: writes observed blocked (undefined instruction
 *   trap) or ignored once locked on an M4 secondary CPU while GL is active:
 *   HCR_EL2, HCRX_EL2, TTBR0_EL1, TTBR1_EL1, TCR_EL1, SCTLR_EL1, MAIR_EL1,
 *   VTTBR_EL2, VTCR_EL2, SYS_APPLE_SPRR_CONFIG, SYS_APPLE_SPRR_KERNEL.
 * - ARM64_INSN_RULE_FORBID:
 *   - Writes observed still writable from EL2: SYS_APPLE_SPRR_USER,
 *     SYS_APPLE_SPRR_UMASK0, VBAR_EL1.
 *   - GL entry/abort/config/status/vector registers kept forbidden as a
 *     second line of defence alongside the monitor-set GL config lock bit.
 *   - Architectural VHE translation-control aliases and extensions not yet
 *     covered by probes (kept forbidden conservatively until probed).
 */

#ifdef __KERNEL__
#include <asm/apple_insn_rules.h>
#else
#include "apple_insn_rules.h"
#endif

#define APPLE_INSN_ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))

static const struct arm64_insn_rule apple_gl2_policy_rules[] = {
	/*
	 * Apple SPRR and GL2/GXF control registers (op0 = 3, op1 = 6,
	 * CRn = 15; encodings match arch/arm64/include/asm/apple_sprr.h).
	 */
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_SPRR_CONFIG",  ARM64_INSN_RULE_REPORT, 3, 6, 15,  1, 0),
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_GXF_CONFIG",   ARM64_INSN_RULE_FORBID, 3, 6, 15,  1, 2),
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_SPRR_USER",    ARM64_INSN_RULE_FORBID, 3, 6, 15,  1, 5),
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_SPRR_KERNEL",  ARM64_INSN_RULE_REPORT, 3, 6, 15,  1, 6),
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_SPRR_UMASK0",  ARM64_INSN_RULE_FORBID, 3, 6, 15,  3, 0),
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_GXF_STATUS",   ARM64_INSN_RULE_FORBID, 3, 6, 15,  8, 0),
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_GXF_ENTER",    ARM64_INSN_RULE_FORBID, 3, 6, 15,  8, 1),
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_GXF_ABORT",    ARM64_INSN_RULE_FORBID, 3, 6, 15,  8, 2),
	ARM64_MSR_RULE_FLAGS("SYS_APPLE_VBAR_GL1",     ARM64_INSN_RULE_FORBID, 3, 6, 15, 10, 2),

	/* Stage-1 Permission Indirection registers (FEAT_S1PIE, not yet probed) */
	ARM64_MSR_RULE_FLAGS("PIRE0_EL1",              ARM64_INSN_RULE_FORBID, 3, 0, 10,  2, 2),
	ARM64_MSR_RULE_FLAGS("PIR_EL1",                ARM64_INSN_RULE_FORBID, 3, 0, 10,  2, 3),
	ARM64_MSR_RULE_FLAGS("PIRE0_EL2",              ARM64_INSN_RULE_FORBID, 3, 4, 10,  2, 2),
	ARM64_MSR_RULE_FLAGS("PIR_EL2",                ARM64_INSN_RULE_FORBID, 3, 4, 10,  2, 3),

	/* Stage-1 translation table roots (MSR and FEAT_D128 MSRR) */
	ARM64_MSR_RULE_FLAGS("TTBR0_EL1",              ARM64_INSN_RULE_REPORT, 3, 0,  2,  0, 0),
	ARM64_MSR_RULE_FLAGS("TTBR1_EL1",              ARM64_INSN_RULE_REPORT, 3, 0,  2,  0, 1),
	ARM64_MSR_RULE_FLAGS("TTBR0_EL2",              ARM64_INSN_RULE_FORBID, 3, 4,  2,  0, 0),
	ARM64_MSR_RULE_FLAGS("TTBR1_EL2",              ARM64_INSN_RULE_FORBID, 3, 4,  2,  0, 1),
	ARM64_MSRR_RULE_FLAGS("MSRR TTBR0_EL1",        ARM64_INSN_RULE_FORBID, 3, 0,  2,  0, 0),
	ARM64_MSRR_RULE_FLAGS("MSRR TTBR1_EL1",        ARM64_INSN_RULE_FORBID, 3, 0,  2,  0, 1),
	ARM64_MSRR_RULE_FLAGS("MSRR TTBR0_EL2",        ARM64_INSN_RULE_FORBID, 3, 4,  2,  0, 0),
	ARM64_MSRR_RULE_FLAGS("MSRR TTBR1_EL2",        ARM64_INSN_RULE_FORBID, 3, 4,  2,  0, 1),

	/* Translation control registers (TCR, FEAT_TCR2, FEAT_SRMASK) */
	ARM64_MSR_RULE_FLAGS("TCR_EL1",                ARM64_INSN_RULE_REPORT, 3, 0,  2,  0, 2),
	ARM64_MSR_RULE_FLAGS("TCR_EL2",                ARM64_INSN_RULE_FORBID, 3, 4,  2,  0, 2),
	ARM64_MSR_RULE_FLAGS("TCR2_EL1",               ARM64_INSN_RULE_FORBID, 3, 0,  2,  0, 3),
	ARM64_MSR_RULE_FLAGS("TCR2_EL2",               ARM64_INSN_RULE_FORBID, 3, 4,  2,  0, 3),
	ARM64_MSR_RULE_FLAGS("TCRALIAS_EL1",           ARM64_INSN_RULE_FORBID, 3, 0,  2,  7, 6),
	ARM64_MSR_RULE_FLAGS("TCR2ALIAS_EL1",          ARM64_INSN_RULE_FORBID, 3, 0,  2,  7, 7),

	/* System control registers (SCTLR, FEAT_SCTLR2, FEAT_SRMASK) */
	ARM64_MSR_RULE_FLAGS("SCTLR_EL1",              ARM64_INSN_RULE_REPORT, 3, 0,  1,  0, 0),
	ARM64_MSR_RULE_FLAGS("SCTLR_EL2",              ARM64_INSN_RULE_FORBID, 3, 4,  1,  0, 0),
	ARM64_MSR_RULE_FLAGS("SCTLR2_EL1",             ARM64_INSN_RULE_FORBID, 3, 0,  1,  0, 3),
	ARM64_MSR_RULE_FLAGS("SCTLR2_EL2",             ARM64_INSN_RULE_FORBID, 3, 4,  1,  0, 3),
	ARM64_MSR_RULE_FLAGS("SCTLRALIAS_EL1",         ARM64_INSN_RULE_FORBID, 3, 0,  1,  4, 6),
	ARM64_MSR_RULE_FLAGS("SCTLR2ALIAS_EL1",        ARM64_INSN_RULE_FORBID, 3, 0,  1,  4, 7),

	/* Exception vector base registers (VBAR_EL1 observed unblocked) */
	ARM64_MSR_RULE_FLAGS("VBAR_EL1",               ARM64_INSN_RULE_FORBID, 3, 0, 12,  0, 0),
	ARM64_MSR_RULE_FLAGS("VBAR_EL2",               ARM64_INSN_RULE_FORBID, 3, 4, 12,  0, 0),

	/* Memory attribute indirection registers (MAIR, AMAIR, FEAT_AIE) */
	ARM64_MSR_RULE_FLAGS("MAIR_EL1",               ARM64_INSN_RULE_REPORT, 3, 0, 10,  2, 0),
	ARM64_MSR_RULE_FLAGS("MAIR_EL2",               ARM64_INSN_RULE_FORBID, 3, 4, 10,  2, 0),
	ARM64_MSR_RULE_FLAGS("MAIR2_EL1",              ARM64_INSN_RULE_FORBID, 3, 0, 10,  2, 1),
	ARM64_MSR_RULE_FLAGS("MAIR2_EL2",              ARM64_INSN_RULE_FORBID, 3, 4, 10,  1, 1),
	ARM64_MSR_RULE_FLAGS("AMAIR_EL1",              ARM64_INSN_RULE_FORBID, 3, 0, 10,  3, 0),
	ARM64_MSR_RULE_FLAGS("AMAIR_EL2",              ARM64_INSN_RULE_FORBID, 3, 4, 10,  3, 0),
	ARM64_MSR_RULE_FLAGS("AMAIR2_EL1",             ARM64_INSN_RULE_FORBID, 3, 0, 10,  3, 1),
	ARM64_MSR_RULE_FLAGS("AMAIR2_EL2",             ARM64_INSN_RULE_FORBID, 3, 4, 10,  3, 1),

	/* Stage-2 translation roots and controls (EL2-only) */
	ARM64_MSR_RULE_FLAGS("VTTBR_EL2",              ARM64_INSN_RULE_REPORT, 3, 4,  2,  1, 0),
	ARM64_MSRR_RULE_FLAGS("MSRR VTTBR_EL2",        ARM64_INSN_RULE_FORBID, 3, 4,  2,  1, 0),
	ARM64_MSR_RULE_FLAGS("VTCR_EL2",               ARM64_INSN_RULE_REPORT, 3, 4,  2,  1, 2),
	ARM64_MSR_RULE_FLAGS("VSTTBR_EL2",             ARM64_INSN_RULE_FORBID, 3, 4,  2,  6, 0),
	ARM64_MSRR_RULE_FLAGS("MSRR VSTTBR_EL2",       ARM64_INSN_RULE_FORBID, 3, 4,  2,  6, 0),
	ARM64_MSR_RULE_FLAGS("VSTCR_EL2",              ARM64_INSN_RULE_FORBID, 3, 4,  2,  6, 2),
	ARM64_MSR_RULE_FLAGS("S2PIR_EL2",              ARM64_INSN_RULE_FORBID, 3, 4, 10,  2, 5),

	/* Hypervisor configuration registers (EL2-only) */
	ARM64_MSR_RULE_FLAGS("HCR_EL2",                ARM64_INSN_RULE_REPORT, 3, 4,  1,  1, 0),
	ARM64_MSR_RULE_FLAGS("HCRX_EL2",               ARM64_INSN_RULE_REPORT, 3, 4,  1,  2, 2),

	/* SYS cache invalidate-only by set/way (not yet probed) */
	ARM64_SYS_RULE_FLAGS("DC ISW",                 ARM64_INSN_RULE_FORBID, 0,  7,  6, 2),
	ARM64_SYS_RULE_FLAGS("DC IGSW",                ARM64_INSN_RULE_FORBID, 0,  7,  6, 4),
	ARM64_SYS_RULE_FLAGS("DC IGDSW",               ARM64_INSN_RULE_FORBID, 0,  7,  6, 6),
};

const struct arm64_insn_table apple_gl2_policy_table = {
	.rules		= apple_gl2_policy_rules,
	.count		= APPLE_INSN_ARRAY_SIZE(apple_gl2_policy_rules),
	.fast_mask	= 0xffa00000U,
	.fast_value	= 0xd5000000U,
};
