// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Ryan Murray */

#include <linux/device.h>
#include <linux/module.h>

#include "afk.h"
#include "dcp-hdcp-wire.h"
#include "dcp-internal.h"
#include "dcp-mst-probe.h"

#define DCP_MST_PROBE_CALL_MS	(DCP_HDCP_REG_TIMEOUT_MS + 500)

static bool mst_probe;
module_param(mst_probe, bool, 0644);
MODULE_PARM_DESC(mst_probe,
		 "Opt-in read-only DPCD MST capability probe on external DP/ATC ports");

bool apple_mst_probe_enabled(void)
{
	return READ_ONCE(mst_probe);
}

void apple_mst_probe_log(struct device *dev, const char *path,
			 const struct apple_mst_probe_result *res)
{
	if (!dev || !res)
		return;

	if (res->rev_ret) {
		dev_info(dev, "MST probe (%s): DP_DPCD_REV(0x%03x) read failed: %d\n",
			 path ?: "dp", DP_DPCD_REV, res->rev_ret);
		return;
	}

	if (!res->has_mstm_cap && !res->cap_ret) {
		dev_info(dev, "MST probe (%s): dpcd_rev=0x%02x (< 0x12, pre-1.2) mst_cap=0\n",
			 path ?: "dp", res->dpcd_rev);
		return;
	}

	if (res->cap_ret) {
		dev_info(dev,
			 "MST probe (%s): dpcd_rev=0x%02x DP_MSTM_CAP(0x%03x) read failed: %d\n",
			 path ?: "dp", res->dpcd_rev, DP_MSTM_CAP, res->cap_ret);
		return;
	}

	dev_info(dev, "MST probe (%s): dpcd_rev=0x%02x mstm_cap=0x%02x mst_cap=%u\n",
		 path ?: "dp", res->dpcd_rev, res->mstm_cap,
		 res->mst_capable ? 1U : 0U);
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

struct dcp_mst_reads {
	const struct dcp_mst_sample *sample;
	struct afk_service_reply rev, cap;
};

static int dcp_mst_dpcd_readb(struct dcp_mst_reads *s, u32 addr, u8 *val)
{
	struct afk_service_reply *reply = addr == DP_DPCD_REV ? &s->rev : &s->cap;
	u8 body[DCP_HDCP_REG_ARGS_LEN + 1] = {};
	int n, ret;

	n = dcp_hdcp_reg_read_encode(body, sizeof(body), addr, 1, DCP_HDCP_REG_TIMEOUT_MS);
	if (n < 0)
		return n;

	ret = afk_service_call_observed(s->sample->service, DCP_HDCP_REG_GROUP, DCP_HDCP_REG_READ,
					body, n, DCP_MST_PROBE_CALL_MS, reply);
	if (!ret)
		ret = dcp_hdcp_reg_read_check(body, reply->declared, addr, 1);
	if (!ret)
		*val = body[DCP_HDCP_REG_ARGS_LEN];
	return ret;
}

/* A pinned service can outlive the attachment that started the probe. */
static int dcp_mst_check_route(const struct dcp_mst_sample *s)
{
	struct apple_dcp *dcp = s->dcp;

	if (!apple_mst_probe_enabled())
		return -ECANCELED;
	if (READ_ONCE(dcp->active_typec_route) != s->route ||
	    READ_ONCE(dcp->dptx_phy) != s->phy ||
	    READ_ONCE(dcp->dptx_dfp_port) != s->dfp ||
	    READ_ONCE(dcp->dptx_tunnel) != s->tunnel ||
	    READ_ONCE(dcp->typec_generation) != s->generation)
		return -ESTALE;

	return 0;
}

static int dcp_mst_sample_readb(void *ctx, u32 addr, u8 *val)
{
	struct dcp_mst_reads *reads = ctx;
	const struct dcp_mst_sample *s = reads->sample;
	int ret;

	ret = dcp_mst_check_route(s);
	if (ret)
		return ret;

	ret = dcp_mst_dpcd_readb(reads, addr, val);
	return ret ?: dcp_mst_check_route(s);
}

/* Snapshot before the initial device information call, which can sleep. */
bool apple_mst_probe_prepare(struct dcp_mst_sample *sample, struct apple_dcp *dcp,
			     struct apple_epic_service *service)
{
	if (!apple_mst_probe_enabled() || !dcp || !service)
		return false;

	sample->dcp = dcp;
	sample->service = service;
	sample->generation = READ_ONCE(dcp->typec_generation);
	sample->route = READ_ONCE(dcp->active_typec_route);
	sample->phy = READ_ONCE(dcp->dptx_phy);
	sample->dfp = READ_ONCE(dcp->dptx_dfp_port);
	sample->tunnel = READ_ONCE(dcp->dptx_tunnel);
	return true;
}

void apple_mst_probe_dcp_service(struct dcp_mst_sample *sample, const char *src)
{
	struct dcp_mst_reads reads = {
		.sample = sample,
		.rev = { "skip", -1, -1 },
		.cap = { "skip", -1, -1 },
	};
	char path[64];

	if (sample->route)
		snprintf(path, sizeof(path), "%s ATC%u dfp=%u %s",
			 src ?: "dcpdp", sample->phy, sample->dfp,
			 sample->tunnel ? "tunnel" : "dp-alt");
	else
		snprintf(path, sizeof(path), "%s phy=%u fixed",
			 src ?: "dcpdp", sample->phy);

	apple_mst_probe_run(sample->dcp->dev, path, dcp_mst_sample_readb, &reads);
	/* Keep both transfers adjacent, then report only on the original route. */
	if (!dcp_mst_check_route(sample))
		dev_info(sample->dcp->dev,
			 "MST probe service %s ep=0x%x chan=%u rev_mode=%s rev_copied=%lld rev_declared=%lld cap_mode=%s cap_copied=%lld cap_declared=%lld\n",
			 path, sample->service->ep->endpoint, sample->service->channel,
			 reads.rev.mode, reads.rev.copied, reads.rev.declared,
			 reads.cap.mode, reads.cap.copied, reads.cap.declared);
}
