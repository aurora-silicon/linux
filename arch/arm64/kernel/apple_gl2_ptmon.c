// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon GL2 monitor core and VMSA register mediation backend.
 *
 * Connects the neutral arm64_vmsa_ops interface to Aura's resident GL2
 * monitor using the shared genter transport from tpm_apple_gl2.c.
 *
 * Registration and boot-CPU arming occur in early_initcall (after vmalloc,
 * device tree unflattening, apple_sprr_check_cpu(), and boot-CPU feature
 * enablement, and before smp_init(), EFI runtime init, KVM init, and any
 * user context switch). When the monitor node is absent or reports
 * GL2_PT_MODE_OFF, this backend registers nothing and leaves the kernel
 * unchanged.
 */

#define pr_fmt(fmt) "apple_gl2_ptmon: " fmt

#include <linux/apple_gl2_ftpm.h>
#include <linux/bitfield.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/jump_label.h>
#include <linux/kprobes.h>
#include <linux/kstrtox.h>
#include <linux/mmu_context.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/percpu.h>
#include <linux/printk.h>
#include <linux/spinlock.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/apple_sprr.h>
#include <asm/cpu_ops.h>
#include <asm/pgtable-hwdef.h>
#include <asm/sections.h>
#include <asm/sysreg.h>
#include <asm/virt.h>
#include <asm/vmsa_ops.h>

DEFINE_STATIC_KEY_FALSE(apple_gl2_ptmon_enabled);

static u32 ptmon_abi_version __ro_after_init;
static u32 ptmon_mode __ro_after_init;
static u64 ptmon_features __ro_after_init;
static u64 ptmon_mon_asid __ro_after_init;
static u64 ptmon_max_cpus __ro_after_init;
static u64 ptmon_tcr_mutable_mask __ro_after_init;
static u64 ptmon_sctlr_mutable_mask __ro_after_init;
static const struct gl2_pt_diag_view *ptmon_diag_view __ro_after_init;

static DEFINE_PER_CPU(struct apple_gl2_ptmon_kstats, ptmon_kstats);
static DEFINE_RAW_SPINLOCK(ptmon_refusal_lock);
static struct apple_gl2_ptmon_refusal ptmon_last_refusal;
static bool ptmon_param_enabled __initdata = true;

static int __init apple_gl2_ptmon_param(char *str)
{
	if (!str)
		return -EINVAL;
	return kstrtobool(str, &ptmon_param_enabled);
}
early_param("apple_gl2_ptmon", apple_gl2_ptmon_param);

struct apple_gl2_cpu_boot_ctx {
	u64 task;
	u64 boot_mode;
};

static struct apple_gl2_cpu_boot_ctx ptmon_boot_ctx[GL2_PT_MAX_CPUS] __aligned(64);
static struct gl2_pt_cpu_start_req ptmon_start_reqs[GL2_PT_MAX_CPUS] __aligned(64);
static bool ptmon_start_req_prepared[GL2_PT_MAX_CPUS];

asmlinkage void apple_gl2_ptmon_secondary_entry(struct apple_gl2_cpu_boot_ctx *ctx);

static const char *const ptmon_op_names[GL2_PT_DIAG_OP_SLOTS] = {
	[0x00] = "VERSION",
	[0x01] = "GET_CAPS",
	[0x02] = "SET_LAYOUT",
	[0x03] = "ADOPT",
	[0x04] = "RETYPE",
	[0x05] = "WRITE_ENTRY",
	[0x06] = "WRITE_BATCH",
	[0x07] = "XCHG_ENTRY",
	[0x08] = "CMPXCHG_ENTRY",
	[0x09] = "SWITCH_USER_ROOT",
	[0x0A] = "APPROVE_EXEC",
	[0x0B] = "PARK",
	[0x0C] = "ARM_CPU",
	[0x0D] = "SET_TCR",
	[0x0E] = "SET_SCTLR",
	[0x0F] = "SET_MAIR",
	[0x10] = "SET_HCR",
	[0x11] = "SET_STAGE2",
	[0x12] = "ENTER_GUEST_CTX",
	[0x13] = "LEAVE_GUEST_CTX",
	[0x14] = "STAGE2_TLBI",
	[0x15] = "SET_CPU_START",
	[0x16] = "PREPARE_SLEEP",
	[0x17] = "DEV_TLBI",
	[0x18] = "DEV_TLBI_BATCH",
	[0x19] = "SET_USER_PERM",
	[0x1A] = "WRITE_RANGE",
	[0x1B] = "AT_EXEC",
	[0x1C] = "GET_STATS",
	[0x1D] = "GET_LAST_ERR",
};

const char *apple_gl2_ptmon_op_name(u32 slot)
{
	if (slot < ARRAY_SIZE(ptmon_op_names) && ptmon_op_names[slot])
		return ptmon_op_names[slot];
	return NULL;
}

u32 apple_gl2_ptmon_mode(void)
{
	return ptmon_mode;
}

u32 apple_gl2_ptmon_abi_version(void)
{
	return ptmon_abi_version;
}

u64 apple_gl2_ptmon_features(void)
{
	return ptmon_features;
}

u64 apple_gl2_ptmon_mon_asid(void)
{
	return ptmon_mon_asid;
}

u64 apple_gl2_ptmon_tcr_mutable_mask(void)
{
	return ptmon_tcr_mutable_mask;
}

u64 apple_gl2_ptmon_sctlr_mutable_mask(void)
{
	return ptmon_sctlr_mutable_mask;
}

const struct gl2_pt_diag_view *apple_gl2_ptmon_diag_view(void)
{
	return ptmon_diag_view;
}

void apple_gl2_ptmon_read_kstats(struct apple_gl2_ptmon_kstats *total)
{
	int cpu;
	u32 i;

	memset(total, 0, sizeof(*total));
	for_each_possible_cpu(cpu) {
		const struct apple_gl2_ptmon_kstats *s =
			per_cpu_ptr(&ptmon_kstats, cpu);

		for (i = 0; i < GL2_PT_DIAG_OP_SLOTS; i++) {
			total->op_counts[i] += READ_ONCE(s->op_counts[i]);
			total->op_errors[i] += READ_ONCE(s->op_errors[i]);
		}
		total->total_calls += READ_ONCE(s->total_calls);
		total->total_errors += READ_ONCE(s->total_errors);
	}
}

void apple_gl2_ptmon_read_last_refusal(struct apple_gl2_ptmon_refusal *out)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&ptmon_refusal_lock, flags);
	*out = ptmon_last_refusal;
	raw_spin_unlock_irqrestore(&ptmon_refusal_lock, flags);
}

static void ptmon_record_refusal(u64 op, s64 rc, u64 a0, u64 a1)
{
	unsigned long flags;
	u32 slot = (op >= GL2_PT_OP_BASE) ? (u32)(op - GL2_PT_OP_BASE) : GL2_PT_DIAG_OP_SLOTS;
	const char *name = apple_gl2_ptmon_op_name(slot);
	int cpu = raw_smp_processor_id();

	raw_spin_lock_irqsave(&ptmon_refusal_lock, flags);
	ptmon_last_refusal.seq++;
	ptmon_last_refusal.op = op;
	ptmon_last_refusal.rc = rc;
	ptmon_last_refusal.arg0 = a0;
	ptmon_last_refusal.arg1 = a1;
	ptmon_last_refusal.cpu = cpu;
	raw_spin_unlock_irqrestore(&ptmon_refusal_lock, flags);

	pr_err_ratelimited("CPU%d: op %#llx (%s) refused: rc=%lld a0=%#llx a1=%#llx\n",
			   cpu, op, name ? name : "unknown", rc, a0, a1);
}

struct apple_gl2_ret apple_gl2_ptmon_call(u64 op, u64 a0, u64 a1,
					  u64 a2, u64 a3, u64 a4)
{
	struct apple_gl2_ret ret;
	u64 slot = (op >= GL2_PT_OP_BASE) ?
		   (op - GL2_PT_OP_BASE) : GL2_PT_DIAG_OP_SLOTS;

	ret = apple_gl2_call(op, a0, a1, a2, a3, a4);

	if (slot < GL2_PT_DIAG_OP_SLOTS)
		raw_cpu_inc(ptmon_kstats.op_counts[slot]);
	raw_cpu_inc(ptmon_kstats.total_calls);

	if (unlikely(ret.rc < 0)) {
		if (slot < GL2_PT_DIAG_OP_SLOTS)
			raw_cpu_inc(ptmon_kstats.op_errors[slot]);
		raw_cpu_inc(ptmon_kstats.total_errors);
		ptmon_record_refusal(op, ret.rc, a0, a1);
	}

	return ret;
}
NOKPROBE_SYMBOL(apple_gl2_ptmon_call);

int apple_gl2_ptmon_set_user_perm(u64 perm)
{
	return (int)apple_gl2_ptmon_call(GL2_PT_OP_SET_USER_PERM,
					 perm, 0, 0, 0, 0).rc;
}

int apple_gl2_ptmon_set_cpu_start(unsigned int cpu,
				  const struct gl2_pt_cpu_start_req *req)
{
	struct apple_gl2_ret ret;

	if (!apple_gl2_ptmon_active())
		return -ENODEV;
	if (!req || cpu >= GL2_PT_MAX_CPUS ||
	    (ptmon_max_cpus && cpu >= ptmon_max_cpus))
		return -EINVAL;

	ptmon_start_reqs[cpu] = *req;
	dsb(ishst);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_CPU_START, cpu,
				   __pa_symbol(&ptmon_start_reqs[cpu]),
				   0, 0, 0);
	return (int)ret.rc;
}

int apple_gl2_ptmon_prepare_sleep(void)
{
	return (int)apple_gl2_ptmon_call(GL2_PT_OP_PREPARE_SLEEP,
					 0, 0, 0, 0, 0).rc;
}

/* --- arm64_vmsa_ops callbacks --- */

static void __noreturn ptmon_switch_user_root_fail_closed(phys_addr_t pgd_phys,
							  u64 x2,
							  u64 tcr_clear,
							  u64 tcr_set,
							  s64 rc)
{
	struct apple_gl2_ret fb;

	/*
	 * Never leave a task executing on the previous task's TTBR0_EL1 after
	 * a refused SWITCH_USER_ROOT: detach to reserved_pg_dir with ASID 0
	 * and TCR_EL1.EPD0=1 directly via apple_gl2_call() (preserving
	 * ptmon_last_refusal and avoiding recursion), then panic because
	 * switch_mm_irqs_off() runs under rq->__lock before switch_to() where
	 * current is still prev and signaling is unsafe.
	 */
	fb = apple_gl2_call(GL2_PT_OP_SWITCH_USER_ROOT,
			    __pa_symbol(reserved_pg_dir),
			    GL2_PT_SWITCH_F_TCR_MASK,
			    0, TCR_EPD0_MASK, 0);

	panic("apple_gl2_ptmon: SWITCH_USER_ROOT refused (rc=%lld pgd=%pa x2=%#llx tcr_clr=%#llx tcr_set=%#llx; fail-closed reserved+EPD0 rc=%lld)",
	      rc, &pgd_phys, x2, tcr_clear, tcr_set, fb.rc);
}

static void ptmon_switch_user_root(phys_addr_t pgd_phys, unsigned long asid,
				   bool cnp)
{
	struct apple_gl2_ret ret;
	u64 x2 = asid & GL2_PT_SWITCH_ASID_MASK;
	u64 tcr_clear = 0;

	/*
	 * Secondary CPUs enter via SET_CPU_START with TCR_EL1.EPD0=1.
	 * On the first switch to a real user root, clear EPD0 atomically in
	 * the same monitor call using the ABI v1.4 TCR mask flag.
	 */
	if (unlikely(read_sysreg(tcr_el1) & TCR_EPD0_MASK) &&
	    pgd_phys != __pa_symbol(reserved_pg_dir)) {
		x2 |= GL2_PT_SWITCH_F_TCR_MASK;
		tcr_clear = TCR_EPD0_MASK;
	}

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SWITCH_USER_ROOT,
				   pgd_phys, x2, tcr_clear, 0, 0);
	if (unlikely(ret.rc < 0))
		ptmon_switch_user_root_fail_closed(pgd_phys, x2, tcr_clear, 0,
						   ret.rc);
}

static void ptmon_switch_user_root_tcr(phys_addr_t pgd_phys, unsigned long asid,
				       bool cnp, u64 tcr_clear, u64 tcr_set)
{
	struct apple_gl2_ret ret;
	u64 x2 = (asid & GL2_PT_SWITCH_ASID_MASK) | GL2_PT_SWITCH_F_TCR_MASK;

	if (unlikely(read_sysreg(tcr_el1) & TCR_EPD0_MASK) &&
	    pgd_phys != __pa_symbol(reserved_pg_dir))
		tcr_clear |= TCR_EPD0_MASK;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SWITCH_USER_ROOT,
				   pgd_phys, x2, tcr_clear, tcr_set, 0);
	if (unlikely(ret.rc < 0))
		ptmon_switch_user_root_fail_closed(pgd_phys, x2, tcr_clear,
						   tcr_set, ret.rc);
}

static void ptmon_set_reserved_ttbr0_nosync(void)
{
	phys_addr_t pgd_phys = __pa_symbol(reserved_pg_dir);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SWITCH_USER_ROOT,
				   pgd_phys, 0, 0, 0, 0);
	if (unlikely(ret.rc < 0))
		ptmon_switch_user_root_fail_closed(pgd_phys, 0, 0, 0, ret.rc);
}

static void ptmon_install_ttbr0(phys_addr_t ttbr0)
{
	u64 root_pa = ttbr0 & GENMASK_ULL(47, 12);
	u64 asid = FIELD_GET(TTBRx_EL1_ASID_MASK, ttbr0);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SWITCH_USER_ROOT,
				   root_pa, asid, 0, 0, 0);
	if (unlikely(ret.rc < 0))
		ptmon_switch_user_root_fail_closed(root_pa, asid, 0, 0,
						   ret.rc);
}

static void ptmon_sctlr_clear_set(u64 clear, u64 set)
{
	u64 old = read_sysreg(sctlr_el1);
	u64 val = (old & ~clear) | set;

	if (val == old)
		return;

	apple_gl2_ptmon_call(GL2_PT_OP_SET_SCTLR, val, 0, 0, 0, 0);
}

static void ptmon_tcr_clear_set(u64 clear, u64 set)
{
	u64 old = read_sysreg(tcr_el1);
	u64 val = (old & ~clear) | set;

	if (val == old)
		return;

	apple_gl2_ptmon_call(GL2_PT_OP_SET_TCR, val, 0, 0, 0, 0);
}

static void ptmon_tcr2_clear_set(u64 clear, u64 set)
{
	u64 old = read_sysreg_s(SYS_TCR2_EL1);
	u64 val = (old & ~clear) | set;

	if (val == old)
		return;

	pr_warn_once("TCR2_EL1 update (%#llx -> %#llx) has no GL2 monitor op\n",
		     old, val);
}

static void ptmon_mair_clear_set(u64 clear, u64 set)
{
	u64 old = read_sysreg(mair_el1);
	u64 val = (old & ~clear) | set;

	if (val == old)
		return;

	apple_gl2_ptmon_call(GL2_PT_OP_SET_MAIR, val, 0, 0, 0, 0);
}

static int ptmon_cpu_boot_prepare(unsigned int cpu,
				  const struct arm64_vmsa_cpu_init *init)
{
	struct apple_gl2_cpu_boot_ctx *ctx;
	struct gl2_pt_cpu_start_req *req;

	if (cpu >= GL2_PT_MAX_CPUS || (ptmon_max_cpus && cpu >= ptmon_max_cpus))
		return -ERANGE;

	ctx = &ptmon_boot_ctx[cpu];
	ctx->task = init->task;
	ctx->boot_mode = init->boot_mode;

	req = &ptmon_start_reqs[cpu];
	req->kernel_root_pa = init->ttbr1;
	req->tcr_el1 = init->tcr | TCR_EPD0_MASK;
	req->mair_el1 = init->mair;
	req->sctlr_el1 = init->sctlr;
	req->vbar_el1 = init->vbar;
	req->entry_va = (u64)apple_gl2_ptmon_secondary_entry;
	req->context_arg = (u64)ctx;
	req->flags = 0;

	dsb(ishst);
	WRITE_ONCE(ptmon_start_req_prepared[cpu], true);
	return 0;
}

static struct arm64_vmsa_ops apple_gl2_vmsa_ops __ro_after_init = {
	.caps = ARM64_VMSA_CAP_NO_USER_CNP |
		ARM64_VMSA_CAP_NO_DISABLE_ENIA |
		ARM64_VMSA_CAP_NO_KEXEC |
		ARM64_VMSA_CAP_NO_EFI_RUNTIME,
	.switch_user_root		= ptmon_switch_user_root,
	.switch_user_root_tcr		= ptmon_switch_user_root_tcr,
	.set_reserved_ttbr0_nosync	= ptmon_set_reserved_ttbr0_nosync,
	.install_ttbr0			= ptmon_install_ttbr0,
	.sctlr_clear_set		= ptmon_sctlr_clear_set,
	.tcr_clear_set			= ptmon_tcr_clear_set,
	.tcr2_clear_set			= ptmon_tcr2_clear_set,
	.mair_clear_set			= ptmon_mair_clear_set,
	.cpu_boot_prepare		= ptmon_cpu_boot_prepare,
};

/* --- cpu_operations for DT enable-method = "aurora,gl2-ptmon" --- */

static int ptmon_cpu_ops_init(unsigned int cpu)
{
	if (cpu >= GL2_PT_MAX_CPUS)
		return -ERANGE;
	return 0;
}

static int ptmon_cpu_ops_prepare(unsigned int cpu)
{
	/*
	 * Secondary CPUs stay parked in the bootloader's monitor reset wait
	 * loop until boot_secondary() submits GL2_PT_OP_SET_CPU_START.
	 */
	return 0;
}

static int ptmon_cpu_ops_boot(unsigned int cpu)
{
	struct apple_gl2_ret ret;

	if (!apple_gl2_ptmon_active()) {
		pr_err("CPU%u: GL2 monitor is not active; cannot start secondary\n",
		       cpu);
		return -ENODEV;
	}
	if (cpu >= GL2_PT_MAX_CPUS || !READ_ONCE(ptmon_start_req_prepared[cpu]))
		return -EINVAL;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_CPU_START, cpu,
				   __pa_symbol(&ptmon_start_reqs[cpu]),
				   0, 0, 0);
	return (int)ret.rc;
}

static void ptmon_cpu_ops_postboot(void)
{
	struct apple_gl2_ret ping = apple_gl2_call(GL2_FTPM_OP_PING,
						   0, 0, 0, 0, 0);

	if (ping.rc != GL2_FTPM_PING_MAGIC)
		pr_err("CPU%u: armed secondary GL2 ping failed (%#llx)\n",
		       smp_processor_id(), ping.rc);
}

const struct cpu_operations apple_gl2_ptmon_cpu_ops = {
	.name		= "aurora,gl2-ptmon",
	.cpu_init	= ptmon_cpu_ops_init,
	.cpu_prepare	= ptmon_cpu_ops_prepare,
	.cpu_boot	= ptmon_cpu_ops_boot,
	.cpu_postboot	= ptmon_cpu_ops_postboot,
};

/* --- Discovery, layout hand-over, and boot-CPU arming --- */

static u32 __init tsz_to_16k_root_level(u32 tsz)
{
	if (tsz <= 16)
		return 0;
	if (tsz <= 27)
		return 1;
	if (tsz <= 38)
		return 2;
	return 3;
}

static int __init ptmon_get_cap(u64 cap_id, u64 *val_out)
{
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS, cap_id, 0, 0, 0, 0);
	if (ret.rc != 0)
		return (int)ret.rc;
	*val_out = ret.val;
	return 0;
}

static int __init ptmon_find_monitor_region(struct resource *res)
{
	struct device_node *np, *mem_np;
	int idx, rc;

	np = of_find_compatible_node(NULL, NULL, "aurora,gl2-ptmon-v1");
	if (!np)
		return -ENODEV;
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}

	idx = of_property_match_string(np, "memory-region-names", "monitor");
	if (idx < 0)
		idx = 0;

	mem_np = of_parse_phandle(np, "memory-region", idx);
	of_node_put(np);
	if (!mem_np)
		return -EINVAL;

	rc = of_address_to_resource(mem_np, 0, res);
	of_node_put(mem_np);
	if (rc)
		return rc;

	if (!IS_ALIGNED(res->start, GL2_FTPM_PAGE_SIZE) ||
	    resource_size(res) != GL2_FTPM_TOTAL_SIZE)
		return -EINVAL;

	return 0;
}

static int __init apple_gl2_ptmon_early_init(void)
{
	struct apple_gl2_ret ret;
	struct resource mon_res;
	unsigned long va_base;
	u64 mode = GL2_PT_MODE_OFF;
	u64 diag_off = 0, diag_size = 0;
	u64 tcr, layout_flags;
	u32 user_lvl, kern_lvl;
	int rc;

	if (!ptmon_param_enabled) {
		pr_info("disabled via apple_gl2_ptmon=off; leaving boot CPU unarmed and kernel unmediated\n");
		return 0;
	}

	if (!is_kernel_in_hyp_mode() || !apple_sprr_active)
		return 0;

	rc = ptmon_find_monitor_region(&mon_res);
	if (rc)
		return 0;

	rc = apple_gl2_map_carveout(mon_res.start, &va_base);
	if (rc) {
		pr_err("failed to map GL2 monitor carveout at %pa (%d)\n",
		       &mon_res.start, rc);
		return 0;
	}

	/*
	 * Install boot-CPU GL2 vectors/stack and lock SPRR_CONFIG_EL1
	 * (EN | LOCK_CONFIG | LOCK_USER_PERM | LOCK_KERNEL_PERM).
	 */
	rc = apple_gl2_setup_boot_cpu(2);
	if (rc) {
		pr_err("boot-CPU GL2 setup failed (%d)\n", rc);
		return 0;
	}

	ret = apple_gl2_ptmon_call(GL2_PT_OP_VERSION, 0, 0, 0, 0, 0);
	if (ret.rc < 0) {
		pr_info("GL2 monitor version probe returned %lld; staying inactive\n",
			ret.rc);
		return 0;
	}

	ptmon_abi_version = (u32)ret.rc;
	ptmon_features = ret.val;

	if (ptmon_abi_version < GL2_PT_ABI_MIN_VERSION ||
	    !(ptmon_features & GL2_PT_FEAT_READY)) {
		pr_info("GL2 monitor ABI %u.%u features=%#llx not ready for regs mode\n",
			ptmon_abi_version >> 16, ptmon_abi_version & 0xffff,
			ptmon_features);
		return 0;
	}

	rc = ptmon_get_cap(GL2_PT_CAP_MODE, &mode);
	if (rc || mode == GL2_PT_MODE_OFF) {
		pr_info("GL2 monitor mode is OFF; leaving kernel unmediated\n");
		return 0;
	}

	ptmon_mode = (u32)mode;
	if (ptmon_mode != GL2_PT_MODE_REGS) {
		pr_warn("GL2 monitor reports mode=%u (expected REGS=%u); refusing to activate register-only backend\n",
			ptmon_mode, GL2_PT_MODE_REGS);
		return 0;
	}

	if (!(ptmon_features & GL2_PT_FEAT_REGS_MODE)) {
		pr_warn("GL2 monitor mode=REGS without GL2_PT_FEAT_REGS_MODE; staying inactive\n");
		return 0;
	}

	rc = ptmon_get_cap(GL2_PT_CAP_MON_ASID, &ptmon_mon_asid);
	if (rc || ptmon_mon_asid > GL2_PT_SWITCH_ASID_MASK) {
		pr_err("invalid monitor reserved ASID (rc=%d, val=%#llx); staying inactive\n",
		       rc, ptmon_mon_asid);
		return 0;
	}
	ptmon_get_cap(GL2_PT_CAP_MAX_CPUS, &ptmon_max_cpus);
	ptmon_get_cap(GL2_PT_CAP_TCR_MUTABLE_MASK, &ptmon_tcr_mutable_mask);
	ptmon_get_cap(GL2_PT_CAP_SCTLR_MUTABLE_MASK, &ptmon_sctlr_mutable_mask);

	if ((ptmon_features & GL2_PT_FEAT_DIAG) &&
	    !ptmon_get_cap(GL2_PT_CAP_DIAG_RO_OFF, &diag_off) &&
	    !ptmon_get_cap(GL2_PT_CAP_DIAG_RO_SIZE, &diag_size) &&
	    diag_size >= sizeof(struct gl2_pt_diag_view) &&
	    diag_off <= GL2_FTPM_RO_SIZE &&
	    diag_size <= GL2_FTPM_RO_SIZE - diag_off) {
		const struct gl2_pt_diag_view *dv =
			(const struct gl2_pt_diag_view *)(va_base + GL2_FTPM_RO_OFF + diag_off);

		if (dv->magic == GL2_PT_DIAG_MAGIC)
			ptmon_diag_view = dv;
	}

	tcr = read_sysreg(tcr_el1);
	user_lvl = tsz_to_16k_root_level((u32)(tcr & TCR_T0SZ_MASK));
	kern_lvl = tsz_to_16k_root_level((u32)((tcr & TCR_T1SZ_MASK) >> TCR_EL1_T1SZ_SHIFT));
	layout_flags = ((u64)user_lvl << GL2_PT_LAYOUT_USER_LVL_SHIFT) |
		       ((u64)kern_lvl << GL2_PT_LAYOUT_KERN_LVL_SHIFT);
	if (tcr & TCR_A1)
		layout_flags |= GL2_PT_LAYOUT_ASID_IN_TTBR1;

	/* In REGS mode SET_LAYOUT activates the monitor without ADOPT. */
	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_LAYOUT, layout_flags, 0, 0, 0, 0);
	if (ret.rc != 0) {
		pr_err("SET_LAYOUT(%#llx) failed: %lld; staying inactive\n",
		       layout_flags, ret.rc);
		return 0;
	}

	/*
	 * Arm boot CPU (locks GXF_CONFIG_EL1 bit 3 and captures host register
	 * baseline). Must use apple_gl2_call_arm_cpu() so GXF_CONFIG_EL1 is
	 * not written after gexit.
	 */
	ret = apple_gl2_call_arm_cpu(GL2_PT_OP_ARM_CPU, 0);
	raw_cpu_inc(ptmon_kstats.op_counts[GL2_PT_OP_ARM_CPU - GL2_PT_OP_BASE]);
	raw_cpu_inc(ptmon_kstats.total_calls);
	if (ret.rc != 0) {
		raw_cpu_inc(ptmon_kstats.op_errors[GL2_PT_OP_ARM_CPU - GL2_PT_OP_BASE]);
		raw_cpu_inc(ptmon_kstats.total_errors);
		ptmon_record_refusal(GL2_PT_OP_ARM_CPU, ret.rc, 0, 0);
		pr_err("ARM_CPU(0) failed: %lld; monitor left unarmed\n", ret.rc);
		return 0;
	}

	apple_gl2_vmsa_ops.reserved_asid = (u16)ptmon_mon_asid;
	rc = arm64_vmsa_ops_register(&apple_gl2_vmsa_ops);
	if (rc)
		panic("apple_gl2_ptmon: boot CPU armed but arm64_vmsa_ops_register failed (%d)",
		      rc);

	static_branch_enable(&apple_gl2_ptmon_enabled);

	pr_warn("active in REGS bring-up mode (ABI %u.%u, features=%#llx, mon_asid=%#llx): register mediation active, no security isolation against a hostile kernel\n",
		ptmon_abi_version >> 16, ptmon_abi_version & 0xffff,
		ptmon_features, ptmon_mon_asid);
	return 0;
}
early_initcall(apple_gl2_ptmon_early_init);
