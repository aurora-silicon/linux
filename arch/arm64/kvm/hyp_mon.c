// SPDX-License-Identifier: GPL-2.0-only
/*
 * Neutral out-of-line frontend for VHE EL2 KVM mediation.
 *
 * When no platform backend is registered (or for any NULL callback), each
 * hook executes the standard in-kernel operation so that call paths and
 * rates can be verified before plugging in a higher-privilege monitor.
 */

#include <linux/align.h>
#include <linux/bitfield.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/jump_label.h>
#include <linux/kprobes.h>
#include <linux/kvm_host.h>
#include <linux/string.h>

#include <asm/alternative.h>
#include <asm/barrier.h>
#include <asm/kvm_arm.h>
#include <asm/kvm_asm.h>
#include <asm/kvm_hyp_mon.h>
#include <asm/kvm_mmu.h>
#include <asm/kvm_pgtable.h>
#include <asm/sections.h>
#include <asm/sysreg.h>
#include <asm/tlbflush.h>

#include "hyp_mon.h"

DEFINE_STATIC_KEY_FALSE(kvm_hyp_mon_enabled);
DEFINE_STATIC_KEY_FALSE(kvm_hyp_mon_manages_vbar);

static const struct kvm_hyp_mon_ops kvm_hyp_mon_default_ops;
static const struct kvm_hyp_mon_ops *kvm_hyp_mon_ops __ro_after_init =
	&kvm_hyp_mon_default_ops;
static bool kvm_hyp_mon_registered __ro_after_init;
static bool kvm_hyp_mon_boot_enable __initdata;

bool kvm_hyp_mon_is_registered(void)
{
	return kvm_hyp_mon_registered;
}

int __init kvm_hyp_mon_register(const struct kvm_hyp_mon_ops *ops)
{
	if (!ops)
		return -EINVAL;
	if (kvm_hyp_mon_registered)
		return -EBUSY;

	kvm_hyp_mon_ops = ops;
	kvm_hyp_mon_registered = true;
	if (ops->manages_vbar)
		static_branch_enable(&kvm_hyp_mon_manages_vbar);
	static_branch_enable(&kvm_hyp_mon_enabled);

	return 0;
}

static int __init early_kvm_hyp_mediation(char *arg)
{
	return kstrtobool(arg, &kvm_hyp_mon_boot_enable);
}
early_param("kvm-arm.hyp_mediation", early_kvm_hyp_mediation);

static int __init kvm_hyp_mon_init(void)
{
	if (kvm_hyp_mon_boot_enable && !kvm_hyp_mon_registered)
		static_branch_enable(&kvm_hyp_mon_enabled);

	return 0;
}
core_initcall(kvm_hyp_mon_init);

int __kvm_hyp_mon_s2_alloc_root(phys_addr_t phys, size_t size,
				s8 start_level, u64 vtcr)
{
	kvm_hyp_mon_count(KVM_HYP_MON_S2_ALLOC_ROOT);

	if (kvm_hyp_mon_ops->s2_alloc_root)
		return kvm_hyp_mon_ops->s2_alloc_root(phys, size,
						      start_level, vtcr);
	return 0;
}

void __kvm_hyp_mon_s2_free_root(phys_addr_t phys, size_t size, s8 start_level)
{
	kvm_hyp_mon_count(KVM_HYP_MON_S2_FREE_ROOT);

	if (kvm_hyp_mon_ops->s2_free_root)
		kvm_hyp_mon_ops->s2_free_root(phys, size, start_level);
}

int __kvm_hyp_mon_s2_alloc_table(phys_addr_t phys, s8 level)
{
	kvm_hyp_mon_count(KVM_HYP_MON_S2_ALLOC_TABLE);

	if (kvm_hyp_mon_ops->s2_alloc_table)
		return kvm_hyp_mon_ops->s2_alloc_table(phys, level);
	return 0;
}

void __kvm_hyp_mon_s2_free_table(phys_addr_t phys, s8 level)
{
	kvm_hyp_mon_count(KVM_HYP_MON_S2_FREE_TABLE);

	if (kvm_hyp_mon_ops->s2_free_table)
		kvm_hyp_mon_ops->s2_free_table(phys, level);
}

void __kvm_hyp_mon_s2_clear_pte(kvm_pte_t *ptep, s8 level)
{
	kvm_hyp_mon_count(KVM_HYP_MON_S2_CLEAR_PTE);

	if (kvm_hyp_mon_ops->s2_clear_pte) {
		kvm_hyp_mon_ops->s2_clear_pte(ptep, level);
		return;
	}

	WRITE_ONCE(*ptep, 0);
}

int __kvm_hyp_mon_s2_set_pte(kvm_pte_t *ptep, kvm_pte_t new, s8 level)
{
	kvm_hyp_mon_count(KVM_HYP_MON_S2_SET_PTE);

	if (kvm_hyp_mon_ops->s2_set_pte)
		return kvm_hyp_mon_ops->s2_set_pte(ptep, new, level);

	WRITE_ONCE(*ptep, new);
	return 0;
}

int __kvm_hyp_mon_s2_cmpxchg_pte(kvm_pte_t *ptep, kvm_pte_t old,
				 kvm_pte_t new, s8 level)
{
	kvm_hyp_mon_count(KVM_HYP_MON_S2_CMPXCHG_PTE);

	if (kvm_hyp_mon_ops->s2_cmpxchg_pte)
		return kvm_hyp_mon_ops->s2_cmpxchg_pte(ptep, old, new, level);

	return cmpxchg(ptep, old, new) == old ? 0 : -EAGAIN;
}

int __kvm_hyp_mon_s2_make_pte(kvm_pte_t *ptep, kvm_pte_t new, s8 level)
{
	kvm_hyp_mon_count(KVM_HYP_MON_S2_MAKE_PTE);

	if (kvm_hyp_mon_ops->s2_make_pte)
		return kvm_hyp_mon_ops->s2_make_pte(ptep, new, level);

	/* Order table writes and refcounts before publishing the PTE */
	smp_store_release(ptep, new);
	return 0;
}

int __kvm_hyp_mon_s2_bbm_set_pte(kvm_pte_t *ptep, kvm_pte_t old, kvm_pte_t new,
				 s8 level, bool shared, struct kvm_s2_mmu *mmu,
				 u64 addr, bool skip_bbm_tlbi,
				 bool *old_evicted)
{
	kvm_pte_t locked_pte;
	int ret;

	if (old_evicted)
		*old_evicted = false;

	kvm_hyp_mon_count(KVM_HYP_MON_S2_BBM_SET_PTE);

	if (kvm_hyp_mon_ops->s2_bbm_set_pte)
		return kvm_hyp_mon_ops->s2_bbm_set_pte(ptep, old, new, level,
						       shared, mmu, addr,
						       skip_bbm_tlbi,
						       old_evicted);

	/*
	 * When replacing an invalid descriptor, callers have already completed
	 * any CMOs and page refcount updates before invoking us and no TLB
	 * invalidation is required. Install @new directly in a single write or
	 * cmpxchg rather than transitioning through KVM_INVALID_PTE_TYPE_LOCKED.
	 */
	if (!kvm_pte_valid(old)) {
		if (!shared) {
			if (kvm_hyp_mon_ops->s2_make_pte)
				return kvm_hyp_mon_ops->s2_make_pte(ptep, new,
								    level);
			smp_store_release(ptep, new);
			return 0;
		}
		if (kvm_hyp_mon_ops->s2_cmpxchg_pte)
			return kvm_hyp_mon_ops->s2_cmpxchg_pte(ptep, old, new,
							       level);
		return cmpxchg(ptep, old, new) == old ? 0 : -EAGAIN;
	}

	locked_pte = FIELD_PREP(KVM_INVALID_PTE_TYPE_MASK,
				KVM_INVALID_PTE_TYPE_LOCKED);
	if (!shared) {
		if (kvm_hyp_mon_ops->s2_set_pte)
			ret = kvm_hyp_mon_ops->s2_set_pte(ptep, locked_pte,
							  level);
		else {
			WRITE_ONCE(*ptep, locked_pte);
			ret = 0;
		}
		if (unlikely(ret))
			return ret;
	} else {
		ret = kvm_hyp_mon_ops->s2_cmpxchg_pte ?
		      kvm_hyp_mon_ops->s2_cmpxchg_pte(ptep, old, locked_pte,
						      level) :
		      (cmpxchg(ptep, old, locked_pte) == old ? 0 : -EAGAIN);
		if (ret)
			return ret;
	}

	if (!skip_bbm_tlbi) {
		if (level != KVM_PGTABLE_LAST_LEVEL &&
		    FIELD_GET(KVM_PTE_TYPE, old) == KVM_PTE_TYPE_TABLE) {
			u64 size = kvm_granule_size(level);
			u64 base = ALIGN_DOWN(addr, size);

			kvm_tlb_flush_vmid_range(mmu, base, size);
		} else {
			kvm_call_hyp(__kvm_tlb_flush_vmid_ipa, mmu, addr, level);
		}
	}

	/* Order table writes and TLB invalidation before publishing the PTE */
	if (kvm_hyp_mon_ops->s2_make_pte)
		ret = kvm_hyp_mon_ops->s2_make_pte(ptep, new, level);
	else {
		smp_store_release(ptep, new);
		ret = 0;
	}
	if (unlikely(ret)) {
		/*
		 * Restore the previously valid descriptor so existing mappings
		 * and child table links stay intact. If restoration itself
		 * fails (e.g. a writable leaf racing into refcount overflow),
		 * clear the LOCKED marker to 0 and tell the caller to drop
		 * @old's table-page refcount.
		 */
		int restore_ret;

		if (kvm_hyp_mon_ops->s2_make_pte) {
			restore_ret = kvm_hyp_mon_ops->s2_make_pte(ptep, old,
								   level);
		} else {
			smp_store_release(ptep, old);
			restore_ret = 0;
		}

		if (unlikely(restore_ret)) {
			WARN_ON_ONCE(level != KVM_PGTABLE_LAST_LEVEL &&
				     FIELD_GET(KVM_PTE_TYPE, old) ==
				     KVM_PTE_TYPE_TABLE);
			if (kvm_hyp_mon_ops->s2_clear_pte)
				kvm_hyp_mon_ops->s2_clear_pte(ptep, level);
			else
				WRITE_ONCE(*ptep, 0);
			if (old_evicted)
				*old_evicted = true;
		}
		return ret;
	}

	return 0;
}

static __always_inline void __direct_load_stage2(u64 vtcr, u64 vttbr)
{
	write_sysreg(vtcr, vtcr_el2);
	write_sysreg(vttbr, vttbr_el2);

	/*
	 * ARM errata 1165522 and 1530923 require the actual execution of the
	 * above before we can switch to the EL1/EL0 translation regime used by
	 * the guest.
	 */
	asm(ALTERNATIVE("nop", "isb", ARM64_WORKAROUND_SPECULATIVE_AT));
}

int __kvm_hyp_mon_load_stage2(u64 vtcr, u64 vttbr)
{
	kvm_hyp_mon_count(KVM_HYP_MON_LOAD_STAGE2);
	if (kvm_hyp_mon_ops->load_stage2)
		return kvm_hyp_mon_ops->load_stage2(vtcr, vttbr);

	__direct_load_stage2(vtcr, vttbr);
	return 0;
}
NOKPROBE_SYMBOL(__kvm_hyp_mon_load_stage2);

int __kvm_hyp_mon_enter_guest(u64 hcr, u64 hcrx, bool set_hcrx)
{
	kvm_hyp_mon_count(KVM_HYP_MON_ENTER_GUEST);
	if (kvm_hyp_mon_ops->enter_guest)
		return kvm_hyp_mon_ops->enter_guest(hcr, hcrx, set_hcrx);

	write_sysreg_hcr(hcr);
	if (set_hcrx)
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
	return 0;
}
NOKPROBE_SYMBOL(__kvm_hyp_mon_enter_guest);

int __kvm_hyp_mon_leave_guest(u64 hcr, u64 hcrx, bool set_hcrx)
{
	kvm_hyp_mon_count(KVM_HYP_MON_LEAVE_GUEST);
	if (kvm_hyp_mon_ops->leave_guest)
		return kvm_hyp_mon_ops->leave_guest(hcr, hcrx, set_hcrx);

	if (set_hcrx)
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
	write_sysreg_hcr(hcr);
	return 0;
}
NOKPROBE_SYMBOL(__kvm_hyp_mon_leave_guest);

int kvm_hyp_mon_tlb_exec(const struct kvm_hyp_tlb_req *req)
{
	int ret = 0;
	u64 val;

	if (static_branch_unlikely(&kvm_hyp_mon_enabled)) {
		kvm_hyp_mon_count(KVM_HYP_MON_TLB_EXEC);
		if (kvm_hyp_mon_ops->tlb_exec)
			return kvm_hyp_mon_ops->tlb_exec(req);
	}

	__direct_load_stage2(req->vtcr, req->vttbr);
	val = read_sysreg(hcr_el2);
	val &= ~HCR_EL2_TGE;
	write_sysreg_hcr(val);
	isb();

	switch (req->op) {
	case KVM_HYP_TLBI_VMID_IPA:
		__tlbi_level(ipas2e1is, req->addr, req->level);
		dsb(ish);
		__tlbi(vmalle1is);
		__tlbi_sync_s1ish_hyp();
		isb();
		break;
	case KVM_HYP_TLBI_VMID_IPA_NSH:
		__tlbi_level(ipas2e1, req->addr, req->level);
		dsb(nsh);
		__tlbi(vmalle1);
		dsb(nsh);
		isb();
		break;
	case KVM_HYP_TLBI_VMID_RANGE:
		__flush_s2_tlb_range_op(ipas2e1is, req->addr, req->pages,
					PAGE_SIZE, TLBI_TTL_UNKNOWN);
		dsb(ish);
		__tlbi(vmalle1is);
		__tlbi_sync_s1ish_hyp();
		isb();
		break;
	case KVM_HYP_TLBI_VMID:
		__tlbi(vmalls12e1is);
		__tlbi_sync_s1ish_hyp();
		isb();
		break;
	case KVM_HYP_TLBI_CPU_CONTEXT:
		__tlbi(vmalle1);
		asm volatile("ic iallu");
		dsb(nsh);
		isb();
		break;
	case KVM_HYP_TLBI_S1E2:
		ret = kvm_hyp_tlbi_s1e2_op(req->addr, req->sys_encoding);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	write_sysreg_hcr(HCR_HOST_VHE_FLAGS);
	isb();

	if (req->restore_s2)
		__direct_load_stage2(req->restore_vtcr, req->restore_vttbr);

	return ret;
}
NOKPROBE_SYMBOL(kvm_hyp_mon_tlb_exec);

int __kvm_hyp_mon_write_por_el0(u64 val)
{
	kvm_hyp_mon_count(KVM_HYP_MON_WRITE_POR_EL0);
	if (kvm_hyp_mon_ops->write_por_el0)
		return kvm_hyp_mon_ops->write_por_el0(val);

	write_sysreg_s(val, SYS_POR_EL0);
	return 0;
}
NOKPROBE_SYMBOL(__kvm_hyp_mon_write_por_el0);

noinline void __unmediated_text kvm_hyp_direct_write_vbar(u64 vbar)
{
	write_sysreg(vbar, vbar_el1);
}
NOKPROBE_SYMBOL(kvm_hyp_direct_write_vbar);

int __kvm_hyp_mon_write_vbar(u64 vbar)
{
	kvm_hyp_mon_count(KVM_HYP_MON_WRITE_VBAR);
	if (kvm_hyp_mon_ops->write_vbar)
		return kvm_hyp_mon_ops->write_vbar(vbar);

	kvm_hyp_direct_write_vbar(vbar);
	return 0;
}
NOKPROBE_SYMBOL(__kvm_hyp_mon_write_vbar);

static bool __direct_at_s1e1p(u32 op, u64 vaddr, u64 pstate_pan)
{
	u64 host_pan;
	bool fail;

	host_pan = read_sysreg_s(SYS_PSTATE_PAN);
	write_sysreg_s(pstate_pan, SYS_PSTATE_PAN);

	switch (op) {
	case OP_AT_S1E1RP:
		fail = __kvm_at(OP_AT_S1E1RP, vaddr);
		break;
	case OP_AT_S1E1WP:
		fail = __kvm_at(OP_AT_S1E1WP, vaddr);
		break;
	default:
		WARN_ON_ONCE(1);
		fail = true;
		break;
	}

	write_sysreg_s(host_pan, SYS_PSTATE_PAN);

	return fail;
}
NOKPROBE_SYMBOL(__direct_at_s1e1p);

int kvm_hyp_mon_at_exec(const struct kvm_hyp_at_req *req, u64 *par_out)
{
	u64 saved_vttbr = 0, saved_vtcr = 0, saved_por_el0 = 0;
	u64 par = SYS_PAR_EL1_F;
	bool fail;

	if (static_branch_unlikely(&kvm_hyp_mon_enabled)) {
		kvm_hyp_mon_count(KVM_HYP_MON_AT_EXEC);
		if (kvm_hyp_mon_ops->at_exec)
			return kvm_hyp_mon_ops->at_exec(req, par_out);
	}

	if (req->switch_s2) {
		saved_vttbr = read_sysreg(vttbr_el2);
		saved_vtcr = read_sysreg(vtcr_el2);
		__direct_load_stage2(req->vtcr, req->vttbr);
	}

	if (req->switch_por_el0) {
		saved_por_el0 = read_sysreg_s(SYS_POR_EL0);
		write_sysreg_s(req->por_el0, SYS_POR_EL0);
	}

	write_sysreg_hcr(req->hcr);
	isb();

	switch (req->op) {
	case OP_AT_S1E1RP:
	case OP_AT_S1E1WP:
		fail = __direct_at_s1e1p(req->op, req->vaddr, req->pstate_pan);
		break;
	case OP_AT_S1E1R:
		fail = __kvm_at(OP_AT_S1E1R, req->vaddr);
		break;
	case OP_AT_S1E1W:
		fail = __kvm_at(OP_AT_S1E1W, req->vaddr);
		break;
	case OP_AT_S1E0R:
		fail = __kvm_at(OP_AT_S1E0R, req->vaddr);
		break;
	case OP_AT_S1E0W:
		fail = __kvm_at(OP_AT_S1E0W, req->vaddr);
		break;
	case OP_AT_S1E1A:
		fail = __kvm_at(OP_AT_S1E1A, req->vaddr);
		break;
	default:
		WARN_ON_ONCE(1);
		fail = true;
		break;
	}

	if (!fail)
		par = read_sysreg_par();

	write_sysreg_hcr(req->restore_hcr);
	if (req->restore_isb)
		isb();
	else if (req->switch_s2)
		/*
		 * ARM errata 1165522 and 1530923 require TGE to be 1 before
		 * we update the guest state.
		 */
		asm(ALTERNATIVE("nop", "isb", ARM64_WORKAROUND_SPECULATIVE_AT));

	if (req->switch_por_el0)
		write_sysreg_s(saved_por_el0, SYS_POR_EL0);

	if (req->switch_s2) {
		write_sysreg(saved_vttbr, vttbr_el2);
		write_sysreg(saved_vtcr, vtcr_el2);
	}

	*par_out = par;
	return 0;
}
NOKPROBE_SYMBOL(kvm_hyp_mon_at_exec);

void kvm_hyp_mon_fail_vm(struct kvm *kvm)
{
	if (!kvm)
		return;

	WRITE_ONCE(kvm->vm_dead, true);
	if (!irqs_disabled()) {
		kvm_vm_dead(kvm);
	} else {
		struct kvm_vcpu *vcpu;
		unsigned long i;

		kvm_for_each_vcpu(i, vcpu, kvm)
			kvm_make_request(KVM_REQ_VM_DEAD, vcpu);
	}
}
NOKPROBE_SYMBOL(kvm_hyp_mon_fail_vm);
