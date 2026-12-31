/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_PROTO_H
#define AURORA_CENTAURI_PROTO_H

#include <linux/errno.h>
#include <linux/nl80211.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>

/* The firmware's band numbers: 0 is 2.4 GHz, 1 is 5 GHz, 2 is 6 GHz. */
static inline int firmware_band(enum nl80211_band band)
{
	switch (band) {
	case NL80211_BAND_2GHZ:
		return 0;
	case NL80211_BAND_5GHZ:
		return 1;
	case NL80211_BAND_6GHZ:
		return 2;
	default:
		return -EOPNOTSUPP;
	}
}

static inline const u8 *channel_entry(const u8 *list, size_t size, int band,
				      unsigned int width, unsigned int number)
{
	unsigned int count = size ? list[0] : 0, i, span = 2 * (1 << width) - 2;

	if (1 + 4 * count > size)
		count = size ? (size - 1) / 4 : 0;
	for (i = 0; i < count; i++) {
		const u8 *entry = list + 1 + 4 * i;

		if ((entry[1] & 3) != band || ((entry[1] >> 2) & 3) != width)
			continue;
		if (number + span >= entry[0] && number <= entry[0] + span)
			return entry;
	}
	return NULL;
}

static inline int rsn_caps_offset(const u8 *body, size_t size)
{
	size_t offset = 6;
	u16 count;
	unsigned int i;

	for (i = 0; i < 2; i++) {
		if (offset + 2 > size)
			return -EINVAL;
		count = get_unaligned_le16(body + offset);
		offset += 2 + 4 * count;
		if (offset > size)
			return -EINVAL;
	}
	return offset + 2 <= size ? offset : -EINVAL;
}

/* The offset of the AKM list (its count) in an RSN element's body. */
static inline int rsn_akm_offset(const u8 *body, size_t size)
{
	size_t offset;
	u16 count;

	if (size < 8 || get_unaligned_le16(body) != 1)
		return -EINVAL;
	count = get_unaligned_le16(body + 6);
	offset = 8 + 4 * count;
	if (!count || offset + 2 > size)
		return -EINVAL;
	count = get_unaligned_le16(body + offset);
	if (!count || offset + 2 + 4 * count > size)
		return -EINVAL;
	return offset;
}

static inline bool rsn_lists_akm(const u8 *body, size_t size, u32 akm)
{
	int offset = rsn_akm_offset(body, size);
	unsigned int i;

	if (offset < 0)
		return false;
	for (i = 0; i < get_unaligned_le16(body + offset); i++)
		if (get_unaligned_be32(body + offset + 2 + 4 * i) == akm)
			return true;
	return false;
}

static inline void append_tlv(u8 *payload, size_t *size, u16 tag,
			      const void *data, u16 length)
{
	put_unaligned_le16(tag, payload + *size);
	put_unaligned_le16(length, payload + *size + 2);
	memcpy(payload + *size + 4, data, length);
	*size += 4 + length;
}
#endif
