// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon GL2 monitor backend for KVM VHE EL2 mediation.
 *
 * Maps KVM's neutral kvm_hyp_mon_ops hooks for guest enter/leave, stage-2
 * context load, stage-2 / nested S1E2 TLB maintenance, and guest/vEL2 AT
 * fast paths to Aura's resident GL2 monitor.
 *
 * At register level (GL2_PT_MODE_REGS), stage-2 page-table lifecycle and PTE
 * write callbacks remain NULL so hyp_mon.c executes them directly in-kernel.
 */

#define pr_fmt(fmt) "apple_gl2_kvm: " fmt

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/kprobes.h>
#include <linux/minmax.h>
#include <linux/printk.h>
#include <linux/smp.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/barrier.h>
#include <asm/kvm_hyp_mon.h>
#include <asm/memory.h>
#include <asm/sections.h>
#include <asm/sysreg.h>

#define GL2_VTTBR_PA_MASK	GENMASK_ULL(47, 14)
#define GL2_VTTBR_META_MASK	(GENMASK_ULL(63, 48) | BIT_ULL(0))
#define GL2_S2_IPA_OP_MASK	GENMASK_ULL(35, 0)

static struct gl2_pt_at_req ptmon_at_reqs[GL2_PT_MAX_CPUS] __aligned(64);

static int apple_gl2_kvm_load_stage2(u64 vtcr, u64 vttbr)
{
	u64 s2_root_pa = vttbr & GL2_VTTBR_PA_MASK;
	u64 vttbr_meta = vttbr & GL2_VTTBR_META_MASK;
	struct apple_gl2_ret ret;

	if (!s2_root_pa) {
		ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_STAGE2,
					   0, 0, 0, 0, 0);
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
		return (int)ret.rc;
	}

	return 0;
}
NOKPROBE_SYMBOL(apple_gl2_kvm_load_stage2);

static int apple_gl2_kvm_enter_guest(u64 hcr, u64 hcrx, bool set_hcrx)
{
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_ENTER_GUEST_CTX, 0, 0, 0,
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

static int apple_gl2_kvm_tlb_exec(const struct kvm_hyp_tlb_req *req)
{
	u64 s2_root_pa = req->vttbr & GL2_VTTBR_PA_MASK;
	u64 vttbr_meta = req->vttbr & GL2_VTTBR_META_MASK;
	struct apple_gl2_ret ret;

	switch (req->op) {
	case KVM_HYP_TLBI_VMID:
		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa, vttbr_meta,
					   GL2_PT_S2_TLBI_VMALLS12, 0, 0);
		return (int)ret.rc;

	case KVM_HYP_TLBI_VMID_IPA:
		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa, vttbr_meta,
					   GL2_PT_S2_TLBI_IPA,
					   (req->addr >> 12) & GL2_S2_IPA_OP_MASK,
					   0);
		return (int)ret.rc;

	case KVM_HYP_TLBI_VMID_IPA_NSH:
		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa, vttbr_meta,
					   GL2_PT_S2_TLBI_IPA_NSH,
					   (req->addr >> 12) & GL2_S2_IPA_OP_MASK,
					   0);
		return (int)ret.rc;

	case KVM_HYP_TLBI_VMID_RANGE: {
		unsigned long remaining = req->pages;
		u64 ipa = req->addr;

		while (remaining) {
			u32 chunk = min_t(unsigned long, remaining,
					  GL2_PT_S2_TLBI_MAX_PAGES);
			u64 flags = (remaining > chunk) ?
				    GL2_PT_S2_TLBI_F_SKIP_S1 : 0;

			ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
						   s2_root_pa, vttbr_meta,
						   GL2_PT_S2_TLBI_IPA_RANGE,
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
					   GL2_PT_S2_TLBI_CPU_CTX, 0, 0);
		return (int)ret.rc;

	case KVM_HYP_TLBI_S1E2: {
		u64 sub_op;
		int rc = apple_gl2_map_s1e2_tlbi(req->sys_encoding, &sub_op);

		if (rc)
			return rc;

		ret = apple_gl2_ptmon_call(GL2_PT_OP_STAGE2_TLBI,
					   s2_root_pa, vttbr_meta,
					   GL2_PT_S2_TLBI_S1E2,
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

static int apple_gl2_kvm_write_vbar(u64 vbar)
{
	if (apple_gl2_pgtable_is_adopted()) {
		pr_err_once("VBAR_EL1 mediation is not yet supported in full mode (vbar=%#llx)\n",
			    vbar);
		return -EOPNOTSUPP;
	}

	kvm_hyp_direct_write_vbar(vbar);
	return 0;
}
NOKPROBE_SYMBOL(apple_gl2_kvm_write_vbar);

/*
 * Stage-2 table lifecycle and PTE mutation callbacks are intentionally left
 * NULL at register level so hyp_mon.c runs its built-in direct pass-through.
 */
static const struct kvm_hyp_mon_ops apple_gl2_kvm_mon_ops = {
	.load_stage2	= apple_gl2_kvm_load_stage2,
	.enter_guest	= apple_gl2_kvm_enter_guest,
	.leave_guest	= apple_gl2_kvm_leave_guest,
	.tlb_exec	= apple_gl2_kvm_tlb_exec,
	.write_vbar	= apple_gl2_kvm_write_vbar,
	.at_exec	= apple_gl2_kvm_at_exec,
};

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
static int apple_gl2_kvm_late_adopt_refuse_s2_root(phys_addr_t phys,
						   size_t size,
						   s8 start_level, u64 vtcr)
{
	pr_warn_once("KVM is refused under debug apple_gl2_ptmon.adopt=late; boot with adopt=early for KVM\n");
	return -EOPNOTSUPP;
}

static int apple_gl2_kvm_late_adopt_refuse_vbar(u64 vbar)
{
	return -EOPNOTSUPP;
}

static const struct kvm_hyp_mon_ops apple_gl2_kvm_late_adopt_stub_ops = {
	.s2_alloc_root	= apple_gl2_kvm_late_adopt_refuse_s2_root,
	.write_vbar	= apple_gl2_kvm_late_adopt_refuse_vbar,
};
#endif

static bool apple_gl2_kvm_registered __initdata;

int __init apple_gl2_kvm_mon_register(void)
{
	int rc;

	if (apple_gl2_kvm_registered)
		return 0;

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (apple_gl2_ptmon_is_late_adopt_pending()) {
		rc = kvm_hyp_mon_register(&apple_gl2_kvm_late_adopt_stub_ops);
		if (rc) {
			pr_err("kvm_hyp_mon_register(late-adopt stub) failed: %d\n",
			       rc);
			return rc;
		}
		apple_gl2_kvm_registered = true;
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
		pr_warn("GL2 monitor lacks GL2_PT_FEAT_STAGE2; KVM mediation not registered\n");
		return 0;
	}

	rc = kvm_hyp_mon_register(&apple_gl2_kvm_mon_ops);
	if (rc) {
		pr_err("kvm_hyp_mon_register failed: %d\n", rc);
		return rc;
	}

	apple_gl2_kvm_registered = true;
	pr_info("registered KVM VHE EL2 mediation backend (register level)\n");
	return 0;
}

static int __init apple_gl2_kvm_mon_init(void)
{
	return apple_gl2_kvm_mon_register();
}
pure_initcall(apple_gl2_kvm_mon_init);
