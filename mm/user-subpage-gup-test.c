// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for zero-page long-term unsharing and coarse-granule
 * anonymous exclusivity checks in follow_subpage_fragment().
 */

#include <kunit/test.h>
#include <linux/pgalloc.h>

#define GUP_TEST_VA	0x10000000UL

struct gup_test_frag_holder {
	struct user_page_fragment frag;
	bool active;
};

static void gup_test_mm_free(void *arg)
{
	mmput(arg);
}

static void gup_test_folio_put(void *arg)
{
	folio_put(arg);
}

static void gup_test_frag_release(void *arg)
{
	struct gup_test_frag_holder *h = arg;

	if (h->active) {
		release_user_fragments(&h->frag, 1, false);
		h->active = false;
	}
}

static int gup_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *gup_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, gup_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && gup_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *gup_test_vma(struct mm_struct *mm,
					   unsigned long base,
					   unsigned long len,
					   vm_flags_t flags)
{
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

static bool gup_test_fault(struct vm_area_struct *vma, unsigned long addr,
			   bool write)
{
	struct mm_struct *mm = vma->vm_mm;
	unsigned int flags = FAULT_FLAG_REMOTE | (write ? FAULT_FLAG_WRITE : 0);
	vm_fault_t fault;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, flags, NULL);
	mmap_read_unlock(mm);
	return !(fault & (VM_FAULT_ERROR | VM_FAULT_RETRY));
}

static bool gup_test_read_pte(struct mm_struct *mm, unsigned long addr,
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

static bool gup_test_wrprotect(struct vm_area_struct *vma, unsigned long addr)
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
			pte_t pte = ptep_get(ptep);

			if (pte_present(pte)) {
				set_pte_at(mm, addr, ptep, pte_wrprotect(pte));
				ok = true;
			}
			pte_unmap_unlock(ptep, ptl);
		}
	}
	mmap_read_unlock(mm);
	return ok;
}

/*
 * A long-term read pin on a 4K subpage zero-page mapping in a COW VMA must
 * unshare into a private exclusive anonymous slot, matching follow_page_pte().
 */
static void gup_4k_zero_page_longterm_unshares(struct kunit *test)
{
	vm_flags_t cow_flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct gup_test_frag_holder *h;
	struct vm_area_struct *vma;
	struct mm_struct *mm;
	pte_t pte;
	long ret;

	if (PAGE_SHIFT <= 12) {
		kunit_skip(test, "requires a native page larger than 4K");
		return;
	}

	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_frag_release,
						  h),
			0);

	mm = gup_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = gup_test_vma(mm, GUP_TEST_VA, PAGE_SIZE, cow_flags);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, gup_test_fault(vma, GUP_TEST_VA, false));
	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));
	KUNIT_ASSERT_TRUE(test, is_zero_pfn(pte_pfn(pte)));
	KUNIT_ASSERT_FALSE(test, pte_write(pte));

	ret = pin_user_fragments_remote(mm, GUP_TEST_VA, SZ_4K, FOLL_LONGTERM,
					&h->frag, 1);
	if (ret > 0)
		h->active = true;
	KUNIT_ASSERT_EQ(test, ret, 1L);

	KUNIT_EXPECT_FALSE(test, is_zero_folio(h->frag.folio));
	KUNIT_EXPECT_NOT_NULL(test, h->frag.subpage);
	if (h->frag.subpage) {
		KUNIT_EXPECT_TRUE(test, mm_subpage_is_exclusive(h->frag.subpage));
		KUNIT_EXPECT_EQ(test, mm_subpage_pincount(h->frag.subpage), 1U);
	}
	KUNIT_EXPECT_PTR_EQ(test,
			    memchr_inv(folio_address(h->frag.folio) +
				       h->frag.offset, 0, h->frag.length),
			    NULL);

	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	KUNIT_EXPECT_FALSE(test, is_zero_pfn(pte_pfn(pte)));
	KUNIT_EXPECT_FALSE(test, pte_write(pte));

	/*
	 * A subsequent write fault must reuse the unshared exclusive slot so
	 * the long-term pin stays coherent with userspace writes.
	 */
	KUNIT_ASSERT_TRUE(test, gup_test_fault(vma, GUP_TEST_VA, true));
	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_write(pte));
	if (h->frag.subpage)
		KUNIT_EXPECT_EQ(test, pte_phys_mm(mm, pte),
				PFN_PHYS(folio_pfn(h->frag.folio)) +
				h->frag.offset);

	gup_test_frag_release(h);
}

/*
 * A long-term read pin on a coarse-granule zero-page mapping in a COW VMA
 * must unshare into a private exclusive coarse anonymous folio.
 */
static void gup_coarse_zero_page_longterm_unshares(struct kunit *test)
{
	vm_flags_t cow_flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	unsigned long addr = GUP_TEST_VA + 2 * PAGE_SIZE;
	struct gup_test_frag_holder *h;
	struct vm_area_struct *vma;
	struct mm_struct *mm;
	unsigned int i, nr;
	pte_t pte;
	long ret;

	if (PAGE_SHIFT >= 16) {
		kunit_skip(test, "requires a user leaf larger than native pages");
		return;
	}

	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_frag_release,
						  h),
			0);

	mm = gup_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	nr = mm_pte_native_pages(mm);
	vma = gup_test_vma(mm, GUP_TEST_VA, SZ_64K, cow_flags);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, gup_test_fault(vma, GUP_TEST_VA, false));
	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	KUNIT_ASSERT_TRUE(test, is_zero_pfn(pte_pfn(pte)));

	ret = pin_user_fragments_remote(mm, addr, PAGE_SIZE, FOLL_LONGTERM,
					&h->frag, 1);
	if (ret > 0)
		h->active = true;
	KUNIT_ASSERT_EQ(test, ret, 1L);

	KUNIT_EXPECT_FALSE(test, is_zero_folio(h->frag.folio));
	KUNIT_EXPECT_PTR_EQ(test, h->frag.subpage, NULL);
	KUNIT_EXPECT_TRUE(test, folio_test_anon(h->frag.folio));
	KUNIT_EXPECT_EQ(test, folio_size(h->frag.folio), (size_t)SZ_64K);
	KUNIT_EXPECT_EQ(test, h->frag.offset, 2UL * PAGE_SIZE);
	KUNIT_EXPECT_TRUE(test, folio_maybe_dma_pinned(h->frag.folio));
	if (folio_test_anon(h->frag.folio) &&
	    folio_size(h->frag.folio) == SZ_64K) {
		for (i = 0; i < nr; i++)
			KUNIT_EXPECT_TRUE(test,
					  PageAnonExclusive(folio_page(h->frag.folio,
								       i)));
	}

	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	KUNIT_EXPECT_FALSE(test, is_zero_pfn(pte_pfn(pte)));
	KUNIT_EXPECT_FALSE(test, pte_write(pte));

	gup_test_frag_release(h);
}

/*
 * Short-term read pins on a COW zero page and long-term read pins on a
 * non-COW read-only VMA must keep mapping the shared zero page without COW.
 */
static void gup_zero_page_short_pin_and_ro_vma(struct kunit *test)
{
	vm_flags_t cow_flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	vm_flags_t ro_flags = VM_READ | VM_MAYREAD;
	struct gup_test_frag_holder *h;
	struct vm_area_struct *cow_vma, *ro_vma;
	struct mm_struct *mm;
	pte_t pte;
	long ret;

	if (PAGE_SHIFT <= 12) {
		kunit_skip(test, "requires a native page larger than 4K");
		return;
	}

	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_frag_release,
						  h),
			0);

	mm = gup_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	cow_vma = gup_test_vma(mm, GUP_TEST_VA, PAGE_SIZE, cow_flags);
	KUNIT_ASSERT_NOT_NULL(test, cow_vma);
	ro_vma = gup_test_vma(mm, GUP_TEST_VA + SZ_64K, PAGE_SIZE, ro_flags);
	KUNIT_ASSERT_NOT_NULL(test, ro_vma);

	KUNIT_ASSERT_TRUE(test, gup_test_fault(cow_vma, GUP_TEST_VA, false));
	ret = pin_user_fragments_remote(mm, GUP_TEST_VA, SZ_4K, 0, &h->frag, 1);
	if (ret > 0)
		h->active = true;
	KUNIT_ASSERT_EQ(test, ret, 1L);
	KUNIT_EXPECT_TRUE(test, is_zero_folio(h->frag.folio));
	KUNIT_EXPECT_PTR_EQ(test, h->frag.subpage, NULL);
	gup_test_frag_release(h);

	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, is_zero_pfn(pte_pfn(pte)));

	KUNIT_ASSERT_TRUE(test,
			  gup_test_fault(ro_vma, GUP_TEST_VA + SZ_64K, false));
	ret = pin_user_fragments_remote(mm, GUP_TEST_VA + SZ_64K, SZ_4K,
					FOLL_LONGTERM, &h->frag, 1);
	if (ret > 0)
		h->active = true;
	KUNIT_ASSERT_EQ(test, ret, 1L);
	KUNIT_EXPECT_TRUE(test, is_zero_folio(h->frag.folio));
	KUNIT_EXPECT_PTR_EQ(test, h->frag.subpage, NULL);
	gup_test_frag_release(h);
}

/*
 * A read pin on a coarse read-only anonymous leaf whose base native page is
 * exclusive while a trailing native page is shared must unshare the leaf
 * rather than pinning a partially shared folio.
 */
static void gup_coarse_mixed_anon_excl_pin_unshares(struct kunit *test)
{
	vm_flags_t cow_flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct gup_test_frag_holder *h;
	struct vm_area_struct *vma;
	struct folio *orig;
	struct mm_struct *mm;
	unsigned int i, nr;
	pte_t pte;
	long ret;

	if (PAGE_SHIFT >= 16) {
		kunit_skip(test, "requires a user leaf larger than native pages");
		return;
	}

	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_frag_release,
						  h),
			0);

	mm = gup_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	nr = mm_pte_native_pages(mm);
	vma = gup_test_vma(mm, GUP_TEST_VA, SZ_64K, cow_flags);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, gup_test_fault(vma, GUP_TEST_VA, true));
	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	orig = page_folio(pfn_to_page(pte_pfn(pte)));
	folio_get(orig);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_folio_put,
						  orig),
			0);

	KUNIT_ASSERT_TRUE(test, gup_test_wrprotect(vma, GUP_TEST_VA));
	/* Leave page 0 exclusive while marking trailing native page 2 shared. */
	ClearPageAnonExclusive(folio_page(orig, 2));

	ret = pin_user_fragments_remote(mm, GUP_TEST_VA, PAGE_SIZE, 0,
					&h->frag, 1);
	if (ret > 0)
		h->active = true;
	KUNIT_ASSERT_EQ(test, ret, 1L);

	KUNIT_EXPECT_PTR_NE(test, h->frag.folio, orig);
	KUNIT_EXPECT_TRUE(test, folio_maybe_dma_pinned(h->frag.folio));
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test,
				  PageAnonExclusive(folio_page(h->frag.folio,
							       i)));

	gup_test_frag_release(h);
}

/*
 * FOLL_WRITE | FOLL_FORCE on a read-only COW coarse anonymous leaf must not
 * reuse a folio when a trailing native page of the leaf is not exclusive.
 */
static void gup_coarse_mixed_anon_excl_force_write(struct kunit *test)
{
	vm_flags_t cow_flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct gup_test_frag_holder *h;
	struct vm_area_struct *vma;
	struct folio *orig;
	struct mm_struct *mm;
	unsigned int i, nr;
	pte_t pte;
	long ret;

	if (PAGE_SHIFT >= 16) {
		kunit_skip(test, "requires a user leaf larger than native pages");
		return;
	}

	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_frag_release,
						  h),
			0);

	mm = gup_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	nr = mm_pte_native_pages(mm);
	vma = gup_test_vma(mm, GUP_TEST_VA, SZ_64K, cow_flags);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, gup_test_fault(vma, GUP_TEST_VA, true));
	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	orig = page_folio(pfn_to_page(pte_pfn(pte)));
	folio_get(orig);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_folio_put,
						  orig),
			0);

	mmap_write_lock(mm);
	vm_flags_clear(vma, VM_WRITE);
	vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);
	mmap_write_unlock(mm);
	KUNIT_ASSERT_TRUE(test, gup_test_wrprotect(vma, GUP_TEST_VA));
	/* Leave page 0 exclusive while marking trailing native page 2 shared. */
	ClearPageAnonExclusive(folio_page(orig, 2));

	ret = get_user_fragments_remote(mm, GUP_TEST_VA, PAGE_SIZE,
					FOLL_WRITE | FOLL_FORCE, &h->frag, 1);
	if (ret > 0)
		h->active = true;
	KUNIT_ASSERT_EQ(test, ret, 1L);

	KUNIT_EXPECT_PTR_NE(test, h->frag.folio, orig);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test,
				  PageAnonExclusive(folio_page(h->frag.folio,
							       i)));

	gup_test_frag_release(h);
}

/*
 * A normal write fault on a coarse leaf with mixed exclusivity must copy when
 * the folio cannot be reused, and a sole-owner unshare must restore
 * PageAnonExclusive across every native page before reuse.
 */
static void wp_coarse_mixed_anon_excl_write_and_reuse(struct kunit *test)
{
	vm_flags_t cow_flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct gup_test_frag_holder *h;
	struct vm_area_struct *vma;
	struct folio *orig, *after;
	struct mm_struct *mm;
	unsigned int i, nr;
	pte_t pte;
	long ret;

	if (PAGE_SHIFT >= 16) {
		kunit_skip(test, "requires a user leaf larger than native pages");
		return;
	}

	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_frag_release,
						  h),
			0);

	mm = gup_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	nr = mm_pte_native_pages(mm);
	vma = gup_test_vma(mm, GUP_TEST_VA, 2 * SZ_64K, cow_flags);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	/* Case 1: extra reference prevents reuse -> write fault must copy. */
	KUNIT_ASSERT_TRUE(test, gup_test_fault(vma, GUP_TEST_VA, true));
	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	orig = page_folio(pfn_to_page(pte_pfn(pte)));
	folio_get(orig);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, gup_test_folio_put,
						  orig),
			0);

	KUNIT_ASSERT_TRUE(test, gup_test_wrprotect(vma, GUP_TEST_VA));
	ClearPageAnonExclusive(folio_page(orig, 2));

	KUNIT_ASSERT_TRUE(test, gup_test_fault(vma, GUP_TEST_VA, true));
	KUNIT_ASSERT_TRUE(test, gup_test_read_pte(mm, GUP_TEST_VA, &pte));
	after = page_folio(pfn_to_page(pte_pfn(pte)));
	KUNIT_EXPECT_TRUE(test, pte_write(pte));
	KUNIT_EXPECT_PTR_NE(test, after, orig);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test,
				  PageAnonExclusive(folio_page(after, i)));

	/* Case 2: sole owner -> unshare restores all bits and reuses folio. */
	KUNIT_ASSERT_TRUE(test,
			  gup_test_fault(vma, GUP_TEST_VA + SZ_64K, true));
	KUNIT_ASSERT_TRUE(test,
			  gup_test_read_pte(mm, GUP_TEST_VA + SZ_64K, &pte));
	orig = page_folio(pfn_to_page(pte_pfn(pte)));
	lru_add_drain_all();

	KUNIT_ASSERT_TRUE(test,
			  gup_test_wrprotect(vma, GUP_TEST_VA + SZ_64K));
	ClearPageAnonExclusive(folio_page(orig, 2));

	ret = pin_user_fragments_remote(mm, GUP_TEST_VA + SZ_64K, PAGE_SIZE, 0,
					&h->frag, 1);
	if (ret > 0)
		h->active = true;
	KUNIT_ASSERT_EQ(test, ret, 1L);
	KUNIT_EXPECT_PTR_EQ(test, h->frag.folio, orig);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test,
				  PageAnonExclusive(folio_page(h->frag.folio,
							       i)));

	gup_test_frag_release(h);
}

static struct kunit_case user_subpage_gup_cases[] = {
	KUNIT_CASE(gup_4k_zero_page_longterm_unshares),
	KUNIT_CASE(gup_coarse_zero_page_longterm_unshares),
	KUNIT_CASE(gup_zero_page_short_pin_and_ro_vma),
	KUNIT_CASE(gup_coarse_mixed_anon_excl_pin_unshares),
	KUNIT_CASE(gup_coarse_mixed_anon_excl_force_write),
	KUNIT_CASE(wp_coarse_mixed_anon_excl_write_and_reuse),
	{}
};

static struct kunit_suite user_subpage_gup_suite = {
	.name = "user-subpage-gup",
	.test_cases = user_subpage_gup_cases,
};

kunit_test_suite(user_subpage_gup_suite);
