/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/linkage.h>
#include <asm/assembler.h>
#include <asm/sysreg.h>

/*
 * Assembly-safe pass-through callbacks for the cold PAC-disabled entry/exit
 * paths. Interrupts are masked; only x0 and x1 are clobbered.
 */
SYM_CODE_START(vmsa_ops_debug_entry_set_enia)
	bti	j
	mrs	x0, sctlr_el1
	orr	x0, x0, #SCTLR_ELx_ENIA
	msr	sctlr_el1, x0
	adr_this_cpu x0, vmsa_ops_debug_stats, x1
	ldr	x1, [x0, #0]
	add	x1, x1, #1
	str	x1, [x0, #0]
	ret
SYM_CODE_END(vmsa_ops_debug_entry_set_enia)
NOKPROBE(vmsa_ops_debug_entry_set_enia)

SYM_CODE_START(vmsa_ops_debug_exit_clear_enia)
	bti	j
	mrs	x0, sctlr_el1
	bic	x0, x0, #SCTLR_ELx_ENIA
	msr	sctlr_el1, x0
	adr_this_cpu x0, vmsa_ops_debug_stats, x1
	ldr	x1, [x0, #8]
	add	x1, x1, #1
	str	x1, [x0, #8]
	ret
SYM_CODE_END(vmsa_ops_debug_exit_clear_enia)
NOKPROBE(vmsa_ops_debug_exit_clear_enia)
