/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Neutral mediation interface for VHE EL2 KVM operations.
 *
 * When CONFIG_KVM_ARM_HYP_MEDIATION is enabled, stage-2 page-table lifecycle
 * and mutation operations and host-affecting EL2 control register writes are
 * routed through this interface so a higher-privilege monitor backend can
 * validate and perform them while keeping KVM (including nested
 * virtualization) in the VHE EL2 host kernel.
 */

#ifndef __ARM64_KVM_HYP_MON_H__
#define __ARM64_KVM_HYP_MON_H__

#include <linux/compiler.h>
#include <linux/jump_label.h>
#include <linux/types.h>

#include <asm/alternative.h>
#include <asm/kvm_arm.h>
#include <asm/kvm_asm.h>
#include <asm/kvm_pgtable.h>
#include <asm/sysreg.h>
#include <asm/tlbflush.h>

struct kvm;
struct kvm_s2_mmu;

/**
 * enum kvm_hyp_tlb_op - Stage-2 / nested TLB maintenance operations
 * @KVM_HYP_TLBI_VMID_IPA:     Invalidate stage-2 IPA (inner-shareable) + VMALLE1IS.
 * @KVM_HYP_TLBI_VMID_IPA_NSH: Invalidate stage-2 IPA (non-shareable) + VMALLE1.
 * @KVM_HYP_TLBI_VMID_RANGE:   Invalidate stage-2 IPA range (inner-shareable) + VMALLE1IS.
 * @KVM_HYP_TLBI_VMID:         Invalidate all stage-1&2 entries for VMID (VMALLS12E1IS).
 * @KVM_HYP_TLBI_CPU_CONTEXT:  Invalidate local stage-1 TLB (VMALLE1) + IC IALLU.
 * @KVM_HYP_TLBI_S1E2:         Emulate nested guest S1E2 TLBI by @sys_encoding.
 */
enum kvm_hyp_tlb_op {
	KVM_HYP_TLBI_VMID_IPA,
	KVM_HYP_TLBI_VMID_IPA_NSH,
	KVM_HYP_TLBI_VMID_RANGE,
	KVM_HYP_TLBI_VMID,
	KVM_HYP_TLBI_CPU_CONTEXT,
	KVM_HYP_TLBI_S1E2,
};

/**
 * struct kvm_hyp_tlb_req - Parameters for a mediated VMID-switched TLBI sequence
 * @op:            TLB maintenance operation to perform.
 * @vtcr:          Stage-2 VTCR_EL2 value to install for the operation.
 * @vttbr:         Stage-2 VTTBR_EL2 value to install for the operation.
 * @restore_vtcr:  Previous VTCR_EL2 to restore when @restore_s2 is true.
 * @restore_vttbr: Previous VTTBR_EL2 to restore when @restore_s2 is true.
 * @restore_s2:    True to restore (@restore_vtcr, @restore_vttbr) on exit.
 * @addr:          IPA or VA operand (depending on @op).
 * @pages:         Number of PAGE_SIZE pages (for KVM_HYP_TLBI_VMID_RANGE).
 * @level:         Translation level hint (for IPA invalidations).
 * @sys_encoding:  Encoded TLBI instruction (for KVM_HYP_TLBI_S1E2).
 */
struct kvm_hyp_tlb_req {
	enum kvm_hyp_tlb_op	op;
	u64			vtcr;
	u64			vttbr;
	u64			restore_vtcr;
	u64			restore_vttbr;
	bool			restore_s2;
	u64			addr;
	unsigned long		pages;
	int			level;
	u64			sys_encoding;
};

/**
 * struct kvm_hyp_at_req - Parameters for a mediated AT instruction sequence
 * @op:             Encoded AT operation (OP_AT_S1E1R/W/A/RP/WP, OP_AT_S1E0R/W).
 * @vaddr:          Virtual address to translate.
 * @hcr:            Guest HCR_EL2 value to install for the AT operation.
 * @restore_hcr:    Host HCR_EL2 value to restore after the AT operation.
 * @pstate_pan:     Guest PSTATE.PAN bit (used by OP_AT_S1E1RP/WP).
 * @vtcr:           Stage-2 VTCR_EL2 value (used when @switch_s2 is true).
 * @vttbr:          Stage-2 VTTBR_EL2 value (used when @switch_s2 is true).
 * @por_el0:        Guest POR_EL0 value (used when @switch_por_el0 is true).
 * @switch_s2:      True to temporarily switch VTCR_EL2/VTTBR_EL2.
 * @switch_por_el0: True to temporarily switch POR_EL0.
 * @restore_isb:    True to emit an unconditional ISB after restoring HCR_EL2.
 */
struct kvm_hyp_at_req {
	u32	op;
	u64	vaddr;
	u64	hcr;
	u64	restore_hcr;
	u64	pstate_pan;
	u64	vtcr;
	u64	vttbr;
	u64	por_el0;
	bool	switch_s2;
	bool	switch_por_el0;
	bool	restore_isb;
};

/**
 * struct kvm_hyp_mon_ops - Backend operations for VHE EL2 KVM mediation
 * @s2_alloc_root:  Register a newly allocated, zeroed stage-2 root table
 *                  (canonical or nested shadow) at @phys of @size bytes,
 *                  starting at @start_level with @vtcr.
 * @s2_free_root:   Release a stage-2 root table before returning its pages
 *                  to the host allocator.
 * @s2_alloc_table: Register a newly allocated, zeroed intermediate stage-2
 *                  table page at @phys for @level.
 * @s2_free_table:  Release an intermediate stage-2 table page at @phys for
 *                  @level before returning it to the host allocator.
 * @s2_clear_pte:   Clear a stage-2 PTE at @ptep (table @level) to zero.
 * @s2_set_pte:     Exclusive (non-shared) store of @new to stage-2 @ptep;
 *                  returns 0 on success or a negative errno if refused.
 * @s2_cmpxchg_pte: Atomic compare-and-exchange of stage-2 @ptep from @old to
 *                  @new; returns 0 on success, -EAGAIN on mismatch, or another
 *                  negative errno if refused.
 * @s2_make_pte:    Release-ordered store of @new finalizing a locked stage-2
 *                  @ptep; returns 0 on success or a negative errno if refused.
 * @s2_bbm_set_pte: Combined break-before-make replacement of stage-2 @ptep
 *                  from @old to @new (with TLB invalidation on @mmu/@addr
 *                  unless @skip_bbm_tlbi is set); returns 0 on success,
 *                  -EAGAIN on mismatch, or another negative errno if refused.
 *                  If a valid @old was broken and could not be restored after
 *                  @new failed, clears @ptep to 0 and sets *@old_evicted.
 * @load_stage2:    Install stage-2 translation context (@vtcr, @vttbr).
 *                  Returns 0 on success or a negative errno if refused.
 * @enter_guest:    Enter guest EL2 control state (@hcr, and @hcrx when
 *                  @set_hcrx is true). KVM installs HCR_E2H=1, HCR_EL2_TGE=0,
 *                  HCR_VM=1, and HCR_TIDCP=1 for all guest modes (non-nested,
 *                  nested vEL2 with or without E2H, and nested L2 EL1); note
 *                  that HCR_TACR is cleared when ACTLR virtualization is
 *                  available, and nested L2 may set HCR_DC (with HCR_VM=1)
 *                  from L1's virtual HCR_EL2. HCRX_EL2 only affects EL1/EL0
 *                  and excludes TMEA, PTTWI, and EnIDCP128 for nested guests.
 *                  VBAR_EL1 (host VBAR_EL2) and VNCR_EL2 are written directly
 *                  by EL2. Returns 0 on success or a negative errno if
 *                  refused (in which case KVM must not enter the guest).
 * @leave_guest:    Restore host EL2 control state (@hcr, and @hcrx when
 *                  @set_hcrx is true). KVM passes @hcr == HCR_HOST_VHE_FLAGS
 *                  (E2H=1, TGE=1, VM=0, TIDCP=0) and the boot host HCRX_EL2.
 *                  Returns 0 on success or a negative errno if refused.
 * @tlb_exec:       Temporarily install the target stage-2 context and clear
 *                  HCR_EL2.TGE (noting that KVM's in-kernel sequence clears
 *                  TGE from HCR_HOST_VHE_FLAGS with VM=0 and TIDCP=0 since
 *                  no guest executes during TLBI), execute the TLB/IC
 *                  maintenance described by @req, and restore
 *                  HCR_HOST_VHE_FLAGS (and previous stage-2 context if
 *                  requested), all in one call. Returns 0 on success or a
 *                  negative errno if refused.
 * @write_por_el0:  Program POR_EL0 to @val when FEAT_S1POE is present.
 *                  Whether EL2 writes to POR_EL0 are blocked by a given
 *                  platform monitor is currently unknown on hardware without
 *                  FEAT_S1POE. Returns 0 on success or a negative errno.
 * @write_vbar:     Program VBAR_EL1 (host VBAR_EL2 under VHE) to @vbar when
 *                  switching between host exception vectors and KVM's VHE
 *                  guest-exit vectors. Returns 0 on success or a negative
 *                  errno if refused.
 * @at_exec:        Temporarily install the guest context in @req, execute the
 *                  requested AT instruction, restore host state, and store
 *                  PAR_EL1 (or SYS_PAR_EL1_F on translation failure) into
 *                  @par_out. Returns 0 when the AT instruction executed (even
 *                  if PAR_EL1.F is set), or a negative errno if the backend
 *                  refused the operation. Note that __kvm_at_s1e01_fast passes
 *                  vcpu->arch.hcr_el2 (E2H=1, TGE=0, VM=1, TIDCP=1), while
 *                  __kvm_at_s1e2 derives @hcr from HCR_HOST_VHE_FLAGS (E2H=1,
 *                  TGE=0, VM=1, TIDCP=0, plus NV|NV1 when !E2H in guest EL2);
 *                  no guest instructions run during @at_exec.
 * @manages_vbar:   True when @enter_guest and @leave_guest atomically swap
 *                  host and guest VBAR_EL1 inside the backend, so separate
 *                  kvm_hyp_mon_write_vbar() calls on the world-switch path
 *                  become a static-key no-op.
 *
 * Any callback left NULL falls back to the built-in in-kernel operation.
 */
struct kvm_hyp_mon_ops {
	bool manages_vbar;

	int (*s2_alloc_root)(phys_addr_t phys, size_t size,
			     s8 start_level, u64 vtcr);
	void (*s2_free_root)(phys_addr_t phys, size_t size, s8 start_level);
	int (*s2_alloc_table)(phys_addr_t phys, s8 level);
	void (*s2_free_table)(phys_addr_t phys, s8 level);

	void (*s2_clear_pte)(kvm_pte_t *ptep, s8 level);
	int (*s2_set_pte)(kvm_pte_t *ptep, kvm_pte_t new, s8 level);
	int (*s2_cmpxchg_pte)(kvm_pte_t *ptep, kvm_pte_t old,
			      kvm_pte_t new, s8 level);
	int (*s2_make_pte)(kvm_pte_t *ptep, kvm_pte_t new, s8 level);
	int (*s2_bbm_set_pte)(kvm_pte_t *ptep, kvm_pte_t old, kvm_pte_t new,
			      s8 level, bool shared, struct kvm_s2_mmu *mmu,
			      u64 addr, bool skip_bbm_tlbi, bool *old_evicted);

	int (*load_stage2)(u64 vtcr, u64 vttbr);
	int (*enter_guest)(u64 hcr, u64 hcrx, bool set_hcrx);
	int (*leave_guest)(u64 hcr, u64 hcrx, bool set_hcrx);
	int (*tlb_exec)(const struct kvm_hyp_tlb_req *req);
	int (*write_por_el0)(u64 val);
	int (*write_vbar)(u64 vbar);
	int (*at_exec)(const struct kvm_hyp_at_req *req, u64 *par_out);
};

static inline int kvm_hyp_tlbi_s1e2_op(u64 va, u64 sys_encoding)
{
	int ret = 0;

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
		__tlbi(vmalle1is);
		break;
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
		__tlbi(vae1is, va);
		break;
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
		__tlbi(vale1is, va);
		break;
	case OP_TLBI_ASIDE1:
	case OP_TLBI_ASIDE1IS:
	case OP_TLBI_ASIDE1OS:
	case OP_TLBI_ASIDE1NXS:
	case OP_TLBI_ASIDE1ISNXS:
	case OP_TLBI_ASIDE1OSNXS:
		__tlbi(aside1is, va);
		break;
	case OP_TLBI_VAAE1:
	case OP_TLBI_VAAE1IS:
	case OP_TLBI_VAAE1OS:
	case OP_TLBI_VAAE1NXS:
	case OP_TLBI_VAAE1ISNXS:
	case OP_TLBI_VAAE1OSNXS:
		__tlbi(vaae1is, va);
		break;
	case OP_TLBI_VAALE1:
	case OP_TLBI_VAALE1IS:
	case OP_TLBI_VAALE1OS:
	case OP_TLBI_VAALE1NXS:
	case OP_TLBI_VAALE1ISNXS:
	case OP_TLBI_VAALE1OSNXS:
		__tlbi(vaale1is, va);
		break;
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
		__tlbi(rvae1is, va);
		break;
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
		__tlbi(rvale1is, va);
		break;
	case OP_TLBI_RVAAE1:
	case OP_TLBI_RVAAE1IS:
	case OP_TLBI_RVAAE1OS:
	case OP_TLBI_RVAAE1NXS:
	case OP_TLBI_RVAAE1ISNXS:
	case OP_TLBI_RVAAE1OSNXS:
		__tlbi(rvaae1is, va);
		break;
	case OP_TLBI_RVAALE1:
	case OP_TLBI_RVAALE1IS:
	case OP_TLBI_RVAALE1OS:
	case OP_TLBI_RVAALE1NXS:
	case OP_TLBI_RVAALE1ISNXS:
	case OP_TLBI_RVAALE1OSNXS:
		__tlbi(rvaale1is, va);
		break;
	default:
		ret = -EINVAL;
	}
	__tlbi_sync_s1ish_hyp();
	isb();

	return ret;
}

#if defined(CONFIG_KVM_ARM_HYP_MEDIATION) && !defined(__KVM_NVHE_HYPERVISOR__)

DECLARE_STATIC_KEY_FALSE(kvm_hyp_mon_enabled);
DECLARE_STATIC_KEY_FALSE(kvm_hyp_mon_manages_vbar);

/**
 * kvm_hyp_mon_register() - Register a platform VHE EL2 mediation backend
 * @ops: Backend operation table (must remain valid for kernel lifetime).
 *
 * Must be called at most once during boot initialization. Enables mediation
 * via the kvm_hyp_mon_enabled static key on success.
 *
 * Return: 0 on success, -EINVAL if @ops is NULL, -EBUSY if already registered.
 */
int kvm_hyp_mon_register(const struct kvm_hyp_mon_ops *ops);

static __always_inline bool kvm_hyp_mon_is_enabled(void)
{
	return static_branch_unlikely(&kvm_hyp_mon_enabled);
}

int __kvm_hyp_mon_s2_alloc_root(phys_addr_t phys, size_t size,
				s8 start_level, u64 vtcr);
void __kvm_hyp_mon_s2_free_root(phys_addr_t phys, size_t size, s8 start_level);
int __kvm_hyp_mon_s2_alloc_table(phys_addr_t phys, s8 level);
void __kvm_hyp_mon_s2_free_table(phys_addr_t phys, s8 level);

void __kvm_hyp_mon_s2_clear_pte(kvm_pte_t *ptep, s8 level);
int __kvm_hyp_mon_s2_set_pte(kvm_pte_t *ptep, kvm_pte_t new, s8 level);
int __kvm_hyp_mon_s2_cmpxchg_pte(kvm_pte_t *ptep, kvm_pte_t old,
				 kvm_pte_t new, s8 level);
int __kvm_hyp_mon_s2_make_pte(kvm_pte_t *ptep, kvm_pte_t new, s8 level);
int __kvm_hyp_mon_s2_bbm_set_pte(kvm_pte_t *ptep, kvm_pte_t old, kvm_pte_t new,
				 s8 level, bool shared, struct kvm_s2_mmu *mmu,
				 u64 addr, bool skip_bbm_tlbi,
				 bool *old_evicted);

static __always_inline int kvm_hyp_mon_s2_alloc_root(phys_addr_t phys,
						     size_t size,
						     s8 start_level, u64 vtcr)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_s2_alloc_root(phys, size,
						   start_level, vtcr);
	return 0;
}

static __always_inline void kvm_hyp_mon_s2_free_root(phys_addr_t phys,
						     size_t size,
						     s8 start_level)
{
	if (kvm_hyp_mon_is_enabled())
		__kvm_hyp_mon_s2_free_root(phys, size, start_level);
}

static __always_inline int kvm_hyp_mon_s2_alloc_table(phys_addr_t phys,
						      s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_s2_alloc_table(phys, level);
	return 0;
}

static __always_inline void kvm_hyp_mon_s2_free_table(phys_addr_t phys,
						      s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		__kvm_hyp_mon_s2_free_table(phys, level);
}

static __always_inline void kvm_hyp_mon_s2_clear_pte(kvm_pte_t *ptep, s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		__kvm_hyp_mon_s2_clear_pte(ptep, level);
	else
		WRITE_ONCE(*ptep, 0);
}

static __always_inline int kvm_hyp_mon_s2_set_pte(kvm_pte_t *ptep,
						  kvm_pte_t new, s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_s2_set_pte(ptep, new, level);

	WRITE_ONCE(*ptep, new);
	return 0;
}

static __always_inline int kvm_hyp_mon_s2_cmpxchg_pte(kvm_pte_t *ptep,
						      kvm_pte_t old,
						      kvm_pte_t new, s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_s2_cmpxchg_pte(ptep, old, new, level);
	return cmpxchg(ptep, old, new) == old ? 0 : -EAGAIN;
}

static __always_inline int kvm_hyp_mon_s2_make_pte(kvm_pte_t *ptep,
						   kvm_pte_t new, s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_s2_make_pte(ptep, new, level);

	/* Order table writes and refcounts before publishing the PTE */
	smp_store_release(ptep, new);
	return 0;
}

int __kvm_hyp_mon_load_stage2(u64 vtcr, u64 vttbr);
int __kvm_hyp_mon_enter_guest(u64 hcr, u64 hcrx, bool set_hcrx);
int __kvm_hyp_mon_leave_guest(u64 hcr, u64 hcrx, bool set_hcrx);
int __kvm_hyp_mon_write_por_el0(u64 val);
int __kvm_hyp_mon_write_vbar(u64 vbar);
void kvm_hyp_direct_write_vbar(u64 vbar);

static __always_inline int kvm_hyp_mon_load_stage2(u64 vtcr, u64 vttbr)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_load_stage2(vtcr, vttbr);

	write_sysreg(vtcr, vtcr_el2);
	write_sysreg(vttbr, vttbr_el2);

	/*
	 * ARM errata 1165522 and 1530923 require the actual execution of the
	 * above before we can switch to the EL1/EL0 translation regime used by
	 * the guest.
	 */
	asm(ALTERNATIVE("nop", "isb", ARM64_WORKAROUND_SPECULATIVE_AT));
	return 0;
}

static __always_inline int kvm_hyp_mon_enter_guest(u64 hcr, u64 hcrx,
						   bool set_hcrx)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_enter_guest(hcr, hcrx, set_hcrx);

	write_sysreg_hcr(hcr);
	if (set_hcrx)
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
	return 0;
}

static __always_inline int kvm_hyp_mon_leave_guest(u64 hcr, u64 hcrx,
						   bool set_hcrx)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_leave_guest(hcr, hcrx, set_hcrx);

	if (set_hcrx)
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
	write_sysreg_hcr(hcr);
	return 0;
}

static __always_inline int kvm_hyp_mon_write_por_el0(u64 val)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_write_por_el0(val);

	write_sysreg_s(val, SYS_POR_EL0);
	return 0;
}

static __always_inline int kvm_hyp_mon_write_vbar(u64 vbar)
{
	if (static_branch_unlikely(&kvm_hyp_mon_manages_vbar))
		return 0;
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_write_vbar(vbar);

	kvm_hyp_direct_write_vbar(vbar);
	return 0;
}

int kvm_hyp_mon_tlb_exec(const struct kvm_hyp_tlb_req *req);
int kvm_hyp_mon_at_exec(const struct kvm_hyp_at_req *req, u64 *par_out);
void kvm_hyp_mon_fail_vm(struct kvm *kvm);

#else /* !CONFIG_KVM_ARM_HYP_MEDIATION || __KVM_NVHE_HYPERVISOR__ */

static inline int kvm_hyp_mon_register(const struct kvm_hyp_mon_ops *ops)
{
	return -EOPNOTSUPP;
}

static __always_inline bool kvm_hyp_mon_is_enabled(void)
{
	return false;
}

static __always_inline int kvm_hyp_mon_s2_alloc_root(phys_addr_t phys,
						     size_t size,
						     s8 start_level, u64 vtcr)
{
	return 0;
}

static __always_inline void kvm_hyp_mon_s2_free_root(phys_addr_t phys,
						     size_t size,
						     s8 start_level)
{
}

static __always_inline int kvm_hyp_mon_s2_alloc_table(phys_addr_t phys,
						      s8 level)
{
	return 0;
}

static __always_inline void kvm_hyp_mon_s2_free_table(phys_addr_t phys,
						      s8 level)
{
}

static __always_inline void kvm_hyp_mon_s2_clear_pte(kvm_pte_t *ptep, s8 level)
{
	WRITE_ONCE(*ptep, 0);
}

static __always_inline int kvm_hyp_mon_s2_set_pte(kvm_pte_t *ptep,
						  kvm_pte_t new, s8 level)
{
	WRITE_ONCE(*ptep, new);
	return 0;
}

static __always_inline int kvm_hyp_mon_s2_cmpxchg_pte(kvm_pte_t *ptep,
						      kvm_pte_t old,
						      kvm_pte_t new, s8 level)
{
	return cmpxchg(ptep, old, new) == old ? 0 : -EAGAIN;
}

static __always_inline int kvm_hyp_mon_s2_make_pte(kvm_pte_t *ptep,
						   kvm_pte_t new, s8 level)
{
	/* Order table writes and refcounts before publishing the PTE */
	smp_store_release(ptep, new);
	return 0;
}

static __always_inline int
__kvm_hyp_mon_s2_bbm_set_pte(kvm_pte_t *ptep, kvm_pte_t old, kvm_pte_t new,
			     s8 level, bool shared, struct kvm_s2_mmu *mmu,
			     u64 addr, bool skip_bbm_tlbi, bool *old_evicted)
{
	return -EAGAIN;
}

static __always_inline int kvm_hyp_mon_load_stage2(u64 vtcr, u64 vttbr)
{
	write_sysreg(vtcr, vtcr_el2);
	write_sysreg(vttbr, vttbr_el2);

	/*
	 * ARM errata 1165522 and 1530923 require the actual execution of the
	 * above before we can switch to the EL1/EL0 translation regime used by
	 * the guest.
	 */
	asm(ALTERNATIVE("nop", "isb", ARM64_WORKAROUND_SPECULATIVE_AT));
	return 0;
}

static __always_inline int kvm_hyp_mon_enter_guest(u64 hcr, u64 hcrx,
						   bool set_hcrx)
{
	write_sysreg_hcr(hcr);
	if (set_hcrx)
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
	return 0;
}

static __always_inline int kvm_hyp_mon_leave_guest(u64 hcr, u64 hcrx,
						   bool set_hcrx)
{
	if (set_hcrx)
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
	write_sysreg_hcr(hcr);
	return 0;
}

static __always_inline int kvm_hyp_mon_tlb_exec(const struct kvm_hyp_tlb_req *req)
{
	int ret = 0;
	u64 val;

	kvm_hyp_mon_load_stage2(req->vtcr, req->vttbr);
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
		kvm_hyp_mon_load_stage2(req->restore_vtcr, req->restore_vttbr);

	return ret;
}

static __always_inline int kvm_hyp_mon_write_por_el0(u64 val)
{
	write_sysreg_s(val, SYS_POR_EL0);
	return 0;
}

static __always_inline int kvm_hyp_mon_write_vbar(u64 vbar)
{
	write_sysreg(vbar, vbar_el1);
	return 0;
}

static __always_inline bool __kvm_hyp_at_s1e1p(u32 op, u64 vaddr,
					       u64 pstate_pan)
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

static __always_inline int kvm_hyp_mon_at_exec(const struct kvm_hyp_at_req *req,
					       u64 *par_out)
{
	u64 saved_vttbr = 0, saved_vtcr = 0, saved_por_el0 = 0;
	u64 par = SYS_PAR_EL1_F;
	bool fail;

	if (req->switch_s2) {
		saved_vttbr = read_sysreg(vttbr_el2);
		saved_vtcr = read_sysreg(vtcr_el2);
		kvm_hyp_mon_load_stage2(req->vtcr, req->vttbr);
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
		fail = __kvm_hyp_at_s1e1p(req->op, req->vaddr, req->pstate_pan);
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

static __always_inline void kvm_hyp_mon_fail_vm(struct kvm *kvm)
{
}

#endif /* CONFIG_KVM_ARM_HYP_MEDIATION && !__KVM_NVHE_HYPERVISOR__ */

#endif /* __ARM64_KVM_HYP_MON_H__ */
