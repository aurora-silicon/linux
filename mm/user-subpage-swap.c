// SPDX-License-Identifier: GPL-2.0-only
/*
 * User-subpage and non-native granule support for swapfile.
 */

#include <linux/leafops.h>
#include <linux/mm.h>
#include <linux/mm_subpage.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/swapfile.h>

#include "internal.h"
#include "swap.h"
#include "swap_table.h"
#include "user-subpage-pagecache.h"

void swap_subpage_cluster_free(struct swap_cluster_info *ci)
{
	unsigned int i;

	if (!ci->subpage_counts)
		return;
	for (i = 0; i < SWAPFILE_CLUSTER * (PAGE_SIZE / MM_SUBPAGE_SIZE); i++)
		VM_WARN_ON_ONCE(ci->subpage_counts[i]);
	kfree(ci->subpage_counts);
	ci->subpage_counts = NULL;
}

bool swap_subpage_cluster_put_locked(struct swap_cluster_info *ci,
				     unsigned int ci_off, int nr, int subpage)
{
	unsigned int index = ci_off * (PAGE_SIZE / MM_SUBPAGE_SIZE) + subpage;

	if (WARN_ON_ONCE(nr != 1 || !ci->subpage_counts || !ci->subpage_counts[index]))
		return false;
	ci->subpage_counts[index]--;
	return true;
}

int swap_subpage_cluster_dup_prepare_locked(struct swap_cluster_info *ci,
					    unsigned int ci_start, int nr,
					    int subpage)
{
	unsigned int index = ci_start * (PAGE_SIZE / MM_SUBPAGE_SIZE) + subpage;

	VM_BUG_ON(nr != 1);
	if (!ci->subpage_counts)
		ci->subpage_counts = kcalloc(SWAPFILE_CLUSTER,
			(PAGE_SIZE / MM_SUBPAGE_SIZE) * sizeof(*ci->subpage_counts),
			GFP_ATOMIC | __GFP_NOWARN);
	if (!ci->subpage_counts)
		return -ENOMEM;
	if (ci->subpage_counts[index] == UINT_MAX)
		return -EOVERFLOW;
	return 0;
}

void swap_subpage_cluster_dup_commit_locked(struct swap_cluster_info *ci,
					    unsigned int ci_start, int subpage)
{
	ci->subpage_counts[ci_start * (PAGE_SIZE / MM_SUBPAGE_SIZE) + subpage]++;
}

static bool swap_subpage_offset_valid(unsigned int offset)
{
	return offset < PAGE_SIZE && IS_ALIGNED(offset, MM_SUBPAGE_SIZE);
}

int swap_subpage_dup(swp_entry_t entry, unsigned int offset)
{
	if (WARN_ON_ONCE(!swap_subpage_offset_valid(offset)))
		return -EINVAL;
	/* A locked swap-cache folio also permits the initial zero-to-one ref. */
	return swap_subpage_dup_cluster(entry, offset >> MM_SUBPAGE_SHIFT);
}

void swap_subpage_put(swp_entry_t entry, unsigned int offset, bool reclaim_cache)
{
	struct swap_info_struct *si;

	if (WARN_ON_ONCE(!swap_subpage_offset_valid(offset)))
		return;
	si = get_swap_device(entry);
	if (WARN_ON_ONCE(IS_ERR_OR_NULL(si)))
		return;
	swap_subpage_put_cluster(si, swp_offset(entry), reclaim_cache,
				 offset >> MM_SUBPAGE_SHIFT);
	put_swap_device(si);
}

unsigned int swap_subpage_count(swp_entry_t entry, unsigned int offset)
{
	struct swap_cluster_info *ci;
	struct swap_info_struct *si;
	unsigned int count = 0;

	if (!swap_subpage_offset_valid(offset))
		return 0;
	si = get_swap_device(entry);
	if (IS_ERR_OR_NULL(si))
		return 0;
	ci = swap_cluster_lock(si, swp_offset(entry));
	if (ci->subpage_counts)
		count = ci->subpage_counts[swp_cluster_offset(entry) *
			(PAGE_SIZE / MM_SUBPAGE_SIZE) + (offset >> MM_SUBPAGE_SHIFT)];
	swap_cluster_unlock(ci);
	put_swap_device(si);
	return count;
}

static bool swap_cluster_range_free(struct swap_cluster_info *ci,
				    unsigned int ci_off, unsigned int nr)
{
	unsigned int ci_end = ci_off + nr;

	do {
		if (!swp_tb_is_null(__swap_table_get(ci, ci_off)))
			return false;
	} while (++ci_off < ci_end);

	return true;
}

/*
 * Optional THPs can split if their order-specific cluster lists have no room.
 * A mandatory base user page cannot: find a free aligned group without keeping
 * the per-CPU or device allocation lock held over a device-wide scan.
 */
static void swap_alloc_required_from_device(struct swap_info_struct *si,
					    struct folio *folio)
{
	unsigned int nr = folio_nr_pages(folio);
	unsigned long start;

	if (!swap_folio_alloc_allowed(si, folio, true))
		return;
	for (start = 0; start < si->max; start += SWAPFILE_CLUSTER) {
		struct swap_cluster_info *ci = __swap_offset_to_cluster(si, start);
		unsigned long offset, end = min(start + SWAPFILE_CLUSTER, si->max);
		bool found = false;

		if (!(READ_ONCE(si->flags) & SWP_WRITEOK))
			break;
		if (!spin_trylock(&ci->lock))
			goto next;
		/* Order zero's usability test permits occupied clusters of any order. */
		if (unlikely(ci->flags > CLUSTER_FLAG_USABLE) ||
		    !rcu_dereference_protected(ci->table, lockdep_is_held(&ci->lock)) ||
		    ci->count + nr > SWAPFILE_CLUSTER)
			goto unlock;
		for (offset = start; offset + nr <= end; offset += nr) {
			/* Only genuinely free slots qualify; retain every existing owner. */
			if (!swap_cluster_range_free(ci, offset - start, nr))
				continue;
			if (!swap_subpage_alloc_cluster_entries(si, ci, folio, offset - start))
				break;
			found = true;
			break;
		}
unlock:
		swap_cluster_unlock(ci);
		if (found)
			return;
next:
		cond_resched();
	}
}

void swap_alloc_required(struct folio *folio)
{
	struct swap_info_struct *devices[MAX_SWAPFILES];
	unsigned int count, i;

	if (get_nr_swap_pages() < folio_nr_pages(folio))
		return;
	/* Pin a bounded snapshot in the allocator's existing priority order. */
	count = swap_subpage_avail_devices(devices);
	for (i = 0; i < count; i++) {
		if (!folio_test_swapcache(folio))
			swap_alloc_required_from_device(devices[i], folio);
		put_swap_device(devices[i]);
	}
}

/* Caller holds the swap-cache folio lock and the VMA's mmap read lock. */
int swap_unuse_subpage(struct vm_area_struct *vma, pmd_t *pmd,
		       unsigned long addr, swp_entry_t entry,
		       struct folio *folio)
{
	struct mm_struct *mm = vma->vm_mm;
	unsigned int offset;
	struct mm_subpage *slot = NULL;
	spinlock_t *ptl;
	pte_t *ptep, old, snapshot, pte;
	bool poisoned = PageHWPoison(&folio->page) || !folio_test_uptodate(folio);
	int ret = 0;

	if (folio_order(folio) || folio_test_ksm(folio))
		return -EOPNOTSUPP;
	/*
	 * A swap PTE records the physical quarter, independently of the VMA.
	 * Snapshot under PTL, then allocate metadata while only folio is locked.
	 */
	ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
	if (!ptep)
		return 0;
	snapshot = ptep_get(ptep);
	if (!softleaf_is_swap(softleaf_from_pte(snapshot)) ||
	    softleaf_from_pte(snapshot).val != entry.val) {
		pte_unmap_unlock(ptep, ptl);
		return 0;
	}
	offset = pte_swp_subpage_offset(snapshot);
	pte_unmap_unlock(ptep, ptl);
	if (offset >= PAGE_SIZE || !IS_ALIGNED(offset, mm_page_size(mm)))
		return -EINVAL;
	if (!poisoned) {
		arch_swap_restore(folio_swap(entry, folio), folio);
		/* Allocate metadata before taking the PTE spinlock. */
		slot = mm_subpage_restore_granule(folio, offset, mm_page_shift(mm), GFP_KERNEL);
		if (IS_ERR(slot))
			return PTR_ERR(slot) == -EAGAIN ? 0 : PTR_ERR(slot);
		ret = mm_subpage_prepare_anon_rmap(slot, vma, addr);
		if (ret)
			goto out;
	}
	ptep = pte_offset_map_lock(mm, pmd, addr, &ptl);
	if (!ptep)
		goto out;
	old = ptep_get(ptep);
	/* Includes quarter and flag changes while metadata was prepared. */
	if (!pte_same(old, snapshot))
		goto unlock;
	if (poisoned) {
		pte = swp_entry_to_pte(PageHWPoison(&folio->page) ?
			make_hwpoison_entry(&folio->page) : make_poisoned_swp_entry());
	} else {
		ret = mm_subpage_add_anon_rmap(slot, vma, addr);
		if (ret)
			goto unlock;
		/* unuse_pte_range() waited for writeback and holds the folio lock. */
		VM_BUG_ON_FOLIO(folio_test_writeback(folio), folio);
		if (pte_swp_exclusive(old))
			mm_subpage_set_exclusive(slot);
		else if (swap_subpage_count(entry, offset) == 1)
			mm_subpage_try_reuse_swap(slot);
		pte = pte_mkold(phys_pte_mm(mm, mm_subpage_phys(slot), vma->vm_page_prot));
		if (pte_swp_soft_dirty(old))
			pte = pte_mksoft_dirty(pte);
		if (pte_swp_uffd(old))
			pte = pte_mkuffd(pte);
		inc_mm_counter(mm, MM_ANONPAGES);
		slot = NULL;
		ret = 1;
	}
	dec_mm_counter(mm, MM_SWAPENTS);
	set_pte_at(mm, addr, ptep, pte);
	swap_subpage_put(entry, offset, false);
unlock:
	pte_unmap_unlock(ptep, ptl);
out:
	if (slot)
		mm_subpage_put(slot);
	return ret;
}

int swap_unuse_coarse_pte(struct vm_area_struct *vma, pmd_t *pmd,
			  unsigned long addr, pte_t ptent)
{
	struct vm_fault vmf = {
		.vma = vma,
		.address = addr,
		.real_address = addr,
		.pmd = pmd,
		.orig_pte = ptent,
	};
	vm_fault_t fault = do_swap_coarse_page_unuse(&vmf);

	if (fault & VM_FAULT_OOM)
		return -ENOMEM;
	if (fault & VM_FAULT_ERROR)
		return -EIO;
	return 0;
}

#if IS_ENABLED(CONFIG_ARM64_USER4K_KUNIT_TEST)
#include "user-subpage-swap-test.c"
#endif
