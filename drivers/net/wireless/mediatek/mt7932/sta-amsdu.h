/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT7932_STA_AMSDU_H
#define MT7932_STA_AMSDU_H

#include <linux/ieee80211.h>
#include <linux/unaligned.h>

/* The chip takes an A-MSDU apart. Each piece has the header of the whole frame, two
 * bytes of padding and one subframe, as mt7925_mac_fill_rx() expects them too. They
 * all carry one sequence number, so mac80211 has to get them as one frame again.
 * Returns the length of that frame, 0 while it is open, -ESTALE for a piece that
 * doesn't belong to the open one, and -EINVAL for one that can't be right.
 *
 * How the chip decrypted it, @state, and the packet number have to be the same for all of
 * them. What mac80211 is told about the last piece then holds for the whole frame.
 */
#define MT7932_STA_UNITE_MAX	(32 + 7935)

struct mt7932_sta_unite {
	bool open, numbered;
	u8 pn[6];
	u32 length, state;
	u8 data[MT7932_STA_UNITE_MAX];
};

/* The same header, QoS field and fourth address included. The first part's has the A-MSDU bit. */
static inline bool mt7932_sta_unite_same(const u8 *first, const u8 *p, size_t header)
{
	size_t qos = header - (get_unaligned_le16(p) & 0x8000 ? 6 : 2);

	return !memcmp(first, p, qos) && first[qos] == (p[qos] | 0x80) &&
	       !memcmp(first + qos + 1, p + qos + 1, header - qos - 1);
}

static inline int mt7932_sta_unite(struct mt7932_sta_unite *u, const u8 *p, size_t length,
				   u8 part, u32 state, const u8 *pn)
{
	u16 fc = length >= 24 ? get_unaligned_le16(p) : 0;
	size_t header = ieee80211_hdrlen(cpu_to_le16(fc)), sub;
	bool first = part == 3;

	/* QoS data, with room for the header of one subframe. */
	if ((fc & 0xfc) != 0x88 || length < header + 2 + 14) {
		u->open = false;
		return -EINVAL;
	}
	sub = 14 + get_unaligned_be16(p + header + 2 + 12);
	if (sub == 14 || header + 2 + sub > length || length - (header + 2 + sub) > 3) {
		u->open = false;
		return -EINVAL;
	}
	if (first) {
		memcpy(u->data, p, header);
		u->data[header - (fc & 0x8000 ? 6 : 2)] |= 0x80;	/* A-MSDU, before HT control */
		u->length = header;
		u->state = state;
		u->numbered = pn;
		if (pn)
			memcpy(u->pn, pn, sizeof(u->pn));
		u->open = true;
	} else if (!u->open || !mt7932_sta_unite_same(u->data, p, header) || u->state != state ||
		   u->numbered != !!pn || (pn && memcmp(u->pn, pn, sizeof(u->pn)))) {
		u->open = false;
		return -ESTALE;
	}
	/* Every subframe but the first starts on a multiple of four. */
	while (!first && (u->length - header) % 4 && u->length < sizeof(u->data))
		u->data[u->length++] = 0;
	if (sub > sizeof(u->data) - u->length) {
		u->open = false;
		return -EINVAL;
	}
	memcpy(u->data + u->length, p + header + 2, sub);
	u->length += sub;
	if (part != 1)
		return 0;
	u->open = false;
	return u->length;
}

#endif
