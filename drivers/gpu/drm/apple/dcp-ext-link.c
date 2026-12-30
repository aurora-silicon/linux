// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2021 Alyssa Rosenzweig */
/*
 * The link of an external display: started with its CRTC, stopped for a mode
 * set, a sleep or an unplug, and set up again a bounded number of times after
 * a failure. The DPTX port itself is connected and released in dcp.c.
 */

#include <kunit/static_stub.h>
#include <kunit/visibility.h>
#include <linux/atomic.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/jiffies.h>
#include <linux/lockdep.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/workqueue.h>

#include <drm/drm_modeset_lock.h>

#include "afk.h"
#include "av.h"
#include "connector.h"
#include "dcp.h"
#include "dcp-fabric.h"
#include "dcp-internal.h"
#include "dptx-service.h"
#include "iomfb_internal.h"
#include "parser.h"

/* A sink is attached: a Type-C route is claimed, or HDMI HPD is high. */
bool dcp_external_has_sink(struct apple_dcp *dcp)
{
	return READ_ONCE(dcp->active_typec_route) ||
	       (dcp->hdmi_hpd && gpiod_get_value_cansleep(dcp->hdmi_hpd) > 0);
}

/*
 * The firmware reports that the DisplayPort sink stopped answering, or that
 * the link did not start.  On the external H17P display, the mode set
 * before, or being set, has no link any more: drop it, also across a mode
 * set in flight, and have the hotplug worker set the mode of the CRTC again
 * or report the display lost (dcp_external_relink()).  A mode set still in
 * flight reports this itself when it finishes, and before any mode was set
 * there is nothing to recover.
 */
void dcp_external_link_fault(struct apple_dcp *dcp)
{
	dcp_180hz_invalidate(dcp);
	if (dcp_is_retained_external(dcp) && dcp_mode_invalidate(&dcp->mode_state))
		dcp_handle_hotplug_actions(dcp, DCP_HOTPLUG_NOTIFY);
}

VISIBLE_IF_KUNIT void dcp_external_report_disconnected(struct apple_dcp *dcp)
{
	unsigned int action;

	guard(mutex)(&dcp->iomfb.lock);
	/* A paused callback from the old sink must not be replayed on wake. */
	dcp->external_hotplug_pending = false;
	action = dcp_mode_hotplug(&dcp->mode_state, false,
				  dcp->connector ? &dcp->connector->connected : NULL);
	dcp_peer_display_left_v27(dcp);
	if (dcp->connector) {
		WRITE_ONCE(dcp->connector->edid_invalidation_pending, true);
		action |= DCP_HOTPLUG_NOTIFY;
	}
	/* The existing worker delivers DRM notifications outside our locks. */
	dcp_handle_hotplug_actions(dcp, action);
	dcp_fabric_pmp_idle(dcp);
}

void dcp_external_publish_generation(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp->external_lock);
	guard(mutex)(&dcp->iomfb.lock);
	dcp->external_rx_generation = dcp->external_generation;
}

/* external_lock is never taken by the serialized IOMFB receive callbacks. */
int dcp_external_link_locked(struct apple_dcp *dcp)
{
	bool retryable;
	int ret;

	lockdep_assert_held(&dcp->external_lock);
	if (!dcp->external_prepared ||
	    (dcp_is_ext26(dcp) && (!READ_ONCE(dcp->ext26_services_open) ||
				 !dptx_native_controllers_ready(dcp))))
		return -EAGAIN;
	if (dcp->external_error)
		return dcp->external_error;
	if (!dcp->external_cable)
		return -ENODEV;
	ret = dcp_dptx_connect_raw(dcp, 0, &retryable, NULL, false, false, false, NULL);
	if (ret && !retryable)
		dcp->external_error = ret;
	return ret;
}

int dcp_external_start_locked(struct apple_dcp *dcp)
{
	int ret;

	lockdep_assert_held(&dcp->external_lock);
	/*
	 * Once its DPTX link was withdrawn, the external DCP announces its AV
	 * interfaces again under fresh interface numbers when the link comes
	 * back, without closing the old ones. A new generation lets each
	 * replace the one it supersedes (afk_compact_slot()) instead of piling
	 * up until the endpoint has no slot left for the audio interface.
	 */
	if (!dcp->external_running)
		WRITE_ONCE(dcp->afk_power_gen, dcp->afk_power_gen + 1);
	ret = dcp_external_link_locked(dcp);
	if (ret)
		return ret;
	/* Gentle DPMS kept the link running but paused presentation. */
	if (dcp_is_ext26(dcp)) {
		dcp->external_running = true;
		dcp->external_stopped = false;
		WRITE_ONCE(dcp->typec_crtc_off, false);
		iomfb_pause_presentation(dcp, false);
		return 0;
	}
	if (dcp->external_running)
		return 0;
	/* A deferred stop sent nothing: the pipe is still powered. */
	if (dcp->external_stop_deferred) {
		dcp->external_stop_deferred = false;
		dcp->external_stop_retries = 0;
		dcp->external_running = true;
		iomfb_pause_presentation(dcp, false);
		return 0;
	}
	iomfb_pause_presentation(dcp, true);
	/* Even a timed-out first activation can have changed firmware state. */
	dcp->external_power_attempted = true;
	ret = iomfb_external_power_h17p(dcp, true);
	if (ret) {
		dcp->external_error = ret;
		return ret;
	}
	dcp->external_running = true;
	dcp->external_stopped = false;
	WRITE_ONCE(dcp->pipe_enabled_h17p, true);
	WRITE_ONCE(dcp->typec_crtc_off, false);
	iomfb_pause_presentation(dcp, false);
	return 0;
}

/*
 * A native external processor is running, or has announced a DPTX port:
 * connect the display that is already waiting for it.
 */
void dcp_external_ready(struct apple_dcp *dcp)
{
	if (READ_ONCE(dcp->typec_cable_connected)) {
		guard(mutex)(&dcp->hpd_mutex);
		dcp_queue_typec_reconnect_locked(dcp, 0);
	} else if (dcp->hdmi_hpd && dcp->active &&
		   gpiod_get_value_cansleep(dcp->hdmi_hpd)) {
		int ret = dcp_dptx_connect(dcp, 0);

		if (ret && ret != -EAGAIN && ret != -ESTALE && ret != -ESHUTDOWN)
			dcp_external_retry(dcp, "HDMI display link not set up", ret, 1000);
	}
}

#define DCP_EXTERNAL_RETRIES	3

/*
 * Bounded recovery for a native external pipe: re-apply the display mode,
 * or redo the display link, up to DCP_EXTERNAL_RETRIES times per attached
 * display, @base_ms, then twice and four times as long apart. A stopped
 * firmware session cannot be recovered, and is not retried.
 */
void dcp_external_retry(struct apple_dcp *dcp, const char *why, int error,
			unsigned int base_ms)
{
	unsigned int n, delay;

	if (!dcp->external_native)
		return;
	if (iomfb_v14_7_external_failed(dcp)) {
		dev_err(dcp->dev, "%s (%d): the external display processor stopped; no retry until reboot\n",
			why, error);
		return;
	}
	if (delayed_work_pending(&dcp->external_retry_wq)) {
		dev_info(dcp->dev, "%s (%d): a retry is already queued\n", why, error);
		return;
	}
	n = atomic_inc_return(&dcp->external_retries);
	if (n > DCP_EXTERNAL_RETRIES) {
		atomic_set(&dcp->external_retries, DCP_EXTERNAL_RETRIES);
		dev_warn(dcp->dev, "%s (%d): no retry left after %u; replug the display\n",
			 why, error, DCP_EXTERNAL_RETRIES);
		return;
	}
	delay = base_ms << (n - 1);
	dev_info(dcp->dev, "%s (%d): retry %u of %u in %u ms\n", why, error, n,
		 DCP_EXTERNAL_RETRIES, delay);
	/* An attach or detach after this makes it stale; see the work. */
	WRITE_ONCE(dcp->external_retry_generation, READ_ONCE(dcp->typec_generation));
	mod_delayed_work(system_freezable_wq, &dcp->external_retry_wq, msecs_to_jiffies(delay));
}

/* The active CRTC's mode is the one the firmware runs and shows swaps in. */
static bool dcp_external_crtc_showing(struct apple_dcp *dcp)
{
	struct drm_crtc *crtc = dcp->crtc ? &dcp->crtc->base : NULL;
	bool showing = false;

	if (!crtc)
		return false;
	drm_modeset_lock(&crtc->mutex, NULL);
	if (crtc->state && crtc->state->active)
		showing = iomfb_v14_7_external_showing(dcp, &crtc->state->mode);
	drm_modeset_unlock(&crtc->mutex);
	return showing;
}

void dcp_external_retry_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work), struct apple_dcp,
					     external_retry_wq);
	struct apple_connector *connector = READ_ONCE(dcp->connector);
	u64 generation = READ_ONCE(dcp->external_retry_generation);
	bool released;

	if (READ_ONCE(dcp->typec_generation) != generation) {
		dev_info(dcp->dev, "display retry: the display was attached or detached since; dropped\n");
		return;
	}
	/* Kept connected through a withdrawal, and not described again. */
	released = iomfb_v14_7_external_release(dcp);
	if (iomfb_v14_7_external_failed(dcp)) {
		dev_err(dcp->dev, "display retry: the external display processor stopped; no retry until reboot\n");
		return;
	}
	/* Described again: re-apply the mode if it is not set. */
	if (!released && connector && READ_ONCE(connector->connected)) {
		if (READ_ONCE(dcp->mode_state.valid)) {
			dev_info(dcp->dev, "display retry: the display is back and set\n");
			return;
		}
		if (dcp_external_crtc_showing(dcp)) {
			dev_info(dcp->dev, "display retry: the display is back in its mode and showing\n");
			dcp_mode_set_valid(&dcp->mode_state, true);
			return;
		}
		dev_info(dcp->dev, "display retry: setting the display mode again\n");
		dcp_mode_invalidate(&dcp->mode_state);
		dcp_queue_hotplug(connector);
		return;
	}
	/* An HDMI output connects through the fabric, as on its HPD. */
	if (!dcp_is_typec_output(dcp) && dcp->hdmi_hpd) {
		dcp_fabric_hdmi_retry(dcp);
		return;
	}
	if (!READ_ONCE(dcp->typec_cable_connected)) {
		dev_info(dcp->dev, "display retry: the port has no display any more\n");
		return;
	}
	/*
	 * The port holds a display that the firmware no longer describes:
	 * release the link if it is still up, and connect it again, which
	 * makes the firmware describe the display anew.
	 */
	scoped_guard(mutex, &dcp->hpd_mutex) {
		/* Not under a connect or release of another display. */
		if (dcp->typec_generation != generation || !dcp->typec_cable_connected) {
			dev_info(dcp->dev, "display retry: the display was attached or detached since; dropped\n");
			return;
		}
		dev_info(dcp->dev, "display retry: reconnecting the display link\n");
		if (dptx_service_available(&dcp->dptxport[0]) && dcp->dptxport[0].connected) {
			int ret = dptxport_set_hpd(dcp->dptxport[0].service, false);

			if (ret) {
				dev_warn(dcp->dev, "display retry: HPD deassert failed: %d\n", ret);
				return;
			}
			ret = dcp_dptx_release_locked(dcp, 0);
			if (ret)
				return;
		}
	}
	guard(mutex)(&dcp->hpd_mutex);
	dcp_queue_typec_reconnect_locked(dcp, 0);
}

#define DCP_EXTERNAL_STOP_RETRIES	3

/* Withdraw the DPTX link for an external stop; stubbed in S2R KUnit tests. */
VISIBLE_IF_KUNIT int dcp_external_withdraw_dptx_locked(struct apple_dcp *dcp)
{
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(dcp_external_withdraw_dptx_locked, dcp);
	ret = dptxport_set_hpd(dcp->dptxport[0].service, false);
	if (!ret)
		ret = dptxport_release_display(dcp->dptxport[0].service);
	return ret;
}

/* The generation token belongs to the CRTC that was actually enabled. */
int dcp_external_stop_locked(struct apple_dcp *dcp, u64 generation)
{
	const char *step;
	int ret;

	lockdep_assert_held(&dcp->external_lock);
	if (generation != dcp->external_generation)
		return 0;
	if (dcp->external_error)
		return dcp->external_error;
	if (dcp->external_stopped && !READ_ONCE(dcp->dptxport[0].connected))
		return 0;
	/*
	 * The sink's audio first, as around a 14.7 external mode set: a link
	 * the audio client still holds when the pipe powers off and the DPTX
	 * link is withdrawn left the next activation timing out (-ETIMEDOUT)
	 * and the display dark. It comes back with the link
	 * (dcp_dptx_connect_raw()), before the pipe is powered on again.
	 */
	if (dcp->avep)
		av_service_disconnect(dcp);
	iomfb_pause_presentation(dcp, true);
	if (dcp_is_ext26(dcp)) {
		WRITE_ONCE(dcp->ext26_stopping, true);
		dpavservep_detach(dcp);
	}
	dcp->external_running = false;
	/* Route setup can call this before IOMFB or its shared memory exists. */
	if (dcp->external_stopped || !dcp->external_power_attempted)
		goto release_link;
	step = "settling the queue";
	ret = iomfb_queue_settle(dcp, msecs_to_jiffies(500));
	if (ret == -ETIMEDOUT) {
		/*
		 * Nothing was sent, so no late reply can race a retry.  The
		 * session stays owned, but not latched: a SAFE transition, the
		 * retry work or the next enable of the CRTC takes it from here.
		 */
		dev_warn(dcp->dev, "external display stop deferred: IOMFB queue busy\n");
		dcp->external_stop_deferred = true;
		if (dcp->external_stop_retries++ < DCP_EXTERNAL_STOP_RETRIES)
			mod_delayed_work(system_dfl_wq, &dcp->external_stop_retry_wq,
					 msecs_to_jiffies(DCP_SWAP_WATCHDOG_MS));
		return ret;
	}
	dcp->external_stop_deferred = false;
	dcp->external_stop_retries = 0;
	if (!ret) {
		step = "powering the pipe off";
		ret = iomfb_external_power_h17p(dcp, false);
	}
	if (!ret) {
		step = "settling the queue after power-off";
		ret = iomfb_queue_settle(dcp, msecs_to_jiffies(500));
	}
	if (ret)
		goto failed;
	/* This is a transport acknowledgment, not permission to free scanout. */
	WRITE_ONCE(dcp->pipe_enabled_h17p, false);
release_link:
	scoped_guard(mutex, &dcp->hpd_mutex) {
		if (dcp->dptxport[0].connected) {
			step = "withdrawing the DPTX link";
			if (!dptx_service_available(&dcp->dptxport[0])) {
				ret = -ENODEV;
				goto failed;
			}
			/*
			 * Non-retained Type-C pipes that keep DPTX up across
			 * DPMS off (dcp_typec_keep_dptx_on_dpms()) release the
			 * link only here for deep sleep. Prepare the same
			 * handoff to dcp_poweron() that dcp_poweroff() does on
			 * other Type-C pipes: reset typec_iomfb_hpd_ready so
			 * resume waits for IOMFB's new VideoInterface/HPD
			 * before powering on and setting the mode, and mark the
			 * CRTC off before lowering HPD so the synthetic unplug
			 * does not drop the still-attached connector.
			 */
			if (!dcp_is_retained_external(dcp) && dcp_is_typec_output(dcp)) {
				reinit_completion(&dcp->typec_iomfb_hpd_ready);
				if (READ_ONCE(dcp->typec_cable_connected))
					WRITE_ONCE(dcp->typec_crtc_off, true);
			}
			ret = dcp_external_withdraw_dptx_locked(dcp);
			if (ret)
				goto failed;
			dcp->dptxport[0].connected = false;
		}
	}
	if (dcp_is_ext26(dcp)) {
		struct apple_dcp_afkep *endpoints[] = {dcp->systemep, dcp->ibootep,
			dcp->dptx_controller_ep, dcp->dptxep, dcp->dcpavservep,
			dcp->ext26_aux[0], dcp->ext26_aux[1], dcp->ext26_aux[2]};
		unsigned int i;

		step = "draining the retained epoch";
		apple_rtkit_flush_rx(dcp->rtk);
		for (i = 0; i < ARRAY_SIZE(endpoints); i++)
			if (!IS_ERR_OR_NULL(endpoints[i]))
				flush_workqueue(endpoints[i]->wq);
		apple_rtkit_flush_rx(dcp->rtk);
		ret = iomfb_queue_settle(dcp, msecs_to_jiffies(5000));
		for (i = 0; !ret && i < ARRAY_SIZE(endpoints); i++)
			if (!IS_ERR_OR_NULL(endpoints[i]) && !afk_host_idle(endpoints[i]))
				ret = -EBUSY;
		if (!ret)
			ret = iomfb_ext26_retain_epoch(dcp);
		if (ret)
			goto failed;
		dcp_modes_begin_attachment(dcp);
		WRITE_ONCE(dcp->pipe_enabled_h17p, false);
		WRITE_ONCE(dcp->ext26_normal, false);
	}
	dcp->external_stopped = true;
	/* An idle pass that found this stop outstanding did not re-arm itself. */
	dcp_fabric_pmp_idle(dcp);
	if (dcp_is_ext26(dcp))
		WRITE_ONCE(dcp->ext26_stopping, false);
	WRITE_ONCE(dcp->typec_crtc_off, true);
	return 0;
failed:
	/* A retry could race a late reply. Keep this session blocked and owned. */
	dev_err(dcp->dev, "external display stop failed %s, session held: %d\n", step, ret);
	dcp->external_error = ret;
	return ret;
}

int dcp_external_disconnect(struct apple_dcp *dcp, bool physical)
{
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(dcp_external_disconnect, dcp, physical);

	cancel_delayed_work_sync(&dcp->typec_reconnect_wq);
	cancel_delayed_work_sync(&dcp->placeholder_edid_wq);
	if (dcp_is_ext26(dcp))
		flush_work(&dcp->ext26_blank_work);
	guard(mutex)(&dcp->external_lock);
	/* Invalidate physical EDID before waiting for firmware power/link teardown. */
	if (physical) {
		WRITE_ONCE(dcp->external_physically_absent, true);
		if (dcp_is_ext26(dcp))
			dcp_modes_begin_attachment(dcp);
		scoped_guard(mutex, &dcp->hpd_mutex) {
			WRITE_ONCE(dcp->typec_cable_connected, false);
			dcp->typec_generation++;
			dcp->missing_edid_retries = 0;
			dcp_firmware_metadata_connection(dcp, dcp->typec_generation, false);
			dcp_announce_end(&dcp->announce);
		}
		/* HPD is fenced; retire the AV owner after releasing hpd_mutex. */
		dpavservep_detach(dcp);
	}
	ret = dcp_external_stop_locked(dcp, dcp->external_generation);
	if (physical) {
		dcp->external_cable = false;
		dcp->external_generation++;
		dcp_external_publish_generation(dcp);
		/* A missing cable is reported even when its hardware remains owned. */
		dcp_external_report_disconnected(dcp);
	}
	return ret;
}

/* Stop a deferred session again once the swap watchdog had its turn. */
void dcp_external_stop_retry(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work), struct apple_dcp,
					     external_stop_retry_wq);

	guard(mutex)(&dcp->external_lock);
	if (dcp->external_stop_deferred)
		dcp_external_stop_locked(dcp, dcp->external_generation);
}

void dcp_external_stop_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(work, struct apple_dcp, external_stop_work);

	u64 generation;

	scoped_guard(mutex, &dcp->iomfb.lock)
		generation = dcp->external_stop_generation;
	cancel_delayed_work_sync(&dcp->typec_reconnect_wq);
	cancel_delayed_work_sync(&dcp->placeholder_edid_wq);
	guard(mutex)(&dcp->external_lock);
	if (generation == dcp->external_generation) {
		/* The deferred disconnect also covers missing out-of-band HPD. */
		dpavservep_detach(dcp);
		dcp_external_stop_locked(dcp, generation);
		dcp_external_report_disconnected(dcp);
	}
}

bool dcp_external_hotplug(struct apple_dcp *dcp, bool connected)
{
	if (!dcp_is_retained_external(dcp))
		return false;
	/* No lifecycle or HPD mutex may be acquired from the RX callback. */
	lockdep_assert_held(&dcp->iomfb.lock);
	if (dcp_is_ext26(dcp)) {
		if (READ_ONCE(dcp->ext26_pm_preparing) || READ_ONCE(dcp->ext26_stopping) ||
		    READ_ONCE(dcp->quiescing) ||
		    READ_ONCE(dcp->external_physically_absent))
			return true;
		if (connected)
			return false;
		if (READ_ONCE(dcp->external_stopped))
			return true;
		dcp->external_stop_generation = dcp->external_rx_generation;
		WRITE_ONCE(dcp->ext26_normal, false);
		schedule_work(&dcp->external_stop_work);
		return true;
	}
	if (READ_ONCE(dcp->quiescing) || READ_ONCE(dcp->external_physically_absent))
		return true;
	if (dcp->iomfb.presentation_paused) {
		dcp->external_hotplug_pending = true;
		dcp->external_hotplug_connected = connected;
		if (connected)
			dcp_firmware_metadata_announced(dcp);
		/* Publish initial/new-cable discovery, never same-cable DPMS wake. */
		if (connected && READ_ONCE(dcp->external_cable) &&
		    !READ_ONCE(dcp->external_error) &&
		    (!READ_ONCE(dcp->external_power_attempted) ||
		     (READ_ONCE(dcp->external_stopped) &&
		      READ_ONCE(dcp->external_rx_generation) !=
		      READ_ONCE(dcp->external_crtc_generation) &&
		      READ_ONCE(dcp->dptxport[0].connected)))) {
			unsigned int action = dcp_mode_hotplug(&dcp->mode_state, true,
							     dcp->connector ?
							     &dcp->connector->connected : NULL);

			dcp_handle_hotplug_actions(dcp, action);
		}
		return true;
	}
	if (!connected && !READ_ONCE(dcp->iomfb.presentation_paused)) {
		/* Fence admission in RX before a busy actor can delay teardown. */
		dcp_firmware_metadata_hotplug(dcp, false);
		dcp->external_stop_generation = dcp->external_rx_generation;
		schedule_work(&dcp->external_stop_work);
		return true;
	}
	return READ_ONCE(dcp->iomfb.presentation_paused);
}

#define DCP_LINK_RECOVERY_TRIES		4
#define DCP_LINK_RECOVERY_DELAY_MS	2000

/*
 * A retrain after a hotplug found no mode for the active CRTC: the sink's
 * EDID was incomplete (it had just woken from sleep and listed only its base
 * modes).  Nothing re-reads it until the next HPD event, which can be a
 * minute away, so a Type-C display stays at a fallback mode.  Connect the
 * link again, as a replug does, unless a mode set completed in between.
 */
void dcp_link_recovery_schedule(struct apple_dcp *dcp)
{
	if (dcp->fw_compat != DCP_FIRMWARE_V_26_6_DESKTOP || dcp->main_display ||
	    !dcp_is_typec_output(dcp) || !READ_ONCE(dcp->typec_cable_connected) ||
	    dcp->link_recovery_tries >= DCP_LINK_RECOVERY_TRIES)
		return;
	dcp->link_recovery_snap = atomic_read(&dcp->modesets_done);
	mod_delayed_work(system_freezable_wq, &dcp->link_recovery_wq,
			 msecs_to_jiffies(DCP_LINK_RECOVERY_DELAY_MS));
}

void dcp_link_recovery_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work),
					     struct apple_dcp, link_recovery_wq);
	struct platform_device *pdev = to_platform_device(dcp->dev);

	if (!READ_ONCE(dcp->typec_cable_connected) ||
	    atomic_read(&dcp->modesets_done) != dcp->link_recovery_snap)
		return;
	dev_info(dcp->dev, "link recovery %u: connecting again after a retrain that found no mode\n",
		 ++dcp->link_recovery_tries);
	dcp_dptx_disconnect_oob(pdev, 0);
	msleep(500);
	dcp_dptx_connect_oob(pdev, 0);
}
