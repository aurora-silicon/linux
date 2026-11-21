// SPDX-License-Identifier: GPL-2.0
/* DEV ONLY (lane GPUDVFS-2607B A/B switch, never committed): effort policy arms. */
#include <linux/module.h>
#include <linux/atomic.h>
u32 asahi_g17_dev_effort_mode(void);
u32 asahi_g17_dev_effort_value(void);
u32 asahi_g17_dev_rc_idle_off(void);
static unsigned int g17_dev_effort_mode;   /* 0 built, 1 full, 2 none, 3 value, 4 linux#2607 head busy run */
static unsigned int g17_dev_effort_value;
module_param(g17_dev_effort_mode, uint, 0644);
module_param(g17_dev_effort_value, uint, 0644);
static unsigned int g17_dev_rc_idle_off; /* region C idle_power_off_delay at firmware boot; 0 = built default */
module_param(g17_dev_rc_idle_off, uint, 0444);
u32 asahi_g17_dev_effort_mode(void) { return READ_ONCE(g17_dev_effort_mode); }
u32 asahi_g17_dev_effort_value(void) { return READ_ONCE(g17_dev_effort_value); }
u32 asahi_g17_dev_rc_idle_off(void) { return READ_ONCE(g17_dev_rc_idle_off); }
