/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2026 Ryan Murray */
#ifndef __APPLE_DCP_MST_PROBE_H__
#define __APPLE_DCP_MST_PROBE_H__

#include <linux/errno.h>
#include <linux/string.h>
#include <linux/types.h>
#include <drm/display/drm_dp.h>

struct device;
struct mux_control;

/*
 * Opt-in, read-only check for an MST branch device, over the AP's own AUX
 * controllers only. The display firmware's DP device service is no substitute:
 * for a hub that reports DP_MST_CAP over AUX it returns DP_MSTM_CAP as 0.
 */
typedef int (*apple_dp_dpcd_readb_t)(void *ctx, u32 addr, u8 *val);

struct apple_mst_probe_result {
	u8 dpcd_rev;
	u8 mstm_cap;
	bool has_mstm_cap;
	bool mst_capable;
	int rev_ret;
	int cap_ret;
};

static inline int apple_mst_probe_dpcd(apple_dp_dpcd_readb_t readb, void *ctx,
				       struct apple_mst_probe_result *res)
{
	u8 val = 0;
	int ret;

	if (!readb || !res)
		return -EINVAL;

	memset(res, 0, sizeof(*res));

	ret = readb(ctx, DP_DPCD_REV, &val);
	/* Like drm_dp_read_dpcd_caps(), reject a zero revision. */
	if (!ret && !val)
		ret = -EPROTO;
	if (ret) {
		res->rev_ret = ret;
		return ret;
	}
	res->dpcd_rev = val;

	if (res->dpcd_rev < DP_DPCD_REV_12)
		return 0;

	val = 0;
	ret = readb(ctx, DP_MSTM_CAP, &val);
	if (ret) {
		res->cap_ret = ret;
		return ret;
	}
	res->mstm_cap = val;
	res->has_mstm_cap = true;
	res->mst_capable = !!(val & DP_MST_CAP);
	return 0;
}

bool apple_mst_probe_enabled(void);
void apple_mst_probe_run(struct device *dev, const char *path,
			 apple_dp_dpcd_readb_t readb, void *ctx);
void apple_mst_probe_atc(struct device *dev, struct mux_control *xbar,
			 unsigned int atc, unsigned int dfp);

#endif /* __APPLE_DCP_MST_PROBE_H__ */
