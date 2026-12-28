// SPDX-License-Identifier: GPL-2.0
/*
 * A busy task whose uclamp_max a smaller CPU reaches must leave a big CPU
 * without sleeping first.
 *
 * The test pins itself to the biggest CPU, spins until its utilization is
 * high, frees its affinity and lowers its own uclamp_max to the capacity of
 * the smallest CPU. It needs asymmetric CPU capacities, energy aware
 * scheduling and an idle smaller CPU, but no privileges.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/sched.h>
#include <linux/sched/types.h>

#include "../kselftest.h"

#define WARMUP_MS	300
#define TIMEOUT_MS	2000

static long read_long(const char *path)
{
	long val = -1;
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	if (fscanf(f, "%ld", &val) != 1)
		val = -1;
	fclose(f);
	return val;
}

static long cpu_capacity(int cpu)
{
	char path[80];

	snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
	return read_long(path);
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(void)
{
	struct sched_attr attr = {
		.size = sizeof(attr),
		.sched_flags = SCHED_FLAG_KEEP_ALL | SCHED_FLAG_UTIL_CLAMP_MAX,
	};
	long cap, small = 0, big = 0;
	int cpu, big_cpu = -1;
	cpu_set_t all, one, bigs;
	double start, end;

	ksft_print_header();
	ksft_set_plan(1);

	if (sched_getaffinity(0, sizeof(all), &all))
		ksft_exit_fail_msg("sched_getaffinity: %s\n", strerror(errno));

	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (!CPU_ISSET(cpu, &all))
			continue;
		cap = cpu_capacity(cpu);
		if (cap <= 0)
			continue;
		if (cap > big) {
			big = cap;
			big_cpu = cpu;
		}
		if (!small || cap < small)
			small = cap;
	}
	if (big_cpu < 0 || small == big)
		ksft_exit_skip("needs CPUs of different capacity\n");
	if (read_long("/proc/sys/kernel/sched_energy_aware") != 1)
		ksft_exit_skip("needs energy aware scheduling\n");

	CPU_ZERO(&bigs);
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++)
		if (CPU_ISSET(cpu, &all) && cpu_capacity(cpu) == big)
			CPU_SET(cpu, &bigs);
	CPU_ZERO(&one);
	CPU_SET(big_cpu, &one);
	if (sched_setaffinity(0, sizeof(one), &one))
		ksft_exit_fail_msg("sched_setaffinity: %s\n", strerror(errno));

	/* Never sleep from here on, or a wakeup places the task. */
	start = now_ms();
	while (now_ms() - start < WARMUP_MS)
		;

	attr.sched_util_max = small;
	if (syscall(__NR_sched_setattr, 0, &attr, 0))
		ksft_exit_skip("sched_setattr: %s\n", strerror(errno));
	if (sched_setaffinity(0, sizeof(all), &all))
		ksft_exit_fail_msg("sched_setaffinity: %s\n", strerror(errno));

	start = now_ms();
	do {
		cpu = sched_getcpu();
		end = now_ms();
	} while (CPU_ISSET(cpu, &bigs) && end - start < TIMEOUT_MS);

	ksft_print_msg("CPU %d -> %d after %.1f ms\n", big_cpu, cpu, end - start);
	ksft_test_result(!CPU_ISSET(cpu, &bigs),
			 "capped task moves to a smaller CPU\n");
	ksft_finished();
}
