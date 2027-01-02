// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <kunit/static_stub.h>
#include <kunit/test.h>
#ifdef CONFIG_APPLE_SOC_SLEEP
#include "dcp-sleep-internal.h"
#endif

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

static void dcp_t6041_wake_test_noop_work(struct work_struct *work)
{
}

struct dcp_t6041_start_hw_stub_ctx {
	unsigned int calls;
	int ret;
	bool clear_internal_down;
};

static struct dcp_t6041_start_hw_stub_ctx *dcp_t6041_start_hw_stub_cur;

static int dcp_t6041_start_internal_hw_stub(struct apple_dcp *dcp, bool cold)
{
	struct dcp_t6041_start_hw_stub_ctx *ctx = dcp_t6041_start_hw_stub_cur;

	ctx->calls++;
	if (!ctx->ret || ctx->clear_internal_down) {
		WRITE_ONCE(dcp->crashed, false);
		WRITE_ONCE(dcp->ext_dead, false);
		WRITE_ONCE(dcp->s2r_fw_down, false);
		WRITE_ONCE(dcp_t6041_internal_down, false);
		dcp_t6041_internal_words = false;
	}
	return ctx->ret;
}

/*
 * Verify T6041 runtime DPMS gating and suspend/resume serialization:
 * - dcp_t6041_dpms_capable() requires sleep_host_stop, main_chain, and on
 *   firmware 27.x a method table containing dcpep_unnamed_500.
 * - dcp_dpms_power_cycles() refuses while a system sleep target is active.
 * - Suspending and resuming (s2idle or deep) while dpms_powered_off stays set
 *   keeps internal DCP down until DPMS on, unless crashed is set.
 * - Runtime DPMS on clears dpms_powered_off so a later sleep does not skip
 *   resume with crashed left set.
 */
static void dcp_t6041_dpms_policy(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	struct dcp_t6041_chain main_chain = { .is_main = true, .name = "disp0" };
	struct device dev = {};
	const struct dcp_method_entry *methods = iomfb_v27_methods("27.2.0");
	struct dcp_t6041_start_hw_stub_ctx stub_ctx = {};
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
	INIT_WORK(&host->s2r_prewarm_work, dcp_t6041_wake_test_noop_work);
	INIT_DELAYED_WORK(&host->s2r_prewarm_off_wq, dcp_t6041_wake_test_noop_work);
	INIT_DELAYED_WORK(&host->dpms_ext_wq, dcp_t6041_wake_test_noop_work);
	dev_set_drvdata(&dev, host);
	host->dev = &dev;
	host->rtk = (struct apple_rtkit *)0x1;
	host->fw_compat = DCP_FIRMWARE_V_27_0;

	dcp_t6041_start_hw_stub_cur = &stub_ctx;
	kunit_activate_static_stub(test, dcp_t6041_start_internal_hw,
				   dcp_t6041_start_internal_hw_stub);

	WRITE_ONCE(dcp_sleep_host_stop, true);
	WRITE_ONCE(dcp_t6041_host, host);
	WRITE_ONCE(dcp_t6041_down, false);
	dcp_t6041_words = false;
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
	host->t6041_power.relink_ext = true;
	KUNIT_EXPECT_TRUE(test, dcp_t6041_dpms_capable(host));
	host->t6041_power.relink_ext = false;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_cycles(host));

#ifdef CONFIG_SUSPEND
	/* Active system suspend target suppresses runtime DPMS power cycling. */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_cycles(host));
	pm_suspend_target_state = PM_SUSPEND_MEM;
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_cycles(host));
	pm_suspend_target_state = PM_SUSPEND_ON;
#endif

	/* Deep-sleep and s2idle keep a healthy DPMS-off panel powered off. */
	WRITE_ONCE(host->crashed, false);
	host->dpms_powered_off = true;
	WRITE_ONCE(host->s2r_fw_down, true);
	WRITE_ONCE(dcp_t6041_internal_down, true);
	dcp_t6041_internal_words = true;
	dcp_t6041_s2idle_down = false;
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(false), 0);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(true), 0);
	KUNIT_EXPECT_EQ(test, stub_ctx.calls, 0U);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_internal_words);
	KUNIT_EXPECT_TRUE(test, host->dpms_powered_off);

	dcp_t6041_s2idle_down = true;
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(true), 0);
	KUNIT_EXPECT_EQ(test, stub_ctx.calls, 0U);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_internal_words);
	KUNIT_EXPECT_TRUE(test, host->dpms_powered_off);

	KUNIT_EXPECT_EQ(test, dcp_t6041_start_one(&dev, NULL), 0);
	KUNIT_EXPECT_EQ(test, stub_ctx.calls, 0U);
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

	/*
	 * Runtime DPMS on restarts internal hardware and clears dpms_powered_off
	 * so a later system sleep does not stop with dpms=false (setting
	 * crashed=true) and then skip resume.
	 */
	stub_ctx.calls = 0;
	stub_ctx.ret = 0;
	stub_ctx.clear_internal_down = false;
	host->dpms_powered_off = true;
	WRITE_ONCE(host->s2r_fw_down, true);
	WRITE_ONCE(dcp_t6041_internal_down, true);
	dcp_t6041_internal_words = true;
	dcp_dpms_power_on(host);
	KUNIT_EXPECT_EQ(test, stub_ctx.calls, 1U);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->crashed));

	/*
	 * If a previous DPMS on failed after warm restart (internal_down clear,
	 * ret != 0), dpms_powered_off must be cleared so the next sleep stops
	 * and restarts the running firmware instead of skipping resume.
	 */
	stub_ctx.calls = 0;
	stub_ctx.ret = -ETIMEDOUT;
	stub_ctx.clear_internal_down = true;
	host->dpms_powered_off = true;
	WRITE_ONCE(host->s2r_fw_down, true);
	WRITE_ONCE(dcp_t6041_internal_down, true);
	dcp_dpms_power_on(host);
	KUNIT_EXPECT_EQ(test, stub_ctx.calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(host->crashed));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);

	/*
	 * If crashed is set alongside dpms_powered_off and internal_down
	 * (e.g. an earlier DPMS on failed before warm restart), deep-sleep and
	 * s2idle resume must restart internal hardware and clear crashed so
	 * dcp_crtc_mode_fixup() does not reject every later modeset.
	 */
	stub_ctx.calls = 0;
	stub_ctx.ret = 0;
	stub_ctx.clear_internal_down = false;
	WRITE_ONCE(host->crashed, true);
	WRITE_ONCE(host->ext_dead, true);
	host->dpms_powered_off = true;
	WRITE_ONCE(host->s2r_fw_down, true);
	WRITE_ONCE(dcp_t6041_internal_down, true);
	dcp_t6041_internal_words = true;
	KUNIT_EXPECT_EQ(test, dcp_t6041_start_one(&dev, NULL), 0);
	KUNIT_EXPECT_EQ(test, stub_ctx.calls, 1U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->crashed));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->ext_dead));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);

	/*
	 * Simulate an early DPMS-on timeout that leaves internal_down,
	 * internal_words, dpms_powered_off, and crashed set while
	 * dcp_t6041_internal_start_locked() cleared s2idle_down: the next
	 * s2idle suspend must arm recovery so s2idle resume restarts internal
	 * hardware and clears crashed.
	 */
	stub_ctx.calls = 0;
	stub_ctx.ret = -ETIMEDOUT;
	stub_ctx.clear_internal_down = false;
	WRITE_ONCE(host->crashed, false);
	WRITE_ONCE(host->ext_dead, false);
	host->dpms_powered_off = true;
	WRITE_ONCE(host->s2r_fw_down, true);
	WRITE_ONCE(dcp_t6041_internal_down, true);
	dcp_t6041_internal_words = true;
	dcp_t6041_s2idle_down = false;
	dcp_dpms_power_on(host);
	KUNIT_EXPECT_EQ(test, stub_ctx.calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(host->crashed));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_internal_words);
	KUNIT_EXPECT_TRUE(test, host->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);

	stub_ctx.calls = 0;
	stub_ctx.ret = 0;
	WRITE_ONCE(host->ext_dead, true);
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(false), 0);
	KUNIT_EXPECT_TRUE(test, dcp_t6041_s2idle_down);
	KUNIT_EXPECT_EQ(test, dcp_t6041_s2idle(true), 0);
	KUNIT_EXPECT_EQ(test, stub_ctx.calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp_t6041_s2idle_down);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->crashed));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->ext_dead));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_internal_words);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);

	dcp_t6041_start_hw_stub_cur = NULL;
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

static void dcp_t6041_desktop_noop_work(struct work_struct *work)
{
}

struct dcp_t6041_desktop_dpms_ctx {
	unsigned int stop_calls;
	unsigned int start_calls;
	unsigned int pipe_off_calls;
	unsigned int pipe_on_calls;
	bool last_stop_dpms;
	int stop_ret;
	bool stop_leave_fw_down;
	int start_ret;
	bool start_clear_internal_down;
};

static struct dcp_t6041_desktop_dpms_ctx *dcp_t6041_desktop_dpms_cur;

static int dcp_t6041_desktop_stop_stub(struct apple_dcp *host, bool dpms)
{
	struct dcp_t6041_desktop_dpms_ctx *ctx = dcp_t6041_desktop_dpms_cur;

	ctx->stop_calls++;
	ctx->last_stop_dpms = dpms;
	if (!ctx->stop_ret) {
		WRITE_ONCE(host->s2r_fw_down, true);
		WRITE_ONCE(dcp_t6041_internal_down, true);
		dcp_t6041_internal_words = true;
		return 0;
	}
	if (ctx->stop_leave_fw_down) {
		WRITE_ONCE(host->s2r_fw_down, true);
		WRITE_ONCE(dcp_t6041_internal_down, true);
	}
	return ctx->stop_ret;
}

static int dcp_t6041_desktop_start_stub(struct apple_dcp *host, bool cold)
{
	struct dcp_t6041_desktop_dpms_ctx *ctx = dcp_t6041_desktop_dpms_cur;

	ctx->start_calls++;
	if (!ctx->start_ret || ctx->start_clear_internal_down) {
		WRITE_ONCE(host->crashed, false);
		WRITE_ONCE(host->ext_dead, false);
		WRITE_ONCE(host->s2r_fw_down, false);
		WRITE_ONCE(dcp_t6041_internal_down, false);
		dcp_t6041_internal_words = false;
	}
	return ctx->start_ret;
}

static bool dcp_t6041_desktop_pipe_off_stub(struct apple_dcp *dcp,
					    bool pipe_unplugged)
{
	dcp_t6041_desktop_dpms_cur->pipe_off_calls++;
	return true;
}

static void dcp_t6041_desktop_pipe_on_stub(struct apple_dcp *dcp)
{
	dcp_t6041_desktop_dpms_cur->pipe_on_calls++;
}

/*
 * Verify that T604x internal panels on 26.6 desktop firmware (outside soft
 * DPMS) route runtime DPMS off/on through dcp_t6041_internal_stop_locked(...,
 * true) and dcp_t6041_start_internal_hw(), while preserving _dcp_poweroff() /
 * _dcp_poweron() fallbacks when runtime DPMS power cycling is suppressed,
 * fails and unwinds, or was not active.
 */
static void dcp_t6041_v26_6_desktop_dpms(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	struct dcp_desktop_state *desktop =
		kunit_kzalloc(test, sizeof(*desktop), GFP_KERNEL);
	struct dcp_t6041_chain main_chain = { .is_main = true, .name = "disp0" };
	struct platform_device pdev = {};
	struct dcp_t6041_desktop_dpms_ctx ctx = {};
	bool saved_stop = dcp_sleep_host_stop;
	struct apple_dcp *saved_host = dcp_t6041_host;
	bool saved_down = dcp_t6041_down;
	bool saved_words = dcp_t6041_words;
	bool saved_int_down = dcp_t6041_internal_down;
	bool saved_int_words = dcp_t6041_internal_words;
	bool saved_s2idle = dcp_t6041_s2idle_down;
	enum system_states saved_sys = system_state;
#ifdef CONFIG_SUSPEND
	suspend_state_t saved_pm = pm_suspend_target_state;
#endif

	KUNIT_ASSERT_NOT_NULL(test, host);
	KUNIT_ASSERT_NOT_NULL(test, desktop);
	mutex_init(&host->s2r_prewarm_lock);
	INIT_WORK(&host->s2r_prewarm_work, dcp_t6041_desktop_noop_work);
	INIT_DELAYED_WORK(&host->s2r_prewarm_off_wq, dcp_t6041_desktop_noop_work);
	INIT_DELAYED_WORK(&host->dpms_ext_wq, dcp_t6041_desktop_noop_work);
	INIT_DELAYED_WORK(&host->swap_watchdog_wq, dcp_t6041_desktop_noop_work);
	platform_set_drvdata(&pdev, host);
	host->dev = &pdev.dev;
	host->rtk = (struct apple_rtkit *)0x1;
	host->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	host->desktop = desktop;
	host->main_display = true;
	host->connector_type = DRM_MODE_CONNECTOR_eDP;
	host->sleep_host_stop = true;
	host->t6041_power.main_chain = &main_chain;
	host->t6041_power.relink_ext = true;

	WRITE_ONCE(dcp_sleep_host_stop, true);
	WRITE_ONCE(dcp_t6041_host, host);
	WRITE_ONCE(dcp_t6041_down, false);
	dcp_t6041_words = false;
	WRITE_ONCE(dcp_t6041_internal_down, false);
	dcp_t6041_internal_words = false;
	dcp_t6041_s2idle_down = false;
	system_state = SYSTEM_RUNNING;
#ifdef CONFIG_SUSPEND
	pm_suspend_target_state = PM_SUSPEND_ON;
#endif

	dcp_t6041_desktop_dpms_cur = &ctx;
	kunit_activate_static_stub(test, dcp_t6041_internal_stop_locked,
				   dcp_t6041_desktop_stop_stub);
	kunit_activate_static_stub(test, dcp_t6041_start_internal_hw,
				   dcp_t6041_desktop_start_stub);
	kunit_activate_static_stub(test, _dcp_poweroff,
				   dcp_t6041_desktop_pipe_off_stub);
	kunit_activate_static_stub(test, _dcp_poweron,
				   dcp_t6041_desktop_pipe_on_stub);

	/* 26.6 desktop internal panel uses classic DPMS, not soft DPMS. */
	KUNIT_EXPECT_FALSE(test, dcp_uses_soft_dpms(host));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_dpms_capable(host));
	host->t6041_power.relink_ext = false;
	KUNIT_EXPECT_TRUE(test, dcp_t6041_dpms_capable(host));
	host->t6041_power.relink_ext = true;

	/* Runtime DPMS off stops host/firmware in one pass without fallback _dcp_poweroff(). */
	dcp_poweroff(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx.last_stop_dpms);
	KUNIT_EXPECT_EQ(test, ctx.pipe_off_calls, 0U);
	KUNIT_EXPECT_TRUE(test, host->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(host->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_TRUE(test, dcp_t6041_internal_words);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->crashed));

	/* Repeated poweroff (including reboot) while already DPMS-off skips stopped firmware. */
	dcp_poweroff(&pdev);
	system_state = SYSTEM_RESTART;
	dcp_poweroff(&pdev);
	system_state = SYSTEM_RUNNING;
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_off_calls, 0U);

	/* Runtime DPMS on restarts internal hardware and avoids duplicate _dcp_poweron(). */
	dcp_poweron(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.start_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_on_calls, 0U);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_internal_words);

	/* Poweron when not DPMS-off (boot or post-sleep) takes normal _dcp_poweron(). */
	dcp_poweron(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.start_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_on_calls, 1U);

#ifdef CONFIG_SUSPEND
	/* During system sleep, runtime DPMS off is suppressed and falls back to _dcp_poweroff(). */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	dcp_poweroff(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_off_calls, 1U);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);

	pm_suspend_target_state = PM_SUSPEND_MEM;
	dcp_poweroff(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_off_calls, 2U);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);
	pm_suspend_target_state = PM_SUSPEND_ON;
	ctx.pipe_off_calls = 0;
#endif

	/* Reboot/shutdown while display is on skips DPMS stop and falls back to _dcp_poweroff(). */
	system_state = SYSTEM_RESTART;
	dcp_poweroff(&pdev);
	system_state = SYSTEM_RUNNING;
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_off_calls, 1U);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);

	/* Crashed DCP skips host stop and falls back to _dcp_poweroff(). */
	WRITE_ONCE(host->crashed, true);
	dcp_poweroff(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_off_calls, 2U);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);
	WRITE_ONCE(host->crashed, false);

	/* Failed stop with clean unwind falls back to _dcp_poweroff() to blank the pipe. */
	ctx.stop_ret = -ETIMEDOUT;
	ctx.stop_leave_fw_down = false;
	dcp_poweroff(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_off_calls, 3U);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->s2r_fw_down));

	/* Failed stop with failed unwind (s2r_fw_down left set) must not call _dcp_poweroff(). */
	ctx.stop_leave_fw_down = true;
	dcp_poweroff(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 3U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_off_calls, 3U);
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(host->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp_t6041_internal_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->crashed));

	/*
	 * Next DPMS on after a failed stop unwind must still route through
	 * dcp_t6041_internal_start_locked() and never reach
	 * _dcp_poweron() while firmware is down (both on retry failure and on
	 * eventual recovery).
	 */
	ctx.start_ret = -ETIMEDOUT;
	ctx.start_clear_internal_down = false;
	dcp_poweron(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.start_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_on_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(host->crashed));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(host->s2r_fw_down));

	ctx.start_ret = 0;
	dcp_poweron(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.start_calls, 3U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_on_calls, 1U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->crashed));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));
	ctx.stop_ret = 0;
	ctx.stop_leave_fw_down = false;

	/* Failed DPMS on before warm restart marks crashed and skips _dcp_poweron(). */
	dcp_poweroff(&pdev);
	KUNIT_EXPECT_TRUE(test, host->dpms_powered_off);
	ctx.start_ret = -ETIMEDOUT;
	ctx.start_clear_internal_down = false;
	dcp_poweron(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.start_calls, 4U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_on_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(host->crashed));
	KUNIT_EXPECT_TRUE(test, host->dpms_powered_off);

	/*
	 * Partial DPMS on failure after warm restart clears dpms_powered_off
	 * and skips _dcp_poweron().
	 */
	WRITE_ONCE(host->crashed, false);
	ctx.start_clear_internal_down = true;
	dcp_poweron(&pdev);
	KUNIT_EXPECT_EQ(test, ctx.start_calls, 5U);
	KUNIT_EXPECT_EQ(test, ctx.pipe_on_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(host->crashed));
	KUNIT_EXPECT_FALSE(test, host->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp_t6041_internal_down));

	dcp_t6041_desktop_dpms_cur = NULL;
#ifdef CONFIG_SUSPEND
	pm_suspend_target_state = saved_pm;
#endif
	system_state = saved_sys;
	WRITE_ONCE(dcp_sleep_host_stop, saved_stop);
	WRITE_ONCE(dcp_t6041_host, saved_host);
	WRITE_ONCE(dcp_t6041_down, saved_down);
	dcp_t6041_words = saved_words;
	WRITE_ONCE(dcp_t6041_internal_down, saved_int_down);
	dcp_t6041_internal_words = saved_int_words;
	dcp_t6041_s2idle_down = saved_s2idle;
}

/*
 * Verify T604x host-stop external DCP relinking and pipe-off helpers:
 * - dcp_ext_relinks() follows relink_ext on T6040 and DT chain->dcp phandles on T6041.
 * - dcp_ext_chain() maps DT phandles on T6041 and peer_endpoint 1..4 on T6040.
 * - dcp_t6041_ext_idle_supported() admits a T6040 external DCP on its own chain.
 * - dcp_external_pipe_off() applies to both desktop-26.6 and v27 desktop-external DCPs.
 */
static void dcp_t6041_ext_relink_policy(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	struct apple_dcp *ext = kunit_kzalloc(test, sizeof(*ext), GFP_KERNEL);
	struct dcp_desktop_state *desktop = kunit_kzalloc(test, sizeof(*desktop), GFP_KERNEL);
	struct device_node ext_node = { .phandle = 0x101 };
	struct device ext_dev = { .of_node = &ext_node };
	struct platform_device pdev = {};
	struct dcp_t6041_chain chains[] = {
		{ .name = "ext3", .dcp = 0x104 },
		{ .name = "ext2", .dcp = 0x103 },
		{ .name = "ext1", .dcp = 0x102 },
		{ .name = "ext0", .dcp = 0x101 },
		{ .name = "main", .is_main = true },
	};
	struct apple_dcp *saved_host = dcp_t6041_host;

	KUNIT_ASSERT_NOT_NULL(test, host);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	KUNIT_ASSERT_NOT_NULL(test, desktop);

	ext->dev = &ext_dev;
	ext->desktop = desktop;
	host->t6041_power.chains = chains;
	host->t6041_power.num_chains = ARRAY_SIZE(chains);
	WRITE_ONCE(dcp_t6041_host, host);

	/* T6041 (!relink_ext): external relinking is driven by chain->dcp phandles. */
	KUNIT_EXPECT_FALSE(test, dcp_ext_relinks(host));
	KUNIT_EXPECT_TRUE(test, dcp_ext_relinks(ext));
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), &chains[3]);
	ext->hw.external_processor = true;
	ext->desktop_external = true;
	ext->fw_compat = DCP_FIRMWARE_V_27_0;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_supported(ext));
	ext->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_EXPECT_TRUE(test, dcp_t6041_ext_idle_supported(ext));
	chains[3].fabric = (void __iomem *)1;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_supported(ext));
	chains[3].fabric = NULL;
	ext_node.phandle = 0x104;
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), &chains[0]);
	ext_node.phandle = 0x999;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_supported(ext));
	KUNIT_EXPECT_FALSE(test, dcp_ext_relinks(ext));
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), NULL);

	/* T6040 (relink_ext): maps peer_endpoint 1..4 to ext0..ext3 and skips 0/out-of-range. */
	host->t6041_power.relink_ext = true;
	KUNIT_EXPECT_TRUE(test, dcp_ext_relinks(host));
	KUNIT_EXPECT_TRUE(test, dcp_ext_relinks(ext));

	ext->peer_endpoint = 0;
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), NULL);
	ext->peer_endpoint = 1;
	KUNIT_EXPECT_TRUE(test, dcp_t6041_ext_idle_supported(ext));
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), &chains[3]);
	ext->peer_endpoint = 2;
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), &chains[2]);
	ext->peer_endpoint = 3;
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), &chains[1]);
	ext->peer_endpoint = 4;
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), &chains[0]);
	ext->peer_endpoint = 5;
	KUNIT_EXPECT_PTR_EQ(test, dcp_ext_chain(host, ext), NULL);

	platform_set_drvdata(&pdev, ext);
	desktop->ext_pipe_off = true;
	ext->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	KUNIT_EXPECT_TRUE(test, dcp_external_pipe_off(&pdev));
	ext->main_display = true;
	KUNIT_EXPECT_FALSE(test, dcp_external_pipe_off(&pdev));
	ext->main_display = false;
	ext->fw_compat = DCP_FIRMWARE_V_27_0;
	ext->ext272_pipe_off = true;
	ext->desktop_external = false;
	KUNIT_EXPECT_FALSE(test, dcp_external_pipe_off(&pdev));
	ext->desktop_external = true;
	KUNIT_EXPECT_TRUE(test, dcp_external_pipe_off(&pdev));
	ext->ext272_pipe_off = false;
	KUNIT_EXPECT_FALSE(test, dcp_external_pipe_off(&pdev));

	WRITE_ONCE(dcp_t6041_host, saved_host);
}

static void dcp_t6041_opaque_x_noop_find_darts(struct apple_dcp *dcp)
{
}

/*
 * Restarting T6041's internal DCP wipes the firmware's opaque-X property (0x4f):
 * dcp_t6041_start_internal_hw() must reset opaque_x_state back to WAITING on a
 * firmware 27.2 panel so the next completed present re-sends it, while leaving
 * non-panel and non-v27 pipes untouched.
 */
static void dcp_t6041_start_internal_hw_resets_opaque_x(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	struct dcp_panel_identity *panel =
		kunit_kzalloc(test, sizeof(*panel), GFP_KERNEL);
	struct device dev = {};
	const struct dcp_method_entry *methods = iomfb_v27_methods("27.2.0");
	u32 rsys = 0xf0, rfe = 0xf0, rcpu = 0xf0, gapf = 0, pg_a = 0, pg_b = 0;
	u32 pmc_reg = 0;
	void __iomem *domains[3] = {
		(void __iomem *)&rsys,
		(void __iomem *)&rfe,
		(void __iomem *)&rcpu,
	};
	struct dcp_t6041_chain main_chain = {
		.name = "disp0",
		.is_main = true,
		.gapf = (void __iomem *)&gapf,
		.pg_a = (void __iomem *)&pg_a,
		.pg_b = (void __iomem *)&pg_b,
		.domains = domains,
		.num_domains = ARRAY_SIZE(domains),
	};
	bool saved_int_down = dcp_t6041_internal_down;
	bool saved_int_words = dcp_t6041_internal_words;

	KUNIT_ASSERT_NOT_NULL(test, host);
	KUNIT_ASSERT_NOT_NULL(test, panel);
	KUNIT_ASSERT_NOT_NULL(test, methods);

	iomfb_queue_init(host);
	host->dev = &dev;
	host->rtk = (struct apple_rtkit *)0x1;
	host->sleep_host_stop = true;
	host->pmc_up = true;
	host->t6041_power.main_chain = &main_chain;
	host->t6041_power.pmc_dcp = (void __iomem *)&pmc_reg;
	host->fw_compat = DCP_FIRMWARE_V_27_0;
	host->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	host->v27_methods = methods;
	host->xrgb_x_alpha = true;
	host->panel_identity = panel;

	kunit_activate_static_stub(test, dcp_s2r_find_darts,
				   dcp_t6041_opaque_x_noop_find_darts);

	/* Firmware 27.2 panel: restart clears READY back to WAITING and resets curve check. */
	KUNIT_ASSERT_EQ(test, iomfb_v27_opaque_x_id(host), 0x4fU);
	atomic_set(&host->iomfb.opaque_x_state, IOMFB_OPAQUE_X_READY);
	WRITE_ONCE(host->panel_curve_checked, true);
	KUNIT_EXPECT_EQ(test, dcp_t6041_start_internal_hw(host, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&host->iomfb.opaque_x_state),
			IOMFB_OPAQUE_X_WAITING);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(host->panel_curve_checked));

	/* Without a panel identity: state is left untouched. */
	host->panel_identity = NULL;
	atomic_set(&host->iomfb.opaque_x_state, IOMFB_OPAQUE_X_READY);
	KUNIT_EXPECT_EQ(test, dcp_t6041_start_internal_hw(host, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&host->iomfb.opaque_x_state),
			IOMFB_OPAQUE_X_READY);

	/* Non-firmware-27 panel: state is left untouched. */
	host->panel_identity = panel;
	host->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	atomic_set(&host->iomfb.opaque_x_state, IOMFB_OPAQUE_X_READY);
	KUNIT_EXPECT_EQ(test, dcp_t6041_start_internal_hw(host, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&host->iomfb.opaque_x_state),
			IOMFB_OPAQUE_X_READY);

	WRITE_ONCE(dcp_t6041_internal_down, saved_int_down);
	dcp_t6041_internal_words = saved_int_words;
}

/*
 * Runtime idle gating of the DP2HDMI converter rail requires the opt-in
 * t6041_ext_idle_hdmi_rail parameter, the fixed HDMI PHY to be off, no active
 * Type-C route on the pipe, HPD definitively low, and a working wake interrupt.
 */
static void dcp_t6041_dp2hdmi_idle_guards(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	bool saved_hdmi_rail = t6041_ext_idle_hdmi_rail;
	void *sentinel = dcp;

	KUNIT_ASSERT_NOT_NULL(test, dcp);

	/* Missing fixed HDMI prerequisites. */
	t6041_ext_idle_hdmi_rail = true;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));

	dcp->desktop_external = true;
	dcp->fixed_phy = sentinel;
	dcp->hdmi_hpd = sentinel;
	dcp->hdmi_hpd_irq = 1;
	dcp->dp2hdmi_pwren = sentinel;

	/* Never drop the converter rail while the fixed DP PHY is still powered. */
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));

	dcp->fixed_phy_off = true;

	/* Never drop when HPD is high (plugged) or unreadable (negative error). */
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 1));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, -EIO));

	/* Never drop if the pipe has been lent to a Type-C route. */
	dcp->active_typec_route = sentinel;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));
	dcp->active_typec_route = NULL;

	/* Keep the converter rail powered by default even when all guards pass. */
	t6041_ext_idle_hdmi_rail = false;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));

	/* All preconditions satisfied with HPD low and opt-in rail gating enabled. */
	t6041_ext_idle_hdmi_rail = true;
	KUNIT_EXPECT_TRUE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));
	dcp->hdmi_hpd_irq = 0;
	KUNIT_EXPECT_FALSE(test, dcp_t6041_dp2hdmi_can_idle_off(dcp, 0));

	t6041_ext_idle_hdmi_rail = saved_hdmi_rail;
}

static void dcp_t6041_ext_idle_refusal(struct kunit *test)
{
	u32 run = APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	int refused = APPLE_RTKIT_IDLE_RETAINED;

	KUNIT_EXPECT_TRUE(test, dcp_t6041_ext_idle_can_undo(refused, run, false));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_can_undo(refused, 0, false));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_can_undo(refused, run, true));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_can_undo(-ETIMEDOUT, run, false));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_can_undo(-ETIME, run, false));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_can_undo(-EINVAL, run, false));
	KUNIT_EXPECT_FALSE(test, dcp_t6041_ext_idle_can_undo(-EIO, run, false));
}

static void dcp_t6041_ext_idle_host_stop(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_dcp *saved_host = READ_ONCE(dcp_t6041_host);
	struct device dev = {};

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dev_set_drvdata(&dev, dcp);
	dcp->dev = &dev;
	mutex_init(&dcp->ext_idle_lock);
	INIT_DELAYED_WORK(&dcp->ext_idle_wq, dcp_ext_idle_off_work);
	dcp->ext_idle_initialized = true;
	dcp->ext_idle_armed = true;
	KUNIT_EXPECT_EQ(test, dcp_t6041_ext_idle_prepare_one(&dev, NULL), 0);
	KUNIT_EXPECT_TRUE(test, dcp->ext_idle_armed);

	dcp->t6041_ext_idle = true;
	KUNIT_EXPECT_EQ(test, dcp_t6041_ext_idle_prepare_one(&dev, NULL), 0);
	KUNIT_EXPECT_FALSE(test, dcp->ext_idle_armed);

	/*
	 * A failed pipe confirmed dark stays dark across host stop without
	 * vetoing suspend or touching powered-off registers; any non-dark
	 * failed T6041 pipe or uncertain power state still propagates its error.
	 */
	dcp->ext_idle_state = DCP_EXT_IDLE_FAILED;
	dcp->ext_idle_power = DCP_EXT_POWER_OFF;
	dcp->ext_idle_domains_off = true;
	dcp->ext_idle_err = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, dcp_t6041_ext_idle_prepare_one(&dev, NULL), 0);
	dcp->rtk = (void *)1;
	WRITE_ONCE(dcp_t6041_host, NULL);
	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_dev(dcp, true, true, false), 0);
	WRITE_ONCE(dcp_t6041_host, saved_host);
	KUNIT_EXPECT_FALSE(test, dcp->t6041_ext_seen);

	dcp->ext_idle_power = DCP_EXT_POWER_ON;
	dcp->ext_idle_domains_off = false;
	KUNIT_EXPECT_EQ(test, dcp_t6041_ext_idle_prepare_one(&dev, NULL), -ETIMEDOUT);

	dcp->ext_idle_domains_off = true;
	KUNIT_EXPECT_EQ(test, dcp_t6041_ext_idle_prepare_one(&dev, NULL), -ETIMEDOUT);
	dcp->ext_idle_err = 0;
	KUNIT_EXPECT_EQ(test, dcp_t6041_ext_idle_prepare_one(&dev, NULL), -EIO);
	dcp->ext_idle_power = DCP_EXT_POWER_UNCERTAIN;
	KUNIT_EXPECT_EQ(test, dcp_t6041_ext_idle_prepare_one(&dev, NULL), -EIO);
}

static void dcp_t6041_pair_test_hotplug(struct work_struct *work)
{
}

static int dcp_t6041_pair_test_stop_calls;
static int dcp_t6041_pair_test_stop_ret;
static bool dcp_t6041_pair_test_both_live;

static bool dcp_t6041_rtkit_live_stub(struct apple_dcp *dcp)
{
	return !READ_ONCE(dcp->s2r_fw_down);
}

static int dcp_t6041_peer_stop_26_6_stub(struct apple_dcp *dcp)
{
	struct apple_dcp *peer = dcp->peer_reserved;

	dcp_t6041_pair_test_stop_calls++;
	dcp_t6041_pair_test_both_live = !READ_ONCE(dcp->s2r_fw_down) &&
					!dcp->t6041_ext_seen &&
					peer && !READ_ONCE(peer->s2r_fw_down) &&
					!peer->t6041_ext_seen &&
					dcp->iomfb.presentation_paused &&
					peer->iomfb.presentation_paused;
	if (dcp_t6041_pair_test_stop_ret > 0)
		dcp->peer_active = false;
	return dcp_t6041_pair_test_stop_ret;
}

/*
 * A 26.6 dual-pipe pair stops once via its owner while both engines are still
 * live, and a failed stop marks pair_slept_26_6 so refused-sleep unwind runs.
 */
static void dcp_t6041_26_6_pair_stop_order(struct kunit *test)
{
	struct platform_device *pdev = kunit_kcalloc(test, 2, sizeof(*pdev), GFP_KERNEL);
	struct apple_connector *con = kunit_kzalloc(test, sizeof(*con), GFP_KERNEL);
	struct apple_dcp *dcp[2];
	bool down = false;

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, con);
	INIT_WORK(&con->hotplug_wq, dcp_t6041_pair_test_hotplug);
	for (int i = 0; i < 2; i++) {
		dcp[i] = kunit_kzalloc(test, sizeof(*dcp[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, dcp[i]);
		dcp[i]->dev = &pdev[i].dev;
		platform_set_drvdata(&pdev[i], dcp[i]);
		mutex_init(&dcp[i]->iomfb.lock);
		INIT_LIST_HEAD(&dcp[i]->iomfb.pending);
		spin_lock_init(&dcp[i]->mode_state.lock);
		dcp[i]->mode_state.valid = true;
		dcp[i]->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	}
	dcp[0]->peer_reserved = dcp[1];
	dcp[1]->peer_owner = dcp[0];
	dcp[0]->peer_active = true;
	dcp[0]->connector = con;

	kunit_activate_static_stub(test, dcp_t6041_rtkit_live,
				   dcp_t6041_rtkit_live_stub);
	kunit_activate_static_stub(test, dcp_peer_stop_26_6,
				   dcp_t6041_peer_stop_26_6_stub);

	/* Peer device, non-26.6 firmware, or already-stopped engine: skipped. */
	dcp_t6041_pair_test_stop_calls = 0;
	dcp_t6041_pair_test_stop_ret = 1;
	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_26_6_pair_one(&pdev[1].dev, NULL), 0);
	dcp[0]->fw_compat = DCP_FIRMWARE_V_27_0;
	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_26_6_pair_one(&pdev[0].dev, NULL), 0);
	dcp[0]->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	dcp[0]->t6041_ext_seen = true;
	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_26_6_pair_one(&pdev[0].dev, NULL), 0);
	dcp[0]->t6041_ext_seen = false;
	KUNIT_EXPECT_EQ(test, dcp_t6041_pair_test_stop_calls, 0);

	/* Owner stops the pair while both engines are still up. */
	dcp_t6041_pair_test_both_live = false;
	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_26_6_pair_one(&pdev[0].dev, NULL), 0);
	KUNIT_EXPECT_EQ(test, dcp_t6041_pair_test_stop_calls, 1);
	KUNIT_EXPECT_TRUE(test, dcp_t6041_pair_test_both_live);
	KUNIT_EXPECT_TRUE(test, dcp[0]->pair_slept_26_6);

	/* A failed pair stop still triggers refused-sleep unwind on both pipes. */
	dcp[0]->pair_slept_26_6 = false;
	dcp[0]->peer_active = true;
	dcp[0]->iomfb.presentation_paused = false;
	dcp[1]->iomfb.presentation_paused = false;
	dcp_t6041_pair_test_stop_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_26_6_pair_one(&pdev[0].dev, NULL), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, dcp[0]->pair_slept_26_6);
	dcp_t6041_end_26_6_pair_one(&pdev[0].dev, &down);
	flush_work(&con->hotplug_wq);
	KUNIT_EXPECT_FALSE(test, dcp[0]->mode_state.valid);
	KUNIT_EXPECT_FALSE(test, dcp[0]->iomfb.presentation_paused);
	KUNIT_EXPECT_FALSE(test, dcp[1]->iomfb.presentation_paused);
	KUNIT_EXPECT_NE(test, atomic_read(&con->hotplug_reasons), 0);
}

/* A sleep refused after a 26.6 pair was stopped for it has the display lit again. */
static void dcp_t6041_26_6_pair_refused_sleep(struct kunit *test)
{
	struct platform_device *pdev = kunit_kcalloc(test, 2, sizeof(*pdev), GFP_KERNEL);
	struct apple_connector *con = kunit_kzalloc(test, sizeof(*con), GFP_KERNEL);
	struct apple_dcp *dcp[2];
	bool down = false;

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, con);
	INIT_WORK(&con->hotplug_wq, dcp_t6041_pair_test_hotplug);
	for (int i = 0; i < 2; i++) {
		dcp[i] = kunit_kzalloc(test, sizeof(*dcp[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, dcp[i]);
		platform_set_drvdata(&pdev[i], dcp[i]);
		mutex_init(&dcp[i]->iomfb.lock);
		spin_lock_init(&dcp[i]->mode_state.lock);
		dcp[i]->mode_state.valid = true;
		dcp[i]->iomfb.presentation_paused = true;
	}
	dcp[0]->peer_reserved = dcp[1];
	dcp[1]->peer_owner = dcp[0];
	dcp[0]->connector = con;

	/* Not stopped for the sleep: left alone. */
	KUNIT_EXPECT_EQ(test, dcp_t6041_end_26_6_pair_one(&pdev[0].dev, &down), 0);
	KUNIT_EXPECT_TRUE(test, dcp[0]->mode_state.valid);
	KUNIT_EXPECT_TRUE(test, dcp[0]->iomfb.presentation_paused);

	/* The sleep goes on: the wake lights it. */
	dcp[0]->pair_slept_26_6 = true;
	down = true;
	dcp_t6041_end_26_6_pair_one(&pdev[0].dev, &down);
	KUNIT_EXPECT_TRUE(test, dcp[0]->mode_state.valid);
	KUNIT_EXPECT_TRUE(test, dcp[0]->iomfb.presentation_paused);
	KUNIT_EXPECT_FALSE(test, dcp[0]->pair_slept_26_6);

	/* Refused with one engine already down: nothing may reach it. */
	down = false;
	dcp[0]->pair_slept_26_6 = true;
	dcp[1]->s2r_fw_down = true;
	dcp_t6041_end_26_6_pair_one(&pdev[0].dev, &down);
	KUNIT_EXPECT_TRUE(test, dcp[1]->iomfb.presentation_paused);
	KUNIT_EXPECT_EQ(test, atomic_read(&con->hotplug_reasons), 0);

	/* Refused with both running. */
	dcp[1]->s2r_fw_down = false;
	dcp[0]->pair_slept_26_6 = true;
	dcp_t6041_end_26_6_pair_one(&pdev[0].dev, &down);
	flush_work(&con->hotplug_wq);
	KUNIT_EXPECT_FALSE(test, dcp[0]->mode_state.valid);
	KUNIT_EXPECT_FALSE(test, dcp[0]->iomfb.presentation_paused);
	KUNIT_EXPECT_FALSE(test, dcp[1]->iomfb.presentation_paused);
	KUNIT_EXPECT_NE(test, atomic_read(&con->hotplug_reasons), 0);
}

#ifdef CONFIG_HIBERNATION
/*
 * Cold hibernation restore returns early from dcp_t6041_start_internal_hw()
 * with DISP0's CPU power word manual (AUTO_ENABLE bit 28 clear) while clearing
 * axi2af bridge-4 bit 0. dcp_t6041_hib_finish_internal(host, false) must
 * restore disp_cpu's captured AUTO_ENABLE boot word before opening DRM
 * admission so the first post-restore clamshell/DPMS power-off cannot hang.
 */
static void dcp_t6041_cold_hib_restores_boot_ps(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	struct device dev = {};
	u32 rsys = 0xf0, rfe = 0xf0, rcpu = 0x100003ff;
	u32 gapf = 0, pg_a = 0, pg_b = 0, pmc_reg = 0;
	u32 axi2af[3] = { 0, 0x10001, 0x101331 };
	void __iomem *domains[3] = {
		(void __iomem *)&rsys,
		(void __iomem *)&rfe,
		(void __iomem *)&rcpu,
	};
	struct dcp_t6041_chain main_chain = {
		.name = "disp0",
		.is_main = true,
		.gapf = (void __iomem *)&gapf,
		.pg_a = (void __iomem *)&pg_a,
		.pg_b = (void __iomem *)&pg_b,
		.domains = domains,
		.num_domains = ARRAY_SIZE(domains),
	};
	struct apple_dcp *saved_host = dcp_t6041_host;
	bool saved_int_down = dcp_t6041_internal_down;
	bool saved_int_words = dcp_t6041_internal_words;

	KUNIT_ASSERT_NOT_NULL(test, host);
	mutex_init(&host->s2r_prewarm_lock);
	iomfb_queue_init(host);
	host->dev = &dev;
	host->rtk = (struct apple_rtkit *)0x1;
	host->sleep_host_stop = true;
	host->pmc_up = true;
	host->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	host->t6041_power.main_chain = &main_chain;
	host->t6041_power.pmc_dcp = (void __iomem *)&pmc_reg;
	host->t6041_power.axi2af = (void __iomem *)axi2af;
	host->t6041_power.boot_ps[2] = rcpu;
	host->t6041_power.boot_ps_valid = true;

	kunit_activate_static_stub(test, dcp_s2r_find_darts,
				   dcp_t6041_opaque_x_noop_find_darts);

	WRITE_ONCE(dcp_t6041_host, host);
	WRITE_ONCE(dcp_t6041_internal_down, true);
	dcp_t6041_internal_words = true;

	KUNIT_ASSERT_EQ(test, dcp_t6041_start_internal_hw(host, true), 0);
	/* Cold start clears bridge-4 bit 0 and leaves disp_cpu manual until handshake finishes. */
	KUNIT_EXPECT_EQ(test, axi2af[1], 0x10000U);
	KUNIT_EXPECT_EQ(test, axi2af[2], 0x101330U);
	KUNIT_EXPECT_EQ(test, rcpu & BIT(28), 0U);

	/* Post-handshake finish restores disp_cpu AUTO_ENABLE before recommit. */
	WRITE_ONCE(host->crashed, false);
	dcp_t6041_hib_finish_internal(host, false);
	KUNIT_EXPECT_EQ(test, rcpu & (BIT(28) | GENMASK(3, 0)), 0x1000000fU);

	WRITE_ONCE(dcp_t6041_host, saved_host);
	WRITE_ONCE(dcp_t6041_internal_down, saved_int_down);
	dcp_t6041_internal_words = saved_int_words;
}
#endif

static struct {
	int internal_ret;
	int internal_starts;
	int external_starts;
	int step_starts;
} dcp_t6041_restart;

static int dcp_t6041_restart_internal_stub(bool cold)
{
	dcp_t6041_restart.internal_starts++;
	return dcp_t6041_restart.internal_ret;
}

static int dcp_t6041_restart_externals_stub(bool cold)
{
	dcp_t6041_restart.external_starts++;
	return 0;
}

/* The stop refuses after the external DCPs went down, the internal one still up. */
static int dcp_t6041_restart_step_stub(enum dcp_t6041_step step)
{
	if (step == DCP_S2R_START)
		dcp_t6041_restart.step_starts++;
	return step == DCP_S2R_FW_STOP ? -ETIMEDOUT : 0;
}

static void dcp_t6041_restart_clear(void *data)
{
	WRITE_ONCE(dcp_t6041_host, NULL);
	WRITE_ONCE(dcp_t6041_down, false);
	WRITE_ONCE(dcp_sleep_host_stop, false);
}

static void dcp_t6041_restart_init(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, host);
	KUNIT_ASSERT_NULL(test, READ_ONCE(dcp_t6041_host));
	memset(&dcp_t6041_restart, 0, sizeof(dcp_t6041_restart));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_t6041_restart_clear, NULL), 0);
	WRITE_ONCE(dcp_t6041_host, host);
	WRITE_ONCE(dcp_sleep_host_stop, true);
	kunit_activate_static_stub(test, dcp_t6041_start_internal,
				   dcp_t6041_restart_internal_stub);
	kunit_activate_static_stub(test, dcp_t6041_start_externals,
				   dcp_t6041_restart_externals_stub);
}

/* A wake whose internal display fails still brings the external monitors back. */
static void dcp_t6041_wake_error_starts_externals(struct kunit *test)
{
	dcp_t6041_restart_init(test);

	WRITE_ONCE(dcp_t6041_down, true);
	KUNIT_EXPECT_EQ(test, dcp_t6041_start(false), 0);
	KUNIT_EXPECT_EQ(test, dcp_t6041_restart.external_starts, 1);

	WRITE_ONCE(dcp_t6041_down, true);
	dcp_t6041_restart.internal_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, dcp_t6041_start(false), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, dcp_t6041_restart.internal_starts, 2);
	KUNIT_EXPECT_EQ(test, dcp_t6041_restart.external_starts, 2);
}

/* So does a sleep that the internal display refuses after they were stopped. */
static void dcp_t6041_refused_sleep_starts_externals(struct kunit *test)
{
	dcp_t6041_restart_init(test);
	kunit_activate_static_stub(test, dcp_t6041_s2r_step, dcp_t6041_restart_step_stub);

	KUNIT_EXPECT_EQ(test, dcp_t6041_s2r_all(false), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, dcp_t6041_restart.external_starts, 1);
	KUNIT_EXPECT_EQ(test, dcp_t6041_restart.step_starts, 0);
}

struct dcp_t6041_stop_dev_stub_ctx {
	bool rtkit_running;
	unsigned int mailbox_off_calls;
};

static struct dcp_t6041_stop_dev_stub_ctx *dcp_t6041_stop_dev_stub_cur;

static bool dcp_t6041_stop_dev_rtkit_running_stub(struct apple_dcp *dcp)
{
	return dcp_t6041_stop_dev_stub_cur->rtkit_running;
}

static void dcp_t6041_stop_dev_mailbox_off_stub(struct apple_dcp *dcp)
{
	dcp_t6041_stop_dev_stub_cur->mailbox_off_calls++;
}

static void dcp_t6041_stop_dev_noop_find_darts(struct apple_dcp *dcp)
{
}

static void dcp_t6041_stop_dev_noop_put_darts(struct apple_dcp *dcp)
{
}

/*
 * With both t6041_ext_idle and t6041_ext_idle_hdmi_rail at 0 (default):
 * - An external pipe that never ran (!rtkit_running) takes the cold-stop
 *   branch, marks t6041_ext_seen, leaves s2r_fw_down clear, and is NOT
 *   restarted on wake by dcp_ext_start_one().
 * - A crashed external pipe whose RTKit still counts as running takes the
 *   cold-stop branch, turns off its mailbox, clears CPU RUN, marks
 *   t6041_ext_seen, leaves s2r_fw_down clear, and is NOT restarted on wake.
 */
static void dcp_t6041_stop_dev_crashed_and_unstarted(struct kunit *test)
{
	struct apple_dcp *host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_t6041_stop_dev_stub_ctx stub_ctx = {};
	struct device dev = {};
	u32 coproc_regs[0x20] = {};
	bool saved_ext_idle = t6041_ext_idle;
	bool saved_hdmi_rail = t6041_ext_idle_hdmi_rail;
	struct apple_dcp *saved_host = READ_ONCE(dcp_t6041_host);

	KUNIT_ASSERT_NOT_NULL(test, host);
	KUNIT_ASSERT_NOT_NULL(test, dcp);

	t6041_ext_idle = false;
	t6041_ext_idle_hdmi_rail = false;
	WRITE_ONCE(dcp_t6041_host, host);

	dev_set_drvdata(&dev, dcp);
	dcp->dev = &dev;
	dcp->rtk = (struct apple_rtkit *)0x1;
	dcp->coproc_reg = (void __iomem __force *)coproc_regs;
	INIT_WORK(&dcp->ext_link_work, dcp_t6041_wake_test_noop_work);
	INIT_DELAYED_WORK(&dcp->ext_plug_wq, dcp_t6041_wake_test_noop_work);

	dcp_t6041_stop_dev_stub_cur = &stub_ctx;
	kunit_activate_static_stub(test, dcp_s2r_rtkit_running,
				   dcp_t6041_stop_dev_rtkit_running_stub);
	kunit_activate_static_stub(test, dcp_s2r_mailbox_off,
				   dcp_t6041_stop_dev_mailbox_off_stub);
	kunit_activate_static_stub(test, dcp_s2r_find_darts,
				   dcp_t6041_stop_dev_noop_find_darts);
	kunit_activate_static_stub(test, dcp_s2r_put_darts,
				   dcp_t6041_stop_dev_noop_put_darts);

	/* 1. External pipe that never ran, with both parameters at 0. */
	stub_ctx.rtkit_running = false;
	stub_ctx.mailbox_off_calls = 0;
	WRITE_ONCE(dcp->crashed, false);
	WRITE_ONCE(dcp->s2r_fw_down, false);
	dcp->t6041_ext_seen = false;
	coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] = 0;

	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_dev(dcp, true, false, false), 0);
	KUNIT_EXPECT_EQ(test, stub_ctx.mailbox_off_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->t6041_ext_seen);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));

	/* Wake leaves the unstarted pipe off (does not restart without DARTs). */
	KUNIT_EXPECT_EQ(test, dcp_ext_start_one(&dev, NULL), 0);
	KUNIT_EXPECT_TRUE(test, dcp->t6041_ext_seen);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));

	/* 2. Crashed external pipe whose RTKit still counts as running, params 0. */
	stub_ctx.rtkit_running = true;
	stub_ctx.mailbox_off_calls = 0;
	WRITE_ONCE(dcp->crashed, true);
	WRITE_ONCE(dcp->s2r_fw_down, false);
	dcp->t6041_ext_seen = false;
	coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;

	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_dev(dcp, true, false, false), 0);
	KUNIT_EXPECT_EQ(test, stub_ctx.mailbox_off_calls, 1U);
	KUNIT_EXPECT_EQ(test,
			coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] &
				APPLE_DCP_COPROC_CPU_CONTROL_RUN,
			0U);
	KUNIT_EXPECT_TRUE(test, dcp->t6041_ext_seen);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));

	/* Wake leaves the crashed pipe off (does not restart without DARTs). */
	KUNIT_EXPECT_EQ(test, dcp_ext_start_one(&dev, NULL), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_TRUE(test, dcp->t6041_ext_seen);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));

	/* 3. Crashed external pipe carrying stale s2r_fw_down=true clears it on cold stop. */
	stub_ctx.rtkit_running = false;
	stub_ctx.mailbox_off_calls = 0;
	WRITE_ONCE(dcp->crashed, true);
	WRITE_ONCE(dcp->s2r_fw_down, true);
	dcp->t6041_ext_seen = false;
	coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] = 0;

	KUNIT_EXPECT_EQ(test, dcp_t6041_stop_dev(dcp, true, false, false), 0);
	KUNIT_EXPECT_EQ(test, stub_ctx.mailbox_off_calls, 1U);
	KUNIT_EXPECT_TRUE(test, dcp->t6041_ext_seen);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_EQ(test, dcp_ext_start_one(&dev, NULL), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));

	dcp_t6041_stop_dev_stub_cur = NULL;
	WRITE_ONCE(dcp_t6041_host, saved_host);
	t6041_ext_idle = saved_ext_idle;
	t6041_ext_idle_hdmi_rail = saved_hdmi_rail;
}

#ifdef CONFIG_HIBERNATION
struct dcp_t6041_hib_darts_stub_ctx {
	unsigned int defer_calls;
	unsigned int restore_calls;
};

static struct dcp_t6041_hib_darts_stub_ctx *dcp_t6041_hib_darts_stub_cur;

static void dcp_t6041_hib_darts_stub(struct apple_dcp *dcp, bool defer)
{
	if (defer)
		dcp_t6041_hib_darts_stub_cur->defer_calls++;
	else
		dcp_t6041_hib_darts_stub_cur->restore_calls++;
}
#endif

#ifdef CONFIG_APPLE_SOC_SLEEP
static bool dcp_t6041_v27_sleep_selected_true(struct apple_dcp *dcp)
{
	return true;
}

static int dcp_t6041_v27_sleep_register_ok(struct apple_dcp *dcp,
					   struct dcp_v27_sleep *s)
{
	return 0;
}
#endif

/*
 * During T6041 s2idle (dcp_t6041_down == false), external pipes run
 * dcp_platform_suspend() / dcp_platform_resume(). A confirmed-dark failed-idle
 * pipe must return 0 cleanly from both without falling through to live-firmware
 * suspend/resume, while sleep-path-owned handlers (such as V27 firmware sleep
 * and s2r_stopped) still run on resume and a non-dark failed pipe still fails
 * suspend.
 */
static void dcp_t6041_failed_dark_platform_pm(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	bool saved_down = READ_ONCE(dcp_t6041_down);
	bool saved_int_down = READ_ONCE(dcp_t6041_internal_down);
	struct device dev = {};

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dev_set_drvdata(&dev, dcp);
	dcp->dev = &dev;
	dcp->external = true;
	dcp->hw.external_processor = true;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->t6041_ext_idle = true;
	dcp->ext_idle_initialized = true;
	/* Non-NULL sentinel: live-firmware suspend/resume would dereference avep. */
	dcp->avep = (void *)0x1;

	mutex_init(&dcp->ext_idle_lock);
	spin_lock_init(&dcp->hdr.lock);
	iomfb_queue_init(dcp);
	INIT_WORK(&dcp->s2r_prewarm_work, dcp_t6041_wake_test_noop_work);
	INIT_DELAYED_WORK(&dcp->s2r_prewarm_off_wq, dcp_t6041_wake_test_noop_work);
	INIT_DELAYED_WORK(&dcp->ext_idle_wq, dcp_ext_idle_off_work);

	WRITE_ONCE(dcp_t6041_down, false);
	WRITE_ONCE(dcp_t6041_internal_down, false);

	dcp->ext_idle_state = DCP_EXT_IDLE_FAILED;
	dcp->ext_idle_power = DCP_EXT_POWER_OFF;
	dcp->ext_idle_domains_off = true;
	dcp->ext_idle_err = -ETIMEDOUT;

	KUNIT_EXPECT_EQ(test, dcp_platform_suspend(&dev), 0);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_fw_runs);
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(&dev), 0);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_fw_runs);

	/*
	 * Non-T6041 s2r_ext_capable deep sleep sets s2r_stopped=true; resume
	 * must still reach dcp_s2r_resume() so s2r_stopped is cleared.
	 */
	dcp->s2r_stopped = true;
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(&dev), 0);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_stopped);

#ifdef CONFIG_APPLE_SOC_SLEEP
	/*
	 * On V27 firmware-sleep platforms, dcp_v27_sleep_prepare() handles a
	 * failed-dark external pipe by transitioning it to V27_PREPARED.
	 * dcp_platform_resume() must still dispatch to dcp_v27_sleep_resume()
	 * rather than short-circuiting early, so phase returns to V27_LIVE and
	 * a subsequent V27 deep sleep does not fail with -EUCLEAN.
	 */
	dcp->sleep_v27 = kunit_kzalloc(test, sizeof(*dcp->sleep_v27), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->sleep_v27);
	kunit_activate_static_stub(test, dcp_v27_sleep_selected,
				   dcp_t6041_v27_sleep_selected_true);
	kunit_activate_static_stub(test, dcp_v27_sleep_register,
				   dcp_t6041_v27_sleep_register_ok);

	KUNIT_EXPECT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, dcp_v27_sleep_active(dcp));
	KUNIT_EXPECT_EQ(test, (int)dcp->sleep_v27->phase, (int)V27_PREPARED);
	KUNIT_EXPECT_TRUE(test, dcp->sleep_v27->ext_failed_dark);

	KUNIT_EXPECT_EQ(test, dcp_platform_resume(&dev), 0);
	KUNIT_EXPECT_FALSE(test, dcp_v27_sleep_active(dcp));
	KUNIT_EXPECT_EQ(test, (int)dcp->sleep_v27->phase, (int)V27_LIVE);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27->ext_failed_dark);

	/* Second V27 deep sleep must succeed instead of failing with -EUCLEAN. */
	KUNIT_EXPECT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, dcp_v27_sleep_active(dcp));
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(&dev), 0);
	KUNIT_EXPECT_FALSE(test, dcp_v27_sleep_active(dcp));

	kunit_deactivate_static_stub(test, dcp_v27_sleep_register);
	kunit_deactivate_static_stub(test, dcp_v27_sleep_selected);
	dcp->sleep_v27 = NULL;

	/* s2idle still short-circuits cleanly without touching live firmware. */
	KUNIT_EXPECT_EQ(test, dcp_platform_suspend(&dev), 0);
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(&dev), 0);
#endif

#ifdef CONFIG_HIBERNATION
	{
		struct dcp_t6041_hib_darts_stub_ctx hib_ctx = {};

		dcp_t6041_hib_darts_stub_cur = &hib_ctx;
		kunit_activate_static_stub(test, dcp_hib_darts,
					   dcp_t6041_hib_darts_stub);
		KUNIT_EXPECT_EQ(test, dcp_platform_freeze(&dev), 0);
		KUNIT_EXPECT_EQ(test, hib_ctx.defer_calls, 1U);
		KUNIT_EXPECT_EQ(test, hib_ctx.restore_calls, 0U);
		KUNIT_EXPECT_EQ(test, dcp_platform_thaw(&dev), 0);
		KUNIT_EXPECT_EQ(test, hib_ctx.defer_calls, 1U);
		KUNIT_EXPECT_EQ(test, hib_ctx.restore_calls, 1U);

		/*
		 * .restore (both cold/in-place and failed-.poweroff fallback)
		 * must leave deferred DART restore pending on a dark pipe
		 * instead of calling dcp_platform_thaw() -> dcp_hib_darts(false)
		 * or marking the pipe crashed/ext_dead.
		 */
		KUNIT_EXPECT_EQ(test, dcp_platform_poweroff(&dev), 0);
		KUNIT_EXPECT_TRUE(test, dcp->hib_poweroff_entered);
		KUNIT_EXPECT_EQ(test, hib_ctx.defer_calls, 2U);
		KUNIT_EXPECT_EQ(test, dcp_platform_restore(&dev), 0);
		KUNIT_EXPECT_FALSE(test, dcp->hib_poweroff_entered);
		KUNIT_EXPECT_EQ(test, hib_ctx.restore_calls, 1U);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->ext_dead));

		KUNIT_EXPECT_EQ(test, dcp_platform_restore(&dev), 0);
		KUNIT_EXPECT_EQ(test, hib_ctx.restore_calls, 1U);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->ext_dead));

		kunit_deactivate_static_stub(test, dcp_hib_darts);
		dcp_t6041_hib_darts_stub_cur = NULL;
	}
#endif

	/* Non-dark failed T6041 pipe must still fail suspend instead of falling through. */
	dcp->ext_idle_power = DCP_EXT_POWER_ON;
	dcp->ext_idle_domains_off = false;
	KUNIT_EXPECT_EQ(test, dcp_platform_suspend(&dev), -ETIMEDOUT);

	WRITE_ONCE(dcp_t6041_down, saved_down);
	WRITE_ONCE(dcp_t6041_internal_down, saved_int_down);
}

static void dcp_t6041_power_status_format_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	char buf[192];

	KUNIT_ASSERT_NOT_NULL(test, dcp);

	/* Main pipe without DP2HDMI GPIO. */
	dcp->main_display = true;
	dcp->ext_idle_state = DCP_EXT_IDLE_ON;
	dcp->ext_idle_power = DCP_EXT_POWER_ON;
	dcp_t6041_power_status_format(buf, sizeof(buf), "402e00000.dcp", dcp, -ENODEV);
	KUNIT_EXPECT_STREQ(test, buf,
			   "402e00000.dcp role=main idx=0 ext_idle=0 state=on power=on err=0 unsupported=0 domains_off=0 phy_off=0 dp2hdmi_pwren=none\n");

	/* External HDMI pipe powered off in ext-idle with DP2HDMI rail off. */
	dcp->main_display = false;
	dcp->index = 1;
	dcp->t6041_ext_idle = true;
	dcp->ext_idle_state = DCP_EXT_IDLE_OFF;
	dcp->ext_idle_power = DCP_EXT_POWER_OFF;
	dcp->ext_idle_domains_off = true;
	dcp->fixed_phy_off = true;
	dcp->dp2hdmi_pwren = (void *)dcp;
	dcp_t6041_power_status_format(buf, sizeof(buf), "408e00000.dcpext", dcp, 0);
	KUNIT_EXPECT_STREQ(test, buf,
			   "408e00000.dcpext role=ext idx=1 ext_idle=1 state=off power=off err=0 unsupported=0 domains_off=1 phy_off=1 dp2hdmi_pwren=0\n");

	/* External pipe failed/unsupported with DP2HDMI rail still enabled. */
	dcp->ext_idle_state = DCP_EXT_IDLE_FAILED;
	dcp->ext_idle_power = DCP_EXT_POWER_ON;
	dcp->ext_idle_err = -ETIMEDOUT;
	dcp->ext_idle_unsupported = true;
	dcp->ext_idle_domains_off = false;
	dcp->fixed_phy_off = false;
	dcp_t6041_power_status_format(buf, sizeof(buf), "408e00000.dcpext", dcp, 1);
	KUNIT_EXPECT_STREQ(test, buf,
			   "408e00000.dcpext role=ext idx=1 ext_idle=1 state=failed power=on err=-110 unsupported=1 domains_off=0 phy_off=0 dp2hdmi_pwren=1\n");
}

static struct kunit_case dcp_t6041_wake_cases[] = {
	KUNIT_CASE(dcp_t6041_dp2hdmi_idle_guards),
	KUNIT_CASE(dcp_t6041_ext_idle_refusal),
	KUNIT_CASE(dcp_t6041_ext_idle_host_stop),
	KUNIT_CASE(dcp_t6041_stop_dev_crashed_and_unstarted),
	KUNIT_CASE(dcp_t6041_failed_dark_platform_pm),
	KUNIT_CASE(dcp_t6041_power_status_format_test),
	KUNIT_CASE(dcp_t6041_wake_shown_swap),
	KUNIT_CASE(dcp_t6041_s2idle_guards),
	KUNIT_CASE(dcp_t6041_26_6_pair_stop_order),
	KUNIT_CASE(dcp_t6041_26_6_pair_refused_sleep),
	KUNIT_CASE(dcp_t6041_dpms_policy),
	KUNIT_CASE(dcp_t6041_v26_6_desktop_dpms),
	KUNIT_CASE(dcp_t6041_ext_relink_policy),
	KUNIT_CASE(dcp_t6041_start_internal_hw_resets_opaque_x),
	KUNIT_CASE(dcp_t6041_wake_error_starts_externals),
	KUNIT_CASE(dcp_t6041_refused_sleep_starts_externals),
#ifdef CONFIG_HIBERNATION
	KUNIT_CASE(dcp_t6041_cold_hib_restores_boot_ps),
#endif
	{}
};

static struct kunit_suite dcp_t6041_wake_suite = {
	.name = "apple-dcp-t6041-wake",
	.test_cases = dcp_t6041_wake_cases,
};
kunit_test_suite(dcp_t6041_wake_suite);
