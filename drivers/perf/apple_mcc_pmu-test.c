// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the Apple memory controller DRAM traffic PMU.
 *
 * Included at the end of apple_mcc_pmu.c. The tests point the driver at a
 * zeroed buffer in place of the counter registers and call its hardware and
 * event functions directly. Nothing is registered with perf and no memory
 * controller is accessed, so with the driver built in the tests run on any
 * arm64 machine. A module only loads, and only then runs its tests, on a
 * machine that has the memory controller.
 *
 * A buffer returns what was written to it. The tests therefore cover what
 * the driver does with a given register state, not how the hardware reacts.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/slab.h>

#define MCC_TEST_TYPE	(PERF_TYPE_MAX + 9)
#define MCC_TEST_REGS	DCS_COUNT(16)

struct mcc_test_layout {
	const char *name;
	const struct dcs_layout *dcs;
	unsigned int channels;
};

static const struct mcc_test_layout mcc_test_layouts[] = {
	{ "t8103", &t8103_dcs, 8 },
	{ "t8132", &t8132_dcs, 4 },
};

KUNIT_ARRAY_PARAM_DESC(mcc_test_dcs, mcc_test_layouts, name);

struct mcc_test_amcc_layout {
	const char *name;
	unsigned int slot;
	/* Written out, so that a change of the slots does not change the test. */
	unsigned int read;
	unsigned int write;
	u64 enable[2];
};

static const struct mcc_test_amcc_layout mcc_test_amcc_layouts[] = {
	{ "t6050", T6050_AMCC_SLOT, 0x1020, 0x1028, { BIT_ULL(4), BIT_ULL(5) } },
	{ "t8142", T8142_AMCC_SLOT, 0x1028, 0x1030, { BIT_ULL(5), BIT_ULL(6) } },
};

KUNIT_ARRAY_PARAM_DESC(mcc_test_amcc, mcc_test_amcc_layouts, name);

static u32 *mcc_test_reg32(struct apple_mcc_pmu *mcc, unsigned int offset)
{
	return (u32 *)((__force u8 *)mcc->regs + offset);
}

static u64 *mcc_test_reg64(struct apple_mcc_pmu *mcc, unsigned int offset)
{
	return (u64 *)((__force u8 *)mcc->regs + offset);
}

/* The registers as the hardware has them when nothing uses the counters. */
static void mcc_test_fill_idle(void *regs, const struct dcs_layout *dcs)
{
	unsigned int slot;

	memset(regs, 0, MCC_TEST_REGS);
	if (!dcs || dcs->stride <= 0x14)
		return;
	for (slot = 0; slot < 2; slot++)
		*(u32 *)(regs + dcs->selector + slot * dcs->stride + 0x14) = 0x7f;
}

static void mcc_test_idle_regs(struct apple_mcc_pmu *mcc)
{
	mcc_test_fill_idle((__force void *)mcc->regs, mcc->dcs);
}

static struct apple_mcc_pmu *mcc_test_pmu(struct kunit *test, const struct dcs_layout *dcs,
					  unsigned int scale)
{
	struct apple_mcc_pmu *mcc = kunit_kzalloc(test, sizeof(*mcc), GFP_KERNEL);
	void *regs = kunit_kzalloc(test, MCC_TEST_REGS, GFP_KERNEL);

	/* Scratch space for the register image a test compares against. */
	test->priv = kunit_kzalloc(test, MCC_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mcc);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_NOT_NULL(test, test->priv);
	mcc->dev = kunit_device_register(test, "apple-mcc-pmu-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	raw_spin_lock_init(&mcc->lock);
	mcc->pmu.type = MCC_TEST_TYPE;
	mcc->regs = (__force void __iomem *)regs;
	mcc->dcs = dcs;
	mcc->amcc_slot = T6050_AMCC_SLOT;
	mcc->scale = scale;
	mcc->retry = jiffies;
	mcc_test_idle_regs(mcc);
	return mcc;
}

static struct apple_mcc_pmu *mcc_test_dcs_pmu(struct kunit *test)
{
	const struct mcc_test_layout *layout = test->param_value;

	return mcc_test_pmu(test, layout->dcs, layout->channels * layout->dcs->bytes_per_event);
}

/* What an event does to the driver, without an event. */
static void mcc_test_get(struct apple_mcc_pmu *mcc)
{
	guard(raw_spinlock_irqsave)(&mcc->lock);
	mcc->users++;
	apple_mcc_pmu_update(mcc);
}

static void mcc_test_put(struct apple_mcc_pmu *mcc)
{
	guard(raw_spinlock_irqsave)(&mcc->lock);
	if (!--mcc->users)
		apple_mcc_pmu_hw_stop(mcc);
}

static void mcc_test_update(struct apple_mcc_pmu *mcc)
{
	guard(raw_spinlock_irqsave)(&mcc->lock);
	apple_mcc_pmu_update(mcc);
}

static void mcc_test_set_counts(struct apple_mcc_pmu *mcc, u64 read, u64 write)
{
	if (mcc->dcs) {
		*mcc_test_reg64(mcc, DCS_COUNT(mcc->dcs->first_slot)) = read;
		*mcc_test_reg64(mcc, DCS_COUNT(mcc->dcs->first_slot + 1)) = write;
	} else {
		*mcc_test_reg64(mcc, AMCC_COUNT(mcc->amcc_slot)) = read;
		*mcc_test_reg64(mcc, AMCC_COUNT(mcc->amcc_slot + 1)) = write;
	}
}

static bool mcc_test_regs_idle(struct kunit *test, struct apple_mcc_pmu *mcc)
{
	mcc_test_fill_idle(test->priv, mcc->dcs);
	/* The counts are the hardware's own. Only compare the configuration. */
	return !memcmp((__force void *)mcc->regs, test->priv, DCS_COUNT(0));
}

static void mcc_test_dcs_start(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);
	const struct dcs_layout *dcs = mcc->dcs;
	unsigned int second = dcs->selector + dcs->stride;

	mcc_test_get(mcc);

	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_FALSE(test, mcc->failed);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, dcs->selector), DCS_TRANSFER);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, dcs->selector + DCS_FILTER), DCS_FILTER_RD);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, second), DCS_TRANSFER);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, second + DCS_FILTER), DCS_FILTER_WR);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_CONTROL), dcs->control);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_ENABLE), 3U << dcs->first_slot);

	mcc_test_put(mcc);

	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));
}

static void mcc_test_dcs_counts(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);

	/* Counts from before the start are not traffic this driver saw. */
	mcc_test_set_counts(mcc, 1000, 5000);
	mcc_test_get(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 0);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 0);

	mcc_test_set_counts(mcc, 1010, 5003);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 10ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 3ULL * mcc->scale);

	/* A count that went backwards was reset. That interval is lost. */
	mcc_test_set_counts(mcc, 4, 5004);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 10ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 4ULL * mcc->scale);

	mcc_test_set_counts(mcc, 6, 5004);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 12ULL * mcc->scale);

	mcc_test_put(mcc);
}

/* Counters another driver already configured the same way are shared, not owned. */
static void mcc_test_dcs_shared(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);
	const struct dcs_layout *dcs = mcc->dcs;
	unsigned int second = dcs->selector + dcs->stride;
	void *before = kunit_kzalloc(test, MCC_TEST_REGS, GFP_KERNEL);
	u32 enabled = (3U << dcs->first_slot) | BIT(0);

	KUNIT_ASSERT_NOT_NULL(test, before);
	*mcc_test_reg32(mcc, dcs->selector) = DCS_TRANSFER;
	*mcc_test_reg32(mcc, dcs->selector + DCS_FILTER) = DCS_FILTER_RD;
	*mcc_test_reg32(mcc, second) = DCS_TRANSFER;
	*mcc_test_reg32(mcc, second + DCS_FILTER) = DCS_FILTER_WR;
	*mcc_test_reg32(mcc, DCS_CONTROL) = dcs->control;
	*mcc_test_reg32(mcc, DCS_ENABLE) = enabled;
	memcpy(before, (__force void *)mcc->regs, MCC_TEST_REGS);

	mcc_test_set_counts(mcc, 200, 300);
	mcc_test_get(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_FALSE(test, mcc->failed);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	KUNIT_EXPECT_MEMEQ(test, (__force void *)mcc->regs, before, DCS_COUNT(0));

	mcc_test_set_counts(mcc, 210, 305);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 10ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 5ULL * mcc->scale);

	/* Owner temporarily disables them: stop counting without clearing its config. */
	*mcc_test_reg32(mcc, DCS_ENABLE) = BIT(0);
	mcc_test_set_counts(mcc, 250, 350);
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_ENABLE), BIT(0));
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_CONTROL), dcs->control);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, dcs->selector), DCS_TRANSFER);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, second + DCS_FILTER), DCS_FILTER_WR);

	/* Preconfigured but disabled counters are still refused on retry. */
	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc->failed);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_ENABLE), BIT(0));
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_CONTROL), dcs->control);

	/* Owner re-enables them: retry shares again without taking ownership. */
	*mcc_test_reg32(mcc, DCS_ENABLE) = enabled;
	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_FALSE(test, mcc->failed);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);

	/* Suspend, resume, reboot, and last event removal all leave them intact. */
	mcc_test_set_counts(mcc, 255, 353);
	apple_mcc_pmu_pm(&mcc->pm, PM_SUSPEND_PREPARE, NULL);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 15ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 8ULL * mcc->scale);
	KUNIT_EXPECT_MEMEQ(test, (__force void *)mcc->regs, before, DCS_COUNT(0));

	mcc_test_set_counts(mcc, 400, 500);
	apple_mcc_pmu_pm(&mcc->pm, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);

	apple_mcc_pmu_reboot(&mcc->reboot, SYS_RESTART, NULL);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_MEMEQ(test, (__force void *)mcc->regs, before, DCS_COUNT(0));

	mcc_test_put(mcc);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	KUNIT_EXPECT_MEMEQ(test, (__force void *)mcc->regs, before, DCS_COUNT(0));
}

/* Counters that something else has configured are not ours to take. */
static void mcc_test_dcs_busy(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);
	const struct dcs_layout *dcs = mcc->dcs;
	unsigned int busy[] = { DCS_ENABLE, DCS_CONTROL, dcs->selector, dcs->selector + 4,
				dcs->selector + dcs->stride + DCS_FILTER, 0 };
	void *before = kunit_kzalloc(test, MCC_TEST_REGS, GFP_KERNEL);
	unsigned int i, count = ARRAY_SIZE(busy) - 1;
	unsigned long start;

	KUNIT_ASSERT_NOT_NULL(test, before);
	/* T8132 has a word per slot that selects every source when idle. */
	if (dcs->stride > 0x14)
		busy[count++] = dcs->selector + 0x14;
	for (i = 0; i < count; i++) {
		mcc_test_idle_regs(mcc);
		*mcc_test_reg32(mcc, busy[i]) = 0x10;
		memcpy(before, (__force void *)mcc->regs, MCC_TEST_REGS);
		start = jiffies;
		mcc->retry = start;
		mcc->failed = false;

		mcc_test_get(mcc);

		KUNIT_EXPECT_FALSE_MSG(test, mcc->running, "register %#x", busy[i]);
		KUNIT_EXPECT_TRUE(test, mcc->failed);
		KUNIT_EXPECT_EQ(test, mcc->owned, 0);
		KUNIT_EXPECT_TRUE(test, time_after_eq(mcc->retry, start + MCC_PMU_RETRY));
		KUNIT_EXPECT_MEMEQ_MSG(test, (__force void *)mcc->regs, before, DCS_COUNT(0),
				       "register %#x", busy[i]);

		/* Free again, but the driver waits out the retry time. */
		mcc_test_idle_regs(mcc);
		mcc->retry = jiffies + 10 * HZ;
		mcc_test_update(mcc);
		KUNIT_EXPECT_FALSE(test, mcc->running);
		KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));

		mcc->retry = jiffies;
		mcc_test_update(mcc);
		KUNIT_EXPECT_TRUE(test, mcc->running);
		KUNIT_EXPECT_FALSE(test, mcc->failed);

		mcc_test_put(mcc);
		KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));
	}
}

/* Another owner reconfigured the running counters. Leave them as they are. */
static void mcc_test_dcs_takeover(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);
	const struct dcs_layout *dcs = mcc->dcs;

	mcc_test_get(mcc);
	mcc_test_set_counts(mcc, 100, 100);
	mcc_test_update(mcc);

	*mcc_test_reg32(mcc, DCS_CONTROL) = dcs->control ^ 0x100;
	mcc_test_set_counts(mcc, 900, 900);
	mcc_test_update(mcc);

	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 100ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_CONTROL), dcs->control ^ 0x100);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_ENABLE), 3U << dcs->first_slot);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, dcs->selector), DCS_TRANSFER);

	/* The retry finds them in use and stays away. */
	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc->failed);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_CONTROL), dcs->control ^ 0x100);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_ENABLE), 3U << dcs->first_slot);

	/* The last event going away does not touch them either. */
	mcc_test_put(mcc);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, DCS_ENABLE), 3U << dcs->first_slot);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg32(mcc, dcs->selector), DCS_TRANSFER);
}

/* Something disabled our counters. Release them, then start again later. */
static void mcc_test_dcs_disabled(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);
	unsigned long start;

	mcc_test_get(mcc);
	mcc_test_set_counts(mcc, 50, 60);
	mcc_test_update(mcc);

	*mcc_test_reg32(mcc, DCS_ENABLE) = 0;
	mcc_test_set_counts(mcc, 70, 80);
	start = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));
	KUNIT_EXPECT_TRUE(test, time_after_eq(mcc->retry, start + MCC_PMU_RETRY));

	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 50ULL * mcc->scale);

	mcc_test_set_counts(mcc, 71, 82);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 51ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 62ULL * mcc->scale);

	mcc_test_put(mcc);
}

/* An unpowered register reads as all ones. Do not add that to the totals. */
static void mcc_test_all_ones(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);

	mcc_test_get(mcc);
	mcc_test_set_counts(mcc, 10, 10);
	mcc_test_update(mcc);

	mcc_test_set_counts(mcc, U64_MAX, 20);
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 10ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 10ULL * mcc->scale);

	/* Counting starts again from whatever the counters hold by then. */
	mcc_test_set_counts(mcc, 20, 20);
	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	mcc_test_set_counts(mcc, 21, 22);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 11ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 12ULL * mcc->scale);

	mcc_test_put(mcc);
}

static void mcc_test_suspend(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);

	mcc_test_get(mcc);
	KUNIT_ASSERT_TRUE(test, mcc->running);
	mcc_test_set_counts(mcc, 10, 10);
	mcc_test_update(mcc);

	/* The traffic since the last read still counts. */
	mcc_test_set_counts(mcc, 15, 15);
	apple_mcc_pmu_pm(&mcc->pm, PM_SUSPEND_PREPARE, NULL);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 15ULL * mcc->scale);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));

	/* Asleep. Reads keep the totals and leave the hardware alone. */
	mcc_test_set_counts(mcc, 0, 0);
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));

	/* An event that arrives during the transition waits for the resume. */
	mcc_test_get(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);

	/* The resume does not wait for an earlier retry time. */
	mcc->retry = jiffies + 10 * HZ;
	mcc_test_set_counts(mcc, 500, 700);
	apple_mcc_pmu_pm(&mcc->pm, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 15ULL * mcc->scale);

	mcc_test_set_counts(mcc, 501, 702);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 16ULL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 17ULL * mcc->scale);

	mcc_test_put(mcc);
	mcc_test_put(mcc);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));
}

static void mcc_test_reboot(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);

	mcc_test_get(mcc);
	KUNIT_ASSERT_TRUE(test, mcc->running);
	apple_mcc_pmu_reboot(&mcc->reboot, SYS_RESTART, NULL);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));

	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));
	mcc_test_put(mcc);
}

/* The driver only owns the enable bits it set itself. */
static void mcc_test_amcc_enable(struct kunit *test)
{
	const struct mcc_test_amcc_layout *layout = test->param_value;
	const u64 mask = layout->enable[0] | layout->enable[1];
	const u64 preset[] = { 0, layout->enable[0], layout->enable[1], mask };
	const u64 other = BIT_ULL(0) | BIT_ULL(9) | BIT_ULL(40);
	struct apple_mcc_pmu *mcc = mcc_test_pmu(test, NULL, 32);
	unsigned int i;

	mcc->amcc_slot = layout->slot;
	for (i = 0; i < ARRAY_SIZE(preset); i++) {
		mcc_test_idle_regs(mcc);
		*mcc_test_reg64(mcc, 0) = other | preset[i];
		*mcc_test_reg64(mcc, layout->read) = 7;
		*mcc_test_reg64(mcc, layout->write) = 9;

		mcc_test_get(mcc);
		KUNIT_EXPECT_TRUE(test, mcc->running);
		KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), other | mask);
		KUNIT_EXPECT_EQ(test, mcc->owned, mask & ~preset[i]);

		*mcc_test_reg64(mcc, layout->read) = 8;
		*mcc_test_reg64(mcc, layout->write) = 11;
		mcc_test_update(mcc);

		mcc_test_put(mcc);
		KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), other | preset[i]);
		KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	}
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], ARRAY_SIZE(preset) * 32ULL);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], ARRAY_SIZE(preset) * 2 * 32ULL);
}

static void mcc_test_amcc_disabled(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_pmu(test, NULL, 32);
	unsigned long start;

	mcc_test_get(mcc);
	mcc_test_set_counts(mcc, 3, 3);
	mcc_test_update(mcc);

	/* Something cleared one of the enables. Counts from now on are wrong. */
	*mcc_test_reg64(mcc, 0) &= ~BIT_ULL(5);
	mcc_test_set_counts(mcc, 30, 30);
	start = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 3 * 32ULL);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), 0);
	KUNIT_EXPECT_TRUE(test, time_after_eq(mcc->retry, start + MCC_PMU_RETRY));

	mcc->retry = jiffies + 10 * HZ;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);

	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), amcc_mask(mcc));

	mcc_test_set_counts(mcc, 31, 30);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 4 * 32ULL);

	mcc_test_put(mcc);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), 0);
}

static void mcc_test_amcc_unpowered(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_pmu(test, NULL, 32);

	*mcc_test_reg64(mcc, 0) = U64_MAX;
	mcc_test_get(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc->failed);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), U64_MAX);
	mcc_test_put(mcc);
}

/*
 * The register turns unreadable while in use, so the enables cannot be
 * released. They are still the driver's to release once it reads again.
 */
static void mcc_test_amcc_lost(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_pmu(test, NULL, 32);

	mcc_test_get(mcc);
	KUNIT_ASSERT_TRUE(test, mcc->running);
	mcc_test_set_counts(mcc, 3, 3);
	mcc_test_update(mcc);

	*mcc_test_reg64(mcc, 0) = U64_MAX;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->owned, amcc_mask(mcc));
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 3 * 32ULL);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), U64_MAX);

	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc->failed);
	KUNIT_EXPECT_EQ(test, mcc->owned, amcc_mask(mcc));

	*mcc_test_reg64(mcc, 0) = amcc_mask(mcc);
	mcc_test_set_counts(mcc, 40, 40);
	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_FALSE(test, mcc->failed);

	mcc_test_set_counts(mcc, 41, 40);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 4 * 32ULL);

	mcc_test_put(mcc);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), 0);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
}

static struct apple_mcc_pmu *mcc_test_two_dies(struct kunit *test, u64 **die1)
{
	struct apple_mcc_pmu *mcc = mcc_test_pmu(test, NULL, 64);

	*die1 = kunit_kzalloc(test, MCC_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, *die1);
	mcc->regs_die1 = (__force void __iomem *)*die1;
	return mcc;
}

/* Traffic on either die counts. Each die keeps the enables it had. */
static void mcc_test_amcc_two_dies(struct kunit *test)
{
	struct apple_mcc_pmu *mcc;
	u64 *die1;

	mcc = mcc_test_two_dies(test, &die1);
	die1[0] = BIT_ULL(4) | BIT_ULL(9);
	die1[AMCC_COUNT(T6050_AMCC_SLOT) / 8] = 500;
	mcc_test_get(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), amcc_mask(mcc));
	KUNIT_EXPECT_EQ(test, die1[0], amcc_mask(mcc) | BIT_ULL(9));

	die1[AMCC_COUNT(T6050_AMCC_SLOT) / 8] = 507;
	die1[AMCC_COUNT(T6050_AMCC_SLOT + 1) / 8] = 2;
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 7 * 64ULL);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 2 * 64ULL);

	mcc_test_set_counts(mcc, 3, 4);
	mcc_test_update(mcc);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 10 * 64ULL);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_WRITE], 6 * 64ULL);

	mcc_test_put(mcc);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), 0);
	KUNIT_EXPECT_EQ(test, die1[0], BIT_ULL(4) | BIT_ULL(9));
	KUNIT_EXPECT_EQ(test, mcc->owned | mcc->owned_die1, 0);
}

/* Half of the traffic is no estimate. Without the second die, do not count. */
static void mcc_test_amcc_die1_lost(struct kunit *test)
{
	struct apple_mcc_pmu *mcc;
	u64 *die1;

	mcc = mcc_test_two_dies(test, &die1);
	die1[0] = U64_MAX;
	mcc_test_get(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc->failed);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), 0);
	KUNIT_EXPECT_EQ(test, mcc->owned | mcc->owned_die1, 0);

	die1[0] = 0;
	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	mcc_test_set_counts(mcc, 5, 5);
	mcc_test_update(mcc);

	/* An all-ones count on one die must not vanish in the sum. */
	mcc_test_set_counts(mcc, 9, 9);
	die1[AMCC_COUNT(T6050_AMCC_SLOT) / 8] = U64_MAX;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->bytes[MCC_PMU_READ], 5 * 64ULL);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), 0);
	KUNIT_EXPECT_EQ(test, die1[0], 0);

	mcc_test_put(mcc);
}

/* Something else enabled the first die's counters. Release only the second's. */
static void mcc_test_amcc_die1_owned(struct kunit *test)
{
	struct apple_mcc_pmu *mcc;
	u64 *die1;

	mcc = mcc_test_two_dies(test, &die1);
	*mcc_test_reg64(mcc, 0) = amcc_mask(mcc);
	mcc_test_get(mcc);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	KUNIT_EXPECT_EQ(test, mcc->owned_die1, amcc_mask(mcc));

	mcc_test_put(mcc);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), amcc_mask(mcc));
	KUNIT_EXPECT_EQ(test, die1[0], 0);
	KUNIT_EXPECT_EQ(test, mcc->owned_die1, 0);
}

/* The second die turns unreadable while in use. Release it once it reads again. */
static void mcc_test_amcc_die1_unpowered(struct kunit *test)
{
	struct apple_mcc_pmu *mcc;
	u64 *die1;

	mcc = mcc_test_two_dies(test, &die1);
	mcc_test_get(mcc);
	KUNIT_ASSERT_TRUE(test, mcc->running);

	die1[0] = U64_MAX;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, *mcc_test_reg64(mcc, 0), 0);
	KUNIT_EXPECT_EQ(test, mcc->owned, 0);
	KUNIT_EXPECT_EQ(test, die1[0], U64_MAX);
	KUNIT_EXPECT_EQ(test, mcc->owned_die1, amcc_mask(mcc));

	die1[0] = amcc_mask(mcc);
	mcc_test_put(mcc);
	KUNIT_EXPECT_EQ(test, die1[0], 0);
	KUNIT_EXPECT_EQ(test, mcc->owned_die1, 0);
}

static struct perf_event *mcc_test_event(struct kunit *test, struct apple_mcc_pmu *mcc, u64 config)
{
	struct perf_event *event = kunit_kzalloc(test, sizeof(*event), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, event);
	event->pmu = &mcc->pmu;
	event->attr.type = MCC_TEST_TYPE;
	event->attr.config = config;
	event->cpu = 0;
	return event;
}

/*
 * perf calls event_init before it has checked that the caller may count
 * system-wide. It must not touch the hardware, whatever it is given.
 */
static void mcc_test_event_init(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);
	struct perf_event *event;

	event = mcc_test_event(test, mcc, MCC_PMU_WRITE);
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_init(event), 0);
	KUNIT_EXPECT_EQ(test, event->hw.config, MCC_PMU_WRITE);

	event = mcc_test_event(test, mcc, MCC_PMU_READ);
	event->attr.type = PERF_TYPE_HARDWARE;
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_init(event), -ENOENT);

	event = mcc_test_event(test, mcc, MCC_PMU_READ);
	event->attr.sample_period = 1000;
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_init(event), -EOPNOTSUPP);

	event = mcc_test_event(test, mcc, MCC_PMU_READ);
	event->attach_state = PERF_ATTACH_TASK;
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_init(event), -EOPNOTSUPP);

	event = mcc_test_event(test, mcc, MCC_PMU_READ);
	event->cpu = -1;
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_init(event), -EINVAL);

	event = mcc_test_event(test, mcc, MCC_PMU_EVENTS);
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_init(event), -EINVAL);

	KUNIT_EXPECT_EQ(test, mcc->users, 0);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));
}

/* The hardware counts from the first scheduled event to the last. */
static void mcc_test_events(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_dcs_pmu(test);
	struct perf_event *read = mcc_test_event(test, mcc, MCC_PMU_READ);
	struct perf_event *write = mcc_test_event(test, mcc, MCC_PMU_WRITE);

	KUNIT_ASSERT_EQ(test, apple_mcc_pmu_event_init(read), 0);
	KUNIT_ASSERT_EQ(test, apple_mcc_pmu_event_init(write), 0);

	mcc_test_set_counts(mcc, 100, 200);
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_add(read, PERF_EF_START), 0);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	KUNIT_EXPECT_EQ(test, read->hw.state, 0);

	/* An event only counts from when it was started itself. */
	mcc_test_set_counts(mcc, 110, 220);
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_add(write, PERF_EF_START), 0);
	KUNIT_EXPECT_EQ(test, mcc->users, 2);

	mcc_test_set_counts(mcc, 111, 223);
	apple_mcc_pmu_event_read(read);
	apple_mcc_pmu_event_read(write);
	KUNIT_EXPECT_EQ(test, local64_read(&read->count), 11LL * mcc->scale);
	KUNIT_EXPECT_EQ(test, local64_read(&write->count), 3LL * mcc->scale);

	/* A removed event has its final count and no longer advances. */
	mcc_test_set_counts(mcc, 115, 223);
	apple_mcc_pmu_event_del(read, 0);
	KUNIT_EXPECT_EQ(test, local64_read(&read->count), 15LL * mcc->scale);
	KUNIT_EXPECT_TRUE(test, read->hw.state & PERF_HES_STOPPED);
	KUNIT_EXPECT_TRUE(test, mcc->running);

	mcc_test_set_counts(mcc, 120, 224);
	apple_mcc_pmu_event_del(write, 0);
	KUNIT_EXPECT_EQ(test, local64_read(&write->count), 4LL * mcc->scale);
	KUNIT_EXPECT_EQ(test, local64_read(&read->count), 15LL * mcc->scale);
	KUNIT_EXPECT_EQ(test, mcc->users, 0);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));

	/* Scheduled again, it carries on from its count. */
	mcc_test_set_counts(mcc, 1000, 1000);
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_add(read, PERF_EF_START), 0);
	mcc_test_set_counts(mcc, 1002, 1000);
	apple_mcc_pmu_event_del(read, 0);
	KUNIT_EXPECT_EQ(test, local64_read(&read->count), 17LL * mcc->scale);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));

	/* Scheduled but not started, an event holds the counters and counts nothing. */
	KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_add(write, 0), 0);
	KUNIT_EXPECT_TRUE(test, write->hw.state & PERF_HES_STOPPED);
	KUNIT_EXPECT_TRUE(test, mcc->running);
	mcc_test_set_counts(mcc, 1002, 1050);
	apple_mcc_pmu_event_del(write, 0);
	KUNIT_EXPECT_EQ(test, local64_read(&write->count), 4LL * mcc->scale);
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));
}

static void mcc_test_event_attrs(struct kunit *test, struct apple_mcc_pmu *mcc, bool two_dies)
{
	static const struct {
		const char *name;
		const char *value;
	} attrs[] = {
		{ "read_bytes", "event=0x0\n" },
		{ "read_bytes.unit", "Bytes\n" },
		{ "write_bytes", "event=0x1\n" },
		{ "write_bytes.unit", "Bytes\n" },
		{ "read_bytes_die0", "event=0x2\n" },
		{ "read_bytes_die0.unit", "Bytes\n" },
		{ "write_bytes_die0", "event=0x3\n" },
		{ "write_bytes_die0.unit", "Bytes\n" },
		{ "read_bytes_die1", "event=0x4\n" },
		{ "read_bytes_die1.unit", "Bytes\n" },
		{ "write_bytes_die1", "event=0x5\n" },
		{ "write_bytes_die1.unit", "Bytes\n" },
	};
	const struct attribute_group *group = &apple_mcc_pmu_events_group;
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_GT(test, format_attr_event.show(mcc->dev, &format_attr_event, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "config:0-2\n");
	KUNIT_ASSERT_NOT_NULL(test, group->is_visible);
	dev_set_drvdata(mcc->dev, &mcc->pmu);
	for (i = 0; i < ARRAY_SIZE(attrs); i++) {
		struct attribute *attr = group->attrs[i];
		struct device_attribute *da;
		umode_t mode;

		KUNIT_ASSERT_NOT_NULL(test, attr);
		KUNIT_EXPECT_STREQ(test, attr->name, attrs[i].name);
		mode = group->is_visible(&mcc->dev->kobj, attr, i);
		KUNIT_EXPECT_EQ_MSG(test, mode, two_dies || i < 4 ? 0444 : 0, "%s", attr->name);
		if (!mode)
			continue;
		da = container_of(attr, struct device_attribute, attr);
		KUNIT_ASSERT_GT(test, da->show(mcc->dev, da, buf), 0);
		KUNIT_EXPECT_STREQ(test, buf, attrs[i].value);
	}
	KUNIT_EXPECT_NULL(test, group->attrs[i]);
}

static void mcc_test_single_die_events(struct kunit *test)
{
	struct apple_mcc_pmu *mcc = mcc_test_pmu(test, NULL, 32);
	unsigned int i;

	mcc_test_event_attrs(test, mcc, false);
	for (i = 0; i < MCC_PMU_EVENTS; i++) {
		struct perf_event *event = mcc_test_event(test, mcc, i);

		KUNIT_EXPECT_EQ(test, apple_mcc_pmu_event_init(event), i < 2 ? 0 : -ENOENT);
	}
	KUNIT_EXPECT_TRUE(test, mcc_test_regs_idle(test, mcc));
}

static void mcc_test_die_events(struct kunit *test)
{
	const u64 counts[] = { 10, 6, 3, 4, 7, 2 };
	const u64 reset[] = { 10, 11, 5, 5, 7, 6 };
	const u64 resumed[] = { 17, 14, 9, 7, 10, 7 };
	struct perf_event *events[ARRAY_SIZE(counts)];
	struct apple_mcc_pmu *mcc;
	unsigned int i;
	u64 *die1;

	mcc = mcc_test_two_dies(test, &die1);
	mcc_test_event_attrs(test, mcc, true);
	mcc_test_set_counts(mcc, 100, 200);
	die1[AMCC_COUNT(T6050_AMCC_SLOT) / 8] = 500;
	for (i = 0; i < ARRAY_SIZE(events); i++) {
		events[i] = mcc_test_event(test, mcc, i);
		KUNIT_ASSERT_EQ(test, apple_mcc_pmu_event_init(events[i]), 0);
		KUNIT_ASSERT_EQ(test, apple_mcc_pmu_event_add(events[i], PERF_EF_START), 0);
	}

	mcc_test_set_counts(mcc, 103, 204);
	die1[AMCC_COUNT(T6050_AMCC_SLOT) / 8] = 507;
	die1[AMCC_COUNT(T6050_AMCC_SLOT + 1) / 8] = 2;
	for (i = 0; i < ARRAY_SIZE(events); i++) {
		apple_mcc_pmu_event_read(events[i]);
		KUNIT_EXPECT_EQ(test, local64_read(&events[i]->count), counts[i] * 64);
	}

	/* Die 1 reads reset. Only its reads and the sum went backwards. */
	mcc_test_set_counts(mcc, 105, 205);
	die1[AMCC_COUNT(T6050_AMCC_SLOT) / 8] = 1;
	die1[AMCC_COUNT(T6050_AMCC_SLOT + 1) / 8] = 6;
	mcc_test_update(mcc);
	for (i = 0; i < ARRAY_SIZE(events); i++)
		KUNIT_EXPECT_EQ(test, mcc->bytes[i], reset[i] * 64);

	/* A bad count on either die invalidates the entire sample. */
	mcc_test_set_counts(mcc, 115, 220);
	die1[AMCC_COUNT(T6050_AMCC_SLOT) / 8] = 10;
	die1[AMCC_COUNT(T6050_AMCC_SLOT + 1) / 8] = U64_MAX;
	mcc_test_update(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->running);
	for (i = 0; i < ARRAY_SIZE(events); i++)
		KUNIT_EXPECT_EQ(test, mcc->bytes[i], reset[i] * 64);

	/* Restart from a new baseline on both dies. */
	die1[AMCC_COUNT(T6050_AMCC_SLOT + 1) / 8] = 20;
	mcc->retry = jiffies;
	mcc_test_update(mcc);
	KUNIT_ASSERT_TRUE(test, mcc->running);
	mcc_test_set_counts(mcc, 119, 222);
	die1[AMCC_COUNT(T6050_AMCC_SLOT) / 8] = 13;
	die1[AMCC_COUNT(T6050_AMCC_SLOT + 1) / 8] = 21;
	for (i = 0; i < ARRAY_SIZE(events); i++) {
		apple_mcc_pmu_event_del(events[i], 0);
		KUNIT_EXPECT_EQ(test, local64_read(&events[i]->count), resumed[i] * 64);
	}
}

static void mcc_test_dcs_range_channels(struct kunit *test)
{
	bool has_t8103 = false, has_t8112 = false;
	const struct of_device_id *id;

	for (id = apple_mcc_pmu_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t8103-mcc"))
			has_t8103 = true;
		if (!strcmp(id->compatible, "apple,t8112-mcc"))
			has_t8112 = true;
	}
	KUNIT_EXPECT_TRUE(test, has_t8103);
	KUNIT_EXPECT_TRUE(test, has_t8112);

	KUNIT_EXPECT_EQ(test, dcs_range_channels(false, 8 * PLANE_STRIDE), 8);
	KUNIT_EXPECT_EQ(test, dcs_range_channels(false, 7 * PLANE_STRIDE), -ENODEV);
	KUNIT_EXPECT_EQ(test, dcs_range_channels(false, SZ_32M), -ENODEV);

	KUNIT_EXPECT_EQ(test, dcs_range_channels(true, SZ_32M), T8112_DCS_CHANNELS);
	KUNIT_EXPECT_EQ(test, dcs_range_channels(true, 8 * PLANE_STRIDE), -ENODEV);
	KUNIT_EXPECT_EQ(test, dcs_range_channels(true, SZ_16M), -ENODEV);
	KUNIT_EXPECT_EQ(test, dcs_range_channels(true, 0), -ENODEV);
}

static struct kunit_case mcc_test_cases[] = {
	KUNIT_CASE_PARAM(mcc_test_dcs_start, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_dcs_counts, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_dcs_shared, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_dcs_busy, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_dcs_takeover, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_dcs_disabled, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_all_ones, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_suspend, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_reboot, mcc_test_dcs_gen_params),
	KUNIT_CASE(mcc_test_dcs_range_channels),
	KUNIT_CASE_PARAM(mcc_test_amcc_enable, mcc_test_amcc_gen_params),
	KUNIT_CASE(mcc_test_amcc_disabled),
	KUNIT_CASE(mcc_test_amcc_unpowered),
	KUNIT_CASE(mcc_test_amcc_lost),
	KUNIT_CASE(mcc_test_amcc_two_dies),
	KUNIT_CASE(mcc_test_amcc_die1_lost),
	KUNIT_CASE(mcc_test_amcc_die1_owned),
	KUNIT_CASE(mcc_test_amcc_die1_unpowered),
	KUNIT_CASE_PARAM(mcc_test_event_init, mcc_test_dcs_gen_params),
	KUNIT_CASE_PARAM(mcc_test_events, mcc_test_dcs_gen_params),
	KUNIT_CASE(mcc_test_single_die_events),
	KUNIT_CASE(mcc_test_die_events),
	{}
};

static struct kunit_suite mcc_test_suite = {
	.name = "apple-mcc-pmu",
	.test_cases = mcc_test_cases,
};

kunit_test_suite(mcc_test_suite);
