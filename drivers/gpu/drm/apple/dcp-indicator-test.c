// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Behaviour of the software camera indicator state, and the dot it draws. The
 * same file builds as a KUnit suite in the kernel and as a plain program
 * (-DDCP_IND_USERSPACE):
 *   gcc -DDCP_IND_USERSPACE -I. -o ind-test dcp-indicator-test.c && ./ind-test
 */
#ifdef DCP_IND_USERSPACE
#include "tests/kunit-shim.h"
#else
#include <kunit/test.h>
#include <linux/module.h>
#endif

#include "dcp-indicator.h"
#include "dcp-privacy-render.h"

static void indicator_starts_off(struct kunit *test)
{
	struct dcp_indicator ind = {};

	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_OFF);
}

/* Confirmed only after a present that carried the dot, never before. */
static void indicator_confirmed_only_after_present(struct kunit *test)
{
	struct dcp_indicator ind = {};

	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_PENDING);
	/* A present without the dot decides nothing. */
	dcp_ind_present_done(&ind, false);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_PENDING);
	dcp_ind_present_done(&ind, true);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_LIT);
}

/* Presents never start an indicator that nobody asked for. */
static void indicator_idle_ignores_presents(struct kunit *test)
{
	struct dcp_indicator ind = {};

	dcp_ind_present_done(&ind, true);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_OFF);
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	dcp_ind_present_done(&ind, true);
	dcp_ind_end(&ind);
	dcp_ind_present_done(&ind, true);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_OFF);
}

/* One owner at a time; ending frees it for the next stream. */
static void indicator_single_owner(struct kunit *test)
{
	struct dcp_indicator ind = {};

	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	dcp_ind_present_done(&ind, true);
	KUNIT_EXPECT_EQ(test, dcp_ind_begin(&ind), -EBUSY);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_LIT);
	dcp_ind_end(&ind);
	KUNIT_EXPECT_EQ(test, dcp_ind_begin(&ind), 0);
}

/*
 * A DRM unbind drops the plane while the camera may still stream: the request
 * is kept and asked for again. A request that was ended, or never made, is not.
 */
static void indicator_resumes_only_a_kept_request(struct kunit *test)
{
	struct dcp_indicator ind = {};

	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	/* On the panel or pending, nothing to resume. */
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
	dcp_ind_present_done(&ind, true);
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
	dcp_ind_suspend(&ind);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_OFF);
	KUNIT_EXPECT_TRUE(test, dcp_ind_wants_resume(&ind));
	/* Asking again is a new request, and a stop ends it for good. */
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
	dcp_ind_end(&ind);
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
	dcp_ind_suspend(&ind);
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
}

/* Stands in for the DRM commit and the work queue; the test drives the retry by hand. */
struct fake_drm {
	int results[4];
	int commits, queued;
	bool last_on, last_wait;
};

static int fake_commit(void *ctx, bool on, bool wait)
{
	struct fake_drm *d = ctx;

	d->last_on = on;
	d->last_wait = wait;
	return d->results[d->commits++];
}

static void fake_queue(void *ctx)
{
	((struct fake_drm *)ctx)->queued++;
}

static const struct dcp_ind_ops fake_ops = { fake_commit, fake_queue };

/* A refused nonblocking commit gets one work item, even if the work item fails. */
static void indicator_refused_commit_is_retried(struct kunit *test)
{
	struct dcp_indicator ind = {};
	struct fake_drm d = { .results = { -EBUSY, -EBUSY, 0 } };

	/* Off: the dot must still come off. */
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	dcp_ind_end(&ind);
	KUNIT_EXPECT_EQ(test, dcp_ind_apply(&ind, false, &fake_ops, &d), 0);
	KUNIT_EXPECT_FALSE(test, d.last_wait);
	KUNIT_EXPECT_EQ(test, d.queued, 1);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), -EBUSY);
	KUNIT_EXPECT_TRUE(test, d.last_wait);
	KUNIT_EXPECT_EQ(test, d.queued, 1);
	KUNIT_EXPECT_FALSE(test, d.last_on);
	KUNIT_EXPECT_EQ(test, d.commits, 2);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.commits, 2);
	KUNIT_EXPECT_EQ(test, d.queued, 1);

	/* On: the request stands, so the dot is asked for again. */
	d = (struct fake_drm){ .results = { -EBUSY, 0 } };
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_EQ(test, dcp_ind_apply(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.queued, 1);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_TRUE(test, d.last_on);
	KUNIT_EXPECT_EQ(test, d.commits, 2);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.commits, 2);
}

static void indicator_retry_ends_with_the_request(struct kunit *test)
{
	struct dcp_indicator ind = {};
	struct fake_drm d = { .results = { -EBUSY, -EIO, 0 } };

	/* Any other error is final, and ends the retry. */
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_EQ(test, dcp_ind_apply(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), -EIO);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.commits, 2);

	/* A request that ends (stopped, withdrawn) takes its on retry with it. */
	d = (struct fake_drm){ .results = { -EBUSY, 0 } };
	dcp_ind_end(&ind);
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_EQ(test, dcp_ind_apply(&ind, true, &fake_ops, &d), 0);
	dcp_ind_end(&ind);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.commits, 1);

	/* A new request supersedes an off retry; losing the plane drops any retry. */
	d = (struct fake_drm){ .results = { -EBUSY, -EBUSY, 0 } };
	KUNIT_EXPECT_EQ(test, dcp_ind_apply(&ind, false, &fake_ops, &d), 0);
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.commits, 1);
	KUNIT_EXPECT_EQ(test, dcp_ind_apply(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, false, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.commits, 2);
	dcp_ind_suspend(&ind);
	KUNIT_EXPECT_EQ(test, dcp_ind_retry(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.commits, 2);
}

/*
 * Userspace never gets the reserved plane: a clear is put back, anything else
 * is refused so a compositor sees it in its TEST_ONLY commit and falls back.
 * Arguments: reserved, kernel commit, unchanged, CRTC going off, has fb,
 * has crtc, own fb.
 */
static void indicator_plane_reservation(struct kunit *test)
{
	/* An ordinary plane is never touched. */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_policy(false, false, false, false, true, true, false),
			DCP_IND_PLANE_PASS);
	/* The kernel's own commit may do anything. */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_policy(true, true, false, false, true, true, false),
			DCP_IND_PLANE_PASS);
	/* Userspace: carried unchanged, or disabled with its CRTC, is left alone. */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_policy(true, false, true, false, true, true, false),
			DCP_IND_PLANE_PASS);
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_policy(true, false, false, true, false, false, false),
			DCP_IND_PLANE_PASS);
	/* A blind clear of every plane (console restore) still succeeds, undone. */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_policy(true, false, false, false, false, false, false),
			DCP_IND_PLANE_RESTORE);
	/*
	 * The kernel's own framebuffer, saved by suspend and committed back by
	 * resume, is not userspace: it must not fail the resume. It is undone.
	 */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_policy(true, false, false, false, true, true, true),
			DCP_IND_PLANE_RESTORE);
	/* Any other userspace assignment (own fb, a move, a property) is refused. */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_policy(true, false, false, false, true, true, false),
			DCP_IND_PLANE_REJECT);
	/* An fb without a CRTC is no clear: it is refused, never put back. */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_policy(true, false, false, false, true, false, false),
			DCP_IND_PLANE_REJECT);
}

/*
 * The panel is not ready (suspended, or the CRTC not yet active): a request made
 * then is kept and asked for again when the display resumes, not dropped.
 */
static void indicator_survives_a_display_that_is_not_ready(struct kunit *test)
{
	struct dcp_indicator ind = {};
	struct fake_drm d = { .results = { -ENODEV, -ENODEV } };

	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_EQ(test, dcp_ind_apply(&ind, true, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_OFF);
	KUNIT_EXPECT_TRUE(test, ind.wanted);
	KUNIT_EXPECT_TRUE(test, dcp_ind_wants_resume(&ind));
	KUNIT_EXPECT_EQ(test, d.queued, 0);

	/* Nothing to take off a panel that is not lit. */
	dcp_ind_end(&ind);
	KUNIT_EXPECT_EQ(test, dcp_ind_apply(&ind, false, &fake_ops, &d), 0);
	KUNIT_EXPECT_EQ(test, d.queued, 0);
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
}

/*
 * Lit when the system suspends: resume puts the plane back disabled, so the
 * display resuming makes the dot OFF again and the kept request asks anew.
 */
static void indicator_lit_across_suspend_asks_again(struct kunit *test)
{
	struct dcp_indicator ind = {};

	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	dcp_ind_present_done(&ind, true);
	KUNIT_ASSERT_EQ(test, ind.state, DCP_IND_LIT);
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
	/* A request that got its dot on the plane after the resume commit keeps it. */
	dcp_ind_display_resumed(&ind, false);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_LIT);
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
	/* The plane came back dark. */
	dcp_ind_display_resumed(&ind, true);
	KUNIT_EXPECT_TRUE(test, dcp_ind_wants_resume(&ind));
	/* Stopped during the suspend: nothing to ask for. */
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	dcp_ind_end(&ind);
	dcp_ind_display_resumed(&ind, true);
	KUNIT_EXPECT_FALSE(test, dcp_ind_wants_resume(&ind));
}

/*
 * The arguments plane.c hands the policy, gathered from the old and new plane
 * state: what counts as unchanged, as a clear, as the CRTC going off, and as
 * the kernel's own framebuffer.
 */
static void indicator_plane_check_reads_the_plane_state(struct kunit *test)
{
	static const struct drm_framebuffer_funcs own_funcs, user_funcs;
	struct drm_framebuffer own = { .funcs = &own_funcs }, other_own = { .funcs = &own_funcs };
	struct drm_framebuffer user = { .funcs = &user_funcs };
	struct drm_crtc *crtc = (struct drm_crtc *)&user_funcs;
	struct drm_plane_state old = { .fb = &own, .crtc = crtc, .src_w = 16 << 16, .crtc_w = 16,
				       .alpha = 0xffff }, new = old;
	struct drm_crtc_state active = { .active = true }, off = { .active = false };

	/* Carried unchanged. */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_PASS);
	/* The kernel's own commit. */
	new.fb = &user;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, true, &own_funcs),
			DCP_IND_PLANE_PASS);
	/* A userspace fb on the plane is refused, with or without the kernel's funcs mixed up. */
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_REJECT);
	/* The kernel's fb committed back by resume. */
	new.fb = &other_own;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	/* Any other field changed is not "unchanged": the kernel's fb is put back. */
	new = old;
	new.alpha = 0x8000;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.crtc_x = 5;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	/* Every compared field counts. */
	new = old;
	new.src_x++;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.src_y++;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.src_w++;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.src_h++;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.crtc_y = 1;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.crtc_w++;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.crtc_h++;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.pixel_blend_mode++;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.rotation++;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	new = old;
	new.crtc = NULL;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	/* A userspace fb with a move is refused. */
	new = old;
	new.fb = &user;
	new.crtc_x = 5;
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_REJECT);
	/* A clear is undone; with the CRTC going off it is let through. */
	new = (struct drm_plane_state){ };
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &active, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, &off, false, &own_funcs),
			DCP_IND_PLANE_PASS);
	KUNIT_EXPECT_EQ(test, dcp_ind_plane_check(&old, &new, NULL, false, &own_funcs),
			DCP_IND_PLANE_RESTORE);
}

/*
 * Non-H17 IOMFB templates track the indicator slot fb across atomic commits:
 * added, preserved on untouched primary flips, rolled back on rejected or
 * watchdogged swaps, cleared on disable or unwanted-retained flushes, and
 * reset on power-off/release.
 */
static void indicator_non_h17_slot_lifecycle(struct kunit *test)
{
	static const struct drm_framebuffer_funcs own_funcs;
	struct drm_framebuffer dot = { .funcs = &own_funcs };
	struct dcp_indicator ind = {};
	struct dcp_ind_slot slot = {};
	struct drm_framebuffer *fb;

	/* Primary-only present before indicator is submitted confirms nothing. */
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_FALSE(test, dcp_ind_slot_prepare(&slot, &ind, false, NULL));
	fb = dcp_ind_slot_complete(&slot);
	KUNIT_EXPECT_PTR_EQ(test, fb, NULL);
	dcp_ind_present_done(&ind, fb == &dot);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_PENDING);

	/* Rejected or watchdogged indicator swap rolls back pending without confirming. */
	KUNIT_EXPECT_FALSE(test, dcp_ind_slot_prepare(&slot, &ind, true, &dot));
	dcp_ind_slot_abort(&slot);
	KUNIT_EXPECT_FALSE(test, dcp_ind_slot_prepare(&slot, &ind, false, NULL));
	fb = dcp_ind_slot_complete(&slot);
	KUNIT_EXPECT_PTR_EQ(test, fb, NULL);
	dcp_ind_present_done(&ind, fb == &dot);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_PENDING);

	/* Indicator swap completes and confirms DCP_IND_LIT. */
	KUNIT_EXPECT_FALSE(test, dcp_ind_slot_prepare(&slot, &ind, true, &dot));
	fb = dcp_ind_slot_complete(&slot);
	KUNIT_EXPECT_PTR_EQ(test, fb, &dot);
	dcp_ind_present_done(&ind, fb == &dot);
	KUNIT_EXPECT_EQ(test, ind.state, DCP_IND_LIT);

	/* Subsequent primary-only flip keeps the presented indicator fb. */
	KUNIT_EXPECT_FALSE(test, dcp_ind_slot_prepare(&slot, &ind, false, NULL));
	fb = dcp_ind_slot_complete(&slot);
	KUNIT_EXPECT_PTR_EQ(test, fb, &dot);

	/* Explicit disable clears the slot on completion. */
	dcp_ind_end(&ind);
	KUNIT_EXPECT_FALSE(test, dcp_ind_slot_prepare(&slot, &ind, true, NULL));
	fb = dcp_ind_slot_complete(&slot);
	KUNIT_EXPECT_PTR_EQ(test, fb, NULL);

	/* Indicator stopped while retained forces a null-layer update on next flush. */
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_FALSE(test, dcp_ind_slot_prepare(&slot, &ind, true, &dot));
	KUNIT_EXPECT_PTR_EQ(test, dcp_ind_slot_complete(&slot), &dot);
	dcp_ind_end(&ind);
	KUNIT_EXPECT_TRUE(test, dcp_ind_slot_prepare(&slot, &ind, false, NULL));
	KUNIT_EXPECT_PTR_EQ(test, dcp_ind_slot_complete(&slot), NULL);

	/* Reset clears both presented and pending (power-off, sleep, release). */
	KUNIT_ASSERT_EQ(test, dcp_ind_begin(&ind), 0);
	KUNIT_EXPECT_FALSE(test, dcp_ind_slot_prepare(&slot, &ind, true, &dot));
	KUNIT_EXPECT_PTR_EQ(test, dcp_ind_slot_complete(&slot), &dot);
	dcp_ind_slot_reset(&slot);
	KUNIT_EXPECT_PTR_EQ(test, slot.presented, NULL);
	KUNIT_EXPECT_PTR_EQ(test, slot.pending, NULL);
}

/*
 * The dot is 2 mm across and 1 mm in from the top-right corner on any panel:
 * the J700 panel (2408 pixels over 279 mm), and the same panel driven at twice
 * the pixels, which doubles the dot and the inset.
 */
static void indicator_geometry_scales_with_density(struct kunit *test)
{
	struct dcp_ind_geometry g;

	KUNIT_ASSERT_EQ(test, dcp_ind_geometry(2408, 1506, 279, &g), 0);
	KUNIT_EXPECT_EQ(test, g.dot, 17);
	/* The surface is the whole buffer; the dot sits in its top-right corner. */
	KUNIT_EXPECT_EQ(test, g.side, DCP_IND_SURF);
	KUNIT_EXPECT_EQ(test, g.x + g.side, 2408 - 9);
	KUNIT_EXPECT_EQ(test, g.y, 9);

	KUNIT_ASSERT_EQ(test, dcp_ind_geometry(4816, 3012, 279, &g), 0);
	KUNIT_EXPECT_EQ(test, g.dot, 35);
	KUNIT_EXPECT_EQ(test, g.side, DCP_IND_SURF);
	KUNIT_EXPECT_EQ(test, g.x + g.side, 4816 - 17);
	KUNIT_EXPECT_EQ(test, g.y, 17);

	/* A panel of unknown width gets the size it would have at 9 pixels per mm. */
	KUNIT_ASSERT_EQ(test, dcp_ind_geometry(2408, 1506, 0, &g), 0);
	KUNIT_EXPECT_EQ(test, g.dot, DCP_IND_FALLBACK_DOT);
	KUNIT_EXPECT_EQ(test, g.y, DCP_IND_FALLBACK_INSET);
	KUNIT_EXPECT_EQ(test, g.x + g.side, 2408 - DCP_IND_FALLBACK_INSET);
}

/* DCP needs the whole surface on the screen; the dot stays readable and in the buffer. */
static void indicator_geometry_clamps(struct kunit *test)
{
	struct dcp_ind_geometry g;

	/* DCP rejects blended surfaces smaller than 32x32. */
	KUNIT_EXPECT_TRUE(test, DCP_IND_SURF >= 32);
	/* Coarse: a 2 mm dot would be 2 pixels. */
	KUNIT_ASSERT_EQ(test, dcp_ind_geometry(640, 480, 600, &g), 0);
	KUNIT_EXPECT_EQ(test, g.dot, DCP_IND_DOT_MIN);
	/* Fine: the dot is capped at the surface. */
	KUNIT_ASSERT_EQ(test, dcp_ind_geometry(16384, 8192, 100, &g), 0);
	KUNIT_EXPECT_EQ(test, g.dot, DCP_IND_SURF);
	/* A mode barely larger than the surface: the inset shrinks to keep it on screen. */
	KUNIT_ASSERT_EQ(test, dcp_ind_geometry(70, 66, 0, &g), 0);
	KUNIT_EXPECT_EQ(test, g.x, 4);
	KUNIT_EXPECT_EQ(test, g.y, 2);
	KUNIT_EXPECT_EQ(test, g.x + g.side, 68);
	KUNIT_EXPECT_EQ(test, dcp_ind_geometry(DCP_IND_SURF - 1, 480, 0, &g), -ERANGE);
	KUNIT_EXPECT_EQ(test, dcp_ind_geometry(640, DCP_IND_SURF - 1, 0, &g), -ERANGE);
}

static unsigned int ind_alpha(uint32_t px)
{
	return px >> 24;
}

/*
 * A round dot in the top-right corner of the surface: opaque green inside,
 * an antialiased edge, and transparent (all zero) around it, so it is
 * transparent under either blend mode.
 */
static void indicator_paint_is_a_round_dot(struct kunit *test)
{
	static uint32_t px[DCP_IND_SURF * DCP_IND_SURF];
	const unsigned int side = DCP_IND_SURF, dot = 17;
	unsigned int x, y, partial = 0;

	for (int premul = 0; premul < 2; premul++) {
		dcp_ind_paint(px, side, dot, premul);
		/* The centre is opaque Apple green. */
		KUNIT_EXPECT_EQ(test, px[8 * side + side - 9], 0xff000000 | DCP_IND_RGB);
		/* The corners of the dot's box are outside the circle. */
		KUNIT_EXPECT_EQ(test, px[side - dot], 0);
		KUNIT_EXPECT_EQ(test, px[side - 1], 0);
		KUNIT_EXPECT_EQ(test, px[(dot - 1) * side + side - 1], 0);
		/* The rest of the surface. */
		KUNIT_EXPECT_EQ(test, px[0], 0);
		KUNIT_EXPECT_EQ(test, px[(side - 1) * side + side - 1], 0);
		KUNIT_EXPECT_EQ(test, px[(side - 1) * side], 0);
		for (y = 0; y < side; y++) {
			for (x = 0; x < side; x++) {
				uint32_t p = px[y * side + x];
				unsigned int a = ind_alpha(p);

				/* Nothing outside the dot's box. */
				if (x < side - dot || y >= dot) {
					KUNIT_EXPECT_EQ(test, p, 0);
					continue;
				}
				/* Round: mirror images across both axes of the dot. */
				KUNIT_EXPECT_EQ(test, p, px[y * side + (2 * side - dot - 1 - x)]);
				KUNIT_EXPECT_EQ(test, p, px[(dot - 1 - y) * side + x]);
				if (!a || a == 0xff)
					continue;
				partial++;
				if (premul) {
					/* Pre-multiplied: no channel above alpha. */
					KUNIT_EXPECT_TRUE(test, (p >> 16 & 0xff) <= a);
					KUNIT_EXPECT_TRUE(test, (p >> 8 & 0xff) <= a);
					KUNIT_EXPECT_TRUE(test, (p & 0xff) <= a);
				} else {
					KUNIT_EXPECT_EQ(test, p & 0xffffff, DCP_IND_RGB);
				}
			}
		}
	}
	/* The edge is antialiased. */
	KUNIT_EXPECT_TRUE(test, partial > 0);
}

static void privacy_layout_tracks_scanout(struct kunit *test)
{
	const struct dcp_privacy_rect notch = { 1125, 0, 310, 58, 0, 20 };
	struct dcp_privacy_layout g;

	KUNIT_EXPECT_TRUE(test, dcp_privacy_layout(2560, 1664, 0, 64, &notch, &g));
	KUNIT_EXPECT_FALSE(test, g.bar);
	KUNIT_EXPECT_EQ(test, g.y, 0);
	KUNIT_EXPECT_TRUE(test, g.aperture.y < 0);
	KUNIT_EXPECT_EQ(test, g.x + g.aperture.x, notch.x);
	KUNIT_EXPECT_EQ(test, g.aperture.y + g.aperture.height, notch.height);

	KUNIT_EXPECT_TRUE(test, dcp_privacy_layout(2560, 1600, 64, 64, &notch, &g));
	KUNIT_EXPECT_TRUE(test, g.bar);
	KUNIT_EXPECT_EQ(test, g.y + g.aperture.y, 0);
	KUNIT_EXPECT_EQ(test, g.x + g.aperture.x, notch.x);
	KUNIT_EXPECT_EQ(test, g.aperture.width, notch.width);
	KUNIT_EXPECT_EQ(test, g.height, DCP_PRIVACY_MIN_SURFACE);

	KUNIT_EXPECT_TRUE(test, dcp_privacy_layout(2408, 1506, 0, 0, NULL, &g));
	KUNIT_EXPECT_TRUE(test, g.bar);
	KUNIT_EXPECT_EQ(test, 2 * (g.x + g.aperture.x) + g.aperture.width, 2408);
	KUNIT_EXPECT_TRUE(test, dcp_privacy_layout(2560, 1664, 0, 64, NULL, &g));
	KUNIT_EXPECT_EQ(test, g.y + g.aperture.y, 64);
	KUNIT_EXPECT_FALSE(test, dcp_privacy_layout(2560, 1600, 32, 64, &notch, &g));
	KUNIT_EXPECT_FALSE(test, dcp_privacy_layout(1280, 768, 0, 64, &notch, &g));
}

static void privacy_colours_blend_only_at_the_seams(struct kunit *test)
{
	const int unit = DCP_PRIVACY_UNIT, width = 300 * DCP_PRIVACY_UNIT;
	unsigned int mask = DCP_PRIVACY_HQ_MIC | DCP_PRIVACY_CAMERA;
	unsigned int left, centre, right;

	left = dcp_privacy_colour(mask, 144 * unit, width);
	centre = dcp_privacy_colour(mask, 150 * unit, width);
	right = dcp_privacy_colour(mask, 156 * unit, width);
	KUNIT_EXPECT_EQ(test, left, DCP_PRIVACY_RED);
	KUNIT_EXPECT_EQ(test, right, DCP_PRIVACY_GREEN);
	KUNIT_EXPECT_TRUE(test, centre != left && centre != right);
	KUNIT_EXPECT_TRUE(test, dcp_privacy_colour(mask, 149 * unit, width) != centre);
	KUNIT_EXPECT_TRUE(test, dcp_privacy_colour(mask, 151 * unit, width) != centre);

	mask |= DCP_PRIVACY_RAW_MIC;
	KUNIT_EXPECT_EQ(test, dcp_privacy_colour(mask, 96 * unit, width), DCP_PRIVACY_RED);
	KUNIT_EXPECT_TRUE(test, dcp_privacy_colour(mask, 100 * unit, width) != DCP_PRIVACY_ORANGE);
	KUNIT_EXPECT_EQ(test, dcp_privacy_colour(mask, 104 * unit, width), DCP_PRIVACY_ORANGE);
	KUNIT_EXPECT_EQ(test, dcp_privacy_colour(mask, 196 * unit, width), DCP_PRIVACY_ORANGE);
	KUNIT_EXPECT_TRUE(test, dcp_privacy_colour(mask, 200 * unit, width) != DCP_PRIVACY_GREEN);
	KUNIT_EXPECT_EQ(test, dcp_privacy_colour(mask, 204 * unit, width), DCP_PRIVACY_GREEN);
	KUNIT_EXPECT_EQ(test, dcp_privacy_colour(DCP_PRIVACY_RAW_MIC, 0, width),
			DCP_PRIVACY_ORANGE);
	KUNIT_EXPECT_EQ(test, dcp_privacy_colour(DCP_PRIVACY_CAMERA, 0, width), DCP_PRIVACY_GREEN);
}

static void privacy_backing_covers_the_shape_and_glow(struct kunit *test)
{
	const struct dcp_privacy_rect pill = { 1453, 16, 118, 64, 32, 32 };
	struct dcp_privacy_layout g;
	unsigned int pixel;
	int x, y;

	KUNIT_EXPECT_TRUE(test, dcp_privacy_layout(3024, 1986, 0, 96, &pill, &g));
	x = g.aperture.x + pill.width / 2;
	y = g.aperture.y;
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, 0, x, y, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, DCP_PRIVACY_CAMERA, x, y - 1, false),
			0xff000000U | DCP_PRIVACY_GREEN);
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, DCP_PRIVACY_CAMERA, x, y, false),
			0xff000000U);
	pixel = dcp_privacy_pixel(&g, DCP_PRIVACY_CAMERA, x, y - 4, false);
	KUNIT_EXPECT_EQ(test, pixel >> 24, 255);
	KUNIT_EXPECT_TRUE(test, (pixel & 0xffffff) > 0);
	KUNIT_EXPECT_TRUE(test, (pixel & 0xffffff) < DCP_PRIVACY_GREEN);
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, DCP_PRIVACY_CAMERA, 0, 0, false), 0);

	KUNIT_EXPECT_TRUE(test, dcp_privacy_layout(3024, 1890, 96, 96, &pill, &g));
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, DCP_PRIVACY_CAMERA, g.width / 2, 0, false),
			0xff000000U | DCP_PRIVACY_GREEN);
	pixel = dcp_privacy_pixel(&g, DCP_PRIVACY_CAMERA, 0, 0, true);
	KUNIT_EXPECT_TRUE(test, (pixel >> 24) < 20);
	KUNIT_EXPECT_TRUE(test, (pixel >> 8 & 0xff) <= (pixel >> 24));
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, DCP_PRIVACY_CAMERA, g.width / 2, 8, false), 0);
}

static void privacy_notch_has_two_sides_and_no_top_line(struct kunit *test)
{
	const struct dcp_privacy_rect notch = { 1125, 0, 310, 58, 0, 20 };
	const unsigned int mask = DCP_PRIVACY_CAMERA | DCP_PRIVACY_RAW_MIC;
	struct dcp_privacy_layout g;
	int left, right;

	KUNIT_EXPECT_TRUE(test, dcp_privacy_layout(2560, 1664, 0, 64, &notch, &g));
	left = g.aperture.x;
	right = left + notch.width;
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, mask, left - 1, 0, false),
			0xff000000U | DCP_PRIVACY_ORANGE);
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, mask, right, 0, false),
			0xff000000U | DCP_PRIVACY_GREEN);
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, mask, left + notch.width / 2, 0, false),
			0xff000000U);
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, mask, left + 40, notch.height, false),
			0xff000000U | DCP_PRIVACY_ORANGE);
	KUNIT_EXPECT_EQ(test, dcp_privacy_pixel(&g, mask, right - 40, notch.height, false),
			0xff000000U | DCP_PRIVACY_GREEN);
}

static struct kunit_case indicator_cases[] = {
	KUNIT_CASE(indicator_starts_off),
	KUNIT_CASE(indicator_confirmed_only_after_present),
	KUNIT_CASE(indicator_idle_ignores_presents),
	KUNIT_CASE(indicator_single_owner),
	KUNIT_CASE(indicator_resumes_only_a_kept_request),
	KUNIT_CASE(indicator_refused_commit_is_retried),
	KUNIT_CASE(indicator_retry_ends_with_the_request),
	KUNIT_CASE(indicator_survives_a_display_that_is_not_ready),
	KUNIT_CASE(indicator_lit_across_suspend_asks_again),
	KUNIT_CASE(indicator_plane_reservation),
	KUNIT_CASE(indicator_plane_check_reads_the_plane_state),
	KUNIT_CASE(indicator_non_h17_slot_lifecycle),
	KUNIT_CASE(indicator_geometry_scales_with_density),
	KUNIT_CASE(indicator_geometry_clamps),
	KUNIT_CASE(indicator_paint_is_a_round_dot),
	KUNIT_CASE(privacy_layout_tracks_scanout),
	KUNIT_CASE(privacy_colours_blend_only_at_the_seams),
	KUNIT_CASE(privacy_backing_covers_the_shape_and_glow),
	KUNIT_CASE(privacy_notch_has_two_sides_and_no_top_line),
	{}
};

static struct kunit_suite indicator_suite = {
	.name = "apple-dcp-indicator",
	.test_cases = indicator_cases,
};

#ifdef DCP_IND_USERSPACE
KUNIT_SHIM_MAIN(indicator_suite)
#else
kunit_test_suite(indicator_suite);
MODULE_DESCRIPTION("Software camera indicator state tests");
MODULE_LICENSE("Dual MIT/GPL");
#endif
