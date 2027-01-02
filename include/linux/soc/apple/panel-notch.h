/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * The geometry of the built-in panel (its notch and rounded bottom corners
 * shown or hidden), as the display driver scans it out, for drivers whose
 * coordinates span the whole panel (the touch screen).
 *
 * The display driver publishes the panel's active rows and the rows above and
 * below the picture on every frame it swaps in; a reader takes the last published
 * state whenever it needs it.  Nothing published (no display driver, or not
 * bound yet) reads as a picture covering the whole panel.
 */
#ifndef _APPLE_PANEL_NOTCH_H
#define _APPLE_PANEL_NOTCH_H

#include <linux/kconfig.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/types.h>
#include <linux/wordpart.h>

/**
 * struct apple_panel_notch - what the built-in panel scans out
 * @panel_rows: active rows of the whole panel, notch rows included; 0: unknown
 * @top: panel rows above the picture: the notch rows while they are hidden,
 *	 0 while they are part of the picture
 * @bottom: panel rows below the picture: those the rounded bottom corners cut
 *	    into while they are hidden, else 0
 */
struct apple_panel_notch {
	u32 panel_rows;
	u32 top;
	u32 bottom;
};

/*
 * The record as one word, panel_rows high, then bottom and top, so that it is
 * written and read whole.  A geometry without a picture packs as nothing
 * published.
 */
static inline u64 apple_panel_notch_pack(u32 panel_rows, u32 top, u32 bottom)
{
	if (top > U16_MAX || bottom > U16_MAX || top + bottom >= panel_rows)
		return 0;
	return (u64)panel_rows << 32 | bottom << 16 | top;
}

static inline struct apple_panel_notch apple_panel_notch_unpack(u64 state)
{
	return (struct apple_panel_notch){
		.panel_rows = upper_32_bits(state),
		.top = lower_32_bits(state) & U16_MAX,
		.bottom = lower_32_bits(state) >> 16,
	};
}

#if IS_ENABLED(CONFIG_APPLE_PANEL_NOTCH)
void apple_panel_notch_publish(u32 panel_rows, u32 top, u32 bottom);
struct apple_panel_notch apple_panel_notch_get(void);
#else
static inline void apple_panel_notch_publish(u32 panel_rows, u32 top, u32 bottom) { }

static inline struct apple_panel_notch apple_panel_notch_get(void)
{
	return (struct apple_panel_notch){ };
}
#endif

/**
 * struct apple_panel_band - the hidden parts of an axis that spans the panel
 * @top: positions hidden at its start, above the picture
 * @bottom: positions hidden at its end, below the picture
 */
struct apple_panel_band {
	u32 top;
	u32 bottom;
};

/*
 * The hidden bands of an axis of @size positions that spans the whole panel
 * with 0 at the top; none if the picture covers the whole panel.
 */
static inline struct apple_panel_band
apple_panel_notch_band(const struct apple_panel_notch *n, u32 size)
{
	struct apple_panel_band band = { };

	if (!n->panel_rows || n->top >= n->panel_rows ||
	    n->bottom >= n->panel_rows - n->top || size < 2)
		return band;
	band.top = div_u64((u64)n->top * size + n->panel_rows / 2, n->panel_rows);
	band.bottom = div_u64((u64)n->bottom * size + n->panel_rows / 2, n->panel_rows);
	if (band.top + band.bottom >= size - 1)
		return (struct apple_panel_band){ };
	return band;
}

/*
 * Map @y, on an axis of @size positions that spans the whole panel with 0 at
 * the top, onto the picture between the hidden bands @band: the picture's
 * first row goes to 0 and its last one to @size - 1, so the whole axis covers
 * the picture alone.  Returns false for a @y inside a band; *@out is then the
 * picture's edge there.
 */
static inline bool apple_panel_notch_map(const struct apple_panel_band *band,
					 u32 size, u32 y, u32 *out)
{
	u32 last, span;

	if ((!band->top && !band->bottom) || band->top + band->bottom >= size - 1) {
		*out = y;
		return true;
	}
	if (y < band->top) {
		*out = 0;
		return false;
	}
	last = size - 1 - band->bottom;
	if (y > last) {
		*out = size - 1;
		/* Past the axis's end is its last position, hidden or not. */
		return !band->bottom;
	}
	span = last - band->top;
	*out = div_u64((u64)(y - band->top) * (size - 1) + span / 2, span);
	return true;
}

#endif
