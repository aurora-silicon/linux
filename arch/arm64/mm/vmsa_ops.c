// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitfield.h>
#include <linux/efi.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/jump_label.h>
#include <linux/mmu_context.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/smp.h>

#include <asm/barrier.h>
#include <asm/cpufeature.h>
#include <asm/pgtable-hwdef.h>
#include <asm/sections.h>
#include <asm/sysreg.h>
#include <asm/tlbflush.h>
#include <asm/vectors.h>
#include <asm/virt.h>
#include <asm/vmsa_ops.h>

DEFINE_STATIC_KEY_FALSE(arm64_vmsa_ops_active);
DEFINE_STATIC_KEY_FALSE(arm64_vmsa_no_user_cnp);
DEFINE_STATIC_KEY_FALSE(arm64_vmsa_no_hw_dbm);
EXPORT_SYMBOL_GPL(arm64_vmsa_no_hw_dbm);

static DEFINE_MUTEX(vmsa_ops_lock);
static const struct arm64_vmsa_ops *vmsa_ops;

void (*arm64_vmsa_entry_set_enia_hook)(void);
void (*arm64_vmsa_exit_clear_enia_hook)(void);

/**
 * arm64_vmsa_has_cap() - Query whether the active backend declares @cap
 * @cap: One or more ARM64_VMSA_CAP_* capability bits.
 *
 * Return: true if a backend is registered and declares all bits in @cap.
 */
bool arm64_vmsa_has_cap(unsigned long cap)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	return ops && (ops->caps & cap) == cap;
}

unsigned int __arm64_vmsa_reserved_asid(void)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	return ops ? ops->reserved_asid : 0;
}

static inline u64 arm64_vmsa_default_tg0(void)
{
	if (IS_ENABLED(CONFIG_ARM64_64K_PAGES))
		return TCR_TG0_64K;
	if (IS_ENABLED(CONFIG_ARM64_16K_PAGES))
		return TCR_TG0_16K;
	return TCR_TG0_4K;
}

static void arm64_vmsa_fill_cpu_init(struct arm64_vmsa_cpu_init *init,
				     u64 entry_va, struct task_struct *idle)
{
	u64 tcr, tcr2 = 0, hcrx = 0, mmfr1, mmfr3;

	tcr = (read_sysreg(tcr_el1) & ~(TCR_EL1_T0SZ_MASK | TCR_TG0_MASK)) |
	      TCR_T0SZ(vabits_actual) | arm64_vmsa_default_tg0();
	mmfr3 = read_cpuid(ID_AA64MMFR3_EL1);
	if (cpuid_feature_extract_unsigned_field(mmfr3,
						 ID_AA64MMFR3_EL1_TCRX_SHIFT))
		tcr2 = read_sysreg_s(SYS_TCR2_EL1);
	if (is_kernel_in_hyp_mode()) {
		mmfr1 = read_cpuid(ID_AA64MMFR1_EL1);
		if (cpuid_feature_extract_unsigned_field(mmfr1,
							 ID_AA64MMFR1_EL1_HCX_SHIFT))
			hcrx = read_sysreg_s(SYS_HCRX_EL2);
	}

	*init = (struct arm64_vmsa_cpu_init) {
		.ttbr1 = phys_to_ttbr(__pa_symbol(swapper_pg_dir)) |
			 (read_sysreg(ttbr1_el1) & TTBRx_EL1_CnP),
		.ttbr0 = phys_to_ttbr(__pa_symbol(reserved_pg_dir)),
		.tcr = tcr,
		.tcr2 = tcr2,
		.mair = read_sysreg(mair_el1),
		.sctlr = read_sysreg(sctlr_el1),
		.vbar = (u64)vectors,
		.hcr = is_kernel_in_hyp_mode() ? read_sysreg(hcr_el2) : 0,
		.hcrx = hcrx,
		.entry_va = entry_va,
		.task = (u64)idle,
		.boot_mode = is_kernel_in_hyp_mode() ?
			     (BOOT_CPU_MODE_EL2 | BOOT_CPU_FLAG_E2H) :
			     BOOT_CPU_MODE_EL1,
	};
}

/**
 * arm64_vmsa_prepare_cpu_boot() - Populate and submit secondary CPU VMSA state
 * @cpu: Logical CPU number being brought online.
 * @idle: Idle task_struct allocated for @cpu.
 *
 * When the active backend provides @cpu_boot_prepare, collects the desired
 * translation-control register state from the live boot environment and hands
 * it to the backend so the privileged layer can establish the translation
 * regime before jumping to secondary_entry_vmsa_ready().
 *
 * Return: 0 on success (or if no backend requires pre-established boot), or a
 * negative errno from the backend.
 */
int arm64_vmsa_prepare_cpu_boot(unsigned int cpu, struct task_struct *idle)
{
	const struct arm64_vmsa_ops *ops;
	struct arm64_vmsa_cpu_init init;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->cpu_boot_prepare)
		return 0;

	arm64_vmsa_fill_cpu_init(&init, (u64)secondary_entry_vmsa_ready, idle);
	return ops->cpu_boot_prepare(cpu, &init);
}

/**
 * arm64_vmsa_cpu_boot_timeout() - Report a secondary bring-up timeout to backend
 * @cpu: Logical CPU number that failed to come online.
 */
void arm64_vmsa_cpu_boot_timeout(unsigned int cpu)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return;

	ops = READ_ONCE(vmsa_ops);
	if (ops && ops->cpu_boot_timeout)
		ops->cpu_boot_timeout(cpu);
}

/**
 * arm64_vmsa_prepare_cpu_suspend() - Register pre-established resume VMSA state
 * @cpu: Logical CPU number preparing to power down and resume via reset vector.
 *
 * When the active backend provides @cpu_suspend_prepare, collects the live
 * VMSA register state and registers cpu_resume_vmsa_ready() as the wake entry
 * point so the privileged layer re-arms and enables the MMU before returning
 * to the kernel.
 *
 * Return: 0 on success (or when no backend hook is registered), or negative errno.
 */
int arm64_vmsa_prepare_cpu_suspend(unsigned int cpu)
{
#ifdef CONFIG_CPU_PM
	const struct arm64_vmsa_ops *ops;
	struct arm64_vmsa_cpu_init init;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->cpu_suspend_prepare)
		return 0;

	arm64_vmsa_fill_cpu_init(&init, (u64)cpu_resume_vmsa_ready, NULL);
	return ops->cpu_suspend_prepare(cpu, &init);
#else
	return -EOPNOTSUPP;
#endif
}
EXPORT_SYMBOL_GPL(arm64_vmsa_prepare_cpu_suspend);

/**
 * arm64_vmsa_cpu_suspend_enter() - Notify VMSA backend that this CPU is powering down
 * @flags: Backend-defined sleep entry flags (0 for default D-cache-on power-down).
 *
 * Return: 0 on success (or when no backend hook is registered), or negative errno.
 */
int arm64_vmsa_cpu_suspend_enter(unsigned long flags)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->cpu_suspend_enter)
		return 0;

	return ops->cpu_suspend_enter(flags);
}
EXPORT_SYMBOL_GPL(arm64_vmsa_cpu_suspend_enter);

/**
 * arm64_vmsa_cpu_suspend_exit() - Notify VMSA backend on physical CPU resume
 */
void arm64_vmsa_cpu_suspend_exit(void)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return;

	ops = READ_ONCE(vmsa_ops);
	if (ops && ops->cpu_suspend_exit)
		ops->cpu_suspend_exit();
}

int arm64_vmsa_hibernate_snapshot_begin(void)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_snapshot_begin)
		return 0;

	return ops->hibernate_snapshot_begin();
}

int arm64_vmsa_hibernate_snapshot_hash_page(unsigned long orig_pfn,
					    unsigned long data_pfn)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_snapshot_hash_page)
		return 0;

	return ops->hibernate_snapshot_hash_page(orig_pfn, data_pfn);
}

int arm64_vmsa_hibernate_snapshot_hash_end(void)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_snapshot_hash_end)
		return 0;

	return ops->hibernate_snapshot_hash_end();
}

void arm64_vmsa_hibernate_snapshot_abort(void)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return;

	ops = READ_ONCE(vmsa_ops);
	if (ops && ops->hibernate_snapshot_abort)
		ops->hibernate_snapshot_abort();
}

int arm64_vmsa_hibernate_snapshot_finalize(void *hdr_buf, size_t max_len,
					   u32 *len_out,
					   phys_addr_t target_ttbr1,
					   u64 reenter_va,
					   phys_addr_t reserved_ttbr0,
					   u64 boot_layout)
{
	const struct arm64_vmsa_ops *ops;

	if (len_out)
		*len_out = 0;
	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_snapshot_finalize)
		return 0;

	return ops->hibernate_snapshot_finalize(hdr_buf, max_len, len_out,
						target_ttbr1, reenter_va,
						reserved_ttbr0, boot_layout);
}

int arm64_vmsa_hibernate_image_ranges_begin(void)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_image_ranges_begin)
		return 0;

	return ops->hibernate_image_ranges_begin();
}

int arm64_vmsa_hibernate_image_range(unsigned long start_pfn,
				     unsigned long nr_pages)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_image_range)
		return 0;

	return ops->hibernate_image_range(start_pfn, nr_pages);
}

int arm64_vmsa_hibernate_cpu_disable(int sleep_cpu)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_cpu_disable)
		return 0;

	return ops->hibernate_cpu_disable(sleep_cpu);
}

u32 arm64_vmsa_hibernate_hdr_size(void)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return 0;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_hdr_size)
		return 0;

	return ops->hibernate_hdr_size();
}

int arm64_vmsa_hibernate_restore(const void *hdr_buf, u32 hdr_len,
				 struct pbe *pblist)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return -EOPNOTSUPP;

	ops = READ_ONCE(vmsa_ops);
	if (!ops || !ops->hibernate_restore)
		return -EOPNOTSUPP;

	return ops->hibernate_restore(hdr_buf, hdr_len, pblist);
}

void arm64_vmsa_hibernate_restored(void)
{
	const struct arm64_vmsa_ops *ops;

	if (!static_branch_unlikely(&arm64_vmsa_ops_active))
		return;

	ops = READ_ONCE(vmsa_ops);
	if (ops && ops->hibernate_restored)
		ops->hibernate_restored();
}

/**
 * arm64_vmsa_direct_set_reserved_ttbr0_nosync() - Direct reserved TTBR0 write
 *
 * Installs reserved_pg_dir in TTBR0_EL1 without an explicit ISB. Intended
 * for use by vmsa_ops backends that delegate to the direct register write.
 */
void arm64_vmsa_direct_set_reserved_ttbr0_nosync(void)
{
	unsigned long ttbr = phys_to_ttbr(__pa_symbol(reserved_pg_dir));

	write_sysreg(ttbr, ttbr0_el1);
}

/**
 * arm64_vmsa_direct_install_ttbr0() - Direct raw TTBR0_EL1 write
 * @ttbr0: Encoded TTBR0_EL1 value to install.
 */
void arm64_vmsa_direct_install_ttbr0(phys_addr_t ttbr0)
{
	write_sysreg(ttbr0, ttbr0_el1);
}

/**
 * arm64_vmsa_direct_switch_user_root() - Direct user root and ASID switch
 * @pgd_phys: Physical address of the user PGD.
 * @asid: Hardware ASID to activate.
 * @cnp: Whether to set the Common-not-Private bit in TTBR0_EL1.
 */
void arm64_vmsa_direct_switch_user_root(phys_addr_t pgd_phys,
					unsigned long asid, bool cnp)
{
	unsigned long ttbr0 = phys_to_ttbr(pgd_phys);
	unsigned long ttbr1, reserved;

	if (cnp && asid)
		ttbr0 |= TTBRx_EL1_CnP;

	if (arm64_asid_in_ttbr0()) {
		ttbr0 |= FIELD_PREP(TTBRx_EL1_ASID_MASK, asid);
		write_sysreg(ttbr0, ttbr0_el1);
		isb();
		return;
	}

	ttbr1 = read_sysreg(ttbr1_el1);
	reserved = phys_to_ttbr(__pa_symbol(reserved_pg_dir));

	if (IS_ENABLED(CONFIG_ARM64_SW_TTBR0_PAN))
		ttbr0 |= FIELD_PREP(TTBRx_EL1_ASID_MASK, asid);

	ttbr1 &= ~TTBRx_EL1_ASID_MASK;
	ttbr1 |= FIELD_PREP(TTBRx_EL1_ASID_MASK, asid);

	write_sysreg(reserved, ttbr0_el1);
	write_sysreg(ttbr1, ttbr1_el1);
	write_sysreg(ttbr0, ttbr0_el1);
	isb();
}

/**
 * arm64_vmsa_direct_switch_user_root_tcr() - Direct combined user root and TCR switch
 * @pgd_phys: Physical address of the user PGD (or reserved_pg_dir).
 * @asid: Hardware ASID to activate.
 * @cnp: Whether to set the Common-not-Private bit in TTBR0_EL1.
 * @tcr_clear: Bitmask of TCR_EL1 bits to clear.
 * @tcr_set: Bitmask of TCR_EL1 bits to set.
 *
 * Preserves architectural break-before-make ordering across a TCR_EL1
 * geometry change (TG0/T0SZ): install reserved_pg_dir and synchronize, update
 * TCR_EL1 and synchronize, invalidate the local TLB, then install the new
 * user root and ASID.
 */
void arm64_vmsa_direct_switch_user_root_tcr(phys_addr_t pgd_phys,
					    unsigned long asid, bool cnp,
					    u64 tcr_clear, u64 tcr_set)
{
	arm64_vmsa_direct_set_reserved_ttbr0_nosync();
	isb();
	arm64_vmsa_direct_tcr_clear_set(tcr_clear, tcr_set);
	isb();
	local_flush_tlb_all();
	arm64_vmsa_direct_switch_user_root(pgd_phys, asid, cnp);
}

/**
 * arm64_vmsa_direct_sctlr_clear_set() - Direct SCTLR_EL1 bit update
 * @clear: Bitmask of bits to clear.
 * @set: Bitmask of bits to set.
 */
void arm64_vmsa_direct_sctlr_clear_set(u64 clear, u64 set)
{
	sysreg_clear_set(sctlr_el1, clear, set);
}

/**
 * arm64_vmsa_direct_tcr_clear_set() - Direct TCR_EL1 bit update
 * @clear: Bitmask of bits to clear.
 * @set: Bitmask of bits to set.
 */
void arm64_vmsa_direct_tcr_clear_set(u64 clear, u64 set)
{
	sysreg_clear_set(tcr_el1, clear, set);
}

/**
 * arm64_vmsa_direct_tcr2_clear_set() - Direct TCR2_EL1 bit update
 * @clear: Bitmask of bits to clear.
 * @set: Bitmask of bits to set.
 */
noinline void __unmediated_text arm64_vmsa_direct_tcr2_clear_set(u64 clear,
								 u64 set)
{
	sysreg_clear_set(REG_TCR2_EL1, clear, set);
}

/**
 * arm64_vmsa_direct_mair_clear_set() - Direct MAIR_EL1 bit update
 * @clear: Bitmask of bits to clear.
 * @set: Bitmask of bits to set.
 */
void arm64_vmsa_direct_mair_clear_set(u64 clear, u64 set)
{
	sysreg_clear_set(mair_el1, clear, set);
}

void __arm64_vmsa_switch_user_root(phys_addr_t pgd_phys, unsigned long asid,
				   bool cnp)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	if (!arm64_vmsa_user_cnp_allowed())
		cnp = false;

	if (ops && ops->switch_user_root)
		ops->switch_user_root(pgd_phys, asid, cnp);
	else
		arm64_vmsa_direct_switch_user_root(pgd_phys, asid, cnp);
}

void __arm64_vmsa_switch_user_root_tcr(phys_addr_t pgd_phys, unsigned long asid,
				       bool cnp, u64 tcr_clear, u64 tcr_set)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	if (!arm64_vmsa_user_cnp_allowed())
		cnp = false;

	if (ops && ops->switch_user_root_tcr) {
		ops->switch_user_root_tcr(pgd_phys, asid, cnp,
					  tcr_clear, tcr_set);
	} else if (ops) {
		__arm64_vmsa_set_reserved_ttbr0_nosync();
		isb();
		__arm64_vmsa_tcr_clear_set(tcr_clear, tcr_set);
		isb();
		local_flush_tlb_all();
		__arm64_vmsa_switch_user_root(pgd_phys, asid, cnp);
	} else {
		arm64_vmsa_direct_switch_user_root_tcr(pgd_phys, asid, cnp,
						       tcr_clear, tcr_set);
	}
}

void __arm64_vmsa_set_reserved_ttbr0_nosync(void)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	if (ops && ops->set_reserved_ttbr0_nosync)
		ops->set_reserved_ttbr0_nosync();
	else
		arm64_vmsa_direct_set_reserved_ttbr0_nosync();
}

void __arm64_vmsa_install_ttbr0(phys_addr_t ttbr0)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	if (ops && ops->install_ttbr0)
		ops->install_ttbr0(ttbr0);
	else
		arm64_vmsa_direct_install_ttbr0(ttbr0);
}

void __arm64_vmsa_sctlr_clear_set(u64 clear, u64 set)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	if (ops && ops->sctlr_clear_set)
		ops->sctlr_clear_set(clear, set);
	else
		arm64_vmsa_direct_sctlr_clear_set(clear, set);
}

void __arm64_vmsa_tcr_clear_set(u64 clear, u64 set)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	if (ops && ops->tcr_clear_set)
		ops->tcr_clear_set(clear, set);
	else
		arm64_vmsa_direct_tcr_clear_set(clear, set);
}

void __arm64_vmsa_tcr2_clear_set(u64 clear, u64 set)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	if (ops && ops->tcr2_clear_set)
		ops->tcr2_clear_set(clear, set);
	else
		arm64_vmsa_direct_tcr2_clear_set(clear, set);
}

void __arm64_vmsa_mair_clear_set(u64 clear, u64 set)
{
	const struct arm64_vmsa_ops *ops = READ_ONCE(vmsa_ops);

	if (ops && ops->mair_clear_set)
		ops->mair_clear_set(clear, set);
	else
		arm64_vmsa_direct_mair_clear_set(clear, set);
}

/*
 * Synchronise live TTBR0_EL1.CnP with arm64_vmsa_no_user_cnp across CPUs so
 * no two PEs ever run the same ASID with disagreeing TTBR0_EL1.CnP bits.
 */
static void vmsa_sync_user_cnp_local(void *info)
{
	struct mm_struct *mm = current->active_mm;
	bool want_cnp = arm64_vmsa_user_cnp_allowed();
	bool has_cnp = !!(read_sysreg(ttbr0_el1) & TTBRx_EL1_CnP);

	if (has_cnp == want_cnp)
		return;

	if (mm && mm != &init_mm && !system_uses_ttbr0_pan()) {
		cpu_set_reserved_ttbr0();
		local_flush_tlb_all();
		cpu_switch_mm(mm->pgd, mm);
	} else {
		local_flush_tlb_all();
	}
}

/**
 * arm64_vmsa_ops_register() - Register a runtime VMSA register ops backend
 * @ops: Callback table to install. Must remain valid until unregistered.
 *
 * Installs @ops and enables the static branch routing runtime VMSA register
 * writes through it. Only one backend may be registered at a time.
 *
 * Return: 0 on success, -EINVAL if @ops is NULL, or -EBUSY if a backend is
 * already registered.
 */
int arm64_vmsa_ops_register(const struct arm64_vmsa_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;

	mutex_lock(&vmsa_ops_lock);
	if (vmsa_ops) {
		ret = -EBUSY;
		goto out;
	}

	WRITE_ONCE(vmsa_ops, ops);
	WRITE_ONCE(arm64_vmsa_entry_set_enia_hook, ops->entry_sctlr_set_enia);
	WRITE_ONCE(arm64_vmsa_exit_clear_enia_hook, ops->exit_sctlr_clear_enia);
	/* Ensure callbacks are visible before activating the static branch. */
	smp_wmb();
	static_branch_enable(&arm64_vmsa_ops_active);

	if (ops->reserved_asid)
		arm64_asid_sync_reserved();

	if (ops->caps & ARM64_VMSA_CAP_NO_USER_CNP) {
		static_branch_enable(&arm64_vmsa_no_user_cnp);
		if (system_supports_cnp())
			on_each_cpu(vmsa_sync_user_cnp_local, NULL, 1);
	}
	if (ops->caps & ARM64_VMSA_CAP_NO_HW_DBM)
		static_branch_enable(&arm64_vmsa_no_hw_dbm);

#ifdef CONFIG_EFI
	if (ops->caps & ARM64_VMSA_CAP_NO_EFI_RUNTIME) {
		efi_disable_runtime();
		if (efi_enabled(EFI_RUNTIME_SERVICES)) {
			pr_info("arm64_vmsa_ops: disabling EFI runtime services\n");
			clear_bit(EFI_RUNTIME_SERVICES, &efi.flags);
		}
	}
#endif
out:
	mutex_unlock(&vmsa_ops_lock);
	return ret;
}

/**
 * arm64_vmsa_ops_unregister() - Unregister the active VMSA register ops backend
 * @ops: Callback table previously passed to arm64_vmsa_ops_register().
 *
 * Disables the static branch, clears the registered backend, and waits for
 * any in-flight callers to finish before returning.
 */
void arm64_vmsa_ops_unregister(const struct arm64_vmsa_ops *ops)
{
	bool had_no_user_cnp;
	bool had_reserved_asid;

	mutex_lock(&vmsa_ops_lock);
	if (vmsa_ops != ops) {
		mutex_unlock(&vmsa_ops_lock);
		return;
	}

	had_no_user_cnp = !!(ops->caps & ARM64_VMSA_CAP_NO_USER_CNP);
	had_reserved_asid = !!ops->reserved_asid;
	if (had_no_user_cnp) {
		static_branch_disable(&arm64_vmsa_no_user_cnp);
		if (system_supports_cnp())
			on_each_cpu(vmsa_sync_user_cnp_local, NULL, 1);
	}
	if (ops->caps & ARM64_VMSA_CAP_NO_HW_DBM)
		static_branch_disable(&arm64_vmsa_no_hw_dbm);

	static_branch_disable(&arm64_vmsa_ops_active);
	WRITE_ONCE(arm64_vmsa_entry_set_enia_hook, NULL);
	WRITE_ONCE(arm64_vmsa_exit_clear_enia_hook, NULL);
	WRITE_ONCE(vmsa_ops, NULL);
	mutex_unlock(&vmsa_ops_lock);

	if (had_reserved_asid)
		arm64_asid_sync_reserved();

	synchronize_rcu();
	kick_all_cpus_sync();
}
