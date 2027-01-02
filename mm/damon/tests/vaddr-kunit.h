/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Data Access Monitor Unit Tests
 */

#ifdef CONFIG_DAMON_VADDR_KUNIT_TEST

#ifndef _DAMON_VADDR_TEST_H
#define _DAMON_VADDR_TEST_H

#include <kunit/test.h>
#ifdef CONFIG_MM_SUBPAGE
#include <linux/kthread.h>
#include <linux/migrate.h>
#include <linux/pgalloc.h>
#endif

static int __link_vmas(struct maple_tree *mt, struct vm_area_struct *vmas,
			ssize_t nr_vmas)
{
	int i, ret = -ENOMEM;
	MA_STATE(mas, mt, 0, 0);

	if (!nr_vmas)
		return 0;

	mas_lock(&mas);
	for (i = 0; i < nr_vmas; i++) {
		mas_set_range(&mas, vmas[i].vm_start, vmas[i].vm_end - 1);
		if (mas_store_gfp(&mas, &vmas[i], GFP_KERNEL))
			goto failed;
	}

	ret = 0;
failed:
	mas_unlock(&mas);
	return ret;
}

/*
 * Test __damon_va_three_regions() function
 *
 * In case of virtual memory address spaces monitoring, DAMON converts the
 * complex and dynamic memory mappings of each target task to three
 * discontiguous regions which cover every mapped areas.  However, the three
 * regions should not include the two biggest unmapped areas in the original
 * mapping, because the two biggest areas are normally the areas between 1)
 * heap and the mmap()-ed regions, and 2) the mmap()-ed regions and stack.
 * Because these two unmapped areas are very huge but obviously never accessed,
 * covering the region is just a waste.
 *
 * '__damon_va_three_regions() receives an address space of a process.  It
 * first identifies the start of mappings, end of mappings, and the two biggest
 * unmapped areas.  After that, based on the information, it constructs the
 * three regions and returns.  For more detail, refer to the comment of
 * 'damon_init_regions_of()' function definition in 'mm/damon.c' file.
 *
 * For example, suppose virtual address ranges of 10-20, 20-25, 200-210,
 * 210-220, 300-305, and 307-330 (Other comments represent this mappings in
 * more short form: 10-20-25, 200-210-220, 300-305, 307-330) of a process are
 * mapped.  To cover every mappings, the three regions should start with 10,
 * and end with 305.  The process also has three unmapped areas, 25-200,
 * 220-300, and 305-307.  Among those, 25-200 and 220-300 are the biggest two
 * unmapped areas, and thus it should be converted to three regions of 10-25,
 * 200-220, and 300-330.
 */
static void damon_test_three_regions_in_vmas(struct kunit *test)
{
	static struct mm_struct mm;
	struct damon_addr_range regions[3] = {0};
	/* 10-20-25, 200-210-220, 300-305, 307-330 */
	static struct vm_area_struct vmas[] = {
		(struct vm_area_struct) {.vm_start = 10, .vm_end = 20},
		(struct vm_area_struct) {.vm_start = 20, .vm_end = 25},
		(struct vm_area_struct) {.vm_start = 200, .vm_end = 210},
		(struct vm_area_struct) {.vm_start = 210, .vm_end = 220},
		(struct vm_area_struct) {.vm_start = 300, .vm_end = 305},
		(struct vm_area_struct) {.vm_start = 307, .vm_end = 330},
	};

	mt_init_flags(&mm.mm_mt, MT_FLAGS_ALLOC_RANGE | MT_FLAGS_USE_RCU);
	if (__link_vmas(&mm.mm_mt, vmas, ARRAY_SIZE(vmas)))
		kunit_skip(test, "Failed to create VMA tree");

	__damon_va_three_regions(&mm, regions);

	KUNIT_EXPECT_EQ(test, 10ul, regions[0].start);
	KUNIT_EXPECT_EQ(test, 25ul, regions[0].end);
	KUNIT_EXPECT_EQ(test, 200ul, regions[1].start);
	KUNIT_EXPECT_EQ(test, 220ul, regions[1].end);
	KUNIT_EXPECT_EQ(test, 300ul, regions[2].start);
	KUNIT_EXPECT_EQ(test, 330ul, regions[2].end);
}

static struct damon_region *__nth_region_of(struct damon_target *t, int idx)
{
	struct damon_region *r;
	unsigned int i = 0;

	damon_for_each_region(r, t) {
		if (i++ == idx)
			return r;
	}

	return NULL;
}

/*
 * Test 'damon_set_regions()'
 *
 * test			kunit object
 * regions		an array containing start/end addresses of current
 *			monitoring target regions
 * nr_regions		the number of the addresses in 'regions'
 * three_regions	The three regions that need to be applied now
 * expected		start/end addresses of monitoring target regions that
 *			'three_regions' are applied
 * nr_expected		the number of addresses in 'expected'
 *
 * The memory mapping of the target processes changes dynamically.  To follow
 * the change, DAMON periodically reads the mappings, simplifies it to the
 * three regions, and updates the monitoring target regions to fit in the three
 * regions.  The update of current target regions is the role of
 * 'damon_set_regions()'.
 *
 * This test passes the given target regions and the new three regions that
 * need to be applied to the function and check whether it updates the regions
 * as expected.
 */
static void damon_do_test_apply_three_regions(struct kunit *test,
				unsigned long *regions, int nr_regions,
				struct damon_addr_range *three_regions,
				unsigned long *expected, int nr_expected)
{
	struct damon_target *t;
	struct damon_addr_range *ranges;
	struct damon_region *r;
	int i;

	t = damon_new_target();
	if (!t)
		kunit_skip(test, "target alloc fail");

	ranges = kmalloc_objs(*ranges, nr_regions / 2);
	if (!ranges) {
		damon_destroy_target(t, NULL);
		kunit_skip(test, "ranges alloc fail");
	}
	for (i = 0; i < nr_regions / 2; i++) {
		ranges[i].start = regions[i * 2];
		ranges[i].end = regions[i * 2 + 1];
	}
	if (damon_set_regions(t, ranges, nr_regions / 2,
				DAMON_MIN_REGION_SZ)) {
		kfree(ranges);
		damon_destroy_target(t, NULL);
		kunit_skip(test, "damon_set_regions() fail");
	}
	kfree(ranges);

	if (damon_set_regions(t, three_regions, 3, DAMON_MIN_REGION_SZ)) {
		damon_destroy_target(t, NULL);
		kunit_skip(test, "second damon_set_regions() fail");
	}

	KUNIT_EXPECT_EQ(test, damon_nr_regions(t), nr_expected / 2);
	if (damon_nr_regions(t) != nr_expected / 2)
		goto out;

	for (i = 0; i < nr_expected / 2; i++) {
		r = __nth_region_of(t, i);
		KUNIT_EXPECT_EQ(test, r->ar.start, expected[i * 2]);
		KUNIT_EXPECT_EQ(test, r->ar.end, expected[i * 2 + 1]);
	}

out:
	damon_destroy_target(t, NULL);
}

/*
 * This function test most common case where the three big regions are only
 * slightly changed.  Target regions should adjust their boundary (10-20-30,
 * 50-55, 70-80, 90-100) to fit with the new big regions or remove target
 * regions (57-79) that now out of the three regions.
 */
static void damon_test_apply_three_regions1(struct kunit *test)
{
	/* 10-20-30, 50-55-57-59, 70-80-90-100 */
	unsigned long regions[] = {10, 20, 20, 30, 50, 55, 55, 57, 57, 59,
				70, 80, 80, 90, 90, 100};
	/* 5-27, 45-55, 73-104 */
	struct damon_addr_range new_three_regions[3] = {
		(struct damon_addr_range){.start = 5, .end = 27},
		(struct damon_addr_range){.start = 45, .end = 55},
		(struct damon_addr_range){.start = 73, .end = 104} };
	/* 5-20-27, 45-55, 73-80-90-104 */
	unsigned long expected[] = {5, 20, 20, 27, 45, 55,
				73, 80, 80, 90, 90, 104};

	damon_do_test_apply_three_regions(test, regions, ARRAY_SIZE(regions),
			new_three_regions, expected, ARRAY_SIZE(expected));
}

/*
 * Test slightly bigger change.  Similar to above, but the second big region
 * now require two target regions (50-55, 57-59) to be removed.
 */
static void damon_test_apply_three_regions2(struct kunit *test)
{
	/* 10-20-30, 50-55-57-59, 70-80-90-100 */
	unsigned long regions[] = {10, 20, 20, 30, 50, 55, 55, 57, 57, 59,
				70, 80, 80, 90, 90, 100};
	/* 5-27, 56-57, 65-104 */
	struct damon_addr_range new_three_regions[3] = {
		(struct damon_addr_range){.start = 5, .end = 27},
		(struct damon_addr_range){.start = 56, .end = 57},
		(struct damon_addr_range){.start = 65, .end = 104} };
	/* 5-20-27, 56-57, 65-80-90-104 */
	unsigned long expected[] = {5, 20, 20, 27, 56, 57,
				65, 80, 80, 90, 90, 104};

	damon_do_test_apply_three_regions(test, regions, ARRAY_SIZE(regions),
			new_three_regions, expected, ARRAY_SIZE(expected));
}

/*
 * Test a big change.  The second big region has totally freed and mapped to
 * different area (50-59 -> 61-63).  The target regions which were in the old
 * second big region (50-55-57-59) should be removed and new target region
 * covering the second big region (61-63) should be created.
 */
static void damon_test_apply_three_regions3(struct kunit *test)
{
	/* 10-20-30, 50-55-57-59, 70-80-90-100 */
	unsigned long regions[] = {10, 20, 20, 30, 50, 55, 55, 57, 57, 59,
				70, 80, 80, 90, 90, 100};
	/* 5-27, 61-63, 65-104 */
	struct damon_addr_range new_three_regions[3] = {
		(struct damon_addr_range){.start = 5, .end = 27},
		(struct damon_addr_range){.start = 61, .end = 63},
		(struct damon_addr_range){.start = 65, .end = 104} };
	/* 5-20-27, 61-63, 65-80-90-104 */
	unsigned long expected[] = {5, 20, 20, 27, 61, 63,
				65, 80, 80, 90, 90, 104};

	damon_do_test_apply_three_regions(test, regions, ARRAY_SIZE(regions),
			new_three_regions, expected, ARRAY_SIZE(expected));
}

/*
 * Test another big change.  Both of the second and third big regions (50-59
 * and 70-100) has totally freed and mapped to different area (30-32 and
 * 65-68).  The target regions which were in the old second and third big
 * regions should now be removed and new target regions covering the new second
 * and third big regions should be created.
 */
static void damon_test_apply_three_regions4(struct kunit *test)
{
	/* 10-20-30, 50-55-57-59, 70-80-90-100 */
	unsigned long regions[] = {10, 20, 20, 30, 50, 55, 55, 57, 57, 59,
				70, 80, 80, 90, 90, 100};
	/* 5-7, 30-32, 65-68 */
	struct damon_addr_range new_three_regions[3] = {
		(struct damon_addr_range){.start = 5, .end = 7},
		(struct damon_addr_range){.start = 30, .end = 32},
		(struct damon_addr_range){.start = 65, .end = 68} };
	/* expect 5-7, 30-32, 65-68 */
	unsigned long expected[] = {5, 7, 30, 32, 65, 68};

	damon_do_test_apply_three_regions(test, regions, ARRAY_SIZE(regions),
			new_three_regions, expected, ARRAY_SIZE(expected));
}

#ifdef CONFIG_MM_SUBPAGE

#define DAMON_TEST_VA		0x10000000UL

static void damon_test_mm_free(void *arg)
{
	mmput(arg);
}

static int damon_test_select_granule(struct mm_struct *mm, unsigned int shift)
{
	pgd_t *native_pgd = mm->pgd;
	pgd_t *new_pgd;
	unsigned long flag = shift == 12 ? MMCF_USER_4K :
			     shift == 14 ? MMCF_USER_16K : MMCF_USER_64K;

	mm->context.flags |= flag;
	new_pgd = pgd_alloc(mm);
	mm->context.flags &= ~flag;
	if (!new_pgd)
		return -ENOMEM;
	pgd_free(mm, native_pgd);
	mm->pgd = new_pgd;
	mm->context.flags |= flag;
	return 0;
}

static struct mm_struct *damon_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, damon_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && damon_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *damon_test_vma(struct mm_struct *mm,
					     unsigned long base,
					     unsigned long len)
{
	vm_flags_t flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct vm_area_struct *vma;
	int ret;

	vma = vm_area_alloc(mm);
	if (!vma)
		return NULL;
	vma_set_anonymous(vma);
	vma->vm_start = base;
	vma->vm_end = base + len;
	vm_flags_init(vma, flags);
	vma->vm_page_prot = vm_get_page_prot(flags);
	mmap_write_lock(mm);
	ret = insert_vm_struct(mm, vma);
	mmap_write_unlock(mm);
	if (ret) {
		vm_area_free(vma);
		return NULL;
	}
	return vma;
}

static bool damon_test_fault(struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	vm_fault_t fault;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE,
				NULL);
	mmap_read_unlock(mm);
	return !(fault & (VM_FAULT_ERROR | VM_FAULT_RETRY));
}

static unsigned long damon_test_walk_stat(struct kunit *test,
					  struct mm_struct *mm,
					  unsigned long start,
					  unsigned long end)
{
	struct damos *scheme;
	struct damos_va_stat_private priv;
	struct mm_walk_ops walk_ops = {
		.pmd_entry = damos_va_stat_pmd_entry,
	};
	unsigned long sz = 0;

	scheme = kunit_kzalloc(test, sizeof(*scheme), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, scheme);
	scheme->core_filters_allowed = true;

	priv.scheme = scheme;
	priv.sz_filter_passed = &sz;
	damon_va_walk_page_range(mm, start, end, &walk_ops, &priv);
	return sz;
}

static void damon_test_stat_non_native_granule(struct kunit *test)
{
	struct mm_struct *mm4k, *mm64k;
	struct vm_area_struct *vma4k, *vma64k;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm4k = damon_test_mm(test, 12);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm4k);
	vma4k = damon_test_vma(mm4k, DAMON_TEST_VA, 2 * PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma4k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma4k, DAMON_TEST_VA));
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma4k, DAMON_TEST_VA + PAGE_SIZE));

	KUNIT_EXPECT_EQ(test,
			damon_test_walk_stat(test, mm4k, DAMON_TEST_VA,
					     DAMON_TEST_VA + 2 * PAGE_SIZE),
			2UL * PAGE_SIZE);

	mm64k = damon_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm64k);
	vma64k = damon_test_vma(mm64k, DAMON_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma64k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma64k, DAMON_TEST_VA));
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma64k, DAMON_TEST_VA + SZ_64K));

	KUNIT_EXPECT_EQ(test,
			damon_test_walk_stat(test, mm64k, DAMON_TEST_VA,
					     DAMON_TEST_VA + 2 * SZ_64K),
			2UL * SZ_64K);

	/* Unaligned DAMON sub-region straddling both 64K leaves. */
	KUNIT_EXPECT_EQ(test,
			damon_test_walk_stat(test, mm64k,
					     DAMON_TEST_VA + PAGE_SIZE,
					     DAMON_TEST_VA + SZ_64K + PAGE_SIZE),
			2UL * SZ_64K);
}

static void damon_test_putback_list(void *arg)
{
	putback_movable_pages(arg);
}

static void damon_test_migrate_non_native_granule(struct kunit *test)
{
	struct mm_struct *mm4k, *mm64k;
	struct vm_area_struct *vma4k, *vma64k;
	struct damos *scheme;
	struct list_head *list4k, *list64k;
	struct damos_va_migrate_private priv;
	struct mm_walk_ops walk_ops = {
		.pmd_entry = damos_va_migrate_pmd_entry,
	};
	struct folio *folio;
	unsigned int count;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");
	if (!IS_ENABLED(CONFIG_MIGRATION))
		kunit_skip(test, "requires CONFIG_MIGRATION");

	scheme = kunit_kzalloc(test, sizeof(*scheme), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, scheme);
	scheme->core_filters_allowed = true;

	mm4k = damon_test_mm(test, 12);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm4k);
	vma4k = damon_test_vma(mm4k, DAMON_TEST_VA, 2 * PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma4k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma4k, DAMON_TEST_VA));
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma4k, DAMON_TEST_VA + PAGE_SIZE));
	lru_add_drain_all();

	list4k = kunit_kzalloc(test, sizeof(*list4k), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, list4k);
	INIT_LIST_HEAD(list4k);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							damon_test_putback_list,
							list4k), 0);
	priv.scheme = scheme;
	priv.migration_lists = list4k;
	damon_va_walk_page_range(mm4k, DAMON_TEST_VA,
				 DAMON_TEST_VA + 2 * PAGE_SIZE, &walk_ops, &priv);
	count = 0;
	list_for_each_entry(folio, list4k, lru)
		count++;
	KUNIT_EXPECT_EQ(test, count, 2U);

	mm64k = damon_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm64k);
	vma64k = damon_test_vma(mm64k, DAMON_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma64k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma64k, DAMON_TEST_VA));
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma64k, DAMON_TEST_VA + SZ_64K));
	lru_add_drain_all();

	list64k = kunit_kzalloc(test, sizeof(*list64k), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, list64k);
	INIT_LIST_HEAD(list64k);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							damon_test_putback_list,
							list64k), 0);
	priv.scheme = scheme;
	priv.migration_lists = list64k;
	damon_va_walk_page_range(mm64k, DAMON_TEST_VA,
				 DAMON_TEST_VA + 2 * SZ_64K, &walk_ops, &priv);
	count = 0;
	list_for_each_entry(folio, list64k, lru)
		count++;
	KUNIT_EXPECT_EQ(test, count, 2U);
}

#ifdef CONFIG_MMU_NOTIFIER
struct damon_test_mn {
	struct mmu_notifier mn;
	struct mm_struct *mm;
	unsigned long start;
	unsigned long end;
	unsigned int calls;
};

static bool damon_test_mn_clear_young(struct mmu_notifier *mn,
				      struct mm_struct *mm,
				      unsigned long start, unsigned long end)
{
	struct damon_test_mn *tmn = container_of(mn, struct damon_test_mn, mn);

	tmn->start = start;
	tmn->end = end;
	tmn->calls++;
	return false;
}

static const struct mmu_notifier_ops damon_test_mn_ops = {
	.clear_young = damon_test_mn_clear_young,
};

static void damon_test_mn_unregister(void *arg)
{
	struct damon_test_mn *tmn = arg;

	mmu_notifier_unregister(&tmn->mn, tmn->mm);
}
#endif

static void damon_test_mkold_non_native_granule(struct kunit *test)
{
	struct mm_struct *mm4k, *mm64k;
	struct vm_area_struct *vma4k, *vma64k;
#ifdef CONFIG_MMU_NOTIFIER
	struct damon_test_mn *tmn4k, *tmn64k;
#endif

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm4k = damon_test_mm(test, 12);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm4k);
	vma4k = damon_test_vma(mm4k, DAMON_TEST_VA, PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma4k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma4k, DAMON_TEST_VA + SZ_4K));
	lru_add_drain_all();

#ifdef CONFIG_MMU_NOTIFIER
	tmn4k = kunit_kzalloc(test, sizeof(*tmn4k), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tmn4k);
	tmn4k->mn.ops = &damon_test_mn_ops;
	tmn4k->mm = mm4k;
	KUNIT_ASSERT_EQ(test, mmu_notifier_register(&tmn4k->mn, mm4k), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							damon_test_mn_unregister,
							tmn4k), 0);
#endif
	damon_va_mkold(mm4k, DAMON_TEST_VA + SZ_4K);
	KUNIT_EXPECT_FALSE(test, damon_va_young(mm4k, DAMON_TEST_VA + SZ_4K));
#ifdef CONFIG_MMU_NOTIFIER
	KUNIT_EXPECT_EQ(test, tmn4k->calls, 1U);
	KUNIT_EXPECT_EQ(test, tmn4k->start, DAMON_TEST_VA + SZ_4K);
	KUNIT_EXPECT_EQ(test, tmn4k->end, DAMON_TEST_VA + 2 * SZ_4K);
#endif

	mm64k = damon_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm64k);
	vma64k = damon_test_vma(mm64k, DAMON_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma64k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma64k, DAMON_TEST_VA));
	lru_add_drain_all();

#ifdef CONFIG_MMU_NOTIFIER
	tmn64k = kunit_kzalloc(test, sizeof(*tmn64k), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tmn64k);
	tmn64k->mn.ops = &damon_test_mn_ops;
	tmn64k->mm = mm64k;
	KUNIT_ASSERT_EQ(test, mmu_notifier_register(&tmn64k->mn, mm64k), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							damon_test_mn_unregister,
							tmn64k), 0);
#endif
	damon_va_mkold(mm64k, DAMON_TEST_VA + PAGE_SIZE);
	KUNIT_EXPECT_FALSE(test, damon_va_young(mm64k, DAMON_TEST_VA + PAGE_SIZE));
#ifdef CONFIG_MMU_NOTIFIER
	KUNIT_EXPECT_EQ(test, tmn64k->calls, 1U);
	KUNIT_EXPECT_EQ(test, tmn64k->start, DAMON_TEST_VA);
	KUNIT_EXPECT_EQ(test, tmn64k->end, DAMON_TEST_VA + SZ_64K);
#endif
}

#ifdef CONFIG_ADVISE_SYSCALLS
static void damon_test_madvise_non_native_granule(struct kunit *test)
{
	struct mm_struct *mm4k, *mm64k;
	struct vm_area_struct *vma4k, *vma64k;
	struct damon_region r;
	unsigned long applied;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm4k = damon_test_mm(test, 12);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm4k);
	vma4k = damon_test_vma(mm4k, DAMON_TEST_VA, PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma4k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma4k, DAMON_TEST_VA));

	r.ar.start = DAMON_TEST_VA + SZ_4K;
	r.ar.end = DAMON_TEST_VA + 3 * SZ_4K;
	kthread_use_mm(mm4k);
	applied = damos_madvise_mm(mm4k, &r, MADV_COLD);
	kthread_unuse_mm(mm4k);
	KUNIT_EXPECT_EQ(test, applied, 2UL * SZ_4K);

	mm64k = damon_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm64k);
	vma64k = damon_test_vma(mm64k, DAMON_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma64k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma64k, DAMON_TEST_VA + SZ_64K));

	r.ar.start = DAMON_TEST_VA + PAGE_SIZE;
	r.ar.end = DAMON_TEST_VA + 2 * SZ_64K;
	kthread_use_mm(mm64k);
	applied = damos_madvise_mm(mm64k, &r, MADV_COLD);
	kthread_unuse_mm(mm64k);
	KUNIT_EXPECT_EQ(test, applied, (unsigned long)SZ_64K);
}
#endif

static void damon_test_stat_coarse_pmd_end(struct kunit *test)
{
	struct mm_struct *mm64k;
	struct vm_area_struct *vma64k;
	unsigned long pmd_end, base;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm64k = damon_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm64k);
	pmd_end = pmd_size_mm(mm64k);
	base = pmd_end - 2 * SZ_64K;
	vma64k = damon_test_vma(mm64k, base, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma64k);
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma64k, base));
	KUNIT_ASSERT_TRUE(test, damon_test_fault(vma64k, base + SZ_64K));

	KUNIT_EXPECT_EQ(test,
			damon_test_walk_stat(test, mm64k, base, pmd_end),
			2UL * SZ_64K);
}

#endif /* CONFIG_MM_SUBPAGE */

static struct kunit_case damon_test_cases[] = {
	KUNIT_CASE(damon_test_three_regions_in_vmas),
	KUNIT_CASE(damon_test_apply_three_regions1),
	KUNIT_CASE(damon_test_apply_three_regions2),
	KUNIT_CASE(damon_test_apply_three_regions3),
	KUNIT_CASE(damon_test_apply_three_regions4),
#ifdef CONFIG_MM_SUBPAGE
	KUNIT_CASE(damon_test_stat_non_native_granule),
	KUNIT_CASE(damon_test_migrate_non_native_granule),
	KUNIT_CASE(damon_test_mkold_non_native_granule),
#ifdef CONFIG_ADVISE_SYSCALLS
	KUNIT_CASE(damon_test_madvise_non_native_granule),
#endif
	KUNIT_CASE(damon_test_stat_coarse_pmd_end),
#endif
	{},
};

static struct kunit_suite damon_test_suite = {
	.name = "damon-operations",
	.test_cases = damon_test_cases,
};
kunit_test_suite(damon_test_suite);

#endif /* _DAMON_VADDR_TEST_H */

#endif	/* CONFIG_DAMON_VADDR_KUNIT_TEST */
