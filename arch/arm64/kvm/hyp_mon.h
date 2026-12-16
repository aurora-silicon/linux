/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Internal helpers for VHE EL2 mediation and optional debugfs counters.
 */

#ifndef __ARM64_KVM_HYP_MON_INTERNAL_H__
#define __ARM64_KVM_HYP_MON_INTERNAL_H__

#include <linux/percpu.h>
#include <linux/types.h>

enum kvm_hyp_mon_hook {
	KVM_HYP_MON_S2_ALLOC_ROOT,
	KVM_HYP_MON_S2_FREE_ROOT,
	KVM_HYP_MON_S2_ALLOC_TABLE,
	KVM_HYP_MON_S2_FREE_TABLE,
	KVM_HYP_MON_S2_CLEAR_PTE,
	KVM_HYP_MON_S2_SET_PTE,
	KVM_HYP_MON_S2_CMPXCHG_PTE,
	KVM_HYP_MON_S2_MAKE_PTE,
	KVM_HYP_MON_S2_BBM_SET_PTE,
	KVM_HYP_MON_LOAD_STAGE2,
	KVM_HYP_MON_ENTER_GUEST,
	KVM_HYP_MON_LEAVE_GUEST,
	KVM_HYP_MON_TLB_EXEC,
	KVM_HYP_MON_WRITE_POR_EL0,
	KVM_HYP_MON_WRITE_VBAR,
	KVM_HYP_MON_AT_EXEC,
	KVM_HYP_MON_NR_HOOKS,
};

bool kvm_hyp_mon_is_registered(void);

#ifdef CONFIG_KVM_ARM_HYP_MEDIATION_DEBUG
DECLARE_PER_CPU(u64[KVM_HYP_MON_NR_HOOKS], kvm_hyp_mon_counts);

static __always_inline void kvm_hyp_mon_count(enum kvm_hyp_mon_hook hook)
{
	this_cpu_inc(kvm_hyp_mon_counts[hook]);
}
#else
static __always_inline void kvm_hyp_mon_count(enum kvm_hyp_mon_hook hook)
{
}
#endif

#endif /* __ARM64_KVM_HYP_MON_INTERNAL_H__ */
