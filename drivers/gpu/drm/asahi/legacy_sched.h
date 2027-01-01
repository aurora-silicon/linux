/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#ifndef __ASAHI_LEGACY_SCHED_H__
#define __ASAHI_LEGACY_SCHED_H__

int asahi_legacy_set_current_util_min(int util_min);
void asahi_cpu_capacity_bounds(unsigned int *max_non_top_out,
			       unsigned int *top_out);

#endif
