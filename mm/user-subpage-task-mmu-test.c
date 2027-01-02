// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for non-native granule mapcount, pagemap, and smaps accounting
 * in fs/proc/task_mmu.c.
 */

#include <kunit/test.h>
#include <linux/anon_inodes.h>
#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/mman.h>
#include <linux/pgalloc.h>

#define TASK_MMU_TEST_VA	0x10000000UL

static void task_mmu_test_mm_free(void *arg)
{
	mmput(arg);
}

static void task_mmu_test_file_put(void *arg)
{
	fput(arg);
}

static int task_mmu_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *task_mmu_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, task_mmu_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && task_mmu_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static int task_mmu_test_read_folio(struct file *file, struct folio *folio)
{
	memset(folio_address(folio), 0x42, folio_size(folio));
	__folio_mark_uptodate(folio);
	folio_unlock(folio);
	return 0;
}

static struct file *task_mmu_test_coarse_file(struct kunit *test, unsigned int order,
					      unsigned long size)
{
	static const struct address_space_operations aops = {
		.read_folio = task_mmu_test_read_folio,
		.dirty_folio = filemap_dirty_folio,
	};
	static const struct file_operations fops = {
		.mmap = generic_file_mmap,
		.read_iter = generic_file_read_iter,
		.llseek = generic_file_llseek,
	};
	struct file *file = anon_inode_create_getfile("task-mmu-coarse-file", &fops,
						      NULL, O_RDWR, NULL);
	struct folio *folio;
	int ret;

	if (IS_ERR(file))
		return file;
	if (kunit_add_action_or_reset(test, task_mmu_test_file_put, file))
		return ERR_PTR(-ENOMEM);
	file->f_mapping->a_ops = &aops;
	mapping_set_large_folios(file->f_mapping);
	i_size_write(file_inode(file), size);
	folio = folio_alloc(GFP_KERNEL, order);
	if (!folio)
		return ERR_PTR(-ENOMEM);
	ret = filemap_add_folio(file->f_mapping, folio, 0, GFP_KERNEL);
	if (!ret)
		task_mmu_test_read_folio(file, folio);
	folio_put(folio);
	return ret ? ERR_PTR(ret) : file;
}

static struct vm_area_struct *task_mmu_test_mmap(struct mm_struct *mm,
						 struct file *file,
						 unsigned long start,
						 unsigned long len,
						 unsigned long offset,
						 unsigned long map_flags)
{
	struct vm_area_struct *vma = NULL;
	unsigned long addr;

	kthread_use_mm(mm);
	addr = vm_mmap(file, start, len, PROT_READ | PROT_WRITE,
		       map_flags | MAP_FIXED_NOREPLACE, offset);
	kthread_unuse_mm(mm);
	if (IS_ERR_VALUE(addr) || addr != start)
		return NULL;
	mmap_read_lock(mm);
	vma = find_vma(mm, start);
	if (vma && vma->vm_start != start)
		vma = NULL;
	mmap_read_unlock(mm);
	return vma;
}

static struct vm_area_struct *task_mmu_test_file_vma(struct mm_struct *mm,
						     struct file *file,
						     unsigned long start,
						     unsigned long len,
						     unsigned long offset)
{
	return task_mmu_test_mmap(mm, file, start, len, offset, MAP_SHARED);
}

static struct vm_area_struct *task_mmu_test_anon_vma(struct mm_struct *mm,
						     unsigned long start,
						     unsigned long len)
{
	return task_mmu_test_mmap(mm, NULL, start, len, 0,
				  MAP_PRIVATE | MAP_ANONYMOUS);
}

static bool task_mmu_test_fault(struct vm_area_struct *vma, unsigned long addr,
				unsigned int flags)
{
	struct mm_struct *mm = vma->vm_mm;
	vm_fault_t fault;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, flags | FAULT_FLAG_REMOTE, NULL);
	mmap_read_unlock(mm);
	return !(fault & (VM_FAULT_ERROR | VM_FAULT_RETRY));
}

static bool task_mmu_test_read_pte(struct mm_struct *mm, unsigned long addr,
				   pte_t *out)
{
	spinlock_t *ptl; /* PTE lock */
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep;
	bool found = false;

	mmap_read_lock(mm);
	pgd = pgd_offset(mm, addr);
	if (pgd_none(*pgd) || pgd_bad(*pgd))
		goto unlock;
	p4d = p4d_offset_mm(mm, pgd, addr);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		goto unlock;
	pud = pud_offset_mm(mm, p4d, addr);
	if (pud_none(*pud) || pud_bad(*pud))
		goto unlock;
	pmd = pmd_offset_mm(mm, pud, addr);
	if (pmd_none(*pmd) || pmd_trans_huge(*pmd) || pmd_bad(*pmd))
		goto unlock;
	ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
	if (ptep) {
		*out = ptep_get(ptep);
		pte_unmap_unlock(ptep, ptl);
		found = true;
	}
unlock:
	mmap_read_unlock(mm);
	return found;
}

static void task_mmu_test_gather_smaps(struct vm_area_struct *vma,
				       struct mem_size_stats *mss)
{
	static const struct mm_walk_ops test_smaps_ops = {
		.pmd_entry = smaps_pte_range,
		.walk_lock = PGWALK_RDLOCK,
	};

	memset(mss, 0, sizeof(*mss));
	mmap_read_lock(vma->vm_mm);
	walk_page_vma(vma, &test_smaps_ops, mss);
	mmap_read_unlock(vma->vm_mm);
}

static void task_mmu_coarse_file_leaf_mapcount_no_oob(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct file *file;
	struct mm_struct *coarse_mm, *small_mm;
	struct vm_area_struct *coarse_vma, *small_vma;
	struct pagemapread pm = { .show_pfn = true };
	pagemap_entry_t pme;
	struct page *page;
	pte_t pte;

	if (host_page >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	file = task_mmu_test_coarse_file(test, 16 - PAGE_SHIFT, SZ_64K);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));

	coarse_mm = task_mmu_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, coarse_mm);
	coarse_vma = task_mmu_test_file_vma(coarse_mm, file, TASK_MMU_TEST_VA,
					    SZ_64K, 0);
	KUNIT_ASSERT_NOT_NULL(test, coarse_vma);
	KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(coarse_vma, TASK_MMU_TEST_VA, 0));
	KUNIT_ASSERT_TRUE(test, task_mmu_test_read_pte(coarse_mm, TASK_MMU_TEST_VA, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));

	page = vm_normal_page(coarse_vma, TASK_MMU_TEST_VA, pte);
	KUNIT_ASSERT_NOT_NULL(test, page);

	/* Exclusive coarse file leaf: must not overflow counts.slots[] and must be 1. */
	KUNIT_EXPECT_EQ(test, proc_leaf_mapcount(coarse_vma, pte, page), 1U);
	pme = pte_to_pagemap_entry(&pm, coarse_vma, TASK_MMU_TEST_VA, pte);
	KUNIT_EXPECT_NE(test, pme.pme & PM_PRESENT, 0ULL);
	KUNIT_EXPECT_NE(test, pme.pme & PM_FILE, 0ULL);
	KUNIT_EXPECT_NE(test, pme.pme & PM_MMAP_EXCLUSIVE, 0ULL);

	/* Map a trailing native page (offset 2 * PAGE_SIZE) in a 4K subpage mm. */
	small_mm = task_mmu_test_mm(test, host_page > SZ_4K ? 12 : PAGE_SHIFT);
	KUNIT_ASSERT_NOT_NULL(test, small_mm);
	small_vma = task_mmu_test_file_vma(small_mm, file, TASK_MMU_TEST_VA,
					   mm_page_size(small_mm), 2 * PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, small_vma);
	KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(small_vma, TASK_MMU_TEST_VA, 0));

	/* Trailing native page is shared: coarse leaf is no longer exclusive. */
	KUNIT_EXPECT_EQ(test, proc_leaf_mapcount(coarse_vma, pte, page), 2U);
	pme = pte_to_pagemap_entry(&pm, coarse_vma, TASK_MMU_TEST_VA, pte);
	KUNIT_EXPECT_EQ(test, pme.pme & PM_MMAP_EXCLUSIVE, 0ULL);
}

static void task_mmu_coarse_anon_leaf_mapcount_partial_share(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct pagemapread pm = { .show_pfn = true };
	pagemap_entry_t pme;
	struct folio *folio;
	struct page *page;
	pte_t pte;

	if (host_page >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}
	if (!IS_ENABLED(CONFIG_PAGE_MAPCOUNT)) {
		kunit_skip(test, "requires CONFIG_PAGE_MAPCOUNT");
		return;
	}

	mm = task_mmu_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = task_mmu_test_anon_vma(mm, TASK_MMU_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(vma, TASK_MMU_TEST_VA, FAULT_FLAG_WRITE));
	KUNIT_ASSERT_TRUE(test, task_mmu_test_read_pte(mm, TASK_MMU_TEST_VA, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));

	page = vm_normal_page(vma, TASK_MMU_TEST_VA, pte);
	KUNIT_ASSERT_NOT_NULL(test, page);
	folio = page_folio(page);
	KUNIT_ASSERT_GE(test, folio_nr_pages(folio), (long)(SZ_64K / PAGE_SIZE));

	KUNIT_EXPECT_EQ(test, proc_leaf_mapcount(vma, pte, page), 1U);
	pme = pte_to_pagemap_entry(&pm, vma, TASK_MMU_TEST_VA, pte);
	KUNIT_EXPECT_NE(test, pme.pme & PM_MMAP_EXCLUSIVE, 0ULL);

	/* Mark trailing native page 2 as mapped twice; leaf must not report exclusive. */
	atomic_inc(&folio_page(folio, 2)->_mapcount);
	KUNIT_EXPECT_EQ(test, proc_leaf_mapcount(vma, pte, page), 2U);
	pme = pte_to_pagemap_entry(&pm, vma, TASK_MMU_TEST_VA, pte);
	KUNIT_EXPECT_EQ(test, pme.pme & PM_MMAP_EXCLUSIVE, 0ULL);
	atomic_dec(&folio_page(folio, 2)->_mapcount);
}

static void task_mmu_coarse_smaps_accounting(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct mm_struct *mm, *small_mm;
	struct vm_area_struct *anon_vma, *file_vma, *small_vma;
	struct file *file;
	struct mem_size_stats mss;

	if (host_page >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	/* Anonymous coarse VMA: two 64 KiB leaves = 128 KiB resident/anon/PSS. */
	mm = task_mmu_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	anon_vma = task_mmu_test_anon_vma(mm, TASK_MMU_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, anon_vma);
	KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(anon_vma, TASK_MMU_TEST_VA,
						    FAULT_FLAG_WRITE));
	KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(anon_vma, TASK_MMU_TEST_VA + SZ_64K,
						    FAULT_FLAG_WRITE));

	task_mmu_test_gather_smaps(anon_vma, &mss);
	KUNIT_EXPECT_EQ(test, mss.resident, 2UL * SZ_64K);
	KUNIT_EXPECT_EQ(test, mss.anonymous, 2UL * SZ_64K);
	KUNIT_EXPECT_EQ(test, mss.private_dirty, 2UL * SZ_64K);
	KUNIT_EXPECT_EQ(test, mss.referenced, 2UL * SZ_64K);
	KUNIT_EXPECT_EQ(test, mss.pss, (u64)(2UL * SZ_64K) << PSS_SHIFT);

	/* File coarse VMA: one 64 KiB leaf, alone then sharing one 4 KiB quarter. */
	file = task_mmu_test_coarse_file(test, 16 - PAGE_SHIFT, SZ_64K);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	file_vma = task_mmu_test_file_vma(mm, file, TASK_MMU_TEST_VA + 4 * SZ_64K,
					  SZ_64K, 0);
	KUNIT_ASSERT_NOT_NULL(test, file_vma);
	KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(file_vma,
						    TASK_MMU_TEST_VA + 4 * SZ_64K, 0));

	task_mmu_test_gather_smaps(file_vma, &mss);
	KUNIT_EXPECT_EQ(test, mss.resident, (unsigned long)SZ_64K);
	KUNIT_EXPECT_EQ(test, mss.private_clean, (unsigned long)SZ_64K);
	KUNIT_EXPECT_EQ(test, mss.shared_clean, 0UL);
	KUNIT_EXPECT_EQ(test, mss.pss, (u64)SZ_64K << PSS_SHIFT);

	if (host_page > SZ_4K) {
		small_mm = task_mmu_test_mm(test, 12);
		KUNIT_ASSERT_NOT_NULL(test, small_mm);
		small_vma = task_mmu_test_file_vma(small_mm, file, TASK_MMU_TEST_VA,
						   SZ_4K, 2 * PAGE_SIZE + SZ_4K);
		KUNIT_ASSERT_NOT_NULL(test, small_vma);
		KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(small_vma, TASK_MMU_TEST_VA, 0));

		task_mmu_test_gather_smaps(file_vma, &mss);
		KUNIT_EXPECT_EQ(test, mss.resident, (unsigned long)SZ_64K);
		KUNIT_EXPECT_EQ(test, mss.shared_clean, (unsigned long)SZ_4K);
		KUNIT_EXPECT_EQ(test, mss.private_clean, (unsigned long)(SZ_64K - SZ_4K));
		KUNIT_EXPECT_EQ(test, mss.pss,
				((u64)(SZ_64K - SZ_4K) << PSS_SHIFT) +
				(((u64)SZ_4K << PSS_SHIFT) / 2));
	}
}

static void task_mmu_subpage_4k_smaps_and_pagemap(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct mm_struct *mm1, *mm2;
	struct vm_area_struct *vma1, *vma2;
	struct file *file;
	struct mem_size_stats mss;
	struct pagemapread pm = { .show_pfn = true };
	pagemap_entry_t pme;
	pte_t pte;

	if (host_page <= SZ_4K) {
		kunit_skip(test, "subpage 4K requires host PAGE_SIZE > 4K");
		return;
	}

	file = task_mmu_test_coarse_file(test, 0, PAGE_SIZE);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));

	mm1 = task_mmu_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm1);
	vma1 = task_mmu_test_file_vma(mm1, file, TASK_MMU_TEST_VA, SZ_4K, SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, vma1);
	KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(vma1, TASK_MMU_TEST_VA, 0));
	KUNIT_ASSERT_TRUE(test, task_mmu_test_read_pte(mm1, TASK_MMU_TEST_VA, &pte));

	pme = pte_to_pagemap_entry(&pm, vma1, TASK_MMU_TEST_VA, pte);
	KUNIT_EXPECT_NE(test, pme.pme & PM_MMAP_EXCLUSIVE, 0ULL);

	task_mmu_test_gather_smaps(vma1, &mss);
	KUNIT_EXPECT_EQ(test, mss.resident, (unsigned long)SZ_4K);
	KUNIT_EXPECT_EQ(test, mss.private_clean, (unsigned long)SZ_4K);
	KUNIT_EXPECT_EQ(test, mss.pss, (u64)SZ_4K << PSS_SHIFT);

	/* Second 4K mm maps the same quarter: shared_clean=4K, exclusive cleared. */
	mm2 = task_mmu_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm2);
	vma2 = task_mmu_test_file_vma(mm2, file, TASK_MMU_TEST_VA, SZ_4K, SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, vma2);
	KUNIT_ASSERT_TRUE(test, task_mmu_test_fault(vma2, TASK_MMU_TEST_VA, 0));

	pme = pte_to_pagemap_entry(&pm, vma1, TASK_MMU_TEST_VA, pte);
	KUNIT_EXPECT_EQ(test, pme.pme & PM_MMAP_EXCLUSIVE, 0ULL);

	task_mmu_test_gather_smaps(vma1, &mss);
	KUNIT_EXPECT_EQ(test, mss.resident, (unsigned long)SZ_4K);
	KUNIT_EXPECT_EQ(test, mss.shared_clean, (unsigned long)SZ_4K);
	KUNIT_EXPECT_EQ(test, mss.pss, ((u64)SZ_4K << PSS_SHIFT) / 2);
}

static struct kunit_case user_subpage_task_mmu_cases[] = {
	KUNIT_CASE(task_mmu_coarse_file_leaf_mapcount_no_oob),
	KUNIT_CASE(task_mmu_coarse_anon_leaf_mapcount_partial_share),
	KUNIT_CASE(task_mmu_coarse_smaps_accounting),
	KUNIT_CASE(task_mmu_subpage_4k_smaps_and_pagemap),
	{}
};

static struct kunit_suite user_subpage_task_mmu_suite = {
	.name = "user-subpage-task-mmu",
	.test_cases = user_subpage_task_mmu_cases,
};

kunit_test_suite(user_subpage_task_mmu_suite);
