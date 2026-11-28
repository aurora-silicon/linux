// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the diag shim's failure counts: they count since the probe
 * that registered the group, so a later registration starts them at 0.
 * Included from diag_shim.c. Runs with no SEP: the group goes on a KUnit device.
 */
#include <kunit/device.h>
#include <kunit/test.h>

static unsigned int diag_test_read(struct kunit *test, struct device *dev,
				   ssize_t (*show)(struct device *, struct device_attribute *, char *),
				   struct device_attribute *attr)
{
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	unsigned int value;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_GT(test, show(dev, attr, buf), 0);
	KUNIT_ASSERT_EQ(test, kstrtouint(strim(buf), 10, &value), 0);
	return value;
}

static void diag_failure_counts_start_at_each_probe(struct kunit *test)
{
	struct device *first = kunit_device_register(test, "sep-diag-test.0");
	struct device *second = kunit_device_register(test, "sep-diag-test.1");

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, first);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, second);

	/* A bind that registered and then failed its attach. */
	KUNIT_ASSERT_EQ(test, sep_diag_register(first, "test", 4, false, false, false), 0);
	sep_diag_sensor_bringup_failed();
	sep_diag_sensor_bringup_failed();
	sep_diag_capture_frame_error();
	KUNIT_EXPECT_EQ(test, diag_test_read(test, first, sensor_bringup_failures_show,
					     &dev_attr_sensor_bringup_failures), 2U);
	KUNIT_EXPECT_EQ(test, diag_test_read(test, first, capture_frame_errors_show,
					     &dev_attr_capture_frame_errors), 1U);

	/* The next probe in the same module lifetime counts from 0. */
	KUNIT_ASSERT_EQ(test, sep_diag_register(second, "test", 4, false, false, false), 0);
	KUNIT_EXPECT_EQ(test, diag_test_read(test, second, sensor_bringup_failures_show,
					     &dev_attr_sensor_bringup_failures), 0U);
	KUNIT_EXPECT_EQ(test, diag_test_read(test, second, capture_frame_errors_show,
					     &dev_attr_capture_frame_errors), 0U);
	sep_diag_capture_frame_error();
	KUNIT_EXPECT_EQ(test, diag_test_read(test, second, capture_frame_errors_show,
					     &dev_attr_capture_frame_errors), 1U);
}

static struct kunit_case diag_shim_test_cases[] = {
	KUNIT_CASE(diag_failure_counts_start_at_each_probe),
	{}
};

static struct kunit_suite diag_shim_test_suite = {
	.name = "apple-sep-diag-shim",
	.test_cases = diag_shim_test_cases,
};
kunit_test_suite(diag_shim_test_suite);
