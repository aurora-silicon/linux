/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * When a port whose peer link went away with the cable attached may be
 * restarted, as far as the USB side of that port is concerned. The caller
 * gathers the inputs and owns the locking; nothing here touches hardware.
 *
 * The restart (apple_cio_link_lost_work()) has the Type-C port controller
 * cycle ACIO and the PHY. The PHY is shared with the port's DWC3, so the
 * cycle also removes the port's xHCI and every USB device on it. A host at
 * the other end of the cable that runs without its Thunderbolt link (a boot
 * loader's USB proxy, DFU, a USB gadget) is such a device, and the restart
 * cannot bring a Thunderbolt link back from it: it only disconnects it.
 */
#ifndef _THUNDERBOLT_APPLE_LINK_LOST_H
#define _THUNDERBOLT_APPLE_LINK_LOST_H

#include <linux/jiffies.h>
#include <linux/types.h>
#include <linux/usb/ch9.h>

/*
 * How long the partner's own USB device must have been gone, with the link
 * still down, before the port is restarted. A boot loader moving from one
 * USB proxy to the next (a chainload) leaves the bus for about 2 s on J773g
 * (linux#6631: disconnect at 19:59:14, the next proxy enumerated at
 * 19:59:16), and a host that boots on into an OS with Thunderbolt is found
 * again by normal host-to-host discovery in about 7 s, without a restart.
 * 10 s covers both, and is the delay apple.c already allows a peer after a
 * restart (APPLE_CIO_LINK_RECHECK_MS).
 */
#define APPLE_LINK_LOST_USB_SETTLE_MS	10000

/* The cable partner's own USB devices on the port's xHCI, at one look */
enum apple_link_lost_usb {
	APPLE_LINK_LOST_USB_NONE,	/* none */
	APPLE_LINK_LOST_USB_LEAVING,	/* one is being disconnected */
	APPLE_LINK_LOST_USB_PRESENT,	/* one is connected */
};

enum apple_link_lost_gate {
	APPLE_LINK_LOST_PROCEED,	/* the restart rules of apple.c apply as before */
	APPLE_LINK_LOST_HOLD,		/* no restart; look again once that device goes */
	APPLE_LINK_LOST_SETTLE,		/* no restart yet; look again after the delay */
};

/**
 * apple_link_lost_usb_partner() - Whether a USB device is the cable partner's own
 * @on_root_port: the device sits on a root hub port of the port's xHCI
 * @device_class: the device's bDeviceClass
 *
 * A host at the other end of the cable that is a USB device itself sits
 * directly on a root port of the port's xHCI. A USB4 or Thunderbolt dock
 * puts its USB 2.0 hub there instead, and a USB-C device may show a
 * Billboard device for its alternate modes: neither is a host, and a dock
 * whose link dropped keeps its restart. Devices behind a hub are the
 * hub's, not the partner's.
 *
 * Return: true if the device holds a link-lost restart back.
 */
static inline bool apple_link_lost_usb_partner(bool on_root_port, u8 device_class)
{
	return on_root_port && device_class != USB_CLASS_HUB &&
	       device_class != USB_CLASS_BILLBOARD;
}

/**
 * apple_link_lost_usb_gate() - Whether the USB side of the port allows a restart
 * @usb: the partner's USB devices on the port's xHCI now
 * @left: a partner device has been disconnected from the port's xHCI before
 * @left_at: jiffies of the last such disconnect, if @left
 * @now: jiffies now
 * @delay: set to the jiffies to wait for %APPLE_LINK_LOST_SETTLE
 *
 * While the partner's own USB device is connected the port is left up, for
 * as long as it stays: the restart would disconnect it and cannot bring the
 * Thunderbolt link back from it. Once it has gone, the link has to stay
 * down for %APPLE_LINK_LOST_USB_SETTLE_MS without one coming back before
 * the usual restart rules apply. A port that has had no such device is
 * not delayed at all.
 *
 * Return: the verdict.
 */
static inline enum apple_link_lost_gate
apple_link_lost_usb_gate(enum apple_link_lost_usb usb, bool left,
			 unsigned long left_at, unsigned long now,
			 unsigned long *delay)
{
	unsigned long settle = msecs_to_jiffies(APPLE_LINK_LOST_USB_SETTLE_MS);

	switch (usb) {
	case APPLE_LINK_LOST_USB_PRESENT:
		return APPLE_LINK_LOST_HOLD;
	case APPLE_LINK_LOST_USB_LEAVING:
		*delay = settle;
		return APPLE_LINK_LOST_SETTLE;
	case APPLE_LINK_LOST_USB_NONE:
		break;
	}
	if (left && time_before(now, left_at + settle)) {
		*delay = left_at + settle - now;
		return APPLE_LINK_LOST_SETTLE;
	}
	return APPLE_LINK_LOST_PROCEED;
}

#endif /* _THUNDERBOLT_APPLE_LINK_LOST_H */
