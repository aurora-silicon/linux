// SPDX-License-Identifier: GPL-2.0-only
/*
 * Userfaultfd atomic fill and move support for CONFIG_MM_SUBPAGE.
 */

#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/leafops.h>
#include <linux/memcontrol.h>
#include <linux/highmem.h>
#include <linux/uaccess.h>
#include <linux/shmem_fs.h>
#include <linux/mm_subpage.h>
#include <linux/userfaultfd_k.h>

#include <asm/tlbflush.h>
#include <asm/tlb.h>

#include "internal.h"
#include "swap.h"
#include "user-subpage-internal.h"
#include "user-subpage-uffd.h"

struct mfill_shared_data {
	struct folio *source; /* NULL requests a zero-fill. */
};

/* Reservations keep the uninstalled leaves private to this operation. */
void __uffd_subpage_free_slots(struct mfill_subpage_state *subpage)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(subpage->slots); i++) {
		if (subpage->slots[i]) {
			mm_subpage_put(subpage->slots[i]);
			subpage->slots[i] = NULL;
		}
	}
}

static struct folio *subpage_anon_alloc_folio(struct vm_area_struct *vma,
					      unsigned long addr)
{
	struct folio *folio = vma_alloc_folio(GFP_HIGHUSER_MOVABLE, 0, vma,
					      addr);

	if (!folio)
		return NULL;

	if (mem_cgroup_charge(folio, vma->vm_mm, GFP_KERNEL)) {
		folio_put(folio);
		return NULL;
	}

	return folio;
}

static bool subpage_file_over_size(struct vm_area_struct *dst_vma,
				   unsigned long dst_addr)
{
	if (!dst_vma->vm_file)
		return false;

	return !vma_file_offset_valid(dst_vma, dst_addr,
				      i_size_read(file_inode(dst_vma->vm_file)));
}

static int subpage_copy_folio_locked(struct folio *folio,
				     unsigned long src_addr,
				     unsigned int offset, unsigned long len)
{
	void *kaddr;
	int ret;

	kaddr = kmap_local_folio(folio, offset);
	pagefault_disable();
	ret = copy_from_user(kaddr, (const void __user *)src_addr, len);
	pagefault_enable();
	kunmap_local(kaddr);

	if (ret)
		return -EFAULT;

	flush_dcache_folio(folio);
	return ret;
}

#ifdef CONFIG_SHMEM
static int mfill_atomic_install_shmem_pte(pmd_t *dst_pmd,
					  struct vm_area_struct *dst_vma,
					  unsigned long dst_addr,
					  struct page *page,
					  uffd_flags_t flags,
					  const struct mfill_shared_data *shared_data)
{
	struct mm_struct *dst_mm = dst_vma->vm_mm;
	struct folio *folio = page_folio(page);
	struct vm_page_offset pos = vma_page_offset_at(dst_vma, dst_addr);
	bool writable = dst_vma->vm_flags & VM_WRITE;
	bool vm_shared = dst_vma->vm_flags & VM_SHARED;
	pte_t _dst_pte, *dst_pte, dst_ptep;
	spinlock_t *ptl;
	int ret;

	_dst_pte = mk_pte(page, dst_vma->vm_page_prot);
	if (mm_page_size(dst_mm) < PAGE_SIZE)
		_dst_pte = phys_pte_mm(dst_mm, page_to_phys(page) + pos.offset,
				       dst_vma->vm_page_prot);
	_dst_pte = pte_mkdirty(_dst_pte);
	if (!vm_shared)
		writable = false;
	if (writable)
		_dst_pte = pte_mkwrite(_dst_pte, dst_vma);
	if (flags & MFILL_ATOMIC_WP)
		_dst_pte = pte_mkuffd(_dst_pte);

	ret = -EAGAIN;
	dst_pte = pte_offset_map_lock(dst_mm, dst_pmd, dst_addr, &ptl);
	if (!dst_pte)
		goto out;

	if (subpage_file_over_size(dst_vma, dst_addr)) {
		ret = -EFAULT;
		goto out_unlock;
	}

	ret = -EEXIST;
	dst_ptep = ptep_get(dst_pte);
	if (!pte_none(dst_ptep) && !pte_is_uffd_marker(dst_ptep))
		goto out_unlock;

	{
		unsigned long offset = ((pos.index - folio->index) << PAGE_SHIFT) + pos.offset;
		unsigned long size = mm_page_size(dst_mm);
		void *dst, *src;

		if (PageHWPoison(page)) {
			ret = -EIO;
			goto out_unlock;
		}
		if (!shmem_uffd_range_missing(folio, pos.index, pos.offset, size))
			goto out_unlock;
		dst = kmap_local_folio(folio, offset);
		if (shared_data->source) {
			src = kmap_local_folio(shared_data->source, 0);
			memcpy(dst, src, size);
			kunmap_local(src);
		} else {
			memset(dst, 0, size);
		}
		kunmap_local(dst);
		flush_dcache_folio(folio);
		folio_mark_uptodate(folio);
		folio_mark_dirty(folio);
	}

	if (unlikely(folio_ref_count_over_limit(folio))) {
		ret = -ENOMEM;
		goto out_unlock;
	}
	mm_subpage_file_map_add(dst_vma, pte_phys_mm(dst_mm, _dst_pte));
	shmem_uffd_mark_mapped(folio,
		(folio_page_idx(folio, page) << PAGE_SHIFT) + pos.offset,
		mm_page_size(dst_mm));
	folio_add_file_rmap_pte(folio, page, dst_vma);

	inc_mm_counter(dst_mm, mm_counter(folio));
	set_pte_at(dst_mm, dst_addr, dst_pte, _dst_pte);
	folio_unlock(folio);
	update_mmu_cache(dst_vma, dst_addr, dst_pte);
	ret = 0;
out_unlock:
	pte_unmap_unlock(dst_pte, ptl);
out:
	return ret;
}

/* Fill one missing leaf in new or retained shmem backing using staged data. */
static int mfill_atomic_shmem_hole(struct vm_area_struct *vma, pmd_t *pmd,
				   unsigned long dst_addr, uffd_flags_t flags,
				   const struct mfill_shared_data *data)
{
	struct vm_page_offset pos;
	struct folio *folio;
	bool new;
	int err;

	folio = shmem_uffd_prepare_folio(vma, dst_addr, &new);
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	pos = vma_page_offset_at(vma, dst_addr);
	err = mfill_atomic_install_shmem_pte(pmd, vma, dst_addr,
					     folio_file_page(folio, pos.index),
					     flags, data);
	if (err)
		shmem_uffd_abort_folio(folio, vma, new);
	return err;
}

bool uffd_subpage_try_shmem_hole(struct vm_area_struct *vma, pmd_t *pmd,
				 unsigned long dst_addr, uffd_flags_t flags,
				 struct folio *folio, int *retp)
{
	/*
	 * A pinned large shmem folio can survive a partial hole punch.
	 * Its cache entry exists while this native-sized range is missing.
	 * Reuse the prepared source and preserve all neighbouring bytes.
	 * Ordinary native insertion and non-shmem paths stay unchanged.
	 */
	if ((vma->vm_flags & VM_SHARED) && shmem_file(vma->vm_file) &&
	    (READ_ONCE(SHMEM_I(file_inode(vma->vm_file))->flags) &
	     SHMEM_F_UFFD_SUBPAGE)) {
		struct mfill_shared_data data = { .source = folio };

		*retp = mfill_atomic_shmem_hole(vma, pmd, dst_addr, flags, &data);
		return true;
	}
	return false;
}

bool uffd_subpage_shmem_range_missing(struct vm_area_struct *dst_vma,
				      struct folio *folio, pgoff_t pgoff,
				      unsigned long dst_addr)
{
	return vma_is_shmem(dst_vma) &&
	       shmem_uffd_range_missing(folio, pgoff,
					vma_page_offset_at(dst_vma, dst_addr).offset,
					mm_page_size(dst_vma->vm_mm));
}

static int mfill_atomic_shared_subpage(struct mfill_state *state,
				       struct mfill_subpage_state *subpage,
				       struct vm_area_struct *vma, pmd_t *pmd,
				       unsigned long dst_addr,
				       unsigned long src_addr,
				       uffd_flags_t flags)
{
	struct mfill_shared_data data = {};
	struct mm_struct *mm = vma->vm_mm;
	int err;

	if (uffd_flags_mode_is(flags, MFILL_ATOMIC_COPY)) {
		if (!subpage->copy_buffer)
			subpage->copy_buffer = folio_alloc(GFP_KERNEL_ACCOUNT, 0);
		data.source = subpage->copy_buffer;
		if (!data.source)
			return -ENOMEM;
		err = subpage_copy_folio_locked(data.source, src_addr, 0,
						mm_page_size(mm));
		if (err)
			err = uffd_mfill_copy_folio_retry(state, data.source, 0,
							  mm_page_size(mm),
							  &vma, &pmd);
		if (err)
			return err;
	}
	return mfill_atomic_shmem_hole(vma, pmd, dst_addr, flags, &data);
}
#else
bool uffd_subpage_try_shmem_hole(struct vm_area_struct *vma, pmd_t *pmd,
				 unsigned long dst_addr, uffd_flags_t flags,
				 struct folio *folio, int *retp)
{
	return false;
}

bool uffd_subpage_shmem_range_missing(struct vm_area_struct *dst_vma,
				      struct folio *folio, pgoff_t pgoff,
				      unsigned long dst_addr)
{
	return false;
}
#endif /* CONFIG_SHMEM */

/* Pack only this request's leaves in one native linear index. */
static struct mm_subpage *mfill_alloc_subpage(struct vm_area_struct *vma,
					      struct mfill_subpage_state *subpage,
					      unsigned long dst_addr,
					      unsigned long dst_end)
{
	struct mm_struct *mm = vma->vm_mm;
	struct vm_page_offset pos = vma_page_offset_at(vma, dst_addr);
	unsigned long size = mm_page_size(mm);
	unsigned int first = pos.offset >> mm_page_shift(mm), i, nr;
	struct mm_subpage_pool *pool;
	struct mm_subpage *slot;
	struct folio *folio;
	int err = -ENOMEM;

	if (subpage->slots[first])
		goto take;

	__uffd_subpage_free_slots(subpage);
	pool = mm_subpage_pool_create_granule(GFP_KERNEL, mm_page_shift(mm));
	if (!pool)
		return ERR_PTR(-ENOMEM);
	folio = subpage_anon_alloc_folio(vma, dst_addr);
	if (!folio)
		goto out;
	folio_throttle_swaprate(folio, GFP_KERNEL);
	err = mm_subpage_pool_add_folio(pool, folio, GFP_KERNEL);
	if (err) {
		folio_put(folio);
		goto out;
	}
	nr = min_t(unsigned long, PAGE_SIZE - pos.offset, dst_end - dst_addr) / size;
	for (i = first; i < first + nr; i++) {
		slot = mm_subpage_alloc_at(pool, i * size);
		if (IS_ERR(slot)) {
			err = PTR_ERR(slot);
			__uffd_subpage_free_slots(subpage);
			goto out;
		}
		subpage->slots[i] = slot;
	}
out:
	mm_subpage_pool_close(pool);
	mm_subpage_pool_put(pool);
	if (err)
		return ERR_PTR(err);
take:
	slot = subpage->slots[first];
	subpage->slots[first] = NULL;
	return slot;
}

static int mfill_atomic_subpage(struct mfill_state *state,
				struct mfill_subpage_state *subpage,
				struct vm_area_struct *vma, pmd_t *pmd,
				unsigned long dst_addr, unsigned long src_addr,
				unsigned long dst_end, uffd_flags_t flags)
{
	struct mm_struct *mm = vma->vm_mm;
	struct mm_subpage *slot = mfill_alloc_subpage(vma, subpage, dst_addr, dst_end);
	struct folio *folio;
	pte_t entry, *pte;
	spinlock_t *ptl;
	bool fresh;
	int err;

	if (IS_ERR(slot))
		return PTR_ERR(slot);
	folio = mm_subpage_folio(slot);
	folio_lock(folio);
	/* A previous leaf may have entered reclaim between iterations. */
	err = -EAGAIN;
	if (folio_test_swapcache(folio))
		goto unlock_folio;
	if (uffd_flags_mode_is(flags, MFILL_ATOMIC_COPY)) {
		err = subpage_copy_folio_locked(folio, src_addr,
						mm_subpage_offset(slot),
						mm_page_size(mm));
		if (err) {
			/*
			 * The faulting retry must not hold the folio lock, or write
			 * a folio whose already-visible neighbours can be reclaimed.
			 * Use fresh backing and discard the remaining reservations
			 * before dropping the VMA lock.
			 */
			folio_unlock(folio);
			mm_subpage_put(slot);
			__uffd_subpage_free_slots(subpage);
			slot = mfill_alloc_subpage(vma, subpage, dst_addr, dst_end);
			if (IS_ERR(slot))
				return PTR_ERR(slot);
			folio = mm_subpage_folio(slot);
			err = uffd_mfill_copy_folio_retry(state, folio,
					mm_subpage_offset(slot), mm_page_size(mm),
					&vma, &pmd);
			if (err)
				goto put_slot;
			folio_lock(folio);
		}
	}
	/* The allocator zeroed every byte, including unissued neighbours. */
	folio_mark_uptodate(folio);
	pte = pte_offset_map_lock(mm, pmd, dst_addr, &ptl);
	err = -EAGAIN;
	if (!pte)
		goto unlock_folio;
	err = -EFAULT;
	if (subpage_file_over_size(vma, dst_addr))
		goto unlock_pte;
	err = -EEXIST;
	if (!pte_none(ptep_get(pte)) && !pte_is_uffd_marker(ptep_get(pte)))
		goto unlock_pte;
	fresh = !folio_test_anon(folio);
	mm_subpage_set_exclusive(slot);
	err = mm_subpage_add_new_anon_rmap(slot, vma, dst_addr);
	if (err)
		goto unlock_pte;
	if (fresh)
		folio_add_lru_vma(folio, vma);
	else if (vma_test(vma, VMA_LOCKED_BIT))
		mlock_folio(folio);
	inc_mm_counter(mm, MM_ANONPAGES);
	entry = phys_pte_mm(mm, mm_subpage_phys(slot), vma->vm_page_prot);
	entry = pte_mkdirty(entry);
	if (vma->vm_flags & VM_WRITE)
		entry = pte_mkwrite(entry, vma);
	if (flags & MFILL_ATOMIC_WP)
		entry = pte_mkuffd(entry);
	set_pte_at(mm, dst_addr, pte, entry);
	update_mmu_cache(vma, dst_addr, pte);
	/* The PTE owns slot now; release the folio lock before dropping PTL. */
	folio_unlock(folio);
	pte_unmap_unlock(pte, ptl);
	return 0;
unlock_pte:
	pte_unmap_unlock(pte, ptl);
unlock_folio:
	folio_unlock(folio);
put_slot:
	mm_subpage_put(slot);
	return err;
}

int uffd_subpage_mfill_atomic(struct mfill_state *state,
			      struct mfill_subpage_state *subpage,
			      struct vm_area_struct *vma, pmd_t *pmd,
			      unsigned long dst_addr, unsigned long src_addr,
			      unsigned long dst_end, uffd_flags_t flags)
{
#ifdef CONFIG_SHMEM
	if (vma->vm_flags & VM_SHARED)
		return mfill_atomic_shared_subpage(state, subpage, vma, pmd,
						   dst_addr, src_addr, flags);
#endif
	return mfill_atomic_subpage(state, subpage, vma, pmd, dst_addr,
				    src_addr, dst_end, flags);
}

static inline bool subpage_pte_pages_stable(pte_t *dst_pte, pte_t *src_pte,
					    pte_t orig_dst_pte,
					    pte_t orig_src_pte,
					    pmd_t *dst_pmd, pmd_t dst_pmdval)
{
	return pte_same(ptep_get(src_pte), orig_src_pte) &&
	       pte_same(ptep_get(dst_pte), orig_dst_pte) &&
	       pmd_same(dst_pmdval, pmdp_get_lockless(dst_pmd));
}

/* Caller holds src_ptl while orig_src is present and maps an anon slot. */
bool uffd_subpage_pte_anon_exclusive(struct mm_struct *mm, pte_t orig_src)
{
	struct mm_subpage *slot;
	bool exclusive;

	slot = mm_subpage_get_from_phys(pte_phys_mm(mm, orig_src));
	if (!slot)
		return false;
	exclusive = mm_subpage_is_exclusive(slot);
	mm_subpage_put(slot);
	return exclusive;
}

long uffd_subpage_move_present(struct mm_struct *mm,
			       struct vm_area_struct *dst_vma,
			       struct vm_area_struct *src_vma,
			       unsigned long dst_addr, unsigned long src_addr,
			       pte_t *dst_pte, pte_t *src_pte,
			       pte_t orig_dst, pte_t orig_src,
			       pmd_t *dst_pmd, pmd_t dst_pmdval,
			       spinlock_t *dst_ptl, spinlock_t *src_ptl,
			       struct folio *folio)
{
	struct mm_subpage_move move;
	struct mm_subpage *slot = NULL;
	pte_t pte;
	long ret = -EAGAIN;

	flush_cache_range(src_vma, src_addr, src_addr + mm_page_size(mm));
	double_pt_lock(dst_ptl, src_ptl);
	if (!subpage_pte_pages_stable(dst_pte, src_pte, orig_dst, orig_src,
				      dst_pmd, dst_pmdval))
		goto out;
	ret = -EBUSY;
	if (!folio_test_anon(folio) || folio_test_large(folio))
		goto out;
	slot = mm_subpage_get_from_phys(pte_phys_mm(mm, orig_src));
	if (!slot || mm_subpage_folio(slot) != folio)
		goto out;
	ret = mm_subpage_move_prepare(&move, slot, src_vma, src_addr,
				      dst_vma, dst_addr, false);
	if (ret)
		goto out;
	orig_src = ptep_clear_flush(src_vma, src_addr, src_pte);
	ret = mm_subpage_move_commit(&move);
	if (ret) {
		set_pte_at(mm, src_addr, src_pte, orig_src);
	} else {
		pte = phys_pte_mm(mm, mm_subpage_phys(slot), dst_vma->vm_page_prot);
		if (pgtable_supports_soft_dirty())
			pte = pte_mksoft_dirty(pte);
		if (pte_dirty(orig_src))
			pte = pte_mkdirty(pte);
		pte = pte_mkwrite(pte, dst_vma);
		set_pte_at(mm, dst_addr, dst_pte, pte);
		ret = mm_page_size(mm);
	}
	mm_subpage_move_finish(&move);
out:
	if (slot)
		mm_subpage_put(slot);
	double_pt_unlock(dst_ptl, src_ptl);
	return ret;
}

static pte_t uffd_subpage_moved_swap_pte(pte_t orig_src)
{
	if (pgtable_supports_soft_dirty())
		orig_src = pte_swp_mksoft_dirty(orig_src);
	return pte_swp_clear_uffd(orig_src);
}

/* Both PTLs and, if present, the swap-cache folio lock are held. */
static int move_swap_subpage(struct mm_struct *mm,
			     struct vm_area_struct *dst_vma,
			     struct vm_area_struct *src_vma,
			     unsigned long dst_addr, unsigned long src_addr,
			     pte_t *dst_pte, pte_t *src_pte, pte_t orig_src,
			     struct folio *folio, swp_entry_t entry)
{
	unsigned int offset = pte_swp_subpage_offset(orig_src);
	struct mm_subpage_move move;
	struct mm_subpage *slot = NULL;
	int ret = -EBUSY;

	if (offset >= PAGE_SIZE || !IS_ALIGNED(offset, mm_page_size(mm)))
		return -EFAULT;
	if (swap_subpage_count(entry, offset) != 1)
		return -EBUSY;
	if (folio) {
		slot = mm_subpage_get_from_phys(PFN_PHYS(folio_pfn(folio)) + offset);
		if (slot) {
			ret = mm_subpage_move_prepare(&move, slot, src_vma, src_addr,
						      dst_vma, dst_addr, true);
			if (ret)
				goto out;
			ret = mm_subpage_move_commit(&move);
			if (ret) {
				mm_subpage_move_finish(&move);
				goto out;
			}
		}
	}
	/* No mapping count changes: the same-mm exclusive swap PTE is transferred. */
	orig_src = ptep_get_and_clear(mm, src_addr, src_pte);
	orig_src = uffd_subpage_moved_swap_pte(orig_src);
	set_pte_at(mm, dst_addr, dst_pte, orig_src);
	if (slot)
		mm_subpage_move_finish(&move);
	ret = mm_page_size(mm);
out:
	if (slot)
		mm_subpage_put(slot);
	return ret;
}

int uffd_subpage_move_swap_pte(struct mm_struct *mm,
			       struct vm_area_struct *dst_vma,
			       struct vm_area_struct *src_vma,
			       unsigned long dst_addr, unsigned long src_addr,
			       pte_t *dst_pte, pte_t *src_pte, pte_t orig_src,
			       spinlock_t *dst_ptl, spinlock_t *src_ptl,
			       struct folio *folio, swp_entry_t entry)
{
	int ret;

	if (!folio && swap_cache_has_folio(entry)) {
		double_pt_unlock(dst_ptl, src_ptl);
		return -EAGAIN;
	}
	ret = move_swap_subpage(mm, dst_vma, src_vma, dst_addr, src_addr,
				dst_pte, src_pte, orig_src, folio, entry);
	double_pt_unlock(dst_ptl, src_ptl);
	return ret;
}

#if IS_ENABLED(CONFIG_ARM64_USER4K_KUNIT_TEST)
#include "user-subpage-uffd-test.c"
#endif
