/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Paired DRM scanout of a mode one firmware-27 pipe cannot drive alone. */

static bool dcp_peer_transport_idle(struct apple_dcp *dcp)
{
	return dcp->active && !dcp->crashed && !dcp->peer_unbinding &&
	       !dcp->ch_cmd.depth && !dcp->ch_cb.depth && !dcp->ch_async.depth &&
	       !dcp->ch_oobcmd.depth && !dcp->ch_oobcb.depth && !dcp->ch_oobasync.depth;
}

/* One of macOS's calls around a paired mode set, on the primary and then the peer. */
static int dcp_peer_both_v27(struct apple_dcp *dcp, struct apple_dcp *peer, const char *tag,
			     void *in, size_t in_size, void *out, size_t out_size, bool status)
{
	struct apple_dcp *engine[2] = { dcp, peer };
	u8 reply[0x7c];

	for (unsigned int i = 0; i < 2; i++) {
		int ret = dcp_peer_video_call(engine[i], tag, in, in_size,
					      out_size ? reply : NULL, out_size);

		if (!ret && status && get_unaligned_le32(reply))
			ret = -EIO;
		if (ret) {
			dev_err(dcp->dev, "paired %s on %s failed: %d\n", tag,
				dev_name(engine[i]->dev), ret);
			return ret;
		}
		if (out && out_size)
			memcpy(out, reply, out_size);
	}
	return 0;
}

/* set_parameter (A450) on both engines; value[0] in 16.16 where it is a rate or a factor. */
static int dcp_peer_param_v27(struct apple_dcp *dcp, struct apple_dcp *peer, u32 param,
			      u32 count, u32 value)
{
	struct dcp_set_parameter_dcp p = { .param = param, .value = { value }, .count = count };

	return dcp_peer_both_v27(dcp, peer, "A450", &p, sizeof(p), NULL, sizeof(u32), true);
}

/*
 * What macOS sends to both engines before a paired mode set (A411 2; adaptive
 * sync, parameter 15, its minimum rate or 0 for a fixed rate; parameter 0x1f)
 * and after it (A449; parameter 3 = 1.0; A453; parameter 6 = 2.0 for a PQ
 * colour mode, else 1.0).
 */
static int dcp_peer_prepare_v27(struct apple_dcp *dcp, struct apple_dcp *peer, u32 min_vrr)
{
	__le32 device = cpu_to_le32(2);

	return dcp_peer_both_v27(dcp, peer, "A411", &device, sizeof(device), NULL, 4, false) ?:
	       dcp_peer_param_v27(dcp, peer, 15, 3, min_vrr) ?:
	       dcp_peer_param_v27(dcp, peer, 0x1f, 2, 0);
}

static int dcp_peer_finish_v27(struct apple_dcp *dcp, struct apple_dcp *peer)
{
	u8 config[0x84] = {};
	__le32 zero = 0, tile[2] = {};
	int ret;

	put_unaligned_le32(1, config + 0x1c);
	put_unaligned_le32(1, config + 0x3c);
	ret = dcp_peer_both_v27(dcp, peer, "A449", config, sizeof(config), NULL, 0x7c, false) ?:
	      dcp_peer_param_v27(dcp, peer, 3, 1, 0x10000) ?:
	      dcp_peer_both_v27(dcp, peer, "A453", &zero, sizeof(zero), tile, sizeof(tile), false) ?:
	      dcp_peer_param_v27(dcp, peer, 6, 1, dcp->output_hdr ? 0x20000 : 0x10000);
	if (!ret)
		dev_info(dcp->dev, "paired engines report %ux%u each\n",
			 le32_to_cpu(tile[0]), le32_to_cpu(tile[1]));

	/* The automatic pool has always treated these calls as best effort. */
	return dcp->hw.v27_peer_role == DCP_PEER_PRIMARY ? ret : 0;
}

/*
 * Acquire both references before the first paired call. A timeout or
 * unbind can then retain both DMA domains without allocating on failure.
 */
static int dcp_peer_dma_begin_locked(struct apple_dcp *owner)
{
	struct apple_dcp *engine[2] = { owner, owner->peer_reserved };

	lockdep_assert_held(&dcp_peer_lock);
	if (owner->hw.v27_peer_role != DCP_PEER_PRIMARY)
		return 0;
	for (unsigned int i = 0; i < ARRAY_SIZE(engine); i++) {
		struct apple_dcp *dcp = engine[i];
		struct dcp_session_ref *ref;

		if (dcp->peer_session || READ_ONCE(dcp->retain_dma))
			continue;
		ref = dcp_retain_live_session_prepare(dcp);
		if (IS_ERR(ref)) {
			dcp_peer_dma_end_locked(owner, false);
			return PTR_ERR(ref);
		}
		dcp->peer_session = ref;
	}
	return 0;
}

/*
 * A missing reply leaves the two command streams in an unknown state.
 * Keep any scanout pinned and refuse further work on either endpoint.
 */
void dcp_peer_timeout_v27(struct apple_dcp *dcp)
{
	struct apple_dcp *owner;

	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY &&
	    dcp->hw.v27_peer_role != DCP_PEER_SECONDARY)
		return;

	guard(mutex)(&dcp_peer_lock);
	owner = dcp->peer_owner ?: dcp;
	dcp_peer_quarantine_locked(owner);
}

/*
 * While the platform limit leaves the display no pair, it is set one of the
 * modes one engine drives (dcp_peer_check_v27()), and no paired call runs for
 * it. A pair it ran is stopped first: both engines powered off, the peer left
 * off and this engine powered on again. -EOPNOTSUPP then has the caller set
 * the mode on this engine alone.
 */
static bool dcp_peer_limited_pair_locked(struct apple_dcp *dcp, bool *prepared)
{
	struct apple_dcp *peer = dcp->peer_reserved;

	lockdep_assert_held(&dcp_peer_lock);
	*prepared = false;
	if (!peer || (!dcp->peer_release_pending && !dcp_peer_limited_locked(dcp, NULL, NULL)))
		return false;
	*prepared = dcp->peer_tiling.vftg || peer->peer_tiling.vftg || dcp->peer_stop_owed;
	return true;
}

/* Both engines are off: a recalled peer goes to the display that waits. */
static void dcp_peer_stopped_v27(struct apple_dcp *dcp)
{
	bool returned;

	scoped_guard(mutex, &dcp_peer_lock)
		returned = dcp_peer_give_back_locked(dcp);
	if (returned)
		dcp_fabric_peer_returned(dcp);
}

static int dcp_peer_limited_stop_v27(struct apple_dcp *dcp, struct apple_dcp *peer)
{
	int ret = dcp_peer_probe_quiesce(dcp, peer, false);

	if (ret)
		return ret;
	dcp_peer_stopped_v27(dcp);
	return dcp_peer_restore_primary(dcp);
}

static void dcp_peer_transition_end(struct apple_dcp *dcp)
{
	bool returned = false;

	scoped_guard(mutex, &dcp_peer_lock) {
		WRITE_ONCE(dcp->peer_transition_seq,
			   dcp->peer_transition_seq + 1);
		if (!dcp->peer_tiling.vftg && !dcp->peer_frames.active && !dcp->peer_stop_owed)
			dcp_peer_dma_end_locked(dcp, dcp->crashed);
		smp_store_release(&dcp->peer_transition_active, false);
		if (dcp->peer_release_pending)
			dcp_peer_release_locked(dcp);
		/* Recalled meanwhile, and no pair came of it that would stop. */
		if (dcp->hw.v27_peer_role == DCP_PEER_SHARED && !dcp_peer_pair_live_locked(dcp))
			returned = dcp_peer_give_back_locked(dcp);
	}
	wake_up_all(&dcp_peer_stop_wq);
	if (returned)
		dcp_fabric_peer_returned(dcp);
}

static int dcp_peer_modeset_once_v27(struct apple_dcp *dcp, u32 timing, u32 color,
				     u32 min_vrr, u32 width, u32 clock_khz)
{
	struct apple_dcp *peer;
	bool dedicated = dcp->hw.v27_peer_role == DCP_PEER_PRIMARY;
	bool single = dedicated && !dcp_peer_needs_pair_v27(dcp, width, clock_khz);
	bool limited, prepared, vrr_only, restore = false;
	int ret = -EOPNOTSUPP;

	if (dcp->fw_compat != DCP_FIRMWARE_V_27_0)
		return ret;
	if (timing > U32_MAX - 10000 || color > U32_MAX - 10000)
		return -EINVAL;
	/*
	 * No paired call, nor wait for one, for a display without a peer or one
	 * the limit leaves no pair. The device lock below may be the probe's.
	 */
	scoped_guard(mutex, &dcp_peer_lock) {
		if (dedicated) {
			if (dcp->peer_link != DCP_PEER_ATTACHED || dcp->peer_quarantined ||
			    dcp->peer_attachment != READ_ONCE(dcp->typec_generation) ||
			    dcp->peer_unbinding || dcp->crashed)
				return -ENODEV;
			if (dcp->peer_transition_active)
				return -EBUSY;
			/* Low modes need neither a reservation nor an A411 on the peer. */
			if (single && !dcp->peer_tiling.vftg && !dcp->peer_stop_owed) {
				if (!dcp->peer_powered_down)
					return ret;
				restore = true;
			} else if (!single && (!dcp->peer_reserved ||
				   !dcp_peer_current_locked(dcp, dcp->peer_reserved))) {
				return -ENODEV;
			}
		}
		if (!restore && !dcp->peer_reserved)
			return ret;
		limited = dcp_peer_limited_pair_locked(dcp, &prepared);
		if (limited && !prepared && !restore)
			return ret;
		if (dcp->peer_transition_active)
			return -EBUSY;
		smp_store_release(&dcp->peer_transition_active, true);
	}
	if (!device_trylock(dcp->dev)) {
		ret = -EBUSY;
		goto clear_transition;
	}
	iomfb_pause_peer(dcp, true);
	ret = iomfb_queue_settle(dcp, msecs_to_jiffies(500));
	if (ret) {
		if (ret == -ETIMEDOUT)
			ret = -EBUSY;
		goto unpause;
	}
	if (restore) {
		ret = dcp_peer_restore_primary(dcp);
		if (ret == -ETIMEDOUT) {
			WRITE_ONCE(dcp->peer_quarantined, true);
			WRITE_ONCE(dcp->crashed, true);
		}
		goto unpause;
	}
	ret = -EOPNOTSUPP;
	{
		guard(mutex)(&dcp_peer_lock);
		peer = dcp->peer_reserved;
		if (!peer)
			goto unpause;
		/* The limit may have come or gone since the check above. */
		limited = dcp_peer_limited_pair_locked(dcp, &prepared);
		if (limited && !prepared)
			goto unpause;
		limited |= single;
		if (peer->peer_owner != dcp || peer->peer_waking ||
		    (!single && !dcp_peer_current_locked(dcp, peer)) ||
		    READ_ONCE(peer->ext_idle_state) != DCP_EXT_IDLE_ON ||
		    READ_ONCE(peer->sleep_v27_closed) ||
		    !dcp_peer_transport_idle(dcp) ||
		    !dcp_peer_transport_idle(peer) ||
		    (!limited && !dcp_peer_outputs_free(dcp, peer)) || !peer->crtc ||
		    !peer->crtc->base.state || peer->crtc->base.state->active ||
		    !device_trylock(peer->dev)) {
			ret = -EBUSY;
			goto unpause;
		}
		ret = dcp_peer_dma_begin_locked(dcp);
		if (ret)
			goto peer_unlock;
		vrr_only = !dcp->peer_stop_owed && dcp->peer_tiling.modeset_complete &&
			   peer->peer_tiling.modeset_complete &&
			   dcp_peer_vrr_only_v27(&dcp->peer_frames, timing, color,
						 min_vrr, dcp->output_hdr);
	}
	if (dedicated) {
		ret = iomfb_queue_settle(peer, msecs_to_jiffies(500));
		if (ret) {
			if (ret == -ETIMEDOUT)
				ret = -EBUSY;
			goto peer_unlock;
		}
	}
	if (limited) {
		ret = dcp_peer_limited_stop_v27(dcp, peer);
		goto peer_unlock;
	}
	/*
	 * Adaptive sync uses parameter 15 on both engines. Leave a running
	 * pair installed when its timing and color are still current. If
	 * either engine refuses the update, rebuild both with the new rate.
	 */
	if (vrr_only) {
		bool still_owned, updated = false;

		ret = dcp_peer_param_v27(dcp, peer, 15, 3, min_vrr);
		if (ret == -ETIMEDOUT && dcp->hw.v27_peer_role == DCP_PEER_PRIMARY)
			goto peer_unlock;
		scoped_guard(mutex, &dcp_peer_lock) {
			still_owned = dcp->peer_reserved == peer &&
				      peer->peer_owner == dcp;
			limited = still_owned &&
				  dcp_peer_limited_pair_locked(dcp, &prepared);
			if (!ret && !limited && still_owned &&
			    dcp->peer_tiling.modeset_complete &&
			    peer->peer_tiling.modeset_complete &&
			    dcp_peer_vrr_only_v27(&dcp->peer_frames, timing,
						  color, min_vrr,
						  dcp->output_hdr)) {
				dcp->peer_frames.min_vrr = min_vrr;
				dev_dbg(dcp->dev, "paired adaptive sync minimum %#x\n", min_vrr);
				updated = true;
			}
		}
		if (updated)
			goto peer_unlock;
		if (!still_owned) {
			ret = -EBUSY;
			goto peer_unlock;
		}
		if (limited) {
			if (dedicated) {
				ret = -ENODEV;
				goto peer_unlock;
			}
			ret = prepared ? dcp_peer_limited_stop_v27(dcp, peer)
				       : -EOPNOTSUPP;
			goto peer_unlock;
		}
	}
	ret = dcp_peer_prepare_v27(dcp, peer, min_vrr);
	if (ret) {
		/* AUTO preparation failure leaves its previous mode installed. */
		if (!dedicated)
			goto unlock_only;
		goto peer_unlock;
	}
	ret = dcp_peer_install_video_v27(dcp, peer, timing, color, 4);
	if (!ret && !dcp_peer_setup_allowed(dcp, peer))
		ret = -ENODEV;
	if (!ret)
		ret = dcp_peer_finish_v27(dcp, peer);
	if (!ret) {
		guard(mutex)(&dcp_peer_lock);

		if (!dcp_peer_current_locked(dcp, peer)) {
			ret = -ENODEV;
			goto peer_unlock;
		}
		dcp->peer_powered_down = false;
		dcp->peer_frames = (struct dcp_peer_frames_v27){
			.timing = timing,
			.color = color,
			.min_vrr = min_vrr,
			.output_hdr = dcp->output_hdr,
			.active = true,
		};
		dcp->peer_failures = 0;
		dcp->peer_lost_modes = 0;
		dcp->pair_retried = false;
		dcp->peer_dark = false;
		dev_info(dcp->dev, "paired DRM mode ready: timing=%u color=%u min_vrr=%#x\n",
			 timing, color, min_vrr);
	}
	/* No picture came up: a half-made pair would keep the lent engine. */
	if (ret && ret != -ETIMEDOUT && dcp->hw.v27_peer_role == DCP_PEER_SHARED &&
	    READ_ONCE(dcp->peer_tiling.vftg)) {
		int err = dcp_peer_probe_quiesce(dcp, peer, false);

		if (!err)
			err = dcp_peer_restore_primary(dcp);
		/* -EOPNOTSUPP: this engine is on again. The mode still failed. */
		if (err != -EOPNOTSUPP)
			ret = err;
	}
peer_unlock:
	/* Only a clean handback can fall through to single-pipe programming. */
	if (ret == -EOPNOTSUPP && dcp->hw.v27_peer_role == DCP_PEER_PRIMARY &&
	    (READ_ONCE(dcp->peer_tiling.vftg) || READ_ONCE(dcp->peer_stop_owed)))
		ret = -EIO;
	if (ret && ret != -EOPNOTSUPP)
		dcp_mode_invalidate(&dcp->mode_state);
	if (ret == -ETIMEDOUT)
		dcp_peer_timeout_v27(dcp);
unlock_only:
	device_unlock(peer->dev);
unpause:
	if (!READ_ONCE(dcp->peer_quarantined))
		iomfb_pause_peer(dcp, false);
	device_unlock(dcp->dev);
clear_transition:
	dcp_peer_transition_end(dcp);
	return ret;
}

int dcp_peer_modeset_v27(struct apple_dcp *dcp, u32 timing, u32 color, u32 min_vrr,
			 u32 width, u32 clock_khz)
{
	int ret = dcp_peer_modeset_once_v27(dcp, timing, color, min_vrr, width, clock_khz);

	bool pair = dcp_peer_needs_pair_v27(dcp, width, clock_khz);

	/* -EOPNOTSUPP: one engine is to drive it, which it can't at a pair's clock. */
	if (ret && (pair || ret != -EOPNOTSUPP))
		dcp_peer_mode_failed_v27(dcp, pair);
	return ret;
}

/* A timing faster or wider than one engine drives: it takes a pair. */
bool dcp_peer_needs_pair_v27(struct apple_dcp *dcp, u32 width, u32 clock_khz)
{
	u64 rate = READ_ONCE(dcp->dptxport[0].caps.total_rate);

	if (dcp->fw_compat != DCP_FIRMWARE_V_27_0)
		return false;
	/* A missing peer alias does not increase the primary's capacity. */
	if (!rate)
		return dcp->hw.v27_fallback_clock_khz &&
		       clock_khz > dcp->hw.v27_fallback_clock_khz;
	return (u64)clock_khz * 1000 > rate ||
	       (dcp->dptxport[0].caps.width && width > dcp->dptxport[0].caps.width);
}

/*
 * A connected primary has already received its display allocation. During
 * DPMS wake the link comes up after atomic check, so the final decision
 * still belongs to the firmware's A364 and iomfb_modeset().
 */
static bool dcp_peer_unavailable_v27(struct apple_dcp *dcp, u32 clock_khz)
{
	struct apple_dcp *peer = dcp->peer_reserved;

	lockdep_assert_held(&dcp_peer_lock);
	/* Not even a pair drives it. */
	if (dcp->hw.v27_peer_role == DCP_PEER_SHARED && dcp->dptxport[0].caps.total_rate &&
	    (u64)clock_khz * 1000 > 2ULL * dcp->dptxport[0].caps.total_rate)
		return true;
	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY)
		return dcp->hw.v27_peer_role == DCP_PEER_NONE &&
		       dcp->hw.v27_fallback_clock_khz;
	if (dcp->peer_link == DCP_PEER_RETIRING || dcp->peer_quarantined ||
	    (u64)clock_khz * 1000 > 2ULL * dcp->dptxport[0].caps.total_rate)
		return true;
	if (!peer)
		return READ_ONCE(dcp->dptxport[0].connected);
	return dcp->peer_release_pending || peer->peer_owner != dcp ||
	       dcp->peer_allocation != dcp->peer_generation ||
	       !dcp_peer_matches_v27(dcp, peer);
}

/*
 * Whether an engine pair may scan out @dcp's display at its next mode set:
 * the firmware decides that there (requires_merge, dcp_peer_install_video_v27()),
 * for some timings one engine could drive too, once its display hints have
 * reserved a peer (dcp_peer_hints_v27()).
 */
bool dcp_peer_may_pair_v27(struct apple_dcp *dcp)
{
	return dcp->fw_compat == DCP_FIRMWARE_V_27_0 &&
	       (dcp->hw.v27_peer_role == DCP_PEER_AUTO ||
		dcp->hw.v27_peer_role == DCP_PEER_SHARED ||
		dcp->hw.v27_peer_role == DCP_PEER_PRIMARY);
}

/*
 * Each engine's width while a pair scans out @dcp's display, at which its
 * presents are split (dcp_peer_split_swap_v27()), or 0 for one engine. Set
 * by a mode set of the display, before its planes are updated.
 */
u32 dcp_peer_split_width_v27(struct apple_dcp *dcp)
{
	if (!READ_ONCE(dcp->peer_frames.active))
		return 0;
	guard(mutex)(&dcp_peer_lock);
	return dcp->peer_frames.active ? dcp->peer_tiling.width : 0;
}

/* A timing only a pair drives, while the platform limit leaves no pair. */
bool dcp_peer_mode_limited_v27(struct apple_dcp *dcp, u32 width, u32 clock_khz)
{
	if (!dcp_peer_needs_pair_v27(dcp, width, clock_khz))
		return false;
	guard(mutex)(&dcp_peer_lock);
	return dcp_peer_unavailable_v27(dcp, clock_khz) ||
	       dcp_peer_limited_locked(dcp, NULL, NULL);
}

/*
 * At atomic check: refuse a paired timing the pair cannot take, so that the
 * commit fails instead of a mode set that leaves the CRTC without a timing.
 * The peer's CRTC is not taken into the commit; its current state is read.
 * A CRTC being enabled reserves its peer when the link comes up, in
 * dcp_poweron() after this check; iomfb_modeset() refuses the timing then
 * if no peer was reserved. While the platform limit leaves the display no
 * pair, a paired timing is refused whatever the peer's state.
 */
int dcp_peer_check_v27(struct apple_dcp *dcp, struct drm_atomic_commit *commit,
		       struct drm_crtc_state *crtc_state)
{
	const struct drm_display_mode *phys = dcp_crtc_phys_mode(crtc_state);
	u64 rate = dcp->dptxport[0].caps.total_rate;
	struct drm_crtc_state *peer_state;
	struct drm_crtc *peer_crtc;
	bool pair;

	if (crtc_state->enable && dcp->hw.v27_peer_role == DCP_PEER_SECONDARY)
		return -EINVAL;
	if (!crtc_state->active && dcp->hw.v27_fallback_clock_khz)
		return 0;
	if (!crtc_state->enable || !drm_atomic_crtc_needs_modeset(crtc_state) ||
	    dcp->fw_compat != DCP_FIRMWARE_V_27_0 ||
	    (!rate && !dcp->hw.v27_fallback_clock_khz))
		return 0;
	pair = dcp_peer_needs_pair_v27(dcp, phys->hdisplay, phys->clock);
	dev_info(dcp->dev, "mode %ux%u@%u: %u kHz against one engine's %llu Hz: %s\n",
		 phys->hdisplay, phys->vdisplay,
		 drm_mode_vrefresh(phys), phys->clock, rate,
		 pair ? "needs the pair" : "one engine");
	if (!pair)
		return 0;
	scoped_guard(mutex, &dcp_peer_lock) {
		struct apple_dcp *peer = dcp->peer_reserved;
		unsigned int displays, engines;

		/* Not even for a CRTC being enabled: the limit has no pair to give. */
		if (dcp_peer_limited_locked(dcp, &displays, &engines)) {
			dev_info_ratelimited(dcp->dev,
					     "mode %ux%u@%u refused: %u external displays on %u engines leave no pair\n",
					     phys->hdisplay,
					     phys->vdisplay,
					     drm_mode_vrefresh(phys),
					     displays, engines);
			return -EINVAL;
		}
		if (dcp_peer_unavailable_v27(dcp, phys->clock) ||
		    (peer && !dcp_peer_current_locked(dcp, peer)))
			return -EINVAL;
		if (!peer && crtc_state->active_changed)
			return 0;
		if (!peer || peer->peer_owner != dcp || !dcp_peer_outputs_free(dcp, peer) ||
		    !peer->crtc || dcp->crashed || peer->crashed)
			return -EINVAL;
		peer_crtc = &peer->crtc->base;
	}
	peer_state = drm_atomic_get_new_crtc_state(commit, peer_crtc);
	if (peer_state ? peer_state->active :
	    (peer_crtc->state && READ_ONCE(peer_crtc->state->active)))
		return -EINVAL;
	return 0;
}

/* A failed insertion or modeset can leave VFTG prepared before the first frame. */
static bool dcp_peer_stop_needed_v27(struct apple_dcp *dcp)
{
	return smp_load_acquire(&dcp->peer_frames.active) ||
	       (dcp->hw.v27_peer_role == DCP_PEER_SHARED && READ_ONCE(dcp->peer_tiling.vftg)) ||
	       (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY &&
		(READ_ONCE(dcp->peer_tiling.vftg) || READ_ONCE(dcp->peer_stop_owed)));
}

/* A failed stop must not let HPD low or a route change reuse the link. */
bool dcp_peer_link_busy_v27(struct apple_dcp *dcp)
{
	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY)
		return false;

	guard(mutex)(&dcp_peer_lock);
	return dcp->crashed || dcp->peer_quarantined || dcp->peer_transition_active ||
	       dcp_peer_stop_needed_v27(dcp);
}

static int dcp_peer_stop_v27_once(struct apple_dcp *dcp, bool *contended,
				  const unsigned long *deadline, bool withdrawn)
{
	struct apple_dcp *peer;
	int ret = 0;

	if (contended)
		*contended = false;
	scoped_guard(mutex, &dcp_peer_lock) {
		if (dcp->peer_quarantined)
			return -EIO;
		if (withdrawn && (!dcp->peer_release_pending || dcp->peer_unbinding))
			return 0;
		if (dcp->peer_transition_active) {
			if (contended)
				*contended = true;
			return -EBUSY;
		}
		if (!dcp_peer_stop_needed_v27(dcp))
			return 0;
		if (deadline && time_after_eq(jiffies, *deadline))
			return -EBUSY;
		/* A device lock timeout is still an outstanding paired stop. */
		if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY) {
			WRITE_ONCE(dcp->peer_stop_owed, true);
			dcp_mode_invalidate(&dcp->mode_state);
		}
		smp_store_release(&dcp->peer_transition_active, true);
	}
	if (!device_trylock(dcp->dev)) {
		ret = -EBUSY;
		goto clear_transition;
	}
	/* Re-check under device_lock: a racing unplug/power-off may have finished. */
	if (!dcp_peer_stop_needed_v27(dcp))
		goto unlock;
	/*
	 * Pause new presentations and wait for any in-flight paired swap to
	 * settle before dcp_peer_probe_quiesce() clears modeset_complete and
	 * powers both engines down. Otherwise iomfb_queue_work() can launch a
	 * queued swap mid-quiesce and mark the primary DCP crashed.
	 */
	iomfb_pause_peer(dcp, true);
	ret = iomfb_queue_settle(dcp, msecs_to_jiffies(500));
	if (ret == -ETIMEDOUT && iomfb_retire_stalled_present_h17p(dcp))
		ret = iomfb_queue_settle(dcp, msecs_to_jiffies(100));
	if (ret) {
		if (ret == -ETIMEDOUT)
			ret = -EBUSY;
		goto unpause;
	}
	{
		guard(mutex)(&dcp_peer_lock);
		if (!dcp_peer_stop_needed_v27(dcp)) {
			ret = 0;
			goto unpause;
		}
		peer = dcp->peer_reserved;
		if (!peer || peer->peer_owner != dcp || !dcp_peer_transport_idle(dcp) ||
		    !dcp_peer_transport_idle(peer) || !device_trylock(peer->dev)) {
			ret = -EBUSY;
			goto unpause;
		}
	}
	if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY) {
		ret = iomfb_queue_settle(peer, msecs_to_jiffies(500));
		if (ret == -ETIMEDOUT)
			ret = -EBUSY;
	}
	if (!ret)
		ret = dcp_peer_probe_quiesce(dcp, peer, true);
	if (!ret)
		dcp_peer_stopped_v27(dcp);
	if (ret == -ETIMEDOUT)
		dcp_peer_timeout_v27(dcp);
	device_unlock(peer->dev);
	if (!ret)
		ret = 1;
unpause:
	if (!READ_ONCE(dcp->peer_quarantined))
		iomfb_pause_peer(dcp, false);
unlock:
	device_unlock(dcp->dev);
clear_transition:
	dcp_peer_transition_end(dcp);
	return ret;
}

/* Return 1 after a paired stop, 0 for a normal CRTC, or an error. */
int dcp_peer_stop_v27(struct apple_dcp *dcp)
{
	return dcp_peer_stop_v27_once(dcp, NULL, NULL, false);
}

/*
 * Stop an active pair, waiting on dcp_peer_stop_wq for any in-flight paired
 * stop or modeset (bounded by timeout_ms) and bounding retry admission so no
 * new attempt starts at or after the deadline (an already-admitted attempt runs
 * to completion).
 */
static int dcp_peer_drain_v27(struct apple_dcp *dcp, unsigned int timeout_ms, bool withdrawn)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);
	bool contended;
	int ret;

	if (dcp->fw_compat != DCP_FIRMWARE_V_27_0)
		return 0;
	for (;;) {
		u32 seq = READ_ONCE(dcp->peer_transition_seq);
		unsigned long now, remaining;

		ret = dcp_peer_stop_v27_once(dcp, &contended, &deadline, withdrawn);
		if (ret != -EBUSY)
			return ret;
		now = jiffies;
		if (time_after_eq(now, deadline))
			return -EBUSY;
		remaining = deadline - now;
		if (contended) {
			wait_event_timeout(dcp_peer_stop_wq,
					   !smp_load_acquire(&dcp->peer_transition_active) &&
					   (READ_ONCE(dcp->peer_transition_seq) != seq ||
					    !dcp_peer_stop_needed_v27(dcp)),
					   remaining);
		} else {
			wait_event_timeout(dcp_peer_stop_wq,
					   !smp_load_acquire(&dcp->peer_transition_active) &&
					   !dcp_peer_stop_needed_v27(dcp),
					   min_t(unsigned long, remaining,
						 max_t(unsigned long, 1,
						       msecs_to_jiffies(5))));
		}
	}
}

int dcp_peer_stop_wait_v27(struct apple_dcp *dcp, unsigned int timeout_ms)
{
	return dcp_peer_drain_v27(dcp, timeout_ms, false);
}

/*
 * A failed DPMS stop can leave a live pair even before the first power
 * command (device lock contention). Drain it, then claim the transition
 * under the same lock as modeset and stop. Never hold the lock over an RPC.
 */
static int dcp_peer_poweron_v27(struct apple_dcp *dcp)
{
	int ret;

	ret = dcp_peer_stop_wait_v27(dcp, 1000);
	if (ret < 0)
		return ret;
	scoped_guard(mutex, &dcp_peer_lock) {
		if (dcp->peer_transition_active || dcp_peer_stop_needed_v27(dcp))
			return -EBUSY;
		if (dcp->peer_unbinding || dcp->crashed || dcp->peer_quarantined ||
		    dcp->peer_link != DCP_PEER_ATTACHED ||
		    dcp->peer_attachment != READ_ONCE(dcp->typec_generation))
			return -ENODEV;
		smp_store_release(&dcp->peer_transition_active, true);
	}
	iomfb_poweron_v27(dcp);
	scoped_guard(mutex, &dcp_peer_lock)
		dcp->peer_powered_down = false;
	dcp_peer_transition_end(dcp);
	return 0;
}

/* AFK and D575 callers must return before firmware can finish a paired stop. */
static void dcp_peer_withdraw_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work), struct apple_dcp,
					     peer_withdraw_work);
	struct apple_connector *connector;
	int ret = dcp_peer_drain_v27(dcp, 1000, true);

	guard(mutex)(&dcp_peer_lock);
	if (dcp->peer_unbinding || dcp->crashed)
		return;
	if (ret == -EBUSY && dcp->peer_release_pending) {
		mod_delayed_work(system_dfl_wq, &dcp->peer_withdraw_work, msecs_to_jiffies(100));
		return;
	}
	if (ret < 0)
		dev_err(dcp->dev, "withdrawn pair stop failed: %d\n", ret);
	connector = READ_ONCE(dcp->connector);
	if (connector && ret && dcp->peer_link == DCP_PEER_ATTACHED)
		dcp_queue_hotplug(connector);
}

/*
 * The display of a running pair goes: its cable or tunnel, or its release
 * at a sleep's entry. The primary's firmware keeps a merged pipe lit across
 * the HPD low and answers that call only once the AP has powered the pair
 * down; with user space frozen nothing else does that within the call's
 * second, and the HPD low times out (-110), the route stays owned and the
 * sleep is refused. Stop the pair first, as macOS tears its dual pipe down
 * (power 0 on both engines, A362(0) on the main, then the peer) before the
 * DPTX release it sends to the main DCP only. A swap in flight, or a power-off
 * of the CRTC holding the device lock (~220 ms for A484(0) + 100 ms + A362(0)),
 * is waited out before giving up.
 * Returns 1 after a stop, 0 if no pair runs, or an error.
 */
static int dcp_peer_unplug_v27(struct apple_dcp *dcp)
{
	return dcp_peer_stop_wait_v27(dcp, 1000);
}

/*
 * T604x stops its engines one by one for a deep sleep, before the DRM suspend
 * that would stop a pair. Neither engine of a running pair can go alone.
 */
int dcp_peer_sleep_stop_v27(struct apple_dcp *dcp)
{
	int ret;

	if (dcp->hw.v27_peer_role != DCP_PEER_SHARED)
		return 0;
	/* A lent engine stops with the one that leads. */
	scoped_guard(mutex, &dcp_peer_lock)
		if (dcp->peer_owner)
			return 0;
	ret = dcp_peer_unplug_v27(dcp);
	if (ret < 0) {
		dev_err(dcp->dev, "pair not stopped, the sleep is refused: %d\n", ret);
		/* Stopped half-way, it shows nothing. */
		dcp->peer_slept = !READ_ONCE(dcp->mode_state.valid);
		return ret;
	}
	if (ret)
		dcp->peer_slept = true;
	return 0;
}

/*
 * @down: the engines are stopped. The firmware asks for a peer anew after the
 * wake, so that a lent engine that does not come back can't hold the display.
 * Otherwise the sleep failed: have the display lit again.
 */
void dcp_peer_sleep_end_v27(struct apple_dcp *dcp, bool down)
{
	struct apple_connector *con;
	bool slept = dcp->peer_slept;

	if (dcp->hw.v27_peer_role != DCP_PEER_SHARED)
		return;
	dcp->peer_slept = false;
	if (down) {
		guard(mutex)(&dcp_peer_lock);
		dcp_peer_release_locked(dcp);
		dcp->peer_granted = false;
		return;
	}
	con = READ_ONCE(dcp->connector);
	if (slept && con) {
		dcp_mode_invalidate(&dcp->mode_state);
		dcp_queue_hotplug(con);
	}
}

/* The reservation stays pinned for Start replies and the two completions. */
bool dcp_peer_present_allowed_v27(struct apple_dcp *dcp)
{
	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY)
		return true;
	guard(mutex)(&dcp_peer_lock);
	return dcp->peer_link == DCP_PEER_ATTACHED && dcp_peer_allocating_locked(dcp) &&
	       !dcp->peer_powered_down && !dcp->peer_stop_owed;
}

struct apple_dcp *dcp_peer_scanout_v27(struct apple_dcp *dcp)
{
	struct apple_dcp *peer;

	if (!dcp_peer_stop_needed_v27(dcp))
		return NULL;
	/* A half-made pair of these shows nothing: the stop clears it up. */
	if (dcp->hw.v27_peer_role == DCP_PEER_SHARED && !smp_load_acquire(&dcp->peer_frames.active))
		return NULL;
	guard(mutex)(&dcp_peer_lock);
	if (!dcp->peer_frames.active)
		return dcp_peer_stop_needed_v27(dcp) ? ERR_PTR(-EIO) : NULL;
	peer = dcp->peer_reserved;
	if (!peer || peer->peer_owner != dcp || dcp->peer_frames.failed ||
	    !dcp->peer_tiling.modeset_complete || !peer->peer_tiling.modeset_complete ||
	    dcp->crashed || peer->crashed || dcp->peer_unbinding || peer->peer_unbinding)
		return ERR_PTR(-EIO);
	return peer;
}

/* D597 can arrive while the matching Start on the peer is still pending. */
void dcp_peer_swap_begin_v27(struct apple_dcp *dcp, u32 id)
{
	struct dcp_peer_frames_v27 *frame = &dcp->peer_frames;

	guard(mutex)(&dcp_peer_lock);
	frame->submitted = id;
	frame->armed = true;
	frame->publishing = false;
	frame->acked = 0;
	frame->terminal = 0;
	frame->displayed = 0;
	frame->aborted = false;
}

bool dcp_peer_swap_publish_v27(struct apple_dcp *dcp, u32 id)
{
	guard(mutex)(&dcp_peer_lock);
	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY) {
		dcp_peer_frame_submit_v27(&dcp->peer_frames, id);
		return true;
	}
	if (dcp->peer_frames.failed || dcp->peer_frames.aborted) {
		dcp->peer_frames.armed = false;
		return false;
	}
	dcp->peer_frames.publishing = true;
	return true;
}

bool dcp_peer_swap_aborted_v27(struct apple_dcp *dcp, u32 id)
{
	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY)
		return false;
	guard(mutex)(&dcp_peer_lock);
	return dcp->peer_frames.active && dcp->peer_frames.submitted == id &&
	       dcp->peer_frames.aborted;
}

/* The callback queue copies the reply under its spinlock. Never acquire
 * the primary IOMFB mutex on the secondary receive thread. Resolve the
 * owner while forget is excluded, even for a late Start or Submit reply.
 */
static void dcp_peer_reply_locked(struct apple_dcp *owner, dcp_callback_t callback,
				  const void *data, size_t size, void *cookie)
{
	lockdep_assert_held(&dcp_peer_lock);
	if (iomfb_queue_callback(owner, callback, data, size, cookie)) {
		dcp_peer_quarantine_locked(owner);
		schedule_work(&owner->vblank_wq);
	}
}

void dcp_peer_start_reply_v27(struct apple_dcp *peer, dcp_callback_t callback,
			      const void *data, size_t size)
{
	guard(mutex)(&dcp_peer_lock);
	if (peer->peer_owner && !peer->peer_owner->peer_frames.failed)
		dcp_peer_reply_locked(peer->peer_owner, callback, data, size, peer);
}

/*
 * A Submit reply and a terminal callback can cross on either stream.
 * Only the second positive reply enables watchdog retirement. Queue that
 * acceptance before (or together with) the single combined result. A D597
 * revokes further presents immediately: the other half may be scanning out
 * the new buffer, so the pair has to stop even if both terminals arrive.
 */
bool dcp_peer_swap_event_v27(struct apple_dcp *dcp, u32 id, enum dcp_peer_event_v27 event,
			     bool shown, dcp_callback_t report)
{
	struct dcp_peer_result_v27 result = { .id = id };
	struct dcp_peer_frames_v27 *frame;
	struct apple_dcp *owner;
	const u8 both = BIT(0) | BIT(1);
	u8 bit;

	if (dcp->hw.v27_peer_role != DCP_PEER_PRIMARY &&
	    dcp->hw.v27_peer_role != DCP_PEER_SECONDARY)
		return false;

	guard(mutex)(&dcp_peer_lock);
	owner = dcp->peer_owner ?: dcp;
	frame = &owner->peer_frames;
	if (!frame->active)
		return dcp->hw.v27_peer_role == DCP_PEER_SECONDARY;
	if (frame->failed || !frame->armed || frame->submitted != id ||
	    (!frame->publishing && event != DCP_PEER_ABORT))
		return true;

	bit = BIT(dcp != owner);
	if (event == DCP_PEER_REJECT) {
		dcp_peer_quarantine_locked(owner);
		schedule_work(&owner->vblank_wq);
		return true;
	}
	if (event == DCP_PEER_ACCEPT) {
		if (frame->acked & bit)
			return true;
		frame->acked |= bit;
		result.accepted = frame->acked == both;
	} else {
		if (frame->terminal & bit)
			return true;
		frame->terminal |= bit;
		frame->terminal_time = ktime_get();
		if (event == DCP_PEER_ABORT) {
			frame->aborted = true;
			dcp_peer_release_locked(owner);
		} else if (shown) {
			frame->displayed |= bit;
		}
	}
	if (frame->acked != both)
		return true;
	if (frame->terminal == both) {
		result.finished = true;
		result.time = frame->terminal_time;
		result.aborted = frame->aborted;
		result.shown = frame->displayed == both;
		frame->armed = false;
	}
	if (result.accepted || result.finished)
		dcp_peer_reply_locked(owner, report, &result, sizeof(result), NULL);
	return true;
}

void dcp_peer_swap_failed_v27(struct apple_dcp *dcp)
{
	guard(mutex)(&dcp_peer_lock);
	dcp_peer_quarantine_locked(dcp);
	dcp->peer_frames.failed = true;
	dcp_mode_invalidate(&dcp->mode_state);
}

void dcp_peer_record_retired_v27(struct apple_dcp *dcp, u32 swap_id)
{
	struct apple_dcp *peer;

	guard(rwsem_read)(&dcp_peer_retire_rwsem);
	scoped_guard(mutex, &dcp_peer_lock) {
		peer = dcp->peer_reserved;
		if (!peer || peer->peer_owner != dcp || peer->peer_unbinding)
			return;
	}
	/*
	 * Preserve iomfb.lock -> dcp_peer_lock order while revalidating the
	 * reservation before mutating peer->present_state_h17p.
	 */
	scoped_guard(mutex, &peer->iomfb.lock) {
		guard(mutex)(&dcp_peer_lock);
		if (dcp->peer_reserved != peer || peer->peer_owner != dcp ||
		    peer->peer_unbinding || peer->iomfb.stopped)
			return;
		dcp_present_record_retired_h17p(&peer->present_state_h17p,
						swap_id);
	}
}

bool dcp_peer_swap_complete_v27(struct apple_dcp *dcp, u32 id, ktime_t now, bool shown,
		void (*report)(struct apple_dcp *, u32, ktime_t, bool))
{
	struct apple_dcp *owner;
	u32 watermark;
	bool both_shown;

	/* Independent CRTCs must not serialize through the pair's mutex. */
	if (!READ_ONCE(dcp->peer_frames.active) && !READ_ONCE(dcp->peer_owner))
		return false;
	guard(mutex)(&dcp_peer_lock);
	owner = dcp->peer_owner ?: dcp;
	if (!owner->peer_frames.active)
		return false;
	if (dcp_peer_frame_complete_v27(&owner->peer_frames, dcp != owner, id, shown,
					&watermark, &both_shown))
		/* Queue the combined watermark to the primary IOMFB owner. */
		report(owner, watermark, now, both_shown);
	return true;
}

int dcp_peer_color_v27(struct apple_dcp *dcp, struct iomfb_set_matrix_req *matrix)
{
	struct apple_dcp *peer = dcp_peer_scanout_v27(dcp);
	u32 status, identity = 0x10000;
	int ret;

	if (!peer)
		return 0;
	if (IS_ERR(peer))
		return PTR_ERR(peer);
	ret = dcp_peer_video_call(peer, "A423", matrix, sizeof(*matrix), &status, 4);
	if (ret || status)
		return ret ?: -EIO;
	ret = dcp_peer_video_call(peer, "A428", &identity, sizeof(identity), &status, 4);
	return ret ?: (status ? -EIO : 0);
}
