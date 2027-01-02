// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for user-subpage UFFDIO_MOVE large-folio splitting and
 * swap-PTE flag handling in mm/user-subpage-uffd.c.
 */

#include <kunit/test.h>
#include <linux/huge_mm.h>
#include <linux/pgalloc.h>
#include <linux/string.h>

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
#define UFFD_TEST_SRC_VA	0x10000000UL
#define UFFD_TEST_DST_VA	0x18000000UL

static void uffd_test_mm_free(void *arg)
{
	mmput(arg);
}

static int uffd_test_select_4k(struct mm_struct *mm)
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

static struct mm_struct *uffd_test_mm(struct kunit *test)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, uffd_test_mm_free, mm))
		return NULL;
	if (uffd_test_select_4k(mm))
		return NULL;
	return mm;
}

static struct vm_area_struct *uffd_test_vma(struct mm_struct *mm,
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

static ssize_t uffd_test_move(struct vm_area_struct *dst,
			      unsigned long dst_addr,
			      unsigned long src_addr, unsigned long size)
{
	struct userfaultfd_ctx ctx = { .mm = dst->vm_mm };
	ssize_t ret;

	init_rwsem(&ctx.map_changing_lock);
	atomic_set(&ctx.mmap_changing, 0);
	mmap_write_lock(ctx.mm);
	vma_start_write(dst);
	dst->vm_userfaultfd_ctx.ctx = &ctx;
	mmap_write_unlock(ctx.mm);
	ret = move_pages(&ctx, dst_addr, src_addr, size, 0);
	mmap_write_lock(ctx.mm);
	vma_start_write(dst);
	dst->vm_userfaultfd_ctx.ctx = NULL;
	mmap_write_unlock(ctx.mm);
	return ret;
}

struct uffd_test_orders_state {
	unsigned long always;
	unsigned long madvise;
	unsigned long inherit;
};

static void uffd_test_orders_restore(void *arg)
{
	struct uffd_test_orders_state *saved = arg;

	WRITE_ONCE(huge_anon_orders_always, saved->always);
	WRITE_ONCE(huge_anon_orders_madvise, saved->madvise);
	WRITE_ONCE(huge_anon_orders_inherit, saved->inherit);
}

static bool uffd_test_set_orders(struct kunit *test, unsigned long always)
{
	struct uffd_test_orders_state *saved;

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	if (!saved)
		return false;
	saved->always = READ_ONCE(huge_anon_orders_always);
	saved->madvise = READ_ONCE(huge_anon_orders_madvise);
	saved->inherit = READ_ONCE(huge_anon_orders_inherit);
	if (kunit_add_action_or_reset(test, uffd_test_orders_restore, saved))
		return false;
	WRITE_ONCE(huge_anon_orders_always, always);
	WRITE_ONCE(huge_anon_orders_madvise, 0);
	WRITE_ONCE(huge_anon_orders_inherit, 0);
	return true;
}

static bool uffd_test_fault(struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	vm_fault_t fault;

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, addr, FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE, NULL);
	mmap_read_unlock(mm);
	return !(fault & (VM_FAULT_ERROR | VM_FAULT_RETRY));
}

static bool uffd_test_read_pte(struct mm_struct *mm, unsigned long addr,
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

static struct folio *uffd_test_get_folio(struct vm_area_struct *vma,
					 unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	struct folio *folio = NULL;
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep, entry;

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, addr);
	if (pmd && pmd_present(*pmd)) {
		if (pmd_trans_huge(*pmd)) {
			folio = pmd_folio(*pmd);
			folio_get(folio);
		} else {
			ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
			if (ptep) {
				entry = ptep_get(ptep);
				if (pte_present(entry)) {
					folio = vm_normal_folio(vma, addr, entry);
					if (folio)
						folio_get(folio);
				}
				pte_unmap_unlock(ptep, ptl);
			}
		}
	}
	mmap_read_unlock(mm);
	return folio;
}

static void uffd_test_release_frag(void *arg)
{
	release_user_fragments(arg, 1, false);
}

static void user4k_uffd_move_contpte_large_folio(struct kunit *test)
{
	struct mm_struct *mm = uffd_test_mm(test);
	struct vm_area_struct *src, *dst;
	struct folio *folio;
	phys_addr_t base_phys;
	unsigned int order, got_order, nr_ptes, i;
	pte_t pte;
	ssize_t ret;

	KUNIT_ASSERT_NOT_NULL(test, mm);
	order = mm_subpage_contpte_order(mm);
	if (!order) {
		kunit_skip(test, "contpte size does not exceed host PAGE_SIZE");
		return;
	}
	KUNIT_ASSERT_TRUE(test, uffd_test_set_orders(test, BIT(order)));

	src = uffd_test_vma(mm, UFFD_TEST_SRC_VA, PAGE_SIZE << order);
	dst = uffd_test_vma(mm, UFFD_TEST_DST_VA, PAGE_SIZE << order);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	KUNIT_ASSERT_TRUE(test, uffd_test_fault(src, UFFD_TEST_SRC_VA));

	folio = uffd_test_get_folio(src, UFFD_TEST_SRC_VA);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	got_order = folio_order(folio);
	if (got_order != order) {
		folio_put(folio);
		KUNIT_FAIL_AND_ABORT(test, "expected folio order %u, got %u",
				     order, got_order);
	}
	nr_ptes = (PAGE_SIZE << order) / SZ_4K;
	base_phys = PFN_PHYS(folio_pfn(folio));
	for (i = 0; i < nr_ptes; i++)
		memset(folio_address(folio) + i * SZ_4K, 0x10 + i, SZ_4K);
	folio_put(folio);

	ret = uffd_test_move(dst, UFFD_TEST_DST_VA + 5 * SZ_4K,
			     UFFD_TEST_SRC_VA + 5 * SZ_4K, SZ_4K);
	KUNIT_ASSERT_EQ(test, ret, (ssize_t)SZ_4K);

	KUNIT_ASSERT_TRUE(test, uffd_test_read_pte(mm, UFFD_TEST_SRC_VA + 5 * SZ_4K, &pte));
	KUNIT_EXPECT_TRUE(test, pte_none(pte));

	KUNIT_ASSERT_TRUE(test, uffd_test_read_pte(mm, UFFD_TEST_DST_VA + 5 * SZ_4K, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));
	KUNIT_EXPECT_EQ(test, pte_phys_mm(mm, pte), base_phys + 5 * SZ_4K);
	KUNIT_EXPECT_PTR_EQ(test,
			    memchr_inv(phys_to_virt(pte_phys_mm(mm, pte)), 0x15, SZ_4K),
			    NULL);

	folio = uffd_test_get_folio(dst, UFFD_TEST_DST_VA + 5 * SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_EXPECT_EQ(test, folio_order(folio), 0U);
	folio_put(folio);

	for (i = 0; i < nr_ptes; i++) {
		if (i == 5)
			continue;
		KUNIT_ASSERT_TRUE(test, uffd_test_read_pte(mm, UFFD_TEST_SRC_VA + i * SZ_4K,
							   &pte));
		KUNIT_ASSERT_TRUE(test, pte_present(pte));
		KUNIT_EXPECT_EQ(test, pte_phys_mm(mm, pte), base_phys + i * SZ_4K);
		KUNIT_EXPECT_PTR_EQ(test,
				    memchr_inv(phys_to_virt(pte_phys_mm(mm, pte)),
					       0x10 + i, SZ_4K),
				    NULL);
	}

	/* Follow-up move from another split tail page must also succeed. */
	ret = uffd_test_move(dst, UFFD_TEST_DST_VA + 14 * SZ_4K,
			     UFFD_TEST_SRC_VA + 14 * SZ_4K, SZ_4K);
	KUNIT_ASSERT_EQ(test, ret, (ssize_t)SZ_4K);
	KUNIT_ASSERT_TRUE(test, uffd_test_read_pte(mm, UFFD_TEST_DST_VA + 14 * SZ_4K, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));
	KUNIT_EXPECT_EQ(test, pte_phys_mm(mm, pte), base_phys + 14 * SZ_4K);
	KUNIT_EXPECT_PTR_EQ(test,
			    memchr_inv(phys_to_virt(pte_phys_mm(mm, pte)), 0x1e, SZ_4K),
			    NULL);
}

static void user4k_uffd_move_shared_large_folio_preserves_order(struct kunit *test)
{
	struct mm_struct *mm = uffd_test_mm(test);
	struct vm_area_struct *src, *dst;
	struct mm_subpage *slot;
	struct folio *folio;
	unsigned int order;
	pte_t pte;
	ssize_t ret;

	KUNIT_ASSERT_NOT_NULL(test, mm);
	order = mm_subpage_contpte_order(mm);
	if (!order) {
		kunit_skip(test, "contpte size does not exceed host PAGE_SIZE");
		return;
	}
	KUNIT_ASSERT_TRUE(test, uffd_test_set_orders(test, BIT(order)));

	src = uffd_test_vma(mm, UFFD_TEST_SRC_VA, PAGE_SIZE << order);
	dst = uffd_test_vma(mm, UFFD_TEST_DST_VA, PAGE_SIZE << order);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	KUNIT_ASSERT_TRUE(test, uffd_test_fault(src, UFFD_TEST_SRC_VA));

	KUNIT_ASSERT_TRUE(test, uffd_test_read_pte(mm, UFFD_TEST_SRC_VA + 5 * SZ_4K, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));
	slot = mm_subpage_get_from_phys(pte_phys_mm(mm, pte));
	KUNIT_ASSERT_NOT_NULL(test, slot);
	if (!mm_subpage_try_share(slot)) {
		mm_subpage_put(slot);
		KUNIT_FAIL_AND_ABORT(test, "mm_subpage_try_share failed");
	}
	mm_subpage_put(slot);

	ret = uffd_test_move(dst, UFFD_TEST_DST_VA + 5 * SZ_4K,
			     UFFD_TEST_SRC_VA + 5 * SZ_4K, SZ_4K);
	KUNIT_EXPECT_EQ(test, ret, (ssize_t)-EBUSY);

	folio = uffd_test_get_folio(src, UFFD_TEST_SRC_VA + 5 * SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_EXPECT_EQ(test, folio_order(folio), order);
	folio_put(folio);
}

static void user4k_uffd_move_pinned_sibling_large_folio(struct kunit *test)
{
	struct mm_struct *mm = uffd_test_mm(test);
	struct vm_area_struct *src, *dst;
	struct user_page_fragment *frag;
	struct folio *folio;
	unsigned int order;
	long pinned;
	ssize_t ret;

	KUNIT_ASSERT_NOT_NULL(test, mm);
	order = mm_subpage_contpte_order(mm);
	if (!order) {
		kunit_skip(test, "contpte size does not exceed host PAGE_SIZE");
		return;
	}
	KUNIT_ASSERT_TRUE(test, uffd_test_set_orders(test, BIT(order)));

	src = uffd_test_vma(mm, UFFD_TEST_SRC_VA, PAGE_SIZE << order);
	dst = uffd_test_vma(mm, UFFD_TEST_DST_VA, PAGE_SIZE << order);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	KUNIT_ASSERT_TRUE(test, uffd_test_fault(src, UFFD_TEST_SRC_VA));

	frag = kunit_kzalloc(test, sizeof(*frag), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, frag);
	pinned = pin_user_fragments_remote(mm, UFFD_TEST_SRC_VA + 9 * SZ_4K,
					   SZ_4K, FOLL_WRITE, frag, 1);
	KUNIT_ASSERT_EQ(test, pinned, 1L);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, uffd_test_release_frag, frag),
			0);

	/* A pinned sibling blocks split_folio() -> -EAGAIN -> -EBUSY cleanly. */
	ret = uffd_test_move(dst, UFFD_TEST_DST_VA + 5 * SZ_4K,
			     UFFD_TEST_SRC_VA + 5 * SZ_4K, SZ_4K);
	KUNIT_EXPECT_EQ(test, ret, (ssize_t)-EBUSY);

	folio = uffd_test_get_folio(src, UFFD_TEST_SRC_VA + 5 * SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_EXPECT_EQ(test, folio_order(folio), order);
	folio_put(folio);

	/* Once the sibling pin is dropped, splitting and moving succeeds. */
	kunit_release_action(test, uffd_test_release_frag, frag);
	ret = uffd_test_move(dst, UFFD_TEST_DST_VA + 5 * SZ_4K,
			     UFFD_TEST_SRC_VA + 5 * SZ_4K, SZ_4K);
	KUNIT_EXPECT_EQ(test, ret, (ssize_t)SZ_4K);
}

#ifdef CONFIG_MM_SUBPAGE_PMD
static void user4k_uffd_move_subpage_pmd_block(struct kunit *test)
{
	static const unsigned int probes[] = { 0, 5, 257, 511 };
	struct mm_struct *mm = uffd_test_mm(test);
	struct vm_area_struct *src, *dst;
	struct folio *folio;
	phys_addr_t base_phys;
	unsigned int got_order, i;
	pmd_t *pmd;
	pte_t pte;
	bool was_huge;
	ssize_t ret;

	KUNIT_ASSERT_NOT_NULL(test, mm);
	KUNIT_ASSERT_TRUE(test, uffd_test_set_orders(test, BIT(get_order(SZ_2M))));

	src = uffd_test_vma(mm, UFFD_TEST_SRC_VA, SZ_2M);
	dst = uffd_test_vma(mm, UFFD_TEST_DST_VA, SZ_2M);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	KUNIT_ASSERT_TRUE(test, uffd_test_fault(src, UFFD_TEST_SRC_VA));

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, UFFD_TEST_SRC_VA);
	was_huge = pmd && pmd_trans_huge(*pmd);
	mmap_read_unlock(mm);
	KUNIT_ASSERT_TRUE(test, was_huge);

	folio = uffd_test_get_folio(src, UFFD_TEST_SRC_VA);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	got_order = folio_order(folio);
	if (got_order != (unsigned int)get_order(SZ_2M)) {
		folio_put(folio);
		KUNIT_FAIL_AND_ABORT(test, "expected folio order %u, got %u",
				     (unsigned int)get_order(SZ_2M), got_order);
	}
	base_phys = PFN_PHYS(folio_pfn(folio));
	for (i = 0; i < ARRAY_SIZE(probes); i++)
		memset(folio_address(folio) + probes[i] * SZ_4K, 0x30 + i, SZ_4K);
	folio_put(folio);

	ret = uffd_test_move(dst, UFFD_TEST_DST_VA + 257 * SZ_4K,
			     UFFD_TEST_SRC_VA + 257 * SZ_4K, SZ_4K);
	KUNIT_ASSERT_EQ(test, ret, (ssize_t)SZ_4K);

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, UFFD_TEST_SRC_VA);
	was_huge = pmd && pmd_trans_huge(*pmd);
	mmap_read_unlock(mm);
	KUNIT_EXPECT_FALSE(test, was_huge);

	KUNIT_ASSERT_TRUE(test, uffd_test_read_pte(mm, UFFD_TEST_SRC_VA + 257 * SZ_4K, &pte));
	KUNIT_EXPECT_TRUE(test, pte_none(pte));

	KUNIT_ASSERT_TRUE(test, uffd_test_read_pte(mm, UFFD_TEST_DST_VA + 257 * SZ_4K, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));
	KUNIT_EXPECT_EQ(test, pte_phys_mm(mm, pte), base_phys + 257 * SZ_4K);
	KUNIT_EXPECT_PTR_EQ(test,
			    memchr_inv(phys_to_virt(pte_phys_mm(mm, pte)), 0x32, SZ_4K),
			    NULL);

	folio = uffd_test_get_folio(dst, UFFD_TEST_DST_VA + 257 * SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	KUNIT_EXPECT_EQ(test, folio_order(folio), 0U);
	folio_put(folio);

	for (i = 0; i < ARRAY_SIZE(probes); i++) {
		if (probes[i] == 257)
			continue;
		KUNIT_ASSERT_TRUE(test,
				  uffd_test_read_pte(mm,
						     UFFD_TEST_SRC_VA + probes[i] * SZ_4K,
						     &pte));
		KUNIT_ASSERT_TRUE(test, pte_present(pte));
		KUNIT_EXPECT_EQ(test, pte_phys_mm(mm, pte), base_phys + probes[i] * SZ_4K);
		KUNIT_EXPECT_PTR_EQ(test,
				    memchr_inv(phys_to_virt(pte_phys_mm(mm, pte)),
					       0x30 + i, SZ_4K),
				    NULL);
	}
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 512L);
}
#endif /* CONFIG_MM_SUBPAGE_PMD */
#endif /* CONFIG_TRANSPARENT_HUGEPAGE */

#ifdef CONFIG_SWAP
static void user4k_uffd_move_swap_clears_uffd_wp(struct kunit *test)
{
	swp_entry_t entry = swp_entry(0, 42);
	pte_t orig, moved;

	orig = pte_swp_set_subpage_offset(swp_entry_to_pte(entry), 3 * SZ_4K);
	orig = pte_swp_mkexclusive(orig);
	orig = pte_swp_mkuffd(orig);
	KUNIT_ASSERT_TRUE(test, pte_swp_uffd(orig));

	moved = uffd_subpage_moved_swap_pte(orig);
	KUNIT_EXPECT_FALSE(test, pte_swp_uffd(moved));
	KUNIT_EXPECT_TRUE(test, pte_swp_exclusive(moved));
	KUNIT_EXPECT_EQ(test, pte_swp_subpage_offset(moved), (unsigned int)(3 * SZ_4K));
	KUNIT_EXPECT_EQ(test, softleaf_from_pte(moved).val, entry.val);
}
#endif /* CONFIG_SWAP */

static struct kunit_case user_subpage_uffd_test_cases[] = {
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	KUNIT_CASE(user4k_uffd_move_contpte_large_folio),
	KUNIT_CASE(user4k_uffd_move_shared_large_folio_preserves_order),
	KUNIT_CASE(user4k_uffd_move_pinned_sibling_large_folio),
#ifdef CONFIG_MM_SUBPAGE_PMD
	KUNIT_CASE(user4k_uffd_move_subpage_pmd_block),
#endif
#endif
#ifdef CONFIG_SWAP
	KUNIT_CASE(user4k_uffd_move_swap_clears_uffd_wp),
#endif
	{}
};

static struct kunit_suite user_subpage_uffd_test_suite = {
	.name = "user-subpage-uffd",
	.test_cases = user_subpage_uffd_test_cases,
};

kunit_test_suite(user_subpage_uffd_test_suite);
