// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */
#ifndef BRCMFMAC_PCIE_H
#define BRCMFMAC_PCIE_H

#include <linux/compiler.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/types.h>

/* Firmware recoveries allowed per window before the driver gives up. */
#define BRCMF_PCIE_RECOVERY_MAX		5
#define BRCMF_PCIE_RECOVERY_WINDOW_S	600

struct brcmf_pcie_recovery_budget {
	u32 count;
	unsigned long window;
};

struct brcmf_pciedev {
	struct brcmf_bus *bus;
	struct brcmf_pciedev_info *devinfo;
};

/* Whether @len bytes at @offset lie within a TCM mapping of @tcm_size bytes. */
static inline bool brcmf_pcie_tcm_range_valid(size_t tcm_size, u32 offset,
					      u32 len)
{
	return len <= tcm_size && offset <= tcm_size - len;
}

/*
 * Claim one recovery slot from @budget at @now. Callers hold recovery_lock.
 * Returns 1..BRCMF_PCIE_RECOVERY_MAX on claim (setting @fw_dead), -EALREADY
 * if a recovery is already latched, or -ENOSPC if the window budget is spent
 * (latching @fw_dead only for a fatal crash, never for a live wedged firmware).
 */
static inline int brcmf_pcie_recovery_claim(bool *fw_dead,
					    struct brcmf_pcie_recovery_budget *budget,
					    unsigned long now, bool fatal)
{
	if (READ_ONCE(*fw_dead))
		return -EALREADY;

	if (!budget->count ||
	    time_after(now, budget->window + BRCMF_PCIE_RECOVERY_WINDOW_S * HZ)) {
		budget->window = now;
		budget->count = 0;
	}
	if (budget->count >= BRCMF_PCIE_RECOVERY_MAX) {
		if (fatal)
			WRITE_ONCE(*fw_dead, true);
		return -ENOSPC;
	}

	WRITE_ONCE(*fw_dead, true);
	return ++budget->count;
}

#endif /* BRCMFMAC_PCIE_H */
