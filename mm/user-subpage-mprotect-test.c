// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for non-native granule mprotect() write-upgrade exclusivity in
 * mm/mprotect.c.
 */

#include <kunit/test.h>
#include <linux/pgalloc.h>
#include <linux/uprobes.h>

#define MPROTECT_TEST_VA	0x10000000UL

static void mprotect_test_mm_free(void *arg)
{
	mmput(arg);
}

static int mprotect_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *mprotect_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, mprotect_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && mprotect_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *mprotect_test_anon_vma(struct mm_struct *mm,
						     unsigned long start,
						     unsigned long len)
{
	vm_flags_t flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct vm_area_struct *vma;
	int ret;

	vma = vm_area_alloc(mm);
	if (!vma)
		return NULL;
	vma_set_anonymous(vma);
	vma->vm_start = start;
	vma->vm_end = start + len;
	vm_flags_init(vma, flags);
	vma->vm_page_prot = vm_get_page_prot(flags);
	mmap_write_lock(mm);
	ret = insert_vm_struct(mm, vma);
	if (ret) {
		mmap_write_unlock(mm);
		vm_area_free(vma);
		return NULL;
	}
	ret = anon_vma_prepare(vma);
	mmap_write_unlock(mm);
	if (ret)
		return NULL;
	return vma;
}

static struct vm_area_struct *mprotect_test_fork_vma(struct mm_struct *dst_mm,
						     struct vm_area_struct *src,
						     unsigned long start,
						     unsigned long len)
{
	struct vm_area_struct *dst;
	int ret;

	dst = vm_area_alloc(dst_mm);
	if (!dst)
		return NULL;
	vma_set_anonymous(dst);
	dst->vm_start = start;
	dst->vm_end = start + len;
	vm_flags_init(dst, src->vm_flags);
	dst->vm_page_prot = src->vm_page_prot;
	vma_set_page_offset(dst, vma_page_offset_at(src, start));
	mmap_write_lock(src->vm_mm);
	mmap_write_lock_nested(dst_mm, SINGLE_DEPTH_NESTING);
	vma_set_anon_pgoff(dst, vma_start_pgoff(dst));
	ret = anon_vma_fork(dst, src);
	if (!ret) {
		VMA_ITERATOR(vmi, dst_mm, start);

		vma_start_write(dst);
		ret = vma_iter_store_gfp(&vmi, dst, GFP_KERNEL);
		if (!ret)
			dst_mm->map_count++;
		else
			unlink_anon_vmas(dst);
	}
	mmap_write_unlock(dst_mm);
	mmap_write_unlock(src->vm_mm);
	if (ret) {
		vm_area_free(dst);
		return NULL;
	}
	return dst;
}

static pte_t *mprotect_test_alloc_pte_lock(struct mm_struct *mm,
					   unsigned long addr,
					   spinlock_t **ptlp)
{
	pgd_t *pgd = pgd_offset(mm, addr);
	p4d_t *p4d = p4d_alloc(mm, pgd, addr);
	pud_t *pud;
	pmd_t *pmd;

	if (!p4d)
		return NULL;
	pud = pud_alloc(mm, p4d, addr);
	if (!pud)
		return NULL;
	pmd = pmd_alloc(mm, pud, addr);
	if (!pmd || pte_alloc(mm, pmd))
		return NULL;
	return pte_offset_map_lock(mm, pmd, addr, ptlp);
}

static bool mprotect_test_read_pte(struct mm_struct *mm, unsigned long addr,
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

static void mprotect_test_try_write_upgrade(struct vm_area_struct *vma,
					    unsigned long start,
					    unsigned long end)
{
	struct mmu_gather tlb;

	mmap_write_lock(vma->vm_mm);
	tlb_gather_mmu(&tlb, vma->vm_mm);
	change_protection(&tlb, vma, start, end, MM_CP_TRY_CHANGE_WRITABLE);
	tlb_finish_mmu(&tlb);
	mmap_write_unlock(vma->vm_mm);
}

static void mprotect_test_folio_put(void *arg)
{
	folio_put(arg);
}

static int mprotect_test_map_coarse_folio(struct vm_area_struct *vma,
					  unsigned long base,
					  struct folio *folio,
					  unsigned int nr_leaves)
{
	struct mm_struct *mm = vma->vm_mm;
	unsigned int native = mm_pte_native_pages(mm);
	unsigned int i;
	spinlock_t *ptl; /* PTE lock */
	pte_t *ptep;

	mmap_write_lock(mm);
	ptep = mprotect_test_alloc_pte_lock(mm, base, &ptl);
	if (!ptep) {
		mmap_write_unlock(mm);
		return -ENOMEM;
	}
	folio_add_new_anon_rmap(folio, vma, base, RMAP_EXCLUSIVE);
	folio_ref_add(folio, nr_leaves * native);
	folio_add_lru_vma(folio, vma);
	add_mm_counter(mm, MM_ANONPAGES, nr_leaves);
	for (i = 0; i < nr_leaves; i++) {
		phys_addr_t phys = PFN_PHYS(folio_pfn(folio) + i * native);
		pte_t entry = phys_pte_mm(mm, phys, vma->vm_page_prot);

		entry = pte_wrprotect(pte_sw_mkyoung(entry));

		set_pte_at(mm, base + i * mm_page_size(mm), ptep + i, entry);
	}
	pte_unmap_unlock(ptep, ptl);
	mmap_write_unlock(mm);
	return 0;
}

static int mprotect_test_share_pages(struct vm_area_struct *dst_vma,
				     struct vm_area_struct *src_vma,
				     unsigned long addr, struct folio *folio,
				     unsigned int page_idx, unsigned int nr_native)
{
	struct mm_struct *dst_mm = dst_vma->vm_mm;
	struct mm_struct *src_mm = src_vma->vm_mm;
	struct page *page = folio_page(folio, page_idx);
	spinlock_t *ptl; /* PTE lock */
	pte_t *ptep, entry;
	int ret;

	mmap_write_lock(src_mm);
	mmap_write_lock_nested(dst_mm, SINGLE_DEPTH_NESTING);
	ptep = mprotect_test_alloc_pte_lock(dst_mm, addr, &ptl);
	if (!ptep) {
		mmap_write_unlock(dst_mm);
		mmap_write_unlock(src_mm);
		return -ENOMEM;
	}
	raw_write_seqcount_begin(&src_mm->write_protect_seq);
	ret = folio_try_dup_anon_rmap_ptes(folio, page, nr_native, dst_vma, src_vma);
	raw_write_seqcount_end(&src_mm->write_protect_seq);
	if (!ret) {
		folio_ref_add(folio, nr_native);
		inc_mm_counter(dst_mm, MM_ANONPAGES);
		entry = phys_pte_mm(dst_mm, page_to_phys(page),
				    dst_vma->vm_page_prot);
		entry = pte_wrprotect(pte_sw_mkyoung(entry));
		set_pte_at(dst_mm, addr, ptep, entry);
	}
	pte_unmap_unlock(ptep, ptl);
	mmap_write_unlock(dst_mm);
	mmap_write_unlock(src_mm);
	return ret;
}

static void mprotect_coarse_batch_mixed_exclusivity(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	unsigned int native = SZ_64K / PAGE_SIZE;
	struct mm_struct *mm0, *mm1;
	struct vm_area_struct *vma0, *vma1;
	struct folio *folio;
	pte_t pte0, pte1;

	if (host_page >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	folio = folio_alloc(GFP_KERNEL | __GFP_ZERO, (16 - PAGE_SHIFT) + 1);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, mprotect_test_folio_put,
						  folio),
			0);

	mm0 = mprotect_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm0);
	vma0 = mprotect_test_anon_vma(mm0, MPROTECT_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma0);
	KUNIT_ASSERT_EQ(test, mprotect_test_map_coarse_folio(vma0, MPROTECT_TEST_VA,
							     folio, 2), 0);

	/* Share only leaf 1 (native pages [native .. 2*native - 1]) with mm1. */
	mm1 = mprotect_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm1);
	vma1 = mprotect_test_fork_vma(mm1, vma0, MPROTECT_TEST_VA + SZ_64K, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma1);
	KUNIT_ASSERT_EQ(test, mprotect_test_share_pages(vma1, vma0,
							MPROTECT_TEST_VA + SZ_64K,
							folio, native, native), 0);

	/* Verify preconditions: leaf 0 exclusive, leaf 1 shared. */
	KUNIT_ASSERT_TRUE(test, PageAnonExclusive(folio_page(folio, 0)));
	KUNIT_ASSERT_FALSE(test, PageAnonExclusive(folio_page(folio, native)));

	mprotect_test_try_write_upgrade(vma0, MPROTECT_TEST_VA,
					MPROTECT_TEST_VA + 2 * SZ_64K);

	KUNIT_ASSERT_TRUE(test, mprotect_test_read_pte(mm0, MPROTECT_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, mprotect_test_read_pte(mm0, MPROTECT_TEST_VA + SZ_64K, &pte1));
	KUNIT_EXPECT_TRUE(test, pte_write(pte0));
	KUNIT_EXPECT_FALSE(test, pte_write(pte1));
	KUNIT_EXPECT_TRUE(test, can_change_pte_writable(vma0, MPROTECT_TEST_VA,
							pte_wrprotect(pte0)));
	KUNIT_EXPECT_FALSE(test, can_change_pte_writable(vma0, MPROTECT_TEST_VA + SZ_64K,
							 pte1));
}

static void mprotect_coarse_single_leaf_trailing_shared(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct mm_struct *mm0, *mm1;
	struct vm_area_struct *vma0, *vma1;
	struct folio *folio;
	pte_t pte0;

	if (host_page >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	folio = folio_alloc(GFP_KERNEL | __GFP_ZERO, 16 - PAGE_SHIFT);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, mprotect_test_folio_put,
						  folio),
			0);

	mm0 = mprotect_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm0);
	vma0 = mprotect_test_anon_vma(mm0, MPROTECT_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma0);
	KUNIT_ASSERT_EQ(test, mprotect_test_map_coarse_folio(vma0, MPROTECT_TEST_VA,
							     folio, 1), 0);

	/* Share only trailing native page 2 into a native-granule mm1. */
	mm1 = mprotect_test_mm(test, PAGE_SHIFT);
	KUNIT_ASSERT_NOT_NULL(test, mm1);
	vma1 = mprotect_test_fork_vma(mm1, vma0, MPROTECT_TEST_VA + 2 * PAGE_SIZE,
				      PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma1);
	KUNIT_ASSERT_EQ(test, mprotect_test_share_pages(vma1, vma0,
							MPROTECT_TEST_VA + 2 * PAGE_SIZE,
							folio, 2, 1), 0);

	KUNIT_ASSERT_TRUE(test, PageAnonExclusive(folio_page(folio, 0)));
	KUNIT_ASSERT_FALSE(test, PageAnonExclusive(folio_page(folio, 2)));
	KUNIT_ASSERT_TRUE(test, mprotect_test_read_pte(mm0, MPROTECT_TEST_VA, &pte0));
	KUNIT_EXPECT_FALSE(test, can_change_pte_writable(vma0, MPROTECT_TEST_VA, pte0));

	mprotect_test_try_write_upgrade(vma0, MPROTECT_TEST_VA,
					MPROTECT_TEST_VA + SZ_64K);

	KUNIT_ASSERT_TRUE(test, mprotect_test_read_pte(mm0, MPROTECT_TEST_VA, &pte0));
	KUNIT_EXPECT_FALSE(test, pte_write(pte0));
}

static void mprotect_coarse_all_exclusive_writable(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *folio;
	pte_t pte0, pte1;

	if (host_page >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	folio = folio_alloc(GFP_KERNEL | __GFP_ZERO, (16 - PAGE_SHIFT) + 1);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, mprotect_test_folio_put,
						  folio),
			0);

	mm = mprotect_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = mprotect_test_anon_vma(mm, MPROTECT_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_EQ(test, mprotect_test_map_coarse_folio(vma, MPROTECT_TEST_VA,
							     folio, 2), 0);

	mprotect_test_try_write_upgrade(vma, MPROTECT_TEST_VA,
					MPROTECT_TEST_VA + 2 * SZ_64K);

	KUNIT_ASSERT_TRUE(test, mprotect_test_read_pte(mm, MPROTECT_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, mprotect_test_read_pte(mm, MPROTECT_TEST_VA + SZ_64K, &pte1));
	KUNIT_EXPECT_TRUE(test, pte_write(pte0));
	KUNIT_EXPECT_TRUE(test, pte_write(pte1));
}

static void mprotect_subpage_4k_mixed_exclusivity(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct mm_struct *mm, *child;
	struct vm_area_struct *vma;
	vm_fault_t fault;
	pte_t pte0, pte1;
	int ret;

	if (host_page <= SZ_4K) {
		kunit_skip(test, "subpage 4K requires host PAGE_SIZE > 4K");
		return;
	}

	mm = mprotect_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = mprotect_test_anon_vma(mm, MPROTECT_TEST_VA, 2 * SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, MPROTECT_TEST_VA,
				FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE, NULL);
	mmap_read_unlock(mm);
	KUNIT_ASSERT_EQ(test, fault & (VM_FAULT_ERROR | VM_FAULT_RETRY), 0U);

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, MPROTECT_TEST_VA + SZ_4K,
				FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE, NULL);
	mmap_read_unlock(mm);
	KUNIT_ASSERT_EQ(test, fault & (VM_FAULT_ERROR | VM_FAULT_RETRY), 0U);

	/* Fork mm so both 4K subpages become shared COW, then write-fault only page 0. */
	child = mprotect_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, child);
	/*
	 * Follow dup_mm() / test_dup_mmap(): copy VM counters under the write
	 * lock of @mm, which dup_mmap() asserts held on entry and drops on exit.
	 */
	uprobe_start_dup_mmap();
	mmap_write_lock(mm);
	child->total_vm = mm->total_vm;
	child->data_vm = mm->data_vm;
	child->exec_vm = mm->exec_vm;
	child->stack_vm = mm->stack_vm;
	ret = dup_mmap(child, mm);
	uprobe_end_dup_mmap();
	KUNIT_ASSERT_EQ(test, ret, 0);

	/* Write-fault page 0 in parent -> page 0 exclusive, page 1 shared. */
	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, MPROTECT_TEST_VA,
				FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE, NULL);
	mmap_read_unlock(mm);
	KUNIT_ASSERT_EQ(test, fault & (VM_FAULT_ERROR | VM_FAULT_RETRY), 0U);

	/* Write-protect both, then request writable upgrade across [0, 8K). */
	mmap_write_lock(mm);
	{
		struct mmu_gather tlb;

		vma_start_write(vma);
		vm_flags_clear(vma, VM_WRITE);
		vma_set_page_prot(vma);
		tlb_gather_mmu(&tlb, mm);
		change_protection(&tlb, vma, MPROTECT_TEST_VA,
				  MPROTECT_TEST_VA + 2 * SZ_4K, 0);
		tlb_finish_mmu(&tlb);

		vm_flags_set(vma, VM_WRITE);
		vma_set_page_prot(vma);
		tlb_gather_mmu(&tlb, mm);
		change_protection(&tlb, vma, MPROTECT_TEST_VA,
				  MPROTECT_TEST_VA + 2 * SZ_4K,
				  MM_CP_TRY_CHANGE_WRITABLE);
		tlb_finish_mmu(&tlb);
	}
	mmap_write_unlock(mm);

	KUNIT_ASSERT_TRUE(test, mprotect_test_read_pte(mm, MPROTECT_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, mprotect_test_read_pte(mm, MPROTECT_TEST_VA + SZ_4K, &pte1));
	KUNIT_EXPECT_TRUE(test, pte_write(pte0));
	KUNIT_EXPECT_FALSE(test, pte_write(pte1));
}

static struct kunit_case user_subpage_mprotect_cases[] = {
	KUNIT_CASE(mprotect_coarse_batch_mixed_exclusivity),
	KUNIT_CASE(mprotect_coarse_single_leaf_trailing_shared),
	KUNIT_CASE(mprotect_coarse_all_exclusive_writable),
	KUNIT_CASE(mprotect_subpage_4k_mixed_exclusivity),
	{}
};

static struct kunit_suite user_subpage_mprotect_suite = {
	.name = "user-subpage-mprotect",
	.test_cases = user_subpage_mprotect_cases,
};

kunit_test_suite(user_subpage_mprotect_suite);
