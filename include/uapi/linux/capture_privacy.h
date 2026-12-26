/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Userspace API for /dev/capture-privacy: kernel-enforced safe theming and
 * custom sprite upload for the capture privacy indicator (v3).
 */
#ifndef _UAPI_LINUX_CAPTURE_PRIVACY_H
#define _UAPI_LINUX_CAPTURE_PRIVACY_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define CAPTURE_PRIVACY_UAPI_VERSION		1

/* Pixel format for uploaded sprites: straight-alpha ARGB8888 (0xAARRGGBB). */
#define CAPTURE_PRIVACY_FMT_ARGB8888		1

/* Indicator sprite slots (matching active capture states). */
#define CAPTURE_PRIVACY_SLOT_CAMERA		0
#define CAPTURE_PRIVACY_SLOT_MIC		1
#define CAPTURE_PRIVACY_SLOT_MIC_RAW		2
#define CAPTURE_PRIVACY_SLOT_BOTH		3
#define CAPTURE_PRIVACY_SLOT_MAX		4

/* Placement modes. */
#define CAPTURE_PRIVACY_PLACE_DEFAULT		0
#define CAPTURE_PRIVACY_PLACE_ABS		1

/* Style overrides (matching capture_privacy.style). */
#define CAPTURE_PRIVACY_THEME_STYLE_KEEP	0
#define CAPTURE_PRIVACY_THEME_STYLE_AUTO	1
#define CAPTURE_PRIVACY_THEME_STYLE_OUTLINE	2
#define CAPTURE_PRIVACY_THEME_STYLE_DOT		3

/* Kernel-enforced validation bounds (also returned by GET_CAPS). */
#define CAPTURE_PRIVACY_MIN_DOT_PT		6
#define CAPTURE_PRIVACY_MAX_DOT_PT		32
#define CAPTURE_PRIVACY_MIN_SPRITE_DIM		12
#define CAPTURE_PRIVACY_MAX_SPRITE_WIDTH	256
#define CAPTURE_PRIVACY_MAX_SPRITE_HEIGHT	128
#define CAPTURE_PRIVACY_MAX_SPRITE_PIXELS	16384
#define CAPTURE_PRIVACY_MAX_SPRITE_STRIDE_PAD	256
#define CAPTURE_PRIVACY_MAX_POS			16383
#define CAPTURE_PRIVACY_MIN_ALPHA		204
#define CAPTURE_PRIVACY_MIN_SOLID_PIXELS	64
#define CAPTURE_PRIVACY_MIN_COVERAGE_PCT	20
#define CAPTURE_PRIVACY_MIN_LUMA		60
#define CAPTURE_PRIVACY_MAX_LUMA		215
#define CAPTURE_PRIVACY_MIN_CHROMA		48
#define CAPTURE_PRIVACY_CONTRAST_DARK_MAX	48
#define CAPTURE_PRIVACY_CONTRAST_BRIGHT_MIN	140
#define CAPTURE_PRIVACY_CONTRAST_SPREAD_MIN	96

/**
 * struct capture_privacy_caps - kernel-enforced limits and active panel bounds.
 * @version: UAPI version (CAPTURE_PRIVACY_UAPI_VERSION).
 * @flags: Reserved, always 0.
 * @min_dot_pt: Minimum dot diameter in points.
 * @max_dot_pt: Maximum dot diameter in points.
 * @min_sprite_dim: Minimum visible sprite width and height in pixels.
 * @max_sprite_width: Maximum sprite buffer width in pixels.
 * @max_sprite_height: Maximum sprite buffer height in pixels.
 * @max_sprite_pixels: Maximum total pixels (width * height) per sprite.
 * @min_alpha: Minimum alpha (0-255) for a pixel to count as visible/opaque.
 * @min_solid_pixels: Minimum count of pixels meeting @min_alpha.
 * @min_coverage_pct: Minimum opaque coverage percentage inside visible bbox.
 * @min_luma: Minimum BT.709 luma (0-255) for single-colour visibility.
 * @max_luma: Maximum BT.709 luma (0-255) for single-colour visibility.
 * @min_chroma: Minimum RGB channel spread (max - min) for chromatic visibility.
 * @panel_width: Active scanout width in native pixels, or 0 if unavailable.
 * @panel_height: Active scanout height in native pixels, or 0 if unavailable.
 * @panel_scale: Native pixels per point (e.g. 2 on Retina), or 0 if unknown.
 * @reserved: Reserved for future use, always 0.
 */
struct capture_privacy_caps {
	__u32 version;
	__u32 flags;
	__u32 min_dot_pt;
	__u32 max_dot_pt;
	__u32 min_sprite_dim;
	__u32 max_sprite_width;
	__u32 max_sprite_height;
	__u32 max_sprite_pixels;
	__u32 min_alpha;
	__u32 min_solid_pixels;
	__u32 min_coverage_pct;
	__u32 min_luma;
	__u32 max_luma;
	__u32 min_chroma;
	__u32 panel_width;
	__u32 panel_height;
	__u32 panel_scale;
	__u32 reserved[5];
};

/**
 * struct capture_privacy_theme_cfg - validated indicator theming parameters.
 * @version: Must be CAPTURE_PRIVACY_UAPI_VERSION.
 * @flags: Reserved, must be 0.
 * @style: CAPTURE_PRIVACY_THEME_STYLE_*.
 * @placement: CAPTURE_PRIVACY_PLACE_DEFAULT or CAPTURE_PRIVACY_PLACE_ABS.
 * @pos_x: Absolute X coordinate in active-mode native scanout pixels (0 when default).
 * @pos_y: Absolute Y coordinate in active-mode native scanout pixels (0 when default).
 * @dot_size_pt: Custom dot diameter in points (0 = default 6 pt, else [6, 32]).
 * @camera_rgb: 0x00RRGGBB camera colour (0 = built-in default).
 * @mic_rgb: 0x00RRGGBB main microphone colour (0 = built-in default).
 * @mic_raw_rgb: 0x00RRGGBB low-power microphone colour (0 = built-in default).
 * @sprite_mask: Output only on GET_THEME: bitmask of populated sprite slots (must be 0 on SET).
 * @reserved: Reserved, must be 0.
 */
struct capture_privacy_theme_cfg {
	__u32 version;
	__u32 flags;
	__u32 style;
	__u32 placement;
	__u32 pos_x;
	__u32 pos_y;
	__u32 dot_size_pt;
	__u32 camera_rgb;
	__u32 mic_rgb;
	__u32 mic_raw_rgb;
	__u32 sprite_mask;
	__u32 reserved[5];
};

/**
 * struct capture_privacy_sprite_upload - upload or clear a custom ARGB8888 sprite.
 * @version: Must be CAPTURE_PRIVACY_UAPI_VERSION.
 * @flags: Reserved, must be 0.
 * @slot: Target CAPTURE_PRIVACY_SLOT_*.
 * @format: CAPTURE_PRIVACY_FMT_ARGB8888 (or 0 when clearing a slot).
 * @width: Sprite width in pixels (0 to clear slot).
 * @height: Sprite height in pixels (0 to clear slot).
 * @stride: Row stride in bytes (0 = tightly packed width * 4, else >= width * 4).
 * @reserved0: Reserved, must be 0.
 * @pixels: Userspace pointer to straight-alpha ARGB8888 pixel rows (0 to clear).
 * @reserved: Reserved, must be 0.
 */
struct capture_privacy_sprite_upload {
	__u32 version;
	__u32 flags;
	__u32 slot;
	__u32 format;
	__u32 width;
	__u32 height;
	__u32 stride;
	__u32 reserved0;
	__u64 pixels;
	__u32 reserved[4];
};

#define CAPTURE_PRIVACY_IOC_MAGIC		0xBB
#define CAPTURE_PRIVACY_IOC_GET_CAPS \
	_IOR(CAPTURE_PRIVACY_IOC_MAGIC, 0x01, struct capture_privacy_caps)
#define CAPTURE_PRIVACY_IOC_GET_THEME \
	_IOR(CAPTURE_PRIVACY_IOC_MAGIC, 0x02, struct capture_privacy_theme_cfg)
#define CAPTURE_PRIVACY_IOC_SET_THEME \
	_IOW(CAPTURE_PRIVACY_IOC_MAGIC, 0x03, struct capture_privacy_theme_cfg)
#define CAPTURE_PRIVACY_IOC_SET_SPRITE \
	_IOW(CAPTURE_PRIVACY_IOC_MAGIC, 0x04, struct capture_privacy_sprite_upload)
#define CAPTURE_PRIVACY_IOC_RESET_THEME \
	_IO(CAPTURE_PRIVACY_IOC_MAGIC, 0x05)

#endif /* _UAPI_LINUX_CAPTURE_PRIVACY_H */
