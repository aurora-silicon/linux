/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_WATCHDOG_H_
#define _LINUX_SOC_APPLE_WATCHDOG_H_

#include <linux/errno.h>
#include <linux/kconfig.h>

/*
 * Arm a hibernation-restore backstop. On wdt-version 2 this programs the
 * SMC AP deadline (aon-misc+0x08). On version > 2 it arms WD2 on the
 * simple-reconfig cold-reset route. @timeout_s of 0 uses the driver's
 * default. Returns 0 if armed or disabled, or a negative errno if the
 * hardware cannot be programmed.
 *
 * Disarm the backstop when the hibernation ends in the running system
 * instead: the image was not written, or the image was not restored.
 */
#if IS_REACHABLE(CONFIG_APPLE_WATCHDOG)
int apple_wdt_arm_hibernation_restore(unsigned int timeout_s);
void apple_wdt_disarm_hibernation_backstop(void);
#else
static inline int apple_wdt_arm_hibernation_restore(unsigned int timeout_s)
{
	return -ENODEV;
}

static inline void apple_wdt_disarm_hibernation_backstop(void)
{
}
#endif

#endif /* _LINUX_SOC_APPLE_WATCHDOG_H_ */
