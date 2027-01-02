// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for MGLRU high-swappiness cold-start selection, in-RAM swap
 * refault discounting, and zswap entry presence checks.
 */

#include <kunit/test.h>
#include <linux/mmzone.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/zswap.h>

#include "../internal.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

static void set_ctrl_stats(struct lruvec *lruvec, int type,
			   unsigned long evicted, unsigned long refaulted)
{
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	int hist = lru_hist_from_seq(lrugen->min_seq[type]);

	atomic_long_set(&lrugen->evicted[hist][type][0], evicted);
	atomic_long_set(&lrugen->refaulted[hist][type][0], refaulted);
}

static void mglru_cold_start_swappiness_test(struct kunit *test)
{
	struct lruvec *lruvec;

	lruvec = kunit_kzalloc(test, sizeof(*lruvec), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, lruvec);

	/* swappiness <= 100 preserves file-first cold start */
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 0), LRU_GEN_FILE);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 1), LRU_GEN_FILE);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 60), LRU_GEN_FILE);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, MAX_SWAPPINESS / 2),
			LRU_GEN_FILE);

	/* swappiness > 100 scans anon first on cold start */
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, MAX_SWAPPINESS / 2 + 1),
			LRU_GEN_ANON);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 150), LRU_GEN_ANON);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 180), LRU_GEN_ANON);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, MAX_SWAPPINESS - 1),
			LRU_GEN_ANON);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, MAX_SWAPPINESS),
			LRU_GEN_ANON);
}

static void mglru_high_swappiness_file_fallback_test(struct kunit *test)
{
	struct lruvec *lruvec;

	lruvec = kunit_kzalloc(test, sizeof(*lruvec), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, lruvec);

	/* Below MIN_LRU_BATCH anon refaults, swappiness=180 stays anon-first */
	set_ctrl_stats(lruvec, LRU_GEN_ANON, 1000, MIN_LRU_BATCH - 1);
	set_ctrl_stats(lruvec, LRU_GEN_FILE, 0, 0);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 180), LRU_GEN_ANON);

	/* Heavy anon thrashing against dead file cache switches to file */
	set_ctrl_stats(lruvec, LRU_GEN_ANON, 1000, 300);
	set_ctrl_stats(lruvec, LRU_GEN_FILE, 0, 0);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 180), LRU_GEN_FILE);

	/*
	 * With active file refaults (20%) vs moderate anon refaults (40%),
	 * swappiness=180 (9:1 anon preference) still favors scanning anon.
	 */
	set_ctrl_stats(lruvec, LRU_GEN_ANON, 1000, 400);
	set_ctrl_stats(lruvec, LRU_GEN_FILE, 1000, 200);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 180), LRU_GEN_ANON);

	/*
	 * At swappiness=101 (101:99), 15% anon refaults vs 10% file refaults
	 * exceeds the weighted threshold and falls back to scanning file.
	 */
	set_ctrl_stats(lruvec, LRU_GEN_ANON, 1000, 150);
	set_ctrl_stats(lruvec, LRU_GEN_FILE, 1000, 100);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, MAX_SWAPPINESS / 2 + 1),
			LRU_GEN_FILE);
}

static void mglru_in_ram_refault_discount_test(struct kunit *test)
{
	struct lru_gen_folio *lrugen;
	long total_credit = 0;
	int i;

	lrugen = kunit_kzalloc(test, sizeof(*lrugen), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, lrugen);

	/* First 15 single-page in-RAM refaults accumulate without crediting */
	for (i = 0; i < 15; i++)
		KUNIT_EXPECT_EQ(test, lru_gen_in_ram_refault_credit(lrugen, 1), 0);

	/* 16th single-page in-RAM refault emits 1 credit */
	KUNIT_EXPECT_EQ(test, lru_gen_in_ram_refault_credit(lrugen, 1), 1);

	/* 1000 single-page refaults emit floor(1000 / 16) = 62 credits */
	for (i = 0; i < 1000; i++)
		total_credit += lru_gen_in_ram_refault_credit(lrugen, 1);
	KUNIT_EXPECT_EQ(test, total_credit, 62);

	/* Remaining 8 pages complete the next 16-page bucket */
	KUNIT_EXPECT_EQ(test, lru_gen_in_ram_refault_credit(lrugen, 8), 1);

	/* Multi-page folios (e.g. zeromap mTHP) preserve exact 1/16 credit */
	KUNIT_EXPECT_EQ(test, lru_gen_in_ram_refault_credit(lrugen, 5), 0);
	KUNIT_EXPECT_EQ(test, lru_gen_in_ram_refault_credit(lrugen, 11), 1);
	KUNIT_EXPECT_EQ(test, lru_gen_in_ram_refault_credit(lrugen, 64), 4);

	/* Unsigned wraparound across ULONG_MAX remains exact */
	atomic_long_set(&lrugen->in_ram_refaults, -1L);
	KUNIT_EXPECT_EQ(test, lru_gen_in_ram_refault_credit(lrugen, 1), 1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&lrugen->in_ram_refaults), 0);
}

static void mglru_in_ram_discount_prevents_anon_starvation_test(struct kunit *test)
{
	struct lruvec *lruvec;
	long credit = 0;
	int i;

	lruvec = kunit_kzalloc(test, sizeof(*lruvec), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, lruvec);

	/*
	 * 200 in-RAM zswap hits out of 1000 evicted anon pages yield only
	 * 12 discounted PID credits (< MIN_LRU_BATCH), so swappiness=180
	 * continues compressing anon instead of evicting clean file cache.
	 */
	for (i = 0; i < 200; i++)
		credit += lru_gen_in_ram_refault_credit(&lruvec->lrugen, 1);
	KUNIT_EXPECT_EQ(test, credit, 12);

	set_ctrl_stats(lruvec, LRU_GEN_ANON, 1000, credit);
	set_ctrl_stats(lruvec, LRU_GEN_FILE, 0, 0);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 180), LRU_GEN_ANON);

	/*
	 * Under extreme in-RAM thrashing (5000 hits out of 1000 evicted),
	 * discounted credits reach 312 and MGLRU still reclaims dead file
	 * cache instead of livelocking on compressed anon.
	 */
	for (; i < 5000; i++)
		credit += lru_gen_in_ram_refault_credit(&lruvec->lrugen, 1);
	KUNIT_EXPECT_EQ(test, credit, 312);

	set_ctrl_stats(lruvec, LRU_GEN_ANON, 1000, credit);
	KUNIT_EXPECT_EQ(test, get_type_to_scan(lruvec, 180), LRU_GEN_FILE);
}

static void zswap_entry_present_bounds_test(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, zswap_entry_present(swp_entry(0, 0)));
	KUNIT_EXPECT_FALSE(test,
			   zswap_entry_present(swp_entry(MAX_SWAPFILES - 1, 1)));
	KUNIT_EXPECT_FALSE(test,
			   zswap_entry_present(swp_entry(0, 1UL << 20)));
}

static struct kunit_case zswap_mglru_test_cases[] = {
	KUNIT_CASE(mglru_cold_start_swappiness_test),
	KUNIT_CASE(mglru_high_swappiness_file_fallback_test),
	KUNIT_CASE(mglru_in_ram_refault_discount_test),
	KUNIT_CASE(mglru_in_ram_discount_prevents_anon_starvation_test),
	KUNIT_CASE(zswap_entry_present_bounds_test),
	{}
};

static struct kunit_suite zswap_mglru_test_suite = {
	.name = "zswap_mglru",
	.test_cases = zswap_mglru_test_cases,
};

kunit_test_suite(zswap_mglru_test_suite);

MODULE_DESCRIPTION("KUnit tests for MGLRU and zswap reclaim helpers");
MODULE_LICENSE("GPL");
