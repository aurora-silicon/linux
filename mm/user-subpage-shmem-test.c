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

struct shmem_uffd_test_folio_guard {
	struct folio *folio;
	bool locked;
};

static void shmem_uffd_test_folio_cleanup(void *arg)
{
	struct shmem_uffd_test_folio_guard *g = arg;

	if (!g->folio)
		return;
	if (g->locked) {
		folio_unlock(g->folio);
		g->locked = false;
	}
	folio_put(g->folio);
	g->folio = NULL;
}

static struct shmem_uffd_test_folio_guard *
shmem_uffd_test_guard_folio(struct kunit *test, struct folio *folio,
			    bool locked)
{
	struct shmem_uffd_test_folio_guard *g;

	g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	if (!g) {
		if (locked)
			folio_unlock(folio);
		folio_put(folio);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate folio guard");
	}
	g->folio = folio;
	g->locked = locked;
	if (kunit_add_action_or_reset(test, shmem_uffd_test_folio_cleanup, g))
		KUNIT_FAIL_AND_ABORT(test, "failed to register folio cleanup");
	return g;
}

static void shmem_uffd_test_folio_lock(struct shmem_uffd_test_folio_guard *g)
{
	folio_lock(g->folio);
	g->locked = true;
}

static void shmem_uffd_test_folio_unlock(struct shmem_uffd_test_folio_guard *g)
{
	g->locked = false;
	folio_unlock(g->folio);
}

static void shmem_uffd_test_folio_release(struct kunit *test,
					  struct shmem_uffd_test_folio_guard *g)
{
	kunit_release_action(test, shmem_uffd_test_folio_cleanup, g);
}

struct shmem_uffd_test_xa_guard {
	struct inode *inode;
	pgoff_t start;
	unsigned int nr;
};

static void shmem_uffd_test_xa_cleanup(void *arg)
{
	struct shmem_uffd_test_xa_guard *g = arg;
	struct xarray *i_pages = &g->inode->i_mapping->i_pages;
	struct xarray *uffd_xa = &SHMEM_I(g->inode)->uffd_missing;
	unsigned int i;

	for (i = 0; i < g->nr; i++) {
		xa_erase_irq(uffd_xa, g->start + i);
		xa_erase_irq(i_pages, g->start + i);
	}
}

static struct shmem_uffd_test_xa_guard *
shmem_uffd_test_guard_xa(struct kunit *test, struct inode *inode,
			 pgoff_t start, unsigned int nr)
{
	struct shmem_uffd_test_xa_guard *g;

	g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g);
	g->inode = inode;
	g->start = start;
	g->nr = nr;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  shmem_uffd_test_xa_cleanup,
						  g),
			0);
	return g;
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
						  pgoff_t pgoff,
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
	vma->vm_pgoff = pgoff;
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

static struct shmem_uffd_test_folio_guard *
shmem_uffd_test_make_coarse_folio(struct kunit *test, struct mm_struct *mm,
				  struct file *file, pgoff_t index)
{
	struct shmem_uffd_test_folio_guard *g;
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
	g = shmem_uffd_test_guard_folio(test, folio, true);
	KUNIT_ASSERT_EQ(test, folio_size(folio), (size_t)SZ_64K);
	return g;
}

/*
 * shmem_uffd_range_missing() must span every native page covered by a coarse
 * leaf rather than computing a 16-bit mask against a 4-bit native-page mask.
 */
static void shmem_uffd_coarse_range_missing_test(struct kunit *test)
{
	struct shmem_uffd_test_folio_guard *fg;
	struct mm_struct *mm;
	struct file *file;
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

	fg = shmem_uffd_test_make_coarse_folio(test, mm, file, 0);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_EQ(test,
				shmem_uffd_set_missing(fg->folio, i,
						       SHMEM_UFFD_ALL_UNITS),
				0);

	all_missing = shmem_uffd_range_missing(fg->folio, 0, 0, SZ_64K);

	/* Populate one 4K unit on trailing native page 2. */
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_set_missing(fg->folio, 2,
					       SHMEM_UFFD_ALL_UNITS & ~BIT(0)),
			0);
	partial_missing = shmem_uffd_range_missing(fg->folio, 0, 0, SZ_64K);
	page0_missing = shmem_uffd_range_missing(fg->folio, 0, 0, PAGE_SIZE);
	sub_missing = shmem_uffd_range_missing(fg->folio, 2, SZ_4K, SZ_4K);
	shmem_uffd_test_folio_release(test, fg);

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
	struct shmem_uffd_test_folio_guard *fg;
	struct vm_area_struct *vma_missing, *vma_both;
	struct vm_fault vmf_missing = {}, vmf_both = {};
	struct mm_struct *mm;
	struct file *file;
	unsigned int i, nr;
	unsigned long r_all_m = 0, r_all_b = 0, r_part_m = 0, r_part_b = 0;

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
					  SZ_64K, 0, VM_UFFD_MISSING);
	KUNIT_ASSERT_NOT_NULL(test, vma_missing);
	vma_both = shmem_uffd_test_vma(mm, file, SHMEM_UFFD_TEST_VA + SZ_64K,
				       SZ_64K, 0,
				       VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma_both);

	vmf_missing.vma = vma_missing;
	vmf_missing.address = SHMEM_UFFD_TEST_VA;
	vmf_both.vma = vma_both;
	vmf_both.address = SHMEM_UFFD_TEST_VA + SZ_64K;

	fg = shmem_uffd_test_make_coarse_folio(test, mm, file, 0);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_EQ(test,
				shmem_uffd_set_missing(fg->folio, i,
						       SHMEM_UFFD_ALL_UNITS),
				0);

	KUNIT_EXPECT_EQ(test,
			shmem_uffd_folio_reason(fg->folio, 0, &vmf_missing,
						&r_all_m, NULL),
			0);
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_folio_reason(fg->folio, 0, &vmf_both,
						&r_all_b, NULL),
			0);

	/* Populate a 4K unit on trailing native page 2 while page 0 stays missing. */
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_set_missing(fg->folio, 2,
					       SHMEM_UFFD_ALL_UNITS & ~BIT(1)),
			0);
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_folio_reason(fg->folio, 0, &vmf_missing,
						&r_part_m, NULL),
			0);
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_folio_reason(fg->folio, 0, &vmf_both,
						&r_part_b, NULL),
			0);
	shmem_uffd_test_folio_release(test, fg);

	KUNIT_EXPECT_EQ(test, r_all_m, (unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, r_all_b, (unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, r_part_m, 0UL);
	KUNIT_EXPECT_EQ(test, r_part_b, (unsigned long)VM_UFFD_MINOR);
}

/*
 * Before promotion, a coarse leaf may have an order-0 folio at index 0 with
 * holes or another order-0 folio in the remaining native indices. Sibling
 * inspection must lock the sibling folio (or return -EAGAIN with wait_folio
 * when contended) rather than reading subext->shmem_missing unlocked.
 */
static void shmem_uffd_coarse_order0_and_holes_test(struct kunit *test)
{
	struct shmem_uffd_test_folio_guard *fg0, *fg2;
	struct vm_area_struct *vma_both;
	struct vm_fault vmf = {};
	struct mm_struct *mm;
	struct file *file;
	struct inode *inode;
	struct folio *folio0 = NULL, *folio2 = NULL, *wait_folio = NULL;
	unsigned long r_holes = 0, r_pop = 0, r_contended = 0;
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

	vma_both = shmem_uffd_test_vma(mm, file, SHMEM_UFFD_TEST_VA, SZ_64K, 0,
				       VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma_both);
	vmf.vma = vma_both;
	vmf.address = SHMEM_UFFD_TEST_VA;

	/* Order-0 folio at index 0 all-missing, indices 1..3 unallocated holes. */
	err = shmem_get_folio(inode, 0, 0, &folio0, SGP_CACHE);
	KUNIT_ASSERT_EQ(test, err, 0);
	fg0 = shmem_uffd_test_guard_folio(test, folio0, true);
	KUNIT_ASSERT_EQ(test,
			shmem_uffd_set_missing(fg0->folio, 0,
					       SHMEM_UFFD_ALL_UNITS),
			0);
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_folio_reason(fg0->folio, 0, &vmf, &r_holes,
						&wait_folio),
			0);
	KUNIT_EXPECT_PTR_EQ(test, wait_folio, NULL);
	shmem_uffd_test_folio_unlock(fg0);

	/* Add a populated order-0 folio at index 2 (missing == 0). */
	err = shmem_get_folio(inode, 2, 0, &folio2, SGP_CACHE);
	KUNIT_ASSERT_EQ(test, err, 0);
	fg2 = shmem_uffd_test_guard_folio(test, folio2, true);

	/*
	 * While sibling folio2 is locked, coarse inspection holding folio0's
	 * lock must refuse an unlocked read and ask the caller to wait on
	 * folio2 instead.
	 */
	shmem_uffd_test_folio_lock(fg0);
	err = shmem_uffd_folio_reason(fg0->folio, 0, &vmf, &r_contended,
				      &wait_folio);
	KUNIT_EXPECT_EQ(test, err, -EAGAIN);
	KUNIT_EXPECT_PTR_EQ(test, wait_folio, fg2->folio);
	if (wait_folio)
		folio_put(wait_folio);

	/* Unlock sibling folio2; coarse inspection now locks it and classifies minor. */
	shmem_uffd_test_folio_release(test, fg2);
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_folio_reason(fg0->folio, 0, &vmf, &r_pop,
						&wait_folio),
			0);
	KUNIT_EXPECT_PTR_EQ(test, wait_folio, NULL);
	shmem_uffd_test_folio_release(test, fg0);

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
	struct shmem_uffd_test_xa_guard *xag;
	struct vm_area_struct *vma64, *vma4;
	struct vm_fault vmf64 = {}, vmf4 = {};
	struct mm_struct *mm64, *mm4;
	struct file *file;
	struct inode *inode;
	struct xarray *i_pages, *uffd_xa;
	unsigned int i, nr;
	unsigned long r64_all = 0, r64_part = 0, r4_miss = 0, r4_pop = 0;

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

	vma64 = shmem_uffd_test_vma(mm64, file, SHMEM_UFFD_TEST_VA, SZ_64K, 0,
				    VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma64);
	vmf64.vma = vma64;
	vmf64.address = SHMEM_UFFD_TEST_VA;

	vma4 = shmem_uffd_test_vma(mm4, file, SHMEM_UFFD_TEST_VA, PAGE_SIZE, 0,
				   VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma4);
	vmf4.vma = vma4;

	xag = shmem_uffd_test_guard_xa(test, inode, 0, nr);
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

	KUNIT_EXPECT_EQ(test,
			shmem_uffd_swap_reason(inode, 0, xa_mk_value(1),
					       &vmf64, &r64_all),
			0);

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

	KUNIT_EXPECT_EQ(test,
			shmem_uffd_swap_reason(inode, 0, xa_mk_value(1),
					       &vmf64, &r64_part),
			0);
	vmf4.address = SHMEM_UFFD_TEST_VA + SZ_4K;
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_swap_reason(inode, 0, xa_mk_value(1),
					       &vmf4, &r4_miss),
			0);
	vmf4.address = SHMEM_UFFD_TEST_VA;
	KUNIT_EXPECT_EQ(test,
			shmem_uffd_swap_reason(inode, 0, xa_mk_value(1),
					       &vmf4, &r4_pop),
			0);

	/* Clean up synthetic swap markers before inode teardown. */
	kunit_release_action(test, shmem_uffd_test_xa_cleanup, xag);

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
	struct shmem_uffd_test_folio_guard *fg2;
	struct shmem_uffd_test_xa_guard *xag;
	struct vm_area_struct *vma_m, *vma_min, *vma_both, *vma_unaligned, *vma4_m;
	struct vm_fault vmf_m = {}, vmf_min = {}, vmf_both = {};
	struct vm_fault vmf_unaligned = {}, vmf4_m = {};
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
				    SZ_64K, 0, VM_UFFD_MISSING);
	KUNIT_ASSERT_NOT_NULL(test, vma_m);
	vma_min = shmem_uffd_test_vma(mm64, file, SHMEM_UFFD_TEST_VA + SZ_64K,
				      SZ_64K, 0, VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma_min);
	vma_both = shmem_uffd_test_vma(mm64, file,
				       SHMEM_UFFD_TEST_VA + 2 * SZ_64K,
				       SZ_64K, 0,
				       VM_UFFD_MISSING | VM_UFFD_MINOR);
	KUNIT_ASSERT_NOT_NULL(test, vma_both);
	vma_unaligned = shmem_uffd_test_vma(mm64, file,
					    SHMEM_UFFD_TEST_VA + 3 * SZ_64K,
					    SZ_64K, 1, VM_UFFD_MISSING);
	KUNIT_ASSERT_NOT_NULL(test, vma_unaligned);
	vma4_m = shmem_uffd_test_vma(mm4, file, SHMEM_UFFD_TEST_VA,
				     PAGE_SIZE, 0, VM_UFFD_MISSING);
	KUNIT_ASSERT_NOT_NULL(test, vma4_m);

	vmf_m.vma = vma_m;
	vmf_m.address = SHMEM_UFFD_TEST_VA;
	vmf_min.vma = vma_min;
	vmf_min.address = SHMEM_UFFD_TEST_VA + SZ_64K;
	vmf_both.vma = vma_both;
	vmf_both.address = SHMEM_UFFD_TEST_VA + 2 * SZ_64K;
	vmf_unaligned.vma = vma_unaligned;
	vmf_unaligned.address = SHMEM_UFFD_TEST_VA + 3 * SZ_64K;
	vmf4_m.vma = vma4_m;
	vmf4_m.address = SHMEM_UFFD_TEST_VA;

	/* Pure hole leaf: all 4 native indices unallocated; unaligned returns 0. */
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_m),
			(unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_min), 0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_both),
			(unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_unaligned),
			0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf4_m),
			(unsigned long)VM_UFFD_MISSING);

	/* Populated sibling folio at index 2 with SHMEM_F_UFFD_SUBPAGE clear. */
	err = shmem_get_folio(inode, 2, 0, &folio2, SGP_CACHE);
	KUNIT_ASSERT_EQ(test, err, 0);
	fg2 = shmem_uffd_test_guard_folio(test, folio2, true);
	shmem_uffd_test_folio_unlock(fg2);
	KUNIT_EXPECT_FALSE(test, shmem_uffd_subpage_active(inode));
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_m), 0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_min),
			(unsigned long)VM_UFFD_MINOR);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_both),
			(unsigned long)VM_UFFD_MINOR);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf4_m),
			(unsigned long)VM_UFFD_MISSING);

	/* Mark sibling index 2 all-missing (enables SHMEM_F_UFFD_SUBPAGE). */
	shmem_uffd_test_folio_lock(fg2);
	KUNIT_ASSERT_EQ(test,
			shmem_uffd_set_missing(fg2->folio, 2,
					       SHMEM_UFFD_ALL_UNITS),
			0);
	shmem_uffd_test_folio_release(test, fg2);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_m),
			(unsigned long)VM_UFFD_MISSING);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_min), 0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_both),
			(unsigned long)VM_UFFD_MISSING);

	/* Populated sibling swap entry at index 3 overrides all-missing index 2. */
	xag = shmem_uffd_test_guard_xa(test, inode, 3, 1);
	KUNIT_ASSERT_EQ(test,
			xa_err(xa_store_irq(&inode->i_mapping->i_pages, 3,
					    xa_mk_value(1), GFP_KERNEL)),
			0);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_m), 0UL);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_min),
			(unsigned long)VM_UFFD_MINOR);
	KUNIT_EXPECT_EQ(test, shmem_uffd_hole_reason(inode, &vmf_both),
			(unsigned long)VM_UFFD_MINOR);
	kunit_release_action(test, shmem_uffd_test_xa_cleanup, xag);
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
