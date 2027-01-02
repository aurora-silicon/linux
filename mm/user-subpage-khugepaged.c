// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sub-PMD shmem folio promotion for larger-than-native user granules, and
 * anonymous 2 MiB block promotion for 4K user granules.
 */

#include <linux/dax.h>
#include <linux/highmem.h>
#include <linux/khugepaged.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/mm_subpage.h>
#include <linux/mmu_notifier.h>
#include <linux/pagemap.h>
#include <linux/pgalloc.h>
#include <linux/rmap.h>
#include <linux/sched/mm.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/xarray.h>

#include <asm/tlbflush.h>

#include "collapse.h"
#include "internal.h"
#include "user-subpage-internal.h"
#include <trace/events/huge_memory.h>

static int collapse_user_page_errno(enum scan_result result)
{
	switch (result) {
	case SCAN_SUCCEED:
	case SCAN_PTE_MAPPED_HUGEPAGE:
		return 0;
	/* Retained references cannot be displaced by replacing their cache folio. */
	case SCAN_PAGE_COUNT:
		return -EBUSY;
	case SCAN_ALLOC_HUGE_PAGE_FAIL:
	case SCAN_CGROUP_CHARGE_FAIL:
		return -ENOMEM;
	case SCAN_COPY_MC:
		return -EHWPOISON;
	case SCAN_TRUNCATED:
	case SCAN_PAGE_LOCK:
	case SCAN_PAGE_LRU:
	case SCAN_DEL_PAGE_LRU:
	case SCAN_PAGE_FILLED:
	case SCAN_PAGE_HAS_PRIVATE:
	case SCAN_PAGE_DIRTY_OR_WRITEBACK:
		return -EAGAIN;
	case SCAN_EXCEED_NONE_PTE:
		return -EBUSY;
	default:
		return -EINVAL;
	}
}

static enum scan_result collapse_shmem_subpmd(struct mm_struct *mm,
					      struct file *file, pgoff_t start,
					      unsigned int order)
{
	struct address_space *mapping = file->f_mapping;
	unsigned long nr_pages = 1UL << order;
	unsigned long new_pfn = -1;
	pgoff_t index = 0, end = start + nr_pages;
	struct folio *folio, *tmp, *new_folio;
	struct page *dst;
	LIST_HEAD(pagelist);
	XA_STATE_ORDER(xas, &mapping->i_pages, start, order);
	enum scan_result result = SCAN_SUCCEED;
	int nr_none = 0;

	VM_WARN_ON_ONCE(start & (nr_pages - 1));

	/* Sub-PMD user leaves must respect the shmem inode's allocation policy. */
	new_folio = shmem_alloc_collapse_folio(mm, mapping->host, start, order);
	if (IS_ERR(new_folio)) {
		result = SCAN_ALLOC_HUGE_PAGE_FAIL;
		goto out;
	}
	new_pfn = folio_pfn(new_folio);

	mapping_set_update(&xas, mapping);
	xas_set_order(&xas, start, order);
	__folio_set_locked(new_folio);
	__folio_set_swapbacked(new_folio);
	new_folio->index = start;
	new_folio->mapping = mapping;

	do {
		xas_lock_irq(&xas);
		xas_create_range(&xas);
		if (!xas_error(&xas))
			break;
		xas_unlock_irq(&xas);
		if (!xas_nomem(&xas, GFP_KERNEL)) {
			result = SCAN_FAIL;
			goto rollback;
		}
	} while (1);

	for (index = start; index < end;) {
		xas_set(&xas, index);
		folio = xas_load(&xas);

		VM_BUG_ON(index != xas.xa_index);
		if (!folio) {
			if (index == start && !xas_next_entry(&xas, end - 1)) {
				result = SCAN_TRUNCATED;
				goto xa_locked;
			}
			nr_none++;
			index++;
			continue;
		}

		if (xa_is_value(folio) || !folio_test_uptodate(folio)) {
			xas_unlock_irq(&xas);
			if (shmem_get_folio(mapping->host, index, 0,
					    &folio, SGP_NOALLOC)) {
				result = SCAN_FAIL;
				goto xa_unlocked;
			}
			lru_add_drain();
		} else if (folio_trylock(folio)) {
			folio_get(folio);
			xas_unlock_irq(&xas);
		} else {
			result = SCAN_PAGE_LOCK;
			goto xa_locked;
		}

		VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);

		if (unlikely(!folio_test_uptodate(folio))) {
			result = SCAN_FAIL;
			goto out_unlock;
		}

		if (folio_order(folio) >= order) {
			result = SCAN_PTE_MAPPED_HUGEPAGE;
			goto out_unlock;
		}

		if (folio_mapping(folio) != mapping) {
			result = SCAN_TRUNCATED;
			goto out_unlock;
		}

		if (!folio_isolate_lru(folio)) {
			result = SCAN_DEL_PAGE_LRU;
			goto out_unlock;
		}

		if (!filemap_release_folio(folio, GFP_KERNEL)) {
			result = SCAN_PAGE_HAS_PRIVATE;
			folio_putback_lru(folio);
			goto out_unlock;
		}

		if (folio_mapped(folio))
			try_to_unmap(folio,
				     TTU_IGNORE_MLOCK | TTU_BATCH_FLUSH);

		xas_lock_irq(&xas);

		VM_BUG_ON_FOLIO(folio != xa_load(xas.xa, index), folio);

		if (folio_ref_count(folio) != 2 + folio_nr_pages(folio)) {
			result = SCAN_PAGE_COUNT;
			xas_unlock_irq(&xas);
			folio_putback_lru(folio);
			goto out_unlock;
		}

		list_add_tail(&folio->lru, &pagelist);
		index += folio_nr_pages(folio);
		continue;
out_unlock:
		try_to_unmap_flush();
		folio_unlock(folio);
		folio_put(folio);
		goto xa_unlocked;
	}

xa_locked:
	xas_unlock_irq(&xas);
xa_unlocked:
	try_to_unmap_flush();

	if (result == SCAN_SUCCEED && nr_none &&
	    !shmem_charge(mapping->host, nr_none))
		result = SCAN_FAIL;
	if (result != SCAN_SUCCEED) {
		nr_none = 0;
		goto rollback;
	}

	index = start;
	dst = folio_page(new_folio, 0);
	list_for_each_entry(folio, &pagelist, lru) {
		int i, folio_pages = folio_nr_pages(folio);

		while (index < folio->index) {
			clear_highpage(dst);
			shmem_uffd_copy_page(dst, NULL);
			index++;
			dst++;
		}

		for (i = 0; i < folio_pages; i++) {
			if (copy_mc_highpage(dst, folio_page(folio, i)) > 0) {
				result = SCAN_COPY_MC;
				goto rollback;
			}
			shmem_uffd_copy_page(dst, folio_page(folio, i));
			index++;
			dst++;
		}
	}
	while (index < end) {
		clear_highpage(dst);
		shmem_uffd_copy_page(dst, NULL);
		index++;
		dst++;
	}

	if (nr_none) {
		int nr_none_check = 0;

		/*
		 * A required user leaf populates its whole granule, as a native
		 * fault does. Only optional PMD collapse must preserve cache
		 * holes merely because another VMA has missing-page registration.
		 */
		i_mmap_lock_read(mapping);
		xas_lock_irq(&xas);

		xas_set(&xas, start);
		for (index = start; index < end; index++) {
			if (!xas_next(&xas)) {
				xas_store(&xas, XA_RETRY_ENTRY);
				if (xas_error(&xas)) {
					result = SCAN_STORE_FAILED;
					goto immap_locked;
				}
				nr_none_check++;
			}
		}

		if (nr_none != nr_none_check)
			result = SCAN_PAGE_FILLED;

immap_locked:
		i_mmap_unlock_read(mapping);
		if (result != SCAN_SUCCEED) {
			xas_set(&xas, start);
			for (index = start; index < end; index++) {
				if (xas_next(&xas) == XA_RETRY_ENTRY)
					xas_store(&xas, NULL);
			}

			xas_unlock_irq(&xas);
			goto rollback;
		}
	} else {
		xas_lock_irq(&xas);
	}

	lruvec_stat_mod_folio(new_folio, NR_SHMEM, nr_pages);
	lruvec_stat_mod_folio(new_folio, NR_FILE_PAGES, nr_pages);

	folio_mark_uptodate(new_folio);
	folio_ref_add(new_folio, nr_pages - 1);
	folio_mark_dirty(new_folio);
	folio_add_lru(new_folio);

	xas_set_order(&xas, start, order);
	xas_store(&xas, new_folio);
	WARN_ON_ONCE(xas_error(&xas));
	xas_unlock_irq(&xas);
	folio_unlock(new_folio);

	list_for_each_entry_safe(folio, tmp, &pagelist, lru) {
		list_del(&folio->lru);
		lruvec_stat_mod_folio(folio, NR_FILE_PAGES,
				      -folio_nr_pages(folio));
		lruvec_stat_mod_folio(folio, NR_SHMEM,
				      -folio_nr_pages(folio));
		folio->mapping = NULL;
		folio_clear_active(folio);
		folio_clear_unevictable(folio);
		folio_unlock(folio);
		folio_put_refs(folio, 2 + folio_nr_pages(folio));
	}

	goto out;

rollback:
	if (nr_none) {
		xas_lock_irq(&xas);
		mapping->nrpages -= nr_none;
		xas_unlock_irq(&xas);
		shmem_uncharge(mapping->host, nr_none);
	}

	list_for_each_entry_safe(folio, tmp, &pagelist, lru) {
		list_del(&folio->lru);
		folio_unlock(folio);
		folio_putback_lru(folio);
		folio_put(folio);
	}

	new_folio->mapping = NULL;
	folio_unlock(new_folio);
	folio_put(new_folio);
out:
	VM_BUG_ON(!list_empty(&pagelist));
	trace_mm_khugepaged_collapse_file(mm, new_pfn, index, 0, true, file,
					  nr_pages, result);
	return result;
}

/*
 * Promote the cache backing for one larger-than-native user leaf. The caller
 * owns mm/file references; no folio or page-table lock may be held. Start is
 * a native file index. This sub-PMD shmem path may run under the fault lock:
 * it neither retracts page tables (which requires mmap write locking) nor
 * invokes filesystem writeback. Source folios are trylocked and rolled back
 * on contention. Ordinary PMD collapse retains its existing lock policy.
 */
int collapse_file_user_page(struct mm_struct *mm, struct file *file, pgoff_t start)
{
	unsigned int order;

	if (mm_page_shift(mm) <= PAGE_SHIFT || !shmem_file(file))
		return -EOPNOTSUPP;
	order = mm_page_shift(mm) - PAGE_SHIFT;
	/* Shmem's order limit reflects THP policy, not an architectural leaf limit. */
	if (order >= HPAGE_PMD_ORDER || order > MAX_PAGECACHE_ORDER ||
	    !IS_ALIGNED(start, 1UL << order) || start > ULONG_MAX - (1UL << order))
		return -EINVAL;
	lru_add_drain_all();
	return collapse_user_page_errno(collapse_shmem_subpmd(mm, file, start, order));
}

#ifdef CONFIG_MM_SUBPAGE_PMD
#define BLOCK_PTES	(SZ_2M / SZ_4K)
#define BLOCK_PAGES	(SZ_2M / PAGE_SIZE)

struct block_scan {
	unsigned int none;
	unsigned int young;
};

/* The limit is set in native PTEs of a native PMD. Keep its proportion. */
static unsigned int block_max_ptes_none(struct collapse_control *cc)
{
	return cc->policy.pmd.max_ptes_none * BLOCK_PTES / HPAGE_PMD_NR;
}

/*
 * May this PTE move into a block? If it maps memory, return its slot with a
 * lookup reference in @slotp. Caller holds the PTE lock.
 */
static enum scan_result block_check_pte(struct vm_area_struct *vma, pte_t pte,
					struct collapse_control *cc,
					struct block_scan *scan,
					struct mm_subpage **slotp)
{
	struct mm_subpage *slot;

	*slotp = NULL;
	if (pte_none(pte)) {
		if (++scan->none > block_max_ptes_none(cc)) {
			count_mthp_stat(get_order(SZ_2M), MTHP_STAT_COLLAPSE_EXCEED_NONE);
			return SCAN_EXCEED_NONE_PTE;
		}
		return SCAN_SUCCEED;
	}
	/* Swap, migration and marker entries keep their table. */
	if (!pte_present(pte))
		return SCAN_PTE_NON_PRESENT;
	if (pte_uffd(pte))
		return SCAN_PTE_UFFD;
	if (pte_special(pte))
		return SCAN_PAGE_NULL;
	slot = mm_subpage_get_from_phys(pte_phys_mm(vma->vm_mm, pte));
	if (!slot)
		return SCAN_PAGE_NULL;
	if (cc->policy.anon_skip_lazyfree && mm_subpage_is_lazyfree(slot)) {
		mm_subpage_put(slot);
		return SCAN_PAGE_LAZYFREE;
	}
	/* One mapping, no pin and no other reference: nobody else can write it. */
	if (!mm_subpage_can_zap(slot)) {
		mm_subpage_put(slot);
		return SCAN_PAGE_COUNT;
	}
	if (pte_young(pte))
		scan->young++;
	*slotp = slot;
	return SCAN_SUCCEED;
}

static enum scan_result block_scan_finish(const struct block_scan *scan,
					  const struct collapse_control *cc)
{
	if (scan->none == BLOCK_PTES)
		return SCAN_NO_PTE_TABLE;
	if (cc->policy.anon_require_referenced && !scan->young)
		return SCAN_LACK_REFERENCED_PAGE;
	return SCAN_SUCCEED;
}

static enum scan_result block_check_pmd(pmd_t pmd)
{
	if (pmd_none(pmd))
		return SCAN_NO_PTE_TABLE;
	if (!pmd_present(pmd))
		return SCAN_NO_PTE_TABLE;
	if (pmd_trans_huge(pmd))
		return SCAN_PMD_MAPPED;
	return pmd_bad(pmd) ? SCAN_NO_PTE_TABLE : SCAN_SUCCEED;
}

static bool block_vma_collapsible(struct vm_area_struct *vma, unsigned long addr)
{
	/* Subpage copies do not carry user tags. */
	return subpage_pmd_suitable(vma, addr) && !(vma->vm_flags & VM_MTE);
}

/* Cheap check under mmap_lock for read. collapse_subpage_pmd() repeats it. */
enum scan_result collapse_scan_subpage_pmd(struct vm_area_struct *vma,
		unsigned long addr, struct collapse_control *cc)
{
	struct mm_struct *mm = vma->vm_mm;
	enum scan_result result;
	struct block_scan scan = {};
	struct mm_subpage *slot;
	pte_t *start, *pte;
	spinlock_t *ptl;
	unsigned int i;
	pmd_t *pmd;

	mmap_assert_locked(mm);
	cc->progress++;
	if (!block_vma_collapsible(vma, addr))
		return SCAN_VMA_CHECK;
	pmd = mm_find_pmd(mm, addr);
	if (!pmd)
		return SCAN_NO_PTE_TABLE;
	result = block_check_pmd(pmdp_get_lockless(pmd));
	if (result != SCAN_SUCCEED)
		return result;
	start = pte_offset_map_lock(mm, pmd, addr, &ptl);
	if (!start)
		return SCAN_NO_PTE_TABLE;
	cc->progress += BLOCK_PAGES;
	for (i = 0, pte = start; i < BLOCK_PTES; i++, pte++) {
		result = block_check_pte(vma, ptep_get(pte), cc, &scan, &slot);
		if (result != SCAN_SUCCEED)
			break;
		if (slot)
			mm_subpage_put(slot);
	}
	pte_unmap_unlock(start, ptl);
	if (result != SCAN_SUCCEED)
		return result;
	return block_scan_finish(&scan, cc);
}

static enum scan_result block_revalidate(struct mm_struct *mm, unsigned long addr,
					 struct collapse_control *cc,
					 struct vm_area_struct **vmap)
{
	struct vm_area_struct *vma;

	if (collapse_test_exit_or_disable(mm))
		return SCAN_ANY_PROCESS;
	*vmap = vma = vma_lookup(mm, addr);
	if (!vma)
		return SCAN_VMA_NULL;
	if (!thp_vma_allowable_order(vma, vma->vm_flags, cc->policy.tva_type,
				     get_order(SZ_2M)) ||
	    !block_vma_collapsible(vma, addr))
		return SCAN_VMA_CHECK;
	return vma_has_anon_rmap(vma) ? SCAN_SUCCEED : SCAN_PAGE_ANON;
}

/* khugepaged is a kernel thread. Charge the owner metadata to @mm's memcg. */
static int block_alloc_owners(struct mm_struct *mm, struct folio *folio,
			      struct mm_subpage_owner **owners)
{
	struct mem_cgroup *memcg = get_mem_cgroup_from_mm(mm);
	struct mem_cgroup *old_memcg = set_active_memcg(memcg);
	int ret = mm_subpage_alloc_large_owners(folio, mm_page_shift(mm),
						GFP_KERNEL, owners);

	set_active_memcg(old_memcg);
	mem_cgroup_put(memcg);
	return ret;
}

/*
 * Replace a table of private anonymous 4K PTEs with one block, copying the
 * contents. Called without locks. Every allocation happens before the locks.
 *
 * With mmap_lock and the VMA write locked and the anon_vma write locked, the
 * detached table has no other user: faults, zaps and fork need one of the
 * first two, rmap walkers the last, and GUP-fast never walks these tables.
 * A slot with a single mapping and no other reference then has stable
 * contents once the TLB flush has completed. Migration that already looked
 * at a source folio waits in its rmap walk and then finds it unmapped here,
 * exactly as if it had raced with a zap.
 */
enum scan_result collapse_subpage_pmd(struct mm_struct *mm, unsigned long addr,
		struct collapse_control *cc)
{
	const unsigned int order = get_order(SZ_2M);
	struct mm_subpage_owner **owners;
	struct mmu_notifier_range range;
	struct vm_area_struct *vma;
	struct block_scan scan = {};
	struct mm_subpage **slots;
	pgtable_t table, old_table = NULL;
	enum scan_result result;
	struct folio *folio = NULL;
	unsigned int i, nr = 0;
	spinlock_t *pmd_ptl, *ptl;
	pmd_t *pmd, old;
	pte_t *start, entry;

	slots = kmalloc_array(BLOCK_PTES, sizeof(*slots), GFP_KERNEL);
	owners = kmalloc_array(BLOCK_PAGES, sizeof(*owners), GFP_KERNEL);
	table = alloc_deposit_pte_table(mm);
	result = SCAN_ALLOC_HUGE_PAGE_FAIL;
	if (!slots || !owners || !table)
		goto free;
	result = alloc_charge_folio(&folio, mm, cc, order);
	if (result != SCAN_SUCCEED)
		goto free;
	result = SCAN_ALLOC_HUGE_PAGE_FAIL;
	if (folio_memcg_alloc_deferred(folio) || block_alloc_owners(mm, folio, owners))
		goto free;

	mmap_write_lock(mm);
	result = block_revalidate(mm, addr, cc, &vma);
	if (result != SCAN_SUCCEED)
		goto unlock_mmap;
	vma_start_write(vma);
	pmd = mm_find_pmd(mm, addr);
	result = pmd ? block_check_pmd(pmdp_get_lockless(pmd)) : SCAN_NO_PTE_TABLE;
	if (result != SCAN_SUCCEED)
		goto unlock_mmap;

	anon_vma_lock_write(vma->anon_vma);
	mmu_notifier_range_init(&range, MMU_NOTIFY_CLEAR, 0, mm, addr, addr + SZ_2M);
	mmu_notifier_invalidate_range_start(&range);
	/* Never let a block and the PTEs it replaces be in the TLB together. */
	pmd_ptl = pmd_lock(mm, pmd);
	old = pmdp_get(pmd);
	result = block_check_pmd(old);
	if (result != SCAN_SUCCEED) {
		spin_unlock(pmd_ptl);
		mmu_notifier_invalidate_range_end(&range);
		anon_vma_unlock_write(vma->anon_vma);
		goto unlock_mmap;
	}
	pmd_clear(pmd);
	flush_tlb_range(vma, addr, addr + SZ_2M);
	spin_unlock(pmd_ptl);
	mmu_notifier_invalidate_range_end(&range);

	start = pte_offset_map_lock(mm, &old, addr, &ptl);
	if (WARN_ON_ONCE(!start)) {
		result = SCAN_NO_PTE_TABLE;
		goto restore;
	}
	for (; nr < BLOCK_PTES; nr++) {
		result = block_check_pte(vma, ptep_get(start + nr), cc, &scan, &slots[nr]);
		if (result != SCAN_SUCCEED)
			break;
	}
	pte_unmap_unlock(start, ptl);
	if (result == SCAN_SUCCEED)
		result = block_scan_finish(&scan, cc);
	if (result != SCAN_SUCCEED)
		goto restore;

	for (i = 0; i < BLOCK_PTES; i++) {
		struct page *page = folio_page(folio, i * SZ_4K / PAGE_SIZE);
		unsigned int offset = offset_in_page(i * SZ_4K);

		if (!slots[i]) {
			clear_user_subpage(page, offset);
		} else if (copy_user_subpage(page, offset, mm_subpage_page(slots[i]),
					     mm_subpage_offset(slots[i]))) {
			result = SCAN_COPY_MC;
			goto restore;
		}
	}
	/* Its barrier orders the copy before the block becomes visible. */
	__folio_mark_uptodate(folio);

	/* Nothing below can fail. Retire the old mappings but not their slots. */
	old_table = pmd_pgtable(old);
	start = pte_offset_map_lock(mm, &old, addr, &ptl);
	clear_full_ptes(mm, addr, start, BLOCK_PTES, 0);
	for (i = 0; i < BLOCK_PTES; i++)
		if (slots[i])
			mm_subpage_remove_anon_rmap(slots[i], vma);
	pte_unmap_unlock(start, ptl);

	mm_subpage_add_new_anon_rmap_large(folio, owners, BLOCK_PAGES, vma, addr);
	add_mm_counter(mm, MM_ANONPAGES, scan.none);
	entry = phys_pte_mm(mm, PFN_PHYS(folio_pfn(folio)), vma->vm_page_prot);
	entry = pte_mkwrite(pte_mkdirty(pte_sw_mkyoung(entry)), vma);
	/* Also makes copied instructions coherent for an executable mapping. */
	set_ptes(mm, addr, table, entry, BLOCK_PTES);
	mm_subpage_deposit(owners[0], table);
	/* Publish the complete fragment before the block, as a fault does. */
	smp_wmb();
	pmd_ptl = pmd_lock(mm, pmd);
	VM_WARN_ON_ONCE(!pmd_none(*pmd));
	set_pmd(pmd, pmd_mkhuge(pte_pmd(entry)));
	folio_add_lru_vma(folio, vma);
	spin_unlock(pmd_ptl);
	anon_vma_unlock_write(vma->anon_vma);
	mmap_write_unlock(mm);

	/* The table count is unchanged: the deposited table replaces this one. */
	pte_free_defer(mm, old_table);
	table = NULL;
	folio = NULL;
	goto put_slots;

restore:
	pmd_ptl = pmd_lock(mm, pmd);
	pmd_populate(mm, pmd, pmd_pgtable(old));
	spin_unlock(pmd_ptl);
	anon_vma_unlock_write(vma->anon_vma);
unlock_mmap:
	mmap_write_unlock(mm);
	mm_subpage_free_large_owners(folio, owners, BLOCK_PAGES);
put_slots:
	for (i = 0; i < nr; i++) {
		if (!slots[i])
			continue;
		mm_subpage_put(slots[i]);
		/* On success also drop the reference its PTE held. */
		if (old_table)
			mm_subpage_put(slots[i]);
	}
free:
	if (folio)
		folio_put(folio);
	if (table)
		pte_free(mm, table);
	kfree(owners);
	kfree(slots);
	trace_mm_collapse_huge_page(mm, result == SCAN_SUCCEED, result, order);
	return result;
}

#if IS_ENABLED(CONFIG_ARM64_USER4K_KUNIT_TEST)
#include "user-subpage-khugepaged-test.c"
#endif
#endif /* CONFIG_MM_SUBPAGE_PMD */
