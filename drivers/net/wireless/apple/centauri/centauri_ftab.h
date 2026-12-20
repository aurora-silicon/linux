/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_FTAB_H
#define AURORA_CENTAURI_FTAB_H

#include <linux/errno.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#define CENTAURI_FTAB_HDR_SIZE		0x30U
#define CENTAURI_FTAB_TICKET_OFF	0x10U
#define CENTAURI_FTAB_TICKET_LEN	0x14U
#define CENTAURI_FTAB_MAGIC_OFF		0x20U

/*
 * Validate an Apple N1 FTAB image before handing it to the boot ROM.
 *
 * The ROM only boots an FTAB whose header ticket slot (+0x10 offset, +0x14
 * length, little-endian u32) points to an in-bounds Image4 manifest; a raw
 * ftab.bin leaves both fields zero, causing the ROM to answer response=0x6
 * and reject later attempts until a cold reboot. Validating here avoids
 * burning the one-shot ROM boot slot and reports the missing ticket clearly.
 *
 * When @require_ticket is false (adopting firmware already started by the
 * bootloader), only the header size and "rkosftab" magic are required.
 */
static inline int centauri_ftab_validate(const void *data, size_t size,
					 bool require_ticket,
					 const char **reason)
{
	const u8 *buf = data;
	u32 ticket_off, ticket_len;

	if (!buf || size < CENTAURI_FTAB_HDR_SIZE || size > SZ_64M) {
		if (reason)
			*reason = "FTAB image size out of bounds";
		return -EINVAL;
	}
	if (memcmp(buf + CENTAURI_FTAB_MAGIC_OFF, "rkosftab", 8)) {
		if (reason)
			*reason = "not an rkosftab image";
		return -EINVAL;
	}
	if (!require_ticket)
		return 0;

	ticket_off = get_unaligned_le32(buf + CENTAURI_FTAB_TICKET_OFF);
	ticket_len = get_unaligned_le32(buf + CENTAURI_FTAB_TICKET_LEN);
	if (!ticket_off && !ticket_len) {
		if (reason)
			*reason = "FTAB has no ticket";
		return -EINVAL;
	}
	if (!ticket_off || !ticket_len || ticket_off < CENTAURI_FTAB_HDR_SIZE ||
	    (u64)ticket_off + ticket_len > size) {
		if (reason)
			*reason = "FTAB ticket out of bounds";
		return -EINVAL;
	}

	return 0;
}

/*
 * Find the @tag entry in the FTAB directory of @image. On success store the
 * entry's offset and length and return 0. Return -ENOENT when no entry has
 * the tag, and -EINVAL for a malformed directory or an entry that does not
 * lie past the directory and inside the image (inside 64 MiB if @sparse).
 * It does not check the rkosftab magic or the ticket; see
 * centauri_ftab_validate() for those.
 */
static inline int centauri_ftab_entry(const void *image, size_t size,
				      const char tag[4], u32 *offset,
				      u32 *length, bool sparse)
{
	u32 count, i, off, len;
	const u8 *table = image;

	if (size < 0x30 || memcmp(table + 0x24, "ftab", 4))
		return -EINVAL;
	count = get_unaligned_le32(table + 0x28);
	if (!count || count > 256 || 0x30 + count * 16 > size)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		const u8 *entry = table + 0x30 + 16 * i;

		if (memcmp(entry, tag, 4))
			continue;
		off = get_unaligned_le32(entry + 4);
		len = get_unaligned_le32(entry + 8);
		if (off < 0x30 + count * 16 || !len || (u64)off + len > (sparse ? SZ_64M : size))
			return -EINVAL;
		*offset = off;
		*length = len;
		return 0;
	}
	return -ENOENT;
}

#endif
