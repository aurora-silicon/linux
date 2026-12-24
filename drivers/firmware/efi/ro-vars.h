/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _EFI_RO_VARS_H
#define _EFI_RO_VARS_H

#include <linux/efi.h>
#include <linux/types.h>

struct efi_ro_var_view {
	efi_guid_t guid;
	u32 attributes;
	u32 name_size;
	u32 data_size;
	const efi_char16_t *name;
	const u8 *data;
};

#if IS_ENABLED(CONFIG_EFI_RO_VARS_SNAPSHOT_KUNIT_TEST)
int efi_ro_vars_parse_snapshot(const void *buf, size_t len,
			       struct efi_ro_var_view **index_out,
			       u32 *count_out);
efi_status_t efi_ro_vars_get_variable_from(const struct efi_ro_var_view *index,
					   u32 count,
					   efi_char16_t *name,
					   efi_guid_t *vendor,
					   u32 *attr,
					   unsigned long *data_size,
					   void *data);
efi_status_t efi_ro_vars_get_next_variable_from(const struct efi_ro_var_view *index,
						u32 count,
						unsigned long *name_size,
						efi_char16_t *name,
						efi_guid_t *vendor);
#endif

#endif /* _EFI_RO_VARS_H */
