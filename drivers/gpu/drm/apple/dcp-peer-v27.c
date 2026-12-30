// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/lockdep.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_drv.h>
#include <drm/drm_modeset_lock.h>

#include "afk.h"
#include "connector.h"
#include "dcp-fabric.h"
#include "dcp-internal.h"
#include "dcp.h"
#include "dptx-service.h"
#include "dptxep.h"
#include "iomfb_internal.h"

/*
 * Logical peer allocation for a merged mode. An engine without a display is
 * lent to one too fast for a single engine. An engine that a USB-C port can use
 * is lent like any other and asked back when a display needs it
 * (dcp_peer_recall_v27()); a display on its own engine is never moved.
 */
/*
 * The platform limit on merged modes (dcp_fabric_merged_fits()) holds for the
 * external display processors whose node says so (apple,merged-mode-limit).
 */
static bool dcp_peer_limit_applies(struct apple_dcp *dcp)
{
	return dcp->fw_compat == DCP_FIRMWARE_V_27_0 &&
	       of_property_read_bool(dcp->dev->of_node, "apple,merged-mode-limit");
}

/*
 * Whether the platform limit leaves @dcp's display no pair. The external
 * engines of its DRM device are counted, and the external displays present on
 * them: its own always, since its display hints come before its connector is
 * reported connected. A display whose lent engine was asked back has no pair
 * either, nor one whose fixed pair failed (dcp_peer_give_up()).
 */
bool dcp_peer_limited_locked(struct apple_dcp *dcp, unsigned int *displays,
			     unsigned int *engines)
{
	unsigned int present = 0, count = 0;
	struct drm_crtc *crtc;

	lockdep_assert_held(&dcp_peer_lock);
	if (displays)
		*displays = 0;
	if (engines)
		*engines = 0;
	if (dcp->peer_recalled || READ_ONCE(dcp->peer_given_up))
		return true;
	if (!dcp_peer_limit_applies(dcp) || !dcp->crtc)
		return false;
	drm_for_each_crtc(crtc, dcp->crtc->base.dev) {
		struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);
		struct apple_connector *con;

		if (!p || !dcp_peer_limit_applies(p))
			continue;
		count++;
		con = READ_ONCE(p->connector);
		if (p == dcp || (con && READ_ONCE(con->connected)))
			present++;
	}
	if (displays)
		*displays = present;
	if (engines)
		*engines = count;
	/* The pair this driver sets up takes one engine more. */
	return !dcp_fabric_merged_fits(present, 1, count);
}

/* Does systemd-logind count @con as an external display, now and at its next probe? */
static bool dcp_peer_docks(struct drm_connector *con)
{
	struct platform_device *pdev = READ_ONCE(to_apple_connector(con)->dcp);
	struct apple_dcp *dcp = pdev ? platform_get_drvdata(pdev) : NULL;

	/* The encoder is what sysfs calls enabled: a CRTC is set, blanked or not. */
	return con->connector_type != DRM_MODE_CONNECTOR_eDP &&
	       READ_ONCE(con->status) == connector_status_connected &&
	       READ_ONCE(con->encoder) && !(dcp && dcp->peer_replug);
}

/*
 * With the lid closed, systemd-logind puts the machine to sleep as soon as no
 * external display is connected and enabled. Is there none but @con?
 */
static bool dcp_peer_alone(struct apple_connector *con)
{
	struct drm_connector_list_iter iter;
	struct drm_connector *other;
	bool alone = true;

	lockdep_assert_held(&dcp_peer_lock);
	if (!dcp_lid_is_closed())
		return false;
	drm_connector_list_iter_begin(con->base.dev, &iter);
	drm_for_each_connector_iter(other, &iter)
		if (other != &con->base && dcp_peer_docks(other))
			alone = false;
	drm_connector_list_iter_end(&iter);
	return alone;
}

/* More than the display processors of any board with the limit. */
#define DCP_PEER_LIMIT_DISPLAYS	8

/*
 * An external display of @drm came or went: the platform limit may now give
 * another display its pair, or take it away. Have the connector of each
 * display whose limit changed probed again, so that its merged modes are
 * offered only while a pair fits (dcp_mode_valid()). A display that runs a
 * pair when the limit takes it away is also reported with a bad link, for the
 * compositor to set one of the modes it is left with. A recalled engine goes
 * through dcp_peer_replug_run_v27() instead, if its display can do without the
 * desktop seeing it for a moment.
 */
void dcp_peer_limit_update_v27(struct drm_device *drm)
{
	struct apple_connector *probe[DCP_PEER_LIMIT_DISPLAYS];
	bool bad[DCP_PEER_LIMIT_DISPLAYS];
	unsigned int n = 0, i;
	struct drm_crtc *crtc;

	if (!drm->mode_config.num_crtc)
		return;
	scoped_guard(mutex, &dcp_peer_lock) {
		drm_for_each_crtc(crtc, drm) {
			struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);
			unsigned int displays = 0, engines = 0;
			struct apple_connector *con;
			bool limited;

			if (!p || (!dcp_peer_limit_applies(p) && !p->peer_recalled &&
				   !p->peer_limited))
				continue;
			limited = dcp_peer_limited_locked(p, &displays, &engines);
			if (limited == p->peer_limited)
				continue;
			p->peer_limited = limited;
			/* Only a display with merged modes has a peer reserved. */
			con = READ_ONCE(p->connector);
			if (!con || !READ_ONCE(con->connected) ||
			    (!p->peer_reserved && !p->peer_recalled) ||
			    n == ARRAY_SIZE(probe))
				continue;
			if (!dcp_peer_limit_applies(p) || p->peer_recalled)
				dev_info(p->dev, "modes beyond one engine %s\n", limited ?
					 "withdrawn: another display needs the second engine" :
					 "offered again");
			else
				dev_info(p->dev, "platform limit: %u external displays on %u engines: %s\n",
					 displays, engines, limited ?
					 "no pair, modes beyond one engine withdrawn" :
					 "a pair fits, modes beyond one engine offered again");
			probe[n] = con;
			bad[n++] = limited && (!p->peer_recalled || dcp_peer_alone(con)) &&
				   (p->peer_frames.active || p->peer_tiling.vftg);
		}
	}
	/* Outside dcp_peer_lock: atomic check takes it under the modeset locks. */
	for (i = 0; i < n; i++) {
		if (bad[i])
			drm_connector_set_link_status_property(&probe[i]->base,
							       DRM_MODE_LINK_STATUS_BAD);
		dcp_queue_hotplug(probe[i]);
	}
}

/*
 * The second engine of a fixed pair (its apple,dual-pipe-peer has the
 * lower dcpext number: dcpext2 for dcpext1, dcpext3 for dcpext0).
 */
bool dcp_peer_secondary(struct apple_dcp *dcp)
{
	return dcp->peer_fixed && dcp->peer_fixed_id < dcp->peer_self_id;
}

/*
 * A paired mode set on a fixed pair failed: this display gets single-engine
 * modes until it leaves, through the platform limit's path
 * (dcp_peer_limited_locked()): the reservation is kept, and the next mode set
 * stops a pair that ran before it sets the mode on this engine alone. Its
 * connector's hotplug work, which the DCP cancels before teardown, tells
 * userspace to pick such a mode.
 */
void dcp_peer_give_up(struct apple_dcp *dcp, int err)
{
	struct apple_connector *con;

	if (!dcp->peer_fixed)
		return;
	/*
	 * Not a pair that failed: the display was not there for the mode set
	 * (the firmware had it unplugged during an HDMI HPD blink, -ENOENT),
	 * no pair was reserved yet (-EINVAL), the pair was busy, or one of the
	 * engines went (crashed, unbinding or closed for a sleep: -ENODEV,
	 * -ESHUTDOWN, -EINTR), or the HDMI sink dropped HPD under it: a converter
	 * that blinks HPD while the pair comes up fails it with -EIO. The next mode
	 * set pairs again.
	 */
	if (err == -ENOENT || err == -EINVAL || err == -EBUSY || err == -EAGAIN ||
	    err == -ENODEV || err == -ESHUTDOWN || err == -EINTR ||
	    /* An HDMI HPD blink since the last good mode set (-EIO under it). */
	    READ_ONCE(dcp->hdmi_hpd_dropped)) {
		dev_info(dcp->dev, "paired mode set failed (%d), not giving up the pair\n", err);
		return;
	}
	con = READ_ONCE(dcp->connector);
	/*
	 * Only for a display still there: a mode set that failed because the
	 * display left does not pass the give-up on to the next one. Paired with
	 * dcp_peer_display_left_v27(), which clears the flag after the connector
	 * reads disconnected: whichever runs second, the flag ends cleared if
	 * the display went.
	 */
	if (!con || !READ_ONCE(con->connected) || xchg(&dcp->peer_given_up, true))
		return;
	if (!READ_ONCE(con->connected)) {
		WRITE_ONCE(dcp->peer_given_up, false);
		return;
	}
	dev_warn(dcp->dev,
		 "dual pipe failed (%d): single-engine modes until the display is unplugged\n", err);
	queue_work(system_freezable_wq, &dcp->peer_give_up_wq);
}

/*
 * After a give-up, outside the locks dcp_peer_give_up() may run under (the
 * mode set's, the watchdog's): keep peer_limited in step, as the platform
 * limit does, and have the connector probed again. A display that runs the
 * pair is also reported with a bad link, as dcp_peer_limit_update_v27() does,
 * for a compositor that ignores a hotplug on an output still connected.
 */
void dcp_peer_give_up_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(work, struct apple_dcp, peer_give_up_wq);
	struct apple_connector *con = READ_ONCE(dcp->connector);
	bool bad = false;

	scoped_guard(mutex, &dcp_peer_lock) {
		if (!READ_ONCE(dcp->peer_given_up))
			return;
		dcp->peer_limited = true;
		bad = dcp->peer_frames.active || dcp->peer_tiling.vftg;
	}
	if (!con || !READ_ONCE(con->connected))
		return;
	if (bad)
		drm_connector_set_link_status_property(&con->base, DRM_MODE_LINK_STATUS_BAD);
	dcp_queue_hotplug(con);
}

bool dcp_peer_tiling_state_v27(struct apple_dcp *dcp, bool write,
			      u32 event, u32 param, u32 *value)
{
	struct apple_dcp *peer;

	guard(mutex)(&dcp_peer_lock);
	if (dcp->peer_unbinding || dcp->crashed)
		return false;
	peer = dcp->peer_reserved ?: dcp->peer_owner;
	if (!peer || peer->peer_unbinding || peer->crashed)
		return false;
	/* A resource reservation is not a framebuffer pair. Before the
	 * split-mode preparation, keep the established untiled callback path;
	 * zero-initialized fields are not yet valid tiling-manager state.
	 */
	if (!dcp->peer_tiling.vftg || !peer->peer_tiling.vftg)
		return false;
	/*
	 * Tiling param 11 reads back 1 for a fixed pair: with 0 the firmware
	 * waits for the remote pipe link check and the primary never reports
	 * ready (seen on T6034, 27.2).
	 */
	if (!write && param == 11 && dcp->peer_fixed) {
		*value = 1;
		return true;
	}
	if (write)
		return dcp_peer_tiling_set(&dcp->peer_tiling,
					      &peer->peer_tiling, event, param, *value);
	return dcp_peer_tiling_get(&dcp->peer_tiling, &peer->peer_tiling,
				     event, param, value);
}

void dcp_peer_display_ids_v27(struct apple_dcp *dcp, u32 own, u32 related)
{
	struct apple_dcp *peer;

	guard(mutex)(&dcp_peer_lock);
	if (own == related || dcp->peer_unbinding)
		return;
	peer = dcp->peer_reserved ?: dcp->peer_owner;
	/* The second engine is with another display: for when it is back. */
	if (!peer && dcp->peer_recalled) {
		dcp->peer_recall_ids[0] = own;
		dcp->peer_recall_ids[1] = related;
		dcp->peer_recall_ids_valid = true;
	}
	if (!peer || peer->peer_unbinding)
		return;
	/* D575 carries external display IDs, not crossbar endpoint indices. */
	dcp->peer_tiling.display_id = own;
	dcp->peer_tiling.display_id_valid = true;
	peer->peer_tiling.display_id = related;
	peer->peer_tiling.display_id_valid = true;
}

struct apple_dcp *dcp_peer_release_locked(struct apple_dcp *dcp)
{
	struct apple_dcp *released = NULL;

	if (dcp->peer_reserved) {
		/* A link-allocation release is not a DMA-stop acknowledgement.
		 * Keep a prepared pair owned until the AP has powered both down.
		 * Firmware may still need the tiling rendezvous state to stop.
		 */
		if (dcp->peer_tiling.vftg || dcp->peer_tiling.member ||
		    dcp->peer_reserved->peer_tiling.vftg ||
		    dcp->peer_reserved->peer_tiling.member) {
			dcp->peer_tiling.modeset_complete = false;
			dcp->peer_reserved->peer_tiling.modeset_complete = false;
			return NULL;
		}
		released = dcp->peer_reserved;
		memset(&dcp->peer_tiling, 0, sizeof(dcp->peer_tiling));
		memset(&released->peer_tiling, 0, sizeof(released->peer_tiling));
		released->peer_owner = NULL;
		dcp->peer_reserved = NULL;
		dcp_fabric_pmp_idle(dcp);
		dcp_fabric_pmp_idle(released);
	}
	return released;
}

/* Ports ask again every 2 s for as long as a display behind a dock waits. */
#define DCP_PEER_WANTED_MS		10000
/* The desktop has this long to turn off a display it is told is unplugged. */
#define DCP_PEER_REPLUG_MS		5000
/* A display that left may be back at once, as when its dock re-enumerates. */
#define DCP_PEER_RETURN_MS		3000

static bool dcp_peer_wanted_locked(struct apple_dcp *p)
{
	lockdep_assert_held(&dcp_peer_lock);
	return p->peer_wanted_until && time_before(jiffies, p->peer_wanted_until);
}

/* Has a mode set put @dcp's display on both engines, or is one about to? */
static bool dcp_peer_paired_locked(struct apple_dcp *dcp)
{
	struct apple_dcp *peer = dcp->peer_reserved;

	lockdep_assert_held(&dcp_peer_lock);
	return peer && (dcp->peer_transition_active ||
			dcp->peer_tiling.vftg || dcp->peer_tiling.member ||
			peer->peer_tiling.vftg || peer->peer_tiling.member);
}

/* An engine that has, or is about to have, or just had a display of its own. */
static bool dcp_peer_engine_busy_locked(struct apple_dcp *p)
{
	lockdep_assert_held(&dcp_peer_lock);
	return p->typec_claiming || READ_ONCE(p->active_typec_route) ||
	       READ_ONCE(p->typec_cable_connected) ||
	       (p->connector && READ_ONCE(p->connector->connected)) ||
	       p->dptxport[0].connected || p->dptxport[1].connected;
}

/*
 * Is @p to go back to @display, which is not @dcp's: blanked, or waiting for
 * the display that asked for @p to leave? Without it that one could not be set
 * to the mode it had.
 */
static bool dcp_peer_kept_locked(struct apple_dcp *dcp, struct apple_dcp *display)
{
	struct apple_connector *con;

	lockdep_assert_held(&dcp_peer_lock);
	if (!display || display == dcp)
		return false;
	con = READ_ONCE(display->connector);
	return con && READ_ONCE(con->connected);
}

/*
 * Can @p help @dcp drive the display on @port? A fixed output's HPD handler
 * does not know about the lending, so its engine is never lent.
 */
static bool dcp_peer_eligible_locked(struct apple_dcp *dcp, const struct dptx_port *port,
				     struct apple_dcp *p)
{
	lockdep_assert_held(&dcp_peer_lock);
	return !READ_ONCE(dcp->peer_given_up) && p->active && !p->crashed && !p->peer_unbinding &&
	       !p->peer_owner && !p->peer_reserved && !p->fixed_phy &&
	       READ_ONCE(p->ext_idle_state) != DCP_EXT_IDLE_FAILED &&
	       READ_ONCE(p->ext_idle_state) != DCP_EXT_IDLE_CLOSED &&
	       !dcp_peer_engine_busy_locked(p) && !dcp_peer_wanted_locked(p) &&
	       !dcp_peer_kept_locked(dcp, p->peer_parker) &&
	       !dcp_peer_kept_locked(dcp, p->peer_recaller) &&
	       dcp_peer_index_allowed(dcp->index, p->index) &&
	       p->dptx_die == dcp->dptx_die &&
	       p->crtc && p->crtc->base.dev == dcp->crtc->base.dev &&
	       p->fw_compat == DCP_FIRMWARE_V_27_0 && p->dptxport[0].enabled &&
	       p->dptxport[0].caps.width >= port->caps.width &&
	       p->dptxport[0].caps.total_rate >= port->caps.total_rate &&
	       p->dptxport[0].caps.active_rate >= port->caps.active_rate &&
	       p->hw.v27_dual_pipe_peer;
}

/*
 * The engine "apple,dual-pipe-peer" names, if the node has one: on T6034 the
 * synchronised pipe pairs are fixed (macOS pairs dispext0 with dispext3 and
 * dispext1 with dispext2), and another pairing never leaves the sync wait.
 * A fixed engine pairs only with the one that names it back, and an engine
 * without a fixed peer never takes one that has.
 */
static bool dcp_peer_node_allowed(struct apple_dcp *dcp, struct apple_dcp *p)
{
	if (!dcp->peer_fixed && !p->peer_fixed)
		return true;
	return dcp->peer_fixed && p->peer_fixed &&
	       p->peer_self_id == dcp->peer_fixed_id &&
	       p->peer_fixed_id == dcp->peer_self_id;
}

/*
 * The crossbar UFP the allocation names an engine by. macOS on the J516m
 * (T6034) fills DisplayAllocation MainUFP 0 / PeerUFP 3 for dispext0 +
 * dispext3, the dispext number; with "apple,dual-pipe-peer" take it
 * from the dcpextN alias, else the DCP index as before.
 */
static u32 dcp_peer_ufp(struct apple_dcp *dcp)
{
	return dcp->peer_fixed ? dcp->peer_self_id : dcp->index;
}

static struct apple_dcp *dcp_peer_find_locked(struct apple_dcp *dcp,
					      const struct dptx_port *port)
{
	struct apple_dcp *peer = NULL;
	struct drm_crtc *crtc;

	drm_for_each_crtc(crtc, dcp->crtc->base.dev) {
		struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

		if (!p || p == dcp || !dcp_peer_node_allowed(dcp, p))
			continue;
		if (!dcp_peer_eligible_locked(dcp, port, p)) {
			if (dcp->peer_fixed)
				dev_dbg(dcp->dev,
					"fixed peer %s not eligible: active %d crashed %d owner %d reserved %d fixed_phy %d idle %d index %u/%u die %u/%u fw %d port %d width %u/%u rate %llu/%llu dual %d\n",
					dev_name(p->dev), p->active, p->crashed, !!p->peer_owner,
					!!p->peer_reserved, !!p->fixed_phy,
					READ_ONCE(p->ext_idle_state), dcp->index, p->index,
					dcp->dptx_die, p->dptx_die, p->fw_compat,
					p->dptxport[0].enabled, p->dptxport[0].caps.width,
					port->caps.width, (u64)p->dptxport[0].caps.total_rate,
					(u64)port->caps.total_rate, p->hw.v27_dual_pipe_peer);
			continue;
		}
		if (!peer || dcp_peer_preferred(p->nr_typec_routes, p->index,
						peer->nr_typec_routes, peer->index))
			peer = p;
	}
	return peer;
}

/*
 * Power up the engine just reserved for @dcp. Drops dcp_peer_lock meanwhile.
 * On an error the reservation is gone: -EIO if the engine did not wake,
 * -EAGAIN if a USB-C display took it, -ENODEV if either processor went.
 */
static int dcp_peer_wake_locked(struct apple_dcp *dcp, struct apple_dcp *peer)
{
	struct device *peer_dev;
	int ret;

	lockdep_assert_held(&dcp_peer_lock);
	if (READ_ONCE(peer->ext_idle_state) == DCP_EXT_IDLE_ON)
		return 0;
	peer_dev = dcp_peer_idle_get_locked(peer);
	peer->peer_waking++;
	mutex_unlock(&dcp_peer_lock);
	ret = dcp_ext_idle_wake(peer);
	mutex_lock(&dcp_peer_lock);
	if (!WARN_ON_ONCE(!peer->peer_waking))
		peer->peer_waking--;
	dcp_peer_idle_put_locked(peer);
	if (ret)
		ret = -EIO;
	else if (dcp->peer_unbinding || dcp->crashed || peer->peer_unbinding ||
		 peer->crashed || READ_ONCE(peer->sleep_v27_closed) ||
		 READ_ONCE(peer->ext_idle_state) != DCP_EXT_IDLE_ON)
		ret = -ENODEV;
	else if (dcp->peer_reserved != peer || peer->peer_owner != dcp)
		ret = -EAGAIN;
	if (ret && dcp->peer_reserved == peer && peer->peer_owner == dcp)
		dcp_peer_release_locked(dcp);
	put_device(peer_dev);
	return ret;
}

/* Is @dcp lent to another display, and does that one run on both engines? */
bool dcp_peer_lent_v27(struct apple_dcp *dcp, bool *active)
{
	*active = false;
	if (dcp->fw_compat != DCP_FIRMWARE_V_27_0 || !READ_ONCE(dcp->peer_owner))
		return false;
	guard(mutex)(&dcp_peer_lock);
	if (!dcp->peer_owner)
		return false;
	*active = dcp_peer_paired_locked(dcp->peer_owner);
	return true;
}

/*
 * A USB-C display needs @lent. Returns whether it is free now. If both engines
 * show a fast mode, the desktop first has to turn that display off, which stops
 * the pair (dcp_peer_replug_run_v27()).
 */
static bool dcp_peer_recall_locked(struct apple_dcp *lent)
{
	struct apple_dcp *owner = lent->peer_owner;

	lockdep_assert_held(&dcp_peer_lock);
	/* Given back for as long as its display is blanked: that one must know. */
	if (!owner)
		owner = lent->peer_parker;
	if (!owner)
		return true;
	lent->peer_wanted_until = (jiffies + msecs_to_jiffies(DCP_PEER_WANTED_MS)) ?: 1;
	if (owner->peer_recalled != lent) {
		dcp_peer_recall_end_locked(owner);
		dcp_peer_unpark_locked(owner);
		if (lent->peer_recaller)
			dcp_peer_recall_end_locked(lent->peer_recaller);
		owner->peer_recalled = lent;
		lent->peer_recaller = owner;
		owner->peer_recall_ids_valid = false;
		/* The desktop first sees it without the fast modes: show them later. */
		if (!owner->connector || !READ_ONCE(owner->connector->connected))
			owner->peer_replug_back = true;
		dev_info(owner->dev, "peer DCP%u is needed for a display of its own\n",
			 lent->index);
		mod_delayed_work(system_freezable_wq, &owner->peer_recall_wq, 0);
	}
	if (owner->peer_reserved != lent)
		return true;
	if (dcp_peer_paired_locked(owner))
		return false;
	if (owner->peer_tiling.display_id_valid && lent->peer_tiling.display_id_valid) {
		owner->peer_recall_ids[0] = owner->peer_tiling.display_id;
		owner->peer_recall_ids[1] = lent->peer_tiling.display_id;
		owner->peer_recall_ids_valid = true;
	}
	dcp_peer_release_locked(owner);
	return true;
}

bool dcp_peer_recall_v27(struct apple_dcp *lent)
{
	if (lent->fw_compat != DCP_FIRMWARE_V_27_0)
		return true;
	guard(mutex)(&dcp_peer_lock);
	return dcp_peer_recall_locked(lent);
}

/*
 * A USB-C route is about to be set up on @dcp. From here until
 * dcp_peer_claim_done_v27() it is not lent, and from then on its route says so.
 * False if it is lent and cannot be had back yet.
 */
bool dcp_peer_claim_v27(struct apple_dcp *dcp)
{
	if (dcp->fw_compat != DCP_FIRMWARE_V_27_0)
		return true;
	guard(mutex)(&dcp_peer_lock);
	if (!dcp_peer_recall_locked(dcp))
		return false;
	dcp->typec_claiming = true;
	return true;
}

void dcp_peer_claim_done_v27(struct apple_dcp *dcp)
{
	if (dcp->fw_compat != DCP_FIRMWARE_V_27_0)
		return;
	guard(mutex)(&dcp_peer_lock);
	dcp->typec_claiming = false;
	/* A display behind a dock that failed to get it tries again. */
	if (READ_ONCE(dcp->active_typec_route))
		dcp->peer_wanted_until = 0;
}

/*
 * The display on @dcp is gone (an HPD low or firmware unplug, also on a fixed
 * HDMI port, which has no route to leave): the next one gets a pair again.
 * Called after its connector reads disconnected, from any unplug path and
 * under whatever locks it holds, so it takes none; see dcp_peer_give_up().
 */
void dcp_peer_display_left_v27(struct apple_dcp *dcp)
{
	if (!dcp)
		return;
	smp_mb();
	WRITE_ONCE(dcp->peer_given_up, false);
}

/* The same for the pipeline @con was on, before it is taken off it. */
void dcp_peer_connector_left_v27(struct apple_connector *con)
{
	struct platform_device *pdev = con ? READ_ONCE(con->dcp) : NULL;

	if (pdev)
		dcp_peer_display_left_v27(platform_get_drvdata(pdev));
}

/*
 * The display on @dcp left. Give back the engine that was lent to it, and let
 * the display that @dcp itself was lent to before have it again.
 */
void dcp_peer_route_left_v27(struct apple_dcp *dcp)
{
	struct apple_dcp *released = NULL;
	struct device *dev = NULL;

	if (dcp->fw_compat != DCP_FIRMWARE_V_27_0)
		return;
	scoped_guard(mutex, &dcp_peer_lock) {
		dcp_peer_recall_end_locked(dcp);
		dcp_peer_unpark_locked(dcp);
		WRITE_ONCE(dcp->peer_replug, false);
		dcp->peer_replug_back = false;
		/* The next display on this port gets a pair again. */
		WRITE_ONCE(dcp->peer_given_up, false);
		if (!dcp_peer_paired_locked(dcp))
			released = dcp_peer_release_locked(dcp);
		if (released && released->peer_unbinding)
			released = NULL;
		if (released)
			dev = dcp_peer_idle_get_locked(released);
		if (dcp->peer_recaller)
			mod_delayed_work(system_freezable_wq, &dcp->peer_recaller->peer_recall_wq,
					 msecs_to_jiffies(DCP_PEER_RETURN_MS));
	}
	if (!released)
		return;
	dcp_ext_idle_kick(released);
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_idle_put_locked(released);
	put_device(dev);
}

/*
 * The work was off, for a sleep or an unbind: go on with a recall or a replug.
 * An engine is not lent again at once: its display may only be slower to wake.
 */
void dcp_peer_recall_resume(struct apple_dcp *dcp)
{
	bool now;

	guard(mutex)(&dcp_peer_lock);
	if (!dcp->peer_recalled && !dcp->peer_replug && !dcp->peer_replug_back)
		return;
	now = dcp->peer_replug ||
	      (dcp->peer_recalled && dcp->peer_reserved == dcp->peer_recalled);
	mod_delayed_work(system_freezable_wq, &dcp->peer_recall_wq,
			 now ? 0 : msecs_to_jiffies(DCP_PEER_RETURN_MS));
}

/* Is @con's CRTC on, or off with a mode set (DPMS)? And does the mode need a pair? */
static bool dcp_peer_crtc_enabled(struct apple_connector *con, bool *needs_pair)
{
	struct drm_device *drm = con->base.dev;
	struct drm_modeset_acquire_ctx ctx;
	bool enabled = false;
	int ret;

	*needs_pair = false;
	DRM_MODESET_LOCK_ALL_BEGIN(drm, ctx, 0, ret);
	if (con->base.state && con->base.state->crtc) {
		struct drm_crtc *crtc = con->base.state->crtc;
		struct apple_dcp *dcp = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

		enabled = crtc->state && crtc->state->enable;
		*needs_pair = enabled &&
			      dcp_peer_needs_pair_v27(dcp, dcp_crtc_phys_mode(crtc->state)->clock);
	}
	DRM_MODESET_LOCK_ALL_END(drm, ctx, ret);
	return enabled;
}

/*
 * Have the desktop choose the mode of @dcp's display again when its second
 * engine was asked back, and when it is lent again. Neither the modes withdrawn
 * from a connected display nor a bad link make every compositor do that
 * (Hyprland reads both only on a plug), so report the display unplugged until
 * its CRTC is off. The link itself stays up. Returns whether to look again.
 *
 * Not while the machine could go to sleep for it (dcp_peer_alone()). A recall
 * then has the bad link only, until the lid is open or another display is
 * there; when the engine is back, the fast modes are just offered again.
 */
bool dcp_peer_replug_run_v27(struct apple_dcp *dcp)
{
	struct apple_connector *con = READ_ONCE(dcp->connector);
	bool enabled, needs_pair, alone, again, changed = false, bad = false;

	if (!con || !con->base.dev)
		return false;
	if (!READ_ONCE(con->connected)) {
		/* Really unplugged: that does it, and it is to show up again. */
		scoped_guard(mutex, &dcp_peer_lock) {
			changed = dcp->peer_replug;
			WRITE_ONCE(dcp->peer_replug, false);
		}
		if (changed)
			dcp_queue_hotplug(con);
		return false;
	}
	/* No modeset lock under dcp_peer_lock: atomic check nests them that way. */
	scoped_guard(mutex, &dcp_peer_lock)
		if (!dcp->peer_replug && !dcp->peer_recalled && !dcp->peer_replug_back)
			return false;
	enabled = dcp_peer_crtc_enabled(con, &needs_pair);
	scoped_guard(mutex, &dcp_peer_lock) {
		bool fast = needs_pair || dcp->peer_frames.active;

		alone = dcp_peer_alone(con);
		/* A desktop that keeps the CRTC on gets its display back. */
		switch (dcp_peer_replug_step(dcp->peer_replug,
					     !enabled || time_after(jiffies, dcp->peer_replug_until),
					     dcp->peer_recalled, dcp->peer_replug_back, fast,
					     dcp->peer_reserved, alone)) {
		case DCP_PEER_REPLUG_HIDE:
			dcp->peer_replug_back = !!dcp->peer_recalled;
			dcp->peer_replug_until = jiffies + msecs_to_jiffies(DCP_PEER_REPLUG_MS);
			WRITE_ONCE(dcp->peer_replug, true);
			changed = true;
			break;
		case DCP_PEER_REPLUG_SHOW:
			WRITE_ONCE(dcp->peer_replug, false);
			/* Cut short, to no avail: again when it is not alone. */
			bad = alone && enabled && fast && dcp->peer_recalled;
			if (bad)
				dcp->peer_replug_back = false;
			changed = true;
			break;
		case DCP_PEER_REPLUG_FORGET:
			dcp->peer_replug_back = false;
			break;
		case DCP_PEER_REPLUG_NONE:
			break;
		}
		/* Nothing else looks again when it is not alone any more. */
		again = dcp->peer_replug ||
			(alone && fast && dcp->peer_recalled && !dcp->peer_replug_back);
	}
	if (bad)
		drm_connector_set_link_status_property(&con->base, DRM_MODE_LINK_STATUS_BAD);
	if (changed)
		dcp_queue_hotplug(con);
	return again;
}

/*
 * Move the recall of @dcp's second engine on. @waited: a direct display waits
 * for that engine. Returns whether to look again in DCP_PEER_RECALL_POLL_MS;
 * *@freed is set when an engine may be free for a display that waits.
 *
 * The firmware keeps the allocation it was given with the display hints, so
 * only the same engine is lent again. Another one takes new hints, which come
 * when the display is next turned on (dcp_peer_hints_v27()).
 */
bool dcp_peer_recall_run_v27(struct apple_dcp *dcp, bool waited, bool *freed)
{
	struct apple_dcp *lent, *idle = NULL;
	struct device *idle_dev = NULL;
	bool again = false;

	*freed = false;
	mutex_lock(&dcp_peer_lock);
	lent = dcp->peer_recalled;
	if (!lent) {
		/* Over, by a crash or because the display left. */
		*freed = true;
		goto unlock;
	}
	switch (dcp_peer_recall_step(dcp->peer_reserved == lent, dcp_peer_paired_locked(dcp),
				     waited || dcp_peer_wanted_locked(lent),
				     READ_ONCE(lent->active_typec_route),
				     dcp_peer_engine_busy_locked(lent))) {
	case DCP_PEER_RECALL_WAIT:
		/* The pair stopped for a sleep, which gives the engine back. */
		*freed = waited && dcp->peer_reserved != lent;
		again = true;
		break;
	case DCP_PEER_RECALL_FREE:
		*freed = dcp_peer_recall_locked(lent);
		again = true;
		break;
	case DCP_PEER_RECALL_RETURN:
		if (!dcp->peer_reserved) {
			if (!dcp->crtc || !dcp_peer_eligible_locked(dcp, &dcp->dptxport[0], lent) ||
			    dcp->peer_owner || dcp->peer_unbinding || dcp->crashed ||
			    !dcp->connector || !READ_ONCE(dcp->connector->connected)) {
				/* Off by itself, if neither display is left. */
				if (!lent->peer_unbinding)
					idle = lent;
				break;
			}
			dcp->peer_reserved = lent;
			lent->peer_owner = dcp;
			if (dcp->peer_recall_ids_valid) {
				dcp->peer_tiling.display_id = dcp->peer_recall_ids[0];
				lent->peer_tiling.display_id = dcp->peer_recall_ids[1];
				dcp->peer_tiling.display_id_valid = true;
				lent->peer_tiling.display_id_valid = true;
			}
			if (dcp_peer_wake_locked(dcp, lent))
				break;
		}
		if (dcp->peer_recalled == lent && dcp->peer_reserved == lent) {
			dcp_peer_recall_end_locked(dcp);
			dev_info(dcp->dev, "peer DCP%u reserved again\n", lent->index);
		}
		break;
	case DCP_PEER_RECALL_DONE:
		/* A display behind a dock was first: this one needs another. */
		*freed = waited;
		break;
	}
	if (idle)
		idle_dev = dcp_peer_idle_get_locked(idle);
unlock:
	mutex_unlock(&dcp_peer_lock);
	if (idle) {
		dcp_ext_idle_kick(idle);
		scoped_guard(mutex, &dcp_peer_lock)
			dcp_peer_idle_put_locked(idle);
		put_device(idle_dev);
	}
	return again;
}

int dcp_peer_hints_v27(struct apple_dcp *dcp, struct dptx_port *port,
		      const void *data, size_t size, void *reply, size_t reply_size)
{
	struct dcp_display_hints *r = reply;
	struct apple_dcp *peer = NULL, *released = NULL;
	bool probe = false;
	u32 extra;
	int ret;

	if (size != sizeof(*r) || reply_size != sizeof(*r))
		return -EINVAL;
	memcpy(reply, data, sizeof(*r));
	/* The first word is hint flags, not a return code. The completion
	 * status has a field of its own, leaving the request hints unchanged.
	 */
	r->status = 0;
	if (!dcp->hw.v27_dual_pipe_peer || port->unit || !dcp->crtc)
		return 0;

	extra = dcp_peer_extra_pipes(r->hints, &port->caps);
	memset(&r->allocation, 0, sizeof(r->allocation));
	mutex_lock(&dcp_peer_lock);
	if (dcp->peer_unbinding || dcp->crashed) {
		mutex_unlock(&dcp_peer_lock);
		return -ENODEV;
	}
	if (!extra || !(r->hints[0] & 1)) {
		struct device *peer_dev = NULL;

		/*
		 * Another display, or this one's link goes down: it may be only
		 * blanked, and is to have its pair again when it wakes.
		 */
		if (r->hints[0] & 1) {
			dcp_peer_recall_end_locked(dcp);
			dcp_peer_unpark_locked(dcp);
		}
		released = dcp_peer_release_locked(dcp);
		if (released && !(r->hints[0] & 1) && !dcp->peer_recalled) {
			dcp_peer_unpark_locked(dcp);
			if (released->peer_parker)
				dcp_peer_unpark_locked(released->peer_parker);
			dcp->peer_parked = released;
			released->peer_parker = dcp;
		}
		if (released && !released->peer_unbinding &&
		    READ_ONCE(released->ext_idle_state) != DCP_EXT_IDLE_CLOSED)
			peer_dev = dcp_peer_idle_get_locked(released);
		else
			released = NULL;
		mutex_unlock(&dcp_peer_lock);
		if (released) {
			dcp_ext_idle_kick(released);
			scoped_guard(mutex, &dcp_peer_lock)
				dcp_peer_idle_put_locked(released);
			put_device(peer_dev);
		}
		memset(&r->allocation, 0, sizeof(r->allocation));
		return 0;
	}
	/* This candidate implements a non-tiled, two-pipe reservation. Tiled
	 * panels and more than one peer require the full display allocator.
	 */
	if (extra != 1 || (r->hints[0] & 2) || dcp->peer_owner) {
		mutex_unlock(&dcp_peer_lock);
		return 0;
	}
	peer = dcp->peer_reserved;
	if (!peer) {
		peer = dcp_peer_find_locked(dcp, port);
		/*
		 * The link is set up again while its second engine drives
		 * another display. Answer as before, or the firmware drops the
		 * fast timings for good; DRM offers none of them until then.
		 */
		if (!peer && dcp->peer_recalled) {
			peer = dcp->peer_recalled;
			goto reply;
		}
		if (!peer) {
			mutex_unlock(&dcp_peer_lock);
			dev_info(dcp->dev, "no eligible idle peer for %u extra pipe\n", extra);
			return 0;
		}
		probe = dcp->peer_recalled || dcp->peer_replug_back;
		dcp_peer_recall_end_locked(dcp);
		dcp_peer_unpark_locked(dcp);
		/* A display it was kept for is unplugged: that one starts anew. */
		if (peer->peer_recaller)
			dcp_peer_recall_end_locked(peer->peer_recaller);
		if (peer->peer_parker)
			dcp_peer_unpark_locked(peer->peer_parker);
		dcp->peer_reserved = peer;
		peer->peer_owner = dcp;
		dev_info(dcp->dev, "reserved peer DCP%u for %ux%u, total %u active %u\n",
			 peer->index, get_unaligned_le32(r->hints + 0x38),
			 get_unaligned_le32(r->hints + 0x3c),
			 get_unaligned_le32(r->hints + 0x40),
			 get_unaligned_le32(r->hints + 0x44));
		/* A display that lost its pair has another: show the fast modes. */
		if (!dcp->connector || !READ_ONCE(dcp->connector->connected)) {
			dcp->peer_replug_back = false;
			probe = false;
		}
		if (probe)
			mod_delayed_work(system_freezable_wq, &dcp->peer_recall_wq,
					 msecs_to_jiffies(DCP_PEER_RETURN_MS));
	}
	ret = dcp_peer_wake_locked(dcp, peer);
	/* Taken for another display meanwhile, as above. */
	if (ret == -EAGAIN && dcp->peer_recalled == peer)
		goto reply;
	if (ret) {
		mutex_unlock(&dcp_peer_lock);
		return ret == -ENODEV ? ret : 0;
	}
	/*
	 * The platform limit keeps the reservation: the peer is an engine no
	 * display is routed to, and the firmware keeps the merged timings for
	 * when a pair fits again (dcp_peer_limit_update_v27()). Until then DRM
	 * offers only the modes one engine drives; a mode set of one of them
	 * runs no paired call: it stops a pair that ran, leaving the peer off,
	 * and sets the mode on this engine alone (dcp_peer_modeset_v27()).
	 */
	{
		unsigned int displays, engines;
		bool limited = dcp_peer_limited_locked(dcp, &displays, &engines);

		/* Or else dcp_peer_limit_update_v27() sees the change and probes. */
		if (!probe)
			dcp->peer_limited = limited;
		if (limited && !dcp->peer_recalled && !READ_ONCE(dcp->peer_given_up))
			dev_info(dcp->dev, "platform limit: %u external displays on %u engines: no pair, modes beyond one engine withheld\n",
				 displays, engines);
	}
reply:
	/* The display allocation update writes primary/peer endpoint IDs.
	 * The extra pipe count supplies byte8. This is full dual-pipe, so the
	 * T6050 limited-dual-pipe flag (byte9 bit1) remains clear.
	 */
	r->primary_id = cpu_to_le32(dcp_peer_ufp(dcp));
	r->peer_id = cpu_to_le32(dcp_peer_ufp(peer));
	dev_dbg(dcp->dev, "allocation: main UFP %u, peer UFP %u\n",
		 le32_to_cpu(r->primary_id), le32_to_cpu(r->peer_id));
	r->extra_pipes = extra;
	r->flags &= ~3;
	mutex_unlock(&dcp_peer_lock);
	return 0;
}
