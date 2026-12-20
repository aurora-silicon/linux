// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Ryan Murray */
/*
 * Transport-agnostic register framing and output-selector encoding for Apple
 * Silicon DisplayPort AUX controllers (dptx-core,t8103).
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/minmax.h>
#include <linux/module.h>

#include <drm/display/drm_dp.h>
#include <drm/display/drm_dp_helper.h>

#include "dptx-aux.h"

#define APPLE_DPTX_AUX_MAX_ADDR	0xfffffU

/*
 * Output selector value for AUX_SEL (+0x000 bits [5:0]) targeting a local port
 * on one of the lower four ATC blocks (DPPHY=0, DPIN0=1, DPIN1=2, DPIN2=3,
 * DPIN3=4). DPIN2/DPIN3 occupy a sparse upper bank starting at 0x21.
 */
int apple_dptx_aux_atc_sel(unsigned int atc, unsigned int local_port)
{
	if (atc >= 4 || local_port >= 5)
		return -EOPNOTSUPP;
	if (local_port <= 2)
		return 3 * atc + local_port;
	return 0x20 + 3 * atc + (local_port - 2);
}
EXPORT_SYMBOL_GPL(apple_dptx_aux_atc_sel);

static inline void aux_io_update(const struct apple_dptx_aux_io *io, void *ctx,
				 u32 reg, u32 mask, u32 val)
{
	u32 cur = io->readl(ctx, reg);

	io->writel(ctx, reg, (cur & ~mask) | (val & mask));
}

int apple_dptx_aux_hw_init_io(const struct apple_dptx_aux_io *io, void *ctx,
			      u32 sel)
{
	if (!io || !io->readl || !io->writel)
		return -EINVAL;

	io->writel(ctx, APPLE_DPTX_AUX_INT_STA,
		   APPLE_DPTX_AUX_INT_REPLY | APPLE_DPTX_AUX_INT_ERROR);
	aux_io_update(io, ctx, APPLE_DPTX_AUX_FUNC_EN_2,
		      APPLE_DPTX_AUX_FUNC_EN_N, APPLE_DPTX_AUX_FUNC_EN_N);
	usleep_range(10, 20);
	aux_io_update(io, ctx, APPLE_DPTX_AUX_FUNC_EN_2,
		      APPLE_DPTX_AUX_FUNC_EN_N, 0);
	io->writel(ctx, APPLE_DPTX_AUX_HW_RETRY, APPLE_DPTX_AUX_HW_RETRY_VAL);
	io->writel(ctx, APPLE_DPTX_AUX_DEFER_CTL, APPLE_DPTX_AUX_DEFER_CTL_VAL);
	aux_io_update(io, ctx, APPLE_DPTX_AUX_SEL, APPLE_DPTX_AUX_SEL_MASK, sel);
	return 0;
}
EXPORT_SYMBOL_GPL(apple_dptx_aux_hw_init_io);

static bool apple_dptx_aux_req_valid(u8 request, bool *is_read, bool *is_i2c)
{
	switch (request & ~DP_AUX_I2C_MOT) {
	case DP_AUX_NATIVE_READ:
		if (request & DP_AUX_I2C_MOT)
			return false;
		*is_read = true;
		*is_i2c = false;
		return true;
	case DP_AUX_NATIVE_WRITE:
		if (request & DP_AUX_I2C_MOT)
			return false;
		*is_read = false;
		*is_i2c = false;
		return true;
	case DP_AUX_I2C_READ:
		*is_read = true;
		*is_i2c = true;
		return true;
	case DP_AUX_I2C_WRITE:
	case DP_AUX_I2C_WRITE_STATUS_UPDATE:
		*is_read = false;
		*is_i2c = true;
		return true;
	default:
		return false;
	}
}

ssize_t apple_dptx_aux_transfer_io(const struct apple_dptx_aux_io *io,
				   void *ctx, struct drm_dp_aux_msg *msg)
{
	bool is_read, is_i2c;
	u8 *buf;
	u32 sta = 0, rx_comm, ch_sta, n;
	unsigned int i;
	int ret;

	if (!io || !io->readl || !io->writel || !io->poll_int || !msg)
		return -EINVAL;
	if (msg->size > DP_AUX_MAX_PAYLOAD_BYTES)
		return -E2BIG;
	if (msg->size && !msg->buffer)
		return -EINVAL;
	if (msg->address > APPLE_DPTX_AUX_MAX_ADDR)
		return -EINVAL;
	if (!apple_dptx_aux_req_valid(msg->request, &is_read, &is_i2c))
		return -EINVAL;

	buf = msg->buffer;

	io->writel(ctx, APPLE_DPTX_AUX_BUF_CTL, APPLE_DPTX_AUX_BUF_CLR);
	io->writel(ctx, APPLE_DPTX_AUX_LEN, msg->size ? msg->size - 1 : 0);
	io->writel(ctx, APPLE_DPTX_AUX_ADDR_7_0, msg->address & 0xff);
	io->writel(ctx, APPLE_DPTX_AUX_ADDR_15_8, (msg->address >> 8) & 0xff);
	io->writel(ctx, APPLE_DPTX_AUX_CMD_ADDR,
		   ((u32)(msg->request & 0xf) << 4) | ((msg->address >> 16) & 0xf));
	aux_io_update(io, ctx, APPLE_DPTX_AUX_CTL, APPLE_DPTX_AUX_CTL_ADDR_ONLY,
		      msg->size ? 0 : APPLE_DPTX_AUX_CTL_ADDR_ONLY);

	if (!is_read) {
		for (i = 0; i < msg->size; i++)
			io->writel(ctx, APPLE_DPTX_AUX_DATA_BASE + 4 * i, buf[i]);
	}

	io->writel(ctx, APPLE_DPTX_AUX_INT_STA,
		   APPLE_DPTX_AUX_INT_REPLY | APPLE_DPTX_AUX_INT_ERROR);
	aux_io_update(io, ctx, APPLE_DPTX_AUX_CTL, APPLE_DPTX_AUX_CTL_GO,
		      APPLE_DPTX_AUX_CTL_GO);

	ret = io->poll_int(ctx, &sta);
	if (ret)
		return ret;

	io->writel(ctx, APPLE_DPTX_AUX_INT_STA,
		   APPLE_DPTX_AUX_INT_REPLY | APPLE_DPTX_AUX_INT_ERROR);

	ch_sta = io->readl(ctx, APPLE_DPTX_AUX_CH_STA) &
		 APPLE_DPTX_AUX_CH_STA_ERR_MASK;
	if ((sta & APPLE_DPTX_AUX_INT_ERROR) || ch_sta)
		return -EIO;

	rx_comm = io->readl(ctx, APPLE_DPTX_AUX_RX_COMM);
	if (is_i2c) {
		u8 native_reply = rx_comm & DP_AUX_NATIVE_REPLY_MASK;

		msg->reply = native_reply ? native_reply :
			     (rx_comm & DP_AUX_I2C_REPLY_MASK);
	} else {
		msg->reply = rx_comm & DP_AUX_NATIVE_REPLY_MASK;
	}

	if (msg->reply != DP_AUX_NATIVE_REPLY_ACK &&
	    msg->reply != DP_AUX_I2C_REPLY_ACK)
		return 0;

	if (!is_read)
		return msg->size;

	n = min_t(u32, io->readl(ctx, APPLE_DPTX_AUX_BUF_CTL) &
		       APPLE_DPTX_AUX_BUF_COUNT, msg->size);
	for (i = 0; i < n; i++)
		buf[i] = io->readl(ctx, APPLE_DPTX_AUX_DATA_BASE + 4 * i) & 0xff;
	return n;
}
EXPORT_SYMBOL_GPL(apple_dptx_aux_transfer_io);

MODULE_DESCRIPTION("Apple Silicon DisplayPort AUX core framing");
MODULE_LICENSE("Dual MIT/GPL");
