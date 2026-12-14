/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Pure Apple MTP trackpad wire protocol, geometry, pressure, and palm
 * classification helpers shared by hid-magicmouse and its KUnit suite.
 */

#ifndef __HID_MAGICMOUSE_MTP_H__
#define __HID_MAGICMOUSE_MTP_H__

#include <asm/byteorder.h>
#include <linux/bitmap.h>
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/string.h>
#include <linux/types.h>

#define MAGICMOUSE_MTP_SENSOR_DIM_REPORT_ID	0xd9
#define MAGICMOUSE_MTP_MAX_CONTACTS		16

/*
 * Standard MTP contact touch states in the high byte of struct tp_finger.unknown1:
 *   0 = idle / none
 *   1 = start in range
 *   2 = hover in range
 *   3 = make touch
 *   4 = touching
 *   5 = break touch
 *   6 = linger in range
 *   7 = out of range
 */
#define MAGICMOUSE_MTP_STATE_NONE		0
#define MAGICMOUSE_MTP_STATE_START		1
#define MAGICMOUSE_MTP_STATE_HOVER		2
#define MAGICMOUSE_MTP_STATE_MAKE_TOUCH		3
#define MAGICMOUSE_MTP_STATE_TOUCHING		4
#define MAGICMOUSE_MTP_STATE_BREAK_TOUCH	5
#define MAGICMOUSE_MTP_STATE_LINGER		6
#define MAGICMOUSE_MTP_STATE_OUT_OF_RANGE	7

/* Controller contact classes in the low byte of struct tp_finger.unknown2. */
#define MAGICMOUSE_MTP_PALM_CLASS_MIN		6
#define MAGICMOUSE_MTP_HAND_CLASS_MAX		8
#define MAGICMOUSE_MTP_HAND_CLASS_ALT		12

/**
 * struct mtp_sensor_dimensions - payload of feature report 0xd9 (after ID byte)
 * @width:	active surface width in 10 um units (hundredths of a mm)
 * @height:	active surface height in 10 um units (hundredths of a mm)
 * @min_x:	minimum X coordinate in raw sensor units
 * @min_y:	minimum Y coordinate in raw sensor units
 * @max_x:	maximum X coordinate in raw sensor units
 * @max_y:	maximum Y coordinate in raw sensor units
 */
struct mtp_sensor_dimensions {
	__le32 width;
	__le32 height;
	__le16 min_x;
	__le16 min_y;
	__le16 max_x;
	__le16 max_y;
} __packed;
static_assert(sizeof(struct mtp_sensor_dimensions) == 16);

struct mtp_parsed_dimensions {
	s16 min_x;
	s16 max_x;
	s16 min_y;
	s16 max_y;
	u32 x_res;
	u32 y_res;
};

/**
 * struct tp_finger - single trackpad finger structure, le16-aligned
 *
 * @unknown1:		low byte: firmware path ID; high byte: touch state
 * @unknown2:		low byte: contact class (thumb/finger/palm)
 * @abs_x:		absolute x coordinate
 * @abs_y:		absolute y coordinate
 * @rel_x:		relative x coordinate
 * @rel_y:		relative y coordinate
 * @tool_major:		tool area, major axis
 * @tool_minor:		tool area, minor axis
 * @orientation:	16384 when point, else 15 bit angle
 * @touch_major:	touch area, major axis
 * @touch_minor:	touch area, minor axis
 * @unused:		zeros
 * @pressure:		pressure on forcetouch touchpad
 * @multi:		one finger: varies, more fingers: constant
 */
struct tp_finger {
	__le16 unknown1;
	__le16 unknown2;
	__le16 abs_x;
	__le16 abs_y;
	__le16 rel_x;
	__le16 rel_y;
	__le16 tool_major;
	__le16 tool_minor;
	__le16 orientation;
	__le16 touch_major;
	__le16 touch_minor;
	__le16 unused[2];
	__le16 pressure;
	__le16 multi;
} __packed __aligned(2);
static_assert(sizeof(struct tp_finger) == 30);

/**
 * struct tp_header - vendor trackpad report header (report 0x75)
 *
 * @unknown:		header prefix
 * @num_fingers:	the number of finger records that follow
 * @buttons:		same as HID buttons
 * @unknown3:		header suffix
 */
struct tp_header {
	u8 unknown[22];
	u8 num_fingers;
	u8 buttons;
	u8 unknown3[14];
} __packed;
static_assert(sizeof(struct tp_header) == 38);

/* Different encodings of the controller's contact class byte. */
enum mtp_hand_classes {
	MTP_HAND_UNKNOWN,
	MTP_HAND_RANGE,		/* 6 and above, including light class-13 contacts */
	MTP_HAND_SET,		/* 6, 7, 8 and 12 */
	MTP_HAND_TP26,		/* Trackpad26 class 7 */
};

#define MAGICMOUSE_TP26_CLASS_PALM	7

struct mtp_palm_config {
	enum mtp_hand_classes classes;
	bool touch_states;
	bool class_flicker;
	bool surface_only_size;
	bool immediate_release;	/* Preserve the tool-area binding's drag behaviour. */
	u16 min_tool;		/* Inclusive raw minima, zero means unavailable. */
	u16 min_touch;
	u16 wide_hand;		/* Major limit for one-report ellipse confirmation. */
	u16 large_tool_major;	/* Exclusive upper bound for fingers, if known. */
};

/*
 * Convert the existing DT encodings to independent contact properties.
 * A width at the class limit still belongs to a finger. The DT limit is
 * at most S16_MAX, so the first qualifying width fits in u16.
 */
static inline struct mtp_palm_config
magicmouse_mtp_class_limits(bool states, u16 limit, u16 large)
{
	return (struct mtp_palm_config) {
		.classes = MTP_HAND_RANGE,
		.touch_states = states,
		.min_tool = limit + 1,
		.large_tool_major = large,
	};
}

static inline struct mtp_palm_config
magicmouse_mtp_area_limits(bool states, u16 limit, u16 large)
{
	return (struct mtp_palm_config) {
		.classes = MTP_HAND_SET,
		.touch_states = states,
		.class_flicker = true,
		.surface_only_size = true,
		.immediate_release = true,
		.min_tool = limit + 1,
		.large_tool_major = large,
	};
}

/*
 * The fallback uses the 12 mm hand width and 85% broadness margin
 * of standard MTP. Only a tool-axis resolution describes tool units.
 * With no scale, keep the historical raw 1200/1020 reference values.
 * Touch size is independent and retains its own raw floor.
 */
static inline struct mtp_palm_config magicmouse_mtp_fallback(u16 tool_res)
{
	unsigned int width = tool_res ? 12U * tool_res : 1200;

	return (struct mtp_palm_config) {
		.classes = MTP_HAND_SET,
		.touch_states = true,
		.class_flicker = true,
		.wide_hand = min_t(unsigned int, width, S16_MAX),
		.min_tool = min_t(unsigned int, DIV_ROUND_UP(width * 85, 100),
				  S16_MAX + 1),
		.min_touch = 680,
	};
}

static const struct mtp_palm_config magicmouse_tp26_caps = {
	.classes = MTP_HAND_TP26,
	.touch_states = true,
	.class_flicker = true,
};

static inline int magicmouse_le16_to_int(__le16 x)
{
	return (s16)le16_to_cpu(x);
}

static inline u8 magicmouse_mtp_contact_id(const struct tp_finger *f)
{
	return le16_to_cpu(f->unknown1) & 0xff;
}

static inline u8 magicmouse_mtp_state(const struct tp_finger *f)
{
	return le16_to_cpu(f->unknown1) >> 8;
}

static inline u8 magicmouse_mtp_contact_class(const struct tp_finger *f)
{
	return le16_to_cpu(f->unknown2) & 0xff;
}

static inline bool magicmouse_mtp_hand_class(enum mtp_hand_classes classes, u8 code)
{
	switch (classes) {
	case MTP_HAND_RANGE:
		return code >= MAGICMOUSE_MTP_PALM_CLASS_MIN;
	case MTP_HAND_SET:
		return (code >= MAGICMOUSE_MTP_PALM_CLASS_MIN &&
			code <= MAGICMOUSE_MTP_HAND_CLASS_MAX) ||
		       code == MAGICMOUSE_MTP_HAND_CLASS_ALT;
	case MTP_HAND_TP26:
		return code == MAGICMOUSE_TP26_CLASS_PALM;
	default:
		return false;
	}
}

static inline bool magicmouse_mtp_palms_enabled(const struct mtp_palm_config *cfg)
{
	return cfg && cfg->classes != MTP_HAND_UNKNOWN;
}

enum mtp_path_mode {
	MTP_PATH_UNDECIDED,
	MTP_PATH_POSITION,
	MTP_PATH_ID,
};

/*
 * Choose once per contact sequence. An old pad without states needs
 * distance matching. A malformed frame during a keyed sequence must
 * not exchange slots or release a latched palm.
 */
static inline bool
magicmouse_mtp_select_paths(enum mtp_path_mode *mode,
			   const struct tp_finger *f, unsigned int count)
{
	DECLARE_BITMAP(seen, U8_MAX + 1);
	bool active = false, valid = true;
	unsigned int i;

	bitmap_zero(seen, U8_MAX + 1);
	for (i = 0; i < count; i++) {
		u8 state = magicmouse_mtp_state(&f[i]);
		u8 id = magicmouse_mtp_contact_id(&f[i]);

		if ((!state || state == MAGICMOUSE_MTP_STATE_OUT_OF_RANGE) &&
		    magicmouse_le16_to_int(f[i].touch_major) <= 0)
			continue;
		active = true;
		if (!state || state > MAGICMOUSE_MTP_STATE_OUT_OF_RANGE ||
		    __test_and_set_bit(id, seen))
			valid = false;
	}

	if (!active)
		*mode = MTP_PATH_UNDECIDED;
	else if (*mode == MTP_PATH_UNDECIDED)
		*mode = valid ? MTP_PATH_ID : MTP_PATH_POSITION;

	return *mode != MTP_PATH_ID || valid;
}

static inline bool magicmouse_mtp_on_surface(bool touch_states,
					     const struct tp_finger *f)
{
	if (touch_states) {
		switch (magicmouse_mtp_state(f)) {
		case MAGICMOUSE_MTP_STATE_MAKE_TOUCH:
		case MAGICMOUSE_MTP_STATE_TOUCHING:
			break;
		default:
			return false;
		}
	}

	return magicmouse_le16_to_int(f->touch_major) > 0;
}

static inline int
magicmouse_mtp_parse_dimensions(const u8 *buf, int len,
				struct mtp_parsed_dimensions *out)
{
	struct mtp_sensor_dimensions dim;
	s16 min_x, max_x, min_y, max_y;
	u32 width, height;
	int x_span, y_span;
	u64 x_res, y_res;

	if (!buf || !out)
		return -EINVAL;

	if (len < (int)(1 + sizeof(dim)))
		return -EPROTO;

	if (buf[0] != MAGICMOUSE_MTP_SENSOR_DIM_REPORT_ID)
		return -EPROTO;

	memcpy(&dim, buf + 1, sizeof(dim));

	width = le32_to_cpu(dim.width);
	height = le32_to_cpu(dim.height);
	min_x = (s16)le16_to_cpu(dim.min_x);
	max_x = (s16)le16_to_cpu(dim.max_x);
	min_y = (s16)le16_to_cpu(dim.min_y);
	max_y = (s16)le16_to_cpu(dim.max_y);

	x_span = (int)max_x - (int)min_x;
	y_span = (int)max_y - (int)min_y;

	if (x_span <= 0 || y_span <= 0 || !width || !height)
		return -EPROTO;

	x_res = DIV_ROUND_CLOSEST_ULL(100ULL * (u32)x_span, width);
	y_res = DIV_ROUND_CLOSEST_ULL(100ULL * (u32)y_span, height);
	if (!x_res || !y_res || x_res > S32_MAX || y_res > S32_MAX)
		return -EPROTO;

	out->min_x = min_x;
	out->max_x = max_x;
	out->min_y = min_y;
	out->max_y = max_y;
	out->x_res = (u32)x_res;
	out->y_res = (u32)y_res;

	return 0;
}

static inline int magicmouse_mtp_validate_report(const u8 *data, int size,
						 u8 *num_fingers)
{
	const size_t hdr_sz = sizeof(struct tp_header);
	const size_t touch_sz = sizeof(struct tp_finger);
	const struct tp_header *hdr;
	size_t npoints;

	if (!data || !num_fingers)
		return -EINVAL;

	if (size < (int)hdr_sz || ((size - hdr_sz) % touch_sz) != 0)
		return -EPROTO;

	hdr = (const struct tp_header *)data;
	npoints = (size - hdr_sz) / touch_sz;
	if (npoints < hdr->num_fingers || npoints > MAGICMOUSE_MTP_MAX_CONTACTS)
		return -EMSGSIZE;

	*num_fingers = hdr->num_fingers;
	return 0;
}

static inline u16 magicmouse_mtp_clamp_pressure(int raw)
{
	if (raw <= 0)
		return 0;

	return (u16)min_t(int, raw, U16_MAX);
}

static inline int magicmouse_mtp_scale_area(int raw)
{
	if (raw <= 0)
		return 0;

	return (int)((u32)min_t(int, raw, S16_MAX) << 1);
}

enum mtp_palm_signal {
	MTP_PALM_CLEAR,
	MTP_PALM_CANDIDATE,
	MTP_PALM_CONFIRMED,
};

/*
 * Keep contact size separate from tool size. A controller can recognise
 * a hand on approach, before the touch patch is even measurable.
 */
static inline enum mtp_palm_signal
magicmouse_mtp_palm_signal(const struct mtp_palm_config *cfg, u8 class,
			   int tool, int minor, int touch, bool surface)
{
	if (cfg->large_tool_major && tool > cfg->large_tool_major &&
	    (!cfg->surface_only_size || surface))
		return MTP_PALM_CONFIRMED;

	if (!magicmouse_mtp_hand_class(cfg->classes, class))
		return MTP_PALM_CLEAR;

	/*
	 * A brushing hand may barely touch the glass for one report.
	 * Require a wide tool and an ellipse at least as large as a
	 * circle of diameter min_tool. A long thin finger or a missing
	 * minor axis still needs the usual two broad reports. Both
	 * axes are signed 16-bit, so their positive product fits in int.
	 */
	if (cfg->wide_hand && surface && tool > cfg->wide_hand && minor > 0 &&
	    minor <= tool && tool * minor >= cfg->min_tool * cfg->min_tool)
		return MTP_PALM_CONFIRMED;

	if ((cfg->min_tool && tool < cfg->min_tool) ||
	    (cfg->min_touch && touch < cfg->min_touch))
		return MTP_PALM_CLEAR;

	return cfg->class_flicker ? MTP_PALM_CANDIDATE : MTP_PALM_CONFIRMED;
}

/* Compare only with the previous frame. Two records with the same ID
 * in one frame must never confirm each other. Missing paths expire when
 * the caller commits the new bitmaps.
 */
static inline void
magicmouse_mtp_record_path(const unsigned long *old_palms, const unsigned long *old_candidates,
			   unsigned long *palms, unsigned long *candidates,
			   u8 id, enum mtp_palm_signal signal)
{
	if (signal == MTP_PALM_CANDIDATE)
		__set_bit(id, candidates);
	if (test_bit(id, old_palms) || signal == MTP_PALM_CONFIRMED ||
	    (signal == MTP_PALM_CANDIDATE && test_bit(id, old_candidates)))
		__set_bit(id, palms);
}

/* Withhold force immediately: a press cannot be retracted next frame. */
static inline bool
magicmouse_mtp_excludes_click(const unsigned long *palms, const unsigned long *candidates,
			      u8 id)
{
	return test_bit(id, palms) || test_bit(id, candidates);
}

static inline void
magicmouse_mtp_update_palms(const struct mtp_palm_config *cfg,
			    unsigned long *palm_ids,
			    unsigned long *palm_classed,
			    const u8 *records, int count)
{
	DECLARE_BITMAP(palms, U8_MAX + 1);
	DECLARE_BITMAP(classed, U8_MAX + 1);
	const struct tp_finger *f;
	enum mtp_palm_signal signal;
	int i;
	u8 id, state;
	bool surface;

	if (!magicmouse_mtp_palms_enabled(cfg) || !palm_ids || !palm_classed ||
	    count < 0 || (!records && count > 0))
		return;

	bitmap_zero(palms, U8_MAX + 1);
	bitmap_zero(classed, U8_MAX + 1);

	for (i = 0; i < count; i++) {
		f = (const struct tp_finger *)(records + i * sizeof(*f));
		id = magicmouse_mtp_contact_id(f);
		state = magicmouse_mtp_state(f);

		/*
		 * Out of range ends the contact and state 0 is an idle slot
		 * between contacts; clear the path ID's palm state so the next
		 * contact reusing this path ID never inherits a stale mark.
		 */
		if (cfg->touch_states &&
		    (state == MAGICMOUSE_MTP_STATE_OUT_OF_RANGE ||
		     state == MAGICMOUSE_MTP_STATE_NONE))
			continue;

		surface = magicmouse_mtp_on_surface(cfg->touch_states, f);
		signal = magicmouse_mtp_palm_signal(cfg, magicmouse_mtp_contact_class(f),
						    magicmouse_le16_to_int(f->tool_major),
						    magicmouse_le16_to_int(f->tool_minor),
						    magicmouse_le16_to_int(f->touch_major),
						    surface);
		magicmouse_mtp_record_path(palm_ids, palm_classed, palms, classed, id, signal);
	}

	bitmap_copy(palm_ids, palms, U8_MAX + 1);
	bitmap_copy(palm_classed, classed, U8_MAX + 1);
}

#endif /* __HID_MAGICMOUSE_MTP_H__ */
