// SPDX-License-Identifier: MIT
/*
 * Copyright © 2025 Intel Corporation
 */

#include <linux/pci.h>
#include <linux/types.h>

#include "regs/xe_bars.h"
#include "xe_device_types.h"
#include "xe_module.h"
#include "xe_pci_rebar.h"
#include "xe_printk.h"

static int resize_bar(struct xe_device *xe, int resno, int bar_size)
{
	struct pci_dev *pdev = to_pci_dev(xe->drm.dev);
	int ret;

	ret = pci_resize_resource(pdev, resno, bar_size, 0);
	if (ret)
		return ret;

	xe_info(xe, "BAR%d resized to %dMiB\n", resno, 1 << bar_size);
	return 0;
}

/*
 * Without a forced size, try the largest supported size first and step down
 * through the smaller supported sizes while the host bridge aperture has no
 * room (-ENOSPC). pci_resize_resource() restores the previous BAR on failure,
 * so each attempt starts from the original layout. Stop at the current size.
 */
static int resize_bar_fit(struct xe_device *xe, int resno, int bar_size,
			  resource_size_t current_size)
{
	struct pci_dev *pdev = to_pci_dev(xe->drm.dev);
	u64 sizes = pci_rebar_get_possible_sizes(pdev, resno);
	int ret = -ENOSPC;

	for (; bar_size >= 0 && pci_rebar_size_to_bytes(bar_size) > current_size;
	     bar_size--) {
		if (!(sizes & BIT_ULL(bar_size)))
			continue;

		ret = resize_bar(xe, resno, bar_size);
		if (ret != -ENOSPC)
			break;

		xe_dbg(xe, "BAR%d: %dMiB does not fit the host aperture, trying a smaller size\n",
		       resno, 1 << bar_size);
	}

	return ret;
}

/*
 * xe_pci_rebar_resize - Resize the LMEMBAR
 * @xe: xe device instance
 *
 * If vram_bar_size module param is set, attempt to set to the requested size
 * else set to the largest supported size that fits the host bridge aperture.
 */
void xe_pci_rebar_resize(struct xe_device *xe)
{
	int force_vram_bar_size = xe_modparam.force_vram_bar_size;
	struct pci_dev *pdev = to_pci_dev(xe->drm.dev);
	struct pci_bus *root = pdev->bus;
	resource_size_t current_size;
	resource_size_t rebar_size;
	struct resource *root_res;
	int max_size, i, ret;
	u32 pci_cmd;

	/* gather some relevant info */
	current_size = pci_resource_len(pdev, LMEM_BAR);

	if (force_vram_bar_size < 0)
		return;

	/* set to a specific size? */
	if (force_vram_bar_size) {
		rebar_size = pci_rebar_bytes_to_size(force_vram_bar_size *
						     (resource_size_t)SZ_1M);

		if (!pci_rebar_size_supported(pdev, LMEM_BAR, rebar_size)) {
			xe_info(xe, "Requested size %lluMiB is not supported by rebar sizes: 0x%llx. Leaving default: %lluMiB\n",
				(u64)pci_rebar_size_to_bytes(rebar_size) >> ilog2(SZ_1M),
				pci_rebar_get_possible_sizes(pdev, LMEM_BAR),
				(u64)current_size >> ilog2(SZ_1M));
			return;
		}

		rebar_size = pci_rebar_size_to_bytes(rebar_size);
		if (rebar_size == current_size)
			return;
	} else {
		max_size = pci_rebar_get_max_size(pdev, LMEM_BAR);
		if (max_size < 0)
			return;
		rebar_size = pci_rebar_size_to_bytes(max_size);

		/* only resize if larger than current */
		if (rebar_size <= current_size)
			return;
	}

	xe_info(xe, "Attempting to resize bar from %lluMiB -> %lluMiB\n",
		(u64)current_size >> ilog2(SZ_1M), (u64)rebar_size >> ilog2(SZ_1M));

	while (root->parent)
		root = root->parent;

	pci_bus_for_each_resource(root, root_res, i) {
		if (root_res && root_res->flags & (IORESOURCE_MEM | IORESOURCE_MEM_64) &&
		    (u64)root_res->start > 0x100000000ul)
			break;
	}

	if (!root_res) {
		xe_info(xe, "Can't resize VRAM BAR - platform support is missing. Consider enabling 'Resizable BAR' support in your BIOS\n");
		return;
	}

	pci_read_config_dword(pdev, PCI_COMMAND, &pci_cmd);
	pci_write_config_dword(pdev, PCI_COMMAND, pci_cmd & ~PCI_COMMAND_MEMORY);

	if (force_vram_bar_size)
		ret = resize_bar(xe, LMEM_BAR, pci_rebar_bytes_to_size(rebar_size));
	else
		ret = resize_bar_fit(xe, LMEM_BAR, pci_rebar_bytes_to_size(rebar_size),
				     current_size);
	if (ret)
		xe_info(xe, "Failed to resize BAR%d to %lluMiB (%pe). Consider enabling 'Resizable BAR' support in your BIOS\n",
			LMEM_BAR, (u64)rebar_size >> ilog2(SZ_1M), ERR_PTR(ret));

	pci_assign_unassigned_bus_resources(pdev->bus);
	pci_write_config_dword(pdev, PCI_COMMAND, pci_cmd);
}
