/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Based on arch/arm/include/asm/tlb.h
 *
 * Copyright (C) 2002 Russell King
 * Copyright (C) 2012 ARM Ltd.
 */
#ifndef __ASM_TLB_H
#define __ASM_TLB_H

#include <linux/pagemap.h>
#include <asm/pgtable-hooks.h>

#ifdef CONFIG_HAVE_ARCH_TLB_REMOVE_TABLE
void __tlb_remove_table(void *token);
#endif
#if defined(CONFIG_ARM64_USER4K_EXPERIMENTAL) || defined(CONFIG_ARM64_PGTABLE_WRITE_HOOKS)
/* Fragment and table-cache tagged tokens cannot be dereferenced as ptdesc. */
#define tlb_table_is_ptdesc(token) (!((unsigned long)(token) & 0x7UL))
#endif

#define tlb_flush tlb_flush
static void tlb_flush(struct mmu_gather *tlb);

#include <asm-generic/tlb.h>

/*
 * get the tlbi levels in arm64.  Default value is TLBI_TTL_UNKNOWN if more than
 * one of cleared_* is set or neither is set - this elides the level hinting to
 * the hardware.
 */
static inline int tlb_get_level(struct mmu_gather *tlb)
{
	/* The TTL field is only valid for the leaf entry. */
	if (tlb->freed_tables)
		return TLBI_TTL_UNKNOWN;

	if (tlb->cleared_ptes && !(tlb->cleared_pmds ||
				   tlb->cleared_puds ||
				   tlb->cleared_p4ds))
		return 3;

	if (tlb->cleared_pmds && !(tlb->cleared_ptes ||
				   tlb->cleared_puds ||
				   tlb->cleared_p4ds))
		return 2;

	if (tlb->cleared_puds && !(tlb->cleared_ptes ||
				   tlb->cleared_pmds ||
				   tlb->cleared_p4ds))
		return 1;

	if (tlb->cleared_p4ds && !(tlb->cleared_ptes ||
				   tlb->cleared_pmds ||
				   tlb->cleared_puds))
		return 0;

	return TLBI_TTL_UNKNOWN;
}

static inline void tlb_flush(struct mmu_gather *tlb)
{
	struct vm_area_struct vma = TLB_FLUSH_VMA(tlb->mm, 0);
	tlbf_t flags = (tlb->freed_tables || tlb->unshared_tables) ?
			TLBF_NONE : TLBF_NOWALKCACHE;
	unsigned long stride = tlb_get_unmap_size(tlb);
	int tlb_level = tlb_get_level(tlb);

	/*
	 * If we're tearing down the address space then we only care about
	 * invalidating the walk-cache, since the ASID allocator won't
	 * reallocate our ASID without invalidating the entire TLB.
	 */
	if (tlb->fullmm) {
		if (tlb->freed_tables)
			flush_tlb_mm(tlb->mm);
		return;
	}

	__flush_tlb_range(&vma, tlb->start, tlb->end, stride,
			  tlb_level, flags);
}

static inline void __pte_free_tlb(struct mmu_gather *tlb, pgtable_t pte,
				  unsigned long addr)
{
	struct ptdesc *ptdesc = page_ptdesc(pgtable_to_page(pte));

#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
	if (test_bit(PT_fragmented, &ptdesc->pt_flags.f)) {
		tlb_remove_table(tlb, (void *)((unsigned long)pte | 1));
		return;
	}
#endif
	if (tlb->mm != &init_mm && arm64_pgtable_table_cache_enabled()) {
		tlb_remove_table(tlb,
				 arm64_pgtable_tlb_token(ptdesc,
							 ARM64_PTCACHE_PTE));
		return;
	}
	tlb_remove_ptdesc(tlb, ptdesc);
}

#if CONFIG_PGTABLE_LEVELS > 2
static inline void __pmd_free_tlb(struct mmu_gather *tlb, pmd_t *pmdp,
				  unsigned long addr)
{
	struct ptdesc *ptdesc = virt_to_ptdesc(pmdp);

#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
	if (test_bit(PT_fragmented, &ptdesc->pt_flags.f)) {
		tlb_remove_table(tlb, (void *)((unsigned long)pmdp | 1));
		return;
	}
#endif
	if (tlb->mm != &init_mm && arm64_pgtable_table_cache_enabled()) {
		tlb_remove_table(tlb,
				 arm64_pgtable_tlb_token(ptdesc,
							 ARM64_PTCACHE_PMD));
		return;
	}
	tlb_remove_ptdesc(tlb, ptdesc);
}
#endif

#if CONFIG_PGTABLE_LEVELS > 3
static inline void __pud_free_tlb(struct mmu_gather *tlb, pud_t *pudp,
				  unsigned long addr)
{
	struct ptdesc *ptdesc = virt_to_ptdesc(pudp);

	if (mm_pud_folded(tlb->mm))
		return;

#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
	if (test_bit(PT_fragmented, &ptdesc->pt_flags.f)) {
		tlb_remove_table(tlb, (void *)((unsigned long)pudp | 1));
		return;
	}
#endif
	if (tlb->mm != &init_mm && arm64_pgtable_table_cache_enabled()) {
		tlb_remove_table(tlb,
				 arm64_pgtable_tlb_token(ptdesc,
							 ARM64_PTCACHE_PUD));
		return;
	}
	tlb_remove_ptdesc(tlb, ptdesc);
}
#endif

#if CONFIG_PGTABLE_LEVELS > 4
static inline void __p4d_free_tlb(struct mmu_gather *tlb, p4d_t *p4dp,
				  unsigned long addr)
{
	struct ptdesc *ptdesc = virt_to_ptdesc(p4dp);

	if (!pgtable_l5_enabled())
		return;

	tlb_remove_ptdesc(tlb, ptdesc);
}
#endif

#endif
