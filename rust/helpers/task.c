// SPDX-License-Identifier: GPL-2.0

#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/sched/task.h>
#include <uapi/linux/sched/types.h>

__rust_helper void rust_helper_might_resched(void)
{
	might_resched();
}

__rust_helper struct task_struct *rust_helper_get_current(void)
{
	return current;
}

__rust_helper void rust_helper_get_task_struct(struct task_struct *t)
{
	get_task_struct(t);
}

__rust_helper void rust_helper_put_task_struct(struct task_struct *t)
{
	put_task_struct(t);
}

__rust_helper kuid_t rust_helper_task_uid(struct task_struct *task)
{
	return task_uid(task);
}

#ifndef CONFIG_USER_NS
__rust_helper uid_t rust_helper_from_kuid(struct user_namespace *to, kuid_t uid)
{
	return from_kuid(to, uid);
}
#endif /* CONFIG_USER_NS */

__rust_helper bool rust_helper_uid_eq(kuid_t left, kuid_t right)
{
	return uid_eq(left, right);
}

__rust_helper kuid_t rust_helper_current_euid(void)
{
	return current_euid();
}

__rust_helper struct user_namespace *rust_helper_current_user_ns(void)
{
	return current_user_ns();
}

__rust_helper pid_t rust_helper_task_tgid_nr_ns(struct task_struct *tsk,
						struct pid_namespace *ns)
{
	return task_tgid_nr_ns(tsk, ns);
}

__rust_helper struct kthread_worker *
rust_helper_kthread_create_worker(unsigned int flags, const char *name)
{
	return kthread_create_worker(flags, "%s", name);
}

__rust_helper void
rust_helper_sched_set_fifo_uclamp_min(struct task_struct *task,
				      unsigned int util_min)
{
#ifdef CONFIG_UCLAMP_TASK
	unsigned int floor = min_t(unsigned int, util_min, SCHED_CAPACITY_SCALE);

	if (task->uclamp_req[UCLAMP_MIN].value != floor) {
		struct sched_attr attr = {
			.sched_policy = SCHED_FIFO,
			.sched_priority = 1,
			.sched_flags = SCHED_FLAG_KEEP_ALL |
				       SCHED_FLAG_UTIL_CLAMP_MIN,
			.sched_util_min = floor,
		};

		sched_setattr_nocheck(task, &attr);
	}
#else
	(void)task;
	(void)util_min;
#endif
}
