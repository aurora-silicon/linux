// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/test.h>
#include <linux/err.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/vmalloc.h>

#include "ane_fw_pages.h"

/* The largest block the rest fills, never above the last one that worked. */
static void ane_pages_order_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, ane_fw_pages_order(13, 7, 0), 3U);
	KUNIT_EXPECT_EQ(test, ane_fw_pages_order(5, 7, 0), 2U);
	KUNIT_EXPECT_EQ(test, ane_fw_pages_order(1, 7, 0), 0U);
	KUNIT_EXPECT_EQ(test, ane_fw_pages_order(4096, 7, 0), 7U);
	/* After a failure at order 3, a 13-page rest takes order 2 blocks. */
	KUNIT_EXPECT_EQ(test, ane_fw_pages_order(13, 2, 0), 2U);
	/* Never below the DART granule. */
	KUNIT_EXPECT_EQ(test, ane_fw_pages_order(4, 7, 2), 2U);
	KUNIT_EXPECT_EQ(test, ane_fw_pages_order(12, 1, 2), 2U);
}

/*
 * Every DART granule is physically contiguous and aligned, every page is an
 * order-0 page with its own reference, and the memory is zeroed.
 */
static void ane_pages_check(struct kunit *test, struct page **pages, size_t size,
			    unsigned int min_order)
{
	unsigned long block = 1UL << min_order, count = size >> PAGE_SHIFT;

	for (unsigned long i = 0; i < count; i++) {
		unsigned long first = page_to_pfn(pages[round_down(i, block)]);

		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
		KUNIT_EXPECT_TRUE(test, IS_ALIGNED(first, block));
		KUNIT_EXPECT_EQ(test, page_to_pfn(pages[i]), first + i % block);
		KUNIT_EXPECT_FALSE(test, PageCompound(pages[i]));
		KUNIT_EXPECT_EQ(test, page_count(pages[i]), 1);
		KUNIT_EXPECT_TRUE(test, mem_is_zero(page_address(pages[i]), PAGE_SIZE));
	}
}

/* A size that is no power of two takes blocks of several orders. */
static void ane_pages_mixed_test(struct kunit *test)
{
	unsigned int min_order = get_order(SZ_16K);
	size_t size = 13 * SZ_16K;
	struct page **pages;
	u8 *cpu;

	pages = ane_fw_pages_alloc(size, min_order, get_order(SZ_2M),
				   GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	ane_pages_check(test, pages, size, min_order);
	/* The CPU alias the backend makes: one contiguous view of every page. */
	cpu = vmap(pages, size >> PAGE_SHIFT, VM_MAP, PAGE_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cpu);
	for (unsigned long i = 0; i < size >> PAGE_SHIFT; i++)
		cpu[i * PAGE_SIZE + 7] = i + 1;
	for (unsigned long i = 0; i < size >> PAGE_SHIFT; i++) {
		KUNIT_EXPECT_EQ(test, ((u8 *)page_address(pages[i]))[7], (u8)(i + 1));
		KUNIT_EXPECT_PTR_EQ(test, vmalloc_to_page(cpu + i * PAGE_SIZE), pages[i]);
	}
	vunmap(cpu);
	ane_fw_pages_free(pages, size);
}

/* The minimum block order follows the IOMMU domain's smallest page size. */
static void ane_pages_granule_test(struct kunit *test)
{
	struct page **pages;
	int min_order;

	KUNIT_EXPECT_EQ(test, ane_fw_pages_granule_order(0), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_pages_granule_order(SZ_4K), get_order(SZ_4K));
	KUNIT_EXPECT_EQ(test, ane_fw_pages_granule_order(SZ_16K), get_order(SZ_16K));
	KUNIT_EXPECT_EQ(test, ane_fw_pages_granule_order(SZ_64K), get_order(SZ_64K));
	KUNIT_EXPECT_EQ(test, ane_fw_pages_granule_order(SZ_16K | SZ_2M), get_order(SZ_16K));
	KUNIT_EXPECT_EQ(test, ane_fw_pages_granule_order(SZ_4K | SZ_16K), get_order(SZ_4K));

	min_order = ane_fw_pages_granule_order(SZ_64K | SZ_2M);
	KUNIT_ASSERT_GE(test, min_order, 0);
	/* The helper enforces zeroing even when __GFP_ZERO is omitted. */
	pages = ane_fw_pages_alloc(3 * SZ_64K, min_order, get_order(SZ_2M),
				   GFP_KERNEL_ACCOUNT);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	ane_pages_check(test, pages, 3 * SZ_64K, min_order);
	ane_fw_pages_free(pages, 3 * SZ_64K);
}

/* A larger buffer, as a program region: granule blocks at the very least. */
static void ane_pages_large_test(struct kunit *test)
{
	unsigned int min_order = get_order(SZ_16K);
	size_t size = SZ_8M + 3 * SZ_16K;
	struct page **pages;

	pages = ane_fw_pages_alloc(size, min_order, get_order(SZ_2M),
				   GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	ane_pages_check(test, pages, size, min_order);
	ane_fw_pages_free(pages, size);
}

/* Orders out of the allocator's range are clamped, not tried (or warned about). */
static void ane_pages_clamp_test(struct kunit *test)
{
	unsigned int min_order = get_order(SZ_16K);
	struct page **pages;

	pages = ane_fw_pages_alloc(2 * SZ_16K, min_order, MAX_PAGE_ORDER + 4,
				   GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	ane_pages_check(test, pages, 2 * SZ_16K, min_order);
	ane_fw_pages_free(pages, 2 * SZ_16K);
	/* A maximum below the granule still allocates granules. */
	pages = ane_fw_pages_alloc(3 * SZ_16K, min_order, 0,
				   GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	ane_pages_check(test, pages, 3 * SZ_16K, min_order);
	ane_fw_pages_free(pages, 3 * SZ_16K);
}

static void ane_pages_invalid_test(struct kunit *test)
{
	unsigned int min_order = get_order(SZ_16K);

	KUNIT_EXPECT_EQ(test, PTR_ERR(ane_fw_pages_alloc(0, min_order, 7, GFP_KERNEL)),
			-EINVAL);
	/* Only whole DART granules. */
	KUNIT_EXPECT_EQ(test, PTR_ERR(ane_fw_pages_alloc(5 * PAGE_SIZE, 2, 7, GFP_KERNEL)),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, PTR_ERR(ane_fw_pages_alloc(SZ_16K, MAX_PAGE_ORDER + 1,
							 MAX_PAGE_ORDER + 1, GFP_KERNEL)),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, PTR_ERR(ane_fw_pages_alloc(SZ_16K, min_order, min_order,
							 GFP_KERNEL | __GFP_COMP)),
			-EINVAL);
	/* Freeing nothing is fine. */
	ane_fw_pages_free(NULL, SZ_16K);
}

/* Accounted requests that exceed available headroom fail before allocating. */
static void ane_pages_headroom_test(struct kunit *test)
{
	unsigned int min_order = get_order(SZ_16K);
	size_t too_big = ALIGN((size_t)(totalram_pages() << PAGE_SHIFT), SZ_16K);

	KUNIT_EXPECT_EQ(test, PTR_ERR(ane_fw_pages_alloc(too_big, min_order,
							 get_order(SZ_2M),
							 GFP_KERNEL_ACCOUNT)),
			-ENOMEM);
}

static void ane_window_fini(void *w)
{
	ane_fw_window_fini(w);
}

static struct ane_fw_window *ane_window_create(struct kunit *test, u64 start, u64 size)
{
	struct ane_fw_window *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);
	ane_fw_window_init(w, start, size);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ane_window_fini, w), 0);
	return w;
}

/*
 * A range given back is not used again before ANE_FW_WINDOW_HOLD bytes were
 * given back after it, and then the oldest comes first.
 */
static void ane_window_hold_test(struct kunit *test)
{
	const u64 start = SZ_1G, step = SZ_128M;
	struct ane_fw_window *w = ane_window_create(test, start, 4ULL * SZ_1G);
	struct drm_mm_node *node = kunit_kzalloc(test, sizeof(*node), GFP_KERNEL);
	unsigned int i, round = ANE_FW_WINDOW_HOLD / step + 1;

	KUNIT_ASSERT_NOT_NULL(test, node);
	for (i = 0; i < 3 * round; i++) {
		KUNIT_ASSERT_EQ(test, ane_fw_window_insert(w, node, step), 0);
		KUNIT_EXPECT_EQ(test, node->start, start + (i % round) * step);
		ane_fw_window_give_back(w, node);
		KUNIT_EXPECT_FALSE(test, drm_mm_node_allocated(node));
	}
}

/* Held ranges are used when nothing else fits, and no more than needed. */
static void ane_window_full_test(struct kunit *test)
{
	struct ane_fw_window *w = ane_window_create(test, 0, SZ_1M);
	struct drm_mm_node *node = kunit_kcalloc(test, 4, sizeof(*node), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, node);
	for (i = 0; i < 4; i++)
		KUNIT_ASSERT_EQ(test, ane_fw_window_insert(w, &node[i], SZ_256K), 0);
	KUNIT_EXPECT_EQ(test, ane_fw_window_insert(w, &(struct drm_mm_node) {}, SZ_16K), -ENOSPC);
	ane_fw_window_give_back(w, &node[2]);
	ane_fw_window_give_back(w, &node[1]);
	KUNIT_ASSERT_EQ(test, ane_fw_window_insert(w, &node[2], SZ_256K), 0);
	KUNIT_EXPECT_EQ(test, node[2].start, SZ_512K);
	KUNIT_EXPECT_EQ(test, w->held_bytes, SZ_256K);
	KUNIT_EXPECT_EQ(test, ane_fw_window_insert(w, &node[1], SZ_512K), -ENOSPC);
	KUNIT_EXPECT_EQ(test, w->held_bytes, 0);
	drm_mm_remove_node(&node[0]);
	drm_mm_remove_node(&node[2]);
	drm_mm_remove_node(&node[3]);
}

/*
 * Small programs that stay loaded, with a large one loaded and closed after
 * each, leave room for a larger one.
 */
static void ane_window_long_lived_test(struct kunit *test)
{
	struct ane_fw_window *w = ane_window_create(test, 0, 4ULL * SZ_1G);
	struct drm_mm_node *kept, *node;
	unsigned int i, count = 100;

	kept = kunit_kcalloc(test, count, sizeof(*kept), GFP_KERNEL);
	node = kunit_kzalloc(test, sizeof(*node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, kept);
	KUNIT_ASSERT_NOT_NULL(test, node);
	for (i = 0; i < count; i++) {
		KUNIT_ASSERT_EQ(test, ane_fw_window_insert(w, &kept[i], SZ_2M), 0);
		KUNIT_ASSERT_EQ(test, ane_fw_window_insert(w, node, 140 * SZ_1M), 0);
		ane_fw_window_give_back(w, node);
	}
	KUNIT_EXPECT_EQ(test, ane_fw_window_insert(w, node, 250 * SZ_1M), 0);
	if (drm_mm_node_allocated(node))
		drm_mm_remove_node(node);
	for (i = 0; i < count; i++)
		drm_mm_remove_node(&kept[i]);
}

static struct kunit_case ane_pages_cases[] = {
	KUNIT_CASE(ane_pages_order_test),
	KUNIT_CASE(ane_pages_granule_test),
	KUNIT_CASE(ane_pages_mixed_test),
	KUNIT_CASE(ane_pages_large_test),
	KUNIT_CASE(ane_pages_clamp_test),
	KUNIT_CASE(ane_pages_invalid_test),
	KUNIT_CASE(ane_pages_headroom_test),
	KUNIT_CASE(ane_window_hold_test),
	KUNIT_CASE(ane_window_full_test),
	KUNIT_CASE(ane_window_long_lived_test),
	{}
};

static struct kunit_suite ane_pages_suite = {
	.name = "ane-fw-pages",
	.test_cases = ane_pages_cases,
};

kunit_test_suite(ane_pages_suite);

MODULE_DESCRIPTION("KUnit tests for the ANE discontiguous page backing");
MODULE_LICENSE("Dual MIT/GPL");
