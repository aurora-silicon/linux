// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon GL2 resident firmware TPM driver.
 *
 * Interfaces with Aura's self-contained Guarded Level 2 (GL2) fTPM monitor
 * while Linux stays native at VHE EL2 with no hypervisor underneath.
 * Hardware SPRR enforces:
 *   - CODE    (slot 0): G:RX, N:--  (only executable via genter)
 *   - STATE   (slot 1): G:RW, N:--  (private AK/SK/DRBG/PCRs unreadable by EL2)
 *   - RO_VIEW (slot 8): G:RW, N:RO  (PCR mirror & boot log readable at RAM speed)
 *   - MAILBOX (slot 3): G:RW, N:RW  (command/response bounce buffer)
 *   - STACKS  (slot 1): G:RW, N:--  (per-CPU private GL2 stacks)
 */

#include <linux/apple-sep-fv.h>
#include <linux/apple_gl2_ftpm.h>
#include <linux/capability.h>
#include <linux/cpu_pm.h>
#include <linux/cpuhotplug.h>
#include <linux/fs.h>
#include <linux/hex.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/jump_label.h>
#include <linux/kprobes.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/random.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/tpm_eventlog.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/apple_sprr.h>
#include <asm/cacheflush.h>
#include <asm/pgtable.h>
#include <asm/pgtable-hooks.h>
#include <asm/sections.h>
#include <asm/sysreg.h>
#include <asm/tlbflush.h>

#include "tpm.h"

#define PAGE_APPLE_GL2_RX \
	__pgprot(_PAGE_KERNEL & ~(PTE_RDONLY | PTE_USER | PTE_UXN | PTE_PXN | PTE_WRITE))
#define PAGE_APPLE_GL2_RW \
	__pgprot((_PAGE_KERNEL & ~(PTE_RDONLY | PTE_USER | PTE_UXN | PTE_WRITE)) | PTE_PXN)
#define PAGE_APPLE_GL2_RW_EL_RO \
	__pgprot((_PAGE_KERNEL & ~(PTE_USER | PTE_UXN | PTE_PXN | PTE_WRITE)) | PTE_RDONLY)
#define PAGE_APPLE_GL2_RW_EL_RW \
	__pgprot(_PAGE_KERNEL & ~PTE_WRITE)

#define GL2_FTPM_TPM2_CC_EVICT_CONTROL	0x00000120U

static bool auto_init = true;
module_param(auto_init, bool, 0444);
MODULE_PARM_DESC(auto_init, "Arm GL2 and register /dev/tpm0 automatically during probe");

static bool lock_sprr = true;
module_param(lock_sprr, bool, 0644);
MODULE_PARM_DESC(lock_sprr, "Lock SPRR_CONFIG and SPRR_KPERM_EL1 from GL2 on setup");

static bool probe_selftest = true;
module_param(probe_selftest, bool, 0444);
MODULE_PARM_DESC(probe_selftest, "Run hardware isolation selftest automatically during probe");

struct gl2_ftpm_selftest {
	bool fault_tests_skipped;
	bool el2_read_code_blocked;
	bool el2_read_state_blocked;
	bool el2_write_state_blocked;
	bool el2_read_ro_ok;
	bool el2_write_ro_blocked;
	bool gl2_ping_ok;
	u64 sprr_config;
	u64 gxf_config;
};

struct gl2_ftpm_priv {
	struct device *dev;
	struct tpm_chip *chip;
	struct vm_struct *area;
	phys_addr_t phys_base;
	unsigned long va_base;
	const struct gl2_ftpm_ro_view *ro;
	struct gl2_ftpm_mailbox *mbox;
	struct mutex lock;
	struct mutex init_lock;	/* serializes mapping and activation */
	enum cpuhp_state hp_state;
	struct notifier_block cpu_pm_nb;
	bool hp_registered;
	bool pm_registered;
	bool active;
	struct gl2_ftpm_selftest selftest;
	u8 quote_nonce[GL2_FTPM_SHA256_SIZE];
	u8 last_sealed[sizeof(struct gl2_ftpm_sealed_hdr) + GL2_FTPM_MAX_SEAL_LEN];
	size_t last_sealed_len;
	u8 last_unsealed[GL2_FTPM_MAX_SEAL_LEN];
	size_t last_unsealed_len;
	int last_unseal_rc;
	atomic64_t nv_dirty;
	struct miscdevice nv_miscdev;
	bool nv_misc_registered;
	u8 *pending_ratchet_rec;
	size_t pending_ratchet_len;
	u8 pending_ratchet_uuid[16];
};

static struct gl2_ftpm_priv *gl2_ftpm_global;
static DECLARE_RWSEM(gl2_ftpm_global_rwsem);
static DEFINE_MUTEX(gl2_sep_cb_lock);
static void *gl2_sep_cb_ctx;
static int (*gl2_sep_cb_fn)(void *ctx, const u8 digest[32],
			    u8 *out_der, size_t cap, size_t *out_len);

static bool gl2_ftpm_probe_dt(void)
{
	struct device_node *np =
		of_find_compatible_node(NULL, NULL, "aurora,gl2-ftpm-v2");

	of_node_put(np);
	return np;
}

bool apple_gl2_ftpm_dt_present(void)
{
	static atomic_t cached = ATOMIC_INIT(0);

	return apple_gl2_ftpm_dak_gate_check(&cached, gl2_ftpm_probe_dt);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_dt_present);

bool apple_gl2_ftpm_active(void)
{
	struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);

	return priv && READ_ONCE(priv->active);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_active);

void apple_gl2_ftpm_register_sep_attest(void *ctx,
					int (*fn)(void *ctx,
						  const u8 digest[32],
						  u8 *out_der, size_t cap,
						  size_t *out_len))
{
	mutex_lock(&gl2_sep_cb_lock);
	gl2_sep_cb_ctx = ctx;
	gl2_sep_cb_fn = fn;
	mutex_unlock(&gl2_sep_cb_lock);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_register_sep_attest);

void apple_gl2_ftpm_unregister_sep_attest(void *ctx)
{
	mutex_lock(&gl2_sep_cb_lock);
	if (gl2_sep_cb_ctx == ctx) {
		gl2_sep_cb_ctx = NULL;
		gl2_sep_cb_fn = NULL;
	}
	mutex_unlock(&gl2_sep_cb_lock);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_unregister_sep_attest);

int apple_gl2_ftpm_sep_attest_dak(const u8 digest[32], u8 *out_der,
				  size_t cap, size_t *out_len)
{
	int rc;

	if (!digest || !out_der || !out_len || cap == 0)
		return -EINVAL;

	mutex_lock(&gl2_sep_cb_lock);
	if (!gl2_sep_cb_fn) {
		mutex_unlock(&gl2_sep_cb_lock);
		return -ENODEV;
	}
	rc = gl2_sep_cb_fn(gl2_sep_cb_ctx, digest, out_der, cap, out_len);
	mutex_unlock(&gl2_sep_cb_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_sep_attest_dak);

static DEFINE_STATIC_KEY_FALSE(apple_gl2_gxf_armed);
static bool apple_gl2_gxf_armed_flag;
static bool apple_gl2_gxf_enabled_flag;
static DEFINE_MUTEX(apple_gl2_map_lock);
static struct vm_struct *apple_gl2_shared_area;
static phys_addr_t apple_gl2_shared_phys;
static unsigned long apple_gl2_shared_va;

void apple_gl2_set_gxf_armed(void)
{
	WRITE_ONCE(apple_gl2_gxf_armed_flag, true);
	static_branch_enable(&apple_gl2_gxf_armed);
}

bool apple_gl2_is_gxf_armed(void)
{
	return static_branch_unlikely(&apple_gl2_gxf_armed) ||
	       unlikely(READ_ONCE(apple_gl2_gxf_armed_flag));
}

unsigned long apple_gl2_get_va_base(void)
{
	return READ_ONCE(apple_gl2_shared_va);
}

noinline struct apple_gl2_ret apple_gl2_genter(u64 x0, u64 x1, u64 x2,
					       u64 x3, u64 x4, u64 x5)
{
	register u64 r0 asm("x0") = x0;
	register u64 r1 asm("x1") = x1;
	register u64 r2 asm("x2") = x2;
	register u64 r3 asm("x3") = x3;
	register u64 r4 asm("x4") = x4;
	register u64 r5 asm("x5") = x5;

	/*
	 * The monitor returns status in x0, aux in x1, and zeroes x2-x18 on
	 * its way out. x18 is not ours to name as clobbered when it holds the
	 * shadow call stack pointer, so preserve it across genter.
	 */
	asm volatile(
		"str x18, [sp, #-16]!\n"
		".inst 0x00201420\n" /* genter */
		"ldr x18, [sp], #16\n"
		: "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5)
		:
		: "x6", "x7", "x8", "x9", "x10", "x11",
		  "x12", "x13", "x14", "x15", "x16", "x17",
		  "memory", "cc");
	return (struct apple_gl2_ret){ .rc = (s64)r0, .val = r1 };
}
NOKPROBE_SYMBOL(apple_gl2_genter);

static noinline struct apple_gl2_ret __unmediated_text
apple_gl2_call_unarmed(u64 op, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4)
{
	struct apple_gl2_ret ret;

	write_sysreg_s(APPLE_GXF_EN, SYS_APPLE_GXF_CONFIG);
	isb();
	ret = apple_gl2_genter(op, a0, a1, a2, a3, a4);
	write_sysreg_s(0, SYS_APPLE_GXF_CONFIG);
	isb();
	return ret;
}
NOKPROBE_SYMBOL(apple_gl2_call_unarmed);

noinline void __unmediated_text apple_gl2_gxf_hold_enable(void)
{
	write_sysreg_s(APPLE_GXF_EN, SYS_APPLE_GXF_CONFIG);
	isb();
	WRITE_ONCE(apple_gl2_gxf_enabled_flag, true);
}

noinline void __unmediated_text apple_gl2_gxf_release_enable(void)
{
	WRITE_ONCE(apple_gl2_gxf_enabled_flag, false);
	write_sysreg_s(0, SYS_APPLE_GXF_CONFIG);
	isb();
}

noinline struct apple_gl2_ret apple_gl2_call(u64 op, u64 a0, u64 a1,
					     u64 a2, u64 a3, u64 a4)
{
	struct apple_gl2_ret ret;
	unsigned long flags;

	local_irq_save(flags);
	if (static_branch_likely(&apple_gl2_gxf_armed) ||
	    unlikely(READ_ONCE(apple_gl2_gxf_armed_flag)) ||
	    unlikely(READ_ONCE(apple_gl2_gxf_enabled_flag))) {
		ret = apple_gl2_genter(op, a0, a1, a2, a3, a4);
	} else {
		ret = apple_gl2_call_unarmed(op, a0, a1, a2, a3, a4);
	}
	local_irq_restore(flags);
	return ret;
}
NOKPROBE_SYMBOL(apple_gl2_call);

static noinline struct apple_gl2_ret __unmediated_text
apple_gl2_call_arm_cpu_unarmed(u64 op, u64 arm_flags)
{
	struct apple_gl2_ret ret;

	write_sysreg_s(APPLE_GXF_EN, SYS_APPLE_GXF_CONFIG);
	isb();
	ret = apple_gl2_genter(op, arm_flags, 0, 0, 0, 0);
	if (ret.rc == 0) {
		WRITE_ONCE(apple_gl2_gxf_armed_flag, true);
	} else {
		/* Failed before locking GXF; leave GXF disabled. */
		write_sysreg_s(0, SYS_APPLE_GXF_CONFIG);
		isb();
	}
	return ret;
}

struct apple_gl2_ret apple_gl2_call_arm_cpu(u64 op, u64 arm_flags)
{
	struct apple_gl2_ret ret;
	unsigned long flags;

	local_irq_save(flags);
	if (READ_ONCE(apple_gl2_gxf_enabled_flag)) {
		ret = apple_gl2_genter(op, arm_flags, 0, 0, 0, 0);
		if (ret.rc == 0)
			WRITE_ONCE(apple_gl2_gxf_armed_flag, true);
	} else {
		ret = apple_gl2_call_arm_cpu_unarmed(op, arm_flags);
	}
	local_irq_restore(flags);

	if (ret.rc == 0)
		apple_gl2_set_gxf_armed();

	return ret;
}

static s64 gl2_ftpm_call(u64 op, u64 arg0, u64 arg1, u64 arg2)
{
	return apple_gl2_call(op, arg0, arg1, arg2, 0, 0).rc;
}

struct gl2_map_ctx {
	unsigned long va_base;
	phys_addr_t phys_base;
};

static int gl2_ftpm_map_pte(pte_t *ptep, unsigned long addr, void *data)
{
	struct gl2_map_ctx *ctx = data;
	unsigned long off = addr - ctx->va_base;
	unsigned long pfn = (ctx->phys_base + off) >> PAGE_SHIFT;
	pgprot_t prot;

	if (off < GL2_FTPM_CODE_OFF + GL2_FTPM_CODE_SIZE)
		prot = PAGE_APPLE_GL2_RX;
	else if (off < GL2_FTPM_STATE_OFF + GL2_FTPM_STATE_SIZE)
		prot = PAGE_APPLE_GL2_RW;
	else if (off < GL2_FTPM_RO_OFF + GL2_FTPM_RO_SIZE)
		prot = PAGE_APPLE_GL2_RW_EL_RO;
	else if (off < GL2_FTPM_MBOX_OFF + GL2_FTPM_MBOX_SIZE)
		prot = PAGE_APPLE_GL2_RW_EL_RW;
	else
		prot = PAGE_APPLE_GL2_RW;

	/*
	 * Use set_pte() directly: the GL2 fTPM carveout is no-map (not in the
	 * kernel linear map) and slots 0/1/8 clear PTE_UXN. Calling set_pte_at()
	 * would trigger __sync_icache_dcache() on pte_user_exec() and fault
	 * touching the unmapped linear-map address of a no-map page.
	 */
	set_pte(ptep, pfn_pte(pfn, prot));
	return 0;
}

int apple_gl2_map_carveout(phys_addr_t phys_base, unsigned long *va_out)
{
	const struct gl2_ftpm_ro_view *ro;
	struct vm_struct *area;
	struct gl2_map_ctx mctx;
	unsigned long va_base;
	size_t res_size = 0;
	u32 ro_magic = 0, ro_ver = 0;
	int rc;

	if (!IS_ALIGNED(phys_base, GL2_FTPM_PAGE_SIZE))
		return -EINVAL;

	guard(mutex)(&apple_gl2_map_lock);
	if (apple_gl2_shared_va) {
		if (apple_gl2_shared_phys != phys_base)
			return -EBUSY;
		if (va_out)
			*va_out = apple_gl2_shared_va;
		return 0;
	}

	/*
	 * Prefer an early-reserved PMD-aligned VA window when present so the
	 * monitor carveout owns its level-3 page table exclusively and the
	 * monitor can freeze that table without affecting unrelated vmalloc
	 * allocations. Otherwise fall back to VM_IOREMAP so vread_iter() and
	 * /proc/kcore treat the carveout as an I/O hole instead of touching
	 * guarded-only CODE/STATE/STACKS pages.
	 */
	va_base = arm64_pgtable_reserved_va(&res_size);
	if (va_base && res_size >= GL2_FTPM_TOTAL_SIZE) {
		area = NULL;
	} else {
		area = get_vm_area(GL2_FTPM_TOTAL_SIZE, VM_IOREMAP);
		if (!area)
			return -ENOMEM;
		va_base = (unsigned long)area->addr;
	}
	mctx.va_base = va_base;
	mctx.phys_base = phys_base;

	rc = apply_to_page_range(&init_mm, va_base, GL2_FTPM_TOTAL_SIZE,
				 gl2_ftpm_map_pte, &mctx);
	if (rc)
		goto err_vm;

	flush_cache_vmap(va_base, va_base + GL2_FTPM_TOTAL_SIZE);
	flush_tlb_kernel_range(va_base, va_base + GL2_FTPM_TOTAL_SIZE);
	asm volatile("ic ialluis; dsb ish; isb" ::: "memory");

	ro = (const struct gl2_ftpm_ro_view *)(va_base + GL2_FTPM_RO_OFF);
	if (copy_from_kernel_nofault(&ro_magic, &ro->magic, sizeof(ro_magic)) ||
	    copy_from_kernel_nofault(&ro_ver, &ro->version, sizeof(ro_ver))) {
		pr_err("apple-gl2: fault reading RO_VIEW at va=%p phys=%pa (sprr_cfg=%#llx kperm=%#llx)\n",
		       ro, &phys_base,
		       read_sysreg_s(SYS_APPLE_SPRR_CONFIG),
		       read_sysreg_s(SYS_APPLE_SPRR_KERNEL));
		rc = -EFAULT;
		goto err_vm;
	}
	if (ro_magic != GL2_FTPM_RO_MAGIC || ro_ver != GL2_FTPM_ABI_VERSION) {
		pr_err("apple-gl2: bad RO_VIEW header (magic=%#x ver=%u)\n",
		       ro_magic, ro_ver);
		rc = -ENODEV;
		goto err_vm;
	}

	apple_gl2_shared_area = area;
	apple_gl2_shared_phys = phys_base;
	WRITE_ONCE(apple_gl2_shared_va, va_base);
	if (va_out)
		*va_out = va_base;
	return 0;

err_vm:
	vunmap_range(va_base, va_base + GL2_FTPM_TOTAL_SIZE);
	if (area)
		free_vm_area(area);
	return rc;
}

noinline int __unmediated_text apple_gl2_setup_boot_cpu(u64 lock_mode)
{
	unsigned long va_base = apple_gl2_get_va_base();
	unsigned int cpu = smp_processor_id();
	struct apple_gl2_ret ret, ping;
	unsigned long flags;
	u64 stack_top;

	if (!va_base || cpu >= GL2_FTPM_MAX_CPUS)
		return -EINVAL;

	stack_top = va_base + GL2_FTPM_STACKS_OFF +
		    (u64)(cpu + 1) * GL2_FTPM_CPU_STACK_SIZE;

	local_irq_save(flags);
	write_sysreg_s(APPLE_GXF_EN, SYS_APPLE_GXF_CONFIG);
	isb();
	if (read_sysreg_s(SYS_APPLE_GXF_ENTER) != va_base + GL2_FTPM_ENTRY_OFF) {
		write_sysreg_s(va_base + GL2_FTPM_SETUP_OFF, SYS_APPLE_GXF_ENTER);
		isb();
		ret = apple_gl2_genter(stack_top, lock_mode, 0, 0, 0, 0);
	} else {
		ret.rc = 0;
	}
	ping = ret.rc ? ret : apple_gl2_genter(GL2_FTPM_OP_PING, 0, 0, 0, 0, 0);
	write_sysreg_s(0, SYS_APPLE_GXF_CONFIG);
	isb();
	local_irq_restore(flags);

	if (ret.rc || ping.rc != GL2_FTPM_PING_MAGIC) {
		pr_err("apple-gl2: boot CPU%u GL2 setup failed (rc=%lld ping=%#llx)\n",
		       cpu, ret.rc, ping.rc);
		return -EIO;
	}
	return 0;
}

/*
 * Caller must hold IRQs disabled with APPLE_GXF_EN set so reads of
 * GXF_ENTER and GXF_ABORT are legal.
 *
 * This compares every EL2-readable register programmed by gl2_ftpm_setup().
 * It does not cover:
 *  - VBAR_GL1: not readable from EL2 with the GXF_CONFIG the kernel uses;
 *    the read is an undefined instruction. Every GL2 write of it also
 *    writes GXF_ABORT with the same base, so GXF_ABORT stands in for it.
 *  - SP_GL1: GL2-only and unreadable from EL2. On a core power-down reset,
 *    the GXF register block resets together; if SP_GL1 alone were zeroed,
 *    the first stack store on the next genter faults into VBAR_GL1 ->
 *    gl2_ftpm_abort with sp outside (STACKS_BASE, STACKS_END] and no
 *    GL2_FRAME_LIVE frame yet, so the standalone blob spins in .Labort_dead
 *    and the ptmon blob records GL2_PT_ABORT_SP_BELOW and halts or redirects
 *    to panic_entry_va rather than running silently (it cannot unwind to
 *    return -EFAULT). A hypothetical corruption to a mapped writable address
 *    would not be caught here.
 *  - SPRR_KERNEL, SPRR_USER, and SPRR_UMASK0 (plus SPRR_CONFIG_EL1 bits
 *    outside LOCK_CONFIG | LOCK_KERNEL_PERM): these are programmed by
 *    apple_sprr_init() on CPU entry/resume (arch/arm64/mm/proc.S and
 *    arch/arm64/kernel/hyp-stub.S), not by gl2_ftpm_setup(), so re-running
 *    gl2_ftpm_setup() would not restore them.
 */
static __always_inline bool gl2_ftpm_cpu_state_intact(unsigned long va_base)
{
	u64 sprr_mask = lock_sprr ?
		(APPLE_SPRR_LOCK_CONFIG | APPLE_SPRR_LOCK_KPERM) : 0;

	return read_sysreg_s(SYS_APPLE_GXF_ENTER) ==
		       va_base + GL2_FTPM_ENTRY_OFF &&
	       read_sysreg_s(SYS_APPLE_GXF_ABORT) ==
		       va_base + GL2_FTPM_ABORT_OFF &&
	       (read_sysreg_s(SYS_APPLE_SPRR_CONFIG) & sprr_mask) == sprr_mask;
}

static noinline bool __unmediated_text
gl2_ftpm_cpu_state_intact_unarmed(unsigned long va_base)
{
	unsigned long flags;
	u64 gxf_cfg;
	bool intact;

	local_irq_save(flags);
	gxf_cfg = read_sysreg_s(SYS_APPLE_GXF_CONFIG);
	if (!(gxf_cfg & APPLE_GXF_EN)) {
		write_sysreg_s(gxf_cfg | APPLE_GXF_EN, SYS_APPLE_GXF_CONFIG);
		isb();
	}
	intact = gl2_ftpm_cpu_state_intact(va_base);
	if (!(gxf_cfg & APPLE_GXF_EN)) {
		write_sysreg_s(gxf_cfg, SYS_APPLE_GXF_CONFIG);
		isb();
	}
	local_irq_restore(flags);
	return intact;
}
NOKPROBE_SYMBOL(gl2_ftpm_cpu_state_intact_unarmed);

static noinline int __unmediated_text
gl2_ftpm_cpu_online_unarmed(struct gl2_ftpm_priv *priv, unsigned int cpu)
{
	struct apple_gl2_ret ret, ping;
	unsigned long flags;
	u64 stack_top;

	stack_top = priv->va_base + GL2_FTPM_STACKS_OFF +
		    (u64)(cpu + 1) * GL2_FTPM_CPU_STACK_SIZE;

	local_irq_save(flags);
	write_sysreg_s(APPLE_GXF_EN, SYS_APPLE_GXF_CONFIG);
	isb();
	if (!gl2_ftpm_cpu_state_intact(priv->va_base)) {
		write_sysreg_s(priv->va_base + GL2_FTPM_SETUP_OFF, SYS_APPLE_GXF_ENTER);
		isb();
		ret = apple_gl2_genter(stack_top, lock_sprr ? 1ULL : 0ULL,
				       0, 0, 0, 0);
	} else {
		ret.rc = 0;
	}
	ping = ret.rc ? ret : apple_gl2_genter(GL2_FTPM_OP_PING, 0, 0, 0, 0, 0);
	write_sysreg_s(0, SYS_APPLE_GXF_CONFIG);
	isb();
	local_irq_restore(flags);

	if (ret.rc || ping.rc != GL2_FTPM_PING_MAGIC) {
		dev_err_ratelimited(priv->dev,
				    "CPU%u GL2 setup failed (rc=%lld ping=%#llx)\n",
				    cpu, ret.rc, ping.rc);
		return -EIO;
	}
	return 0;
}

static int gl2_ftpm_cpu_online(unsigned int cpu)
{
	struct gl2_ftpm_priv *priv = gl2_ftpm_global;
	struct apple_gl2_ret ping;

	if (!priv)
		return 0;
	if (cpu >= GL2_FTPM_MAX_CPUS)
		return -ERANGE;

	/*
	 * When the GL2 monitor has already armed every CPU (boot CPU in
	 * early_initcall and secondaries in the bootloader reset path), GXF
	 * is permanently enabled and locked: never write GXF_CONFIG/GXF_ENTER.
	 */
	if (apple_gl2_is_gxf_armed()) {
		ping = apple_gl2_call(GL2_FTPM_OP_PING, 0, 0, 0, 0, 0);
		if (ping.rc != GL2_FTPM_PING_MAGIC) {
			dev_err(priv->dev,
				"CPU%u armed GL2 ping failed (ping=%#llx)\n",
				cpu, ping.rc);
			return -EIO;
		}
		return 0;
	}

	return gl2_ftpm_cpu_online_unarmed(priv, cpu);
}

static int gl2_ftpm_cpu_pm_notify(struct notifier_block *nb,
				  unsigned long cmd, void *v)
{
	struct gl2_ftpm_priv *priv =
		container_of(nb, struct gl2_ftpm_priv, cpu_pm_nb);
	unsigned int cpu = smp_processor_id();

	if (cmd != CPU_PM_EXIT && cmd != CPU_CLUSTER_PM_EXIT)
		return NOTIFY_OK;
	/* When ptmon is armed, deep-sleep wake is handled by the reset stub. */
	if (apple_gl2_is_gxf_armed() || cpu >= GL2_FTPM_MAX_CPUS)
		return NOTIFY_OK;

	/*
	 * Common idle-exit path: bracket the compare with GXF enable/restore
	 * (keeping the earlier returns free of any register access) and skip
	 * setup plus GL2 PING when all checked registers remain intact.
	 */
	if (likely(gl2_ftpm_cpu_state_intact_unarmed(priv->va_base)))
		return NOTIFY_OK;

	if (gl2_ftpm_cpu_online_unarmed(priv, cpu))
		dev_err_ratelimited(priv->dev,
				    "CPU%u GL2 re-arm failed on PM exit\n", cpu);
	return NOTIFY_OK;
}

static void gl2_ftpm_run_selftest(struct gl2_ftpm_priv *priv)
{
	struct gl2_ftpm_selftest *st = &priv->selftest;
	u64 tmp = 0xdeadbeefcafebabeULL;
	u32 magic = 0;

	/*
	 * Once GXF is enabled and locked, a normal-EL2 permission fault on any
	 * page that GL2 can access (CODE, STATE, RO_VIEW write) is delivered
	 * to GXF_ABORT_EL1 rather than the kernel's exception vectors, so the
	 * kernel's extable fixup never runs. Skip the deliberate-fault probes
	 * while armed and keep every non-faulting check.
	 */
	if (apple_gl2_is_gxf_armed()) {
		st->fault_tests_skipped = true;
		st->el2_read_code_blocked = false;
		st->el2_read_state_blocked = false;
		st->el2_write_state_blocked = false;
		st->el2_write_ro_blocked = false;
	} else {
		st->fault_tests_skipped = false;
		st->el2_read_code_blocked =
			copy_from_kernel_nofault(&tmp,
						 (void *)(priv->va_base + GL2_FTPM_CODE_OFF),
						 sizeof(tmp)) == -EFAULT;
		st->el2_read_state_blocked =
			copy_from_kernel_nofault(&tmp,
						 (void *)(priv->va_base + GL2_FTPM_STATE_OFF),
						 sizeof(tmp)) == -EFAULT;
		st->el2_write_state_blocked =
			copy_to_kernel_nofault((void *)(priv->va_base + GL2_FTPM_STATE_OFF),
					       &tmp, sizeof(tmp)) == -EFAULT;
		st->el2_write_ro_blocked =
			copy_to_kernel_nofault((void *)(priv->va_base + GL2_FTPM_RO_OFF),
					       &magic, sizeof(magic)) == -EFAULT;
	}

	st->el2_read_ro_ok =
		copy_from_kernel_nofault(&magic,
					 (void *)(priv->va_base + GL2_FTPM_RO_OFF),
					 sizeof(magic)) == 0 &&
		magic == GL2_FTPM_RO_MAGIC;
	/* Only CPUs the hotplug callback set up have anywhere to genter to. */
	st->gl2_ping_ok = gl2_ftpm_global == priv &&
		gl2_ftpm_call(GL2_FTPM_OP_PING, 0, 0, 0) == GL2_FTPM_PING_MAGIC;
	st->sprr_config = read_sysreg_s(SYS_APPLE_SPRR_CONFIG);
	st->gxf_config = read_sysreg_s(SYS_APPLE_GXF_CONFIG);
}

static int gl2_ftpm_tpm_send(struct tpm_chip *chip, u8 *buf, size_t bufsiz,
			     size_t cmd_len)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(chip->dev.parent);
	struct gl2_ftpm_mailbox *mbox = priv->mbox;
	u32 ordinal;
	s64 rc;

	if (cmd_len < TPM_HEADER_SIZE || cmd_len > GL2_FTPM_MAX_TPM_BUF ||
	    cmd_len > bufsiz)
		return -EINVAL;

	ordinal = get_unaligned_be32(buf + 6);

	mutex_lock(&priv->lock);
	memcpy(mbox->cmd_buf, buf, cmd_len);
	mbox->cmd_len = cmd_len;
	rc = gl2_ftpm_call(GL2_FTPM_OP_SUBMIT_TPM2, cmd_len, 0, 0);
	if (rc < 0)
		goto out;
	if (rc < TPM_HEADER_SIZE || rc > GL2_FTPM_MAX_TPM_BUF || rc > bufsiz) {
		rc = -EIO;
		goto out;
	}

	/* Validate the same snapshot that the TPM core will consume. */
	memcpy(buf, mbox->resp_buf, rc);
	if (get_unaligned_be32(buf + offsetof(struct tpm_header, length)) != rc) {
		memzero_explicit(buf, rc);
		rc = -EIO;
	} else if (ordinal == GL2_FTPM_TPM2_CC_EVICT_CONTROL &&
		   get_unaligned_be32(buf + 6) == 0) {
		atomic64_inc(&priv->nv_dirty);
	}
out:
	/* Create and Unseal can leave plaintext in either shared buffer. */
	memzero_explicit(mbox->cmd_buf, cmd_len);
	memzero_explicit(mbox->resp_buf, sizeof(mbox->resp_buf));
	mutex_unlock(&priv->lock);
	return rc;
}

static_assert(offsetof(struct gl2_ftpm_ro_view, attest_magic) == 0x2348);
static_assert(offsetof(struct gl2_ftpm_ro_view, tcg_log) == 0x2354);
static_assert(sizeof(struct gl2_ftpm_ro_view) <= GL2_FTPM_PAGE_SIZE);
static_assert(sizeof(struct gl2_ftpm_attest_reply) == 348);

static bool gl2_ftpm_has_attestation(const struct gl2_ftpm_ro_view *ro)
{
	return ro && ro->attest_magic == GL2_FTPM_ATTEST_MAGIC &&
	       ro->attest_version == GL2_FTPM_ATTEST_VERSION;
}

static int gl2_ftpm_do_attest_quote(struct gl2_ftpm_priv *priv,
				    const u8 nonce[GL2_FTPM_SHA256_SIZE],
				    struct gl2_ftpm_attest_reply *out)
{
	s64 rc;

	lockdep_assert_held(&priv->lock);

	memcpy(priv->mbox->cmd_buf, nonce, GL2_FTPM_SHA256_SIZE);
	priv->mbox->cmd_len = GL2_FTPM_SHA256_SIZE;
	rc = gl2_ftpm_call(GL2_FTPM_OP_ATTEST_QUOTE, 0, 0, 0);
	if (rc == sizeof(*out)) {
		memcpy(out, priv->mbox->resp_buf, sizeof(*out));
		rc = 0;
	} else if (rc >= 0) {
		rc = -EPROTO;
	}
	memzero_explicit(priv->mbox->cmd_buf, GL2_FTPM_SHA256_SIZE);
	if (rc)
		return (int)rc;

	/* extraData follows the header and SHA-256 qualified name. */
	if (out->magic != GL2_FTPM_ATTEST_MAGIC ||
	    out->version != GL2_FTPM_ATTEST_VERSION ||
	    get_unaligned_be16(out->tpms + 42) != GL2_FTPM_SHA256_SIZE ||
	    memcmp(out->tpms + 44, nonce, GL2_FTPM_SHA256_SIZE))
		return -EPROTO;

	return 0;
}

int apple_gl2_ftpm_attest_quote(const u8 nonce[32],
				struct gl2_ftpm_attest_reply *out)
{
	struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);

	if (!priv || !READ_ONCE(priv->active))
		return -ENODEV;
	if (!gl2_ftpm_has_attestation(priv->ro))
		return -EOPNOTSUPP;
	if (!nonce || !out || !memchr_inv(nonce, 0, GL2_FTPM_SHA256_SIZE))
		return -EINVAL;

	guard(mutex)(&priv->lock);
	return gl2_ftpm_do_attest_quote(priv, nonce, out);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_attest_quote);

/*
 * Aura emits one SHA-256 bank and tagged boot events. Check record
 * boundaries before passing the snapshot to the generic TPM2 iterator.
 */
static bool gl2_ftpm_valid_log(const u8 *log, u32 len)
{
	u32 pos = 65;

	if (len <= pos || get_unaligned_le32(log + 28) != 33 ||
	    memcmp(log + 32, "Spec ID Event03", 16) ||
	    get_unaligned_le32(log + 56) != 1 ||
	    get_unaligned_le16(log + 60) != TPM_ALG_SHA256 ||
	    get_unaligned_le16(log + 62) != GL2_FTPM_SHA256_SIZE)
		return false;

	while (pos < len) {
		const u8 *event = log + pos;
		u32 size;

		if (len - pos < 50 || get_unaligned_le32(event + 8) != 1 ||
		    get_unaligned_le16(event + 12) != TPM_ALG_SHA256)
			return false;
		size = get_unaligned_le32(event + 46);
		if (size > len - pos - 50)
			return false;
		pos += 50 + size;
	}
	return true;
}

static int gl2_ftpm_read_log(struct tpm_chip *chip)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(chip->dev.parent);
	const struct gl2_ftpm_ro_view *ro = READ_ONCE(priv->ro);
	struct device_node *np = priv->dev->of_node;
	u32 len;
	u8 *log;

	/* Prefer a complete handoff over the initial Aura measurements. */
	if (of_property_present(np, "linux,sml-base") ||
	    of_property_present(np, "memory-region") || !gl2_ftpm_has_attestation(ro))
		return -ENODEV;

	len = ro->tcg_log_len;
	if (len < 65 || len > sizeof(ro->tcg_log))
		return -EPROTO;

	/* The TPM2 iterator expects a terminator beyond the last event. */
	log = devm_kzalloc(&chip->dev, len + sizeof(struct tcg_pcr_event2_head),
			   GFP_KERNEL);
	if (!log)
		return -ENOMEM;
	memcpy(log, ro->tcg_log, len);
	if (!gl2_ftpm_valid_log(log, len))
		return -EPROTO;
	chip->log.bios_event_log = log;
	chip->log.bios_event_log_end = log + len + 1;
	return EFI_TCG2_EVENT_LOG_FORMAT_TCG_2;
}

static const struct tpm_class_ops gl2_ftpm_tpm_ops = {
	.read_log = gl2_ftpm_read_log,
	.flags = TPM_OPS_AUTO_STARTUP,
	.send = gl2_ftpm_tpm_send,
};

/* --- Sysfs inspection & demonstration attributes --- */

static ssize_t selftest_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	struct gl2_ftpm_selftest *st = &priv->selftest;
	ssize_t len;

	mutex_lock(&priv->init_lock);
	if (!priv->ro) {
		mutex_unlock(&priv->init_lock);
		return -ENODEV;
	}
	gl2_ftpm_run_selftest(priv);
	len = sysfs_emit(buf,
		"el2_read_code_blocked:   %s (G:RX, N:--)\n"
		"el2_read_state_blocked:  %s (G:RW, N:--)\n"
		"el2_write_state_blocked: %s (G:RW, N:--)\n"
		"el2_read_ro_view:        %s (G:RW, N:RO)\n"
		"el2_write_ro_blocked:    %s (G:RW, N:RO)\n"
		"gl2_genter_ping:         %s (GL2T)\n"
		"sprr_config:             %#llx (lock_cfg=%d lock_uperm=%d lock_kperm=%d)\n"
		"gxf_config:              %#llx\n"
		"ak_id:                   %*phN\n",
		st->fault_tests_skipped ? "SKIP (GXF armed)" :
			(st->el2_read_code_blocked ? "PASS" : "FAIL"),
		st->fault_tests_skipped ? "SKIP (GXF armed)" :
			(st->el2_read_state_blocked ? "PASS" : "FAIL"),
		st->fault_tests_skipped ? "SKIP (GXF armed)" :
			(st->el2_write_state_blocked ? "PASS" : "FAIL"),
		st->el2_read_ro_ok ? "PASS" : "FAIL",
		st->fault_tests_skipped ? "SKIP (GXF armed)" :
			(st->el2_write_ro_blocked ? "PASS" : "FAIL"),
		st->gl2_ping_ok ? "PASS" : "FAIL",
		st->sprr_config,
		!!(st->sprr_config & APPLE_SPRR_LOCK_CONFIG),
		!!(st->sprr_config & APPLE_SPRR_LOCK_UPERM),
		!!(st->sprr_config & APPLE_SPRR_LOCK_KPERM),
		st->gxf_config,
		GL2_FTPM_SHA256_SIZE, priv->ro->ak_id);
	mutex_unlock(&priv->init_lock);
	return len;
}
static DEVICE_ATTR_ADMIN_RO(selftest);

static ssize_t event_log_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	const struct gl2_ftpm_ro_view *ro = READ_ONCE(priv->ro);
	int len = 0;
	u32 cnt;

	if (!ro)
		return -ENODEV;
	cnt = min_t(u32, ro->event_count, GL2_FTPM_MAX_EVENTS);

	len += sysfs_emit_at(buf, len, "pcr_gen=%u cmd_count=%llu boot_mask=%#x events=%u\n",
			     ro->pcr_gen, ro->cmd_count, ro->boot_measured_mask, cnt);
	for (u32 i = 0; i < cnt && len < PAGE_SIZE - 160; i++) {
		const struct gl2_ftpm_event *ev = &ro->log[i];

		len += sysfs_emit_at(buf, len, "[%2u] pcr=%2u type=%u %*phN %.60s\n",
				     i, ev->pcr_index, ev->event_type,
				     GL2_FTPM_SHA256_SIZE, ev->digest, ev->desc);
	}
	return len;
}
static DEVICE_ATTR_RO(event_log);

static ssize_t ro_pcrs_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	const struct gl2_ftpm_ro_view *ro = READ_ONCE(priv->ro);
	int len = 0;

	if (!ro)
		return -ENODEV;

	for (u32 i = 0; i < GL2_FTPM_PCR_COUNT && len < PAGE_SIZE - 80; i++)
		len += sysfs_emit_at(buf, len, "pcr%02u: %*phN\n",
				     i, GL2_FTPM_SHA256_SIZE, ro->pcrs[i]);
	return len;
}
static DEVICE_ATTR_RO(ro_pcrs);

static ssize_t quote_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	u8 nonce[GL2_FTPM_SHA256_SIZE];
	size_t len = count;

	if (len && buf[len - 1] == '\n')
		len--;
	if (len != 2 * sizeof(nonce) || hex2bin(nonce, buf, sizeof(nonce)) ||
	    !memchr_inv(nonce, 0, sizeof(nonce)))
		return -EINVAL;

	guard(mutex)(&priv->lock);
	memcpy(priv->quote_nonce, nonce, sizeof(nonce));
	return count;
}

static int quote_field(char *buf, int pos, const char *name, const u8 *data, size_t size)
{
	pos += sysfs_emit_at(buf, pos, "%s=", name);
	bin2hex(buf + pos, data, size);
	pos += 2 * size;
	return pos + sysfs_emit_at(buf, pos, "\n");
}

static ssize_t quote_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	struct gl2_ftpm_attest_reply q;
	const size_t n = sizeof(priv->quote_nonce);
	int pos, rc;

	if (!READ_ONCE(priv->active))
		return -ENODEV;
	if (!gl2_ftpm_has_attestation(priv->ro))
		return -EOPNOTSUPP;

	scoped_guard(mutex, &priv->lock) {
		if (!memchr_inv(priv->quote_nonce, 0, n))
			return -ENODATA;
		rc = gl2_ftpm_do_attest_quote(priv, priv->quote_nonce, &q);
		if (rc)
			return rc;
	}

	/* %*ph is limited to 64 bytes. Encode the full wire objects. */
	pos = quote_field(buf, 0, "ak_spki", q.ak_spki, sizeof(q.ak_spki));
	pos = quote_field(buf, pos, "tpms", q.tpms, sizeof(q.tpms));
	pos = quote_field(buf, pos, "sig", q.sig, sizeof(q.sig));
	return quote_field(buf, pos, "binding_digest", q.binding_digest, sizeof(q.binding_digest));
}
static DEVICE_ATTR_ADMIN_RW(quote);

/* Write "<hex_pcr_mask> <plaintext>" to seal; read returns hex sealed blob. */
static ssize_t seal_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	const char *sep = memchr(buf, ' ', count);
	char mask_str[16];
	u32 pcr_mask = 0;
	const char *pt;
	size_t pt_len;
	s64 rc;

	if (!READ_ONCE(priv->active))
		return -ENODEV;
	if (!sep || sep == buf || (size_t)(sep - buf) >= sizeof(mask_str))
		return -EINVAL;
	memcpy(mask_str, buf, sep - buf);
	mask_str[sep - buf] = '\0';
	if (kstrtou32(mask_str, 16, &pcr_mask))
		return -EINVAL;

	pt = sep + 1;
	pt_len = count - (size_t)(pt - buf);
	while (pt_len && (pt[pt_len - 1] == '\n' || pt[pt_len - 1] == '\r'))
		pt_len--;
	if (!pt_len || pt_len > GL2_FTPM_MAX_SEAL_LEN)
		return -EINVAL;

	mutex_lock(&priv->lock);
	memcpy(priv->mbox->cmd_buf, pt, pt_len);
	rc = gl2_ftpm_call(GL2_FTPM_OP_SEAL, pcr_mask, pt_len, 0);
	if (rc > 0 && (size_t)rc <= sizeof(priv->last_sealed)) {
		memcpy(priv->last_sealed, priv->mbox->resp_buf, (size_t)rc);
		priv->last_sealed_len = (size_t)rc;
	}
	mutex_unlock(&priv->lock);

	return rc > 0 ? (ssize_t)count : (ssize_t)rc;
}

static ssize_t seal_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	char *end;
	ssize_t len;

	mutex_lock(&priv->lock);
	if (!priv->last_sealed_len || priv->last_sealed_len * 2 + 2 > PAGE_SIZE) {
		mutex_unlock(&priv->lock);
		return 0;
	}
	end = bin2hex(buf, priv->last_sealed, priv->last_sealed_len);
	*end++ = '\n';
	*end = '\0';
	len = end - buf;
	mutex_unlock(&priv->lock);
	return len;
}
static DEVICE_ATTR_ADMIN_RW(seal);

/* Write hex sealed blob to unseal; read returns plaintext (or write fails -EACCES). */
static ssize_t unseal_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	size_t hex_len = count;
	size_t blob_len;
	s64 rc;

	if (!READ_ONCE(priv->active))
		return -ENODEV;
	while (hex_len && (buf[hex_len - 1] == '\n' || buf[hex_len - 1] == '\r' ||
			   buf[hex_len - 1] == ' '))
		hex_len--;
	if (!hex_len || (hex_len & 1))
		return -EINVAL;
	blob_len = hex_len / 2;
	if (blob_len > sizeof(priv->last_sealed))
		return -EINVAL;

	mutex_lock(&priv->lock);
	if (hex2bin(priv->mbox->cmd_buf, buf, blob_len)) {
		mutex_unlock(&priv->lock);
		return -EINVAL;
	}
	rc = gl2_ftpm_call(GL2_FTPM_OP_UNSEAL, blob_len, 0, 0);
	if (rc > 0 && (size_t)rc <= sizeof(priv->last_unsealed)) {
		memcpy(priv->last_unsealed, priv->mbox->resp_buf, (size_t)rc);
		priv->last_unsealed_len = (size_t)rc;
		priv->last_unseal_rc = 0;
	} else {
		priv->last_unsealed_len = 0;
		priv->last_unseal_rc = rc < 0 ? (int)rc : -EIO;
	}
	mutex_unlock(&priv->lock);

	return rc > 0 ? (ssize_t)count : (ssize_t)priv->last_unseal_rc;
}

static ssize_t unseal_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	ssize_t len;

	mutex_lock(&priv->lock);
	if (priv->last_unseal_rc) {
		int rc = priv->last_unseal_rc;

		mutex_unlock(&priv->lock);
		return rc;
	}
	len = sysfs_emit(buf, "%.*s\n", (int)priv->last_unsealed_len,
			 priv->last_unsealed);
	mutex_unlock(&priv->lock);
	return len;
}
/* The plaintext is for whoever could unseal it: not for every local user. */
static DEVICE_ATTR_ADMIN_RW(unseal);

static u64 gl2_ftpm_nv_gen(struct gl2_ftpm_priv *priv)
{
	u64 gen = (u64)atomic64_read(&priv->nv_dirty);
	u64 rev;

	if (!apple_sep_fv_xart_kind1_revision_noblock(&rev))
		gen += rev;
	return gen;
}

static ssize_t nv_dirty_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%llu\n", gl2_ftpm_nv_gen(priv));
}
static DEVICE_ATTR_ADMIN_RO(nv_dirty);

/* --- Root-only /dev/apple-gl2-ftpm-nv atomic persistent-NV export --- */

struct gl2_ftpm_nv_file_ctx {
	struct mutex lock;
	u64 expected_floor;
	bool has_expected_floor;
};

static void gl2_ftpm_clear_pending_ratchet(struct gl2_ftpm_priv *priv)
{
	kfree_sensitive(priv->pending_ratchet_rec);
	priv->pending_ratchet_rec = NULL;
	priv->pending_ratchet_len = 0;
	memzero_explicit(priv->pending_ratchet_uuid,
			 sizeof(priv->pending_ratchet_uuid));
}

static int gl2_ftpm_drain_pending_ratchet_locked(struct gl2_ftpm_priv *priv)
{
	int rc;

	if (!priv)
		return -ENODEV;
	if (!priv->pending_ratchet_rec)
		return 0;

#if IS_ENABLED(CONFIG_APPLE_SEP_FV_INTERFACE)
	rc = apple_sep_fv_retire_volume_key(priv->pending_ratchet_uuid,
					    priv->pending_ratchet_rec,
					    priv->pending_ratchet_len);
	if (!rc || rc == -ENOENT) {
		gl2_ftpm_clear_pending_ratchet(priv);
		return 0;
	}
	return rc;
#else
	gl2_ftpm_clear_pending_ratchet(priv);
	return -EOPNOTSUPP;
#endif
}

static int gl2_ftpm_ratchet_sep_xart_locked(struct gl2_ftpm_priv *priv)
{
#if IS_ENABLED(CONFIG_APPLE_SEP_FV_INTERFACE)
	u8 *rec;
	u8 uuid[16];
	u64 rev_before = 0, rev_after = 0;
	size_t rec_len = APPLE_SEP_FV_MAX_VOLUME_KEY_RECORD_SIZE;
	bool had_pending, have_rev_before = false;
	int rc, ret_rc;

	if (!priv)
		return -ENODEV;

	/*
	 * Caller holds chip->tpm_mutex. If a previous ratchet created a dummy
	 * volume-key record whose immediate retirement failed, retire that
	 * record first before ever creating another so transient failures
	 * never leak unbounded volume-key records in SEP xART. If retiring
	 * that stashed record itself advances SEP xART kind=1 revision, the
	 * requested ratchet is already satisfied.
	 */
	had_pending = priv->pending_ratchet_rec != NULL;
	if (had_pending)
		have_rev_before = !apple_sep_fv_xart_kind1_revision(&rev_before);
	rc = gl2_ftpm_drain_pending_ratchet_locked(priv);
	if (rc)
		return rc;
	if (had_pending && have_rev_before &&
	    !apple_sep_fv_xart_kind1_revision(&rev_after) &&
	    rev_after > rev_before)
		return 0;

	rec = kzalloc(APPLE_SEP_FV_MAX_VOLUME_KEY_RECORD_SIZE, GFP_KERNEL);
	if (!rec)
		return -ENOMEM;

	get_random_bytes(uuid, sizeof(uuid));
	uuid[0] |= 0x01;
	rc = apple_sep_fv_new_volume_key(uuid, rec, &rec_len);
	if (!rc) {
		ret_rc = apple_sep_fv_retire_volume_key(uuid, rec, rec_len);
		if (ret_rc) {
			if (ret_rc != -ENOENT) {
				priv->pending_ratchet_rec = rec;
				priv->pending_ratchet_len = rec_len;
				memcpy(priv->pending_ratchet_uuid, uuid,
				       sizeof(uuid));
				rec = NULL;
			}
			rc = ret_rc;
		}
	}
	kfree_sensitive(rec);
	memzero_explicit(uuid, sizeof(uuid));
	return rc;
#else
	return -EOPNOTSUPP;
#endif
}

static int gl2_ftpm_export_nv_locked(struct gl2_ftpm_priv *priv,
				     u64 caller_floor, u64 *floor_out,
				     u64 *dirty_gen_out,
				     struct gl2_ftpm_nv_blob *out)
{
	u64 sep_xart_rev_floor = 0;
	u64 mon_floor;
	u64 dirty_gen;
	s64 rc;
	int ret;

	if (!priv || !READ_ONCE(priv->active) || !priv->chip || !out)
		return -ENODEV;

	/*
	 * Match the TPM core's lock hierarchy (chip->tpm_mutex -> priv->lock)
	 * so persistent-handle NV export and SEP xART ratcheting are
	 * serialized with TPM2_CC_EvictControl and APPLE_GL2_FTPM_NV_IOC_RATCHET_SEP.
	 */
	ret = tpm_try_get_ops(priv->chip);
	if (ret)
		return ret;

	ret = gl2_ftpm_drain_pending_ratchet_locked(priv);
	if (ret) {
		tpm_put_ops(priv->chip);
		return ret;
	}

	ret = apple_sep_fv_xart_kind1_revision(&sep_xart_rev_floor);
	if (ret) {
		tpm_put_ops(priv->chip);
		return ret;
	}
	if (caller_floor && caller_floor != sep_xart_rev_floor) {
		tpm_put_ops(priv->chip);
		return -EINVAL;
	}

	/*
	 * GL2 requires every NV export to carry a strictly advancing SEP xART
	 * anti-rollback floor (> st->sep_rev_floor). Check the monitor's
	 * active floor up front and ratchet once when kernel-managed floor
	 * selection (caller_floor == 0) sees live_rev <= mon_floor, rather
	 * than retrying blindly on -EACCES.
	 */
	mon_floor = apple_gl2_ptmon_sep_rev_floor();
	if (!caller_floor && sep_xart_rev_floor <= mon_floor) {
		ret = gl2_ftpm_ratchet_sep_xart_locked(priv);
		if (!ret)
			ret = apple_sep_fv_xart_kind1_revision(&sep_xart_rev_floor);
		if (ret) {
			tpm_put_ops(priv->chip);
			return ret;
		}
		if (sep_xart_rev_floor <= mon_floor) {
			tpm_put_ops(priv->chip);
			return -EACCES;
		}
	}

	mutex_lock(&priv->lock);
	dirty_gen = (u64)atomic64_read(&priv->nv_dirty);
	memzero_explicit(priv->mbox->resp_buf, sizeof(*out));
	rc = gl2_ftpm_call(GL2_FTPM_OP_EXPORT_NV, sep_xart_rev_floor, 0, 0);
	if (rc == (s64)sizeof(*out) || rc == 0) {
		memcpy(out, priv->mbox->resp_buf, sizeof(*out));
		ret = 0;
	} else if (rc < 0) {
		ret = (int)rc;
	} else {
		ret = -EPROTO;
	}
	memzero_explicit(priv->mbox->resp_buf, sizeof(*out));
	mutex_unlock(&priv->lock);

	tpm_put_ops(priv->chip);

	if (ret)
		return ret;
	if (out->magic != GL2_FTPM_NV_MAGIC ||
	    out->version != GL2_FTPM_NV_VERSION ||
	    out->sep_xart_rev_floor != sep_xart_rev_floor) {
		memzero_explicit(out, sizeof(*out));
		return -EPROTO;
	}
	if (floor_out)
		*floor_out = sep_xart_rev_floor;
	if (dirty_gen_out)
		*dirty_gen_out = dirty_gen + sep_xart_rev_floor;
	return 0;
}

static int gl2_ftpm_nv_open(struct inode *inode, struct file *file)
{
	struct gl2_ftpm_nv_file_ctx *ctx;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ctx = kzalloc_obj(*ctx, GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_init(&ctx->lock);
	file->private_data = ctx;
	return 0;
}

static int gl2_ftpm_nv_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static ssize_t gl2_ftpm_nv_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct gl2_ftpm_nv_file_ctx *ctx = file->private_data;
	u64 floor, live_floor = 0;
	int rc;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!ctx || count != sizeof(floor))
		return -EINVAL;
	if (copy_from_user(&floor, ubuf, sizeof(floor)))
		return -EFAULT;

	rc = apple_sep_fv_xart_kind1_revision(&live_floor);
	if (rc)
		return rc;
	if (floor && floor != live_floor)
		return -EINVAL;

	mutex_lock(&ctx->lock);
	ctx->expected_floor = floor;
	ctx->has_expected_floor = floor != 0;
	*ppos = 0;
	mutex_unlock(&ctx->lock);
	return sizeof(floor);
}

static ssize_t gl2_ftpm_nv_read(struct file *file, char __user *ubuf,
				size_t count, loff_t *ppos)
{
	struct gl2_ftpm_nv_file_ctx *ctx = file->private_data;
	struct gl2_ftpm_priv *priv;
	struct gl2_ftpm_nv_blob *blob;
	u64 caller_floor;
	int rc;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!ctx)
		return -EINVAL;

	guard(rwsem_read)(&gl2_ftpm_global_rwsem);
	priv = READ_ONCE(gl2_ftpm_global);
	if (!priv || !READ_ONCE(priv->active))
		return -ENODEV;

	mutex_lock(&ctx->lock);
	if (*ppos >= (loff_t)sizeof(*blob)) {
		mutex_unlock(&ctx->lock);
		return 0;
	}
	if (*ppos != 0 || count < sizeof(*blob)) {
		mutex_unlock(&ctx->lock);
		return -EINVAL;
	}
	caller_floor = ctx->has_expected_floor ? ctx->expected_floor : 0;

	blob = kzalloc_obj(*blob, GFP_KERNEL);
	if (!blob) {
		mutex_unlock(&ctx->lock);
		return -ENOMEM;
	}

	rc = gl2_ftpm_export_nv_locked(priv, caller_floor, NULL, NULL, blob);
	if (!rc) {
		if (copy_to_user(ubuf, blob, sizeof(*blob)))
			rc = -EFAULT;
		else
			*ppos = sizeof(*blob);
	}
	kfree_sensitive(blob);
	mutex_unlock(&ctx->lock);
	return rc ? rc : (ssize_t)sizeof(*blob);
}

static long gl2_ftpm_nv_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	struct gl2_ftpm_priv *priv;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	guard(rwsem_read)(&gl2_ftpm_global_rwsem);
	priv = READ_ONCE(gl2_ftpm_global);
	if (!priv || !READ_ONCE(priv->active))
		return -ENODEV;

	switch (cmd) {
	case APPLE_GL2_FTPM_NV_IOC_EXPORT: {
		struct apple_gl2_ftpm_nv_export_req *req;
		u64 caller_floor;
		int rc;

		if (copy_from_user(&caller_floor, uarg, sizeof(caller_floor)))
			return -EFAULT;

		req = kzalloc_obj(*req, GFP_KERNEL);
		if (!req)
			return -ENOMEM;

		rc = gl2_ftpm_export_nv_locked(priv, caller_floor,
					       &req->sep_xart_rev_floor,
					       &req->nv_dirty_gen,
					       &req->blob);
		if (!rc && copy_to_user(uarg, req, sizeof(*req)))
			rc = -EFAULT;
		kfree_sensitive(req);
		return rc;
	}
	case APPLE_GL2_FTPM_NV_IOC_GET_DIRTY: {
		u64 gen = gl2_ftpm_nv_gen(priv);

		return copy_to_user(uarg, &gen, sizeof(gen)) ? -EFAULT : 0;
	}
	case APPLE_GL2_FTPM_NV_IOC_RATCHET_SEP: {
		int rc;

		if (!priv->chip)
			return -ENODEV;
		rc = tpm_try_get_ops(priv->chip);
		if (rc)
			return rc;
		rc = gl2_ftpm_ratchet_sep_xart_locked(priv);
		tpm_put_ops(priv->chip);
		return rc;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations gl2_ftpm_nv_fops = {
	.owner		= THIS_MODULE,
	.open		= gl2_ftpm_nv_open,
	.release	= gl2_ftpm_nv_release,
	.write		= gl2_ftpm_nv_write,
	.read		= gl2_ftpm_nv_read,
	.unlocked_ioctl	= gl2_ftpm_nv_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.llseek		= default_llseek,
};

static void gl2_ftpm_deactivate(struct gl2_ftpm_priv *priv)
{
	if (priv->nv_misc_registered) {
		misc_deregister(&priv->nv_miscdev);
		priv->nv_misc_registered = false;
	}

	down_write(&gl2_ftpm_global_rwsem);
	WRITE_ONCE(priv->active, false);
	if (READ_ONCE(gl2_ftpm_global) == priv)
		WRITE_ONCE(gl2_ftpm_global, NULL);
	up_write(&gl2_ftpm_global_rwsem);

	if (priv->chip) {
		if (priv->pending_ratchet_rec && !tpm_try_get_ops(priv->chip)) {
			(void)gl2_ftpm_drain_pending_ratchet_locked(priv);
			tpm_put_ops(priv->chip);
		}
		tpm_chip_unregister(priv->chip);
		put_device(&priv->chip->dev);
		priv->chip = NULL;
	}

	if (priv->pm_registered) {
		cpu_pm_unregister_notifier(&priv->cpu_pm_nb);
		priv->pm_registered = false;
	}
	if (priv->hp_registered) {
		cpuhp_remove_state_nocalls(priv->hp_state);
		priv->hp_registered = false;
	}

	if (priv->pending_ratchet_rec)
		(void)gl2_ftpm_drain_pending_ratchet_locked(priv);
	gl2_ftpm_clear_pending_ratchet(priv);

	if (priv->ro) {
		priv->ro = NULL;
		priv->mbox = NULL;
		if (!apple_gl2_is_gxf_armed()) {
			guard(mutex)(&apple_gl2_map_lock);
			if (apple_gl2_shared_area) {
				vunmap_range(apple_gl2_shared_va,
					     apple_gl2_shared_va + GL2_FTPM_TOTAL_SIZE);
				free_vm_area(apple_gl2_shared_area);
				apple_gl2_shared_area = NULL;
				apple_gl2_shared_phys = 0;
				WRITE_ONCE(apple_gl2_shared_va, 0);
			}
		}
		priv->area = NULL;
		priv->va_base = 0;
	}
}

static int gl2_ftpm_activate(struct gl2_ftpm_priv *priv)
{
	int rc;

	if (priv->active)
		return 0;

	dev_info(priv->dev, "activating GL2 fTPM on online CPUs (va=%#lx phys=%pa lock_sprr=%d)\n",
		 priv->va_base, &priv->phys_base, lock_sprr);

	down_write(&gl2_ftpm_global_rwsem);
	WRITE_ONCE(gl2_ftpm_global, priv);
	up_write(&gl2_ftpm_global_rwsem);

	rc = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "tpm/apple_gl2:online",
			       gl2_ftpm_cpu_online, NULL);
	if (rc < 0) {
		down_write(&gl2_ftpm_global_rwsem);
		if (READ_ONCE(gl2_ftpm_global) == priv)
			WRITE_ONCE(gl2_ftpm_global, NULL);
		up_write(&gl2_ftpm_global_rwsem);
		return rc;
	}
	priv->hp_state = rc;
	priv->hp_registered = true;

	priv->cpu_pm_nb.notifier_call = gl2_ftpm_cpu_pm_notify;
	rc = cpu_pm_register_notifier(&priv->cpu_pm_nb);
	if (rc)
		goto err_pm;
	priv->pm_registered = true;

	if (probe_selftest) {
		gl2_ftpm_run_selftest(priv);
		if (!priv->selftest.el2_read_ro_ok ||
		    !priv->selftest.gl2_ping_ok ||
		    (!priv->selftest.fault_tests_skipped &&
		     (!priv->selftest.el2_read_code_blocked ||
		      !priv->selftest.el2_read_state_blocked ||
		      !priv->selftest.el2_write_state_blocked ||
		      !priv->selftest.el2_write_ro_blocked))) {
			dev_err(priv->dev,
				"GL2 fTPM isolation selftest failed; refusing to activate\n");
			rc = -EACCES;
			goto err_pm;
		}
	}

	priv->chip = tpm_chip_alloc(priv->dev, &gl2_ftpm_tpm_ops);
	if (IS_ERR(priv->chip)) {
		rc = PTR_ERR(priv->chip);
		priv->chip = NULL;
		goto err_pm;
	}

	priv->chip->flags |= TPM_CHIP_FLAG_TPM2 | TPM_CHIP_FLAG_SYNC;
	rc = tpm_chip_register(priv->chip);
	if (rc) {
		put_device(&priv->chip->dev);
		priv->chip = NULL;
		goto err_pm;
	}

	down_write(&gl2_ftpm_global_rwsem);
	WRITE_ONCE(priv->active, true);
	up_write(&gl2_ftpm_global_rwsem);

	if (!priv->nv_misc_registered) {
		int mrc;

		priv->nv_miscdev = (struct miscdevice){
			.minor	= MISC_DYNAMIC_MINOR,
			.name	= "apple-gl2-ftpm-nv",
			.fops	= &gl2_ftpm_nv_fops,
			.mode	= 0600,
		};
		mrc = misc_register(&priv->nv_miscdev);

		if (mrc)
			dev_warn(priv->dev,
				 "failed to register /dev/apple-gl2-ftpm-nv (%d)\n",
				 mrc);
		else
			priv->nv_misc_registered = true;
	}
	dev_info(priv->dev,
		 "GL2 fTPM active at %pa (no HV, VHE EL2): boot_mask=%#x events=%u lock_sprr=%d\n",
		 &priv->phys_base, priv->ro->boot_measured_mask,
		 priv->ro->event_count, lock_sprr);
	return 0;

err_pm:
	if (priv->pm_registered) {
		cpu_pm_unregister_notifier(&priv->cpu_pm_nb);
		priv->pm_registered = false;
	}
	if (priv->hp_registered) {
		cpuhp_remove_state_nocalls(priv->hp_state);
		priv->hp_registered = false;
	}
	down_write(&gl2_ftpm_global_rwsem);
	if (READ_ONCE(gl2_ftpm_global) == priv)
		WRITE_ONCE(gl2_ftpm_global, NULL);
	up_write(&gl2_ftpm_global_rwsem);
	return rc;
}

static int gl2_ftpm_map_region(struct gl2_ftpm_priv *priv)
{
	struct device *dev = priv->dev;
	unsigned long va_base;
	int rc;

	if (priv->ro)
		return 0;

	rc = apple_gl2_map_carveout(priv->phys_base, &va_base);
	if (rc)
		return rc;

	priv->va_base = va_base;
	priv->area = apple_gl2_shared_area;

	/* The lockless sysfs readers go by these: only a checked view. */
	priv->mbox = (struct gl2_ftpm_mailbox *)(priv->va_base + GL2_FTPM_MBOX_OFF);
	priv->ro = (const struct gl2_ftpm_ro_view *)(priv->va_base + GL2_FTPM_RO_OFF);

	dev_info(dev, "GL2 fTPM mapped at va=%#lx phys=%pa (events=%u mask=%#x)\n",
		 priv->va_base, &priv->phys_base,
		 priv->ro->event_count, priv->ro->boot_measured_mask);
	return 0;
}

static ssize_t activate_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	int rc;

	mutex_lock(&priv->init_lock);
	rc = gl2_ftpm_map_region(priv);
	if (!rc && strncmp(buf, "map", 3))
		rc = gl2_ftpm_activate(priv);
	mutex_unlock(&priv->init_lock);
	return rc ? rc : (ssize_t)count;
}

static ssize_t activate_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(priv->active) ? 1 : 0);
}
static DEVICE_ATTR_RW(activate);

static struct attribute *gl2_ftpm_attrs[] = {
	&dev_attr_activate.attr,
	&dev_attr_selftest.attr,
	&dev_attr_event_log.attr,
	&dev_attr_ro_pcrs.attr,
	&dev_attr_quote.attr,
	&dev_attr_seal.attr,
	&dev_attr_unseal.attr,
	&dev_attr_nv_dirty.attr,
	NULL,
};
ATTRIBUTE_GROUPS(gl2_ftpm);

static int gl2_ftpm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gl2_ftpm_priv *priv;
	struct resource res;
	int rc;

	if (!apple_sprr_active)
		return -ENODEV;

	if (of_address_to_resource(dev->of_node, 0, &res))
		return -EINVAL;

	if (!IS_ALIGNED(res.start, GL2_FTPM_PAGE_SIZE) ||
	    resource_size(&res) != GL2_FTPM_TOTAL_SIZE) {
		dev_err(dev, "invalid GL2 fTPM region %pR\n", &res);
		return -EINVAL;
	}

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->phys_base = res.start;
	mutex_init(&priv->lock);
	mutex_init(&priv->init_lock);
	dev_set_drvdata(dev, priv);

	dev_info(dev, "GL2 fTPM found at phys=%pa (auto_init=%d lock_sprr=%d)\n",
		 &priv->phys_base, auto_init, lock_sprr);

	if (auto_init) {
		guard(mutex)(&priv->init_lock);
		rc = gl2_ftpm_map_region(priv);
		if (rc)
			return rc;
		rc = gl2_ftpm_activate(priv);
		if (rc) {
			gl2_ftpm_deactivate(priv);
			return rc;
		}
	}

	return 0;
}

static void gl2_ftpm_remove(struct platform_device *pdev)
{
	struct gl2_ftpm_priv *priv = platform_get_drvdata(pdev);

	if (!priv)
		return;

	guard(mutex)(&priv->init_lock);
	gl2_ftpm_deactivate(priv);
}

static const struct of_device_id gl2_ftpm_of_match[] = {
	{ .compatible = "aurora,gl2-ftpm-v2" },
	{ }
};
MODULE_DEVICE_TABLE(of, gl2_ftpm_of_match);

static struct platform_driver gl2_ftpm_driver = {
	.probe = gl2_ftpm_probe,
	.remove = gl2_ftpm_remove,
	.driver = {
		.name = "apple-gl2-ftpm",
		.of_match_table = gl2_ftpm_of_match,
		.dev_groups = gl2_ftpm_groups,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(gl2_ftpm_driver);

MODULE_DESCRIPTION("Apple Silicon GL2 resident firmware TPM driver");
MODULE_LICENSE("GPL");
