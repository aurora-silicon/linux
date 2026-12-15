// SPDX-License-Identifier: GPL-2.0-only OR MIT
//
// System level cache allocation state for the work-node cache policy (g17/slc.rs).

#include <linux/soc/apple/mcc.h>

bool asahi_g17_slc_enabled(void);

/* False without the cache controller driver, as when it never turned allocation on. */
bool asahi_g17_slc_enabled(void)
{
	return apple_mcc_slc_enabled();
}
