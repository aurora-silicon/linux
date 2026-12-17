// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Dedicated DPTX port 0. Only process-context link operations take
 * peer_link_lock. AFK and IOMFB callbacks use dcp_peer_lock, never held
 * over a queue drain, transport call, or a wait for another transition.
 * Training may receive hints and IDs but cannot start a paired modeset.
 */
static void dcp_peer_retire_link(struct apple_dcp *dcp)
{
	guard(mutex)(&dcp_peer_lock);
	dcp->peer_link = DCP_PEER_RETIRING;
	dcp_peer_release_locked(dcp);
}

static int dcp_peer_retire_wait(struct apple_dcp *dcp, bool pulse)
{
	int ret;

	lockdep_assert_held(&dcp->peer_link_lock);
	scoped_guard(mutex, &dcp_peer_lock) {
		if (pulse && dcp->peer_link == DCP_PEER_ATTACHED)
			dcp->peer_link = DCP_PEER_HPD_LOW;
		else if (!pulse || dcp->peer_link != DCP_PEER_HPD_LOW)
			dcp->peer_link = DCP_PEER_RETIRING;
		dcp_peer_release_locked(dcp);
	}
	ret = dcp_peer_unplug_v27(dcp);
	if (ret < 0)
		return ret;
	if (dcp_peer_link_busy_v27(dcp))
		return -EBUSY;
	return 0;
}

/* A release is owed until its own reply, including after link training failed. */
static int dcp_peer_disconnect_locked(struct apple_dcp *dcp)
{
	struct dptx_port *port = &dcp->dptxport[0];
	int ret;

	lockdep_assert_held(&dcp->peer_link_lock);
	ret = dcp_peer_retire_wait(dcp, false);
	if (ret) {
		/* A fixed HDMI reconnect can reuse the same session. If the
		 * worker finishes the paired stop, the port still needs its
		 * own ReleaseDisplay before the next RequestDisplay.
		 */
		if (READ_ONCE(port->connected))
			port->release_owed = true;
		return ret;
	}
	if (dcp->peer_release_late) {
		enum afk_ticket_state state = READ_ONCE(dcp->peer_release.state);

		if (state == AFK_TICKET_SENT || state == AFK_TICKET_LATE)
			return -EBUSY;
		dcp->peer_release_late = false;
		if (state == AFK_TICKET_DONE)
			goto released;
	}
	if (READ_ONCE(port->connected) || port->release_owed) {
		port->release_owed = true;
		WRITE_ONCE(port->connected, false);
		if (!dptx_service_available(port))
			return -ENODEV;
		ret = dptxport_release_display_ticket(port->service, &dcp->peer_release);
		if (ret) {
			dcp->peer_release_late = ret == -ETIMEDOUT;
			return ret;
		}
	}
released:
	WRITE_ONCE(port->connected, false);
	port->release_owed = false;
	WRITE_ONCE(port->tile_hint, false);
	guard(mutex)(&dcp_peer_lock);
	dcp->peer_link = DCP_PEER_DOWN;
	return 0;
}

static int dcp_peer_training(struct apple_dcp *dcp, enum dcp_peer_link_state from)
{
	lockdep_assert_held(&dcp->peer_link_lock);
	guard(mutex)(&dcp_peer_lock);
	if (from == DCP_PEER_HPD_LOW &&
	    dcp->peer_attachment != READ_ONCE(dcp->typec_generation))
		return -ESTALE;
	if (dcp->peer_link != from || dcp->peer_reserved || dcp->peer_transition_active ||
	    dcp->crashed || dcp->peer_unbinding || dcp->peer_quarantined ||
	    !dptx_service_available(&dcp->dptxport[0]))
		return -EBUSY;
	dcp->peer_attachment = READ_ONCE(dcp->typec_generation);
	dcp->peer_generation++;
	dcp->peer_link = DCP_PEER_TRAINING;
	return 0;
}

static int dcp_peer_attached(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp->peer_link_lock);
	guard(mutex)(&dcp_peer_lock);
	if (dcp->peer_link != DCP_PEER_TRAINING || dcp->peer_unbinding ||
	    dcp->peer_attachment != READ_ONCE(dcp->typec_generation) ||
	    dcp->crashed || !dptx_service_available(&dcp->dptxport[0]))
		return -ENODEV;
	dcp->peer_link = DCP_PEER_ATTACHED;
	return 0;
}

/* A tunnel HPD pulse keeps the port requested, but starts a new sink lifetime. */
int dcp_peer_hpd_v27(struct apple_dcp *dcp, bool high, unsigned int timeout_ms)
{
	struct dptx_port *port = &dcp->dptxport[0];
	int ret;

	guard(mutex)(&dcp->peer_link_lock);
	if (!dptx_service_available(port) || !READ_ONCE(port->connected))
		return -ENODEV;
	if (high) {
		if (port->release_owed)
			return -EBUSY;
		scoped_guard(mutex, &dcp_peer_lock) {
			if (dcp->peer_link == DCP_PEER_ATTACHED)
				return 0;
		}
		ret = dcp_peer_training(dcp, DCP_PEER_HPD_LOW);
	} else {
		ret = dcp_peer_retire_wait(dcp, true);
	}
	if (!ret)
		ret = dptxport_send_hpd(port->service, high, timeout_ms);
	if (!ret && high)
		ret = dcp_peer_attached(dcp);
	if (ret) {
		/* The old request still owns the port. Reconnect must drain
		 * its release ticket before starting another generation.
		 */
		dcp_peer_retire_link(dcp);
		port->release_owed = true;
	}
	return ret;
}

static bool dcp_peer_ready(struct apple_dcp *dcp)
{
	struct drm_crtc *crtc;

	guard(mutex)(&dcp_peer_lock);
	if (!dcp->crtc || dcp->peer_unbinding)
		return false;
	drm_for_each_crtc(crtc, dcp->crtc->base.dev) {
		struct apple_dcp *p = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

		if (dcp_peer_matches_v27(dcp, p) && !p->peer_owner)
			return true;
	}
	return false;
}

/*
 * The bind worker may already have a routed cable. Wait at most one start
 * interval for the second IOMFB client, OPEN, caps and both PMP replies.
 * The primary remains usable alone if the peer never becomes available.
 */
static void dcp_peer_wait_ready(struct apple_dcp *dcp)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(3000);

	while (!dcp_peer_ready(dcp)) {
		if (time_after_eq(jiffies, deadline) || READ_ONCE(dcp->crashed) ||
		    READ_ONCE(dcp->peer_unbinding) || !dcp->dptxport[0].caps.total_rate) {
			dev_warn(dcp->dev, "dedicated peer unavailable, using one display engine\n");
			return;
		}
		msleep(20);
	}
}

/* A stale IRQ recovery can retire a link before it owns a display. */
static int dcp_peer_finish_release_locked(struct apple_dcp *dcp)
{
	struct dptx_port *port = &dcp->dptxport[0];
	bool retiring;

	lockdep_assert_held(&dcp->peer_link_lock);
	scoped_guard(mutex, &dcp_peer_lock)
		retiring = dcp->peer_link == DCP_PEER_RETIRING;

	if (retiring || port->release_owed ||
	    (READ_ONCE(port->connected) &&
	     dcp->peer_attachment != READ_ONCE(dcp->typec_generation)))
		return dcp_peer_disconnect_locked(dcp);

	return 0;
}

/* The gate protects publication, not the time spent waiting for link training. */
static int dcp_peer_connect_v27(struct apple_dcp *dcp,
				const struct dcp_fabric_session *session,
				bool cable, bool recovery)
{
	struct dptx_port *port = &dcp->dptxport[0];
	struct apple_epic_service *service;
	bool typec;
	int ret, err;

	guard(mutex)(&dcp->peer_link_lock);
	if (READ_ONCE(dcp->peer_quarantined) || READ_ONCE(dcp->crashed))
		return -EIO;
	if (!dcp->phy || !READ_ONCE(dcp->active) || !dcp->crtc ||
	    !dptx_service_available(port))
		return -EAGAIN;
	if (!dcp_connect_admitted(dcp, session, cable, recovery))
		return -ESTALE;
	ret = dcp_peer_finish_release_locked(dcp);
	if (ret)
		return ret;
	scoped_guard(mutex, &dcp_peer_lock) {
		if (dcp->peer_link == DCP_PEER_ATTACHED && READ_ONCE(port->connected))
			return 0;
		if (dcp->peer_link != DCP_PEER_DOWN)
			return -EBUSY;
	}
	dcp_peer_wait_ready(dcp);
	/* Drain callbacks of the previous request before admitting new IDs. */
	ret = iomfb_queue_settle(dcp, msecs_to_jiffies(500));
	if (ret)
		return ret;
	if (!dcp_connect_admitted(dcp, session, cable, recovery))
		return -ESTALE;
	service = port->service;
	typec = dcp_is_typec_output(dcp);
	ret = dcp_typec_phy_on(dcp);
	if (ret)
		return ret;
	reinit_completion(&port->linkcfg_completion);
	port->atcphy = dcp->phy;
	port->tunnel_drive_count = 0;
	port->link_rate = port->pending_link_rate = 0;
	WRITE_ONCE(port->tile_hint, false);
	dcp_dptx_gate_open(dcp);
	dcp_dptx_gate_arm(dcp, session);
	ret = dptxport_validate_connection(service, dcp->dptx_dfp_port,
					    dcp->dptx_phy, dcp->dptx_die);
	if (!ret)
		ret = dptxport_connect(service, dcp->dptx_dfp_port,
				       dcp->dptx_phy, dcp->dptx_die, typec);
	dcp_dptx_gate_close(dcp);
	if (ret)
		return ret;
	if (!dcp_connect_admitted(dcp, session, cable, recovery))
		return -ESTALE;
	ret = dcp_peer_training(dcp, DCP_PEER_DOWN);
	if (ret)
		return ret;
	dcp_dptx_gate_open(dcp);
	dcp_dptx_gate_arm(dcp, session);
	ret = dptxport_request_display(service);
	dcp_dptx_gate_close(dcp);
	/* Even a failed request may have reached the firmware. */
	port->release_owed = true;
	if (!ret && !dcp_connect_admitted(dcp, session, cable, recovery))
		ret = -ESTALE;
	if (!ret && !typec && dcp->hdmi_hpd) {
		int level = gpiod_get_value_cansleep(dcp->hdmi_hpd);

		if (level <= 0)
			ret = level ?: -ENOLINK;
	}
	if (!ret) {
		dcp_dptx_gate_open(dcp);
		dcp_dptx_gate_arm(dcp, session);
		ret = dptxport_send_hpd(service, true, dcp_uses_t6020_tunnel_flow(dcp) ?
				       8000 : MSEC_PER_SEC);
		dcp_dptx_gate_close(dcp);
	}
	if (ret)
		goto withdraw;
	WRITE_ONCE(port->connected, true);
	dcp_180hz_notify(dcp);
	if (!wait_for_completion_timeout(&port->linkcfg_completion,
					 dcp_uses_t6020_tunnel_flow(dcp) ?
					 DPTX_TUNNEL_CONNECT_TIMEOUT : DPTX_CONNECT_TIMEOUT)) {
		ret = -ETIMEDOUT;
		goto withdraw;
	}
	if (!dcp_connect_admitted(dcp, session, cable, recovery)) {
		ret = -ESTALE;
		goto withdraw;
	}
	if (dcp->connector_type == DRM_MODE_CONNECTOR_DisplayPort) {
		dcp_dptx_gate_open(dcp);
		dcp_dptx_gate_arm(dcp, session);
		ret = dptxport_send_hpd(service, true, MSEC_PER_SEC);
		dcp_dptx_gate_close(dcp);
		if (ret)
			goto withdraw;
	}
	scoped_guard(mutex, &dcp->hpd_mutex) {
		if (!dcp_connect_admitted_locked(dcp, session, cable, recovery)) {
			ret = -ESTALE;
			goto withdraw;
		}
		ret = dcp_peer_attached(dcp);
		if (ret)
			goto withdraw;
		port->release_owed = false;
		if (typec && !dcp_is_usb4_output(dcp) && dcp->typec_cable_connected) {
			guard(spinlock_irqsave)(&dcp->relink_lock);
			dcp_relink_link_up(&dcp->relink, dcp->typec_generation, jiffies);
		}
	}
	if (dcp->avep)
		av_service_connect(dcp);
	return 0;

withdraw:
	err = dcp_peer_disconnect_locked(dcp);
	if (err)
		dev_warn(dcp->dev, "failed connection (%d), display release still owed: %d\n",
			 ret, err);
	return ret;
}
