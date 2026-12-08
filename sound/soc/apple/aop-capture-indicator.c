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
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/soc/apple/display.h>

int apple_aop_lpai_indicator_set(struct device *dev, bool on);
int apple_aop_hpai_indicator_set(struct device *dev, bool on);

/*
 * Return 1 when the node does not wire the gate for this microphone, 0 once
 * the indicator is confirmed (on) or released (off), or a negative error:
 * -ENODEV while the internal panel cannot show it.
 */
static int aop_capture_indicator_set(struct device *dev, const char *prop,
				     enum apple_dcp_capture_kind kind, bool on)
{
	struct device_node *node;
	struct platform_device *dcp;
	int ret;

	if (!of_property_present(dev->of_node, prop))
		return 1;

	node = of_parse_phandle(dev->of_node, prop, 0);
	if (!node)
		return -ENODEV;

	dcp = of_find_device_by_node(node);
	of_node_put(node);
	if (!dcp)
		return -ENODEV;

	ret = apple_dcp_capture_indicator_set(&dcp->dev, kind, on);
	put_device(&dcp->dev);
	return ret;
}

int apple_aop_lpai_indicator_set(struct device *dev, bool on)
{
	return aop_capture_indicator_set(dev, "apple,lpai-indicator",
					 APPLE_DCP_CAPTURE_LP_MIC, on);
}

int apple_aop_hpai_indicator_set(struct device *dev, bool on)
{
	return aop_capture_indicator_set(dev, "apple,hpai-indicator",
					 APPLE_DCP_CAPTURE_HQ_MIC, on);
}
