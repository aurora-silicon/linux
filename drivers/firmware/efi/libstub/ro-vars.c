// SPDX-License-Identifier: GPL-2.0
/*
 * Capture a read-only snapshot of UEFI runtime variables immediately after
 * ExitBootServices() (while Runtime Services are still callable in physical
 * addressing mode, before SetVirtualAddressMap()).
 *
 * When the kernel disables native EFI runtime services (for example under
 * ARM64_VMSA_CAP_NO_EFI_RUNTIME or strict SPRR W^X enforcement), the kernel
 * can still serve read-only /sys/firmware/efi/efivars, integrity Secure Boot
 * state, and UEFI db/dbx platform certificates without ever mapping or
 * executing firmware runtime code.
 *
 * Because enumeration runs AFTER ExitBootServices(), firmware's own
 * post-ExitBootServices variable filter is genuinely exercised (any leaked
 * bootservice-only variable remains visible in the snapshot rather than
 * being masked).
 */

#include <linux/efi.h>
#include <linux/overflow.h>
#include <linux/sizes.h>
#include <linux/ucs2_string.h>
#include <asm/efi.h>

#include "efistub.h"

static efi_guid_t ro_vars_table_guid = LINUX_EFI_RO_VARS_TABLE_GUID;

static bool rt_get_vars_supported(void)
{
	const efi_rt_properties_table_t *rt_prop;
	const efi_runtime_services_t *rt;
	u32 mask = EFI_RT_SUPPORTED_ALL;

	rt = efi_table_attr(efi_system_table, runtime);
	if (!rt || !rt->get_variable || !rt->get_next_variable)
		return false;

	rt_prop = get_efi_config_table(EFI_RT_PROPERTIES_TABLE_GUID);
	if (rt_prop)
		mask &= rt_prop->runtime_services_supported;

	return (mask & (EFI_RT_SUPPORTED_GET_VARIABLE |
			EFI_RT_SUPPORTED_GET_NEXT_VARIABLE_NAME)) ==
	       (EFI_RT_SUPPORTED_GET_VARIABLE |
		EFI_RT_SUPPORTED_GET_NEXT_VARIABLE_NAME);
}

static unsigned long estimate_ro_vars_size(efi_char16_t *name_buf)
{
	efi_guid_t guid = NULL_GUID;
	unsigned long est = sizeof(struct linux_efi_ro_vars_header);
	u32 iter;

	name_buf[0] = 0;
	for (iter = 0; iter < LINUX_EFI_RO_VARS_MAX_COUNT; iter++) {
		unsigned long name_size = LINUX_EFI_RO_VARS_NAME_BYTES;
		unsigned long name_chars, name_bytes;
		unsigned long data_size = 0;
		unsigned long rec_size;
		u32 attr = 0;
		efi_status_t status;

		status = efi_rt_call(get_next_variable, &name_size,
				     name_buf, &guid);
		if (status != EFI_SUCCESS)
			break;

		name_chars = ucs2_strnlen(name_buf, LINUX_EFI_RO_VARS_NAME_LEN);
		if (name_chars == 0 || name_chars >= LINUX_EFI_RO_VARS_NAME_LEN)
			break;
		name_bytes = (name_chars + 1) * sizeof(efi_char16_t);

		status = efi_rt_call(get_variable, name_buf, &guid, &attr,
				     &data_size, NULL);
		if (status != EFI_BUFFER_TOO_SMALL && status != EFI_SUCCESS)
			continue;

		if (attr && !(attr & EFI_VARIABLE_RUNTIME_ACCESS))
			continue;

		if (check_add_overflow(sizeof(struct linux_efi_ro_var_entry),
				       name_bytes, &rec_size) ||
		    check_add_overflow(rec_size, data_size, &rec_size)) {
			est = LINUX_EFI_RO_VARS_MAX_SIZE;
			break;
		}

		rec_size = ALIGN(rec_size, 8);
		if (rec_size > LINUX_EFI_RO_VARS_MAX_SIZE - est) {
			est = LINUX_EFI_RO_VARS_MAX_SIZE;
			break;
		}
		est += rec_size;
	}

	if (est > LINUX_EFI_RO_VARS_MAX_SIZE - SZ_16K)
		est = LINUX_EFI_RO_VARS_MAX_SIZE;
	else
		est = ALIGN(est + SZ_16K, max_t(unsigned long, EFI_ALLOC_ALIGN, EFI_PAGE_SIZE));

	if (est < SZ_64K)
		est = SZ_64K;
	return est;
}

void efi_prepare_ro_vars_snapshot(struct efi_ro_vars_ctx *ctx)
{
	unsigned long alloc_size, addr = 0;
	struct linux_efi_ro_vars_header *hdr;
	efi_char16_t *name_buf = NULL;
	efi_status_t status;

	memset(ctx, 0, sizeof(*ctx));

	if (!rt_get_vars_supported())
		return;

	/*
	 * Allocate scratch name buffer as EFI_BOOT_SERVICES_DATA so the kernel
	 * reclaims it automatically after boot while still letting us avoid
	 * large stack frames and post-ExitBootServices allocations.
	 */
	status = efi_bs_call(allocate_pool, EFI_BOOT_SERVICES_DATA,
			     LINUX_EFI_RO_VARS_NAME_BYTES, (void **)&name_buf);
	if (status != EFI_SUCCESS)
		return;

	alloc_size = estimate_ro_vars_size(name_buf);
	status = efi_allocate_pages(alloc_size, &addr, ULONG_MAX);
	if (status != EFI_SUCCESS) {
		efi_bs_call(free_pool, name_buf);
		return;
	}

	hdr = (struct linux_efi_ro_vars_header *)addr;
	memset(hdr, 0, sizeof(*hdr));
	hdr->total_size = alloc_size;

	status = efi_bs_call(install_configuration_table,
			     &ro_vars_table_guid, hdr);
	if (status != EFI_SUCCESS) {
		efi_free(alloc_size, addr);
		efi_bs_call(free_pool, name_buf);
		return;
	}

	ctx->hdr = hdr;
	ctx->alloc_size = alloc_size;
	ctx->name_buf = name_buf;
}

void efi_free_ro_vars_snapshot(struct efi_ro_vars_ctx *ctx, bool uninstall_table)
{
	if (!ctx->hdr)
		return;

	/*
	 * After a failed ExitBootServices() call, UEFI only allows memory
	 * allocation/free Boot Services; skip InstallConfigurationTable().
	 */
	if (uninstall_table)
		efi_bs_call(install_configuration_table, &ro_vars_table_guid, NULL);
	efi_free(ctx->alloc_size, (unsigned long)ctx->hdr);
	if (ctx->name_buf)
		efi_bs_call(free_pool, ctx->name_buf);
	memset(ctx, 0, sizeof(*ctx));
}

/*
 * Runs immediately after ExitBootServices() succeeds and before
 * SetVirtualAddressMap(). Must NOT invoke any Boot Services (including
 * efi_printk / allocate_pool).
 */
void efi_capture_ro_vars_snapshot(struct efi_ro_vars_ctx *ctx)
{
	struct linux_efi_ro_vars_header *hdr = ctx->hdr;
	efi_char16_t *name_buf = ctx->name_buf;
	efi_guid_t guid = NULL_GUID;
	unsigned long pos = sizeof(*hdr);
	u32 nr_vars = 0;
	u32 flags = 0;
	u32 iter;

	if (!hdr || !name_buf || hdr->total_size < sizeof(*hdr))
		return;

	name_buf[0] = 0;
	for (iter = 0; iter < LINUX_EFI_RO_VARS_MAX_COUNT; iter++) {
		unsigned long name_size = LINUX_EFI_RO_VARS_NAME_BYTES;
		unsigned long name_chars, name_bytes;
		unsigned long hdr_and_name, remaining, data_size;
		struct linux_efi_ro_var_entry *ent;
		efi_status_t status;
		u32 attr = 0;
		u8 *dst;

		status = efi_rt_call(get_next_variable, &name_size,
				     name_buf, &guid);
		if (status == EFI_NOT_FOUND)
			break;
		if (status == EFI_BUFFER_TOO_SMALL) {
			flags |= LINUX_EFI_RO_VARS_FLAG_TRUNCATED;
			break;
		}
		if (status != EFI_SUCCESS) {
			flags |= LINUX_EFI_RO_VARS_FLAG_READ_ERROR;
			break;
		}

		name_chars = ucs2_strnlen(name_buf, LINUX_EFI_RO_VARS_NAME_LEN);
		if (name_chars == 0 || name_chars >= LINUX_EFI_RO_VARS_NAME_LEN)
			return;
		name_bytes = (name_chars + 1) * sizeof(efi_char16_t);

		hdr_and_name = sizeof(*ent) + name_bytes;
		if (hdr_and_name > hdr->total_size - pos) {
			flags |= LINUX_EFI_RO_VARS_FLAG_TRUNCATED;
			break;
		}

		ent = (struct linux_efi_ro_var_entry *)((u8 *)hdr + pos);
		dst = (u8 *)(ent + 1);
		memcpy(dst, name_buf, name_bytes);

		remaining = hdr->total_size - pos - hdr_and_name;
		data_size = remaining;
		status = efi_rt_call(get_variable, name_buf, &guid, &attr,
				     &data_size, dst + name_bytes);
		if (status == EFI_BUFFER_TOO_SMALL) {
			flags |= LINUX_EFI_RO_VARS_FLAG_TRUNCATED;
			break;
		}
		if (status != EFI_SUCCESS) {
			flags |= LINUX_EFI_RO_VARS_FLAG_READ_ERROR;
			break;
		}
		if (data_size > remaining) {
			flags |= LINUX_EFI_RO_VARS_FLAG_TRUNCATED;
			break;
		}

		ent->guid = guid;
		ent->attributes = attr;
		ent->name_size = name_bytes;
		ent->data_size = data_size;
		ent->reserved = 0;

		pos += hdr_and_name + data_size;
		if (ALIGN(pos, 8) <= hdr->total_size)
			pos = ALIGN(pos, 8);
		nr_vars++;
	}

	if (iter == LINUX_EFI_RO_VARS_MAX_COUNT)
		flags |= LINUX_EFI_RO_VARS_FLAG_TRUNCATED;

	hdr->version = LINUX_EFI_RO_VARS_VERSION;
	hdr->flags = flags;
	hdr->nr_vars = nr_vars;
	hdr->used_size = pos;
	/* Publish magic last after all entries and header fields are complete */
	hdr->magic = LINUX_EFI_RO_VARS_MAGIC;
}
