// SPDX-License-Identifier: (GPL-2.0-only OR MIT) AND GPL-2.0-only
/*
 * Apple Silicon Display Crossbar multiplexer driver
 *
 * Copyright (C) Asahi Linux Contributors
 *
 * Author: Sven Peter <sven@svenpeter.dev>
 */

#include <kunit/static_stub.h>
#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/iopoll.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/mux/driver.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/soc/apple/dp-tunnel.h>
#include <linux/suspend.h>

/*
 * T602x register interface is cleary different so most of the names below are
 * probably wrong.
 */

#define T602X_FIFO_WR_DPTX_CLK_EN 0x000
#define T602X_FIFO_WR_N_CLK_EN 0x004
#define T602X_FIFO_WR_UNK_EN 0x008
#define T602X_REG_00C 0x00c
#define T602X_REG_010 0x010
#define T602X_REG_014 0x014
#define T602X_REG_018 0x018
#define T602X_REG_01C 0x01c
#define T602X_FIFO_RD_PCLK2_EN 0x024
#define T602X_FIFO_RD_N_CLK_EN 0x028
#define T602X_FIFO_RD_UNK_EN 0x02c
#define T602X_REG_030 0x030
#define T602X_REG_034 0x034

#define T602X_REG_804_STAT 0x804 // status of 0x004
#define T602X_REG_810_STAT 0x810 // status of 0x014
#define T602X_REG_81C_STAT 0x81c // status of 0x024

/*
 * T8013, T600x, T8112 dp crossbar registers.
 */

#define FIFO_WR_DPTX_CLK_EN 0x000
#define FIFO_WR_N_CLK_EN 0x004
#define FIFO_WR_UNK_EN 0x008
#define FIFO_RD_PCLK1_EN 0x020
#define FIFO_RD_PCLK2_EN 0x024
#define FIFO_RD_N_CLK_EN 0x028
#define FIFO_RD_UNK_EN 0x02c

#define OUT_PCLK1_EN 0x040
#define OUT_PCLK2_EN 0x044
#define OUT_N_CLK_EN 0x048
#define OUT_UNK_EN 0x04c

#define CROSSBAR_DISPEXT_EN 0x050
#define CROSSBAR_MUX_CTRL 0x060
#define CROSSBAR_MUX_CTRL_DPPHY_SELECT0 GENMASK(23, 20)
#define CROSSBAR_MUX_CTRL_DPIN1_SELECT0 GENMASK(19, 16)
#define CROSSBAR_MUX_CTRL_DPIN0_SELECT0 GENMASK(15, 12)
#define CROSSBAR_MUX_CTRL_DPPHY_SELECT1 GENMASK(11, 8)
#define CROSSBAR_MUX_CTRL_DPIN1_SELECT1 GENMASK(7, 4)
#define CROSSBAR_MUX_CTRL_DPIN0_SELECT1 GENMASK(3, 0)
#define CROSSBAR_ATC_EN 0x070

#define FIFO_WR_DPTX_CLK_EN_STAT 0x800
#define FIFO_WR_N_CLK_EN_STAT 0x804
#define FIFO_RD_PCLK1_EN_STAT 0x820
#define FIFO_RD_PCLK2_EN_STAT 0x824
#define FIFO_RD_N_CLK_EN_STAT 0x828

#define OUT_PCLK1_EN_STAT 0x840
#define OUT_PCLK2_EN_STAT 0x844
#define OUT_N_CLK_EN_STAT 0x848

#define UNK_TUNABLE 0xc00

#define ATC_DPIN0 BIT(0)
#define ATC_DPIN1 BIT(4)
#define ATC_DPPHY BIT(8)

enum { MUX_DPPHY = 0, MUX_DPIN0 = 1, MUX_DPIN1 = 2, MUX_MAX = 3 };
static const char *apple_dpxbar_names[MUX_MAX] = { "dpphy", "dpin0", "dpin1" };

enum { T8142_MUX_MAX = 5 };

struct apple_dpxbar_hw {
	unsigned int n_mux;
	unsigned int n_ufp;
	u32 tunable;
	const struct mux_control_ops *ops;
	/* DP IN runs without the FIFO_RD_PCLK1 cycle-slip toggle (t600x) */
	bool dpin_no_cycle_slip;
	/* T6030 flow (route on select, clocks on link up) regardless of the machine */
	bool t6030_flow;
	/*
	 * The physical DP output skips the source and ATC gates and resets
	 * the read FIFO via PCLK1. DP IN uses the normal T602x sequence.
	 */
	bool dpphy_legacy_gates;
	/* no UNK_TUNABLE write at probe */
	bool no_tunable;
	/* DP IN tunnels enable the ATC at 0x38; 0x34 selects UHBR (T604X) */
	bool t604x_dpin_atc;
	/* power domain held only while an output is selected */
	bool runtime_pm;
	/* a firmware sleep resets the block: the tunable and each selection are written again */
	bool restore_after_fw_sleep;
	/* T8142 layout: a connection status still busy after its poll is only logged */
	bool status_log_only;
};

struct apple_dpxbar {
	struct device *dev;
	struct mux_chip *chip;
	const struct apple_dpxbar_hw *hw;
	void __iomem *regs;
	struct device *common_pd;
	int selected_dispext[T8142_MUX_MAX];
	/* T6030 programs all its outputs itself, see apple_dpxbar_t6030_link() */
	bool t6030_dpin;
	/* outputs holding a runtime PM reference (runtime_pm crossbars) */
	unsigned long rpm_held;
	/* outputs holding a runtime PM reference from preselect */
	unsigned long rpm_preselect;
	/* T8142/T6050 outputs whose common_pd reference was released for firmware sleep */
	unsigned long sleep_rpm_released;
	/* T8142/T6050 outputs holding common_pd for temporary AP AUX-only routing */
	unsigned long aux_rpm_held;
	bool probed;
	bool tunnel_link_up[MUX_MAX];
	u8 pclk[T8142_MUX_MAX];
	bool uhbr[T8142_MUX_MAX];
	bool enabled[T8142_MUX_MAX];
	bool aux_active[T8142_MUX_MAX];
	u8 aux_src[T8142_MUX_MAX];
	int aux_clk_state[T8142_MUX_MAX];
	u8 aux_pclk[T8142_MUX_MAX];
	bool faulted;
	bool removed;
	struct mutex rpm_lock;
	spinlock_t lock;
};

static inline void dpxbar_mask32(struct apple_dpxbar *xbar, u32 reg, u32 mask,
				 u32 set)
{
	u32 value = readl(xbar->regs + reg);
	value &= ~mask;
	value |= set;
	writel(value, xbar->regs + reg);
}

static inline void dpxbar_set32(struct apple_dpxbar *xbar, u32 reg, u32 set)
{
	dpxbar_mask32(xbar, reg, 0, set);
}

static inline void dpxbar_clear32(struct apple_dpxbar *xbar, u32 reg, u32 clear)
{
	dpxbar_mask32(xbar, reg, clear, 0);
}

static u32 t602x_atc_bit(unsigned int index)
{
	switch (index) {
	case MUX_DPIN0:
		return ATC_DPIN0;
	case MUX_DPIN1:
		return ATC_DPIN1;
	case MUX_DPPHY:
	default:
		return ATC_DPPHY;
	}
}

static u32 t602x_mux_mask(unsigned int index)
{
	switch (index) {
	case MUX_DPIN0:
		return CROSSBAR_MUX_CTRL_DPIN0_SELECT0 |
		       CROSSBAR_MUX_CTRL_DPIN0_SELECT1;
	case MUX_DPIN1:
		return CROSSBAR_MUX_CTRL_DPIN1_SELECT0 |
		       CROSSBAR_MUX_CTRL_DPIN1_SELECT1;
	case MUX_DPPHY:
	default:
		return CROSSBAR_MUX_CTRL_DPPHY_SELECT0 |
		       CROSSBAR_MUX_CTRL_DPPHY_SELECT1;
	}
}

static u32 t602x_mux_set(unsigned int index, unsigned int mux_state)
{
	switch (index) {
	case MUX_DPIN0:
		return FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN0_SELECT0, mux_state) |
		       FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN0_SELECT1, mux_state);
	case MUX_DPIN1:
		return FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN1_SELECT0, mux_state) |
		       FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN1_SELECT1, mux_state);
	case MUX_DPPHY:
	default:
		return FIELD_PREP(CROSSBAR_MUX_CTRL_DPPHY_SELECT0, mux_state) |
		       FIELD_PREP(CROSSBAR_MUX_CTRL_DPPHY_SELECT1, mux_state);
	}
}

static void t602x_dump(struct apple_dpxbar *xbar, const char *tag)
{
	static const u32 offs[] = {
		0x000, 0x004, 0x008, 0x00c, 0x014, 0x018, 0x01c, 0x024,
		0x028, 0x02c, 0x030, 0x034, 0x040, 0x044, 0x048, 0x04c,
		0x050, 0x060, 0x070,
	};
	char buf[320];
	int n = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(offs); i++) {
		u32 val = readl(xbar->regs + offs[i]);

		n += scnprintf(buf + n, sizeof(buf) - n, " %03x=%08x",
			       offs[i], val);
		if (n >= (int)sizeof(buf) - 20)
			break;
	}
	dev_dbg(xbar->dev, "t602x %s:%s\n", tag, buf);
	dev_dbg(xbar->dev,
		"t602x %s clk: 000=%08x 800=%08x 020=%08x 820=%08x 024=%08x 81c=%08x\n",
		tag,
		readl(xbar->regs + T602X_FIFO_WR_DPTX_CLK_EN),
		readl(xbar->regs + FIFO_WR_DPTX_CLK_EN_STAT),
		readl(xbar->regs + FIFO_RD_PCLK1_EN),
		readl(xbar->regs + FIFO_RD_PCLK1_EN_STAT),
		readl(xbar->regs + T602X_FIFO_RD_PCLK2_EN),
		readl(xbar->regs + T602X_REG_81C_STAT));
}

/* T602X compact register map; the older dpphy-only names above are retained. */
#define T602X_RD_PCLK1 0x00c
#define T602X_RD_PCLK2 0x010
#define T602X_RD_GATE 0x014
#define T602X_RD_SELECT 0x018
#define T602X_OUT_PCLK1 0x01c
#define T602X_OUT_PCLK2 0x020
#define T602X_OUT_GATE 0x024
#define T602X_OUT_SELECT 0x028
#define T602X_DISPEXT_ENABLE 0x02c
#define T602X_MUX_SELECT 0x030
#define T602X_ATC_ENABLE 0x034
/*
 * T604X, when a connection comes up: 0x34 holds a per-clock UHBR select
 * (bit n set when the link rate is UHBR, cleared when it is not) and the ATC
 * is enabled at 0x38 (its bit ORed in); neither is cleared at teardown. Used
 * for DP IN tunnels only: the DP alt mode output keeps the T6030 write.
 */
#define T604X_ATC_UHBR_SELECT 0x034
#define T604X_ATC_ENABLE 0x038

/*
 * Field of a T6030 output in the gate, select and enable registers. DP IN 0,
 * DP IN 1 and the DP PHY output use bits 0, 4 and 8.
 */
static unsigned int apple_dpxbar_t6030_shift(unsigned int index)
{
	switch (index) {
	case MUX_DPIN0:
		return 0;
	case MUX_DPIN1:
		return 4;
	case MUX_DPPHY:
	default:
		return 8;
	}
}

/* Called with the crossbar lock held and a selected output. */
static void apple_dpxbar_t6030_link(struct apple_dpxbar *xbar,
				  unsigned int index, bool up)
{
	u32 state = xbar->selected_dispext[index];
	u32 u = BIT(state), shift = apple_dpxbar_t6030_shift(index);
	u32 d = BIT(shift);
	bool pclk2 = (index == MUX_DPIN1) ^ (state & 1);
	u32 ps = pclk2 ? 3 : 1;
	u32 rd = pclk2 ? T602X_RD_PCLK2 : T602X_RD_PCLK1;
	u32 out = pclk2 ? T602X_OUT_PCLK2 : T602X_OUT_PCLK1;

	lockdep_assert_held(&xbar->lock);
	if (xbar->tunnel_link_up[index] == up)
		return;
	if (up) {
		dpxbar_clear32(xbar, T602X_FIFO_WR_N_CLK_EN, u);
		dpxbar_clear32(xbar, T602X_RD_GATE, u);
		dpxbar_clear32(xbar, T602X_OUT_GATE, d);
		udelay(1);
		if ((readl(xbar->regs + 0x804) & u) ||
		    (readl(xbar->regs + 0x810) & u) ||
		    (readl(xbar->regs + 0x81c) & d))
			dev_warn(xbar->dev, "%s: T602X clock gate status remains set\n",
				 apple_dpxbar_names[index]);
		dpxbar_set32(xbar, T602X_FIFO_WR_UNK_EN, u);
		dpxbar_mask32(xbar, T602X_RD_SELECT, 3U << (2 * state), ps << (2 * state));
		dpxbar_mask32(xbar, T602X_OUT_SELECT, 3U << shift, ps << shift);
		dpxbar_set32(xbar, T602X_FIFO_WR_DPTX_CLK_EN, u);
		dpxbar_set32(xbar, rd, u);
		dpxbar_set32(xbar, out, d);
		if (xbar->hw->t604x_dpin_atc && index != MUX_DPPHY) {
			/* DP IN tunnels carry DP 1.x rates only: no UHBR select. */
			dpxbar_clear32(xbar, T604X_ATC_UHBR_SELECT, d);
			dpxbar_set32(xbar, T604X_ATC_ENABLE, d);
		} else {
			dpxbar_set32(xbar, T602X_ATC_ENABLE, d);
		}
		dpxbar_set32(xbar, T602X_DISPEXT_ENABLE, u);
	} else {
		dpxbar_clear32(xbar, T602X_DISPEXT_ENABLE, u);
		dpxbar_clear32(xbar, T602X_FIFO_WR_DPTX_CLK_EN, u);
		dpxbar_clear32(xbar, rd, u);
		dpxbar_clear32(xbar, out, d);
		udelay(1);
		if ((readl(xbar->regs + 0x800) & u) ||
		    (readl(xbar->regs + (pclk2 ? 0x80c : 0x808)) & u) ||
		    (readl(xbar->regs + (pclk2 ? 0x818 : 0x814)) & d))
			dev_warn(xbar->dev, "%s: T602X clocks remain active\n",
				 apple_dpxbar_names[index]);
		dpxbar_clear32(xbar, T602X_FIFO_WR_UNK_EN, u);
		dpxbar_mask32(xbar, T602X_RD_SELECT, 3U << (2 * state), 0);
		dpxbar_mask32(xbar, T602X_OUT_SELECT, 3U << shift, 0);
		dpxbar_set32(xbar, T602X_FIFO_WR_N_CLK_EN, u);
		dpxbar_set32(xbar, T602X_RD_GATE, u);
		dpxbar_set32(xbar, T602X_OUT_GATE, d);
	}
	/* No T8103 cycle-slip workaround: T602X does not require one. */
	xbar->tunnel_link_up[index] = up;
}

/* Standard mux ownership, but Activate only routes; DidChange enables clocks. */
static int apple_dpxbar_t6030_dpin_set(struct mux_control *mux, int state)
{
	struct apple_dpxbar *xbar = mux_chip_priv(mux->chip);
	unsigned int index = mux_control_get_index(mux);
	unsigned long flags;
	u32 shift = apple_dpxbar_t6030_shift(index);
	u32 mask = (0xfU << shift) | (0xfU << (shift + 12));
	unsigned int i;

	if (state != MUX_IDLE_DISCONNECT && (state < 0 || state >= xbar->hw->n_ufp))
		return -EINVAL;
	spin_lock_irqsave(&xbar->lock, flags);
	if (state >= 0) {
		for (i = 0; i < MUX_MAX; i++) {
			if (i != index && xbar->selected_dispext[i] == state) {
				spin_unlock_irqrestore(&xbar->lock, flags);
				return -EBUSY;
			}
		}
	}
	if (xbar->selected_dispext[index] >= 0)
		apple_dpxbar_t6030_link(xbar, index, false);
	if (state >= 0)
		dpxbar_mask32(xbar, T602X_MUX_SELECT, mask,
			      (state << shift) | (state << (shift + 12)));
	/* Leave MUX and ATC enable intact on disconnect, as the hardware does. */
	xbar->selected_dispext[index] = state;
	spin_unlock_irqrestore(&xbar->lock, flags);
	dev_info(xbar->dev, "%s: T602X route %d, clocks disabled\n",
		 apple_dpxbar_names[index], state);
	return 0;
}

/*
 * A crossbar in an ATC power domain that switches off at runtime (T6020,
 * T8122, T8132, T6030, T6041): the domain is held on while an output is selected, and only
 * then are its registers touched. The mux core serialises the calls for one
 * output.
 */
static int apple_dpxbar_t602x_select(struct mux_control *mux, int state);

static int apple_dpxbar_rpm_set(struct mux_control *mux, int state)
{
	struct apple_dpxbar *xbar = mux_chip_priv(mux->chip);
	unsigned int index = mux_control_get_index(mux);
	int ret;

	if (state != MUX_IDLE_DISCONNECT && (state < 0 || state >= xbar->hw->n_ufp))
		return -EINVAL;

	guard(mutex)(&xbar->rpm_lock);
	if (xbar->removed)
		return state == MUX_IDLE_DISCONNECT ? 0 : -ENODEV;
	if (state == MUX_IDLE_DISCONNECT && !test_bit(index, &xbar->rpm_held)) {
		xbar->selected_dispext[index] = MUX_IDLE_DISCONNECT;
		return 0;
	}
	if (state >= 0 && !test_bit(index, &xbar->rpm_held)) {
		ret = pm_runtime_resume_and_get(xbar->dev);
		if (ret)
			return ret;
		set_bit(index, &xbar->rpm_held);
	}
	if (xbar->t6030_dpin)
		ret = apple_dpxbar_t6030_dpin_set(mux, state);
	else
		ret = apple_dpxbar_t602x_select(mux, state);
	if (xbar->selected_dispext[index] < 0 &&
	    test_and_clear_bit(index, &xbar->rpm_held))
		pm_runtime_put(xbar->dev);
	return ret;
}

static void apple_dpxbar_t602x_disconnect_locked(struct apple_dpxbar *dpxbar,
						 unsigned int index)
{
	u32 atc_bit = t602x_atc_bit(index);
	u32 mux_mask = t602x_mux_mask(index);
	bool legacy_gates = index == MUX_DPPHY && dpxbar->hw->dpphy_legacy_gates;
	u32 prev_dispext_bit, prev_dispext_bit_en;

	if (dpxbar->selected_dispext[index] < 0)
		return;

	prev_dispext_bit = 1 << dpxbar->selected_dispext[index];
	prev_dispext_bit_en = 1 << (2 * dpxbar->selected_dispext[index]);

	dpxbar_clear32(dpxbar, T602X_FIFO_RD_UNK_EN, prev_dispext_bit);
	dpxbar_clear32(dpxbar, T602X_FIFO_WR_DPTX_CLK_EN, prev_dispext_bit);
	dpxbar_clear32(dpxbar,
		      index == MUX_DPIN1 ? T602X_REG_010 : T602X_REG_00C,
		      prev_dispext_bit);

	dpxbar_clear32(dpxbar,
		      index == MUX_DPIN1 ? FIFO_RD_PCLK1_EN : T602X_REG_01C,
		      atc_bit);

	dpxbar_clear32(dpxbar, T602X_FIFO_WR_UNK_EN, prev_dispext_bit);
	dpxbar_clear32(dpxbar, T602X_REG_018,
		      prev_dispext_bit_en *
		      (index == MUX_DPIN1 ? 3 : 1));

	dpxbar_clear32(dpxbar, T602X_FIFO_RD_N_CLK_EN,
		      atc_bit * (index == MUX_DPIN1 ? 3 : 1));

	dpxbar_set32(dpxbar, T602X_FIFO_WR_N_CLK_EN, prev_dispext_bit);
	dpxbar_set32(dpxbar, T602X_REG_014, 0x4);

	/* Native T602x DPIN0 teardown restores the read reset at +0x24. */
	dpxbar_set32(dpxbar, legacy_gates ? FIFO_RD_PCLK1_EN :
		     T602X_FIFO_RD_PCLK2_EN, atc_bit);

	dpxbar_clear32(dpxbar, T602X_REG_034, atc_bit);
	if (!legacy_gates) {
		dpxbar_clear32(dpxbar, CROSSBAR_ATC_EN, atc_bit);
		dpxbar_clear32(dpxbar, CROSSBAR_DISPEXT_EN, prev_dispext_bit);
	}
	dpxbar_mask32(dpxbar, T602X_REG_030, mux_mask, 0);

	dpxbar->selected_dispext[index] = -1;
}

static int apple_dpxbar_t602x_select(struct mux_control *mux, int state)
{
	struct apple_dpxbar *dpxbar = mux_chip_priv(mux->chip);
	unsigned int index = mux_control_get_index(mux);
	unsigned long flags;
	unsigned int mux_state;
	unsigned int dispext_bit;
	unsigned int dispext_bit_en;
	u32 atc_bit, mux_mask, mux_val;
	bool enable;
	bool legacy_gates = index == MUX_DPPHY && dpxbar->hw->dpphy_legacy_gates;
	int ret = 0;

	if (state == MUX_IDLE_DISCONNECT) {
		mux_state = 0;
		enable = false;
	} else if (state >= 0 && state < dpxbar->hw->n_ufp) {
		dispext_bit = 1 << state;
		dispext_bit_en = 1 << (2 * state);
		mux_state = state;
		enable = true;
	} else {
		return -EINVAL;
	}

	atc_bit = t602x_atc_bit(index);
	mux_mask = t602x_mux_mask(index);
	mux_val = t602x_mux_set(index, mux_state);

	spin_lock_irqsave(&dpxbar->lock, flags);

	/* ensure the selected dispext isn't already used in this crossbar */
	if (enable) {
		for (int i = 0; i < MUX_MAX; ++i) {
			if (i == index)
				continue;
			if (dpxbar->selected_dispext[i] == state) {
				spin_unlock_irqrestore(&dpxbar->lock, flags);
				return -EBUSY;
			}
		}
	}

	apple_dpxbar_t602x_disconnect_locked(dpxbar, index);

	if (enable) {
		dpxbar_mask32(dpxbar, T602X_REG_030, mux_mask, mux_val);
		udelay(10);

		dpxbar_clear32(dpxbar, T602X_FIFO_WR_N_CLK_EN, dispext_bit);
		dpxbar_clear32(dpxbar, T602X_REG_014, 0x4);

		/* Match the DPIN1 sequence used by link_up(): clear +0x24
		 * before setting the separate +0x20 field below.
		 */
		dpxbar_clear32(dpxbar, T602X_FIFO_RD_PCLK2_EN, atc_bit);
		if (index == MUX_DPIN1)
			dpxbar_clear32(dpxbar, FIFO_RD_PCLK1_EN, atc_bit);

		dpxbar_set32(dpxbar, T602X_FIFO_WR_UNK_EN, dispext_bit);
		/* Native T602x encodes DPIN1's role as 3 in both two-bit
		 * source and sink fields, versus 1 for DPIN0.
		 */
		if (index == MUX_DPIN1) {
			dpxbar_mask32(dpxbar, T602X_REG_018,
				       dispext_bit_en * 3,
				       dispext_bit_en * 3);
			dpxbar_mask32(dpxbar, T602X_FIFO_RD_N_CLK_EN,
				       atc_bit * 3, atc_bit * 3);
		} else {
			dpxbar_set32(dpxbar, T602X_REG_018,
				     dispext_bit_en);
			dpxbar_set32(dpxbar, T602X_FIFO_RD_N_CLK_EN,
				     atc_bit);
		}
		dpxbar_set32(dpxbar, T602X_FIFO_WR_DPTX_CLK_EN, dispext_bit);
		dpxbar_set32(dpxbar,
			     index == MUX_DPIN1 ? T602X_REG_010 : T602X_REG_00C,
			     dispext_bit);

		dpxbar_set32(dpxbar,
			     index == MUX_DPIN1 ? FIFO_RD_PCLK1_EN : T602X_REG_01C,
			     atc_bit);
		dpxbar_set32(dpxbar, T602X_REG_034, atc_bit);
		if (!legacy_gates)
			dpxbar_set32(dpxbar, CROSSBAR_ATC_EN, atc_bit);
		/*
		 * t8103 enables the dispext source at 0x050. T602x left
		 * that register at 0, so dpin0 was selected with no
		 * source clock into the ACIO analog PHY.
		 */
		if (!legacy_gates)
			dpxbar_set32(dpxbar, CROSSBAR_DISPEXT_EN, dispext_bit);

		dpxbar_set32(dpxbar, T602X_FIFO_RD_UNK_EN, dispext_bit);

		dpxbar->selected_dispext[index] = state;
	}

	spin_unlock_irqrestore(&dpxbar->lock, flags);

	if (enable) {
		dev_info(dpxbar->dev, "Switched %s to dispext%u,%u\n",
			 apple_dpxbar_names[index], mux_state >> 1,
			 mux_state & 1);
		dev_dbg(dpxbar->dev, "t602x atc=0x%x mux=0x%x\n", atc_bit,
			mux_val);
	} else {
		dev_info(dpxbar->dev, "Switched %s to disconnected state\n",
			 apple_dpxbar_names[index]);
	}

	t602x_dump(dpxbar, enable ? apple_dpxbar_names[index] : "idle");

	return ret;
}

static int apple_dpxbar_set_t602x(struct mux_control *mux, int state)
{
	struct apple_dpxbar *dpxbar = mux_chip_priv(mux->chip);
	unsigned int index = mux_control_get_index(mux);

	if (index >= MUX_MAX)
		return -EINVAL;
	if (dpxbar->hw->runtime_pm)
		return apple_dpxbar_rpm_set(mux, state);
	/* T6030 routes every output on select and clocks it on link up. */
	if (dpxbar->t6030_dpin)
		return apple_dpxbar_t6030_dpin_set(mux, state);
	return apple_dpxbar_t602x_select(mux, state);
}

/* Warn if the clock gates of an output did not release. Diagnostic only. */
static void apple_dpxbar_check_gates(struct apple_dpxbar *dpxbar, unsigned int index,
				     u32 dispext_bit, u32 atc_bit)
{
	u32 wr = readl(dpxbar->regs + FIFO_WR_N_CLK_EN_STAT);
	u32 rd = readl(dpxbar->regs + FIFO_RD_N_CLK_EN_STAT);
	u32 out = readl(dpxbar->regs + OUT_N_CLK_EN_STAT);

	if ((wr & dispext_bit) || (rd & dispext_bit) || (out & atc_bit))
		dev_warn(dpxbar->dev, "%s: clock gates still set (%08x %08x %08x)\n",
			 apple_dpxbar_names[index], wr, rd, out);
}

/* The RD_PCLK toggle below is needed for the PHY output, and for DP IN on some SoCs. */
static bool apple_dpxbar_cycle_slip(struct apple_dpxbar *dpxbar, unsigned int index)
{
	return index == MUX_DPPHY || !dpxbar->hw->dpin_no_cycle_slip;
}

static void apple_dpxbar_t8103_disconnect_locked(struct apple_dpxbar *dpxbar,
						 unsigned int index, u32 mux_set)
{
	u32 atc_bit, mux_mask;

	switch (index) {
	case MUX_DPPHY:
		mux_mask = CROSSBAR_MUX_CTRL_DPPHY_SELECT0 |
			   CROSSBAR_MUX_CTRL_DPPHY_SELECT1;
		atc_bit = ATC_DPPHY;
		break;
	case MUX_DPIN0:
		mux_mask = CROSSBAR_MUX_CTRL_DPIN0_SELECT0 |
			   CROSSBAR_MUX_CTRL_DPIN0_SELECT1;
		atc_bit = ATC_DPIN0;
		break;
	case MUX_DPIN1:
		mux_mask = CROSSBAR_MUX_CTRL_DPIN1_SELECT0 |
			   CROSSBAR_MUX_CTRL_DPIN1_SELECT1;
		atc_bit = ATC_DPIN1;
		break;
	default:
		return;
	}

	dpxbar_set32(dpxbar, OUT_N_CLK_EN, atc_bit);
	dpxbar_clear32(dpxbar, OUT_UNK_EN, atc_bit);
	dpxbar_clear32(dpxbar, OUT_PCLK1_EN, atc_bit);
	dpxbar_clear32(dpxbar, CROSSBAR_ATC_EN, atc_bit);

	if (dpxbar->selected_dispext[index] >= 0) {
		u32 prev_dispext_bit = 1 << dpxbar->selected_dispext[index];
		u32 prev_dispext_bit_en = 1 << (2 * dpxbar->selected_dispext[index]);

		dpxbar_set32(dpxbar, FIFO_WR_N_CLK_EN, prev_dispext_bit);
		dpxbar_set32(dpxbar, FIFO_RD_N_CLK_EN, prev_dispext_bit);
		dpxbar_clear32(dpxbar, FIFO_WR_UNK_EN, prev_dispext_bit);
		dpxbar_clear32(dpxbar, FIFO_RD_UNK_EN, prev_dispext_bit_en);
		dpxbar_clear32(dpxbar, FIFO_WR_DPTX_CLK_EN, prev_dispext_bit);
		dpxbar_clear32(dpxbar, FIFO_RD_PCLK1_EN, prev_dispext_bit);
		dpxbar_clear32(dpxbar, CROSSBAR_DISPEXT_EN, prev_dispext_bit);

		dpxbar->selected_dispext[index] = -1;
	}

	dpxbar_mask32(dpxbar, CROSSBAR_MUX_CTRL, mux_mask, mux_set);
}

static int apple_dpxbar_set(struct mux_control *mux, int state)
{
	struct apple_dpxbar *dpxbar = mux_chip_priv(mux->chip);
	unsigned int index = mux_control_get_index(mux);
	unsigned long flags;
	unsigned int mux_state;
	unsigned int dispext_bit;
	unsigned int dispext_bit_en;
	unsigned int atc_bit;
	bool enable;
	int ret = 0;
	u32 mux_set;

	if (state == MUX_IDLE_DISCONNECT) {
		/*
		 * Technically this will select dispext0,0 in the mux control
		 * register. Practically that doesn't matter since everything
		 * else is disabled.
		 */
		mux_state = 0;
		enable = false;
	} else if (state >= 0 && state < dpxbar->hw->n_ufp) {
		dispext_bit = 1 << state;
		dispext_bit_en = 1 << (2 * state);
		mux_state = state;
		enable = true;
	} else {
		return -EINVAL;
	}

	switch (index) {
	case MUX_DPPHY:
		mux_set =
			FIELD_PREP(CROSSBAR_MUX_CTRL_DPPHY_SELECT0, mux_state) |
			FIELD_PREP(CROSSBAR_MUX_CTRL_DPPHY_SELECT1, mux_state);
		atc_bit = ATC_DPPHY;
		break;
	case MUX_DPIN0:
		mux_set =
			FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN0_SELECT0, mux_state) |
			FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN0_SELECT1, mux_state);
		atc_bit = ATC_DPIN0;
		break;
	case MUX_DPIN1:
		mux_set =
			FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN1_SELECT0, mux_state) |
			FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN1_SELECT1, mux_state);
		atc_bit = ATC_DPIN1;
		break;
	default:
		return -EINVAL;
	}

	bool rpm_temp = false;
	unsigned int rpm_puts = 0;

	guard(mutex)(&dpxbar->rpm_lock);
	if (dpxbar->removed)
		return enable ? -ENODEV : 0;

	if (dpxbar->hw->runtime_pm) {
		if (!enable && dpxbar->probed) {
			bool need_mmio;

			spin_lock_irqsave(&dpxbar->lock, flags);
			need_mmio = test_bit(index, &dpxbar->rpm_held) ||
				    test_bit(index, &dpxbar->rpm_preselect);
			spin_unlock_irqrestore(&dpxbar->lock, flags);
			if (!need_mmio) {
				dev_dbg(dpxbar->dev, "%s already disconnected while suspended\n",
					apple_dpxbar_names[index]);
				return 0;
			}
		}
		ret = pm_runtime_resume_and_get(dpxbar->dev);
		if (ret)
			return ret;
		rpm_temp = true;
	}

	spin_lock_irqsave(&dpxbar->lock, flags);

	/* ensure the selected dispext isn't already used in this crossbar */
	if (enable) {
		for (int i = 0; i < MUX_MAX; ++i) {
			if (i == index)
				continue;
			if (dpxbar->selected_dispext[i] == state) {
				spin_unlock_irqrestore(&dpxbar->lock, flags);
				if (rpm_temp)
					pm_runtime_put(dpxbar->dev);
				return -EBUSY;
			}
		}
	}

	apple_dpxbar_t8103_disconnect_locked(dpxbar, index, mux_set);

	if (enable) {
		dpxbar_clear32(dpxbar, FIFO_WR_N_CLK_EN, dispext_bit);
		dpxbar_clear32(dpxbar, FIFO_RD_N_CLK_EN, dispext_bit);
		dpxbar_clear32(dpxbar, OUT_N_CLK_EN, atc_bit);
		/* let the gates release before enabling the clocks behind them */
		udelay(1);
		apple_dpxbar_check_gates(dpxbar, index, dispext_bit, atc_bit);
		dpxbar_set32(dpxbar, FIFO_WR_UNK_EN, dispext_bit);
		dpxbar_set32(dpxbar, FIFO_RD_UNK_EN, dispext_bit_en);
		dpxbar_set32(dpxbar, OUT_UNK_EN, atc_bit);
		dpxbar_set32(dpxbar, FIFO_WR_DPTX_CLK_EN, dispext_bit);
		dpxbar_set32(dpxbar, FIFO_RD_PCLK1_EN, dispext_bit);
		dpxbar_set32(dpxbar, OUT_PCLK1_EN, atc_bit);
		dpxbar_set32(dpxbar, CROSSBAR_ATC_EN, atc_bit);
		dpxbar_set32(dpxbar, CROSSBAR_DISPEXT_EN, dispext_bit);

		/*
		 * Work around some HW quirk:
		 * Without toggling the RD_PCLK enable here the connection
		 * doesn't come up. Testing has shown that a delay of about
		 * 5 usec is required which is doubled here to be on the
		 * safe side.
		 */
		if (apple_dpxbar_cycle_slip(dpxbar, index)) {
			dpxbar_clear32(dpxbar, FIFO_RD_PCLK1_EN, dispext_bit);
			udelay(10);
			dpxbar_set32(dpxbar, FIFO_RD_PCLK1_EN, dispext_bit);
		}

		dpxbar->selected_dispext[index] = state;
		if (dpxbar->hw->runtime_pm && !test_and_set_bit(index, &dpxbar->rpm_held))
			pm_runtime_get_noresume(dpxbar->dev);
	} else if (dpxbar->hw->runtime_pm) {
		if (test_and_clear_bit(index, &dpxbar->rpm_held))
			rpm_puts++;
		if (test_and_clear_bit(index, &dpxbar->rpm_preselect))
			rpm_puts++;
	}

	spin_unlock_irqrestore(&dpxbar->lock, flags);

	if (rpm_temp)
		rpm_puts++;
	while (rpm_puts--)
		pm_runtime_put(dpxbar->dev);

	if (enable)
		dev_info(dpxbar->dev, "Switched %s to dispext%u,%u\n",
			 apple_dpxbar_names[index], mux_state >> 1,
			 mux_state & 1);
	else
		dev_info(dpxbar->dev, "Switched %s to disconnected state\n",
			 apple_dpxbar_names[index]);

	return ret;
}

static const struct mux_control_ops apple_dpxbar_ops;
static const struct mux_control_ops apple_dpxbar_t602x_ops;

static const u32 apple_dpxbar_atc_bits[MUX_MAX] = { ATC_DPPHY, ATC_DPIN0, ATC_DPIN1 };

/*
 * The output's current selection; dpxbar->lock held. The caller keeps the
 * output selected (holds the mux) around the link helpers.
 */
static int apple_dpxbar_link_bits(struct apple_dpxbar *dpxbar, unsigned int index,
				  u32 *dispext_bit, u32 *atc_bit)
{
	int state;

	lockdep_assert_held(&dpxbar->lock);
	if (dpxbar->removed)
		return -ENODEV;
	state = dpxbar->selected_dispext[index];
	if (state < 0)
		return -ENODEV;
	*dispext_bit = 1 << state;
	*atc_bit = apple_dpxbar_atc_bits[index];
	return 0;
}

static struct apple_dpxbar *apple_dpxbar_from_mux(struct mux_control *mux,
						  unsigned int *index)
{
	if (mux->chip->ops != &apple_dpxbar_ops)
		return NULL;
	*index = mux_control_get_index(mux);
	if (*index >= MUX_MAX)
		return NULL;
	return mux_chip_priv(mux->chip);
}

static int apple_dpxbar_t8103_link_down(struct mux_control *mux)
{
	struct apple_dpxbar *dpxbar;
	u32 dispext_bit, atc_bit;
	unsigned long flags;
	unsigned int index;
	int ret;

	dpxbar = apple_dpxbar_from_mux(mux, &index);
	if (!dpxbar)
		return -EINVAL;

	spin_lock_irqsave(&dpxbar->lock, flags);
	ret = apple_dpxbar_link_bits(dpxbar, index, &dispext_bit, &atc_bit);
	if (!ret) {
		dpxbar_clear32(dpxbar, CROSSBAR_DISPEXT_EN, dispext_bit);
		dpxbar_clear32(dpxbar, FIFO_WR_DPTX_CLK_EN, dispext_bit);
		dpxbar_clear32(dpxbar, FIFO_RD_PCLK1_EN, dispext_bit);
		dpxbar_clear32(dpxbar, OUT_PCLK1_EN, atc_bit);
		udelay(1);
		dpxbar_set32(dpxbar, FIFO_WR_N_CLK_EN, dispext_bit);
		dpxbar_set32(dpxbar, FIFO_RD_N_CLK_EN, dispext_bit);
		dpxbar_set32(dpxbar, OUT_N_CLK_EN, atc_bit);
	}
	spin_unlock_irqrestore(&dpxbar->lock, flags);
	return ret;
}

static int apple_dpxbar_t8103_link_up(struct mux_control *mux)
{
	struct apple_dpxbar *dpxbar;
	u32 dispext_bit, atc_bit;
	u32 atc_en = 0, wr_stat = 0, rd_stat = 0, out_stat = 0;
	unsigned long flags;
	unsigned int index;
	int ret;

	dpxbar = apple_dpxbar_from_mux(mux, &index);
	if (!dpxbar)
		return -EINVAL;

	spin_lock_irqsave(&dpxbar->lock, flags);
	ret = apple_dpxbar_link_bits(dpxbar, index, &dispext_bit, &atc_bit);
	if (!ret) {
		dpxbar_clear32(dpxbar, FIFO_WR_N_CLK_EN, dispext_bit);
		dpxbar_clear32(dpxbar, FIFO_RD_N_CLK_EN, dispext_bit);
		dpxbar_clear32(dpxbar, OUT_N_CLK_EN, atc_bit);
		udelay(1);
		apple_dpxbar_check_gates(dpxbar, index, dispext_bit, atc_bit);
		dpxbar_set32(dpxbar, FIFO_WR_DPTX_CLK_EN, dispext_bit);
		dpxbar_set32(dpxbar, FIFO_RD_PCLK1_EN, dispext_bit);
		dpxbar_set32(dpxbar, OUT_PCLK1_EN, atc_bit);
		dpxbar_set32(dpxbar, CROSSBAR_ATC_EN, atc_bit);
		dpxbar_set32(dpxbar, CROSSBAR_DISPEXT_EN, dispext_bit);
		if (apple_dpxbar_cycle_slip(dpxbar, index)) {
			dpxbar_clear32(dpxbar, FIFO_RD_PCLK1_EN, dispext_bit);
			udelay(10);
			dpxbar_set32(dpxbar, FIFO_RD_PCLK1_EN, dispext_bit);
		}
		atc_en = readl(dpxbar->regs + CROSSBAR_ATC_EN);
		wr_stat = readl(dpxbar->regs + FIFO_WR_DPTX_CLK_EN_STAT);
		rd_stat = readl(dpxbar->regs + FIFO_RD_PCLK1_EN_STAT);
		out_stat = readl(dpxbar->regs + OUT_PCLK1_EN_STAT);
	}
	spin_unlock_irqrestore(&dpxbar->lock, flags);
	if (ret)
		return ret;

	dev_dbg(dpxbar->dev, "link up: ATC_EN=%08x STAT WR=%08x RD=%08x OUT=%08x\n",
		atc_en, wr_stat, rd_stat, out_stat);
	return 0;
}

static int apple_dpxbar_preselect(struct mux_control *mux, int state)
{
	struct apple_dpxbar *dpxbar;
	unsigned int index, mux_state;
	unsigned long flags;
	u32 mask, set;
	int ret = 0;

	if (!mux)
		return -EINVAL;
	dpxbar = apple_dpxbar_from_mux(mux, &index);
	if (!dpxbar)
		return -EOPNOTSUPP;
	if (state == MUX_IDLE_DISCONNECT)
		mux_state = 0;
	else if (state >= 0 && state < dpxbar->hw->n_ufp)
		mux_state = state;
	else
		return -EINVAL;

	switch (index) {
	case MUX_DPIN0:
		mask = CROSSBAR_MUX_CTRL_DPIN0_SELECT0 | CROSSBAR_MUX_CTRL_DPIN0_SELECT1;
		set = FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN0_SELECT0, mux_state) |
		      FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN0_SELECT1, mux_state);
		break;
	case MUX_DPIN1:
		mask = CROSSBAR_MUX_CTRL_DPIN1_SELECT0 | CROSSBAR_MUX_CTRL_DPIN1_SELECT1;
		set = FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN1_SELECT0, mux_state) |
		      FIELD_PREP(CROSSBAR_MUX_CTRL_DPIN1_SELECT1, mux_state);
		break;
	default:
		return -EOPNOTSUPP;
	}

	u32 reg_val = 0;
	unsigned int rpm_puts = 0;
	bool rpm_temp = false;

	guard(mutex)(&dpxbar->rpm_lock);
	if (dpxbar->removed)
		return state == MUX_IDLE_DISCONNECT ? 0 : -ENODEV;

	if (dpxbar->hw->runtime_pm) {
		if (state == MUX_IDLE_DISCONNECT) {
			bool active;

			spin_lock_irqsave(&dpxbar->lock, flags);
			active = test_bit(index, &dpxbar->rpm_preselect) ||
				 test_bit(index, &dpxbar->rpm_held);
			spin_unlock_irqrestore(&dpxbar->lock, flags);
			if (!active)
				return 0;
		}
		ret = pm_runtime_resume_and_get(dpxbar->dev);
		if (ret)
			return ret;
		rpm_temp = true;
	}

	spin_lock_irqsave(&dpxbar->lock, flags);
	/* a selected output already points at its source */
	if (dpxbar->selected_dispext[index] >= 0) {
		ret = -EBUSY;
	} else if (state >= 0) {
		for (unsigned int i = 0; i < MUX_MAX; i++) {
			if (i != index && dpxbar->selected_dispext[i] == state) {
				ret = -EBUSY;
				break;
			}
		}
	}
	if (!ret) {
		dpxbar_mask32(dpxbar, CROSSBAR_MUX_CTRL, mask, set);
		reg_val = readl(dpxbar->regs + CROSSBAR_MUX_CTRL);
		if (dpxbar->hw->runtime_pm) {
			if (state == MUX_IDLE_DISCONNECT) {
				if (test_and_clear_bit(index, &dpxbar->rpm_preselect))
					rpm_puts++;
			} else if (!test_and_set_bit(index, &dpxbar->rpm_preselect)) {
				pm_runtime_get_noresume(dpxbar->dev);
			}
		}
	}
	spin_unlock_irqrestore(&dpxbar->lock, flags);
	if (rpm_temp)
		rpm_puts++;
	while (rpm_puts--)
		pm_runtime_put(dpxbar->dev);
	if (ret)
		return ret;

	dev_dbg(dpxbar->dev, "%s: source preselected, MUX_CTRL=%08x\n",
		apple_dpxbar_names[index], reg_val);
	return 0;
}

static const struct mux_control_ops apple_dpxbar_ops = {
	.set = apple_dpxbar_set,
};

static const struct mux_control_ops apple_dpxbar_t602x_ops = {
	.set = apple_dpxbar_set_t602x,
};

/*
 * Select the DCP source for a USB4 DP IN before DCP probes AUX. Do not
 * enable any FIFO clock or ATC output here: full activation still waits for
 * DCP's SetLinkRate and the tunnel pixel clock. dispext0 works with the
 * reset selector value (0); any other source needs this explicit
 * preselection, or the firmware's AUX gets no answer (DEVICE_NOT_RESPONDING).
 *
 * A runtime-PM crossbar with the T6030 flow (T6041, T8132) routes the output
 * when it is selected and reports -EOPNOTSUPP here. One with the T602X flow
 * (T6020, T8122) is powered for the write: the ATC PHY keeps the domain on while it
 * is in a USB4/Thunderbolt mode, and selecting the output at link-up writes
 * the source again.
 */
static int apple_dpxbar_tunnel_select_source(struct mux_control *mux, int state)
{
	struct apple_dpxbar *xbar;
	unsigned long flags;
	unsigned int index;
	bool rpm = false;
	int ret = 0;

	if (!mux || mux->chip->ops != &apple_dpxbar_t602x_ops)
		return -EOPNOTSUPP;
	index = mux_control_get_index(mux);
	if (index != MUX_DPIN0 && index != MUX_DPIN1)
		return -EINVAL;
	if (state < -1 || state >= 9)
		return -EINVAL;

	xbar = mux_chip_priv(mux->chip);
	guard(mutex)(&xbar->rpm_lock);
	if (xbar->removed)
		return -ENODEV;
	if (xbar->hw->runtime_pm && !xbar->t6030_dpin) {
		ret = pm_runtime_resume_and_get(xbar->dev);
		if (ret)
			return ret;
		rpm = true;
	}
	spin_lock_irqsave(&xbar->lock, flags);
	if (xbar->removed) {
		ret = -ENODEV;
	} else if (xbar->selected_dispext[index] >= 0 &&
	    xbar->selected_dispext[index] != state) {
		ret = -EBUSY;
	} else if (xbar->hw->runtime_pm && !rpm && xbar->selected_dispext[index] < 0) {
		/* Its power domain may be off; the selection routes it anyway. */
		ret = -EOPNOTSUPP;
	} else {
		dpxbar_mask32(xbar, T602X_REG_030, t602x_mux_mask(index),
			      state < 0 ? 0 : t602x_mux_set(index, state));
	}
	spin_unlock_irqrestore(&xbar->lock, flags);
	if (rpm)
		pm_runtime_put(xbar->dev);
	if (!ret)
		dev_dbg(xbar->dev, "%s: tunnel source %d\n", apple_dpxbar_names[index], state);

	return ret;
}

/*
 * T8142 (also used by T6050) has four pixel clocks and five outputs.
 * Keep selection separate from clock activation: the PHY/DP IN owner supplies
 * its actual clock and coding before link_up(), after configuring that clock.
 * Only the four two-port external display sources are described here; AUX
 * sources use a different selector-to-clock-bit mapping.
 */
static const u8 t8142_dest_shift[T8142_MUX_MAX] = { 8, 0, 4, 12, 16 };
static const u8 t8142_select_shift[T8142_MUX_MAX] = { 8, 0, 4, 24, 0 };
static const u8 t8142_select_shift2[T8142_MUX_MAX] = { 20, 12, 16, 28, 4 };

/*
 * Wait up to 1 ms for @mask to clear in status word @reg. Where the hardware
 * only reports these bits (T6050), one still set is logged and the change
 * goes on; elsewhere the crossbar is taken as faulted.
 */
static int t8142_settle(struct apple_dpxbar *xbar, unsigned int reg, u32 mask,
			unsigned int index, const char *what)
{
	u32 value;
	int ret;

	ret = readl_poll_timeout_atomic(xbar->regs + reg, value, !(value & mask), 1, 1000);
	if (!ret)
		return 0;
	if (xbar->hw->status_log_only) {
		dev_warn_ratelimited(xbar->dev,
				     "output %u %s: status +%#x = %#x, %#x still set; going on\n",
				     index, what, reg, value, mask);
		return 0;
	}
	xbar->faulted = true;
	return ret;
}

static int t8142_route_disable(struct apple_dpxbar *xbar, unsigned int index,
			       int state, unsigned int pclk)
{
	u32 src = BIT(state);
	u32 dst = BIT(t8142_dest_shift[index]);
	u32 clock = pclk - 1;
	int ret;

	dpxbar_clear32(xbar, 0x3c, src);
	dpxbar_clear32(xbar, 0x00, src);
	dpxbar_clear32(xbar, 0x0c + 4 * clock, src);
	dpxbar_clear32(xbar, 0x24 + 4 * clock, dst);
	udelay(1);
	ret = t8142_settle(xbar, 0x800, src, index, "link down");
	if (!ret)
		ret = t8142_settle(xbar, 0x808 + 4 * clock, src, index, "link down");
	if (!ret)
		ret = t8142_settle(xbar, 0x81c + 4 * clock, dst, index, "link down");
	if (ret)
		return ret;
	dpxbar_clear32(xbar, 0x08, src);
	dpxbar_clear32(xbar, 0x20, 7 << (3 * state));
	dpxbar_clear32(xbar, 0x38, 7 << t8142_dest_shift[index]);
	dpxbar_set32(xbar, 0x04, src);
	dpxbar_set32(xbar, 0x1c, src);
	dpxbar_set32(xbar, 0x34, dst);
	return 0;
}

static int t8142_route_enable(struct apple_dpxbar *xbar, unsigned int index,
			      int state, unsigned int pclk, bool uhbr)
{
	u32 clock = pclk - 1;
	u32 select = 2 * clock + 1;
	u32 src = BIT(state);
	u32 dst = BIT(t8142_dest_shift[index]);
	int ret;

	dpxbar_clear32(xbar, 0x04, src);
	dpxbar_clear32(xbar, 0x1c, src);
	dpxbar_clear32(xbar, 0x34, dst);
	udelay(1);
	ret = t8142_settle(xbar, 0x804, src, index, "link up");
	if (!ret)
		ret = t8142_settle(xbar, 0x818, src, index, "link up");
	if (!ret)
		ret = t8142_settle(xbar, 0x82c, dst, index, "link up");
	if (ret)
		return ret;
	dpxbar_set32(xbar, 0x08, src);
	dpxbar_mask32(xbar, 0x20, 7 << (3 * state), select << (3 * state));
	dpxbar_mask32(xbar, 0x38, 7 << t8142_dest_shift[index],
		      select << t8142_dest_shift[index]);
	dpxbar_mask32(xbar, 0x48, BIT(clock), uhbr ? BIT(clock) : 0);
	dpxbar_set32(xbar, 0x00, src);
	dpxbar_set32(xbar, 0x0c + 4 * clock, src);
	dpxbar_set32(xbar, 0x24 + 4 * clock, dst);
	dpxbar_set32(xbar, 0x4c, dst);
	dpxbar_set32(xbar, 0x3c, src);
	return 0;
}

static int t8142_link_down(struct apple_dpxbar *xbar, unsigned int index)
{
	int ret;

	if (!xbar->enabled[index])
		return 0;
	ret = t8142_route_disable(xbar, index, xbar->selected_dispext[index],
				  xbar->pclk[index]);
	if (ret)
		return ret;
	xbar->enabled[index] = false;
	return 0;
}

static int t8142_link_up(struct apple_dpxbar *xbar, unsigned int index)
{
	int state = xbar->selected_dispext[index];
	int ret;

	if (state < 0)
		return -ENODEV;
	if (!xbar->pclk[index])
		return -EINVAL;
	if (xbar->enabled[index])
		return 0;

	/* The coding bit is shared by every output using this pixel clock. */
	for (unsigned int i = 0; i < T8142_MUX_MAX; i++) {
		if (i == index)
			continue;
		if (xbar->enabled[i] &&
		    xbar->pclk[i] == xbar->pclk[index] &&
		    xbar->uhbr[i] != xbar->uhbr[index])
			return -EBUSY;
		if (xbar->aux_active[i] &&
		    xbar->aux_pclk[i] == xbar->pclk[index] &&
		    xbar->uhbr[index])
			return -EBUSY;
	}

	ret = t8142_route_enable(xbar, index, state, xbar->pclk[index],
				 xbar->uhbr[index]);
	if (ret)
		return ret;
	xbar->enabled[index] = true;
	return 0;
}

static void apple_dpxbar_t8142_program_route(struct apple_dpxbar *xbar,
					     unsigned int index, int state)
{
	u32 mask = (0xfU << t8142_select_shift[index]) |
		   (0xfU << t8142_select_shift2[index]);
	u32 value = ((u32)state << t8142_select_shift[index]) |
		    ((u32)state << t8142_select_shift2[index]);

	dpxbar_mask32(xbar, index == 4 ? 0x40 : 0x44, mask, value);
}

static int apple_dpxbar_set_t8142(struct mux_control *mux, int state)
{
	struct apple_dpxbar *xbar = mux_chip_priv(mux->chip);
	unsigned int index = mux_control_get_index(mux);
	unsigned long flags;
	bool put_rpm, reacquired = false;
	int ret = 0;

	if (state != MUX_IDLE_DISCONNECT &&
	    (state < 0 || state >= 8 || (index == MUX_DPPHY && (state & 1))))
		return -EINVAL;

	guard(mutex)(&xbar->rpm_lock);
	if (xbar->removed)
		return state == MUX_IDLE_DISCONNECT ? 0 : -ENODEV;

	if (xbar->common_pd && state >= 0 &&
	    (!test_bit(index, &xbar->rpm_held) ||
	     test_bit(index, &xbar->sleep_rpm_released))) {
		ret = pm_runtime_resume_and_get(xbar->common_pd);
		if (ret < 0)
			return ret;
		set_bit(index, &xbar->rpm_held);
		reacquired = test_and_clear_bit(index, &xbar->sleep_rpm_released);
	}

	spin_lock_irqsave(&xbar->lock, flags);
	if (xbar->faulted) {
		ret = -EIO;
		goto out;
	}
	if (xbar->aux_active[index]) {
		if (state == MUX_IDLE_DISCONNECT) {
			xbar->pclk[index] = 0;
			xbar->selected_dispext[index] = state;
			goto out;
		}
		ret = -EBUSY;
		goto out;
	}
	if (state >= 0) {
		for (unsigned int i = 0; i < T8142_MUX_MAX; i++) {
			if (i != index &&
			    (xbar->selected_dispext[i] == state ||
			     (xbar->aux_active[i] &&
			      xbar->aux_clk_state[i] == state))) {
				ret = -EBUSY;
				goto out;
			}
		}
	}

	if (xbar->selected_dispext[index] == state && !reacquired)
		goto out;
	if (xbar->selected_dispext[index] >= 0) {
		ret = t8142_link_down(xbar, index);
		if (ret)
			goto out;
	}

	/* No implicit clock choice or activation when selecting a new source. */
	xbar->pclk[index] = 0;
	xbar->selected_dispext[index] = state;
	if (state >= 0)
		apple_dpxbar_t8142_program_route(xbar, index, state);
out:
	put_rpm = xbar->selected_dispext[index] < 0;
	spin_unlock_irqrestore(&xbar->lock, flags);
	if (xbar->common_pd && put_rpm) {
		bool sleep_released = test_and_clear_bit(index, &xbar->sleep_rpm_released);

		if (test_and_clear_bit(index, &xbar->rpm_held) && !sleep_released)
			pm_runtime_put_sync_suspend(xbar->common_pd);
	}
	return ret;
}

static const struct mux_control_ops apple_dpxbar_t8142_ops = {
	.set = apple_dpxbar_set_t8142,
};

/* Caller holds the mux selection throughout configuration and activation. */
static int apple_dpxbar_link_configure(struct mux_control *mux, unsigned int pclk, bool uhbr)
{
	struct apple_dpxbar *xbar;
	unsigned int index;
	unsigned long flags;
	int ret = 0;

	if (!mux || mux->chip->ops != &apple_dpxbar_t8142_ops)
		return -EOPNOTSUPP;
	if (pclk < 1 || pclk > 4)
		return -EINVAL;
	xbar = mux_chip_priv(mux->chip);
	index = mux_control_get_index(mux);
	spin_lock_irqsave(&xbar->lock, flags);
	if (xbar->removed)
		ret = -ENODEV;
	else if (xbar->faulted)
		ret = -EIO;
	else if (xbar->aux_active[index])
		ret = -EBUSY;
	else if (xbar->selected_dispext[index] < 0)
		ret = -ENODEV;
	else if (xbar->enabled[index])
		ret = -EBUSY;
	else {
		xbar->pclk[index] = pclk;
		xbar->uhbr[index] = uhbr;
	}
	spin_unlock_irqrestore(&xbar->lock, flags);
	return ret;
}

static int apple_dpxbar_t8142_link(struct mux_control *mux, bool up)
{
	struct apple_dpxbar *xbar = mux_chip_priv(mux->chip);
	unsigned int index = mux_control_get_index(mux);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&xbar->lock, flags);
	if (xbar->removed)
		ret = -ENODEV;
	else if (xbar->faulted)
		ret = -EIO;
	else if (xbar->aux_active[index])
		ret = -EBUSY;
	else if (xbar->selected_dispext[index] < 0)
		ret = -ENODEV;
	else if (up)
		ret = t8142_link_up(xbar, index);
	else
		ret = t8142_link_down(xbar, index);
	spin_unlock_irqrestore(&xbar->lock, flags);
	return ret;
}

static int t8142_pick_aux_clk_state(struct apple_dpxbar *xbar, unsigned int index)
{
	int s;
	unsigned int i;

	if (xbar->selected_dispext[index] >= 0)
		return xbar->selected_dispext[index];

	for (s = 0; s < 8; s += 2) {
		bool used = false;

		for (i = 0; i < T8142_MUX_MAX; i++) {
			if (xbar->selected_dispext[i] == s ||
			    (xbar->aux_active[i] && xbar->aux_clk_state[i] == s)) {
				used = true;
				break;
			}
		}
		if (!used)
			return s;
	}
	return -EBUSY;
}

static int t8142_pick_aux_pclk(struct apple_dpxbar *xbar, unsigned int index)
{
	unsigned int p, i;

	for (p = 1; p <= 4; p++) {
		bool conflict = false;

		for (i = 0; i < T8142_MUX_MAX; i++) {
			if (i != index && xbar->enabled[i] &&
			    xbar->pclk[i] == p && xbar->uhbr[i]) {
				conflict = true;
				break;
			}
		}
		if (!conflict)
			return p;
	}
	return -EBUSY;
}

int apple_dpxbar_aux_acquire(struct mux_control *mux, unsigned int aux_src)
{
	struct apple_dpxbar *xbar;
	unsigned int index, i;
	unsigned long flags;
	bool got_rpm = false;
	int clk_state = -1, pclk = 0;
	int ret = 0;

	if (!mux || mux->chip->ops != &apple_dpxbar_t8142_ops)
		return -EOPNOTSUPP;
	if (aux_src != APPLE_DPXBAR_SRC_AUX0 && aux_src != APPLE_DPXBAR_SRC_AUX1)
		return -EINVAL;

	xbar = mux_chip_priv(mux->chip);
	index = mux_control_get_index(mux);
	if (index >= T8142_MUX_MAX)
		return -EINVAL;

	guard(mutex)(&xbar->rpm_lock);
	if (xbar->removed)
		return -ENODEV;

	if (xbar->common_pd) {
		ret = pm_runtime_resume_and_get(xbar->common_pd);
		if (ret < 0)
			return ret;
		got_rpm = true;
	}

	spin_lock_irqsave(&xbar->lock, flags);
	if (xbar->faulted) {
		ret = -EIO;
	} else if (xbar->selected_dispext[index] >= 0 || xbar->enabled[index] ||
		   xbar->aux_active[index]) {
		ret = -EBUSY;
	} else {
		for (i = 0; i < T8142_MUX_MAX; i++) {
			if (xbar->aux_active[i] && xbar->aux_src[i] == aux_src) {
				ret = -EBUSY;
				break;
			}
		}
	}
	if (!ret) {
		clk_state = t8142_pick_aux_clk_state(xbar, index);
		if (clk_state < 0)
			ret = clk_state;
	}
	if (!ret) {
		pclk = t8142_pick_aux_pclk(xbar, index);
		if (pclk < 0)
			ret = pclk;
	}
	if (!ret) {
		int prev = xbar->selected_dispext[index];

		apple_dpxbar_t8142_program_route(xbar, index, aux_src);
		ret = t8142_route_enable(xbar, index, clk_state, pclk, false);
		if (ret) {
			if (!xbar->faulted && prev >= 0)
				apple_dpxbar_t8142_program_route(xbar, index, prev);
		} else {
			xbar->aux_active[index] = true;
			xbar->aux_src[index] = aux_src;
			xbar->aux_clk_state[index] = clk_state;
			xbar->aux_pclk[index] = pclk;
			if (got_rpm)
				set_bit(index, &xbar->aux_rpm_held);
		}
	}
	spin_unlock_irqrestore(&xbar->lock, flags);

	if (ret && got_rpm)
		pm_runtime_put_sync_suspend(xbar->common_pd);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_dpxbar_aux_acquire);

void apple_dpxbar_aux_release(struct mux_control *mux)
{
	struct apple_dpxbar *xbar;
	unsigned int index;
	unsigned long flags;
	bool put_rpm = false;

	if (!mux || mux->chip->ops != &apple_dpxbar_t8142_ops)
		return;

	xbar = mux_chip_priv(mux->chip);
	index = mux_control_get_index(mux);
	if (index >= T8142_MUX_MAX)
		return;

	guard(mutex)(&xbar->rpm_lock);
	spin_lock_irqsave(&xbar->lock, flags);
	if (xbar->aux_active[index]) {
		int prev = xbar->selected_dispext[index];

		if (!xbar->removed && !xbar->faulted) {
			t8142_route_disable(xbar, index,
					    xbar->aux_clk_state[index],
					    xbar->aux_pclk[index]);
			if (!xbar->faulted && prev >= 0)
				apple_dpxbar_t8142_program_route(xbar, index, prev);
		}
		xbar->aux_active[index] = false;
		xbar->aux_src[index] = 0;
		xbar->aux_clk_state[index] = -1;
		xbar->aux_pclk[index] = 0;
		put_rpm = test_and_clear_bit(index, &xbar->aux_rpm_held);
	}
	spin_unlock_irqrestore(&xbar->lock, flags);

	if (put_rpm && xbar->common_pd)
		pm_runtime_put_sync_suspend(xbar->common_pd);
}
EXPORT_SYMBOL_GPL(apple_dpxbar_aux_release);


static int apple_dpxbar_t602x_link_up(struct mux_control *mux)
{
	struct apple_dpxbar *xbar;
	unsigned int index;
	unsigned long flags;
	u32 dispext_bit, dispext_bit_en, atc_bit;
	int state, ret = 0;

	if (!mux || mux->chip->ops != &apple_dpxbar_t602x_ops)
		return -EINVAL;
	index = mux_control_get_index(mux);
	if (index >= MUX_MAX)
		return -EINVAL;
	atc_bit = t602x_atc_bit(index);
	xbar = mux_chip_priv(mux->chip);

	spin_lock_irqsave(&xbar->lock, flags);
	state = xbar->selected_dispext[index];
	if (xbar->removed || state < 0) {
		spin_unlock_irqrestore(&xbar->lock, flags);
		return -ENODEV;
	}
	dispext_bit = 1 << state;
	dispext_bit_en = 1 << (2 * state);

	dpxbar_clear32(xbar, T602X_FIFO_WR_N_CLK_EN, dispext_bit);
	dpxbar_clear32(xbar, T602X_REG_014, dispext_bit);
	dpxbar_clear32(xbar, T602X_FIFO_RD_PCLK2_EN, atc_bit);
	udelay(1);

	dpxbar_set32(xbar, T602X_FIFO_WR_UNK_EN, dispext_bit);
	if (index == MUX_DPIN1) {
		dpxbar_mask32(xbar, T602X_REG_018,
			       dispext_bit_en * 3, dispext_bit_en * 3);
		dpxbar_mask32(xbar, T602X_FIFO_RD_N_CLK_EN,
			       atc_bit * 3, atc_bit * 3);
	} else {
		dpxbar_set32(xbar, T602X_REG_018, dispext_bit_en);
	}
	/* set_t602x() already enabled this output's N clock. In particular,
	 * do not rewrite the low bits here: DPIN1 would clear DPIN0's clock.
	 */
	dpxbar_set32(xbar, T602X_FIFO_WR_DPTX_CLK_EN, dispext_bit);
	dpxbar_set32(xbar,
		     index == MUX_DPIN1 ? T602X_REG_010 : T602X_REG_00C,
		     dispext_bit);
	dpxbar_set32(xbar,
		     index == MUX_DPIN1 ? FIFO_RD_PCLK1_EN : T602X_REG_01C,
		     atc_bit);
	dpxbar_set32(xbar, T602X_REG_034, atc_bit);
	dpxbar_set32(xbar, CROSSBAR_ATC_EN, atc_bit);
	dpxbar_set32(xbar, CROSSBAR_DISPEXT_EN, dispext_bit);
	dpxbar_set32(xbar, T602X_FIFO_RD_UNK_EN, dispext_bit);
	spin_unlock_irqrestore(&xbar->lock, flags);

	dev_info(xbar->dev, "%s: crossbar link up (dispext=%d atc=0x%x)\n",
		 apple_dpxbar_names[index], state, atc_bit);
	return ret;
}

/* T6030: bring a selected output's connection up or down. */
static int apple_dpxbar_t6030_link_set(struct mux_control *mux, bool up)
{
	struct apple_dpxbar *xbar = mux_chip_priv(mux->chip);
	unsigned int index = mux_control_get_index(mux);
	unsigned long flags;
	int ret = 0;

	if (index >= MUX_MAX)
		return -EINVAL;
	spin_lock_irqsave(&xbar->lock, flags);
	if (xbar->removed || xbar->selected_dispext[index] < 0)
		ret = -ENODEV;
	else
		apple_dpxbar_t6030_link(xbar, index, up);
	spin_unlock_irqrestore(&xbar->lock, flags);
	return ret;
}

static int apple_dpxbar_link_up(struct mux_control *mux)
{
	if (mux && mux->chip->ops == &apple_dpxbar_t8142_ops)
		return apple_dpxbar_t8142_link(mux, true);

	if (!mux)
		return -EINVAL;
	if (mux->chip->ops == &apple_dpxbar_t602x_ops) {
		struct apple_dpxbar *xbar = mux_chip_priv(mux->chip);

		if (xbar->t6030_dpin)
			return apple_dpxbar_t6030_link_set(mux, true);
		return apple_dpxbar_t602x_link_up(mux);
	}
	return apple_dpxbar_t8103_link_up(mux);
}

static int apple_dpxbar_t602x_link_down(struct mux_control *mux)
{
	struct apple_dpxbar *xbar;
	unsigned int index;
	unsigned long flags;
	u32 dispext_bit, atc_bit;
	int state;

	if (!mux || mux->chip->ops != &apple_dpxbar_t602x_ops)
		return -EINVAL;
	index = mux_control_get_index(mux);
	if (index >= MUX_MAX)
		return -EINVAL;
	atc_bit = t602x_atc_bit(index);
	xbar = mux_chip_priv(mux->chip);

	spin_lock_irqsave(&xbar->lock, flags);
	state = xbar->selected_dispext[index];
	if (xbar->removed || state < 0) {
		spin_unlock_irqrestore(&xbar->lock, flags);
		return -ENODEV;
	}
	dispext_bit = 1 << state;
	dpxbar_set32(xbar, T602X_FIFO_WR_N_CLK_EN, dispext_bit);
	dpxbar_set32(xbar, T602X_REG_014, dispext_bit);
	dpxbar_set32(xbar, T602X_FIFO_RD_PCLK2_EN, atc_bit);
	spin_unlock_irqrestore(&xbar->lock, flags);

	dev_info(xbar->dev, "%s: crossbar link down (dispext=%d atc=0x%x)\n",
		 apple_dpxbar_names[index], state, atc_bit);
	return 0;
}

static int apple_dpxbar_link_down(struct mux_control *mux)
{
	if (mux && mux->chip->ops == &apple_dpxbar_t8142_ops)
		return apple_dpxbar_t8142_link(mux, false);

	if (!mux)
		return -EINVAL;
	if (mux->chip->ops == &apple_dpxbar_t602x_ops) {
		struct apple_dpxbar *xbar = mux_chip_priv(mux->chip);

		if (xbar->t6030_dpin)
			return apple_dpxbar_t6030_link_set(mux, false);
		return apple_dpxbar_t602x_link_down(mux);
	}
	return apple_dpxbar_t8103_link_down(mux);
}

/**
 * apple_dpxbar_clocks_on_link() - does an output run its clocks only with the link?
 * @mux: a display crossbar output
 *
 * On crossbars with the T6030 flow, selecting an output only routes it: its
 * clocks stay off until apple_dpxbar_link_up(), which the display processor's
 * user must call once the link is trained.
 *
 * Return: true for such an output, false otherwise (including %NULL).
 */
static bool apple_dpxbar_clocks_on_link(struct mux_control *mux)
{
	struct apple_dpxbar *xbar;

	if (!mux || mux->chip->ops != &apple_dpxbar_t602x_ops)
		return false;
	xbar = mux_chip_priv(mux->chip);
	return xbar->t6030_dpin;
}

/**
 * apple_dpxbar_idle_unselected() - is a never-selected output already idle?
 * @mux: a display crossbar output
 *
 * Crossbars that do not support preselect (the T8142 and T602X layouts,
 * including T6020, T8122, T6030, T6041, T6050, T8132 and T8142) write an
 * output's connection only when it is selected and skip disconnect register
 * writes for an unselected output, so an unselected output is idle already.
 * On T602X layouts, teardown still requests a tunnel source-selector reset via
 * apple_dpxbar_tunnel_select_source(mux, -1) when a nonzero source index was
 * set (returning -EOPNOTSUPP without writing on never-selected T6030-flow
 * runtime-PM outputs).
 *
 * Return: true for such an output, false otherwise (including %NULL).
 */
static bool apple_dpxbar_idle_unselected(struct mux_control *mux)
{
	if (!mux)
		return false;
	return mux->chip->ops == &apple_dpxbar_t8142_ops ||
	       mux->chip->ops == &apple_dpxbar_t602x_ops;
}

static void apple_dpxbar_domain_release(void *data)
{
	struct device *pd = data;

	pm_runtime_put_sync_suspend(pd);
	dev_pm_domain_detach(pd, true);
}

/*
 * Release any runtime-PM references still held for selected or preselected
 * outputs when the provider unbinds, before devm_pm_runtime_enable() disables
 * runtime PM. Any consumer handle still alive sees xbar->removed and becomes
 * a no-op on deselect instead of touching unmapped registers or PM state.
 */
static void apple_dpxbar_rpm_release(void *data)
{
	struct apple_dpxbar *xbar = data;
	unsigned long flags;
	unsigned int i, rpm_puts = 0;

	guard(mutex)(&xbar->rpm_lock);
	spin_lock_irqsave(&xbar->lock, flags);
	xbar->removed = true;
	for (i = 0; i < xbar->hw->n_mux; i++) {
		bool held = test_and_clear_bit(i, &xbar->rpm_held);
		bool preselected = test_and_clear_bit(i, &xbar->rpm_preselect);

		if (held || preselected) {
			if (xbar->t6030_dpin) {
				if (held && xbar->selected_dispext[i] >= 0)
					apple_dpxbar_t6030_link(xbar, i, false);
			} else if (xbar->hw->ops->set == apple_dpxbar_set) {
				apple_dpxbar_t8103_disconnect_locked(xbar, i, 0);
			} else if (held && xbar->selected_dispext[i] >= 0) {
				apple_dpxbar_t602x_disconnect_locked(xbar, i);
			}
		}
		if (held)
			rpm_puts++;
		if (preselected)
			rpm_puts++;
		xbar->selected_dispext[i] = MUX_IDLE_DISCONNECT;
		xbar->tunnel_link_up[i] = false;
	}
	spin_unlock_irqrestore(&xbar->lock, flags);

	while (rpm_puts--)
		pm_runtime_put_sync_suspend(xbar->dev);
}

static void apple_dpxbar_t8142_quiesce(void *data)
{
	struct apple_dpxbar *xbar = data;
	struct device *pd;
	unsigned long flags;
	unsigned int i, rpm_puts = 0;

	guard(mutex)(&xbar->rpm_lock);
	spin_lock_irqsave(&xbar->lock, flags);
	xbar->removed = true;
	for (i = 0; i < T8142_MUX_MAX; i++) {
		bool sleep_released;

		if (xbar->aux_active[i]) {
			if (!xbar->faulted)
				t8142_route_disable(xbar, i,
						    xbar->aux_clk_state[i],
						    xbar->aux_pclk[i]);
			xbar->aux_active[i] = false;
			xbar->aux_src[i] = 0;
			xbar->aux_clk_state[i] = -1;
			xbar->aux_pclk[i] = 0;
		}
		sleep_released = test_and_clear_bit(i, &xbar->sleep_rpm_released);
		if (test_and_clear_bit(i, &xbar->rpm_held) && !sleep_released)
			rpm_puts++;
		if (test_and_clear_bit(i, &xbar->aux_rpm_held))
			rpm_puts++;
		xbar->selected_dispext[i] = MUX_IDLE_DISCONNECT;
		xbar->enabled[i] = false;
	}
	pd = xbar->common_pd;
	spin_unlock_irqrestore(&xbar->lock, flags);

	if (pd) {
		while (rpm_puts--)
			pm_runtime_put_sync_suspend(pd);
	}
}

static void apple_dpxbar_common_domain_release(void *data)
{
	struct apple_dpxbar *xbar = data;
	struct device *pd;
	unsigned long flags;
	unsigned int i, rpm_puts = 0;

	guard(mutex)(&xbar->rpm_lock);
	spin_lock_irqsave(&xbar->lock, flags);
	xbar->removed = true;
	for (i = 0; i < T8142_MUX_MAX; i++) {
		bool sleep_released = test_and_clear_bit(i, &xbar->sleep_rpm_released);

		if (test_and_clear_bit(i, &xbar->rpm_held) && !sleep_released)
			rpm_puts++;
		if (test_and_clear_bit(i, &xbar->aux_rpm_held))
			rpm_puts++;
		xbar->selected_dispext[i] = MUX_IDLE_DISCONNECT;
		xbar->enabled[i] = false;
		xbar->aux_active[i] = false;
		xbar->aux_src[i] = 0;
		xbar->aux_clk_state[i] = -1;
		xbar->aux_pclk[i] = 0;
	}
	pd = xbar->common_pd;
	xbar->common_pd = NULL;
	spin_unlock_irqrestore(&xbar->lock, flags);

	if (pd) {
		while (rpm_puts--)
			pm_runtime_put_sync_suspend(pd);
		dev_pm_domain_detach(pd, true);
	}
}

static int apple_dpxbar_domains(struct device *dev, struct apple_dpxbar *xbar)
{
	struct device *pd;
	int ret;

	/*
	 * Single-domain trees (T8142) attach their ATC USB power domain
	 * directly to @dev via the platform bus. Manage @dev through common_pd
	 * so idle USB-C ports can power-gate their ATC domains; handoff-only
	 * trees with no power-domains leave dev->pm_domain unset.
	 */
	if (!of_property_present(dev->of_node, "power-domain-names")) {
		if (!dev->pm_domain)
			return 0;
		ret = devm_pm_runtime_set_active_enabled(dev);
		if (ret)
			return ret;
		xbar->common_pd = dev;
		return 0;
	}

	pd = dev_pm_domain_attach_by_name(dev, "usb-aon");
	if (IS_ERR_OR_NULL(pd))
		return pd ? PTR_ERR(pd) : -ENODEV;
	ret = pm_runtime_resume_and_get(pd);
	if (ret < 0) {
		dev_pm_domain_detach(pd, true);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, apple_dpxbar_domain_release, pd);
	if (ret)
		return ret;

	/*
	 * Hold the ATC common power domain only while an output is selected,
	 * so idle USB-C/Thunderbolt ports can power-gate their ATC common rail.
	 */
	pd = dev_pm_domain_attach_by_name(dev, "common");
	if (IS_ERR_OR_NULL(pd))
		return pd ? PTR_ERR(pd) : -ENODEV;
	xbar->common_pd = pd;
	return devm_add_action_or_reset(dev, apple_dpxbar_common_domain_release, xbar);
}

static const struct apple_dpxbar_hw apple_dpxbar_hw_t6020;
static const struct apple_dpxbar_hw apple_dpxbar_hw_t8140;

/*
 * Older trees describe the T8140 crossbar with only its T6020 fallback.
 * Its sibling external display controller has one mux control, wired to
 * this crossbar's physical output. Check that connection once at probe.
 */
static bool apple_dpxbar_legacy_t8140(const struct device_node *np)
{
	struct device_node *parent __free(device_node) = of_get_parent(np);
	struct device_node *dcpext __free(device_node) =
		of_get_compatible_child(parent, "apple,t8140-dcpext");
	struct of_phandle_args mux;
	bool match;

	if (!dcpext || of_parse_phandle_with_args(dcpext, "mux-controls",
						  "#mux-control-cells", 0, &mux))
		return false;

	match = mux.np == np && mux.args_count == 1 && mux.args[0] == MUX_DPPHY;
	of_node_put(mux.np);

	return match;
}

static resource_size_t apple_dpxbar_min_resource_size(const struct apple_dpxbar_hw *hw)
{
	if (hw->ops == &apple_dpxbar_t8142_ops)
		return 0x830;
	if (hw->ops == &apple_dpxbar_ops)
		return hw->no_tunable ? OUT_N_CLK_EN_STAT + sizeof(u32)
				      : UNK_TUNABLE + sizeof(u32);
	return T602X_REG_81C_STAT + sizeof(u32);
}

static int apple_dpxbar_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mux_chip *mux_chip;
	struct apple_dpxbar *dpxbar;
	const struct apple_dpxbar_hw *hw;
	struct resource *res;
	int ret;

	hw = of_device_get_match_data(dev);
	if (!hw)
		return -EINVAL;
	if (hw == &apple_dpxbar_hw_t6020 && apple_dpxbar_legacy_t8140(dev->of_node))
		hw = &apple_dpxbar_hw_t8140;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < apple_dpxbar_min_resource_size(hw))
		return -EINVAL;
	mux_chip = devm_mux_chip_alloc(dev, hw->n_mux, sizeof(*dpxbar));
	if (IS_ERR(mux_chip))
		return PTR_ERR(mux_chip);

	dpxbar = mux_chip_priv(mux_chip);
	dpxbar->hw = hw;
	mux_chip->ops = hw->ops;
	mutex_init(&dpxbar->rpm_lock);
	spin_lock_init(&dpxbar->lock);

	dpxbar->dev = dev;
	dpxbar->chip = mux_chip;
	if (hw->ops == &apple_dpxbar_t8142_ops) {
		ret = apple_dpxbar_domains(dev, dpxbar);
		if (ret)
			return dev_err_probe(dev, ret, "cannot power crossbar controls\n");
	}
	dpxbar->t6030_dpin = hw->t6030_flow;
	dpxbar->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(dpxbar->regs))
		return PTR_ERR(dpxbar->regs);
	platform_set_drvdata(pdev, dpxbar);
	if (hw->runtime_pm) {
		ret = devm_pm_runtime_enable(dev);
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(dev, apple_dpxbar_rpm_release, dpxbar);
		if (ret)
			return ret;
	} else if (hw->ops == &apple_dpxbar_t8142_ops) {
		/*
		 * Register after ioremap and before mux registration so unbind
		 * quiesces active AUX clocks before iounmap and common_pd detach,
		 * including on older trees without power-domain-names.
		 */
		ret = devm_add_action_or_reset(dev, apple_dpxbar_t8142_quiesce, dpxbar);
		if (ret)
			return ret;
	}

	if (hw->ops == &apple_dpxbar_ops && !hw->no_tunable &&
	    !of_device_is_compatible(dev->of_node, "apple,t6020-display-crossbar")) {
		if (hw->runtime_pm) {
			ret = pm_runtime_resume_and_get(dev);
			if (ret)
				return ret;
		} else {
			readl(dpxbar->regs + UNK_TUNABLE);
			writel(hw->tunable, dpxbar->regs + UNK_TUNABLE);
			readl(dpxbar->regs + UNK_TUNABLE);
		}
	}

	for (unsigned int i = 0; i < hw->n_mux; ++i) {
		mux_chip->mux[i].states = hw->n_ufp;
		mux_chip->mux[i].idle_state = MUX_IDLE_DISCONNECT;
		dpxbar->selected_dispext[i] = -1;
		dpxbar->aux_clk_state[i] = -1;
	}

	ret = devm_mux_chip_register(dev, mux_chip);
	mutex_lock(&dpxbar->rpm_lock);
	dpxbar->probed = true;
	mutex_unlock(&dpxbar->rpm_lock);
	if (hw->runtime_pm && hw->ops == &apple_dpxbar_ops && !hw->no_tunable &&
	    !of_device_is_compatible(dev->of_node, "apple,t6020-display-crossbar"))
		pm_runtime_put(dev);
	if (ret < 0)
		return ret;

	return 0;
}

/*
 * A T6030 crossbar loses its registers when its power domain goes down in
 * system sleep, but its routes stay selected: a DCP selects a fixed route
 * once at probe, and the mux core skips a select of the state it already
 * holds. Rewrite every selected route on resume.
 *
 * The link clocks are not turned back on here. The PHY's link stays stopped
 * until the DCP configures it again, and the clocks have to follow the PHY.
 * If the enables did not survive, record the link as down, so the DCP's next
 * apple_dpxbar_link_up() turns them on again.
 */
/*
 * On T8142/T6050, a fixed output such as HDMI holds common_pd from probe.
 * Release common_pd for firmware deep sleep so the ATC common rail powers
 * down before the sleep commit, and re-acquire it and rewrite the selected
 * routes on resume.
 */
static bool apple_dpxbar_suspend_via_firmware(void)
{
	KUNIT_STATIC_STUB_REDIRECT(apple_dpxbar_suspend_via_firmware);
	return pm_suspend_via_firmware();
}

static int apple_dpxbar_suspend(struct device *dev)
{
	struct apple_dpxbar *xbar = dev_get_drvdata(dev);
	unsigned long released = 0, disabled = 0, flags;
	unsigned int i;
	int ret = 0;

	if (!xbar || xbar->hw->ops != &apple_dpxbar_t8142_ops ||
	    !apple_dpxbar_suspend_via_firmware())
		return 0;

	guard(mutex)(&xbar->rpm_lock);
	spin_lock_irqsave(&xbar->lock, flags);
	for (i = 0; i < T8142_MUX_MAX; i++) {
		if (xbar->aux_active[i] || test_bit(i, &xbar->aux_rpm_held)) {
			spin_unlock_irqrestore(&xbar->lock, flags);
			return -EBUSY;
		}
	}
	if (!xbar->common_pd) {
		spin_unlock_irqrestore(&xbar->lock, flags);
		return 0;
	}
	for (i = 0; i < T8142_MUX_MAX; i++) {
		if (!test_bit(i, &xbar->rpm_held) ||
		    test_bit(i, &xbar->sleep_rpm_released))
			continue;
		if (xbar->enabled[i]) {
			ret = t8142_link_down(xbar, i);
			if (ret)
				break;
			set_bit(i, &disabled);
		}
		set_bit(i, &released);
	}
	if (ret) {
		if (!xbar->faulted) {
			for_each_set_bit(i, &disabled, T8142_MUX_MAX)
				t8142_link_up(xbar, i);
		}
		spin_unlock_irqrestore(&xbar->lock, flags);
		return ret;
	}
	spin_unlock_irqrestore(&xbar->lock, flags);

	for_each_set_bit(i, &released, T8142_MUX_MAX) {
		ret = pm_runtime_put_sync_suspend(xbar->common_pd);
		if (ret < 0) {
			pm_runtime_get_noresume(xbar->common_pd);
			break;
		}
		set_bit(i, &xbar->sleep_rpm_released);
	}
	if (ret < 0) {
		bool pd_restored = true;

		for_each_set_bit(i, &xbar->sleep_rpm_released, T8142_MUX_MAX) {
			if (pm_runtime_resume_and_get(xbar->common_pd) < 0)
				pd_restored = false;
			else
				clear_bit(i, &xbar->sleep_rpm_released);
		}
		if (pd_restored) {
			spin_lock_irqsave(&xbar->lock, flags);
			for_each_set_bit(i, &released, T8142_MUX_MAX) {
				int state = xbar->selected_dispext[i];

				if (state >= 0)
					apple_dpxbar_t8142_program_route(xbar, i, state);
			}
			for_each_set_bit(i, &disabled, T8142_MUX_MAX)
				t8142_link_up(xbar, i);
			spin_unlock_irqrestore(&xbar->lock, flags);
		}
		return ret;
	}
	return 0;
}

/*
 * A T8142-layout output that kept its common_pd reference through the sleep:
 * an s2idle, or a deep sleep the suspend did not release it for. genpd still
 * powers common_pd off for the sleep once every device in it is suspended,
 * unless the domain is kept on, and the block then comes back with its route
 * select and link enables at their reset values. The mux core still holds the
 * selection, so it never selects the output again, and a link still recorded
 * up makes apple_dpxbar_link_configure() and apple_dpxbar_link_up() return at
 * once: the DCP's next link has no path through the crossbar.
 *
 * Read each selected output back. If the route select or any enable its link
 * up set is gone, take the link down with its recorded clock, so no gate of
 * that clock is left behind, and rewrite the route select: the DCP's next
 * link configuration and link-up then set it up again in full. A block that
 * kept its state is left alone.
 *
 * This runs in the early resume phase: genpd has powered the domain back on
 * in the noirq phase, and no consumer has resumed yet to configure a link.
 */
static int apple_dpxbar_t8142_check_routes(struct apple_dpxbar *xbar)
{
	int states[T8142_MUX_MAX];
	unsigned long restored = 0, flags;
	unsigned int i;
	int ret = 0;

	guard(mutex)(&xbar->rpm_lock);
	spin_lock_irqsave(&xbar->lock, flags);
	for (i = 0; i < T8142_MUX_MAX; i++) {
		int state = xbar->selected_dispext[i];
		u32 mask, route, src, dst, clock;
		bool route_lost, link_lost = false;

		/*
		 * Without the reference the domain may be off: nothing to read.
		 * An output the suspend released its reference for is restored
		 * in full by apple_dpxbar_resume().
		 */
		if (xbar->faulted || state < 0 || !test_bit(i, &xbar->rpm_held) ||
		    test_bit(i, &xbar->sleep_rpm_released))
			continue;
		mask = (0xfU << t8142_select_shift[i]) |
		       (0xfU << t8142_select_shift2[i]);
		route = ((u32)state << t8142_select_shift[i]) |
			((u32)state << t8142_select_shift2[i]);
		route_lost = (readl(xbar->regs + (i == 4 ? 0x40 : 0x44)) & mask) != route;
		if (xbar->enabled[i]) {
			/* The enables t8142_link_up() sets, the clock's own included. */
			src = BIT(state);
			dst = BIT(t8142_dest_shift[i]);
			clock = xbar->pclk[i] - 1;
			link_lost = !(readl(xbar->regs + 0x00) & src) ||
				    !(readl(xbar->regs + 0x08) & src) ||
				    !(readl(xbar->regs + 0x0c + 4 * clock) & src) ||
				    !(readl(xbar->regs + 0x24 + 4 * clock) & dst) ||
				    !(readl(xbar->regs + 0x4c) & dst) ||
				    !(readl(xbar->regs + 0x3c) & src);
		}
		if (!route_lost && !link_lost)
			continue;
		ret = t8142_link_down(xbar, i);
		if (ret)
			break;
		apple_dpxbar_t8142_program_route(xbar, i, state);
		states[i] = state;
		set_bit(i, &restored);
	}
	spin_unlock_irqrestore(&xbar->lock, flags);

	if (ret)
		dev_err(xbar->dev, "output %u: link down after power loss failed: %d\n",
			i, ret);
	for_each_set_bit(i, &restored, T8142_MUX_MAX)
		dev_info(xbar->dev, "output %u: route %d restored after power loss, link waits for the DCP\n",
			 i, states[i]);
	return ret;
}

static int apple_dpxbar_resume_early(struct device *dev)
{
	struct apple_dpxbar *xbar = dev_get_drvdata(dev);

	if (!xbar || xbar->hw->ops != &apple_dpxbar_t8142_ops || !xbar->common_pd)
		return 0;
	return apple_dpxbar_t8142_check_routes(xbar);
}

static bool apple_dpxbar_resume_via_firmware(void)
{
	KUNIT_STATIC_STUB_REDIRECT(apple_dpxbar_resume_via_firmware);
	return pm_resume_via_firmware();
}

static bool apple_dpxbar_hibernate_restored_cold(void)
{
	KUNIT_STATIC_STUB_REDIRECT(apple_dpxbar_hibernate_restored_cold);
	/*
	 * Narrowing -ENODATA (missing loading-kernel record) to bool
	 * intentionally fails safe as cold.
	 */
	return pm_hibernate_restored_cold();
}

static int apple_dpxbar_resume_common(struct device *dev, bool power_lost)
{
	struct apple_dpxbar *xbar = dev_get_drvdata(dev);
	unsigned long restored = 0, flags;
	unsigned int i;

	if (!xbar)
		return 0;

	/* As at probe, then each output's route and clocks as its last selection set them. */
	if (xbar->hw->restore_after_fw_sleep && power_lost) {
		int saved[MUX_MAX];
		bool any_selected = false;
		bool rpm_got = false;
		int ret = 0;

		mutex_lock(&xbar->rpm_lock);
		if (xbar->removed) {
			mutex_unlock(&xbar->rpm_lock);
			return 0;
		}
		spin_lock_irqsave(&xbar->lock, flags);
		for (i = 0; i < MUX_MAX; i++) {
			saved[i] = xbar->selected_dispext[i];
			if (saved[i] >= 0)
				any_selected = true;
		}
		spin_unlock_irqrestore(&xbar->lock, flags);

		if (any_selected || !xbar->hw->runtime_pm) {
			if (xbar->hw->runtime_pm) {
				ret = pm_runtime_resume_and_get(dev);
				if (ret) {
					mutex_unlock(&xbar->rpm_lock);
					return ret;
				}
				rpm_got = true;
			}
			if (!xbar->hw->no_tunable) {
				spin_lock_irqsave(&xbar->lock, flags);
				writel(xbar->hw->tunable, xbar->regs + UNK_TUNABLE);
				spin_unlock_irqrestore(&xbar->lock, flags);
			}
		}
		mutex_unlock(&xbar->rpm_lock);

		for (i = 0; i < MUX_MAX; i++) {
			if (saved[i] < 0)
				continue;
			ret = apple_dpxbar_set(&xbar->chip->mux[i], saved[i]);
			if (ret)
				break;
		}
		if (rpm_got)
			pm_runtime_put(dev);
		if (ret)
			return ret;
	}

	if (xbar->hw->ops == &apple_dpxbar_t8142_ops && xbar->common_pd) {
		unsigned long to_restore;
		int ret = 0;

		guard(mutex)(&xbar->rpm_lock);
		if (xbar->removed)
			return 0;
		to_restore = xbar->sleep_rpm_released;
		if (!to_restore)
			return 0;

		for_each_set_bit(i, &to_restore, T8142_MUX_MAX) {
			ret = pm_runtime_resume_and_get(xbar->common_pd);
			if (ret < 0)
				return ret;
			clear_bit(i, &xbar->sleep_rpm_released);
		}

		spin_lock_irqsave(&xbar->lock, flags);
		for_each_set_bit(i, &to_restore, T8142_MUX_MAX) {
			int state = xbar->selected_dispext[i];

			if (state >= 0)
				apple_dpxbar_t8142_program_route(xbar, i, state);
		}
		spin_unlock_irqrestore(&xbar->lock, flags);
		return 0;
	}

	if (!xbar->t6030_dpin)
		return 0;

	spin_lock_irqsave(&xbar->lock, flags);
	if (xbar->removed) {
		spin_unlock_irqrestore(&xbar->lock, flags);
		return 0;
	}
	for (i = 0; i < MUX_MAX; i++) {
		int state = xbar->selected_dispext[i];
		u32 shift = apple_dpxbar_t6030_shift(i);
		u32 mask = (0xfU << shift) | (0xfU << (shift + 12));
		u32 route = (state << shift) | (state << (shift + 12));
		/* Where apple_dpxbar_t6030_link() set the ATC enable of this output. */
		u32 atc_enable_reg = xbar->hw->t604x_dpin_atc && i != MUX_DPPHY ?
				     T604X_ATC_ENABLE : T602X_ATC_ENABLE;

		if (state < 0)
			continue;
		if ((readl(xbar->regs + T602X_MUX_SELECT) & mask) != route) {
			dpxbar_mask32(xbar, T602X_MUX_SELECT, mask, route);
			restored |= BIT(i);
		}
		if (xbar->tunnel_link_up[i] &&
		    (!(readl(xbar->regs + atc_enable_reg) & BIT(shift)) ||
		     !(readl(xbar->regs + T602X_DISPEXT_ENABLE) & BIT(state)))) {
			xbar->tunnel_link_up[i] = false;
			restored |= BIT(i);
		}
	}
	spin_unlock_irqrestore(&xbar->lock, flags);

	for_each_set_bit(i, &restored, MUX_MAX)
		dev_info(dev, "%s: route %d restored after power loss, link waits for the DCP\n",
			 apple_dpxbar_names[i], xbar->selected_dispext[i]);
	return 0;
}

static int apple_dpxbar_resume(struct device *dev)
{
	return apple_dpxbar_resume_common(dev, apple_dpxbar_resume_via_firmware());
}

static int apple_dpxbar_restore(struct device *dev)
{
	return apple_dpxbar_resume_common(dev, apple_dpxbar_hibernate_restored_cold());
}

static int apple_dpxbar_runtime_resume(struct device *dev)
{
	struct apple_dpxbar *dpxbar = dev_get_drvdata(dev);
	unsigned long flags;

	if (!dpxbar || !dpxbar->hw->runtime_pm || dpxbar->hw->ops != &apple_dpxbar_ops ||
	    dpxbar->hw->no_tunable)
		return 0;

	spin_lock_irqsave(&dpxbar->lock, flags);
	if (!dpxbar->removed) {
		readl(dpxbar->regs + UNK_TUNABLE);
		writel(dpxbar->hw->tunable, dpxbar->regs + UNK_TUNABLE);
		readl(dpxbar->regs + UNK_TUNABLE);
	}
	spin_unlock_irqrestore(&dpxbar->lock, flags);
	return 0;
}

static const struct dev_pm_ops apple_dpxbar_pm_ops = {
	.suspend = pm_sleep_ptr(apple_dpxbar_suspend),
	.resume = pm_sleep_ptr(apple_dpxbar_resume),
	.freeze = pm_sleep_ptr(apple_dpxbar_suspend),
	.thaw = pm_sleep_ptr(apple_dpxbar_resume),
	.poweroff = pm_sleep_ptr(apple_dpxbar_suspend),
	.restore = pm_sleep_ptr(apple_dpxbar_restore),
	LATE_SYSTEM_SLEEP_PM_OPS(NULL, apple_dpxbar_resume_early)
	RUNTIME_PM_OPS(NULL, apple_dpxbar_runtime_resume, NULL)
};

static const struct apple_dpxbar_hw apple_dpxbar_hw_t8103 = {
	.n_mux = MUX_MAX,
	.n_ufp = 2,
	.tunable = 0,
	.ops = &apple_dpxbar_ops,
	.runtime_pm = true,
};

static const struct apple_dpxbar_hw apple_dpxbar_hw_t8112 = {
	.n_mux = MUX_MAX,
	.n_ufp = 4,
	.tunable = 4278196325,
	.ops = &apple_dpxbar_ops,
	.runtime_pm = true,
};

static const struct apple_dpxbar_hw apple_dpxbar_hw_t6000 = {
	.n_mux = MUX_MAX,
	.n_ufp = 9,
	.tunable = 5,
	.ops = &apple_dpxbar_ops,
	.dpin_no_cycle_slip = true,
	.runtime_pm = true,
	.restore_after_fw_sleep = true,
};

/*
 * T6020/T6021/T6022 (M2 Pro/Max/Ultra): the crossbar sits in its ATC's USB
 * power domain, which can switch off at runtime where the board does not keep
 * ps_atcN_common on. Hold it only while an output is selected; probe touches
 * no register.
 */
static const struct apple_dpxbar_hw apple_dpxbar_hw_t6020 = {
	.n_mux = MUX_MAX,
	.n_ufp = 9,
	.ops = &apple_dpxbar_t602x_ops,
	.runtime_pm = true,
};

/*
 * T8122 (M3): uses the T602X register map and clock sequence, while letting
 * the ATC USB power domain switch off at runtime when no output is selected;
 * probe touches no register.
 */
static const struct apple_dpxbar_hw apple_dpxbar_hw_t8122 = {
	.n_mux = MUX_MAX,
	.n_ufp = 9,
	.ops = &apple_dpxbar_t602x_ops,
	.runtime_pm = true,
};

/*
 * T6030 (M3 Pro): one crossbar per ATC, using the T602X register map and
 * T6030 clock-on-link flow, while letting the ATC USB power domain switch
 * off at runtime when no output is selected; probe touches no register.
 */
static const struct apple_dpxbar_hw apple_dpxbar_hw_t6030 = {
	.n_mux = MUX_MAX,
	.n_ufp = 9,
	.ops = &apple_dpxbar_t602x_ops,
	.t6030_flow = true,
	.no_tunable = true,
	.runtime_pm = true,
};

/*
 * T6040/T6041 (M4 Pro/Max): one crossbar per ATC (ADT atcN-dpxbar,
 * "atc-dpxbar,t604x"), 0x4000 bytes, no tunable. The block uses the T6030
 * compact register map and flow: the status mirrors at 0x804/0x810/0x81c
 * follow 0x004/0x014/0x024 and 0x808/0x818 follow 0x00c/0x020, as on T6030.
 * The ADT lists nine UFP endpoints (dispext0-3, scodec0 and the DP IN ports).
 * The ATC USB domain switches off at runtime, so it is only held while an
 * output is selected; probe touches no register.
 */
static const struct apple_dpxbar_hw apple_dpxbar_hw_t6041 = {
	.n_mux = MUX_MAX,
	.n_ufp = 9,
	.ops = &apple_dpxbar_t602x_ops,
	.t6030_flow = true,
	.no_tunable = true,
	.t604x_dpin_atc = true,
	.runtime_pm = true,
};

/*
 * T8132 (M4): one crossbar per ATC, 0x4000 bytes in the ATC core window,
 * the T602X map and T6030 flow. There is no tunable and no cycle-slip
 * workaround.
 * UFP mux selectors are (endpoint << 1) | port: dcpext0 is 2, dcpext1 is 4.
 * The ATC USB domain switches off at runtime, so it is only held while an
 * output is selected; probe touches no register.
 */
static const struct apple_dpxbar_hw apple_dpxbar_hw_t8132 = {
	.n_mux = MUX_MAX,
	.n_ufp = 9,
	.ops = &apple_dpxbar_t602x_ops,
	.t6030_flow = true,
	.no_tunable = true,
	.runtime_pm = true,
};

static const struct apple_dpxbar_hw apple_dpxbar_hw_t8140 = {
	.n_mux = MUX_MAX,
	.n_ufp = 9,
	.ops = &apple_dpxbar_t602x_ops,
	.dpphy_legacy_gates = true,
};

static const struct apple_dpxbar_hw apple_dpxbar_hw_t8142 = {
	.n_mux = T8142_MUX_MAX,
	.n_ufp = 8,
	.ops = &apple_dpxbar_t8142_ops,
};

/* T6050: the T8142 layout; a status that stays busy is logged after settling. */
static const struct apple_dpxbar_hw apple_dpxbar_hw_t6050 = {
	.n_mux = T8142_MUX_MAX,
	.n_ufp = 8,
	.ops = &apple_dpxbar_t8142_ops,
	.status_log_only = true,
};

static const struct of_device_id apple_dpxbar_ids[] = {
	{ .compatible = "apple,t6050-display-crossbar", .data = &apple_dpxbar_hw_t6050 },
	{ .compatible = "apple,t8142-display-crossbar", .data = &apple_dpxbar_hw_t8142 },
	{
		.compatible = "apple,t8103-display-crossbar",
		.data = &apple_dpxbar_hw_t8103,
	},
	{
		.compatible = "apple,t8112-display-crossbar",
		.data = &apple_dpxbar_hw_t8112,
	},
	{
		.compatible = "apple,t6000-display-crossbar",
		.data = &apple_dpxbar_hw_t6000,
	},
	{
		.compatible = "apple,t8122-display-crossbar",
		.data = &apple_dpxbar_hw_t8122,
	},
	{
		.compatible = "apple,t6030-display-crossbar",
		.data = &apple_dpxbar_hw_t6030,
	},
	{
		.compatible = "apple,t6031-display-crossbar",
		.data = &apple_dpxbar_hw_t8122,
	},
	{
		.compatible = "apple,t8140-display-crossbar",
		.data = &apple_dpxbar_hw_t8140,
	},
	{
		.compatible = "apple,t6020-display-crossbar",
		.data = &apple_dpxbar_hw_t6020,
	},
	{
		.compatible = "apple,t6041-display-crossbar",
		.data = &apple_dpxbar_hw_t6041,
	},
	{
		.compatible = "apple,t8132-display-crossbar",
		.data = &apple_dpxbar_hw_t8132,
	},
	{}
};
MODULE_DEVICE_TABLE(of, apple_dpxbar_ids);

static struct platform_driver apple_dpxbar_driver = {
	.driver = {
		.name = "apple-display-crossbar",
		.of_match_table	= apple_dpxbar_ids,
		.pm = pm_ptr(&apple_dpxbar_pm_ops),
	},
	.probe = apple_dpxbar_probe,
};

static const struct apple_dpxbar_ops apple_dpxbar_provider_ops = {
	.link_configure = apple_dpxbar_link_configure,
	.link_up = apple_dpxbar_link_up,
	.link_down = apple_dpxbar_link_down,
	.clocks_on_link = apple_dpxbar_clocks_on_link,
	.idle_unselected = apple_dpxbar_idle_unselected,
	.tunnel_select_source = apple_dpxbar_tunnel_select_source,
	.preselect = apple_dpxbar_preselect,
};

static int __init apple_dpxbar_init(void)
{
	int ret;

	ret = apple_dpxbar_register_ops(&apple_dpxbar_provider_ops);
	if (ret)
		return ret;
	ret = platform_driver_register(&apple_dpxbar_driver);
	if (ret)
		apple_dpxbar_unregister_ops(&apple_dpxbar_provider_ops);
	return ret;
}
module_init(apple_dpxbar_init);

static void __exit apple_dpxbar_exit(void)
{
	apple_dpxbar_unregister_ops(&apple_dpxbar_provider_ops);
	platform_driver_unregister(&apple_dpxbar_driver);
}
module_exit(apple_dpxbar_exit);

MODULE_DESCRIPTION("Apple Silicon display crossbar multiplexer driver");
MODULE_AUTHOR("Sven Peter <sven@svenpeter.dev>");
MODULE_LICENSE("GPL v2");

#if IS_ENABLED(CONFIG_MUX_APPLE_DPXBAR_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>

struct apple_dpxbar_pm_test_flags {
	bool fw_suspend;
	bool fw_resume;
	bool cold_restore;
};

static bool apple_dpxbar_test_suspend_via_firmware(void)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_dpxbar_pm_test_flags *flags = test->priv;

	return flags->fw_suspend;
}

static bool apple_dpxbar_test_resume_via_firmware(void)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_dpxbar_pm_test_flags *flags = test->priv;

	return flags->fw_resume;
}

static bool apple_dpxbar_test_hibernate_restored_cold(void)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_dpxbar_pm_test_flags *flags = test->priv;

	return flags->cold_restore;
}

static void apple_dpxbar_test_rpm_cleanup(void *data)
{
	struct device *dev = data;

	pm_runtime_put_noidle(dev);
	pm_runtime_disable(dev);
}

static struct apple_dpxbar *apple_dpxbar_test_alloc(struct kunit *test,
						    const char *name,
						    const struct apple_dpxbar_hw *hw,
						    void **regs_out)
{
	struct device *dev;
	struct mux_chip *chip;
	struct apple_dpxbar *xbar;
	void *regs;

	dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	chip = devm_mux_chip_alloc(dev, hw->n_mux, sizeof(*xbar));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, chip);

	regs = kunit_kzalloc(test, 0x1000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	xbar = mux_chip_priv(chip);
	xbar->dev = dev;
	xbar->chip = chip;
	xbar->hw = hw;
	xbar->regs = (void __iomem *)regs;
	xbar->probed = true;
	chip->ops = hw->ops;
	mutex_init(&xbar->rpm_lock);
	spin_lock_init(&xbar->lock);
	for (unsigned int i = 0; i < hw->n_mux; i++) {
		xbar->selected_dispext[i] = -1;
		xbar->aux_clk_state[i] = -1;
	}

	dev_set_drvdata(dev, xbar);
	if (hw->runtime_pm) {
		pm_runtime_enable(dev);
		pm_runtime_set_active(dev);
		pm_runtime_get_noresume(dev);
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test,
							  apple_dpxbar_test_rpm_cleanup,
							  dev),
				0);
	}

	*regs_out = regs;
	return xbar;
}

static void apple_dpxbar_hibernation_restore_test(struct kunit *test)
{
	struct apple_dpxbar_pm_test_flags flags = {};
	struct apple_dpxbar *xbar;
	void *regs;
	const u32 expected_mux = FIELD_PREP(CROSSBAR_MUX_CTRL_DPPHY_SELECT0, 2) |
				 FIELD_PREP(CROSSBAR_MUX_CTRL_DPPHY_SELECT1, 2);

	test->priv = &flags;
	kunit_activate_static_stub(test, apple_dpxbar_resume_via_firmware,
				   apple_dpxbar_test_resume_via_firmware);
	kunit_activate_static_stub(test, apple_dpxbar_hibernate_restored_cold,
				   apple_dpxbar_test_hibernate_restored_cold);

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t6000",
				       &apple_dpxbar_hw_t6000, &regs);
	xbar->selected_dispext[MUX_DPPHY] = 2;
	set_bit(MUX_DPPHY, &xbar->rpm_held);

	/*
	 * Cold hibernation restore: fw_resume=false, cold_restore=true.
	 * .resume and .thaw must ignore the sticky cold_restore flag so later
	 * s2idle or refused-s2ram wakes do not rewrite hardware; .restore must
	 * reprogram UNK_TUNABLE and the selected route.
	 */
	flags.fw_resume = false;
	flags.cold_restore = true;
	memset(regs, 0, 0x1000);

	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.resume(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE), 0U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_ATC_EN), 0U);

	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.thaw(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE), 0U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_ATC_EN), 0U);

	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.restore(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE),
			apple_dpxbar_hw_t6000.tunable);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_MUX_CTRL), expected_mux);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_ATC_EN), ATC_DPPHY);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_DISPEXT_EN), BIT(2));

	/* In-place test_resume: .restore with cold_restore=false leaves regs untouched. */
	flags.fw_resume = false;
	flags.cold_restore = false;
	memset(regs, 0, 0x1000);

	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.restore(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE), 0U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_ATC_EN), 0U);

	/* Firmware deep sleep: .resume restores, .restore with cold_restore=false does not. */
	flags.fw_resume = true;
	flags.cold_restore = false;
	memset(regs, 0, 0x1000);

	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.restore(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE), 0U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_ATC_EN), 0U);

	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.resume(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE),
			apple_dpxbar_hw_t6000.tunable);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_MUX_CTRL), expected_mux);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_ATC_EN), ATC_DPPHY);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_DISPEXT_EN), BIT(2));

	/* Hardware without restore_after_fw_sleep is not rewritten on cold restore. */
	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t8103",
				       &apple_dpxbar_hw_t8103, &regs);
	xbar->selected_dispext[MUX_DPPHY] = 1;
	set_bit(MUX_DPPHY, &xbar->rpm_held);
	flags.fw_resume = false;
	flags.cold_restore = true;
	memset(regs, 0, 0x1000);

	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.restore(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE), 0U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_ATC_EN), 0U);
}

static void apple_dpxbar_test_iounmap_sentinel(void *data)
{
	struct apple_dpxbar *xbar = data;

	xbar->regs = NULL;
}

static void apple_dpxbar_t8142_aux_acquire_test(struct kunit *test)
{
	struct apple_dpxbar_pm_test_flags flags = { .fw_suspend = true };
	struct apple_dpxbar *xbar;
	void *regs, *grp;

	test->priv = &flags;
	kunit_activate_static_stub(test, apple_dpxbar_suspend_via_firmware,
				   apple_dpxbar_test_suspend_via_firmware);

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t6050",
				       &apple_dpxbar_hw_t6050, &regs);
	/* Preselected DCP source 2 on DPPHY (index 0) owns the output: AUX refused. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 2), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x44), 0x00200200U);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0],
						       APPLE_DPXBAR_SRC_AUX0), -EBUSY);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x44), 0x00200200U);

	/* Deselecting the DCP route makes DPPHY available for AP-side AUX. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0],
						     MUX_IDLE_DISCONNECT), 0);

	/* Invalid AUX selector rejected without touching +0x44. */
	KUNIT_EXPECT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0], 8), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0], 11), -EINVAL);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x44), 0x00200200U);

	/* Acquire AUX0 (9): route +0x44, enable clocks, block link/mux/sleep. */
	KUNIT_EXPECT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0],
						       APPLE_DPXBAR_SRC_AUX0), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x44), 0x00900900U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x00) & BIT(0), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x08) & BIT(0), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x0c) & BIT(0), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x24) & BIT(8), BIT(8));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x3c) & BIT(0), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x4c) & BIT(8), BIT(8));
	KUNIT_EXPECT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[1],
						       APPLE_DPXBAR_SRC_AUX0), -EBUSY);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_link_configure(&xbar->chip->mux[0], 1, false),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 4), -EBUSY);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_suspend(xbar->dev), -EBUSY);
	/* Idle disconnect never stalls with -EBUSY and preserves the active AUX route. */
	KUNIT_EXPECT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0],
						     MUX_IDLE_DISCONNECT), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x44), 0x00900900U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x00) & BIT(0), BIT(0));

	/* Release tears down route clocks, re-asserts resets, and unblocks suspend. */
	apple_dpxbar_aux_release(&xbar->chip->mux[0]);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_suspend(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x00) & BIT(0), 0U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x08) & BIT(0), 0U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x3c) & BIT(0), 0U);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x04) & BIT(0), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x34) & BIT(8), BIT(8));

	/* Active video link refuses AUX acquire (-EBUSY). */
	xbar->enabled[0] = true;
	KUNIT_EXPECT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0],
						       APPLE_DPXBAR_SRC_AUX0), -EBUSY);
	xbar->enabled[0] = false;

	/*
	 * Verify reverse devres release order (probe order: ioremap sentinel
	 * -> t8142_quiesce) with no common_pd: quiesce must tear down active
	 * AUX clocks while regs are still mapped, before sentinel nulls regs.
	 */
	grp = devres_open_group(xbar->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, grp);
	KUNIT_ASSERT_EQ(test,
			devm_add_action_or_reset(xbar->dev,
						 apple_dpxbar_test_iounmap_sentinel,
						 xbar), 0);
	KUNIT_ASSERT_EQ(test,
			devm_add_action_or_reset(xbar->dev,
						 apple_dpxbar_t8142_quiesce,
						 xbar), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0],
						       APPLE_DPXBAR_SRC_AUX0), 0);
	devres_release_group(xbar->dev, grp);
	KUNIT_EXPECT_PTR_EQ(test, (void __force *)xbar->regs, NULL);
	KUNIT_EXPECT_TRUE(test, xbar->removed);
	KUNIT_EXPECT_FALSE(test, xbar->aux_active[0]);
	KUNIT_EXPECT_EQ(test, readl((void __iomem *)regs + 0x00) & BIT(0), 0U);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0],
						       APPLE_DPXBAR_SRC_AUX0), -ENODEV);
	apple_dpxbar_aux_release(&xbar->chip->mux[0]);
	/* Post-iounmap common_domain_release touches no registers. */
	apple_dpxbar_common_domain_release(xbar);

	/* Non-T8142 crossbar returns -EOPNOTSUPP. */
	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t6000-aux",
				       &apple_dpxbar_hw_t6000, &regs);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0],
						       APPLE_DPXBAR_SRC_AUX0),
			-EOPNOTSUPP);
}

static void apple_dpxbar_t8142_rpm_test(struct kunit *test)
{
	struct apple_dpxbar_pm_test_flags flags = { .fw_suspend = true, .fw_resume = true };
	struct apple_dpxbar *xbar;
	void *regs;

	test->priv = &flags;
	kunit_activate_static_stub(test, apple_dpxbar_suspend_via_firmware,
				   apple_dpxbar_test_suspend_via_firmware);
	kunit_activate_static_stub(test, apple_dpxbar_resume_via_firmware,
				   apple_dpxbar_test_resume_via_firmware);

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t8142-rpm",
				       &apple_dpxbar_hw_t8142, &regs);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(xbar->dev), 0);
	xbar->common_pd = xbar->dev;

	/* Idle crossbar starts suspended with no runtime PM references held. */
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);

	/* Selecting an output resumes common_pd; deselecting suspends it again. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 2), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 1);

	/* Firmware sleep releases and restores the held common_pd reference. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_suspend(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(0, &xbar->sleep_rpm_released));
	memset(regs, 0, 0x1000);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_pm_ops.resume(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 1);
	KUNIT_EXPECT_FALSE(test, test_bit(0, &xbar->sleep_rpm_released));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x44), 0x00200200U);

	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0],
						     MUX_IDLE_DISCONNECT), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);

	/* AUX acquire/release balances runtime PM references on common_pd. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_aux_acquire(&xbar->chip->mux[0],
						       APPLE_DPXBAR_SRC_AUX0), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 1);
	apple_dpxbar_aux_release(&xbar->chip->mux[0]);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);
}

static void apple_dpxbar_tunnel_select_removed_test(struct kunit *test)
{
	struct apple_dpxbar *xbar;
	void *regs;

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t6020-rm",
				       &apple_dpxbar_hw_t6020, &regs);

	/* After unbind marks removed and disables runtime PM, reject with -ENODEV. */
	apple_dpxbar_rpm_release(xbar);
	pm_runtime_disable(xbar->dev);

	KUNIT_EXPECT_EQ(test,
			apple_dpxbar_tunnel_select_source(&xbar->chip->mux[MUX_DPIN0], 2),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + T602X_REG_030), 0U);

	pm_runtime_enable(xbar->dev);
}

static void apple_dpxbar_t8142_suspend_fail_rollback_test(struct kunit *test)
{
	struct apple_dpxbar_pm_test_flags flags = { .fw_suspend = true };
	struct apple_dpxbar *xbar;
	void *regs;

	test->priv = &flags;
	kunit_activate_static_stub(test, apple_dpxbar_suspend_via_firmware,
				   apple_dpxbar_test_suspend_via_firmware);

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t8142-susp-fail",
				       &apple_dpxbar_hw_t8142, &regs);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(xbar->dev), 0);
	xbar->common_pd = xbar->dev;

	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 2), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[1], 3), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_link_configure(&xbar->chip->mux[0], 1, false), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_link_configure(&xbar->chip->mux[1], 2, false), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_link_up(&xbar->chip->mux[0]), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_link_up(&xbar->chip->mux[1]), 0);
	KUNIT_ASSERT_TRUE(test, xbar->enabled[0]);
	KUNIT_ASSERT_TRUE(test, xbar->enabled[1]);

	/* Keep output 1's status bit stuck so its link-down times out and faults xbar. */
	writel(BIT(3), xbar->regs + 0x800);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_suspend(xbar->dev), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, xbar->faulted);
	KUNIT_EXPECT_FALSE(test, xbar->enabled[0]);
	KUNIT_EXPECT_TRUE(test, xbar->enabled[1]);
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 2);

	apple_dpxbar_t8142_quiesce(xbar);
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);
}

static void apple_dpxbar_t8142_sleep_rpm_underflow_test(struct kunit *test)
{
	struct apple_dpxbar_pm_test_flags flags = { .fw_suspend = true };
	struct apple_dpxbar *xbar;
	void *regs;

	test->priv = &flags;
	kunit_activate_static_stub(test, apple_dpxbar_suspend_via_firmware,
				   apple_dpxbar_test_suspend_via_firmware);

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t8142-sleep-rpm",
				       &apple_dpxbar_hw_t8142, &regs);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(xbar->dev), 0);
	xbar->common_pd = xbar->dev;

	/* Deselecting while sleep_rpm_released is set must not underflow usage_count. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 2), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_suspend(xbar->dev), 0);
	KUNIT_ASSERT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);
	KUNIT_ASSERT_TRUE(test, test_bit(0, &xbar->sleep_rpm_released));

	KUNIT_EXPECT_EQ(test,
			apple_dpxbar_set_t8142(&xbar->chip->mux[0], MUX_IDLE_DISCONNECT), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);
	KUNIT_EXPECT_FALSE(test, test_bit(0, &xbar->rpm_held));
	KUNIT_EXPECT_FALSE(test, test_bit(0, &xbar->sleep_rpm_released));

	/* Re-selecting while sleep_rpm_released is set must resume common_pd and route. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 2), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_suspend(xbar->dev), 0);
	memset(regs, 0, 0x1000);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 4), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 1);
	KUNIT_EXPECT_FALSE(test, test_bit(0, &xbar->sleep_rpm_released));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x44), 0x00400400U);

	/* Re-selecting the same state after sleep release must also re-program hardware. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_suspend(xbar->dev), 0);
	memset(regs, 0, 0x1000);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 4), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 1);
	KUNIT_EXPECT_FALSE(test, test_bit(0, &xbar->sleep_rpm_released));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + 0x44), 0x00400400U);

	/* Quiescing while sleep_rpm_released is set must not underflow usage_count. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_suspend(xbar->dev), 0);
	KUNIT_ASSERT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);
	apple_dpxbar_t8142_quiesce(xbar);
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);
	KUNIT_EXPECT_FALSE(test, test_bit(0, &xbar->rpm_held));
	KUNIT_EXPECT_FALSE(test, test_bit(0, &xbar->sleep_rpm_released));
}

static void apple_dpxbar_ufp_bounds_and_preselect_conflict_test(struct kunit *test)
{
	struct apple_dpxbar *xbar;
	void *regs;

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t8103-bounds",
				       &apple_dpxbar_hw_t8103, &regs);

	/* T8103 has n_ufp = 2: state 2..8 must be rejected by both set() and preselect(). */
	KUNIT_EXPECT_EQ(test, apple_dpxbar_set(&xbar->chip->mux[MUX_DPPHY], 2),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_preselect(&xbar->chip->mux[MUX_DPIN0], 2),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + CROSSBAR_MUX_CTRL), 0U);
	KUNIT_EXPECT_FALSE(test, test_bit(MUX_DPIN0, &xbar->rpm_preselect));

	/* Preselecting a UFP already held by a sibling output must return -EBUSY. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set(&xbar->chip->mux[MUX_DPPHY], 1), 0);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_preselect(&xbar->chip->mux[MUX_DPIN0], 1),
			-EBUSY);
	KUNIT_EXPECT_FALSE(test, test_bit(MUX_DPIN0, &xbar->rpm_preselect));

	/* A free UFP within n_ufp succeeds and can be cleanly released. */
	KUNIT_EXPECT_EQ(test, apple_dpxbar_preselect(&xbar->chip->mux[MUX_DPIN0], 0), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(MUX_DPIN0, &xbar->rpm_preselect));
	KUNIT_EXPECT_EQ(test,
			apple_dpxbar_preselect(&xbar->chip->mux[MUX_DPIN0],
					       MUX_IDLE_DISCONNECT), 0);
	KUNIT_EXPECT_FALSE(test, test_bit(MUX_DPIN0, &xbar->rpm_preselect));
	KUNIT_EXPECT_EQ(test,
			apple_dpxbar_set(&xbar->chip->mux[MUX_DPPHY],
					 MUX_IDLE_DISCONNECT), 0);
}

static void apple_dpxbar_idle_rpm_resume_no_mmio_test(struct kunit *test)
{
	struct apple_dpxbar_pm_test_flags flags = {
		.fw_resume = true,
		.cold_restore = true,
	};
	struct apple_dpxbar *xbar;
	void *regs;

	test->priv = &flags;
	kunit_activate_static_stub(test, apple_dpxbar_resume_via_firmware,
				   apple_dpxbar_test_resume_via_firmware);
	kunit_activate_static_stub(test, apple_dpxbar_hibernate_restored_cold,
				   apple_dpxbar_test_hibernate_restored_cold);

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t6000-idle-resume",
				       &apple_dpxbar_hw_t6000, &regs);

	/* Drop baseline active reference so the idle crossbar is runtime-suspended. */
	pm_runtime_put_sync(xbar->dev);
	KUNIT_ASSERT_TRUE(test, pm_runtime_status_suspended(xbar->dev));
	memset(regs, 0, 0x1000);

	/* Idle runtime_pm crossbar must skip UNK_TUNABLE MMIO on resume and restore. */
	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.resume(xbar->dev), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(xbar->dev));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE), 0U);

	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.restore(xbar->dev), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(xbar->dev));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE), 0U);

	/* Restore baseline reference for apple_dpxbar_test_rpm_cleanup(). */
	pm_runtime_get_noresume(xbar->dev);

	/* After unbind (removed=true), restore must not touch regs even if state was set. */
	xbar->selected_dispext[MUX_DPPHY] = 2;
	xbar->removed = true;
	xbar->regs = NULL;
	KUNIT_EXPECT_EQ(test, apple_dpxbar_pm_ops.restore(xbar->dev), 0);
}

static void apple_dpxbar_min_resource_size_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, apple_dpxbar_min_resource_size(&apple_dpxbar_hw_t8103),
			(resource_size_t)(UNK_TUNABLE + sizeof(u32)));
	KUNIT_EXPECT_EQ(test, apple_dpxbar_min_resource_size(&apple_dpxbar_hw_t6000),
			(resource_size_t)(UNK_TUNABLE + sizeof(u32)));
	KUNIT_EXPECT_EQ(test, apple_dpxbar_min_resource_size(&apple_dpxbar_hw_t6020),
			(resource_size_t)(T602X_REG_81C_STAT + sizeof(u32)));
	KUNIT_EXPECT_EQ(test, apple_dpxbar_min_resource_size(&apple_dpxbar_hw_t6030),
			(resource_size_t)(T602X_REG_81C_STAT + sizeof(u32)));
	KUNIT_EXPECT_EQ(test, apple_dpxbar_min_resource_size(&apple_dpxbar_hw_t8142),
			(resource_size_t)0x830);
}

static void apple_dpxbar_post_unbind_link_blocked_test(struct kunit *test)
{
	struct apple_dpxbar *xbar;
	void *regs;

	/* T8103: rpm_release unbinds and clears state; subsequent link_up/down return -ENODEV. */
	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t8103-unbind",
				       &apple_dpxbar_hw_t8103, &regs);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set(&xbar->chip->mux[MUX_DPPHY], 1), 0);
	apple_dpxbar_rpm_release(xbar);
	apple_dpxbar_test_iounmap_sentinel(xbar);
	KUNIT_EXPECT_EQ(test, xbar->selected_dispext[MUX_DPPHY], MUX_IDLE_DISCONNECT);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_link_up(&xbar->chip->mux[MUX_DPPHY]),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_link_down(&xbar->chip->mux[MUX_DPPHY]),
			-ENODEV);

	/* T8142: quiesce clears selected_dispext/enabled and blocks link_configure/link_up/down. */
	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t8142-unbind",
				       &apple_dpxbar_hw_t8142, &regs);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set_t8142(&xbar->chip->mux[0], 2), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_link_configure(&xbar->chip->mux[0], 1, false), 0);
	KUNIT_ASSERT_EQ(test, apple_dpxbar_link_up(&xbar->chip->mux[0]), 0);
	KUNIT_ASSERT_TRUE(test, xbar->enabled[0]);

	apple_dpxbar_t8142_quiesce(xbar);
	apple_dpxbar_test_iounmap_sentinel(xbar);
	KUNIT_EXPECT_TRUE(test, xbar->removed);
	KUNIT_EXPECT_EQ(test, xbar->selected_dispext[0], MUX_IDLE_DISCONNECT);
	KUNIT_EXPECT_FALSE(test, xbar->enabled[0]);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_link_configure(&xbar->chip->mux[0], 1, false),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_link_up(&xbar->chip->mux[0]), -ENODEV);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_link_down(&xbar->chip->mux[0]), -ENODEV);
}

static void apple_dpxbar_t8112_rpm_test(struct kunit *test)
{
	struct apple_dpxbar *xbar;
	void *regs;

	xbar = apple_dpxbar_test_alloc(test, "apple-dpxbar-t8112-rpm",
				       &apple_dpxbar_hw_t8112, &regs);
	KUNIT_ASSERT_TRUE(test, xbar->hw->runtime_pm);

	/* Drop the helper's active probe reference; idle crossbar suspends. */
	pm_runtime_put_sync(xbar->dev);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);

	/* Disconnecting while already idle and suspended performs no MMIO or resume. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set(&xbar->chip->mux[MUX_DPPHY],
					       MUX_IDLE_DISCONNECT), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(xbar->dev));
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE), 0U);

	/* Selecting an output resumes the crossbar and holds one reference. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set(&xbar->chip->mux[MUX_DPPHY], 1), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(xbar->dev));
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 1);
	KUNIT_EXPECT_EQ(test, apple_dpxbar_runtime_resume(xbar->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(xbar->regs + UNK_TUNABLE),
			apple_dpxbar_hw_t8112.tunable);

	/* Disconnecting drops the reference and allows runtime suspend. */
	KUNIT_ASSERT_EQ(test, apple_dpxbar_set(&xbar->chip->mux[MUX_DPPHY],
					       MUX_IDLE_DISCONNECT), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&xbar->dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(xbar->dev), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(xbar->dev));

	/* Restore the helper's baseline reference for apple_dpxbar_test_rpm_cleanup(). */
	pm_runtime_get_noresume(xbar->dev);
}

static struct kunit_case apple_dpxbar_test_cases[] = {
	KUNIT_CASE(apple_dpxbar_hibernation_restore_test),
	KUNIT_CASE(apple_dpxbar_t8142_aux_acquire_test),
	KUNIT_CASE(apple_dpxbar_t8142_rpm_test),
	KUNIT_CASE(apple_dpxbar_t8112_rpm_test),
	KUNIT_CASE(apple_dpxbar_tunnel_select_removed_test),
	KUNIT_CASE(apple_dpxbar_t8142_suspend_fail_rollback_test),
	KUNIT_CASE(apple_dpxbar_t8142_sleep_rpm_underflow_test),
	KUNIT_CASE(apple_dpxbar_ufp_bounds_and_preselect_conflict_test),
	KUNIT_CASE(apple_dpxbar_idle_rpm_resume_no_mmio_test),
	KUNIT_CASE(apple_dpxbar_min_resource_size_test),
	KUNIT_CASE(apple_dpxbar_post_unbind_link_blocked_test),
	{}
};

static struct kunit_suite apple_dpxbar_test_suite = {
	.name = "apple_dpxbar_pm",
	.test_cases = apple_dpxbar_test_cases,
};

kunit_test_suite(apple_dpxbar_test_suite);
#endif
