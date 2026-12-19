// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/test.h>

static void ta_lift_requires_bracketing_edges(struct kunit *test)
{
	enum ta_touch state;

	state = ta_touch_event(TA_WAIT_DOWN, TA_BIO_REPORT_FINGER, 9);
	state = ta_touch_event(state, TA_BIO_REPORT_IMAGE, TA_BIO_IMAGE_BODY_LEN);
	KUNIT_EXPECT_EQ(test, state, TA_WAIT_UP);
	KUNIT_EXPECT_EQ(test, ta_touch_event(state, TA_BIO_REPORT_FINGER, 8), TA_WAIT_UP);
	KUNIT_EXPECT_EQ(test, ta_touch_event(state, TA_BIO_REPORT_FINGER, 9), TA_UP);

	/* After idle or handoff a late event cannot release the new reader. */
	state = ta_touch_event(TA_WAIT_DOWN, TA_BIO_REPORT_IMAGE, TA_BIO_IMAGE_BODY_LEN);
	KUNIT_EXPECT_EQ(test, ta_touch_event(state, TA_BIO_REPORT_FINGER, 9), TA_INVALID);
}

static struct kunit_case ta_touch_cases[] = {
	KUNIT_CASE(ta_lift_requires_bracketing_edges),
	{}
};

static struct kunit_suite ta_touch_suite = {
	.name = "apple_sep_ta_touch",
	.test_cases = ta_touch_cases,
};

kunit_test_suite(ta_touch_suite);
