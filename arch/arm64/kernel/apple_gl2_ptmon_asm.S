/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/linkage.h>

#include <asm/assembler.h>
#include <asm/memory.h>

/*
 * Secondary CPU entry trampoline invoked via gexit from the GL2 monitor's
 * reset path (gl2_ftpm_reset_entry). The monitor enters with the MMU on,
 * GXF armed and locked, DAIF masked, x0 = &ptmon_boot_ctx[cpu], and x1..x30
 * zeroed. Unpack (task, boot_mode) into (x0, x1) for the neutral
 * secondary_entry_vmsa_ready() path without touching any VMSA register.
 */
SYM_FUNC_START(apple_gl2_ptmon_secondary_entry)
	ldp	x2, x1, [x0]
	mov	x0, x2
	b	secondary_entry_vmsa_ready
SYM_FUNC_END(apple_gl2_ptmon_secondary_entry)

/*
 * Monitor panic-redirect entry registered via GL2_PT_OP_SET_PANIC_ENTRY
 * (ABI v1.7). Entered via gexit in normal EL2h (DAIF masked) with:
 *   x0 = RO_VIEW VA of const struct gl2_pt_crash_record
 *   x1 = panic_arg
 *   x2..x18 = 0
 *   sp = SP_EL2
 *
 * When the fault originated from EL0 ((crash->spsr_gl1 & 0xf) == 0), SP_EL0
 * still holds the user stack pointer rather than current; restore SP_EL0 from
 * __entry_task before entering C code. If SP_EL2 is unaligned or outside the
 * kernel upper half, switch to this CPU's overflow_stack.
 */
SYM_FUNC_START(apple_gl2_ptmon_panic_entry)
	ldr	x2, [x0, #0x50]		/* crash->spsr_gl1 */
	tst	x2, #0xf
	b.ne	1f
	ldr_this_cpu x3, __entry_task, x4
	msr	sp_el0, x3
1:
	mov	x2, sp
	tst	x2, #0xf
	b.ne	2f
	lsr	x3, x2, #48
	mov	x4, #0xffff
	cmp	x3, x4
	b.eq	3f
2:
	adr_this_cpu sp, overflow_stack + OVERFLOW_STACK_SIZE, x3
3:
	mov	x29, xzr
	mov	x30, xzr
	b	apple_gl2_ptmon_panic_handler
SYM_FUNC_END(apple_gl2_ptmon_panic_entry)
