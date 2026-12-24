// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/test.h>
#include <linux/platform_device.h>

#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_client.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_modeset_lock.h>

#include "connector.h"

struct hotplug_fixture {
	struct drm_device *drm;
	struct apple_connector connector;
	struct apple_dcp dcp;
	struct platform_device pipeline;
	struct drm_client_dev observer;
	enum drm_connector_status observed_status;
	u64 observed_link_status;
	unsigned int notifications;
	unsigned int detects;
	unsigned int mode_probes;
	bool notification_locked;
};

static enum drm_connector_status hotplug_detect(struct drm_connector *connector, bool force)
{
	struct hotplug_fixture *fixture = container_of(to_apple_connector(connector),
							    struct hotplug_fixture, connector);

	fixture->detects++;
	return apple_connector_detect(connector, force);
}

static int hotplug_get_modes(struct drm_connector *connector)
{
	struct hotplug_fixture *fixture = container_of(to_apple_connector(connector),
							    struct hotplug_fixture, connector);

	fixture->mode_probes++;
	return 0;
}

static const struct drm_connector_funcs hotplug_connector_funcs = {
	.detect = hotplug_detect,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_connector_helper_funcs hotplug_connector_helper_funcs = {
	.get_modes = hotplug_get_modes,
};

static int hotplug_observe(struct drm_client_dev *client)
{
	struct hotplug_fixture *fixture = container_of(client, struct hotplug_fixture, observer);

	fixture->notifications++;
	fixture->observed_status = fixture->connector.base.status;
	fixture->observed_link_status = fixture->connector.base.state->link_status;
	fixture->notification_locked = mutex_is_locked(&client->dev->mode_config.mutex) ||
		drm_modeset_is_locked(&client->dev->mode_config.connection_mutex);
	return 0;
}

static const struct drm_client_funcs hotplug_observer_funcs = {
	.hotplug = hotplug_observe,
};

static void hotplug_vblank_noop(struct work_struct *work)
{
}

static void hotplug_cleanup(void *data)
{
	struct hotplug_fixture *fixture = data;

	mutex_lock(&fixture->drm->clientlist_mutex);
	list_del_init(&fixture->observer.list);
	mutex_unlock(&fixture->drm->clientlist_mutex);
	cancel_delayed_work_sync(&fixture->dcp.iomfb.timeout);
	cancel_work_sync(&fixture->dcp.vblank_wq);
	cancel_work_sync(&fixture->connector.hotplug_wq);
	cancel_work_sync(&fixture->connector.bl_sync_wq);
	cancel_work_sync(&fixture->connector.bl_commit_wq);
	apple_connector_invalidate_edid(&fixture->connector);
	mutex_destroy(&fixture->connector.bl_lock);
	mutex_destroy(&fixture->dcp.iomfb.lock);
}

static int hotplug_init_output(struct kunit *test, struct hotplug_fixture *fixture, int type)
{
	struct drm_connector *connector;
	int ret;

	connector = &fixture->connector.base;
	ret = drmm_connector_init(fixture->drm, connector, &hotplug_connector_funcs,
				  type, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drm_connector_helper_add(connector, &hotplug_connector_helper_funcs);
	connector->polled = DRM_CONNECTOR_POLL_HPD;
	drm_atomic_helper_connector_reset(connector);
	KUNIT_ASSERT_NOT_NULL(test, connector->state);
	apple_connector_edid_init(&fixture->connector);
	apple_connector_backlight_init(&fixture->connector);
	INIT_WORK(&fixture->connector.hotplug_wq, dcp_hotplug);
	INIT_WORK(&fixture->dcp.vblank_wq, hotplug_vblank_noop);
	mutex_init(&fixture->dcp.iomfb.lock);
	INIT_LIST_HEAD(&fixture->dcp.iomfb.pending);
	INIT_DELAYED_WORK(&fixture->dcp.iomfb.timeout, iomfb_queue_timeout);
	fixture->dcp.dev = fixture->drm->dev;
	fixture->dcp.connector = &fixture->connector;
	fixture->dcp.nr_modes = 1;
	spin_lock_init(&fixture->dcp.mode_state.lock);
	fixture->dcp.mode_state.valid = true;
	platform_set_drvdata(&fixture->pipeline, &fixture->dcp);
	apple_connector_set_pipeline(&fixture->connector, &fixture->pipeline);
	fixture->observer.dev = fixture->drm;
	fixture->observer.name = "apple-hotplug-observer";
	fixture->observer.funcs = &hotplug_observer_funcs;
	mutex_lock(&fixture->drm->clientlist_mutex);
	list_add(&fixture->observer.list, &fixture->drm->clientlist);
	mutex_unlock(&fixture->drm->clientlist_mutex);
	return kunit_add_action_or_reset(test, hotplug_cleanup, fixture);
}

static int hotplug_test_init(struct kunit *test)
{
	struct hotplug_fixture *fixture;
	struct device *dev;

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	test->priv = fixture;
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	fixture->drm = __drm_kunit_helper_alloc_drm_device(test, dev,
							   sizeof(*fixture->drm), 0,
							   DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fixture->drm);
	return hotplug_init_output(test, fixture, DRM_MODE_CONNECTOR_DisplayPort);
}

static void hotplug_expect_notification(struct kunit *test,
					enum drm_connector_status status)
{
	struct hotplug_fixture *fixture = test->priv;

	KUNIT_EXPECT_EQ(test, fixture->connector.base.status, status);
	KUNIT_EXPECT_EQ(test, fixture->observed_status, status);
	KUNIT_EXPECT_EQ(test, fixture->notifications, 1U);
	KUNIT_EXPECT_EQ(test, fixture->detects, 1U);
	KUNIT_EXPECT_EQ(test, fixture->mode_probes, 0U);
	KUNIT_EXPECT_FALSE(test, fixture->notification_locked);
}

static void hotplug_connected(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.status = connector_status_disconnected;
	fixture->connector.connected = true;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_connected);
}

static void hotplug_disconnected(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = false;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_disconnected);
}

static void hotplug_retrain(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = true;
	fixture->dcp.mode_state.valid = false;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_connected);
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_BAD);
}

static void hotplug_hdmi_before_modeset(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;

	fixture->dcp.fixed_connector = connector;
	fixture->dcp.fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	fixture->dcp.mode_state.valid = false;
	connector->base.status = connector_status_disconnected;
	connector->connected = true;
	KUNIT_ASSERT_NULL(test, connector->base.state->crtc);

	dcp_hotplug(&connector->hotplug_wq);
	hotplug_expect_notification(test, connector_status_connected);
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_GOOD);
	KUNIT_EXPECT_EQ(test, fixture->dcp.hotplug_retrains, 0U);

	/* A later notification must not clear an existing failure either. */
	drm_connector_set_link_status_property(&connector->base, DRM_MODE_LINK_STATUS_BAD);
	dcp_hotplug(&connector->hotplug_wq);
	KUNIT_EXPECT_EQ(test, fixture->notifications, 2U);
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_BAD);
	KUNIT_EXPECT_EQ(test, fixture->dcp.hotplug_retrains, 0U);
}

static void hotplug_unrouted(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = false;
	apple_connector_set_pipeline(&fixture->connector, NULL);
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_disconnected);
}

static void hotplug_forced_on(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.force = DRM_FORCE_ON;
	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = false;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_connected);
}

static void hotplug_forced_digital(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.force = DRM_FORCE_ON_DIGITAL;
	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = false;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_connected);
}

static void hotplug_forced_off(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.force = DRM_FORCE_OFF;
	fixture->connector.base.status = connector_status_disconnected;
	fixture->connector.connected = true;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_disconnected);
}

static void hotplug_without_hpd(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.polled = 0;
	fixture->connector.base.status = connector_status_disconnected;
	fixture->connector.connected = true;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	KUNIT_EXPECT_EQ(test, fixture->connector.base.status, connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, fixture->observed_status, connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, fixture->notifications, 1U);
	KUNIT_EXPECT_EQ(test, fixture->detects, 0U);
	KUNIT_EXPECT_EQ(test, fixture->mode_probes, 0U);
	KUNIT_EXPECT_FALSE(test, fixture->notification_locked);
}

static void hotplug_route_failure_notify(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.connected = true;
	WRITE_ONCE(fixture->dcp.mode_state.valid, false);
	dcp_route_failure_notify(&fixture->connector);
	flush_work(&fixture->connector.hotplug_wq);
	KUNIT_EXPECT_EQ(test, fixture->notifications, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&fixture->connector.hotplug_reasons), 0);
	KUNIT_EXPECT_FALSE(test, work_pending(&fixture->connector.hotplug_wq));
}

static void hotplug_coalesced_ready(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	unsigned int order;

	fixture->connector.connected = true;
	WRITE_ONCE(fixture->dcp.mode_state.valid, false);
	for (order = 0; order < 2; order++) {
		/* Hold the work so both reasons are pending before consumption. */
		disable_work_sync(&fixture->connector.hotplug_wq);
		if (order) {
			dcp_queue_hotplug(&fixture->connector);
			dcp_route_failure_notify(&fixture->connector);
		} else {
			dcp_route_failure_notify(&fixture->connector);
			dcp_queue_hotplug(&fixture->connector);
		}
		fixture->connector.base.state->link_status = DRM_MODE_LINK_STATUS_GOOD;
		enable_work(&fixture->connector.hotplug_wq);
		schedule_work(&fixture->connector.hotplug_wq);
		flush_work(&fixture->connector.hotplug_wq);
		KUNIT_EXPECT_EQ(test, fixture->observed_link_status,
				(u64)DRM_MODE_LINK_STATUS_BAD);
		KUNIT_EXPECT_EQ(test, atomic_read(&fixture->connector.hotplug_reasons), 0);
		KUNIT_EXPECT_FALSE(test, work_pending(&fixture->connector.hotplug_wq));
	}
	KUNIT_EXPECT_EQ(test, fixture->notifications, 2U);
}

static void hotplug_disconnected_hpd_invalidates_mode(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = true;
	fixture->dcp.mode_state.valid = true;
	/* Hold hotplug_wq so we inspect state before userspace is notified. */
	disable_work_sync(&fixture->connector.hotplug_wq);
	disconnected_hpd_event(&fixture->connector);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(fixture->connector.connected));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(fixture->dcp.mode_state.valid));
	enable_work(&fixture->connector.hotplug_wq);
	schedule_work(&fixture->connector.hotplug_wq);
	flush_work(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_disconnected);
}

static void hotplug_disconnected_hpd_invalidates_inflight_modeset(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = true;
	dcp_mode_begin(&fixture->dcp.mode_state);
	disconnected_hpd_event(&fixture->connector);
	dcp_mode_finish(&fixture->dcp.mode_state, true, &fixture->connector.connected);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(fixture->dcp.mode_state.valid));
	flush_work(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_disconnected);
}

static void hotplug_crashed_disconnects(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;

	fixture->dcp.fixed_connector = connector;
	fixture->dcp.fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	fixture->dcp.crashed = true;
	connector->base.status = connector_status_connected;
	connector->connected = true;

	KUNIT_EXPECT_FALSE(test, dcp_connector_connected(connector));
	KUNIT_EXPECT_EQ(test, apple_connector_detect(&connector->base, false),
			connector_status_disconnected);

	dcp_hotplug(&connector->hotplug_wq);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(connector->connected));
	hotplug_expect_notification(test, connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, fixture->dcp.hotplug_retrains, 0U);
}

static void hotplug_timeout_external_disconnects(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;
	struct apple_dcp *peer;

	peer = kunit_kzalloc(test, sizeof(*peer), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, peer);
	peer->dev = fixture->dcp.dev;

	fixture->dcp.peer_reserved = peer;
	fixture->dcp.peer_active = true;
	peer->peer_owner = &fixture->dcp;
	fixture->dcp.iomfb.active = (struct iomfb_transaction *)1;
	fixture->dcp.iomfb.deadline = jiffies - 1;
	connector->base.status = connector_status_connected;
	connector->connected = true;
	apple_connector_edid_set_live(connector, true);

	iomfb_queue_timeout(&fixture->dcp.iomfb.timeout.work);
	flush_work(&connector->hotplug_wq);
	flush_work(&fixture->dcp.vblank_wq);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(fixture->dcp.crashed));
	KUNIT_EXPECT_FALSE(test, fixture->dcp.peer_unbinding);
	KUNIT_EXPECT_NULL(test, fixture->dcp.peer_reserved);
	KUNIT_EXPECT_FALSE(test, fixture->dcp.peer_active);
	KUNIT_EXPECT_NULL(test, peer->peer_owner);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(connector->connected));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(connector->edid_live));
	hotplug_expect_notification(test, connector_status_disconnected);
}

static void hotplug_timeout_quiescing_skips_disconnect(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;
	struct apple_dcp *peer;

	peer = kunit_kzalloc(test, sizeof(*peer), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, peer);
	peer->dev = fixture->dcp.dev;

	fixture->dcp.quiescing = true;
	fixture->dcp.peer_reserved = peer;
	peer->peer_owner = &fixture->dcp;
	fixture->dcp.iomfb.active = (struct iomfb_transaction *)1;
	fixture->dcp.iomfb.deadline = jiffies - 1;
	connector->base.status = connector_status_connected;
	connector->connected = true;

	iomfb_queue_timeout(&fixture->dcp.iomfb.timeout.work);
	flush_work(&connector->hotplug_wq);
	flush_work(&fixture->dcp.vblank_wq);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(fixture->dcp.crashed));
	KUNIT_EXPECT_PTR_EQ(test, fixture->dcp.peer_reserved, peer);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(connector->connected));
	KUNIT_EXPECT_EQ(test, fixture->notifications, 0U);
}

static void hotplug_timeout_panel_recovers_after_restart(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;

	fixture->dcp.main_display = true;
	fixture->dcp.iomfb.active = (struct iomfb_transaction *)1;
	fixture->dcp.iomfb.deadline = jiffies - 1;
	connector->base.status = connector_status_connected;
	connector->connected = true;

	iomfb_queue_timeout(&fixture->dcp.iomfb.timeout.work);
	flush_work(&connector->hotplug_wq);
	flush_work(&fixture->dcp.vblank_wq);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(fixture->dcp.crashed));
	KUNIT_EXPECT_FALSE(test, fixture->dcp.peer_unbinding);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(connector->connected));
	KUNIT_EXPECT_FALSE(test, dcp_connector_connected(connector));
	hotplug_expect_notification(test, connector_status_disconnected);

	/* A deep sleep restarts the firmware, in this order, and the internal panel comes back. */
	dcp_s2r_forget_crash(&fixture->dcp);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(fixture->dcp.crashed));
	dcp_s2r_restart_done(&fixture->dcp, 0);
	flush_work(&connector->hotplug_wq);

	KUNIT_EXPECT_FALSE(test, READ_ONCE(fixture->dcp.crashed));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(connector->connected));
	KUNIT_EXPECT_TRUE(test, dcp_connector_connected(connector));
	KUNIT_EXPECT_EQ(test, fixture->connector.base.status, connector_status_connected);
	KUNIT_EXPECT_EQ(test, fixture->observed_status, connector_status_connected);
	KUNIT_EXPECT_EQ(test, fixture->notifications, 2U);
}

static void hotplug_external_restart(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;
	struct apple_dcp *dcp = &fixture->dcp;

	/* The timed-out output has already been reported disconnected. */
	connector->base.status = connector_status_disconnected;
	connector->connected = false;
	dcp->crashed = true;
	dcp_s2r_forget_crash(dcp);
	dcp_s2r_restart_done(dcp, -EIO);
	flush_work(&connector->hotplug_wq);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_FALSE(test, dcp_connector_connected(connector));
	KUNIT_EXPECT_EQ(test, fixture->notifications, 0U);

	/* A successful restart alone cannot establish external HPD. */
	dcp_s2r_forget_crash(dcp);
	dcp_s2r_restart_done(dcp, 0);
	flush_work(&connector->hotplug_wq);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(connector->connected));
	hotplug_expect_notification(test, connector_status_disconnected);

	/* A later healthy restart must not replay the crash notification. */
	dcp_s2r_restart_done(dcp, 0);
	flush_work(&connector->hotplug_wq);
	KUNIT_EXPECT_EQ(test, fixture->notifications, 1U);
}

static void hotplug_external_replug_during_restart(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;
	struct apple_dcp *dcp = &fixture->dcp;

	connector->base.status = connector_status_disconnected;
	dcp->crashed = true;
	dcp_s2r_forget_crash(dcp);
	/* The link returned while the firmware was starting. */
	WRITE_ONCE(connector->connected, true);
	dcp_s2r_restart_done(dcp, 0);
	flush_work(&connector->hotplug_wq);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_TRUE(test, dcp_connector_connected(connector));
	hotplug_expect_notification(test, connector_status_connected);
}

static void hotplug_expect_other_live(struct kunit *test, struct hotplug_fixture *other)
{
	KUNIT_EXPECT_EQ(test, other->observed_status, connector_status_connected);
	KUNIT_EXPECT_EQ(test, other->observed_link_status, (u64)DRM_MODE_LINK_STATUS_GOOD);
	KUNIT_EXPECT_TRUE(test, dcp_connector_connected(&other->connector));
	KUNIT_EXPECT_FALSE(test, other->dcp.crashed);
	KUNIT_EXPECT_TRUE(test, other->dcp.mode_state.valid);
	KUNIT_EXPECT_EQ(test, other->mode_probes, 0U);
}

static struct hotplug_fixture *hotplug_add_fixed(struct kunit *test, int type)
{
	struct hotplug_fixture *dp = test->priv;
	struct hotplug_fixture *fixed;

	fixed = drmm_kzalloc(dp->drm, sizeof(*fixed), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixed);
	fixed->drm = dp->drm;
	KUNIT_ASSERT_EQ(test, hotplug_init_output(test, fixed, type), 0);
	fixed->dcp.fixed_connector = &fixed->connector;
	fixed->dcp.fixed_connector_type = type;
	return fixed;
}

static void hotplug_pair_timeout(struct kunit *test, bool bounce_hdmi, unsigned int cycles)
{
	struct hotplug_fixture *dp = test->priv;
	struct hotplug_fixture *hdmi, *output, *other;
	struct apple_connector *con;

	/* Both clients observe the same DRM device on every hotplug. */
	hdmi = hotplug_add_fixed(test, DRM_MODE_CONNECTOR_HDMIA);
	output = bounce_hdmi ? hdmi : dp;
	other = bounce_hdmi ? dp : hdmi;
	con = &output->connector;
	other->connector.base.status = connector_status_connected;
	other->connector.connected = true;
	con->base.status = connector_status_connected;
	con->connected = true;

	for (unsigned int i = 0; i < cycles; i++) {
		con->connected = false;
		dcp_hotplug(&con->hotplug_wq);
		KUNIT_EXPECT_EQ(test, output->observed_status, connector_status_disconnected);
		hotplug_expect_other_live(test, other);
		con->connected = true;
		dcp_hotplug(&con->hotplug_wq);
		KUNIT_EXPECT_EQ(test, output->observed_status, connector_status_connected);
		hotplug_expect_other_live(test, other);
	}
	KUNIT_EXPECT_EQ(test, other->notifications, 2 * cycles);

	/* A timed-out output must stay disconnected even on a stale HPD. */
	output->dcp.iomfb.active = (struct iomfb_transaction *)1;
	output->dcp.iomfb.deadline = jiffies - 1;
	iomfb_queue_timeout(&output->dcp.iomfb.timeout.work);
	flush_work(&con->hotplug_wq);
	flush_work(&output->dcp.vblank_wq);
	KUNIT_ASSERT_TRUE(test, output->dcp.crashed);
	KUNIT_EXPECT_EQ(test, output->observed_status, connector_status_disconnected);
	hotplug_expect_other_live(test, other);
	con->connected = true;
	dcp_hotplug(&con->hotplug_wq);
	KUNIT_EXPECT_FALSE(test, con->connected);
	KUNIT_EXPECT_EQ(test, output->observed_status, connector_status_disconnected);
	hotplug_expect_other_live(test, other);

	dcp_s2r_forget_crash(&output->dcp);
	con->connected = true;
	dcp_s2r_restart_done(&output->dcp, 0);
	flush_work(&con->hotplug_wq);
	KUNIT_EXPECT_EQ(test, output->observed_status, connector_status_connected);
	hotplug_expect_other_live(test, other);
	KUNIT_EXPECT_EQ(test, output->notifications, 2 * cycles + 3);
	KUNIT_EXPECT_EQ(test, other->notifications, 2 * cycles + 3);
}

static void hotplug_replug_beside_hdmi(struct kunit *test)
{
	hotplug_pair_timeout(test, false, 6);
}

static void hotplug_hdmi_bounce_beside_dp(struct kunit *test)
{
	hotplug_pair_timeout(test, true, 1);
}

/*
 * Both sinks lose power. HDMI comes back first but its DCP times out.
 * A client probing all outputs when DP returns or the panel becomes
 * available must not include the crashed HDMI pipe in its next commit.
 */
static void hotplug_dual_loss_panel_return(struct kunit *test)
{
	struct hotplug_fixture *dp = test->priv;
	struct hotplug_fixture *hdmi, *panel;
	struct apple_connector *out;

	hdmi = hotplug_add_fixed(test, DRM_MODE_CONNECTOR_HDMIA);
	out = &hdmi->connector;
	panel = hotplug_add_fixed(test, DRM_MODE_CONNECTOR_eDP);
	panel->dcp.main_display = true;
	panel->connector.base.status = connector_status_disconnected;

	out->base.status = connector_status_connected;
	out->connected = true;
	dp->connector.base.status = connector_status_connected;
	dp->connector.connected = true;
	dcp_mode_begin(&dp->dcp.mode_state);
	disconnected_hpd_event(out);
	flush_work(&out->hotplug_wq);
	disconnected_hpd_event(&dp->connector);
	flush_work(&dp->connector.hotplug_wq);
	KUNIT_EXPECT_EQ(test, hdmi->observed_status, connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, dp->observed_status, connector_status_disconnected);

	out->connected = true;
	dcp_hotplug(&out->hotplug_wq);
	KUNIT_ASSERT_EQ(test, hdmi->observed_status, connector_status_connected);
	hdmi->dcp.iomfb.active = (struct iomfb_transaction *)1;
	hdmi->dcp.iomfb.deadline = jiffies - 1;
	iomfb_queue_timeout(&hdmi->dcp.iomfb.timeout.work);
	flush_work(&out->hotplug_wq);
	flush_work(&hdmi->dcp.vblank_wq);
	KUNIT_ASSERT_TRUE(test, hdmi->dcp.crashed);
	KUNIT_ASSERT_EQ(test, hdmi->observed_status, connector_status_disconnected);

	/* Stale HDMI signal before its own hotplug work gets to clear it. */
	out->connected = true;
	KUNIT_EXPECT_EQ(test, dcp_mode_hotplug(&dp->dcp.mode_state, true,
					       &dp->connector.connected), 0U);
	KUNIT_EXPECT_FALSE(test, dp->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp_mode_finish(&dp->dcp.mode_state, true,
						&dp->connector.connected) & DCP_HOTPLUG_NOTIFY);
	KUNIT_EXPECT_FALSE(test, dp->dcp.mode_state.valid);
	dcp_hotplug(&dp->connector.hotplug_wq);
	KUNIT_EXPECT_EQ(test, dp->observed_status, connector_status_connected);
	KUNIT_EXPECT_EQ(test, apple_connector_detect(&out->base, false),
			connector_status_disconnected);

	/* Model panel availability, without a lid interrupt or real scanout. */
	panel->connector.connected = true;
	dcp_hotplug(&panel->connector.hotplug_wq);
	hotplug_expect_other_live(test, panel);
	KUNIT_EXPECT_EQ(test, apple_connector_detect(&dp->connector.base, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, apple_connector_detect(&out->base, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, hdmi->notifications, 6U);
	KUNIT_EXPECT_EQ(test, panel->notifications, 6U);
	KUNIT_EXPECT_EQ(test, dp->notifications, 6U);

	dcp_hotplug(&out->hotplug_wq);
	KUNIT_EXPECT_FALSE(test, out->connected);
	KUNIT_EXPECT_EQ(test, hdmi->observed_status, connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, hdmi->notifications, 7U);
	dcp_s2r_forget_crash(&hdmi->dcp);
	out->connected = true;
	dcp_s2r_restart_done(&hdmi->dcp, 0);
	flush_work(&out->hotplug_wq);
	KUNIT_EXPECT_EQ(test, hdmi->observed_status, connector_status_connected);
	KUNIT_EXPECT_EQ(test, dp->observed_status, connector_status_connected);
	hotplug_expect_other_live(test, panel);
	KUNIT_EXPECT_EQ(test, hdmi->notifications, 8U);
	KUNIT_EXPECT_EQ(test, panel->notifications, 8U);
	KUNIT_EXPECT_EQ(test, dp->notifications, 8U);
}

static struct kunit_case hotplug_test_cases[] = {
	KUNIT_CASE(hotplug_replug_beside_hdmi),
	KUNIT_CASE(hotplug_hdmi_bounce_beside_dp),
	KUNIT_CASE(hotplug_dual_loss_panel_return),
	KUNIT_CASE(hotplug_external_restart),
	KUNIT_CASE(hotplug_external_replug_during_restart),
	KUNIT_CASE(hotplug_route_failure_notify),
	KUNIT_CASE(hotplug_coalesced_ready),
	KUNIT_CASE(hotplug_connected),
	KUNIT_CASE(hotplug_disconnected),
	KUNIT_CASE(hotplug_disconnected_hpd_invalidates_mode),
	KUNIT_CASE(hotplug_disconnected_hpd_invalidates_inflight_modeset),
	KUNIT_CASE(hotplug_crashed_disconnects),
	KUNIT_CASE(hotplug_timeout_external_disconnects),
	KUNIT_CASE(hotplug_timeout_quiescing_skips_disconnect),
	KUNIT_CASE(hotplug_timeout_panel_recovers_after_restart),
	KUNIT_CASE(hotplug_retrain),
	KUNIT_CASE(hotplug_hdmi_before_modeset),
	KUNIT_CASE(hotplug_unrouted),
	KUNIT_CASE(hotplug_forced_on),
	KUNIT_CASE(hotplug_forced_digital),
	KUNIT_CASE(hotplug_forced_off),
	KUNIT_CASE(hotplug_without_hpd),
	{ }
};

static struct kunit_suite hotplug_test_suite = {
	.name = "apple-display-hotplug",
	.init = hotplug_test_init,
	.test_cases = hotplug_test_cases,
};

kunit_test_suite(hotplug_test_suite);

MODULE_LICENSE("Dual MIT/GPL");
