// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for per-page hwpoison handling during large anonymous subpage
 * folio splits in try_to_migrate_subpage().
 */

#include <kunit/test.h>
#include <linux/pgalloc.h>

#define SUBPAGE_RMAP_TEST_VA	0x20000000UL

struct sr_test_thp_state {
	unsigned long always;
	unsigned long madvise;
};

static void sr_test_mm_free(void *arg)
{
	mmput(arg);
}

static void sr_test_restore_thp(void *arg)
{
	struct sr_test_thp_state *st = arg;

	WRITE_ONCE(huge_anon_orders_always, st->always);
	WRITE_ONCE(huge_anon_orders_madvise, st->madvise);
}

static void sr_test_clear_hwpoison(void *arg)
{
	struct page *page = arg;
	struct folio *folio = page_folio(page);

	if (folio_test_large(folio))
		folio_clear_has_hwpoisoned(folio);
	ClearPageHWPoison(page);
}

static void sr_test_page_put(void *arg)
{
	put_page(arg);
}

static int sr_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *sr_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, sr_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && sr_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *sr_test_vma(struct mm_struct *mm,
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

static bool sr_test_fault(struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	vm_fault_t fault;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, FAULT_FLAG_REMOTE | FAULT_FLAG_WRITE,
				NULL);
	mmap_read_unlock(mm);
	return !(fault & (VM_FAULT_ERROR | VM_FAULT_RETRY));
}

static bool sr_test_read_pte(struct mm_struct *mm, unsigned long addr,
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

static struct folio *sr_test_alloc_contpte(struct kunit *test,
					   struct mm_struct **mm_out)
{
	struct sr_test_thp_state *st;
	struct vm_area_struct *vma;
	struct mm_struct *mm;
	struct folio *folio;
	unsigned int order;
	pte_t pte;

	mm = sr_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	order = mm_subpage_contpte_order(mm);
	if (!order) {
		kunit_skip(test, "contpte size does not exceed host PAGE_SIZE");
		return NULL;
	}

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	st->always = READ_ONCE(huge_anon_orders_always);
	st->madvise = READ_ONCE(huge_anon_orders_madvise);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sr_test_restore_thp,
						  st),
			0);
	WRITE_ONCE(huge_anon_orders_always, BIT(order));
	WRITE_ONCE(huge_anon_orders_madvise, 0);

	vma = sr_test_vma(mm, SUBPAGE_RMAP_TEST_VA, PAGE_SIZE << order);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	KUNIT_ASSERT_TRUE(test, sr_test_fault(vma, SUBPAGE_RMAP_TEST_VA));
	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));
	folio = page_folio(pfn_to_page(PHYS_PFN(pte_phys_mm(mm, pte))));
	KUNIT_ASSERT_EQ(test, folio_order(folio), order);
	*mm_out = mm;
	return folio;
}

/*
 * Splitting a large anonymous subpage folio with a poisoned head page must
 * succeed, convert all 4K PTEs backed by the head page to hwpoison entries,
 * and keep healthy sibling pages mapped.
 */
static void subpage_rmap_split_hwpoison_head_page(struct kunit *test)
{
	struct mm_struct *mm = NULL;
	struct folio *folio;
	struct page *head, *sibling;
	softleaf_t entry;
	pte_t pte;
	int ret;

	if (PAGE_SHIFT <= 12) {
		kunit_skip(test, "requires a native page larger than 4K");
		return;
	}

	folio = sr_test_alloc_contpte(test, &mm);
	if (!folio)
		return;

	head = &folio->page;
	sibling = folio_page(folio, 2);
	get_page(head);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sr_test_page_put, head),
			0);
	lru_add_drain_all();

	SetPageHWPoison(head);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sr_test_clear_hwpoison,
						  head),
			0);
	folio_set_has_hwpoisoned(folio);

	folio_lock(folio);
	ret = split_huge_page_to_order(head, 0);
	folio_unlock(page_folio(head));

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, folio_test_large(page_folio(head)));

	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA, &pte));
	KUNIT_EXPECT_FALSE(test, pte_present(pte));
	if (!pte_present(pte)) {
		entry = softleaf_from_pte(pte);
		KUNIT_EXPECT_TRUE(test, softleaf_is_hwpoison(entry));
		if (softleaf_is_hwpoison(entry))
			KUNIT_EXPECT_EQ(test, softleaf_to_pfn(entry),
					page_to_pfn(head));
	}

	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA + SZ_4K,
					   &pte));
	KUNIT_EXPECT_FALSE(test, pte_present(pte));
	if (!pte_present(pte)) {
		entry = softleaf_from_pte(pte);
		KUNIT_EXPECT_TRUE(test, softleaf_is_hwpoison(entry));
		if (softleaf_is_hwpoison(entry))
			KUNIT_EXPECT_EQ(test, softleaf_to_pfn(entry),
					page_to_pfn(head));
	}

	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA +
					   2 * PAGE_SIZE, &pte));
	KUNIT_EXPECT_TRUE(test, pte_present(pte));
	if (pte_present(pte))
		KUNIT_EXPECT_EQ(test, PHYS_PFN(pte_phys_mm(mm, pte)),
				page_to_pfn(sibling));
}

/*
 * Splitting a large anonymous subpage folio with a poisoned tail page must
 * install hwpoison entries for all 4K PTEs backed by that tail page instead
 * of remapping the poisoned page back as present, while keeping healthy pages
 * mapped.
 */
static void subpage_rmap_split_hwpoison_tail_page(struct kunit *test)
{
	struct mm_struct *mm = NULL;
	struct folio *folio;
	struct page *head, *tail;
	softleaf_t entry;
	pte_t pte;
	int ret;

	if (PAGE_SHIFT <= 12) {
		kunit_skip(test, "requires a native page larger than 4K");
		return;
	}

	folio = sr_test_alloc_contpte(test, &mm);
	if (!folio)
		return;

	head = &folio->page;
	tail = folio_page(folio, 2);
	get_page(tail);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sr_test_page_put, tail),
			0);
	lru_add_drain_all();

	SetPageHWPoison(tail);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sr_test_clear_hwpoison,
						  tail),
			0);
	folio_set_has_hwpoisoned(folio);

	folio_lock(folio);
	ret = split_huge_page_to_order(tail, 0);
	folio_unlock(page_folio(tail));

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, folio_test_large(page_folio(tail)));

	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA +
					   2 * PAGE_SIZE, &pte));
	KUNIT_EXPECT_FALSE(test, pte_present(pte));
	if (!pte_present(pte)) {
		entry = softleaf_from_pte(pte);
		KUNIT_EXPECT_TRUE(test, softleaf_is_hwpoison(entry));
		if (softleaf_is_hwpoison(entry))
			KUNIT_EXPECT_EQ(test, softleaf_to_pfn(entry),
					page_to_pfn(tail));
	}

	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA +
					   2 * PAGE_SIZE + SZ_4K, &pte));
	KUNIT_EXPECT_FALSE(test, pte_present(pte));
	if (!pte_present(pte)) {
		entry = softleaf_from_pte(pte);
		KUNIT_EXPECT_TRUE(test, softleaf_is_hwpoison(entry));
		if (softleaf_is_hwpoison(entry))
			KUNIT_EXPECT_EQ(test, softleaf_to_pfn(entry),
					page_to_pfn(tail));
	}

	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_present(pte));
	if (pte_present(pte))
		KUNIT_EXPECT_EQ(test, PHYS_PFN(pte_phys_mm(mm, pte)),
				page_to_pfn(head));
}

/*
 * Splitting a healthy large anonymous subpage folio must keep all native
 * pages mapped as present 4K PTEs backed by their original PFNs.
 */
static void subpage_rmap_split_healthy_contpte_stays_mapped(struct kunit *test)
{
	struct mm_struct *mm = NULL;
	struct folio *folio;
	struct page *head, *tail;
	pte_t pte;
	int ret;

	if (PAGE_SHIFT <= 12) {
		kunit_skip(test, "requires a native page larger than 4K");
		return;
	}

	folio = sr_test_alloc_contpte(test, &mm);
	if (!folio)
		return;

	head = &folio->page;
	tail = folio_page(folio, 2);
	get_page(head);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sr_test_page_put, head),
			0);
	lru_add_drain_all();

	folio_lock(folio);
	ret = split_huge_page_to_order(head, 0);
	folio_unlock(page_folio(head));

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, folio_test_large(page_folio(head)));

	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_present(pte));
	if (pte_present(pte))
		KUNIT_EXPECT_EQ(test, PHYS_PFN(pte_phys_mm(mm, pte)),
				page_to_pfn(head));

	KUNIT_ASSERT_TRUE(test,
			  sr_test_read_pte(mm, SUBPAGE_RMAP_TEST_VA +
					   2 * PAGE_SIZE, &pte));
	KUNIT_EXPECT_TRUE(test, pte_present(pte));
	if (pte_present(pte))
		KUNIT_EXPECT_EQ(test, PHYS_PFN(pte_phys_mm(mm, pte)),
				page_to_pfn(tail));
}

static struct kunit_case user_subpage_rmap_cases[] = {
	KUNIT_CASE(subpage_rmap_split_hwpoison_head_page),
	KUNIT_CASE(subpage_rmap_split_hwpoison_tail_page),
	KUNIT_CASE(subpage_rmap_split_healthy_contpte_stays_mapped),
	{}
};

static struct kunit_suite user_subpage_rmap_suite = {
	.name = "user-subpage-rmap",
	.test_cases = user_subpage_rmap_cases,
};

kunit_test_suite(user_subpage_rmap_suite);
