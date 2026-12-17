// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cache.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/prctl.h>
#include <linux/preempt.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <linux/uaccess.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/apple_sprr.h>
#include <asm/cpufeature.h>
#include <asm/processor.h>
#include <asm/sections.h>
#include <asm/sysreg.h>
#include <asm/virt.h>
#include <asm/vmsa_ops.h>

bool apple_sprr_active __ro_after_init;
EXPORT_SYMBOL_GPL(apple_sprr_active);
bool apple_sprr_fast_jit __ro_after_init;

static bool apple_sprr_fast_jit_available(void)
{
	return apple_sprr_fast_jit && cpus_have_final_cap(ARM64_HAS_TIDCP1);
}

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON
static noinline void __unmediated_text apple_sprr_direct_write_user(u64 perm)
{
	write_sysreg_s(perm, SYS_APPLE_SPRR_USER);
	isb();
}
#else
static inline void apple_sprr_direct_write_user(u64 perm)
{
	write_sysreg_s(perm, SYS_APPLE_SPRR_USER);
	isb();
}
#endif

static inline void apple_sprr_write_user(u64 perm)
{
	if (apple_gl2_ptmon_active()) {
		apple_gl2_ptmon_set_user_perm(perm);
		return;
	}
	apple_sprr_direct_write_user(perm);
}

static inline void apple_sprr_set_tidcp(bool trap_el0_impdef)
{
	if (!cpus_have_final_cap(ARM64_HAS_TIDCP1))
		return;

	if (trap_el0_impdef)
		vmsa_sctlr_clear_set(0, SCTLR_EL1_TIDCP);
	else
		vmsa_sctlr_clear_set(SCTLR_EL1_TIDCP, 0);
}

void apple_sprr_check_cpu(bool boot)
{
	bool active = false;
	bool fast_jit = false;

	if (is_kernel_in_hyp_mode() &&
	    read_cpuid_implementor() == ARM_CPU_IMP_APPLE &&
	    (read_cpuid(AIDR_EL1) & BIT(APPLE_AIDR_GXF_SHIFT)) &&
	    !(read_sysreg_s(SYS_ID_AA64MMFR3_EL1) & ID_AA64MMFR3_EL1_S1PIE_MASK)) {
		u64 config = read_sysreg_s(SYS_APPLE_SPRR_CONFIG);
		bool has_tidcp1 = !!(read_cpuid(ID_AA64MMFR1_EL1) &
				     ID_AA64MMFR1_EL1_TIDCP1_MASK);

		if ((config & APPLE_SPRR_EN) != APPLE_SPRR_EN ||
		    read_sysreg_s(SYS_APPLE_SPRR_USER) != APPLE_SPRR_USER ||
		    read_sysreg_s(SYS_APPLE_SPRR_KERNEL) != APPLE_SPRR_KERNEL ||
		    (has_tidcp1 &&
		     read_sysreg_s(SYS_APPLE_SPRR_UMASK0) != APPLE_SPRR_JIT_UMASK))
			panic("SPRR: CPU%u unexpected host permissions (config %#llx)",
			      smp_processor_id(), config);
		active = true;
		fast_jit = has_tidcp1;
	}

	if (boot) {
		apple_sprr_active = active;
		apple_sprr_fast_jit = fast_jit;
	} else if (active != apple_sprr_active ||
		   fast_jit != apple_sprr_fast_jit) {
		panic("SPRR: CPU%u disagrees with boot CPU", smp_processor_id());
	}

	if (active)
		pr_info("SPRR: CPU%u verified VHE host permissions%s\n",
			smp_processor_id(),
			fast_jit ? " (fast JIT)" : "");
}

void apple_sprr_thread_switch(struct task_struct *next)
{
	bool prev_jit, next_jit;
	u64 cur, target;

	if (!apple_sprr_fast_jit)
		return;

	prev_jit = current->thread.apple_sprr_jit;
	next_jit = next->thread.apple_sprr_jit;
	if (!prev_jit && !next_jit)
		return;

	if (prev_jit) {
		cur = read_sysreg_s(SYS_APPLE_SPRR_USER);
		current->thread.apple_sprr_user = apple_sprr_sanitize_user(cur);
	} else {
		cur = APPLE_SPRR_USER_RW;
	}

	target = next_jit ? next->thread.apple_sprr_user : APPLE_SPRR_USER_RW;
	if (cur != target)
		apple_sprr_write_user(target);
	if (prev_jit != next_jit)
		apple_sprr_set_tidcp(!next_jit);
}

void apple_sprr_flush_thread(void)
{
	if (!apple_sprr_fast_jit)
		return;

	preempt_disable();
	if (current->thread.apple_sprr_jit) {
		current->thread.apple_sprr_jit = false;
		current->thread.apple_sprr_user = APPLE_SPRR_USER_RW;
		apple_sprr_write_user(APPLE_SPRR_USER_RW);
		apple_sprr_set_tidcp(true);
	}
	preempt_enable();
}

void apple_sprr_copy_thread(struct task_struct *p, bool kthread)
{
	if (kthread || !apple_sprr_fast_jit || !current->thread.apple_sprr_jit) {
		p->thread.apple_sprr_jit = false;
		p->thread.apple_sprr_user = APPLE_SPRR_USER_RW;
		return;
	}

	preempt_disable();
	p->thread.apple_sprr_jit = current->thread.apple_sprr_jit;
	p->thread.apple_sprr_user =
		apple_sprr_sanitize_user(read_sysreg_s(SYS_APPLE_SPRR_USER));
	preempt_enable();
}

int apple_sprr_jit_get(void)
{
	u64 cur;

	if (!apple_sprr_active)
		return -EINVAL;
	if (!apple_sprr_fast_jit_available())
		return -EOPNOTSUPP;
	if (!current->thread.apple_sprr_jit)
		return PR_AURORA_JIT_PROTECT_OFF;

	preempt_disable();
	cur = read_sysreg_s(SYS_APPLE_SPRR_USER);
	preempt_enable();

	return apple_sprr_user_jit_writable(cur) ?
		PR_AURORA_JIT_PROTECT_WRITE : PR_AURORA_JIT_PROTECT_EXEC;
}

int apple_sprr_jit_set(unsigned long val)
{
	u64 perm;
	bool jit;

	if (!apple_sprr_active)
		return -EINVAL;
	if (!apple_sprr_fast_jit_available())
		return -EOPNOTSUPP;

	switch (val) {
	case PR_AURORA_JIT_PROTECT_OFF:
		jit = false;
		perm = APPLE_SPRR_USER_RW;
		break;
	case PR_AURORA_JIT_PROTECT_EXEC:
		jit = true;
		perm = APPLE_SPRR_USER_RX;
		break;
	case PR_AURORA_JIT_PROTECT_WRITE:
		jit = true;
		perm = APPLE_SPRR_USER_RW;
		break;
	default:
		return -EINVAL;
	}

	preempt_disable();
	current->thread.apple_sprr_jit = jit;
	current->thread.apple_sprr_user = perm;
	apple_sprr_write_user(perm);
	apple_sprr_set_tidcp(!jit);
	preempt_enable();

	return 0;
}

int apple_sprr_jit_get_vals(unsigned long arg)
{
	struct prctl_aurora_jit_sprr_vals vals = {
		.write_perm = APPLE_SPRR_USER_RW,
		.exec_perm = APPLE_SPRR_USER_RX,
	};

	if (!apple_sprr_active)
		return -EINVAL;
	if (!apple_sprr_fast_jit_available())
		return -EOPNOTSUPP;

	if (copy_to_user((void __user *)arg, &vals, sizeof(vals)))
		return -EFAULT;

	return 0;
}
