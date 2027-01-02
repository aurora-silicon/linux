/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_RING_H
#define AURORA_CENTAURI_RING_H

#include <asm/barrier.h>
#include <linux/bitops.h>
#include <linux/byteorder/generic.h>
#include <linux/if_ether.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#define CEN_TR_BASE 0x400000
#define CEN_RING_SPAN 0x20000
#define CEN_BUFFER_SIZE 2048

static inline u16 cen_index_read(void *context, const u32 index_offsets[4],
				 unsigned int array, unsigned int index)
{
	return le16_to_cpu(READ_ONCE(*(__le16 *)(context + index_offsets[array] +
						 2 * index)));
}

static inline void cen_index_write(void *context, const u32 index_offsets[4],
				   unsigned int array, unsigned int index,
				   u16 value)
{
	WRITE_ONCE(*(__le16 *)(context + index_offsets[array] + 2 * index),
		   cpu_to_le16(value));
}

static inline void cen_completions_ack(void *context,
				       const u32 index_offsets[4])
{
	unsigned int vector;

	for (vector = 0; vector <= 4; vector++)
		cen_index_write(context, index_offsets, 2, vector,
				cen_index_read(context, index_offsets, 0,
					       vector));
	dma_wmb();
}

static inline void cen_post_receive_desc(void *window, dma_addr_t window_dma,
					 unsigned int ring, u32 buffer_base,
					 u16 slot)
{
	u8 *descriptor = window + CEN_TR_BASE + (ring - 1) * CEN_RING_SPAN +
			 slot * 16;
	u32 offset = buffer_base + slot * CEN_BUFFER_SIZE;

	memset(window + offset, 0, CEN_BUFFER_SIZE);
	put_unaligned_le32(1 | (CEN_BUFFER_SIZE << 8), descriptor);
	put_unaligned_le64(window_dma + offset, descriptor + 4);
	put_unaligned_le32(slot + 1, descriptor + 12);
}

static inline bool data_rx_frame(const u8 *packet, unsigned int capacity,
				 unsigned int length, u32 footer,
				 unsigned int *offset,
				 unsigned int *frame_length)
{
	unsigned int padding = (footer >> 12) & 15;

	if (!(footer & BIT(7)))
		return false;
	if (length < padding + ETH_HLEN || length > capacity)
		return false;
	if (footer & BIT(24)) {
		if (capacity < 4)
			return false;
		*offset = get_unaligned_le16(packet + 2);
	} else {
		*offset = padding;
	}
	*frame_length = length - padding;
	return *offset <= capacity && *frame_length <= capacity - *offset;
}
#endif
