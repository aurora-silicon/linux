// SPDX-License-Identifier: GPL-2.0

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
