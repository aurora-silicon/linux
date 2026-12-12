// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026 Aurora Silicon
 *
 * VBIOS NAFLL (FLL Descriptor Table v1.0) and ADC (VIN Descriptor Table v1.0)
 * parsers for Pascal (GP10x) AVFS clock initialization.
 */
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/string.h>

#include <subdev/bios.h>
#include <subdev/bios/bit.h>
#include <subdev/bios/nafll.h>

#define BIT_C_OFF_FLL_TABLE		0x10
#define BIT_C_OFF_VIN_TABLE		0x14

#define FLL_DESC_V10			0x10
#define FLL_DESC_HDR_V10_MIN_SIZE	4
#define FLL_DESC_HDR_V10_FULL_SIZE	6
#define FLL_DESC_ENTRY_V10_MIN_SIZE	15

#define VIN_DESC_V10			0x10
#define VIN_DESC_HDR_V10_MIN_SIZE	9
#define VIN_DESC_ENTRY_V10_MIN_SIZE	3

#define FLL_LUT_VSELECT_MASK		0x0003
#define FLL_LUT_HYST_MASK		0x003c
#define FLL_LUT_HYST_SHIFT		2

#define FLL_PARAMS_MDIV_MASK		0x001f
#define FLL_PARAMS_SKIP_PLDIV		BIT(5)

#define VIN_FLAGS0_CAL_REV_MASK		0x07
#define VIN_FLAGS0_DISABLE_CTRL		BIT(3)
#define VIN_FLAGS0_CAL_TYPE_MASK	0xf0
#define VIN_FLAGS0_CAL_TYPE_SHIFT	4

#define VIN_CAL_V10_SLOPE_FRAC_MASK	0x000001ffU
#define VIN_CAL_V10_SLOPE_INT_MASK	0x00003c00U
#define VIN_CAL_V10_SLOPE_INT_SHIFT	10
#define VIN_CAL_V10_INTCP_FRAC_MASK	0x0003c000U
#define VIN_CAL_V10_INTCP_FRAC_SHIFT	14
#define VIN_CAL_V10_INTCP_INT_MASK	0x0ffc0000U
#define VIN_CAL_V10_INTCP_INT_SHIFT	18

#define VIN_CAL_V20_OFFSET_MASK		0x0000007fU
#define VIN_CAL_V20_GAIN_MASK		0x00000f80U
#define VIN_CAL_V20_GAIN_SHIFT		7

static bool
nvbios_range_ok(struct nvkm_bios *bios, u32 off, u32 len)
{
	if (!bios || !bios->size || !off || !len)
		return false;
	if (off > bios->size || len > bios->size - off)
		return false;
	return true;
}

static u32
nvbios_bit_c_ptr(struct nvkm_bios *bios, u32 field_off)
{
	struct bit_entry bit_c;

	if (!bios || bit_entry(bios, 'C', &bit_c))
		return 0;
	if (bit_c.length < field_off + 4)
		return 0;
	if (!nvbios_range_ok(bios, bit_c.offset + field_off, 4))
		return 0;
	return nvbios_rd32(bios, bit_c.offset + field_off);
}

int
nvbios_vin_parse(struct nvkm_bios *bios, struct nvbios_vin_table *vin)
{
	u32 off, hdr_sz, ent_sz, ent_cnt, vin_cal;
	u8 ver, flags0, cal_type, i;

	if (!vin)
		return -EINVAL;

	memset(vin, 0, sizeof(*vin));
	if (!bios)
		return -EINVAL;

	off = nvbios_bit_c_ptr(bios, BIT_C_OFF_VIN_TABLE);
	if (!off)
		return -ENOENT;
	if (!nvbios_range_ok(bios, off, VIN_DESC_HDR_V10_MIN_SIZE))
		return -EINVAL;

	ver = nvbios_rd08(bios, off + 0);
	hdr_sz = nvbios_rd08(bios, off + 1);
	ent_sz = nvbios_rd08(bios, off + 2);
	ent_cnt = nvbios_rd08(bios, off + 3);
	if (ver != VIN_DESC_V10 || hdr_sz < VIN_DESC_HDR_V10_MIN_SIZE ||
	    ent_sz < VIN_DESC_ENTRY_V10_MIN_SIZE)
		return -EINVAL;
	if (ent_cnt > NVBIOS_VIN_MAX_ENTRIES)
		return -EINVAL;
	if (!nvbios_range_ok(bios, off, hdr_sz + ent_cnt * ent_sz))
		return -EINVAL;

	flags0 = nvbios_rd08(bios, off + 4);
	vin_cal = nvbios_rd32(bios, off + 5);

	cal_type = (flags0 & VIN_FLAGS0_CAL_TYPE_MASK) >>
		   VIN_FLAGS0_CAL_TYPE_SHIFT;

	vin->version = ver;
	vin->cal_rev = flags0 & VIN_FLAGS0_CAL_REV_MASK;
	vin->disable_allowed = !!(flags0 & VIN_FLAGS0_DISABLE_CTRL);
	vin->cal_type = cal_type;

	switch (cal_type) {
	case NVBIOS_VIN_CAL_TYPE_V10: {
		u32 s_int = (vin_cal & VIN_CAL_V10_SLOPE_INT_MASK) >>
			    VIN_CAL_V10_SLOPE_INT_SHIFT;
		u32 s_frac = vin_cal & VIN_CAL_V10_SLOPE_FRAC_MASK;
		u32 i_int = (vin_cal & VIN_CAL_V10_INTCP_INT_MASK) >>
			    VIN_CAL_V10_INTCP_INT_SHIFT;
		u32 i_frac = (vin_cal & VIN_CAL_V10_INTCP_FRAC_MASK) >>
			     VIN_CAL_V10_INTCP_FRAC_SHIFT;

		vin->slope_uv = s_int * 1000U + s_frac;
		vin->intercept_uv = i_int * 1000U + i_frac * 100U;
		break;
	}
	case NVBIOS_VIN_CAL_TYPE_V20:
		vin->offset = vin_cal & VIN_CAL_V20_OFFSET_MASK;
		vin->gain = (vin_cal & VIN_CAL_V20_GAIN_MASK) >> VIN_CAL_V20_GAIN_SHIFT;
		break;
	default:
		return -EINVAL;
	}

	for (i = 0; i < ent_cnt; i++) {
		u32 eo = off + hdr_sz + i * ent_sz;
		struct nvbios_vin_entry *e = &vin->entries[i];

		e->type = nvbios_rd08(bios, eo + 0);
		e->volt_domain = nvbios_rd08(bios, eo + 1);
		e->id = nvbios_rd08(bios, eo + 2);
		e->flls_shared_mask = 0;

		if (e->type != NVBIOS_VIN_TYPE_DISABLED &&
		    e->type != NVBIOS_VIN_TYPE_V10 &&
		    e->type != NVBIOS_VIN_TYPE_V20)
			return -EINVAL;
	}

	vin->count = ent_cnt;
	return 0;
}

int
nvbios_nafll_parse(struct nvkm_bios *bios, struct nvbios_vin_table *vin,
		   struct nvbios_nafll_table *nafll)
{
	u32 off, hdr_sz, ent_sz, ent_cnt;
	u32 shared[NVBIOS_VIN_MAX_ENTRIES] = {};
	u32 ids = 0, masters = 0;
	u8 ver, i, j;

	if (!nafll)
		return -EINVAL;

	memset(nafll, 0, sizeof(*nafll));
	if (!bios || (vin && vin->count > NVBIOS_VIN_MAX_ENTRIES))
		return -EINVAL;

	off = nvbios_bit_c_ptr(bios, BIT_C_OFF_FLL_TABLE);
	if (!off)
		return -ENOENT;
	if (!nvbios_range_ok(bios, off, FLL_DESC_HDR_V10_MIN_SIZE))
		return -EINVAL;

	ver = nvbios_rd08(bios, off + 0);
	hdr_sz = nvbios_rd08(bios, off + 1);
	ent_sz = nvbios_rd08(bios, off + 2);
	ent_cnt = nvbios_rd08(bios, off + 3);
	if (ver != FLL_DESC_V10 || hdr_sz < FLL_DESC_HDR_V10_MIN_SIZE ||
	    ent_sz < FLL_DESC_ENTRY_V10_MIN_SIZE)
		return -EINVAL;
	if (ent_cnt > NVBIOS_NAFLL_MAX_ENTRIES)
		return -EINVAL;
	if (!nvbios_range_ok(bios, off, hdr_sz + ent_cnt * ent_sz))
		return -EINVAL;

	for (i = 0; i < ent_cnt; i++) {
		u32 eo = off + hdr_sz + i * ent_sz;
		struct nvbios_nafll_entry *e = &nafll->entries[i];
		u16 lut_params, fll_params;

		e->type = nvbios_rd08(bios, eo + 0);
		if (e->type == NVBIOS_NAFLL_TYPE_DISABLED)
			continue;

		e->clk_domain = nvbios_rd08(bios, eo + 1) & 0x1f;
		e->id = nvbios_rd08(bios, eo + 2);
		lut_params = nvbios_rd16(bios, eo + 3);
		e->vin_idx_logic = nvbios_rd08(bios, eo + 5);
		e->vin_idx_sram = nvbios_rd08(bios, eo + 6);
		fll_params = nvbios_rd16(bios, eo + 7);
		e->min_freq_vfe_idx = nvbios_rd08(bios, eo + 9);
		e->freq_ctrl_idx = nvbios_rd08(bios, eo + 10);
		e->ref_freq_mhz = nvbios_rd16(bios, eo + 11);
		e->ffr_cutoff_freq_mhz = nvbios_rd16(bios, eo + 13);

		e->vselect_mode = lut_params & FLL_LUT_VSELECT_MASK;
		e->hysteresis_threshold = (lut_params & FLL_LUT_HYST_MASK) >>
					  FLL_LUT_HYST_SHIFT;
		e->mdiv = fll_params & FLL_PARAMS_MDIV_MASK;
		e->skip_pldiv_below_dvco_min = !!(fll_params &
						  FLL_PARAMS_SKIP_PLDIV);

		if (e->id >= 32 || !e->mdiv || !e->ref_freq_mhz)
			return -EINVAL;

		if (ids & BIT(e->id))
			return -EINVAL;
		ids |= BIT(e->id);
		if (e->vselect_mode > NVBIOS_NAFLL_VSELECT_SRAM)
			return -EINVAL;
		if (e->vin_idx_logic == NVBIOS_VIN_ID_UNDEFINED)
			return -EINVAL;
		if (e->vin_idx_sram == NVBIOS_VIN_ID_UNDEFINED &&
		    e->vselect_mode != NVBIOS_NAFLL_VSELECT_LOGIC)
			return -EINVAL;

		if (vin) {
			if (e->vin_idx_logic >= vin->count ||
			    vin->entries[e->vin_idx_logic].type ==
			    NVBIOS_VIN_TYPE_DISABLED)
				return -EINVAL;
			shared[e->vin_idx_logic] |= BIT(e->id);

			if (e->vin_idx_sram != NVBIOS_VIN_ID_UNDEFINED) {
				if (e->vin_idx_sram >= vin->count ||
				    vin->entries[e->vin_idx_sram].type ==
				    NVBIOS_VIN_TYPE_DISABLED)
					return -EINVAL;
				shared[e->vin_idx_sram] |= BIT(e->id);
			}
		}

		/* Program each domain through its first active FLL. Unlike
		 * the VIN sharing mask, both LUT masks use table indices.
		 */
		for (j = 0; j < i; j++) {
			if ((masters & BIT(j)) &&
			    nafll->entries[j].clk_domain == e->clk_domain)
				break;
		}
		if (j == i)
			masters |= BIT(i);
		nafll->entries[j].lut_broadcast_mask |= BIT(i);
	}

	/* Publish the domain and VIN masks only after validating all entries. */
	nafll->version = ver;
	nafll->count = ent_cnt;
	nafll->lut_master_mask = masters;
	if (hdr_sz >= FLL_DESC_HDR_V10_FULL_SIZE)
		nafll->max_min_freq_mhz = nvbios_rd16(bios, off + 4);
	if (vin) {
		for (i = 0; i < vin->count; i++)
			vin->entries[i].flls_shared_mask = shared[i];
	}
	return 0;
}

/*
 * A regime applies to the whole broadcast group. The VBIOS cutoff is
 * inclusive and uses the domain clock (e.g. GPC2CLK), in MHz. Compare
 * in kHz so the first fractional MHz above it selects FR.
 */
enum nvbios_nafll_regime
nvbios_nafll_regime(const struct nvbios_nafll_table *nafll, u8 domain, u32 target_khz)
{
	enum nvbios_nafll_regime regime = NVBIOS_NAFLL_REGIME_INVALID;
	u8 i;

	if (!nafll || !target_khz || nafll->count > NVBIOS_NAFLL_MAX_ENTRIES)
		return NVBIOS_NAFLL_REGIME_INVALID;

	for (i = 0; i < nafll->count; i++) {
		const struct nvbios_nafll_entry *e = &nafll->entries[i];
		enum nvbios_nafll_regime next;

		if (e->type == NVBIOS_NAFLL_TYPE_DISABLED || e->clk_domain != domain)
			continue;
		if (e->type != NVBIOS_NAFLL_TYPE_AVFS)
			return NVBIOS_NAFLL_REGIME_INVALID;

		next = target_khz <= e->ffr_cutoff_freq_mhz * 1000U ?
		       NVBIOS_NAFLL_REGIME_FFR : NVBIOS_NAFLL_REGIME_FR;
		if (regime != NVBIOS_NAFLL_REGIME_INVALID && regime != next)
			return NVBIOS_NAFLL_REGIME_INVALID;
		regime = next;
	}
	return regime;
}
