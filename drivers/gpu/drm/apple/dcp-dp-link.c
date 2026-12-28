// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 BL3IP */
/*
 * The state of a sink's DisplayPort link, in the connector's debugfs file
 * dp_link: rate, lanes, the receiver's symbol error counters and its link
 * power saving, all from the sink's DPCD. A bad cable or adapter shows as
 * counters that rise between two reads.
 *
 * The DCP owns the AUX channel of an output it drives (the display crossbar
 * refuses the AP's own AUX controller there, apple_dpxbar_aux_acquire()), but
 * its DP device service reads the DPCD for the AP while the link runs. HDCP
 * moves its messages the same way (dcp-hdcp-wire.h). Behind the built-in HDMI
 * port the sink is the on-board DP to HDMI converter.
 *
 * A built-in panel's processor has the same service. Nothing in Linux opens it
 * on most Macs, so the first read of the panel's file does.
 */

#include <kunit/static_stub.h>
#include <linux/debugfs.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/unaligned.h>

#include <drm/display/drm_dp.h>
#include <drm/drm_drv.h>

#include "afk.h"
#include "connector.h"
#include "dcp-dp-link.h"
#include "dcp-hdcp-drv.h"
#include "dcp-hdcp-wire.h"
#include "dcp-internal.h"

/* The DCP gives up on the AUX transaction first, see dcp-hdcp.c. */
#define DCP_DPCD_CALL_MS		(DCP_HDCP_REG_TIMEOUT_MS + 500)
/* The firmware's IOReturn for the read, in the reply's arguments. */
#define DCP_DPCD_STATUS_OFFSET		0x30

/* Two bytes per lane: a 15-bit count, and whether the sink counts at all. */
#define DPCD_SYMBOL_ERROR_COUNT_LANE0	0x210
#define DPCD_SYMBOL_ERROR_COUNT_VALID	0x8000
#define DPCD_SYMBOL_ERROR_COUNT_MASK	0x7fff
#define DPCD_MAX_LANES			4

/* From the endpoint's start to the announcement of its services. */
#define DCP_PANEL_DP_DEVICE_WAIT_US	(500 * USEC_PER_MSEC)

static void dcp_panel_dp_device_init(struct apple_epic_service *service, const char *name,
				     const char *class, s64 unit)
{
	dev_dbg(service->ep->dcp->dev, "panel DP device service on interface %u\n",
		service->channel);
}

/* Announced afresh on every power-on of the panel; only the latest instance counts. */
static const struct apple_epic_service_ops dcp_panel_dp_device_ops[] = {
	{
		.name = "dcpdp-device-epic",
		.singleton = true,
		.reusable = true,
		.init = dcp_panel_dp_device_init,
	},
	{},
};

static struct apple_epic_service *dcp_panel_dp_device_get(struct apple_dcp *dcp)
{
	struct apple_dcp_afkep *ep = READ_ONCE(dcp->sleep_v27_ep[AV_ENDPOINT - 0x20]);

	if (!ep || ep->ops != dcp_panel_dp_device_ops)
		return NULL;
	for (u32 i = 0; i < READ_ONCE(ep->num_channels); i++) {
		struct apple_epic_service *service = afk_service_get(&ep->services[i]);

		if (service)
			return service;
	}
	return NULL;
}

static int dcp_panel_dp_ep_start(struct apple_dcp_afkep *ep)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_panel_dp_ep_start, ep);
	return afk_start(ep);
}

static int dcp_panel_dp_ep_activate(struct apple_dcp *dcp,
				    struct apple_dcp_afkep *ep)
{
	int ret;

	ep->match_epic_name = true;
	ep->inline_v2 = true;
	ep->v27_closed_teardown = true;
	ret = dcp_panel_dp_ep_start(ep);
	if (ret) {
		cmpxchg(&dcp->sleep_v27_ep[AV_ENDPOINT - 0x20], ep, NULL);
		afk_quiesce(ep);
	}
	return ret;
}

/*
 * Firmware 27 announces the panel's DP device on AV_ENDPOINT. Once started, the
 * endpoint is one the display's sleep closes and opens like the others
 * (v27_sleep_endpoints[]). The lock keeps that sleep and DPMS out meanwhile.
 */
static int dcp_panel_dp_device_start(struct apple_dcp *dcp)
{
	struct apple_dcp_afkep *ep;

	guard(mutex)(&dcp->s2r_prewarm_lock);
	ep = READ_ONCE(dcp->sleep_v27_ep[AV_ENDPOINT - 0x20]);
	/* Another reader was faster, or the panel was off since. */
	if (ep && ep->ops == dcp_panel_dp_device_ops)
		return 0;
	if (ep || dcp->external || !dcp_has_panel(dcp) || !dcp->v27_sleep_transport ||
	    !apple_rtkit_has_endpoint(dcp->rtk, AV_ENDPOINT) ||
	    dcp_endpoint_routed(dcp, AV_ENDPOINT))
		return -ENODEV;
	if (READ_ONCE(dcp->crashed) || READ_ONCE(dcp->pipe_off) ||
	    READ_ONCE(dcp->s2r_fw_down) || READ_ONCE(dcp->quiescing) ||
	    dcp->dpms_powered_off || READ_ONCE(dcp->v27_dpms_soft_off))
		return -EAGAIN;

	ep = afk_init(dcp, AV_ENDPOINT, dcp_panel_dp_device_ops);
	if (IS_ERR(ep))
		return PTR_ERR(ep);
	return dcp_panel_dp_ep_activate(dcp, ep);
}

/* The panel's service, opened by the first reader. */
static struct apple_epic_service *dcp_panel_dp_device_open(struct apple_dcp *dcp)
{
	struct apple_epic_service *service = dcp_panel_dp_device_get(dcp);
	int ret;

	if (service)
		return service;
	ret = dcp_panel_dp_device_start(dcp);
	if (ret)
		return ERR_PTR(ret);
	read_poll_timeout(dcp_panel_dp_device_get, service, service, 1000,
			  DCP_PANEL_DP_DEVICE_WAIT_US, false, dcp);
	return service ?: ERR_PTR(-ENODEV);
}

int dcp_dpcd_reply(const void *body, size_t received, u32 addr, void *buf, size_t len)
{
	int ret;

	if (!body || !buf)
		return -EINVAL;
	ret = dcp_hdcp_reg_read_check(body, received, addr, len);
	if (ret)
		return ret;
	if (get_unaligned_le32(body + DCP_DPCD_STATUS_OFFSET))
		return -EREMOTEIO;
	memcpy(buf, body + DCP_HDCP_REG_ARGS_LEN, len);
	return 0;
}

int dcp_dpcd_read(struct apple_dcp *dcp, u32 addr, void *buf, size_t len)
{
	void *body __free(kfree) = NULL;
	struct apple_epic_service *service;
	size_t alloc_len, received = 0;
	int n, ret;

	KUNIT_STATIC_STUB_REDIRECT(dcp_dpcd_read, dcp, addr, buf, len);
	if (!dcp || !buf ||
	    check_add_overflow((size_t)DCP_HDCP_REG_ARGS_LEN, len, &alloc_len) ||
	    !dcp_hdcp_reg_len_ok(len))
		return -EINVAL;
	body = kzalloc(alloc_len, GFP_KERNEL);
	if (!body)
		return -ENOMEM;
	n = dcp_hdcp_reg_read_encode(body, alloc_len, addr, len,
				     DCP_HDCP_REG_TIMEOUT_MS);
	if (n < 0)
		return n;
	service = dcp_hdcp_dp_device_get(dcp) ?: dcp_panel_dp_device_open(dcp);
	if (IS_ERR(service))
		return PTR_ERR(service);
	ret = afk_service_call_timeout_len(service, DCP_HDCP_REG_GROUP, DCP_HDCP_REG_READ,
					   body, n, 0, body, n, 0, DCP_DPCD_CALL_MS,
					   &received);
	afk_service_put(service);
	return ret ?: dcp_dpcd_reply(body, received, addr, buf, len);
}

static void dcp_dp_link_lanes(struct seq_file *m, unsigned int lanes,
			      const u8 *status, const u8 *errors)
{
	for (unsigned int i = 0; i < lanes; i++) {
		u8 lane = status[i / 2] >> (i % 2 * 4);
		u16 count = get_unaligned_le16(errors + 2 * i);

		seq_printf(m, "lane%u: clock_recovery=%u equalized=%u symbol_locked=%u symbol_errors=",
			   i, !!(lane & DP_LANE_CR_DONE), !!(lane & DP_LANE_CHANNEL_EQ_DONE),
			   !!(lane & DP_LANE_SYMBOL_LOCKED));
		if (count & DPCD_SYMBOL_ERROR_COUNT_VALID)
			seq_printf(m, "%u\n", count & DPCD_SYMBOL_ERROR_COUNT_MASK);
		else
			seq_puts(m, "not counted\n");
	}
}

int dcp_dp_link_report(struct seq_file *m, struct apple_dcp *dcp)
{
	u8 link[2], alpm_cap, alpm, psr_cap, psr, replay_cap, replay;
	u8 status[DP_LINK_STATUS_SIZE], errors[2 * DPCD_MAX_LANES];
	const struct {
		u32 addr;
		void *buf;
		size_t len;
	} reads[] = {
		{ DP_LINK_BW_SET, link, sizeof(link) },
		{ DP_LANE0_1_STATUS, status, sizeof(status) },
		{ DPCD_SYMBOL_ERROR_COUNT_LANE0, errors, sizeof(errors) },
		{ DP_RECEIVER_ALPM_CAP, &alpm_cap, 1 },
		{ DP_RECEIVER_ALPM_CONFIG, &alpm, 1 },
		{ DP_PSR_SUPPORT, &psr_cap, 1 },
		{ DP_PSR_EN_CFG, &psr, 1 },
		{ DP_PANEL_REPLAY_CAP_SUPPORT, &replay_cap, 1 },
		{ PANEL_REPLAY_CONFIG, &replay, 1 },
	};
	unsigned int lanes;

	for (unsigned int i = 0; i < ARRAY_SIZE(reads); i++) {
		int ret = dcp_dpcd_read(dcp, reads[i].addr, reads[i].buf, reads[i].len);

		if (ret)
			return ret;
	}

	lanes = min(link[1] & DP_LANE_COUNT_MASK, DPCD_MAX_LANES);
	seq_printf(m, "link_bw_set: %#04x\nlanes: %u\n", link[0], lanes);
	dcp_dp_link_lanes(m, lanes, status, errors);
	seq_printf(m, "interlane_aligned: %u\n", !!(status[2] & DP_INTERLANE_ALIGN_DONE));
	seq_printf(m, "alpm: supported=%u auxless=%u enabled=%u\n",
		   !!(alpm_cap & DP_ALPM_CAP), !!(alpm_cap & DP_ALPM_AUX_LESS_CAP),
		   !!(alpm & DP_ALPM_ENABLE));
	seq_printf(m, "psr: version=%u enabled=%u\n", psr_cap, !!(psr & DP_PSR_ENABLE));
	seq_printf(m, "panel_replay: supported=%u enabled=%u\n",
		   !!(replay_cap & DP_PANEL_REPLAY_SUPPORT),
		   !!(replay & DP_PANEL_REPLAY_ENABLE));
	return 0;
}

static int dp_link_show(struct seq_file *m, void *v)
{
	struct apple_connector *connector = m->private;
	struct drm_device *drm = connector->base.dev;
	struct platform_device *pdev;
	struct apple_dcp *dcp;
	int idx, ret;

	if (!drm || !drm_dev_enter(drm, &idx))
		return -ENODEV;

	pdev = READ_ONCE(connector->dcp);
	if (!pdev) {
		ret = -ENODEV;
		goto out_exit;
	}
	get_device(&pdev->dev);
	dcp = platform_get_drvdata(pdev);
	if (!dcp || READ_ONCE(dcp->quiescing)) {
		ret = -ENODEV;
		goto out_put;
	}
	ret = dcp_dp_link_report(m, dcp);

out_put:
	put_device(&pdev->dev);
out_exit:
	drm_dev_exit(idx);
	return ret;
}
DEFINE_SHOW_ATTRIBUTE(dp_link);

void dcp_dp_link_debugfs_init(struct apple_connector *connector, struct dentry *root)
{
	debugfs_create_file("dp_link", 0400, root, connector, &dp_link_fops);
}

#if IS_ENABLED(CONFIG_DRM_APPLE_KUNIT_TEST)
#include "dcp-dp-link-test.c"
#endif
