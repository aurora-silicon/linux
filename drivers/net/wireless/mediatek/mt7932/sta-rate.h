/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT7932_STA_RATE_H
#define MT7932_STA_RATE_H

#include <net/mac80211.h>

#include "../mt76/mt76.h"
#include "../mt76/mt76_connac2_mac.h"
#include "rate.h"
#include "sta-wire.h"

/* Rate of a transmitted frame from word 0 of its status (MT_TXS0_*). The rate
 * index, stream and mode codes are the ones of the receive vector, so the same
 * decoder judges both. The status doesn't hold the guard interval: the result
 * is the rate with the long one.
 */
static inline bool mt7932_sta_tx_rate(u32 txs, u8 max_nss, struct rate_info *rate)
{
	u32 word = FIELD_GET(MT_TXS0_TX_RATE, txs);
	u32 index = FIELD_GET(MT_TX_RATE_IDX, word);
	u32 mode = FIELD_GET(MT_TX_RATE_MODE, word);
	u32 nss = FIELD_GET(MT_TX_RATE_NSS, word);

	/* An HT index names the streams, the others count them. With STBC the
	 * count is of space-time streams.
	 */
	if (mode == MT_PHY_TYPE_HT || mode == MT_PHY_TYPE_HT_GF)
		nss = index / 8;
	else if ((word & MT_TX_RATE_STBC) && nss)
		nss = (nss + 1) / 2 - 1;
	return mt7932_rx_rate(FIELD_PREP(MT_PRXV_TX_RATE, index) |
			      FIELD_PREP(MT_PRXV_NSTS, nss) |
			      FIELD_PREP(MT_PRXV_FRAME_MODE, FIELD_GET(MT_TXS0_BW, txs)) |
			      FIELD_PREP(MT_PRXV_TX_MODE, mode), max_nss, rate);
}

/* What the transmit status of data frames has shown. Power is raw and the highest
 * for legacy rates and for all others.
 */
struct mt7932_sta_tx_seen {
	struct rate_info rate;
	u64 rates, other_rates, ampdu, expired, unsent;
	u8 last_expired[32];	/* the newest report of an expired one */
	s8 power[2];		/* highest, half dBm, see mt7932_sta_tx_power() */
	bool powered[2];
};

/* S8_MIN while nothing was reported. On 6 GHz the chip reports less than 0 dBm. */
static inline s8 mt7932_sta_tx_power(const struct mt7932_sta_tx_seen *t, unsigned int other)
{
	return t->powered[other] ? t->power[other] : S8_MIN;
}

/* The time of the frame ran out, see MT7932_STA_LIFE. One that was tried before names its
 * rate and power like any other. One that never was names 1 Mbit/s and 31 as the power, on
 * 5 GHz as well, where that rate doesn't exist: this says nothing about the power. On 2.4
 * GHz the two can't be told apart, so there it counts.
 */
static inline bool mt7932_sta_tx_unsent(const u8 *txs, bool ghz2)
{
	u32 w = get_unaligned_le32(txs);

	return !ghz2 && w & MT_TXS0_QUEUE_TIMEOUT && !(w & MT_TXS0_TX_RATE);
}

/* Count one MT_TXS* of a data frame, from a status packet or an event 0f. True
 * when it was louder than it may be.
 */
static inline bool mt7932_sta_tx_count(struct mt7932_sta_tx_seen *t, const u8 *txs, u8 max_nss,
				       bool ghz2)
{
	u32 w = get_unaligned_le32(txs);
	struct rate_info rate;
	unsigned int other;
	s8 power;

	if (w & MT_TXS0_QUEUE_TIMEOUT) {
		t->expired++;
		memcpy(t->last_expired, txs, sizeof(t->last_expired));
	}
	if (mt7932_sta_tx_unsent(txs, ghz2)) {
		t->unsent++;
		return false;
	}
	if (w & MT_TXS0_AMPDU)
		t->ampdu++;
	if (!mt7932_sta_tx_rate(w, max_nss, &rate))
		return false;
	t->rate = rate;
	t->rates++;
	t->other_rates += !rate.legacy;
	other = !rate.legacy;
	power = FIELD_GET(MT_TXS1_TX_POWER_DBM, get_unaligned_le32(txs + 4));
	if (!t->powered[other] || power > t->power[other])
		t->power[other] = power;
	t->powered[other] = true;
	return mt7932_sta_too_loud(t->power[other]);
}

/* The transmit status inside an event 0f (EVENT_TX_DONE, aucRawTxS), or NULL. The
 * PID stands in both, and on the Neo bit 1 of byte 8 says that it's there.
 */
static inline const u8 *mt7932_sta_event_txs(const u8 *body, size_t length)
{
	return length >= 28 + 32 && (body[8] & BIT(1)) && body[28 + 15] == body[0] ?
	       body + 28 : NULL;
}

/* The rate of a received frame in the terms of mac80211. */
static inline bool mt7932_sta_rx_rate(u32 rxv, u8 max_nss,
				      const struct ieee80211_supported_band *band,
				      struct ieee80211_rx_status *status)
{
	struct rate_info rate;
	int i;

	if (!mt7932_rx_rate(rxv, max_nss, &rate))
		return false;
	if (rate.legacy) {
		for (i = 0; i < band->n_bitrates; i++) {
			if (band->bitrates[i].bitrate != rate.legacy)
				continue;
			status->rate_idx = i;
			return true;
		}
		return false;
	}
	if (rate.flags & RATE_INFO_FLAGS_HE_MCS) {
		status->encoding = RX_ENC_HE;
		status->he_gi = rate.he_gi;
	} else if (rate.flags & RATE_INFO_FLAGS_VHT_MCS) {
		status->encoding = RX_ENC_VHT;
	} else {
		status->encoding = RX_ENC_HT;
	}
	if (rate.flags & RATE_INFO_FLAGS_SHORT_GI)
		status->enc_flags |= RX_ENC_FLAG_SHORT_GI;
	status->rate_idx = rate.mcs;
	status->nss = rate.nss;
	status->bw = rate.bw;
	return true;
}

#endif
