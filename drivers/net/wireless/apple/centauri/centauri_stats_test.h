/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_STATS_TEST_H
#define AURORA_CENTAURI_STATS_TEST_H

#include <kunit/test.h>
#include <linux/unaligned.h>

static void centauri_stats_noise_test(struct kunit *test)
{
	/* An odd-sized unknown TLV puts the noise report on an odd address. */
	u8 reply[] = { 1, 0, 1, 0, 0, 8, 0xf9, 3, 0, 0, 0, 0 };
	s8 noise = 0;
	size_t i;

	reply[11] = (u8)-80;
	for (i = 0; i < sizeof(reply); i++)
		KUNIT_EXPECT_FALSE(test, sta_info_noise_read(reply, i, &noise));
	KUNIT_EXPECT_EQ(test, noise, 0);
	KUNIT_ASSERT_TRUE(test, sta_info_noise_read(reply, sizeof(reply), &noise));
	KUNIT_EXPECT_EQ(test, noise, -80);

	reply[11] = (u8)-39;
	KUNIT_EXPECT_FALSE(test, sta_info_noise_read(reply, sizeof(reply), &noise));
	reply[11] = (u8)-121;
	KUNIT_EXPECT_FALSE(test, sta_info_noise_read(reply, sizeof(reply), &noise));
	KUNIT_EXPECT_EQ(test, noise, -80);
}

static void centauri_stats_counters_test(struct kunit *test)
{
	u8 buf[1 + 4 + 0xb4] = {};
	u8 *tlv = buf + 1, *data = tlv + 4;
	u32 retries, failures, tx, rx;
	bool valid;
	u16 len;

	put_unaligned_le16(0xf901, tlv);
	put_unaligned_le32(7, data + 8);
	put_unaligned_le32(3, data + 12);
	put_unaligned_le32(2, data + 16);
	put_unaligned_le32(72000, data + 0x24);
	put_unaligned_le32(866000, data + 0xb0);
	for (len = 0; len <= 0xb4; len++) {
		put_unaligned_le16(len, tlv + 2);
		KUNIT_ASSERT_EQ(test, chip_sta_counters_read(tlv, 4 + len, &retries,
							     &failures, &valid, &tx, &rx),
				len >= 12);
		if (len >= 12)
			KUNIT_EXPECT_EQ(test, retries, 7U);
		KUNIT_EXPECT_EQ(test, valid, len >= 20);
		KUNIT_EXPECT_EQ(test, failures, len >= 20 ? 5U : 0U);
		KUNIT_EXPECT_EQ(test, tx, len >= 0x28 ? 72000U : 0U);
		KUNIT_EXPECT_EQ(test, rx, len >= 0xb4 ? 866000U : 0U);
	}
}
#endif
