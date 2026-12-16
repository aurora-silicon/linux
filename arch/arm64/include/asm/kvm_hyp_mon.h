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
#include <asm/kvm_pgtable.h>
#include <asm/sysreg.h>

struct kvm_s2_mmu;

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
 * @s2_set_pte:     Exclusive (non-shared) store of @new to stage-2 @ptep.
 * @s2_cmpxchg_pte: Atomic compare-and-exchange of stage-2 @ptep from @old to
 *                  @new; returns true iff the exchange succeeded.
 * @s2_make_pte:    Release-ordered store of @new finalizing a locked stage-2
 *                  @ptep.
 * @s2_bbm_set_pte: Combined break-before-make replacement of stage-2 @ptep
 *                  from @old to @new (with TLB invalidation on @mmu/@addr
 *                  unless @skip_bbm_tlbi is set); returns true on success.
 * @load_stage2:    Install stage-2 translation context (@vtcr, @vttbr).
 * @enter_guest:    Enter guest EL2 control state (@hcr, and @hcrx when
 *                  @set_hcrx is true). KVM installs HCR_E2H=1, HCR_TGE=0,
 *                  HCR_VM=1, and HCR_TIDCP=1 for all guest modes (non-nested,
 *                  nested vEL2 with or without E2H, and nested L2 EL1); note
 *                  that HCR_TACR is cleared when ACTLR virtualization is
 *                  available, and nested L2 may set HCR_DC (with HCR_VM=1)
 *                  from L1's virtual HCR_EL2. HCRX_EL2 only affects EL1/EL0
 *                  and excludes TMEA, PTTWI, and EnIDCP128 for nested guests.
 *                  VBAR_EL1 (host VBAR_EL2) and VNCR_EL2 are written directly
 *                  by EL2.
 * @leave_guest:    Restore host EL2 control state (@hcr, and @hcrx when
 *                  @set_hcrx is true). KVM passes @hcr == HCR_HOST_VHE_FLAGS
 *                  (E2H=1, TGE=1, VM=0, TIDCP=0) and the boot host HCRX_EL2.
 * @write_por_el0:  Program POR_EL0 to @val when FEAT_S1POE is present.
 *                  Whether EL2 writes to POR_EL0 are blocked by a given
 *                  platform monitor is currently unknown on hardware without
 *                  FEAT_S1POE.
 *
 * Any callback left NULL falls back to the built-in in-kernel operation.
 */
struct kvm_hyp_mon_ops {
	int (*s2_alloc_root)(phys_addr_t phys, size_t size,
			     s8 start_level, u64 vtcr);
	void (*s2_free_root)(phys_addr_t phys, size_t size, s8 start_level);
	int (*s2_alloc_table)(phys_addr_t phys, s8 level);
	void (*s2_free_table)(phys_addr_t phys, s8 level);

	void (*s2_clear_pte)(kvm_pte_t *ptep, s8 level);
	void (*s2_set_pte)(kvm_pte_t *ptep, kvm_pte_t new, s8 level);
	bool (*s2_cmpxchg_pte)(kvm_pte_t *ptep, kvm_pte_t old,
			       kvm_pte_t new, s8 level);
	void (*s2_make_pte)(kvm_pte_t *ptep, kvm_pte_t new, s8 level);
	bool (*s2_bbm_set_pte)(kvm_pte_t *ptep, kvm_pte_t old, kvm_pte_t new,
			       s8 level, bool shared, struct kvm_s2_mmu *mmu,
			       u64 addr, bool skip_bbm_tlbi);

	void (*load_stage2)(u64 vtcr, u64 vttbr);
	void (*enter_guest)(u64 hcr, u64 hcrx, bool set_hcrx);
	void (*leave_guest)(u64 hcr, u64 hcrx, bool set_hcrx);
	void (*write_por_el0)(u64 val);
};

#if defined(CONFIG_KVM_ARM_HYP_MEDIATION) && !defined(__KVM_NVHE_HYPERVISOR__)

DECLARE_STATIC_KEY_FALSE(kvm_hyp_mon_enabled);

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
void __kvm_hyp_mon_s2_set_pte(kvm_pte_t *ptep, kvm_pte_t new, s8 level);
bool __kvm_hyp_mon_s2_cmpxchg_pte(kvm_pte_t *ptep, kvm_pte_t old,
				  kvm_pte_t new, s8 level);
void __kvm_hyp_mon_s2_make_pte(kvm_pte_t *ptep, kvm_pte_t new, s8 level);
bool __kvm_hyp_mon_s2_bbm_set_pte(kvm_pte_t *ptep, kvm_pte_t old, kvm_pte_t new,
				  s8 level, bool shared, struct kvm_s2_mmu *mmu,
				  u64 addr, bool skip_bbm_tlbi);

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

static __always_inline void kvm_hyp_mon_s2_set_pte(kvm_pte_t *ptep,
						   kvm_pte_t new, s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		__kvm_hyp_mon_s2_set_pte(ptep, new, level);
	else
		WRITE_ONCE(*ptep, new);
}

static __always_inline bool kvm_hyp_mon_s2_cmpxchg_pte(kvm_pte_t *ptep,
						       kvm_pte_t old,
						       kvm_pte_t new, s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		return __kvm_hyp_mon_s2_cmpxchg_pte(ptep, old, new, level);
	return cmpxchg(ptep, old, new) == old;
}

static __always_inline void kvm_hyp_mon_s2_make_pte(kvm_pte_t *ptep,
						    kvm_pte_t new, s8 level)
{
	if (kvm_hyp_mon_is_enabled())
		__kvm_hyp_mon_s2_make_pte(ptep, new, level);
	else
		/* Order table writes and refcounts before publishing the PTE */
		smp_store_release(ptep, new);
}

/*
 * Host-affecting EL2 control register writes are always routed out-of-line
 * when CONFIG_KVM_ARM_HYP_MEDIATION is enabled so that no KVM caller contains
 * an msr instruction targeting HCR, HCRX, VTTBR, VTCR, or POR_EL0.
 */
void kvm_hyp_mon_load_stage2(u64 vtcr, u64 vttbr);
void kvm_hyp_mon_enter_guest(u64 hcr, u64 hcrx, bool set_hcrx);
void kvm_hyp_mon_leave_guest(u64 hcr, u64 hcrx, bool set_hcrx);
void kvm_hyp_mon_write_por_el0(u64 val);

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

static __always_inline void kvm_hyp_mon_s2_set_pte(kvm_pte_t *ptep,
						   kvm_pte_t new, s8 level)
{
	WRITE_ONCE(*ptep, new);
}

static __always_inline bool kvm_hyp_mon_s2_cmpxchg_pte(kvm_pte_t *ptep,
						       kvm_pte_t old,
						       kvm_pte_t new, s8 level)
{
	return cmpxchg(ptep, old, new) == old;
}

static __always_inline void kvm_hyp_mon_s2_make_pte(kvm_pte_t *ptep,
						    kvm_pte_t new, s8 level)
{
	/* Order table writes and refcounts before publishing the PTE */
	smp_store_release(ptep, new);
}

static __always_inline bool
__kvm_hyp_mon_s2_bbm_set_pte(kvm_pte_t *ptep, kvm_pte_t old, kvm_pte_t new,
			     s8 level, bool shared, struct kvm_s2_mmu *mmu,
			     u64 addr, bool skip_bbm_tlbi)
{
	return false;
}

static __always_inline void kvm_hyp_mon_load_stage2(u64 vtcr, u64 vttbr)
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

static __always_inline void kvm_hyp_mon_enter_guest(u64 hcr, u64 hcrx,
						    bool set_hcrx)
{
	write_sysreg_hcr(hcr);
	if (set_hcrx)
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
}

static __always_inline void kvm_hyp_mon_leave_guest(u64 hcr, u64 hcrx,
						    bool set_hcrx)
{
	if (set_hcrx)
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
	write_sysreg_hcr(hcr);
}

static __always_inline void kvm_hyp_mon_write_por_el0(u64 val)
{
	write_sysreg_s(val, SYS_POR_EL0);
}

#endif /* CONFIG_KVM_ARM_HYP_MEDIATION && !__KVM_NVHE_HYPERVISOR__ */

#endif /* __ARM64_KVM_HYP_MON_H__ */
