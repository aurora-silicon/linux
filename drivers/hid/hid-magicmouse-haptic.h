/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Pure Force Touch haptic waveform and threshold scaling helpers shared by
 * hid-magicmouse and its KUnit suite.
 */

#ifndef __HID_MAGICMOUSE_HAPTIC_H__
#define __HID_MAGICMOUSE_HAPTIC_H__

#include <linux/errno.h>
#include <linux/hid.h>
#include <linux/limits.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/soc/apple/actuator.h>
#include <linux/string.h>
#include <linux/types.h>

#define MAGICMOUSE_PRESS_THRESHOLD_DEFAULT		120
#define MAGICMOUSE_RELEASE_THRESHOLD_DEFAULT		75
#define MAGICMOUSE_DEEP_THRESHOLD_DEFAULT		500
#define MAGICMOUSE_DEEP_RELEASE_THRESHOLD_DEFAULT	350

/*
 * Multi-finger clicks distribute force across contacts, while light 3-5 finger
 * taps and swipes can sum small per-finger forces past the single-finger press
 * threshold. Sum only the two strongest non-palm contacts in a frame and
 * require 1.5x the single-finger press threshold for a collective Stage 1
 * click (180 at 120, releasing at 113 for 75). This preserves 2-finger
 * secondary clicks (including with a resting third finger), 3-finger middle
 * clicks, and 4-finger clicks while rejecting light multi-finger gestures.
 * magicmouse_haptic_force_step() also floors collective_thr above
 * 2 * eff_release_thr so releasing a single-finger click cannot bounce into a
 * collective click for any user-configured threshold pair.
 */
#define MAGICMOUSE_COLLECTIVE_THRESHOLD_NUM		3
#define MAGICMOUSE_COLLECTIVE_THRESHOLD_DEN		2

/*
 * First-order integer EMA (1/4 previous + 3/4 new, rounded) suppresses
 * single-frame (8 ms at 125 Hz) tap-impact spikes while keeping deliberate
 * presses within 1-2 frames and converging cleanly to zero on release.
 */
#define MAGICMOUSE_FORCE_EMA_PREV_NUM			1
#define MAGICMOUSE_FORCE_EMA_NEW_NUM			3
#define MAGICMOUSE_FORCE_EMA_DEN			4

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

	if (!strength || !softness)
		return;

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
 * frequency.
 *
 * When @strength is zero, all tones are muted. On Light, normal press tones
 * are silenced and deep tones halved. On Firm, non-zero tones scale
 * proportionally with the base amplitude (13/10 for press/deep, 6/5 for
 * release).
 */
static inline void magicmouse_haptic_shape_body(u8 *body, size_t len, u16 usage,
						u8 strength, u8 softness,
						enum magicmouse_click_level level)
{
	size_t off;

	if (!body || len < MAGICMOUSE_WF_HDR_LEN)
		return;

	body[1] = strength;
	body[2] = softness;

	if (len <= MAGICMOUSE_WF_HDR_LEN ||
	    (len - MAGICMOUSE_WF_HDR_LEN) % MAGICMOUSE_WF_TONE_LEN != 0)
		return;

	for (off = MAGICMOUSE_WF_HDR_LEN; off < len; off += MAGICMOUSE_WF_TONE_LEN) {
		u8 amp = body[off + 1];

		if (!amp)
			continue;

		if (!strength) {
			body[off + 1] = 0;
			continue;
		}

		if (level == MAGICMOUSE_CLICK_LIGHT) {
			if (usage == (HID_HP_WAVEFORMPRESS & HID_USAGE))
				body[off + 1] = 0;
			else if (usage == (APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE))
				body[off + 1] = amp / 2;
		} else if (level == MAGICMOUSE_CLICK_FIRM) {
			if (usage == (HID_HP_WAVEFORMRELEASE & HID_USAGE))
				body[off + 1] = magicmouse_haptic_scale(amp, 6, 5);
			else
				body[off + 1] = magicmouse_haptic_scale(amp, 13, 10);
		}
	}
}

static inline u16
magicmouse_haptic_threshold(u16 configured, bool explicit,
			    enum magicmouse_click_level level)
{
	unsigned int scaled;

	if (explicit || !configured)
		return configured;

	switch (level) {
	case MAGICMOUSE_CLICK_LIGHT:
		scaled = DIV_ROUND_CLOSEST((unsigned int)configured * 17, 20);
		break;
	case MAGICMOUSE_CLICK_FIRM:
		scaled = DIV_ROUND_CLOSEST((unsigned int)configured * 13, 10);
		break;
	case MAGICMOUSE_CLICK_MEDIUM:
	default:
		return configured;
	}

	return (u16)min_t(unsigned int, scaled, U16_MAX);
}

static inline u16 magicmouse_haptic_collective_threshold(u16 press_thr)
{
	unsigned int scaled;

	if (!press_thr)
		return 0;

	scaled = DIV_ROUND_CLOSEST((unsigned int)press_thr *
				   MAGICMOUSE_COLLECTIVE_THRESHOLD_NUM,
				   MAGICMOUSE_COLLECTIVE_THRESHOLD_DEN);
	return (u16)min_t(unsigned int, scaled, U16_MAX);
}

struct magicmouse_force_sample {
	u32 max_pressure;
	u32 second_pressure;
	u8 active_fingers;
};

struct magicmouse_force_state {
	u32 filt_max;
	u32 filt_top2;
	bool button_down;
	bool deep_down;
	bool collective;
};

enum magicmouse_click_event {
	MAGICMOUSE_CLICK_NONE = 0,
	MAGICMOUSE_CLICK_PRESS,
	MAGICMOUSE_CLICK_RELEASE,
	MAGICMOUSE_CLICK_DEEP_PRESS,
	MAGICMOUSE_CLICK_DEEP_RELEASE,
};

static inline void magicmouse_force_reset(struct magicmouse_force_state *st)
{
	if (!st)
		return;

	st->filt_max = 0;
	st->filt_top2 = 0;
	st->button_down = false;
	st->deep_down = false;
	st->collective = false;
}

static inline void
magicmouse_force_sample_add(struct magicmouse_force_sample *sample, int raw)
{
	u32 p = raw > 0 ? min_t(u32, (u32)raw, U16_MAX) : 0;

	if (!sample)
		return;

	if (sample->active_fingers < U8_MAX)
		sample->active_fingers++;
	if (p >= sample->max_pressure) {
		sample->second_pressure = sample->max_pressure;
		sample->max_pressure = p;
	} else if (p > sample->second_pressure) {
		sample->second_pressure = p;
	}
}

static inline u32 magicmouse_force_filter_step(u32 prev, u32 raw)
{
	u32 clamped = min_t(u32, raw, 2U * U16_MAX);

	return (MAGICMOUSE_FORCE_EMA_PREV_NUM * prev +
		MAGICMOUSE_FORCE_EMA_NEW_NUM * clamped +
		MAGICMOUSE_FORCE_EMA_DEN / 2) / MAGICMOUSE_FORCE_EMA_DEN;
}

/*
 * Advance the Force Touch click state machine by one frame.
 *
 * A single finger pressing past @press_thr enters Stage 1 and can progress to
 * Stage 2 (deep click) at @deep_thr. When two or more contacts are on the pad,
 * the sum of the two strongest contacts past 1.5x @press_thr also enters
 * Stage 1 (with 1.5x collective release hysteresis) so two-, three-, and
 * four-finger clicks work even with a resting finger, while light multi-finger
 * taps and swipes do not accumulate across three or more fingers into an
 * accidental click or deep click.
 */
static inline enum magicmouse_click_event
magicmouse_haptic_force_step(struct magicmouse_force_state *st,
			     const struct magicmouse_force_sample *sample,
			     u16 press_thr, u16 release_thr,
			     u16 deep_thr, u16 deep_release_thr)
{
	u32 max_p, top2;
	u16 eff_release_thr, eff_deep_release_thr;
	u32 collective_thr, col_release_thr;

	if (!st || !sample)
		return MAGICMOUSE_CLICK_NONE;

	max_p = min_t(u32, sample->max_pressure, U16_MAX);
	top2 = max_p + min_t(u32, sample->second_pressure, U16_MAX);

	if (!sample->active_fingers) {
		st->filt_max = 0;
		st->filt_top2 = 0;
	} else {
		st->filt_max = magicmouse_force_filter_step(st->filt_max, max_p);
		st->filt_top2 = magicmouse_force_filter_step(st->filt_top2, top2);
	}

	if (!press_thr) {
		if (st->button_down) {
			st->button_down = false;
			st->deep_down = false;
			st->collective = false;
			return MAGICMOUSE_CLICK_RELEASE;
		}
		return MAGICMOUSE_CLICK_NONE;
	}

	eff_release_thr = min_t(u16, release_thr, press_thr - 1);
	collective_thr = max_t(u32,
			       magicmouse_haptic_collective_threshold(press_thr),
			       2U * eff_release_thr + 1);
	col_release_thr = min_t(u32,
				magicmouse_haptic_collective_threshold(eff_release_thr),
				collective_thr - 1);
	eff_deep_release_thr = deep_thr ?
		min_t(u16, deep_release_thr, deep_thr - 1) : 0;

	if (!st->button_down) {
		if (!sample->active_fingers)
			return MAGICMOUSE_CLICK_NONE;
		if (st->filt_max >= press_thr) {
			st->button_down = true;
			st->collective = false;
			return MAGICMOUSE_CLICK_PRESS;
		}
		if (sample->active_fingers >= 2 &&
		    st->filt_top2 >= collective_thr) {
			st->button_down = true;
			st->collective = true;
			return MAGICMOUSE_CLICK_PRESS;
		}
		return MAGICMOUSE_CLICK_NONE;
	}

	if (st->filt_max <= eff_release_thr &&
	    (!st->collective || st->filt_top2 <= col_release_thr)) {
		st->button_down = false;
		st->deep_down = false;
		st->collective = false;
		/* Prevent stale pre-release top2 history from bouncing. */
		if (st->filt_top2 > top2)
			st->filt_top2 = top2;
		return MAGICMOUSE_CLICK_RELEASE;
	}

	if (st->collective)
		return MAGICMOUSE_CLICK_NONE;

	if (!st->deep_down) {
		if (deep_thr && st->filt_max >= deep_thr) {
			st->deep_down = true;
			return MAGICMOUSE_CLICK_DEEP_PRESS;
		}
	} else if (!deep_thr || st->filt_max <= eff_deep_release_thr) {
		st->deep_down = false;
		return MAGICMOUSE_CLICK_DEEP_RELEASE;
	}

	return MAGICMOUSE_CLICK_NONE;
}

#endif /* __HID_MAGICMOUSE_HAPTIC_H__ */
