// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Capture privacy gate shared by the Apple AOP microphone drivers.
 *
 * A microphone node that names the internal display controller in its
 * "apple,lpai-indicator" (low-power microphone) or "apple,hpai-indicator"
 * (microphone array) property may only capture once that controller has
 * confirmed the matching indicator on the panel. The drivers call these
 * helpers from sleepable PCM callbacks, before the firmware starts the
 * microphone and after it confirmed the microphone stopped.
 */
#include <linux/device.h>
#include <linux/soc/apple/display.h>

int apple_aop_lpai_indicator_set(struct device *dev, bool on);
int apple_aop_hpai_indicator_set(struct device *dev, bool on);

/*
 * Return 1 when the node does not wire the gate for this microphone, 0 once
 * the indicator is confirmed (on) or released (off), or a negative error:
 * -ENODEV while the internal panel cannot show it.
 */
int apple_aop_lpai_indicator_set(struct device *dev, bool on)
{
	return apple_dcp_capture_gate_of(dev, "apple,lpai-indicator",
					 APPLE_DCP_CAPTURE_LP_MIC, on);
}

int apple_aop_hpai_indicator_set(struct device *dev, bool on)
{
	return apple_dcp_capture_gate_of(dev, "apple,hpai-indicator",
					 APPLE_DCP_CAPTURE_HQ_MIC, on);
}
