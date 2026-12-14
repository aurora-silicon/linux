/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _ASAHI_G17_RT_EVENTS_H
#define _ASAHI_G17_RT_EVENTS_H

#include <linux/types.h>

struct cpumask;

bool asahi_max_capacity_cpus(struct cpumask *mask);

#endif
