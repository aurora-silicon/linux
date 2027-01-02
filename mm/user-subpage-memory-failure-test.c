// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for non-native user granule handling in mm/memory-failure.c.
 */

#include <kunit/test.h>
#include <linux/pgalloc.h>

#define MF_TEST_VA		0x10000000UL

static void mf_test_mm_free(void *arg)
{
	mmput(arg);
}

static void mf_test_folio_put(void *arg)
{
	folio_put(arg);
}

static int mf_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *mf_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, mf_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && mf_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *mf_test_vma(struct mm_struct *mm,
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

static bool mf_test_fault(struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	vm_fault_t fault;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE,
				NULL);
	mmap_read_unlock(mm);
	return !(fault & (VM_FAULT_ERROR | VM_FAULT_RETRY));
}

static bool mf_test_read_pfn(struct mm_struct *mm, unsigned long addr,
			     unsigned long *pfn_out)
{
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep, ptent;
	bool found = false;

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, addr);
	if (pmd && !pmd_none(*pmd) && !pmd_trans_huge(*pmd)) {
		ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
		if (ptep) {
			ptent = ptep_get(ptep);
			if (pte_present(ptent)) {
				*pfn_out = pte_pfn(ptent);
				found = true;
			}
			pte_unmap_unlock(ptep, ptl);
		}
	}
	mmap_read_unlock(mm);
	return found;
}

static void mf_test_check_entry_subpage(struct kunit *test)
{
	struct mm_struct *mm;
	struct folio *folio;
	unsigned long pfn;
	struct to_kill tk;
	pte_t present, swp;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm = mf_test_mm(test, 12);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm);

	folio = folio_alloc(GFP_KERNEL, 0);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, mf_test_folio_put,
							folio), 0);
	pfn = folio_pfn(folio);

	present = phys_pte_mm(mm, PFN_PHYS(pfn) + SZ_4K, PAGE_SHARED);
	memset(&tk, 0, sizeof(tk));
	KUNIT_EXPECT_EQ(test,
			check_hwpoisoned_entry(present, MF_TEST_VA + SZ_4K, 12,
					       pfn, &tk),
			1);
	KUNIT_EXPECT_EQ(test, tk.addr, MF_TEST_VA + SZ_4K);
	KUNIT_EXPECT_EQ(test, tk.size_shift, (short)12);

	memset(&tk, 0, sizeof(tk));
	KUNIT_EXPECT_EQ(test,
			check_hwpoisoned_entry(present, MF_TEST_VA + SZ_4K, 12,
					       pfn + 1, &tk),
			0);

	folio_lock(folio);
	swp = swp_entry_to_pte(make_hwpoison_entry(folio_page(folio, 0)));
	folio_unlock(folio);
	memset(&tk, 0, sizeof(tk));
	KUNIT_EXPECT_EQ(test,
			check_hwpoisoned_entry(swp, MF_TEST_VA + 2 * SZ_4K, 12,
					       pfn, &tk),
			1);
	KUNIT_EXPECT_EQ(test, tk.addr, MF_TEST_VA + 2 * SZ_4K);
	KUNIT_EXPECT_EQ(test, tk.size_shift, (short)12);
}

static void mf_test_check_entry_coarse(struct kunit *test)
{
	struct mm_struct *mm;
	struct folio *folio;
	unsigned long base_pfn;
	struct to_kill tk;
	pte_t present, swp_head, swp_tail;
	unsigned int idx;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm = mf_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm);

	folio = folio_alloc(GFP_KERNEL, 2);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, mf_test_folio_put,
							folio), 0);
	base_pfn = folio_pfn(folio);

	present = phys_pte_mm(mm, PFN_PHYS(base_pfn), PAGE_SHARED);
	for (idx = 0; idx < 4; idx++) {
		memset(&tk, 0, sizeof(tk));
		KUNIT_EXPECT_EQ(test,
				check_hwpoisoned_entry(present, MF_TEST_VA, 16,
						       base_pfn + idx, &tk),
				1);
		KUNIT_EXPECT_EQ(test, tk.addr,
				MF_TEST_VA + ((unsigned long)idx << PAGE_SHIFT));
		KUNIT_EXPECT_EQ(test, tk.size_shift, (short)16);
	}
	memset(&tk, 0, sizeof(tk));
	KUNIT_EXPECT_EQ(test,
			check_hwpoisoned_entry(present, MF_TEST_VA, 16,
					       base_pfn + 4, &tk),
			0);

	/* Swap entry carrying trailing native subpage PFN (as from rmap). */
	folio_lock(folio);
	swp_tail = swp_entry_to_pte(make_hwpoison_entry(folio_page(folio, 2)));
	swp_head = swp_entry_to_pte(make_hwpoison_entry(folio_page(folio, 0)));
	folio_unlock(folio);
	memset(&tk, 0, sizeof(tk));
	KUNIT_EXPECT_EQ(test,
			check_hwpoisoned_entry(swp_tail, MF_TEST_VA, 16,
					       base_pfn + 2, &tk),
			1);
	KUNIT_EXPECT_EQ(test, tk.addr, MF_TEST_VA + 2 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, tk.size_shift, (short)16);

	/* Swap entry carrying head PFN (as from hugetlb). */
	memset(&tk, 0, sizeof(tk));
	KUNIT_EXPECT_EQ(test,
			check_hwpoisoned_entry(swp_head, MF_TEST_VA, 16,
					       base_pfn + 3, &tk),
			1);
	KUNIT_EXPECT_EQ(test, tk.addr, MF_TEST_VA + 3 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, tk.size_shift, (short)16);
}

static void mf_test_hwpoison_walk_subpage_4k(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	unsigned long first_addr = MF_TEST_VA + SZ_4K;
	unsigned long second_addr = MF_TEST_VA + 4 * SZ_4K;
	unsigned long first_pfn = 0, second_pfn = 0;
	struct hwpoison_walk priv;
	int ret;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm = mf_test_mm(test, 12);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm);

	/* 28 KiB VMA starting at +4 KiB: non-16K-aligned start and length. */
	vma = mf_test_vma(mm, first_addr, 7 * SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, mf_test_fault(vma, first_addr));
	KUNIT_ASSERT_TRUE(test, mf_test_fault(vma, second_addr + SZ_4K));
	KUNIT_ASSERT_TRUE(test, mf_test_read_pfn(mm, first_addr, &first_pfn));
	KUNIT_ASSERT_TRUE(test, mf_test_read_pfn(mm, second_addr, &second_pfn));
	KUNIT_ASSERT_NE(test, first_pfn, second_pfn);

	memset(&priv, 0, sizeof(priv));
	priv.pfn = first_pfn;

	mmap_read_lock(mm);
	ret = walk_page_range(mm, vma->vm_start, vma->vm_end,
			      &hwpoison_walk_ops, &priv);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 1);
	KUNIT_EXPECT_EQ(test, priv.tk.addr, first_addr);
	KUNIT_EXPECT_EQ(test, priv.tk.size_shift, (short)12);

	memset(&priv, 0, sizeof(priv));
	priv.pfn = second_pfn;

	mmap_read_lock(mm);
	ret = walk_page_range(mm, vma->vm_start, vma->vm_end,
			      &hwpoison_walk_ops, &priv);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 1);
	KUNIT_EXPECT_EQ(test, priv.tk.addr, second_addr);
	KUNIT_EXPECT_EQ(test, priv.tk.size_shift, (short)12);

	/* Unmatched PFN must terminate cleanly at vma->vm_end without looping. */
	memset(&priv, 0, sizeof(priv));
	priv.pfn = ~0UL >> PAGE_SHIFT;

	mmap_read_lock(mm);
	ret = walk_page_range(mm, vma->vm_start, vma->vm_end,
			      &hwpoison_walk_ops, &priv);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, priv.tk.addr, 0UL);
}

static void mf_test_hwpoison_walk_coarse_64k(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	unsigned long second_addr = MF_TEST_VA + SZ_64K;
	unsigned long base_pfn = 0;
	struct hwpoison_walk priv;
	int ret;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm = mf_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm);

	vma = mf_test_vma(mm, MF_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, mf_test_fault(vma, MF_TEST_VA));
	KUNIT_ASSERT_TRUE(test, mf_test_fault(vma, second_addr));
	KUNIT_ASSERT_TRUE(test, mf_test_read_pfn(mm, second_addr, &base_pfn));

	/* Trailing native subpage 3 inside the second 64K leaf. */
	memset(&priv, 0, sizeof(priv));
	priv.pfn = base_pfn + 3;

	mmap_read_lock(mm);
	ret = walk_page_range(mm, vma->vm_start, vma->vm_end,
			      &hwpoison_walk_ops, &priv);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 1);
	KUNIT_EXPECT_EQ(test, priv.tk.addr, second_addr + 3 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, priv.tk.size_shift, (short)16);

	/* Unmatched PFN across the full 2-PTE coarse VMA must stay in bounds. */
	memset(&priv, 0, sizeof(priv));
	priv.pfn = ~0UL >> PAGE_SHIFT;

	mmap_read_lock(mm);
	ret = walk_page_range(mm, vma->vm_start, vma->vm_end,
			      &hwpoison_walk_ops, &priv);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, priv.tk.addr, 0UL);
}

static void mf_test_dev_pagemap_mapping_shift(struct kunit *test)
{
	struct mm_struct *mm4k, *mm64k;
	struct vm_area_struct *vma4k, *vma64k;
	unsigned long shift;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm4k = mf_test_mm(test, 12);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm4k);
	vma4k = mf_test_vma(mm4k, MF_TEST_VA, 8 * SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, vma4k);
	KUNIT_ASSERT_TRUE(test, mf_test_fault(vma4k, MF_TEST_VA + SZ_4K));

	mmap_read_lock(mm4k);
	shift = dev_pagemap_mapping_shift(vma4k, MF_TEST_VA + SZ_4K);
	mmap_read_unlock(mm4k);
	KUNIT_EXPECT_EQ(test, shift, 12UL);

	mmap_read_lock(mm4k);
	shift = dev_pagemap_mapping_shift(vma4k, MF_TEST_VA + 5 * SZ_4K);
	mmap_read_unlock(mm4k);
	KUNIT_EXPECT_EQ(test, shift, 0UL);

	mm64k = mf_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm64k);
	vma64k = mf_test_vma(mm64k, MF_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma64k);
	KUNIT_ASSERT_TRUE(test, mf_test_fault(vma64k, MF_TEST_VA + SZ_64K));

	mmap_read_lock(mm64k);
	shift = dev_pagemap_mapping_shift(vma64k, MF_TEST_VA + SZ_64K);
	mmap_read_unlock(mm64k);
	KUNIT_EXPECT_EQ(test, shift, 16UL);

	mmap_read_lock(mm64k);
	shift = dev_pagemap_mapping_shift(vma64k, MF_TEST_VA);
	mmap_read_unlock(mm64k);
	KUNIT_EXPECT_EQ(test, shift, 0UL);
}

static struct kunit_case mf_test_cases[] = {
	KUNIT_CASE(mf_test_check_entry_subpage),
	KUNIT_CASE(mf_test_check_entry_coarse),
	KUNIT_CASE(mf_test_dev_pagemap_mapping_shift),
	KUNIT_CASE(mf_test_hwpoison_walk_coarse_64k),
	KUNIT_CASE(mf_test_hwpoison_walk_subpage_4k),
	{}
};

static struct kunit_suite mf_test_suite = {
	.name = "user-subpage-memory-failure",
	.test_cases = mf_test_cases,
};

kunit_test_suite(mf_test_suite);
