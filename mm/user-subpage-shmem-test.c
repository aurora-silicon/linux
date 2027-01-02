// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for coarse-granule shmem userfaultfd missing masks and
 * multi-page fault classification in mm/user-subpage-shmem.c.
 */

#include <kunit/test.h>
#include <linux/file.h>
#include <linux/pgalloc.h>

#define SHMEM_UFFD_TEST_VA	0x20000000UL

static void shmem_uffd_test_mm_free(void *arg)
{
	mmput(arg);
}

static void shmem_uffd_test_file_put(void *arg)
{
	fput(arg);
}

static int shmem_uffd_test_select_granule(struct mm_struct *mm,
					  unsigned int shift)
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

static struct mm_struct *shmem_uffd_test_mm(struct kunit *test,
					    unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, shmem_uffd_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && shmem_uffd_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *shmem_uffd_test_vma(struct mm_struct *mm,
						  struct file *file,
						  unsigned long base,
						  unsigned long len,
						  vm_flags_t extra_flags)
{
	vm_flags_t flags = VM_READ | VM_WRITE | VM_SHARED |
			   VM_MAYREAD | VM_MAYWRITE | VM_MAYSHARE | extra_flags;
	struct vm_area_struct *vma;
	int ret;

	vma = vm_area_alloc(mm);
	if (!vma)
		return NULL;
	vma->vm_file = get_file(file);
	vma->vm_start = base;
	vma->vm_end = base + len;
	vm_flags_init(vma, flags);
	vma->vm_page_prot = vm_get_page_prot(flags);
	mmap_write_lock(mm);
	ret = insert_vm_struct(mm, vma);
	mmap_write_unlock(mm);
	if (ret) {
		fput(file);
		vm_area_free(vma);
		return NULL;
	}
	return vma;
}

static struct folio *shmem_uffd_test_make_coarse_folio(struct kunit *test,
						       struct mm_struct *mm,
						       struct file *file,
						       pgoff_t index)
{
	struct inode *inode = file_inode(file);
	struct folio *folio = NULL;
	unsigned int nr = mm_pte_native_pages(mm);
	unsigned int i;
	int err;

	for (i = 0; i < nr; i++) {
		err = shmem_get_folio(inode, index + i, 0, &folio, SGP_CACHE);
		KUNIT_ASSERT_EQ(test, err, 0);
		folio_unlock(folio);
		folio_put(folio);
		folio = NULL;
	}
	err = collapse_file_user_page(mm, file, index);
	KUNIT_ASSERT_EQ(test, err, 0);
	folio = filemap_lock_folio(file->f_mapping, index);
	KUNIT_ASSERT_FALSE(test, IS_ERR(folio));
	KUNIT_ASSERT_EQ(test, folio_size(folio), (size_t)SZ_64K);
	return folio;
}

/*
 * shmem_uffd_range_missing() must span every native page covered by a coarse
 * leaf rather than computing a 16-bit mask against a 4-bit native-page mask.
 */
static void shmem_uffd_coarse_range_missing_test(struct kunit *test)
{
	struct mm_struct *mm;
	struct file *file;
	struct folio *folio;
	unsigned int i, nr;
	bool all_missing, partial_missing, page0_missing, sub_missing;

	if (PAGE_SHIFT >= 16) {
		kunit_skip(test, "requires a user leaf larger than native pages");
		return;
	}
	if (!IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE)) {
		kunit_skip(test, "requires CONFIG_TRANSPARENT_HUGEPAGE");
		return;
	}

	mm = shmem_uffd_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	nr = mm_pte_native_pages(mm);

	file = shmem_file_setup("user-subpage-shmem-test", 2 * SZ_64K,
				EMPTY_VMA_FLAGS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  shmem_uffd_test_file_put,
						  file),
			0);

	folio = shmem_uffd_test_make_coarse_folio(test, mm, file, 0);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_EQ(test,
				shmem_uffd_set_missing(folio, i,
						       SHMEM_UFFD_ALL_UNITS),
				0);

	all_missing = shmem_uffd_range_missing(folio, 0, 0, SZ_64K);

	/* Populate one 4K unit on trailing native page 2. */
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_set_missing(folio, 2,
					       SHMEM_UFFD_ALL_UNITS & ~BIT(0)),
			0);
	partial_missing = shmem_uffd_range_missing(folio, 0, 0, SZ_64K);
	page0_missing = shmem_uffd_range_missing(folio, 0, 0, PAGE_SIZE);
	sub_missing = shmem_uffd_range_missing(folio, 2, SZ_4K, SZ_4K);
	folio_unlock(folio);
	folio_put(folio);

	KUNIT_EXPECT_TRUE(test, all_missing);
	KUNIT_EXPECT_FALSE(test, partial_missing);
	KUNIT_EXPECT_TRUE(test, page0_missing);
	KUNIT_EXPECT_TRUE(test, sub_missing);
}

/*
 * A coarse leaf whose covered native pages are all missing must deliver
 * VM_UFFD_MISSING (not 0 or VM_UFFD_MINOR), while any populated trailing
 * native page must downgrade to VM_UFFD_MINOR (or 0 without minor mode).
 */
static void shmem_uffd_coarse_folio_reason_test(struct kunit *test)
{
	struct vm_area_struct *vma_missing, *vma_both;
	struct vm_fault vmf_missing = {}, vmf_both = {};
	struct mm_struct *mm;
	struct file *file;
	struct folio *folio;
	unsigned int i, nr;
	unsigned long r_all_m, r_all_b, r_part_m, r_part_b;

	if (PAGE_SHIFT >= 16) {
		kunit_skip(test, "requires a user leaf larger than native pages");
		return;
	}
	if (!IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE)) {
		kunit_skip(test, "requires CONFIG_TRANSPARENT_HUGEPAGE");
		return;
	}

	mm = shmem_uffd_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	nr = mm_pte_native_pages(mm);

	file = shmem_file_setup("user-subpage-shmem-test", 2 * SZ_64K,
				EMPTY_VMA_FLAGS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  shmem_uffd_test_file_put,
						  file),
			0);

	vma_missing = shmem_uffd_test_vma(mm, file, SHMEM_UFFD_TEST_VA,
					  SZ_64K, VM_UFFD_MISSING);
	KUNIT_ASSERT_NOT_NULL(test, vma_missing);
	vma_both = shmem_uffd_test_vma(mm, file, SHMEM_UFFD_TEST_VA + SZ_64K,
				       SZ_64K,
				       VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma_both);

	vmf_missing.vma = vma_missing;
	vmf_missing.address = SHMEM_UFFD_TEST_VA;
	vmf_both.vma = vma_both;
	vmf_both.address = SHMEM_UFFD_TEST_VA + SZ_64K;

	folio = shmem_uffd_test_make_coarse_folio(test, mm, file, 0);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_EQ(test,
				shmem_uffd_set_missing(folio, i,
						       SHMEM_UFFD_ALL_UNITS),
				0);

	r_all_m = shmem_uffd_folio_reason(folio, 0, &vmf_missing);
	r_all_b = shmem_uffd_folio_reason(folio, 0, &vmf_both);

	/* Populate a 4K unit on trailing native page 2 while page 0 stays missing. */
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_set_missing(folio, 2,
					       SHMEM_UFFD_ALL_UNITS & ~BIT(1)),
			0);
	r_part_m = shmem_uffd_folio_reason(folio, 0, &vmf_missing);
	r_part_b = shmem_uffd_folio_reason(folio, 0, &vmf_both);
	folio_unlock(folio);
	folio_put(folio);

	KUNIT_EXPECT_EQ(test, r_all_m, (unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, r_all_b, (unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, r_part_m, 0UL);
	KUNIT_EXPECT_EQ(test, r_part_b, (unsigned long)VM_UFFD_MINOR);
}

/*
 * Before promotion, a coarse leaf may have an order-0 folio at index 0 with
 * holes or another order-0 folio in the remaining native indices.
 */
static void shmem_uffd_coarse_order0_and_holes_test(struct kunit *test)
{
	struct vm_area_struct *vma_both;
	struct vm_fault vmf = {};
	struct mm_struct *mm;
	struct file *file;
	struct inode *inode;
	struct folio *folio0 = NULL, *folio2 = NULL;
	unsigned long r_holes, r_pop;
	int err;

	if (PAGE_SHIFT >= 16) {
		kunit_skip(test, "requires a user leaf larger than native pages");
		return;
	}

	mm = shmem_uffd_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);

	file = shmem_file_setup("user-subpage-shmem-test", 2 * SZ_64K,
				EMPTY_VMA_FLAGS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  shmem_uffd_test_file_put,
						  file),
			0);
	inode = file_inode(file);

	vma_both = shmem_uffd_test_vma(mm, file, SHMEM_UFFD_TEST_VA, SZ_64K,
				       VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma_both);
	vmf.vma = vma_both;
	vmf.address = SHMEM_UFFD_TEST_VA;

	/* Order-0 folio at index 0 all-missing, indices 1..3 unallocated holes. */
	err = shmem_get_folio(inode, 0, 0, &folio0, SGP_CACHE);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test,
			shmem_uffd_set_missing(folio0, 0, SHMEM_UFFD_ALL_UNITS),
			0);
	r_holes = shmem_uffd_folio_reason(folio0, 0, &vmf);
	folio_unlock(folio0);

	/* Add a populated order-0 folio at index 2 (missing == 0). */
	err = shmem_get_folio(inode, 2, 0, &folio2, SGP_CACHE);
	KUNIT_ASSERT_EQ(test, err, 0);
	folio_unlock(folio2);
	folio_put(folio2);

	folio_lock(folio0);
	r_pop = shmem_uffd_folio_reason(folio0, 0, &vmf);
	folio_unlock(folio0);
	folio_put(folio0);

	KUNIT_EXPECT_EQ(test, r_holes, (unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, r_pop, (unsigned long)VM_UFFD_MINOR);
}

/*
 * Persisted swap-entry uffd_missing masks for a coarse leaf must inspect all
 * covered native indices and distinguish all-missing from partially populated,
 * while preserving 4K subpage classification.
 */
static void shmem_uffd_coarse_swap_and_4k_reason_test(struct kunit *test)
{
	struct vm_area_struct *vma64, *vma4;
	struct vm_fault vmf64 = {}, vmf4 = {};
	struct mm_struct *mm64, *mm4;
	struct file *file;
	struct inode *inode;
	struct xarray *i_pages, *uffd_xa;
	unsigned int i, nr;
	unsigned long r64_all, r64_part, r4_miss, r4_pop;

	if (PAGE_SHIFT >= 16 || PAGE_SHIFT <= 12) {
		kunit_skip(test, "requires 16K native pages for 4K and 64K tests");
		return;
	}

	mm64 = shmem_uffd_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm64);
	nr = mm_pte_native_pages(mm64);

	mm4 = shmem_uffd_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm4);

	file = shmem_file_setup("user-subpage-shmem-test", 2 * SZ_64K,
				EMPTY_VMA_FLAGS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  shmem_uffd_test_file_put,
						  file),
			0);
	inode = file_inode(file);
	i_pages = &inode->i_mapping->i_pages;
	uffd_xa = &SHMEM_I(inode)->uffd_missing;

	vma64 = shmem_uffd_test_vma(mm64, file, SHMEM_UFFD_TEST_VA, SZ_64K,
				    VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma64);
	vmf64.vma = vma64;
	vmf64.address = SHMEM_UFFD_TEST_VA;

	vma4 = shmem_uffd_test_vma(mm4, file, SHMEM_UFFD_TEST_VA, PAGE_SIZE,
				   VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma4);
	vmf4.vma = vma4;

	for (i = 0; i < nr; i++) {
		KUNIT_ASSERT_EQ(test,
				xa_err(xa_store_irq(i_pages, i,
						    xa_mk_value(i + 1),
						    GFP_KERNEL)),
				0);
		KUNIT_ASSERT_EQ(test,
				xa_err(xa_store_irq(uffd_xa, i,
						    xa_mk_value(SHMEM_UFFD_ALL_UNITS),
						    GFP_KERNEL)),
				0);
	}

	xa_lock_irq(i_pages);
	r64_all = shmem_uffd_swap_reason_locked(inode, 0, &vmf64);
	xa_unlock_irq(i_pages);

	/* Mark unit 0 of trailing index 2 populated. */
	KUNIT_ASSERT_EQ(test,
			xa_err(xa_store_irq(uffd_xa, 2,
					    xa_mk_value(SHMEM_UFFD_ALL_UNITS &
							~BIT(0)),
					    GFP_KERNEL)),
			0);
	/* Mark unit 0 of index 0 populated, unit 1 missing, for 4K check. */
	KUNIT_ASSERT_EQ(test,
			xa_err(xa_store_irq(uffd_xa, 0,
					    xa_mk_value(BIT(1)),
					    GFP_KERNEL)),
			0);

	xa_lock_irq(i_pages);
	r64_part = shmem_uffd_swap_reason_locked(inode, 0, &vmf64);
	vmf4.address = SHMEM_UFFD_TEST_VA + SZ_4K;
	r4_miss = shmem_uffd_swap_reason_locked(inode, 0, &vmf4);
	vmf4.address = SHMEM_UFFD_TEST_VA;
	r4_pop = shmem_uffd_swap_reason_locked(inode, 0, &vmf4);
	xa_unlock_irq(i_pages);

	/* Clean up synthetic swap markers before inode teardown. */
	for (i = 0; i < nr; i++) {
		xa_erase_irq(uffd_xa, i);
		xa_erase_irq(i_pages, i);
	}

	KUNIT_EXPECT_EQ(test, r64_all, (unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, r64_part, (unsigned long)VM_UFFD_MINOR);
	KUNIT_EXPECT_EQ(test, r4_miss, (unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, r4_pop, (unsigned long)VM_UFFD_MINOR);
}

/*
 * Faulting on a hole native index inside a partially populated coarse leaf must
 * inspect all sibling indices in the leaf, even when SHMEM_F_UFFD_SUBPAGE is
 * not set: populated sibling folios or swap entries suppress VM_UFFD_MISSING
 * and deliver VM_UFFD_MINOR instead of falling through to missing-only logic.
 */
static void shmem_uffd_coarse_hole_reason_test(struct kunit *test)
{
	struct vm_area_struct *vma_m, *vma_min, *vma_both, *vma4_m;
	struct vm_fault vmf_m = {}, vmf_min = {}, vmf_both = {}, vmf4_m = {};
	struct mm_struct *mm64, *mm4;
	struct file *file;
	struct inode *inode;
	struct folio *folio2 = NULL;
	int err;

	if (PAGE_SHIFT >= 16 || PAGE_SHIFT <= 12) {
		kunit_skip(test, "requires 16K native pages for 4K and 64K tests");
		return;
	}

	mm64 = shmem_uffd_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm64);
	mm4 = shmem_uffd_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm4);

	file = shmem_file_setup("user-subpage-shmem-test", 2 * SZ_64K,
				EMPTY_VMA_FLAGS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  shmem_uffd_test_file_put,
						  file),
			0);
	inode = file_inode(file);

	vma_m = shmem_uffd_test_vma(mm64, file, SHMEM_UFFD_TEST_VA,
				    SZ_64K, VM_UFFD_MISSING);
	KUNIT_ASSERT_NOT_NULL(test, vma_m);
	vma_min = shmem_uffd_test_vma(mm64, file, SHMEM_UFFD_TEST_VA + SZ_64K,
				      SZ_64K, VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma_min);
	vma_both = shmem_uffd_test_vma(mm64, file,
				       SHMEM_UFFD_TEST_VA + 2 * SZ_64K,
				       SZ_64K,
				       VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma_both);
	vma4_m = shmem_uffd_test_vma(mm4, file, SHMEM_UFFD_TEST_VA,
				     PAGE_SIZE, VM_UFFD_MISSING);
	KUNIT_ASSERT_NOT_NULL(test, vma4_m);

	vmf_m.vma = vma_m;
	vmf_m.address = SHMEM_UFFD_TEST_VA;
	vmf_min.vma = vma_min;
	vmf_min.address = SHMEM_UFFD_TEST_VA + SZ_64K;
	vmf_both.vma = vma_both;
	vmf_both.address = SHMEM_UFFD_TEST_VA + 2 * SZ_64K;
	vmf4_m.vma = vma4_m;
	vmf4_m.address = SHMEM_UFFD_TEST_VA;

	/* Pure hole leaf: all 4 native indices unallocated. */
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_m),
			(unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_min), 0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_both),
			(unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf4_m),
			(unsigned long)VM_UFFD_MISSING);

	/* Populated sibling folio at index 2 with SHMEM_F_UFFD_SUBPAGE clear. */
	err = shmem_get_folio(inode, 2, 0, &folio2, SGP_CACHE);
	KUNIT_ASSERT_EQ(test, err, 0);
	folio_unlock(folio2);
	KUNIT_EXPECT_FALSE(test, shmem_uffd_subpage_active(inode));
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_m), 0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_min),
			(unsigned long)VM_UFFD_MINOR);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_both),
			(unsigned long)VM_UFFD_MINOR);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf4_m),
			(unsigned long)VM_UFFD_MISSING);

	/* Mark sibling index 2 all-missing (enables SHMEM_F_UFFD_SUBPAGE). */
	folio_lock(folio2);
	KUNIT_ASSERT_EQ(test,
			shmem_uffd_set_missing(folio2, 2, SHMEM_UFFD_ALL_UNITS),
			0);
	folio_unlock(folio2);
	folio_put(folio2);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_m),
			(unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_min), 0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_both),
			(unsigned long)VM_UFFD_MISSING);

	/* Populated sibling swap entry at index 3 overrides all-missing index 2. */
	KUNIT_ASSERT_EQ(test,
			xa_err(xa_store_irq(&inode->i_mapping->i_pages, 3,
					    xa_mk_value(1), GFP_KERNEL)),
			0);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_m), 0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_min),
			(unsigned long)VM_UFFD_MINOR);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_both),
			(unsigned long)VM_UFFD_MINOR);
	xa_erase_irq(&inode->i_mapping->i_pages, 3);
}

static struct kunit_case user_subpage_shmem_cases[] = {
	KUNIT_CASE(shmem_uffd_coarse_range_missing_test),
	KUNIT_CASE(shmem_uffd_coarse_folio_reason_test),
	KUNIT_CASE(shmem_uffd_coarse_order0_and_holes_test),
	KUNIT_CASE(shmem_uffd_coarse_swap_and_4k_reason_test),
	KUNIT_CASE(shmem_uffd_coarse_hole_reason_test),
	{}
};

static struct kunit_suite user_subpage_shmem_suite = {
	.name = "user-subpage-shmem",
	.test_cases = user_subpage_shmem_cases,
};

kunit_test_suite(user_subpage_shmem_suite);
