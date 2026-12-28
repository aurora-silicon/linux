// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2022 Broadcom Corporation
 */
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/lockdep.h>
#include <linux/module.h>
#include <linux/kmod.h>
#include <linux/list.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>

#include "core.h"
#include "bus.h"
#include "debug.h"
#include "fwvid.h"

#include "wcc/vops.h"
#include "cyw/vops.h"
#include "bca/vops.h"

struct brcmf_fwvid_entry {
	const char *name;
	const struct brcmf_fwvid_ops *vops;
	struct list_head drvr_list;
#if IS_MODULE(CONFIG_BRCMFMAC)
	struct module *vmod;
	struct completion reg_done;
#endif
};

static DEFINE_MUTEX(fwvid_list_lock);

#if IS_MODULE(CONFIG_BRCMFMAC)
#define FWVID_ENTRY_INIT(_vid, _name) \
	[BRCMF_FWVENDOR_ ## _vid] = { \
		.name = #_name, \
		.reg_done = COMPLETION_INITIALIZER(fwvid_list[BRCMF_FWVENDOR_ ## _vid].reg_done), \
		.drvr_list = LIST_HEAD_INIT(fwvid_list[BRCMF_FWVENDOR_ ## _vid].drvr_list), \
	}
#else
#define FWVID_ENTRY_INIT(_vid, _name) \
	[BRCMF_FWVENDOR_ ## _vid] = { \
		.name = #_name, \
		.drvr_list = LIST_HEAD_INIT(fwvid_list[BRCMF_FWVENDOR_ ## _vid].drvr_list), \
		.vops = _vid ## _VOPS \
	}
#endif /* IS_MODULE(CONFIG_BRCMFMAC) */

static struct brcmf_fwvid_entry fwvid_list[BRCMF_FWVENDOR_NUM] = {
	FWVID_ENTRY_INIT(WCC, wcc),
	FWVID_ENTRY_INIT(CYW, cyw),
	FWVID_ENTRY_INIT(BCA, bca),
};

static bool brcmf_fwvid_is_valid(enum brcmf_fwvendor fwvid)
{
	return (unsigned int)fwvid < ARRAY_SIZE(fwvid_list);
}

#if IS_MODULE(CONFIG_BRCMFMAC) || \
	(IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	 !defined(MODULE))
static void brcmf_fwvid_drain_drvr_list(enum brcmf_fwvendor fwvid)
{
	lockdep_assert_held(&fwvid_list_lock);

	while (!list_empty(&fwvid_list[fwvid].drvr_list)) {
		struct brcmf_bus *bus;
		struct device *dev;
		void (*remove)(struct device *dev);

		bus = list_first_entry(&fwvid_list[fwvid].drvr_list,
				       struct brcmf_bus, list);
		list_del_init(&bus->list);
		dev = get_device(bus->dev);
		remove = bus->ops ? bus->ops->remove : NULL;
		mutex_unlock(&fwvid_list_lock);

		if (dev) {
			brcmf_dbg(INFO, "mod=%s: removing %s\n",
				  fwvid_list[fwvid].name, dev_name(dev));
			if (remove)
				remove(dev);
			else
				device_release_driver(dev);
			put_device(dev);
		}

		mutex_lock(&fwvid_list_lock);
	}
}
#endif

#define BRCMF_FWVID_REG_TIMEOUT (10 * HZ)

#if IS_MODULE(CONFIG_BRCMFMAC) || \
	(IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	 !defined(MODULE))
static int brcmf_fwvid_load_and_wait(const char *name,
				     struct completion *reg_done,
				     int (*req_fn)(const char *name),
				     unsigned long timeout)
{
	long wait_ret;
	int ret;

	lockdep_assert_held(&fwvid_list_lock);
	mutex_unlock(&fwvid_list_lock);

	ret = req_fn(name);
	if (ret) {
		if (ret > 0)
			ret = -ENOENT;
		goto fail;
	}

	wait_ret = wait_for_completion_interruptible_timeout(reg_done, timeout);
	if (wait_ret == 0) {
		ret = -ETIMEDOUT;
		goto fail;
	}
	if (wait_ret < 0) {
		ret = (int)wait_ret;
		goto fail;
	}

	mutex_lock(&fwvid_list_lock);
	return 0;

fail:
	brcmf_err("mod=%s: failed %d\n", name, ret);
	return ret;
}
#endif

#if IS_MODULE(CONFIG_BRCMFMAC)
static int brcmf_fwvid_modprobe(const char *name)
{
	return request_module("brcmfmac-%s", name);
}

static int brcmf_fwvid_request_module(enum brcmf_fwvendor fwvid)
{
	lockdep_assert_held(&fwvid_list_lock);

	if (!fwvid_list[fwvid].vmod)
		return brcmf_fwvid_load_and_wait(fwvid_list[fwvid].name,
						 &fwvid_list[fwvid].reg_done,
						 brcmf_fwvid_modprobe,
						 BRCMF_FWVID_REG_TIMEOUT);

	return 0;
}

int brcmf_fwvid_register_vendor(enum brcmf_fwvendor fwvid, struct module *vmod,
				const struct brcmf_fwvid_ops *vops)
{
	if (!brcmf_fwvid_is_valid(fwvid))
		return -ERANGE;

	if (WARN_ON(!vmod) || WARN_ON(!vops) ||
	    WARN_ON(!vops->alloc_fweh_info))
		return -EINVAL;

	brcmf_dbg(TRACE, "mod=%s: enter\n", fwvid_list[fwvid].name);

	mutex_lock(&fwvid_list_lock);

	if (WARN_ON(fwvid_list[fwvid].vmod)) {
		mutex_unlock(&fwvid_list_lock);
		return -EEXIST;
	}

	fwvid_list[fwvid].vmod = vmod;
	fwvid_list[fwvid].vops = vops;
	complete_all(&fwvid_list[fwvid].reg_done);

	mutex_unlock(&fwvid_list_lock);

	return 0;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fwvid_register_vendor);

int brcmf_fwvid_unregister_vendor(enum brcmf_fwvendor fwvid, struct module *mod)
{
	if (!brcmf_fwvid_is_valid(fwvid))
		return -ERANGE;

	if (WARN_ON(!mod))
		return -EINVAL;

	mutex_lock(&fwvid_list_lock);

	if (WARN_ON(fwvid_list[fwvid].vmod != mod)) {
		mutex_unlock(&fwvid_list_lock);
		return -ENOENT;
	}

	fwvid_list[fwvid].vmod = NULL;
	fwvid_list[fwvid].vops = NULL;
	reinit_completion(&fwvid_list[fwvid].reg_done);

	brcmf_fwvid_drain_drvr_list(fwvid);

	brcmf_dbg(TRACE, "mod=%s: exit\n", fwvid_list[fwvid].name);
	mutex_unlock(&fwvid_list_lock);

	return 0;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fwvid_unregister_vendor);
#else
static inline int brcmf_fwvid_request_module(enum brcmf_fwvendor fwvid)
{
	return 0;
}
#endif

int brcmf_fwvid_attach(struct brcmf_pub *drvr)
{
	enum brcmf_fwvendor fwvid;
	int ret;

	if (!drvr || !drvr->bus_if)
		return -EINVAL;

	fwvid = drvr->bus_if->fwvid;
	if (!brcmf_fwvid_is_valid(fwvid))
		return -ERANGE;

	brcmf_dbg(TRACE, "mod=%s: enter: dev %s\n", fwvid_list[fwvid].name,
		  dev_name(drvr->bus_if->dev));

	mutex_lock(&fwvid_list_lock);

	if (drvr->vops) {
		mutex_unlock(&fwvid_list_lock);
		return -EBUSY;
	}

	ret = brcmf_fwvid_request_module(fwvid);
	if (ret)
		return ret;

	if (drvr->vops) {
		mutex_unlock(&fwvid_list_lock);
		return -EBUSY;
	}

	if (!fwvid_list[fwvid].vops) {
		mutex_unlock(&fwvid_list_lock);
		return -ENODEV;
	}

	drvr->vops = fwvid_list[fwvid].vops;
	list_add(&drvr->bus_if->list, &fwvid_list[fwvid].drvr_list);

	mutex_unlock(&fwvid_list_lock);

	return 0;
}

void brcmf_fwvid_detach(struct brcmf_pub *drvr)
{
	enum brcmf_fwvendor fwvid;

	if (!drvr || !drvr->bus_if)
		return;

	fwvid = drvr->bus_if->fwvid;

	if (!brcmf_fwvid_is_valid(fwvid))
		return;

	brcmf_dbg(TRACE, "mod=%s: enter: dev %s\n", fwvid_list[fwvid].name,
		  dev_name(drvr->bus_if->dev));

	mutex_lock(&fwvid_list_lock);

	if (drvr->vops) {
		drvr->vops = NULL;
		list_del_init(&drvr->bus_if->list);
	}
	mutex_unlock(&fwvid_list_lock);
}

const char *brcmf_fwvid_vendor_name(struct brcmf_pub *drvr)
{
	enum brcmf_fwvendor fwvid;

	if (!drvr || !drvr->bus_if)
		return "unknown";

	fwvid = drvr->bus_if->fwvid;
	if (!brcmf_fwvid_is_valid(fwvid))
		return "unknown";

	return fwvid_list[fwvid].name;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>
#include <linux/slab.h>

struct brcmf_fwvid_test_saved {
	enum brcmf_fwvendor fwvid;
	const struct brcmf_fwvid_ops *vops;
};

struct brcmf_fwvid_test_dev {
	struct device dev;
	bool released;
};

struct brcmf_fwvid_test_drain_ctx {
	struct brcmf_pub drvr1;
	struct brcmf_pub drvr2;
	struct brcmf_pub drvr3;
	struct brcmf_bus *bus1;
	struct brcmf_bus *bus2;
	struct brcmf_bus *bus3;
	struct brcmf_fwvid_test_dev *tdev1;
	struct brcmf_fwvid_test_dev *tdev2;
	struct brcmf_fwvid_test_dev *tdev3;
	unsigned int remove_calls;
	int reattach_ret;
	bool saw_dev1_released_in_cb;
};

static struct brcmf_fwvid_test_drain_ctx *brcmf_fwvid_test_cur;

static void brcmf_fwvid_test_restore_vops(void *data)
{
	struct brcmf_fwvid_test_saved *saved = data;

	mutex_lock(&fwvid_list_lock);
	fwvid_list[saved->fwvid].vops = saved->vops;
	mutex_unlock(&fwvid_list_lock);
}

static void brcmf_fwvid_test_dev_release(struct device *dev)
{
	struct brcmf_fwvid_test_dev *tdev =
		container_of(dev, struct brcmf_fwvid_test_dev, dev);

	tdev->released = true;
}

static struct brcmf_fwvid_test_dev *
brcmf_fwvid_test_alloc_dev(struct kunit *test, const char *name)
{
	struct brcmf_fwvid_test_dev *tdev;

	tdev = kunit_kzalloc(test, sizeof(*tdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tdev);
	device_initialize(&tdev->dev);
	tdev->dev.release = brcmf_fwvid_test_dev_release;
	KUNIT_ASSERT_EQ(test, dev_set_name(&tdev->dev, "%s", name), 0);
	return tdev;
}

static void brcmf_fwvid_test_remove_cb(struct device *dev)
{
	struct brcmf_fwvid_test_drain_ctx *ctx = brcmf_fwvid_test_cur;

	if (!ctx)
		return;

	ctx->remove_calls++;

	/*
	 * Simulate concurrent hot-unplug of both the sibling entry (bus2)
	 * and the current entry (bus1) while fwvid_list_lock is unlocked,
	 * plus a concurrent attach attempt against the unloading vendor.
	 */
	if (ctx->bus2) {
		brcmf_fwvid_detach(&ctx->drvr2);
		kfree(ctx->bus2);
		ctx->bus2 = NULL;
		ctx->drvr2.bus_if = NULL;
	}
	if (ctx->bus1) {
		brcmf_fwvid_detach(&ctx->drvr1);
		kfree(ctx->bus1);
		ctx->bus1 = NULL;
		ctx->drvr1.bus_if = NULL;
	}
	/* Drop caller's initial ref: drain's get_device() must keep dev alive. */
	put_device(&ctx->tdev1->dev);
	ctx->saw_dev1_released_in_cb = ctx->tdev1->released;

	ctx->reattach_ret = brcmf_fwvid_attach(&ctx->drvr3);
}

static const struct brcmf_bus_ops brcmf_fwvid_test_bus_ops = {
	.remove = brcmf_fwvid_test_remove_cb,
};

static void brcmf_fwvid_bounds_and_vendor_name_test(struct kunit *test)
{
	struct brcmf_fwvid_test_dev *tdev;
	struct brcmf_bus bus = {};
	struct brcmf_pub drvr = { .bus_if = &bus };

	tdev = brcmf_fwvid_test_alloc_dev(test, "fwvid-bounds");
	bus.dev = &tdev->dev;

	KUNIT_EXPECT_STREQ(test, brcmf_fwvid_vendor_name(NULL), "unknown");
	drvr.bus_if = NULL;
	KUNIT_EXPECT_STREQ(test, brcmf_fwvid_vendor_name(&drvr), "unknown");
	drvr.bus_if = &bus;

	bus.fwvid = (enum brcmf_fwvendor)-1;
	KUNIT_EXPECT_EQ(test, brcmf_fwvid_attach(&drvr), -ERANGE);
	brcmf_fwvid_detach(&drvr);
	KUNIT_EXPECT_STREQ(test, brcmf_fwvid_vendor_name(&drvr), "unknown");

	bus.fwvid = BRCMF_FWVENDOR_NUM;
	KUNIT_EXPECT_EQ(test, brcmf_fwvid_attach(&drvr), -ERANGE);
	brcmf_fwvid_detach(&drvr);
	KUNIT_EXPECT_STREQ(test, brcmf_fwvid_vendor_name(&drvr), "unknown");

	bus.fwvid = BRCMF_FWVENDOR_INVALID;
	KUNIT_EXPECT_EQ(test, brcmf_fwvid_attach(&drvr), -ERANGE);
	KUNIT_EXPECT_STREQ(test, brcmf_fwvid_vendor_name(&drvr), "unknown");

	bus.fwvid = BRCMF_FWVENDOR_WCC;
	KUNIT_EXPECT_STREQ(test, brcmf_fwvid_vendor_name(&drvr), "wcc");

	put_device(&tdev->dev);
	KUNIT_EXPECT_TRUE(test, tdev->released);
}

static void brcmf_fwvid_null_vops_rejected_test(struct kunit *test)
{
	struct brcmf_fwvid_test_saved *saved;
	struct brcmf_fwvid_test_dev *tdev;
	struct brcmf_bus bus = {};
	struct brcmf_pub drvr = { .bus_if = &bus };

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	tdev = brcmf_fwvid_test_alloc_dev(test, "fwvid-nullvops");

	mutex_lock(&fwvid_list_lock);
	saved->fwvid = BRCMF_FWVENDOR_WCC;
	saved->vops = fwvid_list[BRCMF_FWVENDOR_WCC].vops;
	fwvid_list[BRCMF_FWVENDOR_WCC].vops = NULL;
	mutex_unlock(&fwvid_list_lock);

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  brcmf_fwvid_test_restore_vops,
						  saved),
			0);

	bus.fwvid = BRCMF_FWVENDOR_WCC;
	bus.dev = &tdev->dev;

	/* NULL vops must fail with -ENODEV without linking bus into drvr_list. */
	KUNIT_EXPECT_EQ(test, brcmf_fwvid_attach(&drvr), -ENODEV);
	KUNIT_EXPECT_NULL(test, drvr.vops);
	KUNIT_EXPECT_TRUE(test,
			  list_empty(&fwvid_list[BRCMF_FWVENDOR_WCC].drvr_list));

	/* Detach after failed attach must be a safe no-op. */
	brcmf_fwvid_detach(&drvr);

	put_device(&tdev->dev);
	KUNIT_EXPECT_TRUE(test, tdev->released);
}

static void brcmf_fwvid_attach_detach_idempotent_test(struct kunit *test)
{
	struct brcmf_fwvid_test_dev *tdev;
	struct brcmf_bus bus = {};
	struct brcmf_pub drvr = { .bus_if = &bus };

	tdev = brcmf_fwvid_test_alloc_dev(test, "fwvid-attach");
	bus.fwvid = BRCMF_FWVENDOR_WCC;
	bus.dev = &tdev->dev;

	KUNIT_ASSERT_EQ(test, brcmf_fwvid_attach(&drvr), 0);
	KUNIT_EXPECT_NOT_NULL(test, drvr.vops);
	KUNIT_EXPECT_FALSE(test,
			   list_empty(&fwvid_list[BRCMF_FWVENDOR_WCC].drvr_list));

	brcmf_fwvid_detach(&drvr);
	KUNIT_EXPECT_NULL(test, drvr.vops);
	KUNIT_EXPECT_TRUE(test, list_empty(&bus.list));
	KUNIT_EXPECT_TRUE(test,
			  list_empty(&fwvid_list[BRCMF_FWVENDOR_WCC].drvr_list));

	/* Second detach must remain a safe no-op. */
	brcmf_fwvid_detach(&drvr);

	put_device(&tdev->dev);
	KUNIT_EXPECT_TRUE(test, tdev->released);
}

static void brcmf_fwvid_drain_concurrent_detach_test(struct kunit *test)
{
	struct brcmf_fwvid_test_saved *saved;
	struct brcmf_fwvid_test_drain_ctx *ctx;

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	ctx->tdev1 = brcmf_fwvid_test_alloc_dev(test, "fwvid-drain-1");
	ctx->tdev2 = brcmf_fwvid_test_alloc_dev(test, "fwvid-drain-2");
	ctx->tdev3 = brcmf_fwvid_test_alloc_dev(test, "fwvid-drain-3");

	ctx->bus1 = kzalloc_obj(*ctx->bus1);
	ctx->bus2 = kzalloc_obj(*ctx->bus2);
	ctx->bus3 = kunit_kzalloc(test, sizeof(*ctx->bus3), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->bus1);
	KUNIT_ASSERT_NOT_NULL(test, ctx->bus2);
	KUNIT_ASSERT_NOT_NULL(test, ctx->bus3);

	ctx->bus1->fwvid = BRCMF_FWVENDOR_WCC;
	ctx->bus1->dev = &ctx->tdev1->dev;
	ctx->bus1->ops = &brcmf_fwvid_test_bus_ops;
	ctx->drvr1.bus_if = ctx->bus1;

	ctx->bus2->fwvid = BRCMF_FWVENDOR_WCC;
	ctx->bus2->dev = &ctx->tdev2->dev;
	ctx->bus2->ops = &brcmf_fwvid_test_bus_ops;
	ctx->drvr2.bus_if = ctx->bus2;

	ctx->bus3->fwvid = BRCMF_FWVENDOR_WCC;
	ctx->bus3->dev = &ctx->tdev3->dev;
	ctx->drvr3.bus_if = ctx->bus3;

	/* Attach bus2 first, then bus1 (list_add puts bus1 at head). */
	KUNIT_ASSERT_EQ(test, brcmf_fwvid_attach(&ctx->drvr2), 0);
	KUNIT_ASSERT_EQ(test, brcmf_fwvid_attach(&ctx->drvr1), 0);

	mutex_lock(&fwvid_list_lock);
	saved->fwvid = BRCMF_FWVENDOR_WCC;
	saved->vops = fwvid_list[BRCMF_FWVENDOR_WCC].vops;
	mutex_unlock(&fwvid_list_lock);

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  brcmf_fwvid_test_restore_vops,
						  saved),
			0);

	brcmf_fwvid_test_cur = ctx;
	mutex_lock(&fwvid_list_lock);
	fwvid_list[BRCMF_FWVENDOR_WCC].vops = NULL;
	brcmf_fwvid_drain_drvr_list(BRCMF_FWVENDOR_WCC);
	mutex_unlock(&fwvid_list_lock);
	brcmf_fwvid_test_cur = NULL;

	KUNIT_EXPECT_EQ(test, ctx->remove_calls, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->saw_dev1_released_in_cb);
	KUNIT_EXPECT_TRUE(test, ctx->tdev1->released);
	KUNIT_EXPECT_EQ(test, ctx->reattach_ret, -ENODEV);
	KUNIT_EXPECT_NULL(test, ctx->drvr3.vops);
	KUNIT_EXPECT_TRUE(test,
			  list_empty(&fwvid_list[BRCMF_FWVENDOR_WCC].drvr_list));

	put_device(&ctx->tdev2->dev);
	put_device(&ctx->tdev3->dev);
	KUNIT_EXPECT_TRUE(test, ctx->tdev2->released);
	KUNIT_EXPECT_TRUE(test, ctx->tdev3->released);
}

static struct completion *brcmf_fwvid_test_complete_target;

static int brcmf_fwvid_test_req_pos_status(const char *name)
{
	return 256;
}

static int brcmf_fwvid_test_req_neg_errno(const char *name)
{
	return -ENOMEM;
}

static int brcmf_fwvid_test_req_no_complete(const char *name)
{
	return 0;
}

static int brcmf_fwvid_test_req_completes(const char *name)
{
	complete_all(brcmf_fwvid_test_complete_target);
	return 0;
}

static void brcmf_fwvid_load_wait_and_guards_test(struct kunit *test)
{
	struct completion done;
	struct brcmf_fwvid_test_dev *tdev;
	struct brcmf_bus *bus;
	struct brcmf_pub *drvr;
	struct brcmf_if *ifp;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	ifp = kunit_kzalloc(test, sizeof(*ifp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_NOT_NULL(test, ifp);
	drvr->bus_if = bus;
	ifp->drvr = drvr;

	/* Positive request_module() wait status must normalize to -ENOENT. */
	init_completion(&done);
	mutex_lock(&fwvid_list_lock);
	KUNIT_EXPECT_EQ(test,
			brcmf_fwvid_load_and_wait("wcc", &done,
						  brcmf_fwvid_test_req_pos_status,
						  msecs_to_jiffies(20)),
			-ENOENT);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&fwvid_list_lock));

	/* Negative request_module() errno must pass through unchanged. */
	init_completion(&done);
	mutex_lock(&fwvid_list_lock);
	KUNIT_EXPECT_EQ(test,
			brcmf_fwvid_load_and_wait("wcc", &done,
						  brcmf_fwvid_test_req_neg_errno,
						  msecs_to_jiffies(20)),
			-ENOMEM);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&fwvid_list_lock));

	/* Missing vendor registration completion must time out with -ETIMEDOUT. */
	init_completion(&done);
	mutex_lock(&fwvid_list_lock);
	KUNIT_EXPECT_EQ(test,
			brcmf_fwvid_load_and_wait("wcc", &done,
						  brcmf_fwvid_test_req_no_complete,
						  msecs_to_jiffies(20)),
			-ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&fwvid_list_lock));

	/* Completed registration succeeds and returns with fwvid_list_lock held. */
	init_completion(&done);
	brcmf_fwvid_test_complete_target = &done;
	mutex_lock(&fwvid_list_lock);
	KUNIT_ASSERT_EQ(test,
			brcmf_fwvid_load_and_wait("wcc", &done,
						  brcmf_fwvid_test_req_completes,
						  msecs_to_jiffies(200)),
			0);
	KUNIT_EXPECT_TRUE(test, mutex_is_locked(&fwvid_list_lock));
	mutex_unlock(&fwvid_list_lock);
	brcmf_fwvid_test_complete_target = NULL;

	/* NULL drvr/bus_if guards and NULL vops in brcmf_fwvid_feat_attach(). */
	KUNIT_EXPECT_EQ(test, brcmf_fwvid_attach(NULL), -EINVAL);
	drvr->bus_if = NULL;
	KUNIT_EXPECT_EQ(test, brcmf_fwvid_attach(drvr), -EINVAL);
	brcmf_fwvid_detach(NULL);
	brcmf_fwvid_detach(drvr);
	drvr->vops = NULL;
	brcmf_fwvid_feat_attach(ifp);

	/* Double brcmf_fwvid_attach() must return -EBUSY without corrupting drvr_list. */
	tdev = brcmf_fwvid_test_alloc_dev(test, "fwvid-double-attach");
	drvr->bus_if = bus;
	bus->fwvid = BRCMF_FWVENDOR_WCC;
	bus->dev = &tdev->dev;
	KUNIT_ASSERT_EQ(test, brcmf_fwvid_attach(drvr), 0);
	KUNIT_EXPECT_EQ(test, brcmf_fwvid_attach(drvr), -EBUSY);
	brcmf_fwvid_detach(drvr);
	KUNIT_EXPECT_TRUE(test,
			  list_empty(&fwvid_list[BRCMF_FWVENDOR_WCC].drvr_list));
	put_device(&tdev->dev);
	KUNIT_EXPECT_TRUE(test, tdev->released);
}

static struct kunit_case brcmf_fwvid_test_cases[] = {
	KUNIT_CASE(brcmf_fwvid_bounds_and_vendor_name_test),
	KUNIT_CASE(brcmf_fwvid_null_vops_rejected_test),
	KUNIT_CASE(brcmf_fwvid_attach_detach_idempotent_test),
	KUNIT_CASE(brcmf_fwvid_drain_concurrent_detach_test),
	KUNIT_CASE(brcmf_fwvid_load_wait_and_guards_test),
	{}
};

static struct kunit_suite brcmf_fwvid_test_suite = {
	.name = "brcmfmac-fwvid",
	.test_cases = brcmf_fwvid_test_cases,
};

kunit_test_suite(brcmf_fwvid_test_suite);
#endif
