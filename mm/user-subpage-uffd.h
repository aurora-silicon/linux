/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MM_USER_SUBPAGE_UFFD_H
#define _MM_USER_SUBPAGE_UFFD_H

#ifdef CONFIG_MMU

#include <linux/mm.h>
#include <linux/mm_granule.h>
#include <linux/mm_subpage.h>
#include <linux/shmem_fs.h>
#include <linux/userfaultfd_k.h>

struct mfill_state;

struct mfill_subpage_state {
#ifdef CONFIG_MM_SUBPAGE
	struct folio *copy_buffer;
	struct mm_subpage *slots[MM_SUBPAGES_PER_PAGE];
#endif
};

#ifdef CONFIG_MM_SUBPAGE

void __uffd_subpage_free_slots(struct mfill_subpage_state *subpage);
int uffd_subpage_mfill_atomic(struct mfill_state *state,
			      struct mfill_subpage_state *subpage,
			      struct vm_area_struct *vma, pmd_t *pmd,
			      unsigned long dst_addr, unsigned long src_addr,
			      unsigned long dst_end, uffd_flags_t flags);
bool uffd_subpage_try_shmem_hole(struct vm_area_struct *vma, pmd_t *pmd,
				 unsigned long dst_addr, uffd_flags_t flags,
				 struct folio *folio, int *retp);
bool uffd_subpage_shmem_range_missing(struct vm_area_struct *dst_vma,
				      struct folio *folio, pgoff_t pgoff,
				      unsigned long dst_addr);
bool uffd_subpage_pte_anon_exclusive(struct mm_struct *mm, pte_t orig_src);
long uffd_subpage_move_present(struct mm_struct *mm,
			       struct vm_area_struct *dst_vma,
			       struct vm_area_struct *src_vma,
			       unsigned long dst_addr, unsigned long src_addr,
			       pte_t *dst_pte, pte_t *src_pte,
			       pte_t orig_dst, pte_t orig_src,
			       pmd_t *dst_pmd, pmd_t dst_pmdval,
			       spinlock_t *dst_ptl, spinlock_t *src_ptl,
			       struct folio *folio);
int uffd_subpage_move_swap_pte(struct mm_struct *mm,
			       struct vm_area_struct *dst_vma,
			       struct vm_area_struct *src_vma,
			       unsigned long dst_addr, unsigned long src_addr,
			       pte_t *dst_pte, pte_t *src_pte, pte_t orig_src,
			       spinlock_t *dst_ptl, spinlock_t *src_ptl,
			       struct folio *folio, swp_entry_t entry);

/* Bridge into mm/userfaultfd.c's mfill_copy_folio_retry(). */
int uffd_mfill_copy_folio_retry(struct mfill_state *state, struct folio *folio,
				unsigned int offset, unsigned long len,
				struct vm_area_struct **vmap, pmd_t **pmdp);

static inline void uffd_subpage_free_slots(struct mfill_subpage_state *subpage)
{
	__uffd_subpage_free_slots(subpage);
}

static inline void uffd_subpage_put_buffer(struct mfill_subpage_state *subpage)
{
	if (subpage->copy_buffer)
		folio_put(subpage->copy_buffer);
}

static inline pte_t uffd_subpage_mk_cache_pte(struct vm_area_struct *dst_vma,
					      unsigned long dst_addr,
					      struct page *page,
					      bool page_in_cache, pte_t pte)
{
	struct mm_struct *dst_mm = dst_vma->vm_mm;

	if (page_in_cache && mm_page_size(dst_mm) < PAGE_SIZE)
		return phys_pte_mm(dst_mm, page_to_phys(page) +
			vma_page_offset_at(dst_vma, dst_addr).offset,
			dst_vma->vm_page_prot);
	return pte;
}

static inline void uffd_subpage_account_file_pte(struct vm_area_struct *dst_vma,
						 unsigned long dst_addr,
						 struct folio *folio,
						 struct page *page, pte_t pte)
{
	struct mm_struct *dst_mm = dst_vma->vm_mm;

	mm_subpage_file_map_add(dst_vma, pte_phys_mm(dst_mm, pte));
	shmem_uffd_mark_mapped(folio,
		(folio_page_idx(folio, page) << PAGE_SHIFT) +
		vma_page_offset_at(dst_vma, dst_addr).offset,
		mm_page_size(dst_mm));
}

static inline bool uffd_subpage_retry_offset_changed(struct mm_struct *mm,
						     struct vm_area_struct *vma,
						     unsigned long dst_addr,
						     struct vm_page_offset pos)
{
	return mm_page_size(mm) < PAGE_SIZE &&
	       !vm_page_offset_equal(pos, vma_page_offset_at(vma, dst_addr));
}

static inline bool uffd_subpage_validate_move_areas(struct vm_area_struct *src_vma,
						    struct vm_area_struct *dst_vma)
{
	/* Native backing cannot mix droppable and swap-backed slot policies. */
	if (mm_page_size(src_vma->vm_mm) < PAGE_SIZE &&
	    ((src_vma->vm_flags ^ dst_vma->vm_flags) & VM_DROPPABLE))
		return false;
	return true;
}

static inline bool uffd_subpage_vma_can_userfault(struct vm_area_struct *vma,
						  vm_flags_t vm_flags)
{
	if (mm_page_size(vma->vm_mm) == PAGE_SIZE)
		return true;
	if (mm_page_size(vma->vm_mm) > PAGE_SIZE)
		return false;
	if (vma_is_anonymous(vma))
		return !(vm_flags & VM_UFFD_MINOR);
	return vma_is_shmem(vma);
}

static inline __u64 uffd_subpage_filter_ioctls(struct mm_struct *mm,
					       __u64 ioctls)
{
	if (mm_page_size(mm) != PAGE_SIZE)
		ioctls &= (1ULL << _UFFDIO_WAKE) |
			  (1ULL << _UFFDIO_WRITEPROTECT) |
			  (1ULL << _UFFDIO_CONTINUE) |
			  (1ULL << _UFFDIO_COPY) |
			  (1ULL << _UFFDIO_ZEROPAGE) |
			  (1ULL << _UFFDIO_POISON);
	if (mm_page_size(mm) < PAGE_SIZE)
		ioctls |= 1ULL << _UFFDIO_MOVE;
	return ioctls;
}

static inline __u64 uffd_subpage_filter_features(struct mm_struct *mm,
						 __u64 features)
{
	/* Base-page anonymous and shared shmem operations support alternative leaves. */
	if (mm_page_size(mm) != PAGE_SIZE)
		features &= UFFD_FEATURE_PAGEFAULT_FLAG_WP |
			UFFD_FEATURE_MISSING_SHMEM | UFFD_FEATURE_MINOR_SHMEM |
			UFFD_FEATURE_EVENT_FORK | UFFD_FEATURE_EVENT_REMAP |
			UFFD_FEATURE_EVENT_REMOVE | UFFD_FEATURE_EVENT_UNMAP |
			UFFD_FEATURE_SIGBUS | UFFD_FEATURE_THREAD_ID |
			UFFD_FEATURE_EXACT_ADDRESS |
			UFFD_FEATURE_WP_UNPOPULATED | UFFD_FEATURE_WP_ASYNC |
			UFFD_FEATURE_POISON;
	if (mm_page_size(mm) < PAGE_SIZE)
		features |= UFFD_FEATURE_MOVE;
	return features;
}

static inline bool uffd_subpage_ioctl_unsupported(struct mm_struct *mm,
						  unsigned int cmd)
{
	/* Larger-than-native MOVE still requires contiguous-owner support. */
	return cmd == UFFDIO_MOVE && mm_page_size(mm) > PAGE_SIZE;
}

#else /* !CONFIG_MM_SUBPAGE */

static inline void uffd_subpage_free_slots(struct mfill_subpage_state *subpage)
{
}

static inline void uffd_subpage_put_buffer(struct mfill_subpage_state *subpage)
{
}

static inline pte_t uffd_subpage_mk_cache_pte(struct vm_area_struct *dst_vma,
					      unsigned long dst_addr,
					      struct page *page,
					      bool page_in_cache, pte_t pte)
{
	return pte;
}

static inline void uffd_subpage_account_file_pte(struct vm_area_struct *dst_vma,
						 unsigned long dst_addr,
						 struct folio *folio,
						 struct page *page, pte_t pte)
{
}

static inline bool uffd_subpage_retry_offset_changed(struct mm_struct *mm,
						     struct vm_area_struct *vma,
						     unsigned long dst_addr,
						     struct vm_page_offset pos)
{
	return false;
}

static inline int uffd_subpage_mfill_atomic(struct mfill_state *state,
					    struct mfill_subpage_state *subpage,
					    struct vm_area_struct *vma,
					    pmd_t *pmd, unsigned long dst_addr,
					    unsigned long src_addr,
					    unsigned long dst_end,
					    uffd_flags_t flags)
{
	return -EOPNOTSUPP;
}

static inline bool uffd_subpage_try_shmem_hole(struct vm_area_struct *vma,
					       pmd_t *pmd,
					       unsigned long dst_addr,
					       uffd_flags_t flags,
					       struct folio *folio, int *retp)
{
	return false;
}

static inline bool uffd_subpage_shmem_range_missing(struct vm_area_struct *dst_vma,
						    struct folio *folio,
						    pgoff_t pgoff,
						    unsigned long dst_addr)
{
	return false;
}

static inline bool uffd_subpage_pte_anon_exclusive(struct mm_struct *mm,
						   pte_t orig_src)
{
	return false;
}

static inline long uffd_subpage_move_present(struct mm_struct *mm,
					     struct vm_area_struct *dst_vma,
					     struct vm_area_struct *src_vma,
					     unsigned long dst_addr,
					     unsigned long src_addr,
					     pte_t *dst_pte, pte_t *src_pte,
					     pte_t orig_dst, pte_t orig_src,
					     pmd_t *dst_pmd, pmd_t dst_pmdval,
					     spinlock_t *dst_ptl,
					     spinlock_t *src_ptl,
					     struct folio *folio)
{
	return -EOPNOTSUPP;
}

static inline int uffd_subpage_move_swap_pte(struct mm_struct *mm,
					     struct vm_area_struct *dst_vma,
					     struct vm_area_struct *src_vma,
					     unsigned long dst_addr,
					     unsigned long src_addr,
					     pte_t *dst_pte, pte_t *src_pte,
					     pte_t orig_src,
					     spinlock_t *dst_ptl,
					     spinlock_t *src_ptl,
					     struct folio *folio,
					     swp_entry_t entry)
{
	return -EOPNOTSUPP;
}

static inline bool uffd_subpage_validate_move_areas(struct vm_area_struct *src_vma,
						    struct vm_area_struct *dst_vma)
{
	return true;
}

static inline bool uffd_subpage_vma_can_userfault(struct vm_area_struct *vma,
						  vm_flags_t vm_flags)
{
	return true;
}

static inline __u64 uffd_subpage_filter_ioctls(struct mm_struct *mm,
					       __u64 ioctls)
{
	return ioctls;
}

static inline __u64 uffd_subpage_filter_features(struct mm_struct *mm,
						 __u64 features)
{
	return features;
}

static inline bool uffd_subpage_ioctl_unsupported(struct mm_struct *mm,
						  unsigned int cmd)
{
	return false;
}

#endif /* CONFIG_MM_SUBPAGE */

#endif /* CONFIG_MMU */

#endif /* _MM_USER_SUBPAGE_UFFD_H */
