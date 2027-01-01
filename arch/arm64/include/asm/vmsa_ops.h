/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_VMSA_OPS_H
#define __ASM_VMSA_OPS_H

#ifndef __ASSEMBLER__

#include <linux/bits.h>
#include <linux/jump_label.h>
#include <linux/types.h>
#include <asm/sysreg.h>

struct pbe;
struct task_struct;

/**
 * ARM64_VMSA_CAP_NO_USER_CNP - Disallow Common-not-Private on user TTBR0_EL1
 *
 * When declared in struct arm64_vmsa_ops.caps, the kernel omits TTBRx_EL1_CnP
 * on user page table roots (TTBR0_EL1) while retaining CnP on the kernel root
 * (TTBR1_EL1). Without user-root CnP, the ASID rollover race cannot produce
 * conflicting shared-TLB entries across PEs, so check_and_switch_context()
 * drops its pre-switch reserved-TTBR0 write and reduces each user context
 * switch to a single switch_user_root() call.
 */
#define ARM64_VMSA_CAP_NO_USER_CNP	BIT(0)

/**
 * ARM64_VMSA_CAP_NO_DISABLE_ENIA - Forbid clearing PR_PAC_APIAKEY
 *
 * When declared in struct arm64_vmsa_ops.caps, ptrauth_set_enabled_keys()
 * refuses requests to clear PR_PAC_APIAKEY (SCTLR_ELx.EnIA). Keeping EnIA
 * enabled for all 64-bit tasks ensures kernel entry and exit never need to
 * toggle SCTLR_EL1.EnIA.
 */
#define ARM64_VMSA_CAP_NO_DISABLE_ENIA	BIT(1)

/**
 * ARM64_VMSA_CAP_NO_KEXEC - Refuse kexec and kdump image load/execution
 *
 * When declared in struct arm64_vmsa_ops.caps, machine_kexec_prepare()
 * refuses kexec and crash-kernel loads with -EPERM, because tearing down
 * the MMU and switching to a kexec transition page table is incompatible
 * with an enforcing VMSA backend.
 */
#define ARM64_VMSA_CAP_NO_KEXEC		BIT(2)

/**
 * ARM64_VMSA_CAP_NO_EFI_RUNTIME - Disable EFI runtime services
 *
 * When declared in struct arm64_vmsa_ops.caps, EFI runtime services are
 * disabled so firmware never runs under a separate TTBR0_EL1 runtime page
 * table or expects unmediated VMSA state changes.
 */
#define ARM64_VMSA_CAP_NO_EFI_RUNTIME	BIT(3)

/**
 * ARM64_VMSA_CAP_NO_TTBR1_REPLACE - Forbid runtime TTBR1_EL1 replacement
 *
 * When declared in struct arm64_vmsa_ops.caps, the kernel must not replace
 * TTBR1_EL1 directly after backend registration (for example via
 * __cpu_replace_ttbr1() to enable swapper CnP during setup_system_features(),
 * or parking secondary CPUs in wait_linear_map_split_to_ptes()).
 */
#define ARM64_VMSA_CAP_NO_TTBR1_REPLACE	BIT(4)

/**
 * ARM64_VMSA_CAP_NO_HW_DBM - Suppress hardware dirty-bit management (TCR.HD)
 *
 * When declared in struct arm64_vmsa_ops.caps, cpu_enable_hw_dbm() does not
 * set TCR_EL1.HD even on CPUs reporting FEAT_HAFDBS >= 2. Required by
 * page-table-enforcing backends whose permission encoding or read-only table
 * invariants are incompatible with autonomous hardware clears of PTE AP[2].
 */
#define ARM64_VMSA_CAP_NO_HW_DBM	BIT(5)

/**
 * ARM64_VMSA_CAP_MEDIATED_HIBERNATE - Backend mediates authenticated S4 hibernation
 *
 * When declared alongside ARM64_VMSA_CAP_NO_TTBR1_REPLACE, the backend
 * authenticates and snapshots the image during swsusp_save() and performs
 * the atomic TTBR1_EL1 replacement and restore sequence on resume without
 * exposing raw EL2 TTBR1 writes to the kernel.
 */
#define ARM64_VMSA_CAP_MEDIATED_HIBERNATE BIT(6)

#ifdef CONFIG_ARM64_VMSA_OPS

/**
 * struct arm64_vmsa_cpu_init - Requested VMSA state for a pre-established CPU
 * @ttbr1: Desired TTBR1_EL1 value (kernel root, including CnP if active).
 * @ttbr0: Desired TTBR0_EL1 value (reserved_pg_dir; no idmap needed).
 * @tcr: Desired TCR_EL1 value (with final T0SZ/T1SZ/IPS/TG/A1 bits).
 * @tcr2: Desired TCR2_EL1 value (0 when FEAT_TCR2 is absent).
 * @mair: Desired MAIR_EL1 value.
 * @sctlr: Desired SCTLR_EL1 value (MMU and caches on, kernel PAC bits if used).
 * @vbar: Desired VBAR_EL1 virtual address (kernel exception vectors).
 * @hcr: Desired HCR_EL2 value (VHE host flags, or 0 at EL1).
 * @hcrx: Desired HCRX_EL2 value (0 at EL1 or when FEAT_HCX is absent).
 * @entry_va: Kernel virtual entry address to enter with the MMU enabled
 *	(secondary_entry_vmsa_ready for secondary bring-up).
 * @task: Virtual address of the target CPU's idle task_struct (passed in x0).
 * @boot_mode: Boot mode word (e.g. BOOT_CPU_MODE_EL2 | BOOT_CPU_FLAG_E2H)
 *	passed in x1.
 *
 * Populated by arm64_vmsa_prepare_cpu_boot() and passed to a backend whose
 * privileged layer validates the requested register values, installs them,
 * arms any hardware register locking, and transfers control to @entry_va
 * with the MMU active and DAIF exceptions masked.
 */
struct arm64_vmsa_cpu_init {
	u64 ttbr1;
	u64 ttbr0;
	u64 tcr;
	u64 tcr2;
	u64 mair;
	u64 sctlr;
	u64 vbar;
	u64 hcr;
	u64 hcrx;
	u64 entry_va;
	u64 task;
	u64 boot_mode;
};

/**
 * struct arm64_vmsa_ops - callbacks for mediating runtime VMSA register writes
 * @caps: Bitmask of ARM64_VMSA_CAP_* backend policy/capability flags.
 * @switch_user_root: Switch the active user page table root to @pgd_phys with
 *	ASID @asid and Common-not-Private bit @cnp, completing with an ISB.
 * @switch_user_root_tcr: Atomically switch the user page table root and update
 *	TCR_EL1 (e.g. TG0/T0SZ) in a single call, following break-before-make
 *	ordering: install reserved_pg_dir, ISB, clear @tcr_clear and set
 *	@tcr_set in TCR_EL1, ISB, local TLB invalidation, then install
 *	(@pgd_phys, @asid, @cnp) and complete with an ISB. If NULL on a
 *	registered backend, falls back to the individual vmsa_ops callbacks.
 * @set_reserved_ttbr0_nosync: Point TTBR0_EL1 at reserved_pg_dir without an
 *	explicit ISB.
 * @install_ttbr0: Install a raw TTBR0_EL1 value (used by kexec/hibernation).
 * @sctlr_clear_set: Clear @clear bits and set @set bits in SCTLR_EL1.
 * @tcr_clear_set: Clear @clear bits and set @set bits in TCR_EL1.
 * @tcr2_clear_set: Clear @clear bits and set @set bits in TCR2_EL1. Only used
 *	on CPUs implementing FEAT_TCR2; whether direct TCR2_EL1 writes are
 *	blocked under hardware-trapping backends is currently unknown and
 *	implementation-defined, so the hook is retained for FEAT_TCR2 systems.
 * @mair_clear_set: Clear @clear bits and set @set bits in MAIR_EL1.
 * @entry_sctlr_set_enia: Optional assembly-safe callback invoked from the
 *	cold PAC-disabled path of kernel_entry 0 to set SCTLR_EL1.EnIA.
 *	Interrupts are masked; must clobber only x0 and x1, must not use
 *	the stack, PAC, SCS, or instrumentation, and must begin with "bti j".
 * @exit_sctlr_clear_enia: Optional assembly-safe callback invoked from the
 *	cold PAC-disabled path of kernel_exit 0 to clear SCTLR_EL1.EnIA.
 *	Same ABI constraints as @entry_sctlr_set_enia.
 * @reserved_asid: Optional non-zero hardware ASID reserved for the backend
 *	(0 if none). The ASID allocator will never hand out this ASID (or
 *	either half of its KPTI pair when KPTI is active).
 * @cpu_boot_prepare: Optional callback invoked from __cpu_up() before booting
 *	secondary @cpu when the privileged layer establishes the CPU's VMSA
 *	state before handing control to @init->entry_va.
 * @cpu_boot_timeout: Optional callback invoked from __cpu_up() if secondary
 *	@cpu does not come online within the bring-up timeout, allowing the
 *	backend to report per-CPU diagnostics without escalating to a panic.
 *
 * Any callback left NULL falls back to the direct architectural register write.
 *
 * Note: An enforcing backend (such as a privileged monitor with hardware
 * register trapping enabled) may render direct EL2/EL1 writes to mediated VMSA
 * registers architecturally illegal (trapping as undefined instructions), even
 * when writing back the same value. Once such a backend is active on a CPU,
 * no runtime path may bypass the vmsa_ops helpers, and the backend must supply
 * callbacks for every blocked register.
 */
struct arm64_vmsa_ops {
	unsigned long caps;
	u16 reserved_asid;
	void (*switch_user_root)(phys_addr_t pgd_phys, unsigned long asid,
				 bool cnp);
	void (*switch_user_root_tcr)(phys_addr_t pgd_phys, unsigned long asid,
				     bool cnp, u64 tcr_clear, u64 tcr_set);
	void (*set_reserved_ttbr0_nosync)(void);
	void (*install_ttbr0)(phys_addr_t ttbr0);
	void (*sctlr_clear_set)(u64 clear, u64 set);
	void (*tcr_clear_set)(u64 clear, u64 set);
	void (*tcr2_clear_set)(u64 clear, u64 set);
	void (*mair_clear_set)(u64 clear, u64 set);
	void (*entry_sctlr_set_enia)(void);
	void (*exit_sctlr_clear_enia)(void);
	int (*cpu_boot_prepare)(unsigned int cpu,
				const struct arm64_vmsa_cpu_init *init);
	void (*cpu_boot_timeout)(unsigned int cpu);
	int (*cpu_suspend_prepare)(unsigned int cpu,
				   const struct arm64_vmsa_cpu_init *init);
	int (*cpu_suspend_enter)(unsigned long flags);
	void (*cpu_suspend_exit)(void);
	int (*hibernate_snapshot_begin)(void);
	int (*hibernate_snapshot_hash_page)(unsigned long orig_pfn,
					    unsigned long data_pfn);
	int (*hibernate_snapshot_hash_end)(void);
	void (*hibernate_snapshot_abort)(void);
	int (*hibernate_snapshot_finalize)(void *hdr_buf, size_t max_len,
					   u32 *len_out,
					   phys_addr_t target_ttbr1,
					   u64 reenter_va,
					   phys_addr_t reserved_ttbr0,
					   u64 boot_layout);
	int (*hibernate_image_ranges_begin)(void);
	int (*hibernate_image_range)(unsigned long start_pfn,
				     unsigned long nr_pages);
	int (*hibernate_cpu_disable)(int sleep_cpu);
	u32 (*hibernate_hdr_size)(void);
	int (*hibernate_restore)(const void *hdr_buf, u32 hdr_len,
				 struct pbe *pblist);
	void (*hibernate_restored)(void);
};

DECLARE_STATIC_KEY_FALSE(arm64_vmsa_ops_active);
DECLARE_STATIC_KEY_FALSE(arm64_vmsa_no_user_cnp);
DECLARE_STATIC_KEY_FALSE(arm64_vmsa_no_hw_dbm);

int arm64_vmsa_ops_register(const struct arm64_vmsa_ops *ops);
void arm64_vmsa_ops_unregister(const struct arm64_vmsa_ops *ops);
bool arm64_vmsa_has_cap(unsigned long cap);
unsigned int __arm64_vmsa_reserved_asid(void);
int arm64_vmsa_prepare_cpu_boot(unsigned int cpu, struct task_struct *idle);
void arm64_vmsa_cpu_boot_timeout(unsigned int cpu);
int arm64_vmsa_prepare_cpu_suspend(unsigned int cpu);
int arm64_vmsa_cpu_suspend_enter(unsigned long flags);
void arm64_vmsa_cpu_suspend_exit(void);
int arm64_vmsa_hibernate_snapshot_begin(void);
int arm64_vmsa_hibernate_snapshot_hash_page(unsigned long orig_pfn,
					    unsigned long data_pfn);
int arm64_vmsa_hibernate_snapshot_hash_end(void);
void arm64_vmsa_hibernate_snapshot_abort(void);
int arm64_vmsa_hibernate_snapshot_finalize(void *hdr_buf, size_t max_len,
					   u32 *len_out,
					   phys_addr_t target_ttbr1,
					   u64 reenter_va,
					   phys_addr_t reserved_ttbr0,
					   u64 boot_layout);
int arm64_vmsa_hibernate_image_ranges_begin(void);
int arm64_vmsa_hibernate_image_range(unsigned long start_pfn,
				     unsigned long nr_pages);
int arm64_vmsa_hibernate_cpu_disable(int sleep_cpu);
u32 arm64_vmsa_hibernate_hdr_size(void);
int arm64_vmsa_hibernate_restore(const void *hdr_buf, u32 hdr_len,
				 struct pbe *pblist);
void arm64_vmsa_hibernate_restored(void);
void arm64_asid_sync_reserved(void);

asmlinkage void secondary_entry_vmsa_ready(struct task_struct *idle,
					   unsigned long boot_mode);
asmlinkage void secondary_start_kernel_vmsa_ready(void);
asmlinkage void cpu_resume_vmsa_ready(void);
asmlinkage void cpu_do_resume_vmsa_sysregs(u64 saved_tcr, u64 saved_sctlr,
					   u64 saved_tcr2);

void arm64_vmsa_direct_switch_user_root(phys_addr_t pgd_phys,
					unsigned long asid, bool cnp);
void arm64_vmsa_direct_switch_user_root_tcr(phys_addr_t pgd_phys,
					    unsigned long asid, bool cnp,
					    u64 tcr_clear, u64 tcr_set);
void arm64_vmsa_direct_set_reserved_ttbr0_nosync(void);
void arm64_vmsa_direct_install_ttbr0(phys_addr_t ttbr0);
void arm64_vmsa_direct_sctlr_clear_set(u64 clear, u64 set);
void arm64_vmsa_direct_tcr_clear_set(u64 clear, u64 set);
void arm64_vmsa_direct_tcr2_clear_set(u64 clear, u64 set);
void arm64_vmsa_direct_mair_clear_set(u64 clear, u64 set);

void __arm64_vmsa_switch_user_root(phys_addr_t pgd_phys, unsigned long asid,
				   bool cnp);
void __arm64_vmsa_switch_user_root_tcr(phys_addr_t pgd_phys, unsigned long asid,
				       bool cnp, u64 tcr_clear, u64 tcr_set);
void __arm64_vmsa_set_reserved_ttbr0_nosync(void);
void __arm64_vmsa_install_ttbr0(phys_addr_t ttbr0);
void __arm64_vmsa_sctlr_clear_set(u64 clear, u64 set);
void __arm64_vmsa_tcr_clear_set(u64 clear, u64 set);
void __arm64_vmsa_tcr2_clear_set(u64 clear, u64 set);
void __arm64_vmsa_mair_clear_set(u64 clear, u64 set);

/**
 * arm64_vmsa_user_cnp_allowed() - Report whether TTBR0_EL1 may set CnP
 *
 * Return: false if an active backend declares ARM64_VMSA_CAP_NO_USER_CNP,
 * true otherwise.
 */
static __always_inline bool arm64_vmsa_user_cnp_allowed(void)
{
	return !static_branch_unlikely(&arm64_vmsa_no_user_cnp);
}

/**
 * arm64_vmsa_hw_dbm_disabled() - Check if hardware DBM is suppressed by backend
 *
 * Return: true if an active backend declares ARM64_VMSA_CAP_NO_HW_DBM,
 * false otherwise.
 */
static __always_inline bool arm64_vmsa_hw_dbm_disabled(void)
{
	return static_branch_unlikely(&arm64_vmsa_no_hw_dbm);
}

/**
 * arm64_vmsa_reserved_asid() - Return the ASID reserved by the active backend
 *
 * Return: Non-zero hardware ASID reserved for the active VMSA backend, or 0
 * if no backend is active or no ASID is reserved.
 */
static __always_inline unsigned int arm64_vmsa_reserved_asid(void)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active))
		return __arm64_vmsa_reserved_asid();
	return 0;
}

/**
 * vmsa_try_switch_user_root() - Dispatch a user root switch if ops are active
 * @pgd_phys: Physical address of the user PGD.
 * @asid: Hardware ASID to activate.
 * @cnp: Whether to set TTBRx_EL1_CnP on TTBR0_EL1.
 *
 * Return: true if an active backend handled the switch (including ISB),
 * false if the caller should execute the direct architectural sequence.
 */
static __always_inline bool vmsa_try_switch_user_root(phys_addr_t pgd_phys,
						      unsigned long asid,
						      bool cnp)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active)) {
		__arm64_vmsa_switch_user_root(pgd_phys, asid, cnp);
		return true;
	}
	return false;
}

/**
 * vmsa_try_switch_user_root_tcr() - Dispatch a combined user root + TCR switch
 * @pgd_phys: Physical address of the user PGD (or reserved_pg_dir).
 * @asid: Hardware ASID to activate.
 * @cnp: Whether to set TTBRx_EL1_CnP on TTBR0_EL1.
 * @tcr_clear: Bitmask of TCR_EL1 bits to clear.
 * @tcr_set: Bitmask of TCR_EL1 bits to set.
 *
 * Return: true if an active backend handled the combined switch (including
 * break-before-make reserved TTBR0, TCR update, local TLBI, new root, and
 * ISB), false if the caller should execute the direct architectural sequence.
 */
static __always_inline bool vmsa_try_switch_user_root_tcr(phys_addr_t pgd_phys,
							  unsigned long asid,
							  bool cnp,
							  u64 tcr_clear,
							  u64 tcr_set)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active)) {
		__arm64_vmsa_switch_user_root_tcr(pgd_phys, asid, cnp,
						  tcr_clear, tcr_set);
		return true;
	}
	return false;
}

/**
 * vmsa_set_reserved_ttbr0_nosync() - Point TTBR0_EL1 at reserved_pg_dir
 * @ttbr: Pre-encoded TTBR0_EL1 value for reserved_pg_dir used on the direct
 *	path when no backend is active.
 */
static __always_inline void vmsa_set_reserved_ttbr0_nosync(unsigned long ttbr)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active)) {
		__arm64_vmsa_set_reserved_ttbr0_nosync();
		return;
	}
	write_sysreg(ttbr, ttbr0_el1);
}

/**
 * vmsa_install_ttbr0() - Write a raw value to TTBR0_EL1
 * @ttbr0: Encoded TTBR0_EL1 value to install.
 */
static __always_inline void vmsa_install_ttbr0(phys_addr_t ttbr0)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active)) {
		__arm64_vmsa_install_ttbr0(ttbr0);
		return;
	}
	write_sysreg(ttbr0, ttbr0_el1);
}

/**
 * vmsa_sctlr_clear_set() - Clear and set bits in SCTLR_EL1
 * @clear: Bitmask of bits to clear.
 * @set: Bitmask of bits to set.
 */
static __always_inline void vmsa_sctlr_clear_set(u64 clear, u64 set)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active)) {
		__arm64_vmsa_sctlr_clear_set(clear, set);
		return;
	}
	sysreg_clear_set(sctlr_el1, clear, set);
}

/**
 * vmsa_tcr_clear_set() - Clear and set bits in TCR_EL1
 * @clear: Bitmask of bits to clear.
 * @set: Bitmask of bits to set.
 */
static __always_inline void vmsa_tcr_clear_set(u64 clear, u64 set)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active)) {
		__arm64_vmsa_tcr_clear_set(clear, set);
		return;
	}
	sysreg_clear_set(tcr_el1, clear, set);
}

/**
 * vmsa_tcr2_clear_set() - Clear and set bits in TCR2_EL1
 * @clear: Bitmask of bits to clear.
 * @set: Bitmask of bits to set.
 */
static __always_inline void vmsa_tcr2_clear_set(u64 clear, u64 set)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active)) {
		__arm64_vmsa_tcr2_clear_set(clear, set);
		return;
	}
	arm64_vmsa_direct_tcr2_clear_set(clear, set);
}

/**
 * vmsa_mair_clear_set() - Clear and set bits in MAIR_EL1
 * @clear: Bitmask of bits to clear.
 * @set: Bitmask of bits to set.
 */
static __always_inline void vmsa_mair_clear_set(u64 clear, u64 set)
{
	if (static_branch_unlikely(&arm64_vmsa_ops_active)) {
		__arm64_vmsa_mair_clear_set(clear, set);
		return;
	}
	sysreg_clear_set(mair_el1, clear, set);
}

#else /* !CONFIG_ARM64_VMSA_OPS */

static __always_inline bool arm64_vmsa_has_cap(unsigned long cap)
{
	return false;
}

static __always_inline unsigned int arm64_vmsa_reserved_asid(void)
{
	return 0;
}

static __always_inline int arm64_vmsa_prepare_cpu_boot(unsigned int cpu,
						       struct task_struct *idle)
{
	return 0;
}

static __always_inline void arm64_vmsa_cpu_boot_timeout(unsigned int cpu)
{
}

static __always_inline int arm64_vmsa_prepare_cpu_suspend(unsigned int cpu)
{
	return 0;
}

static __always_inline int arm64_vmsa_cpu_suspend_enter(unsigned long flags)
{
	return 0;
}

static __always_inline void arm64_vmsa_cpu_suspend_exit(void)
{
}

static __always_inline int arm64_vmsa_hibernate_snapshot_begin(void)
{
	return 0;
}

static __always_inline int arm64_vmsa_hibernate_snapshot_hash_page(
		unsigned long orig_pfn, unsigned long data_pfn)
{
	return 0;
}

static __always_inline int arm64_vmsa_hibernate_snapshot_hash_end(void)
{
	return 0;
}

static __always_inline void arm64_vmsa_hibernate_snapshot_abort(void)
{
}

static __always_inline int arm64_vmsa_hibernate_snapshot_finalize(
		void *hdr_buf, size_t max_len, u32 *len_out,
		phys_addr_t target_ttbr1, u64 reenter_va,
		phys_addr_t reserved_ttbr0, u64 boot_layout)
{
	if (len_out)
		*len_out = 0;
	return 0;
}

static __always_inline int arm64_vmsa_hibernate_image_ranges_begin(void)
{
	return 0;
}

static __always_inline int arm64_vmsa_hibernate_image_range(
		unsigned long start_pfn, unsigned long nr_pages)
{
	return 0;
}

static __always_inline int arm64_vmsa_hibernate_cpu_disable(int sleep_cpu)
{
	return 0;
}

static __always_inline u32 arm64_vmsa_hibernate_hdr_size(void)
{
	return 0;
}

static __always_inline int arm64_vmsa_hibernate_restore(
		const void *hdr_buf, u32 hdr_len, struct pbe *pblist)
{
	return -EOPNOTSUPP;
}

static __always_inline void arm64_vmsa_hibernate_restored(void)
{
}

static __always_inline bool arm64_vmsa_user_cnp_allowed(void)
{
	return true;
}

static __always_inline bool arm64_vmsa_hw_dbm_disabled(void)
{
	return false;
}

static __always_inline bool vmsa_try_switch_user_root(phys_addr_t pgd_phys,
						      unsigned long asid,
						      bool cnp)
{
	return false;
}

static __always_inline bool vmsa_try_switch_user_root_tcr(phys_addr_t pgd_phys,
							  unsigned long asid,
							  bool cnp,
							  u64 tcr_clear,
							  u64 tcr_set)
{
	return false;
}

static __always_inline void vmsa_set_reserved_ttbr0_nosync(unsigned long ttbr)
{
	write_sysreg(ttbr, ttbr0_el1);
}

static __always_inline void vmsa_install_ttbr0(phys_addr_t ttbr0)
{
	write_sysreg(ttbr0, ttbr0_el1);
}

static __always_inline void vmsa_sctlr_clear_set(u64 clear, u64 set)
{
	sysreg_clear_set(sctlr_el1, clear, set);
}

static __always_inline void vmsa_tcr_clear_set(u64 clear, u64 set)
{
	sysreg_clear_set(tcr_el1, clear, set);
}

static __always_inline void vmsa_tcr2_clear_set(u64 clear, u64 set)
{
	sysreg_clear_set(REG_TCR2_EL1, clear, set);
}

static __always_inline void vmsa_mair_clear_set(u64 clear, u64 set)
{
	sysreg_clear_set(mair_el1, clear, set);
}

#endif /* CONFIG_ARM64_VMSA_OPS */
#endif /* !__ASSEMBLER__ */
#endif /* __ASM_VMSA_OPS_H */
