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

#include <clocksource/arm_arch_timer.h>
#include <linux/apple-sep-fv.h>
#include <linux/apple_gl2_dma.h>
#include <linux/apple_gl2_ftpm.h>
#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/console.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/jump_label.h>
#include <linux/kdebug.h>
#include <linux/kprobes.h>
#include <linux/kstrtox.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/mmu_context.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/percpu.h>
#include <linux/printk.h>
#include <linux/ratelimit.h>
#include <linux/reboot.h>
#include <linux/sched/debug.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/syscalls.h>
#include <linux/text-patching.h>
#include <linux/workqueue.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/apple_sprr.h>
#include <asm/arch_timer.h>
#include <asm/cacheflush.h>
#include <asm/cpu_ops.h>
#include <asm/cpufeature.h>
#include <asm/daifflags.h>
#include <asm/esr.h>
#include <asm/pgtable-hwdef.h>
#include <asm/sections.h>
#include <asm/smp_plat.h>
#include <asm/sysreg.h>
#include <asm/virt.h>
#include <asm/vmsa_ops.h>

DEFINE_STATIC_KEY_FALSE(apple_gl2_ptmon_enabled);

static u32 ptmon_abi_version __ro_after_init;
static u32 ptmon_mode __ro_after_init;
static u64 ptmon_features __ro_after_init;
static u64 ptmon_mon_asid __ro_after_init;
static u64 ptmon_max_cpus __ro_after_init;
static u64 ptmon_hw_root_flags __ro_after_init;
static u64 ptmon_hib_snap_max_pages __ro_after_init;
static u64 ptmon_ftpm_nv_seq_boot __ro_after_init;
static u64 ptmon_sep_rev_floor_boot __ro_after_init;
static u64 ptmon_tcr_mutable_mask __ro_after_init;
static u64 ptmon_tcr_set_only_mask __ro_after_init;
static u64 ptmon_tcr_clr_only_mask __ro_after_init;
static u64 ptmon_sctlr_mutable_mask __ro_after_init;
static u64 ptmon_sctlr_set_only_mask __ro_after_init;
static u64 ptmon_sctlr_clr_only_mask __ro_after_init;
static const struct gl2_pt_diag_view *ptmon_diag_view __ro_after_init;
static u64 ptmon_diag_size __ro_after_init;
static const struct gl2_pt_crash_record *ptmon_crash_rec __ro_after_init;
static const struct gl2_pt_dma_inv_view *ptmon_dma_inv __ro_after_init;
static u32 ptmon_dma_inv_bad_ver __ro_after_init;
static const struct gl2_pt_dma_leaf_view *ptmon_dma_leaf __ro_after_init;
static phys_addr_t ptmon_reserved_4k_pg_dir_pa __ro_after_init;
static phys_addr_t ptmon_reserved_64k_pg_dir_pa __ro_after_init;

struct ptmon_phys_range {
	phys_addr_t start;
	u64 size;
};

#define PTMON_MAX_DEVMEM_DENY_RANGES	4U
static struct ptmon_phys_range ptmon_devmem_deny[PTMON_MAX_DEVMEM_DENY_RANGES] __ro_after_init;
static unsigned int ptmon_devmem_deny_nr __ro_after_init;
static struct ptmon_phys_range ptmon_devmem_ram __ro_after_init;

static void __init ptmon_add_devmem_deny_range(phys_addr_t start, u64 size)
{
	phys_addr_t first = ALIGN_DOWN(start, PAGE_SIZE);

	if (!size || ptmon_devmem_deny_nr >= PTMON_MAX_DEVMEM_DENY_RANGES)
		return;
	/* Whole pages: the callers test one address per page. */
	ptmon_devmem_deny[ptmon_devmem_deny_nr].start = first;
	ptmon_devmem_deny[ptmon_devmem_deny_nr].size =
		PAGE_ALIGN(start + size) - first;
	ptmon_devmem_deny_nr++;
}

static inline u64 ptmon_expected_gxf_mask(void)
{
	if (ptmon_features & GL2_PT_FEAT_GXF_STICKY_LOCK)
		return APPLE_GXF_ARMED_STICKY;
	return APPLE_GXF_ARMED_V1_18;
}

static inline bool ptmon_gxf_config_valid(u64 gxf_cfg)
{
	u64 req = ptmon_expected_gxf_mask();

	return (gxf_cfg & req) == req;
}

/* False for every address while the RAM range is unknown. */
static bool ptmon_pa_is_ram(phys_addr_t pa)
{
	return pa >= ptmon_devmem_ram.start &&
	       (u64)(pa - ptmon_devmem_ram.start) < ptmon_devmem_ram.size;
}

/*
 * Whether user space may map @pa at all. The monitor refuses any EL0-reachable
 * mapping of its own memory and of a range it protects (IOMMU and
 * storage-controller registers, GPU page-table regions, sealed CPU
 * reset-vector registers), and a refused page-table write panics.
 */
bool apple_gl2_ptmon_user_pfn_allowed(phys_addr_t pa)
{
	unsigned int i;

	for (i = 0; i < ptmon_devmem_deny_nr; i++) {
		phys_addr_t start = ptmon_devmem_deny[i].start;
		u64 size = ptmon_devmem_deny[i].size;

		if (pa >= start && (u64)(pa - start) < size)
			return false;
	}
	/*
	 * Protected register ranges lie outside RAM, so a RAM page only needs
	 * the GPU page-table regions checked. This keeps the common case, a
	 * driver inserting its own RAM pages on a fault, to a few compares.
	 */
	return !apple_gl2_dma_page_is_protected(pa & PAGE_MASK,
						ptmon_pa_is_ram(pa));
}

/* /dev/mem additionally never maps RAM the monitor tracks. */
bool apple_gl2_ptmon_devmem_allowed(phys_addr_t pa)
{
	if (ptmon_pa_is_ram(pa))
		return false;
	return apple_gl2_ptmon_user_pfn_allowed(pa);
}

struct apple_gl2_ptmon_cpu_vmsa {
	u64 expected_ttbr0;
	u64 expected_tcr;
	bool valid;
};

static DEFINE_PER_CPU(struct apple_gl2_ptmon_kstats, ptmon_kstats);
static DEFINE_PER_CPU(struct apple_gl2_ptmon_cpu_vmsa, ptmon_cpu_vmsa);
static DEFINE_RAW_SPINLOCK(ptmon_refusal_lock);
static struct apple_gl2_ptmon_refusal ptmon_last_refusal;
static struct apple_gl2_ptmon_trace ptmon_trace;
static atomic_t ptmon_trap_panicking = ATOMIC_INIT(0);
static atomic64_t ptmon_last_efault_crash_seq = ATOMIC64_INIT(0);
static bool ptmon_param_enabled __initdata = true;

static int __init apple_gl2_ptmon_param(char *str)
{
	if (!str)
		return -EINVAL;
	return kstrtobool(str, &ptmon_param_enabled);
}
early_param("apple_gl2_ptmon", apple_gl2_ptmon_param);

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
enum ptmon_debug_stop {
	PTMON_STOP_NONE = 0,
	PTMON_STOP_PROBE,
	PTMON_STOP_VERSION,
	PTMON_STOP_LAYOUT,
	PTMON_STOP_ADOPT,
	PTMON_STOP_ARM,
	PTMON_STOP_PRE_INIT,
};

enum ptmon_debug_arm_mode {
	PTMON_ARM_EARLY = 0,
	PTMON_ARM_LATE_INIT,
	PTMON_ARM_LATE,
};

enum ptmon_debug_adopt_mode {
	PTMON_ADOPT_EARLY = 0,
	PTMON_ADOPT_LATE,
};

enum ptmon_debug_on_refuse {
	PTMON_ON_REFUSE_PANIC = 0,
	PTMON_ON_REFUSE_CONTINUE,
};

static enum ptmon_debug_stop ptmon_stop_stage __ro_after_init = PTMON_STOP_NONE;
static enum ptmon_debug_arm_mode ptmon_arm_mode __ro_after_init = PTMON_ARM_EARLY;
static enum ptmon_debug_adopt_mode ptmon_adopt_mode __ro_after_init = PTMON_ADOPT_EARLY;
static enum ptmon_debug_on_refuse ptmon_on_refuse __ro_after_init = PTMON_ON_REFUSE_PANIC;
static int ptmon_max_secondaries __ro_after_init = -1;
static bool ptmon_late_ready __ro_after_init;
static bool ptmon_late_adopt_pending;
static atomic64_t ptmon_ttbr0_mismatches = ATOMIC64_INIT(0);
static atomic64_t ptmon_tcr_mismatches = ATOMIC64_INIT(0);
static DEFINE_MUTEX(ptmon_late_arm_lock);

static int __init ptmon_stop_param(char *str)
{
	if (!str)
		return -EINVAL;
	if (!strcmp(str, "none"))
		ptmon_stop_stage = PTMON_STOP_NONE;
	else if (!strcmp(str, "probe"))
		ptmon_stop_stage = PTMON_STOP_PROBE;
	else if (!strcmp(str, "version"))
		ptmon_stop_stage = PTMON_STOP_VERSION;
	else if (!strcmp(str, "layout"))
		ptmon_stop_stage = PTMON_STOP_LAYOUT;
	else if (!strcmp(str, "adopt"))
		ptmon_stop_stage = PTMON_STOP_ADOPT;
	else if (!strcmp(str, "arm"))
		ptmon_stop_stage = PTMON_STOP_ARM;
	else if (!strcmp(str, "pre_init"))
		ptmon_stop_stage = PTMON_STOP_PRE_INIT;
	else
		return -EINVAL;
	return 0;
}
early_param("apple_gl2_ptmon.stop", ptmon_stop_param);

static int __init ptmon_arm_param(char *str)
{
	if (!str)
		return -EINVAL;
	if (!strcmp(str, "early"))
		ptmon_arm_mode = PTMON_ARM_EARLY;
	else if (!strcmp(str, "late_init"))
		ptmon_arm_mode = PTMON_ARM_LATE_INIT;
	else if (!strcmp(str, "late"))
		ptmon_arm_mode = PTMON_ARM_LATE;
	else
		return -EINVAL;
	return 0;
}
early_param("apple_gl2_ptmon.arm", ptmon_arm_param);

static int __init ptmon_adopt_param(char *str)
{
	if (!str)
		return -EINVAL;
	if (!strcmp(str, "early"))
		ptmon_adopt_mode = PTMON_ADOPT_EARLY;
	else if (!strcmp(str, "late"))
		ptmon_adopt_mode = PTMON_ADOPT_LATE;
	else
		return -EINVAL;
	return 0;
}
early_param("apple_gl2_ptmon.adopt", ptmon_adopt_param);

static int __init ptmon_on_refuse_param(char *str)
{
	if (!str)
		return -EINVAL;
	if (!strcmp(str, "panic"))
		ptmon_on_refuse = PTMON_ON_REFUSE_PANIC;
	else if (!strcmp(str, "continue"))
		ptmon_on_refuse = PTMON_ON_REFUSE_CONTINUE;
	else
		return -EINVAL;
	return 0;
}
early_param("apple_gl2_ptmon.on_refuse", ptmon_on_refuse_param);

static int __init ptmon_max_secondaries_param(char *str)
{
	unsigned int val;

	if (!str || kstrtouint(str, 0, &val) || val > GL2_PT_MAX_CPUS)
		return -EINVAL;
	ptmon_max_secondaries = (int)val;
	return 0;
}
early_param("apple_gl2_ptmon.max_secondaries", ptmon_max_secondaries_param);

int apple_gl2_ptmon_max_secondaries(void)
{
	return ptmon_max_secondaries;
}

const char *apple_gl2_ptmon_stop_stage_name(void)
{
	switch (ptmon_stop_stage) {
	case PTMON_STOP_NONE:
		return "none";
	case PTMON_STOP_PROBE:
		return "probe";
	case PTMON_STOP_VERSION:
		return "version";
	case PTMON_STOP_LAYOUT:
		return "layout";
	case PTMON_STOP_ADOPT:
		return "adopt";
	case PTMON_STOP_ARM:
		return "arm";
	case PTMON_STOP_PRE_INIT:
		return "pre_init";
	default:
		return "unknown";
	}
}

const char *apple_gl2_ptmon_arm_mode_name(void)
{
	switch (ptmon_arm_mode) {
	case PTMON_ARM_EARLY:
		return "early";
	case PTMON_ARM_LATE_INIT:
		return "late_init";
	case PTMON_ARM_LATE:
		return "late";
	default:
		return "unknown";
	}
}

const char *apple_gl2_ptmon_adopt_mode_name(void)
{
	switch (ptmon_adopt_mode) {
	case PTMON_ADOPT_EARLY:
		return "early";
	case PTMON_ADOPT_LATE:
		return "late";
	default:
		return "unknown";
	}
}

const char *apple_gl2_ptmon_on_refuse_name(void)
{
	switch (ptmon_on_refuse) {
	case PTMON_ON_REFUSE_PANIC:
		return "panic";
	case PTMON_ON_REFUSE_CONTINUE:
		return "continue";
	default:
		return "unknown";
	}
}

bool apple_gl2_ptmon_on_refuse_continue(void)
{
	return ptmon_on_refuse == PTMON_ON_REFUSE_CONTINUE;
}

bool apple_gl2_ptmon_stop_is_adopt(void)
{
	return ptmon_stop_stage == PTMON_STOP_ADOPT;
}

u64 apple_gl2_ptmon_ttbr0_mismatches(void)
{
	return (u64)atomic64_read(&ptmon_ttbr0_mismatches);
}

u64 apple_gl2_ptmon_tcr_mismatches(void)
{
	return (u64)atomic64_read(&ptmon_tcr_mismatches);
}
#endif /* CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG */

struct apple_gl2_cpu_boot_ctx {
	u64 task;
	u64 boot_mode;
};

static struct apple_gl2_cpu_boot_ctx ptmon_boot_ctx[GL2_PT_MAX_CPUS] __aligned(64);
static struct gl2_pt_cpu_start_req ptmon_start_reqs[GL2_PT_MAX_CPUS] __aligned(64);
static bool ptmon_start_req_prepared[GL2_PT_MAX_CPUS];
/*
 * One-way SCTLR_EL1 bits each CPU has cleared. The monitor latches them per
 * CPU and refuses a start request that sets one again, but a start request
 * is built from the registers of the CPU doing the bring-up, which may not
 * have cleared the same bits (UCT is cleared only on a CPU whose cache type
 * differs from the system-wide value).
 */
static u64 ptmon_sctlr_cleared[GL2_PT_MAX_CPUS];
static struct apple_gl2_ptmon_sleep_stats ptmon_sleep_stats[GL2_PT_MAX_CPUS];

#ifdef CONFIG_HOTPLUG_CPU
static const struct spin_table_power_ops *ptmon_power_ops __read_mostly;
static struct cpumask ptmon_cpus_parked;
static struct cpumask ptmon_cpus_hib_parked;
static struct cpumask ptmon_cpus_held;
static struct cpumask ptmon_cpus_unpark;
static struct cpumask ptmon_cpus_off;
static struct cpumask ptmon_cpus_early;
static int ptmon_hold_error[GL2_PT_MAX_CPUS];
static u32 ptmon_hold_generation, ptmon_held_generation[GL2_PT_MAX_CPUS];
static bool ptmon_hold_requested;
static bool ptmon_stop_requested;
static bool ptmon_stop_released;
static bool ptmon_hib_park_requested;
#define PTMON_WAIT_US	100000

static inline u64 ptmon_us_to_ticks(u32 us)
{
	u64 freq = arch_timer_get_cntfrq();

	return freq ? DIV_ROUND_UP_ULL((u64)us * freq, USEC_PER_SEC) : us;
}

static inline void ptmon_wait_event(void)
{
	if (arch_timer_evtstrm_available())
		wfe();
	else
		udelay(1);
}
#endif

static int ptmon_cpu_suspend_enter(unsigned long flags);

asmlinkage void apple_gl2_ptmon_secondary_entry(struct apple_gl2_cpu_boot_ctx *ctx);
asmlinkage void apple_gl2_ptmon_panic_entry(const struct gl2_pt_crash_record *crash,
					    u64 panic_arg);
asmlinkage void __noreturn
apple_gl2_ptmon_panic_handler(const struct gl2_pt_crash_record *crash,
			      u64 panic_arg);

#define PTMON_PANIC_ARG_MAGIC	0x50544d4eULL /* "PTMN" */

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
	[0x1E] = "SET_PANIC_ENTRY",
	[0x1F] = "PATCH_EXEC",
};

const char *apple_gl2_ptmon_op_name(u32 slot)
{
	if (slot < ARRAY_SIZE(ptmon_op_names) && ptmon_op_names[slot])
		return ptmon_op_names[slot];
	switch (GL2_PT_OP_BASE + slot) {
	case GL2_PT_OP_DART_REGISTER_MMIO:
		return "DART_REGISTER_MMIO";
	case GL2_PT_OP_DART_WRITE_MMIO32:
		return "DART_WRITE_MMIO32";
	case GL2_PT_OP_DART_WRITE_ENTRY:
		return "DART_WRITE_ENTRY";
	case GL2_PT_OP_DART_CMPXCHG_ENTRY:
		return "DART_CMPXCHG_ENTRY";
	case GL2_PT_OP_DART_WRITE_RANGE:
		return "DART_WRITE_RANGE";
	case GL2_PT_OP_SART_REGISTER_MMIO:
		return "SART_REGISTER_MMIO";
	case GL2_PT_OP_SART_WRITE_MMIO32:
		return "SART_WRITE_MMIO32";
	case GL2_PT_OP_DMA_CHECK_PA:
		return "DMA_CHECK_PA";
	case GL2_PT_OP_GPU_UAT_REGISTER:
		return "GPU_UAT_REGISTER";
	case GL2_PT_OP_GPU_UAT_SET_TTB:
		return "GPU_UAT_SET_TTB";
	case GL2_PT_OP_GPU_UAT_WRITE_ENTRY:
		return "GPU_UAT_WRITE_ENTRY";
	case GL2_PT_OP_GPU_UAT_WRITE_RANGE:
		return "GPU_UAT_WRITE_RANGE";
	case GL2_PT_OP_GPU_UAT_TLBI:
		return "GPU_UAT_TLBI";
	case GL2_PT_OP_NVMMU_REGISTER_MMIO:
		return "NVMMU_REGISTER_MMIO";
	case GL2_PT_OP_NVMMU_CONFIG_QUEUE:
		return "NVMMU_CONFIG_QUEUE";
	case GL2_PT_OP_NVMMU_SET_TCB:
		return "NVMMU_SET_TCB";
	case GL2_PT_OP_NVMMU_INVAL_TCB:
		return "NVMMU_INVAL_TCB";
	case GL2_PT_OP_NVMMU_RESET_CTRL:
		return "NVMMU_RESET_CTRL";
	case GL2_PT_OP_SET_GUEST_VBAR:
		return "SET_GUEST_VBAR";
	case GL2_PT_OP_PRE_ADOPT_WRITE:
		return "PRE_ADOPT_WRITE";
	case GL2_PT_OP_HIBERNATE_BEGIN:
		return "HIBERNATE_BEGIN";
	case GL2_PT_OP_HIBERNATE_HASH:
		return "HIBERNATE_HASH";
	case GL2_PT_OP_HIBERNATE_FINALIZE:
		return "HIBERNATE_FINALIZE";
	case GL2_PT_OP_HIBERNATE_RESTORE:
		return "HIBERNATE_RESTORE";
	case GL2_PT_OP_HIBERNATE_PARK:
		return "HIBERNATE_PARK";
	case GL2_PT_OP_SEP_MBOX_SEND:
		return "SEP_MBOX_SEND";
	case GL2_PT_OP_SEP_MBOX_RECV:
		return "SEP_MBOX_RECV";
	default:
		return NULL;
	}
}

static const char *const ptmon_vbar_slot_names[16] = {
	[0x0] = "VBAR_EL2t_sync",
	[0x1] = "VBAR_EL2t_irq",
	[0x2] = "VBAR_EL2t_fiq",
	[0x3] = "VBAR_EL2t_serr",
	[0x4] = "VBAR_EL2h_sync",
	[0x5] = "VBAR_EL2h_irq",
	[0x6] = "VBAR_EL2h_fiq",
	[0x7] = "VBAR_EL2h_serr",
	[0x8] = "VBAR_EL0_64_sync",
	[0x9] = "VBAR_EL0_64_irq",
	[0xa] = "VBAR_EL0_64_fiq",
	[0xb] = "VBAR_EL0_64_serr",
	[0xc] = "VBAR_EL0_32_sync",
	[0xd] = "VBAR_EL0_32_irq",
	[0xe] = "VBAR_EL0_32_fiq",
	[0xf] = "VBAR_EL0_32_serr",
};

const char *apple_gl2_ptmon_vec_name(u32 vector_slot)
{
	if (vector_slot < ARRAY_SIZE(ptmon_vbar_slot_names))
		return ptmon_vbar_slot_names[vector_slot];
	if (vector_slot == GL2_PT_VEC_GXF_ABORT)
		return "GXF_ABORT_EL1";
	if (vector_slot == GL2_PT_VEC_RESET_FAIL)
		return "RESET_FAIL";
	return "unknown";
}

const char *apple_gl2_ptmon_abort_name(u32 check_failed)
{
	switch (check_failed) {
	case GL2_PT_ABORT_OK_EFAULT:
		return "OK_EFAULT";
	case GL2_PT_ABORT_SP_BELOW:
		return "SP_BELOW";
	case GL2_PT_ABORT_SP_ABOVE:
		return "SP_ABOVE";
	case GL2_PT_ABORT_NO_LIVE_FRAME:
		return "NO_LIVE_FRAME";
	case GL2_PT_ABORT_RESET_FAIL:
		return "RESET_FAIL";
	case GL2_PT_ABORT_RESET_BAD_MPIDR:
		return "RESET_BAD_MPIDR";
	case GL2_PT_ABORT_RESET_BAD_STATE:
		return "RESET_BAD_STATE";
	case GL2_PT_ABORT_RESET_EXC:
		return "RESET_EXC";
	default:
		return "unknown";
	}
}

const char *apple_gl2_ptmon_adopt_reason_name(u32 reason)
{
	switch (reason) {
	case GL2_PT_ADOPT_REASON_NONE:
		return "none";
	case GL2_PT_ADOPT_REASON_PRECOND:
		return "precond";
	case GL2_PT_ADOPT_REASON_MONITOR_WIN:
		return "monitor_win";
	case GL2_PT_ADOPT_REASON_TABLE_ATTR:
		return "table_attr";
	case GL2_PT_ADOPT_REASON_TABLE_CLAIM:
		return "table_claim";
	case GL2_PT_ADOPT_REASON_LEAF_GEOM:
		return "leaf_geom";
	case GL2_PT_ADOPT_REASON_LEAF_WX:
		return "leaf_wx";
	case GL2_PT_ADOPT_REASON_LEAF_FRAME:
		return "leaf_frame";
	case GL2_PT_ADOPT_REASON_FORBID_INSN:
		return "forbid_insn";
	case GL2_PT_ADOPT_REASON_DMA:
		return "dma";
	default:
		return "unknown";
	}
}

const char *apple_gl2_ptmon_reset_st_name(u32 status_byte)
{
	switch (status_byte & ~GL2_PT_RESET_ST_FAILED) {
	case GL2_PT_RESET_ST_NONE:
		return "NONE";
	case GL2_PT_RESET_ST_WAITING:
		return "WAITING";
	case GL2_PT_RESET_ST_PREP_MMU:
		return "PREP_MMU";
	case GL2_PT_RESET_ST_TRAMPOLINE:
		return "TRAMPOLINE";
	case GL2_PT_RESET_ST_IN_GL2:
		return "IN_GL2";
	case GL2_PT_RESET_ST_ARMED:
		return "ARMED";
	default:
		return "unknown";
	}
}

static const char *const ptmon_stage_names[] = {
	[APPLE_GL2_PTMON_STAGE_NONE]	= "none",
	[APPLE_GL2_PTMON_STAGE_PROBE]	= "probe",
	[APPLE_GL2_PTMON_STAGE_SETUP]	= "setup",
	[APPLE_GL2_PTMON_STAGE_VERSION]	= "version",
	[APPLE_GL2_PTMON_STAGE_CAPS]	= "caps",
	[APPLE_GL2_PTMON_STAGE_LAYOUT]	= "layout",
	[APPLE_GL2_PTMON_STAGE_ADOPT]	= "adopt",
	[APPLE_GL2_PTMON_STAGE_ARM]	= "arm",
	[APPLE_GL2_PTMON_STAGE_ACTIVE]	= "active",
};

static const char *const ptmon_step_names[PTMON_STEP_COUNT] = {
	[PTMON_STEP_MAP]		= "map_carveout",
	[PTMON_STEP_SETUP_CPU]		= "setup_boot_cpu",
	[PTMON_STEP_VERSION]		= "VERSION",
	[PTMON_STEP_GET_CAPS]		= "GET_CAPS",
	[PTMON_STEP_SET_LAYOUT]		= "SET_LAYOUT",
	[PTMON_STEP_ADOPT]		= "ADOPT",
	[PTMON_STEP_SET_PANIC_ENTRY]	= "SET_PANIC_ENTRY",
	[PTMON_STEP_ARM_CPU]		= "ARM_CPU",
	[PTMON_STEP_REGISTER]		= "vmsa_register",
};

const struct apple_gl2_ptmon_trace *apple_gl2_ptmon_get_trace(void)
{
	return &ptmon_trace;
}

const char *apple_gl2_ptmon_stage_name(enum apple_gl2_ptmon_stage stage)
{
	if (stage < ARRAY_SIZE(ptmon_stage_names) && ptmon_stage_names[stage])
		return ptmon_stage_names[stage];
	return "unknown";
}

const char *apple_gl2_ptmon_step_name(enum apple_gl2_ptmon_step_id step)
{
	if (step < ARRAY_SIZE(ptmon_step_names) && ptmon_step_names[step])
		return ptmon_step_names[step];
	return "unknown";
}

static void ptmon_record_step(enum apple_gl2_ptmon_step_id step, s64 rc,
			      u64 val, u64 start_ns)
{
	ptmon_trace.steps[step].done = true;
	ptmon_trace.steps[step].rc = rc;
	ptmon_trace.steps[step].val = val;
	ptmon_trace.steps[step].ns = ktime_get_ns() - start_ns;
}

static void ptmon_record_boot_refusal(const char *step, s64 rc, u64 detail,
				      bool query_mon)
{
	struct apple_gl2_ptmon_boot_refusal *br = &ptmon_trace.boot_refusal;

	br->valid = true;
	br->step = step;
	br->rc = rc;
	br->detail = detail;
	br->has_mon_err = false;
	br->has_adopt_diag = false;

	if (query_mon && ptmon_trace.reached >= APPLE_GL2_PTMON_STAGE_VERSION) {
		struct apple_gl2_ret code, op, a0, a1;

		code = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
				      GL2_PT_ERR_INFO_CODE, 0, 0, 0);
		op = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
				    GL2_PT_ERR_INFO_OP, 0, 0, 0);
		a0 = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
				    GL2_PT_ERR_INFO_ARG0, 0, 0, 0);
		a1 = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
				    GL2_PT_ERR_INFO_ARG1, 0, 0, 0);
		if (code.rc == 0) {
			br->has_mon_err = true;
			br->mon_err = (s64)code.val;
			br->mon_op = op.rc == 0 ? op.val : 0;
			br->mon_arg0 = a0.rc == 0 ? a0.val : 0;
			br->mon_arg1 = a1.rc == 0 ? a1.val : 0;
		}

		if (ptmon_abi_version >= GL2_PT_ABI_V1_12 &&
		    (ptmon_features & GL2_PT_FEAT_ADOPT_DIAG)) {
			struct apple_gl2_ret pa_r, va_r, rule_r, insn_r, pte_r;

			rule_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR,
						GL2_PT_CPU_SELF,
						GL2_PT_ERR_INFO_ADOPT_RULE,
						0, 0, 0);
			if (rule_r.rc == 0 && (rule_r.val >> 32)) {
				pa_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR,
						      GL2_PT_CPU_SELF,
						      GL2_PT_ERR_INFO_ADOPT_PA,
						      0, 0, 0);
				va_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR,
						      GL2_PT_CPU_SELF,
						      GL2_PT_ERR_INFO_ADOPT_VA,
						      0, 0, 0);
				insn_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR,
							GL2_PT_CPU_SELF,
							GL2_PT_ERR_INFO_ADOPT_INSN,
							0, 0, 0);
				pte_r = apple_gl2_call(GL2_PT_OP_GET_LAST_ERR,
						       GL2_PT_CPU_SELF,
						       GL2_PT_ERR_INFO_ADOPT_PTE,
						       0, 0, 0);
				br->has_adopt_diag = true;
				br->adopt_rule = (u32)(rule_r.val & 0xFFFFU);
				br->adopt_reason = (u32)((rule_r.val >> 16) & 0xFFU);
				br->adopt_level = (u32)((rule_r.val >> 24) & 0xFFU);
				br->adopt_pa = pa_r.rc == 0 ? pa_r.val : 0ULL;
				br->adopt_va = va_r.rc == 0 ? va_r.val : 0ULL;
				br->adopt_insn = insn_r.rc == 0 ? (u32)insn_r.val : 0U;
				br->adopt_pte = pte_r.rc == 0 ? pte_r.val : 0ULL;
			}
		}
	}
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

u64 apple_gl2_ptmon_hw_root_flags(void)
{
	return ptmon_hw_root_flags;
}

u64 apple_gl2_ptmon_hib_snap_max_pages(void)
{
	return ptmon_hib_snap_max_pages;
}

bool apple_gl2_ptmon_gxf_sticky_lock(void)
{
	if (!apple_gl2_ptmon_active() ||
	    !(ptmon_features & GL2_PT_FEAT_GXF_STICKY_LOCK))
		return false;

	return (read_sysreg_s(SYS_APPLE_GXF_CONFIG) &
		APPLE_GXF_ARMED_STICKY) == APPLE_GXF_ARMED_STICKY;
}

bool apple_gl2_ptmon_sep_mbox_mediated(void)
{
	const struct gl2_pt_dma_inv_view *iv = ptmon_dma_inv;
	u32 cnt, i;

	if (!apple_gl2_ptmon_active() ||
	    !(ptmon_features & GL2_PT_FEAT_SEP_MBOX))
		return false;
	if (!iv || READ_ONCE(iv->magic) != GL2_PT_DMA_INV_MAGIC ||
	    READ_ONCE(iv->version) != GL2_PT_DMA_INV_VERSION)
		return false;

	cnt = min_t(u32, READ_ONCE(iv->count), GL2_PT_DMA_INV_MAX_ENTRIES);
	for (i = 0; i < cnt; i++) {
		const struct gl2_pt_dma_inv_entry *e = &iv->entries[i];
		u16 st;

		if (READ_ONCE(e->kind) != GL2_DMA_INV_KIND_SEP_MBOX)
			continue;
		/* Pairs with release store updating state in GL2. */
		st = smp_load_acquire(&e->state);
		if (!(st & (GL2_DMA_INV_S_UNMEDIATED | GL2_DMA_INV_S_RO_ONLY)))
			return true;
	}
	return false;
}

u64 apple_gl2_ptmon_ftpm_nv_seq(void)
{
	struct apple_gl2_ret ret;

	if (apple_gl2_ptmon_active() &&
	    ((ptmon_features & GL2_PT_FEAT_FTPM_NV) ||
	     ptmon_abi_version >= GL2_PT_ABI_V1_19)) {
		ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS,
					   GL2_PT_CAP_FTPM_NV_SEQ,
					   0, 0, 0, 0);
		if (ret.rc == 0)
			return ret.val;
	}
	return ptmon_ftpm_nv_seq_boot;
}

u64 apple_gl2_ptmon_sep_rev_floor(void)
{
	struct apple_gl2_ret ret;

	if (apple_gl2_ptmon_active() &&
	    ((ptmon_features & GL2_PT_FEAT_FTPM_NV) ||
	     ptmon_abi_version >= GL2_PT_ABI_V1_19)) {
		ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS,
					   GL2_PT_CAP_SEP_REV_FLOOR,
					   0, 0, 0, 0);
		if (ret.rc == 0)
			return ret.val;
	}
	return ptmon_sep_rev_floor_boot;
}

u64 apple_gl2_ptmon_tcr_mutable_mask(void)
{
	return ptmon_tcr_mutable_mask;
}

u64 apple_gl2_ptmon_tcr_set_only_mask(void)
{
	return ptmon_tcr_set_only_mask;
}

u64 apple_gl2_ptmon_sctlr_mutable_mask(void)
{
	return ptmon_sctlr_mutable_mask;
}

u64 apple_gl2_ptmon_sctlr_clr_only_mask(void)
{
	return ptmon_sctlr_clr_only_mask;
}

const struct gl2_pt_diag_view *apple_gl2_ptmon_diag_view(void)
{
	return ptmon_diag_view;
}

bool apple_gl2_ptmon_has_reset_diag(void)
{
	return ptmon_diag_view &&
	       ptmon_diag_size >= sizeof(struct gl2_pt_diag_view);
}

const struct gl2_pt_uat_scan_diag *apple_gl2_ptmon_uat_scan_diag(void)
{
	if (!ptmon_diag_view ||
	    ptmon_diag_size < GL2_PT_DIAG_UAT_SCAN_OFF +
			      sizeof(struct gl2_pt_uat_scan_diag))
		return NULL;
	return (const struct gl2_pt_uat_scan_diag *)
		((const u8 *)ptmon_diag_view + GL2_PT_DIAG_UAT_SCAN_OFF);
}

const struct gl2_pt_uat_scan_log *apple_gl2_ptmon_uat_scan_log(void)
{
	if (!ptmon_diag_view ||
	    ptmon_diag_size < GL2_PT_DIAG_UAT_SCAN_LOG_OFF +
			      sizeof(struct gl2_pt_uat_scan_log))
		return NULL;
	return (const struct gl2_pt_uat_scan_log *)
		((const u8 *)ptmon_diag_view + GL2_PT_DIAG_UAT_SCAN_LOG_OFF);
}

const struct gl2_pt_crash_record *apple_gl2_ptmon_crash_record(void)
{
	return ptmon_crash_rec;
}

const struct gl2_pt_dma_inv_view *apple_gl2_ptmon_dma_inv(void)
{
	return ptmon_dma_inv;
}

u32 apple_gl2_ptmon_dma_inv_bad_version(void)
{
	return ptmon_dma_inv_bad_ver;
}

const struct gl2_pt_dma_leaf_view *apple_gl2_ptmon_dma_leaf(void)
{
	return ptmon_dma_leaf;
}

static const char *ptmon_origin_el_str(u64 spsr)
{
	switch (spsr & 0xfU) {
	case 0x0:
		return "EL0t";
	case 0x4:
		return "EL1t";
	case 0x5:
		return "EL1h";
	case 0x8:
		return "EL2t";
	case 0x9:
		return "EL2h";
	default:
		return "other";
	}
}

static void ptmon_dump_crash_record(const struct gl2_pt_crash_record *cr,
				    const char *ctx)
{
	u32 magic, ver, cpu_slot, check_failed, vec_slot, flags;
	u64 seq, op, arg0, arg1, esr, elr, far, spsr, aspsr;
	u64 sp_abort, orig_elr, orig_spsr, tcr_abort;
	const char *op_name = NULL;

	if (!cr) {
		pr_emerg("%s: crash record pointer is NULL\n", ctx);
		return;
	}

	magic = READ_ONCE(cr->magic);
	ver = READ_ONCE(cr->version);
	seq = READ_ONCE(cr->seq);
	cpu_slot = READ_ONCE(cr->cpu_slot);
	check_failed = READ_ONCE(cr->check_failed);
	vec_slot = READ_ONCE(cr->vector_slot);
	flags = READ_ONCE(cr->flags);
	op = READ_ONCE(cr->op);
	arg0 = READ_ONCE(cr->arg0);
	arg1 = READ_ONCE(cr->arg1);
	esr = READ_ONCE(cr->esr_gl1);
	elr = READ_ONCE(cr->elr_gl1);
	far = READ_ONCE(cr->far_gl1);
	spsr = READ_ONCE(cr->spsr_gl1);
	aspsr = READ_ONCE(cr->aspsr_gl1);
	sp_abort = READ_ONCE(cr->sp_at_abort);
	orig_elr = READ_ONCE(cr->orig_elr_gl1);
	orig_spsr = READ_ONCE(cr->orig_spsr_gl1);
	tcr_abort = READ_ONCE(cr->tcr_at_abort);

	if (op >= GL2_PT_OP_BASE && op < GL2_PT_OP_BASE + GL2_PT_DIAG_OP_SLOTS)
		op_name = apple_gl2_ptmon_op_name((u32)(op - GL2_PT_OP_BASE));

	pr_emerg("%s: magic=%#08x ver=%u seq=%llu cpu_slot=%u vec=%#x (%s) check=%u (%s) flags=%#x [%s%s%s]\n",
		 ctx, magic, ver, seq, cpu_slot,
		 vec_slot, apple_gl2_ptmon_vec_name(vec_slot),
		 check_failed, apple_gl2_ptmon_abort_name(check_failed),
		 flags,
		 (flags & GL2_PT_CRASH_F_PANIC_REDIRECT) ? "REDIRECT " : "",
		 (flags & GL2_PT_CRASH_F_FROM_GUARDED) ? "GUARDED " : "NORMAL ",
		 (flags & GL2_PT_CRASH_F_INTACT_FRAME) ? "INTACT" : "NON_INTACT");
	pr_emerg("%s: op=%#llx (%s) arg0=%#llx arg1=%#llx origin=%s\n",
		 ctx, op, op_name ? op_name : "unknown", arg0, arg1,
		 ptmon_origin_el_str(spsr));
	if ((elr >> 48) == 0xffffULL)
		pr_emerg("%s: esr_gl1=%#llx (EC=%#lx) elr_gl1=%#llx (%pS) far_gl1=%#llx\n",
			 ctx, esr, (unsigned long)ESR_ELx_EC(esr),
			 elr, (void *)elr, far);
	else
		pr_emerg("%s: esr_gl1=%#llx (EC=%#lx) elr_gl1=%#llx far_gl1=%#llx\n",
			 ctx, esr, (unsigned long)ESR_ELx_EC(esr), elr, far);
	pr_emerg("%s: spsr_gl1=%#llx aspsr_gl1=%#llx sp_at_abort=%#llx orig_elr_gl1=%#llx orig_spsr_gl1=%#llx tcr_at_abort=%#llx\n",
		 ctx, spsr, aspsr, sp_abort, orig_elr, orig_spsr, tcr_abort);
}

asmlinkage void __noreturn
apple_gl2_ptmon_panic_handler(const struct gl2_pt_crash_record *crash,
			      u64 panic_arg)
{
	const struct gl2_pt_diag_view *dv = ptmon_diag_view;
	u32 cpu_slot = crash ? READ_ONCE(crash->cpu_slot) : GL2_PT_CRASH_CPU_INVALID;
	u32 vec_slot = crash ? READ_ONCE(crash->vector_slot) : 0;
	u32 check_failed = crash ? READ_ONCE(crash->check_failed) : 0;
	u64 esr = crash ? READ_ONCE(crash->esr_gl1) : 0;
	u64 elr = crash ? READ_ONCE(crash->elr_gl1) : 0;
	u64 far = crash ? READ_ONCE(crash->far_gl1) : 0;
	u64 spsr = crash ? READ_ONCE(crash->spsr_gl1) : 0;

	if (atomic_xchg(&ptmon_trap_panicking, 1))
		panic("apple_gl2_ptmon: recursive GL2 abort (vec=%#x esr=%#llx elr=%#llx)",
		      vec_slot, esr, elr);

	console_verbose();
	ptmon_dump_crash_record(crash, "GL2 panic redirect");

	if (dv && READ_ONCE(dv->magic) == GL2_PT_DIAG_MAGIC &&
	    cpu_slot < GL2_PT_MAX_CPUS) {
		const struct gl2_pt_cpu_diag *cd = &dv->cpus[cpu_slot];
		u64 ent = READ_ONCE(cd->last_op_entered);
		u64 cmp = READ_ONCE(cd->last_op_completed);

		pr_emerg("GL2 panic redirect: cpu%u breadcrumbs entered=%#llx (seq=%llu op=%#llx) completed=%#llx (seq=%llu op=%#llx)%s\n",
			 cpu_slot,
			 ent, ent >> GL2_PT_BREADCRUMB_SEQ_SHIFT,
			 ent & GL2_PT_BREADCRUMB_OP_MASK,
			 cmp, cmp >> GL2_PT_BREADCRUMB_SEQ_SHIFT,
			 cmp & GL2_PT_BREADCRUMB_OP_MASK,
			 ent != cmp ? " [IN-FLIGHT]" : "");
	}

	panic("apple_gl2_ptmon: GL2 abort vec=%s check=%s cpu=%u origin=%s esr=%#llx elr=%#llx far=%#llx arg=%#llx",
	      apple_gl2_ptmon_vec_name(vec_slot),
	      apple_gl2_ptmon_abort_name(check_failed),
	      cpu_slot, ptmon_origin_el_str(spsr), esr, elr, far, panic_arg);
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
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
			total->op_ticks[i] += READ_ONCE(s->op_ticks[i]);
			total->op_max_ticks[i] = max(total->op_max_ticks[i],
						     READ_ONCE(s->op_max_ticks[i]));
#endif
		}
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
		total->total_ticks += READ_ONCE(s->total_ticks);
#endif
		total->total_calls += READ_ONCE(s->total_calls);
		total->total_errors += READ_ONCE(s->total_errors);
		total->dma_eagain_retries += READ_ONCE(s->dma_eagain_retries);
	}
}

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
void apple_gl2_ptmon_reset_kstats(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct apple_gl2_ptmon_kstats *s =
			per_cpu_ptr(&ptmon_kstats, cpu);

		memset(s, 0, sizeof(*s));
	}
}
#endif

void apple_gl2_ptmon_read_last_refusal(struct apple_gl2_ptmon_refusal *out)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&ptmon_refusal_lock, flags);
	*out = ptmon_last_refusal;
	raw_spin_unlock_irqrestore(&ptmon_refusal_lock, flags);
}

static DEFINE_RATELIMIT_STATE(ptmon_refusal_rs, 60 * HZ, 1);

static void ptmon_record_refusal(u64 op, s64 rc, u64 a0, u64 a1, u64 a2)
{
	unsigned long flags;
	u32 slot = (op >= GL2_PT_OP_BASE) ? (u32)(op - GL2_PT_OP_BASE) : GL2_PT_DIAG_OP_SLOTS;
	const char *name = apple_gl2_ptmon_op_name(slot);
	int cpu = raw_smp_processor_id();
	u64 seq;

	raw_spin_lock_irqsave(&ptmon_refusal_lock, flags);
	seq = ++ptmon_last_refusal.seq;
	ptmon_last_refusal.op = op;
	ptmon_last_refusal.rc = rc;
	ptmon_last_refusal.arg0 = a0;
	ptmon_last_refusal.arg1 = a1;
	ptmon_last_refusal.arg2 = a2;
	ptmon_last_refusal.cpu = cpu;
	raw_spin_unlock_irqrestore(&ptmon_refusal_lock, flags);

	if (__ratelimit(&ptmon_refusal_rs))
		printk_deferred(KERN_ERR pr_fmt("CPU%d: op %#llx (%s) refused (seq=%llu): rc=%lld a0=%#llx a1=%#llx a2=%#llx\n"),
				cpu, op, name ? name : "unknown", seq, rc,
				a0, a1, a2);
}

struct apple_gl2_ret apple_gl2_ptmon_call(u64 op, u64 a0, u64 a1,
					  u64 a2, u64 a3, u64 a4)
{
	struct apple_gl2_ret ret;
	u64 slot = (op >= GL2_PT_OP_BASE) ?
		   (op - GL2_PT_OP_BASE) : GL2_PT_DIAG_OP_SLOTS;
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	u64 t0 = __arch_counter_get_cntvct();
	u64 dt;
#endif

	ret = apple_gl2_call(op, a0, a1, a2, a3, a4);

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	dt = __arch_counter_get_cntvct() - t0;
	raw_cpu_add(ptmon_kstats.total_ticks, dt);
	if (slot < GL2_PT_DIAG_OP_SLOTS) {
		raw_cpu_add(ptmon_kstats.op_ticks[slot], dt);
		if (dt > raw_cpu_read(ptmon_kstats.op_max_ticks[slot]))
			raw_cpu_write(ptmon_kstats.op_max_ticks[slot], dt);
	}
#endif

	if (slot < GL2_PT_DIAG_OP_SLOTS)
		raw_cpu_inc(ptmon_kstats.op_counts[slot]);
	raw_cpu_inc(ptmon_kstats.total_calls);

	if (unlikely(ret.rc < 0)) {
		if (ret.rc == -EAGAIN &&
		    (op == GL2_PT_OP_DART_WRITE_ENTRY ||
		     op == GL2_PT_OP_DART_CMPXCHG_ENTRY ||
		     op == GL2_PT_OP_DART_WRITE_RANGE ||
		     op == GL2_PT_OP_DART_WRITE_MMIO32)) {
			raw_cpu_inc(ptmon_kstats.dma_eagain_retries);
		} else if (!(op == GL2_PT_OP_CMPXCHG_ENTRY &&
			     ret.rc == -EAGAIN) &&
			   !((op == GL2_PT_OP_DART_REGISTER_MMIO ||
			      op == GL2_PT_OP_SART_REGISTER_MMIO) &&
			     ret.rc == -EOPNOTSUPP)) {
			if (slot < GL2_PT_DIAG_OP_SLOTS)
				raw_cpu_inc(ptmon_kstats.op_errors[slot]);
			raw_cpu_inc(ptmon_kstats.total_errors);
			ptmon_record_refusal(op, ret.rc, a0, a1, a2);
			if (op == GL2_PT_OP_RETYPE && ret.rc == -EBUSY) {
				static DEFINE_RATELIMIT_STATE(busy_rs, 5 * HZ, 4);

				if (__ratelimit(&busy_rs))
					printk_deferred(KERN_ERR pr_fmt("RETYPE busy: pa=%#llx cause=%#llx\n"),
							a0, ret.val);
			}

			if (unlikely(ret.rc == -EFAULT) && ptmon_crash_rec &&
			    READ_ONCE(ptmon_crash_rec->magic) == GL2_PT_CRASH_MAGIC) {
				u64 seq = READ_ONCE(ptmon_crash_rec->seq);

				if (seq &&
				    (u64)atomic64_xchg(&ptmon_last_efault_crash_seq,
						       seq) != seq)
					ptmon_dump_crash_record(ptmon_crash_rec,
								"monitor op -EFAULT");
			}
		}
	}

	return ret;
}
NOKPROBE_SYMBOL(apple_gl2_ptmon_call);

int apple_gl2_ptmon_set_user_perm(u64 perm)
{
	return (int)apple_gl2_ptmon_call(GL2_PT_OP_SET_USER_PERM,
					 perm, 0, 0, 0, 0).rc;
}

static void ptmon_log_cpu_reset_diag(unsigned int cpu, const char *ctx)
{
	const struct gl2_pt_diag_view *dv = ptmon_diag_view;
	u64 status, mpidr, detail;
	u32 st_byte, reason;

	if (!apple_gl2_ptmon_has_reset_diag() || cpu >= GL2_PT_MAX_CPUS)
		return;
	if (READ_ONCE(dv->magic) != GL2_PT_DIAG_MAGIC ||
	    cpu >= READ_ONCE(dv->max_cpus))
		return;

	status = READ_ONCE(dv->cpu_reset[cpu].status);
	mpidr = READ_ONCE(dv->cpu_reset[cpu].mpidr);
	st_byte = (u32)(status & GL2_PT_RESET_ST_MASK);
	reason = (u32)((status >> GL2_PT_RESET_REASON_SHIFT) & 0xFFULL);
	detail = status >> GL2_PT_RESET_DETAIL_SHIFT;

	pr_err("CPU%u: %s reset_diag: status=%#llx stage=%s%s reason=%u(%s) detail=%#llx mpidr=%#llx\n",
	       cpu, ctx, status, apple_gl2_ptmon_reset_st_name(st_byte),
	       (st_byte & GL2_PT_RESET_ST_FAILED) ? "+FAILED" : "",
	       reason, reason ? apple_gl2_ptmon_abort_name(reason) : "none",
	       detail, mpidr);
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
	if (unlikely(ret.rc < 0))
		ptmon_log_cpu_reset_diag(cpu, "SET_CPU_START failed");
	return (int)ret.rc;
}

void apple_gl2_ptmon_read_sleep_stats(unsigned int cpu,
				      struct apple_gl2_ptmon_sleep_stats *out)
{
	if (!out)
		return;
	if (cpu >= GL2_PT_MAX_CPUS) {
		memset(out, 0, sizeof(*out));
		return;
	}
	*out = ptmon_sleep_stats[cpu];
}

/* --- arm64_vmsa_ops callbacks --- */

/*
 * Architectural TTBR0_EL1 BADDR bits [47:1]: strips ASID [63:48] and CnP [0]
 * while preserving all low address bits (including bits [11:4] for 16-byte
 * aligned 16 KiB / 48-bit VA L0 pgd_cache roots accepted in ABI v1.7 REGS).
 */
#define GL2_TTBR0_BADDR_MASK	GENMASK_ULL(47, 1)

static inline void ptmon_record_cpu_vmsa(u64 want_ttbr0, u64 want_tcr)
{
	raw_cpu_write(ptmon_cpu_vmsa.expected_ttbr0, want_ttbr0);
	raw_cpu_write(ptmon_cpu_vmsa.expected_tcr, want_tcr);
	raw_cpu_write(ptmon_cpu_vmsa.valid, true);
}

static inline void ptmon_verify_switch_readback(u64 root_pa, u64 asid,
						u64 want_tcr)
{
	u64 want_ttbr0 = (want_tcr & TCR_A1) ? root_pa :
			 (FIELD_PREP(TTBRx_EL1_ASID_MASK, asid) | root_pa);

	ptmon_record_cpu_vmsa(want_ttbr0, want_tcr);

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	{
		u64 got_ttbr0 = read_sysreg(ttbr0_el1);
		u64 got_tcr = read_sysreg(tcr_el1);

		if (unlikely(got_tcr != want_tcr)) {
			atomic64_inc(&ptmon_tcr_mismatches);
			pr_err_once("TCR_EL1 readback mismatch: want=%#llx got=%#llx (root_pa=%#llx asid=%#llx)\n",
				    want_tcr, got_tcr, root_pa, asid);
		}

		if (unlikely(want_tcr & TCR_A1)) {
			u64 got_asid = FIELD_GET(TTBRx_EL1_ASID_MASK,
						 read_sysreg(ttbr1_el1));

			if (unlikely(got_ttbr0 != want_ttbr0 || got_asid != asid)) {
				atomic64_inc(&ptmon_ttbr0_mismatches);
				pr_err_once("TTBR0/TTBR1 readback mismatch: want_ttbr0=%#llx got_ttbr0=%#llx want_asid=%#llx got_asid=%#llx\n",
					    want_ttbr0, got_ttbr0, asid, got_asid);
			}
			return;
		}

		if (unlikely(got_ttbr0 != want_ttbr0)) {
			atomic64_inc(&ptmon_ttbr0_mismatches);
			pr_err_once("TTBR0_EL1 readback mismatch: want=%#llx got=%#llx (root_pa=%#llx asid=%#llx)\n",
				    want_ttbr0, got_ttbr0, root_pa, asid);
		}
	}
#endif
}

static void ptmon_sample_cpu_vmsa_local(void *info)
{
	struct apple_gl2_ptmon_cpu_vmsa_sample *out = info;
	struct mm_struct *mm = current->active_mm;

	out->hw_tcr = read_sysreg(tcr_el1);
	out->hw_ttbr0 = read_sysreg(ttbr0_el1);
	out->hw_ttbr1 = read_sysreg(ttbr1_el1);
	out->exp_tcr = this_cpu_read(ptmon_cpu_vmsa.expected_tcr);
	out->exp_ttbr0 = this_cpu_read(ptmon_cpu_vmsa.expected_ttbr0);
	out->exp_valid = this_cpu_read(ptmon_cpu_vmsa.valid);

	if (!mm || mm == &init_mm) {
		out->mm_is_init = true;
		out->mm_page_shift = PAGE_SHIFT;
		out->mm_pgd_pa = __pa_symbol(reserved_pg_dir);
		out->mm_asid = 0;
	} else {
		out->mm_is_init = false;
		out->mm_page_shift = mm_page_shift(mm);
		out->mm_pgd_pa = virt_to_phys(mm->pgd);
		out->mm_asid = ASID(mm);
	}
}

int apple_gl2_ptmon_sample_cpu_vmsa(unsigned int cpu,
				    struct apple_gl2_ptmon_cpu_vmsa_sample *out)
{
	return smp_call_function_single(cpu, ptmon_sample_cpu_vmsa_local,
					out, 1);
}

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

static inline u64 ptmon_select_user_root(u64 root_pa, u64 target_tcr)
{
	if (ptmon_mode == GL2_PT_MODE_FULL &&
	    root_pa == __pa_symbol(reserved_pg_dir)) {
		u64 tg0 = target_tcr & TCR_TG0_MASK;

		if (tg0 == TCR_TG0_4K && ptmon_reserved_4k_pg_dir_pa)
			return (u64)ptmon_reserved_4k_pg_dir_pa;
		if (tg0 == TCR_TG0_64K && ptmon_reserved_64k_pg_dir_pa)
			return (u64)ptmon_reserved_64k_pg_dir_pa;
	}
	return root_pa;
}

static void ptmon_switch_user_root(phys_addr_t pgd_phys, unsigned long asid,
				   bool cnp)
{
	struct apple_gl2_ret ret;
	u64 root_pa = (u64)pgd_phys;
	u64 clean_asid = asid & GL2_PT_SWITCH_ASID_MASK;
	/*
	 * Always set GL2_PT_SWITCH_F_TCR_MASK (even with tcr_clear=tcr_set=0)
	 * so the monitor preserves the live TCR_EL1.TG0 granule across
	 * same-granule 4K->4K switches instead of taking the legacy arg2=0
	 * path that defaults TG0 back to 16 KiB.
	 */
	u64 x2 = clean_asid | GL2_PT_SWITCH_F_TCR_MASK;
	u64 old_tcr, tcr_clear = 0;

	if (IS_ENABLED(CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG) &&
	    unlikely(!apple_gl2_is_gxf_armed())) {
		arm64_vmsa_direct_switch_user_root(pgd_phys, asid, cnp);
		return;
	}

	old_tcr = read_sysreg(tcr_el1);
	root_pa = ptmon_select_user_root(root_pa, old_tcr);

	/*
	 * Secondary CPUs enter via SET_CPU_START with TCR_EL1.EPD0=1.
	 * On the first switch to a real user root, clear EPD0 atomically in
	 * the same monitor call using the ABI v1.4 TCR mask flag.
	 */
	if (unlikely(old_tcr & TCR_EPD0_MASK) &&
	    pgd_phys != __pa_symbol(reserved_pg_dir))
		tcr_clear = TCR_EPD0_MASK;

	if (!tcr_clear && !(old_tcr & TCR_A1)) {
		u64 want_ttbr0 = FIELD_PREP(TTBRx_EL1_ASID_MASK, clean_asid) |
				 root_pa;

		if (read_sysreg(ttbr0_el1) == want_ttbr0) {
			ptmon_record_cpu_vmsa(want_ttbr0, old_tcr);
			return;
		}
	}

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SWITCH_USER_ROOT,
				   root_pa, x2, tcr_clear, 0, 0);
	if (unlikely(ret.rc < 0))
		ptmon_switch_user_root_fail_closed(root_pa, x2, tcr_clear, 0,
						   ret.rc);

	ptmon_verify_switch_readback(root_pa, clean_asid, old_tcr & ~tcr_clear);
}

static void ptmon_switch_user_root_tcr(phys_addr_t pgd_phys, unsigned long asid,
				       bool cnp, u64 tcr_clear, u64 tcr_set)
{
	struct apple_gl2_ret ret;
	u64 root_pa = (u64)pgd_phys;
	u64 clean_asid = asid & GL2_PT_SWITCH_ASID_MASK;
	u64 x2 = clean_asid | GL2_PT_SWITCH_F_TCR_MASK;
	u64 old_tcr, target_tcr;

	if (IS_ENABLED(CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG) &&
	    unlikely(!apple_gl2_is_gxf_armed())) {
		arm64_vmsa_direct_switch_user_root_tcr(pgd_phys, asid, cnp,
						       tcr_clear, tcr_set);
		return;
	}

	old_tcr = read_sysreg(tcr_el1);
	if (unlikely(old_tcr & TCR_EPD0_MASK) &&
	    !(tcr_set & TCR_EPD0_MASK) &&
	    pgd_phys != __pa_symbol(reserved_pg_dir))
		tcr_clear |= TCR_EPD0_MASK;

	target_tcr = (old_tcr & ~tcr_clear) | tcr_set;
	root_pa = ptmon_select_user_root(root_pa, target_tcr);

	if (target_tcr == old_tcr && !(old_tcr & TCR_A1)) {
		u64 want_ttbr0 = FIELD_PREP(TTBRx_EL1_ASID_MASK, clean_asid) |
				 root_pa;

		if (read_sysreg(ttbr0_el1) == want_ttbr0) {
			ptmon_record_cpu_vmsa(want_ttbr0, old_tcr);
			return;
		}
	}

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SWITCH_USER_ROOT,
				   root_pa, x2, tcr_clear, tcr_set, 0);
	if (unlikely(ret.rc < 0))
		ptmon_switch_user_root_fail_closed(root_pa, x2, tcr_clear,
						   tcr_set, ret.rc);

	ptmon_verify_switch_readback(root_pa, clean_asid, target_tcr);
}

static void ptmon_set_reserved_ttbr0_nosync(void)
{
	struct apple_gl2_ret ret;
	u64 old_tcr, root_pa;

	if (IS_ENABLED(CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG) &&
	    unlikely(!apple_gl2_is_gxf_armed())) {
		arm64_vmsa_direct_set_reserved_ttbr0_nosync();
		return;
	}

	old_tcr = read_sysreg(tcr_el1);
	root_pa = ptmon_select_user_root(__pa_symbol(reserved_pg_dir), old_tcr);
	if (!(old_tcr & TCR_A1) && read_sysreg(ttbr0_el1) == root_pa) {
		ptmon_record_cpu_vmsa(root_pa, old_tcr);
		return;
	}

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SWITCH_USER_ROOT,
				   root_pa, GL2_PT_SWITCH_F_TCR_MASK,
				   0, 0, 0);
	if (unlikely(ret.rc < 0))
		ptmon_switch_user_root_fail_closed(root_pa,
						   GL2_PT_SWITCH_F_TCR_MASK,
						   0, 0, ret.rc);

	ptmon_verify_switch_readback(root_pa, 0, old_tcr);
}

static void ptmon_install_ttbr0(phys_addr_t ttbr0)
{
	u64 root_pa = (u64)ttbr0 & GL2_TTBR0_BADDR_MASK;
	u64 asid = FIELD_GET(TTBRx_EL1_ASID_MASK, (u64)ttbr0);
	u64 x2 = asid | GL2_PT_SWITCH_F_TCR_MASK;
	struct apple_gl2_ret ret;
	u64 old_tcr;

	if (IS_ENABLED(CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG) &&
	    unlikely(!apple_gl2_is_gxf_armed())) {
		arm64_vmsa_direct_install_ttbr0(ttbr0);
		return;
	}

	old_tcr = read_sysreg(tcr_el1);
	root_pa = ptmon_select_user_root(root_pa, old_tcr);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_SWITCH_USER_ROOT,
				   root_pa, x2, 0, 0, 0);
	if (unlikely(ret.rc < 0))
		ptmon_switch_user_root_fail_closed(root_pa, x2, 0, 0, ret.rc);

	ptmon_verify_switch_readback(root_pa, asid, old_tcr);
}

static void ptmon_sctlr_clear_set(u64 clear, u64 set)
{
	u64 old = read_sysreg(sctlr_el1);
	u64 val = (old & ~clear) | set;

	if (val == old)
		return;

	if (IS_ENABLED(CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG) &&
	    unlikely(!apple_gl2_is_gxf_armed())) {
		arm64_vmsa_direct_sctlr_clear_set(clear, set);
		return;
	}

	if (apple_gl2_ptmon_call(GL2_PT_OP_SET_SCTLR, val, 0, 0, 0, 0).rc == 0) {
		unsigned int cpu = raw_smp_processor_id();

		if (cpu < GL2_PT_MAX_CPUS)
			ptmon_sctlr_cleared[cpu] |= old & ~val &
						    ptmon_sctlr_clr_only_mask;
	}
}

static void ptmon_tcr_clear_set(u64 clear, u64 set)
{
	struct apple_gl2_ret ret;
	u64 old = read_sysreg(tcr_el1);
	u64 val = (old & ~clear) | set;

	if (val == old)
		return;

	if (IS_ENABLED(CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG) &&
	    unlikely(!apple_gl2_is_gxf_armed())) {
		arm64_vmsa_direct_tcr_clear_set(clear, set);
		return;
	}

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_TCR, val, 0, 0, 0, 0);
	if (!ret.rc)
		raw_cpu_write(ptmon_cpu_vmsa.expected_tcr, val);
}

static void ptmon_tcr2_clear_set(u64 clear, u64 set)
{
	u64 old = read_sysreg_s(SYS_TCR2_EL1);
	u64 val = (old & ~clear) | set;

	if (val == old)
		return;

	if (IS_ENABLED(CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG) &&
	    unlikely(!apple_gl2_is_gxf_armed()) &&
	    !apple_gl2_pgtable_is_adopted()) {
		arm64_vmsa_direct_tcr2_clear_set(clear, set);
		return;
	}

	pr_warn_once("TCR2_EL1 update (%#llx -> %#llx) has no GL2 monitor op\n",
		     old, val);
}

static void ptmon_mair_clear_set(u64 clear, u64 set)
{
	u64 old = read_sysreg(mair_el1);
	u64 val = (old & ~clear) | set;

	if (val == old)
		return;

	if (IS_ENABLED(CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG) &&
	    unlikely(!apple_gl2_is_gxf_armed())) {
		arm64_vmsa_direct_mair_clear_set(clear, set);
		return;
	}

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
	req->kernel_root_pa = init->ttbr1 & (GENMASK_ULL(47, 14) | TTBRx_EL1_CnP);
	req->tcr_el1 = (init->tcr & ~TCR_TG0_MASK) | TCR_TG0_16K | TCR_EPD0_MASK;
	req->mair_el1 = init->mair;
	req->sctlr_el1 = init->sctlr & ~ptmon_sctlr_cleared[cpu];
	ptmon_sctlr_cleared[cpu] |= ~req->sctlr_el1 & ptmon_sctlr_clr_only_mask;
	req->vbar_el1 = init->vbar;
	req->entry_va = (u64)apple_gl2_ptmon_secondary_entry;
	req->context_arg = (u64)ctx;
	req->flags = 0;

	dsb(ishst);
	WRITE_ONCE(ptmon_start_req_prepared[cpu], true);
	return 0;
}

static void ptmon_cpu_boot_timeout(unsigned int cpu)
{
	const struct gl2_pt_diag_view *dv = ptmon_diag_view;
	const struct gl2_pt_crash_record *cr = ptmon_crash_rec;
	struct apple_gl2_ret calls, errs, lerr_code, lerr_op;
	u64 ent = 0, cmp = 0;

	if (!apple_gl2_ptmon_active() || cpu >= GL2_PT_MAX_CPUS)
		return;

	calls = apple_gl2_ptmon_call(GL2_PT_OP_GET_STATS, cpu,
				     GL2_PT_STAT_TOTAL_CALLS, 0, 0, 0);
	errs = apple_gl2_ptmon_call(GL2_PT_OP_GET_STATS, cpu,
				    GL2_PT_STAT_TOTAL_ERRORS, 0, 0, 0);
	lerr_code = apple_gl2_ptmon_call(GL2_PT_OP_GET_LAST_ERR, cpu,
					 GL2_PT_ERR_INFO_CODE, 0, 0, 0);
	lerr_op = apple_gl2_ptmon_call(GL2_PT_OP_GET_LAST_ERR, cpu,
				       GL2_PT_ERR_INFO_OP, 0, 0, 0);

	if (dv && READ_ONCE(dv->magic) == GL2_PT_DIAG_MAGIC &&
	    cpu < READ_ONCE(dv->max_cpus)) {
		ent = READ_ONCE(dv->cpus[cpu].last_op_entered);
		cmp = READ_ONCE(dv->cpus[cpu].last_op_completed);
	}

	pr_err("CPU%u: secondary timed out; slot calls=%llu(rc=%lld) errs=%llu(rc=%lld) last_err=%lld(op=%#llx) breadcrumbs=ent:%#llx/cmp:%#llx req(kroot=%#llx tcr=%#llx sctlr=%#llx entry=%#llx)\n",
	       cpu, calls.val, calls.rc, errs.val, errs.rc,
	       (s64)lerr_code.val, lerr_op.val, ent, cmp,
	       ptmon_start_reqs[cpu].kernel_root_pa,
	       ptmon_start_reqs[cpu].tcr_el1,
	       ptmon_start_reqs[cpu].sctlr_el1,
	       ptmon_start_reqs[cpu].entry_va);

	ptmon_log_cpu_reset_diag(cpu, "secondary timeout");

	if (cr && READ_ONCE(cr->magic) == GL2_PT_CRASH_MAGIC &&
	    READ_ONCE(cr->seq))
		ptmon_dump_crash_record(cr, "secondary timeout crash_record");
}

static void ptmon_record_wake_status(unsigned int cpu, const char *ctx)
{
	const struct gl2_pt_diag_view *dv = ptmon_diag_view;
	struct apple_gl2_ptmon_sleep_stats *st;
	struct apple_gl2_ret ping;
	u64 reset_status = 0, reset_mpidr = 0, gxf_cfg;
	bool failed;

	if (cpu >= GL2_PT_MAX_CPUS)
		return;

	st = &ptmon_sleep_stats[cpu];
	if (apple_gl2_ptmon_has_reset_diag() &&
	    READ_ONCE(dv->magic) == GL2_PT_DIAG_MAGIC &&
	    cpu < READ_ONCE(dv->max_cpus)) {
		reset_status = READ_ONCE(dv->cpu_reset[cpu].status);
		reset_mpidr = READ_ONCE(dv->cpu_reset[cpu].mpidr);
	}

	gxf_cfg = read_sysreg_s(SYS_APPLE_GXF_CONFIG);
	ping = apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, 0, 0);

	st->wakes++;
	st->last_wake_reset_status = reset_status;
	st->last_wake_mpidr = reset_mpidr;
	st->last_wake_ping_rc = ping.rc;

	failed = (ping.rc != GL2_FTPM_PING_MAGIC) ||
		 !ptmon_gxf_config_valid(gxf_cfg) ||
		 ((reset_status & GL2_PT_RESET_ST_FAILED) != 0);
	st->wake_rearm_failed = failed;

	if (failed) {
		pr_err("CPU%u: %s re-arm verification failed (gxf_cfg=%#llx want=%#llx ping=%#llx reset_status=%#llx mpidr=%#llx)\n",
		       cpu, ctx, gxf_cfg, ptmon_expected_gxf_mask(), ping.rc,
		       reset_status, reset_mpidr);
		ptmon_log_cpu_reset_diag(cpu, ctx);
		if (ptmon_mode == GL2_PT_MODE_FULL)
			panic("apple_gl2_ptmon: CPU%u %s re-arm verification failed (gxf_cfg=%#llx want=%#llx ping=%#llx reset_status=%#llx)",
			      cpu, ctx, gxf_cfg, ptmon_expected_gxf_mask(),
			      ping.rc, reset_status);
	}
}

static int ptmon_cpu_suspend_prepare(unsigned int cpu,
				     const struct arm64_vmsa_cpu_init *init)
{
	struct gl2_pt_cpu_start_req *req;
	struct apple_gl2_ret ret;

	if (!apple_gl2_ptmon_active())
		return -ENODEV;
	if (ptmon_abi_version < GL2_PT_ABI_V1_10) {
		pr_err("CPU%u: monitor ABI %u.%u lacks v1.10 sleep support; refusing sleep\n",
		       cpu, ptmon_abi_version >> 16, ptmon_abi_version & 0xffff);
		return -EOPNOTSUPP;
	}
	if (cpu >= GL2_PT_MAX_CPUS || (ptmon_max_cpus && cpu >= ptmon_max_cpus))
		return -ERANGE;

	req = &ptmon_start_reqs[cpu];
	req->kernel_root_pa = init->ttbr1 & (GENMASK_ULL(47, 14) | TTBRx_EL1_CnP);
	req->tcr_el1 = (init->tcr & ~TCR_TG0_MASK) | TCR_TG0_16K | TCR_EPD0_MASK;
	req->mair_el1 = init->mair;
	req->sctlr_el1 = init->sctlr;
	req->vbar_el1 = init->vbar;
	req->entry_va = init->entry_va;
	req->context_arg = 0;
	req->flags = 0;

	dsb(ishst);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_CPU_START, cpu,
				   __pa_symbol(req), 0, 0, 0);
	if (unlikely(ret.rc < 0)) {
		pr_err("CPU%u: suspend SET_CPU_START failed (%lld)\n", cpu, ret.rc);
		ptmon_log_cpu_reset_diag(cpu, "suspend SET_CPU_START failed");
	}
	return (int)ret.rc;
}

static int ptmon_cpu_suspend_enter(unsigned long flags)
{
	unsigned int cpu = smp_processor_id();
	struct apple_gl2_ret ret;

	if (!apple_gl2_ptmon_active())
		return -ENODEV;
	if (ptmon_abi_version < GL2_PT_ABI_V1_10)
		return -EOPNOTSUPP;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_PREPARE_SLEEP, flags, 0, 0, 0, 0);
	if (!ret.rc)
		ptmon_record_cpu_vmsa(read_sysreg(ttbr0_el1),
				      read_sysreg(tcr_el1));
	if (cpu < GL2_PT_MAX_CPUS) {
		ptmon_sleep_stats[cpu].last_sleep_rc = ret.rc;
		if (!ret.rc) {
			ptmon_sleep_stats[cpu].entries++;
			dcache_clean_poc((unsigned long)&ptmon_sleep_stats[cpu],
					 (unsigned long)(&ptmon_sleep_stats[cpu] + 1));
		}
	}
	return (int)ret.rc;
}

static void ptmon_cpu_suspend_exit(void)
{
	unsigned int cpu = smp_processor_id();

	if (!apple_gl2_ptmon_active())
		return;

	ptmon_record_cpu_vmsa(read_sysreg(ttbr0_el1), read_sysreg(tcr_el1));
	ptmon_record_wake_status(cpu, "boot-cpu resume");
}

void apple_gl2_ptmon_log_resume_summary(const struct cpumask *awake)
{
	const struct gl2_pt_diag_view *dv = ptmon_diag_view;
	unsigned int cpu, ok = 0, failed = 0, offline = 0;

	if (!apple_gl2_ptmon_active())
		return;

	for_each_present_cpu(cpu) {
		u64 reset_status = 0;

		if (!cpumask_test_cpu(cpu, awake)) {
			if (!cpu_online(cpu))
				offline++;
			continue;
		}
		if (cpu >= GL2_PT_MAX_CPUS)
			continue;
		if (apple_gl2_ptmon_has_reset_diag() &&
		    READ_ONCE(dv->magic) == GL2_PT_DIAG_MAGIC &&
		    cpu < READ_ONCE(dv->max_cpus))
			reset_status = READ_ONCE(dv->cpu_reset[cpu].status);

		if (ptmon_sleep_stats[cpu].wake_rearm_failed ||
		    (reset_status & GL2_PT_RESET_ST_FAILED) ||
		    !cpu_online(cpu)) {
			failed++;
			pr_err("resume: CPU%u failed to re-arm (online=%d rearm_failed=%d reset_status=%#llx ping=%#llx)\n",
			       cpu, cpu_online(cpu) ? 1 : 0,
			       ptmon_sleep_stats[cpu].wake_rearm_failed ? 1 : 0,
			       reset_status,
			       ptmon_sleep_stats[cpu].last_wake_ping_rc);
			ptmon_log_cpu_reset_diag(cpu, "resume failure");
		} else {
			ok++;
		}
	}

	if (!cpumask_equal(awake, cpu_present_mask))
		pr_info("resume: %u CPUs re-armed cleanly, %u failed, %u stayed offline (boot wakes=%llu)\n",
			ok, failed, offline, ptmon_sleep_stats[0].wakes);
	else if (!failed)
		pr_info("resume: all %u present CPUs re-armed cleanly (boot wakes=%llu)\n",
			ok, ptmon_sleep_stats[0].wakes);
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_log_resume_summary);

static struct arm64_vmsa_ops apple_gl2_vmsa_ops __ro_after_init = {
	.caps = ARM64_VMSA_CAP_NO_USER_CNP |
		ARM64_VMSA_CAP_NO_DISABLE_ENIA |
		ARM64_VMSA_CAP_NO_KEXEC |
		ARM64_VMSA_CAP_NO_EFI_RUNTIME |
		ARM64_VMSA_CAP_NO_TTBR1_REPLACE,
	.switch_user_root		= ptmon_switch_user_root,
	.switch_user_root_tcr		= ptmon_switch_user_root_tcr,
	.set_reserved_ttbr0_nosync	= ptmon_set_reserved_ttbr0_nosync,
	.install_ttbr0			= ptmon_install_ttbr0,
	.sctlr_clear_set		= ptmon_sctlr_clear_set,
	.tcr_clear_set			= ptmon_tcr_clear_set,
	.tcr2_clear_set			= ptmon_tcr2_clear_set,
	.mair_clear_set			= ptmon_mair_clear_set,
	.cpu_boot_prepare		= ptmon_cpu_boot_prepare,
	.cpu_boot_timeout		= ptmon_cpu_boot_timeout,
	.cpu_suspend_prepare		= ptmon_cpu_suspend_prepare,
	.cpu_suspend_enter		= ptmon_cpu_suspend_enter,
	.cpu_suspend_exit		= ptmon_cpu_suspend_exit,
};

/* --- Secondary CPU sleep/hotplug power control and cpu_operations --- */

#ifdef CONFIG_HOTPLUG_CPU
int apple_gl2_ptmon_set_power_ops(const struct spin_table_power_ops *ops)
{
	return cmpxchg(&ptmon_power_ops, NULL, ops) ? -EBUSY : 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_set_power_ops);

void apple_gl2_ptmon_unhold_parked(void)
{
	WRITE_ONCE(ptmon_hold_requested, false);
	dsb(ish);
	sev();
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_unhold_parked);

static bool ptmon_all_held(bool report)
{
	unsigned int cpu;
	bool all = true;

	for_each_present_cpu(cpu) {
		if (cpu >= GL2_PT_MAX_CPUS)
			continue;
		if (cpu_online(cpu) ||
		    (cpumask_test_cpu(cpu, &ptmon_cpus_held) &&
		     smp_load_acquire(&ptmon_held_generation[cpu]) ==
		     READ_ONCE(ptmon_hold_generation)) ||
		    cpumask_test_cpu(cpu, &ptmon_cpus_off))
			continue;
		if (!report)
			return false;
		pr_err("CPU%u did not answer the hold for a suspend\n", cpu);
		all = false;
	}
	return all;
}

int apple_gl2_ptmon_hold_parked(void)
{
	u64 t0, deadline;
	int ret;
	unsigned int cpu;

	if (!READ_ONCE(ptmon_power_ops))
		return -EOPNOTSUPP;
	if (!apple_gl2_ptmon_active() || ptmon_abi_version < GL2_PT_ABI_V1_10)
		return -EOPNOTSUPP;

	for_each_present_cpu(cpu) {
		if (cpu < GL2_PT_MAX_CPUS)
			WRITE_ONCE(ptmon_hold_error[cpu], 0);
	}
	WRITE_ONCE(ptmon_hold_generation, READ_ONCE(ptmon_hold_generation) + 1);
	WRITE_ONCE(ptmon_hold_requested, true);
	dsb(ish);
	sev();

	t0 = arch_timer_read_counter();
	deadline = ptmon_us_to_ticks(PTMON_WAIT_US);
	while (!ptmon_all_held(false)) {
		if (arch_timer_read_counter() - t0 >= deadline)
			break;
		ptmon_wait_event();
	}

	if (ptmon_all_held(true))
		goto held;
	apple_gl2_ptmon_unhold_parked();
	return -ETIMEDOUT;

held:
	smp_rmb();
	for_each_present_cpu(cpu) {
		if (cpu >= GL2_PT_MAX_CPUS)
			continue;
		ret = READ_ONCE(ptmon_hold_error[cpu]);
		if (ret) {
			apple_gl2_ptmon_unhold_parked();
			return ret;
		}
	}
	return 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_hold_parked);

int apple_gl2_ptmon_stop_parked(void)
{
	u64 t0, deadline;

	WRITE_ONCE(ptmon_stop_requested, true);
	dsb(ish);
	sev();

	t0 = arch_timer_read_counter();
	deadline = ptmon_us_to_ticks(PTMON_WAIT_US);
	while (!cpumask_empty(&ptmon_cpus_parked)) {
		if (arch_timer_read_counter() - t0 >= deadline)
			return -ETIMEDOUT;
		ptmon_wait_event();
	}
	return 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_stop_parked);

void apple_gl2_ptmon_release_cpus(const struct cpumask *cpus)
{
	cpumask_or(&ptmon_cpus_early, &ptmon_cpus_early, cpus);
	dsb(ish);
	sev();
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_release_cpus);

void apple_gl2_ptmon_release_stopped(void)
{
	WRITE_ONCE(ptmon_stop_released, true);
	dsb(ish);
	sev();
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_release_stopped);

void apple_gl2_ptmon_stop_finished(void)
{
	WRITE_ONCE(ptmon_hold_requested, false);
	WRITE_ONCE(ptmon_stop_requested, false);
	WRITE_ONCE(ptmon_stop_released, false);
	cpumask_clear(&ptmon_cpus_early);
	cpumask_or(&ptmon_cpus_off, &ptmon_cpus_off, &ptmon_cpus_parked);
	cpumask_clear(&ptmon_cpus_parked);
	cpumask_clear(&ptmon_cpus_held);
	cpumask_clear(&ptmon_cpus_unpark);
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_stop_finished);

bool apple_gl2_ptmon_cpu_tracked_off(unsigned int cpu)
{
	return cpumask_test_cpu(cpu, &ptmon_cpus_off);
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_cpu_tracked_off);

void apple_gl2_ptmon_parked_mask(struct cpumask *dst)
{
	cpumask_copy(dst, &ptmon_cpus_parked);
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_parked_mask);

static int ptmon_cluster_phase[GL2_PT_MAX_CPUS];

static bool ptmon_cluster_idle(unsigned int cpu)
{
	/* Acquire a late stop's mask updates before checking the park. */
	return smp_load_acquire(&ptmon_cluster_phase[cpu]) == PTMON_IDLE;
}

static int ptmon_cluster_request(const struct cpumask *cpus, int request, int reply)
{
	unsigned int cpu;
	u64 t0, deadline;
	int ret = 0;

	for_each_cpu(cpu, cpus) {
		/* Publish the power ops before a parked CPU handles its first hold. */
		smp_store_release(&ptmon_cluster_phase[cpu], request);
	}
	dsb(ish);
	sev();

	t0 = arch_timer_read_counter();
	deadline = ptmon_us_to_ticks(PTMON_WAIT_US);
	for (;;) {
		for_each_cpu(cpu, cpus) {
			/* Acquire the target's mask updates before reporting STOPPED. */
			int phase = smp_load_acquire(&ptmon_cluster_phase[cpu]);

			if (!ptmon_cluster_replied(phase, reply, &ret))
				break;
		}
		if (cpu >= nr_cpu_ids)
			return ret;
		if (arch_timer_read_counter() - t0 >= deadline)
			return -ETIMEDOUT;
		ptmon_wait_event();
	}
}

/* Called on the parked CPU. Only a successful PREPARE_SLEEP permits STOP. */
static void ptmon_cluster_hold(unsigned int cpu, u64 mpidr)
{
	const struct spin_table_power_ops *ops = READ_ONCE(ptmon_power_ops);
	int *phase = &ptmon_cluster_phase[cpu];
	int ret;

	ret = ops->cpu_hold ? ops->cpu_hold(mpidr) : 0;
	if (!ptmon_cluster_ack_hold(phase, ret)) {
		dsb(ish);
		sev();
		goto restore;
	}
	dsb(ish);
	sev();

	while (READ_ONCE(*phase) == PTMON_HELD)
		wfe();
	if (!ptmon_cluster_claim_stop(phase))
		goto restore;

	ret = ptmon_cpu_suspend_enter(0);
	if (!ret) {
		ops->cpu_stop(mpidr);
		cpumask_set_cpu(cpu, &ptmon_cpus_off);
		/* Publish tracked-off before removing the CPU from the park. */
		smp_wmb();
		cpumask_clear_cpu(cpu, &ptmon_cpus_parked);
	}

	if (ptmon_cluster_finish_stop(phase, ret)) {
		dsb(ish);
		sev();
		while (READ_ONCE(*phase) == PTMON_STOPPED)
			wfe();
		ops->cpu_off(mpidr);
	} else {
		dsb(ish);
		sev();
	}
restore:
	if (ops->cpu_restore)
		ops->cpu_restore(mpidr);
}

static int ptmon_power_off_cpus_locked(const struct cpumask *cpus)
{
	const struct spin_table_power_ops *ops = READ_ONCE(ptmon_power_ops);
	unsigned int cpu;
	int ret;

	if (!ops || !ops->cpu_stop || !ops->cpu_off || !ops->cpu_on ||
	    !apple_gl2_ptmon_active() || ptmon_abi_version < GL2_PT_ABI_V1_10)
		return -EOPNOTSUPP;
	if (cpumask_empty(cpus))
		return 0;

	for_each_cpu(cpu, cpus) {
		if (cpu >= GL2_PT_MAX_CPUS || cpu_online(cpu) ||
		    !ptmon_cluster_idle(cpu) ||
		    !cpumask_test_cpu(cpu, &ptmon_cpus_parked) ||
		    cpumask_test_cpu(cpu, &ptmon_cpus_unpark) ||
		    cpumask_test_cpu(cpu, &ptmon_cpus_off))
			return -EBUSY;
	}

	ret = ptmon_cluster_request(cpus, PTMON_HOLD, PTMON_HELD);
	if (!ret)
		ret = ptmon_cluster_request(cpus, PTMON_STOP, PTMON_STOPPED);

	/*
	 * Cancel unclaimed requests and release every committed core, even on
	 * partial failure. A CPU already in PREPARE_SLEEP owns its slot until
	 * it publishes whether it needs a reset or can still unpark.
	 */
	for_each_cpu(cpu, cpus)
		ptmon_cluster_release(&ptmon_cluster_phase[cpu]);
	dsb(ish);
	sev();
	return ret;
}

int apple_gl2_ptmon_power_off_cpus(const struct cpumask *cpus)
{
	lockdep_assert_cpus_held();
	return ptmon_power_off_cpus_locked(cpus);
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_power_off_cpus);

static void ptmon_cpu_hold(unsigned int cpu, u64 mpidr)
{
	const struct spin_table_power_ops *ops = READ_ONCE(ptmon_power_ops);
	u32 generation = 0;

	while (READ_ONCE(ptmon_hold_requested)) {
		u32 requested = READ_ONCE(ptmon_hold_generation);

		if (generation != requested) {
			int ret = (ops && ops->cpu_hold) ? ops->cpu_hold(mpidr) : 0;

			WRITE_ONCE(ptmon_hold_error[cpu], ret);
			generation = requested;
			smp_store_release(&ptmon_held_generation[cpu], generation);
			cpumask_set_cpu(cpu, &ptmon_cpus_held);
			dsb(ish);
			sev();
		}
		if (READ_ONCE(ptmon_stop_requested)) {
			if (ops && ops->cpu_stop)
				ops->cpu_stop(mpidr);
			/* Park this core in the monitor before powering it off */
			(void)ptmon_cpu_suspend_enter(0);
			cpumask_set_cpu(cpu, &ptmon_cpus_off);
			cpumask_clear_cpu(cpu, &ptmon_cpus_held);
			cpumask_clear_cpu(cpu, &ptmon_cpus_parked);
			dsb(ish);
			sev();

			while (!READ_ONCE(ptmon_stop_released) &&
			       !cpumask_test_cpu(cpu, &ptmon_cpus_early))
				wfe();
			ops->cpu_off(mpidr);
		}
		wfe();
	}

	if (ops && ops->cpu_restore)
		ops->cpu_restore(mpidr);
	cpumask_clear_cpu(cpu, &ptmon_cpus_held);
}

static bool ptmon_cpu_ops_can_disable(unsigned int cpu)
{
	return cpu != 0;
}

static int ptmon_cpu_ops_disable(unsigned int cpu)
{
	if (cpu == 0 || cpu >= GL2_PT_MAX_CPUS)
		return -EOPNOTSUPP;
	return 0;
}

static void ptmon_cpu_ops_die(unsigned int cpu)
{
	u64 mpidr = cpu_logical_map(cpu);

	if (cpu >= GL2_PT_MAX_CPUS) {
		while (1)
			wfe();
	}

	/*
	 * Ensure no user root stays pinned in TTBR0_EL1 on this CPU before
	 * advertising parked state to cpu_kill() in full page-table mode.
	 */
	cpu_set_reserved_ttbr0();
	cpumask_set_cpu(cpu, &ptmon_cpus_parked);
	dsb(ish);
	sev();

	while (!cpumask_test_cpu(cpu, &ptmon_cpus_unpark)) {
		if (READ_ONCE(ptmon_hib_park_requested)) {
			cpumask_set_cpu(cpu, &ptmon_cpus_hib_parked);
			/*
			 * Pair with ptmon_hib_park_abort_sync() clearing
			 * ptmon_hib_park_requested before scanning
			 * ptmon_cpus_hib_parked.
			 */
			smp_mb();
			if (!READ_ONCE(ptmon_hib_park_requested)) {
				cpumask_clear_cpu(cpu, &ptmon_cpus_hib_parked);
				dsb(ish);
				sev();
				continue;
			}
			cpumask_clear_cpu(cpu, &ptmon_cpus_parked);
			dsb(ish);
			sev();
			apple_gl2_ptmon_call(GL2_PT_OP_HIBERNATE_PARK, 0, 0, 0, 0, 0);
			/* Only reached if the monitor refused HIBERNATE_PARK. */
			cpumask_clear_cpu(cpu, &ptmon_cpus_hib_parked);
			cpumask_set_cpu(cpu, &ptmon_cpus_parked);
			dsb(ish);
			sev();
			while (READ_ONCE(ptmon_hib_park_requested))
				wfe();
			continue;
		}
		/* Pairs with the request publishing the power ops. */
		if (smp_load_acquire(&ptmon_cluster_phase[cpu]) == PTMON_HOLD) {
			ptmon_cluster_hold(cpu, mpidr);
			continue;
		}
		if (READ_ONCE(ptmon_hold_requested))
			ptmon_cpu_hold(cpu, mpidr);
		wfe();
	}

	cpumask_clear_cpu(cpu, &ptmon_cpus_unpark);
	cpumask_clear_cpu(cpu, &ptmon_cpus_parked);

	/*
	 * Core never lost power and remains armed under GXF: restore clean
	 * reserved TTBR0 + native TG0 and re-enter the VMSA-ready secondary
	 * startup path directly without disabling the MMU.
	 */
	local_daif_mask();
	cpu_set_reserved_ttbr0();
	cpu_set_mm_tg0(&init_mm);
	apple_gl2_ptmon_secondary_entry(&ptmon_boot_ctx[cpu]);
	unreachable();
}

static int ptmon_cpu_ops_kill(unsigned int cpu)
{
	u64 t0, deadline;

	if (cpu >= GL2_PT_MAX_CPUS)
		return -ERANGE;

	t0 = arch_timer_read_counter();
	deadline = ptmon_us_to_ticks(PTMON_WAIT_US);
	for (;;) {
		if (cpumask_test_cpu(cpu, &ptmon_cpus_parked)) {
			const struct spin_table_power_ops *ops = READ_ONCE(ptmon_power_ops);

			if (ops && ops->cpu_killed)
				ops->cpu_killed(cpu_logical_map(cpu));
			return 0;
		}
		if (arch_timer_read_counter() - t0 >= deadline)
			return -ETIMEDOUT;
		ptmon_wait_event();
	}
}
#else
int apple_gl2_ptmon_set_power_ops(const struct spin_table_power_ops *ops)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_set_power_ops);

int apple_gl2_ptmon_hold_parked(void) { return -EOPNOTSUPP; }
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_hold_parked);
void apple_gl2_ptmon_unhold_parked(void) {}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_unhold_parked);
int apple_gl2_ptmon_stop_parked(void) { return -EOPNOTSUPP; }
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_stop_parked);
void apple_gl2_ptmon_release_stopped(void) {}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_release_stopped);
void apple_gl2_ptmon_release_cpus(const struct cpumask *cpus) {}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_release_cpus);
void apple_gl2_ptmon_stop_finished(void) {}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_stop_finished);
bool apple_gl2_ptmon_cpu_tracked_off(unsigned int cpu) { return false; }
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_cpu_tracked_off);
void apple_gl2_ptmon_parked_mask(struct cpumask *dst)
{
	cpumask_clear(dst);
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_parked_mask);
int apple_gl2_ptmon_power_off_cpus(const struct cpumask *cpus)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(apple_gl2_ptmon_power_off_cpus);
#endif /* CONFIG_HOTPLUG_CPU */

#if defined(CONFIG_HIBERNATION) && defined(CONFIG_ARM64_16K_PAGES)
static_assert(GL2_PT_HIB_PBES_PER_PAGE == 1024U);
static_assert(GL2_PT_HIB_RANGES_PER_PAGE == 1024U);
static_assert(sizeof(struct gl2_pt_hib_restore_req) <= 2048U);
static_assert(2048U + GL2_PT_HIB_MAX_PBE_PAGES * sizeof(u64) <= 8192U);
static_assert(8192U + GL2_PT_HIB_MAX_RANGE_PAGES * sizeof(u64) <= PAGE_SIZE);

#define PTMON_HIB_HASH_BATCH_CAP \
	((u32)min_t(size_t, PAGE_SIZE / sizeof(struct gl2_pt_hib_hash_entry), \
		    GL2_PT_HIB_MAX_HASH_BATCH))

static struct page *ptmon_hib_snap_pages[GL2_PT_HIB_MAX_SNAP_PAGES];
static u32 ptmon_hib_snap_count;
static struct gl2_pt_hib_begin_req *ptmon_hib_begin_req;
static struct gl2_pt_hib_hash_entry *ptmon_hib_hash_batch;
static struct gl2_pt_hib_header *ptmon_hib_hdr_buf;
static u32 ptmon_hib_hash_cnt;
static u64 ptmon_hib_total_hashed;
static u64 ptmon_hib_hash_start_ticks;
static struct mm_struct *ptmon_hib_saved_mm;
static unsigned long ptmon_hib_save_next_pfn;
static u32 ptmon_hib_save_runs;
static bool ptmon_hib_save_has_pfn;
static bool ptmon_hib_snap_active;

static struct gl2_pt_hib_range *ptmon_hib_range_va[GL2_PT_HIB_MAX_RANGE_PAGES];
static u32 ptmon_hib_range_page_cnt;
static u32 ptmon_hib_range_cnt;
static struct gl2_pt_hib_pbe *ptmon_hib_pbe_va[GL2_PT_HIB_MAX_PBE_PAGES];

static void ptmon_hib_free_save_bufs(void)
{
	u32 i;

	for (i = 0; i < ptmon_hib_snap_count; i++) {
		if (ptmon_hib_snap_pages[i]) {
			memzero_explicit(page_address(ptmon_hib_snap_pages[i]),
					 PAGE_SIZE);
			__free_page(ptmon_hib_snap_pages[i]);
			ptmon_hib_snap_pages[i] = NULL;
		}
	}
	ptmon_hib_snap_count = 0;

	if (ptmon_hib_begin_req) {
		memzero_explicit(ptmon_hib_begin_req, PAGE_SIZE);
		free_page((unsigned long)ptmon_hib_begin_req);
		ptmon_hib_begin_req = NULL;
	}
	if (ptmon_hib_hash_batch) {
		memzero_explicit(ptmon_hib_hash_batch, PAGE_SIZE);
		free_page((unsigned long)ptmon_hib_hash_batch);
		ptmon_hib_hash_batch = NULL;
	}
	if (ptmon_hib_hdr_buf) {
		memzero_explicit(ptmon_hib_hdr_buf, PAGE_SIZE);
		free_page((unsigned long)ptmon_hib_hdr_buf);
		ptmon_hib_hdr_buf = NULL;
	}
}

static int ptmon_hib_alloc_save_bufs(void)
{
	u32 want, i;

	ptmon_hib_free_save_bufs();

	want = ptmon_hib_snap_max_pages ?
	       (u32)min_t(u64, ptmon_hib_snap_max_pages, GL2_PT_HIB_MAX_SNAP_PAGES) :
	       GL2_PT_HIB_MAX_SNAP_PAGES;
	if (!want)
		return -EINVAL;

	ptmon_hib_begin_req = (struct gl2_pt_hib_begin_req *)get_zeroed_page(GFP_KERNEL);
	ptmon_hib_hash_batch = (struct gl2_pt_hib_hash_entry *)get_zeroed_page(GFP_KERNEL);
	ptmon_hib_hdr_buf = (struct gl2_pt_hib_header *)get_zeroed_page(GFP_KERNEL);
	if (!ptmon_hib_begin_req || !ptmon_hib_hash_batch || !ptmon_hib_hdr_buf) {
		ptmon_hib_free_save_bufs();
		return -ENOMEM;
	}

	for (i = 0; i < want; i++) {
		ptmon_hib_snap_pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!ptmon_hib_snap_pages[i]) {
			ptmon_hib_snap_count = i;
			ptmon_hib_free_save_bufs();
			return -ENOMEM;
		}
	}
	ptmon_hib_snap_count = want;
	return 0;
}

static int ptmon_hib_check_sep_xart_floor(bool noblock)
{
	u64 floor = apple_gl2_ptmon_sep_rev_floor();
	u64 live_rev = 0;
	int rc;

	rc = noblock ? apple_sep_fv_xart_kind1_revision_noblock(&live_rev) :
		       apple_sep_fv_xart_kind1_revision(&live_rev);
	if (rc) {
		if (!floor)
			return 0;
		pr_err("hibernate: SEP xART kind-1 revision unavailable (%d) with active GL2 floor (%llu); refusing snapshot\n",
		       rc, floor);
		return rc;
	}
	/*
	 * On fresh installs with SEP xART attached prior to any fTPM NV
	 * export, Stage 2 seeds GL2's sep_rev_floor to the boot live_rev, so
	 * live_rev == floor (> 0) and S4 is permitted until SEP xART advances.
	 * A zero floor only occurs when xART was absent at boot.
	 */
	if (live_rev != floor) {
		pr_err("hibernate: SEP xART kind-1 revision (%llu) differs from GL2 floor (%llu); persist fTPM NV before hibernating\n",
		       live_rev, floor);
		return -ESTALE;
	}
	return 0;
}

static int ptmon_hib_pm_notify(struct notifier_block *nb, unsigned long action,
			       void *unused)
{
	int rc;

	switch (action) {
	case PM_HIBERNATION_PREPARE:
		rc = ptmon_hib_check_sep_xart_floor(false);
		if (rc)
			return notifier_from_errno(rc);
		if (ptmon_hib_alloc_save_bufs()) {
			pr_err("hibernate: failed to pre-allocate monitor snapshot buffers\n");
			return notifier_from_errno(-ENOMEM);
		}
		return NOTIFY_OK;
	case PM_POST_HIBERNATION:
		ptmon_hib_free_save_bufs();
		return NOTIFY_OK;
	default:
		return NOTIFY_DONE;
	}
}

static struct notifier_block ptmon_hib_pm_nb = {
	.notifier_call = ptmon_hib_pm_notify,
};

static int ptmon_hib_flush_hash_batch(void)
{
	struct apple_gl2_ret ret;

	if (!ptmon_hib_hash_cnt)
		return 0;

	dsb(ishst);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_HIBERNATE_HASH,
				   virt_to_phys(ptmon_hib_hash_batch),
				   ptmon_hib_hash_cnt, 0, 0, 0);
	ptmon_hib_hash_cnt = 0;
	if (ret.rc < 0) {
		pr_err("hibernate: HIBERNATE_HASH failed (%lld)\n", ret.rc);
		return (int)ret.rc;
	}
	ptmon_hib_total_hashed = ret.val;
	return 0;
}

static void ptmon_hib_restore_user_mm(void)
{
	struct mm_struct *mm = ptmon_hib_saved_mm;

	ptmon_hib_saved_mm = NULL;
	if (mm && mm != &init_mm) {
		cpu_set_mm_tg0(mm);
		if (!system_uses_ttbr0_pan())
			cpu_switch_mm(mm->pgd, mm);
	}
}

static int ptmon_hibernate_cpu_disable(int sleep_cpu);

static int ptmon_hibernate_snapshot_begin(void)
{
	struct mm_struct *mm = current->active_mm;
	struct apple_gl2_ret ret;
	int rc;
	u32 i;

	rc = ptmon_hib_check_sep_xart_floor(true);
	if (rc)
		return rc;

	if (!ptmon_hib_snap_count || !ptmon_hib_begin_req ||
	    !ptmon_hib_hash_batch || !ptmon_hib_hdr_buf) {
		pr_err("hibernate: pre-allocated snapshot buffers unavailable\n");
		return -ENOMEM;
	}

	rc = ptmon_hibernate_cpu_disable(raw_smp_processor_id());
	if (rc)
		return rc;

	/*
	 * Detach CPU 0 to reserved_pg_dir with native 16 KiB TG0 before
	 * snapshotting monitor state and keep it detached across page copy
	 * and hashing so no user root is pinned or touched until hashing ends.
	 */
	ptmon_hib_saved_mm = mm;
	cpu_set_mm_tg0(&init_mm);
	cpu_set_reserved_ttbr0();

	ptmon_hib_hash_cnt = 0;
	ptmon_hib_total_hashed = 0;
	ptmon_hib_save_next_pfn = 0;
	ptmon_hib_save_runs = 0;
	ptmon_hib_save_has_pfn = false;
	memset(ptmon_hib_begin_req, 0, sizeof(*ptmon_hib_begin_req));
	ptmon_hib_begin_req->snap_page_count = ptmon_hib_snap_count;
	for (i = 0; i < ptmon_hib_snap_count; i++)
		ptmon_hib_begin_req->snap_pages[i] =
			page_to_phys(ptmon_hib_snap_pages[i]);
	dsb(ishst);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_HIBERNATE_BEGIN,
				   virt_to_phys(ptmon_hib_begin_req),
				   0, 0, 0, 0);
	if (ret.rc < 0) {
		ptmon_hib_restore_user_mm();
		pr_err("hibernate: HIBERNATE_BEGIN failed (%lld)\n", ret.rc);
		return (int)ret.rc;
	}

	ptmon_hib_snap_active = true;
	pr_info("hibernate: HIBERNATE_BEGIN snapshot=%llu bytes (%u pages)\n",
		ret.val, ptmon_hib_snap_count);
	ptmon_hib_hash_start_ticks = arch_timer_read_counter();
	return 0;
}

static int ptmon_hibernate_snapshot_hash_page(unsigned long orig_pfn,
					      unsigned long data_pfn)
{
	if (!ptmon_hib_hash_batch)
		return -ENOMEM;

	if (!ptmon_hib_save_has_pfn || orig_pfn != ptmon_hib_save_next_pfn) {
		if (ptmon_hib_save_runs >=
		    GL2_PT_HIB_MAX_RANGE_PAGES * GL2_PT_HIB_RANGES_PER_PAGE) {
			pr_err("hibernate: snapshot PFN fragmentation (%u+ runs) exceeds restore range table limit (%zu)\n",
			       ptmon_hib_save_runs + 1U,
			       (size_t)(GL2_PT_HIB_MAX_RANGE_PAGES *
					GL2_PT_HIB_RANGES_PER_PAGE));
			return -E2BIG;
		}
		ptmon_hib_save_runs++;
	}
	ptmon_hib_save_next_pfn = orig_pfn + 1UL;
	ptmon_hib_save_has_pfn = true;

	ptmon_hib_hash_batch[ptmon_hib_hash_cnt].orig_pa = PFN_PHYS(orig_pfn);
	ptmon_hib_hash_batch[ptmon_hib_hash_cnt].data_pa =
		data_pfn ? PFN_PHYS(data_pfn) : 0ULL;
	ptmon_hib_hash_cnt++;

	if (ptmon_hib_hash_cnt == PTMON_HIB_HASH_BATCH_CAP)
		return ptmon_hib_flush_hash_batch();
	return 0;
}

static int ptmon_hibernate_snapshot_hash_end(void)
{
	int ret = ptmon_hib_flush_hash_batch();

	if (ret)
		return ret;
	if (ptmon_hib_total_hashed) {
		u64 dt = arch_timer_read_counter() - ptmon_hib_hash_start_ticks;
		u64 freq = arch_timer_get_cntfrq();
		u64 ms = freq ? div64_u64(dt * 1000ULL, freq) : 0;
		u64 bytes = ptmon_hib_total_hashed << PAGE_SHIFT;
		u64 mibs = (ms > 0) ? div64_u64((bytes >> 20) * 1000ULL, ms) : 0;

		pr_info("hibernate: HIBERNATE_HASH done: %llu pages (%llu MiB, %u runs) in %llu ms (%llu MiB/s)\n",
			ptmon_hib_total_hashed, bytes >> 20, ptmon_hib_save_runs,
			ms, mibs);
	}
	return 0;
}

struct ptmon_hib_finalize_ctx {
	phys_addr_t hdr_pa;
	u64 flags;
	s64 rc;
};

static void ptmon_hib_finalize_cpu0(void *info)
{
	struct ptmon_hib_finalize_ctx *ctx = info;
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_HIBERNATE_FINALIZE,
				   ctx->hdr_pa, ctx->flags, 0, 0, 0);
	ctx->rc = ret.rc;
}

static void ptmon_hibernate_snapshot_abort(void)
{
	struct ptmon_hib_finalize_ctx ctx = {
		.hdr_pa = 0,
		.flags = 1,
		.rc = 0,
	};

	ptmon_hib_hash_cnt = 0;
	ptmon_hib_total_hashed = 0;
	ptmon_hib_save_next_pfn = 0;
	ptmon_hib_save_runs = 0;
	ptmon_hib_save_has_pfn = false;

	if (ptmon_hib_snap_active) {
		if (raw_smp_processor_id() == 0)
			ptmon_hib_finalize_cpu0(&ctx);
		else if (!irqs_disabled())
			(void)smp_call_function_single(0,
						       ptmon_hib_finalize_cpu0,
						       &ctx, 1);
		ptmon_hib_snap_active = false;
	}

	ptmon_hib_restore_user_mm();
}

static u32 ptmon_hib_hdr_size(void)
{
	if ((ptmon_features & GL2_PT_FEAT_FTPM_NV) ||
	    ptmon_abi_version >= GL2_PT_ABI_V1_19)
		return sizeof(struct gl2_pt_hib_header);
	return GL2_PT_HIB_HDR_V1_18_SIZE;
}

static int ptmon_hibernate_snapshot_finalize(void *hdr_buf, size_t max_len,
					     u32 *len_out,
					     phys_addr_t target_ttbr1,
					     u64 reenter_va,
					     phys_addr_t reserved_ttbr0,
					     u64 boot_layout)
{
	struct ptmon_hib_finalize_ctx ctx;
	u32 hdr_sz = ptmon_hib_hdr_size();
	int smp_ret;

	if (!hdr_buf || !len_out || max_len < hdr_sz) {
		ptmon_hibernate_snapshot_abort();
		return -EOVERFLOW;
	}
	if (!ptmon_hib_hdr_buf) {
		ptmon_hibernate_snapshot_abort();
		return -ENOMEM;
	}

	memset(ptmon_hib_hdr_buf, 0, sizeof(*ptmon_hib_hdr_buf));
	ptmon_hib_hdr_buf->target_ttbr1 = (u64)target_ttbr1;
	ptmon_hib_hdr_buf->reenter_va = reenter_va;
	ptmon_hib_hdr_buf->reserved_ttbr0 = (u64)reserved_ttbr0;
	ptmon_hib_hdr_buf->boot_layout = boot_layout;
	dsb(ishst);

	ctx.hdr_pa = virt_to_phys(ptmon_hib_hdr_buf);
	ctx.flags = 0;
	ctx.rc = -EIO;
	if (raw_smp_processor_id() == 0) {
		ptmon_hib_finalize_cpu0(&ctx);
		smp_ret = 0;
	} else if (irqs_disabled()) {
		smp_ret = -EINVAL;
	} else {
		smp_ret = smp_call_function_single(0, ptmon_hib_finalize_cpu0, &ctx, 1);
	}
	if (smp_ret) {
		ptmon_hibernate_snapshot_abort();
		pr_err("hibernate: failed to dispatch HIBERNATE_FINALIZE on CPU 0 (%d)\n",
		       smp_ret);
		return smp_ret;
	}
	if (ctx.rc < 0) {
		ptmon_hibernate_snapshot_abort();
		pr_err("hibernate: HIBERNATE_FINALIZE failed (%lld)\n", ctx.rc);
		return (int)ctx.rc;
	}
	ptmon_hib_snap_active = false;
	ptmon_hib_restore_user_mm();

	memcpy(hdr_buf, ptmon_hib_hdr_buf, hdr_sz);
	*len_out = hdr_sz;
	pr_info("hibernate: HIBERNATE_FINALIZE ok (pages=%llu snap=%llu bytes hdr=%u B)\n",
		ptmon_hib_hdr_buf->page_count, ptmon_hib_hdr_buf->snap_bytes,
		hdr_sz);
	return 0;
}

static void ptmon_hib_reset_restore_state(u32 pbe_pages_alloc)
{
	u32 i;

	for (i = 0; i < pbe_pages_alloc && i < GL2_PT_HIB_MAX_PBE_PAGES; i++) {
		if (ptmon_hib_pbe_va[i])
			memzero_explicit(ptmon_hib_pbe_va[i], PAGE_SIZE);
	}
	for (i = 0; i < ptmon_hib_range_page_cnt &&
	     i < GL2_PT_HIB_MAX_RANGE_PAGES; i++) {
		if (ptmon_hib_range_va[i])
			memzero_explicit(ptmon_hib_range_va[i], PAGE_SIZE);
	}
	ptmon_hib_range_cnt = 0;
	ptmon_hib_range_page_cnt = 0;
	memset(ptmon_hib_range_va, 0, sizeof(ptmon_hib_range_va));
	memset(ptmon_hib_pbe_va, 0, sizeof(ptmon_hib_pbe_va));
}

static int ptmon_hibernate_image_ranges_begin(void)
{
	ptmon_hib_range_page_cnt = 0;
	ptmon_hib_range_cnt = 0;
	memset(ptmon_hib_range_va, 0, sizeof(ptmon_hib_range_va));
	memset(ptmon_hib_pbe_va, 0, sizeof(ptmon_hib_pbe_va));
	return 0;
}

static int ptmon_hibernate_image_range(unsigned long start_pfn,
				       unsigned long nr_pages)
{
	u32 pg = ptmon_hib_range_cnt >> 10;
	u32 slot = ptmon_hib_range_cnt & 1023U;

	if (pg >= GL2_PT_HIB_MAX_RANGE_PAGES) {
		pr_err("hibernate: image range table full (%u runs)\n",
		       ptmon_hib_range_cnt);
		ptmon_hib_reset_restore_state(0);
		return -E2BIG;
	}

	if (pg >= ptmon_hib_range_page_cnt) {
		struct gl2_pt_hib_range *p =
			(struct gl2_pt_hib_range *)get_safe_page(GFP_ATOMIC);

		if (!p) {
			ptmon_hib_reset_restore_state(0);
			return -ENOMEM;
		}
		ptmon_hib_range_va[ptmon_hib_range_page_cnt++] = p;
	}

	ptmon_hib_range_va[pg][slot].start_pa = PFN_PHYS(start_pfn);
	ptmon_hib_range_va[pg][slot].nr_pages = nr_pages;
	ptmon_hib_range_cnt++;
	return 0;
}

#ifdef CONFIG_HOTPLUG_CPU
static void ptmon_hib_park_abort_sync(const struct cpumask *parked)
{
	struct apple_gl2_ret ret;
	u64 t0, deadline, mask = 0;
	bool have_mask = false;
	unsigned int cpu;

	WRITE_ONCE(ptmon_hib_park_requested, false);
	dsb(ish);
	sev();

	t0 = arch_timer_read_counter();
	deadline = ptmon_us_to_ticks(PTMON_WAIT_US);
	for (;;) {
		bool settled = true;

		ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS,
					   GL2_PT_CAP_HIB_PARKED_MASK,
					   0, 0, 0, 0);
		if (!ret.rc) {
			have_mask = true;
			mask = ret.val;
		}

		for_each_cpu(cpu, parked) {
			if (have_mask && (mask & BIT_ULL(cpu)))
				continue;
			if (cpumask_test_cpu(cpu, &ptmon_cpus_parked) &&
			    !cpumask_test_cpu(cpu, &ptmon_cpus_hib_parked))
				continue;
			settled = false;
			break;
		}
		if (settled || arch_timer_read_counter() - t0 >= deadline)
			break;
		ptmon_wait_event();
	}

	if (have_mask) {
		for_each_cpu(cpu, parked) {
			if (mask & BIT_ULL(cpu)) {
				cpumask_clear_cpu(cpu, &ptmon_cpus_parked);
				cpumask_set_cpu(cpu, &ptmon_cpus_hib_parked);
			} else if (cpumask_test_cpu(cpu, &ptmon_cpus_parked)) {
				cpumask_clear_cpu(cpu, &ptmon_cpus_hib_parked);
			}
		}
	}
	/* Order cpumask reconciliation before abort recovery wakes CPUs. */
	smp_wmb();
}
#endif

static int ptmon_hibernate_cpu_disable(int sleep_cpu)
{
#ifdef CONFIG_HOTPLUG_CPU
	struct cpumask parked;
	struct apple_gl2_ret ret;
	u64 expected_mask = 0, t0, deadline;
	unsigned int cpu;

	if (sleep_cpu != 0) {
		pr_err("hibernate: mediated restore requires CPU 0 (got CPU %d)\n",
		       sleep_cpu);
		return -EOPNOTSUPP;
	}

	cpumask_copy(&parked, &ptmon_cpus_parked);
	if (cpumask_empty(&parked))
		return 0;

	for_each_cpu(cpu, &parked) {
		if (cpu >= GL2_PT_MAX_CPUS)
			return -ERANGE;
		expected_mask |= BIT_ULL(cpu);
	}

	/*
	 * Move every parked secondary CPU out of kernel RAM into the immutable
	 * GL2 monitor hibernation pen (mon_hib_ttbr1) before HIBERNATE_RESTORE
	 * overwrites RAM. Avoids SoC cluster power-down outside S2R and makes
	 * both restore and abort recovery instant and coherent.
	 */
	WRITE_ONCE(ptmon_hib_park_requested, true);
	dsb(ish);
	sev();

	t0 = arch_timer_read_counter();
	deadline = ptmon_us_to_ticks(PTMON_WAIT_US);
	for (;;) {
		ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS,
					   GL2_PT_CAP_HIB_PARKED_MASK,
					   0, 0, 0, 0);
		if (ret.rc < 0) {
			ptmon_hib_park_abort_sync(&parked);
			pr_err("hibernate: GET_CAPS(HIB_PARKED_MASK) failed (%lld)\n",
			       ret.rc);
			return (int)ret.rc;
		}
		if ((ret.val & expected_mask) == expected_mask)
			break;
		if (arch_timer_read_counter() - t0 >= deadline) {
			ptmon_hib_park_abort_sync(&parked);
			pr_err("hibernate: CPUs %*pbl did not enter GL2 HIBERNATE_PARK (mask=%#llx want=%#llx)\n",
			       cpumask_pr_args(&parked), ret.val, expected_mask);
			return -ETIMEDOUT;
		}
		ptmon_wait_event();
	}

	WRITE_ONCE(ptmon_hib_park_requested, false);
	/* Order clearing the request before restore or abort recovery wakes CPUs. */
	smp_wmb();
	return 0;
#else
	return sleep_cpu == 0 ? 0 : -EOPNOTSUPP;
#endif
}

static inline struct gl2_pt_hib_pbe *ptmon_hib_pbe_at(u32 idx)
{
	return &ptmon_hib_pbe_va[idx >> 10][idx & 1023U];
}

static void ptmon_hib_pbe_sift(u32 root, u32 end)
{
	struct gl2_pt_hib_pbe tmp = *ptmon_hib_pbe_at(root);

	while (true) {
		u32 child = (root << 1) + 1U;
		struct gl2_pt_hib_pbe *cp;

		if (child >= end)
			break;
		if (child + 1U < end &&
		    ptmon_hib_pbe_at(child)->dst_pa <
		    ptmon_hib_pbe_at(child + 1U)->dst_pa)
			child++;
		cp = ptmon_hib_pbe_at(child);
		if (tmp.dst_pa >= cp->dst_pa)
			break;
		*ptmon_hib_pbe_at(root) = *cp;
		root = child;
	}
	*ptmon_hib_pbe_at(root) = tmp;
}

static void ptmon_hib_sort_pbes(u32 count)
{
	u32 i;

	if (count < 2U)
		return;
	for (i = count >> 1; i > 0U; i--)
		ptmon_hib_pbe_sift(i - 1U, count);
	for (i = count - 1U; i > 0U; i--) {
		struct gl2_pt_hib_pbe *a = ptmon_hib_pbe_at(0);
		struct gl2_pt_hib_pbe *b = ptmon_hib_pbe_at(i);
		struct gl2_pt_hib_pbe t = *a;

		*a = *b;
		*b = t;
		ptmon_hib_pbe_sift(0, i);
	}
}

struct ptmon_hib_restore_tail {
	u64 pbe_pages_pa;
	u32 pbe_page_count;
	u32 pbe_count;
	u64 range_pages_pa;
	u32 range_page_count;
	u32 range_count;
};

static_assert(sizeof(struct ptmon_hib_restore_tail) ==
	      sizeof(struct gl2_pt_hib_restore_req) -
	      sizeof(struct gl2_pt_hib_header));

static int ptmon_hibernate_restore(const void *hdr_buf, u32 hdr_len,
				   struct pbe *pblist)
{
	u8 *req_page = NULL;
	struct ptmon_hib_restore_tail *tail;
	u64 *pbe_pa_list, *range_pa_list;
	struct pbe *pbe;
	struct apple_gl2_ret ret;
	u32 hdr_sz = ptmon_hib_hdr_size();
	u32 pbe_count = 0, pbe_page_count, pbe_alloc = 0, i;
	int err;

	if (!hdr_buf || hdr_len != hdr_sz ||
	    !ptmon_hib_range_cnt || !ptmon_hib_range_page_cnt) {
		err = -EINVAL;
		goto err_clean;
	}

	for (pbe = pblist; pbe; pbe = pbe->next) {
		pbe_count++;
		if (pbe_count > GL2_PT_HIB_MAX_PBE_PAGES * GL2_PT_HIB_PBES_PER_PAGE) {
			pr_err("hibernate: PBE count exceeds limit (%u)\n", pbe_count);
			err = -E2BIG;
			goto err_clean;
		}
	}

	pbe_page_count = DIV_ROUND_UP(pbe_count, GL2_PT_HIB_PBES_PER_PAGE);
	req_page = (u8 *)get_safe_page(GFP_ATOMIC);
	if (!req_page) {
		err = -ENOMEM;
		goto err_clean;
	}

	tail = (struct ptmon_hib_restore_tail *)(req_page + hdr_sz);
	pbe_pa_list = (u64 *)(req_page + 2048U);
	range_pa_list = (u64 *)(req_page + 8192U);

	for (i = 0; i < pbe_page_count; i++) {
		ptmon_hib_pbe_va[i] =
			(struct gl2_pt_hib_pbe *)get_safe_page(GFP_ATOMIC);
		if (!ptmon_hib_pbe_va[i]) {
			err = -ENOMEM;
			goto err_clean;
		}
		pbe_alloc = i + 1U;
		pbe_pa_list[i] = virt_to_phys(ptmon_hib_pbe_va[i]);
	}

	i = 0;
	for (pbe = pblist; pbe; pbe = pbe->next) {
		struct gl2_pt_hib_pbe *dst = ptmon_hib_pbe_at(i++);

		dst->dst_pa = virt_to_phys(pbe->orig_address);
		dst->src_pa = virt_to_phys(pbe->address);
	}
	ptmon_hib_sort_pbes(pbe_count);

	for (i = 0; i < ptmon_hib_range_page_cnt; i++)
		range_pa_list[i] = virt_to_phys(ptmon_hib_range_va[i]);

	memcpy(req_page, hdr_buf, hdr_sz);
	tail->pbe_pages_pa = pbe_page_count ? virt_to_phys(pbe_pa_list) : 0ULL;
	tail->pbe_page_count = pbe_page_count;
	tail->pbe_count = pbe_count;
	tail->range_pages_pa = virt_to_phys(range_pa_list);
	tail->range_page_count = ptmon_hib_range_page_cnt;
	tail->range_count = ptmon_hib_range_cnt;
	dsb(ishst);

	pr_info("hibernate: HIBERNATE_RESTORE ranges=%u (%u pg) pbes=%u (%u pg) hdr=%u B\n",
		ptmon_hib_range_cnt, ptmon_hib_range_page_cnt,
		pbe_count, pbe_page_count, hdr_sz);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_HIBERNATE_RESTORE,
				   virt_to_phys(req_page), 0, 0, 0, 0);
	pr_err("hibernate: HIBERNATE_RESTORE refused (%lld)\n", ret.rc);
	err = ret.rc < 0 ? (int)ret.rc : -EIO;

err_clean:
	if (req_page)
		memzero_explicit(req_page, PAGE_SIZE);
	ptmon_hib_reset_restore_state(pbe_alloc);
	return err;
}

static void ptmon_hibernate_restored(void)
{
	struct apple_gl2_ret ping;
	u64 gxf_cfg;
#ifdef CONFIG_HOTPLUG_CPU
	struct apple_gl2_ret ret;
	cpumask_t prev_hib_parked;
	bool hib_parked_ok;
	u64 hib_parked = 0;
	unsigned int i;
#endif

	ptmon_hib_snap_active = false;
	ptmon_hib_saved_mm = NULL;
	ptmon_hib_hash_cnt = 0;
	ptmon_hib_total_hashed = 0;
	ptmon_hib_save_next_pfn = 0;
	ptmon_hib_save_runs = 0;
	ptmon_hib_save_has_pfn = false;
	ptmon_hib_range_cnt = 0;
	ptmon_hib_range_page_cnt = 0;
	memset(ptmon_hib_range_va, 0, sizeof(ptmon_hib_range_va));
	memset(ptmon_hib_pbe_va, 0, sizeof(ptmon_hib_pbe_va));

#ifdef CONFIG_HOTPLUG_CPU
	cpumask_copy(&prev_hib_parked, &ptmon_cpus_hib_parked);
	WRITE_ONCE(ptmon_hib_park_requested, false);
	WRITE_ONCE(ptmon_hold_requested, false);
	WRITE_ONCE(ptmon_stop_requested, false);
	WRITE_ONCE(ptmon_stop_released, false);
	cpumask_clear(&ptmon_cpus_early);
	cpumask_clear(&ptmon_cpus_hib_parked);
	cpumask_clear(&ptmon_cpus_held);
	cpumask_clear(&ptmon_cpus_unpark);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS,
				   GL2_PT_CAP_HIB_PARKED_MASK,
				   0, 0, 0, 0);
	hib_parked_ok = !ret.rc;
	if (hib_parked_ok)
		hib_parked = ret.val;

	for_each_present_cpu(i) {
		if (i == 0 || i >= GL2_PT_MAX_CPUS)
			continue;
		if ((hib_parked & BIT_ULL(i)) ||
		    (!hib_parked_ok &&
		     cpumask_test_cpu(i, &prev_hib_parked))) {
			cpumask_clear_cpu(i, &ptmon_cpus_off);
			cpumask_set_cpu(i, &ptmon_cpus_hib_parked);
		} else if (cpumask_test_cpu(i, &ptmon_cpus_parked)) {
			cpumask_set_cpu(i, &ptmon_cpus_off);
		}
	}
	cpumask_clear(&ptmon_cpus_parked);
	for (i = 0; i < GL2_PT_MAX_CPUS; i++)
		WRITE_ONCE(ptmon_cluster_phase[i], PTMON_IDLE);
#endif
	ptmon_record_cpu_vmsa(read_sysreg(ttbr0_el1), read_sysreg(tcr_el1));
	gxf_cfg = read_sysreg_s(SYS_APPLE_GXF_CONFIG);
	ping = apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, 0, 0);
	if (ping.rc != GL2_FTPM_PING_MAGIC || !ptmon_gxf_config_valid(gxf_cfg)) {
		if (ptmon_mode == GL2_PT_MODE_FULL)
			panic("apple_gl2_ptmon: CPU0 hibernate restore GXF verification failed (gxf_cfg=%#llx want=%#llx ping=%#llx)",
			      gxf_cfg, ptmon_expected_gxf_mask(), ping.rc);
		pr_err("hibernate: CPU0 restore GXF verification failed (gxf_cfg=%#llx want=%#llx ping=%#llx)\n",
		       gxf_cfg, ptmon_expected_gxf_mask(), ping.rc);
	}
}

static int __init apple_gl2_ptmon_hib_init(void)
{
	if (!apple_gl2_ptmon_active() ||
	    !arm64_vmsa_has_cap(ARM64_VMSA_CAP_MEDIATED_HIBERNATE))
		return 0;

	return register_pm_notifier(&ptmon_hib_pm_nb);
}
late_initcall(apple_gl2_ptmon_hib_init);
#endif /* CONFIG_HIBERNATION && CONFIG_ARM64_16K_PAGES */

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

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (ptmon_late_adopt_pending && !apple_gl2_ptmon_active()) {
		pr_info("CPU%u: deferred until late adoption (apple_gl2_ptmon.adopt=late)\n",
			cpu);
		return -EAGAIN;
	}
	if (ptmon_max_secondaries >= 0 &&
	    cpu > (unsigned int)ptmon_max_secondaries) {
		pr_info("CPU%u: skipped by apple_gl2_ptmon.max_secondaries=%d\n",
			cpu, ptmon_max_secondaries);
		return -EPERM;
	}
#endif

	if (!apple_gl2_ptmon_active()) {
		pr_err("CPU%u: GL2 monitor is not active; cannot start secondary\n",
		       cpu);
		return -ENODEV;
	}
	if (cpu >= GL2_PT_MAX_CPUS || !READ_ONCE(ptmon_start_req_prepared[cpu]))
		return -EINVAL;

#ifdef CONFIG_HOTPLUG_CPU
	/* A timed-out cluster stop can still be committing to reset. */
	if (!ptmon_cluster_idle(cpu))
		return -EBUSY;
	if (cpumask_test_cpu(cpu, &ptmon_cpus_parked)) {
		cpumask_set_cpu(cpu, &ptmon_cpus_unpark);
		dsb(ish);
		sev();
		return 0;
	}

	if (cpumask_test_cpu(cpu, &ptmon_cpus_hib_parked)) {
		ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_CPU_START, cpu,
					   __pa_symbol(&ptmon_start_reqs[cpu]),
					   0, 0, 0);
		if (unlikely(ret.rc < 0))
			ptmon_log_cpu_reset_diag(cpu, "hib-park SET_CPU_START failed");
		return (int)ret.rc;
	}

	if (cpumask_test_cpu(cpu, &ptmon_cpus_off)) {
		const struct spin_table_power_ops *ops = READ_ONCE(ptmon_power_ops);
		u64 mpidr = cpu_logical_map(cpu);
		int rc;

		if (!ops || !ops->cpu_on)
			return -EOPNOTSUPP;
		/* Do not leave a live start request if cluster power-up fails. */
		if (ops->cluster_on) {
			rc = ops->cluster_on(mpidr);
			if (rc)
				return rc;
		}
		ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_CPU_START, cpu,
					   __pa_symbol(&ptmon_start_reqs[cpu]),
					   0, 0, 0);
		if (unlikely(ret.rc < 0)) {
			ptmon_log_cpu_reset_diag(cpu, "wake SET_CPU_START failed");
			return (int)ret.rc;
		}
		rc = ops->cpu_on(mpidr);
		if (rc)
			return rc;
		dsb(ish);
		sev();
		return 0;
	}
#endif

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_CPU_START, cpu,
				   __pa_symbol(&ptmon_start_reqs[cpu]),
				   0, 0, 0);
	if (unlikely(ret.rc < 0))
		ptmon_log_cpu_reset_diag(cpu, "SET_CPU_START failed");
	return (int)ret.rc;
}

static void ptmon_cpu_ops_postboot(void)
{
	unsigned int cpu = smp_processor_id();

	ptmon_record_cpu_vmsa(read_sysreg(ttbr0_el1), read_sysreg(tcr_el1));

#ifdef CONFIG_HOTPLUG_CPU
	if (cpumask_test_and_clear_cpu(cpu, &ptmon_cpus_hib_parked)) {
		struct apple_gl2_ret ping = apple_gl2_call(GL2_FTPM_OP_PING,
							   0, 0, 0, 0, 0);
		u64 gxf_cfg = read_sysreg_s(SYS_APPLE_GXF_CONFIG);

		if (ping.rc != GL2_FTPM_PING_MAGIC ||
		    !ptmon_gxf_config_valid(gxf_cfg)) {
			if (ptmon_mode == GL2_PT_MODE_FULL)
				panic("apple_gl2_ptmon: CPU%u hib-park wake verification failed (gxf_cfg=%#llx want=%#llx ping=%#llx)",
				      cpu, gxf_cfg, ptmon_expected_gxf_mask(),
				      ping.rc);
			pr_err("CPU%u: hib-park wake verification failed (gxf_cfg=%#llx want=%#llx ping=%#llx)\n",
			       cpu, gxf_cfg, ptmon_expected_gxf_mask(), ping.rc);
		}
		return;
	}
	if (cpumask_test_and_clear_cpu(cpu, &ptmon_cpus_off)) {
		const struct spin_table_power_ops *ops = READ_ONCE(ptmon_power_ops);

		arm64_impdef_cpu_reset_restore();
		if (ops && ops->cpu_restore)
			ops->cpu_restore(read_cpuid_mpidr() & MPIDR_HWID_BITMASK);
		ptmon_record_wake_status(cpu, "secondary wake");
		return;
	}
#endif

	{
		struct apple_gl2_ret ping = apple_gl2_call(GL2_FTPM_OP_PING,
							   0, 0, 0, 0, 0);
		u64 gxf_cfg = read_sysreg_s(SYS_APPLE_GXF_CONFIG);

		if (ping.rc != GL2_FTPM_PING_MAGIC ||
		    !ptmon_gxf_config_valid(gxf_cfg)) {
			if (ptmon_mode == GL2_PT_MODE_FULL)
				panic("apple_gl2_ptmon: CPU%u armed secondary GL2 verification failed (gxf_cfg=%#llx want=%#llx ping=%#llx)",
				      cpu, gxf_cfg, ptmon_expected_gxf_mask(),
				      ping.rc);
			pr_err("CPU%u: armed secondary GL2 verification failed (gxf_cfg=%#llx want=%#llx ping=%#llx)\n",
			       cpu, gxf_cfg, ptmon_expected_gxf_mask(), ping.rc);
		}
	}
}

const struct cpu_operations apple_gl2_ptmon_cpu_ops = {
	.name		= "aurora,gl2-ptmon",
	.cpu_init	= ptmon_cpu_ops_init,
	.cpu_prepare	= ptmon_cpu_ops_prepare,
	.cpu_boot	= ptmon_cpu_ops_boot,
	.cpu_postboot	= ptmon_cpu_ops_postboot,
#ifdef CONFIG_HOTPLUG_CPU
	.cpu_can_disable = ptmon_cpu_ops_can_disable,
	.cpu_disable	= ptmon_cpu_ops_disable,
	.cpu_die	= ptmon_cpu_ops_die,
	.cpu_kill	= ptmon_cpu_ops_kill,
#endif
};

/* --- Blocked-register trap decoder and post-arm readback self-check --- */

struct ptmon_sysreg_entry {
	u32 encoding;
	const char *name;
};

static const struct ptmon_sysreg_entry ptmon_blocked_sysregs[] = {
	{ SYS_APPLE_SPRR_CONFIG,	"SYS_APPLE_SPRR_CONFIG" },
	{ SYS_APPLE_GXF_CONFIG,		"SYS_APPLE_GXF_CONFIG" },
	{ SYS_APPLE_SPRR_USER,		"SYS_APPLE_SPRR_USER" },
	{ SYS_APPLE_SPRR_KERNEL,	"SYS_APPLE_SPRR_KERNEL" },
	{ SYS_APPLE_SPRR_UMASK0,	"SYS_APPLE_SPRR_UMASK0" },
	{ SYS_APPLE_GXF_STATUS,		"SYS_APPLE_GXF_STATUS" },
	{ SYS_APPLE_GXF_ENTER,		"SYS_APPLE_GXF_ENTER" },
	{ SYS_APPLE_GXF_ABORT,		"SYS_APPLE_GXF_ABORT" },
	{ SYS_APPLE_VBAR_GL1,		"SYS_APPLE_VBAR_GL1" },
	{ sys_reg(3, 0, 1, 0, 0),	"SCTLR_EL1" },
	{ sys_reg(3, 4, 1, 0, 0),	"SCTLR_EL2" },
	{ sys_reg(3, 0, 2, 0, 0),	"TTBR0_EL1" },
	{ sys_reg(3, 0, 2, 0, 1),	"TTBR1_EL1" },
	{ sys_reg(3, 4, 2, 0, 0),	"TTBR0_EL2" },
	{ sys_reg(3, 4, 2, 0, 1),	"TTBR1_EL2" },
	{ sys_reg(3, 0, 2, 0, 2),	"TCR_EL1" },
	{ sys_reg(3, 4, 2, 0, 2),	"TCR_EL2" },
	{ sys_reg(3, 0, 2, 0, 3),	"TCR2_EL1" },
	{ sys_reg(3, 4, 2, 0, 3),	"TCR2_EL2" },
	{ sys_reg(3, 0, 10, 2, 0),	"MAIR_EL1" },
	{ sys_reg(3, 4, 10, 2, 0),	"MAIR_EL2" },
	{ sys_reg(3, 0, 12, 0, 0),	"VBAR_EL1" },
	{ sys_reg(3, 4, 12, 0, 0),	"VBAR_EL2" },
	{ sys_reg(3, 4, 1, 1, 0),	"HCR_EL2" },
	{ sys_reg(3, 4, 1, 2, 2),	"HCRX_EL2" },
	{ sys_reg(3, 4, 2, 1, 0),	"VTTBR_EL2" },
	{ sys_reg(3, 4, 2, 1, 2),	"VTCR_EL2" },
};

static bool ptmon_decode_msr(u32 insn, char *buf, size_t len)
{
	bool is_msrr;
	u32 op0, op1, crn, crm, op2, enc;
	size_t i;

	if ((insn & 0xfff00000U) == 0xd5100000U)
		is_msrr = false;
	else if ((insn & 0xfff00000U) == 0xd5500000U)
		is_msrr = true;
	else
		return false;

	op0 = 2U + ((insn >> 19) & 1U);
	op1 = (insn >> 16) & 7U;
	crn = (insn >> 12) & 0xfU;
	crm = (insn >> 8) & 0xfU;
	op2 = (insn >> 5) & 7U;
	enc = sys_reg(op0, op1, crn, crm, op2);

	for (i = 0; i < ARRAY_SIZE(ptmon_blocked_sysregs); i++) {
		if (ptmon_blocked_sysregs[i].encoding == enc) {
			snprintf(buf, len, "%s%s",
				 is_msrr ? "MSRR " : "",
				 ptmon_blocked_sysregs[i].name);
			return true;
		}
	}

	snprintf(buf, len, "%ss%u_%u_c%u_c%u_%u",
		 is_msrr ? "MSRR " : "", op0, op1, crn, crm, op2);
	return true;
}

static int ptmon_die_notify(struct notifier_block *nb, unsigned long cmd,
			    void *data)
{
	struct die_args *args = data;
	unsigned long pc;
	char regname[32];
	u32 insn;

	if (cmd != DIE_OOPS || !args || !args->regs || user_mode(args->regs))
		return NOTIFY_DONE;

	if (!apple_gl2_is_gxf_armed())
		return NOTIFY_DONE;

	if (ESR_ELx_EC(args->err) != ESR_ELx_EC_UNKNOWN)
		return NOTIFY_DONE;

	pc = instruction_pointer(args->regs);
	if (aarch64_insn_read((void *)pc, &insn))
		return NOTIFY_DONE;

	if (!ptmon_decode_msr(insn, regname, sizeof(regname)))
		return NOTIFY_DONE;

	if (atomic_xchg(&ptmon_trap_panicking, 1))
		return NOTIFY_DONE;

	pr_emerg("CPU%d: blocked EL2 register write to %s at %pS (pc=%#lx insn=%#08x esr=%#lx)\n",
		 raw_smp_processor_id(), regname, (void *)pc, pc, insn,
		 args->err);
	show_regs(args->regs);
	panic("apple_gl2_ptmon: blocked EL2 write to %s at %pS (pc=%#lx insn=%#08x)",
	      regname, (void *)pc, pc, insn);
}

static struct notifier_block ptmon_die_nb = {
	.notifier_call	= ptmon_die_notify,
	.priority	= INT_MAX,
};

static bool ptmon_cpu_has_hcx(void)
{
	u64 mmfr1 = read_sysreg_s(SYS_ID_AA64MMFR1_EL1);

	return cpuid_feature_extract_unsigned_field(mmfr1,
						    ID_AA64MMFR1_EL1_HCX_SHIFT) != 0;
}

static void ptmon_snapshot_regs(struct apple_gl2_ptmon_selfcheck *sc)
{
	sc->gxf_config	= read_sysreg_s(SYS_APPLE_GXF_CONFIG);
	sc->sprr_config	= read_sysreg_s(SYS_APPLE_SPRR_CONFIG);
	sc->sprr_kernel	= read_sysreg_s(SYS_APPLE_SPRR_KERNEL);
	sc->sprr_user	= read_sysreg_s(SYS_APPLE_SPRR_USER);
	sc->sctlr_el1	= read_sysreg(sctlr_el1);
	sc->tcr_el1	= read_sysreg(tcr_el1);
	sc->ttbr0_el1	= read_sysreg(ttbr0_el1);
	sc->ttbr1_el1	= read_sysreg(ttbr1_el1);
	sc->mair_el1	= read_sysreg(mair_el1);
	sc->hcr_el2	= read_sysreg(hcr_el2);
	sc->has_hcrx	= ptmon_cpu_has_hcx();
	sc->hcrx_el2	= sc->has_hcrx ? read_sysreg_s(SYS_HCRX_EL2) : 0;
	sc->vbar_el1	= read_sysreg(vbar_el1);
}

static void ptmon_chk_diff(u32 *mask, unsigned int bit, u64 after, u64 before,
			   const char *label, char *buf, size_t size,
			   size_t *pos)
{
	if (after == before)
		return;
	*mask |= BIT(bit);
	*pos += scnprintf(buf + *pos, size - *pos, "%s%s",
			  *pos ? "," : "", label);
}

static void ptmon_arm_self_check(const struct apple_gl2_ptmon_selfcheck *before)
{
	struct apple_gl2_ptmon_selfcheck *sc = &ptmon_trace.selfcheck;
	struct apple_gl2_ret ret;
	char changed[160];
	size_t pos = 0;

	ptmon_snapshot_regs(sc);
	sc->changed_mask = 0;

	ptmon_chk_diff(&sc->changed_mask, 0, sc->gxf_config, before->gxf_config,
		       "gxf_config", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 1, sc->sprr_config, before->sprr_config,
		       "sprr_config", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 2, sc->sprr_kernel, before->sprr_kernel,
		       "sprr_kernel", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 3, sc->sprr_user, before->sprr_user,
		       "sprr_user", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 4, sc->sctlr_el1, before->sctlr_el1,
		       "sctlr_el1", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 5, sc->tcr_el1, before->tcr_el1,
		       "tcr_el1", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 6, sc->ttbr0_el1, before->ttbr0_el1,
		       "ttbr0_el1", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 7, sc->ttbr1_el1, before->ttbr1_el1,
		       "ttbr1_el1", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 8, sc->mair_el1, before->mair_el1,
		       "mair_el1", changed, sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 9, sc->hcr_el2, before->hcr_el2,
		       "hcr_el2", changed, sizeof(changed), &pos);
	if (sc->has_hcrx)
		ptmon_chk_diff(&sc->changed_mask, 10, sc->hcrx_el2,
			       before->hcrx_el2, "hcrx_el2", changed,
			       sizeof(changed), &pos);
	ptmon_chk_diff(&sc->changed_mask, 11, sc->vbar_el1, before->vbar_el1,
		       "vbar_el1", changed, sizeof(changed), &pos);

	if (!pos)
		strscpy(changed, "none", sizeof(changed));

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_STATS, GL2_PT_CPU_SELF,
				   GL2_PT_STAT_TOTAL_CALLS, 0, 0, 0);
	sc->stats_calls_rc = ret.rc;
	sc->stats_calls = ret.val;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_STATS, GL2_PT_CPU_SELF,
				   GL2_PT_STAT_TOTAL_ERRORS, 0, 0, 0);
	sc->stats_errs_rc = ret.rc;
	sc->stats_errs = ret.val;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_LAST_ERR, GL2_PT_CPU_SELF,
				   GL2_PT_ERR_INFO_SUMMARY, 0, 0, 0);
	sc->last_err_rc = ret.rc;
	sc->last_err_summary = ret.val;

	sc->valid = true;

	pr_info("arm self-check: changed=%s gxf=%#llx sprr_cfg=%#llx sprr_k=%#llx sprr_u=%#llx sctlr=%#llx tcr=%#llx ttbr0=%#llx ttbr1=%#llx hcr=%#llx hcrx=%#llx vbar=%#llx mon_calls=%llu mon_errs=%llu last_err=%#llx\n",
		changed, sc->gxf_config, sc->sprr_config, sc->sprr_kernel,
		sc->sprr_user, sc->sctlr_el1, sc->tcr_el1, sc->ttbr0_el1,
		sc->ttbr1_el1, sc->hcr_el2, sc->hcrx_el2, sc->vbar_el1,
		sc->stats_calls, sc->stats_errs, sc->last_err_summary);
}

/* --- Discovery, layout hand-over, and boot-CPU arming --- */

static u32 tsz_to_16k_root_level(u32 tsz)
{
	if (tsz <= 16)
		return 0;
	if (tsz <= 27)
		return 1;
	if (tsz <= 38)
		return 2;
	return 3;
}

static u64 ptmon_compute_layout_flags(void)
{
	u64 tcr = read_sysreg(tcr_el1);
	u32 user_lvl = tsz_to_16k_root_level((u32)(tcr & TCR_T0SZ_MASK));
	u32 kern_lvl = tsz_to_16k_root_level((u32)((tcr & TCR_T1SZ_MASK) >>
						   TCR_EL1_T1SZ_SHIFT));
	u64 flags = ((u64)user_lvl << GL2_PT_LAYOUT_USER_LVL_SHIFT) |
		    ((u64)kern_lvl << GL2_PT_LAYOUT_KERN_LVL_SHIFT);

	if (tcr & TCR_A1)
		flags |= GL2_PT_LAYOUT_ASID_IN_TTBR1;
	return flags;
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

static int __init ptmon_find_monitor_region(struct resource *res,
					    struct resource *aux_res)
{
	struct device_node *np, *mem_np;
	int idx, aux_idx, rc;

	if (aux_res)
		memset(aux_res, 0, sizeof(*aux_res));

	np = of_find_compatible_node(NULL, NULL, "aurora,gl2-ptmon-v2");
	if (!np) {
		const char *err_str = NULL;

		if (of_chosen &&
		    !of_property_read_string(of_chosen, "aurora,gl2-ptmon-error",
					     &err_str) &&
		    err_str)
			pr_err("GL2 monitor disabled by loader: %s\n", err_str);
		np = of_find_compatible_node(NULL, NULL, "aurora,gl2-ptmon-v1");
		if (np) {
			pr_err("found unsupported aurora,gl2-ptmon-v1 carveout; requires v2 Stage 2 bootloader, staying inactive\n");
			of_node_put(np);
		}
		return -ENODEV;
	}
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}

	idx = of_property_match_string(np, "memory-region-names", "monitor");
	if (idx < 0)
		idx = 0;

	mem_np = of_parse_phandle(np, "memory-region", idx);
	if (aux_res) {
		aux_idx = of_property_match_string(np, "memory-region-names",
						   "frame-table");
		if (aux_idx < 0)
			aux_idx = of_property_match_string(np,
							   "memory-region-names",
							   "mon-ttbr0");
		if (aux_idx >= 0) {
			struct device_node *aux_np;

			aux_np = of_parse_phandle(np, "memory-region", aux_idx);
			if (aux_np) {
				if (of_address_to_resource(aux_np, 0, aux_res))
					memset(aux_res, 0, sizeof(*aux_res));
				of_node_put(aux_np);
			}
		}
	}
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

static void ptmon_register_panic_entry(void)
{
	struct apple_gl2_ret ret;
	u64 entry_va = (u64)apple_gl2_ptmon_panic_entry;
	u64 t0;

	if (!(ptmon_features & GL2_PT_FEAT_CRASH_REC))
		return;

	t0 = ktime_get_ns();
	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_PANIC_ENTRY, entry_va,
				   PTMON_PANIC_ARG_MAGIC, 0, 0, 0);
	ptmon_record_step(PTMON_STEP_SET_PANIC_ENTRY, ret.rc, entry_va, t0);
	pr_info("step SET_PANIC_ENTRY: rc=%lld entry=%#llx\n",
		ret.rc, entry_va);
	if (ret.rc != 0)
		pr_warn("SET_PANIC_ENTRY(%#llx) failed: %lld\n",
			entry_va, ret.rc);
}

static bool __init ptmon_dt_requests_full_mode(void)
{
	struct device_node *np;
	const char *mode_str = NULL;
	bool is_full = false;

	np = of_find_compatible_node(NULL, NULL, "aurora,gl2-ptmon-v2");
	if (!np)
		return false;
	if (of_device_is_available(np) &&
	    !of_property_read_string(np, "aurora,mode", &mode_str) &&
	    !strcmp(mode_str, "full"))
		is_full = true;
	of_node_put(np);
	return is_full;
}

#define ptmon_full_fail_closed(full_req, fmt, ...)			\
	do {								\
		if (((full_req) || ptmon_mode == GL2_PT_MODE_FULL) &&	\
		    !apple_gl2_ptmon_on_refuse_continue())		\
			panic("apple_gl2_ptmon: " fmt, ##__VA_ARGS__);	\
	} while (0)

/*
 * EL2 control registers the monitor does not mediate can no longer be written
 * once this CPU holds GXF_CONFIG_EL1.EN, and the other CPUs are armed before
 * they run any kernel code. Do the capability setup that writes such a
 * register now, on the boot CPU; the monitor records the result at ARM_CPU(0)
 * and replays it on every CPU it brings up. The capability's own cpu_enable
 * then finds the bit set and writes nothing.
 */
static void __ptmon_init ptmon_pre_arm_cpu_setup(void)
{
	preempt_disable();
	if (this_cpu_has_cap(ARM64_WORKAROUND_PMUV3_IMPDEF_TRAPS))
		cpu_enable_impdef_pmuv3_traps(NULL);
	preempt_enable();
}

static void __ptmon_init ptmon_complete_activation(void)
{
	struct apple_gl2_ptmon_selfcheck pre_arm;
	struct apple_gl2_ret ret;
	u64 layout_flags, t0;
	int rc;

	layout_flags = ptmon_compute_layout_flags();
	ptmon_pre_arm_cpu_setup();

	t0 = ktime_get_ns();
	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_LAYOUT, layout_flags, 0, 0, 0, 0);
	ptmon_record_step(PTMON_STEP_SET_LAYOUT, ret.rc, layout_flags, t0);
	pr_info("step SET_LAYOUT: rc=%lld flags=%#llx (kern_lvl=%u user_lvl=%u)\n",
		ret.rc, layout_flags,
		(u32)((layout_flags >> GL2_PT_LAYOUT_KERN_LVL_SHIFT) & 0x3U),
		(u32)((layout_flags >> GL2_PT_LAYOUT_USER_LVL_SHIFT) & 0x3U));
	if (ret.rc != 0) {
		ptmon_record_boot_refusal("SET_LAYOUT", ret.rc, layout_flags, true);
		ptmon_trace.stop_reason = "SET_LAYOUT failed";
		pr_err("SET_LAYOUT(%#llx) failed: %lld; staying inactive\n",
		       layout_flags, ret.rc);
		ptmon_full_fail_closed(false, "SET_LAYOUT(%#llx) failed: %lld",
				       layout_flags, ret.rc);
		return;
	}
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_LAYOUT;

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (ptmon_stop_stage == PTMON_STOP_LAYOUT) {
		ptmon_trace.stop_reason = "apple_gl2_ptmon.stop=layout";
		pr_info("stopped at stage layout (mode=%u flags=%#llx; SPRR_CONFIG locked, GXF_CONFIG unlocked, CPU0 unarmed, kernel unmediated)\n",
			ptmon_mode, layout_flags);
		return;
	}
#endif

	if (ptmon_mode == GL2_PT_MODE_FULL) {
		u32 user_lvl = (u32)((layout_flags >> GL2_PT_LAYOUT_USER_LVL_SHIFT) & 0x3U);
		u32 kern_lvl = (u32)((layout_flags >> GL2_PT_LAYOUT_KERN_LVL_SHIFT) & 0x3U);
		s64 adopt_rc = 0;
		u64 adopt_detail = 0;

		t0 = ktime_get_ns();
		rc = apple_gl2_pgtable_full_activate(kern_lvl, user_lvl,
						     ptmon_features,
						     &ptmon_reserved_4k_pg_dir_pa,
						     &ptmon_reserved_64k_pg_dir_pa,
						     &adopt_rc,
						     &adopt_detail);
		ptmon_record_step(PTMON_STEP_ADOPT, rc ? rc : adopt_rc,
				  adopt_detail ? adopt_detail : __pa_symbol(swapper_pg_dir),
				  t0);
		if (rc) {
			ptmon_record_boot_refusal(adopt_rc ? "ADOPT" : "pre-ADOPT",
						  adopt_rc ? adopt_rc : rc,
						  adopt_detail, true);
			ptmon_trace.stop_reason = adopt_rc ?
						  "ADOPT refused (on_refuse=continue)" :
						  "full-mode ADOPT setup failed";
			pr_err("full-mode activation failed (%d, adopt_rc=%lld detail=%#llx); staying inactive\n",
			       rc, adopt_rc, adopt_detail);
			ptmon_full_fail_closed(false,
					       "full-mode activation failed (%d, adopt_rc=%lld detail=%#llx)",
					       rc, adopt_rc, adopt_detail);
			return;
		}
		ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_ADOPT;
	}

	register_die_notifier(&ptmon_die_nb);
	ptmon_register_panic_entry();
	apple_gl2_kvm_register_guest_vbars();
	ptmon_snapshot_regs(&pre_arm);

	/*
	 * Arm boot CPU (locks GXF_CONFIG_EL1 bit 3 and captures host register
	 * baseline). Must use apple_gl2_call_arm_cpu() so GXF_CONFIG_EL1 is
	 * not written after gexit.
	 */
	t0 = ktime_get_ns();
	ret = apple_gl2_call_arm_cpu(GL2_PT_OP_ARM_CPU, 0);
	ptmon_record_step(PTMON_STEP_ARM_CPU, ret.rc, ret.val, t0);
	pr_info("step ARM_CPU(0): rc=%lld val=%#llx\n", ret.rc, ret.val);
	raw_cpu_inc(ptmon_kstats.op_counts[GL2_PT_OP_ARM_CPU - GL2_PT_OP_BASE]);
	raw_cpu_inc(ptmon_kstats.total_calls);
	if (ret.rc != 0) {
		unregister_die_notifier(&ptmon_die_nb);
		raw_cpu_inc(ptmon_kstats.op_errors[GL2_PT_OP_ARM_CPU - GL2_PT_OP_BASE]);
		raw_cpu_inc(ptmon_kstats.total_errors);
		ptmon_record_refusal(GL2_PT_OP_ARM_CPU, ret.rc, 0, 0, 0);
		ptmon_trace.stop_reason = "ARM_CPU failed";
		if (ptmon_mode == GL2_PT_MODE_FULL)
			panic("apple_gl2_ptmon: ARM_CPU(0) failed after full-mode ADOPT (%lld)",
			      ret.rc);
		pr_err("ARM_CPU(0) failed: %lld; monitor left unarmed\n", ret.rc);
		return;
	}
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_ARM;

	ptmon_arm_self_check(&pre_arm);
	if (!ptmon_gxf_config_valid(ptmon_trace.selfcheck.gxf_config)) {
		ptmon_trace.stop_reason = "ARM_CPU GXF lock mismatch";
		if (ptmon_mode == GL2_PT_MODE_FULL)
			panic("apple_gl2_ptmon: ARM_CPU(0) GXF lock verification failed (gxf_cfg=%#llx want=%#llx)",
			      ptmon_trace.selfcheck.gxf_config,
			      ptmon_expected_gxf_mask());
		pr_err("ARM_CPU(0) GXF lock verification failed (gxf_cfg=%#llx want=%#llx); staying inactive\n",
		       ptmon_trace.selfcheck.gxf_config,
		       ptmon_expected_gxf_mask());
		return;
	}
	ptmon_record_cpu_vmsa(read_sysreg(ttbr0_el1), read_sysreg(tcr_el1));

	t0 = ktime_get_ns();
	rc = arm64_vmsa_ops_register(&apple_gl2_vmsa_ops);
	ptmon_record_step(PTMON_STEP_REGISTER, rc, ptmon_mon_asid, t0);
	pr_info("step register_vmsa: rc=%d mon_asid=%#llx\n",
		rc, ptmon_mon_asid);
	if (rc)
		panic("apple_gl2_ptmon: boot CPU armed but arm64_vmsa_ops_register failed (%d)",
		      rc);

	static_branch_enable(&apple_gl2_ptmon_enabled);
	ptmon_trace.stop_reason = NULL;
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_ACTIVE;

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (ptmon_stop_stage == PTMON_STOP_ADOPT) {
		struct apple_gl2_ptmon_kstats ks;
		struct apple_gl2_pgtable_stats pgs;

		apple_gl2_ptmon_read_kstats(&ks);
		apple_gl2_pgtable_read_stats(&pgs);
		ptmon_max_secondaries = 0;
		ptmon_trace.stop_reason = "apple_gl2_ptmon.stop=adopt (single-CPU, KVM skipped)";
		pr_info("stop=adopt reached: mode=%u adopted=%d calls=%llu errors=%llu patch_exec=%llu(%llu words) wr=%llu; continuing single-CPU without KVM\n",
			ptmon_mode, apple_gl2_pgtable_is_adopted() ? 1 : 0,
			ks.total_calls, ks.total_errors,
			pgs.patch_exec_calls, pgs.patch_exec_words,
			pgs.write_entry_calls);
		return;
	}
	if (ptmon_stop_stage == PTMON_STOP_ARM) {
		ptmon_trace.stop_reason = "apple_gl2_ptmon.stop=arm";
		pr_info("reached stop stage arm: CPU0 armed and VMSA/KVM backends active\n");
	}
#endif

	if (ptmon_mode == GL2_PT_MODE_FULL)
		pr_info("active in FULL mode (ABI %u.%u, features=%#llx, mon_asid=%#llx, no_hw_dbm=%d): stage-1 page-table, text, and register mediation active\n",
			ptmon_abi_version >> 16, ptmon_abi_version & 0xffff,
			ptmon_features, ptmon_mon_asid,
			!!(apple_gl2_vmsa_ops.caps & ARM64_VMSA_CAP_NO_HW_DBM));
	else
		pr_warn("active in REGS bring-up mode (ABI %u.%u, features=%#llx, mon_asid=%#llx): register mediation active, no security isolation against a hostile kernel\n",
			ptmon_abi_version >> 16, ptmon_abi_version & 0xffff,
			ptmon_features, ptmon_mon_asid);
}

static int __init apple_gl2_ptmon_early_init(void)
{
	struct apple_gl2_ret ret;
	struct resource mon_res, aux_res;
	unsigned long va_base;
	bool full_requested = ptmon_dt_requests_full_mode();
	u64 mode = GL2_PT_MODE_OFF;
	u64 ram_base = 0, ram_size = 0, ft_pa = 0, ft_size = 0;
	u64 diag_off = 0, diag_size = 0;
	u64 crash_off = 0, crash_size = 0;
	u64 t0;
	int rc;

	if (!ptmon_param_enabled) {
		if (full_requested) {
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
			ptmon_trace.stop_reason = "apple_gl2_ptmon=off";
			pr_warn("WARNING: apple_gl2_ptmon=off disabled full-mode enforcement (DEBUG build)\n");
			return 0;
#else
			pr_warn("ignoring apple_gl2_ptmon=off in full mode (requires CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG)\n");
#endif
		} else {
			ptmon_trace.stop_reason = "apple_gl2_ptmon=off";
			pr_info("disabled via apple_gl2_ptmon=off; leaving boot CPU unarmed and kernel unmediated\n");
			return 0;
		}
	}

	if (!is_kernel_in_hyp_mode() || !apple_sprr_active) {
		ptmon_full_fail_closed(full_requested,
				       "full mode requested in DT but VHE/SPRR inactive (hyp=%d sprr=%d)",
				       is_kernel_in_hyp_mode(),
				       apple_sprr_active);
		return 0;
	}

	rc = ptmon_find_monitor_region(&mon_res, &aux_res);
	if (rc) {
		ptmon_full_fail_closed(full_requested,
				       "full mode requested in DT but monitor region invalid (%d)",
				       rc);
		return 0;
	}

	t0 = ktime_get_ns();
	rc = apple_gl2_map_carveout(mon_res.start, &va_base);
	ptmon_record_step(PTMON_STEP_MAP, rc, mon_res.start, t0);
	pr_info("step map_carveout: rc=%d pa=%pa va=%#lx\n",
		rc, &mon_res.start, rc ? 0UL : va_base);
	if (rc) {
		ptmon_trace.stop_reason = "map_carveout failed";
		pr_err("failed to map GL2 monitor carveout at %pa (%d)\n",
		       &mon_res.start, rc);
		ptmon_full_fail_closed(full_requested,
				       "failed to map GL2 monitor carveout at %pa (%d)",
				       &mon_res.start, rc);
		return 0;
	}
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_PROBE;

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (ptmon_stop_stage == PTMON_STOP_PROBE) {
		ptmon_trace.stop_reason = "apple_gl2_ptmon.stop=probe";
		pr_info("stopped at stage probe (carveout %pa mapped, GL2 untouched, kernel inert)\n",
			&mon_res.start);
		return 0;
	}
#endif

	/*
	 * Install boot-CPU GL2 vectors/stack and lock SPRR_CONFIG_EL1
	 * (EN | LOCK_CONFIG | LOCK_USER_PERM | LOCK_KERNEL_PERM).
	 */
	t0 = ktime_get_ns();
	rc = apple_gl2_setup_boot_cpu(2);
	ptmon_record_step(PTMON_STEP_SETUP_CPU, rc, 2, t0);
	pr_info("step setup_boot_cpu: rc=%d lock_mode=2\n", rc);
	if (rc) {
		ptmon_record_boot_refusal("setup_boot_cpu", rc, 2, false);
		ptmon_trace.stop_reason = "setup_boot_cpu failed";
		pr_err("boot-CPU GL2 setup failed (%d)\n", rc);
		ptmon_full_fail_closed(full_requested,
				       "boot-CPU GL2 setup failed (%d)", rc);
		return 0;
	}
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_SETUP;

	t0 = ktime_get_ns();
	ret = apple_gl2_ptmon_call(GL2_PT_OP_VERSION, 0, 0, 0, 0, 0);
	ptmon_record_step(PTMON_STEP_VERSION, ret.rc, ret.val, t0);
	pr_info("step VERSION: rc=%lld abi=%u.%u features=%#llx\n",
		ret.rc < 0 ? ret.rc : 0LL,
		ret.rc >= 0 ? (u32)ret.rc >> 16 : 0U,
		ret.rc >= 0 ? (u32)ret.rc & 0xffffU : 0U,
		ret.rc >= 0 ? ret.val : 0ULL);
	if (ret.rc < 0) {
		ptmon_record_boot_refusal("VERSION", ret.rc, ret.val, false);
		ptmon_trace.stop_reason = "VERSION failed";
		pr_info("GL2 monitor version probe returned %lld; staying inactive\n",
			ret.rc);
		ptmon_full_fail_closed(full_requested,
				       "GL2 monitor version probe failed (%lld)",
				       ret.rc);
		return 0;
	}
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_VERSION;

	ptmon_abi_version = (u32)ret.rc;
	ptmon_features = ret.val;

	if (ptmon_abi_version < GL2_PT_ABI_MIN_VERSION ||
	    !(ptmon_features & GL2_PT_FEAT_READY)) {
		ptmon_trace.stop_reason = "ABI/READY mismatch";
		pr_err("GL2 monitor ABI %u.%u (features=%#llx) is older than minimum required %u.%u or not ready; refusing activation\n",
		       ptmon_abi_version >> 16, ptmon_abi_version & 0xffff,
		       ptmon_features, GL2_PT_ABI_MIN_VERSION >> 16,
		       GL2_PT_ABI_MIN_VERSION & 0xffff);
		ptmon_full_fail_closed(full_requested,
				       "GL2 monitor ABI %u.%u (features=%#llx) < %u.%u or not ready",
				       ptmon_abi_version >> 16,
				       ptmon_abi_version & 0xffff,
				       ptmon_features,
				       GL2_PT_ABI_MIN_VERSION >> 16,
				       GL2_PT_ABI_MIN_VERSION & 0xffff);
		return 0;
	}

	t0 = ktime_get_ns();
	rc = ptmon_get_cap(GL2_PT_CAP_MODE, &mode);
	ptmon_record_step(PTMON_STEP_GET_CAPS, rc, mode, t0);
	if (rc || mode == GL2_PT_MODE_OFF) {
		ptmon_trace.stop_reason = "monitor mode OFF";
		pr_info("GL2 monitor mode is OFF; leaving kernel unmediated\n");
		ptmon_full_fail_closed(full_requested,
				       "full mode requested in DT but monitor mode probe failed/OFF (rc=%d mode=%llu)",
				       rc, mode);
		return 0;
	}

	ptmon_mode = (u32)mode;
	if (ptmon_mode != GL2_PT_MODE_REGS && ptmon_mode != GL2_PT_MODE_FULL) {
		ptmon_trace.stop_reason = "unsupported monitor mode";
		pr_warn("GL2 monitor reports unsupported mode=%u; staying inactive\n",
			ptmon_mode);
		ptmon_full_fail_closed(full_requested,
				       "unsupported monitor mode=%u",
				       ptmon_mode);
		return 0;
	}
	if (full_requested && ptmon_mode != GL2_PT_MODE_FULL) {
		ptmon_trace.stop_reason = "monitor mode mismatch";
		pr_err("DT requested full mode but monitor reports mode=%u\n",
		       ptmon_mode);
		ptmon_full_fail_closed(full_requested,
				       "DT requested full mode but monitor reports mode=%u",
				       ptmon_mode);
		return 0;
	}
	if (ptmon_mode == GL2_PT_MODE_FULL &&
	    ptmon_abi_version < GL2_PT_ABI_FULL_MIN_VERSION) {
		ptmon_record_boot_refusal("VERSION", -EOPNOTSUPP,
					  ptmon_abi_version, false);
		ptmon_trace.stop_reason = "ABI too old for full mode";
		pr_err("FULL mode requires GL2 monitor ABI >= %u.%u (monitor reports %u.%u, features=%#llx); refusing activation\n",
		       GL2_PT_ABI_FULL_MIN_VERSION >> 16,
		       GL2_PT_ABI_FULL_MIN_VERSION & 0xffff,
		       ptmon_abi_version >> 16, ptmon_abi_version & 0xffff,
		       ptmon_features);
		ptmon_full_fail_closed(full_requested,
				       "FULL mode requires GL2 monitor ABI >= %u.%u (monitor reports %u.%u)",
				       GL2_PT_ABI_FULL_MIN_VERSION >> 16,
				       GL2_PT_ABI_FULL_MIN_VERSION & 0xffff,
				       ptmon_abi_version >> 16,
				       ptmon_abi_version & 0xffff);
		return 0;
	}

	if (ptmon_mode == GL2_PT_MODE_REGS &&
	    !(ptmon_features & GL2_PT_FEAT_REGS_MODE)) {
		ptmon_trace.stop_reason = "missing REGS_MODE feature";
		pr_warn("GL2 monitor mode=REGS without GL2_PT_FEAT_REGS_MODE; staying inactive\n");
		return 0;
	}

	rc = ptmon_get_cap(GL2_PT_CAP_MON_ASID, &ptmon_mon_asid);
	if (rc || ptmon_mon_asid > GL2_PT_SWITCH_ASID_MASK) {
		ptmon_trace.stop_reason = "invalid mon_asid";
		pr_err("invalid monitor reserved ASID (rc=%d, val=%#llx); staying inactive\n",
		       rc, ptmon_mon_asid);
		ptmon_full_fail_closed(full_requested,
				       "invalid monitor reserved ASID (rc=%d, val=%#llx)",
				       rc, ptmon_mon_asid);
		return 0;
	}
	ptmon_get_cap(GL2_PT_CAP_MAX_CPUS, &ptmon_max_cpus);
	if (!ptmon_get_cap(GL2_PT_CAP_RAM_BASE, &ram_base) &&
	    !ptmon_get_cap(GL2_PT_CAP_RAM_SIZE, &ram_size)) {
		ptmon_devmem_ram.start = (phys_addr_t)ram_base;
		ptmon_devmem_ram.size = ram_size;
	}
	ptmon_add_devmem_deny_range(mon_res.start, resource_size(&mon_res));
	if (aux_res.end >= aux_res.start && aux_res.flags)
		ptmon_add_devmem_deny_range(aux_res.start, resource_size(&aux_res));
	if (!ptmon_get_cap(GL2_PT_CAP_FRAME_TABLE_PA, &ft_pa) &&
	    !ptmon_get_cap(GL2_PT_CAP_FRAME_TABLE_SIZE, &ft_size))
		ptmon_add_devmem_deny_range((phys_addr_t)ft_pa, ft_size);
	ptmon_get_cap(GL2_PT_CAP_TCR_MUTABLE_MASK, &ptmon_tcr_mutable_mask);
	ptmon_get_cap(GL2_PT_CAP_SCTLR_MUTABLE_MASK, &ptmon_sctlr_mutable_mask);
	if (ptmon_abi_version >= GL2_PT_ABI_V1_6) {
		ptmon_get_cap(GL2_PT_CAP_TCR_SET_ONLY_MASK,
			      &ptmon_tcr_set_only_mask);
		ptmon_get_cap(GL2_PT_CAP_TCR_CLR_ONLY_MASK,
			      &ptmon_tcr_clr_only_mask);
		ptmon_get_cap(GL2_PT_CAP_SCTLR_SET_ONLY_MASK,
			      &ptmon_sctlr_set_only_mask);
		ptmon_get_cap(GL2_PT_CAP_SCTLR_CLR_ONLY_MASK,
			      &ptmon_sctlr_clr_only_mask);
		if (!(ptmon_tcr_set_only_mask & TCR_HD))
			apple_gl2_vmsa_ops.caps |= ARM64_VMSA_CAP_NO_HW_DBM;
	}
	if (ptmon_abi_version >= GL2_PT_ABI_V1_18) {
		ptmon_get_cap(GL2_PT_CAP_HW_ROOT_FLAGS, &ptmon_hw_root_flags);
		ptmon_get_cap(GL2_PT_CAP_HIB_SNAP_MAX_PAGES,
			      &ptmon_hib_snap_max_pages);
	}
	if ((ptmon_features & GL2_PT_FEAT_FTPM_NV) ||
	    ptmon_abi_version >= GL2_PT_ABI_V1_19) {
		ptmon_get_cap(GL2_PT_CAP_FTPM_NV_SEQ, &ptmon_ftpm_nv_seq_boot);
		ptmon_get_cap(GL2_PT_CAP_SEP_REV_FLOOR,
			      &ptmon_sep_rev_floor_boot);
	}
	if (IS_ENABLED(CONFIG_HIBERNATION) &&
	    IS_ENABLED(CONFIG_ARM64_16K_PAGES) &&
	    ptmon_mode == GL2_PT_MODE_FULL &&
	    (ptmon_features & GL2_PT_FEAT_HIBERNATE)) {
		if (!(ptmon_hw_root_flags & GL2_FTPM_HW_FLAG_UID1_LOCKED)) {
			pr_warn("hibernate: refusing mediated S4 without locked UID1 hardware root (hw_root=%#llx)\n",
				ptmon_hw_root_flags);
		} else {
			apple_gl2_vmsa_ops.caps |= ARM64_VMSA_CAP_MEDIATED_HIBERNATE;
#if defined(CONFIG_HIBERNATION) && defined(CONFIG_ARM64_16K_PAGES)
			apple_gl2_vmsa_ops.hibernate_snapshot_begin =
				ptmon_hibernate_snapshot_begin;
			apple_gl2_vmsa_ops.hibernate_snapshot_hash_page =
				ptmon_hibernate_snapshot_hash_page;
			apple_gl2_vmsa_ops.hibernate_snapshot_hash_end =
				ptmon_hibernate_snapshot_hash_end;
			apple_gl2_vmsa_ops.hibernate_snapshot_abort =
				ptmon_hibernate_snapshot_abort;
			apple_gl2_vmsa_ops.hibernate_snapshot_finalize =
				ptmon_hibernate_snapshot_finalize;
			apple_gl2_vmsa_ops.hibernate_image_ranges_begin =
				ptmon_hibernate_image_ranges_begin;
			apple_gl2_vmsa_ops.hibernate_image_range =
				ptmon_hibernate_image_range;
			apple_gl2_vmsa_ops.hibernate_cpu_disable =
				ptmon_hibernate_cpu_disable;
			apple_gl2_vmsa_ops.hibernate_hdr_size =
				ptmon_hib_hdr_size;
			apple_gl2_vmsa_ops.hibernate_restore =
				ptmon_hibernate_restore;
			apple_gl2_vmsa_ops.hibernate_restored =
				ptmon_hibernate_restored;
#endif
		}
	}
	apple_gl2_vmsa_ops.reserved_asid = (u16)ptmon_mon_asid;
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_CAPS;
	pr_info("step GET_CAPS: rc=0 mode=%u mon_asid=%#llx max_cpus=%llu hw_root=%#llx hib=%d\n",
		ptmon_mode, ptmon_mon_asid, ptmon_max_cpus,
		ptmon_hw_root_flags,
		!!(apple_gl2_vmsa_ops.caps & ARM64_VMSA_CAP_MEDIATED_HIBERNATE));

	if ((ptmon_features & GL2_PT_FEAT_DIAG) &&
	    !ptmon_get_cap(GL2_PT_CAP_DIAG_RO_OFF, &diag_off) &&
	    !ptmon_get_cap(GL2_PT_CAP_DIAG_RO_SIZE, &diag_size) &&
	    diag_size >= GL2_PT_DIAG_V1_7_SIZE &&
	    diag_off <= GL2_FTPM_RO_SIZE &&
	    diag_size <= GL2_FTPM_RO_SIZE - diag_off) {
		const struct gl2_pt_diag_view *dv =
			(const struct gl2_pt_diag_view *)(va_base + GL2_FTPM_RO_OFF + diag_off);

		if (dv->magic == GL2_PT_DIAG_MAGIC) {
			ptmon_diag_view = dv;
			ptmon_diag_size = diag_size;
		}
	}

	if ((ptmon_features & GL2_PT_FEAT_CRASH_REC) &&
	    !ptmon_get_cap(GL2_PT_CAP_CRASH_RO_OFF, &crash_off) &&
	    !ptmon_get_cap(GL2_PT_CAP_CRASH_RO_SIZE, &crash_size) &&
	    crash_size >= sizeof(struct gl2_pt_crash_record) &&
	    crash_off <= GL2_FTPM_RO_SIZE &&
	    crash_size <= GL2_FTPM_RO_SIZE - crash_off) {
		ptmon_crash_rec =
			(const struct gl2_pt_crash_record *)(va_base + GL2_FTPM_RO_OFF + crash_off);
	}

	if (ptmon_mode == GL2_PT_MODE_FULL) {
		u64 inv_off = 0, inv_size = 0;
		u64 leaf_off = 0, leaf_size = 0;

		if (!ptmon_get_cap(GL2_PT_CAP_DMA_INV_RO_OFF, &inv_off) &&
		    !ptmon_get_cap(GL2_PT_CAP_DMA_INV_RO_SIZE, &inv_size) &&
		    inv_size >= sizeof(struct gl2_pt_dma_inv_view) &&
		    IS_ALIGNED(inv_off, __alignof__(struct gl2_pt_dma_inv_view)) &&
		    inv_off <= GL2_FTPM_RO_SIZE &&
		    inv_size <= GL2_FTPM_RO_SIZE - inv_off) {
			const struct gl2_pt_dma_inv_view *iv =
				(const struct gl2_pt_dma_inv_view *)(va_base + GL2_FTPM_RO_OFF +
								     inv_off);

			if (READ_ONCE(iv->magic) == GL2_PT_DMA_INV_MAGIC) {
				u32 ver = READ_ONCE(iv->version);

				if (ver != GL2_PT_DMA_INV_VERSION) {
					ptmon_dma_inv_bad_ver = ver;
					pr_warn("DMA inventory RO view version %u unsupported (expected %u); ignoring\n",
						ver, GL2_PT_DMA_INV_VERSION);
				} else if (READ_ONCE(iv->count) <=
					   GL2_PT_DMA_INV_MAX_ENTRIES) {
					ptmon_dma_inv = iv;
				}
			}
		}
		if (!ptmon_get_cap(GL2_PT_CAP_DMA_LEAF_RO_OFF, &leaf_off) &&
		    !ptmon_get_cap(GL2_PT_CAP_DMA_LEAF_RO_SIZE, &leaf_size) &&
		    leaf_size >= sizeof(struct gl2_pt_dma_leaf_view) &&
		    IS_ALIGNED(leaf_off, __alignof__(struct gl2_pt_dma_leaf_view)) &&
		    leaf_off <= GL2_FTPM_RO_SIZE &&
		    leaf_size <= GL2_FTPM_RO_SIZE - leaf_off) {
			const struct gl2_pt_dma_leaf_view *lv =
				(const struct gl2_pt_dma_leaf_view *)(va_base + GL2_FTPM_RO_OFF +
								      leaf_off);

			if (READ_ONCE(lv->magic) == GL2_PT_DMA_LEAF_MAGIC &&
			    READ_ONCE(lv->version) == GL2_PT_DMA_LEAF_VERSION &&
			    READ_ONCE(lv->count) <= GL2_PT_DMA_LEAF_MAX_ENTRIES)
				ptmon_dma_leaf = lv;
		}
	}

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	if (ptmon_stop_stage == PTMON_STOP_VERSION) {
		ptmon_trace.stop_reason = "apple_gl2_ptmon.stop=version";
		pr_info("stopped at stage version (ABI %u.%u mode=%u features=%#llx; SPRR_CONFIG locked, GXF_CONFIG unlocked, kernel unmediated)\n",
			ptmon_abi_version >> 16, ptmon_abi_version & 0xffff,
			ptmon_mode, ptmon_features);
		return 0;
	}

	if (ptmon_arm_mode != PTMON_ARM_EARLY) {
		if (ptmon_mode == GL2_PT_MODE_FULL) {
			ptmon_trace.stop_reason = "late arm unsupported in FULL mode";
			pr_err("arm=%s is unsupported in FULL mode; staying inactive\n",
			       apple_gl2_ptmon_arm_mode_name());
			ptmon_full_fail_closed(full_requested,
					       "arm=%s is unsupported in FULL mode",
					       apple_gl2_ptmon_arm_mode_name());
			return 0;
		}
		ptmon_late_ready = true;
		ptmon_trace.stop_reason = (ptmon_arm_mode == PTMON_ARM_LATE) ?
					  "deferred to debugfs (arm=late)" :
					  "deferred to late_initcall (arm=late_init)";
		pr_info("arming deferred (%s; ABI %u.%u, SPRR_CONFIG locked, GXF_CONFIG unlocked, requires maxcpus=1)\n",
			apple_gl2_ptmon_arm_mode_name(),
			ptmon_abi_version >> 16, ptmon_abi_version & 0xffff);
		return 0;
	}
	if (ptmon_adopt_mode == PTMON_ADOPT_LATE) {
		if (ptmon_mode != GL2_PT_MODE_FULL) {
			pr_warn("adopt=late only applies to FULL mode; proceeding with early activation\n");
		} else {
			rc = arm64_pgtable_register_late_init(apple_gl2_ptmon_late_adopt);
			if (rc)
				panic("apple_gl2_ptmon: failed to register late_adopt hook (%d)",
				      rc);
			ptmon_late_adopt_pending = true;
			ptmon_trace.stop_reason = "deferred to mark_rodata_ro (adopt=late)";
			pr_warn("WARNING: apple_gl2_ptmon.adopt=late is a DEBUG bring-up aid only; deferring SET_LAYOUT/ADOPT/ARM_CPU to mark_rodata_ro() after free_initmem() (kernel runs unmediated until then; early adoption is the only supported mode)\n");
			return 0;
		}
	}
#endif

	ptmon_complete_activation();
	return 0;
}
early_initcall(apple_gl2_ptmon_early_init);

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
static void ptmon_late_smp_online_work(struct work_struct *work)
{
	unsigned int cpu;

	for_each_possible_cpu(cpu) {
		if (num_online_cpus() >= setup_max_cpus)
			break;
		if (cpu_online(cpu))
			continue;
		if (ptmon_max_secondaries >= 0 &&
		    cpu > (unsigned int)ptmon_max_secondaries)
			break;
		add_cpu(cpu);
	}
}

static DECLARE_WORK(ptmon_late_smp_work, ptmon_late_smp_online_work);

bool apple_gl2_ptmon_is_late_adopt_pending(void)
{
	return ptmon_late_adopt_pending;
}

void apple_gl2_ptmon_late_adopt(void)
{
	if (!ptmon_late_adopt_pending)
		return;

	ptmon_late_adopt_pending = false;
	pr_warn("WARNING: apple_gl2_ptmon.adopt=late activating FULL mode from mark_rodata_ro() (DEBUG bring-up aid only; init text already freed, console and restart handlers active)\n");
	ptmon_complete_activation();

	if (apple_gl2_ptmon_active() && !apple_gl2_ptmon_stop_is_adopt())
		schedule_work(&ptmon_late_smp_work);
}

int apple_gl2_ptmon_late_arm(void)
{
	struct apple_gl2_ptmon_selfcheck pre_arm;
	struct apple_gl2_ret ret;
	u64 layout_flags, t0;
	int rc;

	mutex_lock(&ptmon_late_arm_lock);

	if (apple_gl2_ptmon_active()) {
		rc = -EALREADY;
		goto out_unlock;
	}
	if (!ptmon_late_ready) {
		rc = -ENODEV;
		goto out_unlock;
	}
	if (num_online_cpus() != 1) {
		pr_err("late-arm requires maxcpus=1 (online=%u)\n",
		       num_online_cpus());
		rc = -EBUSY;
		goto out_unlock;
	}

	ksys_sync();
	pr_info("late-arm: filesystems synced on CPU%d; running SET_LAYOUT and ARM_CPU(0)\n",
		raw_smp_processor_id());

	/*
	 * Register VMSA ops while CPU0 is still unarmed so vmsa_sync_user_cnp
	 * and ASID reservation execute directly, and the instant
	 * apple_gl2_call_arm_cpu() locks GXF (with IRQs masked) every VMSA
	 * callback switches to the monitor with no race window.
	 */
	t0 = ktime_get_ns();
	rc = arm64_vmsa_ops_register(&apple_gl2_vmsa_ops);
	ptmon_record_step(PTMON_STEP_REGISTER, rc, ptmon_mon_asid, t0);
	pr_info("step register_vmsa: rc=%d mon_asid=%#llx\n",
		rc, ptmon_mon_asid);
	if (rc) {
		pr_err("late-arm: arm64_vmsa_ops_register failed (%d)\n", rc);
		goto out_unlock;
	}

	layout_flags = ptmon_compute_layout_flags();
	t0 = ktime_get_ns();
	ret = apple_gl2_ptmon_call(GL2_PT_OP_SET_LAYOUT, layout_flags, 0, 0, 0, 0);
	ptmon_record_step(PTMON_STEP_SET_LAYOUT, ret.rc, layout_flags, t0);
	pr_info("step SET_LAYOUT: rc=%lld flags=%#llx (kern_lvl=%u user_lvl=%u)\n",
		ret.rc, layout_flags,
		(u32)((layout_flags >> GL2_PT_LAYOUT_KERN_LVL_SHIFT) & 0x3U),
		(u32)((layout_flags >> GL2_PT_LAYOUT_USER_LVL_SHIFT) & 0x3U));
	if (ret.rc != 0) {
		arm64_vmsa_ops_unregister(&apple_gl2_vmsa_ops);
		ptmon_trace.stop_reason = "late SET_LAYOUT failed";
		pr_err("late-arm: SET_LAYOUT(%#llx) failed: %lld\n",
		       layout_flags, ret.rc);
		rc = (int)ret.rc;
		goto out_unlock;
	}
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_LAYOUT;

	register_die_notifier(&ptmon_die_nb);
	ptmon_register_panic_entry();
	apple_gl2_kvm_register_guest_vbars();
	ptmon_snapshot_regs(&pre_arm);

	t0 = ktime_get_ns();
	ret = apple_gl2_call_arm_cpu(GL2_PT_OP_ARM_CPU, 0);
	ptmon_record_step(PTMON_STEP_ARM_CPU, ret.rc, ret.val, t0);
	pr_info("step ARM_CPU(0): rc=%lld val=%#llx\n", ret.rc, ret.val);
	raw_cpu_inc(ptmon_kstats.op_counts[GL2_PT_OP_ARM_CPU - GL2_PT_OP_BASE]);
	raw_cpu_inc(ptmon_kstats.total_calls);
	if (ret.rc != 0) {
		unregister_die_notifier(&ptmon_die_nb);
		arm64_vmsa_ops_unregister(&apple_gl2_vmsa_ops);
		raw_cpu_inc(ptmon_kstats.op_errors[GL2_PT_OP_ARM_CPU - GL2_PT_OP_BASE]);
		raw_cpu_inc(ptmon_kstats.total_errors);
		ptmon_record_refusal(GL2_PT_OP_ARM_CPU, ret.rc, 0, 0, 0);
		ptmon_trace.stop_reason = "late ARM_CPU failed";
		pr_err("late-arm: ARM_CPU(0) failed: %lld\n", ret.rc);
		rc = (int)ret.rc;
		goto out_unlock;
	}
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_ARM;

	ptmon_arm_self_check(&pre_arm);
	if (!ptmon_gxf_config_valid(ptmon_trace.selfcheck.gxf_config)) {
		ptmon_trace.stop_reason = "late ARM_CPU GXF lock mismatch";
		pr_err("late-arm: ARM_CPU(0) GXF lock verification failed (gxf_cfg=%#llx want=%#llx)\n",
		       ptmon_trace.selfcheck.gxf_config,
		       ptmon_expected_gxf_mask());
		rc = -EACCES;
		goto out_unlock;
	}
	static_branch_enable(&apple_gl2_ptmon_enabled);
	ptmon_record_cpu_vmsa(read_sysreg(ttbr0_el1), read_sysreg(tcr_el1));
	ptmon_trace.stop_reason = NULL;
	ptmon_trace.reached = APPLE_GL2_PTMON_STAGE_ACTIVE;

	pr_warn("late-arm: active in REGS bring-up mode (ABI %u.%u, mon_asid=%#llx)\n",
		ptmon_abi_version >> 16, ptmon_abi_version & 0xffff,
		ptmon_mon_asid);
	rc = 0;

out_unlock:
	mutex_unlock(&ptmon_late_arm_lock);
	return rc;
}

static int __init apple_gl2_ptmon_late_init(void)
{
	int rc;

	if (ptmon_arm_mode != PTMON_ARM_LATE_INIT || !ptmon_late_ready)
		return 0;

	rc = apple_gl2_ptmon_late_arm();
	if (!rc)
		apple_gl2_kvm_mon_register();
	return 0;
}
late_initcall(apple_gl2_ptmon_late_init);

static int __init apple_gl2_ptmon_pre_init_stop(void)
{
	struct apple_gl2_ptmon_kstats ks;
	struct apple_gl2_pgtable_stats pgs;

	if (ptmon_stop_stage != PTMON_STOP_PRE_INIT)
		return 0;

	/*
	 * Ensure built-in platform restart handlers (e.g. macsmc-reboot) have
	 * finished probing before issuing a clean reboot prior to PID 1.
	 */
	wait_for_device_probe();

	apple_gl2_ptmon_read_kstats(&ks);
	apple_gl2_pgtable_read_stats(&pgs);
	ptmon_trace.stop_reason = "apple_gl2_ptmon.stop=pre_init";
	pr_info("stop=pre_init reached: mode=%u active=%d adopted=%d cpus=%u calls=%llu errors=%llu alloc=%llu free=%llu wr=%llu range=%llu batch=%llu patch_exec=%llu approve_exec=%llu revoke_exec=%llu; rebooting\n",
		ptmon_mode, apple_gl2_ptmon_active() ? 1 : 0,
		apple_gl2_pgtable_is_adopted() ? 1 : 0,
		num_online_cpus(), ks.total_calls, ks.total_errors,
		pgs.table_alloc_calls, pgs.table_free_calls,
		pgs.write_entry_calls, pgs.write_range_calls,
		pgs.write_batch_calls, pgs.patch_exec_calls,
		pgs.approve_exec_calls, pgs.revoke_exec_calls);
	kernel_restart("apple_gl2_ptmon.stop=pre_init");
	panic("apple_gl2_ptmon: stop=pre_init kernel_restart returned (cpus=%u calls=%llu errors=%llu)",
	      num_online_cpus(), ks.total_calls, ks.total_errors);
}
late_initcall_sync(apple_gl2_ptmon_pre_init_stop);
#endif /* CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG */
