/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT7932_STA_HOLE_H
#define MT7932_STA_HOLE_H

#include <linux/ieee80211.h>
#include <linux/unaligned.h>

/* A frame that the chip gives up inside a block ack agreement leaves a hole. The AP
 * holds back what follows until its window has moved on, and not every AP stops
 * waiting by itself. A block ack request moves the window.
 *
 * The chip numbers the frames of each TID in the order of the ring and tells the
 * number only with some of the status reports. So count them here as well, and learn
 * the difference. A number that is too high would make the AP throw away good
 * frames: nothing is sent before two reports in a row agreed.
 */
struct mt7932_sta_hole {
	u32 next[8];			/* frames of this TID so far */
	u32 at[512], report[256];	/* by buffer, by status report */
	u8 tid[512], report_tid[256];
	DECLARE_BITMAP(out, 512);	/* with the chip */
	u16 shift[8];
	u8 agreed[8], aggregated;	/* reports in a row, TIDs seen in an A-MPDU */
	u8 open;			/* TIDs with a hole */
	u32 last[8];			/* the newest frame that was given up */
	u8 reported;			/* TIDs with a report */
	u64 jumps;			/* reports whose number doesn't continue the last */
};

static inline void mt7932_sta_hole_sent(struct mt7932_sta_hole *h, u32 token, u8 tid, u8 pid)
{
	if (token >= 512 || tid > 7)
		return;
	if (pid) {
		h->report[pid] = h->next[tid];
		h->report_tid[pid] = tid;
	}
	h->tid[token] = tid;
	h->at[token] = h->next[tid]++;
	__set_bit(token, h->out);
}

/* A frame that isn't counted, like a null frame, asks for a report. What was sent
 * with the same report number before has nothing to do with it.
 */
static inline void mt7932_sta_hole_skip(struct mt7932_sta_hole *h, u8 pid)
{
	h->report_tid[pid] = 0xff;
}

/* A status report about a data frame. Its second word holds the number. */
static inline void mt7932_sta_hole_seen(struct mt7932_sta_hole *h, u8 pid, u8 tid, u16 number,
					bool ampdu)
{
	u16 shift;

	if (tid > 7 || h->report_tid[pid] != tid)
		return;
	shift = (number - h->report[pid]) & 0xfff;
	if (shift != h->shift[tid]) {
		h->agreed[tid] = 0;
		if (h->reported & BIT(tid))
			h->jumps++;
	}
	h->reported |= BIT(tid);
	h->shift[tid] = shift;
	if (h->agreed[tid] < 2)
		h->agreed[tid]++;
	if (ampdu)
		h->aggregated |= BIT(tid);
}

static inline void mt7932_sta_hole_back(struct mt7932_sta_hole *h, u32 token, bool lost)
{
	u8 tid;

	if (token >= 512 || !__test_and_clear_bit(token, h->out) || !lost)
		return;
	tid = h->tid[token];
	if (!(h->open & BIT(tid)) || (s32)(h->at[token] - h->last[tid]) > 0)
		h->last[tid] = h->at[token];
	h->open |= BIT(tid);
}

/* The TID whose window has to move, and where to. -1 when there is none yet: every
 * frame up to the last one given up has to be back, the AP may still get them.
 */
static inline int mt7932_sta_hole_due(struct mt7932_sta_hole *h, u16 *start)
{
	u32 low, token;
	int tid;

	for (tid = 0; tid < 8; tid++) {
		if (!(h->open & BIT(tid)))
			continue;
		if (!(h->aggregated & BIT(tid))) {	/* nobody waits for it */
			h->open &= ~BIT(tid);
			continue;
		}
		low = h->next[tid];
		for_each_set_bit(token, h->out, 512)
			if (h->tid[token] == tid && (s32)(h->at[token] - low) < 0)
				low = h->at[token];
		if ((s32)(low - h->last[tid]) <= 0 || h->agreed[tid] < 2)
			continue;
		h->open &= ~BIT(tid);
		*start = (low + h->shift[tid]) & 0xfff;
		return tid;
	}
	return -1;
}

/* The request with its descriptor, as mt76_connac2_mac_write_txwi_80211() fills it. */
#define MT7932_STA_BAR_LEN	(32 + 20)

static inline void mt7932_sta_build_bar(u8 d[MT7932_STA_BAR_LEN], const u8 *own, const u8 *bssid,
					u8 tid, u16 start, u8 wtbl)
{
	u8 *p = d + 32;

	memset(d, 0, MT7932_STA_BAR_LEN);
	put_unaligned_le32(16U << 25 | 2U << 23 | 16U << 16 | MT7932_STA_BAR_LEN, d);
	put_unaligned_le32(BIT(31) | (u32)tid << 20 | 2U << 16 | 8U << 11 | wtbl, d + 4);
	put_unaligned_le32(BIT(31) | 100U << 16 | 1U << 4 | 8, d + 8);
	put_unaligned_le32(BIT(31) | BIT(28) | (u32)start << 16 | 15U << 11, d + 12);
	put_unaligned_le32((u32)MT7932_STA_RATE_6M << 16 | BIT(2), d + 24);
	put_unaligned_le32((1U << 4 | 8) << 16, d + 28);
	put_unaligned_le16(IEEE80211_FTYPE_CTL | IEEE80211_STYPE_BACK_REQ, p);
	memcpy(p + 4, bssid, ETH_ALEN);
	memcpy(p + 10, own, ETH_ALEN);
	put_unaligned_le16(IEEE80211_BAR_CTRL_CBMTID_COMPRESSED_BA |
			   (u16)tid << IEEE80211_BAR_CTRL_TID_INFO_SHIFT, p + 16);
	put_unaligned_le16(start << 4, p + 18);
}

#endif
