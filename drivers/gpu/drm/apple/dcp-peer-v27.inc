/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

/* Logical peer allocation for a merged mode. This only reserves an otherwise
 * unrouted DCP; it never replaces a physical route.
 */
/*
 * The platform limit on merged modes (dcp_fabric_merged_fits()) holds for the
 * external display processors whose node says so (apple,merged-mode-limit).
 */
static bool dcp_peer_limit_applies(struct apple_dcp *dcp)
{
	return dcp->fw_compat == DCP_FIRMWARE_V_27_0 &&
	       (dcp->hw.v27_peer_role == DCP_PEER_SHARED ||
		of_property_read_bool(dcp->dev->of_node, "apple,merged-mode-limit"));
}

/*
 * Whether the platform limit leaves @dcp's display no pair. The external
 * engines of its DRM device are counted, and the external displays present on
 * them: its own always, since its display hints come before its connector is
 * reported connected.
 */
static bool dcp_peer_limited_locked(struct apple_dcp *dcp, unsigned int *displays,
				    unsigned int *engines)
{
	unsigned int present = 0, count = 0;
	struct drm_crtc *crtc;

	lockdep_assert_held(&dcp_peer_lock);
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
	/* A lent engine goes to the display that asked for it, no spare is kept. */
	if (dcp->hw.v27_peer_role == DCP_PEER_SHARED)
		return dcp->peer_recalled || dcp->pair_failed;
	/* The pair this driver sets up takes one engine more. */
	return !dcp_fabric_merged_fits(present, 1, count);
}

/* The number the firmware knows an engine by: T604x name it apple,dcp-endpoint. */
u32 dcp_peer_id_v27(const struct apple_dcp *dcp)
{
	return dcp->index ?: dcp->peer_endpoint;
}

static int dcp_peer_wake_v27(struct apple_dcp *peer)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_peer_wake_v27, peer);
	return dcp_ext_idle_wake(peer);
}

static struct apple_dcp *dcp_peer_release_locked(struct apple_dcp *dcp);
static bool dcp_peer_lend_again_locked(struct apple_dcp *dcp);

/* More than the display processors of any board with the limit. */
#define DCP_PEER_LIMIT_DISPLAYS	8

/* Have @con probed again; @bad: its CRTC needs another mode for a picture. */
static void dcp_peer_report_v27(struct apple_connector *con, bool bad)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_peer_report_v27, con, bad);
	if (bad)
		drm_connector_set_link_status_property(&con->base, DRM_MODE_LINK_STATUS_BAD);
	dcp_queue_hotplug(con);
}

/*
 * An external display of @drm came or went: the platform limit may now give
 * another display its pair, or take it away. Have the connector of each
 * display whose limit changed probed again, so that its merged modes are
 * offered only while a pair fits (dcp_mode_valid()). A display that runs a
 * pair when the limit takes it away, or whose pair failed, is also reported
 * with a bad link, for the compositor to set one of the modes it is left with.
 */
void dcp_peer_limit_update_v27(struct drm_device *drm)
{
	struct apple_connector *probe[DCP_PEER_LIMIT_DISPLAYS];
	struct apple_dcp *wake[DCP_PEER_LIMIT_DISPLAYS];
	struct device *wake_dev[DCP_PEER_LIMIT_DISPLAYS];
	bool bad[DCP_PEER_LIMIT_DISPLAYS];
	unsigned int n = 0, wakes = 0, i;
	struct drm_crtc *crtc;

	if (!drm->mode_config.num_crtc)
		return;
	scoped_guard(mutex, &dcp_peer_lock) {
		drm_for_each_crtc(crtc, drm) {
			struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);
			unsigned int displays = 0, engines = 0;
			struct apple_connector *con;
			bool limited;

			if (!p || !dcp_peer_limit_applies(p))
				continue;
			/* It may have gone idle since its own display left. */
			if (dcp_peer_lend_again_locked(p) && wakes < ARRAY_SIZE(wake) &&
			    READ_ONCE(p->peer_reserved->ext_idle_state) != DCP_EXT_IDLE_ON) {
				wake[wakes++] = p->peer_reserved;
				wake_dev[wakes - 1] = dcp_peer_idle_get_locked(p->peer_reserved);
			}
			limited = dcp_peer_limited_locked(p, &displays, &engines);
			if (limited == p->peer_limited && !p->peer_dark)
				continue;
			p->peer_limited = limited;
			/* Only a display with merged modes has a peer reserved. */
			con = READ_ONCE(p->connector);
			if (!con || !READ_ONCE(con->connected) ||
			    (!p->peer_reserved && !p->peer_granted && !p->peer_dark) ||
			    n == ARRAY_SIZE(probe))
				continue;
			dev_info(p->dev, "platform limit: %u external displays on %u engines: %s\n",
				 displays, engines, limited ?
				 "no pair, modes beyond one engine withdrawn" :
				 "a pair fits, modes beyond one engine offered again");
			probe[n] = con;
			bad[n++] = p->peer_dark ||
				   (limited && (p->peer_frames.active || p->peer_tiling.vftg));
			p->peer_dark = false;
		}
	}
	/* Before its display is offered the modes that need it. */
	for (i = 0; i < wakes; i++) {
		int ret = dcp_peer_wake_v27(wake[i]);

		scoped_guard(mutex, &dcp_peer_lock) {
			struct apple_dcp *owner = wake[i]->peer_owner;

			dcp_peer_idle_put_locked(wake[i]);
			if (ret && owner) {
				/* Not lent again: its idle state refuses it from now on. */
				owner->peer_recalled = owner->peer_limited = true;
				dcp_peer_release_locked(owner);
			}
		}
		put_device(wake_dev[i]);
	}
	/* Outside dcp_peer_lock: atomic check takes it under the modeset locks. */
	for (i = 0; i < n; i++)
		dcp_peer_report_v27(probe[i], bad[i]);
}

/* A pair that fails this often in a row is not tried again for a while. */
#define DCP_PEER_FAILURES	3
#define DCP_PEER_FAILED_MS	30000

/*
 * A mode set failed after its atomic check: the CRTC has no picture and user
 * space was not told. This runs under the modeset locks, so the hotplug work
 * does the rest. It sets the same mode again (dcp_mode_finish() queues it for
 * an invalidated one), which mends what only got in the way, such as a call in
 * flight. A mode that needs the pair and fails twice is withdrawn with all
 * others that need it, and dcp_peer_limit_update_v27() reports the display.
 */
static void dcp_peer_mode_failed_v27(struct apple_dcp *dcp, bool pair)
{
	struct apple_connector *con;
	bool retry;

	if (dcp->hw.v27_peer_role != DCP_PEER_SHARED)
		return;
	scoped_guard(mutex, &dcp_peer_lock) {
		if (dcp->crashed || dcp->peer_unbinding)
			return;
		/* One engine's mode that fails time and again waits for that work. */
		if (!pair && READ_ONCE(dcp->hotplug_retrain_stopped))
			return;
		/* No pair to try: a second display has the peer, or it was given up. */
		retry = !pair || !(dcp->peer_recalled || dcp->pair_failed);
		if (pair && retry) {
			/* The work retries neither during an enable nor after too many. */
			retry = !dcp->pair_retried && !READ_ONCE(dcp->typec_enable_pending) &&
				!READ_ONCE(dcp->hotplug_retrain_stopped);
			dcp->pair_retried = retry;
			if (!retry) {
				dcp->pair_failed = true;
				dcp->peer_failed_at = jiffies;
				if (dcp->peer_failures < DCP_PEER_FAILURES)
					dcp->peer_failures++;
			}
		}
		if (!retry)
			dcp->peer_dark = true;
		con = READ_ONCE(dcp->connector);
	}
	if (retry) {
		dcp_mode_invalidate(&dcp->mode_state);
		return;
	}
	dev_warn(dcp->dev, "no pair for this mode, left with the modes one engine drives\n");
	if (con)
		dcp_queue_hotplug(con);
}

/* A few in a row: more would mean that the mode list never changes. */
#define DCP_PEER_LOST_MODES	3

/*
 * The mode passed its check, but the link that came up for it lists only what
 * one engine drives, as no peer was free. Report that to user space.
 */
void dcp_peer_mode_lost_v27(struct apple_dcp *dcp)
{
	struct apple_connector *con;

	if (dcp->fw_compat != DCP_FIRMWARE_V_27_0 ||
	    dcp->hw.v27_peer_role != DCP_PEER_SHARED)
		return;
	scoped_guard(mutex, &dcp_peer_lock) {
		if (dcp->crashed || dcp->peer_unbinding)
			return;
		if (dcp->peer_lost_modes >= DCP_PEER_LOST_MODES &&
		    time_after(jiffies, dcp->peer_lost_at + msecs_to_jiffies(DCP_PEER_FAILED_MS)))
			dcp->peer_lost_modes = 0;
		if (dcp->peer_lost_modes >= DCP_PEER_LOST_MODES)
			return;
		dcp->peer_lost_modes++;
		dcp->peer_lost_at = jiffies;
		dcp->peer_dark = true;
		con = READ_ONCE(dcp->connector);
	}
	if (con)
		dcp_queue_hotplug(con);
}

/* Whether the pair failed for the display, and @clock_khz needs it. */
bool dcp_peer_mode_dropped_v27(struct apple_dcp *dcp, u32 width, u32 clock_khz)
{
	return READ_ONCE(dcp->pair_failed) && dcp_peer_needs_pair_v27(dcp, width, clock_khz);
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
	if (write)
		return dcp_peer_tiling_set(&dcp->peer_tiling,
					      &peer->peer_tiling, event, param, *value);
	return dcp_peer_tiling_get(&dcp->peer_tiling, &peer->peer_tiling,
				     event, param, value);
}

static bool dcp_peer_allocating_locked(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp_peer_lock);
	return (dcp->peer_link == DCP_PEER_TRAINING || dcp->peer_link == DCP_PEER_ATTACHED) &&
	       dcp->peer_attachment == READ_ONCE(dcp->typec_generation) &&
	       !dcp->peer_release_pending && !dcp->peer_quarantined &&
	       !dcp->peer_unbinding && !dcp->crashed &&
	       dptx_service_available(&dcp->dptxport[0]);
}

static void dcp_peer_queue_withdraw_locked(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp_peer_lock);
	KUNIT_STATIC_STUB_REDIRECT(dcp_peer_queue_withdraw_locked, dcp);
	if (!dcp->peer_unbinding && !dcp->crashed)
		mod_delayed_work(system_dfl_wq, &dcp->peer_withdraw_work, 0);
}

void dcp_peer_display_ids_v27(struct apple_dcp *dcp, u32 own, u32 related)
{
	struct apple_dcp *peer;

	guard(mutex)(&dcp_peer_lock);
	peer = dcp->peer_reserved ?: dcp->peer_owner;
	if (!peer || dcp->peer_unbinding || peer->peer_unbinding)
		return;
	if (dcp->hw.v27_peer_role == DCP_PEER_SECONDARY)
		return;
	if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY) {
		if (!dcp_peer_allocating_locked(dcp) || peer->peer_owner != dcp ||
		    dcp->peer_allocation != dcp->peer_generation)
			return;
		/* Do not replace the IDs in a live tiling rendezvous. */
		if (own == related ||
		    (dcp->peer_ids && (own != dcp->peer_tiling.display_id ||
				       related != peer->peer_tiling.display_id))) {
			dcp_peer_release_locked(dcp);
			return;
		}
		dcp->peer_ids = dcp->peer_generation;
	} else if (own == related) {
		return;
	}
	/* D575 carries external display IDs, not crossbar endpoint indices. */
	dcp->peer_tiling.display_id = own;
	dcp->peer_tiling.display_id_valid = true;
	peer->peer_tiling.display_id = related;
	peer->peer_tiling.display_id_valid = true;
}

static struct apple_dcp *dcp_peer_release_locked(struct apple_dcp *dcp)
{
	struct apple_dcp *released = NULL;

	lockdep_assert_held(&dcp_peer_lock);
	if (dcp->peer_reserved) {
		if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY) {
			/*
			 * Revoke admission, but leave both halves of the current
			 * frame and the tiling callbacks intact until paired stop.
			 */
			bool withdrawing = !dcp->peer_release_pending;

			dcp->peer_ids = 0;
			dcp->peer_release_pending = true;
			if (dcp->peer_frames.active || dcp->peer_tiling.vftg ||
			    dcp->peer_stop_owed) {
				dcp_mode_invalidate(&dcp->mode_state);
				if (withdrawing)
					dcp_peer_queue_withdraw_locked(dcp);
				return NULL;
			}
			if (dcp->peer_transition_active || dcp->crashed)
				return NULL;
			dcp->peer_allocation = 0;
		}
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
		dcp->peer_release_pending = false;
		memset(&dcp->peer_tiling, 0, sizeof(dcp->peer_tiling));
		memset(&released->peer_tiling, 0, sizeof(released->peer_tiling));
		released->peer_owner = NULL;
		dcp->peer_reserved = NULL;
		dcp_fabric_pmp_idle(dcp);
		dcp_fabric_pmp_idle(released);
	}
	return released;
}

/* Whether no display uses @peer's outputs, nor waits for them. */
static bool dcp_peer_outputs_free(struct apple_dcp *dcp, struct apple_dcp *peer)
{
	lockdep_assert_held(&dcp_peer_lock);
	if (peer->fixed_phy || peer->active_typec_route ||
	    (peer->connector && READ_ONCE(peer->connector->connected)))
		return false;
	if (dcp->hw.v27_peer_role != DCP_PEER_SHARED)
		return !peer->nr_typec_routes;
	return !peer->peer_taken && !READ_ONCE(peer->typec_cable_connected) &&
	       (!peer->peer_promised || time_after(jiffies, peer->peer_promised));
}

/*
 * The hybrid's fixed PHY and Type-C routes stay on the primary. Its peer
 * has no connector and never takes a route. Unlike the automatic pool it
 * has no idle power cycle, so only a running service can supply its caps.
 */
static bool dcp_peer_matches_v27(struct apple_dcp *dcp, struct apple_dcp *peer)
{
	struct dptx_port *port = &dcp->dptxport[0];

	lockdep_assert_held(&dcp_peer_lock);
	if (!peer || !READ_ONCE(peer->active) || peer->crashed || peer->peer_unbinding ||
	    peer->peer_reserved || !dcp_peer_outputs_free(dcp, peer) ||
	    READ_ONCE(peer->ext_idle_state) == DCP_EXT_IDLE_FAILED ||
	    READ_ONCE(peer->ext_idle_state) == DCP_EXT_IDLE_CLOSED ||
	    !dcp_peer_index_allowed(dcp_peer_id_v27(dcp), dcp_peer_id_v27(peer)) ||
	    peer->dptx_die != dcp->dptx_die ||
	    !peer->crtc || peer->crtc->base.dev != dcp->crtc->base.dev ||
	    peer->fw_compat != DCP_FIRMWARE_V_27_0 ||
	    !dptx_service_available(&peer->dptxport[0]) ||
	    peer->dptxport[0].caps.width < port->caps.width ||
	    peer->dptxport[0].caps.total_rate < port->caps.total_rate ||
	    peer->dptxport[0].caps.active_rate < port->caps.active_rate ||
	    peer->dptxport[0].connected || peer->dptxport[1].connected)
		return false;

	if (dcp->hw.v27_peer_role == DCP_PEER_AUTO ||
	    dcp->hw.v27_peer_role == DCP_PEER_SHARED)
		return peer->hw.v27_peer_role == dcp->hw.v27_peer_role;

	return dcp->hw.v27_peer_role == DCP_PEER_PRIMARY &&
	       peer->hw.v27_peer_role == DCP_PEER_SECONDARY &&
	       !peer->peer_quarantined && !dcp->peer_quarantined &&
	       port->caps.width && port->caps.total_rate && port->caps.active_rate &&
	       READ_ONCE(dcp->pmp_display_acked) && READ_ONCE(peer->pmp_display_acked) &&
	       dptx_service_available(port) && !peer->dptx_die &&
	       !peer->connector && !peer->phy && !peer->dptxport[0].release_owed &&
	       !peer->dptxport[1].release_owed &&
	       !READ_ONCE(peer->sleep_v27_closed) &&
	       READ_ONCE(peer->ext_idle_state) == DCP_EXT_IDLE_ON;
}

static bool dcp_peer_current_locked(struct apple_dcp *dcp, struct apple_dcp *peer)
{
	lockdep_assert_held(&dcp_peer_lock);
	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY)
		return true;
	return dcp->peer_link == DCP_PEER_ATTACHED && dcp_peer_allocating_locked(dcp) &&
	       dcp->peer_reserved == peer && peer->peer_owner == dcp &&
	       dcp->peer_allocation == dcp->peer_generation &&
	       dcp->peer_ids == dcp->peer_generation &&
	       dcp->peer_tiling.display_id_valid && peer->peer_tiling.display_id_valid &&
	       dcp_peer_matches_v27(dcp, peer);
}

static bool dcp_peer_setup_allowed(struct apple_dcp *dcp, struct apple_dcp *peer)
{
	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY)
		return true;
	guard(mutex)(&dcp_peer_lock);
	return dcp_peer_current_locked(dcp, peer);
}

/* AFK teardown is terminal for the service. Never wait on its RX thread. */
void dcp_peer_service_lost_v27(struct apple_dcp *dcp)
{
	struct apple_dcp *owner;

	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY &&
	    dcp->hw.v27_peer_role != DCP_PEER_SECONDARY)
		return;
	guard(mutex)(&dcp_peer_lock);
	owner = dcp->peer_owner ?: dcp;
	if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY) {
		owner->peer_link = DCP_PEER_RETIRING;
		dcp_mode_invalidate(&owner->mode_state);
	}
	dcp_peer_release_locked(owner);
}

#define DCP_PEER_PROMISE_MS	5000

static bool dcp_peer_pair_live_locked(struct apple_dcp *dcp)
{
	struct apple_dcp *peer = dcp->peer_reserved;

	lockdep_assert_held(&dcp_peer_lock);
	return dcp->peer_transition_active || dcp->peer_frames.active ||
	       dcp->peer_tiling.vftg || dcp->peer_tiling.member ||
	       (peer && (peer->peer_tiling.vftg || peer->peer_tiling.member));
}

/* Give the recalled peer of a stopped pair back, for the display that waits. */
static bool dcp_peer_give_back_locked(struct apple_dcp *dcp)
{
	struct apple_dcp *peer = dcp->peer_reserved;

	lockdep_assert_held(&dcp_peer_lock);
	if (!peer || !dcp->peer_recalled)
		return false;
	if (dcp->peer_tiling.display_id_valid && peer->peer_tiling.display_id_valid) {
		dcp->peer_saved_ids[0] = dcp->peer_tiling.display_id;
		dcp->peer_saved_ids[1] = peer->peer_tiling.display_id;
	} else {
		dcp->peer_granted = false;
	}
	if (!dcp_peer_release_locked(dcp))
		return false;
	peer->peer_promised = (jiffies + msecs_to_jiffies(DCP_PEER_PROMISE_MS)) ?: 1;
	dev_info(dcp->dev, "%s given back for a second display\n", dev_name(peer->dev));
	return true;
}

/*
 * A display takes @peer, which may be lent as the second engine of another
 * display's pair. Until dcp_peer_taken_v27() no pair may reserve it again.
 * An unused reservation ends here. A running pair is
 * recalled: its connector's hotplug has dcp_peer_limit_update_v27() withdraw
 * the modes that need it, and the mode set that follows stops the pair
 * (dcp_peer_give_back_locked()). Returns whether @peer is still in use; the
 * waiting display is then routed by dcp_fabric_peer_returned().
 */
bool dcp_peer_recall_v27(struct apple_dcp *peer)
{
	struct apple_connector *con;
	struct apple_dcp *owner;
	bool asked, busy;

	if (peer->hw.v27_peer_role != DCP_PEER_SHARED)
		return false;
	scoped_guard(mutex, &dcp_peer_lock) {
		peer->peer_promised = 0;
		owner = peer->peer_owner;
		if (!owner) {
			peer->peer_taken = true;
			return false;
		}
		asked = owner->peer_recalled;
		owner->peer_recalled = true;
		busy = dcp_peer_pair_live_locked(owner) || !dcp_peer_give_back_locked(owner);
		if (!busy) {
			peer->peer_promised = 0;
			peer->peer_taken = true;
		}
		con = READ_ONCE(owner->connector);
	}
	if (con && !asked)
		dcp_queue_hotplug(con);
	return busy;
}

#define DCP_PEER_REFUSALS	3

/*
 * The route that took @peer is up, or has failed. A display that waits tries
 * again when the promise ends, a few times. Then the pair may have @peer back.
 */
void dcp_peer_taken_v27(struct apple_dcp *peer, bool routed)
{
	struct drm_crtc *crtc;

	if (peer->hw.v27_peer_role != DCP_PEER_SHARED || !peer->crtc)
		return;
	guard(mutex)(&dcp_peer_lock);
	peer->peer_taken = false;
	if (routed) {
		peer->peer_refusals = 0;
		return;
	}
	drm_for_each_crtc(crtc, peer->crtc->base.dev) {
		struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

		if (!p || p == peer || !p->peer_recalled || p->peer_unbinding)
			continue;
		if (peer->peer_refusals < DCP_PEER_REFUSALS) {
			peer->peer_refusals++;
			peer->peer_promised = (jiffies + msecs_to_jiffies(DCP_PEER_PROMISE_MS)) ?: 1;
			dcp_fabric_peer_returned_after(p, msecs_to_jiffies(DCP_PEER_PROMISE_MS));
		} else if (READ_ONCE(p->connector)) {
			dcp_queue_hotplug(READ_ONCE(p->connector));
		}
		return;
	}
}

/*
 * No display uses @peer any more. Have each display it was recalled from
 * looked at again, once the fabric is done with the route that ended.
 */
void dcp_peer_freed_v27(struct apple_dcp *peer)
{
	struct drm_crtc *crtc;

	if (peer->hw.v27_peer_role != DCP_PEER_SHARED || !peer->crtc)
		return;
	guard(mutex)(&dcp_peer_lock);
	peer->peer_refusals = 0;
	drm_for_each_crtc(crtc, peer->crtc->base.dev) {
		struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

		if (p && p != peer && p->peer_recalled && !p->peer_unbinding)
			dcp_fabric_peer_returned(p);
	}
}

/*
 * The waiting displays were routed: @dcp's own may have its pair back if its
 * peer is still free. Returns the time to look again while the peer is
 * promised to a display that has not come for it, or 0.
 */
unsigned long dcp_peer_lend_check_v27(struct apple_dcp *dcp)
{
	struct apple_connector *con;
	struct drm_crtc *crtc;

	if (dcp->hw.v27_peer_role != DCP_PEER_SHARED || !dcp->crtc)
		return 0;
	scoped_guard(mutex, &dcp_peer_lock) {
		if (!dcp->peer_recalled || dcp->peer_reserved || dcp->peer_unbinding)
			return 0;
		drm_for_each_crtc(crtc, dcp->crtc->base.dev) {
			struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);
			unsigned long now = jiffies;

			if (p && p != dcp && p->peer_promised &&
			    !time_after(now, p->peer_promised))
				return p->peer_promised - now + 1;
		}
		con = READ_ONCE(dcp->connector);
	}
	/* Its hotplug work reserves the peer: dcp_peer_limit_update_v27(). */
	if (con)
		dcp_queue_hotplug(con);
	return 0;
}

/* Pairs merge upwards only: whether an engine above @dcp could be its peer. */
static bool dcp_peer_leads_locked(struct apple_dcp *dcp)
{
	struct drm_crtc *crtc;

	lockdep_assert_held(&dcp_peer_lock);
	drm_for_each_crtc(crtc, dcp->crtc->base.dev) {
		struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

		if (p && p->hw.v27_peer_role == DCP_PEER_SHARED &&
		    dcp_peer_index_allowed(dcp_peer_id_v27(dcp), dcp_peer_id_v27(p)))
			return true;
	}
	return false;
}

/* A lent engine that is lost may still scan out: no display gets it. */
bool dcp_peer_unusable_v27(struct apple_dcp *dcp)
{
	return dcp->hw.v27_peer_role == DCP_PEER_SHARED && READ_ONCE(dcp->crashed);
}

/* The display that took @dcp's peer left: reserve it again for the pair. */
static bool dcp_peer_lend_again_locked(struct apple_dcp *dcp)
{
	struct drm_crtc *crtc;

	lockdep_assert_held(&dcp_peer_lock);
	if (!dcp->peer_recalled || dcp->peer_reserved || dcp->peer_owner ||
	    dcp->peer_unbinding || dcp->crashed)
		return false;
	if (!dcp->peer_granted) {
		dcp->peer_recalled = false;
		return false;
	}
	drm_for_each_crtc(crtc, dcp->crtc->base.dev) {
		struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

		if (!dcp_peer_matches_v27(dcp, p) || p->peer_owner ||
		    dcp_peer_id_v27(p) != dcp->peer_granted_id)
			continue;
		dcp->peer_reserved = p;
		p->peer_owner = dcp;
		dcp->peer_tiling.display_id = dcp->peer_saved_ids[0];
		p->peer_tiling.display_id = dcp->peer_saved_ids[1];
		dcp->peer_tiling.display_id_valid = p->peer_tiling.display_id_valid = true;
		dcp->peer_recalled = false;
		return true;
	}
	return false;
}

/* Half the time dptxport_set_hpd() gives the firmware: hints can come during it. */
#define DCP_PEER_START_MS	500

/* Stopped for a deep sleep and not back yet, as opposed to idle. */
static bool dcp_peer_restarting(struct apple_dcp *p)
{
	return READ_ONCE(p->s2r_fw_down) &&
	       READ_ONCE(p->ext_idle_state) == DCP_EXT_IDLE_ON;
}

/* Whether the free engine that could be @dcp's peer is still starting. */
static bool dcp_peer_starting(struct apple_dcp *dcp)
{
	struct drm_crtc *crtc;

	guard(mutex)(&dcp_peer_lock);
	if (dcp->peer_reserved || dcp->peer_unbinding || dcp->crashed)
		return false;
	drm_for_each_crtc(crtc, dcp->crtc->base.dev) {
		struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

		if (p && p->hw.v27_peer_role == DCP_PEER_SHARED &&
		    dcp_peer_index_allowed(dcp_peer_id_v27(dcp), dcp_peer_id_v27(p)) &&
		    (!p->crashed || dcp_peer_restarting(p)) &&
		    !p->peer_unbinding && dcp_peer_outputs_free(dcp, p) &&
		    (dcp_peer_restarting(p) || !READ_ONCE(p->active) ||
		     !dptx_service_available(&p->dptxport[0])))
			return true;
	}
	return false;
}

/*
 * The engines start side by side, at boot and after a sleep. A display that is
 * there from the start may be described first: without its peer it would keep
 * one engine's modes until it is plugged in again.
 */
static void dcp_peer_wait_start(struct apple_dcp *dcp)
{
	unsigned long end = jiffies + msecs_to_jiffies(DCP_PEER_START_MS);

	while (dcp_peer_starting(dcp) && time_before(jiffies, end))
		msleep(20);
}

int dcp_peer_hints_v27(struct apple_dcp *dcp, struct dptx_port *port,
		      const void *data, size_t size, void *reply, size_t reply_size)
{
	struct dcp_display_hints *r = reply;
	struct apple_dcp *peer = NULL, *released = NULL;
	struct drm_crtc *crtc;
	bool need_wake = false;
	u32 extra;

	if (size != sizeof(*r) || reply_size != sizeof(*r))
		return -EINVAL;
	memcpy(reply, data, sizeof(*r));
	/* The first word is hint flags, not a return code. The completion
	 * status has a field of its own, leaving the request hints unchanged.
	 */
	r->status = 0;
	if (!dcp->hw.v27_peer_role || port->unit || !dcp->crtc)
		return 0;

	extra = dcp_peer_extra_pipes(r->hints, &port->caps);
	/*
	 * A display whose fastest mode wants more engines still gets the one
	 * there is to lend, for the modes two can drive.
	 */
	if (dcp->hw.v27_peer_role == DCP_PEER_SHARED)
		extra = min(extra, 1);
	memset(&r->allocation, 0, sizeof(r->allocation));
	if (dcp->hw.v27_peer_role == DCP_PEER_SECONDARY)
		return 0;
	if (extra == 1 && dcp->hw.v27_peer_role == DCP_PEER_SHARED)
		dcp_peer_wait_start(dcp);

	mutex_lock(&dcp_peer_lock);
	if (dcp->peer_unbinding || dcp->crashed) {
		mutex_unlock(&dcp_peer_lock);
		return -ENODEV;
	}
	if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY && !dcp_peer_allocating_locked(dcp)) {
		mutex_unlock(&dcp_peer_lock);
		return 0;
	}
	dcp->peer_granted = false;
	/* Not pair_retried: a sink may reconnect after each failed try. */
	if (dcp->peer_failures >= DCP_PEER_FAILURES &&
	    time_after(jiffies, dcp->peer_failed_at + msecs_to_jiffies(DCP_PEER_FAILED_MS)))
		dcp->peer_failures = 0;
	if (dcp->peer_failures < DCP_PEER_FAILURES)
		dcp->pair_failed = false;
	/* A new display takes whichever engine is free now. */
	if (!dcp->peer_reserved)
		dcp->peer_recalled = false;
	if (!extra || (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY &&
		       (extra != 1 || (r->hints[0] & 2)))) {
		struct device *peer_dev = NULL;

		released = dcp_peer_release_locked(dcp);
		if (released && released->hw.v27_peer_role != DCP_PEER_SECONDARY &&
		    !released->peer_unbinding &&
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
	if (peer && dcp->hw.v27_peer_role == DCP_PEER_PRIMARY &&
	    (peer->peer_owner != dcp || dcp->peer_allocation != dcp->peer_generation ||
	     !dcp_peer_matches_v27(dcp, peer))) {
		dcp_peer_release_locked(dcp);
		mutex_unlock(&dcp_peer_lock);
		return 0;
	}
	if (!peer) {
		drm_for_each_crtc(crtc, dcp->crtc->base.dev) {
			struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

			if (!dcp_peer_matches_v27(dcp, p) || p->peer_owner)
				continue;
			if (!peer || dcp_peer_id_v27(p) < dcp_peer_id_v27(peer))
				peer = p;
		}
		if (!peer) {
			/* Its display moves to an engine that can lead a pair. */
			if (dcp->hw.v27_peer_role == DCP_PEER_SHARED &&
			    !dcp_peer_leads_locked(dcp)) {
				WRITE_ONCE(dcp->peer_starved, true);
				dcp_fabric_peer_returned_after(dcp, HZ);
			}
			mutex_unlock(&dcp_peer_lock);
			dev_info(dcp->dev, "no eligible idle peer for %u extra pipe\n", extra);
			return 0;
		}
		if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY) {
			dcp->peer_allocation = dcp->peer_generation;
			dcp->peer_ids = 0;
		}
		dcp->peer_reserved = peer;
		peer->peer_owner = dcp;
		dev_info(dcp->dev, "reserved peer DCP%u for %ux%u, total %u active %u\n",
			 dcp_peer_id_v27(peer), get_unaligned_le32(r->hints + 0x38),
			 get_unaligned_le32(r->hints + 0x3c),
			 get_unaligned_le32(r->hints + 0x40),
			 get_unaligned_le32(r->hints + 0x44));
	}
	need_wake = READ_ONCE(peer->ext_idle_state) != DCP_EXT_IDLE_ON;
	if (need_wake) {
		struct device *peer_dev;
		int wake_ret;

		peer_dev = dcp_peer_idle_get_locked(peer);
		peer->peer_waking++;
		mutex_unlock(&dcp_peer_lock);
		wake_ret = dcp_ext_idle_wake(peer);
		mutex_lock(&dcp_peer_lock);
		if (!WARN_ON_ONCE(!peer->peer_waking))
			peer->peer_waking--;
		dcp_peer_idle_put_locked(peer);
		if (wake_ret || dcp->peer_unbinding || dcp->crashed ||
		    dcp->peer_reserved != peer || peer->peer_owner != dcp ||
		    peer->peer_unbinding || peer->crashed ||
		    READ_ONCE(peer->sleep_v27_closed) ||
		    READ_ONCE(peer->ext_idle_state) != DCP_EXT_IDLE_ON) {
			if (dcp->peer_reserved == peer && peer->peer_owner == dcp)
				dcp_peer_release_locked(dcp);
			mutex_unlock(&dcp_peer_lock);
			put_device(peer_dev);
			return wake_ret ? 0 : -ENODEV;
		}
		put_device(peer_dev);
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

		dcp->peer_limited = dcp_peer_limited_locked(dcp, &displays, &engines);
		if (dcp->peer_limited)
			dev_info(dcp->dev, "platform limit: %u external displays on %u engines: no pair, modes beyond one engine withheld\n",
				 displays, engines);
	}
	/* The display allocation update writes primary/peer endpoint IDs.
	 * The extra pipe count supplies byte8. This is full dual-pipe, so the
	 * T6050 limited-dual-pipe flag (byte9 bit1) remains clear.
	 */
	dcp->peer_release_pending = false;
	dcp->peer_granted = true;
	dcp->peer_granted_id = dcp_peer_id_v27(peer);
	r->primary_id = cpu_to_le32(dcp_peer_id_v27(dcp));
	r->peer_id = cpu_to_le32(dcp_peer_id_v27(peer));
	r->extra_pipes = extra;
	r->flags &= ~3;
	mutex_unlock(&dcp_peer_lock);
	return 0;
}
