// SPDX-License-Identifier: GPL-2.0-only
/*
 * Arm64 page-table write mediation hook dispatch.
 */

#include <linux/align.h>
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cache.h>
#include <linux/cpuhotplug.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/hash.h>
#include <linux/init.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/list.h>
#include <linux/log2.h>
#include <linux/memcontrol.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/mmdebug.h>
#include <linux/percpu.h>
#include <linux/pgtable.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/shrinker.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include <asm/cpufeature.h>
#include <asm/pgalloc.h>
#include <asm/pgtable-hooks.h>

DEFINE_STATIC_KEY_FALSE(arm64_pgtable_write_hooks_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_write_hooks_key);
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_write_batch_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_write_batch_key);
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_clear_batch_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_clear_batch_key);
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_table_cache_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_table_cache_key);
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
DEFINE_STATIC_KEY_FALSE(arm64_pgtable_ro_tables_key);
EXPORT_SYMBOL_GPL(arm64_pgtable_ro_tables_key);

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

static void (*pgtable_late_init_fn)(void) __ro_after_init;

int __init arm64_pgtable_register_late_init(void (*fn)(void))
{
	if (!fn)
		return -EINVAL;
	if (pgtable_late_init_fn)
		return -EBUSY;
	pgtable_late_init_fn = fn;
	return 0;
}

void arm64_pgtable_late_init(void)
{
	void (*fn)(void) = pgtable_late_init_fn;

	if (fn)
		fn();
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
	if (arm64_test_sw_feature_override(ARM64_SW_FEATURE_OVERRIDE_NO_PMD_BLOCK))
		flags |= ARM64_PGTABLE_NO_PMD_BLOCK;
	if (arm64_test_sw_feature_override(ARM64_SW_FEATURE_OVERRIDE_NO_PUD_BLOCK))
		flags |= ARM64_PGTABLE_NO_PUD_BLOCK;
	if (arm64_test_sw_feature_override(ARM64_SW_FEATURE_OVERRIDE_PAGE_SIZED_PGD))
		flags |= ARM64_PGTABLE_PAGE_SIZED_PGD;

	arm64_pgtable_write_hooks_restrict(flags);

	if (arm64_test_sw_feature_override(ARM64_SW_FEATURE_OVERRIDE_RESERVE_VA))
		arm64_pgtable_request_reserved_va(PMD_SIZE, PMD_SIZE);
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
static void pgtable_cache_init_percpu(void);
static void pgtable_cache_drain_all(void);

int arm64_pgtable_write_hooks_register(const struct arm64_pgtable_write_ops *ops)
{
	if (!ops || !ops->write_entry || !ops->xchg_entry ||
	    !ops->cmpxchg_entry ||
	    (ops->use_table_cache && (!ops->table_alloc || !ops->table_free)) ||
	    (ops->restrictions & ~ARM64_PGTABLE_RESTRICT_MASK))
		return -EINVAL;

	if (cmpxchg(&pgtable_write_ops, NULL, ops))
		return -EBUSY;

	arm64_pgtable_write_hooks_restrict(ops->restrictions);
	static_branch_enable(&arm64_pgtable_write_hooks_key);
	if (ops->restrictions & ARM64_PGTABLE_RO_TABLES)
		static_branch_enable(&arm64_pgtable_ro_tables_key);
	if (ops->write_batch)
		static_branch_enable(&arm64_pgtable_write_batch_key);
	if (ops->clear_batch)
		static_branch_enable(&arm64_pgtable_clear_batch_key);
	if (ops->use_table_cache) {
		pgtable_cache_init_percpu();
		static_branch_enable(&arm64_pgtable_table_cache_key);
	}
	return 0;
}

#define PGTABLE_BATCH_MAX_SPANS		4
#define PGTABLE_BATCH_HASH_BITS		8
#define PGTABLE_BATCH_HASH_WORDS	(BIT(PGTABLE_BATCH_HASH_BITS) / BITS_PER_LONG)

struct pgtable_batch_span {
	unsigned long page;
	unsigned long lo;
	unsigned long hi;
};

struct pgtable_batch_queue {
	unsigned int nr;
	unsigned int nr_spans;
	bool flushing;
	struct pgtable_batch_span spans[PGTABLE_BATCH_MAX_SPANS];
	unsigned long slot_bits[PGTABLE_BATCH_HASH_WORDS];
	struct arm64_pgtable_batch_entry entries[ARM64_PGTABLE_BATCH_MAX];
};

DEFINE_PER_CPU(unsigned int, arm64_pgtable_batch_nr);
EXPORT_PER_CPU_SYMBOL_GPL(arm64_pgtable_batch_nr);
static DEFINE_PER_CPU(struct pgtable_batch_queue, pgtable_batch_q);

static inline ptval_t pgtable_advance_val(ptval_t val, u64 step)
{
	if (!step)
		return val;
	if (IS_ENABLED(CONFIG_ARM64_PA_BITS_52) &&
	    IS_ALIGNED(step, PAGE_SIZE))
		return pte_val(pte_advance_pfn(__pte(val), step >> PAGE_SHIFT));
	return val + step;
}

static inline unsigned int pgtable_batch_slot_bit(unsigned long addr)
{
	return hash_64(addr >> 3, PGTABLE_BATCH_HASH_BITS);
}

static inline void pgtable_batch_reset_locked(struct pgtable_batch_queue *q)
{
	q->nr = 0;
	q->nr_spans = 0;
	memset(q->slot_bits, 0, sizeof(q->slot_bits));
	this_cpu_write(arm64_pgtable_batch_nr, 0);
}

static void pgtable_batch_flush_locked(struct pgtable_batch_queue *q,
				       unsigned long caller)
{
	unsigned int nr = q->nr;

	if (!nr || unlikely(q->flushing))
		return;

	q->flushing = true;
	pgtable_write_ops->write_batch(q->entries, nr, caller);
	pgtable_batch_reset_locked(q);
	q->flushing = false;
}

static void pgtable_batch_flush_cpu(void *unused)
{
	struct pgtable_batch_queue *q = this_cpu_ptr(&pgtable_batch_q);

	if (q->nr)
		pgtable_batch_flush_locked(q, _RET_IP_);
}

/**
 * arm64_pgtable_write_hooks_unregister() - Unregister the active backend.
 * @ops: Backend callback table previously passed to
 *       arm64_pgtable_write_hooks_register().
 *
 * Disables the write-hook and batching static keys, drains any queued per-CPU
 * batch entries, waits for in-flight callers to finish, and clears the backend
 * pointer so subsequent page-table updates and fixmap helpers return to direct
 * unmediated operation. Early format restrictions remain unchanged.
 */
void arm64_pgtable_write_hooks_unregister(const struct arm64_pgtable_write_ops *ops)
{
	if (!ops || READ_ONCE(pgtable_write_ops) != ops)
		return;

	if (ops->use_table_cache) {
		static_branch_disable(&arm64_pgtable_table_cache_key);
		pgtable_cache_drain_all();
	}
	if (ops->clear_batch)
		static_branch_disable(&arm64_pgtable_clear_batch_key);
	if (ops->write_batch) {
		static_branch_disable(&arm64_pgtable_write_batch_key);
		on_each_cpu(pgtable_batch_flush_cpu, NULL, 1);
	}
	if (ops->restrictions & ARM64_PGTABLE_RO_TABLES)
		static_branch_disable(&arm64_pgtable_ro_tables_key);
	static_branch_disable(&arm64_pgtable_write_hooks_key);

	synchronize_rcu();
	kick_all_cpus_sync();
	cmpxchg(&pgtable_write_ops, ops, NULL);
}

static int pgtable_batch_find_span(const struct pgtable_batch_queue *q,
				   unsigned long page)
{
	unsigned int i;

	for (i = 0; i < q->nr_spans; i++) {
		if (q->spans[i].page == page)
			return i;
	}
	return -1;
}

static void pgtable_batch_record_page_span(struct pgtable_batch_queue *q,
					   unsigned long lo, unsigned long hi)
{
	unsigned long page = lo & PAGE_MASK;
	int idx = pgtable_batch_find_span(q, page);

	if (idx >= 0) {
		if (lo < q->spans[idx].lo)
			q->spans[idx].lo = lo;
		if (hi > q->spans[idx].hi)
			q->spans[idx].hi = hi;
		return;
	}

	idx = q->nr_spans++;
	q->spans[idx].page = page;
	q->spans[idx].lo = lo;
	q->spans[idx].hi = hi;
}

static bool pgtable_batch_may_contain(const struct pgtable_batch_queue *q,
				      unsigned long start, unsigned long end,
				      unsigned int nr)
{
	bool span_hit = false;
	unsigned int i;

	for (i = 0; i < q->nr_spans; i++) {
		if (end >= q->spans[i].lo && start <= q->spans[i].hi) {
			span_hit = true;
			break;
		}
	}
	if (!span_hit)
		return false;

	if (nr == 1 && !test_bit(pgtable_batch_slot_bit(start), q->slot_bits))
		return false;

	return true;
}

static inline bool pgtable_batch_can_queue(void)
{
	if (!arm64_pgtable_write_batch_enabled() ||
	    !in_task() || !is_lazy_mmu_mode_active())
		return false;
	/*
	 * Refuse to enqueue under PF_MEMALLOC (direct reclaim / compaction).
	 * Shrinkers can legitimately enter a lazy section while unmapping a
	 * pfn-mapped object, so fall back silently without warning.
	 */
	if (unlikely(current->flags & PF_MEMALLOC))
		return false;
	return true;
}

static void pgtable_batch_flush_now(unsigned long caller)
{
	struct pgtable_batch_queue *q;

	if (unlikely(!in_task()))
		return;

	preempt_disable();
	q = this_cpu_ptr(&pgtable_batch_q);
	if (unlikely(q->nr))
		pgtable_batch_flush_locked(q, caller);
	preempt_enable();
}

static void pgtable_batch_flush_if_queued_at(const ptval_t *slot,
					     unsigned int nr,
					     unsigned long caller)
{
	struct pgtable_batch_queue *q;
	unsigned long start, end;
	unsigned int i;

	if (unlikely(!in_task() || !nr))
		return;

	preempt_disable();
	q = this_cpu_ptr(&pgtable_batch_q);
	if (likely(!q->nr) || unlikely(q->flushing))
		goto out;

	start = (unsigned long)slot;
	end = start + (unsigned long)(nr - 1) * sizeof(*slot);
	if (!pgtable_batch_may_contain(q, start, end, nr))
		goto out;

	for (i = 0; i < q->nr; i++) {
		unsigned long e = (unsigned long)q->entries[i].slot;

		if (e >= start && e <= end) {
			pgtable_batch_flush_locked(q, caller);
			break;
		}
	}
out:
	preempt_enable();
}

static bool pgtable_batch_enqueue(ptval_t *slot, ptval_t val, u64 step,
				  unsigned int nr, int level, u8 op,
				  unsigned long caller)
{
	unsigned long lo = (unsigned long)slot;
	unsigned long hi = (unsigned long)(slot + nr - 1);
	unsigned long lo_page = lo & PAGE_MASK;
	unsigned long hi_page = hi & PAGE_MASK;
	struct pgtable_batch_queue *q;
	unsigned int need_spans;
	unsigned int i;

	preempt_disable();
	q = this_cpu_ptr(&pgtable_batch_q);
	if (unlikely(q->flushing)) {
		preempt_enable();
		return false;
	}

	if (q->nr + nr > ARM64_PGTABLE_BATCH_MAX)
		pgtable_batch_flush_locked(q, caller);

	need_spans = (pgtable_batch_find_span(q, lo_page) < 0) ? 1 : 0;
	if (hi_page != lo_page && pgtable_batch_find_span(q, hi_page) < 0)
		need_spans++;
	if (q->nr_spans + need_spans > PGTABLE_BATCH_MAX_SPANS)
		pgtable_batch_flush_locked(q, caller);

	for (i = 0; i < nr; i++) {
		struct arm64_pgtable_batch_entry *e = &q->entries[q->nr++];
		ptval_t *s = slot + i;

		e->slot = s;
		e->val = val;
		e->level = level;
		e->op = op;
		__set_bit(pgtable_batch_slot_bit((unsigned long)s),
			  q->slot_bits);
		if (i + 1 < nr)
			val = pgtable_advance_val(val, step);
	}
	this_cpu_write(arm64_pgtable_batch_nr, q->nr);

	if (lo_page == hi_page) {
		pgtable_batch_record_page_span(q, lo, hi);
	} else {
		pgtable_batch_record_page_span(q, lo,
					       (lo_page + PAGE_SIZE) - sizeof(*slot));
		pgtable_batch_record_page_span(q, hi_page, hi);
	}

	if (q->nr == ARM64_PGTABLE_BATCH_MAX)
		pgtable_batch_flush_locked(q, caller);

	preempt_enable();
	return true;
}

static void pgtable_batch_submit_sync(ptval_t *slot, ptval_t val, u64 step,
				      unsigned int nr, int level, u8 op,
				      unsigned long caller)
{
	unsigned int i;

	if (in_task()) {
		struct pgtable_batch_queue *q;

		preempt_disable();
		q = this_cpu_ptr(&pgtable_batch_q);
		if (!unlikely(q->flushing)) {
			if (q->nr)
				pgtable_batch_flush_locked(q, caller);
			while (nr) {
				unsigned int chunk = min_t(unsigned int, nr,
							   ARM64_PGTABLE_BATCH_MAX);

				for (i = 0; i < chunk; i++) {
					struct arm64_pgtable_batch_entry *e =
						&q->entries[i];

					e->slot = slot + i;
					e->val = val;
					e->level = level;
					e->op = op;
					if (i + 1 < chunk || nr > chunk)
						val = pgtable_advance_val(val,
									  step);
				}
				q->nr = chunk;
				this_cpu_write(arm64_pgtable_batch_nr, chunk);
				pgtable_batch_flush_locked(q, caller);
				slot += chunk;
				nr -= chunk;
			}
			preempt_enable();
			return;
		}
		preempt_enable();
	}

	for (i = 0; i < nr; i++) {
		struct arm64_pgtable_batch_entry e = {
			.slot = slot + i,
			.val = val,
			.level = level,
			.op = op,
		};

		pgtable_write_ops->write_batch(&e, 1, caller);
		if (i + 1 < nr)
			val = pgtable_advance_val(val, step);
	}
}

void __arm64_pgtable_flush_batch(void)
{
	pgtable_batch_flush_now(_RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_flush_batch);

void __arm64_pgtable_flush_if_queued(const ptval_t *slot, unsigned int nr)
{
	pgtable_batch_flush_if_queued_at(slot, nr, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_flush_if_queued);

void __arm64_pgtable_write(ptval_t *slot, ptval_t val, int level)
{
	if (level == ARM64_PGTABLE_LEVEL_L3 && pgtable_batch_can_queue() &&
	    pgtable_batch_enqueue(slot, val, 0, 1, level,
				  ARM64_PGTABLE_BATCH_WRITE, _RET_IP_))
		return;

	if (arm64_pgtable_write_batch_enabled()) {
		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, 1, _RET_IP_);
	}

	pgtable_write_ops->write_entry(slot, val, level, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_write);

ptval_t __arm64_pgtable_xchg(ptval_t *slot, ptval_t val, int level)
{
	if (arm64_pgtable_write_batch_enabled()) {
		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, 1, _RET_IP_);
	}

	return pgtable_write_ops->xchg_entry(slot, val, level, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_xchg);

ptval_t __arm64_pgtable_cmpxchg(ptval_t *slot, ptval_t old, ptval_t new,
				int level)
{
	if (arm64_pgtable_write_batch_enabled()) {
		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, 1, _RET_IP_);
	}

	return pgtable_write_ops->cmpxchg_entry(slot, old, new, level,
						_RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_cmpxchg);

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
	if (level == ARM64_PGTABLE_LEVEL_L3 && nr &&
	    nr <= ARM64_PGTABLE_BATCH_MAX && pgtable_batch_can_queue() &&
	    pgtable_batch_enqueue(slot, val, step, nr, level,
				  ARM64_PGTABLE_BATCH_WRITE, _RET_IP_))
		return;

	if (arm64_pgtable_write_batch_enabled()) {
		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, nr, _RET_IP_);
	}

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
	if (arm64_pgtable_write_batch_enabled()) {
		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, nr, _RET_IP_);
	}

	if (pgtable_write_ops->clear_range)
		return pgtable_write_ops->clear_range(slot, nr, level,
						      _RET_IP_);
	return pgtable_clear_range_fallback(slot, nr, level, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_clear_range);

void __arm64_pgtable_clear_batch(ptval_t *slot, ptval_t *old_vals,
				 unsigned int nr, int level)
{
	unsigned int i;

	if (unlikely(!nr))
		return;

	if (arm64_pgtable_write_batch_enabled()) {
		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, nr, _RET_IP_);
	}

	if (pgtable_write_ops->clear_batch) {
		while (nr) {
			unsigned int chunk = min_t(unsigned int, nr,
						   ARM64_PGTABLE_BATCH_MAX);

			pgtable_write_ops->clear_batch(slot, old_vals, chunk,
						       level, _RET_IP_);
			slot += chunk;
			old_vals += chunk;
			nr -= chunk;
		}
		return;
	}

	for (i = 0; i < nr; i++)
		old_vals[i] = pgtable_write_ops->xchg_entry(slot + i, 0, level,
							    _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_clear_batch);

void __arm64_pgtable_wrprotect_range(ptval_t *slot, unsigned int nr, int level)
{
	unsigned int i;

	if (level == ARM64_PGTABLE_LEVEL_L3 && nr &&
	    nr <= ARM64_PGTABLE_BATCH_MAX && pgtable_batch_can_queue() &&
	    pgtable_batch_enqueue(slot, 0, 0, nr, level,
				  ARM64_PGTABLE_BATCH_WRPROTECT, _RET_IP_))
		return;

	if (arm64_pgtable_write_batch_enabled()) {
		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, nr, _RET_IP_);
	}

	if (pgtable_write_ops->wrprotect_range) {
		pgtable_write_ops->wrprotect_range(slot, nr, level, _RET_IP_);
		return;
	}

	for (i = 0; i < nr; i++) {
		ptval_t old_val, new_val, cur = READ_ONCE(slot[i]);

		do {
			old_val = cur;
			new_val = arm64_pgtable_wrprotect_val(old_val);
			cur = pgtable_write_ops->cmpxchg_entry(slot + i,
							       old_val, new_val,
							       level, _RET_IP_);
		} while (cur != old_val);
	}
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_wrprotect_range);

ptval_t __arm64_pgtable_modify_prot_start_range(ptval_t *slot, unsigned int nr,
						int level)
{
	if (arm64_pgtable_write_batch_enabled()) {
		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, nr, _RET_IP_);
	}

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
					      int level,
					      enum arm64_pgtable_batch_op op)
{
	if (arm64_pgtable_write_batch_enabled()) {
		if (level == ARM64_PGTABLE_LEVEL_L3 && nr &&
		    nr <= ARM64_PGTABLE_BATCH_MAX &&
		    pgtable_batch_can_queue() &&
		    pgtable_batch_enqueue(slot, val, step, nr, level, op,
					  _RET_IP_))
			return;

		if (op != ARM64_PGTABLE_BATCH_WRITE) {
			pgtable_batch_submit_sync(slot, val, step, nr, level,
						  op, _RET_IP_);
			return;
		}

		if (level < ARM64_PGTABLE_LEVEL_L3)
			pgtable_batch_flush_now(_RET_IP_);
		else
			pgtable_batch_flush_if_queued_at(slot, nr, _RET_IP_);
	}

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

void __arm64_pgtable_page_alloc(phys_addr_t pa, unsigned int order, int level,
				unsigned int flags)
{
	if (pgtable_write_ops->table_alloc)
		pgtable_write_ops->table_alloc(pa, order, level, flags,
					       _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_page_alloc);

void __arm64_pgtable_page_free(phys_addr_t pa, unsigned int order,
			       unsigned int flags)
{
	if (arm64_pgtable_write_batch_enabled())
		pgtable_batch_flush_now(_RET_IP_);
	if (pgtable_write_ops->table_free)
		pgtable_write_ops->table_free(pa, order, flags, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_page_free);

void __arm64_pgtable_page_free_if_marked(phys_addr_t pa, unsigned int order)
{
	if (arm64_pgtable_write_batch_enabled())
		pgtable_batch_flush_now(_RET_IP_);
	if (pgtable_write_ops->table_free_if_marked)
		pgtable_write_ops->table_free_if_marked(pa, order, _RET_IP_);
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_page_free_if_marked);

bool __arm64_pgtable_devmem_allowed(phys_addr_t pa)
{
	const struct arm64_pgtable_write_ops *ops = READ_ONCE(pgtable_write_ops);

	if (ops && ops->devmem_allowed)
		return ops->devmem_allowed(pa);
	return true;
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_devmem_allowed);

bool __arm64_pgtable_user_pfn_allowed(phys_addr_t pa)
{
	const struct arm64_pgtable_write_ops *ops = READ_ONCE(pgtable_write_ops);

	if (ops && ops->user_pfn_allowed)
		return ops->user_pfn_allowed(pa);
	return true;
}

/* --- Per-CPU + shared overflow cache of pre-typed order-0 user page tables --- */

#define ARM64_PTCACHE_MAX_PER_BUCKET	32U
#define ARM64_PTCACHE_BATCH		16U
#define ARM64_PTCACHE_SHARED_MAX	256U

struct pgtable_pcpu_cache {
	raw_spinlock_t lock;
	unsigned int count[ARM64_PTCACHE_NR_KINDS];
	struct list_head lists[ARM64_PTCACHE_NR_KINDS];
};

struct pgtable_shared_bucket {
	raw_spinlock_t lock;
	unsigned int count;
	struct list_head list;
};

static DEFINE_PER_CPU(struct pgtable_pcpu_cache, pgtable_pcpu_cache);
static DEFINE_PER_CPU(struct arm64_pgtable_cache_stats, pgtable_cache_stats);
static struct pgtable_shared_bucket pgtable_shared_buckets[ARM64_PTCACHE_NR_KINDS];

static void pgtable_cache_init_percpu(void)
{
	static bool inited;
	unsigned int cpu, i;

	static_assert(__alignof__(struct ptdesc) >= 8);

	if (inited)
		return;

	for (i = 0; i < ARM64_PTCACHE_NR_KINDS; i++) {
		raw_spin_lock_init(&pgtable_shared_buckets[i].lock);
		INIT_LIST_HEAD(&pgtable_shared_buckets[i].list);
		pgtable_shared_buckets[i].count = 0;
	}

	for_each_possible_cpu(cpu) {
		struct pgtable_pcpu_cache *c =
			per_cpu_ptr(&pgtable_pcpu_cache, cpu);

		raw_spin_lock_init(&c->lock);
		for (i = 0; i < ARM64_PTCACHE_NR_KINDS; i++) {
			INIT_LIST_HEAD(&c->lists[i]);
			c->count[i] = 0;
		}
	}
	inited = true;
}

static void pgtable_cache_release_list(struct list_head *to_free)
{
	struct ptdesc *ptdesc, *tmp;

	list_for_each_entry_safe(ptdesc, tmp, to_free, pt_list) {
		list_del(&ptdesc->pt_list);
		memset(&ptdesc->pt_list, 0, sizeof(ptdesc->pt_list));
		arch_pagetable_dtor(ptdesc);
		pagetable_free(ptdesc);
	}
}

static unsigned long pgtable_cache_drain_shared_limit(unsigned long max_free)
{
	LIST_HEAD(to_free);
	unsigned long flags, freed = 0;
	unsigned int i;

	for (i = 0; i < ARM64_PTCACHE_NR_KINDS && freed < max_free; i++) {
		struct pgtable_shared_bucket *sb = &pgtable_shared_buckets[i];

		raw_spin_lock_irqsave(&sb->lock, flags);
		while (sb->count && freed < max_free) {
			struct ptdesc *ptdesc =
				list_last_entry(&sb->list, struct ptdesc,
						pt_list);

			list_move(&ptdesc->pt_list, &to_free);
			sb->count--;
			freed++;
		}
		raw_spin_unlock_irqrestore(&sb->lock, flags);
	}

	pgtable_cache_release_list(&to_free);
	return freed;
}

static unsigned long pgtable_cache_drain_cpu_limit(unsigned int cpu,
						   unsigned long max_free)
{
	struct pgtable_pcpu_cache *c = per_cpu_ptr(&pgtable_pcpu_cache, cpu);
	LIST_HEAD(to_free);
	unsigned long flags, freed = 0;
	unsigned int i;

	raw_spin_lock_irqsave(&c->lock, flags);
	for (i = 0; i < ARM64_PTCACHE_NR_KINDS && freed < max_free; i++) {
		while (c->count[i] && freed < max_free) {
			struct ptdesc *ptdesc =
				list_last_entry(&c->lists[i], struct ptdesc,
						pt_list);

			list_move(&ptdesc->pt_list, &to_free);
			c->count[i]--;
			freed++;
		}
	}
	raw_spin_unlock_irqrestore(&c->lock, flags);

	pgtable_cache_release_list(&to_free);
	return freed;
}

static void pgtable_cache_drain_all(void)
{
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		pgtable_cache_drain_cpu_limit(cpu, ULONG_MAX);
	pgtable_cache_drain_shared_limit(ULONG_MAX);
}

static struct ptdesc *pgtable_cache_refill_from_shared(unsigned int idx)
{
	struct pgtable_shared_bucket *sb = &pgtable_shared_buckets[idx];
	struct ptdesc *ret = NULL;
	LIST_HEAD(batch);
	unsigned int taken = 0;
	unsigned long flags;

	if (!READ_ONCE(sb->count))
		return NULL;

	raw_spin_lock_irqsave(&sb->lock, flags);
	if (sb->count && arm64_pgtable_table_cache_enabled()) {
		ret = list_first_entry(&sb->list, struct ptdesc, pt_list);
		list_del(&ret->pt_list);
		sb->count--;
		while (sb->count && taken < ARM64_PTCACHE_BATCH - 1) {
			struct ptdesc *pt = list_first_entry(&sb->list,
							     struct ptdesc,
							     pt_list);

			list_move(&pt->pt_list, &batch);
			sb->count--;
			taken++;
		}
	}
	raw_spin_unlock_irqrestore(&sb->lock, flags);

	if (!ret)
		return NULL;

	if (taken) {
		struct pgtable_pcpu_cache *c;

		local_irq_save(flags);
		c = this_cpu_ptr(&pgtable_pcpu_cache);
		raw_spin_lock(&c->lock);
		while (taken && c->count[idx] < ARM64_PTCACHE_MAX_PER_BUCKET &&
		       arm64_pgtable_table_cache_enabled()) {
			struct ptdesc *pt = list_first_entry(&batch,
							     struct ptdesc,
							     pt_list);

			list_move(&pt->pt_list, &c->lists[idx]);
			c->count[idx]++;
			taken--;
		}
		this_cpu_inc(pgtable_cache_stats.shared_refills);
		raw_spin_unlock_irqrestore(&c->lock, flags);

		/* Return any leftovers to the shared pool or release if disabled. */
		if (unlikely(taken)) {
			raw_spin_lock_irqsave(&sb->lock, flags);
			while (taken && sb->count < ARM64_PTCACHE_SHARED_MAX &&
			       arm64_pgtable_table_cache_enabled()) {
				struct ptdesc *pt =
					list_first_entry(&batch, struct ptdesc,
							 pt_list);

				list_move(&pt->pt_list, &sb->list);
				sb->count++;
				taken--;
			}
			raw_spin_unlock_irqrestore(&sb->lock, flags);
			if (taken)
				pgtable_cache_release_list(&batch);
		}
	} else {
		raw_cpu_inc(pgtable_cache_stats.shared_refills);
	}

	return ret;
}

static void pgtable_cache_push_raw(struct ptdesc *ptdesc,
				   enum arm64_pgtable_cache_kind kind)
{
	struct pgtable_pcpu_cache *c;
	unsigned int idx = kind - 1;
	unsigned long flags;

	local_irq_save(flags);
	c = this_cpu_ptr(&pgtable_pcpu_cache);
	raw_spin_lock(&c->lock);
	if (c->count[idx] < ARM64_PTCACHE_MAX_PER_BUCKET &&
	    arm64_pgtable_table_cache_enabled()) {
		list_add(&ptdesc->pt_list, &c->lists[idx]);
		c->count[idx]++;
		raw_spin_unlock_irqrestore(&c->lock, flags);
		return;
	}
	raw_spin_unlock_irqrestore(&c->lock, flags);

	memset(&ptdesc->pt_list, 0, sizeof(ptdesc->pt_list));
	arch_pagetable_dtor(ptdesc);
	pagetable_free(ptdesc);
}

struct ptdesc *__arm64_pgtable_cache_alloc(struct mm_struct *mm,
					   enum arm64_pgtable_cache_kind kind)
{
	struct pgtable_pcpu_cache *c;
	struct ptdesc *ptdesc = NULL;
	unsigned int idx = kind - 1;
	unsigned long flags;

	if (unlikely(kind == ARM64_PTCACHE_NONE ||
		     kind > ARM64_PTCACHE_NR_KINDS || mm == &init_mm))
		return NULL;

	if (likely(arm64_pgtable_table_cache_enabled())) {
		local_irq_save(flags);
		c = this_cpu_ptr(&pgtable_pcpu_cache);
		raw_spin_lock(&c->lock);
		if (c->count[idx]) {
			ptdesc = list_first_entry(&c->lists[idx],
						  struct ptdesc, pt_list);
			list_del(&ptdesc->pt_list);
			c->count[idx]--;
			this_cpu_inc(pgtable_cache_stats.hits);
			this_cpu_inc(pgtable_cache_stats.bucket_hits[idx]);
		}
		raw_spin_unlock_irqrestore(&c->lock, flags);

		if (!ptdesc) {
			ptdesc = pgtable_cache_refill_from_shared(idx);
			if (ptdesc) {
				raw_cpu_inc(pgtable_cache_stats.hits);
				raw_cpu_inc(pgtable_cache_stats.bucket_hits[idx]);
			}
		}

		if (ptdesc) {
			memset(&ptdesc->pt_list, 0, sizeof(ptdesc->pt_list));
			VM_WARN_ON_ONCE(memchr_inv(ptdesc_address(ptdesc), 0,
						   PAGE_SIZE));
			if (unlikely(memcg_kmem_charge_page(ptdesc_page(ptdesc),
							    GFP_PGTABLE_USER, 0))) {
				pgtable_cache_push_raw(ptdesc, kind);
				return NULL;
			}
			switch (kind) {
			case ARM64_PTCACHE_PTE:
				if (unlikely(!ptlock_init(ptdesc))) {
					memcg_kmem_uncharge_page(
						ptdesc_page(ptdesc), 0);
					pgtable_cache_push_raw(ptdesc, kind);
					return NULL;
				}
				break;
			case ARM64_PTCACHE_PMD:
				if (unlikely(!pmd_ptlock_init(ptdesc))) {
					memcg_kmem_uncharge_page(
						ptdesc_page(ptdesc), 0);
					pgtable_cache_push_raw(ptdesc, kind);
					return NULL;
				}
				ptdesc_pmd_pts_init(ptdesc);
				break;
			case ARM64_PTCACHE_PUD:
			case ARM64_PTCACHE_PGD:
				break;
			default:
				break;
			}
			__pagetable_ctor(ptdesc);
			return ptdesc;
		}
	}

	raw_cpu_inc(pgtable_cache_stats.misses);
	raw_cpu_inc(pgtable_cache_stats.bucket_misses[idx]);
	ptdesc = pagetable_alloc_noprof(GFP_PGTABLE_USER, 0);
	if (!ptdesc)
		return NULL;

	switch (kind) {
	case ARM64_PTCACHE_PTE:
		if (!pagetable_pte_ctor(mm, ptdesc)) {
			pagetable_free(ptdesc);
			return NULL;
		}
		break;
	case ARM64_PTCACHE_PMD:
		if (!pagetable_pmd_ctor(mm, ptdesc)) {
			pagetable_free(ptdesc);
			return NULL;
		}
		break;
	case ARM64_PTCACHE_PUD:
		pagetable_pud_ctor(ptdesc);
		break;
	case ARM64_PTCACHE_PGD:
		pagetable_pgd_ctor(ptdesc);
		break;
	default:
		pagetable_free(ptdesc);
		return NULL;
	}

	return ptdesc;
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_cache_alloc);

bool __arm64_pgtable_cache_free_ptdesc(struct ptdesc *ptdesc,
				       enum arm64_pgtable_cache_kind kind)
{
	struct folio *folio = ptdesc_folio(ptdesc);
	struct pgtable_pcpu_cache *c;
	LIST_HEAD(spill);
	unsigned int spilled = 0;
	unsigned long flags;
	unsigned int idx;

	if (unlikely(!arm64_pgtable_table_cache_enabled() ||
		     kind == ARM64_PTCACHE_NONE ||
		     kind > ARM64_PTCACHE_NR_KINDS ||
		     ptdesc_test_kernel(ptdesc) ||
		     folio_order(folio) != 0))
		return false;

#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
	if (unlikely(test_bit(PT_fragmented, &ptdesc->pt_flags.f)))
		return false;
#endif

	if (arm64_pgtable_write_batch_enabled() && in_task())
		arm64_pgtable_flush_batch();

	VM_WARN_ON_ONCE(memchr_inv(ptdesc_address(ptdesc), 0, PAGE_SIZE));

	idx = kind - 1;
	ptlock_free(ptdesc);
	*(unsigned long *)&ptdesc->ptl = 0;
	__folio_clear_pgtable(folio);
	lruvec_stat_sub_folio(folio, NR_PAGETABLE);
	/*
	 * Uncharge after decrementing NR_PAGETABLE so the cached page sits
	 * uncharged (page->memcg_data == 0) and never pins an exiting memcg.
	 */
	memcg_kmem_uncharge_page(ptdesc_page(ptdesc), 0);

	local_irq_save(flags);
	c = this_cpu_ptr(&pgtable_pcpu_cache);
	raw_spin_lock(&c->lock);
	if (likely(arm64_pgtable_table_cache_enabled())) {
		if (c->count[idx] < ARM64_PTCACHE_MAX_PER_BUCKET) {
			list_add(&ptdesc->pt_list, &c->lists[idx]);
			c->count[idx]++;
			this_cpu_inc(pgtable_cache_stats.frees_cached);
			raw_spin_unlock_irqrestore(&c->lock, flags);
			return true;
		}

		/*
		 * Per-CPU bucket is full: spill half the oldest entries into
		 * the shared bucket so cross-CPU allocators can reuse them
		 * without RETYPE/TLBI churn, and keep this newly freed page
		 * hot on the local CPU.
		 */
		while (spilled < ARM64_PTCACHE_BATCH && c->count[idx]) {
			struct ptdesc *old = list_last_entry(&c->lists[idx],
							     struct ptdesc,
							     pt_list);

			list_move(&old->pt_list, &spill);
			c->count[idx]--;
			spilled++;
		}
		list_add(&ptdesc->pt_list, &c->lists[idx]);
		c->count[idx]++;
		this_cpu_inc(pgtable_cache_stats.frees_cached);
		raw_spin_unlock_irqrestore(&c->lock, flags);

		if (spilled) {
			struct pgtable_shared_bucket *sb =
				&pgtable_shared_buckets[idx];
			unsigned int moved = 0;

			raw_spin_lock_irqsave(&sb->lock, flags);
			while (spilled && sb->count < ARM64_PTCACHE_SHARED_MAX &&
			       arm64_pgtable_table_cache_enabled()) {
				struct ptdesc *old =
					list_first_entry(&spill, struct ptdesc,
							 pt_list);

				list_move(&old->pt_list, &sb->list);
				sb->count++;
				spilled--;
				moved++;
			}
			raw_spin_unlock_irqrestore(&sb->lock, flags);

			if (moved)
				raw_cpu_inc(pgtable_cache_stats.shared_spills);
			if (spilled) {
				raw_cpu_add(pgtable_cache_stats.evicts, spilled);
				pgtable_cache_release_list(&spill);
			}
		}
		return true;
	}
	raw_spin_unlock_irqrestore(&c->lock, flags);

	raw_cpu_inc(pgtable_cache_stats.evicts);
	arch_pagetable_dtor(ptdesc);
	pagetable_free(ptdesc);
	return true;
}
EXPORT_SYMBOL_GPL(__arm64_pgtable_cache_free_ptdesc);

void arm64_pgtable_cache_read_stats(struct arm64_pgtable_cache_stats *out)
{
	unsigned int cpu, i;

	if (!out)
		return;

	memset(out, 0, sizeof(*out));
	for_each_possible_cpu(cpu) {
		const struct arm64_pgtable_cache_stats *s =
			per_cpu_ptr(&pgtable_cache_stats, cpu);

		out->hits += READ_ONCE(s->hits);
		out->misses += READ_ONCE(s->misses);
		out->frees_cached += READ_ONCE(s->frees_cached);
		out->evicts += READ_ONCE(s->evicts);
		out->shrunk += READ_ONCE(s->shrunk);
		out->shared_refills += READ_ONCE(s->shared_refills);
		out->shared_spills += READ_ONCE(s->shared_spills);
		for (i = 0; i < ARM64_PTCACHE_NR_KINDS; i++) {
			out->bucket_hits[i] += READ_ONCE(s->bucket_hits[i]);
			out->bucket_misses[i] += READ_ONCE(s->bucket_misses[i]);
		}
	}
}
EXPORT_SYMBOL_GPL(arm64_pgtable_cache_read_stats);

static unsigned long pgtable_cache_shrink_count(struct shrinker *shrinker,
						struct shrink_control *sc)
{
	unsigned long total = 0;
	unsigned int cpu, i;

	if (!arm64_pgtable_table_cache_enabled())
		return 0;

	for (i = 0; i < ARM64_PTCACHE_NR_KINDS; i++)
		total += READ_ONCE(pgtable_shared_buckets[i].count);

	for_each_possible_cpu(cpu) {
		struct pgtable_pcpu_cache *c =
			per_cpu_ptr(&pgtable_pcpu_cache, cpu);

		for (i = 0; i < ARM64_PTCACHE_NR_KINDS; i++)
			total += READ_ONCE(c->count[i]);
	}
	return total;
}

static unsigned long pgtable_cache_shrink_scan(struct shrinker *shrinker,
					       struct shrink_control *sc)
{
	unsigned long freed = 0;
	unsigned int cpu;

	if (!arm64_pgtable_table_cache_enabled())
		return SHRINK_STOP;

	freed += pgtable_cache_drain_shared_limit(sc->nr_to_scan);

	for_each_possible_cpu(cpu) {
		unsigned long n;

		if (freed >= sc->nr_to_scan)
			break;
		n = pgtable_cache_drain_cpu_limit(cpu, sc->nr_to_scan - freed);
		freed += n;
	}
	if (freed)
		raw_cpu_add(pgtable_cache_stats.shrunk, freed);
	return freed ? freed : SHRINK_STOP;
}

static int pgtable_cache_cpu_teardown(unsigned int cpu)
{
	if (arm64_pgtable_table_cache_enabled())
		pgtable_cache_drain_cpu_limit(cpu, ULONG_MAX);
	return 0;
}

#ifndef CONFIG_ARM64_USER4K_EXPERIMENTAL
void __tlb_remove_table(void *token)
{
	unsigned long raw = (unsigned long)token;
	enum arm64_pgtable_cache_kind kind =
		(raw & ARM64_TLB_PTCACHE_MASK) >> ARM64_TLB_PTCACHE_SHIFT;
	struct ptdesc *ptdesc =
		(struct ptdesc *)(raw & ~ARM64_TLB_PTCACHE_MASK);

	if (!kind || !arm64_pgtable_cache_free_ptdesc(ptdesc, kind))
		pagetable_dtor_free(ptdesc);
}
#endif

static int __init arm64_pgtable_cache_init_late(void)
{
	struct shrinker *shrinker;

	pgtable_cache_init_percpu();

	cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN,
				  "arm64/pgtable-cache:online",
				  NULL, pgtable_cache_cpu_teardown);

	shrinker = shrinker_alloc(0, "arm64-pgtable-cache");
	if (!shrinker)
		return -ENOMEM;

	shrinker->count_objects = pgtable_cache_shrink_count;
	shrinker->scan_objects = pgtable_cache_shrink_scan;
	shrinker_register(shrinker);
	return 0;
}
late_initcall(arm64_pgtable_cache_init_late);
