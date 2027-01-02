// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for non-native granule MADV_FREE, MADV_COLD, and MADV_PAGEOUT
 * handling in mm/madvise.c.
 */

#include <kunit/test.h>
#include <linux/kthread.h>
#include <linux/pgalloc.h>
#include <linux/string.h>
#include <linux/uprobes.h>

#define MADVISE_TEST_VA		0x10000000UL

static int madvise_test_call(struct mm_struct *mm, unsigned long start,
			     size_t len, int behavior)
{
	int ret;

	kthread_use_mm(mm);
	ret = do_madvise(mm, start, len, behavior);
	kthread_unuse_mm(mm);
	return ret;
}

static void madvise_test_mm_free(void *arg)
{
	mmput(arg);
}

static int madvise_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *madvise_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, madvise_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && madvise_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *madvise_test_vma(struct mm_struct *mm,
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

static bool madvise_test_fault(struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	vm_fault_t fault;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE,
				NULL);
	mmap_read_unlock(mm);
	return !(fault & (VM_FAULT_ERROR | VM_FAULT_RETRY));
}

static bool madvise_test_read_pte(struct mm_struct *mm, unsigned long addr,
				  pte_t *out)
{
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep;
	bool found = false;

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, addr);
	if (pmd && !pmd_none(*pmd) && !pmd_trans_huge(*pmd)) {
		ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
		if (ptep) {
			*out = ptep_get(ptep);
			pte_unmap_unlock(ptep, ptl);
			found = true;
		}
	}
	mmap_read_unlock(mm);
	return found;
}

static struct folio *madvise_test_get_folio(struct vm_area_struct *vma,
					    unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	struct folio *folio = NULL;
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep, pte;

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, addr);
	if (pmd && !pmd_none(*pmd) && !pmd_trans_huge(*pmd)) {
		ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
		if (ptep) {
			pte = ptep_get(ptep);
			if (pte_present(pte)) {
				folio = page_folio(pfn_to_page(PHYS_PFN(pte_phys_mm(mm, pte))));
				folio_get(folio);
			}
			pte_unmap_unlock(ptep, ptl);
		}
	}
	mmap_read_unlock(mm);
	return folio;
}

static void madvise_test_folio_put(void *arg)
{
	folio_put(arg);
}

static int madvise_test_dup_mmap(struct mm_struct *dst, struct mm_struct *src)
{
	int ret;

	uprobe_start_dup_mmap();
	mmap_write_lock(src);
	dst->total_vm = src->total_vm;
	dst->data_vm = src->data_vm;
	dst->exec_vm = src->exec_vm;
	dst->stack_vm = src->stack_vm;
	ret = dup_mmap(dst, src);
	uprobe_end_dup_mmap();
	return ret;
}

static void madvise_coarse_free_present(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *f0, *f1;
	pte_t pte0, pte1;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	mm = madvise_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = madvise_test_vma(mm, MADVISE_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA));
	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA + SZ_64K));

	f0 = madvise_test_get_folio(vma, MADVISE_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, f0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, madvise_test_folio_put, f0), 0);
	f1 = madvise_test_get_folio(vma, MADVISE_TEST_VA + SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, f1);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, madvise_test_folio_put, f1), 0);
	KUNIT_ASSERT_EQ(test, folio_size(f0), (size_t)SZ_64K);
	KUNIT_ASSERT_EQ(test, folio_size(f1), (size_t)SZ_64K);
	KUNIT_ASSERT_EQ(test, folio_mapcount(f0), (int)(SZ_64K / PAGE_SIZE));

	folio_mark_dirty(f0);
	folio_mark_dirty(f1);
	lru_add_drain_all();

	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, 2 * SZ_64K, MADV_FREE), 0);
	lru_add_drain_all();

	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA + SZ_64K, &pte1));
	KUNIT_EXPECT_TRUE(test, pte_present(pte0));
	KUNIT_EXPECT_TRUE(test, pte_present(pte1));
	KUNIT_EXPECT_FALSE(test, pte_dirty(pte0));
	KUNIT_EXPECT_FALSE(test, pte_dirty(pte1));
	KUNIT_EXPECT_FALSE(test, pte_young(pte0));
	KUNIT_EXPECT_FALSE(test, pte_young(pte1));
	KUNIT_EXPECT_FALSE(test, folio_test_dirty(f0));
	KUNIT_EXPECT_FALSE(test, folio_test_dirty(f1));
	KUNIT_EXPECT_FALSE(test, folio_test_swapbacked(f0));
	KUNIT_EXPECT_FALSE(test, folio_test_swapbacked(f1));
}

static void madvise_coarse_cold_and_pageout(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *f0, *f1;
	pte_t pte0, pte1;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	mm = madvise_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = madvise_test_vma(mm, MADVISE_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA));
	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA + SZ_64K));

	f0 = madvise_test_get_folio(vma, MADVISE_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, f0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, madvise_test_folio_put, f0), 0);
	f1 = madvise_test_get_folio(vma, MADVISE_TEST_VA + SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, f1);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, madvise_test_folio_put, f1), 0);
	folio_set_referenced(f0);
	folio_set_referenced(f1);
	lru_add_drain_all();

	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA + SZ_64K, &pte1));
	KUNIT_ASSERT_TRUE(test, pte_young(pte0));
	KUNIT_ASSERT_TRUE(test, pte_young(pte1));

	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, 2 * SZ_64K, MADV_COLD), 0);
	lru_add_drain_all();

	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA + SZ_64K, &pte1));
	KUNIT_EXPECT_FALSE(test, pte_young(pte0));
	KUNIT_EXPECT_FALSE(test, pte_young(pte1));
	KUNIT_EXPECT_FALSE(test, folio_test_referenced(f0));
	KUNIT_EXPECT_FALSE(test, folio_test_referenced(f1));

	/* Drop test references so MADV_PAGEOUT can discard the lazyfree folios. */
	kunit_release_action(test, madvise_test_folio_put, f0);
	kunit_release_action(test, madvise_test_folio_put, f1);

	/* Clean lazyfree coarse folios must be reclaimable by MADV_PAGEOUT. */
	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, 2 * SZ_64K, MADV_FREE), 0);
	lru_add_drain_all();
	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, 2 * SZ_64K, MADV_PAGEOUT), 0);

	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA + SZ_64K, &pte1));
	KUNIT_EXPECT_TRUE(test, pte_none(pte0));
	KUNIT_EXPECT_TRUE(test, pte_none(pte1));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
}

static void madvise_coarse_shared_skipped(struct kunit *test)
{
	struct mm_struct *mm, *child;
	struct vm_area_struct *vma;
	struct folio *folio;
	pte_t pte;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	mm = madvise_test_mm(test, 16);
	child = madvise_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	KUNIT_ASSERT_NOT_NULL(test, child);
	vma = madvise_test_vma(mm, MADVISE_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA));

	folio = madvise_test_get_folio(vma, MADVISE_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, madvise_test_folio_put, folio), 0);
	folio_mark_dirty(folio);
	lru_add_drain_all();

	KUNIT_ASSERT_EQ(test, madvise_test_dup_mmap(child, mm), 0);
	KUNIT_ASSERT_EQ(test, folio_mapcount(folio), (int)(2 * (SZ_64K / PAGE_SIZE)));

	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, SZ_64K, MADV_COLD), 0);
	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, SZ_64K, MADV_FREE), 0);
	lru_add_drain_all();

	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_present(pte));
	KUNIT_EXPECT_TRUE(test, pte_young(pte));
	KUNIT_EXPECT_TRUE(test, folio_test_dirty(folio));
	KUNIT_EXPECT_TRUE(test, folio_test_swapbacked(folio));
}

static void madvise_coarse_free_poison_markers(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep, pte0, pte1;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	mm = madvise_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = madvise_test_vma(mm, MADVISE_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA));
	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA + SZ_64K));

	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, 2 * SZ_64K, MADV_DONTNEED), 0);

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, MADVISE_TEST_VA);
	ptep = pmd ? pte_offset_map_lock(mm, pmd, MADVISE_TEST_VA, &ptl) : NULL;
	if (ptep) {
		set_pte_at(mm, MADVISE_TEST_VA, ptep,
			   swp_entry_to_pte(make_poisoned_swp_entry()));
		set_pte_at(mm, MADVISE_TEST_VA + SZ_64K, ptep + 1,
			   swp_entry_to_pte(make_poisoned_swp_entry()));
		pte_unmap_unlock(ptep, ptl);
	}
	mmap_read_unlock(mm);
	KUNIT_ASSERT_NOT_NULL(test, pmd);
	KUNIT_ASSERT_NOT_NULL(test, ptep);

	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, 2 * SZ_64K, MADV_FREE), 0);

	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA + SZ_64K, &pte1));
	KUNIT_EXPECT_TRUE(test, pte_none(pte0));
	KUNIT_EXPECT_TRUE(test, pte_none(pte1));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
}

#ifdef CONFIG_SWAP
static bool madvise_test_reclaim_swapcache(swp_entry_t entry)
{
	unsigned int tries;

	for (tries = 0; tries < 100; tries++) {
		struct folio *folio = swap_cache_get_folio(entry);
		LIST_HEAD(folios);

		if (!folio)
			return true;
		folio_wait_writeback(folio);
		lru_add_drain_all();
		if (folio_isolate_lru(folio))
			list_add(&folio->lru, &folios);
		folio_put(folio);
		reclaim_pages(&folios);
		schedule_timeout_uninterruptible(1);
	}
	return false;
}

static void madvise_coarse_free_swap(struct kunit *test)
{
	unsigned int span = SZ_64K / PAGE_SIZE;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *folio;
	swp_entry_t entries[3];
	long swap_free_before;
	unsigned int i, j, tries;
	pte_t pte;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}
	if (!total_swap_pages) {
		kunit_skip(test, "requires active swap device");
		return;
	}

	mm = madvise_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = madvise_test_vma(mm, MADVISE_TEST_VA, 3 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	for (i = 0; i < 3; i++) {
		KUNIT_ASSERT_TRUE(test,
				  madvise_test_fault(vma, MADVISE_TEST_VA + i * SZ_64K));
		folio = madvise_test_get_folio(vma, MADVISE_TEST_VA + i * SZ_64K);
		KUNIT_ASSERT_NOT_NULL(test, folio);
		if (folio_size(folio) != SZ_64K) {
			folio_put(folio);
			KUNIT_FAIL_AND_ABORT(test, "unexpected coarse folio size");
		}
		memset(folio_address(folio), 0xa0 + i, SZ_64K);
		folio_mark_dirty(folio);
		folio_put(folio);
	}
	KUNIT_ASSERT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 3L);
	KUNIT_ASSERT_EQ(test, get_mm_counter_sum(mm, MM_SWAPENTS), 0L);

	/* Swap out all three dirty coarse anonymous leaves via MADV_PAGEOUT. */
	for (tries = 0; tries < 100; tries++) {
		unsigned int swapped = 0;

		lru_add_drain_all();
		KUNIT_ASSERT_EQ(test,
				madvise_test_call(mm, MADVISE_TEST_VA, 3 * SZ_64K,
						  MADV_PAGEOUT),
				0);
		for (i = 0; i < 3; i++) {
			if (madvise_test_read_pte(mm, MADVISE_TEST_VA + i * SZ_64K,
						  &pte) &&
			    !pte_present(pte) &&
			    softleaf_is_swap(softleaf_from_pte(pte)))
				swapped++;
		}
		if (swapped == 3)
			break;
		schedule_timeout_uninterruptible(1);
	}

	for (i = 0; i < 3; i++) {
		KUNIT_ASSERT_TRUE(test,
				  madvise_test_read_pte(mm, MADVISE_TEST_VA + i * SZ_64K,
							&pte));
		KUNIT_ASSERT_FALSE(test, pte_present(pte));
		entries[i] = softleaf_from_pte(pte);
		KUNIT_ASSERT_TRUE(test, softleaf_is_swap(entries[i]));
		KUNIT_EXPECT_TRUE(test, IS_ALIGNED(swp_offset(entries[i]), span));
		for (j = 0; j < span; j++) {
			swp_entry_t part = entries[i];

			part.val += j;
			KUNIT_ASSERT_TRUE(test, madvise_test_reclaim_swapcache(part));
			KUNIT_ASSERT_EQ(test, swp_swapcount(part), 1);
		}
	}
	KUNIT_ASSERT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
	KUNIT_ASSERT_EQ(test, get_mm_counter_sum(mm, MM_SWAPENTS), 3L);

	/*
	 * MADV_FREE on the first two coarse swapped leaves must clear both
	 * PTEs, decrement MM_SWAPENTS by 2 user leaves, release all 2 * span
	 * native swap slots, and leave the untouched third neighbor intact.
	 */
	swap_free_before = get_nr_swap_pages();
	KUNIT_ASSERT_EQ(test,
			madvise_test_call(mm, MADVISE_TEST_VA, 2 * SZ_64K, MADV_FREE),
			0);

	for (i = 0; i < 2; i++) {
		KUNIT_ASSERT_TRUE(test,
				  madvise_test_read_pte(mm, MADVISE_TEST_VA + i * SZ_64K,
							&pte));
		KUNIT_EXPECT_TRUE(test, pte_none(pte));
		for (j = 0; j < span; j++) {
			swp_entry_t part = entries[i];

			part.val += j;
			KUNIT_EXPECT_EQ(test, swp_swapcount(part), 0);
		}
	}

	KUNIT_ASSERT_TRUE(test,
			  madvise_test_read_pte(mm, MADVISE_TEST_VA + 2 * SZ_64K, &pte));
	KUNIT_EXPECT_FALSE(test, pte_present(pte));
	KUNIT_EXPECT_EQ(test, softleaf_from_pte(pte).val, entries[2].val);
	for (j = 0; j < span; j++) {
		swp_entry_t part = entries[2];

		part.val += j;
		KUNIT_EXPECT_EQ(test, swp_swapcount(part), 1);
	}

	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_SWAPENTS), 1L);
	KUNIT_EXPECT_EQ(test, get_nr_swap_pages() - swap_free_before,
			(long)(2 * span));

	/* Swap the untouched neighbor leaf back in and verify its contents. */
	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA + 2 * SZ_64K));
	folio = madvise_test_get_folio(vma, MADVISE_TEST_VA + 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, madvise_test_folio_put, folio),
			0);
	KUNIT_EXPECT_EQ(test, folio_size(folio), (size_t)SZ_64K);
	if (folio_size(folio) == SZ_64K)
		KUNIT_EXPECT_PTR_EQ(test,
				    memchr_inv(folio_address(folio), 0xa2, SZ_64K),
				    NULL);
}
#endif /* CONFIG_SWAP */

static void madvise_subpage_4k_free_and_pageout(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *folio;
	unsigned long off;
	pte_t pte;

	if (PAGE_SIZE <= SZ_4K) {
		kunit_skip(test, "subpage 4K requires host PAGE_SIZE > 4K");
		return;
	}

	mm = madvise_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = madvise_test_vma(mm, MADVISE_TEST_VA, PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_TRUE(test, madvise_test_fault(vma, MADVISE_TEST_VA));

	folio = madvise_test_get_folio(vma, MADVISE_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, madvise_test_folio_put, folio), 0);
	folio_mark_dirty(folio);
	lru_add_drain_all();

	/* Partial 4K MADV_FREE must leave folio dirty/swapbacked for sibling slots. */
	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, SZ_4K, MADV_FREE), 0);
	lru_add_drain_all();
	KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA, &pte));
	KUNIT_EXPECT_FALSE(test, pte_dirty(pte));
	KUNIT_EXPECT_TRUE(test, folio_test_dirty(folio));
	KUNIT_EXPECT_TRUE(test, folio_test_swapbacked(folio));

	/* Remaining slots complete whole-folio lazyfree transition. */
	KUNIT_ASSERT_EQ(test,
			madvise_test_call(mm, MADVISE_TEST_VA + SZ_4K,
					  PAGE_SIZE - SZ_4K, MADV_FREE),
			0);
	lru_add_drain_all();
	KUNIT_EXPECT_FALSE(test, folio_test_dirty(folio));
	KUNIT_EXPECT_FALSE(test, folio_test_swapbacked(folio));

	/* MADV_PAGEOUT discards all clean lazyfree 4K slots. */
	kunit_release_action(test, madvise_test_folio_put, folio);
	KUNIT_ASSERT_EQ(test, madvise_test_call(mm, MADVISE_TEST_VA, PAGE_SIZE, MADV_PAGEOUT), 0);
	for (off = 0; off < PAGE_SIZE; off += SZ_4K) {
		KUNIT_ASSERT_TRUE(test, madvise_test_read_pte(mm, MADVISE_TEST_VA + off, &pte));
		KUNIT_EXPECT_TRUE(test, pte_none(pte));
	}
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
}

static struct kunit_case user_subpage_madvise_test_cases[] = {
	KUNIT_CASE(madvise_coarse_free_present),
	KUNIT_CASE(madvise_coarse_cold_and_pageout),
	KUNIT_CASE(madvise_coarse_shared_skipped),
	KUNIT_CASE(madvise_coarse_free_poison_markers),
#ifdef CONFIG_SWAP
	KUNIT_CASE(madvise_coarse_free_swap),
#endif
	KUNIT_CASE(madvise_subpage_4k_free_and_pageout),
	{}
};

static struct kunit_suite user_subpage_madvise_test_suite = {
	.name = "user-subpage-madvise",
	.test_cases = user_subpage_madvise_test_cases,
};

kunit_test_suite(user_subpage_madvise_test_suite);
