/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_APPLE_AURA_HIBERNATE_H
#define __LINUX_SOC_APPLE_AURA_HIBERNATE_H

#include <linux/errno.h>
#include <linux/types.h>

struct device;
struct device_node;

/* A firmware memory-region of a device as this boot's device tree gives it. */
struct aura_fw_region {
	u64 phys;
	u64 iova;
	u64 size;
};

/*
 * Declared unconditionally so that Rust drivers can bind to them; without
 * CONFIG_APPLE_AURA_HIBERNATE they must not call them.
 */
int aura_hibernate_boot_fw_regions(struct device_node *np, struct aura_fw_region *out,
				   unsigned int max);
int aura_hibernate_reprobe_after_thaw(struct device *dev);

#ifdef CONFIG_APPLE_AURA_HIBERNATE
int aura_hibernate_boot_chosen_u64(const char *name, u64 *val);
bool aura_hibernate_was_restored_cold(void);
int aura_hibernate_claim_sep(bool before_resume);
int aura_hibernate_boot_chosen_subnode_visit(const char *subnode,
					     int (*cb)(void *handle, void *ctx),
					     void *ctx);
const void *aura_hibernate_boot_prop(void *handle, const char *name, int *lenp);
bool aura_hibernate_boot_reserved_mem_check(u64 pa, size_t size, bool require_nomap);
#else
static inline int aura_hibernate_boot_chosen_u64(const char *name, u64 *val) { return -ENODEV; }
static inline bool aura_hibernate_was_restored_cold(void) { return false; }
static inline int aura_hibernate_claim_sep(bool before_resume) { return 0; }
static inline int aura_hibernate_boot_chosen_subnode_visit(const char *subnode,
							   int (*cb)(void *handle, void *ctx),
							   void *ctx)
{
	return -ENODEV;
}
static inline const void *aura_hibernate_boot_prop(void *handle, const char *name, int *lenp)
{
	if (lenp)
		*lenp = -ENOENT;
	return NULL;
}
static inline bool aura_hibernate_boot_reserved_mem_check(u64 pa, size_t size, bool require_nomap)
{
	return false;
}
#endif

#endif
