// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for non-native user granule PTE batching in
 * queue_folios_pte_range().
 */

#include <kunit/test.h>
#include <linux/pgalloc.h>

#define MPOL_TEST_VA		0x10000000UL

struct mpol_test_unmap {
	struct mm_struct *mm;
	unsigned long base;
	unsigned int nr;
};

static void mpol_test_mm_free(void *arg)
{
	mmput(arg);
}

static void mpol_test_folio_put(void *arg)
{
	folio_put(arg);
}

static void mpol_test_unmap_ptes(void *arg)
{
	struct mpol_test_unmap *u = arg;
	unsigned long page_size = mm_page_size(u->mm);
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep;
	unsigned int i;

	mmap_read_lock(u->mm);
	pmd = mm_find_pmd(u->mm, u->base);
	if (pmd && !pmd_none(*pmd) && !pmd_trans_huge(*pmd)) {
		ptep = pte_offset_map_lock(u->mm, pmd, u->base, &ptl);
		if (ptep) {
			for (i = 0; i < u->nr; i++)
				ptep_get_and_clear(u->mm,
						   u->base + i * page_size,
						   ptep + i);
			pte_unmap_unlock(ptep, ptl);
		}
	}
	mmap_read_unlock(u->mm);
}

static int mpol_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *mpol_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, mpol_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && mpol_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *mpol_test_vma(struct mm_struct *mm,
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

static bool mpol_test_fault(struct vm_area_struct *vma, unsigned long addr,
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

static bool mpol_test_install_coarse(struct kunit *test,
				     struct vm_area_struct *vma,
				     unsigned long addr, struct folio *folio,
				     unsigned int nr_leaves)
{
	struct mm_struct *mm = vma->vm_mm;
	struct mpol_test_unmap *u;
	spinlock_t *ptl; /* PTE lock */
	pmd_t *pmd;
	pte_t *ptep, ptent;

	/* Materialize the PTE table via a read fault, then clear the zero PTE. */
	if (!mpol_test_fault(vma, addr, false))
		return false;

	u = kunit_kzalloc(test, sizeof(*u), GFP_KERNEL);
	if (!u)
		return false;
	u->mm = mm;
	u->base = addr;
	u->nr = nr_leaves;

	mmap_read_lock(mm);
	pmd = mm_find_pmd(mm, addr);
	if (!pmd || pmd_none(*pmd) || pmd_trans_huge(*pmd)) {
		mmap_read_unlock(mm);
		return false;
	}
	ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
	if (!ptep) {
		mmap_read_unlock(mm);
		return false;
	}
	ptep_get_and_clear(mm, addr, ptep);
	ptent = phys_pte_mm(mm, PFN_PHYS(folio_pfn(folio)), vma->vm_page_prot);
	set_ptes(mm, addr, ptep, ptent, nr_leaves);
	pte_unmap_unlock(ptep, ptl);
	mmap_read_unlock(mm);

	if (kunit_add_action_or_reset(test, mpol_test_unmap_ptes, u))
		return false;
	return true;
}

static long mpol_test_queue_walk(struct mm_struct *mm, unsigned long start,
				 unsigned long end, unsigned long flags,
				 long *nr_failed_out)
{
	LIST_HEAD(pagelist);
	nodemask_t nmask = node_states[N_MEMORY];
	struct queue_pages qp = {
		.nmask = &nmask,
		.flags = flags,
		.pagelist = &pagelist,
	};
	struct mm_walk_ops ops = {
		.pmd_entry = queue_folios_pte_range,
		.walk_lock = PGWALK_RDLOCK,
	};
	long ret;

	mmap_read_lock(mm);
	ret = walk_page_range(mm, start, end, &ops, &qp);
	mmap_read_unlock(mm);
	*nr_failed_out = qp.nr_failed;
	return ret;
}

static void mpol_test_coarse_multi_pte_batch(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct folio *folio128k, *folio64k;
	long ret, nr_failed = -1;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm = mpol_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm);
	vma = mpol_test_vma(mm, MPOL_TEST_VA, 3 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	/* 128 KiB order-3 folio mapped across two contiguous 64K coarse PTEs. */
	folio128k = folio_alloc(GFP_KERNEL, 3);
	KUNIT_ASSERT_NOT_NULL(test, folio128k);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							mpol_test_folio_put,
							folio128k), 0);

	/* Third leaf: distinct 64 KiB order-2 folio to verify batch boundary. */
	folio64k = folio_alloc(GFP_KERNEL, 2);
	KUNIT_ASSERT_NOT_NULL(test, folio64k);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							mpol_test_folio_put,
							folio64k), 0);

	KUNIT_ASSERT_TRUE(test, mpol_test_install_coarse(test, vma,
							 MPOL_TEST_VA,
							 folio128k, 2));
	KUNIT_ASSERT_TRUE(test, mpol_test_install_coarse(test, vma,
							 MPOL_TEST_VA + 2 * SZ_64K,
							 folio64k, 1));

	/* Walk only the 128 KiB folio: both contiguous 64K leaves must batch. */
	ret = mpol_test_queue_walk(mm, MPOL_TEST_VA, MPOL_TEST_VA + 2 * SZ_64K,
				   0, &nr_failed);
	KUNIT_EXPECT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, nr_failed, 2L);

	/* Walk all 3 coarse leaves (128 KiB + 64 KiB): must count 3 total. */
	ret = mpol_test_queue_walk(mm, MPOL_TEST_VA, MPOL_TEST_VA + 3 * SZ_64K,
				   0, &nr_failed);
	KUNIT_EXPECT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, nr_failed, 3L);

	/* MPOL_MF_STRICT without MOVE must stop and return -EIO. */
	ret = mpol_test_queue_walk(mm, MPOL_TEST_VA, MPOL_TEST_VA + 3 * SZ_64K,
				   MPOL_MF_STRICT, &nr_failed);
	KUNIT_EXPECT_EQ(test, ret, (long)-EIO);
	KUNIT_EXPECT_EQ(test, nr_failed, 2L);
}

static void mpol_test_coarse_single_leaves(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	long ret, nr_failed = -1;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm = mpol_test_mm(test, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm);
	vma = mpol_test_vma(mm, MPOL_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, mpol_test_fault(vma, MPOL_TEST_VA, true));
	KUNIT_ASSERT_TRUE(test, mpol_test_fault(vma, MPOL_TEST_VA + SZ_64K, true));

	ret = mpol_test_queue_walk(mm, MPOL_TEST_VA, MPOL_TEST_VA + 2 * SZ_64K,
				   0, &nr_failed);
	KUNIT_EXPECT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, nr_failed, 2L);
}

static void mpol_test_subpage_4k_batch(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	long ret, nr_failed = -1;

	if (PAGE_SHIFT != 14)
		kunit_skip(test, "requires 16K host kernel");

	mm = mpol_test_mm(test, 12);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mm);
	vma = mpol_test_vma(mm, MPOL_TEST_VA, 2 * PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	KUNIT_ASSERT_TRUE(test, mpol_test_fault(vma, MPOL_TEST_VA, true));
	KUNIT_ASSERT_TRUE(test, mpol_test_fault(vma, MPOL_TEST_VA + PAGE_SIZE, true));

	/* Two 16 KiB native folios across 8 x 4 KiB PTEs count as 2 failed folios. */
	ret = mpol_test_queue_walk(mm, MPOL_TEST_VA,
				   MPOL_TEST_VA + 2 * PAGE_SIZE, 0, &nr_failed);
	KUNIT_EXPECT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, nr_failed, 2L);
}

static struct kunit_case mpol_test_cases[] = {
	KUNIT_CASE(mpol_test_coarse_multi_pte_batch),
	KUNIT_CASE(mpol_test_coarse_single_leaves),
	KUNIT_CASE(mpol_test_subpage_4k_batch),
	{}
};

static struct kunit_suite mpol_test_suite = {
	.name = "user-subpage-mempolicy",
	.test_cases = mpol_test_cases,
};

kunit_test_suite(mpol_test_suite);
