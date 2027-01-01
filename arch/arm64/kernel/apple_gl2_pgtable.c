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
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
#include <linux/cpu.h>
#include <linux/hash.h>
#endif
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/kprobes.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#ifdef CONFIG_OF
#include <linux/of.h>
#include <linux/of_address.h>
#endif
#include <linux/percpu.h>
#include <linux/printk.h>
#include <linux/processor.h>
#include <linux/set_memory.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/apple_sprr.h>
#include <asm/arch_timer.h>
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

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
#define ptmon_dbg_now()		__arch_counter_get_cntvct()
#define ptmon_dbg_add(field, v)	raw_cpu_add(ptmon_pg_stats.field, (v))
#define ptmon_dbg_inc(field)	raw_cpu_inc(ptmon_pg_stats.field)

#define PTMON_WE_SITE_BITS	8U
#define PTMON_WE_SITE_SLOTS	BIT(PTMON_WE_SITE_BITS)

struct ptmon_we_pcpu {
	struct apple_gl2_ptmon_we_site slots[PTMON_WE_SITE_SLOTS];
	u64 overflow_calls;
	u64 overflow_ticks;
	u64 kind_calls[PTMON_WE_NR_KINDS];
	u64 kind_ticks[PTMON_WE_NR_KINDS];
};

static DEFINE_PER_CPU(struct ptmon_we_pcpu, ptmon_we_sites);

static void ptmon_record_we_site(unsigned long caller, int level,
				 enum apple_gl2_ptmon_we_kind kind, u64 dt)
{
	unsigned long flags;
	unsigned long key_ip = caller ? caller : 1UL;
	u64 key = (u64)key_ip ^ ((u64)(u8)level << 48) ^ ((u64)kind << 56);
	unsigned int idx = hash_64(key, PTMON_WE_SITE_BITS);
	struct ptmon_we_pcpu *tbl;
	unsigned int probe;

	local_irq_save(flags);
	tbl = this_cpu_ptr(&ptmon_we_sites);
	if (kind < PTMON_WE_NR_KINDS) {
		tbl->kind_calls[kind]++;
		tbl->kind_ticks[kind] += dt;
	}
	for (probe = 0; probe < PTMON_WE_SITE_SLOTS; probe++) {
		struct apple_gl2_ptmon_we_site *e =
			&tbl->slots[(idx + probe) & (PTMON_WE_SITE_SLOTS - 1)];

		if (!e->ip) {
			e->level = (s8)level;
			e->kind = (u8)kind;
			e->calls = 1;
			e->ticks = dt;
			smp_wmb();
			WRITE_ONCE(e->ip, key_ip);
			local_irq_restore(flags);
			return;
		}
		if (e->ip == key_ip && e->level == (s8)level &&
		    e->kind == (u8)kind) {
			e->calls++;
			e->ticks += dt;
			local_irq_restore(flags);
			return;
		}
	}
	tbl->overflow_calls++;
	tbl->overflow_ticks += dt;
	local_irq_restore(flags);
}
#else
#define ptmon_dbg_now()		0ULL
#define ptmon_dbg_add(field, v)	do { (void)(v); } while (0)
#define ptmon_dbg_inc(field)	do { } while (0)
static inline void ptmon_record_we_site(unsigned long caller, int level,
					unsigned int kind, u64 dt)
{
}
#define PTMON_WE_DIRECT		0U
#define PTMON_WE_BATCH1		1U
#define PTMON_WE_LIN_RO		2U
#define PTMON_WE_LIN_RW		3U
#endif

/*
 * Static BSS staging buffers addressed by __pa_symbol(). Never use
 * DEFINE_PER_CPU() here: per-CPU allocations live in vmalloc space, while
 * WRITE_BATCH and PATCH_EXEC(RANGE) require contiguous physical RAM.
 */
static struct gl2_pt_batch_entry ptmon_batch_buf[GL2_PT_MAX_CPUS][GL2_PT_MAX_BATCH] __aligned(64);
static u32 ptmon_patch_buf[GL2_PT_MAX_CPUS][GL2_PT_MAX_PATCH_WORDS] __aligned(64);

/* --- Lockless swapper_pg_dir helpers --- */

static inline ptval_t *notrace __kprobes ptmon_pa_to_kptr(phys_addr_t pa)
{
	if (pa >= __pa_symbol(_text) && pa < __pa_symbol(_end))
		return (ptval_t *)__phys_to_kimg(pa);
	return (ptval_t *)__va(pa);
}

static inline unsigned int notrace __kprobes ptmon_level_entries(int lvl,
								 int root_lvl)
{
	unsigned int shift = PAGE_SHIFT + (3 - lvl) * PTDESC_TABLE_SHIFT;
	unsigned int bits = (lvl == root_lvl) ?
			    (vabits_actual - shift) : PTDESC_TABLE_SHIFT;

	return 1U << bits;
}

static bool notrace __kprobes ptmon_swapper_find_l3_slot(unsigned long va,
							 phys_addr_t *l3_pa_out,
							 unsigned int *idx_out,
							 ptval_t *pte_out)
{
	int root_lvl = arm64_pgtable_root_level();
	phys_addr_t tbl_pa = __pa_symbol(swapper_pg_dir);
	int lvl;

	if (root_lvl < ARM64_PGTABLE_LEVEL_L0 ||
	    root_lvl > ARM64_PGTABLE_LEVEL_L2)
		return false;

	for (lvl = root_lvl; lvl <= ARM64_PGTABLE_LEVEL_L3; lvl++) {
		unsigned int shift = PAGE_SHIFT + (3 - lvl) * PTDESC_TABLE_SHIFT;
		unsigned int nr = ptmon_level_entries(lvl, root_lvl);
		unsigned int idx = (va >> shift) & (nr - 1);
		ptval_t *tbl = ptmon_pa_to_kptr(tbl_pa);
		ptval_t entry = READ_ONCE(tbl[idx]);

		if (lvl == ARM64_PGTABLE_LEVEL_L3) {
			if (l3_pa_out)
				*l3_pa_out = tbl_pa;
			if (idx_out)
				*idx_out = idx;
			if (pte_out)
				*pte_out = entry;
			return true;
		}

		if (!(entry & PTE_VALID) ||
		    (entry & PTE_TYPE_MASK) != PMD_TYPE_TABLE)
			return false;
		tbl_pa = __pte_to_phys(__pte(entry));
	}

	return false;
}

static bool notrace __kprobes ptmon_swapper_find_l3(unsigned long va,
						    phys_addr_t *l3_pa_out,
						    unsigned int *idx_out,
						    ptval_t *pte_out)
{
	ptval_t pte = 0;

	if (!ptmon_swapper_find_l3_slot(va, l3_pa_out, idx_out, &pte))
		return false;
	if (!(pte & PTE_VALID) || (pte & PTE_TYPE_MASK) != PTE_TYPE_PAGE)
		return false;
	if (pte_out)
		*pte_out = pte;
	return true;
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
		u64 tw = ptmon_dbg_now();

		ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY, e->table_pa,
					   e->index, e->new_pte,
					   e->expected_level, 0);
		ptmon_record_we_site(caller, (int)e->expected_level,
				     PTMON_WE_BATCH1, ptmon_dbg_now() - tw);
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

	{
		u64 tw = ptmon_dbg_now();

		ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY, table_pa, idx,
					   val, (u64)level, 0);
		ptmon_record_we_site(caller, level, PTMON_WE_DIRECT,
				     ptmon_dbg_now() - tw);
	}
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
	u64 t_total, mon_ticks = 0;

	if (unlikely(!nr))
		return;

	if (unlikely(!READ_ONCE(ptmon_full_adopted))) {
		for (i = 0; i < nr; i++)
			old_vals[i] = xchg(slot + i, 0);
		return;
	}

	t_total = ptmon_dbg_now();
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
			u64 tm = ptmon_dbg_now();

			raw_cpu_inc(ptmon_pg_stats.clear_batch_range_calls);
			ptmon_mon_write_range(table_pa, idx + done, chunk,
					      0, 0, level, GL2_PT_RANGE_CLEAR,
					      caller);
			mon_ticks += ptmon_dbg_now() - tm;
			done += chunk;
		}
		ptmon_dbg_add(clear_batch_mon_ticks, mon_ticks);
		ptmon_dbg_add(clear_batch_total_ticks,
			      ptmon_dbg_now() - t_total);
		return;
	}

	/*
	 * Rare case: TCR_EL1.HA is enabled and at least one live entry lacks
	 * PTE_AF, so fall back to atomic per-slot XCHG_ENTRY to avoid losing
	 * an asynchronous hardware access update.
	 */
	raw_cpu_inc(ptmon_pg_stats.clear_batch_xchg_fallbacks);
	for (i = 0; i < nr; i++) {
		u64 tm = ptmon_dbg_now();

		old_vals[i] = ptmon_pt_xchg_entry(slot + i, 0, level, caller);
		mon_ticks += ptmon_dbg_now() - tm;
	}
	ptmon_dbg_add(clear_batch_mon_ticks, mon_ticks);
	ptmon_dbg_add(clear_batch_total_ticks, ptmon_dbg_now() - t_total);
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

static inline bool ptmon_prefer_write_range(unsigned int run,
					    unsigned int pending,
					    unsigned int next_i,
					    unsigned int nr)
{
	if (run < 2)
		return false;
	if (run >= 4)
		return true;
	if (pending == 0 && next_i == nr)
		return true;
	return pending + run > GL2_PT_MAX_BATCH;
}

/*
 * copy_pte_range() interleaves WRPROTECT(src_pte) and WRITE(dst_pte) entries
 * targeting two distinct L3 page tables. When every WRPROTECT targets one
 * host page / table and every WRITE targets a strictly disjoint host page /
 * table, partition the indices so all WRPROTECTs execute first (coalescing
 * into WRITE_RANGE(CHPROT)) followed by all WRITEs (coalescing contiguous
 * runs into WRITE_RANGE(SET) and packing the rest into WRITE_BATCH).
 * Relative program order within each table is preserved.
 */
static bool ptmon_batch_try_partition_cow(
		const struct arm64_pgtable_batch_entry *entries,
		unsigned int nr, u8 *order)
{
	unsigned long wrp_page = 0, wr_page = 0;
	u64 wrp_tbl = 0, wr_tbl = 0;
	unsigned int n_wrp = 0, n_wr = 0, i, out_wrp = 0, out_wr;
	bool saw_interleave = false, last_was_wr = false;

	if (nr < 4 || nr > ARM64_PGTABLE_BATCH_MAX)
		return false;

	for (i = 0; i < nr; i++) {
		const struct arm64_pgtable_batch_entry *e = &entries[i];
		unsigned long page = (unsigned long)e->slot & PAGE_MASK;

		if (e->level != ARM64_PGTABLE_LEVEL_L3)
			return false;

		if (e->op == ARM64_PGTABLE_BATCH_WRPROTECT) {
			if (!n_wrp) {
				u32 idx;

				wrp_page = page;
				ptmon_slot_to_table_pa_idx(e->slot, &wrp_tbl,
							   &idx);
			} else if (page != wrp_page) {
				return false;
			}
			if (last_was_wr)
				saw_interleave = true;
			last_was_wr = false;
			n_wrp++;
		} else if (e->op == ARM64_PGTABLE_BATCH_WRITE) {
			if (!n_wr) {
				u32 idx;

				wr_page = page;
				ptmon_slot_to_table_pa_idx(e->slot, &wr_tbl,
							   &idx);
			} else if (page != wr_page) {
				return false;
			}
			last_was_wr = true;
			n_wr++;
		} else {
			return false;
		}
	}

	if (!saw_interleave || n_wrp < 2 || !n_wr ||
	    wrp_page == wr_page || wrp_tbl == wr_tbl)
		return false;

	out_wr = n_wrp;
	for (i = 0; i < nr; i++) {
		if (entries[i].op == ARM64_PGTABLE_BATCH_WRPROTECT)
			order[out_wrp++] = (u8)i;
		else
			order[out_wr++] = (u8)i;
	}
	return true;
}

static void ptmon_pt_write_batch(const struct arm64_pgtable_batch_entry *entries,
				 unsigned int nr, unsigned long caller)
{
	bool hw_af = !!(read_sysreg(tcr_el1) & TCR_HA);
	u8 order[ARM64_PGTABLE_BATCH_MAX];
	bool reordered;
	unsigned long irq_flags;
	unsigned int cpu, i = 0;
	u32 pending = 0;
	u64 t_total, mon_ticks = 0;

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

	t_total = ptmon_dbg_now();
	raw_cpu_inc(ptmon_pg_stats.write_batch_calls);
	raw_cpu_add(ptmon_pg_stats.write_batch_entries, nr);

	reordered = ptmon_batch_try_partition_cow(entries, nr, order);

	local_irq_save(irq_flags);
	cpu = raw_smp_processor_id();
	if (unlikely(cpu >= GL2_PT_MAX_CPUS))
		panic("apple_gl2_ptmon: write_batch on CPU%u >= %u",
		      cpu, GL2_PT_MAX_CPUS);

	while (i < nr) {
		const struct arm64_pgtable_batch_entry *e =
			&entries[reordered ? order[i] : i];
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
				const struct arm64_pgtable_batch_entry *ne =
					&entries[reordered ? order[i + run] : (i + run)];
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

			if (ptmon_prefer_write_range(run, pending, i + run, nr)) {
				u64 set_mask = PTE_RDONLY |
					       (need_dirty ? PTE_DIRTY : 0ULL);
				u64 tm = ptmon_dbg_now();

				ptmon_mon_flush_batch_buf(cpu, pending, caller);
				pending = 0;
				raw_cpu_inc(ptmon_pg_stats.write_batch_range_coalesced);
				ptmon_mon_write_range(table_pa, idx, run,
						      PTE_WRITE, set_mask,
						      e->level,
						      GL2_PT_RANGE_CHPROT,
						      caller);
				mon_ticks += ptmon_dbg_now() - tm;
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
				u64 tm = ptmon_dbg_now();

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
				mon_ticks += ptmon_dbg_now() - tm;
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
			if (i + 1 < nr) {
				const struct arm64_pgtable_batch_entry *ne1 =
					&entries[reordered ? order[i + 1] : (i + 1)];

				if (ne1->op == ARM64_PGTABLE_BATCH_WRITE &&
				    ne1->level == e->level) {
					u64 step = 0, prev_val = val;
					unsigned int run = 1;
					bool have_step = false;

					while (i + run < nr && run < GL2_PT_MAX_RANGE) {
						const struct arm64_pgtable_batch_entry *ne =
							&entries[reordered ? order[i + run] : (i + run)];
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

					if (ptmon_prefer_write_range(run, pending, i + run, nr)) {
						u64 tm = ptmon_dbg_now();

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
						mon_ticks += ptmon_dbg_now() - tm;
						i += run;
						continue;
					}
				}
			}
		}

		ptmon_batch_buf[cpu][pending].table_pa = table_pa;
		ptmon_batch_buf[cpu][pending].new_pte = val;
		ptmon_batch_buf[cpu][pending].index = idx;
		ptmon_batch_buf[cpu][pending].expected_level = (u32)e->level;
		pending++;

		if (pending == GL2_PT_MAX_BATCH) {
			u64 tm = ptmon_dbg_now();

			ptmon_mon_flush_batch_buf(cpu, pending, caller);
			mon_ticks += ptmon_dbg_now() - tm;
			pending = 0;
		}
		i++;
	}

	if (pending) {
		u64 tm = ptmon_dbg_now();

		ptmon_mon_flush_batch_buf(cpu, pending, caller);
		mon_ticks += ptmon_dbg_now() - tm;
	}
	local_irq_restore(irq_flags);
	ptmon_dbg_add(write_batch_mon_ticks, mon_ticks);
	ptmon_dbg_add(write_batch_total_ticks, ptmon_dbg_now() - t_total);
}

/* --- Linear-map RO/RW helper for table_alloc / table_free --- */

static void ptmon_set_linear_pages_prot(phys_addr_t pa, unsigned int npages,
					bool ro, unsigned long caller)
{
	unsigned long va_start = (unsigned long)__va(pa);
	unsigned int i = 0;
	u64 walk_ticks = 0, mon_ticks = 0, t_tlbi;

	while (i < npages) {
		unsigned long va = va_start + ((unsigned long)i << PAGE_SHIFT);
		phys_addr_t l3_pa = 0;
		unsigned int idx = 0;
		ptval_t pte = 0;
		unsigned int run = 1;
		u64 t0 = ptmon_dbg_now();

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
			u64 tm = ptmon_dbg_now();

			walk_ticks += tm - t0;
			ptmon_mon_write_range((u64)l3_pa, idx, run, clr, set,
					      ARM64_PGTABLE_LEVEL_L3,
					      GL2_PT_RANGE_CHPROT, caller);
			mon_ticks += ptmon_dbg_now() - tm;
		} else {
			ptval_t new_pte = ro ?
					  ((pte & ~PTE_WRITE) | PTE_RDONLY) :
					  ((pte & ~PTE_RDONLY) | PTE_WRITE);

			if (new_pte != pte) {
				struct apple_gl2_ret ret;
				u64 tm = ptmon_dbg_now();
				u64 dt;

				walk_ticks += tm - t0;
				ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY,
							   (u64)l3_pa, idx,
							   new_pte,
							   ARM64_PGTABLE_LEVEL_L3,
							   0);
				dt = ptmon_dbg_now() - tm;
				mon_ticks += dt;
				ptmon_record_we_site(caller,
						     ARM64_PGTABLE_LEVEL_L3,
						     ro ? PTMON_WE_LIN_RO :
							  PTMON_WE_LIN_RW,
						     dt);
				if (unlikely(ret.rc < 0))
					ptmon_pt_fail_closed("WRITE_ENTRY(lin)",
							     ret.rc, (u64)l3_pa,
							     idx,
							     ARM64_PGTABLE_LEVEL_L3,
							     new_pte, caller);
			} else {
				walk_ticks += ptmon_dbg_now() - t0;
			}
		}

		i += run;
	}

	ptmon_dbg_add(lin_prot_walk_ticks, walk_ticks);
	ptmon_dbg_add(lin_prot_mon_ticks, mon_ticks);

	t_tlbi = ptmon_dbg_now();
	flush_tlb_kernel_range(va_start, va_start + ((unsigned long)npages << PAGE_SHIFT));
	ptmon_dbg_add(lin_tlbi_ticks, ptmon_dbg_now() - t_tlbi);
	ptmon_dbg_inc(lin_tlbi_calls);
}

static void ptmon_pt_table_alloc(phys_addr_t pa, unsigned int order, int level,
				 unsigned int flags, unsigned long caller)
{
	unsigned int npages = 1U << order;
	struct apple_gl2_ret ret;
	u64 t_retype;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return;

	raw_cpu_inc(ptmon_pg_stats.table_alloc_calls);
	ptmon_set_linear_pages_prot(pa, npages, true, caller);

	t_retype = ptmon_dbg_now();
	if (flags & ARM64_PGTABLE_ALLOC_4K) {
		if (flags & ARM64_PGTABLE_ALLOC_ROOT) {
			ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
						   GL2_PT_FRAME_USER_4K_PT,
						   (u64)level,
						   GL2_PT_RETYPE_IS_ROOT, 0);
			ptmon_dbg_add(table_alloc_retype_ticks,
				      ptmon_dbg_now() - t_retype);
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
			ptmon_dbg_add(table_alloc_retype_ticks,
				      ptmon_dbg_now() - t_retype);
		}
		return;
	}

	if (flags & ARM64_PGTABLE_ALLOC_64K) {
		u64 rflags = (flags & ARM64_PGTABLE_ALLOC_ROOT) ?
			     GL2_PT_RETYPE_IS_ROOT : 0;

		ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
					   GL2_PT_FRAME_USER_64K_PT,
					   (u64)level, rflags, 0);
		ptmon_dbg_add(table_alloc_retype_ticks,
			      ptmon_dbg_now() - t_retype);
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
		ptmon_dbg_add(table_alloc_retype_ticks,
			      ptmon_dbg_now() - t_retype);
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
	u64 t_retype;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return;

	raw_cpu_inc(ptmon_pg_stats.table_free_calls);

	t_retype = ptmon_dbg_now();
	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
	ptmon_dbg_add(table_free_retype_ticks, ptmon_dbg_now() - t_retype);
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
	u64 t_retype;

	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return;

	t_retype = ptmon_dbg_now();
	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
	ptmon_dbg_add(table_free_retype_ticks, ptmon_dbg_now() - t_retype);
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
	.devmem_allowed		= apple_gl2_ptmon_devmem_allowed,
	.user_pfn_allowed	= apple_gl2_ptmon_user_pfn_allowed,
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

static inline bool notrace ptmon_span_in_section(unsigned long addr, size_t len,
						 const void *start,
						 const void *end)
{
	unsigned long s = (unsigned long)start;
	unsigned long e = (unsigned long)end;

	return addr >= s && len <= e - s && addr - s <= (e - s) - len;
}

/*
 * Sections marked non-executable before ADOPT (.unmediated.text, .hyp.text,
 * .cpuinit.text, .init.boot.text) remain ORDINARY frames and can never execute
 * again under full mode. Runtime code patchers (alternatives, jump labels,
 * static calls) may still visit sites inside them; skip those dead sites
 * cleanly instead of asking GL2_PT_OP_PATCH_EXEC to patch non-executable data.
 */
static bool notrace __kprobes ptmon_range_in_pre_adopt_nx(unsigned long addr,
							  size_t len)
{
	return ptmon_span_in_section(addr, len, __unmediated_text_start,
				     __unmediated_text_end) ||
	       ptmon_span_in_section(addr, len, __hyp_text_start,
				     __hyp_text_end) ||
	       ptmon_span_in_section(addr, len, __cpuinit_text_start,
				     __cpuinit_text_end) ||
	       ptmon_span_in_section(addr, len, __init_boot_text_start,
				     __init_boot_text_end);
}

/*
 * Module text allocated via execmem starts as writable, non-executable
 * ORDINARY pages. Under CONFIG_FTRACE, ftrace_module_init() patches call sites
 * into NOPs before complete_formation() promotes those pages via APPROVE_EXEC.
 * Allow the standard patch_map writer to handle strictly RW+NX pages outside
 * the core kernel image; APPROVE_EXEC still scans and seals their final
 * instructions before making them executable.
 */
static bool notrace __kprobes ptmon_range_is_unformed_rw_nx(unsigned long addr,
							    size_t len)
{
	unsigned long cur, end;

	if (!len || addr > ULONG_MAX - len)
		return false;
	if (!is_ttbr1_addr(addr) || !is_ttbr1_addr(addr + len - 1))
		return false;
	if (addr < (unsigned long)_end && addr + len > (unsigned long)_text)
		return false;

	cur = addr & PAGE_MASK;
	end = PAGE_ALIGN(addr + len);
	if (end <= cur)
		return false;
	if (!is_vmalloc_or_module_addr((void *)cur) ||
	    !is_vmalloc_or_module_addr((void *)(end - 1)))
		return false;

	for (; cur < end; cur += PAGE_SIZE) {
		ptval_t pte = 0;

		if (!is_ttbr1_addr(cur) ||
		    !is_vmalloc_or_module_addr((void *)cur))
			return false;
		if (!ptmon_swapper_find_l3(cur, NULL, NULL, &pte))
			return false;
		if (!(pte & PTE_PXN) || !(pte & PTE_UXN) ||
		    (pte & PTE_USER) || (pte & PTE_RDONLY))
			return false;
	}

	return true;
}

static int notrace __kprobes ptmon_tp_write_insn(void *addr, u32 insn)
{
	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return 0;

	if (unlikely(ptmon_range_in_pre_adopt_nx((unsigned long)addr,
						 sizeof(u32)))) {
		raw_cpu_inc(ptmon_pg_stats.nx_skipped_patches);
		return ARM64_TEXT_PROTECT_HANDLED;
	}

	if (unlikely(ptmon_range_is_unformed_rw_nx((unsigned long)addr,
						   sizeof(u32)))) {
		raw_cpu_inc(ptmon_pg_stats.unformed_rw_nx_patches);
		return 0;
	}

	return ptmon_patch_exec_call((u64)addr, (u64)insn, 1, 0);
}

static int notrace __kprobes ptmon_tp_write_literal_u64(void *addr, u64 val)
{
	if (unlikely(!READ_ONCE(ptmon_full_adopted)))
		return 0;

	if (unlikely(ptmon_range_in_pre_adopt_nx((unsigned long)addr,
						 sizeof(u64)))) {
		raw_cpu_inc(ptmon_pg_stats.nx_skipped_patches);
		return ARM64_TEXT_PROTECT_HANDLED;
	}

	if (unlikely(ptmon_range_is_unformed_rw_nx((unsigned long)addr,
						   sizeof(u64)))) {
		raw_cpu_inc(ptmon_pg_stats.unformed_rw_nx_patches);
		return 0;
	}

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
	if (unlikely(ptmon_range_in_pre_adopt_nx(cur_dst, len))) {
		raw_cpu_inc(ptmon_pg_stats.nx_skipped_patches);
		return ARM64_TEXT_PROTECT_HANDLED;
	}
	if (unlikely(ptmon_range_is_unformed_rw_nx(cur_dst, len))) {
		raw_cpu_inc(ptmon_pg_stats.unformed_rw_nx_patches);
		return 0;
	}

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
	if (unlikely(ptmon_range_in_pre_adopt_nx(cur_dst, len))) {
		raw_cpu_inc(ptmon_pg_stats.nx_skipped_patches);
		return ARM64_TEXT_PROTECT_HANDLED;
	}
	if (unlikely(ptmon_range_is_unformed_rw_nx(cur_dst, len))) {
		raw_cpu_inc(ptmon_pg_stats.unformed_rw_nx_patches);
		return 0;
	}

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

/* --- Pre-ADOPT swapper_pg_dir audit, RO prep, and unconditional undo --- */

#define PTMON_TABLE_FORBID_MASK	(GENMASK_ULL(63, 59) | GENMASK_ULL(49, 48))

struct ptmon_fixmap_pair {
	enum fixed_addresses work_slot;
	enum fixed_addresses teardown_slot;
	phys_addr_t shared_l3_pa;
	unsigned int work_idx;
	unsigned int teardown_idx;
	phys_addr_t kimg_l3_pa;
	unsigned int kimg_idx;
	ptval_t kimg_orig_pte;
	unsigned int distinct_l3;
};

struct ptmon_fix_ro_ctx {
	enum fixed_addresses work_slot;
	phys_addr_t cached_l3_pa;
	phys_addr_t shared_l3_pa;
	unsigned long tables_marked;
	unsigned long exec_aliases_marked;
	unsigned long nx_pages_marked;
};

static bool __ptmon_init ptmon_va_in_pre_adopt_nx(unsigned long va)
{
	return ptmon_range_in_pre_adopt_nx(va, 1);
}

/*
 * Find two idle fixmap slots in {FIX_PTE..FIX_PGD} that share a single L3
 * table page. Even when the five page-table fixmap slots straddle a PMD_SIZE
 * boundary across two bm_pte[] L3 tables, at least three of the five slots
 * live in one L3 table, so an idle same-L3 pair exists while every other
 * bm_pte[] L3 table is marked RO normally during the swapper walk.
 */
static int __ptmon_init ptmon_find_fixmap_pair(struct ptmon_fixmap_pair *fp)
{
	static const enum fixed_addresses cands[] = {
		FIX_PTE, FIX_PMD, FIX_PUD, FIX_P4D, FIX_PGD,
	};
	phys_addr_t l3_pa[ARRAY_SIZE(cands)] = { };
	unsigned int idx[ARRAY_SIZE(cands)] = { };
	ptval_t pte[ARRAY_SIZE(cands)] = { };
	bool usable[ARRAY_SIZE(cands)] = { };
	unsigned int i, j, distinct = 0;

	memset(fp, 0, sizeof(*fp));

	for (i = 0; i < ARRAY_SIZE(cands); i++) {
		unsigned long va = __fix_to_virt(cands[i]);
		bool found = ptmon_swapper_find_l3_slot(va, &l3_pa[i],
							&idx[i], &pte[i]);

		if (found) {
			bool seen = false;

			for (j = 0; j < i; j++) {
				if (l3_pa[j] == l3_pa[i]) {
					seen = true;
					break;
				}
			}
			if (!seen)
				distinct++;
			if (!(pte[i] & PTE_VALID))
				usable[i] = true;
		}
	}

	fp->distinct_l3 = distinct;

	for (i = 0; i < ARRAY_SIZE(cands); i++) {
		if (!usable[i])
			continue;
		for (j = i + 1; j < ARRAY_SIZE(cands); j++) {
			if (!usable[j] || l3_pa[i] != l3_pa[j] ||
			    idx[i] == idx[j])
				continue;
			fp->work_slot = cands[i];
			fp->teardown_slot = cands[j];
			fp->shared_l3_pa = l3_pa[i];
			fp->work_idx = idx[i];
			fp->teardown_idx = idx[j];
			goto found_pair;
		}
	}

	pr_err("no idle same-L3 fixmap slot pair in FIX_PTE..FIX_PGD (distinct_l3=%u)\n",
	       distinct);
	for (i = 0; i < ARRAY_SIZE(cands); i++)
		pr_err("  fixmap slot %u: l3=%pa idx=%u pte=%#llx\n",
		       (unsigned int)cands[i], &l3_pa[i], idx[i],
		       (u64)pte[i]);
	return -EINVAL;

found_pair:
	if (fp->shared_l3_pa < __pa_symbol(_text) ||
	    fp->shared_l3_pa >= __pa_symbol(_end)) {
		pr_err("shared fixmap L3 table %pa is outside kernel image\n",
		       &fp->shared_l3_pa);
		return -EINVAL;
	}

	if (!ptmon_swapper_find_l3((unsigned long)__phys_to_kimg(fp->shared_l3_pa),
				   &fp->kimg_l3_pa, &fp->kimg_idx,
				   &fp->kimg_orig_pte)) {
		pr_err("shared fixmap L3 table %pa has no L3 kimg mapping\n",
		       &fp->shared_l3_pa);
		return -EINVAL;
	}

	if (fp->kimg_l3_pa == fp->shared_l3_pa) {
		pr_err("shared fixmap L3 table %pa is self-mapped at kimg\n",
		       &fp->shared_l3_pa);
		return -EINVAL;
	}

	if ((fp->kimg_orig_pte & PTE_RDONLY) ||
	    !(fp->kimg_orig_pte & PTE_WRITE)) {
		pr_err("shared fixmap L3 table %pa kimg PTE is not writable (%#llx)\n",
		       &fp->shared_l3_pa, (u64)fp->kimg_orig_pte);
		return -EINVAL;
	}

	return 0;
}

static int __ptmon_init ptmon_audit_nx_range(const char *name,
					     const void *start,
					     const void *end,
					     bool allow_unmapped)
{
	unsigned long va;

	if (!PAGE_ALIGNED((unsigned long)start) ||
	    !PAGE_ALIGNED((unsigned long)end)) {
		pr_err("pre-ADOPT audit: %s [%px, %px) is not page-aligned\n",
		       name, start, end);
		return -EINVAL;
	}

	for (va = (unsigned long)start; va < (unsigned long)end;
	     va += PAGE_SIZE) {
		ptval_t pte = 0;

		if (!ptmon_swapper_find_l3_slot(va, NULL, NULL, &pte)) {
			if (allow_unmapped)
				continue;
			pr_err("pre-ADOPT audit: %s page %#lx is not L3-backed\n",
			       name, va);
			return -EINVAL;
		}
		if (!(pte & PTE_VALID)) {
			if (allow_unmapped)
				continue;
			pr_err("pre-ADOPT audit: %s page %#lx is unmapped\n",
			       name, va);
			return -EINVAL;
		}
		if ((pte & PTE_TYPE_MASK) != PTE_TYPE_PAGE) {
			pr_err("pre-ADOPT audit: %s page %#lx has non-page PTE %#llx\n",
			       name, va, (u64)pte);
			return -EINVAL;
		}
	}

	return 0;
}

static int __ptmon_init ptmon_audit_table(phys_addr_t tbl_pa, int level,
					  int root_lvl, unsigned long va_base)
{
	unsigned int shift = PAGE_SHIFT + (3 - level) * PTDESC_TABLE_SHIFT;
	unsigned int nr = ptmon_level_entries(level, root_lvl);
	ptval_t *tbl = ptmon_pa_to_kptr(tbl_pa);
	unsigned int i;

	if (!ptmon_swapper_find_l3((unsigned long)__va(tbl_pa), NULL, NULL,
				   NULL)) {
		pr_err("pre-ADOPT audit: table %pa (lvl=%d) has no L3 linear alias\n",
		       &tbl_pa, level);
		return -EINVAL;
	}

	if (tbl_pa >= __pa_symbol(_text) && tbl_pa < __pa_symbol(_end) &&
	    !ptmon_swapper_find_l3((unsigned long)__phys_to_kimg(tbl_pa),
				   NULL, NULL, NULL)) {
		pr_err("pre-ADOPT audit: kernel table %pa (lvl=%d) has no L3 kimg alias\n",
		       &tbl_pa, level);
		return -EINVAL;
	}

	for (i = 0; i < nr; i++) {
		ptval_t entry = READ_ONCE(tbl[i]);
		unsigned long va;
		int rc;

		if (!(entry & PTE_VALID))
			continue;

		va = va_base + ((unsigned long)i << shift);

		if (level < ARM64_PGTABLE_LEVEL_L3) {
			if ((entry & PTE_TYPE_MASK) != PMD_TYPE_TABLE) {
				pr_err("pre-ADOPT audit: block descriptor at lvl=%d va=%#lx tbl=%pa idx=%u entry=%#llx\n",
				       level, va, &tbl_pa, i, (u64)entry);
				return -EINVAL;
			}
			if (entry & PTMON_TABLE_FORBID_MASK) {
				pr_err("pre-ADOPT audit: forbidden table bits at lvl=%d va=%#lx tbl=%pa idx=%u entry=%#llx\n",
				       level, va, &tbl_pa, i, (u64)entry);
				return -EINVAL;
			}
			rc = ptmon_audit_table(__pte_to_phys(__pte(entry)),
					       level + 1, root_lvl, va);
			if (rc)
				return rc;
			continue;
		}

		if ((entry & PTE_TYPE_MASK) != PTE_TYPE_PAGE) {
			pr_err("pre-ADOPT audit: invalid L3 leaf type at va=%#lx tbl=%pa idx=%u entry=%#llx\n",
			       va, &tbl_pa, i, (u64)entry);
			return -EINVAL;
		}
		if (entry & PTE_CONT) {
			pr_err("pre-ADOPT audit: PTE_CONT leaf at va=%#lx tbl=%pa idx=%u entry=%#llx\n",
			       va, &tbl_pa, i, (u64)entry);
			return -EINVAL;
		}
		if ((entry & PTE_UXN) && !(entry & PTE_PXN) &&
		    !(entry & PTE_USER) && !ptmon_va_in_pre_adopt_nx(va)) {
			if ((entry & PTE_WRITE) || !(entry & PTE_RDONLY)) {
				pr_err("pre-ADOPT audit: writable kernel-exec leaf at va=%#lx tbl=%pa idx=%u entry=%#llx\n",
				       va, &tbl_pa, i, (u64)entry);
				return -EINVAL;
			}
		}
	}

	return 0;
}

static int __ptmon_init ptmon_audit_swapper_pre_adopt(u32 kern_lvl,
						      phys_addr_t res_4k_pa,
						      phys_addr_t res_64k_pa)
{
	int root_lvl = arm64_pgtable_root_level();
	unsigned long res_va, mon_va, ttbr1_base;
	size_t res_size = 0;
	u64 tcr;
	unsigned int i;
	int rc;

	if (PAGE_SIZE != GL2_FTPM_PAGE_SIZE) {
		pr_err("pre-ADOPT audit: unsupported kernel PAGE_SIZE=%lu (need %u)\n",
		       PAGE_SIZE, GL2_FTPM_PAGE_SIZE);
		return -EINVAL;
	}

	tcr = read_sysreg(tcr_el1);
	if ((tcr & TCR_TG1_MASK) != TCR_TG1_16K || (tcr & TCR_DS)) {
		pr_err("pre-ADOPT audit: unsupported TCR_EL1=%#llx (require TG1=16K, DS=0)\n",
		       tcr);
		return -EINVAL;
	}

	if (root_lvl < ARM64_PGTABLE_LEVEL_L0 ||
	    root_lvl > ARM64_PGTABLE_LEVEL_L2 ||
	    (u32)root_lvl != kern_lvl) {
		pr_err("pre-ADOPT audit: root level mismatch (arm64=%d layout=%u)\n",
		       root_lvl, kern_lvl);
		return -EINVAL;
	}

	res_va = arm64_pgtable_reserved_va(&res_size);
	mon_va = apple_gl2_get_va_base();
	if (!res_va || mon_va != res_va || !IS_ALIGNED(res_va, PMD_SIZE) ||
	    res_size < GL2_FTPM_TOTAL_SIZE) {
		pr_err("pre-ADOPT audit: monitor carveout VA %#lx != reserved PMD window %#lx+%#zx\n",
		       mon_va, res_va, res_size);
		return -EINVAL;
	}

	rc = ptmon_audit_nx_range(".unmediated.text", __unmediated_text_start,
				  __unmediated_text_end, false);
	if (rc)
		return rc;
	rc = ptmon_audit_nx_range(".hyp.text", __hyp_text_start,
				  __hyp_text_end, false);
	if (rc)
		return rc;
	rc = ptmon_audit_nx_range(".cpuinit.text", __cpuinit_text_start,
				  __cpuinit_text_end, false);
	if (rc)
		return rc;
	rc = ptmon_audit_nx_range(".init.boot.text", __init_boot_text_start,
				  __init_boot_text_end, true);
	if (rc)
		return rc;

	if (!ptmon_swapper_find_l3((unsigned long)__va(__pa_symbol(reserved_pg_dir)),
				   NULL, NULL, NULL) ||
	    !ptmon_swapper_find_l3((unsigned long)reserved_pg_dir,
				   NULL, NULL, NULL)) {
		pr_err("pre-ADOPT audit: reserved_pg_dir lacks L3 mapping\n");
		return -EINVAL;
	}

	if (res_4k_pa &&
	    !ptmon_swapper_find_l3((unsigned long)__va(res_4k_pa),
				   NULL, NULL, NULL)) {
		pr_err("pre-ADOPT audit: reserved_4k_pg_dir %pa lacks L3 linear mapping\n",
		       &res_4k_pa);
		return -EINVAL;
	}

	if (res_64k_pa) {
		for (i = 0; i < (SZ_64K / PAGE_SIZE); i++) {
			phys_addr_t pa = res_64k_pa +
					 ((phys_addr_t)i << PAGE_SHIFT);

			if (!ptmon_swapper_find_l3((unsigned long)__va(pa),
						   NULL, NULL, NULL)) {
				pr_err("pre-ADOPT audit: reserved_64k_pg_dir page %u (%pa) lacks L3 linear mapping\n",
				       i, &pa);
				return -EINVAL;
			}
		}
	}

	ttbr1_base = ~0UL << vabits_actual;
	return ptmon_audit_table(__pa_symbol(swapper_pg_dir),
				 root_lvl, root_lvl, ttbr1_base);
}

static void __ptmon_init ptmon_fix_update_l3(struct ptmon_fix_ro_ctx *ctx,
					     phys_addr_t l3_pa,
					     unsigned int idx,
					     ptval_t clear_bits,
					     ptval_t set_bits)
{
	unsigned long work_va = __fix_to_virt(ctx->work_slot);
	pte_t *work_pte = (pte_t *)work_va;
	ptval_t old_val, new_val;

	if (ctx->cached_l3_pa != l3_pa) {
		__set_fixmap(ctx->work_slot, l3_pa, FIXMAP_PAGE_NORMAL);
		dsb(ishst);
		flush_tlb_kernel_range(work_va, work_va + PAGE_SIZE);
		ctx->cached_l3_pa = l3_pa;
	}

	old_val = pte_val(READ_ONCE(work_pte[idx]));
	if (!(old_val & PTE_VALID))
		return;
	new_val = (old_val & ~clear_bits) | set_bits;
	if (new_val != old_val)
		WRITE_ONCE(work_pte[idx], __pte(new_val));
}

static void __ptmon_init ptmon_fix_mark_l3_ro(struct ptmon_fix_ro_ctx *ctx,
					      phys_addr_t l3_pa,
					      unsigned int idx)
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
	    tbl_pa != ctx->shared_l3_pa)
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
		 * Level-3 leaf: if kernel-executable (PTE_UXN set, PTE_PXN and
		 * PTE_USER clear; excludes monitor GL-only slots 0/8), ensure
		 * its linear-map alias (when present in RAM) is read-only
		 * before ADOPT scans and promotes it to KERNEL_EXEC.
		 */
		if ((entry & PTE_TYPE_MASK) == PTE_TYPE_PAGE &&
		    (entry & PTE_UXN) && !(entry & PTE_PXN) &&
		    !(entry & PTE_USER)) {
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

static void __ptmon_init
ptmon_prepare_swapper_and_reserved_ro(const struct ptmon_fixmap_pair *fp,
				      phys_addr_t res_4k_pa,
				      phys_addr_t res_64k_pa)
{
	struct ptmon_fix_ro_ctx ctx = {
		.work_slot = fp->work_slot,
		.shared_l3_pa = fp->shared_l3_pa,
	};
	unsigned long work_va = __fix_to_virt(fp->work_slot);
	unsigned long td_va = __fix_to_virt(fp->teardown_slot);
	pte_t *work_pte = (pte_t *)work_va;
	pte_t *td_pte = (pte_t *)td_va;
	unsigned int i;
	ptval_t kimg_pte;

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

	/*
	 * Two-slot teardown: while shared_l3_pa's kimg alias is still RW,
	 * map work_slot -> kimg_l3_pa (RW) and teardown_slot -> shared_l3_pa
	 * (RW), mark shared_l3_pa's own kimg PTE RO through work_slot, then
	 * clear both fixmap slots through teardown_slot (teardown_slot clears
	 * itself as the final RW store).
	 */
	__set_fixmap(fp->work_slot, fp->kimg_l3_pa, FIXMAP_PAGE_NORMAL);
	__set_fixmap(fp->teardown_slot, fp->shared_l3_pa, FIXMAP_PAGE_NORMAL);
	dsb(ishst);
	flush_tlb_kernel_range(work_va, work_va + PAGE_SIZE);
	flush_tlb_kernel_range(td_va, td_va + PAGE_SIZE);

	kimg_pte = pte_val(READ_ONCE(work_pte[fp->kimg_idx]));
	WRITE_ONCE(work_pte[fp->kimg_idx],
		   __pte((kimg_pte & ~PTE_WRITE) | PTE_RDONLY));
	dsb(ishst);

	WRITE_ONCE(td_pte[fp->work_idx], __pte(0));
	dsb(ishst);
	WRITE_ONCE(td_pte[fp->teardown_idx], __pte(0));
	dsb(ishst);
	flush_tlb_all();
	isb();

	pr_info("step pre_adopt_prep: rc=0 tables=%lu exec_aliases=%lu nx_pages=%lu\n",
		ctx.tables_marked, ctx.exec_aliases_marked,
		ctx.nx_pages_marked);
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
	    tbl_pa != ctx->shared_l3_pa)
		ptmon_fix_mark_va_rw(ctx, (unsigned long)__phys_to_kimg(tbl_pa));

	for (i = 0; i < nr; i++) {
		ptval_t entry = READ_ONCE(tbl[i]);

		if (!(entry & PTE_VALID))
			continue;
		if (level < ARM64_PGTABLE_LEVEL_L3) {
			if ((entry & PTE_TYPE_MASK) == PMD_TYPE_TABLE)
				ptmon_walk_swapper_rw(ctx,
						      __pte_to_phys(__pte(entry)),
						      level + 1, root_lvl);
			continue;
		}

		/*
		 * Kernel-executable leaf: ptmon_walk_swapper_ro() made its
		 * linear-map alias read-only. This early every such alias was
		 * writable, and alternatives patching and free_initmem() still
		 * write through it.
		 */
		if ((entry & PTE_TYPE_MASK) == PTE_TYPE_PAGE &&
		    (entry & PTE_UXN) && !(entry & PTE_PXN) &&
		    !(entry & PTE_USER))
			ptmon_fix_mark_va_rw(ctx, (unsigned long)__va(
					__pte_to_phys(__pte(entry))));
	}
}

/*
 * Roll back the pre-ADOPT RO/NX/GXF changes after ADOPT refused (and before
 * ARM_CPU locks TTBR1_EL1). Every kernel mapping of a page table is read-only
 * by now and GXF_CONFIG_EL1.EN is held, so the kernel can neither write a
 * table nor switch to another root; the function that drops the hold is
 * itself non-executable. The monitor is not active yet and writes the one
 * entry that makes shared_l3_pa writable again; everything else is then
 * restored from here: all swapper tables, inittext linear aliases, reserved
 * roots, NX text ranges, and GXF last.
 *
 * Returns the monitor's refusal when it cannot write that entry; nothing has
 * been undone in that case and the caller must not continue.
 */
static s64 __ptmon_init ptmon_rollback_execute(const struct ptmon_fixmap_pair *fp,
					       int root_lvl,
					       phys_addr_t res_4k_pa,
					       phys_addr_t res_64k_pa)
{
	struct ptmon_fix_ro_ctx ctx = {
		.work_slot = fp->work_slot,
		.shared_l3_pa = fp->shared_l3_pa,
	};
	struct apple_gl2_ret ret;
	unsigned int i;

	if (!(apple_gl2_ptmon_features() & GL2_PT_FEAT_PRE_ADOPT_WRITE))
		return -EOPNOTSUPP;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_PRE_ADOPT_WRITE, fp->kimg_l3_pa,
				   fp->kimg_idx, fp->kimg_orig_pte, 0, 0);
	if (ret.rc != 0)
		return ret.rc;
	local_flush_tlb_all();

	/*
	 * shared_l3_pa is writable again; restore all swapper tables, the
	 * linear aliases of kernel text, and the reserved roots.
	 */
	ptmon_walk_swapper_rw(&ctx, __pa_symbol(swapper_pg_dir),
			      root_lvl, root_lvl);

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

	clear_fixmap(fp->work_slot);
	dsb(ishst);
	flush_tlb_all();
	isb();

	apple_gl2_gxf_release_enable();
	return 0;
}

static int __ptmon_init ptmon_verify_range_rx(const void *start,
					      const void *end)
{
	unsigned long va;

	for (va = (unsigned long)start; va < (unsigned long)end;
	     va += PAGE_SIZE) {
		ptval_t pte = 0;

		if (!ptmon_swapper_find_l3(va, NULL, NULL, &pte))
			continue;
		if (pte & PTE_PXN)
			return -EACCES;
	}
	return 0;
}

static int __ptmon_init ptmon_rollback_verify(const struct ptmon_fixmap_pair *fp)
{
	ptval_t pte = 0;

	if (!ptmon_swapper_find_l3((unsigned long)__phys_to_kimg(fp->shared_l3_pa),
				   NULL, NULL, &pte) ||
	    (pte & PTE_RDONLY) || !(pte & PTE_WRITE))
		return -1;

	if (!ptmon_swapper_find_l3((unsigned long)swapper_pg_dir,
				   NULL, NULL, &pte) ||
	    (pte & PTE_RDONLY) || !(pte & PTE_WRITE))
		return -2;

	if (!ptmon_swapper_find_l3((unsigned long)__va(__pa_symbol(swapper_pg_dir)),
				   NULL, NULL, &pte) ||
	    (pte & PTE_RDONLY) || !(pte & PTE_WRITE))
		return -3;

	if (!ptmon_swapper_find_l3_slot(__fix_to_virt(fp->work_slot),
					NULL, NULL, &pte) ||
	    (pte & PTE_VALID))
		return -4;

	if (!ptmon_swapper_find_l3_slot(__fix_to_virt(fp->teardown_slot),
					NULL, NULL, &pte) ||
	    (pte & PTE_VALID))
		return -5;

	if (ptmon_verify_range_rx(__unmediated_text_start, __unmediated_text_end) ||
	    ptmon_verify_range_rx(__hyp_text_start, __hyp_text_end) ||
	    ptmon_verify_range_rx(__cpuinit_text_start, __cpuinit_text_end) ||
	    ptmon_verify_range_rx(__init_boot_text_start, __init_boot_text_end))
		return -6;

	if (read_sysreg_s(SYS_APPLE_GXF_CONFIG) != 0)
		return -7;

	if (!ptmon_swapper_find_l3((unsigned long)lm_alias(_stext),
				   NULL, NULL, &pte) ||
	    (pte & PTE_RDONLY) || !(pte & PTE_WRITE))
		return -8;

	return 0;
}

static void __ptmon_init ptmon_log_adopt_diag(void)
{
	struct apple_gl2_ret pa_r, va_r, rule_r, insn_r, pte_r;
	u32 rule_id, reason, level;

	if (apple_gl2_ptmon_abi_version() < GL2_PT_ABI_V1_12 ||
	    !(apple_gl2_ptmon_features() & GL2_PT_FEAT_ADOPT_DIAG))
		return;

	pa_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
			      GL2_PT_ERR_INFO_ADOPT_PA, 0, 0, 0);
	va_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
			      GL2_PT_ERR_INFO_ADOPT_VA, 0, 0, 0);
	rule_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
				GL2_PT_ERR_INFO_ADOPT_RULE, 0, 0, 0);
	insn_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
				GL2_PT_ERR_INFO_ADOPT_INSN, 0, 0, 0);
	pte_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
			       GL2_PT_ERR_INFO_ADOPT_PTE, 0, 0, 0);

	if (rule_r.rc != 0)
		return;

	rule_id = (u32)(rule_r.val & 0xFFFFU);
	reason = (u32)((rule_r.val >> 16) & 0xFFU);
	level = (u32)((rule_r.val >> 24) & 0xFFU);

	if (reason == GL2_PT_ADOPT_REASON_DMA) {
		u64 detail = va_r.rc == 0 ? va_r.val : 0ULL;

		pr_err("step ADOPT_DIAG: reason=%u(dma) subcode=%u iommu_pa=%#llx pd_count=%u pd_states=%#010x\n",
		       reason, rule_id, pa_r.rc == 0 ? pa_r.val : 0ULL,
		       (u32)((detail >> 32) & 0xFFU),
		       (u32)(detail & 0xFFFFFFFFU));
	} else {
		pr_err("step ADOPT_DIAG: reason=%u(%s) level=%u rule=%u pa=%#llx va=%#llx insn=%#08x pte=%#llx\n",
		       reason, apple_gl2_ptmon_adopt_reason_name(reason), level,
		       rule_id, pa_r.rc == 0 ? pa_r.val : 0ULL,
		       va_r.rc == 0 ? va_r.val : 0ULL,
		       insn_r.rc == 0 ? (u32)insn_r.val : 0U,
		       pte_r.rc == 0 ? pte_r.val : 0ULL);
	}
}

#define PTMON_UAT_RO_MAX_RANGES	32U

struct ptmon_uat_ro {
	phys_addr_t base[PTMON_UAT_RO_MAX_RANGES];
	size_t size[PTMON_UAT_RO_MAX_RANGES];
	unsigned int count;
};

static void __ptmon_init ptmon_restore_uat_rw_range(phys_addr_t pa_base,
						    size_t done)
{
	size_t off;

	for (off = 0; off < done; off += PAGE_SIZE) {
		phys_addr_t pa = pa_base + off;

		if (pfn_is_map_memory(__phys_to_pfn(pa)))
			WARN_ON_ONCE(set_direct_map_rw_range(
				(unsigned long)phys_to_virt(pa), PAGE_SIZE));
	}
}

static void __ptmon_init ptmon_restore_uat_rw(struct ptmon_uat_ro *uat_ro)
{
	unsigned int i;

	for (i = 0; i < uat_ro->count; i++)
		ptmon_restore_uat_rw_range(uat_ro->base[i], uat_ro->size[i]);
	uat_ro->count = 0;
}

#ifdef CONFIG_OF
static bool __ptmon_init ptmon_node_is_apple_gpu(const struct device_node *np)
{
	struct property *prop;
	const char *compat;

	of_property_for_each_string(np, "compatible", prop, compat) {
		if (strstarts(compat, "apple,agx-"))
			return true;
	}
	return false;
}

static bool __ptmon_init ptmon_is_uat_region_name(const char *name)
{
	return !strcmp(name, "ttbs") || !strcmp(name, "pagetables") ||
	       !strcmp(name, "l2-pagetables") || !strcmp(name, "shared-l2") ||
	       !strcmp(name, "pagetables-l2");
}

/*
 * Downgrade linear-map aliases of reserved GPU UAT page-table address ranges
 * to read-only before ADOPT so the monitor can type, scan, and pin them at
 * ADOPT (M4-M5 no-map regions return false from pfn_is_map_memory()).
 */
static int __ptmon_init ptmon_prepare_uat_ro(struct ptmon_uat_ro *uat_ro)
{
	struct device_node *np;
	int rc = 0;

	uat_ro->count = 0;
	for_each_node_with_property(np, "compatible") {
		struct property *prop;
		const char *name;
		int idx = 0;

		if (!of_device_is_available(np) || !ptmon_node_is_apple_gpu(np))
			continue;

		of_property_for_each_string(np, "memory-region-names", prop,
					    name) {
			struct device_node *mr;
			struct resource res;
			resource_size_t rsize;
			size_t off;

			if (!ptmon_is_uat_region_name(name)) {
				idx++;
				continue;
			}
			mr = of_parse_phandle(np, "memory-region", idx++);
			if (!mr)
				continue;
			if (!of_device_is_available(mr) ||
			    of_address_to_resource(mr, 0, &res)) {
				of_node_put(mr);
				continue;
			}
			of_node_put(mr);

			rsize = resource_size(&res);
			if (!rsize || !IS_ALIGNED(res.start, PAGE_SIZE) ||
			    !IS_ALIGNED(rsize, PAGE_SIZE) ||
			    res.start + rsize < res.start)
				continue;
			if (uat_ro->count >= PTMON_UAT_RO_MAX_RANGES) {
				of_node_put(np);
				ptmon_restore_uat_rw(uat_ro);
				return -ENOSPC;
			}
			for (off = 0; off < (size_t)rsize; off += PAGE_SIZE) {
				phys_addr_t pa = res.start + off;

				if (!pfn_is_map_memory(__phys_to_pfn(pa)))
					continue;
				rc = set_direct_map_ro_range(
					(unsigned long)phys_to_virt(pa),
					PAGE_SIZE);
				if (rc) {
					ptmon_restore_uat_rw_range(res.start,
								   off);
					of_node_put(np);
					ptmon_restore_uat_rw(uat_ro);
					return rc;
				}
			}
			uat_ro->base[uat_ro->count] = res.start;
			uat_ro->size[uat_ro->count] = (size_t)rsize;
			uat_ro->count++;
		}
	}
	return 0;
}
#else
static int __ptmon_init ptmon_prepare_uat_ro(struct ptmon_uat_ro *uat_ro)
{
	uat_ro->count = 0;
	return 0;
}
#endif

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
	struct ptmon_fixmap_pair fp = { };
	struct ptmon_uat_ro uat_ro = { };
	bool tp_registered = false, pt_registered = false;
	const char *fail_step = "pre_check";
	unsigned long irq_flags;
	struct apple_gl2_ret ret, r16, r4 = { }, r64 = { };
	s64 adopt_rc = 0, undo_rc;
	u64 adopt_detail = 0;
	u64 adopt_flags;
	int rc, vrc;

	if (apple_gl2_ptmon_abi_version() < GL2_PT_ABI_FULL_MIN_VERSION) {
		u32 ver = apple_gl2_ptmon_abi_version();

		pr_err("step pre_check: rc=%d (monitor ABI %u.%u < required %u.%u)\n",
		       -EOPNOTSUPP, ver >> 16, ver & 0xffff,
		       GL2_PT_ABI_FULL_MIN_VERSION >> 16,
		       GL2_PT_ABI_FULL_MIN_VERSION & 0xffff);
		rc = -EOPNOTSUPP;
		goto err_unwind;
	}

	if ((features & req_feats) != req_feats) {
		pr_err("step pre_check: rc=%d (missing features have=%#llx need=%#llx)\n",
		       -EOPNOTSUPP, features, req_feats);
		rc = -EOPNOTSUPP;
		goto err_unwind;
	}

	if (!arm64_pgtable_no_table_attrs() || !arm64_pgtable_no_cont_bit() ||
	    !arm64_pgtable_no_pmd_block() || !arm64_pgtable_no_pud_block() ||
	    !arm64_pgtable_page_sized_pgd()) {
		pr_err("step pre_check: rc=%d (missing early pgtable restrictions active=%#lx)\n",
		       -EINVAL, arm64_pgtable_write_hooks_restrictions());
		rc = -EINVAL;
		goto err_unwind;
	}

	ptmon_full_features = features;

	/*
	 * Allocate zeroed reserved roots for 4 KiB and 64 KiB alternate user
	 * granules before auditing and locking swapper_pg_dir tables read-only.
	 */
	if (features & GL2_PT_FEAT_ALT_GRANULES) {
		res_4k_va = (void *)__get_free_page(GFP_KERNEL | __GFP_ZERO);
		res_64k_va = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO,
						      get_order(SZ_64K));
		if (!res_4k_va || !res_64k_va) {
			pr_err("step alloc_reserved: rc=%d\n", -ENOMEM);
			fail_step = "alloc_reserved";
			rc = -ENOMEM;
			goto err_unwind;
		}
		res_4k_pa = __pa(res_4k_va);
		res_64k_pa = __pa(res_64k_va);
	}

	if (features & GL2_PT_FEAT_DMA_GPU_UAT) {
		rc = ptmon_prepare_uat_ro(&uat_ro);
		if (rc) {
			pr_err("step prepare_uat_ro: rc=%d\n", rc);
			fail_step = "prepare_uat_ro";
			goto err_unwind;
		}
	}

	rc = ptmon_find_fixmap_pair(&fp);
	if (!rc)
		rc = ptmon_audit_swapper_pre_adopt(kern_lvl, res_4k_pa,
						   res_64k_pa);
	pr_info("step pre_adopt_audit: rc=%d root_lvl=%d fixmap_slots=%u,%u shared_l3=%pa kimg_l3=%pa fixmap_tables=%u\n",
		rc, arm64_pgtable_root_level(),
		(unsigned int)fp.work_slot, (unsigned int)fp.teardown_slot,
		&fp.shared_l3_pa, &fp.kimg_l3_pa, fp.distinct_l3);
	if (rc) {
		fail_step = "pre_adopt_audit";
		goto err_unwind;
	}

	/*
	 * Register text-protect and pgtable-write backends while still in
	 * pass-through (ptmon_full_adopted == false) so static_branch_enable()
	 * patches kernel text before bm_pte and kernel text are locked down.
	 * Every pre-ADOPT failure unwinds both registrations before returning.
	 */
	apple_gl2_text_protect_ops.allow_refused_alternatives =
		apple_gl2_ptmon_on_refuse_continue();
	rc = arm64_text_protect_register_ops(&apple_gl2_text_protect_ops);
	if (rc) {
		pr_err("step register_hooks: rc=%d (text_protect)\n", rc);
		fail_step = "register_hooks";
		goto err_unwind;
	}
	tp_registered = true;

	rc = arm64_pgtable_write_hooks_register(&apple_gl2_pgtable_ops);
	if (rc) {
		pr_err("step register_hooks: rc=%d (pgtable_write)\n", rc);
		fail_step = "register_hooks";
		goto err_unwind;
	}
	pt_registered = true;
	pr_info("step register_hooks: rc=0\n");

	local_irq_save(irq_flags);
	ptmon_prepare_swapper_and_reserved_ro(&fp, res_4k_pa, res_64k_pa);

	adopt_flags = ((u64)kern_lvl & GL2_PT_ADOPT_LEVEL_MASK) |
		      GL2_PT_ADOPT_KERNEL |
		      GL2_PT_ADOPT_PIN_ROOT |
		      GL2_PT_ADOPT_ALLOW_MONITOR_GL;
	ret = apple_gl2_ptmon_call(GL2_PT_OP_ADOPT,
				   __pa_symbol(swapper_pg_dir),
				   adopt_flags, 0, 0, 0);
	adopt_rc = ret.rc;
	adopt_detail = ret.val;
	if (adopt_rc_out)
		*adopt_rc_out = adopt_rc;
	if (adopt_detail_out)
		*adopt_detail_out = adopt_detail;
	if (ret.rc != 0) {
		/*
		 * Always undo pre-ADOPT table/section/GXF changes before
		 * restoring IRQs, independent of on_refuse. If undo fails
		 * verification, panic unconditionally.
		 */
		undo_rc = ptmon_rollback_execute(&fp,
						 arm64_pgtable_root_level(),
						 res_4k_pa,
						 res_64k_pa);
		if (undo_rc) {
			ptmon_log_adopt_diag();
			panic("apple_gl2_ptmon: ADOPT refused (rc=%lld val=%#llx) and the monitor cannot undo the pre-ADOPT changes (%lld); refusing to continue",
			      adopt_rc, adopt_detail, undo_rc);
		}
		vrc = ptmon_rollback_verify(&fp);
		local_irq_restore(irq_flags);
		if (vrc)
			panic("apple_gl2_ptmon: ADOPT refused (rc=%lld val=%#llx) and pre-ADOPT undo verification failed (%d); refusing to continue",
			      adopt_rc, adopt_detail, vrc);

		pr_err("step ADOPT: rc=%lld val=%#llx root=%#llx flags=%#llx\n",
		       adopt_rc, adopt_detail,
		       (u64)__pa_symbol(swapper_pg_dir), adopt_flags);
		ptmon_log_adopt_diag();

		arm64_pgtable_write_hooks_unregister(&apple_gl2_pgtable_ops);
		pt_registered = false;
		arm64_text_protect_unregister_ops(&apple_gl2_text_protect_ops);
		tp_registered = false;
		if (arm64_pgtable_write_hooks_enabled() ||
		    arm64_text_protect_enabled())
			panic("apple_gl2_ptmon: hooks still enabled after ADOPT undo (pt=%d tp=%d); refusing to continue",
			      arm64_pgtable_write_hooks_enabled(),
			      arm64_text_protect_enabled());

		pr_info("step pre_adopt_undo: rc=0 (tables_rw=1 sections_rx=1 gxf=0 hooks=0)\n");
		fail_step = "ADOPT";
		rc = (int)ret.rc;
		goto err_unwind;
	}

	WRITE_ONCE(ptmon_full_adopted, true);
	smp_wmb();
	local_irq_restore(irq_flags);

	pr_info("step ADOPT: rc=0 val=%#llx root=%#llx flags=%#llx\n",
		adopt_detail, (u64)__pa_symbol(swapper_pg_dir), adopt_flags);

	/*
	 * Retype reserved user roots before ARM_CPU(0) so TTBR0_EL1 (which
	 * points to reserved_pg_dir) is a valid typed user root, and so 4K/64K
	 * reserved switches have matching typed roots ready.
	 */
	r16 = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE,
				   __pa_symbol(reserved_pg_dir),
				   GL2_PT_FRAME_PT, (u64)user_lvl,
				   GL2_PT_RETYPE_IS_ROOT, 0);
	if (r16.rc != 0) {
		pr_err("step RETYPE_reserved: rc=%lld (16k=%lld)\n",
		       r16.rc, r16.rc);
		panic("apple_gl2_ptmon: RETYPE(reserved_pg_dir) failed (%lld)",
		      r16.rc);
	}

	if (res_4k_pa) {
		r4 = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)res_4k_pa,
					  GL2_PT_FRAME_USER_4K_PT, 0,
					  GL2_PT_RETYPE_IS_ROOT, 0);
		if (r4.rc != 0) {
			pr_err("step RETYPE_reserved: rc=%lld (16k=0 4k=%lld)\n",
			       r4.rc, r4.rc);
			panic("apple_gl2_ptmon: RETYPE(reserved_4k_pg_dir) failed (%lld)",
			      r4.rc);
		}
	}

	if (res_64k_pa) {
		r64 = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)res_64k_pa,
					   GL2_PT_FRAME_USER_64K_PT, 1,
					   GL2_PT_RETYPE_IS_ROOT, 0);
		if (r64.rc != 0) {
			pr_err("step RETYPE_reserved: rc=%lld (16k=0 4k=%lld 64k=%lld)\n",
			       r64.rc, r4.rc, r64.rc);
			panic("apple_gl2_ptmon: RETYPE(reserved_64k_pg_dir) failed (%lld)",
			      r64.rc);
		}
	}

	pr_info("step RETYPE_reserved: rc=0 (16k=%lld 4k=%lld 64k=%lld)\n",
		r16.rc, r4.rc, r64.rc);

	if (res_4k_pa_out)
		*res_4k_pa_out = res_4k_pa;
	if (res_64k_pa_out)
		*res_64k_pa_out = res_64k_pa;

	return 0;

err_unwind:
	if (pt_registered)
		arm64_pgtable_write_hooks_unregister(&apple_gl2_pgtable_ops);
	if (tp_registered)
		arm64_text_protect_unregister_ops(&apple_gl2_text_protect_ops);
	if (arm64_pgtable_write_hooks_enabled() ||
	    arm64_text_protect_enabled())
		panic("apple_gl2_ptmon: hooks still enabled after %s unwind (pt=%d tp=%d); refusing to continue",
		      fail_step, arm64_pgtable_write_hooks_enabled(),
		      arm64_text_protect_enabled());
	ptmon_restore_uat_rw(&uat_ro);
	free_page((unsigned long)res_4k_va);
	free_pages((unsigned long)res_64k_va, get_order(SZ_64K));

	if (!apple_gl2_ptmon_on_refuse_continue())
		panic("apple_gl2_ptmon: full-mode activation failed at %s (rc=%d adopt_rc=%lld detail=%#llx); pre-ADOPT state cleanly undone",
		      fail_step, rc, adopt_rc, adopt_detail);

	pr_err("full-mode activation failed at %s (rc=%d adopt_rc=%lld detail=%#llx); pre-ADOPT state cleanly undone, continuing unmediated (on_refuse=continue)\n",
	       fail_step, rc, adopt_rc, adopt_detail);
	return rc;
}

bool apple_gl2_pgtable_is_adopted(void)
{
	return READ_ONCE(ptmon_full_adopted);
}

void apple_gl2_pgtable_set_linear_prot(phys_addr_t pa, unsigned int npages,
				       bool ro, unsigned long caller)
{
	if (unlikely(!READ_ONCE(ptmon_full_adopted) || !npages))
		return;

	ptmon_set_linear_pages_prot(pa, npages, ro, caller);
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
		total->nx_skipped_patches += READ_ONCE(s->nx_skipped_patches);
		total->unformed_rw_nx_patches += READ_ONCE(s->unformed_rw_nx_patches);
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
		total->lin_prot_walk_ticks += READ_ONCE(s->lin_prot_walk_ticks);
		total->lin_prot_mon_ticks += READ_ONCE(s->lin_prot_mon_ticks);
		total->lin_tlbi_ticks += READ_ONCE(s->lin_tlbi_ticks);
		total->lin_tlbi_calls += READ_ONCE(s->lin_tlbi_calls);
		total->table_alloc_retype_ticks +=
			READ_ONCE(s->table_alloc_retype_ticks);
		total->table_free_retype_ticks +=
			READ_ONCE(s->table_free_retype_ticks);
		total->write_batch_total_ticks +=
			READ_ONCE(s->write_batch_total_ticks);
		total->write_batch_mon_ticks +=
			READ_ONCE(s->write_batch_mon_ticks);
		total->clear_batch_total_ticks +=
			READ_ONCE(s->clear_batch_total_ticks);
		total->clear_batch_mon_ticks +=
			READ_ONCE(s->clear_batch_mon_ticks);
#endif
	}
}

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
static void ptmon_pgtable_reset_cpu(void *unused)
{
	memset(this_cpu_ptr(&ptmon_pg_stats), 0, sizeof(ptmon_pg_stats));
	memset(this_cpu_ptr(&ptmon_we_sites), 0, sizeof(ptmon_we_sites));
}

void apple_gl2_pgtable_reset_stats(void)
{
	int cpu;

	cpus_read_lock();
	on_each_cpu(ptmon_pgtable_reset_cpu, NULL, 1);
	for_each_possible_cpu(cpu) {
		if (cpu_online(cpu))
			continue;
		memset(per_cpu_ptr(&ptmon_pg_stats, cpu), 0,
		       sizeof(ptmon_pg_stats));
		memset(per_cpu_ptr(&ptmon_we_sites, cpu), 0,
		       sizeof(ptmon_we_sites));
	}
	cpus_read_unlock();
}

void apple_gl2_pgtable_read_we_sites(struct apple_gl2_ptmon_we_snapshot *snap)
{
	int cpu;
	unsigned int i, j;

	snap->nr = 0;
	snap->total_calls = 0;
	snap->total_ticks = 0;
	snap->overflow_calls = 0;
	snap->overflow_ticks = 0;
	memset(snap->kind_calls, 0, sizeof(snap->kind_calls));
	memset(snap->kind_ticks, 0, sizeof(snap->kind_ticks));

	for_each_possible_cpu(cpu) {
		const struct ptmon_we_pcpu *tbl =
			per_cpu_ptr(&ptmon_we_sites, cpu);

		snap->overflow_calls += READ_ONCE(tbl->overflow_calls);
		snap->overflow_ticks += READ_ONCE(tbl->overflow_ticks);
		for (i = 0; i < PTMON_WE_NR_KINDS; i++) {
			snap->kind_calls[i] += READ_ONCE(tbl->kind_calls[i]);
			snap->kind_ticks[i] += READ_ONCE(tbl->kind_ticks[i]);
		}

		for (i = 0; i < PTMON_WE_SITE_SLOTS; i++) {
			const struct apple_gl2_ptmon_we_site *e = &tbl->slots[i];
			unsigned long ip = READ_ONCE(e->ip);
			u64 calls, ticks;
			s8 level;
			u8 kind;
			bool merged = false;

			if (!ip)
				continue;
			smp_rmb();
			calls = READ_ONCE(e->calls);
			ticks = READ_ONCE(e->ticks);
			level = READ_ONCE(e->level);
			kind = READ_ONCE(e->kind);
			if (!calls)
				continue;

			for (j = 0; j < snap->nr; j++) {
				if (snap->sites[j].ip == ip &&
				    snap->sites[j].level == level &&
				    snap->sites[j].kind == kind) {
					snap->sites[j].calls += calls;
					snap->sites[j].ticks += ticks;
					merged = true;
					break;
				}
			}
			if (!merged) {
				if (snap->nr < snap->cap) {
					struct apple_gl2_ptmon_we_site *dst =
						&snap->sites[snap->nr++];

					dst->ip = ip;
					dst->calls = calls;
					dst->ticks = ticks;
					dst->level = level;
					dst->kind = kind;
				} else {
					snap->overflow_calls += calls;
					snap->overflow_ticks += ticks;
				}
			}
		}
	}

	for (i = 0; i < PTMON_WE_NR_KINDS; i++) {
		snap->total_calls += snap->kind_calls[i];
		snap->total_ticks += snap->kind_ticks[i];
	}
}
#endif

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

void apple_gl2_pgtable_set_linear_prot(phys_addr_t pa, unsigned int npages,
				       bool ro, unsigned long caller)
{
}

void apple_gl2_pgtable_read_stats(struct apple_gl2_pgtable_stats *total)
{
	memset(total, 0, sizeof(*total));
}

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
void apple_gl2_pgtable_reset_stats(void)
{
}

void apple_gl2_pgtable_read_we_sites(struct apple_gl2_ptmon_we_snapshot *snap)
{
	snap->nr = 0;
	snap->total_calls = 0;
	snap->total_ticks = 0;
	snap->overflow_calls = 0;
	snap->overflow_ticks = 0;
	memset(snap->kind_calls, 0, sizeof(snap->kind_calls));
	memset(snap->kind_ticks, 0, sizeof(snap->kind_ticks));
}
#endif

#endif
