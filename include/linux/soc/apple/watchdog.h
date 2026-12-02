/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_WATCHDOG_H_
#define _LINUX_SOC_APPLE_WATCHDOG_H_

#include <linux/errno.h>
#include <linux/kconfig.h>

/*
 * Arm WD2 on the simple-reconfig cold-reset route as a hibernation-restore
 * backstop. @timeout_s of 0 uses the driver's default (capped below the
 * ~178 s U32 wrap). Returns 0 if armed or disabled, or a negative errno
 * if the hardware cannot be programmed.
 */
#if IS_REACHABLE(CONFIG_APPLE_WATCHDOG)
int apple_wdt_arm_hibernation_restore(unsigned int timeout_s);
#else
static inline int apple_wdt_arm_hibernation_restore(unsigned int timeout_s)
{
	return -ENODEV;
}
#endif

#endif /* _LINUX_SOC_APPLE_WATCHDOG_H_ */
