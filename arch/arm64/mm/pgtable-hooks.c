// SPDX-License-Identifier: GPL-2.0-only
/*
 * Arm64 page-table write mediation hook dispatch.
 */

#include <linux/align.h>
#include <linux/atomic.h>
#include <linux/cache.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/pgtable.h>

#include <asm/pgtable-hooks.h>

DEFINE_STATIC_KEY_FALSE(arm64_pgtable_write_hooks_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_write_hooks_key);

static const struct arm64_pgtable_write_ops *pgtable_write_ops __read_mostly;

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
	    !ops->cmpxchg_entry)
		return -EINVAL;

	if (cmpxchg(&pgtable_write_ops, NULL, ops))
		return -EBUSY;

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
