// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the read-only /sys/firmware/apple/adt export helpers.
 */
#include <kunit/test.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>

#include "adt-sysfs-internal.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

static void apple_adt_test_size_bounds(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, apple_adt_size_valid(0));
	KUNIT_EXPECT_FALSE(test, apple_adt_size_valid(APPLE_ADT_HEADER_SIZE - 1));
	KUNIT_EXPECT_TRUE(test, apple_adt_size_valid(APPLE_ADT_HEADER_SIZE));
	KUNIT_EXPECT_TRUE(test, apple_adt_size_valid(SZ_64K));
	KUNIT_EXPECT_TRUE(test, apple_adt_size_valid(APPLE_ADT_MAX_SIZE));
	KUNIT_EXPECT_FALSE(test, apple_adt_size_valid(APPLE_ADT_MAX_SIZE + 1));
	KUNIT_EXPECT_FALSE(test, apple_adt_size_valid(U64_MAX));
}

static void apple_adt_test_header_validation(struct kunit *test)
{
	u8 buf[64];

	memset(buf, 0, sizeof(buf));
	KUNIT_EXPECT_FALSE(test, apple_adt_header_valid(NULL, sizeof(buf)));
	KUNIT_EXPECT_FALSE(test, apple_adt_header_valid(buf, sizeof(buf)));

	/* One property header (36 bytes) + 8-byte node header = 44 bytes minimum. */
	put_unaligned_le32(1, buf);
	put_unaligned_le32(0, buf + 4);
	KUNIT_EXPECT_TRUE(test, apple_adt_header_valid(buf, sizeof(buf)));
	KUNIT_EXPECT_TRUE(test, apple_adt_header_valid(buf, 44));
	KUNIT_EXPECT_FALSE(test, apple_adt_header_valid(buf, 43));

	/* Two properties need at least 8 + 72 = 80 bytes. */
	put_unaligned_le32(2, buf);
	KUNIT_EXPECT_FALSE(test, apple_adt_header_valid(buf, sizeof(buf)));

	/* Out-of-range counts fail closed. */
	put_unaligned_le32(APPLE_ADT_MAX_PROPS + 1, buf);
	put_unaligned_le32(0, buf + 4);
	KUNIT_EXPECT_FALSE(test, apple_adt_header_valid(buf, APPLE_ADT_MAX_SIZE));

	put_unaligned_le32(1, buf);
	put_unaligned_le32(APPLE_ADT_MAX_CHILDREN + 1, buf + 4);
	KUNIT_EXPECT_FALSE(test, apple_adt_header_valid(buf, sizeof(buf)));
}

static void apple_adt_test_simple_ro_attr(struct kunit *test)
{
	static const u8 payload[64] = { 1, 0, 0, 0, 0, 0, 0, 0, 'n', 'a', 'm', 'e' };
	const struct bin_attribute attr = {
		.attr = { .name = "adt", .mode = 0400 },
		.size = sizeof(payload),
		.read = sysfs_bin_attr_simple_read,
		.private = (void *)payload,
	};
	char out[16];
	ssize_t n;

	KUNIT_EXPECT_EQ(test, attr.attr.mode, 0400);
	KUNIT_EXPECT_NULL(test, attr.write);

	n = sysfs_bin_attr_simple_read(NULL, NULL, &attr, out, 0, 12);
	KUNIT_EXPECT_EQ(test, n, 12);
	KUNIT_EXPECT_MEMEQ(test, out, payload, 12);

	n = sysfs_bin_attr_simple_read(NULL, NULL, &attr, out, 8, 4);
	KUNIT_EXPECT_EQ(test, n, 4);
	KUNIT_EXPECT_MEMEQ(test, out, "name", 4);

	n = sysfs_bin_attr_simple_read(NULL, NULL, &attr, out, sizeof(payload) - 4, 4);
	KUNIT_EXPECT_EQ(test, n, 4);
	KUNIT_EXPECT_MEMEQ(test, out, payload + sizeof(payload) - 4, 4);
}

static struct kunit_case apple_adt_test_cases[] = {
	KUNIT_CASE(apple_adt_test_size_bounds),
	KUNIT_CASE(apple_adt_test_header_validation),
	KUNIT_CASE(apple_adt_test_simple_ro_attr),
	{}
};

static struct kunit_suite apple_adt_test_suite = {
	.name = "apple-adt-sysfs",
	.test_cases = apple_adt_test_cases,
};

kunit_test_suite(apple_adt_test_suite);

MODULE_DESCRIPTION("KUnit tests for Apple ADT sysfs export");
MODULE_LICENSE("Dual MIT/GPL");
