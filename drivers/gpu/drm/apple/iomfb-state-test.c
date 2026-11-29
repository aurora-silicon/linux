// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/test.h>
#include <linux/module.h>

#include "iomfb-state.h"

static void dcp_mode_success_test(struct kunit *test)
{
	struct dcp_mode_state state = { };
	bool connected = true;

	spin_lock_init(&state.lock);
	dcp_mode_begin(&state);
	KUNIT_EXPECT_FALSE(test, state.valid);
	KUNIT_EXPECT_EQ(test, dcp_mode_finish(&state, true, &connected), 0U);
	KUNIT_EXPECT_TRUE(test, state.valid);
	KUNIT_EXPECT_FALSE(test, state.changing);
}

static void dcp_mode_failure_test(struct kunit *test)
{
	struct dcp_mode_state state = { .valid = true };
	bool connected = true;

	spin_lock_init(&state.lock);
	dcp_mode_begin(&state);
	dcp_mode_finish(&state, false, &connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
	KUNIT_EXPECT_FALSE(test, state.changing);
}

static void dcp_mode_deferred_disconnect_test(struct kunit *test)
{
	struct dcp_mode_state state = { };
	bool connected = true;

	spin_lock_init(&state.lock);
	dcp_mode_begin(&state);
	KUNIT_EXPECT_EQ(test, dcp_mode_hotplug(&state, false, &connected), 0U);
	KUNIT_EXPECT_TRUE(test, connected);
	KUNIT_EXPECT_EQ(test, dcp_mode_finish(&state, true, &connected),
			(unsigned int)(DCP_HOTPLUG_VBLANK | DCP_HOTPLUG_NOTIFY));
	KUNIT_EXPECT_FALSE(test, connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
	KUNIT_EXPECT_FALSE(test, state.hotplug_pending);
}

static void dcp_mode_deferred_connect_test(struct kunit *test)
{
	struct dcp_mode_state state = { };
	bool connected = false;

	spin_lock_init(&state.lock);
	dcp_mode_begin(&state);
	dcp_mode_hotplug(&state, true, &connected);
	KUNIT_EXPECT_EQ(test, dcp_mode_finish(&state, true, &connected),
			(unsigned int)DCP_HOTPLUG_NOTIFY);
	KUNIT_EXPECT_TRUE(test, connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
	/* A recovery modeset without another link change can now succeed. */
	dcp_mode_begin(&state);
	dcp_mode_finish(&state, true, &connected);
	KUNIT_EXPECT_TRUE(test, state.valid);
}

static void dcp_mode_transient_disconnect_test(struct kunit *test)
{
	struct dcp_mode_state state = { };
	bool connected = true;

	spin_lock_init(&state.lock);
	dcp_mode_begin(&state);
	dcp_mode_hotplug(&state, false, &connected);
	dcp_mode_hotplug(&state, true, &connected);
	KUNIT_EXPECT_EQ(test, dcp_mode_finish(&state, true, &connected),
			(unsigned int)DCP_HOTPLUG_NOTIFY);
	KUNIT_EXPECT_TRUE(test, connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
}

static void dcp_mode_invalidation_order_test(struct kunit *test)
{
	struct dcp_mode_state state = { };
	bool connected = true;

	spin_lock_init(&state.lock);
	/* Invalidation just before completion must win. */
	dcp_mode_begin(&state);
	dcp_mode_invalidate(&state);
	dcp_mode_finish(&state, true, &connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
	/* So must invalidation just after completion. */
	dcp_mode_begin(&state);
	dcp_mode_finish(&state, true, &connected);
	dcp_mode_invalidate(&state);
	KUNIT_EXPECT_FALSE(test, state.valid);
}

static void dcp_mode_disconnected_test(struct kunit *test)
{
	struct dcp_mode_state state = { };
	bool connected = false;

	spin_lock_init(&state.lock);
	dcp_mode_begin(&state);
	dcp_mode_finish(&state, true, &connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
}

/* A withdrawn mode keeps the connector connected and flushes vblanks once. */
static void dcp_mode_withdraw_idle_test(struct kunit *test)
{
	struct dcp_mode_state state = { .valid = true };
	bool connected = true;

	spin_lock_init(&state.lock);
	KUNIT_EXPECT_EQ(test, dcp_mode_withdraw(&state), (unsigned int)DCP_HOTPLUG_VBLANK);
	KUNIT_EXPECT_TRUE(test, connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
	/* Described again: no state change, so no notification from here. */
	KUNIT_EXPECT_EQ(test, dcp_mode_hotplug(&state, true, &connected), 0U);
	KUNIT_EXPECT_TRUE(test, connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
	/* Not described again: the disconnect notifies once. */
	KUNIT_EXPECT_EQ(test, dcp_mode_hotplug(&state, false, &connected),
			(unsigned int)(DCP_HOTPLUG_VBLANK | DCP_HOTPLUG_NOTIFY));
	KUNIT_EXPECT_FALSE(test, connected);
	KUNIT_EXPECT_EQ(test, dcp_mode_hotplug(&state, false, &connected),
			(unsigned int)DCP_HOTPLUG_VBLANK);
}

/* During a modeset the withdrawal is deferred: one notification, mode invalid. */
static void dcp_mode_withdraw_modeset_test(struct kunit *test)
{
	struct dcp_mode_state state = { };
	bool connected = true;

	spin_lock_init(&state.lock);
	dcp_mode_begin(&state);
	KUNIT_EXPECT_EQ(test, dcp_mode_withdraw(&state), 0U);
	KUNIT_EXPECT_EQ(test, dcp_mode_finish(&state, true, &connected),
			(unsigned int)DCP_HOTPLUG_NOTIFY);
	KUNIT_EXPECT_TRUE(test, connected);
	KUNIT_EXPECT_FALSE(test, state.valid);
	/* The replay that notification asks for can then succeed. */
	dcp_mode_begin(&state);
	KUNIT_EXPECT_EQ(test, dcp_mode_finish(&state, true, &connected), 0U);
	KUNIT_EXPECT_TRUE(test, state.valid);
}

/*
 * J473 (T8112) external pipe: 360 MHz provider clock. 2560x1440 at 165 Hz
 * (666.46 MHz pixel clock) fits; 180 Hz (727.05 MHz) and 240 Hz (969.4 MHz)
 * do not. With the PMP acknowledged, or without a provider clock, nothing is
 * limited.
 */
static void dcp_provider_clock_limits_test(struct kunit *test)
{
	const unsigned long provider = 360000000;

	KUNIT_EXPECT_FALSE(test, dcp_provider_clock_limits(666460, provider, false));
	KUNIT_EXPECT_FALSE(test, dcp_provider_clock_limits(720000, provider, false));
	KUNIT_EXPECT_TRUE(test, dcp_provider_clock_limits(720001, provider, false));
	KUNIT_EXPECT_TRUE(test, dcp_provider_clock_limits(727050, provider, false));
	KUNIT_EXPECT_TRUE(test, dcp_provider_clock_limits(969400, provider, false));
	KUNIT_EXPECT_FALSE(test, dcp_provider_clock_limits(969400, provider, true));
	KUNIT_EXPECT_FALSE(test, dcp_provider_clock_limits(969400, 0, false));
}

/*
 * The same J473 pipe: the boost is wanted exactly where the provider clock
 * limit refuses a mode, so 165 Hz keeps the boot clock and 180 and 240 Hz
 * take the boost.
 */
static void dcp_pipe_clock_boost_needed_test(struct kunit *test)
{
	const unsigned long provider = 360000000;

	KUNIT_EXPECT_FALSE(test, dcp_pipe_clock_boost_needed(666460, provider));
	KUNIT_EXPECT_FALSE(test, dcp_pipe_clock_boost_needed(720000, provider));
	KUNIT_EXPECT_TRUE(test, dcp_pipe_clock_boost_needed(720001, provider));
	KUNIT_EXPECT_TRUE(test, dcp_pipe_clock_boost_needed(727050, provider));
	KUNIT_EXPECT_TRUE(test, dcp_pipe_clock_boost_needed(969400, provider));
	KUNIT_EXPECT_FALSE(test, dcp_pipe_clock_boost_needed(969400, 0));
}

/*
 * The mux as the boot loader leaves it (selector 7), with the selector macOS
 * uses at 240 Hz (5), and back: only bits 27:24 change.
 */
static void dcp_pipe_clock_mux_select_test(struct kunit *test)
{
	u32 boot = 0x87100000;
	u32 boot_sel = FIELD_GET(DCP_PIPE_CLOCK_SEL, boot);
	u32 boosted = dcp_pipe_clock_mux_select(boot, 5);

	KUNIT_EXPECT_EQ(test, boot_sel, 7U);
	KUNIT_EXPECT_EQ(test, boosted, 0x85100000U);
	KUNIT_EXPECT_EQ(test, dcp_pipe_clock_mux_select(boosted, boot_sel), boot);
	KUNIT_EXPECT_EQ(test, dcp_pipe_clock_mux_select(0xffffffff, 0), 0xf0ffffffU);
	KUNIT_EXPECT_EQ(test, dcp_pipe_clock_mux_select(0, 0xf), 0x0f000000U);
}

static struct kunit_case dcp_mode_cases[] = {
	KUNIT_CASE(dcp_provider_clock_limits_test),
	KUNIT_CASE(dcp_pipe_clock_boost_needed_test),
	KUNIT_CASE(dcp_pipe_clock_mux_select_test),
	KUNIT_CASE(dcp_mode_success_test),
	KUNIT_CASE(dcp_mode_failure_test),
	KUNIT_CASE(dcp_mode_deferred_disconnect_test),
	KUNIT_CASE(dcp_mode_deferred_connect_test),
	KUNIT_CASE(dcp_mode_transient_disconnect_test),
	KUNIT_CASE(dcp_mode_invalidation_order_test),
	KUNIT_CASE(dcp_mode_disconnected_test),
	KUNIT_CASE(dcp_mode_withdraw_idle_test),
	KUNIT_CASE(dcp_mode_withdraw_modeset_test),
	{ }
};

static struct kunit_suite dcp_mode_suite = {
	.name = "apple-iomfb-mode-state",
	.test_cases = dcp_mode_cases,
};

kunit_test_suite(dcp_mode_suite);
MODULE_DESCRIPTION("KUnit tests for the Apple DCP mode and connection state");
MODULE_LICENSE("Dual MIT/GPL");
