/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Pure Force Touch haptic waveform and threshold scaling helpers shared by
 * hid-magicmouse and its KUnit suite.
 */

#ifndef __HID_MAGICMOUSE_HAPTIC_H__
#define __HID_MAGICMOUSE_HAPTIC_H__

#include <linux/errno.h>
#include <linux/hid.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/soc/apple/actuator.h>
#include <linux/string.h>
#include <linux/types.h>

#define MAGICMOUSE_PRESS_THRESHOLD_DEFAULT		120
#define MAGICMOUSE_RELEASE_THRESHOLD_DEFAULT		75
#define MAGICMOUSE_DEEP_THRESHOLD_DEFAULT		500
#define MAGICMOUSE_DEEP_RELEASE_THRESHOLD_DEFAULT	350

#define MAGICMOUSE_SPI_PRESS_STRENGTH			0x28
#define MAGICMOUSE_SPI_PRESS_SOFTNESS			0xf0
#define MAGICMOUSE_SPI_DEEP_SOFTNESS			0xd0
#define MAGICMOUSE_MTP_FALLBACK_SOFTNESS		0x90

#define MAGICMOUSE_WF_HDR_LEN				3
#define MAGICMOUSE_WF_TONE_LEN				5

enum magicmouse_click_level {
	MAGICMOUSE_CLICK_LIGHT = 0,
	MAGICMOUSE_CLICK_MEDIUM = 1,
	MAGICMOUSE_CLICK_FIRM = 2,
};

static inline int magicmouse_parse_click_level(const char *val,
					       enum magicmouse_click_level *level)
{
	if (!val || !level)
		return -EINVAL;

	if (sysfs_streq(val, "light") || sysfs_streq(val, "0")) {
		*level = MAGICMOUSE_CLICK_LIGHT;
		return 0;
	}
	if (sysfs_streq(val, "medium") || sysfs_streq(val, "1")) {
		*level = MAGICMOUSE_CLICK_MEDIUM;
		return 0;
	}
	if (sysfs_streq(val, "firm") || sysfs_streq(val, "2")) {
		*level = MAGICMOUSE_CLICK_FIRM;
		return 0;
	}

	return -EINVAL;
}

static inline const char *
magicmouse_click_level_name(enum magicmouse_click_level level)
{
	switch (level) {
	case MAGICMOUSE_CLICK_LIGHT:
		return "light";
	case MAGICMOUSE_CLICK_FIRM:
		return "firm";
	case MAGICMOUSE_CLICK_MEDIUM:
	default:
		return "medium";
	}
}

static inline u8 magicmouse_haptic_scale(u8 base, unsigned int num,
					 unsigned int den)
{
	unsigned int scaled = DIV_ROUND_CLOSEST((unsigned int)base * num, den);

	return clamp_val(scaled, 1U, (unsigned int)U8_MAX);
}

/*
 * Deep-click strength relative to the actuator's normal press strength.
 * Across MTP and SPI Force Touch actuators a deep press sits near 1.375x of
 * the normal press rather than full-scale 0xff.
 */
static inline u8 magicmouse_haptic_deep_strength(u8 press_strength)
{
	return magicmouse_haptic_scale(press_strength, 11, 8);
}

static inline u8 magicmouse_haptic_apply_level(u8 base, u16 usage,
					       enum magicmouse_click_level level)
{
	switch (level) {
	case MAGICMOUSE_CLICK_LIGHT:
		return magicmouse_haptic_scale(base, 17, 20);
	case MAGICMOUSE_CLICK_FIRM:
		if (usage == (HID_HP_WAVEFORMRELEASE & HID_USAGE))
			return magicmouse_haptic_scale(base, 6, 5);
		return magicmouse_haptic_scale(base, 13, 10);
	case MAGICMOUSE_CLICK_MEDIUM:
	default:
		return base;
	}
}

static inline void
magicmouse_haptic_resolve_waveform(bool spi, u16 usage,
				   const u8 *fw_usage, const u8 *fw_press,
				   enum magicmouse_click_level level,
				   u8 override_strength, u8 override_softness,
				   u8 *strength, u8 *softness)
{
	bool deep = usage == (APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE);
	u8 base_strength;
	u8 base_softness;

	if (spi) {
		base_strength = deep ?
			magicmouse_haptic_deep_strength(MAGICMOUSE_SPI_PRESS_STRENGTH) :
			MAGICMOUSE_SPI_PRESS_STRENGTH;
		base_softness = deep ? MAGICMOUSE_SPI_DEEP_SOFTNESS :
				       MAGICMOUSE_SPI_PRESS_SOFTNESS;
	} else if (fw_usage) {
		base_strength = fw_usage[1];
		base_softness = fw_usage[2];
	} else if (deep && fw_press) {
		base_strength = magicmouse_haptic_deep_strength(fw_press[1]);
		base_softness = fw_press[2];
	} else {
		base_strength = U8_MAX;
		base_softness = MAGICMOUSE_MTP_FALLBACK_SOFTNESS;
	}

	*strength = magicmouse_haptic_apply_level(base_strength, usage, level);
	*softness = base_softness;

	if (override_strength)
		*strength = override_strength;
	if (override_softness)
		*softness = override_softness;
}

/*
 * Fill the strength, duration/softness, and optional per-tone amplitudes of
 * an MTP waveform body before sending it over output report 0x53. Each tone
 * record after the 3-byte header is 5 bytes: type, amplitude, delay, duration,
 * frequency. On Light, normal press tones are silenced and deep tones halved.
 */
static inline void magicmouse_haptic_shape_body(u8 *body, size_t len, u16 usage,
						u8 strength, u8 softness,
						enum magicmouse_click_level level)
{
	size_t off;

	if (len < MAGICMOUSE_WF_HDR_LEN)
		return;

	body[1] = strength;
	body[2] = softness;

	if (level != MAGICMOUSE_CLICK_LIGHT)
		return;
	if (len <= MAGICMOUSE_WF_HDR_LEN ||
	    (len - MAGICMOUSE_WF_HDR_LEN) % MAGICMOUSE_WF_TONE_LEN != 0)
		return;

	for (off = MAGICMOUSE_WF_HDR_LEN; off < len; off += MAGICMOUSE_WF_TONE_LEN) {
		if (usage == (HID_HP_WAVEFORMPRESS & HID_USAGE))
			body[off + 1] = 0;
		else if (usage == (APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE))
			body[off + 1] /= 2;
	}
}

static inline u16
magicmouse_haptic_threshold(u16 configured, bool explicit,
			    enum magicmouse_click_level level)
{
	if (explicit || !configured)
		return configured;

	switch (level) {
	case MAGICMOUSE_CLICK_LIGHT:
		return DIV_ROUND_CLOSEST((unsigned int)configured * 17, 20);
	case MAGICMOUSE_CLICK_FIRM:
		return DIV_ROUND_CLOSEST((unsigned int)configured * 13, 10);
	case MAGICMOUSE_CLICK_MEDIUM:
	default:
		return configured;
	}
}

#endif /* __HID_MAGICMOUSE_HAPTIC_H__ */
