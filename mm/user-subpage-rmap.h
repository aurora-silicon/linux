/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MM_USER_SUBPAGE_RMAP_H
#define _MM_USER_SUBPAGE_RMAP_H

#ifdef CONFIG_MMU

#include <linux/mm_granule.h>
#include <linux/mm_subpage.h>
#include <linux/rmap.h>

#include "internal.h"
#include "user-subpage-internal.h"

struct page_vma_mapped_walk;

#ifdef CONFIG_MM_SUBPAGE

bool try_to_unmap_subpage(struct folio *folio, struct vm_area_struct *vma,
			  struct page_vma_mapped_walk *pvmw,
			  enum ttu_flags flags);
bool try_to_migrate_subpage(struct folio *folio, struct vm_area_struct *vma,
			    struct page_vma_mapped_walk *pvmw,
			    enum ttu_flags flags);

/* Bridges into mm/rmap.c static hot-path helpers; never de-inline callers. */
void rmap_set_anon(struct folio *folio, struct vm_area_struct *vma,
		   unsigned long address, bool exclusive);
void rmap_mod_stat(struct folio *folio, int nr, int nr_pmdmapped);
void rmap_add_subpage_pte(struct folio *folio, struct page *page,
			  struct vm_area_struct *vma);
void rmap_defer_or_flush_tlb(struct vm_area_struct *vma, unsigned long address,
			     unsigned long end, pte_t pte,
			     enum ttu_flags flags);

static inline void mm_subpage_init_anon_vma(struct anon_vma *anon_vma,
					    struct vm_area_struct *vma)
{
	anon_vma->min_folio_order =
		max_t(unsigned int, mm_page_shift(vma->vm_mm), PAGE_SHIFT) -
		PAGE_SHIFT;
}

static inline bool mm_subpage_page_address_in_vma(const struct folio *folio,
						  const struct vm_area_struct *vma,
						  unsigned long *address)
{
	return folio_test_anon(folio) && !folio_test_large(folio) &&
	       mm_subpage_address_in_vma(folio, vma, address);
}

static inline unsigned int folio_rmap_pte_batch(struct vm_area_struct *vma,
						struct folio *folio,
						pte_t *ptep, pte_t pte,
						unsigned int max_nr)
{
	if (mm_page_size(vma->vm_mm) != PAGE_SIZE)
		return folio_subpage_pte_batch(vma, folio, ptep, pte, max_nr, 0);
	return folio_pte_batch(folio, ptep, pte, max_nr);
}

static inline pte_t mm_subpage_migrate_swp_pte(struct mm_struct *mm,
					       pte_t swp_pte, pte_t pteval)
{
	if (mm_page_size(mm) < PAGE_SIZE)
		swp_pte = pte_swp_set_subpage_offset(swp_pte,
			pte_present(pteval) ? pte_phys_mm(mm, pteval) & ~PAGE_MASK :
			pte_swp_subpage_offset(pteval));
	return swp_pte;
}

#else /* !CONFIG_MM_SUBPAGE */

static inline bool try_to_unmap_subpage(struct folio *folio,
					struct vm_area_struct *vma,
					struct page_vma_mapped_walk *pvmw,
					enum ttu_flags flags)
{
	return false;
}

static inline bool try_to_migrate_subpage(struct folio *folio,
					  struct vm_area_struct *vma,
					  struct page_vma_mapped_walk *pvmw,
					  enum ttu_flags flags)
{
	return false;
}

static inline bool rmap_walk_subpages_stub(struct folio *folio,
					   struct rmap_walk_control *rwc,
					   bool locked)
{
	return false;
}

static inline void mm_subpage_init_anon_vma(struct anon_vma *anon_vma,
					    struct vm_area_struct *vma)
{
}

static inline bool mm_subpage_page_address_in_vma(const struct folio *folio,
						  const struct vm_area_struct *vma,
						  unsigned long *address)
{
	return false;
}

static inline unsigned int folio_rmap_pte_batch(struct vm_area_struct *vma,
						struct folio *folio,
						pte_t *ptep, pte_t pte,
						unsigned int max_nr)
{
	return folio_pte_batch(folio, ptep, pte, max_nr);
}

static inline pte_t mm_subpage_migrate_swp_pte(struct mm_struct *mm,
					       pte_t swp_pte, pte_t pteval)
{
	return swp_pte;
}

#endif /* CONFIG_MM_SUBPAGE */

static inline bool mm_subpage_rmap_walk(struct folio *folio,
					struct rmap_walk_control *rwc,
					bool locked)
{
#ifdef CONFIG_MM_SUBPAGE
	return !folio_test_large(folio) && rmap_walk_subpages(folio, rwc, locked);
#else
	return rmap_walk_subpages_stub(folio, rwc, locked);
#endif
}

#endif /* CONFIG_MMU */

#endif /* _MM_USER_SUBPAGE_RMAP_H */
