// SPDX-License-Identifier: GPL-2.0

#include <linux/percpu.h>
#include <linux/sched/topology.h>
#include <linux/smp.h>

__rust_helper unsigned int rust_helper_raw_smp_processor_id(void)
{
	return raw_smp_processor_id();
}

__rust_helper int rust_helper_get_cpu(void)
{
	return get_cpu();
}

__rust_helper void rust_helper_put_cpu(void)
{
	put_cpu();
}

__rust_helper unsigned long rust_helper_arch_scale_cpu_capacity(int cpu)
{
	return arch_scale_cpu_capacity(cpu);
}

__rust_helper void __percpu *rust_helper_alloc_percpu_gfp(size_t size, size_t align, gfp_t gfp)
{
	return __alloc_percpu_gfp(size, align, gfp);
}

__rust_helper void *rust_helper_this_cpu_ptr(void __percpu *ptr)
{
	return this_cpu_ptr((u8 __percpu *)ptr);
}
