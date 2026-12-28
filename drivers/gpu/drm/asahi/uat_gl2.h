/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _ASAHI_UAT_GL2_H
#define _ASAHI_UAT_GL2_H

#include <linux/types.h>

struct device;

/* GL2 UAT bridge called from pgtable.rs and mem.rs. */
bool asahi_gl2_uat_required(void);
int asahi_gl2_uat_register(u64 pa_base, size_t size, u32 role, u32 flags);
int asahi_gl2_uat_retype_pt(u64 pa, u32 level, bool is_root, bool clean_poc);
int asahi_gl2_uat_untype_pt(u64 pa);
int asahi_gl2_uat_set_ttb(u64 ttbat_pa, u32 slot, u64 ttb0, u64 ttb1,
			  bool clean_poc);
int asahi_gl2_uat_write_entry(u64 table_pa, u32 index, u64 pte, u32 level,
			      bool allow_mmio, bool clean_poc);
int asahi_gl2_uat_write_range(u64 table_pa, u32 start, u32 count, u32 mode,
			      u64 arg2, u64 arg3, bool allow_mmio,
			      bool clean_poc);
int asahi_gl2_uat_tlbi(u32 op, u64 arg1);
void asahi_gl2_uat_drain_if_dirty(void);
int asahi_gl2_uat_read_u32(struct device *dev, const char *prop, u32 *out);
int asahi_gl2_uat_check_mmio_allowed(struct device *dev, u64 pa, u64 size);

#endif
