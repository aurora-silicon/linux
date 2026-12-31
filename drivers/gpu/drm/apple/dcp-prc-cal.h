/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef APPLE_DCP_PRC_CAL_H
#define APPLE_DCP_PRC_CAL_H

#include <linux/types.h>

#define DCP_IOMFB_BLOCK_PRC_LUTS	3U
#define DCP_IOMFB_BLOCK_PRC_CONFIG	5U

#define DCP_PRC_CONFIG_VERSION		1U
#define DCP_PRC_LUT_VERSION		2U
#define DCP_PRC_MAX_TEMPS		8U
#define DCP_PRC_MAX_BLS			16U
#define DCP_PRC_MAX_DURS		24U
#define DCP_PRC_ARRAY_CAP		24U
#define DCP_PRC_LUT_CHANNELS		3U
#define DCP_PRC_LUT_ENTRIES		257U
#define DCP_PRC_MAX_LUTS		3072U

struct dcp_iomfb_set_block_req;

struct dcp_prc_tab_config {
	__le32 version;
	__le32 temperatures[DCP_PRC_ARRAY_CAP];
	__le32 temp_cnt;
	__le32 backlight_levels[DCP_PRC_ARRAY_CAP];
	__le32 bl_cnt;
	__le32 durations[DCP_PRC_ARRAY_CAP];
	__le32 dur_cnt;
	__le32 polarity_cnt;
} __packed;

static_assert(sizeof(struct dcp_prc_tab_config) == 0x134);

struct dcp_prc_lut_wire {
	__le32 version;
	__le16 lut[DCP_PRC_LUT_CHANNELS][DCP_PRC_LUT_ENTRIES];
	__le16 pad;
} __packed;

static_assert(sizeof(struct dcp_prc_lut_wire) == 0x60c);

struct dcp_prc_lut_entry {
	u8 temp_idx;
	u8 dur_idx;
	u8 bl_idx;
	u8 polarity;
	struct dcp_prc_lut_wire wire;
};

struct dcp_prc_cal {
	struct dcp_prc_tab_config config;
	u32 nr_luts;
	struct dcp_prc_lut_entry luts[];
};

int dcp_prc_cal_parse(const u8 *data, size_t size, struct dcp_prc_cal **out);
void dcp_prc_cal_fill_config_req(const struct dcp_prc_cal *cal,
				 struct dcp_iomfb_set_block_req *req);
void dcp_prc_cal_fill_lut_req(const struct dcp_prc_cal *cal, u32 idx,
			      struct dcp_iomfb_set_block_req *req);

#endif
