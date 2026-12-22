// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Ryan Murray */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/module.h>
#include <drm/display/drm_dp_helper.h>

#include "dcp-mst-probe.h"
#include "dptx-aux.h"

/* A sink that was just attached can take about 0.1 s to answer. */
#define APPLE_MST_PROBE_TRIES		10
#define APPLE_MST_PROBE_RETRY_MS	100

static bool mst_probe;
module_param(mst_probe, bool, 0644);
MODULE_PARM_DESC(mst_probe,
		 "Log whether a sink is an MST hub at each attach, read-only, on SoCs with an AP AUX controller (default: off)");

bool apple_mst_probe_enabled(void)
{
	return READ_ONCE(mst_probe);
}

static void apple_mst_probe_log(struct device *dev, const char *path,
				const struct apple_mst_probe_result *res)
{
	if (res->rev_ret)
		dev_info(dev, "MST probe (%s): DP_DPCD_REV read failed: %d\n",
			 path, res->rev_ret);
	else if (res->cap_ret)
		dev_info(dev, "MST probe (%s): dpcd_rev=0x%02x DP_MSTM_CAP read failed: %d\n",
			 path, res->dpcd_rev, res->cap_ret);
	else if (!res->has_mstm_cap)
		dev_info(dev, "MST probe (%s): dpcd_rev=0x%02x, before DP 1.2: no MST\n",
			 path, res->dpcd_rev);
	else
		dev_info(dev, "MST probe (%s): dpcd_rev=0x%02x mstm_cap=0x%02x mst_cap=%u\n",
			 path, res->dpcd_rev, res->mstm_cap, res->mst_capable);
}

void apple_mst_probe_run(struct device *dev, const char *path,
			 apple_dp_dpcd_readb_t readb, void *ctx)
{
	struct apple_mst_probe_result res;

	if (!apple_mst_probe_enabled())
		return;

	apple_mst_probe_dpcd(readb, ctx, &res);
	apple_mst_probe_log(dev, path, &res);
}

#if IS_REACHABLE(CONFIG_DRM_APPLE_DPTX_AUX)
static int apple_mst_aux_readb(void *ctx, u32 addr, u8 *val)
{
	ssize_t ret = drm_dp_dpcd_readb(ctx, addr, val);

	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EPROTO;
}

static int apple_mst_probe_aux(struct drm_dp_aux *aux, void *ctx)
{
	struct apple_mst_probe_result *res = ctx;
	int i, ret;

	for (i = 0; i < APPLE_MST_PROBE_TRIES; i++) {
		if (i)
			msleep(APPLE_MST_PROBE_RETRY_MS);
		ret = apple_mst_probe_dpcd(apple_mst_aux_readb, aux, res);
		if (!ret)
			break;
	}
	return ret;
}

/*
 * The port's PHY is powered and the firmware has not been told of the sink yet,
 * so the port's AUX can be lent to the AP. The route is back when this returns.
 */
void apple_mst_probe_atc(struct device *dev, struct mux_control *xbar,
			 unsigned int atc, unsigned int dfp)
{
	struct apple_mst_probe_result res = {};
	char path[24];
	int ret;

	snprintf(path, sizeof(path), "ATC%u dfp=%u", atc, dfp);
	ret = apple_dptx_aux_with_atc(dev, xbar, atc, dfp, apple_mst_probe_aux, &res);
	if (ret && !res.rev_ret && !res.cap_ret)
		dev_info(dev, "MST probe (%s): no AUX access: %d\n", path, ret);
	else
		apple_mst_probe_log(dev, path, &res);
}
#else
void apple_mst_probe_atc(struct device *dev, struct mux_control *xbar,
			 unsigned int atc, unsigned int dfp)
{
}
#endif
