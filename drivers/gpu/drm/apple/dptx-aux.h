/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2026 Ryan Murray */
#ifndef __APPLE_DPTX_AUX_H__
#define __APPLE_DPTX_AUX_H__

#include <linux/errno.h>
#include <linux/types.h>
#include <drm/display/drm_dp_helper.h>

struct device;
struct mux_control;

/* Register offsets for Apple DPTX AUX controllers (dptx-core,t8103). */
#define APPLE_DPTX_AUX_SEL		0x000
#define APPLE_DPTX_AUX_SEL_MASK		GENMASK(5, 0)
#define APPLE_DPTX_AUX_FUNC_EN_2	0x01c
#define APPLE_DPTX_AUX_FUNC_EN_N	BIT(2)
#define APPLE_DPTX_AUX_HW_RETRY		0x390
#define APPLE_DPTX_AUX_HW_RETRY_VAL	((3200U << 8) | (3U << 3))
#define APPLE_DPTX_AUX_INT_STA		0x3dc
#define APPLE_DPTX_AUX_INT_REPLY	BIT(1)
#define APPLE_DPTX_AUX_INT_ERROR	BIT(0)
#define APPLE_DPTX_AUX_CH_STA		0x780
#define APPLE_DPTX_AUX_CH_STA_ERR_MASK	GENMASK(3, 0)
#define APPLE_DPTX_AUX_DEFER_CTL	0x788
#define APPLE_DPTX_AUX_DEFER_CTL_VAL	(BIT(7) | 1U)
#define APPLE_DPTX_AUX_RX_COMM		0x78c
#define APPLE_DPTX_AUX_BUF_CTL		0x790
#define APPLE_DPTX_AUX_BUF_CLR		BIT(9)
#define APPLE_DPTX_AUX_BUF_COUNT	GENMASK(8, 0)
#define APPLE_DPTX_AUX_LEN		0x794
#define APPLE_DPTX_AUX_ADDR_7_0		0x798
#define APPLE_DPTX_AUX_ADDR_15_8	0x79c
#define APPLE_DPTX_AUX_CMD_ADDR		0x7a0
#define APPLE_DPTX_AUX_CTL		0x7a4
#define APPLE_DPTX_AUX_CTL_GO		BIT(0)
#define APPLE_DPTX_AUX_CTL_ADDR_ONLY	BIT(1)
#define APPLE_DPTX_AUX_DATA_BASE	0xc00

struct apple_dptx_aux_io {
	u32 (*readl)(void *ctx, u32 reg);
	void (*writel)(void *ctx, u32 reg, u32 val);
	int (*poll_int)(void *ctx, u32 *sta);
};

int apple_dptx_aux_atc_sel(unsigned int atc, unsigned int local_port);
int apple_dptx_aux_hw_init_io(const struct apple_dptx_aux_io *io, void *ctx,
			      u32 sel);
ssize_t apple_dptx_aux_transfer_io(const struct apple_dptx_aux_io *io,
				   void *ctx, struct drm_dp_aux_msg *msg);

int apple_dptx_aux_with_atc(struct device *caller, struct mux_control *xbar,
			    unsigned int atc, unsigned int local_port,
			    int (*fn)(struct drm_dp_aux *aux, void *ctx),
			    void *ctx);

#endif /* __APPLE_DPTX_AUX_H__ */
