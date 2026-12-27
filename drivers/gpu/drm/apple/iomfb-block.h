/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef APPLE_IOMFB_BLOCK_H
#define APPLE_IOMFB_BLOCK_H

#include "dcp-internal.h"

/* Share the existing block timeout between all registration queries. */
#define DCP_IOMFB_BLOCK_TIMEOUT_MS	500U
#define DCP_IOMFB_BLOCK_COLOR_CURVE	0x34U
#define DCP_IOMFB_COLOR_CURVE_SIZE	0x290U
#define DCP_IOMFB_COLOR_CURVE_VERSION	1U
#define DCP_COLOR_CURVE_NONE		0U
#define DCP_COLOR_CURVE_PARAMETRIC	4U
#define DCP_COLOR_CURVE_PQ_ENCODE	6U
#define DCP_COLOR_CURVE_PQ_DECODE	7U
#define DCP_COLOR_CURVE_PARAMS		5U
/* Curve slots. */
#define DCP_COLOR_STAGE_LAYER		0U
#define DCP_COLOR_STAGE_BLEND		0xcU
#define DCP_COLOR_STAGE_OUTPUT		0xfU

struct dcp_iomfb_get_block_req {
	struct dcp_iomfb_block_args args;
	__le64 data_size;
} __packed;

struct dcp_iomfb_get_block_resp {
	u8 data[DCP_IOMFB_BLOCK_MAX_DATA];
	__le32 status;
} __packed;

static_assert(sizeof(struct dcp_iomfb_get_block_req) == 0x5c);
static_assert(sizeof(struct dcp_iomfb_get_block_resp) == 0x1004);

/* Slot @stage of the colour curve block, on layer 0, for the channels in @mask. */
static inline void dcp_color_curve_args(struct dcp_iomfb_block_args *args, u32 stage, u64 mask)
{
	args->block_type = cpu_to_le32(DCP_IOMFB_BLOCK_COLOR_CURVE);
	args->params[1] = cpu_to_le64(stage);
	args->params[2] = cpu_to_le64(mask);
	args->param_count = cpu_to_le32(4);
}

int iomfb_v27_get_block(struct apple_dcp *dcp, const struct dcp_iomfb_get_block_req *req,
			struct dcp_iomfb_get_block_resp *resp, unsigned long timeout);
void iomfb_v27_build_layer_curve(struct dcp_iomfb_set_block_req *req, bool pq);

#endif
