/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Apple SoC CPU idle: hooks for cluster performance-state parking
 *
 * From M4 on, cpuidle-apple calls @enter before a CPU idles and, if @enter
 * returned a cookie, @exit with it once the CPU wakes from WFI, both with RCU
 * watching and with interrupts disabled from before @enter until after @exit.
 * s2idle calls neither. Neither may wait for the hardware.
 *
 * @enter gets the CPU, when its next timer is due (the next tick or hrtimer
 * event, as cpuidle_enter() records it in &cpuidle_device.next_hrtimer) and
 * its CPU latency limit in nanoseconds (cpuidle_governor_latency_req()). It
 * returns NULL if the CPU takes no part.
 *
 * @exit counts the CPU out of idle while interrupts are still disabled and
 * returns true if the cluster was parked when the CPU left WFI. If the wake
 * handles an interrupt (and at most a single softirq pass) without
 * rescheduling and returns directly to idle, the cluster stays parked; if the
 * CPU exits the idle loop to run a task, or if a softirq burst leaves pending
 * work after its first pass (restarting inline or handing off to ksoftirqd),
 * apple_cpuidle_idle_exit() calls @unpark with interrupts disabled so the
 * cpufreq driver restores the cluster before further execution.
 *
 * Before freeing what a cookie or per-CPU pointer refers to, the cpufreq
 * driver stops @enter/@unpark handing it out and calls
 * apple_cpuidle_park_sync() on the CPUs that may use it.
 */
#ifndef __LINUX_SOC_APPLE_CPUIDLE_H
#define __LINUX_SOC_APPLE_CPUIDLE_H

#include <linux/cpumask.h>
#include <linux/errno.h>
#include <linux/jump_label.h>
#include <linux/ktime.h>
#include <linux/types.h>

struct apple_cpuidle_park_ops {
	void *(*enter)(unsigned int cpu, ktime_t next_wake, s64 latency_limit_ns);
	bool (*exit)(void *cookie);
	void (*unpark)(unsigned int cpu);
};

#if IS_ENABLED(CONFIG_ARM_APPLE_CPUIDLE)
DECLARE_STATIC_KEY_FALSE(apple_cpuidle_park_active);
int apple_cpuidle_set_park_ops(const struct apple_cpuidle_park_ops *ops);
void apple_cpuidle_clear_park_ops(const struct apple_cpuidle_park_ops *ops);
void apple_cpuidle_park_sync(const struct cpumask *cpus);
ktime_t apple_cpuidle_next_hrtimer(void);
void __apple_cpuidle_idle_exit(void);

static inline void apple_cpuidle_idle_exit(void)
{
	if (static_branch_unlikely(&apple_cpuidle_park_active))
		__apple_cpuidle_idle_exit();
}

#if IS_ENABLED(CONFIG_KUNIT)
void apple_cpuidle_kunit_set_park_pending(bool pending);
#endif
#else
static inline int apple_cpuidle_set_park_ops(const struct apple_cpuidle_park_ops *ops)
{
	return -ENODEV;
}

static inline void apple_cpuidle_clear_park_ops(const struct apple_cpuidle_park_ops *ops)
{
}

static inline void apple_cpuidle_park_sync(const struct cpumask *cpus)
{
}

static inline ktime_t apple_cpuidle_next_hrtimer(void)
{
	return 0;
}

static inline void apple_cpuidle_idle_exit(void)
{
}

#if IS_ENABLED(CONFIG_KUNIT)
static inline void apple_cpuidle_kunit_set_park_pending(bool pending)
{
}
#endif
#endif

#endif /* __LINUX_SOC_APPLE_CPUIDLE_H */
