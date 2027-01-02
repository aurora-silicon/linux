// SPDX-License-Identifier: GPL-2.0-only
/*
 * Reverse-mapping, unmap, and migration support for CONFIG_MM_SUBPAGE.
 */

#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/pagemap.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/leafops.h>
#include <linux/rmap.h>
#include <linux/rcupdate.h>
#include <linux/huge_mm.h>
#include <linux/mm_inline.h>
#include <linux/mm_subpage.h>

#include <asm/tlbflush.h>
#include <asm/tlb.h>

#include <trace/events/migrate.h>

#include "internal.h"
#include "swap.h"
#include "user-subpage-internal.h"
#include "user-subpage-rmap.h"

/*
 * The caller retains the folio; splitting rechecks the order under its lock.
 * May sleep when dropping the temporary anon-vma reference.
 */
unsigned int folio_anon_min_order(struct folio *folio)
{
	struct anon_vma *anon_vma = NULL;
	unsigned long mapping;
	unsigned int order = 0;

	/* Also used by memory-failure callers before they lock the folio. */
	rcu_read_lock();
	mapping = (unsigned long)READ_ONCE(folio->mapping);
	if ((mapping & FOLIO_MAPPING_FLAGS) != FOLIO_MAPPING_ANON || !folio_mapped(folio))
		goto out;
	anon_vma = (struct anon_vma *)(mapping - FOLIO_MAPPING_ANON);
	if (!atomic_inc_not_zero(&anon_vma->refcount)) {
		anon_vma = NULL;
		goto out;
	}
	/* Revalidate against unmap/reuse of the RCU-typesafe anon_vma slab. */
	if (folio_mapped(folio) && mapping == (unsigned long)READ_ONCE(folio->mapping))
		order = anon_vma->min_folio_order;
out:
	rcu_read_unlock();
	if (anon_vma)
		put_anon_vma(anon_vma);
	return order;
}

static int __mm_subpage_add_anon_rmap(struct mm_subpage *subpage,
				      struct vm_area_struct *vma,
				      unsigned long address, bool new)
{
	struct folio *folio = mm_subpage_folio(subpage);
	struct page *page = mm_subpage_page(subpage);
	int ret;

	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	if (mm_page_shift(vma->vm_mm) != mm_subpage_shift(subpage) || !vma->anon_vma ||
	    address < vma->vm_start || address >= vma->vm_end ||
	    !IS_ALIGNED(address, mm_subpage_size(subpage)))
		return -EINVAL;
	if (mm_subpage_anon_root(subpage)) {
		if (mm_subpage_is_droppable(subpage) != !!(vma->vm_flags & VM_DROPPABLE))
			return -EINVAL;
		if (!folio_test_anon(folio) || folio_test_ksm(folio) ||
		    PageAnonExclusive(page))
			return -EINVAL;
	} else {
		bool was_anon = folio_test_anon(folio);

		/* Swap-cache folios can retain a stale, unmapped anon pointer. */
		if (folio_mapped(folio) || folio_test_ksm(folio) ||
		    (folio->mapping && !was_anon) ||
		    (was_anon && PageAnonExclusive(page)))
			return -EINVAL;
		/* Slot references can survive the last VMA in this root. */
		mm_subpage_hold_anon_root(subpage, vma->anon_vma->root,
					  vma->vm_flags & VM_DROPPABLE);
		/*
		 * A restored folio is already visible in the swap cache. Other
		 * faults may set PG_waiters while we hold its lock; preserve those
		 * concurrent flag updates even when PG_swapbacked is already set.
		 */
		if (!(vma->vm_flags & VM_DROPPABLE))
			folio_set_swapbacked(folio);
		/* Neighboring slots may acquire different fork/COW relationships. */
		rmap_set_anon(folio, vma, address, false);
		if (!was_anon)
			mod_mthp_stat(folio_order(folio), MTHP_STAT_NR_ANON, 1);
	}
	ret = mm_subpage_bind_rmap(subpage, vma, address,
				   GFP_NOWAIT | __GFP_NOWARN);
	if (ret)
		return ret;
	atomic_inc(&subpage->mapcount);
	/* Identity was checked per slot, not against the folio's linear anchor. */
	rmap_add_subpage_pte(folio, page, vma);
	if (!new && !folio_test_large(folio))
		mlock_vma_folio(folio, vma);
	return 0;
}

int mm_subpage_add_anon_rmap(struct mm_subpage *subpage,
			     struct vm_area_struct *vma,
			     unsigned long address)
{
	return __mm_subpage_add_anon_rmap(subpage, vma, address, false);
}

/* Caller adds this fresh folio to LRU and accounts its locked leaves together. */
int mm_subpage_add_new_anon_rmap(struct mm_subpage *subpage,
				 struct vm_area_struct *vma,
				 unsigned long address)
{
	return __mm_subpage_add_anon_rmap(subpage, vma, address, true);
}

void mm_subpage_add_new_anon_rmap_large(struct folio *folio,
					struct mm_subpage_owner **owners,
					unsigned int nr_owners,
					struct vm_area_struct *vma,
					unsigned long address)
{
	unsigned int slots_per_page = PAGE_SIZE >> mm_page_shift(vma->vm_mm);
	unsigned int k, s;

	VM_WARN_ON_FOLIO(!folio_test_large(folio), folio);
	VM_WARN_ON_FOLIO(folio_nr_pages(folio) != nr_owners, folio);
	VM_WARN_ON_FOLIO(folio_test_pmd_mappable(folio), folio);
	VM_WARN_ON_ONCE(address < vma->vm_start ||
			address + folio_size(folio) > vma->vm_end);

	if (!folio_test_swapbacked(folio) && !(vma->vm_flags & VM_DROPPABLE))
		__folio_set_swapbacked(folio);
	rmap_set_anon(folio, vma, address, false);

	for (k = 0; k < nr_owners; k++) {
		struct page *page = folio_page(folio, k);

		mm_subpage_owner_set_anon_root(owners[k], vma->anon_vma->root,
					       !!(vma->vm_flags & VM_DROPPABLE));
		for (s = 0; s < slots_per_page; s++)
			atomic_set(&mm_subpage_owner_slot(owners[k], s)->mapcount, 1);
		if (IS_ENABLED(CONFIG_PAGE_MAPCOUNT))
			atomic_set(&page->_mapcount, slots_per_page - 1);
	}

	folio_set_large_mapcount(folio, nr_owners, vma);
	for (s = 1; s < slots_per_page; s++)
		folio_add_large_mapcount(folio, nr_owners, vma);
	if (IS_ENABLED(CONFIG_PAGE_MAPCOUNT))
		atomic_set(&folio->_nr_pages_mapped, nr_owners);

	rmap_mod_stat(folio, nr_owners, 0);
	mod_mthp_stat(folio_order(folio), MTHP_STAT_NR_ANON, 1);
}

void mm_subpage_remove_anon_rmap(struct mm_subpage *subpage,
				 struct vm_area_struct *vma)
{
	struct folio *folio = mm_subpage_folio(subpage);

	VM_BUG_ON_FOLIO(atomic_read(&subpage->mapcount) <= 0, folio);
	atomic_dec(&subpage->mapcount);
	folio_remove_rmap_pte(folio, mm_subpage_page(subpage), vma);
}

int mm_subpage_dup_anon_rmap(struct mm_subpage *subpage,
			     struct vm_area_struct *dst,
			     struct vm_area_struct *src, unsigned long address)
{
	struct folio *folio = mm_subpage_folio(subpage);
	struct page *page = mm_subpage_page(subpage);
	struct vm_page_offset pos;
	int ret;

	mmap_assert_write_locked(src->vm_mm);
	mmap_assert_write_locked(dst->vm_mm);
	if (mm_page_shift(src->vm_mm) != mm_subpage_shift(subpage) ||
	    mm_page_shift(dst->vm_mm) != mm_subpage_shift(subpage) ||
	    !src->anon_vma || !dst->anon_vma || !folio_test_anon(folio) ||
	    folio_test_ksm(folio) || PageAnonExclusive(page) ||
	    address < dst->vm_start || address >= dst->vm_end ||
	    address < src->vm_start || address >= src->vm_end)
		return -EINVAL;
	pos = vma_anon_page_offset_at(dst, address);
	/* Both mmap locks and the source PTE stabilize this slot's identity. */
	if (!mm_subpage_match_rmap(subpage, dst, address) ||
	    src->anon_vma->root != dst->anon_vma->root ||
	    !vm_page_offset_equal(pos, vma_anon_page_offset_at(src, address)))
		return -EINVAL;
	/* A pin in a neighboring physical slot does not share this slot. */
	if (!mm_subpage_try_share(subpage))
		return -EBUSY;
	ret = folio_try_dup_anon_rmap_pte(folio, page, dst, src);
	if (!ret)
		atomic_inc(&subpage->mapcount);
	return ret;
}

/* Folio and PTE locks held. Each PTE takes one reference to a native swap entry. */
bool try_to_unmap_subpage(struct folio *folio, struct vm_area_struct *vma,
			  struct page_vma_mapped_walk *pvmw,
			  enum ttu_flags flags)
{
	struct mm_struct *mm = vma->vm_mm;
	unsigned long address = pvmw->address, end = address + mm_page_size(mm);
	struct mm_subpage *slot;
	struct page *page;
	pte_t pte = ptep_get(pvmw->pte), swapped;
	swp_entry_t entry;
	bool exclusive, ret = false;

	if (!pte_present(pte))
		return false;
	slot = mm_subpage_get_from_phys(pte_phys_mm(mm, pte));
	if (WARN_ON_ONCE(!slot))
		return false;
	page = mm_subpage_page(slot);
	if (folio_test_hwpoison(folio) && (flags & TTU_HWPOISON)) {
		flush_cache_range(vma, address, end);
		pte = ptep_get_and_clear(mm, address, pvmw->pte);
		/* Retained references keep their slot, but no CPU may keep its PTE. */
		flush_tlb_range(vma, address, end);
		if (pte_dirty(pte))
			folio_mark_dirty(folio);
		update_hiwater_rss(mm);
		dec_mm_counter(mm, MM_ANONPAGES);
		set_pte_at(mm, address, pvmw->pte,
			   swp_entry_to_pte(make_hwpoison_entry(page)));
		mm_subpage_remove_anon_rmap(slot, vma);
		mm_subpage_put(slot); /* Removed PTE reference, after invalidation. */
		ret = true;
		goto out;
	}
	if ((vma->vm_flags & VM_DROPPABLE) || mm_subpage_is_lazyfree(slot)) {
		flush_cache_range(vma, address, end);
		pte = ptep_get_and_clear(mm, address, pvmw->pte);
		/* A released quarter can be reused before its native folio is freed. */
		flush_tlb_range(vma, address, end);
		smp_mb();
		if (((vma->vm_flags & VM_DROPPABLE) || !pte_dirty(pte)) &&
		    mm_subpage_discardable(slot) &&
		    arch_unmap_one(mm, vma, address, pte) >= 0) {
			update_hiwater_rss(mm);
			dec_mm_counter(mm, MM_ANONPAGES);
			mm_subpage_remove_anon_rmap(slot, vma);
			mm_subpage_put(slot); /* Removed PTE reference. */
			ret = true;
			goto out;
		}
		set_pte_at(mm, address, pvmw->pte, pte);
		/* A retained reference alone does not cancel clean lazyfree data. */
		if ((vma->vm_flags & VM_DROPPABLE) || !pte_dirty(pte))
			goto out;
		mm_subpage_cancel_lazyfree(slot);
		folio_mark_dirty(folio);
	}
	if (!folio_test_swapbacked(folio)) {
		/* A write cancelled whole-folio lazy reclaim. */
		folio_set_swapbacked(folio);
		goto out;
	}
	if (!folio_test_swapcache(folio))
		goto out;
	if (WARN_ON_ONCE(folio_test_large(folio)))
		goto out;
	entry = folio_page_swap_entry(folio, mm_subpage_page(slot));
	if (swap_subpage_dup(entry, mm_subpage_offset(slot)) < 0)
		goto out;
	flush_cache_range(vma, address, end);
	pte = ptep_get_and_clear(mm, address, pvmw->pte);
	rmap_defer_or_flush_tlb(vma, address, end, pte, flags);
	if (pte_dirty(pte))
		folio_mark_dirty(folio);
	/* The PTE lock serializes fork and this slot's ownership transfer. */
	exclusive = mm_subpage_is_exclusive(slot);
	if (arch_unmap_one(mm, vma, address, pte) < 0 || !mm_subpage_try_share(slot)) {
		swap_subpage_put(entry, mm_subpage_offset(slot), false);
		set_pte_at(mm, address, pvmw->pte, pte);
		goto out;
	}
	mm_prepare_for_swap_entries(mm);
	swapped = pte_swp_set_subpage_offset(swp_entry_to_pte(entry), mm_subpage_offset(slot));
	if (exclusive)
		swapped = pte_swp_mkexclusive(swapped);
	if (pte_soft_dirty(pte))
		swapped = pte_swp_mksoft_dirty(swapped);
	if (pte_uffd(pte))
		swapped = pte_swp_mkuffd(swapped);
	update_hiwater_rss(mm);
	dec_mm_counter(mm, MM_ANONPAGES);
	inc_mm_counter(mm, MM_SWAPENTS);
	set_pte_at(mm, address, pvmw->pte, swapped);
	mm_subpage_remove_anon_rmap(slot, vma);
	/* Swap-cache backing cannot be recycled while a deferred TLBI is pending. */
	mm_subpage_put(slot);
	ret = true;
out:
	mm_subpage_put(slot);
	return ret;
}

bool try_to_migrate_subpage(struct folio *folio, struct vm_area_struct *vma,
			    struct page_vma_mapped_walk *pvmw,
			    enum ttu_flags flags)
{
	struct mm_struct *mm = vma->vm_mm;
	unsigned long address = pvmw->address, end = address + mm_page_size(mm);
	struct mm_subpage *slot;
	struct page *page;
	unsigned long pfn;
	pte_t pte = ptep_get(pvmw->pte), migration;
	swp_entry_t entry;
	bool ret = false;

	/* Other migration drivers must prepare ownership before removing PTEs. */
	if (!pte_present(pte) || folio_is_zone_device(folio))
		return false;
	slot = mm_subpage_get_from_phys(pte_phys_mm(mm, pte));
	if (WARN_ON_ONCE(!slot))
		return false;
	page = mm_subpage_page(slot);
	if (!mm_subpage_page_migrating(page))
		goto out;
	flush_cache_range(vma, address, end);
	pte = ptep_get_and_clear(mm, address, pvmw->pte);
	if (PageHWPoison(page)) {
		/* Retained references keep their slot, but no CPU may keep its PTE. */
		flush_tlb_range(vma, address, end);
		if (pte_dirty(pte))
			folio_mark_dirty(folio);
		update_hiwater_rss(mm);
		dec_mm_counter(mm, MM_ANONPAGES);
		set_pte_at(mm, address, pvmw->pte,
			   swp_entry_to_pte(make_hwpoison_entry(page)));
		mm_subpage_remove_anon_rmap(slot, vma);
		if (vma->vm_flags & VM_LOCKED)
			mlock_drain_local();
		mm_subpage_put(slot); /* Removed PTE reference, after invalidation. */
		ret = true;
		goto out;
	}
	rmap_defer_or_flush_tlb(vma, address, end, pte, flags);
	if (pte_dirty(pte))
		folio_mark_dirty(folio);
	if (arch_unmap_one(mm, vma, address, pte) < 0) {
		set_pte_at(mm, address, pvmw->pte, pte);
		goto out;
	}
	pfn = page_to_pfn(page);
	if (pte_write(pte))
		entry = make_writable_migration_entry(pfn);
	else if (mm_subpage_is_exclusive(slot))
		entry = make_readable_exclusive_migration_entry(pfn);
	else
		entry = make_readable_migration_entry(pfn);
	if (pte_young(pte))
		entry = make_migration_entry_young(entry);
	if (pte_dirty(pte))
		entry = make_migration_entry_dirty(entry);
	migration = pte_swp_set_subpage_offset(swp_entry_to_pte(entry), mm_subpage_offset(slot));
	if (pte_soft_dirty(pte))
		migration = pte_swp_mksoft_dirty(migration);
	if (pte_uffd(pte))
		migration = pte_swp_mkuffd(migration);
	set_pte_at(mm, address, pvmw->pte, migration);
	trace_set_migration_pte(address, pte_val(migration), 0);
	mm_subpage_migrate_save_lazyfree(slot);
	mm_subpage_remove_anon_rmap(slot, vma);
	if (vma->vm_flags & VM_LOCKED)
		mlock_drain_local();
	/* The driver holds backing until its batched invalidation completes. */
	mm_subpage_put(slot);
	ret = true;
out:
	mm_subpage_put(slot);
	return ret;
}

noinline bool rmap_walk_subpages(struct folio *folio,
				 struct rmap_walk_control *rwc, bool locked)
{
	struct mm_subpage_rmap maps[MM_SUBPAGES_PER_PAGE];
	int i, nr = mm_subpage_snapshot_rmap(folio, maps);

	if (nr < 0)
		return false;
	/* Existing locked anonymous walks operate on large folios. */
	VM_BUG_ON_FOLIO(locked, folio);
	for (i = 0; i < nr; i++) {
		struct mm_subpage_rmap *map = &maps[i];
		struct anon_vma_chain *avc;
		bool stop = false;

		if (!anon_vma_trylock_read(map->root)) {
			if (rwc->try_lock) {
				rwc->contended = true;
				break;
			}
			anon_vma_lock_read(map->root);
		}
		anon_rmap_tree_foreach(avc, map->root,
				       map->pos.index, map->pos.index) {
			struct vm_area_struct *vma = avc->vma;
			unsigned long address = vma_address_at_anon_offset(vma, map->pos);
			struct rmap_walk_range range = {
				.address = address,
				.subpage = true,
				.subpage_offset = map->offset,
			};

			/* Native-index overlap need not include this exact leaf. */
			if (address == -EFAULT)
				continue;
			cond_resched();
			if (rwc->invalid_vma && rwc->invalid_vma(vma, rwc->arg))
				continue;
			if (!rwc->rmap_one(folio, vma, range, rwc->arg) ||
			    (rwc->done && rwc->done(folio))) {
				stop = true;
				break;
			}
		}
		anon_vma_unlock_read(map->root);
		if (stop)
			break;
	}
	for (i = 0; i < nr; i++)
		put_anon_vma(maps[i].root);
	return true;
}

#if IS_ENABLED(CONFIG_ARM64_USER4K_KUNIT_TEST) && \
	IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE) && \
	IS_ENABLED(CONFIG_MEMORY_FAILURE)
#include "user-subpage-rmap-test.c"
#endif
