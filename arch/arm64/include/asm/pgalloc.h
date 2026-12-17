/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Based on arch/arm/include/asm/pgalloc.h
 *
 * Copyright (C) 2000-2001 Russell King
 * Copyright (C) 2012 ARM Ltd.
 */
#ifndef __ASM_PGALLOC_H
#define __ASM_PGALLOC_H

#include <asm/pgtable-hooks.h>
#include <asm/pgtable-hwdef.h>
#include <asm/processor.h>
#include <asm/cacheflush.h>
#include <asm/tlbflush.h>

#define __HAVE_ARCH_PGD_FREE
#define __HAVE_ARCH_PUD_FREE
#if defined(CONFIG_ARM64_USER4K_EXPERIMENTAL) || defined(CONFIG_ARM64_PGTABLE_WRITE_HOOKS)
#define __HAVE_ARCH_PTE_ALLOC_ONE
#define __HAVE_ARCH_PTE_FREE
#define __HAVE_ARCH_PMD_ALLOC_ONE
#define __HAVE_ARCH_PMD_FREE
#define __HAVE_ARCH_PUD_ALLOC_ONE
#endif
#include <asm-generic/pgalloc.h>
#include <asm/user-pgalloc.h>

#if !defined(CONFIG_ARM64_USER4K_EXPERIMENTAL) && defined(CONFIG_ARM64_PGTABLE_WRITE_HOOKS)
static inline pgtable_t pte_alloc_one_noprof(struct mm_struct *mm)
{
	if (mm != &init_mm && arm64_pgtable_table_cache_enabled()) {
		struct ptdesc *pt = arm64_pgtable_cache_alloc(mm, ARM64_PTCACHE_PTE);

		return pt ? pgtable_from_page(ptdesc_page(pt)) : NULL;
	}
	return __pte_alloc_one_noprof(mm, GFP_PGTABLE_USER);
}
#define pte_alloc_one(...) alloc_hooks(pte_alloc_one_noprof(__VA_ARGS__))

static inline void pte_free(struct mm_struct *mm, pgtable_t pte_page)
{
	struct ptdesc *ptdesc = page_ptdesc(pgtable_to_page(pte_page));

	if (mm == &init_mm ||
	    !arm64_pgtable_cache_free_ptdesc(ptdesc, ARM64_PTCACHE_PTE))
		pagetable_dtor_free(ptdesc);
}

#if CONFIG_PGTABLE_LEVELS > 2
static inline pmd_t *pmd_alloc_one_noprof(struct mm_struct *mm, unsigned long addr)
{
	if (mm != &init_mm && arm64_pgtable_table_cache_enabled()) {
		struct ptdesc *pt = arm64_pgtable_cache_alloc(mm, ARM64_PTCACHE_PMD);

		return pt ? ptdesc_address(pt) : NULL;
	}
	return __pmd_alloc_one_noprof(mm, addr);
}
#define pmd_alloc_one(...) alloc_hooks(pmd_alloc_one_noprof(__VA_ARGS__))

static inline void pmd_free(struct mm_struct *mm, pmd_t *pmd)
{
	struct ptdesc *ptdesc = virt_to_ptdesc(pmd);

	if (mm == &init_mm ||
	    !arm64_pgtable_cache_free_ptdesc(ptdesc, ARM64_PTCACHE_PMD))
		pagetable_dtor_free(ptdesc);
}
#endif

#if CONFIG_PGTABLE_LEVELS > 3
static inline pud_t *pud_alloc_one_noprof(struct mm_struct *mm, unsigned long addr)
{
	if (mm != &init_mm && arm64_pgtable_table_cache_enabled()) {
		struct ptdesc *pt = arm64_pgtable_cache_alloc(mm, ARM64_PTCACHE_PUD);

		return pt ? ptdesc_address(pt) : NULL;
	}
	return __pud_alloc_one_noprof(mm, addr);
}
#define pud_alloc_one(...) alloc_hooks(pud_alloc_one_noprof(__VA_ARGS__))
#endif
#endif

#define PGD_SIZE	(PTRS_PER_PGD * sizeof(pgd_t))

#if CONFIG_PGTABLE_LEVELS > 2

static inline void __pud_populate(pud_t *pudp, phys_addr_t pmdp, pudval_t prot)
{
	set_pud(pudp, __pud(__phys_to_pud_val(pmdp) | prot));
}

static inline void pud_populate(struct mm_struct *mm, pud_t *pudp, pmd_t *pmdp)
{
	pudval_t pudval = PUD_TYPE_TABLE | PUD_TABLE_AF;

	if (!arm64_pgtable_no_table_attrs())
		pudval |= (mm == &init_mm) ? PUD_TABLE_UXN : PUD_TABLE_PXN;
#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
	if (arm64_mm_alt_granule(mm)) {
		set_pud(pudp, __pud(__pa(pmdp) | pudval));
		return;
	}
#endif
	__pud_populate(pudp, __pa(pmdp), pudval);
}
#else
static inline void __pud_populate(pud_t *pudp, phys_addr_t pmdp, pudval_t prot)
{
	BUILD_BUG();
}
#endif	/* CONFIG_PGTABLE_LEVELS > 2 */

#if CONFIG_PGTABLE_LEVELS > 3

static inline void __p4d_populate(p4d_t *p4dp, phys_addr_t pudp, p4dval_t prot)
{
	if (pgtable_l4_enabled())
		set_p4d(p4dp, __p4d(__phys_to_p4d_val(pudp) | prot));
}

static inline void p4d_populate(struct mm_struct *mm, p4d_t *p4dp, pud_t *pudp)
{
	p4dval_t p4dval = P4D_TYPE_TABLE | P4D_TABLE_AF;

	if (!arm64_pgtable_no_table_attrs())
		p4dval |= (mm == &init_mm) ? P4D_TABLE_UXN : P4D_TABLE_PXN;
#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
	if (arm64_mm_alt_granule(mm)) {
		set_p4d(p4dp, __p4d(__pa(pudp) | p4dval));
		return;
	}
#endif
	__p4d_populate(p4dp, __pa(pudp), p4dval);
}

static inline void pud_free(struct mm_struct *mm, pud_t *pud)
{
	if (mm_pud_folded(mm))
		return;
#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
	arm64_pgtable_free_kind(pud, mm != &init_mm ? ARM64_PTCACHE_PUD :
						      ARM64_PTCACHE_NONE);
#else
	if (mm == &init_mm ||
	    !arm64_pgtable_cache_free_ptdesc(virt_to_ptdesc(pud),
					     ARM64_PTCACHE_PUD))
		__pud_free(mm, pud);
#endif
}
#else
static inline void __p4d_populate(p4d_t *p4dp, phys_addr_t pudp, p4dval_t prot)
{
	BUILD_BUG();
}
#endif	/* CONFIG_PGTABLE_LEVELS > 3 */

#if CONFIG_PGTABLE_LEVELS > 4

static inline void __pgd_populate(pgd_t *pgdp, phys_addr_t p4dp, pgdval_t prot)
{
	if (pgtable_l5_enabled())
		set_pgd(pgdp, __pgd(__phys_to_pgd_val(p4dp) | prot));
}

static inline void pgd_populate(struct mm_struct *mm, pgd_t *pgdp, p4d_t *p4dp)
{
	pgdval_t pgdval = PGD_TYPE_TABLE | PGD_TABLE_AF;

	if (!arm64_pgtable_no_table_attrs())
		pgdval |= (mm == &init_mm) ? PGD_TABLE_UXN : PGD_TABLE_PXN;
	__pgd_populate(pgdp, __pa(p4dp), pgdval);
}

#else
static inline void __pgd_populate(pgd_t *pgdp, phys_addr_t p4dp, pgdval_t prot)
{
	BUILD_BUG();
}
#endif	/* CONFIG_PGTABLE_LEVELS > 4 */

extern pgd_t *pgd_alloc(struct mm_struct *mm);
extern void pgd_free(struct mm_struct *mm, pgd_t *pgdp);

static inline void __pmd_populate(pmd_t *pmdp, phys_addr_t ptep,
				  pmdval_t prot)
{
	set_pmd(pmdp, __pmd(__phys_to_pmd_val(ptep) | prot));
}

/*
 * Construct or populate a PMD table entry pointing to a level-3 PTE table.
 */
static inline pmd_t
pmd_mktable_kernel(struct mm_struct *mm, pte_t *ptep)
{
	pmdval_t pmdval = PMD_TYPE_TABLE | PMD_TABLE_AF;

	VM_BUG_ON(mm && mm != &init_mm);
	if (!arm64_pgtable_no_table_attrs())
		pmdval |= PMD_TABLE_UXN;
	return __pmd(__phys_to_pmd_val(__pa(ptep)) | pmdval);
}
#define pmd_mktable_kernel pmd_mktable_kernel

static inline void
pmd_populate_kernel(struct mm_struct *mm, pmd_t *pmdp, pte_t *ptep)
{
	set_pmd(pmdp, pmd_mktable_kernel(mm, ptep));
}

static inline pmd_t
pmd_mktable(struct mm_struct *mm, pgtable_t ptep)
{
	pmdval_t pmdval = PMD_TYPE_TABLE | PMD_TABLE_AF;

	VM_BUG_ON(mm == &init_mm);
	if (!arm64_pgtable_no_table_attrs())
		pmdval |= PMD_TABLE_PXN;
#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
	if (arm64_mm_alt_granule(mm))
		return __pmd(__pa(ptep) | pmdval);
	return __pmd(__phys_to_pmd_val(__pa(ptep)) | pmdval);
#else
	return __pmd(__phys_to_pmd_val(page_to_phys(ptep)) | pmdval);
#endif
}
#define pmd_mktable pmd_mktable

static inline void
pmd_populate(struct mm_struct *mm, pmd_t *pmdp, pgtable_t ptep)
{
	set_pmd(pmdp, pmd_mktable(mm, ptep));
}

#endif
