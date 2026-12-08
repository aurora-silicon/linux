// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <linux/device.h>
#include <linux/soc/apple/display.h>

int apple_t8152_hpai_indicator_set(struct device *dev, bool on);

/* Return 1 for boards whose DT does not wire the microphone array's gate. */
int apple_t8152_hpai_indicator_set(struct device *dev, bool on)
{
	return apple_dcp_capture_gate_of(dev, "apple,hpai-indicator", APPLE_DCP_CAPTURE_HQ_MIC, on);
}
