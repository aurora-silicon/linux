// SPDX-License-Identifier: GPL-2.0-only
/*
 * Arm64 page-table write mediation hook dispatch.
 */

#include <linux/align.h>
#include <linux/atomic.h>
#include <linux/cache.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/minmax.h>
#include <linux/pgtable.h>
#include <linux/vmalloc.h>

#include <asm/cpufeature.h>
#include <asm/pgtable-hooks.h>

DEFINE_STATIC_KEY_FALSE(arm64_pgtable_write_hooks_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_write_hooks_key);
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_no_table_attrs_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_no_table_attrs_key);
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_no_cont_bit_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_no_cont_bit_key);
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_no_pud_block_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_no_pud_block_key);
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_no_pmd_block_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_no_pmd_block_key);
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_page_sized_pgd_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_page_sized_pgd_key);

static const struct arm64_pgtable_write_ops *pgtable_write_ops __read_mostly;
static unsigned long pgtable_restrictions __read_mostly;

static struct vm_struct pgtable_reserved_vm;
static size_t pgtable_reserved_req_size __initdata;
static size_t pgtable_reserved_req_align __initdata;
static bool pgtable_reserved_va_done __ro_after_init;

/**
 * arm64_pgtable_request_reserved_va() - Request a dedicated early VA window.
 * @size: Minimum window size in bytes (rounded up to a multiple of %PMD_SIZE).
 * @align: Minimum alignment in bytes (rounded up to a power of two >= %PMD_SIZE).
 *
 * Records a request for a permanently reserved kernel virtual address range
 * that owns complete level-3 page table(s), fulfilled before vmalloc_init()
 * via vm_area_register_early(). Intended for backends that freeze the page
 * tables mapping their own image so no unrelated vmalloc or ioremap allocation
 * ever shares those level-3 tables.
 *
 * Return: 0 on success, -EINVAL if @size is zero or overflows %PMD_SIZE
 * alignment, or -EBUSY if a reservation was already requested or finalized.
 */
int __init arm64_pgtable_request_reserved_va(size_t size, size_t align)
{
	size_t aligned_size, aligned_align;

	if (pgtable_reserved_va_done || pgtable_reserved_req_size)
		return -EBUSY;

	if (!size)
		return -EINVAL;

	aligned_size = ALIGN(size, PMD_SIZE);
	if (!aligned_size)
		return -EINVAL;

	if (align <= PMD_SIZE) {
		aligned_align = PMD_SIZE;
	} else {
		aligned_align = roundup_pow_of_two(align);
		if (!aligned_align)
			return -EINVAL;
	}

	pgtable_reserved_req_size = aligned_size;
	pgtable_reserved_req_align = aligned_align;
	return 0;
}

/**
 * arm64_pgtable_reserve_early_va() - Fulfill any requested backend VA window.
 *
 * Called from arch_mm_preinit() after kasan_init() and declare_kernel_vmas()
 * and before vmalloc_init().
 */
void __init arm64_pgtable_reserve_early_va(void)
{
	pgtable_reserved_va_done = true;

	if (!pgtable_reserved_req_size)
		return;

	pgtable_reserved_vm.size = pgtable_reserved_req_size;
	pgtable_reserved_vm.flags = VM_IOREMAP | VM_NO_GUARD;
	pgtable_reserved_vm.caller = __builtin_return_address(0);
	vm_area_register_early(&pgtable_reserved_vm, pgtable_reserved_req_align);
}

/**
 * arm64_pgtable_reserved_va() - Retrieve the early-reserved backend VA window.
 * @size: Optional output pointer receiving the reserved window size in bytes.
 *
 * Return: Base virtual address of the reserved window, or 0 if none was
 * reserved.
 */
unsigned long arm64_pgtable_reserved_va(size_t *size)
{
	if (!pgtable_reserved_vm.addr) {
		if (size)
			*size = 0;
		return 0;
	}

	if (size)
		*size = pgtable_reserved_vm.size;
	return (unsigned long)pgtable_reserved_vm.addr;
}

/**
 * arm64_pgtable_write_hooks_restrict() - Declare page-table format restrictions.
 * @flags: Bitmask of ARM64_PGTABLE_NO_* restriction flags.
 *
 * Enables the static keys corresponding to @flags so arm64 page-table builders
 * omit disallowed table attributes, contiguous hints, or block sizes. Safe to
 * call once jump_label_init() has run (including from early_param() before
 * paging_init()). Restrictions are monotonic for the life of the boot.
 *
 * Return: 0 on success, or -EINVAL if @flags contains unknown bits.
 */
int arm64_pgtable_write_hooks_restrict(unsigned long flags)
{
	if (flags & ~ARM64_PGTABLE_RESTRICT_MASK)
		return -EINVAL;

	if (!flags)
		return 0;

	WRITE_ONCE(pgtable_restrictions, READ_ONCE(pgtable_restrictions) | flags);

	if (flags & ARM64_PGTABLE_NO_TABLE_ATTRS)
		static_branch_enable(&arm64_pgtable_no_table_attrs_key);
	if (flags & ARM64_PGTABLE_NO_CONT_BIT)
		static_branch_enable(&arm64_pgtable_no_cont_bit_key);
	if (flags & ARM64_PGTABLE_NO_PUD_BLOCK)
		static_branch_enable(&arm64_pgtable_no_pud_block_key);
	if (flags & ARM64_PGTABLE_NO_PMD_BLOCK)
		static_branch_enable(&arm64_pgtable_no_pmd_block_key);
	if (flags & ARM64_PGTABLE_PAGE_SIZED_PGD)
		static_branch_enable(&arm64_pgtable_page_sized_pgd_key);

	return 0;
}

/**
 * arm64_pgtable_apply_early_overrides() - Propagate PI feature overrides.
 *
 * Mirrors early arm64_sw_feature_override flags set from /chosen/bootargs or
 * platform FDT checks into the runtime restriction static keys before
 * paging_init() builds the linear map.
 */
void __init arm64_pgtable_apply_early_overrides(void)
{
	unsigned long flags = 0;

	if (arm64_test_sw_feature_override(ARM64_SW_FEATURE_OVERRIDE_NO_TABLE_ATTRS))
		flags |= ARM64_PGTABLE_NO_TABLE_ATTRS;
	if (arm64_test_sw_feature_override(ARM64_SW_FEATURE_OVERRIDE_NO_CONT_PTE))
		flags |= ARM64_PGTABLE_NO_CONT_BIT;

	arm64_pgtable_write_hooks_restrict(flags);
}

static int __init early_pgtable_restrict_flag(char *arg, unsigned long flag)
{
	bool enable = true;

	if (arg && kstrtobool(arg, &enable))
		return -EINVAL;
	if (enable)
		arm64_pgtable_write_hooks_restrict(flag);
	return 0;
}

static int __init early_no_table_attrs(char *arg)
{
	return early_pgtable_restrict_flag(arg, ARM64_PGTABLE_NO_TABLE_ATTRS);
}
early_param("arm64.no_table_attrs", early_no_table_attrs);

static int __init early_no_cont_pte(char *arg)
{
	return early_pgtable_restrict_flag(arg, ARM64_PGTABLE_NO_CONT_BIT);
}
early_param("arm64.no_cont_pte", early_no_cont_pte);

static int __init early_no_pud_block(char *arg)
{
	return early_pgtable_restrict_flag(arg, ARM64_PGTABLE_NO_PUD_BLOCK);
}
early_param("arm64.no_pud_block", early_no_pud_block);

static int __init early_no_pmd_block(char *arg)
{
	return early_pgtable_restrict_flag(arg, ARM64_PGTABLE_NO_PMD_BLOCK);
}
early_param("arm64.no_pmd_block", early_no_pmd_block);

static int __init early_page_sized_pgd(char *arg)
{
	return early_pgtable_restrict_flag(arg, ARM64_PGTABLE_PAGE_SIZED_PGD);
}
early_param("arm64.page_sized_pgd", early_page_sized_pgd);

static int __init early_pgtable_reserve_va(char *arg)
{
	bool enable = true;

	if (arg && kstrtobool(arg, &enable))
		return -EINVAL;
	if (enable)
		arm64_pgtable_request_reserved_va(PMD_SIZE, PMD_SIZE);
	return 0;
}
early_param("arm64.pgtable_reserve_va", early_pgtable_reserve_va);

/**
 * arm64_pgtable_write_hooks_restrictions() - Return active restriction flags.
 *
 * Return: Bitmask of ARM64_PGTABLE_NO_* restrictions currently active.
 */
unsigned long arm64_pgtable_write_hooks_restrictions(void)
{
	return READ_ONCE(pgtable_restrictions);
}

/**
 * arm64_pgtable_write_hooks_register() - Register and enable a page-table backend.
 * @ops: Backend callback table; must provide @write_entry, @xchg_entry, and
 *       @cmpxchg_entry.
 *
 * Registers @ops as the sole active page-table mediation backend and enables
 * the static key so subsequent page-table updates and lifecycle transitions
 * dispatch to @ops. Must be called after jump_label_init() in sleepable
 * context.
 *
 * Return: 0 on success, -EINVAL if required callbacks are missing, or -EBUSY
 * if a backend is already registered.
 */
int arm64_pgtable_write_hooks_register(const struct arm64_pgtable_write_ops *ops)
{
	if (!ops || !ops->write_entry || !ops->xchg_entry ||
	    !ops->cmpxchg_entry ||
	    (ops->restrictions & ~ARM64_PGTABLE_RESTRICT_MASK))
		return -EINVAL;

	if (cmpxchg(&pgtable_write_ops, NULL, ops))
		return -EBUSY;

	arm64_pgtable_write_hooks_restrict(ops->restrictions);
	static_branch_enable(&arm64_pgtable_write_hooks_key);
	return 0;
}

void __arm64_pgtable_write(ptval_t *slot, ptval_t val, int level)
{
	pgtable_write_ops->write_entry(slot, val, level, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_write);

ptval_t __arm64_pgtable_xchg(ptval_t *slot, ptval_t val, int level)
{
	return pgtable_write_ops->xchg_entry(slot, val, level, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_xchg);

ptval_t __arm64_pgtable_cmpxchg(ptval_t *slot, ptval_t old, ptval_t new,
				int level)
{
	return pgtable_write_ops->cmpxchg_entry(slot, old, new, level,
						_RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_cmpxchg);

static inline ptval_t pgtable_advance_val(ptval_t val, u64 step)
{
	if (!step)
		return val;
	if (IS_ENABLED(CONFIG_ARM64_PA_BITS_52) &&
	    IS_ALIGNED(step, PAGE_SIZE))
		return pte_val(pte_advance_pfn(__pte(val), step >> PAGE_SHIFT));
	return val + step;
}

static void pgtable_write_range_fallback(ptval_t *slot, ptval_t val, u64 step,
					 unsigned int nr, int level,
					 unsigned long caller)
{
	unsigned int i;

	for (i = 0; i < nr; i++) {
		pgtable_write_ops->write_entry(slot + i, val, level, caller);
		val = pgtable_advance_val(val, step);
	}
}

static ptval_t pgtable_clear_range_fallback(ptval_t *slot, unsigned int nr,
					    int level, unsigned long caller)
{
	pte_t first, tmp;
	bool present;
	unsigned int i;

	first = __pte(pgtable_write_ops->xchg_entry(slot, 0, level, caller));
	present = pte_present(first);
	for (i = 1; i < nr; i++) {
		tmp = __pte(pgtable_write_ops->xchg_entry(slot + i, 0, level,
							  caller));
		if (present) {
			if (pte_dirty(tmp))
				first = pte_mkdirty(first);
			if (pte_young(tmp))
				first = pte_mkyoung(first);
		}
	}
	return pte_val(first);
}

void __arm64_pgtable_write_range(ptval_t *slot, ptval_t val, u64 step,
				 unsigned int nr, int level)
{
	if (pgtable_write_ops->write_range) {
		pgtable_write_ops->write_range(slot, val, step, nr, level,
					       _RET_IP_);
		return;
	}
	pgtable_write_range_fallback(slot, val, step, nr, level, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_write_range);

ptval_t __arm64_pgtable_clear_range(ptval_t *slot, unsigned int nr, int level)
{
	if (pgtable_write_ops->clear_range)
		return pgtable_write_ops->clear_range(slot, nr, level,
						      _RET_IP_);
	return pgtable_clear_range_fallback(slot, nr, level, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_clear_range);

void __arm64_pgtable_wrprotect_range(ptval_t *slot, unsigned int nr, int level)
{
	unsigned int i;

	if (pgtable_write_ops->wrprotect_range) {
		pgtable_write_ops->wrprotect_range(slot, nr, level, _RET_IP_);
		return;
	}

	for (i = 0; i < nr; i++) {
		pte_t pte = __pte(READ_ONCE(slot[i]));
		pte_t old_pte;

		do {
			old_pte = pte;
			pte = pte_wrprotect(pte);
			pte_val(pte) = pgtable_write_ops->cmpxchg_entry(slot + i,
									pte_val(old_pte),
									pte_val(pte),
									level,
									_RET_IP_);
		} while (pte_val(pte) != pte_val(old_pte));
	}
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_wrprotect_range);

ptval_t __arm64_pgtable_modify_prot_start_range(ptval_t *slot, unsigned int nr,
						int level)
{
	if (pgtable_write_ops->modify_prot_start_range)
		return pgtable_write_ops->modify_prot_start_range(slot, nr,
								  level,
								  _RET_IP_);
	if (pgtable_write_ops->clear_range)
		return pgtable_write_ops->clear_range(slot, nr, level,
						      _RET_IP_);
	return pgtable_clear_range_fallback(slot, nr, level, _RET_IP_);
}

void __arm64_pgtable_modify_prot_commit_range(ptval_t *slot, ptval_t val,
					      u64 step, unsigned int nr,
					      int level)
{
	if (pgtable_write_ops->modify_prot_commit_range) {
		pgtable_write_ops->modify_prot_commit_range(slot, val, step,
							    nr, level,
							    _RET_IP_);
		return;
	}
	if (pgtable_write_ops->write_range) {
		pgtable_write_ops->write_range(slot, val, step, nr, level,
					       _RET_IP_);
		return;
	}
	pgtable_write_range_fallback(slot, val, step, nr, level, _RET_IP_);
}

void __arm64_pgtable_page_alloc(phys_addr_t pa, unsigned int order, int level)
{
	if (pgtable_write_ops->table_alloc)
		pgtable_write_ops->table_alloc(pa, order, level, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_page_alloc);

void __arm64_pgtable_page_free(phys_addr_t pa, unsigned int order)
{
	if (pgtable_write_ops->table_free)
		pgtable_write_ops->table_free(pa, order, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_page_free);

void __arm64_pgtable_page_free_if_marked(phys_addr_t pa, unsigned int order)
{
	if (pgtable_write_ops->table_free_if_marked)
		pgtable_write_ops->table_free_if_marked(pa, order, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_page_free_if_marked);
