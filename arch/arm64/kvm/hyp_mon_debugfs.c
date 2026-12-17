// SPDX-License-Identifier: GPL-2.0-only
/*
 * Debugfs call counters and runtime toggle for VHE EL2 KVM mediation.
 */

#include <linux/cleanup.h>
#include <linux/cpumask.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/jump_label.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#include <asm/kvm_hyp_mon.h>

#include "hyp_mon.h"

DEFINE_PER_CPU(u64[KVM_HYP_MON_NR_HOOKS], kvm_hyp_mon_counts);

static DEFINE_MUTEX(kvm_hyp_mon_toggle_lock);

static const char * const kvm_hyp_mon_hook_names[KVM_HYP_MON_NR_HOOKS] = {
	[KVM_HYP_MON_S2_ALLOC_ROOT]	= "s2_alloc_root",
	[KVM_HYP_MON_S2_FREE_ROOT]	= "s2_free_root",
	[KVM_HYP_MON_S2_ALLOC_TABLE]	= "s2_alloc_table",
	[KVM_HYP_MON_S2_FREE_TABLE]	= "s2_free_table",
	[KVM_HYP_MON_S2_CLEAR_PTE]	= "s2_clear_pte",
	[KVM_HYP_MON_S2_SET_PTE]	= "s2_set_pte",
	[KVM_HYP_MON_S2_CMPXCHG_PTE]	= "s2_cmpxchg_pte",
	[KVM_HYP_MON_S2_MAKE_PTE]	= "s2_make_pte",
	[KVM_HYP_MON_S2_BBM_SET_PTE]	= "s2_bbm_set_pte",
	[KVM_HYP_MON_LOAD_STAGE2]	= "load_stage2",
	[KVM_HYP_MON_ENTER_GUEST]	= "enter_guest",
	[KVM_HYP_MON_LEAVE_GUEST]	= "leave_guest",
	[KVM_HYP_MON_TLB_EXEC]		= "tlb_exec",
	[KVM_HYP_MON_WRITE_POR_EL0]	= "write_por_el0",
	[KVM_HYP_MON_WRITE_VBAR]	= "write_vbar",
	[KVM_HYP_MON_AT_EXEC]		= "at_exec",
};

static int kvm_hyp_mon_stats_show(struct seq_file *m, void *v)
{
	int hook, cpu;

	for (hook = 0; hook < KVM_HYP_MON_NR_HOOKS; hook++) {
		u64 total = 0;

		for_each_possible_cpu(cpu)
			total += READ_ONCE(per_cpu(kvm_hyp_mon_counts, cpu)[hook]);

		seq_printf(m, "%-16s %llu\n",
			   kvm_hyp_mon_hook_names[hook], total);
	}

	return 0;
}

static int kvm_hyp_mon_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, kvm_hyp_mon_stats_show, NULL);
}

static ssize_t kvm_hyp_mon_stats_write(struct file *file,
				       const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	int hook, cpu;

	for_each_possible_cpu(cpu) {
		for (hook = 0; hook < KVM_HYP_MON_NR_HOOKS; hook++)
			WRITE_ONCE(per_cpu(kvm_hyp_mon_counts, cpu)[hook], 0);
	}

	return count;
}

static const struct file_operations kvm_hyp_mon_stats_fops = {
	.owner		= THIS_MODULE,
	.open		= kvm_hyp_mon_stats_open,
	.read		= seq_read,
	.write		= kvm_hyp_mon_stats_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int kvm_hyp_mon_enable_get(void *data, u64 *val)
{
	*val = static_key_enabled(&kvm_hyp_mon_enabled);
	return 0;
}

static int kvm_hyp_mon_enable_set(void *data, u64 val)
{
	if (val > 1)
		return -EINVAL;

	guard(mutex)(&kvm_hyp_mon_toggle_lock);

	if (kvm_hyp_mon_is_registered())
		return -EBUSY;

	if (val)
		static_branch_enable(&kvm_hyp_mon_enabled);
	else
		static_branch_disable(&kvm_hyp_mon_enabled);

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(kvm_hyp_mon_enable_fops,
			 kvm_hyp_mon_enable_get,
			 kvm_hyp_mon_enable_set,
			 "%llu\n");

static int __init kvm_hyp_mon_debugfs_init(void)
{
	struct dentry *dir;

	dir = debugfs_create_dir("kvm_hyp_mon", NULL);
	if (IS_ERR_OR_NULL(dir))
		return 0;

	debugfs_create_file("stats", 0644, dir, NULL, &kvm_hyp_mon_stats_fops);
	debugfs_create_file("enable", 0644, dir, NULL,
			    &kvm_hyp_mon_enable_fops);

	return 0;
}
late_initcall(kvm_hyp_mon_debugfs_init);
