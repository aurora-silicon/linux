// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by apple_drv.c: the panel's geometries (dcp-notch.h), how long a
 * client's choice of one lasts, and the commit tail.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/platform_device.h>

#include <drm/drm_kunit_helpers.h>

#define TOP	BIT(DCP_EDGE_TOP)
#define BOTTOM	BIT(DCP_EDGE_BOTTOM)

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

	/* A notched panel with rounded bottom corners; it starts notch-free. */
	t->dcp.fw_compat = DCP_FIRMWARE_V_27_0;
	t->dcp.notch_rows = 96;
	t->dcp.bottom_rows = 54;
	t->dcp.hidden_policy = TOP;
	t->dcp.hidden_default = TOP;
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
				     u8 hidden, const char *when)
{
	KUNIT_EXPECT_EQ_MSG(test, t->dcp.hidden_policy, hidden, "%s", when);
	KUNIT_EXPECT_EQ_MSG(test, to_apple_connector_state(t->conn->state)->hidden, hidden,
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
	KUNIT_ASSERT_EQ(test, apple_connector_commit_hidden(t->conn, TOP, 0), 0);
	notch_client_test_expect(test, t, 0, "chosen");
	notch_client_test_drop(t, &t->a);

	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, TOP, "next client");
}

/* A VT switch, to a text console and to another user's session. */
static void notch_choice_kept_over_vt_switch(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	KUNIT_ASSERT_EQ(test, apple_connector_commit_hidden(t->conn, TOP, 0), 0);
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, 0, "back from the console");

	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, TOP, "other session");
	notch_client_test_drop(t, &t->b);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, 0, "back from the other session");
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, false);
	notch_client_test_expect(test, t, TOP, "other session again");
}

/* A client can drop master before the tail of its last commit has run. */
static void notch_choice_kept_before_commit_tail(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	/* What a nonblocking commit leaves until then: the new state, the old policy. */
	to_apple_connector_state(t->conn->state)->hidden = 0;
	notch_client_test_drop(t, &t->a);
	t->dcp.hidden_policy = 0;

	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, TOP, "other session");
	notch_client_test_drop(t, &t->b);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, 0, "back from the other session");
}

/* A sysfs write is the user's choice, not a client's: it stays, either way. */
static void notch_sysfs_choice_outlives_client(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	KUNIT_ASSERT_EQ(test, notch_store(t->kdev, NULL, "shown", 5), 5);
	notch_client_test_expect(test, t, 0, "written");
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, 0, "next client");

	/* Over the choice of the client that has the device, too. */
	KUNIT_ASSERT_EQ(test, notch_store(t->kdev, NULL, "hidden", 6), 6);
	notch_client_test_drop(t, &t->b);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, TOP, "after hidden");

	/* A client's choice that the user then writes becomes the default. */
	KUNIT_ASSERT_EQ(test, apple_connector_commit_hidden(t->conn, TOP, 0), 0);
	KUNIT_ASSERT_EQ(test, notch_store(t->kdev, NULL, "1", 1), 1);
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, false);
	notch_client_test_expect(test, t, 0, "after the same value");
}

/* Both files, in every order: each write changes its own edge, live and for later. */
static void notch_sysfs_edges_independent(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);
	char *buf = (char *)get_zeroed_page(GFP_KERNEL);

	/* sysfs_emit() wants a page. */
	KUNIT_ASSERT_NOT_NULL(test, buf);
	bottom_corners_show(t->kdev, NULL, buf);
	KUNIT_EXPECT_STREQ(test, buf, "shown\n");
	notch_show(t->kdev, NULL, buf);
	KUNIT_EXPECT_STREQ(test, buf, "hidden\n");
	free_page((unsigned long)buf);

	notch_client_test_set(t, &t->a, true);

	KUNIT_ASSERT_EQ(test, bottom_corners_store(t->kdev, NULL, "hidden", 6), 6);
	notch_client_test_expect(test, t, TOP | BOTTOM, "rectangle");
	KUNIT_ASSERT_EQ(test, notch_store(t->kdev, NULL, "shown", 5), 5);
	notch_client_test_expect(test, t, BOTTOM, "bottom only");
	KUNIT_ASSERT_EQ(test, bottom_corners_store(t->kdev, NULL, "on", 2), 2);
	notch_client_test_expect(test, t, 0, "full");
	KUNIT_ASSERT_EQ(test, notch_store(t->kdev, NULL, "0", 1), 1);
	notch_client_test_expect(test, t, TOP, "top only");
	KUNIT_ASSERT_EQ(test, bottom_corners_store(t->kdev, NULL, "n", 1), 1);
	notch_client_test_expect(test, t, TOP | BOTTOM, "rectangle again");
	KUNIT_EXPECT_EQ(test, bottom_corners_store(t->kdev, NULL, "maybe", 5), -EINVAL);
	notch_client_test_expect(test, t, TOP | BOTTOM, "after a bad word");

	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, TOP | BOTTOM, "next client");
}

/*
 * A client keeps only what it chose itself: the other edge follows a sysfs
 * write made while the client was away.
 */
static void notch_client_choice_is_per_edge(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	KUNIT_ASSERT_EQ(test, apple_connector_commit_hidden(t->conn, TOP, 0), 0);
	notch_client_test_drop(t, &t->a);
	KUNIT_ASSERT_EQ(test, bottom_corners_store(t->kdev, NULL, "hidden", 6), 6);
	notch_client_test_set(t, &t->a, false);
	notch_client_test_expect(test, t, BOTTOM, "own notch, new bottom");
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, true);
	notch_client_test_expect(test, t, TOP | BOTTOM, "other client");
}

/* The connector properties, as a compositor's atomic commit sets and reads them. */
static void notch_edge_properties(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);
	struct apple_connector_state *s;
	int geometry, edge, ret;
	u64 val;

	KUNIT_ASSERT_EQ(test, apple_connector_attach_edges(t->conn), 0);
	s = to_apple_connector_state(t->conn->state);
	for (geometry = 0; geometry < DCP_NR_GEOMETRIES; geometry++) {
		for (edge = 0; edge < DCP_NR_EDGES; edge++) {
			struct drm_property *prop = t->apple->edge_prop[edge];
			u64 want = geometry & BIT(edge) ? DCP_NOTCH_HIDDEN : DCP_NOTCH_SHOWN;

			KUNIT_ASSERT_NOT_NULL(test, prop);
			ret = apple_connector_atomic_set_property(t->conn, &s->base, prop, want);
			KUNIT_EXPECT_EQ(test, ret, 0);
			ret = apple_connector_atomic_get_property(t->conn, &s->base, prop, &val);
			KUNIT_EXPECT_EQ(test, ret, 0);
			KUNIT_EXPECT_EQ(test, val, want);
			ret = apple_connector_atomic_set_property(t->conn, &s->base, prop, 2);
			KUNIT_EXPECT_EQ(test, ret, -EINVAL);
		}
		KUNIT_EXPECT_EQ(test, s->hidden, geometry);
	}
}

/* No bottom property on a panel with square bottom corners, nor any on other pipes. */
static void notch_edges_follow_panel(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	t->dcp.bottom_rows = 0;
	KUNIT_ASSERT_EQ(test, apple_connector_attach_edges(t->conn), 0);
	KUNIT_EXPECT_NOT_NULL(test, t->apple->edge_prop[DCP_EDGE_TOP]);
	KUNIT_EXPECT_NULL(test, t->apple->edge_prop[DCP_EDGE_BOTTOM]);
	t->dcp.bottom_rows = 54;
	t->dcp.notch_rows = 0;
	KUNIT_EXPECT_EQ(test, dcp_hideable(&t->dcp), BOTTOM);
	t->dcp.fw_compat = DCP_FIRMWARE_V_14_7;
	KUNIT_EXPECT_EQ(test, dcp_hideable(&t->dcp), 0);
}

static void notch_bottom_rows(struct kunit *test)
{
	static const struct { u32 left, right, notch, rows; } cases[] = {
		{ 0, 0, 96, 0 },
		{ 62, 62, 96, 54 },	/* K114, K116 */
		{ 62, 0, 96, 54 },
		{ 0, 62, 0, 54 },
		{ 62, 62, 54, 56 },	/* not to be told apart from the notch */
		{ 1, 1, 0, 0 },		/* under half a pixel as it is */
		{ DCP_PANEL_MAX_CORNER_RADIUS + 1, 0, 0, 0 },
	};
	struct dcp_panel_corner_radius c = { .valid = true };
	u32 i, r;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		c.bottom_left = cases[i].left;
		c.bottom_right = cases[i].right;
		KUNIT_EXPECT_EQ_MSG(test, dcp_panel_bottom_rows(&c, cases[i].notch),
				    cases[i].rows, "case %u", i);
	}
	for (r = 1; r <= DCP_PANEL_MAX_CORNER_RADIUS; r++) {
		u32 rows;

		c.bottom_left = r;
		c.bottom_right = r;
		rows = dcp_panel_bottom_rows(&c, 0);
		KUNIT_EXPECT_EQ(test, rows % 2, 0);
		KUNIT_EXPECT_LE(test, rows, r + 1);
	}
	c.valid = false;
	KUNIT_EXPECT_EQ(test, dcp_panel_bottom_rows(&c, 0), 0);
}

/* K114s and K116s: every geometry of the panel's timing, and every pair of them. */
static void notch_geometries(struct kunit *test)
{
	static const struct { int w, h; } panels[] = { { 3024, 1986 }, { 3472, 2266 } };
	const struct dcp_edges edges = { .rows = { 96, 54 } };
	const struct dcp_edges square = { .rows = { 96, 0 } };
	u32 i, a, b;

	for (i = 0; i < ARRAY_SIZE(panels); i++) {
		struct drm_display_mode m[DCP_NR_GEOMETRIES] = { };
		struct drm_display_mode other;
		int h = panels[i].h;

		m[0] = (struct drm_display_mode){
			.clock = 800000, .hdisplay = panels[i].w,
			.hsync_start = panels[i].w + 8, .hsync_end = panels[i].w + 40,
			.htotal = panels[i].w + 80, .vdisplay = h, .vsync_start = h + 8,
			.vsync_end = h + 16, .vtotal = h + 60,
		};
		for (a = 1; a < DCP_NR_GEOMETRIES; a++) {
			m[a] = m[0];
			KUNIT_ASSERT_TRUE(test, dcp_notch_free_mode(&m[a], &edges, a));
			KUNIT_EXPECT_EQ(test, m[a].vdisplay,
					h - (a & TOP ? 96 : 0) - (a & BOTTOM ? 54 : 0));
			KUNIT_EXPECT_EQ(test, m[a].vdisplay % 2, 0);
			KUNIT_EXPECT_EQ(test, m[a].vtotal, m[0].vtotal);
			KUNIT_EXPECT_EQ(test, m[a].vsync_end, m[0].vsync_end);
			KUNIT_EXPECT_GE(test, m[a].vsync_start, m[a].vdisplay);
			KUNIT_EXPECT_EQ(test, dcp_notch_twin_of(&m[0], &m[a], &edges), a);
		}
		for (a = 0; a < DCP_NR_GEOMETRIES; a++) {
			KUNIT_EXPECT_EQ(test, dcp_notch_hidden(&m[a], h, &edges), a);
			KUNIT_EXPECT_EQ(test, dcp_notch_offset(&m[a], h, &edges),
					a & TOP ? 96 : 0);
			for (b = 0; b < DCP_NR_GEOMETRIES; b++)
				KUNIT_EXPECT_EQ_MSG(test,
						    dcp_notch_twins(&m[a], &m[b], &edges),
						    a != b, "%u and %u", a, b);
			/* Another rate is a mode set. */
			other = m[a];
			other.clock /= 2;
			KUNIT_EXPECT_FALSE(test, dcp_notch_twins(&m[0], &other, &edges));
			KUNIT_EXPECT_EQ(test, dcp_notch_twin_of(&m[0], &other, &edges), 0);
		}
		/* No room, or nothing there to hide. */
		other = m[0];
		other.vdisplay = 150;
		KUNIT_EXPECT_FALSE(test, dcp_notch_free_mode(&other, &edges, TOP | BOTTOM));
		KUNIT_EXPECT_EQ(test, other.vdisplay, 150);
		other = m[0];
		KUNIT_EXPECT_FALSE(test, dcp_notch_free_mode(&other, &square, BOTTOM));
	}
}

/* What a compositor and the console are offered under each policy. */
static void notch_offer(struct kunit *test)
{
	const struct dcp_edges edges = { .rows = { 96, 54 } };
	const u32 all = TOP | BOTTOM, rows = 1986;
	u32 p;

	for (p = 0; p < DCP_NR_GEOMETRIES; p++) {
		/* A client, unbounded or by what its geometry needs. */
		KUNIT_EXPECT_EQ(test, dcp_notch_effective(&edges, p, true, 0, rows), p);
		KUNIT_EXPECT_EQ(test, dcp_notch_effective(&edges, p, true, rows, rows), p);
		/* The console: without a client, and re-probing beside one. */
		KUNIT_EXPECT_EQ(test, dcp_notch_effective(&edges, p, false, 0, rows), all);
		KUNIT_EXPECT_EQ(test, dcp_notch_effective(&edges, p, true, rows - 150, rows),
				all);
	}
	/* Only what the panel has. */
	KUNIT_EXPECT_EQ(test, dcp_notch_effective(&(struct dcp_edges){ .rows = { 74, 0 } },
						  all, true, 0, 1964), TOP);
	KUNIT_EXPECT_EQ(test, dcp_notch_effective(&(struct dcp_edges){ }, all, false, 0, 1964), 0);

	/* The physical height follows; adj-height-mm is the notch-free one's. */
	KUNIT_EXPECT_EQ(test, dcp_notch_free_mm(199, 0, rows, &edges, 0), 199);
	KUNIT_EXPECT_EQ(test, dcp_notch_free_mm(199, 0, rows, &edges, TOP), 189);
	KUNIT_EXPECT_EQ(test, dcp_notch_free_mm(199, 188, rows, &edges, TOP), 188);
	KUNIT_EXPECT_EQ(test, dcp_notch_free_mm(199, 188, rows, &edges, BOTTOM), 194);
	KUNIT_EXPECT_EQ(test, dcp_notch_free_mm(199, 188, rows, &edges, all), 184);
}

/* Changing notch policy (e.g. DRM master handoff) invalidates armed FW 27 idle cache. */
static void notch_change_invalidates_v27_idle(struct kunit *test)
{
	struct notch_client_test *t = notch_client_test_new(test);

	notch_client_test_set(t, &t->a, true);
	t->dcp.v27_idle_template_valid = true;
	t->dcp.v27_blm_valid = true;

	KUNIT_ASSERT_EQ(test, apple_connector_commit_hidden(t->conn, TOP, 0), 0);
	KUNIT_EXPECT_FALSE(test, t->dcp.v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, t->dcp.v27_blm_valid);

	/* Master handoff back to default notch policy also invalidates armed state. */
	t->dcp.v27_idle_template_valid = true;
	t->dcp.v27_blm_valid = true;
	notch_client_test_drop(t, &t->a);
	notch_client_test_set(t, &t->b, true);
	KUNIT_EXPECT_FALSE(test, t->dcp.v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, t->dcp.v27_blm_valid);

	/* Hiding only the bottom edge also changes the cached geometry. */
	t->dcp.v27_idle_template_valid = true;
	t->dcp.v27_blm_valid = true;
	KUNIT_ASSERT_EQ(test, apple_connector_commit_hidden(t->conn, BOTTOM, BOTTOM), 0);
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
	KUNIT_CASE(notch_sysfs_edges_independent),
	KUNIT_CASE(notch_client_choice_is_per_edge),
	KUNIT_CASE(notch_edge_properties),
	KUNIT_CASE(notch_edges_follow_panel),
	KUNIT_CASE(notch_bottom_rows),
	KUNIT_CASE(notch_geometries),
	KUNIT_CASE(notch_offer),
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
