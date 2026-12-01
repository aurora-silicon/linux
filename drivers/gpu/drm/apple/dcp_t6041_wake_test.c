// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <kunit/test.h>

/* The plane-only commit after a T6041 wake counts only the shown completion of its own swap. */
static void dcp_t6041_wake_shown_swap(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_wake_swap_mark mark;
	u32 swap;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	WRITE_ONCE(dcp->started_swap_id, 7);
	dcp_note_swap_complete(dcp, 7, true);
	dcp_wake_swap_mark(dcp, &mark);

	/* No swap started by the commit. */
	KUNIT_EXPECT_FALSE(test, dcp_wake_swap_shown(dcp, &mark, &swap));

	/* The commit's swap completes with shown clear: not counted. */
	WRITE_ONCE(dcp->started_swap_id, 8);
	dcp_note_swap_complete(dcp, 8, false);
	KUNIT_EXPECT_FALSE(test, dcp_wake_swap_shown(dcp, &mark, &swap));
	KUNIT_EXPECT_EQ(test, swap, 8U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp->shown_swaps), 1);

	/* A late shown completion of the older swap. */
	dcp_note_swap_complete(dcp, 7, true);
	KUNIT_EXPECT_FALSE(test, dcp_wake_swap_shown(dcp, &mark, &swap));

	/* The commit's own swap shown. */
	dcp_note_swap_complete(dcp, 8, true);
	KUNIT_EXPECT_TRUE(test, dcp_wake_swap_shown(dcp, &mark, &swap));
}

/*
 * Verify T6041 s2idle no-op guards when host-stop is disabled or when the
 * internal DCP is already down, ensuring no double-stop or state corruption.
 */
static void dcp_t6041_s2idle_guards(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	bool saved_stop = dcp_sleep_host_stop;
	struct apple_dcp *saved_host = dcp_t6041_host;
	bool saved_down = dcp_t6041_down;
	bool saved_words = dcp_t6041_words;
	bool saved_int_down = dcp_t6041_internal_down;
	bool saved_int_words = dcp_t6041_internal_words;
	bool saved_s2idle = dcp_t6041_s2idle_down;

	KUNIT_ASSERT_NOT_NULL(test, host);
	mutex_init(&host->s2r_prewarm_lock);
	host->sleep_host_stop = true;

	/* Without host-stop enabled, s2idle start/stop are clean no-ops. */
	WRITE_ONCE(dcp_sleep_host_stop, false);
	WRITE_ONCE(dcp_t6041_host, NULL);
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(false), 0);
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(true), 0);

	/* Missing main_chain or fw-27 A500 tag must bail out before stopping firmware. */
	WRITE_ONCE(dcp_sleep_host_stop, true);
	WRITE_ONCE(dcp_t6041_host, host);
	WRITE_ONCE(dcp_t6041_down, false);
	WRITE_ONCE(dcp_t6041_internal_down, false);
	dcp_t6041_internal_words = false;
	dcp_t6041_s2idle_down = false;
	host->fw_compat = DCP_FIRMWARE_V_27_0;
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(false), 0);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));

	/* When internal DCP and power words are already down, s2idle stop skips. */
	WRITE_ONCE(dcp_sleep_host_stop, true);
	WRITE_ONCE(dcp_t6041_host, host);
	WRITE_ONCE(dcp_t6041_down, false);
	dcp_t6041_words = false;
	WRITE_ONCE(dcp_t6041_internal_down, true);
	dcp_t6041_internal_words = true;
	dcp_t6041_s2idle_down = false;

	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(false), 0);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_internal_words);

	/* Resume when s2idle did not take internal down leaves it untouched. */
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(true), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_internal_words);

	/* Host release resets all T6041 power-state flags cleanly. */
	dcp_t6041_s2idle_down = true;
	WRITE_ONCE(dcp_t6041_down, true);
	dcp_t6041_words = true;
	dcp_t6041_host_release(host);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_sleep_host_stop));
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(dcp_t6041_host), NULL);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_down));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_words);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_internal_words);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);

	WRITE_ONCE(dcp_sleep_host_stop, saved_stop);
	WRITE_ONCE(dcp_t6041_host, saved_host);
	WRITE_ONCE(dcp_t6041_down, saved_down);
	dcp_t6041_words = saved_words;
	WRITE_ONCE(dcp_t6041_internal_down, saved_int_down);
	dcp_t6041_internal_words = saved_int_words;
	dcp_t6041_s2idle_down = saved_s2idle;
}

static struct kunit_case dcp_t6041_wake_cases[] = {
	KUNIT_CASE(dcp_t6041_wake_shown_swap),
	KUNIT_CASE(dcp_t6041_s2idle_guards),
	{}
};

static struct kunit_suite dcp_t6041_wake_suite = {
	.name = "apple-dcp-t6041-wake",
	.test_cases = dcp_t6041_wake_cases,
};
kunit_test_suite(dcp_t6041_wake_suite);
