/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Paired modeset bring-up, opt-in only. Scanout is a separate step. */
/* The power-state step starts one asynchronous AP request per engine.
 * Submit both before waiting: either firmware may rendezvous with its peer.
 */
static int dcp_peer_probe_power(struct apple_dcp *dcp, struct apple_dcp *peer,
                                bool on)
{
	struct dcp_peer_video_wait *wait;
	struct dcp_method_entry method = { .name = "peer_power_test" };
	u8 power[16] = {}, response[8];
	char peer_tag[4];
	int ret;

	ret = iomfb_v27_tag(dcp->v27_methods, "A484", method.tag) ?:
	      iomfb_v27_tag(peer->v27_methods, "A484", peer_tag);
	if (ret)
		return ret;

	wait = kzalloc(sizeof(*wait), GFP_KERNEL);
	if (!wait)
		return -ENOMEM;
	kref_init(&wait->refs);
	init_completion(&wait->done);
	wait->size = sizeof(response);
	put_unaligned_le64(on, power);
	/* Admit the two halves as one operation. Once the primary is
	 * admitted its peer must follow, even if a callback withdraws it.
	 */
	if (on) {
		guard(mutex)(&dcp_peer_lock);
		if (!dcp_peer_current_locked(dcp, peer)) {
			ret = -ENODEV;
			goto put;
		}
	}
	ret = dcp_peer_video_push(dcp, false, &method, power, sizeof(power), wait);
	if (ret)
		goto put;
	ret = dcp_peer_video_call(peer, "A484", power, sizeof(power),
				  response, sizeof(response));
	if (!ret && get_unaligned_le32(response + 4))
		ret = -EIO;
	if (!wait_for_completion_timeout(&wait->done, msecs_to_jiffies(2000)))
		ret = dcp->hw.v27_peer_role == DCP_PEER_PRIMARY ? -ETIMEDOUT : (ret ?: -ETIMEDOUT);
	else if (!ret && get_unaligned_le32(wait->reply + 4))
		ret = -EIO;
put:
	kref_put(&wait->refs, dcp_peer_video_free);
	dev_info(dcp->dev, "peer power %u result=%d\n", on, ret);
	return ret;
}

static void dcp_peer_sync_retired_v27(struct apple_dcp *dcp,
				      struct apple_dcp *peer)
{
	u32 retired[IOMFB_DROPPED_MAX];
	unsigned int i, count;
	bool has_aborted;
	u32 aborted_id;

	scoped_guard(mutex, &dcp->iomfb.lock) {
		count = dcp->present_state_h17p.nr_retired;
		for (i = 0; i < count && i < IOMFB_DROPPED_MAX; i++)
			retired[i] = dcp->present_state_h17p.retired[i];
		has_aborted = dcp->present_state_h17p.has_last_aborted;
		aborted_id = dcp->present_state_h17p.last_aborted;
	}
	if (!count && !has_aborted)
		return;
	scoped_guard(mutex, &peer->iomfb.lock) {
		for (i = 0; i < count && i < IOMFB_DROPPED_MAX; i++)
			dcp_present_record_retired_h17p(&peer->present_state_h17p,
							retired[i]);
		if (has_aborted) {
			peer->present_state_h17p.has_last_aborted = true;
			peer->present_state_h17p.last_aborted = aborted_id;
		}
	}
}

static int dcp_peer_probe_quiesce(struct apple_dcp *dcp, struct apple_dcp *peer,
				  bool invalidate_mode)
{
	/* For the holds of the stop, which must not fail once the engines stopped */
	struct iomfb_scanout_h17p *spare __free(kfree) = kzalloc_obj(*spare);
	__le32 manage = 0;
	int ret;

	if (!spare)
		return -ENOMEM;

	/* Setting the digital-out mode: pair API power0, 100ms,
	 * then manage_elements(false), A362, on each engine before A365.
	 * Only discard AP state after both engines have acknowledged power0.
	 *
	 * On a paired stop (invalidate_mode == true), invalidate mode_state
	 * before clearing modeset_complete or peer_frames.active:
	 *  - if a power-off RPC fails mid-quiesce, unpausing presentation
	 *    will not let a later flip hit dcp_peer_scanout_v27() -> -EIO;
	 *  - once peer_frames.active clears, a concurrent iomfb_poweroff()
	 *    cannot observe !peer_frames.active with a still-valid mode and
	 *    issue a single-pipe clear swap on the stopped pipe.
	 */
	{
		guard(mutex)(&dcp_peer_lock);
		if (invalidate_mode)
			dcp_mode_invalidate(&dcp->mode_state);
		if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY)
			WRITE_ONCE(dcp->peer_stop_owed, true);
		dcp->peer_tiling.modeset_complete = peer->peer_tiling.modeset_complete = false;
	}
	ret = dcp_peer_probe_power(dcp, peer, false);
	if (ret)
		return ret;
	msleep(100);
	ret = dcp_peer_video_call(dcp, "A362", &manage, sizeof(manage), NULL, 0);
	if (ret)
		return ret;
	ret = dcp_peer_video_call(peer, "A362", &manage, sizeof(manage), NULL, 0);
	if (ret)
		return ret;
	/*
	 * Propagate any retired swap IDs to the peer before clearing
	 * peer_frames.active so a late peer completion cannot fall through to
	 * the single-pipe handler and mark the peer crashed.
	 */
	dcp_peer_sync_retired_v27(dcp, peer);
	{
		guard(mutex)(&dcp->iomfb.lock);
		guard(mutex)(&dcp_peer_lock);
		/*
		 * No proof that the peer stopped reading what it was sent: keep
		 * those framebuffers (iomfb_peer_stopped_h17p()).
		 */
		if (dcp->peer_frames.armed || dcp->iomfb.sent_peers)
			iomfb_peer_stopped_h17p(dcp, peer, &spare);
		/* Pair with smp_load_acquire() in dcp_peer_stop_v27() so mode_state.valid == false is visible first. */
		smp_wmb();
		if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY) {
			WRITE_ONCE(dcp->peer_stop_owed, false);
			dcp->peer_powered_down = true;
		}
		dcp->peer_frames = (struct dcp_peer_frames_v27){};
		dcp->peer_tiling.member = peer->peer_tiling.member = false;
		dcp->peer_tiling.vftg = peer->peer_tiling.vftg = false;
		dcp->peer_tiling.modeset_complete = peer->peer_tiling.modeset_complete = false;
		dcp->peer_tiling.phase = peer->peer_tiling.phase = 0;
		dcp->peer_tiling.modeset_state = peer->peer_tiling.modeset_state = 0;
		dcp->peer_tiling.ready = peer->peer_tiling.ready = false;
	}
	return 0;
}

static int dcp_peer_probe_prepare_vftg(struct apple_dcp *dcp, struct apple_dcp *peer,
				      const struct dcp_peer_insert_video_req_v27 *video)
{
	guard(mutex)(&dcp_peer_lock);
	if (dcp->peer_reserved != peer || peer->peer_owner != dcp || dcp->peer_release_pending ||
	    !dcp_peer_current_locked(dcp, peer))
		return -ENODEV;
	/* These are set BEFORE A366/A365, but membership is marked only after
	 * both merge-mode insertions have accepted the derived video data.
	 */
	dcp->peer_tiling.vftg = peer->peer_tiling.vftg = true;
	dcp->peer_tiling.modeset_complete = peer->peer_tiling.modeset_complete = false;
	dcp->peer_tiling.primary = true;
	peer->peer_tiling.primary = false;
	dcp->peer_tiling.width = peer->peer_tiling.width =
		get_unaligned_le32(video->video.timing + 8);
	dcp->peer_tiling.height = peer->peer_tiling.height =
		get_unaligned_le32(video->video.timing + 0x28);
	dcp->peer_tiling.x = dcp->peer_tiling.y = peer->peer_tiling.y = 0;
	peer->peer_tiling.x = dcp->peer_tiling.width;
	return 0;
}

static int dcp_peer_probe_copy_dsc(struct apple_dcp *primary, struct apple_dcp *peer)
{
	u8 caps_req[36] = {}, caps[32], bpp_req[4] = {}, bpp[8];
	u8 hints_req[12] = {}, hints[12];
	u32 required;
	int ret;

	ret = dcp_peer_video_call_stream(primary, true, "A369", NULL, 0, &required, 4);
	if (ret || !(required & 1))
		return ret;
	ret = dcp_peer_video_call_stream(primary, true, "A367", caps_req, 36, caps, 32);
	if (ret)
		return ret;
	memcpy(caps_req, caps, 32);
	ret = dcp_peer_video_call(peer, "A368", caps_req, 36, caps, 32);
	if (ret)
		return ret;
	ret = dcp_peer_video_call_stream(primary, true, "A370", bpp_req, 4, bpp, 8);
	if (ret || get_unaligned_le32(bpp + 2))
		return ret ?: -EIO;
	memcpy(bpp_req, bpp, 2);
	ret = dcp_peer_video_call(peer, "A371", bpp_req, 4, bpp, 8);
	if (ret || get_unaligned_le32(bpp + 2))
		return ret ?: -EIO;
	ret = dcp_peer_video_call_stream(primary, true, "A372", hints_req, 12, hints, 12);
	if (ret || get_unaligned_le32(hints + 8))
		return ret ?: -EIO;
	memcpy(hints_req, hints, 8);
	ret = dcp_peer_video_call(peer, "A373", hints_req, 12, hints, 12);
	if (ret || get_unaligned_le32(hints + 8))
		return ret ?: -EIO;
	dev_info(primary->dev, "peer DSC copied: bpp=%u hints=%*ph\n",
		 get_unaligned_le16(bpp), 8, hints);
	return 0;
}

static int dcp_peer_probe_modeset(struct apple_dcp *dcp, struct apple_dcp *peer,
				 const struct dcp_peer_insert_video_req_v27 *video,
				 bool firmware_requires_merge)
{
	struct dcp_peer_video_wait *wait;
	struct dcp_method_entry method = { .name = "peer_modeset_test" };
	__le32 mode[2] = {video->color_id, video->timing_id};
	u32 primary_id, peer_id, phase, status;
	unsigned long deadline;
	char peer_tag[4];
	int ret;

	ret = iomfb_v27_tag(dcp->v27_methods, "A413", method.tag) ?:
	      iomfb_v27_tag(peer->v27_methods, "A413", peer_tag);
	if (ret)
		return ret;

	{
		guard(mutex)(&dcp_peer_lock);
		if (dcp->peer_reserved != peer || peer->peer_owner != dcp ||
		    !dcp_peer_current_locked(dcp, peer) ||
		    !dcp->peer_tiling.display_id_valid || !peer->peer_tiling.display_id_valid)
			return -ENODEV;
		dcp->peer_tiling.member = peer->peer_tiling.member = true;
		/* The original A364 result is preserved even when the host
		 * allocation requires a pair for a lower-bandwidth timing.
		 */
		dcp->peer_tiling.mode_flag = peer->peer_tiling.mode_flag =
			!firmware_requires_merge;
	}
	ret = dcp_peer_probe_power(dcp, peer, true);
	if (ret)
		return ret;
	/* Wait 100ms after both API-power transitions, before swap IDs. */
	msleep(100);
	ret = dcp_peer_video_call(dcp, "A360", NULL, 0, &primary_id, 4);
	if (ret)
		return ret;
	ret = dcp_peer_video_call(peer, "A360", NULL, 0, &peer_id, 4);
	if (ret)
		return ret;
	if (primary_id != peer_id) {
		status = max(primary_id, peer_id);
		ret = dcp_peer_video_call(primary_id < peer_id ? dcp : peer,
					  "A361", &status, 4, NULL, 0);
		if (ret)
			return ret;
	}
	phase = 1;
	dcp_peer_tiling_state_v27(dcp, true, 1, 10, &phase);
	dcp_peer_tiling_state_v27(peer, true, 1, 10, &phase);
	wait = kzalloc(sizeof(*wait), GFP_KERNEL);
	if (!wait)
		return -ENOMEM;
	init_completion(&wait->done);
	kref_init(&wait->refs);
	wait->size = 4;
	/* A413 is another rendezvous. Revocation before admission cancels
	 * both calls. Afterwards drain the entire exchange, including DSC.
	 */
	scoped_guard(mutex, &dcp_peer_lock) {
		if (!dcp_peer_current_locked(dcp, peer)) {
			ret = -ENODEV;
			goto free_wait;
		}
	}
	ret = dcp_peer_video_push(dcp, false, &method, mode, sizeof(mode), wait);
	if (ret)
		goto free_wait;
	/* The primary negotiates the link, signals phase2, and then waits for
	 * its peer. Waiting for its final ACK first would deadlock the pair.
	 */
	deadline = jiffies + msecs_to_jiffies(8500);
	for (;;) {
		phase = 0;
		if (!dcp_peer_tiling_state_v27(dcp, false, 1, 10, &phase)) {
			ret = -ENODEV;
			goto put;
		}
		if (phase >= 2)
			break;
		if (completion_done(&wait->done) || time_after_eq(jiffies, deadline)) {
			ret = completion_done(&wait->done) ? -EIO : -ETIMEDOUT;
			dev_err(dcp->dev, "peer primary ended before phase2: phase=%u result=%#x\n",
				phase, get_unaligned_le32(wait->reply));
			goto put;
		}
		msleep(2);
	}
	dev_info(dcp->dev, "peer primary reached modeset phase%u\n", phase);
	ret = dcp_peer_probe_copy_dsc(dcp, peer);
	if (ret)
		goto put;
	ret = dcp_peer_video_call(peer, "A413", mode, sizeof(mode), &status, 4);
	if (!ret && status)
		ret = -EIO;
put:
	/*
	 * A peer failure can strand the primary at the rendezvous. Check
	 * before consuming its completion, so a negative ACK stays an I/O
	 * error and does not quarantine a responsive pair.
	 */
	if (ret) {
		if (dcp->hw.v27_peer_role == DCP_PEER_PRIMARY &&
		    !wait_for_completion_timeout(&wait->done, msecs_to_jiffies(2000)))
			ret = -ETIMEDOUT;
	} else if (!wait_for_completion_timeout(&wait->done, msecs_to_jiffies(8500))) {
		ret = -ETIMEDOUT;
	} else if (get_unaligned_le32(wait->reply)) {
		ret = -EIO;
	}
free_wait:
	kref_put(&wait->refs, dcp_peer_video_free);
	if (!ret) {
		guard(mutex)(&dcp_peer_lock);
		dcp->peer_tiling.modeset_complete = peer->peer_tiling.modeset_complete = true;
	}
	dev_info(dcp->dev, "peer paired modeset result=%d (scanout not submitted)\n", ret);
	return ret;
}
