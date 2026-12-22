// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Ryan Murray */

#include <kunit/test.h>
#include <linux/module.h>
#include <drm/display/drm_dp.h>

#include "dcp-hdcp-wire.h"
#include "dcp-mst-probe.h"

struct mock_dpcd {
	u8 rev;
	u8 mstm_cap;
	int rev_err;
	int cap_err;
	unsigned int reads;
	u32 last_addr[4];
};

static int mock_dpcd_readb(void *ctx, u32 addr, u8 *val)
{
	struct mock_dpcd *m = ctx;

	if (m->reads < ARRAY_SIZE(m->last_addr))
		m->last_addr[m->reads] = addr;
	m->reads++;

	if (addr == DP_DPCD_REV) {
		if (m->rev_err)
			return m->rev_err;
		*val = m->rev;
		return 0;
	}
	if (addr == DP_MSTM_CAP) {
		if (m->cap_err)
			return m->cap_err;
		*val = m->mstm_cap;
		return 0;
	}
	return -EINVAL;
}

static void mst_probe_sst_dp14(struct kunit *test)
{
	struct mock_dpcd m = { .rev = DP_DPCD_REV_14, .mstm_cap = 0x00 };
	struct apple_mst_probe_result res;

	KUNIT_ASSERT_EQ(test, apple_mst_probe_dpcd(mock_dpcd_readb, &m, &res), 0);
	KUNIT_EXPECT_EQ(test, m.reads, 2U);
	KUNIT_EXPECT_EQ(test, m.last_addr[0], (u32)DP_DPCD_REV);
	KUNIT_EXPECT_EQ(test, m.last_addr[1], (u32)DP_MSTM_CAP);
	KUNIT_EXPECT_EQ(test, res.dpcd_rev, (u8)DP_DPCD_REV_14);
	KUNIT_EXPECT_TRUE(test, res.has_mstm_cap);
	KUNIT_EXPECT_EQ(test, res.mstm_cap, (u8)0x00);
	KUNIT_EXPECT_FALSE(test, res.mst_capable);
}

static void mst_probe_branch_dp12(struct kunit *test)
{
	struct mock_dpcd m = { .rev = DP_DPCD_REV_12, .mstm_cap = DP_MST_CAP };
	struct apple_mst_probe_result res;

	KUNIT_ASSERT_EQ(test, apple_mst_probe_dpcd(mock_dpcd_readb, &m, &res), 0);
	KUNIT_EXPECT_EQ(test, m.reads, 2U);
	KUNIT_EXPECT_EQ(test, res.dpcd_rev, (u8)DP_DPCD_REV_12);
	KUNIT_EXPECT_TRUE(test, res.has_mstm_cap);
	KUNIT_EXPECT_EQ(test, res.mstm_cap, (u8)0x01);
	KUNIT_EXPECT_TRUE(test, res.mst_capable);
}

static void mst_probe_single_stream_sideband_only(struct kunit *test)
{
	struct mock_dpcd m = { .rev = DP_DPCD_REV_14, .mstm_cap = 0x02 };
	struct apple_mst_probe_result res;

	KUNIT_ASSERT_EQ(test, apple_mst_probe_dpcd(mock_dpcd_readb, &m, &res), 0);
	KUNIT_EXPECT_TRUE(test, res.has_mstm_cap);
	KUNIT_EXPECT_EQ(test, res.mstm_cap, (u8)0x02);
	KUNIT_EXPECT_FALSE(test, res.mst_capable);
}

static void mst_probe_pre12_skips_mstm_cap(struct kunit *test)
{
	struct mock_dpcd m = { .rev = DP_DPCD_REV_11, .mstm_cap = 0x01 };
	struct apple_mst_probe_result res;

	KUNIT_ASSERT_EQ(test, apple_mst_probe_dpcd(mock_dpcd_readb, &m, &res), 0);
	KUNIT_EXPECT_EQ(test, m.reads, 1U);
	KUNIT_EXPECT_EQ(test, m.last_addr[0], (u32)DP_DPCD_REV);
	KUNIT_EXPECT_EQ(test, res.dpcd_rev, (u8)DP_DPCD_REV_11);
	KUNIT_EXPECT_FALSE(test, res.has_mstm_cap);
	KUNIT_EXPECT_FALSE(test, res.mst_capable);
}

static void mst_probe_zero_revision(struct kunit *test)
{
	struct mock_dpcd m = { .rev = 0, .mstm_cap = DP_MST_CAP };
	struct apple_mst_probe_result res;

	KUNIT_EXPECT_EQ(test, apple_mst_probe_dpcd(mock_dpcd_readb, &m, &res), -EPROTO);
	KUNIT_EXPECT_EQ(test, res.rev_ret, -EPROTO);
	KUNIT_EXPECT_EQ(test, m.reads, 1U);
	KUNIT_EXPECT_EQ(test, m.last_addr[0], (u32)DP_DPCD_REV);
	KUNIT_EXPECT_FALSE(test, res.has_mstm_cap);
}

static void mst_probe_rev_error(struct kunit *test)
{
	struct mock_dpcd m = { .rev_err = -ETIMEDOUT };
	struct apple_mst_probe_result res;

	KUNIT_EXPECT_EQ(test, apple_mst_probe_dpcd(mock_dpcd_readb, &m, &res),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, m.reads, 1U);
	KUNIT_EXPECT_EQ(test, res.rev_ret, -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, res.has_mstm_cap);
	KUNIT_EXPECT_FALSE(test, res.mst_capable);
}

static void mst_probe_mstm_cap_error(struct kunit *test)
{
	struct mock_dpcd m = { .rev = DP_DPCD_REV_14, .cap_err = -EIO };
	struct apple_mst_probe_result res;

	KUNIT_EXPECT_EQ(test, apple_mst_probe_dpcd(mock_dpcd_readb, &m, &res),
			-EIO);
	KUNIT_EXPECT_EQ(test, m.reads, 2U);
	KUNIT_EXPECT_EQ(test, res.dpcd_rev, (u8)DP_DPCD_REV_14);
	KUNIT_EXPECT_EQ(test, res.rev_ret, 0);
	KUNIT_EXPECT_EQ(test, res.cap_ret, -EIO);
	KUNIT_EXPECT_FALSE(test, res.has_mstm_cap);
	KUNIT_EXPECT_FALSE(test, res.mst_capable);
}

static void mst_probe_dcp_wire_encode_check(struct kunit *test)
{
	u8 body[DCP_HDCP_REG_ARGS_LEN + 1];

	KUNIT_ASSERT_EQ(test, dcp_hdcp_reg_read_encode(body, sizeof(body),
						       DP_DPCD_REV, 1,
						       DCP_HDCP_REG_TIMEOUT_MS),
			(int)sizeof(body));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body), (u32)DP_DPCD_REV);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 16), 1U);
	body[DCP_HDCP_REG_ARGS_LEN] = DP_DPCD_REV_14;
	KUNIT_EXPECT_EQ(test, dcp_hdcp_reg_read_check(body, sizeof(body),
						      DP_DPCD_REV, 1), 0);

	KUNIT_ASSERT_EQ(test, dcp_hdcp_reg_read_encode(body, sizeof(body),
						       DP_MSTM_CAP, 1,
						       DCP_HDCP_REG_TIMEOUT_MS),
			(int)sizeof(body));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body), (u32)DP_MSTM_CAP);
	KUNIT_EXPECT_EQ(test, dcp_hdcp_reg_read_check(body, sizeof(body) - 1,
						      DP_MSTM_CAP, 1), -EPROTO);
}

static void mst_probe_null_args(struct kunit *test)
{
	struct apple_mst_probe_result res;

	KUNIT_EXPECT_EQ(test, apple_mst_probe_dpcd(NULL, NULL, &res), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_mst_probe_dpcd(mock_dpcd_readb, NULL, NULL),
			-EINVAL);
}

static struct kunit_case mst_probe_cases[] = {
	KUNIT_CASE(mst_probe_sst_dp14),
	KUNIT_CASE(mst_probe_branch_dp12),
	KUNIT_CASE(mst_probe_single_stream_sideband_only),
	KUNIT_CASE(mst_probe_pre12_skips_mstm_cap),
	KUNIT_CASE(mst_probe_zero_revision),
	KUNIT_CASE(mst_probe_rev_error),
	KUNIT_CASE(mst_probe_mstm_cap_error),
	KUNIT_CASE(mst_probe_dcp_wire_encode_check),
	KUNIT_CASE(mst_probe_null_args),
	{}
};

static struct kunit_suite mst_probe_suite = {
	.name = "apple-dcp-mst-probe",
	.test_cases = mst_probe_cases,
};

kunit_test_suite(mst_probe_suite);

MODULE_DESCRIPTION("KUnit tests for Apple DCP/DP MST capability probe");
MODULE_LICENSE("Dual MIT/GPL");
