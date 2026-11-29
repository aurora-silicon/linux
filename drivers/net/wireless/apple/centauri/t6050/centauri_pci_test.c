// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for when a failed or stopped T6050 N1 startup may let the
 * system sleep. Included from centauri_pci.c.
 */
#include <kunit/test.h>

static void centauri_t6050_sleep_nothing_live(struct kunit *test)
{
	/* Missing firmware: no DMA was ever started. */
	KUNIT_EXPECT_TRUE(test, centauri_t6050_failed_sleep_ok(true, false, false));
}

static void centauri_t6050_sleep_released_and_fenced(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, centauri_t6050_failed_sleep_ok(false, true, true));
}

static void centauri_t6050_sleep_drain_timeout(struct kunit *test)
{
	/*
	 * Buffers released and MASTER cleared, but the transaction drain timed
	 * out: the fence is not verified, so the sleep must be refused.
	 */
	KUNIT_EXPECT_FALSE(test, centauri_t6050_failed_sleep_ok(false, true, false));
}

static void centauri_t6050_sleep_buffers_retained(struct kunit *test)
{
	/* free_boot() kept the DMA buffers (failed link transition or fence). */
	KUNIT_EXPECT_FALSE(test, centauri_t6050_failed_sleep_ok(false, false, false));
	KUNIT_EXPECT_FALSE(test, centauri_t6050_failed_sleep_ok(false, false, true));
}

static struct kunit_case centauri_t6050_sleep_cases[] = {
	KUNIT_CASE(centauri_t6050_sleep_nothing_live),
	KUNIT_CASE(centauri_t6050_sleep_released_and_fenced),
	KUNIT_CASE(centauri_t6050_sleep_drain_timeout),
	KUNIT_CASE(centauri_t6050_sleep_buffers_retained),
	{}
};

static struct kunit_suite centauri_t6050_sleep_suite = {
	.name = "apple-centauri-t6050-sleep",
	.test_cases = centauri_t6050_sleep_cases,
};

kunit_test_suite(centauri_t6050_sleep_suite);
