// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon GL2 monitor backend for KVM VHE EL2 mediation.
 *
 * Maps KVM's neutral kvm_hyp_mon_ops hooks for guest enter/leave, stage-2
 * context load, stage-2 / nested S1E2 TLB maintenance, guest/vEL2 AT fast
 * paths, pre-arming guest VBAR_EL1 registration, and (in full mode) stage-2
 * page-table lifecycle and PTE mutations to Aura's resident GL2 monitor.
 *
 * At register level (GL2_PT_MODE_REGS), stage-2 page-table lifecycle and PTE
 * write callbacks remain NULL so hyp_mon.c executes them directly in-kernel.
 */

#define pr_fmt(fmt) "apple_gl2_kvm: " fmt

#include <linux/align.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/kprobes.h>
#include <linux/minmax.h>
#include <linux/percpu.h>
#include <linux/printk.h>
#include <linux/smp.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/barrier.h>
#include <asm/kvm_asm.h>
#include <asm/kvm_hyp.h>
#include <asm/kvm_hyp_mon.h>
#include <asm/kvm_mmu.h>
#include <asm/kvm_pgtable.h>
#include <asm/memory.h>
#include <asm/page.h>
#include <asm/pgtable-hwdef.h>
#include <asm/sections.h>
#include <asm/spectre.h>
#include <asm/sysreg.h>
#include <asm/virt.h>

#define GL2_VTTBR_PA_MASK	GENMASK_ULL(47, 14)
#define GL2_VTTBR_META_MASK	(GENMASK_ULL(63, 48) | BIT_ULL(0))
#define GL2_S2_IPA_OP_MASK	GENMASK_ULL(35, 0)

static struct gl2_pt_at_req ptmon_at_reqs[GL2_PT_MAX_CPUS] __aligned(64);
static DEFINE_PER_CPU(phys_addr_t, apple_gl2_active_s2_root);
static u64 apple_gl2_guest_vbar_slots[GL2_PT_MAX_GUEST_VBAR_SLOTS];
static bool apple_gl2_guest_vbar_ready;

void __ptmon_init apple_gl2_kvm_register_guest_vbars(void)
{
	struct apple_gl2_ret ret;
	u64 nslots = GL2_PT_MAX_GUEST_VBAR_SLOTS;
	u64 vbar;
	unsigned int slot, registered = 0;

	if (!is_kernel_in_hyp_mode())
		return;
	if (!(apple_gl2_ptmon_features() & GL2_PT_FEAT_GUEST_VBAR))
		return;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS,
				   GL2_PT_CAP_GUEST_VBAR_SLOTS, 0, 0, 0, 0);
	if (ret.rc == 0 && ret.val)
		nslots = min_t(u64, ret.val, GL2_PT_MAX_GUEST_VBAR_SLOTS);
	nslots = min_t(u64, nslots, BP_HARDEN_EL2_SLOTS);

	vbar = (u64)CHOOSE_VHE_SYM(__kvm_hyp_vector);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_GUEST_VBAR, vbar,
				   HYP_VECTOR_DIRECT, 0, 0, 0);
	if (ret.rc != 0) {
		pr_warn("SET_GUEST_VBAR(slot=0 va=%#llx) failed: %lld\n",
			vbar, ret.rc);
		return;
	}
	apple_gl2_guest_vbar_slots[HYP_VECTOR_DIRECT] = vbar;
	registered = 1;

	for (slot = HYP_VECTOR_SPECTRE_DIRECT; slot < nslots; slot++) {
		vbar = (u64)__kvm_vector_slot2addr(
			CHOOSE_VHE_SYM(__bp_harden_hyp_vecs), slot);
		ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_GUEST_VBAR, vbar,
					   slot, 0, 0, 0);
		if (ret.rc != 0) {
			pr_warn("SET_GUEST_VBAR(slot=%u va=%#llx) failed: %lld\n",
				slot, vbar, ret.rc);
			continue;
		}
		apple_gl2_guest_vbar_slots[slot] = vbar;
		registered++;
	}

	apple_gl2_guest_vbar_ready = true;
	pr_info("registered guest VBAR_EL1 slots (slot0=%#llx, %u/%llu slots)\n",
		apple_gl2_guest_vbar_slots[HYP_VECTOR_DIRECT],
		registered, nslots);
}

static int apple_gl2_kvm_load_stage2(u64 vtcr, u64 vttbr)
{
	u64 s2_root_pa = vttbr & GL2_VTTBR_PA_MASK;
	u64 vttbr_meta = vttbr & GL2_VTTBR_META_MASK;
	struct apple_gl2_ret ret;
	unsigned long flags;

	local_irq_save(flags);
	if (!s2_root_pa) {
		ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_STAGE2,
					   0, 0, 0, 0, 0);
		if (likely(ret.rc == 0))
			this_cpu_write(apple_gl2_active_s2_root, 0);
		local_irq_restore(flags);
		return (int)ret.rc;
	}

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_STAGE2, s2_root_pa,
				   vttbr_meta, vtcr, 0, 0);
	if (unlikely(ret.rc < 0)) {
		/*
		 * Fail closed: clear VTTBR_EL2 so no previous VM's stage-2
		 * root remains installed after a refusal.
		 */
		apple_gl2_ptmon_call(GL2_PT_OP_SET_STAGE2, 0, 0, 0, 0, 0);
		this_cpu_write(apple_gl2_active_s2_root, 0);
		local_irq_restore(flags);
		return (int)ret.rc;
	}

	this_cpu_write(apple_gl2_active_s2_root, (phys_addr_t)s2_root_pa);
	local_irq_restore(flags);
	return 0;
}
NOKPROBE_SYMBOL(apple_gl2_kvm_load_stage2);

static int apple_gl2_kvm_enter_guest(u64 hcr, u64 hcrx, bool set_hcrx)
{
	u64 vttbr_meta = 0;
	struct apple_gl2_ret ret;

	if (likely(apple_gl2_guest_vbar_ready)) {
		unsigned int slot = __this_cpu_read(bp_hardening_data.slot);
		u64 want = __this_cpu_read(kvm_hyp_vector);

		if (unlikely(slot >= GL2_PT_MAX_GUEST_VBAR_SLOTS ||
			     !apple_gl2_guest_vbar_slots[slot] ||
			     apple_gl2_guest_vbar_slots[slot] != want)) {
			pr_err_once("unregistered guest VBAR_EL1 (slot=%u want=%#llx)\n",
				    slot, want);
			return -EACCES;
		}
		vttbr_meta = (u64)slot << GL2_PT_ENTER_VBAR_SLOT_SHIFT;
	}

	ret = apple_gl2_ptmon_call(GL2_PT_OP_ENTER_GUEST_CTX, 0, vttbr_meta, 0,
				   hcr, set_hcrx ? hcrx : 0);
	return (int)ret.rc;
}
NOKPROBE_SYMBOL(apple_gl2_kvm_enter_guest);

static int apple_gl2_kvm_leave_guest(u64 hcr, u64 hcrx, bool set_hcrx)
{
	u64 flags = set_hcrx ? 0 : GL2_PT_LEAVE_SKIP_HCRX;
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_LEAVE_GUEST_CTX, flags,
				   0, 0, 0, 0);
	return (int)ret.rc;
}
NOKPROBE_SYMBOL(apple_gl2_kvm_leave_guest);

static int apple_gl2_map_s1e2_tlbi(u64 sys_encoding, u64 *sub_op)
{
	switch (sys_encoding) {
	case OP_TLBI_ALLE2:
	case OP_TLBI_ALLE2IS:
	case OP_TLBI_ALLE2OS:
	case OP_TLBI_VMALLE1:
	case OP_TLBI_VMALLE1IS:
	case OP_TLBI_VMALLE1OS:
	case OP_TLBI_ALLE2NXS:
	case OP_TLBI_ALLE2ISNXS:
	case OP_TLBI_ALLE2OSNXS:
	case OP_TLBI_VMALLE1NXS:
	case OP_TLBI_VMALLE1ISNXS:
	case OP_TLBI_VMALLE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_VMALLE1IS;
		return 0;
	case OP_TLBI_VAE2:
	case OP_TLBI_VAE2IS:
	case OP_TLBI_VAE2OS:
	case OP_TLBI_VAE1:
	case OP_TLBI_VAE1IS:
	case OP_TLBI_VAE1OS:
	case OP_TLBI_VAE2NXS:
	case OP_TLBI_VAE2ISNXS:
	case OP_TLBI_VAE2OSNXS:
	case OP_TLBI_VAE1NXS:
	case OP_TLBI_VAE1ISNXS:
	case OP_TLBI_VAE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_VAE1IS;
		return 0;
	case OP_TLBI_VALE2:
	case OP_TLBI_VALE2IS:
	case OP_TLBI_VALE2OS:
	case OP_TLBI_VALE1:
	case OP_TLBI_VALE1IS:
	case OP_TLBI_VALE1OS:
	case OP_TLBI_VALE2NXS:
	case OP_TLBI_VALE2ISNXS:
	case OP_TLBI_VALE2OSNXS:
	case OP_TLBI_VALE1NXS:
	case OP_TLBI_VALE1ISNXS:
	case OP_TLBI_VALE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_VALE1IS;
		return 0;
	case OP_TLBI_ASIDE1:
	case OP_TLBI_ASIDE1IS:
	case OP_TLBI_ASIDE1OS:
	case OP_TLBI_ASIDE1NXS:
	case OP_TLBI_ASIDE1ISNXS:
	case OP_TLBI_ASIDE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_ASIDE1IS;
		return 0;
	case OP_TLBI_VAAE1:
	case OP_TLBI_VAAE1IS:
	case OP_TLBI_VAAE1OS:
	case OP_TLBI_VAAE1NXS:
	case OP_TLBI_VAAE1ISNXS:
	case OP_TLBI_VAAE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_VAAE1IS;
		return 0;
	case OP_TLBI_VAALE1:
	case OP_TLBI_VAALE1IS:
	case OP_TLBI_VAALE1OS:
	case OP_TLBI_VAALE1NXS:
	case OP_TLBI_VAALE1ISNXS:
	case OP_TLBI_VAALE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_VAALE1IS;
		return 0;
	case OP_TLBI_RVAE2:
	case OP_TLBI_RVAE2IS:
	case OP_TLBI_RVAE2OS:
	case OP_TLBI_RVAE1:
	case OP_TLBI_RVAE1IS:
	case OP_TLBI_RVAE1OS:
	case OP_TLBI_RVAE2NXS:
	case OP_TLBI_RVAE2ISNXS:
	case OP_TLBI_RVAE2OSNXS:
	case OP_TLBI_RVAE1NXS:
	case OP_TLBI_RVAE1ISNXS:
	case OP_TLBI_RVAE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_RVAE1IS;
		return 0;
	case OP_TLBI_RVALE2:
	case OP_TLBI_RVALE2IS:
	case OP_TLBI_RVALE2OS:
	case OP_TLBI_RVALE1:
	case OP_TLBI_RVALE1IS:
	case OP_TLBI_RVALE1OS:
	case OP_TLBI_RVALE2NXS:
	case OP_TLBI_RVALE2ISNXS:
	case OP_TLBI_RVALE2OSNXS:
	case OP_TLBI_RVALE1NXS:
	case OP_TLBI_RVALE1ISNXS:
	case OP_TLBI_RVALE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_RVALE1IS;
		return 0;
	case OP_TLBI_RVAAE1:
	case OP_TLBI_RVAAE1IS:
	case OP_TLBI_RVAAE1OS:
	case OP_TLBI_RVAAE1NXS:
	case OP_TLBI_RVAAE1ISNXS:
	case OP_TLBI_RVAAE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_RVAAE1IS;
		return 0;
	case OP_TLBI_RVAALE1:
	case OP_TLBI_RVAALE1IS:
	case OP_TLBI_RVAALE1OS:
	case OP_TLBI_RVAALE1NXS:
	case OP_TLBI_RVAALE1ISNXS:
	case OP_TLBI_RVAALE1OSNXS:
		*sub_op = GL2_PT_S1E2_TLBI_RVAALE1IS;
		return 0;
	default:
		return -EINVAL;
	}
}

static inline u64 apple_gl2_tlbi_op_with_vtcr(u64 op, u64 s2_root_pa, u64 vtcr)
{
	if (!s2_root_pa || apple_gl2_ptmon_abi_version() < GL2_PT_ABI_V1_10)
		return op;

	return op | GL2_PT_S2_TLBI_OP_HAS_VTCR |
	       ((vtcr & 0xFFFFFFFFULL) << GL2_PT_S2_TLBI_VTCR_SHIFT);
}

static int apple_gl2_kvm_tlb_exec(const struct kvm_hyp_tlb_req *req)
{
	u64 s2_root_pa = req->vttbr & GL2_VTTBR_PA_MASK;
	u64 vttbr_meta = req->vttbr & GL2_VTTBR_META_MASK;
	struct apple_gl2_ret ret;

	switch (req->op) {
	case KVM_HYP_TLBI_VMID:
		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa, vttbr_meta,
					   apple_gl2_tlbi_op_with_vtcr(
						GL2_PT_S2_TLBI_VMALLS12,
						s2_root_pa, req->vtcr),
					   0, 0);
		return (int)ret.rc;

	case KVM_HYP_TLBI_VMID_IPA:
		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa, vttbr_meta,
					   apple_gl2_tlbi_op_with_vtcr(
						GL2_PT_S2_TLBI_IPA,
						s2_root_pa, req->vtcr),
					   (req->addr >> 12) & GL2_S2_IPA_OP_MASK,
					   0);
		return (int)ret.rc;

	case KVM_HYP_TLBI_VMID_IPA_NSH:
		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa, vttbr_meta,
					   apple_gl2_tlbi_op_with_vtcr(
						GL2_PT_S2_TLBI_IPA_NSH,
						s2_root_pa, req->vtcr),
					   (req->addr >> 12) & GL2_S2_IPA_OP_MASK,
					   0);
		return (int)ret.rc;

	case KVM_HYP_TLBI_VMID_RANGE: {
		u64 op = apple_gl2_tlbi_op_with_vtcr(GL2_PT_S2_TLBI_IPA_RANGE,
						     s2_root_pa, req->vtcr);
		unsigned long remaining = req->pages;
		u64 ipa = req->addr;

		while (remaining) {
			u32 chunk = min_t(unsigned long, remaining,
					  GL2_PT_S2_TLBI_MAX_PAGES);
			u64 flags = (remaining > chunk) ?
				    GL2_PT_S2_TLBI_F_SKIP_S1 : 0;

			ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
						   s2_root_pa, vttbr_meta,
						   op,
						   (ipa >> 12) & GL2_S2_IPA_OP_MASK,
						   (flags << 32) | chunk);
			if (ret.rc)
				return (int)ret.rc;

			ipa += (u64)chunk * PAGE_SIZE;
			remaining -= chunk;
		}
		return 0;
	}

	case KVM_HYP_TLBI_CPU_CONTEXT:
		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa,
					   s2_root_pa ? vttbr_meta : 0,
					   apple_gl2_tlbi_op_with_vtcr(
						GL2_PT_S2_TLBI_CPU_CTX,
						s2_root_pa, req->vtcr),
					   0, 0);
		return (int)ret.rc;

	case KVM_HYP_TLBI_S1E2: {
		u64 sub_op;
		int rc = apple_gl2_map_s1e2_tlbi(req->sys_encoding, &sub_op);

		if (rc)
			return rc;

		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa, vttbr_meta,
					   apple_gl2_tlbi_op_with_vtcr(
						GL2_PT_S2_TLBI_S1E2,
						s2_root_pa, req->vtcr),
					   req->addr, sub_op);
		return (int)ret.rc;
	}

	default:
		return -EINVAL;
	}
}
NOKPROBE_SYMBOL(apple_gl2_kvm_tlb_exec);

static int apple_gl2_map_at_op(u32 op, u32 *gl2_op)
{
	switch (op) {
	case OP_AT_S1E1R:
		*gl2_op = GL2_PT_AT_S1E1R;
		return 0;
	case OP_AT_S1E1W:
		*gl2_op = GL2_PT_AT_S1E1W;
		return 0;
	case OP_AT_S1E0R:
		*gl2_op = GL2_PT_AT_S1E0R;
		return 0;
	case OP_AT_S1E0W:
		*gl2_op = GL2_PT_AT_S1E0W;
		return 0;
	case OP_AT_S1E1RP:
		*gl2_op = GL2_PT_AT_S1E1RP;
		return 0;
	case OP_AT_S1E1WP:
		*gl2_op = GL2_PT_AT_S1E1WP;
		return 0;
	case OP_AT_S1E1A:
		*gl2_op = GL2_PT_AT_S1E1A;
		return 0;
	default:
		return -EINVAL;
	}
}

static int apple_gl2_kvm_at_exec(const struct kvm_hyp_at_req *req,
				 u64 *par_out)
{
	struct gl2_pt_at_req *at;
	struct apple_gl2_ret ret;
	u64 saved_por_el0 = 0;
	unsigned long flags;
	unsigned int cpu;
	u32 at_op;

	*par_out = SYS_PAR_EL1_F;

	if (apple_gl2_map_at_op(req->op, &at_op))
		return -EINVAL;

	local_irq_save(flags);
	cpu = smp_processor_id();
	if (unlikely(cpu >= GL2_PT_MAX_CPUS)) {
		local_irq_restore(flags);
		return -ERANGE;
	}

	at = &ptmon_at_reqs[cpu];
	at->s2_root_pa = req->switch_s2 ? (req->vttbr & GL2_VTTBR_PA_MASK) : 0;
	at->vttbr_meta = req->switch_s2 ? (req->vttbr & GL2_VTTBR_META_MASK) : 0;
	at->vtcr_el2 = req->switch_s2 ? req->vtcr : 0;
	at->hcr_el2 = req->hcr;
	at->vaddr = req->vaddr;
	at->at_op = at_op;
	at->flags = (req->pstate_pan ? GL2_PT_AT_F_PAN : 0) |
		    (req->switch_s2 ? GL2_PT_AT_F_SWITCH_S2 : 0);
	at->reserved[0] = 0;
	at->reserved[1] = 0;

	if (req->switch_por_el0) {
		saved_por_el0 = read_sysreg_s(SYS_POR_EL0);
		write_sysreg_s(req->por_el0, SYS_POR_EL0);
	}

	dsb(ishst);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_AT_EXEC,
				   __pa_symbol(at), 0, 0, 0, 0);

	if (req->switch_por_el0)
		write_sysreg_s(saved_por_el0, SYS_POR_EL0);

	local_irq_restore(flags);

	if (unlikely(ret.rc < 0))
		return (int)ret.rc;

	*par_out = ret.val;
	return 0;
}
NOKPROBE_SYMBOL(apple_gl2_kvm_at_exec);

/* --- Full-mode Stage-2 page-table lifecycle and PTE mutation --- */

static inline u64 apple_gl2_s2_range_lvl_mode(s8 level, u64 mode)
{
	return ((u64)(u8)level & GL2_PT_RANGE_LEVEL_MASK) |
	       (mode << GL2_PT_RANGE_MODE_SHIFT);
}

static inline void apple_gl2_s2_slot_to_pa_idx(const kvm_pte_t *ptep,
					       u64 *tbl_pa_out, u32 *idx_out)
{
	phys_addr_t pa = __pa(ptep);

	*tbl_pa_out = (u64)(pa & PAGE_MASK);
	*idx_out = (u32)((pa & ~PAGE_MASK) / sizeof(kvm_pte_t));
}

static void apple_gl2_kvm_unpin_s2_cpu(void *arg)
{
	phys_addr_t target = *(const phys_addr_t *)arg;
	struct apple_gl2_ret ret;

	if (this_cpu_read(apple_gl2_active_s2_root) != target)
		return;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_STAGE2, 0, 0, 0, 0, 0);
	if (unlikely(ret.rc < 0))
		pr_err_ratelimited("SET_STAGE2(0) unpin failed on CPU%d for %pa: %lld\n",
				   smp_processor_id(), &target, ret.rc);
	else
		this_cpu_write(apple_gl2_active_s2_root, 0);
}

static void apple_gl2_kvm_unpin_s2_all_cpus(phys_addr_t phys)
{
	cpumask_t mask;
	int cpu;

	cpus_read_lock();
	cpumask_clear(&mask);
	for_each_online_cpu(cpu) {
		if (READ_ONCE(per_cpu(apple_gl2_active_s2_root, cpu)) == phys)
			cpumask_set_cpu(cpu, &mask);
	}
	if (!cpumask_empty(&mask))
		on_each_cpu_mask(&mask, apple_gl2_kvm_unpin_s2_cpu, &phys, 1);
	cpus_read_unlock();
}

static void apple_gl2_kvm_s2_clear_page(phys_addr_t page_pa, s8 level)
{
	const kvm_pte_t *tbl = (const kvm_pte_t *)__va(page_pa);
	unsigned int max_entries = (level == 0) ? 2U : PTRS_PER_PTE;
	unsigned int i = 0;

	while (i < max_entries) {
		if (!kvm_pte_valid(READ_ONCE(tbl[i]))) {
			i++;
			continue;
		}

		/*
		 * At level 2, WRITE_RANGE(CLEAR) limits valid 32 MiB block
		 * leaves cleared per call to 1 (blk_lim = 1) to bound per-call
		 * frame refcount release work. Clear non-L3 valid entries
		 * individually via WRITE_ENTRY; batch L3 leaves via
		 * WRITE_RANGE(CLEAR) in up to GL2_PT_MAX_RANGE-entry windows.
		 */
		if (level < 3) {
			struct apple_gl2_ret ret;

			ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY,
						   (u64)page_pa, i, 0,
						   (u64)(u8)level, 0);
			if (unlikely(ret.rc < 0))
				panic("apple_gl2_kvm: S2 clear WRITE_ENTRY failed (pa=%pa idx=%u lvl=%d rc=%lld)",
				      &page_pa, i, level, ret.rc);
			i++;
			continue;
		}

		{
			unsigned int limit = min_t(unsigned int, max_entries,
						   i + GL2_PT_MAX_RANGE);
			unsigned int last = i, j;
			u32 count;
			u64 start_cnt;
			struct apple_gl2_ret ret;

			for (j = i + 1; j < limit; j++) {
				if (kvm_pte_valid(READ_ONCE(tbl[j])))
					last = j;
			}
			count = (u32)(last - i + 1U);
			start_cnt = (u64)i | ((u64)count << 32);
			ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_RANGE,
						   (u64)page_pa, start_cnt,
						   0, 0,
						   apple_gl2_s2_range_lvl_mode(
							level,
							GL2_PT_RANGE_CLEAR));
			if (unlikely(ret.rc < 0))
				panic("apple_gl2_kvm: S2 clear WRITE_RANGE failed (pa=%pa idx=%u cnt=%u lvl=%d rc=%lld)",
				      &page_pa, i, count, level, ret.rc);
			i = last + 1U;
		}
	}
}

static int apple_gl2_kvm_s2_alloc_root(phys_addr_t phys, size_t size,
				       s8 start_level, u64 vtcr)
{
	unsigned int npages, i;
	struct apple_gl2_ret ret;

	if (!apple_gl2_guest_vbar_ready) {
		pr_err_once("cannot allocate full-mode stage-2 root without GL2_PT_FEAT_GUEST_VBAR\n");
		return -EOPNOTSUPP;
	}
	if (!size || !IS_ALIGNED(size, PAGE_SIZE) || !IS_ALIGNED(phys, size) ||
	    start_level < 0 || start_level > 3)
		return -EINVAL;

	npages = (unsigned int)(size >> PAGE_SHIFT);
	apple_gl2_pgtable_set_linear_prot(phys, npages, true, _RET_IP_);

	for (i = 0; i < npages; i++) {
		u64 page_pa = (u64)phys + ((u64)i << PAGE_SHIFT);

		ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, page_pa,
					   GL2_PT_FRAME_S2_PT,
					   (u64)(u8)start_level,
					   GL2_PT_RETYPE_IS_ROOT, 0);
		if (unlikely(ret.rc < 0)) {
			while (i--) {
				u64 undo_pa = (u64)phys +
					      ((u64)i << PAGE_SHIFT);

				apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, undo_pa,
						     GL2_PT_FRAME_ORDINARY,
						     0, 0, 0);
			}
			apple_gl2_pgtable_set_linear_prot(phys, npages, false,
							  _RET_IP_);
			return (int)ret.rc;
		}
	}

	return 0;
}

static void apple_gl2_kvm_s2_free_root(phys_addr_t phys, size_t size,
				       s8 start_level)
{
	unsigned int npages = (unsigned int)(size >> PAGE_SHIFT);
	unsigned int i;

	if (!npages)
		return;

	apple_gl2_kvm_unpin_s2_all_cpus(phys);

	for (i = 0; i < npages; i++) {
		phys_addr_t page_pa = phys + ((phys_addr_t)i << PAGE_SHIFT);
		struct apple_gl2_ret ret;

		apple_gl2_kvm_s2_clear_page(page_pa, start_level);
		ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)page_pa,
					   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
		if (unlikely(ret.rc < 0))
			panic("apple_gl2_kvm: RETYPE(S2_ROOT->ORDINARY) failed (pa=%pa lvl=%d rc=%lld)",
			      &page_pa, start_level, ret.rc);
	}

	apple_gl2_pgtable_set_linear_prot(phys, npages, false, _RET_IP_);
}

static int apple_gl2_kvm_s2_alloc_table(phys_addr_t phys, s8 level)
{
	struct apple_gl2_ret ret;

	if (!IS_ALIGNED(phys, PAGE_SIZE) || level < 0 || level > 3)
		return -EINVAL;

	apple_gl2_pgtable_set_linear_prot(phys, 1, true, _RET_IP_);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)phys,
				   GL2_PT_FRAME_S2_PT, (u64)(u8)level, 0, 0);
	if (unlikely(ret.rc < 0)) {
		apple_gl2_pgtable_set_linear_prot(phys, 1, false, _RET_IP_);
		return (int)ret.rc;
	}
	return 0;
}

static void apple_gl2_kvm_s2_free_table(phys_addr_t phys, s8 level)
{
	struct apple_gl2_ret ret;

	apple_gl2_kvm_s2_clear_page(phys, level);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)phys,
				   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
	if (unlikely(ret.rc < 0))
		panic("apple_gl2_kvm: RETYPE(S2_PT->ORDINARY) failed (pa=%pa lvl=%d rc=%lld)",
		      &phys, level, ret.rc);

	apple_gl2_pgtable_set_linear_prot(phys, 1, false, _RET_IP_);
}

static void apple_gl2_kvm_s2_clear_pte(kvm_pte_t *ptep, s8 level)
{
	u64 tbl_pa;
	u32 idx;
	struct apple_gl2_ret ret;

	apple_gl2_s2_slot_to_pa_idx(ptep, &tbl_pa, &idx);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY, tbl_pa, idx, 0,
				   (u64)(u8)level, 0);
	if (unlikely(ret.rc < 0))
		panic("apple_gl2_kvm: S2 clear_pte refused (rc=%lld tbl=%#llx idx=%u lvl=%d)",
		      ret.rc, tbl_pa, idx, level);
}

static int apple_gl2_kvm_s2_set_pte(kvm_pte_t *ptep, kvm_pte_t new, s8 level)
{
	u64 tbl_pa;
	u32 idx;
	struct apple_gl2_ret ret;

	apple_gl2_s2_slot_to_pa_idx(ptep, &tbl_pa, &idx);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_WRITE_ENTRY, tbl_pa, idx, new,
				   (u64)(u8)level, 0);
	if (likely(ret.rc == 0))
		return 0;
	if (kvm_pte_valid(new) &&
	    (ret.rc == -EACCES || ret.rc == -EOVERFLOW)) {
		pr_warn_ratelimited("S2 set_pte refused (rc=%lld tbl=%#llx idx=%u lvl=%d val=%#llx)\n",
				    ret.rc, tbl_pa, idx, level, new);
		return (int)ret.rc;
	}

	panic("apple_gl2_kvm: S2 set_pte refused (rc=%lld tbl=%#llx idx=%u lvl=%d val=%#llx)",
	      ret.rc, tbl_pa, idx, level, new);
}

static int apple_gl2_kvm_s2_cmpxchg_pte(kvm_pte_t *ptep, kvm_pte_t old,
					kvm_pte_t new, s8 level)
{
	u64 tbl_pa;
	u32 idx;
	struct apple_gl2_ret ret;

	apple_gl2_s2_slot_to_pa_idx(ptep, &tbl_pa, &idx);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_CMPXCHG_ENTRY, tbl_pa, idx,
				   old, new, (u64)(u8)level);
	if (likely(ret.rc == 0))
		return 0;
	if (likely(ret.rc == -EAGAIN))
		return -EAGAIN;
	if (kvm_pte_valid(new) &&
	    (ret.rc == -EACCES || ret.rc == -EOVERFLOW)) {
		pr_warn_ratelimited("S2 cmpxchg_pte refused (rc=%lld tbl=%#llx idx=%u lvl=%d old=%#llx new=%#llx)\n",
				    ret.rc, tbl_pa, idx, level, old, new);
		return (int)ret.rc;
	}

	panic("apple_gl2_kvm: S2 cmpxchg_pte refused (rc=%lld tbl=%#llx idx=%u lvl=%d old=%#llx new=%#llx)",
	      ret.rc, tbl_pa, idx, level, old, new);
}

static int apple_gl2_kvm_write_vbar(u64 vbar)
{
	if (apple_gl2_guest_vbar_ready)
		return 0;

	if (apple_gl2_pgtable_is_adopted()) {
		pr_err_once("VBAR_EL1 mediation requires GL2_PT_FEAT_GUEST_VBAR in full mode (vbar=%#llx)\n",
			    vbar);
		return -EOPNOTSUPP;
	}

	kvm_hyp_direct_write_vbar(vbar);
	return 0;
}
NOKPROBE_SYMBOL(apple_gl2_kvm_write_vbar);

static struct kvm_hyp_mon_ops apple_gl2_kvm_mon_ops __ro_after_init = {
	.load_stage2	= apple_gl2_kvm_load_stage2,
	.enter_guest	= apple_gl2_kvm_enter_guest,
	.leave_guest	= apple_gl2_kvm_leave_guest,
	.tlb_exec	= apple_gl2_kvm_tlb_exec,
	.write_vbar	= apple_gl2_kvm_write_vbar,
	.at_exec	= apple_gl2_kvm_at_exec,
};

static const char *apple_gl2_kvm_refuse_reason __ro_after_init;

static int apple_gl2_kvm_refuse_s2_root(phys_addr_t phys, size_t size,
					s8 start_level, u64 vtcr)
{
	pr_warn_once("KVM guest creation refused; GL2 monitor KVM mediation is unavailable (%s)\n",
		     apple_gl2_kvm_refuse_reason ?: "unknown");
	return -EOPNOTSUPP;
}

static int apple_gl2_kvm_refuse_vbar(u64 vbar)
{
	return -EOPNOTSUPP;
}

static const struct kvm_hyp_mon_ops apple_gl2_kvm_refuse_stub_ops = {
	.s2_alloc_root	= apple_gl2_kvm_refuse_s2_root,
	.write_vbar	= apple_gl2_kvm_refuse_vbar,
};

static bool apple_gl2_kvm_registered __initdata;

static int __init apple_gl2_kvm_register_refuse_stub(const char *reason)
{
	int rc;

	apple_gl2_kvm_refuse_reason = reason;
	rc = kvm_hyp_mon_register(&apple_gl2_kvm_refuse_stub_ops);
	if (rc) {
		pr_err("kvm_hyp_mon_register(refuse stub, %s) failed: %d\n",
		       reason, rc);
		return rc;
	}
	apple_gl2_kvm_registered = true;
	return 0;
}

int __init apple_gl2_kvm_mon_register(void)
{
	bool adopted = apple_gl2_pgtable_is_adopted();
	int rc;

	if (apple_gl2_kvm_registered)
		return 0;

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (apple_gl2_ptmon_is_late_adopt_pending()) {
		rc = apple_gl2_kvm_register_refuse_stub("adopt=late");
		if (rc)
			return rc;
		pr_warn("WARNING: apple_gl2_ptmon.adopt=late defers monitor activation past pure_initcall; KVM guest creation will be refused (-EOPNOTSUPP); use adopt=early for KVM\n");
		return 0;
	}
#endif

	if (!apple_gl2_ptmon_active())
		return 0;

	if (apple_gl2_ptmon_stop_is_adopt()) {
		pr_info("skipping KVM mediation registration (apple_gl2_ptmon.stop=adopt)\n");
		return 0;
	}

	if (!(apple_gl2_ptmon_features() & GL2_PT_FEAT_STAGE2)) {
		if (adopted) {
			pr_err("GL2 monitor lacks GL2_PT_FEAT_STAGE2 in full mode; refusing KVM guest creation (-EOPNOTSUPP)\n");
			return apple_gl2_kvm_register_refuse_stub("missing GL2_PT_FEAT_STAGE2");
		}
		pr_warn("GL2 monitor lacks GL2_PT_FEAT_STAGE2; KVM mediation not registered\n");
		return 0;
	}

	if (apple_gl2_guest_vbar_ready)
		apple_gl2_kvm_mon_ops.manages_vbar = true;

	if (adopted) {
		apple_gl2_kvm_mon_ops.s2_alloc_root = apple_gl2_kvm_s2_alloc_root;
		if (apple_gl2_guest_vbar_ready) {
			apple_gl2_kvm_mon_ops.s2_free_root =
				apple_gl2_kvm_s2_free_root;
			apple_gl2_kvm_mon_ops.s2_alloc_table =
				apple_gl2_kvm_s2_alloc_table;
			apple_gl2_kvm_mon_ops.s2_free_table =
				apple_gl2_kvm_s2_free_table;
			apple_gl2_kvm_mon_ops.s2_clear_pte =
				apple_gl2_kvm_s2_clear_pte;
			apple_gl2_kvm_mon_ops.s2_set_pte =
				apple_gl2_kvm_s2_set_pte;
			apple_gl2_kvm_mon_ops.s2_cmpxchg_pte =
				apple_gl2_kvm_s2_cmpxchg_pte;
			apple_gl2_kvm_mon_ops.s2_make_pte =
				apple_gl2_kvm_s2_set_pte;
		}
	}

	rc = kvm_hyp_mon_register(&apple_gl2_kvm_mon_ops);
	if (rc) {
		pr_err("kvm_hyp_mon_register failed: %d\n", rc);
		if (adopted && rc != -EBUSY) {
			pr_err("full mode: refusing KVM guest creation (-EOPNOTSUPP) after registration failure\n");
			apple_gl2_kvm_register_refuse_stub("registration failed");
		}
		return rc;
	}

	apple_gl2_kvm_registered = true;
	if (adopted && apple_gl2_guest_vbar_ready)
		pr_info("registered KVM VHE EL2 mediation backend (full mode, guest VBAR mediated)\n");
	else if (adopted)
		pr_warn("registered KVM VHE EL2 mediation backend (full mode, monitor lacks GL2_PT_FEAT_GUEST_VBAR; KVM will fail closed)\n");
	else
		pr_info("registered KVM VHE EL2 mediation backend (register level%s)\n",
			apple_gl2_guest_vbar_ready ? ", guest VBAR mediated" : "");
	return 0;
}

static int __init apple_gl2_kvm_mon_init(void)
{
	return apple_gl2_kvm_mon_register();
}
pure_initcall(apple_gl2_kvm_mon_init);
