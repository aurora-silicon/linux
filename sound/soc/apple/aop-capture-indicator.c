// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <linux/device.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/soc/apple/display.h>

int apple_aop_lpai_indicator_set(struct device *dev, bool on);

/* Return 1 for boards whose DT does not wire the low-power capture gate. */
int apple_aop_lpai_indicator_set(struct device *dev, bool on)
{
	struct device_node *node;
	struct platform_device *dcp;
	int ret;

	if (!of_property_present(dev->of_node, "apple,lpai-indicator"))
		return 1;

	node = of_parse_phandle(dev->of_node, "apple,lpai-indicator", 0);
	if (!node)
		return -ENODEV;

	dcp = of_find_device_by_node(node);
	of_node_put(node);
	if (!dcp)
		return -ENODEV;

	ret = apple_dcp_capture_indicator_set(&dcp->dev, APPLE_DCP_CAPTURE_LP_MIC, on);
	put_device(&dcp->dev);
	return ret;
}
