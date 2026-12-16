// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon GL2 Open-PPL (Page-Table & MMIO Monitor) kernel backend.
 *
 * Bridges Linux arm64 page-table mutations, page-table lifecycle transitions
 * (Slot 3 N:RW <-> Slot 8 G:RW, N:RO), protected MMIO registration, and
 * hardware GXF/VMSA lock enforcement with Aura's resident GL2 monitor while
 * keeping Linux native at VHE EL2 with KVM and unmodified EL0 ABI.
 */

#include <linux/apple_gl2_ftpm.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/efi.h>
#include <linux/export.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include <asm/apple-idle.h>
#include <asm/apple_gl2_ppl.h>
#include <asm/apple_gl2_ppl_batch.h>
#include <asm/apple_sprr.h>
#include <asm/asm-extable.h>
#include <asm/pgtable.h>
#include <asm/sections.h>
#include <asm/sysreg.h>
#include <asm/tlbflush.h>

DEFINE_STATIC_KEY_FALSE(apple_gl2_ppl_active);
EXPORT_SYMBOL_GPL(apple_gl2_ppl_active);

DEFINE_STATIC_KEY_FALSE(apple_gl2_gxf_locked);
EXPORT_SYMBOL_GPL(apple_gl2_gxf_locked);

DEFINE_STATIC_KEY_FALSE(apple_gl2_gxf_direct_ok);
EXPORT_SYMBOL_GPL(apple_gl2_gxf_direct_ok);

DEFINE_STATIC_KEY_FALSE(apple_gl2_ppl_pt_promote_active);
EXPORT_SYMBOL_GPL(apple_gl2_ppl_pt_promote_active);

DEFINE_STATIC_KEY_FALSE(apple_gl2_ppl_mmio_locked);
EXPORT_SYMBOL_GPL(apple_gl2_ppl_mmio_locked);

static bool ppl_boot_lockdown_en = true;
module_param_named(boot_lockdown, ppl_boot_lockdown_en, bool, 0444);

u32 apple_gl2_gxf_locked_flag;
EXPORT_SYMBOL_GPL(apple_gl2_gxf_locked_flag);

atomic64_t apple_gl2_ppl_last_el2_esr = ATOMIC64_INIT(0);

static DEFINE_MUTEX(ppl_test_lock);
static DEFINE_SPINLOCK(ppl_mmio_track_lock);
static bool ppl_initialized;
static bool ppl_boot_locked;
static u64 ppl_target_gxf_lock;
static u64 ppl_target_vmsa_lock;
static atomic64_t ppl_dyn_promoted = ATOMIC64_INIT(0);
static atomic64_t ppl_dyn_demoted = ATOMIC64_INIT(0);
static atomic64_t ppl_dyn_promote_fail = ATOMIC64_INIT(0);
static u32 ppl_init_mm_promoted;
static u32 ppl_init_mm_failed;
static u32 ppl_mmio_tracked_cnt;

#ifndef GL2_PPL_MAX_MMIO
#define GL2_PPL_MAX_MMIO		96U
#endif

struct ppl_mmio_track {
	unsigned long va;
	size_t size;
};
static struct ppl_mmio_track ppl_mmio_tracked[GL2_PPL_MAX_MMIO];

u64 apple_gl2_ppl_get_target_gxf_lock(void)
{
	return READ_ONCE(ppl_target_gxf_lock);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_get_target_gxf_lock);

u64 apple_gl2_ppl_get_target_vmsa_lock(void)
{
	return READ_ONCE(ppl_target_vmsa_lock);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_get_target_vmsa_lock);

struct ppl_selftest_state {
	bool ran;
	bool info_ok;
	bool query_carveout_ok;
	bool promote_ok;
	bool el2_write_pt_blocked;
	bool el2_read_pt_ok;
	bool gl2_write_pte_ok;
	bool gl2_cmpxchg_pte_ok;
	bool gl2_xchg_pte_ok;
	bool refuse_private_alias;
	bool refuse_slot0_forge;
	bool refuse_slot1_forge;
	bool refuse_slot8_forge;
	bool refuse_pt_rw_alias;
	bool refuse_pt_dbm_alias;
	bool allow_pt_ro_alias;
	bool refuse_nonzero_demote;
	bool demote_ok;
	bool el2_write_after_demote_ok;
	u64 reg_gxf_config;
	u64 reg_vmsa_lock;
	u64 reg_sprr_config;
	u64 reg_ttbr0;
	u64 reg_ttbr1;
	u64 reg_hcr_el2;
	u64 reg_spr_lockdown;
	/* On-demand hardware lock probe results (0=writable, 1=EL2-trap, 2=GL2-trap, 3=WI) */
	bool lock_gxf_ran;
	int lock_gxf_rc;
	u64 lock_gxf_rb;
	int el2_msr_gxf_config_status;
	int el2_msr_gxf_enter_status;
	int el2_msr_gxf_abort_status;
	int el2_msr_vbar_gl1_status;
	bool gl2_ping_after_gxf_ok;
	bool lock_vmsa_ran;
	int lock_vmsa_rc;
	u64 lock_vmsa_rb;
	int el2_msr_hcr_status;
	int el2_msr_ttbr1_status;
	int el2_msr_vbar_el1_status;
	int el2_msr_tcr_el1_status;
	int el2_msr_sctlr_el1_status;
	int gl2_set_ttbr1_rc;
	u64 gl2_set_ttbr1_rb;
	u64 vmsa_clear_rb;
	bool gl2_ping_after_vmsa_ok;
	/* Single-CPU TTBR0 VMSA lock probe */
	bool ttbr0_probe_ran;
	int ttbr0_probe_cpu;
	int ttbr0_vmsa_rc;
	u64 ttbr0_vmsa_rb;
	int el2_msr_ttbr0_status;
	int gl2_set_ttbr0_rc;
	u64 gl2_set_ttbr0_rb;
	/* Per-bit GXF_CONFIG_EL1 (bits 1..5) isolated hardware probes */
	struct {
		bool ran;
		int cpu;
		u64 mask;
		u64 rb_set;
		u64 rb_clear;
		int cfg_st;
		int enter_st;
		int abort_st;
		int vbar_gl1_st;
		int null_rc;
		u64 null_gl2_traps;
		bool ping_ok;
	} gxf_bits[5];
	/* Complete EL2 sysreg trap matrix while GXF_CONFIG_EL1.EN == 1 (non-destructive, restores 0) */
	struct {
		bool ran;
		int cpu;
		u64 gxf_live;
		int hcr_el2;
		int actlr_el1;
		int cpacr_el1;
		int sctlr_el1;
		int tcr_el1;
		int ttbr0_el1;
		int ttbr1_el1;
		int vbar_el1;
		int cntkctl_el1;
		int contextidr_el1;
		int tpidr_el0;
		int sprr_user;
		int sprr_umask0;
		int apiakeylo_el1;
		int por_el0;
		int sctlr_el12;
		int tcr_el12;
		int ttbr0_el12;
		int ttbr1_el12;
		int vtcr_el2;
		int vttbr_el2;
		int hcrx_el2;
		int cptr_el2;
		int hstr_el2;
		int vpidr_el2;
		int vmpidr_el2;
		int cntvoff_el2;
	} gxf_regs;
	/* AIC / IPI / PMU / timer / GIC / AMX sysreg trap matrix while GXF_CONFIG_EL1.EN == 1 */
	struct {
		bool ran;
		int cpu;
		u64 gxf_live;
		int ipi_sr;
		int ipi_rr_local;
		int ipi_rr_global;
		int ipi_cr;
		int vm_tmr_fiq;
		int siq_cfg;
		int pmcr0;
		int upmcr0;
		int upmsr;
		int ich_hcr;
		int ich_misr;
		int cntp_ctl0;
		int cntv_ctl0;
		int cntp_ctl02;
		int cntv_ctl02;
		int amx_ctl;
		int afpcr0;
		int aspsr1;
	} gxf_aic;
	/* Isolated 50ms IRQ/FIQ busy-spin in kernel (no WFI, no EL0) with GXF_CONFIG_EL1 == 1 */
	struct {
		bool ran;
		int cpu;
		u64 gxf_before;
		u64 gxf_after;
		u64 gl2_traps;
		u64 last_trap_esr;
		u64 last_trap_elr;
		bool ping_ok;
	} gxf_irq_spin;
	/* Isolated single apple_cpu_wfi() with GXF_CONFIG_EL1 == 1 */
	struct {
		bool ran;
		int cpu;
		u64 gxf_after;
		int gxf_rd_err;
		u64 enter_after;
		int enter_rd_err;
		u64 sprr_after;
		int sprr_rd_err;
		bool ping_ok;
	} gxf_wfi;
	/* Milestone 2B/2C adversarial 5-reg guard & DMA-guard selftest */
	struct {
		bool ran;
		bool tcr_ok_noop;
		bool tcr_refuse_t1sz;
		bool tcr_refuse_a1;
		bool sctlr_ok_noop;
		bool sctlr_refuse_m;
		bool sctlr_refuse_c;
		bool sctlr_refuse_wxn;
		bool hcr_refuse_no_e2h;
		bool switch_mm_refuse_priv;
		bool switch_mm_refuse_bad_tg0;
		bool mmio_fdt_populated;
		bool dma_allow_normal;
		bool dma_refuse_carveout;
		bool dma_refuse_dart_mmio;
		bool dma_refuse_promoted_pt;
		bool dma_allow_after_demote;
		bool mmio_allow_kern_rw;
		bool mmio_refuse_el0;
		bool mmio_refuse_exec;
		bool s2_refuse_carveout;
		bool s2_refuse_dart_mmio;
		bool s2_pt_promote_ok;
		bool s2_pte_refuse_carveout;
		bool s2_pte_refuse_s1_pt;
		bool s2_pte_allow_normal;
		bool s2_pt_demote_ok;
		bool mmio_slot8_read_ok;
		bool mmio_slot8_write_fault;
	} m2bc;
};

static struct ppl_selftest_state ppl_st;

#define safe_mrs_raw(reg_str, val_out) ({		\
	int __err = 0;					\
	u64 __val = 0;					\
	asm volatile(					\
		"1: mrs %0, " reg_str "\n"		\
		"2:\n"					\
		_ASM_EXTABLE_KACCESS_ERR_ZERO(1b, 2b, %w1, wzr) \
		: "=r"(__val), "+r"(__err)		\
		:					\
		: "memory");				\
	*(val_out) = __val;				\
	__err;						\
})

#define safe_msr_raw(reg_str, val) ({			\
	int __err = 0;					\
	u64 __val = (val);				\
	asm volatile(					\
		"1: msr " reg_str ", %1\n"		\
		"2: isb\n"				\
		"3:\n"					\
		_ASM_EXTABLE_KACCESS_ERR_ZERO(1b, 3b, %w0, wzr) \
		_ASM_EXTABLE_KACCESS_ERR_ZERO(2b, 3b, %w0, wzr) \
		: "+r"(__err)				\
		: "r"(__val)				\
		: "memory");				\
	__err;						\
})

static __always_inline s64 ppl_gl2_fast_call(u64 op, u64 a0, u64 a1, u64 a2,
					     u64 *out_x1)
{
	if (static_branch_unlikely(&apple_gl2_gxf_direct_ok))
		return apple_gl2_genter_direct(op, a0, a1, a2, out_x1);
	return apple_gl2_call(op, a0, a1, a2, out_x1);
}

void __apple_gl2_ppl_write_entry(u64 *entryp, u64 val, u32 level)
{
	s64 rc = ppl_gl2_fast_call(GL2_PPL_OP_WRITE_PTE, (u64)(uintptr_t)entryp,
				   val, level, NULL);
	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: WRITE_PTE rejected (va=%p val=%#llx lvl=%u rc=%lld)\n",
				   entryp, val, level, rc);
}
EXPORT_SYMBOL_GPL(__apple_gl2_ppl_write_entry);

u64 __apple_gl2_ppl_cmpxchg_entry(u64 *entryp, u64 old_val, u64 new_val)
{
	u64 prev = old_val;
	s64 rc = ppl_gl2_fast_call(GL2_PPL_OP_CMPXCHG_PTE, (u64)(uintptr_t)entryp,
				   old_val, new_val, &prev);
	if (unlikely(rc)) {
		pr_err_ratelimited("apple-gl2-ppl: CMPXCHG_PTE rejected (va=%p old=%#llx new=%#llx rc=%lld)\n",
				   entryp, old_val, new_val, rc);
		/* Return old_val so cmpxchg retry loops terminate fail-closed instead of spinning. */
		return old_val;
	}
	return prev;
}
EXPORT_SYMBOL_GPL(__apple_gl2_ppl_cmpxchg_entry);

u64 __apple_gl2_ppl_xchg_entry(u64 *entryp, u64 new_val)
{
	u64 prev = 0;
	s64 rc = ppl_gl2_fast_call(GL2_PPL_OP_XCHG_PTE, (u64)(uintptr_t)entryp,
				   new_val, 0, &prev);
	if (unlikely(rc)) {
		pr_err_ratelimited("apple-gl2-ppl: XCHG_PTE rejected (va=%p new=%#llx rc=%lld)\n",
				   entryp, new_val, rc);
		return READ_ONCE(*entryp);
	}
	return prev;
}
EXPORT_SYMBOL_GPL(__apple_gl2_ppl_xchg_entry);

static DEFINE_PER_CPU_ALIGNED(struct gl2_ppl_pte_batch_entry[GL2_PPL_BATCH_MAX],
			      ppl_mprot_batch_buf);
static DEFINE_PER_CPU_ALIGNED(struct gl2_ppl_pte_batch_entry[GL2_PPL_BATCH_MAX],
			      ppl_write_batch_buf);

struct gl2_ppl_pte_batch_entry *apple_gl2_ppl_batch_buf(void)
{
	return this_cpu_ptr(ppl_mprot_batch_buf);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_batch_buf);

void apple_gl2_ppl_batch_modify_prot_submit(struct gl2_ppl_pte_batch_entry *buf,
					    u32 count)
{
	u64 done = 0;
	s64 rc;

	if (unlikely(!count))
		return;

	rc = ppl_gl2_fast_call(GL2_PPL_OP_WRITE_PTE_BATCH,
			       (u64)(uintptr_t)buf,
			       (u64)count | ((u64)GL2_PPL_BATCH_MODE_MODIFY_PROT << 16),
			       PTE_DIRTY, &done);
	if (likely(rc == 0))
		return;

	if (done > count)
		done = count;
	for (u32 i = (u32)done; i < count; i++) {
		u64 *ptep = (u64 *)(uintptr_t)buf[i].entry_va;
		u64 target = buf[i].new_val;
		u64 prev = __apple_gl2_ppl_xchg_entry(ptep, 0ULL);

		if (prev & PTE_AF)
			target |= PTE_AF;
		if ((prev & PTE_DIRTY) ||
		    ((prev & PTE_VALID) && (prev & PTE_WRITE) && !(prev & PTE_RDONLY)))
			target |= PTE_DIRTY;
		__apple_gl2_ppl_write_entry(ptep, target, 3);
	}
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_batch_modify_prot_submit);

void apple_gl2_ppl_batch_write_ptes(pte_t *ptep, pte_t pte, unsigned int nr)
{
	struct gl2_ppl_pte_batch_entry *buf;

	preempt_disable();
	buf = this_cpu_ptr(ppl_write_batch_buf);

	while (nr) {
		unsigned int chunk = min_t(unsigned int, nr, GL2_PPL_BATCH_MAX);
		u64 done = 0;
		s64 rc;

		for (unsigned int i = 0; i < chunk; i++) {
			buf[i].entry_va = (u64)(uintptr_t)(ptep + i);
			buf[i].new_val = pte_val(pte);
			pte = pte_advance_pfn(pte, 1);
		}

		rc = ppl_gl2_fast_call(GL2_PPL_OP_WRITE_PTE_BATCH,
				       (u64)(uintptr_t)buf,
				       (u64)chunk | ((u64)GL2_PPL_BATCH_MODE_WRITE << 16),
				       0, &done);
		if (unlikely(rc != 0)) {
			if (done > chunk)
				done = chunk;
			for (unsigned int i = (unsigned int)done; i < chunk; i++)
				__apple_gl2_ppl_write_entry((u64 *)(uintptr_t)buf[i].entry_va,
							    buf[i].new_val, 3);
		}
		ptep += chunk;
		nr -= chunk;
	}

	preempt_enable();
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_batch_write_ptes);

pte_t apple_gl2_ppl_batch_clear_ptes(pte_t *ptep, unsigned int nr)
{
	pte_t res = __pte(0);
	bool have_first = false;

	while (nr) {
		unsigned long off = (unsigned long)ptep & (PAGE_SIZE - 1);
		unsigned int max_in_page = (PAGE_SIZE - off) / sizeof(pte_t);
		unsigned int chunk = min3(nr, GL2_PPL_BATCH_MAX, max_in_page);
		u64 folded = 0;
		s64 rc;

		rc = ppl_gl2_fast_call(GL2_PPL_OP_WRITE_PTE_BATCH,
				       (u64)(uintptr_t)ptep,
				       (u64)chunk | ((u64)GL2_PPL_BATCH_MODE_CLEAR << 16),
				       PTE_DIRTY, &folded);
		if (likely(rc == 0)) {
			pte_t cpte = __pte(folded);

			if (!have_first) {
				res = cpte;
				have_first = true;
			} else {
				if (pte_dirty(cpte))
					res = pte_mkdirty(res);
				if (pte_young(cpte))
					res = pte_mkyoung(res);
			}
		} else {
			for (unsigned int i = 0; i < chunk; i++) {
				pte_t tmp = __pte(__apple_gl2_ppl_xchg_entry(
						(u64 *)(ptep + i), 0ULL));

				if (!have_first) {
					res = tmp;
					have_first = true;
				} else {
					if (pte_dirty(tmp))
						res = pte_mkdirty(res);
					if (pte_young(tmp))
						res = pte_mkyoung(res);
				}
			}
		}
		ptep += chunk;
		nr -= chunk;
	}

	if (pte_sw_dirty(res))
		res = pte_mkdirty(res);
	return res;
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_batch_clear_ptes);

void apple_gl2_ppl_set_ttbr0(u64 val)
{
	u64 rb = 0;
	s64 rc = apple_gl2_call(GL2_PPL_OP_SET_TTBR0, val, 0, 0, &rb);

	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: SET_TTBR0 rejected (val=%#llx rc=%lld)\n",
				   val, rc);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_set_ttbr0);

void apple_gl2_ppl_set_tcr(u64 clear_mask, u64 set_val)
{
	u64 rb = 0;
	s64 rc = apple_gl2_call(GL2_PPL_OP_SET_TCR, clear_mask, set_val, 0, &rb);

	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: SET_TCR rejected (clr=%#llx set=%#llx rc=%lld)\n",
				   clear_mask, set_val, rc);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_set_tcr);

void apple_gl2_ppl_set_sctlr(u64 clear_mask, u64 set_val)
{
	u64 rb = 0;
	s64 rc = apple_gl2_call(GL2_PPL_OP_SET_SCTLR, clear_mask, set_val, 0, &rb);

	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: SET_SCTLR rejected (clr=%#llx set=%#llx rc=%lld)\n",
				   clear_mask, set_val, rc);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_set_sctlr);

void apple_gl2_ppl_write_hcr(u64 val)
{
	s64 rc = apple_gl2_call(GL2_PPL_OP_WRITE_HCR, val, 0, 0, NULL);

	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: WRITE_HCR rejected (val=%#llx rc=%lld)\n",
				   val, rc);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_write_hcr);

void apple_gl2_ppl_load_stage2(u64 vtcr, u64 vttbr)
{
	s64 rc = apple_gl2_call(GL2_PPL_OP_LOAD_STAGE2, vtcr, vttbr, 0, NULL);

	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: LOAD_STAGE2 rejected (vtcr=%#llx vttbr=%#llx rc=%lld)\n",
				   vtcr, vttbr, rc);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_load_stage2);

void apple_gl2_ppl_write_hcrx(u64 val)
{
	s64 rc = apple_gl2_call(GL2_PPL_OP_WRITE_HCRX, val, 0, 0, NULL);

	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: WRITE_HCRX rejected (val=%#llx rc=%lld)\n",
				   val, rc);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_write_hcrx);

void apple_gl2_ppl_switch_mm(u64 reserved_ttbr0, u64 new_ttbr0, u64 tg0_or_keep)
{
	s64 rc = ppl_gl2_fast_call(GL2_PPL_OP_SWITCH_MM, reserved_ttbr0,
				   new_ttbr0, tg0_or_keep, NULL);

	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: SWITCH_MM rejected (res=%#llx new=%#llx tg0=%#llx rc=%lld)\n",
				   reserved_ttbr0, new_ttbr0, tg0_or_keep, rc);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_switch_mm);

void apple_gl2_ppl_write_s2_pte(u64 *entryp, u64 val, u32 level)
{
	s64 rc = ppl_gl2_fast_call(GL2_PPL_OP_WRITE_S2_PTE, (u64)(uintptr_t)entryp,
				   val, level, NULL);
	if (unlikely(rc))
		pr_err_ratelimited("apple-gl2-ppl: WRITE_S2_PTE rejected (va=%p val=%#llx lvl=%u rc=%lld)\n",
				   entryp, val, level, rc);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_write_s2_pte);

u64 apple_gl2_ppl_cmpxchg_s2_pte(u64 *entryp, u64 old_val, u64 new_val, u32 level)
{
	u64 prev = old_val;
	u64 va_lvl = ((u64)(uintptr_t)entryp & ~3ULL) | (level & 3ULL);
	s64 rc = ppl_gl2_fast_call(GL2_PPL_OP_CMPXCHG_S2_PTE, va_lvl,
				   old_val, new_val, &prev);
	if (unlikely(rc)) {
		pr_err_ratelimited("apple-gl2-ppl: CMPXCHG_S2_PTE rejected (va=%p old=%#llx new=%#llx lvl=%u rc=%lld)\n",
				   entryp, old_val, new_val, level, rc);
		return old_val;
	}
	return prev;
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_cmpxchg_s2_pte);

static pte_t *apple_gl2_ppl_find_linear_pte(unsigned long linear_va);

void apple_gl2_ppl_s2_pt_promote(void *table, size_t size)
{
	unsigned long va = (unsigned long)table;
	size_t off;

	if (!ppl_initialized || !va || !PAGE_ALIGNED(va))
		return;
	for (off = 0; off < size; off += PAGE_SIZE) {
		if (apple_gl2_ppl_pt_promote(va + off, GL2_PPL_TYPE_S2_PT) == 0)
			atomic64_inc(&ppl_dyn_promoted);
		else
			atomic64_inc(&ppl_dyn_promote_fail);
	}
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_s2_pt_promote);

void apple_gl2_ppl_s2_pt_demote(void *table, size_t size, u32 level)
{
	unsigned long va = (unsigned long)table;
	size_t off;

	if (!ppl_initialized || !va || !PAGE_ALIGNED(va))
		return;
	for (off = 0; off < size; off += PAGE_SIZE) {
		unsigned long pva = va + off;
		phys_addr_t pa = virt_to_phys((void *)pva);
		s64 type = apple_gl2_call(GL2_PPL_OP_QUERY_PA, pa, 0, 0, NULL);
		pte_t *ptep;
		s64 rc;

		if (type != GL2_PPL_TYPE_S2_PT)
			continue;
		ptep = apple_gl2_ppl_find_linear_pte(pva);
		if (!ptep)
			continue;
		rc = apple_gl2_call(GL2_PPL_OP_S2_PT_DEMOTE, pva,
				    (u64)(uintptr_t)ptep, level, NULL);
		if (rc == 0)
			atomic64_inc(&ppl_dyn_demoted);
		else
			pr_err_ratelimited("apple-gl2-ppl: S2_PT_DEMOTE failed (va=%#lx pa=%pa rc=%lld)\n",
					   pva, &pa, rc);
	}
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_s2_pt_demote);

void apple_gl2_ppl_mmio_write32(u32 val, void __iomem *addr)
{
	if (apple_gl2_ppl_mmio_lock_active()) {
		s64 rc = ppl_gl2_fast_call(GL2_PPL_OP_MMIO_WRITE32,
					   (u64)(uintptr_t)(__force void *)addr,
					   (u64)val, 0, NULL);
		if (unlikely(rc))
			pr_err_ratelimited("apple-gl2-ppl: MMIO_WRITE32 rejected (va=%p val=%#x rc=%lld)\n",
					   addr, val, rc);
		return;
	}
	writel(val, addr);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_mmio_write32);

static int apple_gl2_ppl_lock_mmio_range(unsigned long va, size_t size)
{
	unsigned long start = ALIGN_DOWN(va, PAGE_SIZE);
	unsigned long end = ALIGN(va + size, PAGE_SIZE);
	unsigned long cur;
	int locked = 0;

	if (!ppl_initialized || !va || !size)
		return 0;

	for (cur = start; cur < end; cur += PAGE_SIZE) {
		pte_t *ptep = apple_gl2_ppl_find_linear_pte(cur);
		s64 rc;

		if (!ptep)
			continue;
		rc = apple_gl2_call(GL2_PPL_OP_LOCK_MMIO_VA, cur,
				    (u64)(uintptr_t)ptep, 0, NULL);
		if (rc == 0)
			locked++;
		else
			pr_warn_ratelimited("apple-gl2-ppl: LOCK_MMIO_VA failed (va=%#lx rc=%lld)\n",
					    cur, rc);
	}
	return locked;
}

void apple_gl2_ppl_track_mmio_va(void __iomem *va, size_t size)
{
	unsigned long flags;
	unsigned long v = (unsigned long)(__force void *)va;
	bool already_locked;

	if (!v || !size)
		return;

	spin_lock_irqsave(&ppl_mmio_track_lock, flags);
	already_locked = ppl_boot_locked;
	if (ppl_mmio_tracked_cnt < GL2_PPL_MAX_MMIO) {
		u32 i;
		bool dup = false;

		for (i = 0; i < ppl_mmio_tracked_cnt; i++) {
			if (ppl_mmio_tracked[i].va == v &&
			    ppl_mmio_tracked[i].size == size) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			ppl_mmio_tracked[ppl_mmio_tracked_cnt].va = v;
			ppl_mmio_tracked[ppl_mmio_tracked_cnt].size = size;
			ppl_mmio_tracked_cnt++;
		}
	}
	spin_unlock_irqrestore(&ppl_mmio_track_lock, flags);

	if (already_locked)
		apple_gl2_ppl_lock_mmio_range(v, size);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_track_mmio_va);

void apple_gl2_ppl_pt_promote_alloc(void *table, u32 pt_type)
{
	unsigned long va = (unsigned long)table;
	int rc;

	if (!ppl_initialized || !va || !PAGE_ALIGNED(va))
		return;
	rc = apple_gl2_ppl_pt_promote(va, pt_type);
	if (rc == 0) {
		atomic64_inc(&ppl_dyn_promoted);
	} else {
		phys_addr_t pa = virt_to_phys(table);

		atomic64_inc(&ppl_dyn_promote_fail);
		pr_err_ratelimited("apple-gl2-ppl: PT_PROMOTE failed (pa=%pa type=%u rc=%d)\n",
				   &pa, pt_type, rc);
	}
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_pt_promote_alloc);

static inline u32 ppl_pt_level_from_type(u64 type)
{
	if (type == GL2_PPL_TYPE_PT_L3_USER)
		return 3U;
	if (type >= GL2_PPL_TYPE_PT_L0_USER && type <= GL2_PPL_TYPE_PT_L2_USER)
		return (u32)(type - GL2_PPL_TYPE_PT_L0_USER);
	if (type >= GL2_PPL_TYPE_PT_L0 && type <= GL2_PPL_TYPE_PT_L3_KERN)
		return (u32)(type - GL2_PPL_TYPE_PT_L0);
	return 3U;
}

void apple_gl2_ppl_maybe_demote_va(void *table)
{
	unsigned long va = (unsigned long)table;
	pte_t *ptep;
	u64 cur_type = 0;
	s64 rc;

	if (!ppl_initialized || !va || !PAGE_ALIGNED(va))
		return;
	ptep = apple_gl2_ppl_find_linear_pte(va);
	if (!ptep)
		return;
	/*
	 * Call PT_DEMOTE directly without a preliminary QUERY_PA round-trip:
	 *  - 0: demoted cleanly
	 *  - -EINVAL: not a promoted PT page (no-op)
	 *  - -EBUSY: non-empty PT page, cur_type returned in x1
	 */
	rc = ppl_gl2_fast_call(GL2_PPL_OP_PT_DEMOTE, va,
			       (u64)(uintptr_t)ptep, 0, &cur_type);
	if (rc == -EINVAL)
		return;
	if (rc == -EBUSY) {
		u64 *entries = (u64 *)va;
		u32 lvl = ppl_pt_level_from_type(cur_type);
		size_t i;

		if (cur_type == GL2_PPL_TYPE_S2_PT)
			return;
		for (i = 0; i < PAGE_SIZE / sizeof(u64); i++) {
			if (READ_ONCE(entries[i]))
				ppl_gl2_fast_call(GL2_PPL_OP_WRITE_PTE,
						  (u64)(uintptr_t)&entries[i],
						  0, lvl, NULL);
		}
		rc = ppl_gl2_fast_call(GL2_PPL_OP_PT_DEMOTE, va,
				       (u64)(uintptr_t)ptep, 0, NULL);
	}
	if (rc == 0) {
		atomic64_inc(&ppl_dyn_demoted);
	} else {
		phys_addr_t pa = virt_to_phys(table);

		pr_err_ratelimited("apple-gl2-ppl: PT_DEMOTE failed (va=%#lx pa=%pa rc=%lld)\n",
				   va, &pa, rc);
	}
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_maybe_demote_va);

void apple_gl2_ppl_maybe_demote_ptdesc(struct ptdesc *pt)
{
	if (!ppl_initialized || !pt)
		return;
	apple_gl2_ppl_maybe_demote_va(ptdesc_address(pt));
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_maybe_demote_ptdesc);

/* Walk init_mm to find the 16 KiB linear-map leaf PTE for linear_va. */
static pte_t *apple_gl2_ppl_find_linear_pte(unsigned long linear_va)
{
	pgd_t *pgdp = pgd_offset_k(linear_va);
	p4d_t *p4dp;
	pud_t *pudp;
	pmd_t *pmdp;
	pte_t *ptep;

	if (pgd_none(*pgdp))
		return NULL;
	p4dp = p4d_offset(pgdp, linear_va);
	if (p4d_none(*p4dp))
		return NULL;
	pudp = pud_offset(p4dp, linear_va);
	if (pud_none(*pudp) || pud_leaf(*pudp))
		return NULL;
	pmdp = pmd_offset(pudp, linear_va);
	if (pmd_none(*pmdp) || pmd_leaf(*pmdp))
		return NULL;
	ptep = pte_offset_kernel(pmdp, linear_va);
	if (!ptep || !pte_valid(__ptep_get(ptep)))
		return NULL;
	return ptep;
}

int apple_gl2_ppl_pt_promote(unsigned long linear_va, u32 pt_type)
{
	pte_t *ptep;
	s64 rc;

	if (!ppl_initialized || !IS_ALIGNED(linear_va, PAGE_SIZE))
		return -EINVAL;

	ptep = apple_gl2_ppl_find_linear_pte(linear_va);
	if (!ptep)
		return -ENOENT;

	rc = ppl_gl2_fast_call(GL2_PPL_OP_PT_PROMOTE, linear_va,
			       (u64)(uintptr_t)ptep, pt_type, NULL);
	return (int)rc;
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_pt_promote);

int apple_gl2_ppl_pt_demote(unsigned long linear_va)
{
	pte_t *ptep;
	s64 rc;

	if (!ppl_initialized || !IS_ALIGNED(linear_va, PAGE_SIZE))
		return -EINVAL;

	ptep = apple_gl2_ppl_find_linear_pte(linear_va);
	if (!ptep)
		return -ENOENT;

	rc = apple_gl2_call(GL2_PPL_OP_PT_DEMOTE, linear_va,
			    (u64)(uintptr_t)ptep, 0, NULL);
	return (int)rc;
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_pt_demote);

int apple_gl2_ppl_register_mmio(phys_addr_t base, size_t size,
				u32 kind, u32 flags)
{
	u64 kf = ((u64)flags << 16) | (u64)kind;

	if (!ppl_initialized)
		return -ENODEV;
	return (int)apple_gl2_call(GL2_PPL_OP_REGISTER_MMIO, base, size, kf, NULL);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_register_mmio);

void apple_gl2_ppl_cpu_rearm(void)
{
	u64 gxf = READ_ONCE(ppl_target_gxf_lock);
	u64 vmsa = READ_ONCE(ppl_target_vmsa_lock);
	u64 cur_gxf = 0, rb = 0;

	if (!ppl_initialized)
		return;
	if (gxf) {
		if (safe_mrs_raw("s3_6_c15_c1_2", &cur_gxf) != 0 ||
		    (cur_gxf & APPLE_GXF_CONFIG_LOCKS)) {
			apple_gl2_set_cpu_gxf_persistent(true);
		} else {
			apple_gl2_set_cpu_gxf_persistent(false);
			if (apple_gl2_call(GL2_PPL_OP_LOCK_GXF, gxf, 0, 0, &rb) == 0)
				apple_gl2_set_cpu_gxf_persistent(true);
		}
	}
	if (vmsa)
		apple_gl2_call(GL2_PPL_OP_LOCK_VMSA, vmsa, 0, 0, &rb);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_cpu_rearm);

static void apple_gl2_ppl_run_basic_selftest(void)
{
	struct page *pt_page = NULL, *data_page = NULL;
	unsigned long pt_va;
	phys_addr_t pt_pa, data_pa, carve_pa;
	u64 x1 = 0, tmp = 0x1122334455667788ULL;
	u64 slot3, slot11, slot0, slot1, slot8;
	s64 rc;

	memset(&ppl_st, 0, offsetof(struct ppl_selftest_state, lock_gxf_ran));
	ppl_st.ran = true;

	rc = apple_gl2_call(GL2_PPL_OP_INFO, 0, 0, 0, &x1);
	ppl_st.info_ok = (rc >= 0) && (rc & GL2_PPL_CAP_PRESENT);

	carve_pa = apple_gl2_ftpm_carveout_phys();
	ppl_st.query_carveout_ok =
		carve_pa &&
		apple_gl2_call(GL2_PPL_OP_QUERY_PA, carve_pa + GL2_FTPM_STATE_OFF,
			       0, 0, NULL) == GL2_PPL_TYPE_PRIVATE &&
		apple_gl2_call(GL2_PPL_OP_QUERY_PA, carve_pa + GL2_FTPM_RO_OFF,
			       0, 0, NULL) == GL2_PPL_TYPE_RO_VIEW &&
		apple_gl2_call(GL2_PPL_OP_QUERY_PA, carve_pa + GL2_FTPM_MBOX_OFF,
			       0, 0, NULL) == GL2_PPL_TYPE_MAILBOX &&
		apple_gl2_call(GL2_PPL_OP_QUERY_PA, carve_pa + GL2_FTPM_STACKS_OFF,
			       0, 0, NULL) == GL2_PPL_TYPE_PRIVATE;

	/* Read-only register telemetry from GL2 */
	apple_gl2_call(GL2_PPL_OP_PROBE_REG, GL2_PPL_REG_GXF_CONFIG, 0, 0, &ppl_st.reg_gxf_config);
	apple_gl2_call(GL2_PPL_OP_PROBE_REG, GL2_PPL_REG_VMSA_LOCK, 0, 0, &ppl_st.reg_vmsa_lock);
	apple_gl2_call(GL2_PPL_OP_PROBE_REG, GL2_PPL_REG_SPRR_CONFIG, 0, 0, &ppl_st.reg_sprr_config);
	apple_gl2_call(GL2_PPL_OP_PROBE_REG, GL2_PPL_REG_TTBR0, 0, 0, &ppl_st.reg_ttbr0);
	apple_gl2_call(GL2_PPL_OP_PROBE_REG, GL2_PPL_REG_TTBR1, 0, 0, &ppl_st.reg_ttbr1);
	apple_gl2_call(GL2_PPL_OP_PROBE_REG, GL2_PPL_REG_HCR_EL2, 0, 0, &ppl_st.reg_hcr_el2);
	apple_gl2_call(GL2_PPL_OP_PROBE_REG, GL2_PPL_REG_SPR_LOCKDOWN, 0, 0, &ppl_st.reg_spr_lockdown);

	pt_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	data_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!pt_page || !data_page)
		goto out_free;

	pt_va = (unsigned long)page_address(pt_page);
	pt_pa = page_to_phys(pt_page);
	data_pa = page_to_phys(data_page);

	{
		pte_t *lp = apple_gl2_ppl_find_linear_pte(pt_va);
		u64 pte_orig = lp ? pte_val(READ_ONCE(*lp)) : 0;

		/* Promote pt_page -> PT_L3 (linear map transitions Slot 3 -> Slot 8 G:RW, N:RO) */
		ppl_st.promote_ok = (apple_gl2_ppl_pt_promote(pt_va, GL2_PPL_TYPE_PT_L3) == 0);
		if (!ppl_st.promote_ok)
			goto out_free;
		pr_info("apple-gl2-ppl: selftest pt_va=%#lx orig_pte=%#llx slot8_pte=%#llx\n",
			pt_va, pte_orig, lp ? pte_val(READ_ONCE(*lp)) : 0ULL);
	}

	/* Normal EL2 write MUST hardware-fault; normal EL2 read MUST succeed */
	ppl_st.el2_write_pt_blocked =
		copy_to_kernel_nofault((void *)pt_va, &tmp, sizeof(tmp)) == -EFAULT;
	ppl_st.el2_read_pt_ok =
		copy_from_kernel_nofault(&tmp, (void *)pt_va, sizeof(tmp)) == 0 &&
		tmp == 0;

	/* Valid L3 descriptors */
	slot3 = (data_pa & 0x0000ffffffffc000ULL) | PTE_VALID | PTE_TYPE_PAGE |
		PTE_AF | PTE_SHARED | PTE_PXN | PTE_UXN | PTE_WRITE;
	slot11 = (data_pa & 0x0000ffffffffc000ULL) | PTE_VALID | PTE_TYPE_PAGE |
		 PTE_AF | PTE_SHARED | PTE_RDONLY | PTE_PXN | PTE_UXN;
	slot0 = (data_pa & 0x0000ffffffffc000ULL) | PTE_VALID | PTE_TYPE_PAGE | PTE_AF;
	slot1 = (data_pa & 0x0000ffffffffc000ULL) | PTE_VALID | PTE_TYPE_PAGE | PTE_AF | PTE_PXN;
	slot8 = (data_pa & 0x0000ffffffffc000ULL) | PTE_VALID | PTE_TYPE_PAGE | PTE_AF | PTE_RDONLY;

	/* GL2 WRITE / CMPXCHG / XCHG on the Slot-8 page MUST succeed */
	ppl_st.gl2_write_pte_ok =
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va, slot3, 3, NULL) == 0 &&
		READ_ONCE(*(u64 *)pt_va) == slot3;

	x1 = 0;
	ppl_st.gl2_cmpxchg_pte_ok =
		apple_gl2_call(GL2_PPL_OP_CMPXCHG_PTE, pt_va, slot3, slot11, &x1) == 0 &&
		x1 == slot3 && READ_ONCE(*(u64 *)pt_va) == slot11;

	x1 = 0;
	ppl_st.gl2_xchg_pte_ok =
		apple_gl2_call(GL2_PPL_OP_XCHG_PTE, pt_va, slot3, 0, &x1) == 0 &&
		x1 == slot11 && READ_ONCE(*(u64 *)pt_va) == slot3;

	/* Adversarial policy refusals */
	ppl_st.refuse_private_alias =
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8,
			       ((carve_pa + GL2_FTPM_STATE_OFF) & 0x0000ffffffffc000ULL) |
			       PTE_VALID | PTE_TYPE_PAGE | PTE_AF | PTE_PXN | PTE_UXN | PTE_WRITE,
			       3, NULL) == -EPERM;
	ppl_st.refuse_slot0_forge =
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8, slot0, 3, NULL) == -EPERM;
	ppl_st.refuse_slot1_forge =
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8, slot1, 3, NULL) == -EPERM;
	ppl_st.refuse_slot8_forge =
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8, slot8, 3, NULL) == -EPERM;
	ppl_st.refuse_pt_rw_alias =
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8,
			       (pt_pa & 0x0000ffffffffc000ULL) | PTE_VALID | PTE_TYPE_PAGE |
			       PTE_AF | PTE_PXN | PTE_UXN | PTE_WRITE,
			       3, NULL) == -EPERM;
	ppl_st.refuse_pt_dbm_alias =
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8,
			       (pt_pa & 0x0000ffffffffc000ULL) | PTE_VALID | PTE_TYPE_PAGE |
			       PTE_AF | PTE_RDONLY | PTE_PXN | PTE_UXN | PTE_WRITE,
			       3, NULL) == -EPERM;
	ppl_st.allow_pt_ro_alias =
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8,
			       (pt_pa & 0x0000ffffffffc000ULL) | PTE_VALID | PTE_TYPE_PAGE |
			       PTE_AF | PTE_RDONLY | PTE_PXN | PTE_UXN,
			       3, NULL) == 0;

	/* Non-zero PT_DEMOTE MUST be refused (-EBUSY) */
	ppl_st.refuse_nonzero_demote = (apple_gl2_ppl_pt_demote(pt_va) == -EBUSY);

	/* Clear entries -> clean demote back to NORMAL + Slot 3 */
	apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va, 0, 3, NULL);
	apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8, 0, 3, NULL);
	ppl_st.demote_ok = (apple_gl2_ppl_pt_demote(pt_va) == 0);
	{
		pte_t *lp = apple_gl2_ppl_find_linear_pte(pt_va);

		pr_info("apple-gl2-ppl: selftest demote_ok=%d restored_pte=%#llx\n",
			ppl_st.demote_ok, lp ? pte_val(READ_ONCE(*lp)) : 0ULL);
	}

	tmp = 0x55aa55aa55aa55aaULL;
	ppl_st.el2_write_after_demote_ok =
		ppl_st.demote_ok &&
		copy_to_kernel_nofault((void *)pt_va, &tmp, sizeof(tmp)) == 0 &&
		READ_ONCE(*(u64 *)pt_va) == tmp;

out_free:
	if (pt_page && ppl_st.demote_ok)
		__free_page(pt_page);
	if (data_page)
		__free_page(data_page);
}

/*
 * Non-destructive EL2 MSR write probe:
 *  0 = writable (restored to cur immediately)
 *  1 = trapped to EL2 (VBAR_EL1 / ex_table -EFAULT)
 *  2 = trapped to GL2 (VBAR_GL1 -> ro->ppl_trap_count incremented)
 *  3 = write-ignored (RAZ/WI hardware lock; readback unchanged)
 *  4 = MRS itself trapped to EL2 (GL-only / locked unreadable from EL2!)
 */
#define probe_msr_nondestructive(reg_str, cur_val, test_val) ({		\
	const struct gl2_ftpm_ro_view *__ro = apple_gl2_ftpm_ro_view();	\
	u64 __t0 = __ro ? READ_ONCE(__ro->ppl_trap_count) : 0;		\
	u64 __cur = (cur_val);						\
	u64 __tst = (test_val);						\
	int __st = 0;							\
	if (safe_msr_raw(reg_str, __cur) == -EFAULT) {			\
		__st = 1;						\
	} else if (__ro && READ_ONCE(__ro->ppl_trap_count) != __t0) {	\
		__st = 2;						\
	} else if (__tst != __cur) {					\
		u64 __t1 = __ro ? READ_ONCE(__ro->ppl_trap_count) : 0;	\
		if (safe_msr_raw(reg_str, __tst) == -EFAULT) {		\
			__st = 1;					\
		} else if (__ro && READ_ONCE(__ro->ppl_trap_count) != __t1) { \
			__st = 2;					\
		} else {						\
			u64 __rb = 0;					\
			if (safe_mrs_raw(reg_str, &__rb) == -EFAULT) {	\
				__st = 4;				\
			} else if (__rb == __cur) {			\
				__st = 3;				\
			} else {					\
				safe_msr_raw(reg_str, __cur);		\
				__st = 0;				\
			}						\
		}							\
	}								\
	__st;								\
})

static void ppl_probe_gxf_bit_on_cpu(void *info)
{
	int idx = (int)(uintptr_t)info;
	const struct gl2_ftpm_ro_view *ro = apple_gl2_ftpm_ro_view();
	unsigned long flags;
	u64 bit_mask = APPLE_GXF_EN | BIT_ULL(idx + 1);
	u64 rb_set = 0, rb_clear = 0, cur = 0, t0 = 0, tmp = 0;

	local_irq_save(flags);

	ppl_st.gxf_bits[idx].ran = true;
	ppl_st.gxf_bits[idx].cpu = smp_processor_id();
	ppl_st.gxf_bits[idx].mask = bit_mask;

	apple_gl2_call(GL2_PPL_OP_WRITE_GXF, bit_mask, 0, 0, &rb_set);
	ppl_st.gxf_bits[idx].rb_set = rb_set;

	if (safe_mrs_raw("s3_6_c15_c1_2", &cur) == -EFAULT)
		ppl_st.gxf_bits[idx].cfg_st = 4;
	else
		ppl_st.gxf_bits[idx].cfg_st =
			probe_msr_nondestructive("s3_6_c15_c1_2", cur, cur & ~1ULL);

	if (safe_mrs_raw("s3_6_c15_c8_1", &cur) == -EFAULT)
		ppl_st.gxf_bits[idx].enter_st = 4;
	else
		ppl_st.gxf_bits[idx].enter_st =
			probe_msr_nondestructive("s3_6_c15_c8_1", cur, cur ^ 0x1000ULL);

	if (safe_mrs_raw("s3_6_c15_c8_2", &cur) == -EFAULT)
		ppl_st.gxf_bits[idx].abort_st = 4;
	else
		ppl_st.gxf_bits[idx].abort_st =
			probe_msr_nondestructive("s3_6_c15_c8_2", cur, cur ^ 0x1000ULL);

	if (safe_mrs_raw("s3_6_c15_c10_2", &cur) == -EFAULT)
		ppl_st.gxf_bits[idx].vbar_gl1_st = 4;
	else
		ppl_st.gxf_bits[idx].vbar_gl1_st =
			probe_msr_nondestructive("s3_6_c15_c10_2", cur, cur ^ 0x1000ULL);

	t0 = ro ? READ_ONCE(ro->ppl_trap_count) : 0;
	ppl_st.gxf_bits[idx].null_rc = copy_from_kernel_nofault(&tmp, NULL, sizeof(tmp));
	ppl_st.gxf_bits[idx].null_gl2_traps =
		(ro ? READ_ONCE(ro->ppl_trap_count) : 0) - t0;

	ppl_st.gxf_bits[idx].ping_ok =
		(apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, NULL) == GL2_FTPM_PING_MAGIC);

	/* Attempt to clear non-sticky bit back to APPLE_GXF_EN */
	if (apple_gl2_call(GL2_PPL_OP_WRITE_GXF, APPLE_GXF_EN, 0, 0, &rb_clear) < 0) {
		ppl_st.gxf_bits[idx].rb_clear = rb_set;
		apple_gl2_set_cpu_gxf_persistent(true);
	} else {
		ppl_st.gxf_bits[idx].rb_clear = rb_clear;
		apple_gl2_set_cpu_gxf_persistent((rb_clear & ~APPLE_GXF_EN) != 0);
	}

	local_irq_restore(flags);
}

struct ppl_lock_gxf_arg {
	struct ppl_selftest_state *out;
	u64 mask;
};

static void ppl_lock_gxf_on_cpu(void *info)
{
	struct ppl_lock_gxf_arg *arg = info;
	struct ppl_selftest_state *out = arg ? arg->out : NULL;
	unsigned long flags;
	u64 target = (arg && arg->mask) ? arg->mask :
		(READ_ONCE(ppl_target_gxf_lock) ?: (APPLE_GXF_EN | APPLE_GXF_CONFIG_LOCKS));
	u64 gxf_rb = 0, cur_gxf = 0, cur_ent = 0, cur_abt = 0, cur_vbar = 0;
	s64 gxf_rc;

	local_irq_save(flags);

	gxf_rc = apple_gl2_call(GL2_PPL_OP_LOCK_GXF, target, 0, 0, &gxf_rb);
	if (gxf_rc == 0 && (gxf_rb & APPLE_GXF_EN))
		apple_gl2_set_cpu_gxf_persistent(true);

	if (out) {
		out->lock_gxf_ran = true;
		out->lock_gxf_rc = (int)gxf_rc;
		out->lock_gxf_rb = gxf_rb;

		/* Every normal-EL2 MRS/MSR probe uses safe_* with ex_table fixup. */
		if (safe_mrs_raw("s3_6_c15_c1_2", &cur_gxf) == -EFAULT)
			out->el2_msr_gxf_config_status = 4;
		else
			out->el2_msr_gxf_config_status =
				probe_msr_nondestructive("s3_6_c15_c1_2", cur_gxf, cur_gxf & ~1ULL);

		if (safe_mrs_raw("s3_6_c15_c8_1", &cur_ent) == -EFAULT)
			out->el2_msr_gxf_enter_status = 4;
		else
			out->el2_msr_gxf_enter_status =
				probe_msr_nondestructive("s3_6_c15_c8_1", cur_ent, cur_ent ^ 0x1000ULL);

		if (safe_mrs_raw("s3_6_c15_c8_2", &cur_abt) == -EFAULT)
			out->el2_msr_gxf_abort_status = 4;
		else
			out->el2_msr_gxf_abort_status =
				probe_msr_nondestructive("s3_6_c15_c8_2", cur_abt, cur_abt ^ 0x1000ULL);

		/* VBAR_GL1 is a guarded-bank register: verify normal-EL2 MRS traps safely. */
		if (safe_mrs_raw("s3_6_c15_c10_2", &cur_vbar) == -EFAULT)
			out->el2_msr_vbar_gl1_status = 4;
		else
			out->el2_msr_vbar_gl1_status =
				probe_msr_nondestructive("s3_6_c15_c10_2", cur_vbar, cur_vbar ^ 0x1000ULL);

		/* Ensure GXF stays enabled if it was writable */
		if (safe_mrs_raw("s3_6_c15_c1_2", &cur_gxf) == 0 && !(cur_gxf & APPLE_GXF_EN))
			safe_msr_raw("s3_6_c15_c1_2", gxf_rb ? gxf_rb : APPLE_GXF_EN);

		out->gl2_ping_after_gxf_ok =
			(apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, NULL) == GL2_FTPM_PING_MAGIC);
	}

	local_irq_restore(flags);
}

static void ppl_probe_gxf_reg_traps_on_cpu(void *info)
{
	struct ppl_selftest_state *out = info;
	unsigned long flags;
	u64 cur = 0, rb = 0;

	local_irq_save(flags);
	out->gxf_regs.ran = true;
	out->gxf_regs.cpu = smp_processor_id();

	/* Enable GXF_CONFIG_EL1 = 1 (without lock bits), verify live readback == 1, probe every __switch_to/KVM sysreg, then restore 0 */
	apple_gl2_call(GL2_PPL_OP_WRITE_GXF, APPLE_GXF_EN, 0, 0, &rb);
	apple_gl2_set_cpu_gxf_persistent(true);
	out->gxf_regs.gxf_live = 0;
	safe_mrs_raw("s3_6_c15_c1_2", &out->gxf_regs.gxf_live);

#define PROBE_ONE_REG(field, reg_str) do { \
	if (safe_mrs_raw(reg_str, &cur) == -EFAULT) \
		out->gxf_regs.field = 4; \
	else \
		out->gxf_regs.field = probe_msr_nondestructive(reg_str, cur, cur); \
} while (0)

	PROBE_ONE_REG(hcr_el2, "hcr_el2");
	PROBE_ONE_REG(actlr_el1, "actlr_el1");
	PROBE_ONE_REG(cpacr_el1, "cpacr_el1");
	PROBE_ONE_REG(sctlr_el1, "sctlr_el1");
	PROBE_ONE_REG(tcr_el1, "tcr_el1");
	PROBE_ONE_REG(ttbr0_el1, "ttbr0_el1");
	PROBE_ONE_REG(ttbr1_el1, "ttbr1_el1");
	PROBE_ONE_REG(vbar_el1, "vbar_el1");
	PROBE_ONE_REG(cntkctl_el1, "cntkctl_el1");
	PROBE_ONE_REG(contextidr_el1, "contextidr_el1");
	PROBE_ONE_REG(tpidr_el0, "tpidr_el0");
	PROBE_ONE_REG(sprr_user, "s3_6_c15_c1_5");
	PROBE_ONE_REG(sprr_umask0, "s3_6_c15_c3_0");
	PROBE_ONE_REG(apiakeylo_el1, "s3_0_c2_c1_0");
	PROBE_ONE_REG(por_el0, "s3_0_c10_c2_4");
	PROBE_ONE_REG(sctlr_el12, "s3_5_c1_c0_0");
	PROBE_ONE_REG(tcr_el12, "s3_5_c2_c0_2");
	PROBE_ONE_REG(ttbr0_el12, "s3_5_c2_c0_0");
	PROBE_ONE_REG(ttbr1_el12, "s3_5_c2_c0_1");
	PROBE_ONE_REG(vtcr_el2, "vtcr_el2");
	PROBE_ONE_REG(vttbr_el2, "vttbr_el2");
	PROBE_ONE_REG(hcrx_el2, "s3_4_c1_c2_2");
	PROBE_ONE_REG(cptr_el2, "cptr_el2");
	PROBE_ONE_REG(hstr_el2, "hstr_el2");
	PROBE_ONE_REG(vpidr_el2, "vpidr_el2");
	PROBE_ONE_REG(vmpidr_el2, "vmpidr_el2");
	PROBE_ONE_REG(cntvoff_el2, "cntvoff_el2");

#undef PROBE_ONE_REG

	/* Restore GXF_CONFIG_EL1 = 0 cleanly so this CPU stays 100% normal */
	safe_msr_raw("s3_6_c15_c1_2", 0ULL);
	apple_gl2_set_cpu_gxf_persistent(false);
	local_irq_restore(flags);
}

static void ppl_probe_gxf_aic_regs_on_cpu(void *info)
{
	struct ppl_selftest_state *out = info;
	unsigned long flags;
	u64 cur = 0, rb = 0, mpidr, retract_local, retract_global;

	local_irq_save(flags);
	out->gxf_aic.ran = true;
	out->gxf_aic.cpu = smp_processor_id();

	apple_gl2_call(GL2_PPL_OP_WRITE_GXF, APPLE_GXF_EN, 0, 0, &rb);
	apple_gl2_set_cpu_gxf_persistent(true);
	out->gxf_aic.gxf_live = 0;
	safe_mrs_raw("s3_6_c15_c1_2", &out->gxf_aic.gxf_live);

#define PROBE_AIC_RW(field, reg_str) do { \
	if (safe_mrs_raw(reg_str, &cur) == -EFAULT) \
		out->gxf_aic.field = 4; \
	else \
		out->gxf_aic.field = probe_msr_nondestructive(reg_str, cur, cur); \
} while (0)

#define PROBE_AIC_RO(field, reg_str) \
	(out->gxf_aic.field = (safe_mrs_raw(reg_str, &cur) == -EFAULT) ? 4 : 0)

	/* IPI_SR: reading is safe; writing 0 clears nothing */
	if (safe_mrs_raw("s3_5_c15_c1_1", &cur) == -EFAULT)
		out->gxf_aic.ipi_sr = 4;
	else
		out->gxf_aic.ipi_sr = (safe_msr_raw("s3_5_c15_c1_1", 0ULL) == -EFAULT) ? 1 : 0;

	/* IPI_RR_LOCAL / GLOBAL: write-only; retract self (type=1) is a harmless no-op */
	mpidr = read_cpuid_mpidr();
	retract_local = (1ULL << 28) | (mpidr & 0xffULL);
	retract_global = (1ULL << 28) | ((mpidr & 0xff00ULL) << 8) | (mpidr & 0xffULL);
	out->gxf_aic.ipi_rr_local =
		(safe_msr_raw("s3_5_c15_c0_0", retract_local) == -EFAULT) ? 1 : 0;
	out->gxf_aic.ipi_rr_global =
		(safe_msr_raw("s3_5_c15_c0_1", retract_global) == -EFAULT) ? 1 : 0;

	PROBE_AIC_RW(ipi_cr, "s3_5_c15_c3_1");
	PROBE_AIC_RW(vm_tmr_fiq, "s3_5_c15_c1_3");
	PROBE_AIC_RO(siq_cfg, "s3_4_c15_c10_4");
	PROBE_AIC_RW(pmcr0, "s3_1_c15_c0_0");
	PROBE_AIC_RW(upmcr0, "s3_7_c15_c0_4");
	PROBE_AIC_RO(upmsr, "s3_7_c15_c6_4");
	PROBE_AIC_RW(ich_hcr, "s3_4_c12_c11_0");
	PROBE_AIC_RO(ich_misr, "s3_4_c12_c11_2");
	PROBE_AIC_RW(cntp_ctl0, "cntp_ctl_el0");
	PROBE_AIC_RW(cntv_ctl0, "cntv_ctl_el0");
	PROBE_AIC_RW(cntp_ctl02, "s3_5_c14_c2_1");
	PROBE_AIC_RW(cntv_ctl02, "s3_5_c14_c3_1");
	PROBE_AIC_RO(amx_ctl, "s3_4_c15_c1_4");
	PROBE_AIC_RW(afpcr0, "s3_6_c15_c2_5");
	PROBE_AIC_RO(aspsr1, "s3_6_c15_c8_3");

#undef PROBE_AIC_RW
#undef PROBE_AIC_RO

	safe_msr_raw("s3_6_c15_c1_2", 0ULL);
	apple_gl2_set_cpu_gxf_persistent(false);
	local_irq_restore(flags);
}

static long ppl_probe_gxf_irq_spin_work(void *info)
{
	struct ppl_selftest_state *out = info;
	const struct gl2_ftpm_ro_view *ro = apple_gl2_ftpm_ro_view();
	unsigned long flags;
	u64 rb = 0, t0 = 0;

	preempt_disable();
	local_irq_save(flags);
	out->gxf_irq_spin.ran = true;
	out->gxf_irq_spin.cpu = smp_processor_id();
	t0 = ro ? READ_ONCE(ro->ppl_trap_count) : 0;
	apple_gl2_call(GL2_PPL_OP_WRITE_GXF, APPLE_GXF_EN, 0, 0, &rb);
	apple_gl2_set_cpu_gxf_persistent(true);
	out->gxf_irq_spin.gxf_before = 0;
	safe_mrs_raw("s3_6_c15_c1_2", &out->gxf_irq_spin.gxf_before);
	local_irq_restore(flags);

	/* Stay in kernel thread on this CPU with IRQs/FIQs live for 50ms (no WFI, no EL0) */
	mdelay(50);

	local_irq_save(flags);
	out->gxf_irq_spin.gxf_after = 0;
	safe_mrs_raw("s3_6_c15_c1_2", &out->gxf_irq_spin.gxf_after);
	out->gxf_irq_spin.gl2_traps = (ro ? READ_ONCE(ro->ppl_trap_count) : 0) - t0;
	out->gxf_irq_spin.last_trap_esr = ro ? READ_ONCE(ro->ppl_last_trap_esr) : 0;
	out->gxf_irq_spin.last_trap_elr = ro ? READ_ONCE(ro->ppl_last_trap_elr) : 0;
	out->gxf_irq_spin.ping_ok =
		(apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, NULL) == GL2_FTPM_PING_MAGIC);
	safe_msr_raw("s3_6_c15_c1_2", 0ULL);
	apple_gl2_set_cpu_gxf_persistent(false);
	local_irq_restore(flags);
	preempt_enable();
	return 0;
}

static void ppl_noop_ipi(void *unused)
{
}

struct ppl_wfi_work {
	struct work_struct work;
	struct ppl_selftest_state *out;
};

static void ppl_probe_gxf_wfi_workfn(struct work_struct *w)
{
	struct ppl_wfi_work *pw = container_of(w, struct ppl_wfi_work, work);
	struct ppl_selftest_state *out = pw->out;
	unsigned long flags;
	u64 rb = 0, gxf = 0, ent = 0, sprr = 0;

	preempt_disable();
	local_irq_save(flags);
	out->gxf_wfi.ran = true;
	out->gxf_wfi.cpu = smp_processor_id();
	apple_gl2_call(GL2_PPL_OP_WRITE_GXF, APPLE_GXF_EN, 0, 0, &rb);
	apple_gl2_set_cpu_gxf_persistent(true);

	/* Execute one real M4 stateless WFI; caller wakes us via IPI after 20ms */
	apple_cpu_wfi();

	out->gxf_wfi.gxf_rd_err = safe_mrs_raw("s3_6_c15_c1_2", &gxf);
	out->gxf_wfi.gxf_after = gxf;
	out->gxf_wfi.enter_rd_err = safe_mrs_raw("s3_6_c15_c8_1", &ent);
	out->gxf_wfi.enter_after = ent;
	out->gxf_wfi.sprr_rd_err = safe_mrs_raw("s3_6_c15_c1_0", &sprr);
	out->gxf_wfi.sprr_after = sprr;

	/* Verify apple_gl2_call self-heal & ping */
	out->gxf_wfi.ping_ok =
		(apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, NULL) == GL2_FTPM_PING_MAGIC);

	/* Restore clean GXF=0 state */
	safe_msr_raw("s3_6_c15_c1_2", 0ULL);
	apple_gl2_set_cpu_gxf_persistent(false);
	local_irq_restore(flags);
	preempt_enable();
}

static void ppl_lock_vmsa_ttbr1_on_cpu(void *info)
{
	u64 mask = *(u64 *)info;
	unsigned long flags;
	u64 rb = 0, cur_ttbr1, cur_vbar, t1_rb = 0;

	local_irq_save(flags);
	apple_gl2_call(GL2_PPL_OP_LOCK_VMSA, mask, 0, 0, &rb);
	if (smp_processor_id() == 0) {
		cur_ttbr1 = read_sysreg(ttbr1_el1);
		cur_vbar = read_sysreg(vbar_el1);
		ppl_st.lock_vmsa_ran = true;
		ppl_st.lock_vmsa_rc = 0;
		ppl_st.lock_vmsa_rb = rb;
		ppl_st.el2_msr_ttbr1_status =
			probe_msr_nondestructive("ttbr1_el1", cur_ttbr1, cur_ttbr1);
		ppl_st.el2_msr_vbar_el1_status =
			probe_msr_nondestructive("vbar_el1", cur_vbar, cur_vbar);
		ppl_st.gl2_set_ttbr1_rc = (int)apple_gl2_call(GL2_PPL_OP_SET_TTBR1,
							      cur_ttbr1, 0, 0, &t1_rb);
		ppl_st.gl2_set_ttbr1_rb = t1_rb;
		ppl_st.gl2_ping_after_vmsa_ok =
			(apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, NULL) == GL2_FTPM_PING_MAGIC);
	}
	local_irq_restore(flags);
}

static void apple_gl2_ppl_run_m2bc_selftest(void)
{
	const struct gl2_ftpm_ro_view *ro = apple_gl2_ftpm_ro_view();
	struct page *pt_page = NULL, *data_page = NULL;
	unsigned long pt_va;
	phys_addr_t pt_pa, data_pa, carve_pa;
	u64 rb = 0, dart_pa = 0x410000000ULL;
	u64 res_ttbr0 = phys_to_ttbr(__pa_symbol(reserved_pg_dir));

	memset(&ppl_st.m2bc, 0, sizeof(ppl_st.m2bc));
	ppl_st.m2bc.ran = true;

	/* 5-reg GL2 policy enforcement checks */
	ppl_st.m2bc.tcr_ok_noop =
		(apple_gl2_call(GL2_PPL_OP_SET_TCR, 0, 0, 0, &rb) == 0);
	ppl_st.m2bc.tcr_refuse_t1sz =
		(apple_gl2_call(GL2_PPL_OP_SET_TCR, TCR_EL1_T1SZ_MASK, 0, 0, &rb) == -EPERM);
	ppl_st.m2bc.tcr_refuse_a1 =
		(apple_gl2_call(GL2_PPL_OP_SET_TCR, 0, TCR_EL1_A1, 0, &rb) == -EPERM);

	ppl_st.m2bc.sctlr_ok_noop =
		(apple_gl2_call(GL2_PPL_OP_SET_SCTLR, 0, 0, 0, &rb) == 0);
	ppl_st.m2bc.sctlr_refuse_m =
		(apple_gl2_call(GL2_PPL_OP_SET_SCTLR, SCTLR_EL1_M_MASK, 0, 0, &rb) == -EPERM);
	ppl_st.m2bc.sctlr_refuse_c =
		(apple_gl2_call(GL2_PPL_OP_SET_SCTLR, SCTLR_EL1_C_MASK, 0, 0, &rb) == -EPERM);
	ppl_st.m2bc.sctlr_refuse_wxn =
		(apple_gl2_call(GL2_PPL_OP_SET_SCTLR, 0, BIT_ULL(19), 0, &rb) == -EPERM);

	ppl_st.m2bc.hcr_refuse_no_e2h =
		(apple_gl2_call(GL2_PPL_OP_WRITE_HCR, 0, 0, 0, NULL) == -EPERM);

	carve_pa = apple_gl2_ftpm_carveout_phys();
	preempt_disable();
	{
		u64 saved_ttbr0 = read_sysreg(ttbr0_el1);

		ppl_st.m2bc.switch_mm_refuse_priv =
			carve_pa &&
			(apple_gl2_call(GL2_PPL_OP_SWITCH_MM, res_ttbr0,
					carve_pa + GL2_FTPM_STATE_OFF,
					GL2_PPL_SWITCH_MM_KEEP_TG0, NULL) == -EPERM);
		apple_gl2_ppl_set_ttbr0(saved_ttbr0);
	}
	preempt_enable();
	ppl_st.m2bc.switch_mm_refuse_bad_tg0 =
		(apple_gl2_call(GL2_PPL_OP_SWITCH_MM, res_ttbr0, res_ttbr0,
				TCR_EL1_A1, NULL) == -EPERM);

	/* M2C FDT auto-registered MMIO + DMA guard checks */
	ppl_st.m2bc.mmio_fdt_populated = ro && (READ_ONCE(ro->ppl_mmio_count) >= 35U);

	pt_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	data_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!pt_page || !data_page)
		goto out;

	pt_va = (unsigned long)page_address(pt_page);
	pt_pa = page_to_phys(pt_page);
	data_pa = page_to_phys(data_page);

	ppl_st.m2bc.dma_allow_normal =
		(apple_gl2_call(GL2_PPL_OP_DMA_CHECK_PA, data_pa, PAGE_SIZE, 0, NULL) == 0);
	ppl_st.m2bc.dma_refuse_carveout =
		carve_pa &&
		apple_gl2_ftpm_pa_protected(carve_pa + GL2_FTPM_STATE_OFF, PAGE_SIZE) &&
		(apple_gl2_call(GL2_PPL_OP_DMA_CHECK_PA, carve_pa + GL2_FTPM_STATE_OFF,
				PAGE_SIZE, 0, NULL) == -EPERM);
	ppl_st.m2bc.dma_refuse_dart_mmio =
		(apple_gl2_call(GL2_PPL_OP_DMA_CHECK_PA, dart_pa, PAGE_SIZE, 0, NULL) == -EPERM);

	bool promoted = false, demoted = false;

	if (apple_gl2_ppl_pt_promote(pt_va, GL2_PPL_TYPE_PT_L3) == 0) {
		promoted = true;
		/* Promoted Slot-8 PT page MUST be blocked by both DMA_CHECK_PA and apple_gl2_ftpm_pa_protected() */
		ppl_st.m2bc.dma_refuse_promoted_pt =
			(apple_gl2_call(GL2_PPL_OP_DMA_CHECK_PA, pt_pa, PAGE_SIZE, 0, NULL) == -EPERM) &&
			apple_gl2_ftpm_pa_protected(pt_pa, PAGE_SIZE);

		/* DMA_GUARD MMIO PTE policy on DART MMIO (0x410000000): kern RW allowed, EL0 & exec refused */
		ppl_st.m2bc.mmio_allow_kern_rw =
			(apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va,
					dart_pa | PTE_VALID | PTE_TYPE_PAGE | PTE_AF |
					PTE_PXN | PTE_UXN | PTE_WRITE, 3, NULL) == 0);
		ppl_st.m2bc.mmio_refuse_el0 =
			(apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8,
					dart_pa | PTE_VALID | PTE_TYPE_PAGE | PTE_AF |
					PTE_USER | PTE_PXN | PTE_UXN, 3, NULL) == -EPERM);
		ppl_st.m2bc.mmio_refuse_exec =
			(apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8,
					dart_pa | PTE_VALID | PTE_TYPE_PAGE | PTE_AF |
					PTE_UXN, 3, NULL) == -EPERM);

		/* KVM Stage-2 LOAD_STAGE2 guard: refuse GL2 private carveout and guarded MMIO */
		ppl_st.m2bc.s2_refuse_carveout =
			carve_pa &&
			(apple_gl2_call(GL2_PPL_OP_LOAD_STAGE2, 0,
					carve_pa + GL2_FTPM_STATE_OFF, 0, NULL) == -EPERM);
		ppl_st.m2bc.s2_refuse_dart_mmio =
			(apple_gl2_call(GL2_PPL_OP_LOAD_STAGE2, 0,
					dart_pa, 0, NULL) == -EPERM);

		/* Always clear every touched slot before demote; never free an undemoted Slot-8 page! */
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va, 0, 3, NULL);
		apple_gl2_call(GL2_PPL_OP_WRITE_PTE, pt_va + 8, 0, 3, NULL);
		if (apple_gl2_ppl_pt_demote(pt_va) == 0) {
			demoted = true;
			ppl_st.m2bc.dma_allow_after_demote =
				(apple_gl2_call(GL2_PPL_OP_DMA_CHECK_PA, pt_pa, PAGE_SIZE, 0, NULL) == 0) &&
				!apple_gl2_ftpm_pa_protected(pt_pa, PAGE_SIZE);
		}
	}

	/* Live Stage-2 PT promotion, adversarial leaf validation, and S2_PT_DEMOTE */
	if (demoted) {
		u64 s2_rw = PTE_VALID | PTE_TYPE_PAGE | BIT_ULL(7); /* S2AP[1] */
		struct page *s1_page = alloc_page(GFP_KERNEL | __GFP_ZERO);

		if (apple_gl2_ppl_pt_promote(pt_va, GL2_PPL_TYPE_S2_PT) == 0) {
			ppl_st.m2bc.s2_pt_promote_ok = true;
			ppl_st.m2bc.s2_pte_refuse_carveout =
				carve_pa &&
				(apple_gl2_call(GL2_PPL_OP_WRITE_S2_PTE, pt_va,
						(carve_pa + GL2_FTPM_STATE_OFF) | s2_rw,
						3, NULL) == -EPERM);
			if (s1_page) {
				unsigned long s1_va = (unsigned long)page_address(s1_page);
				phys_addr_t s1_pa = page_to_phys(s1_page);

				if (apple_gl2_ppl_pt_promote(s1_va, GL2_PPL_TYPE_PT_L3_KERN) == 0) {
					ppl_st.m2bc.s2_pte_refuse_s1_pt =
						(apple_gl2_call(GL2_PPL_OP_WRITE_S2_PTE, pt_va,
								s1_pa | s2_rw, 3, NULL) == -EPERM);
					apple_gl2_ppl_pt_demote(s1_va);
				}
				__free_page(s1_page);
			}
			ppl_st.m2bc.s2_pte_allow_normal =
				(apple_gl2_call(GL2_PPL_OP_WRITE_S2_PTE, pt_va,
						data_pa | s2_rw, 3, NULL) == 0);
			{
				pte_t *lp = apple_gl2_ppl_find_linear_pte(pt_va);

				if (lp && apple_gl2_call(GL2_PPL_OP_S2_PT_DEMOTE, pt_va,
							 (u64)(uintptr_t)lp, 3, NULL) == 0)
					ppl_st.m2bc.s2_pt_demote_ok = true;
				else
					demoted = false;
			}
		} else if (s1_page) {
			__free_page(s1_page);
		}
	}

	/* Live hardware Slot-8 DART/SART MMIO verification (EL2 readl OK, direct writel faults) */
	if (apple_gl2_ppl_mmio_lock_active() && ppl_mmio_tracked_cnt > 0) {
		unsigned long mva = ppl_mmio_tracked[0].va;
		u32 rval = 0;

		ppl_st.m2bc.mmio_slot8_read_ok =
			(copy_from_kernel_nofault(&rval, (void *)mva, sizeof(rval)) == 0);
		ppl_st.m2bc.mmio_slot8_write_fault =
			(copy_to_kernel_nofault((void *)mva, &rval, sizeof(rval)) == -EFAULT);
	}

out:
	if (pt_page && (!promoted || demoted))
		__free_page(pt_page);
	if (data_page)
		__free_page(data_page);
}

static void ppl_lock_vbar_on_cpu(void *info)
{
	u64 *rb_out = info;
	unsigned long flags;
	u64 rb = 0, cur_vbar;

	local_irq_save(flags);
	apple_gl2_call(GL2_PPL_OP_LOCK_VMSA, APPLE_VMSA_LOCK_VBAR, 0, 0, &rb);
	if (rb_out)
		*rb_out = rb;
	if (smp_processor_id() == 0) {
		cur_vbar = read_sysreg(vbar_el1);
		ppl_st.lock_vmsa_ran = true;
		ppl_st.lock_vmsa_rc = 0;
		ppl_st.lock_vmsa_rb = rb;
		ppl_st.el2_msr_vbar_el1_status =
			probe_msr_nondestructive("vbar_el1", cur_vbar, cur_vbar);
		ppl_st.gl2_ping_after_vmsa_ok =
			(apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, NULL) == GL2_FTPM_PING_MAGIC);
	}
	local_irq_restore(flags);
}

static void ppl_probe_vmsa_isolated_on_cpu(void *info)
{
	struct ppl_selftest_state *out = info;
	unsigned long flags;
	u64 vmsa_rb = 0, ttbr1_rb = 0, ttbr0_rb = 0, clear_rb = 0;
	u64 cur_hcr, cur_ttbr1, cur_ttbr0, cur_vbar, cur_tcr, cur_sctlr;
	s64 vmsa_rc;

	local_irq_save(flags);

	cur_hcr = read_sysreg(hcr_el2);
	cur_ttbr1 = read_sysreg(ttbr1_el1);
	cur_ttbr0 = read_sysreg(ttbr0_el1);
	cur_vbar = read_sysreg(vbar_el1);
	cur_tcr = read_sysreg(tcr_el1);
	cur_sctlr = read_sysreg(sctlr_el1);

	/*
	 * Probe VBAR | TTBR1 WITHOUT bit 63 (LOCK) first so we can verify both
	 * normal-EL2 trap behavior and whether GL2 can update TTBR1_EL1 ASIDs,
	 * then test TTBR0 and restore VMSA_LOCK_EL1 = 0 cleanly on this CPU.
	 */
	vmsa_rc = apple_gl2_call(GL2_PPL_OP_LOCK_VMSA,
				 APPLE_VMSA_LOCK_VBAR | APPLE_VMSA_LOCK_TTBR1,
				 0, 0, &vmsa_rb);

	out->lock_vmsa_ran = true;
	out->lock_vmsa_rc = (int)vmsa_rc;
	out->lock_vmsa_rb = vmsa_rb;

	out->el2_msr_hcr_status = probe_msr_nondestructive("hcr_el2", cur_hcr, cur_hcr);
	out->el2_msr_ttbr1_status = probe_msr_nondestructive("ttbr1_el1", cur_ttbr1, cur_ttbr1);
	out->el2_msr_vbar_el1_status = probe_msr_nondestructive("vbar_el1", cur_vbar, cur_vbar);
	out->el2_msr_tcr_el1_status = probe_msr_nondestructive("tcr_el1", cur_tcr, cur_tcr);
	out->el2_msr_sctlr_el1_status = probe_msr_nondestructive("sctlr_el1", cur_sctlr, cur_sctlr);

	/* Test whether GL2 itself can write TTBR1_EL1 while VMSA_LOCK.TTBR1 is set */
	out->gl2_set_ttbr1_rc = (int)apple_gl2_call(GL2_PPL_OP_SET_TTBR1,
						    cur_ttbr1, 0, 0, &ttbr1_rb);
	out->gl2_set_ttbr1_rb = ttbr1_rb;

	/* Now also add TTBR0 lock bit and test EL2 vs GL2 */
	out->ttbr0_probe_ran = true;
	out->ttbr0_probe_cpu = smp_processor_id();
	out->ttbr0_vmsa_rc = (int)apple_gl2_call(GL2_PPL_OP_LOCK_VMSA,
						 APPLE_VMSA_LOCK_TTBR0,
						 0, 0, &vmsa_rb);
	out->ttbr0_vmsa_rb = vmsa_rb;
	out->el2_msr_ttbr0_status = probe_msr_nondestructive("ttbr0_el1", cur_ttbr0, cur_ttbr0);
	out->gl2_set_ttbr0_rc = (int)apple_gl2_call(GL2_PPL_OP_SET_TTBR0,
						    cur_ttbr0, 0, 0, &ttbr0_rb);
	out->gl2_set_ttbr0_rb = ttbr0_rb;

	/* Clear VMSA_LOCK_EL1 back to 0 (if bits 0..4 are non-sticky without bit 63) */
	apple_gl2_call(GL2_PPL_OP_CLEAR_VMSA, 0, 0, 0, &clear_rb);
	out->vmsa_clear_rb = clear_rb;

	out->gl2_ping_after_vmsa_ok =
		(apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, NULL) == GL2_FTPM_PING_MAGIC);

	local_irq_restore(flags);
}

int apple_gl2_ppl_init(void)
{
	u64 x1 = 0;
	s64 caps;

	if (ppl_initialized)
		return 0;

	caps = apple_gl2_call(GL2_PPL_OP_INFO, 0, 0, 0, &x1);
	if (caps < 0 || !(caps & GL2_PPL_CAP_PRESENT)) {
		pr_warn("apple-gl2-ppl: GL2 monitor does not advertise Open-PPL (%lld)\n", caps);
		return -ENODEV;
	}

	ppl_initialized = true;
	pr_info("apple-gl2-ppl: initialized (caps=%#llx, boot_lockdown=%d)\n",
		(u64)caps, ppl_boot_lockdown_en);
	return 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_init);

static void ppl_strip_kimg_writable(phys_addr_t pa)
{
	phys_addr_t pgtbl_start = __pa_symbol(__bss_stop);
	phys_addr_t pgtbl_end = __pa_symbol(_end);
	unsigned long kimg_va;
	pte_t *ptep, cur, ro_pte;

	if (pa < pgtbl_start || pa >= pgtbl_end)
		return;
	kimg_va = (unsigned long)__phys_to_kimg(pa);
	ptep = apple_gl2_ppl_find_linear_pte(kimg_va);
	if (!ptep)
		return;
	cur = __ptep_get(ptep);
	if (!pte_valid(cur) || (pte_val(cur) & PTE_RDONLY))
		return;
	ro_pte = __pte((pte_val(cur) & ~PTE_WRITE) | PTE_RDONLY);
	set_pte(ptep, ro_pte);
	flush_tlb_kernel_range(kimg_va, kimg_va + PAGE_SIZE);
}

static void ppl_promote_init_mm_page(phys_addr_t pa, u32 pt_type)
{
	unsigned long lva;
	s64 cur_t;
	int rc;

	cur_t = apple_gl2_call(GL2_PPL_OP_QUERY_PA, pa, 0, 0, NULL);
	if (cur_t >= GL2_PPL_TYPE_PT_L0 && cur_t <= GL2_PPL_TYPE_PT_L3_USER)
		return;
	lva = (unsigned long)phys_to_virt(pa);
	rc = apple_gl2_ppl_pt_promote(lva, pt_type);
	if (rc == 0) {
		ppl_init_mm_promoted++;
	} else {
		ppl_init_mm_failed++;
		pr_warn_ratelimited("apple-gl2-ppl: init_mm promote failed (pa=%pa type=%u rc=%d)\n",
				    &pa, pt_type, rc);
	}
}

static void ppl_walk_init_mm_level(phys_addr_t tbl_pa, u32 hw_level,
				   u32 start_level, bool strip_kimg_only)
{
	unsigned long lva = (unsigned long)phys_to_virt(tbl_pa);
	u64 *entries;
	size_t i, n;
	u32 child_type;

	if (!apple_gl2_ppl_find_linear_pte(lva))
		return;

	entries = (u64 *)lva;
	n = (hw_level == start_level) ? PTRS_PER_PGD : (PAGE_SIZE / sizeof(u64));
	child_type = (hw_level == 0) ? GL2_PPL_TYPE_PT_L1 :
		     (hw_level == 1) ? GL2_PPL_TYPE_PT_L2 :
				       GL2_PPL_TYPE_PT_L3_KERN;

	for (i = 0; i < n; i++) {
		u64 desc = READ_ONCE(entries[i]);
		phys_addr_t child_pa;

		/*
		 * Check raw hardware table descriptor bits[1:0] == 0b11
		 * directly rather than folded pgd_none()/p4d_none() helpers,
		 * automatically skipping both invalid entries and block leaves.
		 */
		if ((desc & 3ULL) != 3ULL)
			continue;
		child_pa = __pte_to_phys(__pte(desc));
		if (!child_pa || !PAGE_ALIGNED(child_pa) ||
		    !pfn_valid(__phys_to_pfn(child_pa)))
			continue;

		if (hw_level + 1 < 3)
			ppl_walk_init_mm_level(child_pa, hw_level + 1,
					       start_level, strip_kimg_only);

		if (strip_kimg_only)
			ppl_strip_kimg_writable(child_pa);
		else
			ppl_promote_init_mm_page(child_pa, child_type);
	}
}

static void ppl_walk_init_mm_promote(bool strip_kimg_only)
{
	u32 start_level = pgtable_l4_enabled() ? 0U : 1U;
	phys_addr_t swapper_pa = __pa_symbol(swapper_pg_dir);

	ppl_walk_init_mm_level(swapper_pa, start_level, start_level,
			       strip_kimg_only);
#ifdef CONFIG_EFI
	if (efi_enabled(EFI_RUNTIME_SERVICES) && efi_mm.pgd) {
		phys_addr_t efi_pa = __pa(efi_mm.pgd);

		ppl_walk_init_mm_level(efi_pa, start_level, start_level,
				       strip_kimg_only);
		if (!strip_kimg_only)
			ppl_promote_init_mm_page(efi_pa, GL2_PPL_TYPE_PT_L0);
	}
#endif
	if (!strip_kimg_only) {
		ppl_promote_init_mm_page(swapper_pa, GL2_PPL_TYPE_PT_L0);
		ppl_promote_init_mm_page(__pa_symbol(reserved_pg_dir),
					 GL2_PPL_TYPE_PT_L0);
		ppl_promote_init_mm_page(__pa_symbol(idmap_pg_dir),
					 GL2_PPL_TYPE_PT_L0);
	}
}

void apple_gl2_ppl_boot_lockdown(void)
{
	struct ppl_lock_gxf_arg gxf_arg0, gxf_arg_other;
	u64 gxf_mask = APPLE_GXF_EN | APPLE_GXF_CONFIG_LOCKS;
	u64 vmsa_mask = APPLE_VMSA_LOCK_TTBR1 | APPLE_VMSA_LOCK_MMU |
			(IS_ENABLED(CONFIG_KVM) ? 0ULL : APPLE_VMSA_LOCK_VBAR);
	int cpu, mmio_locked = 0;
	u32 i;
	s64 enf_rc;

	if (!ppl_initialized || !ppl_boot_lockdown_en || ppl_boot_locked)
		return;

	/*
	 * Phase 0: Strip kernel-image [__bss_stop, _end) write permissions from
	 * static page tables (bm_pte/bm_pmd/bm_pud and early init_pg_dir tables)
	 * BEFORE enabling GL2 PTE hooks so their linear alias remains the sole
	 * writable mapping (WRC == 1), then route all Stage-1 PTE mutations
	 * through GL2.
	 */
	ppl_walk_init_mm_promote(true);
	static_branch_enable(&apple_gl2_ppl_active);

	/*
	 * Phase 1: Bottom-up promote every existing init_mm page table
	 * (L3_KERN -> L2 -> L1 -> swapper_pg_dir/reserved_pg_dir L0) to Slot 8,
	 * then enable automatic dynamic promotion for all future kernel, user,
	 * and KVM Stage-2 page tables before /sbin/init starts.
	 */
	ppl_walk_init_mm_promote(false);
	static_branch_enable(&apple_gl2_ppl_pt_promote_active);

	/*
	 * Phase 2: Route all DART/SART MMIO writes through GL2_PPL_OP_MMIO_WRITE32
	 * first, then convert every mapped DART/SART bank to hardware SPRR Slot 8
	 * (G:RW, N:RO) so direct EL2 writel() faults in silicon.
	 */
	static_branch_enable(&apple_gl2_ppl_mmio_locked);
	ppl_boot_locked = true;
	for (i = 0; i < ppl_mmio_tracked_cnt; i++)
		mmio_locked += apple_gl2_ppl_lock_mmio_range(ppl_mmio_tracked[i].va,
							     ppl_mmio_tracked[i].size);

	/*
	 * Phase 3: Monotonically latch GL2_PPL_OP_SET_ENFORCE(1).
	 * Only latch if init_mm promotion succeeded cleanly.
	 */
	if (ppl_init_mm_failed == 0) {
		enf_rc = apple_gl2_call(GL2_PPL_OP_SET_ENFORCE, 1, 0, 0, NULL);
	} else {
		enf_rc = -EBUSY;
		pr_warn("apple-gl2-ppl: deferring SET_ENFORCE (%u init_mm pages failed promote)\n",
			ppl_init_mm_failed);
	}

	/*
	 * Phase 4: Enable GL2 5-register mediation on all CPUs, then latch
	 * hardware GXF_CONFIG_EL1 (0x29) and VMSA_LOCK_EL1 across every online CPU.
	 * Note: VBAR_EL1 is only locked when CONFIG_KVM=n because KVM VHE swaps
	 * vbar_el1 between host_vectors and kvm_hyp_vector on guest entry/exit.
	 */
	WRITE_ONCE(apple_gl2_gxf_locked_flag, 1U);
	static_branch_enable(&apple_gl2_gxf_locked);
	WRITE_ONCE(ppl_target_gxf_lock, gxf_mask);
	WRITE_ONCE(ppl_target_vmsa_lock, vmsa_mask);

	gxf_arg0.out = &ppl_st;
	gxf_arg0.mask = gxf_mask;
	gxf_arg_other.out = NULL;
	gxf_arg_other.mask = gxf_mask;
	smp_call_function_single(0, ppl_lock_gxf_on_cpu, &gxf_arg0, 1);
	for_each_online_cpu(cpu) {
		if (cpu != 0)
			smp_call_function_single(cpu, ppl_lock_gxf_on_cpu,
						 &gxf_arg_other, 1);
	}
	for_each_online_cpu(cpu)
		smp_call_function_single(cpu, ppl_lock_vmsa_ttbr1_on_cpu,
					 &vmsa_mask, 1);

	if (ppl_st.lock_gxf_rc == 0 && (ppl_st.lock_gxf_rb & APPLE_GXF_EN))
		static_branch_enable(&apple_gl2_gxf_direct_ok);

	pr_info("apple-gl2-ppl: early boot lockdown ACTIVE (init_mm=%u/%u fail, mmio_slot8=%d pages, enforce=%lld, gxf=%#llx, vmsa=%#llx)\n",
		ppl_init_mm_promoted, ppl_init_mm_failed, mmio_locked,
		enf_rc, ppl_st.lock_gxf_rb, ppl_st.lock_vmsa_rb);
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_boot_lockdown);

ssize_t apple_gl2_ppl_selftest_show(char *buf)
{
	const struct gl2_ftpm_ro_view *ro = apple_gl2_ftpm_ro_view();
	int len = 0;

	if (!ppl_initialized || !ro)
		return -ENODEV;

	mutex_lock(&ppl_test_lock);
	len += sysfs_emit_at(buf, len,
		"ppl_initialized:         %d\n"
		"ppl_hooks_active:        %d\n"
		"ppl_enforcing:           %u\n"
		"ppl_pt_pages:            %u\n"
		"ppl_s2_pt_pages:         %u\n"
		"ppl_mmio_count:          %u\n"
		"ppl_mmio_locked_pages:   %u\n"
		"ppl_dram_range:          %#llx+%#llx\n"
		"ppl_pte_writes:          %llu\n"
		"ppl_pte_rejected:        %llu\n"
		"ppl_s2_pte_writes:       %llu\n"
		"ppl_s2_pte_rejected:     %llu\n"
		"ppl_mmio_writes:         %llu\n"
		"ppl_mmio_rejected:       %llu\n"
		"ppl_boot_locked:         %d (init_mm=%u fail=%u mmio_key=%d)\n"
		"info_ok:                 %s\n"
		"query_carveout_ok:       %s\n"
		"promote_slot8_ok:        %s\n"
		"el2_write_pt_blocked:    %s\n"
		"el2_read_pt_ok:          %s\n"
		"gl2_write_pte_ok:        %s\n"
		"gl2_cmpxchg_pte_ok:      %s\n"
		"gl2_xchg_pte_ok:         %s\n"
		"refuse_private_alias:    %s\n"
		"refuse_slot0_forge:      %s\n"
		"refuse_slot1_forge:      %s\n"
		"refuse_slot8_forge:      %s\n"
		"refuse_pt_rw_alias:      %s\n"
		"refuse_pt_dbm_alias:     %s\n"
		"allow_pt_ro_alias:       %s\n"
		"refuse_nonzero_demote:   %s\n"
		"demote_slot3_ok:         %s\n"
		"el2_write_after_demote:  %s\n",
		ppl_initialized,
		static_key_enabled(&apple_gl2_ppl_active),
		ro->ppl_enforcing,
		ro->ppl_pt_pages,
		ro->ppl_s2_pt_pages,
		ro->ppl_mmio_count,
		ro->ppl_mmio_locked_pages,
		ro->ppl_dram_base, ro->ppl_dram_size,
		ro->ppl_pte_writes,
		ro->ppl_pte_rejected,
		ro->ppl_s2_pte_writes,
		ro->ppl_s2_pte_rejected,
		ro->ppl_mmio_writes,
		ro->ppl_mmio_rejected,
		ppl_boot_locked, ppl_init_mm_promoted, ppl_init_mm_failed,
		static_key_enabled(&apple_gl2_ppl_mmio_locked),
		ppl_st.info_ok ? "PASS" : "FAIL",
		ppl_st.query_carveout_ok ? "PASS" : "FAIL",
		ppl_st.promote_ok ? "PASS" : "FAIL",
		ppl_st.el2_write_pt_blocked ? "PASS" : "FAIL",
		ppl_st.el2_read_pt_ok ? "PASS" : "FAIL",
		ppl_st.gl2_write_pte_ok ? "PASS" : "FAIL",
		ppl_st.gl2_cmpxchg_pte_ok ? "PASS" : "FAIL",
		ppl_st.gl2_xchg_pte_ok ? "PASS" : "FAIL",
		ppl_st.refuse_private_alias ? "PASS" : "FAIL",
		ppl_st.refuse_slot0_forge ? "PASS" : "FAIL",
		ppl_st.refuse_slot1_forge ? "PASS" : "FAIL",
		ppl_st.refuse_slot8_forge ? "PASS" : "FAIL",
		ppl_st.refuse_pt_rw_alias ? "PASS" : "FAIL",
		ppl_st.refuse_pt_dbm_alias ? "PASS" : "FAIL",
		ppl_st.allow_pt_ro_alias ? "PASS" : "FAIL",
		ppl_st.refuse_nonzero_demote ? "PASS" : "FAIL",
		ppl_st.demote_ok ? "PASS" : "FAIL",
		ppl_st.el2_write_after_demote_ok ? "PASS" : "FAIL");

	len += sysfs_emit_at(buf, len,
		"probe_gxf_config:        %#llx\n"
		"probe_vmsa_lock:         %#llx\n"
		"probe_sprr_config:       %#llx\n"
		"probe_ttbr0:             %#llx\n"
		"probe_ttbr1:             %#llx\n"
		"probe_hcr_el2:           %#llx\n"
		"probe_spr_lockdown:      %#llx\n"
		"gl2_trap_count:          %llu\n"
		"gl2_last_trap_esr:       %#llx\n"
		"gl2_last_trap_elr:       %#llx\n"
		"el2_last_trap_esr:       %#llx\n"
		"lock_gxf_ran:            %d\n"
		"lock_gxf_rc:             %d\n"
		"lock_gxf_rb:             %#llx\n"
		"el2_msr_gxf_cfg_st:      %d\n"
		"el2_msr_gxf_enter_st:    %d\n"
		"el2_msr_gxf_abort_st:    %d\n"
		"el2_msr_vbar_gl1_st:     %d\n"
		"gl2_ping_after_gxf:      %s\n"
		"lock_vmsa_ran:           %d\n"
		"lock_vmsa_rc:            %d\n"
		"lock_vmsa_rb:            %#llx\n"
		"el2_msr_hcr_st:          %d\n"
		"el2_msr_ttbr1_st:        %d\n"
		"el2_msr_vbar_el1_st:     %d\n"
		"el2_msr_tcr_el1_st:      %d\n"
		"el2_msr_sctlr_el1_st:    %d\n"
		"gl2_set_ttbr1_rc:        %d\n"
		"gl2_set_ttbr1_rb:        %#llx\n"
		"vmsa_clear_rb:           %#llx\n"
		"gl2_ping_after_vmsa:     %s\n",
		ppl_st.reg_gxf_config,
		ppl_st.reg_vmsa_lock,
		ppl_st.reg_sprr_config,
		ppl_st.reg_ttbr0,
		ppl_st.reg_ttbr1,
		ppl_st.reg_hcr_el2,
		ppl_st.reg_spr_lockdown,
		READ_ONCE(ro->ppl_trap_count),
		READ_ONCE(ro->ppl_last_trap_esr),
		READ_ONCE(ro->ppl_last_trap_elr),
		(u64)atomic64_read(&apple_gl2_ppl_last_el2_esr),
		ppl_st.lock_gxf_ran,
		ppl_st.lock_gxf_rc,
		ppl_st.lock_gxf_rb,
		ppl_st.el2_msr_gxf_config_status,
		ppl_st.el2_msr_gxf_enter_status,
		ppl_st.el2_msr_gxf_abort_status,
		ppl_st.el2_msr_vbar_gl1_status,
		ppl_st.gl2_ping_after_gxf_ok ? "PASS" : "FAIL",
		ppl_st.lock_vmsa_ran,
		ppl_st.lock_vmsa_rc,
		ppl_st.lock_vmsa_rb,
		ppl_st.el2_msr_hcr_status,
		ppl_st.el2_msr_ttbr1_status,
		ppl_st.el2_msr_vbar_el1_status,
		ppl_st.el2_msr_tcr_el1_status,
		ppl_st.el2_msr_sctlr_el1_status,
		ppl_st.gl2_set_ttbr1_rc,
		ppl_st.gl2_set_ttbr1_rb,
		ppl_st.vmsa_clear_rb,
		ppl_st.gl2_ping_after_vmsa_ok ? "PASS" : "FAIL");

	len += sysfs_emit_at(buf, len,
		"ttbr0_probe_ran:         %d\n"
		"ttbr0_probe_cpu:         %d\n"
		"ttbr0_vmsa_rc:           %d\n"
		"ttbr0_vmsa_rb:           %#llx\n"
		"el2_msr_ttbr0_st:        %d\n"
		"gl2_set_ttbr0_rc:        %d\n"
		"gl2_set_ttbr0_rb:        %#llx\n"
		"gxf_regs_en1:            ran=%d cpu=%d live=%#llx hcr=%d actlr=%d cpacr=%d sctlr=%d tcr=%d ttbr0=%d ttbr1=%d vbar=%d cntkctl=%d ctxidr=%d tpidr0=%d sprr_u=%d umask0=%d apia=%d por0=%d el12=%d/%d/%d/%d kvm=%d/%d/%d/%d/%d/%d/%d/%d\n"
		"gxf_aic_en1:             ran=%d cpu=%d live=%#llx ipi_sr=%d rr_l=%d rr_g=%d ipi_cr=%d vm_tmr=%d siq=%d pmcr0=%d upmcr0=%d upmsr=%d ich_hcr=%d ich_misr=%d cntp0=%d cntv0=%d cntp02=%d cntv02=%d amx=%d afpcr=%d aspsr=%d\n"
		"gxf_irq_spin:            ran=%d cpu=%d before=%#llx after=%#llx traps=%llu esr=%#llx elr=%#llx ping=%d\n"
		"gxf_wfi_once:            ran=%d cpu=%d gxf=%#llx(%d) ent=%#llx(%d) sprr=%#llx(%d) ping=%d\n"
		"wfi_gxf_rearm_count:     %llu\n"
		"gxf_lock_static_key:     %d\n"
		"pt_promote_static_key:   %d\n"
		"dyn_pt_promoted:         %lld\n"
		"dyn_pt_demoted:          %lld\n"
		"dyn_pt_promote_fail:     %lld\n"
		"m2bc_selftest:           ran=%d tcr=%d/%d/%d sctlr=%d/%d/%d/%d hcr=%d swmm=%d/%d mmio_fdt=%d dma=%d/%d/%d/%d/%d mmio_pte=%d/%d/%d s2=%d/%d s2_pt=%d/%d/%d/%d/%d mmio_slot8=%d/%d\n",
		ppl_st.ttbr0_probe_ran,
		ppl_st.ttbr0_probe_cpu,
		ppl_st.ttbr0_vmsa_rc,
		ppl_st.ttbr0_vmsa_rb,
		ppl_st.el2_msr_ttbr0_status,
		ppl_st.gl2_set_ttbr0_rc,
		ppl_st.gl2_set_ttbr0_rb,
		ppl_st.gxf_regs.ran, ppl_st.gxf_regs.cpu, ppl_st.gxf_regs.gxf_live,
		ppl_st.gxf_regs.hcr_el2, ppl_st.gxf_regs.actlr_el1, ppl_st.gxf_regs.cpacr_el1,
		ppl_st.gxf_regs.sctlr_el1, ppl_st.gxf_regs.tcr_el1,
		ppl_st.gxf_regs.ttbr0_el1, ppl_st.gxf_regs.ttbr1_el1, ppl_st.gxf_regs.vbar_el1,
		ppl_st.gxf_regs.cntkctl_el1, ppl_st.gxf_regs.contextidr_el1, ppl_st.gxf_regs.tpidr_el0,
		ppl_st.gxf_regs.sprr_user, ppl_st.gxf_regs.sprr_umask0,
		ppl_st.gxf_regs.apiakeylo_el1, ppl_st.gxf_regs.por_el0,
		ppl_st.gxf_regs.sctlr_el12, ppl_st.gxf_regs.tcr_el12,
		ppl_st.gxf_regs.ttbr0_el12, ppl_st.gxf_regs.ttbr1_el12,
		ppl_st.gxf_regs.vtcr_el2, ppl_st.gxf_regs.vttbr_el2,
		ppl_st.gxf_regs.hcrx_el2, ppl_st.gxf_regs.cptr_el2,
		ppl_st.gxf_regs.hstr_el2, ppl_st.gxf_regs.vpidr_el2,
		ppl_st.gxf_regs.vmpidr_el2, ppl_st.gxf_regs.cntvoff_el2,
		ppl_st.gxf_aic.ran, ppl_st.gxf_aic.cpu, ppl_st.gxf_aic.gxf_live,
		ppl_st.gxf_aic.ipi_sr, ppl_st.gxf_aic.ipi_rr_local, ppl_st.gxf_aic.ipi_rr_global,
		ppl_st.gxf_aic.ipi_cr, ppl_st.gxf_aic.vm_tmr_fiq, ppl_st.gxf_aic.siq_cfg,
		ppl_st.gxf_aic.pmcr0, ppl_st.gxf_aic.upmcr0, ppl_st.gxf_aic.upmsr,
		ppl_st.gxf_aic.ich_hcr, ppl_st.gxf_aic.ich_misr,
		ppl_st.gxf_aic.cntp_ctl0, ppl_st.gxf_aic.cntv_ctl0,
		ppl_st.gxf_aic.cntp_ctl02, ppl_st.gxf_aic.cntv_ctl02,
		ppl_st.gxf_aic.amx_ctl, ppl_st.gxf_aic.afpcr0, ppl_st.gxf_aic.aspsr1,
		ppl_st.gxf_irq_spin.ran, ppl_st.gxf_irq_spin.cpu,
		ppl_st.gxf_irq_spin.gxf_before, ppl_st.gxf_irq_spin.gxf_after,
		ppl_st.gxf_irq_spin.gl2_traps, ppl_st.gxf_irq_spin.last_trap_esr,
		ppl_st.gxf_irq_spin.last_trap_elr, ppl_st.gxf_irq_spin.ping_ok,
		ppl_st.gxf_wfi.ran, ppl_st.gxf_wfi.cpu,
		ppl_st.gxf_wfi.gxf_after, ppl_st.gxf_wfi.gxf_rd_err,
		ppl_st.gxf_wfi.enter_after, ppl_st.gxf_wfi.enter_rd_err,
		ppl_st.gxf_wfi.sprr_after, ppl_st.gxf_wfi.sprr_rd_err,
		ppl_st.gxf_wfi.ping_ok,
		apple_gl2_wfi_rearm_count(),
		static_key_enabled(&apple_gl2_gxf_locked),
		static_key_enabled(&apple_gl2_ppl_pt_promote_active),
		(s64)atomic64_read(&ppl_dyn_promoted),
		(s64)atomic64_read(&ppl_dyn_demoted),
		(s64)atomic64_read(&ppl_dyn_promote_fail),
		ppl_st.m2bc.ran,
		ppl_st.m2bc.tcr_ok_noop, ppl_st.m2bc.tcr_refuse_t1sz, ppl_st.m2bc.tcr_refuse_a1,
		ppl_st.m2bc.sctlr_ok_noop, ppl_st.m2bc.sctlr_refuse_m,
		ppl_st.m2bc.sctlr_refuse_c, ppl_st.m2bc.sctlr_refuse_wxn,
		ppl_st.m2bc.hcr_refuse_no_e2h,
		ppl_st.m2bc.switch_mm_refuse_priv, ppl_st.m2bc.switch_mm_refuse_bad_tg0,
		ppl_st.m2bc.mmio_fdt_populated,
		ppl_st.m2bc.dma_allow_normal, ppl_st.m2bc.dma_refuse_carveout,
		ppl_st.m2bc.dma_refuse_dart_mmio, ppl_st.m2bc.dma_refuse_promoted_pt,
		ppl_st.m2bc.dma_allow_after_demote,
		ppl_st.m2bc.mmio_allow_kern_rw, ppl_st.m2bc.mmio_refuse_el0,
		ppl_st.m2bc.mmio_refuse_exec,
		ppl_st.m2bc.s2_refuse_carveout, ppl_st.m2bc.s2_refuse_dart_mmio,
		ppl_st.m2bc.s2_pt_promote_ok, ppl_st.m2bc.s2_pte_refuse_carveout,
		ppl_st.m2bc.s2_pte_refuse_s1_pt, ppl_st.m2bc.s2_pte_allow_normal,
		ppl_st.m2bc.s2_pt_demote_ok,
		ppl_st.m2bc.mmio_slot8_read_ok, ppl_st.m2bc.mmio_slot8_write_fault);
	mutex_unlock(&ppl_test_lock);
	return len;
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_selftest_show);

ssize_t apple_gl2_ppl_selftest_store(const char *buf, size_t count)
{
	if (!ppl_initialized)
		return -ENODEV;

	mutex_lock(&ppl_test_lock);
	if (sysfs_streq(buf, "selftest")) {
		apple_gl2_ppl_run_basic_selftest();
	} else if (sysfs_streq(buf, "selftest_m2bc")) {
		apple_gl2_ppl_run_m2bc_selftest();
	} else if (sysfs_streq(buf, "enable_hooks")) {
		static_branch_enable(&apple_gl2_ppl_active);
		pr_info("apple-gl2-ppl: live arm64 PTE hooks ENABLED across all CPUs\n");
	} else if (sysfs_streq(buf, "enable_pt_promote")) {
		static_branch_enable(&apple_gl2_ppl_active);
		static_branch_enable(&apple_gl2_ppl_pt_promote_active);
		pr_info("apple-gl2-ppl: live dynamic user PT Slot-8 promotion ENABLED\n");
	} else if (sysfs_streq(buf, "promote_init_mm")) {
		ppl_walk_init_mm_promote(true);
		static_branch_enable(&apple_gl2_ppl_active);
		ppl_walk_init_mm_promote(false);
		static_branch_enable(&apple_gl2_ppl_pt_promote_active);
		pr_info("apple-gl2-ppl: promote_init_mm done (promoted=%u fail=%u)\n",
			ppl_init_mm_promoted, ppl_init_mm_failed);
	} else if (sysfs_streq(buf, "lock_mmio")) {
		int mmio_locked = 0;
		u32 i;

		static_branch_enable(&apple_gl2_ppl_mmio_locked);
		ppl_boot_locked = true;
		for (i = 0; i < ppl_mmio_tracked_cnt; i++)
			mmio_locked += apple_gl2_ppl_lock_mmio_range(ppl_mmio_tracked[i].va,
								     ppl_mmio_tracked[i].size);
		pr_info("apple-gl2-ppl: lock_mmio done (locked=%d pages tracked=%u)\n",
			mmio_locked, ppl_mmio_tracked_cnt);
	} else if (sysfs_streq(buf, "set_enforce")) {
		s64 enf_rc = apple_gl2_call(GL2_PPL_OP_SET_ENFORCE, 1, 0, 0, NULL);

		pr_info("apple-gl2-ppl: set_enforce rc=%lld\n", enf_rc);
	} else if (sysfs_streq(buf, "probe_gxf_bits")) {
		int last_cpu = cpumask_last(cpu_online_mask);
		int i;

		for (i = 0; i < 5; i++) {
			int cpu = last_cpu - i;

			if (cpu <= 0 || !cpu_online(cpu))
				continue;
			smp_call_function_single(cpu, ppl_probe_gxf_bit_on_cpu,
						 (void *)(uintptr_t)i, 1);
			pr_info("apple-gl2-ppl: gxf_bit%d cpu%d set=%#llx clr=%#llx st=%d/%d/%d/%d null=%d gl2t=%llu ping=%d\n",
				i + 1, cpu, ppl_st.gxf_bits[i].rb_set, ppl_st.gxf_bits[i].rb_clear,
				ppl_st.gxf_bits[i].cfg_st, ppl_st.gxf_bits[i].enter_st,
				ppl_st.gxf_bits[i].abort_st, ppl_st.gxf_bits[i].vbar_gl1_st,
				ppl_st.gxf_bits[i].null_rc, ppl_st.gxf_bits[i].null_gl2_traps,
				ppl_st.gxf_bits[i].ping_ok);
		}
	} else if (strncmp(buf, "lock_gxf_cpu ", 13) == 0) {
		unsigned int target_cpu = 0;
		long long mask_s = 0;
		u64 mask;
		struct ppl_lock_gxf_arg arg;

		if (sscanf(buf + 13, "%u %lli", &target_cpu, &mask_s) != 2 ||
		    mask_s <= 0 || target_cpu >= nr_cpu_ids || !cpu_online(target_cpu)) {
			mutex_unlock(&ppl_test_lock);
			return -EINVAL;
		}
		mask = (u64)mask_s;
		if (!(mask & APPLE_GXF_EN)) {
			mutex_unlock(&ppl_test_lock);
			return -EINVAL;
		}
		arg.out = &ppl_st;
		arg.mask = mask;
		smp_call_function_single(target_cpu, ppl_lock_gxf_on_cpu, &arg, 1);
		pr_info("apple-gl2-ppl: lock_gxf_cpu(%u, %#llx) done (rc=%d rb=%#llx st=%d/%d/%d/%d ping=%d)\n",
			target_cpu, mask, ppl_st.lock_gxf_rc, ppl_st.lock_gxf_rb,
			ppl_st.el2_msr_gxf_config_status,
			ppl_st.el2_msr_gxf_enter_status,
			ppl_st.el2_msr_gxf_abort_status,
			ppl_st.el2_msr_vbar_gl1_status,
			ppl_st.gl2_ping_after_gxf_ok);
	} else if (sysfs_streq(buf, "lock_gxf") || strncmp(buf, "lock_gxf ", 9) == 0) {
		int cpu;
		u64 mask = APPLE_GXF_EN | APPLE_GXF_CONFIG_LOCKS;
		struct ppl_lock_gxf_arg arg0, arg_other;

		if (strncmp(buf, "lock_gxf ", 9) == 0) {
			if (kstrtou64(buf + 9, 0, &mask) || !(mask & APPLE_GXF_EN)) {
				mutex_unlock(&ppl_test_lock);
				return -EINVAL;
			}
		}

		arg0.out = &ppl_st;
		arg0.mask = mask;
		arg_other.out = NULL;
		arg_other.mask = mask;
		/*
		 * CRITICAL ORDERING: activate GL2 5-reg routing (TTBR0/TCR/SCTLR/HCR)
		 * on ALL CPUs BEFORE latching GXF_CONFIG_EL1 on any CPU!
		 */
		WRITE_ONCE(apple_gl2_gxf_locked_flag, 1U);
		static_branch_enable(&apple_gl2_gxf_locked);
		WRITE_ONCE(ppl_target_gxf_lock, mask);
		smp_call_function_single(0, ppl_lock_gxf_on_cpu, &arg0, 1);
		for_each_online_cpu(cpu) {
			if (cpu != 0)
				smp_call_function_single(cpu, ppl_lock_gxf_on_cpu, &arg_other, 1);
		}
		pr_info("apple-gl2-ppl: lock_gxf(%#llx) done (gxf_rb=%#llx st=%d/%d/%d/%d ping=%d)\n",
			mask, ppl_st.lock_gxf_rb,
			ppl_st.el2_msr_gxf_config_status,
			ppl_st.el2_msr_gxf_enter_status,
			ppl_st.el2_msr_gxf_abort_status,
			ppl_st.el2_msr_vbar_gl1_status,
			ppl_st.gl2_ping_after_gxf_ok);
	} else if (sysfs_streq(buf, "lock_vmsa_ttbr1") || strncmp(buf, "lock_vmsa_ttbr1 ", 16) == 0) {
		int cpu;
		u64 mask = APPLE_VMSA_LOCK_TTBR1 | APPLE_VMSA_LOCK_MMU;

		if (strncmp(buf, "lock_vmsa_ttbr1 ", 16) == 0) {
			if (kstrtou64(buf + 16, 0, &mask) || !mask) {
				mutex_unlock(&ppl_test_lock);
				return -EINVAL;
			}
		}
		WRITE_ONCE(ppl_target_vmsa_lock, mask);
		for_each_online_cpu(cpu)
			smp_call_function_single(cpu, ppl_lock_vmsa_ttbr1_on_cpu, &mask, 1);
		pr_info("apple-gl2-ppl: lock_vmsa_ttbr1(%#llx) done (rb=%#llx ttbr1_st=%d vbar_st=%d gl2_t1=%d ping=%d)\n",
			mask, ppl_st.lock_vmsa_rb,
			ppl_st.el2_msr_ttbr1_status, ppl_st.el2_msr_vbar_el1_status,
			ppl_st.gl2_set_ttbr1_rc, ppl_st.gl2_ping_after_vmsa_ok);
	} else if (sysfs_streq(buf, "probe_gxf_reg_traps")) {
		int target_cpu = cpumask_last(cpu_online_mask);

		smp_call_function_single(target_cpu, ppl_probe_gxf_reg_traps_on_cpu,
					 &ppl_st, 1);
		pr_info("apple-gl2-ppl: gxf_regs_en1 cpu%d live=%#llx hcr=%d actlr=%d cpacr=%d sctlr=%d tcr=%d ttbr0=%d ttbr1=%d vbar=%d cntkctl=%d ctxidr=%d tpidr0=%d sprr_u=%d umask0=%d apia=%d por0=%d\n",
			target_cpu, ppl_st.gxf_regs.gxf_live,
			ppl_st.gxf_regs.hcr_el2, ppl_st.gxf_regs.actlr_el1, ppl_st.gxf_regs.cpacr_el1,
			ppl_st.gxf_regs.sctlr_el1, ppl_st.gxf_regs.tcr_el1,
			ppl_st.gxf_regs.ttbr0_el1, ppl_st.gxf_regs.ttbr1_el1, ppl_st.gxf_regs.vbar_el1,
			ppl_st.gxf_regs.cntkctl_el1, ppl_st.gxf_regs.contextidr_el1, ppl_st.gxf_regs.tpidr_el0,
			ppl_st.gxf_regs.sprr_user, ppl_st.gxf_regs.sprr_umask0,
			ppl_st.gxf_regs.apiakeylo_el1, ppl_st.gxf_regs.por_el0);
	} else if (sysfs_streq(buf, "probe_gxf_aic_regs")) {
		int target_cpu = cpumask_last(cpu_online_mask);

		smp_call_function_single(target_cpu, ppl_probe_gxf_aic_regs_on_cpu,
					 &ppl_st, 1);
		pr_info("apple-gl2-ppl: gxf_aic_en1 cpu%d live=%#llx ipi_sr=%d rr_l=%d rr_g=%d ipi_cr=%d vm_tmr=%d siq=%d pmcr0=%d upmcr0=%d upmsr=%d ich_hcr=%d ich_misr=%d cntp0=%d cntv0=%d cntp02=%d cntv02=%d amx=%d afpcr=%d aspsr=%d\n",
			target_cpu, ppl_st.gxf_aic.gxf_live,
			ppl_st.gxf_aic.ipi_sr, ppl_st.gxf_aic.ipi_rr_local, ppl_st.gxf_aic.ipi_rr_global,
			ppl_st.gxf_aic.ipi_cr, ppl_st.gxf_aic.vm_tmr_fiq, ppl_st.gxf_aic.siq_cfg,
			ppl_st.gxf_aic.pmcr0, ppl_st.gxf_aic.upmcr0, ppl_st.gxf_aic.upmsr,
			ppl_st.gxf_aic.ich_hcr, ppl_st.gxf_aic.ich_misr,
			ppl_st.gxf_aic.cntp_ctl0, ppl_st.gxf_aic.cntv_ctl0,
			ppl_st.gxf_aic.cntp_ctl02, ppl_st.gxf_aic.cntv_ctl02,
			ppl_st.gxf_aic.amx_ctl, ppl_st.gxf_aic.afpcr0, ppl_st.gxf_aic.aspsr1);
	} else if (sysfs_streq(buf, "probe_gxf_irq_spin")) {
		int target_cpu = cpumask_last(cpu_online_mask);

		work_on_cpu(target_cpu, ppl_probe_gxf_irq_spin_work, &ppl_st);
		pr_info("apple-gl2-ppl: gxf_irq_spin cpu%d before=%#llx after=%#llx traps=%llu esr=%#llx elr=%#llx ping=%d\n",
			target_cpu,
			ppl_st.gxf_irq_spin.gxf_before, ppl_st.gxf_irq_spin.gxf_after,
			ppl_st.gxf_irq_spin.gl2_traps, ppl_st.gxf_irq_spin.last_trap_esr,
			ppl_st.gxf_irq_spin.last_trap_elr, ppl_st.gxf_irq_spin.ping_ok);
	} else if (sysfs_streq(buf, "probe_gxf_wfi_once")) {
		int target_cpu = cpumask_last(cpu_online_mask);
		struct ppl_wfi_work pw;

		INIT_WORK(&pw.work, ppl_probe_gxf_wfi_workfn);
		pw.out = &ppl_st;
		queue_work_on(target_cpu, system_wq, &pw.work);
		msleep(25);
		smp_call_function_single(target_cpu, ppl_noop_ipi, NULL, 0);
		flush_work(&pw.work);
		pr_info("apple-gl2-ppl: gxf_wfi_once cpu%d gxf=%#llx(%d) ent=%#llx(%d) sprr=%#llx(%d) ping=%d\n",
			target_cpu,
			ppl_st.gxf_wfi.gxf_after, ppl_st.gxf_wfi.gxf_rd_err,
			ppl_st.gxf_wfi.enter_after, ppl_st.gxf_wfi.enter_rd_err,
			ppl_st.gxf_wfi.sprr_after, ppl_st.gxf_wfi.sprr_rd_err,
			ppl_st.gxf_wfi.ping_ok);
	} else if (sysfs_streq(buf, "lock_vbar")) {
		int cpu;
		u64 mask = APPLE_VMSA_LOCK_VBAR;

		WRITE_ONCE(ppl_target_vmsa_lock, mask);
		for_each_online_cpu(cpu) {
			u64 rb = 0;

			smp_call_function_single(cpu, ppl_lock_vbar_on_cpu, &rb, 1);
			if (cpu == 0)
				ppl_st.lock_vmsa_rb = rb;
		}
		pr_info("apple-gl2-ppl: lock_vbar(%#llx) done across all online CPUs (rb=%#llx vbar_st=%d)\n",
			mask, ppl_st.lock_vmsa_rb, ppl_st.el2_msr_vbar_el1_status);
	} else if (sysfs_streq(buf, "probe_vmsa_isolated")) {
		int target_cpu = cpumask_last(cpu_online_mask);

		if (target_cpu > 5 && cpu_online(target_cpu - 5))
			target_cpu -= 5;
		if (target_cpu <= 0) {
			mutex_unlock(&ppl_test_lock);
			return -EINVAL;
		}
		smp_call_function_single(target_cpu, ppl_probe_vmsa_isolated_on_cpu,
					 &ppl_st, 1);
		pr_info("apple-gl2-ppl: probe_vmsa_isolated cpu%d (vmsa=%#llx ttbr1_st=%d vbar_st=%d gl2_t1=%d ttbr0_st=%d gl2_t0=%d clear=%#llx)\n",
			target_cpu, ppl_st.lock_vmsa_rb,
			ppl_st.el2_msr_ttbr1_status, ppl_st.el2_msr_vbar_el1_status,
			ppl_st.gl2_set_ttbr1_rc, ppl_st.el2_msr_ttbr0_status,
			ppl_st.gl2_set_ttbr0_rc, ppl_st.vmsa_clear_rb);
	} else {
		mutex_unlock(&ppl_test_lock);
		return -EINVAL;
	}
	mutex_unlock(&ppl_test_lock);
	return count;
}
EXPORT_SYMBOL_GPL(apple_gl2_ppl_selftest_store);
