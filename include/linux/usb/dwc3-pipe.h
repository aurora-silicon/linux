/* SPDX-License-Identifier: GPL-2.0 */
/* What a DWC3 controller offers the driver of the USB3 PHY behind its PIPE. */
#ifndef __LINUX_USB_DWC3_PIPE_H
#define __LINUX_USB_DWC3_PIPE_H

#include <linux/kconfig.h>

struct device;

#if IS_REACHABLE(CONFIG_USB_DWC3)
void dwc3_reset_usb3_pipe(struct device *dev);
#else
static inline void dwc3_reset_usb3_pipe(struct device *dev)
{
}
#endif

#endif /* __LINUX_USB_DWC3_PIPE_H */
