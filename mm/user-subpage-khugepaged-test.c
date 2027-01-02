// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for anonymous 2 MiB block collapse revalidation in
 * mm/user-subpage-khugepaged.c.
 */

#include <kunit/test.h>
#include <linux/huge_mm.h>
#include <linux/string.h>

#define KHUGE_TEST_VA	0x10000000UL

struct khuge_test_orders_state {
	unsigned long always;
	unsigned long madvise;
	unsigned long inherit;
};

static void khuge_test_orders_restore(void *arg)
{
	struct khuge_test_orders_state *saved = arg;

	WRITE_ONCE(huge_anon_orders_always, saved->always);
	WRITE_ONCE(huge_anon_orders_madvise, saved->madvise);
	WRITE_ONCE(huge_anon_orders_inherit, saved->inherit);
}

static bool khuge_test_set_orders(struct kunit *test, unsigned long always,
				  unsigned long madvise)
{
	struct khuge_test_orders_state *saved;

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	if (!saved)
		return false;
	saved->always = READ_ONCE(huge_anon_orders_always);
	saved->madvise = READ_ONCE(huge_anon_orders_madvise);
	saved->inherit = READ_ONCE(huge_anon_orders_inherit);
	if (kunit_add_action_or_reset(test, khuge_test_orders_restore, saved))
		return false;
	WRITE_ONCE(huge_anon_orders_always, always);
	WRITE_ONCE(huge_anon_orders_madvise, madvise);
	WRITE_ONCE(huge_anon_orders_inherit, 0);
	return true;
}

static void khuge_test_mm_free(void *arg)
{
	mmput(arg);
}

static int khuge_test_select_4k(struct mm_struct *mm)
{
	pgd_t *native_pgd = mm->pgd;
	pgd_t *new_pgd;

	mm->context.flags |= MMCF_USER_4K;
	new_pgd = pgd_alloc(mm);
	mm->context.flags &= ~MMCF_USER_4K;
	if (!new_pgd)
		return -ENOMEM;
	pgd_free(mm, native_pgd);
	mm->pgd = new_pgd;
	mm->context.flags |= MMCF_USER_4K;
	return 0;
}

static struct vm_area_struct *khuge_test_vma(struct kunit *test,
					     unsigned long base,
					     unsigned long len)
{
	vm_flags_t flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct vm_area_struct *vma;
	struct mm_struct *mm;
	int ret;

	mm = mm_alloc();
	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, khuge_test_mm_free, mm))
		return NULL;
	if (khuge_test_select_4k(mm))
		return NULL;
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

static struct collapse_control *khuge_test_cc(struct kunit *test, bool forced)
{
	struct collapse_control *cc;

	cc = kunit_kzalloc(test, sizeof(*cc), GFP_KERNEL);
	if (!cc)
		return NULL;
	nodes_setall(cc->alloc_nmask);
	if (forced) {
		cc->policy.pmd.max_ptes_none = HPAGE_PMD_NR;
		cc->policy.pmd.max_ptes_swap = HPAGE_PMD_NR;
		cc->policy.pmd.max_ptes_shared = HPAGE_PMD_NR;
		cc->policy.anon_skip_lazyfree = false;
		cc->policy.anon_require_referenced = false;
		cc->policy.gfp = GFP_TRANSHUGE;
		cc->policy.tva_type = TVA_FORCED_COLLAPSE;
	} else {
		cc->policy.pmd.max_ptes_none = COLLAPSE_MAX_PTES_LIMIT;
		cc->policy.pmd.max_ptes_swap = 0;
		cc->policy.pmd.max_ptes_shared = 0;
		cc->policy.anon_skip_lazyfree = true;
		cc->policy.anon_require_referenced = true;
		cc->policy.gfp = GFP_TRANSHUGE_LIGHT;
		cc->policy.tva_type = TVA_KHUGEPAGED;
	}
	return cc;
}

static bool khuge_test_fault_write(struct vm_area_struct *vma,
				   unsigned long addr, u8 pattern)
{
	struct mm_struct *mm = vma->vm_mm;
	vm_fault_t fault;
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep, entry;
	bool ok = false;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE,
				NULL);
	if (!(fault & VM_FAULT_ERROR)) {
		pmd = mm_find_pmd(mm, addr);
		if (pmd && pmd_table(*pmd)) {
			ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
			if (ptep) {
				entry = ptep_get(ptep);
				if (pte_present(entry)) {
					memset(phys_to_virt(pte_phys_mm(mm, entry)),
					       pattern, SZ_4K);
					ok = true;
				}
				pte_unmap_unlock(ptep, ptl);
			}
		}
	}
	mmap_read_unlock(mm);
	return ok;
}

static bool khuge_test_clear_all_young(struct vm_area_struct *vma,
				       unsigned long base)
{
	struct mm_struct *mm = vma->vm_mm;
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *start;
	unsigned int i;
	bool ok = false;

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, base);
	if (pmd && pmd_table(*pmd)) {
		start = pte_offset_map_lock(mm, pmd, base, &ptl);
		if (start) {
			for (i = 0; i < BLOCK_PTES; i++) {
				unsigned long addr = base + i * SZ_4K;
				pte_t entry = ptep_get(start + i);

				if (!pte_present(entry))
					continue;
				entry = ptep_clear_flush(vma, addr, start + i);
				set_pte_at(mm, addr, start + i, pte_mkold(entry));
			}
			pte_unmap_unlock(start, ptl);
			ok = true;
		}
	}
	mmap_read_unlock(mm);
	return ok;
}

static bool khuge_test_check_byte(struct mm_struct *mm, unsigned long addr,
				  u8 expected)
{
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep, entry;
	bool ok = false;

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, addr);
	if (pmd && pmd_table(*pmd)) {
		ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
		if (ptep) {
			entry = ptep_get(ptep);
			if (pte_present(entry))
				ok = !memchr_inv(phys_to_virt(pte_phys_mm(mm, entry)),
						 expected, SZ_4K);
			pte_unmap_unlock(ptep, ptl);
		}
	}
	mmap_read_unlock(mm);
	return ok;
}

/*
 * Simulate MADV_DONTNEED clearing the final mapped PTEs between
 * collapse_scan_subpage_pmd() and collapse_subpage_pmd() under MADV_COLLAPSE:
 * an all-pte_none table must be refused rather than collapsed into a newly
 * populated 2 MiB block.
 */
static void user_subpage_collapse_empty_table_test(struct kunit *test)
{
	struct vm_area_struct *vma = khuge_test_vma(test, KHUGE_TEST_VA, SZ_2M);
	struct collapse_control *cc = khuge_test_cc(test, true);
	enum scan_result scan_res, res;
	struct mm_struct *mm;
	pmd_t *pmd;

	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_NOT_NULL(test, cc);
	mm = vma->vm_mm;
	KUNIT_ASSERT_TRUE(test, khuge_test_set_orders(test, 0, 0));

	/* Fault one page, then zap only the first 1 MiB so the table stays. */
	KUNIT_ASSERT_TRUE(test, khuge_test_fault_write(vma, KHUGE_TEST_VA, 0x5a));
	mmap_read_lock(mm);
	zap_vma_range(vma, KHUGE_TEST_VA, SZ_1M);
	scan_res = collapse_scan_subpage_pmd(vma, KHUGE_TEST_VA, cc);
	mmap_read_unlock(mm);

	KUNIT_ASSERT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
	KUNIT_EXPECT_EQ(test, scan_res, SCAN_NO_PTE_TABLE);
	pmd = mm_find_pmd(mm, KHUGE_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, pmd);
	KUNIT_ASSERT_TRUE(test, pmd_table(*pmd));

	res = collapse_subpage_pmd(mm, KHUGE_TEST_VA, cc);
	KUNIT_EXPECT_EQ(test, res, SCAN_NO_PTE_TABLE);
	pmd = mm_find_pmd(mm, KHUGE_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, pmd);
	KUNIT_EXPECT_TRUE(test, pmd_table(*pmd));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
}

/*
 * Simulate aging clearing pte_young between collapse_scan_subpage_pmd() and
 * collapse_subpage_pmd() under khugepaged: anon_require_referenced must be
 * re-checked under write lock so cold tables are not collapsed.
 */
static void user_subpage_collapse_unreferenced_test(struct kunit *test)
{
	struct vm_area_struct *vma = khuge_test_vma(test, KHUGE_TEST_VA, SZ_2M);
	struct collapse_control *cc = khuge_test_cc(test, false);
	enum scan_result scan_res, res;
	struct mm_struct *mm;
	pmd_t *pmd;
	long nr;

	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_NOT_NULL(test, cc);
	mm = vma->vm_mm;
	KUNIT_ASSERT_TRUE(test, khuge_test_set_orders(test, 0, 0));

	KUNIT_ASSERT_TRUE(test, khuge_test_fault_write(vma, KHUGE_TEST_VA, 0x3c));
	KUNIT_ASSERT_TRUE(test, khuge_test_fault_write(vma, KHUGE_TEST_VA + SZ_1M, 0x69));
	nr = get_mm_counter_sum(mm, MM_ANONPAGES);
	KUNIT_ASSERT_GT(test, nr, 0L);
	KUNIT_ASSERT_LT(test, nr, 512L);

	/* Allow khugepaged policy on this VMA after the 4K table exists. */
	KUNIT_ASSERT_TRUE(test, khuge_test_set_orders(test,
						      BIT(get_order(SZ_2M)), 0));
	KUNIT_ASSERT_TRUE(test, khuge_test_clear_all_young(vma, KHUGE_TEST_VA));

	mmap_read_lock(mm);
	scan_res = collapse_scan_subpage_pmd(vma, KHUGE_TEST_VA, cc);
	mmap_read_unlock(mm);
	KUNIT_EXPECT_EQ(test, scan_res, SCAN_LACK_REFERENCED_PAGE);

	res = collapse_subpage_pmd(mm, KHUGE_TEST_VA, cc);
	KUNIT_EXPECT_EQ(test, res, SCAN_LACK_REFERENCED_PAGE);
	pmd = mm_find_pmd(mm, KHUGE_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, pmd);
	KUNIT_EXPECT_TRUE(test, pmd_table(*pmd));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), nr);
	if (pmd_table(*pmd)) {
		KUNIT_EXPECT_TRUE(test, khuge_test_check_byte(mm, KHUGE_TEST_VA, 0x3c));
		KUNIT_EXPECT_TRUE(test, khuge_test_check_byte(mm, KHUGE_TEST_VA + SZ_1M, 0x69));
	}
}

/*
 * Positive control: with at least one young PTE, khugepaged policy collapses
 * the 4K table into a 2 MiB block and preserves page contents.
 */
static void user_subpage_collapse_referenced_succeeds_test(struct kunit *test)
{
	struct vm_area_struct *vma = khuge_test_vma(test, KHUGE_TEST_VA, SZ_2M);
	struct collapse_control *cc = khuge_test_cc(test, false);
	enum scan_result scan_res, res;
	struct mm_struct *mm;
	pmd_t *pmd;
	void *data;

	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_NOT_NULL(test, cc);
	mm = vma->vm_mm;
	KUNIT_ASSERT_TRUE(test, khuge_test_set_orders(test, 0, 0));

	KUNIT_ASSERT_TRUE(test, khuge_test_fault_write(vma, KHUGE_TEST_VA, 0x3c));
	KUNIT_ASSERT_TRUE(test, khuge_test_fault_write(vma, KHUGE_TEST_VA + SZ_1M, 0x69));
	KUNIT_ASSERT_TRUE(test, khuge_test_set_orders(test,
						      BIT(get_order(SZ_2M)), 0));

	mmap_read_lock(mm);
	scan_res = collapse_scan_subpage_pmd(vma, KHUGE_TEST_VA, cc);
	mmap_read_unlock(mm);
	KUNIT_EXPECT_EQ(test, scan_res, SCAN_SUCCEED);

	res = collapse_subpage_pmd(mm, KHUGE_TEST_VA, cc);
	KUNIT_ASSERT_EQ(test, res, SCAN_SUCCEED);
	pmd = mm_find_pmd(mm, KHUGE_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, pmd);
	KUNIT_ASSERT_TRUE(test, pmd_trans_huge(*pmd));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 512L);
	data = page_address(pmd_page(*pmd));
	KUNIT_EXPECT_NULL(test, memchr_inv(data, 0x3c, SZ_4K));
	KUNIT_EXPECT_NULL(test, memchr_inv(data + SZ_1M, 0x69, SZ_4K));
	KUNIT_EXPECT_NULL(test, memchr_inv(data + SZ_4K, 0, SZ_1M - SZ_4K));
}

static struct kunit_case user_subpage_khugepaged_test_cases[] = {
	KUNIT_CASE(user_subpage_collapse_empty_table_test),
	KUNIT_CASE(user_subpage_collapse_unreferenced_test),
	KUNIT_CASE(user_subpage_collapse_referenced_succeeds_test),
	{}
};

static struct kunit_suite user_subpage_khugepaged_test_suite = {
	.name = "user-subpage-khugepaged",
	.test_cases = user_subpage_khugepaged_test_cases,
};

kunit_test_suite(user_subpage_khugepaged_test_suite);
