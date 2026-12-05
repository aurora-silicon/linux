/*
 * Copyright 2013 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Ben Skeggs
 */
#include "ram.h"

#include <linux/delay.h>

#include <subdev/bios.h>
#include <subdev/bios/bit.h>
#include <subdev/bios/init.h>
#include <subdev/bios/perf.h>
#include <subdev/bios/pll.h>
#include <subdev/bios/ramcfg.h>
#include <subdev/bios/rammap.h>

#define GP100_REFMPLL_REG		0x132020
#define GP100_REFMPLL_COEFF		0x132024
#define GP100_REFMPLL_CFG2		0x132028
#define GP100_REFMPLL_CFG3		0x13202c
#define GP100_REFMPLL_SSD0		0x132030
#define GP100_REFMPLL_SSD1		0x132034
#define GP100_TRIM_FBPA_CNTR_CFG	0x132128
#define GP100_TRIM_FBPA_CNTR_CNT	0x13212c
#define GP100_TRIM_MCLK_PLL_LOCK	0x137390
#define GP100_TRIM_MCLK_EC		0x1373ec
#define GP100_TRIM_MCLK_SEL		0x1373f4

#define GP100_PPWR_OUTPUT_SET		0x10a7e0
#define GP100_PPWR_OUTPUT_CLR		0x10a7e4
#define GP100_PPWR_OUTPUT_STAT		0x10a7c4
#define GP100_PPWR_FB_PAUSE		BIT(2)

#define GP100_FBPA_MAX_PARTS		8
#define GP100_FBPA_STRIDE		0x4000
#define GP100_FBPA_TRAIN_CMD_GDDR5X	0x800a0000U
#define GP100_BIOS_MCLK_DOMAIN		0x02

struct gp100_ram_vbios_cfg {
	u32 tregs[10];
	u32 mr0;
	u32 mr8;
	u8  tidx;
	u8  bank;
	u8  flags1;
	u8  flags7;
	u8  t2c_3f;
	u8  t2c_1fc0;
	u8  t30_f8;
};

struct gp100_refmpll_plan {
	u8  m;
	u8  n;
	u8  p;
	u32 vco_khz;
	u32 out_khz;
};

static bool
gp100_ram_poll_mask(struct nvkm_device *device, u32 reg, u32 mask, u32 val,
		    unsigned int timeout_us)
{
	unsigned int i;

	for (i = 0; i < timeout_us; i += 5) {
		if ((nvkm_rd32(device, reg) & mask) == val)
			return true;
		udelay(5);
	}
	return (nvkm_rd32(device, reg) & mask) == val;
}

static u32
gp100_ram_measure_mclk_mhz(struct nvkm_device *device)
{
	u32 save = nvkm_rd32(device, GP100_TRIM_FBPA_CNTR_CFG);
	u32 cnt;
	int i;

	nvkm_wr32(device, GP100_TRIM_FBPA_CNTR_CFG, BIT(24));
	for (i = 0; i < 20; i++) {
		usleep_range(5, 10);
		if (!nvkm_rd32(device, GP100_TRIM_FBPA_CNTR_CNT))
			break;
	}
	nvkm_wr32(device, GP100_TRIM_FBPA_CNTR_CFG,
		  BIT(20) | BIT(16) | 2700 | 0x30000000);
	usleep_range(200, 300);
	cnt = nvkm_rd32(device, GP100_TRIM_FBPA_CNTR_CNT) & 0x000fffff;
	nvkm_wr32(device, GP100_TRIM_FBPA_CNTR_CFG, BIT(24));
	nvkm_wr32(device, GP100_TRIM_FBPA_CNTR_CFG, save);
	return (cnt * 40) / 1000;
}

static void
gp100_ram_fb_flush(struct nvkm_device *device)
{
	nvkm_wr32(device, 0x070000, 0x00000001);
	gp100_ram_poll_mask(device, 0x070000, 0x00000002, 0, 20000);
}

static int
gp100_ram_plan_refmpll(const struct nvbios_pll *lim, u32 target_khz,
		       struct gp100_refmpll_plan *plan)
{
	u32 best_err = U32_MAX;
	u32 p, m;
	bool found = false;

	if (!lim->refclk || !target_khz || !lim->min_p || !lim->vco1.min_m)
		return -EINVAL;
	if (lim->vco1.min_freq > lim->vco1.max_freq)
		return -EINVAL;

	for (p = lim->min_p; p <= lim->max_p; p++) {
		u64 want_vco = (u64)target_khz * p;

		if (want_vco < lim->vco1.min_freq ||
		    want_vco > lim->vco1.max_freq)
			continue;

		for (m = lim->vco1.min_m; m <= lim->vco1.max_m && m <= 2; m++) {
			u32 upd = lim->refclk / m;
			u32 n, vco, actual, err;

			if (!upd)
				continue;
			n = DIV_ROUND_CLOSEST_ULL(want_vco, upd);
			if (n < lim->vco1.min_n || n > lim->vco1.max_n)
				continue;
			vco = upd * n;
			if (vco < lim->vco1.min_freq ||
			    vco > lim->vco1.max_freq)
				continue;
			actual = vco / p;
			err = actual > target_khz ?
			      actual - target_khz : target_khz - actual;
			if (!found || err < best_err) {
				best_err = err;
				plan->m = m;
				plan->n = n;
				plan->p = p;
				plan->vco_khz = vco;
				plan->out_khz = actual;
				found = true;
			}
		}
	}

	return found ? 0 : -ERANGE;
}

static int
gp100_ram_vbios_timing(struct nvkm_subdev *subdev, u32 target_mhz,
		       u32 cur_mr0, u32 cur_mr8,
		       struct gp100_ram_vbios_cfg *cfg)
{
	struct nvkm_bios *bios = subdev->device->bios;
	struct bit_entry bit_p;
	u8 ver, hdr, cnt, len, snr, ssz;
	u8 tver, thdr, telen, tcnt, strap, tidx = 0xff;
	u8 scripts_cnt = 0;
	u32 rbase, tbase, te, script_off = 0, scripts_ptr = 0;
	u16 t2c;
	u8 t30;
	bool bank_found = false;
	int wl, cl, wr, i;

	memset(cfg, 0, sizeof(*cfg));

	rbase = nvbios_rammapTe(bios, &ver, &hdr, &cnt, &len, &snr, &ssz);
	if (!rbase || ver != 0x11 || !cnt || !snr || hdr < 0x15)
		return -ENOENT;

	scripts_ptr = nvbios_rd32(bios, rbase + 0x10);
	scripts_cnt = nvbios_rd08(bios, rbase + 0x14);

	strap = nvbios_ramcfg_index(subdev);
	if (strap >= snr)
		return -EINVAL;

	for (i = 0; i < cnt; i++) {
		u32 e = rbase + hdr + i * (len + snr * ssz);
		u16 lo = nvbios_rd16(bios, e + 0);
		u16 hi = nvbios_rd16(bios, e + 2);

		if (hi && target_mhz >= lo && target_mhz <= hi) {
			u32 se = e + len + strap * ssz;

			script_off = nvbios_rd32(bios, e + 4);
			tidx = nvbios_rd08(bios, se + 0);
			if (ssz > 1)
				cfg->flags1 = nvbios_rd08(bios, se + 1);
			if (ssz > 7)
				cfg->flags7 = nvbios_rd08(bios, se + 7);
			break;
		}
	}
	if (tidx == 0xff)
		return -ERANGE;

	/* Reject HIGH-speed DRAMPLL/QDR entries (ramcfg_11_07_08 = 1). */
	if (cfg->flags7 & 0x08)
		return -EOPNOTSUPP;

	for (i = 0; i < scripts_cnt; i++) {
		if (nvbios_rd32(bios, scripts_ptr + i * 4) == script_off) {
			cfg->bank = i;
			bank_found = true;
			break;
		}
	}
	if (!bank_found || cfg->bank >= 16)
		return -ENOENT;

	if (bit_entry(bios, 'P', &bit_p) || bit_p.version != 2)
		return -ENOENT;

	tbase = nvbios_rd32(bios, bit_p.offset + 8);
	if (!tbase)
		return -ENOENT;

	tver = nvbios_rd08(bios, tbase + 0);
	thdr = nvbios_rd08(bios, tbase + 1);
	telen = nvbios_rd08(bios, tbase + 2);
	tcnt = nvbios_rd08(bios, tbase + 5);
	if (!tcnt)
		tcnt = nvbios_rd08(bios, tbase + 3);
	if (tver != 0x20 || telen < 0x33 || tidx >= tcnt)
		return -EINVAL;

	te = tbase + thdr + tidx * telen;
	cfg->tregs[0] = nvbios_rd32(bios, te + 0x00); /* 0x9a0290 */
	cfg->tregs[1] = nvbios_rd32(bios, te + 0x04); /* 0x9a0294 */
	cfg->tregs[2] = nvbios_rd32(bios, te + 0x08); /* 0x9a0298 */
	cfg->tregs[3] = nvbios_rd32(bios, te + 0x0c); /* 0x9a029c */
	cfg->tregs[4] = nvbios_rd32(bios, te + 0x10); /* 0x9a02a0 */
	cfg->tregs[5] = nvbios_rd32(bios, te + 0x14); /* 0x9a02a4 */
	cfg->tregs[6] = nvbios_rd32(bios, te + 0x18); /* 0x9a02a8 */
	cfg->tregs[7] = nvbios_rd32(bios, te + 0x1c); /* 0x9a02ac */
	cfg->tregs[8] = nvbios_rd32(bios, te + 0x20); /* 0x9a02cc */
	cfg->tregs[9] = nvbios_rd32(bios, te + 0x28); /* 0x9a0248 */

	t2c = nvbios_rd16(bios, te + 0x2c);
	t30 = nvbios_rd08(bios, te + 0x30);
	cfg->t2c_3f = t2c & 0x003f;
	cfg->t2c_1fc0 = (t2c & 0x1fc0) >> 6;
	cfg->t30_f8 = (t30 & 0xf8) >> 3;
	cfg->tidx = tidx;

	wl = (cfg->tregs[1] & 0x00000f80) >> 7;
	cl = cfg->tregs[1] & 0x0000001f;
	wr = (cfg->tregs[2] & 0x007f0000) >> 16;
	if (wl < 1 || wl > 7 || cl < 5 || cl > 36 || wr < 4 || wr > 35)
		return -EINVAL;
	cl -= 5;
	wr -= 4;

	cfg->mr0 = (cur_mr0 & ~0x00000f7fU) |
		   ((wr & 0x0f) << 8) | ((cl & 0x0f) << 3) | (wl & 0x07);
	cfg->mr8 = (cur_mr8 & ~0x00000003U) |
		   ((wr & 0x10) >> 3) | ((cl & 0x10) >> 4);
	return 0;
}

static void
gp100_ram_write_timings(struct nvkm_device *device,
			const struct gp100_ram_vbios_cfg *cfg)
{
	u32 t24c_hi = (cfg->tregs[9] & 0x7f000000) >> 24;
	u32 t24c;

	if (t24c_hi < cfg->t2c_1fc0)
		t24c_hi = cfg->t2c_1fc0;
	t24c = (nvkm_rd32(device, 0x9a024c) & ~0x7f000000U) | (t24c_hi << 24);

	nvkm_wr32(device, 0x9a0248, cfg->tregs[9]);
	nvkm_wr32(device, 0x9a0290, cfg->tregs[0]);
	nvkm_wr32(device, 0x9a0294, cfg->tregs[1]);
	nvkm_wr32(device, 0x9a0298, cfg->tregs[2]);
	nvkm_wr32(device, 0x9a029c, cfg->tregs[3]);
	nvkm_wr32(device, 0x9a02a0, cfg->tregs[4]);
	nvkm_wr32(device, 0x9a02a4, cfg->tregs[5]);
	nvkm_wr32(device, 0x9a02a8, cfg->tregs[6]);
	nvkm_wr32(device, 0x9a02ac, cfg->tregs[7]);
	nvkm_wr32(device, 0x9a02cc, cfg->tregs[8]);
	nvkm_mask(device, 0x9a0250, 0x000003f0, cfg->t2c_3f << 4);
	nvkm_wr32(device, 0x9a024c, t24c);
	nvkm_mask(device, 0x9a0224, 0x001f0000, cfg->t30_f8 << 16);
}

static bool
gp100_ram_train_partitions(struct nvkm_device *device, u32 fbpa_mask, u32 cmd)
{
	bool ok = true;
	int i;

	for (i = 0; i < GP100_FBPA_MAX_PARTS; i++) {
		if (!(fbpa_mask & BIT(i)))
			continue;
		nvkm_wr32(device, 0x900910 + i * GP100_FBPA_STRIDE, cmd);
		nvkm_wr32(device, 0x900914 + i * GP100_FBPA_STRIDE, cmd);
	}
	for (i = 0; i < GP100_FBPA_MAX_PARTS; i++) {
		if (!(fbpa_mask & BIT(i)))
			continue;
		if (!gp100_ram_poll_mask(device,
					 0x900974 + i * GP100_FBPA_STRIDE,
					 0x0000000f, 0, 50000))
			ok = false;
	}
	return ok;
}

static bool
gp100_ram_switch_refmpll(struct nvkm_device *device, u32 fbpa_mask,
			 const struct gp100_ram_vbios_cfg *cfg,
			 u32 target_coeff, u32 target_ssd0, u32 target_ssd1,
			 u32 saved_200, u32 saved_090, u32 saved_670,
			 u32 saved_830, u32 base_824, u32 cur_mr0, u32 cur_mr8,
			 bool *pll_ok)
{
	u32 d808 = 0;
	u32 bval = (cfg->bank << 4) | cfg->bank;
	bool train_ok;

	/* Pre-PLL FBIO DIGDLL reset (preserving card's own bit 18). */
	nvkm_wr32(device, 0x9a0698, 0x00000000);
	nvkm_wr32(device, 0x9a069c, 0x00000000);
	nvkm_wr32(device, 0x9a0824, base_824 | 0x00030000);
	nvkm_wr32(device, 0x9a1f38, 0x00010000);
	nvkm_wr32(device, 0x9a1f34, 0x00010000);
	nvkm_wr32(device, 0x9a0d34, 0x00000000);
	nvkm_wr32(device, 0x9a0824, base_824 | 0x800b0000);
	nvkm_wr32(device, 0x9a0824, base_824 | 0x00030000);

	/* Reprogram REFMPLL while bypassed. */
	nvkm_wr32(device, GP100_TRIM_MCLK_SEL, 0x00010011);
	nvkm_wr32(device, GP100_TRIM_MCLK_SEL, 0x00010010);
	nvkm_wr32(device, GP100_TRIM_MCLK_SEL, 0x00010000);
	nvkm_wr32(device, GP100_REFMPLL_REG, 0x20030000);
	nvkm_wr32(device, 0x137320, 0x00000000);
	nvkm_wr32(device, GP100_REFMPLL_SSD0, target_ssd0);
	nvkm_wr32(device, GP100_REFMPLL_SSD1, target_ssd1);
	nvkm_wr32(device, GP100_REFMPLL_COEFF, target_coeff);
	nvkm_wr32(device, GP100_REFMPLL_CFG3, 0x00000100);
	nvkm_wr32(device, GP100_REFMPLL_CFG2, 0x10080010);
	nvkm_wr32(device, GP100_REFMPLL_REG, 0x20030001);
	*pll_ok = gp100_ram_poll_mask(device, GP100_TRIM_MCLK_PLL_LOCK,
				      0x00020000, 0x00020000, 50000);
	if (!*pll_ok)
		return false;
	nvkm_wr32(device, GP100_REFMPLL_CFG3, 0x00000300);
	nvkm_wr32(device, GP100_REFMPLL_CFG2, 0x10040010);
	nvkm_wr32(device, GP100_TRIM_MCLK_SEL, 0x00010100);
	nvkm_wr32(device, GP100_TRIM_MCLK_SEL, 0x00010110);
	nvkm_wr32(device, GP100_TRIM_MCLK_EC, 0x00010000);
	nvkm_wr32(device, GP100_TRIM_MCLK_SEL, 0x00010111);
	nvkm_wr32(device, GP100_TRIM_MCLK_SEL, 0x00000111);

	/* Select VBIOS shadow bank and release FBIO DIGDLL to re-lock. */
	nvkm_wr32(device, 0x9a065c, bval);
	nvkm_wr32(device, 0x9a0670, saved_670 | 0x80000000);
	nvkm_wr32(device, 0x9a0698, 0x00000000);
	nvkm_wr32(device, 0x9a069c, 0x00000000);
	nvkm_wr32(device, 0x9a0ed4, 0x40000000);
	nvkm_wr32(device, 0x9a0ed4, 0x00000000);
	nvkm_wr32(device, 0x9a0824, base_824);
	udelay(15);
	nvkm_wr32(device, 0x9a0670, saved_670);

	/* VBIOS-driven 0x9a0808 FBIO mode bits (matches ramgk104). */
	if (!(cfg->flags1 & 0x04))
		d808 |= 0x20200000;
	if (!(cfg->flags7 & 0x80))
		d808 |= 0x12800000;
	nvkm_mask(device, 0x9a0808, 0x33f00000, d808);

	gp100_ram_write_timings(device, cfg);

	/* Exit self-refresh and update GDDR5/GDDR5X MR0 and MR8. */
	nvkm_wr32(device, 0x9a0090, saved_090);
	udelay(5);
	nvkm_wr32(device, 0x9a0314, 0x00000001);
	nvkm_wr32(device, 0x9a0310, 0x00000001);
	nvkm_wr32(device, 0x9a0210, 0x80000000);
	udelay(2);

	if (cfg->mr0 != cur_mr0)
		nvkm_wr32(device, 0x9a0300, cfg->mr0);
	if (cfg->mr8 != cur_mr8)
		nvkm_wr32(device, 0x9a0354, cfg->mr8);
	udelay(2);

	nvkm_wr32(device, 0x9a0200, (saved_200 & ~0x00000800U) | 0x80000000);
	nvkm_wr32(device, 0x9a0318, 0x00000001);
	nvkm_wr32(device, 0x9a0200, saved_200 & ~0x00000800U);
	udelay(2);

	/* Execute FBPA link training and latch trained delays. */
	nvkm_wr32(device, 0x9a0830, saved_830 | 0x00000001);
	train_ok = gp100_ram_train_partitions(device, fbpa_mask,
					      GP100_FBPA_TRAIN_CMD_GDDR5X);
	udelay(1000);
	nvkm_wr32(device, 0x9a0830, saved_830 | 0x01000000);
	nvkm_wr32(device, 0x9a0830, saved_830);
	return train_ok;
}

static int
gp100_ram_select_vbios_target(struct nvkm_subdev *subdev,
			      const struct nvbios_pll *refmpll,
			      u32 cur_mr0, u32 cur_mr8, u32 *target_mhz,
			      struct gp100_refmpll_plan *plan,
			      struct gp100_ram_vbios_cfg *cfg)
{
	struct nvkm_bios *bios = subdev->device->bios;
	struct nvbios_perfE perfE;
	struct nvbios_perfS perfS;
	struct gp100_refmpll_plan cand_plan;
	struct gp100_ram_vbios_cfg cand_cfg;
	u32 best_mhz = 0;
	int idx = 0;

	while (true) {
		u8 ver, hdr, cnt, len, sver, shdr;
		u32 data, subd, mhz;

		data = nvbios_perfEp(bios, idx++, &ver, &hdr, &cnt, &len,
				     &perfE);
		if (!data)
			break;
		if (ver < 0x50)
			continue;

		sver = ver;
		shdr = hdr;
		subd = nvbios_perfSp(bios, data, GP100_BIOS_MCLK_DOMAIN,
				     &sver, &shdr, cnt, len, &perfS);
		if (!subd || !perfS.v50.nom)
			continue;

		mhz = perfS.v50.nom / 1000;
		if (mhz <= best_mhz)
			continue;
		if (gp100_ram_plan_refmpll(refmpll, mhz * 1000, &cand_plan))
			continue;
		if (gp100_ram_vbios_timing(subdev, mhz, cur_mr0, cur_mr8,
					   &cand_cfg))
			continue;

		best_mhz = mhz;
		*plan = cand_plan;
		*cfg = cand_cfg;
	}

	if (!best_mhz)
		return -ENOENT;

	*target_mhz = best_mhz;
	return 0;
}

static int
gp100_ram_boot_mclk(struct nvkm_ram *ram)
{
	struct nvkm_subdev *subdev = &ram->fb->subdev;
	struct nvkm_device *device = subdev->device;
	struct nvbios_pll refmpll;
	struct gp100_refmpll_plan plan;
	struct gp100_ram_vbios_cfg cfg, boot_cfg;
	u32 fbpa_mask = 0;
	u32 saved_200, saved_090, saved_coeff, saved_ssd0, saved_ssd1;
	u32 saved_670, saved_830, base_824, cur_mr0, cur_mr8;
	u32 mclk_before, mclk_after, target_mhz, target_coeff;
	bool pll_ok = false, train_ok = false;
	bool rb_pll_ok = false, rb_train_ok = false;
	bool resumed;
	int i, ret;

	if (device->chipset < 0x132 || device->chipset > 0x138)
		return 0;
	if (ram->type != NVKM_RAM_TYPE_GDDR5 &&
	    ram->type != NVKM_RAM_TYPE_GDDR5X)
		return 0;

	ret = nvbios_pll_parse(device->bios, GP100_REFMPLL_REG, &refmpll);
	if (ret) {
		nvkm_warn(subdev, "ram: REFMPLL VBIOS limits unavailable: %d\n",
			  ret);
		return 0;
	}

	cur_mr0 = nvkm_rd32(device, 0x9a0300);
	cur_mr8 = nvkm_rd32(device, 0x9a0354);
	ret = gp100_ram_select_vbios_target(subdev, &refmpll, cur_mr0, cur_mr8,
					    &target_mhz, &plan, &cfg);
	if (ret)
		return 0;

	mclk_before = gp100_ram_measure_mclk_mhz(device);
	if (!mclk_before) {
		nvkm_warn(subdev,
			  "ram: unable to measure boot MCLK; keeping stock clocks\n");
		return 0;
	}
	if (mclk_before + 25 >= plan.out_khz / 1000)
		return 0;

	ret = gp100_ram_vbios_timing(subdev, mclk_before,
				     cur_mr0, cur_mr8, &boot_cfg);
	if (ret) {
		nvkm_warn(subdev,
			  "ram: boot MCLK %u MHz VBIOS timing lookup failed (%d); keeping stock clocks\n",
			  mclk_before, ret);
		return 0;
	}

	for (i = 0; i < GP100_FBPA_MAX_PARTS; i++) {
		u32 v = nvkm_rd32(device, 0x900200 + i * GP100_FBPA_STRIDE);

		if ((v & 0xfff00000) != 0xbad00000)
			fbpa_mask |= BIT(i);
	}
	if (!fbpa_mask)
		return 0;

	saved_200 = nvkm_rd32(device, 0x9a0200);
	saved_090 = nvkm_rd32(device, 0x9a0090);
	saved_coeff = nvkm_rd32(device, GP100_REFMPLL_COEFF);
	saved_ssd0 = nvkm_rd32(device, GP100_REFMPLL_SSD0);
	saved_ssd1 = nvkm_rd32(device, GP100_REFMPLL_SSD1);
	saved_670 = nvkm_rd32(device, 0x9a0670);
	saved_830 = nvkm_rd32(device, 0x9a0830);
	base_824 = nvkm_rd32(device, 0x9a0824) & ~0x800b0000U;
	target_coeff = ((u32)plan.p << 16) | ((u32)plan.n << 8) | plan.m;

	gp100_ram_fb_flush(device);
	nvkm_wr32(device, GP100_PPWR_OUTPUT_SET, GP100_PPWR_FB_PAUSE);
	if (!gp100_ram_poll_mask(device, GP100_PPWR_OUTPUT_STAT,
				 GP100_PPWR_FB_PAUSE, GP100_PPWR_FB_PAUSE,
				 10000)) {
		nvkm_wr32(device, GP100_PPWR_OUTPUT_CLR, GP100_PPWR_FB_PAUSE);
		nvkm_warn(subdev, "ram: FB_PAUSE ACK timeout; aborting\n");
		return 0;
	}
	udelay(50);

	/* Enter DRAM self-refresh before reprogramming REFMPLL and FBPA. */
	nvkm_wr32(device, 0x9a0200, saved_200 & ~0x00000800U);
	nvkm_wr32(device, 0x9a0210, 0x00000000);
	udelay(2);
	nvkm_wr32(device, 0x9a0310, 0x00000001);
	udelay(2);
	nvkm_wr32(device, 0x9a0200, (saved_200 & ~0x00000800U) | 0x80000000);
	nvkm_wr32(device, 0x9a0314, 0x00000001);
	nvkm_wr32(device, 0x9a0200, saved_200 & ~0x00000800U);
	nvkm_wr32(device, 0x9a0090, 0x00000061);
	nvkm_wr32(device, 0x9a0090, 0xc000007f);
	udelay(5);

	train_ok = gp100_ram_switch_refmpll(device, fbpa_mask, &cfg,
					    target_coeff, 0x00000004,
					    0x00000000, saved_200, saved_090,
					    saved_670, saved_830, base_824,
					    cur_mr0, cur_mr8, &pll_ok);

	if (!pll_ok || !train_ok) {
		u32 rb_mr0 = nvkm_rd32(device, 0x9a0300);
		u32 rb_mr8 = nvkm_rd32(device, 0x9a0354);

		nvkm_warn(subdev,
			  "ram: boot MCLK %u MHz failed (pll_ok=%d train_ok=%d); rolling back to %u MHz\n",
			  target_mhz, pll_ok, train_ok, mclk_before);
		if (pll_ok) {
			nvkm_wr32(device, 0x9a0210, 0x00000000);
			udelay(2);
			nvkm_wr32(device, 0x9a0310, 0x00000001);
			udelay(2);
			nvkm_wr32(device, 0x9a0200,
				  (saved_200 & ~0x00000800U) | 0x80000000);
			nvkm_wr32(device, 0x9a0314, 0x00000001);
			nvkm_wr32(device, 0x9a0200, saved_200 & ~0x00000800U);
			nvkm_wr32(device, 0x9a0090, 0x00000061);
			nvkm_wr32(device, 0x9a0090, 0xc000007f);
			udelay(5);
		}
		rb_train_ok = gp100_ram_switch_refmpll(device, fbpa_mask,
						       &boot_cfg, saved_coeff,
						       saved_ssd0, saved_ssd1,
						       saved_200, saved_090,
						       saved_670, saved_830,
						       base_824, rb_mr0, rb_mr8,
						       &rb_pll_ok);
		if (!rb_pll_ok || !rb_train_ok) {
			nvkm_error(subdev,
				   "ram: rollback to %u MHz failed (pll_ok=%d train_ok=%d); keeping FB paused\n",
				   mclk_before, rb_pll_ok, rb_train_ok);
			return -EIO;
		}
	}

	nvkm_wr32(device, GP100_PPWR_OUTPUT_CLR, GP100_PPWR_FB_PAUSE);
	resumed = gp100_ram_poll_mask(device, GP100_PPWR_OUTPUT_STAT,
				      GP100_PPWR_FB_PAUSE, 0, 10000);
	nvkm_wr32(device, 0x9a0200, saved_200);
	if (!resumed) {
		nvkm_error(subdev, "ram: FB_PAUSE release ACK timeout\n");
		return -ETIMEDOUT;
	}

	mclk_after = gp100_ram_measure_mclk_mhz(device);
	nvkm_info(subdev,
		  "ram: boot MCLK %u -> %u MHz (target=%u MHz, REFMPLL M=%u N=%u P=%u, bank=%u, timing=%u, pll_ok=%d, train_ok=%d)\n",
		  mclk_before, mclk_after, target_mhz,
		  plan.m, plan.n, plan.p, cfg.bank, cfg.tidx,
		  pll_ok, train_ok);
	return 0;
}

int
gp100_ram_init(struct nvkm_ram *ram)
{
	struct nvkm_subdev *subdev = &ram->fb->subdev;
	struct nvkm_device *device = subdev->device;
	struct nvkm_bios *bios = device->bios;
	u8  ver, hdr, cnt, len, snr, ssz;
	u32 data;
	int i;

	/* run a bunch of tables from rammap table.  there's actually
	 * individual pointers for each rammap entry too, but, nvidia
	 * seem to just run the last two entries' scripts early on in
	 * their init, and never again.. we'll just run 'em all once
	 * for now.
	 *
	 * i strongly suspect that each script is for a separate mode
	 * (likely selected by 0x9a065c's lower bits?), and the
	 * binary driver skips the one that's already been setup by
	 * the init tables.
	 */
	data = nvbios_rammapTe(bios, &ver, &hdr, &cnt, &len, &snr, &ssz);
	if (!data || hdr < 0x15)
		return -EINVAL;

	cnt  = nvbios_rd08(bios, data + 0x14); /* guess at count */
	data = nvbios_rd32(bios, data + 0x10); /* guess u32... */
	if (cnt) {
		u32 save = nvkm_rd32(device, 0x9a065c) & 0x000000f0;

		for (i = 0; i < cnt; i++, data += 4) {
			if (i != save >> 4) {
				nvkm_mask(device, 0x9a065c, 0x000000f0, i << 4);
				nvbios_init(subdev, nvbios_rd32(bios, data));
			}
		}
		nvkm_mask(device, 0x9a065c, 0x000000f0, save);
	}

	nvkm_mask(device, 0x9a0584, 0x11000000, 0x00000000);
	nvkm_wr32(device, 0x10ecc0, 0xffffffff);
	nvkm_mask(device, 0x9a0160, 0x00000010, 0x00000010);

	return gp100_ram_boot_mclk(ram);
}

static u32
gp100_ram_probe_fbpa(struct nvkm_device *device, int fbpa)
{
	return nvkm_rd32(device, 0x90020c + (fbpa * 0x4000));
}

static const struct nvkm_ram_func
gp100_ram = {
	.upper = 0x1000000000ULL,
	.probe_fbp = gm107_ram_probe_fbp,
	.probe_fbp_amount = gm200_ram_probe_fbp_amount,
	.probe_fbpa_amount = gp100_ram_probe_fbpa,
	.init = gp100_ram_init,
};

int
gp100_ram_new(struct nvkm_fb *fb, struct nvkm_ram **pram)
{
	struct nvkm_ram *ram;

	if (!(ram = *pram = kzalloc_obj(*ram)))
		return -ENOMEM;

	return gf100_ram_ctor(&gp100_ram, fb, ram);
}
