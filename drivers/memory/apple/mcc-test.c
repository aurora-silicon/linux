// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by mcc.c to exercise allocation failure and cache handoff. */
#include <kunit/device.h>
#include <kunit/platform_device.h>
#include <kunit/test.h>
#include <linux/ioport.h>
#include <linux/sizes.h>
#include <linux/vmalloc.h>

struct apple_mcc_test {
	struct apple_mcc mcc;
	unsigned int reject_plane;
	unsigned int stuck_flush_plane;
	unsigned long attempted;
	unsigned long disabled;
	unsigned long flushed;
	u32 dcs_ctl_val[MCC_MAX_DCS_CH];
	unsigned int dcs_ctl_reads[MCC_MAX_DCS_CH];
	unsigned int dcs_ctl_writes[MCC_MAX_DCS_CH];
	u32 dcs_ps_val[MCC_MAX_DCS_CH];
	u32 amcc_ps_val[MCC_MAX_DCS_CH];
	unsigned int pmgr_reads;
	unsigned int t8132_disable_calls;
	unsigned int t8132_enable_calls;
	int t8132_disable_ret;
	int restored_cold;
	unsigned int ioremap_calls;
	unsigned int ioremap_fail_on;
	resource_size_t last_ioremap_base;
	resource_size_t last_ioremap_size;
	void *dummy_io;
	u32 t8103_ways_ctrl[T8103_MCC_NPLANES];
	u32 t8103_ways_status[T8103_MCC_NPLANES];
	unsigned int t8103_plane_writes[T8103_MCC_NPLANES];
	unsigned int t8103_stuck_off_plane;
	unsigned int t8103_stuck_on_plane;
	unsigned int t8103_drain_polls[T8103_MCC_NPLANES];
};

static int apple_mcc_test_disable_t8132(struct apple_mcc *mcc)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->t8132_disable_calls++;
	return ctx->t8132_disable_ret;
}

static int apple_mcc_test_enable_t8132(struct apple_mcc *mcc)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->t8132_enable_calls++;
	return 0;
}

#ifdef CONFIG_HIBERNATION
static int apple_mcc_test_restored_cold(void)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	return ctx->restored_cold;
}
#endif

static u32 apple_mcc_test_pmgr_read(struct apple_mcc *mcc, void __iomem *reg)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->pmgr_reads++;
	return readl(reg);
}

static u32 apple_mcc_test_dcs_ctl_read(struct apple_mcc *mcc, unsigned int ch)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->dcs_ctl_reads[ch]++;
	return ctx->dcs_ctl_val[ch];
}

static void apple_mcc_test_dcs_ctl_write(struct apple_mcc *mcc, unsigned int ch,
					 u32 val)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->dcs_ctl_writes[ch]++;
	ctx->dcs_ctl_val[ch] = val;
}

static void __iomem *apple_mcc_test_ioremap_np(struct device *dev,
					       resource_size_t base,
					       resource_size_t size)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->ioremap_calls++;
	ctx->last_ioremap_base = base;
	ctx->last_ioremap_size = size;
	if (ctx->ioremap_fail_on && ctx->ioremap_calls == ctx->ioremap_fail_on)
		return NULL;
	return (__force void __iomem *)ctx->dummy_io;
}

#ifdef CONFIG_SUSPEND
static u32 apple_mcc_test_t8103_status(u32 data_ways, u32 tag_ways)
{
	return FIELD_PREP(T8103_MCC_WAYS_DATA, data_ways) |
	       FIELD_PREP(T8103_MCC_WAYS_TAG, tag_ways);
}

static u32 apple_mcc_test_t8103_plane_readl(struct apple_mcc *mcc,
					    unsigned int plane, u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	if (offset == T8103_MCC_WAYS_STATUS) {
		if (ctx->t8103_drain_polls[plane]) {
			ctx->t8103_drain_polls[plane]--;
			if (!ctx->t8103_drain_polls[plane])
				ctx->t8103_ways_status[plane] =
					apple_mcc_test_t8103_status(ctx->t8103_ways_ctrl[plane],
								    ctx->t8103_ways_ctrl[plane]);
		}
		return ctx->t8103_ways_status[plane];
	}
	if (offset == T8103_MCC_WAYS)
		return ctx->t8103_ways_ctrl[plane];
	return 0;
}

static void apple_mcc_test_t8103_plane_writel(struct apple_mcc *mcc,
					      unsigned int plane, u32 value,
					      u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	if (offset != T8103_MCC_WAYS)
		return;
	ctx->t8103_plane_writes[plane]++;
	ctx->t8103_ways_ctrl[plane] = value;
	if (!value && plane == ctx->t8103_stuck_off_plane)
		return;
	if (value && plane == ctx->t8103_stuck_on_plane)
		return;
	if (ctx->t8103_drain_polls[plane]) {
		ctx->t8103_ways_status[plane] = apple_mcc_test_t8103_status(8, 8);
		return;
	}
	ctx->t8103_ways_status[plane] = apple_mcc_test_t8103_status(value, value);
}
#endif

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
		/* Model a cache whose flush completes unless injected as stuck. */
		if (plane != ctx->stuck_flush_plane)
			val = 0;
	}
	if (offset == MCC_CACHE_WAYS) {
		writel(val, mcc->planes[plane] + offset);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, val) |
		       FIELD_PREP(MCC_CACHE_TAGS_POWERED, val),
		       mcc->planes[plane] + MCC_CACHE_POWER);
		return;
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
	ctx->stuck_flush_plane = MCC_MAX_PLANES;
	for (i = 0; i < mcc->nr_planes; i++) {
		void *plane;

		plane = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, plane);
		mcc->planes[i] = (__force void __iomem *)plane;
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
	KUNIT_EXPECT_EQ(test, apple_mcc_quiesce(mcc), 0);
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

static void apple_mcc_test_t8132_dcs_pg(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	test->priv = ctx;
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);

	/* Absent DCS child node (older DTB or T8122): zero MMIO. */
	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 0U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 0U);
	}

	/* Four populated T8132 channels; ch 2 already has BIT(12) set at boot. */
	mcc->nr_dcs_ctl = 4;
	ctx->dcs_ctl_val[0] = 0x07070100U;
	ctx->dcs_ctl_val[1] = 0x07070100U;
	ctx->dcs_ctl_val[2] = 0x07071100U;
	ctx->dcs_ctl_val[3] = 0x07070100U;

	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 4; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 1U);
	}
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[1], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[2], 0U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[3], 1U);

	/* Restore clears only BIT(12) on channels where boot had it clear. */
	ctx->dcs_ctl_val[0] |= BIT(4);
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070110U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[3], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[2], 0U);

	/* Redundant restore while inactive does zero MMIO. */
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 2U);

	/* Deep-sleep resume reapplies BIT(12) while keeping saved boot bits. */
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	apple_mcc_dcs_pg_enable(mcc, false);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 4; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);

	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[3], 0x07070100U);
}

static void apple_mcc_test_t8132_s2idle_slc(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	suspend_state_t saved_target = pm_suspend_target_state;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-s2idle-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	dev_set_drvdata(mcc->dev, mcc);
	mcc->retained = apple_mcc_t8132_hw.retained;
	mcc->s2idle_slc_off = apple_mcc_t8132_hw.s2idle_slc_off;
	mcc->enabled = true;
	mcc->nr_planes = 2;
	mcc->nr_dcs_ctl = 4;
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	test->priv = ctx;

	KUNIT_EXPECT_TRUE(test, apple_mcc_t8132_hw.s2idle_slc_off);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8122_hw.s2idle_slc_off);

	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);
	kunit_activate_static_stub(test, apple_mcc_disable_t8132,
				   apple_mcc_test_disable_t8132);
	kunit_activate_static_stub(test, apple_mcc_enable_t8132,
				   apple_mcc_test_enable_t8132);

	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07071100U);

	/* T8132 s2idle powers off SLC while keeping DCS dynamic power gating active. */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 1U);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_TRUE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_sleep_restored);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);

	/* Channel 2 drops BIT(12) across s2idle; resume re-enables SLC and re-syncs DCS. */
	ctx->dcs_ctl_val[2] = 0x07070100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[2], 2U);

	/* Later teardown still restores original boot DCS_CTL words. */
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07070100U);

	/* Write-back timeout refuses s2idle without clearing enabled. */
	ctx->t8132_disable_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);

	/* T8122 is retained for deep sleep but must not power off SLC in s2idle. */
	ctx->t8132_disable_ret = 0;
	mcc->retained = apple_mcc_t8122_hw.retained;
	mcc->s2idle_slc_off = apple_mcc_t8122_hw.s2idle_slc_off;
	KUNIT_EXPECT_TRUE(test, mcc->retained);
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 2U);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);

	pm_suspend_target_state = saved_target;
#endif
}

/*
 * T6030: two multicast apertures of three planes each, 0x40000 apart. The real retained enable
 * reads every plane's control (+0x1c00) and status (+0x1c04): all on is confirmed without a write,
 * and one plane off behind the second aperture makes the cache neither on nor off.
 */
static void apple_mcc_test_t6030_planes(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int a, p;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t6030_hw.retained);
	KUNIT_EXPECT_EQ(test, apple_mcc_t6030_hw.amcc_planes, 3U);
	KUNIT_EXPECT_EQ(test, apple_mcc_t6030_hw.slc_status_on, 0x2100U);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6030_hw.s2idle_slc_off);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6030_hw.dcs_pg);
	mcc->retained = apple_mcc_t6030_hw.retained;
	mcc->amcc_planes = apple_mcc_t6030_hw.amcc_planes;
	mcc->slc_status_on = apple_mcc_t6030_hw.slc_status_on;
	mcc->nr_planes = 2;
	for (a = 0; a < mcc->nr_planes; a++) {
		void *aperture = kunit_kzalloc(test, 2 * 0x40000 + SZ_16K, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, aperture);
		mcc->planes[a] = (__force void __iomem *)aperture;
		for (p = 0; p < mcc->amcc_planes; p++) {
			writel(1, mcc->planes[a] + p * 0x40000 + 0x1c00);
			writel(0x2100, mcc->planes[a] + p * 0x40000 + 0x1c04);
		}
	}
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), 0);
	writel(0, mcc->planes[1] + 2 * 0x40000 + 0x1c00);
	writel(0, mcc->planes[1] + 2 * 0x40000 + 0x1c04);
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), -EBUSY);
}

static void apple_mcc_test_vfree(void *ptr)
{
	vfree(ptr);
}

/*
 * T6031: eight multicast apertures of four 12-way planes each (0x18c0), 0x40000
 * apart. Confirm all 32 planes are checked, and that a mismatched way count or
 * a powered-off plane behind the last aperture fails closed with -EBUSY.
 */
static void apple_mcc_test_t6031_planes(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int a, p;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t6031_hw.retained);
	KUNIT_EXPECT_EQ(test, apple_mcc_t6031_hw.amcc_planes, 4U);
	KUNIT_EXPECT_EQ(test, apple_mcc_t6031_hw.slc_status_on, 0x18c0U);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6031_hw.s2idle_slc_off);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6031_hw.dcs_pg);
	mcc->retained = apple_mcc_t6031_hw.retained;
	mcc->amcc_planes = apple_mcc_t6031_hw.amcc_planes;
	mcc->slc_status_on = apple_mcc_t6031_hw.slc_status_on;
	mcc->nr_planes = 8;
	for (a = 0; a < mcc->nr_planes; a++) {
		void *aperture = vzalloc(3 * 0x40000 + SZ_16K);

		KUNIT_ASSERT_NOT_NULL(test, aperture);
		KUNIT_ASSERT_EQ(test, 0,
				kunit_add_action_or_reset(test, apple_mcc_test_vfree,
							  aperture));
		mcc->planes[a] = (__force void __iomem *)aperture;
		for (p = 0; p < mcc->amcc_planes; p++) {
			writel(1, mcc->planes[a] + p * 0x40000 + 0x1c00);
			writel(0x18c0, mcc->planes[a] + p * 0x40000 + 0x1c04);
		}
	}
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), 0);
	/* Wrong way count (16-way 0x2100 instead of 12-way 0x18c0) must reject. */
	writel(0x2100, mcc->planes[7] + 3 * 0x40000 + 0x1c04);
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), -EBUSY);
	/* One plane powered off behind the eighth aperture must also reject. */
	writel(0, mcc->planes[7] + 3 * 0x40000 + 0x1c00);
	writel(0, mcc->planes[7] + 3 * 0x40000 + 0x1c04);
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), -EBUSY);
}

static void apple_mcc_test_t8132_hibernation_restore(struct kunit *test)
{
#ifdef CONFIG_HIBERNATION
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-hib-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	dev_set_drvdata(mcc->dev, mcc);
	mcc->retained = apple_mcc_t8132_hw.retained;
	mcc->enabled = true;
	mcc->nr_planes = 2;
	mcc->nr_dcs_ctl = 4;
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	/* Channel 2 already had BIT(12) set at boot. */
	ctx->dcs_ctl_val[2] = 0x07071100U;
	test->priv = ctx;

	kunit_activate_static_stub(test, apple_mcc_restored_cold,
				   apple_mcc_test_restored_cold);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);
	kunit_activate_static_stub(test, apple_mcc_enable_t8132,
				   apple_mcc_test_enable_t8132);

	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_ASSERT_TRUE(test, mcc->dcs_pg_active);

	/* Warm (non-cold) restore leaves hardware untouched. */
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	ctx->restored_cold = 0;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);

	/* Cold restore re-enables SLC and re-applies DCS dynamic power gating. */
	ctx->restored_cold = 1;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 4; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);

	/* Cold restore still re-applies DCS power gating even if SLC stayed off. */
	mcc->enabled = false;
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 1U);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 4; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);

	/* Original boot DCS_CTL bits were not overwritten across restore. */
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[3], 0x07070100U);

	/* Cold restore does not re-enable DCS power gating when inactive. */
	ctx->dcs_ctl_val[0] = 0x07070100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);
#endif
}

static void apple_mcc_test_t8103_rmw_restore(struct kunit *test)
{
	struct apple_mcc *mcc;
	void *bcast, *dcs;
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

	writel(0x00c8000aU, mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		writel(0x070a0100U + ch, mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL);

	apple_mcc_t8103_enable_lp(mcc, true);

	/* Unrelated bits modified after probe must survive restore. */
	writel(readl(mcc->bcast + T8103_MCC_BCAST_LP) | BIT(4),
	       mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++) {
		void __iomem *reg = mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL;

		writel(readl(reg) | BIT(16), reg);
	}

	apple_mcc_t8103_restore_lp(mcc);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP),
			0x00c8000aU | BIT(4));
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				(0x070a0100U + ch) | BIT(16));
}

static void apple_mcc_test_turn_off_and_boot_dma_lost(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-turnoff-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	mcc->retained = apple_mcc_t8132_hw.retained;
	mcc->s2idle_slc_off = apple_mcc_t8132_hw.s2idle_slc_off;
	test->priv = ctx;

	kunit_activate_static_stub(test, apple_mcc_disable_t8132,
				   apple_mcc_test_disable_t8132);

	/*
	 * Unbind after an -EBUSY probe has enabled == false but may still have
	 * retained SLC planes allocating; turn_off() must still disable once.
	 */
	mcc->enabled = false;
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 1U);

	/* A write-back timeout does not mark turned_off, allowing a later retry. */
	mcc->turned_off = false;
	ctx->t8132_disable_ret = -ETIMEDOUT;
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 2U);
	KUNIT_EXPECT_FALSE(test, mcc->turned_off);
	ctx->t8132_disable_ret = 0;
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 3U);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);

	/* Enabled retained controller disables once, then ignores a repeat call. */
	mcc->turned_off = false;
	mcc->enabled = true;
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);

	/* Detach in s2idle clears sleep/s2idle state without redundant disable. */
	mcc->turned_off = false;
	mcc->enabled = false;
	mcc->sleep_disabled = true;
	mcc->s2idle_disabled = true;
	apple_mcc_boot_dma_lost(&mcc->boot_dma);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);

	/* Detach in deep sleep skips disable and suppresses repeat unbind MMIO. */
	mcc->turned_off = false;
	mcc->enabled = false;
	mcc->sleep_disabled = true;
	mcc->s2idle_disabled = false;
	apple_mcc_boot_dma_lost(&mcc->boot_dma);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);
}

static void apple_mcc_test_t6000_dcs_pg(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	unsigned int saved_flags = pm_suspend_global_flags;
#endif
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-t6000-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	dev_set_drvdata(mcc->dev, mcc);
	mcc->dcs_amcc_pg = true;
	mcc->nr_dcs_ctl = MCC_MAX_DCS_CH;
	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	test->priv = ctx;

	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);

	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);

#ifdef CONFIG_SUSPEND
	/* s2idle keeps DCS_CTL live without firmware intervention. */
	pm_suspend_global_flags = 0;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[MCC_MAX_DCS_CH - 1], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[MCC_MAX_DCS_CH - 1], 1U);

	/*
	 * Firmware deep sleep does zero MMIO writes when BIT(12) survives, and
	 * self-heals any channel whose BIT(12) was cleared.
	 */
	pm_suspend_global_flags = PM_SUSPEND_FLAG_FW_SUSPEND;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 2U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 1U);
	}

	ctx->dcs_ctl_val[MCC_MAX_DCS_CH - 1] = 0x07070100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[MCC_MAX_DCS_CH - 1], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[MCC_MAX_DCS_CH - 1], 2U);
#endif

#ifdef CONFIG_HIBERNATION
	kunit_activate_static_stub(test, apple_mcc_restored_cold,
				   apple_mcc_test_restored_cold);
	ctx->restored_cold = 1;
	ctx->dcs_ctl_val[MCC_MAX_DCS_CH - 1] = 0x07070100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[MCC_MAX_DCS_CH - 1], 0x07071100U);
#endif

	/* Unbind/shutdown restores only BIT(12), preserving other bits. */
	ctx->dcs_ctl_val[0] |= BIT(4);
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070110U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[MCC_MAX_DCS_CH - 1], 0x07070100U);

#ifdef CONFIG_SUSPEND
	/* Inactive controller stays untouched across deep-sleep resume. */
	pm_suspend_global_flags = PM_SUSPEND_FLAG_FW_SUSPEND;
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070110U);
	pm_suspend_global_flags = saved_flags;
#endif
}

static void apple_mcc_test_t6000_probe_dcs_amcc_pg(struct kunit *test)
{
	const unsigned int max_amcc = MCC_MAX_DCS_CH / T6000_DCS_PER_AMCC;
	struct resource small = DEFINE_RES_MEM(0x10000000U,
					       T6000_AMCC_MIN_SIZE - 1);
	struct platform_device *pdev;
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	struct resource *res;
	unsigned int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dummy_io = kunit_kzalloc(test, T6000_DCS_BLOCK_LEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dummy_io);
	res = kunit_kcalloc(test, max_amcc + 1, sizeof(*res), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, res);
	pdev = kunit_platform_device_alloc(test, "apple-mcc-t6000-probe",
					   PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	mcc = &ctx->mcc;
	test->priv = ctx;

	for (i = 0; i < MCC_MAX_DCS_CH; i++)
		ctx->dcs_ctl_val[i] = 0x07070100U;
	for (i = 0; i < max_amcc + 1; i++)
		res[i] = (struct resource)DEFINE_RES_MEM(0x10000000U + i * SZ_16M,
							 SZ_16M);

	kunit_activate_static_stub(test, apple_mcc_ioremap_np,
				   apple_mcc_test_ioremap_np);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);

	/* Zero apertures must fail before any mapping or register access. */
	KUNIT_EXPECT_EQ(test, apple_mcc_probe_dcs_amcc_pg(pdev, mcc), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 0U);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);

	/* Undersized aperture must fail before any mapping or register access. */
	KUNIT_ASSERT_EQ(test, platform_device_add_resources(pdev, &small, 1), 0);
	KUNIT_EXPECT_EQ(test, apple_mcc_probe_dcs_amcc_pg(pdev, mcc), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 0U);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);

	/* Exceeding MCC_MAX_DCS_CH must fail before modifying hardware. */
	KUNIT_ASSERT_EQ(test, platform_device_add_resources(pdev, res, max_amcc + 1), 0);
	KUNIT_EXPECT_EQ(test, apple_mcc_probe_dcs_amcc_pg(pdev, mcc), -EINVAL);
	KUNIT_EXPECT_EQ(test, mcc->nr_dcs_ctl, 0U);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 0U);

	/* 32-channel T6001/T6002 boundary with exact minimum aperture size. */
	memset(mcc, 0, sizeof(*mcc));
	ctx->ioremap_calls = 0;
	res[0] = (struct resource)DEFINE_RES_MEM(0x10000000U, T6000_AMCC_MIN_SIZE);
	KUNIT_ASSERT_EQ(test, platform_device_add_resources(pdev, res, max_amcc), 0);
	KUNIT_EXPECT_EQ(test, apple_mcc_probe_dcs_amcc_pg(pdev, mcc), 0);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, MCC_MAX_DCS_CH);
	KUNIT_EXPECT_EQ(test, ctx->last_ioremap_base,
			res[max_amcc - 1].start +
			T6000_DCS_BLOCK(T6000_DCS_PER_AMCC - 1));
	KUNIT_EXPECT_EQ(test, ctx->last_ioremap_size,
			(resource_size_t)T6000_DCS_BLOCK_LEN);
	KUNIT_EXPECT_EQ(test, mcc->nr_dcs_ctl, MCC_MAX_DCS_CH);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_amcc_pg);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[MCC_MAX_DCS_CH - 1], 0x07071100U);
}

static void apple_mcc_test_t6041_dcs_pg_binned_and_full(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	struct resource *regs;
	void __iomem **dcs_ps;
	void __iomem **amcc_ps;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dummy_io = kunit_kzalloc(test, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dummy_io);
	regs = kunit_kcalloc(test, MCC_MAX_DCS_CH, sizeof(*regs), GFP_KERNEL);
	dcs_ps = kunit_kcalloc(test, MCC_MAX_DCS_CH, sizeof(*dcs_ps), GFP_KERNEL);
	amcc_ps = kunit_kcalloc(test, MCC_MAX_DCS_CH, sizeof(*amcc_ps), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_NOT_NULL(test, dcs_ps);
	KUNIT_ASSERT_NOT_NULL(test, amcc_ps);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-t6041-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	mcc->dcs_pg_pmgr = apple_mcc_t6041_hw.dcs_pg_pmgr;
	test->priv = ctx;

	KUNIT_EXPECT_TRUE(test, apple_mcc_t6041_hw.ways_off);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t6041_hw.dcs_pg);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t6041_hw.dcs_pg_pmgr);
	KUNIT_EXPECT_TRUE(test, apple_mcc_ways_off_hw.ways_off);
	KUNIT_EXPECT_FALSE(test, apple_mcc_ways_off_hw.dcs_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_ways_off_hw.dcs_pg_pmgr);

	kunit_activate_static_stub(test, apple_mcc_ioremap_np,
				   apple_mcc_test_ioremap_np);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);

	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++) {
		resource_size_t base = 0x220200020ULL +
				       (resource_size_t)(ch / 4) * 0x2000000ULL +
				       (resource_size_t)(ch % 4) * 0x200000ULL;

		regs[ch] = (struct resource)DEFINE_RES_MEM(base, sizeof(u32));
		dcs_ps[ch] = (__force void __iomem *)&ctx->dcs_ps_val[ch];
		amcc_ps[ch] = (__force void __iomem *)&ctx->amcc_ps_val[ch];
		ctx->dcs_ctl_val[ch] = 0x070a0100U;
	}

	/* Negative controls: empty, undersized, missing PMGR domain, overflow. */
	KUNIT_EXPECT_EQ(test, apple_mcc_attach_dcs_pmgr(mcc->dev, mcc, regs, dcs_ps,
							amcc_ps, 0), -EINVAL);
	regs[0].end = regs[0].start + 1;
	KUNIT_EXPECT_EQ(test, apple_mcc_attach_dcs_pmgr(mcc->dev, mcc, regs, dcs_ps,
							amcc_ps, 1), -EINVAL);
	regs[0].end = regs[0].start + sizeof(u32) - 1;
	dcs_ps[0] = NULL;
	KUNIT_EXPECT_EQ(test, apple_mcc_attach_dcs_pmgr(mcc->dev, mcc, regs, dcs_ps,
							amcc_ps, 1), -EINVAL);
	dcs_ps[0] = (__force void __iomem *)&ctx->dcs_ps_val[0];
	KUNIT_EXPECT_EQ(test, apple_mcc_attach_dcs_pmgr(mcc->dev, mcc, regs, dcs_ps,
							amcc_ps, MCC_MAX_DCS_CH + 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 0U);
	KUNIT_EXPECT_EQ(test, mcc->nr_dcs_ctl, 0U);

	/*
	 * Binned 24-channel T6041 (e.g. J616C 36 GB): channels 0..23 active
	 * with boot AUTO_ENABLE + AUTO_STATE=0xf, channels 24..31 fused off
	 * (0x0f000300 or 0x00000000).
	 */
	for (ch = 0; ch < 24; ch++) {
		ctx->amcc_ps_val[ch] = 0x1f0003ffU;
		ctx->dcs_ps_val[ch] = 0x1f0003ffU;
	}
	for (ch = 24; ch < 28; ch++) {
		ctx->amcc_ps_val[ch] = 0x0f000300U;
		ctx->dcs_ps_val[ch] = 0x0f000300U;
	}
	for (ch = 28; ch < MCC_MAX_DCS_CH; ch++) {
		ctx->amcc_ps_val[ch] = 0x00000000U;
		ctx->dcs_ps_val[ch] = 0x00000000U;
	}

	KUNIT_ASSERT_EQ(test, apple_mcc_attach_dcs_pmgr(mcc->dev, mcc, regs, dcs_ps,
							amcc_ps, MCC_MAX_DCS_CH), 0);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 24U);
	KUNIT_EXPECT_EQ(test, mcc->nr_dcs_ctl, 24U);
	KUNIT_EXPECT_EQ(test, apple_mcc_dcs_pg_enable(mcc, true), 24U);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 24; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x070a1100U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 1U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 1U);
	}
	for (ch = 24; ch < MCC_MAX_DCS_CH; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 0U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 0U);
	}

	/*
	 * Teardown restore on T6041 must not touch DCS_CTL while PMP is active,
	 * and must clear dcs_pg_active cleanly.
	 */
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 24; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x070a1100U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 1U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 1U);
	}

	/* Full 32-channel T6041 (all 8 AMCCs populated). */
	mcc->nr_dcs_ctl = 0;
	ctx->ioremap_calls = 0;
	memset(ctx->dcs_ctl_reads, 0, sizeof(ctx->dcs_ctl_reads));
	memset(ctx->dcs_ctl_writes, 0, sizeof(ctx->dcs_ctl_writes));
	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++) {
		ctx->amcc_ps_val[ch] = 0x1f0003ffU;
		ctx->dcs_ps_val[ch] = 0x1f0003ffU;
		ctx->dcs_ctl_val[ch] = 0x070a0100U;
	}
	KUNIT_ASSERT_EQ(test, apple_mcc_attach_dcs_pmgr(mcc->dev, mcc, regs, dcs_ps,
							amcc_ps, MCC_MAX_DCS_CH), 0);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, MCC_MAX_DCS_CH);
	KUNIT_EXPECT_EQ(test, mcc->nr_dcs_ctl, MCC_MAX_DCS_CH);
	KUNIT_EXPECT_EQ(test, apple_mcc_dcs_pg_enable(mcc, true), MCC_MAX_DCS_CH);
	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x070a1100U);

	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x070a1100U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 1U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 1U);
	}
}

static void apple_mcc_test_t6041_dcs_pg_inactive_skip(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-t6041-skip");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	mcc->dcs_pg_pmgr = true;
	mcc->nr_dcs_ctl = 10;
	test->priv = ctx;

	for (ch = 0; ch < mcc->nr_dcs_ctl; ch++) {
		mcc->amcc_ps[ch] = (__force void __iomem *)&ctx->amcc_ps_val[ch];
		mcc->dcs_ps[ch] = (__force void __iomem *)&ctx->dcs_ps_val[ch];
		ctx->amcc_ps_val[ch] = 0x1f0003ffU;
		ctx->dcs_ps_val[ch] = 0x1f0003ffU;
		ctx->dcs_ctl_val[ch] = 0x070a0100U;
	}

	/* ch 0: manual active (AUTO_ENABLE=0); ch 1: boot auto-active. */
	ctx->amcc_ps_val[0] = 0x0f0003ffU;
	ctx->dcs_ps_val[0] = 0x0f0003ffU;
	/* ch 2..9: each exercises one distinct unsafe/inactive PMGR condition. */
	ctx->dcs_ps_val[2] = 0x1400034fU; /* DCS clock-gated (ACTUAL=4) */
	ctx->dcs_ps_val[3] = 0x1000030fU; /* DCS power-gated (ACTUAL=0) */
	ctx->dcs_ps_val[4] = 0x140003ffU; /* AUTO_ENABLE with AUTO_STATE=4 */
	ctx->amcc_ps_val[5] = 0x1400034fU; /* AMCC parent clock-gated */
	ctx->dcs_ps_val[6] = 0x1f0003ffU | MCC_PMGR_RESET;
	ctx->dcs_ps_val[7] = 0x1f0003ffU | MCC_PMGR_PS_RESET;
	ctx->dcs_ps_val[8] = 0x1f0003ffU | MCC_PMGR_BUSY;
	ctx->amcc_ps_val[9] = 0x1f0003ffU | MCC_PMGR_DEV_DISABLE;

	kunit_activate_static_stub(test, apple_mcc_pmgr_readl,
				   apple_mcc_test_pmgr_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);

	KUNIT_EXPECT_EQ(test, apple_mcc_dcs_pg_enable(mcc, true), 2U);
	KUNIT_EXPECT_GT(test, ctx->pmgr_reads, 0U);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x070a1100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x070a1100U);
	for (ch = 2; ch < mcc->nr_dcs_ctl; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 0U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 0U);
	}

	/*
	 * Teardown on T6041 (remove/turn_off or direct restore) skips DCS_CTL
	 * MMIO and PMGR polling completely, even when a channel is clock-gated
	 * or active, and unconditionally clears dcs_pg_active.
	 */
	{
		unsigned int pmgr_reads_before = ctx->pmgr_reads;

		ctx->dcs_ps_val[1] = 0x1400034fU;
		apple_mcc_turn_off(mcc);
		KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
		KUNIT_EXPECT_EQ(test, ctx->pmgr_reads, pmgr_reads_before);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 1U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[1], 1U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[1], 1U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x070a1100U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x070a1100U);
	}

	/*
	 * Rebind/kexec idempotency: active ch 0 already has BIT(12) set so
	 * re-enable performs zero writes; inactive ch 1 is skipped with zero
	 * DCS MMIO.
	 */
	KUNIT_EXPECT_EQ(test, apple_mcc_dcs_pg_enable(mcc, true), 1U);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 2U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[1], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[1], 1U);

	/* Direct restore on T6041 also skips MMIO and clears dcs_pg_active. */
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 2U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);

	/* If every channel is inactive at probe, dcs_pg_active stays false. */
	ctx->dcs_ps_val[0] = 0x1400034fU;
	ctx->dcs_ps_val[1] = 0x1400034fU;
	ctx->dcs_ps_val[2] = 0x1400034fU;
	KUNIT_EXPECT_EQ(test, apple_mcc_dcs_pg_enable(mcc, true), 0U);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
}

static void apple_mcc_test_t8103_s2idle_slc(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	unsigned int saved_flags = pm_suspend_global_flags;
	suspend_state_t saved_target = pm_suspend_target_state;
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	u32 *bcast, *dcs;
	unsigned int ch, p;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	bcast = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	dcs = kunit_kzalloc(test, T8103_DCS_NCHAN * 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bcast);
	KUNIT_ASSERT_NOT_NULL(test, dcs);

	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-t8103-s2idle-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	dev_set_drvdata(mcc->dev, mcc);
	mcc->bcast = (__force void __iomem *)bcast;
	mcc->dcs = (__force void __iomem *)dcs;
	mcc->dcs_stride = 0x100;
	mcc->dcs_lp = apple_mcc_t8103_hw.dcs_lp;
	mcc->s2idle_slc_off = apple_mcc_t8103_hw.s2idle_slc_off;
	mcc->nr_planes = T8103_MCC_NPLANES;

	KUNIT_EXPECT_TRUE(test, apple_mcc_t8103_hw.dcs_lp);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t8103_hw.s2idle_slc_off);

	writel(0x00c8000aU, mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		writel(0x070a0100U + ch, mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL);
	apple_mcc_t8103_enable_lp(mcc, true);

	ctx->t8103_stuck_off_plane = T8103_MCC_NPLANES;
	ctx->t8103_stuck_on_plane = T8103_MCC_NPLANES;
	for (p = 0; p < T8103_MCC_NPLANES; p++) {
		ctx->t8103_ways_ctrl[p] = 16;
		ctx->t8103_ways_status[p] = apple_mcc_test_t8103_status(16, 16);
	}
	/* Plane 1 takes two polls to finish draining before reaching 0. */
	ctx->t8103_drain_polls[1] = 2;
	test->priv = ctx;

	kunit_activate_static_stub(test, apple_mcc_t8103_plane_readl,
				   apple_mcc_test_t8103_plane_readl);
	kunit_activate_static_stub(test, apple_mcc_t8103_plane_writel,
				   apple_mcc_test_t8103_plane_writel);

	/* 1. T8103 s2idle flushes and powers off all 4 SLC planes while keeping DCS LP active. */
	pm_suspend_global_flags = 0;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_TRUE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, mcc->ways, 16U);
	for (p = 0; p < T8103_MCC_NPLANES; p++) {
		KUNIT_EXPECT_EQ(test, ctx->t8103_ways_ctrl[p], 0U);
		KUNIT_EXPECT_EQ(test, ctx->t8103_ways_status[p], 0U);
		KUNIT_EXPECT_EQ(test, ctx->t8103_plane_writes[p], 1U);
	}
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP),
			0x00c8000aU | T8103_MCC_BCAST_LP_EN);

	/* Simulate channel 5 dropping DCS_CTL_LP across s2idle; resume restores SLC and DCS LP. */
	writel(0x070a0105U, mcc->dcs + 5 * mcc->dcs_stride + T8103_DCS_CTL);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	for (p = 0; p < T8103_MCC_NPLANES; p++) {
		KUNIT_EXPECT_EQ(test, ctx->t8103_ways_ctrl[p], 16U);
		KUNIT_EXPECT_EQ(test, ctx->t8103_ways_status[p],
				apple_mcc_test_t8103_status(16, 16));
		KUNIT_EXPECT_EQ(test, ctx->t8103_plane_writes[p], 2U);
	}
	KUNIT_EXPECT_EQ(test, readl(mcc->dcs + 5 * mcc->dcs_stride + T8103_DCS_CTL),
			0x070a0105U | T8103_DCS_CTL_LP);

	/* 2. Firmware deep sleep leaves T8103 SLC untouched (sleep-t8103 handles it). */
	pm_suspend_global_flags = PM_SUSPEND_FLAG_FW_SUSPEND;
	pm_suspend_target_state = PM_SUSPEND_MEM;
	writel(0x070a0102U, mcc->dcs + 2 * mcc->dcs_stride + T8103_DCS_CTL);
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	for (p = 0; p < T8103_MCC_NPLANES; p++) {
		KUNIT_EXPECT_EQ(test, ctx->t8103_plane_writes[p], 2U);
		KUNIT_EXPECT_EQ(test, ctx->t8103_ways_status[p],
				apple_mcc_test_t8103_status(16, 16));
	}
	KUNIT_EXPECT_EQ(test, readl(mcc->dcs + 2 * mcc->dcs_stride + T8103_DCS_CTL),
			0x070a0102U | T8103_DCS_CTL_LP);

	/* 3. S4 freeze (PM_SUSPEND_ON, !via_fw) leaves T8103 SLC untouched. */
	pm_suspend_global_flags = 0;
	pm_suspend_target_state = PM_SUSPEND_ON;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	for (p = 0; p < T8103_MCC_NPLANES; p++)
		KUNIT_EXPECT_EQ(test, ctx->t8103_plane_writes[p], 2U);

	/* 4. Mismatched plane control or status skips s2idle SLC power-off without MMIO writes. */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	ctx->t8103_ways_status[2] = apple_mcc_test_t8103_status(16, 8);
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, mcc->ways, 16U);
	for (p = 0; p < T8103_MCC_NPLANES; p++)
		KUNIT_EXPECT_EQ(test, ctx->t8103_plane_writes[p], 2U);
	ctx->t8103_ways_status[2] = apple_mcc_test_t8103_status(16, 16);

	/* Unexpected upper control bits or an in-flight ctrl!=data mismatch also fail closed. */
	ctx->t8103_ways_ctrl[1] = 16U | BIT(16);
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, mcc->ways, 16U);
	for (p = 0; p < T8103_MCC_NPLANES; p++)
		KUNIT_EXPECT_EQ(test, ctx->t8103_plane_writes[p], 2U);

	ctx->t8103_ways_ctrl[1] = 8U;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, mcc->ways, 16U);
	for (p = 0; p < T8103_MCC_NPLANES; p++)
		KUNIT_EXPECT_EQ(test, ctx->t8103_plane_writes[p], 2U);
	ctx->t8103_ways_ctrl[1] = 16U;

	/* 5. Drain timeout on plane 2 rolls back all planes to 16 ways and refuses s2idle. */
	ctx->t8103_stuck_off_plane = 2;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	for (p = 0; p < T8103_MCC_NPLANES; p++) {
		KUNIT_EXPECT_EQ(test, ctx->t8103_ways_ctrl[p], 16U);
		KUNIT_EXPECT_EQ(test, ctx->t8103_ways_status[p],
				apple_mcc_test_t8103_status(16, 16));
		KUNIT_EXPECT_EQ(test, ctx->t8103_plane_writes[p], 4U);
	}
	ctx->t8103_stuck_off_plane = T8103_MCC_NPLANES;

	/* 6. Resume restore timeout clears s2idle_disabled, re-syncs DCS LP, and keeps ways. */
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_TRUE(test, mcc->s2idle_disabled);
	ctx->t8103_stuck_on_plane = 3;
	writel(0x070a0107U, mcc->dcs + 7 * mcc->dcs_stride + T8103_DCS_CTL);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, mcc->ways, 16U);
	KUNIT_EXPECT_EQ(test, ctx->t8103_ways_status[3], 0U);
	KUNIT_EXPECT_EQ(test, readl(mcc->dcs + 7 * mcc->dcs_stride + T8103_DCS_CTL),
			0x070a0107U | T8103_DCS_CTL_LP);

	/* Subsequent s2idle sees plane 3 still at 0 and skips without clobbering saved ways. */
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, mcc->ways, 16U);

	/* Boot DCS baseline survives s2idle re-sync. */
	apple_mcc_t8103_restore_lp(mcc);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP), 0x00c8000aU);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				0x070a0100U + ch);

	pm_suspend_global_flags = saved_flags;
	pm_suspend_target_state = saved_target;
#endif
}

static struct platform_device *
apple_mcc_test_t8103_planes_pdev(struct kunit *test, const char *name,
				 const struct resource *res, unsigned int num)
{
	struct platform_device *pdev;

	pdev = kunit_platform_device_alloc(test, name, PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, platform_device_add_resources(pdev, res, num), 0);
	return pdev;
}

static void apple_mcc_test_t8103_map_planes(struct kunit *test)
{
	const resource_size_t min_size =
		(resource_size_t)(T8103_MCC_NPLANES - 1) * T8103_MCC_PLANE_STRIDE +
		T8103_MCC_PLANE_LEN;
	struct resource res[3] = {
		DEFINE_RES_MEM(0x200100000ULL, SZ_1M),
		DEFINE_RES_MEM(0x200000000ULL, min_size - 1),
		DEFINE_RES_MEM(0x200200000ULL, SZ_2M),
	};
	struct platform_device *pdev;
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dummy_io = kunit_kzalloc(test, T8103_MCC_PLANE_LEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dummy_io);
	mcc = &ctx->mcc;
	test->priv = ctx;

	kunit_activate_static_stub(test, apple_mcc_ioremap_np,
				   apple_mcc_test_ioremap_np);

	/* Missing reg[1] degrades cleanly without failing probe. */
	pdev = apple_mcc_test_t8103_planes_pdev(test, "apple-mcc-t8103-no-planes", res, 1);
	KUNIT_EXPECT_EQ(test, apple_mcc_t8103_map_planes(pdev, &apple_mcc_t8103_hw, mcc), 0);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 0U);
	KUNIT_EXPECT_EQ(test, mcc->nr_planes, 0U);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_slc_off);

	/* Undersized reg[1] (1 byte short) degrades cleanly without mapping. */
	pdev = apple_mcc_test_t8103_planes_pdev(test, "apple-mcc-t8103-short-planes", res, 3);
	KUNIT_EXPECT_EQ(test, apple_mcc_t8103_map_planes(pdev, &apple_mcc_t8103_hw, mcc), 0);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 0U);
	KUNIT_EXPECT_EQ(test, mcc->nr_planes, 0U);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_slc_off);

	/* Mapping failure returns -ENOMEM without enabling s2idle_slc_off. */
	res[1] = (struct resource)DEFINE_RES_MEM(0x200000000ULL, min_size);
	pdev = apple_mcc_test_t8103_planes_pdev(test, "apple-mcc-t8103-map-fail", res, 3);
	ctx->ioremap_fail_on = 2;
	KUNIT_EXPECT_EQ(test, apple_mcc_t8103_map_planes(pdev, &apple_mcc_t8103_hw, mcc), -ENOMEM);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 2U);
	KUNIT_EXPECT_EQ(test, mcc->nr_planes, 0U);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_slc_off);

	/* Exact minimum aperture maps all 4 planes non-posted and enables s2idle_slc_off. */
	memset(mcc, 0, sizeof(*mcc));
	ctx->ioremap_calls = 0;
	ctx->ioremap_fail_on = 0;
	pdev = apple_mcc_test_t8103_planes_pdev(test, "apple-mcc-t8103-planes", res, 3);
	KUNIT_EXPECT_EQ(test, apple_mcc_t8103_map_planes(pdev, &apple_mcc_t8103_hw, mcc), 0);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, T8103_MCC_NPLANES);
	KUNIT_EXPECT_EQ(test, ctx->last_ioremap_base,
			res[1].start + (resource_size_t)(T8103_MCC_NPLANES - 1) *
				       T8103_MCC_PLANE_STRIDE);
	KUNIT_EXPECT_EQ(test, ctx->last_ioremap_size, (resource_size_t)T8103_MCC_PLANE_LEN);
	KUNIT_EXPECT_EQ(test, mcc->nr_planes, T8103_MCC_NPLANES);
	KUNIT_EXPECT_TRUE(test, mcc->s2idle_slc_off);
}

static void apple_mcc_test_t8142_dcs_pg(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	unsigned int saved_flags = pm_suspend_global_flags;
	suspend_state_t saved_target = pm_suspend_target_state;
#endif
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	unsigned int ch;

	KUNIT_EXPECT_TRUE(test, apple_mcc_t8142_hw.ways_off);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t8142_hw.dcs_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8142_hw.dcs_pg_pmgr);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8142_hw.retained);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8142_hw.s2idle_slc_off);

	dev_set_drvdata(mcc->dev, mcc);
	mcc->ways_off = apple_mcc_t8142_hw.ways_off;
	mcc->ways = 1;
	mcc->nr_dcs_ctl = 8;
	for (ch = 0; ch < 8; ch++)
		ctx->dcs_ctl_val[ch] = 0x07000100U;

	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);

	KUNIT_ASSERT_EQ(test, apple_mcc_enable(mcc), 0);
	mcc->enabled = true;
	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 8; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07001100U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 1U);
	}

#ifdef CONFIG_SUSPEND
	/* s2idle leaves T8142 cache and DCS_CTL untouched. */
	pm_suspend_global_flags = 0;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_sleep_restored);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	for (ch = 0; ch < 8; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 1U);

	/*
	 * Firmware deep sleep restores boot DCS_CTL before quiescing the cache
	 * and re-enables BIT(12) on wake.
	 */
	pm_suspend_global_flags = PM_SUSPEND_FLAG_FW_SUSPEND;
	pm_suspend_target_state = PM_SUSPEND_MEM;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_sleep_restored);
	for (ch = 0; ch < 8; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07000100U);

	/* Model ways returning to 1 on wake so apple_mcc_enable() succeeds. */
	for (ch = 0; ch < mcc->nr_planes; ch++) {
		writel(1, mcc->planes[ch] + MCC_CACHE_WAYS);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 1),
		       mcc->planes[ch] + MCC_CACHE_POWER);
	}
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_sleep_restored);
	for (ch = 0; ch < 8; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07001100U);

	/*
	 * If SLC re-enable fails on wake, DCS power gating still re-enables; a
	 * subsequent firmware deep sleep must still restore boot DCS_CTL and
	 * re-enable BIT(12) on the following wake even with !mcc->enabled.
	 */
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_sleep_restored);
	for (ch = 0; ch < mcc->nr_planes; ch++) {
		writel(1, mcc->planes[ch] + MCC_CACHE_WAYS);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 1),
		       mcc->planes[ch] + MCC_CACHE_POWER);
	}
	ctx->reject_plane = 0;
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_sleep_restored);
	for (ch = 0; ch < 8; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07001100U);

	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_sleep_restored);
	for (ch = 0; ch < 8; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07000100U);

	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_sleep_restored);
	for (ch = 0; ch < 8; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07001100U);

	ctx->reject_plane = MCC_MAX_PLANES;
	pm_suspend_global_flags = saved_flags;
	pm_suspend_target_state = saved_target;
#endif

#ifdef CONFIG_HIBERNATION
	kunit_activate_static_stub(test, apple_mcc_restored_cold,
				   apple_mcc_test_restored_cold);
	ctx->restored_cold = 1;
	for (ch = 0; ch < 8; ch++)
		ctx->dcs_ctl_val[ch] = 0x07000100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	for (ch = 0; ch < 8; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07001100U);
#endif

	/* Teardown restores boot DCS_CTL without disturbing other bits. */
	ctx->dcs_ctl_val[0] |= BIT(4);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07000110U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[7], 0x07000100U);
}

static void apple_mcc_test_map_dcs_ctl(struct kunit *test)
{
	static __be32 cells_two = cpu_to_be32(2);
	struct property root_props[] = {
		{ .name = "#address-cells", .length = sizeof(cells_two),
		  .value = &cells_two, .next = &root_props[1] },
		{ .name = "#size-cells", .length = sizeof(cells_two),
		  .value = &cells_two },
	};
	struct property parent_props[] = {
		{ .name = "#address-cells", .length = sizeof(cells_two),
		  .value = &cells_two, .next = &parent_props[1] },
		{ .name = "#size-cells", .length = sizeof(cells_two),
		  .value = &cells_two, .next = &parent_props[2] },
		{ .name = "ranges", .length = 0, .value = "" },
	};
	__be32 *reg_cells;
	struct property child_reg = { .name = "reg" };
	struct device_node root = {
		.name = "", .full_name = "/", .properties = root_props,
	};
	struct device_node parent = {
		.name = "mcc", .full_name = "mcc",
		.parent = &root, .properties = parent_props,
	};
	struct device_node child = {
		.name = "dcs-ctl", .full_name = "dcs-ctl@221000024",
		.parent = &parent, .properties = &child_reg,
	};
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	struct device *dev;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dummy_io = kunit_kzalloc(test, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dummy_io);
	reg_cells = kunit_kcalloc(test, (MCC_MAX_DCS_CH + 1) * 4,
				  sizeof(*reg_cells), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, reg_cells);

	of_node_init(&root);
	of_node_init(&parent);
	of_node_init(&child);
	root.child = &parent;
	parent.child = &child;

	dev = kunit_device_register(test, "apple-mcc-map-dcs-ctl-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->of_node = &parent;
	mcc = &ctx->mcc;
	test->priv = ctx;

	kunit_activate_static_stub(test, apple_mcc_ioremap_np,
				   apple_mcc_test_ioremap_np);

	for (ch = 0; ch < MCC_MAX_DCS_CH + 1; ch++) {
		u64 addr = 0x221000024ULL + (u64)ch * 0x200000ULL;

		reg_cells[ch * 4 + 0] = cpu_to_be32(upper_32_bits(addr));
		reg_cells[ch * 4 + 1] = cpu_to_be32(lower_32_bits(addr));
		reg_cells[ch * 4 + 2] = cpu_to_be32(0);
		reg_cells[ch * 4 + 3] = cpu_to_be32(sizeof(u32));
	}
	child_reg.value = reg_cells;
	child_reg.length = 8 * 4 * sizeof(*reg_cells);

	/* SoCs without hw->dcs_pg ignore optional dcs-ctl child nodes. */
	KUNIT_EXPECT_EQ(test, apple_mcc_map_dcs_ctl(dev, &apple_mcc_ways_off_hw, mcc), 0);
	KUNIT_EXPECT_EQ(test, mcc->nr_dcs_ctl, 0U);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 0U);

	/* SoCs without hw->dcs_pg still reject legacy dcs child nodes. */
	child.name = "dcs";
	child.full_name = "dcs@221000024";
	KUNIT_EXPECT_EQ(test, apple_mcc_map_dcs_ctl(dev, &apple_mcc_ways_off_hw, mcc),
			-EINVAL);
	child.name = "dcs-ctl";
	child.full_name = "dcs-ctl@221000024";

	/* Empty reg fails validation. */
	child_reg.length = 0;
	KUNIT_EXPECT_EQ(test, apple_mcc_map_dcs_ctl(dev, &apple_mcc_t8142_hw, mcc), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 0U);

	/* Undersized register aperture fails before mapping. */
	reg_cells[3] = cpu_to_be32(sizeof(u32) - 1);
	child_reg.length = 4 * sizeof(*reg_cells);
	KUNIT_EXPECT_EQ(test, apple_mcc_map_dcs_ctl(dev, &apple_mcc_t8142_hw, mcc), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 0U);
	reg_cells[3] = cpu_to_be32(sizeof(u32));

	/* Exceeding MCC_MAX_DCS_CH fails bounds validation. */
	memset(mcc, 0, sizeof(*mcc));
	ctx->ioremap_calls = 0;
	child_reg.length = (MCC_MAX_DCS_CH + 1) * 4 * sizeof(*reg_cells);
	KUNIT_EXPECT_EQ(test, apple_mcc_map_dcs_ctl(dev, &apple_mcc_t8142_hw, mcc), -EINVAL);
	KUNIT_EXPECT_EQ(test, mcc->nr_dcs_ctl, (unsigned int)MCC_MAX_DCS_CH);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, (unsigned int)MCC_MAX_DCS_CH);

	/* Valid 8-channel T8142 dcs-ctl node maps all channels non-posted. */
	memset(mcc, 0, sizeof(*mcc));
	ctx->ioremap_calls = 0;
	child_reg.length = 8 * 4 * sizeof(*reg_cells);
	KUNIT_EXPECT_EQ(test, apple_mcc_map_dcs_ctl(dev, &apple_mcc_t8142_hw, mcc), 0);
	KUNIT_EXPECT_EQ(test, mcc->nr_dcs_ctl, 8U);
	KUNIT_EXPECT_EQ(test, ctx->ioremap_calls, 8U);
	KUNIT_EXPECT_EQ(test, ctx->last_ioremap_base,
			(resource_size_t)(0x221000024ULL + 7ULL * 0x200000ULL));
	KUNIT_EXPECT_EQ(test, ctx->last_ioremap_size, (resource_size_t)sizeof(u32));

	dev->of_node = NULL;
}

static void apple_mcc_test_t6041_pm_and_ways(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	unsigned int saved_flags = pm_suspend_global_flags;
	suspend_state_t saved_target = pm_suspend_target_state;
#endif
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	unsigned int i, ch;

	dev_set_drvdata(mcc->dev, mcc);
	mcc->ways_off = apple_mcc_t6041_hw.ways_off;
	mcc->dcs_pg_pmgr = apple_mcc_t6041_hw.dcs_pg_pmgr;
	mcc->ways = 16;
	mcc->nr_dcs_ctl = 4;
	for (i = 0; i < mcc->nr_planes; i++) {
		writel(16, mcc->planes[i] + MCC_CACHE_WAYS);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 16) |
		       FIELD_PREP(MCC_CACHE_TAGS_POWERED, 16),
		       mcc->planes[i] + MCC_CACHE_POWER);
	}
	for (ch = 0; ch < mcc->nr_dcs_ctl; ch++) {
		mcc->amcc_ps[ch] = (__force void __iomem *)&ctx->amcc_ps_val[ch];
		mcc->dcs_ps[ch] = (__force void __iomem *)&ctx->dcs_ps_val[ch];
		ctx->amcc_ps_val[ch] = 0x1f0003ffU;
		ctx->dcs_ps_val[ch] = 0x1f0003ffU;
		ctx->dcs_ctl_val[ch] = 0x070a0100U;
	}

	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);

	KUNIT_ASSERT_EQ(test, apple_mcc_enable(mcc), 0);
	mcc->enabled = true;
	KUNIT_ASSERT_EQ(test, apple_mcc_dcs_pg_enable(mcc, true), 4U);

#ifdef CONFIG_SUSPEND
	/* s2idle keeps both SLC and DCS PG active with zero DCS MMIO. */
	pm_suspend_global_flags = 0;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);

	/*
	 * Firmware deep sleep: flush SLC and power off ways without touching
	 * DCS_CTL even when channels are clock-gated (t6041-sleep handles DCS
	 * save/restore while memory domains are manual-active).
	 */
	ctx->dcs_ps_val[0] = 0x1400034fU;
	pm_suspend_global_flags = PM_SUSPEND_FLAG_FW_SUSPEND;
	pm_suspend_target_state = PM_SUSPEND_MEM;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_CACHE_WAYS), 0U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);

	/*
	 * All-planes way-count restore: plane 0 already matches mcc->ways,
	 * while plane 2 reads 0. Resume must still restore every plane.
	 */
	writel(16, mcc->planes[0] + MCC_CACHE_WAYS);
	writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 16) |
	       FIELD_PREP(MCC_CACHE_TAGS_POWERED, 16),
	       mcc->planes[0] + MCC_CACHE_POWER);
	writel(16, mcc->planes[1] + MCC_CACHE_WAYS);
	writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 16) |
	       FIELD_PREP(MCC_CACHE_TAGS_POWERED, 16),
	       mcc->planes[1] + MCC_CACHE_POWER);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_CACHE_WAYS), 16U);
	/* No DCS_CTL writes from mcc resume on T6041 (t6041-sleep owns wake). */
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);

	pm_suspend_global_flags = saved_flags;
	pm_suspend_target_state = saved_target;
#endif

#ifdef CONFIG_HIBERNATION
	kunit_activate_static_stub(test, apple_mcc_restored_cold,
				   apple_mcc_test_restored_cold);
	/* Cold hibernation restore checks all planes and respects PMGR guard. */
	writel(0, mcc->planes[2] + MCC_CACHE_WAYS);
	writel(0, mcc->planes[2] + MCC_CACHE_POWER);
	ctx->dcs_ps_val[0] = 0x1400034fU;
	ctx->dcs_ps_val[1] = 0x1f0003ffU;
	for (ch = 0; ch < mcc->nr_dcs_ctl; ch++)
		ctx->dcs_ctl_val[ch] = 0x070a0100U;
	ctx->restored_cold = 1;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, readl(mcc->planes[2] + MCC_CACHE_WAYS), 16U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x070a0100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x070a1100U);
#endif

	/*
	 * Shutdown and turn_off/boot_dma_lost on T6041 quiesce SLC without
	 * touching DCS_CTL and clear dcs_pg_active cleanly.
	 */
	{
		struct platform_device *pdev;
		unsigned int reads_before = ctx->dcs_ctl_reads[1];
		unsigned int writes_before = ctx->dcs_ctl_writes[1];

		pdev = kunit_platform_device_alloc(test, "apple-mcc-t6041-sd",
						   PLATFORM_DEVID_NONE);
		KUNIT_ASSERT_NOT_NULL(test, pdev);
		platform_set_drvdata(pdev, mcc);
		apple_mcc_shutdown(pdev);
		KUNIT_EXPECT_FALSE(test, mcc->enabled);
		KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[1], reads_before);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[1], writes_before);
		for (i = 0; i < mcc->nr_planes; i++)
			KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 1U);

		/* Re-enable SLC + DCS tracking, then test boot_dma_lost teardown. */
		KUNIT_ASSERT_EQ(test, apple_mcc_enable(mcc), 0);
		mcc->enabled = true;
		mcc->dcs_pg_active = true;
		apple_mcc_boot_dma_lost(&mcc->boot_dma);
		KUNIT_EXPECT_FALSE(test, mcc->enabled);
		KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[1], reads_before);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[1], writes_before);
		for (i = 0; i < mcc->nr_planes; i++)
			KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 1U);

#ifdef CONFIG_HIBERNATION
		/* Cold hibernation restore after boot_dma_lost touches neither SLC nor DCS. */
		ctx->dcs_ctl_val[1] = 0x070a0100U;
		ctx->restored_cold = 1;
		KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
		KUNIT_EXPECT_FALSE(test, mcc->enabled);
		KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[1], reads_before);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[1], writes_before);
#endif
	}
}

static void apple_mcc_test_flush_timeout_refuses_sleep(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	unsigned int saved_flags = pm_suspend_global_flags;
	suspend_state_t saved_target = pm_suspend_target_state;
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	unsigned int i;

	dev_set_drvdata(mcc->dev, mcc);
	mcc->ways_off = apple_mcc_t6041_hw.ways_off;
	mcc->ways = 16;
	for (i = 0; i < mcc->nr_planes; i++) {
		writel(16, mcc->planes[i] + MCC_CACHE_WAYS);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 16) |
		       FIELD_PREP(MCC_CACHE_TAGS_POWERED, 16),
		       mcc->planes[i] + MCC_CACHE_POWER);
	}
	KUNIT_ASSERT_EQ(test, apple_mcc_enable(mcc), 0);
	mcc->enabled = true;

	/*
	 * A flush timeout refuses deep sleep, leaves cache ways powered, and
	 * re-enables allocation on every plane whose flush completed.
	 */
	ctx->stuck_flush_plane = 1;
	pm_suspend_global_flags = PM_SUSPEND_FLAG_FW_SUSPEND;
	pm_suspend_target_state = PM_SUSPEND_MEM;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_EQ(test, readl(mcc->planes[0] + MCC_ALLOC_DISABLE), 0U);
	KUNIT_EXPECT_EQ(test, readl(mcc->planes[1] + MCC_ALLOC_DISABLE), 1U);
	KUNIT_EXPECT_EQ(test, readl(mcc->planes[2] + MCC_ALLOC_DISABLE), 0U);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_CACHE_WAYS), 16U);

	/* Once the stuck plane flushes cleanly, deep sleep proceeds. */
	ctx->stuck_flush_plane = MCC_MAX_PLANES;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->sleep_disabled);
	for (i = 0; i < mcc->nr_planes; i++) {
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 1U);
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_CACHE_WAYS), 0U);
	}

	pm_suspend_global_flags = saved_flags;
	pm_suspend_target_state = saved_target;
#endif
}

static void apple_mcc_test_boot_dma_lost_flush_timeout(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	unsigned int saved_flags = pm_suspend_global_flags;
	suspend_state_t saved_target = pm_suspend_target_state;
#endif
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	unsigned int i;

	dev_set_drvdata(mcc->dev, mcc);
	mcc->ways_off = apple_mcc_t6041_hw.ways_off;
	mcc->ways = 16;
	for (i = 0; i < mcc->nr_planes; i++) {
		writel(16, mcc->planes[i] + MCC_CACHE_WAYS);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 16) |
		       FIELD_PREP(MCC_CACHE_TAGS_POWERED, 16),
		       mcc->planes[i] + MCC_CACHE_POWER);
	}
	KUNIT_ASSERT_EQ(test, apple_mcc_enable(mcc), 0);
	mcc->enabled = true;

	/*
	 * A flush timeout on boot-DMA detach must still mark allocation
	 * permanently off so a later sleep/wake or hibernation restore never
	 * re-enables allocation with unowned boot DMA.
	 */
	ctx->stuck_flush_plane = 1;
	apple_mcc_boot_dma_lost(&mcc->boot_dma);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 1U);

	ctx->stuck_flush_plane = MCC_MAX_PLANES;
#ifdef CONFIG_SUSPEND
	pm_suspend_global_flags = PM_SUSPEND_FLAG_FW_SUSPEND;
	pm_suspend_target_state = PM_SUSPEND_MEM;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 1U);

	pm_suspend_global_flags = saved_flags;
	pm_suspend_target_state = saved_target;
#endif

#ifdef CONFIG_HIBERNATION
	kunit_activate_static_stub(test, apple_mcc_restored_cold,
				   apple_mcc_test_restored_cold);
	ctx->restored_cold = 1;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 1U);
#endif
}

static struct kunit_case apple_mcc_test_cases[] = {
	KUNIT_CASE(apple_mcc_test_partial_enable),
	KUNIT_CASE(apple_mcc_test_quiesce),
	KUNIT_CASE(apple_mcc_test_not_ready),
	KUNIT_CASE(apple_mcc_test_t8103_dcs_lp),
	KUNIT_CASE(apple_mcc_test_t8103_s2idle_slc),
	KUNIT_CASE(apple_mcc_test_t8103_map_planes),
	KUNIT_CASE(apple_mcc_test_t8132_dcs_pg),
	KUNIT_CASE(apple_mcc_test_t8142_dcs_pg),
	KUNIT_CASE(apple_mcc_test_map_dcs_ctl),
	KUNIT_CASE(apple_mcc_test_t6000_dcs_pg),
	KUNIT_CASE(apple_mcc_test_t6000_probe_dcs_amcc_pg),
	KUNIT_CASE(apple_mcc_test_t8132_s2idle_slc),
	KUNIT_CASE(apple_mcc_test_t8132_hibernation_restore),
	KUNIT_CASE(apple_mcc_test_t6030_planes),
	KUNIT_CASE(apple_mcc_test_t6031_planes),
	KUNIT_CASE(apple_mcc_test_t8103_rmw_restore),
	KUNIT_CASE(apple_mcc_test_turn_off_and_boot_dma_lost),
	KUNIT_CASE(apple_mcc_test_t6041_dcs_pg_binned_and_full),
	KUNIT_CASE(apple_mcc_test_t6041_dcs_pg_inactive_skip),
	KUNIT_CASE(apple_mcc_test_t6041_pm_and_ways),
	KUNIT_CASE(apple_mcc_test_flush_timeout_refuses_sleep),
	KUNIT_CASE(apple_mcc_test_boot_dma_lost_flush_timeout),
	{}
};

static struct kunit_suite apple_mcc_test_suite = {
	.name = "apple-mcc",
	.test_cases = apple_mcc_test_cases,
};

kunit_test_suite(apple_mcc_test_suite);
