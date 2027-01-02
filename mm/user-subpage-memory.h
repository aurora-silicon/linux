/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MM_USER_SUBPAGE_MEMORY_H
#define _MM_USER_SUBPAGE_MEMORY_H

/*
 * Interface between mm/memory.c and mm/user-subpage-memory.c.
 *
 * Without CONFIG_MM_SUBPAGE every mm uses the native granule, so the tests that
 * guard these hooks are constant and the stubs below are never reached.
 */
#include <linux/huge_mm.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mm_granule.h>
#include <linux/mm_subpage.h>
#include <linux/overflow.h>
#include <linux/swap.h>
#include <linux/swapfile.h>

#include "internal.h"

struct mmu_gather;
struct swap_info_struct;
struct user_page_fragment;

/* The user granule is smaller than a native page: anonymous PTEs map slots. */
static inline bool mm_is_subpage(const struct mm_struct *mm)
{
	return IS_ENABLED(CONFIG_MM_SUBPAGE) && mm_page_size(mm) < PAGE_SIZE;
}

/* Native helpers shared between mm/memory.c and mm/user-subpage-memory.c. */
static inline struct folio *folio_prealloc(struct mm_struct *src_mm,
		struct vm_area_struct *vma, unsigned long addr, bool need_zero)
{
	struct folio *new_folio;
	unsigned int order = max_t(unsigned int, mm_page_shift(src_mm), PAGE_SHIFT) - PAGE_SHIFT;

	if (need_zero)
		new_folio = vma_alloc_zeroed_movable_folio_order(vma, addr, order);
	else
		new_folio = vma_alloc_folio(GFP_HIGHUSER_MOVABLE, order, vma, addr);

	if (!new_folio)
		return NULL;

	if (mem_cgroup_charge(new_folio, src_mm, GFP_KERNEL)) {
		folio_put(new_folio);
		return NULL;
	}
	folio_throttle_swaprate(new_folio, GFP_KERNEL);

	return new_folio;
}

/*
 * Check if we should call folio_free_swap to free the swap cache.
 * folio_free_swap only frees the swap cache to release the slot if swap
 * count is zero, so we don't need to check the swap count here.
 */
static inline bool should_try_to_free_swap(struct swap_info_struct *si,
		struct folio *folio, struct vm_area_struct *vma,
		bool exclusive, unsigned int fault_flags)
{
	if (!folio_test_swapcache(folio))
		return false;
	/*
	 * Always try to free swap cache for SWP_SYNCHRONOUS_IO devices. Swap
	 * cache can help save some IO or memory overhead, but these devices
	 * are fast, and meanwhile, swap cache pinning the slot deferring the
	 * release of metadata or fragmentation is a more critical issue.
	 */
	if (data_race(si->flags & SWP_SYNCHRONOUS_IO))
		return true;
	if (mem_cgroup_swap_full(folio) || (vma->vm_flags & VM_LOCKED) ||
	    folio_test_mlocked(folio))
		return true;

	/*
	 * Free the swapcache only if we are the exclusive user and
	 * this is a write fault.
	 */
	return (fault_flags & FAULT_FLAG_WRITE) && exclusive;
}

int insert_page(struct vm_area_struct *vma, unsigned long addr, struct page *page,
		pgprot_t prot, bool mkwrite, unsigned int offset);
int insert_page_range(struct vm_area_struct *vma, unsigned long addr,
		struct page **pages, unsigned long offset, unsigned long *length,
		pgprot_t prot);
vm_fault_t do_wp_page(struct vm_fault *vmf);
vm_fault_t __do_fault(struct vm_fault *vmf);
void check_swap_exclusive(struct folio *folio, swp_entry_t entry,
		unsigned int nr_pages);
bool pte_range_none(pte_t *pte, int nr_pages);

#ifdef CONFIG_MM_SUBPAGE
/* Fork. */
int copy_present_subpage_batch(struct vm_area_struct *dst_vma,
		struct vm_area_struct *src_vma, struct folio *folio,
		pte_t *src_pte, pte_t *ptentp, unsigned long addr, int max_nr,
		int *rss);
int copy_present_anon_subpage_slow(struct vm_area_struct *dst_vma,
		pte_t *dst_pte, pte_t ptent, unsigned long addr, int *rss,
		struct mm_subpage *slot, struct mm_subpage **prealloc, int err);

/*
 * Share the anonymous slot mapped by *@ptentp, and any batchable neighbours,
 * with the child. Keep the common unpinned single-PTE path inline in
 * copy_present_ptes() so 4K fork avoids a cross-TU call per PTE; only large-
 * folio batching and error/pinned-copy handling go out of line.
 */
static __always_inline int copy_present_anon_subpages(
		struct vm_area_struct *dst_vma, struct vm_area_struct *src_vma,
		struct folio *folio, pte_t *dst_pte, pte_t *src_pte,
		pte_t *ptentp, unsigned long addr, int max_nr, int *rss,
		struct mm_subpage **prealloc)
{
	struct mm_subpage *slot;
	int err;

	if (unlikely(!*prealloc && folio_test_large(folio) && max_nr > 1)) {
		int nr = copy_present_subpage_batch(dst_vma, src_vma, folio,
						    src_pte, ptentp, addr,
						    max_nr, rss);
		if (nr > 0)
			return nr;
	}
	slot = mm_subpage_get_from_phys(pte_phys_mm(src_vma->vm_mm, *ptentp));
	if (WARN_ON_ONCE(!slot))
		return -EINVAL;
	err = mm_subpage_dup_anon_rmap(slot, dst_vma, src_vma, addr);
	if (unlikely(err))
		return copy_present_anon_subpage_slow(dst_vma, dst_pte, *ptentp,
						      addr, rss, slot, prealloc,
						      err);
	/* The lookup reference becomes the child's PTE reference. */
	rss[MM_ANONPAGES]++;
	return 1;
}

struct mm_subpage *fork_subpage_prealloc(struct vm_area_struct *dst_vma,
		struct mm_struct *src_mm, unsigned long addr);

/* Drop a locked, unconsumed reservation; returns the caller's new pointer. */
static inline struct mm_subpage *fork_subpage_release(struct mm_subpage *slot)
{
	folio_unlock(mm_subpage_folio(slot));
	mm_subpage_put(slot);
	return NULL;
}

static inline int swap_subpage_dup_pte(swp_entry_t entry, pte_t pte)
{
	return swap_subpage_dup(entry, pte_swp_subpage_offset(pte));
}

static inline void swap_subpage_put_pte(swp_entry_t entry, pte_t pte)
{
	swap_subpage_put(entry, pte_swp_subpage_offset(pte), true);
}

static inline pte_t pte_swp_copy_subpage_offset(pte_t pte, pte_t from)
{
	return pte_swp_set_subpage_offset(pte, pte_swp_subpage_offset(from));
}

/* Zap and unmap. */
int zap_present_anon_subpages(struct mmu_gather *tlb, struct vm_area_struct *vma,
		struct folio *folio, pte_t *pte, pte_t ptent, unsigned int max_nr,
		unsigned long addr, struct zap_details *details, int *rss,
		bool *force_flush, bool *force_break, bool *any_skipped);
void unmap_mapping_granule_range(struct vm_area_struct *vma, pgoff_t first_index,
		pgoff_t last_index, unsigned long *startp, unsigned long *sizep);

/* Driver mappings. */
bool mm_insert_range_end(const struct mm_struct *mm, unsigned long addr,
		unsigned long nr_pages, unsigned long *end);
int insert_pages_by_granule(struct vm_area_struct *vma, unsigned long addr,
		struct page **pages, unsigned long *num, pgprot_t prot);
int vm_map_pages_by_granule(struct vm_area_struct *vma, struct page **pages,
		unsigned long num, unsigned long offset, unsigned int subpage_offset);
int simple_ioremap_prepare_by_granule(struct vm_area_desc *desc);
int vm_iomap_memory_by_granule(struct vm_area_struct *vma, phys_addr_t start,
		unsigned long len);

static inline void vma_desc_set_subpage_offset(struct vm_area_desc *desc,
					       unsigned int offset)
{
	desc->subpage_offset = offset;
}

/* Native bytes covered by @size bytes starting @offset into the first page. */
static inline int remap_track_size(unsigned long size, unsigned int offset,
				   unsigned long *track_size)
{
	if (check_add_overflow(size, (unsigned long)offset, track_size) ||
	    *track_size > ULONG_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	*track_size = PAGE_ALIGN(*track_size);
	return 0;
}

/* Faults. */
vm_fault_t wp_subpage_copy(struct vm_fault *vmf);
vm_fault_t do_swap_subpage(struct vm_fault *vmf, swp_entry_t entry);
vm_fault_t do_anonymous_subpage(struct vm_fault *vmf);
vm_fault_t finish_user_page_fault(struct vm_fault *vmf);
vm_fault_t do_user_fault_around(struct vm_fault *vmf, unsigned long configured_bytes);
vm_fault_t do_user_cow_fault(struct vm_fault *vmf);

/* Remote access. */
int access_phys_leaf_len(struct vm_area_struct *vma, unsigned long addr, int len);
struct page *get_user_fragment_page_remote(struct mm_struct *mm, unsigned long addr,
		int len, unsigned int gup_flags, struct user_page_fragment *fragment,
		struct vm_area_struct **vma);
#else /* !CONFIG_MM_SUBPAGE */
struct user_page_fragment {
	struct folio *folio;
	unsigned long offset;
	unsigned int length;
};

static inline unsigned int folio_subpage_pte_batch_flags(struct vm_area_struct *vma,
		struct folio *folio, pte_t *ptep, pte_t *ptentp, unsigned int max_nr,
		fpb_t flags)
{
	return 1;
}

static inline unsigned int folio_subpage_pte_batch(struct vm_area_struct *vma,
		struct folio *folio, pte_t *ptep, pte_t pte, unsigned int max_nr,
		fpb_t flags)
{
	return 1;
}

static inline int copy_present_anon_subpages(struct vm_area_struct *dst_vma,
		struct vm_area_struct *src_vma, struct folio *folio,
		pte_t *dst_pte, pte_t *src_pte, pte_t *ptentp,
		unsigned long addr, int max_nr, int *rss,
		struct mm_subpage **prealloc)
{
	return -EINVAL;
}

static inline struct mm_subpage *fork_subpage_prealloc(struct vm_area_struct *dst_vma,
		struct mm_struct *src_mm, unsigned long addr)
{
	return ERR_PTR(-EINVAL);
}

static inline struct mm_subpage *fork_subpage_release(struct mm_subpage *slot)
{
	return NULL;
}

static inline int swap_subpage_dup_pte(swp_entry_t entry, pte_t pte)
{
	return -EINVAL;
}

static inline void swap_subpage_put_pte(swp_entry_t entry, pte_t pte) { }

static inline pte_t pte_swp_copy_subpage_offset(pte_t pte, pte_t from)
{
	return pte;
}

static inline int zap_present_anon_subpages(struct mmu_gather *tlb,
		struct vm_area_struct *vma, struct folio *folio, pte_t *pte,
		pte_t ptent, unsigned int max_nr, unsigned long addr,
		struct zap_details *details, int *rss, bool *force_flush,
		bool *force_break, bool *any_skipped)
{
	return 1;
}

static inline void unmap_mapping_granule_range(struct vm_area_struct *vma,
		pgoff_t first_index, pgoff_t last_index, unsigned long *startp,
		unsigned long *sizep) { }

static inline bool mm_insert_range_end(const struct mm_struct *mm, unsigned long addr,
		unsigned long nr_pages, unsigned long *end)
{
	*end = addr + PAGE_SIZE * nr_pages;
	return true;
}

static inline int insert_pages_by_granule(struct vm_area_struct *vma,
		unsigned long addr, struct page **pages, unsigned long *num,
		pgprot_t prot)
{
	return -EINVAL;
}

static inline int vm_map_pages_by_granule(struct vm_area_struct *vma,
		struct page **pages, unsigned long num, unsigned long offset,
		unsigned int subpage_offset)
{
	return -EINVAL;
}

static inline int simple_ioremap_prepare_by_granule(struct vm_area_desc *desc)
{
	return -EINVAL;
}

static inline int vm_iomap_memory_by_granule(struct vm_area_struct *vma,
		phys_addr_t start, unsigned long len)
{
	return -EINVAL;
}

static inline void vma_desc_set_subpage_offset(struct vm_area_desc *desc,
					       unsigned int offset) { }

static inline int remap_track_size(unsigned long size, unsigned int offset,
				   unsigned long *track_size)
{
	*track_size = size;
	return 0;
}

static inline vm_fault_t wp_subpage_copy(struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static inline vm_fault_t do_swap_subpage(struct vm_fault *vmf, swp_entry_t entry)
{
	return VM_FAULT_SIGBUS;
}

static inline vm_fault_t do_anonymous_subpage(struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static inline vm_fault_t finish_user_page_fault(struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static inline vm_fault_t do_user_fault_around(struct vm_fault *vmf,
					      unsigned long configured_bytes)
{
	return 0;
}

static inline vm_fault_t do_user_cow_fault(struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static inline int access_phys_leaf_len(struct vm_area_struct *vma,
				       unsigned long addr, int len)
{
	return -EINVAL;
}

static inline struct page *get_user_fragment_page_remote(struct mm_struct *mm,
		unsigned long addr, int len, unsigned int gup_flags,
		struct user_page_fragment *fragment, struct vm_area_struct **vma)
{
	return ERR_PTR(-EFAULT);
}

static inline void release_user_fragments(struct user_page_fragment *fragments,
		unsigned long count, bool dirty) { }
#endif /* CONFIG_MM_SUBPAGE */

#if !defined(CONFIG_MM_SUBPAGE) || !defined(CONFIG_SWAP)
static inline vm_fault_t do_swap_coarse_page(struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}
#endif

#ifdef CONFIG_MM_SUBPAGE_PMD
vm_fault_t do_anonymous_subpage_pmd(struct vm_fault *vmf);
void subpage_pmd_set_accessed(struct vm_fault *vmf);
#else
static inline vm_fault_t do_anonymous_subpage_pmd(struct vm_fault *vmf)
{
	return VM_FAULT_FALLBACK;
}

static inline void subpage_pmd_set_accessed(struct vm_fault *vmf) { }
#endif

#endif /* _MM_USER_SUBPAGE_MEMORY_H */
