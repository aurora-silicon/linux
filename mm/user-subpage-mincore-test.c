// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for non-native granule handling in mm/mincore.c.
 */

#include <kunit/test.h>
#include <linux/fs.h>
#include <linux/pgalloc.h>

#define MINCORE_TEST_VA		0x10000000UL

static void mincore_test_mm_free(void *arg)
{
	mmput(arg);
}

static void mincore_test_file_put(void *arg)
{
	fput(arg);
}

static int mincore_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *mincore_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, mincore_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && mincore_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct file *mincore_test_shmem_file(struct kunit *test, unsigned long size)
{
	struct file *file = shmem_file_setup("mincore-subpage-test", size,
					     EMPTY_VMA_FLAGS);

	if (IS_ERR(file))
		return file;
	if (kunit_add_action_or_reset(test, mincore_test_file_put, file))
		return ERR_PTR(-ENOMEM);
	return file;
}

static struct vm_area_struct *mincore_test_file_vma(struct mm_struct *mm,
						    struct file *file,
						    unsigned long start,
						    unsigned long len,
						    unsigned long offset)
{
	vm_flags_t flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE |
			   VM_SHARED | VM_MAYSHARE;
	struct vm_area_struct *vma;
	int ret;

	vma = vm_area_alloc(mm);
	if (!vma)
		return NULL;
	vma->vm_start = start;
	vma->vm_end = start + len;
	vma_set_page_offset(vma, (struct vm_page_offset) {
		.index = offset >> PAGE_SHIFT,
		.offset = offset & ~PAGE_MASK,
	});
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

static struct vm_area_struct *mincore_test_anon_vma(struct mm_struct *mm,
						    unsigned long start,
						    unsigned long len)
{
	vm_flags_t flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE;
	struct vm_area_struct *vma;
	int ret;

	vma = vm_area_alloc(mm);
	if (!vma)
		return NULL;
	vma_set_anonymous(vma);
	vma->vm_start = start;
	vma->vm_end = start + len;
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

static long mincore_test_run(struct mm_struct *mm, unsigned long start,
			     unsigned long pages, unsigned char *vec)
{
	struct vm_area_struct *vma;
	long ret;

	vma = vma_start_read_unlocked(mm, start);
	if (!vma)
		return -ENOMEM;
	ret = do_mincore(vma, start, pages, vec);
	vma_end_read(vma);
	return ret;
}

static int mincore_test_alloc_empty_ptes(struct mm_struct *mm, unsigned long addr)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	int ret = 0;

	mmap_write_lock(mm);
	pgd = pgd_offset(mm, addr);
	p4d = p4d_alloc(mm, pgd, addr);
	if (!p4d) {
		ret = -ENOMEM;
		goto out;
	}
	pud = pud_alloc(mm, p4d, addr);
	if (!pud) {
		ret = -ENOMEM;
		goto out;
	}
	pmd = pmd_alloc(mm, pud, addr);
	if (!pmd) {
		ret = -ENOMEM;
		goto out;
	}
	if (pte_alloc(mm, pmd))
		ret = -ENOMEM;
out:
	mmap_write_unlock(mm);
	return ret;
}

static void mincore_coarse_unmapped_file(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct mm_struct *mm;
	struct file *file;
	struct vm_area_struct *vma;
	unsigned char vec[3] = { 0xaa, 0xaa, 0xaa };
	unsigned char *buf;
	loff_t pos;

	if (host_page >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	buf = kunit_kzalloc(test, SZ_64K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf, 0x5a, SZ_64K);

	file = mincore_test_shmem_file(test, 3 * SZ_64K);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));

	/* Leaf 0: all native pages cached. Leaf 1: only first native page cached. */
	pos = 0;
	KUNIT_ASSERT_EQ(test, kernel_write(file, buf, SZ_64K, &pos), (ssize_t)SZ_64K);
	pos = SZ_64K;
	KUNIT_ASSERT_EQ(test, kernel_write(file, buf, PAGE_SIZE, &pos), (ssize_t)PAGE_SIZE);

	mm = mincore_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = mincore_test_file_vma(mm, file, MINCORE_TEST_VA, 3 * SZ_64K, 0);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	/* Hole path (no page tables allocated yet). */
	KUNIT_ASSERT_EQ(test, mincore_test_run(mm, MINCORE_TEST_VA, 3, vec), 3L);
	KUNIT_EXPECT_EQ(test, vec[0], (unsigned char)1);
	KUNIT_EXPECT_EQ(test, vec[1], (unsigned char)0);
	KUNIT_EXPECT_EQ(test, vec[2], (unsigned char)0);

	/* Populate remaining native pages of leaf 1; leaf 1 must now be resident. */
	pos = SZ_64K + PAGE_SIZE;
	KUNIT_ASSERT_EQ(test, kernel_write(file, buf, SZ_64K - PAGE_SIZE, &pos),
			(ssize_t)(SZ_64K - PAGE_SIZE));

	memset(vec, 0xaa, sizeof(vec));
	KUNIT_ASSERT_EQ(test, mincore_test_run(mm, MINCORE_TEST_VA, 3, vec), 3L);
	KUNIT_EXPECT_EQ(test, vec[0], (unsigned char)1);
	KUNIT_EXPECT_EQ(test, vec[1], (unsigned char)1);
	KUNIT_EXPECT_EQ(test, vec[2], (unsigned char)0);

	/* PTE-none path inside mincore_pte_range() under PTL. */
	KUNIT_ASSERT_EQ(test, mincore_test_alloc_empty_ptes(mm, MINCORE_TEST_VA), 0);
	memset(vec, 0xaa, sizeof(vec));
	KUNIT_ASSERT_EQ(test, mincore_test_run(mm, MINCORE_TEST_VA, 3, vec), 3L);
	KUNIT_EXPECT_EQ(test, vec[0], (unsigned char)1);
	KUNIT_EXPECT_EQ(test, vec[1], (unsigned char)1);
	KUNIT_EXPECT_EQ(test, vec[2], (unsigned char)0);
}

static void mincore_coarse_anon_present_and_none(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	unsigned char vec[2] = { 0xaa, 0xaa };
	vm_fault_t fault;

	if (host_page >= SZ_64K) {
		kunit_skip(test, "coarse 64K requires host PAGE_SIZE < 64K");
		return;
	}

	mm = mincore_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = mincore_test_anon_vma(mm, MINCORE_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, MINCORE_TEST_VA,
				FAULT_FLAG_WRITE | FAULT_FLAG_REMOTE, NULL);
	mmap_read_unlock(mm);
	KUNIT_ASSERT_EQ(test, fault & (VM_FAULT_ERROR | VM_FAULT_RETRY), 0U);

	KUNIT_ASSERT_EQ(test, mincore_test_run(mm, MINCORE_TEST_VA, 2, vec), 2L);
	KUNIT_EXPECT_EQ(test, vec[0], (unsigned char)1);
	KUNIT_EXPECT_EQ(test, vec[1], (unsigned char)0);
}

static void mincore_subpage_4k_file_and_anon(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	unsigned long nr_sub = PAGE_SIZE / SZ_4K;
	unsigned long total = 2 * nr_sub - 1;
	struct mm_struct *mm;
	struct file *file;
	struct vm_area_struct *vma;
	unsigned char vec[32];
	unsigned char *buf;
	vm_fault_t fault;
	loff_t pos = 0;
	unsigned long i;

	if (host_page <= SZ_4K) {
		kunit_skip(test, "subpage 4K requires host PAGE_SIZE > 4K");
		return;
	}

	buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf, 0x33, PAGE_SIZE);

	file = mincore_test_shmem_file(test, 2 * PAGE_SIZE);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	KUNIT_ASSERT_EQ(test, kernel_write(file, buf, PAGE_SIZE, &pos), (ssize_t)PAGE_SIZE);

	mm = mincore_test_mm(test, 12);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = mincore_test_file_vma(mm, file, MINCORE_TEST_VA, total * SZ_4K, SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, vma);

	memset(vec, 0xaa, sizeof(vec));
	KUNIT_ASSERT_EQ(test, mincore_test_run(mm, MINCORE_TEST_VA, total, vec),
			(long)total);
	for (i = 0; i < nr_sub - 1; i++)
		KUNIT_EXPECT_EQ(test, vec[i], (unsigned char)1);
	for (; i < total; i++)
		KUNIT_EXPECT_EQ(test, vec[i], (unsigned char)0);

	/* Fault first 4K leaf and re-check mixed present + pte_none entries. */
	mmap_read_lock(mm);
	fault = handle_mm_fault(vma, MINCORE_TEST_VA, FAULT_FLAG_REMOTE, NULL);
	mmap_read_unlock(mm);
	KUNIT_ASSERT_EQ(test, fault & (VM_FAULT_ERROR | VM_FAULT_RETRY), 0U);

	memset(vec, 0xaa, sizeof(vec));
	KUNIT_ASSERT_EQ(test, mincore_test_run(mm, MINCORE_TEST_VA, total, vec),
			(long)total);
	for (i = 0; i < nr_sub - 1; i++)
		KUNIT_EXPECT_EQ(test, vec[i], (unsigned char)1);
	for (; i < total; i++)
		KUNIT_EXPECT_EQ(test, vec[i], (unsigned char)0);
}

static void mincore_pud_entry_granule_count(struct kunit *test)
{
	unsigned long host_page = PAGE_SIZE;
	unsigned char vec[(2 * SZ_64K) / SZ_4K + 1];
	pud_t pud = __pud(1UL << 2);
	struct mm_walk walk = {};

	if (!IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE) || !pud_is_huge(pud)) {
		kunit_skip(test, "requires CONFIG_TRANSPARENT_HUGEPAGE huge PUD detection");
		return;
	}

	if (host_page < SZ_64K) {
		struct mm_struct *mm = mincore_test_mm(test, 16);

		KUNIT_ASSERT_NOT_NULL(test, mm);
		memset(vec, 0xaa, sizeof(vec));
		walk.mm = mm;
		walk.private = vec;
		walk.action = ACTION_SUBTREE;

		KUNIT_ASSERT_EQ(test, mincore_pud_entry(&pud, MINCORE_TEST_VA,
							MINCORE_TEST_VA + 2 * SZ_64K,
							&walk), 0);
		KUNIT_EXPECT_EQ(test, walk.action, ACTION_CONTINUE);
		KUNIT_EXPECT_PTR_EQ(test, walk.private, vec + 2);
		KUNIT_EXPECT_EQ(test, vec[0], (unsigned char)1);
		KUNIT_EXPECT_EQ(test, vec[1], (unsigned char)1);
		KUNIT_EXPECT_EQ(test, vec[2], (unsigned char)0xaa);
	}

	if (host_page > SZ_4K) {
		unsigned long nr_sub = host_page / SZ_4K;
		struct mm_struct *mm = mincore_test_mm(test, 12);
		unsigned long i;

		KUNIT_ASSERT_NOT_NULL(test, mm);
		memset(vec, 0xaa, sizeof(vec));
		walk.mm = mm;
		walk.private = vec;
		walk.action = ACTION_SUBTREE;

		KUNIT_ASSERT_EQ(test, mincore_pud_entry(&pud, MINCORE_TEST_VA,
							MINCORE_TEST_VA + PAGE_SIZE,
							&walk), 0);
		KUNIT_EXPECT_EQ(test, walk.action, ACTION_CONTINUE);
		KUNIT_EXPECT_PTR_EQ(test, walk.private, vec + nr_sub);
		for (i = 0; i < nr_sub; i++)
			KUNIT_EXPECT_EQ(test, vec[i], (unsigned char)1);
		KUNIT_EXPECT_EQ(test, vec[nr_sub], (unsigned char)0xaa);
	}
}

static struct kunit_case user_subpage_mincore_cases[] = {
	KUNIT_CASE(mincore_coarse_unmapped_file),
	KUNIT_CASE(mincore_coarse_anon_present_and_none),
	KUNIT_CASE(mincore_subpage_4k_file_and_anon),
	KUNIT_CASE(mincore_pud_entry_granule_count),
	{}
};

static struct kunit_suite user_subpage_mincore_suite = {
	.name = "user-subpage-mincore",
	.test_cases = user_subpage_mincore_cases,
};

kunit_test_suite(user_subpage_mincore_suite);
