// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the buffer size checks of DRM_IOCTL_ANE_SUBMIT and
 * DRM_IOCTL_ANE_BO_INIT, and the fault-drain scratch page.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/anon_inodes.h>
#include <linux/iommu.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <drm/drm_gem.h>
#include <drm/drm_mm.h>
#include <drm/drm_vma_manager.h>

#include "ane.h"

struct ane_submit_size_case {
	const char *desc;
	u64 tsk_size;
	u32 td_count;
	u32 td_size;
	size_t cmd_size;
	size_t btsp_size;
	int ret;
};

static const struct ane_submit_size_case ane_submit_size_cases[] = {
	{
		/* libane: the program in handles[0], one tile of bootstrap */
		.desc = "100 descriptors of 0x274 bytes",
		.tsk_size = 100 * 0x274, .td_count = 100, .td_size = 0x274,
		.cmd_size = SZ_64K + SZ_16K, .btsp_size = SZ_16K,
	},
	{
		.desc = "descriptors fill the task region",
		.tsk_size = 0x1000, .td_count = 0x400, .td_size = 4,
		.cmd_size = SZ_16K, .btsp_size = SZ_16K,
	},
	{
		.desc = "one descriptor past the task region",
		.tsk_size = 0x1000, .td_count = 0x401, .td_size = 4,
		.cmd_size = SZ_16K, .btsp_size = SZ_16K, .ret = -EINVAL,
	},
	{
		.desc = "65535 descriptors in one page",
		.tsk_size = 0x100, .td_count = 0xffff, .td_size = 4,
		.cmd_size = SZ_16K, .btsp_size = SZ_16K, .ret = -EINVAL,
	},
	{
		.desc = "task region one byte short of the buffer",
		.tsk_size = SZ_16K - 1, .td_count = 1, .td_size = 4,
		.cmd_size = SZ_16K, .btsp_size = SZ_16K,
	},
	{
		.desc = "task region as large as the buffer",
		.tsk_size = SZ_16K, .td_count = 1, .td_size = 4,
		.cmd_size = SZ_16K, .btsp_size = SZ_16K, .ret = -EINVAL,
	},
	{
		.desc = "first descriptor fills the bootstrap buffer",
		.tsk_size = SZ_16K, .td_count = 1, .td_size = SZ_16K,
		.cmd_size = SZ_32K, .btsp_size = SZ_16K,
	},
	{
		.desc = "first descriptor one word past the bootstrap buffer",
		.tsk_size = SZ_16K + 4, .td_count = 1, .td_size = SZ_16K + 4,
		.cmd_size = SZ_32K, .btsp_size = SZ_16K, .ret = -EINVAL,
	},
	{
		.desc = "largest descriptor array below 4 GiB",
		.tsk_size = 0x3fffULL * 0x40000, .td_count = 0x3fff,
		.td_size = 0x40000, .cmd_size = SZ_4G, .btsp_size = 0x40000,
	},
	{
		.desc = "descriptor array of 4 GiB",
		.tsk_size = SZ_4G, .td_count = 0x4000, .td_size = 0x40000,
		.cmd_size = SZ_4G + SZ_16K, .btsp_size = 0x40000,
		.ret = -EINVAL,
	},
};

KUNIT_ARRAY_PARAM_DESC(ane_submit_size, ane_submit_size_cases, desc);

static void ane_submit_sizes_test(struct kunit *test)
{
	const struct ane_submit_size_case *c = test->param_value;
	struct drm_ane_submit args = {
		.tsk_size = c->tsk_size,
		.td_count = c->td_count,
		.td_size = c->td_size,
	};

	KUNIT_EXPECT_EQ(test, ane_submit_check_sizes(&args, c->cmd_size,
						     c->btsp_size), c->ret);
}

static struct kunit_case ane_submit_test_cases[] = {
	KUNIT_CASE_PARAM(ane_submit_sizes_test, ane_submit_size_gen_params),
	{}
};

static struct kunit_suite ane_submit_test_suite = {
	.name = "ane-submit",
	.test_cases = ane_submit_test_cases,
};

struct ane_recoverable_case {
	const char *desc;
	bool tm_retention;
	unsigned int unproven;
	int err;
	u32 finished;
	bool recoverable;
};

static const struct ane_recoverable_case ane_recoverable_cases[] = {
	{ "T8103 timeout without events", false, 0, -ETIMEDOUT, 0, true },
	{ "T8103 timeout without events after a recovery", false, 1,
	  -ETIMEDOUT, 0, false },
	{ "T600x timeout without events", true, 0, -ETIMEDOUT, 0, true },
	{ "T600x timeout after a recovery", true, 1, -ETIMEDOUT, 0, true },
	{ "T600x timeout, last recovery allowed", true,
	  ANE_TM_RECOVERIES_MAX - 1, -ETIMEDOUT, 0, true },
	{ "T600x timeout, too many recoveries in a row", true,
	  ANE_TM_RECOVERIES_MAX, -ETIMEDOUT, 0, false },
	{ "T600x timeout with one finish line", true, 0, -ETIMEDOUT, 1, true },
	{ "T600x task error with one finish line", true, 0, -EIO, 1, true },
	{ "T600x bad event count", true, 0, -EIO, 0, true },
	{ "T600x task error after a recovery", true, 1, -EIO, 2, true },
};

KUNIT_ARRAY_PARAM_DESC(ane_recoverable, ane_recoverable_cases, desc);

static void ane_recoverable_test(struct kunit *test)
{
	const struct ane_recoverable_case *c = test->param_value;

	KUNIT_EXPECT_EQ(test, ane_tm_failure_recoverable(c->tm_retention,
							 c->unproven, c->err,
							 c->finished),
			c->recoverable);
}

static struct kunit_case ane_recovery_test_cases[] = {
	KUNIT_CASE_PARAM(ane_recoverable_test, ane_recoverable_gen_params),
	{}
};

static struct kunit_suite ane_recovery_test_suite = {
	.name = "ane-tm-recovery",
	.test_cases = ane_recovery_test_cases,
};

/* SUBMIT: only another client's buffer that the job does not name leaves. */
static void ane_bo_stays_mapped_test(struct kunit *test)
{
	static const struct ane_bo named_own = { .job_seq = 7, .client_id = 1 };
	static const struct ane_bo named_other = { .job_seq = 7, .client_id = 2 };
	static const struct ane_bo idle_own = { .job_seq = 6, .client_id = 1 };
	static const struct ane_bo idle_other = { .job_seq = 6, .client_id = 2 };

	KUNIT_EXPECT_TRUE(test, ane_bo_stays_mapped(&named_own, 7, 1));
	KUNIT_EXPECT_TRUE(test, ane_bo_stays_mapped(&named_other, 7, 1));
	KUNIT_EXPECT_TRUE(test, ane_bo_stays_mapped(&idle_own, 7, 1));
	KUNIT_EXPECT_FALSE(test, ane_bo_stays_mapped(&idle_other, 7, 1));
}

/* BO_INIT: the reservation and the map must agree for any page count. */
static void ane_bo_iova_size_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, ane_bo_iova_size(1, 14), (u64)SZ_16K);
	KUNIT_EXPECT_EQ(test, ane_bo_iova_size(0x3ffff, 14),
			(u64)SZ_4G - SZ_16K);
	KUNIT_EXPECT_EQ(test, ane_bo_iova_size(0x40000, 14), (u64)SZ_4G);
	KUNIT_EXPECT_EQ(test, ane_bo_iova_size(0x40001, 14),
			(u64)SZ_4G + SZ_16K);
	KUNIT_EXPECT_EQ(test, ane_bo_iova_size(U32_MAX, 12),
			(u64)U32_MAX << 12);
}

struct ane_bo_size_case {
	const char *desc;
	u64 size;
	u64 span;
	int ret;
};

/* The H13 allocator range: one page above zero up to 4 GiB. */
#define ANE_TEST_SPAN ((u64)SZ_4G - PAGE_SIZE)

static const struct ane_bo_size_case ane_bo_size_cases[] = {
	{ "zero bytes", 0, ANE_TEST_SPAN, -EINVAL },
	{ "one byte", 1, ANE_TEST_SPAN, 0 },
	{ "the whole range", ANE_TEST_SPAN, ANE_TEST_SPAN, 0 },
	{ "one byte past the range", ANE_TEST_SPAN + 1, ANE_TEST_SPAN, -E2BIG },
	{ "4 GiB", SZ_4G, ANE_TEST_SPAN, -E2BIG },
	{ "4 GiB and one page", (u64)SZ_4G + PAGE_SIZE, ANE_TEST_SPAN, -E2BIG },
	{ "page count past u32", (u64)PAGE_SIZE << 32, ANE_TEST_SPAN, -E2BIG },
	{ "largest u64", U64_MAX, ANE_TEST_SPAN, -E2BIG },
	{ "rounds up past a smaller range", SZ_16K + 1, SZ_16K + 1, -E2BIG },
	/* round_up() would wrap to 0 below these, for any range. */
	{ "largest u64, whole u64 range", U64_MAX, U64_MAX, -E2BIG },
	{ "one byte past the last whole page, whole u64 range",
	  U64_MAX - (PAGE_SIZE - 1) + 1, U64_MAX, -E2BIG },
	{ "last whole page, whole u64 range", U64_MAX - (PAGE_SIZE - 1),
	  U64_MAX, 0 },
};

KUNIT_ARRAY_PARAM_DESC(ane_bo_size, ane_bo_size_cases, desc);

static void ane_bo_check_size_test(struct kunit *test)
{
	const struct ane_bo_size_case *c = test->param_value;

	KUNIT_EXPECT_EQ(test, ane_bo_check_size(c->size, c->span), c->ret);
}

/*
 * The fault-drain scratch page is readable by the job that faulted.
 * Dirty some pages and give them back to the allocator first, so an
 * unzeroed allocation would very likely hand one of them out again
 * (likely, not certain: the allocator may pick other pages).
 */
#define ANE_TEST_SCRATCH_PAGES 16

static void ane_dart_scratch_page_zeroed_test(struct kunit *test)
{
	struct page *pages[ANE_TEST_SCRATCH_PAGES];
	int i;

	/* The allocator zeroes every page itself: nothing to tell apart. */
	if (want_init_on_alloc(GFP_KERNEL))
		kunit_skip(test, "init_on_alloc zeroes every page");

	for (i = 0; i < ARRAY_SIZE(pages); i++) {
		pages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
		memset(page_address(pages[i]), 0xa5, PAGE_SIZE);
	}
	for (i = 0; i < ARRAY_SIZE(pages); i++)
		__free_page(pages[i]);

	for (i = 0; i < ARRAY_SIZE(pages); i++) {
		pages[i] = ane_dart_alloc_scratch_page();
		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
	}
	for (i = 0; i < ARRAY_SIZE(pages); i++) {
		KUNIT_EXPECT_TRUE_MSG(test,
				      !memchr_inv(page_address(pages[i]), 0,
						  PAGE_SIZE),
				      "scratch page %d is not zeroed", i);
		__free_page(pages[i]);
	}
}

/*
 * Where a fault-drain page may go. The H13 layout: 16 KiB DART pages,
 * BO ranges packed back to back by the allocator. A job's buffer is in
 * the DART (MAPPED); the next BO, of this or another file, is not
 * (UNMAPPED), so a read a few bytes past the job's buffer faults in the
 * neighbour's range.
 */
#define ANE_TEST_PG SZ_16K

static struct drm_mm_node *ane_test_node(struct kunit *test, struct drm_mm *mm,
					 u64 page, u64 pages,
					 enum ane_mm_owner owner)
{
	struct drm_mm_node *node = kunit_kzalloc(test, sizeof(*node),
						  GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, node);
	node->start = page * ANE_TEST_PG;
	node->size = pages * ANE_TEST_PG;
	node->color = owner;
	KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(mm, node), 0);
	return node;
}

static void ane_dart_scratch_slot_test(struct kunit *test)
{
	struct ane_device *ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	struct drm_mm_node *job, *next, *other, *scratch, *kept, *host;
	struct drm_mm *mm;

	KUNIT_ASSERT_NOT_NULL(test, ane);
	mm = &ane->mm;

	/* One page above zero up to 64 pages. */
	drm_mm_init(mm, ANE_TEST_PG, 63 * ANE_TEST_PG);
	job = ane_test_node(test, mm, 1, 4, ANE_MM_BO_MAPPED);
	next = ane_test_node(test, mm, 5, 3, ANE_MM_BO_UNMAPPED);
	other = ane_test_node(test, mm, 8, 2, ANE_MM_BO_UNMAPPED);
	scratch = ane_test_node(test, mm, 12, 1, ANE_MM_SCRATCH);
	kept = ane_test_node(test, mm, 13, 2, ANE_MM_PRESERVED);

	/* Past the end of the job's buffer: the packed neighbour. */
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 5 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), 0);
	KUNIT_EXPECT_PTR_EQ(test, host, next);
	/* Inside and at the last page of a buffer the job does not name. */
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 6 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), 0);
	KUNIT_EXPECT_PTR_EQ(test, host, next);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 9 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), 0);
	KUNIT_EXPECT_PTR_EQ(test, host, other);
	/* An unmapped BO can host multiple drains at distinct IOVAs. */
	ane->scratch[0].iova = 5 * ANE_TEST_PG;
	ane->scratch[0].host = next;
	ane->scratch_pages = 1;
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 5 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), -EBUSY);
	KUNIT_EXPECT_NULL(test, host);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 6 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), 0);
	KUNIT_EXPECT_PTR_EQ(test, host, next);
	/* A hole: the drain reserves its own node. */
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 10 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), 0);
	KUNIT_EXPECT_NULL(test, host);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 40 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), 0);
	KUNIT_EXPECT_NULL(test, host);
	/* Ranges with PTEs cannot take a drain page. */
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 4 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), -EBUSY);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 12 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), -EBUSY);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 14 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), -EBUSY);
	KUNIT_EXPECT_NULL(test, host);
	/* Past the end of the allocator range. */
	KUNIT_EXPECT_NE(test, ane_dart_scratch_slot(ane, 64 * ANE_TEST_PG,
						    ANE_TEST_PG, &host), 0);
	KUNIT_EXPECT_NE(test, ane_dart_scratch_slot(ane, U64_MAX & ~(u64)(ANE_TEST_PG - 1),
						    ANE_TEST_PG, &host), 0);

	drm_mm_remove_node(job);
	drm_mm_remove_node(next);
	drm_mm_remove_node(other);
	drm_mm_remove_node(scratch);
	drm_mm_remove_node(kept);
	drm_mm_takedown(mm);
}

/*
 * A BO whose range holds a drain page must not be mapped or have its
 * range freed until the drain page is released.
 */
static void ane_dart_scratch_in_test(struct kunit *test)
{
	struct ane_device *ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	struct drm_mm_node a = {}, b = {};

	KUNIT_ASSERT_NOT_NULL(test, ane);
	KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, &a));
	ane->scratch[0].host = NULL;	/* a page in a hole */
	ane->scratch[1].host = &b;
	ane->scratch_pages = 2;
	KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, &a));
	KUNIT_EXPECT_TRUE(test, ane_dart_scratch_in(ane, &b));
	KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, NULL));
	/* Released: the count is what the drain and release maintain. */
	ane->scratch_pages = 0;
	KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, &b));
}

static void ane_dart_scratch_slot_bounds_test(struct kunit *test)
{
	struct ane_device *ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	struct drm_mm_node *unmapped, *host;
	struct drm_mm *mm;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, ane);
	ane->shift = 14;
	mm = &ane->mm;

	/* One page above zero up to 64 pages: page 0 is the NULL guard page. */
	drm_mm_init(mm, ANE_TEST_PG, 63 * ANE_TEST_PG);
	unmapped = ane_test_node(test, mm, 5, 3, ANE_MM_BO_UNMAPPED);

	/* Below allocator start (NULL guard page) and straddling bounds. */
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 0, ANE_TEST_PG, &host),
			-ERANGE);
	KUNIT_EXPECT_NULL(test, host);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, ANE_TEST_PG / 2,
						    ANE_TEST_PG, &host),
			-ERANGE);
	KUNIT_EXPECT_NULL(test, host);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 63 * ANE_TEST_PG,
						    2 * ANE_TEST_PG, &host),
			-ERANGE);
	KUNIT_EXPECT_NULL(test, host);

	/* Zero-size and wrapping requests must be rejected. */
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 0, 0, &host), -EINVAL);
	KUNIT_EXPECT_NULL(test, host);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 10 * ANE_TEST_PG,
						    0, &host), -EINVAL);
	KUNIT_EXPECT_NULL(test, host);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, U64_MAX - ANE_TEST_PG + 1,
						    ANE_TEST_PG, &host),
			-EINVAL);
	KUNIT_EXPECT_NULL(test, host);

	/* Partial overlap with an active scratch page must be rejected. */
	ane->scratch[0].iova = 5 * ANE_TEST_PG;
	ane->scratch[0].host = unmapped;
	ane->scratch_pages = 1;
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 5 * ANE_TEST_PG + SZ_4K,
						    ANE_TEST_PG, &host),
			-EBUSY);
	KUNIT_EXPECT_NULL(test, host);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 5 * ANE_TEST_PG - SZ_4K,
						    ANE_TEST_PG, &host),
			-EBUSY);
	KUNIT_EXPECT_NULL(test, host);

	/* Full scratch table and invalid counts must not overrun scratch[]. */
	for (i = 0; i < ANE_DART_SCRATCH_MAX; i++) {
		ane->scratch[i].iova = (20 + i) * ANE_TEST_PG;
		ane->scratch[i].host = NULL;
	}
	ane->scratch_pages = ANE_DART_SCRATCH_MAX;
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 40 * ANE_TEST_PG,
						    ANE_TEST_PG, &host),
			-ENOSPC);
	KUNIT_EXPECT_NULL(test, host);

	ane->scratch_pages = ANE_DART_SCRATCH_MAX + 2;
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 40 * ANE_TEST_PG,
						    ANE_TEST_PG, &host),
			-ENOSPC);
	KUNIT_EXPECT_NULL(test, host);

	ane->scratch_pages = -1;
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 40 * ANE_TEST_PG,
						    ANE_TEST_PG, &host),
			-ENOSPC);
	KUNIT_EXPECT_NULL(test, host);

	drm_mm_remove_node(unmapped);
	drm_mm_takedown(mm);
}

static void ane_dart_scratch_in_bounds_test(struct kunit *test)
{
	struct ane_device *ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	struct drm_mm_node a = {}, b = {};

	KUNIT_ASSERT_NOT_NULL(test, ane);

	ane->scratch[0].host = &a;
	ane->scratch[ANE_DART_SCRATCH_MAX - 1].host = &b;

	ane->scratch_pages = -1;
	KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, &a));

	ane->scratch_pages = ANE_DART_SCRATCH_MAX;
	KUNIT_EXPECT_TRUE(test, ane_dart_scratch_in(ane, &b));

	ane->scratch_pages = ANE_DART_SCRATCH_MAX + 4;
	KUNIT_EXPECT_TRUE(test, ane_dart_scratch_in(ane, &b));
	KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, NULL));
}

static void ane_release_preserved_pages_test(struct kunit *test)
{
	struct folio *full, *tail, *single, *mid, *after;
	struct page **pages;
	unsigned int i;

	ane_release_preserved_pages(NULL, 4);

	/*
	 * Mirror drm_gem_get_pages(): kvmalloc (exercise vmalloc backing) plus
	 * one reference per shmem folio spread across consecutive subpages,
	 * including a multi-page folio truncated at the end of the BO.
	 */
	full = folio_alloc(GFP_KERNEL, 2);
	tail = folio_alloc(GFP_KERNEL, 2);
	single = folio_alloc(GFP_KERNEL, 0);
	pages = vmalloc_array(7, sizeof(*pages));
	if (!full || !tail || !single || !pages) {
		if (full)
			folio_put(full);
		if (tail)
			folio_put(tail);
		if (single)
			folio_put(single);
		kvfree(pages);
		KUNIT_FAIL_AND_ABORT(test, "allocation failed");
	}

	/*
	 * Hold extra guard references above the single pages[] reference so a
	 * regression to one put per slot fails the refcount check cleanly
	 * instead of freeing the folio before inspection.
	 */
	for (i = 0; i < 4; i++) {
		folio_get(full);
		folio_get(tail);
	}
	for (i = 0; i < 2; i++)
		folio_get(single);

	for (i = 0; i < 4; i++)
		pages[i] = folio_page(full, i);
	pages[4] = folio_page(single, 0);
	pages[5] = folio_page(tail, 0);
	pages[6] = folio_page(tail, 1);

	ane_release_preserved_pages(pages, 7);

	KUNIT_EXPECT_EQ(test, folio_ref_count(full), 4);
	KUNIT_EXPECT_EQ(test, folio_ref_count(single), 2);
	KUNIT_EXPECT_EQ(test, folio_ref_count(tail), 4);

	for (i = 0; i < 4; i++) {
		folio_put(full);
		folio_put(tail);
	}
	for (i = 0; i < 2; i++)
		folio_put(single);

	/*
	 * Also verify NULL slots and an entry starting mid-folio: the skip
	 * must account for folio_page_idx() so the next folio is still put.
	 */
	mid = folio_alloc(GFP_KERNEL, 2);
	after = folio_alloc(GFP_KERNEL, 0);
	pages = vmalloc_array(5, sizeof(*pages));
	if (!mid || !after || !pages) {
		if (mid)
			folio_put(mid);
		if (after)
			folio_put(after);
		kvfree(pages);
		KUNIT_FAIL_AND_ABORT(test, "allocation failed");
	}

	for (i = 0; i < 4; i++)
		folio_get(mid);
	for (i = 0; i < 2; i++)
		folio_get(after);

	pages[0] = NULL;
	pages[1] = folio_page(mid, 1);
	pages[2] = folio_page(mid, 2);
	pages[3] = folio_page(mid, 3);
	pages[4] = folio_page(after, 0);

	ane_release_preserved_pages(pages, 5);

	KUNIT_EXPECT_EQ(test, folio_ref_count(mid), 4);
	KUNIT_EXPECT_EQ(test, folio_ref_count(after), 2);

	for (i = 0; i < 4; i++)
		folio_put(mid);
	for (i = 0; i < 2; i++)
		folio_put(after);
}

static int ane_test_gem_mmap_file(struct file *file,
				  struct vm_area_struct *vma)
{
	struct drm_gem_object *gem = file->private_data;

	return drm_gem_mmap_obj(gem, gem->size, vma);
}

static const struct file_operations ane_test_gem_mmap_fops = {
	.owner = THIS_MODULE,
	.mmap = ane_test_gem_mmap_file,
};

static void ane_gem_mmap_wiring_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, ane_drm_fops.mmap == drm_gem_mmap);
	KUNIT_EXPECT_NOT_NULL(test, ane_gem_object_funcs.mmap);
	KUNIT_EXPECT_NOT_NULL(test, ane_gem_object_funcs.vm_ops);
}

/*
 * A sub-page VMA (vma_pages(vma) == 0, such as a 4 KiB user mapping on a
 * 16 KiB kernel) fails in ane_gem_mmap() with -ENXIO; drm_gem_mmap_obj()
 * must drop the VMA reference it acquired before returning the error.
 */
static void ane_gem_mmap_subpage_enxio_refcount_test(struct kunit *test)
{
	struct page *page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	struct ane_bo *bo = kunit_kzalloc(test, sizeof(*bo), GFP_KERNEL);
	struct vm_area_struct vma = {
		.vm_start = PAGE_SIZE,
		.vm_end = PAGE_SIZE + (PAGE_SIZE / 4),
		.vm_pgoff = 7,
	};

	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_NOT_NULL(test, bo);

	kref_init(&bo->base.refcount);
	bo->base.funcs = &ane_gem_object_funcs;
	bo->base.size = PAGE_SIZE;
	bo->pages = &page;
	bo->npages = 1;

	KUNIT_ASSERT_EQ(test, vma_pages(&vma), 0UL);
	KUNIT_EXPECT_EQ(test, drm_gem_mmap_obj(&bo->base, bo->base.size, &vma),
			-ENXIO);
	KUNIT_EXPECT_EQ(test, kref_read(&bo->base.refcount), 1U);

	__free_page(page);
}

/*
 * Failures inside ane_gem_mmap() (including vm_map_pages() range mismatch,
 * partial-insert error, and NULL pages) must unwind through
 * drm_gem_mmap_obj() without leaking the GEM reference or page refs.
 */
static void ane_gem_mmap_error_refcount_test(struct kunit *test)
{
	struct page *page0 = alloc_page(GFP_KERNEL | __GFP_ZERO);
	struct ane_bo *bo = kunit_kzalloc(test, sizeof(*bo), GFP_KERNEL);
	struct page *pages[2];
	struct file *filp;
	unsigned long addr;

	KUNIT_ASSERT_NOT_NULL(test, page0);
	KUNIT_ASSERT_NOT_NULL(test, bo);
	KUNIT_ASSERT_EQ(test, kunit_attach_mm(), 0);

	kref_init(&bo->base.refcount);
	bo->base.funcs = &ane_gem_object_funcs;

	filp = anon_inode_getfile("[ane-kunit-mmap]", &ane_test_gem_mmap_fops,
				  &bo->base, O_RDWR);
	KUNIT_ASSERT_FALSE(test, IS_ERR(filp));

	/* 1. vm_map_pages() range mismatch: VMA covers 2 pages, BO has 1. */
	bo->base.size = 2 * PAGE_SIZE;
	bo->pages = &page0;
	bo->npages = 1;
	addr = vm_mmap(filp, 0, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE,
		       MAP_SHARED, 0);
	KUNIT_EXPECT_TRUE(test, IS_ERR_VALUE(addr));
	KUNIT_EXPECT_EQ(test, (long)addr, -ENXIO);
	KUNIT_EXPECT_EQ(test, kref_read(&bo->base.refcount), 1U);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page0)), 1);

	/*
	 * 2. Partial vm_map_pages() failure: page 0 inserts cleanly, page 1
	 * (shared zero page in a writable shared VMA without pfn_mkwrite)
	 * fails with -EINVAL. Both GEM refcount and page 0 refcount must
	 * unwind to 1.
	 */
	pages[0] = page0;
	pages[1] = ZERO_PAGE(0);
	bo->base.size = 2 * PAGE_SIZE;
	bo->pages = pages;
	bo->npages = 2;
	addr = vm_mmap(filp, 0, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE,
		       MAP_SHARED, 0);
	KUNIT_EXPECT_TRUE(test, IS_ERR_VALUE(addr));
	KUNIT_EXPECT_EQ(test, (long)addr, -EINVAL);
	KUNIT_EXPECT_EQ(test, kref_read(&bo->base.refcount), 1U);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page0)), 1);

	/* 3. Missing page array fails cleanly without leaking the GEM ref. */
	bo->base.size = PAGE_SIZE;
	bo->pages = NULL;
	bo->npages = 1;
	addr = vm_mmap(filp, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
		       MAP_SHARED, 0);
	KUNIT_EXPECT_TRUE(test, IS_ERR_VALUE(addr));
	KUNIT_EXPECT_EQ(test, (long)addr, -EINVAL);
	KUNIT_EXPECT_EQ(test, kref_read(&bo->base.refcount), 1U);

	fput(filp);
	__free_page(page0);
}

/*
 * Normal mmap() through drm_gem_mmap_obj() -> ane_gem_mmap() must preserve
 * VMA flags (VM_IO | VM_DONTEXPAND | VM_DONTDUMP | VM_MIXEDMAP, no VM_PFNMAP),
 * page protection, CPU read/write access, and exact GEM refcount balance on
 * munmap().
 */
static void ane_gem_mmap_success_and_munmap_test(struct kunit *test)
{
	const vm_flags_t want_flags = VM_IO | VM_DONTEXPAND | VM_DONTDUMP |
				      VM_MIXEDMAP;
	struct page *page0 = alloc_page(GFP_KERNEL | __GFP_ZERO);
	struct ane_bo *bo = kunit_kzalloc(test, sizeof(*bo), GFP_KERNEL);
	struct vm_area_struct *vma;
	struct file *filp;
	pgprot_t cached, wc;
	unsigned long addr;
	u32 val = 0;

	KUNIT_ASSERT_NOT_NULL(test, page0);
	KUNIT_ASSERT_NOT_NULL(test, bo);
	KUNIT_ASSERT_EQ(test, kunit_attach_mm(), 0);

	*(u32 *)page_address(page0) = 0x5a5a5a5aU;
	kref_init(&bo->base.refcount);
	bo->base.funcs = &ane_gem_object_funcs;
	bo->base.size = PAGE_SIZE;
	bo->pages = &page0;
	bo->npages = 1;

	filp = anon_inode_getfile("[ane-kunit-mmap]", &ane_test_gem_mmap_fops,
				  &bo->base, O_RDWR);
	KUNIT_ASSERT_FALSE(test, IS_ERR(filp));

	addr = vm_mmap(filp, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
		       MAP_SHARED, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR_VALUE(addr));
	KUNIT_EXPECT_EQ(test, kref_read(&bo->base.refcount), 2U);

	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, addr);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_EXPECT_EQ(test, vma->vm_pgoff, 0UL);
	KUNIT_EXPECT_PTR_EQ(test, vma->vm_private_data, &bo->base);
	KUNIT_EXPECT_PTR_EQ(test, vma->vm_ops, ane_gem_object_funcs.vm_ops);
	KUNIT_EXPECT_EQ(test, vma->vm_flags & want_flags, want_flags);
	KUNIT_EXPECT_EQ(test, vma->vm_flags & VM_PFNMAP, (vm_flags_t)0);
	cached = pgprot_decrypted(vma_get_page_prot(vma));
	wc = pgprot_decrypted(pgprot_writecombine(vma_get_page_prot(vma)));
	KUNIT_EXPECT_TRUE(test,
			  pgprot_val(vma->vm_page_prot) == pgprot_val(cached) ||
			  pgprot_val(vma->vm_page_prot) == pgprot_val(wc));
	mmap_read_unlock(current->mm);

	KUNIT_EXPECT_EQ(test, copy_from_user(&val, (void __user *)addr,
					     sizeof(val)), 0UL);
	KUNIT_EXPECT_EQ(test, val, 0x5a5a5a5aU);

	val = 0xa5c33c5aU;
	KUNIT_EXPECT_EQ(test, copy_to_user((void __user *)addr, &val,
					   sizeof(val)), 0UL);
	KUNIT_EXPECT_EQ(test, *(u32 *)page_address(page0), 0xa5c33c5aU);

	KUNIT_ASSERT_EQ(test, vm_munmap(addr, PAGE_SIZE), 0);
	KUNIT_EXPECT_EQ(test, kref_read(&bo->base.refcount), 1U);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page0)), 1);

	fput(filp);
	__free_page(page0);
}

#define ANE_TEST_DART_STREAM_CMD	0x20
#define ANE_TEST_DART_CMD_INV		BIT(20)
#define ANE_TEST_DART_STREAM_SEL	0x34

struct ane_test_iommu_domain {
	struct iommu_domain domain;
	unsigned int map_calls;
	unsigned int unmap_calls;
	int map_err;
	bool fail_unmap;
};

static int ane_test_iommu_map_pages(struct iommu_domain *domain,
				    unsigned long iova, phys_addr_t paddr,
				    size_t pgsize, size_t pgcount, int prot,
				    gfp_t gfp, size_t *mapped)
{
	struct ane_test_iommu_domain *td =
		container_of(domain, struct ane_test_iommu_domain, domain);

	td->map_calls++;
	if (td->map_err)
		return td->map_err;
	*mapped = pgsize * pgcount;
	return 0;
}

static size_t ane_test_iommu_unmap_pages(struct iommu_domain *domain,
					 unsigned long iova, size_t pgsize,
					 size_t pgcount,
					 struct iommu_iotlb_gather *gather)
{
	struct ane_test_iommu_domain *td =
		container_of(domain, struct ane_test_iommu_domain, domain);

	td->unmap_calls++;
	if (td->fail_unmap)
		return 0;
	return pgsize * pgcount;
}

static const struct iommu_domain_ops ane_test_iommu_ops = {
	.map_pages = ane_test_iommu_map_pages,
	.unmap_pages = ane_test_iommu_unmap_pages,
};

static struct ane_device *ane_test_alloc_dart_dev(struct kunit *test,
						  struct ane_test_iommu_domain **td_out,
						  u32 **regs_out)
{
	struct ane_test_iommu_domain *td;
	struct ane_device *ane;
	struct device *dev;
	u32 *regs;

	dev = kunit_device_register(test, "ane-dart-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ane);
	td = kunit_kzalloc(test, sizeof(*td), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, td);
	regs = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	td->domain.type = IOMMU_DOMAIN_UNMANAGED;
	td->domain.pgsize_bitmap = PAGE_SIZE;
	td->domain.ops = &ane_test_iommu_ops;

	ane->dev = dev;
	ane->domain = &td->domain;
	ane->shift = PAGE_SHIFT;
	ane->dart_count = 1;
	ane->darts[0].regs = (__force void __iomem *)regs;
	ane->darts[0].sid = 3;
	mutex_init(&ane->iommu_lock);
	mutex_init(&ane->engine_lock);
	drm_mm_init(&ane->mm, PAGE_SIZE, 64 * PAGE_SIZE);

	*td_out = td;
	*regs_out = regs;
	return ane;
}

static void ane_dart_release_scratch_tlb_and_fail_closed_test(struct kunit *test)
{
	struct ane_test_iommu_domain *td;
	struct ane_device *ane;
	struct drm_mm_node *node;
	struct page *page;
	u32 *regs;

	ane = ane_test_alloc_dart_dev(test, &td, &regs);

	/* 1. Normal unmap + successful TLB invalidate removes node and frees page. */
	node = kzalloc_obj(*node);
	KUNIT_ASSERT_NOT_NULL(test, node);
	node->start = 4 * PAGE_SIZE;
	node->size = PAGE_SIZE;
	node->color = ANE_MM_SCRATCH;
	KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(&ane->mm, node), 0);

	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, page);
	get_page(page);

	ane->scratch[0].iova = node->start;
	ane->scratch[0].node = node;
	ane->scratch[0].page = page;
	ane_dart_release_scratch(ane, ane->scratch, 1);

	KUNIT_EXPECT_EQ(test, td->unmap_calls, 1U);
	KUNIT_EXPECT_EQ(test, regs[ANE_TEST_DART_STREAM_SEL / 4], BIT(3));
	KUNIT_EXPECT_EQ(test, regs[ANE_TEST_DART_STREAM_CMD / 4],
			(u32)ANE_TEST_DART_CMD_INV);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page)), 1);
	KUNIT_EXPECT_TRUE(test, drm_mm_clean(&ane->mm));
	__free_page(page);

	/* 2. Failed TLB invalidate must retain both the drm_mm node and backing page. */
	node = kzalloc_obj(*node);
	KUNIT_ASSERT_NOT_NULL(test, node);
	node->start = 5 * PAGE_SIZE;
	node->size = PAGE_SIZE;
	node->color = ANE_MM_SCRATCH;
	KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(&ane->mm, node), 0);

	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, page);
	get_page(page);

	regs[ANE_TEST_DART_STREAM_CMD / 4] = 0;
	ane->dart_count = 2;
	ane->darts[1].regs = (__force void __iomem *)regs;
	ane->darts[1].sid = 32;
	ane->scratch[0].iova = node->start;
	ane->scratch[0].node = node;
	ane->scratch[0].page = page;
	ane_dart_release_scratch(ane, ane->scratch, 1);

	KUNIT_EXPECT_EQ(test, regs[ANE_TEST_DART_STREAM_CMD / 4],
			(u32)ANE_TEST_DART_CMD_INV);
	KUNIT_EXPECT_TRUE(test, drm_mm_node_allocated(node));
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page)), 2);
	ane->dart_count = 1;
	drm_mm_remove_node(node);
	kfree(node);
	put_page(page);
	__free_page(page);

	/* 3. Short unmap must retain both the drm_mm node and backing page fail-closed. */
	node = kzalloc_obj(*node);
	KUNIT_ASSERT_NOT_NULL(test, node);
	node->start = 6 * PAGE_SIZE;
	node->size = PAGE_SIZE;
	node->color = ANE_MM_SCRATCH;
	KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(&ane->mm, node), 0);

	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, page);
	get_page(page);

	regs[ANE_TEST_DART_STREAM_CMD / 4] = 0;
	td->fail_unmap = true;
	ane->scratch[0].iova = node->start;
	ane->scratch[0].node = node;
	ane->scratch[0].page = page;
	ane_dart_release_scratch(ane, ane->scratch, 1);

	KUNIT_EXPECT_TRUE(test, drm_mm_node_allocated(node));
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page)), 2);
	drm_mm_remove_node(node);
	kfree(node);
	put_page(page);
	__free_page(page);

	/* 4. pages > ANE_DART_SCRATCH_MAX must be clamped cleanly without OOB. */
	td->fail_unmap = false;
	td->unmap_calls = 0;
	for (int i = 0; i < ANE_DART_SCRATCH_MAX; i++) {
		ane->scratch[i].iova = (10 + i) * PAGE_SIZE;
		ane->scratch[i].node = NULL;
		ane->scratch[i].host = NULL;
		ane->scratch[i].page = NULL;
	}
	ane_dart_release_scratch(ane, ane->scratch, ANE_DART_SCRATCH_MAX + 5);
	KUNIT_EXPECT_EQ(test, td->unmap_calls, (unsigned int)ANE_DART_SCRATCH_MAX);

	/*
	 * 5. Host-backed short unmap retains the IOVA fail-closed even after
	 * scratch_pages resets to 0; unrelated host BOs remain unaffected.
	 */
	{
		struct drm_mm_node host_bo = {
			.start = 20 * PAGE_SIZE,
			.size = 2 * PAGE_SIZE,
			.color = ANE_MM_BO_UNMAPPED,
		};
		struct drm_mm_node other_bo = {
			.start = 24 * PAGE_SIZE,
			.size = PAGE_SIZE,
			.color = ANE_MM_BO_UNMAPPED,
		};
		struct drm_mm_node *slot_host = NULL;

		KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(&ane->mm, &host_bo), 0);
		KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(&ane->mm, &other_bo), 0);

		page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		KUNIT_ASSERT_NOT_NULL(test, page);
		get_page(page);

		td->fail_unmap = true;
		ane->scratch[0].iova = 20 * PAGE_SIZE;
		ane->scratch[0].node = NULL;
		ane->scratch[0].host = &host_bo;
		ane->scratch[0].page = page;
		ane->scratch_pages = 1;
		ane_dart_release_scratch(ane, ane->scratch, 1);
		KUNIT_EXPECT_NULL(test, ane->scratch[0].host);
		ane->scratch_pages = 0;
		td->fail_unmap = false;

		KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page)), 2);
		KUNIT_EXPECT_TRUE(test, ane_dart_scratch_in(ane, &host_bo));
		KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, &other_bo));
		KUNIT_EXPECT_EQ(test,
				ane_dart_scratch_slot(ane, 20 * PAGE_SIZE,
						      PAGE_SIZE, &slot_host),
				-EBUSY);
		KUNIT_EXPECT_EQ(test,
				ane_dart_scratch_slot(ane, 24 * PAGE_SIZE,
						      PAGE_SIZE, &slot_host),
				0);
		KUNIT_EXPECT_PTR_EQ(test, slot_host, &other_bo);
		put_page(page);
		__free_page(page);

		/*
		 * 5b. Normal host-backed release clears scratch[0].host and
		 * frees the scratch page after DART TLB invalidation succeeds.
		 */
		page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		KUNIT_ASSERT_NOT_NULL(test, page);
		get_page(page);

		regs[ANE_TEST_DART_STREAM_CMD / 4] = 0;
		ane->scratch[0].iova = 24 * PAGE_SIZE;
		ane->scratch[0].node = NULL;
		ane->scratch[0].host = &other_bo;
		ane->scratch[0].page = page;
		ane->scratch_pages = 1;
		ane_dart_release_scratch(ane, ane->scratch, 1);
		KUNIT_EXPECT_NULL(test, ane->scratch[0].host);
		ane->scratch_pages = 0;

		KUNIT_EXPECT_EQ(test, regs[ANE_TEST_DART_STREAM_CMD / 4],
				(u32)ANE_TEST_DART_CMD_INV);
		KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page)), 1);
		KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, &other_bo));
		__free_page(page);

		/*
		 * 6. Host-backed TLB invalidate failure also retains the IOVA
		 * fail-closed across scratch_pages == 0 and clears host.
		 */
		page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		KUNIT_ASSERT_NOT_NULL(test, page);
		get_page(page);

		regs[ANE_TEST_DART_STREAM_CMD / 4] = 0;
		ane->dart_count = 2;
		ane->darts[1].regs = (__force void __iomem *)regs;
		ane->darts[1].sid = 32;
		ane->scratch[0].iova = 24 * PAGE_SIZE;
		ane->scratch[0].node = NULL;
		ane->scratch[0].host = &other_bo;
		ane->scratch[0].page = page;
		ane->scratch_pages = 1;
		ane_dart_release_scratch(ane, ane->scratch, 1);
		KUNIT_EXPECT_NULL(test, ane->scratch[0].host);
		ane->scratch_pages = 0;
		ane->dart_count = 1;

		KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page)), 2);
		KUNIT_EXPECT_TRUE(test, ane_dart_scratch_in(ane, &other_bo));
		KUNIT_EXPECT_EQ(test,
				ane_dart_scratch_slot(ane, 24 * PAGE_SIZE,
						      PAGE_SIZE, &slot_host),
				-EBUSY);
		put_page(page);
		__free_page(page);

		/*
		 * 7. Exceeding ANE_DART_SCRATCH_MAX retained host IOVAs sets
		 * retained_scratch_overflow and fails closed for all ranges.
		 */
		{
			struct drm_mm_node third_bo = {
				.start = 30 * PAGE_SIZE,
				.size = PAGE_SIZE,
				.color = ANE_MM_BO_UNMAPPED,
			};

			KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(&ane->mm, &third_bo), 0);
			KUNIT_EXPECT_FALSE(test, ane_dart_scratch_in(ane, &third_bo));

			td->fail_unmap = true;
			for (int i = 0; i < ANE_DART_SCRATCH_MAX; i++) {
				ane->scratch[i].iova = (40 + i) * PAGE_SIZE;
				ane->scratch[i].node = NULL;
				ane->scratch[i].host = &host_bo;
				ane->scratch[i].page = NULL;
			}
			ane_dart_release_scratch(ane, ane->scratch, ANE_DART_SCRATCH_MAX);
			td->fail_unmap = false;

			KUNIT_EXPECT_TRUE(test, ane->retained_scratch_overflow);
			KUNIT_EXPECT_TRUE(test, ane_dart_scratch_in(ane, &third_bo));
			KUNIT_EXPECT_EQ(test,
					ane_dart_scratch_slot(ane, 30 * PAGE_SIZE,
							      PAGE_SIZE, &slot_host),
					-EBUSY);
			drm_mm_remove_node(&third_bo);
		}

		drm_mm_remove_node(&other_bo);
		drm_mm_remove_node(&host_bo);
	}

	drm_mm_takedown(&ane->mm);
}

static void ane_dart_drain_fault_shift_and_tlb_err_test(struct kunit *test)
{
	struct ane_test_iommu_domain *td;
	struct ane_device *ane;
	u32 *regs;

	ane = ane_test_alloc_dart_dev(test, &td, &regs);

	mutex_lock(&ane->engine_lock);

	/* Invalid shift (0 or > PAGE_SHIFT) must fail before allocating or mapping. */
	ane->shift = 0;
	KUNIT_EXPECT_EQ(test, ane_dart_drain_fault(ane, 4 * PAGE_SIZE), -EINVAL);
	ane->shift = PAGE_SHIFT + 1;
	KUNIT_EXPECT_EQ(test, ane_dart_drain_fault(ane, 4 * PAGE_SIZE), -EINVAL);
	KUNIT_EXPECT_EQ(test, td->map_calls, 0U);
	KUNIT_EXPECT_EQ(test, ane->scratch_pages, 0);

	/* Successful drain maps scratch page and invalidates DART TLB. */
	ane->shift = PAGE_SHIFT;
	regs[ANE_TEST_DART_STREAM_CMD / 4] = 0;
	KUNIT_EXPECT_EQ(test, ane_dart_drain_fault(ane, 4 * PAGE_SIZE), 0);
	KUNIT_EXPECT_EQ(test, ane->scratch_pages, 1);
	KUNIT_EXPECT_EQ(test, regs[ANE_TEST_DART_STREAM_SEL / 4], BIT(3));
	KUNIT_EXPECT_EQ(test, regs[ANE_TEST_DART_STREAM_CMD / 4],
			(u32)ANE_TEST_DART_CMD_INV);
	ane_dart_release_scratch(ane, ane->scratch, ane->scratch_pages);
	ane->scratch_pages = 0;
	KUNIT_EXPECT_TRUE(test, drm_mm_clean(&ane->mm));

	/*
	 * TLB invalidation failure on any DART must fail with -EIO (never 0
	 * and never -ETIMEDOUT, which ane_tm_execute() reserves for hung jobs).
	 */
	ane->dart_count = 2;
	ane->darts[1].regs = (__force void __iomem *)regs;
	ane->darts[1].sid = 32;
	KUNIT_EXPECT_EQ(test, ane_dart_drain_fault(ane, 5 * PAGE_SIZE), -EIO);
	KUNIT_EXPECT_EQ(test, ane->scratch_pages, 1);
	ane->dart_count = 1;
	ane_dart_release_scratch(ane, ane->scratch, ane->scratch_pages);
	ane->scratch_pages = 0;
	KUNIT_EXPECT_TRUE(test, drm_mm_clean(&ane->mm));

	/* iommu_map() -ETIMEDOUT must also map to -EIO and roll back cleanly. */
	td->map_err = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, ane_dart_drain_fault(ane, 6 * PAGE_SIZE), -EIO);
	td->map_err = 0;
	KUNIT_EXPECT_EQ(test, ane->scratch_pages, 0);
	KUNIT_EXPECT_TRUE(test, drm_mm_clean(&ane->mm));

	mutex_unlock(&ane->engine_lock);
	drm_mm_takedown(&ane->mm);
}

static struct ane_bo *ane_test_alloc_bo(struct kunit *test,
					struct ane_device *ane,
					u64 start_page, u32 npages,
					enum ane_mm_owner color, bool mapped,
					struct drm_mm_node **mm_out,
					struct page **guard_pages)
{
	struct ane_bo *bo;
	struct drm_mm_node *mm;
	struct page **pages;
	u32 i;

	bo = kzalloc_obj(*bo);
	KUNIT_ASSERT_NOT_NULL(test, bo);
	mm = kzalloc_obj(*mm);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	pages = kmalloc_array(npages, sizeof(*pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pages);

	for (i = 0; i < npages; i++) {
		pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
		get_page(pages[i]);
		guard_pages[i] = pages[i];
	}

	INIT_LIST_HEAD(&bo->node);
	INIT_LIST_HEAD(&bo->mapped_node);
	drm_gem_private_object_init(&ane->drm, &bo->base,
				    (size_t)npages * PAGE_SIZE);
	bo->base.funcs = &ane_gem_object_funcs;

	mm->start = start_page * PAGE_SIZE;
	mm->size = (u64)npages * PAGE_SIZE;
	mm->color = color;
	KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(&ane->mm, mm), 0);

	bo->mm = mm;
	bo->iova = mm->start;
	bo->npages = npages;
	bo->pages = pages;
	bo->mapped = mapped;
	list_add_tail(&bo->node, &ane->bo_list);
	if (mapped)
		list_add_tail(&bo->mapped_node, &ane->mapped_list);

	*mm_out = mm;
	return bo;
}

/*
 * Retain -> close -> reclaim: when a host-backed scratch release fails (short
 * unmap or DART TLB invalidation error) and the host BO is later closed onto
 * preserved_list, a subsequent recovery's ane_reclaim_preserved() must release
 * the BO's own pages while keeping its drm_mm node reserved so no later BO_INIT
 * can allocate the retained IOVA range. Unrelated preserved BOs still reclaim
 * normally, and ane_mm_release_retained() tears down retained nodes cleanly on
 * driver remove.
 */
static void ane_reclaim_preserved_retains_failed_scratch_test(struct kunit *test)
{
	struct drm_vma_offset_manager vma_mgr;
	struct ane_test_iommu_domain *td;
	struct ane_device *ane;
	struct drm_mm_node *short_mm, *tlb_mm, *wedge_mm, *clean_mm, *scratch_mm;
	struct drm_mm_node *slot_host = NULL;
	struct drm_mm_node probe = {};
	struct ane_bo *short_bo, *tlb_bo, *wedge_bo, *clean_bo;
	struct page *short_pages[2], *tlb_pages[1], *wedge_pages[1], *clean_pages[1];
	struct page *sc_short, *sc_tlb, *sc_wedge, *sc_ded;
	u32 *regs;

	ane = ane_test_alloc_dart_dev(test, &td, &regs);
	INIT_LIST_HEAD(&ane->bo_list);
	INIT_LIST_HEAD(&ane->mapped_list);
	INIT_LIST_HEAD(&ane->preserved_list);
	drm_vma_offset_manager_init(&vma_mgr, 1, 16);
	ane->drm.dev = ane->dev;
	ane->drm.dev_private = ane;
	ane->drm.vma_offset_manager = &vma_mgr;
	mutex_init(&ane->drm.gem_lru_mutex);

	short_bo = ane_test_alloc_bo(test, ane, 20, 2, ANE_MM_BO_UNMAPPED,
				     false, &short_mm, short_pages);
	tlb_bo = ane_test_alloc_bo(test, ane, 24, 1, ANE_MM_BO_UNMAPPED,
				   false, &tlb_mm, tlb_pages);
	wedge_bo = ane_test_alloc_bo(test, ane, 26, 1, ANE_MM_BO_UNMAPPED,
				     false, &wedge_mm, wedge_pages);
	clean_bo = ane_test_alloc_bo(test, ane, 28, 1, ANE_MM_BO_MAPPED,
				     true, &clean_mm, clean_pages);

	/* 1. Short unmap retains host-backed scratch IOVA in short_bo. */
	sc_short = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, sc_short);
	get_page(sc_short);
	td->fail_unmap = true;
	ane->scratch[0].iova = 20 * PAGE_SIZE;
	ane->scratch[0].node = NULL;
	ane->scratch[0].host = short_mm;
	ane->scratch[0].page = sc_short;
	ane->scratch_pages = 1;
	ane_dart_release_scratch(ane, ane->scratch, 1);
	ane->scratch_pages = 0;
	td->fail_unmap = false;
	KUNIT_EXPECT_TRUE(test, ane_dart_scratch_in(ane, short_mm));
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(sc_short)), 2);

	/* Client closes short_bo while not wedged -> preserved_list. */
	ane_gem_object_funcs.free(&short_bo->base);
	KUNIT_EXPECT_EQ(test, short_mm->color, (unsigned long)ANE_MM_PRESERVED);
	KUNIT_EXPECT_FALSE(test, list_empty(&ane->preserved_list));
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(short_pages[0])), 2);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(short_pages[1])), 2);

	/* 2. TLB invalidate failure retains host-backed scratch IOVA in tlb_bo. */
	sc_tlb = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, sc_tlb);
	get_page(sc_tlb);
	ane->dart_count = 2;
	ane->darts[1].regs = (__force void __iomem *)regs;
	ane->darts[1].sid = 32;
	ane->scratch[0].iova = 24 * PAGE_SIZE;
	ane->scratch[0].node = NULL;
	ane->scratch[0].host = tlb_mm;
	ane->scratch[0].page = sc_tlb;
	ane->scratch_pages = 1;
	ane_dart_release_scratch(ane, ane->scratch, 1);
	ane->scratch_pages = 0;
	ane->dart_count = 1;
	KUNIT_EXPECT_TRUE(test, ane_dart_scratch_in(ane, tlb_mm));
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(sc_tlb)), 2);

	/* Client closes tlb_bo while not wedged -> preserved_list. */
	ane_gem_object_funcs.free(&tlb_bo->base);
	KUNIT_EXPECT_EQ(test, tlb_mm->color, (unsigned long)ANE_MM_PRESERVED);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(tlb_pages[0])), 2);

	/* 3. Unrelated mapped BO closed while wedged -> preserved_list. */
	atomic_set(&ane->wedged, 1);
	ane_gem_object_funcs.free(&clean_bo->base);
	KUNIT_EXPECT_EQ(test, clean_mm->color, (unsigned long)ANE_MM_PRESERVED);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(clean_pages[0])), 2);

	/* 4. Dedicated retained scratch node to also cover remove cleanup. */
	scratch_mm = kzalloc_obj(*scratch_mm);
	KUNIT_ASSERT_NOT_NULL(test, scratch_mm);
	scratch_mm->start = 32 * PAGE_SIZE;
	scratch_mm->size = PAGE_SIZE;
	scratch_mm->color = ANE_MM_SCRATCH;
	KUNIT_ASSERT_EQ(test, drm_mm_reserve_node(&ane->mm, scratch_mm), 0);
	sc_ded = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, sc_ded);
	get_page(sc_ded);
	td->fail_unmap = true;
	ane->scratch[0].iova = scratch_mm->start;
	ane->scratch[0].node = scratch_mm;
	ane->scratch[0].host = NULL;
	ane->scratch[0].page = sc_ded;
	ane->scratch_pages = 1;
	ane_dart_release_scratch(ane, ane->scratch, 1);
	ane->scratch_pages = 0;
	td->fail_unmap = false;

	/*
	 * 4b. Active scratch in wedge_bo closed while wedged, then its scratch
	 * release fails TLB invalidation inside ane_reclaim_preserved().
	 */
	sc_wedge = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, sc_wedge);
	get_page(sc_wedge);
	ane->scratch[0].iova = 26 * PAGE_SIZE;
	ane->scratch[0].node = NULL;
	ane->scratch[0].host = wedge_mm;
	ane->scratch[0].page = sc_wedge;
	ane->scratch_pages = 1;
	ane_gem_object_funcs.free(&wedge_bo->base);
	KUNIT_EXPECT_EQ(test, wedge_mm->color, (unsigned long)ANE_MM_PRESERVED);

	/* 5. Later recovery calls ane_reclaim_preserved(). */
	atomic_set(&ane->wedged, 0);
	ane->dart_count = 2;
	ane->darts[1].regs = (__force void __iomem *)regs;
	ane->darts[1].sid = 32;
	td->unmap_calls = 0;
	mutex_lock(&ane->engine_lock);
	ane_reclaim_preserved(ane);
	ane->dart_count = 1;

	KUNIT_EXPECT_TRUE(test, list_empty(&ane->preserved_list));
	KUNIT_EXPECT_EQ(test, ane->scratch_pages, 0);
	KUNIT_EXPECT_NULL(test, ane->scratch[0].host);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(sc_wedge)), 2);
	KUNIT_EXPECT_EQ(test, td->unmap_calls, 2U);

	/* All four BOs released their own backing pages. */
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(short_pages[0])), 1);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(short_pages[1])), 1);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(tlb_pages[0])), 1);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(wedge_pages[0])), 1);
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(clean_pages[0])), 1);

	/* Unrelated clean_bo range is returned to drm_mm. */
	probe.start = 28 * PAGE_SIZE;
	probe.size = PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, drm_mm_reserve_node(&ane->mm, &probe), 0);
	drm_mm_remove_node(&probe);

	/* Retained host-backed ranges stay reserved in drm_mm. */
	KUNIT_EXPECT_TRUE(test, drm_mm_node_allocated(short_mm));
	KUNIT_EXPECT_EQ(test, short_mm->color, (unsigned long)ANE_MM_PRESERVED);
	probe.start = 20 * PAGE_SIZE;
	probe.size = PAGE_SIZE;
	KUNIT_EXPECT_NE(test, drm_mm_reserve_node(&ane->mm, &probe), 0);
	probe.start = 21 * PAGE_SIZE;
	probe.size = PAGE_SIZE;
	KUNIT_EXPECT_NE(test, drm_mm_reserve_node(&ane->mm, &probe), 0);

	KUNIT_EXPECT_TRUE(test, drm_mm_node_allocated(tlb_mm));
	KUNIT_EXPECT_EQ(test, tlb_mm->color, (unsigned long)ANE_MM_PRESERVED);
	probe.start = 24 * PAGE_SIZE;
	probe.size = PAGE_SIZE;
	KUNIT_EXPECT_NE(test, drm_mm_reserve_node(&ane->mm, &probe), 0);

	KUNIT_EXPECT_TRUE(test, drm_mm_node_allocated(wedge_mm));
	KUNIT_EXPECT_EQ(test, wedge_mm->color, (unsigned long)ANE_MM_PRESERVED);
	probe.start = 26 * PAGE_SIZE;
	probe.size = PAGE_SIZE;
	KUNIT_EXPECT_NE(test, drm_mm_reserve_node(&ane->mm, &probe), 0);

	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 20 * PAGE_SIZE,
						    PAGE_SIZE, &slot_host),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 24 * PAGE_SIZE,
						    PAGE_SIZE, &slot_host),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, ane_dart_scratch_slot(ane, 26 * PAGE_SIZE,
						    PAGE_SIZE, &slot_host),
			-EBUSY);

	/* 6. Driver remove releases retained drm_mm nodes cleanly before takedown. */
	ane_mm_release_retained(ane);
	mutex_unlock(&ane->engine_lock);
	KUNIT_EXPECT_TRUE(test, drm_mm_clean(&ane->mm));
	drm_mm_takedown(&ane->mm);
	drm_vma_offset_manager_destroy(&vma_mgr);

	__free_page(short_pages[0]);
	__free_page(short_pages[1]);
	__free_page(tlb_pages[0]);
	__free_page(wedge_pages[0]);
	__free_page(clean_pages[0]);
	put_page(sc_short);
	__free_page(sc_short);
	put_page(sc_tlb);
	__free_page(sc_tlb);
	put_page(sc_wedge);
	__free_page(sc_wedge);
	put_page(sc_ded);
	__free_page(sc_ded);
}

static struct kunit_case ane_bo_test_cases[] = {
	KUNIT_CASE(ane_bo_stays_mapped_test),
	KUNIT_CASE(ane_bo_iova_size_test),
	KUNIT_CASE_PARAM(ane_bo_check_size_test, ane_bo_size_gen_params),
	KUNIT_CASE(ane_dart_scratch_page_zeroed_test),
	KUNIT_CASE(ane_dart_scratch_slot_test),
	KUNIT_CASE(ane_dart_scratch_in_test),
	KUNIT_CASE(ane_dart_scratch_slot_bounds_test),
	KUNIT_CASE(ane_dart_scratch_in_bounds_test),
	KUNIT_CASE(ane_dart_release_scratch_tlb_and_fail_closed_test),
	KUNIT_CASE(ane_dart_drain_fault_shift_and_tlb_err_test),
	KUNIT_CASE(ane_reclaim_preserved_retains_failed_scratch_test),
	KUNIT_CASE(ane_release_preserved_pages_test),
	KUNIT_CASE(ane_gem_mmap_wiring_test),
	KUNIT_CASE(ane_gem_mmap_subpage_enxio_refcount_test),
	KUNIT_CASE(ane_gem_mmap_error_refcount_test),
	KUNIT_CASE(ane_gem_mmap_success_and_munmap_test),
	{}
};

static struct kunit_suite ane_bo_test_suite = {
	.name = "ane-bo",
	.test_cases = ane_bo_test_cases,
};

kunit_test_suites(&ane_submit_test_suite, &ane_recovery_test_suite,
		  &ane_bo_test_suite);

MODULE_DESCRIPTION("KUnit tests for the Apple Neural Engine SUBMIT checks");
MODULE_LICENSE("Dual MIT/GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
