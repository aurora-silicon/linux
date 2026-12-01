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

/*
 * Verify T6041 runtime DPMS gating and suspend/resume serialization:
 * - dcp_t6041_dpms_capable() requires sleep_host_stop, main_chain, and on
 *   firmware 27.x a method table containing dcpep_unnamed_500.
 * - dcp_dpms_power_cycles() refuses while a system sleep target is active.
 * - Suspending and resuming (s2idle or deep) while dpms_powered_off stays set
 *   keeps internal DCP down until DPMS on.
 */
static void dcp_t6041_dpms_policy(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	struct dcp_t6041_chain main_chain = { .is_main = true, .name = "disp0" };
	struct device dev = {};
	const struct dcp_method_entry *methods = iomfb_v27_methods("27.2.0");
	bool saved_stop = dcp_sleep_host_stop;
	struct apple_dcp *saved_host = dcp_t6041_host;
	bool saved_down = dcp_t6041_down;
	bool saved_words = dcp_t6041_words;
	bool saved_int_down = dcp_t6041_internal_down;
	bool saved_int_words = dcp_t6041_internal_words;
	bool saved_s2idle = dcp_t6041_s2idle_down;
#ifdef CONFIG_SUSPEND
	suspend_state_t saved_pm = pm_suspend_target_state;
#endif

	KUNIT_ASSERT_NOT_NULL(test, host);
	KUNIT_ASSERT_NOT_NULL(test, methods);
	mutex_init(&host->s2r_prewarm_lock);
	dev_set_drvdata(&dev, host);
	host->dev = &dev;
	host->rtk = (struct apple_rtkit *)0x1;
	host->fw_compat = DCP_FIRMWARE_V_27_0;

	WRITE_ONCE(dcp_sleep_host_stop, true);
	WRITE_ONCE(dcp_t6041_host, host);
#ifdef CONFIG_SUSPEND
	pm_suspend_target_state = PM_SUSPEND_ON;
#endif

	/* Missing sleep_host_stop, main_chain, or v27_methods -> not capable. */
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dpms_capable(host));
	host->sleep_host_stop = true;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dpms_capable(host));
	host->t6041_power.main_chain = &main_chain;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dpms_capable(host));
	host->v27_methods = methods;
	KUNIT_EXPECT_TRUE(test, dcp_t6041_dpms_capable(host));
	/* T6040 (M4 Pro) has the same display-power block: capable too. */
	host->t6041_power.t6040 = true;
	KUNIT_EXPECT_TRUE(test, dcp_t6041_dpms_capable(host));
	host->t6041_power.t6040 = false;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_cycles(host));

#ifdef CONFIG_SUSPEND
	/* Active system suspend target suppresses runtime DPMS power cycling. */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_cycles(host));
	pm_suspend_target_state = PM_SUSPEND_MEM;
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_cycles(host));
	pm_suspend_target_state = PM_SUSPEND_ON;
#endif

	/* Deep-sleep resume and s2idle resume keep a DPMS-off panel powered off. */
	host->dpms_powered_off = true;
	WRITE_ONCE(host->s2r_fw_down, true);
	WRITE_ONCE(dcp_t6041_internal_down, true);
	dcp_t6041_internal_words = true;
	dcp_t6041_s2idle_down = true;
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(true), 0);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_internal_words);
	KUNIT_EXPECT_TRUE(test, host->dpms_powered_off);

	KUNIT_EXPECT_EQ(test, dcp_t6041_start_one(&dev, NULL), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_internal_words);
	KUNIT_EXPECT_TRUE(test, host->dpms_powered_off);

	/*
	 * Firmware-27 soft DPMS must be a no-op once T6041 DPMS has powered
	 * the coprocessor off, even with crashed clear so DPMS-on can pass
	 * dcp_crtc_atomic_check().
	 */
	WRITE_ONCE(host->crashed, false);
	WRITE_ONCE(host->ext_dead, false);
	WRITE_ONCE(host->pipe_enabled_h17p, true);
	host->hw.adopt_live_session = true;
	scoped_guard(mutex, &host->s2r_prewarm_lock)
		dcp_v27_dpms_off_locked(host);
	KUNIT_EXPECT_FALSE(test, host->v27_dpms_soft_off);

#ifdef CONFIG_SUSPEND
	pm_suspend_target_state = saved_pm;
#endif
	WRITE_ONCE(dcp_sleep_host_stop, saved_stop);
	WRITE_ONCE(dcp_t6041_host, saved_host);
	WRITE_ONCE(dcp_t6041_down, saved_down);
	dcp_t6041_words = saved_words;
	WRITE_ONCE(dcp_t6041_internal_down, saved_int_down);
	dcp_t6041_internal_words = saved_int_words;
	dcp_t6041_s2idle_down = saved_s2idle;
}

/*
 * Runtime idle gating of the DP2HDMI converter rail requires the fixed HDMI
 * PHY to be off, no active Type-C route on the pipe, HPD definitively low,
 * and no prior idle-off transition.
 */
static void dcp_t6041_dp2hdmi_idle_guards(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	void *sentinel = dcp;

	KUNIT_ASSERT_NOT_NULL(test, dcp);

	/* Missing fixed HDMI prerequisites. */
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));

	dcp->desktop_external = true;
	dcp->fixed_phy = sentinel;
	dcp->hdmi_hpd = sentinel;
	dcp->dp2hdmi_pwren = sentinel;

	/* Never drop the converter rail while the fixed DP PHY is still powered. */
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));

	dcp->t6040_fixed_phy_off = true;

	/* Never drop when HPD is high (plugged) or unreadable (negative error). */
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 1));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, -EIO));

	/* Never drop if the pipe has been lent to a Type-C route. */
	dcp->active_typec_route = sentinel;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));
	dcp->active_typec_route = NULL;

	/* All preconditions satisfied with HPD low. */
	KUNIT_EXPECT_TRUE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));

	/* Once dropped, the guard prevents double-toggling. */
	dcp->dp2hdmi_idle_off = true;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));

	/* Restore clears the guard cleanly even without a GPIO handle. */
	dcp->dp2hdmi_pwren = NULL;
	dcp_t6041_dp2hdmi_idle_restore(dcp, false);
	KUNIT_EXPECT_FALSE(test, dcp->dp2hdmi_idle_off);
}

static struct kunit_case dcp_t6041_wake_cases[] = {
	KUNIT_CASE(dcp_t6041_wake_shown_swap),
	KUNIT_CASE(dcp_t6041_s2idle_guards),
	KUNIT_CASE(dcp_t6041_dpms_policy),
	KUNIT_CASE(dcp_t6041_dp2hdmi_idle_guards),
	{}
};

static struct kunit_suite dcp_t6041_wake_suite = {
	.name = "apple-dcp-t6041-wake",
	.test_cases = dcp_t6041_wake_cases,
};
kunit_test_suite(dcp_t6041_wake_suite);
