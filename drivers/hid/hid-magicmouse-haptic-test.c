// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit tests for Apple Force Touch haptic click-level, deep-click waveform,
 * tone shaping, and threshold scaling helpers.
 */

#include <kunit/test.h>
#include <linux/module.h>

#include "hid-magicmouse-haptic.h"

/* Synthetic MTP press/release bodies matching the wire layout (no report ID). */
static const u8 sample_mtp_press[] = {
	0x01, 0x23, 0xa8,
	0x01, 0x08, 0x20, 0x30, 0x1e,
	0x01, 0x06, 0x50, 0x18, 0x19,
};

static const u8 sample_mtp_release[] = {
	0x01, 0x14, 0xa8,
};

static void test_parse_click_level(struct kunit *test)
{
	enum magicmouse_click_level level;

	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("light\n", &level), 0);
	KUNIT_EXPECT_EQ(test, level, MAGICMOUSE_CLICK_LIGHT);
	KUNIT_EXPECT_STREQ(test, magicmouse_click_level_name(level), "light");

	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("0", &level), 0);
	KUNIT_EXPECT_EQ(test, level, MAGICMOUSE_CLICK_LIGHT);

	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("medium\n", &level), 0);
	KUNIT_EXPECT_EQ(test, level, MAGICMOUSE_CLICK_MEDIUM);
	KUNIT_EXPECT_STREQ(test, magicmouse_click_level_name(level), "medium");

	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("1", &level), 0);
	KUNIT_EXPECT_EQ(test, level, MAGICMOUSE_CLICK_MEDIUM);

	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("firm\n", &level), 0);
	KUNIT_EXPECT_EQ(test, level, MAGICMOUSE_CLICK_FIRM);
	KUNIT_EXPECT_STREQ(test, magicmouse_click_level_name(level), "firm");

	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("2", &level), 0);
	KUNIT_EXPECT_EQ(test, level, MAGICMOUSE_CLICK_FIRM);

	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("heavy", &level), -EINVAL);
	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("3", &level), -EINVAL);
	KUNIT_EXPECT_EQ(test, magicmouse_parse_click_level("", &level), -EINVAL);
}

static void test_mtp_medium_waveforms(struct kunit *test)
{
	u8 strength, softness;

	/* Press matches firmware 0x22 verbatim on Medium. */
	magicmouse_haptic_resolve_waveform(false, HID_HP_WAVEFORMPRESS & HID_USAGE,
					   sample_mtp_press, sample_mtp_press,
					   MAGICMOUSE_CLICK_MEDIUM, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 0x23);
	KUNIT_EXPECT_EQ(test, softness, 0xa8);

	/* Release matches firmware 0x23 verbatim on Medium. */
	magicmouse_haptic_resolve_waveform(false, HID_HP_WAVEFORMRELEASE & HID_USAGE,
					   sample_mtp_release, sample_mtp_press,
					   MAGICMOUSE_CLICK_MEDIUM, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 0x14);
	KUNIT_EXPECT_EQ(test, softness, 0xa8);

	/* Deep click scales proportionally from press (35 * 11 / 8 = 48 = 0x30), not 0xff. */
	magicmouse_haptic_resolve_waveform(false, APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE,
					   NULL, sample_mtp_press,
					   MAGICMOUSE_CLICK_MEDIUM, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 0x30);
	KUNIT_EXPECT_EQ(test, softness, 0xa8);
}

static void test_mtp_light_and_firm_scaling(struct kunit *test)
{
	u8 strength, softness;

	/* Light press: 35 * 17 / 20 = 30. */
	magicmouse_haptic_resolve_waveform(false, HID_HP_WAVEFORMPRESS & HID_USAGE,
					   sample_mtp_press, sample_mtp_press,
					   MAGICMOUSE_CLICK_LIGHT, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 30);
	KUNIT_EXPECT_EQ(test, softness, 0xa8);

	/* Light release: 20 * 17 / 20 = 17. */
	magicmouse_haptic_resolve_waveform(false, HID_HP_WAVEFORMRELEASE & HID_USAGE,
					   sample_mtp_release, sample_mtp_press,
					   MAGICMOUSE_CLICK_LIGHT, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 17);

	/* Light deep: 48 * 17 / 20 = 41. */
	magicmouse_haptic_resolve_waveform(false, APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE,
					   NULL, sample_mtp_press,
					   MAGICMOUSE_CLICK_LIGHT, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 41);

	/* Firm press: 35 * 13 / 10 = 46. */
	magicmouse_haptic_resolve_waveform(false, HID_HP_WAVEFORMPRESS & HID_USAGE,
					   sample_mtp_press, sample_mtp_press,
					   MAGICMOUSE_CLICK_FIRM, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 46);

	/* Firm release: 20 * 6 / 5 = 24. */
	magicmouse_haptic_resolve_waveform(false, HID_HP_WAVEFORMRELEASE & HID_USAGE,
					   sample_mtp_release, sample_mtp_press,
					   MAGICMOUSE_CLICK_FIRM, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 24);

	/* Firm deep: 48 * 13 / 10 = 62. */
	magicmouse_haptic_resolve_waveform(false, APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE,
					   NULL, sample_mtp_press,
					   MAGICMOUSE_CLICK_FIRM, 0, 0,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 62);
}

static void test_spi_and_overrides(struct kunit *test)
{
	u8 strength, softness;

	/* SPI Medium press = 0x28 / 0xf0; deep = 0x37 (55) / 0xd0 (not 0xff). */
	magicmouse_haptic_resolve_waveform(true, HID_HP_WAVEFORMPRESS & HID_USAGE,
					   NULL, NULL, MAGICMOUSE_CLICK_MEDIUM,
					   0, 0, &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 0x28);
	KUNIT_EXPECT_EQ(test, softness, 0xf0);

	magicmouse_haptic_resolve_waveform(true, APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE,
					   NULL, NULL, MAGICMOUSE_CLICK_MEDIUM,
					   0, 0, &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 0x37);
	KUNIT_EXPECT_EQ(test, softness, 0xd0);

	/* Explicit module-parameter overrides take precedence. */
	magicmouse_haptic_resolve_waveform(false, APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE,
					   NULL, sample_mtp_press,
					   MAGICMOUSE_CLICK_FIRM, 0x44, 0x99,
					   &strength, &softness);
	KUNIT_EXPECT_EQ(test, strength, 0x44);
	KUNIT_EXPECT_EQ(test, softness, 0x99);
}

static void test_tone_shaping(struct kunit *test)
{
	u8 body[sizeof(sample_mtp_press)];

	/* Light normal press zeroes tone amplitudes while keeping timing/freq bytes. */
	memcpy(body, sample_mtp_press, sizeof(body));
	magicmouse_haptic_shape_body(body, sizeof(body),
				     HID_HP_WAVEFORMPRESS & HID_USAGE,
				     30, 0xa8, MAGICMOUSE_CLICK_LIGHT);
	KUNIT_EXPECT_EQ(test, body[1], 30);
	KUNIT_EXPECT_EQ(test, body[2], 0xa8);
	KUNIT_EXPECT_EQ(test, body[4], 0);
	KUNIT_EXPECT_EQ(test, body[9], 0);
	KUNIT_EXPECT_EQ(test, body[5], sample_mtp_press[5]);
	KUNIT_EXPECT_EQ(test, body[12], sample_mtp_press[12]);

	/* Light deep click halves tone amplitudes. */
	memcpy(body, sample_mtp_press, sizeof(body));
	magicmouse_haptic_shape_body(body, sizeof(body),
				     APPLE_HP_WAVEFORMDEEPCLICK & HID_USAGE,
				     41, 0xa8, MAGICMOUSE_CLICK_LIGHT);
	KUNIT_EXPECT_EQ(test, body[4], 4);
	KUNIT_EXPECT_EQ(test, body[9], 3);

	/* Medium and Firm keep firmware tone amplitudes intact. */
	memcpy(body, sample_mtp_press, sizeof(body));
	magicmouse_haptic_shape_body(body, sizeof(body),
				     HID_HP_WAVEFORMPRESS & HID_USAGE,
				     46, 0xa8, MAGICMOUSE_CLICK_FIRM);
	KUNIT_EXPECT_EQ(test, body[4], 0x08);
	KUNIT_EXPECT_EQ(test, body[9], 0x06);
}

static void test_threshold_scaling_and_hysteresis(struct kunit *test)
{
	enum magicmouse_click_level lvl;

	for (lvl = MAGICMOUSE_CLICK_LIGHT; lvl <= MAGICMOUSE_CLICK_FIRM; lvl++) {
		u16 p = magicmouse_haptic_threshold(MAGICMOUSE_PRESS_THRESHOLD_DEFAULT,
						    false, lvl);
		u16 r = magicmouse_haptic_threshold(MAGICMOUSE_RELEASE_THRESHOLD_DEFAULT,
						    false, lvl);
		u16 dp = magicmouse_haptic_threshold(MAGICMOUSE_DEEP_THRESHOLD_DEFAULT,
						     false, lvl);
		u16 dr = magicmouse_haptic_threshold(MAGICMOUSE_DEEP_RELEASE_THRESHOLD_DEFAULT,
						     false, lvl);

		KUNIT_EXPECT_LT(test, r, p);
		KUNIT_EXPECT_LT(test, p, dr);
		KUNIT_EXPECT_LT(test, dr, dp);
	}

	/* Unset default scales with preset (120 -> 102 light, 156 firm). */
	KUNIT_EXPECT_EQ(test,
			magicmouse_haptic_threshold(MAGICMOUSE_PRESS_THRESHOLD_DEFAULT,
						    false, MAGICMOUSE_CLICK_LIGHT),
			102);
	KUNIT_EXPECT_EQ(test,
			magicmouse_haptic_threshold(MAGICMOUSE_PRESS_THRESHOLD_DEFAULT,
						    false, MAGICMOUSE_CLICK_FIRM),
			156);

	/* Explicit user writes are preserved even when equal to the default. */
	KUNIT_EXPECT_EQ(test,
			magicmouse_haptic_threshold(MAGICMOUSE_PRESS_THRESHOLD_DEFAULT,
						    true, MAGICMOUSE_CLICK_LIGHT),
			MAGICMOUSE_PRESS_THRESHOLD_DEFAULT);
	KUNIT_EXPECT_EQ(test,
			magicmouse_haptic_threshold(MAGICMOUSE_PRESS_THRESHOLD_DEFAULT,
						    true, MAGICMOUSE_CLICK_FIRM),
			MAGICMOUSE_PRESS_THRESHOLD_DEFAULT);
	KUNIT_EXPECT_EQ(test,
			magicmouse_haptic_threshold(200, true,
						    MAGICMOUSE_CLICK_LIGHT),
			200);
	KUNIT_EXPECT_EQ(test,
			magicmouse_haptic_threshold(0, true,
						    MAGICMOUSE_CLICK_FIRM),
			0);
}

static struct kunit_case magicmouse_haptic_test_cases[] = {
	KUNIT_CASE(test_parse_click_level),
	KUNIT_CASE(test_mtp_medium_waveforms),
	KUNIT_CASE(test_mtp_light_and_firm_scaling),
	KUNIT_CASE(test_spi_and_overrides),
	KUNIT_CASE(test_tone_shaping),
	KUNIT_CASE(test_threshold_scaling_and_hysteresis),
	{}
};

static struct kunit_suite magicmouse_haptic_test_suite = {
	.name = "hid-magicmouse-haptic",
	.test_cases = magicmouse_haptic_test_cases,
};

kunit_test_suite(magicmouse_haptic_test_suite);

MODULE_DESCRIPTION("KUnit tests for hid-magicmouse Force Touch haptics");
MODULE_LICENSE("GPL");
