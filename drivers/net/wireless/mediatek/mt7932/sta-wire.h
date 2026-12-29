/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT7932_STA_WIRE_H
#define MT7932_STA_WIRE_H

/* Byte layouts, power cap and address filter of the host-managed station.
 * No device access here, so that the host tests build the same text.
 */
#define MT7932_STA_IDX		1	/* station record of the AP */
#define MT7932_STA_REMOVE	5	/* bytes of CID 14 */
#define MT7932_STA_WTBL_BMC	3
#define MT7932_STA_WTBL_AP	4
#define MT7932_STA_OFDM_ALL	0x3fc0	/* rate set, OFDM starts at bit 6 */
#define MT7932_STA_RATE_6M	0x4b	/* mode 1, index 11 */
#define MT7932_STA_PHY_ERP	BIT(1)
#define MT7932_STA_PHY_OFDM	BIT(3)
#define MT7932_STA_PEER_AP	0x41	/* infrastructure AP */

/* The only channels the station can ever be told to transmit on, 20 MHz each.
 * No radar channel, none of 12 and 13. 6 GHz has a list of its own, because
 * its numbers repeat those of 2.4 GHz. One of them per
 * loaded driver, all others stay receive only. The regulatory rules of the
 * country decide on top.
 */
struct mt7932_sta_chan {
	u8 primary, band;	/* band as the firmware counts: 2.4, 5 and 6 GHz from 1 */
	u8 phy, basic_phy;
	u16 freq, rates;
};

static inline bool mt7932_sta_chan(unsigned int primary, struct mt7932_sta_chan *c)
{
	/* The firmware sends frames of its own, for setting up block acks for example, at the
	 * lowest rate it is told about. At 1 Mbit/s they were heard 8 to 24 dB louder
	 * than our other ones, so the limit doesn't seem to hold there. Never name the CCK
	 * rates, as Wi-Fi Direct does on this band. Receiving them doesn't need it.
	 */
	if (primary >= 1 && primary <= 11) {
		*c = (struct mt7932_sta_chan) {
			.primary = primary, .band = 1, .freq = 2407 + 5 * primary,
			.phy = MT7932_STA_PHY_ERP, .basic_phy = 1,
			.rates = MT7932_STA_OFDM_ALL,
		};
		return true;
	}
	if ((primary >= 36 && primary <= 48 && !(primary % 4)) ||
	    (primary >= 149 && primary <= 165 && primary % 4 == 1)) {
		*c = (struct mt7932_sta_chan) {
			.primary = primary, .band = 2, .freq = 5000 + 5 * primary,
			.phy = MT7932_STA_PHY_OFDM, .basic_phy = 2,
			.rates = MT7932_STA_OFDM_ALL,
		};
		return true;
	}
	return false;
}

/* A beacon speaks for the AP in use only when both sender and channel are its. */
static inline bool mt7932_sta_ap_is(const u8 *bssid, const struct mt7932_sta_chan *chan,
				    const u8 *from, u8 channel)
{
	return channel == chan->primary && !memcmp(from, bssid, 6);
}

/* Rate set of the firmware from mac80211's rate slots. The 2.4 GHz band has
 * the four CCK rates first, then both bands have the eight OFDM ones. An AP
 * whose basic rates are all CCK gets 6 Mbit/s.
 */
static inline u16 mt7932_sta_basic_set(const struct mt7932_sta_chan *c, u32 slots)
{
	u16 set = ((c->band == 1 ? slots >> 4 : slots) & 0xff) << 6;

	return set ?: BIT(6);
}

/* Half dBm for each of two antennas: 6.5 dBm each, 9.5 dBm together. */
#define MT7932_STA_CAP_HALF	13
#define MT7932_STA_NOT_PERMITTED	0xc4

/* The rate pages limit every frame alike. A frame that reports more than the
 * capped ones did so far means that they don't. Raw values of the transmit
 * status. Their unit isn't known: with the cap every frame on the Neo reported
 * 10, legacy, HE, 20 and 80 MHz and both bands. That fits half dBm per antenna
 * and also whole dBm for both.
 */
#define MT7932_STA_RAW_POWER	10

static inline bool mt7932_sta_too_loud(s8 raw)
{
	return raw > MT7932_STA_RAW_POWER;
}

/* CID 5d rate page: 44 bytes, then rows of a channel and 121 rates. The value
 * 0x7f stands for no limit, so it is lowered as well. Returns lowered cells.
 */
static inline int mt7932_sta_cap_page(u8 *page, size_t length)
{
	unsigned int row, cell;
	int lowered = 0;

	if (length < 44 || page[0] != 3 || length != 44 + 122 * (size_t)page[4])
		return -EINVAL;
	for (row = 0; row < page[4]; row++) {
		u8 *rate = page + 44 + 122 * row + 1;

		for (cell = 0; cell < 121; cell++) {
			if (rate[cell] == MT7932_STA_NOT_PERMITTED ||
			    (s8)rate[cell] <= MT7932_STA_CAP_HALF)
				continue;
			rate[cell] = MT7932_STA_CAP_HALF;
			lowered++;
		}
	}
	return lowered;
}

/* For tests: an access point farther away. Only ever lower than the cap, in half dB.
 * The page was checked and capped before. The firmware crashed at the first channel
 * with a limit of -37. So not below 4, the lowest value of the Australian pages.
 */
#define MT7932_STA_QUIETER_MAX	9

static inline s8 mt7932_sta_quieter_cap(u32 less)
{
	return MT7932_STA_CAP_HALF -
	       (int)(less < MT7932_STA_QUIETER_MAX ? less : MT7932_STA_QUIETER_MAX);
}

static inline void mt7932_sta_quieter_page(u8 *page, u32 less)
{
	s8 cap = mt7932_sta_quieter_cap(less);
	unsigned int row, cell;

	for (row = 0; row < page[4]; row++) {
		u8 *rate = page + 44 + 122 * row + 1;

		for (cell = 0; cell < 121; cell++)
			if (rate[cell] != MT7932_STA_NOT_PERMITTED && (s8)rate[cell] > cap)
				rate[cell] = cap;
	}
}

/* Rate pages for the channels of 2.4 and 5 GHz, all of them capped. */
#define MT7932_STA_PAGES	9

/* CID 11. The broadcast WTBL entry is a real one: related firmware asserts
 * on a channel request when it was activated with 0xff.
 */
static inline void mt7932_sta_build_active(u8 body[12], const u8 *mac, bool active)
{
	memset(body, 0, 12);
	body[1] = active;
	if (active)
		memcpy(body + 4, mac, 6);
	body[10] = MT7932_STA_WTBL_BMC;
	body[11] = 1;
}

/* CID 12, infrastructure BSS 0 on 20 MHz. Byte 1 is zero when connected. */
static inline void mt7932_sta_build_bss(u8 body[116], const struct mt7932_sta_chan *c,
					const u8 *bssid, const u8 *ssid,
					u8 ssid_len, u16 basic, bool peer, bool connected)
{
	memset(body, 0, 116);
	body[1] = !connected;
	body[3] = ssid_len;
	memcpy(body + 4, ssid, ssid_len);
	memcpy(body + 36, bssid, 6);
	put_unaligned_le16(c->rates, body + 44);
	put_unaligned_le16(basic, body + 46);
	body[48] = peer ? MT7932_STA_IDX : 0xfe;
	put_unaligned_le16(MT7932_STA_RATE_6M, body + 50);
	body[52] = c->basic_phy;
	body[54] = 1;	/* no hardware encryption */
	body[55] = c->phy;
	body[58] = MT7932_STA_WTBL_BMC;
	body[69] = c->band;
	body[70] = c->primary;
	body[82] = 1;
	body[88] = 1;
	body[89] = 1;
	body[90] = 4;
	body[93] = 1;
}

/* CID 13, the AP. State 0 is before authentication, 2 is associated. */
static inline void mt7932_sta_build_peer(u8 body[200], const struct mt7932_sta_chan *c,
					 const u8 *bssid, u16 aid,
					 u16 basic, bool assoc, u8 type)
{
	memset(body, 0, 200);
	body[0] = MT7932_STA_IDX;
	body[1] = type;
	memcpy(body + 2, bssid, 6);
	put_unaligned_le16(assoc ? aid : 0, body + 8);
	put_unaligned_le16(10, body + 10);
	body[13] = c->phy;
	put_unaligned_le16(c->rates, body + 14);
	put_unaligned_le16(basic, body + 16);
	body[20] = assoc ? 2 : 0;
	body[23] = 1;
	body[51] = assoc;
	body[54] = MT7932_STA_WTBL_AP;
	body[55] = 0xff;
	put_unaligned_le16(MT7932_STA_RATE_6M, body + 74);
}

/* What the chip's table shows of an entry's pairwise key: a flag, and the number of its
 * cipher as in enum mt76_cipher_type. The firmware confirms a new key about 2 ms before it
 * is there, and what is sent until then goes out in the clear. The cipher comes last. All
 * ones come from a chip that isn't there. The keys themselves are in another table.
 */
#define MT7932_STA_WTBL_WORD(entry, word)	(0x38000 | (entry) << 8 | (word) << 2)
#define MT7932_STA_WTBL_KEY	BIT(25)			/* word 0 */
#define MT7932_STA_WTBL_CIPHER	GENMASK(20, 16)		/* word 2 */

static inline bool mt7932_sta_key_shown(u32 word0, u32 word2, u8 cipher)
{
	return word0 != U32_MAX && word2 != U32_MAX && cipher &&
	       word0 & MT7932_STA_WTBL_KEY &&
	       (word2 & MT7932_STA_WTBL_CIPHER) == (u32)cipher << 16;
}

static inline bool mt7932_sta_key_gone(u32 word0, u32 word2)
{
	return !(word0 & MT7932_STA_WTBL_KEY) && !(word2 & MT7932_STA_WTBL_CIPHER);
}

/* The numbers of the AP's station record and of its entry in the chip's own table.
 * The firmware driver reserves two and four of them for each connection, from 1 on,
 * so the second ones are free here.
 */
struct mt7932_sta_slot {
	u8 station, wtbl;
};

static inline struct mt7932_sta_slot mt7932_sta_slot(bool other)
{
	return (struct mt7932_sta_slot) {
		.station = MT7932_STA_IDX + other,
		.wtbl = MT7932_STA_WTBL_AP + other,
	};
}

/* CID 12, 13, 14 and 07 as built above, with other numbers. */
static inline void mt7932_sta_slot_bss(u8 body[116], const struct mt7932_sta_slot *slot)
{
	if (body[48] == MT7932_STA_IDX)
		body[48] = slot->station;
}

static inline void mt7932_sta_slot_peer(u8 body[200], const struct mt7932_sta_slot *slot)
{
	body[0] = slot->station;
	body[54] = slot->wtbl;
}

static inline void mt7932_sta_slot_remove(u8 body[MT7932_STA_REMOVE], const struct mt7932_sta_slot *slot)
{
	body[1] = slot->station;
}

static inline void mt7932_sta_slot_key(u8 body[64], const struct mt7932_sta_slot *slot)
{
	if (body[1])	/* pairwise */
		body[14] = slot->wtbl;
}

/* CID 07, a key of the AP, or of its broadcasts. The layout is that of the open
 * gen4 driver's CMD_802_11_KEY. Its cipher numbers are those that the chip also
 * reports with received frames, enum mt76_cipher_type. At most 32 bytes.
 */
static inline void mt7932_sta_build_key(u8 body[64], u8 bss, const u8 *bssid, bool add,
					bool pairwise, u8 id, u8 cipher, const u8 *key,
					u8 length)
{
	memset(body, 0, 64);
	body[0] = add;
	body[1] = pairwise;	/* the station sends with the pairwise key only */
	body[2] = pairwise;
	memcpy(body + 4, bssid, 6);
	body[10] = bss;
	body[11] = cipher;
	body[12] = id;
	body[13] = length;
	body[14] = pairwise ? MT7932_STA_WTBL_AP : MT7932_STA_WTBL_BMC;
	if (add)
		memcpy(body + 16, key, length);
}

/* The hardware takes the CCMP or GCMP header off and reports the packet number, last
 * byte first. Put the header back, so that mac80211 checks for replays.
 */
static inline void mt7932_sta_ccmp_header(u8 h[8], const u8 *pn, u8 key_id)
{
	h[0] = pn[0];
	h[1] = pn[1];
	h[2] = 0;
	h[3] = 0x20 | key_id << 6;
	h[4] = pn[2];
	h[5] = pn[3];
	h[6] = pn[4];
	h[7] = pn[5];
}

/* CID 1d, contention parameters. The firmware counts BE, BK, VI, VO, mac80211
 * the other way round. Layout and defaults as in mt7921_mcu_set_tx().
 */
struct mt7932_sta_edca {
	u16 cw_min, cw_max, txop;
	u8 aifs;
};

static inline void mt7932_sta_build_edca(u8 body[44], const struct mt7932_sta_edca q[4],
					 u8 bss, bool qos)
{
	static const u8 to_aci[4] = { 3, 2, 0, 1 };
	unsigned int ac;

	memset(body, 0, 44);
	for (ac = 0; ac < 4; ac++) {
		u8 *e = body + 10 * to_aci[ac];

		put_unaligned_le16(q[ac].cw_min ? q[ac].cw_min : 5, e);
		put_unaligned_le16(q[ac].cw_max ? q[ac].cw_max : 10, e + 2);
		put_unaligned_le16(q[ac].txop, e + 4);
		put_unaligned_le16(q[ac].aifs, e + 6);
	}
	body[40] = bss;
	body[41] = qos;
}

/* CID 14, this one station only. One byte longer than in the open gen4 driver. */
static inline void mt7932_sta_build_remove(u8 body[MT7932_STA_REMOVE])
{
	memset(body, 0, MT7932_STA_REMOVE);
	body[1] = MT7932_STA_IDX;
}

/* Commands that only end something: a key, a station record and its queue taken away, the
 * interface and the beacon watch switched off, the BSS without a peer and not connected, the channel
 * given back, listening switched off.
 */
static inline bool mt7932_sta_ends(u8 cid, const u8 *body, size_t length)
{
	switch (cid) {
	case 0x07:
		return length == 64 && !body[0];
	case 0x11:
		return length == 12 && !body[1];
	case 0x12:
		return length == 116 && body[1] && body[48] == 0xfe;
	case 0x14:
		return length == MT7932_STA_REMOVE;
	case 0x17:
		return length == 4 && !get_unaligned_le32(body);
	case 0x1c:
		return length == 24 && body[2];
	case 0x6b:	/* mt7932_peer_queue(): 2 takes it away, 15 sets it up */
		return length == 32 && get_unaligned_le16(body + 16) == 2;
	case 0xfc:
		return length == 16 && !body[0];
	}
	return false;
}

/* A beacon heard since then, and not long ago. */
static inline bool mt7932_sta_fresh(u64 heard, u64 since, u64 now, u64 span)
{
	return heard > since && now >= heard && now - heard < span;
}

/* CID 1c, own the channel at 20 MHz to join (or give it back). */
static inline void mt7932_sta_build_channel(u8 body[24], const struct mt7932_sta_chan *c,
					    u8 token, bool abort, u32 ms)
{
	memset(body, 0, 24);
	body[1] = token;
	body[2] = abort;
	if (abort)
		return;
	body[3] = c->primary;
	body[5] = c->band;
	body[7] = c->primary;
	body[10] = 4;
	put_unaligned_le32(ms, body + 12);
}

/* CID fc, copies of all frames on the channel. Receive only. */
static inline void mt7932_sta_build_listen(u8 body[16], const struct mt7932_sta_chan *c,
					   bool on)
{
	memset(body, 0, 16);
	if (!on)
		return;
	body[0] = 1;
	body[1] = c->band;
	body[2] = c->primary;
	body[5] = c->primary;
}

/* CID 16, what the firmware needs to watch the AP's beacons and to miss them.
 * As mt7615_mcu_set_bss_pm() sends it, without U-APSD.
 */
static inline void mt7932_sta_build_pm(u8 body[12], u16 aid, u16 beacon, u8 dtim)
{
	memset(body, 0, 12);
	body[1] = dtim;
	put_unaligned_le16(aid, body + 2);
	put_unaligned_le16(beacon, body + 4);
}

/* EID 13: BSS index, the firmware's cause, le16 reason. BSS 0 is the station's. */
static inline bool mt7932_sta_beacon_lost(const u8 *body, size_t length)
{
	return length >= 4 && !body[0];
}

/* A frame can arrive twice while listening. True for the second one. */
struct mt7932_sta_seen {
	u64 ns[32];
	u32 key[32];
	u8 next;
};

static inline bool mt7932_sta_twice(struct mt7932_sta_seen *s, const u8 *p, size_t length,
				    u64 now)
{
	u32 key = (u32)get_unaligned_le16(p + 22) << 16 | (p[0] & 0xfc) << 8 |
		  (p[4] & 1) << 1 | 1;
	unsigned int i;

	/* QoS data: every traffic class counts its own sequence numbers. */
	if ((p[0] & 0x8c) == 0x88 && length >= 26)
		key |= (p[24] & 15) << 4;

	for (i = 0; i < 32; i++)
		if (s->key[i] == key && now - s->ns[i] < 100000000ULL)
			return true;
	s->key[s->next] = key;
	s->ns[s->next] = now;
	s->next = (s->next + 1) % 32;
	return false;
}

/* How often something happened, and when first and last. Goes on when the record of
 * single events is full.
 */
struct mt7932_sta_tally {
	struct {
		u64 count, first, last;
		u8 kind, id;
	} row[64];
	u64 other;	/* more kinds than rows */
};

static inline void mt7932_sta_count(struct mt7932_sta_tally *t, u8 kind, u8 id, u64 now)
{
	unsigned int i;

	for (i = 0; i < 64; i++) {
		if (!t->row[i].count) {
			t->row[i].kind = kind;
			t->row[i].id = id;
			t->row[i].first = now;
		} else if (t->row[i].kind != kind || t->row[i].id != id) {
			continue;
		}
		t->row[i].count++;
		t->row[i].last = now;
		return;
	}
	t->other++;
}

/* 1 granted, 0 refused, negative when it is not ours. */
static inline int mt7932_sta_grant(const u8 *body, size_t length, u8 bss,
				   u8 primary, u8 token, u32 *ms)
{
	if (length < 16 || body[0] != bss || body[1] != token)
		return -ENOMSG;
	*ms = get_unaligned_le32(body + 12);
	return !body[2] && body[3] == primary && *ms;
}

/* The one frame that ends our own connection: a deauthentication or disassociation
 * from us to our AP and nobody else, with the reason and nothing more. A cipher
 * adds 24 bytes at most. With frame protection it has to be a protected one.
 */
static inline bool mt7932_sta_is_goodbye(const u8 *p, size_t length, const u8 *own,
					 const u8 *bssid, bool injected, bool protect)
{
	u16 fc;

	if (injected || length < 26)
		return false;
	fc = get_unaligned_le16(p);
	if ((fc & 0xff) != 0xc0 && (fc & 0xff) != 0xa0)
		return false;
	if (fc & 0x4000 ? length > 26 + 24 : length != 26 || protect)
		return false;
	return !(fc & 0x8700) && !(p[4] & 1) && !memcmp(p + 4, bssid, 6) &&
	       !memcmp(p + 10, own, 6) && !memcmp(p + 16, bssid, 6);
}

/* At most two for each connection. */
#define MT7932_STA_BYES		2

struct mt7932_sta_byes {
	u8 now;
	u32 all;	/* only counted */
};

static inline bool mt7932_sta_bye(struct mt7932_sta_byes *b, bool connected)
{
	if (!connected || b->now >= MT7932_STA_BYES)
		return false;
	b->now++;
	b->all++;
	return true;
}

/* What the station may send besides that. Only to the one AP, never a probe request
 * or an injected frame.
 */
static inline bool mt7932_sta_may_send(const u8 *p, size_t length, const u8 *own,
				       const u8 *bssid, bool injected)
{
	u16 fc, alg;

	if (injected || length < 24 || length > 2400)
		return false;
	fc = get_unaligned_le16(p);
	if ((fc & 3) || (p[4] & 1) || memcmp(p + 4, bssid, 6) || memcmp(p + 10, own, 6))
		return false;
	switch (fc & 0xfc) {
	case 0x00:	/* association request */
	case 0x20:	/* reassociation request */
		return !(fc & 0x0300) && !memcmp(p + 16, bssid, 6);
	case 0xb0:	/* authentication: Open System or SAE */
		if ((fc & 0x0300) || length < 30 || memcmp(p + 16, bssid, 6))
			return false;
		alg = get_unaligned_le16(p + 24);
		return alg == 0 || alg == 3;
	case 0xd0:	/* action, protected SA query only once keys exist */
		return !(fc & 0x0300) && !memcmp(p + 16, bssid, 6) &&
		       ((fc & 0x4000) || (length > 24 && p[24] == 8));
	case 0x08:	/* data */
	case 0x48:	/* null data */
	case 0x88:	/* QoS data */
	case 0xc8:	/* QoS null data */
		return (fc & 0x0300) == 0x0100;
	}
	return false;
}

/* The SSID in an association request has to be the configured one. */
static inline bool mt7932_sta_ssid_ok(const u8 *p, size_t length, const u8 *ssid, u8 ssid_len)
{
	size_t at = (p[0] & 0xfc) == 0x20 ? 34 : 28;

	return length >= at + 2 + ssid_len && !p[at] && p[at + 1] == ssid_len &&
	       !memcmp(p + at + 2, ssid, ssid_len);
}

/* The AP numbers all encrypted frames to us in one row, whatever they carry. The
 * firmware keeps some of them, key frames above all, and says nothing. A number
 * that stays missing shows it. Inside an A-MPDU numbers can arrive out of order,
 * so give them a moment.
 *
 * A frame lost on the air is missing as well. But that leaves the same hole in the
 * sequence numbers of its traffic class, while key frames have a class for
 * themselves with most APs. For an AP that sends them among the data, a single
 * loss counts too, unless there was another one shortly before.
 *
 * Block ack frames of the AP are encrypted once there is a key, and belong to the
 * firmware. It reports each with an event, which explains one missing number.
 */
#define MT7932_STA_PN_SETTLE_NS	(30 * 1000 * 1000ULL)
#define MT7932_STA_PN_LOSS_NS	(10 * 1000 * 1000 * 1000ULL)

struct mt7932_sta_pn {
	u64 top;
	u64 holes;	/* bit n: number top - 1 - n is missing */
	u64 since;	/* of the oldest of them */
	s64 kept;	/* missing without a hole in the sequence numbers */
	u64 loss;	/* time of the last loss on the air */
	u8 told;	/* frames the firmware kept and told us about, not yet missed */
	bool valid, open;
};

/* The numbers start again, what the air is like is still known. */
static inline void mt7932_sta_pn_restart(struct mt7932_sta_pn *t)
{
	*t = (struct mt7932_sta_pn) { .loss = t->loss };
}

/* An event for a block ack frame, shortly before or after the hole shows. */
static inline void mt7932_sta_pn_told(struct mt7932_sta_pn *t)
{
	if (t->told < 64)
		t->told++;
}

/* The packet number as the chip reports it, lowest byte first. */
static inline u64 mt7932_sta_pn(const u8 *p)
{
	return get_unaligned_le32(p) | (u64)get_unaligned_le16(p + 4) << 32;
}

/* True when numbers are missing where none were before. skipped comes from
 * mt7932_sta_order_chip().
 */
static inline bool mt7932_sta_pn_seen(struct mt7932_sta_pn *t, u64 pn, int skipped, u64 now)
{
	u64 step;

	if (!t->valid) {
		t->valid = true;
		t->top = pn;
		t->holes = 0;
		t->told = 0;
		return false;
	}
	if (pn <= t->top) {
		step = t->top - pn;
		if (step && step <= 64 && t->holes & 1ULL << (step - 1)) {
			t->holes &= ~(1ULL << (step - 1));
			t->kept = max(t->kept - 1 - min(skipped, 0), 0);
			t->open = t->holes || t->kept;
		}
		return false;
	}
	step = pn - t->top;
	t->top = pn;
	if (step > 64)		/* further than frames swap places */
		t->holes = ~0ULL;
	else
		t->holes = (step == 64 ? 0 : t->holes << step) | ((1ULL << (step - 1)) - 1);
	t->kept = max(t->kept + (s64)(step - 1) - max(skipped, 0), 0);
	if (t->open)
		return false;
	if (!t->holes) {	/* that one had no number, it came before the key */
		t->told = 0;
		return false;
	}
	t->open = true;
	t->since = now;
	return true;
}

/* 0: the firmware may have kept a frame, reported once. Otherwise the time until
 * that can be said, or ~0 when nothing is missing.
 */
static inline u64 mt7932_sta_pn_wait(struct mt7932_sta_pn *t, u64 now)
{
	unsigned int told = min_t(s64, t->kept, t->told), lost = hweight64(t->holes);
	bool kept = t->kept > told, single;

	if (!t->open)
		return ~0ULL;
	if (now - t->since < MT7932_STA_PN_SETTLE_NS)
		return MT7932_STA_PN_SETTLE_NS - (now - t->since);
	t->open = false;
	t->holes = 0;
	t->kept = 0;
	t->told = 0;
	if (kept)
		return 0;
	if (lost <= told)
		return ~0ULL;
	single = lost - told == 1 && (!t->loss || now - t->loss > MT7932_STA_PN_LOSS_NS);
	t->loss = now;
	return single ? 0 : ~0ULL;
}

/* How the AP's QoS frames to us follow each other, per traffic class. mac80211
 * drops repeated ones, and without a block ack agreement also those that come
 * late, because their packet number is older. Only counted, never acted on.
 *
 * A skipped number is mostly on its way again, which is what the reorder buffer
 * is for. It is lost when it is still missing 256 numbers later, the largest
 * window of an 802.11ax block ack agreement.
 */
#define MT7932_STA_ORDER_WINDOW 256
struct mt7932_sta_order {
	u16 last[16], known;
	u64 pn[16];
	u64 missing[16][MT7932_STA_ORDER_WINDOW / 64];	/* by number modulo the window */
	u64 same, late, skipped, old_pn;
	u64 found, lost, again;	/* came late, never came, came late a second time */
};

static inline void mt7932_sta_order_window(struct mt7932_sta_order *o, unsigned int tid,
					   u16 sn, u16 step)
{
	unsigned int bit;
	u64 *word, mask;

	if (step > 2048) {
		bit = sn % MT7932_STA_ORDER_WINDOW;
		if (4096 - step >= MT7932_STA_ORDER_WINDOW)
			return;		/* already counted as lost, if it was missing */
		word = &o->missing[tid][bit / 64];
		mask = 1ULL << (bit % 64);
		if (*word & mask)
			o->found++;
		else
			o->again++;
		*word &= ~mask;
		return;
	}
	while (step--) {
		bit = (u16)(sn - step) % MT7932_STA_ORDER_WINDOW;
		word = &o->missing[tid][bit / 64];
		mask = 1ULL << (bit % 64);
		if (*word & mask)	/* the number a whole window before */
			o->lost++;
		if (step)
			*word |= mask;
		else
			*word &= ~mask;
	}
}

/* How many frames of its class are missing before this one, -1 for a late one. */
static inline int mt7932_sta_order_chip(struct mt7932_sta_order *o, const u8 *p, size_t length,
					u64 pn)
{
	unsigned int tid;
	int skipped = 0;
	u16 sn, step;

	if (length < 26 || (p[0] & 0xfc) != 0x88)
		return 0;
	sn = get_unaligned_le16(p + 22) >> 4;
	tid = p[24] & 15;
	step = (sn - o->last[tid]) & 0xfff;
	if (!(o->known & BIT(tid))) {
		o->known |= BIT(tid);
		memset(o->missing[tid], 0, sizeof(o->missing[tid]));
	} else {
		mt7932_sta_order_window(o, tid, sn, step);
		if (!step)
			o->same++;
		else if (step > 2048)
			o->late++;
		else
			skipped = step - 1;
		o->skipped += skipped;
		if (pn && pn <= o->pn[tid])
			o->old_pn++;
		if (step > 2048)	/* the newest one stays the mark */
			return -1;
	}
	o->last[tid] = sn;
	o->pn[tid] = pn;
	return skipped;
}

/* Not decrypted by the chip: the number is in the CCMP header, if there is one. */
static inline void mt7932_sta_order_seen(struct mt7932_sta_order *o, const u8 *p, size_t length)
{
	u64 pn = 0;

	if (length >= 34 && (p[1] & 0x40))
		pn = p[26] | p[27] << 8 | (u64)get_unaligned_le32(p + 30) << 16;
	mt7932_sta_order_chip(o, p, length, pn);
}

/* The AP can end the connection without us hearing it. Its chip still answers
 * our frames with an ACK, so the only sign is that nothing else comes back.
 */
#define MT7932_STA_QUIET_NS	(1000 * 1000 * 1000ULL)
#define MT7932_STA_QUIET_PAUSE	(20 * MT7932_STA_QUIET_NS)

struct mt7932_sta_quiet {
	u64 since, last, not_before;
	u32 sent;
};

/* A null frame is only acknowledged. Whoever sends one doesn't wait for more. */
static inline bool mt7932_sta_wants_answer(u16 fc)
{
	return (fc & 0x4c) == 0x08;
}

/* A data frame went out. True when it's time to listen, at most every 20 s: a
 * sender without any answer isn't necessarily alone. With a null frame mac80211
 * itself asks whether the AP is still there, no need to wait for more.
 */
static inline bool mt7932_sta_quiet_sent(struct mt7932_sta_quiet *q, u64 now, bool null)
{
	if (!null) {
		/* The last frame of something that ended a while ago doesn't count.
		 * DHCP asks every 2 s, that is still one attempt.
		 */
		if (now - q->last > 5 * MT7932_STA_QUIET_NS)
			q->sent = 0;
		q->last = now;
		if (!q->sent++)
			q->since = now;
		if (q->sent < 3 || now - q->since < MT7932_STA_QUIET_NS)
			return false;
	}
	if (now < q->not_before)
		return false;
	q->not_before = now + MT7932_STA_QUIET_PAUSE;
	return true;
}

static inline void mt7932_sta_quiet_heard(struct mt7932_sta_quiet *q)
{
	q->sent = 0;
}

/* What is left of @span since @since, 0 when it's over. */
static inline u64 mt7932_sta_left(u64 since, u64 span, u64 now)
{
	if (now < since)
		return span;
	return now - since >= span ? 0 : span - (now - since);
}

/* With power save the firmware keeps the beacons and doesn't say when they end. So
 * the AP is asked when nothing has come from it for this long. 0 when it's time,
 * otherwise what is left of it.
 */
#define MT7932_STA_WATCH_NS	(7 * MT7932_STA_QUIET_NS)

static inline u64 mt7932_sta_watch_left(u64 heard, u64 now)
{
	return mt7932_sta_left(heard, MT7932_STA_WATCH_NS, now);
}

/* The firmware keeps the AP's key frames and its goodbye while we don't listen. On
 * a connection with traffic a hole in the packet numbers tells of it, on an idle one
 * nothing does. Any data that the AP sends to us shows that it still
 * knows us. Without one for this long it is asked while we listen: an AP that has
 * thrown us out answers with a goodbye. Its chip acknowledges in any case.
 */
#define MT7932_STA_KNOWN_NS	(30 * MT7932_STA_QUIET_NS)
/* No data for this long is an idle connection. */
#define MT7932_STA_IDLE_NS	MT7932_STA_QUIET_NS

/* The firmware agrees on block ack at the first frame of a traffic class, and the AP at its
 * own first one. The frames for that don't reach the firmware while we listen, and while we
 * don't, it keeps the AP's key frames. Request and answer are through within 10 ms, so a
 * short room is enough, once for each class and direction. The agreement stands as long as
 * there is traffic. The firmware ends it after 5 s without.
 */
#define MT7932_STA_AGREE_NS	(3 * MT7932_STA_QUIET_NS / 10)
#define MT7932_STA_KEEP_NS	(4 * MT7932_STA_QUIET_NS)
/* Data that comes closer together than this belongs together, and so many are a load. */
#define MT7932_STA_SPARSE_NS	(3 * MT7932_STA_QUIET_NS / 10)
#define MT7932_STA_LOAD		4
/* So many frames of a class within 100 ms can go out together, which needs an agreement. */
#define MT7932_STA_DENSE	32
#define MT7932_STA_DENSE_NS	(MT7932_STA_QUIET_NS / 10)
/* Not more often, or an even beat of a few frames could hide every copy of a key frame. */
#define MT7932_STA_ROOM_NS	(5 * MT7932_STA_QUIET_NS / 2)
#define MT7932_STA_AGAIN_NS	(5 * MT7932_STA_QUIET_NS)
/* While a new key is being agreed on, listen whatever else happens. */
#define MT7932_STA_KEY_NS	MT7932_STA_QUIET_NS

struct mt7932_sta_run {
	u64 burst;		/* when listening last made room */
	u64 single;		/* the same, for a first frame. 0 after the login */
	unsigned int frames;	/* so many came close together, 4 and more are a load */
	u32 had;		/* the classes, from us and to us, that have had their room */
	u8 again[8];		/* so often for another try of the firmware, by TID */
	u64 refused;		/* a try that got none, 0 when there is none */
	u64 since;		/* our frames of that class are counted from here */
	u8 refused_tid, sent;	/* its class, and so many since then */
	bool open;		/* made for the present ones */
};

/* The agreements have ended, and so each class may have its room once more. */
static inline void mt7932_sta_run_anew(struct mt7932_sta_run *r)
{
	r->had = 0;
	memset(r->again, 0, sizeof(r->again));
	r->refused = 0;
}

/* A block ack frame, from its category on, came to us instead of the firmware. True if there
 * has to be room for the next one. The firmware ends an agreement after 5 s when the frames
 * of the class go out one by one, a ping a second as well as 50 of voice, and asks anew at
 * the next one. Such a class does without. If it had room every time, the AP's key message
 * could fall into it.
 */
static inline bool mt7932_sta_run_back(struct mt7932_sta_run *r, const u8 *p, size_t length,
				       u64 now)
{
	u8 *again, tid;

	if (length < 7 || p[1] != 1)	/* not an answer to the firmware's request */
		return true;
	tid = p[5] >> 2 & 7;
	again = &r->again[tid];
	if (*again >= 2) {
		r->refused = now;
		r->refused_tid = tid;
		r->since = now;
		r->sent = 0;
		return false;
	}
	(*again)++;
	return true;
}

/* One frame of ours. When a class that went without has a load after all, the time of the
 * firmware's last try, so that the next one finds room. Otherwise 0.
 */
static inline u64 mt7932_sta_run_sent(struct mt7932_sta_run *r, unsigned int tid, u64 now)
{
	u64 at = r->refused;

	if (!at || tid != r->refused_tid)
		return 0;
	if (now - r->since >= MT7932_STA_DENSE_NS) {
		r->since = now;
		r->sent = 0;
	}
	if (++r->sent < MT7932_STA_DENSE)
		return 0;
	r->again[tid] = 0;
	r->refused = 0;
	return at;
}

/* One frame of data, the last one was at @active. @class is its TID, plus 16 when it comes
 * from the AP. True if listening has to make room.
 */
static inline bool mt7932_sta_run_data(struct mt7932_sta_run *r, u64 active, u64 now,
				       unsigned int class)
{
	if (!mt7932_sta_left(active, MT7932_STA_SPARSE_NS, now)) {
		r->frames = 0;
		r->open = false;
	}
	if (!mt7932_sta_left(active, MT7932_STA_KEEP_NS, now))
		mt7932_sta_run_anew(r);
	if (r->frames < MT7932_STA_LOAD)
		r->frames++;
	if (r->had & BIT(class & 31))
		return false;
	if (r->single && mt7932_sta_left(r->burst, MT7932_STA_ROOM_NS, now))
		return false;
	if (r->frames == 1 && (!r->single || !mt7932_sta_left(r->single, MT7932_STA_AGAIN_NS, now)))
		r->single = now;
	else if (r->frames < MT7932_STA_LOAD)
		return false;
	r->burst = now;
	r->open = true;
	r->had |= BIT(class & 31);
	return true;
}

/* A block ack frame came to us instead of the firmware. The AP repeats its own request
 * after a second. When it was the answer to the firmware's, the firmware asks again 5.0 s
 * after the first time. An end is told again at once, as long as we send as before.
 * The time until room is needed for that, or 0 and in @left what remains of it.
 */
static inline u64 mt7932_sta_back_room(u64 back, unsigned int action, u64 now, u64 *left)
{
	static const struct { u16 from, to; } ms[] = { { 900, 1400 }, { 4900, 5200 }, { 0, 300 } };
	u64 from, to;

	*left = 0;
	if (!back || action >= ARRAY_SIZE(ms))
		return 0;
	from = back + ms[action].from * (MT7932_STA_QUIET_NS / 1000);
	to = back + ms[action].to * (MT7932_STA_QUIET_NS / 1000);
	if (now < from)
		return from - now;
	if (now < to)
		*left = to - now;
	return 0;
}

/* When to listen without being asked, 0 now, otherwise how long until then: on a
 * connection without data, and @busy also during traffic. @back is the last block ack frame
 * that came to us instead of the firmware, and @action its kind. @key is the end of the time
 * for a new key. @again is the time until this has to be asked anew, or 0.
 */
static inline u64 mt7932_sta_listen_left(u64 active, const struct mt7932_sta_run *r, u64 back,
					 unsigned int action, u64 key, bool busy, u64 now,
					 u64 *again)
{
	u64 left;

	*again = now < key ? key - now : 0;
	if (*again)
		return 0;
	if (!busy)
		return mt7932_sta_left(active, MT7932_STA_IDLE_NS, now);
	*again = mt7932_sta_back_room(back, action, now, &left);
	if (r->open)
		left = max(left, min(mt7932_sta_left(active, MT7932_STA_SPARSE_NS, now),
				     mt7932_sta_left(r->burst, MT7932_STA_AGREE_NS, now)));
	return left;
}

/* A received frame can span several buffers of a ring: an A-MSDU of 11454 bytes
 * with its descriptor needs five of 0x930. Join them. A longer or empty chain
 * is dropped up to its last piece, the ring goes on.
 */
#define MT7932_STA_JOIN_MAX	(5 * 0x930)

struct mt7932_sta_join {
	u8 *data;
	u32 length, total, seen;
	bool open, skip;	/* skip: up to the end of a broken chain */
};

/* Only what the descriptor names as a received frame: type 2 or 8, or 7 with the
 * mark for frames. An event, a list of returned buffers or anything unknown that
 * doesn't fit a buffer keeps its stop, the first piece tells.
 */
static inline bool mt7932_sta_joinable(const u8 *first, size_t length)
{
	u32 word = length >= 4 ? get_unaligned_le32(first) : 0;
	u32 type = word >> 27;

	return type == 2 || type == 8 || (type == 7 && ((word >> 16) & 15) == 1);
}

/* The first piece names the length of the whole. All pieces but the last fill
 * their buffer, and the last one completes that length, up to a little padding.
 * Returns the length of the finished frame, 0 while it is open, -EMSGSIZE when
 * it was too long, and -ESTALE when a piece doesn't fit, so that one was lost.
 */
#define MT7932_STA_JOIN_PAD	64

static inline int mt7932_sta_join(struct mt7932_sta_join *j, const u8 *p, size_t length,
				  bool last)
{
	u32 left;

	if (!j->open) {
		j->open = true;
		j->total = get_unaligned_le32(p) & 0xffff;
		j->length = 0;
		j->seen = 0;
	}
	left = j->total > j->seen ? j->total - j->seen : 0;
	if (last ? length < left || length > left + MT7932_STA_JOIN_PAD :
		   length != 0x930 || length >= left) {
		j->open = false;
		return -ESTALE;
	}
	j->seen += length;
	if (j->seen <= MT7932_STA_JOIN_MAX) {
		memcpy(j->data + j->length, p, length);
		j->length += length;
	}
	if (!last)
		return 0;
	j->open = false;
	return j->length == j->seen ? (int)j->length : -EMSGSIZE;
}

/* Connac2 descriptor for a native 802.11 frame. Management goes inline into
 * the command ring, data gets a 64-byte header that points to its buffer.
 * No power offset: the capped rate pages hold for every frame. The chip numbers
 * QoS data itself, as in the shared connac2 code, or a retry inside an A-MPDU
 * and a new frame could get the same number.
 */
/* How often the chip may send a data frame before it gives up. 31 would be no limit.
 * mt76 says 15, the normal driver of this chip and MediaTek's public one 30.
 */
#define MT7932_STA_TRIES	30

/* The hardware queue of a data frame, as mt76_connac_lmac_mapping() picks it by
 * traffic class. mt7932_sta_build_txd() names 16 for every frame, which mt76 calls
 * ALTX0 and uses for management.
 */
static inline void mt7932_sta_set_queue(u8 *d, u8 tid)
{
	static const u8 queue[8] = { 1, 0, 0, 1, 2, 2, 3, 3 };

	put_unaligned_le32((get_unaligned_le32(d) & ~(0x7fU << 25)) | (u32)queue[tid & 7] << 25, d);
}

static inline void mt7932_sta_set_tries(u8 *d, u8 tries)
{
	u32 w = get_unaligned_le32(d + 12) & ~(31U << 11);

	if (!tries)
		tries = 1;
	if (tries > MT7932_STA_TRIES)
		tries = MT7932_STA_TRIES;
	put_unaligned_le32(w | (u32)tries << 11, d + 12);
}

/* How long the chip may try to send a frame of data, in units of about 32 ms: 2 s. A
 * management frame with 100 came back unsent after 3 s. Without a limit the chip goes on
 * for up to half a minute when the AP is gone, and the key has to stay for as long.
 */
#define MT7932_STA_LIFE		62U

static inline void mt7932_sta_build_txd(u8 *d, const u8 *p, size_t length, u8 pid,
					bool fixed, u16 token, u32 dma, u8 wtbl, bool encrypt)
{
	u16 fc = get_unaligned_le16(p), seq = get_unaligned_le16(p + 22) >> 4;
	bool data = (fc & 0x0c) == 0x08;
	bool qos = (fc & 0x8c) == 0x88;
	u32 type = ((fc >> 2) & 3) << 4 | ((fc >> 4) & 15);
	u32 w;

	memset(d, 0, data ? 64 : 32);
	w = (16U << 25) | (length + 32);
	if (!data)
		w |= (2U << 23) | (16U << 16);
	put_unaligned_le32(w, d);
	/* Header length in words of two bytes, and the TID. */
	put_unaligned_le32(BIT(31) | (qos ? (u32)(p[24] & 7) << 20 : 0) | (2U << 16) |
			   ((qos ? 13U : 12U) << 11) | wtbl, d + 4);
	w = type;
	if (fixed)
		w |= BIT(31) | BIT(13);
	if (!data)
		w = (w & ~BIT(13)) | (100U << 16);
	else
		w |= MT7932_STA_LIFE << 16;
	put_unaligned_le32(w, d + 8);
	w = 15U << 11;
	if (!qos)
		w |= BIT(31) | ((u32)seq << 16);
	if (fixed)
		w |= BIT(28);
	if (encrypt)		/* by the chip, with its key and packet number */
		w |= BIT(1);
	put_unaligned_le32(w, d + 12);
	if (pid)
		put_unaligned_le32(pid | (data ? BIT(10) : BIT(9)), d + 20);
	if (fixed)
		put_unaligned_le32(((u32)MT7932_STA_RATE_6M << 16) | BIT(2), d + 24);
	put_unaligned_le32(type << 16, d + 28);
	if (!data)
		return;
	put_unaligned_le16(0x8000 | token, d + 32);
	put_unaligned_le32(dma, d + 40);
	put_unaligned_le16(0x8000 | length, d + 44);
}

#endif
