/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef APPLE_DCP_PEER_V27_H
#define APPLE_DCP_PEER_V27_H

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/unaligned.h>

#include "dcp-peer-v26_6.h"

struct dcp_dptx_caps {
	u32 width, total_rate, active_rate;
};

/* Extra pipe count, as the T602X display crossbar computes it.
 * Caps come from the live DPTX service, never from a forced clock limit.
 */
static inline u32 dcp_peer_extra_pipes(const u8 *hints,
				     const struct dcp_dptx_caps *caps)
{
	u32 width = get_unaligned_le32(hints + 0x38);
	u32 total = get_unaligned_le32(hints + 0x40);
	u32 active = get_unaligned_le32(hints + 0x44);
	u32 extra;

	if (!(hints[0] & 1) || !width || !total || !active ||
	    !caps->width || !caps->total_rate || !caps->active_rate)
		return 0;
	extra = (width - 1) / caps->width;
	extra = max(extra, (total - 1) / caps->total_rate);
	return max(extra, (active - 1) / caps->active_rate);
}

/* Peer validity rule of the T8132 display crossbar, inherited by T6050.
 * Endpoint zero is the internal display; a peer must be on the same die.
 */
static inline bool dcp_peer_index_allowed(u32 primary, u32 peer)
{
	static const u8 masks[] = { 0, 0x1c, 0x18, 0x10, 0 };

	return primary < ARRAY_SIZE(masks) && peer < ARRAY_SIZE(masks) &&
	       (masks[primary] & BIT(peer));
}

/*
 * Which of two idle engines helps a display: one that no USB-C port can use,
 * the lowest first, before one that a port may ask for. Of those the highest,
 * as a new display takes the lowest free engine.
 */
static inline bool dcp_peer_preferred(bool routed, u32 index, bool best_routed, u32 best)
{
	if (routed != best_routed)
		return !routed;
	return routed ? index > best : index < best;
}

/* What to do about a lent engine that a USB-C display asked for. */
enum dcp_peer_recall_step {
	DCP_PEER_RECALL_DONE,	/* nothing until the display on it leaves */
	DCP_PEER_RECALL_WAIT,	/* look again shortly */
	DCP_PEER_RECALL_FREE,	/* the pair has stopped: hand the engine over */
	DCP_PEER_RECALL_RETURN,	/* nobody wants it any more: lend it again */
};

/*
 * @reserved: still lent. @paired: both engines still drive the fast display.
 * @wanted: a display waits for it. @routed: a display has it. @busy: not idle
 * for another reason, such as a cable that has just gone.
 */
static inline enum dcp_peer_recall_step
dcp_peer_recall_step(bool reserved, bool paired, bool wanted, bool routed, bool busy)
{
	if (reserved)
		return !wanted ? DCP_PEER_RECALL_RETURN :
		       paired ? DCP_PEER_RECALL_WAIT : DCP_PEER_RECALL_FREE;
	if (routed)
		return DCP_PEER_RECALL_DONE;
	return wanted || busy ? DCP_PEER_RECALL_WAIT : DCP_PEER_RECALL_RETURN;
}

/* Whether to report a display unplugged for the desktop to set its mode again. */
enum dcp_peer_replug_step {
	DCP_PEER_REPLUG_NONE,
	DCP_PEER_REPLUG_HIDE,
	DCP_PEER_REPLUG_SHOW,
	DCP_PEER_REPLUG_FORGET,	/* not to be done, now or later */
};

/*
 * @hidden: it is reported unplugged. @done: its CRTC is off, or was to be by
 * now. @recalled: its second engine was asked back. @back: it is to be hidden
 * once more when it has a pair again. @fast: its mode needs a pair. @paired: it
 * has one. @alone: the machine may go to sleep without it (the lid is closed
 * and no other external display is connected), so it stays connected.
 */
static inline enum dcp_peer_replug_step
dcp_peer_replug_step(bool hidden, bool done, bool recalled, bool back, bool fast, bool paired,
		     bool alone)
{
	if (hidden)
		return done || alone ? DCP_PEER_REPLUG_SHOW : DCP_PEER_REPLUG_NONE;
	if (recalled)
		return !back && fast && !alone ? DCP_PEER_REPLUG_HIDE : DCP_PEER_REPLUG_NONE;
	if (!back || !paired)
		return DCP_PEER_REPLUG_NONE;
	return alone ? DCP_PEER_REPLUG_FORGET : DCP_PEER_REPLUG_HIDE;
}

#endif
