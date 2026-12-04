// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026 Aurora Silicon
 *
 * Pascal (GP10x) clock readout, P-state reporting, and VBIOS-bounded GPC
 * reclocking using the TRIM hardware frequency counters and Level-0 GPC_BCAST
 * clock muxes (0x132844, 0x137160, 0x1371d0).
 */
#define gp100_clk(p) container_of((p), struct gp100_clk, base)
#include "gp100.h"

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/ratelimit.h>
#include <linux/workqueue.h>

#include <subdev/bios.h>
#include <subdev/bios/perf.h>
#include <subdev/bios/pll.h>
#include <subdev/bios/vfe.h>
#include <subdev/therm.h>
#include <subdev/volt.h>

#define GP100_SPPLL0_CFG		0x00e800
#define GP100_SPPLL0_COEFF		0x00e804
#define GP100_SPPLL0_ENABLE		BIT(0)

#define GP100_GPCPLL_CFG		0x132800
#define GP100_GPCPLL_CFG_ENABLE		BIT(0)
#define GP100_GPCPLL_CFG_IDDQ		BIT(1)
#define GP100_GPCPLL_CFG_SYNC_MODE	BIT(2)
#define GP100_GPCPLL_CFG_EN_LCKDET	BIT(4)
#define GP100_GPCPLL_CFG_LOCK		BIT(17)
#define GP100_GPCPLL_COEFF		0x132804
#define GP100_GPCPLL_LOCK_TIMEOUT_US	2000

#define GP100_TRIM_GPC_NAFLL_SEL	0x132844
#define GP100_TRIM_GPC_NAFLL_SEL_EN	BIT(0)
#define GP100_TRIM_GPC_BCAST_PLM	0x132940
#define GP100_TRIM_SYS_SEL_VCO		0x137100
#define GP100_TRIM_SYS_SEL_VCO_GPC	BIT(0)
#define GP100_TRIM_SYS_PLM_0		0x137f30
#define GP100_TRIM_PLM_W_L0		BIT(4)

#define GP100_TRIM_GPC_ALT_SRC		0x137160
#define GP100_TRIM_GPC_ALT_SRC_MASK	0x00000103
#define GP100_TRIM_GPC_ALT_SRC_SPPLL0	0x00000003
#define GP100_TRIM_GPC_ALT_DIV		0x1371d0
#define GP100_TRIM_GPC_ALT_DIV_EN	BIT(31)
#define GP100_TRIM_GPC_ALT_DIV_MASK	0x0000003f

#define GP100_TRIM_GPC_CNTR_CFG		0x132924
#define GP100_TRIM_GPC_CNTR_CNT		0x132928
#define GP100_TRIM_GPC_CNTR_SRC_GPC2CLK	0x70000000

#define GP100_TRIM_SYS_CNTR_CFG		0x1373b0
#define GP100_TRIM_SYS_CNTR_CNT		0x1373b4
#define GP100_TRIM_SYS_CNTR_SRC_SYS2CLK	0x00000000

#define GP100_TRIM_XBAR_CNTR_CFG	0x1373c0
#define GP100_TRIM_XBAR_CNTR_CNT	0x1373c4
#define GP100_TRIM_XBAR_CNTR_SRC_XBAR2	0x20000000

#define GP100_TRIM_FBPA_CNTR_CFG	0x132128
#define GP100_TRIM_FBPA_CNTR_CNT	0x13212c
#define GP100_TRIM_FBPA_CNTR_SRC_DRAM4	0x30000000

#define GP100_CNTR_CFG_NOOFIPCLKS_MASK	0x0000ffff
#define GP100_CNTR_CFG_WRITE_EN		BIT(16)
#define GP100_CNTR_CFG_ENABLE		BIT(20)
#define GP100_CNTR_CFG_RESET		BIT(24)

/*
 * 2700 cycles at 27 MHz XTAL = 100 us window => 10 kHz per count.
 * Keeps the 20-bit TRIM counter below overflow up to 10.48 GHz.
 */
#define GP100_CNTR_XTAL_CLKS		2700
#define GP100_CNTR_KHZ_PER_TICK		10
#define GP100_CNTR_SETTLE_RETRIES	20

/* Matches nvkm_therm_temp_set_defaults() down-clock threshold if VBIOS omits it. */
#define GP100_THERM_DEFAULT_THROTTLE_C	95
#define GP100_GUARD_POLL_MS		1000

enum gp100_clk_apply_mode {
	GP100_APPLY_MANUAL,
	GP100_APPLY_AUTO,
	GP100_APPLY_GUARD,
};

enum gp100_clk_source {
	GP100_SRC_NAFLL,
	GP100_SRC_SPPLL0,
	GP100_SRC_GPCPLL,
};

struct gp100_clk_plan {
	enum gp100_clk_source src;
	u32 ddiv;
	u8 pll_m;
	u8 pll_n;
	u8 pll_p;
	u32 khz;
};

struct gp100_clk {
	struct nvkm_clk base;
	struct mutex lock; /* serializes TRIM counter and mux accesses */
	struct delayed_work guard_work;
	bool guard_active;
	struct gp100_devfreq *devfreq;
	struct nvbios_pll gpcpll;
	bool gpcpll_valid;
	bool gpcpll_writable;
	bool gpc_writable;
	bool boot_saved;
	bool reclocked;
	u32 boot_nafll_sel;
	u32 boot_alt_src;
	u32 boot_alt_div;
	u32 boot_sel_vco;
	u32 boot_gpcpll_cfg;
	u32 boot_gpcpll_coeff;
	u32 boot_gpc_khz;
	u32 cur_khz;
	u32 sppll0_khz;
	u32 vfe_max_khz;
	u32 hw_max_khz;
	int therm_throttle_c;

	/* Staged request validated by calc() and re-planned under lock in prog(). */
	bool staged_valid;
	u32 staged_req_khz;
};

bool
gp100_clk_is_pinned(struct nvkm_clk *base)
{
	int ustate = power_supply_is_system_supplied()
		     ? READ_ONCE(base->ustate_ac)
		     : READ_ONCE(base->ustate_dc);

	return ustate >= 0;
}

static int
gp100_clk_therm_limit_c(struct nvkm_device *device)
{
	int limit = GP100_THERM_DEFAULT_THROTTLE_C;

	if (!device->therm)
		return limit;

	if (device->therm->bios_sensor.thrs_down_clock.temp > 0)
		limit = device->therm->bios_sensor.thrs_down_clock.temp;
	if (device->therm->bios_sensor.thrs_critical.temp > 0 &&
	    device->therm->bios_sensor.thrs_critical.temp < limit)
		limit = device->therm->bios_sensor.thrs_critical.temp;

	return limit;
}

static u32
gp100_clk_measure_cntr(struct gp100_clk *clk, u32 cfg_reg, u32 cnt_reg,
		       u32 src_field, u32 scale)
{
	struct nvkm_subdev *subdev = &clk->base.subdev;
	struct nvkm_device *device = subdev->device;
	u32 save, val, cnt = 0;
	int retries;

	mutex_lock(&clk->lock);

	save = nvkm_rd32(device, cfg_reg);

	/* Reset and disable the counter before sampling. */
	nvkm_wr32(device, cfg_reg, GP100_CNTR_CFG_RESET);
	(void)nvkm_rd32(device, cfg_reg);

	for (retries = GP100_CNTR_SETTLE_RETRIES; retries > 0; retries--) {
		udelay(5);
		if (!nvkm_rd32(device, cnt_reg))
			break;
	}

	if (!retries) {
		nvkm_debug(subdev, "clk counter 0x%06x failed to reset\n",
			   cfg_reg);
		goto out_restore;
	}

	val = GP100_CNTR_CFG_ENABLE | GP100_CNTR_CFG_WRITE_EN |
	      (GP100_CNTR_XTAL_CLKS & GP100_CNTR_CFG_NOOFIPCLKS_MASK) |
	      src_field;
	nvkm_wr32(device, cfg_reg, val);
	(void)nvkm_rd32(device, cfg_reg);

	usleep_range(120, 200);

	cnt = (nvkm_rd32(device, cnt_reg) & 0x000fffff) *
	      GP100_CNTR_KHZ_PER_TICK * scale;

out_restore:
	nvkm_wr32(device, cfg_reg, GP100_CNTR_CFG_RESET);
	(void)nvkm_rd32(device, cfg_reg);
	nvkm_wr32(device, cfg_reg, save);
	(void)nvkm_rd32(device, cfg_reg);

	mutex_unlock(&clk->lock);
	return cnt;
}

static u32
gp100_clk_read_sppll0(struct nvkm_device *device)
{
	u32 ctrl = nvkm_rd32(device, GP100_SPPLL0_CFG);
	u32 coef = nvkm_rd32(device, GP100_SPPLL0_COEFF);
	u32 n = (coef >> 8) & 0xff;
	u32 m = coef & 0xff;
	u32 khz;

	if (!(ctrl & GP100_SPPLL0_ENABLE) || !m || !n || !device->crystal)
		return 0;

	khz = device->crystal * n / m;
	if (khz < 800000 || khz > 2000000)
		return 0;

	return khz;
}

static int
gp100_clk_read(struct nvkm_clk *base, enum nv_clk_src src)
{
	struct gp100_clk *clk = gp100_clk(base);
	struct nvkm_device *device = base->subdev.device;

	switch (src) {
	case nv_clk_src_crystal:
		return device->crystal;
	case nv_clk_src_href:
		return 100000;
	case nv_clk_src_gpc:
		return gp100_clk_measure_cntr(clk,
					      GP100_TRIM_GPC_CNTR_CFG,
					      GP100_TRIM_GPC_CNTR_CNT,
					      GP100_TRIM_GPC_CNTR_SRC_GPC2CLK,
					      1);
	case nv_clk_src_rop:
		return gp100_clk_measure_cntr(clk,
					      GP100_TRIM_XBAR_CNTR_CFG,
					      GP100_TRIM_XBAR_CNTR_CNT,
					      GP100_TRIM_XBAR_CNTR_SRC_XBAR2,
					      1);
	case nv_clk_src_mem:
		return gp100_clk_measure_cntr(clk,
					      GP100_TRIM_FBPA_CNTR_CFG,
					      GP100_TRIM_FBPA_CNTR_CNT,
					      GP100_TRIM_FBPA_CNTR_SRC_DRAM4,
					      4);
	case nv_clk_src_hubk07:
		return gp100_clk_measure_cntr(clk,
					      GP100_TRIM_SYS_CNTR_CFG,
					      GP100_TRIM_SYS_CNTR_CNT,
					      GP100_TRIM_SYS_CNTR_SRC_SYS2CLK,
					      1);
	default:
		return 0;
	}
}

static int
gp100_clk_restore_boot_locked(struct gp100_clk *clk)
{
	struct nvkm_subdev *subdev = &clk->base.subdev;
	struct nvkm_device *device = subdev->device;
	u32 rb;

	if (!clk->boot_saved || !clk->gpc_writable)
		return 0;

	if (clk->boot_nafll_sel & GP100_TRIM_GPC_NAFLL_SEL_EN) {
		nvkm_wr32(device, GP100_TRIM_GPC_NAFLL_SEL,
			  clk->boot_nafll_sel);
		rb = nvkm_rd32(device, GP100_TRIM_GPC_NAFLL_SEL);
		if (!(rb & GP100_TRIM_GPC_NAFLL_SEL_EN)) {
			nvkm_error(subdev,
				   "failed to restore GPC NAFLL select (0x%08x)\n",
				   rb);
			return -EIO;
		}
		usleep_range(20, 50);
		if (clk->gpcpll_writable) {
			nvkm_wr32(device, GP100_TRIM_SYS_SEL_VCO,
				  clk->boot_sel_vco);
			nvkm_wr32(device, GP100_GPCPLL_CFG,
				  clk->boot_gpcpll_cfg);
			nvkm_wr32(device, GP100_GPCPLL_COEFF,
				  clk->boot_gpcpll_coeff);
		}
		nvkm_wr32(device, GP100_TRIM_GPC_ALT_DIV, clk->boot_alt_div);
		nvkm_wr32(device, GP100_TRIM_GPC_ALT_SRC, clk->boot_alt_src);
		(void)nvkm_rd32(device, GP100_TRIM_GPC_ALT_SRC);
	} else {
		if (clk->gpcpll_writable &&
		    (nvkm_rd32(device, GP100_TRIM_SYS_SEL_VCO) &
		     GP100_TRIM_SYS_SEL_VCO_GPC)) {
			nvkm_wr32(device, GP100_TRIM_SYS_SEL_VCO,
				  clk->boot_sel_vco & ~GP100_TRIM_SYS_SEL_VCO_GPC);
			rb = nvkm_rd32(device, GP100_TRIM_SYS_SEL_VCO);
			if (rb & GP100_TRIM_SYS_SEL_VCO_GPC) {
				nvkm_error(subdev,
					   "failed to clear GPC SEL_VCO (0x%08x)\n",
					   rb);
				return -EIO;
			}
			usleep_range(20, 50);
		}
		if ((clk->boot_alt_src & GP100_TRIM_GPC_ALT_SRC_MASK) !=
		    GP100_TRIM_GPC_ALT_SRC_SPPLL0) {
			/*
			 * Boot source is non-SPPLL0 (e.g. XTAL with div=0):
			 * switch source away from SPPLL0 before restoring the
			 * divider to avoid an undivided SPPLL0 transient.
			 */
			nvkm_wr32(device, GP100_TRIM_GPC_ALT_SRC,
				  clk->boot_alt_src);
			rb = nvkm_rd32(device, GP100_TRIM_GPC_ALT_SRC);
			if ((rb & GP100_TRIM_GPC_ALT_SRC_MASK) !=
			    (clk->boot_alt_src & GP100_TRIM_GPC_ALT_SRC_MASK)) {
				nvkm_error(subdev,
					   "failed to restore GPC ALT_SRC (0x%08x != 0x%08x)\n",
					   rb, clk->boot_alt_src);
				return -EIO;
			}
			nvkm_wr32(device, GP100_TRIM_GPC_ALT_DIV,
				  clk->boot_alt_div);
			(void)nvkm_rd32(device, GP100_TRIM_GPC_ALT_DIV);
		} else {
			nvkm_wr32(device, GP100_TRIM_GPC_ALT_DIV,
				  clk->boot_alt_div);
			rb = nvkm_rd32(device, GP100_TRIM_GPC_ALT_DIV);
			if ((rb & (GP100_TRIM_GPC_ALT_DIV_EN |
				   GP100_TRIM_GPC_ALT_DIV_MASK)) !=
			    (clk->boot_alt_div &
			     (GP100_TRIM_GPC_ALT_DIV_EN |
			      GP100_TRIM_GPC_ALT_DIV_MASK))) {
				nvkm_error(subdev,
					   "failed to restore GPC ALT_DIV (0x%08x != 0x%08x)\n",
					   rb, clk->boot_alt_div);
				return -EIO;
			}
			nvkm_wr32(device, GP100_TRIM_GPC_ALT_SRC,
				  clk->boot_alt_src);
			rb = nvkm_rd32(device, GP100_TRIM_GPC_ALT_SRC);
			if ((rb & GP100_TRIM_GPC_ALT_SRC_MASK) !=
			    (clk->boot_alt_src & GP100_TRIM_GPC_ALT_SRC_MASK)) {
				nvkm_error(subdev,
					   "failed to restore GPC ALT_SRC (0x%08x != 0x%08x)\n",
					   rb, clk->boot_alt_src);
				return -EIO;
			}
		}
		nvkm_wr32(device, GP100_TRIM_GPC_NAFLL_SEL,
			  clk->boot_nafll_sel);
		rb = nvkm_rd32(device, GP100_TRIM_GPC_NAFLL_SEL);
		if (rb & GP100_TRIM_GPC_NAFLL_SEL_EN) {
			nvkm_error(subdev,
				   "failed to restore GPC NAFLL select (0x%08x)\n",
				   rb);
			return -EIO;
		}
		if (clk->gpcpll_writable) {
			nvkm_wr32(device, GP100_GPCPLL_CFG,
				  clk->boot_gpcpll_cfg);
			nvkm_wr32(device, GP100_GPCPLL_COEFF,
				  clk->boot_gpcpll_coeff);
			nvkm_wr32(device, GP100_TRIM_SYS_SEL_VCO,
				  clk->boot_sel_vco);
		}
		usleep_range(20, 50);
	}
	WRITE_ONCE(clk->reclocked, false);
	WRITE_ONCE(clk->cur_khz, clk->boot_gpc_khz);
	return 0;
}

static void
gp100_clk_restore_boot(struct gp100_clk *clk)
{
	mutex_lock(&clk->lock);
	gp100_clk_restore_boot_locked(clk);
	mutex_unlock(&clk->lock);
}

static u32
gp100_clk_select_sppll0_khz(u32 sppll0_khz, u32 target_khz, u32 min_khz,
			    u32 *ddiv_out)
{
	u32 ddiv;

	if (!sppll0_khz)
		return 0;

	/*
	 * Pick the smallest half-step divider ddiv in [0..62] such that
	 * sppll0_khz * 2 / (2 + ddiv) <= target_khz (never rounding up past
	 * the VFE ceiling).
	 */
	for (ddiv = 0; ddiv <= 62; ddiv++) {
		u32 actual_khz = (sppll0_khz * 2) / (2 + ddiv);

		if (actual_khz <= target_khz) {
			if (actual_khz < min_khz)
				return 0;
			if (ddiv_out)
				*ddiv_out = ddiv;
			return actual_khz;
		}
	}

	return 0;
}

static u32
gp100_clk_select_gpcpll_khz(const struct nvbios_pll *pll, u32 target_khz,
			    u32 min_khz, u8 *m_out, u8 *n_out, u8 *p_out)
{
	u32 min_m, max_m, min_n, max_n, min_p, max_p;
	u32 best_khz = 0;
	u8 best_m = 0, best_n = 0, best_p = 0;
	u32 p, m;

	if (!pll->refclk || !pll->vco1.max_freq ||
	    pll->vco1.min_freq > pll->vco1.max_freq)
		return 0;

	min_m = max_t(u32, 1, pll->vco1.min_m);
	max_m = min_t(u32, 255, pll->vco1.max_m);
	min_n = max_t(u32, 1, pll->vco1.min_n);
	max_n = min_t(u32, 255, pll->vco1.max_n);
	min_p = max_t(u32, 1, pll->min_p);
	max_p = min_t(u32, 31, pll->max_p);

	if (min_m > max_m || min_n > max_n || min_p > max_p)
		return 0;

	for (p = min_p; p <= max_p; p++) {
		u64 max_vco = min_t(u64, pll->vco1.max_freq,
				    (u64)target_khz * p);

		if (max_vco < pll->vco1.min_freq)
			continue;

		for (m = min_m; m <= max_m; m++) {
			u32 n = (u32)div64_u64(max_vco * m, pll->refclk);
			u32 vco, out;

			if (n > max_n)
				n = max_n;
			if (n < min_n)
				continue;

			vco = (u32)div64_u64((u64)pll->refclk * n, m);
			out = vco / p;
			if (vco < pll->vco1.min_freq ||
			    vco > pll->vco1.max_freq ||
			    out < min_khz || out > target_khz)
				continue;

			if (out > best_khz) {
				best_khz = out;
				best_m = m;
				best_n = n;
				best_p = p;
			}
		}
	}

	if (!best_khz)
		return 0;

	if (m_out)
		*m_out = best_m;
	if (n_out)
		*n_out = best_n;
	if (p_out)
		*p_out = best_p;
	return best_khz;
}

static u32
gp100_clk_hw_ceiling_khz(const struct gp100_clk *clk, u32 vfe_khz)
{
	u32 max_khz = clk->sppll0_khz;

	if (clk->gpcpll_writable)
		max_khz = max(max_khz, clk->gpcpll.vco1.max_freq);

	return min(vfe_khz, max_khz);
}

static u32
gp100_clk_lowest_opp_khz(u32 sppll0_khz)
{
	u32 ddiv, lowest = 0;

	if (!sppll0_khz)
		return 0;

	for (ddiv = 0; ddiv <= 62; ddiv++) {
		u32 rate_khz = (sppll0_khz * 2) / (2 + ddiv);

		if (rate_khz < GP100_GPC2CLK_MIN_KHZ)
			break;
		lowest = rate_khz;
	}

	return lowest;
}

static int
gp100_clk_plan_safe_stepdown(struct gp100_clk *clk, u32 req_khz,
			     u32 ceiling_khz, bool has_ceiling,
			     struct gp100_clk_plan *plan)
{
	u32 cur_khz = READ_ONCE(clk->cur_khz);
	u32 max_allowed = clk->sppll0_khz;
	u32 lowest_opp, step_target, ddiv, actual_khz;

	if (cur_khz)
		max_allowed = min(max_allowed, cur_khz);
	if (req_khz)
		max_allowed = min(max_allowed, req_khz);
	if (has_ceiling)
		max_allowed = min(max_allowed, ceiling_khz);

	lowest_opp = gp100_clk_lowest_opp_khz(clk->sppll0_khz);
	step_target = lowest_opp ? min(max_allowed, lowest_opp) : max_allowed;

	actual_khz = gp100_clk_select_sppll0_khz(clk->sppll0_khz, step_target,
						 1, &ddiv);
	if (actual_khz) {
		plan->src = GP100_SRC_SPPLL0;
		plan->ddiv = ddiv;
		plan->khz = actual_khz;
		return 0;
	}

	if (clk->boot_gpc_khz && clk->boot_gpc_khz <= max_allowed) {
		plan->src = GP100_SRC_NAFLL;
		plan->ddiv = 0;
		plan->khz = clk->boot_gpc_khz;
		return 0;
	}

	return -EINVAL;
}

static int
gp100_clk_plan_gpc_locked(struct gp100_clk *clk, u32 req_khz,
			  struct gp100_clk_plan *plan)
{
	static DEFINE_RATELIMIT_STATE(therm_rs, 5 * HZ, 1);
	static DEFINE_RATELIMIT_STATE(vfe_rs, 5 * HZ, 1);
	static DEFINE_RATELIMIT_STATE(ceil_rs, 5 * HZ, 1);
	struct nvkm_subdev *subdev = &clk->base.subdev;
	struct nvkm_device *device = subdev->device;
	struct nvkm_bios *bios = device->bios;
	u32 ceiling_khz = 0, target_khz, ddiv = 0, actual_khz = 0;
	u8 pll_m = 0, pll_n = 0, pll_p = 0;
	int temp = 50, uv = -ENODEV;
	bool therm_fault = false, has_ceiling = false;

	memset(plan, 0, sizeof(*plan));

	if (!clk->gpc_writable || !clk->sppll0_khz || !clk->boot_saved)
		return -EOPNOTSUPP;

	if (device->therm) {
		temp = nvkm_therm_temp_get(device->therm);
		if (temp < 0 || temp >= clk->therm_throttle_c)
			therm_fault = true;
	}

	if (device->volt)
		uv = nvkm_volt_get(device->volt);
	if (bios && uv > 0 && temp >= 0 &&
	    !nvbios_vfe_gpc_max_khz(bios, uv, temp, &ceiling_khz)) {
		ceiling_khz = gp100_clk_hw_ceiling_khz(clk, ceiling_khz);
		has_ceiling = true;
	}

	if (therm_fault) {
		if (__ratelimit(&therm_rs))
			nvkm_warn(subdev,
				  "thermal guard (%d C, limit %d C): stepping down GPC clock\n",
				  temp, clk->therm_throttle_c);
		return gp100_clk_plan_safe_stepdown(clk, req_khz, ceiling_khz,
						    has_ceiling, plan);
	}

	if (!has_ceiling) {
		if (__ratelimit(&vfe_rs))
			nvkm_warn(subdev,
				  "live VFE ceiling unavailable (uv=%d, temp=%d C): stepping down GPC clock\n",
				  uv, temp);
		return gp100_clk_plan_safe_stepdown(clk, req_khz, 0, false,
						    plan);
	}

	target_khz = min(req_khz, ceiling_khz);

	/*
	 * Stay on boot NAFLL whenever boot itself fits within the live
	 * ceiling and the requested target matches boot clock within 25 MHz
	 * (e.g. P8 = 1215 MHz gpc2clk / 607.5 MHz core).
	 */
	if (clk->boot_gpc_khz && clk->boot_gpc_khz <= ceiling_khz &&
	    abs((int)target_khz - (int)clk->boot_gpc_khz) <= 25000) {
		plan->src = GP100_SRC_NAFLL;
		plan->khz = clk->boot_gpc_khz;
		return 0;
	}

	/*
	 * Use VBIOS-bounded GPCPLL when target exceeds SPPLL0 and both
	 * GPC_BCAST and PTRIM_SYS (SEL_VCO) are Level-0 writable.
	 */
	if (clk->gpcpll_writable && target_khz > clk->sppll0_khz) {
		actual_khz = gp100_clk_select_gpcpll_khz(&clk->gpcpll,
							 target_khz,
							 clk->sppll0_khz + 1,
							 &pll_m, &pll_n,
							 &pll_p);
		if (actual_khz) {
			plan->src = GP100_SRC_GPCPLL;
			plan->pll_m = pll_m;
			plan->pll_n = pll_n;
			plan->pll_p = pll_p;
			plan->khz = actual_khz;
			return 0;
		}
	}

	actual_khz = gp100_clk_select_sppll0_khz(clk->sppll0_khz, target_khz,
						 GP100_GPC2CLK_MIN_KHZ, &ddiv);
	if (!actual_khz) {
		/*
		 * Never fail and leave a previously programmed higher rate
		 * active when the live ceiling drops below GP100_GPC2CLK_MIN_KHZ:
		 * step down to the highest divider <= target_khz (or lowest
		 * divider ddiv=62 if ceiling permits it), using boot NAFLL only
		 * when boot itself fits within the live ceiling; otherwise fail
		 * without staging a higher-rate write.
		 */
		actual_khz = gp100_clk_select_sppll0_khz(clk->sppll0_khz,
							 target_khz, 1, &ddiv);
		if (!actual_khz) {
			u32 min_div_khz = (clk->sppll0_khz * 2) / 64;

			if (min_div_khz && min_div_khz <= ceiling_khz) {
				ddiv = 62;
				actual_khz = min_div_khz;
			} else if (clk->boot_gpc_khz &&
				   clk->boot_gpc_khz <= ceiling_khz) {
				plan->src = GP100_SRC_NAFLL;
				plan->khz = clk->boot_gpc_khz;
				return 0;
			}
			if (!actual_khz) {
				if (__ratelimit(&ceil_rs))
					nvkm_warn(subdev,
						  "live GPC ceiling %u kHz below selectable range (min %u kHz)\n",
						  ceiling_khz, min_div_khz);
				return -EINVAL;
			}
		}
	}

	plan->src = GP100_SRC_SPPLL0;
	plan->ddiv = ddiv;
	plan->khz = actual_khz;
	return 0;
}

static int
gp100_clk_park_sppll0_locked(struct gp100_clk *clk, u32 ddiv)
{
	struct nvkm_subdev *subdev = &clk->base.subdev;
	struct nvkm_device *device = subdev->device;
	u32 nafll, div_val, rb;

	/*
	 * Always program and verify ALT_DIV (with divider enable BIT(31))
	 * before programming and verifying ALT_SRC, and verify both before
	 * clearing SEL_VCO / NAFLL_SEL so an ignored write or XTAL->SPPLL0
	 * switch can never expose an undivided SPPLL0 clock.
	 */
	div_val = (clk->boot_alt_div & ~GP100_TRIM_GPC_ALT_DIV_MASK) |
		  GP100_TRIM_GPC_ALT_DIV_EN |
		  (ddiv & GP100_TRIM_GPC_ALT_DIV_MASK);
	nafll = nvkm_rd32(device, GP100_TRIM_GPC_NAFLL_SEL);

	nvkm_wr32(device, GP100_TRIM_GPC_ALT_DIV, div_val);
	rb = nvkm_rd32(device, GP100_TRIM_GPC_ALT_DIV);
	if ((rb & (GP100_TRIM_GPC_ALT_DIV_EN | GP100_TRIM_GPC_ALT_DIV_MASK)) !=
	    (div_val & (GP100_TRIM_GPC_ALT_DIV_EN |
			GP100_TRIM_GPC_ALT_DIV_MASK))) {
		nvkm_error(subdev,
			   "GPC ALT_DIV readback mismatch (0x%08x != 0x%08x)\n",
			   rb, div_val);
		return -EIO;
	}

	nvkm_wr32(device, GP100_TRIM_GPC_ALT_SRC,
		  GP100_TRIM_GPC_ALT_SRC_SPPLL0);
	rb = nvkm_rd32(device, GP100_TRIM_GPC_ALT_SRC);
	if ((rb & GP100_TRIM_GPC_ALT_SRC_MASK) !=
	    GP100_TRIM_GPC_ALT_SRC_SPPLL0) {
		nvkm_error(subdev,
			   "GPC ALT_SRC readback mismatch (0x%08x)\n", rb);
		return -EIO;
	}

	if (clk->gpcpll_writable &&
	    (nvkm_rd32(device, GP100_TRIM_SYS_SEL_VCO) &
	     GP100_TRIM_SYS_SEL_VCO_GPC)) {
		nvkm_wr32(device, GP100_TRIM_SYS_SEL_VCO,
			  clk->boot_sel_vco & ~GP100_TRIM_SYS_SEL_VCO_GPC);
		rb = nvkm_rd32(device, GP100_TRIM_SYS_SEL_VCO);
		if (rb & GP100_TRIM_SYS_SEL_VCO_GPC) {
			nvkm_error(subdev,
				   "failed to clear GPC SEL_VCO (0x%08x)\n",
				   rb);
			return -EIO;
		}
	}

	if (nafll & GP100_TRIM_GPC_NAFLL_SEL_EN) {
		nvkm_wr32(device, GP100_TRIM_GPC_NAFLL_SEL,
			  clk->boot_nafll_sel & ~GP100_TRIM_GPC_NAFLL_SEL_EN);
		rb = nvkm_rd32(device, GP100_TRIM_GPC_NAFLL_SEL);
		if (rb & GP100_TRIM_GPC_NAFLL_SEL_EN) {
			nvkm_error(subdev,
				   "failed to clear GPC NAFLL select (0x%08x)\n",
				   rb);
			return -EIO;
		}
	}

	usleep_range(20, 50);
	return 0;
}

static void
gp100_clk_powerdown_gpcpll_locked(struct gp100_clk *clk)
{
	struct nvkm_device *device = clk->base.subdev.device;
	u32 cfg;

	if (!clk->gpcpll_writable)
		return;

	cfg = clk->boot_gpcpll_cfg &
	      ~(GP100_GPCPLL_CFG_ENABLE | GP100_GPCPLL_CFG_SYNC_MODE);
	cfg |= GP100_GPCPLL_CFG_IDDQ;
	nvkm_wr32(device, GP100_GPCPLL_CFG, cfg);
	(void)nvkm_rd32(device, GP100_GPCPLL_CFG);
}

static int
gp100_clk_apply_plan_locked(struct gp100_clk *clk,
			    const struct gp100_clk_plan *plan,
			    enum gp100_clk_apply_mode mode)
{
	struct nvkm_subdev *subdev = &clk->base.subdev;
	struct nvkm_device *device = subdev->device;
	u32 cfg, coeff, rb;
	int ret, us;

	if (!clk->gpc_writable || !clk->boot_saved)
		return -EOPNOTSUPP;

	if (mode == GP100_APPLY_AUTO && gp100_clk_is_pinned(&clk->base))
		return -EBUSY;
	if (mode == GP100_APPLY_GUARD && clk->cur_khz &&
	    plan->khz >= clk->cur_khz)
		return 0;

	if (plan->src == GP100_SRC_NAFLL) {
		ret = gp100_clk_restore_boot_locked(clk);
		if (ret)
			return ret;
		nvkm_debug(subdev, "GPC reclock -> boot NAFLL (%u kHz)\n",
			   plan->khz);
		return 0;
	}

	if (plan->src == GP100_SRC_SPPLL0) {
		ret = gp100_clk_park_sppll0_locked(clk, plan->ddiv);
		if (ret)
			return ret;
		gp100_clk_powerdown_gpcpll_locked(clk);
		WRITE_ONCE(clk->reclocked, true);
		WRITE_ONCE(clk->cur_khz, plan->khz);
		nvkm_debug(subdev,
			   "GPC reclock -> SPPLL0 ddiv=%u (%u kHz, core %u MHz)\n",
			   plan->ddiv, plan->khz, plan->khz / 2000);
		return 0;
	}

	if (!clk->gpcpll_writable)
		return -EOPNOTSUPP;

	/* Park cleanly on SPPLL0 (ddiv=0 = full SPPLL0) while reprogramming GPCPLL. */
	ret = gp100_clk_park_sppll0_locked(clk, 0);
	if (ret)
		return ret;
	WRITE_ONCE(clk->reclocked, true);
	WRITE_ONCE(clk->cur_khz, clk->sppll0_khz);

	coeff = ((u32)plan->pll_p << 16) | ((u32)plan->pll_n << 8) | plan->pll_m;
	cfg = (clk->boot_gpcpll_cfg & ~(GP100_GPCPLL_CFG_ENABLE |
					GP100_GPCPLL_CFG_IDDQ |
					GP100_GPCPLL_CFG_SYNC_MODE)) |
	      GP100_GPCPLL_CFG_EN_LCKDET;
	nvkm_wr32(device, GP100_GPCPLL_CFG, cfg);
	nvkm_wr32(device, GP100_GPCPLL_COEFF, coeff);
	nvkm_wr32(device, GP100_GPCPLL_CFG, cfg | GP100_GPCPLL_CFG_ENABLE);

	for (us = 0; us < GP100_GPCPLL_LOCK_TIMEOUT_US; us += 20) {
		if (nvkm_rd32(device, GP100_GPCPLL_CFG) & GP100_GPCPLL_CFG_LOCK)
			break;
		usleep_range(20, 40);
	}
	if (!(nvkm_rd32(device, GP100_GPCPLL_CFG) & GP100_GPCPLL_CFG_LOCK)) {
		nvkm_warn(subdev,
			  "GPCPLL lock timeout for M=%u N=%u P=%u; staying on SPPLL0\n",
			  plan->pll_m, plan->pll_n, plan->pll_p);
		gp100_clk_powerdown_gpcpll_locked(clk);
		return -ETIMEDOUT;
	}

	nvkm_wr32(device, GP100_GPCPLL_CFG,
		  cfg | GP100_GPCPLL_CFG_ENABLE | GP100_GPCPLL_CFG_SYNC_MODE);
	(void)nvkm_rd32(device, GP100_GPCPLL_CFG);

	nvkm_wr32(device, GP100_TRIM_SYS_SEL_VCO,
		  clk->boot_sel_vco | GP100_TRIM_SYS_SEL_VCO_GPC);
	rb = nvkm_rd32(device, GP100_TRIM_SYS_SEL_VCO);
	if (!(rb & GP100_TRIM_SYS_SEL_VCO_GPC)) {
		nvkm_error(subdev,
			   "failed to set GPC SEL_VCO (0x%08x); staying on SPPLL0\n",
			   rb);
		gp100_clk_powerdown_gpcpll_locked(clk);
		return -EIO;
	}

	WRITE_ONCE(clk->cur_khz, plan->khz);
	usleep_range(20, 50);

	nvkm_debug(subdev,
		   "GPC reclock -> GPCPLL M=%u N=%u P=%u (%u kHz, core %u MHz)\n",
		   plan->pll_m, plan->pll_n, plan->pll_p,
		   plan->khz, plan->khz / 2000);
	return 0;
}

void
gp100_clk_enforce_guard(struct nvkm_clk *base)
{
	struct gp100_clk *clk = gp100_clk(base);
	struct nvkm_device *device = base->subdev.device;
	struct nvkm_bios *bios = device->bios;
	struct gp100_clk_plan plan;
	u32 cur_khz, ceiling_khz = 0;
	int temp = 50, uv = -ENODEV;
	bool need_stepdown = false;

	mutex_lock(&clk->lock);

	if (!clk->gpc_writable || !clk->sppll0_khz || !clk->boot_saved)
		goto out_unlock;
	if (!clk->reclocked && !gp100_clk_is_pinned(base))
		goto out_unlock;

	cur_khz = clk->cur_khz;

	if (device->therm) {
		temp = nvkm_therm_temp_get(device->therm);
		if (temp < 0 || temp >= clk->therm_throttle_c)
			need_stepdown = true;
	}

	if (!need_stepdown) {
		if (device->volt)
			uv = nvkm_volt_get(device->volt);
		if (!bios || uv <= 0 ||
		    nvbios_vfe_gpc_max_khz(bios, uv, temp, &ceiling_khz)) {
			need_stepdown = true;
		} else {
			ceiling_khz = gp100_clk_hw_ceiling_khz(clk,
							       ceiling_khz);
			if (cur_khz > ceiling_khz)
				need_stepdown = true;
		}
	}

	if (need_stepdown &&
	    !gp100_clk_plan_gpc_locked(clk, cur_khz ? cur_khz : clk->sppll0_khz,
				       &plan))
		gp100_clk_apply_plan_locked(clk, &plan, GP100_APPLY_GUARD);

out_unlock:
	mutex_unlock(&clk->lock);
}

static void
gp100_clk_guard_work(struct work_struct *work)
{
	struct gp100_clk *clk = container_of(work, struct gp100_clk,
					     guard_work.work);

	if (!READ_ONCE(clk->guard_active))
		return;

	gp100_clk_enforce_guard(&clk->base);

	if (READ_ONCE(clk->guard_active))
		schedule_delayed_work(&clk->guard_work,
				      msecs_to_jiffies(GP100_GUARD_POLL_MS));
}

static void
gp100_clk_update_pstates(struct gp100_clk *clk)
{
	struct nvkm_clk *base = &clk->base;
	struct nvkm_bios *bios = base->subdev.device->bios;
	struct nvkm_pstate *pstate;
	struct nvbios_perfE perfE;
	struct nvbios_perfS perfS;
	int idx = 0;

	if (!bios || !clk->hw_max_khz)
		return;

	list_for_each_entry(pstate, &base->states, head) {
		u8 ver, hdr, cnt, len, sver, shdr;
		u32 data, subd, hi;

		data = nvbios_perfEp(bios, idx++, &ver, &hdr, &cnt, &len,
				     &perfE);
		if (!data || ver < 0x50)
			continue;

		sver = ver;
		shdr = hdr;
		subd = nvbios_perfSp(bios, data, 0x00, &sver, &shdr, cnt, len,
				     &perfS);
		if (!subd || !perfS.v50.max)
			continue;

		hi = min(perfS.v50.max, clk->hw_max_khz);
		if (hi > pstate->base.domain[nv_clk_src_gpc])
			pstate->base.domain[nv_clk_src_gpc] = hi;
	}
}

static int
gp100_clk_init(struct nvkm_clk *base)
{
	struct gp100_clk *clk = gp100_clk(base);
	struct nvkm_subdev *subdev = &base->subdev;
	struct nvkm_device *device = subdev->device;
	struct nvkm_bios *bios = device->bios;
	int uv = -ENODEV;
	int temp = 50;
	u32 plm;

	base->astate = base->state_nr ? base->state_nr - 1 : 0;
	base->dstate = 0;
	base->pstate = -1;

	plm = nvkm_rd32(device, GP100_TRIM_GPC_BCAST_PLM);
	clk->gpc_writable = !!(plm & GP100_TRIM_PLM_W_L0);
	clk->sppll0_khz = gp100_clk_read_sppll0(device);
	clk->therm_throttle_c = gp100_clk_therm_limit_c(device);

	if (!clk->boot_saved) {
		clk->boot_nafll_sel = nvkm_rd32(device, GP100_TRIM_GPC_NAFLL_SEL);
		clk->boot_alt_src = nvkm_rd32(device, GP100_TRIM_GPC_ALT_SRC);
		clk->boot_alt_div = nvkm_rd32(device, GP100_TRIM_GPC_ALT_DIV);
		clk->boot_sel_vco = nvkm_rd32(device, GP100_TRIM_SYS_SEL_VCO);
		clk->boot_gpcpll_cfg = nvkm_rd32(device, GP100_GPCPLL_CFG);
		clk->boot_gpcpll_coeff = nvkm_rd32(device, GP100_GPCPLL_COEFF);
		clk->boot_gpc_khz = gp100_clk_read(base, nv_clk_src_gpc);
		clk->boot_saved = true;
	}
	WRITE_ONCE(clk->cur_khz, clk->boot_gpc_khz);

	if (bios && !nvbios_pll_parse(bios, GP100_GPCPLL_CFG, &clk->gpcpll)) {
		clk->gpcpll_valid = true;
		nvkm_debug(subdev,
			   "GPCPLL: ref=%u kHz VCO=%u..%u kHz M=%u..%u N=%u..%u P=%u..%u\n",
			   clk->gpcpll.refclk,
			   clk->gpcpll.vco1.min_freq, clk->gpcpll.vco1.max_freq,
			   clk->gpcpll.vco1.min_m, clk->gpcpll.vco1.max_m,
			   clk->gpcpll.vco1.min_n, clk->gpcpll.vco1.max_n,
			   clk->gpcpll.min_p, clk->gpcpll.max_p);
	}
	clk->gpcpll_writable = clk->gpc_writable && clk->gpcpll_valid &&
			       !!(nvkm_rd32(device, GP100_TRIM_SYS_PLM_0) &
				  GP100_TRIM_PLM_W_L0);

	if (device->therm) {
		int t = nvkm_therm_temp_get(device->therm);

		if (t > 0 && t < 120)
			temp = t;
	}
	base->temp = temp;

	if (device->volt)
		uv = nvkm_volt_get(device->volt);

	if (bios && uv > 0 &&
	    !nvbios_vfe_gpc_max_khz(bios, uv, temp, &clk->vfe_max_khz)) {
		clk->hw_max_khz = 0;
		if (clk->gpc_writable && clk->sppll0_khz) {
			u32 ceiling_khz = gp100_clk_hw_ceiling_khz(clk,
								   clk->vfe_max_khz);
			u32 sppll_cap = min(clk->sppll0_khz, ceiling_khz);
			u32 sppll_max = gp100_clk_select_sppll0_khz(clk->sppll0_khz,
								    sppll_cap,
								    GP100_GPC2CLK_MIN_KHZ,
								    NULL);
			u32 pll_max = 0;
			u32 boot_max = (clk->boot_gpc_khz >= GP100_GPC2CLK_MIN_KHZ &&
					clk->boot_gpc_khz <= ceiling_khz)
				       ? clk->boot_gpc_khz : 0;

			if (clk->gpcpll_writable && ceiling_khz > clk->sppll0_khz)
				pll_max = gp100_clk_select_gpcpll_khz(&clk->gpcpll,
								      ceiling_khz,
								      clk->sppll0_khz + 1,
								      NULL, NULL,
								      NULL);

			clk->hw_max_khz = max3(sppll_max, pll_max, boot_max);
		}

		if (clk->hw_max_khz >= GP100_GPC2CLK_MIN_KHZ) {
			base->allow_reclock = true;
			gp100_clk_update_pstates(clk);
		} else {
			clk->hw_max_khz = 0;
			base->allow_reclock = false;
		}

		nvkm_info(subdev,
			  "GPC VFE ceiling @ %d uV, %d C (therm limit %d C): %u kHz (core %u MHz), SPPLL0=%u kHz, GPCPLL=%s, reclock %s (max core %u MHz)\n",
			  uv, temp, clk->therm_throttle_c,
			  clk->vfe_max_khz, clk->vfe_max_khz / 2000,
			  clk->sppll0_khz,
			  clk->gpcpll_writable ? "enabled" : "unavailable",
			  base->allow_reclock ? "enabled" : "disabled",
			  clk->hw_max_khz / 2000);
	} else {
		base->allow_reclock = false;
	}

	if (base->allow_reclock) {
		WRITE_ONCE(clk->guard_active, true);
		schedule_delayed_work(&clk->guard_work,
				      msecs_to_jiffies(GP100_GUARD_POLL_MS));
		gp100_devfreq_init(base, &clk->devfreq);
		if (gp100_clk_is_pinned(base))
			nvkm_clk_pwrsrc(device);
	}

	return 0;
}

static void
gp100_clk_fini(struct nvkm_clk *base)
{
	struct gp100_clk *clk = gp100_clk(base);

	gp100_devfreq_fini(base, &clk->devfreq);
	WRITE_ONCE(clk->guard_active, false);
	cancel_delayed_work_sync(&clk->guard_work);
	gp100_clk_restore_boot(clk);
}

static int
gp100_clk_calc(struct nvkm_clk *base, struct nvkm_cstate *cstate)
{
	struct gp100_clk *clk = gp100_clk(base);
	u32 req_khz = cstate->domain[nv_clk_src_gpc];
	struct gp100_clk_plan plan;
	int ret = 0;

	mutex_lock(&clk->lock);
	clk->staged_valid = false;
	if (req_khz) {
		ret = gp100_clk_plan_gpc_locked(clk, req_khz, &plan);
		if (!ret) {
			clk->staged_req_khz = req_khz;
			clk->staged_valid = true;
		}
	}
	mutex_unlock(&clk->lock);
	return ret;
}

static int
gp100_clk_prog(struct nvkm_clk *base)
{
	struct gp100_clk *clk = gp100_clk(base);
	struct gp100_clk_plan plan;
	u32 req_khz;
	int ret;

	mutex_lock(&clk->lock);
	if (!clk->staged_valid) {
		mutex_unlock(&clk->lock);
		return 0;
	}
	req_khz = clk->staged_req_khz;
	clk->staged_valid = false;

	ret = gp100_clk_plan_gpc_locked(clk, req_khz, &plan);
	if (!ret)
		ret = gp100_clk_apply_plan_locked(clk, &plan,
						  GP100_APPLY_MANUAL);
	mutex_unlock(&clk->lock);
	return ret;
}

static void
gp100_clk_tidy(struct nvkm_clk *base)
{
	struct gp100_clk *clk = gp100_clk(base);

	mutex_lock(&clk->lock);
	clk->staged_valid = false;
	mutex_unlock(&clk->lock);
}

int
gp100_clk_set_gpc_khz(struct nvkm_clk *base, u32 gpc2_khz, u32 *actual_khz)
{
	struct gp100_clk *clk = gp100_clk(base);
	struct gp100_clk_plan plan;
	int ret;

	mutex_lock(&clk->lock);

	if (gp100_clk_is_pinned(base)) {
		mutex_unlock(&clk->lock);
		return -EBUSY;
	}

	ret = gp100_clk_plan_gpc_locked(clk, gpc2_khz, &plan);
	if (!ret)
		ret = gp100_clk_apply_plan_locked(clk, &plan, GP100_APPLY_AUTO);

	mutex_unlock(&clk->lock);

	if (!ret && actual_khz)
		*actual_khz = plan.khz;

	return ret;
}

u32
gp100_clk_boot_gpc_khz(struct nvkm_clk *base)
{
	return gp100_clk(base)->boot_gpc_khz;
}

u32
gp100_clk_sppll0_khz(struct nvkm_clk *base)
{
	return gp100_clk(base)->sppll0_khz;
}

u32
gp100_clk_max_gpc_khz(struct nvkm_clk *base)
{
	return gp100_clk(base)->hw_max_khz;
}

u32
gp100_clk_round_gpc_khz(struct nvkm_clk *base, u32 target_khz)
{
	struct gp100_clk *clk = gp100_clk(base);

	if (clk->gpcpll_writable && target_khz > clk->sppll0_khz) {
		u32 pll = gp100_clk_select_gpcpll_khz(&clk->gpcpll, target_khz,
						      clk->sppll0_khz + 1,
						      NULL, NULL, NULL);
		if (pll)
			return pll;
	}

	return gp100_clk_select_sppll0_khz(clk->sppll0_khz, target_khz,
					   GP100_GPC2CLK_MIN_KHZ, NULL);
}

struct gp100_devfreq *
gp100_clk_get_devfreq(struct nvkm_clk *base)
{
	return gp100_clk(base)->devfreq;
}

/*
 * Domain indices follow Pascal VBIOS Clock Table 1.0 (HAL 0x02):
 *   0=gpc2clk, 1=xbar2clk, 2=mclk, 3=sys2clk, 4=hub2clk, 5=nvdclk,
 *   6=pwrclk, 7=dispclk, 8=pciegenclk.
 */
static const struct nvkm_clk_func
gp100_clk = {
	.init = gp100_clk_init,
	.fini = gp100_clk_fini,
	.read = gp100_clk_read,
	.calc = gp100_clk_calc,
	.prog = gp100_clk_prog,
	.tidy = gp100_clk_tidy,
	.domains = {
		{ nv_clk_src_crystal, 0xff },
		{ nv_clk_src_href, 0xff },
		{ nv_clk_src_gpc, 0x00,
		  NVKM_CLK_DOM_FLAG_CORE | NVKM_CLK_DOM_FLAG_VPSTATE,
		  "core", 2000 },
		{ nv_clk_src_rop, 0x01, NVKM_CLK_DOM_FLAG_CORE, "xbar", 2000 },
		{ nv_clk_src_mem, 0x02, 0, "memory", 1000 },
		{ nv_clk_src_hubk07, 0x03, NVKM_CLK_DOM_FLAG_CORE, "sys", 2000 },
		{ nv_clk_src_max }
	}
};

int
gp100_clk_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
	      struct nvkm_clk **pclk)
{
	struct gp100_clk *clk;
	bool allow_reclock;

	clk = kzalloc_obj(*clk);
	if (!clk)
		return -ENOMEM;

	mutex_init(&clk->lock);
	INIT_DELAYED_WORK(&clk->guard_work, gp100_clk_guard_work);
	*pclk = &clk->base;

	allow_reclock = gp100_clk_read_sppll0(device) != 0;

	return nvkm_clk_ctor(&gp100_clk, device, type, inst, allow_reclock,
			     &clk->base);
}
