// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Export the original Apple Device Tree (ADT) handed over by the boot loader
 * as a read-only, root-only sysfs binary file at /sys/firmware/apple/adt.
 *
 * aura/m1n1 reserves the original ADT under /reserved-memory as a node with
 * compatible = "phram" and label = "adt". In-kernel consumers already map that
 * region directly via memremap(); exposing it read-only here lets userspace
 * tools (such as aurora-speaker-upgrade) read per-unit ADT facts without
 * depending on the writable phram MTD module, which may not be built/loaded
 * and is blocked under kernel lockdown (LOCKDOWN_DEV_MEM).
 */
#include <kunit/visibility.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>

#include "adt-sysfs-internal.h"

static struct kobject *apple_kobj;
static void *adt_mapping;
static BIN_ATTR_SIMPLE_ADMIN_RO(adt);

bool apple_adt_size_valid(u64 size)
{
	return size >= APPLE_ADT_HEADER_SIZE && size <= APPLE_ADT_MAX_SIZE;
}
EXPORT_SYMBOL_IF_KUNIT(apple_adt_size_valid);

bool apple_adt_header_valid(const void *buf, size_t size)
{
	u32 nprops, nchildren;
	u64 min_size;

	if (!buf || !apple_adt_size_valid(size))
		return false;

	nprops = get_unaligned_le32(buf);
	nchildren = get_unaligned_le32((const u8 *)buf + 4);
	if (nprops == 0 || nprops > APPLE_ADT_MAX_PROPS ||
	    nchildren > APPLE_ADT_MAX_CHILDREN)
		return false;

	min_size = APPLE_ADT_HEADER_SIZE + (u64)nprops * APPLE_ADT_PROP_HDR_SIZE;
	return size >= min_size;
}
EXPORT_SYMBOL_IF_KUNIT(apple_adt_header_valid);

static int apple_adt_find_reserved(struct resource *res)
{
	struct device_node *rmem, *np;
	const char *label;
	int ret = -ENODEV;

	rmem = of_find_node_by_path("/reserved-memory");
	if (!rmem)
		return -ENODEV;

	for_each_child_of_node(rmem, np) {
		if (!of_device_is_available(np) ||
		    !of_device_is_compatible(np, "phram") ||
		    of_property_read_string(np, "label", &label) ||
		    strcmp(label, "adt"))
			continue;

		if (!of_address_to_resource(np, 0, res)) {
			of_node_put(np);
			ret = 0;
			break;
		}
	}

	of_node_put(rmem);
	return ret;
}

static int __init apple_adt_sysfs_init(void)
{
	struct resource res;
	resource_size_t size;
	void *mapping;
	int ret;

	ret = apple_adt_find_reserved(&res);
	if (ret)
		return 0;

	size = resource_size(&res);
	if (!apple_adt_size_valid(size)) {
		pr_warn("apple-adt: reserved ADT size %pa out of bounds\n", &size);
		return 0;
	}

	mapping = memremap(res.start, size, MEMREMAP_WB);
	if (!mapping) {
		pr_warn("apple-adt: failed to map reserved ADT at %pa (%pa bytes)\n",
			&res.start, &size);
		return -ENOMEM;
	}

	if (!apple_adt_header_valid(mapping, size)) {
		pr_warn("apple-adt: reserved ADT header check failed\n");
		memunmap(mapping);
		return 0;
	}

	apple_kobj = kobject_create_and_add("apple", firmware_kobj);
	if (!apple_kobj) {
		memunmap(mapping);
		return -ENOMEM;
	}

	adt_mapping = mapping;
	bin_attr_adt.private = adt_mapping;
	bin_attr_adt.size = size;

	ret = sysfs_create_bin_file(apple_kobj, &bin_attr_adt);
	if (ret) {
		kobject_put(apple_kobj);
		apple_kobj = NULL;
		memunmap(adt_mapping);
		adt_mapping = NULL;
		return ret;
	}

	return 0;
}

static void __exit apple_adt_sysfs_exit(void)
{
	if (!apple_kobj)
		return;

	sysfs_remove_bin_file(apple_kobj, &bin_attr_adt);
	kobject_put(apple_kobj);
	apple_kobj = NULL;
	memunmap(adt_mapping);
	adt_mapping = NULL;
}

module_init(apple_adt_sysfs_init);
module_exit(apple_adt_sysfs_exit);

MODULE_DESCRIPTION("Read-only /sys/firmware/apple/adt export of the Apple Device Tree");
MODULE_LICENSE("Dual MIT/GPL");
