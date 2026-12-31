/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_IPC_H
#define AURORA_CENTAURI_IPC_H

#include <linux/align.h>
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/list.h>
#include <linux/minmax.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>

struct device;

struct cen_buffer {
	struct list_head list;
	struct device *dev;
	void *cpu;
	dma_addr_t dma;
	size_t size;
};

struct cen_context {
	struct cen_buffer *buffer, *messages;
	u32 index[4], mtr, mcr;
	u16 tr_count, cr_count, message_head;
};

static inline void cen_context_format(struct cen_context *ctx, u16 tr, u16 cr,
				      dma_addr_t scratch, size_t scratch_size)
{
	u8 *header = ctx->buffer->cpu;
	dma_addr_t dma = ctx->buffer->dma;
	int i;

	ctx->tr_count = tr;
	ctx->cr_count = cr;
	ctx->index[0] = 0x78;
	ctx->index[1] = ctx->index[0] + cr * 2;
	ctx->index[2] = ctx->index[1] + tr * 2;
	ctx->index[3] = ctx->index[2] + cr * 2;
	ctx->mtr = ALIGN(ctx->index[3] + tr * 2, tr == 192 ? 16 : 2);
	ctx->mcr = ALIGN(ctx->mtr + 256, 4);
	put_unaligned_le16(768, header);
	put_unaligned_le16(0x68, header + 2);
	put_unaligned_le64(dma + 0x68, header + 8);
	for (i = 0; i < 4; i++)
		put_unaligned_le64(dma + ctx->index[i], header + 0x10 + 8 * i);
	put_unaligned_le16(cr, header + 0x30);
	put_unaligned_le16(tr, header + 0x32);
	put_unaligned_le64(dma + ctx->mcr, header + 0x34);
	put_unaligned_le64(dma + ctx->mtr, header + 0x3c);
	put_unaligned_le16(16, header + 0x44);
	put_unaligned_le16(16, header + 0x46);
	put_unaligned_le64(scratch ?: dma + ALIGN(ctx->mcr + 256, 8),
			   header + 0x58);
	put_unaligned_le64(scratch_size, header + 0x60);
	dma_wmb();
}

static inline int cen_ipc_message(struct cen_context *ctx,
				  void __iomem *doorbell,
				  const void *payload, size_t length)
{
	u16 head = ctx->message_head;
	u8 *descriptor;
	__le16 tail;
	int ret;

	if (head >= 15 || !length || length > 512)
		return -ENOSPC;
	memcpy(ctx->messages->cpu + 512 * (head + 1), payload, length);
	descriptor = ctx->buffer->cpu + ctx->mtr + head * 16;
	put_unaligned_le32(1 | (length << 8), descriptor);
	put_unaligned_le64(ctx->messages->dma + 512 * (head + 1),
			   descriptor + 4);
	put_unaligned_le32(head + 1, descriptor + 12);
	dma_wmb();
	writel(head + 1, doorbell);
	ret = read_poll_timeout(READ_ONCE, tail, le16_to_cpu(tail) == head + 1,
				100, 1200000, false,
				*(__le16 *)(ctx->buffer->cpu + ctx->index[1]));
	dma_rmb();
	ctx->message_head++;
	return ret;
}

static inline void cen_ipc_open_transfer_msg(u8 msg[0x34], u16 id,
					     dma_addr_t dma, u16 footer)
{
	u32 words = footer >> 2, shift = min_t(u32, __ffs(words), 4);

	memset(msg, 0, 0x34);
	msg[0] = 1;
	msg[2] = words >> shift;
	msg[3] = shift << 4;
	put_unaligned_le16(id, msg + 4);
	put_unaligned_le64(dma, msg + 8);
	put_unaligned_le64(~0ULL, msg + 0x10);
	put_unaligned_le16(16, msg + 0x18);
	put_unaligned_le16(0xffff, msg + 0x1a);
	put_unaligned_le16(id, msg + 0x1c);
	put_unaligned_le16(0x40, msg + 0x1e);
}
#endif
