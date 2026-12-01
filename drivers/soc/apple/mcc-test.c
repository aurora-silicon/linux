// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by mcc.c to exercise allocation failure and cache handoff. */
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/sizes.h>

struct apple_mcc_test {
	struct apple_mcc mcc;
	unsigned int reject_plane;
	unsigned long attempted;
	unsigned long disabled;
	unsigned long flushed;
	u32 dcs_val[MCC_T8132_DCS_MAX_CH];
	unsigned int dcs_reads[MCC_T8132_DCS_MAX_CH];
	unsigned int dcs_writes[MCC_T8132_DCS_MAX_CH];
};

static u32 apple_mcc_test_dramcfg_read(struct apple_mcc *mcc, unsigned int ch)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->dcs_reads[ch]++;
	return ctx->dcs_val[ch];
}

static void apple_mcc_test_dramcfg_write(struct apple_mcc *mcc, unsigned int ch,
					 u32 val)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->dcs_writes[ch]++;
	ctx->dcs_val[ch] = val;
}

static void apple_mcc_test_write(struct apple_mcc *mcc, unsigned int plane,
				 u32 val, u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	if (offset == MCC_ALLOC_DISABLE) {
		if (val) {
			ctx->disabled |= BIT(plane);
		} else {
			ctx->attempted |= BIT(plane);
			if (plane == ctx->reject_plane)
				return;
		}
	}
	if (offset == MCC_CACHE_FLUSH) {
		ctx->flushed |= BIT(plane);
		/* Model a cache whose flush completes immediately. */
		val = 0;
	}
	writel(val, mcc->planes[plane] + offset);
}

static struct apple_mcc_test *apple_mcc_test_alloc(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	mcc->nr_planes = 3;
	ctx->reject_plane = MCC_MAX_PLANES;
	for (i = 0; i < mcc->nr_planes; i++) {
		mcc->planes[i] = (__force void __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, mcc->planes[i]);
		writel(1, mcc->planes[i] + MCC_ALLOC_DISABLE);
		writel(1, mcc->planes[i] + MCC_CACHE_WAYS);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 1), mcc->planes[i] + MCC_CACHE_POWER);
	}
	test->priv = ctx;
	kunit_activate_static_stub(test, apple_mcc_writel, apple_mcc_test_write);
	return ctx;
}

static void apple_mcc_test_partial_enable(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	unsigned int i;

	ctx->reject_plane = 1;
	KUNIT_EXPECT_EQ(test, apple_mcc_enable(mcc), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->attempted, BIT(0) | BIT(1));
	/* The failed plane's state is uncertain, so include it in cleanup. */
	KUNIT_EXPECT_EQ(test, ctx->disabled, BIT(0) | BIT(1));
	KUNIT_EXPECT_EQ(test, ctx->flushed, BIT(0) | BIT(1));
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 1U);
}

static void apple_mcc_test_quiesce(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;

	KUNIT_ASSERT_EQ(test, apple_mcc_enable(mcc), 0);
	mcc->enabled = true;
	apple_mcc_quiesce(mcc);
	KUNIT_EXPECT_EQ(test, ctx->attempted, 7UL);
	KUNIT_EXPECT_EQ(test, ctx->disabled, 7UL);
	KUNIT_EXPECT_EQ(test, ctx->flushed, 7UL);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
}

static void apple_mcc_test_not_ready(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;

	writel(0, mcc->planes[1] + MCC_CACHE_WAYS);
	KUNIT_EXPECT_EQ(test, apple_mcc_enable(mcc), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->attempted, 0UL);
	KUNIT_EXPECT_EQ(test, ctx->disabled, 0UL);
	KUNIT_EXPECT_EQ(test, ctx->flushed, 0UL);
}

static void apple_mcc_test_t8103_dcs_lp(struct kunit *test)
{
	struct apple_mcc *mcc;
	u32 *bcast, *dcs;
	unsigned int ch;

	mcc = kunit_kzalloc(test, sizeof(*mcc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mcc);
	bcast = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	dcs = kunit_kzalloc(test, T8103_DCS_NCHAN * 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bcast);
	KUNIT_ASSERT_NOT_NULL(test, dcs);

	mcc->bcast = (__force void __iomem *)bcast;
	mcc->dcs = (__force void __iomem *)dcs;
	mcc->dcs_stride = 0x100;
	mcc->dcs_lp = true;

	writel(0x00c8000a, mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		writel(0x070a0100 + ch, mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL);

	apple_mcc_t8103_enable_lp(mcc, true);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP),
			0x00c8000aU | T8103_MCC_BCAST_LP_EN);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				(0x070a0100U + ch) | T8103_DCS_CTL_LP);

	/* Simulate a firmware-driven sleep clearing the gating bits; resume re-applies them. */
	writel(0x00c8000a, mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		writel(0x070a0000 + ch, mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL);

	apple_mcc_t8103_enable_lp(mcc, false);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP),
			0x00c8000aU | T8103_MCC_BCAST_LP_EN);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				(0x070a0000U + ch) | T8103_DCS_CTL_LP);

	/* Teardown restores the pre-probe register values saved at probe. */
	apple_mcc_t8103_restore_lp(mcc);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP), 0x00c8000aU);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				0x070a0100U + ch);
}

static void apple_mcc_test_t8132_dramcfg_pa(struct kunit *test)
{
	static const phys_addr_t pa[2] = { 0x220000000ULL, 0x222000000ULL };

	KUNIT_EXPECT_EQ(test, (u64)apple_mcc_t8132_dramcfg_pa(pa, 0), 0x220401d48ULL);
	KUNIT_EXPECT_EQ(test, (u64)apple_mcc_t8132_dramcfg_pa(pa, 1), 0x220601d48ULL);
	KUNIT_EXPECT_EQ(test, (u64)apple_mcc_t8132_dramcfg_pa(pa, 2), 0x220801d48ULL);
	KUNIT_EXPECT_EQ(test, (u64)apple_mcc_t8132_dramcfg_pa(pa, 3), 0x220a01d48ULL);
	KUNIT_EXPECT_EQ(test, (u64)apple_mcc_t8132_dramcfg_pa(pa, 4), 0x222401d48ULL);
	KUNIT_EXPECT_EQ(test, (u64)apple_mcc_t8132_dramcfg_pa(pa, 7), 0x222a01d48ULL);
}

static struct apple_mcc_test *apple_mcc_test_alloc_t8132(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	unsigned int ch;

	mcc->retained = true;
	mcc->nr_planes = 2;
	mcc->plane_pa[0] = 0x220000000ULL;
	mcc->plane_pa[1] = 0x222000000ULL;
	for (ch = 0; ch < MCC_T8132_DCS_MAX_CH; ch++) {
		mcc->dcs_regs[ch] = (__force void __iomem *)(uintptr_t)(0x1000 + ch * 0x100);
		ctx->dcs_val[ch] = 0x0813057fU;
	}
	kunit_activate_static_stub(test, apple_mcc_dramcfg_readl,
				   apple_mcc_test_dramcfg_read);
	kunit_activate_static_stub(test, apple_mcc_dramcfg_writel,
				   apple_mcc_test_dramcfg_write);
	return ctx;
}

static void apple_mcc_test_t8132_dramcfg_default_off(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc_t8132(test);
	struct apple_mcc *mcc = &ctx->mcc;
	unsigned int ch;

	t8132_dramcfg_fast = false;
	t8132_dramcfg_mask = MCC_T8132_DRAMCFG_MASK_DEFAULT;
	t8132_dramcfg_val = MCC_T8132_DRAMCFG_FAST_DEFAULT;
	mcc->dramcfg_want = true;
	apple_mcc_t8132_dramcfg_sync_locked(mcc);

	for (ch = 0; ch < MCC_T8132_DCS_MAX_CH; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_reads[ch], 0U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_writes[ch], 0U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_val[ch], 0x0813057fU);
	}
	KUNIT_EXPECT_EQ(test, mcc->dramcfg_active, 0UL);
}

static void apple_mcc_test_t8132_dramcfg_toggle_and_restore(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc_t8132(test);
	struct apple_mcc *mcc = &ctx->mcc;

	t8132_dramcfg_fast = true;
	t8132_dramcfg_mask = 0x05;
	t8132_dramcfg_val = 0x133;

	/* Entering top DCS writes 0x133 only to masked channels 0 and 2. */
	mcc->dramcfg_want = true;
	apple_mcc_t8132_dramcfg_sync_locked(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_val[0], 0x133U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_val[2], 0x133U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_val[1], 0x0813057fU);
	KUNIT_EXPECT_EQ(test, ctx->dcs_reads[1], 0U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_writes[1], 0U);
	KUNIT_EXPECT_EQ(test, mcc->dramcfg_active, 0x05UL);

	/* Repeated active sync is idempotent. */
	apple_mcc_t8132_dramcfg_sync_locked(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_writes[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_writes[2], 1U);

	/* Dropping DCS restores boot word on idle. */
	mcc->dramcfg_want = false;
	apple_mcc_t8132_dramcfg_sync_locked(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_val[0], 0x0813057fU);
	KUNIT_EXPECT_EQ(test, ctx->dcs_val[2], 0x0813057fU);
	KUNIT_EXPECT_EQ(test, mcc->dramcfg_active, 0UL);

	/* Re-entering fast mode reuses saved boot word without re-reading. */
	mcc->dramcfg_want = true;
	apple_mcc_t8132_dramcfg_sync_locked(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_val[0], 0x133U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_reads[0], 1U);

	/* Disabling runtime param restores immediately. */
	t8132_dramcfg_fast = false;
	apple_mcc_t8132_dramcfg_sync_locked(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_val[0], 0x0813057fU);
	KUNIT_EXPECT_EQ(test, ctx->dcs_val[2], 0x0813057fU);
	KUNIT_EXPECT_EQ(test, mcc->dramcfg_active, 0UL);
}

static struct kunit_case apple_mcc_test_cases[] = {
	KUNIT_CASE(apple_mcc_test_partial_enable),
	KUNIT_CASE(apple_mcc_test_quiesce),
	KUNIT_CASE(apple_mcc_test_not_ready),
	KUNIT_CASE(apple_mcc_test_t8103_dcs_lp),
	KUNIT_CASE(apple_mcc_test_t8132_dramcfg_pa),
	KUNIT_CASE(apple_mcc_test_t8132_dramcfg_default_off),
	KUNIT_CASE(apple_mcc_test_t8132_dramcfg_toggle_and_restore),
	{}
};

static struct kunit_suite apple_mcc_test_suite = {
	.name = "apple-mcc",
	.test_cases = apple_mcc_test_cases,
};

kunit_test_suite(apple_mcc_test_suite);
