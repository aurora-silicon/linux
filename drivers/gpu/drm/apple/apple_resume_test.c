// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Ryan Murray */

#include <kunit/test.h>
#include <linux/module.h>

#include <drm/drm.h>
#include <drm/drm_atomic.h>
#include <drm/drm_client.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_modeset_helper_vtables.h>

#include "apple_resume.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

/* One pipe: a primary plane scanning a framebuffer out to one connector. */
struct resume_test {
	struct drm_device drm;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct drm_framebuffer fb;
	/* Whether the mode fixup admits the mode, as a current link would. */
	bool admissible;
	struct apple_drm_hold hold;
	/* Whether the last reset had the CRTC's lock. */
	bool reset_locked;
	unsigned int resets;
	/* The next allowed commit runs into a deadlock. */
	bool deadlock;
};

static struct resume_test *to_resume_test(struct drm_device *drm)
{
	return container_of(drm, struct resume_test, drm);
}

static bool resume_test_mode_fixup(struct drm_crtc *crtc,
				   const struct drm_display_mode *mode,
				   struct drm_display_mode *adjusted_mode)
{
	return to_resume_test(crtc->dev)->admissible;
}

static const struct drm_crtc_helper_funcs resume_test_crtc_helpers = {
	.mode_fixup = resume_test_mode_fixup,
};

/* Scanout itself is not under test; the plane helpers require an update. */
static void resume_test_plane_update(struct drm_plane *plane,
				     struct drm_atomic_commit *state)
{
}

static const struct drm_plane_helper_funcs resume_test_plane_helpers = {
	.atomic_update = resume_test_plane_update,
};

static const struct drm_connector_helper_funcs resume_test_connector_helpers = {
};

static void resume_test_connector_reset(struct drm_connector *connector)
{
	struct resume_test *priv = to_resume_test(connector->dev);

	priv->reset_locked = drm_modeset_is_locked(&priv->crtc->mutex);
	priv->resets++;
	drm_atomic_helper_connector_reset(connector);
}

static const struct drm_connector_funcs resume_test_connector_funcs = {
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.reset			= resume_test_connector_reset,
};

static void resume_test_fb_destroy(struct drm_framebuffer *fb)
{
	drm_framebuffer_cleanup(fb);
}

static const struct drm_framebuffer_funcs resume_test_fb_funcs = {
	.destroy = resume_test_fb_destroy,
};

static void resume_test_teardown(void *data)
{
	struct resume_test *priv = data;

	/* Release the scanout reference before the device goes away. */
	drm_atomic_helper_shutdown(&priv->drm);
	drm_framebuffer_put(&priv->fb);
}

/* Finish the acquire context before an assertion can abort the KUnit thread. */
static int resume_test_commit(struct resume_test *priv,
			      struct drm_display_mode *mode, bool active)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_connector_state *conn_state;
	struct drm_plane_state *plane_state;
	struct drm_crtc_state *crtc_state;
	struct drm_atomic_commit *state;
	int ret;

	drm_modeset_acquire_init(&ctx, 0);
retry:
	state = drm_atomic_commit_alloc(&priv->drm);
	if (!state) {
		ret = -ENOMEM;
		goto out;
	}
	state->acquire_ctx = &ctx;
	crtc_state = drm_atomic_get_crtc_state(state, priv->crtc);
	if (IS_ERR(crtc_state)) {
		ret = PTR_ERR(crtc_state);
		goto put;
	}
	crtc_state->active = active;
	if (mode) {
		conn_state = drm_atomic_get_connector_state(state, &priv->connector);
		if (IS_ERR(conn_state)) {
			ret = PTR_ERR(conn_state);
			goto put;
		}
		plane_state = drm_atomic_get_plane_state(state, priv->plane);
		if (IS_ERR(plane_state)) {
			ret = PTR_ERR(plane_state);
			goto put;
		}
		ret = drm_atomic_set_crtc_for_connector(conn_state, priv->crtc) ?:
		      drm_atomic_set_mode_for_crtc(crtc_state, mode) ?:
		      drm_atomic_set_crtc_for_plane(plane_state, priv->crtc);
		if (ret)
			goto put;
		drm_atomic_set_fb_for_plane(plane_state, &priv->fb);
		plane_state->crtc_w = 1920;
		plane_state->crtc_h = 1080;
		plane_state->src_w = 1920 << 16;
		plane_state->src_h = 1080 << 16;
	}
	ret = drm_atomic_commit(state);
put:
	drm_atomic_commit_put(state);
	if (ret == -EDEADLK) {
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}
out:
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

static struct resume_test *resume_test_init(struct kunit *test)
{
	struct drm_display_mode *mode;
	struct resume_test *priv;
	struct drm_device *drm;
	struct device *dev;
	int ret;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	priv = drm_kunit_helper_alloc_drm_device(test, dev, struct resume_test, drm,
						 DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);
	drm = &priv->drm;
	priv->admissible = true;

	priv->plane = drm_kunit_helper_create_primary_plane(test, drm, NULL,
							    &resume_test_plane_helpers,
							    NULL, 0, NULL);
	priv->crtc = drm_kunit_helper_create_crtc(test, drm, priv->plane, NULL, NULL,
						  &resume_test_crtc_helpers);
	ret = drmm_encoder_init(drm, &priv->encoder, NULL, DRM_MODE_ENCODER_TMDS, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	priv->encoder.possible_crtcs = drm_crtc_mask(priv->crtc);
	ret = drmm_connector_init(drm, &priv->connector, &resume_test_connector_funcs,
				  DRM_MODE_CONNECTOR_USB, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drm_connector_helper_add(&priv->connector, &resume_test_connector_helpers);
	ret = drm_connector_attach_encoder(&priv->connector, &priv->encoder);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drm_mode_config_reset(drm);

	priv->fb.dev = drm;
	priv->fb.format = drm_format_info(DRM_FORMAT_XRGB8888);
	priv->fb.width = 1920;
	priv->fb.height = 1080;
	priv->fb.pitches[0] = 1920 * 4;
	priv->fb.modifier = DRM_FORMAT_MOD_LINEAR;
	ret = drm_framebuffer_init(drm, &priv->fb, &resume_test_fb_funcs);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kunit_add_action_or_reset(test, resume_test_teardown, priv);
	KUNIT_ASSERT_EQ(test, ret, 0);

	mode = drm_kunit_display_mode_from_cea_vic(test, drm, 16);
	KUNIT_ASSERT_NOT_NULL(test, mode);

	ret = resume_test_commit(priv, mode, true);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_TRUE(test, priv->crtc->state->active);

	return priv;
}

/* The failure the stale CRTC filter exists for: one bad mode fails resume. */
static void resume_stale_mode_fails_unfiltered_test(struct kunit *test)
{
	struct resume_test *priv = resume_test_init(test);

	KUNIT_ASSERT_EQ(test, drm_mode_config_helper_suspend(&priv->drm), 0);
	priv->admissible = false;
	KUNIT_EXPECT_EQ(test, drm_mode_config_helper_resume(&priv->drm), -EINVAL);
	KUNIT_EXPECT_FALSE(test, priv->crtc->state->enable);
}

static void resume_stale_crtc_disabled_test(struct kunit *test)
{
	struct resume_test *priv = resume_test_init(test);
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	struct drm_atomic_commit *state;

	KUNIT_ASSERT_EQ(test, drm_mode_config_helper_suspend(&priv->drm), 0);
	priv->admissible = false;
	state = priv->drm.mode_config.suspend_state;
	/* The caller tells userspace about the CRTC it had and lost. */
	KUNIT_EXPECT_EQ(test, apple_drm_drop_stale_crtcs(state), drm_crtc_mask(priv->crtc));

	/* The resume check warns about an encoder routed without a CRTC. */
	conn_state = drm_atomic_get_new_connector_state(state, &priv->connector);
	crtc_state = drm_atomic_get_new_crtc_state(state, priv->crtc);
	KUNIT_ASSERT_NOT_NULL(test, conn_state);
	KUNIT_ASSERT_NOT_NULL(test, crtc_state);
	KUNIT_EXPECT_NULL(test, conn_state->best_encoder);
	KUNIT_EXPECT_EQ(test, crtc_state->encoder_mask, 0U);

	KUNIT_EXPECT_EQ(test, drm_mode_config_helper_resume(&priv->drm), 0);

	KUNIT_EXPECT_FALSE(test, priv->crtc->state->enable);
	KUNIT_EXPECT_FALSE(test, priv->crtc->state->active);
	KUNIT_EXPECT_EQ(test, priv->crtc->state->plane_mask, 0U);
	KUNIT_EXPECT_EQ(test, priv->crtc->state->connector_mask, 0U);
	KUNIT_EXPECT_NULL(test, priv->plane->state->crtc);
	KUNIT_EXPECT_NULL(test, priv->plane->state->fb);
	KUNIT_EXPECT_NULL(test, priv->connector.state->crtc);
	/* Userspace must modeset again rather than flip onto a dead CRTC. */
	KUNIT_EXPECT_EQ(test, priv->connector.state->link_status,
			DRM_LINK_STATUS_BAD);
	/* Only the creator's reference is left: the saved scanout was dropped. */
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&priv->fb), 1U);
}

static void resume_admissible_crtc_restored_test(struct kunit *test)
{
	struct resume_test *priv = resume_test_init(test);

	KUNIT_ASSERT_EQ(test, drm_mode_config_helper_suspend(&priv->drm), 0);
	KUNIT_EXPECT_EQ(test, apple_drm_drop_stale_crtcs(priv->drm.mode_config.suspend_state),
			0U);
	KUNIT_EXPECT_EQ(test, drm_mode_config_helper_resume(&priv->drm), 0);

	KUNIT_EXPECT_TRUE(test, priv->crtc->state->enable);
	KUNIT_EXPECT_TRUE(test, priv->crtc->state->active);
	KUNIT_EXPECT_PTR_EQ(test, priv->plane->state->crtc, priv->crtc);
	KUNIT_EXPECT_PTR_EQ(test, priv->plane->state->fb, &priv->fb);
	KUNIT_EXPECT_PTR_EQ(test, priv->connector.state->crtc, priv->crtc);
	KUNIT_EXPECT_EQ(test, priv->connector.state->link_status,
			DRM_LINK_STATUS_GOOD);
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&priv->fb), 2U);
}

/* A DPMS-off CRTC keeps its mode, so it is checked like an active one. */
static void resume_stale_dpms_off_crtc_disabled_test(struct kunit *test)
{
	struct resume_test *priv = resume_test_init(test);

	KUNIT_ASSERT_EQ(test, resume_test_commit(priv, NULL, false), 0);

	KUNIT_ASSERT_EQ(test, drm_mode_config_helper_suspend(&priv->drm), 0);
	priv->admissible = false;
	KUNIT_EXPECT_EQ(test, apple_drm_drop_stale_crtcs(priv->drm.mode_config.suspend_state),
			drm_crtc_mask(priv->crtc));
	KUNIT_EXPECT_EQ(test, drm_mode_config_helper_resume(&priv->drm), 0);
	KUNIT_EXPECT_FALSE(test, priv->crtc->state->enable);
	KUNIT_EXPECT_NULL(test, priv->connector.state->crtc);
	KUNIT_EXPECT_EQ(test, priv->connector.state->link_status,
			DRM_LINK_STATUS_BAD);
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&priv->fb), 1U);
}

/* What waits for the outputs after hibernation: KMS, not rendering or its sync objects. */
static void resume_held_ioctls_test(struct kunit *test)
{
	static const unsigned int held[] = {
		DRM_IOCTL_MODE_GETRESOURCES, DRM_IOCTL_MODE_GETCRTC, DRM_IOCTL_MODE_SETCRTC,
		DRM_IOCTL_MODE_CURSOR, DRM_IOCTL_MODE_RMFB, DRM_IOCTL_MODE_PAGE_FLIP,
		DRM_IOCTL_MODE_DIRTYFB, DRM_IOCTL_MODE_OBJ_SETPROPERTY,
		DRM_IOCTL_MODE_ATOMIC, DRM_IOCTL_MODE_CREATEPROPBLOB,
		DRM_IOCTL_MODE_CREATE_LEASE, DRM_IOCTL_MODE_REVOKE_LEASE,
		DRM_IOCTL_MODE_GETFB2, DRM_IOCTL_MODE_CLOSEFB,
		DRM_IOCTL_SET_MASTER, DRM_IOCTL_WAIT_VBLANK,
		DRM_IOCTL_CRTC_GET_SEQUENCE, DRM_IOCTL_CRTC_QUEUE_SEQUENCE,
	};
	static const unsigned int free[] = {
		DRM_IOCTL_VERSION, DRM_IOCTL_DROP_MASTER,
		DRM_IOCTL_GEM_CLOSE, DRM_IOCTL_PRIME_FD_TO_HANDLE,
		DRM_IOCTL_SYNCOBJ_CREATE, DRM_IOCTL_SYNCOBJ_WAIT, DRM_IOCTL_SYNCOBJ_SIGNAL,
		DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL,
		DRM_IOCTL_SYNCOBJ_EVENTFD,
	};

	for (int i = 0; i < ARRAY_SIZE(held); i++)
		KUNIT_EXPECT_TRUE_MSG(test, apple_drm_ioctl_uses_kms(DRM_IOCTL_NR(held[i])),
				      "%#x", held[i]);
	for (int i = 0; i < ARRAY_SIZE(free); i++)
		KUNIT_EXPECT_FALSE_MSG(test, apple_drm_ioctl_uses_kms(DRM_IOCTL_NR(free[i])),
				       "%#x", free[i]);
}

static int resume_test_held_check(struct drm_device *drm, struct drm_atomic_commit *state)
{
	struct resume_test *priv = to_resume_test(drm);
	int ret = apple_drm_hold_check(&priv->hold, state);

	if (!ret && priv->deadlock) {
		priv->deadlock = false;
		state->acquire_ctx->contended = &priv->crtc->mutex;
#ifdef DEBUG_WW_MUTEXES
		state->acquire_ctx->ww_ctx.contending_lock = &priv->crtc->mutex.mutex;
#endif
		return -EDEADLK;
	}
	return ret ?: drm_atomic_helper_check(drm, state);
}

static const struct drm_mode_config_funcs resume_test_held_funcs = {
	.atomic_check	= resume_test_held_check,
	.atomic_commit	= drm_atomic_helper_commit,
};

struct resume_test_client {
	struct drm_client_dev base;
	/* Of a commit in .resume: what the console draws then must not be refused. */
	int resume_commit;
	unsigned int hotplugs;
};

static int resume_test_client_resume(struct drm_client_dev *client)
{
	struct resume_test_client *c = container_of(client, struct resume_test_client, base);

	c->resume_commit = resume_test_commit(to_resume_test(client->dev), NULL, false);
	return 0;
}

static int resume_test_client_hotplug(struct drm_client_dev *client)
{
	container_of(client, struct resume_test_client, base)->hotplugs++;
	return 0;
}

static const struct drm_client_funcs resume_test_client_funcs = {
	.resume = resume_test_client_resume,
	.hotplug = resume_test_client_hotplug,
};

/* The console commits without an ioctl: refused until the outputs are back. */
static void resume_held_commit_refused_test(struct kunit *test)
{
	struct resume_test *priv = resume_test_init(test);
	struct resume_test_client client = {
		.base = { .dev = &priv->drm, .name = "test", .funcs = &resume_test_client_funcs },
		.resume_commit = -EINPROGRESS,
	};

	init_waitqueue_head(&priv->hold.wq);
	priv->drm.mode_config.funcs = &resume_test_held_funcs;
	list_add(&client.base.list, &priv->drm.clientlist);
	KUNIT_ASSERT_EQ(test, drm_mode_config_helper_suspend(&priv->drm), 0);
	apple_drm_hold_set(&priv->hold, &priv->drm, true);

	KUNIT_EXPECT_EQ(test, resume_test_commit(priv, NULL, false), -EBUSY);
	KUNIT_EXPECT_TRUE(test, priv->hold.refused);

	/* The resume's own commit passes, and its reset excludes the console. */
	priv->reset_locked = false;
	KUNIT_EXPECT_EQ(test, apple_drm_resume_held(&priv->hold, &priv->drm), 0);
	KUNIT_EXPECT_TRUE(test, priv->reset_locked);
	KUNIT_EXPECT_NULL(test, priv->drm.mode_config.suspend_state);
	KUNIT_EXPECT_TRUE(test, priv->crtc->state->active);
	KUNIT_EXPECT_PTR_EQ(test, priv->plane->state->fb, &priv->fb);
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&priv->fb), 2U);
	KUNIT_EXPECT_EQ(test, resume_test_commit(priv, NULL, false), -EBUSY);
	/* Without DRM_CLIENT there is no console to suspend, resume or tell. */
	KUNIT_EXPECT_EQ(test, client.base.suspended, IS_ENABLED(CONFIG_DRM_CLIENT));

	/* The console is resumed, and told of the refusal, after the hold. */
	apple_drm_hold_set(&priv->hold, &priv->drm, false);
	KUNIT_EXPECT_FALSE(test, priv->hold.refused);
	if (IS_ENABLED(CONFIG_DRM_CLIENT)) {
		KUNIT_EXPECT_FALSE(test, client.base.suspended);
		KUNIT_EXPECT_EQ(test, client.resume_commit, 0);
		KUNIT_EXPECT_EQ(test, client.hotplugs, 1U);
		KUNIT_EXPECT_FALSE(test, priv->crtc->state->active);
	}
	list_del(&client.base.list);
}

/* The resume's commit is tried again after a deadlock, without another reset. */
static void resume_held_deadlock_test(struct kunit *test)
{
	struct resume_test *priv = resume_test_init(test);

	init_waitqueue_head(&priv->hold.wq);
	priv->drm.mode_config.funcs = &resume_test_held_funcs;
	KUNIT_ASSERT_EQ(test, drm_mode_config_helper_suspend(&priv->drm), 0);
	apple_drm_hold_set(&priv->hold, &priv->drm, true);

	priv->resets = 0;
	priv->deadlock = true;
	KUNIT_EXPECT_EQ(test, apple_drm_resume_held(&priv->hold, &priv->drm), 0);
	KUNIT_EXPECT_FALSE(test, priv->deadlock);
	KUNIT_EXPECT_EQ(test, priv->resets, 1U);
	KUNIT_EXPECT_FALSE(test, priv->hold.refused);
	KUNIT_EXPECT_NULL(test, priv->drm.mode_config.suspend_state);
	KUNIT_EXPECT_TRUE(test, priv->crtc->state->active);
	apple_drm_hold_set(&priv->hold, &priv->drm, false);
}

/* A resume that kept its state commits it itself (dcp_t6041_recommit_planes()). */
static void resume_held_owner_commits_test(struct kunit *test)
{
	struct resume_test *priv = resume_test_init(test);

	init_waitqueue_head(&priv->hold.wq);
	priv->drm.mode_config.funcs = &resume_test_held_funcs;
	KUNIT_ASSERT_NULL(test, priv->drm.mode_config.suspend_state);
	apple_drm_hold_set(&priv->hold, &priv->drm, true);
	KUNIT_EXPECT_EQ(test, resume_test_commit(priv, NULL, false), -EBUSY);

	priv->hold.owner = current;
	priv->hold.refused = false;
	KUNIT_EXPECT_EQ(test, resume_test_commit(priv, NULL, false), 0);
	KUNIT_EXPECT_FALSE(test, priv->hold.refused);

	priv->hold.owner = NULL;
	KUNIT_EXPECT_EQ(test, resume_test_commit(priv, NULL, false), -EBUSY);
	apple_drm_hold_set(&priv->hold, &priv->drm, false);
}

struct resume_test_close {
	struct work_struct work;
	struct completion started;
	struct completion done;
	struct resume_test *priv;
};

static void resume_test_close_work(struct work_struct *work)
{
	struct resume_test_close *close = container_of(work, struct resume_test_close, work);

	complete(&close->started);
	apple_drm_hold_wait_close(&close->priv->hold);
	/* What drm_release() does with a framebuffer the program leaves behind. */
	resume_test_commit(close->priv, NULL, false);
	complete(&close->done);
}

/* A close commits as well: it waits, and what it removes stays removed. */
static void resume_held_close_waits_test(struct kunit *test)
{
	struct resume_test *priv = resume_test_init(test);
	struct resume_test_close close = { .priv = priv };

	init_waitqueue_head(&priv->hold.wq);
	init_completion(&close.started);
	init_completion(&close.done);
	INIT_WORK_ONSTACK(&close.work, resume_test_close_work);
	priv->drm.mode_config.funcs = &resume_test_held_funcs;
	KUNIT_ASSERT_EQ(test, drm_mode_config_helper_suspend(&priv->drm), 0);
	apple_drm_hold_set(&priv->hold, &priv->drm, true);

	schedule_work(&close.work);
	wait_for_completion(&close.started);
	KUNIT_EXPECT_EQ(test, apple_drm_resume_held(&priv->hold, &priv->drm), 0);
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&close.done, HZ / 10), 0UL);
	KUNIT_EXPECT_TRUE(test, priv->crtc->state->active);
	KUNIT_EXPECT_FALSE(test, priv->hold.refused);

	apple_drm_hold_set(&priv->hold, &priv->drm, false);
	flush_work(&close.work);
	destroy_work_on_stack(&close.work);
	KUNIT_EXPECT_FALSE(test, priv->crtc->state->active);
}

static struct kunit_case resume_cases[] = {
	KUNIT_CASE(resume_held_commit_refused_test),
	KUNIT_CASE(resume_held_deadlock_test),
	KUNIT_CASE(resume_held_owner_commits_test),
	KUNIT_CASE(resume_held_close_waits_test),
	KUNIT_CASE(resume_held_ioctls_test),
	KUNIT_CASE(resume_stale_mode_fails_unfiltered_test),
	KUNIT_CASE(resume_stale_crtc_disabled_test),
	KUNIT_CASE(resume_admissible_crtc_restored_test),
	KUNIT_CASE(resume_stale_dpms_off_crtc_disabled_test),
	{}
};

static struct kunit_suite resume_suite = {
	.name = "apple-drm-resume",
	.test_cases = resume_cases,
};

kunit_test_suite(resume_suite);
