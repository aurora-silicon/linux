/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT7932_STA_COMMAND_H
#define MT7932_STA_COMMAND_H

#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>

/* What the driver may say to the running firmware when mac80211 is the station.
 * Everything else is refused, whoever asks: among the rest are the firmware's own
 * login and roaming, its test mode, access to memory and registers, and writes of
 * the eFuse. None of that has a place next to a station of the host.
 *
 * @set tells a write from a question. @active is true while the interface is up.
 */
static inline bool mt7932_sta_command(u8 cid, u8 ext, bool set, bool active)
{
	if (active) {
		/* The capabilities, to see whether the firmware is still there. */
		if (cid == 0x8a)
			return !ext && !set;
		if (ext || !set)
			return false;
		switch (cid) {
		case 0x03:	/* scan */
		case 0x05:	/* power profile */
		case 0x07:	/* key */
		case 0x11:	/* interface */
		case 0x12:	/* BSS */
		case 0x13:	/* station record, and its end */
		case 0x14:
		case 0x16:	/* beacon filter, and its end */
		case 0x17:
		case 0x1c:	/* channel */
		case 0x1d:	/* contention parameters */
		case 0x6b:	/* queue of a station */
		case 0x0f:	/* another country and its channels */
		case 0x5d:	/* and its power limits */
		case 0xca:
		case 0xd6:	/* calibration that the firmware asked for */
		case 0xfc:	/* copies of the frames on the channel */
		case 0xf6:	/* stop or start the host interface, for a sleep */
			return true;
		}
		return false;
	}
	switch (cid) {
	case 0xea:
		return ext == 0x4e && set;	/* no login by the firmware */
	case 0xed:
		switch (ext) {
		case 0x01:	/* eFuse, reading only */
		case 0xa9:	/* version of the calibration */
		case 0xc1:	/* number of the chip */
			return !set;
		case 0x21:	/* calibration of this unit, kept in RAM */
			return true;
		case 0x3e:	/* RTS */
		case 0x81:	/* recovery of the firmware */
			return set;
		}
		return false;
	}
	if (ext)
		return false;
	switch (cid) {
	case 0x8a:	/* capabilities */
	case 0xbf:	/* kind of calibration */
		return !set;
	case 0x02:	/* basic settings */
	case 0x0f:	/* country and channels */
	case 0x11:	/* interface */
	case 0x28:	/* bands at the same time */
	case 0x3e:	/* no roaming by the firmware */
	case 0x5a:	/* measurement reports */
	case 0x5d:	/* power limits */
	case 0x6b:	/* queues */
	case 0x70:	/* settings of the firmware */
	case 0x92:
	case 0x9b:	/* what a probe request may contain */
	case 0xc5:
	case 0xca:	/* country, with 0x0f */
	case 0xd6:	/* calibration that the firmware asked for */
	case 0xf6:	/* stop or start the host interface, for a sleep */
		return set;
	}
	return false;
}

/* Two of them carry text, and the text says what they do. So the number alone isn't
 * enough: only what the driver has loaded and checked goes out.
 */
#define MT7932_STA_MODE_SIZE	328
#define MT7932_STA_CONFIG_SIZE	284
#define MT7932_STA_CONFIG_RECORD	68

/* CID ca, one of the entries at the beginning of the country's table */
static inline bool mt7932_sta_mode_ok(const u8 *body, size_t length, const u8 *const *mode,
				      unsigned int modes)
{
	unsigned int i;

	if (length != MT7932_STA_MODE_SIZE)
		return false;
	for (i = 0; i < modes; i++)
		if (!memcmp(body, mode[i], MT7932_STA_MODE_SIZE))
			return true;
	return false;
}

/* CID 70, up to four of the settings, as they follow each other */
static inline bool mt7932_sta_config_ok(const u8 *body, size_t length, const u8 *records,
					unsigned int count)
{
	unsigned int i, n;
	size_t size;

	if (length != MT7932_STA_CONFIG_SIZE || !records)
		return false;
	n = body[8];
	size = n * MT7932_STA_CONFIG_RECORD;
	if (!n || n > 4 || n > count ||
	    get_unaligned_le32(body) || get_unaligned_le32(body + 4) != 1 || body[9] ||
	    get_unaligned_le16(body + 10) != size ||
	    memchr_inv(body + 12 + size, 0, MT7932_STA_CONFIG_SIZE - 12 - size))
		return false;
	for (i = 0; i + n <= count; i += 4)
		if (!memcmp(body + 12, records + i * MT7932_STA_CONFIG_RECORD, size))
			return true;
	return false;
}

#endif
