/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_RING_TEST_H
#define AURORA_CENTAURI_RING_TEST_H

#include <kunit/test.h>
#include <linux/bitops.h>
#include <linux/if_ether.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>

static void centauri_ring_data_rx_frame_test(struct kunit *test)
{
	u8 packet[64] = {};
	unsigned int offset = 0, frame_len = 0;

	/* Missing completion bit 7 is rejected. */
	KUNIT_EXPECT_FALSE(test, data_rx_frame(packet, sizeof(packet), 32, 0,
					       &offset, &frame_len));

	/* Short frame or length above buffer capacity is rejected. */
	KUNIT_EXPECT_FALSE(test, data_rx_frame(packet, sizeof(packet),
					       ETH_HLEN + 1,
					       BIT(7) | (2U << 12),
					       &offset, &frame_len));
	KUNIT_EXPECT_FALSE(test, data_rx_frame(packet, 32, 33, BIT(7),
					       &offset, &frame_len));

	/* Plain padding path (bit 24 clear): offset == padding. */
	KUNIT_ASSERT_TRUE(test, data_rx_frame(packet, sizeof(packet), 40,
					      BIT(7) | (6U << 12),
					      &offset, &frame_len));
	KUNIT_EXPECT_EQ(test, offset, 6U);
	KUNIT_EXPECT_EQ(test, frame_len, 34U);

	/* Explicit header offset path (bit 24 set): unaligned le16 at +2. */
	KUNIT_EXPECT_FALSE(test, data_rx_frame(packet, 3, 20,
					       BIT(7) | BIT(24),
					       &offset, &frame_len));
	put_unaligned_le16(10, packet + 2);
	KUNIT_ASSERT_TRUE(test, data_rx_frame(packet, sizeof(packet), 40,
					      BIT(7) | BIT(24) | (4U << 12),
					      &offset, &frame_len));
	KUNIT_EXPECT_EQ(test, offset, 10U);
	KUNIT_EXPECT_EQ(test, frame_len, 36U);

	/* Offset + frame_length past capacity must fail. */
	put_unaligned_le16(30, packet + 2);
	KUNIT_EXPECT_FALSE(test, data_rx_frame(packet, sizeof(packet), 40,
					       BIT(7) | BIT(24) | (4U << 12),
					       &offset, &frame_len));
}

static void centauri_ring_index_ack_test(struct kunit *test)
{
	u8 context[128] = {};
	static const u32 offsets[4] = { 0, 16, 32, 48 };
	unsigned int v;

	for (v = 0; v <= 4; v++)
		cen_index_write(context, offsets, 0, v, 100 + v * 7);
	cen_index_write(context, offsets, 0, 5, 999);

	cen_completions_ack(context, offsets);

	for (v = 0; v <= 4; v++)
		KUNIT_EXPECT_EQ(test, cen_index_read(context, offsets, 2, v),
				100 + v * 7);
	KUNIT_EXPECT_EQ(test, cen_index_read(context, offsets, 2, 5), 0);
}

static void centauri_ring_post_receive_test(struct kunit *test)
{
	const u32 buf_base = CEN_TR_BASE + CEN_RING_SPAN + 0x1000;
	const dma_addr_t window_dma = 0x123400000000ULL;
	const u16 slot = 3;
	const u32 desc_off = CEN_TR_BASE + CEN_RING_SPAN + slot * 16;
	const u32 buf_off = buf_base + slot * CEN_BUFFER_SIZE;
	u8 *window;
	size_t i;

	window = vzalloc(buf_off + CEN_BUFFER_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, window);
	memset(window + buf_off, 0x5a, CEN_BUFFER_SIZE);

	cen_post_receive_desc(window, window_dma, 2, buf_base, slot);

	for (i = 0; i < CEN_BUFFER_SIZE; i++)
		KUNIT_ASSERT_EQ(test, window[buf_off + i], 0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(window + desc_off),
			1U | (CEN_BUFFER_SIZE << 8));
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(window + desc_off + 4),
			window_dma + buf_off);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(window + desc_off + 12),
			slot + 1U);
	vfree(window);
}
#endif
