/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_PGTABLE_HOOKS_H
#define __ASM_PGTABLE_HOOKS_H

#ifndef __ASSEMBLER__

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/errno.h>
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
#define ARM64_PGTABLE_RO_TABLES		BIT(5)	/* backend maps page tables RO */
#define ARM64_PGTABLE_RESTRICT_MASK	(ARM64_PGTABLE_NO_TABLE_ATTRS | \
					 ARM64_PGTABLE_NO_CONT_BIT | \
					 ARM64_PGTABLE_NO_PUD_BLOCK | \
					 ARM64_PGTABLE_NO_PMD_BLOCK | \
					 ARM64_PGTABLE_PAGE_SIZED_PGD | \
					 ARM64_PGTABLE_RO_TABLES)

/*
 * Page-table lifecycle flags passed to @table_alloc and @table_free.
 */
#define ARM64_PGTABLE_ALLOC_KERNEL	BIT(0)	/* kernel (init_mm) table */
#define ARM64_PGTABLE_ALLOC_ROOT	BIT(1)	/* top-level PGD root */
#define ARM64_PGTABLE_ALLOC_4K		BIT(2)	/* 4 KiB user table granule */
#define ARM64_PGTABLE_ALLOC_64K		BIT(3)	/* 64 KiB user table granule */

/**
 * enum arm64_pgtable_batch_op - Operation kind in a deferred write batch.
 * @ARM64_PGTABLE_BATCH_WRITE: Unconditionally store @val into *@slot.
 * @ARM64_PGTABLE_BATCH_WRITE_PRESERVE_AD: Atomically update *@slot to @val
 *                                         while preserving any hardware-set
 *                                         accessed (PTE_AF) or hardware-dirty
 *                                         (PTE_DBM && !PTE_RDONLY) state that
 *                                         raced after the caller read the old
 *                                         entry.
 * @ARM64_PGTABLE_BATCH_WRPROTECT: Atomically write-protect *@slot, preserving
 *                                 any hardware-dirty state in software
 *                                 PTE_DIRTY before clearing PTE_WRITE and
 *                                 setting PTE_RDONLY (@val is unused).
 * @ARM64_PGTABLE_BATCH_WRITE_PRESERVE_A: Atomically update *@slot to @val
 *                                        while preserving any hardware-set
 *                                        accessed (PTE_AF) bit that raced
 *                                        after the caller read the old entry,
 *                                        without preserving hardware dirtiness
 *                                        (used when explicitly cleaning a
 *                                        dirty PTE).
 */
enum arm64_pgtable_batch_op {
	ARM64_PGTABLE_BATCH_WRITE = 0,
	ARM64_PGTABLE_BATCH_WRITE_PRESERVE_AD = 1,
	ARM64_PGTABLE_BATCH_WRPROTECT = 2,
	ARM64_PGTABLE_BATCH_WRITE_PRESERVE_A = 3,
};

struct arm64_pgtable_write_ops;
struct mm_struct;
struct ptdesc;

enum arm64_pgtable_cache_kind {
	ARM64_PTCACHE_NONE = 0,
	ARM64_PTCACHE_PTE = 1,
	ARM64_PTCACHE_PMD = 2,
	ARM64_PTCACHE_PUD = 3,
	ARM64_PTCACHE_PGD = 4,
	ARM64_PTCACHE_NR_KINDS = 4,
};

/*
 * mmu_gather token tag encoding for PTE/PMD/PUD ptdesc pointers:
 *   bit 0:    user4k fragment VA token (not a ptdesc)
 *   bits 2:1: enum arm64_pgtable_cache_kind (1=PTE, 2=PMD, 3=PUD) when bit 0==0
 * struct ptdesc is at least 8-byte aligned (verified by static_assert), so
 * bits [2:0] are always free.
 */
#define ARM64_TLB_PTCACHE_SHIFT		1
#define ARM64_TLB_PTCACHE_MASK		(0x3UL << ARM64_TLB_PTCACHE_SHIFT)

static __always_inline void *
arm64_pgtable_tlb_token(struct ptdesc *ptdesc,
			enum arm64_pgtable_cache_kind kind)
{
	return (void *)((unsigned long)ptdesc |
			((unsigned long)kind << ARM64_TLB_PTCACHE_SHIFT));
}

struct arm64_pgtable_cache_stats {
	u64 hits;
	u64 misses;
	u64 frees_cached;
	u64 evicts;
	u64 shrunk;
	u64 shared_refills;
	u64 shared_spills;
	u64 bucket_hits[ARM64_PTCACHE_NR_KINDS];
	u64 bucket_misses[ARM64_PTCACHE_NR_KINDS];
};

#ifdef CONFIG_ARM64_PGTABLE_WRITE_HOOKS

#include <linux/jump_label.h>
#include <asm/percpu.h>
#include <asm/pgtable-prot.h>

/**
 * struct arm64_pgtable_batch_entry - One deferred page-table update.
 * @slot: Kernel virtual address of the descriptor slot to update.
 * @val: Raw 64-bit descriptor value to store (unused for
 *       %ARM64_PGTABLE_BATCH_WRPROTECT).
 * @level: Arm64 hardware translation table level (-1..3).
 * @op: Operation kind (enum arm64_pgtable_batch_op).
 */
struct arm64_pgtable_batch_entry {
	ptval_t *slot;
	ptval_t val;
	s8 level;
	u8 op;
};

#define ARM64_PGTABLE_BATCH_MAX	128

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
 * @write_batch: Optional; commit a per-CPU deferred batch of @nr updates
 *               (1 <= @nr <= %ARM64_PGTABLE_BATCH_MAX) in program order.
 *               Providing this enables per-CPU lazy-MMU batching for
 *               leaf (level-3) updates whose old value is not returned.
 *               May be invoked from scheduler context (__switch_to()) with
 *               the runqueue lock held and interrupts disabled; implementations
 *               must not sleep, acquire non-raw locks, wake tasks, or call
 *               synchronous printk()/WARN*() (use printk_deferred() if
 *               reporting diagnostics).
 * @clear_batch: Optional; atomically clear a contiguous run of @nr entries
 *               (1 <= @nr <= %ARM64_PGTABLE_BATCH_MAX) starting at @slot at
 *               @level, writing each slot's atomic pre-clear descriptor value
 *               into @old_vals[i]. Bounded to a single page table. Providing
 *               this enables batched file-backed PTE clearing in zap paths
 *               without losing accessed/dirty bits.
 * @table_alloc: Optional; called when a 2^@order page allocation at physical
 *               address @pa becomes a page-table page at hardware level @level.
 * @table_free: Optional; called before a 2^@order page-table allocation at
 *              physical address @pa ceases to be a page-table page.
 * @table_free_if_marked: Optional; like @table_free, but silently ignores pages
 *                        that are not tracked as page-table pages (used when
 *                        freeing mixed control-page lists such as kexec).
 * @use_table_cache: Optional; opt in to the per-CPU pre-typed user page-table
 *                   page cache. Requires @table_alloc and @table_free.
 * @devmem_allowed: Optional; return %false to refuse /dev/mem access to @pa
 *                  (e.g., monitor-private memory or reserved DMA ranges).
 * @user_pfn_allowed: Optional; return %false to refuse a driver's raw PFN
 *                    mapping of @pa into user space (remap_pfn_range(),
 *                    vmf_insert_pfn(), vmf_insert_mixed()).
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
	void (*write_batch)(const struct arm64_pgtable_batch_entry *entries,
			    unsigned int nr, unsigned long caller);
	void (*clear_batch)(ptval_t *slot, ptval_t *old_vals, unsigned int nr,
			    int level, unsigned long caller);
	void (*table_alloc)(phys_addr_t pa, unsigned int order, int level,
			    unsigned int flags, unsigned long caller);
	void (*table_free)(phys_addr_t pa, unsigned int order,
			   unsigned int flags, unsigned long caller);
	void (*table_free_if_marked)(phys_addr_t pa, unsigned int order,
				     unsigned long caller);
	bool use_table_cache;
	bool (*devmem_allowed)(phys_addr_t pa);
	bool (*user_pfn_allowed)(phys_addr_t pa);
};

DECLARE_STATIC_KEY_FALSE(arm64_pgtable_write_hooks_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_write_batch_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_clear_batch_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_table_cache_key);
DECLARE_PER_CPU(unsigned int, arm64_pgtable_batch_nr);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_no_table_attrs_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_no_cont_bit_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_no_pud_block_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_no_pmd_block_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_page_sized_pgd_key);
DECLARE_STATIC_KEY_FALSE(arm64_pgtable_ro_tables_key);

int arm64_pgtable_write_hooks_restrict(unsigned long flags);
unsigned long arm64_pgtable_write_hooks_restrictions(void);
void arm64_pgtable_apply_early_overrides(void);
int arm64_pgtable_write_hooks_register(const struct arm64_pgtable_write_ops *ops);
void arm64_pgtable_write_hooks_unregister(const struct arm64_pgtable_write_ops *ops);

int arm64_pgtable_request_reserved_va(size_t size, size_t align);
void arm64_pgtable_reserve_early_va(void);
unsigned long arm64_pgtable_reserved_va(size_t *size);
int arm64_pgtable_register_late_init(void (*fn)(void));
void arm64_pgtable_late_init(void);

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
					      int level,
					      enum arm64_pgtable_batch_op op);
void __arm64_pgtable_flush_batch(void);
void __arm64_pgtable_flush_if_queued(const ptval_t *slot, unsigned int nr);
void __arm64_pgtable_clear_batch(ptval_t *slot, ptval_t *old_vals,
				 unsigned int nr, int level);
void __arm64_pgtable_page_alloc(phys_addr_t pa, unsigned int order, int level,
				unsigned int flags);
void __arm64_pgtable_page_free(phys_addr_t pa, unsigned int order,
			       unsigned int flags);
void __arm64_pgtable_page_free_if_marked(phys_addr_t pa, unsigned int order);
bool __arm64_pgtable_devmem_allowed(phys_addr_t pa);
bool __arm64_pgtable_user_pfn_allowed(phys_addr_t pa);
struct ptdesc *__arm64_pgtable_cache_alloc(struct mm_struct *mm,
					   enum arm64_pgtable_cache_kind kind);
bool __arm64_pgtable_cache_free_ptdesc(struct ptdesc *ptdesc,
				       enum arm64_pgtable_cache_kind kind);
void arm64_pgtable_cache_read_stats(struct arm64_pgtable_cache_stats *out);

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
 * arm64_pgtable_write_batch_enabled() - Check whether deferred lazy-MMU
 * batching is active for the registered backend.
 *
 * Return: %true if a backend providing @write_batch is active.
 */
static __always_inline bool arm64_pgtable_write_batch_enabled(void)
{
	return static_branch_unlikely(&arm64_pgtable_write_batch_key);
}

/**
 * arm64_pgtable_clear_batch_enabled() - Check whether batched clear-and-read
 * is active for the registered backend.
 *
 * Return: %true if a backend providing @clear_batch is active.
 */
static __always_inline bool arm64_pgtable_clear_batch_enabled(void)
{
	return static_branch_unlikely(&arm64_pgtable_clear_batch_key);
}

static __always_inline bool arm64_pgtable_table_cache_enabled(void)
{
	return static_branch_unlikely(&arm64_pgtable_table_cache_key);
}

static __always_inline struct ptdesc *
arm64_pgtable_cache_alloc(struct mm_struct *mm,
			  enum arm64_pgtable_cache_kind kind)
{
	return __arm64_pgtable_cache_alloc(mm, kind);
}

static __always_inline bool
arm64_pgtable_devmem_allowed(phys_addr_t pa)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		return __arm64_pgtable_devmem_allowed(pa);
	return true;
}

static __always_inline bool
arm64_pgtable_user_pfn_allowed(phys_addr_t pa)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		return __arm64_pgtable_user_pfn_allowed(pa);
	return true;
}

static __always_inline bool
arm64_pgtable_cache_free_ptdesc(struct ptdesc *ptdesc,
				enum arm64_pgtable_cache_kind kind)
{
	if (static_branch_unlikely(&arm64_pgtable_table_cache_key))
		return __arm64_pgtable_cache_free_ptdesc(ptdesc, kind);
	return false;
}

/**
 * arm64_pgtable_merge_preserve_ad() - Merge concurrent hardware AF/DBM updates.
 * @cur: Current descriptor value read atomically from the page-table slot.
 * @val: Target descriptor value prepared from an earlier read of the slot.
 *
 * Implements the arm64 accessed/dirty preservation rule for
 * %ARM64_PGTABLE_BATCH_WRITE_PRESERVE_AD: if @cur is valid and hardware set
 * %PTE_AF or cleared %PTE_RDONLY on a %PTE_WRITE (DBM) entry since the caller
 * prepared @val, carry those updates into the returned descriptor without
 * losing dirtiness or breaking the DBM writable-dirty invariant.
 *
 * Return: Merged descriptor value to compare-and-exchange into the slot.
 */
static __always_inline ptval_t arm64_pgtable_merge_preserve_ad(ptval_t cur,
							       ptval_t val)
{
	if (cur & PTE_VALID) {
		if (cur & PTE_AF)
			val |= PTE_AF;
		if ((cur & (PTE_WRITE | PTE_RDONLY)) == PTE_WRITE) {
			val |= PTE_DIRTY;
			if ((val & (PTE_VALID | PTE_WRITE)) ==
			    (PTE_VALID | PTE_WRITE))
				val &= ~PTE_RDONLY;
		}
	}
	return val;
}

/**
 * arm64_pgtable_merge_preserve_a() - Merge concurrent hardware AF updates.
 * @cur: Current descriptor value read atomically from the page-table slot.
 * @val: Target descriptor value prepared from an earlier read of the slot.
 *
 * Implements the arm64 accessed-only preservation rule for
 * %ARM64_PGTABLE_BATCH_WRITE_PRESERVE_A: if @cur is valid and hardware set
 * %PTE_AF since the caller prepared @val, carry %PTE_AF into the returned
 * descriptor without re-introducing dirtiness on an explicit clean.
 *
 * Return: Merged descriptor value to compare-and-exchange into the slot.
 */
static __always_inline ptval_t arm64_pgtable_merge_preserve_a(ptval_t cur,
							      ptval_t val)
{
	if ((cur & (PTE_VALID | PTE_AF)) == (PTE_VALID | PTE_AF))
		val |= PTE_AF;
	return val;
}

/**
 * arm64_pgtable_wrprotect_val() - Compute write-protected descriptor value.
 * @cur: Current descriptor value read atomically from the page-table slot.
 *
 * Implements the arm64 write-protection rule for
 * %ARM64_PGTABLE_BATCH_WRPROTECT and @wrprotect_range: transfers hardware
 * dirty state (%PTE_WRITE && !%PTE_RDONLY) into software %PTE_DIRTY before
 * clearing %PTE_WRITE and setting %PTE_RDONLY.
 *
 * Return: Write-protected descriptor value to compare-and-exchange into the
 * slot.
 */
static __always_inline ptval_t arm64_pgtable_wrprotect_val(ptval_t cur)
{
	if ((cur & (PTE_WRITE | PTE_RDONLY)) == PTE_WRITE)
		cur |= PTE_DIRTY;
	cur &= ~PTE_WRITE;
	cur |= PTE_RDONLY;
	return cur;
}

/**
 * arm64_pgtable_flush_batch() - Flush any pending per-CPU deferred updates.
 */
static __always_inline void arm64_pgtable_flush_batch(void)
{
	if (static_branch_unlikely(&arm64_pgtable_write_batch_key) &&
	    unlikely(raw_cpu_read(arm64_pgtable_batch_nr) && in_task()))
		__arm64_pgtable_flush_batch();
}

/**
 * arm64_pgtable_flush_if_queued() - Flush deferred updates if a range overlaps.
 * @slot: Start of descriptor range about to be read or atomically updated.
 * @nr: Number of consecutive descriptors starting at @slot.
 */
static __always_inline void arm64_pgtable_flush_if_queued(const ptval_t *slot,
							  unsigned int nr)
{
	if (static_branch_unlikely(&arm64_pgtable_write_batch_key) &&
	    unlikely(raw_cpu_read(arm64_pgtable_batch_nr) && in_task()))
		__arm64_pgtable_flush_if_queued(slot, nr);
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
 * arm64_pgtable_ro_tables() - Check whether page-table pages are read-only
 * under the active backend.
 *
 * Return: %true if an active backend declared %ARM64_PGTABLE_RO_TABLES.
 */
static __always_inline bool arm64_pgtable_ro_tables(void)
{
	return static_branch_unlikely(&arm64_pgtable_ro_tables_key);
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
 * @flags: Bitmask of ARM64_PGTABLE_ALLOC_* lifecycle flags.
 */
static __always_inline void arm64_pgtable_page_alloc(phys_addr_t pa,
						     unsigned int order,
						     int level,
						     unsigned int flags)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		__arm64_pgtable_page_alloc(pa, order, level, flags);
}

/**
 * arm64_pgtable_page_free() - Notify backend that pages cease to be a table.
 * @pa: Physical address of the first page in the allocation.
 * @order: Allocation order (2^@order host pages).
 * @flags: Bitmask of ARM64_PGTABLE_ALLOC_* lifecycle flags.
 */
static __always_inline void arm64_pgtable_page_free(phys_addr_t pa,
						    unsigned int order,
						    unsigned int flags)
{
	if (static_branch_unlikely(&arm64_pgtable_write_hooks_key))
		__arm64_pgtable_page_free(pa, order, flags);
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

static __always_inline bool arm64_pgtable_write_batch_enabled(void)
{
	return false;
}

static __always_inline bool arm64_pgtable_clear_batch_enabled(void)
{
	return false;
}

static __always_inline bool arm64_pgtable_table_cache_enabled(void)
{
	return false;
}

static __always_inline struct ptdesc *
arm64_pgtable_cache_alloc(struct mm_struct *mm,
			  enum arm64_pgtable_cache_kind kind)
{
	return NULL;
}

static __always_inline bool
arm64_pgtable_cache_free_ptdesc(struct ptdesc *ptdesc,
				enum arm64_pgtable_cache_kind kind)
{
	return false;
}

static __always_inline void
arm64_pgtable_cache_read_stats(struct arm64_pgtable_cache_stats *out)
{
	if (out)
		*out = (struct arm64_pgtable_cache_stats){};
}

static __always_inline void __arm64_pgtable_clear_batch(ptval_t *slot,
							ptval_t *old_vals,
							unsigned int nr,
							int level)
{
}

static __always_inline void __arm64_pgtable_flush_batch(void)
{
}

static __always_inline void __arm64_pgtable_flush_if_queued(const ptval_t *slot,
							    unsigned int nr)
{
}

static __always_inline void arm64_pgtable_flush_batch(void)
{
}

static __always_inline void arm64_pgtable_flush_if_queued(const ptval_t *slot,
							  unsigned int nr)
{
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

static __always_inline bool arm64_pgtable_ro_tables(void)
{
	return false;
}

static __always_inline void
arm64_pgtable_write_hooks_unregister(const struct arm64_pgtable_write_ops *ops)
{
}

static __always_inline void arm64_pgtable_apply_early_overrides(void)
{
}

static __always_inline int arm64_pgtable_register_late_init(void (*fn)(void))
{
	return -EOPNOTSUPP;
}

static __always_inline void arm64_pgtable_late_init(void)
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
					 unsigned int nr, int level,
					 enum arm64_pgtable_batch_op op)
{
}

static __always_inline void arm64_pgtable_page_alloc(phys_addr_t pa,
						     unsigned int order,
						     int level,
						     unsigned int flags)
{
}

static __always_inline void arm64_pgtable_page_free(phys_addr_t pa,
						    unsigned int order,
						    unsigned int flags)
{
}

static __always_inline void arm64_pgtable_page_free_if_marked(phys_addr_t pa,
							      unsigned int order)
{
}

static __always_inline bool arm64_pgtable_devmem_allowed(phys_addr_t pa)
{
	return true;
}

static __always_inline bool arm64_pgtable_user_pfn_allowed(phys_addr_t pa)
{
	return true;
}

#endif /* CONFIG_ARM64_PGTABLE_WRITE_HOOKS */

#ifdef CONFIG_ARM64_PGTABLE_WRITE_AUDIT
void arm64_pgtable_audit_request(void);
void arm64_pgtable_audit_request_selftest(void);
#endif

#endif /* !__ASSEMBLER__ */

#endif /* __ASM_PGTABLE_HOOKS_H */
