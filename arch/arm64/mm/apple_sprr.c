// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cache.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/smp.h>

#include <asm/apple_sprr.h>
#include <asm/virt.h>

bool apple_sprr_active __ro_after_init;

void apple_sprr_check_cpu(bool boot)
{
	bool active = false;

	if (is_kernel_in_hyp_mode() &&
	    read_cpuid_implementor() == ARM_CPU_IMP_APPLE &&
	    (read_cpuid(AIDR_EL1) & BIT(APPLE_AIDR_GXF_SHIFT)) &&
	    !(read_sysreg_s(SYS_ID_AA64MMFR3_EL1) & ID_AA64MMFR3_EL1_S1PIE_MASK)) {
		u64 config = read_sysreg_s(SYS_APPLE_SPRR_CONFIG);

		if (config != APPLE_SPRR_EN ||
		    read_sysreg_s(SYS_APPLE_SPRR_USER) != APPLE_SPRR_USER ||
		    read_sysreg_s(SYS_APPLE_SPRR_KERNEL) != APPLE_SPRR_KERNEL)
			panic("SPRR: CPU%u unexpected host permissions (config %#llx)",
			      smp_processor_id(), config);
		active = true;
	}

	if (boot)
		apple_sprr_active = active;
	else if (active != apple_sprr_active)
		panic("SPRR: CPU%u disagrees with boot CPU", smp_processor_id());

	if (active)
		pr_info("SPRR: CPU%u verified VHE host permissions\n", smp_processor_id());
}
