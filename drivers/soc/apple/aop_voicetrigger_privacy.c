// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Capture privacy integration for the Apple AOP voice trigger.
 *
 * The voice trigger listens on the AOP's low-power microphone input. When
 * the device tree wires an indicator route (on the voice trigger node or its
 * sibling AOP audio node) to the internal display, listening is admitted only
 * once the display confirms the indicator, and is revoked when the panel goes
 * off or the indicator can no longer be shown.
 */

#include <kunit/static_stub.h>
#include <linux/capture_privacy.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "aop_voicetrigger_privacy.h"

struct aop_vt_privacy {
	struct list_head list;
	struct device *dev;
	struct device_node *display;
	struct capture_privacy_handle *h;
	void (*revoke_cb)(void *data);
	void *cb_data;
	/* Serializes acquire, release, and shutdown. */
	struct mutex op_lock;
	/* Protects active, desktop, and closed for sysfs and callbacks. */
	spinlock_t lock;
	struct work_struct notify_work;
	bool active;
	bool desktop;
	bool cover_updated;
	bool revoked;
	bool closed;
	bool sysfs_added;
};

static LIST_HEAD(vt_privacy_list);
static DEFINE_MUTEX(vt_privacy_list_lock);

static struct aop_vt_privacy *vt_privacy_find(struct device *dev)
{
	struct aop_vt_privacy *ctx;

	list_for_each_entry(ctx, &vt_privacy_list, list) {
		if (ctx->dev == dev)
			return ctx;
	}
	return NULL;
}

static struct device_node *vt_find_display(struct device *dev)
{
	struct device_node *np, *audio;

	if (dev->of_node) {
		np = of_parse_phandle(dev->of_node, "apple,lpai-indicator", 0);
		if (np)
			return np;
	}
	if (!dev->parent || !dev->parent->of_node)
		return NULL;
	audio = of_get_child_by_name(dev->parent->of_node, "audio");
	if (!audio)
		return NULL;
	np = of_parse_phandle(audio, "apple,lpai-indicator", 0);
	of_node_put(audio);
	return np;
}

static void vt_notify_work(struct work_struct *work)
{
	struct aop_vt_privacy *ctx =
		container_of(work, struct aop_vt_privacy, notify_work);

	sysfs_notify(&ctx->dev->kobj, NULL, "capture_privacy_indicator");
}

static void vt_privacy_revoke(void *data)
{
	struct aop_vt_privacy *ctx = data;

	WRITE_ONCE(ctx->revoked, true);
	if (ctx->revoke_cb)
		ctx->revoke_cb(ctx->cb_data);
}

static void vt_privacy_cover(void *data, enum capture_privacy_cover cover)
{
	struct aop_vt_privacy *ctx = data;
	bool desktop = cover != CAPTURE_PRIVACY_COVER_KERNEL;
	bool changed;

	scoped_guard(spinlock_irqsave, &ctx->lock) {
		changed = ctx->active && ctx->desktop != desktop;
		ctx->desktop = desktop;
		ctx->cover_updated = true;
	}
	if (changed)
		schedule_work(&ctx->notify_work);
}

static const struct capture_privacy_consumer_ops vt_privacy_ops = {
	.revoke = vt_privacy_revoke,
	.cover_changed = vt_privacy_cover,
};

static ssize_t capture_privacy_indicator_show(struct device *dev,
					      struct device_attribute *attr,
					      char *buf)
{
	struct device_node *display = NULL;
	bool desktop = false;

	scoped_guard(mutex, &vt_privacy_list_lock) {
		struct aop_vt_privacy *ctx = vt_privacy_find(dev);

		if (ctx && ctx->display) {
			display = of_node_get(ctx->display);
			scoped_guard(spinlock_irqsave, &ctx->lock)
				desktop = ctx->active && ctx->desktop;
		}
	}
	if (!display)
		return sysfs_emit(buf, "none\n");

	if (!desktop)
		desktop = !capture_privacy_claims(of_fwnode_handle(display),
						  CAPTURE_PRIVACY_MIC_RAW);
	of_node_put(display);
	return sysfs_emit(buf, desktop ? "none\n" : "kernel\n");
}
static DEVICE_ATTR_RO(capture_privacy_indicator);

static ssize_t capture_active_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	bool active = false;

	scoped_guard(mutex, &vt_privacy_list_lock) {
		struct aop_vt_privacy *ctx = vt_privacy_find(dev);

		if (ctx) {
			scoped_guard(spinlock_irqsave, &ctx->lock)
				active = ctx->active;
		}
	}
	return sysfs_emit(buf, "%d\n", active);
}
static DEVICE_ATTR_RO(capture_active);

static struct capture_privacy_handle *
vt_cp_acquire(struct aop_vt_privacy *ctx)
{
	KUNIT_STATIC_STUB_REDIRECT(vt_cp_acquire, ctx);
	return capture_privacy_acquire(ctx->dev, of_fwnode_handle(ctx->display),
				       CAPTURE_PRIVACY_MIC_RAW,
				       &vt_privacy_ops, ctx);
}

static void vt_cp_release(struct capture_privacy_handle *h)
{
	KUNIT_STATIC_STUB_REDIRECT(vt_cp_release, h);
	capture_privacy_release(h);
}

static enum capture_privacy_cover vt_cp_cover(struct capture_privacy_handle *h)
{
	KUNIT_STATIC_STUB_REDIRECT(vt_cp_cover, h);
	return capture_privacy_cover(h);
}

static void vt_set_state(struct aop_vt_privacy *ctx, bool active, bool desktop,
			 bool preserve_cover)
{
	bool active_changed, owner_changed;

	scoped_guard(spinlock_irqsave, &ctx->lock) {
		bool next_desktop = (preserve_cover && ctx->cover_updated) ?
			ctx->desktop : desktop;

		active_changed = ctx->active != active;
		owner_changed = ctx->display &&
			((ctx->active && ctx->desktop) != (active && next_desktop));
		ctx->active = active;
		ctx->desktop = next_desktop;
	}
	if (owner_changed)
		sysfs_notify(&ctx->dev->kobj, NULL, "capture_privacy_indicator");
	if (active_changed)
		sysfs_notify(&ctx->dev->kobj, NULL, "capture_active");
}

void *apple_aop_vt_privacy_init(struct device *dev,
				void (*revoke_cb)(void *data), void *cb_data)
{
	struct aop_vt_privacy *ctx;
	int ret;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return NULL;

	INIT_LIST_HEAD(&ctx->list);

	ctx->dev = get_device(dev);
	ctx->display = vt_find_display(dev);
	ctx->revoke_cb = revoke_cb;
	ctx->cb_data = cb_data;
	mutex_init(&ctx->op_lock);
	spin_lock_init(&ctx->lock);
	INIT_WORK(&ctx->notify_work, vt_notify_work);

	scoped_guard(mutex, &vt_privacy_list_lock)
		list_add(&ctx->list, &vt_privacy_list);

	ret = device_create_file(dev, &dev_attr_capture_privacy_indicator);
	if (ret) {
		dev_warn(dev, "capture_privacy_indicator sysfs not created: %d\n", ret);
	} else {
		ret = device_create_file(dev, &dev_attr_capture_active);
		if (ret) {
			device_remove_file(dev, &dev_attr_capture_privacy_indicator);
			dev_warn(dev, "capture_active sysfs not created: %d\n", ret);
		} else {
			ctx->sysfs_added = true;
		}
	}

	return ctx;
}

void apple_aop_vt_privacy_shutdown(void *p)
{
	struct aop_vt_privacy *ctx = p;

	if (!ctx)
		return;

	scoped_guard(mutex, &ctx->op_lock) {
		ctx->closed = true;
		if (ctx->h) {
			vt_cp_release(ctx->h);
			ctx->h = NULL;
		}
		WRITE_ONCE(ctx->revoked, false);
	}
	vt_set_state(ctx, false, false, false);
	cancel_work_sync(&ctx->notify_work);
	if (ctx->sysfs_added) {
		device_remove_file(ctx->dev, &dev_attr_capture_active);
		device_remove_file(ctx->dev, &dev_attr_capture_privacy_indicator);
		ctx->sysfs_added = false;
	}
	scoped_guard(mutex, &vt_privacy_list_lock)
		list_del_init(&ctx->list);
}

void apple_aop_vt_privacy_exit(void *p)
{
	struct aop_vt_privacy *ctx = p;

	if (!ctx)
		return;

	apple_aop_vt_privacy_shutdown(ctx);
	of_node_put(ctx->display);
	put_device(ctx->dev);
	kfree(ctx);
}

int apple_aop_vt_privacy_acquire(void *p)
{
	struct aop_vt_privacy *ctx = p;
	struct capture_privacy_handle *h;
	bool desktop;

	if (!ctx)
		return 0;

	guard(mutex)(&ctx->op_lock);
	if (ctx->closed)
		return -ENODEV;

	if (ctx->h) {
		if (!READ_ONCE(ctx->revoked))
			return 0;
		vt_cp_release(ctx->h);
		ctx->h = NULL;
	}

	if (!ctx->display) {
		WRITE_ONCE(ctx->revoked, false);
		vt_set_state(ctx, true, false, false);
		return 0;
	}

	/*
	 * Clear revoked and cover_updated before acquiring the new handle so
	 * callbacks arriving once capture_privacy_acquire() unlocks panel->ctl
	 * are never clobbered.
	 */
	WRITE_ONCE(ctx->revoked, false);
	scoped_guard(spinlock_irqsave, &ctx->lock)
		ctx->cover_updated = false;

	h = vt_cp_acquire(ctx);
	if (IS_ERR(h))
		return PTR_ERR(h);

	if (READ_ONCE(ctx->revoked)) {
		vt_cp_release(h);
		return -EPIPE;
	}

	ctx->h = h;
	desktop = vt_cp_cover(h) != CAPTURE_PRIVACY_COVER_KERNEL;
	vt_set_state(ctx, true, desktop, true);
	return 0;
}

void apple_aop_vt_privacy_release(void *p)
{
	struct aop_vt_privacy *ctx = p;

	if (!ctx)
		return;

	guard(mutex)(&ctx->op_lock);
	if (ctx->h) {
		vt_cp_release(ctx->h);
		ctx->h = NULL;
	}
	WRITE_ONCE(ctx->revoked, false);
	vt_set_state(ctx, false, false, false);
}

#if IS_ENABLED(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/device.h>
#include <kunit/test.h>

struct vt_privacy_test_state {
	struct aop_vt_privacy *ctx;
	struct capture_privacy_handle *next_handle;
	enum capture_privacy_cover initial_cover;
	bool revoke_during_acquire;
	bool cover_race_to_desktop;
	unsigned int acquire_calls;
	unsigned int release_calls;
	unsigned int revoke_cb_calls;
};

static void vt_privacy_test_revoke_cb(void *data)
{
	struct vt_privacy_test_state *st = data;

	st->revoke_cb_calls++;
}

static struct capture_privacy_handle *
vt_privacy_test_stub_acquire(struct aop_vt_privacy *ctx)
{
	struct vt_privacy_test_state *st = kunit_get_current_test()->priv;
	struct capture_privacy_handle *h = st->next_handle;

	st->acquire_calls++;
	if (st->revoke_during_acquire)
		vt_privacy_revoke(ctx);
	return h;
}

static void vt_privacy_test_stub_release(struct capture_privacy_handle *h)
{
	struct vt_privacy_test_state *st = kunit_get_current_test()->priv;

	st->release_calls++;
}

static enum capture_privacy_cover
vt_privacy_test_stub_cover(struct capture_privacy_handle *h)
{
	struct vt_privacy_test_state *st = kunit_get_current_test()->priv;
	enum capture_privacy_cover cover = st->initial_cover;

	if (st->cover_race_to_desktop)
		vt_privacy_cover(st->ctx, CAPTURE_PRIVACY_COVER_DESKTOP);
	return cover;
}

static struct aop_vt_privacy *
vt_privacy_test_alloc(struct kunit *test, struct vt_privacy_test_state *st)
{
	struct device *dev;
	struct device_node *fake_np;
	struct aop_vt_privacy *ctx;

	dev = kunit_device_register(test, "aop-vt-privacy-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	fake_np = kunit_kzalloc(test, sizeof(*fake_np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_np);

	ctx = apple_aop_vt_privacy_init(dev, vt_privacy_test_revoke_cb, st);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->display = fake_np;
	st->ctx = ctx;

	test->priv = st;
	kunit_activate_static_stub(test, vt_cp_acquire,
				   vt_privacy_test_stub_acquire);
	kunit_activate_static_stub(test, vt_cp_release,
				   vt_privacy_test_stub_release);
	kunit_activate_static_stub(test, vt_cp_cover,
				   vt_privacy_test_stub_cover);
	return ctx;
}

static void vt_privacy_test_cleanup(struct aop_vt_privacy *ctx)
{
	/* Avoid of_node_put() on the KUnit-allocated dummy device_node. */
	ctx->display = NULL;
	apple_aop_vt_privacy_exit(ctx);
}

static void vt_privacy_test_revoke_during_acquire(struct kunit *test)
{
	struct vt_privacy_test_state st = {
		.next_handle = (struct capture_privacy_handle *)0x1234,
		.initial_cover = CAPTURE_PRIVACY_COVER_KERNEL,
		.revoke_during_acquire = true,
	};
	struct aop_vt_privacy *ctx = vt_privacy_test_alloc(test, &st);

	KUNIT_EXPECT_EQ(test, apple_aop_vt_privacy_acquire(ctx), -EPIPE);
	KUNIT_EXPECT_EQ(test, st.acquire_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.release_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.revoke_cb_calls, 1U);
	KUNIT_EXPECT_NULL(test, ctx->h);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->revoked));
	KUNIT_EXPECT_FALSE(test, ctx->active);

	vt_privacy_test_cleanup(ctx);
}

static void vt_privacy_test_cover_race_preserves_latest(struct kunit *test)
{
	struct vt_privacy_test_state st = {
		.next_handle = (struct capture_privacy_handle *)0x2345,
		.initial_cover = CAPTURE_PRIVACY_COVER_KERNEL,
		.cover_race_to_desktop = true,
	};
	struct aop_vt_privacy *ctx = vt_privacy_test_alloc(test, &st);

	KUNIT_ASSERT_EQ(test, apple_aop_vt_privacy_acquire(ctx), 0);
	KUNIT_EXPECT_PTR_EQ(test, ctx->h, st.next_handle);
	KUNIT_EXPECT_TRUE(test, ctx->active);
	KUNIT_EXPECT_TRUE(test, ctx->desktop);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->revoked));

	/* Re-acquiring after a later revoke replaces the stale handle cleanly. */
	vt_privacy_revoke(ctx);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->revoked));
	st.next_handle = (struct capture_privacy_handle *)0x3456;
	st.cover_race_to_desktop = false;
	KUNIT_ASSERT_EQ(test, apple_aop_vt_privacy_acquire(ctx), 0);
	KUNIT_EXPECT_EQ(test, st.release_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, ctx->h, st.next_handle);
	KUNIT_EXPECT_FALSE(test, ctx->desktop);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->revoked));

	vt_privacy_test_cleanup(ctx);
	KUNIT_EXPECT_EQ(test, st.release_calls, 2U);
}

static struct kunit_case vt_privacy_test_cases[] = {
	KUNIT_CASE(vt_privacy_test_revoke_during_acquire),
	KUNIT_CASE(vt_privacy_test_cover_race_preserves_latest),
	{}
};

static struct kunit_suite vt_privacy_test_suite = {
	.name = "apple-aop-vt-privacy",
	.test_cases = vt_privacy_test_cases,
};

kunit_test_suite(vt_privacy_test_suite);
#endif
