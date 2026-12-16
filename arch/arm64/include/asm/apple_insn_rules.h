/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Freestanding Apple Silicon GL2/SPRR instruction policy table.
 *
 * Shared between the Linux kernel, host build-time verification tools,
 * and freestanding GL2 monitor code. Keep this header free of kernel-only
 * dependencies when built outside __KERNEL__.
 */
#ifndef __ASM_APPLE_INSN_RULES_H
#define __ASM_APPLE_INSN_RULES_H

#ifdef __KERNEL__
#include <asm/insn_scan.h>
#else
#include "insn_scan.h"
#endif

/*
 * Combined Apple Silicon GL2/SPRR and VHE instruction policy table.
 *
 * Classifies writes to Apple SPRR/GXF system registers and architectural EL2
 * VHE translation-control registers into ARM64_INSN_RULE_FORBID (not blocked
 * by hardware, GL defence-in-depth, or not yet probed) and
 * ARM64_INSN_RULE_REPORT (observed blocked or locked by hardware while GL is
 * active). Reclassifying any register after further platform probes only
 * changes its flags entry in this table.
 */
extern const struct arm64_insn_table apple_gl2_policy_table;

#endif /* __ASM_APPLE_INSN_RULES_H */
