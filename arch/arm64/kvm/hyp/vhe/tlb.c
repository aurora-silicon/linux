// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2015 - ARM Ltd
 * Author: Marc Zyngier <marc.zyngier@arm.com>
 */

#include <linux/irqflags.h>

#include <asm/kvm_hyp.h>
#include <asm/kvm_mmu.h>
#include <asm/tlbflush.h>

static int run_vmid_tlbi(struct kvm_s2_mmu *mmu, struct kvm_hyp_tlb_req *req)
{
	struct kvm_vcpu *vcpu = kvm_get_running_vcpu();
	unsigned long flags;
	u64 tcr = 0, sctlr = 0;
	int ret;

	local_irq_save(flags);

	req->vtcr = mmu->vtcr;
	req->vttbr = kvm_get_vttbr(mmu);
	if (vcpu && vcpu->arch.hw_mmu && mmu != vcpu->arch.hw_mmu) {
		req->restore_s2 = true;
		req->restore_vtcr = vcpu->arch.hw_mmu->vtcr;
		req->restore_vttbr = kvm_get_vttbr(vcpu->arch.hw_mmu);
	}

	if (cpus_have_final_cap(ARM64_WORKAROUND_SPECULATIVE_AT)) {
		u64 val;

		/*
		 * For CPUs that are affected by ARM errata 1165522 or 1530923,
		 * we cannot trust stage-1 to be in a correct state at that
		 * point. Since we do not want to force a full load of the
		 * vcpu state, we prevent the EL1 page-table walker to
		 * allocate new TLBs. This is done by setting the EPD bits
		 * in the TCR_EL1 register. We also need to prevent it to
		 * allocate IPA->PA walks, so we enable the S1 MMU...
		 */
		tcr = read_sysreg_el1(SYS_TCR);
		val = tcr | TCR_EPD1_MASK | TCR_EPD0_MASK;
		write_sysreg_el1(val, SYS_TCR);
		sctlr = read_sysreg_el1(SYS_SCTLR);
		val = sctlr | SCTLR_ELx_M;
		write_sysreg_el1(val, SYS_SCTLR);
	}

	ret = kvm_hyp_mon_tlb_exec(req);

	if (cpus_have_final_cap(ARM64_WORKAROUND_SPECULATIVE_AT)) {
		/* Restore the registers to what they were */
		write_sysreg_el1(tcr, SYS_TCR);
		write_sysreg_el1(sctlr, SYS_SCTLR);
	}

	local_irq_restore(flags);

	if (unlikely(ret < 0) && mmu && mmu->arch)
		kvm_hyp_mon_fail_vm(kvm_s2_mmu_to_kvm(mmu));

	return ret;
}

void __kvm_tlb_flush_vmid_ipa(struct kvm_s2_mmu *mmu,
			      phys_addr_t ipa, int level)
{
	struct kvm_hyp_tlb_req req = {
		.op	= KVM_HYP_TLBI_VMID_IPA,
		.addr	= ipa,
		.level	= level,
	};

	dsb(ishst);
	run_vmid_tlbi(mmu, &req);
}

void __kvm_tlb_flush_vmid_ipa_nsh(struct kvm_s2_mmu *mmu,
				  phys_addr_t ipa, int level)
{
	struct kvm_hyp_tlb_req req = {
		.op	= KVM_HYP_TLBI_VMID_IPA_NSH,
		.addr	= ipa,
		.level	= level,
	};

	dsb(nshst);
	run_vmid_tlbi(mmu, &req);
}

void __kvm_tlb_flush_vmid_range(struct kvm_s2_mmu *mmu,
				phys_addr_t start, unsigned long pages)
{
	struct kvm_hyp_tlb_req req = {
		.op	= KVM_HYP_TLBI_VMID_RANGE,
		.addr	= round_down(start, PAGE_SIZE),
		.pages	= pages,
	};

	dsb(ishst);
	run_vmid_tlbi(mmu, &req);
}

void __kvm_tlb_flush_vmid(struct kvm_s2_mmu *mmu)
{
	struct kvm_hyp_tlb_req req = {
		.op	= KVM_HYP_TLBI_VMID,
	};

	dsb(ishst);
	run_vmid_tlbi(mmu, &req);
}

void __kvm_flush_cpu_context(struct kvm_s2_mmu *mmu)
{
	struct kvm_hyp_tlb_req req = {
		.op	= KVM_HYP_TLBI_CPU_CONTEXT,
	};

	run_vmid_tlbi(mmu, &req);
}

void __kvm_flush_vm_context(void)
{
	dsb(ishst);
	__tlbi(alle1is);
	__tlbi_sync_s1ish_hyp();
}

/*
 * TLB invalidation emulation for NV. For any given instruction, we
 * perform the following transformtions:
 *
 * - a TLBI targeting EL2 S1 is remapped to EL1 S1
 * - a non-shareable TLBI is upgraded to being inner-shareable
 * - an outer-shareable TLBI is also mapped to inner-shareable
 * - an nXS TLBI is upgraded to XS
 */
int __kvm_tlbi_s1e2(struct kvm_s2_mmu *mmu, u64 va, u64 sys_encoding)
{
	struct kvm_hyp_tlb_req req = {
		.op		= KVM_HYP_TLBI_S1E2,
		.addr		= va,
		.sys_encoding	= sys_encoding,
	};

	/*
	 * The guest will have provided its own DSB ISHST before trapping.
	 * If it hasn't, that's its own problem, and we won't paper over it
	 * (plus, there is plenty of extra synchronisation before we even
	 * get here...).
	 */
	if (!mmu)
		return kvm_hyp_tlbi_s1e2_op(va, sys_encoding);

	return run_vmid_tlbi(mmu, &req);
}
