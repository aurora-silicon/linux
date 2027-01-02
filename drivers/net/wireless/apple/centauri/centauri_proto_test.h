/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_PROTO_TEST_H
#define AURORA_CENTAURI_PROTO_TEST_H

#include <kunit/test.h>
#include <linux/errno.h>
#include <linux/nl80211.h>

static void centauri_proto_band_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, firmware_band(NL80211_BAND_2GHZ), 0);
	KUNIT_EXPECT_EQ(test, firmware_band(NL80211_BAND_5GHZ), 1);
	KUNIT_EXPECT_EQ(test, firmware_band(NL80211_BAND_6GHZ), 2);
	KUNIT_EXPECT_EQ(test, firmware_band(NL80211_BAND_60GHZ), -EOPNOTSUPP);
}

static void centauri_proto_channel_test(struct kunit *test)
{
	/* Deliberately claim three entries while supplying only two. */
	static const u8 list[] = {
		3, 6, 0, 0, 0, 42, 1 | (2 << 2), 0, 0
	};
	unsigned int ch;
	size_t len;

	for (len = 0; len <= sizeof(list); len++) {
		for (ch = 1; ch <= 233; ch++) {
			KUNIT_EXPECT_PTR_EQ(test,
					    channel_entry(list, len, 0, 0, ch),
					    len >= 5 && ch == 6 ? list + 1 : NULL);
			KUNIT_EXPECT_PTR_EQ(test,
					    channel_entry(list, len, 1, 2, ch),
					    len == 9 && ch >= 36 && ch <= 48 ?
					    list + 5 : NULL);
			KUNIT_EXPECT_NULL(test,
					  channel_entry(list, len, 2, 2, ch));
			KUNIT_EXPECT_NULL(test,
					  channel_entry(list, len, 1, 1, ch));
		}
	}
}

static void centauri_proto_rsn_test(struct kunit *test)
{
	/* Odd offset: 1 pairwise suite, 2 AKMs, capabilities, empty PMKID list. */
	u8 buf[] = {
		0xff, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 2, 0,
		0, 15, 172, 2, 0, 15, 172, 8, 0x80, 0, 0, 0
	};
	u8 *body = buf + 1;
	size_t len;

	for (len = 0; len < sizeof(buf); len++) {
		KUNIT_EXPECT_EQ(test, rsn_caps_offset(body, len),
				len < 24 ? -EINVAL : 22);
		KUNIT_EXPECT_EQ(test, rsn_akm_offset(body, len),
				len < 22 ? -EINVAL : 12);
		KUNIT_EXPECT_EQ(test, rsn_lists_akm(body, len, 0x000fac02),
				len >= 22);
		KUNIT_EXPECT_EQ(test, rsn_lists_akm(body, len, 0x000fac08),
				len >= 22);
		KUNIT_EXPECT_FALSE(test, rsn_lists_akm(body, len, 0x000fac01));
	}

	/* rsn_caps_offset locates the field without checking version or AKM count. */
	body[0] = 2;
	KUNIT_EXPECT_EQ(test, rsn_caps_offset(body, 26), 22);
	KUNIT_EXPECT_EQ(test, rsn_akm_offset(body, 26), -EINVAL);

	body[0] = 1;
	body[12] = 0;
	KUNIT_EXPECT_EQ(test, rsn_caps_offset(body, 26), 14);
	KUNIT_EXPECT_EQ(test, rsn_akm_offset(body, 26), -EINVAL);
}

static void centauri_proto_tlv_test(struct kunit *test)
{
	static const u8 data[] = { 0x42, 0x24 };
	static const u8 expected[] = {
		0xcc, 0x34, 0x12, 0, 0, 0x78, 0x56, 2, 0, 0x42, 0x24, 0xdd
	};
	u8 out[sizeof(expected)] = { 0xcc };
	size_t used = 1;

	out[sizeof(out) - 1] = 0xdd;
	append_tlv(out, &used, 0x1234, data, 0);
	KUNIT_EXPECT_EQ(test, used, 5U);
	append_tlv(out, &used, 0x5678, data, sizeof(data));
	KUNIT_EXPECT_EQ(test, used, sizeof(out) - 1);
	KUNIT_EXPECT_MEMEQ(test, out, expected, sizeof(expected));
}
#endif
