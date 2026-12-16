/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/linkage.h>
#include <asm/assembler.h>
#include <asm/sysreg.h>

	.macro vmsa_ops_branch_active, target, tmp
#ifdef CONFIG_JUMP_LABEL
998:	nop
	.pushsection __jump_table, "aw"
	.align 3
	.long	998b - ., \target - .
	.quad	arm64_vmsa_ops_active - .
	.popsection
#else
	adr_l	\tmp, arm64_vmsa_ops_active
	ldr	w0, [\tmp]
	cbnz	w0, \target
#endif
	.endm

/*
 * Out-of-line SCTLR_EL1.EnIA helpers called from the cold PAC-disabled
 * branch of kernel_entry 0 / kernel_exit 0. Interrupts are masked and only
 * x0 and x1 may be clobbered.
 */
SYM_CODE_START(__arm64_vmsa_entry_sctlr_set_enia)
	vmsa_ops_branch_active 1f, x1
2:
	mrs	x0, sctlr_el1
	orr	x0, x0, #SCTLR_ELx_ENIA
	msr	sctlr_el1, x0
	ret
1:
	adr_l	x0, arm64_vmsa_entry_set_enia_hook
	ldr	x1, [x0]
	cbz	x1, 2b
	br	x1
SYM_CODE_END(__arm64_vmsa_entry_sctlr_set_enia)
NOKPROBE(__arm64_vmsa_entry_sctlr_set_enia)

SYM_CODE_START(__arm64_vmsa_exit_sctlr_clear_enia)
	vmsa_ops_branch_active 1f, x1
2:
	mrs	x0, sctlr_el1
	bic	x0, x0, #SCTLR_ELx_ENIA
	msr	sctlr_el1, x0
	ret
1:
	adr_l	x0, arm64_vmsa_exit_clear_enia_hook
	ldr	x1, [x0]
	cbz	x1, 2b
	br	x1
SYM_CODE_END(__arm64_vmsa_exit_sctlr_clear_enia)
NOKPROBE(__arm64_vmsa_exit_sctlr_clear_enia)
