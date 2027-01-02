// SPDX-License-Identifier: GPL-2.0-only
/* Byte layouts, channel choice and address filter of the MT7932 mac80211
 * station. No device, no wireless stack: this also runs under User Mode Linux.
 */
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#include "mt7932/sta-command.h"
#include "mt7932/sta-wire.h"

static const u8 own[6] = { 2, 0, 0, 0, 0, 1 }, ap[6] = { 2, 0, 0, 0, 0, 2 };

static void sta_chan_list_test(struct kunit *test)
{
	static const u8 listed[] = {
		1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
		36, 40, 44, 48, 149, 153, 157, 161, 165,
	};
	struct mt7932_sta_chan c;
	unsigned int i, n = 0;

	for (i = 0; i < 1024; i++) {
		bool want = n < ARRAY_SIZE(listed) && listed[n] == i;

		KUNIT_EXPECT_EQ_MSG(test, mt7932_sta_chan(i, &c), want, "channel %u", i);
		if (!want)
			continue;
		n++;
		KUNIT_EXPECT_EQ(test, c.primary, i);
		KUNIT_EXPECT_EQ(test, c.band, i < 14 ? 1 : 2);
		KUNIT_EXPECT_EQ(test, c.freq, i < 14 ? 2407 + 5 * i : 5000 + 5 * i);
	}
	KUNIT_EXPECT_EQ(test, n, ARRAY_SIZE(listed));
}

/* 2.4 GHz is band 1, 5 GHz is band 2. No CCK on either. */
static void sta_chan_records_test(struct kunit *test)
{
	struct mt7932_sta_chan two, five;
	u8 body[200];
	u32 ms;

	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(6, &two));
	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(36, &five));
	mt7932_sta_build_bss(body, &two, ap, "net", 3, 0x40, true, true);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 44), 0x3fc0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 46), 0x40);
	KUNIT_EXPECT_EQ(test, body[52], 1);
	KUNIT_EXPECT_EQ(test, body[55], BIT(1));
	KUNIT_EXPECT_EQ(test, body[69], 1);
	KUNIT_EXPECT_EQ(test, body[70], 6);
	mt7932_sta_build_peer(body, &two, ap, 1, 0x40, true,
			      MT7932_STA_PEER_AP);
	KUNIT_EXPECT_EQ(test, body[13], BIT(1));
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 14), 0x3fc0);
	mt7932_sta_build_bss(body, &five, ap, "net", 3, 0x40, true, true);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 44), 0x3fc0);
	KUNIT_EXPECT_EQ(test, body[52], 2);
	KUNIT_EXPECT_EQ(test, body[55], BIT(3));
	KUNIT_EXPECT_EQ(test, body[69], 2);
	KUNIT_EXPECT_EQ(test, body[70], 36);
	mt7932_sta_build_channel(body, &two, 3, false, 4000);
	KUNIT_EXPECT_EQ(test, body[3], 6);
	KUNIT_EXPECT_EQ(test, body[5], 1);
	KUNIT_EXPECT_EQ(test, body[7], 6);
	/* A grant for another channel isn't ours. */
	body[2] = 0;
	KUNIT_EXPECT_EQ(test, mt7932_sta_grant(body, 16, 0, 6, 3, &ms), 1);
	KUNIT_EXPECT_EQ(test, mt7932_sta_grant(body, 16, 0, 36, 3, &ms), 0);
}

/* A key is there with its flag and its cipher, and gone with neither. A dead chip is neither. */
static void sta_key_shown_test(struct kunit *test)
{
	static const u8 ciphers[] = { 4, 11, 12 };	/* CCMP, GCMP, GCMP-256 */
	const u32 k0 = BIT(25);
	unsigned int i, j;

	for (i = 0; i < ARRAY_SIZE(ciphers); i++) {
		u32 k2 = ciphers[i] << 16;

		for (j = 0; j < ARRAY_SIZE(ciphers); j++)
			KUNIT_EXPECT_EQ(test, mt7932_sta_key_shown(k0, k2, ciphers[j]), i == j);
		KUNIT_EXPECT_TRUE(test, mt7932_sta_key_shown(k0 | 0x1234, k2 | 0xffc0ffff, ciphers[i]));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_key_shown(0, k2, ciphers[i]));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_key_shown(k0, 0, ciphers[i]));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_key_shown(U32_MAX, k2, ciphers[i]));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_key_shown(k0, U32_MAX, ciphers[i]));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_key_gone(0, k2));
	}
	KUNIT_EXPECT_FALSE(test, mt7932_sta_key_shown(k0, 0, 0));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_key_gone(0, 0));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_key_gone(~k0, ~(u32)GENMASK(20, 16)));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_key_gone(k0, 0));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_key_gone(U32_MAX, U32_MAX));
	KUNIT_EXPECT_EQ(test, MT7932_STA_WTBL_WORD(4, 2), 0x38408);
	KUNIT_EXPECT_EQ(test, MT7932_STA_WTBL_WORD(5, 0), 0x38500);
}

static void sta_basic_set_test(struct kunit *test)
{
	struct mt7932_sta_chan two, five;

	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(1, &two));
	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(157, &five));
	KUNIT_EXPECT_EQ(test, mt7932_sta_basic_set(&two, 0x00f), 0x0040);
	KUNIT_EXPECT_EQ(test, mt7932_sta_basic_set(&two, 0xfff), 0x3fc0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_basic_set(&two, 0x010), 0x0040);
	KUNIT_EXPECT_EQ(test, mt7932_sta_basic_set(&five, 0x15), 0x0540);
	KUNIT_EXPECT_EQ(test, mt7932_sta_basic_set(&five, 0xff), 0x3fc0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_basic_set(&two, 0), 0x0040);
	KUNIT_EXPECT_EQ(test, mt7932_sta_basic_set(&five, 0), 0x0040);
}

static void sta_frame(u8 *p, u16 fc, const u8 *a1)
{
	memset(p, 0, 64);
	put_unaligned_le16(fc, p);
	memcpy(p + 4, a1, 6);
	memcpy(p + 10, own, 6);
	memcpy(p + 16, a1, 6);
}

/* What mac80211 uses to check a silent AP has to pass: a null frame to it,
 * with or without the power management bit. A probe request doesn't.
 */
static void sta_keepalive_test(struct kunit *test)
{
	static const u8 all[6] = { 255, 255, 255, 255, 255, 255 };
	u8 p[64];

	sta_frame(p, 0x0148, ap);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_may_send(p, 24, own, ap, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, 24, own, ap, true));
	sta_frame(p, 0x1148, ap);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_may_send(p, 24, own, ap, false));
	sta_frame(p, 0x0148, all);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, 24, own, ap, false));
	sta_frame(p, 0x0040, ap);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, 40, own, ap, false));
	sta_frame(p, 0x0040, all);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, 40, own, ap, false));
}

/* Open System and SAE, no other algorithm and no truncated frame. */
static void sta_auth_alg_test(struct kunit *test)
{
	unsigned int alg;
	u8 p[64];

	sta_frame(p, 0x00b0, ap);
	for (alg = 0; alg <= U16_MAX; alg++) {
		put_unaligned_le16(alg, p + 24);
		if (mt7932_sta_may_send(p, 30, own, ap, false) != (alg == 0 || alg == 3))
			KUNIT_FAIL(test, "algorithm %u", alg);
	}
	put_unaligned_le16(3, p + 24);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, 29, own, ap, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, 30, own, ap, true));
	memcpy(p + 16, own, 6);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, 30, own, ap, false));
}

/* The window keeps its other half and reaches the radio's registers. */
static void sta_listen_test(struct kunit *test)
{
	static const u8 five[16] = { 1, 2, 157, 0, 0, 157 }, two[16] = { 1, 1, 6, 0, 0, 6 };
	static const u8 off[16] = {};
	struct mt7932_sta_chan c;
	u8 body[16];

	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(157, &c));
	mt7932_sta_build_listen(body, &c, true);
	KUNIT_EXPECT_MEMEQ(test, body, five, sizeof(five));
	mt7932_sta_build_listen(body, &c, false);
	KUNIT_EXPECT_MEMEQ(test, body, off, sizeof(off));
	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(6, &c));
	mt7932_sta_build_listen(body, &c, true);
	KUNIT_EXPECT_MEMEQ(test, body, two, sizeof(two));
}

/* Data and QoS data wait for an answer, null and QoS null don't. */
static void sta_wants_answer_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, mt7932_sta_wants_answer(0x0108));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_wants_answer(0x4188));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_wants_answer(0x0148));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_wants_answer(0x11c8));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_wants_answer(0x00d0));
}

/* Asked after 7 s of silence, never before, and a frame starts the time again. */
static void sta_watch_test(struct kunit *test)
{
	const u64 s = 1000000000ULL;

	KUNIT_EXPECT_EQ(test, mt7932_sta_watch_left(100 * s, 100 * s), 7 * s);
	KUNIT_EXPECT_EQ(test, mt7932_sta_watch_left(100 * s, 103 * s), 4 * s);
	KUNIT_EXPECT_EQ(test, mt7932_sta_watch_left(100 * s, 107 * s - 1), 1);
	KUNIT_EXPECT_EQ(test, mt7932_sta_watch_left(100 * s, 107 * s), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_watch_left(0, 500 * s), 0);
	/* Another processor may have heard a frame just now. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_watch_left(100 * s + 5, 100 * s), 7 * s);
	/* Idle after a second, asked again whether the AP knows us after half a minute. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_left(100 * s, MT7932_STA_IDLE_NS, 100 * s + 5), s - 5);
	KUNIT_EXPECT_EQ(test, mt7932_sta_left(100 * s, MT7932_STA_IDLE_NS, 101 * s), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_left(100 * s, MT7932_STA_KNOWN_NS, 129 * s), s);
	KUNIT_EXPECT_EQ(test, mt7932_sta_left(100 * s, MT7932_STA_KNOWN_NS, 131 * s), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_left(100 * s + 5, MT7932_STA_KNOWN_NS, 100 * s), 30 * s);
}

/* Only the AP in use on its own channel. */
static void sta_ap_test(struct kunit *test)
{
	static const u8 one[6] = { 2, 0, 0, 0, 0, 2 }, two[6] = { 2, 0, 0, 0, 0, 3 };
	struct mt7932_sta_chan c;

	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(157, &c));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ap_is(one, &c, one, 157));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ap_is(one, &c, one, 149));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ap_is(one, &c, two, 157));
}

/* What only ends something goes through without a country, and nothing else does. */
static void sta_ends_test(struct kunit *test)
{
	struct mt7932_sta_chan c;
	unsigned int cid, length;
	u8 body[200];

	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(36, &c));
	mt7932_sta_build_bss(body, &c, ap, "lab", 3, BIT(6), true, true);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(0x12, body, 116));
	mt7932_sta_build_bss(body, &c, ap, "lab", 3, BIT(6), true, false);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(0x12, body, 116));
	mt7932_sta_build_bss(body, &c, ap, "lab", 3, BIT(6), false, false);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ends(0x12, body, 116));
	mt7932_sta_build_channel(body, &c, 1, false, 4000);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(0x1c, body, 24));
	mt7932_sta_build_channel(body, &c, 1, true, 0);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ends(0x1c, body, 24));
	mt7932_sta_build_listen(body, &c, true);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(0xfc, body, 16));
	mt7932_sta_build_listen(body, &c, false);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ends(0xfc, body, 16));
	mt7932_sta_build_active(body, own, true);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(0x11, body, 12));
	mt7932_sta_build_active(body, own, false);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ends(0x11, body, 12));
	mt7932_sta_build_key(body, 0, ap, true, true, 0, 4, body, 16);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(0x07, body, 64));
	mt7932_sta_build_key(body, 0, ap, false, true, 0, 4, body, 16);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ends(0x07, body, 64));
	mt7932_sta_build_remove(body);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ends(0x14, body, MT7932_STA_REMOVE));
	memset(body, 0, sizeof(body));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ends(0x17, body, 4));
	put_unaligned_le16(15, body + 16);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(0x6b, body, 32));
	put_unaligned_le16(2, body + 16);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ends(0x6b, body, 32));
	/* With another length it is something else, and so is any other command. */
	memset(body, 0, sizeof(body));
	for (cid = 0; cid < 256; cid++) {
		KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(cid, body, 0));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(cid, body, sizeof(body)));
		switch (cid) {
		case 0x07: case 0x11: case 0x12: case 0x14: case 0x17:
		case 0x1c: case 0x6b: case 0xfc:
			continue;
		}
		for (length = 0; length <= sizeof(body); length++)
			KUNIT_EXPECT_FALSE(test, mt7932_sta_ends(cid, body, length));
	}
}

/* For indoor channels: a beacon from this attempt, and a recent one. */
static void sta_fresh_test(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, mt7932_sta_fresh(0, 0, 100, 500));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_fresh(1000, 1000, 1100, 500));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_fresh(1001, 1000, 1100, 500));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_fresh(1001, 1000, 1500, 500));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_fresh(1001, 1000, 1501, 500));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_fresh(1200, 1000, 1100, 500));
}

/* BSS 0, DTIM period, AID, beacon interval, and no U-APSD. */
static void sta_pm_test(struct kunit *test)
{
	static const u8 want[12] = { 0, 3, 0x34, 0x02, 100, 0 };
	u8 body[12];

	memset(body, 0xff, sizeof(body));
	mt7932_sta_build_pm(body, 0x234, 100, 3);
	KUNIT_EXPECT_MEMEQ(test, body, want, sizeof(want));
}

/* The firmware's report counts for our BSS only, and only when it is whole. */
static void sta_beacon_lost_test(struct kunit *test)
{
	static const u8 ours[4] = { 0, 1, 4, 0 }, other[4] = { 1, 1, 4, 0 };

	KUNIT_EXPECT_TRUE(test, mt7932_sta_beacon_lost(ours, 4));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_beacon_lost(ours, 3));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_beacon_lost(other, 4));
}

/* Pairwise and group key name their own table entry, removal has no key. */
static void sta_key_test(struct kunit *test)
{
	u8 key[32], body[64];
	unsigned int i;

	for (i = 0; i < 32; i++)
		key[i] = 0xa0 + i;
	mt7932_sta_build_key(body, 0, ap, true, true, 0, 4, key, 16);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body), 0x00010101);
	KUNIT_EXPECT_MEMEQ(test, body + 4, ap, 6);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 10), 0x10000400);
	KUNIT_EXPECT_EQ(test, body[14], MT7932_STA_WTBL_AP);
	KUNIT_EXPECT_MEMEQ(test, body + 16, key, 16);
	KUNIT_EXPECT_NULL(test, memchr_inv(body + 32, 0, 32));
	mt7932_sta_build_key(body, 1, ap, true, false, 2, 4, key, 16);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body), 0x00000001);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 10), 0x10020401);
	KUNIT_EXPECT_EQ(test, body[14], MT7932_STA_WTBL_BMC);
	mt7932_sta_build_key(body, 0, ap, false, true, 0, 4, key, 16);
	KUNIT_EXPECT_EQ(test, body[0], 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(body + 16, 0, 48));
	/* GCMP with 256 bits fills the key field, and nothing after it. */
	mt7932_sta_build_key(body, 0, ap, true, true, 0, 12, key, 32);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 10), 0x20000c00);
	KUNIT_EXPECT_MEMEQ(test, body + 16, key, 32);
	KUNIT_EXPECT_NULL(test, memchr_inv(body + 48, 0, 16));
}

/* Packet number 0x060504030201, as mac80211 reads it from the header. */
static void sta_ccmp_header_test(struct kunit *test)
{
	static const u8 pn[6] = { 1, 2, 3, 4, 5, 6 };
	static const u8 want[8] = { 1, 2, 0, 0xa0, 3, 4, 5, 6 };
	u8 h[8];

	mt7932_sta_ccmp_header(h, pn, 2);
	KUNIT_EXPECT_MEMEQ(test, h, want, sizeof(h));
}

static void sta_encrypt_test(struct kunit *test)
{
	u8 p[64], a[64], b[64];

	sta_frame(p, 0x4108, ap);
	mt7932_sta_build_txd(a, p, 64, 0, false, 1, 0x1000, MT7932_STA_WTBL_AP, false);
	mt7932_sta_build_txd(b, p, 64, 0, false, 1, 0x1000, MT7932_STA_WTBL_AP, true);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(a + 12) ^ get_unaligned_le32(b + 12), BIT(1));
	put_unaligned_le32(get_unaligned_le32(a + 12), b + 12);
	KUNIT_EXPECT_MEMEQ(test, a, b, sizeof(a));
}

/* Same number and class is a copy, another class or a late one isn't. */
static void sta_twice_test(struct kunit *test)
{
	struct mt7932_sta_seen seen = {};
	unsigned int tid;
	u8 p[64];

	sta_frame(p, 0x0288, own);
	put_unaligned_le16(7 << 4, p + 22);
	for (tid = 0; tid < 16; tid++) {
		p[24] = tid;
		KUNIT_EXPECT_FALSE(test, mt7932_sta_twice(&seen, p, 40, 1000));
	}
	for (tid = 0; tid < 16; tid++) {
		p[24] = tid;
		KUNIT_EXPECT_TRUE(test, mt7932_sta_twice(&seen, p, 40, 2000));
	}
	KUNIT_EXPECT_FALSE(test, mt7932_sta_twice(&seen, p, 40, 200000000));
	/* Without a QoS field the bytes behind the header don't count. */
	sta_frame(p, 0x00b0, own);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_twice(&seen, p, 30, 1000));
	p[24] = 3;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_twice(&seen, p, 30, 1000));
}

static void goodbye(struct kunit *test)
{
	struct mt7932_sta_byes b = {};
	u8 p[60] = { 0xc0 }, q[60];
	unsigned int i, sent = 0;

	memcpy(p + 4, ap, 6);
	memcpy(p + 10, own, 6);
	memcpy(p + 16, ap, 6);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_is_goodbye(p, 26, own, ap, false, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_goodbye(p, 26, own, ap, true, false));
	/* The other filter knows nothing of it. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, 26, own, ap, false));
	/* Nothing but the reason, and with frame protection only a protected one. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_goodbye(p, 25, own, ap, false, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_goodbye(p, 27, own, ap, false, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_goodbye(p, 26, own, ap, false, true));
	p[1] = 0x40;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_is_goodbye(p, 26, own, ap, false, true));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_is_goodbye(p, 50, own, ap, false, true));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_goodbye(p, 51, own, ap, false, true));
	/* Any other bit in the addresses: another AP, a group, another sender. */
	for (i = 4 * 8; i < 22 * 8; i++) {
		memcpy(q, p, sizeof(q));
		q[i / 8] ^= 1 << i % 8;
		KUNIT_EXPECT_FALSE_MSG(test, mt7932_sta_is_goodbye(q, 26, own, ap, false, false),
				       "bit %u", i);
	}
	memset(q + 4, 0xff, 6);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_goodbye(q, 26, own, ap, false, false));
	/* Of all types and flags only these two, with retry, power bits or protected. */
	for (i = 0; i < 65536; i++) {
		put_unaligned_le16(i, p);
		sent += mt7932_sta_is_goodbye(p, 26, own, ap, false, false);
		if (mt7932_sta_is_goodbye(p, 26, own, ap, false, false) &&
		    (i & 0xff) != 0xc0 && (i & 0xff) != 0xa0)
			KUNIT_FAIL(test, "type %04x", i);
	}
	KUNIT_EXPECT_EQ(test, sent, 2 * 16);

	KUNIT_EXPECT_FALSE(test, mt7932_sta_bye(&b, false));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_bye(&b, true));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_bye(&b, true));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_bye(&b, true));
	for (i = 0, sent = 2; i < 300; i++) {
		b.now = 0;	/* the next connection */
		sent += mt7932_sta_bye(&b, true);
	}
	/* The first connection had both of its own. */
	KUNIT_EXPECT_EQ(test, sent, 2 + 300);
	KUNIT_EXPECT_EQ(test, b.all, 2 + 300);
}

/* Whatever is asked for, no cell may end up above the cap or above what it was. */
static void quieter(struct kunit *test)
{
	static const u32 less[] = { 0, 1, 9, 10, 50, U32_MAX };
	u8 page[44 + 122], old[sizeof(page)];
	int i, n;

	for (n = 0; n < ARRAY_SIZE(less); n++) {
		for (i = 0; i < sizeof(page); i++)
			page[i] = i * 37;
		page[0] = 3;
		page[4] = 1;
		KUNIT_ASSERT_GE(test, mt7932_sta_cap_page(page, sizeof(page)), 0);
		memcpy(old, page, sizeof(page));
		mt7932_sta_quieter_page(page, less[n]);
		KUNIT_EXPECT_MEMEQ(test, page, old, 45);
		for (i = 45; i < sizeof(page); i++) {
			if (old[i] == MT7932_STA_NOT_PERMITTED) {
				KUNIT_EXPECT_EQ(test, page[i], old[i]);
				continue;
			}
			KUNIT_EXPECT_NE(test, page[i], MT7932_STA_NOT_PERMITTED);
			KUNIT_EXPECT_EQ(test, (s8)page[i],
					min((s8)old[i], (s8)(13 - (int)min(less[n], 9U))));
		}
	}
}

/* Every command there can be: exactly these pass, by number, extension, set and state. */
static void sta_command_test(struct kunit *test)
{
	static const u8 up[] = { 0x03, 0x05, 0x07, 0x11, 0x12, 0x13, 0x14, 0x16, 0x17,
				 0x1c, 0x1d, 0x6b, 0x0f, 0x5d, 0xca, 0xd6, 0xf6, 0xfc };
	static const u8 down[] = { 0x02, 0x0f, 0x11, 0x28, 0x3e, 0x5a, 0x5d, 0x6b, 0x70, 0x92,
				   0x9b, 0xc5, 0xca, 0xd6, 0xf6 };
	unsigned int cid, ext, set, active, n = 0;

	for (cid = 0; cid < 256; cid++)
		for (ext = 0; ext < 256; ext++)
			for (set = 0; set < 2; set++)
				for (active = 0; active < 2; active++)
					n += mt7932_sta_command(cid, ext, set, active);
	KUNIT_EXPECT_EQ(test, n, ARRAY_SIZE(up) + 1 + ARRAY_SIZE(down) + 2 + 1 + 3 + 2 + 2);
	/* The capabilities can be asked for at any time, never set. */
	KUNIT_EXPECT_TRUE(test, mt7932_sta_command(0x8a, 0, false, true));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_command(0x8a, 0, true, true));
	for (cid = 0; cid < ARRAY_SIZE(up); cid++)
		KUNIT_EXPECT_TRUE(test, mt7932_sta_command(up[cid], 0, true, true));
	for (cid = 0; cid < ARRAY_SIZE(down); cid++)
		KUNIT_EXPECT_TRUE(test, mt7932_sta_command(down[cid], 0, true, false));
	/* The eFuse can be read before the interface is up, and never written. */
	KUNIT_EXPECT_TRUE(test, mt7932_sta_command(0xed, 0x01, false, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_command(0xed, 0x01, true, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_command(0xed, 0x01, false, true));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_command(0xed, 0x01, true, true));
	/* No login by the firmware, up or down. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_command(0xea, 0x40, true, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_command(0xea, 0x40, true, true));
}

/* The commands with text: exactly what was loaded, nothing else. */
static void sta_text_test(struct kunit *test)
{
	u8 *mode = kunit_kzalloc(test, 2 * MT7932_STA_MODE_SIZE, GFP_KERNEL);
	u8 *records = kunit_kzalloc(test, 6 * MT7932_STA_CONFIG_RECORD, GFP_KERNEL);
	u8 *body = kunit_kzalloc(test, MT7932_STA_MODE_SIZE, GFP_KERNEL);
	const u8 *modes[] = { mode, mode + MT7932_STA_MODE_SIZE };
	unsigned int i;

	KUNIT_ASSERT_TRUE(test, mode && records && body);
	for (i = 0; i < 2 * MT7932_STA_MODE_SIZE; i++)
		mode[i] = i * 7 + i / 256;
	for (i = 0; i < 6 * MT7932_STA_CONFIG_RECORD; i++)
		records[i] = i * 5 + i / 256 + 1;

	memcpy(body, modes[1], MT7932_STA_MODE_SIZE);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_mode_ok(body, MT7932_STA_MODE_SIZE, modes, 2));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_mode_ok(body, MT7932_STA_MODE_SIZE, modes, 1));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_mode_ok(body, MT7932_STA_MODE_SIZE, modes, 0));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_mode_ok(body, MT7932_STA_MODE_SIZE - 1, modes, 2));
	for (i = 0; i < MT7932_STA_MODE_SIZE; i++) {
		body[i] ^= 1;
		KUNIT_EXPECT_FALSE(test, mt7932_sta_mode_ok(body, MT7932_STA_MODE_SIZE, modes, 2));
		body[i] ^= 1;
	}

	/* Six settings go out as four and two. */
	for (i = 0; i < 6; i += 4) {
		unsigned int n = min(4U, 6 - i), at;

		memset(body, 0, MT7932_STA_CONFIG_SIZE);
		body[4] = 1;
		body[8] = n;
		put_unaligned_le16(n * MT7932_STA_CONFIG_RECORD, body + 10);
		memcpy(body + 12, records + i * MT7932_STA_CONFIG_RECORD,
		       n * MT7932_STA_CONFIG_RECORD);
		KUNIT_EXPECT_TRUE(test, mt7932_sta_config_ok(body, MT7932_STA_CONFIG_SIZE,
							     records, 6));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_config_ok(body, MT7932_STA_CONFIG_SIZE,
							      NULL, 6));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_config_ok(body, MT7932_STA_CONFIG_SIZE - 1,
							      records, 6));
		for (at = 0; at < MT7932_STA_CONFIG_SIZE; at++) {
			body[at] ^= 0x10;
			KUNIT_EXPECT_FALSE_MSG(test, mt7932_sta_config_ok(body,
					       MT7932_STA_CONFIG_SIZE, records, 6),
					       "byte %u of %u", at, n);
			body[at] ^= 0x10;
		}
	}
}

static struct kunit_case mt7932_sta_test_cases[] = {
	KUNIT_CASE(sta_text_test),
	KUNIT_CASE(goodbye),
	KUNIT_CASE(quieter),
	KUNIT_CASE(sta_chan_list_test),
	KUNIT_CASE(sta_chan_records_test),
	KUNIT_CASE(sta_basic_set_test),
	KUNIT_CASE(sta_key_shown_test),
	KUNIT_CASE(sta_keepalive_test),
	KUNIT_CASE(sta_auth_alg_test),
	KUNIT_CASE(sta_listen_test),
	KUNIT_CASE(sta_ap_test),
	KUNIT_CASE(sta_ends_test),
	KUNIT_CASE(sta_command_test),
	KUNIT_CASE(sta_fresh_test),
	KUNIT_CASE(sta_watch_test),
	KUNIT_CASE(sta_wants_answer_test),
	KUNIT_CASE(sta_pm_test),
	KUNIT_CASE(sta_beacon_lost_test),
	KUNIT_CASE(sta_twice_test),
	KUNIT_CASE(sta_key_test),
	KUNIT_CASE(sta_ccmp_header_test),
	KUNIT_CASE(sta_encrypt_test),
	{}
};

static struct kunit_suite mt7932_sta_test_suite = {
	.name = "mt7932-sta",
	.test_cases = mt7932_sta_test_cases,
};

kunit_test_suite(mt7932_sta_test_suite);

MODULE_DESCRIPTION("KUnit tests for the MT7932 mac80211 station");
MODULE_LICENSE("GPL");
