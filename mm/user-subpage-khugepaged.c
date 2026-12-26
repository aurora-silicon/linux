// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sub-PMD shmem folio promotion for larger-than-native user granules.
 */

#include <linux/dax.h>
#include <linux/highmem.h>
#include <linux/khugepaged.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/shmem_fs.h>
#include <linux/swap.h>
#include <linux/xarray.h>

#include "collapse.h"
#include "internal.h"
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
