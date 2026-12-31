/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_STATS_H
#define AURORA_CENTAURI_STATS_H

#include <linux/build_bug.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/unaligned.h>

struct cen_tlv_hdr {
	__le16 tag;
	__le16 length;
} __packed;

struct cen_sta_info_report {
	u8 reserved[2];
	s8 noise_dbm;
} __packed;
static_assert(sizeof(struct cen_sta_info_report) == 3);

struct cen_chip_sta_counters {
	__le32 reserved0[2];
	__le32 tx_retrans;
	__le32 tx_fail_retry;
	__le32 tx_fail_drop;
	__le32 reserved1[4];
	__le32 tx_rate_kbps;
	__le32 reserved2[34];
	__le32 rx_rate_kbps;
} __packed;
static_assert(offsetof(struct cen_chip_sta_counters, tx_retrans) == 0x08);
static_assert(offsetof(struct cen_chip_sta_counters, tx_fail_retry) == 0x0c);
static_assert(offsetof(struct cen_chip_sta_counters, tx_fail_drop) == 0x10);
static_assert(offsetof(struct cen_chip_sta_counters, tx_rate_kbps) == 0x24);
static_assert(offsetof(struct cen_chip_sta_counters, rx_rate_kbps) == 0xb0);
static_assert(sizeof(struct cen_chip_sta_counters) == 0xb4);

/* The TLV with this tag, or NULL; its length fits inside the reply. */
static inline const void *cen_find_tlv(const u8 *payload, size_t size,
				       u16 wanted_tag, u16 *out_len)
{
	size_t pos = 0;

	while (pos + sizeof(struct cen_tlv_hdr) <= size) {
		u16 tag = get_unaligned_le16(payload + pos);
		u16 length = get_unaligned_le16(payload + pos + 2);

		if (length > size - pos - sizeof(struct cen_tlv_hdr))
			break;
		if (tag == wanted_tag) {
			*out_len = length;
			return payload + pos + sizeof(struct cen_tlv_hdr);
		}
		pos += sizeof(struct cen_tlv_hdr) + length;
	}
	return NULL;
}

static inline bool sta_info_noise_read(const u8 *payload, size_t size,
				       s8 *noise)
{
	const struct cen_sta_info_report *rep;
	u16 length;

	rep = cen_find_tlv(payload, size, 0xf908, &length);
	if (!rep || length < sizeof(*rep))
		return false;
	if (rep->noise_dbm < -120 || rep->noise_dbm > -40)
		return false;
	*noise = rep->noise_dbm;
	return true;
}

static inline bool chip_sta_counters_read(const u8 *payload, size_t size,
					  u32 *retrans, u32 *tx_fail,
					  bool *tx_fail_valid,
					  u32 *tx_rate_kbps, u32 *rx_rate_kbps)
{
	const struct cen_chip_sta_counters *cnt;
	u16 length;

	*tx_fail = 0;
	*tx_fail_valid = false;
	*tx_rate_kbps = 0;
	*rx_rate_kbps = 0;
	cnt = cen_find_tlv(payload, size, 0xf901, &length);
	if (!cnt ||
	    length < offsetofend(struct cen_chip_sta_counters, tx_retrans))
		return false;
	*retrans = get_unaligned_le32(&cnt->tx_retrans);
	if (length >= offsetofend(struct cen_chip_sta_counters, tx_fail_drop)) {
		*tx_fail = get_unaligned_le32(&cnt->tx_fail_retry) +
			   get_unaligned_le32(&cnt->tx_fail_drop);
		*tx_fail_valid = true;
	}
	if (length >= offsetofend(struct cen_chip_sta_counters, tx_rate_kbps))
		*tx_rate_kbps = get_unaligned_le32(&cnt->tx_rate_kbps);
	if (length >= offsetofend(struct cen_chip_sta_counters, rx_rate_kbps))
		*rx_rate_kbps = get_unaligned_le32(&cnt->rx_rate_kbps);
	return true;
}
#endif
