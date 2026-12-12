/* SPDX-License-Identifier: MIT */
#ifndef __NVBIOS_NAFLL_H__
#define __NVBIOS_NAFLL_H__

#include <linux/types.h>

struct nvkm_bios;

#define NVBIOS_NAFLL_MAX_ENTRIES	32
#define NVBIOS_VIN_MAX_ENTRIES		32

#define NVBIOS_NAFLL_TYPE_DISABLED	0x00
#define NVBIOS_NAFLL_TYPE_AVFS		0x01

#define NVBIOS_VIN_TYPE_DISABLED	0x00
#define NVBIOS_VIN_TYPE_V10		0x01
#define NVBIOS_VIN_TYPE_V20		0x02

#define NVBIOS_VIN_CAL_TYPE_V10		0x00
#define NVBIOS_VIN_CAL_TYPE_V20		0x01

#define NVBIOS_VIN_ID_UNDEFINED		0xff

#define NVBIOS_NAFLL_VSELECT_LOGIC	0x00
#define NVBIOS_NAFLL_VSELECT_MIN	0x01
#define NVBIOS_NAFLL_VSELECT_SRAM	0x02

enum nvbios_nafll_regime {
	NVBIOS_NAFLL_REGIME_INVALID,
	NVBIOS_NAFLL_REGIME_FFR,
	NVBIOS_NAFLL_REGIME_FR,
};

struct nvbios_nafll_entry {
	u8 type;
	u8 clk_domain;
	u8 id;
	u8 vin_idx_logic;
	u8 vin_idx_sram;
	u8 vselect_mode;
	u8 hysteresis_threshold;
	u8 mdiv;
	bool skip_pldiv_below_dvco_min;
	u8 min_freq_vfe_idx;
	u8 freq_ctrl_idx;
	u16 ref_freq_mhz;
	u16 ffr_cutoff_freq_mhz;
	u32 lut_broadcast_mask;	/* table indices, including the master */
};

struct nvbios_nafll_table {
	u8 version;
	u8 count;
	u16 max_min_freq_mhz;
	u32 lut_master_mask;
	struct nvbios_nafll_entry entries[NVBIOS_NAFLL_MAX_ENTRIES];
};

struct nvbios_vin_entry {
	u8 type;
	u8 volt_domain;
	u8 id;
	u32 flls_shared_mask;
};

struct nvbios_vin_table {
	u8 version;
	u8 count;
	u8 cal_rev;
	u8 cal_type;
	bool disable_allowed;
	/* V10 calibration (uV/code and uV) */
	u32 slope_uv;
	u32 intercept_uv;
	/* V20 calibration */
	s8 offset;
	s8 gain;
	struct nvbios_vin_entry entries[NVBIOS_VIN_MAX_ENTRIES];
};

struct nvbios_vin_v10_record {
	u8 id;
	u8 revision;
	u32 slope_uv;
	u32 intercept_uv;
};

/* Descriptor indices match the VIN references in the FLL table. */
struct nvbios_vin_v10_map {
	u32 valid;
	struct nvbios_vin_v10_record entries[NVBIOS_VIN_MAX_ENTRIES];
};

int nvbios_vin_bind_v10(const struct nvbios_vin_table *vin,
			const struct nvbios_vin_v10_record *records, unsigned int count,
			struct nvbios_vin_v10_map *map);

/* Indexed by clock domain, independent of the FLL descriptor order. */
struct nvbios_nafll_plan {
	u32 domains;
	u32 fr_mask;
	u16 mhz[32];
};

int nvbios_nafll_plan(struct nvkm_bios *bios, const struct nvbios_nafll_table *nafll,
		      u8 master, u16 master_mhz, struct nvbios_nafll_plan *plan);
int nvbios_nafll_plan_at_most(struct nvkm_bios *bios, const struct nvbios_nafll_table *nafll,
			      u8 master, u16 ceiling_mhz, struct nvbios_nafll_plan *plan);
int nvbios_vin_parse(struct nvkm_bios *bios, struct nvbios_vin_table *vin);
int nvbios_nafll_parse(struct nvkm_bios *bios, struct nvbios_vin_table *vin,
		       struct nvbios_nafll_table *nafll);
enum nvbios_nafll_regime
nvbios_nafll_regime(const struct nvbios_nafll_table *nafll, u8 domain, u32 target_khz);

#endif
