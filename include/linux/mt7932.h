/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Interface between the functions of the J700 MT7932 radio.
 */
#ifndef __LINUX_MT7932_H
#define __LINUX_MT7932_H

#include <linux/pci.h>
#include <linux/types.h>

/*
 * Both functions of the MT7932 radio share one PCIe link beneath the T8140
 * root port, so pci_disable_link_state() applies to the combined link state.
 * ASPM L1 is qualified on this link, whereas L1 PM Substates (L1.1/L1.2)
 * stall idle Wi-Fi traffic and L0s/Clock PM remain unqualified.
 */
#define MT7932_PCIE_LINK_STATE_DISABLE \
	(PCIE_LINK_STATE_L0S | PCIE_LINK_STATE_L1_1 | PCIE_LINK_STATE_L1_2 | \
	 PCIE_LINK_STATE_L1_1_PCIPM | PCIE_LINK_STATE_L1_2_PCIPM | \
	 PCIE_LINK_STATE_CLKPM)

bool mt7932_fullmac_ready(struct pci_dev *pdev);

#endif /* __LINUX_MT7932_H */
