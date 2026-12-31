// SPDX-License-Identifier: MIT
/*
 * Opt-in physical test for SME systems with a 64-byte streaming vector.
 * Run as an ordinary user. Count this thread only, in userspace only.
 * C code runs outside streaming mode. The assembly saves and restores
 * callee-saved d8-d15 across smstart/smstop, uses caller-saved registers,
 * and leaves streaming mode before returning.
 *
 * clang -O2 -Wall -Wextra -o ./sme-pmu-smoke tools/asahi/sme-pmu-smoke.c
 * ./sme-pmu-smoke
 *
 * This tests availability. It cannot establish counter accuracy. A kernel
 * policy that denies perf_event_open leaves the counter check incomplete.
 */
#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

extern unsigned long outer(const float *, const float *, float *);
__asm__(".arch armv9-a+sme\n"
	".pushsection .text,\"ax\",@progbits\n"
	".p2align 2\n"
	".type outer, %function\n"
	"outer:\n"
	"rdsvl x3, #1\n"
	"cmp x3, #64\n"
	"b.ne 2f\n"
	"stp d8, d9, [sp, #-64]!\n"
	"stp d10, d11, [sp, #16]\n"
	"stp d12, d13, [sp, #32]\n"
	"stp d14, d15, [sp, #48]\n"
	"smstart\n"
	"ptrue p0.s\n"
	"ld1w z0.s, p0/z, [x0]\n"
	"ld1w z1.s, p0/z, [x1]\n"
	"zero {za}\n"
	"fmopa za0.s, p0/m, p0/m, z0.s, z1.s\n"
	"mov w12, #0\n"
	"1: st1w {za0h.s[w12, 0]}, p0, [x2]\n"
	"add x2, x2, #64\n"
	"add w12, w12, #1\n"
	"cmp w12, #16\n"
	"b.ne 1b\n"
	"smstop\n"
	"ldp d14, d15, [sp, #48]\n"
	"ldp d12, d13, [sp, #32]\n"
	"ldp d10, d11, [sp, #16]\n"
	"ldp d8, d9, [sp], #64\n"
	"2: mov x0, x3\n"
	"ret\n"
	".size outer, .-outer\n"
	".popsection\n");

static int measure(unsigned event)
{
	const char *const names[] = {
		[PERF_COUNT_HW_CPU_CYCLES] = "cycles",
		[PERF_COUNT_HW_INSTRUCTIONS] = "instructions",
		[PERF_COUNT_HW_BRANCH_INSTRUCTIONS] = "branches",
		[PERF_COUNT_HW_BRANCH_MISSES] = "branch-misses",
	};
	struct perf_event_attr attr = {
		.type = PERF_TYPE_HARDWARE,
		.size = sizeof(attr),
		.config = event,
		.disabled = 1,
		.exclude_kernel = 1,
		.exclude_hv = 1,
	};
	int fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1,
			 PERF_FLAG_FD_CLOEXEC);
	if (fd < 0) {
		perror("perf_event_open");
		return 1;
	}
	if (ioctl(fd, PERF_EVENT_IOC_ENABLE, 0))
		goto fail;
	volatile unsigned sum = 0;
	for (unsigned i = 0; i < 100000; ++i)
		sum += i;
	if (ioctl(fd, PERF_EVENT_IOC_DISABLE, 0))
		goto fail;
	uint64_t count = 0;
	if (read(fd, &count, sizeof(count)) != sizeof(count))
		goto fail;
	close(fd);
	printf(" %s=%lu", names[event], (unsigned long)count);
	/* A perfectly predicted loop may have zero misses. */
	return !count && event != PERF_COUNT_HW_BRANCH_MISSES;
fail:
	close(fd);
	fprintf(stderr, "could not measure %s\n", names[event]);
	return 1;
}

int main(void)
{
	unsigned long features = getauxval(AT_HWCAP2);
	if (!(features & HWCAP2_SME) || !(features & HWCAP2_SME_F32F32))
		return 77;
	int failures = 0;
	cpu_set_t online;
	if (sched_getaffinity(0, sizeof(online), &online))
		return 2;
	for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
		if (!CPU_ISSET(cpu, &online))
			continue;
		cpu_set_t one;
		CPU_ZERO(&one);
		CPU_SET(cpu, &one);
		if (sched_setaffinity(0, sizeof(one), &one) ||
		    sched_getcpu() != cpu)
			return 2;
		float a[16], b[16], out[256] = { 0 };
		for (int i = 0; i < 16; ++i) {
			a[i] = i - 8;
			b[i] = 2 * i + 1;
		}
		if (outer(a, b, out) != 64)
			return 77;
		for (int i = 0; i < 16; ++i)
			for (int j = 0; j < 16; ++j)
				if (out[i * 16 + j] != a[i] * b[j])
					return 4;
		printf("cpu%d SME VL=64 256/256", cpu);
		fflush(stdout);
		failures += measure(PERF_COUNT_HW_CPU_CYCLES);
		failures += measure(PERF_COUNT_HW_INSTRUCTIONS);
		failures += measure(PERF_COUNT_HW_BRANCH_INSTRUCTIONS);
		failures += measure(PERF_COUNT_HW_BRANCH_MISSES);
		puts("");
	}
	return failures != 0;
}
