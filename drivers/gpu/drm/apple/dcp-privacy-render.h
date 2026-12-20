/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef APPLE_DCP_PRIVACY_RENDER_H
#define APPLE_DCP_PRIVACY_RENDER_H

#include <linux/types.h>
#ifndef DCP_IND_USERSPACE
#include <linux/math.h>
#endif

#define DCP_PRIVACY_CAMERA		(1U << 0)
#define DCP_PRIVACY_HQ_MIC		(1U << 1)
#define DCP_PRIVACY_RAW_MIC		(1U << 2)

#define DCP_PRIVACY_MIN_SURFACE		32
#define DCP_PRIVACY_MAX_WIDTH		512
#define DCP_PRIVACY_MAX_HEIGHT		192
#define DCP_PRIVACY_BAR_WIDTH		320

#define DCP_PRIVACY_UNIT		16
#define DCP_PRIVACY_LINE		2
/* A crisp line with a one-pixel antialiased edge, no halo (Ryan 2026-12-10). */
#define DCP_PRIVACY_MARGIN		(DCP_PRIVACY_LINE + 1)
#define DCP_PRIVACY_BLEND_PERCENT	9
#define DCP_PRIVACY_TAPER		16

#define DCP_PRIVACY_GREEN		0x5fc481
#define DCP_PRIVACY_RED			0xcf5665
#define DCP_PRIVACY_ORANGE		0xd98847

#define DCP_PRIVACY_MIN_DOT_PT		6
#define DCP_PRIVACY_MAX_DOT_PT		32
#define DCP_PRIVACY_MIN_SPRITE_DIM	12
#define DCP_PRIVACY_MAX_SPRITE_WIDTH	256
#define DCP_PRIVACY_MAX_SPRITE_HEIGHT	128

struct dcp_privacy_palette {
	unsigned int camera;
	unsigned int hq_mic;
	unsigned int raw_mic;
};

static inline struct dcp_privacy_palette dcp_privacy_default_palette(void)
{
	return (struct dcp_privacy_palette){
		.camera = DCP_PRIVACY_GREEN,
		.hq_mic = DCP_PRIVACY_RED,
		.raw_mic = DCP_PRIVACY_ORANGE,
	};
}

struct dcp_privacy_corners {
	int top_left, top_right, bottom_right, bottom_left;
	bool valid;
};

struct dcp_privacy_sprite_place {
	/* Hardware swap surface rectangle in active-mode native scanout pixels. */
	int surf_x, surf_y, surf_w, surf_h;
	/* Blit offset of the uploaded sprite inside the hardware swap surface. */
	int off_x, off_y;
	/* Tight visible bounding box in active-mode native scanout pixels. */
	int vis_x, vis_y, vis_w, vis_h;
};

struct dcp_privacy_rect {
	int x, y;
	int width, height;
	int top_radius, bottom_radius;
};

struct dcp_privacy_layout {
	int x, y;
	int width, height;
	struct dcp_privacy_rect aperture;
	int top_flat, top_arc, side_start, side_length, bottom_arc, half_length;
	bool bar, closed;
};

static inline void dcp_privacy_measure_outline(struct dcp_privacy_layout *g)
{
	const struct dcp_privacy_rect *r = &g->aperture;
	int unit = DCP_PRIVACY_UNIT;
	int half_width = r->width * unit / 2;
	int top_radius = r->top_radius * unit;
	int bottom_radius = r->bottom_radius * unit;

	g->side_start = g->closed ? r->y * unit + top_radius : -g->y * unit;
	g->side_length = (r->y + r->height) * unit - bottom_radius - g->side_start;
	/* Approximate pi / 2 in fixed point for each quarter-circle length. */
	g->top_flat = g->closed ? half_width - top_radius : 0;
	g->top_arc = g->closed ? top_radius * 1608 / 1024 : 0;
	g->bottom_arc = bottom_radius * 1608 / 1024;
	g->half_length = g->top_flat + g->top_arc + g->side_length +
			 g->bottom_arc + half_width - bottom_radius;
}

/*
 * Coordinates are in native scanout pixels. An open notch starts above the
 * visible scanout, keeping its top edge outside the framebuffer.
 * For a cropped scanout, only the top strip below the aperture is visible.
 */
static inline bool
dcp_privacy_layout(int width, int height, int scanout_y, int notch_rows,
		   const struct dcp_privacy_rect *cutout, struct dcp_privacy_layout *g)
{
	int left, top, right, bottom;
	const int margin = DCP_PRIVACY_MARGIN;

	if (width < DCP_PRIVACY_MIN_SURFACE || height < DCP_PRIVACY_MIN_SURFACE ||
	    width > 16384 || height > 16384 ||
	    notch_rows < 0 || notch_rows >= height || scanout_y < 0 ||
	    (scanout_y && scanout_y != notch_rows))
		return false;

	if (cutout) {
		if (cutout->width <= 0 || cutout->height <= 0 ||
		    cutout->width > DCP_PRIVACY_MAX_WIDTH ||
		    cutout->height > DCP_PRIVACY_MAX_HEIGHT ||
		    cutout->x < 0 || cutout->x >= width || cutout->y < 0 ||
		    cutout->y >= notch_rows || cutout->width > width - cutout->x ||
		    cutout->height > notch_rows - cutout->y ||
		    cutout->top_radius < 0 || cutout->bottom_radius < 0 ||
		    cutout->top_radius > cutout->width / 2 ||
		    cutout->bottom_radius > cutout->width / 2 ||
		    cutout->top_radius > cutout->height ||
		    cutout->bottom_radius > cutout->height - cutout->top_radius ||
		    (!cutout->y && cutout->top_radius))
			return false;
		*g = (struct dcp_privacy_layout){ .aperture = *cutout, .bar = scanout_y != 0 };
	} else {
		int bar_width = width < DCP_PRIVACY_BAR_WIDTH ? width : DCP_PRIVACY_BAR_WIDTH;

		*g = (struct dcp_privacy_layout){
			.aperture = { .x = (width - bar_width) / 2, .width = bar_width },
			.bar = true,
		};
	}

	if (g->bar) {
		g->aperture.y = scanout_y ? 0 : notch_rows;
		g->aperture.height = 0;
	} else if (!g->aperture.y) {
		g->aperture.y -= margin;
		g->aperture.height += margin;
	} else {
		g->closed = true;
	}

	left = g->aperture.x - (g->bar ? 0 : margin);
	if (left < 0)
		left = 0;
	top = g->aperture.y - (g->bar ? 0 : margin);
	if (top < 0)
		top = 0;
	right = g->aperture.x + g->aperture.width;
	if (!g->bar)
		right += width - right < margin ? width - right : margin;
	bottom = g->aperture.y + g->aperture.height;
	bottom += height - bottom < margin ? height - bottom : margin;

	g->width = right - left;
	g->height = bottom - top;
	if (g->width < DCP_PRIVACY_MIN_SURFACE)
		g->width = DCP_PRIVACY_MIN_SURFACE;
	if (g->height < DCP_PRIVACY_MIN_SURFACE)
		g->height = DCP_PRIVACY_MIN_SURFACE;
	if (g->width > DCP_PRIVACY_MAX_WIDTH || g->height > DCP_PRIVACY_MAX_HEIGHT)
		return false;
	g->x = left < width - g->width ? left : width - g->width;
	g->y = top < height - g->height ? top : height - g->height;
	g->aperture.x -= g->x;
	g->aperture.y -= g->y;
	if (!g->bar)
		dcp_privacy_measure_outline(g);
	return true;
}

static inline int dcp_privacy_scale(int value, int limit)
{
	if (value <= 0)
		return 0;
	if (value >= limit)
		return 255;
	return (value * 255 + limit / 2) / limit;
}

static inline unsigned int
dcp_privacy_rgb_mix(unsigned int left, unsigned int right, unsigned int weight)
{
	unsigned int result = 0, shift;

	for (shift = 0; shift < 24; shift += 8) {
		unsigned int a = (left >> shift) & 255;
		unsigned int b = (right >> shift) & 255;

		result |= ((a * (255 - weight) + b * weight + 127) / 255) << shift;
	}
	return result;
}

static inline unsigned int
dcp_privacy_colour_palette(unsigned int mask, int along, int length, bool closed,
			   struct dcp_privacy_palette pal)
{
	unsigned int colours[3], count = 0, seams, i;
	int blend;

	if (mask & DCP_PRIVACY_HQ_MIC)
		colours[count++] = pal.hq_mic;
	if (mask & DCP_PRIVACY_RAW_MIC)
		colours[count++] = pal.raw_mic;
	if (mask & DCP_PRIVACY_CAMERA)
		colours[count++] = pal.camera;
	if (!count)
		return 0;
	if (count == 1)
		return colours[0];

	/* Share the transition length across the interior joins and the wrap. */
	seams = closed ? count : count - 1;
	blend = length * DCP_PRIVACY_BLEND_PERCENT / (200 * seams);

	if (closed && (along < blend || along > length - blend)) {
		int distance = along < blend ? along : along - length;

		return dcp_privacy_rgb_mix(colours[count - 1], colours[0],
					   dcp_privacy_scale(distance + blend, 2 * blend));
	}

	for (i = 1; i < count; i++) {
		int split = length * (int)i / (int)count;

		if (along <= split - blend)
			return colours[i - 1];
		if (along < split + blend)
			return dcp_privacy_rgb_mix(colours[i - 1], colours[i],
						   dcp_privacy_scale(along - split + blend, 2 * blend));
	}
	return colours[count - 1];
}

static inline unsigned int
dcp_privacy_colour(unsigned int mask, int along, int length, bool closed)
{
	return dcp_privacy_colour_palette(mask, along, length, closed,
					  dcp_privacy_default_palette());
}

/* The table is atan(i / 16) in units of 1/1024 of a quarter turn. */
static inline int dcp_privacy_arc_offset(int a, int b, int length)
{
	static const unsigned short angle[] = {
		0, 41, 81, 121, 160, 197, 234, 269, 302,
		334, 364, 393, 419, 445, 469, 491, 512,
	};
	unsigned int ratio, index, part, turn;
	int low = a < b ? a : b, high = a > b ? a : b;

	if (!high)
		return 0;
	ratio = low * 16384U / high;
	index = ratio >> 10;
	part = ratio & 1023;
	turn = angle[index];
	if (part)
		turn += (angle[index + 1] - turn) * part / 1024;
	if (a > b)
		turn = 1024 - turn;
	return length * turn / 1024;
}

/* Follow the exposed contour from the left end or top centre. */
static inline int dcp_privacy_outline_position(const struct dcp_privacy_layout *g,
					       int x, int y)
{
	const struct dcp_privacy_rect *r = &g->aperture;
	int unit = DCP_PRIVACY_UNIT, width = r->width * unit;
	int dx = x - r->x * unit, side_end = g->side_start + g->side_length;
	int side_offset = g->top_flat + g->top_arc;
	bool right = dx > width / 2;
	int along;

	if (right)
		dx = width - dx;

	if (g->closed && y < g->side_start) {
		int radius = r->top_radius * unit;

		along = dx >= radius ? width / 2 - dx :
			g->top_flat + dcp_privacy_arc_offset(radius - dx, g->side_start - y,
							    g->top_arc);
	} else if (y <= side_end) {
		along = side_offset + (y > g->side_start ? y - g->side_start : 0);
	} else {
		int radius = r->bottom_radius * unit;

		along = dx >= radius ? g->half_length - (width / 2 - dx) :
			side_offset + g->side_length +
			dcp_privacy_arc_offset(y - side_end, radius - dx, g->bottom_arc);
	}

	return right ? 2 * g->half_length - along : along;
}

/* Signed distance to a rounded rectangle, in sixteenths of a pixel. */
static inline int dcp_privacy_distance(const struct dcp_privacy_rect *r, int x, int y)
{
	const int unit = DCP_PRIVACY_UNIT;
	int left = r->x * unit, top = r->y * unit;
	int w = r->width * unit, h = r->height * unit;
	int dx = x - left, dy = y - top;
	int radius = dy < r->top_radius * unit ? r->top_radius : r->bottom_radius;
	int qx, qy;

	radius *= unit;
	qx = (dx > w - dx ? dx : w - dx) - w + radius;
	if (dy < r->top_radius * unit)
		qy = radius - dy;
	else
		qy = dy - h + radius;
	if (qx <= 0 || qy <= 0)
		return (qx > qy ? qx : qy) - radius;

	return (int)int_sqrt((unsigned long)qx * qx + (unsigned long)qy * qy) - radius;
}

static inline unsigned int
dcp_privacy_pixel_palette(const struct dcp_privacy_layout *g, unsigned int mask,
			  int x, int y, unsigned int intensity, bool premultiplied,
			  struct dcp_privacy_palette pal)
{
	const struct dcp_privacy_rect *r = &g->aperture;
	const int unit = DCP_PRIVACY_UNIT;
	const int line = DCP_PRIVACY_LINE * unit;
	int sx = x * unit + unit / 2, sy = y * unit + unit / 2;
	int along = sx - r->x * unit, span = r->width * unit;
	int distance, alpha, strength, alpha_edge;
	unsigned int rgb;

	if (!(mask & (DCP_PRIVACY_CAMERA | DCP_PRIVACY_HQ_MIC | DCP_PRIVACY_RAW_MIC)))
		return 0;
	if (g->bar) {
		if (along < 0 || along >= span || sy < r->y * unit)
			return 0;
		distance = sy - r->y * unit;
	} else {
		distance = dcp_privacy_distance(r, sx, sy);
	}

	/* The interior and the line are backed with black; nothing lies beyond the line. */
	alpha = dcp_privacy_scale(line + unit - distance, unit);
	if (g->bar) {
		int to_end = along < span - along ? along : span - along;

		alpha = alpha * dcp_privacy_scale(to_end, DCP_PRIVACY_TAPER * unit) / 255;
	}
	if (!alpha)
		return 0;

	/* Full strength across the line, antialiased one pixel at each edge. */
	strength = dcp_privacy_scale(distance + unit / 2, unit);
	alpha_edge = dcp_privacy_scale(line + unit / 2 - distance, unit);
	if (alpha_edge < strength)
		strength = alpha_edge;
	/* Dim the light without exposing text through the backing. */
	strength = (strength * intensity + 127) / 255;
	if (premultiplied)
		strength = (strength * alpha + 127) / 255;
	if (!strength)
		return (unsigned int)alpha << 24;
	if (!g->bar && (mask & (mask - 1))) {
		along = dcp_privacy_outline_position(g, sx, sy);
		span = 2 * g->half_length;
	}
	rgb = dcp_privacy_colour_palette(mask, along, span, g->closed, pal);
	return (unsigned int)alpha << 24 | dcp_privacy_rgb_mix(0, rgb, strength);
}

static inline unsigned int
dcp_privacy_pixel(const struct dcp_privacy_layout *g, unsigned int mask,
		  int x, int y, unsigned int intensity, bool premultiplied)
{
	return dcp_privacy_pixel_palette(g, mask, x, y, intensity, premultiplied,
					 dcp_privacy_default_palette());
}

/*
 * The dot (style dot, default next to a notch; Ryan 2026-12-09): one static
 * filled circle, 6 pt across, 8 pt right of the notch, centred in the top
 * bar. One source: solid. Two: left and right halves, a microphone left and
 * the camera right (both microphones: main left, low-power right). Three:
 * thirds of a conic from -20 degrees, main mic 0-80, low-power 120-200,
 * camera 240-320, blending between them. Colours meet in a soft band of 20 %
 * of the diameter. No glow, no backing, no outline.
 */
#define DCP_PRIVACY_DOT_PT		6
#define DCP_PRIVACY_DOT_GAP_PT		5
#define DCP_PRIVACY_DOT_BLEND_PERCENT	20
/* Pixels per point: 1 at about 110 ppi, 2 on the 2x panels (220-254 ppi). */
#define DCP_PRIVACY_PPI_PER_SCALE	110

struct dcp_privacy_dot {
	/* The image, in native scanout pixels. */
	int x, y, width, height;
	/* Centre and radius inside the image, in DCP_PRIVACY_UNIT. */
	int cx, cy, radius;
};

/* Panel pixels per point, from the panel's width in pixels and in millimetres. */
static inline int dcp_privacy_dot_scale(int width, int width_mm)
{
	int ppi, scale;

	if (width_mm <= 0)
		return 2;
	ppi = width * 254 / (width_mm * 10);
	scale = (ppi + DCP_PRIVACY_PPI_PER_SCALE / 2) / DCP_PRIVACY_PPI_PER_SCALE;
	return scale < 1 ? 1 : scale > 4 ? 4 : scale;
}

#define DCP_PRIVACY_DOT_EDGE_PT		2
#define DCP_PRIVACY_DOT_BAR_PT		32

static inline int dcp_privacy_clamp(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/*
 * Lay the dot out next to @cutout (notch or PROLED pill, native scanout
 * pixels, top bar @notch_rows tall) or centred in the top bar when @cutout
 * is NULL (basic panel or cropped scanout), moved by the desktop's hint
 * (@dx_pt, @dy_pt points). The hint is clamped: the dot stays wholly inside
 * the top bar, clear of any cutout and 2 pt from the panel's sides; a hint
 * into a cutout puts it beside the cutout on the nearer side. False when it
 * does not fit at all.
 */
static inline bool dcp_privacy_dot_layout(int width, int height, int notch_rows, int scale,
					  const struct dcp_privacy_rect *cutout,
					  int dx_pt, int dy_pt, struct dcp_privacy_dot *d)
{
	const int unit = DCP_PRIVACY_UNIT;
	int diameter, gap, bar, r, edge, min_cx, max_cx, cx, cy, left, top;

	if (scale < 1 || width < DCP_PRIVACY_MIN_SURFACE ||
	    height < DCP_PRIVACY_MIN_SURFACE || width > 16384 || height > 16384)
		return false;
	diameter = DCP_PRIVACY_DOT_PT * scale;
	gap = DCP_PRIVACY_DOT_GAP_PT * scale;
	if (diameter < 2)
		return false;
	r = diameter * unit / 2;
	edge = DCP_PRIVACY_DOT_EDGE_PT * scale * unit;
	min_cx = edge + r;
	max_cx = width * unit - edge - r;
	if (min_cx > max_cx)
		return false;
	if (cutout) {
		int cutout_bottom;

		if (cutout->width <= 0 || cutout->height <= 0 ||
		    cutout->x < 0 || cutout->y < 0 ||
		    cutout->x > width - cutout->width ||
		    cutout->y > height - cutout->height)
			return false;
		cutout_bottom = cutout->y + cutout->height;
		bar = notch_rows >= cutout_bottom ? notch_rows : cutout_bottom;
		if (bar > height || bar < diameter)
			return false;
		/* Centre in units, on the panel: right of the cutout, vertically centred. */
		cx = (cutout->x + cutout->width + gap) * unit + r + dx_pt * scale * unit;
		cy = (cutout->y ? (cutout->y * 2 + cutout->height) * unit / 2 : bar * unit / 2) +
		     dy_pt * scale * unit;
	} else {
		bar = notch_rows > 0 ? notch_rows : DCP_PRIVACY_DOT_BAR_PT * scale;
		if (bar > height)
			bar = height;
		if (bar < diameter)
			return false;
		/* No visible cutout: centred at the top of the panel, under the camera. */
		cx = width * unit / 2 + dx_pt * scale * unit;
		cy = bar * unit / 2 + dy_pt * scale * unit;
	}
	cy = dcp_privacy_clamp(cy, r, bar * unit - r);
	cx = dcp_privacy_clamp(cx, min_cx, max_cx);
	/* Never over a cutout: beside it, on the nearer side that has room. */
	if (cutout) {
		int lo = cutout->x * unit - r;
		int hi = (cutout->x + cutout->width) * unit + r;

		if (cx > lo && cx < hi) {
			bool left_side = cx - lo < hi - cx;

			if (left_side && lo < min_cx)
				left_side = false;
			if (!left_side && hi > max_cx)
				left_side = true;
			cx = left_side ? lo : hi;
			if (cx < min_cx || cx > max_cx)
				return false;
		}
	}
	/* One pixel of edge on each side, for the anti-aliased rim. */
	left = cx / unit - diameter / 2 - 1;
	top = cy / unit - diameter / 2 - 1;
	*d = (struct dcp_privacy_dot){
		.width = diameter + 2,
		.height = diameter + 2,
		.radius = diameter * unit / 2,
	};
	if (d->width < DCP_PRIVACY_MIN_SURFACE)
		d->width = DCP_PRIVACY_MIN_SURFACE;
	if (d->height < DCP_PRIVACY_MIN_SURFACE)
		d->height = DCP_PRIVACY_MIN_SURFACE;
	/* The image keeps its minimum size and stays on the panel; the dot sits in it. */
	left = dcp_privacy_clamp(left, 0, width - d->width);
	top = dcp_privacy_clamp(top, 0, height - d->height);
	d->x = left;
	d->y = top;
	d->cx = cx - left * unit;
	d->cy = cy - top * unit;
	return true;
}

/*
 * Visible bounding rectangle of @d in native scanout pixels, excluding any
 * DCP_PRIVACY_MIN_SURFACE transparent padding.
 */
static inline void dcp_privacy_dot_bounds(const struct dcp_privacy_dot *d,
					  int *x, int *y, int *w, int *h)
{
	int unit = DCP_PRIVACY_UNIT;
	int x0 = d->x + (d->cx - d->radius) / unit - 1;
	int y0 = d->y + (d->cy - d->radius) / unit - 1;
	int x1 = d->x + (d->cx + d->radius + unit - 1) / unit + 1;
	int y1 = d->y + (d->cy + d->radius + unit - 1) / unit + 1;

	if (x0 < d->x)
		x0 = d->x;
	if (y0 < d->y)
		y0 = d->y;
	if (x1 > d->x + d->width)
		x1 = d->x + d->width;
	if (y1 > d->y + d->height)
		y1 = d->y + d->height;
	*x = x0;
	*y = y0;
	*w = x1 - x0;
	*h = y1 - y0;
}

/*
 * atan2 in degrees (0-359), measured clockwise from straight up: the angle of
 * a CSS conic gradient. Integer only, within about 0.1 degree.
 */
static inline int dcp_privacy_conic_angle(int dx, int dy)
{
	/* Clockwise from up: x to the right, y up. */
	long long x = dy < 0 ? -(long long)dy : dy, y = dx < 0 ? -(long long)dx : dx;
	long long z, a;
	bool swap = y > x;
	int deg;

	if (!dx && !dy)
		return 0;
	/* z = min/max in Q14; atan(z) ~ 45z - z(z-1)(14.02 + 3.79z) degrees. */
	z = swap ? (x << 14) / y : (y << 14) / x;
	a = 45 * z - ((z * (z - (1 << 14))) >> 14) * (14020 + (3790 * z >> 14)) / 1000;
	deg = (int)((a + (1 << 13)) >> 14);
	if (swap)
		deg = 90 - deg;
	/* deg is the angle off the vertical axis, 0-90, towards the right. */
	if (dy > 0)
		deg = 180 - deg;	/* lower half */
	if (dx < 0)
		deg = 360 - deg;	/* left half */
	return deg % 360;
}

static inline unsigned int
dcp_privacy_dot_colour_palette(const struct dcp_privacy_dot *d,
			       unsigned int mask, int sx, int sy,
			       struct dcp_privacy_palette pal)
{
	unsigned int count = !!(mask & DCP_PRIVACY_CAMERA) + !!(mask & DCP_PRIVACY_HQ_MIC) +
			     !!(mask & DCP_PRIVACY_RAW_MIC);
	int band = 2 * d->radius * DCP_PRIVACY_DOT_BLEND_PERCENT / 100;

	if (count == 1)
		return mask & DCP_PRIVACY_CAMERA ? pal.camera :
		       mask & DCP_PRIVACY_HQ_MIC ? pal.hq_mic : pal.raw_mic;
	if (count == 2) {
		unsigned int left, right;

		if (mask & DCP_PRIVACY_CAMERA) {
			left = mask & DCP_PRIVACY_HQ_MIC ? pal.hq_mic : pal.raw_mic;
			right = pal.camera;
		} else {
			left = pal.hq_mic;
			right = pal.raw_mic;
		}
		return dcp_privacy_rgb_mix(left, right,
					   dcp_privacy_scale(sx - d->cx + band / 2, band));
	}
	/* Three: the conic, from -20 degrees. */
	{
		const struct { int from, to; unsigned int a, b; } stops[] = {
			{ 0, 80, pal.hq_mic, pal.hq_mic },
			{ 80, 120, pal.hq_mic, pal.raw_mic },
			{ 120, 200, pal.raw_mic, pal.raw_mic },
			{ 200, 240, pal.raw_mic, pal.camera },
			{ 240, 320, pal.camera, pal.camera },
			{ 320, 360, pal.camera, pal.hq_mic },
		};
		int angle = (dcp_privacy_conic_angle(sx - d->cx, sy - d->cy) + 20) % 360;
		unsigned int i;

		for (i = 0; i < 6; i++)
			if (angle < stops[i].to)
				return dcp_privacy_rgb_mix(stops[i].a, stops[i].b,
							   dcp_privacy_scale(angle - stops[i].from,
									     stops[i].to - stops[i].from));
		return pal.hq_mic;
	}
}

static inline unsigned int dcp_privacy_dot_colour(const struct dcp_privacy_dot *d,
						  unsigned int mask, int sx, int sy)
{
	return dcp_privacy_dot_colour_palette(d, mask, sx, sy,
					      dcp_privacy_default_palette());
}

static inline unsigned int dcp_privacy_dot_pixel_palette(const struct dcp_privacy_dot *d,
							 unsigned int mask, int x, int y,
							 bool premultiplied,
							 struct dcp_privacy_palette pal)
{
	const int unit = DCP_PRIVACY_UNIT;
	int sx = x * unit + unit / 2, sy = y * unit + unit / 2;
	long long dx = sx - d->cx, dy = sy - d->cy;
	int distance, alpha;
	unsigned int rgb;

	if (!(mask & (DCP_PRIVACY_CAMERA | DCP_PRIVACY_HQ_MIC | DCP_PRIVACY_RAW_MIC)))
		return 0;
	distance = (int)int_sqrt((unsigned long)(dx * dx + dy * dy));
	alpha = dcp_privacy_scale(d->radius - distance + unit / 2, unit);
	if (!alpha)
		return 0;
	rgb = dcp_privacy_dot_colour_palette(d, mask, sx, sy, pal);
	if (premultiplied)
		rgb = dcp_privacy_rgb_mix(0, rgb, alpha);
	return (unsigned int)alpha << 24 | rgb;
}

static inline unsigned int dcp_privacy_dot_pixel(const struct dcp_privacy_dot *d,
						 unsigned int mask, int x, int y,
						 bool premultiplied)
{
	return dcp_privacy_dot_pixel_palette(d, mask, x, y, premultiplied,
					     dcp_privacy_default_palette());
}

static inline bool dcp_privacy_corner_clears(int inset_a, int inset_b, int r)
{
	u64 dx, dy;

	if (r <= 0 || inset_a >= r || inset_b >= r)
		return true;
	if (inset_a < 0 || inset_b < 0)
		return false;
	dx = (u64)(r - inset_a);
	dy = (u64)(r - inset_b);
	return dx * dx + dy * dy <= (u64)r * (u64)r;
}

/*
 * Check that visible rectangle [rx, rx + rw) x [ry, ry + rh) lies strictly
 * inside active scanout [0, mode_w) x [0, mode_h), clear of any visible
 * camera cutout (including concave top-edge join fillets) and clear of all
 * four physical rounded display corners.
 */
static inline bool
dcp_privacy_rect_in_bounds(int mode_w, int mode_h, int scanout_y,
			   const struct dcp_privacy_rect *cutout,
			   int join_left, int join_right,
			   const struct dcp_privacy_corners *corners,
			   int rx, int ry, int rw, int rh)
{
	if (mode_w < DCP_PRIVACY_MIN_SURFACE || mode_h < DCP_PRIVACY_MIN_SURFACE ||
	    mode_w > 16384 || mode_h > 16384 || scanout_y < 0)
		return false;
	if (rx < 0 || ry < 0 || rw <= 0 || rh <= 0 ||
	    rw > mode_w - rx || rh > mode_h - ry)
		return false;
	if (cutout && !scanout_y && cutout->width > 0 && cutout->height > 0) {
		int cut_l = cutout->x > join_left ? cutout->x - join_left : 0;
		int cut_r = cutout->x + cutout->width + join_right;
		int cut_t = cutout->y;
		int cut_b = cutout->y + cutout->height;

		if (cut_r > mode_w)
			cut_r = mode_w;
		if (rx < cut_r && rx + rw > cut_l &&
		    ry < cut_b && ry + rh > cut_t)
			return false;
	}
	if (corners && corners->valid) {
		int top_y = scanout_y + ry;
		int right_in = mode_w - (rx + rw);
		int bottom_in = mode_h - (ry + rh);

		if (!dcp_privacy_corner_clears(top_y, rx, corners->top_left) ||
		    !dcp_privacy_corner_clears(top_y, right_in, corners->top_right) ||
		    !dcp_privacy_corner_clears(bottom_in, rx, corners->bottom_left) ||
		    !dcp_privacy_corner_clears(bottom_in, right_in, corners->bottom_right))
			return false;
	}
	return true;
}

/*
 * Lay out a dot with validated custom size (@dot_pt: 0 = default 6 pt, else
 * 6..32 pt) and either default top-bar placement or arbitrary on-screen
 * placement (@abs_place: top-left visible corner at @pos_x, @pos_y in active
 * native scanout pixels).
 */
static inline bool
dcp_privacy_custom_dot_layout(int width, int height, int scanout_y, int notch_rows,
			      int scale, const struct dcp_privacy_rect *cutout,
			      int join_left, int join_right,
			      const struct dcp_privacy_corners *corners,
			      int dot_pt, bool abs_place, int pos_x, int pos_y,
			      int dx_pt, int dy_pt, struct dcp_privacy_dot *d)
{
	const int unit = DCP_PRIVACY_UNIT;
	int eff_pt = dot_pt ?: DCP_PRIVACY_DOT_PT;
	int diameter, surf_w, surf_h, left, top;

	if (scale < 1 || scale > 4 ||
	    eff_pt < DCP_PRIVACY_MIN_DOT_PT || eff_pt > DCP_PRIVACY_MAX_DOT_PT ||
	    width < DCP_PRIVACY_MIN_SURFACE || height < DCP_PRIVACY_MIN_SURFACE ||
	    width > 16384 || height > 16384)
		return false;

	if (!abs_place && eff_pt == DCP_PRIVACY_DOT_PT)
		return dcp_privacy_dot_layout(width, height,
					      scanout_y ? 0 : notch_rows,
					      scale, scanout_y ? NULL : cutout,
					      dx_pt, dy_pt, d);

	diameter = eff_pt * scale;
	surf_w = diameter + 2;
	surf_h = diameter + 2;
	if (surf_w < DCP_PRIVACY_MIN_SURFACE)
		surf_w = DCP_PRIVACY_MIN_SURFACE;
	if (surf_h < DCP_PRIVACY_MIN_SURFACE)
		surf_h = DCP_PRIVACY_MIN_SURFACE;
	if (surf_w > DCP_PRIVACY_MAX_WIDTH || surf_h > DCP_PRIVACY_MAX_HEIGHT ||
	    surf_w > width || surf_h > height)
		return false;

	if (abs_place) {
		if (!dcp_privacy_rect_in_bounds(width, height, scanout_y,
						cutout, join_left, join_right,
						corners, pos_x, pos_y,
						diameter, diameter))
			return false;
		left = dcp_privacy_clamp(pos_x - 1, 0, width - surf_w);
		top = dcp_privacy_clamp(pos_y - 1, 0, height - surf_h);
		*d = (struct dcp_privacy_dot){
			.x = left,
			.y = top,
			.width = surf_w,
			.height = surf_h,
			.radius = diameter * unit / 2,
		};
		d->cx = pos_x * unit + d->radius - left * unit;
		d->cy = pos_y * unit + d->radius - top * unit;
		return true;
	}

	/* Default anchor with custom dot diameter > 6 pt. */
	{
		const struct dcp_privacy_rect *vis_cutout = scanout_y ? NULL : cutout;
		int gap = DCP_PRIVACY_DOT_GAP_PT * scale;
		int edge = DCP_PRIVACY_DOT_EDGE_PT * scale;
		int bar, tx, ty;

		if (vis_cutout) {
			int cbot = vis_cutout->y + vis_cutout->height;

			bar = notch_rows >= cbot ? notch_rows : cbot;
			if (bar < diameter)
				bar = diameter;
			if (bar > height)
				bar = height;
			tx = vis_cutout->x + vis_cutout->width + join_right + gap +
			     dx_pt * scale;
			ty = (vis_cutout->y ? vis_cutout->y + vis_cutout->height / 2 : bar / 2) -
			     diameter / 2 + dy_pt * scale;
		} else {
			bar = (!scanout_y && notch_rows > 0) ?
			      notch_rows : DCP_PRIVACY_DOT_BAR_PT * scale;
			if (bar < diameter)
				bar = diameter;
			if (bar > height)
				bar = height;
			tx = (width - diameter) / 2 + dx_pt * scale;
			ty = (bar - diameter) / 2 + dy_pt * scale;
		}
		if (edge + diameter > width - edge)
			return false;
		tx = dcp_privacy_clamp(tx, edge, width - edge - diameter);
		ty = dcp_privacy_clamp(ty, 0, bar - diameter);
		if (vis_cutout) {
			int cut_l = vis_cutout->x > join_left ? vis_cutout->x - join_left : 0;
			int cut_r = vis_cutout->x + vis_cutout->width + join_right;

			if (tx < cut_r && tx + diameter > cut_l &&
			    ty < vis_cutout->y + vis_cutout->height &&
			    ty + diameter > vis_cutout->y) {
				int left_x = cut_l - diameter;
				int right_x = cut_r;
				bool use_left = (tx - left_x) < (right_x - tx);

				if (use_left && left_x < edge)
					use_left = false;
				if (!use_left && right_x + diameter > width - edge)
					use_left = true;
				tx = use_left ? left_x : right_x;
			}
		}
		if (!dcp_privacy_rect_in_bounds(width, height, scanout_y,
						cutout, join_left, join_right,
						corners, tx, ty, diameter, diameter))
			return false;
		left = dcp_privacy_clamp(tx - 1, 0, width - surf_w);
		top = dcp_privacy_clamp(ty - 1, 0, height - surf_h);
		*d = (struct dcp_privacy_dot){
			.x = left,
			.y = top,
			.width = surf_w,
			.height = surf_h,
			.radius = diameter * unit / 2,
		};
		d->cx = tx * unit + d->radius - left * unit;
		d->cy = ty * unit + d->radius - top * unit;
		return true;
	}
}

/*
 * Validate and lay out a custom sprite buffer (@sprite_w x @sprite_h, with
 * tight opaque visible bbox @vis_x,@vis_y,@vis_w,@vis_h) on the active
 * scanout. Enforces scale-aware minimum visible dimensions, active-scanout
 * containment, cutout and rounded-corner clearance, and DCP minimum surface
 * padding.
 */
static inline bool
dcp_privacy_sprite_layout(int mode_w, int mode_h, int scanout_y, int notch_rows,
			  int scale, const struct dcp_privacy_rect *cutout,
			  int join_left, int join_right,
			  const struct dcp_privacy_corners *corners,
			  int sprite_w, int sprite_h,
			  int vis_x, int vis_y, int vis_w, int vis_h,
			  bool abs_place, int pos_x, int pos_y,
			  int dx_pt, int dy_pt,
			  struct dcp_privacy_sprite_place *out)
{
	int min_vis, surf_w, surf_h, tx, ty, sx, sy;

	if (scale < 1 || scale > 4 ||
	    mode_w < DCP_PRIVACY_MIN_SURFACE || mode_h < DCP_PRIVACY_MIN_SURFACE ||
	    mode_w > 16384 || mode_h > 16384 || scanout_y < 0)
		return false;
	if (sprite_w < DCP_PRIVACY_MIN_SPRITE_DIM || sprite_w > DCP_PRIVACY_MAX_SPRITE_WIDTH ||
	    sprite_h < DCP_PRIVACY_MIN_SPRITE_DIM || sprite_h > DCP_PRIVACY_MAX_SPRITE_HEIGHT)
		return false;
	min_vis = DCP_PRIVACY_DOT_PT * scale;
	if (min_vis < DCP_PRIVACY_MIN_SPRITE_DIM)
		min_vis = DCP_PRIVACY_MIN_SPRITE_DIM;
	if (vis_x < 0 || vis_y < 0 || vis_w < min_vis || vis_h < min_vis ||
	    vis_w > sprite_w - vis_x || vis_h > sprite_h - vis_y)
		return false;

	surf_w = sprite_w < DCP_PRIVACY_MIN_SURFACE ? DCP_PRIVACY_MIN_SURFACE : sprite_w;
	surf_h = sprite_h < DCP_PRIVACY_MIN_SURFACE ? DCP_PRIVACY_MIN_SURFACE : sprite_h;
	if (surf_w > DCP_PRIVACY_MAX_WIDTH || surf_h > DCP_PRIVACY_MAX_HEIGHT ||
	    surf_w > mode_w || surf_h > mode_h)
		return false;

	if (abs_place) {
		if (pos_x < 0 || pos_y < 0 ||
		    sprite_w > mode_w - pos_x || sprite_h > mode_h - pos_y)
			return false;
		tx = pos_x;
		ty = pos_y;
	} else {
		const struct dcp_privacy_rect *vis_cutout = scanout_y ? NULL : cutout;
		int gap = DCP_PRIVACY_DOT_GAP_PT * scale;
		int edge = DCP_PRIVACY_DOT_EDGE_PT * scale;
		int bar;

		if (vis_cutout) {
			int cbot = vis_cutout->y + vis_cutout->height;

			bar = notch_rows >= cbot ? notch_rows : cbot;
			if (bar < sprite_h)
				bar = sprite_h;
			if (bar > mode_h)
				bar = mode_h;
			tx = vis_cutout->x + vis_cutout->width + join_right + gap +
			     dx_pt * scale;
			ty = (vis_cutout->y ? vis_cutout->y + vis_cutout->height / 2 : bar / 2) -
			     sprite_h / 2 + dy_pt * scale;
		} else {
			bar = (!scanout_y && notch_rows > 0) ?
			      notch_rows : DCP_PRIVACY_DOT_BAR_PT * scale;
			if (bar < sprite_h)
				bar = sprite_h;
			if (bar > mode_h)
				bar = mode_h;
			tx = (mode_w - sprite_w) / 2 + dx_pt * scale;
			ty = (bar - sprite_h) / 2 + dy_pt * scale;
		}
		if (edge + sprite_w <= mode_w - edge)
			tx = dcp_privacy_clamp(tx, edge, mode_w - edge - sprite_w);
		else
			tx = dcp_privacy_clamp(tx, 0, mode_w - sprite_w);
		ty = dcp_privacy_clamp(ty, 0, bar - sprite_h);
		if (vis_cutout) {
			int cut_l = vis_cutout->x > join_left ? vis_cutout->x - join_left : 0;
			int cut_r = vis_cutout->x + vis_cutout->width + join_right;
			int vx = tx + vis_x;
			int vy = ty + vis_y;

			if (vx < cut_r && vx + vis_w > cut_l &&
			    vy < vis_cutout->y + vis_cutout->height &&
			    vy + vis_h > vis_cutout->y) {
				int left_tx = cut_l - vis_x - vis_w;
				int right_tx = cut_r - vis_x;
				bool use_left = (tx - left_tx) < (right_tx - tx);

				if (use_left && left_tx < 0)
					use_left = false;
				if (!use_left && right_tx + sprite_w > mode_w)
					use_left = true;
				tx = use_left ? left_tx : right_tx;
			}
		}
		if (tx < 0 || ty < 0 ||
		    sprite_w > mode_w - tx || sprite_h > mode_h - ty)
			return false;
	}

	if (!dcp_privacy_rect_in_bounds(mode_w, mode_h, scanout_y,
					cutout, join_left, join_right, corners,
					tx + vis_x, ty + vis_y, vis_w, vis_h))
		return false;

	sx = dcp_privacy_clamp(tx, 0, mode_w - surf_w);
	sy = dcp_privacy_clamp(ty, 0, mode_h - surf_h);
	if (out) {
		*out = (struct dcp_privacy_sprite_place){
			.surf_x = sx,
			.surf_y = sy,
			.surf_w = surf_w,
			.surf_h = surf_h,
			.off_x = tx - sx,
			.off_y = ty - sy,
			.vis_x = tx + vis_x,
			.vis_y = ty + vis_y,
			.vis_w = vis_w,
			.vis_h = vis_h,
		};
	}
	return true;
}

static inline unsigned int dcp_privacy_sprite_pixel(unsigned int argb,
						    bool premultiplied)
{
	unsigned int alpha = argb >> 24;
	unsigned int rgb = argb & 0xffffffU;

	if (!alpha)
		return 0;
	if (premultiplied && alpha < 255)
		rgb = dcp_privacy_rgb_mix(0, rgb, alpha);
	return (alpha << 24) | rgb;
}

static inline unsigned int dcp_privacy_luma(unsigned int r, unsigned int g,
					    unsigned int b)
{
	return (54 * r + 183 * g + 19 * b) >> 8;
}

static inline void dcp_privacy_transform_rgb(unsigned int rgb, const u64 *ctm,
					     const u16 *lut, unsigned int lut_len,
					     unsigned int lut_stride,
					     unsigned int out[3])
{
	unsigned int in[3] = { (rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff };
	unsigned int c, k;

	for (c = 0; c < 3; c++) {
		s64 sum = 0;

		for (k = 0; k < 3 && ctm; k++) {
			u64 m = ctm[c * 3 + k];
			u64 mag = m & ~(1ULL << 63);
			s64 term;

			/* Anything past 256.0 saturates the channel anyway. */
			if (mag > (1ULL << 40))
				mag = 1ULL << 40;
			term = (s64)((mag * in[k]) >> 32);
			sum += (m >> 63) ? -term : term;
		}
		if (!ctm)
			sum = in[c];
		out[c] = sum < 0 ? 0 : sum > 255 ? 255 : (unsigned int)sum;
		if (lut && lut_len)
			out[c] = lut[(out[c] * (lut_len - 1) + 127) / 255 * lut_stride + c] >> 8;
	}
}

/*
 * The CRTC colour matrix (and on desktop firmware the gamma table) apply
 * after blending, so they reach the indicator's slot too. Whether @rgb is
 * still visible through them: its luma keeps a quarter of what it had and
 * at least an eighth of full scale. @ctm is DRM's S31.32 sign-magnitude
 * matrix (NULL: identity); @lut holds @lut_len entries of 16-bit red, green,
 * blue at @lut_stride u16s apart (NULL: none).
 */
static inline bool dcp_privacy_colour_survives(unsigned int rgb, const u64 *ctm,
					       const u16 *lut, unsigned int lut_len,
					       unsigned int lut_stride)
{
	unsigned int in[3] = { (rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff };
	unsigned int out[3], c;

	dcp_privacy_transform_rgb(rgb, ctm, lut, lut_len, lut_stride, out);
	c = dcp_privacy_luma(out[0], out[1], out[2]);
	return c * 4 >= dcp_privacy_luma(in[0], in[1], in[2]) && c >= 32;
}

/* Every colour the indicator for @mask uses survives the CRTC colour stages. */
static inline bool dcp_privacy_palette_mask_survives(unsigned int mask,
						     struct dcp_privacy_palette pal,
						     const u64 *ctm,
						     const u16 *lut,
						     unsigned int lut_len,
						     unsigned int lut_stride)
{
	const struct { unsigned int bit, rgb; } colours[] = {
		{ DCP_PRIVACY_CAMERA, pal.camera },
		{ DCP_PRIVACY_HQ_MIC, pal.hq_mic },
		{ DCP_PRIVACY_RAW_MIC, pal.raw_mic },
	};
	unsigned int i;

	for (i = 0; i < 3; i++)
		if ((mask & colours[i].bit) &&
		    !dcp_privacy_colour_survives(colours[i].rgb, ctm, lut,
						 lut_len, lut_stride))
			return false;
	return true;
}

static inline bool dcp_privacy_mask_survives(unsigned int mask, const u64 *ctm,
					     const u16 *lut, unsigned int lut_len,
					     unsigned int lut_stride)
{
	return dcp_privacy_palette_mask_survives(mask, dcp_privacy_default_palette(),
						 ctm, lut, lut_len, lut_stride);
}

/*
 * Check that a validated custom sprite remains visible after the CRTC's CTM
 * and gamma LUT stages. Fast-paths when neither stage is active.
 */
static inline bool dcp_privacy_sprite_survives(const u32 *pixels,
					       unsigned int width,
					       unsigned int height,
					       unsigned int min_alpha,
					       bool has_internal_contrast,
					       const u64 *ctm,
					       const u16 *lut,
					       unsigned int lut_len,
					       unsigned int lut_stride)
{
	unsigned int i, total, solid = 0, surviving = 0;
	unsigned int min_out = 255, max_out = 0;

	if (!pixels || !width || !height)
		return false;
	if (!ctm && (!lut || !lut_len))
		return true;

	total = width * height;
	for (i = 0; i < total; i++) {
		unsigned int px = pixels[i];
		unsigned int alpha = px >> 24;
		unsigned int rgb = px & 0xffffffU;
		unsigned int in_luma, out_luma, out[3];

		if (alpha < min_alpha)
			continue;
		solid++;
		in_luma = dcp_privacy_luma((rgb >> 16) & 0xff, (rgb >> 8) & 0xff,
					   rgb & 0xff);
		dcp_privacy_transform_rgb(rgb, ctm, lut, lut_len, lut_stride, out);
		out_luma = dcp_privacy_luma(out[0], out[1], out[2]);
		if (out_luma < min_out)
			min_out = out_luma;
		if (out_luma > max_out)
			max_out = out_luma;
		if (out_luma * 4 >= in_luma && out_luma >= 32)
			surviving++;
	}

	if (!solid)
		return false;
	if (has_internal_contrast)
		return (u64)surviving * 5ULL >= solid && max_out >= min_out + 48;
	return (u64)surviving * 2ULL >= solid;
}

#endif /* APPLE_DCP_PRIVACY_RENDER_H */
