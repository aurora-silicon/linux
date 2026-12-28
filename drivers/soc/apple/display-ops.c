// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Provider operations of the Apple display pipeline.
 *
 * The display crossbar, the DP PHYs and the PMGR fabric control are optional
 * to the display driver: each may be built in, a module or absent, whatever
 * the display driver is. Both sides link to this file only. A provider
 * registers its operations here and the display driver looks them up, with a
 * fallback of its own where there are none.
 */

#include <linux/bug.h>
#include <linux/cleanup.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/rwsem.h>
#include <linux/soc/apple/dp-tunnel.h>
#include <linux/soc/apple/pmgr-misc.h>

/*
 * The registered provider of one kind. A caller holds @lock for reading from
 * the get to the put, so unregistering waits for the calls in flight and the
 * provider's module can go away afterwards.
 */
struct apple_display_ops_slot {
	struct rw_semaphore lock;
	const void *ops;
};

#define APPLE_DISPLAY_OPS_SLOT(name) \
	struct apple_display_ops_slot name = { .lock = __RWSEM_INITIALIZER((name).lock) }

static int apple_display_ops_register(struct apple_display_ops_slot *slot, const void *ops)
{
	guard(rwsem_write)(&slot->lock);
	if (slot->ops)
		return -EBUSY;
	slot->ops = ops;
	return 0;
}

static void apple_display_ops_unregister(struct apple_display_ops_slot *slot, const void *ops)
{
	guard(rwsem_write)(&slot->lock);
	if (!WARN_ON(slot->ops != ops))
		slot->ops = NULL;
}

static const void *apple_display_ops_get(struct apple_display_ops_slot *slot)
{
	down_read(&slot->lock);
	if (slot->ops)
		return slot->ops;
	up_read(&slot->lock);
	return NULL;
}

static void apple_display_ops_put(struct apple_display_ops_slot *slot)
{
	up_read(&slot->lock);
}

static APPLE_DISPLAY_OPS_SLOT(apple_dpxbar_slot);

int apple_dpxbar_register_ops(const struct apple_dpxbar_ops *ops)
{
	return apple_display_ops_register(&apple_dpxbar_slot, ops);
}
EXPORT_SYMBOL_GPL(apple_dpxbar_register_ops);

void apple_dpxbar_unregister_ops(const struct apple_dpxbar_ops *ops)
{
	apple_display_ops_unregister(&apple_dpxbar_slot, ops);
}
EXPORT_SYMBOL_GPL(apple_dpxbar_unregister_ops);

const struct apple_dpxbar_ops *apple_dpxbar_get_ops(void)
{
	return apple_display_ops_get(&apple_dpxbar_slot);
}
EXPORT_SYMBOL_GPL(apple_dpxbar_get_ops);

void apple_dpxbar_put_ops(void)
{
	apple_display_ops_put(&apple_dpxbar_slot);
}
EXPORT_SYMBOL_GPL(apple_dpxbar_put_ops);

static APPLE_DISPLAY_OPS_SLOT(apple_atc_dp_slot);

int apple_atc_dp_register_ops(const struct apple_atc_dp_ops *ops)
{
	return apple_display_ops_register(&apple_atc_dp_slot, ops);
}
EXPORT_SYMBOL_GPL(apple_atc_dp_register_ops);

void apple_atc_dp_unregister_ops(const struct apple_atc_dp_ops *ops)
{
	apple_display_ops_unregister(&apple_atc_dp_slot, ops);
}
EXPORT_SYMBOL_GPL(apple_atc_dp_unregister_ops);

const struct apple_atc_dp_ops *apple_atc_dp_get_ops(void)
{
	return apple_display_ops_get(&apple_atc_dp_slot);
}
EXPORT_SYMBOL_GPL(apple_atc_dp_get_ops);

void apple_atc_dp_put_ops(void)
{
	apple_display_ops_put(&apple_atc_dp_slot);
}
EXPORT_SYMBOL_GPL(apple_atc_dp_put_ops);

static APPLE_DISPLAY_OPS_SLOT(apple_t6050_dp_slot);

int apple_t6050_dp_register_ops(const struct apple_t6050_dp_ops *ops)
{
	return apple_display_ops_register(&apple_t6050_dp_slot, ops);
}
EXPORT_SYMBOL_GPL(apple_t6050_dp_register_ops);

void apple_t6050_dp_unregister_ops(const struct apple_t6050_dp_ops *ops)
{
	apple_display_ops_unregister(&apple_t6050_dp_slot, ops);
}
EXPORT_SYMBOL_GPL(apple_t6050_dp_unregister_ops);

const struct apple_t6050_dp_ops *apple_t6050_dp_get_ops(void)
{
	return apple_display_ops_get(&apple_t6050_dp_slot);
}
EXPORT_SYMBOL_GPL(apple_t6050_dp_get_ops);

void apple_t6050_dp_put_ops(void)
{
	apple_display_ops_put(&apple_t6050_dp_slot);
}
EXPORT_SYMBOL_GPL(apple_t6050_dp_put_ops);

static APPLE_DISPLAY_OPS_SLOT(apple_pmgr_fabric_slot);

int apple_pmgr_fabric_register_ops(const struct apple_pmgr_fabric_ops *ops)
{
	return apple_display_ops_register(&apple_pmgr_fabric_slot, ops);
}
EXPORT_SYMBOL_GPL(apple_pmgr_fabric_register_ops);

void apple_pmgr_fabric_unregister_ops(const struct apple_pmgr_fabric_ops *ops)
{
	apple_display_ops_unregister(&apple_pmgr_fabric_slot, ops);
}
EXPORT_SYMBOL_GPL(apple_pmgr_fabric_unregister_ops);

const struct apple_pmgr_fabric_ops *apple_pmgr_fabric_get_ops(void)
{
	return apple_display_ops_get(&apple_pmgr_fabric_slot);
}
EXPORT_SYMBOL_GPL(apple_pmgr_fabric_get_ops);

void apple_pmgr_fabric_put_ops(void)
{
	apple_display_ops_put(&apple_pmgr_fabric_slot);
}
EXPORT_SYMBOL_GPL(apple_pmgr_fabric_put_ops);

MODULE_DESCRIPTION("Apple display pipeline provider operations");
MODULE_LICENSE("Dual MIT/GPL");

#if IS_ENABLED(CONFIG_APPLE_DISPLAY_OPS_KUNIT_TEST)
#include "display-ops-test.c"
#endif
