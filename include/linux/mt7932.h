/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Interface between the functions of the J700 MT7932 radio.
 */
#ifndef __LINUX_MT7932_H
#define __LINUX_MT7932_H

#include <linux/pci.h>
#include <linux/types.h>

bool mt7932_fullmac_ready(struct pci_dev *pdev);

#define MT7932_SOFTMAC_NAME	"mt7932-softmac"

/*
 * The optional mac80211 driver. Bluetooth asks it through the device that it is bound
 * to, with that device's lock held, so neither module needs the other.
 */
struct mt7932_softmac_driver {
	struct pci_driver driver;
	/* As mt7932_fullmac_ready(). */
	bool (*ready)(struct pci_dev *pdev);
};

#endif /* __LINUX_MT7932_H */
