// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the Touch ID busy window: busy while a capture runs, for
 * APPLE_TOUCHID_GRACE_MS after the last one ends, and never before the first.
 * Pure arithmetic on the state; the global counters are not touched.
 *
 * Included by touchid_busy.c.
 */

#include <kunit/test.h>

#define TOUCHID_TEST_MS(ms)	((u64)(ms) * NSEC_PER_MSEC)

static void touchid_busy_test_never_used(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, touchid_busy_at(0, 0, 0));
	KUNIT_EXPECT_FALSE(test, touchid_busy_at(0, 0, TOUCHID_TEST_MS(5000)));
}

static void touchid_busy_test_capture_running(struct kunit *test)
{
	/* However long ago the last one ended, a running capture is busy. */
	KUNIT_EXPECT_TRUE(test, touchid_busy_at(1, 0, TOUCHID_TEST_MS(5000)));
	KUNIT_EXPECT_TRUE(test, touchid_busy_at(2, TOUCHID_TEST_MS(1),
						TOUCHID_TEST_MS(60000)));
	/* A count gone negative by a bug is not busy. */
	KUNIT_EXPECT_FALSE(test, touchid_busy_at(-1, 0, TOUCHID_TEST_MS(5000)));
}

static void touchid_busy_test_grace(struct kunit *test)
{
	u64 end = TOUCHID_TEST_MS(10000);

	KUNIT_EXPECT_TRUE(test, touchid_busy_at(0, end, end));
	KUNIT_EXPECT_TRUE(test, touchid_busy_at(0, end, end + TOUCHID_TEST_MS(1)));
	KUNIT_EXPECT_TRUE(test, touchid_busy_at(0, end,
						end + TOUCHID_TEST_MS(APPLE_TOUCHID_GRACE_MS) - 1));
	KUNIT_EXPECT_FALSE(test, touchid_busy_at(0, end,
						 end + TOUCHID_TEST_MS(APPLE_TOUCHID_GRACE_MS)));
	KUNIT_EXPECT_FALSE(test, touchid_busy_at(0, end, end + TOUCHID_TEST_MS(60000)));
}

/* A press received during the capture and handled after it ended. */
static void touchid_busy_test_received_before_end(struct kunit *test)
{
	u64 end = TOUCHID_TEST_MS(10000);

	KUNIT_EXPECT_TRUE(test, touchid_busy_at(0, end, end - TOUCHID_TEST_MS(300)));
}

static struct kunit_case touchid_busy_test_cases[] = {
	KUNIT_CASE(touchid_busy_test_never_used),
	KUNIT_CASE(touchid_busy_test_capture_running),
	KUNIT_CASE(touchid_busy_test_grace),
	KUNIT_CASE(touchid_busy_test_received_before_end),
	{}
};

static struct kunit_suite touchid_busy_test_suite = {
	.name = "apple-touchid-busy",
	.test_cases = touchid_busy_test_cases,
};

kunit_test_suite(touchid_busy_test_suite);
