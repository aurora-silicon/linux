// SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause
/* Which T602X Type-C PHYs may run a DisplayPort tunnel clock */

#include <linux/errno.h>
#include <linux/of.h>
#include <linux/types.h>

#include "atc-internal.h"

bool atcphy_t602x_phy(const struct device_node *np)
{
	return of_device_is_compatible(np, "apple,t6020-atcphy");
}

int atcphy_t602x_gate(bool own_wiring, u64 base, u64 size)
{
	if (!own_wiring)
		return -EOPNOTSUPP;

	/* Die-0 PHYs (0-3) and M2 Ultra die-1 front PHYs (4-5) have qualified tunnel clocks. */
	if (base != 0x703000000ULL && base != 0xb03000000ULL &&
	    base != 0xf03000000ULL && base != 0x1303000000ULL &&
	    base != 0x2703000000ULL && base != 0x2b03000000ULL)
		return -EINVAL;

	if (size < ACIOPHY_DP_PCLK_STAT + sizeof(u32))
		return -EINVAL;

	return 0;
}
