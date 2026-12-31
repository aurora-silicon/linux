// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2013, 2014 Linaro Ltd;  <roy.franz@linaro.org>
 *
 * This file implements the EFI boot stub for the arm64 kernel.
 * Adapted from ARM version by Mark Salter <msalter@redhat.com>
 */


#include <linux/efi.h>
#ifdef CONFIG_EFI_PARAMS_FROM_FDT
#include <linux/libfdt.h>
#endif
#include <asm/efi.h>
#include <asm/memory.h>
#include <asm/sections.h>

#include "efistub.h"

#ifdef CONFIG_EFI_PARAMS_FROM_FDT
/*
 * Apple Silicon spin-table hibernation requires the resuming boot kernel to
 * occupy the same physical address as the hibernated image. aura publishes
 * /chosen/aura,hibernate-layout so the lowest free 2 MiB of conventional RAM
 * is deterministic across boots (regardless of bootloader UI/menu allocations
 * at the top of RAM), matching aura's fixed boot layout contract.
 */
static bool aura_hibernate_layout_present(void)
{
	const void *fdt;
	int chosen, len;

	fdt = get_efi_config_table(DEVICE_TREE_GUID);
	if (!fdt || fdt_check_header(fdt) != 0)
		return false;

	chosen = fdt_path_offset(fdt, "/chosen");
	if (chosen < 0)
		return false;

	return fdt_getprop(fdt, chosen, "aura,hibernate-layout", &len) &&
	       len == 2 * sizeof(u64);
}

static efi_status_t efi_alloc_low_kernel(unsigned long size,
					 unsigned long align,
					 unsigned long max_addr,
					 unsigned long *addr)
{
	struct efi_boot_memmap *map __free(efi_pool) = NULL;
	efi_status_t status;
	unsigned long nr_pages;
	u64 best = U64_MAX;
	int i;

	status = efi_get_memory_map(&map, false);
	if (status != EFI_SUCCESS)
		return status;

	if (align < EFI_ALLOC_ALIGN)
		align = EFI_ALLOC_ALIGN;

	size = round_up(size, EFI_ALLOC_ALIGN);
	nr_pages = size / EFI_PAGE_SIZE;

	for (i = 0; i < map->map_size / map->desc_size; i++) {
		efi_memory_desc_t *desc;
		unsigned long m = (unsigned long)map->map;
		u64 start, end;

		desc = efi_memdesc_ptr(m, map->desc_size, i);

		if (desc->type != EFI_CONVENTIONAL_MEMORY)
			continue;
		if (desc->attribute & EFI_MEMORY_HOT_PLUGGABLE)
			continue;
		if (efi_soft_reserve_enabled() &&
		    (desc->attribute & EFI_MEMORY_SP))
			continue;
		if (desc->num_pages < nr_pages)
			continue;

		start = round_up(desc->phys_addr, align);
		end = desc->phys_addr + desc->num_pages * EFI_PAGE_SIZE;
		if (start < desc->phys_addr || start + size > end)
			continue;
		if (start + size > EFI_ALLOC_LIMIT)
			continue;
		if (start >= max_addr)
			continue;
		if (start < best)
			best = start;
	}

	if (best == U64_MAX)
		return EFI_NOT_FOUND;

	status = efi_bs_call(allocate_pages, EFI_ALLOCATE_ADDRESS,
			     EFI_LOADER_CODE, nr_pages, &best);
	if (status != EFI_SUCCESS)
		return status;

	*addr = best;
	return EFI_SUCCESS;
}
#else
static bool aura_hibernate_layout_present(void)
{
	return false;
}

static efi_status_t efi_alloc_low_kernel(unsigned long size,
					 unsigned long align,
					 unsigned long max_addr,
					 unsigned long *addr)
{
	return EFI_UNSUPPORTED;
}
#endif

efi_status_t handle_kernel_image(unsigned long *image_addr,
				 unsigned long *image_size,
				 unsigned long *reserve_addr,
				 unsigned long *reserve_size,
				 efi_loaded_image_t *image,
				 efi_handle_t image_handle)
{
	unsigned long kernel_size, kernel_codesize, kernel_memsize;
	u32 phys_seed;

	if (image->image_base != _text) {
		efi_err("FIRMWARE BUG: efi_loaded_image_t::image_base has bogus value\n");
		image->image_base = _text;
	}

	if (!IS_ALIGNED((u64)_text, SEGMENT_ALIGN))
		efi_err("FIRMWARE BUG: kernel image not aligned on %dk boundary\n",
			SEGMENT_ALIGN >> 10);

	kernel_size = _edata - _text;
	kernel_codesize = __inittext_end - _text;
	kernel_memsize = kernel_size + (_end - _edata);
	*reserve_size = kernel_memsize;
	*image_addr = (unsigned long)_text;

	if (aura_hibernate_layout_present()) {
		unsigned long align = max_t(unsigned long,
					    efi_get_kimg_min_align(),
					    MIN_KIMG_ALIGN);

		if (efi_alloc_low_kernel(kernel_memsize, align, *image_addr,
					 reserve_addr) == EFI_SUCCESS) {
			memcpy((void *)*reserve_addr, (void *)*image_addr,
			       kernel_size);
			*image_addr = *reserve_addr;
			efi_icache_sync(*image_addr,
					*image_addr + kernel_codesize);
			efi_remap_image(*image_addr, *reserve_size,
					kernel_codesize);
			return EFI_SUCCESS;
		}
		phys_seed = 0;
	} else {
		phys_seed = efi_kaslr_get_phys_seed(image_handle);
	}

	return efi_kaslr_relocate_kernel(image_addr, reserve_addr, reserve_size,
					 kernel_size, kernel_codesize, kernel_memsize,
					 phys_seed);
}

asmlinkage void primary_entry(void);

unsigned long primary_entry_offset(void)
{
	/*
	 * When built as part of the kernel, the EFI stub cannot branch to the
	 * kernel proper via the image header, as the PE/COFF header is
	 * strictly not part of the in-memory presentation of the image, only
	 * of the file representation. So instead, we need to jump to the
	 * actual entrypoint in the .text region of the image.
	 */
	return (char *)primary_entry - _text;
}

void efi_icache_sync(unsigned long start, unsigned long end)
{
	caches_clean_inval_pou(start, end);
}
