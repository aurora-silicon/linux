// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the T8132 (M4) DCP's D451/D201 memory across a cold boot:
 * the buffers of the session that ended are handed out again.
 */

#include <kunit/test.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/unaligned.h>

#include "dcp-m4-memory.h"

#define TEST_DVA	0x10000000000ULL

struct spares_ctx {
	struct dcp_m4_spares spares;
	struct dcp_m4_memory memory;
	unsigned int allocs, maps;
};

/* As the driver's: a spare if there is one, else a new buffer. */
static int spares_alloc(void *cookie, u32 size, u64 *phys, u64 *dva)
{
	struct spares_ctx *ctx = cookie;
	struct dcp_m4_spare spare;

	if (dcp_m4_spares_get(&ctx->spares, false, size, &spare)) {
		*phys = spare.phys;
		*dva = spare.dva;
		return 0;
	}
	ctx->allocs++;
	*phys = SZ_4G + (u64)ctx->allocs * SZ_32M;
	*dva = TEST_DVA + (u64)ctx->allocs * SZ_32M;
	return 0;
}

static int spares_map(void *cookie, u64 phys, u64 dva, u32 size)
{
	struct spares_ctx *ctx = cookie;

	/* The DART refuses to map a slot twice: only a buffer not mapped yet gets here. */
	if (!dcp_m4_spares_mapped(&ctx->spares, dva))
		ctx->maps++;
	return 0;
}

static const struct dcp_m4_memory_ops spares_ops = {
	.alloc = spares_alloc,
	.map = spares_map,
};

static int spares_d451(struct spares_ctx *ctx, u32 size)
{
	u8 in[20] = {}, out[28] = {};

	put_unaligned_le32(0x703, in);
	put_unaligned_le64(size, in + 4);
	put_unaligned_le32(4, in + 12);
	return dcp_m4_memory_callback(&ctx->memory, &spares_ops, ctx, 451, in, out);
}

static int spares_d201(struct spares_ctx *ctx, u32 id)
{
	u8 in[12] = {}, out[16] = {};

	put_unaligned_le64(id, in);
	put_unaligned_le32(1, in + 8);
	return dcp_m4_memory_callback(&ctx->memory, &spares_ops, ctx, 201, in, out);
}

/* Every session makes the same requests: only the first one allocates and maps. */
static void spares_sessions(struct kunit *test)
{
	struct spares_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	for (unsigned int session = 0; session < 5; session++) {
		KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_16K), 0);
		KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_1M), 0);
		KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_16K), 0);
		KUNIT_ASSERT_EQ(test, spares_d201(ctx, 1), 0);
		KUNIT_ASSERT_EQ(test, spares_d201(ctx, 2), 0);
		KUNIT_EXPECT_EQ(test, ctx->allocs, 3U);
		KUNIT_EXPECT_EQ(test, ctx->memory.count, 3U);
		KUNIT_EXPECT_EQ(test, dcp_m4_spares_retire(&ctx->spares, &ctx->memory), 0U);
		KUNIT_EXPECT_EQ(test, ctx->memory.count, 0U);
		KUNIT_EXPECT_EQ(test, ctx->memory.bytes, 0U);
	}
	KUNIT_EXPECT_EQ(test, ctx->maps, 2U);
}

/* A mapping outlives a session that does not ask for it. */
static void spares_mapped_kept(struct kunit *test)
{
	struct spares_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_16K), 0);
	KUNIT_ASSERT_EQ(test, spares_d201(ctx, 1), 0);
	dcp_m4_spares_retire(&ctx->spares, &ctx->memory);
	KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_16K), 0);
	dcp_m4_spares_retire(&ctx->spares, &ctx->memory);
	KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_16K), 0);
	KUNIT_ASSERT_EQ(test, spares_d201(ctx, 1), 0);
	KUNIT_EXPECT_EQ(test, ctx->allocs, 1U);
	KUNIT_EXPECT_EQ(test, ctx->maps, 1U);
}

/* Kinds and sizes do not mix, and nothing is handed out twice. */
static void spares_match(struct kunit *test)
{
	struct dcp_m4_spares *spares = kunit_kzalloc(test, sizeof(*spares), GFP_KERNEL);
	struct dcp_m4_spare rtkit = { .cpu = spares, .dva = TEST_DVA, .size = SZ_16K };
	struct dcp_m4_spare d451 = { .phys = SZ_4G, .dva = TEST_DVA + SZ_32M, .size = SZ_16K };
	struct dcp_m4_spare out;

	KUNIT_ASSERT_NOT_NULL(test, spares);
	KUNIT_EXPECT_FALSE(test, dcp_m4_spares_get(spares, true, 0, &out));
	KUNIT_ASSERT_TRUE(test, dcp_m4_spares_put(spares, &d451));
	KUNIT_ASSERT_TRUE(test, dcp_m4_spares_put(spares, &rtkit));
	KUNIT_EXPECT_FALSE(test, dcp_m4_spares_get(spares, true, SZ_32K, &out));
	KUNIT_ASSERT_TRUE(test, dcp_m4_spares_get(spares, true, SZ_16K, &out));
	KUNIT_EXPECT_EQ(test, out.dva, rtkit.dva);
	KUNIT_EXPECT_FALSE(test, dcp_m4_spares_get(spares, true, SZ_16K, &out));
	KUNIT_ASSERT_TRUE(test, dcp_m4_spares_get(spares, false, SZ_16K, &out));
	KUNIT_EXPECT_EQ(test, out.phys, d451.phys);
	KUNIT_EXPECT_FALSE(test, dcp_m4_spares_get(spares, false, SZ_16K, &out));
	KUNIT_EXPECT_FALSE(test, dcp_m4_spares_mapped(spares, 0));
}

/* A buffer that could not be used is there again, and as mapped as before. */
static void spares_unget(struct kunit *test)
{
	struct dcp_m4_spares *spares = kunit_kzalloc(test, sizeof(*spares), GFP_KERNEL);
	struct dcp_m4_spare buffer = {
		.phys = SZ_4G, .dva = TEST_DVA, .size = SZ_16K, .mapped = true,
	};
	struct dcp_m4_spare out;

	KUNIT_ASSERT_NOT_NULL(test, spares);
	KUNIT_ASSERT_TRUE(test, dcp_m4_spares_put(spares, &buffer));
	/* More often than there are slots for mapped ones. */
	for (unsigned int i = 0; i <= ARRAY_SIZE(spares->mapped); i++) {
		KUNIT_ASSERT_TRUE(test, dcp_m4_spares_get(spares, false, SZ_16K, &out));
		KUNIT_EXPECT_TRUE(test, dcp_m4_spares_mapped(spares, TEST_DVA));
		dcp_m4_spares_unget(spares, &out);
		KUNIT_EXPECT_FALSE(test, dcp_m4_spares_mapped(spares, TEST_DVA));
	}
	KUNIT_ASSERT_TRUE(test, dcp_m4_spares_get(spares, false, SZ_16K, &out));
	KUNIT_EXPECT_TRUE(test, out.mapped);
	KUNIT_EXPECT_EQ(test, out.phys, buffer.phys);
}

/* A full list refuses a buffer and keeps the others. */
static void spares_full(struct kunit *test)
{
	struct dcp_m4_spares *spares = kunit_kzalloc(test, sizeof(*spares), GFP_KERNEL);
	struct dcp_m4_spare buffer = { .phys = SZ_4G, .dva = TEST_DVA, .size = SZ_16K };
	struct dcp_m4_spare out;

	KUNIT_ASSERT_NOT_NULL(test, spares);
	for (unsigned int i = 0; i < ARRAY_SIZE(spares->spare); i++)
		KUNIT_ASSERT_TRUE(test, dcp_m4_spares_put(spares, &buffer));
	KUNIT_EXPECT_FALSE(test, dcp_m4_spares_put(spares, &buffer));
	KUNIT_ASSERT_TRUE(test, dcp_m4_spares_get(spares, false, SZ_16K, &out));
	KUNIT_EXPECT_TRUE(test, dcp_m4_spares_put(spares, &buffer));
}

/* An external DCP's own mappings are found again by the buffer, session after session. */
static void spares_ext_mappings(struct kunit *test)
{
	struct spares_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	u64 phys;

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->memory.relaxed = true;
	KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_16K), 0);
	KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_1M), 0);
	phys = ctx->memory.object[0].phys;
	KUNIT_EXPECT_EQ(test, dcp_m4_spares_ext_dva(&ctx->spares, phys, false), 0ULL);
	ctx->memory.object[0].mapped0 = true;
	ctx->memory.object[0].dva0 = TEST_DVA + SZ_64K;
	dcp_m4_spares_retire(&ctx->spares, &ctx->memory);
	KUNIT_EXPECT_TRUE(test, ctx->memory.relaxed);
	KUNIT_EXPECT_EQ(test, dcp_m4_spares_ext_dva(&ctx->spares, phys, false),
			TEST_DVA + SZ_64K);
	KUNIT_EXPECT_EQ(test, dcp_m4_spares_ext_dva(&ctx->spares, phys, true), 0ULL);

	/* The next session maps the same buffer on the other stream only. */
	KUNIT_ASSERT_EQ(test, spares_d451(ctx, SZ_16K), 0);
	KUNIT_ASSERT_EQ(test, ctx->memory.object[0].phys, phys);
	ctx->memory.object[0].mapped16 = true;
	ctx->memory.object[0].dva16 = TEST_DVA + SZ_128K;
	dcp_m4_spares_retire(&ctx->spares, &ctx->memory);
	KUNIT_EXPECT_EQ(test, dcp_m4_spares_ext_dva(&ctx->spares, phys, false),
			TEST_DVA + SZ_64K);
	KUNIT_EXPECT_EQ(test, dcp_m4_spares_ext_dva(&ctx->spares, phys, true),
			TEST_DVA + SZ_128K);
	KUNIT_EXPECT_EQ(test, dcp_m4_spares_ext_dva(&ctx->spares, 0, true), 0ULL);
	KUNIT_EXPECT_EQ(test, ctx->allocs, 2U);
}

static struct kunit_case m4_memory_cases[] = {
	KUNIT_CASE(spares_ext_mappings),
	KUNIT_CASE(spares_sessions),
	KUNIT_CASE(spares_mapped_kept),
	KUNIT_CASE(spares_match),
	KUNIT_CASE(spares_unget),
	KUNIT_CASE(spares_full),
	{}
};

static struct kunit_suite m4_memory_suite = {
	.name = "apple-dcp-m4-memory",
	.test_cases = m4_memory_cases,
};

kunit_test_suite(m4_memory_suite);
MODULE_DESCRIPTION("T8132 DCP memory tests");
MODULE_LICENSE("Dual MIT/GPL");
