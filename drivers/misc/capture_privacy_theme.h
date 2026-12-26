/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Capture privacy indicator v3: pure theme and custom sprite validation rules.
 *
 * No locking and no kernel allocations here: capture_privacy.c runs these
 * checks before publishing any theme or sprite to display providers, and
 * capture_privacy_sm_test.c exercises them both in KUnit and as a standalone
 * host binary (-DCAPTURE_PRIVACY_USERSPACE).
 */
#ifndef CAPTURE_PRIVACY_THEME_H
#define CAPTURE_PRIVACY_THEME_H

#ifdef CAPTURE_PRIVACY_USERSPACE
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include "../../include/uapi/linux/capture_privacy.h"
#else
#include <linux/errno.h>
#include <linux/types.h>
#include <uapi/linux/capture_privacy.h>
#endif

struct cp_sprite_metrics {
	__u16 vis_x, vis_y, vis_w, vis_h;
	__u32 solid_pixels;
	__u8 min_luma, max_luma;
	bool has_internal_contrast;
	bool has_chromatic_vis;
};

/* BT.709 integer luma (0-255), matching dcp_privacy_luma(). */
static inline __u32 cp_rgb_luma(__u32 rgb)
{
	__u32 r = (rgb >> 16) & 0xffU;
	__u32 g = (rgb >> 8) & 0xffU;
	__u32 b = rgb & 0xffU;

	return (54U * r + 183U * g + 19U * b) >> 8;
}

static inline __u32 cp_rgb_chroma(__u32 rgb)
{
	__u32 r = (rgb >> 16) & 0xffU;
	__u32 g = (rgb >> 8) & 0xffU;
	__u32 b = rgb & 0xffU;
	__u32 hi = r > g ? (r > b ? r : b) : (g > b ? g : b);
	__u32 lo = r < g ? (r < b ? r : b) : (g < b ? g : b);

	return hi - lo;
}

/*
 * Single-colour visibility check: rejects black, white, dark UI backgrounds,
 * washed-out pastels and achromatic greys while admitting vivid theme colours.
 */
static inline bool cp_theme_color_valid(__u32 rgb)
{
	__u32 luma, chroma;

	if (rgb & ~0xffffffU)
		return false;
	luma = cp_rgb_luma(rgb);
	chroma = cp_rgb_chroma(rgb);
	return luma >= CAPTURE_PRIVACY_MIN_LUMA &&
	       luma <= CAPTURE_PRIVACY_MAX_LUMA &&
	       chroma >= CAPTURE_PRIVACY_MIN_CHROMA;
}

static inline int cp_theme_cfg_validate(const struct capture_privacy_theme_cfg *cfg)
{
	unsigned int i;

	if (!cfg)
		return -EINVAL;
	if (cfg->version != CAPTURE_PRIVACY_UAPI_VERSION)
		return -EINVAL;
	if (cfg->flags || cfg->sprite_mask)
		return -EINVAL;
	for (i = 0; i < 5; i++)
		if (cfg->reserved[i])
			return -EINVAL;
	if (cfg->style > CAPTURE_PRIVACY_THEME_STYLE_DOT)
		return -EINVAL;
	if (cfg->placement > CAPTURE_PRIVACY_PLACE_ABS)
		return -EINVAL;
	if (cfg->placement == CAPTURE_PRIVACY_PLACE_DEFAULT) {
		if (cfg->pos_x || cfg->pos_y)
			return -EINVAL;
	} else {
		if (cfg->style == CAPTURE_PRIVACY_THEME_STYLE_OUTLINE)
			return -EINVAL;
		if (cfg->pos_x > CAPTURE_PRIVACY_MAX_POS ||
		    cfg->pos_y > CAPTURE_PRIVACY_MAX_POS)
			return -EINVAL;
	}
	if (cfg->dot_size_pt &&
	    (cfg->dot_size_pt < CAPTURE_PRIVACY_MIN_DOT_PT ||
	     cfg->dot_size_pt > CAPTURE_PRIVACY_MAX_DOT_PT))
		return -EINVAL;
	if (cfg->camera_rgb && !cp_theme_color_valid(cfg->camera_rgb))
		return -EINVAL;
	if (cfg->mic_rgb && !cp_theme_color_valid(cfg->mic_rgb))
		return -EINVAL;
	if (cfg->mic_raw_rgb && !cp_theme_color_valid(cfg->mic_raw_rgb))
		return -EINVAL;
	return 0;
}

static inline bool
cp_sprite_upload_is_clear(const struct capture_privacy_sprite_upload *u)
{
	return !u->width && !u->height && !u->stride && !u->pixels && !u->format;
}

static inline int
cp_sprite_upload_header_valid(const struct capture_privacy_sprite_upload *u)
{
	__u32 min_stride;
	unsigned int i;

	if (!u)
		return -EINVAL;
	if (u->version != CAPTURE_PRIVACY_UAPI_VERSION)
		return -EINVAL;
	if (u->flags || u->reserved0)
		return -EINVAL;
	for (i = 0; i < 4; i++)
		if (u->reserved[i])
			return -EINVAL;
	if (u->slot >= CAPTURE_PRIVACY_SLOT_MAX)
		return -EINVAL;
	if (cp_sprite_upload_is_clear(u))
		return 0;
	if (u->format != CAPTURE_PRIVACY_FMT_ARGB8888 || !u->pixels)
		return -EINVAL;
	if (u->width < CAPTURE_PRIVACY_MIN_SPRITE_DIM ||
	    u->width > CAPTURE_PRIVACY_MAX_SPRITE_WIDTH ||
	    u->height < CAPTURE_PRIVACY_MIN_SPRITE_DIM ||
	    u->height > CAPTURE_PRIVACY_MAX_SPRITE_HEIGHT)
		return -EINVAL;
	if ((__u64)u->width * u->height > CAPTURE_PRIVACY_MAX_SPRITE_PIXELS)
		return -EINVAL;
	min_stride = u->width * 4U;
	if (u->stride &&
	    (u->stride < min_stride ||
	     u->stride > min_stride + CAPTURE_PRIVACY_MAX_SPRITE_STRIDE_PAD ||
	     (u->stride & 3U)))
		return -EINVAL;
	return 0;
}

/*
 * Validate a tightly packed straight-alpha ARGB8888 sprite buffer.
 *
 * Only pixels meeting CAPTURE_PRIVACY_MIN_ALPHA count toward visibility,
 * tight bounding box, coverage and contrast. A valid sprite must have:
 *   - tight visible bounds >= CAPTURE_PRIVACY_MIN_SPRITE_DIM in both axes;
 *   - at least CAPTURE_PRIVACY_MIN_SOLID_PIXELS opaque pixels and at least
 *     CAPTURE_PRIVACY_MIN_COVERAGE_PCT opaque coverage inside its tight bbox;
 *   - either strong internal two-tone contrast (>=10% dark, >=20% bright,
 *     luma spread >= 96) OR vivid mid-luminance chromatic visibility (>=50%
 *     of opaque pixels passing cp_theme_color_valid()).
 */
static inline int cp_sprite_validate(__u32 width, __u32 height,
				     const __u32 *pixels,
				     struct cp_sprite_metrics *out)
{
	__u32 x, y, min_x = width, max_x = 0, min_y = height, max_y = 0;
	__u32 solid = 0, dark = 0, bright = 0, chromatic = 0;
	__u32 min_luma = 255, max_luma = 0;
	__u32 vis_w, vis_h;
	bool internal_contrast, chromatic_vis;

	if (!pixels ||
	    width < CAPTURE_PRIVACY_MIN_SPRITE_DIM ||
	    width > CAPTURE_PRIVACY_MAX_SPRITE_WIDTH ||
	    height < CAPTURE_PRIVACY_MIN_SPRITE_DIM ||
	    height > CAPTURE_PRIVACY_MAX_SPRITE_HEIGHT ||
	    (__u64)width * height > CAPTURE_PRIVACY_MAX_SPRITE_PIXELS)
		return -EINVAL;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			__u32 px = pixels[y * width + x];
			__u32 alpha = px >> 24;
			__u32 rgb = px & 0xffffffU;
			__u32 luma, chroma;

			if (alpha < CAPTURE_PRIVACY_MIN_ALPHA)
				continue;
			solid++;
			if (x < min_x)
				min_x = x;
			if (x > max_x)
				max_x = x;
			if (y < min_y)
				min_y = y;
			if (y > max_y)
				max_y = y;

			luma = cp_rgb_luma(rgb);
			chroma = cp_rgb_chroma(rgb);
			if (luma < min_luma)
				min_luma = luma;
			if (luma > max_luma)
				max_luma = luma;
			if (luma <= CAPTURE_PRIVACY_CONTRAST_DARK_MAX)
				dark++;
			if (luma >= CAPTURE_PRIVACY_CONTRAST_BRIGHT_MIN)
				bright++;
			if (luma >= CAPTURE_PRIVACY_MIN_LUMA &&
			    luma <= CAPTURE_PRIVACY_MAX_LUMA &&
			    chroma >= CAPTURE_PRIVACY_MIN_CHROMA)
				chromatic++;
		}
	}

	if (solid < CAPTURE_PRIVACY_MIN_SOLID_PIXELS)
		return -EINVAL;

	vis_w = max_x - min_x + 1U;
	vis_h = max_y - min_y + 1U;
	if (vis_w < CAPTURE_PRIVACY_MIN_SPRITE_DIM ||
	    vis_h < CAPTURE_PRIVACY_MIN_SPRITE_DIM)
		return -EINVAL;
	if ((__u64)solid * 100ULL <
	    (__u64)vis_w * vis_h * CAPTURE_PRIVACY_MIN_COVERAGE_PCT)
		return -EINVAL;

	internal_contrast =
		max_luma >= min_luma + CAPTURE_PRIVACY_CONTRAST_SPREAD_MIN &&
		(__u64)dark * 10ULL >= solid &&
		(__u64)bright * 5ULL >= solid;
	chromatic_vis = (__u64)chromatic * 2ULL >= solid;
	if (!internal_contrast && !chromatic_vis)
		return -EINVAL;

	if (out) {
		*out = (struct cp_sprite_metrics){
			.vis_x = (__u16)min_x,
			.vis_y = (__u16)min_y,
			.vis_w = (__u16)vis_w,
			.vis_h = (__u16)vis_h,
			.solid_pixels = solid,
			.min_luma = (__u8)min_luma,
			.max_luma = (__u8)max_luma,
			.has_internal_contrast = internal_contrast,
			.has_chromatic_vis = chromatic_vis,
		};
	}
	return 0;
}

#endif /* CAPTURE_PRIVACY_THEME_H */
