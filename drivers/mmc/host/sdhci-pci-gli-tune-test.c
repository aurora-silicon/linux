// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the GL9755 SDR104 tuning fallback (sdhci-pci-gli-tune.h).
 */
#include <kunit/test.h>
#include <linux/errno.h>

#include "sdhci-pci-gli-tune.h"

static void gl9755_tune_success_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, gl9755_tune_next(MMC_TIMING_UHS_SDR104, false, true),
			GL9755_TUNE_DONE);
	KUNIT_EXPECT_EQ(test, gl9755_tune_next(MMC_TIMING_UHS_SDR104, false, false),
			GL9755_TUNE_DONE);
}

/* linux#4809: 205 MHz SSC fails, 200 MHz flat is tried next. */
static void gl9755_tune_ssc_fail_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, gl9755_tune_next(MMC_TIMING_UHS_SDR104, true, true),
			GL9755_TUNE_RETRY_200MHZ);
}

/* linux#6519: 200 MHz flat fails too, so SDR104 is left for this card. */
static void gl9755_tune_flat_fail_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, gl9755_tune_next(MMC_TIMING_UHS_SDR104, true, false),
			GL9755_TUNE_DROP_SDR104);
}

/* Other modes keep sdhci's fixed-sampling fallback, as before. */
static void gl9755_tune_other_modes_test(struct kunit *test)
{
	static const unsigned char timings[] = {
		MMC_TIMING_UHS_SDR50, MMC_TIMING_UHS_DDR50,
		MMC_TIMING_SD_HS, MMC_TIMING_MMC_HS200,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(timings); i++) {
		KUNIT_EXPECT_EQ(test, gl9755_tune_next(timings[i], true, false),
				GL9755_TUNE_DONE);
		KUNIT_EXPECT_EQ(test, gl9755_tune_next(timings[i], true, true),
				GL9755_TUNE_DONE);
	}
}

static void gl9755_forget_card_test(struct kunit *test)
{
	/* The card left: the next one starts at SDR104 205 MHz again. */
	KUNIT_EXPECT_TRUE(test, gl9755_forget_card(false, 0));
	/* A failed attach of a card still in the slot: keep the step-down. */
	KUNIT_EXPECT_FALSE(test, gl9755_forget_card(false, 1));
	/* Power cycles of an attached card (reset, suspend). */
	KUNIT_EXPECT_FALSE(test, gl9755_forget_card(true, 1));
	KUNIT_EXPECT_FALSE(test, gl9755_forget_card(true, 0));
	/* Presence unknown: keep it, as for a card still there. */
	KUNIT_EXPECT_FALSE(test, gl9755_forget_card(false, -EOPNOTSUPP));
}

static struct kunit_case gl9755_tune_cases[] = {
	KUNIT_CASE(gl9755_tune_success_test),
	KUNIT_CASE(gl9755_tune_ssc_fail_test),
	KUNIT_CASE(gl9755_tune_flat_fail_test),
	KUNIT_CASE(gl9755_tune_other_modes_test),
	KUNIT_CASE(gl9755_forget_card_test),
	{}
};

static struct kunit_suite gl9755_tune_suite = {
	.name = "sdhci-gli-gl9755-tune",
	.test_cases = gl9755_tune_cases,
};

kunit_test_suite(gl9755_tune_suite);

MODULE_DESCRIPTION("KUnit tests for the GL9755 SDR104 tuning fallback");
MODULE_LICENSE("GPL");
