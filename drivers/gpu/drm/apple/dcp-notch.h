/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Runtime geometry of a built-in panel: its notch and its rounded bottom.
 *
 * A panel with a camera housing has apple,notch-height rows at its top that
 * are only partly visible.  One with rounded bottom corners has rows at its
 * bottom that the corners cut into (dcp_panel_bottom_rows()).  The panel
 * always runs its native timing; what changes is how much of it the OS draws
 * on:
 *
 *  - full: the mode covers the whole panel;
 *  - with an edge hidden, or both: the mode leaves out that edge's rows.  They
 *    are folded into the vertical blanking, so the timing (clock, totals,
 *    rate) is the same, and the frame is scanned out below the notch rows,
 *    above the bottom ones, or between the two; hidden rows stay black.
 *
 * All geometries of a timing are in the mode catalogue, so the mode a commit
 * carries chooses one, and switching between them needs no mode set on the
 * panel.  Which one is offered to userspace follows a policy for each edge
 * (its connector property, or the connector's sysfs attribute of the same
 * purpose; the boot loader chooses the notch's first value, and the bottom
 * starts shown) and, when no DRM master owns the device, the console: the
 * console never draws under the notch or into the corners.
 */
#ifndef APPLE_DCP_NOTCH_H
#define APPLE_DCP_NOTCH_H

#ifndef DCP_NOTCH_HOST
#include <drm/drm_modes.h>
#include <linux/types.h>
#endif

struct dcp_panel_cutout {
	u32 panel_width, panel_height;
	u32 x, y, width, height;
	u32 top_radius, bottom_radius;
};

struct dcp_panel_corner_radius {
	u32 top_left, top_right, bottom_right, bottom_left;
	bool valid;
};

struct dcp_panel_geometry {
	u32 panel_width, panel_height;
	struct dcp_panel_corner_radius corners;
	u32 corner_exponent;
	u32 cutout_join_left, cutout_join_right;
	u32 safe_top, safe_bottom, safe_left, safe_right;
	bool valid;
};

struct dcp_panel_rect {
	u32 x, y, width, height;
};

struct dcp_panel_safe_bands {
	u32 top_left_inset, top_right_inset;
	u32 bottom_left_inset, bottom_right_inset;
	struct dcp_panel_rect top_left;
	struct dcp_panel_rect top_right;
};

static inline bool dcp_panel_cutout_valid(const struct dcp_panel_cutout *cutout,
					 u32 notch_rows)
{
	u32 width = cutout->width;
	u32 height = cutout->height;

	return notch_rows && notch_rows < cutout->panel_height &&
	       width && height && cutout->x < cutout->panel_width &&
	       width <= cutout->panel_width - cutout->x &&
	       cutout->y < notch_rows && height <= notch_rows - cutout->y &&
	       cutout->top_radius <= width / 2 &&
	       cutout->bottom_radius <= width / 2 &&
	       cutout->top_radius <= height &&
	       cutout->bottom_radius <= height - cutout->top_radius &&
	       (cutout->y || !cutout->top_radius);
}

#define DCP_PANEL_MAX_CORNER_RADIUS 512U
#define DCP_PANEL_CORNER_EXPONENT_CIRCULAR 2000U
#define DCP_PANEL_CORNER_EXPONENT_MAX 10000U

static inline bool dcp_panel_corner_exponent_valid(u32 exp)
{
	return exp >= DCP_PANEL_CORNER_EXPONENT_CIRCULAR &&
	       exp <= DCP_PANEL_CORNER_EXPONENT_MAX;
}

static inline u32
dcp_panel_effective_corner_exponent(const struct dcp_panel_geometry *geo)
{
	return (geo && geo->corner_exponent) ?
	       geo->corner_exponent : DCP_PANEL_CORNER_EXPONENT_CIRCULAR;
}

static inline bool
dcp_panel_corner_radius_valid(const struct dcp_panel_corner_radius *corners,
			      u32 panel_width, u32 panel_height)
{
	if (!corners || !corners->valid)
		return false;
	if (panel_width && panel_height)
		return corners->top_left <= panel_width &&
		       corners->top_right <= panel_width - corners->top_left &&
		       corners->bottom_left <= panel_width &&
		       corners->bottom_right <= panel_width - corners->bottom_left &&
		       corners->top_left <= panel_height &&
		       corners->bottom_left <= panel_height - corners->top_left &&
		       corners->top_right <= panel_height &&
		       corners->bottom_right <= panel_height - corners->top_right;
	return corners->top_left <= DCP_PANEL_MAX_CORNER_RADIUS &&
	       corners->top_right <= DCP_PANEL_MAX_CORNER_RADIUS &&
	       corners->bottom_right <= DCP_PANEL_MAX_CORNER_RADIUS &&
	       corners->bottom_left <= DCP_PANEL_MAX_CORNER_RADIUS;
}

static inline bool
dcp_panel_cutout_join_valid(u32 join_left, u32 join_right,
			    const struct dcp_panel_cutout *cutout,
			    const struct dcp_panel_corner_radius *corners)
{
	u32 tl = (corners && corners->valid) ? corners->top_left : 0;
	u32 tr = (corners && corners->valid) ? corners->top_right : 0;
	u32 max_v, right_margin;

	if (!cutout || !cutout->width || cutout->y)
		return !join_left && !join_right;
	if (cutout->bottom_radius > cutout->height ||
	    cutout->x > cutout->panel_width ||
	    cutout->width > cutout->panel_width - cutout->x)
		return false;
	max_v = cutout->height - cutout->bottom_radius;
	right_margin = cutout->panel_width - cutout->x - cutout->width;
	return join_left <= max_v && join_right <= max_v &&
	       join_left <= cutout->x && tl <= cutout->x - join_left &&
	       join_right <= right_margin && tr <= right_margin - join_right;
}

static inline bool dcp_panel_corner_clears(u32 inset_a, u32 inset_b, u32 r)
{
	u64 dx, dy;

	if (!r || inset_a >= r || inset_b >= r)
		return true;
	dx = r - inset_a;
	dy = r - inset_b;
	return dx * dx + dy * dy <= (u64)r * r;
}

static inline void
dcp_panel_default_safe_insets(struct dcp_panel_geometry *geo, u32 notch_rows)
{
	u32 top = notch_rows;
	u32 bottom = 0;

	if (geo->corners.valid) {
		u32 top_r = geo->corners.top_left > geo->corners.top_right ?
			    geo->corners.top_left : geo->corners.top_right;
		u32 bot_r = geo->corners.bottom_left > geo->corners.bottom_right ?
			    geo->corners.bottom_left : geo->corners.bottom_right;

		if (top_r > top)
			top = top_r;
		bottom = bot_r;
	}
	geo->safe_top = top;
	geo->safe_bottom = bottom;
	geo->safe_left = 0;
	geo->safe_right = 0;
}

static inline bool
dcp_panel_safe_insets_valid(u32 top, u32 bottom, u32 left, u32 right,
			    u32 panel_width, u32 panel_height, u32 notch_rows,
			    const struct dcp_panel_corner_radius *corners)
{
	if (!panel_width || !panel_height ||
	    top < notch_rows || top >= panel_height ||
	    bottom >= panel_height - top ||
	    left >= panel_width || right >= panel_width - left)
		return false;
	if (corners && corners->valid) {
		if (!dcp_panel_corner_clears(top, left, corners->top_left) ||
		    !dcp_panel_corner_clears(top, right, corners->top_right) ||
		    !dcp_panel_corner_clears(bottom, right, corners->bottom_right) ||
		    !dcp_panel_corner_clears(bottom, left, corners->bottom_left))
			return false;
	}
	return true;
}

static inline bool
dcp_panel_geometry_valid(const struct dcp_panel_geometry *geo,
			 const struct dcp_panel_cutout *cutout, u32 notch_rows)
{
	if (!geo || !geo->valid || !geo->panel_width || !geo->panel_height)
		return false;
	if (cutout && cutout->width) {
		if (!dcp_panel_cutout_valid(cutout, notch_rows) ||
		    cutout->panel_width != geo->panel_width ||
		    cutout->panel_height != geo->panel_height)
			return false;
	}
	if (geo->corners.valid &&
	    !dcp_panel_corner_radius_valid(&geo->corners, geo->panel_width,
					   geo->panel_height))
		return false;
	if (geo->corner_exponent &&
	    !dcp_panel_corner_exponent_valid(geo->corner_exponent))
		return false;
	if (!dcp_panel_cutout_join_valid(geo->cutout_join_left,
					 geo->cutout_join_right,
					 cutout, &geo->corners))
		return false;
	return dcp_panel_safe_insets_valid(geo->safe_top, geo->safe_bottom,
					   geo->safe_left, geo->safe_right,
					   geo->panel_width, geo->panel_height,
					   notch_rows, &geo->corners);
}

static inline u32 dcp_isqrt_u64(u64 x)
{
	u64 op = x, res = 0, one = 1ULL << 62;

	while (one > op)
		one >>= 2;
	while (one) {
		if (op >= res + one) {
			op -= res + one;
			res = (res >> 1) + one;
		} else {
			res >>= 1;
		}
		one >>= 2;
	}
	return (u32)res;
}

/*
 * Minimum horizontal inset (in native pixels) so that a point at vertical
 * distance @y from a rounded corner edge of radius @radius clears the circular
 * corner arc (dcp_panel_corner_clears(y, inset, radius) is true). Because
 * apple,panel-corner-exponent defines an inscribed superellipse in
 * [0, R] x [0, R] with p >= 2.0 (u_x^p + u_y^p <= u_x^2 + u_y^2), this circular
 * inset is also a conservative clearance bound for every valid corner_exponent.
 */
static inline u32 dcp_panel_corner_x_inset(u32 radius, u32 y)
{
	if (!radius || y >= radius)
		return 0;
	if (!y)
		return radius;
	return radius - dcp_isqrt_u64((u64)y * (2ULL * radius - y));
}

/*
 * Derive per-edge corner clearance insets and unobstructed top-bar rectangles
 * (in full-panel native pixels) for the active scanout starting at @scanout_y,
 * and, if @bottom_hidden, ending above the rounded bottom corners.
 */
static inline void
dcp_panel_compute_safe_bands(const struct dcp_panel_geometry *geo,
			     const struct dcp_panel_cutout *cutout,
			     u32 notch_rows, u32 scanout_y, bool bottom_hidden,
			     struct dcp_panel_safe_bands *out)
{
	u32 tl, tr, br, bl;
	u32 band_end = 0, band_h, x_min, x_max;

	*out = (struct dcp_panel_safe_bands){};
	if (!geo || !geo->valid || !geo->panel_width || !geo->panel_height ||
	    scanout_y >= geo->panel_height)
		return;

	tl = geo->corners.valid ? geo->corners.top_left : 0;
	tr = geo->corners.valid ? geo->corners.top_right : 0;
	br = geo->corners.valid ? geo->corners.bottom_right : 0;
	bl = geo->corners.valid ? geo->corners.bottom_left : 0;

	out->top_left_inset = dcp_panel_corner_x_inset(tl, scanout_y);
	out->top_right_inset = dcp_panel_corner_x_inset(tr, scanout_y);
	out->bottom_left_inset = bottom_hidden ? 0 : bl;
	out->bottom_right_inset = bottom_hidden ? 0 : br;

	if (notch_rows > scanout_y)
		band_end = notch_rows;
	if (tl > band_end)
		band_end = tl;
	if (tr > band_end)
		band_end = tr;
	if (band_end > geo->panel_height)
		band_end = geo->panel_height;
	if (band_end <= scanout_y)
		return;

	band_h = band_end - scanout_y;
	x_min = out->top_left_inset;
	x_max = geo->panel_width > out->top_right_inset ?
		geo->panel_width - out->top_right_inset : 0;
	if (x_max <= x_min)
		return;

	if (cutout && cutout->width && cutout->height &&
	    (u64)cutout->y + cutout->height > scanout_y &&
	    cutout->y < band_end) {
		u32 cut_l = cutout->x > geo->cutout_join_left ?
			    cutout->x - geo->cutout_join_left : 0;
		u64 cut_r64 = (u64)cutout->x + cutout->width +
			      geo->cutout_join_right;
		u32 cut_r = cut_r64 > x_max ? x_max : (u32)cut_r64;

		if (cut_l > x_max)
			cut_l = x_max;
		if (cut_r < x_min)
			cut_r = x_min;
		if (cut_l > x_min) {
			out->top_left = (struct dcp_panel_rect){
				.x = x_min, .y = scanout_y,
				.width = cut_l - x_min, .height = band_h,
			};
		}
		if (x_max > cut_r) {
			out->top_right = (struct dcp_panel_rect){
				.x = cut_r, .y = scanout_y,
				.width = x_max - cut_r, .height = band_h,
			};
		}
	} else {
		out->top_left = (struct dcp_panel_rect){
			.x = x_min, .y = scanout_y,
			.width = x_max - x_min, .height = band_h,
		};
	}
}

static inline u32 dcp_panel_ppi(u32 panel_width, int width_mm)
{
	u64 num, den, ppi;

	if (!panel_width || width_mm <= 0)
		return 0;
	num = (u64)panel_width * 254ULL + (u64)width_mm * 5ULL;
	den = (u64)width_mm * 10ULL;
	ppi = num / den;
	return ppi > ~(u32)0 ? ~(u32)0 : (u32)ppi;
}

/* Values of the "notch" and "bottom corners" connector properties. */
enum dcp_notch_policy {
	DCP_NOTCH_HIDDEN = 0,
	DCP_NOTCH_SHOWN = 1,
};

/* The panel edges whose rows can be left out of the picture. */
enum dcp_edge {
	DCP_EDGE_TOP,		/* the notch rows */
	DCP_EDGE_BOTTOM,	/* the rows the rounded bottom corners cut into */
	DCP_NR_EDGES
};

/*
 * A geometry is the set of edges it hides: a mask of BIT(enum dcp_edge), 0
 * for the full panel.
 */
#define DCP_NR_GEOMETRIES	(1U << DCP_NR_EDGES)	/* host tests have no BIT() */

/* The rows each edge hides; 0: the panel has nothing to hide there. */
struct dcp_edges {
	u32 rows[DCP_NR_EDGES];
};

/* The geometry that hides everything the panel can hide. */
static inline u32 dcp_edges_all(const struct dcp_edges *edges)
{
	u32 edge, all = 0;

	for (edge = 0; edge < DCP_NR_EDGES; edge++)
		if (edges->rows[edge])
			all |= 1U << edge;
	return all;
}

/* The rows above the picture in the geometry @hidden. */
static inline u32 dcp_edges_top(const struct dcp_edges *edges, u32 hidden)
{
	return hidden & (1U << DCP_EDGE_TOP) ? edges->rows[DCP_EDGE_TOP] : 0;
}

/* The rows below the picture in the geometry @hidden. */
static inline u32 dcp_edges_bottom(const struct dcp_edges *edges, u32 hidden)
{
	return hidden & (1U << DCP_EDGE_BOTTOM) ? edges->rows[DCP_EDGE_BOTTOM] : 0;
}

/* All rows the geometry @hidden leaves out. */
static inline u32 dcp_edges_rows(const struct dcp_edges *edges, u32 hidden)
{
	return dcp_edges_top(edges, hidden) + dcp_edges_bottom(edges, hidden);
}

/*
 * The rows to hide at the bottom so that the picture ends in a straight line
 * with square corners: the fewest after which a corner arc of @radius takes
 * less than half a pixel off the picture's last row (62 pixels: 54 rows, not
 * the radius, whose last rows are straight to the eye).  With n rows hidden,
 * the last row's centre is n + 1/2 above the edge, and the arc is less than
 * 1/2 in from the side there if
 *
 *	(R - 1/2)^2 + (R - n - 1/2)^2 < R^2.
 *
 * Even, as mode heights are, and never as many as @notch_rows, so that the
 * height of a mode alone tells its geometry.
 */
static inline u32 dcp_panel_bottom_rows(const struct dcp_panel_corner_radius *corners,
					u32 notch_rows)
{
	u32 radius, rows = 0;

	if (!corners->valid)
		return 0;
	radius = corners->bottom_left > corners->bottom_right ?
		 corners->bottom_left : corners->bottom_right;
	if (radius > DCP_PANEL_MAX_CORNER_RADIUS)
		return 0;
	while (rows < radius) {
		u32 x = 2 * radius - 1, y = 2 * (radius - rows) - 1;

		if (x * x + y * y < 4 * radius * radius)
			break;
		rows++;
	}
	rows += rows & 1;
	return rows && rows == notch_rows ? rows + 2 : rows;
}

/*
 * Turn the full-panel @mode into its twin of the geometry @hidden.  The rows
 * hidden at the top go into the vertical sync pulse, the ones at the bottom
 * into the front porch.  Returns false if there is nothing to hide or the
 * mode has no room for it.
 */
static inline bool dcp_notch_free_mode(struct drm_display_mode *mode,
				       const struct dcp_edges *edges, u32 hidden)
{
	u32 rows = dcp_edges_rows(edges, hidden);

	if (!hidden || hidden & ~dcp_edges_all(edges) ||
	    mode->vdisplay <= (int)rows || mode->vsync_start < mode->vdisplay)
		return false;
	mode->vdisplay -= rows;
	mode->vsync_start -= dcp_edges_top(edges, hidden);
	return true;
}

/*
 * True if @a and @b are the geometries @hidden_a and @hidden_b of one timing.
 * DCP timings carry no skew or scan doubling, so those are not compared.
 */
static inline bool dcp_notch_same_timing(const struct drm_display_mode *a, u32 hidden_a,
					 const struct drm_display_mode *b, u32 hidden_b,
					 const struct dcp_edges *edges)
{
	return a->clock == b->clock &&
	       a->hdisplay == b->hdisplay &&
	       a->hsync_start == b->hsync_start &&
	       a->hsync_end == b->hsync_end &&
	       a->htotal == b->htotal &&
	       a->vdisplay + (int)dcp_edges_rows(edges, hidden_a) ==
	       b->vdisplay + (int)dcp_edges_rows(edges, hidden_b) &&
	       a->vsync_start + (int)dcp_edges_top(edges, hidden_a) ==
	       b->vsync_start + (int)dcp_edges_top(edges, hidden_b) &&
	       a->vsync_end == b->vsync_end &&
	       a->vtotal == b->vtotal &&
	       a->flags == b->flags;
}

/* The geometry @mode is of the full-panel mode @full; 0 if it is no twin of it. */
static inline u32 dcp_notch_twin_of(const struct drm_display_mode *full,
				    const struct drm_display_mode *mode,
				    const struct dcp_edges *edges)
{
	u32 hidden, all = dcp_edges_all(edges);

	for (hidden = 1; hidden < DCP_NR_GEOMETRIES; hidden++)
		if (!(hidden & ~all) &&
		    dcp_notch_same_timing(full, 0, mode, hidden, edges))
			return hidden;
	return 0;
}

/* True if @a and @b are two geometries of one timing. */
static inline bool dcp_notch_twins(const struct drm_display_mode *a,
				   const struct drm_display_mode *b,
				   const struct dcp_edges *edges)
{
	u32 ha, hb, all = dcp_edges_all(edges);

	for (ha = 0; ha < DCP_NR_GEOMETRIES; ha++)
		for (hb = 0; hb < DCP_NR_GEOMETRIES; hb++)
			if (ha != hb && !((ha | hb) & ~all) &&
			    dcp_notch_same_timing(a, ha, b, hb, edges))
				return true;
	return false;
}

/* The geometry a frame of @mode has on a panel @panel_rows high. */
static inline u32 dcp_notch_hidden(const struct drm_display_mode *mode,
				   u32 panel_rows, const struct dcp_edges *edges)
{
	u32 hidden, all = dcp_edges_all(edges);

	for (hidden = 1; hidden < DCP_NR_GEOMETRIES; hidden++)
		if (!(hidden & ~all) && panel_rows > dcp_edges_rows(edges, hidden) &&
		    mode->vdisplay == (int)(panel_rows - dcp_edges_rows(edges, hidden)))
			return hidden;
	return 0;
}

/* Rows to scan a frame of @mode out below: the notch rows if they are hidden. */
static inline u32 dcp_notch_offset(const struct drm_display_mode *mode,
				   u32 panel_rows, const struct dcp_edges *edges)
{
	return dcp_edges_top(edges, dcp_notch_hidden(mode, panel_rows, edges));
}

/*
 * The geometry userspace and the console are offered: the policy @hidden
 * while a DRM master (a compositor, a boot splash) owns the device, else the
 * one with every edge hidden, so that the text console never draws under the
 * notch or into a rounded corner.  A probe limited to @max_y rows (0: none)
 * that cannot take the policy's geometry gets the latter too, whoever owns
 * the device: it is the console's, whose surface has that size, so the size
 * in its screen info does not change with the compositor's geometry.
 */
static inline u32 dcp_notch_effective(const struct dcp_edges *edges, u32 hidden,
				      bool owned, u32 max_y, u32 panel_rows)
{
	u32 all = dcp_edges_all(edges);

	hidden &= all;
	if (!owned || (max_y && panel_rows &&
		       max_y + dcp_edges_rows(edges, hidden) < panel_rows))
		return all;
	return hidden;
}

/*
 * The physical height of the geometry @hidden: the panel's adj-height-mm for
 * the one without the notch rows if it gives one, else the full height scaled
 * by the rows.
 */
static inline int dcp_notch_free_mm(int height_mm, u32 adj_mm, u32 full_rows,
				    const struct dcp_edges *edges, u32 hidden)
{
	u32 rows = dcp_edges_rows(edges, hidden);

	if (hidden == 1U << DCP_EDGE_TOP && adj_mm)
		return adj_mm;
	if (!full_rows || rows >= full_rows)
		return height_mm;
	return (int)(((u64)height_mm * (full_rows - rows) + full_rows / 2) / full_rows);
}

#endif
