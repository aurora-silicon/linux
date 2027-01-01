// SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause
/*
 * DisplayPort main-link and AUX sequences for the T8152 generation of the
 * Apple Type-C PHY.
 *
 * Copyright 2026 Aurora Silicon
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mutex.h>
#include <linux/phy/phy-dp.h>
#include <linux/types.h>

#include "atc-internal.h"

#define ATC_T8152_CFG			0x60000
#define ATC_T8152_CLKSW_SELECT		(ATC_T8152_CFG + 0x14)
#define ATC_T8152_CLKSW_ENABLE		(ATC_T8152_CFG + 0x18)
#define ATC_T8152_CLKSW_STATUS		(ATC_T8152_CFG + 0x1c)
#define ATC_T8152_CLKSW_PCLK1_SEL	GENMASK(2, 0)
#define ATC_T8152_CLKSW_PCLK1_MODE	BIT(12)
#define ATC_T8152_CLKSW_PCLK1_OFF	7
#define ATC_T8152_CLKSW_PCLK1_DP0	1
#define ATC_T8152_CLKSW_PCLK1_EN	BIT(1)
#define ATC_T8152_DP_TIMEOUT_US		10000

/* Common four-lane setup; rate-dependent fields follow in atcphy_t8152_dp_start_lanes(). */
static const struct {
	u32 offset;
	u32 mask;
	u32 value;
} t8152_dp_setup[] = {
	{ 0x2044, 0xffff, 0x4b0 },
	{ 0x4c, 0x3c0000, 0x3c0000 },
	{ 0x4c80, 0x40, 0x40 },
	{ 0xdc80, 0x40, 0x40 },
	{ 0x4fd4, 0x2000000, 0x2000000 },
	{ 0x4fd4, 0x1800000, 0x800000 },
	{ 0xdfd4, 0x2000000, 0x2000000 },
	{ 0xdfd4, 0x1800000, 0x800000 },
	{ 0x4d84, 0x1c0000, 0 },
	{ 0x4fd4, 1, 0 },
	{ 0x4fd4, 8, 0 },
	{ 0x4fd4, 2, 2 },
	{ 0x4fd4, 0x10, 0x10 },
	{ 0x8904, 0x1c0000, 0 },
	{ 0x8800, 0x10000000, 0 },
	{ 0x8800, 0x80000000, 0 },
	{ 0x8800, 0x20000000, 0x20000000 },
	{ 0x8804, 1, 1 },
	{ 0xdd84, 0x1c0000, 0 },
	{ 0xdfd4, 1, 0 },
	{ 0xdfd4, 8, 0 },
	{ 0xdfd4, 2, 2 },
	{ 0xdfd4, 0x10, 0x10 },
	{ 0x11904, 0x1c0000, 0 },
	{ 0x11800, 0x10000000, 0 },
	{ 0x11800, 0x80000000, 0 },
	{ 0x11800, 0x20000000, 0x20000000 },
	{ 0x11804, 1, 1 },
	{ 0x3c04, 2, 2 },
	{ 0x3c04, 1, 1 },
	{ 0xcc04, 2, 2 },
	{ 0xcc04, 1, 1 },
};

/* Lane drive presets indexed by voltage * 4 + pre-emphasis, shared across all rates. */
static const u32 t8152_dp_drive_presets[16] = {
	0x025, 0x420, 0x717, 0x90f, 0x019, 0x397, 0x78f, 0x025,
	0x011, 0x38f, 0x025, 0x025, 0x000, 0x025, 0x025, 0x025,
};

static const unsigned int t8152_dp_rates[] = { 1620, 2700, 5400, 8100 };

static bool t8152_dp_pma(u8 lanes, bool swap, unsigned int pma)
{
	return lanes == 4 || pma == !swap;
}

static bool t8152_dp_register(u8 lanes, bool swap, u32 offset)
{
	if (offset >= 0x3000 && offset < 0xc000)
		return t8152_dp_pma(lanes, swap, 0);
	if (offset >= 0xc000 && offset < 0x15000)
		return t8152_dp_pma(lanes, swap, 1);
	return true;
}

static int t8152_dp_rate_index(unsigned int link_rate)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(t8152_dp_rates); i++)
		if (t8152_dp_rates[i] == link_rate)
			return i;
	return -EINVAL;
}

static int t8152_dp_clock_write(struct apple_atcphy *atcphy, u32 divider)
{
	u32 reg = readl(atcphy->regs.dp_clock);

	writel((reg & ~0x0f000000U) | (divider << 24), atcphy->regs.dp_clock);
	return readl_poll_timeout(atcphy->regs.dp_clock, reg, !(reg & BIT(30)),
				  1, ATC_T8152_DP_TIMEOUT_US);
}

static int t8152_dp_stop_lanes(struct apple_atcphy *atcphy, u8 lanes)
{
	u32 reg;

	lockdep_assert_held(&atcphy->lock);

	core_mask32(atcphy, ATC_T8152_CLKSW_SELECT,
		    ATC_T8152_CLKSW_PCLK1_SEL | ATC_T8152_CLKSW_PCLK1_MODE,
		    ATC_T8152_CLKSW_PCLK1_OFF);
	core_clear32(atcphy, ATC_T8152_CLKSW_ENABLE, ATC_T8152_CLKSW_PCLK1_EN);
	if (readl_poll_timeout(atcphy->regs.core + ATC_T8152_CLKSW_STATUS, reg,
			       !(reg & ATC_T8152_CLKSW_PCLK1_EN), 1,
			       ATC_T8152_DP_TIMEOUT_US)) {
		dev_err(atcphy->dev, "DPTX pixel clock stop timed out\n");
		return -ETIMEDOUT;
	}

	core_clear32(atcphy, 0x2040, BIT(16));
	udelay(5);
	core_clear32(atcphy, 0x2000, BIT(15));
	core_clear32(atcphy, 0x2000, BIT(13));
	core_clear32(atcphy, 0x2000, BIT(14));
	core_clear32(atcphy, 0x2000, BIT(2));
	core_set32(atcphy, 0x2000, BIT(3));
	core_set32(atcphy, 0xe10, BIT(2));
	core_set32(atcphy, 0xe08, BIT(29));

	for (unsigned int pma = 0; pma < 2; pma++) {
		u32 ctrl = ACIOPHY_T8152_AON_LANE(pma);

		if (!t8152_dp_pma(lanes, atcphy->swap_lanes, pma))
			continue;
		core_clear32(atcphy, ACIOPHY_T8152_AON_SLEEP_CTRL2,
			     ACIOPHY_T8152_AON_SLEEP_CTRL2_RXA_LFPS_SMALL(pma) |
			     ACIOPHY_T8152_AON_SLEEP_CTRL2_RXA_LFPS_BIG(pma));
		udelay(1);
		core_clear32(atcphy, ctrl, ACIOPHY_T8152_AON_LANE_AHB_RESET_N);
		udelay(1);
		core_set32(atcphy, ctrl, ACIOPHY_T8152_AON_LANE_CLAMP_EN);
		udelay(1);
		core_clear32(atcphy, ctrl, ACIOPHY_T8152_AON_LANE_SLEEP_BIG);
		udelay(1);
		core_clear32(atcphy, ctrl, ACIOPHY_T8152_AON_LANE_SLEEP_SMALL);
		udelay(1);
	}

	atcphy->dp_t8152.rate = 0;
	return 0;
}

static int t8152_dp_start_lanes(struct apple_atcphy *atcphy, u8 lanes, unsigned int r)
{
	static const u32 tx_ctrl[] = { 0x4eb0, 0x8b10, 0xdeb0, 0x11b10 };
	static const u32 wake_count[] = { 0xbb5, 0xbb7, 0xbb8, 0xbb9 };
	u32 reg;
	int ret;

	lockdep_assert_held(&atcphy->lock);

	if (readl(atcphy->regs.dp_clock) & BIT(30))
		return -EBUSY;
	if (!r) {
		core_set32(atcphy, 0xe10, BIT(2));
		core_set32(atcphy, 0xe08, BIT(29));
	}

	for (unsigned int pma = 0; pma < 2; pma++) {
		u32 ctrl = ACIOPHY_T8152_AON_LANE(pma);

		if (!t8152_dp_pma(lanes, atcphy->swap_lanes, pma))
			continue;
		core_set32(atcphy, ACIOPHY_T8152_AON_SLEEP_CTRL2,
			   ACIOPHY_T8152_AON_SLEEP_CTRL2_RXA_LFPS_SMALL(pma));
		udelay(1);
		core_set32(atcphy, ACIOPHY_T8152_AON_SLEEP_CTRL2,
			   ACIOPHY_T8152_AON_SLEEP_CTRL2_RXA_LFPS_BIG(pma));
		udelay(1);
		core_set32(atcphy, ctrl, ACIOPHY_T8152_AON_LANE_SLEEP_SMALL);
		udelay(1);
		core_set32(atcphy, ctrl, ACIOPHY_T8152_AON_LANE_SLEEP_BIG);
		udelay(1);
		core_clear32(atcphy, ctrl, ACIOPHY_T8152_AON_LANE_CLAMP_EN);
		udelay(1);
		core_set32(atcphy, ctrl, ACIOPHY_T8152_AON_LANE_AHB_RESET_N);
		udelay(2);
	}

	core_mask32(atcphy, 0x2000, 0x380000, r << 19);
	for (unsigned int i = 0; i < ARRAY_SIZE(t8152_dp_setup); i++) {
		if (t8152_dp_register(lanes, atcphy->swap_lanes, t8152_dp_setup[i].offset))
			core_mask32(atcphy, t8152_dp_setup[i].offset,
				    t8152_dp_setup[i].mask,
				    t8152_dp_setup[i].value);
	}
	for (unsigned int pma = 0; pma < 2; pma++) {
		if (!t8152_dp_pma(lanes, atcphy->swap_lanes, pma))
			continue;
		core_mask32(atcphy, 0x8684 + pma * 0x9000, 3, r ? 0 : 1);
		core_mask32(atcphy, 0x4c80 + pma * 0x9000, 0x30, r ? 0 : 0x10);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(tx_ctrl); i++) {
		if (!t8152_dp_register(lanes, atcphy->swap_lanes, tx_ctrl[i]))
			continue;
		core_mask32(atcphy, tx_ctrl[i], 0x7e07ff, 1);
		core_mask32(atcphy, tx_ctrl[i] - 0x14, 0x7f, r < 2 ? 0x65 : 0x40);
	}

	core_mask32(atcphy, 0x2000, 0x70, 0x10);
	core_set32(atcphy, 0x2000, BIT(13));
	core_mask32(atcphy, 0x2044, 0xffff0000, wake_count[r] << 16);
	core_set32(atcphy, atcphy->swap_lanes ? 0x89f0 : 0x119f0, BIT(14));
	core_set32(atcphy, 0x2000, BIT(2));
	core_set32(atcphy, 0x2000, BIT(3));
	core_set32(atcphy, 0x2040, BIT(16));

	ret = t8152_dp_clock_write(atcphy, 10 - r);
	if (ret) {
		dev_err(atcphy->dev, "DP clock divider change timed out\n");
		return ret;
	}

	/*
	 * Clock PCLK1 from PMGR DP0 at the link-rate divider just programmed;
	 * leaving source 0 selected caps the pixel clock around 165 MHz.
	 */
	core_mask32(atcphy, ATC_T8152_CLKSW_SELECT,
		    ATC_T8152_CLKSW_PCLK1_SEL | ATC_T8152_CLKSW_PCLK1_MODE,
		    ATC_T8152_CLKSW_PCLK1_DP0);
	core_set32(atcphy, ATC_T8152_CLKSW_ENABLE, ATC_T8152_CLKSW_PCLK1_EN);
	if (readl_poll_timeout(atcphy->regs.core + ATC_T8152_CLKSW_STATUS, reg,
			       reg & ATC_T8152_CLKSW_PCLK1_EN, 1,
			       ATC_T8152_DP_TIMEOUT_US)) {
		dev_err(atcphy->dev, "DP pixel clock start timed out\n");
		return -ETIMEDOUT;
	}

	atcphy->dp_t8152.lanes = lanes;
	atcphy->dp_t8152.rate = t8152_dp_rates[r];
	return 0;
}

/*
 * Cold AUX and initial DP lane start: release AUX sleep/clamp and bring up the
 * DP PLL and active PMA(s) at HBR right away so firmware AUX probes succeed
 * before the first SET_LINK_RATE call.
 */
int atcphy_t8152_dp_start(struct apple_atcphy *atcphy, enum atcphy_mode mode)
{
	u8 lanes = mode == APPLE_ATCPHY_MODE_USB3_DP ? 2 : 4;
	int ret;

	lockdep_assert_held(&atcphy->lock);

	core_set32(atcphy, ACIOPHY_T8152_AON_SLEEP_CTRL2,
		   ACIOPHY_T8152_AON_SLEEP_CTRL2_AUX_SLEEP_SMALL);
	udelay(1);
	core_set32(atcphy, ACIOPHY_T8152_AON_SLEEP_CTRL2,
		   ACIOPHY_T8152_AON_SLEEP_CTRL2_AUX_SLEEP_BIG);
	udelay(1);
	core_clear32(atcphy, ACIOPHY_T8152_AON_SLEEP_CTRL2,
		     ACIOPHY_T8152_AON_SLEEP_CTRL2_AUX_CLAMP_EN);
	udelay(1);

	ret = t8152_dp_start_lanes(atcphy, lanes, 1);
	if (ret && ret != -EBUSY)
		t8152_dp_stop_lanes(atcphy, lanes);
	return ret;
}

int atcphy_t8152_dp_stop(struct apple_atcphy *atcphy)
{
	u8 lanes = atcphy->dp_t8152.lanes ?: 4;
	int ret = 0;

	lockdep_assert_held(&atcphy->lock);

	if (atcphy->dp_t8152.rate)
		ret = t8152_dp_stop_lanes(atcphy, lanes);
	atcphy->dp_t8152.lanes = 0;
	return ret;
}

/* Stop any leftover Stage 2 boot DP clock and PLL before full PHY power-off. */
int atcphy_t8152_dp_teardown_boot(struct apple_atcphy *atcphy)
{
	lockdep_assert_held(&atcphy->lock);

	return t8152_dp_stop_lanes(atcphy, 4);
}

static int t8152_dp_set_drive(struct apple_atcphy *atcphy,
			      const struct phy_configure_opts_dp *opts)
{
	u32 presets[4];

	lockdep_assert_held(&atcphy->lock);

	if (!opts->lanes)
		return 0;
	if (opts->lanes > atcphy->dp_t8152.lanes || !atcphy->dp_t8152.rate)
		return -EINVAL;

	for (unsigned int i = 0; i < opts->lanes; i++) {
		unsigned int v = opts->voltage[i];
		unsigned int e = opts->pre[i];

		if (v > 3 || e > 3 || v + e > 3)
			return -EINVAL;
		presets[i] = t8152_dp_drive_presets[v * 4 + e];
	}

	for (unsigned int i = 0; i < opts->lanes; i++) {
		unsigned int pma = (i / 2) ^ !atcphy->swap_lanes;
		/* Even DP lanes use the PMA RX pair, odd lanes its TX pair. */
		u32 offset = ((i & 1) ? 0x4eb0 : 0x8b10) + pma * 0x9000;
		u32 preset = presets[i];
		u32 control = 1 | (((preset >> 13) & 0x3f) << 17) |
			      (((preset >> 7) & 0x3f) << 5);

		core_mask32(atcphy, offset, 0x7e07ff, control);
		core_mask32(atcphy, offset - 0x14, 0x7f, (preset & 0x3f) | 0x40);
	}
	return 0;
}

int atcphy_t8152_dp_configure(struct apple_atcphy *atcphy,
			      const struct phy_configure_opts_dp *opts)
{
	int ret;

	guard(mutex)(&atcphy->lock);

	if (opts->set_lanes)
		return -EINVAL;
	if (!atcphy->cio_powered ||
	    (atcphy->mode != APPLE_ATCPHY_MODE_DP &&
	     atcphy->mode != APPLE_ATCPHY_MODE_USB3_DP)) {
		if (opts->set_rate && !opts->link_rate && !opts->set_voltages)
			return 0;
		return -EOPNOTSUPP;
	}

	if (opts->set_rate) {
		int r;

		/*
		 * Firmware drops the link (rate 0) before retraining or blanking;
		 * keep the DP PLL and PMAs running so AUX stays responsive until
		 * the Type-C mux tears down DP mode.
		 */
		if (!opts->link_rate)
			goto drive;

		r = t8152_dp_rate_index(opts->link_rate);
		if (r < 0)
			return r;

		if (atcphy->dp_t8152.rate) {
			ret = t8152_dp_stop_lanes(atcphy, atcphy->dp_t8152.lanes);
			if (ret)
				return ret;
		}
		ret = t8152_dp_start_lanes(atcphy, atcphy->dp_t8152.lanes, r);
		if (ret) {
			if (ret != -EBUSY)
				t8152_dp_stop_lanes(atcphy, atcphy->dp_t8152.lanes);
			return ret;
		}
	}

drive:
	if (opts->set_voltages)
		return t8152_dp_set_drive(atcphy, opts);
	return 0;
}
