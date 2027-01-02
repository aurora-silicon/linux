// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by apple_drv.c: how long a client's "notch" choice lasts, and the commit tail. */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/platform_device.h>

#include <drm/drm_kunit_helpers.h>

struct notch_client_test {
	struct apple_drm_private *apple;
	struct drm_connector *conn;
	struct platform_device pdev;
	struct apple_dcp dcp;
	/* What sysfs passes to the attribute. */
	struct device *kdev;
	/* Two clients, as drm_auth.c hands them to the driver. */
	struct drm_file a, b;
};

static void notch_client_test_noop(struct work_struct *work)
{
}

static struct notch_client_test *notch_client_test_new(struct kunit *test)
{
	struct apple_connector *con;
	struct notch_client_test *t;
	struct device *dev;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	t->apple = drm_kunit_helper_alloc_drm_device(test, dev, struct apple_drm_private, drm,
						     DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->apple);
	t->apple->drm.mode_config.funcs = &apple_mode_config_funcs;
	t->apple->drm.mode_config.helper_private = &apple_mode_config_helpers;
	INIT_WORK(&t->apple->notch_hotplug, notch_client_test_noop);

	/* A notched panel; its default is notch-free. */
	t->dcp.fw_compat = DCP_FIRMWARE_V_27_0;
	t->dcp.notch_rows = 64;
	spin_lock_init(&t->dcp.v27_idle_lock);
	INIT_DELAYED_WORK(&t->dcp.v27_idle_cache_work, notch_client_test_noop);
	platform_set_drvdata(&t->pdev, &t->dcp);

	/* Freed by appledrm_connector_cleanup(). */
	con = kzalloc_obj(*con);
	KUNIT_ASSERT_NOT_NULL(test, con);
	mutex_init(&con->bl_lock);
	INIT_WORK(&con->release_crtc_wq, notch_client_test_noop);
	INIT_WORK(&con->hotplug_wq, notch_client_test_noop);
	INIT_WORK(&con->bl_sync_wq, notch_client_test_noop);
	INIT_WORK(&con->bl_commit_wq, notch_client_test_noop);
	con->dcp = &t->pdev;
	t->conn = &con->base;
	KUNIT_ASSERT_EQ(test, drm_connector_init(&t->apple->drm, t->conn, &apple_connector_funcs,
						 DRM_MODE_CONNECTOR_eDP), 0);
	drm_connector_helper_add(t->conn, &apple_connector_helper_funcs);
	drm_mode_config_reset(&t->apple->drm);

	t->kdev = kunit_device_register(test, "notch-client");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->kdev);
	dev_set_drvdata(t->kdev, t->conn);
	return t;
}

/* drm_auth.c calls the driver with master_mutex held. */
static void notch_client_test_set(struct notch_client_test *t, struct drm_file *file,
				  bool new_master)
{
	guard(mutex)(&t->apple->drm.master_mutex);
	apple_drm_master_set(&t->apple->drm, file, new_master);
}

static void notch_client_test_drop(struct notch_client_test *t, struct drm_file *file)
{
	guard(mutex)(&t->apple->drm.master_mutex);
	apple_drm_master_drop(&t->apple->drm, file);
}

/* What the client that has the device is offered, and reads back. */
static void notch_client_test_expect(struct kunit *test, struct notch_client_test *t,
				     enum dcp_notch_policy notch, const char *when)
{
	KUNIT_EXPECT_EQ_MSG(test, t->dcp.notch_policy, notch, "%s", when);
	KUNIT_EXPECT_EQ_MSG(test, to_apple_connector_state(t->conn->state)->notch, notch,
			    "%s", when);
}

/*
 * A client that exits and one that hands the device over (a greeter, whose
 * file closes only after the session took it) look the same here: it drops
 * master, then another file becomes master for the first time.
 */
static void notch_choice_ends_with_client(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	KUNIT_ASSERT_EQ(test, apple_connector_commit_notch(t->conn, DCP_NOTCH_SHOWN), 0);
	notch_client_test_expect(test, t, DCP_NOTCH_SHOWN, "chosen");
	notch_client_test_drop(t, &t->a);

	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, DCP_NOTCH_HIDDEN, "next client");
}

/* A VT switch, to a text console and to another user's session. */
static void notch_choice_kept_over_vt_switch(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	KUNIT_ASSERT_EQ(test, apple_connector_commit_notch(t->conn, DCP_NOTCH_SHOWN), 0);
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, DCP_NOTCH_SHOWN, "back from the console");

	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, DCP_NOTCH_HIDDEN, "other session");
	notch_client_test_drop(t, &t->b);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, DCP_NOTCH_SHOWN, "back from the other session");
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, false);
	notch_client_test_expect(test, t, DCP_NOTCH_HIDDEN, "other session again");
}

/* A client can drop master before the tail of its last commit has run. */
static void notch_choice_kept_before_commit_tail(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	/* What a nonblocking commit leaves until then: the new state, the old policy. */
	to_apple_connector_state(t->conn->state)->notch = DCP_NOTCH_SHOWN;
	notch_client_test_drop(t, &t->a);
	t->dcp.notch_policy = DCP_NOTCH_SHOWN;

	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, DCP_NOTCH_HIDDEN, "other session");
	notch_client_test_drop(t, &t->b);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, DCP_NOTCH_SHOWN, "back from the other session");
}

/* A sysfs write is the user's choice, not a client's: it stays, either way. */
static void notch_sysfs_choice_outlives_client(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	KUNIT_ASSERT_EQ(test, notch_store(t->kdev, NULL, "shown", 5), 5);
	notch_client_test_expect(test, t, DCP_NOTCH_SHOWN, "written");
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, DCP_NOTCH_SHOWN, "next client");

	/* Over the choice of the client that has the device, too. */
	KUNIT_ASSERT_EQ(test, notch_store(t->kdev, NULL, "hidden", 6), 6);
	notch_client_test_drop(t, &t->b);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, DCP_NOTCH_HIDDEN, "after hidden");

	/* A client's choice that the user then writes becomes the default. */
	KUNIT_ASSERT_EQ(test, apple_connector_commit_notch(t->conn, DCP_NOTCH_SHOWN), 0);
	KUNIT_ASSERT_EQ(test, notch_store(t->kdev, NULL, "1", 1), 1);
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, false);
	notch_client_test_expect(test, t, DCP_NOTCH_SHOWN, "after the same value");
}

/* Changing notch policy (e.g. DRM master handoff) invalidates armed FW 27 idle cache. */
static void notch_change_invalidates_v27_idle(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	t->dcp.v27_idle_template_valid = true;
	t->dcp.v27_blm_valid = true;

	KUNIT_ASSERT_EQ(test, apple_connector_commit_notch(t->conn, DCP_NOTCH_SHOWN), 0);
	KUNIT_EXPECT_FALSE(test, t->dcp.v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, t->dcp.v27_blm_valid);

	/* Master handoff back to default notch policy also invalidates armed state. */
	t->dcp.v27_idle_template_valid = true;
	t->dcp.v27_blm_valid = true;
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, true);
	KUNIT_EXPECT_FALSE(test, t->dcp.v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, t->dcp.v27_blm_valid);
}

#if IS_ENABLED(CONFIG_DRM_APPLE_HDCP)
static bool commit_test_hdcp_after_hw_done;
static unsigned int commit_test_hdcp_commits;

static void commit_test_hdcp_commit(struct drm_atomic_commit *state)
{
	commit_test_hdcp_commits++;
	commit_test_hdcp_after_hw_done = completion_done(&state->fake_commit->hw_done);
}

/* The next commit may free the state once this one says the hardware is done. */
static void commit_tail_hdcp_before_hw_done(struct kunit *test)
{
	struct drm_crtc_commit *commit = kunit_kzalloc(test, sizeof(*commit), GFP_KERNEL);
	struct apple_atomic_state *state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	struct device *dev = drm_kunit_helper_alloc_device(test);
	struct apple_drm_private *apple;

	KUNIT_ASSERT_NOT_NULL(test, commit);
	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	apple = drm_kunit_helper_alloc_drm_device(test, dev, struct apple_drm_private, drm,
						  DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, apple);
	init_completion(&commit->hw_done);
	init_completion(&commit->flip_done);
	INIT_LIST_HEAD(&state->reservations);
	state->base.dev = &apple->drm;
	state->base.fake_commit = commit;

	commit_test_hdcp_commits = 0;
	kunit_activate_static_stub(test, dcp_hdcp_commit, commit_test_hdcp_commit);
	apple_atomic_commit_tail(&state->base);
	KUNIT_EXPECT_EQ(test, commit_test_hdcp_commits, 1);
	KUNIT_EXPECT_FALSE(test, commit_test_hdcp_after_hw_done);
	KUNIT_EXPECT_TRUE(test, completion_done(&commit->hw_done));
}
#endif

static void apple_crtc_test_pdev_unregister(void *data)
{
	platform_device_unregister(data);
}

static const struct drm_plane_funcs apple_crtc_test_plane_funcs = {
	.destroy = drm_plane_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

static const u32 apple_crtc_test_formats[] = { DRM_FORMAT_XRGB8888 };

/* CRTC owns a struct device reference on its DCP platform_device until cleanup. */
static void apple_crtc_cleanup_puts_dcp_ref(struct kunit *test)
{
	struct platform_device *pdev;
	struct device *dev;
	struct apple_drm_private *apple;
	struct drm_plane *plane1, *plane2;
	struct apple_crtc *crtc1, *crtc2;
	unsigned int base_refs;

	pdev = platform_device_register_simple("apple-crtc-dcp-ref-test",
					       PLATFORM_DEVID_NONE, NULL, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pdev));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_crtc_test_pdev_unregister,
						  pdev),
			0);

	plane1 = kunit_kzalloc(test, sizeof(*plane1), GFP_KERNEL);
	plane2 = kunit_kzalloc(test, sizeof(*plane2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, plane1);
	KUNIT_ASSERT_NOT_NULL(test, plane2);

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	apple = drm_kunit_helper_alloc_drm_device(test, dev, struct apple_drm_private, drm,
						  DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, apple);

	KUNIT_ASSERT_EQ(test,
			drm_universal_plane_init(&apple->drm, plane1, 0,
						 &apple_crtc_test_plane_funcs,
						 apple_crtc_test_formats,
						 ARRAY_SIZE(apple_crtc_test_formats),
						 NULL, DRM_PLANE_TYPE_PRIMARY, NULL),
			0);
	KUNIT_ASSERT_EQ(test,
			drm_universal_plane_init(&apple->drm, plane2, 0,
						 &apple_crtc_test_plane_funcs,
						 apple_crtc_test_formats,
						 ARRAY_SIZE(apple_crtc_test_formats),
						 NULL, DRM_PLANE_TYPE_PRIMARY, NULL),
			0);

	/* Freed by apple_crtc_cleanup(). */
	crtc1 = kzalloc_obj(*crtc1);
	KUNIT_ASSERT_NOT_NULL(test, crtc1);
	KUNIT_ASSERT_EQ(test,
			drm_crtc_init_with_planes(&apple->drm, &crtc1->base,
						  plane1, NULL,
						  &apple_crtc_funcs, NULL),
			0);

	base_refs = kref_read(&pdev->dev.kobj.kref);
	apple_crtc_set_dcp(crtc1, pdev);
	KUNIT_EXPECT_PTR_EQ(test, crtc1->dcp, pdev);
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), base_refs + 1);

	/* A CRTC whose dcp pointer is NULL must also clean up safely. */
	crtc2 = kzalloc_obj(*crtc2);
	KUNIT_ASSERT_NOT_NULL(test, crtc2);
	KUNIT_ASSERT_EQ(test,
			drm_crtc_init_with_planes(&apple->drm, &crtc2->base,
						  plane2, NULL,
						  &apple_crtc_funcs, NULL),
			0);

	apple_crtc_cleanup(&crtc2->base);
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), base_refs + 1);

	apple_crtc_cleanup(&crtc1->base);
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), base_refs);
}

static struct kunit_case notch_client_test_cases[] = {
	KUNIT_CASE(notch_choice_ends_with_client),
	KUNIT_CASE(notch_choice_kept_over_vt_switch),
	KUNIT_CASE(notch_choice_kept_before_commit_tail),
	KUNIT_CASE(notch_sysfs_choice_outlives_client),
	KUNIT_CASE(notch_change_invalidates_v27_idle),
	KUNIT_CASE(apple_crtc_cleanup_puts_dcp_ref),
#if IS_ENABLED(CONFIG_DRM_APPLE_HDCP)
	KUNIT_CASE(commit_tail_hdcp_before_hw_done),
#endif
	{}
};

static struct kunit_suite notch_client_test_suite = {
	.name = "apple-drm-notch-client",
	.test_cases = notch_client_test_cases,
};

kunit_test_suite(notch_client_test_suite);
