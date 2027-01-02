// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the schedutil governor's knee-shaped busy-boost ramp.
 *
 * Included by cpufreq_schedutil.c.
 */

#include <kunit/test.h>
#include <linux/limits.h>

static void sugov_test_busy_boost_disabled_and_bounds(struct kunit *test)
{
	const s64 max_boost_ns = (s64)UINT_MAX * NSEC_PER_USEC;
	unsigned long boost;
	s64 b, e;

	/* Disabled, non-positive elapsed/boost, or zero capacity yields 0. */
	KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(5000000, 0, 1024), 0UL);
	KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(5000000, -1, 1024), 0UL);
	KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(0, 56000000, 1024), 0UL);
	KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(-500000, 56000000, 1024), 0UL);
	KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(56000000, 56000000, 0), 0UL);

	/*
	 * Smallest positive boost_ns (1..16 ns, where shifted breakpoints
	 * collapse to 0): never divides by zero, stays monotonic, and remains
	 * strictly below max_cap until elapsed_ns == boost_ns.
	 */
	for (b = 1; b <= 16; b++) {
		unsigned long prev = 0;

		for (e = 0; e <= b; e++) {
			boost = sugov_busy_boost_util(e, b, 1024);
			KUNIT_EXPECT_GE(test, boost, prev);
			if (e < b)
				KUNIT_EXPECT_LT(test, map_util_perf(boost), 1024UL);
			else
				KUNIT_EXPECT_EQ(test, boost, 1024UL);
			prev = boost;
		}
	}

	/* Largest sysfs busy_boost_us (UINT_MAX) ramps without 64-bit overflow. */
	KUNIT_EXPECT_EQ(test, sugov_busy_boost_util((max_boost_ns >> 4) - 1,
						    max_boost_ns, 1024), 0UL);
	boost = sugov_busy_boost_util(max_boost_ns >> 3, max_boost_ns, 1024);
	KUNIT_EXPECT_EQ(test, map_util_perf(boost), 511UL);
	boost = sugov_busy_boost_util(max_boost_ns - (max_boost_ns >> 2),
				      max_boost_ns, 1024);
	KUNIT_EXPECT_EQ(test, map_util_perf(boost), 767UL);
	KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(max_boost_ns,
						    max_boost_ns, 1024), 1024UL);
}

static void sugov_test_busy_boost_short_burst_unboosted(struct kunit *test)
{
	const s64 default_ns = (s64)SUGOV_BUSY_BOOST_US * NSEC_PER_USEC;
	const s64 onset_ns = default_ns >> 4;
	static const unsigned long caps[] = { 426, 1024 };
	unsigned int i;

	KUNIT_EXPECT_EQ(test, SUGOV_BUSY_BOOST_US, 56000U);
	KUNIT_EXPECT_EQ(test, onset_ns, 3500000LL);

	for (i = 0; i < ARRAY_SIZE(caps); i++) {
		unsigned long cap = caps[i];

		KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(100000, default_ns, cap), 0UL);
		KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(1000000, default_ns, cap), 0UL);
		KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(1500000, default_ns, cap), 0UL);
		KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(3000000, default_ns, cap), 0UL);
		KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(onset_ns - 1, default_ns, cap), 0UL);
	}
}

static void sugov_test_busy_boost_progressive_ramp(struct kunit *test)
{
	const s64 default_ns = (s64)SUGOV_BUSY_BOOST_US * NSEC_PER_USEC;
	static const unsigned long caps[] = { 426, 1024 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(caps); i++) {
		unsigned long cap = caps[i];
		unsigned long prev = 0;
		s64 ms;

		/*
		 * From 4 ms to 55 ms, boost grows monotonically and effective
		 * performance (after map_util_perf's 1.25x headroom) stays
		 * strictly below max_cap so the CPU walks intermediate OPPs.
		 */
		for (ms = 4; ms < 56; ms++) {
			unsigned long boost =
				sugov_busy_boost_util(ms * NSEC_PER_MSEC, default_ns, cap);
			unsigned long perf = sugov_effective_cpu_perf(0, boost, 0, cap);

			KUNIT_EXPECT_GT(test, boost, prev);
			KUNIT_EXPECT_LT(test, perf, cap);
			prev = boost;
		}

		/* One nanosecond before busy_boost_us stays strictly below max_cap. */
		prev = sugov_busy_boost_util(default_ns - 1, default_ns, cap);
		KUNIT_EXPECT_LT(test, sugov_effective_cpu_perf(0, prev, 0, cap), cap);

		/* At and past busy_boost_us, full max_cap is requested. */
		KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(default_ns, default_ns, cap), cap);
		KUNIT_EXPECT_EQ(test, sugov_busy_boost_util(default_ns * 4, default_ns, cap), cap);
	}
}

static void sugov_test_busy_boost_opp_progression(struct kunit *test)
{
	const s64 default_ns = (s64)SUGOV_BUSY_BOOST_US * NSEC_PER_USEC;
	unsigned long boost, perf, freq;

	/*
	 * Heterogeneous E-cluster example (816..2424 MHz, max_cap = 426):
	 * <= 3 ms stays unboosted; 7 ms enters ~50% (~1206 MHz); 8..40 ms
	 * desktop bursts dwell in the 50%..75% knee (~1223..1775 MHz, well
	 * below 2424 MHz); 56 ms sustained compute reaches full 2424 MHz.
	 */
	boost = sugov_busy_boost_util(3 * NSEC_PER_MSEC, default_ns, 426);
	KUNIT_EXPECT_EQ(test, boost, 0UL);

	boost = sugov_busy_boost_util(8 * NSEC_PER_MSEC, default_ns, 426);
	perf = sugov_effective_cpu_perf(0, boost, 0, 426);
	freq = map_util_freq(perf, 2424000, 426);
	KUNIT_EXPECT_GT(test, freq, 1100000UL);
	KUNIT_EXPECT_LT(test, freq, 1400000UL);

	boost = sugov_busy_boost_util(24 * NSEC_PER_MSEC, default_ns, 426);
	perf = sugov_effective_cpu_perf(0, boost, 0, 426);
	freq = map_util_freq(perf, 2424000, 426);
	KUNIT_EXPECT_GT(test, freq, 1350000UL);
	KUNIT_EXPECT_LT(test, freq, 1650000UL);

	boost = sugov_busy_boost_util(40 * NSEC_PER_MSEC, default_ns, 426);
	perf = sugov_effective_cpu_perf(0, boost, 0, 426);
	freq = map_util_freq(perf, 2424000, 426);
	KUNIT_EXPECT_GT(test, freq, 1650000UL);
	KUNIT_EXPECT_LT(test, freq, 1900000UL);

	boost = sugov_busy_boost_util(56 * NSEC_PER_MSEC, default_ns, 426);
	perf = sugov_effective_cpu_perf(0, boost, 0, 426);
	freq = map_util_freq(perf, 2424000, 426);
	KUNIT_EXPECT_EQ(test, freq, 2424000UL);

	/*
	 * Heterogeneous P-cluster example (744..4044 MHz, max_cap = 1024):
	 * <= 3 ms stays unboosted; 7 ms enters ~50% (~2018 MHz); 8..40 ms
	 * desktop bursts dwell in the 50%..75% knee (~2045..2969 MHz, staying
	 * clear of the steep >3 GHz voltage wall); 56 ms reaches 4044 MHz.
	 */
	boost = sugov_busy_boost_util(3 * NSEC_PER_MSEC, default_ns, 1024);
	KUNIT_EXPECT_EQ(test, boost, 0UL);

	boost = sugov_busy_boost_util(8 * NSEC_PER_MSEC, default_ns, 1024);
	perf = sugov_effective_cpu_perf(0, boost, 0, 1024);
	freq = map_util_freq(perf, 4044000, 1024);
	KUNIT_EXPECT_GT(test, freq, 1900000UL);
	KUNIT_EXPECT_LT(test, freq, 2200000UL);

	boost = sugov_busy_boost_util(16 * NSEC_PER_MSEC, default_ns, 1024);
	perf = sugov_effective_cpu_perf(0, boost, 0, 1024);
	freq = map_util_freq(perf, 4044000, 1024);
	KUNIT_EXPECT_GT(test, freq, 2100000UL);
	KUNIT_EXPECT_LT(test, freq, 2450000UL);

	boost = sugov_busy_boost_util(40 * NSEC_PER_MSEC, default_ns, 1024);
	perf = sugov_effective_cpu_perf(0, boost, 0, 1024);
	freq = map_util_freq(perf, 4044000, 1024);
	KUNIT_EXPECT_GT(test, freq, 2800000UL);
	KUNIT_EXPECT_LT(test, freq, 3100000UL);

	boost = sugov_busy_boost_util(48 * NSEC_PER_MSEC, default_ns, 1024);
	perf = sugov_effective_cpu_perf(0, boost, 0, 1024);
	freq = map_util_freq(perf, 4044000, 1024);
	KUNIT_EXPECT_GT(test, freq, 3300000UL);
	KUNIT_EXPECT_LT(test, freq, 3650000UL);

	boost = sugov_busy_boost_util(56 * NSEC_PER_MSEC, default_ns, 1024);
	perf = sugov_effective_cpu_perf(0, boost, 0, 1024);
	freq = map_util_freq(perf, 4044000, 1024);
	KUNIT_EXPECT_EQ(test, freq, 4044000UL);
}

static void sugov_test_busy_boost_uclamp_and_tunables(struct kunit *test)
{
	struct sugov_tunables tunables = { .busy_boost_us = 16000 };
	struct sugov_policy sg_policy = { .tunables = &tunables };
	unsigned long boost, perf;

	sugov_update_busy_boost(&sg_policy);
	KUNIT_EXPECT_EQ(test, sg_policy.busy_boost_ns, 16000000LL);

	/*
	 * Custom 16 ms ramp: onset at 1 ms (1/16), 50% at 2 ms (1/8),
	 * 75% at 12 ms (3/4), and full max_cap at 16 ms.
	 */
	KUNIT_EXPECT_EQ(test,
			sugov_busy_boost_util(999999, sg_policy.busy_boost_ns, 1024),
			0UL);
	boost = sugov_busy_boost_util(2000000, sg_policy.busy_boost_ns, 1024);
	KUNIT_EXPECT_EQ(test, map_util_perf(boost), 511UL);
	boost = sugov_busy_boost_util(12000000, sg_policy.busy_boost_ns, 1024);
	KUNIT_EXPECT_EQ(test, map_util_perf(boost), 767UL);
	boost = sugov_busy_boost_util(16000000, sg_policy.busy_boost_ns, 1024);
	KUNIT_EXPECT_EQ(test, boost, 1024UL);

	/* uclamp_max still caps peak boost through sugov_effective_cpu_perf(). */
	perf = sugov_effective_cpu_perf(0, boost, 0, 512);
	KUNIT_EXPECT_EQ(test, perf, 512UL);

	/* Minimum floor still dominates when below uclamp_min. */
	perf = sugov_effective_cpu_perf(0, 0, 300, 1024);
	KUNIT_EXPECT_EQ(test, perf, 300UL);
}

static struct kunit_case cpufreq_schedutil_test_cases[] = {
	KUNIT_CASE(sugov_test_busy_boost_disabled_and_bounds),
	KUNIT_CASE(sugov_test_busy_boost_short_burst_unboosted),
	KUNIT_CASE(sugov_test_busy_boost_progressive_ramp),
	KUNIT_CASE(sugov_test_busy_boost_opp_progression),
	KUNIT_CASE(sugov_test_busy_boost_uclamp_and_tunables),
	{}
};

static struct kunit_suite cpufreq_schedutil_test_suite = {
	.name = "cpufreq_schedutil_busy_boost",
	.test_cases = cpufreq_schedutil_test_cases,
};

kunit_test_suite(cpufreq_schedutil_test_suite);
