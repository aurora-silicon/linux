// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2021 Alyssa Rosenzweig */

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mux/driver.h>
#include <linux/of_device.h>
#include <linux/of_graph.h>
#include <linux/phy/phy.h>
#include <linux/slab.h>
#include <linux/soc/apple/display.h>
#include <linux/soc/apple/dp-tunnel.h>
#include <linux/soc/apple/t8132.h>
#include <linux/usb/typec_mux.h>
#include <linux/workqueue.h>

#include <kunit/static_stub.h>

#include "afk.h"
#include "cec.h"
#include "dcp.h"
#include "dcp-fabric.h"
#include "dcp-fabric-effects.h"
#include "dcp-fabric-internal.h"
#include "dcp-hdmi.h"
#include "dcp-internal.h"
#include "iomfb_m4.h"
#include "t8132_ext_drm.h"

DEFINE_MUTEX(dcp_typec_fabric_lock);

LIST_HEAD(dcp_typec_ports);

/* Current DTs use the same stream policy and capacity on every physical port. */
static atomic_t dcp_ordered_dual_stream_routes = ATOMIC_INIT(0);
static atomic_t dcp_pinned_dual_stream_routes = ATOMIC_INIT(0);

bool dcp_is_typec_output(struct apple_dcp *dcp)
{
	return dcp->active_typec_route ||
	       dcp->fixed_connector_type == DRM_MODE_CONNECTOR_USB;
}

bool dcp_is_usb4_output(struct apple_dcp *dcp)
{
	return dcp->active_typec_route && dcp->active_typec_route->tunnel;
}

/* SoC flow support and board wiring are separate qualifications. */
bool dcp_uses_t6020_tunnel_flow(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route = READ_ONCE(dcp->active_typec_route);
	bool connector_wired = route && apple_dp_tunnel_dual_stream(route->port->connector_np);

	return dcp_fabric_t6020_flow(dcp_is_usb4_output(dcp),
				     dcp->hw.t6020_tunnel_flow, connector_wired);
}

bool dcp_t8132_ext_m4_node(const struct device_node *np)
{
	return of_device_is_compatible(np, "apple,t8132-dcpext") &&
	       !apple_t8132_dcpext_v27_2(np);
}

bool dcp_is_t8132_ext(const struct apple_dcp *dcp)
{
	return dcp_t8132_ext_m4_node(dcp->dev->of_node);
}

bool dcp_t8132_ext_hw(const struct apple_dcp *dcp)
{
	return of_device_is_compatible(dcp->dev->of_node, "apple,t8132-dcpext");
}

/*
 * A route of a T8132 dcpext whose PHY has no DP alt mode, whichever firmware
 * backend drives the dcpext: the crossbar's DP PHY output has nothing behind
 * it. The board marks the PHYs wired for DP alt mode (apple,dp-alt-mode).
 */
bool dcp_typec_route_no_dp_alt(const struct apple_dcp_typec_route *route)
{
	if (!dcp_t8132_ext_hw(route->dcp))
		return false;
	return IS_ERR_OR_NULL(route->phy) ||
	       !of_property_read_bool(route->phy->dev.of_node, "apple,dp-alt-mode");
}

/*
 * Whether the device tree describes a display fabric block (@compatible),
 * looked up once. The T6030 and T6050 crossbars below stand for how their
 * ATC PHYs feed the tunnel pixel clocks and when their firmware brings a
 * tunnel up; a later SoC that reuses the block lists its compatible and gets
 * the same handling.
 */
static bool dcp_fabric_has_block(int *cache, const char *compatible)
{
	int has = READ_ONCE(*cache);

	if (has < 0) {
		struct device_node *np = of_find_compatible_node(NULL, NULL, compatible);

		has = !!np;
		of_node_put(np);
		WRITE_ONCE(*cache, has);
	}
	return has;
}

/* T6030 display crossbar: only even sources feed the DP IN pixel clocks. */
bool dcp_fabric_t6030_xbar(void)
{
	static int cache = -1;

	return dcp_fabric_has_block(&cache, "apple,t6030-display-crossbar");
}

/*
 * T6050 display crossbar (one per ATC, the T8142 layout): its ATC PHY
 * (atc-t6050-dp.c) runs one tunnel pixel clock per DP IN.
 */
bool dcp_fabric_t6050_xbar(void)
{
	static int cache = -1;

	return dcp_fabric_has_block(&cache, "apple,t6050-display-crossbar");
}

/*
 * DP IN outputs (bits 0/1) whose tunnel pixel clock source @route cannot be:
 * T6030 even sources only, T8132 its dcpexts (2 and 4), others any.
 */
u8 dcp_route_tunnel_clock_blocked(const struct apple_dcp_typec_route *route)
{
	/* A panel's pipe drives a Type-C display over DP alt mode only. */
	if (route->dcp->clamshell)
		return BIT(0) | BIT(1);
	if (dcp_t8132_ext_hw(route->dcp))
		return (apple_dp_tunnel_t8132_pclk(route->mux_index, 0) < 0 ? BIT(0) : 0) |
		       (apple_dp_tunnel_t8132_pclk(route->mux_index, 1) < 0 ? BIT(1) : 0);
	return dcp_fabric_tunnel_clock_blocked(dcp_fabric_t6030_xbar(),
					       route->mux_index);
}

/* Keep a live fixed output on its own pipeline. */
bool dcp_typec_route_fixed_output_busy(struct apple_dcp_typec_route *route)
{
	struct apple_dcp *dcp = route->dcp;

	if (dcp->fixed_connector_type == DRM_MODE_CONNECTOR_USB)
		return false;
	/* Its HDMI display gave the pipeline to a Type-C display. */
	if (READ_ONCE(dcp->hdmi_yielded))
		return false;
	/*
	 * A panel's pipe with a Type-C route drives its panel, with its first
	 * DPTX core, unless the lid is closed and the panel off
	 * (dcp->clamshell_free).
	 */
	if (dcp->clamshell)
		return !READ_ONCE(dcp->clamshell_free);
	/*
	 * The 14.7 firmware drives the internal panel on the IOMFB path.
	 * The DPTX service is a separate output, so the live panel does not
	 * occupy the Type-C route. An external processor's fixed output (a
	 * display behind the HDMI port) does, as on M1/M2.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_14_7 && !dcp->external)
		return false;
	return dcp_fabric_fixed_busy(false,
				     false,
				     dcp->fixed_connector && dcp->fixed_connector->connected,
				     !(dcp->fixed_connector && dcp->fixed_connector->connected) &&
				     dcp->hdmi_hpd &&
				     gpiod_get_value_cansleep(dcp->hdmi_hpd));
}

/* A port in SAFE retains this pipeline until the mux set phase completes. */
bool dcp_typec_safe_held(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_port *port;

	list_for_each_entry(port, &dcp_typec_ports, link)
		if (port->safe_pending && port->owner && port->owner->dcp == dcp)
			return true;
	return false;
}

/*
 * A pipeline that can take no Type-C display: its fixed output is live, or
 * it is a T6030 external processor that failed (handoff check, start, or a
 * stopped session), which drives nothing until reboot. Planned around and
 * passed over like a busy one, so that a healthy pipeline takes the port.
 */
bool dcp_typec_route_busy(struct apple_dcp_typec_route *route)
{
	struct apple_dcp *dcp = route->dcp;

	return dcp_typec_route_fixed_output_busy(route) ||
	       (dcp->external_native && iomfb_v14_7_external_failed(dcp));
}

bool dcp_typec_route_available(struct apple_dcp_typec_route *route)
{
	struct dcp_fabric_pipeline pipeline = {
		.owned = !!route->dcp->active_typec_route ||
			 dcp_typec_safe_held(route->dcp),
		.fixed_busy = dcp_typec_route_busy(route),
	};

	struct dcp_fabric_policy policy = { .dual_stream = dcp_typec_ordered_dual_stream(),
					    .hybrid_first = dcp_typec_hybrid_first() };

	pipeline.presence = dcp_hdmi_presence(route->dcp);
	pipeline.lent = dcp_peer_lent_v27(route->dcp, &pipeline.lent_active);
	return dcp_fabric_available(&pipeline, &policy);
}

/*
 * Machines whose USB4 docks carry two independent DP streams through one
 * port: DPIN0 drives the hybrid dcpext0, DPIN1 the Type-C-only dcpext1, and
 * each port has a second connector for the DPIN1 stream.
 */
bool dcp_typec_dual_stream(void)
{
	return atomic_read(&dcp_ordered_dual_stream_routes) > 0 ||
	       atomic_read(&dcp_pinned_dual_stream_routes) > 0;
}

/*
 * When the processors keep routes pinned on either DP IN, no ordering pass
 * pairs streams with pipelines.
 */
bool dcp_typec_ordered_dual_stream(void)
{
	bool wired = atomic_read(&dcp_ordered_dual_stream_routes) > 0;
	bool pinned = atomic_read(&dcp_pinned_dual_stream_routes) > 0;

	return dcp_fabric_ordered_dual_stream(wired, pinned);
}

static void dcp_typec_account_route(struct apple_dcp_typec_route *route, int delta)
{
	if (route->dual_stream)
		atomic_add(delta, route->dcp->hw.pinned_dual_stream ?
			   &dcp_pinned_dual_stream_routes : &dcp_ordered_dual_stream_routes);
}

/*
 * Do the Type-C routes of @dcp follow the CRTC a modeset pairs them with
 * (see dcp_typec_follow_crtc())? Direct routes and Thunderbolt tunnels,
 * on 12.3/13.5 only.
 */
bool dcp_typec_follows_crtc(struct apple_dcp *dcp)
{
	return dcp->nr_typec_routes &&
	       !dcp->external && !dcp->external_native &&
	       (dcp->fw_compat == DCP_FIRMWARE_V_12_3 ||
		dcp->fw_compat == DCP_FIRMWARE_V_13_5);
}

/* Do all pipelines that can drive @port let its routes follow their CRTC? */
bool dcp_typec_port_follows(struct apple_dcp_typec_port *port)
{
	struct apple_dcp_typec_route *route;

	list_for_each_entry(route, &port->routes, port_link)
		if (!dcp_typec_follows_crtc(route->dcp))
			return false;
	return !list_empty(&port->routes);
}

u32 dcp_typec_owner_mask(struct apple_dcp_typec_route *route,
				struct apple_connector *connector, bool tunnel)
{
	struct apple_dcp_typec_port *port = route->port;
	struct apple_connector *secondary = port->secondary_connector;
	u32 owner = drm_crtc_mask(&route->dcp->crtc->base);

	/*
	 * Even on firmware where a primary can follow its CRTC, a second
	 * tunnel cannot (dcp_typec_follow_decide()). During replacement of
	 * the primary tunnel its CRTC looks free. Do not offer it to the
	 * surviving stream. Keep candidate_crtcs intact for the next route.
	 */
	if (!dcp_typec_follows_crtc(route->dcp) ||
	    (tunnel && connector == secondary))
		return owner;
	if (tunnel && connector == port->connector && secondary &&
	    dcp_typec_ordered_dual_stream()) {
		u32 held = secondary->port_encoder ? secondary->port_encoder->possible_crtcs :
			   secondary->candidate_crtcs;

		return dcp_fabric_primary_tunnel_mask(connector->candidate_crtcs, owner, held);
	}
	return connector->candidate_crtcs;
}

/*
 * The primary may follow its CRTC, but not onto a held second stream.
 * Recompute its choices both when the secondary binds and when it leaves;
 * neither transition has to involve a modeset on the primary.
 */
static void dcp_typec_set_port_mask(struct apple_dcp_typec_port *port,
				    struct apple_connector *connector, u32 mask)
{
	struct apple_dcp_typec_route *first = port->owner;

	connector->port_encoder->possible_crtcs = mask;
	if (connector == port->secondary_connector && first && first->tunnel &&
	    first->dcp->crtc && port->connector && port->connector->port_encoder &&
	    dcp_typec_ordered_dual_stream())
		port->connector->port_encoder->possible_crtcs =
			dcp_typec_owner_mask(first, port->connector, true);
}

static void dcp_typec_publish_owner(struct apple_dcp_typec_route *route,
				    struct apple_connector *connector, bool tunnel)
{
	if (connector->port_encoder && route->dcp->crtc && !dcp_typec_fixed_crtcs())
		dcp_typec_set_port_mask(route->port, connector,
					dcp_typec_owner_mask(route, connector, tunnel));
}

/*
 * T6050 establishes a tunnel on a processor before KMS sees its monitor.
 * Give each port/pipeline pair a connector whose capabilities stay fixed,
 * rather than publishing the current tunnel owner in possible_crtcs.
 */
bool dcp_typec_fixed_crtcs(void)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_typec_fixed_crtcs);

	return dcp_fabric_t6050_xbar();
}


/*
 * The owner slot of a Thunderbolt DP IN. Elsewhere a port carries two
 * streams and DP IN n and n + 2 share a slot (dcp_fabric_dpin_slot()). With
 * fixed CRTCs every pipeline takes one DP IN of its own, so DP IN 2 and 3 get
 * separate slots and a third or fourth dock display can claim a free pipeline.
 */
struct apple_dcp_typec_route **
dcp_tb_slot(struct apple_dcp_typec_port *port, unsigned int dpin)
{
	bool per_dpin = dpin < DCP_FABRIC_DPIN_MAX && dcp_typec_fixed_crtcs();

	return &port->slots[dcp_fabric_tunnel_owner(dpin, per_dpin)];
}

bool dcp_typec_port_owned(const struct apple_dcp_typec_port *port)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(port->slots); i++)
		if (port->slots[i])
			return true;
	return false;
}

static bool dcp_typec_port_owner_is(const struct apple_dcp_typec_port *port,
				    const struct apple_dcp_typec_route *route)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(port->slots); i++)
		if (port->slots[i] == route)
			return true;
	return false;
}

/*
 * Does a Thunderbolt DP tunnel hold any of @port's slots? Its teardown is
 * its own path's, whichever DP IN went first.
 */
bool dcp_typec_port_tunneled(const struct apple_dcp_typec_port *port)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(port->slots); i++)
		if (port->slots[i] && port->slots[i]->tunnel)
			return true;
	return false;
}

static struct apple_connector *
dcp_typec_route_connector(struct apple_dcp_typec_route *route, bool tunnel)
{
	if (dcp_typec_fixed_crtcs())
		return route->connector;
	return tunnel && dcp_fabric_dpin_slot(route->tunnel_dpin) ?
		route->port->secondary_connector : route->port->connector;
}

bool dcp_is_typec_only(struct platform_device *pdev)
{
	struct apple_dcp *dcp = platform_get_drvdata(pdev);

	return !dcp->fixed_phy;
}

void dcp_bind_connector(struct apple_dcp *dcp,
			       struct apple_connector *connector)
{
	WRITE_ONCE(dcp->connector, connector);
	WRITE_ONCE(dcp->scaling_mode,
		   (connector && connector->base.scaling_mode_property) ?
		   READ_ONCE(connector->scaling_mode) :
		   dcp_default_scaling_mode(dcp->fixed_connector_type));
}

/* A desktop external processor on firmware 27: T6041's, or the J773g's T8132 one. */
bool dcp_t6041_ext_v27(const struct apple_dcp *dcp)
{
	return dcp->fw_compat == DCP_FIRMWARE_V_27_0 && dcp->desktop_external;
}

/*
 * Desktop 26.x and T6041 firmware-27 external processors do not power the DP
 * PHY of a Type-C route themselves: the route does, once its crossbar points at
 * the pipeline, and gives it back before the crossbar is released.
 */
static int dcp_typec_route_phy_on(struct apple_dcp_typec_route *route)
{
	int ret;

	if ((route->dcp->fw_compat != DCP_FIRMWARE_V_26_6_DESKTOP &&
	     !dcp_t6041_ext_v27(route->dcp)) ||
	    route->phy_powered)
		return 0;
	ret = phy_init(route->phy);
	if (!ret) {
		ret = phy_power_on(route->phy);
		if (ret)
			phy_exit(route->phy);
	}
	if (ret) {
		dev_warn(route->dcp->dev, "Type-C DP PHY init/power: %d\n", ret);
		return ret;
	}
	route->phy_powered = true;
	msleep(25);
	return 0;
}

/*
 * The PHY is powered when the display connects, not when the route is
 * claimed: the port controller's mode switches run in connector order, and
 * the PHY must have seen DP alt mode and the plug orientation first.
 */
int dcp_typec_phy_on(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route;

	/*
	 * Ordered against dcp_typec_route_deactivate(), which powers the PHY
	 * off and releases the crossbar under tb_lock: a connect racing the
	 * release either powers the PHY first and has it taken down again, or
	 * finds the route released and powers nothing. A desktop connect does
	 * not take the fabric lock, so tb_lock is the common one.
	 */
	guard(mutex)(&dcp->tb_lock);
	route = READ_ONCE(dcp->active_typec_route);
	if (!route)
		return 0;
	/*
	 * A Thunderbolt DP tunnel does not use the PHY's DP lanes: the port is
	 * in USB4 mode and a DP-alt PHY refuses it (T6040: -EBUSY while CIO is up).
	 */
	if (route->tunnel)
		return 0;
	if ((dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP ||
	     dcp_t6041_ext_v27(dcp)) &&
	    route->deactivate_xbar_done)
		return -ENODEV;
	return dcp_typec_route_phy_on(route);
}

static void dcp_typec_route_phy_off(struct apple_dcp_typec_route *route)
{
	if (!route->phy_powered)
		return;
	route->phy_powered = false;
	phy_power_off(route->phy);
	phy_exit(route->phy);
}

/*
 * Give the active route's DP PHY back as a route deactivation does, with its link already
 * down: the PHY is shut down to its boot state. The route, its crossbar selection and the
 * cable stay; the next connect powers the PHY again through dcp_typec_phy_on(). Returns
 * whether it was powered.
 */
bool dcp_typec_phy_release(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route;

	guard(mutex)(&dcp->tb_lock);
	route = READ_ONCE(dcp->active_typec_route);
	if (!route || !route->phy_powered)
		return false;
	dcp_typec_route_phy_off(route);
	return true;
}

static int dcp_typec_route_take(struct apple_dcp_typec_route *route,
				struct mux_control *xbar)
{
	struct apple_dcp *dcp = route->dcp;
	struct apple_connector *connector =
		dcp_typec_route_connector(route, xbar != route->xbar);
	bool fixed_deselected = false;
	int ret;

	dcp_tb_events_retire(dcp);

	/* Never select a DP PHY output that has no DP PHY behind it. */
	if (xbar == route->xbar && dcp_typec_route_no_dp_alt(route))
		return -EOPNOTSUPP;

	ret = dcp_ext_idle_wake(dcp);
	if (!ret)
		ret = iomfb_m4_ext_idle_wake(dcp);
	if (ret)
		return ret;
	ret = dcp_fabric_pmp_assert(dcp, "Type-C route");
	if (ret) {
		dcp_ext_idle_kick(dcp);
		iomfb_m4_ext_idle_release(dcp);
		return ret;
	}

	dcp_firmware_metadata_connection(dcp, READ_ONCE(dcp->typec_generation), false);

	/*
	 * The fixed output's HPD handler leaves disconnects to DCP, so the port
	 * can still be marked connected to a display that is gone. Release it
	 * (a no-op otherwise), or connecting the borrowed route returns early.
	 */
	ret = dcp_dptx_disconnect(dcp, 0);
	if (ret) {
		dcp_fabric_pmp_idle(dcp);
		dcp_ext_idle_kick(dcp);
		iomfb_m4_ext_idle_release(dcp);
		return ret;
	}

	if (dcp->fixed_route_selected) {
		ret = mux_control_deselect(dcp->fixed_xbar);
		dcp->fixed_route_selected = false;
		if (ret) {
			dcp_fabric_pmp_idle(dcp);
			dcp_ext_idle_kick(dcp);
			iomfb_m4_ext_idle_release(dcp);
			return ret;
		}
		fixed_deselected = true;
	}

	/*
	 * A pipeline reserved as the peer of a display that has not paired
	 * (an HDMI display on its monitor's unselected input, or a pair whose
	 * cable went) takes this display: drop the reservation, or this
	 * display could neither pair nor ask for the hybrid.  A running pair
	 * keeps its peer (dcp_peer_release_26_6() refuses).
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP) {
		struct apple_dcp *owner = READ_ONCE(dcp->peer_owner);

		if (owner)
			dcp_peer_release_26_6(owner);
	}

	/*
	 * Thunderbolt DP IN: the crossbar connection may only be brought up
	 * once DCP has configured the link and the tunnel pixel clock runs,
	 * see dcp_tunnel_crossbar_up(). Preselect the output and wake the
	 * PHY's tunnel path here so a failure still rolls back the attach.
	 */
	if (xbar != route->xbar) {
		bool source_selected = false;

		if (route->mux_index) {
			/*
			 * The T602X crossbar must point a DP IN at its pipeline
			 * before DCP probes AUX; other crossbars select it at
			 * link-up and report -EOPNOTSUPP here.
			 */
			ret = dcp_dpxbar_tunnel_select_source(xbar,
							      route->mux_index);
			if (!ret)
				source_selected = true;
			else if (ret == -EOPNOTSUPP)
				ret = 0;
		}
		if (!ret) {
			ret = dcp_tunnel_prepare(route, xbar);
			if (ret && source_selected)
				dcp_dpxbar_tunnel_select_source(xbar, -1);
		}
	} else {
		/*
		 * The control is only ever held by a route of this port, which
		 * lets it go under the fabric lock held here: waiting for it
		 * would wait for good, with the port controller's update work
		 * and its interrupt stuck behind us.
		 */
		ret = mux_control_try_select(xbar, route->mux_index);
		if (ret == -EBUSY)
			dev_err(dcp->dev, "Type-C crossbar control still held, route not taken\n");
	}
	if (ret) {
		if (fixed_deselected && dcp->fixed_xbar) {
			int restore_ret;

			restore_ret = mux_control_select(dcp->fixed_xbar,
							 dcp->fixed_mux_index);
			if (!restore_ret) {
				dcp->fixed_route_selected = true;
				if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
					WRITE_ONCE(dcp->xbar, dcp->fixed_xbar);
			} else
				dev_err(dcp->dev,
					"failed to restore fixed display route: %d\n",
					restore_ret);
		}
		dcp_fabric_pmp_idle(dcp);
		dcp_ext_idle_kick(dcp);
		iomfb_m4_ext_idle_release(dcp);
		return ret;
	}

	/* Nothing held for the HDMI display may reach the Type-C sink. */
	dcp_hdmi_drop_hold(dcp, "a Type-C display takes the pipeline");
	dcp_modes_begin_attachment(dcp);
	apple_connector_edid_set_live(dcp->connector, false);
	dcp->phy = route->phy;
	/*
	 * Desktop 26.x compact DPTX takes the crossbar link down and up around
	 * a link configuration (dptxport_compact_xbar_link()) through dcp->xbar.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
		WRITE_ONCE(dcp->xbar, route->xbar);
	dcp->dptx_phy = route->dptx_phy;
	dcp->connector_type = DRM_MODE_CONNECTOR_USB;
	WRITE_ONCE(dcp->ext_backlight, false);
	if (connector) {
		apple_connector_set_pipeline(connector, to_platform_device(dcp->dev));
		dcp->typec_connector = connector;
		dcp_bind_connector(dcp, connector);

		dcp_typec_publish_owner(route, connector, xbar != route->xbar);
	}
	WRITE_ONCE(dcp->active_typec_route, route);
	scoped_guard(mutex, &dcp->tb_lock) {
		route->deactivate_xbar_done = false;
		route->deactivate_error = 0;
		route->sleep_parked = false;
		route->active_xbar = xbar;
		route->tunnel = xbar != route->xbar;
		route->xbar_up = !route->tunnel;
		/* A newly selected output starts with its clocks off. */
		dcp->direct_xbar_up = NULL;
		dcp->dptx_tunnel = route->tunnel;
		/* crossbar controls are dpphy, then dpin0..3: same order as the DFP port */
		dcp->dptx_dfp_port = route->tunnel ? xbar - &route->xbar->chip->mux[0] : 0;
		dcp->tb_clock_ok = false;
	}
	route->selected = true;

	dev_info(dcp->dev, "allocated Type-C DPTX PHY %u\n", route->dptx_phy);
	if (dcp->clamshell)
		dcp_clamshell_attached(dcp, route->port->connector_np);
	return 0;
}

/* -EBUSY while the pipeline helps another display and is still in use there. */
int dcp_typec_route_activate(struct apple_dcp_typec_route *route,
				    struct mux_control *xbar)
{
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(dcp_typec_route_activate, route, xbar);
	if (!dcp_peer_claim_v27(route->dcp))
		return -EBUSY;
	ret = dcp_typec_route_take(route, xbar);
	dcp_peer_claim_done_v27(route->dcp);
	return ret;
}

int dcp_typec_route_deactivate(struct apple_dcp_typec_route *route)
{
	struct apple_dcp *dcp = route->dcp;
	struct apple_connector *connector = dcp->typec_connector;
	struct mux_control *active_xbar = route->active_xbar;
	bool was_tunnel = route->tunnel;
	bool ended_attachment;
	int ret = 0;

	if (route->port && route->port->dpms_off_unplug_held &&
	    route->port->owner == route) {
		route->port->dpms_off_unplug_held = false;
		route->port->dpms_off_unplug_paused = false;
		cancel_delayed_work(&route->port->dpms_off_unplug_wq);
	}

	dcp_tb_events_retire(dcp);

	WRITE_ONCE(dcp->peer_starved, false);
	WRITE_ONCE(dcp->typec_narrow, false);
	/* A peer reserved for this route's display is not needed any more. */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
		dcp_peer_release_26_6(dcp);

	guard(mutex)(&dcp->external_lock);
	if (dcp_is_retained_external(dcp) &&
	    (dcp->external_error || (dcp->external_power_attempted && !dcp->external_stopped)))
		return dcp->external_error ?: -EAGAIN;

	dcp_firmware_metadata_connection(dcp, READ_ONCE(dcp->typec_generation), false);

	/*
	 * Under tb_lock so a DCP link (re)configuration can neither select the
	 * crossbar nor restart the tunnel pixel clock behind our back.
	 */
	scoped_guard(mutex, &dcp->tb_lock) {
		if (route->deactivate_error)
			return route->deactivate_error;
		if (!route->deactivate_xbar_done) {
			dcp_typec_route_phy_off(route);
			/* Parked for a sleep, its output is already down and not held. */
			if (route->sleep_parked) {
				ret = 0;
			} else if (!route->tunnel || route->xbar_up) {
				ret = mux_control_deselect(route->active_xbar ?: route->xbar);
			} else {
				ret = dcp_dpxbar_preselect(route->active_xbar, MUX_IDLE_DISCONNECT);
				/*
				 * Crossbars that write an output only when it
				 * is selected leave a never-selected output
				 * idle already: a tunnel whose Activate never
				 * came (or was refused) must still release its
				 * pipeline instead of keeping it owned for
				 * good on -EOPNOTSUPP. When route->mux_index
				 * is nonzero, dcp_dpxbar_tunnel_select_source(active_xbar, -1)
				 * below still requests the T602X tunnel
				 * source-selector reset (ignoring -EOPNOTSUPP
				 * on never-selected T6030-flow outputs).
				 */
				if (ret == -EOPNOTSUPP &&
				    (dcp_dpxbar_idle_unselected(route->active_xbar) ||
				     dcp_typec_route_no_dp_alt(route)))
					ret = 0;
			}
			/* Deselect always unlocks: never consume that selection twice. */
			route->deactivate_xbar_done = true;
			route->sleep_parked = false;
			route->xbar_up = false;
			if (ret) {
				/* Idle is unproven; retain the owner and the real error. */
				route->deactivate_error = ret;
				return ret;
			}
		}

		if (route->tunnel && dcp->phy) {
			/* the tunnel pixel clock must not outlive the tunnel */
			int err = dcp_route_clock_rate(route, dcp->phy, route->tunnel_dpin, 0);

			if (err)
				dev_warn(dcp->dev, "DP tunnel clock stop failed: %d\n", err);
		}
		route->active_xbar = NULL;
		route->tunnel = false;
		dcp->direct_xbar_up = NULL;
		dcp->dptx_tunnel = false;
		dcp->dptx_dfp_port = 0;
		dcp->tb_dpin_set_active = NULL;
		dcp->tb_dpin_ctx = NULL;
		dcp->tb_generation = 0;
		route->tunnel_generation = 0;
		dcp->tb_clock_ok = false;
		WRITE_ONCE(dcp->tb_clock_refused, false);
	}
	if (was_tunnel && route->mux_index) {
		int sel = dcp_dpxbar_tunnel_select_source(active_xbar, -1);

		if (sel && sel != -EOPNOTSUPP)
			dev_warn(dcp->dev, "DP tunnel source reset failed: %d\n", sel);
	}
	if (dcp_is_retained_external(dcp))
		dpavservep_detach(dcp);
	route->selected = false;
	ended_attachment = dcp_modes_end_typec(dcp, route);
	if (dcp->active_typec_route == route)
		WRITE_ONCE(dcp->active_typec_route, NULL);
	dcp_peer_route_left_v27(dcp);
	dcp_ext_idle_kick(dcp);

	if (connector && connector->dcp == to_platform_device(dcp->dev)) {
		/*
		 * Until the port is activated again it has no pipeline behind
		 * it, and nothing can read modes or EDID from it.  Report it
		 * disconnected for that window: leaving a connected connector
		 * whose ->dcp is NULL lets anything probing it in between --
		 * a compositor starting up while the fabric is still settling
		 * -- see an output it cannot get a mode for, and give up on
		 * it.  The new pipeline marks it connected again once the
		 * display has come back up on it.
		 */
		WRITE_ONCE(connector->connected, false);
		/* hotplug work queued before this checks for it */
		apple_connector_set_pipeline(connector, NULL);
		/* no pipeline, so no backlight */
		schedule_work(&connector->bl_sync_wq);

		/* Unrouted: the port could go to any of its pipelines again. */
		if (connector->port_encoder && !dcp_typec_fixed_crtcs())
			dcp_typec_set_port_mask(route->port, connector, connector->candidate_crtcs);
	}
	if (ended_attachment && dcp->fixed_connector) {
		apple_connector_set_pipeline(dcp->fixed_connector,
					     to_platform_device(dcp->dev));
	}
	dcp->typec_connector = NULL;
	dcp_bind_connector(dcp, dcp->fixed_connector);
	WRITE_ONCE(dcp->ext_backlight, false);
	if (dcp->clamshell && ended_attachment) {
		iomfb_v14_7_typec_detach(dcp);
		/* The pipe is its panel's again, if the lid is open. */
		dcp_clamshell_changed(dcp);
	}

	if (dcp->fixed_connector_type != DRM_MODE_CONNECTOR_USB) {
		dcp->connector_type = dcp->fixed_connector_type;
		/* Its HDMI converter, kept powered while the pipeline was lent. */
		dcp_fabric_hdmi_converter_idle(dcp);

		/*
		 * Only hand the pipeline back to its fixed output if that output
		 * is live.  Re-targeting the DPTX endpoint at the fixed PHY while
		 * nothing is attached there leaves DCP unable to train a link on a
		 * later Type-C target: it answers DEVICE_NOT_STARTED and every
		 * following DPTX call times out.  Park on a Type-C PHY instead,
		 * for the same reason the USB-C-only case does below.
		 */
		/*
		 * A yielded hybrid stays with the Type-C display through its
		 * sink's HPD blinks; the HDMI display waits.
		 */
		if (dcp->hdmi_hpd && !READ_ONCE(dcp->hdmi_yielded) &&
		    gpiod_get_value_cansleep(dcp->hdmi_hpd)) {
			dcp->phy = dcp->fixed_phy;
			dcp->dptx_phy = dcp->fixed_dptx_phy;

			if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
				WRITE_ONCE(dcp->xbar, dcp->fixed_xbar);
			if (dcp->fixed_xbar && !dcp->fixed_route_selected) {
				ret = mux_control_select(dcp->fixed_xbar,
							 dcp->fixed_mux_index);
				if (ret)
					return ret;
				dcp->fixed_route_selected = true;
			}
		} else {
			dcp->phy = dcp->typec_routes[0].phy;
			dcp->dptx_phy = dcp->typec_routes[0].dptx_phy;
			/* The released route's control may go to another pipeline. */
			if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
				WRITE_ONCE(dcp->xbar, NULL);
		}
	} else {
		/*
		 * Keep DPTX endpoint discovery working before a cable is
		 * attached. Desktop 26.x powers the PHY with the route, so an
		 * idle pipeline must not point at one.
		 */
		dcp->phy = (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP ||
			    dcp_t6041_ext_v27(dcp)) ?
			   NULL : dcp->typec_routes[0].phy;
		if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
			WRITE_ONCE(dcp->xbar, NULL);
		dcp->dptx_phy = dcp->typec_routes[0].dptx_phy;
		dcp->connector_type = DRM_MODE_CONNECTOR_USB;
	}

	iomfb_m4_ext_idle_release(dcp);
	dcp_fabric_pmp_idle(dcp);
	return 0;
}

void dcp_fabric_init(struct apple_dcp *dcp)
{
	mutex_init(&dcp->pmp_req_lock);
	INIT_DELAYED_WORK(&dcp->pmp_req_wq, dcp_pmp_work);
	disable_delayed_work(&dcp->pmp_req_wq);
	raw_spin_lock_init(&dcp->hdmi_presence_lock);
	dcp->hdmi_presence.state = DCP_FABRIC_ABSENT;
	dcp->hdmi_presence_prev = DCP_FABRIC_ABSENT;
	INIT_DELAYED_WORK(&dcp->hdmi_settle_wq, dcp_hdmi_settle_work);
	INIT_DELAYED_WORK(&dcp->hdmi_recheck_wq, dcp_hdmi_recheck_work);
	INIT_WORK(&dcp->hdmi_reclaim_wq, dcp_typec_hdmi_reclaim_work);
	mutex_init(&dcp->hdmi_converter_lock);
	INIT_DELAYED_WORK(&dcp->hdmi_converter_off_wq, dcp_hdmi_converter_off_work);
	INIT_DELAYED_WORK(&dcp->hybrid_wq, dcp_hybrid_work);
	INIT_DELAYED_WORK(&dcp->peer_recall_wq, dcp_peer_recall_work);
	disable_delayed_work(&dcp->hdmi_settle_wq);
	disable_delayed_work(&dcp->hdmi_recheck_wq);
	disable_work(&dcp->hdmi_reclaim_wq);
	disable_delayed_work(&dcp->hdmi_converter_off_wq);
	disable_delayed_work(&dcp->hybrid_wq);
	disable_delayed_work(&dcp->peer_recall_wq);
}

struct apple_dcp_typec_route *
dcp_typec_port_route(struct apple_dcp_typec_port *port, struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route;

	list_for_each_entry(route, &port->routes, port_link)
		if (route->dcp == dcp)
			return route;
	return NULL;
}

/*
 * Insert in DCP index order (then device-tree name) rather than async probe
 * order so lower-index external pipes (such as T8132 dispext0 before dispext1)
 * consistently precede higher-index ones on every boot.
 */
static void dcp_typec_route_insert(struct apple_dcp_typec_port *port,
				   struct apple_dcp_typec_route *route)
{
	struct apple_dcp_typec_route *pos;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	list_for_each_entry(pos, &port->routes, port_link) {
		if (route->dcp->index < pos->dcp->index ||
		    (route->dcp->index == pos->dcp->index &&
		     strcmp(of_node_full_name(route->dcp->dev->of_node),
			    of_node_full_name(pos->dcp->dev->of_node)) < 0))
			break;
	}
	list_add_tail(&route->port_link, &pos->port_link);
}

static struct apple_dcp_typec_port *
dcp_typec_port_get(struct device_node *connector_np)
{
	struct apple_dcp_typec_port *port, *pos;

	lockdep_assert_held(&dcp_typec_fabric_lock);

	list_for_each_entry(port, &dcp_typec_ports, link) {
		if (port->connector_np == connector_np) {
			of_node_put(connector_np);
			return port;
		}
	}

	port = kzalloc_obj(*port);
	if (!port) {
		of_node_put(connector_np);
		return NULL;
	}

	INIT_LIST_HEAD(&port->routes);
	INIT_DELAYED_WORK(&port->dpms_off_unplug_wq, dcp_typec_off_unplug_work);
	port->connector_np = connector_np;

	/*
	 * Insert in device-tree order rather than DCP probe order.  The list
	 * index becomes the DRM connector index, and userspace keys its
	 * per-monitor configuration (scale, rotation, layout) on the connector
	 * name -- so it has to mean the same physical port on every boot.
	 */
	list_for_each_entry(pos, &dcp_typec_ports, link)
		if (strcmp(of_node_full_name(connector_np),
			   of_node_full_name(pos->connector_np)) < 0)
			break;
	list_add_tail(&port->link, &pos->link);
	return port;
}

static struct apple_dcp_typec_port *dcp_typec_port_by_index(unsigned int idx)
{
	struct apple_dcp_typec_port *port;
	unsigned int i = 0;

	lockdep_assert_held(&dcp_typec_fabric_lock);

	list_for_each_entry(port, &dcp_typec_ports, link)
		if (i++ == idx)
			return port;

	return NULL;
}

unsigned int dcp_typec_nr_ports(void)
{
	struct apple_dcp_typec_port *port;
	unsigned int n = 0;

	guard(mutex)(&dcp_typec_fabric_lock);

	list_for_each_entry(port, &dcp_typec_ports, link)
		n++;

	return n;
}

bool dcp_typec_port_has_candidate(unsigned int idx, struct platform_device *pdev)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;

	guard(mutex)(&dcp_typec_fabric_lock);

	port = dcp_typec_port_by_index(idx);
	if (!port)
		return false;

	list_for_each_entry(route, &port->routes, port_link)
		if (route->dcp->dev == &pdev->dev)
			return true;

	return false;
}

/*
 * A dock can keep DP IN 1 after dropping DP IN 0. A single dedicated
 * pipeline can then drive the surviving sink, but its tunnel looks up
 * the secondary connector. Require explicit wiring for both inputs and
 * leave tiled displays on their primary connector.
 */
bool dcp_typec_port_has_alternate(unsigned int idx)
{
	struct apple_dcp_typec_route *route;
	struct apple_dcp_typec_port *port;

	guard(mutex)(&dcp_typec_fabric_lock);

	port = dcp_typec_port_by_index(idx);
	if (!port || !list_is_singular(&port->routes) || !dcp_typec_port_untileable(port))
		return false;

	route = list_first_entry(&port->routes, struct apple_dcp_typec_route, port_link);
	return !route->dcp->fixed_phy && route->dpin[0] && route->dpin[1] &&
	       dcp_typec_tunnel_ctl(route, 1);
}

/*
 * Can the route of @pdev on Type-C port @idx carry a Thunderbolt DP tunnel's
 * stream @slot (dcp_fabric_dpin_slot()): a pixel clock for one of its DP INs
 * and a crossbar control feeding that DP IN to the pipeline?
 */
bool dcp_typec_port_carries_stream(unsigned int idx, struct platform_device *pdev,
				   unsigned int slot)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;
	unsigned int dpin;

	guard(mutex)(&dcp_typec_fabric_lock);

	port = dcp_typec_port_by_index(idx);
	if (!port)
		return false;

	list_for_each_entry(route, &port->routes, port_link) {
		if (route->dcp->dev != &pdev->dev)
			continue;
		for (dpin = slot; dpin < DCP_FABRIC_DPIN_MAX; dpin += 2)
			if (dcp_typec_tunnel_ctl(route, dpin))
				return true;
	}

	return false;
}

static unsigned int dcp_typec_route_pass(const struct apple_dcp_typec_route *route)
{
	return 2 * route->connector_group + (route->core.tunnel_only ? 1 : 0);
}

/*
 * The number of passes in which the connectors are created: two (the other
 * routes', then the tunnel-only ones') per apple,connector-group, up to the
 * largest group any route has.
 */
unsigned int dcp_typec_nr_passes(void)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;
	u32 groups = 1;

	guard(mutex)(&dcp_typec_fabric_lock);

	list_for_each_entry(port, &dcp_typec_ports, link)
		list_for_each_entry(route, &port->routes, port_link)
			groups = max(groups, route->connector_group + 1);

	return 2 * groups;
}

/*
 * The pass in which the connector of @pdev's route to port @idx is created:
 * connectors come group by group (apple,connector-group), and in a group a
 * tunnel-only route's (apple,tunnel-only) after the others'. A port added to
 * a board in the next group gets the next connector names, and the existing
 * connectors keep theirs. With @pdev NULL (a port whose routes share its
 * connectors), the port's: its largest group's first pass.
 */
unsigned int dcp_typec_port_pass(unsigned int idx, struct platform_device *pdev)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;
	u32 group = 0;

	guard(mutex)(&dcp_typec_fabric_lock);

	port = dcp_typec_port_by_index(idx);
	if (!port)
		return 0;

	list_for_each_entry(route, &port->routes, port_link) {
		if (!pdev)
			group = max(group, route->connector_group);
		else if (route->dcp->dev == &pdev->dev)
			return dcp_typec_route_pass(route);
	}

	return 2 * group;
}

/*
 * Is every pipeline that can drive port @idx unusable (a failed T8122
 * dcpext, or a T8132 dcpext, whose DRM outputs are its own, see
 * t8132_ext_drm.c)? Such a port gets no connector, rather than failing the
 * DRM device of the internal panel.
 */
bool dcp_typec_port_unusable(unsigned int idx)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;

	guard(mutex)(&dcp_typec_fabric_lock);

	port = dcp_typec_port_by_index(idx);
	if (!port || list_empty(&port->routes))
		return false;

	list_for_each_entry(route, &port->routes, port_link)
		if (!READ_ONCE(route->dcp->ext_dead) && !dcp_is_t8132_ext(route->dcp))
			return false;

	return true;
}

static void dcp_typec_port_bind_connector(struct apple_dcp_typec_port *port,
					  bool secondary,
					  struct apple_connector *connector,
					  struct platform_device *pipeline)
{
	struct apple_dcp_typec_route *owner;

	lockdep_assert_held(&dcp_typec_fabric_lock);

	if (pipeline) {
		struct apple_dcp *dcp = platform_get_drvdata(pipeline);
		struct apple_dcp_typec_route *route = dcp_typec_port_route(port, dcp);

		if (WARN_ON(!route))
			return;
		route->connector = connector;
		owner = dcp_typec_port_owner_is(port, route) ? route : NULL;
	} else if (secondary) {
		port->secondary_connector = connector;
		/* A primary already adopted at bind can now see its sibling's mask. */
		if (port->owner && port->connector)
			dcp_typec_publish_owner(port->owner, port->connector, port->owner->tunnel);
		owner = port->secondary_owner;
	} else {
		port->connector = connector;
		owner = port->owner;
	}

	/*
	 * The port may already have been routed, either before DRM bound or
	 * while these connectors were being created.  Adopt that owner now,
	 * otherwise its display would be reported on the pipeline's fixed
	 * connector instead of the port it is actually plugged into.
	 */
	if (owner) {
		struct apple_dcp *dcp = owner->dcp;

		dcp_typec_publish_owner(owner, connector, owner->tunnel);

		apple_connector_set_pipeline(connector, to_platform_device(dcp->dev));
		dcp->typec_connector = connector;
		dcp_bind_connector(dcp, connector);
		if (owner->tunnel)
			dev_dbg(dcp->dev, "%pOF: dpin%u generation %llu adopted connector %u\n",
				port->connector_np, owner->tunnel_dpin, owner->tunnel_generation,
				connector->base.base.id);
		dcp->connector_type = DRM_MODE_CONNECTOR_USB;
	}
}

void dcp_typec_port_set_connector(unsigned int idx, bool secondary,
				  struct apple_connector *connector,
				  struct platform_device *pipeline)
{
	struct apple_dcp_typec_port *port;

	guard(mutex)(&dcp_typec_fabric_lock);
	port = dcp_typec_port_by_index(idx);
	if (port)
		dcp_typec_port_bind_connector(port, secondary, connector, pipeline);
}

static void dcp_typec_route_unregister(void *data)
{
	struct apple_dcp_typec_route *route = data;
	struct apple_dcp_typec_port *port = route->port;
	bool free_port = false;

	typec_mux_unregister(route->typec_mux);

	scoped_guard(mutex, &dcp_typec_fabric_lock) {
		if (port->preferred_route == route)
			port->preferred_route = NULL;
		if (port->tb_last[0] == route)
			port->tb_last[0] = NULL;
		if (port->tb_last[1] == route)
			port->tb_last[1] = NULL;
		if (port->split_dcp == route->dcp)
			dcp_tb_split_teardown_locked(port, true);
		for (unsigned int i = 0; i < ARRAY_SIZE(port->slots); i++) {
			struct apple_dcp *dcp = route->dcp;

			if (port->slots[i] != route)
				continue;
			if (!i && port->dpms_off_unplug_held) {
				port->dpms_off_unplug_held = false;
				port->dpms_off_unplug_paused = false;
				cancel_delayed_work(&port->dpms_off_unplug_wq);
			}
			if (route->tunnel)
				dcp_tb_binding_retire(dcp, route);
			if (port->hpd || dcp->typec_cable_connected)
				dcp_dptx_disconnect_oob(to_platform_device(dcp->dev), 0);
			/* The primary stream's going drops the port's HPD, as before. */
			if (!i)
				port->hpd = false;
			if (dcp_typec_route_deactivate(route) && dcp_is_retained_external(dcp))
				return;
			port->slots[i] = NULL;
		}
		port->hpd = dcp_typec_port_owned(port);
		list_del(&route->port_link);
		dcp_typec_account_route(route, -1);
		if (list_empty(&port->routes)) {
			if (port->dpms_off_unplug_held) {
				port->dpms_off_unplug_held = false;
				port->dpms_off_unplug_paused = false;
				cancel_delayed_work(&port->dpms_off_unplug_wq);
			}
			list_del(&port->link);
			free_port = true;
		}
	}
	if (free_port) {
		disable_delayed_work_sync(&port->dpms_off_unplug_wq);
		of_node_put(port->connector_np);
		kfree(port);
	}
}

static unsigned int dcp_typec_route_endpoints(struct device_node *connector_np)
{
	struct device_node *port __free(device_node) =
		apple_dp_tunnel_routes_port(connector_np);
	unsigned int count = 0;

	if (!port)
		return 0;
	for_each_of_graph_port_endpoint(port, endpoint)
		count++;
	return count;
}

/* Look up capability controls without selecting or changing any mux. */
static int dcp_typec_route_wiring(struct apple_dcp_typec_route *route,
				  struct device_node *connector_np, unsigned int index)
{
	struct device *dev = route->dcp->dev;
	struct mux_control *legacy = NULL;
	enum dcp_fabric_wiring wiring;
	char name[24];
	unsigned int i;
	bool named[DCP_FABRIC_DPIN_MAX];

	/* DP IN 0/1 decide the stream wiring; DP IN 2/3 only add outputs. */
	for (i = 0; i < DCP_FABRIC_DPIN_MAX; i++) {
		snprintf(name, sizeof(name), "typec%u-dpin%u", index, i);
		named[i] = of_property_match_string(dev->of_node, "mux-control-names", name) >= 0;
		if (!named[i])
			continue;
		route->dpin[i] = devm_mux_control_get(dev, name);
		if (IS_ERR(route->dpin[i]))
			return PTR_ERR(route->dpin[i]);
		if (route->xbar != &route->xbar->chip->mux[0] ||
		    route->xbar->chip->controllers < 3 ||
		    route->xbar->chip->controllers < 2 + i ||
		    route->dpin[i] != &route->xbar->chip->mux[1 + i])
			return -EINVAL;
	}
	if ((named[2] || named[3]) && !(named[0] && named[1]))
		return -EINVAL;
	if (!named[0] && !named[1]) {
		snprintf(name, sizeof(name), "typec%u-usb4", index);
		if (of_property_match_string(dev->of_node, "mux-control-names", name) >= 0) {
			legacy = devm_mux_control_get(dev, name);
			if (IS_ERR(legacy))
				return PTR_ERR(legacy);
			if (route->xbar != &route->xbar->chip->mux[0] ||
			    route->xbar->chip->controllers < 3 ||
			    legacy != &route->xbar->chip->mux[1])
				return -EINVAL;
		}
	}
	if (!named[0] && !named[1] && !legacy &&
	    apple_dp_tunnel_t6030_legacy_mux(dev->of_node, index)) {
		if (route->xbar != &route->xbar->chip->mux[0] ||
		    route->xbar->chip->controllers < 3)
			return -EINVAL;
		legacy = &route->xbar->chip->mux[1];
	}
	wiring = dcp_fabric_wiring(named[0], named[1], !!legacy,
				   dcp_typec_route_endpoints(connector_np));
	if (wiring == DCP_FABRIC_INVALID_WIRING)
		return -EINVAL;
	route->dual_stream = wiring != DCP_FABRIC_SINGLE_STREAM;
	if (wiring == DCP_FABRIC_DUAL_LEGACY) {
		/* Old j414/j416 ESP DTBs name cell 1 but never name cell 2. */
		route->dpin[0] = legacy;
		route->dpin[1] = &route->xbar->chip->mux[2];
		dev_warn_once(dev, "implicit DPIN wiring; update the device tree\n");
	}
	return 0;
}

struct dcp_route_probe_context {
	struct apple_dcp *dcp;
	struct device_node *routes;
};

/*
 * Is the provider that @dev's @names entry @name points to in @list available?
 * A disabled one never registers, so looking it up would defer for ever. A
 * missing or malformed entry counts as available: the lookup reports it.
 */
static bool dcp_typec_route_supplier_available(struct device *dev, const char *list,
					       const char *cells, const char *names,
					       const char *name)
{
	struct of_phandle_args args;
	bool available;
	int index;

	index = of_property_match_string(dev->of_node, names, name);
	if (index < 0 || of_parse_phandle_with_args(dev->of_node, list, cells, index, &args))
		return true;
	available = of_device_is_available(args.np);
	of_node_put(args.np);
	return available;
}

/*
 * Disables @route, or every available route under @routes if @route is NULL,
 * in the device tree, in one changeset, for good. A connector passes over
 * unavailable routes when it looks for its display routes, so the port no
 * longer waits for them. Returns the applied changeset, NULL if nothing was
 * available, or an ERR_PTR. The caller must destroy and free the changeset;
 * destroying it does not revert the changes or free the live properties.
 */
static struct of_changeset *dcp_typec_routes_disable_nodes(struct device *dev,
							   struct device_node *routes,
							   struct device_node *route)
{
	struct of_changeset *cs;
	struct device_node *np;
	int ret = 0;

	if (route ? !of_device_is_available(route) : !dcp_typec_routes_available(routes))
		return NULL;

	cs = kzalloc_obj(*cs);
	if (!cs)
		return ERR_PTR(-ENOMEM);
	of_changeset_init(cs);
	if (route) {
		ret = of_changeset_update_prop_string(cs, route, "status", "disabled");
	} else {
		for_each_available_child_of_node(routes, np) {
			ret = of_changeset_update_prop_string(cs, np, "status", "disabled");
			if (ret) {
				of_node_put(np);
				break;
			}
		}
	}
	if (!ret)
		ret = of_changeset_apply(cs);
	if (ret) {
		if (route)
			dev_err(dev, "%pOF: could not disable the route: %d\n", route, ret);
		else
			dev_err(dev, "could not disable the Type-C display routes: %d\n", ret);
		of_changeset_destroy(cs);
		kfree(cs);
		return ERR_PTR(ret);
	}
	return cs;
}

static void dcp_typec_routes_disable_free(struct of_changeset *cs)
{
	if (IS_ERR_OR_NULL(cs))
		return;
	of_changeset_destroy(cs);
	kfree(cs);
}

/*
 * Which of @dev's suppliers for its Type-C route @name ("typecN") has a
 * disabled node: "DP PHY", "display crossbar", or NULL if neither. Such a
 * route is left out, here and in a failsafe dcpext's supplier preflight.
 */
const char *dcp_typec_route_supplier_disabled(struct device *dev, const char *name)
{
	if (!dcp_typec_route_supplier_available(dev, "phys", "#phy-cells", "phy-names", name))
		return "DP PHY";
	if (!dcp_typec_route_supplier_available(dev, "mux-controls", "#mux-control-cells",
						"mux-control-names", name))
		return "display crossbar";
	return NULL;
}

/*
 * A route whose PHY or crossbar node is disabled is skipped and disabled in
 * turn, so that one port's disabled PHY costs only that port's displays, not
 * every route of the processor. Returns NULL if the route is not skipped,
 * else the changeset that disabled it, or an ERR_PTR if that failed.
 */
static struct of_changeset *dcp_typec_route_skip(struct device *dev,
						 struct device_node *route_np,
						 const char *name)
{
	const char *what = dcp_typec_route_supplier_disabled(dev, name);
	struct of_changeset *cs;

	if (!what)
		return NULL;
	dev_warn(dev, "%pOF: its %s is disabled, route skipped\n", route_np, what);
	cs = dcp_typec_routes_disable_nodes(dev, NULL, route_np);
	/* A concurrent refusal may already have disabled it; still skip it. */
	return cs ?: ERR_PTR(-ENODEV);
}

static int dcp_register_typec_routes_present(void *data)
{
	struct dcp_route_probe_context *ctx = data;
	struct apple_dcp *dcp = ctx->dcp;
	struct device_node *routes = ctx->routes;
	struct device *dev = dcp->dev;
	u32 route_index;
	int ret;

	for_each_available_child_of_node_scoped(routes, route_np) {
		struct of_changeset *cs;
		struct apple_dcp_typec_route *route;
		struct device_node *endpoint __free(device_node) = NULL;
		struct device_node *connector_np;
		struct typec_mux_desc desc = {};
		const char *name, *mux_name;

		if (dcp->nr_typec_routes == DCP_MAX_TYPEC_ROUTES)
			return dev_err_probe(dev, -E2BIG, "Too many Type-C display routes\n");

		ret = of_property_read_u32(route_np, "reg", &route_index);
		if (ret)
			return dev_err_probe(dev, ret, "%pOF: missing route index\n", route_np);
		if (route_index >= DCP_MAX_TYPEC_ROUTES)
			return dev_err_probe(dev, -EINVAL, "%pOF: invalid route index %u\n",
					     route_np, route_index);

		name = devm_kasprintf(dev, GFP_KERNEL, "typec%u", route_index);
		if (!name)
			return -ENOMEM;

		/*
		 * The DT lookups above are per-DCP, but the typec_mux class is
		 * global. Several DCPs can offer a route to the same Type-C port,
		 * so the registered mux needs a name unique across all of them.
		 */
		mux_name = devm_kasprintf(dev, GFP_KERNEL, "%s-typec%u",
					  dev_name(dev), route_index);
		if (!mux_name)
			return -ENOMEM;

		/* Skipped even if disabling it failed (logged): it cannot register */
		cs = dcp_typec_route_skip(dev, route_np, name);
		if (cs) {
			dcp_typec_routes_disable_free(cs);
			continue;
		}

		route = &dcp->typec_routes[dcp->nr_typec_routes];
		route->dcp = dcp;
		INIT_LIST_HEAD(&route->port_link);
		route->phy = devm_phy_get(dev, name);
		if (IS_ERR(route->phy))
			return dev_err_probe(dev, PTR_ERR(route->phy),
					     "%pOF: failed to get DP PHY\n", route_np);

		/* A failure fails the probe, and devres puts the PHY */
		route->xbar = devm_mux_control_get(dev, name);
		if (IS_ERR(route->xbar))
			return dev_err_probe(dev, PTR_ERR(route->xbar),
					     "%pOF: failed to get display crossbar\n", route_np);

		ret = of_property_read_u32_index(dev->of_node, "apple,typec-mux-indices",
						 route_index, &route->mux_index);
		if (ret)
			return dev_err_probe(dev, ret, "%pOF: missing crossbar state\n",
					     route_np);

		/* A route for USB4 DP tunnels only is never given a DP-alt stream. */
		route->core.tunnel_only =
			of_property_read_bool(route_np, "apple,tunnel-only");
		ret = of_property_read_u32(route_np, "apple,connector-group",
					   &route->connector_group);
		if (ret == -EINVAL)
			route->connector_group = 0;
		else if (ret)
			return dev_err_probe(dev, ret, "%pOF: invalid connector group\n", route_np);
		if (route->connector_group >= DCP_TYPEC_CONNECTOR_GROUPS)
			return dev_err_probe(dev, -EINVAL, "%pOF: invalid connector group %u\n",
					     route_np, route->connector_group);

		ret = of_property_read_u32_index(dev->of_node, "apple,typec-dptx-phys",
						 route_index, &route->dptx_phy);
		if (ret)
			return dev_err_probe(dev, ret, "%pOF: missing DPTX PHY index\n",
					     route_np);

		endpoint = of_graph_get_next_endpoint(route_np, NULL);
		if (!endpoint)
			return dev_err_probe(dev, -EINVAL,
					     "%pOF: missing Type-C graph endpoint\n",
					     route_np);
		connector_np = of_graph_get_remote_port_parent(endpoint);
		if (!connector_np)
			return dev_err_probe(dev, -EINVAL,
					     "%pOF: missing Type-C connector\n",
					     route_np);

		ret = dcp_typec_route_wiring(route, connector_np, route_index);
		if (ret) {
			of_node_put(connector_np);
			return dev_err_probe(dev, ret, "%pOF: invalid DPIN wiring\n", route_np);
		}

		mutex_lock(&dcp_typec_fabric_lock);
		route->port = dcp_typec_port_get(connector_np);
		if (route->port) {
			dcp_typec_route_insert(route->port, route);
			dcp_typec_account_route(route, 1);
		}
		mutex_unlock(&dcp_typec_fabric_lock);
		if (!route->port)
			return -ENOMEM;

		desc.fwnode = of_fwnode_handle(route_np);
		desc.set = dcp_typec_route_set;
		desc.prepare = dcp_typec_route_prepare;
		desc.finish = dcp_typec_route_finish;
		desc.commit = dcp_typec_route_commit;
		desc.name = mux_name;
		desc.drvdata = route;
		route->typec_mux = typec_mux_register(dev, &desc);
		if (IS_ERR(route->typec_mux)) {
			mutex_lock(&dcp_typec_fabric_lock);
			list_del(&route->port_link);
			dcp_typec_account_route(route, -1);
			if (list_empty(&route->port->routes)) {
				list_del(&route->port->link);
				of_node_put(route->port->connector_np);
				kfree(route->port);
			}
			mutex_unlock(&dcp_typec_fabric_lock);
			return dev_err_probe(dev, PTR_ERR(route->typec_mux),
					     "%pOF: failed to register Type-C route\n", route_np);
		}

		ret = devm_add_action_or_reset(dev, dcp_typec_route_unregister, route);
		if (ret)
			return ret;

		if (!dcp->phy)
			dcp->phy = route->phy;
		dcp->nr_typec_routes++;
	}

	if (!dcp->nr_typec_routes)
		dev_info(dev, "no usable Type-C display routes\n");
	return 0;
}

/*
 * Disables every Type-C route of @dcp in the device tree, for good. A
 * connector passes over unavailable routes when it looks for its display
 * routes, so its port no longer waits for this processor.
 */
void dcp_typec_routes_disable(struct apple_dcp *dcp)
{
	dcp_typec_routes_disable_dev(dcp->dev);
}

/* As dcp_typec_routes_disable(), for a device whose probe failed. */
void dcp_typec_routes_disable_dev(struct device *dev)
{
	struct device_node *routes __free(device_node) =
		of_get_child_by_name(dev->of_node, "typec-routes");

	if (routes)
		dcp_typec_routes_disable_free(dcp_typec_routes_disable_nodes(dev, routes, NULL));
}

int dcp_register_typec_routes(struct apple_dcp *dcp)
{
	struct device_node *routes __free(device_node) =
		of_get_child_by_name(dcp->dev->of_node, "typec-routes");
	struct dcp_route_probe_context ctx = { .dcp = dcp, .routes = routes };
	bool has_routes = dcp_typec_routes_available(routes);

	if (routes && !has_routes)
		dev_info(dcp->dev, "no usable Type-C display routes\n");

	return dcp_fabric_run_probe(has_routes, dcp_register_typec_routes_present, &ctx);
}

void dcp_link(struct platform_device *pdev, struct apple_crtc *crtc,
	      struct apple_connector *connector)
{
	struct apple_dcp *dcp = platform_get_drvdata(pdev);

	WRITE_ONCE(dcp->crtc, crtc);

	/*
	 * Type-C connectors belong to physical ports and are bound by the
	 * display fabric when a pipeline takes a route, so a pipeline with no
	 * fixed output simply has no connector until then.
	 */
	if (!connector)
		return;

	dcp->fixed_connector = connector;
	if (!dcp->active_typec_route) {
		dcp_bind_connector(dcp, connector);
		dcp->connector_type = dcp->fixed_connector_type;
	}
	if (iomfb_is_m4(dcp))
		WRITE_ONCE(connector->connected, !iomfb_m4_error(dcp) && dcp->active);
	dcp_cec_register(dcp);
}

static void dcp_typec_port_unlink(struct apple_dcp_typec_port *port,
				  struct drm_device *drm)
{
	struct apple_dcp_typec_route *route;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	list_for_each_entry(route, &port->routes, port_link)
		if (route->connector && route->connector->base.dev == drm)
			route->connector = NULL;
	if (port->connector && port->connector->base.dev == drm)
		port->connector = NULL;
	if (port->secondary_connector && port->secondary_connector->base.dev == drm)
		port->secondary_connector = NULL;
}

/* Called after component unbind has drained all firmware callbacks. The
 * platform devices and their Type-C muxes can outlive this DRM instance.
 */
void dcp_unlink(struct drm_device *drm)
{
	struct apple_dcp_typec_port *port;
	struct drm_crtc *crtc;

	drm_for_each_crtc(crtc, drm) {
		struct apple_crtc *apple_crtc = to_apple_crtc(crtc);
		struct apple_dcp *dcp;

		if (t8132_ext_crtc(crtc) || !apple_crtc->dcp)
			continue;
		dcp = platform_get_drvdata(apple_crtc->dcp);
		if (dcp->crtc == apple_crtc)
			dcp_cec_unregister(dcp);
	}

	guard(mutex)(&dcp_typec_fabric_lock);

	list_for_each_entry(port, &dcp_typec_ports, link)
		dcp_typec_port_unlink(port, drm);

	drm_for_each_crtc(crtc, drm) {
		struct apple_crtc *apple_crtc = to_apple_crtc(crtc);
		struct apple_dcp *dcp;

		if (t8132_ext_crtc(crtc) || !apple_crtc->dcp)
			continue;
		dcp = platform_get_drvdata(apple_crtc->dcp);
		if (dcp->crtc != apple_crtc)
			continue;
		/*
		 * A DCP that kept its DMA pinned this DRM device for its late
		 * firmware callbacks; its references stay valid, keep them.
		 */
		if (READ_ONCE(dcp->retain_dma))
			continue;
		dcp->crtc = NULL;
		WRITE_ONCE(dcp->connector, NULL);
		dcp->fixed_connector = NULL;
		dcp->typec_connector = NULL;
		WRITE_ONCE(dcp->ext_backlight, false);
	}
}

void dcp_fabric_shutdown_dptx(struct apple_dcp *dcp)
{
	if (dcp->dptxep) {
		/* Mux/tunnel callbacks must stop using the service before its
		 * endpoint is released. Firmware callbacks are drained by AFK.
		 */
		guard(mutex)(&dcp_typec_fabric_lock);

		afk_shutdown(dcp->dptxep);
		dcp->dptxep = NULL;
		scoped_guard(mutex, &dcp->hpd_mutex) {
			for (int i = 0; i < ARRAY_SIZE(dcp->dptxport); i++) {
				dcp->dptxport[i].enabled = false;
				dcp->dptxport[i].connected = false;
				dcp->dptxport[i].release_owed = false;
				dcp->dptxport[i].service = NULL;
			}
		}
	}
}

#if IS_ENABLED(CONFIG_DRM_APPLE_KUNIT_TEST)
#include "dcp-fabric-topology-test.c"
#endif
