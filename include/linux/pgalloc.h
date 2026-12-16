/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PGALLOC_H
#define _LINUX_PGALLOC_H

#include <linux/pgtable.h>
#include <asm/pgalloc.h>

/*
 * {pgd,p4d}_populate_kernel() are defined as macros to allow
 * compile-time optimization based on the configured page table levels.
 * Without this, linking may fail because callers (e.g., KASAN) may rely
 * on calls to these functions being optimized away when passing symbols
 * that exist only for certain page table levels.
 */
#define pgd_populate_kernel(addr, pgd, p4d)				\
	do {								\
		pgd_populate(&init_mm, pgd, p4d);			\
		if (ARCH_PAGE_TABLE_SYNC_MASK & PGTBL_PGD_MODIFIED)	\
			arch_sync_kernel_mappings(addr, addr);		\
	} while (0)

#define p4d_populate_kernel(addr, p4d, pud)				\
	do {								\
		p4d_populate(&init_mm, p4d, pud);			\
		if (ARCH_PAGE_TABLE_SYNC_MASK & PGTBL_P4D_MODIFIED)	\
			arch_sync_kernel_mappings(addr, addr);		\
	} while (0)

#ifndef pmd_mktable
/**
 * pmd_mktable() - Construct a PMD table descriptor value without storing it.
 * @mm: Address space that owns the page table.
 * @ptep: Level-3 page table to point to.
 *
 * Builds an architectural PMD table entry pointing to @ptep for use in
 * non-page-table temporaries (such as an on-stack pmd_t passed to
 * pte_offset_map()) without invoking page-table store hooks or barriers.
 *
 * Return: PMD table descriptor value referencing @ptep.
 */
static inline pmd_t pmd_mktable(struct mm_struct *mm, pgtable_t ptep)
{
	pmd_t pmd;

	pmd_populate(mm, &pmd, ptep);
	return pmd;
}
#endif

#ifndef pmd_mktable_kernel
/**
 * pmd_mktable_kernel() - Construct a kernel PMD table descriptor value.
 * @mm: Kernel address space (&init_mm or NULL).
 * @ptep: Kernel level-3 page table to point to.
 *
 * Builds an architectural kernel PMD table entry pointing to @ptep for use in
 * non-page-table temporaries without invoking page-table store hooks or
 * barriers.
 *
 * Return: Kernel PMD table descriptor value referencing @ptep.
 */
static inline pmd_t pmd_mktable_kernel(struct mm_struct *mm, pte_t *ptep)
{
	pmd_t pmd;

	pmd_populate_kernel(mm, &pmd, ptep);
	return pmd;
}
#endif

#endif /* _LINUX_PGALLOC_H */
