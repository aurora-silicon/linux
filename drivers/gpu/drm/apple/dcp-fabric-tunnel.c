// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2021 Alyssa Rosenzweig */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mux/driver.h>
#include <linux/of_device.h>
#include <linux/phy/phy.h>
#include <linux/suspend.h>
#include <linux/soc/apple/dcp-v27-sleep.h>
#include <linux/soc/apple/dp-tunnel.h>
#include <linux/workqueue.h>

#include "afk.h"
#include "dcp.h"
#include "dcp-fabric.h"
#include "dcp-fabric-effects.h"
#include "dcp-fabric-internal.h"
#include "dcp-internal.h"
#include "dptx-service.h"
#include "ibootep.h"
#include "iomfb_m4.h"
#include "parser.h"
#include "t8132_ext_drm.h"

static bool tiled_split = true;
module_param(tiled_split, bool, 0644);
MODULE_PARM_DESC(tiled_split,
		 "Drive both halves of a tiled Thunderbolt display (LG UltraFine 5K) on one pipeline, through its two DPTX ports (default: on)");

/* J714s: how long a tunnel's last pipeline is held for its return, in running time */
#define DCP_TB_STICKY_MS	20000

/*
 * Whether @phy's own PLL clocks the DP IN adapters of its USB4 router, so that
 * the tunnel's pixel clock is set through phy_configure(), a property of the
 * PHY: the T6040 ATC PHY (M4 Pro/Max, also on T6041) feeds DP IN 0 and 1 from
 * its AUSPLL. Such a PHY also needs no apple_atc_dp_tunnel_open().
 */
static bool dcp_phy_clocks_tunnel(struct phy *phy)
{
	return phy && of_device_is_compatible(phy->dev.of_node, "apple,t6040-atcphy");
}

/* Start the tunnel pixel clock of DP IN @dpin at link rate code @rate, or stop it (0). */
static int dcp_phy_tunnel_rate(struct phy *phy, unsigned int dpin, u8 rate)
{
	union phy_configure_opts opts = {
		.dp = {
			.set_tunnel_rate = 1,
			.tunnel_dpin = dpin,
			.tunnel_rate = rate,
		},
	};

	return phy_configure(phy, &opts);
}

int dcp_route_clock_rate(struct apple_dcp_typec_route *route,
				struct phy *phy, unsigned int dpin, u8 rate)
{
	bool t8132 = dcp_t8132_ext_hw(route->dcp);
	bool t6030 = dcp_fabric_t6030_xbar();
	const struct apple_atc_dp_ops *atc;
	int ret;

	/*
	 * T6050: DP IN n has the PHY's tunnel clock n + 1, which feeds the
	 * crossbar's pixel clock n + 1. Each clock has its own source.
	 */
	if (dcp_fabric_t6050_xbar()) {
		const struct apple_t6050_dp_ops *ops = apple_t6050_dp_get_ops();

		if (!ops)
			return rate ? -EOPNOTSUPP : 0;
		ret = ops->tunnel_clock(phy, dpin + 1, rate);
		apple_t6050_dp_put_ops();
		if (!ret)
			route->tunnel_rate = rate;
		return ret;
	}

	/* A PHY whose own PLL feeds the DP IN pixel clocks takes the rate itself. */
	if (dcp_phy_clocks_tunnel(phy)) {
		ret = dcp_phy_tunnel_rate(phy, dpin, rate);
		if (!ret)
			route->tunnel_rate = rate;
		return ret;
	}

	/* A T8132 dcpext names its source (2 or 4), as T6030 does. */
	if ((t6030 || t8132) &&
	    (t8132 ? apple_dp_tunnel_t8132_pclk(route->mux_index, dpin) < 0 :
		     dcp_fabric_t6030_pclk(route->mux_index, dpin) < 0))
		return -EOPNOTSUPP;
	atc = apple_atc_dp_get_ops();
	if (!atc)
		return -ENOENT;
	if (t6030 || t8132)
		ret = atc->tunnel_rate_source(phy, route->mux_index, dpin, rate);
	else
		ret = atc->tunnel_rate(phy, dpin, rate);
	apple_atc_dp_put_ops();
	return ret;
}

/*
 * The fabric lock excludes new event admission while a route is retired.
 * Delivery holds tb_event_lock through its RPC, drops tb_lock before the RPC,
 * and never takes the fabric lock. Drain it before changing the route or its binding.
 */
void dcp_tb_events_retire(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp_typec_fabric_lock);
	scoped_guard(mutex, &dcp->tb_event_lock) {
		dcp->tb_events = 0;
		dcp->tb_event_route = NULL;
		dcp->tb_event_generation = 0;
	}
	cancel_work_sync(&dcp->tb_event_work);
}

int dcp_dpxbar_tunnel_select_source(struct mux_control *mux, int state)
{
	const struct apple_dpxbar_ops *ops = apple_dpxbar_get_ops();
	int ret;

	if (!ops)
		return -ENOENT;
	ret = ops->tunnel_select_source(mux, state);
	apple_dpxbar_put_ops();
	return ret;
}

/* The T8142-layout crossbar (one per ATC on T6050) */
static bool dcp_xbar_t8142(struct mux_control *mux)
{
	return mux && of_device_is_compatible(mux->chip->dev.parent->of_node,
					      "apple,t8142-display-crossbar");
}

/* The T6041-layout crossbar (one per ATC on T6040/T6041) */
static bool dcp_xbar_t6041(struct mux_control *mux)
{
	return mux && of_device_is_compatible(mux->chip->dev.parent->of_node,
					      "apple,t6041-display-crossbar");
}

/*
 * Tunnel routes whose crossbar must point the DP IN output at its pipeline
 * before the firmware uses AUX through it, i.e. from DCP's Activate: the T6030
 * 14.7 pipeline on its T602X crossbar (other T602X tunnels keep their order),
 * the T6041 crossbar on every firmware (its runtime-PM path only writes the
 * mux while selected), and firmware 27 on the T8142-layout crossbar. Selecting
 * routes the output only; its clocks follow the link.
 */
static bool dcp_t602x_tunnel_route(struct apple_dcp_typec_route *route)
{
	if (!route || !route->tunnel || !route->active_xbar)
		return false;
	if (dcp_xbar_t6041(route->active_xbar))
		return true;
	if (route->dcp->fw_compat == DCP_FIRMWARE_V_27_0)
		return dcp_xbar_t8142(route->active_xbar);
	return route->dcp->fw_compat == DCP_FIRMWARE_V_14_7 &&
		of_device_is_compatible(route->active_xbar->chip->dev.parent->of_node,
					"apple,t6020-display-crossbar");
}

/*
 * Crossbar connection up/down, looked up at runtime so appledrm does not
 * require the crossbar driver to be built.
 */
int dcp_dpxbar_link(struct mux_control *mux, bool up)
{
	const struct apple_dpxbar_ops *ops = apple_dpxbar_get_ops();
	int ret;

	if (!ops)
		return -ENOENT;
	ret = up ? ops->link_up(mux) : ops->link_down(mux);
	apple_dpxbar_put_ops();
	return ret;
}

int dcp_dpxbar_preselect(struct mux_control *mux, int state)
{
	const struct apple_dpxbar_ops *ops = apple_dpxbar_get_ops();
	int ret;

	if (!ops)
		return -ENOENT;
	ret = ops->preselect(mux, state);
	apple_dpxbar_put_ops();
	return ret;
}

bool dcp_dpxbar_idle_unselected(struct mux_control *mux)
{
	const struct apple_dpxbar_ops *ops = apple_dpxbar_get_ops();
	bool idle;

	if (!ops)
		return false;
	idle = ops->idle_unselected(mux);
	apple_dpxbar_put_ops();
	return idle;
}

/*
 * Thunderbolt DP IN, before DCP hears about the display: point the DP IN
 * output at this pipeline and wake the ATC's DP clock path. The crossbar
 * connection itself still only comes up in dcp_tunnel_crossbar_up(), but an
 * output left at its idle source (dispext0) only suits the pipeline that is
 * dispext0: any other one activates the link, gets no answer from the sink
 * and gives up with DEVICE_NOT_RESPONDING before it ever sets a link rate.
 */
int dcp_tunnel_prepare(struct apple_dcp_typec_route *route,
			      struct mux_control *xbar)
{
	const struct apple_atc_dp_ops *atc;
	struct apple_dcp *dcp = route->dcp;
	bool preselected = false;
	int ret;

	ret = dcp_dpxbar_preselect(xbar, route->mux_index);
	if (!ret) {
		preselected = true;
	} else if (ret != -EOPNOTSUPP && ret != -ENOENT) {
		dev_warn(dcp->dev, "DP tunnel crossbar preselect failed: %d\n", ret);
		return ret;
	}

	/* The clock call starts everything on a PHY that clocks the tunnel. */
	if (dcp_phy_clocks_tunnel(route->phy))
		return 0;
	atc = apple_atc_dp_get_ops();
	if (!atc)
		return 0;
	ret = atc->tunnel_open(route->phy);
	apple_atc_dp_put_ops();
	if (ret && ret != -EOPNOTSUPP) {
		dev_warn(dcp->dev, "DP tunnel PHY open failed: %d\n", ret);
		if (preselected)
			dcp_dpxbar_preselect(xbar, MUX_IDLE_DISCONNECT);
		return ret;
	}
	return 0;
}

/* DP IN adapter handshake through the thunderbolt glue; tb_lock held */
static int dcp_tunnel_dpin_locked(struct apple_dcp *dcp, bool active)
{
	lockdep_assert_held(&dcp->tb_lock);
	/* Only the binding admitted for the route DCP drives is called. */
	if (!dcp->active_typec_route ||
	    !dcp_fabric_callback_valid(dcp->active_typec_route->tunnel_generation,
				       dcp->tb_generation))
		return -ESTALE;
	if (!dcp->tb_dpin_set_active)
		return -ENODEV;
	return dcp->tb_dpin_set_active(dcp->tb_dpin_ctx, active);
}

/*
 * Thunderbolt DP IN, from DCP's DidChangeLinkConfiguration once a link rate
 * is set: bring the crossbar connection up (FIFO/PCLK/ATC enables) now that
 * the tunnel pixel clock runs, and re-assert the DP IN adapter's
 * DPTX_INACTIVE=0 afterwards. The first time this is the mux selection; after
 * a re-link only the clocks are brought back (the mux selection and the ATC
 * output enable are kept, see dcp_tunnel_crossbar_down()).
 * Runs inside a DCP apcall: only tb_lock, which nobody holds across a DCP call.
 */
static int dcp_tunnel_split_up_locked(struct apple_dcp *dcp)
{
	int ret;

	lockdep_assert_held(&dcp->tb_lock);
	if (!dcp->split.active || !dcp->split.generation || !dcp->split.xbar)
		return -ENODEV;
	if (!dcp->split.clock_ok) {
		dev_warn(dcp->dev, "tiled: no DP tunnel pixel clock, dpin1 crossbar left down\n");
		return -EIO;
	}
	if (!dcp->split.xbar_up) {
		/* never block a DCP call on the mux semaphore */
		ret = mux_control_try_select(dcp->split.xbar, dcp->split.mux_state);
		if (!ret)
			dcp->split.xbar_up = true;
		/*
		 * T6041 DP IN selection reserves and routes the mux only, so
		 * the first link up also enables the connection clocks.
		 */
		if (!ret && dcp_xbar_t6041(dcp->split.xbar))
			ret = dcp_dpxbar_link(dcp->split.xbar, true);
	} else {
		ret = dcp_dpxbar_link(dcp->split.xbar, true);
	}
	if (ret) {
		dev_warn(dcp->dev, "tiled: dpin1 crossbar up failed: %d\n", ret);
		return ret;
	}
	if (!dcp->split.set_active)
		return -ENODEV;
	return dcp->split.set_active(dcp->split.binding, true);
}

static int dcp_t8132_tunnel_route_xbar(struct apple_dcp *dcp,
				       struct apple_dcp_typec_route *route);

/*
 * A T8132 dcpext with a timed-out teardown call outstanding: link callbacks
 * now are the late ones of the released display, not this tunnel's, see
 * dcp_dptx_release_locked(). The firmware makes them before it answers the
 * call. On the M4 backend, until its compact calls are answered, and the
 * next connect waits for that; on firmware 27, while the port is held for
 * the answer, which only that answer ends (dcp_t8132_settle_locked()).
 */
static bool dcp_t8132_late_release(struct apple_dcp *dcp, const char *what)
{
	if (!READ_ONCE(dcp->t8132_release_late))
		return false;
	if (dcp_is_t8132_ext(dcp) &&
	    (!dcp->dptxep || !afk_compact_orphans_pending(dcp->dptxep)))
		return false;
	dev_dbg(dcp->dev, "firmware %s belongs to an earlier release\n",
		what);
	return true;
}

/* As dcp_t8132_late_release(), for the DPTX link reports (dptxep.c). */
bool dcp_t8132_link_report_late(struct apple_dcp *dcp, const char *what)
{
	return dcp_t8132_ext_hw(dcp) && dcp_t8132_late_release(dcp, what);
}

/*
 * T8132: as a link (re)configuration or its end takes the crossbar link
 * down: DP IN inactive, link down, DP IN active again, so the firmware keeps
 * its AUX path while it trains again. tb_lock held.
 */
static int dcp_t8132_crossbar_down_locked(struct apple_dcp *dcp,
					  struct apple_dcp_typec_route *route,
					  const char *why)
{
	int inactive, ret, active;

	lockdep_assert_held(&dcp->tb_lock);
	inactive = dcp_tunnel_dpin_locked(dcp, false);
	ret = dcp_dpxbar_link(route->active_xbar, false);
	active = dcp_tunnel_dpin_locked(dcp, true);
	dev_dbg(dcp->dev, "%s: DP IN dpin%u inactive %d, crossbar link-down %d, DP IN active again %d\n",
		why, route->tunnel_dpin, inactive, ret, active);
	return ret ?: inactive ?: active;
}

/*
 * T8132 DidChangeLinkConfiguration. The output is routed at Activate; bring
 * its link up (clock gates, PCLK selects and enables in the route's dpxbar, its
 * ATC domain held since the selection), once the tunnel pixel clock runs, then
 * the DP IN active again.
 */
static int dcp_t8132_crossbar_up_locked(struct apple_dcp *dcp, u32 unit)
{
	struct apple_dcp_typec_route *route = dcp->active_typec_route;
	int ret;

	lockdep_assert_held(&dcp->tb_lock);
	if (unit)
		return -EOPNOTSUPP;
	if (dcp_t8132_late_release(dcp, "DidChangeLinkConfiguration"))
		return -EBUSY;
	if (!route || !route->tunnel || !route->active_xbar || route->deactivate_xbar_done)
		return -ENODEV;
	if (!dcp_fabric_callback_valid(route->tunnel_generation, dcp->tb_generation))
		return -ESTALE;
	if (!dcp->tb_clock_ok) {
		dev_warn(dcp->dev, "crossbar link-up refused: no tunnel pixel clock\n");
		return -EIO;
	}
	ret = dcp_t8132_tunnel_route_xbar(dcp, route);
	if (!ret)
		ret = dcp_dpxbar_link(route->active_xbar, true);
	if (ret) {
		dev_warn(dcp->dev, "crossbar dpin%u link-up (source %u) failed: %d\n",
			 route->tunnel_dpin, route->mux_index, ret);
		return ret;
	}
	/*
	 * The T602X-map crossbar reports no link state to wait for
	 * (apple_dpxbar_link_up() only sets its enables). As after the
	 * T8142-layout crossbar's link-up (dcp_tunnel_crossbar_up()), the
	 * DP IN is set active again 5-6 ms later: the interval the T8132
	 * tunnel has run with on both firmware backends. A shorter one has
	 * not been measured.
	 */
	usleep_range(5000, 6000);
	ret = dcp_tunnel_dpin_locked(dcp, true);
	if (ret)
		dev_warn(dcp->dev, "DP IN dpin%u not active after link-up: %d\n",
			 route->tunnel_dpin, ret);
	return ret;
}

/*
 * The T8142-layout crossbar takes the pixel clock and coding of an output
 * before its link comes up: the tunnel's own clock, DP IN n + 1. A running
 * link keeps its configuration.
 */
static int dcp_tunnel_xbar_configure(struct apple_dcp_typec_route *route)
{
	const struct apple_dpxbar_ops *ops;
	int ret;

	if (!dcp_xbar_t8142(route->active_xbar))
		return 0;
	ops = apple_dpxbar_get_ops();
	if (!ops)
		return -ENODEV;
	ret = ops->link_configure(route->active_xbar, route->tunnel_dpin + 1,
				  route->tunnel_rate == 0x81 || route->tunnel_rate == 0x82);
	apple_dpxbar_put_ops();
	return ret == -EBUSY ? 0 : ret;
}

int dcp_tunnel_crossbar_up(struct apple_dcp *dcp, u32 unit)
{
	struct apple_dcp_typec_route *route;
	int ret;

	guard(mutex)(&dcp->tb_lock);
	if (dcp_t8132_ext_hw(dcp))
		return dcp_t8132_crossbar_up_locked(dcp, unit);
	if (unit)
		return dcp_tunnel_split_up_locked(dcp);
	route = dcp->active_typec_route;
	if (!route || !route->tunnel || !route->active_xbar ||
	    route->deactivate_xbar_done)
		return -ENODEV;
	if (!dcp_fabric_callback_valid(route->tunnel_generation, dcp->tb_generation))
		return -ESTALE;
	if (!dcp->tb_clock_ok) {
		dev_warn(dcp->dev, "no DP tunnel pixel clock, crossbar left down\n");
		return -EIO;
	}
	if (!route->xbar_up) {
		/* never block a DCP call on the mux semaphore */
		ret = mux_control_try_select(route->active_xbar, route->mux_index);
		if (!ret)
			route->xbar_up = true;
		/*
		 * T602X, T6041 and T8142 DP IN selection reserves and routes
		 * the mux only, so the first link up also enables the
		 * connection: without this its clocks stay off until a
		 * retrain, and a mode set that keeps the trained link (5K on
		 * 26.6) never gets any video.
		 */
		if (!ret && dcp_t602x_tunnel_route(route)) {
			ret = dcp_tunnel_xbar_configure(route);
			if (!ret)
				ret = dcp_dpxbar_link(route->active_xbar, true);
		}
	} else {
		ret = dcp_tunnel_xbar_configure(route);
		if (!ret)
			ret = dcp_dpxbar_link(route->active_xbar, true);
	}
	if (ret) {
		dev_warn(dcp->dev, "DP tunnel crossbar up failed: %d\n", ret);
		return ret;
	}
	/* T8142 layout: let the connection settle before the DP IN takes it. */
	if (dcp_xbar_t8142(route->active_xbar))
		usleep_range(5000, 6000);
	return dcp_tunnel_dpin_locked(dcp, true);
}

/*
 * Thunderbolt DP IN, from DCP's WillChangeLinkConfiguration on an established
 * link: DP IN inactive, crossbar clocks down (mux selection and ATC output
 * enable kept). DP IN goes active again in dcp_tunnel_crossbar_up().
 */
int dcp_tunnel_crossbar_down(struct apple_dcp *dcp, u32 unit)
{
	struct apple_dcp_typec_route *route;
	int ret;

	guard(mutex)(&dcp->tb_lock);
	/* A T8132 dcpext has no second tile. */
	if (dcp_t8132_ext_hw(dcp) &&
	    (unit || dcp_t8132_late_release(dcp, "WillChangeLinkConfiguration")))
		return 0;
	if (unit) {
		if (!dcp->split.active || !dcp->split.xbar_up)
			return 0;
		if (dcp->split.set_active)
			dcp->split.set_active(dcp->split.binding, false);
		return dcp_dpxbar_link(dcp->split.xbar, false);
	}
	route = dcp->active_typec_route;
	if (!route || !route->tunnel || !route->xbar_up)
		return 0;
	if (!dcp_fabric_callback_valid(route->tunnel_generation, dcp->tb_generation))
		return -ESTALE;
	if (dcp_t8132_ext_hw(dcp))
		return dcp_t8132_crossbar_down_locked(dcp, route, "WillChangeLinkConfiguration");
	dcp_tunnel_dpin_locked(dcp, false);
	ret = dcp_dpxbar_link(route->active_xbar, false);
	/*
	 * T8142 layout (T6050): the DP IN goes active again at once, so its
	 * AUX path is there while DCP trains the new link configuration.
	 */
	if (dcp_xbar_t8142(route->active_xbar))
		dcp_tunnel_dpin_locked(dcp, true);
	return ret;
}

/*
 * T6030 routes a direct DP PHY output of its crossbar on select and clocks
 * it only while a link runs, as it does its DP IN outputs. From DCP's link
 * configuration calls: clocks up once a link is configured at a nonzero
 * rate, down before the rate changes and when DCP deactivates the port.
 * The output is the borrowed Type-C route's, or the fixed route's. Other
 * SoCs clock it at select. Runs inside a DCP apcall: only tb_lock.
 */
static int dcp_direct_crossbar_link_t6050(struct apple_dcp *dcp, bool up)
{
	const struct apple_t6050_dp_ops *phy_ops;
	const struct apple_dpxbar_ops *ops;
	struct mux_control *xbar;
	unsigned int pclk;
	bool uhbr;
	int ret;

	guard(mutex)(&dcp->tb_lock);
	/* A borrowed Type-C route has its own mux; xbar remains the fixed
	 * output's mux (or NULL on a Type-C-only pipeline). */
	xbar = dcp->active_typec_route ?
		dcp->active_typec_route->active_xbar : dcp->xbar;
	/*
	 * T8142's Type-C PHYs are of the T8122 generation and have no link
	 * report: they always drive PCLK1 with 8b/10b coding (as on the J704).
	 */
	if (dcp_t8142_ext(dcp)) {
		if (dcp->dptx_tunnel || !xbar)
			return 0;
		if (!up)
			return dcp_dpxbar_link(xbar, false);
		ops = apple_dpxbar_get_ops();
		if (!ops)
			return -ENODEV;
		ret = ops->link_configure(xbar, 1, false);
		apple_dpxbar_put_ops();
		/* A link that is already up keeps its configuration. */
		if (ret == -EBUSY)
			return 0;
		return ret ? ret : dcp_dpxbar_link(xbar, true);
	}
	if (dcp->dptx_tunnel || !dcp->phy || !xbar)
		return 0;
	phy_ops = apple_t6050_dp_get_ops();
	if (!phy_ops)
		return dcp->fw_compat == DCP_FIRMWARE_V_27_0 ? -ENODEV : 0;
	ret = phy_ops->link_config(dcp->phy, &pclk, &uhbr);
	apple_t6050_dp_put_ops();
	if (ret == -EOPNOTSUPP)
		return 0;
	if (!up && ret == -ENOLINK)
		ret = 0;
	if (ret)
		return ret;
	if (!up)
		return dcp_dpxbar_link(xbar, false);
	ops = apple_dpxbar_get_ops();
	if (!ops)
		return -ENODEV;
	ret = ops->link_configure(xbar, pclk, uhbr);
	apple_dpxbar_put_ops();
	return ret ? ret : dcp_dpxbar_link(xbar, true);
}

/*
 * Does this pipe's direct Type-C route end on a crossbar output that only
 * routes on select and runs its clocks with the link? The crossbar says so
 * (apple_dpxbar_clocks_on_link()). An output whose clocks were brought up
 * that way is taken down the same way.
 */
static bool dcp_typec_xbar_clocks_on_link(struct apple_dcp *dcp)
{
	const struct apple_dpxbar_ops *ops;
	struct apple_dcp_typec_route *route;
	struct mux_control *xbar = NULL;
	bool ret;

	guard(mutex)(&dcp->tb_lock);
	if (dcp->direct_xbar_up)
		return true;
	route = dcp->active_typec_route;
	if (route && !route->tunnel)
		xbar = route->active_xbar ?: route->xbar;
	else if (!route && dcp->fixed_route_selected)
		xbar = dcp->fixed_xbar;
	if (!xbar)
		return false;
	ops = apple_dpxbar_get_ops();
	if (!ops)
		return false;
	ret = ops->clocks_on_link(xbar);
	apple_dpxbar_put_ops();
	return ret;
}

int dcp_direct_crossbar_link(struct apple_dcp *dcp, bool up)
{
	struct apple_dcp_typec_route *route;
	struct mux_control *xbar = NULL;
	bool on_link = false;
	int ret;

	/*
	 * Firmware 27 drives fixed DP PHYs through the T6050 path below, which
	 * does nothing for a Type-C route: one on a crossbar whose clocks follow
	 * the link (the M4 Air's dcpexts on 27.2) must have its output brought up
	 * with the link here, as on T6030 and the M4 26.6.2 dcpext.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_27_0 && !dcp_t6041_ext_v27(dcp)) {
		on_link = dcp_typec_xbar_clocks_on_link(dcp);
		if (!on_link)
			return dcp_direct_crossbar_link_t6050(dcp, up);
	}
	/*
	 * On T6030, a T6041 firmware-27 dcpext, a T8132 dcpext and the selected
	 * native26 pipeline, selecting a crossbar output only routes it;
	 * link-up enables clocks.
	 */
	if (!on_link && !dcp_fabric_t6030_xbar() &&
	    !dcp_t6041_ext_v27(dcp) &&
	    !dcp_t8132_ext_hw(dcp) && !dcp_is_ext26(dcp))
		return 0;
	guard(mutex)(&dcp->tb_lock);
	route = dcp->active_typec_route;
	if (route && !route->tunnel && route->selected)
		xbar = route->active_xbar ?: route->xbar;
	else if (!route && dcp->fixed_route_selected)
		xbar = dcp->fixed_xbar;
	/* A deselected output went idle, and its clocks with it. */
	if (dcp->direct_xbar_up && dcp->direct_xbar_up != xbar)
		dcp->direct_xbar_up = NULL;
	if (!xbar || (!!dcp->direct_xbar_up == up && (up || !dcp_is_ext26(dcp))))
		return 0;
	ret = dcp_dpxbar_link(xbar, up);
	if (ret) {
		dev_warn(dcp->dev, "DP crossbar output %s failed: %d\n", up ? "up" : "down", ret);
		/* Only a running output can be taken down again. */
		if (up)
			return ret;
	}
	dcp->direct_xbar_up = up ? xbar : NULL;
	return ret;
}

/*
 * Thunderbolt DP IN, from DCP's SetLinkRate: start (rate != 0) or stop the
 * tunnel pixel clock. A stopped clock also takes the crossbar connection down.
 */
int dcp_tunnel_set_rate(struct apple_dcp *dcp, struct phy *phy, u32 unit,
			u32 link_rate)
{
	struct apple_dcp_typec_route *route;
	bool refused;
	int ret;

	guard(mutex)(&dcp->tb_lock);
	if (!dcp->dptx_tunnel)
		return -ENODEV;
	route = dcp->active_typec_route;
	if (!route)
		return -ENODEV;
	if (!dcp_fabric_callback_valid(route->tunnel_generation, dcp->tb_generation))
		return -ESTALE;
	/*
	 * T8132: the clock of the route's own DP IN, from its own source; no
	 * second tile. Rate 0 takes the crossbar link down first.
	 */
	if (dcp_t8132_ext_hw(dcp)) {
		if (dcp_t8132_late_release(dcp, "SetLinkRate"))
			return -EBUSY;
		if (unit || dcp->dptx_dfp_port != 1 + route->tunnel_dpin ||
		    apple_dp_tunnel_t8132_pclk(route->mux_index, route->tunnel_dpin) < 0) {
			dev_warn(dcp->dev, "SetLinkRate 0x%x on unit %u, DFP port %u, dpin%u: no clock for it\n",
				 link_rate, unit, dcp->dptx_dfp_port, route->tunnel_dpin);
			return -EOPNOTSUPP;
		}
		if (!link_rate && route->xbar_up)
			dcp_t8132_crossbar_down_locked(dcp, route, "SetLinkRate 0");
		ret = dcp_route_clock_rate(route, phy, route->tunnel_dpin, link_rate);
		dcp->tb_clock_ok = !ret && link_rate;
		if (ret)
			dev_warn(dcp->dev, "tunnel pixel clock dpin%u (source %u) rate 0x%x: %d: the display cannot show\n",
				 route->tunnel_dpin, route->mux_index, link_rate, ret);
		/*
		 * The firmware is told the rate is set, as on every path but
		 * T6030 14.7: the crossbar link then stays down, and the output
		 * reads as unusable until a nonzero rate is taken again. Its
		 * connector hears of real changes only: the M4 backend's
		 * (t8132_ext_drm.c); a firmware-27 pipe's DRM connector
		 * follows the firmware's own hotplug.
		 */
		refused = dcp_fabric_clock_refused(READ_ONCE(dcp->tb_clock_refused),
						   link_rate, ret);
		if (refused != READ_ONCE(dcp->tb_clock_refused)) {
			WRITE_ONCE(dcp->tb_clock_refused, refused);
			if (dcp_is_t8132_ext(dcp))
				t8132_ext_drm_hotplug(dcp->dev);
		}
		return ret;
	}
	if (dcp_fabric_t6030_xbar() &&
	    (unit || dcp->dptx_dfp_port != 1 + route->tunnel_dpin ||
	     apple_dp_tunnel_t6030_pclk(route->mux_index,
				      route->tunnel_dpin) < 0))
		return -EOPNOTSUPP;
	if (unit) {
		/* Each DP IN owns a reference, including on a shared clock. */
		ret = 0;
		if (!dcp->split.active || !dcp->split.generation) {
			ret = -ENODEV;
		} else {
			if (!link_rate && dcp->split.xbar_up)
				dcp_dpxbar_link(dcp->split.xbar, false);
			ret = dcp_route_clock_rate(route, phy, 1, link_rate);
			if (!ret)
				dcp->split.clock_held = !!link_rate;
		}
		dcp->split.clock_ok = !ret && link_rate;
		if (ret)
			dev_warn(dcp->dev, "tiled: dpin1 pixel clock (rate 0x%x) failed: %d\n",
				 link_rate, ret);
		return ret;
	}
	if (!link_rate && route->xbar_up)
		dcp_dpxbar_link(route->active_xbar, false);
	ret = dcp_route_clock_rate(route, phy, route->tunnel_dpin, link_rate);
	dcp->tb_clock_ok = !ret && link_rate;
	if (ret == -EOPNOTSUPP)
		dev_warn(dcp->dev, "no DP tunnel pixel clock on dpin%u: link rate 0x%x refused\n",
			 route->tunnel_dpin, link_rate);
	else if (ret)
		dev_warn(dcp->dev, "DP tunnel pixel clock (rate 0x%x) failed: %d\n",
			 link_rate, ret);
	return ret;
}

/*
 * T8132: route the DP IN's crossbar output to this dcpext before the DP IN
 * handshake: the T602X crossbar must point a DP IN at its source before the
 * firmware can do AUX, and neither T8132 source (2, 4) is the crossbar's reset
 * value. The selection holds the ATC domain and writes the mux register only
 * (dpxbar +0x30); no clock is enabled. The route's deactivation deselects it.
 */
static int dcp_t8132_tunnel_route_xbar(struct apple_dcp *dcp,
				       struct apple_dcp_typec_route *route)
{
	int ret;

	lockdep_assert_held(&dcp->tb_lock);
	if (route->xbar_up || !route->active_xbar || route->deactivate_xbar_done)
		return 0;
	/* never block a DCP call on the mux semaphore */
	ret = mux_control_try_select(route->active_xbar, route->mux_index);
	dev_dbg(dcp->dev, "crossbar dpin%u output routed to source %u: %d\n",
		route->tunnel_dpin, route->mux_index, ret);
	if (!ret)
		route->xbar_up = true;
	return ret;
}

/* Thunderbolt DP IN: DCP Activate/Deactivate */
int dcp_tunnel_dpin_activate(struct apple_dcp *dcp, u32 unit, bool active)
{
	struct apple_dcp_typec_route *route;
	bool t8132 = dcp_t8132_ext_hw(dcp);
	int ret;

	guard(mutex)(&dcp->tb_lock);
	if (!dcp->dptx_tunnel)
		return 0;
	/*
	 * A T8132 dcpext with a timed-out teardown call outstanding: this is
	 * the late answer of the released display, not of this tunnel's, see
	 * dcp_dptx_release_locked().
	 */
	if (t8132 && dcp_t8132_late_release(dcp, active ? "DPTX Activate" : "DPTX Deactivate"))
		return active ? -EBUSY : 0;
	if (unit) {
		if (!dcp->split.active || !dcp->split.generation || !dcp->split.set_active)
			return 0;
		if (active && dcp_xbar_t6041(dcp->split.xbar) &&
		    !dcp->split.xbar_up) {
			ret = mux_control_try_select(dcp->split.xbar,
						     dcp->split.mux_state);
			if (ret)
				return ret;
			dcp->split.xbar_up = true;
		}
		return dcp->split.set_active(dcp->split.binding, active);
	}
	/* Route the upstream engine before firmware begins AUX negotiation.
	 * Selecting a T602X or T8142-layout DP IN output does not enable its
	 * clocks; DidChange does that later.
	 */
	route = dcp->active_typec_route;
	if (!route || !dcp_fabric_callback_valid(route->tunnel_generation, dcp->tb_generation))
		return -ESTALE;
	if (active && dcp_t602x_tunnel_route(route)) {
		if (!route->xbar_up) {
			ret = mux_control_try_select(route->active_xbar, route->mux_index);
			if (ret)
				return ret;
			route->xbar_up = true;
		}
	}
	if (active && t8132) {
		ret = dcp_t8132_tunnel_route_xbar(dcp, route);
		if (ret)
			return ret;
	}
	ret = dcp_tunnel_dpin_locked(dcp, active);
	/*
	 * A Deactivate after the tunnel went finds its DP IN idled by the
	 * tunnel's teardown already (-ESTALE): routine on every unplug.
	 */
	if (t8132 && ret && !active && ret == -ESTALE)
		dev_dbg(dcp->dev, "DPTX Deactivate: DP IN dpin%u already idled by its tunnel's teardown\n",
			route->tunnel_dpin);
	else if (t8132 && ret)
		dev_warn(dcp->dev, "DPTX %s: DP IN dpin%u handshake failed: %d\n",
			 active ? "Activate" : "Deactivate", route->tunnel_dpin, ret);
	return ret;
}

/*
 * Thunderbolt DP tunnels: the host router's DP IN adapters sit behind the
 * crossbar's dpin0/dpin1 outputs of the port's ATC. When the Thunderbolt
 * connection manager has set up a tunnel from one of them, route a free
 * display pipeline there and tell DCP a display is attached, so it trains
 * the link (and completes DPRX) through the tunnel.
 */
bool dcp_tb_services_ready(struct apple_dcp *dcp)
{
	/*
	 * An adopted T8132 dcpext, once its IOMFB session is up. The
	 * acquire pairs with the DPTX RemotePort publication, as below.
	 */
	if (dcp_is_t8132_ext(dcp))
		return iomfb_m4_external_ready(dcp) &&
		       (dcp->v26_6 ? iomfb_m4_ext_route_ready(dcp) :
			/* Pairs with the DPTX RemotePort publication. */
			smp_load_acquire(&dcp->dptxport[0].enabled));
	if (!dcp->external || dcp->fw_compat != DCP_FIRMWARE_V_14_7)
		return true;
	/* A native processor starts for the tunnel; the tunnel retries meanwhile. */
	if (dcp->external_native)
		return iomfb_v14_7_external_ready(dcp);
	/* Pairs with DPTX RemotePort publication before tunnel acquisition. */
	return smp_load_acquire(&dcp->dptxport[0].enabled) && ibootep_is_ready(dcp);
}

struct dcp_tb_attach_context {
	u64 generation;
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route **slot;
	struct apple_dcp_typec_route *best;
	struct apple_dcp_typec_route *planned;
	struct mux_control *ctl;
	unsigned int dpin;
	bool active;
	bool standby_hold;
	int (*set_active)(void *binding, bool active);
	void *binding;
};

static void dcp_tb_off_unplug_flush_locked(struct dcp_tb_off_unplug *hold,
					   bool notify)
{
	struct apple_dcp_typec_route *route = hold->route;
	struct apple_connector *connector = hold->connector;
	struct dcp_display_mode *modes = hold->modes;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (!route)
		return;
	hold->route = NULL;
	hold->connector = NULL;
	hold->modes = NULL;
	hold->nr_modes = 0;
	cancel_delayed_work(&hold->wq);
	kfree(modes);

	/*
	 * Only clear typec_crtc_off if the pipeline is still unowned; another
	 * route taking it owns its own CRTC state.
	 */
	if (route->dcp && !READ_ONCE(route->dcp->active_typec_route))
		WRITE_ONCE(route->dcp->typec_crtc_off, false);
	if (notify && connector) {
		if (route->dcp)
			dev_info(route->dcp->dev,
				 "Thunderbolt display unplugged while its CRTC was off\n");
		disconnected_hpd_event(connector);
		apple_connector_queue_release_crtc(connector);
	}
}

void dcp_tb_off_unplug_work(struct work_struct *work)
{
	struct dcp_tb_off_unplug *hold =
		container_of(to_delayed_work(work), struct dcp_tb_off_unplug, wq);

	guard(mutex)(&dcp_typec_fabric_lock);
	if (!hold->route)
		return;
	if (time_before(jiffies, hold->deadline)) {
		mod_delayed_work(system_freezable_wq, &hold->wq,
				 hold->deadline - jiffies);
		return;
	}
	dcp_tb_off_unplug_flush_locked(hold, true);
}

void dcp_tb_off_unplug_evict_locked(struct apple_dcp *dcp,
				    struct apple_dcp_typec_route *incoming_tunnel,
				    struct apple_connector *incoming_connector)
{
	struct apple_dcp_typec_port *port;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	list_for_each_entry(port, &dcp_typec_ports, link) {
		for (unsigned int i = 0; i < ARRAY_SIZE(port->tb_off); i++) {
			struct dcp_tb_off_unplug *hold = &port->tb_off[i];

			if (!hold->route)
				continue;
			if (incoming_tunnel && hold->route == incoming_tunnel &&
			    hold->connector == incoming_connector)
				continue;
			if (hold->route->dcp == dcp ||
			    (incoming_connector && hold->connector == incoming_connector))
				dcp_tb_off_unplug_flush_locked(hold, true);
		}
	}
}

void dcp_tb_off_unplug_drop_route_locked(struct apple_dcp_typec_port *port,
					 struct apple_dcp_typec_route *route)
{
	lockdep_assert_held(&dcp_typec_fabric_lock);
	for (unsigned int i = 0; i < ARRAY_SIZE(port->tb_off); i++)
		if (port->tb_off[i].route == route)
			dcp_tb_off_unplug_flush_locked(&port->tb_off[i], false);
}

void dcp_tb_off_unplug_disable_sync(struct apple_dcp_typec_port *port)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(port->tb_off); i++)
		disable_delayed_work_sync(&port->tb_off[i].wq);
}

static bool dcp_tb_off_unplug_eligible(struct apple_dcp *dcp,
				       struct apple_connector *connector)
{
	if (READ_ONCE(dcp_fabric_sleeping) ||
	    pm_suspend_target_state != PM_SUSPEND_ON)
		return false;
	if (dcp_is_retained_external(dcp) || dcp_is_t8132_ext(dcp))
		return false;
	if (!READ_ONCE(dcp->typec_crtc_off) ||
	    !READ_ONCE(dcp->typec_cable_connected))
		return false;
	if (!connector || READ_ONCE(dcp->connector) != connector ||
	    !READ_ONCE(connector->connected))
		return false;
	if (dcp->hdmi_hpd && !READ_ONCE(dcp->hdmi_yielded) &&
	    gpiod_get_value_cansleep(dcp->hdmi_hpd))
		return false;
	return true;
}

static void dcp_tb_off_unplug_arm_locked(struct apple_dcp_typec_port *port,
					 unsigned int slot_idx,
					 struct apple_dcp_typec_route *route,
					 struct apple_connector *connector,
					 struct dcp_display_mode *modes,
					 unsigned int nr_modes)
{
	struct dcp_tb_off_unplug *hold;
	unsigned long delay = msecs_to_jiffies(DCP_TB_OFF_UNPLUG_MS);

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (WARN_ON_ONCE(slot_idx >= ARRAY_SIZE(port->tb_off))) {
		kfree(modes);
		WRITE_ONCE(route->dcp->typec_crtc_off, false);
		disconnected_hpd_event(connector);
		apple_connector_queue_release_crtc(connector);
		return;
	}
	hold = &port->tb_off[slot_idx];
	if (hold->route)
		dcp_tb_off_unplug_flush_locked(hold, true);
	hold->port = port;
	hold->route = route;
	hold->connector = connector;
	hold->modes = modes;
	hold->nr_modes = nr_modes;
	hold->deadline = jiffies + delay;
	dev_dbg(route->dcp->dev,
		"holding unplug of powered-off Thunderbolt output\n");
	mod_delayed_work(system_freezable_wq, &hold->wq, delay);
}

static struct dcp_tb_off_unplug *
dcp_tb_off_unplug_match_locked(struct apple_dcp_typec_port *port,
			       struct apple_dcp_typec_route *route,
			       unsigned int slot_idx)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(port->tb_off); i++)
		if (port->tb_off[i].route == route)
			return &port->tb_off[i];
	if (slot_idx < ARRAY_SIZE(port->tb_off) && port->tb_off[slot_idx].route)
		return &port->tb_off[slot_idx];
	return NULL;
}

static bool dcp_tb_off_unplug_claim_locked(struct apple_dcp_typec_port *port,
					   struct apple_dcp_typec_route *best,
					   unsigned int slot_idx,
					   unsigned int dpin)
{
	struct dcp_tb_off_unplug *hold =
		dcp_tb_off_unplug_match_locked(port, best, slot_idx);
	struct apple_dcp *dcp = best->dcp;
	struct apple_dcp_typec_route *held_route;
	struct apple_connector *held_con;
	struct dcp_display_mode *modes;
	unsigned int nr_modes;

	if (!hold)
		return false;

	held_route = hold->route;
	held_con = hold->connector;
	modes = hold->modes;
	nr_modes = hold->nr_modes;
	hold->route = NULL;
	hold->connector = NULL;
	hold->modes = NULL;
	hold->nr_modes = 0;
	cancel_delayed_work(&hold->wq);

	if (held_route == best && held_con &&
	    held_con == dcp->typec_connector &&
	    READ_ONCE(dcp->typec_crtc_off)) {
		dcp_modes_adopt(dcp, held_con, dcp_modes_transfer_begin(dcp),
				modes, nr_modes);
		WRITE_ONCE(held_con->connected, true);
		dev_info(dcp->dev,
			 "DP tunnel dpin%u returned while its CRTC was off\n",
			 dpin);
		return true;
	}

	kfree(modes);
	if (held_route != best && held_route->dcp &&
	    !READ_ONCE(held_route->dcp->active_typec_route))
		WRITE_ONCE(held_route->dcp->typec_crtc_off, false);
	if (held_con && held_con != dcp->typec_connector) {
		disconnected_hpd_event(held_con);
		apple_connector_queue_release_crtc(held_con);
	}
	return false;
}

/* The crossbar control feeding DP IN @dpin of @route's port to its pipeline */
struct mux_control *
dcp_typec_tunnel_ctl(struct apple_dcp_typec_route *route, unsigned int dpin)
{
	if (dpin >= DCP_FABRIC_DPIN_MAX || (dcp_route_tunnel_clock_blocked(route) & BIT(dpin)))
		return NULL;
	if (route->dpin[dpin])
		return route->dpin[dpin];
	/* Legacy DT ABI: unnamed DPIN controls share the DP-alt chip. */
	if (route->xbar != &route->xbar->chip->mux[0] ||
	    route->xbar->chip->controllers < 3 ||
	    route->xbar->chip->controllers < 2 + dpin)
		return NULL;
	return &route->xbar->chip->mux[1 + dpin];
}

static int dcp_tb_candidate(void *data)
{
	struct dcp_tb_attach_context *ctx = data;
	struct apple_dcp_typec_port *port = ctx->port;
	struct apple_dcp_typec_route *best, *planned = NULL;
	struct mux_control *ctl;
	unsigned int dpin = ctx->dpin;
	/*
	 * The stream picks the pairing order's connector and CRTC mask. Only
	 * the dual-stream policy reads them, which fixed-CRTC machines, the
	 * ones with per-DP IN owner slots, never run (see
	 * dcp_typec_ordered_dual_stream()).
	 */
	unsigned int stream = dcp_fabric_dpin_slot(dpin);
	bool ordered, lent_active;
	int ret;

	/*
	 * Until a compositor owns the display, the pairing pass decides where
	 * the stream goes, moving direct DP-alt routes out of its way, and
	 * whether it gets a pipeline at all.
	 */
	ordered = dcp_typec_keep_order();
	if (ordered)
		planned = dcp_typec_rebalance_locked(port, stream);
	ctx->planned = planned;

	/*
	 * A tunnel that comes back goes back to its last pipeline while that is held for it
	 * (DCP_TB_STICKY_MS of running time from its teardown), and waits for it to be free and
	 * ready meanwhile, rather than take another: after a deep sleep the dock's dpin0 came back
	 * first, took the pipeline of a DP-alt display on another port, and both displays came
	 * back on other connectors. Not for one lent to another display meanwhile, which would
	 * lose its fast mode while other pipelines may be free.
	 */
	if (port->tb_last[stream] && dcp_peer_lent_v27(port->tb_last[stream]->dcp, &lent_active))
		port->tb_last[stream] = NULL;
	if (!ordered && port->tb_last[stream] && time_before(jiffies, port->tb_last_until[stream])) {
		struct dcp_fabric_policy policy = {
			.dual_stream = dcp_typec_ordered_dual_stream(),
			.follow = dcp_typec_port_follows(port),
			.hybrid_first = dcp_typec_hybrid_first(),
		};
		struct apple_dcp_typec_route *last = port->tb_last[stream];
		bool connector_present = stream ? !!port->secondary_connector :
						  !!port->connector;
		struct dcp_fabric_route *chosen;

		dcp_fabric_snapshot_port(port, true);
		chosen = dcp_fabric_tunnel_candidate(&port->core, &policy, &last->core, true, dpin,
						     connector_present, &ret);
		best = dcp_fabric_real_route(chosen);
		if (best) {
			ctl = dcp_typec_tunnel_ctl(best, dpin);
			if (ctl) {
				dev_info(best->dcp->dev, "DP tunnel dpin%u back on its last pipeline\n",
					 dpin);
				ctx->best = best;
				ctx->ctl = ctl;
				return 0;
			}
		} else if (ret == -EAGAIN || ret == -EBUSY) {
			dev_dbg(last->dcp->dev, "DP tunnel dpin%u waits for its last pipeline: %d\n",
				dpin, ret);
			return -EAGAIN;
		}
		port->tb_last[stream] = NULL;
	}

	{
		struct dcp_fabric_policy policy = {
			.dual_stream = dcp_typec_ordered_dual_stream(),
			.follow = dcp_typec_port_follows(port),
			.hybrid_first = dcp_typec_hybrid_first(),
		};
		struct dcp_fabric_route *chosen;
		bool connector_present = stream ? !!port->secondary_connector :
						  !!port->connector;

		dcp_fabric_snapshot_port(port, true);
		chosen = dcp_fabric_tunnel_candidate(&port->core,
						     &policy, planned ? &planned->core : NULL,
						     ordered, dpin,
						     connector_present,
						     &ret);
		if (!chosen && ret == -EBUSY) {
			/* None is free: ask for one that only helps another display. */
			policy.recall = true;
			chosen = dcp_fabric_tunnel_candidate(&port->core, &policy,
							     planned ? &planned->core : NULL,
							     ordered, dpin, connector_present,
							     &ret);
			if (chosen &&
			    !dcp_peer_recall_v27(dcp_fabric_real_route(chosen)->dcp)) {
				chosen = NULL;
				ret = -EBUSY;
			}
		}
		best = dcp_fabric_real_route(chosen);
		if (!best) {
			/* The tunnel retries every few seconds: debug only. */
			pr_debug("%pOF: DP tunnel dpin%u has no pipeline: %d (%s, planned %s, CRTCs %#x)\n",
				 port->connector_np, dpin, ret,
				 ordered ? "connector order" : "compositor order",
				 planned ? dev_name(planned->dcp->dev) : "none",
				 port->core.candidate_crtcs[stream]);
			return ret;
		}
	}

	ctl = dcp_typec_tunnel_ctl(best, dpin);
	if (!ctl)
		return -EOPNOTSUPP;

	ctx->best = best;
	ctx->ctl = ctl;
	return 0;
}

static int dcp_tb_activate(void *data)
{
	struct dcp_tb_attach_context *ctx = data;
	struct apple_dcp *dcp = ctx->best->dcp;

	/* Admitted before the route goes live: Activate may run before we return. */
	scoped_guard(mutex, &dcp->tb_lock) {
		dcp->tb_dpin_set_active = ctx->set_active;
		dcp->tb_dpin_ctx = ctx->binding;
		dcp->tb_generation = ctx->generation;
		ctx->best->tunnel_generation = ctx->generation;
	}
	ctx->best->tunnel_dpin = ctx->dpin;
	return dcp_typec_route_activate(ctx->best, ctx->ctl);
}

static void dcp_tb_rollback(void *data)
{
	struct dcp_tb_attach_context *ctx = data;
	struct apple_dcp *dcp = ctx->best->dcp;

	dcp_tb_events_retire(dcp);
	/* The failed attempt's binding is retired before the provider hears of it. */
	guard(mutex)(&dcp->tb_lock);
	dcp->tb_dpin_set_active = NULL;
	dcp->tb_dpin_ctx = NULL;
	dcp->tb_generation = 0;
	ctx->best->tunnel_generation = 0;
}

static void dcp_tb_claim(void *data)
{
	struct dcp_tb_attach_context *ctx = data;
	struct apple_dcp_typec_route *best = ctx->best;
	struct apple_dcp_typec_port *port = ctx->port;
	struct apple_dcp *dcp = best->dcp;
	unsigned int dpin = ctx->dpin;

	port->tb_last[dcp_fabric_dpin_slot(dpin)] = NULL;

	*ctx->slot = best;
	if (dpin == 0)
		port->tile_hint_deadline = jiffies + msecs_to_jiffies(2000);
	/* the port is in USB4 mode, not DP-alt */
	port->dp_wanted = false;

	dev_info(dcp->dev, "display routed to Thunderbolt DP tunnel dpin%u\n", dpin);

	if (dcp->fw_compat == DCP_FIRMWARE_V_14_7 && dcp->dptxep &&
	    !dcp->dptxport[0].enabled)
		dev_warn(dcp->dev, "DPTX port not announced, not opening the controller\n");

	/*
	 * The DP IN adapter may only be woken (DPTX_INACTIVE=0) while DCP
	 * drives the DPTX, i.e. from DCP's Activate call; waking it earlier
	 * hangs the machine. dptxep calls set_active back from Activate and
	 * Deactivate (set above, before the route became a tunnel).
	 */
	if (!dcp->typec_connector && !dcp->external && !dcp_is_t8132_ext(dcp))
		dev_warn(dcp->dev, "no Type-C connector for the DP tunnel\n");
	WRITE_ONCE(dcp->typec_cable_connected, true);
	port->hpd = true;
	ctx->standby_hold = dcp_tb_off_unplug_claim_locked(port, best,
							   ctx->slot - port->slots,
							   dpin);
}

static bool dcp_tb_external(void *data)
{
	struct dcp_tb_attach_context *ctx = data;

	/*
	 * A T8132 dcpext connects from the Type-C reconnect work, as the manual
	 * T6030 external path does: the connect waits for the firmware's link
	 * configuration, which must not hold the fabric lock, nor the tunnel's
	 * provider, which is inside this call until it returns. The dock can
	 * replace its DP IN request meanwhile (a new cookie): a connect run here
	 * would see the firmware's Activate refused for the replaced binding,
	 * and time out waiting for a link that cannot come up. The M4 backend's
	 * dcpext also has no connector of its own.
	 */
	return ctx->best->dcp->external || dcp_t8132_ext_hw(ctx->best->dcp);
}

static bool dcp_tb_has_connector(void *data)
{
	struct dcp_tb_attach_context *ctx = data;

	return !!ctx->best->dcp->typec_connector;
}

static void dcp_tb_queue_reconnect(void *data)
{
	struct dcp_tb_attach_context *ctx = data;
	struct apple_dcp *dcp = ctx->best->dcp;

	if (ctx->standby_hold) {
		dcp_typec_attach_standby(dcp);
		return;
	}

	/*
	 * A pipeline of the DRM device (a firmware-27 T8132 dcpext) starts the
	 * attachment as an inline connect would, with its connector; without
	 * one it connects nothing, as dcp_fabric_run_attach() does.
	 */
	if (!dcp->external && !dcp_is_t8132_ext(dcp)) {
		if (dcp->typec_connector)
			dcp_typec_attach_deferred(dcp);
		return;
	}
	dcp_queue_typec_reconnect(dcp, 0);
}

static void dcp_tb_connect_oob(void *data)
{
	struct dcp_tb_attach_context *ctx = data;

	if (ctx->standby_hold) {
		dcp_typec_attach_standby(ctx->best->dcp);
		return;
	}

	dcp_dptx_connect_oob(to_platform_device(ctx->best->dcp->dev), 0);
}

static const struct dcp_fabric_attach_ops dcp_tb_attach_ops = {
	.candidate = dcp_tb_candidate,
	.activate = dcp_tb_activate,
	.rollback = dcp_tb_rollback,
	.claim = dcp_tb_claim,
	.external = dcp_tb_external,
	.has_connector = dcp_tb_has_connector,
	.queue_reconnect = dcp_tb_queue_reconnect,
	.connect_oob = dcp_tb_connect_oob,
};

/*
 * Retire @dcp's Thunderbolt binding (and @route's, if given): no DCP callback,
 * crossbar or clock change reaches it once this returns, and reconnect work
 * queued or running for its session finds that session revoked. The source
 * drains with the fabric lock dropped and the pipeline reserved by
 * tb_retiring; this tree has no tb_retiring and keeps the fabric lock across
 * the wait, as dcp_dptx_disconnect_oob() always has. Neither worker takes it.
 */
void dcp_tb_binding_retire(struct apple_dcp *dcp,
				  struct apple_dcp_typec_route *route)
{
	lockdep_assert_held(&dcp_typec_fabric_lock);
	dcp_tb_events_retire(dcp);
	scoped_guard(mutex, &dcp->tb_lock) {
		dcp->tb_generation = 0;
		if (route)
			route->tunnel_generation = 0;
		dcp->tb_dpin_set_active = NULL;
		dcp->tb_dpin_ctx = NULL;
	}
	cancel_delayed_work_sync(&dcp->typec_reconnect_wq);
}

/*
 * tiled_split: take the second half of a tiled display (dpin1) onto DPTX
 * port 1 of the pipeline that already drives dpin0 on this port. DCP pairs
 * the two tiles itself (PAVSplitDisplay) and presents one display; on its
 * own pipeline the second tile is refused ("no single tile support").
 * Fabric lock held.
 */
int dcp_tb_split_teardown_locked(struct apple_dcp_typec_port *port,
					bool force)
{
	struct apple_dcp *dcp = port->split_dcp;
	int ret;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (!dcp)
		return 0;
	if (dcp->dptxport[1].enabled && dcp->dptxport[1].connected) {
		ret = dptxport_set_hpd(dcp->dptxport[1].service, false);
		if (ret && !force)
			return ret;
	}
	ret = dcp_dptx_disconnect(dcp, 1);
	if (ret && !force)
		return ret;
	scoped_guard(mutex, &dcp->tb_lock) {
		/* Retire the callback before dropping its clock reference. */
		dcp->split.active = false;
		if (dcp->split.phy &&
		    (dcp->split.ready || dcp->split.clock_held ||
		     dcp->split.clock_ok)) {
			if (dcp_phy_clocks_tunnel(dcp->split.phy)) {
				dcp_phy_tunnel_rate(dcp->split.phy, 1, 0);
			} else {
				const struct apple_atc_dp_ops *atc = apple_atc_dp_get_ops();

				if (atc) {
					atc->tunnel_rate(dcp->split.phy, 1, 0);
					apple_atc_dp_put_ops();
				}
			}
		}
		if (dcp->split.xbar) {
			if (dcp->split.xbar_up)
				mux_control_deselect(dcp->split.xbar);
			else
				dcp_dpxbar_preselect(dcp->split.xbar,
						     MUX_IDLE_DISCONNECT);
			dcp_dpxbar_tunnel_select_source(dcp->split.xbar, -1);
		}
		dcp->split.xbar = NULL;
		dcp->split.phy = NULL;
		dcp->split.xbar_up = false;
		dcp->split.clock_ok = false;
		dcp->split.clock_held = false;
		dcp->split.ready = false;
		dcp->split.generation = 0;
		dcp->split.set_active = NULL;
		dcp->split.binding = NULL;
	}
	port->split_dcp = NULL;
	dev_info(dcp->dev, "tiled: dpin1 released from DPTX port 1\n");
	return 0;
}

/*
 * Feed dpin1 into DPTX port 1 of @route's pipeline, with its binding. The
 * split goes live only once the crossbar carries dpin1 there; a failure is
 * undone and returned.
 */
int dcp_tb_split_join_locked(struct apple_dcp_typec_port *port,
				    struct apple_dcp_typec_route *route,
				    struct mux_control *xbar, u64 generation,
				    int (*set_active)(void *binding, bool active),
				    void *binding)
{
	struct apple_dcp *dcp = route->dcp;
	int ret, state = route->mux_index | 1;

	if (!xbar || port->split_dcp || dcp->split.active)
		return -EBUSY;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	/* T602X points the DP IN at its pipeline before DCP probes AUX */
	ret = dcp_dpxbar_tunnel_select_source(xbar, state);
	if (ret && ret != -EOPNOTSUPP) {
		dev_warn(dcp->dev, "tiled: dpin1 source select failed: %d\n", ret);
		goto unwind;
	}
	ret = dcp_dpxbar_preselect(xbar, state);
	if (ret && ret != -EOPNOTSUPP) {
		dev_warn(dcp->dev, "tiled: dpin1 crossbar preselect failed: %d\n", ret);
		goto unwind;
	}

	scoped_guard(mutex, &dcp->tb_lock) {
		dcp->split.xbar = xbar;
		dcp->split.phy = route->phy;
		dcp->split.mux_state = state;
		dcp->split.xbar_up = false;
		dcp->split.clock_ok = false;
		dcp->split.clock_held = false;
		dcp->split.generation = generation;
		dcp->split.set_active = set_active;
		dcp->split.binding = binding;
		dcp->split.ready = false;
		dcp->split.active = true;
	}
	port->split_dcp = dcp;
	dev_info(dcp->dev,
		 "tiled: dpin1 joins dpin0 on DPTX port 1 (crossbar state %d)\n",
		 state);
	return 0;

unwind:
	dcp_dpxbar_preselect(xbar, MUX_IDLE_DISCONNECT);
	dcp_dpxbar_tunnel_select_source(xbar, -1);
	return ret;
}

/*
 * Can no pipeline that drives @port take the second half of a tiled display?
 * A tile joins DPTX port 1 of the pipeline that drives dpin0, which an
 * external display processor never does (see dcp_tb_split_locked()). That is
 * fixed when the processor probes, before its routes are registered, so it
 * holds before any of its services are up. On T6030 every Type-C pipeline is
 * an external processor. A port with no routes is not judged here.
 */
/*
 * Ports whose pipelines cannot take a tile on their second DPTX port: the
 * T6030 external processors, and firmware 27 (T6050), whose pipelines drive
 * one DP IN each, so that two monitors behind a dock get two processors.
 */
bool dcp_typec_port_untileable(struct apple_dcp_typec_port *port)
{
	struct apple_dcp_typec_route *route;

	/* No tiles on a T8132 dcpext. */
	list_for_each_entry(route, &port->routes, port_link)
		if (!route->dcp->external &&
		    !dcp_t8132_ext_hw(route->dcp) &&
		    route->dcp->fw_compat != DCP_FIRMWARE_V_27_0)
			return false;
	return !list_empty(&port->routes);
}

/* -EOPNOTSUPP: not a tile, route dpin1 as a display of its own. */
static int dcp_tb_split_locked(struct apple_dcp_typec_port *port,
			       const struct dcp_tb_attach_context *req)
{
	struct apple_dcp_typec_route *route = port->owner;
	struct mux_control *xbar;
	struct apple_dcp *dcp;
	int ret, release;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	/* A retired provider leaves only hardware ownership to retry. */
	if (port->split_dcp && !port->split_dcp->split.generation) {
		ret = dcp_tb_split_teardown_locked(port, false);
		if (ret || !req->active)
			return ret;
	}
	/* Only the live cookie and binding may repeat or end a split dpin1. */
	if (port->split_dcp) {
		dcp = port->split_dcp;
		scoped_guard(mutex, &dcp->tb_lock)
			ret = dcp_fabric_binding_request(dcp->split.generation,
							 req->generation, req->active,
							 dcp->split.set_active == req->set_active &&
							 dcp->split.binding == req->binding);
		if (ret < 0)
			return ret;
		if (req->active)
			return dcp->split.ready ? 0 : -EAGAIN;
		return dcp_tb_split_teardown_locked(port, false);
	}
	if (!req->active)
		return -EOPNOTSUPP;
	/* No tile is possible here: there is no dpin0 to wait for. */
	if (dcp_typec_port_untileable(port))
		return -EOPNOTSUPP;
	/* dpin0 first: the Thunderbolt side retries on -ENODEV */
	if (!route || !route->tunnel || route->tunnel_dpin != 0)
		return -ENODEV;
	dcp = route->dcp;
	if (dcp->external || !dcp->dptxport[1].enabled)
		return -EOPNOTSUPP;
	xbar = route->dpin[1];
	if (!xbar) {
		/* Legacy DT ABI: unnamed DPIN controls share the DP-alt chip. */
		if (route->xbar != &route->xbar->chip->mux[0] ||
		    route->xbar->chip->controllers < 3)
			return -EOPNOTSUPP;
		xbar = &route->xbar->chip->mux[2];
	}
	/*
	 * Only the second half of a tiled display goes here; two separate
	 * monitors behind a dock keep their own pipelines. DCP reports the
	 * topology for dpin0 shortly after its link comes up: wait for that,
	 * but not for ever, as a sink may never send one.
	 */
	if (!smp_load_acquire(&dcp->dptxport[0].tile_hint)) {
		if (time_before(jiffies, port->tile_hint_deadline))
			return -ENODEV;
		return -EOPNOTSUPP;
	}
	ret = dcp_tb_split_join_locked(port, route, xbar, req->generation,
				       req->set_active, req->binding);
	if (ret)
		return ret;

	ret = dcp_dptx_connect(dcp, 1);
	if (ret) {
		dev_warn(dcp->dev, "tiled: DPTX port 1 connect failed: %d\n", ret);
		/* dpin0 keeps its route and stays a single-stream display */
		release = dcp_tb_split_teardown_locked(port, false);

		if (release)
			return release;
		/* This is a failed tile setup, not an independent display. */
		return ret == -EOPNOTSUPP ? -EIO : ret;
	}
	scoped_guard(mutex, &dcp->tb_lock)
		dcp->split.ready = true;
	return 0;
}

void dcp_tb_clear_owner_locked(struct apple_dcp_typec_port *port,
			       struct apple_dcp_typec_route **slot)
{
	lockdep_assert_held(&dcp_typec_fabric_lock);
	*slot = NULL;
	port->hpd = dcp_typec_port_owned(port);
	/* Re-apply the next Type-C mux state in full. */
	port->applied_valid = false;
}

static int dcp_tb_release_locked(struct apple_dcp_typec_port *port,
				 unsigned int dpin)
{
	struct apple_dcp_typec_route **slot = dcp_tb_slot(port, dpin);
	struct apple_dcp_typec_route *route = *slot;
	struct apple_connector *connector;
	struct dcp_display_mode *modes = NULL;
	unsigned int nr_modes = 0;
	struct apple_dcp *dcp;
	bool dpms_off_hold;
	int ret;

	/* the second tile goes before the route it shares */
	if (dpin == 0) {
		ret = dcp_tb_split_teardown_locked(port, false);
		if (ret)
			return ret;
	}
	dcp = route->dcp;
	dcp_tb_events_retire(dcp);
	connector = dcp->typec_connector;
	dpms_off_hold = dcp_tb_off_unplug_eligible(dcp, connector);
	if (dpms_off_hold) {
		u64 modes_gen;

		modes = dcp_modes_dup(dcp, connector, &nr_modes, &modes_gen);
		if (IS_ERR(modes)) {
			dpms_off_hold = false;
			modes = NULL;
			nr_modes = 0;
		}
	}
	/*
	 * A refused display release keeps the route and its binding owned.
	 * port->hpd is the port's, and stays set while the other DP IN
	 * still has an owner. A T8132 dcpext releases what it connected itself:
	 * its cable, or a port left connected by a release that failed.
	 */
	if (dcp_is_t8132_ext(dcp) ?
	    READ_ONCE(dcp->typec_cable_connected) || READ_ONCE(dcp->dptxport[0].connected) :
	    port->hpd || dcp->typec_cable_connected) {
		/* A system sleep takes down the tunnel of an attached display. */
		if (READ_ONCE(dcp_fabric_sleeping))
			ret = dcp_dptx_disconnect_oob(to_platform_device(dcp->dev), 0);
		else if (dpms_off_hold)
			ret = dcp_dptx_unplug_deferred_oob(to_platform_device(dcp->dev), 0);
		else
			ret = dcp_dptx_unplug_oob(to_platform_device(dcp->dev), 0);
		if (ret) {
			kfree(modes);
			return ret;
		}
	}
	ret = dcp_typec_route_deactivate(*slot);
	if (ret) {
		if (dpms_off_hold) {
			kfree(modes);
			WRITE_ONCE(dcp->typec_crtc_off, false);
			disconnected_hpd_event(connector);
			apple_connector_queue_release_crtc(connector);
		}
		/*
		 * The caller's context is going away regardless: retire the
		 * binding, the route stays owned for the next request to release.
		 */
		scoped_guard(mutex, &dcp->tb_lock) {
			dcp->dptx_tunnel = false;
			dcp->tb_dpin_set_active = NULL;
			dcp->tb_dpin_ctx = NULL;
			dcp->tb_generation = 0;
			(*slot)->tunnel_generation = 0;
		}
		return ret;
	}
	/* Fixed CRTCs or a held DPMS-off bounce: keep the stream's pipeline for its return */
	if (dcp_typec_fixed_crtcs() || dpms_off_hold) {
		port->tb_last[dcp_fabric_dpin_slot(dpin)] = *slot;
		port->tb_last_until[dcp_fabric_dpin_slot(dpin)] = jiffies + msecs_to_jiffies(DCP_TB_STICKY_MS);
	}
	dcp_tb_clear_owner_locked(port, slot);
	if (dpms_off_hold)
		dcp_tb_off_unplug_arm_locked(port, slot - port->slots, route,
					     connector, modes, nr_modes);
	/*
	 * A tunnel taken down at a deep sleep's entry (a USB4 router that sleeps takes its
	 * tunnels down after user space is frozen) is a display released for the sleep, as a
	 * USB-C port's display is (dcp_fabric_sleep_release()). Its CRTC is still lit for the
	 * frozen desktop; it resumes disabled (dcp_crtc_mode_fixup()), and the display's
	 * return after the wake sets its mode again. Its next connect clears the mark.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_27_0 && !READ_ONCE(dcp->sleep_v27_torn) &&
	    (pm_suspend_target_state == PM_SUSPEND_MEM ||
	     (READ_ONCE(dcp_fabric_sleeping) && apple_sleep_v27_router_teardown(dcp->dev)))) {
		WRITE_ONCE(dcp->sleep_v27_torn, true);
		dev_info(dcp->dev, "tunnel display released for the sleep\n");
	}
	if (dcp->hdmi_hpd && dcp->active &&
	    gpiod_get_value_cansleep(dcp->hdmi_hpd))
		dcp_dptx_connect(dcp, 0);
	dcp_typec_pipeline_freed();
	return 0;
}

static int dcp_tb_dispatch_request(void *data, const struct dcp_fabric_port *found)
{
	struct dcp_tb_attach_context *ctx = data;
	struct apple_dcp_typec_port *port =
		container_of(found, struct apple_dcp_typec_port, core);
	struct apple_dcp_typec_route **slot;
	struct apple_dcp *dcp;
	unsigned int dpin = ctx->dpin;
	int ret;

	slot = dcp_tb_slot(port, dpin);

	if (dpin == 1 && (tiled_split || port->split_dcp)) {
		ret = dcp_tb_split_locked(port, ctx);
		if (ret != -EOPNOTSUPP)
			return ret;
	}
	/* A retired binding leaves only hardware ownership to retry. */
	if (*slot && (*slot)->tunnel && (*slot)->tunnel_dpin == dpin &&
	    !(*slot)->tunnel_generation) {
		ret = dcp_tb_release_locked(port, dpin);
		if (ret || !ctx->active)
			return ret;
	}
	/*
	 * Only the live cookie and binding may repeat or end a handed stream; a
	 * mismatch is -ESTALE before anything changes.
	 */
	if (*slot && (*slot)->tunnel && (*slot)->tunnel_dpin == dpin) {
		dcp = (*slot)->dcp;
		scoped_guard(mutex, &dcp->tb_lock) {
			bool same = dcp->tb_dpin_set_active == ctx->set_active &&
				    dcp->tb_dpin_ctx == ctx->binding;

			ret = dcp_fabric_binding_request((*slot)->tunnel_generation,
							 ctx->generation, ctx->active, same);
		}
		/*
		 * The same tunnel requested again: its display, if it is not
		 * connected, may be now (dcp_typec_attach_repeated()).
		 */
		if (ret > 0 && ctx->active)
			dcp_typec_attach_repeated(dcp);
		if (ret)
			return ret > 0 ? 0 : ret;
	} else if (!ctx->active) {
		return -ESTALE;
	}

	if (!ctx->active)
		return dcp_tb_release_locked(port, dpin);

	{
		struct dcp_fabric_port state = {};

		for (unsigned int i = 0; i < ARRAY_SIZE(port->slots); i++) {
			struct apple_dcp_typec_route *owner = port->slots[i];

			if (!owner)
				continue;
			owner->core.tunnel = owner->tunnel;
			owner->core.dpin = owner->tunnel_dpin;
			state.owner[i] = &owner->core;
		}
		ret = dcp_fabric_tunnel_slot(&state, dpin,
					     dcp_typec_fixed_crtcs());
		if (ret > 0)
			return 0;
		if (ret) {
			if (ret == -EADDRINUSE)
				dev_warn((*slot)->dcp->dev,
					 "port already routed, not taking DP tunnel dpin%u\n",
					 dpin);
			return ret;
		}
	}

	ctx->port = port;
	ctx->slot = slot;
	ret = dcp_fabric_run_attach(&dcp_tb_attach_ops, ctx);
	/* A failed arriving stream releases its reserved plan to the others. */
	if (ret && ret != -ESHUTDOWN && ctx->planned)
		dcp_typec_rebalance_locked(NULL, 0);
	return ret;
}

/*
 * Failed attach and every detach return before the provider frees its
 * binding: the request's own cookie (and, for an attach, its own binding) is
 * retired. A retired route keeps its hardware ownership for the next request
 * to release (see dcp_tb_dispatch_request()).
 */
static void dcp_tb_finish_request(struct apple_dcp_typec_port *port,
				  const struct dcp_tb_attach_context *request)
{
	struct apple_dcp_typec_route *route = *dcp_tb_slot(port, request->dpin);
	struct apple_dcp *dcp;
	bool matching;

	if (request->dpin == 1 && port->split_dcp) {
		dcp = port->split_dcp;
		scoped_guard(mutex, &dcp->tb_lock) {
			if (dcp->split.generation == request->generation &&
			    (!request->active ||
			     (dcp->split.binding == request->binding &&
			      dcp->split.set_active == request->set_active))) {
				dcp->split.set_active = NULL;
				dcp->split.binding = NULL;
				dcp->split.generation = 0;
				dcp->split.ready = false;
			}
		}
	}
	if (!route || !route->tunnel)
		return;
	dcp = route->dcp;
	scoped_guard(mutex, &dcp->tb_lock)
		matching = dcp->tb_generation == request->generation &&
			   (!request->active ||
			    (dcp->tb_dpin_ctx == request->binding &&
			     dcp->tb_dpin_set_active == request->set_active));
	if (matching)
		dcp_tb_binding_retire(dcp, route);
}

static int dcp_tb_dispatch(void *data, const struct dcp_fabric_port *found)
{
	struct dcp_tb_attach_context *request = data;
	struct apple_dcp_typec_port *port =
		container_of(found, struct apple_dcp_typec_port, core);
	struct apple_dcp_typec_route *owner;
	int ret = dcp_tb_dispatch_request(data, found);

	if (ret || !request->active)
		dcp_tb_finish_request(port, request);

	/* A retired binding can still hold the slot after a failed release. */
	owner = *dcp_tb_slot(port, request->dpin);
	pr_debug("%pOF: dpin%u %s generation %llu returned %d, slot %s\n",
		 port->connector_np, request->dpin, request->active ? "attach" : "detach",
		 request->generation, ret, owner ? "occupied" : "free");
	if (owner && owner->tunnel) {
		struct apple_dcp *dcp = owner->dcp;

		dev_dbg(dcp->dev, "%pOF: dpin%u owner generation %llu connector %u\n",
			port->connector_np, owner->tunnel_dpin, owner->tunnel_generation,
			dcp->typec_connector ? dcp->typec_connector->base.base.id : 0);
	}
	return ret;
}

int apple_dcp_tb_dp_tunnel(struct device_node *connector_np, unsigned int dpin,
			   u64 generation, bool active,
			   int (*set_active)(void *binding, bool active),
			   struct apple_dp_tunnel_binding *binding)
{
	struct apple_dcp_typec_port *pos;
	struct dcp_fabric_port *ports = NULL, **tail = &ports;
	struct dcp_tb_attach_context request = {
		.generation = generation,
		.dpin = dpin,
		.active = active,
		.set_active = set_active,
		.binding = binding,
	};

	if (!connector_np || dpin >= DCP_FABRIC_DPIN_MAX || !generation ||
	    (active && !set_active))
		return -EINVAL;
	guard(mutex)(&dcp_typec_fabric_lock);
	list_for_each_entry(pos, &dcp_typec_ports, link) {
		pos->core.key = (unsigned long)pos->connector_np;
		*tail = &pos->core;
		tail = &pos->core.next;
	}
	*tail = NULL;
	return dcp_fabric_run_request(ports, (unsigned long)connector_np, dpin,
				      dcp_tb_dispatch, &request);
}
EXPORT_SYMBOL_GPL(apple_dcp_tb_dp_tunnel);

enum {
	DCP_TB_EVENT_IRQ_HPD,
	DCP_TB_EVENT_HPD,
};

/*
 * A DP source learns of a sink's request through IRQ_HPD and of a sink that
 * went away or came back through the HPD level. On a tunnel, both arrive at
 * the DP IN adapter: pass them to the DPTX port as its HPD input would, so
 * that DCP services the request (and retrains a link the sink lost).
 */
void dcp_tb_event_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(work, struct apple_dcp, tb_event_work);
	struct dptx_port *dptx = &dcp->dptxport[0];
	struct apple_epic_service *service;
	struct apple_dcp_typec_route *route;
	bool irq, changed, hpd, valid;
	ktime_t now = ktime_get();
	int ret;

	/* Keep the identity check and RPC ordered before attachment retirement. */
	guard(mutex)(&dcp->tb_event_lock);
	route = dcp->tb_event_route;
	irq = test_and_clear_bit(DCP_TB_EVENT_IRQ_HPD, &dcp->tb_events);
	changed = test_and_clear_bit(DCP_TB_EVENT_HPD, &dcp->tb_events);
	hpd = dcp->tb_event_hpd;
	if ((!irq && !changed) || !route)
		return;
	scoped_guard(mutex, &dcp->tb_lock)
		valid = dcp->active_typec_route == route && route->tunnel &&
			dcp_fabric_callback_valid(route->tunnel_generation,
						  dcp->tb_event_generation) &&
			dcp->tb_generation == dcp->tb_event_generation;
	if (!valid)
		return;
	service = READ_ONCE(dptx->service);
	if (!service || !dptx_service_available(dptx) || !READ_ONCE(dptx->connected)) {
		dev_info(dcp->dev, "DP tunnel:%s%s with no connected link: not passed\n",
			 irq ? " IRQ_HPD" : "", changed ? (hpd ? " HPD high" : " HPD low") : "");
		return;
	}
	if (changed) {
		dcp->tb_hpd_count++;
		ret = dptxport_set_hpd(service, hpd);
		dev_info(dcp->dev, "DP tunnel: HPD %s (#%u) passed to the firmware: %d\n",
			 hpd ? "high" : "low", dcp->tb_hpd_count, ret);
	}
	if (irq && hpd) {
		s64 since = dcp->tb_irq_hpd_count ?
			    ktime_ms_delta(now, dcp->tb_irq_hpd_last) : -1;

		dcp->tb_irq_hpd_count++;
		dcp->tb_irq_hpd_last = now;
		/*
		 * The firmware may answer the request by dropping the sink, with
		 * the tunnel and its HPD still there. Count that as a link coming
		 * up, so that the drop gets a relink; see dcp_typec_relink().
		 */
		scoped_guard(spinlock_irqsave, &dcp->relink_lock)
			dcp_relink_link_up(&dcp->relink,
					   READ_ONCE(dcp->typec_generation), jiffies);
		ret = dptxport_sink_irq(service);
		dev_info(dcp->dev, "DP tunnel: sink IRQ_HPD (#%u, %lld ms after the last) passed to the firmware: %d\n",
			 dcp->tb_irq_hpd_count, since, ret);
	}
}

int apple_dcp_tb_dp_event(struct device_node *connector_np, unsigned int dpin,
			  u64 generation, unsigned int events, bool hpd)
{
	struct apple_dcp_typec_port *pos;
	struct apple_dcp_typec_route *attachment = NULL;
	struct apple_dcp *dcp = NULL;

	if (!connector_np || dpin >= DCP_FABRIC_DPIN_MAX || !generation)
		return -EINVAL;
	guard(mutex)(&dcp_typec_fabric_lock);
	list_for_each_entry(pos, &dcp_typec_ports, link) {
		struct apple_dcp_typec_route *route;

		if (pos->connector_np != connector_np)
			continue;
		route = *dcp_tb_slot(pos, dpin);
		if (route && route->tunnel && route->tunnel_dpin == dpin &&
		    route->tunnel_generation == generation) {
			dcp = route->dcp;
			attachment = route;
			break;
		}
	}
	if (!dcp)
		return -ESTALE;
	guard(mutex)(&dcp->tb_event_lock);
	if (dcp->tb_event_route != attachment || dcp->tb_event_generation != generation)
		dcp->tb_events = 0;
	dcp->tb_event_route = attachment;
	dcp->tb_event_generation = generation;
	if (events & APPLE_DP_TUNNEL_HPD_CHANGED) {
		WRITE_ONCE(dcp->tb_event_hpd, hpd);
		set_bit(DCP_TB_EVENT_HPD, &dcp->tb_events);
	}
	if (events & APPLE_DP_TUNNEL_IRQ_HPD) {
		if (!(events & APPLE_DP_TUNNEL_HPD_CHANGED))
			WRITE_ONCE(dcp->tb_event_hpd, true);
		set_bit(DCP_TB_EVENT_IRQ_HPD, &dcp->tb_events);
	}
	queue_work(system_dfl_wq, &dcp->tb_event_work);
	return 0;
}
EXPORT_SYMBOL_GPL(apple_dcp_tb_dp_event);
