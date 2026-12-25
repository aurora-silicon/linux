// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 BL3IP */
/*
 * Included by dcp-dp-link.c: the dp_link report of a sink whose DPCD is an
 * array, and the checks on the firmware's reply.
 */
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <drm/drm_kunit_helpers.h>

#define DP_LINK_TEST_DPCD	0x300
#define DP_LINK_TEST_TEXT	1024

struct dp_link_test {
	u8 dpcd[DP_LINK_TEST_DPCD];
	/* A read at this address fails */
	u32 fail_addr;
	struct seq_file m;
};

static int dp_link_test_read(struct apple_dcp *dcp, u32 addr, void *buf, size_t len)
{
	struct dp_link_test *t = kunit_get_current_test()->priv;

	if (addr == t->fail_addr)
		return -EREMOTEIO;
	KUNIT_ASSERT_LE(kunit_get_current_test(), addr + len, sizeof(t->dpcd));
	memcpy(buf, t->dpcd + addr, len);
	return 0;
}

static int dp_link_test_init(struct kunit *test)
{
	struct dp_link_test *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	t->fail_addr = U32_MAX;
	t->m.size = DP_LINK_TEST_TEXT;
	t->m.buf = kunit_kzalloc(test, t->m.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->m.buf);
	test->priv = t;
	kunit_activate_static_stub(test, dcp_dpcd_read, dp_link_test_read);
	return 0;
}

/* Four HBR3 lanes with counts of 0, 1, 32767 and none, and AUX-less ALPM on. */
static void dp_link_four_lanes(struct kunit *test)
{
	struct dp_link_test *t = test->priv;
	static const u8 errors[] = { 0x00, 0x80, 0x01, 0x80, 0xff, 0xff, 0x34, 0x12 };

	t->dpcd[DP_LINK_BW_SET] = DP_LINK_BW_8_1;
	t->dpcd[DP_LANE_COUNT_SET] = DP_LANE_COUNT_ENHANCED_FRAME_EN | 4;
	t->dpcd[DP_LANE0_1_STATUS] = 0x77;
	t->dpcd[DP_LANE2_3_STATUS] = 0x17;
	t->dpcd[DP_LANE_ALIGN_STATUS_UPDATED] = DP_INTERLANE_ALIGN_DONE;
	memcpy(t->dpcd + DPCD_SYMBOL_ERROR_COUNT_LANE0, errors, sizeof(errors));
	t->dpcd[DP_RECEIVER_ALPM_CAP] = DP_ALPM_CAP | DP_ALPM_AUX_LESS_CAP;
	t->dpcd[DP_RECEIVER_ALPM_CONFIG] = DP_ALPM_ENABLE | DP_ALPM_MODE_AUX_LESS;
	t->dpcd[DP_PSR_SUPPORT] = DP_PSR2_IS_SUPPORTED;
	t->dpcd[DP_PANEL_REPLAY_CAP_SUPPORT] = DP_PANEL_REPLAY_SUPPORT;
	t->dpcd[PANEL_REPLAY_CONFIG] = DP_PANEL_REPLAY_ENABLE;

	KUNIT_ASSERT_EQ(test, dcp_dp_link_report(&t->m, NULL), 0);
	KUNIT_EXPECT_STREQ(test, t->m.buf,
			   "link_bw_set: 0x1e\n"
			   "lanes: 4\n"
			   "lane0: clock_recovery=1 equalized=1 symbol_locked=1 symbol_errors=0\n"
			   "lane1: clock_recovery=1 equalized=1 symbol_locked=1 symbol_errors=1\n"
			   "lane2: clock_recovery=1 equalized=1 symbol_locked=1 symbol_errors=32767\n"
			   "lane3: clock_recovery=1 equalized=0 symbol_locked=0 symbol_errors=not counted\n"
			   "interlane_aligned: 1\n"
			   "alpm: supported=1 auxless=1 enabled=1\n"
			   "psr: version=2 enabled=0\n"
			   "panel_replay: supported=1 enabled=1\n");
}

/* Only the lanes in use are listed, and never more than four. */
static void dp_link_lane_count(struct kunit *test)
{
	struct dp_link_test *t = test->priv;

	t->dpcd[DP_LANE_COUNT_SET] = 2;
	KUNIT_ASSERT_EQ(test, dcp_dp_link_report(&t->m, NULL), 0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(t->m.buf, "lane1:"));
	KUNIT_EXPECT_NULL(test, strstr(t->m.buf, "lane2:"));

	t->m.count = 0;
	t->dpcd[DP_LANE_COUNT_SET] = DP_LANE_COUNT_MASK;
	KUNIT_ASSERT_EQ(test, dcp_dp_link_report(&t->m, NULL), 0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(t->m.buf, "lanes: 4\n"));
	KUNIT_EXPECT_NULL(test, strstr(t->m.buf, "lane4:"));
}

/* A sink that stops answering half way gives an error, not half a report. */
static void dp_link_read_fails(struct kunit *test)
{
	struct dp_link_test *t = test->priv;

	t->fail_addr = DPCD_SYMBOL_ERROR_COUNT_LANE0;
	KUNIT_EXPECT_EQ(test, dcp_dp_link_report(&t->m, NULL), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, t->m.count, 0UL);
}

static void dp_link_needs_service(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	u8 value;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	mutex_init(&dcp->s2r_prewarm_lock);
	kunit_deactivate_static_stub(test, dcp_dpcd_read);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_read(dcp, DP_LINK_BW_SET, &value, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_read(dcp, DP_LINK_BW_SET, &value, 0), -EINVAL);
}

/* The firmware's reply as its ReadDPCD command writes it: status at 0x30, data at 0x40. */
static void dp_link_reply(struct kunit *test)
{
	u8 body[DCP_HDCP_REG_ARGS_LEN + 2], data[2] = {};

	KUNIT_ASSERT_EQ(test, dcp_hdcp_reg_read_encode(body, sizeof(body),
						       DPCD_SYMBOL_ERROR_COUNT_LANE0, 2, 500),
			(int)sizeof(body));
	body[DCP_HDCP_REG_ARGS_LEN] = 0x05;
	body[DCP_HDCP_REG_ARGS_LEN + 1] = 0x80;
	KUNIT_EXPECT_EQ(test, dcp_dpcd_reply(body, sizeof(body), DPCD_SYMBOL_ERROR_COUNT_LANE0,
					     data, 2), 0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(data), 0x8005);

	put_unaligned_le32(0xe00002c0, body + DCP_DPCD_STATUS_OFFSET);
	memset(data, 0, sizeof(data));
	KUNIT_EXPECT_EQ(test, dcp_dpcd_reply(body, sizeof(body), DPCD_SYMBOL_ERROR_COUNT_LANE0,
					     data, 2), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(data), 0);
	put_unaligned_le32(0, body + DCP_DPCD_STATUS_OFFSET);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_reply(body, sizeof(body) - 1,
					     DPCD_SYMBOL_ERROR_COUNT_LANE0, data, 2), -EPROTO);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_reply(body, sizeof(body), DP_LINK_BW_SET, data, 2), -EPROTO);
}

static void dp_link_read_arg_and_overflow_guards(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	u8 body[DCP_HDCP_REG_ARGS_LEN + 2] = {};
	u8 value = 0;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	kunit_deactivate_static_stub(test, dcp_dpcd_read);

	KUNIT_EXPECT_EQ(test, dcp_dpcd_read(NULL, DP_LINK_BW_SET, &value, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_read(dcp, DP_LINK_BW_SET, NULL, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_read(dcp, DP_LINK_BW_SET, &value, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_read(dcp, DP_LINK_BW_SET, &value,
					    DCP_HDCP_REG_MAX + 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_read(dcp, DP_LINK_BW_SET, &value, SIZE_MAX), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_read(dcp, DP_LINK_BW_SET, &value,
					    SIZE_MAX - DCP_HDCP_REG_ARGS_LEN + 1), -EINVAL);

	KUNIT_EXPECT_EQ(test, dcp_dpcd_reply(NULL, sizeof(body), DP_LINK_BW_SET,
					     &value, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_dpcd_reply(body, sizeof(body), DP_LINK_BW_SET,
					     NULL, 1), -EINVAL);
}

static int dp_link_test_ep_start_fail(struct apple_dcp_afkep *ep)
{
	return -ETIMEDOUT;
}

static int dp_link_test_ep_start_ok(struct apple_dcp_afkep *ep)
{
	return 0;
}

static void dp_link_panel_start_failure_cleans_up(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_dcp_afkep *ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	dcp->v27_sleep_transport = true;
	ep->dcp = dcp;
	ep->endpoint = AV_ENDPOINT;
	ep->ops = dcp_panel_dp_device_ops;
	afk_ep_init_state(ep);
	WRITE_ONCE(dcp->sleep_v27_ep[AV_ENDPOINT - 0x20], ep);

	/* Failed afk_start() must clear sleep_v27_ep and quiesce the endpoint. */
	kunit_activate_static_stub(test, dcp_panel_dp_ep_start, dp_link_test_ep_start_fail);
	KUNIT_EXPECT_EQ(test, dcp_panel_dp_ep_activate(dcp, ep), -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, READ_ONCE(dcp->sleep_v27_ep[AV_ENDPOINT - 0x20]));
	KUNIT_EXPECT_TRUE(test, ep->stopping);

	/* Successful afk_start() keeps the endpoint installed and active. */
	ep->stopping = false;
	WRITE_ONCE(dcp->sleep_v27_ep[AV_ENDPOINT - 0x20], ep);
	kunit_activate_static_stub(test, dcp_panel_dp_ep_start, dp_link_test_ep_start_ok);
	KUNIT_EXPECT_EQ(test, dcp_panel_dp_ep_activate(dcp, ep), 0);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(dcp->sleep_v27_ep[AV_ENDPOINT - 0x20]), ep);
	KUNIT_EXPECT_FALSE(test, ep->stopping);
}

static void dp_link_test_pdev_put(void *data)
{
	platform_device_put(data);
}

static void dp_link_show_guards_unplug_and_quiesce(struct kunit *test)
{
	struct dp_link_test *t = test->priv;
	struct device *dev = drm_kunit_helper_alloc_device(test);
	struct drm_device *drm;
	struct platform_device *pdev;
	struct apple_connector *connector;
	struct apple_dcp *dcp;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	drm = __drm_kunit_helper_alloc_drm_device(test, dev, sizeof(*drm), 0, DRIVER_MODESET);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drm);

	pdev = platform_device_alloc("apple-dcp-dp-link-test", PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dp_link_test_pdev_put, pdev), 0);

	connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, connector);
	KUNIT_ASSERT_NOT_NULL(test, dcp);

	connector->base.dev = drm;
	t->m.private = connector;
	t->dpcd[DP_LINK_BW_SET] = DP_LINK_BW_8_1;
	t->dpcd[DP_LANE_COUNT_SET] = 2;

	/* Unrouted connector returns -ENODEV. */
	KUNIT_EXPECT_EQ(test, dp_link_show(&t->m, NULL), -ENODEV);

	/* Routed connector with missing drvdata returns -ENODEV. */
	WRITE_ONCE(connector->dcp, pdev);
	KUNIT_EXPECT_EQ(test, dp_link_show(&t->m, NULL), -ENODEV);

	/* Quiescing DCP returns -ENODEV. */
	platform_set_drvdata(pdev, dcp);
	WRITE_ONCE(dcp->quiescing, true);
	KUNIT_EXPECT_EQ(test, dp_link_show(&t->m, NULL), -ENODEV);

	/* Active DCP on plugged DRM device succeeds. */
	WRITE_ONCE(dcp->quiescing, false);
	t->m.count = 0;
	KUNIT_EXPECT_EQ(test, dp_link_show(&t->m, NULL), 0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(t->m.buf, "lanes: 2\n"));

	/* Unplugged DRM device is rejected by drm_dev_enter(). */
	drm_dev_unplug(drm);
	t->m.count = 0;
	KUNIT_EXPECT_EQ(test, dp_link_show(&t->m, NULL), -ENODEV);
}

static struct kunit_case dp_link_cases[] = {
	KUNIT_CASE(dp_link_four_lanes),
	KUNIT_CASE(dp_link_lane_count),
	KUNIT_CASE(dp_link_read_fails),
	KUNIT_CASE(dp_link_needs_service),
	KUNIT_CASE(dp_link_reply),
	KUNIT_CASE(dp_link_read_arg_and_overflow_guards),
	KUNIT_CASE(dp_link_panel_start_failure_cleans_up),
	KUNIT_CASE(dp_link_show_guards_unplug_and_quiesce),
	{}
};

static struct kunit_suite dp_link_suite = {
	.name = "apple-dcp-dp-link",
	.init = dp_link_test_init,
	.test_cases = dp_link_cases,
};

kunit_test_suite(dp_link_suite);
