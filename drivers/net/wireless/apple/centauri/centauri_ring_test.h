/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_RING_TEST_H
#define AURORA_CENTAURI_RING_TEST_H

#include <kunit/test.h>
#include <linux/bitops.h>
#include <linux/if_ether.h>
#include <linux/unaligned.h>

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
#endif
