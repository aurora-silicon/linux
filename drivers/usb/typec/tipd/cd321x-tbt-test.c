// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the CD321x USB4/Thunderbolt router lookup
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/suspend.h>
#include <linux/usb/typec_mux.h>
#include <linux/workqueue.h>

#include "tps6598x.h"

/*
 * A Type-C connector whose port@2 is linked to a USB4 router, as on the M1
 * and M2 machines, and a connector without such a link.
 */
static const struct software_node cd321x_test_router_ep;
static const struct software_node cd321x_test_connector_ep;

static const struct property_entry cd321x_test_router_props[] = {
	PROPERTY_ENTRY_BOOL("thunderbolt-switch"),
	{ }
};

static const struct software_node cd321x_test_router = {
	.name = "cd321x-test-router",
	.properties = cd321x_test_router_props,
};

static const struct software_node cd321x_test_router_port = {
	.name = "port@1",
	.parent = &cd321x_test_router,
};

static const struct software_node_ref_args cd321x_test_router_refs[] = {
	SOFTWARE_NODE_REFERENCE(&cd321x_test_connector_ep),
};

static const struct property_entry cd321x_test_router_ep_props[] = {
	PROPERTY_ENTRY_REF_ARRAY("remote-endpoint", cd321x_test_router_refs),
	{ }
};

static const struct software_node cd321x_test_router_ep = {
	.name = "endpoint",
	.parent = &cd321x_test_router_port,
	.properties = cd321x_test_router_ep_props,
};

static const struct software_node cd321x_test_connector = {
	.name = "cd321x-test-connector",
};

static const struct software_node cd321x_test_connector_port = {
	.name = "port@2",
	.parent = &cd321x_test_connector,
};

static const struct software_node_ref_args cd321x_test_connector_refs[] = {
	SOFTWARE_NODE_REFERENCE(&cd321x_test_router_ep),
};

static const struct property_entry cd321x_test_connector_ep_props[] = {
	PROPERTY_ENTRY_REF_ARRAY("remote-endpoint", cd321x_test_connector_refs),
	{ }
};

static const struct software_node cd321x_test_connector_ep = {
	.name = "endpoint",
	.parent = &cd321x_test_connector_port,
	.properties = cd321x_test_connector_ep_props,
};

static const struct software_node cd321x_test_plain_connector = {
	.name = "cd321x-test-plain-connector",
};

/* The router of another port */
static const struct software_node cd321x_test_other_router = {
	.name = "cd321x-test-other-router",
	.properties = cd321x_test_router_props,
};

static const struct software_node * const cd321x_test_nodes[] = {
	&cd321x_test_router,
	&cd321x_test_router_port,
	&cd321x_test_router_ep,
	&cd321x_test_connector,
	&cd321x_test_connector_port,
	&cd321x_test_connector_ep,
	&cd321x_test_plain_connector,
	&cd321x_test_other_router,
	NULL
};

struct cd321x_tbt_test {
	struct device *dev;
	unsigned int set_calls;
	int last_state;
	/* What the router's sleep_stop answers: the selected sleep powers it off. */
	bool sleep_powers_off;
	/* What the router answers to TYPEC_THUNDERBOLT_SWITCH_SLEEP. */
	int sleep_ret;
};

static void cd321x_tbt_test_unregister_nodes(void *unused)
{
	software_node_unregister_node_group(cd321x_test_nodes);
}

static int cd321x_tbt_test_init(struct kunit *test)
{
	struct cd321x_tbt_test *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = ctx;

	ret = software_node_register_node_group(cd321x_test_nodes);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kunit_add_action_or_reset(test, cd321x_tbt_test_unregister_nodes,
					NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ctx->dev = kunit_device_register(test, "cd321x");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->dev);
	return 0;
}

static int cd321x_tbt_test_set(struct typec_thunderbolt_switch_dev *sw,
			       const struct typec_thunderbolt_switch_data *data)
{
	/* Not kunit_get_current_test(): the session is restored from a workqueue. */
	struct cd321x_tbt_test *ctx = typec_thunderbolt_switch_get_drvdata(sw);

	ctx->set_calls++;
	ctx->last_state = data->state;
	return data->state == TYPEC_THUNDERBOLT_SWITCH_SLEEP ? ctx->sleep_ret : 0;
}

static bool cd321x_tbt_test_sleep_stop(struct typec_thunderbolt_switch_dev *sw)
{
	struct cd321x_tbt_test *ctx = typec_thunderbolt_switch_get_drvdata(sw);

	return ctx->sleep_powers_off;
}

static void cd321x_tbt_test_unregister_switch(void *sw)
{
	typec_thunderbolt_switch_unregister(sw);
}

/* A connector without a router link never waits. */
static void cd321x_tbt_no_router_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct typec_thunderbolt_switch *sw;
	bool late = true;

	sw = cd321x_tbt_switch_get(ctx->dev,
				   software_node_fwnode(&cd321x_test_plain_connector),
				   &late);
	KUNIT_EXPECT_NULL(test, sw);
	KUNIT_EXPECT_FALSE(test, late);
}

/* A router whose driver has registered its switch is used. */
static void cd321x_tbt_router_bound_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct typec_thunderbolt_switch_desc desc = {
		.fwnode = software_node_fwnode(&cd321x_test_router),
		.set = cd321x_tbt_test_set,
		.drvdata = ctx,
	};
	struct typec_thunderbolt_switch_dev *sw_dev;
	struct typec_thunderbolt_switch *sw;
	struct device *router;
	bool late = true;
	int ret;

	router = kunit_device_register(test, "router");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, router);
	/* The lookup takes a reference on the router driver's module. */
	KUNIT_ASSERT_NOT_NULL(test, router->driver);

	sw_dev = typec_thunderbolt_switch_register(router, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw_dev);
	ret = kunit_add_action_or_reset(test, cd321x_tbt_test_unregister_switch,
					sw_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	sw = cd321x_tbt_switch_get(ctx->dev,
				   software_node_fwnode(&cd321x_test_connector),
				   &late);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, sw);
	KUNIT_EXPECT_FALSE(test, late);
	typec_thunderbolt_switch_put(sw);
}

/*
 * A router that has not registered its switch does not keep the port from
 * probing, even while the driver core still waits for missing dependencies:
 * the port is told to take the router when it binds.
 */
static void cd321x_tbt_router_pending_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct typec_thunderbolt_switch *sw;
	bool late = false;

	sw = cd321x_tbt_switch_get(ctx->dev,
				   software_node_fwnode(&cd321x_test_connector),
				   &late);
	KUNIT_EXPECT_NULL(test, sw);
	KUNIT_EXPECT_TRUE(test, late);
}

static int cd321x_tbt_test_notify(struct notifier_block *nb,
				  unsigned long event, void *data)
{
	return NOTIFY_OK;
}

/* Safe to repeat: tests release a port early to check the result. */
static void cd321x_tbt_test_release_port(struct cd321x *cd)
{
	cd321x_stop_work(cd);
	typec_thunderbolt_switch_put(cd->tbt_switch);
	cd->tbt_switch = NULL;
	fwnode_handle_put(cd->tbt_fwnode);
	cd->tbt_fwnode = NULL;
}

static void cd321x_tbt_test_release_port_action(void *cd)
{
	cd321x_tbt_test_release_port(cd);
}

/* A port that probed without its router, with no hardware behind it */
static struct cd321x *cd321x_tbt_test_late_port(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd;
	int ret;

	cd = kunit_kzalloc(test, sizeof(*cd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cd);
	mutex_init(&cd->tps.lock);
	cd->tps.dev = ctx->dev;
	/* Still initializing: the queued cable read stops before the hardware. */
	cd321x_init_work(cd);
	cd->tbt_notifier.notifier_call = cd321x_tbt_test_notify;
	/* Leave no freed port on the global watch list if an assertion fails. */
	ret = kunit_add_action_or_reset(test, cd321x_tbt_test_release_port_action,
					cd);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return cd;
}

static void cd321x_tbt_test_add_router_ordered(struct kunit *test,
					       const struct software_node *node,
					       bool pd_ordered_stop)
{
	struct typec_thunderbolt_switch_desc desc = {
		.fwnode = software_node_fwnode(node),
		.set = cd321x_tbt_test_set,
		.drvdata = test->priv,
		.name = node->name,
		.pd_ordered_stop = pd_ordered_stop,
		.sleep_stop = cd321x_tbt_test_sleep_stop,
	};
	struct typec_thunderbolt_switch_dev *sw_dev;
	struct device *router;
	int ret;

	router = kunit_device_register(test, node->name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, router);
	sw_dev = typec_thunderbolt_switch_register(router, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw_dev);
	ret = kunit_add_action_or_reset(test, cd321x_tbt_test_unregister_switch,
					sw_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
}

static void cd321x_tbt_test_add_router(struct kunit *test,
				       const struct software_node *node)
{
	cd321x_tbt_test_add_router_ordered(test, node, false);
}

/* A router that registers after the port gave up is taken; the cable is reread. */
static void cd321x_tbt_router_binds_late_test(struct kunit *test)
{
	struct cd321x *cd = cd321x_tbt_test_late_port(test);
	int ret;

	ret = cd321x_tbt_watch_late(cd, software_node_fwnode(&cd321x_test_connector));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, cd->tbt_watch_registered);
	flush_work(&cd->tbt_attach_work);
	KUNIT_EXPECT_NULL(test, cd->tbt_switch);
	KUNIT_EXPECT_EQ(test, atomic_read(&cd->restore_event), 0);

	cd321x_tbt_test_add_router(test, &cd321x_test_router);
	flush_work(&cd->tbt_attach_work);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, cd->tbt_switch);
	KUNIT_EXPECT_TRUE(test, cd->tbt_notifier_registered);
	KUNIT_EXPECT_EQ(test, atomic_read(&cd->restore_event), 1);

	cd321x_tbt_test_release_port(cd);
	KUNIT_EXPECT_FALSE(test, cd->tbt_watch_registered);
	KUNIT_EXPECT_FALSE(test, cd->tbt_notifier_registered);
}

/* A router that registered before the watch started is not missed. */
static void cd321x_tbt_router_bound_before_watch_test(struct kunit *test)
{
	struct cd321x *cd = cd321x_tbt_test_late_port(test);
	int ret;

	cd321x_tbt_test_add_router(test, &cd321x_test_router);
	ret = cd321x_tbt_watch_late(cd, software_node_fwnode(&cd321x_test_connector));
	KUNIT_ASSERT_EQ(test, ret, 0);
	flush_work(&cd->tbt_attach_work);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, cd->tbt_switch);
	KUNIT_EXPECT_EQ(test, atomic_read(&cd->restore_event), 1);
}

/* Another port's router binding leaves this port waiting for its own. */
static void cd321x_tbt_other_router_binds_test(struct kunit *test)
{
	struct cd321x *cd = cd321x_tbt_test_late_port(test);
	int ret;

	ret = cd321x_tbt_watch_late(cd, software_node_fwnode(&cd321x_test_connector));
	KUNIT_ASSERT_EQ(test, ret, 0);
	cd321x_tbt_test_add_router(test, &cd321x_test_other_router);
	flush_work(&cd->tbt_attach_work);
	KUNIT_EXPECT_NULL(test, cd->tbt_switch);
	KUNIT_EXPECT_EQ(test, atomic_read(&cd->restore_event), 0);
	KUNIT_EXPECT_TRUE(test, cd->tbt_watch_registered);
}

/* A port that is going away no longer takes a router that binds. */
static void cd321x_tbt_router_binds_after_removal_test(struct kunit *test)
{
	struct cd321x *cd = cd321x_tbt_test_late_port(test);
	int ret;

	ret = cd321x_tbt_watch_late(cd, software_node_fwnode(&cd321x_test_connector));
	KUNIT_ASSERT_EQ(test, ret, 0);
	cd321x_stop_work(cd);
	cd321x_tbt_test_add_router(test, &cd321x_test_router);
	flush_work(&cd->tbt_attach_work);
	KUNIT_EXPECT_NULL(test, cd->tbt_switch);
	KUNIT_EXPECT_FALSE(test, cd->tbt_notifier_registered);
}

/* A router that unbinds and binds again is taken again; the cable is reread. */
static void cd321x_tbt_router_rebinds_test(struct kunit *test)
{
	struct cd321x *cd = cd321x_tbt_test_late_port(test);
	struct typec_thunderbolt_switch_desc desc = {
		.fwnode = software_node_fwnode(&cd321x_test_router),
		.set = cd321x_tbt_test_set,
		.drvdata = test->priv,
		.name = "router-first",
	};
	struct typec_thunderbolt_switch_dev *sw_dev;
	struct device *router;
	int ret;

	router = kunit_device_register(test, "router-first");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, router);
	sw_dev = typec_thunderbolt_switch_register(router, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw_dev);

	ret = cd321x_tbt_watch_late(cd, software_node_fwnode(&cd321x_test_connector));
	KUNIT_ASSERT_EQ(test, ret, 0);
	flush_work(&cd->tbt_attach_work);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cd->tbt_switch);
	KUNIT_EXPECT_TRUE(test, typec_thunderbolt_switch_is_live(cd->tbt_switch));
	KUNIT_EXPECT_EQ(test, atomic_read(&cd->restore_event), 1);
	atomic_set(&cd->restore_event, 0);

	typec_thunderbolt_switch_unregister(sw_dev);
	KUNIT_EXPECT_FALSE(test, typec_thunderbolt_switch_is_live(cd->tbt_switch));

	cd321x_tbt_test_add_router(test, &cd321x_test_router);
	flush_work(&cd->tbt_attach_work);
	KUNIT_EXPECT_TRUE(test, typec_thunderbolt_switch_is_live(cd->tbt_switch));
	KUNIT_EXPECT_TRUE(test, cd->tbt_notifier_registered);
	KUNIT_EXPECT_EQ(test, atomic_read(&cd->restore_event), 1);

	cd321x_tbt_test_release_port(cd);
	KUNIT_EXPECT_FALSE(test, cd->tbt_notifier_registered);
}

/* A port with a live router, as the cable events find it. */
static struct cd321x *cd321x_tbt_test_port(struct kunit *test, bool pd_ordered_stop)
{
	struct cd321x *cd = cd321x_tbt_test_late_port(test);
	int ret;

	ret = cd321x_tbt_watch_late(cd, software_node_fwnode(&cd321x_test_connector));
	KUNIT_ASSERT_EQ(test, ret, 0);
	flush_work(&cd->tbt_attach_work);
	cd321x_tbt_test_add_router_ordered(test, &cd321x_test_router, pd_ordered_stop);
	flush_work(&cd->tbt_attach_work);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cd->tbt_switch);
	/* Taking the router queued a cable read: let it stop while still initializing. */
	flush_delayed_work(&cd->resume_work);
	scoped_guard(mutex, &cd->tps.lock)
		cd->pm.phase = CD321X_PM_RUNNING;
	return cd;
}

static struct cd321x *cd321x_tbt_test_live_port(struct kunit *test)
{
	return cd321x_tbt_test_port(test, false);
}

/* A reboot closes the router's session at once and keeps cable events away. */
static void cd321x_tbt_reboot_closes_session_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_live_port(test);

	KUNIT_EXPECT_EQ(test, cd321x_reboot_notify(&cd->reboot_nb, SYS_RESTART, NULL),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 1);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_OFF);
	KUNIT_EXPECT_FALSE(test, cd321x_pm_can_update(&cd->pm));
}

/* Only a reboot, halt or power off closes the session. */
static void cd321x_tbt_reboot_other_action_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_live_port(test);

	KUNIT_EXPECT_EQ(test, cd321x_reboot_notify(&cd->reboot_nb, 0, NULL), NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);
	KUNIT_EXPECT_TRUE(test, cd321x_pm_can_update(&cd->pm));
}

/* A router that stops on its own is not stopped by the port before sleep. */
static void cd321x_tbt_sleep_router_stops_itself_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_live_port(test);

	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);
}

/* A router that asks for it is put to sleep by the port and woken after. */
static void cd321x_tbt_sleep_router_ordered_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_port(test, true);

	/* Deep sleep: the router's domains go away. */
	ctx->sleep_powers_off = true;

	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 1);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_SLEEP);
	/* The port is gated for sleep; there is no controller to reread after it. */
	scoped_guard(mutex, &cd->tps.lock) {
		KUNIT_EXPECT_EQ(test, cd->pm.phase, CD321X_PM_PREPARED);
		cd->pm.phase = CD321X_PM_INITIALIZING;
	}
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL),
			NOTIFY_OK);
	flush_work(&cd->session_work);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 2);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_WAKE);
}

/*
 * s2idle and freeze keep an ordered router up: the port leaves it alone, so a
 * dock's tunnels cannot refuse the sleep, and nothing is owed after it.
 */
static void cd321x_tbt_sleep_router_kept_up_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_port(test, true);

	ctx->sleep_powers_off = false;
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);
	KUNIT_EXPECT_FALSE(test, cd->session_pm_armed);
	scoped_guard(mutex, &cd->tps.lock)
		KUNIT_EXPECT_EQ(test, cd->pm.phase, CD321X_PM_RUNNING);
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);
}

/* The answer is asked at every PM_SUSPEND_PREPARE: s2idle, then deep, then s2idle. */
static void cd321x_tbt_sleep_follows_selected_state_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_port(test, true);

	ctx->sleep_powers_off = false;
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);

	ctx->sleep_powers_off = true;
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_SLEEP);
	scoped_guard(mutex, &cd->tps.lock)
		cd->pm.phase = CD321X_PM_INITIALIZING;
	cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL);
	flush_work(&cd->session_work);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 2);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_WAKE);

	ctx->sleep_powers_off = false;
	scoped_guard(mutex, &cd->tps.lock)
		cd->pm.phase = CD321X_PM_RUNNING;
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 2);
}

/* Another thread that holds the port, as a worker does that waits for a USB device. */
struct cd321x_tbt_holder {
	struct cd321x *cd;
	struct work_struct work;
	struct completion held;
	struct completion release;
	bool timed_out;
};

static void cd321x_tbt_holder_work(struct work_struct *work)
{
	struct cd321x_tbt_holder *h = container_of(work, struct cd321x_tbt_holder, work);

	guard(mutex)(&h->cd->tps.lock);
	complete(&h->held);
	/* Lets go on its own: a notifier that waits for the port fails its test, not hangs. */
	h->timed_out = !wait_for_completion_timeout(&h->release, 5 * HZ);
}

/* Use no KUNIT_ASSERT until cd321x_tbt_holder_release(): the holder must not outlive the test. */
static struct cd321x_tbt_holder *cd321x_tbt_holder_get(struct kunit *test, struct cd321x *cd)
{
	struct cd321x_tbt_holder *h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, h);
	h->cd = cd;
	init_completion(&h->held);
	init_completion(&h->release);
	INIT_WORK(&h->work, cd321x_tbt_holder_work);
	queue_work(system_dfl_wq, &h->work);
	wait_for_completion(&h->held);
	return h;
}

/* Returns whether the port was held all the time, so that nothing waited for it. */
static bool cd321x_tbt_holder_release(struct cd321x_tbt_holder *h)
{
	complete(&h->release);
	flush_work(&h->work);
	return !h->timed_out;
}

/*
 * A worker that holds the port can be waiting for a USB driver that unregisters
 * its own PM notifier, which waits for the chain: the notifier must not wait for
 * the port, neither before nor after a sleep.
 */
static void cd321x_tbt_sleep_busy_port_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_live_port(test);
	struct cd321x_tbt_holder *h = cd321x_tbt_holder_get(test, cd);

	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL),
			NOTIFY_OK);
	KUNIT_EXPECT_TRUE(test, cd321x_tbt_holder_release(h));
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);
}

/* A busy port that has to be stopped for the sleep refuses it and stays as it is. */
static void cd321x_tbt_sleep_busy_ordered_port_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_port(test, true);
	struct cd321x_tbt_holder *h;

	ctx->sleep_powers_off = true;
	h = cd321x_tbt_holder_get(test, cd);
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_TRUE(test, cd321x_tbt_holder_release(h));
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);
	scoped_guard(mutex, &cd->tps.lock)
		KUNIT_EXPECT_EQ(test, cd->pm.phase, CD321X_PM_RUNNING);
}

/* The end of the sleep does not wait for the port either; the router is woken once it is free. */
static void cd321x_tbt_wake_busy_ordered_port_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_port(test, true);
	struct cd321x_tbt_holder *h;

	ctx->sleep_powers_off = true;
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_OK);
	scoped_guard(mutex, &cd->tps.lock)
		cd->pm.phase = CD321X_PM_INITIALIZING;

	h = cd321x_tbt_holder_get(test, cd);
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 1);
	KUNIT_EXPECT_TRUE(test, cd321x_tbt_holder_release(h));

	flush_work(&cd->session_work);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 2);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_WAKE);
}

/* No PM_POST_SUSPEND follows a refused PREPARE: the port comes back without one. */
static void cd321x_tbt_sleep_router_refuses_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_port(test, true);

	/* There is no controller to reread. */
	disable_delayed_work_sync(&cd->resume_work);
	ctx->sleep_powers_off = true;
	ctx->sleep_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_FALSE(test, cd->session_pm_armed);
	flush_work(&cd->session_work);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 2);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_WAKE);
	scoped_guard(mutex, &cd->tps.lock)
		KUNIT_EXPECT_EQ(test, cd->pm.phase, CD321X_PM_REVALIDATE);
}

/* A restore still queued when the next sleep stops the router waits for that sleep's end. */
static void cd321x_tbt_sleep_before_restore_test(struct kunit *test)
{
	struct cd321x_tbt_test *ctx = test->priv;
	struct cd321x *cd = cd321x_tbt_test_port(test, true);

	ctx->sleep_powers_off = true;
	disable_work_sync(&cd->session_work);
	cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL);
	cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_EQ(test, cd321x_session_pm(&cd->session_pm, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 2);

	enable_and_queue_work(system_freezable_wq, &cd->session_work);
	flush_work(&cd->session_work);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 2);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_SLEEP);

	scoped_guard(mutex, &cd->tps.lock)
		cd->pm.phase = CD321X_PM_INITIALIZING;
	cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL);
	flush_work(&cd->session_work);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 3);
	KUNIT_EXPECT_EQ(test, ctx->last_state, TYPEC_THUNDERBOLT_SWITCH_WAKE);
}

/*
 * A dark wake that ends before the port is prepared again runs no .complete:
 * PM_POST_SUSPEND still has a cut debug link rearmed. Without the board's key,
 * as here, that ends the rearming.
 */
static void cd321x_tbt_wake_rearms_debug_link_test(struct kunit *test)
{
	struct cd321x *cd = cd321x_tbt_test_live_port(test);

	scoped_guard(mutex, &cd->tps.lock)
		cd->rearm_pending = true;
	cd321x_session_pm(&cd->session_pm, PM_POST_SUSPEND, NULL);
	flush_delayed_work(&cd->rearm_work);
	scoped_guard(mutex, &cd->tps.lock)
		KUNIT_EXPECT_FALSE(test, cd->rearm_pending);
}

/* A plain TPS6598x has no struct cd321x around it: its shutdown has no USB4 session to stop. */
static void cd321x_tbt_shutdown_plain_port_test(struct kunit *test)
{
	static const struct tipd_data plain = {
		.tps_struct_size = sizeof(struct tps6598x),
	};
	struct cd321x_tbt_test *ctx = test->priv;
	struct tps6598x *tps = kunit_kzalloc(test, sizeof(*tps), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tps);
	tps->data = &plain;
	mutex_init(&tps->lock);
	tipd_shutdown_usb4(tps);
	KUNIT_EXPECT_EQ(test, ctx->set_calls, 0);
}

struct tipd_replug_test_ctx {
	struct tps6598x tps;
	struct completion started;
	struct completion release;
	struct delayed_work releaser;
	bool finished;
	bool saw_finished_at_cmd_idle;
	unsigned int runs;
	u8 observed_seconds;
};

static void tipd_replug_test_noop_poll(struct work_struct *work)
{
}

static void tipd_replug_test_worker(struct work_struct *work)
{
	struct tps6598x *tps = container_of(work, struct tps6598x, replug_work);
	struct tipd_replug_test_ctx *r = container_of(tps, struct tipd_replug_test_ctx, tps);

	complete(&r->started);
	wait_for_completion_timeout(&r->release, msecs_to_jiffies(2000));
	r->observed_seconds = READ_ONCE(tps->replug_seconds);
	WRITE_ONCE(r->runs, READ_ONCE(r->runs) + 1);
	WRITE_ONCE(r->finished, true);
}

static void tipd_replug_test_release_work(struct work_struct *work)
{
	struct tipd_replug_test_ctx *r =
		container_of(work, struct tipd_replug_test_ctx, releaser.work);

	complete(&r->release);
}

static int tipd_replug_test_reg_read(void *context, const void *reg, size_t reg_size,
				     void *val, size_t val_size)
{
	struct tipd_replug_test_ctx *r = context;

	memset(val, 0, val_size);
	if (reg_size == 1 && *(const u8 *)reg == 0x08)
		r->saw_finished_at_cmd_idle = READ_ONCE(r->finished);
	return 0;
}

static int tipd_replug_test_reg_write(void *context, const void *data, size_t count)
{
	return 0;
}

static const struct regmap_bus tipd_replug_test_bus = {
	.read = tipd_replug_test_reg_read,
	.write = tipd_replug_test_reg_write,
};

static const struct regmap_config tipd_replug_test_regmap_cfg = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x7f,
};

static void tipd_replug_test_cleanup(void *data)
{
	struct tipd_replug_test_ctx *r = data;

	complete_all(&r->release);
	cancel_delayed_work_sync(&r->releaser);
	tipd_port_list_del(&r->tps);
}

/*
 * tipd_shutdown() must unlink the port from tipd_ports, wait for an in-flight
 * replug_work before tipd_cmd_wait_idle(), and leave replug_work disabled.
 */
static void tipd_shutdown_quiesces_replug_work_test(struct kunit *test)
{
	static const struct tipd_data plain = {
		.tps_struct_size = sizeof(struct tps6598x),
	};
	struct tipd_replug_test_ctx *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	struct device *dev;

	KUNIT_ASSERT_NOT_NULL(test, r);
	dev = kunit_device_register(test, "tipd-shutdown-replug-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	r->tps.dev = dev;
	r->tps.data = &plain;
	mutex_init(&r->tps.lock);
	INIT_DELAYED_WORK(&r->tps.wq_poll, tipd_replug_test_noop_poll);
	init_completion(&r->started);
	init_completion(&r->release);
	INIT_DELAYED_WORK(&r->releaser, tipd_replug_test_release_work);

	r->tps.regmap = devm_regmap_init(dev, &tipd_replug_test_bus, r,
					 &tipd_replug_test_regmap_cfg);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, r->tps.regmap);

	tipd_port_list_add(&r->tps);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, tipd_replug_test_cleanup, r), 0);
	INIT_WORK(&r->tps.replug_work, tipd_replug_test_worker);

	KUNIT_ASSERT_EQ(test, tipd_replug_enqueue(&r->tps, 3), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&r->started, msecs_to_jiffies(2000)), 0);

	/* Release the running replug worker shortly after tipd_shutdown() enters. */
	schedule_delayed_work(&r->releaser, msecs_to_jiffies(30));
	tipd_shutdown(&r->tps);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(r->finished));
	KUNIT_EXPECT_TRUE(test, r->saw_finished_at_cmd_idle);
	KUNIT_EXPECT_TRUE(test, list_empty(&r->tps.port_node));
	KUNIT_EXPECT_EQ(test, tipd_replug_enqueue(&r->tps, 2), -ENODEV);
	KUNIT_EXPECT_EQ(test, tipd_replug_request(&r->tps, 2), -ENODEV);
	KUNIT_EXPECT_FALSE(test, queue_work(system_freezable_wq, &r->tps.replug_work));
}

/*
 * While replug_work is executing (work_pending() false, work_busy() non-zero),
 * a second enqueue must return -EBUSY without clobbering replug_seconds.
 */
static void tipd_replug_busy_rejects_concurrent_queue_test(struct kunit *test)
{
	struct tipd_replug_test_ctx *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, r);
	mutex_init(&r->tps.lock);
	init_completion(&r->started);
	init_completion(&r->release);
	INIT_DELAYED_WORK(&r->releaser, tipd_replug_test_release_work);

	tipd_port_list_add(&r->tps);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, tipd_replug_test_cleanup, r), 0);
	INIT_WORK(&r->tps.replug_work, tipd_replug_test_worker);

	KUNIT_ASSERT_EQ(test, tipd_replug_enqueue(&r->tps, 5), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&r->started, msecs_to_jiffies(2000)), 0);

	/* Worker is now running: work_pending() is false, work_busy() is non-zero. */
	KUNIT_EXPECT_FALSE(test, work_pending(&r->tps.replug_work));
	KUNIT_EXPECT_NE(test, work_busy(&r->tps.replug_work), 0U);
	KUNIT_EXPECT_EQ(test, tipd_replug_enqueue(&r->tps, 9), -EBUSY);
	KUNIT_EXPECT_EQ(test, READ_ONCE(r->tps.replug_seconds), 5);

	complete(&r->release);
	tipd_port_list_del(&r->tps);

	KUNIT_EXPECT_EQ(test, READ_ONCE(r->observed_seconds), 5);
	KUNIT_EXPECT_EQ(test, READ_ONCE(r->runs), 1U);
}

static struct kunit_case cd321x_tbt_cases[] = {
	KUNIT_CASE(cd321x_tbt_no_router_test),
	KUNIT_CASE(cd321x_tbt_router_bound_test),
	KUNIT_CASE(cd321x_tbt_router_pending_test),
	KUNIT_CASE(cd321x_tbt_router_binds_late_test),
	KUNIT_CASE(cd321x_tbt_router_bound_before_watch_test),
	KUNIT_CASE(cd321x_tbt_other_router_binds_test),
	KUNIT_CASE(cd321x_tbt_router_binds_after_removal_test),
	KUNIT_CASE(cd321x_tbt_router_rebinds_test),
	KUNIT_CASE(cd321x_tbt_reboot_closes_session_test),
	KUNIT_CASE(cd321x_tbt_reboot_other_action_test),
	KUNIT_CASE(cd321x_tbt_sleep_router_stops_itself_test),
	KUNIT_CASE(cd321x_tbt_sleep_router_ordered_test),
	KUNIT_CASE(cd321x_tbt_sleep_router_kept_up_test),
	KUNIT_CASE(cd321x_tbt_sleep_follows_selected_state_test),
	KUNIT_CASE(cd321x_tbt_sleep_busy_port_test),
	KUNIT_CASE_SLOW(cd321x_tbt_sleep_busy_ordered_port_test),
	KUNIT_CASE(cd321x_tbt_wake_busy_ordered_port_test),
	KUNIT_CASE(cd321x_tbt_sleep_router_refuses_test),
	KUNIT_CASE(cd321x_tbt_sleep_before_restore_test),
	KUNIT_CASE(cd321x_tbt_wake_rearms_debug_link_test),
	KUNIT_CASE(cd321x_tbt_shutdown_plain_port_test),
	KUNIT_CASE(tipd_shutdown_quiesces_replug_work_test),
	KUNIT_CASE(tipd_replug_busy_rejects_concurrent_queue_test),
	{}
};

static struct kunit_suite cd321x_tbt_suite = {
	.name = "cd321x-tbt",
	.init = cd321x_tbt_test_init,
	.test_cases = cd321x_tbt_cases,
};

kunit_test_suite(cd321x_tbt_suite);
MODULE_DESCRIPTION("KUnit tests for the CD321x USB4/Thunderbolt router lookup");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
