// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for preserving uffd-wp markers when zapping anonymous subpage
 * PTEs in mm/user-subpage-memory.c.
 */

#include <kunit/test.h>
#include <linux/file.h>
#include <linux/pgalloc.h>
#include <linux/shmem_fs.h>
#include <linux/userfaultfd_k.h>

#define ZAP_TEST_VA		0x10000000UL

static void zap_test_mm_free(void *arg)
{
	mmput(arg);
}

static void zap_test_file_put(void *arg)
{
	fput(arg);
}

static int zap_test_select_4k(struct mm_struct *mm)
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

static struct mm_struct *zap_test_mm(struct kunit *test)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, zap_test_mm_free, mm))
		return NULL;
	if (zap_test_select_4k(mm))
		return NULL;
	return mm;
}

static struct vm_area_struct *zap_test_shmem_private_vma(struct kunit *test,
							 struct mm_struct *mm,
							 unsigned long base,
							 unsigned long len)
{
	vm_flags_t flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct vm_area_struct *vma;
	struct file *file;
	unsigned char *buf;
	loff_t pos = 0;
	ssize_t written;
	int ret;

	file = shmem_file_setup("user4k-zap-test", len, EMPTY_VMA_FLAGS);
	if (IS_ERR(file))
		return NULL;
	if (kunit_add_action_or_reset(test, zap_test_file_put, file))
		return NULL;

	buf = kunit_kzalloc(test, len, GFP_KERNEL);
	if (!buf)
		return NULL;
	memset(buf, 0x5a, len);
	written = kernel_write(file, buf, len, &pos);
	if (written != (ssize_t)len)
		return NULL;

	vma = vm_area_alloc(mm);
	if (!vma)
		return NULL;
	vma->vm_start = base;
	vma->vm_end = base + len;
	vma_set_page_offset(vma, (struct vm_page_offset) {});
	vm_flags_init(vma, flags);
	vma->vm_file = get_file(file);
	vma->vm_page_prot = vm_get_page_prot(flags);
	mmap_write_lock(mm);
	ret = vfs_mmap(file, vma);
	if (!ret) {
		vma_set_page_prot(vma);
		ret = insert_vm_struct(mm, vma);
	}
	mmap_write_unlock(mm);
	if (ret) {
		fput(vma->vm_file);
		vm_area_free(vma);
		return NULL;
	}
	return vma;
}

static struct vm_area_struct *zap_test_anon_vma(struct mm_struct *mm,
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

static bool zap_test_fault(struct vm_area_struct *vma, unsigned long addr,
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

static bool zap_test_read_pte(struct mm_struct *mm, unsigned long addr,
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

static void zap_test_disarm_action(void *arg)
{
	struct vm_area_struct *vma = arg;
	struct mm_struct *mm = vma->vm_mm;

	mmap_write_lock(mm);
	vma_start_write(vma);
	vma->vm_userfaultfd_ctx.ctx = NULL;
	vma_flags_clear(&vma->flags, VMA_UFFD_WP_BIT);
	mmap_write_unlock(mm);
}

static bool zap_test_arm_uffd_wp(struct kunit *test, struct vm_area_struct *vma,
				 struct userfaultfd_ctx *ctx)
{
	struct mm_struct *mm = vma->vm_mm;

	mmap_write_lock(mm);
	vma_start_write(vma);
	vma->vm_userfaultfd_ctx.ctx = ctx;
	vma_flags_set(&vma->flags, VMA_UFFD_WP_BIT);
	mmap_write_unlock(mm);
	return kunit_add_action_or_reset(test, zap_test_disarm_action, vma) == 0;
}

static long zap_test_wp_page(struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_struct *mm = vma->vm_mm;
	long ret;

	mmap_read_lock(mm);
	ret = uffd_wp_range(vma, addr, SZ_4K, true);
	mmap_read_unlock(mm);
	return ret;
}

static bool zap_test_supported(void)
{
	unsigned long host_page = PAGE_SIZE;

	return host_page > SZ_4K && uffd_supports_wp_marker();
}

static void zap_subpage_cow_shmem_preserves_uffd_wp_marker(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct userfaultfd_ctx ctx = {};
	pte_t pte;

	if (!zap_test_supported()) {
		kunit_skip(test, "requires host PAGE_SIZE > 4K and uffd-wp markers");
		return;
	}

	mm = zap_test_mm(test);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = zap_test_shmem_private_vma(test, mm, ZAP_TEST_VA, PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	ctx.mm = mm;
	ctx.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
	KUNIT_ASSERT_TRUE(test, zap_test_arm_uffd_wp(test, vma, &ctx));

	/* Write fault creates an anonymous COW subpage inside the private shmem VMA. */
	KUNIT_ASSERT_TRUE(test, zap_test_fault(vma, ZAP_TEST_VA, true));
	KUNIT_ASSERT_TRUE(test, zap_test_read_pte(mm, ZAP_TEST_VA, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));
	KUNIT_ASSERT_TRUE(test, PageAnon(pfn_to_page(PHYS_PFN(pte_phys_mm(mm, pte)))));

	KUNIT_ASSERT_EQ(test, zap_test_wp_page(vma, ZAP_TEST_VA), 1L);

	KUNIT_ASSERT_TRUE(test, zap_test_read_pte(mm, ZAP_TEST_VA, &pte));
	KUNIT_ASSERT_TRUE(test, pte_present(pte));
	KUNIT_ASSERT_TRUE(test, pte_uffd(pte));

	/* MADV_DONTNEED-style zap (no ZAP_FLAG_DROP_MARKER) must preserve uffd-wp. */
	mmap_read_lock(mm);
	zap_vma_range(vma, ZAP_TEST_VA, SZ_4K);
	mmap_read_unlock(mm);

	KUNIT_ASSERT_TRUE(test, zap_test_read_pte(mm, ZAP_TEST_VA, &pte));
	KUNIT_EXPECT_FALSE(test, pte_present(pte));
	KUNIT_EXPECT_TRUE(test, pte_is_uffd_wp_marker(pte));

	/* Subsequent read fault must keep uffd-wp armed on the backing shmem leaf. */
	KUNIT_ASSERT_TRUE(test, zap_test_fault(vma, ZAP_TEST_VA, false));
	KUNIT_ASSERT_TRUE(test, zap_test_read_pte(mm, ZAP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_present(pte));
	KUNIT_EXPECT_TRUE(test, pte_uffd(pte));
}

static void zap_subpage_cow_shmem_drop_markers_clears_pte(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct userfaultfd_ctx ctx = {};
	struct zap_details details = { .zap_flags = ZAP_FLAG_DROP_MARKER };
	struct mmu_gather tlb;
	pte_t pte;

	if (!zap_test_supported()) {
		kunit_skip(test, "requires host PAGE_SIZE > 4K and uffd-wp markers");
		return;
	}

	mm = zap_test_mm(test);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = zap_test_shmem_private_vma(test, mm, ZAP_TEST_VA, PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	ctx.mm = mm;
	ctx.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
	KUNIT_ASSERT_TRUE(test, zap_test_arm_uffd_wp(test, vma, &ctx));

	KUNIT_ASSERT_TRUE(test, zap_test_fault(vma, ZAP_TEST_VA, true));
	KUNIT_ASSERT_EQ(test, zap_test_wp_page(vma, ZAP_TEST_VA), 1L);

	mmap_read_lock(mm);
	tlb_gather_mmu(&tlb, mm);
	zap_vma_range_batched(&tlb, vma, ZAP_TEST_VA, SZ_4K, &details);
	tlb_finish_mmu(&tlb);
	mmap_read_unlock(mm);

	KUNIT_ASSERT_TRUE(test, zap_test_read_pte(mm, ZAP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_none(pte));
}

static void zap_subpage_cow_shmem_non_wp_clears_pte(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct userfaultfd_ctx ctx = {};
	pte_t pte;

	if (!zap_test_supported()) {
		kunit_skip(test, "requires host PAGE_SIZE > 4K and uffd-wp markers");
		return;
	}

	mm = zap_test_mm(test);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = zap_test_shmem_private_vma(test, mm, ZAP_TEST_VA, PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	ctx.mm = mm;
	ctx.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
	KUNIT_ASSERT_TRUE(test, zap_test_arm_uffd_wp(test, vma, &ctx));

	KUNIT_ASSERT_TRUE(test, zap_test_fault(vma, ZAP_TEST_VA, true));
	mmap_read_lock(mm);
	zap_vma_range(vma, ZAP_TEST_VA, SZ_4K);
	mmap_read_unlock(mm);

	KUNIT_ASSERT_TRUE(test, zap_test_read_pte(mm, ZAP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_none(pte));
}

static void zap_subpage_anon_vma_wp_clears_pte(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct userfaultfd_ctx ctx = {};
	pte_t pte;

	if (!zap_test_supported()) {
		kunit_skip(test, "requires host PAGE_SIZE > 4K and uffd-wp markers");
		return;
	}

	mm = zap_test_mm(test);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = zap_test_anon_vma(mm, ZAP_TEST_VA, PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	ctx.mm = mm;
	ctx.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
	KUNIT_ASSERT_TRUE(test, zap_test_arm_uffd_wp(test, vma, &ctx));

	KUNIT_ASSERT_TRUE(test, zap_test_fault(vma, ZAP_TEST_VA, true));
	KUNIT_ASSERT_EQ(test, zap_test_wp_page(vma, ZAP_TEST_VA), 1L);

	mmap_read_lock(mm);
	zap_vma_range(vma, ZAP_TEST_VA, SZ_4K);
	mmap_read_unlock(mm);

	KUNIT_ASSERT_TRUE(test, zap_test_read_pte(mm, ZAP_TEST_VA, &pte));
	KUNIT_EXPECT_TRUE(test, pte_none(pte));
}

static void zap_subpage_cow_shmem_reclaim_pt_keeps_table(struct kunit *test)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	struct userfaultfd_ctx ctx = {};
	struct zap_details details = { .reclaim_pt = true };
	struct mmu_gather tlb;
	pte_t pte;

	if (!zap_test_supported()) {
		kunit_skip(test, "requires host PAGE_SIZE > 4K and uffd-wp markers");
		return;
	}

	mm = zap_test_mm(test);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = zap_test_shmem_private_vma(test, mm, ZAP_TEST_VA, SZ_2M);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	ctx.mm = mm;
	ctx.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
	KUNIT_ASSERT_TRUE(test, zap_test_arm_uffd_wp(test, vma, &ctx));

	KUNIT_ASSERT_TRUE(test, zap_test_fault(vma, ZAP_TEST_VA, true));
	KUNIT_ASSERT_EQ(test, zap_test_wp_page(vma, ZAP_TEST_VA), 1L);

	/*
	 * Full PMD-span zap with reclaim_pt=true must keep the PTE table when
	 * zap_present_subpage() installs a uffd-wp marker and sets *any_skipped.
	 */
	mmap_read_lock(mm);
	tlb_gather_mmu(&tlb, mm);
	zap_vma_range_batched(&tlb, vma, ZAP_TEST_VA, SZ_2M, &details);
	tlb_finish_mmu(&tlb);
	mmap_read_unlock(mm);

	KUNIT_ASSERT_TRUE(test, zap_test_read_pte(mm, ZAP_TEST_VA, &pte));
	KUNIT_EXPECT_FALSE(test, pte_present(pte));
	KUNIT_EXPECT_TRUE(test, pte_is_uffd_wp_marker(pte));
}

static struct kunit_case user_subpage_zap_test_cases[] = {
	KUNIT_CASE(zap_subpage_cow_shmem_preserves_uffd_wp_marker),
	KUNIT_CASE(zap_subpage_cow_shmem_drop_markers_clears_pte),
	KUNIT_CASE(zap_subpage_cow_shmem_non_wp_clears_pte),
	KUNIT_CASE(zap_subpage_anon_vma_wp_clears_pte),
	KUNIT_CASE(zap_subpage_cow_shmem_reclaim_pt_keeps_table),
	{}
};

static struct kunit_suite user_subpage_zap_test_suite = {
	.name = "user-subpage-zap",
	.test_cases = user_subpage_zap_test_cases,
};

kunit_test_suite(user_subpage_zap_test_suite);
