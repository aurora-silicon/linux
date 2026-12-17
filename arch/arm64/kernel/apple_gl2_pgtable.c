// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon GL2 monitor full-mode stage-1 page-table and text-protect
 * backend.
 *
 * Connects arm64_pgtable_write_ops and arm64_text_protect_ops to Aura's
 * resident GL2 page-table monitor (ABI v1.10) when booted with ptmon=full.
 */

#define pr_fmt(fmt) "apple_gl2_ptmon: " fmt

#include <linux/apple_gl2_ftpm.h>
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/kprobes.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/percpu.h>
#include <linux/printk.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/barrier.h>
#include <asm/fixmap.h>
#include <asm/memory.h>
#include <asm/page.h>
#include <asm/pgalloc.h>
#include <asm/pgtable.h>
#include <asm/pgtable-hooks.h>
#include <asm/pgtable-hwdef.h>
#include <asm/pgtable-prot.h>
#include <asm/sections.h>
#include <asm/sysreg.h>
#include <asm/text-protect.h>
#include <asm/tlbflush.h>

#if defined(CONFIG_ARM64_PGTABLE_WRITE_HOOKS) && defined(CONFIG_ARM64_TEXT_PROTECT)

static bool ptmon_full_adopted __read_mostly;
static u64 ptmon_full_features __ro_after_init;

static DEFINE_PER_CPU(struct apple_gl2_pgtable_stats, ptmon_pg_stats);

/*
 * Static BSS staging buffers addressed by __pa_symbol(). Never use
 * DEFINE_PER_CPU() here: per-CPU allocations live in vmalloc space, while
 * WRITE_BATCH and PATCH_EXEC(RANGE) require contiguous physical RAM.
 */
static struct gl2_pt_batch_entry ptmon_batch_buf[GL2_PT_MAX_CPUS][GL2_PT_MAX_BATCH] __aligned(64);
static u32 ptmon_patch_buf[GL2_PT_MAX_CPUS][GL2_PT_MAX_PATCH_WORDS] __aligned(64);

/* --- Lockless swapper_pg_dir helpers --- */

static inline ptval_t *ptmon_pa_to_kptr(phys_addr_t pa)
{
	if (pa >= __pa_symbol(_text) && pa < __pa_symbol(_end))
		return (ptval_t *)__phys_to_kimg(pa);
	return (ptval_t *)__va(pa);
}

static inline unsigned int ptmon_level_entries(int lvl, int root_lvl)
{
	unsigned int shift = PAGE_SHIFT + (3 - lvl) * PTDESC_TABLE_SHIFT;
	unsigned int bits = (lvl == root_lvl) ?
			    (vabits_actual - shift) : PTDESC_TABLE_SHIFT;

	return 1U << bits;
}

static bool ptmon_swapper_find_l3(unsigned long va, phys_addr_t *l3_pa_out,
				  unsigned int *idx_out, ptval_t *pte_out)
{
	int root_lvl = arm64_pgtable_root_level();
	phys_addr_t tbl_pa = __pa_symbol(swapper_pg_dir);
	int lvl;

	for (lvl = root_lvl; lvl <= ARM64_PGTABLE_LEVEL_L3; lvl++) {
		unsigned int shift = PAGE_SHIFT + (3 - lvl) * PTDESC_TABLE_SHIFT;
		unsigned int nr = ptmon_level_entries(lvl, root_lvl);
		unsigned int idx = (va >> shift) & (nr - 1);
		ptval_t *tbl = ptmon_pa_to_kptr(tbl_pa);
		ptval_t entry = READ_ONCE(tbl[idx]);

		if (!(entry & PTE_VALID))
			return false;

		if (lvl == ARM64_PGTABLE_LEVEL_L3) {
			if ((entry & PTE_TYPE_MASK) != PTE_TYPE_PAGE)
				return false;
			if (l3_pa_out)
				*l3_pa_out = tbl_pa;
			if (idx_out)
				*idx_out = idx;
			if (pte_out)
				*pte_out = entry;
			return true;
		}

		if ((entry & PTE_TYPE_MASK) != PMD_TYPE_TABLE)
			return false;
		tbl_pa = __pte_to_phys(__pte(entry));
	}

	return false;
}

static unsigned int ptmon_slot_to_table_pa_idx(const ptval_t *slot,
					       u64 *table_pa_out, u32 *idx_out)
{
	unsigned long va = (unsigned long)slot;
	phys_addr_t slot_pa;

	if (va >= (unsigned long)_text && va < (unsigned long)_end) {
		slot_pa = __pa_symbol(slot);
		*table_pa_out = (u64)(slot_pa & PAGE_MASK);
		*idx_out = (u32)((slot_pa & ~PAGE_MASK) / sizeof(ptval_t));
		return PAGE_SHIFT;
	}

	if (va >= FIXADDR_TOT_START && va < FIXADDR_TOP) {
		ptval_t pte = 0;

		if (!ptmon_swapper_find_l3(va, NULL, NULL, &pte))
			panic("apple_gl2_ptmon: unmapped fixmap pgtable slot %px",
			      slot);
		*table_pa_out = (u64)__pte_to_phys(__pte(pte));
		*idx_out = (u32)((va & ~PAGE_MASK) / sizeof(ptval_t));
		return PAGE_SHIFT;
	}

	if (__is_lm_address(va)) {
		slot_pa = __pa(va);
#ifdef CONFIG_ARM64_USER4K_EXPERIMENTAL
		{
			struct ptdesc *pt = virt_to_ptdesc((void *)va);

			if (test_bit(PT_fragmented, &pt->pt_flags.f)) {
				unsigned int shift = pt->pt_frag_shift;

				if (shift == 12) {
					*table_pa_out = (u64)(slot_pa & ~(SZ_4K - 1ULL));
					*idx_out = (u32)((slot_pa & (SZ_4K - 1ULL)) /
							 sizeof(ptval_t));
					return 12;
				}
				if (shift == 16) {
					*table_pa_out = (u64)(slot_pa & ~(SZ_64K - 1ULL));
					*idx_out = (u32)((slot_pa & (SZ_64K - 1ULL)) /
							 sizeof(ptval_t));
					return 16;
				}
			}
		}
#endif
		*table_pa_out = (u64)(slot_pa & PAGE_MASK);
		*idx_out = (u32)((slot_pa & ~PAGE_MASK) / sizeof(ptval_t));
		return PAGE_SHIFT;
	}

	panic("apple_gl2_ptmon: unsupported pgtable slot VA %px", slot);
}

static inline void ptmon_pt_fail_closed(const char *op_name, s64 rc,
					u64 table_pa, u32 idx, int level,
					u64 val, unsigned long caller)
{
	panic("apple_gl2_ptmon: %s refused (rc=%lld table_pa=%#llx idx=%u lvl=%d val=%#llx caller=%pS)",
	      op_name, rc, table_pa, idx, level, val, (void *)caller);
}

static inline ptval_t ptmon_advance_pte(ptval_t val, u64 step)
{
	if (!step)
		return val;
	if (IS_ENABLED(CONFIG_ARM64_PA_BITS_52) && IS_ALIGNED(step, PAGE_SIZE))
		return pte_val(pte_advance_pfn(__pte(val), step >> PAGE_SHIFT));
	return val + step;
}

static inline u64 ptmon_range_lvl_mode(int level, u64 mode)
{
	return ((u64)level & GL2_PT_RANGE_LEVEL_MASK) |
	       (mode << GL2_PT_RANGE_MODE_SHIFT);
}

/* --- Low-level monitor WRITE_RANGE / WRITE_BATCH helpers --- */

static u64 ptmon_mon_write_range(u64 table_pa, u32 start_idx, u32 count,
				 u64 arg0, u64 arg1, int level, u64 mode,
				 unsigned long caller)
{
	struct apple_gl2_ret ret;
	u64 start_cnt = (u64)start_idx | ((u64)count << 32);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_RANGE, table_pa, start_cnt,
				   arg0, arg1, ptmon_range_lvl_mode(level, mode));
	if (unlikely(ret.rc < 0))
		ptmon_pt_fail_closed("WRITE_RANGE", ret.rc, table_pa, start_idx,
				     level, arg0, caller);
	return ret.val;
}

static void ptmon_mon_flush_batch_buf(unsigned int cpu, u32 cnt,
				      unsigned long caller)
{
	struct apple_gl2_ret ret;
	u64 buf_pa;

	if (!cnt)
		return;

	if (cnt == 1) {
		const struct gl2_pt_batch_entry *e = &ptmon_batch_buf[cpu][0];

		ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY, e->table_pa,
					   e->index, e->new_pte,
					   e->expected_level, 0);
		if (unlikely(ret.rc < 0))
			ptmon_pt_fail_closed("WRITE_ENTRY", ret.rc, e->table_pa,
					     e->index, (int)e->expected_level,
					     e->new_pte, caller);
		return;
	}

	buf_pa = __pa_symbol(&ptmon_batch_buf[cpu][0]);
	dsb(ishst);
	raw_cpu_inc(ptmon_pg_stats.write_batch_mon_batches);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_BATCH, buf_pa, cnt, 0, 0, 0);
	if (unlikely(ret.rc < 0)) {
		u32 fail_idx = min_t(u32, (u32)ret.val, cnt - 1);
		const struct gl2_pt_batch_entry *fe = &ptmon_batch_buf[cpu][fail_idx];

		ptmon_pt_fail_closed("WRITE_BATCH", ret.rc, fe->table_pa,
				     fe->index, (int)fe->expected_level,
				     fe->new_pte, caller);
	}
}

/* --- arm64_pgtable_write_ops callbacks --- */

static void ptmon_pt_write_entry(ptval_t *slot, ptval_t val, int level,
				 unsigned long caller)
{
	struct apple_gl2_ret ret;
	u64 table_pa;
	u32 idx;

	if (unlikely(!READ_ONCE(ptmon_full_adopted))) {
		WRITE_ONCE(*slot, val);
		return;
	}

	ptmon_slot_to_table_pa_idx(slot, &table_pa, &idx);
	raw_cpu_inc(ptmon_pg_stats.write_entry_calls);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY, table_pa, idx, val,
				   (u64)level, 0);
	if (unlikely(ret.rc < 0))
		ptmon_pt_fail_closed("WRITE_ENTRY", ret.rc, table_pa, idx,
				     level, val, caller);
}

static ptval_t ptmon_pt_xchg_entry(ptval_t *slot, ptval_t val, int level,
				   unsigned long caller)
{
	struct apple_gl2_ret ret;
	u64 table_pa;
	u32 idx;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return xchg(slot, val);

	ptmon_slot_to_table_pa_idx(slot, &table_pa, &idx);
	raw_cpu_inc(ptmon_pg_stats.xchg_entry_calls);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_XCHG_ENTRY, table_pa, idx, val,
				   (u64)level, 0);
	if (unlikely(ret.rc < 0))
		ptmon_pt_fail_closed("XCHG_ENTRY", ret.rc, table_pa, idx,
				     level, val, caller);
	return (ptval_t)ret.val;
}

static ptval_t ptmon_pt_cmpxchg_entry(ptval_t *slot, ptval_t old, ptval_t new,
				      int level, unsigned long caller)
{
	struct apple_gl2_ret ret;
	u64 table_pa;
	u32 idx;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return cmpxchg(slot, old, new);

	ptmon_slot_to_table_pa_idx(slot, &table_pa, &idx);
	raw_cpu_inc(ptmon_pg_stats.cmpxchg_entry_calls);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_CMPXCHG_ENTRY, table_pa, idx, old,
				   new, (u64)level);
	if (likely(ret.rc == 0 || ret.rc == -EAGAIN))
		return (ptval_t)ret.val;

	ptmon_pt_fail_closed("CMPXCHG_ENTRY", ret.rc, table_pa, idx, level,
			     new, caller);
	return (ptval_t)ret.val;
}

static void ptmon_pt_write_range(ptval_t *slot, ptval_t val, u64 step,
				 unsigned int nr, int level,
				 unsigned long caller)
{
	u64 table_pa;
	u32 idx;
	unsigned int done = 0;

	if (unlikely(!nr))
		return;

	if (unlikely(!READ_ONCE(ptmon_full_adopted))) {
		unsigned int i;

		for (i = 0; i < nr; i++) {
			WRITE_ONCE(slot[i], val);
			val = ptmon_advance_pte(val, step);
		}
		return;
	}

	ptmon_slot_to_table_pa_idx(slot, &table_pa, &idx);
	raw_cpu_inc(ptmon_pg_stats.write_range_calls);
	raw_cpu_add(ptmon_pg_stats.write_range_entries, nr);

	while (done < nr) {
		u32 chunk = min_t(u32, nr - done, GL2_PT_MAX_RANGE);

		if (val == 0 && step == 0) {
			ptmon_mon_write_range(table_pa, idx + done, chunk,
					      0, 0, level, GL2_PT_RANGE_CLEAR,
					      caller);
		} else {
			ptmon_mon_write_range(table_pa, idx + done, chunk,
					      val, step, level,
					      GL2_PT_RANGE_SET, caller);
			if (step) {
				unsigned int k;

				for (k = 0; k < chunk; k++)
					val = ptmon_advance_pte(val, step);
			}
		}
		done += chunk;
	}
}

static ptval_t ptmon_pt_clear_range(ptval_t *slot, unsigned int nr, int level,
				    unsigned long caller)
{
	u64 table_pa;
	u32 idx;
	pte_t first;
	bool present;
	unsigned int i, done = 0;
	u64 acc = 0;

	if (unlikely(!nr))
		return 0;

	if (unlikely(!READ_ONCE(ptmon_full_adopted))) {
		first = __pte(xchg(slot, 0));
		present = pte_present(first);
		for (i = 1; i < nr; i++) {
			pte_t tmp = __pte(xchg(slot + i, 0));

			if (present) {
				if (pte_dirty(tmp))
					first = pte_mkdirty(first);
				if (pte_young(tmp))
					first = pte_mkyoung(first);
			}
		}
		return pte_val(first);
	}

	first = __pte(READ_ONCE(slot[0]));
	present = pte_present(first);
	if (present) {
		for (i = 1; i < nr; i++) {
			pte_t tmp = __pte(READ_ONCE(slot[i]));

			if (pte_dirty(tmp))
				first = pte_mkdirty(first);
			if (pte_young(tmp))
				first = pte_mkyoung(first);
		}
	}

	ptmon_slot_to_table_pa_idx(slot, &table_pa, &idx);
	raw_cpu_inc(ptmon_pg_stats.clear_range_calls);
	raw_cpu_add(ptmon_pg_stats.clear_range_entries, nr);

	while (done < nr) {
		u32 chunk = min_t(u32, nr - done, GL2_PT_MAX_RANGE);

		acc |= ptmon_mon_write_range(table_pa, idx + done, chunk,
					     0, 0, level, GL2_PT_RANGE_CLEAR,
					     caller);
		done += chunk;
	}

	if (present) {
		if (acc & GL2_PT_RANGE_ACC_AF)
			first = pte_mkyoung(first);
		if ((acc & GL2_PT_RANGE_ACC_DIRTY) &&
		    (acc & GL2_PT_RANGE_ACC_DBM))
			first = pte_mkdirty(first);
	}

	return pte_val(first);
}

static void ptmon_pt_wrprotect_range(ptval_t *slot, unsigned int nr, int level,
				     unsigned long caller)
{
	u64 table_pa;
	u32 idx;
	unsigned int i = 0;

	if (unlikely(!nr))
		return;

	if (unlikely(!READ_ONCE(ptmon_full_adopted))) {
		for (i = 0; i < nr; i++) {
			ptval_t old_val, new_val, cur = READ_ONCE(slot[i]);

			do {
				old_val = cur;
				new_val = arm64_pgtable_wrprotect_val(old_val);
				cur = cmpxchg(slot + i, old_val, new_val);
			} while (cur != old_val);
		}
		return;
	}

	/*
	 * In full mode TCR_EL1.HD is disabled (ARM64_VMSA_CAP_NO_HW_DBM), so
	 * hardware never clears PTE_RDONLY asynchronously. Group contiguous
	 * runs by whether PTE_DIRTY needs to be transferred from (PTE_WRITE &&
	 * !PTE_RDONLY) and commit each run with a single WRITE_RANGE(CHPROT).
	 */
	ptmon_slot_to_table_pa_idx(slot, &table_pa, &idx);
	raw_cpu_inc(ptmon_pg_stats.wrprotect_range_calls);
	raw_cpu_add(ptmon_pg_stats.wrprotect_range_entries, nr);

	while (i < nr) {
		ptval_t cur = READ_ONCE(slot[i]);
		bool need_dirty;
		u64 set_mask;
		unsigned int run = 1;

		if (!(cur & PTE_VALID) ||
		    arm64_pgtable_wrprotect_val(cur) == cur) {
			i++;
			continue;
		}

		need_dirty = (cur & (PTE_WRITE | PTE_RDONLY)) == PTE_WRITE;
		while (i + run < nr && run < GL2_PT_MAX_RANGE) {
			ptval_t next = READ_ONCE(slot[i + run]);

			if (!(next & PTE_VALID)) {
				run++;
				continue;
			}
			if (arm64_pgtable_wrprotect_val(next) == next)
				break;
			if (((next & (PTE_WRITE | PTE_RDONLY)) == PTE_WRITE) !=
			    need_dirty)
				break;
			run++;
		}

		set_mask = PTE_RDONLY | (need_dirty ? PTE_DIRTY : 0ULL);
		ptmon_mon_write_range(table_pa, idx + i, run, PTE_WRITE,
				      set_mask, level, GL2_PT_RANGE_CHPROT,
				      caller);
		i += run;
	}
}

static void ptmon_pt_clear_batch(ptval_t *slot, ptval_t *old_vals,
				 unsigned int nr, int level,
				 unsigned long caller)
{
	bool hw_af = !!(read_sysreg(tcr_el1) & TCR_HA);
	bool any_missing_af = false;
	u64 table_pa;
	u32 idx;
	unsigned int i;

	if (unlikely(!nr))
		return;

	if (unlikely(!READ_ONCE(ptmon_full_adopted))) {
		for (i = 0; i < nr; i++)
			old_vals[i] = xchg(slot + i, 0);
		return;
	}

	raw_cpu_inc(ptmon_pg_stats.clear_batch_calls);
	raw_cpu_add(ptmon_pg_stats.clear_batch_entries, nr);

	for (i = 0; i < nr; i++) {
		ptval_t v = READ_ONCE(slot[i]);

		old_vals[i] = v;
		if (hw_af && (v & PTE_VALID) && !(v & PTE_AF))
			any_missing_af = true;
	}

	/*
	 * TCR_EL1.HD is off in full mode. When TCR_EL1.HA is off or every
	 * valid entry in the batch already has PTE_AF set, no hardware bit
	 * transition can race between our snapshot and WRITE_RANGE(CLEAR).
	 */
	if (likely(!any_missing_af)) {
		unsigned int done = 0;

		ptmon_slot_to_table_pa_idx(slot, &table_pa, &idx);
		while (done < nr) {
			u32 chunk = min_t(u32, nr - done, GL2_PT_MAX_RANGE);

			raw_cpu_inc(ptmon_pg_stats.clear_batch_range_calls);
			ptmon_mon_write_range(table_pa, idx + done, chunk,
					      0, 0, level, GL2_PT_RANGE_CLEAR,
					      caller);
			done += chunk;
		}
		return;
	}

	/*
	 * Rare case: TCR_EL1.HA is enabled and at least one live entry lacks
	 * PTE_AF, so fall back to atomic per-slot XCHG_ENTRY to avoid losing
	 * an asynchronous hardware access update.
	 */
	raw_cpu_inc(ptmon_pg_stats.clear_batch_xchg_fallbacks);
	for (i = 0; i < nr; i++)
		old_vals[i] = ptmon_pt_xchg_entry(slot + i, 0, level, caller);
}

static bool ptmon_can_coalesce_step(unsigned int gran_shift, u64 first_pte,
				    u64 next_pte, u64 *step_out, bool have_step)
{
	u64 oa_mask = GENMASK_ULL(47, gran_shift);
	u64 oa0, oa1, attrs0, attrs1;

	if (!(first_pte & PTE_VALID) && !(next_pte & PTE_VALID)) {
		if (first_pte != next_pte)
			return false;
		if (have_step && *step_out != 0)
			return false;
		*step_out = 0;
		return true;
	}

	if (!(first_pte & PTE_VALID) || !(next_pte & PTE_VALID))
		return false;
	if ((first_pte & PTE_TYPE_MASK) != PTE_TYPE_PAGE ||
	    (next_pte & PTE_TYPE_MASK) != PTE_TYPE_PAGE)
		return false;

	attrs0 = first_pte & ~oa_mask;
	attrs1 = next_pte & ~oa_mask;
	if (attrs0 != attrs1)
		return false;

	oa0 = first_pte & oa_mask;
	oa1 = next_pte & oa_mask;
	if (oa1 < oa0)
		return false;

	if (!have_step) {
		*step_out = oa1 - oa0;
		return true;
	}
	return (oa1 - oa0) == *step_out;
}

static void ptmon_pt_write_batch(const struct arm64_pgtable_batch_entry *entries,
				 unsigned int nr, unsigned long caller)
{
	bool hw_af = !!(read_sysreg(tcr_el1) & TCR_HA);
	unsigned long irq_flags;
	unsigned int cpu, i = 0;
	u32 pending = 0;

	if (unlikely(!nr))
		return;

	if (unlikely(!READ_ONCE(ptmon_full_adopted))) {
		for (i = 0; i < nr; i++) {
			const struct arm64_pgtable_batch_entry *e = &entries[i];

			if (e->op == ARM64_PGTABLE_BATCH_WRPROTECT) {
				ptval_t old_v, new_v, cur = READ_ONCE(*e->slot);

				do {
					old_v = cur;
					new_v = arm64_pgtable_wrprotect_val(old_v);
					cur = cmpxchg(e->slot, old_v, new_v);
				} while (cur != old_v);
			} else {
				WRITE_ONCE(*e->slot, e->val);
			}
		}
		return;
	}

	raw_cpu_inc(ptmon_pg_stats.write_batch_calls);
	raw_cpu_add(ptmon_pg_stats.write_batch_entries, nr);

	local_irq_save(irq_flags);
	cpu = raw_smp_processor_id();
	if (unlikely(cpu >= GL2_PT_MAX_CPUS))
		panic("apple_gl2_ptmon: write_batch on CPU%u >= %u",
		      cpu, GL2_PT_MAX_CPUS);

	while (i < nr) {
		const struct arm64_pgtable_batch_entry *e = &entries[i];
		u64 table_pa, val;
		u32 idx;

		if (e->op == ARM64_PGTABLE_BATCH_WRPROTECT) {
			/*
			 * Coalesce consecutive WRPROTECT entries targeting the
			 * same table into a WRITE_RANGE(CHPROT) run.
			 */
			ptval_t cur = READ_ONCE(*e->slot);
			bool need_dirty;
			unsigned int run = 1;

			if (!(cur & PTE_VALID) ||
			    arm64_pgtable_wrprotect_val(cur) == cur) {
				i++;
				continue;
			}

			ptmon_slot_to_table_pa_idx(e->slot, &table_pa, &idx);
			need_dirty = (cur & (PTE_WRITE | PTE_RDONLY)) == PTE_WRITE;

			while (i + run < nr && run < GL2_PT_MAX_RANGE) {
				const struct arm64_pgtable_batch_entry *ne = &entries[i + run];
				u64 ntbl;
				u32 nidx;
				ptval_t ncur;

				if (ne->op != ARM64_PGTABLE_BATCH_WRPROTECT ||
				    ne->level != e->level)
					break;
				ptmon_slot_to_table_pa_idx(ne->slot, &ntbl, &nidx);
				if (ntbl != table_pa || nidx != idx + run)
					break;
				ncur = READ_ONCE(*ne->slot);
				if (ncur & PTE_VALID) {
					if (arm64_pgtable_wrprotect_val(ncur) == ncur)
						break;
					if (((ncur & (PTE_WRITE | PTE_RDONLY)) == PTE_WRITE) !=
					    need_dirty)
						break;
				}
				run++;
			}

			if (run >= 2) {
				u64 set_mask = PTE_RDONLY |
					       (need_dirty ? PTE_DIRTY : 0ULL);

				ptmon_mon_flush_batch_buf(cpu, pending, caller);
				pending = 0;
				raw_cpu_inc(ptmon_pg_stats.write_batch_range_coalesced);
				ptmon_mon_write_range(table_pa, idx, run,
						      PTE_WRITE, set_mask,
						      e->level,
						      GL2_PT_RANGE_CHPROT,
						      caller);
				i += run;
				continue;
			}

			val = arm64_pgtable_wrprotect_val(cur);
		} else if (e->op == ARM64_PGTABLE_BATCH_WRITE_PRESERVE_AD ||
			   e->op == ARM64_PGTABLE_BATCH_WRITE_PRESERVE_A) {
			ptval_t cur = READ_ONCE(*e->slot);

			val = e->val;
			if (cur & PTE_VALID) {
				if (cur & PTE_AF)
					val |= PTE_AF;
				if (e->op == ARM64_PGTABLE_BATCH_WRITE_PRESERVE_AD &&
				    ((cur & PTE_DIRTY) ||
				     (cur & (PTE_WRITE | PTE_RDONLY)) == PTE_WRITE))
					val |= PTE_DIRTY;
			}

			if (unlikely(hw_af && (cur & PTE_VALID) && !(val & PTE_AF))) {
				ptval_t old_v, new_v;

				ptmon_mon_flush_batch_buf(cpu, pending, caller);
				pending = 0;
				do {
					old_v = cur;
					new_v = e->val;
					if (old_v & PTE_AF)
						new_v |= PTE_AF;
					if (e->op == ARM64_PGTABLE_BATCH_WRITE_PRESERVE_AD &&
					    ((old_v & PTE_DIRTY) ||
					     (old_v & (PTE_WRITE | PTE_RDONLY)) == PTE_WRITE))
						new_v |= PTE_DIRTY;
					cur = ptmon_pt_cmpxchg_entry(e->slot, old_v,
								     new_v, e->level,
								     caller);
				} while (cur != old_v);
				i++;
				continue;
			}
			ptmon_slot_to_table_pa_idx(e->slot, &table_pa, &idx);
		} else {
			/* ARM64_PGTABLE_BATCH_WRITE */
			unsigned int gran_shift =
				ptmon_slot_to_table_pa_idx(e->slot, &table_pa, &idx);

			val = e->val;

			/*
			 * Try to coalesce consecutive BATCH_WRITE entries on
			 * the same table with constant OA stride into a single
			 * WRITE_RANGE(SET/CLEAR) call.
			 */
			if (i + 1 < nr && entries[i + 1].op == ARM64_PGTABLE_BATCH_WRITE &&
			    entries[i + 1].level == e->level) {
				u64 step = 0, prev_val = val;
				unsigned int run = 1;
				bool have_step = false;

				while (i + run < nr && run < GL2_PT_MAX_RANGE) {
					const struct arm64_pgtable_batch_entry *ne =
						&entries[i + run];
					u64 ntbl;
					u32 nidx;

					if (ne->op != ARM64_PGTABLE_BATCH_WRITE ||
					    ne->level != e->level)
						break;
					ptmon_slot_to_table_pa_idx(ne->slot, &ntbl, &nidx);
					if (ntbl != table_pa || nidx != idx + run)
						break;
					if (!ptmon_can_coalesce_step(gran_shift,
								     prev_val,
								     ne->val,
								     &step,
								     have_step))
						break;
					have_step = true;
					prev_val = ne->val;
					run++;
				}

				if (run >= 2) {
					ptmon_mon_flush_batch_buf(cpu, pending, caller);
					pending = 0;
					raw_cpu_inc(ptmon_pg_stats.write_batch_range_coalesced);
					if (val == 0 && step == 0)
						ptmon_mon_write_range(table_pa, idx, run,
								      0, 0, e->level,
								      GL2_PT_RANGE_CLEAR,
								      caller);
					else
						ptmon_mon_write_range(table_pa, idx, run,
								      val, step, e->level,
								      GL2_PT_RANGE_SET,
								      caller);
					i += run;
					continue;
				}
			}
		}

		ptmon_batch_buf[cpu][pending].table_pa = table_pa;
		ptmon_batch_buf[cpu][pending].new_pte = val;
		ptmon_batch_buf[cpu][pending].index = idx;
		ptmon_batch_buf[cpu][pending].expected_level = (u32)e->level;
		pending++;

		if (pending == GL2_PT_MAX_BATCH) {
			ptmon_mon_flush_batch_buf(cpu, pending, caller);
			pending = 0;
		}
		i++;
	}

	ptmon_mon_flush_batch_buf(cpu, pending, caller);
	local_irq_restore(irq_flags);
}

/* --- Linear-map RO/RW helper for table_alloc / table_free --- */

static void ptmon_set_linear_pages_prot(phys_addr_t pa, unsigned int npages,
					bool ro, unsigned long caller)
{
	unsigned long va_start = (unsigned long)__va(pa);
	unsigned int i = 0;

	while (i < npages) {
		unsigned long va = va_start + ((unsigned long)i << PAGE_SHIFT);
		phys_addr_t l3_pa = 0;
		unsigned int idx = 0;
		ptval_t pte = 0;
		unsigned int run = 1;

		if (!ptmon_swapper_find_l3(va, &l3_pa, &idx, &pte))
			panic("apple_gl2_ptmon: linear VA %#lx (pa=%pa) not L3-mapped",
			      va, &pa);

		while (i + run < npages && idx + run < PTRS_PER_PTE) {
			unsigned long nva = va + ((unsigned long)run << PAGE_SHIFT);
			phys_addr_t nl3 = 0;
			unsigned int nidx = 0;

			if (!ptmon_swapper_find_l3(nva, &nl3, &nidx, NULL) ||
			    nl3 != l3_pa || nidx != idx + run)
				break;
			run++;
		}

		if (run > 1) {
			u64 clr = ro ? PTE_WRITE : PTE_RDONLY;
			u64 set = ro ? PTE_RDONLY : PTE_WRITE;

			ptmon_mon_write_range((u64)l3_pa, idx, run, clr, set,
					      ARM64_PGTABLE_LEVEL_L3,
					      GL2_PT_RANGE_CHPROT, caller);
		} else {
			ptval_t new_pte = ro ?
					  ((pte & ~PTE_WRITE) | PTE_RDONLY) :
					  ((pte & ~PTE_RDONLY) | PTE_WRITE);

			if (new_pte != pte) {
				struct apple_gl2_ret ret;

				ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY,
							   (u64)l3_pa, idx,
							   new_pte,
							   ARM64_PGTABLE_LEVEL_L3,
							   0);
				if (unlikely(ret.rc < 0))
					ptmon_pt_fail_closed("WRITE_ENTRY(lin)",
							     ret.rc, (u64)l3_pa,
							     idx,
							     ARM64_PGTABLE_LEVEL_L3,
							     new_pte, caller);
			}
		}

		i += run;
	}

	flush_tlb_kernel_range(va_start, va_start + ((unsigned long)npages << PAGE_SHIFT));
}

static void ptmon_pt_table_alloc(phys_addr_t pa, unsigned int order, int level,
				 unsigned int flags, unsigned long caller)
{
	unsigned int npages = 1U << order;
	struct apple_gl2_ret ret;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return;

	raw_cpu_inc(ptmon_pg_stats.table_alloc_calls);
	ptmon_set_linear_pages_prot(pa, npages, true, caller);

	if (flags & ARM64_PGTABLE_ALLOC_4K) {
		if (flags & ARM64_PGTABLE_ALLOC_ROOT) {
			ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
						   GL2_PT_FRAME_USER_4K_PT,
						   (u64)level,
						   GL2_PT_RETYPE_IS_ROOT, 0);
			if (unlikely(ret.rc < 0))
				ptmon_pt_fail_closed("RETYPE(4K_ROOT)", ret.rc,
						     (u64)pa, 0, level, flags,
						     caller);
		} else {
			unsigned int sub;

			for (sub = 0; sub < 4; sub++) {
				u64 sub_pa = (u64)pa + ((u64)sub * SZ_4K);

				ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE,
							   sub_pa,
							   GL2_PT_FRAME_USER_4K_PT,
							   (u64)level, 0, 0);
				if (unlikely(ret.rc < 0))
					ptmon_pt_fail_closed("RETYPE(4K_SUB)",
							     ret.rc, sub_pa, sub,
							     level, flags,
							     caller);
			}
		}
		return;
	}

	if (flags & ARM64_PGTABLE_ALLOC_64K) {
		u64 rflags = (flags & ARM64_PGTABLE_ALLOC_ROOT) ?
			     GL2_PT_RETYPE_IS_ROOT : 0;

		ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
					   GL2_PT_FRAME_USER_64K_PT,
					   (u64)level, rflags, 0);
		if (unlikely(ret.rc < 0))
			ptmon_pt_fail_closed("RETYPE(64K)", ret.rc, (u64)pa, 0,
					     level, flags, caller);
		return;
	}

	{
		u64 rflags = 0;

		if (flags & ARM64_PGTABLE_ALLOC_KERNEL)
			rflags |= GL2_PT_RETYPE_KERNEL;
		if (flags & ARM64_PGTABLE_ALLOC_ROOT)
			rflags |= GL2_PT_RETYPE_IS_ROOT;

		ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
					   GL2_PT_FRAME_PT, (u64)level,
					   rflags, 0);
		if (unlikely(ret.rc < 0))
			ptmon_pt_fail_closed("RETYPE(PT)", ret.rc, (u64)pa, 0,
					     level, rflags, caller);
	}
}

static void ptmon_pt_table_free(phys_addr_t pa, unsigned int order,
				unsigned int flags, unsigned long caller)
{
	unsigned int npages = 1U << order;
	struct apple_gl2_ret ret;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return;

	raw_cpu_inc(ptmon_pg_stats.table_free_calls);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
	if (unlikely(ret.rc < 0))
		ptmon_pt_fail_closed("RETYPE(ORDINARY)", ret.rc, (u64)pa, 0, 0,
				     flags, caller);

	ptmon_set_linear_pages_prot(pa, npages, false, caller);
}

static void ptmon_pt_table_free_if_marked(phys_addr_t pa, unsigned int order,
					  unsigned long caller)
{
	unsigned int npages = 1U << order;
	struct apple_gl2_ret ret;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
	if (ret.rc == 0) {
		raw_cpu_inc(ptmon_pg_stats.table_free_calls);
		ptmon_set_linear_pages_prot(pa, npages, false, caller);
	}
}

static const struct arm64_pgtable_write_ops apple_gl2_pgtable_ops = {
	.restrictions = ARM64_PGTABLE_NO_TABLE_ATTRS |
			ARM64_PGTABLE_NO_CONT_BIT |
			ARM64_PGTABLE_NO_PUD_BLOCK |
			ARM64_PGTABLE_NO_PMD_BLOCK |
			ARM64_PGTABLE_PAGE_SIZED_PGD |
			ARM64_PGTABLE_RO_TABLES,
	.write_entry		= ptmon_pt_write_entry,
	.xchg_entry		= ptmon_pt_xchg_entry,
	.cmpxchg_entry		= ptmon_pt_cmpxchg_entry,
	.write_range		= ptmon_pt_write_range,
	.clear_range		= ptmon_pt_clear_range,
	.wrprotect_range	= ptmon_pt_wrprotect_range,
	.modify_prot_start_range = ptmon_pt_clear_range,
	.modify_prot_commit_range = ptmon_pt_write_range,
	.write_batch		= ptmon_pt_write_batch,
	.clear_batch		= ptmon_pt_clear_batch,
	.table_alloc		= ptmon_pt_table_alloc,
	.table_free		= ptmon_pt_table_free,
	.table_free_if_marked	= ptmon_pt_table_free_if_marked,
	.use_table_cache	= true,
};

/* --- Isolated Apple helpers for GL2_PT_OP_PATCH_EXEC / APPROVE_EXEC --- */

static int notrace __kprobes ptmon_patch_exec_call(u64 target_va,
						   u64 insn_or_buf_pa,
						   u64 word_count, u64 flags)
{
	struct apple_gl2_ret ret;

	if (!(ptmon_full_features & GL2_PT_FEAT_PATCH_EXEC))
		return -EOPNOTSUPP;

	raw_cpu_inc(ptmon_pg_stats.patch_exec_calls);
	raw_cpu_add(ptmon_pg_stats.patch_exec_words, word_count);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_PATCH_EXEC, target_va,
				   insn_or_buf_pa, word_count, flags, 0);
	if (unlikely(ret.rc < 0))
		return (int)ret.rc;
	return ARM64_TEXT_PROTECT_HANDLED;
}

static int ptmon_approve_exec_run(phys_addr_t start_pa, u64 pages)
{
	struct apple_gl2_ret ret;

	if (!(ptmon_full_features & GL2_PT_FEAT_EXEC_APPROVE))
		return -EOPNOTSUPP;

	raw_cpu_inc(ptmon_pg_stats.approve_exec_calls);
	raw_cpu_add(ptmon_pg_stats.approve_exec_pages, pages);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_APPROVE_EXEC, (u64)start_pa,
				   pages, 0, 0, 0);
	return (int)ret.rc;
}

/* --- arm64_text_protect_ops callbacks --- */

static int notrace __kprobes ptmon_tp_write_insn(void *addr, u32 insn)
{
	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return 0;

	return ptmon_patch_exec_call((u64)addr, (u64)insn, 1, 0);
}

static int notrace __kprobes ptmon_tp_write_literal_u64(void *addr, u64 val)
{
	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return 0;

	return ptmon_patch_exec_call((u64)addr, val, 2,
				     GL2_PT_PATCH_F_LITERAL64);
}

static int notrace __kprobes ptmon_tp_copy_insn(void *dst, const void *src,
						size_t len)
{
	unsigned long cur_dst = (unsigned long)dst;
	const u8 *cur_src = src;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return 0;
	if (!len)
		return ARM64_TEXT_PROTECT_HANDLED;
	if (!IS_ALIGNED(cur_dst, 4) || !IS_ALIGNED(len, 4))
		return -EINVAL;

	while (len) {
		size_t page_rem = PAGE_SIZE - (cur_dst & ~PAGE_MASK);
		size_t chunk_bytes = min3(len, page_rem,
					  (size_t)(GL2_PT_MAX_PATCH_WORDS * 4U));
		u64 words = chunk_bytes / 4U;
		int ret;

		if (words == 1) {
			u32 insn;

			memcpy(&insn, cur_src, sizeof(insn));
			ret = ptmon_patch_exec_call(cur_dst, (u64)insn, 1, 0);
		} else {
			unsigned long irq_flags;
			unsigned int cpu;

			local_irq_save(irq_flags);
			cpu = raw_smp_processor_id();
			if (unlikely(cpu >= GL2_PT_MAX_CPUS)) {
				local_irq_restore(irq_flags);
				return -ERANGE;
			}
			memcpy(ptmon_patch_buf[cpu], cur_src, chunk_bytes);
			dsb(ishst);
			ret = ptmon_patch_exec_call(cur_dst,
						    __pa_symbol(&ptmon_patch_buf[cpu][0]),
						    words,
						    GL2_PT_PATCH_F_RANGE);
			local_irq_restore(irq_flags);
		}

		if (ret < 0)
			return ret;

		cur_dst += chunk_bytes;
		cur_src += chunk_bytes;
		len -= chunk_bytes;
	}

	return ARM64_TEXT_PROTECT_HANDLED;
}

static int notrace __kprobes ptmon_tp_set_insn(void *dst, u32 insn, size_t len)
{
	unsigned long cur_dst = (unsigned long)dst;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return 0;
	if (!len)
		return ARM64_TEXT_PROTECT_HANDLED;
	if (!IS_ALIGNED(cur_dst, 4) || !IS_ALIGNED(len, 4))
		return -EINVAL;

	while (len) {
		size_t page_rem = PAGE_SIZE - (cur_dst & ~PAGE_MASK);
		size_t chunk_bytes = min3(len, page_rem,
					  (size_t)(GL2_PT_MAX_PATCH_WORDS * 4U));
		u64 words = chunk_bytes / 4U;
		int ret;

		ret = ptmon_patch_exec_call(cur_dst, (u64)insn, words,
					    words == 1 ? 0 : GL2_PT_PATCH_F_FILL);
		if (ret < 0)
			return ret;

		cur_dst += chunk_bytes;
		len -= chunk_bytes;
	}

	return ARM64_TEXT_PROTECT_HANDLED;
}

static int notrace __kprobes ptmon_tp_check_patch_batch(void *addrs[],
							const u32 insns[],
							int cnt)
{
	/*
	 * Authoritative scanning runs inside GL2_PT_OP_PATCH_EXEC on each
	 * word written during stop_machine.
	 */
	return 0;
}

static int ptmon_tp_prepare_exec(unsigned long addr, size_t len)
{
	unsigned long cur = addr & PAGE_MASK;
	unsigned long end = PAGE_ALIGN(addr + len);
	phys_addr_t run_pa = 0;
	u64 run_pages = 0;
	int ret;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return 0;

	/*
	 * Ensure no lazily unmapped writable vmalloc aliases remain before
	 * the monitor checks w_map_cnt == 0 in APPROVE_EXEC.
	 */
	vm_unmap_aliases();

	for (; cur < end; cur += PAGE_SIZE) {
		ptval_t pte = 0;
		phys_addr_t pa;

		if (!ptmon_swapper_find_l3(cur, NULL, NULL, &pte))
			return -EFAULT;

		/* Already mapped kernel-executable (already KERNEL_EXEC). */
		if (!(pte & PTE_PXN))
			continue;

		pa = __pte_to_phys(__pte(pte));
		if (run_pages && pa == run_pa + (run_pages << PAGE_SHIFT)) {
			run_pages++;
			continue;
		}

		if (run_pages) {
			ret = ptmon_approve_exec_run(run_pa, run_pages);
			if (ret)
				return ret;
		}
		run_pa = pa;
		run_pages = 1;
	}

	if (run_pages) {
		ret = ptmon_approve_exec_run(run_pa, run_pages);
		if (ret)
			return ret;
	}

	/*
	 * Return 0 so pageattr.c proceeds to clear PTE_PXN through the
	 * mediated page-table write hooks.
	 */
	return 0;
}

static void ptmon_tp_revoke_exec(unsigned long addr, size_t len)
{
	unsigned long cur = addr & PAGE_MASK;
	unsigned long end = PAGE_ALIGN(addr + len);
	bool is_init = (cur >= (unsigned long)__inittext_begin &&
			end <= (unsigned long)__inittext_end);

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return;

	raw_cpu_inc(ptmon_pg_stats.revoke_exec_calls);

	for (; cur < end; cur += PAGE_SIZE) {
		phys_addr_t pa;
		struct apple_gl2_ret ret;

		if (is_init) {
			/*
			 * .init.boot.text was marked NX before ADOPT, so it
			 * was never promoted to KERNEL_EXEC and its linear-map
			 * alias stayed RW.
			 */
			if (cur >= (unsigned long)__init_boot_text_start &&
			    cur < (unsigned long)__init_boot_text_end)
				continue;
			pa = __pa_symbol((void *)cur);
		} else {
			ptval_t pte = 0;

			if (!ptmon_swapper_find_l3(cur, NULL, NULL, &pte))
				continue;
			pa = __pte_to_phys(__pte(pte));
		}

		ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
					   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
		if (ret.rc == 0) {
			raw_cpu_inc(ptmon_pg_stats.revoke_exec_pages);
			if (is_init)
				ptmon_set_linear_pages_prot(pa, 1, false,
							    _RET_IP_);
		} else {
			pr_err_ratelimited("RETYPE(KERNEL_EXEC->ORDINARY) failed for va=%#lx pa=%pa rc=%lld\n",
					   cur, &pa, ret.rc);
		}
	}
}

static int ptmon_tp_check_exec_phys(phys_addr_t phys, size_t len)
{
	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return 0;
	return -EPERM;
}

static struct arm64_text_protect_ops apple_gl2_text_protect_ops __ro_after_init = {
	.write_insn		= ptmon_tp_write_insn,
	.write_literal_u64	= ptmon_tp_write_literal_u64,
	.copy_insn		= ptmon_tp_copy_insn,
	.set_insn		= ptmon_tp_set_insn,
	.check_patch_batch	= ptmon_tp_check_patch_batch,
	.prepare_exec		= ptmon_tp_prepare_exec,
	.revoke_exec		= ptmon_tp_revoke_exec,
	.check_exec_phys	= ptmon_tp_check_exec_phys,
};

/* --- Pre-ADOPT swapper_pg_dir RO preparation (CPU 0, IRQs masked) --- */

struct ptmon_fix_ro_ctx {
	phys_addr_t cached_l3_pa;
	phys_addr_t bm_pte_pa;
	unsigned long tables_marked;
	unsigned long exec_aliases_marked;
	unsigned long nx_pages_marked;
};

static void __ptmon_init ptmon_fix_update_l3(struct ptmon_fix_ro_ctx *ctx,
				       phys_addr_t l3_pa, unsigned int idx,
				       ptval_t clear_bits, ptval_t set_bits)
{
	pte_t *fix_pte = (pte_t *)__fix_to_virt(FIX_PTE);
	ptval_t old_val, new_val;

	if (ctx->cached_l3_pa != l3_pa) {
		__set_fixmap(FIX_PTE, l3_pa, FIXMAP_PAGE_NORMAL);
		dsb(ishst);
		flush_tlb_kernel_range(__fix_to_virt(FIX_PTE),
				       __fix_to_virt(FIX_PTE) + PAGE_SIZE);
		ctx->cached_l3_pa = l3_pa;
	}

	old_val = pte_val(READ_ONCE(fix_pte[idx]));
	if (!(old_val & PTE_VALID))
		return;
	new_val = (old_val & ~clear_bits) | set_bits;
	if (new_val != old_val)
		WRITE_ONCE(fix_pte[idx], __pte(new_val));
}

static void __ptmon_init ptmon_fix_mark_l3_ro(struct ptmon_fix_ro_ctx *ctx,
					phys_addr_t l3_pa, unsigned int idx)
{
	ptmon_fix_update_l3(ctx, l3_pa, idx, PTE_WRITE, PTE_RDONLY);
}

static void __ptmon_init ptmon_fix_mark_va_ro(struct ptmon_fix_ro_ctx *ctx,
					unsigned long va)
{
	phys_addr_t l3_pa = 0;
	unsigned int idx = 0;

	if (!ptmon_swapper_find_l3(va, &l3_pa, &idx, NULL))
		return;
	ptmon_fix_mark_l3_ro(ctx, l3_pa, idx);
}

static void __ptmon_init ptmon_fix_mark_range_nx(struct ptmon_fix_ro_ctx *ctx,
					   unsigned long start,
					   unsigned long end)
{
	unsigned long va;

	for (va = start; va < end; va += PAGE_SIZE) {
		phys_addr_t l3_pa = 0;
		unsigned int idx = 0;

		if (!ptmon_swapper_find_l3(va, &l3_pa, &idx, NULL))
			continue;
		ptmon_fix_update_l3(ctx, l3_pa, idx, PTE_WRITE,
				    PTE_RDONLY | PTE_PXN);
		ctx->nx_pages_marked++;
	}
}

static void __ptmon_init ptmon_fix_mark_table_ro(struct ptmon_fix_ro_ctx *ctx,
					   phys_addr_t tbl_pa)
{
	ptmon_fix_mark_va_ro(ctx, (unsigned long)__va(tbl_pa));
	if (tbl_pa >= __pa_symbol(_text) && tbl_pa < __pa_symbol(_end) &&
	    tbl_pa != ctx->bm_pte_pa)
		ptmon_fix_mark_va_ro(ctx, (unsigned long)__phys_to_kimg(tbl_pa));
	ctx->tables_marked++;
}

static void __ptmon_init ptmon_walk_swapper_ro(struct ptmon_fix_ro_ctx *ctx,
					 phys_addr_t tbl_pa, int level,
					 int root_lvl)
{
	ptval_t *tbl = ptmon_pa_to_kptr(tbl_pa);
	unsigned int nr = ptmon_level_entries(level, root_lvl);
	unsigned int i;

	ptmon_fix_mark_table_ro(ctx, tbl_pa);

	for (i = 0; i < nr; i++) {
		ptval_t entry = READ_ONCE(tbl[i]);

		if (!(entry & PTE_VALID))
			continue;

		if (level < ARM64_PGTABLE_LEVEL_L3) {
			if ((entry & PTE_TYPE_MASK) == PMD_TYPE_TABLE)
				ptmon_walk_swapper_ro(ctx,
						      __pte_to_phys(__pte(entry)),
						      level + 1, root_lvl);
			continue;
		}

		/*
		 * Level-3 leaf: if kernel-executable, ensure its linear-map
		 * alias (when present in RAM) is read-only before ADOPT scans
		 * and promotes it to KERNEL_EXEC.
		 */
		if ((entry & PTE_TYPE_MASK) == PTE_TYPE_PAGE &&
		    !(entry & PTE_PXN) && !(entry & PTE_USER)) {
			phys_addr_t leaf_pa = __pte_to_phys(__pte(entry));
			phys_addr_t l3_pa = 0;
			unsigned int idx = 0;

			if (ptmon_swapper_find_l3((unsigned long)__va(leaf_pa),
						  &l3_pa, &idx, NULL)) {
				ptmon_fix_mark_l3_ro(ctx, l3_pa, idx);
				ctx->exec_aliases_marked++;
			}
		}
	}
}

static int __ptmon_init ptmon_prepare_swapper_and_reserved_ro(phys_addr_t res_4k_pa,
							phys_addr_t res_64k_pa)
{
	phys_addr_t bm_pte_pa = 0, bm_pmd_pa = 0, bm_pud_pa = 0;
	phys_addr_t bm_kimg_l3_pa = 0;
	unsigned int bm_kimg_idx = 0;
	struct ptmon_fix_ro_ctx ctx = { };
	pte_t *fix_pud, *fix_pmd;
	unsigned int i;
	ptval_t bm_kimg_pte;

	if (!ptmon_swapper_find_l3(__fix_to_virt(FIX_PTE), &bm_pte_pa, NULL, NULL) ||
	    !ptmon_swapper_find_l3(__fix_to_virt(FIX_PMD), &bm_pmd_pa, NULL, NULL) ||
	    !ptmon_swapper_find_l3(__fix_to_virt(FIX_PUD), &bm_pud_pa, NULL, NULL) ||
	    bm_pte_pa != bm_pmd_pa || bm_pte_pa != bm_pud_pa) {
		pr_err("FIX_PTE/PMD/PUD do not share a single L3 table\n");
		return -EINVAL;
	}

	if (!ptmon_swapper_find_l3((unsigned long)__phys_to_kimg(bm_pte_pa),
				   &bm_kimg_l3_pa, &bm_kimg_idx, NULL)) {
		pr_err("bm_pte kernel-image mapping not found at L3\n");
		return -EINVAL;
	}

	if (!PAGE_ALIGNED((unsigned long)__unmediated_text_start) ||
	    !PAGE_ALIGNED((unsigned long)__unmediated_text_end) ||
	    !PAGE_ALIGNED((unsigned long)__hyp_text_start) ||
	    !PAGE_ALIGNED((unsigned long)__hyp_text_end) ||
	    !PAGE_ALIGNED((unsigned long)__cpuinit_text_start) ||
	    !PAGE_ALIGNED((unsigned long)__cpuinit_text_end) ||
	    !PAGE_ALIGNED((unsigned long)__init_boot_text_start) ||
	    !PAGE_ALIGNED((unsigned long)__init_boot_text_end)) {
		pr_err("pre-ADOPT NX sections are not page-aligned\n");
		return -EINVAL;
	}

	ctx.bm_pte_pa = bm_pte_pa;

	/*
	 * Pin RW fixmap views to bm_pte's kimg L3 page (FIX_PUD) and bm_pte
	 * itself (FIX_PMD) so we can mark bm_pte's kimg PTE RO and tear down
	 * our temporary fixmaps cleanly after every other table page is RO.
	 */
	__set_fixmap(FIX_PUD, bm_kimg_l3_pa, FIXMAP_PAGE_NORMAL);
	__set_fixmap(FIX_PMD, bm_pte_pa, FIXMAP_PAGE_NORMAL);
	dsb(ishst);
	flush_tlb_kernel_range(__fix_to_virt(FIX_PUD),
			       __fix_to_virt(FIX_PUD) + PAGE_SIZE);
	flush_tlb_kernel_range(__fix_to_virt(FIX_PMD),
			       __fix_to_virt(FIX_PMD) + PAGE_SIZE);

	/*
	 * Mark unmediated, hyp-stub, direct cpuinit, and pre-start_kernel
	 * boot text sections non-executable before walking swapper_pg_dir so
	 * ADOPT skips them and leaves them as ORDINARY (and keeps
	 * .init.boot.text's linear-map alias RW for free_initmem()).
	 *
	 * Latch GXF_CONFIG_EL1.EN right before .unmediated.text becomes NX so
	 * ADOPT, RETYPE(reserved), SET_PANIC_ENTRY, and ARM_CPU(0) can enter
	 * GL2 with plain genter without writing GXF_CONFIG_EL1.
	 */
	apple_gl2_gxf_hold_enable();
	ptmon_fix_mark_range_nx(&ctx, (unsigned long)__unmediated_text_start,
				(unsigned long)__unmediated_text_end);
	ptmon_fix_mark_range_nx(&ctx, (unsigned long)__hyp_text_start,
				(unsigned long)__hyp_text_end);
	ptmon_fix_mark_range_nx(&ctx, (unsigned long)__cpuinit_text_start,
				(unsigned long)__cpuinit_text_end);
	ptmon_fix_mark_range_nx(&ctx, (unsigned long)__init_boot_text_start,
				(unsigned long)__init_boot_text_end);

	/* Mark all swapper_pg_dir tables and kernel-exec linear aliases RO. */
	ptmon_walk_swapper_ro(&ctx, __pa_symbol(swapper_pg_dir),
			      arm64_pgtable_root_level(),
			      arm64_pgtable_root_level());

	/* Mark reserved user roots RO so post-ADOPT RETYPE sees w_map_cnt=0. */
	ptmon_fix_mark_va_ro(&ctx, (unsigned long)__va(__pa_symbol(reserved_pg_dir)));
	ptmon_fix_mark_va_ro(&ctx, (unsigned long)reserved_pg_dir);
	if (res_4k_pa)
		ptmon_fix_mark_va_ro(&ctx, (unsigned long)__va(res_4k_pa));
	if (res_64k_pa) {
		for (i = 0; i < (SZ_64K / PAGE_SIZE); i++)
			ptmon_fix_mark_va_ro(&ctx,
					     (unsigned long)__va(res_64k_pa +
								 ((phys_addr_t)i << PAGE_SHIFT)));
	}

	/* Clear FIX_PTE while bm_pte's kimg VA is still RW. */
	clear_fixmap(FIX_PTE);

	/* Mark bm_pte's own kimg PTE RO through FIX_PUD. */
	fix_pud = (pte_t *)__fix_to_virt(FIX_PUD);
	bm_kimg_pte = pte_val(READ_ONCE(fix_pud[bm_kimg_idx]));
	WRITE_ONCE(fix_pud[bm_kimg_idx],
		   __pte((bm_kimg_pte & ~PTE_WRITE) | PTE_RDONLY));
	dsb(ishst);

	/* Tear down FIX_PUD and FIX_PMD via FIX_PMD itself (last RW store). */
	fix_pmd = (pte_t *)__fix_to_virt(FIX_PMD);
	WRITE_ONCE(fix_pmd[pte_index(__fix_to_virt(FIX_PUD))], __pte(0));
	dsb(ishst);
	WRITE_ONCE(fix_pmd[pte_index(__fix_to_virt(FIX_PMD))], __pte(0));
	dsb(ishst);
	flush_tlb_all();
	isb();

	pr_info("pre-ADOPT RO/NX prep complete: %lu table pages, %lu kernel-exec linear aliases, %lu NX text pages\n",
		ctx.tables_marked, ctx.exec_aliases_marked,
		ctx.nx_pages_marked);
	return 0;
}

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
struct ptmon_adopt_rollback {
	void *pages[4];
	int root_lvl;
	phys_addr_t bm_pte_pa;
	phys_addr_t bm_kimg_l3_pa;
	unsigned int bm_kimg_idx;
	ptval_t bm_kimg_orig_pte;
};

static void __ptmon_init ptmon_rollback_free(struct ptmon_adopt_rollback *rb)
{
	int lvl;

	for (lvl = 0; lvl < 4; lvl++) {
		free_page((unsigned long)rb->pages[lvl]);
		rb->pages[lvl] = NULL;
	}
}

static int __ptmon_init ptmon_rollback_prepare(struct ptmon_adopt_rollback *rb)
{
	unsigned long fix_pud_va = __fix_to_virt(FIX_PUD);
	phys_addr_t tbl_pa = __pa_symbol(swapper_pg_dir);
	int root_lvl = arm64_pgtable_root_level();
	int lvl;

	memset(rb, 0, sizeof(*rb));
	rb->root_lvl = root_lvl;

	if (!ptmon_swapper_find_l3(__fix_to_virt(FIX_PTE), &rb->bm_pte_pa,
				   NULL, NULL))
		return -EINVAL;
	if (!ptmon_swapper_find_l3((unsigned long)__phys_to_kimg(rb->bm_pte_pa),
				   &rb->bm_kimg_l3_pa, &rb->bm_kimg_idx,
				   &rb->bm_kimg_orig_pte))
		return -EINVAL;

	for (lvl = root_lvl; lvl <= ARM64_PGTABLE_LEVEL_L3; lvl++) {
		rb->pages[lvl] = (void *)__get_free_page(GFP_KERNEL | __GFP_ZERO);
		if (!rb->pages[lvl]) {
			ptmon_rollback_free(rb);
			return -ENOMEM;
		}
	}

	for (lvl = root_lvl; lvl <= ARM64_PGTABLE_LEVEL_L3; lvl++) {
		unsigned int shift = PAGE_SHIFT + (3 - lvl) * PTDESC_TABLE_SHIFT;
		unsigned int nr = ptmon_level_entries(lvl, root_lvl);
		unsigned int idx = (fix_pud_va >> shift) & (nr - 1);
		ptval_t *src = ptmon_pa_to_kptr(tbl_pa);
		ptval_t *dst = (ptval_t *)rb->pages[lvl];

		memcpy(dst, src, PAGE_SIZE);
		if (lvl < ARM64_PGTABLE_LEVEL_L3) {
			ptval_t entry = READ_ONCE(src[idx]);

			if (!(entry & PTE_VALID) ||
			    (entry & PTE_TYPE_MASK) != PMD_TYPE_TABLE) {
				ptmon_rollback_free(rb);
				return -EINVAL;
			}
			tbl_pa = __pte_to_phys(__pte(entry));
			dst[idx] = __phys_to_pte_val(__pa(rb->pages[lvl + 1])) |
				   PMD_TYPE_TABLE;
		} else {
			dst[idx] = pte_val(pfn_pte(rb->bm_kimg_l3_pa >> PAGE_SHIFT,
						   FIXMAP_PAGE_NORMAL));
		}
	}

	dsb(ishst);
	return 0;
}

static void __ptmon_init ptmon_fix_mark_va_rw(struct ptmon_fix_ro_ctx *ctx,
					unsigned long va)
{
	phys_addr_t l3_pa = 0;
	unsigned int idx = 0;

	if (!ptmon_swapper_find_l3(va, &l3_pa, &idx, NULL))
		return;
	ptmon_fix_update_l3(ctx, l3_pa, idx, PTE_RDONLY, PTE_WRITE);
}

static void __ptmon_init ptmon_fix_mark_range_rx(struct ptmon_fix_ro_ctx *ctx,
					   unsigned long start,
					   unsigned long end)
{
	unsigned long va;

	for (va = start; va < end; va += PAGE_SIZE) {
		phys_addr_t l3_pa = 0;
		unsigned int idx = 0;

		if (!ptmon_swapper_find_l3(va, &l3_pa, &idx, NULL))
			continue;
		ptmon_fix_update_l3(ctx, l3_pa, idx, PTE_PXN | PTE_WRITE,
				    PTE_RDONLY);
	}
}

static void __ptmon_init ptmon_walk_swapper_rw(struct ptmon_fix_ro_ctx *ctx,
					 phys_addr_t tbl_pa, int level,
					 int root_lvl)
{
	ptval_t *tbl = ptmon_pa_to_kptr(tbl_pa);
	unsigned int nr = ptmon_level_entries(level, root_lvl);
	unsigned int i;

	ptmon_fix_mark_va_rw(ctx, (unsigned long)__va(tbl_pa));
	if (tbl_pa >= __pa_symbol(_text) && tbl_pa < __pa_symbol(_end) &&
	    tbl_pa != ctx->bm_pte_pa)
		ptmon_fix_mark_va_rw(ctx, (unsigned long)__phys_to_kimg(tbl_pa));

	for (i = 0; i < nr; i++) {
		ptval_t entry = READ_ONCE(tbl[i]);

		if (!(entry & PTE_VALID))
			continue;
		if (level < ARM64_PGTABLE_LEVEL_L3 &&
		    (entry & PTE_TYPE_MASK) == PMD_TYPE_TABLE)
			ptmon_walk_swapper_rw(ctx, __pte_to_phys(__pte(entry)),
					      level + 1, root_lvl);
	}
}

/*
 * Roll back pre-ADOPT RO/NX changes after GL2_PT_OP_ADOPT refused (before
 * anything was adopted and before ARM_CPU locked TTBR1_EL1). Temporarily
 * switches TTBR1_EL1 to the private shadow root where FIX_PUD is mapped RW
 * to restore bm_pte's kimg PTE, then restores all swapper tables, inittext
 * linear aliases, reserved roots, and NX text ranges through FIX_PTE.
 */
static void __ptmon_init ptmon_rollback_execute(struct ptmon_adopt_rollback *rb,
					  phys_addr_t res_4k_pa,
					  phys_addr_t res_64k_pa)
{
	struct ptmon_fix_ro_ctx ctx = { .bm_pte_pa = rb->bm_pte_pa };
	u64 orig_ttbr1 = read_sysreg(ttbr1_el1);
	u64 rb_ttbr1 = (orig_ttbr1 & ~(GENMASK_ULL(47, 1) | TTBRx_EL1_CnP)) |
		       ((u64)__pa(rb->pages[rb->root_lvl]) & GENMASK_ULL(47, 1));
	pte_t *fix_pud = (pte_t *)__fix_to_virt(FIX_PUD);
	unsigned long va;
	unsigned int i;

	write_sysreg(rb_ttbr1, ttbr1_el1);
	isb();
	local_flush_tlb_all();

	WRITE_ONCE(fix_pud[rb->bm_kimg_idx], __pte(rb->bm_kimg_orig_pte));
	dsb(ishst);

	write_sysreg(orig_ttbr1, ttbr1_el1);
	isb();
	local_flush_tlb_all();

	/* bm_pte is writable again; restore all swapper tables and reserved roots. */
	ptmon_walk_swapper_rw(&ctx, __pa_symbol(swapper_pg_dir),
			      arm64_pgtable_root_level(),
			      arm64_pgtable_root_level());

	/* Restore RW linear aliases of .init.text so free_initmem() can poison them. */
	for (va = (unsigned long)__inittext_begin;
	     va < (unsigned long)__inittext_end; va += PAGE_SIZE) {
		if (ptmon_swapper_find_l3(va, NULL, NULL, NULL))
			ptmon_fix_mark_va_rw(&ctx, (unsigned long)__va(__pa_symbol((void *)va)));
	}

	ptmon_fix_mark_va_rw(&ctx, (unsigned long)__va(__pa_symbol(reserved_pg_dir)));
	ptmon_fix_mark_va_rw(&ctx, (unsigned long)reserved_pg_dir);
	if (res_4k_pa)
		ptmon_fix_mark_va_rw(&ctx, (unsigned long)__va(res_4k_pa));
	if (res_64k_pa) {
		for (i = 0; i < (SZ_64K / PAGE_SIZE); i++)
			ptmon_fix_mark_va_rw(&ctx,
					     (unsigned long)__va(res_64k_pa +
								 ((phys_addr_t)i << PAGE_SHIFT)));
	}

	/* Restore RX on the isolated direct-mode and boot text sections. */
	ptmon_fix_mark_range_rx(&ctx, (unsigned long)__unmediated_text_start,
				(unsigned long)__unmediated_text_end);
	ptmon_fix_mark_range_rx(&ctx, (unsigned long)__hyp_text_start,
				(unsigned long)__hyp_text_end);
	ptmon_fix_mark_range_rx(&ctx, (unsigned long)__cpuinit_text_start,
				(unsigned long)__cpuinit_text_end);
	ptmon_fix_mark_range_rx(&ctx, (unsigned long)__init_boot_text_start,
				(unsigned long)__init_boot_text_end);

	clear_fixmap(FIX_PTE);
	dsb(ishst);
	flush_tlb_all();
	isb();

	apple_gl2_gxf_release_enable();
}
#endif /* CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG */

int __ptmon_init apple_gl2_pgtable_full_activate(u32 kern_lvl, u32 user_lvl,
					   u64 features,
					   phys_addr_t *res_4k_pa_out,
					   phys_addr_t *res_64k_pa_out,
					   s64 *adopt_rc_out,
					   u64 *adopt_detail_out)
{
	const u64 req_feats = GL2_PT_FEAT_BATCH | GL2_PT_FEAT_XCHG |
			      GL2_PT_FEAT_WRITE_RANGE | GL2_PT_FEAT_PATCH_EXEC |
			      GL2_PT_FEAT_EXEC_APPROVE |
			      GL2_PT_FEAT_EXEC_REVOKE;
	void *res_4k_va = NULL, *res_64k_va = NULL;
	phys_addr_t res_4k_pa = 0, res_64k_pa = 0;
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	struct ptmon_adopt_rollback rb = { };
	bool have_rb = false;
#endif
	unsigned long irq_flags;
	struct apple_gl2_ret ret;
	u64 adopt_flags;
	int rc;

	if (apple_gl2_ptmon_abi_version() < GL2_PT_ABI_FULL_MIN_VERSION) {
		u32 ver = apple_gl2_ptmon_abi_version();

		pr_err("monitor ABI %u.%u is older than minimum required %u.%u for full mode\n",
		       ver >> 16, ver & 0xffff,
		       GL2_PT_ABI_FULL_MIN_VERSION >> 16,
		       GL2_PT_ABI_FULL_MIN_VERSION & 0xffff);
		return -EOPNOTSUPP;
	}

	if ((features & req_feats) != req_feats) {
		pr_err("monitor missing required full-mode features (have=%#llx need=%#llx)\n",
		       features, req_feats);
		return -EOPNOTSUPP;
	}

	if (!arm64_pgtable_no_table_attrs() || !arm64_pgtable_no_cont_bit() ||
	    !arm64_pgtable_no_pmd_block() || !arm64_pgtable_no_pud_block() ||
	    !arm64_pgtable_page_sized_pgd()) {
		pr_err("full mode requires early pgtable restrictions (active=%#lx)\n",
		       arm64_pgtable_write_hooks_restrictions());
		return -EINVAL;
	}

	if (!arm64_pgtable_reserved_va(NULL)) {
		pr_err("full mode requires early reserved VA window for monitor carveout\n");
		return -EINVAL;
	}

	ptmon_full_features = features;

	/*
	 * Allocate zeroed reserved roots for 4 KiB and 64 KiB alternate user
	 * granules before locking swapper_pg_dir tables read-only.
	 */
	if (features & GL2_PT_FEAT_ALT_GRANULES) {
		res_4k_va = (void *)__get_free_page(GFP_KERNEL | __GFP_ZERO);
		res_64k_va = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO,
						      get_order(SZ_64K));
		if (!res_4k_va || !res_64k_va) {
			free_page((unsigned long)res_4k_va);
			free_pages((unsigned long)res_64k_va, get_order(SZ_64K));
			return -ENOMEM;
		}
		res_4k_pa = __pa(res_4k_va);
		res_64k_pa = __pa(res_64k_va);
	}

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (apple_gl2_ptmon_on_refuse_continue()) {
		rc = ptmon_rollback_prepare(&rb);
		if (rc) {
			pr_warn("on_refuse=continue rollback prep failed (%d); will panic on ADOPT refusal\n",
				rc);
		} else {
			have_rb = true;
		}
	}
#endif

	/*
	 * Register text-protect and pgtable-write backends while still in
	 * pass-through (ptmon_full_adopted == false) so static_branch_enable()
	 * patches kernel text before bm_pte and kernel text are locked down.
	 */
	apple_gl2_text_protect_ops.allow_refused_alternatives =
		apple_gl2_ptmon_on_refuse_continue();
	rc = arm64_text_protect_register_ops(&apple_gl2_text_protect_ops);
	if (rc) {
		pr_err("arm64_text_protect_register_ops failed (%d)\n", rc);
		goto err_free;
	}

	rc = arm64_pgtable_write_hooks_register(&apple_gl2_pgtable_ops);
	if (rc) {
		pr_err("arm64_pgtable_write_hooks_register failed (%d)\n", rc);
		goto err_free;
	}

	local_irq_save(irq_flags);
	rc = ptmon_prepare_swapper_and_reserved_ro(res_4k_pa, res_64k_pa);
	if (rc) {
		local_irq_restore(irq_flags);
		goto err_free;
	}

	adopt_flags = ((u64)kern_lvl & GL2_PT_ADOPT_LEVEL_MASK) |
		      GL2_PT_ADOPT_KERNEL |
		      GL2_PT_ADOPT_PIN_ROOT |
		      GL2_PT_ADOPT_ALLOW_MONITOR_GL;
	ret = apple_gl2_ptmon_call(GL2_PT_OP_ADOPT,
				   __pa_symbol(swapper_pg_dir),
				   adopt_flags, 0, 0, 0);
	if (adopt_rc_out)
		*adopt_rc_out = ret.rc;
	if (adopt_detail_out)
		*adopt_detail_out = ret.val;
	if (ret.rc != 0) {
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
		if (have_rb) {
			ptmon_rollback_execute(&rb, res_4k_pa, res_64k_pa);
			local_irq_restore(irq_flags);
			ptmon_rollback_free(&rb);
			pr_err("GL2_PT_OP_ADOPT refused (rc=%lld val=%#llx root=%#llx flags=%#llx); rolled back to unmediated boot (on_refuse=continue)\n",
			       ret.rc, ret.val, (u64)__pa_symbol(swapper_pg_dir),
			       adopt_flags);
			rc = (int)ret.rc;
			goto err_free;
		}
#endif
		local_irq_restore(irq_flags);
		panic("apple_gl2_ptmon: GL2_PT_OP_ADOPT failed (rc=%lld val=%#llx root=%#llx flags=%#llx)",
		      ret.rc, ret.val, (u64)__pa_symbol(swapper_pg_dir),
		      adopt_flags);
	}

	WRITE_ONCE(ptmon_full_adopted, true);
	smp_wmb();
	local_irq_restore(irq_flags);

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (have_rb)
		ptmon_rollback_free(&rb);
#endif

	/*
	 * Retype reserved user roots before ARM_CPU(0) so TTBR0_EL1 (which
	 * points to reserved_pg_dir) is a valid typed user root, and so 4K/64K
	 * reserved switches have matching typed roots ready.
	 */
	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE,
				   __pa_symbol(reserved_pg_dir),
				   GL2_PT_FRAME_PT, (u64)user_lvl,
				   GL2_PT_RETYPE_IS_ROOT, 0);
	if (ret.rc != 0)
		panic("apple_gl2_ptmon: RETYPE(reserved_pg_dir) failed (%lld)",
		      ret.rc);

	if (res_4k_pa) {
		ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)res_4k_pa,
					   GL2_PT_FRAME_USER_4K_PT, 0,
					   GL2_PT_RETYPE_IS_ROOT, 0);
		if (ret.rc != 0)
			panic("apple_gl2_ptmon: RETYPE(reserved_4k_pg_dir) failed (%lld)",
			      ret.rc);
	}

	if (res_64k_pa) {
		ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)res_64k_pa,
					   GL2_PT_FRAME_USER_64K_PT, 1,
					   GL2_PT_RETYPE_IS_ROOT, 0);
		if (ret.rc != 0)
			panic("apple_gl2_ptmon: RETYPE(reserved_64k_pg_dir) failed (%lld)",
			      ret.rc);
	}

	if (res_4k_pa_out)
		*res_4k_pa_out = res_4k_pa;
	if (res_64k_pa_out)
		*res_64k_pa_out = res_64k_pa;

	return 0;

err_free:
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (have_rb)
		ptmon_rollback_free(&rb);
#endif
	free_page((unsigned long)res_4k_va);
	free_pages((unsigned long)res_64k_va, get_order(SZ_64K));
	return rc;
}

bool apple_gl2_pgtable_is_adopted(void)
{
	return READ_ONCE(ptmon_full_adopted);
}

void apple_gl2_pgtable_read_stats(struct apple_gl2_pgtable_stats *total)
{
	int cpu;

	memset(total, 0, sizeof(*total));
	for_each_possible_cpu(cpu) {
		const struct apple_gl2_pgtable_stats *s =
			per_cpu_ptr(&ptmon_pg_stats, cpu);

		total->write_entry_calls += READ_ONCE(s->write_entry_calls);
		total->xchg_entry_calls += READ_ONCE(s->xchg_entry_calls);
		total->cmpxchg_entry_calls += READ_ONCE(s->cmpxchg_entry_calls);
		total->write_range_calls += READ_ONCE(s->write_range_calls);
		total->write_range_entries += READ_ONCE(s->write_range_entries);
		total->clear_range_calls += READ_ONCE(s->clear_range_calls);
		total->clear_range_entries += READ_ONCE(s->clear_range_entries);
		total->wrprotect_range_calls += READ_ONCE(s->wrprotect_range_calls);
		total->wrprotect_range_entries += READ_ONCE(s->wrprotect_range_entries);
		total->write_batch_calls += READ_ONCE(s->write_batch_calls);
		total->write_batch_entries += READ_ONCE(s->write_batch_entries);
		total->write_batch_range_coalesced += READ_ONCE(s->write_batch_range_coalesced);
		total->write_batch_mon_batches += READ_ONCE(s->write_batch_mon_batches);
		total->clear_batch_calls += READ_ONCE(s->clear_batch_calls);
		total->clear_batch_entries += READ_ONCE(s->clear_batch_entries);
		total->clear_batch_range_calls += READ_ONCE(s->clear_batch_range_calls);
		total->clear_batch_xchg_fallbacks += READ_ONCE(s->clear_batch_xchg_fallbacks);
		total->table_alloc_calls += READ_ONCE(s->table_alloc_calls);
		total->table_free_calls += READ_ONCE(s->table_free_calls);
		total->approve_exec_calls += READ_ONCE(s->approve_exec_calls);
		total->approve_exec_pages += READ_ONCE(s->approve_exec_pages);
		total->revoke_exec_calls += READ_ONCE(s->revoke_exec_calls);
		total->revoke_exec_pages += READ_ONCE(s->revoke_exec_pages);
		total->patch_exec_calls += READ_ONCE(s->patch_exec_calls);
		total->patch_exec_words += READ_ONCE(s->patch_exec_words);
	}
}

#else /* !(CONFIG_ARM64_PGTABLE_WRITE_HOOKS && CONFIG_ARM64_TEXT_PROTECT) */

int __ptmon_init apple_gl2_pgtable_full_activate(u32 kern_lvl, u32 user_lvl,
					   u64 features,
					   phys_addr_t *res_4k_pa_out,
					   phys_addr_t *res_64k_pa_out,
					   s64 *adopt_rc_out,
					   u64 *adopt_detail_out)
{
	return -EOPNOTSUPP;
}

bool apple_gl2_pgtable_is_adopted(void)
{
	return false;
}

void apple_gl2_pgtable_read_stats(struct apple_gl2_pgtable_stats *total)
{
	memset(total, 0, sizeof(*total));
}

#endif
