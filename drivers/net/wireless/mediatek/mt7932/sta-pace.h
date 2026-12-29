/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT7932_STA_PACE_H
#define MT7932_STA_PACE_H

#include <linux/bitmap.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/minmax.h>

/* How many buffers the chip may have at a time. What waits there is first in, first
 * out, so it should be little, but enough for full aggregates. mac80211's airtime
 * limit counts with the rate alone. On a busy channel frames leave much slower than
 * that, so go by how fast the buffers come back.
 */
#define MT7932_STA_OUT_MAX	512
#define MT7932_STA_OUT_LATE	(3 * HZ)
#define MT7932_STA_PACE_LEAST	64
#define MT7932_STA_PACE_FIRST	128
#define MT7932_STA_PACE_NS	(10 * 1000 * 1000ULL)

struct mt7932_sta_pace {
	u64 since;	/* 0: the chip has none */
	u32 count;	/* returned since then */
	u32 limit;
	bool blocked;	/* a frame had to wait for the limit */
};

/* May the chip have one more than these? */
static inline bool mt7932_sta_pace_room(struct mt7932_sta_pace *p, u32 out, u32 most)
{
	if (!p->limit)
		p->limit = MT7932_STA_PACE_FIRST;
	if (out < min(p->limit, most))
		return true;
	p->blocked = true;
	return false;
}

static inline void mt7932_sta_pace_sent(struct mt7932_sta_pace *p, u64 now)
{
	if (p->since)
		return;
	p->since = now;
	p->count = 0;
}

/* The chip has returned some and has left ones still. Keep what leaves in ms. */
static inline void mt7932_sta_pace_back(struct mt7932_sta_pace *p, u32 returned, u32 left,
					u32 ms, u32 most, u64 now)
{
	u64 took = now - p->since;
	u32 fit;

	p->count += returned;
	if (!left) {
		/* It ran dry while frames were waiting here: that was too few. */
		if (p->blocked)
			p->limit = min(2 * p->limit, most);
		p->blocked = false;
		p->since = 0;
		return;
	}
	if (took < MT7932_STA_PACE_NS)
		return;
	fit = clamp_t(u64, div64_u64((u64)p->count * ms * NSEC_PER_MSEC, took),
		      MT7932_STA_PACE_LEAST, most);
	/* Up at once, down slowly. */
	p->limit = fit > p->limit ? fit : (3 * p->limit + fit) / 4;
	p->blocked = false;
	p->since = now;
	p->count = 0;
}

/* Buffers that the chip has kept for seconds don't count as waiting there, or a few
 * lost ones would take the place of all others. They stay taken.
 */
struct mt7932_sta_out {
	unsigned long since[MT7932_STA_OUT_MAX];	/* jiffies */
	DECLARE_BITMAP(late, MT7932_STA_OUT_MAX);
	unsigned long looked, still_since;
	u32 lost, released;
	bool still;
};

static inline void mt7932_sta_out_sent(struct mt7932_sta_out *o, u32 token, unsigned long now)
{
	o->since[token] = now;
}

static inline void mt7932_sta_out_back(struct mt7932_sta_out *o, u32 token)
{
	if (__test_and_clear_bit(token, o->late))
		o->lost--;
}

/* Looks once a second at most. Returns how many are newly late. */
static inline u32 mt7932_sta_out_look(struct mt7932_sta_out *o, const bool *taken,
				      unsigned long now)
{
	u32 i, n = 0;

	if (time_before(now, o->looked + HZ))
		return 0;
	o->looked = now;
	for (i = 0; i < MT7932_STA_OUT_MAX; i++)
		if (taken[i] && time_after(now, o->since[i] + MT7932_STA_OUT_LATE) &&
		    !__test_and_set_bit(i, o->late))
			n++;
	o->lost += n;
	return n;
}

/* n buffers are newly late, released is the count of all that ever came back. True when
 * nothing has come back since the first late ones, and buffers that went out after
 * those were found are late as well, or none can go out because the chip has them
 * all: it sends nothing any more. A single lost buffer on a quiet connection isn't that.
 */
static inline bool mt7932_sta_out_stands(struct mt7932_sta_out *o, u32 n, u32 released,
					 bool full, unsigned long now)
{
	if (!n && !(full && o->still))
		return false;
	if (o->still && o->released == released) {
		if (!time_after(now, o->still_since + MT7932_STA_OUT_LATE))
			return false;
		o->still = false;
		return true;
	}
	o->still = true;
	o->still_since = now;
	o->released = released;
	return false;
}

/* What the chip says about each frame that it gives back. */
struct mt7932_sta_tried {
	u64 once, few, many, most;	/* sent once, up to 3 times, up to 15, more often */
	u64 lost_short, lost_long;	/* given up, below and from 1000 bytes */
	u64 never;			/* given back without a single attempt */
	unsigned long since;		/* jiffies, the first of these in a row */
	u32 row;
	bool counts;			/* on this connection there were attempts */
};

static inline void mt7932_sta_tried(struct mt7932_sta_tried *t, u16 tries, u32 length)
{
	u16 n = tries & ~BIT(15);

	if (!tries)
		return;
	if (n <= 1)
		t->once++;
	else if (n <= 3)
		t->few++;
	else if (n <= 15)
		t->many++;
	else
		t->most++;
	if (!(tries & BIT(15)))
		return;
	if (length < 1000)
		t->lost_short++;
	else
		t->lost_long++;
}

/* The chip can go on taking frames and giving them back, without sending any of them.
 * Otherwise only the last few of a connection come back like that, all at once, when
 * its entry in the chip is gone. True once, then it takes as many again.
 */
#define MT7932_STA_NEVER_ROW	4

static inline bool mt7932_sta_never_tried(struct mt7932_sta_tried *t, u16 tries,
					  unsigned long now)
{
	if (tries) {
		t->counts = true;
		t->row = 0;
		return false;
	}
	t->never++;
	if (!t->counts)
		return false;
	if (!t->row++)
		t->since = now;
	if (t->row < MT7932_STA_NEVER_ROW || time_before(now, t->since + HZ))
		return false;
	t->row = 0;
	return true;
}

#endif
