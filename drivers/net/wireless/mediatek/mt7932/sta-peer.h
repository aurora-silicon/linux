/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT7932_STA_PEER_H
#define MT7932_STA_PEER_H

#include <net/mac80211.h>

#include "../mt76/mt76_connac_mcu.h"
#include "capabilities.h"

/* The parts of the BSS and AP records beyond legacy rates. The firmware picks
 * rates from them. Field positions are those of CMD_SET_BSS_INFO (CID 12) and
 * CMD_UPDATE_STA_RECORD (CID 13) in MediaTek's public gen4-mt79xx host driver,
 * include/wsys_cmd_handler_fw.h. CID 13 with HT and VHT is what AWDL uses here.
 */
enum mt7932_sta_phy {
	MT7932_STA_LEGACY,	/* no WMM */
	MT7932_STA_WMM,
	MT7932_STA_HT,
	MT7932_STA_VHT,
	MT7932_STA_HE,
};

/* What the AP adds to the legacy modes of the band. */
static inline u8 mt7932_sta_phy_set(const struct ieee80211_link_sta *link)
{
	u8 set = 0;

	if (link->ht_cap.ht_supported)
		set |= PHY_TYPE_BIT_HT;
	if (link->vht_cap.vht_supported)
		set |= PHY_TYPE_BIT_VHT;
	if (link->he_cap.has_he)
		set |= PHY_TYPE_BIT_HE;
	return set;
}

/* The centre of the 40 or 80 MHz block that a channel belongs to, 0 for none. Bands as
 * in struct mt7932_sta_chan, blocks as in mt7932_channel_layout().
 */
static inline unsigned int mt7932_sta_centre(u8 band, unsigned int width, unsigned int channel)
{
	if (width != 40 && width != 80)
		return 0;
	if (band == 3)
		return mt7932_channel_6g_center(channel, width == 80);
	if (band != 2)
		return 0;
	return width == 80 ? mt7932_channel_vht80_centre(channel) :
			     mt7932_channel_ht40_centre(channel);
}

/* The widths in MHz the station can be told to use, around its one primary. */
static inline bool mt7932_sta_width_ok(unsigned int width, u8 band, u8 primary)
{
	return width == 20 || mt7932_sta_centre(band, width, primary);
}

/* Without a wish the widest one that the modes and the channel allow. */
static inline unsigned int mt7932_sta_width(unsigned int asked, u8 phy, u8 band, u8 primary)
{
	if (asked)
		return asked;
	if (band != 2 || phy < MT7932_STA_HT || !mt7932_channel_ht40_centre(primary))
		return 20;
	return phy >= MT7932_STA_VHT ? 80 : 40;
}

/* A 20 MHz channel that a wide transmission around the primary covers. */
static inline bool mt7932_sta_in_block(unsigned int width, u8 band, u8 primary,
				       unsigned int channel)
{
	unsigned int own = mt7932_sta_centre(band, width, primary);

	return own && own == mt7932_sta_centre(band, width, channel);
}

/* Width code of the country record, CID 0f: as mt7932_domain_5g_bw(). */
static inline u8 mt7932_sta_domain_bw(unsigned int width)
{
	return width == 80 ? 2 : width == 40 ? 0 : 1;
}

/* The station follows cfg80211's marks for a channel, whoever set them: a country, or the
 * tables that lack it. It never listens on a radar channel, and starts only where anybody
 * may, not where an AP has to be heard first.
 */
static inline bool mt7932_sta_may_listen(u32 flags)
{
	return !(flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_RADAR | IEEE80211_CHAN_PSD |
			  IEEE80211_CHAN_NO_OFDM | IEEE80211_CHAN_NO_20MHZ |
			  IEEE80211_CHAN_IR_CONCURRENT));
}

static inline bool mt7932_sta_may_start(u32 flags)
{
	return mt7932_sta_may_listen(flags) && !(flags & IEEE80211_CHAN_NO_IR);
}

/* The marks that a 5 GHz channel has before any country: how wide, and the radar channels off. */
static inline u32 mt7932_sta_own_flags(u8 primary, unsigned int width)
{
	u8 pair = width > 20 ? mt7932_sta_centre(2, 40, primary) : 0;
	u32 flags = IEEE80211_CHAN_NO_160MHZ;

	if (primary > 48 && primary < 149)
		flags |= IEEE80211_CHAN_DISABLED;
	flags |= !pair ? IEEE80211_CHAN_NO_HT40 :
		 pair > primary ? IEEE80211_CHAN_NO_HT40MINUS : IEEE80211_CHAN_NO_HT40PLUS;
	if (width != 80 || !mt7932_sta_centre(2, 80, primary))
		flags |= IEEE80211_CHAN_NO_80MHZ;
	return flags;
}

/* The driver's own entry for a channel of cfg80211, if it is one that the station uses. */
static inline bool mt7932_sta_chan_of(const struct ieee80211_channel *channel,
				      struct mt7932_sta_chan *c)
{
	return channel->band <= NL80211_BAND_5GHZ && !channel->freq_offset &&
	       mt7932_sta_chan(channel->hw_value, c) && c->freq == channel->center_freq &&
	       (c->band == 1) == (channel->band == NL80211_BAND_2GHZ);
}

struct mt7932_sta_wide {
	u8 extension;	/* 0 none, 1 above the primary, 3 below it */
	u8 vht;		/* 0 for 20 and 40 MHz, 1 for 80 (ENUM_CHANNEL_WIDTH) */
	u8 centre;	/* of 80 MHz */
	u8 pair;	/* centre of the 40 MHz with the primary in it */
};

/* Only what the block of the primary allows, otherwise 20 MHz. */
static inline struct mt7932_sta_wide mt7932_sta_wide(const struct cfg80211_chan_def *def,
						     unsigned int width, u8 primary)
{
	struct mt7932_sta_wide w = {};
	unsigned int used = def->chan ? cfg80211_chandef_get_width(def) : 20;
	u8 band;

	if (used <= 20 || used > width || def->chan->hw_value != primary)
		return w;
	band = def->chan->band == NL80211_BAND_6GHZ ? 3 : 2;
	w.pair = mt7932_sta_centre(band, 40, primary);
	w.extension = w.pair > primary ? 1 : 3;
	if (used == 80) {
		w.vht = 1;
		w.centre = mt7932_sta_centre(band, 80, primary);
	}
	return w;
}

/* CID 12, the channel part */
static inline void mt7932_sta_bss_wide(u8 body[116], const struct mt7932_sta_wide *w)
{
	body[71] = w->extension;
	if (w->extension)
		body[80] = w->extension | IEEE80211_HT_PARAM_CHAN_WIDTH_ANY;
	body[83] = w->vht;
	body[84] = w->centre;
}

/* CID 1c */
static inline void mt7932_sta_channel_wide(u8 body[24], const struct mt7932_sta_wide *w)
{
	body[4] = w->extension;
	body[6] = w->vht;
	if (w->vht)
		body[7] = w->centre;
}

/* CID fc, filled in like mtk_cfg80211_set_monitor_channel() of the public driver:
 * the centre also for 40 MHz, the side of the second channel only there.
 */
static inline void mt7932_sta_listen_wide(u8 body[16], const struct mt7932_sta_wide *w)
{
	if (!body[0] || !w->extension)
		return;
	body[3] = w->vht ? 0 : w->extension;
	body[4] = w->vht;
	body[5] = w->vht ? w->centre : w->pair;
}

/* CID 13. Streams the radio doesn't have are marked as not supported. */
static inline void mt7932_sta_peer_caps(u8 body[200], const struct ieee80211_link_sta *link,
					u8 nss)
{
	const struct ieee80211_sta_ht_cap *ht = &link->ht_cap;
	const struct ieee80211_sta_vht_cap *vht = &link->vht_cap;
	const struct ieee80211_sta_he_cap *he = &link->he_cap;
	u16 absent = GENMASK(15, 2 * nss);

	body[13] |= mt7932_sta_phy_set(link);
	if (ht->ht_supported) {
		body[21] = ht->mcs.rx_mask[0];
		memcpy(body + 24, ht->mcs.rx_mask, IEEE80211_HT_MCS_MASK_LEN);
		memcpy(body + 34, &ht->mcs.rx_highest, 2);
		put_unaligned_le16(ht->cap, body + 40);
		body[48] = ht->ampdu_factor |
			   ht->ampdu_density << 2;
	}
	if (vht->vht_supported) {
		put_unaligned_le32(vht->cap, body + 56);
		put_unaligned_le16(le16_to_cpu(vht->vht_mcs.rx_mcs_map) | absent, body + 60);
		memcpy(body + 62, &vht->vht_mcs.rx_highest, 2);
		put_unaligned_le16(le16_to_cpu(vht->vht_mcs.tx_mcs_map) | absent, body + 64);
		memcpy(body + 66, &vht->vht_mcs.tx_highest, 2);
		/* As mt76_connac_mcu_sta_tlv() */
		body[69] = link->bandwidth |
			   (link->rx_nss - 1) << IEEE80211_OPMODE_NOTIF_RX_NSS_SHIFT;
	}
	put_unaligned_le16(le16_to_cpu(link->he_6ghz_capa.capa), body + 168);
	if (he->has_he) {
		const struct ieee80211_he_mcs_nss_supp *mcs = &he->he_mcs_nss_supp;

		memcpy(body + 136, he->he_cap_elem.mac_cap_info, 6);
		memcpy(body + 142, he->he_cap_elem.phy_cap_info, 11);
		put_unaligned_le16(le16_to_cpu(mcs->rx_mcs_80) | absent, body + 156);
		put_unaligned_le16(le16_to_cpu(mcs->tx_mcs_80) | absent, body + 158);
		put_unaligned_le16(le16_to_cpu(mcs->rx_mcs_160) | absent, body + 160);
		put_unaligned_le16(le16_to_cpu(mcs->tx_mcs_160) | absent, body + 162);
		put_unaligned_le16(0xffff, body + 164);	/* no 80+80 */
		put_unaligned_le16(0xffff, body + 166);
	}
}

/* The firmware negotiates block ack itself, in both directions. No A-MSDU inside.
 * It may send up to @window frames at once to an HE peer, 256 at most. Receiving stays at 64:
 * mac80211 orders the frames in a buffer of that size when the device made the
 * agreement.
 */
static inline void mt7932_sta_peer_ampdu(u8 body[200], unsigned int window)
{
	/* 6 GHz has HE without HT. */
	if (!(body[13] & (PHY_TYPE_BIT_HT | PHY_TYPE_BIT_HE)))
		return;
	body[76] = 1;
	body[77] = 1;
	if (body[13] & PHY_TYPE_BIT_HE) {
		put_unaligned_le16(clamp_t(unsigned int, window, 1, IEEE80211_MAX_AMPDU_BUF_HE),
				   body + 92);
		put_unaligned_le16(IEEE80211_MAX_AMPDU_BUF_HT, body + 94);
	} else {
		body[92] = IEEE80211_MAX_AMPDU_BUF_HT;
		body[93] = IEEE80211_MAX_AMPDU_BUF_HT;
	}
}

/* Events 0a and 0b: the firmware accepted or ended a block ack agreement for
 * frames from the AP. Returns the TID, or -1 when the event isn't about it.
 */
static inline int mt7932_sta_rx_ba_tid(u8 eid, const u8 *body, size_t n, u8 station)
{
	int tid;

	if (n < (eid == 0x0a ? 8 : 4) || body[0] != station)
		return -1;
	tid = eid == 0x0a ? u16_get_bits(get_unaligned_le16(body + 2),
					 IEEE80211_ADDBA_PARAM_TID_MASK) : body[1];
	return tid < IEEE80211_FIRST_TSPEC_TSID ? tid : -1;
}

/* mac80211 only notes that the device began or ended an agreement, and looks at
 * the beginnings first. Both at once would leave it without the new one. So an end
 * is only passed on for an agreement that mac80211 has confirmed, and the next
 * beginning waits for the confirmation of that end. One bit for each TID.
 */
struct mt7932_sta_ba {
	u16 device, host, ending;
};

enum mt7932_sta_ba_do { MT7932_BA_NOTHING, MT7932_BA_BEGIN, MT7932_BA_END };

/* The firmware reports a beginning or an end. */
static inline enum mt7932_sta_ba_do mt7932_sta_ba_event(struct mt7932_sta_ba *b, u8 tid, bool on)
{
	if (on) {
		b->device |= BIT(tid);
		/* Again when mac80211 hasn't answered: it may have failed. */
		return b->host & BIT(tid) ? MT7932_BA_NOTHING : MT7932_BA_BEGIN;
	}
	b->device &= ~BIT(tid);
	if (!(b->host & ~b->ending & BIT(tid)))
		return MT7932_BA_NOTHING;
	b->ending |= BIT(tid);
	return MT7932_BA_END;
}

/* mac80211 wants to make its part. It also asks for a request of the AP that only
 * mac80211 could read, encrypted with a key that the chip doesn't have. The
 * firmware knows nothing of it, and it would begin at the number in the request:
 * once a frame from there on has arrived, older ones that follow are dropped.
 */
static inline bool mt7932_sta_ba_start(struct mt7932_sta_ba *b, u8 tid)
{
	if (!(b->device & BIT(tid)))
		return false;
	b->host |= BIT(tid);
	b->ending &= ~BIT(tid);
	return true;
}

/* mac80211 has ended its part. */
static inline enum mt7932_sta_ba_do mt7932_sta_ba_stop(struct mt7932_sta_ba *b, u8 tid)
{
	b->host &= ~BIT(tid);
	b->ending &= ~BIT(tid);
	return b->device & BIT(tid) ? MT7932_BA_BEGIN : MT7932_BA_NOTHING;
}

/* A block ack action frame that belongs to the firmware: the AP's answer to its
 * request, the AP's own request, or the end of an agreement. The firmware reports
 * what became of them with events 0a and 0b. An encrypted one is the firmware's
 * as well when the chip has the key, which is when it was @decrypted.
 */
static inline bool mt7932_sta_is_back(const u8 *p, size_t length, bool decrypted)
{
	size_t at = ieee80211_hdrlen(cpu_to_le16(get_unaligned_le16(p)));

	return length > at && (p[0] & 0xfc) == 0xd0 && (!(p[1] & 0x40) || decrypted) &&
	       p[at] == WLAN_CATEGORY_BACK;
}

/* CID 12 of a connected BSS whose AP has more than legacy rates. */
static inline void mt7932_sta_bss_caps(u8 body[116], const struct ieee80211_bss_conf *conf,
				       u8 phy_set, u8 nss)
{
	body[42] = conf->qos;
	body[55] |= phy_set;
	if (!(phy_set & (PHY_TYPE_BIT_HT | PHY_TYPE_BIT_HE)))
		return;
	body[73] = conf->ht_operation_mode & IEEE80211_HT_OP_MODE_PROTECTION;
	put_unaligned_le16(conf->ht_operation_mode, body + 78);
	body[88] = nss;
	body[89] = nss;
	body[93] = nss;
	if (!(phy_set & PHY_TYPE_BIT_HE))
		return;
	put_unaligned_le16(conf->he_oper.params, body + 96);
	body[98] = conf->he_oper.params >> 16;
	body[99] = conf->he_bss_color.color;
	put_unaligned_le16(conf->he_oper.nss_set, body + 100);
}

/* 6 GHz: HE alone, and what HT and VHT say elsewhere in its own element. */
/* What the station offers: the two-stream profile of the normal driver without
 * the parts that aren't built here. One receive buffer holds a single MSDU, so
 * the shortest A-MSDU limits, and no beamforming reports.
 */
static inline void mt7932_sta_band_caps(struct ieee80211_supported_band *band,
					struct ieee80211_sband_iftype_data *data, u8 phy)
{
	mt7932_band_capabilities(band, band->band == NL80211_BAND_5GHZ);
	mt7932_he_6g_capabilities(data, band);
	memset(&data->he_6ghz_capa, 0, sizeof(data->he_6ghz_capa));
	/* The 40 and 80 MHz bit is for 5 and 6 GHz. */
	if (band->band == NL80211_BAND_2GHZ)
		data->he_cap.he_cap_elem.phy_cap_info[0] = 0;
	data->he_cap.he_cap_elem.mac_cap_info[4] &= ~IEEE80211_HE_MAC_CAP4_AMSDU_IN_AMPDU;
	band->ht_cap.cap &= ~IEEE80211_HT_CAP_MAX_AMSDU;
	band->vht_cap.cap &= ~(IEEE80211_VHT_CAP_MAX_MPDU_MASK |
			       IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE |
			       IEEE80211_VHT_CAP_MU_BEAMFORMEE_CAPABLE |
			       IEEE80211_VHT_CAP_BEAMFORMEE_STS_MASK);
	if (phy < MT7932_STA_HT)
		memset(&band->ht_cap, 0, sizeof(band->ht_cap));
	if (phy < MT7932_STA_VHT)
		memset(&band->vht_cap, 0, sizeof(band->vht_cap));
	if (phy >= MT7932_STA_HE)
		_ieee80211_set_sband_iftype_data(band, data, 1);
}

#endif
