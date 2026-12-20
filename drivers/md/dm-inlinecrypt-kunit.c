// SPDX-License-Identifier: GPL-2.0-only
/* Included by dm-inlinecrypt.c */
#include <kunit/test.h>

static void inlinecrypt_single_unit_test(struct kunit *test)
{
	struct inlinecrypt_ctx ctx = { .sector_bits = SECTOR_SHIFT };

	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 1), 1);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, 0);

	ctx.sector_bits = 12;
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 8), 1);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, 0);
}

static void inlinecrypt_dun_width_test(struct kunit *test)
{
	struct inlinecrypt_ctx ctx = { .sector_bits = 12, .iv_offset = 254 * 8 };

	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 16), 1);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, 255);
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 24), 2);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, 256);
}

static void inlinecrypt_last_sector_test(struct kunit *test)
{
	struct inlinecrypt_ctx ctx = { .sector_bits = SECTOR_SHIFT, .iv_offset = U64_MAX };

	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 0), 0);
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 1), 8);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, U64_MAX);
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 2), 0);

	ctx.sector_bits = 12;
	ctx.iv_offset = U64_MAX - 7;
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 8), 8);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, U64_MAX >> 3);
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 16), 0);
}

static struct kunit_case inlinecrypt_test_cases[] = {
	KUNIT_CASE(inlinecrypt_single_unit_test),
	KUNIT_CASE(inlinecrypt_dun_width_test),
	KUNIT_CASE(inlinecrypt_last_sector_test),
	{}
};

static struct kunit_suite inlinecrypt_test_suite = {
	.name = "dm-inlinecrypt",
	.test_cases = inlinecrypt_test_cases,
};
kunit_test_suite(inlinecrypt_test_suite);
