/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * DEBUG ONLY (MAC-J413 deep-WoWLAN hang): write a step into the PMU boot-stage byte
 * (the smc-reboot node's "boot_stage" nvmem cell). A reset while it holds a step is
 * reported by the next boot as boot-error-stage. Process context only.
 */
#ifndef _LINUX_SOC_APPLE_STAGE_MARK_H
#define _LINUX_SOC_APPLE_STAGE_MARK_H
#include <linux/err.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>

static inline struct nvmem_cell *apple_stage_mark_get(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "apple,smc-reboot");
	struct nvmem_cell *cell;

	if (!np)
		return NULL;
	cell = of_nvmem_cell_get(np, "boot_stage");
	of_node_put(np);
	return IS_ERR(cell) ? NULL : cell;
}

static inline void apple_stage_mark(struct nvmem_cell **cell, u8 step)
{
	if (!*cell)
		*cell = apple_stage_mark_get();
	if (*cell)
		nvmem_cell_write(*cell, &step, 1);
}
#endif
