// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Thomas Glanzmann <thomas@glanzmann.de> */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/workqueue.h>

#include "connector.h"
#include "dcp.h"
#include "dcp-fabric.h"
#include "dcp-internal.h"

struct hdmi_retry_test {
	struct apple_dcp *dcp;
	struct apple_connector *con;
	int hpd_level;
	int connect_ret;
	int retry_rets[4];
	unsigned int connect_calls;
	unsigned int retry_calls;
};

static int hdmi_retry_hpd_stub(struct apple_dcp *dcp)
{
	struct kunit *test = kunit_get_current_test();
	struct hdmi_retry_test *t = test->priv;

	return t->hpd_level;
}

static int hdmi_retry_dptx_connect_stub(struct apple_dcp *dcp, u32 port)
{
	struct kunit *test = kunit_get_current_test();
	struct hdmi_retry_test *t = test->priv;

	t->connect_calls++;
	return t->connect_ret;
}

static int hdmi_retry_fabric_stub(struct apple_dcp *dcp)
{
	struct kunit *test = kunit_get_current_test();
	struct hdmi_retry_test *t = test->priv;
	unsigned int idx = t->retry_calls++;

	if (idx >= ARRAY_SIZE(t->retry_rets))
		return -ETIMEDOUT;
	return t->retry_rets[idx];
}

static void hdmi_retry_cleanup(void *data)
{
	struct apple_dcp *dcp = data;

	dcp_hdmi_connect_retry_stop(dcp);
}

static struct hdmi_retry_test *hdmi_retry_init(struct kunit *test)
{
	struct hdmi_retry_test *t;
	struct apple_dcp *dcp;
	struct device *dev;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	t->con = kunit_kzalloc(test, sizeof(*t->con), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->con);
	dev = kunit_device_register(test, "dcp-hdmi-retry");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	dcp->dev = dev;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->hdmi_hpd = (struct gpio_desc *)1;
	dcp->connector = t->con;
	spin_lock_init(&dcp->mode_state.lock);
	atomic_set(&dcp->hdmi_connect_retry_gen, 0);
	INIT_DELAYED_WORK(&dcp->hdmi_connect_retry_wq,
			  dcp_hdmi_connect_retry_work);
	dcp->hdmi_connect_retry_ready = true;

	t->dcp = dcp;
	t->hpd_level = 1;
	t->connect_ret = -ETIMEDOUT;
	test->priv = t;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, hdmi_retry_cleanup, dcp), 0);
	kunit_activate_static_stub(test, dcp_fixed_hdmi_hpd_level,
				   hdmi_retry_hpd_stub);
	kunit_activate_static_stub(test, dcp_dptx_connect,
				   hdmi_retry_dptx_connect_stub);
	kunit_activate_static_stub(test, dcp_fabric_hdmi_retry,
				   hdmi_retry_fabric_stub);

	return t;
}

static void hdmi_retry_run_pending(struct kunit *test, struct apple_dcp *dcp)
{
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
	cancel_delayed_work_sync(&dcp->hdmi_connect_retry_wq);
	dcp_hdmi_connect_retry_work(&dcp->hdmi_connect_retry_wq.work);
}

/*
 * Initial fixed-HDMI connect times out (e.g. J314s link fault 23 at probe):
 * schedules a retry that calls dcp_fabric_hdmi_retry() and succeeds.
 */
static void hdmi_retry_schedules_and_succeeds_test(struct kunit *test)
{
	struct hdmi_retry_test *t = hdmi_retry_init(test);
	struct apple_dcp *dcp = t->dcp;

	t->retry_rets[0] = 0;

	dcp_fixed_hdmi_reconnect(dcp, true);

	KUNIT_EXPECT_EQ(test, t->connect_calls, 1U);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_connect_retries, 1U);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));

	hdmi_retry_run_pending(test, dcp);

	KUNIT_EXPECT_EQ(test, t->retry_calls, 1U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
}

/* Repeated -ETIMEDOUT retries are bounded to 3 attempts. */
static void hdmi_retry_bounded_attempts_test(struct kunit *test)
{
	struct hdmi_retry_test *t = hdmi_retry_init(test);
	struct apple_dcp *dcp = t->dcp;

	t->retry_rets[0] = -ETIMEDOUT;
	t->retry_rets[1] = -ETIMEDOUT;
	t->retry_rets[2] = -ETIMEDOUT;

	dcp_fixed_hdmi_reconnect(dcp, true);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));

	hdmi_retry_run_pending(test, dcp);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 1U);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_connect_retries, 2U);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));

	hdmi_retry_run_pending(test, dcp);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 2U);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_connect_retries, 3U);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));

	hdmi_retry_run_pending(test, dcp);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 3U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
}

/* HPD edge cancellation and unbind/remove stop drop pending retries safely. */
static void hdmi_retry_cancel_and_stop_test(struct kunit *test)
{
	struct hdmi_retry_test *t = hdmi_retry_init(test);
	struct apple_dcp *dcp = t->dcp;

	dcp_fixed_hdmi_reconnect(dcp, true);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));

	/* HPD edge cancels the work and advances the epoch so an in-flight worker is a no-op. */
	dcp_hdmi_connect_retry_cancel(dcp);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
	dcp_hdmi_connect_retry_work(&dcp->hdmi_connect_retry_wq.work);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 0U);

	/* Re-schedule, then stop on unbind/remove: disables work permanently until re-bind. */
	dcp_fixed_hdmi_reconnect(dcp, true);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
	dcp_hdmi_connect_retry_stop(dcp);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_connect_retry_disabled);

	/* A late timeout after stop cannot re-arm the disabled work. */
	dcp_fixed_hdmi_reconnect(dcp, true);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
}

/*
 * Non-timeout errors, external_native pipes, already-connected sinks, and
 * -ENODEV (sink gone) do not schedule or continue retries.
 */
static void hdmi_retry_guards_test(struct kunit *test)
{
	struct hdmi_retry_test *t = hdmi_retry_init(test);
	struct apple_dcp *dcp = t->dcp;

	/* Non-timeout failure: do not queue retry. */
	t->connect_ret = -ENOLINK;
	dcp_fixed_hdmi_reconnect(dcp, true);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));

	/* external_native uses dcp_external_retry(): do not queue here. */
	t->connect_ret = -ETIMEDOUT;
	dcp->external_native = true;
	dcp_fixed_hdmi_reconnect(dcp, true);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
	dcp->external_native = false;

	/* Already connected when worker runs: do not call dcp_fabric_hdmi_retry(). */
	dcp_fixed_hdmi_reconnect(dcp, true);
	t->con->connected = true;
	hdmi_retry_run_pending(test, dcp);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 0U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
	t->con->connected = false;

	/* Sink gone (-ENODEV): stop after one attempt. */
	t->retry_rets[0] = -ENODEV;
	dcp_fixed_hdmi_reconnect(dcp, true);
	hdmi_retry_run_pending(test, dcp);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 1U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_connect_retry_wq));
}

/*
 * After a sleep the connector is still connected, as the unplug is held: retry
 * unless the link came up on another way, such as the CRTC's power-on.
 */
static void hdmi_retry_held_unplug_test(struct kunit *test)
{
	struct hdmi_retry_test *t = hdmi_retry_init(test);
	struct apple_dcp *dcp = t->dcp;

	t->retry_rets[0] = 0;
	t->retry_rets[1] = 0;
	t->con->connected = true;
	KUNIT_ASSERT_TRUE(test, dcp_mode_hold_unplug(&dcp->mode_state, &t->con->connected));

	dcp_fixed_hdmi_reconnect(dcp, false);
	hdmi_retry_run_pending(test, dcp);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 1U);

	dcp_fixed_hdmi_reconnect(dcp, false);
	dcp->dptxport[0].connected = true;
	hdmi_retry_run_pending(test, dcp);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 1U);

	/* Still marked connected only because its release was not answered. */
	dcp->dptxport[0].release_timed_out = true;
	dcp_fixed_hdmi_reconnect(dcp, false);
	hdmi_retry_run_pending(test, dcp);
	KUNIT_EXPECT_EQ(test, t->retry_calls, 2U);
}

static struct kunit_case hdmi_retry_cases[] = {
	KUNIT_CASE(hdmi_retry_schedules_and_succeeds_test),
	KUNIT_CASE(hdmi_retry_bounded_attempts_test),
	KUNIT_CASE(hdmi_retry_cancel_and_stop_test),
	KUNIT_CASE(hdmi_retry_guards_test),
	KUNIT_CASE(hdmi_retry_held_unplug_test),
	{}
};

static struct kunit_suite hdmi_retry_suite = {
	.name = "apple-dcp-hdmi-retry",
	.test_cases = hdmi_retry_cases,
};

kunit_test_suite(hdmi_retry_suite);
