// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 BL3IP */
/*
 * Included by dcp-dp-link.c: the dp_link report of a sink whose DPCD is an
 * array, and the checks on the firmware's reply.
 */
#include <kunit/static_stub.h>
#include <kunit/test.h>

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

static struct kunit_case dp_link_cases[] = {
	KUNIT_CASE(dp_link_four_lanes),
	KUNIT_CASE(dp_link_lane_count),
	KUNIT_CASE(dp_link_read_fails),
	KUNIT_CASE(dp_link_needs_service),
	KUNIT_CASE(dp_link_reply),
	{}
};

static struct kunit_suite dp_link_suite = {
	.name = "apple-dcp-dp-link",
	.init = dp_link_test_init,
	.test_cases = dp_link_cases,
};

kunit_test_suite(dp_link_suite);
