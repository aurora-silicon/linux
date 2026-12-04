/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASAHI_SLEEP_PD_H
#define _ASAHI_SLEEP_PD_H

#include <linux/types.h>

struct apple_rtkit;
struct device;

int asahi_sleep_pd_init(struct device *dev);
int asahi_sleep_pd_suspend_noirq(struct device *dev);
int asahi_sleep_pd_suspend_noirq_hold(struct device *dev, bool hold_firmware);
int asahi_sleep_pd_resume_noirq(struct device *dev);
int asahi_sleep_fw_park(struct device *dev, struct apple_rtkit *rtk);
int asahi_sleep_fw_park_at_prepare(struct device *dev, void (*park)(struct device *dev),
				   void (*unpark)(struct device *dev));
int asahi_sleep_fw_unpark(struct device *dev, struct apple_rtkit *rtk);

#endif
