/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/linkage.h>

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
