/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT7932_SOFTMAC_START_H
#define MT7932_SOFTMAC_START_H

#include "firmware.h"

/* The PCI owner receives boot events before allocating the mt76 frontend. */
struct mt7932_soft_boot {
	u64 events, asserts, event3e, event5d;
	u8 ec, seq[3], phy[12];
};

static inline bool mt7932_soft_ec_new(const struct mt7932_soft_boot *boot,
				      u8 seq, bool runtime)
{
	unsigned int i;

	if (!seq || boot->ec >= ARRAY_SIZE(boot->seq) || !!boot->ec != runtime)
		return false;
	for (i = 0; i < boot->ec; i++)
		if (seq == boot->seq[i])
			return false;
	return true;
}

/* Only credit matched, complete EC replies in boot, runtime and idle order.
 * The existing parser validates every length and NSS before this walk.
 */
static inline bool mt7932_soft_ec(struct mt7932_soft_boot *boot,
				  const struct mt7932_event *e, bool runtime)
{
	const u8 *body, *phy = NULL;
	bool mac = false;
	size_t off = 4;
	int count, i;

	if (e->eid != 0xec || e->length < 40 || e->length > MT7932_RX_CAPACITY ||
	    !mt7932_soft_ec_new(boot, e->seq, runtime))
		return false;
	body = e->packet + 36;
	count = mt7932_capabilities(body, e->length - 36);
	if (count < 2)
		return false;
	for (i = 0; i < count; i++) {
		u32 type = get_unaligned_le32(body + off);
		u32 len = get_unaligned_le32(body + off + 4);

		if (type == 7) {
			if (mac)
				return false;
			mac = true;
		} else if (type == 8) {
			if (phy)
				return false;
			phy = body + off + 8;
		}
		off += 8 + len;
	}
	if (!mac || !phy || (boot->ec && memcmp(boot->phy, phy, sizeof(boot->phy))))
		return false;
	if (!boot->ec)
		memcpy(boot->phy, phy, sizeof(boot->phy));
	boot->seq[boot->ec++] = e->seq;
	return true;
}

static inline bool mt7932_sta_ec(const struct mt7932_soft_boot *boot,
				 const struct mt7932_event *e)
{
	struct mt7932_soft_boot probe = { .ec = 1 };

	memcpy(probe.phy, boot->phy, sizeof(probe.phy));
	return boot->ec == 2 && mt7932_soft_ec(&probe, e, true);
}

#endif
