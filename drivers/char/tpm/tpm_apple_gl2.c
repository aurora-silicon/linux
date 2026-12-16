// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon GL2 resident firmware TPM driver.
 *
 * Interfaces with Aura's self-contained Guarded Level 2 (GL2) fTPM monitor
 * while Linux stays native at VHE EL2 with no hypervisor underneath.
 * Hardware SPRR enforces:
 *   - CODE    (slot 0): G:RX, N:--  (only executable via genter)
 *   - STATE   (slot 1): G:RW, N:--  (private P-256 AK/SK/DRBG/PCRs hidden from EL2)
 *   - RO_VIEW (slot 8): G:RW, N:RO  (AK SPKI, PCR mirror & TCG 2.0 event log)
 *   - MAILBOX (slot 3): G:RW, N:RW  (command/response bounce buffer)
 *   - STACKS  (slot 1): G:RW, N:--  (per-CPU 16 KiB private GL2 stacks derived
 *                                    strictly from hardware MPIDR_EL1 inside GL2)
 */

#include <linux/apple_gl2_ftpm.h>
#include <linux/cpu_pm.h>
#include <linux/cpuhotplug.h>
#include <linux/hex.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/random.h>
#include <linux/security.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <asm/apple_gl2_ppl.h>
#include <asm/apple_sprr.h>
#include <asm/asm-extable.h>
#include <asm/cacheflush.h>
#include <asm/pgtable.h>
#include <asm/sysreg.h>
#include <asm/tlbflush.h>

#include "tpm.h"

#define PAGE_APPLE_GL2_RX \
	__pgprot(_PAGE_KERNEL & ~(PTE_RDONLY | PTE_USER | PTE_UXN | PTE_PXN | PTE_WRITE))
#define PAGE_APPLE_GL2_RW \
	__pgprot((_PAGE_KERNEL & ~(PTE_RDONLY | PTE_USER | PTE_UXN | PTE_WRITE)) | PTE_PXN)
#define PAGE_APPLE_GL2_RW_EL_RO \
	__pgprot((_PAGE_KERNEL & ~(PTE_USER | PTE_UXN | PTE_PXN | PTE_WRITE)) | PTE_RDONLY)

static bool probe_selftest = true;
module_param(probe_selftest, bool, 0444);
MODULE_PARM_DESC(probe_selftest, "Run hardware isolation selftest automatically during probe");

struct gl2_ftpm_selftest {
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
	phys_addr_t meta_phys;
	size_t meta_size;
	size_t map_size;
	unsigned long va_base;
	const struct gl2_ftpm_ro_view *ro;
	struct gl2_ftpm_mailbox *mbox;
	struct mutex lock;
	enum cpuhp_state hp_state;
	struct notifier_block cpu_pm_nb;
	struct notifier_block pm_nb;
	struct syscore syscore;
	bool gxf_direct_suspended;
	bool active;
	struct gl2_ftpm_selftest selftest;
	u8 quote_nonce[GL2_FTPM_SHA256_SIZE];
	u8 last_sealed[sizeof(struct gl2_ftpm_sealed_hdr) + GL2_FTPM_MAX_SEAL_LEN];
	size_t last_sealed_len;
	u8 last_unsealed[GL2_FTPM_MAX_SEAL_LEN];
	size_t last_unsealed_len;
	int last_unseal_rc;
	u8 last_nvram[GL2_FTPM_MAX_TPM_BUF];
	size_t last_nvram_len;
};

static struct gl2_ftpm_priv *gl2_ftpm_global;
static phys_addr_t gl2_ftpm_protected_phys;
static size_t gl2_ftpm_protected_size;
static phys_addr_t gl2_ftpm_meta_protected_phys;
static size_t gl2_ftpm_meta_protected_size;
static DEFINE_PER_CPU(bool, gl2_gxf_persistent);
static atomic64_t gl2_wfi_gxf_rearms = ATOMIC64_INIT(0);

#ifndef GL2_FTPM_OP_EXPORT_NVRAM
#define GL2_FTPM_OP_EXPORT_NVRAM	7ULL
#define GL2_FTPM_OP_IMPORT_NVRAM	8ULL
#endif

u64 apple_gl2_wfi_rearm_count(void)
{
	return (u64)atomic64_read(&gl2_wfi_gxf_rearms);
}
EXPORT_SYMBOL_GPL(apple_gl2_wfi_rearm_count);

/* Registered kernel-internal SEP DAK attestation & sealing callbacks (from apple-sep). */
static DEFINE_MUTEX(gl2_sep_cb_lock);
static void *gl2_sep_cb_ctx;
static apple_gl2_sep_attest_fn gl2_sep_cb_fn;
static apple_gl2_sep_seal_fn gl2_sep_seal_fn;
static apple_gl2_sep_unseal_fn gl2_sep_unseal_fn;

#define GL2_FTPM_SEP_NVRAM_MAGIC	0x5345504eU /* "SEPN" */

void apple_gl2_ftpm_register_sep_seal(apple_gl2_sep_seal_fn seal,
				      apple_gl2_sep_unseal_fn unseal)
{
	mutex_lock(&gl2_sep_cb_lock);
	gl2_sep_seal_fn = seal;
	gl2_sep_unseal_fn = unseal;
	mutex_unlock(&gl2_sep_cb_lock);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_register_sep_seal);

void apple_gl2_ftpm_unregister_sep_seal(void)
{
	mutex_lock(&gl2_sep_cb_lock);
	gl2_sep_seal_fn = NULL;
	gl2_sep_unseal_fn = NULL;
	mutex_unlock(&gl2_sep_cb_lock);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_unregister_sep_seal);

bool apple_gl2_ftpm_sep_seal_ready(void)
{
	bool ready;

	mutex_lock(&gl2_sep_cb_lock);
	ready = gl2_sep_seal_fn && gl2_sep_unseal_fn;
	mutex_unlock(&gl2_sep_cb_lock);
	return ready;
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_sep_seal_ready);

bool apple_gl2_ftpm_active(void)
{
	struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);

	return priv && READ_ONCE(priv->active);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_active);

bool apple_gl2_ftpm_pa_protected(phys_addr_t pa, size_t size)
{
	phys_addr_t base = READ_ONCE(gl2_ftpm_protected_phys);
	size_t len = READ_ONCE(gl2_ftpm_protected_size);
	const struct gl2_ftpm_ro_view *ro;
	phys_addr_t end, prot_end;

	if (!len || !size)
		return false;
	if (pa > PHYS_ADDR_MAX - size)
		return true;
	end = pa + size;
	prot_end = base + len;
	if (pa < prot_end && base < end)
		return true;
	base = READ_ONCE(gl2_ftpm_meta_protected_phys);
	len = READ_ONCE(gl2_ftpm_meta_protected_size);
	if (len) {
		prot_end = base + len;
		if (pa < prot_end && base < end)
			return true;
	}
	ro = apple_gl2_ftpm_ro_view();
	if (ro && READ_ONCE(ro->ppl_pt_pages) > 0 &&
	    apple_gl2_call(GL2_PPL_OP_DMA_CHECK_PA, pa, size, 0, NULL) != 0)
		return true;
	return false;
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_pa_protected);

phys_addr_t apple_gl2_ftpm_carveout_phys(void)
{
	return READ_ONCE(gl2_ftpm_protected_phys);
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_carveout_phys);

const struct gl2_ftpm_ro_view *apple_gl2_ftpm_ro_view(void)
{
	struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);

	return priv ? priv->ro : NULL;
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_ro_view);

void apple_gl2_set_cpu_gxf_persistent(bool persistent)
{
	__this_cpu_write(gl2_gxf_persistent, persistent);
}
EXPORT_SYMBOL_GPL(apple_gl2_set_cpu_gxf_persistent);

bool apple_gl2_cpu_gxf_persistent(void)
{
	return __this_cpu_read(gl2_gxf_persistent);
}
EXPORT_SYMBOL_GPL(apple_gl2_cpu_gxf_persistent);

void apple_gl2_ftpm_register_sep_attest(void *ctx, apple_gl2_sep_attest_fn fn)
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

int apple_gl2_ftpm_copy_tcg_log(struct device *dev, void **buf_out,
				size_t *len_out)
{
	struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);
	u32 len;
	void *copy;

	if (!priv || !priv->ro)
		return -ENODEV;

	len = priv->ro->tcg_log_len;
	if (!len || len > GL2_FTPM_TCG_LOG_CAP)
		return -ENODEV;

	copy = devm_kmemdup(dev, priv->ro->tcg_log, len, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	*buf_out = copy;
	*len_out = len;
	return 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_copy_tcg_log);

static noinline s64 gl2_genter(u64 x0, u64 x1, u64 x2, u64 x3, u64 *out_x1)
{
	register u64 r0 asm("x0") = x0;
	register u64 r1 asm("x1") = x1;
	register u64 r2 asm("x2") = x2;
	register u64 r3 asm("x3") = x3;

	/*
	 * The monitor scrubs x2-x18 (and x1 for fTPM ops) on exit. Keep x18
	 * across genter so kernels built with Shadow Call Stack never lose it.
	 */
	asm volatile(
		"str x18, [sp, #-16]!\n"
		".inst 0x00201420\n" /* genter */
		"ldr x18, [sp], #16\n"
		: "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
		:
		: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
		  "x12", "x13", "x14", "x15", "x16", "x17",
		  "memory", "cc");
	if (out_x1)
		*out_x1 = r1;
	return (s64)r0;
}

static inline int gl2_safe_read_gxf_config(u64 *out)
{
	int err = 0;
	u64 val = 0;

	asm volatile(
		"1: mrs %0, s3_6_c15_c1_2\n"
		"2:\n"
		_ASM_EXTABLE_KACCESS_ERR_ZERO(1b, 2b, %w1, wzr)
		: "=r"(val), "+r"(err)
		:
		: "memory");
	*out = val;
	return err;
}

static inline int gl2_safe_write_gxf_config(u64 val)
{
	int err = 0;

	asm volatile(
		"1: msr s3_6_c15_c1_2, %1\n"
		"2: isb\n"
		"3:\n"
		_ASM_EXTABLE_KACCESS_ERR_ZERO(1b, 3b, %w0, wzr)
		_ASM_EXTABLE_KACCESS_ERR_ZERO(2b, 3b, %w0, wzr)
		: "+r"(err)
		: "r"(val)
		: "memory");
	return err;
}

/*
 * Must be called with local IRQs disabled after stateless WFI (apple_cpu_wfi)
 * or retention cleared GXF_CONFIG_EL1 without invoking CPU_PM_EXIT.
 */
static void gl2_ftpm_rearm_after_wfi_irqsoff(struct gl2_ftpm_priv *priv)
{
	u64 target;

	if (!priv)
		return;
	if (gl2_safe_write_gxf_config(APPLE_GXF_EN) != 0)
		return;
	if (read_sysreg_s(SYS_APPLE_GXF_ENTER) != priv->va_base + GL2_FTPM_ENTRY_OFF) {
		write_sysreg_s(priv->va_base + GL2_FTPM_SETUP_OFF, SYS_APPLE_GXF_ENTER);
		isb();
		gl2_genter(0, 0, 0, 0, NULL);
	}
	target = apple_gl2_ppl_get_target_gxf_lock();
	if (target & ~APPLE_GXF_EN)
		gl2_genter(GL2_PPL_OP_LOCK_GXF, target, 0, 0, NULL);
	target = apple_gl2_ppl_get_target_vmsa_lock();
	if (target)
		gl2_genter(GL2_PPL_OP_LOCK_VMSA, target, 0, 0, NULL);
}

void apple_gl2_ftpm_wfi_rearm(void)
{
	struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);
	u64 gxf_cfg = 0;

	if (!priv || !READ_ONCE(priv->active))
		return;
	if (!__this_cpu_read(gl2_gxf_persistent))
		return;
	if (gl2_safe_read_gxf_config(&gxf_cfg) == 0 && !(gxf_cfg & APPLE_GXF_EN)) {
		atomic64_inc(&gl2_wfi_gxf_rearms);
		gl2_ftpm_rearm_after_wfi_irqsoff(priv);
	}
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_wfi_rearm);

#ifdef CONFIG_ARM64_APPLE_GL2_PPL
extern struct static_key_false apple_gl2_gxf_direct_ok;
#endif

s64 apple_gl2_call(u64 op, u64 arg0, u64 arg1, u64 arg2, u64 *out_x1)
{
	unsigned long flags;
	bool persistent;
	s64 ret;

#ifdef CONFIG_ARM64_APPLE_GL2_PPL
	if (static_branch_unlikely(&apple_gl2_gxf_direct_ok) &&
	    op != GL2_PPL_OP_LOCK_GXF && op != GL2_PPL_OP_WRITE_GXF)
		return apple_gl2_genter_direct(op, arg0, arg1, arg2, out_x1);
#endif

	local_irq_save(flags);
	persistent = __this_cpu_read(gl2_gxf_persistent);
	if (persistent) {
		u64 gxf_cfg = 0;

		if (gl2_safe_read_gxf_config(&gxf_cfg) == 0 && !(gxf_cfg & APPLE_GXF_EN)) {
			atomic64_inc(&gl2_wfi_gxf_rearms);
			gl2_ftpm_rearm_after_wfi_irqsoff(READ_ONCE(gl2_ftpm_global));
		}
	} else {
		if (gl2_safe_write_gxf_config(APPLE_GXF_EN) != 0) {
			__this_cpu_write(gl2_gxf_persistent, true);
			persistent = true;
		} else {
			struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);

			if (priv &&
			    read_sysreg_s(SYS_APPLE_GXF_ENTER) !=
			    priv->va_base + GL2_FTPM_ENTRY_OFF) {
				write_sysreg_s(priv->va_base + GL2_FTPM_SETUP_OFF,
					       SYS_APPLE_GXF_ENTER);
				isb();
				gl2_genter(0, 0, 0, 0, NULL);
			}
		}
	}
	ret = gl2_genter(op, arg0, arg1, arg2, out_x1);
	if (op == GL2_PPL_OP_LOCK_GXF && ret == 0) {
		__this_cpu_write(gl2_gxf_persistent, true);
	} else if (op == GL2_PPL_OP_WRITE_GXF) {
		if (ret < 0 || (arg0 & APPLE_GXF_EN))
			__this_cpu_write(gl2_gxf_persistent, true);
		else if (!persistent && gl2_safe_write_gxf_config(0) != 0)
			__this_cpu_write(gl2_gxf_persistent, true);
	} else if (!persistent) {
		if (gl2_safe_write_gxf_config(0) != 0)
			__this_cpu_write(gl2_gxf_persistent, true);
	}
	local_irq_restore(flags);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_gl2_call);

static s64 gl2_ftpm_call(u64 op, u64 arg0, u64 arg1, u64 arg2)
{
	return apple_gl2_call(op, arg0, arg1, arg2, NULL);
}

int apple_gl2_ftpm_attest_quote(const u8 nonce[32],
				struct gl2_ftpm_attest_reply *out)
{
	struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);
	s64 rc;

	if (!priv || !READ_ONCE(priv->active))
		return -ENODEV;
	if (!nonce || !out)
		return -EINVAL;

	mutex_lock(&priv->lock);
	memcpy(priv->mbox->cmd_buf, nonce, GL2_FTPM_SHA256_SIZE);
	priv->mbox->cmd_len = GL2_FTPM_SHA256_SIZE;
	rc = gl2_ftpm_call(GL2_FTPM_OP_ATTEST_QUOTE, 0, 0, 0);
	if (rc == (s64)sizeof(*out)) {
		memcpy(out, priv->mbox->resp_buf, sizeof(*out));
		rc = 0;
	} else if (rc >= 0) {
		rc = -EPROTO;
	}
	memzero_explicit(priv->mbox->cmd_buf, GL2_FTPM_SHA256_SIZE);
	mutex_unlock(&priv->lock);

	if (rc)
		return (int)rc;

	if (out->magic != GL2_FTPM_ATTEST_MAGIC ||
	    out->version != GL2_FTPM_ABI_VERSION ||
	    out->tpms_len == 0 || out->tpms_len > GL2_FTPM_ATTEST_TPMS_MAX ||
	    out->sig_len == 0 || out->sig_len > GL2_FTPM_ATTEST_SIG_MAX ||
	    out->ak_spki_len != GL2_FTPM_AK_SPKI_LEN)
		return -EPROTO;

	return 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_ftpm_attest_quote);

struct gl2_map_ctx {
	unsigned long va_base;
	phys_addr_t phys_base;
	phys_addr_t meta_phys;
	size_t meta_size;
};

static int gl2_ftpm_map_pte(pte_t *ptep, unsigned long addr, void *data)
{
	struct gl2_map_ctx *ctx = data;
	unsigned long off = addr - ctx->va_base;
	unsigned long pfn;
	pgprot_t prot;

	if (off >= GL2_FTPM_TOTAL_SIZE) {
		pfn = (ctx->meta_phys + (off - GL2_FTPM_TOTAL_SIZE)) >> PAGE_SHIFT;
		prot = PAGE_APPLE_GL2_RW;
	} else {
		pfn = (ctx->phys_base + off) >> PAGE_SHIFT;
		if (off < GL2_FTPM_CODE_OFF + GL2_FTPM_CODE_SIZE)
			prot = PAGE_APPLE_GL2_RX;
		else if (off < GL2_FTPM_STATE_OFF + GL2_FTPM_STATE_SIZE)
			prot = PAGE_APPLE_GL2_RW;
		else if (off < GL2_FTPM_RO_OFF + GL2_FTPM_RO_SIZE)
			prot = PAGE_APPLE_GL2_RW_EL_RO;
		else if (off < GL2_FTPM_MBOX_OFF + GL2_FTPM_MBOX_SIZE)
			prot = PAGE_KERNEL;
		else
			prot = PAGE_APPLE_GL2_RW;
	}

	/*
	 * Use set_pte() directly: the GL2 fTPM carveout is no-map (not in the
	 * kernel linear map) and slots 0/1/8 clear PTE_UXN. Calling set_pte_at()
	 * would trigger __sync_icache_dcache() on pte_user_exec() and fault
	 * touching the unmapped linear-map address of a no-map page.
	 */
	set_pte(ptep, pfn_pte(pfn, prot));
	return 0;
}

static int gl2_ftpm_arm_this_cpu(struct gl2_ftpm_priv *priv)
{
	unsigned long flags;
	s64 rc, ping;
	u64 gxf_cfg = 0;
	int mrs_err = 0;

	local_irq_save(flags);
	/* After reset/S2R, GXF_CONFIG_EL1 resets to 0 unless already locked on this CPU. */
	asm volatile(
		"1: mrs %0, s3_6_c15_c1_2\n"
		"2:\n"
		_ASM_EXTABLE_KACCESS_ERR_ZERO(1b, 2b, %w1, wzr)
		: "=r"(gxf_cfg), "+r"(mrs_err)
		:
		: "memory");
	if (mrs_err || (gxf_cfg & APPLE_GXF_CONFIG_LOCKS)) {
		__this_cpu_write(gl2_gxf_persistent, true);
		rc = 0;
	} else {
		if (!(gxf_cfg & APPLE_GXF_EN)) {
			__this_cpu_write(gl2_gxf_persistent, false);
			if (gl2_safe_write_gxf_config(APPLE_GXF_EN) != 0)
				__this_cpu_write(gl2_gxf_persistent, true);
		}
		if (!__this_cpu_read(gl2_gxf_persistent) &&
		    read_sysreg_s(SYS_APPLE_GXF_ENTER) != priv->va_base + GL2_FTPM_ENTRY_OFF) {
			write_sysreg_s(priv->va_base + GL2_FTPM_SETUP_OFF, SYS_APPLE_GXF_ENTER);
			isb();
			/*
			 * GL2 setup derives this CPU's 16 KiB stack strictly from
			 * hardware MPIDR_EL1 and unconditionally locks SPRR_CONFIG.
			 */
			rc = gl2_genter(0, 0, 0, 0, NULL);
		} else {
			rc = 0;
		}
	}
	ping = rc ? rc : gl2_genter(GL2_FTPM_OP_PING, 0, 0, 0, NULL);
	if (!rc && ping == GL2_FTPM_PING_MAGIC &&
	    apple_gl2_ppl_get_target_gxf_lock() != 0) {
		/*
		 * Re-lock GXF/VMSA while IRQs are still masked on this waking
		 * CPU so no interrupt or task can invoke direct genter while
		 * GXF_CONFIG_EL1 is clear.
		 */
		apple_gl2_ppl_cpu_rearm();
	} else if (!__this_cpu_read(gl2_gxf_persistent)) {
		if (gl2_safe_write_gxf_config(0) != 0)
			__this_cpu_write(gl2_gxf_persistent, true);
	}
	local_irq_restore(flags);

	if (rc || ping != GL2_FTPM_PING_MAGIC)
		return -EIO;
	if (apple_gl2_ppl_get_target_gxf_lock() == 0)
		apple_gl2_ppl_cpu_rearm();
	return 0;
}

static int gl2_ftpm_cpu_online(unsigned int cpu)
{
	struct gl2_ftpm_priv *priv = READ_ONCE(gl2_ftpm_global);
	int rc;

	if (!priv)
		return 0;
	if (cpu >= GL2_FTPM_MAX_CPUS)
		return -ERANGE;

	rc = gl2_ftpm_arm_this_cpu(priv);
	if (rc)
		dev_err(priv->dev, "CPU%u GL2 setup failed (%d)\n", cpu, rc);
	return rc;
}

static int gl2_ftpm_cpu_pm_notify(struct notifier_block *nb,
				  unsigned long cmd, void *v)
{
	struct gl2_ftpm_priv *priv =
		container_of(nb, struct gl2_ftpm_priv, cpu_pm_nb);

	if (cmd == CPU_PM_EXIT || cmd == CPU_CLUSTER_PM_EXIT) {
		if (gl2_ftpm_arm_this_cpu(priv))
			pr_err_ratelimited("apple-gl2-ftpm: CPU%u GL2 re-arm failed after PM exit\n",
					   smp_processor_id());
	}
	return NOTIFY_OK;
}

#ifdef CONFIG_ARM64_APPLE_GL2_PPL
static void gl2_ftpm_rearm_ipi(void *data)
{
	struct gl2_ftpm_priv *priv = data;

	if (gl2_ftpm_arm_this_cpu(priv))
		pr_err_ratelimited("apple-gl2-ftpm: CPU%u GL2 re-arm failed after suspend\n",
				   smp_processor_id());
}
#endif

static void gl2_ftpm_syscore_resume(void *data)
{
	struct gl2_ftpm_priv *priv = data;

	if (gl2_ftpm_arm_this_cpu(priv))
		pr_err("apple-gl2-ftpm: CPU%u GL2 syscore resume re-arm failed\n",
		       smp_processor_id());
}

static const struct syscore_ops gl2_ftpm_syscore_ops = {
	.resume = gl2_ftpm_syscore_resume,
};

static int gl2_ftpm_pm_notify(struct notifier_block *nb,
			      unsigned long action, void *v)
{
#ifdef CONFIG_ARM64_APPLE_GL2_PPL
	struct gl2_ftpm_priv *priv =
		container_of(nb, struct gl2_ftpm_priv, pm_nb);

	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		if (static_key_enabled(&apple_gl2_gxf_direct_ok)) {
			priv->gxf_direct_suspended = true;
			static_branch_disable(&apple_gl2_gxf_direct_ok);
		}
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		if (priv->gxf_direct_suspended) {
			on_each_cpu(gl2_ftpm_rearm_ipi, priv, 1);
			priv->gxf_direct_suspended = false;
			static_branch_enable(&apple_gl2_gxf_direct_ok);
		}
		break;
	default:
		break;
	}
#endif
	return NOTIFY_DONE;
}

static void gl2_ftpm_run_selftest(struct gl2_ftpm_priv *priv)
{
	struct gl2_ftpm_selftest *st = &priv->selftest;
	u64 tmp = 0xdeadbeefcafebabeULL;
	u32 magic = 0;

	st->el2_read_code_blocked =
		copy_from_kernel_nofault(&tmp, (void *)(priv->va_base + GL2_FTPM_CODE_OFF),
					 sizeof(tmp)) == -EFAULT;
	st->el2_read_state_blocked =
		copy_from_kernel_nofault(&tmp, (void *)(priv->va_base + GL2_FTPM_STATE_OFF),
					 sizeof(tmp)) == -EFAULT;
	st->el2_write_state_blocked =
		copy_to_kernel_nofault((void *)(priv->va_base + GL2_FTPM_STATE_OFF),
				       &tmp, sizeof(tmp)) == -EFAULT;
	st->el2_read_ro_ok =
		copy_from_kernel_nofault(&magic, (void *)(priv->va_base + GL2_FTPM_RO_OFF),
					 sizeof(magic)) == 0 &&
		magic == GL2_FTPM_RO_MAGIC;
	st->el2_write_ro_blocked =
		copy_to_kernel_nofault((void *)(priv->va_base + GL2_FTPM_RO_OFF),
				       &magic, sizeof(magic)) == -EFAULT;
	st->gl2_ping_ok =
		gl2_ftpm_call(GL2_FTPM_OP_PING, 0, 0, 0) == GL2_FTPM_PING_MAGIC;
	st->sprr_config = read_sysreg_s(SYS_APPLE_SPRR_CONFIG);
	{
		u64 gxf_val = 0;
		int gxf_err = 0;

		asm volatile(
			"1: mrs %0, s3_6_c15_c1_2\n"
			"2:\n"
			_ASM_EXTABLE_KACCESS_ERR_ZERO(1b, 2b, %w1, wzr)
			: "=r"(gxf_val), "+r"(gxf_err)
			:
			: "memory");
		st->gxf_config = gxf_err ? ~0ULL : gxf_val;
	}
}

static int gl2_ftpm_tpm_send(struct tpm_chip *chip, u8 *buf, size_t bufsiz,
			     size_t cmd_len)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(chip->dev.parent);
	struct tpm_header *hdr;
	size_t resp_len;
	s64 rc;

	if (cmd_len < TPM_HEADER_SIZE || cmd_len > GL2_FTPM_MAX_TPM_BUF)
		return -EINVAL;

	mutex_lock(&priv->lock);
	memcpy(priv->mbox->cmd_buf, buf, cmd_len);
	priv->mbox->cmd_len = cmd_len;
	rc = gl2_ftpm_call(GL2_FTPM_OP_SUBMIT_TPM2, cmd_len, 0, 0);
	if (rc < TPM_HEADER_SIZE || rc > GL2_FTPM_MAX_TPM_BUF) {
		mutex_unlock(&priv->lock);
		return rc < 0 ? (int)rc : -EIO;
	}

	hdr = (struct tpm_header *)priv->mbox->resp_buf;
	resp_len = be32_to_cpu(hdr->length);
	if (resp_len < TPM_HEADER_SIZE || resp_len > (size_t)rc ||
	    resp_len > bufsiz) {
		mutex_unlock(&priv->lock);
		return -EIO;
	}

	memcpy(buf, priv->mbox->resp_buf, resp_len);
	mutex_unlock(&priv->lock);
	return (int)resp_len;
}

static const struct tpm_class_ops gl2_ftpm_tpm_ops = {
	.flags = TPM_OPS_AUTO_STARTUP,
	.send = gl2_ftpm_tpm_send,
};

/* --- Sysfs inspection attributes --- */

static ssize_t selftest_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	struct gl2_ftpm_selftest *st = &priv->selftest;
	char spki_hex[GL2_FTPM_AK_SPKI_LEN * 2 + 1];
	u32 spki_len;

	if (!priv->ro || !READ_ONCE(priv->active))
		return -ENODEV;

	spki_len = min_t(u32, priv->ro->ak_spki_len, GL2_FTPM_AK_SPKI_LEN);

	bin2hex(spki_hex, priv->ro->ak_spki, spki_len);
	spki_hex[spki_len * 2] = '\0';

	gl2_ftpm_run_selftest(priv);
	return sysfs_emit(buf,
		"el2_read_code_blocked:   %s (G:RX, N:--)\n"
		"el2_read_state_blocked:  %s (G:RW, N:--)\n"
		"el2_write_state_blocked: %s (G:RW, N:--)\n"
		"el2_read_ro_view:        %s (G:RW, N:RO)\n"
		"el2_write_ro_blocked:    %s (G:RW, N:RO)\n"
		"gl2_genter_ping:         %s (GL2T)\n"
		"sprr_config:             %#llx (lock_cfg=%d lock_kperm=%d)\n"
		"gxf_config:              %#llx\n"
		"abi_version:             %u\n"
		"tcg_log_len:             %u\n"
		"dma_guard:               enforced (%pa+%#zx)\n"
		"sep_trusted_key_sealed:  %s\n"
		"ak_id:                   %*phN\n"
		"ak_spki:                 %s\n",
		st->el2_read_code_blocked ? "PASS" : "FAIL",
		st->el2_read_state_blocked ? "PASS" : "FAIL",
		st->el2_write_state_blocked ? "PASS" : "FAIL",
		st->el2_read_ro_ok ? "PASS" : "FAIL",
		st->el2_write_ro_blocked ? "PASS" : "FAIL",
		st->gl2_ping_ok ? "PASS" : "FAIL",
		st->sprr_config,
		!!(st->sprr_config & APPLE_SPRR_LOCK_CONFIG),
		!!(st->sprr_config & APPLE_SPRR_LOCK_KPERM),
		st->gxf_config,
		priv->ro->version,
		priv->ro->tcg_log_len,
		&priv->phys_base, (size_t)GL2_FTPM_TOTAL_SIZE,
		apple_gl2_ftpm_sep_seal_ready() ? "ready" : "unavailable",
		GL2_FTPM_SHA256_SIZE, priv->ro->ak_id,
		spki_hex);
}
static DEVICE_ATTR_ADMIN_RO(selftest);

static ssize_t event_log_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	const struct gl2_ftpm_ro_view *ro = priv->ro;
	u32 n;
	ssize_t len = 0;

	if (!ro)
		return -ENODEV;
	n = min_t(u32, ro->event_count, GL2_FTPM_MAX_EVENTS);

	for (u32 i = 0; i < n; i++) {
		const struct gl2_ftpm_event *ev = &ro->log[i];

		len += sysfs_emit_at(buf, len, "seq=%llu pcr=%u type=%u sha256=%*phN desc=%.*s\n",
				     ev->seq, ev->pcr_index, ev->event_type,
				     GL2_FTPM_SHA256_SIZE, ev->digest,
				     GL2_FTPM_EVENT_DESC_LEN, ev->desc);
	}
	return len;
}
static DEVICE_ATTR_RO(event_log);

static ssize_t ro_pcrs_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	const struct gl2_ftpm_ro_view *ro = priv->ro;
	ssize_t len = 0;

	if (!ro)
		return -ENODEV;

	for (u32 i = 0; i < GL2_FTPM_PCR_COUNT; i++) {
		len += sysfs_emit_at(buf, len, "PCR%02u: %*phN\n",
				     i, GL2_FTPM_SHA256_SIZE, ro->pcrs[i]);
	}
	return len;
}
static DEVICE_ATTR_RO(ro_pcrs);

static ssize_t quote_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	size_t n = count;

	while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		n--;
	if (n == 64) {
		if (hex2bin(priv->quote_nonce, buf, 32))
			return -EINVAL;
	} else {
		memset(priv->quote_nonce, 0, sizeof(priv->quote_nonce));
		memcpy(priv->quote_nonce, buf, min_t(size_t, n, 32));
	}
	return count;
}

static ssize_t quote_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	struct gl2_ftpm_quote q;
	s64 rc;

	if (!READ_ONCE(priv->active))
		return -ENODEV;

	mutex_lock(&priv->lock);
	memcpy(priv->mbox->cmd_buf, priv->quote_nonce, GL2_FTPM_SHA256_SIZE);
	rc = gl2_ftpm_call(GL2_FTPM_OP_QUOTE, 0x00ffffffU, 0, 0);
	if (rc == (s64)sizeof(q))
		memcpy(&q, priv->mbox->resp_buf, sizeof(q));
	mutex_unlock(&priv->lock);

	if (rc != (s64)sizeof(q))
		return rc < 0 ? (ssize_t)rc : -EIO;

	return sysfs_emit(buf,
		"magic=%#x version=%u pcr_mask=%#x pcr_gen=%u boot_epoch=%llu\n"
		"ak_id=%*phN\nnonce=%*phN\npcr_digest=%*phN\necdsa_r=%*phN\necdsa_s=%*phN\n",
		q.magic, q.version, q.pcr_mask, q.pcr_gen, q.boot_epoch,
		32, q.ak_id, 32, q.nonce, 32, q.pcr_digest, 32, q.sig_r, 32, q.sig_s);
}
static DEVICE_ATTR_ADMIN_RW(quote);

static ssize_t seal_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	const char *sep = memchr(buf, ':', count);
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
/* Keep unsealed plaintext restricted to root. */
static DEVICE_ATTR_ADMIN_RW(unseal);

static ssize_t ppl_selftest_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return apple_gl2_ppl_selftest_show(buf);
}

static ssize_t ppl_selftest_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	return apple_gl2_ppl_selftest_store(buf, count);
}
static DEVICE_ATTR_ADMIN_RW(ppl_selftest);

static ssize_t nvram_blob_read(struct file *filp, struct kobject *kobj,
			       const struct bin_attribute *attr, char *buf,
			       loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	ssize_t ret;

	mutex_lock(&priv->lock);
	ret = memory_read_from_buffer(buf, count, &off, priv->last_nvram,
				      priv->last_nvram_len);
	mutex_unlock(&priv->lock);
	return ret;
}

static ssize_t nvram_blob_write(struct file *filp, struct kobject *kobj,
				const struct bin_attribute *attr, char *buf,
				loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct gl2_ftpm_priv *priv = dev_get_drvdata(dev);
	s64 rc;

	if (!READ_ONCE(priv->active))
		return -ENODEV;
	if (off != 0 || !count || count > GL2_FTPM_MAX_TPM_BUF)
		return -EINVAL;

	/* Hardware Apple SEP-sealed NVRAM export ("SEP" / "SEP\n" / "SEP\0") */
	if ((count == 3 && memcmp(buf, "SEP", 3) == 0) ||
	    (count == 4 && memcmp(buf, "SEP", 3) == 0 &&
	     (buf[3] == '\n' || buf[3] == '\0'))) {
		u8 wrap_key[GL2_FTPM_SHA256_SIZE];
		u8 sep_blob[512];
		size_t sep_len = 0;
		apple_gl2_sep_seal_fn seal_fn;
		int src;

		mutex_lock(&gl2_sep_cb_lock);
		seal_fn = gl2_sep_seal_fn;
		mutex_unlock(&gl2_sep_cb_lock);
		if (!seal_fn)
			return -ENODEV;

		get_random_bytes(wrap_key, sizeof(wrap_key));
		src = seal_fn(wrap_key, sep_blob, sizeof(sep_blob), &sep_len);
		if (src) {
			memzero_explicit(wrap_key, sizeof(wrap_key));
			return src;
		}

		mutex_lock(&priv->lock);
		memcpy(priv->mbox->cmd_buf, wrap_key, sizeof(wrap_key));
		memzero_explicit(wrap_key, sizeof(wrap_key));
		rc = gl2_ftpm_call(GL2_FTPM_OP_EXPORT_NVRAM, 0, 0, 0);
		memzero_explicit(priv->mbox->cmd_buf, sizeof(wrap_key));
		if (rc > 0 && 8 + sep_len + (size_t)rc <= sizeof(priv->last_nvram)) {
			__le32 magic = cpu_to_le32(GL2_FTPM_SEP_NVRAM_MAGIC);
			__le16 slen = cpu_to_le16((u16)sep_len);
			__le16 nlen = cpu_to_le16((u16)rc);

			memcpy(priv->last_nvram + 0, &magic, 4);
			memcpy(priv->last_nvram + 4, &slen, 2);
			memcpy(priv->last_nvram + 6, &nlen, 2);
			memcpy(priv->last_nvram + 8, sep_blob, sep_len);
			memcpy(priv->last_nvram + 8 + sep_len,
			       priv->mbox->resp_buf, (size_t)rc);
			priv->last_nvram_len = 8 + sep_len + (size_t)rc;
		} else {
			priv->last_nvram_len = 0;
			if (rc >= 0)
				rc = -ENOSPC;
		}
		mutex_unlock(&priv->lock);
		return rc >= 0 ? (ssize_t)count : (ssize_t)rc;
	}

	/* Hardware Apple SEP-sealed NVRAM import ("SEPN" || u16 sep_len || u16 nv_len || ...) */
	if (count >= 8) {
		__le32 magic;

		memcpy(&magic, buf, 4);
		if (le32_to_cpu(magic) == GL2_FTPM_SEP_NVRAM_MAGIC) {
			__le16 slen_le, nlen_le;
			size_t slen, nlen;
			u8 wrap_key[GL2_FTPM_SHA256_SIZE];
			apple_gl2_sep_unseal_fn unseal_fn;
			int urc;

			memcpy(&slen_le, buf + 4, 2);
			memcpy(&nlen_le, buf + 6, 2);
			slen = le16_to_cpu(slen_le);
			nlen = le16_to_cpu(nlen_le);
			if (!slen || !nlen || 8 + slen + nlen != count ||
			    GL2_FTPM_SHA256_SIZE + nlen > GL2_FTPM_MAX_TPM_BUF)
				return -EINVAL;

			mutex_lock(&gl2_sep_cb_lock);
			unseal_fn = gl2_sep_unseal_fn;
			mutex_unlock(&gl2_sep_cb_lock);
			if (!unseal_fn)
				return -ENODEV;

			urc = unseal_fn((const u8 *)buf + 8, slen, wrap_key);
			if (urc)
				return urc;

			mutex_lock(&priv->lock);
			memcpy(priv->mbox->cmd_buf, wrap_key, sizeof(wrap_key));
			memzero_explicit(wrap_key, sizeof(wrap_key));
			memcpy(priv->mbox->cmd_buf + GL2_FTPM_SHA256_SIZE,
			       buf + 8 + slen, nlen);
			rc = gl2_ftpm_call(GL2_FTPM_OP_IMPORT_NVRAM, nlen, 0, 0);
			memzero_explicit(priv->mbox->cmd_buf,
					 GL2_FTPM_SHA256_SIZE + nlen);
			mutex_unlock(&priv->lock);
			return rc >= 0 ? (ssize_t)count : (ssize_t)rc;
		}
	}

	if (count < GL2_FTPM_SHA256_SIZE)
		return -EINVAL;

	mutex_lock(&priv->lock);
	memcpy(priv->mbox->cmd_buf, buf, count);
	if (count == GL2_FTPM_SHA256_SIZE) {
		/* Export AEAD-wrapped NVRAM snapshot under explicit 32-byte wrap key */
		rc = gl2_ftpm_call(GL2_FTPM_OP_EXPORT_NVRAM, 0, 0, 0);
		if (rc > 0 && (size_t)rc <= sizeof(priv->last_nvram)) {
			memcpy(priv->last_nvram, priv->mbox->resp_buf, (size_t)rc);
			priv->last_nvram_len = (size_t)rc;
		} else {
			priv->last_nvram_len = 0;
		}
	} else {
		/* Import AEAD-wrapped NVRAM snapshot (32B wrap key || blob) */
		size_t blob_len = count - GL2_FTPM_SHA256_SIZE;

		rc = gl2_ftpm_call(GL2_FTPM_OP_IMPORT_NVRAM, blob_len, 0, 0);
	}
	memzero_explicit(priv->mbox->cmd_buf, count);
	mutex_unlock(&priv->lock);

	return rc >= 0 ? (ssize_t)count : (ssize_t)rc;
}
static BIN_ATTR_ADMIN_RW(nvram_blob, GL2_FTPM_MAX_TPM_BUF);

static struct attribute *gl2_ftpm_attrs[] = {
	&dev_attr_selftest.attr,
	&dev_attr_ppl_selftest.attr,
	&dev_attr_event_log.attr,
	&dev_attr_ro_pcrs.attr,
	&dev_attr_quote.attr,
	&dev_attr_seal.attr,
	&dev_attr_unseal.attr,
	NULL,
};

static const struct bin_attribute *const gl2_ftpm_bin_attrs[] = {
	&bin_attr_nvram_blob,
	NULL,
};

static const struct attribute_group gl2_ftpm_group = {
	.attrs = gl2_ftpm_attrs,
	.bin_attrs = gl2_ftpm_bin_attrs,
};

static const struct attribute_group *gl2_ftpm_groups[] = {
	&gl2_ftpm_group,
	NULL,
};

static int gl2_ftpm_map_region(struct gl2_ftpm_priv *priv)
{
	struct device *dev = priv->dev;
	struct gl2_map_ctx mctx;
	u32 ro_magic = 0, ro_ver = 0;
	int rc;

	if (priv->area)
		return 0;

	priv->area = get_vm_area(priv->map_size, VM_ALLOC);
	if (!priv->area)
		return -ENOMEM;

	priv->va_base = (unsigned long)priv->area->addr;
	mctx.va_base = priv->va_base;
	mctx.phys_base = priv->phys_base;
	mctx.meta_phys = priv->meta_phys;
	mctx.meta_size = priv->meta_size;

	rc = apply_to_page_range(&init_mm, priv->va_base, priv->map_size,
				 gl2_ftpm_map_pte, &mctx);
	if (rc)
		goto err_vm;

	flush_cache_vmap(priv->va_base, priv->va_base + priv->map_size);
	flush_tlb_kernel_range(priv->va_base, priv->va_base + priv->map_size);
	asm volatile("ic ialluis; dsb ish; isb" ::: "memory");

	priv->ro = (const struct gl2_ftpm_ro_view *)(priv->va_base + GL2_FTPM_RO_OFF);
	priv->mbox = (struct gl2_ftpm_mailbox *)(priv->va_base + GL2_FTPM_MBOX_OFF);

	if (copy_from_kernel_nofault(&ro_magic, &priv->ro->magic, sizeof(ro_magic)) ||
	    copy_from_kernel_nofault(&ro_ver, &priv->ro->version, sizeof(ro_ver))) {
		dev_err(dev, "fault reading RO_VIEW at va=%p phys=%pa (sprr_cfg=%#llx kperm=%#llx)\n",
			priv->ro, &priv->phys_base,
			read_sysreg_s(SYS_APPLE_SPRR_CONFIG),
			read_sysreg_s(SYS_APPLE_SPRR_KERNEL));
		rc = -EFAULT;
		goto err_vm;
	}
	if (ro_magic != GL2_FTPM_RO_MAGIC || ro_ver != GL2_FTPM_ABI_VERSION) {
		dev_err(dev, "bad RO_VIEW header (magic=%#x ver=%u expected=%u)\n",
			ro_magic, ro_ver, GL2_FTPM_ABI_VERSION);
		rc = -ENODEV;
		goto err_vm;
	}

	dev_info(dev, "GL2 fTPM mapped at va=%#lx phys=%pa (v%u events=%u mask=%#x tcg_log=%u B)\n",
		 priv->va_base, &priv->phys_base, ro_ver,
		 priv->ro->event_count, priv->ro->boot_measured_mask,
		 priv->ro->tcg_log_len);
	return 0;

err_vm:
	priv->ro = NULL;
	priv->mbox = NULL;
	vunmap_range(priv->va_base, priv->va_base + priv->map_size);
	free_vm_area(priv->area);
	priv->area = NULL;
	priv->va_base = 0;
	return rc;
}

static int gl2_ftpm_activate(struct gl2_ftpm_priv *priv)
{
	int rc;

	if (priv->active)
		return 0;

	WRITE_ONCE(gl2_ftpm_global, priv);
	rc = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "tpm/apple_gl2:online",
			       gl2_ftpm_cpu_online, NULL);
	if (rc < 0) {
		WRITE_ONCE(gl2_ftpm_global, NULL);
		return rc;
	}
	priv->hp_state = rc;

	priv->cpu_pm_nb.notifier_call = gl2_ftpm_cpu_pm_notify;
	cpu_pm_register_notifier(&priv->cpu_pm_nb);
	priv->pm_nb.notifier_call = gl2_ftpm_pm_notify;
	register_pm_notifier(&priv->pm_nb);
	priv->syscore.ops = &gl2_ftpm_syscore_ops;
	priv->syscore.data = priv;
	register_syscore(&priv->syscore);

	if (probe_selftest) {
		gl2_ftpm_run_selftest(priv);
		if (!priv->selftest.el2_read_code_blocked ||
		    !priv->selftest.el2_read_state_blocked ||
		    !priv->selftest.el2_write_state_blocked ||
		    !priv->selftest.el2_read_ro_ok ||
		    !priv->selftest.el2_write_ro_blocked ||
		    !priv->selftest.gl2_ping_ok ||
		    !(priv->selftest.sprr_config & APPLE_SPRR_LOCK_CONFIG) ||
		    !(priv->selftest.sprr_config & APPLE_SPRR_LOCK_KPERM)) {
			dev_err(priv->dev, "GL2 isolation selftest FAILED (sprr_cfg=%#llx)\n",
				priv->selftest.sprr_config);
			rc = -EPERM;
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

	WRITE_ONCE(priv->active, true);
	apple_gl2_ppl_init();
	dev_info(priv->dev,
		 "GL2 fTPM active at %pa (VHE EL2, P-256 AK, DMA guard, SPRR locked): boot_mask=%#x events=%u\n",
		 &priv->phys_base, priv->ro->boot_measured_mask,
		 priv->ro->event_count);
	return 0;

err_pm:
	unregister_syscore(&priv->syscore);
	unregister_pm_notifier(&priv->pm_nb);
	cpu_pm_unregister_notifier(&priv->cpu_pm_nb);
	cpuhp_remove_state_nocalls(priv->hp_state);
	WRITE_ONCE(gl2_ftpm_global, NULL);
	return rc;
}

static int gl2_ftpm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gl2_ftpm_priv *priv;
	struct resource res, meta_res;
	phys_addr_t meta_phys = 0;
	size_t meta_size = 0;
	int rc;

	if (!apple_sprr_active)
		return -ENODEV;

	if (of_address_to_resource(dev->of_node, 0, &res))
		return -EINVAL;

	if (!IS_ALIGNED(res.start, GL2_FTPM_PAGE_SIZE) ||
	    resource_size(&res) != GL2_FTPM_TOTAL_SIZE) {
		dev_err(dev, "invalid GL2 fTPM region %pR (expected %#x)\n",
			&res, GL2_FTPM_TOTAL_SIZE);
		return -EINVAL;
	}

	if (!of_address_to_resource(dev->of_node, 1, &meta_res)) {
		resource_size_t msz = resource_size(&meta_res);

		if (!IS_ALIGNED(meta_res.start, GL2_FTPM_PAGE_SIZE) ||
		    !msz || msz > GL2_PPL_META_MAX_SIZE ||
		    !IS_ALIGNED(msz, GL2_FTPM_PAGE_SIZE) ||
		    resource_overlaps(&res, &meta_res)) {
			dev_err(dev, "invalid GL2 PPL metadata region %pR\n", &meta_res);
			return -EINVAL;
		}
		meta_phys = meta_res.start;
		meta_size = (size_t)msz;
	}

	/* Arm IOMMU/DART/SART DMA carveout guards immediately */
	WRITE_ONCE(gl2_ftpm_protected_phys, res.start);
	WRITE_ONCE(gl2_ftpm_protected_size, GL2_FTPM_TOTAL_SIZE);
	WRITE_ONCE(gl2_ftpm_meta_protected_phys, meta_phys);
	WRITE_ONCE(gl2_ftpm_meta_protected_size, meta_size);

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->phys_base = res.start;
	priv->meta_phys = meta_phys;
	priv->meta_size = meta_size;
	priv->map_size = GL2_FTPM_TOTAL_SIZE + meta_size;
	mutex_init(&priv->lock);
	dev_set_drvdata(dev, priv);

	rc = gl2_ftpm_map_region(priv);
	if (rc)
		return rc;

	rc = gl2_ftpm_activate(priv);
	if (rc) {
		/*
		 * Keep VA mapped once any CPU may hold GXF_ENTER_EL1 pointing
		 * into CODE; only unmap if cpuhp activation never succeeded.
		 */
		return rc;
	}

	return 0;
}

static const struct of_device_id gl2_ftpm_of_match[] = {
	{ .compatible = "aurora,gl2-ftpm-v1" },
	{ }
};
MODULE_DEVICE_TABLE(of, gl2_ftpm_of_match);

/*
 * Built-in non-unbindable platform driver: unmapping the GL2 VA while online
 * CPUs hold GXF_ENTER_EL1 pointing at CODE would create a UAF on genter.
 */
static struct platform_driver gl2_ftpm_driver = {
	.probe = gl2_ftpm_probe,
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
