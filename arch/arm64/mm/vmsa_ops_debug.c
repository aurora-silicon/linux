// SPDX-License-Identifier: GPL-2.0-only
#include <linux/build_bug.h>
#include <linux/cpumask.h>
#include <linux/debugfs.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/processor.h>
#include <linux/seq_file.h>

#include <asm/sysreg.h>
#include <asm/vmsa_ops.h>

struct vmsa_ops_debug_stats {
	u64 entry_sctlr_set_enia;
	u64 exit_sctlr_clear_enia;
	u64 switch_user_root;
	u64 switch_user_root_tcr;
	u64 set_reserved_ttbr0;
	u64 install_ttbr0;
	u64 sctlr_clear_set;
	u64 sctlr_clear_set_user;
	u64 sctlr_clear_set_tidcp;
	u64 sctlr_clear_set_other;
	u64 tcr_clear_set;
	u64 tcr2_clear_set;
	u64 mair_clear_set;
};

static_assert(offsetof(struct vmsa_ops_debug_stats, entry_sctlr_set_enia) == 0);
static_assert(offsetof(struct vmsa_ops_debug_stats, exit_sctlr_clear_enia) == 8);

DEFINE_PER_CPU(struct vmsa_ops_debug_stats, vmsa_ops_debug_stats);

asmlinkage void vmsa_ops_debug_entry_set_enia(void);
asmlinkage void vmsa_ops_debug_exit_clear_enia(void);

static bool vmsa_ops_debug_boot_enable __initdata;
static bool vmsa_ops_debug_no_user_cnp;
static const struct arm64_vmsa_ops *vmsa_ops_debug_active;
static DEFINE_MUTEX(vmsa_ops_debug_lock);

static int __init vmsa_ops_debug_setup(char *str)
{
	return kstrtobool(str, &vmsa_ops_debug_boot_enable);
}
early_param("arm64_vmsa_ops_debug", vmsa_ops_debug_setup);

static int __init vmsa_ops_debug_no_user_cnp_setup(char *str)
{
	return kstrtobool(str, &vmsa_ops_debug_no_user_cnp);
}
early_param("arm64_vmsa_ops_debug_no_user_cnp",
	    vmsa_ops_debug_no_user_cnp_setup);

static void debug_switch_user_root(phys_addr_t pgd_phys, unsigned long asid,
				   bool cnp)
{
	raw_cpu_inc(vmsa_ops_debug_stats.switch_user_root);
	arm64_vmsa_direct_switch_user_root(pgd_phys, asid, cnp);
}

static void debug_switch_user_root_tcr(phys_addr_t pgd_phys, unsigned long asid,
				       bool cnp, u64 tcr_clear, u64 tcr_set)
{
	raw_cpu_inc(vmsa_ops_debug_stats.switch_user_root_tcr);
	arm64_vmsa_direct_switch_user_root_tcr(pgd_phys, asid, cnp,
					       tcr_clear, tcr_set);
}

static void debug_set_reserved_ttbr0_nosync(void)
{
	raw_cpu_inc(vmsa_ops_debug_stats.set_reserved_ttbr0);
	arm64_vmsa_direct_set_reserved_ttbr0_nosync();
}

static void debug_install_ttbr0(phys_addr_t ttbr0)
{
	raw_cpu_inc(vmsa_ops_debug_stats.install_ttbr0);
	arm64_vmsa_direct_install_ttbr0(ttbr0);
}

static void debug_sctlr_clear_set(u64 clear, u64 set)
{
	u64 bits = clear | set;

	raw_cpu_inc(vmsa_ops_debug_stats.sctlr_clear_set);
	if (bits && !(bits & ~SCTLR_USER_MASK))
		raw_cpu_inc(vmsa_ops_debug_stats.sctlr_clear_set_user);
	else if (bits == SCTLR_EL1_TIDCP)
		raw_cpu_inc(vmsa_ops_debug_stats.sctlr_clear_set_tidcp);
	else
		raw_cpu_inc(vmsa_ops_debug_stats.sctlr_clear_set_other);

	arm64_vmsa_direct_sctlr_clear_set(clear, set);
}

static void debug_tcr_clear_set(u64 clear, u64 set)
{
	raw_cpu_inc(vmsa_ops_debug_stats.tcr_clear_set);
	arm64_vmsa_direct_tcr_clear_set(clear, set);
}

static void debug_tcr2_clear_set(u64 clear, u64 set)
{
	raw_cpu_inc(vmsa_ops_debug_stats.tcr2_clear_set);
	arm64_vmsa_direct_tcr2_clear_set(clear, set);
}

static void debug_mair_clear_set(u64 clear, u64 set)
{
	raw_cpu_inc(vmsa_ops_debug_stats.mair_clear_set);
	arm64_vmsa_direct_mair_clear_set(clear, set);
}

#define VMSA_OPS_DEBUG_CALLBACKS					\
	.switch_user_root		= debug_switch_user_root,	\
	.switch_user_root_tcr		= debug_switch_user_root_tcr,	\
	.set_reserved_ttbr0_nosync	= debug_set_reserved_ttbr0_nosync, \
	.install_ttbr0			= debug_install_ttbr0,		\
	.sctlr_clear_set		= debug_sctlr_clear_set,	\
	.tcr_clear_set			= debug_tcr_clear_set,		\
	.tcr2_clear_set			= debug_tcr2_clear_set,		\
	.mair_clear_set			= debug_mair_clear_set,		\
	.entry_sctlr_set_enia		= vmsa_ops_debug_entry_set_enia, \
	.exit_sctlr_clear_enia		= vmsa_ops_debug_exit_clear_enia

static const struct arm64_vmsa_ops vmsa_ops_debug_backend = {
	VMSA_OPS_DEBUG_CALLBACKS,
};

static const struct arm64_vmsa_ops vmsa_ops_debug_backend_no_user_cnp = {
	.caps = ARM64_VMSA_CAP_NO_USER_CNP,
	VMSA_OPS_DEBUG_CALLBACKS,
};

static int vmsa_ops_debug_set_enabled(bool enable)
{
	int ret = 0;

	mutex_lock(&vmsa_ops_debug_lock);
	if (enable && !vmsa_ops_debug_active) {
		const struct arm64_vmsa_ops *ops = vmsa_ops_debug_no_user_cnp ?
			&vmsa_ops_debug_backend_no_user_cnp :
			&vmsa_ops_debug_backend;

		ret = arm64_vmsa_ops_register(ops);
		if (!ret)
			WRITE_ONCE(vmsa_ops_debug_active, ops);
	} else if (!enable && vmsa_ops_debug_active) {
		arm64_vmsa_ops_unregister(vmsa_ops_debug_active);
		WRITE_ONCE(vmsa_ops_debug_active, NULL);
	}
	mutex_unlock(&vmsa_ops_debug_lock);

	return ret;
}

static int __init vmsa_ops_debug_early_init(void)
{
	if (vmsa_ops_debug_boot_enable) {
		int ret = vmsa_ops_debug_set_enabled(true);

		if (ret)
			pr_warn("arm64_vmsa_ops_debug: register failed (%d)\n", ret);
		else
			pr_info("arm64_vmsa_ops_debug: enabled via command line (no_user_cnp=%d)\n",
				vmsa_ops_debug_no_user_cnp);
	}
	return 0;
}
early_initcall(vmsa_ops_debug_early_init);

static int vmsa_ops_debug_stats_show(struct seq_file *m, void *v)
{
	struct vmsa_ops_debug_stats total = { };
	int cpu;

	for_each_possible_cpu(cpu) {
		const struct vmsa_ops_debug_stats *s =
			per_cpu_ptr(&vmsa_ops_debug_stats, cpu);

		total.switch_user_root += READ_ONCE(s->switch_user_root);
		total.switch_user_root_tcr += READ_ONCE(s->switch_user_root_tcr);
		total.set_reserved_ttbr0 += READ_ONCE(s->set_reserved_ttbr0);
		total.install_ttbr0 += READ_ONCE(s->install_ttbr0);
		total.sctlr_clear_set += READ_ONCE(s->sctlr_clear_set);
		total.sctlr_clear_set_user += READ_ONCE(s->sctlr_clear_set_user);
		total.sctlr_clear_set_tidcp += READ_ONCE(s->sctlr_clear_set_tidcp);
		total.sctlr_clear_set_other += READ_ONCE(s->sctlr_clear_set_other);
		total.entry_sctlr_set_enia += READ_ONCE(s->entry_sctlr_set_enia);
		total.exit_sctlr_clear_enia += READ_ONCE(s->exit_sctlr_clear_enia);
		total.tcr_clear_set += READ_ONCE(s->tcr_clear_set);
		total.tcr2_clear_set += READ_ONCE(s->tcr2_clear_set);
		total.mair_clear_set += READ_ONCE(s->mair_clear_set);
	}

	seq_printf(m, "enabled: %d\n", !!READ_ONCE(vmsa_ops_debug_active));
	seq_printf(m, "no_user_cnp: %d\n", READ_ONCE(vmsa_ops_debug_no_user_cnp));
	seq_printf(m, "switch_user_root: %llu\n", total.switch_user_root);
	seq_printf(m, "switch_user_root_tcr: %llu\n", total.switch_user_root_tcr);
	seq_printf(m, "set_reserved_ttbr0: %llu\n", total.set_reserved_ttbr0);
	seq_printf(m, "install_ttbr0: %llu\n", total.install_ttbr0);
	seq_printf(m, "sctlr_clear_set: %llu\n", total.sctlr_clear_set);
	seq_printf(m, "sctlr_clear_set_user: %llu\n", total.sctlr_clear_set_user);
	seq_printf(m, "sctlr_clear_set_tidcp: %llu\n", total.sctlr_clear_set_tidcp);
	seq_printf(m, "sctlr_clear_set_other: %llu\n", total.sctlr_clear_set_other);
	seq_printf(m, "entry_sctlr_set_enia: %llu\n", total.entry_sctlr_set_enia);
	seq_printf(m, "exit_sctlr_clear_enia: %llu\n", total.exit_sctlr_clear_enia);
	seq_printf(m, "tcr_clear_set: %llu\n", total.tcr_clear_set);
	seq_printf(m, "tcr2_clear_set: %llu\n", total.tcr2_clear_set);
	seq_printf(m, "mair_clear_set: %llu\n", total.mair_clear_set);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(vmsa_ops_debug_stats);

static int vmsa_ops_debug_enabled_get(void *data, u64 *val)
{
	*val = !!READ_ONCE(vmsa_ops_debug_active);
	return 0;
}

static int vmsa_ops_debug_enabled_set(void *data, u64 val)
{
	return vmsa_ops_debug_set_enabled(!!val);
}
DEFINE_DEBUGFS_ATTRIBUTE(vmsa_ops_debug_enabled_fops,
			 vmsa_ops_debug_enabled_get, vmsa_ops_debug_enabled_set,
			 "%llu\n");

static int vmsa_ops_debug_no_user_cnp_get(void *data, u64 *val)
{
	*val = READ_ONCE(vmsa_ops_debug_no_user_cnp);
	return 0;
}

static int vmsa_ops_debug_no_user_cnp_set(void *data, u64 val)
{
	int ret = 0;

	mutex_lock(&vmsa_ops_debug_lock);
	if (vmsa_ops_debug_active)
		ret = -EBUSY;
	else
		WRITE_ONCE(vmsa_ops_debug_no_user_cnp, !!val);
	mutex_unlock(&vmsa_ops_debug_lock);

	return ret;
}
DEFINE_DEBUGFS_ATTRIBUTE(vmsa_ops_debug_no_user_cnp_fops,
			 vmsa_ops_debug_no_user_cnp_get,
			 vmsa_ops_debug_no_user_cnp_set, "%llu\n");

static int __init vmsa_ops_debug_init(void)
{
	struct dentry *dir;

	dir = debugfs_create_dir("arm64_vmsa_ops", NULL);
	if (IS_ERR(dir))
		return 0;

	debugfs_create_file("stats", 0444, dir, NULL, &vmsa_ops_debug_stats_fops);
	debugfs_create_file("enabled", 0644, dir, NULL,
			    &vmsa_ops_debug_enabled_fops);
	debugfs_create_file("no_user_cnp", 0644, dir, NULL,
			    &vmsa_ops_debug_no_user_cnp_fops);

	return 0;
}
late_initcall(vmsa_ops_debug_init);
