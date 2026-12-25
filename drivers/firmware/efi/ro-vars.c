// SPDX-License-Identifier: GPL-2.0
/*
 * Read-only fallback EFI variable backend served from the post-ExitBootServices
 * snapshot captured by the EFI stub.
 *
 * Used only when native EFI runtime services are disabled (e.g. efi=noruntime,
 * PREEMPT_RT, or hypervisor/page-table monitors that disallow runtime firmware
 * execution) so userspace (/sys/firmware/efi/efivars), IMA/integrity Secure
 * Boot checks, and UEFI db/dbx certificate loading continue to work without
 * ever mapping or executing firmware runtime code in the kernel.
 */

#define pr_fmt(fmt) "efi: " fmt

#include <kunit/visibility.h>
#include <linux/efi.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/ucs2_string.h>

#include <asm/early_ioremap.h>

#include "ro-vars.h"

static size_t efi_ro_vars_used_size __initdata;
static size_t efi_ro_vars_reserved_size __initdata;
static void *efi_ro_vars_buf;
static struct efi_ro_var_view *efi_ro_vars_index;
static u32 efi_ro_vars_count;

void __init efi_ro_vars_reserve(void)
{
	struct linux_efi_ro_vars_header hdr;
	const struct linux_efi_ro_vars_header *mapped;
	efi_memory_desc_t md;
	size_t reserve_size;
	u64 md_end;

	if (!efi_enabled(EFI_MEMMAP) || efi.ro_vars == EFI_INVALID_TABLE_ADDR)
		return;

	if (!IS_ALIGNED(efi.ro_vars, PAGE_SIZE)) {
		pr_warn("ro-vars snapshot table is not page-aligned\n");
		efi.ro_vars = EFI_INVALID_TABLE_ADDR;
		return;
	}

	if (efi_mem_desc_lookup(efi.ro_vars, &md)) {
		pr_warn("ro-vars snapshot table is outside the EFI memory map\n");
		efi.ro_vars = EFI_INVALID_TABLE_ADDR;
		return;
	}

	if (md.type != EFI_LOADER_DATA) {
		pr_warn("ro-vars snapshot table is not in EFI_LOADER_DATA memory\n");
		efi.ro_vars = EFI_INVALID_TABLE_ADDR;
		return;
	}

	md_end = efi_mem_desc_end(&md);
	if (md_end - efi.ro_vars < sizeof(hdr)) {
		efi.ro_vars = EFI_INVALID_TABLE_ADDR;
		return;
	}

	mapped = early_memremap_ro(efi.ro_vars, sizeof(hdr));
	if (!mapped) {
		efi.ro_vars = EFI_INVALID_TABLE_ADDR;
		return;
	}
	memcpy(&hdr, mapped, sizeof(hdr));
	early_memunmap((void *)mapped, sizeof(hdr));

	if (hdr.magic != LINUX_EFI_RO_VARS_MAGIC ||
	    hdr.version != LINUX_EFI_RO_VARS_VERSION ||
	    hdr.total_size < sizeof(hdr) ||
	    hdr.total_size > LINUX_EFI_RO_VARS_MAX_SIZE ||
	    hdr.used_size < sizeof(hdr) ||
	    hdr.used_size > hdr.total_size ||
	    hdr.used_size > md_end - efi.ro_vars ||
	    (hdr.nr_vars == 0 && hdr.flags == 0) ||
	    hdr.nr_vars > LINUX_EFI_RO_VARS_MAX_COUNT) {
		efi.ro_vars = EFI_INVALID_TABLE_ADDR;
		return;
	}

	reserve_size = PAGE_ALIGN(hdr.used_size);
	if (reserve_size < hdr.used_size ||
	    reserve_size > hdr.total_size ||
	    reserve_size > md_end - efi.ro_vars ||
	    !memblock_is_region_memory(efi.ro_vars, reserve_size) ||
	    !memblock_is_map_memory(efi.ro_vars) ||
	    memblock_is_region_reserved(efi.ro_vars, reserve_size)) {
		pr_warn("cannot exclusively reserve ro-vars snapshot table\n");
		efi.ro_vars = EFI_INVALID_TABLE_ADDR;
		return;
	}

	if (memblock_reserve(efi.ro_vars, reserve_size)) {
		pr_warn("failed to reserve ro-vars snapshot table\n");
		efi.ro_vars = EFI_INVALID_TABLE_ADDR;
		return;
	}

	efi_ro_vars_used_size = hdr.used_size;
	efi_ro_vars_reserved_size = reserve_size;
}

void __init efi_ro_vars_free(void)
{
	if (!efi_ro_vars_reserved_size ||
	    efi.ro_vars == EFI_INVALID_TABLE_ADDR)
		return;

	free_reserved_area(__va(efi.ro_vars),
			   __va(efi.ro_vars + efi_ro_vars_reserved_size),
			   -1, NULL);
	efi_ro_vars_used_size = 0;
	efi_ro_vars_reserved_size = 0;
	efi.ro_vars = EFI_INVALID_TABLE_ADDR;
}

static bool ro_var_name_equals(const struct efi_ro_var_view *v,
			       const efi_char16_t *name, size_t max_chars)
{
	size_t expected_chars = v->name_size / sizeof(efi_char16_t) - 1;
	size_t len = ucs2_strnlen(name, max_chars);

	if (len != expected_chars)
		return false;

	return memcmp(v->name, name, v->name_size) == 0;
}

static const struct efi_ro_var_view *find_ro_var(const struct efi_ro_var_view *index,
						 u32 count,
						 const efi_char16_t *name,
						 const efi_guid_t *vendor,
						 size_t max_chars,
						 u32 *idx_out)
{
	u32 i;

	for (i = 0; i < count; i++) {
		const struct efi_ro_var_view *v = &index[i];

		if (efi_guidcmp(v->guid, *vendor) == 0 &&
		    ro_var_name_equals(v, name, max_chars)) {
			if (idx_out)
				*idx_out = i;
			return v;
		}
	}

	return NULL;
}

VISIBLE_IF_KUNIT
efi_status_t efi_ro_vars_get_variable_from(const struct efi_ro_var_view *index,
					   u32 count,
					   efi_char16_t *name,
					   efi_guid_t *vendor,
					   u32 *attr,
					   unsigned long *data_size,
					   void *data)
{
	const struct efi_ro_var_view *v;

	if (!name || !vendor || !data_size)
		return EFI_INVALID_PARAMETER;
	if (!name[0])
		return EFI_NOT_FOUND;

	v = find_ro_var(index, count, name, vendor,
			LINUX_EFI_RO_VARS_NAME_LEN, NULL);
	if (!v)
		return EFI_NOT_FOUND;

	if (attr)
		*attr = v->attributes;

	if (*data_size < v->data_size) {
		*data_size = v->data_size;
		return EFI_BUFFER_TOO_SMALL;
	}

	if (v->data_size > 0 && !data)
		return EFI_INVALID_PARAMETER;

	*data_size = v->data_size;
	if (v->data_size > 0)
		memcpy(data, v->data, v->data_size);

	return EFI_SUCCESS;
}
EXPORT_SYMBOL_IF_KUNIT(efi_ro_vars_get_variable_from);

static efi_status_t efi_ro_vars_get_variable(efi_char16_t *name,
					     efi_guid_t *vendor,
					     u32 *attr,
					     unsigned long *data_size,
					     void *data)
{
	return efi_ro_vars_get_variable_from(efi_ro_vars_index,
					     efi_ro_vars_count,
					     name, vendor, attr,
					     data_size, data);
}

VISIBLE_IF_KUNIT
efi_status_t efi_ro_vars_get_next_variable_from(const struct efi_ro_var_view *index,
						u32 count,
						unsigned long *name_size,
						efi_char16_t *name,
						efi_guid_t *vendor)
{
	const struct efi_ro_var_view *next;
	size_t max_chars;
	u32 idx;

	if (!name_size || !name || !vendor)
		return EFI_INVALID_PARAMETER;

	max_chars = *name_size / sizeof(efi_char16_t);
	if (max_chars == 0 || ucs2_strnlen(name, max_chars) == max_chars)
		return EFI_INVALID_PARAMETER;

	if (name[0] == 0) {
		if (count == 0)
			return EFI_NOT_FOUND;
		next = &index[0];
	} else {
		if (!find_ro_var(index, count, name, vendor, max_chars, &idx))
			return EFI_INVALID_PARAMETER;
		if (idx + 1 >= count)
			return EFI_NOT_FOUND;
		next = &index[idx + 1];
	}

	if (*name_size < next->name_size) {
		*name_size = next->name_size;
		return EFI_BUFFER_TOO_SMALL;
	}

	*name_size = next->name_size;
	memcpy(name, next->name, next->name_size);
	*vendor = next->guid;
	return EFI_SUCCESS;
}
EXPORT_SYMBOL_IF_KUNIT(efi_ro_vars_get_next_variable_from);

static efi_status_t efi_ro_vars_get_next_variable(unsigned long *name_size,
						  efi_char16_t *name,
						  efi_guid_t *vendor)
{
	return efi_ro_vars_get_next_variable_from(efi_ro_vars_index,
						  efi_ro_vars_count,
						  name_size, name, vendor);
}

VISIBLE_IF_KUNIT
int efi_ro_vars_parse_snapshot(const void *buf, size_t len,
			       struct efi_ro_var_view **index_out,
			       u32 *count_out)
{
	const struct linux_efi_ro_vars_header *hdr = buf;
	struct efi_ro_var_view *index;
	size_t pos = sizeof(*hdr);
	u32 i;

	if (!buf || !index_out || !count_out)
		return -EINVAL;

	if (len < sizeof(*hdr) ||
	    hdr->magic != LINUX_EFI_RO_VARS_MAGIC ||
	    hdr->version != LINUX_EFI_RO_VARS_VERSION ||
	    hdr->used_size != len ||
	    hdr->used_size > hdr->total_size ||
	    hdr->total_size > LINUX_EFI_RO_VARS_MAX_SIZE ||
	    hdr->nr_vars > LINUX_EFI_RO_VARS_MAX_COUNT)
		return -EINVAL;

	/*
	 * Refuse incomplete snapshots: missing security variables such as dbx
	 * or SecureBoot must not appear as empty or absent.
	 */
	if (hdr->flags & LINUX_EFI_RO_VARS_FLAG_TRUNCATED)
		return -E2BIG;
	if (hdr->flags & LINUX_EFI_RO_VARS_FLAG_READ_ERROR)
		return -EIO;
	if (hdr->flags != 0)
		return -EINVAL;
	if (hdr->nr_vars == 0)
		return -EINVAL;

	index = kcalloc(hdr->nr_vars, sizeof(*index), GFP_KERNEL);
	if (!index)
		return -ENOMEM;

	for (i = 0; i < hdr->nr_vars; i++) {
		const struct linux_efi_ro_var_entry *ent;
		const efi_char16_t *name_ptr;
		size_t payload_size, name_chars, end;

		if (pos > len || len - pos < sizeof(*ent))
			goto err_inval;

		ent = (const struct linux_efi_ro_var_entry *)((const u8 *)buf + pos);
		if (ent->name_size < sizeof(efi_char16_t) ||
		    (ent->name_size % sizeof(efi_char16_t)) != 0 ||
		    ent->name_size > LINUX_EFI_RO_VARS_NAME_BYTES)
			goto err_inval;

		if (check_add_overflow((size_t)ent->name_size,
				       (size_t)ent->data_size, &payload_size) ||
		    payload_size > len - pos - sizeof(*ent))
			goto err_inval;

		name_ptr = (const efi_char16_t *)(ent + 1);
		name_chars = ent->name_size / sizeof(efi_char16_t);
		if (name_chars < 2 || name_ptr[name_chars - 1] != 0 ||
		    ucs2_strnlen(name_ptr, name_chars) != name_chars - 1)
			goto err_inval;

		index[i].guid = ent->guid;
		index[i].attributes = ent->attributes;
		index[i].name_size = ent->name_size;
		index[i].data_size = ent->data_size;
		index[i].name = name_ptr;
		index[i].data = (const u8 *)name_ptr + ent->name_size;

		end = pos + sizeof(*ent) + payload_size;
		if (ALIGN(end, 8) <= len)
			pos = ALIGN(end, 8);
		else
			pos = end;
	}

	if (pos != len)
		goto err_inval;

	*index_out = index;
	*count_out = hdr->nr_vars;
	return 0;

err_inval:
	kfree(index);
	return -EINVAL;
}
EXPORT_SYMBOL_IF_KUNIT(efi_ro_vars_parse_snapshot);

int __init efi_ro_vars_activate(void)
{
	void *mapped, *copy;
	struct efi_ro_var_view *index = NULL;
	u32 count = 0;
	int ret;

	if (efi_ro_vars_used_size == 0 ||
	    efi.ro_vars == EFI_INVALID_TABLE_ADDR)
		return -ENOENT;

	mapped = memremap(efi.ro_vars, efi_ro_vars_used_size, MEMREMAP_WB);
	if (!mapped)
		return -ENOMEM;

	copy = kvmalloc(efi_ro_vars_used_size, GFP_KERNEL);
	if (!copy) {
		memunmap(mapped);
		return -ENOMEM;
	}
	memcpy(copy, mapped, efi_ro_vars_used_size);
	memunmap(mapped);

	ret = efi_ro_vars_parse_snapshot(copy, efi_ro_vars_used_size,
					 &index, &count);
	if (ret) {
		if (ret == -E2BIG)
			pr_err("refusing truncated ro-vars snapshot (security variables such as dbx/SecureBoot may be incomplete)\n");
		else if (ret == -EIO)
			pr_err("refusing incomplete ro-vars snapshot after firmware variable read error (security variables such as dbx/SecureBoot may be missing)\n");
		else
			pr_warn("ignoring invalid ro-vars snapshot (%d)\n", ret);
		kvfree(copy);
		return ret;
	}

	efi_ro_vars_buf = copy;
	efi_ro_vars_index = index;
	efi_ro_vars_count = count;

	/*
	 * Ensure no stale native runtime pointers remain when native runtime
	 * services were set up early and later disabled.
	 */
	efi.get_time = NULL;
	efi.set_time = NULL;
	efi.get_wakeup_time = NULL;
	efi.set_wakeup_time = NULL;
	efi.set_variable = NULL;
	efi.set_variable_nonblocking = NULL;
	efi.query_variable_info = NULL;
	efi.query_variable_info_nonblocking = NULL;
	efi.update_capsule = NULL;
	efi.query_capsule_caps = NULL;
	efi.get_next_high_mono_count = NULL;
	efi.reset_system = NULL;

	efi.get_variable = efi_ro_vars_get_variable;
	efi.get_next_variable = efi_ro_vars_get_next_variable;
	efi.runtime_supported_mask = EFI_RT_SUPPORTED_GET_VARIABLE |
				     EFI_RT_SUPPORTED_GET_NEXT_VARIABLE_NAME;

	pr_info("using read-only post-ExitBootServices variable snapshot (%u vars)\n",
		count);
	return 0;
}
