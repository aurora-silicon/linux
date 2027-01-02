// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/platform_device.h>
#include <kunit/test.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_client.h>
#include <drm/drm_encoder.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_modeset_lock.h>

#include "connector.h"
#include "dcp.h"
#include "dcp-peer-v26_6.h"

struct hotplug_fixture {
	struct drm_device *drm;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	struct drm_encoder encoder;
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
	/* Enabling the CRTC sets its mode, on a firmware that takes every mode. */
	bool sets_mode;
	int modeset_ret;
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

static void hotplug_delayed_noop(struct work_struct *work)
{
}

static const struct drm_crtc_funcs hotplug_crtc_funcs = {
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

static void hotplug_crtc_enable(struct drm_crtc *crtc, struct drm_atomic_commit *commit)
{
	struct hotplug_fixture *fixture = container_of(to_apple_crtc(crtc)->dcp,
						       struct hotplug_fixture, pipeline);
	struct dcp_mode_state *state = &fixture->dcp.mode_state;

	if (!fixture->sets_mode)
		return;
	if (state->unplug_held) {
		fixture->modeset_ret = dcp_crtc_atomic_modeset(crtc, commit);
		return;
	}
	dcp_mode_begin(state);
	dcp_mode_finish(state, true, &fixture->connector.connected);
	fixture->modeset_ret = 0;
}

static const struct drm_crtc_helper_funcs hotplug_crtc_helper_funcs = {
	.atomic_enable = hotplug_crtc_enable,
};

static void hotplug_assign_crtc(struct kunit *test, struct hotplug_fixture *fixture,
				bool active)
{
	struct drm_device *drm = fixture->drm;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	struct drm_atomic_commit *state;
	struct drm_display_mode *mode;
	struct apple_crtc *apple_crtc;
	int ret;

	if (!fixture->crtc) {
		fixture->plane = drm_kunit_helper_create_primary_plane(test, drm, NULL, NULL,
								       NULL, 0, NULL);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fixture->plane);
		apple_crtc = drmm_kzalloc(drm, sizeof(*apple_crtc), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, apple_crtc);
		apple_crtc->dcp = &fixture->pipeline;
		fixture->crtc = &apple_crtc->base;
		ret = drmm_crtc_init_with_planes(drm, fixture->crtc, fixture->plane, NULL,
						 &hotplug_crtc_funcs, NULL);
		KUNIT_ASSERT_EQ(test, ret, 0);
		drm_crtc_helper_add(fixture->crtc, &hotplug_crtc_helper_funcs);
		ret = drmm_encoder_init(drm, &fixture->encoder, NULL,
					DRM_MODE_ENCODER_TMDS, NULL);
		KUNIT_ASSERT_EQ(test, ret, 0);
		fixture->encoder.possible_crtcs = drm_crtc_mask(fixture->crtc);
		ret = drm_connector_attach_encoder(&fixture->connector.base, &fixture->encoder);
		KUNIT_ASSERT_EQ(test, ret, 0);
		drm_mode_config_reset(drm);
	}

	mode = drm_kunit_display_mode_from_cea_vic(test, drm, 16);
	KUNIT_ASSERT_NOT_NULL(test, mode);

	drm_modeset_acquire_init(&ctx, 0);
retry:
	state = drm_atomic_commit_alloc(drm);
	KUNIT_ASSERT_NOT_NULL(test, state);
	state->acquire_ctx = &ctx;

	crtc_state = drm_atomic_get_crtc_state(state, fixture->crtc);
	if (IS_ERR(crtc_state)) {
		ret = PTR_ERR(crtc_state);
		goto err;
	}
	conn_state = drm_atomic_get_connector_state(state, &fixture->connector.base);
	if (IS_ERR(conn_state)) {
		ret = PTR_ERR(conn_state);
		goto err;
	}
	ret = drm_atomic_set_crtc_for_connector(conn_state, fixture->crtc);
	if (ret)
		goto err;
	ret = drm_atomic_set_mode_for_crtc(crtc_state, mode);
	if (ret)
		goto err;
	crtc_state->active = active;
	ret = drm_atomic_commit(state);
err:
	drm_atomic_commit_put(state);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);
}

static void hotplug_cleanup(void *data)
{
	struct hotplug_fixture *fixture = data;

	mutex_lock(&fixture->drm->clientlist_mutex);
	list_del_init(&fixture->observer.list);
	mutex_unlock(&fixture->drm->clientlist_mutex);
	cancel_delayed_work_sync(&fixture->dcp.iomfb.timeout);
	cancel_delayed_work_sync(&fixture->dcp.hotplug_retrain_retry_wq);
	cancel_delayed_work_sync(&fixture->dcp.link_recovery_wq);
	cancel_work_sync(&fixture->dcp.vblank_wq);
	cancel_work_sync(&fixture->connector.hotplug_wq);
	cancel_work_sync(&fixture->connector.bl_sync_wq);
	cancel_work_sync(&fixture->connector.bl_commit_wq);
	if (fixture->crtc)
		drm_atomic_helper_shutdown(fixture->drm);
	apple_connector_invalidate_edid(&fixture->connector);
	mutex_destroy(&fixture->connector.bl_lock);
	mutex_destroy(&fixture->dcp.iomfb.lock);
}

static int hotplug_test_init(struct kunit *test)
{
	struct hotplug_fixture *fixture;
	struct drm_connector *connector;
	struct device *dev;
	int ret;

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	test->priv = fixture;
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	fixture->drm = __drm_kunit_helper_alloc_drm_device(test, dev,
							   sizeof(*fixture->drm), 0,
							   DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fixture->drm);
	connector = &fixture->connector.base;
	ret = drmm_connector_init(fixture->drm, connector, &hotplug_connector_funcs,
				  DRM_MODE_CONNECTOR_DisplayPort, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drm_connector_helper_add(connector, &hotplug_connector_helper_funcs);
	connector->polled = DRM_CONNECTOR_POLL_HPD;
	drm_atomic_helper_connector_reset(connector);
	KUNIT_ASSERT_NOT_NULL(test, connector->state);
	apple_connector_edid_init(&fixture->connector);
	apple_connector_backlight_init(&fixture->connector);
	INIT_WORK(&fixture->connector.hotplug_wq, dcp_hotplug);
	INIT_WORK(&fixture->dcp.vblank_wq, hotplug_vblank_noop);
	INIT_DELAYED_WORK(&fixture->dcp.hotplug_retrain_retry_wq, hotplug_delayed_noop);
	INIT_DELAYED_WORK(&fixture->dcp.link_recovery_wq, hotplug_delayed_noop);
	mutex_init(&fixture->dcp.iomfb.lock);
	INIT_LIST_HEAD(&fixture->dcp.iomfb.pending);
	INIT_DELAYED_WORK(&fixture->dcp.iomfb.timeout, iomfb_queue_timeout);
	fixture->dcp.dev = dev;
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

	hotplug_assign_crtc(test, fixture, true);
	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = true;
	fixture->dcp.mode_state.valid = false;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_connected);
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_BAD);
	KUNIT_EXPECT_EQ(test, fixture->dcp.hotplug_retrains, 1U);
}

static void hotplug_dp_before_modeset(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;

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

static void hotplug_inactive_crtc(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;

	hotplug_assign_crtc(test, fixture, false);
	fixture->dcp.mode_state.valid = false;
	connector->base.status = connector_status_connected;
	connector->connected = true;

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

/*
 * The CRTC of an HDMI display comes on while its unplug is held: the mode set and
 * the hotplug work of anything else wait for the plug, which sets the mode.
 */
static void hotplug_hdmi_held_unplug(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct apple_connector *connector = &fixture->connector;
	struct apple_dcp *dcp = &fixture->dcp;

	dcp->fixed_connector = connector;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->hdmi_hpd = (struct gpio_desc *)1;
	mutex_init(&dcp->external_lock);
	connector->base.status = connector_status_connected;
	connector->connected = true;
	fixture->sets_mode = true;

	KUNIT_ASSERT_TRUE(test, dcp_mode_hold_unplug(&dcp->mode_state, &connector->connected));
	dcp_mode_set_crtc(&dcp->mode_state, true);
	hotplug_assign_crtc(test, fixture, true);
	KUNIT_EXPECT_EQ(test, fixture->modeset_ret, -EAGAIN);

	dcp_hotplug(&connector->hotplug_wq);
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_GOOD);
	KUNIT_EXPECT_EQ(test, dcp->hotplug_retrains, 0U);

	KUNIT_EXPECT_EQ(test, dcp_mode_hotplug(&dcp->mode_state, true, &connector->connected),
			(unsigned int)DCP_HOTPLUG_NOTIFY);
	dcp_hotplug(&connector->hotplug_wq);
	KUNIT_EXPECT_EQ(test, fixture->modeset_ret, 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->mode_state.valid));
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_GOOD);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(connector->connected));
}

static void hotplug_retrain_typec_crtc_off(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;

	hotplug_assign_crtc(test, fixture, true);
	fixture->connector.base.status = connector_status_connected;
	fixture->connector.connected = true;
	fixture->dcp.mode_state.valid = false;
	fixture->dcp.typec_crtc_off = true;
	fixture->dcp.fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_connected);
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_GOOD);
	KUNIT_EXPECT_EQ(test, fixture->dcp.hotplug_retrains, 0U);

	fixture->notifications = 0;
	fixture->detects = 0;
	fixture->dcp.fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp_hotplug(&fixture->connector.hotplug_wq);
	hotplug_expect_notification(test, connector_status_connected);
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_BAD);
	KUNIT_EXPECT_EQ(test, fixture->dcp.hotplug_retrains, 1U);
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

	hotplug_assign_crtc(test, fixture, true);
	fixture->connector.connected = true;
	WRITE_ONCE(fixture->dcp.mode_state.valid, false);
	dcp_route_failure_notify(&fixture->connector);
	flush_work(&fixture->connector.hotplug_wq);
	KUNIT_EXPECT_EQ(test, fixture->notifications, 1U);
	KUNIT_EXPECT_EQ(test, fixture->observed_link_status, (u64)DRM_MODE_LINK_STATUS_GOOD);
	KUNIT_EXPECT_EQ(test, fixture->dcp.hotplug_retrains, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&fixture->connector.hotplug_reasons), 0);
	KUNIT_EXPECT_FALSE(test, work_pending(&fixture->connector.hotplug_wq));
}

static void hotplug_coalesced_ready(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	unsigned int order;

	hotplug_assign_crtc(test, fixture, true);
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
	KUNIT_EXPECT_EQ(test, fixture->dcp.hotplug_retrains, 2U);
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

/* The J773s: HDMI on dcpext0, and dcpext1 and dcpext2 for the Type-C ports. */
struct hotplug_peer_pipes {
	struct apple_dcp dcp[3];
	struct apple_crtc crtc[3];
};

static void hotplug_peer_pipes_unlist(void *data)
{
	struct hotplug_peer_pipes *pipes = data;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pipes->crtc); i++)
		list_del(&pipes->crtc[i].base.head);
}

static struct hotplug_peer_pipes *hotplug_peer_pipes_init(struct kunit *test)
{
	struct hotplug_fixture *fixture = test->priv;
	struct hotplug_peer_pipes *pipes;
	unsigned int i;

	pipes = kunit_kzalloc(test, sizeof(*pipes), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pipes);
	for (i = 0; i < ARRAY_SIZE(pipes->dcp); i++) {
		struct apple_dcp *dcp = &pipes->dcp[i];
		struct platform_device *pdev;

		pdev = kunit_platform_device_alloc(test, "dcp-peer", PLATFORM_DEVID_AUTO);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
		KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, pdev), 0);
		platform_set_drvdata(pdev, dcp);
		dcp->dev = &pdev->dev;
		dcp->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
		dcp->hw.external_processor = true;
		dcp->active = true;
		dcp->peer_endpoint = i + 1;
		dcp->crtc = &pipes->crtc[i];
		pipes->crtc[i].dcp = pdev;
		pipes->crtc[i].base.dev = fixture->drm;
		list_add_tail(&pipes->crtc[i].base.head,
			      &fixture->drm->mode_config.crtc_list);
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, hotplug_peer_pipes_unlist,
							pipes), 0);
	return pipes;
}

/* The firmware asks for the pipes of a 7680x2160 display; the peer's endpoint. */
static u32 hotplug_peer_hints(struct kunit *test, struct apple_dcp *dcp)
{
	struct dcp_display_hints *hints, *reply;

	hints = kunit_kzalloc(test, sizeof(*hints), GFP_KERNEL);
	reply = kunit_kzalloc(test, sizeof(*reply), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hints);
	KUNIT_ASSERT_NOT_NULL(test, reply);
	hints->hints[0] = 1;
	put_unaligned_le32(7680, hints->hints + 0x38);
	put_unaligned_le32(2160, hints->hints + 0x3c);
	KUNIT_ASSERT_EQ(test, dcp_peer_hints_26_6(dcp, &dcp->dptxport[0], hints,
						  sizeof(*hints), reply, sizeof(*reply)), 0);
	if (!reply->extra_pipes)
		return 0;
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply->primary_id), dcp->peer_endpoint);
	return le32_to_cpu(reply->peer_id);
}

/* With every other pipe idle a wide display takes the lowest one as its peer. */
static void hotplug_peer_lowest_idle(struct kunit *test)
{
	struct hotplug_peer_pipes *pipes = hotplug_peer_pipes_init(test);

	KUNIT_EXPECT_EQ(test, hotplug_peer_hints(test, &pipes->dcp[0]), 2U);
	KUNIT_EXPECT_PTR_EQ(test, pipes->dcp[0].peer_reserved, &pipes->dcp[1]);
	KUNIT_EXPECT_PTR_EQ(test, pipes->dcp[1].peer_owner, &pipes->dcp[0]);
	KUNIT_EXPECT_NULL(test, pipes->dcp[2].peer_owner);
}

/*
 * A pipe that a Type-C display waiting for the DRM device to register is about
 * to take is no peer: the wide display on HDMI takes the next idle one.
 */
static void hotplug_peer_skips_awaited(struct kunit *test)
{
	struct hotplug_peer_pipes *pipes = hotplug_peer_pipes_init(test);

	WRITE_ONCE(pipes->dcp[1].typec_awaited, true);
	KUNIT_EXPECT_EQ(test, hotplug_peer_hints(test, &pipes->dcp[0]), 3U);
	KUNIT_EXPECT_PTR_EQ(test, pipes->dcp[0].peer_reserved, &pipes->dcp[2]);
	KUNIT_EXPECT_PTR_EQ(test, pipes->dcp[2].peer_owner, &pipes->dcp[0]);
	KUNIT_EXPECT_NULL(test, pipes->dcp[1].peer_owner);

	/* The reservation stays when the display has taken its pipe. */
	WRITE_ONCE(pipes->dcp[1].typec_awaited, false);
	KUNIT_EXPECT_EQ(test, hotplug_peer_hints(test, &pipes->dcp[0]), 3U);
	KUNIT_EXPECT_PTR_EQ(test, pipes->dcp[0].peer_reserved, &pipes->dcp[2]);
}

static struct kunit_case hotplug_test_cases[] = {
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
	KUNIT_CASE(hotplug_dp_before_modeset),
	KUNIT_CASE(hotplug_inactive_crtc),
	KUNIT_CASE(hotplug_hdmi_before_modeset),
	KUNIT_CASE(hotplug_hdmi_held_unplug),
	KUNIT_CASE(hotplug_retrain_typec_crtc_off),
	KUNIT_CASE(hotplug_unrouted),
	KUNIT_CASE(hotplug_forced_on),
	KUNIT_CASE(hotplug_forced_digital),
	KUNIT_CASE(hotplug_forced_off),
	KUNIT_CASE(hotplug_without_hpd),
	KUNIT_CASE(hotplug_peer_lowest_idle),
	KUNIT_CASE(hotplug_peer_skips_awaited),
	{ }
};

static struct kunit_suite hotplug_test_suite = {
	.name = "apple-display-hotplug",
	.init = hotplug_test_init,
	.test_cases = hotplug_test_cases,
};

kunit_test_suite(hotplug_test_suite);

MODULE_LICENSE("Dual MIT/GPL");
