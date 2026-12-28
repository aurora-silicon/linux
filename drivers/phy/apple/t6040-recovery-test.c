// SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause
/*
 * Included by t6040-usb2.c to test its recovery state machine, USB2 modes and
 * which ports it takes through a sleep with the host kept.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>

static void t6040_recovery_missed_ack_test(struct kunit *test)
{
	struct t6040_recovery_state state = {};

	t6040_recovery_power_down(&state, false, true);
	KUNIT_EXPECT_TRUE(test, state.cycle_pending);
	KUNIT_EXPECT_TRUE(test, t6040_recovery_start(&state));
	KUNIT_EXPECT_EQ(test, state.retries, (u8)0);
}

static void t6040_recovery_failed_tune_test(struct kunit *test)
{
	struct t6040_recovery_state state = {};

	KUNIT_EXPECT_FALSE(test, t6040_recovery_start(&state));
	KUNIT_EXPECT_TRUE(test, t6040_recovery_retry(&state));
	KUNIT_EXPECT_TRUE(test, state.cycle_pending);
	KUNIT_EXPECT_EQ(test, state.retries, (u8)1);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.retried), 1);
	t6040_recovery_complete(&state);
	KUNIT_EXPECT_FALSE(test, state.cycle_pending);
	/* The counts outlive the bring-up they were taken in. */
	KUNIT_EXPECT_EQ(test, atomic_read(&state.retried), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.exhausted), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.failed), 0);
}

static void t6040_recovery_retry_exhaustion_test(struct kunit *test)
{
	struct t6040_recovery_state state = {};

	KUNIT_ASSERT_TRUE(test, t6040_recovery_retry(&state));
	KUNIT_EXPECT_FALSE(test, t6040_recovery_retry(&state));
	KUNIT_EXPECT_TRUE(test, state.cycle_pending);
	KUNIT_EXPECT_EQ(test, state.retries, (u8)T6040_RECOVERY_RETRIES);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.retried), (int)T6040_RECOVERY_RETRIES);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.exhausted), 1);
	t6040_recovery_failed(&state);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.failed), 1);
	/* A new bring-up starts its retries over, but not the counts. */
	KUNIT_EXPECT_TRUE(test, t6040_recovery_start(&state));
	KUNIT_EXPECT_TRUE(test, t6040_recovery_retry(&state));
	KUNIT_EXPECT_EQ(test, atomic_read(&state.retried), (int)T6040_RECOVERY_RETRIES + 1);
}

/*
 * A power cycle or a wake that does not work ends the bring-up before
 * t6040_recovery_retry() is reached: it is a failure with a retry left.
 */
static void t6040_recovery_failed_cycle_test(struct kunit *test)
{
	struct t6040_recovery_state state = {};

	t6040_recovery_power_down(&state, false, true);
	KUNIT_ASSERT_TRUE(test, t6040_recovery_start(&state));
	t6040_recovery_failed(&state);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.failed), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.retried), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.exhausted), 0);
	/* The next bring-up power-cycles again. */
	KUNIT_EXPECT_TRUE(test, state.cycle_pending);
	KUNIT_EXPECT_TRUE(test, t6040_recovery_start(&state));
	/* A bring-up that works leaves the count of the failed ones alone. */
	t6040_recovery_complete(&state);
	KUNIT_EXPECT_FALSE(test, state.cycle_pending);
	KUNIT_EXPECT_EQ(test, atomic_read(&state.failed), 1);
}

/* A sleep that powers the SoC down is the power cycle an unclean stop asks for. */
static void t6040_recovery_power_lost_test(struct kunit *test)
{
	struct t6040_recovery_state state = {};

	t6040_recovery_power_down(&state, true, false);
	KUNIT_EXPECT_TRUE(test, state.cycle_pending);
	t6040_recovery_power_lost(&state);
	KUNIT_EXPECT_FALSE(test, state.cycle_pending);
	KUNIT_EXPECT_FALSE(test, t6040_recovery_start(&state));
}

static void t6040_recovery_held_reference_test(struct kunit *test)
{
	unsigned int attempt;
	unsigned int retries = t6040_recovery_pm_retries(false);

	KUNIT_EXPECT_EQ(test, retries, (unsigned int)T6040_RECOVERY_PM_RETRIES);
	for (attempt = 0; attempt < retries; attempt++)
		KUNIT_EXPECT_EQ(test,
				t6040_recovery_pm_action(1, 0, attempt, retries),
				T6040_RECOVERY_PM_RETRY);
	KUNIT_EXPECT_EQ(test,
			t6040_recovery_pm_action(1, 0, attempt, retries),
			T6040_RECOVERY_PM_FALLBACK);
	KUNIT_EXPECT_EQ(test,
			t6040_recovery_pm_action(0, 1, attempt, retries),
			T6040_RECOVERY_PM_FALLBACK);
	KUNIT_EXPECT_EQ(test,
			t6040_recovery_pm_action(0, 0, attempt, retries),
			T6040_RECOVERY_PM_SUSPEND);
}

/*
 * A PHY that is still in use holds the mailbox itself: the recovery doesn't
 * wait for that reference, and suspends the mailbox at once if nothing holds
 * it after all.
 */
static void t6040_recovery_own_reference_test(struct kunit *test)
{
	unsigned int retries = t6040_recovery_pm_retries(true);

	KUNIT_EXPECT_EQ(test, retries, 0U);
	KUNIT_EXPECT_EQ(test, t6040_recovery_pm_action(1, 0, 0, retries),
			T6040_RECOVERY_PM_FALLBACK);
	KUNIT_EXPECT_EQ(test, t6040_recovery_pm_action(0, 1, 0, retries),
			T6040_RECOVERY_PM_FALLBACK);
	KUNIT_EXPECT_EQ(test, t6040_recovery_pm_action(0, 0, 0, retries),
			T6040_RECOVERY_PM_SUSPEND);
}

/*
 * The coprocessor's power domain stays on while its firmware runs, whoever
 * asks for the power-off: a suspend-to-idle with a host running does. A
 * stopped coprocessor lets it go, and the other notifications pass.
 */
static void t6040_pd_stays_on_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, t6040_pd_stays_on(GENPD_NOTIFY_PRE_OFF, true));
	KUNIT_EXPECT_FALSE(test, t6040_pd_stays_on(GENPD_NOTIFY_PRE_OFF, false));
	KUNIT_EXPECT_FALSE(test, t6040_pd_stays_on(GENPD_NOTIFY_OFF, true));
	KUNIT_EXPECT_FALSE(test, t6040_pd_stays_on(GENPD_NOTIFY_PRE_ON, true));
	KUNIT_EXPECT_FALSE(test, t6040_pd_stays_on(GENPD_NOTIFY_ON, true));
}

static struct kunit_case t6040_recovery_test_cases[] = {
	KUNIT_CASE(t6040_recovery_missed_ack_test),
	KUNIT_CASE(t6040_recovery_failed_tune_test),
	KUNIT_CASE(t6040_recovery_retry_exhaustion_test),
	KUNIT_CASE(t6040_recovery_power_lost_test),
	KUNIT_CASE(t6040_recovery_held_reference_test),
	KUNIT_CASE(t6040_recovery_own_reference_test),
	KUNIT_CASE(t6040_pd_stays_on_test),
	KUNIT_CASE(t6040_recovery_failed_cycle_test),
	{}
};

static struct kunit_suite t6040_recovery_test_suite = {
	.name = "phy-apple-t6040-recovery",
	.test_cases = t6040_recovery_test_cases,
};

/* A Type-C port's PHY with a USB2 host running on it, as dwc3-apple's start leaves it. */
static struct t6040_usb2_phy *t6040_sleep_test_phy(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = kunit_kzalloc(test, sizeof(*tphy), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tphy);
	/* Never dereferenced: only that the PHY has a pipehandler counts. */
	tphy->pipehandler = (void __iomem *)tphy;
	tphy->mode = PHY_MODE_USB_HOST;
	tphy->powered = true;
	tphy->dwc3_running = true;
	return tphy;
}

/* USB2 alone, and USB3 with the PIPE on the PHY, are the two states that sleep in place. */
static void t6040_sleep_usb_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);

	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
	tphy->usb3_on = true;
	tphy->usb3_pipe = true;
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
	tphy->usb3_up = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->pipe_switched = true;
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
}

/* No host, no controller out of reset, or the fixed DisplayPort PHY: nothing to keep. */
static void t6040_sleep_no_host_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);

	tphy->powered = false;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->powered = true;
	tphy->dwc3_running = false;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->dwc3_running = true;
	tphy->pipehandler = NULL;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
}

/*
 * DisplayPort's four lanes (pin assignments C and E), a DisplayPort link and
 * USB4/Thunderbolt stop the host. Pin assignment D without a link does not:
 * USB2 alone or with USB3, it is a USB port until the DP phy powers on.
 */
static void t6040_sleep_other_modes_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);

	tphy->dp_alt = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->dp_two_lanes = true;
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
	tphy->usb3_up = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->pipe_switched = true;
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
	tphy->dp_up = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->dp_alt = false;
	tphy->dp_two_lanes = false;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->dp_up = false;
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));

	tphy->usb3_up = false;
	tphy->pipe_switched = false;
	tphy->usb3_lent = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->cio_up = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->usb3_lent = false;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->cio_up = false;
	tphy->pipe_tunneled = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->pipe_tunneled = false;
	tphy->router_running = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
}

/*
 * A DisplayPort link on pin assignment D's pair that goes down with the
 * display's suspend: the prepare keeps the host for it, the PHY itself goes
 * down only without the link. A link on all four lanes stops the host.
 */
static void t6040_sleep_dp_leaves_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);

	tphy->dp_alt = true;
	tphy->dp_two_lanes = true;
	tphy->usb3_up = true;
	tphy->pipe_switched = true;
	tphy->dp_up = true;
	tphy->dp_mode_two_lanes = true;
	/* Not announced: one that the display keeps stops the host */
	KUNIT_EXPECT_FALSE(test, __t6040_can_sleep_in_place(tphy, true));
	tphy->dp_leaves = true;
	KUNIT_EXPECT_TRUE(test, __t6040_can_sleep_in_place(tphy, true));
	KUNIT_EXPECT_FALSE(test, __t6040_can_sleep_in_place(tphy, false));
	/* As the DP phy's power-off leaves it */
	tphy->dp_up = false;
	tphy->dp_mode_two_lanes = false;
	KUNIT_EXPECT_TRUE(test, __t6040_can_sleep_in_place(tphy, false));

	/* Nothing else of the port may be amiss */
	tphy->dp_up = true;
	tphy->dp_mode_two_lanes = true;
	tphy->sleep_no_keep = true;
	KUNIT_EXPECT_FALSE(test, __t6040_can_sleep_in_place(tphy, true));
	tphy->sleep_no_keep = false;
	/* The mux moved on from D while its link is still up */
	tphy->dp_two_lanes = false;
	KUNIT_EXPECT_FALSE(test, __t6040_can_sleep_in_place(tphy, true));

	tphy->dp_mode_two_lanes = false;
	tphy->usb3_up = false;
	tphy->pipe_switched = false;
	tphy->usb3_lent = true;
	KUNIT_EXPECT_FALSE(test, __t6040_can_sleep_in_place(tphy, true));
	/* The fixed DisplayPort PHY */
	tphy->usb3_lent = false;
	tphy->dp_alt = false;
	KUNIT_EXPECT_FALSE(test, __t6040_can_sleep_in_place(tphy, true));
}

#ifdef CONFIG_PM_SLEEP
struct t6040_sleep_test_port {
	struct t6040_usb2_phy *tphy;
	struct phy *usb2, *dp;
};

/* A port with registers in memory, which read back what was written to them. */
static void t6040_sleep_test_port(struct kunit *test, struct t6040_sleep_test_port *port)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);
	void *regs = kunit_kzalloc(test, 3 * SZ_1K, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, regs);
	tphy->dev = kunit_device_register(test, "t6040-sleep-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tphy->dev);
	dev_set_drvdata(tphy->dev, tphy);
	mutex_init(&tphy->lock);
	init_waitqueue_head(&tphy->sleep_wq);
	tphy->usb2 = (void __iomem *)regs;
	tphy->evt = (void __iomem *)(regs + SZ_1K);
	tphy->pipehandler = (void __iomem *)(regs + 2 * SZ_1K);
	tphy->dp_rate = -1;
	scoped_guard(mutex, &tphy->lock) {
		KUNIT_ASSERT_EQ(test, t6040_dwc3_reset_release_locked(tphy), 0);
		KUNIT_ASSERT_EQ(test, t6040_usb2_on_locked(tphy), 0);
	}

	port->tphy = tphy;
	port->usb2 = kunit_kzalloc(test, sizeof(*port->usb2), GFP_KERNEL);
	port->dp = kunit_kzalloc(test, sizeof(*port->dp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port->usb2);
	KUNIT_ASSERT_NOT_NULL(test, port->dp);
	port->usb2->ops = &t6040_usb2_phy_ops;
	port->dp->ops = &t6040_dp_phy_ops;
	phy_set_drvdata(port->usb2, tphy);
	phy_set_drvdata(port->dp, tphy);
}

/* A monitor's link on pin assignment D's pair, as the DP phy's power-on leaves it. */
static void t6040_sleep_test_dp_on(struct t6040_usb2_phy *tphy)
{
	tphy->usb3_on = true;
	tphy->dp_alt = true;
	tphy->dp_two_lanes = true;
	tphy->dp_mode_two_lanes = true;
	tphy->dp_up = true;
}

/* Whether USB2 runs and the controller is out of reset, by their registers. */
static bool t6040_sleep_test_runs(struct t6040_usb2_phy *tphy)
{
	return !t6040_usb2_ctl_off(readl(tphy->usb2 + T6040_USB2_CTL)) &&
	       (readl(tphy->pipehandler + T6040_PIPEHANDLER_AON_GEN) &
		T6040_PIPEHANDLER_AON_GEN_DWC3_RESET_N);
}

/*
 * dwc3-apple turns the deep sleep into a light one for a disk in use if
 * apple_t6040_atcphy_can_sleep_in_place() says no, before it asks the prepare.
 * If the two differ, a disk beside a monitor never gets the deep sleep that
 * the prepare would take it through, or is cut off in one it wouldn't.
 */
static void t6040_sleep_veto_agrees_test(struct kunit *test)
{
	struct t6040_sleep_test_port port;
	struct t6040_usb2_phy *tphy;
	unsigned int i, kept = 0;

	t6040_sleep_test_port(test, &port);
	tphy = port.tphy;
	for (i = 0; i < 32; i++) {
		bool can;
		int ret;

		tphy->dp_up = i & 1;
		tphy->dp_leaves = i & 2;
		tphy->dp_mode_two_lanes = i & 4;
		tphy->dp_two_lanes = i & 4;
		tphy->dp_alt = i & 8;
		tphy->sleep_no_keep = i & 16;
		can = apple_t6040_atcphy_can_sleep_in_place(port.usb2);
		KUNIT_EXPECT_FALSE(test, tphy->sleep_armed);
		ret = apple_t6040_atcphy_sleep_prepare(port.usb2);
		KUNIT_EXPECT_EQ_MSG(test, can, !ret,
				    "DP up %d leaves %d two lanes %d alt %d, no keep %d",
				    tphy->dp_up, tphy->dp_leaves, tphy->dp_two_lanes,
				    tphy->dp_alt, tphy->sleep_no_keep);
		kept += can;
		apple_t6040_atcphy_sleep_finish(port.usb2, true);
	}
	/* No link: all but four lanes. With one: only a pair's that leaves. */
	KUNIT_EXPECT_EQ(test, kept, 6 + 2);

	/* The hub with a monitor and a disk. */
	t6040_sleep_test_dp_on(tphy);
	tphy->sleep_no_keep = false;
	tphy->dp_leaves = false;
	KUNIT_EXPECT_FALSE(test, apple_t6040_atcphy_can_sleep_in_place(port.usb2));
	apple_t6040_atcphy_dp_leaves(port.dp);
	KUNIT_EXPECT_TRUE(test, apple_t6040_atcphy_can_sleep_in_place(port.usb2));
}

/*
 * The controller suspends while the monitor's link is still up: nothing is taken
 * down under the link, and the PHY's own suspend does it once the link is gone.
 * The wake brings the host back.
 */
static void t6040_sleep_after_dp_test(struct kunit *test)
{
	struct t6040_sleep_test_port port;
	struct t6040_usb2_phy *tphy;

	t6040_sleep_test_port(test, &port);
	tphy = port.tphy;
	t6040_sleep_test_dp_on(tphy);
	apple_t6040_atcphy_dp_leaves(port.dp);

	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_prepare(port.usb2), 0);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_enter(port.usb2), 0);
	KUNIT_EXPECT_TRUE(test, t6040_sleep_test_runs(tphy));
	KUNIT_EXPECT_FALSE(test, tphy->sleep_down);

	KUNIT_ASSERT_EQ(test, t6040_dp_power_off(port.dp), 0);
	KUNIT_EXPECT_EQ(test, t6040_usb2_suspend(tphy->dev), 0);
	KUNIT_EXPECT_FALSE(test, t6040_sleep_test_runs(tphy));
	KUNIT_EXPECT_TRUE(test, tphy->sleep_down);

	KUNIT_EXPECT_EQ(test, t6040_usb2_resume(tphy->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_result(port.usb2),
			APPLE_ATCPHY_SLEEP_RESET);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_power_up(port.usb2), 0);
	/* A second pass aborted before enter must not report the first reset. */
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_result(port.usb2), 0);
	KUNIT_EXPECT_TRUE(test, t6040_sleep_test_runs(tphy));
	apple_t6040_atcphy_sleep_finish(port.usb2, true);

	/* The other order, and the link that left says nothing about the next one. */
	KUNIT_EXPECT_FALSE(test, tphy->dp_leaves);
	t6040_sleep_test_dp_on(tphy);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_prepare(port.usb2), -EBUSY);
	apple_t6040_atcphy_dp_leaves(port.dp);
	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_prepare(port.usb2), 0);
	KUNIT_ASSERT_EQ(test, t6040_dp_power_off(port.dp), 0);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_enter(port.usb2), 0);
	KUNIT_EXPECT_FALSE(test, t6040_sleep_test_runs(tphy));
	KUNIT_EXPECT_EQ(test, t6040_usb2_suspend(tphy->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_result(port.usb2),
			APPLE_ATCPHY_SLEEP_RESET);
}

/*
 * A link that is up although it shouldn't be refuses the sleep with nothing
 * taken down, and the result says so: 0, or dwc3-apple doesn't resume xHCI and
 * the devices of a host that was never touched are gone.
 */
static void t6040_sleep_refused_test(struct kunit *test)
{
	struct t6040_sleep_test_port port;
	struct t6040_usb2_phy *tphy;

	t6040_sleep_test_port(test, &port);
	tphy = port.tphy;
	/* It came up after the prepare, and stays through a sleep. */
	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_prepare(port.usb2), 0);
	t6040_sleep_test_dp_on(tphy);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_enter(port.usb2), -EBUSY);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_result(port.usb2), 0);
	KUNIT_EXPECT_TRUE(test, t6040_sleep_test_runs(tphy));
	apple_t6040_atcphy_sleep_finish(port.usb2, true);

	/* It was to leave, and its display processor has crashed. */
	apple_t6040_atcphy_dp_leaves(port.dp);
	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_prepare(port.usb2), 0);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_enter(port.usb2), 0);
	KUNIT_EXPECT_EQ(test, t6040_usb2_suspend(tphy->dev), -EBUSY);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_result(port.usb2), 0);
	KUNIT_EXPECT_TRUE(test, t6040_sleep_test_runs(tphy));
	apple_t6040_atcphy_sleep_finish(port.usb2, true);
	/* Only that one sleep: the host stops for the next. */
	KUNIT_EXPECT_FALSE(test, apple_t6040_atcphy_can_sleep_in_place(port.usb2));
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_prepare(port.usb2), -EBUSY);
	KUNIT_EXPECT_EQ(test, t6040_usb2_suspend(tphy->dev), 0);
}
#endif

/*
 * A display that promised to leave is still up at PHY suspend. Refusing
 * the sleep must not change the result needed by the controller's unwind.
 */
static void t6040_sleep_dp_refusal_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);
	const int results[] = { 0, APPLE_ATCPHY_SLEEP_RESET };

	tphy->dev = kunit_device_register(test, "t6040-dp-refusal");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tphy->dev);
	pm_runtime_set_active(tphy->dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(tphy->dev), 0);
	mutex_init(&tphy->lock);
	tphy->dp_alt = true;
	tphy->dp_two_lanes = true;
	tphy->dp_mode_two_lanes = true;
	tphy->dp_up = true;
	tphy->sleep_armed = true;

	for (int i = 0; i < ARRAY_SIZE(results); i++) {
		tphy->dp_leaves = true;
		tphy->sleep_after_dp = true;
		tphy->sleep_ret = results[i];

		KUNIT_EXPECT_EQ(test, t6040_sleep_enter_after_dp(tphy), -EBUSY);
		KUNIT_EXPECT_EQ(test, tphy->sleep_ret, results[i]);
		KUNIT_EXPECT_FALSE(test, tphy->sleep_after_dp);
		KUNIT_EXPECT_FALSE(test, tphy->dp_leaves);
		KUNIT_EXPECT_FALSE(test, tphy->sleep_down);
		KUNIT_EXPECT_FALSE(test, tphy->sleep_reset);
		KUNIT_EXPECT_TRUE(test, tphy->dwc3_running);
	}
}

/*
 * CIO taken down for a system sleep: the controller stays in reset (-ENOLINK)
 * until the Type-C controller has set the mux again, whatever that set is.
 */
static void t6040_sleep_cio_wait_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);

	KUNIT_EXPECT_EQ(test, t6040_dwc3_start_allowed(tphy), 0);
	tphy->cio_sleep = true;
	KUNIT_EXPECT_EQ(test, t6040_dwc3_start_allowed(tphy), -ENOLINK);
	tphy->cio_sleep = false;
	KUNIT_EXPECT_EQ(test, t6040_dwc3_start_allowed(tphy), 0);
}

/* A PHY that failed, is down for a sleep already, or didn't come back from one. */
static void t6040_sleep_failed_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);

	tphy->shutdown_failed = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->shutdown_failed = false;
	tphy->sleep_no_keep = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->sleep_no_keep = false;
	tphy->sleep_down = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->sleep_down = false;
	tphy->sleep_reset = true;
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	tphy->sleep_reset = false;
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
}

/* The port can't sleep in place, and the log names the conditions that fail as @names. */
static void t6040_expect_miss(struct kunit *test, const struct t6040_usb2_phy *tphy,
			      const char *names)
{
	char why[T6040_SLEEP_MISSES_LEN];

	t6040_sleep_in_place_misses(tphy, why, sizeof(why));
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	KUNIT_EXPECT_STREQ(test, why, names);
}

/*
 * Each of the conditions of t6040_can_sleep_in_place() has its name in the
 * log, all of them fit into the buffer, and a port that sleeps in place has
 * none.
 */
static void t6040_sleep_misses_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);
	char why[T6040_SLEEP_MISSES_LEN];

	t6040_sleep_in_place_misses(tphy, why, sizeof(why));
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
	KUNIT_EXPECT_STREQ(test, why, "");

	tphy->pipehandler = NULL;
	t6040_expect_miss(test, tphy, " no_pipehandler");
	tphy->pipehandler = (void __iomem *)tphy;

	tphy->powered = false;
	t6040_expect_miss(test, tphy, " usb2_off");
	tphy->powered = true;

	tphy->dwc3_running = false;
	t6040_expect_miss(test, tphy, " dwc3_in_reset");
	tphy->dwc3_running = true;

	tphy->mode = PHY_MODE_INVALID;
	t6040_expect_miss(test, tphy, " mode");
	tphy->mode = PHY_MODE_USB_HOST;

	tphy->shutdown_failed = true;
	t6040_expect_miss(test, tphy, " shutdown_failed");
	tphy->shutdown_failed = false;

	tphy->sleep_no_keep = true;
	t6040_expect_miss(test, tphy, " sleep_no_keep");
	tphy->sleep_no_keep = false;

	tphy->sleep_down = true;
	t6040_expect_miss(test, tphy, " sleep_down");
	tphy->sleep_down = false;

	tphy->sleep_reset = true;
	t6040_expect_miss(test, tphy, " sleep_reset");
	tphy->sleep_reset = false;

	tphy->cio_up = true;
	t6040_expect_miss(test, tphy, " cio_up");
	tphy->cio_up = false;

	tphy->pipe_tunneled = true;
	t6040_expect_miss(test, tphy, " pipe_tunneled");
	tphy->pipe_tunneled = false;

	tphy->router_running = true;
	t6040_expect_miss(test, tphy, " router_running");
	tphy->router_running = false;

	tphy->dp_up = true;
	t6040_expect_miss(test, tphy, " dp_up");
	tphy->dp_up = false;

	tphy->dp_alt = true;
	t6040_expect_miss(test, tphy, " dp_four_lanes");
	tphy->dp_alt = false;

	tphy->usb3_lent = true;
	t6040_expect_miss(test, tphy, " usb3_lent");
	tphy->usb3_lent = false;

	tphy->usb3_up = true;
	t6040_expect_miss(test, tphy, " pipe_state");
	tphy->usb3_up = false;

	tphy->pipe_switched = true;
	t6040_expect_miss(test, tphy, " pipe_state");
	tphy->pipe_switched = false;

	/* Pin assignment D without a link fails nothing. */
	tphy->dp_alt = true;
	tphy->dp_two_lanes = true;
	t6040_sleep_in_place_misses(tphy, why, sizeof(why));
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
	KUNIT_EXPECT_STREQ(test, why, "");
	tphy->dp_two_lanes = false;

	/* A display on all four lanes, with USB3's lanes lent to it. */
	tphy->dp_up = true;
	tphy->usb3_lent = true;
	t6040_expect_miss(test, tphy, " dp_up dp_four_lanes usb3_lent");

	/* Everything at once. */
	tphy->pipehandler = NULL;
	tphy->powered = false;
	tphy->dwc3_running = false;
	tphy->mode = PHY_MODE_INVALID;
	tphy->shutdown_failed = true;
	tphy->sleep_no_keep = true;
	tphy->sleep_down = true;
	tphy->sleep_reset = true;
	tphy->cio_up = true;
	tphy->pipe_tunneled = true;
	tphy->router_running = true;
	tphy->usb3_up = true;
	t6040_expect_miss(test, tphy,
			  " no_pipehandler usb2_off dwc3_in_reset mode shutdown_failed sleep_no_keep sleep_down sleep_reset cio_up pipe_tunneled router_running dp_up dp_four_lanes usb3_lent pipe_state");
}

/*
 * Only the controller's reset and USB2 can fail the keeping of a host, and
 * only when the host was lost: not a sleep refused for a USB change, not what
 * a wake that released the reset reports, and no host that was kept.
 */
static void t6040_sleep_keep_failed_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, t6040_sleep_keep_failed(false, -ENODEV));
	KUNIT_EXPECT_TRUE(test, t6040_sleep_keep_failed(false, -EIO));
	KUNIT_EXPECT_FALSE(test, t6040_sleep_keep_failed(false, -EBUSY));
	KUNIT_EXPECT_FALSE(test, t6040_sleep_keep_failed(false, 0));
	KUNIT_EXPECT_FALSE(test, t6040_sleep_keep_failed(false, APPLE_ATCPHY_SLEEP_RESET));
	KUNIT_EXPECT_FALSE(test, t6040_sleep_keep_failed(true, -ENODEV));
	KUNIT_EXPECT_FALSE(test, t6040_sleep_keep_failed(true, APPLE_ATCPHY_SLEEP_RESET));
}

/*
 * The wake starts USB3 if it ran before the sleep. Not while the coprocessor
 * waits for a power cycle after a stop it didn't acknowledge, until a sleep
 * that powered the SoC down has been that power cycle.
 */
static void t6040_sleep_wake_usb3_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);

	KUNIT_EXPECT_FALSE(test, t6040_sleep_wake_usb3(tphy));
	tphy->sleep_usb3 = true;
	KUNIT_EXPECT_TRUE(test, t6040_sleep_wake_usb3(tphy));
	t6040_recovery_power_down(&tphy->recovery, true, false);
	KUNIT_EXPECT_FALSE(test, t6040_sleep_wake_usb3(tphy));
	t6040_recovery_power_lost(&tphy->recovery);
	KUNIT_EXPECT_TRUE(test, t6040_sleep_wake_usb3(tphy));
}

/*
 * A sleep that powered the SoC down has reset the USB2 PHY and power-cycled
 * the coprocessor: a power-down that didn't land before it and a power cycle
 * that was pending are behind the port, which sleeps in place again.
 */
static void t6040_sleep_power_lost_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);

	tphy->shutdown_failed = true;
	tphy->sleep_usb3 = true;
	t6040_recovery_power_down(&tphy->recovery, true, false);
	KUNIT_EXPECT_FALSE(test, t6040_can_sleep_in_place(tphy));
	KUNIT_EXPECT_FALSE(test, t6040_sleep_wake_usb3(tphy));
	t6040_power_lost(tphy);
	KUNIT_EXPECT_FALSE(test, tphy->shutdown_failed);
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
	KUNIT_EXPECT_TRUE(test, t6040_sleep_wake_usb3(tphy));
}

/* A USB2 phy of the port above, on a device with runtime PM, for the glue's sleep calls. */
static struct phy *t6040_sleep_test_usb2_phy(struct kunit *test, struct t6040_usb2_phy *tphy)
{
	struct device *dev = kunit_device_register(test, "t6040-sleep-test");
	struct phy *phy = kunit_kzalloc(test, sizeof(*phy), GFP_KERNEL);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, phy);
	pm_runtime_set_active(dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(dev), 0);

	tphy->dev = dev;
	mutex_init(&tphy->lock);
	init_waitqueue_head(&tphy->sleep_wq);
	phy->ops = &t6040_usb2_phy_ops;
	phy_set_drvdata(phy, tphy);
	return phy;
}

/*
 * A sleep_enter() refused before touching hardware (for instance after DP
 * comes up on a Pin D port between prepare and suspend) returns -EBUSY to
 * abort the sleep, but must leave sleep_ret at 0 so the suspend unwind's
 * apple_t6040_atcphy_sleep_result() lets dwc3-apple resume xHCI cleanly.
 */
static void t6040_sleep_enter_refused_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);
	struct phy *phy = t6040_sleep_test_usb2_phy(test, tphy);

	/* The prepare drops what an earlier sleep left. */
	tphy->sleep_ret = APPLE_ATCPHY_SLEEP_RESET;
	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_prepare(phy), 0);
	KUNIT_EXPECT_TRUE(test, tphy->sleep_armed);
	KUNIT_EXPECT_EQ(test, tphy->sleep_ret, 0);

	/* Port state changes before suspend so sleep-in-place is no longer valid. */
	tphy->dp_up = true;
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_enter(phy), -EBUSY);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_down);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_reset);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_result(phy), 0);

	apple_t6040_atcphy_sleep_finish(phy, true);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_armed);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_no_keep);
	KUNIT_EXPECT_EQ(test, tphy->sleep_ret, 0);
}

/*
 * A dark wake sleeps again without a new prepare. Its core setup has replaced
 * the marker dwc3-apple left in the core before the sleep, so a result of 0
 * would read as a lost core. A sleep_enter() refused then must leave the
 * dark wake's APPLE_ATCPHY_SLEEP_RESET, with which dwc3-apple sets the core
 * up again, and the PHY that is up already has nothing more to do for it.
 */
static void t6040_sleep_enter_refused_dark_wake_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);
	struct phy *phy = t6040_sleep_test_usb2_phy(test, tphy);
	u32 *fake_pipehandler = kunit_kzalloc(test, 0x40, GFP_KERNEL);
	u32 *fake_usb2 = kunit_kzalloc(test, 0x40, GFP_KERNEL);
	u32 *fake_evt = kunit_kzalloc(test, 0x40, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, fake_pipehandler);
	KUNIT_ASSERT_NOT_NULL(test, fake_usb2);
	KUNIT_ASSERT_NOT_NULL(test, fake_evt);
	tphy->pipehandler = (void __iomem *)fake_pipehandler;
	tphy->usb2 = (void __iomem *)fake_usb2;
	tphy->evt = (void __iomem *)fake_evt;

	/* A sleep and its dark wake, in the order of dwc3-apple's calls. */
	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_prepare(phy), 0);
	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_enter(phy), 0);
	KUNIT_EXPECT_TRUE(test, tphy->sleep_down);
	KUNIT_EXPECT_TRUE(test, tphy->sleep_reset);
	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_result(phy), APPLE_ATCPHY_SLEEP_RESET);
	KUNIT_ASSERT_EQ(test, apple_t6040_atcphy_sleep_power_up(phy), 0);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_down);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_reset);

	/* DP comes up in the dark wake: the next sleep is refused. */
	tphy->dp_up = true;
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_enter(phy), -EBUSY);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_down);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_reset);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_result(phy), APPLE_ATCPHY_SLEEP_RESET);
	KUNIT_EXPECT_EQ(test, apple_t6040_atcphy_sleep_power_up(phy), 0);

	apple_t6040_atcphy_sleep_finish(phy, true);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_armed);
	KUNIT_EXPECT_FALSE(test, tphy->sleep_no_keep);
	KUNIT_EXPECT_EQ(test, tphy->sleep_ret, 0);
}

static struct kunit_case t6040_sleep_test_cases[] = {
	KUNIT_CASE(t6040_sleep_usb_test),
	KUNIT_CASE(t6040_sleep_no_host_test),
	KUNIT_CASE(t6040_sleep_other_modes_test),
	KUNIT_CASE(t6040_sleep_dp_leaves_test),
	KUNIT_CASE(t6040_sleep_dp_refusal_test),
#ifdef CONFIG_PM_SLEEP
	KUNIT_CASE(t6040_sleep_veto_agrees_test),
	KUNIT_CASE(t6040_sleep_after_dp_test),
	KUNIT_CASE(t6040_sleep_refused_test),
#endif
	KUNIT_CASE(t6040_sleep_failed_test),
	KUNIT_CASE(t6040_sleep_misses_test),
	KUNIT_CASE(t6040_sleep_keep_failed_test),
	KUNIT_CASE(t6040_sleep_wake_usb3_test),
	KUNIT_CASE(t6040_sleep_power_lost_test),
	KUNIT_CASE(t6040_sleep_cio_wait_test),
	KUNIT_CASE(t6040_sleep_enter_refused_test),
	KUNIT_CASE(t6040_sleep_enter_refused_dark_wake_test),
	{}
};

static struct kunit_suite t6040_sleep_test_suite = {
	.name = "phy-apple-t6040-sleep",
	.test_cases = t6040_sleep_test_cases,
};


/* USB2 device mode needs the boot loader's device tunables; host mode never does. */
static void t6040_usb2_device_needs_tunables_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = kunit_kzalloc(test, sizeof(*tphy), GFP_KERNEL);
	struct phy *phy = kunit_kzalloc(test, sizeof(*phy), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tphy);
	KUNIT_ASSERT_NOT_NULL(test, phy);
	phy_set_drvdata(phy, tphy);
	mutex_init(&tphy->lock);
	tphy->mode = PHY_MODE_USB_HOST;

	KUNIT_EXPECT_EQ(test, t6040_usb2_validate(phy, PHY_MODE_USB_HOST, 0, NULL), 0);
	KUNIT_EXPECT_EQ(test, t6040_usb2_validate(phy, PHY_MODE_USB_DEVICE, 0, NULL), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t6040_usb2_validate(phy, PHY_MODE_USB_OTG, 0, NULL), -EOPNOTSUPP);
	/* A refused set_mode leaves the port a host. */
	KUNIT_EXPECT_EQ(test, t6040_usb2_set_mode(phy, PHY_MODE_USB_DEVICE, 0), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, tphy->mode, PHY_MODE_USB_HOST);

	tphy->tunable_usb2_device = kunit_kzalloc(test, sizeof(*tphy->tunable_usb2_device),
						  GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tphy->tunable_usb2_device);
	KUNIT_EXPECT_EQ(test, t6040_usb2_validate(phy, PHY_MODE_USB_DEVICE, 0, NULL), 0);
	KUNIT_EXPECT_EQ(test, t6040_usb2_set_mode(phy, PHY_MODE_USB_DEVICE, 0), 0);
	KUNIT_EXPECT_EQ(test, tphy->mode, PHY_MODE_USB_DEVICE);
	KUNIT_EXPECT_EQ(test, t6040_usb2_validate(phy, PHY_MODE_USB_HOST, 0, NULL), 0);
}

/*
 * A start after a stop powers USB2 before the controller's reset release on
 * every port, not only on one in CIO: the core's soft reset needs it either way
 * (linux#5237: USB-C at USB3 dead after its partner dropped).
 */
static void t6040_usb2_first_any_port_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = kunit_kzalloc(test, sizeof(*tphy), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tphy);
	tphy->mode = PHY_MODE_USB_HOST;
	/* The first start after boot: USB2 runs as the boot loader left it. */
	KUNIT_EXPECT_FALSE(test, t6040_usb2_needs_first(tphy, false));

	/* After a stop of a port without CIO, in either role. */
	tphy->usb2_first = true;
	KUNIT_EXPECT_FALSE(test, tphy->cio_up);
	KUNIT_EXPECT_TRUE(test, t6040_usb2_needs_first(tphy, false));
	tphy->mode = PHY_MODE_USB_DEVICE;
	KUNIT_EXPECT_TRUE(test, t6040_usb2_needs_first(tphy, false));

	/* In CIO, as before. */
	tphy->cio_up = true;
	KUNIT_EXPECT_TRUE(test, t6040_usb2_needs_first(tphy, false));

	/* Already powered, or no USB2 mode: nothing to do. */
	tphy->powered = true;
	KUNIT_EXPECT_FALSE(test, t6040_usb2_needs_first(tphy, false));
	tphy->powered = false;
	tphy->mode = PHY_MODE_USB_OTG;
	KUNIT_EXPECT_FALSE(test, t6040_usb2_needs_first(tphy, false));

	/* After a loss of SoC power, on any port. */
	tphy->mode = PHY_MODE_USB_HOST;
	tphy->cio_up = false;
	tphy->usb2_first = false;
	tphy->usb2_cold = true;
	KUNIT_EXPECT_TRUE(test, t6040_usb2_needs_first(tphy, false));

	/* USB2 found off at the start, with no stop seen by this driver. */
	tphy->usb2_cold = false;
	KUNIT_EXPECT_FALSE(test, t6040_usb2_needs_first(tphy, false));
	KUNIT_EXPECT_TRUE(test, t6040_usb2_needs_first(tphy, true));
	tphy->powered = true;
	KUNIT_EXPECT_FALSE(test, t6040_usb2_needs_first(tphy, true));
}

/* Whether USB2 runs, from its control register: as left at boot, or by a power-off. */
static void t6040_usb2_ctl_off_test(struct kunit *test)
{
	/* Running: only the APB reset released, as at the end of the host sequence. */
	KUNIT_EXPECT_FALSE(test, t6040_usb2_ctl_off(T6040_USB2_CTL_APB_RESET_N));
	/* t6040_usb2_off_locked(): port reset, SIDDQ, PHY reset. */
	KUNIT_EXPECT_TRUE(test, t6040_usb2_ctl_off(T6040_USB2_CTL_APB_RESET_N |
						    T6040_USB2_CTL_PORT_RESET |
						    T6040_USB2_CTL_SIDDQ |
						    T6040_USB2_CTL_RESET));
	KUNIT_EXPECT_TRUE(test, t6040_usb2_ctl_off(T6040_USB2_CTL_SIDDQ));
	KUNIT_EXPECT_TRUE(test, t6040_usb2_ctl_off(T6040_USB2_CTL_RESET));
	/* An unclocked bank says nothing. */
	KUNIT_EXPECT_FALSE(test, t6040_usb2_ctl_off(U32_MAX));
}

static struct kunit_case t6040_usb2_mode_test_cases[] = {
	KUNIT_CASE(t6040_usb2_device_needs_tunables_test),
	KUNIT_CASE(t6040_usb2_first_any_port_test),
	KUNIT_CASE(t6040_usb2_ctl_off_test),
	{}
};

static struct kunit_suite t6040_usb2_mode_test_suite = {
	.name = "phy-apple-t6040-usb2-mode",
	.test_cases = t6040_usb2_mode_test_cases,
};

#define T6040_USB3_ALL_REGIONS	(BIT(T6040_USB3_NR_REGIONS) - 1)

/* T6040/T6041: all seven windows; any one that is missing leaves USB2. */
static void t6040_usb3_regions_full_test(struct kunit *test)
{
	int i;

	KUNIT_EXPECT_EQ(test, t6040_usb3_missing_region(T6040_USB3_ALL_REGIONS,
							T6040_USB3_ALL_REGIONS), -1);
	/* Described but not mapped: always fatal, tunable-only or not. */
	for (i = 0; i < T6040_USB3_NR_REGIONS; i++) {
		unsigned long mapped = T6040_USB3_ALL_REGIONS & ~BIT(i);

		KUNIT_EXPECT_EQ(test, t6040_usb3_missing_region(T6040_USB3_ALL_REGIONS, mapped), i);
	}
}

/* T6032: no axi2af-lioa and no common-cfg window in reg-names, so no tunable for them. */
static void t6040_usb3_regions_t6032_test(struct kunit *test)
{
	unsigned long t6032 = T6040_USB3_ALL_REGIONS &
			      ~(BIT(T6040_USB3_AXI2AF_LIOA) | BIT(T6040_USB3_COMMON_CFG));

	KUNIT_EXPECT_EQ(test, t6040_usb3_missing_region(t6032, t6032), -1);
	/* core, cfg and cpu cannot be left out. */
	KUNIT_EXPECT_EQ(test, t6040_usb3_missing_region(t6032 & ~BIT(T6040_USB3_CORE),
							t6032 & ~BIT(T6040_USB3_CORE)),
			T6040_USB3_CORE);
	KUNIT_EXPECT_EQ(test, t6040_usb3_missing_region(t6032 & ~BIT(T6040_USB3_CFG),
							t6032 & ~BIT(T6040_USB3_CFG)),
			T6040_USB3_CFG);
	KUNIT_EXPECT_EQ(test, t6040_usb3_missing_region(t6032 & ~BIT(T6040_USB3_CPU),
							t6032 & ~BIT(T6040_USB3_CPU)),
			T6040_USB3_CPU);
}

/*
 * Four-lane DP alt mode (pin C/E) keeps the SuperSpeed lanes lent to DP even
 * while DP is temporarily powered down across S2R or hibernation restore,
 * whereas pin D (two-lane DP) shares the PHY with USB3.
 */
static void t6040_usb3_dp_four_lanes_held_test(struct kunit *test)
{
	struct t6040_usb2_phy *tphy = kunit_kzalloc(test, sizeof(*tphy), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tphy);
	mutex_init(&tphy->lock);
	tphy->usb3_ok = true;

	/* Four-lane DP alt mode with DP PHY still off after wake/restore. */
	tphy->dp_alt = true;
	tphy->dp_two_lanes = false;
	tphy->dp_up = false;
	KUNIT_EXPECT_TRUE(test, t6040_dp_holds_usb3_lanes(tphy));
	scoped_guard(mutex, &tphy->lock)
		t6040_usb3_up_locked(tphy);
	KUNIT_EXPECT_FALSE(test, tphy->usb3_up);
	KUNIT_EXPECT_TRUE(test, tphy->usb3_lent);

	/* Pin D (two-lane DP) shares the lanes with USB3 when DP is off. */
	tphy->dp_two_lanes = true;
	KUNIT_EXPECT_FALSE(test, t6040_dp_holds_usb3_lanes(tphy));
}

static struct kunit_case t6040_usb3_region_test_cases[] = {
	KUNIT_CASE(t6040_usb3_regions_full_test),
	KUNIT_CASE(t6040_usb3_regions_t6032_test),
	KUNIT_CASE(t6040_usb3_dp_four_lanes_held_test),
	{}
};

static struct kunit_suite t6040_usb3_region_test_suite = {
	.name = "phy-apple-t6040-usb3-regions",
	.test_cases = t6040_usb3_region_test_cases,
};

/*
 * A USB2-only node returns 0 from t6040_dp_probe() with tphy->dp left NULL.
 * of_phy_get() treats only IS_ERR() as failure and immediately dereferences
 * phy->ops->owner on NULL, so xlate must return ERR_PTR(-ENODEV) instead.
 */
static void t6040_usb2_xlate_missing_phy_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "t6040-xlate-test");
	struct t6040_usb2_phy *tphy = kunit_kzalloc(test, sizeof(*tphy), GFP_KERNEL);
	struct phy *usb2 = kunit_kzalloc(test, sizeof(*usb2), GFP_KERNEL);
	struct phy *usb3 = kunit_kzalloc(test, sizeof(*usb3), GFP_KERNEL);
	struct phy *dp = kunit_kzalloc(test, sizeof(*dp), GFP_KERNEL);
	struct of_phandle_args args = { .args_count = 1 };
	struct phy *res;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, tphy);
	KUNIT_ASSERT_NOT_NULL(test, usb2);
	KUNIT_ASSERT_NOT_NULL(test, usb3);
	KUNIT_ASSERT_NOT_NULL(test, dp);

	dev_set_drvdata(dev, tphy);
	tphy->phy = usb2;

	args.args[0] = PHY_TYPE_USB2;
	KUNIT_EXPECT_PTR_EQ(test, t6040_usb2_xlate(dev, &args), usb2);

	args.args[0] = PHY_TYPE_DP;
	res = t6040_usb2_xlate(dev, &args);
	KUNIT_EXPECT_TRUE(test, IS_ERR(res));
	if (IS_ERR(res))
		KUNIT_EXPECT_EQ(test, PTR_ERR(res), -ENODEV);

	args.args[0] = PHY_TYPE_USB3;
	res = t6040_usb2_xlate(dev, &args);
	KUNIT_EXPECT_TRUE(test, IS_ERR(res));
	if (IS_ERR(res))
		KUNIT_EXPECT_EQ(test, PTR_ERR(res), -ENODEV);

	tphy->usb3 = usb3;
	tphy->dp = dp;
	args.args[0] = PHY_TYPE_USB3;
	KUNIT_EXPECT_PTR_EQ(test, t6040_usb2_xlate(dev, &args), usb3);
	args.args[0] = PHY_TYPE_DP;
	KUNIT_EXPECT_PTR_EQ(test, t6040_usb2_xlate(dev, &args), dp);

	tphy->phy = NULL;
	args.args[0] = PHY_TYPE_USB2;
	res = t6040_usb2_xlate(dev, &args);
	KUNIT_EXPECT_TRUE(test, IS_ERR(res));
	if (IS_ERR(res))
		KUNIT_EXPECT_EQ(test, PTR_ERR(res), -ENODEV);
}

static int t6040_dp_set_rate_timeout_stub(struct t6040_usb2_phy *tphy, int idx)
{
	return -ETIMEDOUT;
}

/*
 * A failing pin-D link-down during DP power_off must still finish teardown and
 * return 0 so phy_power_off() releases power_count and runtime PM, and the port
 * is not left wedged with dp_up/dp_mode_two_lanes stuck set.
 */
static void t6040_dp_power_off_pin_d_timeout_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "t6040-dp-off-test");
	struct t6040_usb2_phy *tphy = t6040_sleep_test_phy(test);
	struct phy *dp = kunit_kzalloc(test, sizeof(*dp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dp);

	tphy->dev = dev;
	mutex_init(&tphy->lock);
	phy_set_drvdata(dp, tphy);

	tphy->dp_up = true;
	tphy->dp_mode_two_lanes = true;
	tphy->dp_rate = 2;
	tphy->usb3_on = false;
	tphy->usb3_up = false;

	kunit_activate_static_stub(test, t6040_dp_set_rate,
				   t6040_dp_set_rate_timeout_stub);

	KUNIT_EXPECT_EQ(test, t6040_dp_power_off(dp), 0);
	KUNIT_EXPECT_FALSE(test, tphy->dp_up);
	KUNIT_EXPECT_FALSE(test, tphy->dp_mode_two_lanes);
	KUNIT_EXPECT_EQ(test, tphy->dp_rate, -1);
	KUNIT_EXPECT_TRUE(test, t6040_can_sleep_in_place(tphy));
}

/*
 * If 4-lane DP PHY bring-up fails in t6040_usb3_wake(), t6040_dp_phy_init()
 * must put CFG back to sleep and t6040_dp_power_on() must reclaim USB3 lanes
 * rather than leaving CFG unclamped and usb3_lent stuck set.
 */
static void t6040_dp_power_on_wake_fail_cleanup_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "t6040-dp-on-test");
	struct t6040_usb2_phy *tphy = kunit_kzalloc(test, sizeof(*tphy), GFP_KERNEL);
	struct phy *dp = kunit_kzalloc(test, sizeof(*dp), GFP_KERNEL);
	u32 *fake_cfg = kunit_kzalloc(test, 0x40, GFP_KERNEL);
	u32 ctrl;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, tphy);
	KUNIT_ASSERT_NOT_NULL(test, dp);
	KUNIT_ASSERT_NOT_NULL(test, fake_cfg);

	tphy->dev = dev;
	mutex_init(&tphy->lock);
	phy_set_drvdata(dp, tphy);
	tphy->regs[T6040_USB3_CFG] = (void __iomem *)fake_cfg;
	tphy->usb3_ok = true;
	tphy->dp_ok = true;

	KUNIT_EXPECT_EQ(test, t6040_dp_power_on(dp), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, tphy->dp_up);
	KUNIT_EXPECT_FALSE(test, tphy->usb3_lent);

	ctrl = fake_cfg[T6040_CFG_CTRL / sizeof(u32)];
	KUNIT_EXPECT_EQ(test, ctrl & T6040_CFG_CTRL_SLEEP_B_SML, 0U);
	KUNIT_EXPECT_NE(test, ctrl & T6040_CFG_CTRL_CLAMP, 0U);
}

static struct kunit_case t6040_dp_xlate_test_cases[] = {
	KUNIT_CASE(t6040_usb2_xlate_missing_phy_test),
	KUNIT_CASE(t6040_dp_power_off_pin_d_timeout_test),
	KUNIT_CASE(t6040_dp_power_on_wake_fail_cleanup_test),
	{}
};

static struct kunit_suite t6040_dp_xlate_test_suite = {
	.name = "phy-apple-t6040-dp-xlate",
	.test_cases = t6040_dp_xlate_test_cases,
};

kunit_test_suites(&t6040_recovery_test_suite, &t6040_sleep_test_suite,
		  &t6040_usb2_mode_test_suite, &t6040_usb3_region_test_suite,
		  &t6040_dp_xlate_test_suite);
