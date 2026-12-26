// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the Type-C mux lookup: a connector passes over a mux inside
 * a node that is not available, and still waits for one that is. The
 * connectors and muxes come from typec-mux-test.dtso.
 */
#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/usb/typec_mux.h>
#include <linux/workqueue.h>

/* The node at @path, put when the test ends, before the overlay goes. */
static struct device_node *mux_test_node(struct kunit *test, const char *path)
{
	struct device_node *np = of_find_node_by_path(path);

	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_put_kunit(test, np);
	return np;
}

KUNIT_DEFINE_ACTION_WRAPPER(mux_test_unregister, typec_mux_unregister,
			    struct typec_mux_dev *);

static int mux_test_sets;
static int mux_test_order[8];

static int mux_test_prepare(struct typec_mux_dev *mux_dev, struct typec_mux_state *state)
{
	return 0;
}

static int mux_test_set(struct typec_mux_dev *mux_dev, struct typec_mux_state *state)
{
	if (mux_test_sets >= 0 && (size_t)mux_test_sets < ARRAY_SIZE(mux_test_order))
		mux_test_order[mux_test_sets] = (long)typec_mux_get_drvdata(mux_dev);
	mux_test_sets++;
	return 0;
}

/*
 * Registers a mux on the route at @route, looks up the muxes of the
 * connector at @conn, and checks that exactly one of them is set.
 */
static void mux_test_lookup_one(struct kunit *test, const char *conn, const char *route)
{
	struct typec_mux_desc desc = { .set = mux_test_set, .name = "typec-mux-test" };
	struct typec_mux_state state = {};
	struct typec_mux_dev *mux_dev;
	struct typec_mux *mux;
	struct device *dev;

	dev = kunit_device_register(test, "typec-mux-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dev->driver);
	desc.fwnode = of_fwnode_handle(mux_test_node(test, route));
	mux_dev = typec_mux_register(dev, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux_dev);

	mux = fwnode_typec_mux_get(of_fwnode_handle(mux_test_node(test, conn)));
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, mux);
	if (!IS_ERR_OR_NULL(mux)) {
		mux_test_sets = 0;
		KUNIT_EXPECT_EQ(test, typec_mux_set(mux, &state), 0);
		KUNIT_EXPECT_EQ(test, mux_test_sets, 1);
		typec_mux_put(mux);
	}
	typec_mux_unregister(mux_dev);
}

/* Before, the lookup waited for good: nothing registers this mux. */
static void typec_mux_in_disabled_node_skipped_test(struct kunit *test)
{
	struct device_node *conn;
	struct typec_mux *mux;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, typec_mux_test));
	conn = mux_test_node(test, "/typec-mux-test/connector-off");

	mux = fwnode_typec_mux_get(of_fwnode_handle(conn));
	KUNIT_EXPECT_NULL(test, mux);
	typec_mux_put(mux);
}

static void typec_mux_in_available_node_waited_for_test(struct kunit *test)
{
	struct device_node *conn;
	struct typec_mux *mux;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, typec_mux_test));
	conn = mux_test_node(test, "/typec-mux-test/connector-on");

	mux = fwnode_typec_mux_get(of_fwnode_handle(conn));
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(mux), -EPROBE_DEFER);
	typec_mux_put(mux);
}

/* A mux that did register there is used all the same. */
static void typec_mux_registered_in_disabled_node_used_test(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, typec_mux_test));
	mux_test_lookup_one(test, "/typec-mux-test/connector-off",
			    "/typec-mux-test/processor-off/typec-routes/route@0");
}

/* The routes of a port that reaches both: only the available one is used. */
static void typec_mux_beside_disabled_route_test(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, typec_mux_test));
	mux_test_lookup_one(test, "/typec-mux-test/connector-both",
			    "/typec-mux-test/processor-on/typec-routes/route@1");
}

/*
 * Five mode-switch providers on one connector (four transactional routes
 * ahead of one non-transactional lane mux in DT): all five must be bound,
 * and the non-transactional lane mux must run before the transactional ones.
 */
static void typec_mux_five_providers_lane_first_test(struct kunit *test)
{
	static const char * const routes[] = {
		"/typec-mux-test/processor-on/typec-routes/route@2",
		"/typec-mux-test/processor-on/typec-routes/route@3",
		"/typec-mux-test/processor-on/typec-routes/route@4",
		"/typec-mux-test/processor-on/typec-routes/route@5",
	};
	struct typec_mux_state state = {};
	struct typec_mux_desc phy_desc = {
		.set = mux_test_set,
		.name = "typec-mux-phy",
		.drvdata = (void *)99L,
	};
	struct typec_mux_dev *mux_dev;
	struct typec_mux *mux;
	struct device *dev;
	size_t i;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, typec_mux_test));
	dev = kunit_device_register(test, "typec-mux-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dev->driver);

	for (i = 0; i < ARRAY_SIZE(routes); i++) {
		char name[32];
		struct typec_mux_desc desc = {
			.set = mux_test_set,
			.prepare = mux_test_prepare,
			.name = name,
			.drvdata = (void *)(long)(i + 1),
			.fwnode = of_fwnode_handle(mux_test_node(test, routes[i])),
		};

		snprintf(name, sizeof(name), "typec-mux-route-%zu", i);
		mux_dev = typec_mux_register(dev, &desc);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux_dev);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, mux_test_unregister,
							       mux_dev), 0);
	}

	phy_desc.fwnode = of_fwnode_handle(mux_test_node(test, "/typec-mux-test/phy-five"));
	mux_dev = typec_mux_register(dev, &phy_desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux_dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, mux_test_unregister, mux_dev), 0);

	mux = fwnode_typec_mux_get(of_fwnode_handle(
			mux_test_node(test, "/typec-mux-test/connector-five")));
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, mux);
	if (!IS_ERR_OR_NULL(mux)) {
		mux_test_sets = 0;
		KUNIT_EXPECT_EQ(test, typec_mux_set(mux, &state), 0);
		KUNIT_EXPECT_EQ(test, mux_test_sets, 5);
		KUNIT_EXPECT_EQ(test, mux_test_order[0], 99);
		for (i = 0; i < ARRAY_SIZE(routes); i++)
			KUNIT_EXPECT_EQ(test, mux_test_order[i + 1], (int)i + 1);
		typec_mux_put(mux);
	}
}

struct switch_test_priv {
	int *calls;
	enum typec_orientation last;
};

static int switch_test_set(struct typec_switch_dev *sw_dev,
			   enum typec_orientation orientation)
{
	struct switch_test_priv *priv = typec_switch_get_drvdata(sw_dev);

	(*priv->calls)++;
	priv->last = orientation;
	return 0;
}

static void switch_test_devm_unregister(void *data)
{
	typec_switch_unregister(data);
}

/*
 * Unbinding a switch provider frees its devres drvdata and clears
 * parent->driver while a consumer still holds a typec_switch handle.
 * Subsequent typec_switch_set() calls must return -ENODEV without calling
 * ->set(), and typec_switch_put() must not dereference parent->driver.
 */
static void typec_switch_unbind_after_get_test(struct kunit *test)
{
	struct typec_switch_desc desc = {
		.set = switch_test_set,
		.name = "typec-switch-test",
	};
	struct switch_test_priv *priv;
	struct typec_switch_dev *sw_dev;
	struct typec_switch *sw;
	struct device *dev;
	int calls = 0;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, typec_mux_test));
	dev = kunit_device_register(test, "typec-switch-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dev->driver);

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, priv);
	priv->calls = &calls;

	desc.fwnode = of_fwnode_handle(mux_test_node(test, "/typec-mux-test/switch-provider"));
	desc.drvdata = priv;
	sw_dev = typec_switch_register(dev, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw_dev);
	KUNIT_ASSERT_EQ(test, devm_add_action_or_reset(dev, switch_test_devm_unregister,
						       sw_dev), 0);

	sw = fwnode_typec_switch_get(of_fwnode_handle(
			mux_test_node(test, "/typec-mux-test/connector-switch")));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw);

	KUNIT_EXPECT_EQ(test, typec_switch_set(sw, TYPEC_ORIENTATION_NORMAL), 0);
	KUNIT_EXPECT_EQ(test, calls, 1);
	KUNIT_EXPECT_EQ(test, priv->last, TYPEC_ORIENTATION_NORMAL);

	/* Simulate provider unbind: unregisters sw_dev, frees priv, clears dev->driver. */
	kunit_device_unregister(test, dev);

	KUNIT_EXPECT_EQ(test, typec_switch_set(sw, TYPEC_ORIENTATION_REVERSE), -ENODEV);
	KUNIT_EXPECT_EQ(test, calls, 1);

	typec_switch_put(sw);
}

struct switch_drain_ctx {
	struct typec_switch *sw;
	struct typec_switch_dev *sw_dev;
	struct completion entered;
	struct completion release;
	struct completion set_done;
	struct completion unreg_done;
	struct work_struct set_work;
	struct work_struct unreg_work;
	int set_ret;
};

static int switch_drain_set(struct typec_switch_dev *sw_dev,
			    enum typec_orientation orientation)
{
	struct switch_drain_ctx *ctx = typec_switch_get_drvdata(sw_dev);

	complete(&ctx->entered);
	wait_for_completion_timeout(&ctx->release, msecs_to_jiffies(5000));
	return 0;
}

static void switch_drain_set_work(struct work_struct *work)
{
	struct switch_drain_ctx *ctx = container_of(work, struct switch_drain_ctx, set_work);

	ctx->set_ret = typec_switch_set(ctx->sw, TYPEC_ORIENTATION_NORMAL);
	complete(&ctx->set_done);
}

static void switch_drain_unreg_work(struct work_struct *work)
{
	struct switch_drain_ctx *ctx = container_of(work, struct switch_drain_ctx, unreg_work);

	typec_switch_unregister(ctx->sw_dev);
	complete(&ctx->unreg_done);
}

/*
 * typec_switch_unregister() must wait for an in-flight typec_switch_set()
 * callback to finish before returning and allowing provider teardown.
 */
static void typec_switch_unregister_drains_set_test(struct kunit *test)
{
	struct switch_drain_ctx *ctx;
	struct typec_switch_desc desc = {
		.set = switch_drain_set,
		.name = "typec-switch-drain-test",
	};
	struct device *dev;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, typec_mux_test));
	dev = kunit_device_register(test, "typec-switch-drain-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_completion(&ctx->entered);
	init_completion(&ctx->release);
	init_completion(&ctx->set_done);
	init_completion(&ctx->unreg_done);
	INIT_WORK(&ctx->set_work, switch_drain_set_work);
	INIT_WORK(&ctx->unreg_work, switch_drain_unreg_work);

	desc.fwnode = of_fwnode_handle(mux_test_node(test, "/typec-mux-test/switch-provider"));
	desc.drvdata = ctx;
	ctx->sw_dev = typec_switch_register(dev, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->sw_dev);

	ctx->sw = fwnode_typec_switch_get(of_fwnode_handle(
			mux_test_node(test, "/typec-mux-test/connector-switch")));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->sw);

	queue_work(system_unbound_wq, &ctx->set_work);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->entered, msecs_to_jiffies(5000)),
			0UL);

	queue_work(system_unbound_wq, &ctx->unreg_work);
	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&ctx->unreg_done, msecs_to_jiffies(20)),
			0UL);

	complete(&ctx->release);
	KUNIT_EXPECT_NE(test,
			wait_for_completion_timeout(&ctx->set_done, msecs_to_jiffies(5000)),
			0UL);
	KUNIT_EXPECT_NE(test,
			wait_for_completion_timeout(&ctx->unreg_done, msecs_to_jiffies(5000)),
			0UL);
	flush_work(&ctx->set_work);
	flush_work(&ctx->unreg_work);

	KUNIT_EXPECT_EQ(test, ctx->set_ret, 0);
	KUNIT_EXPECT_EQ(test, typec_switch_set(ctx->sw, TYPEC_ORIENTATION_REVERSE), -ENODEV);
	typec_switch_put(ctx->sw);
}

static struct kunit_case typec_mux_test_cases[] = {
	KUNIT_CASE(typec_mux_in_disabled_node_skipped_test),
	KUNIT_CASE(typec_mux_in_available_node_waited_for_test),
	KUNIT_CASE(typec_mux_registered_in_disabled_node_used_test),
	KUNIT_CASE(typec_mux_beside_disabled_route_test),
	KUNIT_CASE(typec_mux_five_providers_lane_first_test),
	KUNIT_CASE(typec_switch_unbind_after_get_test),
	KUNIT_CASE(typec_switch_unregister_drains_set_test),
	{}
};

static struct kunit_suite typec_mux_test_suite = {
	.name = "typec_mux_lookup",
	.test_cases = typec_mux_test_cases,
};

kunit_test_suite(typec_mux_test_suite);

MODULE_DESCRIPTION("KUnit tests for the USB Type-C mux lookup");
MODULE_LICENSE("GPL");
