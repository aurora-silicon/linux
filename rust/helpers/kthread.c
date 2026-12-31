// SPDX-License-Identifier: GPL-2.0

#include <linux/kthread.h>

__rust_helper struct kthread_worker *
rust_helper_kthread_create_worker(unsigned int flags, const char *name)
{
	return kthread_create_worker_on_node(flags, NUMA_NO_NODE, "%s", name);
}

__rust_helper void rust_helper_kthread_init_work(struct kthread_work *work,
						 kthread_work_func_t func)
{
	kthread_init_work(work, func);
}
