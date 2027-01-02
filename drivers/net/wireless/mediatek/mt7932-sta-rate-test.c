// SPDX-License-Identifier: GPL-2.0-only
/* The host-managed station's formats, without the driver or a radio. */
#include <kunit/test.h>

#include "mt7932/packet.h"
#include "mt7932/sta-pace.h"
#include "mt7932/sta-rate.h"
#include "mt7932/protocol.h"
#include "mt7932/sta-wire.h"
#include "mt7932/sta-hole.h"
#include "mt7932/sta-amsdu.h"
#include "mt7932/sta-peer.h"

static const u8 own[] = { 2, 0, 0, 0, 0, 1 }, ap[] = { 2, 0, 0, 0, 0, 2 };

static u32 txs_word(u32 mode, u32 nss, u32 index, u32 bw, u32 extra)
{
	return FIELD_PREP(MT_TXS0_BW, bw) | extra |
	       FIELD_PREP(MT_TXS0_TX_RATE, FIELD_PREP(MT_TX_RATE_MODE, mode) |
			  FIELD_PREP(MT_TX_RATE_NSS, nss - 1) |
			  FIELD_PREP(MT_TX_RATE_IDX, index));
}

static void number_gaps(struct kunit *test)
{
	struct mt7932_sta_pn t = {};
	const u64 ms = 1000000, none = ~0ULL;
	unsigned int i;

	KUNIT_EXPECT_EQ(test, mt7932_sta_pn((const u8[]){ 0xf1, 2, 3, 4, 5, 6 }), 0x0605040302f1ULL);
	/* In a row, then two swapped inside an A-MPDU: nothing is lost. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_pn_seen(&t, 100, 0, 0));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_pn_seen(&t, 101, 0, 0));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, 103, 0, 0));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_pn_seen(&t, 102, 0, 10 * ms));
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 20 * ms), none);
	/* A second gap within the first one's time: its own 30 ms count. */
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, 105, 0, 25 * ms));
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 31 * ms), 24 * ms);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 55 * ms), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 56 * ms), none);	/* once */
	/* A repeated frame doesn't fill somebody else's gap: 1, 3, 1 and 1, 3, 2. */
	memset(&t, 0, sizeof(t));
	mt7932_sta_pn_seen(&t, 1, 0, 0);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, 3, 0, 0));
	mt7932_sta_pn_seen(&t, 1, 0, 0);
	mt7932_sta_pn_seen(&t, 3, 0, 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 1 * ms), 29 * ms);
	mt7932_sta_pn_seen(&t, 2, 0, 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 40 * ms), none);
	/* A whole window in reverse order, and one step more than a window */
	mt7932_sta_pn_seen(&t, 3 + 64, 0, 50 * ms);
	for (i = 63; i; i--)
		mt7932_sta_pn_seen(&t, 3 + i, 0, 50 * ms);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 90 * ms), none);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, 67 + 65, 0, 100 * ms));
	for (i = 64; i; i--)
		mt7932_sta_pn_seen(&t, 67 + i, 0, 100 * ms);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 140 * ms), none);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, 1ULL << 47, 0, 200 * ms));
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 230 * ms), 0);
}

/* The AP's block ack frames take numbers as well. The firmware reports them. */
static void numbers_told(struct kunit *test)
{
	static const struct { u8 before, missing, after, skipped; bool listen; } row[] = {
		{ 0, 1, 0, 0, true },	/* a key frame */
		{ 1, 1, 0, 0, false },	/* the event comes first */
		{ 0, 1, 1, 0, false },	/* or the next frame does */
		{ 1, 2, 1, 0, false },
		{ 1, 2, 0, 0, true },	/* a key frame beside it */
		{ 3, 1, 0, 0, false },
		{ 1, 2, 0, 1, true },	/* and one that got lost on the air, could be a key */
		{ 1, 3, 0, 2, false },	/* two that got lost aren't */
	};
	const u64 ms = 1000000;
	struct mt7932_sta_pn t;
	unsigned int i, k;

	for (i = 0; i < ARRAY_SIZE(row); i++) {
		memset(&t, 0, sizeof(t));
		mt7932_sta_pn_told(&t);		/* before the first frame: that one is the start */
		mt7932_sta_pn_seen(&t, 10, 0, 0);
		for (k = 0; k < row[i].before; k++)
			mt7932_sta_pn_told(&t);
		KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, 11 + row[i].missing,
							   row[i].skipped, 0));
		for (k = 0; k < row[i].after; k++)
			mt7932_sta_pn_told(&t);
		KUNIT_EXPECT_EQ_MSG(test, mt7932_sta_pn_wait(&t, 31 * ms),
				    row[i].listen ? 0 : ~0ULL, "row %u", i);
	}
	/* One without a number excuses nothing later. */
	memset(&t, 0, sizeof(t));
	mt7932_sta_pn_seen(&t, 10, 0, 0);
	mt7932_sta_pn_told(&t);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_pn_seen(&t, 11, 0, 0));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, 13, 0, 0));
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 31 * ms), 0);
	/* Nor does one that explained a hole. */
	mt7932_sta_pn_told(&t);
	mt7932_sta_pn_seen(&t, 15, 0, 100 * ms);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 131 * ms), ~0ULL);
	mt7932_sta_pn_seen(&t, 17, 0, 200 * ms);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, 231 * ms), 0);
}

/* Lost on the air or kept by the firmware: the sequence numbers tell. */
static void lost_or_kept(struct kunit *test)
{
	struct mt7932_sta_pn t = {};
	const u64 ms = 1000000, none = ~0ULL;
	u64 pn = 100, now = 1000 * ms;
	unsigned int i;

	/* A frame swaps places, and its class says so too. */
	mt7932_sta_pn_seen(&t, pn, 0, now);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, pn + 2, 1, now));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_pn_seen(&t, pn + 1, -1, now));
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, now + 40 * ms), none);
	/* The first single loss could still be a key. */
	pn += 4;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, pn, 1, now));
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, now + 40 * ms), 0);
	/* On a bad link there are more, also after a time of listening. */
	for (i = 0; i < 50; i++) {
		mt7932_sta_pn_restart(&t);
		now += 900 * ms;
		mt7932_sta_pn_seen(&t, pn, 0, now);
		pn += 2;
		KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, pn, 1, now));
		KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, now + 40 * ms), none);
	}
	/* A kept frame shows there as well, and with 1000 frames behind it. */
	now += 900 * ms;
	pn += 3;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, pn, 1, now));
	for (i = 0; i < 1000; i++)
		mt7932_sta_pn_seen(&t, ++pn, 0, now + 10 * ms);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, now + 40 * ms), 0);
	/* Lost in one class, noticed in the other first. */
	now += 900 * ms;
	pn += 2;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pn_seen(&t, pn, 0, now));
	mt7932_sta_pn_seen(&t, ++pn, 1, now + 5 * ms);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, now + 40 * ms), none);
	/* After a good while without a loss a single one counts again, two don't. */
	now += 11000 * ms;
	pn += 2;
	mt7932_sta_pn_seen(&t, pn, 1, now);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, now + 40 * ms), 0);
	now += 11000 * ms;
	pn += 3;
	mt7932_sta_pn_seen(&t, pn, 2, now);
	KUNIT_EXPECT_EQ(test, mt7932_sta_pn_wait(&t, now + 40 * ms), none);
}

static void no_answer(struct kunit *test)
{
	struct mt7932_sta_quiet q = {};
	const u64 ms = 1000000;
	unsigned int i;

	/* Three frames in a second without an answer, as after a missed goodbye. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 5000 * ms, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 5200 * ms, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 5900 * ms, false));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_quiet_sent(&q, 6000 * ms, false));
	/* Not again for 20 s, even when the sender goes on. */
	for (i = 1; i < 20; i++)
		KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, (6000 + 1000 * i) * ms, false));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_quiet_sent(&q, 26000 * ms, false));
	/* One frame long ago, then the start of something new. */
	mt7932_sta_quiet_heard(&q);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 47000 * ms, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 53000 * ms, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 53001 * ms, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 53002 * ms, false));
	/* DHCP without an answer, as the Neo sent it on 28 December 2026. */
	memset(&q, 0, sizeof(q));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 60000 * ms, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 62002 * ms, false));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_quiet_sent(&q, 64004 * ms, false));
	memset(&q, 0, sizeof(q));
	/* With answers in between never. */
	mt7932_sta_quiet_heard(&q);
	for (i = 0; i < 100; i++) {
		KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, (70000 + 900 * i) * ms, false));
		mt7932_sta_quiet_heard(&q);
	}

	/* A null frame is a question by itself, but the pause holds for it too. */
	memset(&q, 0, sizeof(q));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_quiet_sent(&q, 100000 * ms, true));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 119999 * ms, true));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_quiet_sent(&q, 120000 * ms, true));
	/* Nor does it make the frames after it look unanswered for long. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 150000 * ms, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 150001 * ms, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_quiet_sent(&q, 150002 * ms, false));
}

static void long_frames(struct kunit *test)
{
	static const u16 strange[] = { 40, 499, 565, 400, MT7932_RX_CAPACITY };
	struct mt7932_sta_join j = {};
	unsigned int n;
	u8 head[4], *tail = kunit_kzalloc(test, 512, GFP_KERNEL);
	u8 *piece = kunit_kmalloc(test, MT7932_RX_CAPACITY, GFP_KERNEL);
	unsigned int i;

	/* Frames may be split. Transmit status, returned buffers, events and
	 * unknown types may not.
	 */
	for (i = 0; i < 32; i++) {
		put_unaligned_le32(i << 27, head);
		KUNIT_EXPECT_EQ(test, mt7932_sta_joinable(head, 4), i == 2 || i == 8);
		put_unaligned_le32(i << 27 | 1 << 16, head);
		KUNIT_EXPECT_EQ(test, mt7932_sta_joinable(head, 4), i == 2 || i == 7 || i == 8);
		KUNIT_EXPECT_FALSE(test, mt7932_sta_joinable(head, 3));
	}
	j.data = kunit_kmalloc(test, MT7932_STA_JOIN_MAX, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, piece);
	KUNIT_ASSERT_NOT_NULL(test, tail);
	KUNIT_ASSERT_NOT_NULL(test, j.data);
	/* An A-MSDU of an HT AP: two pieces, in order. */
	memset(piece, 0x11, MT7932_RX_CAPACITY);
	put_unaligned_le32(2U << 27 | (MT7932_RX_CAPACITY + 100), piece);
	KUNIT_EXPECT_EQ(test, mt7932_sta_join(&j, piece, MT7932_RX_CAPACITY, false), 0);
	memset(tail, 0x22, 104);
	KUNIT_EXPECT_EQ(test, mt7932_sta_join(&j, tail, 104, true), MT7932_RX_CAPACITY + 104);
	KUNIT_EXPECT_EQ(test, j.data[MT7932_RX_CAPACITY - 1], 0x11);
	KUNIT_EXPECT_EQ(test, j.data[MT7932_RX_CAPACITY], 0x22);
	/* Five fit, six don't, and the next frame is good again. */
	for (n = 5; n <= 6; n++) {
		put_unaligned_le32(2U << 27 | n * MT7932_RX_CAPACITY, piece);
		for (i = 1; i < n; i++)
			KUNIT_EXPECT_EQ(test, mt7932_sta_join(&j, piece, MT7932_RX_CAPACITY,
							      false), 0);
		KUNIT_EXPECT_EQ(test, mt7932_sta_join(&j, piece, MT7932_RX_CAPACITY, true),
				n == 5 ? MT7932_STA_JOIN_MAX : -EMSGSIZE);
	}
	/* A chain that lost a piece shows it: the end is too short or too long for
	 * the rest, a middle piece isn't full or is one too many.
	 */
	put_unaligned_le32(2U << 27 | (MT7932_RX_CAPACITY + 500), piece);
	for (i = 0; i < ARRAY_SIZE(strange); i++) {
		KUNIT_EXPECT_EQ(test, mt7932_sta_join(&j, piece, MT7932_RX_CAPACITY, false), 0);
		KUNIT_EXPECT_EQ(test, mt7932_sta_join(&j, piece, strange[i], i < 3), -ESTALE);
		KUNIT_EXPECT_FALSE(test, j.open);
	}
	KUNIT_EXPECT_EQ(test, mt7932_sta_join(&j, piece, MT7932_RX_CAPACITY, false), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_join(&j, tail, 500, true), MT7932_RX_CAPACITY + 500);
}

static void tx_rate(struct kunit *test)
{
	struct rate_info r;

	/* 6 Mbit/s as the station sends it, and as the Neo reported it back. */
	KUNIT_ASSERT_TRUE(test, mt7932_sta_tx_rate(0x4b, 2, &r));
	KUNIT_EXPECT_EQ(test, cfg80211_calculate_bitrate(&r), 60);
	/* The transmit status inside an event 0f, as the Neo sent it with WMM. */
	KUNIT_ASSERT_TRUE(test, mt7932_sta_tx_rate(0x9c40804b, 2, &r));
	KUNIT_EXPECT_EQ(test, cfg80211_calculate_bitrate(&r), 60);
	KUNIT_ASSERT_TRUE(test, mt7932_sta_tx_rate(txs_word(MT_PHY_TYPE_OFDM, 1, 12, 0, 0), 2, &r));
	KUNIT_EXPECT_EQ(test, cfg80211_calculate_bitrate(&r), 540);
	KUNIT_ASSERT_TRUE(test, mt7932_sta_tx_rate(txs_word(MT_PHY_TYPE_HT, 2, 15, 0, 0), 2, &r));
	KUNIT_EXPECT_EQ(test, cfg80211_calculate_bitrate(&r), 1300);
	KUNIT_ASSERT_TRUE(test, mt7932_sta_tx_rate(txs_word(MT_PHY_TYPE_VHT, 2, 8, 0, 0), 2, &r));
	KUNIT_EXPECT_EQ(test, cfg80211_calculate_bitrate(&r), 1560);
	KUNIT_ASSERT_TRUE(test, mt7932_sta_tx_rate(txs_word(MT_PHY_TYPE_HE_SU, 2, 11, 2,
						       MT_TXS0_AMPDU), 2, &r));
	KUNIT_EXPECT_EQ(test, r.bw, RATE_INFO_BW_80);
	KUNIT_EXPECT_EQ(test, cfg80211_calculate_bitrate(&r), 12009);
	/* Two space-time streams carry one stream of data. */
	KUNIT_ASSERT_TRUE(test, mt7932_sta_tx_rate(txs_word(MT_PHY_TYPE_HE_SU, 2, 0, 0,
						       MT_TX_RATE_STBC), 2, &r));
	KUNIT_EXPECT_EQ(test, r.nss, 1);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_rate(txs_word(MT_PHY_TYPE_VHT, 2, 10, 0, 0), 2, &r));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_rate(txs_word(MT_PHY_TYPE_HE_SU, 3, 1, 0, 0), 2, &r));
}

static void rx_rate(struct kunit *test)
{
	static struct ieee80211_rate rates[] = { { .bitrate = 60 }, { .bitrate = 540 } };
	const struct ieee80211_supported_band band = { .bitrates = rates, .n_bitrates = 2 };
	struct ieee80211_rx_status s = {};

	KUNIT_ASSERT_TRUE(test, mt7932_sta_rx_rate(12 | 1 << 24, 2, &band, &s));
	KUNIT_EXPECT_EQ(test, (int)s.encoding, RX_ENC_LEGACY);
	KUNIT_EXPECT_EQ(test, (int)s.rate_idx, 1);
	/* 48 Mbit/s isn't in this band's list. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_rx_rate(8 | 1 << 24, 2, &band, &s));
	memset(&s, 0, sizeof(s));
	KUNIT_ASSERT_TRUE(test, mt7932_sta_rx_rate(9 | 1 << 7 | 1 << 15 | 4 << 24, 2, &band, &s));
	KUNIT_EXPECT_EQ(test, (int)s.encoding, RX_ENC_VHT);
	KUNIT_EXPECT_EQ(test, (int)s.nss, 2);
	KUNIT_EXPECT_EQ(test, (int)s.rate_idx, 9);
	KUNIT_EXPECT_TRUE(test, s.enc_flags & RX_ENC_FLAG_SHORT_GI);
	memset(&s, 0, sizeof(s));
	KUNIT_ASSERT_TRUE(test, mt7932_sta_rx_rate(11 | 1 << 7 | 2 << 12 | 1 << 15 | 8 << 24, 2,
						   &band, &s));
	KUNIT_EXPECT_EQ(test, (int)s.encoding, RX_ENC_HE);
	KUNIT_EXPECT_EQ(test, (int)s.bw, RATE_INFO_BW_80);
	KUNIT_EXPECT_EQ(test, (int)s.he_gi, NL80211_RATE_INFO_HE_GI_1_6);
	KUNIT_EXPECT_EQ(test, (int)s.enc_flags, 0);
}

static void sta_frame(u8 p[64], u16 fc, u8 tid)
{
	memset(p, 0, 64);
	put_unaligned_le16(fc, p);
	memcpy(p + 4, ap, ETH_ALEN);
	memcpy(p + 10, own, ETH_ALEN);
	memcpy(p + 16, ap, ETH_ALEN);
	put_unaligned_le16(0x123 << 4, p + 22);
	if ((fc & 0x8c) == 0x88)
		p[24] = tid;
}

static void frame_order(struct kunit *test)
{
	static const struct {
		u8 tid;
		u16 sn;
		u32 pn;
	} in[] = {
		{ 7, 0, 1 }, { 0, 4094, 2 }, { 0, 4095, 3 }, { 0, 0, 4 },	/* wraps */
		{ 7, 1, 5 }, { 0, 0, 4 },	/* a repetition */
		{ 0, 5, 9 }, { 0, 2, 6 },	/* four skipped, one of them late */
		{ 0, 6, 10 },
	};
	struct mt7932_sta_order o = {};
	unsigned int i;
	u8 p[64];

	for (i = 0; i < ARRAY_SIZE(in); i++) {
		sta_frame(p, 0x4288, in[i].tid);
		put_unaligned_le16(in[i].sn << 4, p + 22);
		p[26] = in[i].pn;
		p[27] = 0;
		put_unaligned_le32(0, p + 30);
		mt7932_sta_order_seen(&o, p, sizeof(p));
	}
	KUNIT_EXPECT_EQ(test, o.same, 1);
	KUNIT_EXPECT_EQ(test, o.late, 1);
	KUNIT_EXPECT_EQ(test, o.skipped, 4);
	KUNIT_EXPECT_EQ(test, o.old_pn, 2);
	/* Management and short frames don't count. */
	sta_frame(p, 0x00d0, 0);
	mt7932_sta_order_seen(&o, p, sizeof(p));
	sta_frame(p, 0x4288, 0);
	mt7932_sta_order_seen(&o, p, 25);
	KUNIT_EXPECT_EQ(test, o.late + o.same, 2);
}

static unsigned int order_missing(const struct mt7932_sta_order *o)
{
	unsigned int i, n = 0;

	for (i = 0; i < ARRAY_SIZE(o->missing[0]); i++)
		n += hweight64(o->missing[0][i]);
	return n;
}

static void order_put(struct mt7932_sta_order *o, u16 sn)
{
	u8 p[64];

	sta_frame(p, 0x4288, 0);
	put_unaligned_le16((sn & 0xfff) << 4, p + 22);
	mt7932_sta_order_chip(o, p, sizeof(p), 0);
}

static void frame_order_lost(struct kunit *test)
{
	struct mt7932_sta_order o = {};
	unsigned int i;

	/* 4094 and 0 are missing across the wrap, only 0 comes, and comes twice. */
	order_put(&o, 4093);
	order_put(&o, 4095);
	order_put(&o, 1);
	order_put(&o, 0);
	order_put(&o, 0);
	KUNIT_EXPECT_EQ(test, o.found, 1);
	KUNIT_EXPECT_EQ(test, o.again, 1);
	KUNIT_EXPECT_EQ(test, o.lost, 0);
	KUNIT_EXPECT_EQ(test, order_missing(&o), 1);
	/* Still in the window at 253, a whole window behind at 254. */
	for (i = 2; i <= 253; i++)
		order_put(&o, i);
	KUNIT_EXPECT_EQ(test, o.lost, 0);
	order_put(&o, 254);
	KUNIT_EXPECT_EQ(test, o.lost, 1);
	KUNIT_EXPECT_EQ(test, order_missing(&o), 0);
	/* Too late: counted once, as lost. */
	order_put(&o, 4094);
	KUNIT_EXPECT_EQ(test, o.found, 1);
	KUNIT_EXPECT_EQ(test, o.lost, 1);
	/* A jump further than the window. Every skipped number is in one place. */
	order_put(&o, 1254);
	KUNIT_EXPECT_EQ(test, o.skipped, 2 + 999);
	KUNIT_EXPECT_EQ(test, o.found + o.lost + order_missing(&o), o.skipped);
	KUNIT_EXPECT_EQ(test, order_missing(&o), 255);
	/* A new connection forgets what was missing. */
	o.known = 0;
	order_put(&o, 7);
	KUNIT_EXPECT_EQ(test, order_missing(&o), 0);
	KUNIT_EXPECT_EQ(test, o.lost, 1 + 744);
	/* One jump across the wrap: 4090 to 4095 and 0 to 2 are missing, all come. */
	memset(&o, 0, sizeof(o));
	order_put(&o, 4089);
	order_put(&o, 3);
	KUNIT_EXPECT_EQ(test, order_missing(&o), 9);
	for (i = 4090; i < 4096 + 3; i++)
		order_put(&o, i);
	KUNIT_EXPECT_EQ(test, o.found, 9);
	KUNIT_EXPECT_EQ(test, order_missing(&o), 0);
}

static void qos_descriptor(struct kunit *test)
{
	u8 p[64], d[64];

	sta_frame(p, 0x0188, 5);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_may_send(p, sizeof(p), own, ap, false));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, sizeof(p), own, ap, true));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, sizeof(p), own, own, false));
	mt7932_sta_build_txd(d, p, sizeof(p), 0, false, 7, 0x1000, 4, false);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 4), MT_TXD1_LONG_FORMAT | 4 |
			FIELD_PREP(MT_TXD1_TID, 5) | FIELD_PREP(MT_TXD1_HDR_INFO, 13) |
			FIELD_PREP(MT_TXD1_HDR_FORMAT, MT_HDR_FORMAT_802_11));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 8),
			FIELD_PREP(MT_TXD2_FRAME_TYPE, 2) | FIELD_PREP(MT_TXD2_SUB_TYPE, 8) |
			FIELD_PREP(GENMASK(25, 16), MT7932_STA_LIFE));	/* MAX_TX_TIME of connac3 */
	/* The chip numbers it, no power offset, aggregation allowed. */
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 12), FIELD_PREP(MT_TXD3_REM_TX_COUNT, 15));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 24), 0);
	/* Without a QoS header all stays as it was. */
	sta_frame(p, 0x0108, 0);
	mt7932_sta_build_txd(d, p, sizeof(p), 0, true, 7, 0x1000, 4, false);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 4), 0x80026004);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 12), 0x91237800);
	/* Four addresses, a goodbye and a probe request stay refused. */
	sta_frame(p, 0x0388, 0);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, sizeof(p), own, ap, false));
	sta_frame(p, 0x00c0, 0);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, sizeof(p), own, ap, false));
	sta_frame(p, 0x0040, 0);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, sizeof(p), own, ap, false));
}

static void edca(struct kunit *test)
{
	const struct mt7932_sta_edca q[4] = {
		[IEEE80211_AC_VO] = { 3, 7, 47, 2 }, [IEEE80211_AC_VI] = { 7, 15, 94, 2 },
		[IEEE80211_AC_BE] = { 15, 1023, 0, 3 }, [IEEE80211_AC_BK] = {},
	};
	static const u8 want[44] = {
		15, 0, 0xff, 3, 0, 0, 3, 0, 0, 0,	5, 0, 10, 0, 0, 0, 0, 0, 0, 0,
		7, 0, 15, 0, 94, 0, 2, 0, 0, 0,		3, 0, 7, 0, 47, 0, 2, 0, 0, 0,
		0, 1, 0, 0 };
	u8 body[44];

	mt7932_sta_build_edca(body, q, 0, true);
	KUNIT_EXPECT_MEMEQ(test, body, want, sizeof(want));
}

/* When to listen: ms since the last data, since the traffic began, since a stray block ack frame. */
static void listen_when(struct kunit *test)
{
	static const struct { int active, burst, back, action, key; bool busy; int left; } t[] = {
		{ 0, 9000, 0, 0, 0, false, 1000 },	/* traffic, without the switch */
		{ 400, 9000, 0, 0, 0, false, 600 },
		{ 1000, 9000, 0, 0, 0, false, 0 },	/* quiet */
		{ 0, 100, 0, 0, 0, true, 200 },		/* it has just begun */
		{ 0, 300, 0, 0, 0, true, 0 },		/* listens during the load */
		{ 300, 400, 0, 0, 0, true, 0 },		/* a single packet */
		{ 0, 9000, 100, 0, 0, true, 0 },	/* the AP's request, again after 1 s */
		{ 0, 9000, 1000, 0, 0, true, 400 },
		{ 0, 9000, 1500, 0, 0, true, 0 },
		{ 0, 9000, 1000, 1, 0, true, 0 },	/* its answer, again after 5 s */
		{ 0, 9000, 5000, 1, 0, true, 200 },
		{ 0, 9000, 5200, 1, 0, true, 0 },
		{ 0, 9000, 100, 2, 0, true, 200 },	/* an end, again at once */
		{ 0, 9000, 100, 9, 0, true, 0 },	/* nothing we know */
		{ 0, 100, 100, 2, 500, true, 0 },	/* a new key goes before all of that */
		{ 0, 9000, 0, 0, 500, false, 0 },
	};
	const u64 now = 1000ULL * NSEC_PER_SEC, ms = NSEC_PER_MSEC;
	struct mt7932_sta_run run = { .frames = MT7932_STA_LOAD, .open = true };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(t); i++) {
		u64 back = t[i].back ? now - t[i].back * ms : 0, left, again;

		run.burst = now - t[i].burst * ms;
		left = mt7932_sta_listen_left(now - t[i].active * ms, &run, back, t[i].action,
					      t[i].key ? now + t[i].key * ms : 0, t[i].busy, now,
					      &again);
		KUNIT_EXPECT_EQ_MSG(test, left, t[i].left * ms, "row %u", i);
		if (t[i].key)
			KUNIT_EXPECT_EQ(test, again, t[i].key * ms);
	}
}

/* Traffic of one class for @on ms out of every @every, a frame each @step ms, in both directions.
 * Fills in when we don't listen, and says how long the longest such time was after the first 5 s.
 */
static unsigned int deaf_times(bool *deaf, unsigned int n, unsigned int on, unsigned int every,
			       unsigned int step)
{
	const u64 start = 1000ULL * NSEC_PER_SEC, ms = NSEC_PER_MSEC;
	struct mt7932_sta_run r = { .burst = start, .open = true };
	unsigned int at, run = 0, most = 0;
	u64 active = start, again;

	for (at = 0; at < n; at++) {
		u64 now = start + at * ms;

		if (at % every < on && !(at % every % step)) {
			mt7932_sta_run_data(&r, active, now, 0);
			active = now;
			mt7932_sta_run_data(&r, active, now, 16);
		}
		deaf[at] = mt7932_sta_listen_left(active, &r, 0, 0, 0, true, now, &again);
		run = deaf[at] ? run + 1 : 0;
		if (at >= 5000)
			most = max(most, run);
	}
	return most;
}

/* The AP may send a key message once only. Once the agreements stand, it has to find us
 * listening at any time, in a load, in bursts and between single packets.
 */
static void key_frames_heard(struct kunit *test)
{
	static const struct { unsigned int on, every, step; } t[] = {
		{ 1000, 1000, 1 },	/* a load */
		{ 3000, 5000, 20 },	/* as a video comes in, 11 of 11 missed before */
		{ 500, 1500, 10 }, { 100, 3900, 10 },
		{ 1, 1100, 1 }, { 1, 1200, 1 }, { 3, 2000, 1 }, { 7, 3500, 1 }, { 1, 350, 1 },
	};
	unsigned int i;
	bool *deaf;

	deaf = kunit_kzalloc(test, 63000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, deaf);
	for (i = 0; i < ARRAY_SIZE(t); i++)
		KUNIT_EXPECT_EQ_MSG(test, deaf_times(deaf, 63000, t[i].on, t[i].every, t[i].step),
				    0, "%u of %u ms", t[i].on, t[i].every);
	/* After 5 s of quiet the agreements are gone, and each burst needs its room. */
	KUNIT_EXPECT_LE(test, deaf_times(deaf, 63000, 1000, 7000, 10), 300);
	KUNIT_EXPECT_GT(test, deaf_times(deaf, 63000, 1000, 7000, 10), 200);
}

/* Room for a first frame, and one for each class and direction, but not all at once. */
static void single_and_load(struct kunit *test)
{
	const u64 start = 1000ULL * NSEC_PER_SEC, ms = NSEC_PER_MSEC;
	struct mt7932_sta_run r = { .burst = start, .open = true };
	u64 now = start + 50 * ms, active = start;
	unsigned int i;

	KUNIT_EXPECT_TRUE(test, mt7932_sta_run_data(&r, active, now, 0));	/* after the login */
	KUNIT_EXPECT_EQ(test, r.burst, now);
	for (i = 1; i < 2000; i++)
		KUNIT_EXPECT_FALSE(test, mt7932_sta_run_data(&r, now + (i - 1) * ms, now + i * ms, 0));
	/* A download begins, which is another direction. The time between rooms is kept. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_run_data(&r, now + i * ms, now + i * ms, 16));
	active = now + 2600 * ms;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_run_data(&r, active - ms, active, 16));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_run_data(&r, active, active + ms, 16));
	/* The class of voice, by its fourth frame. */
	now = active + 2600 * ms;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_run_data(&r, now - ms, now, 6));
	/* Quiet for so long that the firmware ends them. */
	active = now;
	now += 4000 * ms;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_run_data(&r, active, active + 3900 * ms, 6));
	r.had = BIT(6);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_run_data(&r, active, active + 8000 * ms, 6));
}

/* A lost answer: the firmware asks again 5 s after the first time, the AP after one. Each
 * has to find room then, although it's a load, and we listen in between.
 */
static void block_ack_retry(struct kunit *test)
{
	static const u16 after[] = { 1000, 5000, 5 };
	const u64 back = 1000ULL * NSEC_PER_SEC, ms = NSEC_PER_MSEC;
	struct mt7932_sta_run run = { .frames = MT7932_STA_LOAD, .open = true };
	u64 now, again, deaf;
	unsigned int i, at;

	for (i = 0; i < ARRAY_SIZE(after); i++) {
		for (at = 0, deaf = 0; at < 8000; at++) {
			now = back + at * ms;
			if (mt7932_sta_listen_left(now, &run, back, i, 0, true, now, &again))
				deaf++;
			else if (at >= after[i] && at < after[i] + 100)
				KUNIT_FAIL(test, "kind %u: listens %u ms after it", i, at);
		}
		KUNIT_EXPECT_LE(test, deaf, 500);
	}
}

/* A quiet class beside a load: the firmware asks for it every 5 s, and gets its room twice. */
static void quiet_class(struct kunit *test)
{
	u8 answer[9] = { 3, 1, 7, 0, 0, 6 << 2 | 2 }, other[9] = { 3, 1, 7, 0, 0, 0 << 2 | 2 };
	const u8 ask[9] = { 3, 0, 7, 6 << 2 | 2 }, end[6] = { 3, 2, 0, 0x60 };
	const u64 start = 1000ULL * NSEC_PER_SEC, ms = NSEC_PER_MSEC;
	struct mt7932_sta_run r = {};
	unsigned int i, rooms = 0;

	for (i = 0; i < 100; i++)
		rooms += mt7932_sta_run_back(&r, answer, sizeof(answer), start);
	KUNIT_EXPECT_EQ(test, rooms, 2);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_run_back(&r, other, sizeof(other), start));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_run_back(&r, ask, sizeof(ask), start));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_run_back(&r, end, sizeof(end), start));
	for (i = 0; i < 7; i++)
		KUNIT_EXPECT_TRUE(test, mt7932_sta_run_back(&r, answer, i, start));
	/* It has a load after all, as when a download follows single pings. */
	for (i = 0; i < 50; i++)
		KUNIT_EXPECT_EQ(test, mt7932_sta_run_sent(&r, 0, start + i * NSEC_PER_MSEC), 0);
	/* 50 of voice in a second aren't a load. */
	for (i = 0; i < 3000; i += 20)
		KUNIT_EXPECT_EQ(test, mt7932_sta_run_sent(&r, 6, start + i * NSEC_PER_MSEC), 0);
	for (i = 3100; i < 3100 + MT7932_STA_DENSE - 1; i++)
		KUNIT_EXPECT_EQ(test, mt7932_sta_run_sent(&r, 6, start + i * NSEC_PER_MSEC), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_run_sent(&r, 6, start + i * NSEC_PER_MSEC), start);
	KUNIT_EXPECT_EQ(test, mt7932_sta_run_sent(&r, 6, start + i * NSEC_PER_MSEC), 0);
	for (i = 0, rooms = 0; i < 100; i++)
		rooms += mt7932_sta_run_back(&r, answer, sizeof(answer), start);
	KUNIT_EXPECT_EQ(test, rooms, 2);
	/* Not by itself, only after quiet or with a new key. */
	mt7932_sta_run_data(&r, start, start + 100 * ms, 0);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_run_back(&r, answer, sizeof(answer), start));
	mt7932_sta_run_data(&r, start, start + 4100 * ms, 0);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_run_back(&r, answer, sizeof(answer), start));
}

/* The firmware as it was measured: it asks for an agreement at a frame, not again within 5 s,
 * and ends one after 5 s without a load. It gets the answer only while there's room. A minute
 * of single frames, every @gap ms, then an upload.
 */
static void pings_then_load(struct kunit *test)
{
	static const unsigned int gaps[] = { 5, 20, 700, 1000, 1100, 1700, 3000 };
	const u8 answer[9] = { 3, 1, 7, 0, 0, 0 << 2 | 2 };
	const u64 start = 1000ULL * NSEC_PER_SEC, ms = NSEC_PER_MSEC;
	unsigned int i, at;

	for (i = 0; i < ARRAY_SIZE(gaps); i++) {
		struct mt7932_sta_run r = { .burst = start, .open = true };
		u64 now, again, late, active = start, back = 0, asked = 0, stands = 0;
		unsigned int deaf = 0, took = 0;

		for (at = 1; at < 75000; at++) {
			now = start + at * ms;
			if (at < 60000 ? !(at % gaps[i]) : true) {
				mt7932_sta_run_data(&r, active, now, 0);
				late = mt7932_sta_run_sent(&r, 0, now);
				if (late)
					back = late;
				active = now;
				if (!stands && (!asked || now - asked >= 5000 * ms)) {
					asked = now;
					if (mt7932_sta_listen_left(active, &r, back, 1, 0, true, now,
								   &again))
						stands = now;
					else if (mt7932_sta_run_back(&r, answer, sizeof(answer), now))
						back = now;
				}
			}
			if (stands && now - stands >= 5000 * ms) {
				stands = at < 60000 ? 0 : now;
			}
			if (at > 20000 && at < 60000)
				deaf += !!mt7932_sta_listen_left(active, &r, back, 1, 0, true, now,
								 &again);
			if (at >= 60000 && !stands)
				took++;
		}
		kunit_info(test, "a frame every %u ms: deaf for %u of 40000 ms, agreement %u ms after the load began\n",
			   gaps[i], deaf, took);
		KUNIT_EXPECT_LE(test, took, 5300);
		KUNIT_EXPECT_LE(test, deaf, 2700);
	}
}

/* Only the numbers move, and the first ones are those of before. */
static void other_slot(struct kunit *test)
{
	static const u8 key[16] = { 1, 2, 3 };
	struct mt7932_sta_slot slot = mt7932_sta_slot(false);
	struct mt7932_sta_chan c;
	u8 a[200], b[200];
	unsigned int i, moved;

	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(157, &c));
	KUNIT_EXPECT_EQ(test, slot.station, MT7932_STA_IDX);
	KUNIT_EXPECT_EQ(test, slot.wtbl, MT7932_STA_WTBL_AP);
	mt7932_sta_build_peer(a, &c, ap, 1, 0x540, true, MT7932_STA_PEER_AP);
	memcpy(b, a, sizeof(b));
	mt7932_sta_slot_peer(b, &slot);
	KUNIT_EXPECT_MEMEQ(test, a, b, sizeof(b));

	slot = mt7932_sta_slot(true);
	mt7932_sta_slot_peer(b, &slot);
	for (i = 0, moved = 0; i < sizeof(b); i++)
		moved += a[i] != b[i];
	KUNIT_EXPECT_EQ(test, moved, 2);
	KUNIT_EXPECT_EQ(test, b[0], 2);
	KUNIT_EXPECT_EQ(test, b[54], 5);

	/* A BSS without an AP keeps none. */
	mt7932_sta_build_bss(b, &c, ap, "lab", 3, 0x540, false, false);
	mt7932_sta_slot_bss(b, &slot);
	KUNIT_EXPECT_EQ(test, b[48], 0xfe);
	mt7932_sta_build_bss(b, &c, ap, "lab", 3, 0x540, true, true);
	mt7932_sta_slot_bss(b, &slot);
	KUNIT_EXPECT_EQ(test, b[48], 2);
	mt7932_sta_build_remove(b);
	mt7932_sta_slot_remove(b, &slot);
	KUNIT_EXPECT_EQ(test, b[1], 2);
	KUNIT_EXPECT_EQ(test, b[0] | b[2] | b[3] | b[4], 0);
	KUNIT_EXPECT_EQ(test, MT7932_STA_REMOVE, 5);
	/* The entry for broadcasts stays. */
	mt7932_sta_build_key(b, 0, ap, true, false, 1, 4, key, 16);
	mt7932_sta_slot_key(b, &slot);
	KUNIT_EXPECT_EQ(test, b[14], MT7932_STA_WTBL_BMC);
	mt7932_sta_build_key(b, 0, ap, true, true, 0, 4, key, 16);
	mt7932_sta_slot_key(b, &slot);
	KUNIT_EXPECT_EQ(test, b[14], 5);
}

static void peer_caps(struct kunit *test)
{
	struct ieee80211_link_sta *link = kunit_kzalloc(test, sizeof(*link), GFP_KERNEL);
	struct mt7932_sta_chan c;
	u8 legacy[200], body[200];
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, link);
	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(157, &c));
	mt7932_sta_build_peer(legacy, &c, ap, 1, 0x540, true, MT7932_STA_PEER_AP);
	memcpy(body, legacy, sizeof(body));
	/* An AP without anything new changes nothing. */
	mt7932_sta_peer_caps(body, link, 2);
	KUNIT_EXPECT_MEMEQ(test, body, legacy, sizeof(body));

	link->ht_cap.ht_supported = true;
	link->ht_cap.cap = 0x0963;
	link->ht_cap.ampdu_factor = 3;
	link->ht_cap.ampdu_density = 5;
	link->ht_cap.mcs.rx_mask[0] = 0xff;
	link->ht_cap.mcs.rx_mask[1] = 0xff;
	mt7932_sta_peer_caps(body, link, 2);
	KUNIT_EXPECT_EQ(test, body[13], 0x18);
	KUNIT_EXPECT_EQ(test, body[21], 0xff);
	KUNIT_EXPECT_EQ(test, body[25], 0xff);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 40), 0x0963);
	KUNIT_EXPECT_EQ(test, body[48], 0x17);

	link->vht_cap.vht_supported = true;
	link->vht_cap.cap = 0x12345678;
	link->vht_cap.vht_mcs.rx_mcs_map = cpu_to_le16(0xaaaa);
	link->vht_cap.vht_mcs.tx_mcs_map = cpu_to_le16(0xfffa);
	link->rx_nss = 2;
	link->bandwidth = IEEE80211_STA_RX_BW_80;
	mt7932_sta_peer_caps(body, link, 2);
	KUNIT_EXPECT_EQ(test, body[13], 0x38);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 56), 0x12345678);
	/* Four streams of the AP become our two. */
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 60), 0xfffa);
	KUNIT_EXPECT_EQ(test, body[69], 0x12);

	link->he_cap.has_he = true;
	link->he_cap.he_cap_elem.mac_cap_info[0] = 0x0d;
	link->he_cap.he_cap_elem.phy_cap_info[10] = 0x77;
	link->he_cap.he_mcs_nss_supp.rx_mcs_80 = cpu_to_le16(0xffaa);
	mt7932_sta_peer_caps(body, link, 2);
	KUNIT_EXPECT_EQ(test, body[13], 0x78);
	KUNIT_EXPECT_EQ(test, body[136], 0x0d);
	KUNIT_EXPECT_EQ(test, body[152], 0x77);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 156), 0xfffa);
	/* Identity, association and table entries stay. */
	for (i = 0; i < 13; i++)
		KUNIT_EXPECT_EQ(test, body[i], legacy[i]);
	KUNIT_EXPECT_MEMEQ(test, body + 51, legacy + 51, 5);
	KUNIT_EXPECT_MEMEQ(test, body + 70, legacy + 70, 66);
}

/* ieee80211_ba_session_work() looks at the beginnings, then at the ends. Anything
 * can happen between the two, and a beginning fails without a word when there is
 * no memory. An end of nothing isn't confirmed either.
 */
struct ba_model {
	struct mt7932_sta_ba ba;
	bool begin, end, valid, second, plain, alone;
	unsigned int token, last;
};

static void ba_do(struct ba_model *m, enum mt7932_sta_ba_do what)
{
	m->begin |= what == MT7932_BA_BEGIN;
	m->end |= what == MT7932_BA_END;
}

static void ba_event(struct ba_model *m, bool on)
{
	if (m->plain)
		ba_do(m, on ? MT7932_BA_BEGIN : MT7932_BA_END);
	else
		ba_do(m, mt7932_sta_ba_event(&m->ba, 3, on));
}

static void ba_stop(struct ba_model *m)
{
	if (!m->valid)
		return;
	m->valid = false;
	if (!m->plain)
		ba_do(m, mt7932_sta_ba_stop(&m->ba, 3));
}

/* __ieee80211_start_rx_ba_session(): one with another token replaces the old one. */
static void ba_start(struct ba_model *m, unsigned int token, bool fail)
{
	if (m->valid && m->token == token)
		return;
	ba_stop(m);
	if (fail)
		return;
	m->valid = m->plain || mt7932_sta_ba_start(&m->ba, 3);
	m->token = token;
}

/* A request of the AP that mac80211 reads by itself, each with a token of its own.
 * The firmware's agreements have token 0.
 */
static void ba_request(struct ba_model *m, bool device)
{
	ba_start(m, ++m->last, false);
	m->alone |= m->valid && !device;
}

static void ba_half(struct ba_model *m, bool fail)
{
	if (!m->second && m->begin) {
		m->begin = false;
		ba_start(m, 0, fail);
	} else if (m->second && m->end) {
		m->end = false;
		ba_stop(m);
	}
	m->second = !m->second;
}

static void ba_settle(struct ba_model *m)
{
	unsigned int i;

	for (i = 0; i < 8; i++)
		ba_half(m, false);
}

/* All orders of nine steps: an event, half of the work, a request that only
 * mac80211 can read, half of the work without memory. Returns how often the two
 * sides disagree once everything has settled, or an agreement was made alone.
 */
static unsigned int ba_disagree(bool plain, unsigned int kinds)
{
	unsigned int order, left, i, all = 1, wrong = 0;

	for (i = 0; i < 9; i++)
		all *= kinds;
	for (order = 0; order < all; order++) {
		struct ba_model m = { .plain = plain };
		bool device = false, failed = false;

		for (i = 0, left = order; i < 9; i++, left /= kinds) {
			if (left % kinds == 2) {
				ba_request(&m, device);
				continue;
			}
			if (left % kinds) {
				failed |= left % kinds == 3;
				ba_half(&m, left % kinds == 3);
				continue;
			}
			device = !device;
			ba_event(&m, device);
		}
		ba_settle(&m);
		if (failed && device && !m.valid) {
			/* Lost for this agreement, but not for the next one. */
			ba_event(&m, false);
			ba_event(&m, true);
			ba_settle(&m);
		}
		wrong += m.valid != device || (!plain && m.alone);
	}
	return wrong;
}

static void ba_order(struct kunit *test)
{
	struct mt7932_sta_ba b = {};

	KUNIT_EXPECT_GT(test, ba_disagree(true, 2), 0);
	KUNIT_EXPECT_EQ(test, ba_disagree(false, 2), 0);
	KUNIT_EXPECT_EQ(test, ba_disagree(false, 3), 0);
	KUNIT_EXPECT_EQ(test, ba_disagree(false, 4), 0);
	/* TIDs don't mix. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_ba_event(&b, 0, true), MT7932_BA_BEGIN);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_ba_start(&b, 1));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_ba_start(&b, 0));
	KUNIT_EXPECT_EQ(test, mt7932_sta_ba_event(&b, 7, false), MT7932_BA_NOTHING);
	KUNIT_EXPECT_EQ(test, mt7932_sta_ba_event(&b, 7, true), MT7932_BA_BEGIN);
	KUNIT_EXPECT_EQ(test, mt7932_sta_ba_event(&b, 0, false), MT7932_BA_END);
	KUNIT_EXPECT_EQ(test, b.host, BIT(0));
	KUNIT_EXPECT_EQ(test, b.device, BIT(7));
}

static void block_ack(struct kunit *test)
{
	/* TID 1, window 64, first number 0x123: event 0a of the firmware. */
	u8 add[8] = { MT7932_STA_IDX, 0, 0x06, 0x10, 0, 0, 0x30, 0x12 };
	u8 del[4] = { MT7932_STA_IDX, 5 };
	u8 body[200] = {}, p[64];
	unsigned int i;

	KUNIT_EXPECT_EQ(test, mt7932_sta_rx_ba_tid(0x0a, add, 8, MT7932_STA_IDX), 1);
	KUNIT_EXPECT_EQ(test, mt7932_sta_rx_ba_tid(0x0a, add, 7, MT7932_STA_IDX), -1);
	KUNIT_EXPECT_EQ(test, mt7932_sta_rx_ba_tid(0x0a, add, 8, 2), -1);
	add[2] = 0x3e;		/* TID 15 */
	KUNIT_EXPECT_EQ(test, mt7932_sta_rx_ba_tid(0x0a, add, 8, MT7932_STA_IDX), -1);
	KUNIT_EXPECT_EQ(test, mt7932_sta_rx_ba_tid(0x0b, del, 4, MT7932_STA_IDX), 5);
	del[1] = 200;
	KUNIT_EXPECT_EQ(test, mt7932_sta_rx_ba_tid(0x0b, del, 4, MT7932_STA_IDX), -1);

	body[13] = PHY_TYPE_BIT_OFDM;
	mt7932_sta_peer_ampdu(body, 256);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 76), 0);
	body[13] |= PHY_TYPE_BIT_HT | PHY_TYPE_BIT_VHT;
	mt7932_sta_peer_ampdu(body, 256);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 76), 0x0101);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 92), 0x4040);
	body[13] |= PHY_TYPE_BIT_HE;
	mt7932_sta_peer_ampdu(body, 256);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 92), 0x00400100);	/* RX 64, TX 256 */
	mt7932_sta_peer_ampdu(body, 64);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 92), 0x00400040);
	mt7932_sta_peer_ampdu(body, 0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 92), 0x00400001);
	mt7932_sta_peer_ampdu(body, 4096);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 92), 0x00400100);

	sta_frame(p, 0x00d0, 0);
	p[24] = WLAN_CATEGORY_BACK;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_back(p, 24, false));
	/* Whatever the action, the firmware speaks for itself. */
	for (i = 0; i < 256; i++) {
		p[25] = i;
		KUNIT_EXPECT_TRUE(test, mt7932_sta_is_back(p, sizeof(p), false));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_may_send(p, sizeof(p), own, ap, false));
	}
	p[1] |= 0x40;	/* encrypted: only what the chip could read as well */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_back(p, sizeof(p), false));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_is_back(p, sizeof(p), true));
	p[24] = WLAN_CATEGORY_SA_QUERY;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_back(p, sizeof(p), true));
	p[1] |= 0x80;	/* four more bytes of header */
	p[28] = WLAN_CATEGORY_BACK;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_is_back(p, sizeof(p), true));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_is_back(p, 28, true));
}

static void bss_caps(struct kunit *test)
{
	struct ieee80211_bss_conf *conf = kunit_kzalloc(test, sizeof(*conf), GFP_KERNEL);
	struct mt7932_sta_chan c;
	u8 legacy[116], body[116];

	KUNIT_ASSERT_NOT_NULL(test, conf);
	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(157, &c));
	mt7932_sta_build_bss(legacy, &c, ap, "lab", 3, 0x540, true, true);
	memcpy(body, legacy, sizeof(body));
	mt7932_sta_bss_caps(body, conf, PHY_TYPE_BIT_OFDM, 2);
	KUNIT_EXPECT_MEMEQ(test, body, legacy, sizeof(body));
	conf->qos = true;
	conf->ht_operation_mode = 0x0013;
	conf->he_oper.params = 0x123456;
	conf->he_oper.nss_set = 0xfffc;
	conf->he_bss_color.color = 9;
	mt7932_sta_bss_caps(body, conf, 0x78, 2);
	KUNIT_EXPECT_EQ(test, body[42], 1);
	KUNIT_EXPECT_EQ(test, body[55], 0x78);
	KUNIT_EXPECT_EQ(test, body[73], 3);
	KUNIT_EXPECT_EQ(test, body[88], 2);
	KUNIT_EXPECT_EQ(test, body[89], 2);
	KUNIT_EXPECT_EQ(test, body[93], 2);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 96), 0x09123456);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(body + 100), 0xfffc);
	/* Channel 157, 20 MHz */
	KUNIT_EXPECT_MEMEQ(test, body + 69, legacy + 69, 3);
	KUNIT_EXPECT_MEMEQ(test, body + 83, legacy + 83, 3);
}

static void offered_caps(struct kunit *test)
{
	struct ieee80211_supported_band band = { .band = NL80211_BAND_5GHZ };
	struct ieee80211_sband_iftype_data data = {};

	mt7932_sta_band_caps(&band, &data, MT7932_STA_WMM);
	KUNIT_EXPECT_FALSE(test, band.ht_cap.ht_supported);
	KUNIT_EXPECT_FALSE(test, band.vht_cap.vht_supported);
	KUNIT_EXPECT_EQ(test, (int)band.n_iftype_data, 0);
	mt7932_sta_band_caps(&band, &data, MT7932_STA_HE);
	KUNIT_EXPECT_TRUE(test, band.ht_cap.ht_supported);
	KUNIT_EXPECT_FALSE(test, band.ht_cap.cap & IEEE80211_HT_CAP_MAX_AMSDU);
	KUNIT_EXPECT_EQ(test, band.vht_cap.cap & IEEE80211_VHT_CAP_MAX_MPDU_MASK, 0);
	KUNIT_EXPECT_FALSE(test, band.vht_cap.cap & IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE);
	KUNIT_EXPECT_EQ(test, (int)band.n_iftype_data, 1);
	KUNIT_EXPECT_TRUE(test, data.he_cap.has_he);
	/* 2.4 GHz: no VHT, no wide channel. */
	band.band = NL80211_BAND_2GHZ;
	mt7932_sta_band_caps(&band, &data, MT7932_STA_HE);
	KUNIT_EXPECT_TRUE(test, band.ht_cap.ht_supported);
	KUNIT_EXPECT_FALSE(test, band.vht_cap.vht_supported);
	KUNIT_EXPECT_FALSE(test, band.ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40);
	KUNIT_EXPECT_EQ(test, data.he_cap.he_cap_elem.phy_cap_info[0], 0);
}

static void wide_channels(struct kunit *test)
{
	struct ieee80211_channel ch = { .band = NL80211_BAND_5GHZ, .hw_value = 157,
					.center_freq = 5785 };
	struct cfg80211_chan_def def = { .chan = &ch, .width = NL80211_CHAN_WIDTH_80,
					 .center_freq1 = 5775 };
	struct mt7932_sta_chan c;
	struct mt7932_sta_wide w;
	u8 bss[116], body[24];
	unsigned int i;

	/* 165 has no partner, 2.4 GHz stays narrow, 160 MHz isn't offered. */
	KUNIT_EXPECT_TRUE(test, mt7932_sta_width_ok(80, 2, 157));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_width_ok(20, 2, 165));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_width_ok(40, 2, 165));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_width_ok(40, 1, 6));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_width_ok(160, 2, 157));
	KUNIT_EXPECT_EQ(test, mt7932_sta_width(0, MT7932_STA_HE, 2, 157), 80);
	KUNIT_EXPECT_EQ(test, mt7932_sta_width(0, MT7932_STA_HT, 2, 157), 40);
	KUNIT_EXPECT_EQ(test, mt7932_sta_width(0, MT7932_STA_WMM, 2, 157), 20);
	KUNIT_EXPECT_EQ(test, mt7932_sta_width(0, MT7932_STA_HE, 2, 165), 20);
	KUNIT_EXPECT_EQ(test, mt7932_sta_width(0, MT7932_STA_HE, 1, 6), 20);
	KUNIT_EXPECT_EQ(test, mt7932_sta_width(0, MT7932_STA_HE, 3, 37), 20);
	KUNIT_EXPECT_EQ(test, mt7932_sta_width(20, MT7932_STA_HE, 2, 157), 20);
	for (i = 1; i < 178; i++) {
		KUNIT_EXPECT_FALSE(test, mt7932_sta_in_block(20, 2, 157, i));
		KUNIT_EXPECT_EQ(test, mt7932_sta_in_block(40, 2, 157, i), i == 157 || i == 161);
		KUNIT_EXPECT_EQ(test, mt7932_sta_in_block(80, 2, 157, i),
				i == 149 || i == 153 || i == 157 || i == 161);
	}
	KUNIT_ASSERT_TRUE(test, mt7932_sta_chan(157, &c));
	w = mt7932_sta_wide(&def, 80, 157);
	mt7932_sta_build_channel(body, &c, 1, false, 4000);
	mt7932_sta_channel_wide(body, &w);
	KUNIT_EXPECT_EQ(test, body[3], 157);
	KUNIT_EXPECT_EQ(test, body[4], 1);
	KUNIT_EXPECT_EQ(test, body[6], 1);
	KUNIT_EXPECT_EQ(test, body[7], 155);
	mt7932_sta_build_bss(bss, &c, ap, "lab", 3, 0x540, true, true);
	mt7932_sta_bss_wide(bss, &w);
	KUNIT_EXPECT_EQ(test, bss[70], 157);
	KUNIT_EXPECT_EQ(test, bss[71], 1);
	KUNIT_EXPECT_EQ(test, bss[80], 5);
	KUNIT_EXPECT_EQ(test, bss[83], 1);
	KUNIT_EXPECT_EQ(test, bss[84], 155);
	mt7932_sta_build_listen(body, &c, true);
	mt7932_sta_listen_wide(body, &w);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body), 0x009d0201);	/* 157, no side */
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 4), 0x00009b01);	/* 80 MHz, 155 */
	mt7932_sta_build_listen(body, &c, false);
	mt7932_sta_listen_wide(body, &w);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body) | get_unaligned_le32(body + 4), 0);
	/* An 80 MHz AP while only 20 are allowed: nothing wide. */
	w = mt7932_sta_wide(&def, 20, 157);
	KUNIT_EXPECT_EQ(test, w.extension | w.vht | w.centre, 0);
	mt7932_sta_build_listen(body, &c, true);
	mt7932_sta_listen_wide(body, &w);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 4), 0x00009d00);	/* as today */
	def.width = NL80211_CHAN_WIDTH_40;
	def.center_freq1 = 5795;
	w = mt7932_sta_wide(&def, 80, 157);
	mt7932_sta_build_channel(body, &c, 1, false, 4000);
	mt7932_sta_channel_wide(body, &w);
	KUNIT_EXPECT_EQ(test, body[4], 1);
	KUNIT_EXPECT_EQ(test, body[6], 0);
	KUNIT_EXPECT_EQ(test, body[7], 157);
	mt7932_sta_build_listen(body, &c, true);
	mt7932_sta_listen_wide(body, &w);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body), 0x019d0201);	/* second above */
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(body + 4), 0x00009f00);	/* 159 */
	/* 161 is the upper one of its pair. */
	ch.hw_value = 161;
	w = mt7932_sta_wide(&def, 80, 161);
	KUNIT_EXPECT_EQ(test, w.extension, 3);
	/* 6 GHz counts from 1 in steps of 4. Channel 5 is the upper one of its pair. */
	KUNIT_EXPECT_TRUE(test, mt7932_sta_width_ok(80, 3, 5));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_width_ok(40, 3, 5));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_width_ok(40, 3, 6));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_width_ok(160, 3, 5));
	for (i = 1; i < 234; i++) {
		KUNIT_EXPECT_EQ(test, mt7932_sta_in_block(40, 3, 5, i), i == 1 || i == 5);
		KUNIT_EXPECT_EQ(test, mt7932_sta_in_block(80, 3, 5, i),
				i == 1 || i == 5 || i == 9 || i == 13);
		/* The same numbers mean something else on 5 GHz. */
		KUNIT_EXPECT_FALSE(test, mt7932_sta_in_block(80, 2, 5, i));
	}
	ch.hw_value = 5;
	ch.band = NL80211_BAND_6GHZ;
	ch.center_freq = 5975;
	def.width = NL80211_CHAN_WIDTH_80;
	def.center_freq1 = 5985;
	w = mt7932_sta_wide(&def, 80, 5);
	KUNIT_EXPECT_EQ(test, w.extension, 3);
	KUNIT_EXPECT_EQ(test, w.vht, 1);
	KUNIT_EXPECT_EQ(test, w.centre, 7);
	KUNIT_EXPECT_EQ(test, w.pair, 3);
	def.width = NL80211_CHAN_WIDTH_40;
	def.center_freq1 = 5965;
	w = mt7932_sta_wide(&def, 80, 5);
	KUNIT_EXPECT_EQ(test, w.vht, 0);
	memset(body, 0, sizeof(body));
	body[0] = 1;
	body[2] = 5;
	mt7932_sta_listen_wide(body, &w);
	KUNIT_EXPECT_EQ(test, body[3], 3);	/* second below */
	KUNIT_EXPECT_EQ(test, body[5], 3);	/* centre of 1 and 5 */
	w = mt7932_sta_wide(&def, 20, 5);
	KUNIT_EXPECT_EQ(test, w.extension | w.vht | w.centre | w.pair, 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_domain_bw(20), 1);
	KUNIT_EXPECT_EQ(test, mt7932_sta_domain_bw(40), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_domain_bw(80), 2);
}

/* Every mark of cfg80211 that takes a channel away does so here, alone and together with
 * the harmless ones. Where an AP has to be heard first the station listens only.
 */
static void channel_marks(struct kunit *test)
{
	static const u32 harmless = IEEE80211_CHAN_NO_HT40 | IEEE80211_CHAN_NO_80MHZ |
				    IEEE80211_CHAN_NO_160MHZ | IEEE80211_CHAN_INDOOR_ONLY;
	static const u32 closed[] = {
		IEEE80211_CHAN_DISABLED, IEEE80211_CHAN_RADAR, IEEE80211_CHAN_PSD,
		IEEE80211_CHAN_NO_OFDM, IEEE80211_CHAN_NO_20MHZ, IEEE80211_CHAN_IR_CONCURRENT,
	};
	unsigned int i;

	KUNIT_EXPECT_TRUE(test, mt7932_sta_may_start(0));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_may_start(harmless));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_may_listen(harmless | IEEE80211_CHAN_NO_IR));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_start(IEEE80211_CHAN_NO_IR));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_may_start(harmless | IEEE80211_CHAN_NO_IR));
	for (i = 0; i < ARRAY_SIZE(closed); i++) {
		KUNIT_EXPECT_FALSE(test, mt7932_sta_may_listen(closed[i]));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_may_start(closed[i]));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_may_listen(closed[i] | harmless));
		KUNIT_EXPECT_FALSE(test, mt7932_sta_may_start(closed[i] | harmless));
	}
}

/* The driver's own marks: radar channels off, and no width that a channel has no partner for. */
static void channel_own_marks(struct kunit *test)
{
	static const u8 open[] = { 36, 40, 44, 48, 149, 153, 157, 161, 165 };
	unsigned int i, j, primary;
	u32 flags;

	for (i = 0; i < MT7932_CHANNELS_5G; i++) {
		bool want = false;

		primary = mt7932_channel_5g(i);
		for (j = 0; j < ARRAY_SIZE(open); j++)
			want |= open[j] == primary;
		flags = mt7932_sta_own_flags(primary, 80);
		KUNIT_EXPECT_EQ_MSG(test, mt7932_sta_may_start(flags), want, "channel %u", primary);
		KUNIT_EXPECT_TRUE(test, flags & IEEE80211_CHAN_NO_160MHZ);
		flags = mt7932_sta_own_flags(primary, 20);
		KUNIT_EXPECT_EQ(test, flags & IEEE80211_CHAN_NO_HT40, IEEE80211_CHAN_NO_HT40);
		KUNIT_EXPECT_TRUE(test, flags & IEEE80211_CHAN_NO_80MHZ);
	}
	flags = mt7932_sta_own_flags(157, 80);
	KUNIT_EXPECT_EQ(test, flags & IEEE80211_CHAN_NO_HT40, IEEE80211_CHAN_NO_HT40MINUS);
	KUNIT_EXPECT_FALSE(test, flags & IEEE80211_CHAN_NO_80MHZ);
	flags = mt7932_sta_own_flags(161, 40);
	KUNIT_EXPECT_EQ(test, flags & IEEE80211_CHAN_NO_HT40, IEEE80211_CHAN_NO_HT40PLUS);
	KUNIT_EXPECT_TRUE(test, flags & IEEE80211_CHAN_NO_80MHZ);
	flags = mt7932_sta_own_flags(165, 80);
	KUNIT_EXPECT_EQ(test, flags & IEEE80211_CHAN_NO_HT40, IEEE80211_CHAN_NO_HT40);
	KUNIT_EXPECT_TRUE(test, flags & IEEE80211_CHAN_NO_80MHZ);
}

/* A channel by its number alone could be one of another band. */
static void channel_of(struct kunit *test)
{
	struct ieee80211_channel ch = {};
	struct mt7932_sta_chan c;
	unsigned int band, mhz, n = 0;

	for (band = 0; band < NUM_NL80211_BANDS; band++) {
		for (mhz = 2300; mhz < 7200; mhz++) {
			ch.band = band;
			ch.center_freq = mhz;
			ch.hw_value = ieee80211_freq_khz_to_channel(MHZ_TO_KHZ(mhz));
			if (!mt7932_sta_chan_of(&ch, &c))
				continue;
			n++;
			KUNIT_EXPECT_EQ(test, c.freq, mhz);
			KUNIT_EXPECT_EQ(test, c.band, band == NL80211_BAND_2GHZ ? 1 : 2);
		}
	}
	KUNIT_EXPECT_EQ(test, n, 11 + 9);
	ch.band = NL80211_BAND_5GHZ;
	ch.center_freq = 5785;
	ch.hw_value = 157;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_chan_of(&ch, &c));
	ch.freq_offset = 500;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_chan_of(&ch, &c));
}

/* Body of an event 0f as the Neo sent it for a data frame on 28 December 2026. */
static const u8 event_0f[92] = {
	0x60, 0x00, 0x00, 0x00, 0x04, 0x01, 0x4b, 0x00, 0x03, 0x07, 0x0b, 0x00,
	0x00, 0x0a, 0x00, 0x00, 0x40, 0x01, 0x00, 0x00, 0xcd, 0x61, 0xd4, 0x07,
	0x10, 0x00, 0x00, 0x00, 0x4b, 0x80, 0x40, 0x9c, 0x0a, 0x36, 0x0b, 0x00,
	0x0a, 0x00, 0x04, 0x04, 0x9d, 0x00, 0x00, 0x60,
};

static void status_event(struct kunit *test)
{
	struct mt7932_sta_tx_seen t = {};
	const u8 *txs = mt7932_sta_event_txs(event_0f, sizeof(event_0f));
	u8 other[92];

	KUNIT_ASSERT_PTR_EQ(test, txs, event_0f + 28);
	KUNIT_EXPECT_NULL(test, mt7932_sta_event_txs(event_0f, 59));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_count(&t, txs, 2, false));
	KUNIT_EXPECT_EQ(test, t.rates, 1);
	KUNIT_EXPECT_EQ(test, t.other_rates, 0);
	KUNIT_EXPECT_EQ(test, t.power[0], 10);
	KUNIT_EXPECT_EQ(test, cfg80211_calculate_bitrate(&t.rate), 60);

	/* The same frame at HE-MCS 11 with two streams, in an A-MPDU */
	memcpy(other, event_0f, sizeof(other));
	put_unaligned_le32(txs_word(MT_PHY_TYPE_HE_SU, 2, 11, 0, MT_TXS0_AMPDU), other + 28);
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_count(&t, other + 28, 2, false));
	KUNIT_EXPECT_EQ(test, t.other_rates, 1);
	KUNIT_EXPECT_EQ(test, t.ampdu, 1);
	KUNIT_EXPECT_EQ(test, t.power[1], 10);
	/* and one step louder: this has to close sending. */
	other[32] = 11;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_tx_count(&t, other + 28, 2, false));

	other[8] &= ~BIT(1);
	KUNIT_EXPECT_NULL(test, mt7932_sta_event_txs(other, sizeof(other)));
	other[8] |= BIT(1);
	other[43]++;	/* another frame's status */
	KUNIT_EXPECT_NULL(test, mt7932_sta_event_txs(other, sizeof(other)));
}

static void power_stop(struct kunit *test)
{
	struct mt7932_sta_tx_seen t = {};
	u8 loud[32] = { 0x4b, 0x80, 0, 0, 10 };

	KUNIT_EXPECT_FALSE(test, mt7932_sta_too_loud(10));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_too_loud(11));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_too_loud(-20));
	/* On 6 GHz the Neo reported -4 half dBm on 28 December 2026, no 0. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_tx_power(&t, 0), S8_MIN);
	loud[4] = (u8)-9;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_count(&t, loud, 2, false));
	KUNIT_EXPECT_EQ(test, mt7932_sta_tx_power(&t, 0), -9);
	loud[4] = (u8)-4;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_count(&t, loud, 2, false));
	loud[4] = (u8)-7;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_count(&t, loud, 2, false));
	KUNIT_EXPECT_EQ(test, mt7932_sta_tx_power(&t, 0), -4);
	KUNIT_EXPECT_EQ(test, mt7932_sta_tx_power(&t, 1), S8_MIN);
	/* A legacy rate stops it as well. */
	loud[4] = 10;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_count(&t, loud, 2, false));
	loud[4] = 11;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_tx_count(&t, loud, 2, false));
	/* One that was never sent has no power, whatever stands there. */
	memset(&t, 0, sizeof(t));
	put_unaligned_le32(MT_TXS0_QUEUE_TIMEOUT, loud);
	loud[4] = 31;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_count(&t, loud, 2, false));
	KUNIT_EXPECT_EQ(test, t.expired, 1);
	KUNIT_EXPECT_EQ(test, t.rates, 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_tx_power(&t, 0), S8_MIN);
	KUNIT_EXPECT_MEMEQ(test, t.last_expired, loud, sizeof(loud));
	/* On 2.4 GHz that rate exists. */
	KUNIT_EXPECT_TRUE(test, mt7932_sta_tx_count(&t, loud, 2, true));
	/* As the Neo reported it: tried, and then its time was over. */
	memset(&t, 0, sizeof(t));
	put_unaligned_le32(MT_TXS0_QUEUE_TIMEOUT | 0x4b, loud);
	loud[4] = 10;
	KUNIT_EXPECT_FALSE(test, mt7932_sta_tx_count(&t, loud, 2, false));
	KUNIT_EXPECT_EQ(test, t.expired, 1);
	KUNIT_EXPECT_EQ(test, t.unsent, 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_tx_power(&t, 0), 10);
	loud[4] = 11;
	KUNIT_EXPECT_TRUE(test, mt7932_sta_tx_count(&t, loud, 2, false));
	memset(&t, 0, sizeof(t));
	/* Tried and not acknowledged is something else, that one was sent. */
	put_unaligned_le32(MT_TXS0_ACK_TIMEOUT | 0x4b, loud);
	KUNIT_EXPECT_TRUE(test, mt7932_sta_tx_count(&t, loud, 2, false));
}

static void tally(struct kunit *test)
{
	struct mt7932_sta_tally *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, t);
	for (i = 0; i < 100000; i++)
		mt7932_sta_count(t, 'E', i % 3, 100 + i);
	mt7932_sta_count(t, 'C', 0, 7);
	KUNIT_EXPECT_EQ(test, t->row[1].count, 33333);
	KUNIT_EXPECT_EQ(test, t->row[1].first, 101);
	KUNIT_EXPECT_EQ(test, t->row[1].last, 100 + 99997);
	KUNIT_EXPECT_EQ(test, t->row[3].kind, 'C');
	/* More kinds than rows: the known ones go on, the rest is one number. */
	for (i = 0; i < 70; i++)
		mt7932_sta_count(t, 'T', i, 0);
	KUNIT_EXPECT_EQ(test, t->other, 10);
	mt7932_sta_count(t, 'C', 0, 9);
	KUNIT_EXPECT_EQ(test, t->row[3].count, 2);
	KUNIT_EXPECT_EQ(test, t->row[3].last, 9);
}

/* Frames that leave at a steady speed, a few at a time, while more always wait. */
static u32 pace_run(struct mt7932_sta_pace *p, u32 burst, u32 every_us, u32 times)
{
	u64 now = NSEC_PER_SEC;
	u32 out = 0, i, back;

	for (i = 0; i < times; i++) {
		while (mt7932_sta_pace_room(p, out, 511)) {
			mt7932_sta_pace_sent(p, now);
			out++;
		}
		now += (u64)every_us * NSEC_PER_USEC;
		back = min(burst, out);
		out -= back;
		mt7932_sta_pace_back(p, back, out, 10, 511, now);
	}
	return p->limit;
}

static void pace(struct kunit *test)
{
	struct mt7932_sta_pace p = {};
	u32 got;

	/* 14000 a second: 10 ms are 140. */
	got = pace_run(&p, 14, 1000, 300);
	KUNIT_EXPECT_GE(test, got, 125U);
	KUNIT_EXPECT_LE(test, got, 155U);
	/* 2000 a second: the least. And back up again, at once. */
	KUNIT_EXPECT_EQ(test, pace_run(&p, 2, 1000, 600), MT7932_STA_PACE_LEAST);
	got = pace_run(&p, 23, 1000, 40);
	KUNIT_EXPECT_GE(test, got, 205U);
	KUNIT_EXPECT_LE(test, got, 255U);
	/* Aggregates that are larger than the first limit don't leave the chip dry. */
	memset(&p, 0, sizeof(p));
	KUNIT_EXPECT_GE(test, pace_run(&p, 256, 5000, 50), 257U);
	/* An idle connection keeps its limit. */
	memset(&p, 0, sizeof(p));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_pace_room(&p, 0, 511));
	mt7932_sta_pace_sent(&p, 1);
	mt7932_sta_pace_back(&p, 1, 0, 10, 511, NSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, p.limit, MT7932_STA_PACE_FIRST);
	KUNIT_EXPECT_EQ(test, p.since, 0ULL);
	/* The depth set by hand comes first. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_pace_room(&p, 20, 20));
}

static void late_buffers(struct kunit *test)
{
	struct mt7932_sta_out *o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	bool *taken = kunit_kzalloc(test, MT7932_STA_OUT_MAX, GFP_KERNEL);
	unsigned long now = (unsigned long)-HZ;	/* jiffies wrap on the way */
	u32 i;

	KUNIT_ASSERT_NOT_NULL(test, o);
	KUNIT_ASSERT_NOT_NULL(test, taken);
	o->looked = now - HZ;
	for (i = 0; i < 100; i++) {
		taken[i] = true;
		mt7932_sta_out_sent(o, i, now);
	}
	KUNIT_EXPECT_EQ(test, mt7932_sta_out_look(o, taken, now + 3 * HZ), 0U);
	/* Too soon after the last look, then all of them, and each only once. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_out_look(o, taken, now + 3 * HZ + 1), 0U);
	KUNIT_EXPECT_EQ(test, mt7932_sta_out_look(o, taken, now + 4 * HZ), 100U);
	KUNIT_EXPECT_EQ(test, mt7932_sta_out_look(o, taken, now + 5 * HZ), 0U);
	KUNIT_EXPECT_EQ(test, o->lost, 100U);
	/* One comes back after all, and is used again. */
	taken[7] = false;
	mt7932_sta_out_back(o, 7);
	mt7932_sta_out_back(o, 7);
	KUNIT_EXPECT_EQ(test, o->lost, 99U);
	taken[7] = true;
	mt7932_sta_out_sent(o, 7, now + 5 * HZ);
	KUNIT_EXPECT_EQ(test, mt7932_sta_out_look(o, taken, now + 6 * HZ), 0U);
	KUNIT_EXPECT_EQ(test, mt7932_sta_out_look(o, taken, now + 9 * HZ), 1U);
	KUNIT_EXPECT_EQ(test, o->lost, 100U);
}

static void standstill(struct kunit *test)
{
	struct mt7932_sta_out *o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	unsigned long now = (unsigned long)-5 * HZ;	/* jiffies wrap on the way */

	KUNIT_ASSERT_NOT_NULL(test, o);
	/* Late ones of the same burst are found one look later. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 0, 70, false, now));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 1, 70, false, now));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 9, 70, false, now + HZ));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 9, 70, false, now + 3 * HZ));
	/* Quiet for long, then a frame that went out later is late too. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 0, 70, false, now + 60 * HZ));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_out_stands(o, 1, 70, false, now + 61 * HZ));
	/* Told once, then it takes both again. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 1, 70, false, now + 62 * HZ));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_out_stands(o, 1, 70, false, now + 66 * HZ));
	/* One came back in between: only some are lost. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 1, 70, false, now + 70 * HZ));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 1, 71, false, now + 80 * HZ));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 1, 72, false, now + 90 * HZ));
	/* The chip has them all, no later one can go out. */
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 0, 72, true, now + 93 * HZ));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_out_stands(o, 0, 72, true, now + 94 * HZ));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_out_stands(o, 0, 72, true, now + 99 * HZ));
}

/* Bytes of the chip on 28 December: one frame sent once, one given up after 15. */
static void tries(struct kunit *test)
{
	static const u32 seen[] = { 0x30020014, 0x02330001, 0x90010000, 0x00008001, 0x0001a00f };
	struct mt7932_sta_tried t = {};
	u16 token[4], n[4];
	u8 packet[20], d[64] = {};
	int i;

	for (i = 0; i < ARRAY_SIZE(seen); i++)
		put_unaligned_le32(seen[i], packet + 4 * i);
	KUNIT_ASSERT_EQ(test, mt7932_tx_free(packet, sizeof(packet), token, n, 4), 2);
	KUNIT_EXPECT_EQ(test, token[1], 1);
	KUNIT_EXPECT_EQ(test, n[0], 1);
	KUNIT_EXPECT_EQ(test, n[1], 15 | (u16)BIT(15));
	mt7932_sta_tried(&t, n[0], 1500);
	mt7932_sta_tried(&t, n[1], 1500);
	mt7932_sta_tried(&t, 0, 1500);
	KUNIT_EXPECT_EQ(test, t.once, 1);
	KUNIT_EXPECT_EQ(test, t.many, 1);
	KUNIT_EXPECT_EQ(test, t.lost_long, 1);
	KUNIT_EXPECT_EQ(test, t.lost_short, 0);
	put_unaligned_le32(0xffffffff, d + 12);
	mt7932_sta_set_tries(d, 30);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 12), 0xfffff7ff);
	mt7932_sta_set_tries(d, 0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 12), 0xffff0fff);
}

/* The chip gives frames back that it never tried to send. */
static void never_tried(struct kunit *test)
{
	unsigned long now = -HZ / 2;		/* jiffies wrap in between */
	struct mt7932_sta_tried t = {};
	int i;

	/* A firmware that doesn't say how often. */
	for (i = 0; i < 20; i++)
		KUNIT_EXPECT_FALSE(test, mt7932_sta_never_tried(&t, 0, now + i * HZ));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_never_tried(&t, 1, now));
	/* Many at once are one moment, a few over a long time are enough. */
	for (i = 0; i < 50; i++)
		KUNIT_EXPECT_FALSE(test, mt7932_sta_never_tried(&t, 0, now));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_never_tried(&t, 0, now + HZ - 1));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_never_tried(&t, 0, now + HZ));
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_FALSE(test, mt7932_sta_never_tried(&t, 0, now + (2 + i) * HZ));
	KUNIT_EXPECT_TRUE(test, mt7932_sta_never_tried(&t, 0, now + 5 * HZ));
	/* One that was sent, also one given up, begins anew. */
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_FALSE(test, mt7932_sta_never_tried(&t, 0, now + (6 + i) * HZ));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_never_tried(&t, 15 | (u16)BIT(15), now + 9 * HZ));
	KUNIT_EXPECT_FALSE(test, mt7932_sta_never_tried(&t, 0, now + 10 * HZ));
	KUNIT_EXPECT_EQ(test, t.never, 20 + 52 + 4 + 3 + 1);
}

static void holes(struct kunit *test)
{
	struct mt7932_sta_hole *h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	static const u8 own[6] = { 2, 1, 1, 1, 1, 1 }, ap[6] = { 2, 2, 2, 2, 2, 2 };
	/* A request as mac80211 builds it: TID 5, from number 0x123 on. */
	static const u8 want[20] = { 0x84, 0, 0, 0, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1,
				     0x04, 0x50, 0x30, 0x12 };
	u8 d[MT7932_STA_BAR_LEN];
	u16 start = 0;
	u32 i;

	KUNIT_ASSERT_NOT_NULL(test, h);
	/* The chip is 4090 ahead of us here, so the numbers also wrap. */
	for (i = 0; i < 8; i++)
		mt7932_sta_hole_sent(h, 100 + i, 0, i < 2 ? 96 + i : 0);
	mt7932_sta_hole_back(h, 103, true);
	KUNIT_EXPECT_EQ(test, mt7932_sta_hole_due(h, &start), -1);	/* not in an A-MPDU */
	KUNIT_EXPECT_EQ(test, h->open, 0);
	mt7932_sta_hole_seen(h, 96, 0, 4090, true);
	mt7932_sta_hole_back(h, 104, true);
	for (i = 100; i < 103; i++)
		mt7932_sta_hole_back(h, i, false);
	/* One report isn't enough to know the number. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_hole_due(h, &start), -1);
	mt7932_sta_hole_seen(h, 97, 0, 4091, true);
	/* 105 to 107 are still with the chip: the window goes to 105, not past it. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_hole_due(h, &start), 0);
	KUNIT_EXPECT_EQ(test, start, (4090 + 5) & 0xfff);
	KUNIT_EXPECT_EQ(test, mt7932_sta_hole_due(h, &start), -1);	/* once */
	/* An older frame that is still out holds it up, and it may arrive yet. */
	mt7932_sta_hole_back(h, 107, true);
	KUNIT_EXPECT_EQ(test, mt7932_sta_hole_due(h, &start), -1);
	mt7932_sta_hole_back(h, 106, false);
	mt7932_sta_hole_back(h, 105, false);
	KUNIT_EXPECT_EQ(test, mt7932_sta_hole_due(h, &start), 0);
	KUNIT_EXPECT_EQ(test, start, (4090 + 8) & 0xfff);
	/* Numbers that don't agree: wait again. Another TID isn't touched. */
	mt7932_sta_hole_sent(h, 7, 0, 98);
	mt7932_sta_hole_sent(h, 8, 5, 99);
	mt7932_sta_hole_seen(h, 98, 0, 77, true);
	mt7932_sta_hole_back(h, 7, true);
	KUNIT_EXPECT_EQ(test, mt7932_sta_hole_due(h, &start), -1);
	KUNIT_EXPECT_EQ(test, h->open, BIT(0));
	KUNIT_EXPECT_EQ(test, h->jumps, 1);
	/* Twice the same buffer, or one that was never out. */
	/* A null frame with the report number of an older frame is no jump. */
	mt7932_sta_hole_sent(h, 9, 7, 117);
	mt7932_sta_hole_seen(h, 117, 7, 3646, false);
	i = h->jumps;
	mt7932_sta_hole_skip(h, 117);
	mt7932_sta_hole_seen(h, 117, 7, 3650, false);
	KUNIT_EXPECT_EQ(test, h->jumps, i);
	/* A real one still is. */
	mt7932_sta_hole_sent(h, 10, 7, 117);
	mt7932_sta_hole_seen(h, 117, 7, 3700, false);
	KUNIT_EXPECT_EQ(test, h->jumps, i + 1);
	mt7932_sta_hole_back(h, 9, false);
	mt7932_sta_hole_back(h, 10, false);

	mt7932_sta_hole_back(h, 7, true);
	mt7932_sta_hole_back(h, 400, true);
	mt7932_sta_hole_back(h, 5000, true);
	KUNIT_EXPECT_EQ(test, h->open, BIT(0));

	/* Traffic class to queue: voice 3, video 2, best effort 1, background 0. */
	for (i = 0; i < 8; i++) {
		static const u8 queue[8] = { 1, 0, 0, 1, 2, 2, 3, 3 };
		u8 txd[4];

		put_unaligned_le32(16U << 25 | 0x1234, txd);
		mt7932_sta_set_queue(txd, i);
		KUNIT_EXPECT_EQ(test, get_unaligned_le32(txd), (u32)queue[i] << 25 | 0x1234);
	}

	mt7932_sta_build_bar(d, own, ap, 5, 0x123, 4);
	KUNIT_EXPECT_MEMEQ(test, d + 32, want, sizeof(want));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d) & 0xffff, sizeof(d));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 4), 0x80524004);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(d + 12), 0x91237800);
}

/* One piece as the chip gave it on 28 December: header, two bytes, one subframe. */
static u32 part(u8 *p, u16 number, u8 dest, u16 payload)
{
	static const u8 head[] = { 0x88, 0x42, 0, 0, 2, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 3 };
	u32 at = 26 + 2;

	memset(p, 0, at);
	memcpy(p, head, sizeof(head));
	put_unaligned_le16(number << 4, p + 22);
	memset(p + at, dest, 6);
	memset(p + at + 6, 0x44, 6);
	put_unaligned_be16(payload, p + at + 12);
	memset(p + at + 14, dest, payload);
	return at + 14 + payload;
}

static void unite(struct kunit *test)
{
	static const u8 pn[6] = { 9, 8, 7, 6, 5, 4 }, next[6] = { 10, 8, 7, 6, 5, 4 };
	struct mt7932_sta_unite *u = kunit_kzalloc(test, sizeof(*u), GFP_KERNEL);
	u8 *p = kunit_kzalloc(test, 4096, GFP_KERNEL);
	u32 n, i;

	KUNIT_ASSERT_NOT_NULL(test, u);
	KUNIT_ASSERT_NOT_NULL(test, p);
	/* Three packets of 1508, 61 and 100 bytes in one frame. */
	n = part(p, 7, 0x10, 1508);
	KUNIT_EXPECT_EQ(test, n, 1550);		/* as measured */
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), 0);
	n = part(p, 7, 0x20, 61);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n + 3, 2, 0x204, pn), 0);	/* its own padding */
	n = part(p, 7, 0x30, 100);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 1, 0x204, pn), 26 + 1522 + 2 + 75 + 1 + 114);
	KUNIT_EXPECT_EQ(test, u->data[24], 0x80);	/* mac80211 takes it apart by this bit */
	KUNIT_EXPECT_EQ(test, u->data[26], 0x10);
	KUNIT_EXPECT_EQ(test, get_unaligned_be16(u->data + 26 + 12), 1508);
	KUNIT_EXPECT_EQ(test, u->data[26 + 1524], 0x20);
	KUNIT_EXPECT_EQ(test, get_unaligned_be16(u->data + 26 + 1524 + 12), 61);
	KUNIT_EXPECT_EQ(test, u->data[26 + 1524 + 76], 0x30);
	KUNIT_EXPECT_FALSE(test, u->open);
	/* A last piece without a first one, or of another frame. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 1, 0x204, pn), -ESTALE);
	n = part(p, 8, 0x10, 200);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), 0);
	n = part(p, 9, 0x10, 200);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 1, 0x204, pn), -ESTALE);
	/* A new first piece ends the one before. */
	n = part(p, 10, 0x10, 200);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), 0);
	n = part(p, 11, 0x11, 200);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 1, 0x204, pn), 26 + 214 + 2 + 214);
	KUNIT_EXPECT_EQ(test, u->data[26], 0x11);
	/* Lengths that don't fit, in both directions, and no payload. */
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n - 1, 3, 0x204, pn), -EINVAL);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n + 4, 3, 0x204, pn), -EINVAL);
	n = part(p, 12, 0x10, 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), -EINVAL);
	for (i = 0; i < 44; i++)
		KUNIT_EXPECT_LT(test, mt7932_sta_unite(u, p, i, 3, 0x204, pn), 0);
	/* Not QoS data. */
	n = part(p, 12, 0x10, 200);
	p[0] = 0x08;
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), -EINVAL);
	/* More than an A-MSDU can hold never writes past the end. */
	n = part(p, 13, 0x10, 1508);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), 0);
	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 2, 0x204, pn), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 2, 0x204, pn), -EINVAL);
	KUNIT_EXPECT_FALSE(test, u->open);

	/* All pieces as the first: decrypted alike, with one key and one number. */
	n = part(p, 14, 0x10, 100);
	for (i = 0; i < 5; i++) {
		static const u32 state[] = { 0x204, 0x205, 0x104, 0x10204, 0x204 };

		KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), 0);
		KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 1, state[i], i == 4 ? next : pn),
				i ? -ESTALE : (int)(26 + 2 * 114 + 2));
	}
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0x204, pn), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 1, 0x204, NULL), -ESTALE);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0, NULL), 0);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 1, 0, pn), -ESTALE);
	KUNIT_EXPECT_EQ(test, mt7932_sta_unite(u, p, n, 3, 0, NULL), 0);
	KUNIT_EXPECT_GT(test, mt7932_sta_unite(u, p, n, 1, 0, NULL), 0);
}

static struct kunit_case sta_cases[] = {
	KUNIT_CASE(long_frames),
	KUNIT_CASE(number_gaps),
	KUNIT_CASE(numbers_told),
	KUNIT_CASE(lost_or_kept),
	KUNIT_CASE(no_answer),
	KUNIT_CASE(frame_order),
	KUNIT_CASE(frame_order_lost),
	KUNIT_CASE(tx_rate),
	KUNIT_CASE(power_stop),
	KUNIT_CASE(status_event),
	KUNIT_CASE(rx_rate),
	KUNIT_CASE(qos_descriptor),
	KUNIT_CASE(edca),
	KUNIT_CASE(listen_when),
	KUNIT_CASE(key_frames_heard),
	KUNIT_CASE(single_and_load),
	KUNIT_CASE(block_ack_retry),
	KUNIT_CASE(quiet_class),
	KUNIT_CASE(pings_then_load),
	KUNIT_CASE(other_slot),
	KUNIT_CASE(peer_caps),
	KUNIT_CASE(block_ack),
	KUNIT_CASE(ba_order),
	KUNIT_CASE(tally),
	KUNIT_CASE(bss_caps),
	KUNIT_CASE(tries),
	KUNIT_CASE(never_tried),
	KUNIT_CASE(holes),
	KUNIT_CASE(unite),
	KUNIT_CASE(offered_caps),
	KUNIT_CASE(wide_channels),
	KUNIT_CASE(channel_marks),
	KUNIT_CASE(channel_own_marks),
	KUNIT_CASE(channel_of),
	KUNIT_CASE(pace),
	KUNIT_CASE(late_buffers),
	KUNIT_CASE(standstill),
	{}
};

static struct kunit_suite sta_suite = {
	.name = "mt7932-sta-rate",
	.test_cases = sta_cases,
};
kunit_test_suite(sta_suite);

MODULE_DESCRIPTION("KUnit tests for the MT7932 host-managed station");
MODULE_LICENSE("GPL");
