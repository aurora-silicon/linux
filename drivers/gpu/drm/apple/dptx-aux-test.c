// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Ryan Murray */
/*
 * KUnit tests for Apple Silicon DPTX AUX controller framing (dptx-aux-core.c).
 */

#include <kunit/test.h>
#include <linux/bits.h>
#include <linux/string.h>

#include <drm/display/drm_dp.h>
#include <drm/display/drm_dp_helper.h>

#include "dptx-aux.h"

struct mock_dptx_aux {
	u32 regs[0x400]; /* 0x000..0xffc, indexed by reg >> 2 */
	u32 poll_sta;
	int poll_ret;
	u32 rx_comm;
	u32 ch_sta;
	u8 rx_data[DP_AUX_MAX_PAYLOAD_BYTES];
	u32 rx_len;
	unsigned int go_count;
	u32 last_cmd_addr;
	u32 last_ctl;
	u32 last_len;
	u32 last_addr_lo;
	u32 last_addr_mid;
};

static u32 mock_readl(void *ctx, u32 reg)
{
	struct mock_dptx_aux *m = ctx;

	if (reg == APPLE_DPTX_AUX_CH_STA)
		return m->ch_sta;
	if (reg == APPLE_DPTX_AUX_RX_COMM)
		return m->rx_comm;
	if (reg == APPLE_DPTX_AUX_BUF_CTL)
		return m->rx_len;
	if (reg >= APPLE_DPTX_AUX_DATA_BASE &&
	    reg < APPLE_DPTX_AUX_DATA_BASE + 4 * DP_AUX_MAX_PAYLOAD_BYTES)
		return m->rx_data[(reg - APPLE_DPTX_AUX_DATA_BASE) / 4];
	return m->regs[reg >> 2];
}

static void mock_writel(void *ctx, u32 reg, u32 val)
{
	struct mock_dptx_aux *m = ctx;

	m->regs[reg >> 2] = val;
	if (reg == APPLE_DPTX_AUX_CMD_ADDR) {
		m->last_cmd_addr = val;
	} else if (reg == APPLE_DPTX_AUX_LEN) {
		m->last_len = val;
	} else if (reg == APPLE_DPTX_AUX_ADDR_7_0) {
		m->last_addr_lo = val;
	} else if (reg == APPLE_DPTX_AUX_ADDR_15_8) {
		m->last_addr_mid = val;
	} else if (reg == APPLE_DPTX_AUX_CTL) {
		m->last_ctl = val;
		if (val & APPLE_DPTX_AUX_CTL_GO)
			m->go_count++;
	} else if (reg >= APPLE_DPTX_AUX_DATA_BASE &&
		   reg < APPLE_DPTX_AUX_DATA_BASE + 4 * DP_AUX_MAX_PAYLOAD_BYTES) {
		m->rx_data[(reg - APPLE_DPTX_AUX_DATA_BASE) / 4] = val & 0xff;
	}
}

static int mock_poll(void *ctx, u32 *sta)
{
	struct mock_dptx_aux *m = ctx;

	*sta = m->poll_sta;
	return m->poll_ret;
}

static const struct apple_dptx_aux_io mock_io = {
	.readl = mock_readl,
	.writel = mock_writel,
	.poll_int = mock_poll,
};

static struct mock_dptx_aux *mock_alloc(struct kunit *test)
{
	struct mock_dptx_aux *m;

	m = kunit_kzalloc(test, sizeof(*m), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, m);
	return m;
}

static void dptx_aux_test_atc_sel(struct kunit *test)
{
	static const u8 expected[4][5] = {
		{ 0x00, 0x01, 0x02, 0x21, 0x22 },
		{ 0x03, 0x04, 0x05, 0x24, 0x25 },
		{ 0x06, 0x07, 0x08, 0x27, 0x28 },
		{ 0x09, 0x0a, 0x0b, 0x2a, 0x2b },
	};
	unsigned int atc, port;

	for (atc = 0; atc < 4; atc++) {
		for (port = 0; port < 5; port++)
			KUNIT_EXPECT_EQ(test, apple_dptx_aux_atc_sel(atc, port),
					(int)expected[atc][port]);
	}
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_atc_sel(4, 0), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_atc_sel(0, 5), -EOPNOTSUPP);
}

static void dptx_aux_test_hw_init(struct kunit *test)
{
	struct mock_dptx_aux *m = mock_alloc(test);

	m->regs[APPLE_DPTX_AUX_SEL >> 2] = 0xdeadbc00U;
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_hw_init_io(&mock_io, m, 0x09), 0);
	KUNIT_EXPECT_EQ(test, m->regs[APPLE_DPTX_AUX_FUNC_EN_2 >> 2] &
			      APPLE_DPTX_AUX_FUNC_EN_N, 0U);
	KUNIT_EXPECT_EQ(test, m->regs[APPLE_DPTX_AUX_HW_RETRY >> 2],
			APPLE_DPTX_AUX_HW_RETRY_VAL);
	KUNIT_EXPECT_EQ(test, m->regs[APPLE_DPTX_AUX_DEFER_CTL >> 2],
			APPLE_DPTX_AUX_DEFER_CTL_VAL);
	KUNIT_EXPECT_EQ(test, m->regs[APPLE_DPTX_AUX_SEL >> 2], 0xdeadbc09U);
}

static void dptx_aux_test_native_read_dpcd(struct kunit *test)
{
	struct mock_dptx_aux *m = mock_alloc(test);
	u8 buf[2] = {};
	struct drm_dp_aux_msg msg = {
		.address = 0x10200,
		.request = DP_AUX_NATIVE_READ,
		.buffer = buf,
		.size = sizeof(buf),
	};

	m->poll_sta = APPLE_DPTX_AUX_INT_REPLY;
	m->rx_comm = DP_AUX_NATIVE_REPLY_ACK;
	m->rx_len = 2;
	m->rx_data[0] = 0x12;
	m->rx_data[1] = 0x14;

	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)2);
	KUNIT_EXPECT_EQ(test, msg.reply, (u8)DP_AUX_NATIVE_REPLY_ACK);
	KUNIT_EXPECT_EQ(test, buf[0], (u8)0x12);
	KUNIT_EXPECT_EQ(test, buf[1], (u8)0x14);
	KUNIT_EXPECT_EQ(test, m->last_addr_lo, 0x00U);
	KUNIT_EXPECT_EQ(test, m->last_addr_mid, 0x02U);
	KUNIT_EXPECT_EQ(test, m->last_cmd_addr,
			(u32)((DP_AUX_NATIVE_READ << 4) | 0x1));
	KUNIT_EXPECT_EQ(test, m->last_len, 1U);
	KUNIT_EXPECT_EQ(test, m->last_ctl & APPLE_DPTX_AUX_CTL_ADDR_ONLY, 0U);
	KUNIT_EXPECT_EQ(test, m->go_count, 1U);
}

static void dptx_aux_test_native_write(struct kunit *test)
{
	struct mock_dptx_aux *m = mock_alloc(test);
	u8 val = DP_MST_EN | DP_UP_REQ_EN | DP_UPSTREAM_IS_SRC;
	struct drm_dp_aux_msg msg = {
		.address = DP_MSTM_CTRL,
		.request = DP_AUX_NATIVE_WRITE,
		.buffer = &val,
		.size = 1,
	};

	m->poll_sta = APPLE_DPTX_AUX_INT_REPLY;
	m->rx_comm = DP_AUX_NATIVE_REPLY_ACK;

	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)1);
	KUNIT_EXPECT_EQ(test, msg.reply, (u8)DP_AUX_NATIVE_REPLY_ACK);
	KUNIT_EXPECT_EQ(test, m->rx_data[0], val);
	KUNIT_EXPECT_EQ(test, m->last_cmd_addr, (u32)(DP_AUX_NATIVE_WRITE << 4));
}

static void dptx_aux_test_i2c_addr_only_and_defer(struct kunit *test)
{
	struct mock_dptx_aux *m = mock_alloc(test);
	struct drm_dp_aux_msg msg = {
		.address = 0x50,
		.request = DP_AUX_I2C_READ,
		.buffer = NULL,
		.size = 0,
	};

	m->poll_sta = APPLE_DPTX_AUX_INT_REPLY;
	m->rx_comm = DP_AUX_I2C_REPLY_DEFER;

	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)0);
	KUNIT_EXPECT_EQ(test, msg.reply, (u8)DP_AUX_I2C_REPLY_DEFER);
	KUNIT_EXPECT_NE(test, m->last_ctl & APPLE_DPTX_AUX_CTL_ADDR_ONLY, 0U);
}

static void dptx_aux_test_i2c_mot_read_and_nack(struct kunit *test)
{
	struct mock_dptx_aux *m = mock_alloc(test);
	u8 buf[4] = {};
	struct drm_dp_aux_msg msg = {
		.address = 0x50,
		.request = DP_AUX_I2C_READ | DP_AUX_I2C_MOT,
		.buffer = buf,
		.size = sizeof(buf),
	};

	m->poll_sta = APPLE_DPTX_AUX_INT_REPLY;
	m->rx_comm = DP_AUX_I2C_REPLY_ACK;
	m->rx_len = 4;
	m->rx_data[0] = 0x00;
	m->rx_data[1] = 0xff;
	m->rx_data[2] = 0xff;
	m->rx_data[3] = 0xff;

	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)4);
	KUNIT_EXPECT_EQ(test, msg.reply, (u8)DP_AUX_I2C_REPLY_ACK);
	KUNIT_EXPECT_EQ(test, m->last_cmd_addr,
			(u32)((DP_AUX_I2C_READ | DP_AUX_I2C_MOT) << 4));
	KUNIT_EXPECT_EQ(test, m->last_ctl & APPLE_DPTX_AUX_CTL_ADDR_ONLY, 0U);
	KUNIT_EXPECT_EQ(test, buf[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, buf[1], (u8)0xff);

	m->rx_comm = DP_AUX_I2C_REPLY_NACK;
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)0);
	KUNIT_EXPECT_EQ(test, msg.reply, (u8)DP_AUX_I2C_REPLY_NACK);
}

static void dptx_aux_test_errors_and_validation(struct kunit *test)
{
	struct mock_dptx_aux *m = mock_alloc(test);
	u8 buf[17] = {};
	struct drm_dp_aux_msg msg = {
		.address = DP_DPCD_REV,
		.request = DP_AUX_NATIVE_READ,
		.buffer = buf,
		.size = 1,
	};

	m->poll_sta = APPLE_DPTX_AUX_INT_ERROR;
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)-EIO);

	m->poll_sta = APPLE_DPTX_AUX_INT_REPLY;
	m->poll_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)-ETIMEDOUT);

	m->poll_ret = 0;
	msg.size = 17;
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)-E2BIG);

	msg.size = 1;
	msg.address = 0x100000;
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)-EINVAL);

	msg.address = 0;
	msg.request = DP_AUX_NATIVE_READ | DP_AUX_I2C_MOT;
	KUNIT_EXPECT_EQ(test, apple_dptx_aux_transfer_io(&mock_io, m, &msg),
			(ssize_t)-EINVAL);
}

static struct kunit_case apple_dptx_aux_test_cases[] = {
	KUNIT_CASE(dptx_aux_test_atc_sel),
	KUNIT_CASE(dptx_aux_test_hw_init),
	KUNIT_CASE(dptx_aux_test_native_read_dpcd),
	KUNIT_CASE(dptx_aux_test_native_write),
	KUNIT_CASE(dptx_aux_test_i2c_addr_only_and_defer),
	KUNIT_CASE(dptx_aux_test_i2c_mot_read_and_nack),
	KUNIT_CASE(dptx_aux_test_errors_and_validation),
	{}
};

static struct kunit_suite apple_dptx_aux_test_suite = {
	.name = "apple-dptx-aux",
	.test_cases = apple_dptx_aux_test_cases,
};

kunit_test_suite(apple_dptx_aux_test_suite);
MODULE_DESCRIPTION("KUnit tests for Apple DPTX AUX controller");
MODULE_LICENSE("Dual MIT/GPL");
