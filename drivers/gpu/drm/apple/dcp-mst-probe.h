/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2026 Ryan Murray */
#ifndef __APPLE_DCP_MST_PROBE_H__
#define __APPLE_DCP_MST_PROBE_H__

#include <linux/errno.h>
#include <linux/string.h>
#include <linux/types.h>
#include <drm/display/drm_dp.h>

struct apple_dcp;
struct apple_epic_service;
struct device;

/*
 * Read-only DPCD MST capability probe shared across all external DisplayPort
 * AUX paths (AP-side AUX controllers and DCP DP device services).
 *
 * Reads DP_DPCD_REV (0x000) and, when rev >= DP_DPCD_REV_12 (0x12),
 * DP_MSTM_CAP (0x021). Performs no writes and changes no link state.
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
void apple_mst_probe_log(struct device *dev, const char *path,
			 const struct apple_mst_probe_result *res);
void apple_mst_probe_run(struct device *dev, const char *path,
			 apple_dp_dpcd_readb_t readb, void *ctx);

/* The caller keeps the service pinned from preparation through the last read. */
struct dcp_mst_sample {
	struct apple_dcp *dcp;
	struct apple_epic_service *service;
	struct apple_dcp_typec_route *route;
	u64 generation;
	u32 phy;
	u8 dfp;
	bool tunnel;
};

bool apple_mst_probe_prepare(struct dcp_mst_sample *sample, struct apple_dcp *dcp,
			     struct apple_epic_service *service);
void apple_mst_probe_dcp_service(struct dcp_mst_sample *sample, const char *src);

#endif /* __APPLE_DCP_MST_PROBE_H__ */
