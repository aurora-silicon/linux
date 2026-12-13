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
	       of_property_read_bool(dcp->dev->of_node, "apple,merged-mode-limit");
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
	/* The pair this driver sets up takes one engine more. */
	return !dcp_fabric_merged_fits(present, 1, count);
}

/* More than the display processors of any board with the limit. */
#define DCP_PEER_LIMIT_DISPLAYS	8

/*
 * An external display of @drm came or went: the platform limit may now give
 * another display its pair, or take it away. Have the connector of each
 * display whose limit changed probed again, so that its merged modes are
 * offered only while a pair fits (dcp_mode_valid()). A display that runs a
 * pair when the limit takes it away is also reported with a bad link, for the
 * compositor to set one of the modes it is left with.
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

			if (!p || !dcp_peer_limit_applies(p))
				continue;
			limited = dcp_peer_limited_locked(p, &displays, &engines);
			if (limited == p->peer_limited)
				continue;
			p->peer_limited = limited;
			/* Only a display with merged modes has a peer reserved. */
			con = READ_ONCE(p->connector);
			if (!con || !READ_ONCE(con->connected) || !p->peer_reserved ||
			    n == ARRAY_SIZE(probe))
				continue;
			dev_info(p->dev, "platform limit: %u external displays on %u engines: %s\n",
				 displays, engines, limited ?
				 "no pair, modes beyond one engine withdrawn" :
				 "a pair fits, modes beyond one engine offered again");
			probe[n] = con;
			bad[n++] = limited && (p->peer_frames.active || p->peer_tiling.vftg);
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
		return dcp_peer_tiling_set_v27(&dcp->peer_tiling,
					      &peer->peer_tiling, event, param, *value);
	return dcp_peer_tiling_get_v27(&dcp->peer_tiling, &peer->peer_tiling,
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

static struct apple_dcp *dcp_peer_release_locked(struct apple_dcp *dcp);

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
	    peer->peer_reserved || peer->fixed_phy || peer->nr_typec_routes ||
	    peer->active_typec_route || (peer->connector && peer->connector->connected) ||
	    READ_ONCE(peer->ext_idle_state) == DCP_EXT_IDLE_FAILED ||
	    READ_ONCE(peer->ext_idle_state) == DCP_EXT_IDLE_CLOSED ||
	    !dcp_peer_index_allowed(dcp->index, peer->index) ||
	    peer->dptx_die != dcp->dptx_die ||
	    !peer->crtc || peer->crtc->base.dev != dcp->crtc->base.dev ||
	    peer->fw_compat != DCP_FIRMWARE_V_27_0 ||
	    !dptx_service_available(&peer->dptxport[0]) ||
	    peer->dptxport[0].caps.width < port->caps.width ||
	    peer->dptxport[0].caps.total_rate < port->caps.total_rate ||
	    peer->dptxport[0].caps.active_rate < port->caps.active_rate ||
	    peer->dptxport[0].connected || peer->dptxport[1].connected)
		return false;

	if (dcp->hw.v27_peer_role == DCP_PEER_AUTO)
		return peer->hw.v27_peer_role == DCP_PEER_AUTO;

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

int dcp_peer_hints_v27(struct apple_dcp *dcp, struct dptx_port *port,
		      const void *data, size_t size, void *reply, size_t reply_size)
{
	struct dcp_display_hints_v27 *r = reply;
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
	memset(&r->allocation, 0, sizeof(r->allocation));
	if (dcp->hw.v27_peer_role == DCP_PEER_SECONDARY)
		return 0;

	mutex_lock(&dcp_peer_lock);
	if (dcp->peer_unbinding || dcp->crashed) {
		mutex_unlock(&dcp_peer_lock);
		return -ENODEV;
	}
	if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY && !dcp_peer_allocating_locked(dcp)) {
		mutex_unlock(&dcp_peer_lock);
		return 0;
	}
	if (!extra || (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY &&
		       (extra != 1 || (r->hints[0] & 2)))) {
		struct device *peer_dev = NULL;

		released = dcp_peer_release_locked(dcp);
		if (released && released->hw.v27_peer_role == DCP_PEER_AUTO &&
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
			if (!peer || p->index < peer->index)
				peer = p;
		}
		if (!peer) {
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
			 peer->index, get_unaligned_le32(r->hints + 0x38),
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
	r->primary_id = cpu_to_le32(dcp->index);
	r->peer_id = cpu_to_le32(peer->index);
	r->extra_pipes = extra;
	r->flags &= ~3;
	mutex_unlock(&dcp_peer_lock);
	return 0;
}
