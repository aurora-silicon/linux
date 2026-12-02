// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/test.h>
#include <linux/soc/apple/pmp-cooling.h>
#include <linux/soc/apple/pmp-power-policy.h>
#include "apple-pmp-confirm.h"
#include "apple-pmp-hold.h"

static void apple_pmp_test_fault_recovery(struct kunit *test)
{
	struct apple_pmp_cooling state;
	unsigned int i;

	apple_pmp_cooling_init(&state);
	for (i = 0; i < 100; i++)
		apple_pmp_cooling_sample(&state, 20000000, 50000, 0);
	KUNIT_EXPECT_TRUE(test, state.hard);
	KUNIT_EXPECT_EQ(test, state.good_reads, 1U);
	for (i = 2; i <= 10; i++)
		apple_pmp_cooling_sample(&state, i * 20000000ULL, 50000, 0);
	KUNIT_EXPECT_FALSE(test, state.hard);
	KUNIT_EXPECT_EQ(test, state.level, 8U);
	apple_pmp_cooling_sample(&state, 400000000, 50000, 0);
	KUNIT_EXPECT_EQ(test, state.level, 7U);
	apple_pmp_cooling_sample(&state, 405000000, 50000, -EIO);
	KUNIT_EXPECT_TRUE(test, state.hard);
	KUNIT_EXPECT_EQ(test, state.level, 8U);
}

static void apple_pmp_test_poll_cadence(struct kunit *test)
{
	struct apple_pmp_cooling state;
	unsigned int i;

	apple_pmp_cooling_init(&state);
	KUNIT_EXPECT_TRUE(test, apple_pmp_cooling_fast(&state, 50000, 0));
	for (i = 1; i <= 10; i++)
		apple_pmp_cooling_sample(&state, i * 20000000ULL, 50000, 0);
	KUNIT_EXPECT_FALSE(test, state.hard);
	/* Recovery still holds a cooling level until it has been released. */
	KUNIT_EXPECT_TRUE(test, apple_pmp_cooling_fast(&state, 50000, 0));
	for (i = 0; i < 40 && state.level; i++)
		apple_pmp_cooling_sample(&state, 400000000ULL + i * 100000000ULL,
					 50000, 0);
	KUNIT_EXPECT_EQ(test, state.level, 0U);
	KUNIT_EXPECT_FALSE(test, apple_pmp_cooling_fast(&state, 50000, 0));
	KUNIT_EXPECT_FALSE(test, apple_pmp_cooling_fast(&state, APPLE_PMP_FAST_POLL_MC - 1, 0));
	KUNIT_EXPECT_TRUE(test, apple_pmp_cooling_fast(&state, APPLE_PMP_FAST_POLL_MC, 0));
	KUNIT_EXPECT_TRUE(test, apple_pmp_cooling_fast(&state, 50000, -EIO));
}

static void apple_pmp_test_critical_confirmation(struct kunit *test)
{
	struct apple_pmp_confirmation state = {};
	unsigned int i;

	for (i = 0; i < 100; i++)
		apple_pmp_confirmation_sample(&state, APPLE_PMP_CRITICAL_MC, 0, 10000000);
	KUNIT_EXPECT_EQ(test, state.count, 1U);
	KUNIT_EXPECT_FALSE(test, state.confirmed);
	apple_pmp_confirmation_sample(&state, APPLE_PMP_CRITICAL_MC, -EIO, 15000000);
	KUNIT_EXPECT_EQ(test, state.count, 0U);
	for (i = 0; i < 3; i++)
		apple_pmp_confirmation_sample(&state, APPLE_PMP_CRITICAL_MC, 0,
					      20000000 + i * 5000000ULL);
	KUNIT_EXPECT_TRUE(test, state.confirmed);
	apple_pmp_confirmation_sample(&state, 0, -EIO, 40000000);
	KUNIT_EXPECT_TRUE(test, state.confirmed);
}

static void apple_pmp_test_power_validation(struct kunit *test)
{
	struct apple_pmp_power_policy state;
	u32 mw;
	u32 rails[3] = { 4000, 1000, 0 };

	KUNIT_EXPECT_TRUE(test, apple_pmp_power_decode(0x3f800000, &mw));
	KUNIT_EXPECT_EQ(test, mw, 1000U);
	KUNIT_EXPECT_FALSE(test, apple_pmp_power_decode(0x7f800000, &mw));
	KUNIT_EXPECT_FALSE(test, apple_pmp_power_decode(0xbf800000, &mw));
	KUNIT_EXPECT_FALSE(test, apple_pmp_power_decode(0x42500000, &mw));
	apple_pmp_power_init(&state);
	apple_pmp_power_sample(&state, 500000000, rails, 60000, -EIO);
	KUNIT_EXPECT_TRUE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.level[0], 8U);
	KUNIT_EXPECT_EQ(test, state.level[1], 8U);
}

static void apple_pmp_test_gpu_budget_freshness(struct kunit *test)
{
	u64 now = 10000000000ULL;
	u64 publication = apple_pmp_gpu_budget_pack(3, now);

	KUNIT_EXPECT_EQ(test, apple_pmp_gpu_budget_level(0, now), 8U);
	KUNIT_EXPECT_EQ(test, apple_pmp_gpu_budget_level(publication, now), 3U);
	KUNIT_EXPECT_EQ(test, apple_pmp_gpu_budget_level(publication,
				 now + APPLE_PMP_POWER_STALE_NS), 3U);
	KUNIT_EXPECT_EQ(test, apple_pmp_gpu_budget_level(publication,
				 now + APPLE_PMP_POWER_STALE_NS + 1000000), 8U);
	KUNIT_EXPECT_EQ(test, apple_pmp_gpu_budget_level(publication, now - 1000000), 8U);
	KUNIT_EXPECT_EQ(test, apple_pmp_gpu_budget_level(publication | 15, now), 8U);
	KUNIT_EXPECT_EQ(test, apple_pmp_gpu_budget_level(
			 apple_pmp_gpu_budget_pack(0, now), now), 0U);
	KUNIT_EXPECT_EQ(test, apple_pmp_gpu_budget_level(
			 apple_pmp_gpu_budget_pack(100, now), now), 8U);
}

static void apple_pmp_test_shared_power_arbitration(struct kunit *test)
{
	struct apple_pmp_power_policy state;
	u32 rails[3] = {2000, 500, 12000};
	u32 idle[3] = {2000, 500, 500};

	apple_pmp_power_init(&state);
	/* A confirmed, warm, exhausted-burst policy with all domains released. */
	for (unsigned int i = 1; i <= 3; i++)
		apple_pmp_power_sample(&state, i * 500000000ULL, idle, 85000, 0);
	state.level[0] = state.level[1] = state.level[2] = 0;
	apple_pmp_power_sample(&state, 2500000000ULL, rails, 85000, 0);
	KUNIT_EXPECT_EQ(test, state.total_mw, 14500);
	/* GPU is the largest measured consumer even with its existing 4x weight. */
	KUNIT_EXPECT_EQ(test, state.level[0], 0U);
	KUNIT_EXPECT_EQ(test, state.level[1], 0U);
	KUNIT_EXPECT_EQ(test, state.level[2], 1U);
	/* Repeated observations cannot buy another control step. */
	apple_pmp_power_sample(&state, 2500000000ULL, idle, 85000, 0);
	KUNIT_EXPECT_EQ(test, state.level[2], 1U);
	apple_pmp_power_sample(&state, 3500000000ULL, idle, 85000, 0);
	KUNIT_EXPECT_EQ(test, state.level[2], 0U);
	apple_pmp_power_sample(&state, 4000000000ULL, idle, 85000, -EIO);
	KUNIT_EXPECT_TRUE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.level[2], 8U);
}

static void apple_pmp_test_gpu_attachment(struct kunit *test)
{
	struct apple_pmp_power_policy state;
	u32 rails[3] = {2000, 500, 12000};

	apple_pmp_power_init(&state);
	apple_pmp_power_set_active(&state, 3);
	KUNIT_EXPECT_EQ(test, state.level[2], 0U);
	for (unsigned int i = 1; i <= 3; i++)
		apple_pmp_power_sample(&state, i * 500000000ULL, rails, 85000, 0);
	KUNIT_EXPECT_EQ(test, state.total_mw, 2500);
	KUNIT_EXPECT_EQ(test, state.level[2], 0U);
	apple_pmp_power_set_active(&state, 7);
	KUNIT_EXPECT_EQ(test, state.level[2], 8U);
	apple_pmp_power_sample(&state, 2000000000ULL, rails, 85000, 0);
	KUNIT_EXPECT_EQ(test, state.total_mw, 14500);
	apple_pmp_power_set_active(&state, 3);
	apple_pmp_power_sample(&state, 2500000000ULL, rails, 85000, -EIO);
	KUNIT_EXPECT_EQ(test, state.level[0], 8U);
	KUNIT_EXPECT_EQ(test, state.level[1], 8U);
	KUNIT_EXPECT_EQ(test, state.level[2], 0U);
}

static void apple_pmp_test_gated_hold(struct kunit *test)
{
	struct apple_pmp_gated_hold hold;
	long mc = 0;

	apple_pmp_gated_hold_reset(&hold);
	/* Startup fails closed on -ENODATA even when CPUs are idle. */
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 1000000000ULL, &mc,
						    -ENODATA, true),
			-ENODATA);

	/* Seed with a cool valid reading. */
	mc = 45000;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 1000000000ULL, &mc,
						    0, true),
			0);
	KUNIT_EXPECT_EQ(test, mc, 45000L);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 1000000000ULL);

	/*
	 * Idle CPUs ride out dark sensors up to APPLE_PMP_GATED_IDLE_CAP_NS,
	 * advancing valid_ns while keeping real_valid_ns anchored to the last
	 * real sample.
	 */
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 10000000000ULL, &mc,
						    -ENODATA, true),
			0);
	KUNIT_EXPECT_EQ(test, mc, 45000L);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 10000000000ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 1000000000ULL);

	/* Once work begins, the hold lasts < APPLE_PMP_GATED_HOLD_NS, then fails closed. */
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold,
						    10000000000ULL +
						    APPLE_PMP_GATED_HOLD_NS - 1,
						    &mc, -ENODATA, false),
			0);
	KUNIT_EXPECT_EQ(test, mc, 45000L);
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold,
						    10000000000ULL +
						    APPLE_PMP_GATED_HOLD_NS,
						    &mc, -ENODATA, false),
			-ENODATA);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 0ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 0ULL);

	/* A fault cannot clear on subsequent idle -ENODATA without a live sample. */
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 13000000000ULL, &mc,
						    -ENODATA, true),
			-ENODATA);

	/* Absolute idle cap fails closed even when CPUs stay idle continuously. */
	mc = 48000;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 20000000000ULL, &mc,
						    0, true),
			0);
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold,
						    20000000000ULL +
						    APPLE_PMP_GATED_IDLE_CAP_NS - 1,
						    &mc, -ENODATA, true),
			0);
	KUNIT_EXPECT_EQ(test, mc, 48000L);
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold,
						    20000000000ULL +
						    APPLE_PMP_GATED_IDLE_CAP_NS,
						    &mc, -ENODATA, true),
			-ENODATA);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 0ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 0ULL);

	/* Busy transition near the idle cap still cannot exceed the absolute cap. */
	mc = 49000;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 40000000000ULL, &mc,
						    0, true),
			0);
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold,
						    40000000000ULL +
						    APPLE_PMP_GATED_IDLE_CAP_NS -
						    500000000ULL,
						    &mc, -ENODATA, true),
			0);
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold,
						    40000000000ULL +
						    APPLE_PMP_GATED_IDLE_CAP_NS,
						    &mc, -ENODATA, false),
			-ENODATA);

	/*
	 * A reading at APPLE_PMP_GATED_HOLD_MC is held only across one transient
	 * refresh glitch (up to APPLE_PMP_TRANSIENT_HOLD_NS), even while idle.
	 */
	mc = APPLE_PMP_GATED_HOLD_MC;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 60000000000ULL, &mc,
						    0, true),
			0);
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 60000000000ULL +
						    APPLE_PMP_TRANSIENT_HOLD_NS,
						    &mc, -ENODATA, true),
			0);
	KUNIT_EXPECT_EQ(test, mc, (long)APPLE_PMP_GATED_HOLD_MC);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 60000000000ULL);
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 60000000000ULL +
						    APPLE_PMP_TRANSIENT_HOLD_NS + 1,
						    &mc, -ENODATA, true),
			-ENODATA);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 0ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 0ULL);

	/* At or above passive throttling there is no transient hold either. */
	mc = APPLE_PMP_PASSIVE_MC;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 62000000000ULL, &mc,
						    0, true),
			0);
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 62000000001ULL, &mc,
						    -ENODATA, true),
			-ENODATA);

	/* Non-ENODATA errors always fail closed and invalidate the hold. */
	mc = 50000;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 65000000000ULL, &mc,
						    0, true),
			0);
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 65100000000ULL, &mc,
						    -EIO, true),
			-EIO);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 0ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 0ULL);

	/*
	 * Sleep resume restarts the busy-hold clock for a cool valid hold, but
	 * keeps the real-sample age: ktime does not count the suspended time.
	 */
	mc = 52000;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 70000000000ULL, &mc,
						    0, false),
			0);
	apple_pmp_gated_hold_resume(&hold, 71500000000ULL);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 71500000000ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 70000000000ULL);
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 73000000000ULL, &mc,
						    -ENODATA, false),
			0);
	KUNIT_EXPECT_EQ(test, mc, 52000L);

	/*
	 * Aborted suspends run .complete without a new sample: however often it
	 * runs, the absolute cap still counts from the last real read.
	 */
	apple_pmp_gated_hold_resume(&hold, 80000000000ULL);
	apple_pmp_gated_hold_resume(&hold, 84900000000ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 70000000000ULL);
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 70000000000ULL +
						    APPLE_PMP_GATED_IDLE_CAP_NS - 1,
						    &mc, -ENODATA, true),
			0);
	apple_pmp_gated_hold_resume(&hold, 70000000000ULL +
				    APPLE_PMP_GATED_IDLE_CAP_NS - 1);
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 70000000000ULL +
						    APPLE_PMP_GATED_IDLE_CAP_NS,
						    &mc, -ENODATA, true),
			-ENODATA);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 0ULL);
	mc = 52000;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 151000000000ULL, &mc,
						    0, false),
			0);

	/* Resume must not grant a hold after a hot reading or fault. */
	mc = APPLE_PMP_GATED_HOLD_MC;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample(&hold, 152000000000ULL, &mc,
						    0, false),
			0);
	apple_pmp_gated_hold_resume(&hold, 160000000000ULL);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 152000000000ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 152000000000ULL);
	apple_pmp_gated_hold_reset(&hold);
	apple_pmp_gated_hold_resume(&hold, 165000000000ULL);
	KUNIT_EXPECT_EQ(test, hold.valid_ns, 0ULL);
	KUNIT_EXPECT_EQ(test, hold.real_valid_ns, 0ULL);
}

static void apple_pmp_test_cpu_idle_tracker(struct kunit *test)
{
	struct apple_pmp_idle_tracker tracker;
	struct apple_pmp_cpu_sample cpus[10] = {};
	struct apple_pmp_idle_acc acc;
	unsigned int i;

	/* Summed permille avoids per-CPU truncation (10 CPUs x 2.9% = 290). */
	KUNIT_EXPECT_EQ(test, apple_pmp_cpus_busy_permille(0, 0, 10), 1000U);
	KUNIT_EXPECT_EQ(test, apple_pmp_cpus_busy_permille(100, 1000, 0), 1000U);
	KUNIT_EXPECT_EQ(test, apple_pmp_cpus_busy_permille(29000, 1000000, 10), 290U);
	KUNIT_EXPECT_EQ(test, apple_pmp_cpus_busy_permille(24000, 1000000, 10), 240U);
	KUNIT_EXPECT_EQ(test, apple_pmp_cpus_busy_permille(25000, 1000000, 10), 250U);

	apple_pmp_idle_tracker_reset(&tracker);
	KUNIT_EXPECT_TRUE(test, apple_pmp_idle_window_due(&tracker, 100000000ULL));

	/* First call only primes per-CPU baselines and fails closed (not idle). */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	for (i = 0; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 100000, 100000);
	KUNIT_EXPECT_FALSE(test, apple_pmp_idle_finish(&tracker, &acc, 100000000ULL));

	/* Inside APPLE_PMP_IDLE_WINDOW_NS, window is not due yet. */
	KUNIT_EXPECT_FALSE(test,
			   apple_pmp_idle_window_due(&tracker,
						     100000000ULL +
						     APPLE_PMP_IDLE_WINDOW_NS - 1));
	KUNIT_EXPECT_TRUE(test,
			  apple_pmp_idle_window_due(&tracker,
						    100000000ULL +
						    APPLE_PMP_IDLE_WINDOW_NS));

	/* Ten CPUs each at 2.9% busy sum to 290 permille (>= 250) -> busy. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	for (i = 0; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 197100, 200000);
	KUNIT_EXPECT_FALSE(test, apple_pmp_idle_finish(&tracker, &acc, 200000000ULL));

	/* Ten CPUs each at 2.4% busy sum to 240 permille (< 250) -> idle. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	for (i = 0; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 294700, 300000);
	KUNIT_EXPECT_TRUE(test, apple_pmp_idle_finish(&tracker, &acc, 300000000ULL));

	/* One CPU at 25% + nine fully idle (with slight tick skew di > dw) -> busy. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	apple_pmp_idle_add_cpu(&acc, &cpus[0], true, 369700, 400000);
	for (i = 1; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 394800, 400000);
	KUNIT_EXPECT_FALSE(test, apple_pmp_idle_finish(&tracker, &acc, 400000000ULL));

	/* Offline CPU clears its baseline without breaking idle detection. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	apple_pmp_idle_add_cpu(&acc, &cpus[0], false, 0, 0);
	for (i = 1; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 494800, 500000);
	KUNIT_EXPECT_TRUE(test, apple_pmp_idle_finish(&tracker, &acc, 500000000ULL));
	KUNIT_EXPECT_EQ(test, cpus[0].wall, 0ULL);

	/* Re-onlining CPU 0 fails closed for one window to re-prime its baseline. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	apple_pmp_idle_add_cpu(&acc, &cpus[0], true, 600000, 600000);
	for (i = 1; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 594800, 600000);
	KUNIT_EXPECT_FALSE(test, apple_pmp_idle_finish(&tracker, &acc, 600000000ULL));

	/* Next window with all CPUs primed and quiet is idle again. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	apple_pmp_idle_add_cpu(&acc, &cpus[0], true, 700000, 700000);
	for (i = 1; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 694800, 700000);
	KUNIT_EXPECT_TRUE(test, apple_pmp_idle_finish(&tracker, &acc, 700000000ULL));

	/* Zero idle advance on one CPU counts as 100% busy for that core -> busy. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	apple_pmp_idle_add_cpu(&acc, &cpus[0], true, 700000, 800000);
	for (i = 1; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 794800, 800000);
	KUNIT_EXPECT_FALSE(test, apple_pmp_idle_finish(&tracker, &acc, 800000000ULL));

	/* Non-advancing wall time on any online CPU fails closed. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	apple_pmp_idle_add_cpu(&acc, &cpus[0], true, 700000, 800000);
	for (i = 1; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], true, 894800, 900000);
	KUNIT_EXPECT_FALSE(test, apple_pmp_idle_finish(&tracker, &acc, 900000000ULL));

	/* All CPUs offline fails closed. */
	apple_pmp_idle_begin(&acc, tracker.window_ns != 0);
	for (i = 0; i < ARRAY_SIZE(cpus); i++)
		apple_pmp_idle_add_cpu(&acc, &cpus[i], false, 0, 0);
	KUNIT_EXPECT_FALSE(test, apple_pmp_idle_finish(&tracker, &acc, 1000000000ULL));
}

static void apple_pmp_test_zone_notify(struct kunit *test)
{
	struct apple_pmp_zone_notify notify;
	const u64 interval = 100000000ULL;

	apple_pmp_zone_notify_reset(&notify);

	/* Healthy updates are throttled to the governor interval (never re-enable). */
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 100000000ULL, 0,
							false, interval),
			APPLE_PMP_ZONE_UPDATE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 150000000ULL, 0,
							false, interval),
			APPLE_PMP_ZONE_NONE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 200000000ULL, 0,
							false, interval),
			APPLE_PMP_ZONE_UPDATE);

	/* Fault entry notifies once; subsequent fault polls let thermal_core back off. */
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 205000000ULL,
							-ENODATA, false, interval),
			APPLE_PMP_ZONE_UPDATE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 210000000ULL,
							-ENODATA, false, interval),
			APPLE_PMP_ZONE_NONE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 500000000ULL,
							-ENODATA, false, interval),
			APPLE_PMP_ZONE_NONE);

	/* Recovery notifies immediately without waiting for the governor interval. */
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 505000000ULL, 0,
							false, interval),
			APPLE_PMP_ZONE_UPDATE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 510000000ULL, 0,
							false, interval),
			APPLE_PMP_ZONE_NONE);

	/* Recovery after thermal_zone_broken_disable() re-enables, then updates on next poll. */
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 600000000ULL,
							-ENODATA, false, interval),
			APPLE_PMP_ZONE_UPDATE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 700000000ULL,
							-ENODATA, true, interval),
			APPLE_PMP_ZONE_NONE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 705000000ULL, 0,
							true, interval),
			APPLE_PMP_ZONE_REENABLE);
	/* Failed re-enable retries are throttled to interval_ns. */
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 710000000ULL, 0,
							true, interval),
			APPLE_PMP_ZONE_NONE);
	/* A recurring fault while re-enable is pending stays quiet until recovery. */
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 715000000ULL,
							-ENODATA, true, interval),
			APPLE_PMP_ZONE_NONE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 720000000ULL, 0,
							true, interval),
			APPLE_PMP_ZONE_REENABLE);
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 820000000ULL, 0,
							true, interval),
			APPLE_PMP_ZONE_REENABLE);
	/* Once re-enable clears fault_disabled, the next good sample updates immediately. */
	KUNIT_EXPECT_EQ(test,
			(int)apple_pmp_zone_notify_step(&notify, 825000000ULL, 0,
							false, interval),
			APPLE_PMP_ZONE_UPDATE);
}

static void apple_pmp_test_fault_disable_origin(struct kunit *test)
{
	int core_task = 0, user_task = 0;

	/* The core's broken-sensor disable runs in the task whose read failed. */
	KUNIT_EXPECT_TRUE(test, apple_pmp_fault_disable(&core_task, &core_task,
							-ENODATA));
	KUNIT_EXPECT_TRUE(test, apple_pmp_fault_disable(&core_task, &core_task,
							-EIO));
	/* A user space disable during the same fault comes from another task. */
	KUNIT_EXPECT_FALSE(test, apple_pmp_fault_disable(&core_task, &user_task,
							 -ENODATA));
	/* No failed read, or a healthy or still-starting zone: never a fault disable. */
	KUNIT_EXPECT_FALSE(test, apple_pmp_fault_disable(NULL, &user_task,
							 -ENODATA));
	KUNIT_EXPECT_FALSE(test, apple_pmp_fault_disable(&core_task, &core_task, 0));
	KUNIT_EXPECT_FALSE(test, apple_pmp_fault_disable(&core_task, &core_task,
							 -EAGAIN));
	/*
	 * A user task that reads a failing temp and then writes mode=disabled
	 * itself is not recorded as the failed reader, so its disable stays.
	 */
	KUNIT_EXPECT_PTR_EQ(test, apple_pmp_fault_reader(&user_task, false), NULL);
	KUNIT_EXPECT_FALSE(test,
			   apple_pmp_fault_disable(apple_pmp_fault_reader(&user_task, false),
						   &user_task, -ENODATA));
	KUNIT_EXPECT_PTR_EQ(test, apple_pmp_fault_reader(&core_task, true),
			    (const void *)&core_task);
	KUNIT_EXPECT_TRUE(test,
			  apple_pmp_fault_disable(apple_pmp_fault_reader(&core_task, true),
						  &core_task, -ENODATA));
}

static void apple_pmp_test_unbudgeted(struct kunit *test)
{
	struct apple_pmp_power_policy state;
	u32 rails[3] = {20000, 4000, 12000};
	unsigned long long now = 0;
	unsigned int i;

	apple_pmp_power_init_unbudgeted(&state);
	apple_pmp_power_set_active(&state, 7);
	/* A cool start grants no burst credit; restricted until confirmed. */
	for (i = 1; i <= 3; i++)
		apple_pmp_power_sample(&state, now += 500000000ULL, rails, 50000, 0);
	KUNIT_EXPECT_FALSE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.credit_mj, 0LL);
	KUNIT_EXPECT_EQ(test, state.level[0] + state.level[1] + state.level[2], 23U);
	/* Then one step per second, however hot and loaded. */
	for (i = 0; i < 20; i++)
		apple_pmp_power_sample(&state, now += 500000000ULL, rails, 105000, 0);
	KUNIT_EXPECT_EQ(test, state.level[0] + state.level[1] + state.level[2], 13U);
	/* Sustained heavy load on a hot die never restricts again. */
	for (i = 0; i < 1200; i++)
		apple_pmp_power_sample(&state, now += 500000000ULL, rails, 105000, 0);
	KUNIT_EXPECT_EQ(test, state.total_mw, 36000);
	KUNIT_EXPECT_EQ(test, state.level[0], 0U);
	KUNIT_EXPECT_EQ(test, state.level[1], 0U);
	KUNIT_EXPECT_EQ(test, state.level[2], 0U);
	KUNIT_EXPECT_EQ(test, state.credit_mj, 0LL);
	/* A rail fault still selects full protection. */
	apple_pmp_power_sample(&state, now += 500000000ULL, rails, 105000, -EIO);
	KUNIT_EXPECT_TRUE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.level[0], 8U);
	KUNIT_EXPECT_EQ(test, state.level[2], 8U);
	/* Recovery: three good samples, then one step per second. */
	for (i = 0; i < 22; i++)
		apple_pmp_power_sample(&state, now += 500000000ULL, rails, 105000, 0);
	KUNIT_EXPECT_EQ(test, state.level[0] + state.level[1] + state.level[2], 14U);
	for (i = 0; i < 38; i++)
		apple_pmp_power_sample(&state, now += 500000000ULL, rails, 105000, 0);
	KUNIT_EXPECT_EQ(test, state.level[0] + state.level[1] + state.level[2], 0U);
	/* A telemetry gap also selects full protection. */
	apple_pmp_power_sample(&state, now += 2500000000ULL, rails, 105000, 0);
	KUNIT_EXPECT_TRUE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.level[1], 8U);
}

static void apple_pmp_test_unbudgeted_dark(struct kunit *test)
{
	struct apple_pmp_power_policy state, budgeted;
	u32 rails[3] = {400, 200, 100};
	u32 load[3] = {15000, 3000, 0};
	unsigned long long now = 0;
	unsigned int i;

	apple_pmp_power_init_unbudgeted(&state);
	apple_pmp_power_set_active(&state, 7);
	for (i = 0; i < 60; i++)
		apple_pmp_power_sample(&state, now += 500000000ULL, load, 60000, 0);
	KUNIT_EXPECT_FALSE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.level[0] + state.level[1] + state.level[2], 0U);
	/* A 10 s dark-sensor span keeps rail telemetry fresh without clamping. */
	for (i = 0; i < 20; i++)
		apple_pmp_power_dark(&state, now += 500000000ULL, rails);
	KUNIT_EXPECT_FALSE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.last_ns, now);
	KUNIT_EXPECT_EQ(test, state.total_mw, 700);
	KUNIT_EXPECT_EQ(test, state.level[0] + state.level[1] + state.level[2], 0U);
	apple_pmp_power_sample(&state, now += 500000000ULL, load, 65000, 0);
	KUNIT_EXPECT_FALSE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.level[0] + state.level[1] + state.level[2], 0U);
	/* A genuine >2 s gap while dark still fails closed. */
	apple_pmp_power_dark(&state, now += 2500000000ULL, rails);
	KUNIT_EXPECT_TRUE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.level[0], 8U);
	KUNIT_EXPECT_EQ(test, state.level[1], 8U);
	KUNIT_EXPECT_EQ(test, state.level[2], 8U);
	/* Dark samples never clear a latched fault or release levels. */
	for (i = 0; i < 10; i++)
		apple_pmp_power_dark(&state, now += 500000000ULL, rails);
	KUNIT_EXPECT_TRUE(test, state.fault);
	KUNIT_EXPECT_EQ(test, state.level[0] + state.level[1] + state.level[2], 24U);
	/* On a budgeted (Air) policy, apple_pmp_power_dark() is a no-op. */
	apple_pmp_power_init(&budgeted);
	apple_pmp_power_set_active(&budgeted, 3);
	apple_pmp_power_sample(&budgeted, 500000000ULL, load, 60000, 0);
	apple_pmp_power_dark(&budgeted, 1000000000ULL, rails);
	KUNIT_EXPECT_EQ(test, budgeted.last_ns, 500000000ULL);
	KUNIT_EXPECT_EQ(test, budgeted.total_mw, 18000);
}

static void apple_pmp_test_cool_poll_interval(struct kunit *test)
{
	struct apple_pmp_cooling state;
	unsigned int i;

	/* Startup / hard recovery always runs at 5 ms. */
	apple_pmp_cooling_init(&state);
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, 35000, 0),
			APPLE_PMP_POLL_MS);

	/* Settle startup and release envelope. */
	for (i = 1; i <= 10; i++)
		apple_pmp_cooling_sample(&state, i * 20000000ULL, 40000, 0);
	for (i = 0; i < 40 && state.level; i++)
		apple_pmp_cooling_sample(&state, 400000000ULL + i * 100000000ULL,
					 40000, 0);
	KUNIT_EXPECT_EQ(test, state.level, 0U);

	/* Settled cool (< 90 C) runs at 200 ms, inside the 50-250 ms slope window. */
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, 35000, 0),
			APPLE_PMP_COOL_POLL_MS);
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, APPLE_PMP_COOL_POLL_MC - 1, 0),
			APPLE_PMP_COOL_POLL_MS);
	KUNIT_EXPECT_LT(test, APPLE_PMP_COOL_POLL_MS, 250U);

	/* Warm band (90..94.9 C) tightens to 100 ms to protect transient hold. */
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, APPLE_PMP_COOL_POLL_MC, 0),
			APPLE_PMP_SLOW_POLL_MS);
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, APPLE_PMP_FAST_POLL_MC - 1, 0),
			APPLE_PMP_SLOW_POLL_MS);

	/* Hot (>= 95 C), error, or active cooling immediately uses 5 ms. */
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, APPLE_PMP_FAST_POLL_MC, 0),
			APPLE_PMP_POLL_MS);
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, 35000, -ENODATA),
			APPLE_PMP_POLL_MS);
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, 35000, -EIO),
			APPLE_PMP_POLL_MS);
	state.level = 1;
	KUNIT_EXPECT_EQ(test, apple_pmp_poll_interval_ms(&state, 35000, 0),
			APPLE_PMP_POLL_MS);
}

static void apple_pmp_test_dark_hold_scaling(struct kunit *test)
{
	unsigned long long prev = APPLE_PMP_GATED_HOLD_MAX_NS;
	long mc;

	KUNIT_EXPECT_EQ(test, APPLE_PMP_GATED_NS_PER_MC, 250000ULL);
	KUNIT_EXPECT_EQ(test, APPLE_PMP_GATED_COOL_NS_PER_MC, 500000ULL);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(95000), APPLE_PMP_GATED_HOLD_NS);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(90000), APPLE_PMP_GATED_HOLD_NS);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(85000), 5250000000ULL);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(75000), 7750000000ULL);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(70000), 18000000000ULL);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(54000), 26000000000ULL);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(46000), APPLE_PMP_GATED_HOLD_MAX_NS);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(40000), APPLE_PMP_GATED_HOLD_MAX_NS);
	KUNIT_EXPECT_EQ(test, apple_pmp_gated_hold_ns(0), APPLE_PMP_GATED_HOLD_MAX_NS);

	for (mc = 0; mc < APPLE_PMP_GATED_SCALED_MAX_MC; mc += 250) {
		unsigned long long hold = apple_pmp_gated_hold_ns(mc);
		unsigned long long rate = mc < APPLE_PMP_GATED_WARM_MC ?
					  APPLE_PMP_GATED_COOL_NS_PER_MC :
					  APPLE_PMP_GATED_NS_PER_MC;

		KUNIT_EXPECT_GE(test, hold, APPLE_PMP_GATED_HOLD_NS);
		KUNIT_EXPECT_LE(test, hold, APPLE_PMP_GATED_HOLD_MAX_NS);
		KUNIT_EXPECT_LE(test, mc + (long)(hold / rate),
				(long)APPLE_PMP_PASSIVE_MC);
		KUNIT_EXPECT_LE(test, hold, prev);
		prev = hold;
	}
}

static void apple_pmp_test_gpu_gate_debounce(struct kunit *test)
{
	struct apple_pmp_gpu_gate gate;
	u64 t = 10000000000ULL;

	apple_pmp_gpu_gate_reset(&gate);

	/* Without a prior confirmed-idle PP1b read, busy fails closed on sample 1. */
	KUNIT_EXPECT_FALSE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 80, t, 40000, true));

	/* Confirm idle rail sample, then inject a single transient PP1b blip while cool & dark. */
	t += 500000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 0, t, 40000, true));
	t += 500000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 120, t, 40000, true));
	/* Repeated thermal polls observing the same rail_ns stay debounced. */
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 120,
							t + 200000000ULL, 40000, true));
	/* Warm die (>= 75 C) fails closed immediately even on sample 1. */
	KUNIT_EXPECT_FALSE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 120,
							 t + 200000000ULL,
							 APPLE_PMP_GATED_WARM_MC, true));
	/* Non-dark read never debounces. */
	KUNIT_EXPECT_FALSE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 120,
							 t + 200000000ULL, 40000, false));

	/* Next fresh PP1b sample drops back idle -> transient cleared cleanly. */
	t += 500000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 0, t, 40000, true));
	KUNIT_EXPECT_EQ(test, gate.busy_samples, 0U);

	/* Two consecutive fresh PP1b >= 50 mW samples fail closed on sample 2. */
	t += 500000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 610, t, 40000, true));
	t += 500000000ULL;
	KUNIT_EXPECT_FALSE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 610, t, 40000, true));
	KUNIT_EXPECT_EQ(test, gate.busy_samples, APPLE_PMP_GPU_BUSY_DEBOUNCE);

	/* SMC error or stale rail timestamp always fails closed and clears had_idle. */
	t += 500000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 0, t, 40000, true));
	KUNIT_EXPECT_FALSE(test, apple_pmp_gpu_gate_idle(&gate, -EIO, t, 0, t, 40000, true));
	KUNIT_EXPECT_FALSE(test, apple_pmp_gpu_gate_idle(&gate, 0, t + 500000000ULL, 80,
							 t + 500000000ULL, 40000, true));
	t += 1000000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 0, t, 40000, true));
	KUNIT_EXPECT_FALSE(test, apple_pmp_gpu_gate_idle(&gate, 0, t, 0,
							 t + APPLE_PMP_GATED_GPU_AGE_NS + 1,
							 40000, true));
}

static void apple_pmp_test_cool_30s_hold_and_debounce(struct kunit *test)
{
	struct apple_pmp_gated_hold hold;
	struct apple_pmp_gpu_gate gate;
	u64 t0 = 20000000000ULL;
	u64 t, rail_ns, cap_ns;
	long mc = 40000;
	bool gpu_idle;

	apple_pmp_gated_hold_reset(&hold);
	apple_pmp_gpu_gate_reset(&gate);

	/* Real cool sample at t0 (40 C). */
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample_capped(&hold, t0, &mc, 0, true,
							   APPLE_PMP_GATED_HOLD_MAX_NS),
			0);

	/* Confirmed idle PP1b sample at t0 + 1.5 s. */
	rail_ns = t0 + 1500000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, rail_ns, 0,
							rail_ns, hold.valid_mc, true));

	/* Single transient PP1b blip at t0 + 10 s does not collapse the 30 s hold. */
	rail_ns = t0 + 10000000000ULL;
	t = rail_ns + 100000000ULL;
	gpu_idle = apple_pmp_gpu_gate_idle(&gate, 0, rail_ns, 100, t, hold.valid_mc, true);
	KUNIT_EXPECT_TRUE(test, gpu_idle);
	cap_ns = gpu_idle ? apple_pmp_gated_hold_ns(hold.valid_mc) :
			    APPLE_PMP_GATED_HOLD_NS;
	KUNIT_EXPECT_EQ(test, cap_ns, 30000000000ULL);
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample_capped(&hold, t, &mc, -ENODATA,
							   gpu_idle, cap_ns),
			0);
	KUNIT_EXPECT_EQ(test, mc, 40000L);

	/* Next PP1b sample returns idle; hold survives up to 29.8 s then expires at 30.0 s. */
	rail_ns = t0 + 29500000000ULL;
	t = t0 + 29800000000ULL;
	gpu_idle = apple_pmp_gpu_gate_idle(&gate, 0, rail_ns, 0, t, hold.valid_mc, true);
	KUNIT_EXPECT_TRUE(test, gpu_idle);
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample_capped(&hold, t, &mc, -ENODATA,
							   gpu_idle,
							   apple_pmp_gated_hold_ns(hold.valid_mc)),
			0);
	t = t0 + 30000000000ULL;
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample_capped(&hold, t, &mc, -ENODATA,
							   true,
							   apple_pmp_gated_hold_ns(hold.valid_mc)),
			-ENODATA);

	/* Second spell: 2 consecutive PP1b >= 50 mW samples collapse cap to 2 s and fail closed. */
	t0 = 100000000000ULL;
	mc = 40000;
	apple_pmp_gpu_gate_reset(&gate);
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample_capped(&hold, t0, &mc, 0, true,
							   APPLE_PMP_GATED_HOLD_MAX_NS),
			0);
	rail_ns = t0 + 1500000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, rail_ns, 0,
							rail_ns, hold.valid_mc, true));
	rail_ns = t0 + 10000000000ULL;
	KUNIT_EXPECT_TRUE(test, apple_pmp_gpu_gate_idle(&gate, 0, rail_ns, 610,
							rail_ns, hold.valid_mc, true));
	rail_ns = t0 + 10500000000ULL;
	gpu_idle = apple_pmp_gpu_gate_idle(&gate, 0, rail_ns, 610,
					   rail_ns, hold.valid_mc, true);
	KUNIT_EXPECT_FALSE(test, gpu_idle);
	cap_ns = gpu_idle ? apple_pmp_gated_hold_ns(hold.valid_mc) :
			    APPLE_PMP_GATED_HOLD_NS;
	KUNIT_EXPECT_EQ(test, cap_ns, APPLE_PMP_GATED_HOLD_NS);
	mc = 0;
	KUNIT_EXPECT_EQ(test,
			apple_pmp_gated_hold_sample_capped(&hold, rail_ns, &mc, -ENODATA,
							   false, cap_ns),
			-ENODATA);
}

static struct kunit_case apple_pmp_policy_cases[] = {
	KUNIT_CASE(apple_pmp_test_fault_recovery),
	KUNIT_CASE(apple_pmp_test_poll_cadence),
	KUNIT_CASE(apple_pmp_test_cool_poll_interval),
	KUNIT_CASE(apple_pmp_test_critical_confirmation),
	KUNIT_CASE(apple_pmp_test_power_validation),
	KUNIT_CASE(apple_pmp_test_gpu_budget_freshness),
	KUNIT_CASE(apple_pmp_test_shared_power_arbitration),
	KUNIT_CASE(apple_pmp_test_gpu_attachment),
	KUNIT_CASE(apple_pmp_test_gated_hold),
	KUNIT_CASE(apple_pmp_test_dark_hold_scaling),
	KUNIT_CASE(apple_pmp_test_gpu_gate_debounce),
	KUNIT_CASE(apple_pmp_test_cool_30s_hold_and_debounce),
	KUNIT_CASE(apple_pmp_test_cpu_idle_tracker),
	KUNIT_CASE(apple_pmp_test_zone_notify),
	KUNIT_CASE(apple_pmp_test_fault_disable_origin),
	KUNIT_CASE(apple_pmp_test_unbudgeted),
	KUNIT_CASE(apple_pmp_test_unbudgeted_dark),
	{},
};

static struct kunit_suite apple_pmp_policy_suite = {
	.name = "apple-pmp-policy",
	.test_cases = apple_pmp_policy_cases,
};
kunit_test_suite(apple_pmp_policy_suite);
MODULE_DESCRIPTION("KUnit tests for the Apple PMP thermal policy");
MODULE_LICENSE("Dual MIT/GPL");
