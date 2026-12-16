/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_PGTABLE_HOOKS_H
#define __ASM_PGTABLE_HOOKS_H

#ifndef __ASSEMBLER__

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/types.h>
#include <asm/cmpxchg.h>
#include <asm/memory.h>
#include <asm/pgtable-hwdef.h>
#include <asm/pgtable-types.h>

/*
 * Arm64 hardware translation table levels passed to page-table write hooks.
 * At any level N < ARM64_PGTABLE_LEVEL_L3, a valid table descriptor points to
 * a level N + 1 table.
 */
#define ARM64_PGTABLE_LEVEL_LM1	(-1)	/* 5-level PGD (FEAT_LPA2) */
#define ARM64_PGTABLE_LEVEL_L0	0	/* P4D / 4-level PGD */
#define ARM64_PGTABLE_LEVEL_L1	1	/* PUD / 3-level PGD */
#define ARM64_PGTABLE_LEVEL_L2	2	/* PMD / 2-level PGD */
#define ARM64_PGTABLE_LEVEL_L3	3	/* PTE (leaf) */

/**
 * arm64_pgtable_root_level() - Return the hardware level of native root tables.
 *
 * Return: Hardware translation level (-1..2) corresponding to @vabits_actual
 * and the kernel's configured page granule.
 */
static __always_inline int arm64_pgtable_root_level(void)
{
	return 4 - ARM64_HW_PGTABLE_LEVELS(vabits_actual);
}

#define arm64_pgtable_level_from_generic(lvl) ({			\
	typeof(lvl) __lvl = (lvl);					\
	__lvl == PGTABLE_LEVEL_PTE ? ARM64_PGTABLE_LEVEL_L3 :		\
	__lvl == PGTABLE_LEVEL_PMD ? ARM64_PGTABLE_LEVEL_L2 :		\
	__lvl == PGTABLE_LEVEL_PUD ? ARM64_PGTABLE_LEVEL_L1 :		\
	__lvl == PGTABLE_LEVEL_P4D ? ARM64_PGTABLE_LEVEL_L0 :		\
	arm64_pgtable_root_level();					\
})

/*
 * Hierarchical table attribute bits [63:59] in arm64 table descriptors
 * (PXNTable, UXNTable, APTable[1:0], NSTable).
 */
#define ARM64_PGTABLE_TABLE_ATTR_MASK	GENMASK_ULL(63, 59)

/*
 * Backend-declared page-table format restrictions.
 *
 * A backend may declare restrictions early (after jump_label_init() and before
 * paging_init()) via arm64_pgtable_write_hooks_restrict(), and/or via
 * struct arm64_pgtable_write_ops::restrictions.
 */
#define ARM64_PGTABLE_NO_TABLE_ATTRS	BIT(0)	/* table bits [63:59] must be 0 */
#define ARM64_PGTABLE_NO_CONT_BIT	BIT(1)	/* leaf PTE_CONT/PMD_SECT_CONT off */
#define ARM64_PGTABLE_NO_PUD_BLOCK	BIT(2)	/* no level-1 (PUD) block entries */
#define ARM64_PGTABLE_NO_PMD_BLOCK	BIT(3)	/* no level-2 (PMD) block entries */
#define ARM64_PGTABLE_PAGE_SIZED_PGD	BIT(4)	/* root PGD owns a whole page */
#define ARM64_PGTABLE_RESTRICT_MASK	(ARM64_PGTABLE_NO_TABLE_ATTRS | \
					 ARM64_PGTABLE_NO_CONT_BIT | \
					 ARM64_PGTABLE_NO_PUD_BLOCK | \
					 ARM64_PGTABLE_NO_PMD_BLOCK | \
					 ARM64_PGTABLE_PAGE_SIZED_PGD)

#ifdef CONFIG_ARM64_PGTABLE_WRITE_HOOKS

#include <linux/jump_label.h>

/**
 * struct arm64_pgtable_write_ops - Backend callbacks for mediating page tables.
 * @restrictions: Bitmask of ARM64_PGTABLE_NO_* descriptor format restrictions
 *                required by this backend.
 * @write_entry: Write @val to page-table slot @slot at hardware level @level.
 * @xchg_entry: Atomically exchange @slot with @val at @level and return the old
 *              entry.
 * @cmpxchg_entry: Atomically compare-and-exchange @slot from @old to @new at
 *                 @level and return the previous entry.
 * @write_range: Optional; write a contiguous run of @nr entries starting at
 *               @slot with starting descriptor @val and per-entry physical
 *               address increment @step (bytes, or 0 for a constant value) at
 *               @level. Bounded to a single page table.
 * @clear_range: Optional; atomically clear a contiguous run of @nr entries
 *               starting at @slot at @level and return the first entry with
 *               accessed and dirty bits accumulated across the run (when the
 *               first entry is present). Bounded to a single page table.
 * @wrprotect_range: Optional; atomically write-protect a contiguous run of @nr
 *                   entries starting at @slot at @level, preserving hardware
 *                   dirty state. Bounded to a single page table.
 * @modify_prot_start_range: Optional; start a protection-modification
 *                           transaction on @nr entries starting at @slot at
 *                           @level, clearing the slots and returning the first
 *                           entry with accumulated accessed/dirty bits.
 * @modify_prot_commit_range: Optional; commit a protection-modification
 *                            transaction on @nr entries starting at @slot at
 *                            @level with starting descriptor @val and byte
 *                            increment @step.
 * @table_alloc: Optional; called when a 2^@order page allocation at physical
 *               address @pa becomes a page-table page at hardware level @level.
 * @table_free: Optional; called before a 2^@order page-table allocation at
 *              physical address @pa ceases to be a page-table page.
 * @table_free_if_marked: Optional; like @table_free, but silently ignores pages
 *                        that are not tracked as page-table pages (used when
 *                        freeing mixed control-page lists such as kexec).
 *
 * All callbacks may be invoked from atomic, spinlock-held, or hard-IRQ context
 * (for example __set_fixmap() in ghes_iounmap_irq()) and must not sleep.
 * @slot may be a linear-map address, a kernel-image symbol address, or a fixmap
 * address (FIX_PGD..FIX_PTE).
 */
struct arm64_pgtable_write_ops {
	unsigned long restrictions;
	void (*write_entry)(ptval_t *slot, ptval_t val, int level,
			    unsigned long caller);
	ptval_t (*xchg_entry)(ptval_t *slot, ptval_t val, int level,
			      unsigned long caller);
	ptval_t (*cmpxchg_entry)(ptval_t *slot, ptval_t old, ptval_t new,
				 int level, unsigned long caller);
	void (*write_range)(ptval_t *slot, ptval_t val, u64 step,
			    unsigned int nr, int level, unsigned long caller);
	ptval_t (*clear_range)(ptval_t *slot, unsigned int nr, int level,
			       unsigned long caller);
	void (*wrprotect_range)(ptval_t *slot, unsigned int nr, int level,
				unsigned long caller);
	ptval_t (*modify_prot_start_range)(ptval_t *slot, unsigned int nr,
					   int level, unsigned long caller);
	void (*modify_prot_commit_range)(ptval_t *slot, ptval_t val, u64 step,
					 unsigned int nr, int level,
					 unsigned long caller);
	void (*table_alloc)(phys_addr_t pa, unsigned int order, int level,
			    unsigned long caller);
	void (*table_free)(phys_addr_t pa, unsigned int order,
			   unsigned long caller);
	void (*table_free_if_marked)(phys_addr_t pa, unsigned int order,
				     unsigned long caller);
};

DECLARE_STATIC_KEY_FALSE(arm64_pgtable_write_hooks_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_no_table_attrs_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_no_cont_bit_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_no_pud_block_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_no_pmd_block_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_page_sized_pgd_key);

int arm64_pgtable_write_hooks_restrict(unsigned long flags);
unsigned long arm64_pgtable_write_hooks_restrictions(void);
void arm64_pgtable_apply_early_overrides(void);
int arm64_pgtable_write_hooks_register(const struct arm64_pgtable_write_ops *ops);

int arm64_pgtable_request_reserved_va(size_t size, size_t align);
void arm64_pgtable_reserve_early_va(void);
unsigned long arm64_pgtable_reserved_va(size_t *size);

void __arm64_pgtable_write(ptval_t *slot, ptval_t val, int level);
ptval_t __arm64_pgtable_xchg(ptval_t *slot, ptval_t val, int level);
ptval_t __arm64_pgtable_cmpxchg(ptval_t *slot, ptval_t old, ptval_t new,
				int level);
void __arm64_pgtable_write_range(ptval_t *slot, ptval_t val, u64 step,
				 unsigned int nr, int level);
ptval_t __arm64_pgtable_clear_range(ptval_t *slot, unsigned int nr, int level);
void __arm64_pgtable_wrprotect_range(ptval_t *slot, unsigned int nr, int level);
ptval_t __arm64_pgtable_modify_prot_start_range(ptval_t *slot, unsigned int nr,
						int level);
void __arm64_pgtable_modify_prot_commit_range(ptval_t *slot, ptval_t val,
					      u64 step, unsigned int nr,
					      int level);
void __arm64_pgtable_page_alloc(phys_addr_t pa, unsigned int order, int level);
void __arm64_pgtable_page_free(phys_addr_t pa, unsigned int order);
void __arm64_pgtable_page_free_if_marked(phys_addr_t pa, unsigned int order);

/**
 * arm64_pgtable_write_hooks_enabled() - Check whether a write backend is active.
 *
 * Return: %true if a backend has been registered and enabled, %false otherwise.
 */
static __always_inline bool arm64_pgtable_write_hooks_enabled(void)
{
	return static_branch_unlikely(&arm64_pgtable_write_hooks_key);
}

/**
 * arm64_pgtable_no_table_attrs() - Check whether table attribute bits [63:59]
 * must remain zero on table descriptors.
 *
 * Return: %true if a backend declared %ARM64_PGTABLE_NO_TABLE_ATTRS.
 */
static __always_inline bool arm64_pgtable_no_table_attrs(void)
{
	return static_branch_unlikely(&arm64_pgtable_no_table_attrs_key);
}

/**
 * arm64_pgtable_no_cont_bit() - Check whether the contiguous hint bit is
 * forbidden on leaf descriptors.
 *
 * Return: %true if a backend declared %ARM64_PGTABLE_NO_CONT_BIT.
 */
static __always_inline bool arm64_pgtable_no_cont_bit(void)
{
	return static_branch_unlikely(&arm64_pgtable_no_cont_bit_key);
}

/**
 * arm64_pgtable_no_pud_block() - Check whether level-1 (PUD) block mappings
 * are forbidden.
 *
 * Return: %true if a backend declared %ARM64_PGTABLE_NO_PUD_BLOCK.
 */
static __always_inline bool arm64_pgtable_no_pud_block(void)
{
	return static_branch_unlikely(&arm64_pgtable_no_pud_block_key);
}

/**
 * arm64_pgtable_no_pmd_block() - Check whether level-2 (PMD) block mappings
 * are forbidden.
 *
 * Return: %true if a backend declared %ARM64_PGTABLE_NO_PMD_BLOCK.
 */
static __always_inline bool arm64_pgtable_no_pmd_block(void)
{
	return static_branch_unlikely(&arm64_pgtable_no_pmd_block_key);
}

/**
 * arm64_pgtable_page_sized_pgd() - Check whether root PGDs must occupy whole
 * physical pages rather than sharing a slab page.
 *
 * Return: %true if a backend declared %ARM64_PGTABLE_PAGE_SIZED_PGD.
 */
static __always_inline bool arm64_pgtable_page_sized_pgd(void)
{
	return static_branch_unlikely(&arm64_pgtable_page_sized_pgd_key);
}

/**
 * arm64_pgtable_write() - Write a page-table descriptor through the hook layer.
 * @slot: Pointer to the descriptor slot to update.
 * @val: Raw 64-bit descriptor value to store.
 * @level: Arm64 hardware translation table level (-1..3) of @slot.
 */
static __always_inline void arm64_pgtable_write(ptval_t *slot, ptval_t val,
						int level)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key)) {
		__arm64_pgtable_write(slot, val, level);
		return;
	}
	WRITE_ONCE(*slot, val);
}

/**
 * arm64_pgtable_xchg_relaxed() - Exchange a page-table descriptor.
 * @slot: Pointer to the descriptor slot to exchange.
 * @val: Raw 64-bit descriptor value to store.
 * @level: Arm64 hardware translation table level (-1..3) of @slot.
 *
 * Return: Previous 64-bit descriptor value in @slot.
 */
static __always_inline ptval_t arm64_pgtable_xchg_relaxed(ptval_t *slot,
							  ptval_t val,
							  int level)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		return __arm64_pgtable_xchg(slot, val, level);
	return xchg_relaxed(slot, val);
}

/**
 * arm64_pgtable_cmpxchg_relaxed() - Relaxed compare-and-exchange on a slot.
 * @slot: Pointer to the descriptor slot to update.
 * @old: Expected current descriptor value.
 * @new: Replacement descriptor value.
 * @level: Arm64 hardware translation table level (-1..3) of @slot.
 *
 * Return: Previous 64-bit descriptor value observed in @slot.
 */
static __always_inline ptval_t arm64_pgtable_cmpxchg_relaxed(ptval_t *slot,
							     ptval_t old,
							     ptval_t new,
							     int level)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		return __arm64_pgtable_cmpxchg(slot, old, new, level);
	return cmpxchg_relaxed(slot, old, new);
}

/**
 * arm64_pgtable_try_cmpxchg() - Full-barrier try_cmpxchg on a descriptor slot.
 * @slot: Pointer to the descriptor slot to update.
 * @oldp: Pointer to expected value; updated with the observed value on failure.
 * @new: Replacement descriptor value.
 * @level: Arm64 hardware translation table level (-1..3) of @slot.
 *
 * Return: %true if @slot equalled *@oldp and was replaced with @new,
 * %false otherwise.
 */
static __always_inline bool arm64_pgtable_try_cmpxchg(ptval_t *slot,
						      ptval_t *oldp,
						      ptval_t new, int level)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key)) {
		ptval_t old = *oldp;
		ptval_t prev = __arm64_pgtable_cmpxchg(slot, old, new, level);

		if (prev == old)
			return true;
		*oldp = prev;
		return false;
	}
	return try_cmpxchg(slot, oldp, new);
}

/**
 * arm64_pgtable_page_alloc() - Notify backend that pages became a page table.
 * @pa: Physical address of the first page in the allocation.
 * @order: Allocation order (2^@order host pages).
 * @level: Arm64 hardware translation table level (-1..3).
 */
static __always_inline void arm64_pgtable_page_alloc(phys_addr_t pa,
						     unsigned int order,
						     int level)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		__arm64_pgtable_page_alloc(pa, order, level);
}

/**
 * arm64_pgtable_page_free() - Notify backend that pages cease to be a table.
 * @pa: Physical address of the first page in the allocation.
 * @order: Allocation order (2^@order host pages).
 */
static __always_inline void arm64_pgtable_page_free(phys_addr_t pa,
						    unsigned int order)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		__arm64_pgtable_page_free(pa, order);
}

/**
 * arm64_pgtable_page_free_if_marked() - Release page-table state if present.
 * @pa: Physical address of the first page in the allocation.
 * @order: Allocation order (2^@order host pages).
 */
static __always_inline void arm64_pgtable_page_free_if_marked(phys_addr_t pa,
							      unsigned int order)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		__arm64_pgtable_page_free_if_marked(pa, order);
}

#else /* !CONFIG_ARM64_PGTABLE_WRITE_HOOKS */

static __always_inline bool arm64_pgtable_write_hooks_enabled(void)
{
	return false;
}

static __always_inline bool arm64_pgtable_no_table_attrs(void)
{
	return false;
}

static __always_inline bool arm64_pgtable_no_cont_bit(void)
{
	return false;
}

static __always_inline bool arm64_pgtable_no_pud_block(void)
{
	return false;
}

static __always_inline bool arm64_pgtable_no_pmd_block(void)
{
	return false;
}

static __always_inline bool arm64_pgtable_page_sized_pgd(void)
{
	return false;
}

static __always_inline void arm64_pgtable_apply_early_overrides(void)
{
}

static __always_inline unsigned long arm64_pgtable_write_hooks_restrictions(void)
{
	return 0;
}

static __always_inline void arm64_pgtable_reserve_early_va(void)
{
}

static __always_inline unsigned long arm64_pgtable_reserved_va(size_t *size)
{
	if (size)
		*size = 0;
	return 0;
}

static __always_inline void arm64_pgtable_write(ptval_t *slot, ptval_t val,
						int level)
{
	WRITE_ONCE(*slot, val);
}

static __always_inline ptval_t arm64_pgtable_xchg_relaxed(ptval_t *slot,
							  ptval_t val,
							  int level)
{
	return xchg_relaxed(slot, val);
}

static __always_inline ptval_t arm64_pgtable_cmpxchg_relaxed(ptval_t *slot,
							     ptval_t old,
							     ptval_t new,
							     int level)
{
	return cmpxchg_relaxed(slot, old, new);
}

static __always_inline bool arm64_pgtable_try_cmpxchg(ptval_t *slot,
						      ptval_t *oldp,
						      ptval_t new, int level)
{
	return try_cmpxchg(slot, oldp, new);
}

static __always_inline void __arm64_pgtable_write_range(ptval_t *slot,
							ptval_t val, u64 step,
							unsigned int nr,
							int level)
{
}

static __always_inline ptval_t __arm64_pgtable_clear_range(ptval_t *slot,
							   unsigned int nr,
							   int level)
{
	return 0;
}

static __always_inline void __arm64_pgtable_wrprotect_range(ptval_t *slot,
							    unsigned int nr,
							    int level)
{
}

static __always_inline ptval_t
__arm64_pgtable_modify_prot_start_range(ptval_t *slot, unsigned int nr,
					int level)
{
	return 0;
}

static __always_inline void
__arm64_pgtable_modify_prot_commit_range(ptval_t *slot, ptval_t val, u64 step,
					 unsigned int nr, int level)
{
}

static __always_inline void arm64_pgtable_page_alloc(phys_addr_t pa,
						     unsigned int order,
						     int level)
{
}

static __always_inline void arm64_pgtable_page_free(phys_addr_t pa,
						    unsigned int order)
{
}

static __always_inline void arm64_pgtable_page_free_if_marked(phys_addr_t pa,
							      unsigned int order)
{
}

#endif /* CONFIG_ARM64_PGTABLE_WRITE_HOOKS */

#endif /* !__ASSEMBLER__ */

#endif /* __ASM_PGTABLE_HOOKS_H */
