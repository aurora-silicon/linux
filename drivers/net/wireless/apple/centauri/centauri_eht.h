/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * EHT capabilities from the N1 firmware's element, shared by the J813/J873
 * and T6050 Wi-Fi interfaces. Both firmware profiles report the element the
 * same way; band numbering (0 for 2.4 GHz, 1 for 5, 2 for 6) is the callers'.
 */
#ifndef AURORA_CENTAURI_EHT_H
#define AURORA_CENTAURI_EHT_H

#include <linux/ieee80211.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <net/cfg80211.h>

/*
 * The size of the PPE thresholds of an EHT capabilities element whose MCS map
 * field holds @mcs bytes, or -1 when the element is not exactly the size its
 * fields give.
 */
static inline int centauri_eht_ppe_size(const u8 *elem, unsigned int mcs)
{
	const struct ieee80211_eht_cap_elem_fixed *fixed =
		(const void *)(elem + 3);
	unsigned int len = elem[1] - 1, ppe = 0;

	if (len < sizeof(*fixed) + mcs)
		return -1;
	if (fixed->phy_cap_info[5] &
	    IEEE80211_EHT_PHY_CAP5_PPE_THRESHOLD_PRESENT) {
		if (len < sizeof(*fixed) + mcs + 2)
			return -1;
		ppe = ieee80211_eht_ppe_size(get_unaligned_le16(elem + 3 +
								sizeof(*fixed) +
								mcs),
					     fixed->phy_cap_info);
	}
	return len == sizeof(*fixed) + mcs + ppe ? ppe : -1;
}

/*
 * Read an EHT capabilities element against the HE capabilities it came with.
 * The size of its MCS map field follows the 5 and 6 GHz channel widths (80,
 * 160 and 320 MHz, or a 20 MHz-only map without any). Without a 5 or 6 GHz
 * width it follows 40 MHz on 2.4 GHz instead, when HE lists that, whose map
 * has the layout of the 80 MHz one. Only an element of exactly the size its
 * fields give, with widths that build on each other and with spatial streams
 * both ways in its base MCS range, is taken. Returns the size of the MCS map
 * field, or 0 when the element is not usable.
 */
static inline unsigned int
centauri_eht_caps_from_elem(const struct ieee80211_he_cap_elem *he,
			    const u8 *elem, struct ieee80211_sta_eht_cap *eht)
{
	const struct ieee80211_eht_cap_elem_fixed *fixed =
		(const void *)(elem + 3);
	const u8 *map = elem + 3 + sizeof(*fixed);
	struct ieee80211_he_cap_elem he_5ghz = *he;
	unsigned int mcs;
	u8 width;
	int ppe;

	he_5ghz.phy_cap_info[0] &=
		~(IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G |
		  IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_RU_MAPPING_IN_2G);
	width = he_5ghz.phy_cap_info[0];
	if ((width & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G &&
	     !(width & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G)) ||
	    (fixed->phy_cap_info[0] & IEEE80211_EHT_PHY_CAP0_320MHZ_IN_6GHZ &&
	     !(width & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G)))
		return 0;
	mcs = ieee80211_eht_mcs_nss_size(&he_5ghz, fixed, false);
	/* No 5 or 6 GHz width: 40 MHz on 2.4 GHz picks the 80 MHz layout. */
	if (mcs == 4 &&
	    he->phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G)
		mcs = 3;
	ppe = centauri_eht_ppe_size(elem, mcs);
	/* MCS 0-7 in the 20 MHz-only map, MCS 0-9 in the others. */
	if (ppe < 0 || ppe > sizeof(eht->eht_ppe_thres) ||
	    !(map[0] & IEEE80211_EHT_MCS_NSS_RX) ||
	    !(map[0] & IEEE80211_EHT_MCS_NSS_TX))
		return 0;

	memset(eht, 0, sizeof(*eht));
	eht->has_eht = true;
	eht->eht_cap_elem = *fixed;
	memcpy(&eht->eht_mcs_nss_supp, map, mcs);
	memcpy(eht->eht_ppe_thres, map + mcs, ppe);
	return mcs;
}

/*
 * Fit the firmware's EHT capabilities to band @band (0 for 2.4 GHz, 1 for 5,
 * 2 for 6): 160 MHz only where the band's HE capabilities list it, the MCS
 * maps of the widths left, the 6 GHz duplicate mode on 6 GHz only and the
 * maximum MPDU length on 2.4 GHz only (5 and 6 GHz take it from VHT and HE).
 * No band gets 320 MHz: the channel list (channels_apply()) describes widths
 * up to 160 MHz, so it cannot say which 6 GHz channels take 320 MHz. A band
 * whose map layout the element does not carry (20 MHz only against a wider
 * one) gets no EHT.
 */
static inline void centauri_eht_band_caps(struct ieee80211_sband_iftype_data *data,
					  const struct ieee80211_sta_eht_cap *base,
					  unsigned int base_mcs, unsigned int band)
{
	struct ieee80211_sta_eht_cap *eht = &data->eht_cap;
	u8 *phy = eht->eht_cap_elem.phy_cap_info;
	bool narrow, base_narrow = base_mcs == 4;
	unsigned int mcs;

	*eht = *base;
	phy[0] &= ~IEEE80211_EHT_PHY_CAP0_320MHZ_IN_6GHZ;
	phy[1] &= ~IEEE80211_EHT_PHY_CAP1_BEAMFORMEE_SS_320MHZ_MASK;
	phy[2] &= ~IEEE80211_EHT_PHY_CAP2_SOUNDING_DIM_320MHZ_MASK;
	phy[3] &= ~IEEE80211_EHT_PHY_CAP3_SOUNDING_DIM_320MHZ_MASK;
	phy[6] &= ~IEEE80211_EHT_PHY_CAP6_MCS15_SUPP_320MHZ;
	phy[7] &= ~(IEEE80211_EHT_PHY_CAP7_NON_OFDMA_UL_MU_MIMO_320MHZ |
		    IEEE80211_EHT_PHY_CAP7_MU_BEAMFORMER_320MHZ);
	if (band != 2)
		phy[6] &= ~IEEE80211_EHT_PHY_CAP6_EHT_DUP_6GHZ_SUPP;
	if (band != 0)
		eht->eht_cap_elem.mac_cap_info[0] &=
			~IEEE80211_EHT_MAC_CAP0_MAX_MPDU_LEN_MASK;
	if (!(data->he_cap.he_cap_elem.phy_cap_info[0] &
	      IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G)) {
		phy[1] &= ~IEEE80211_EHT_PHY_CAP1_BEAMFORMEE_SS_160MHZ_MASK;
		phy[2] &= ~IEEE80211_EHT_PHY_CAP2_SOUNDING_DIM_160MHZ_MASK;
		phy[6] &= ~IEEE80211_EHT_PHY_CAP6_MCS15_SUPP_160MHZ;
		phy[7] &= ~(IEEE80211_EHT_PHY_CAP7_NON_OFDMA_UL_MU_MIMO_160MHZ |
			    IEEE80211_EHT_PHY_CAP7_MU_BEAMFORMER_160MHZ);
	}
	mcs = ieee80211_eht_mcs_nss_size(&data->he_cap.he_cap_elem,
					 &eht->eht_cap_elem, false);
	narrow = mcs == 4;
	if (narrow != base_narrow || mcs > base_mcs) {
		memset(eht, 0, sizeof(*eht));
		return;
	}
	memset((u8 *)&eht->eht_mcs_nss_supp + mcs, 0,
	       sizeof(eht->eht_mcs_nss_supp) - mcs);
}

#endif
