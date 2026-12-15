/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_APPLE_SPRR_H
#define __ASM_APPLE_SPRR_H

#include <asm/cputype.h>
#include <asm/sysreg.h>

/* Apple VHE host aliases, as used by the Aura MMU setup. */
#define SYS_APPLE_SPRR_CONFIG	sys_reg(3, 6, 15, 1, 0)
#define SYS_APPLE_SPRR_USER	sys_reg(3, 6, 15, 1, 5)
#define SYS_APPLE_SPRR_KERNEL	sys_reg(3, 6, 15, 1, 6)
#define APPLE_AIDR_GXF_SHIFT	16
#define APPLE_SPRR_EN		1

/*
 * Index bits 3:0 are AP[2], AP[1], UXN and PXN. Match the guarded and
 * normal fields as in the boot loader. Unused indices and privileged
 * mappings at EL0 have no access. Execute-only needs guarded read.
 */
#define SPRR_RX		5
#define SPRR_R		10
#define SPRR_RW		15
#define SPRR_X		9
#define SPRR_SLOT(i, p)	(_AC(p, ULL) << (4 * (i)))

/*
 * Linux normally sets PXN on all user mappings. AP[2] distinguishes
 * written JIT pages (5) from write-protected executable pages (13).
 * Neither view of user memory is executable by the kernel.
 */
#define APPLE_SPRR_USER (					\
	SPRR_SLOT(5, SPRR_RW) | SPRR_SLOT(7, SPRR_RW) |		\
	SPRR_SLOT(9, SPRR_X) | SPRR_SLOT(13, SPRR_RX) |		\
	SPRR_SLOT(15, SPRR_R))

#define APPLE_SPRR_KERNEL (					\
	SPRR_SLOT(2, SPRR_RX) | SPRR_SLOT(3, SPRR_RW) |		\
	SPRR_SLOT(5, SPRR_RW) | SPRR_SLOT(7, SPRR_RW) |		\
	SPRR_SLOT(10, SPRR_RX) | SPRR_SLOT(11, SPRR_R) |	\
	SPRR_SLOT(13, SPRR_R) | SPRR_SLOT(15, SPRR_R))

#ifdef __ASSEMBLER__
/* Called with VHE active and the host MMU off, before local TLBI. */
	.macro apple_sprr_init
#ifdef CONFIG_ARM64_APPLE_SPRR
	mrs	x0, CurrentEL
	cmp	x0, #CurrentEL_EL2
	b.ne	.Lsprr_done\@
	mrs	x0, midr_el1
	ubfx	x0, x0, #MIDR_IMPLEMENTOR_SHIFT, #8
	cmp	x0, #ARM_CPU_IMP_APPLE
	b.ne	.Lsprr_done\@
	mrs	x0, aidr_el1
	tbz	x0, #APPLE_AIDR_GXF_SHIFT, .Lsprr_done\@
	/* FEAT_S1PIE uses a different interpretation of these bits. */
	mrs_s	x0, SYS_ID_AA64MMFR3_EL1
	ubfx	x0, x0, #ID_AA64MMFR3_EL1_S1PIE_SHIFT, #4
	cbnz	x0, .Lsprr_done\@
	/* Leave any firmware-owned configuration alone. */
	mrs_s	x0, SYS_APPLE_SPRR_CONFIG
	cbnz	x0, .Lsprr_done\@
	mov	x0, #APPLE_SPRR_EN
	msr_s	SYS_APPLE_SPRR_CONFIG, x0
	isb
	mov_q	x0, APPLE_SPRR_USER
	msr_s	SYS_APPLE_SPRR_USER, x0
	isb
	mov_q	x0, APPLE_SPRR_KERNEL
	msr_s	SYS_APPLE_SPRR_KERNEL, x0
	isb
.Lsprr_done\@:
#endif
	.endm
#else
#ifdef CONFIG_ARM64_APPLE_SPRR
extern bool apple_sprr_active;
void apple_sprr_check_cpu(bool boot);
#else
#define apple_sprr_active false
static inline void apple_sprr_check_cpu(bool boot) { }
#endif
#endif
#endif
