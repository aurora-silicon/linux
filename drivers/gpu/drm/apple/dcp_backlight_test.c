// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Ryan Murray */

#include <kunit/test.h>
#include <linux/module.h>

#include "dcp_backlight.h"
#include "dcp-edr.h"

/* The time of a test's first write, in us, long after boot. */
#define FADE_TEST_START		1000000ULL

/* Move the fade of a write at @start on to @ms of its 250. */
static bool fade_test_step(struct dcp_backlight_state *state, u64 start, u32 ms)
{
	return dcp_bl_fade_step(state, start - DCP_BL_STEP_US + ms * 1000);
}

static int fade_test_write(struct dcp_backlight_state *state, u32 nits, u64 now)
{
	dcp_bl_fade_step(state, now);
	return dcp_bl_request(state, nits, false, false);
}

static void backlight_millinits_takeover_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	u32 nits = 123;

	KUNIT_EXPECT_EQ(test, dcp_bl_takeover_nits(0, 100000, &nits), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_bl_takeover_nits(U32_MAX, 100000, &nits), -EINVAL);
	KUNIT_EXPECT_EQ(test, nits, 123U);
	/* Reports above the panel ceiling clamp to it. */
	KUNIT_ASSERT_EQ(test, dcp_bl_takeover_nits(525, 525999, &nits), 0);
	KUNIT_EXPECT_EQ(test, nits, 525U);
	KUNIT_ASSERT_EQ(test, dcp_bl_takeover_nits(509, 509001, &nits), 0);
	KUNIT_EXPECT_EQ(test, nits, 509U);
	KUNIT_ASSERT_EQ(test, dcp_bl_takeover_nits(509, 1018999, &nits), 0);
	KUNIT_EXPECT_EQ(test, nits, 509U);
	/* More than twice the ceiling is not a panel level. */
	nits = 123;
	KUNIT_EXPECT_EQ(test, dcp_bl_takeover_nits(509, 1019000, &nits), -ERANGE);
	KUNIT_EXPECT_EQ(test, dcp_bl_takeover_nits(509, U32_MAX, &nits), -ERANGE);
	KUNIT_EXPECT_EQ(test, nits, 123U);
	KUNIT_ASSERT_EQ(test, dcp_bl_takeover_nits(509, 100999, &nits), 0);
	KUNIT_EXPECT_EQ(test, nits, 100U);
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 509, true, nits, false, 0), 0);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 100 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	/* Registration freezes the hint before exposing the controls. */
	state.controlled = true;
	KUNIT_EXPECT_FALSE(test, dcp_bl_seed(&state, 400));
	KUNIT_EXPECT_FALSE(test, dcp_bl_seed(&state, 0));
	KUNIT_EXPECT_EQ(test, state.target, 100U);
	KUNIT_ASSERT_EQ(test, dcp_bl_takeover_nits(509, 0, &nits), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 509, true, nits, false, 0), 0);
	KUNIT_EXPECT_EQ(test, state.target, 0U);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_ASSERT_EQ(test, dcp_bl_takeover_nits(509, 509000, &nits), 0);
	KUNIT_EXPECT_EQ(test, nits, 509U);
}

static void backlight_takeover_test(struct kunit *test)
{
	struct dcp_backlight_state state = {};

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 140, true, 36), 0);
	KUNIT_EXPECT_EQ(test, state.target, 140U);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 140 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_EXPECT_TRUE(test, dcp_bl_seed(&state, 400));
	KUNIT_EXPECT_EQ(test, state.target, 400U);
	KUNIT_EXPECT_FALSE(test, dcp_bl_seed(&state, 601));
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, false, false), 0);
	KUNIT_EXPECT_FALSE(test, dcp_bl_seed(&state, 0));
	KUNIT_EXPECT_EQ(test, state.target, 400U);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 400 * DCP_BL_NIT);
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 0, true, 36), 0);
	KUNIT_EXPECT_EQ(test, state.target, 0U);
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, false, 0, true, 36), 0);
	KUNIT_EXPECT_EQ(test, state.target, 36U);
}

static void backlight_range_test(struct kunit *test)
{
	struct dcp_backlight_state state = {};

	KUNIT_EXPECT_EQ(test, dcp_bl_init(&state, 600, false, 0, false, 0), -ENODATA);
	KUNIT_EXPECT_FALSE(test, state.ready);
	KUNIT_EXPECT_EQ(test, dcp_bl_request(&state, 140, false, false), -ENODATA);
	KUNIT_EXPECT_EQ(test, dcp_bl_dpms(&state, false), -ENODATA);
	KUNIT_EXPECT_EQ(test, dcp_bl_init(&state, 0, true, 0, false, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_bl_init(&state, U32_MAX, true, 0, false, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_bl_init(&state, 600, true, 601, false, 0), -ERANGE);
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 140, false, 0), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_request(&state, 601, false, false), -ERANGE);
	KUNIT_EXPECT_EQ(test, state.target, 140U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 600, false, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 600U);
}

static void backlight_floor_test(struct kunit *test)
{
	struct dcp_backlight_state state = {};
	struct dcp_backlight_present present;

	KUNIT_EXPECT_EQ(test, dcp_bl_set_minimum(&state, 10), -ENODATA);
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 1000, false, 0, true, 500), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_set_minimum(&state, 1000), -ERANGE);
	KUNIT_EXPECT_EQ(test, state.minimum, 0U);
	/* Without a floor zero is a level like any other. */
	state.controlled = true;
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 0, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 0U);

	/* With one, zero and every level below it become the floor. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 1000, false, 0, true, 500), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 10), 0);
	state.controlled = true;
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 0, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 10U);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 10U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 10 * DCP_BL_NIT);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 9, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 10U);
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, true, &present), -EALREADY);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 11, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 11U);
	KUNIT_EXPECT_EQ(test, dcp_bl_request(&state, 1001, false, false), -ERANGE);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 1000, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 1000U);

	/* Display off is not a request: it presents zero and wakes at the floor. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 0, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 10U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));

	/* A new level can be requested while blanking. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 0, true, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_EXPECT_EQ(test, state.target, 10U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 0, false, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 10U);

	/* A loader level below the floor stays across blank and suspend. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 1000, true, 4, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 10), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 4U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, true, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 4U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 4U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 4U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, true), 0);
	KUNIT_EXPECT_EQ(test, state.target, 4U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 4U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 4U);

	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 10U);

	/* A same-level write while already blanked still takes the floor. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 1000, true, 4, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 10), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, true, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, true, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 10U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 10, false, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 10U);

	/*
	 * Firmware 27 wake clears suspend early: the matching backlight
	 * core resume keeps a loader level below the floor, and only a later
	 * request raises it.
	 */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 1000, true, 4, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 10), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, true), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_wake_lit(&state), 4);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 4U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 4U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 4U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 10U);

	/* An explicit blank survives both early wake and core resume. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 1000, true, 4, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 10), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, true, true), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_wake_lit(&state), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, true, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_EXPECT_EQ(test, state.target, 4U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 4U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 10U);

	/* wake_lit while already unblanked does not exempt a later request. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 1000, true, 4, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 10), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_wake_lit(&state), 4);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 10U);

	/*
	 * An uninherited default below the floor (e.g. M4 120-nit default
	 * with a higher floor) is raised before the first present.
	 */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 500, false, 0, true, 120), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 150), 0);
	KUNIT_EXPECT_EQ(test, state.target, 150U);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 150 * DCP_BL_NIT);
	dcp_bl_jump(&state);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 150U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));

	/* A late loader hint below the floor still overrides the default. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 500, false, 0, true, 120), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 150), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_report(&state, 40));
	KUNIT_EXPECT_EQ(test, state.target, 40U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 40U);
}

static void backlight_dpms_cycles_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;
	int i;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 400, false, 0), 0);
	for (i = 0; i < 20; i++) {
		KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
		KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
		KUNIT_EXPECT_EQ(test, present.nits, 0U);
		KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
		KUNIT_EXPECT_EQ(test, state.actual_q16, 0U);
		KUNIT_EXPECT_EQ(test, state.target, 400U);
		KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
		KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
		KUNIT_EXPECT_EQ(test, present.nits, 400U);
		KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
		KUNIT_EXPECT_EQ(test, state.actual_q16, 400 * DCP_BL_NIT);
	}
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_EXPECT_EQ(test, state.target, 400U);
}

static void backlight_blanked_target_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 400, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 140, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state.target, 140U);
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 140U);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 140 * DCP_BL_NIT);
}

static void backlight_suspend_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	int off_first;

	for (off_first = 0; off_first < 2; off_first++) {
		KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 140, false, 0), 0);
		if (off_first)
			KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
		KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 140, true, true), 0);
		if (!off_first)
			KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
		KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 36, true, true), 0);
		KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
		KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
		KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
		KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
		KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 36, false, false), 0);
		KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
		KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
		KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 36U);
		KUNIT_EXPECT_EQ(test, state.target, 36U);
	}
	/* A core blank also keeps the panel dark independently of DRM DPMS. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, true, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, false, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 400U);
}

static void backlight_m4_resume_dpms_order_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	/*
	 * Without BL_CORE_SUSPENDRESUME (M4), DRM DPMS owns blank/unblank
	 * across system sleep so swap #1 on resume immediately carries the
	 * restored nits without waiting for apple-panel-bl to resume.
	 */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, false, 0, true, 160), 0);
	dcp_bl_jump(&state);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 160U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));

	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 350, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 350U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));

	/* System sleep: DRM calls dcp_poweroff -> dpms(false), never suspended=true. */
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_EXPECT_FALSE(test, state.suspended);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));

	/* System resume: DRM calls dcp_poweron -> dpms(true); swap #1 lights panel. */
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 350U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 350 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, state.dirty);
}

static void backlight_surface_and_busy_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present first, second;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 140, false, 0), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, true, &first), -EALREADY);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 36, false, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, false, &first), -ENODATA);
	KUNIT_EXPECT_TRUE(test, state.dirty);
	KUNIT_EXPECT_FALSE(test, state.in_flight);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &first), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, true, &second), -EBUSY);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 140 * DCP_BL_NIT);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, false, false), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, first.sequence, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 36 * DCP_BL_NIT);
	KUNIT_EXPECT_EQ(test, state.target, 400U);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &second), 0);
	KUNIT_EXPECT_EQ(test, second.nits, 400U);
	KUNIT_EXPECT_FALSE(test, dcp_bl_complete(&state, first.sequence, true));
	KUNIT_EXPECT_TRUE(test, state.in_flight);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, second.sequence, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 400 * DCP_BL_NIT);
}

static void backlight_reject_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 140, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, false));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 140 * DCP_BL_NIT);
	KUNIT_EXPECT_TRUE(test, state.dirty);
	KUNIT_EXPECT_FALSE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state.target, 400U);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 0U);
}

static void backlight_inflight_dpms_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 140, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_TRUE(test, state.dirty);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 140U);
}

static void backlight_resend_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	/* Nothing is re-sent before Linux controls the level. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, true, 140, false, 0), 0);
	KUNIT_EXPECT_FALSE(test, dcp_bl_resend(&state));
	KUNIT_EXPECT_FALSE(test, state.dirty);

	state.controlled = true;
	KUNIT_EXPECT_TRUE(test, dcp_bl_resend(&state));
	KUNIT_EXPECT_FALSE(test, dcp_bl_resend(&state));
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 140U);
	/* The present in flight already carries the level. */
	KUNIT_EXPECT_FALSE(test, dcp_bl_resend(&state));
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_FALSE(test, state.dirty);

	/* A blanked panel is re-sent dark, keeping the restore target. */
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_TRUE(test, dcp_bl_resend(&state));
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_EQ(test, state.target, 140U);
}

static void backlight_fallback_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	/* A registration default is reported, never presented on its own. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, false, 0, true, 262), 0);
	KUNIT_EXPECT_FALSE(test, state.level_known);
	state.controlled = true;
	KUNIT_EXPECT_FALSE(test, dcp_bl_resend(&state));
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, true, &present), -EALREADY);

	/* A rejected userspace level does not become known. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 300, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 300U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, false));
	KUNIT_EXPECT_FALSE(test, state.level_known);

	/* Once a present carrying it completes, the level is re-sendable. */
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_TRUE(test, state.level_known);
	KUNIT_EXPECT_TRUE(test, dcp_bl_resend(&state));

	/* DPMS has to light the panel at some level: wake uses the default. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, false, 0, true, 262), 0);
	state.controlled = true;
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 262U);
}

static void backlight_unknown_takeover_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, false, 0, true, 300), 0);
	state.preserve_inherited = true;
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(&state), 300);
	/* Core suspend/blank and resume do not turn the guess into a write. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 300, true, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 300, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.controlled);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, true, &present), -EALREADY);
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(&state), 300);

	/* A late loader hint supplies the inherited level without a present. */
	KUNIT_EXPECT_TRUE(test, dcp_bl_seed(&state, 250));
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(&state), 250);
	KUNIT_EXPECT_FALSE(test, state.dirty);

	/* Echoing the unknown registration value leaves the panel alone. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, false, 0, true, 300), 0);
	state.preserve_inherited = true;
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 300, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.controlled);
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, true, &present), -EALREADY);
	/* A new target is reported even before its present completes. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 250, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, false));
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(&state), 250);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(&state), 250);
}

static void backlight_first_change_fades_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, false, 0, true, 300), 0);
	state.preserve_inherited = true;
	state.fade = true;
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(&state), 300);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 300, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_EXPECT_FALSE(test, state.controlled);
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 100, FADE_TEST_START), 0);
	KUNIT_EXPECT_TRUE(test, state.ramp.running);
	KUNIT_EXPECT_FALSE(test, state.level_known);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, state.level_q16, 300 * DCP_BL_NIT);
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(&state), 100);
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, FADE_TEST_START, 125));
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 182U);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(&state), 182);
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, FADE_TEST_START, 250));
	KUNIT_EXPECT_EQ(test, state.level_q16, 100 * DCP_BL_NIT);
}

static void backlight_fallback_same_level_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	/* A userspace write of the reported default is still presented. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, false, 0, true, 262), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 262, false, false), 0);
	KUNIT_EXPECT_TRUE(test, state.dirty);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 262U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_TRUE(test, state.level_known);

	/* Once the level is known, repeating it presents nothing. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 262, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, true, &present), -EALREADY);

	/* A rejected present leaves it unknown, so the same write is retried. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, false, 0, true, 262), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 262, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, false));
	KUNIT_EXPECT_FALSE(test, state.level_known);
	state.dirty = false;
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 262, false, false), 0);
	KUNIT_EXPECT_TRUE(test, state.dirty);

	/* An inherited level is known from the start. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, true, 180, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 180, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.dirty);
}

static void backlight_seed_known_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	/* A loader sample seeded over a registration default is known. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, false, 0, true, 262), 0);
	KUNIT_EXPECT_FALSE(test, state.level_known);
	KUNIT_EXPECT_TRUE(test, dcp_bl_seed(&state, 180));
	KUNIT_EXPECT_TRUE(test, state.level_known);
	state.controlled = true;
	KUNIT_EXPECT_TRUE(test, dcp_bl_resend(&state));
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 180U);

	/* A refused sample leaves the default unknown. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, false, 0, true, 262), 0);
	KUNIT_EXPECT_FALSE(test, dcp_bl_seed(&state, 526));
	KUNIT_EXPECT_FALSE(test, state.level_known);
	state.controlled = true;
	KUNIT_EXPECT_FALSE(test, dcp_bl_seed(&state, 180));
	KUNIT_EXPECT_FALSE(test, state.level_known);
	KUNIT_EXPECT_FALSE(test, dcp_bl_resend(&state));
}

static void backlight_fade_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;
	u64 start = FADE_TEST_START;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 100, false, 0), 0);
	state.fade = true;
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 400, start), 0);
	KUNIT_EXPECT_TRUE(test, state.ramp.running);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, state.target, 400U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 100U);

	/* The first step is due with the write itself. */
	KUNIT_EXPECT_TRUE(test, dcp_bl_fade_step(&state, start));
	KUNIT_EXPECT_TRUE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 106U);

	/* Halfway in lightness: the mean of the cube roots of 100 and 400. */
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, start, 125));
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 217U);
	KUNIT_EXPECT_GT(test, present.nits_q16, 216 * DCP_BL_NIT + DCP_BL_NIT / 2);
	KUNIT_EXPECT_LT(test, present.nits_q16, 216 * DCP_BL_NIT + DCP_BL_NIT * 3 / 5);

	/* Steps during a present merge into the next one. */
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, start, 150));
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, start, 200));
	KUNIT_EXPECT_EQ(test, dcp_bl_prepare(&state, true, &present), -EBUSY);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, present.nits_q16);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 318U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));

	/* The last step is exactly the target, however late it runs. */
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, start, 1000));
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits_q16, 400 * DCP_BL_NIT);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 400 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, start, 1008));
	KUNIT_EXPECT_FALSE(test, state.dirty);

	/* Fading down reaches the target too, including zero, from 1 nit. */
	start += 2000000;
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 0, start), 0);
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, start, 249));
	KUNIT_EXPECT_EQ(test, state.level_q16, DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, start, 250));
	KUNIT_EXPECT_EQ(test, state.level_q16, 0U);
}

static void backlight_fade_restart_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_bl_ramp ramp;
	u64 start = FADE_TEST_START, now;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 100, false, 0), 0);
	state.fade = true;
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 500, start), 0);
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, start, 100));
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 212U);

	/* Repeating the target keeps the running fade. */
	ramp = state.ramp;
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 500, false, false), 0);
	KUNIT_EXPECT_MEMEQ(test, &state.ramp, &ramp, sizeof(ramp));

	/* A new level turns it round where it is, 1.5 x 92 ms from its end. */
	now = start + 92000;
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 60, now), 0);
	KUNIT_EXPECT_TRUE(test, state.ramp.running);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 212U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_fade_step(&state, now + 69000));
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 120U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_fade_step(&state, now + 137999));
	KUNIT_EXPECT_FALSE(test, dcp_bl_fade_step(&state, now + 138000));
	KUNIT_EXPECT_EQ(test, state.level_q16, 60 * DCP_BL_NIT);

	/* A new level equal to the one presented ends the fade there. */
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 300, now + 1000000), 0);
	KUNIT_EXPECT_TRUE(test, state.ramp.running);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 60, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_EXPECT_EQ(test, state.level_q16, 60 * DCP_BL_NIT);

	/* No overflow over the whole range a panel ceiling may have. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, U16_MAX, true, 0, false, 0), 0);
	state.fade = true;
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, U16_MAX, start), 0);
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, start, 249));
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 64752U);
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, start, 250));
	KUNIT_EXPECT_EQ(test, state.level_q16, U16_MAX * DCP_BL_NIT);
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 0, start + 1000000), 0);
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, start + 1000000, 250));
	KUNIT_EXPECT_EQ(test, state.level_q16, 0U);
	KUNIT_EXPECT_EQ(test, dcp_bl_init(&state, U16_MAX + 1, true, 0, false, 0), -EINVAL);
}

/* The lightness of a level: exact cube roots, and there and back. */
static void backlight_lightness_test(struct kunit *test)
{
	u32 level, last = 0;

	KUNIT_EXPECT_EQ(test, dcp_bl_lightness(0), 0U);
	KUNIT_EXPECT_EQ(test, dcp_bl_lightness(1), 1625U);
	KUNIT_EXPECT_EQ(test, dcp_bl_lightness(DCP_BL_NIT), 1U << 16);
	KUNIT_EXPECT_EQ(test, dcp_bl_lightness(27 * DCP_BL_NIT), 3U << 16);
	KUNIT_EXPECT_EQ(test, dcp_bl_lightness(27 * DCP_BL_NIT - 1), (3U << 16) - 1);
	KUNIT_EXPECT_EQ(test, dcp_bl_lightness(1000 * DCP_BL_NIT), 10U << 16);
	KUNIT_EXPECT_EQ(test, dcp_bl_lightness(U32_MAX), 2642245U);
	KUNIT_EXPECT_EQ(test, dcp_bl_luminance(0), 0U);
	KUNIT_EXPECT_EQ(test, dcp_bl_luminance(10U << 16), 1000 * DCP_BL_NIT);

	for (level = 0; level < U32_MAX - 7919 * 64; level += 7919 * 64) {
		u32 root = dcp_bl_lightness(level);
		u64 cube = (u64)level << 32;

		if ((u64)root * root * root > cube ||
		    (u64)(root + 1) * (root + 1) * (root + 1) <= cube || root < last)
			KUNIT_FAIL(test, "the cube root of %u is not %u\n", level, root);
		last = root;
	}
}

/* What a panel shows of a fade: presents of 8 ms, each at the level at its time. */
struct fade_test {
	struct dcp_backlight_state state;
	u64 now;
	/* The last present that carried a level, and their number. */
	u64 presented;
	unsigned int presents;
	/* The largest change of lightness in a present. */
	u32 largest;
	bool up, down;
};

static void fade_test_init(struct kunit *test, struct fade_test *fade, u32 maximum, u32 nits)
{
	*fade = (struct fade_test) { .now = FADE_TEST_START };
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&fade->state, maximum, true, nits, false, 0), 0);
	fade->state.fade = true;
}

/* Present every 8 ms up to @until; a present that carries no level sends none. */
static void fade_test_run(struct kunit *test, struct fade_test *fade, u64 until)
{
	struct dcp_backlight_state *state = &fade->state;

	for (; fade->now < until; fade->now += DCP_BL_STEP_US) {
		u32 before = dcp_bl_lightness(state->actual_q16), after;
		struct dcp_backlight_present present;

		dcp_bl_fade_step(state, fade->now);
		if (dcp_bl_prepare(state, true, &present))
			continue;
		KUNIT_ASSERT_TRUE(test, dcp_bl_complete(state, present.sequence, true));
		after = dcp_bl_lightness(state->actual_q16);
		fade->up |= after > before;
		fade->down |= after < before;
		fade->largest = max(fade->largest, dcp_bl_distance(before, after));
		fade->presented = fade->now;
		fade->presents++;
	}
}

static void fade_test_arrived(struct kunit *test, struct fade_test *fade, u32 nits)
{
	KUNIT_EXPECT_FALSE(test, fade->state.ramp.running);
	KUNIT_EXPECT_FALSE(test, fade->state.dirty);
	KUNIT_EXPECT_EQ(test, fade->state.target, nits);
	KUNIT_EXPECT_EQ(test, fade->state.level_q16, nits * DCP_BL_NIT);
	KUNIT_EXPECT_EQ(test, fade->state.actual_q16, nits * DCP_BL_NIT);
}

/* One write, a click on a slider: 250 ms in even steps, at any level. */
static void backlight_fade_even_test(struct kunit *test)
{
	static const struct {
		u32 from, to;
		unsigned int presents;
	} writes[] = {
		{ 0, 600, 25 }, { 600, 0, 25 }, { 15, 283, 30 }, { 283, 15, 30 },
		{ 10, 15, 30 }, { 1, 2, 30 }, { 2, 10, 30 }, { 10, 40, 30 },
		{ 1, 600, 25 }, { 500, 600, 20 }, { 0, 1, 1 }, { 1, 0, 1 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(writes); i++) {
		u32 from = writes[i].from, to = writes[i].to;
		u32 change = dcp_bl_distance(dcp_bl_lightness(from * DCP_BL_NIT),
					     dcp_bl_lightness(to * DCP_BL_NIT));
		struct fade_test fade;

		fade_test_init(test, &fade, 600, from);
		KUNIT_ASSERT_EQ(test, fade_test_write(&fade.state, to, fade.now), 0);
		fade_test_run(test, &fade, FADE_TEST_START + 1);
		/* The step that is due at once. */
		if (from && to)
			KUNIT_EXPECT_EQ(test, fade.presents, 1U);
		fade_test_run(test, &fade, FADE_TEST_START + 500000);
		fade_test_arrived(test, &fade, to);
		KUNIT_EXPECT_GE_MSG(test, fade.presents, writes[i].presents, "%u to %u", from, to);
		KUNIT_EXPECT_LE(test, fade.presents, 32U);
		KUNIT_EXPECT_FALSE(test, fade.up && fade.down);
		/* Below a nit there is only 0, so 1 comes with the first step. */
		if (from || to > 1)
			KUNIT_EXPECT_GE(test, fade.presented, FADE_TEST_START + 240000);
		KUNIT_EXPECT_LE(test, fade.presented, FADE_TEST_START + 250000);
		/* 8 ms of 250 are a 31st: with rounding, no step holds a 20th. */
		if (from && to)
			KUNIT_EXPECT_LT_MSG(test, fade.largest, change / 20, "%u to %u", from, to);
	}
}

/*
 * A desktop that fades by itself, KDE with 15 writes in 250 ms, evenly in
 * nits or in lightness: the panel stays with it, and does not add its 250 ms.
 */
static void backlight_fade_desktop_test(struct kunit *test)
{
	static const u32 levels[][2] = {
		{ 15, 283 }, { 283, 15 }, { 10, 40 }, { 40, 10 }, { 0, 600 }, { 100, 200 },
	};
	unsigned int i, step, even;

	for (i = 0; i < ARRAY_SIZE(levels) * 2; i++) {
		u32 from = levels[i / 2][0], to = levels[i / 2][1], nits;
		u32 low = dcp_bl_lightness(from * DCP_BL_NIT);
		u32 high = dcp_bl_lightness(to * DCP_BL_NIT);
		u32 change = dcp_bl_distance(low, high);
		struct fade_test fade;

		even = i % 2;
		fade_test_init(test, &fade, 600, from);
		for (step = 1; step <= 15; step++) {
			u64 now = FADE_TEST_START + (step - 1) * 16667;

			fade_test_run(test, &fade, now);
			nits = even ? dcp_bl_nits(dcp_bl_luminance((s64)low +
						((s64)high - low) * step / 15)) :
				      from + ((s64)to - from) * step / 15;
			KUNIT_ASSERT_EQ(test, fade_test_write(&fade.state, nits, now), 0);
		}
		/* The last write came at 233 ms. */
		fade_test_run(test, &fade, FADE_TEST_START + 700000);
		fade_test_arrived(test, &fade, to);
		KUNIT_EXPECT_FALSE(test, fade.up && fade.down);
		KUNIT_EXPECT_GE(test, fade.presented, FADE_TEST_START + 233000);
		KUNIT_EXPECT_LE_MSG(test, fade.presented, FADE_TEST_START + 300000,
				    "%u to %u", from, to);
		KUNIT_EXPECT_LT_MSG(test, fade.largest, change / 6, "%u to %u", from, to);
	}
}

/* A held key: a level every 25 to 50 ms.  No stall at first, no jump at the end. */
static void backlight_fade_keys_test(struct kunit *test)
{
	u32 interval, first = 15, i;

	for (interval = 25000; interval <= 50000; interval += 5000) {
		u64 now = FADE_TEST_START, before = 0;
		struct fade_test fade;
		u32 nits = first;

		fade_test_init(test, &fade, 600, first);
		for (i = 0; i < 20; i++, now += interval) {
			fade_test_run(test, &fade, now);
			/* It moves between any two writes, from the first one on. */
			if (i)
				KUNIT_EXPECT_GT_MSG(test, fade.presented, before,
						    "write %u, every %u us", i, interval);
			before = now - 1;
			nits += nits / 8;
			KUNIT_ASSERT_EQ(test, fade_test_write(&fade.state, nits, now), 0);
		}
		now -= interval;
		fade_test_run(test, &fade, now + 500000);
		fade_test_arrived(test, &fade, nits);
		KUNIT_EXPECT_FALSE(test, fade.down);
		/* One and a half intervals after the last write, and a present. */
		KUNIT_EXPECT_LE(test, fade.presented, now + interval * 3 / 2 + DCP_BL_STEP_US);
		/* A key step is a 25th of the lightness: a present holds half at most. */
		KUNIT_EXPECT_LT(test, fade.largest, dcp_bl_lightness(nits * DCP_BL_NIT) / 50);
	}
}

/* A slider dragged up and down, with writes faster than presents. */
static void backlight_fade_slider_test(struct kunit *test)
{
	u32 range = dcp_bl_lightness(600 * DCP_BL_NIT), nits = 15, i;
	struct fade_test fade;
	u64 now = FADE_TEST_START;

	fade_test_init(test, &fade, 600, nits);
	for (i = 0; i < 300; i++, now += 1000 + i % 4 * 700) {
		fade_test_run(test, &fade, now);
		nits = i < 150 ? 15 + i * 3 : 465 - (i - 150) * 3;
		KUNIT_ASSERT_EQ(test, fade_test_write(&fade.state, nits, now), 0);
	}
	KUNIT_EXPECT_TRUE(test, fade.up);
	KUNIT_EXPECT_TRUE(test, fade.down);
	fade_test_run(test, &fade, now + 500000);
	fade_test_arrived(test, &fade, 18);
	KUNIT_EXPECT_LE(test, fade.presented, now + 250000);

	/* From end to end and back within a fade: at most the range in 250 ms. */
	fade_test_init(test, &fade, 600, 1);
	now = FADE_TEST_START;
	for (i = 0; i < 9; i++, now += 30000) {
		fade_test_run(test, &fade, now);
		KUNIT_ASSERT_EQ(test, fade_test_write(&fade.state, i % 2 ? 1 : 600, now), 0);
	}
	fade_test_run(test, &fade, now + 500000);
	fade_test_arrived(test, &fade, 600);
	KUNIT_EXPECT_LE(test, fade.largest, range / 15);
}

/* Changes no DAC can show are not presented, and the end is still exact. */
static void backlight_fade_presents_test(struct kunit *test)
{
	struct fade_test fade;

	fade_test_init(test, &fade, 600, 500);
	KUNIT_ASSERT_EQ(test, fade_test_write(&fade.state, 501, fade.now), 0);
	fade_test_run(test, &fade, FADE_TEST_START + 500000);
	fade_test_arrived(test, &fade, 501);
	KUNIT_EXPECT_LE(test, fade.presents, 2U);

	/* The same level again presents nothing. */
	fade.presents = 0;
	KUNIT_ASSERT_EQ(test, fade_test_write(&fade.state, 501, fade.now), 0);
	fade_test_run(test, &fade, fade.now + 500000);
	KUNIT_EXPECT_EQ(test, fade.presents, 0U);
	fade_test_arrived(test, &fade, 501);
}

/* Whole nits are the same words on the wire as integers are. */
static void backlight_binary64_test(struct kunit *test)
{
	u32 nits;

	KUNIT_EXPECT_EQ(test, dcp_nits_binary64(0), 0ULL);
	KUNIT_EXPECT_EQ(test, dcp_nits_binary64(DCP_BL_NIT), 0x3ff0000000000000ULL);
	KUNIT_EXPECT_EQ(test, dcp_nits_binary64(DCP_BL_NIT * 5 / 2), 0x4004000000000000ULL);
	KUNIT_EXPECT_EQ(test, dcp_nits_binary64(1), 0x3ef0000000000000ULL);
	KUNIT_EXPECT_EQ(test, dcp_nits_binary64(U32_MAX), 0x40efffffffe00000ULL);
	for (nits = 1; nits <= 2000; nits++) {
		if (dcp_nits_binary64(nits * DCP_BL_NIT) != dcp_binary64_ratio(nits, 1))
			KUNIT_FAIL(test, "%u nits\n", nits);
	}
}

static void backlight_fade_blank_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	/* DPMS off and on during a fade jump, as without fades. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 100, false, 0), 0);
	state.fade = true;
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 400, FADE_TEST_START), 0);
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, FADE_TEST_START, 125));
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, false), 0);
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_EXPECT_TRUE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, FADE_TEST_START, 200));
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(&state, true), 0);
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 400U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));

	/* A level set while blanked is shown at once on unblank. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, true, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 200, true, false), 0);
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 200, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 200U);

	/* Suspend during a fade blanks at once; resume shows the target. */
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 500, FADE_TEST_START), 0);
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, FADE_TEST_START, 50));
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 500, true, true), 0);
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 500, false, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 500U);

	/* A level the panel may not show yet is presented directly. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 525, false, 0, true, 262), 0);
	state.fade = true;
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 100, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 100U);

	/* Without fades a new level is presented directly. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 100, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.ramp.running);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 400U);
}

static void backlight_desktop_swap_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_swap swap = {};

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 300, false, 0), 0);
	state.fade = true;
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 600, FADE_TEST_START), 0);
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, FADE_TEST_START, 125));
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 433U);
	KUNIT_ASSERT_EQ(test, dcp_bl_swap_prepare(&state, &swap, 42, true), 0);
	/* A completion alone must not publish an unaccepted panel level. */
	KUNIT_EXPECT_FALSE(test, dcp_bl_swap_finish(&state, &swap, 42, false, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 300 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, dcp_bl_swap_finish(&state, &swap, 41, true, true));
	KUNIT_EXPECT_TRUE(test, dcp_bl_swap_finish(&state, &swap, 42, true, true));
	KUNIT_EXPECT_EQ(test, dcp_bl_nits(state.actual_q16), 433U);
	KUNIT_EXPECT_FALSE(test, dcp_bl_swap_finish(&state, &swap, 42, true, false));
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, FADE_TEST_START, 250));
	KUNIT_ASSERT_EQ(test, dcp_bl_swap_prepare(&state, &swap, 43, true), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_swap_finish(&state, &swap, 43, true, false));
	KUNIT_EXPECT_EQ(test, dcp_bl_nits(state.actual_q16), 433U);
	KUNIT_EXPECT_EQ(test, dcp_bl_retry_delay(&state), 100U);
	KUNIT_ASSERT_EQ(test, dcp_bl_swap_prepare(&state, &swap, 44, true), 0);
	KUNIT_EXPECT_FALSE(test, dcp_bl_swap_finish(&state, &swap, 44, true, true));
	KUNIT_EXPECT_TRUE(test, dcp_bl_swap_finish(&state, &swap, 44, false, true));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 600 * DCP_BL_NIT);
	/* A lit zero is a valid request, with the same fade as the Neo. */
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 0, FADE_TEST_START + 1000000), 0);
	KUNIT_EXPECT_TRUE(test, fade_test_step(&state, FADE_TEST_START + 1000000, 125));
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 75U);
	KUNIT_EXPECT_FALSE(test, fade_test_step(&state, FADE_TEST_START + 1000000, 250));
	KUNIT_EXPECT_EQ(test, state.level_q16, 0U);
}

static void backlight_desktop_power_resets_retries_test(struct kunit *test)
{
	struct dcp_backlight_state state = {};
	struct dcp_backlight_swap swap = {};
	unsigned int i;

	/* Uncontrolled desktop state stays uncontrolled and clean on power cycles. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, false, 0, true, 300), 0);
	state.preserve_inherited = true;
	dcp_bl_desktop_power(&state, false);
	KUNIT_EXPECT_TRUE(test, state.dpms_off);
	KUNIT_EXPECT_FALSE(test, state.controlled);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	dcp_bl_desktop_power(&state, true);
	KUNIT_EXPECT_FALSE(test, state.dpms_off);
	KUNIT_EXPECT_FALSE(test, state.controlled);
	KUNIT_EXPECT_FALSE(test, state.dirty);

	/* Exhaust the retry budget before display power-off. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 300, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 500, false, false), 0);
	for (i = 0; i <= DCP_BL_RETRY_MAX; i++) {
		KUNIT_ASSERT_EQ(test, dcp_bl_swap_prepare(&state, &swap, 10 + i, true), 0);
		KUNIT_EXPECT_TRUE(test, dcp_bl_swap_finish(&state, &swap, 10 + i, true, false));
	}
	KUNIT_EXPECT_EQ(test, state.retries, (u8)(DCP_BL_RETRY_MAX + 1));
	KUNIT_EXPECT_EQ(test, dcp_bl_retry_delay(&state), 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_retry_exhausted_report(&state));
	KUNIT_EXPECT_FALSE(test, dcp_bl_retry_exhausted_report(&state));

	/* Power-off and power-on re-arm the retry budget and exhaustion report. */
	dcp_bl_desktop_power(&state, false);
	KUNIT_EXPECT_TRUE(test, state.dpms_off);
	KUNIT_EXPECT_EQ(test, state.retries, 0U);
	KUNIT_EXPECT_FALSE(test, state.retry_report);
	KUNIT_EXPECT_TRUE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);

	dcp_bl_desktop_power(&state, true);
	KUNIT_EXPECT_FALSE(test, state.dpms_off);
	KUNIT_EXPECT_EQ(test, state.retries, 0U);
	KUNIT_EXPECT_TRUE(test, state.dirty);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 500U);

	for (i = 0; i <= DCP_BL_RETRY_MAX; i++) {
		KUNIT_ASSERT_EQ(test, dcp_bl_swap_prepare(&state, &swap, 20 + i, true), 0);
		KUNIT_EXPECT_TRUE(test, dcp_bl_swap_finish(&state, &swap, 20 + i, true, false));
		KUNIT_EXPECT_EQ(test, dcp_bl_retry_delay(&state),
				i < DCP_BL_RETRY_MAX ? (DCP_BL_RETRY_BASE_MS << i) : 0U);
	}
	KUNIT_EXPECT_TRUE(test, dcp_bl_retry_exhausted_report(&state));

	/* An unread retry_report is cleared by a desktop power cycle. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 300, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, false, false), 0);
	for (i = 0; i <= DCP_BL_RETRY_MAX; i++) {
		KUNIT_ASSERT_EQ(test, dcp_bl_swap_prepare(&state, &swap, 30 + i, true), 0);
		KUNIT_EXPECT_TRUE(test, dcp_bl_swap_finish(&state, &swap, 30 + i, true, false));
	}
	KUNIT_EXPECT_TRUE(test, state.retry_report);
	dcp_bl_desktop_power(&state, false);
	KUNIT_EXPECT_EQ(test, state.retries, 0U);
	KUNIT_EXPECT_FALSE(test, state.retry_report);
	dcp_bl_desktop_power(&state, true);

	/* S2R reset drops both the in-flight state and the pending desktop swap. */
	KUNIT_ASSERT_EQ(test, dcp_bl_swap_prepare(&state, &swap, 40, true), 0);
	KUNIT_EXPECT_TRUE(test, state.in_flight);
	KUNIT_EXPECT_TRUE(test, swap.pending);
	dcp_bl_swap_reset(&state, &swap);
	KUNIT_EXPECT_FALSE(test, state.in_flight);
	KUNIT_EXPECT_FALSE(test, swap.pending);
	KUNIT_EXPECT_EQ(test, state.retries, 0U);
	KUNIT_EXPECT_FALSE(test, state.retry_report);
	KUNIT_EXPECT_FALSE(test, dcp_bl_swap_finish(&state, &swap, 40, true, true));
}

/* A desktop 26.x power-on that ends a sleep presents the level, not the suspend's 0. */
static void backlight_desktop_resume_lit_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, true, 400, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, false, false), 0);
	/* The backlight core's suspend, then the CRTC's power-off. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, true, true), 0);
	dcp_bl_desktop_power(&state, false);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	/* The resume's power-on comes before the core's resume. */
	dcp_bl_desktop_power(&state, true);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 400U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	/* The core's resume then changes nothing; a blank of the user's own comes back. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state.dirty);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 400, true, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);
	/* A power cycle outside a sleep keeps that blank. */
	dcp_bl_desktop_power(&state, false);
	dcp_bl_desktop_power(&state, true);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 0U);

	/* As after dcp_bl_wake_lit(): the core's resume keeps a loader level below the floor. */
	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 1000, true, 4, false, 0), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_set_minimum(&state, 10), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, true, true), 0);
	dcp_bl_desktop_power(&state, false);
	dcp_bl_desktop_power(&state, true);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 4U);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(&state, 4, false, false), 0);
	KUNIT_EXPECT_EQ(test, state.target, 10U);
}

static void backlight_reports_keep_target_test(struct kunit *test)
{
	struct dcp_backlight_state state;
	struct dcp_backlight_present present;
	u64 now = FADE_TEST_START + 117000;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(&state, 600, false, 0, true, 300), 0);
	state.fade = true;
	KUNIT_EXPECT_TRUE(test, dcp_bl_report(&state, 100));
	KUNIT_EXPECT_EQ(test, state.actual_q16, 100 * DCP_BL_NIT);
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 600, FADE_TEST_START), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_fade_step(&state, now));
	KUNIT_EXPECT_FALSE(test, dcp_bl_report(&state, 50));
	KUNIT_EXPECT_EQ(test, state.target, 600U);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 279U);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 100 * DCP_BL_NIT);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_FALSE(test, dcp_bl_report(&state, 600));
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, dcp_bl_nits(state.actual_q16), 279U);
	/* A target that moved less than the panel leaves its speed: 92 ms. */
	KUNIT_ASSERT_EQ(test, fade_test_write(&state, 500, now), 0);
	KUNIT_EXPECT_FALSE(test, dcp_bl_report(&state, 100));
	KUNIT_EXPECT_TRUE(test, dcp_bl_fade_step(&state, now + 46000));
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(&state), 379U);
	KUNIT_EXPECT_FALSE(test, dcp_bl_fade_step(&state, now + 93000));
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(&state, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(&state, present.sequence, true));
	KUNIT_EXPECT_FALSE(test, dcp_bl_report(&state, 200));
	KUNIT_EXPECT_EQ(test, state.reported, 200U);
	KUNIT_EXPECT_EQ(test, state.target, 500U);
	KUNIT_EXPECT_EQ(test, state.actual_q16, 500 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, state.dirty);
}


/* Synthetic panel: a 1200 nit peak and a potential headroom of 8.0. */
#define EDR_TEST_PEAK		1200U
#define EDR_TEST_CEILING	0x80000U

static void edr_ceiling_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, dcp_edr_ceiling(0), 0U);
	KUNIT_EXPECT_EQ(test, dcp_edr_ceiling(0x8000), 0U);
	KUNIT_EXPECT_EQ(test, dcp_edr_ceiling(0x10000), 0U);
	KUNIT_EXPECT_EQ(test, dcp_edr_ceiling(0x18000), 1500U);
	KUNIT_EXPECT_EQ(test, dcp_edr_ceiling(EDR_TEST_CEILING), 8000U);
	KUNIT_EXPECT_EQ(test, dcp_edr_ceiling(U32_MAX), 65535999U);
}

/*
 * HDR on the built-in panel: by default only when the firmware can clear a
 * leftover layer-0 SDR colour curve.
 */
static void dcp_panel_hdr_offer_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, dcp_panel_hdr_offer(-1, true, true));
	KUNIT_EXPECT_FALSE(test, dcp_panel_hdr_offer(-1, true, false));
	KUNIT_EXPECT_FALSE(test, dcp_panel_hdr_offer(0, true, true));
	KUNIT_EXPECT_FALSE(test, dcp_panel_hdr_offer(0, true, false));
	KUNIT_EXPECT_TRUE(test, dcp_panel_hdr_offer(1, true, true));
	KUNIT_EXPECT_TRUE(test, dcp_panel_hdr_offer(1, true, false));
	/* A panel without headroom, or firmware without EDR: never. */
	KUNIT_EXPECT_FALSE(test, dcp_panel_hdr_offer(-1, false, true));
	KUNIT_EXPECT_FALSE(test, dcp_panel_hdr_offer(0, false, true));
	KUNIT_EXPECT_FALSE(test, dcp_panel_hdr_offer(1, false, true));
}

static void edr_target_test(struct kunit *test)
{
	u32 ceiling = dcp_edr_ceiling(EDR_TEST_CEILING);
	u32 zero_sdr = 0;

	/* Bright SDR white: the peak sets the headroom. */
	KUNIT_EXPECT_EQ(test, dcp_edr_target(EDR_TEST_PEAK, 400, ceiling), 3000U);
	KUNIT_EXPECT_EQ(test, dcp_edr_target(EDR_TEST_PEAK, 150, ceiling), 8000U);
	/* Dim SDR white: the ceiling does, never peak / sdr. */
	KUNIT_EXPECT_EQ(test, dcp_edr_target(EDR_TEST_PEAK, 6, ceiling), 8000U);
	KUNIT_EXPECT_EQ(test, dcp_edr_target(EDR_TEST_PEAK, 1, ceiling), 8000U);
	KUNIT_EXPECT_EQ(test, dcp_edr_target(EDR_TEST_PEAK, 6, 0), 200000U);
	/* No headroom above the peak, and none to give with no SDR white. */
	KUNIT_EXPECT_EQ(test, dcp_edr_target(EDR_TEST_PEAK, 1200, ceiling), 1000U);
	KUNIT_EXPECT_EQ(test, dcp_edr_target(EDR_TEST_PEAK, 1500, ceiling), 1000U);
	KUNIT_EXPECT_EQ(test, dcp_edr_target(EDR_TEST_PEAK, READ_ONCE(zero_sdr), ceiling), 1000U);
	KUNIT_EXPECT_EQ(test, dcp_edr_target(10000, 1, 0), 10000000U);
}

/*
 * Present a fade of SDR white from @from to @to in @steps swaps, as the
 * backlight fade does, then @extra swaps at the new level, and return the
 * number of swaps whose panel level moved against the fade.
 */
static unsigned int edr_fade(struct kunit *test, u32 *hm, u32 ceiling,
			     u32 from, u32 to, unsigned int steps,
			     unsigned int extra, u32 *last_bri)
{
	u32 prev = from, bri = (u64)from * *hm / DCP_EDR_UNITY;
	unsigned int reversals = 0;

	for (unsigned int i = 1; i <= steps + extra; i++) {
		u32 sdr = i >= steps ? to :
			(from > to ? from - (from - to) * i / steps :
				     from + (to - from) * i / steps);
		u32 target = dcp_edr_target(EDR_TEST_PEAK, sdr, ceiling);
		u32 next = dcp_edr_next(*hm, target, prev, sdr);
		u32 level = (u64)sdr * next / DCP_EDR_UNITY;

		KUNIT_EXPECT_LE(test, next, max(target, *hm));
		/* Allow the rounding of the headroom and of the level. */
		u32 slack = max(1U, bri / 200);

		if ((from > to && level > bri + slack) ||
		    (from < to && level + slack < bri))
			reversals++;
		*hm = next;
		prev = sdr;
		bri = level;
	}
	*last_bri = bri;
	return reversals;
}

static void edr_low_end_steady_test(struct kunit *test)
{
	u32 ceiling = dcp_edr_ceiling(EDR_TEST_CEILING);
	u32 hm = dcp_edr_target(EDR_TEST_PEAK, 35, ceiling), bri;

	/* At the ceiling below 150 nits: a fade only moves the panel level. */
	KUNIT_EXPECT_EQ(test, edr_fade(test, &hm, ceiling, 35, 6, 15, 0, &bri), 0U);
	KUNIT_EXPECT_EQ(test, hm, 8000U);
	KUNIT_EXPECT_EQ(test, bri, 48U);
	/* Swaps at the floor, e.g. for an OSD, change nothing. */
	for (unsigned int i = 0; i < 200; i++)
		KUNIT_EXPECT_EQ(test, dcp_edr_next(hm, dcp_edr_target(EDR_TEST_PEAK, 6, ceiling),
						   6, 6), hm);
}

static void edr_fade_monotonic_test(struct kunit *test)
{
	u32 ceilings[] = { dcp_edr_ceiling(EDR_TEST_CEILING), 0 };

	for (unsigned int c = 0; c < ARRAY_SIZE(ceilings); c++) {
		u32 ceiling = ceilings[c];
		u32 hm = dcp_edr_target(EDR_TEST_PEAK, 400, ceiling), bri;

		/* Down: the panel level holds, then follows SDR white down. */
		KUNIT_EXPECT_EQ(test, edr_fade(test, &hm, ceiling, 400, 6, 15, 300, &bri), 0U);
		KUNIT_EXPECT_EQ(test, hm, dcp_edr_target(EDR_TEST_PEAK, 6, ceiling));
		KUNIT_EXPECT_EQ(test, bri, (u32)((u64)6 * hm / DCP_EDR_UNITY));
		/* Up: the headroom drops at once and the level only rises. */
		KUNIT_EXPECT_EQ(test, edr_fade(test, &hm, ceiling, 6, 400, 15, 10, &bri), 0U);
		KUNIT_EXPECT_EQ(test, hm, 3000U);
		KUNIT_EXPECT_EQ(test, bri, EDR_TEST_PEAK);
		/* One step at a time between near levels. */
		KUNIT_EXPECT_EQ(test, edr_fade(test, &hm, ceiling, 400, 300, 15, 50, &bri), 0U);
		KUNIT_EXPECT_EQ(test, hm, 4000U);
	}
}

static void edr_start_ramp_test(struct kunit *test)
{
	u32 ceiling = dcp_edr_ceiling(EDR_TEST_CEILING);
	u32 target = dcp_edr_target(EDR_TEST_PEAK, 6, ceiling);
	u32 hm = DCP_EDR_UNITY;
	unsigned int swaps = 0;

	/* EDR starting at a steady level rises one step per swap. */
	while (hm < target) {
		u32 next = dcp_edr_next(hm, target, 6, 6);

		KUNIT_ASSERT_GT(test, next, hm);
		KUNIT_EXPECT_LE(test, next, hm * DCP_EDR_STEP_UP / DCP_EDR_UNITY + 1);
		hm = next;
		KUNIT_ASSERT_LT(test, ++swaps, 100U);
	}
	KUNIT_EXPECT_EQ(test, hm, target);
	/* Ending EDR returns to 1.0 in one swap. */
	KUNIT_EXPECT_EQ(test, dcp_edr_next(hm, DCP_EDR_UNITY, 6, 6), DCP_EDR_UNITY);
}

/* Swaps @us apart from @from to @to; returns their number, each step checked. */
static unsigned int edr_timed_ramp(struct kunit *test, u32 from, u32 to, u32 us,
				   u32 lo, u32 hi)
{
	u32 cap = max(from, to), hm = from;
	unsigned int swaps = 0;

	while (hm != to) {
		u32 next = dcp_edr_next_timed(hm, to, cap, 60, 60, us);
		u32 ratio = div_u64((u64)next * 100000, hm);

		/* Each step's ratio x100000, but for the last one. */
		if (next != to) {
			KUNIT_EXPECT_GE(test, ratio, lo);
			KUNIT_EXPECT_LE(test, ratio, hi);
		}
		hm = next;
		KUNIT_ASSERT_LT(test, ++swaps, 1000U);
	}
	return swaps;
}

static void edr_timed_ramp_test(struct kunit *test)
{
	/* macOS's ramp up: x1.0555 per 24 Hz frame, 1.2 to 16 in 2.0 s. */
	KUNIT_EXPECT_EQ(test, edr_timed_ramp(test, 1200, 16000, 41667, 105450, 105650), 49U);
	/* Down: x0.9893 per 120 Hz refresh, 16 to 1.2 in 2.0 s. */
	KUNIT_EXPECT_EQ(test, edr_timed_ramp(test, 16000, 1200, 8333, 98800, 98980), 237U);
	/* The rate is in time: 1.0 to 16 in about 2.15 s at any cadence. */
	KUNIT_EXPECT_EQ(test, edr_timed_ramp(test, 1000, 16000, 12000, 101400, 101700), 181U);
	KUNIT_EXPECT_EQ(test, edr_timed_ramp(test, 1000, 16000, DCP_EDR_HOLDOFF_US,
					     106600, 106700), 43U);
	/* No time yet: still one step. */
	KUNIT_EXPECT_EQ(test, dcp_edr_next_timed(1000, 16000, 16000, 60, 60, 0), 1001U);
	KUNIT_EXPECT_EQ(test, dcp_edr_next_timed(16000, 1000, 16000, 60, 60, 0), 15999U);
	KUNIT_EXPECT_EQ(test, dcp_edr_next_timed(16000, 16000, 16000, 60, 60, 8333), 16000U);
}

static void edr_timed_limits_test(struct kunit *test)
{
	/* Above what the peak leaves, at once: SDR white rose to 200 nits. */
	KUNIT_EXPECT_EQ(test, dcp_edr_next_timed(16000, 8000, 8000, 60, 200, 8333), 8000U);
	KUNIT_EXPECT_EQ(test, dcp_edr_next_timed(12000, 1000, 8000, 60, 200, 8333), 8000U);
	/* SDR white falling mid-ramp holds the panel level, up to the target. */
	KUNIT_EXPECT_EQ(test, dcp_edr_next_timed(4000, 16000, 16000, 60, 50, 8333), 4800U);
	KUNIT_EXPECT_EQ(test, dcp_edr_next_timed(15000, 16000, 16000, 60, 30, 8333), 16000U);
}

/*
 * DAC firmware after a boot with display power cycles (J414s, 13.5) and
 * after a system sleep.  The report goes to 0 with the power-off present
 * and no report follows the one that lights the panel again; both
 * sequences must end at the level the panel shows.
 */
static void backlight_presented_boot_resume_test(struct kunit *test)
{
	struct dcp_bl_presented boot = {}, resume = {};
	int reported;

	/* Fresh boot: only the loader's level is known, from its report. */
	reported = 140;
	KUNIT_EXPECT_EQ(test, dcp_bl_presented_actual(&boot, reported), 140);
	/* systemd-backlight restores 500, and a present carries it. */
	dcp_bl_presented_set(&boot, 500);
	KUNIT_EXPECT_EQ(test, dcp_bl_presented_actual(&boot, reported), 500);
	/* DPMS off: the clear swap takes the panel to 0, and the firmware says so. */
	dcp_bl_presented_set(&boot, 0);
	reported = 0;
	KUNIT_EXPECT_EQ(test, dcp_bl_presented_actual(&boot, reported), 0);
	/* DPMS on: the first present carries 500 again; no report follows. */
	dcp_bl_presented_set(&boot, 500);
	KUNIT_EXPECT_EQ(test, dcp_bl_presented_actual(&boot, reported), 500);

	/* System sleep: the backlight core presents 0, then the clear swap. */
	dcp_bl_presented_set(&resume, 500);
	dcp_bl_presented_set(&resume, 0);
	reported = 0;
	dcp_bl_presented_set(&resume, 0);
	/* Power-on carries the core's 0; the core's resume then presents 500. */
	dcp_bl_presented_set(&resume, 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_presented_actual(&resume, reported), 0);
	dcp_bl_presented_set(&resume, 500);
	reported = 500;
	KUNIT_EXPECT_EQ(test, dcp_bl_presented_actual(&resume, reported), 500);

	/* Boot ends in the state resume does, even with a stale 0 report. */
	KUNIT_EXPECT_EQ(test, dcp_bl_presented_actual(&boot, 0),
			dcp_bl_presented_actual(&resume, 500));
}

static struct kunit_case backlight_cases[] = {
	KUNIT_CASE(backlight_presented_boot_resume_test),
	KUNIT_CASE(backlight_reports_keep_target_test),
	KUNIT_CASE(backlight_millinits_takeover_test),
	KUNIT_CASE(backlight_takeover_test),
	KUNIT_CASE(backlight_range_test),
	KUNIT_CASE(backlight_floor_test),
	KUNIT_CASE(backlight_dpms_cycles_test),
	KUNIT_CASE(backlight_blanked_target_test),
	KUNIT_CASE(backlight_suspend_test),
	KUNIT_CASE(backlight_m4_resume_dpms_order_test),
	KUNIT_CASE(backlight_surface_and_busy_test),
	KUNIT_CASE(backlight_reject_test),
	KUNIT_CASE(backlight_inflight_dpms_test),
	KUNIT_CASE(backlight_resend_test),
	KUNIT_CASE(backlight_fallback_test),
	KUNIT_CASE(backlight_unknown_takeover_test),
	KUNIT_CASE(backlight_first_change_fades_test),
	KUNIT_CASE(backlight_fallback_same_level_test),
	KUNIT_CASE(backlight_seed_known_test),
	KUNIT_CASE(backlight_desktop_swap_test),
	KUNIT_CASE(backlight_desktop_power_resets_retries_test),
	KUNIT_CASE(backlight_desktop_resume_lit_test),
	KUNIT_CASE(backlight_fade_test),
	KUNIT_CASE(backlight_fade_restart_test),
	KUNIT_CASE(backlight_fade_blank_test),
	KUNIT_CASE(backlight_lightness_test),
	KUNIT_CASE(backlight_fade_even_test),
	KUNIT_CASE(backlight_fade_desktop_test),
	KUNIT_CASE(backlight_fade_keys_test),
	KUNIT_CASE(backlight_fade_slider_test),
	KUNIT_CASE(backlight_fade_presents_test),
	KUNIT_CASE(backlight_binary64_test),
	KUNIT_CASE(edr_ceiling_test),
	KUNIT_CASE(dcp_panel_hdr_offer_test),
	KUNIT_CASE(edr_target_test),
	KUNIT_CASE(edr_low_end_steady_test),
	KUNIT_CASE(edr_fade_monotonic_test),
	KUNIT_CASE(edr_start_ramp_test),
	KUNIT_CASE(edr_timed_ramp_test),
	KUNIT_CASE(edr_timed_limits_test),
	{}
};

static struct kunit_suite backlight_suite = {
	.name = "apple-dcp-backlight",
	.test_cases = backlight_cases,
};

kunit_test_suite(backlight_suite);

MODULE_DESCRIPTION("KUnit tests for the Apple DCP backlight");
MODULE_LICENSE("Dual MIT/GPL");
