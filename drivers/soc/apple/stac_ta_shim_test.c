// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/test.h>

static enum ta_touch ta_finger(enum ta_touch state)
{
	return ta_touch_event(state, TA_BIO_REPORT_FINGER, 9);
}

static enum ta_touch ta_image(enum ta_touch state)
{
	return ta_touch_event(state, TA_BIO_REPORT_IMAGE, TA_BIO_IMAGE_BODY_LEN);
}

static void ta_lift_requires_bracketing_edges(struct kunit *test)
{
	enum ta_touch state;

	state = ta_finger(TA_WAIT_DOWN);
	KUNIT_EXPECT_EQ(test, state, TA_DOWN);
	state = ta_image(state);
	KUNIT_EXPECT_EQ(test, state, TA_WAIT_UP);
	KUNIT_EXPECT_EQ(test, ta_touch_event(state, TA_BIO_REPORT_FINGER, 8), TA_WAIT_UP);
	KUNIT_EXPECT_EQ(test, ta_finger(state), TA_UP);
}

/* The closing finger report overtakes the image still being reassembled. */
static void ta_quick_lift_waits_for_its_image(struct kunit *test)
{
	enum ta_touch state;

	state = ta_finger(ta_finger(TA_WAIT_DOWN));
	KUNIT_EXPECT_EQ(test, state, TA_EARLY_UP);
	/* The lift alone releases nothing: no image has been captured. */
	KUNIT_EXPECT_NE(test, state, TA_UP);
	KUNIT_EXPECT_EQ(test, ta_image(state), TA_UP);
}

/* A brush gives both finger reports and no image; a placement follows. */
static void ta_light_brush_is_not_a_placement(struct kunit *test)
{
	enum ta_touch state;

	state = ta_finger(ta_finger(TA_WAIT_DOWN));
	KUNIT_EXPECT_EQ(test, state, TA_EARLY_UP);
	state = ta_finger(state);
	KUNIT_EXPECT_EQ(test, state, TA_DOWN);
	state = ta_image(state);
	KUNIT_EXPECT_EQ(test, state, TA_WAIT_UP);
	KUNIT_EXPECT_EQ(test, ta_finger(state), TA_UP);
}

/* A finger already on the sensor when it is armed gives no down edge. */
static void ta_resting_finger_still_needs_its_lift(struct kunit *test)
{
	enum ta_touch state;

	state = ta_image(TA_WAIT_DOWN);
	KUNIT_EXPECT_EQ(test, state, TA_WAIT_UP);
	KUNIT_EXPECT_EQ(test, ta_touch_event(state, TA_BIO_REPORT_FINGER, 8), TA_WAIT_UP);
	KUNIT_EXPECT_EQ(test, ta_finger(state), TA_UP);
}

/* One image per placement; nothing leaves a finished or failed capture. */
static void ta_extra_reports_fail_the_capture(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, ta_image(TA_WAIT_UP), TA_INVALID);
	KUNIT_EXPECT_EQ(test, ta_image(TA_UP), TA_INVALID);
	KUNIT_EXPECT_EQ(test, ta_finger(TA_UP), TA_INVALID);
	KUNIT_EXPECT_EQ(test, ta_image(TA_INVALID), TA_INVALID);
	KUNIT_EXPECT_EQ(test, ta_finger(TA_INVALID), TA_INVALID);
}

static void ta_other_reports_change_nothing(struct kunit *test)
{
	static const enum ta_touch states[] = {
		TA_WAIT_DOWN, TA_DOWN, TA_EARLY_UP, TA_WAIT_UP, TA_UP, TA_INVALID,
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(states); i++) {
		KUNIT_EXPECT_EQ(test, ta_touch_event(states[i], TA_BIO_REPORT_ERROR, 9),
				states[i]);
		KUNIT_EXPECT_EQ(test, ta_touch_event(states[i], TA_BIO_REPORT_FINGER, 10),
				states[i]);
	}
}

static void ta_report_finger(struct apple_ta_device *ta)
{
	static const u8 finger[9];

	sep_ta_report(NULL, ta, TA_BIO_REPORT_FINGER, finger, sizeof(finger),
		      ktime_get());
}

static void ta_report_image(struct apple_ta_device *ta, const u8 *img,
			    ktime_t first)
{
	sep_ta_report(NULL, ta, TA_BIO_REPORT_IMAGE, img, TA_BIO_IMAGE_BODY_LEN,
		      first);
}

/*
 * A touch that starts after the image is ready (before take_image clears
 * armed) must not poison a finished lift, while closing lift edges arriving
 * while img_ready is still set must continue to reach TA_UP.
 */
static void ta_report_ignores_new_touch_after_finished_capture(struct kunit *test)
{
	struct apple_ta_device *old_ta;
	u8 dummy_ta = 0;
	struct apple_ta_device *fake_ta = (struct apple_ta_device *)&dummy_ta;
	u8 *img_in, *img_buf, *img_out, *old_buf;
	unsigned long flags;

	img_in = kunit_kzalloc(test, TA_BIO_IMAGE_BODY_LEN, GFP_KERNEL);
	img_buf = kunit_kzalloc(test, TA_BIO_IMAGE_BODY_LEN, GFP_KERNEL);
	img_out = kunit_kzalloc(test, TA_BIO_IMAGE_BODY_LEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, img_in);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, img_buf);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, img_out);

	old_ta = READ_ONCE(sep_ta.ta);
	WRITE_ONCE(sep_ta.ta, fake_ta);
	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	old_buf = sep_ta_bio.img_buf;
	sep_ta_bio.img_buf = img_buf;
	sep_ta_bio_clear_locked();
	sep_ta_bio.detached = false;
	sep_ta_bio.armed = true;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	/* Quick lift before image, then a second touch before take_image(). */
	ta_report_finger(fake_ta);
	ta_report_finger(fake_ta);
	ta_report_image(fake_ta, img_in, ktime_get());
	KUNIT_EXPECT_TRUE(test, sep_ta_bio_has_image());
	KUNIT_EXPECT_TRUE(test, sep_ta_lift_done());
	ta_report_finger(fake_ta);
	KUNIT_EXPECT_FALSE(test, sep_ta_bio_lift_failed());
	KUNIT_EXPECT_TRUE(test, sep_ta_lift_done());

	/* Normal placement: closing lift while img_ready is set still completes,
	 * and a further finger report afterwards does not poison TA_UP.
	 */
	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio_clear_locked();
	sep_ta_bio.armed = true;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	ta_report_finger(fake_ta);
	ta_report_image(fake_ta, img_in, ktime_get());
	KUNIT_EXPECT_TRUE(test, sep_ta_bio_has_image());
	KUNIT_EXPECT_FALSE(test, sep_ta_lift_done());
	ta_report_finger(fake_ta);
	KUNIT_EXPECT_TRUE(test, sep_ta_lift_done());
	ta_report_finger(fake_ta);
	KUNIT_EXPECT_FALSE(test, sep_ta_bio_lift_failed());
	KUNIT_EXPECT_TRUE(test, sep_ta_lift_done());

	/* Resting finger: lift arrives after take_image() cleared armed/img_ready. */
	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio_clear_locked();
	sep_ta_bio.armed = true;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	ta_report_image(fake_ta, img_in, ktime_get());
	KUNIT_EXPECT_EQ(test, sep_ta_bio_take_image(img_out, TA_BIO_IMAGE_BODY_LEN),
			(ssize_t)TA_BIO_IMAGE_BODY_LEN);
	KUNIT_EXPECT_FALSE(test, sep_ta_lift_done());
	ta_report_finger(fake_ta);
	KUNIT_EXPECT_TRUE(test, sep_ta_lift_done());
	ta_report_finger(fake_ta);
	KUNIT_EXPECT_FALSE(test, sep_ta_bio_lift_failed());

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio_clear_locked();
	sep_ta_bio.img_buf = old_buf;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	WRITE_ONCE(sep_ta.ta, old_ta);
}

/*
 * An image that was already arriving when the reader was armed belongs to
 * an earlier arm cycle. It is dropped and the reader keeps waiting.
 */
static void ta_report_drops_an_image_that_began_before_the_arm(struct kunit *test)
{
	struct apple_ta_device *old_ta;
	u8 dummy_ta = 0;
	struct apple_ta_device *fake_ta = (struct apple_ta_device *)&dummy_ta;
	const ktime_t armed_at = ns_to_ktime(5000);
	u8 *img_in, *img_buf, *old_buf;
	unsigned long flags;

	img_in = kunit_kzalloc(test, TA_BIO_IMAGE_BODY_LEN, GFP_KERNEL);
	img_buf = kunit_kzalloc(test, TA_BIO_IMAGE_BODY_LEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, img_in);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, img_buf);

	old_ta = READ_ONCE(sep_ta.ta);
	WRITE_ONCE(sep_ta.ta, fake_ta);
	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	old_buf = sep_ta_bio.img_buf;
	sep_ta_bio.img_buf = img_buf;
	sep_ta_bio_clear_locked();
	sep_ta_bio.detached = false;
	sep_ta_bio.armed = true;
	sep_ta_bio.armed_at = armed_at;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	ta_report_image(fake_ta, img_in, ktime_sub_ns(armed_at, 1));
	KUNIT_EXPECT_FALSE(test, sep_ta_bio_has_image());
	KUNIT_EXPECT_FALSE(test, sep_ta_bio_lift_failed());
	KUNIT_EXPECT_EQ(test, sep_ta_bio.touch, TA_WAIT_DOWN);

	/* A finger resting on the sensor: its image begins after the arm. */
	ta_report_image(fake_ta, img_in, armed_at);
	KUNIT_EXPECT_TRUE(test, sep_ta_bio_has_image());
	KUNIT_EXPECT_EQ(test, sep_ta_bio.touch, TA_WAIT_UP);

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio_clear_locked();
	sep_ta_bio.armed_at = 0;
	sep_ta_bio.img_buf = old_buf;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	WRITE_ONCE(sep_ta.ta, old_ta);
}

static struct kunit_case ta_touch_cases[] = {
	KUNIT_CASE(ta_lift_requires_bracketing_edges),
	KUNIT_CASE(ta_quick_lift_waits_for_its_image),
	KUNIT_CASE(ta_light_brush_is_not_a_placement),
	KUNIT_CASE(ta_resting_finger_still_needs_its_lift),
	KUNIT_CASE(ta_extra_reports_fail_the_capture),
	KUNIT_CASE(ta_other_reports_change_nothing),
	KUNIT_CASE(ta_report_ignores_new_touch_after_finished_capture),
	KUNIT_CASE(ta_report_drops_an_image_that_began_before_the_arm),
	{}
};

static struct kunit_suite ta_touch_suite = {
	.name = "apple_sep_ta_touch",
	.test_cases = ta_touch_cases,
};

kunit_test_suite(ta_touch_suite);
