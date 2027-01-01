// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2021 Alyssa Rosenzweig */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/usb/typec_altmode.h>
#include <linux/usb/typec_dp.h>
#include <linux/workqueue.h>

#include <kunit/static_stub.h>

#include <drm/display/drm_dp_helper.h>
#include <drm/drm_file.h>

#include "dcp.h"
#include "dcp-dp-link.h"
#include "dcp-fabric.h"
#include "dcp-fabric-effects.h"
#include "dcp-fabric-internal.h"
#include "dcp-hdmi.h"
#include "dcp-internal.h"
#include "iomfb_m4.h"
#include "t8132_ext_drm.h"

static bool dcp_typec_route_is_dp(const struct typec_mux_state *state)
{
	return state->alt && state->alt->svid == USB_TYPEC_DP_SID &&
	       state->mode >= TYPEC_DP_STATE_A &&
	       state->mode <= TYPEC_DP_STATE_F;
}


/*
 * The DRM device once it has bound, that is once every pipeline has its
 * CRTC and every port its connectors; NULL before.
 */
static struct drm_device *dcp_typec_drm(void)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;
	struct drm_device *drm = NULL;

	list_for_each_entry(port, &dcp_typec_ports, link) {
		if (!port->connector || !port->secondary_connector)
			return NULL;
		list_for_each_entry(route, &port->routes, port_link) {
			if (!route->dcp->crtc)
				return NULL;
			drm = route->dcp->crtc->base.dev;
		}
	}

	return drm;
}

/* The DRM device the Type-C pipelines belong to, on any machine. */
static struct drm_device *dcp_typec_any_drm(void)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;

	list_for_each_entry(port, &dcp_typec_ports, link)
		list_for_each_entry(route, &port->routes, port_link)
			if (route->dcp->crtc)
				return route->dcp->crtc->base.dev;
	return NULL;
}

/*
 * Has a compositor (or boot splash) taken the display?  It paired its
 * connectors with CRTCs when it started and keeps that pairing, also
 * across a VT switch, where it drops DRM master but keeps the device
 * open; moving routes under it would hand connectors to pipelines driving
 * other displays.  So the routes are frozen while any open file has ever
 * been master, and thaw when the last such file is closed.
 *
 * Taken under dcp_typec_fabric_lock, next to the routing it decides, so
 * the order is the fabric lock, then filelist_mutex.  Nothing nests them
 * the other way: filelist_mutex only covers list edits and walks, and
 * drm_release() drops it before drm_file_free() calls postclose, which is
 * where a close takes the fabric lock.  drm_open() makes a file master
 * before adding it here, but its owner cannot have paired anything before
 * open() returns, and it re-probes on the hotplugs the moves send.
 */
static bool dcp_typec_frozen(struct drm_device *drm)
{
	struct drm_file *file;

	guard(mutex)(&drm->filelist_mutex);
	list_for_each_entry(file, &drm->filelist, lhead) {
		/* set under master_mutex, and only ever from false to true */
		if (READ_ONCE(file->was_master))
			return true;
	}

	return false;
}

/* Has a compositor (or boot splash) taken the display @dcp's pipeline is part of? */
bool dcp_typec_compositor(struct apple_dcp *dcp)
{
	return dcp->crtc && dcp_typec_frozen(dcp->crtc->base.dev);
}

/* Are the routes kept in compositor pairing order right now? */
bool dcp_typec_keep_order(void)
{
	struct drm_device *drm;

	if (!dcp_typec_ordered_dual_stream())
		return false;
	drm = dcp_typec_drm();
	if (!drm || !READ_ONCE(drm->registered))
		return false;
	return dcp_fabric_keep_order(true, true, dcp_typec_frozen(drm));
}

/*
 * Does a direct DP-alt display on @port wait for the DRM device to register
 * before it takes a pipeline?  It does while a pipeline the port can take is
 * a component of the apple DRM device (apple_dcp_joins_drm()) and that
 * device is not registered yet; dcp_typec_reorder() routes the waiting
 * displays once it is.  A display routed before that drives a pipeline that
 * no DRM device knows about yet; on T6000 such a pipeline was not powered off
 * before a deep sleep, as one is otherwise.  A port whose pipelines never
 * join the device (an adopted T8132 dcpext, the manual T6030 external
 * session) has nothing to wait for and is routed at once.
 */
bool dcp_typec_awaits_drm(struct apple_dcp_typec_port *port)
{
	struct apple_dcp_typec_route *route;
	struct drm_device *drm;

	KUNIT_STATIC_STUB_REDIRECT(dcp_typec_awaits_drm, port);
	list_for_each_entry(route, &port->routes, port_link) {
		if (!apple_dcp_joins_drm(route->dcp->dev->of_node))
			continue;
		drm = dcp_typec_any_drm();
		return !drm || !READ_ONCE(drm->registered);
	}
	return false;
}

/*
 * A USB-C display asked for the engine that helps @dcp's display. Once the pair
 * has stopped, hand it over; when nobody needs it any more, take it back.
 */
void dcp_peer_recall_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work), struct apple_dcp,
					     peer_recall_wq);
	struct apple_dcp *lent = READ_ONCE(dcp->peer_recalled);
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;
	bool waited = false, freed, again;

	scoped_guard(mutex, &dcp_typec_fabric_lock) {
		list_for_each_entry(port, &dcp_typec_ports, link) {
			if (port->owner || !port->dp_wanted || !port->dp_hpd ||
			    port->typec_yielded)
				continue;
			list_for_each_entry(route, &port->routes, port_link)
				waited |= route->dcp == lent;
		}
		again = dcp_peer_recall_run_v27(dcp, waited, &freed);
		if (freed)
			dcp_typec_pipeline_freed();
	}
	/* Not under the fabric lock: these take the modeset locks. */
	again |= dcp_peer_replug_run_v27(dcp);
	if (dcp->crtc)
		dcp_peer_limit_update_v27(dcp->crtc->base.dev);
	if (again)
		queue_delayed_work(system_freezable_wq, &dcp->peer_recall_wq,
				   msecs_to_jiffies(DCP_PEER_RECALL_POLL_MS));
}

/* A Thunderbolt tunnel holds its pipeline; direct moves never steal it. */
static bool dcp_typec_tunnel_held(struct apple_dcp *dcp)
{
	return dcp->active_typec_route && dcp->active_typec_route->tunnel;
}

struct apple_dcp_typec_route *
dcp_fabric_real_route(struct dcp_fabric_route *route)
{
	return route ? container_of(route, struct apple_dcp_typec_route, core) :
		       NULL;
}

void dcp_fabric_snapshot_port(struct apple_dcp_typec_port *port,
				     bool tunnel)
{
	struct apple_dcp_typec_route *route;
	struct dcp_fabric_route **tail = &port->core.routes;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	for (unsigned int i = 0; i < ARRAY_SIZE(port->slots); i++)
		port->core.owner[i] =
			port->slots[i] ? &port->slots[i]->core : NULL;
	port->core.preferred =
		port->preferred_route ? &port->preferred_route->core : NULL;
	port->core.wanted = port->dp_wanted && !port->typec_yielded;
	port->core.hpd = port->dp_hpd;
	port->core.candidate_crtcs[0] =
		port->connector ? port->connector->candidate_crtcs : 0;
	port->core.candidate_crtcs[1] =
		port->secondary_connector ?
			port->secondary_connector->candidate_crtcs :
			0;
	port->core.plan = &port->plan;
	list_for_each_entry(route, &port->routes, port_link) {
		struct apple_dcp *dcp = route->dcp;
		struct dcp_fabric_pipeline *pipeline = &dcp->fabric;

		pipeline->bound = !!dcp->crtc;
		pipeline->crtc_index =
			dcp->crtc ? drm_crtc_index(&dcp->crtc->base) : 0;
		/*
		 * The J613 internal pipe is a hybrid too, its panel being its
		 * fixed output, but not while the lid is closed and the panel
		 * off: the panel's connector reads disconnected then, and
		 * aquamarine gives a display on the left-front port the lowest
		 * free CRTC it can use, the internal pipe's (index 0, below
		 * dcpext's). Ranked as a plain pipeline, the route follows.
		 */
		pipeline->has_fixed = !!dcp->fixed_phy ||
			(dcp->clamshell && !READ_ONCE(dcp->clamshell_free));
		pipeline->fixed_busy = dcp_typec_route_busy(route);
		pipeline->owned = !!dcp->active_typec_route ||
				  dcp_typec_safe_held(dcp);
		pipeline->lent = dcp_peer_lent_v27(dcp, &pipeline->lent_active);
		pipeline->tunnel_held = dcp_typec_tunnel_held(dcp);
		pipeline->presence = dcp_hdmi_presence(dcp);
		pipeline->services_ready = tunnel ? dcp_tb_services_ready(dcp) :
						    !iomfb_m4_ext_failed(dcp);
		pipeline->external = dcp->external;
		route->core.pipeline = pipeline;
		route->core.tunnel = route->tunnel;
		route->core.dpin = route->tunnel_dpin;
		route->core.tunnel_clock_blocked = dcp_route_tunnel_clock_blocked(route);
		*tail = &route->core;
		tail = &route->core.next;
	}
	*tail = NULL;
}

/*
 * The pairing a compositor starting now would make, wherever the streams
 * sit at the moment: pipelines in CRTC index order, each to the first
 * stream that wants it.  A pipeline whose fixed output is live is left to
 * that output, unless a tunnel holds it: the output cannot have it back
 * then, and its connector reads disconnected.
 *
 * Tunnels are planned in connector order like any other stream, not
 * seated on the pipelines they hold: the compositor pairs their connectors
 * by order too, and seating them would plan the direct streams around
 * pairings it never makes.  A direct stream planned onto a pipeline a
 * tunnel holds cannot have it and stays dark, so it is left out and the
 * pass re-run, or every stream after it would be planned one pipeline
 * off.  Streams only ever drop out, so that settles within one pass per
 * port.  It also brings a tunnel's plan onto the pipeline it holds
 * wherever direct streams ahead of it were in the way.  A tunnel still
 * planned elsewhere cannot be brought there by any direct stream dropping
 * out, and the compositor pairs its connector wrongly whatever they do.
 */
static void dcp_typec_plan(struct drm_device *drm,
			   struct apple_dcp_typec_port *arriving, unsigned int dpin)
{
	struct apple_dcp_typec_port *port;
	struct dcp_fabric_port *ports = NULL, **port_tail = &ports;
	struct dcp_fabric_pipeline *pipelines = NULL,
				   **pipeline_tail = &pipelines;
	struct drm_crtc *crtc;

	list_for_each_entry(port, &dcp_typec_ports, link) {
		dcp_fabric_snapshot_port(port, false);
		*port_tail = &port->core;
		port_tail = &port->core.next;
	}
	*port_tail = NULL;
	drm_for_each_crtc(crtc, drm) {
		struct apple_dcp *dcp;

		if (t8132_ext_crtc(crtc))
			continue;
		dcp = platform_get_drvdata(to_apple_crtc(crtc)->dcp);
		if (!dcp->nr_typec_routes)
			continue;
		*pipeline_tail = &dcp->fabric;
		pipeline_tail = &dcp->fabric.next;
	}
	*pipeline_tail = NULL;
	dcp_fabric_plan(pipelines, ports, arriving ? &arriving->core : NULL,
			dpin);
	list_for_each_entry(port, &dcp_typec_ports, link) {
		port->target = dcp_fabric_real_route(port->plan.target[0]);
		port->secondary_target =
			dcp_fabric_real_route(port->plan.target[1]);
		port->plan_dark = port->plan.dark;
	}
}

/* Replay HPD to the pipeline a direct DP-alt port has just been given. */
void dcp_typec_port_attach(struct apple_dcp_typec_port *port)
{
	struct apple_dcp *dcp = port->owner->dcp;

	port->hpd = port->dp_hpd;
	if (!port->hpd)
		return;

	WRITE_ONCE(dcp->typec_cable_connected, true);
	if (dcp->typec_connector)
		dcp_dptx_connect_oob(to_platform_device(dcp->dev), 0);
}

/*
 * Is a pipeline @port has a route to being handed back to its panel (the lid
 * opened)? Until a compositor was told that the panel is back, the port
 * takes no other pipeline: see dcp_typec_handback_done().
 */
static bool dcp_typec_port_handback(struct apple_dcp_typec_port *port)
{
	struct apple_dcp_typec_route *route;

	list_for_each_entry(route, &port->routes, port_link)
		if (route->dcp->clamshell && dcp_clamshell_handback(route->dcp))
			return true;
	return false;
}

/*
 * The pipeline a port without one takes: the one it last had if that is
 * free, as a compositor keeps a reconnected connector's CRTC, otherwise the
 * best-ranked free one.  Without dual-stream docks a free Type-C-only
 * pipeline comes first even when the port last had the hybrid, which an HDMI
 * display needs, unless the route would only follow its CRTC to the hybrid
 * (see dcp_fabric_score()).  With none free, one that only helps another
 * display is asked back, and taken here if that display does not use it.
 */
static struct apple_dcp_typec_route *
dcp_typec_free_route(struct apple_dcp_typec_port *port)
{
	struct dcp_fabric_policy policy = {
		.dual_stream = dcp_typec_ordered_dual_stream(),
		.follow = dcp_typec_port_follows(port),
		.hybrid_first = dcp_typec_hybrid_first(),
	};
	struct apple_dcp_typec_route *route;

	/* Its display would come up before the panel does. */
	if (dcp_typec_port_handback(port))
		return NULL;
	dcp_fabric_snapshot_port(port, false);
	route = dcp_fabric_real_route(dcp_fabric_free_route(&port->core, &policy));
	if (route)
		return route;
	policy.recall = true;
	route = dcp_fabric_real_route(dcp_fabric_free_route(&port->core, &policy));
	return route && dcp_peer_recall_v27(route->dcp) ? route : NULL;
}

/*
 * Mark the pipeline each display that waits for the DRM device to register
 * (dcp_typec_awaits_drm()) takes once it has.  Such a pipeline has no route
 * and nothing connected yet, so it reads as idle, but it is spoken for.  An
 * HDMI display wider than one pipe that came up in the meantime would reserve
 * it as its peer, lose the reservation again when the waiting display was
 * routed (dcp_typec_route_activate()), and stay at one pipe's width with
 * another processor idle: the J773s with a 7680x2160 display on HDMI and a
 * display on a Type-C port, both connected at boot.
 *
 * Only a pipeline that is free now is marked: nothing is recalled for a
 * display that is not routed yet (compare dcp_typec_free_route()).
 */
void dcp_typec_note_awaited(void)
{
	struct dcp_fabric_policy policy = {
		.dual_stream = dcp_typec_ordered_dual_stream(),
		.hybrid_first = dcp_typec_hybrid_first(),
	};
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;

	lockdep_assert_held(&dcp_typec_fabric_lock);

	list_for_each_entry(port, &dcp_typec_ports, link)
		list_for_each_entry(route, &port->routes, port_link)
			WRITE_ONCE(route->dcp->typec_awaited, false);

	list_for_each_entry(port, &dcp_typec_ports, link) {
		if (port->owner || !port->dp_wanted || !port->dp_hpd ||
		    port->typec_yielded || !dcp_typec_awaits_drm(port) ||
		    dcp_typec_port_handback(port))
			continue;
		policy.follow = dcp_typec_port_follows(port);
		dcp_fabric_snapshot_port(port, false);
		route = dcp_fabric_real_route(dcp_fabric_free_route(&port->core, &policy));
		if (route)
			WRITE_ONCE(route->dcp->typec_awaited, true);
	}
}

/*
 * Route the direct DP-alt ports left waiting for a pipeline.  Their DP
 * state is not reported again while it stays the same, so nothing else
 * would.  Each goes back to the pipeline it last had if that is free, as
 * a compositor keeps a reconnected connector's CRTC, and otherwise takes
 * the lowest free one, the CRTC a compositor gives a new connector.
 */
void dcp_typec_route_waiting(void)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;

	list_for_each_entry(port, &dcp_typec_ports, link) {
		struct dcp_fabric_port state = {
			.owner[0] = port->owner ? &port->owner->core : NULL,
			.wanted = port->dp_wanted && !port->typec_yielded,
			.hpd = port->dp_hpd,
		};

		if (!dcp_fabric_waiting(&state))
			continue;
		/* Not before the DRM device registers: dcp_typec_reorder() does it then. */
		if (dcp_typec_awaits_drm(port))
			continue;

		route = dcp_typec_free_route(port);
		if (!route || dcp_typec_route_activate(route, route->xbar))
			continue;
		port->owner = route;
		if (port->busy_noted) {
			const char *label = NULL;

			of_property_read_string(port->connector_np, "label", &label);
			dev_info(route->dcp->dev, "the display on %s takes over this pipeline\n",
				 label ?: "a USB-C port");
		}
		port->busy_noted = false;

		dcp_typec_port_attach(port);
	}
}

/*
 * Prefer connector order when placing Type-C streams before a DRM master
 * starts. This is an allocation policy, not a promise about the CRTC that
 * userspace must choose: each connected encoder advertises only its actual
 * route, and atomic encoder selection checks that ownership. Route changes
 * publish the new mask through hotplug; the plan uses candidate_crtcs so
 * narrowing the advertised mask does not remove hardware routing choices.
 *
 * Only direct DP-alt routes move: each goes to exactly its planned
 * pipeline.  A Thunderbolt tunnel never moves once set up, so where one
 * sits on a pipeline planned for a direct stream, or the plan has nothing
 * for it, that stream stays unrouted and its connector disconnected.
 * Placing it on some other pipeline would have the compositor cross both
 * displays; dark is the better failure.  @arriving/@dpin is a tunnel
 * stream asking for a pipeline, planned like any other; its route is
 * returned for apple_dcp_tb_dp_tunnel() to set up, or NULL if the plan
 * has none for it or another tunnel holds that one.
 *
 * A move is an unplug and replug.  Every route that moves is taken down
 * first, so that two never share a pipeline midway, then each goes up on
 * its new pipeline with its HPD replayed; the hotplugs this sends make
 * fbdev and userspace re-probe.
 */
struct dcp_rebalance_context {
	struct drm_device *drm;
	struct apple_dcp_typec_port *arriving;
	unsigned int dpin;
	struct apple_dcp_typec_route *planned;
};

struct dcp_deactivate_context {
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *owner;
	struct apple_dcp *dcp;
};

static int dcp_rebalance_route_deactivate(void *data)
{
	struct dcp_deactivate_context *ctx = data;

	return dcp_typec_route_deactivate(ctx->owner);
}

static bool dcp_rebalance_route_selected(void *data)
{
	struct dcp_deactivate_context *ctx = data;

	return ctx->owner->selected;
}

static bool dcp_rebalance_fixed_live(void *data)
{
	struct dcp_deactivate_context *ctx = data;
	struct apple_dcp *dcp = ctx->dcp;

	return dcp->hdmi_hpd && dcp->active && gpiod_get_value_cansleep(dcp->hdmi_hpd);
}

static void dcp_rebalance_keep_owner(void *data)
{
	struct dcp_deactivate_context *ctx = data;

	dcp_typec_port_attach(ctx->port);
}

static void dcp_rebalance_clear_owner(void *data)
{
	struct dcp_deactivate_context *ctx = data;

	ctx->port->owner = NULL;
}

static void dcp_rebalance_connect_fixed(void *data)
{
	struct dcp_deactivate_context *ctx = data;

	dcp_dptx_connect(ctx->dcp, 0);
}

static const struct dcp_fabric_deactivate_ops dcp_rebalance_deactivate_ops = {
	.deactivate = dcp_rebalance_route_deactivate,
	.selected = dcp_rebalance_route_selected,
	.fixed_live = dcp_rebalance_fixed_live,
	.keep_owner = dcp_rebalance_keep_owner,
	.clear_owner = dcp_rebalance_clear_owner,
	.connect_fixed = dcp_rebalance_connect_fixed,
};

static void dcp_rebalance_plan(void *data)
{
	struct dcp_rebalance_context *ctx = data;

	dcp_typec_plan(ctx->drm, ctx->arriving, ctx->dpin);
	if (ctx->arriving) {
		ctx->planned = ctx->dpin ? ctx->arriving->secondary_target : ctx->arriving->target;
		if (ctx->planned && dcp_typec_tunnel_held(ctx->planned->dcp)) {
			ctx->planned = NULL;
			dcp_typec_plan(ctx->drm, NULL, 0);
		}
	}
}

static void *dcp_rebalance_first(void *data)
{
	return list_first_entry_or_null(&dcp_typec_ports, struct apple_dcp_typec_port, link);
}

static void *dcp_rebalance_next(void *data, void *entry)
{
	struct apple_dcp_typec_port *port = entry;

	return list_is_last(&port->link, &dcp_typec_ports) ? NULL : list_next_entry(port, link);
}

static bool dcp_rebalance_deactivate(void *data, void *entry)
{
	struct apple_dcp_typec_port *port = entry;
	struct apple_dcp_typec_route *owner = port->owner;
	struct apple_dcp *dcp;
	struct dcp_deactivate_context ctx;
	int ret;

	/* A port in SAFE keeps its owner until the set phase completes. */
	if (port->safe_pending)
		return false;
	if (!dcp_fabric_movable(owner ? &owner->core : NULL,
				port->target ? &port->target->core : NULL))
		return false;
	dcp = owner->dcp;
	dev_info(dcp->dev, "re-routing %pOF from %s to %s\n",
		 port->connector_np, dev_name(dcp->dev),
		 port->target ? dev_name(port->target->dcp->dev) : "none");
	if (port->hpd || dcp->typec_cable_connected ||
	    (dcp->typec_connector && dcp->typec_connector->connected)) {
		ret = dcp_dptx_disconnect_oob(to_platform_device(dcp->dev), 0);
		/* H17P external pipes keep their own stop recovery, as before. */
		if (ret && !dcp_is_retained_external(dcp)) {
			/*
			 * The display was reported gone before the firmware
			 * refused. A connect, which announces it again, skips a
			 * port that is still connected: release it first, as
			 * dcp_fabric_hdmi_sleep_release() does.
			 */
			if (port->dp_hpd) {
				if (READ_ONCE(dcp->dptxport[0].connected))
					dcp_dptx_disconnect(dcp, 0);
				dcp_typec_port_attach(port);
			}
			return true;
		}
	}
	port->hpd = false;
	ctx.port = port;
	ctx.owner = owner;
	ctx.dcp = dcp;
	return dcp_fabric_run_deactivate(&dcp_rebalance_deactivate_ops, &ctx);
}

static bool dcp_rebalance_activate(void *data, void *entry)
{
	struct dcp_rebalance_context *ctx = data;
	struct apple_dcp_typec_port *port = entry;
	struct apple_dcp_typec_route *route = port->target;

	if (port->owner || !port->dp_wanted || !port->dp_hpd || port == ctx->arriving)
		return false;
	if (!route || !dcp_typec_route_available(route)) {
		port->applied_valid = false;
		return false;
	}
	if (dcp_typec_route_activate(route, route->xbar)) {
		port->applied_valid = false;
		return true;
	}
	port->owner = route;
	port->preferred_route = route;
	dcp_typec_port_attach(port);
	return false;
}

static const struct dcp_fabric_rebalance_ops dcp_rebalance_ops = {
	.plan = dcp_rebalance_plan,
	.first = dcp_rebalance_first,
	.next = dcp_rebalance_next,
	.deactivate = dcp_rebalance_deactivate,
	.activate = dcp_rebalance_activate,
};

struct apple_dcp_typec_route *
dcp_typec_rebalance_locked(struct apple_dcp_typec_port *arriving, unsigned int dpin)
{
	struct dcp_rebalance_context ctx = {
		.drm = dcp_typec_drm(),
		.arriving = arriving,
		.dpin = dpin,
	};

	lockdep_assert_held(&dcp_typec_fabric_lock);
	dcp_fabric_run_rebalance(&dcp_rebalance_ops, &ctx);
	return ctx.planned;
}

struct dcp_dsc_context {
	struct dcp_rebalance_context base;
	struct dcp_dsc_move {
		struct apple_dcp_typec_port *port;
		struct apple_dcp_typec_route *from;
		struct apple_dcp_typec_route *to;
	} moves[2];
	unsigned int nr_moves;
	bool planned;
	bool restoring;
};

/* The move first, then, should a step of it fail, everything back. */
static void dcp_dsc_plan(void *data)
{
	struct dcp_dsc_context *ctx = container_of(data, struct dcp_dsc_context, base);
	struct apple_dcp_typec_port *port;

	list_for_each_entry(port, &dcp_typec_ports, link)
		port->target = port->owner;
	for (unsigned int i = 0; i < ctx->nr_moves; i++) {
		struct dcp_dsc_move *move = &ctx->moves[i];

		move->port->target = ctx->planned ? move->from : move->to;
	}
	ctx->restoring = ctx->planned;
	ctx->planned = true;
}

/* A pipeline that HDMI took meanwhile fails the move too. What can go back does. */
static bool dcp_dsc_activate(void *data, void *entry)
{
	struct dcp_dsc_context *ctx = container_of(data, struct dcp_dsc_context, base);
	struct apple_dcp_typec_port *port = entry;
	bool failed = dcp_rebalance_activate(data, entry);

	if (ctx->restoring)
		return false;
	return failed || (!port->owner && port->target && port->dp_wanted && port->dp_hpd);
}

static const struct dcp_fabric_rebalance_ops dcp_dsc_ops = {
	.plan = dcp_dsc_plan,
	.first = dcp_rebalance_first,
	.next = dcp_rebalance_next,
	.deactivate = dcp_rebalance_deactivate,
	.activate = dcp_dsc_activate,
};

static u32 dcp_mode_full_colour_depth(const struct dcp_display_mode *mode)
{
	u32 depth = 0;

	for (unsigned int i = 0; i < mode->nr_colors; i++) {
		const struct dcp_color_entry *color = &mode->colors[i];

		if (color->eotf == DCP_EOTF_SDR_GAMMA && !(color->flags & DCP_COLOR_FLAG_UNSAFE) &&
		    (color->format == DCP_COLOR_FORMAT_RGB ||
		     color->format == DCP_COLOR_FORMAT_YCBCR444))
			depth = max_t(u32, depth, color->depth);
	}
	return depth;
}

static bool dcp_catalog_has_dsc(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp->modes_lock);
	for (unsigned int i = 0; i < dcp->nr_modes; i++)
		for (unsigned int j = 0; j < dcp->modes[i].nr_colors; j++)
			if (dcp->modes[i].colors[j].flags & DCP_COLOR_FLAG_DSC)
				return true;
	return false;
}

/*
 * Is the display on @dcp offered less colour at its fastest timing than at a
 * slower one, and no DSC, although it could decompress it?
 */
bool dcp_display_lacks_dsc(struct apple_dcp *dcp)
{
	u32 deepest = 0, fastest_depth = 0;
	int fastest = 0;
	u8 dsc = 0;

	scoped_guard(mutex, &dcp->modes_lock) {
		if (!dcp->modes_admitted || dcp_catalog_has_dsc(dcp))
			return false;
		for (unsigned int i = 0; i < dcp->nr_modes; i++) {
			const struct dcp_display_mode *mode = &dcp->modes[i];
			u32 depth = dcp_mode_full_colour_depth(mode);

			if (!mode->nr_colors)
				continue;
			deepest = max(deepest, depth);
			if (mode->mode.clock > fastest) {
				fastest = mode->mode.clock;
				fastest_depth = depth;
			} else if (mode->mode.clock == fastest) {
				fastest_depth = max(fastest_depth, depth);
			}
		}
	}
	return fastest_depth < deepest && !dcp_dpcd_read(dcp, DP_DSC_SUPPORT, &dsc, sizeof(dsc)) &&
	       (dsc & DP_DSC_DECOMPRESSION_IS_SUPPORTED);
}

/* A display not described yet may still need DSC. */
static bool dcp_display_may_need_dsc(struct apple_dcp *dcp)
{
	guard(mutex)(&dcp->modes_lock);
	return !dcp->modes_admitted || !dcp->nr_modes || dcp_catalog_has_dsc(dcp);
}

static bool dcp_is_hybrid(struct apple_dcp *dcp)
{
	return dcp->fixed_phy && dcp->hdmi_hpd;
}

static bool dcp_paired(struct apple_dcp *dcp)
{
	return READ_ONCE(dcp->peer_reserved) || READ_ONCE(dcp->peer_owner) ||
	       READ_ONCE(dcp->peer_recalled) || READ_ONCE(dcp->peer_recaller) ||
	       READ_ONCE(dcp->peer_parked) || READ_ONCE(dcp->peer_parker);
}

static bool dcp_dsc_pipeline_usable(struct apple_dcp *dcp)
{
	return dcp->crtc && READ_ONCE(dcp->typec_work_enabled) && !READ_ONCE(dcp->quiescing) &&
	       !READ_ONCE(dcp->crashed) && !READ_ONCE(dcp->ext_dead) && !dcp_paired(dcp);
}

/* One direct display, plugged in and shown by a pipeline that works. */
static bool dcp_typec_port_settled(struct apple_dcp_typec_port *port)
{
	if (!port->owner || port->owner->tunnel || port->secondary_owner || port->split_dcp ||
	    port->safe_pending || port->sleep_held || port->dpms_off_unplug_held ||
	    !port->dp_wanted || !port->dp_hpd || !port->hpd)
		return false;
	return dcp_dsc_pipeline_usable(port->owner->dcp);
}

static struct apple_dcp_typec_route *
dcp_typec_direct_route(struct apple_dcp_typec_port *port, struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route = dcp_typec_port_route(port, dcp);

	/* An HDMI display that has just left may still come back. */
	if (!route || route->core.tunnel_only || dcp_typec_route_no_dp_alt(route) ||
	    dcp_typec_route_busy(route) || dcp_hdmi_presence(dcp) != DCP_FABRIC_ABSENT)
		return NULL;
	return route;
}

static bool dcp_dsc_find_free(struct dcp_dsc_context *ctx, struct apple_dcp_typec_port *port)
{
	struct apple_dcp_typec_route *route;

	list_for_each_entry(route, &port->routes, port_link) {
		struct apple_dcp *dcp = route->dcp;

		if (dcp->fixed_phy || !dcp_dsc_pipeline_usable(dcp) ||
		    !dcp_typec_direct_route(port, dcp) || !dcp_typec_route_available(route))
			continue;
		ctx->moves[0] = (struct dcp_dsc_move){ port, port->owner, route };
		ctx->nr_moves = 1;
		return true;
	}
	return false;
}

static bool dcp_dsc_find_exchange(struct dcp_dsc_context *ctx, struct apple_dcp_typec_port *port)
{
	struct apple_dcp_typec_port *other;

	list_for_each_entry(other, &dcp_typec_ports, link) {
		struct apple_dcp_typec_route *to, *back;

		if (other == port || other->dsc_moved || !dcp_typec_port_settled(other) ||
		    other->owner->dcp->fixed_phy ||
		    dcp_display_may_need_dsc(other->owner->dcp))
			continue;
		to = dcp_typec_direct_route(port, other->owner->dcp);
		back = dcp_typec_direct_route(other, port->owner->dcp);
		if (!to || !back)
			continue;
		ctx->moves[0] = (struct dcp_dsc_move){ port, port->owner, to };
		ctx->moves[1] = (struct dcp_dsc_move){ other, other->owner, back };
		ctx->nr_moves = 2;
		return true;
	}
	return false;
}

/*
 * Give the display on the hybrid @hyb, which lacks DSC there, a free
 * Type-C-only pipeline, or that of a display without a use for DSC.
 */
bool dcp_typec_dsc_move_locked(struct apple_dcp *hyb)
{
	struct dcp_dsc_context ctx = {};
	struct apple_dcp_typec_port *port;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	/* These decide on their own which pipeline a display has. */
	if (dcp_typec_fixed_crtcs() || dcp_typec_ordered_dual_stream() ||
	    dcp_typec_hybrid_first() || dcp_typec_follows_crtc(hyb))
		return false;
	list_for_each_entry(port, &dcp_typec_ports, link)
		if (port->owner && port->owner->dcp == hyb)
			break;
	if (list_entry_is_head(port, &dcp_typec_ports, link) || port->dsc_moved ||
	    !dcp_typec_port_settled(port))
		return false;
	if (!dcp_dsc_find_free(&ctx, port) && !dcp_dsc_find_exchange(&ctx, port))
		return false;

	dev_info(hyb->dev, "the display on %pOF lacks DSC on this pipeline\n", port->connector_np);
	for (unsigned int i = 0; i < ctx.nr_moves; i++)
		ctx.moves[i].port->dsc_moved = true;
	dcp_fabric_run_rebalance(&dcp_dsc_ops, &ctx.base);
	/* One that could not even go back takes any pipeline that is free. */
	dcp_typec_route_waiting();
	return true;
}

/*
 * A hybrid may not compress a Type-C display's stream where a Type-C-only
 * pipeline does. A move is an unplug and replug, so neither display it takes
 * is moved again before DSC is seen to be offered there or its cable leaves.
 */
void dcp_typec_dsc_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(work, struct apple_dcp, typec_dsc_wq);
	u64 generation = READ_ONCE(dcp->typec_generation);
	struct apple_dcp_typec_port *port;

	if (!dcp_is_hybrid(dcp)) {
		bool has_dsc;

		guard(mutex)(&dcp_typec_fabric_lock);
		scoped_guard(mutex, &dcp->modes_lock)
			has_dsc = dcp->modes_admitted && dcp_catalog_has_dsc(dcp);
		list_for_each_entry(port, &dcp_typec_ports, link) {
			/* A move to here helps, so none goes on back and forth. */
			if (has_dsc)
				port->dsc_moved = false;
			/* A display on a hybrid may have waited for this one's description. */
			if (port->owner && dcp_is_hybrid(port->owner->dcp))
				queue_work(system_freezable_wq, &port->owner->dcp->typec_dsc_wq);
		}
		return;
	}
	/* Asks the display, so not under the fabric's lock. */
	if (!READ_ONCE(dcp->active_typec_route) || !dcp_display_lacks_dsc(dcp))
		return;
	guard(mutex)(&dcp_typec_fabric_lock);
	if (!READ_ONCE(dcp_fabric_sleeping) && generation == READ_ONCE(dcp->typec_generation))
		dcp_typec_dsc_move_locked(dcp);
}

void dcp_typec_display_described(struct apple_dcp *dcp)
{
	if (READ_ONCE(dcp->active_typec_route))
		queue_work(system_freezable_wq, &dcp->typec_dsc_wq);
}

static void dcp_typec_kick_hdmi_reclaim(void)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	list_for_each_entry(port, &dcp_typec_ports, link) {
		route = port->owner;
		if (!route || !dcp_typec_follows_crtc(route->dcp))
			continue;
		if (route->dcp->hdmi_hpd &&
		    gpiod_get_value_cansleep(route->dcp->hdmi_hpd) > 0)
			queue_work(system_freezable_wq, &route->dcp->hdmi_reclaim_wq);
	}
}

/*
 * A route has let its pipeline go.  Until a compositor owns the display of a
 * dual-stream machine the plan places everything anew; otherwise the
 * pipeline goes to a port left waiting for one, or to a borrowed hybrid
 * whose HDMI display waited for a free pipeline.  The caller has already
 * handed a hybrid back to a live HDMI display.
 */
void dcp_typec_pipeline_freed(void)
{
	if (dcp_fabric_capacity_action(dcp_typec_keep_order()) == DCP_FABRIC_REBALANCE) {
		dcp_typec_rebalance_locked(NULL, 0);
	} else {
		dcp_typec_route_waiting();
		dcp_typec_kick_hdmi_reclaim();
	}
}

/*
 * Re-run the pairing pass from outside the fabric: once DRM is registered,
 * as the displays waiting for that are routed now, and when the last
 * compositor or boot splash has closed the device, as the next one pairs
 * the connectors from scratch.  Where the routes keep no connector order
 * (single-stream wiring, such as T6000), or a compositor already holds the
 * device, the waiting displays take free pipelines as they do when one is
 * let go of.
 */
void dcp_typec_reorder(void)
{
	guard(mutex)(&dcp_typec_fabric_lock);

	if (dcp_typec_keep_order())
		dcp_typec_rebalance_locked(NULL, 0);
	else
		dcp_typec_route_waiting();
	/* Nothing waits for the DRM device any more. */
	dcp_typec_note_awaited();
}

static int dcp_typec_port_busy(struct apple_dcp_typec_port *port,
			       struct apple_dcp *dcp);
static void dcp_typec_clamshell_settle(void);
static void dcp_typec_clamshell_serve_waiting(void);

/*
 * The J613 internal pipe became free for a Type-C display (lid closed, panel
 * off) or is its panel's again (the lid opens). Free: it takes a port left
 * waiting for a pipeline, as any pipeline that is let go of, ranked before
 * dcpext while it is free (see dcp_fabric_snapshot_port()); and before a
 * compositor owns the displays (boot with the lid closed), a display that
 * took dcpext on the left-front port moves to it, where the compositor will
 * pair that display (dcp_typec_clamshell_settle()); once a compositor runs,
 * that display moves only if another one waits for dcpext
 * (dcp_typec_clamshell_serve_waiting()). Its panel's again: the
 * display it drives lets go of it (powered off first), and goes to another
 * free pipeline or waits again, once a compositor has given the panel its
 * CRTC back (dcp_typec_handback_done()).
 */
void dcp_typec_pipeline_changed(struct apple_dcp *dcp)
{
	unsigned int i;

	guard(mutex)(&dcp_typec_fabric_lock);

	if (!dcp_typec_route_fixed_output_busy(&dcp->typec_routes[0])) {
		dcp_typec_pipeline_freed();
		dcp_typec_clamshell_settle();
		dcp_typec_clamshell_serve_waiting();
		return;
	}
	for (i = 0; i < dcp->nr_typec_routes; i++) {
		struct apple_dcp_typec_route *route = &dcp->typec_routes[i];
		struct apple_dcp_typec_port *port = route->port;

		if (port->owner != route || route->tunnel)
			continue;
		dcp_clamshell_leaving(dcp, port->connector);
		iomfb_v14_7_typec_power_off(dcp);
		/* The display loses this pipeline, and its CRTC, for good. */
		if (port->hpd || dcp->typec_cable_connected ||
		    (dcp->typec_connector && dcp->typec_connector->connected))
			dcp_dptx_unplug_oob(to_platform_device(dcp->dev), 0);
		port->hpd = false;
		/* Idle is unproven: the port keeps the route until it lets go of it. */
		if (dcp_typec_route_deactivate(route))
			continue;
		port->owner = NULL;
		port->applied_valid = false;
		/*
		 * Another pipeline may be free by now. While a compositor
		 * still has to give the panel its CRTC back, the display
		 * waits for dcp_typec_handback_done().
		 */
		dcp_typec_pipeline_freed();
		if (!port->owner && port->dp_wanted && port->dp_hpd) {
			port->busy_noted = false;
			dcp_typec_port_busy(port, dcp);
		}
	}
}

/*
 * A compositor was told that @dcp's panel is back, or the lid closed again:
 * the displays on the ports @dcp has a route to, which waited for that, take
 * a free pipeline now, or wait for one with the usual line.
 */
void dcp_typec_handback_done(struct apple_dcp *dcp)
{
	unsigned int i;

	guard(mutex)(&dcp_typec_fabric_lock);

	dcp_typec_pipeline_freed();
	for (i = 0; i < dcp->nr_typec_routes; i++) {
		struct apple_dcp_typec_port *port = dcp->typec_routes[i].port;

		if (!port->owner && port->dp_wanted && port->dp_hpd)
			dcp_typec_port_busy(port, dcp);
	}
}

int dcp_typec_route_prepare(struct typec_mux_dev *mux,
				   struct typec_mux_state *state)
{
	struct apple_dcp_typec_route *route = typec_mux_get_drvdata(mux);
	struct apple_dcp_typec_port *port = route->port;
	struct apple_dcp *dcp;
	int ret;

	guard(mutex)(&dcp_typec_fabric_lock);
	if (state->mode != TYPEC_STATE_SAFE)
		return port->safe_pending ? -EAGAIN : 0;
	if (!port->owner || port->owner->tunnel)
		return 0;
	dcp = port->owner->dcp;
	/* Stop new admission, but retain the owner until the set phase succeeds. */
	if (!port->safe_pending)
		port->safe_finish_ready = false;
	port->safe_pending = true;
	port->applied_valid = false;
	port->dp_wanted = false;
	port->dp_hpd = false;
	if (port->dpms_off_unplug_held) {
		port->dpms_off_unplug_held = false;
		port->dpms_off_unplug_paused = false;
		cancel_delayed_work(&port->dpms_off_unplug_wq);
	}
	/* HPD absence alone is not proof of a completed firmware shutdown. */
	if (dcp_is_retained_external(dcp)) {
		scoped_guard(mutex, &dcp->external_lock) {
			if (dcp->external_error)
				return dcp->external_error;
			if (!dcp->external_cable && dcp->external_stopped &&
			    !READ_ONCE(dcp->dptxport[0].connected)) {
				port->hpd = false;
				return 0;
			}
		}
	}
	ret = dcp_dptx_unplug_oob(to_platform_device(dcp->dev), 0);
	if (ret)
		return ret;
	port->hpd = false;
	return 0;
}

/*
 * A T8142 external processor (firmware 27) behind a Type-C PHY of the T8122
 * generation: the firmware probes AUX as soon as its route is offered, so the
 * route is applied only once the PHY has finished its own mode change.
 */
bool dcp_t8142_ext(struct apple_dcp *dcp)
{
	return dcp->fw_compat == DCP_FIRMWARE_V_27_0 &&
	       dcp->hw.typec_route_after_phy;
}

static int dcp_typec_route_apply(struct typec_mux_dev *mux,
				 struct typec_mux_state *state);

int dcp_typec_route_finish(struct typec_mux_dev *mux,
				  struct typec_mux_state *state)
{
	struct apple_dcp_typec_route *route = typec_mux_get_drvdata(mux);
	struct apple_dcp_typec_port *port = route->port;
	int ret;

	/* Every provider's set phase (including the PHY) has completed. */
	if (dcp_t8142_ext(route->dcp) && state->mode != TYPEC_STATE_SAFE)
		return dcp_typec_route_apply(mux, state);

	guard(mutex)(&dcp_typec_fabric_lock);
	if (state->mode != TYPEC_STATE_SAFE || !port->safe_pending ||
	    port->safe_finish_ready)
		return 0;
	ret = port->owner ? dcp_typec_route_deactivate(port->owner) : 0;
	if (ret)
		return ret;
	port->safe_finish_ready = true;
	return 0;
}

void dcp_typec_route_commit(struct typec_mux_dev *mux,
				   struct typec_mux_state *state)
{
	struct apple_dcp_typec_port *port =
		((struct apple_dcp_typec_route *)typec_mux_get_drvdata(mux))->port;

	guard(mutex)(&dcp_typec_fabric_lock);
	if (state->mode != TYPEC_STATE_SAFE || !port->safe_pending)
		return;
	if (port->owner)
		port->preferred_route = port->owner;
	port->owner = NULL;
	port->dsc_moved = false;
	port->safe_pending = false;
	port->safe_finish_ready = false;
	port->applied_alt = state->alt;
	port->applied_mode = state->mode;
	port->applied_status = 0;
	port->applied_conf = 0;
	port->applied_valid = true;
	dcp_typec_pipeline_freed();
}

/*
 * A DP display on @port gets no pipeline: every one that could drive it
 * drives another display. Say so once per plug, with the display's HPD up;
 * the port controller only logs the -ENOSPC. When one of those displays goes,
 * the freed pipeline takes a waiting display without a replug (see
 * dcp_typec_pipeline_freed()).
 */
static int dcp_typec_port_busy(struct apple_dcp_typec_port *port,
			       struct apple_dcp *dcp)
{
	const char *label = NULL;

	/* This tree reports a port without a pipeline as -ENOSPC. */
	if (port->busy_noted || dcp_typec_port_handback(port))
		return -ENOSPC;
	port->busy_noted = true;
	of_property_read_string(port->connector_np, "label", &label);
	dev_info(dcp->dev,
		 "display on %s waits for a free external display pipeline (each one drives another display or has failed); it lights up on its own when one of those displays is unplugged\n",
		 label ?: "a USB-C port");
	return -ENOSPC;
}

/*
 * Move the display on @port from @from (dcpext) to @to, the free J613
 * internal pipe: an unplug and replug, as any move. Returns whether @from
 * was let go of.
 */
static bool dcp_typec_clamshell_move(struct apple_dcp_typec_port *port,
				     struct apple_dcp_typec_route *from,
				     struct apple_dcp_typec_route *to)
{
	struct apple_dcp *dcp = from->dcp;
	int ret;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (port->hpd || dcp->typec_cable_connected ||
	    (dcp->typec_connector && dcp->typec_connector->connected)) {
		ret = dcp_dptx_disconnect_oob(to_platform_device(dcp->dev), 0);
		if (ret)
			return false;
	}
	port->hpd = false;
	ret = dcp_typec_route_deactivate(from);
	if (ret)
		return false;
	port->owner = NULL;
	port->applied_valid = false;
	port->preferred_route = to;
	/* @from is free now, whether the internal pipe takes over or not */
	if (dcp_typec_route_activate(to, to->xbar)) {
		port->busy_noted = false;
		dcp_typec_port_busy(port, to->dcp);
		return true;
	}
	port->owner = to;
	dcp_typec_port_attach(port);
	return true;
}

/*
 * J613 with the lid closed: a display arriving on @port can only have
 * dcpext, which drives the display on the left-front port, and the internal
 * pipe, which only reaches that port, is free. Move the left-front
 * display to the internal pipe (an unplug and replug, as any move), so that
 * dcpext is free for @port. Only then: nothing moves otherwise. Returns
 * whether a pipeline @port can have was let go of.
 */
static bool dcp_typec_clamshell_make_room(struct apple_dcp_typec_port *port)
{
	struct apple_dcp_typec_port *other;
	struct apple_dcp_typec_route *route, *from, *to;
	struct apple_dcp *dcp;
	bool reachable;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (!port->dp_hpd)
		return false;
	list_for_each_entry(other, &dcp_typec_ports, link) {
		from = other->owner;
		if (other == port || !from || from->tunnel || other->secondary_owner ||
		    from->dcp->clamshell)
			continue;
		/* @port could have the pipeline @other has... */
		reachable = false;
		list_for_each_entry(route, &port->routes, port_link)
			reachable |= route->dcp == from->dcp && !route->tunnel;
		if (!reachable)
			continue;
		/* ...and @other could have the free internal pipe instead. */
		to = NULL;
		list_for_each_entry(route, &other->routes, port_link)
			if (route->dcp->clamshell && !route->tunnel &&
			    dcp_typec_route_available(route))
				to = route;
		if (!to)
			continue;

		dcp = from->dcp;
		dev_info(dcp->dev, "lid closed: the display on %pOF moves to the internal pipe, so that this pipeline can drive the one on %pOF\n",
			 other->connector_np, port->connector_np);
		return dcp_typec_clamshell_move(other, from, to);
	}
	return false;
}

/*
 * Before a compositor owns the displays (boot with the lid closed): a
 * display on the left-front port that took dcpext before the internal pipe
 * was free moves to the internal pipe, the CRTC aquamarine will pair it
 * with (the lowest free one it can use while the panel's connector reads
 * disconnected). Once a compositor runs it keeps the CRTC it gave the
 * display, so nothing moves then.
 */
static void dcp_typec_clamshell_settle(void)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route, *from, *to;
	struct drm_device *drm;
	bool moved = false;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	/*
	 * Not dcp_typec_drm(): that one only answers on dual-stream machines
	 * (every port with a second connector), so on J613 it never found the
	 * device and this moved displays under a running compositor.
	 */
	drm = dcp_typec_any_drm();
	if (drm && dcp_typec_frozen(drm))
		return;
	list_for_each_entry(port, &dcp_typec_ports, link) {
		from = port->owner;
		if (!from || from->tunnel || port->secondary_owner ||
		    from->dcp->clamshell)
			continue;
		to = NULL;
		list_for_each_entry(route, &port->routes, port_link)
			if (route->dcp->clamshell && !route->tunnel &&
			    dcp_typec_route_available(route))
				to = route;
		if (!to)
			continue;
		dev_info(from->dcp->dev, "lid closed, before a compositor started: the display on %pOF moves to the internal pipe, where the compositor will pair it\n",
			 port->connector_np);
		moved |= dcp_typec_clamshell_move(port, from, to);
	}
	/* dcpext is free now: a display waiting for it takes it */
	if (moved)
		dcp_typec_route_waiting();
}

/*
 * The internal pipe became free with the lid closed while a display waits
 * for dcpext, which drives the display on the left-front port (the lid was
 * opened, both were plugged in, the second one waited): move the left-front
 * display to the internal pipe and give dcpext to the one waiting, as when
 * that display arrives with the lid already closed
 * (dcp_typec_clamshell_make_room()). Nothing moves when nothing waits: the
 * compositor keeps the display where it is.
 */
static void dcp_typec_clamshell_serve_waiting(void)
{
	struct apple_dcp_typec_port *port;
	bool moved = false;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	list_for_each_entry(port, &dcp_typec_ports, link) {
		if (port->owner || port->secondary_owner || !port->dp_wanted ||
		    !port->dp_hpd || dcp_typec_free_route(port))
			continue;
		moved |= dcp_typec_clamshell_make_room(port);
	}
	if (moved)
		dcp_typec_route_waiting();
}


static int dcp_typec_unplug(void *ctx)
{
	struct apple_dcp *dcp = ctx;

	return dcp_dptx_unplug_oob(to_platform_device(dcp->dev), 0);
}

static int dcp_typec_hpd_low_locked(struct apple_dcp_typec_port *port)
{
	struct apple_dcp *dcp = port->owner->dcp;
	int ret;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (port->dpms_off_unplug_held) {
		port->dpms_off_unplug_held = false;
		port->dpms_off_unplug_paused = false;
		cancel_delayed_work(&port->dpms_off_unplug_wq);
	}
	if (port->hpd || dcp->typec_cable_connected ||
	    (dcp->typec_connector && dcp->typec_connector->connected)) {
		ret = dcp_dptx_unplug_oob(to_platform_device(dcp->dev), 0);
		/* H17P external pipes keep their own stop recovery, as before. */
		if (ret && !dcp_is_retained_external(dcp))
			return ret;
	}
	/*
	 * Desktop 26.x, firmware 27, and 14.7 native external pipes
	 * can have fewer Type-C pipelines than USB-C ports. A sink
	 * that went away while the port stays in DP alt mode (a dock
	 * whose monitor was unplugged) must give back the pipeline,
	 * its crossbar and the PHY, or a display on another port is
	 * refused as busy. The route is taken again when HPD returns.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP ||
	    dcp_is_v14_7_external(dcp) ||
	    dcp_t6041_ext_v27(dcp) ||
	    dcp_t8142_ext(dcp)) {
		port->preferred_route = port->owner;
		port->hpd = false;
		/*
		 * Not waiting for a pipeline either until HPD returns:
		 * the pipeline just freed must not route this port again.
		 */
		port->dp_hpd = false;
		ret = dcp_typec_route_deactivate(port->owner);
		if (ret)
			return ret;
		port->owner = NULL;

		/* The hybrid went back to a live HDMI display. */
		if (dcp->hdmi_hpd && dcp->active && !READ_ONCE(dcp->hdmi_yielded) &&
		    gpiod_get_value_cansleep(dcp->hdmi_hpd))
			dcp_dptx_connect(dcp, 0);
		dcp_typec_pipeline_freed();
	}
	return 0;
}

/*
 * Pause a held DPMS-off HPD-low timer across system sleep or a parked route so
 * the work never races suspend/dark wake and long sleeps do not consume the
 * remaining hold window.
 */
void dcp_typec_off_unplug_pause_locked(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route = dcp->active_typec_route;
	struct apple_dcp_typec_port *port;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (!route || route->tunnel)
		return;
	port = route->port;
	if (!port || port->owner != route || !port->dpms_off_unplug_held ||
	    port->dpms_off_unplug_paused)
		return;
	port->dpms_off_unplug_rem =
		time_after(port->dpms_off_unplug_deadline, jiffies) ?
		port->dpms_off_unplug_deadline - jiffies : 0;
	port->dpms_off_unplug_paused = true;
	cancel_delayed_work(&port->dpms_off_unplug_wq);
}

void dcp_typec_off_unplug_suspend(struct apple_dcp *dcp, bool cancel)
{
	struct apple_dcp_typec_route *route;
	struct apple_dcp_typec_port *port;

	guard(mutex)(&dcp_typec_fabric_lock);
	if (!cancel) {
		dcp_typec_off_unplug_pause_locked(dcp);
		return;
	}
	route = dcp->active_typec_route;
	if (!route || route->tunnel)
		return;
	port = route->port;
	if (!port || port->owner != route || !port->dpms_off_unplug_held)
		return;
	port->dpms_off_unplug_held = false;
	port->dpms_off_unplug_paused = false;
	cancel_delayed_work(&port->dpms_off_unplug_wq);
}

void dcp_typec_off_unplug_resume_locked(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route = dcp->active_typec_route;
	struct apple_dcp_typec_port *port;
	unsigned long delay;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (!route || route->tunnel || route->sleep_parked ||
	    READ_ONCE(dcp->s2r_fw_down) || READ_ONCE(dcp->ext_dead) ||
	    READ_ONCE(dcp->external_suspended))
		return;
	port = route->port;
	if (!port || port->owner != route || !port->dpms_off_unplug_held ||
	    !port->dpms_off_unplug_paused)
		return;
	if (!READ_ONCE(dcp->typec_cable_connected)) {
		port->dpms_off_unplug_held = false;
		port->dpms_off_unplug_paused = false;
		return;
	}
	delay = port->dpms_off_unplug_rem;
	port->dpms_off_unplug_paused = false;
	port->dpms_off_unplug_deadline = jiffies + delay;
	mod_delayed_work(system_freezable_wq, &port->dpms_off_unplug_wq, delay);
}

void dcp_typec_off_unplug_resume(struct apple_dcp *dcp)
{
	guard(mutex)(&dcp_typec_fabric_lock);
	dcp_typec_off_unplug_resume_locked(dcp);
}

/*
 * A direct DP-alt unplug held while the CRTC was powered off
 * (dcp_typec_route_apply()): HPD stayed low past DCP_TYPEC_OFF_UNPLUG_MS, so
 * the display is genuinely gone. Complete the unplug and route teardown.
 */
void dcp_typec_off_unplug_work(struct work_struct *work)
{
	struct apple_dcp_typec_port *port =
		container_of(to_delayed_work(work), struct apple_dcp_typec_port,
			     dpms_off_unplug_wq);
	struct apple_dcp_typec_route *owner;
	struct apple_dcp *dcp;
	int ret;

	guard(mutex)(&dcp_typec_fabric_lock);
	if (!port->dpms_off_unplug_held || port->dpms_off_unplug_paused)
		return;
	owner = port->owner;
	if (!owner || owner->tunnel || port->dp_hpd || !port->dp_wanted) {
		port->dpms_off_unplug_held = false;
		return;
	}
	dcp = owner->dcp;
	if (READ_ONCE(dcp->ext_dead) || !READ_ONCE(dcp->typec_cable_connected)) {
		port->dpms_off_unplug_held = false;
		return;
	}
	if (owner->sleep_parked || READ_ONCE(dcp->s2r_fw_down) ||
	    READ_ONCE(dcp->external_suspended)) {
		port->dpms_off_unplug_rem =
			time_after(port->dpms_off_unplug_deadline, jiffies) ?
			port->dpms_off_unplug_deadline - jiffies : 0;
		port->dpms_off_unplug_paused = true;
		return;
	}
	if (time_before(jiffies, port->dpms_off_unplug_deadline)) {
		mod_delayed_work(system_freezable_wq, &port->dpms_off_unplug_wq,
				 port->dpms_off_unplug_deadline - jiffies);
		return;
	}
	port->dpms_off_unplug_held = false;

	dev_info(dcp->dev, "Type-C display unplugged while its CRTC was off\n");
	ret = dcp_typec_hpd_low_locked(port);
	if (ret) {
		port->applied_valid = false;
		return;
	}
	if (port->owner) {
		port->hpd = false;
		if (dcp_typec_keep_order())
			dcp_typec_rebalance_locked(NULL, 0);
	}
}

static int dcp_typec_route_apply(struct typec_mux_dev *mux,
				 struct typec_mux_state *state)
{
	struct apple_dcp_typec_route *route = typec_mux_get_drvdata(mux);
	struct apple_dcp_typec_port *port = route->port;
	struct apple_dcp_typec_route *best = NULL;
	bool is_dp = dcp_typec_route_is_dp(state);
	struct typec_displayport_data *dp_data = is_dp ? state->data : NULL;
	u32 dp_status = dp_data ? dp_data->status : 0;
	u32 dp_conf = dp_data ? dp_data->conf : 0;
	bool hpd = dp_data && (dp_data->status & DP_STATUS_HPD_STATE);
	bool was_counted;
	bool finished = false;
	int ret = 0;

	/* A failed T8122 dcpext drives nothing; USB on the port goes on. */
	if (READ_ONCE(route->dcp->ext_dead))
		return 0;

	guard(mutex)(&dcp_typec_fabric_lock);

	if (state->mode == TYPEC_STATE_SAFE && port->safe_pending)
		return 0;
	/* The previous SAFE transition has not finished; retry. */
	if (port->safe_pending)
		return -EAGAIN;

	/*
	 * Released for a firmware sleep: nothing is routed until the wake. Not recorded
	 * either, so the port controller's state after the wake is applied in full.
	 */
	if (port->sleep_held) {
		if (!is_dp)
			port->dsc_moved = false;
		/* A withdrawn display's cable has left: what is plugged next routes anew. */
		if (port->sleep_withdrawn && !is_dp) {
			port->sleep_held = false;
			port->sleep_withdrawn = false;
		}
		port->applied_valid = false;
		return 0;
	}

	/*
	 * Every candidate route for this port is notified with the same state,
	 * so only the first to arrive does the work; the others return early.
	 * That includes a sink's IRQ_HPD request: the port controller sends a
	 * new one as a changed status, clearing IRQ_HPD first when the route
	 * still holds the previous request (cd321x_dp_send()).
	 *
	 * Deliberately not a nominated coordinator: fwnode_typec_mux_get()
	 * caps the providers one connector may have and drops the remainder
	 * without a word, so a nominated route might never be called at all --
	 * and the port would then never be routed.
	 */
	if (port->applied_valid && port->applied_alt == state->alt &&
	    port->applied_mode == state->mode &&
	    port->applied_status == dp_status && port->applied_conf == dp_conf)
		return 0;

	port->applied_alt = state->alt;
	port->applied_mode = state->mode;
	port->applied_status = dp_status;
	port->applied_conf = dp_conf;
	/* Failed route acquisition must remain retryable on the next update. */
	port->applied_valid = false;

	/* did the pairing pass count this port's direct stream so far? */
	was_counted = port->dp_wanted && port->dp_hpd;

	if (port->dpms_off_unplug_held && (hpd || !is_dp)) {
		port->dpms_off_unplug_held = false;
		port->dpms_off_unplug_paused = false;
		cancel_delayed_work(&port->dpms_off_unplug_wq);
	}

	/*
	 * Direct DP-alt sink whose CRTC is powered off (DPMS standby): many
	 * monitors drop HPD briefly as they enter power-save, or the port
	 * controller replays a coalesced HPD-low/high bounce. Hold off unplug
	 * and route teardown for DCP_TYPEC_OFF_UNPLUG_MS so a standby bounce
	 * does not disconnect and immediately reconnect DPTX while the CRTC
	 * stays off.
	 */
	if (is_dp && port->owner && !port->owner->tunnel &&
	    READ_ONCE(port->owner->dcp->typec_crtc_off) &&
	    READ_ONCE(port->owner->dcp->typec_cable_connected)) {
		if (!hpd) {
			port->dp_wanted = true;
			port->dp_hpd = false;
			if (!port->dpms_off_unplug_held) {
				unsigned long delay =
					msecs_to_jiffies(DCP_TYPEC_OFF_UNPLUG_MS);

				dev_dbg(port->owner->dcp->dev,
					"holding HPD-low unplug on powered-off Type-C output\n");
				port->dpms_off_unplug_held = true;
				if (port->owner->sleep_parked ||
				    READ_ONCE(port->owner->dcp->s2r_fw_down) ||
				    READ_ONCE(port->owner->dcp->external_suspended)) {
					port->dpms_off_unplug_rem = delay;
					port->dpms_off_unplug_paused = true;
				} else {
					port->dpms_off_unplug_paused = false;
					port->dpms_off_unplug_deadline = jiffies + delay;
					queue_delayed_work(system_freezable_wq,
							   &port->dpms_off_unplug_wq,
							   delay);
				}
			}
		} else {
			port->dp_wanted = true;
			port->dp_hpd = true;
			port->hpd = true;
		}
		port->applied_valid = true;
		return 0;
	}

	/* Keep a direct route until DCP acknowledges release of its display. */
	if (!hpd && port->owner && !port->owner->tunnel) {
		ret = dcp_typec_hpd_low_locked(port);
		if (ret)
			return ret;
	}

	if (!is_dp) {
		struct apple_dcp_typec_route *r;

		port->dp_wanted = false;
		port->dp_hpd = false;
		port->busy_noted = false;
		port->dsc_moved = false;
		/* The Type-C display is gone: a hybrid it took goes back to HDMI. */
		dcp_hybrid_fails = 0;
		port->typec_yielded = false;
		list_for_each_entry(r, &port->routes, port_link) {
			if (!READ_ONCE(r->dcp->hdmi_yielded))
				continue;
			dev_info(r->dcp->dev, "Type-C display gone: the hybrid goes back to HDMI\n");
			WRITE_ONCE(r->dcp->hdmi_yielded, false);
		}

		/* a Thunderbolt/USB4 DP tunnel is torn down by its own path */
		if (dcp_typec_port_tunneled(port)) {
			/* It waits for no pipeline any more. */
			dcp_typec_note_awaited();
			port->applied_valid = true;
			return 0;
		}
		if (port->owner) {
			struct apple_dcp *dcp = port->owner->dcp;

			port->preferred_route = port->owner;
			port->hpd = false;
			ret = dcp_typec_route_deactivate(port->owner);
			if (ret)
				return ret;
			port->owner = NULL;

			if (dcp->hdmi_hpd && dcp->active &&
			    gpiod_get_value_cansleep(dcp->hdmi_hpd))
				dcp_dptx_connect(dcp, 0);
			dcp_typec_pipeline_freed();
		} else if (was_counted && dcp_typec_keep_order()) {
			/* a stream the plan left dark is gone: plan the rest */
			dcp_typec_rebalance_locked(NULL, 0);
		}

		port->safe_pending = false;
		/* Gone before the DRM device registered: its pipeline is free again. */
		dcp_typec_note_awaited();
		/* Data-only USB4 changes do not invalidate other display routes. */
		port->applied_valid = true;
		return 0;
	}

	/*
	 * A Thunderbolt DP tunnel still owns the port (its teardown is on the
	 * way): don't act on or remember this state; the tunnel teardown drops
	 * what was recorded so the next update is applied.
	 */
	if (dcp_typec_port_tunneled(port)) {
		port->applied_valid = false;
		return 0;
	}

	/*
	 * No DP alt mode on this T8132 port. The state is taken as applied and
	 * nothing is routed, as before these routes existed, so the port
	 * controller's mode change goes on. USB, USB4/TBT and safe states are
	 * handled above as on every other SoC.
	 */
	if (dcp_typec_route_no_dp_alt(route)) {
		dev_info_once(route->dcp->dev,
			      "DP alt mode display not routed: no DP alt mode PHY on this port\n");
		port->applied_valid = true;
		return 0;
	}

	port->dp_wanted = true;
	port->dp_hpd = hpd;

	/*
	 * Not before the DRM device registers: the display waits as one does
	 * for a free pipeline, and dcp_typec_reorder() routes it then.
	 */
	if (!port->owner && dcp_typec_awaits_drm(port)) {
		/* Its pipeline is spoken for meanwhile, or no longer is. */
		dcp_typec_note_awaited();
		if (!hpd) {
			port->applied_valid = true;
			return 0;
		}
		if (!port->drm_wait_noted) {
			const char *label = NULL;

			of_property_read_string(port->connector_np, "label", &label);
			dev_info(route->dcp->dev, "display on %s waits for DRM registration\n",
				 label ?: "a USB-C port");
			port->drm_wait_noted = true;
		}
		return -ENOSPC;
	}

	/*
	 * Until a compositor owns the display, a direct DP-alt stream has a
	 * pipeline only while its sink asserts HPD, and the pairing pass
	 * places it: HPD coming or going is the stream connecting or
	 * disconnecting as far as a compositor can tell.  Otherwise the port
	 * takes the lowest free pipeline on DP entry, as a compositor does.
	 */
	if (dcp_typec_keep_order()) {
		struct apple_dcp_typec_route *owner = port->owner;

		/* it connects or disconnects, or is not routed as it should be */
		if (hpd != was_counted || !owner != !hpd)
			dcp_typec_rebalance_locked(NULL, 0);
		if (!port->owner) {
			if (hpd)
				return dcp_typec_port_busy(port, route->dcp);
			port->applied_valid = true;
			return 0;
		}
		/* just attached, its HPD replayed: nothing left to apply */
		if (port->owner != owner) {
			port->applied_valid = true;
			return 0;
		}
	}

	/*
	 * Only a port with a sink (HPD) takes a pipeline. A dock or cable in DP
	 * alt mode without a display behind it would otherwise hold one against
	 * a port that has a display, for as long as it stays plugged in. The
	 * port controller reports HPD as a new status when a display appears,
	 * and the port is routed then. What a port that owns a pipeline does on
	 * an HPD drop is unchanged.
	 */
	if (!port->owner && !hpd) {
		port->applied_valid = true;
		return 0;
	}

	/* It gave its pipes to an HDMI display, see dcp_hybrid_work(). */
	if (!port->owner && port->typec_yielded) {
		port->applied_valid = true;
		return 0;
	}

	if (!port->owner) {
		best = dcp_typec_free_route(port);
		if (!best && dcp_typec_clamshell_make_room(port))
			best = dcp_typec_free_route(port);
		/* Every pipeline is driving another port's display. */
		if (!best)
			return dcp_typec_port_busy(port, route->dcp);

		ret = dcp_typec_route_activate(best, best->xbar);
		if (ret)
			return ret;
		port->owner = best;
		/* a later wait of this plug is reported again */
		port->busy_noted = false;
	}

	/* An earlier HPD low left this release unacknowledged; see the !hpd case. */
	if (hpd && !port->owner->tunnel) {
		struct apple_dcp *dcp = port->owner->dcp;
		bool held = port->hpd;

		ret = dcp_fabric_finish_unplug(&port->hpd,
					       READ_ONCE(dcp->typec_unplug_pending) &&
					       !READ_ONCE(dcp->typec_cable_connected),
					       dcp_typec_unplug, dcp);
		if (ret)
			return ret;
		finished = held && !port->hpd;
	}

	if (hpd && !port->hpd) {
		struct apple_dcp *dcp = port->owner->dcp;

		WRITE_ONCE(dcp->typec_cable_connected, true);
		if (dcp->typec_connector) {
			ret = dcp_dptx_connect_oob(to_platform_device(dcp->dev), 0);
			/* The sink of a finished release is connected on the next update. */
			if (ret && finished)
				return ret;
		} else if (dcp_is_t8132_ext(dcp)) {
			/*
			 * A T8132 dcpext has no connector of its own: it connects
			 * from the Type-C reconnect work, as for a tunnel.
			 */
			dcp_queue_typec_reconnect(dcp, 0);
		}
	} else if (hpd && dp_data && (dp_data->status & DP_STATUS_IRQ_HPD)) {
		struct apple_dcp *dcp = port->owner->dcp;

		/*
		 * The request goes to the firmware's DPTX port, which reads the
		 * sink's status and services it (dcp_dptx_sink_irq()). H17P
		 * applies the active mode again. A running relink connects the
		 * sink anew; see dcp_typec_sink_relink(). A sink the firmware
		 * disconnected is recovered (dcp_dptx_recover_irq()).
		 */
		if (dcp->typec_connector && dcp->fw_compat == DCP_FIRMWARE_H17P)
			dcp_retrain_oob(dcp->typec_connector);
		else if (dcp->typec_connector && dcp->external_native)
			ret = dcp_dptx_sink_irq(dcp);
		else if (dcp->typec_connector && !dcp_typec_sink_relink(dcp))
			ret = READ_ONCE(dcp->typec_connector->connected) ?
			      dcp_dptx_sink_irq(dcp) : dcp_dptx_recover_irq(dcp);
		if (ret)
			return ret;
	}
	port->hpd = hpd;
	port->applied_valid = true;

	return 0;
}

int dcp_typec_route_set(struct typec_mux_dev *mux,
			       struct typec_mux_state *state)
{
	struct apple_dcp_typec_route *route = typec_mux_get_drvdata(mux);

	if (dcp_t8142_ext(route->dcp) && state->mode != TYPEC_STATE_SAFE)
		return 0;
	return dcp_typec_route_apply(mux, state);
}

/*
 * Direct DP-alt routes and Thunderbolt tunnels follow the CRTC selected by
 * a modeset on 12.3/13.5.  A tunnel keeps its Thunderbolt binding: only the
 * crossbar output of its DP IN changes pipeline, and the binding is revoked
 * on the pipeline it leaves before it is installed on the one it joins.
 * Firmware 14.7 and native external processors keep their existing path.
 */
struct dcp_typec_follow {
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *from;
	struct apple_dcp_typec_route *to;
	struct apple_dcp_typec_route *holder;
	struct apple_dcp_typec_route *holder_back;
	enum dcp_fabric_follow action;
};

/* Record @route's second tile, if it has one, for the pipeline it joins. */
void dcp_follow_save_split(struct apple_dcp_typec_route *route,
				  struct dcp_typec_follow_slot *slot)
{
	struct apple_dcp *dcp = route->dcp;

	if (route->port->split_dcp != dcp)
		return;
	scoped_guard(mutex, &dcp->tb_lock) {
		/* A retired second stream cannot be carried into the move. */
		if (!dcp->split.generation || !dcp->split.set_active)
			return;
		slot->split = true;
		slot->split_generation = dcp->split.generation;
		slot->split_set_active = dcp->split.set_active;
		slot->split_binding = dcp->split.binding;
	}
}

/* Can @route's pipeline take a second tile? */
bool dcp_follow_split_fits(struct apple_dcp_typec_route *route)
{
	return dcp_typec_tunnel_ctl(route, 1) && !route->dcp->external &&
	       route->dcp->dptxport[1].enabled;
}

struct dcp_typec_follow_context {
	struct dcp_typec_follow_slot slots[2];
	struct drm_atomic_commit *state;
};

/*
 * The fabric lock, from a modeset.  A holder of it can wait for the
 * modeset locks: a display that goes sends a hotplug event, and with no
 * compositor running the fbdev client answers that with a commit.  Rather
 * than deadlock with it, a modeset gives up after a while, and is then
 * refused or left on its pipeline as if the route could not follow.
 */
#define DCP_FOLLOW_LOCK_MS	3000

/* This tree serializes Thunderbolt handoffs under the fabric lock too. */
static bool dcp_typec_follow_lock(bool handoff)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(DCP_FOLLOW_LOCK_MS);

	for (;;) {
		if (mutex_trylock(&dcp_typec_fabric_lock))
			return true;
		if (time_after(jiffies, timeout))
			return false;
		msleep(20);
	}
}

static void dcp_typec_follow_unlock(bool handoff)
{
	mutex_unlock(&dcp_typec_fabric_lock);
}

static struct apple_dcp_typec_port *
dcp_typec_port_of(struct apple_connector *connector, bool *secondary)
{
	struct apple_dcp_typec_port *port;

	list_for_each_entry(port, &dcp_typec_ports, link) {
		if (port->connector != connector &&
		    port->secondary_connector != connector)
			continue;
		*secondary = port->secondary_connector == connector;
		return port;
	}
	return NULL;
}

/*
 * Is the display of @connector off in @state, or to be shown on @back's
 * pipeline, so that its route may give @crtc's pipeline up for that one?
 */
bool dcp_typec_follow_holder_off(struct drm_atomic_commit *state,
				 struct drm_crtc *crtc,
				 struct apple_connector *connector,
				 struct apple_dcp *back)
{
	struct drm_connector_state *conn_state = NULL;
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *other;

	if (connector) {
		conn_state = drm_atomic_get_new_connector_state(state, &connector->base);
	}
	/* Check reserved this holder; never inspect a later commit's live state. */
	if (!conn_state)
		return false;
	other = conn_state->crtc;
	if (!other)
		return true;
	if (other == crtc)
		return false;
	if (back->crtc && other == &back->crtc->base)
		return true;
	crtc_state = drm_atomic_get_new_crtc_state(state, other);
	return crtc_state && !crtc_state->active;
}

/* May @connector's route follow @crtc to @dcp's pipeline, and how? */
static int dcp_typec_follow_decide(struct apple_dcp *dcp, struct drm_crtc *crtc,
				   struct drm_atomic_commit *state,
				   struct apple_connector *connector,
				   struct dcp_typec_follow *follow)
{
	struct dcp_fabric_policy policy = { .dual_stream = dcp_typec_ordered_dual_stream(),
					    .hybrid_first = dcp_typec_hybrid_first() };
	struct apple_dcp_typec_route *from, *to, *holder, *back = NULL;
	struct apple_dcp_typec_port *port, *other = NULL;
	bool secondary, off = false;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	memset(follow, 0, sizeof(*follow));
	follow->action = DCP_FABRIC_FOLLOW_REFUSE;
	port = dcp_typec_port_of(connector, &secondary);
	if (!port)
		return -EINVAL;
	from = secondary ? port->secondary_owner : port->owner;
	to = dcp_typec_port_route(port, dcp);
	if (from && from == to) {
		follow->action = DCP_FABRIC_FOLLOW_STAY;
		return 0;
	}
	/*
	 * Not routed (yet): nothing to follow, the modeset is checked as it
	 * stands, as when resume restores a display whose tunnel is not back.
	 */
	if (!from || !READ_ONCE(connector->connected))
		return -ENOENT;
	/* A dock's second stream has one pipeline, and the plan rules first. */
	/* A port in SAFE keeps its owner until the mux set phase completes. */
	if (secondary || port->safe_pending ||
	    !dcp_typec_follows_crtc(from->dcp) || dcp_typec_keep_order())
		return -EINVAL;
	if (from->tunnel && !(dcp_typec_owner_mask(from, connector, true) & drm_crtc_mask(crtc)))
		return -EINVAL;
	holder = dcp->active_typec_route;
	if (holder) {
		other = holder->port;
		if (holder != other->owner || other->safe_pending)
			return -EINVAL;
		if (holder->tunnel && !(dcp_typec_owner_mask(holder, other->connector, true) &
					drm_crtc_mask(&from->dcp->crtc->base)))
			return -EINVAL;
		back = dcp_typec_port_route(other, from->dcp);
		off = dcp_typec_follow_holder_off(state, crtc, other->connector,
						  from->dcp);
		/* the port's own snapshot below decides for @dcp's pipeline */
		dcp_fabric_snapshot_port(other, holder->tunnel);
	}
	dcp_fabric_snapshot_port(port, from->tunnel);
	/* Follow-only reservation; arrival allocation retains its existing policy. */
	if (to)
		to->core.pipeline->fixed_recent = dcp->hdmi_hpd && dcp->fixed_phy &&
			READ_ONCE(dcp->hdmi_edge_seen) &&
			time_before(jiffies, READ_ONCE(dcp->hdmi_edge_jiffies) +
				    msecs_to_jiffies(DCP_HDMI_HOLD_MS));
	follow->action = dcp_fabric_follow(&from->core, to ? &to->core : NULL,
					   holder ? &holder->core : NULL,
					   back ? &back->core : NULL, off, &policy);
	/* A tunnel's DP IN must reach the pipeline it is given. */
	if (follow->action == DCP_FABRIC_FOLLOW_REFUSE ||
	    (from->tunnel && !dcp_typec_tunnel_ctl(to, from->tunnel_dpin)) ||
	    (port->split_dcp == from->dcp && !dcp_follow_split_fits(to)) ||
	    (follow->action == DCP_FABRIC_FOLLOW_SWAP && holder->tunnel &&
	     !dcp_typec_tunnel_ctl(back, holder->tunnel_dpin)) ||
	    (follow->action == DCP_FABRIC_FOLLOW_SWAP &&
	     holder->port->split_dcp == holder->dcp && !dcp_follow_split_fits(back)))
		return -EINVAL;
	follow->port = port;
	follow->from = from;
	follow->to = to;
	follow->holder = holder;
	follow->holder_back = back;
	return 0;
}

static int dcp_follow_prepare(void *data, unsigned int index)
{
	struct dcp_typec_follow_context *ctx = data;
	struct dcp_typec_follow_slot *slot = &ctx->slots[index];

	slot->port = slot->from->port;
	slot->connector = slot->from->dcp->typec_connector;
	slot->tunnel = slot->from->tunnel;
	slot->dpin = slot->from->tunnel_dpin;
	if (slot->tunnel) {
		struct apple_dcp *dcp = slot->from->dcp;

		scoped_guard(mutex, &dcp->tb_lock) {
			slot->tunnel_generation = slot->from->tunnel_generation;
			slot->set_active = dcp->tb_dpin_set_active;
			slot->binding = dcp->tb_dpin_ctx;
		}
		if (!slot->tunnel_generation || !slot->set_active)
			return -ESTALE;
	}
	dcp_follow_save_split(slot->from, slot);
	{
		struct drm_crtc *crtc = &slot->from->dcp->crtc->base;
		struct drm_crtc_state *old = drm_atomic_get_old_crtc_state(ctx->state, crtc);

		slot->was_active = old && old->active;
	}
	slot->modes = dcp_modes_dup(slot->from->dcp, slot->connector,
				    &slot->nr_modes, &slot->generation);
	if (IS_ERR(slot->modes)) {
		int ret = PTR_ERR(slot->modes);

		slot->modes = NULL;
		return ret;
	}
	return 0;
}

static int dcp_follow_validate(void *data, unsigned int index)
{
	struct dcp_typec_follow_context *ctx = data;
	struct dcp_typec_follow_slot *slot = &ctx->slots[index];
	struct apple_dcp *dcp = slot->from->dcp;

	guard(mutex)(&dcp->modes_lock);
	if (dcp->modes_generation != slot->generation ||
	    !dcp_modes_for_connector(dcp, slot->connector) ||
	    dcp->active_typec_route != slot->from ||
	    READ_ONCE(slot->connector->dcp) != to_platform_device(dcp->dev))
		return -ESTALE;
	return 0;
}

int dcp_follow_release(struct apple_dcp_typec_route *route)
{
	struct apple_dcp *dcp = route->dcp;
	bool tunnel = route->tunnel;
	int ret;

	dcp_tb_events_retire(dcp);
	/* Revoked sessions cannot touch the new route after a reconnect wait. */
	ret = dcp_dptx_park(dcp);
	if (ret)
		return ret;
	if (route->port->split_dcp == dcp) {
		ret = dcp_tb_split_teardown_locked(route->port, false);
		if (ret)
			return ret;
	}
	apple_connector_edid_set_live(dcp->typec_connector, false);
	dcp_modes_begin_attachment(dcp);
	dcp->typec_connector = NULL;
	dcp_bind_connector(dcp, dcp->fixed_connector);
	/* The binding moves on: no callback may reach it through here. */
	if (tunnel) {
		scoped_guard(mutex, &dcp->tb_lock) {
			dcp->tb_generation = 0;
			route->tunnel_generation = 0;
			dcp->tb_dpin_set_active = NULL;
			dcp->tb_dpin_ctx = NULL;
		}
	}
	/*
	 * dcp_dptx_park() set typec_crtc_off to ignore the synthetic unplug of
	 * the departing Type-C link. Clear it before handing the pipeline back:
	 * dcp_poweron() only clears it on Type-C outputs, so leaving it set on
	 * a reclaimed hybrid would suppress dcp_hotplug() retrains for HDMI.
	 */
	scoped_guard(mutex, &dcp->hpd_mutex) {
		WRITE_ONCE(dcp->typec_cable_connected, false);
		WRITE_ONCE(dcp->typec_crtc_off, false);
		WRITE_ONCE(dcp->typec_follow_start, false);
	}
	ret = dcp_typec_route_deactivate(route);
	if (route->port->owner == route)
		route->port->owner = NULL;
	return ret;
}

static int dcp_follow_detach(void *data, unsigned int index, bool destination)
{
	struct dcp_typec_follow_context *ctx = data;
	struct dcp_typec_follow_slot *slot = &ctx->slots[index];

	return dcp_follow_release(destination ? slot->to : slot->from);
}

bool dcp_follow_owned(struct apple_dcp_typec_route *route)
{
	return route->port->owner == route && route->selected &&
	       route->dcp->active_typec_route == route;
}

static bool dcp_follow_retained(void *data, unsigned int index, bool destination)
{
	struct dcp_typec_follow_context *ctx = data;
	struct dcp_typec_follow_slot *slot = &ctx->slots[index];

	return dcp_follow_owned(destination ? slot->to : slot->from);
}

/* Route @slot's display through @route, a tunnel with its binding. */
int dcp_follow_activate(struct apple_dcp_typec_route *route,
			       struct dcp_typec_follow_slot *slot)
{
	struct apple_dcp *dcp = route->dcp;
	struct mux_control *ctl = route->xbar;
	int ret;

	/* Reserve both stream outputs before publishing the new main route. */
	if (slot->split) {
		ret = dcp_tb_split_join_locked(slot->port, route,
					       dcp_typec_tunnel_ctl(route, 1),
					       slot->split_generation,
					       slot->split_set_active,
					       slot->split_binding);
		if (ret)
			return ret;
	}
	if (slot->tunnel) {
		ctl = dcp_typec_tunnel_ctl(route, slot->dpin);
		if (!ctl) {
			if (slot->split)
				dcp_tb_split_teardown_locked(slot->port, false);
			return -EOPNOTSUPP;
		}
		scoped_guard(mutex, &dcp->tb_lock) {
			dcp->tb_dpin_set_active = slot->set_active;
			dcp->tb_dpin_ctx = slot->binding;
			dcp->tb_generation = slot->tunnel_generation;
			route->tunnel_generation = slot->tunnel_generation;
		}
		route->tunnel_dpin = slot->dpin;
	}
	ret = dcp_typec_route_activate(route, ctl);
	if (ret) {
		if (slot->split)
			dcp_tb_split_teardown_locked(slot->port, false);
		if (slot->tunnel) {
			scoped_guard(mutex, &dcp->tb_lock) {
				dcp->tb_dpin_set_active = NULL;
				dcp->tb_dpin_ctx = NULL;
				dcp->tb_generation = 0;
				route->tunnel_generation = 0;
			}
		}
		return ret;
	}
	if (slot->split) {
		scoped_guard(mutex, &dcp->tb_lock)
			dcp->split.ready = true;
	}
	slot->port->owner = route;
	slot->port->preferred_route = route;
	return 0;
}

static int dcp_follow_attach(void *data, unsigned int index, bool restore)
{
	struct dcp_typec_follow_context *ctx = data;
	struct dcp_typec_follow_slot *slot = &ctx->slots[index];
	struct apple_dcp_typec_route *route = restore ? slot->from : slot->to;
	struct apple_dcp *dcp = route->dcp;
	int ret;

	if (restore && dcp->active_typec_route && dcp->active_typec_route != route)
		return -EBUSY;
	ret = dcp_follow_activate(route, slot);
	if (ret)
		return ret;
	slot->attachment_generation = dcp_modes_transfer_begin(dcp);
	scoped_guard(mutex, &dcp->hpd_mutex) {
		WRITE_ONCE(dcp->typec_cable_connected, true);
		dcp->typec_generation++;
		dcp->typec_follow_start = true;
		dcp->typec_follow_gen = dcp->typec_generation;
		dcp->placeholder_retried = false;
		reinit_completion(&dcp->typec_iomfb_hpd_ready);
		WRITE_ONCE(dcp->typec_crtc_off, true);
	}
	return 0;
}

static void dcp_follow_publish(void *data, unsigned int index, bool restore)
{
	struct dcp_typec_follow_context *ctx = data;
	struct dcp_typec_follow_slot *slot = &ctx->slots[index];
	struct apple_dcp *dcp = (restore ? slot->from : slot->to)->dcp;

	dcp_modes_adopt(dcp, slot->connector, slot->attachment_generation, slot->modes,
			slot->nr_modes);
	slot->modes = NULL;
	slot->restored = restore;
}

static void dcp_follow_lost(void *data, unsigned int index)
{
	struct dcp_typec_follow_context *ctx = data;
	struct apple_connector *connector = ctx->slots[index].connector;

	if (connector) {
		WRITE_ONCE(connector->connected, false);
		apple_connector_set_pipeline(connector, NULL);
		dcp_queue_hotplug(connector);
	}
}

static const struct dcp_fabric_follow_ops dcp_follow_ops = {
	.prepare = dcp_follow_prepare,
	.validate = dcp_follow_validate,
	.detach = dcp_follow_detach,
	.retained = dcp_follow_retained,
	.attach = dcp_follow_attach,
	.publish = dcp_follow_publish,
	.lost = dcp_follow_lost,
};

static int dcp_typec_follow_move(struct dcp_typec_follow *follow,
				 struct drm_atomic_commit *state)
{
	struct dcp_typec_follow_context ctx = {
		.state = state,
		.slots[0] = { .from = follow->from, .to = follow->to },
		.slots[1] = { .from = follow->holder, .to = follow->holder_back },
	};
	unsigned int count = follow->action == DCP_FABRIC_FOLLOW_SWAP ? 2 : 1;
	unsigned int i;
	int ret;

	/* Keep newly queued and already waiting sessions outside the handoff. */
	for (i = 0; i < count; i++) {
		WRITE_ONCE(ctx.slots[i].from->dcp->typec_follow_retiring, true);
		WRITE_ONCE(ctx.slots[i].to->dcp->typec_follow_retiring, true);
	}
	ret = dcp_fabric_follow_execute(&dcp_follow_ops, &ctx, count);
	if (ret)
		to_apple_atomic_state(state)->failed_routes |=
			drm_crtc_mask(&follow->from->dcp->crtc->base) |
			drm_crtc_mask(&follow->to->dcp->crtc->base);
	for (i = 0; i < count; i++) {
		WRITE_ONCE(ctx.slots[i].from->dcp->typec_follow_retiring, false);
		WRITE_ONCE(ctx.slots[i].to->dcp->typec_follow_retiring, false);
	}
	for (i = 0; i < count; i++) {
		struct dcp_typec_follow_slot *slot = &ctx.slots[i];

		if (slot->restored && slot->was_active) {
			int error = dcp_dptx_connect(slot->from->dcp, 0);

			if (error)
				dev_err(slot->from->dcp->dev,
					"restored route link could not reconnect: %d\n", error);
		}
	}
	if (!ret && count == 1) {
		struct apple_dcp *freed = ctx.slots[0].from->dcp;

		if (freed->hdmi_hpd && freed->active &&
		    gpiod_get_value_cansleep(freed->hdmi_hpd))
			dcp_dptx_connect(freed, 0);
		dcp_typec_route_waiting();
	}
	kfree(ctx.slots[0].modes);
	kfree(ctx.slots[1].modes);
	if (ret) {
		for (i = 0; i < count; i++)
			if (ctx.slots[i].connector)
				dcp_route_failure_notify(ctx.slots[i].connector);
	}
	return ret;
}

/*
 * atomic_check: may the Type-C displays @state puts on @crtc be driven by
 * its pipeline @dcp? Validate the source catalog under fabric ownership;
 * commit revalidates the route before making any destructive changes.
 */
int dcp_typec_follow_check(struct apple_dcp *dcp, struct drm_crtc *crtc,
			   struct drm_atomic_commit *state,
			   const struct drm_display_mode *mode)
{
	struct drm_connector_state *conn_state;
	struct dcp_typec_follow follow;
	struct drm_connector *conn;
	int i, ret;

	for_each_new_connector_in_state(state, conn, conn_state, i) {
		struct apple_connector *connector = to_apple_connector(conn);

		if (t8132_ext_connector(conn))
			continue;
		if (conn_state->crtc != crtc || !connector->port_encoder ||
		    READ_ONCE(connector->dcp) == to_platform_device(dcp->dev))
			continue;
		if (!state->allow_modeset)
			return -EINVAL;
		/* Include both sides in DRM dependency ordering, including off holders. */
		{
			struct drm_crtc *other;

			drm_for_each_crtc(other, crtc->dev) {
				struct drm_crtc_state *other_state;

				other_state = drm_atomic_get_crtc_state(state, other);
				if (IS_ERR(other_state))
					return PTR_ERR(other_state);
			}
		}
retry_holder:
		if (!dcp_typec_follow_lock(false))
			return -EBUSY;
		if (dcp->active_typec_route) {
			struct apple_connector *holder = dcp->active_typec_route->port->connector;

			if (holder && !drm_atomic_get_new_connector_state(state, &holder->base)) {
				struct drm_connector_state *holder_state;

				drm_connector_get(&holder->base);
				dcp_typec_follow_unlock(false);
				/* Acquire DRM state without holding either fabric mutex. */
				holder_state = drm_atomic_get_connector_state(state, &holder->base);
				drm_connector_put(&holder->base);
				if (IS_ERR(holder_state))
					return PTR_ERR(holder_state);
				goto retry_holder;
			}
		}
		ret = dcp_typec_follow_decide(dcp, crtc, state, connector, &follow);
		if (!ret && !dcp_has_mode(follow.action == DCP_FABRIC_FOLLOW_STAY ?
					 dcp : follow.from->dcp, mode))
			ret = -EINVAL;
		dcp_typec_follow_unlock(false);
		if (ret == -ENOENT)
			continue;
		if (ret) {
			dev_info_ratelimited(dcp->dev, "%s cannot follow its CRTC here\n",
					     conn->name);
			return ret;
		}
		return 0;
	}
	return dcp_has_mode(dcp, mode) ? 0 : -EINVAL;
}

static bool dcp_typec_direct_commit(struct drm_crtc *crtc,
				    struct drm_atomic_commit *state)
{
	struct drm_connector_state *conn_state;
	struct drm_connector *conn;
	int i;

	for_each_new_connector_in_state(state, conn, conn_state, i) {
		struct apple_connector *connector = to_apple_connector(conn);
		struct apple_dcp_typec_route *route;
		struct platform_device *pdev;
		struct apple_dcp *source;

		if (t8132_ext_connector(conn))
			continue;
		pdev = READ_ONCE(connector->dcp);

		if (conn_state->crtc != crtc || !connector->port_encoder || !pdev)
			continue;
		source = platform_get_drvdata(pdev);
		/* The second half of a swap still needs its handoff identity held. */
		if (pdev == to_apple_crtc(crtc)->dcp) {
			if (dcp_crtc_needs_route_start(source))
				return true;
			continue;
		}
		route = READ_ONCE(source->active_typec_route);
		if (route && dcp_typec_follows_crtc(source))
			return true;
	}
	return false;
}

static void dcp_follow_fail_commit(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	struct drm_connector_state *conn_state;
	struct drm_connector *conn;
	int i;

	to_apple_atomic_state(state)->failed_routes |= drm_crtc_mask(crtc);
	for_each_new_connector_in_state(state, conn, conn_state, i) {
		struct apple_connector *connector = to_apple_connector(conn);
		struct platform_device *pdev;
		struct apple_dcp *source;

		if (t8132_ext_connector(conn))
			continue;
		pdev = READ_ONCE(connector->dcp);

		if (conn_state->crtc != crtc || !connector->port_encoder || !pdev)
			continue;
		source = platform_get_drvdata(pdev);
		if (source->crtc && dcp_typec_follows_crtc(source))
			to_apple_atomic_state(state)->failed_routes |=
				drm_crtc_mask(&source->crtc->base);
	}
}

/* Hold route identity through power-on/modeset; caller releases on every exit. */
int dcp_typec_follow_crtc(struct drm_crtc *crtc, struct drm_atomic_commit *state,
			  bool *locked)
{
	struct platform_device *pdev = to_apple_crtc(crtc)->dcp;
	struct apple_dcp *dcp = platform_get_drvdata(pdev);
	struct drm_connector_state *conn_state;
	struct dcp_typec_follow follow;
	struct drm_connector *conn;
	int i, ret;

	*locked = false;
	if (!dcp_typec_follows_crtc(dcp) || !dcp_typec_direct_commit(crtc, state))
		return 0;
	if (!dcp_typec_follow_lock(true)) {
		dcp_follow_fail_commit(crtc, state);
		return -EBUSY;
	}
	*locked = true;
	for_each_new_connector_in_state(state, conn, conn_state, i) {
		struct apple_connector *connector = to_apple_connector(conn);

		if (t8132_ext_connector(conn))
			continue;
		if (conn_state->crtc != crtc || !connector->port_encoder ||
		    READ_ONCE(connector->dcp) == pdev)
			continue;
		ret = dcp_typec_follow_decide(dcp, crtc, state, connector, &follow);
		if (!ret && follow.action != DCP_FABRIC_FOLLOW_STAY) {
			struct drm_crtc_state *new = drm_atomic_get_new_crtc_state(state, crtc);

			if (!dcp_has_mode(follow.from->dcp, dcp_crtc_phys_mode(new)))
				ret = -EINVAL;
			else
				ret = dcp_typec_follow_move(&follow, state);
		}
		if (ret && ret != -ENOENT) {
			dcp_follow_fail_commit(crtc, state);
			return ret;
		}
	}
	return 0;
}

void dcp_typec_follow_done(bool locked)
{
	if (locked)
		dcp_typec_follow_unlock(true);
}
