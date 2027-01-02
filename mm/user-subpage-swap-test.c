// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for coarse-granule swap unuse in mm/user-subpage-swap.c.
 */

#include <kunit/test.h>
#include <linux/delay.h>
#include <linux/mm.h>
#include <linux/percpu-refcount.h>
#include <linux/pgalloc.h>
#include <linux/rmap.h>
#include <linux/workqueue.h>

#define SWAP_TEST_VA		0x10000000UL

struct swap_test_dev {
	struct swap_info_struct *si;
	struct swap_cluster_info *ci;
	struct swap_table *table;
	unsigned int type;
	unsigned int reserved_slots;
	long nr_swap_pages_before;
};

struct swap_test_folio_ctx {
	struct folio *folio;
};

struct swap_test_wb_ctx {
	struct delayed_work work;
	struct folio *folio;
	bool completed;
};

static void swap_test_ref_noop(struct percpu_ref *ref)
{
}

static void swap_test_mm_free(void *arg)
{
	mmput(arg);
	lru_add_drain_all();
}

static void swap_test_folio_cleanup(void *arg)
{
	struct swap_test_folio_ctx *ctx = arg;
	struct folio *folio = ctx->folio;
	unsigned int i;

	if (!folio)
		return;

	folio_lock(folio);
	folio_wait_writeback(folio);
	if (folio_test_swapcache(folio))
		swap_cache_del_folio(folio);
	folio_unlock(folio);

	for (i = 0; i < folio_nr_pages(folio); i++)
		ClearPageHWPoison(folio_page(folio, i));

	folio_put(folio);
	ctx->folio = NULL;
}

static void swap_test_wb_work_fn(struct work_struct *work)
{
	struct swap_test_wb_ctx *wb =
		container_of(to_delayed_work(work), struct swap_test_wb_ctx, work);

	if (wb->folio && folio_test_writeback(wb->folio))
		folio_end_writeback(wb->folio);
	WRITE_ONCE(wb->completed, true);
}

static void swap_test_wb_cleanup(void *arg)
{
	struct swap_test_wb_ctx *wb = arg;

	cancel_delayed_work_sync(&wb->work);
	if (wb->folio && folio_test_writeback(wb->folio))
		folio_end_writeback(wb->folio);
}

static void swap_test_dev_cleanup(void *arg)
{
	struct swap_test_dev *dev = arg;
	struct swap_info_struct *si = dev->si;
	long cur;

	if (!si)
		return;

	WRITE_ONCE(swap_info[dev->type], NULL);
	synchronize_rcu();
	percpu_ref_exit(&si->users);

	/* Restore global nr_swap_pages if slots from this synthetic device were freed. */
	cur = atomic_long_read(&nr_swap_pages);
	if (cur != dev->nr_swap_pages_before)
		atomic_long_sub(cur - dev->nr_swap_pages_before, &nr_swap_pages);
}

static struct swap_test_dev *swap_test_create_dev(struct kunit *test,
						  unsigned int nr_slots,
						  unsigned long extra_flags)
{
	struct swap_test_dev *dev;
	struct swap_info_struct *si;
	struct swap_cluster_info *ci;
	struct swap_table *table;
	unsigned int type, i;
	int found = -1;

	/* Pick an unused high swap_info[] slot to avoid colliding with real swap. */
	for (type = MAX_SWAPFILES; type > 0; type--) {
		if (!READ_ONCE(swap_info[type - 1])) {
			found = type - 1;
			break;
		}
	}
	KUNIT_ASSERT_GE(test, found, 0);

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	si = kunit_kzalloc(test, sizeof(*si), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, si);
	ci = kunit_kzalloc(test, sizeof(*ci), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ci);
	table = kunit_kzalloc(test, sizeof(*table), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);

#ifdef CONFIG_MEMCG
	ci->memcg_table = kunit_kzalloc(test, sizeof(*ci->memcg_table), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ci->memcg_table);
#endif
#if !SWAP_TABLE_HAS_ZEROFLAG
	ci->zero_bitmap = kunit_kcalloc(test, BITS_TO_LONGS(SWAPFILE_CLUSTER),
					sizeof(unsigned long), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ci->zero_bitmap);
#endif

	spin_lock_init(&si->lock);
	spin_lock_init(&si->global_cluster_lock);
	INIT_LIST_HEAD(&si->free_clusters);
	INIT_LIST_HEAD(&si->full_clusters);
	INIT_LIST_HEAD(&si->discard_clusters);
	for (i = 0; i < SWAP_NR_ORDERS; i++) {
		INIT_LIST_HEAD(&si->nonfull_clusters[i]);
		INIT_LIST_HEAD(&si->frag_clusters[i]);
	}

	KUNIT_ASSERT_EQ(test,
			percpu_ref_init(&si->users, swap_test_ref_noop, 0, GFP_KERNEL),
			0);

	si->type = found;
	si->flags = SWP_USED | extra_flags;
	si->max = SWAPFILE_CLUSTER;
	si->pages = SWAPFILE_CLUSTER - 1;
	si->cluster_info = ci;

	spin_lock_init(&ci->lock);
	rcu_assign_pointer(ci->table, table->entries);
	ci->flags = CLUSTER_FLAG_NONFULL;
	ci->order = 0;
	INIT_LIST_HEAD(&ci->list);
	list_add(&ci->list, &si->nonfull_clusters[0]);

	/* Keep slot 0 reserved as SWP_TB_BAD so ci->count never drops to 0. */
	atomic_long_set(&table->entries[0], SWP_TB_BAD);
	ci->count = 1 + nr_slots;
	atomic_long_set(&si->inuse_pages, 1 + nr_slots);

	for (i = 0; i < nr_slots; i++)
		atomic_long_set(&table->entries[nr_slots + i],
				__swp_tb_mk_count(shadow_to_swp_tb(NULL, 0), 1));

	dev->si = si;
	dev->ci = ci;
	dev->table = table;
	dev->type = found;
	dev->reserved_slots = nr_slots;
	dev->nr_swap_pages_before = atomic_long_read(&nr_swap_pages);

	/* Publish swap_info[found] after initializing si/ci fields. */
	smp_store_release(&swap_info[found], si);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, swap_test_dev_cleanup, dev),
			0);
	return dev;
}

static struct folio *swap_test_add_cached_folio(struct kunit *test,
						struct swap_test_dev *dev,
						unsigned int order,
						unsigned int offset,
						bool uptodate)
{
	struct swap_test_folio_ctx *fctx;
	struct folio *folio;
	swp_entry_t entry = swp_entry(dev->type, offset);

	fctx = kunit_kzalloc(test, sizeof(*fctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fctx);

	folio = folio_alloc(GFP_KERNEL | __GFP_ZERO, order);
	KUNIT_ASSERT_NOT_NULL(test, folio);
	__folio_set_swapbacked(folio);
	if (uptodate)
		__folio_mark_uptodate(folio);

	fctx->folio = folio;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, swap_test_folio_cleanup, fctx),
			0);

	folio_lock(folio);
	spin_lock(&dev->ci->lock);
	__swap_cache_add_folio(dev->ci, folio, entry);
	spin_unlock(&dev->ci->lock);
	folio_unlock(folio);

	return folio;
}

static int swap_test_select_granule(struct mm_struct *mm, unsigned int shift)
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

static struct mm_struct *swap_test_mm(struct kunit *test, unsigned int shift)
{
	struct mm_struct *mm = mm_alloc();

	if (!mm)
		return NULL;
	if (kunit_add_action_or_reset(test, swap_test_mm_free, mm))
		return NULL;
	if (shift != PAGE_SHIFT && swap_test_select_granule(mm, shift))
		return NULL;
	return mm;
}

static struct vm_area_struct *swap_test_vma(struct mm_struct *mm,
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

static pmd_t *swap_test_install_coarse_swap_pte(struct kunit *test,
						struct vm_area_struct *vma,
						unsigned long addr,
						swp_entry_t entry,
						bool exclusive,
						pte_t *out_pte)
{
	struct mm_struct *mm = vma->vm_mm;
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep, ptent;
	spinlock_t *ptl; /* protects target PTE */

	mmap_write_lock(mm);
	KUNIT_ASSERT_EQ(test, anon_vma_prepare(vma), 0);
	pgd = pgd_offset(mm, addr);
	p4d = p4d_alloc(mm, pgd, addr);
	KUNIT_ASSERT_NOT_NULL(test, p4d);
	pud = pud_alloc(mm, p4d, addr);
	KUNIT_ASSERT_NOT_NULL(test, pud);
	pmd = pmd_alloc(mm, pud, addr);
	KUNIT_ASSERT_NOT_NULL(test, pmd);
	KUNIT_ASSERT_EQ(test, pte_alloc(mm, pmd), 0);

	ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
	KUNIT_ASSERT_NOT_NULL(test, ptep);
	ptent = swp_entry_to_pte(entry);
	if (exclusive)
		ptent = pte_swp_mkexclusive(ptent);
	set_pte_at(mm, addr, ptep, ptent);
	inc_mm_counter(mm, MM_SWAPENTS);
	pte_unmap_unlock(ptep, ptl);
	mmap_write_unlock(mm);

	*out_pte = ptent;
	return pmd;
}

static pte_t swap_test_read_pte(struct kunit *test, struct mm_struct *mm,
				pmd_t *pmd, unsigned long addr)
{
	spinlock_t *ptl; /* protects target PTE */
	pte_t *ptep, val;

	mmap_read_lock(mm);
	ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
	KUNIT_ASSERT_NOT_NULL(test, ptep);
	val = ptep_get(ptep);
	pte_unmap_unlock(ptep, ptl);
	mmap_read_unlock(mm);
	return val;
}

/*
 * A read-error (!uptodate) swapcache folio covering the first native page of a
 * coarse 64K swap PTE must be converted to a poisoned swap marker during
 * swapoff, releasing both the cached slot and the remaining unfetched slots.
 */
static void user64k_swap_unuse_coarse_read_error_test(struct kunit *test)
{
	struct swap_test_dev *dev;
	struct folio *folio;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	pmd_t *pmd;
	pte_t swp_pte, after;
	swp_entry_t entry;
	unsigned int nr, i;
	int ret;

	if (PAGE_SHIFT >= 16)
		kunit_skip(test, "coarse 64K user granule requires PAGE_SIZE < 64K");

	nr = SZ_64K / PAGE_SIZE;
	dev = swap_test_create_dev(test, nr, 0);
	entry = swp_entry(dev->type, nr);

	/* Slot 0 is an order-0 !uptodate folio; slots 1..nr-1 stay uncached shadows. */
	folio = swap_test_add_cached_folio(test, dev, 0, nr, false);

	mm = swap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = swap_test_vma(mm, SWAP_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	pmd = swap_test_install_coarse_swap_pte(test, vma, SWAP_TEST_VA, entry,
						true, &swp_pte);

	mmap_read_lock(mm);
	ret = swap_unuse_coarse_pte(vma, pmd, SWAP_TEST_VA, swp_pte);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 0);
	after = swap_test_read_pte(test, mm, pmd, SWAP_TEST_VA);
	KUNIT_EXPECT_FALSE(test, pte_present(after));
	KUNIT_EXPECT_TRUE(test, softleaf_is_poison_marker(softleaf_from_pte(after)));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_SWAPENTS), 0L);
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 0L);
	KUNIT_EXPECT_FALSE(test, folio_test_swapcache(folio));
	KUNIT_EXPECT_EQ(test, dev->ci->count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&dev->si->inuse_pages), 1L);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test,
				  swp_tb_is_null(atomic_long_read(&dev->table->entries[nr + i])));
}

/*
 * A PageHWPoison tail page in a coarse swapcache folio must install an
 * hwpoison entry pointing at the poisoned subpage and release all nr slots.
 */
static void user64k_swap_unuse_coarse_hwpoison_test(struct kunit *test)
{
	struct swap_test_dev *dev;
	struct folio *folio;
	struct page *poisoned_page;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	pmd_t *pmd;
	pte_t swp_pte, after;
	swp_entry_t entry;
	softleaf_t leaf;
	unsigned int nr, order, i;
	int ret;

	if (!IS_ENABLED(CONFIG_MEMORY_FAILURE))
		kunit_skip(test, "CONFIG_MEMORY_FAILURE disabled");
	if (PAGE_SHIFT >= 16)
		kunit_skip(test, "coarse 64K user granule requires PAGE_SIZE < 64K");

	nr = SZ_64K / PAGE_SIZE;
	order = ilog2(nr);
	dev = swap_test_create_dev(test, nr, 0);
	entry = swp_entry(dev->type, nr);

	folio = swap_test_add_cached_folio(test, dev, order, nr, true);
	poisoned_page = folio_page(folio, nr - 1);
	SetPageHWPoison(poisoned_page);

	mm = swap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = swap_test_vma(mm, SWAP_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	pmd = swap_test_install_coarse_swap_pte(test, vma, SWAP_TEST_VA, entry,
						true, &swp_pte);

	mmap_read_lock(mm);
	ret = swap_unuse_coarse_pte(vma, pmd, SWAP_TEST_VA, swp_pte);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 0);
	after = swap_test_read_pte(test, mm, pmd, SWAP_TEST_VA);
	KUNIT_EXPECT_FALSE(test, pte_present(after));
	leaf = softleaf_from_pte(after);
	KUNIT_ASSERT_TRUE(test, softleaf_is_hwpoison(leaf));
	KUNIT_EXPECT_EQ(test, softleaf_to_pfn(leaf), page_to_pfn(poisoned_page));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_SWAPENTS), 0L);
	KUNIT_EXPECT_FALSE(test, folio_test_swapcache(folio));
	KUNIT_EXPECT_EQ(test, dev->ci->count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&dev->si->inuse_pages), 1L);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test,
				  swp_tb_is_null(atomic_long_read(&dev->table->entries[nr + i])));
}

/*
 * Mid-loop HWPoison across distinct order-0 folios must release earlier cached
 * folios, the poisoned folio, AND any unfetched cached/uncached trailing slots.
 */
static void user64k_swap_unuse_coarse_mixed_hwpoison_unfetched_test(struct kunit *test)
{
	struct swap_test_dev *dev;
	struct folio *f0, *f1, *f2;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	pmd_t *pmd;
	pte_t swp_pte, after;
	swp_entry_t entry;
	softleaf_t leaf;
	unsigned int nr, i;
	int ret;

	if (!IS_ENABLED(CONFIG_MEMORY_FAILURE))
		kunit_skip(test, "CONFIG_MEMORY_FAILURE disabled");
	if (PAGE_SHIFT >= 16)
		kunit_skip(test, "coarse 64K user granule requires PAGE_SIZE < 64K");

	nr = SZ_64K / PAGE_SIZE;
	KUNIT_ASSERT_GE(test, nr, 4U);
	dev = swap_test_create_dev(test, nr, 0);
	entry = swp_entry(dev->type, nr);

	/* f0 clean, f1 poisoned, f2 unfetched cached folio, slot 3 uncached shadow. */
	f0 = swap_test_add_cached_folio(test, dev, 0, nr, true);
	f1 = swap_test_add_cached_folio(test, dev, 0, nr + 1, true);
	f2 = swap_test_add_cached_folio(test, dev, 0, nr + 2, true);
	SetPageHWPoison(&f1->page);

	mm = swap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = swap_test_vma(mm, SWAP_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	pmd = swap_test_install_coarse_swap_pte(test, vma, SWAP_TEST_VA, entry,
						true, &swp_pte);

	mmap_read_lock(mm);
	ret = swap_unuse_coarse_pte(vma, pmd, SWAP_TEST_VA, swp_pte);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 0);
	after = swap_test_read_pte(test, mm, pmd, SWAP_TEST_VA);
	leaf = softleaf_from_pte(after);
	KUNIT_ASSERT_TRUE(test, softleaf_is_hwpoison(leaf));
	KUNIT_EXPECT_EQ(test, softleaf_to_pfn(leaf), page_to_pfn(&f1->page));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_SWAPENTS), 0L);
	KUNIT_EXPECT_FALSE(test, folio_test_swapcache(f0));
	KUNIT_EXPECT_FALSE(test, folio_test_swapcache(f1));
	KUNIT_EXPECT_FALSE(test, folio_test_swapcache(f2));
	KUNIT_EXPECT_EQ(test, dev->ci->count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&dev->si->inuse_pages), 1L);
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test,
				  swp_tb_is_null(atomic_long_read(&dev->table->entries[nr + i])));
}

/*
 * During swapoff, swap_unuse_coarse_pte() must wait for active writeback so
 * folio_free_swap() can drop swapcache and SWP_STABLE_WRITES preserves
 * RMAP_EXCLUSIVE.
 */
static void user64k_swap_unuse_coarse_writeback_wait_test(struct kunit *test)
{
	struct swap_test_dev *dev;
	struct swap_test_wb_ctx *wb;
	struct folio *folio;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	pmd_t *pmd;
	pte_t swp_pte, after;
	swp_entry_t entry;
	unsigned int nr, order, i;
	int ret;

	if (PAGE_SHIFT >= 16)
		kunit_skip(test, "coarse 64K user granule requires PAGE_SIZE < 64K");

	nr = SZ_64K / PAGE_SIZE;
	order = ilog2(nr);
	dev = swap_test_create_dev(test, nr, SWP_STABLE_WRITES);
	entry = swp_entry(dev->type, nr);

	folio = swap_test_add_cached_folio(test, dev, order, nr, true);
	mm = swap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = swap_test_vma(mm, SWAP_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	pmd = swap_test_install_coarse_swap_pte(test, vma, SWAP_TEST_VA, entry,
						true, &swp_pte);

	wb = kunit_kzalloc(test, sizeof(*wb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wb);
	wb->folio = folio;
	INIT_DELAYED_WORK(&wb->work, swap_test_wb_work_fn);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, swap_test_wb_cleanup, wb),
			0);

	folio_lock(folio);
	folio_start_writeback(folio);
	folio_unlock(folio);
	schedule_delayed_work(&wb->work, msecs_to_jiffies(20));

	mmap_read_lock(mm);
	ret = swap_unuse_coarse_pte(vma, pmd, SWAP_TEST_VA, swp_pte);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(wb->completed));
	KUNIT_EXPECT_FALSE(test, folio_test_writeback(folio));
	KUNIT_EXPECT_FALSE(test, folio_test_swapcache(folio));
	KUNIT_EXPECT_EQ(test, dev->ci->count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&dev->si->inuse_pages), 1L);

	after = swap_test_read_pte(test, mm, pmd, SWAP_TEST_VA);
	KUNIT_EXPECT_TRUE(test, pte_present(after));
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test, PageAnonExclusive(folio_page(folio, i)));
}

/*
 * swap_unuse_coarse_pte() must install a read-only, old PTE (matching
 * unuse_pte() and swap_unuse_subpage()), whereas a real do_swap_coarse_page()
 * page fault keeps installing a writable, young PTE.
 */
static void user64k_swap_unuse_coarse_clean_old_ro_pte_test(struct kunit *test)
{
	struct swap_test_dev *dev;
	struct folio *folio_unuse, *folio_fault;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	pmd_t *pmd;
	pte_t swp_unuse, swp_fault, after_unuse, after_fault;
	swp_entry_t entry_unuse, entry_fault;
	struct vm_fault vmf = {};
	unsigned int nr, order, i;
	int ret;

	if (PAGE_SHIFT >= 16)
		kunit_skip(test, "coarse 64K user granule requires PAGE_SIZE < 64K");

	nr = SZ_64K / PAGE_SIZE;
	order = ilog2(nr);
	dev = swap_test_create_dev(test, 2 * nr, 0);
	entry_unuse = swp_entry(dev->type, 2 * nr);
	entry_fault = swp_entry(dev->type, 3 * nr);

	folio_unuse = swap_test_add_cached_folio(test, dev, order, 2 * nr, true);
	folio_fault = swap_test_add_cached_folio(test, dev, order, 3 * nr, true);

	mm = swap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = swap_test_vma(mm, SWAP_TEST_VA, 2 * SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	pmd = swap_test_install_coarse_swap_pte(test, vma, SWAP_TEST_VA,
						entry_unuse, true, &swp_unuse);
	swap_test_install_coarse_swap_pte(test, vma, SWAP_TEST_VA + SZ_64K,
					  entry_fault, true, &swp_fault);

	/* swapoff path: must restore read-only, old PTE. */
	mmap_read_lock(mm);
	ret = swap_unuse_coarse_pte(vma, pmd, SWAP_TEST_VA, swp_unuse);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 0);
	after_unuse = swap_test_read_pte(test, mm, pmd, SWAP_TEST_VA);
	KUNIT_EXPECT_TRUE(test, pte_present(after_unuse));
	KUNIT_EXPECT_FALSE(test, pte_write(after_unuse));
	KUNIT_EXPECT_FALSE(test, pte_young(after_unuse));
	KUNIT_EXPECT_FALSE(test, folio_test_swapcache(folio_unuse));
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_TRUE(test, PageAnonExclusive(folio_page(folio_unuse, i)));

	/* Page-fault path: must still restore writable, young PTE. */
	vmf.vma = vma;
	vmf.address = SWAP_TEST_VA + SZ_64K;
	vmf.real_address = SWAP_TEST_VA + SZ_64K;
	vmf.pmd = pmd;
	vmf.orig_pte = swp_fault;
	mmap_read_lock(mm);
	KUNIT_EXPECT_EQ(test, do_swap_coarse_page(&vmf) & VM_FAULT_ERROR, 0U);
	mmap_read_unlock(mm);

	after_fault = swap_test_read_pte(test, mm, pmd, SWAP_TEST_VA + SZ_64K);
	KUNIT_EXPECT_TRUE(test, pte_present(after_fault));
	KUNIT_EXPECT_TRUE(test, pte_write(after_fault));
	KUNIT_EXPECT_TRUE(test, pte_young(after_fault));
	KUNIT_EXPECT_FALSE(test, folio_test_swapcache(folio_fault));
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_SWAPENTS), 0L);
	KUNIT_EXPECT_EQ(test, get_mm_counter_sum(mm, MM_ANONPAGES), 2L);
	KUNIT_EXPECT_EQ(test, dev->ci->count, 1U);
}

/*
 * When a secondary order-0 swapcache folio (count > 0) is under writeback,
 * swap_unuse_coarse_pte() must release earlier folio locks before waiting,
 * then finish unuse and free all nr swap slots without lockdep warnings.
 */
static void user64k_swap_unuse_coarse_multi_folio_writeback_test(struct kunit *test)
{
	struct swap_test_dev *dev;
	struct swap_test_wb_ctx *wb;
	struct folio *folios[SZ_64K / PAGE_SIZE];
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	pmd_t *pmd;
	pte_t swp_pte, after;
	swp_entry_t entry;
	unsigned int nr, i;
	int ret;

	if (PAGE_SHIFT >= 16)
		kunit_skip(test, "coarse 64K user granule requires PAGE_SIZE < 64K");

	nr = SZ_64K / PAGE_SIZE;
	KUNIT_ASSERT_GE(test, nr, 2U);
	dev = swap_test_create_dev(test, nr, SWP_STABLE_WRITES);
	entry = swp_entry(dev->type, nr);

	for (i = 0; i < nr; i++) {
		folios[i] = swap_test_add_cached_folio(test, dev, 0, nr + i, true);
		memset(folio_address(folios[i]), 0x41 + i, PAGE_SIZE);
	}

	mm = swap_test_mm(test, 16);
	KUNIT_ASSERT_NOT_NULL(test, mm);
	vma = swap_test_vma(mm, SWAP_TEST_VA, SZ_64K);
	KUNIT_ASSERT_NOT_NULL(test, vma);
	pmd = swap_test_install_coarse_swap_pte(test, vma, SWAP_TEST_VA, entry,
						true, &swp_pte);

	wb = kunit_kzalloc(test, sizeof(*wb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wb);
	wb->folio = folios[1];
	INIT_DELAYED_WORK(&wb->work, swap_test_wb_work_fn);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, swap_test_wb_cleanup, wb),
			0);

	folio_lock(folios[1]);
	folio_start_writeback(folios[1]);
	folio_unlock(folios[1]);
	schedule_delayed_work(&wb->work, msecs_to_jiffies(20));

	mmap_read_lock(mm);
	ret = swap_unuse_coarse_pte(vma, pmd, SWAP_TEST_VA, swp_pte);
	mmap_read_unlock(mm);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(wb->completed));
	KUNIT_EXPECT_FALSE(test, folio_test_writeback(folios[1]));
	for (i = 0; i < nr; i++)
		KUNIT_EXPECT_FALSE(test, folio_test_swapcache(folios[i]));
	KUNIT_EXPECT_EQ(test, dev->ci->count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&dev->si->inuse_pages), 1L);

	after = swap_test_read_pte(test, mm, pmd, SWAP_TEST_VA);
	KUNIT_EXPECT_TRUE(test, pte_present(after));
	KUNIT_EXPECT_FALSE(test, pte_write(after));
	KUNIT_EXPECT_FALSE(test, pte_young(after));
}

static struct kunit_case user_subpage_swap_cases[] = {
	KUNIT_CASE(user64k_swap_unuse_coarse_read_error_test),
	KUNIT_CASE(user64k_swap_unuse_coarse_hwpoison_test),
	KUNIT_CASE(user64k_swap_unuse_coarse_mixed_hwpoison_unfetched_test),
	KUNIT_CASE(user64k_swap_unuse_coarse_writeback_wait_test),
	KUNIT_CASE(user64k_swap_unuse_coarse_clean_old_ro_pte_test),
	KUNIT_CASE(user64k_swap_unuse_coarse_multi_folio_writeback_test),
	{}
};

static struct kunit_suite user_subpage_swap_suite = {
	.name = "user-subpage-swap",
	.test_cases = user_subpage_swap_cases,
};

kunit_test_suite(user_subpage_swap_suite);
