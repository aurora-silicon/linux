// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for coarse-granule batch unmap, anonymous exclusivity, and
 * hwpoison handling in mm/rmap.c.
 */

#include <kunit/test.h>
#include <linux/pgalloc.h>

#define RMAP_TEST_VA	0x10000000UL

static void rmap_test_mm_free(void *arg)
{
	mmput(arg);
}

static void rmap_test_folio_put(void *arg)
{
	folio_put(arg);
}

static int rmap_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *rmap_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, rmap_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && rmap_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *rmap_test_vma(struct mm_struct *mm,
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

#if defined(CONFIG_MIGRATION) || defined(CONFIG_SWAP)
static bool rmap_test_fault(struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	vm_fault_t fault;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE,
				NULL);
	mmap_read_unlock(mm);
	return !(fault & (VM_FAULT_ERROR | VM_FAULT_RETRY));
}
#endif /* CONFIG_MIGRATION || CONFIG_SWAP */

static bool rmap_test_read_pte(struct mm_struct *mm, unsigned long addr,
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

#if defined(CONFIG_MIGRATION) || defined(CONFIG_SWAP)
static struct folio *rmap_test_get_folio(struct vm_area_struct *vma,
					 unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	struct folio *folio;
	pte_t pte;

	if (!rmap_test_read_pte(mm, addr, &pte) || !pte_present(pte))
		return NULL;
	folio = page_folio(pfn_to_page(PHYS_PFN(pte_phys_mm(mm, pte))));
	folio_get(folio);
	return folio;
}

static bool rmap_test_wrprotect(struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep;
	bool ok = false;

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, addr);
	if (pmd && !pmd_none(*pmd) && !pmd_trans_huge(*pmd)) {
		ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
		if (ptep) {
			ptep_set_wrprotect(mm, addr, ptep);
			pte_unmap_unlock(ptep, ptl);
			ok = true;
		}
	}
	mmap_read_unlock(mm);
	return ok;
}
#endif /* CONFIG_MIGRATION || CONFIG_SWAP */

static void rmap_coarse_unmap_pte_batch(struct kunit *test)
{
	unsigned int order, span = SZ_64K / PAGE_SIZE;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *folio;
	struct page_vma_mapped_walk pvmw;
	spinlock_t *ptl; /* PTE lock */
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep, entry, pte0, pte1;
	unsigned int batch = 0;
	bool mapped = false;
	int err;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	order = get_order(2 * SZ_64K);
	mm = rmap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = rmap_test_vma(mm, RMAP_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	mmap_read_lock(mm);
	err = anon_vma_prepare(vma);
	mmap_read_unlock(mm);
	KUNIT_ASSERT_EQ(test, err, 0);

	folio = folio_alloc(GFP_KERNEL | __GFP_ZERO, order);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rmap_test_folio_put, folio),
			0);
	__folio_mark_uptodate(folio);

	mmap_read_lock(mm);
	pgd = pgd_offset(mm, RMAP_TEST_VA);
	p4d = p4d_alloc(mm, pgd, RMAP_TEST_VA);
	pud = p4d ? pud_alloc(mm, p4d, RMAP_TEST_VA) : NULL;
	pmd = pud ? pmd_alloc(mm, pud, RMAP_TEST_VA) : NULL;
	if (pmd && !pte_alloc(mm, pmd)) {
		ptep = pte_offset_map_lock(mm, pmd, RMAP_TEST_VA, &ptl);
		if (ptep) {
			entry = pte_mkyoung(mk_pte(&folio->page, vma->vm_page_prot));
			entry = pte_mkwrite(entry, vma);
			folio_ref_add(folio, 2 * span);
			folio_add_new_anon_rmap(folio, vma, RMAP_TEST_VA,
						RMAP_EXCLUSIVE);
			folio_clear_swapbacked(folio);
			set_ptes(mm, RMAP_TEST_VA, ptep, entry, 2);
			add_mm_counter(mm, MM_ANONPAGES, 2);
			pvmw = (struct page_vma_mapped_walk) {
				.vma = vma,
				.address = RMAP_TEST_VA,
				.pte = ptep,
			};
			batch = folio_unmap_pte_batch(folio, &pvmw, 0, ptep_get(ptep));
			pte_unmap_unlock(ptep, ptl);
			mapped = true;
		}
	}
	mmap_read_unlock(mm);

	KUNIT_ASSERT_TRUE(test, mapped);
	KUNIT_EXPECT_EQ(test, batch, 2U);

	folio_lock(folio);
	try_to_unmap(folio, TTU_SYNC);
	folio_unlock(folio);

	KUNIT_ASSERT_TRUE(test, rmap_test_read_pte(mm, RMAP_TEST_VA, &pte0));
	KUNIT_ASSERT_TRUE(test, rmap_test_read_pte(mm, RMAP_TEST_VA + SZ_64K, &pte1));
	KUNIT_EXPECT_TRUE(test, pte_none(pte0));
	KUNIT_EXPECT_TRUE(test, pte_none(pte1));
	KUNIT_EXPECT_EQ(test, folio_mapcount(folio), 0);
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
	KUNIT_EXPECT_EQ(test, folio_ref_count(folio), 1);
}

#ifdef CONFIG_MIGRATION
static void rmap_coarse_migrate_page0_excl_tail_shared(struct kunit *test)
{
	unsigned int i, span = SZ_64K / PAGE_SIZE;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *folio;
	softleaf_t entry;
	pte_t pte;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	mm = rmap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = rmap_test_vma(mm, RMAP_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_TRUE(test, rmap_test_fault(vma, RMAP_TEST_VA));

	folio = rmap_test_get_folio(vma, RMAP_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rmap_test_folio_put, folio),
			0);
	KUNIT_ASSERT_EQ(test, folio_size(folio), (size_t)SZ_64K);
	KUNIT_ASSERT_TRUE(test, rmap_test_wrprotect(vma, RMAP_TEST_VA));

	/* Page 0 stays exclusive while trailing native page 2 is already shared. */
	ClearPageAnonExclusive(folio_page(folio, 2));

	folio_lock(folio);
	try_to_migrate(folio, TTU_SYNC);
	folio_unlock(folio);

	KUNIT_ASSERT_TRUE(test, rmap_test_read_pte(mm, RMAP_TEST_VA, &pte));
	KUNIT_ASSERT_FALSE(test, pte_present(pte));
	entry = softleaf_from_pte(pte);
	KUNIT_ASSERT_TRUE(test, softleaf_is_migration(entry));
	KUNIT_EXPECT_FALSE(test, softleaf_is_migration_read_exclusive(entry));
	KUNIT_EXPECT_TRUE(test, softleaf_is_migration_read(entry));
	for (i = 0; i < span; i++)
		KUNIT_EXPECT_FALSE(test, PageAnonExclusive(folio_page(folio, i)));

	folio_lock(folio);
	remove_migration_ptes(folio, folio, 0);
	folio_unlock(folio);

	KUNIT_ASSERT_TRUE(test, rmap_test_read_pte(mm, RMAP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_present(pte));
	KUNIT_EXPECT_FALSE(test, pte_write(pte));
}

static void rmap_coarse_migrate_page0_shared_tail_excl(struct kunit *test)
{
	unsigned int i, span = SZ_64K / PAGE_SIZE;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *folio;
	softleaf_t entry;
	pte_t pte;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	mm = rmap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = rmap_test_vma(mm, RMAP_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_TRUE(test, rmap_test_fault(vma, RMAP_TEST_VA));

	folio = rmap_test_get_folio(vma, RMAP_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rmap_test_folio_put, folio),
			0);
	KUNIT_ASSERT_EQ(test, folio_size(folio), (size_t)SZ_64K);
	KUNIT_ASSERT_TRUE(test, rmap_test_wrprotect(vma, RMAP_TEST_VA));

	/* Page 0 is shared while trailing native page 2 remains exclusive. */
	for (i = 0; i < span; i++) {
		if (i != 2)
			ClearPageAnonExclusive(folio_page(folio, i));
	}

	/* Pinning the folio must block sharing trailing exclusive page 2. */
	KUNIT_ASSERT_EQ(test, try_grab_folio(folio, 1, FOLL_PIN), 0);
	folio_lock(folio);
	try_to_migrate(folio, TTU_SYNC);
	folio_unlock(folio);
	unpin_folio(folio);

	KUNIT_ASSERT_TRUE(test, rmap_test_read_pte(mm, RMAP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_present(pte));
	KUNIT_EXPECT_TRUE(test, PageAnonExclusive(folio_page(folio, 2)));

	/* Once unpinned, migration must share trailing page 2 and emit non-exclusive PTE. */
	folio_lock(folio);
	try_to_migrate(folio, TTU_SYNC);
	folio_unlock(folio);

	KUNIT_ASSERT_TRUE(test, rmap_test_read_pte(mm, RMAP_TEST_VA, &pte));
	KUNIT_ASSERT_FALSE(test, pte_present(pte));
	entry = softleaf_from_pte(pte);
	KUNIT_ASSERT_TRUE(test, softleaf_is_migration(entry));
	KUNIT_EXPECT_FALSE(test, softleaf_is_migration_read_exclusive(entry));
	for (i = 0; i < span; i++)
		KUNIT_EXPECT_FALSE(test, PageAnonExclusive(folio_page(folio, i)));

	folio_lock(folio);
	remove_migration_ptes(folio, folio, 0);
	folio_unlock(folio);
}

#ifdef CONFIG_MEMORY_FAILURE
static void rmap_test_clear_hwpoison(void *arg)
{
	ClearPageHWPoison(arg);
}

static void rmap_coarse_migrate_trailing_hwpoison(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *folio;
	struct page *poison_page;
	softleaf_t entry;
	pte_t pte;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	mm = rmap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = rmap_test_vma(mm, RMAP_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_TRUE(test, rmap_test_fault(vma, RMAP_TEST_VA));

	folio = rmap_test_get_folio(vma, RMAP_TEST_VA);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rmap_test_folio_put, folio),
			0);
	KUNIT_ASSERT_EQ(test, folio_size(folio), (size_t)SZ_64K);

	poison_page = folio_page(folio, 2);
	SetPageHWPoison(poison_page);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rmap_test_clear_hwpoison,
						  poison_page),
			0);

	folio_lock(folio);
	try_to_migrate(folio, TTU_SYNC);
	folio_unlock(folio);

	KUNIT_ASSERT_TRUE(test, rmap_test_read_pte(mm, RMAP_TEST_VA, &pte));
	KUNIT_ASSERT_FALSE(test, pte_present(pte));
	entry = softleaf_from_pte(pte);
	KUNIT_EXPECT_TRUE(test, softleaf_is_hwpoison(entry));
	KUNIT_EXPECT_EQ(test, softleaf_to_pfn(entry), page_to_pfn(poison_page));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
}
#endif /* CONFIG_MEMORY_FAILURE */
#endif /* CONFIG_MIGRATION */

#ifdef CONFIG_SWAP
static void rmap_coarse_swap_mixed_excl(struct kunit *test)
{
	unsigned int mode, i, span = SZ_64K / PAGE_SIZE;

	if (PAGE_SIZE >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}
	if (!total_swap_pages) {
		kunit_skip(test, "requires active swap device");
		return;
	}

	/*
	 * mode 0: page 0 exclusive, page 2 shared -> must NOT set PTE_SWP_EXCLUSIVE
	 * mode 1: page 0 shared, page 2 exclusive -> must clear page 2 and NOT set exclusive
	 * mode 2: all native pages exclusive -> must clear all and set PTE_SWP_EXCLUSIVE
	 */
	for (mode = 0; mode < 3; mode++) {
		struct mm_struct *mm = rmap_test_mm(test, 16);
		struct vm_area_struct *vma;
		struct folio *folio;
		softleaf_t entry;
		pte_t pte;
		int err;

		KUNIT_ASSERT_NOT_NULL(test, mm);
		vma = rmap_test_vma(mm, RMAP_TEST_VA, SZ_64K);
		KUNIT_ASSERT_NOT_NULL(test, vma);
		KUNIT_ASSERT_TRUE(test, rmap_test_fault(vma, RMAP_TEST_VA));

		folio = rmap_test_get_folio(vma, RMAP_TEST_VA);
		KUNIT_ASSERT_NOT_NULL(test, folio);
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test, rmap_test_folio_put,
							  folio),
				0);
		KUNIT_ASSERT_EQ(test, folio_size(folio), (size_t)SZ_64K);
		KUNIT_ASSERT_TRUE(test, rmap_test_wrprotect(vma, RMAP_TEST_VA));

		if (mode == 0) {
			ClearPageAnonExclusive(folio_page(folio, 2));
		} else if (mode == 1) {
			for (i = 0; i < span; i++) {
				if (i != 2)
					ClearPageAnonExclusive(folio_page(folio, i));
			}
		}

		folio_lock(folio);
		err = folio_alloc_swap(folio);
		if (!err)
			try_to_unmap(folio, TTU_SYNC);
		folio_unlock(folio);
		KUNIT_ASSERT_EQ(test, err, 0);

		KUNIT_ASSERT_TRUE(test, rmap_test_read_pte(mm, RMAP_TEST_VA, &pte));
		KUNIT_ASSERT_FALSE(test, pte_present(pte));
		entry = softleaf_from_pte(pte);
		KUNIT_ASSERT_TRUE(test, softleaf_is_swap(entry));
		KUNIT_EXPECT_EQ_MSG(test, pte_swp_exclusive(pte), mode == 2,
				    "mode=%u", mode);
		for (i = 0; i < span; i++)
			KUNIT_EXPECT_FALSE_MSG(test,
					       PageAnonExclusive(folio_page(folio, i)),
					       "mode=%u page=%u", mode, i);
	}
}
#endif /* CONFIG_SWAP */

static struct kunit_case user_subpage_rmap_batch_test_cases[] = {
	KUNIT_CASE(rmap_coarse_unmap_pte_batch),
#ifdef CONFIG_MIGRATION
	KUNIT_CASE(rmap_coarse_migrate_page0_excl_tail_shared),
	KUNIT_CASE(rmap_coarse_migrate_page0_shared_tail_excl),
#ifdef CONFIG_MEMORY_FAILURE
	KUNIT_CASE(rmap_coarse_migrate_trailing_hwpoison),
#endif
#endif
#ifdef CONFIG_SWAP
	KUNIT_CASE(rmap_coarse_swap_mixed_excl),
#endif
	{}
};

static struct kunit_suite user_subpage_rmap_batch_test_suite = {
	.name = "user-subpage-rmap-batch",
	.test_cases = user_subpage_rmap_batch_test_cases,
};

kunit_test_suite(user_subpage_rmap_batch_test_suite);
