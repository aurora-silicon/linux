/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_PMP_COOLING_H
#define _LINUX_SOC_APPLE_PMP_COOLING_H

#include <linux/types.h>

/* J713 development backstop, shared by CPU QoS and the G16 firmware ceiling.
 * The thermal governor runs separately. Inputs are validated package mC and
 * monotonic ns. Sampling more often must never accelerate prediction/release.
 * None of these thresholds are claimed as Apple's hardware safety limits.
 */
/* Existing provisional J713 development policy. macOS reached
 * 115.25 C normally; that observation does not identify its emergency trip.
 * Begin ordinary regulation below the target and strengthen the independent
 * cooling envelope near it. Emergency shutdown is a separate, provisional
 * policy in pmp-emergency-policy.h; none of these values establishes it.
 */
#define APPLE_PMP_PASSIVE_MC 106000
#define APPLE_PMP_TARGET_MC 110000
#define APPLE_PMP_BACKSTOP_MC 108000
#define APPLE_PMP_FULL_COOLING_MC 115000
#define APPLE_PMP_RELEASE_MC 106000
/*
 * Lower operating thresholds for fanless boards (no apple,fan-maximum in DT):
 * passive cooling begins at 95 C, backstop ramps 98-105 C, and fast 5 ms
 * sampling starts at 85 C so heat does not accumulate unchecked into SMC
 * chassis thermal pressure. Emergency shutdown in pmp-emergency-policy.h is
 * unchanged.
 */
#define APPLE_PMP_FANLESS_PASSIVE_MC 95000
#define APPLE_PMP_FANLESS_TARGET_MC 100000
#define APPLE_PMP_FANLESS_BACKSTOP_MC 98000
#define APPLE_PMP_FANLESS_FULL_COOLING_MC 105000
#define APPLE_PMP_FANLESS_RELEASE_MC 95000
#define APPLE_PMP_FANLESS_FAST_POLL_MC 85000
/*
 * The firmware publishes a die sensor only while its cluster has power, so an idle
 * machine can have none valid for a moment (0.46 s the longest measured). Go on from the
 * last reading for this long, if it was this cool. Longer or hotter is a failed sensor,
 * except for a single transient PMP SRAM refresh glitch below passive throttling.
 */
#define APPLE_PMP_GATED_HOLD_NS 2000000000ULL
#define APPLE_PMP_GATED_HOLD_MC 100000
#define APPLE_PMP_TRANSIENT_HOLD_NS 100000000ULL
/* Below this hotspot, with no fault, recovery or cooling in force, nothing
 * acts until prediction starts at 105 C, so the slow cadence is enough.
 */
#define APPLE_PMP_FAST_POLL_MC 95000

static inline bool apple_pmp_hold_nodata(unsigned long long valid_ns,
					 long valid_mc,
					 unsigned long long now, bool idle)
{
	if (!valid_ns || now < valid_ns)
		return false;
	if (valid_mc < APPLE_PMP_GATED_HOLD_MC &&
	    (idle || now - valid_ns < APPLE_PMP_GATED_HOLD_NS))
		return true;
	return valid_mc < APPLE_PMP_PASSIVE_MC &&
	       now - valid_ns <= APPLE_PMP_TRANSIENT_HOLD_NS;
}

struct apple_pmp_cooling_limits {
	long backstop_mc;
	long full_cooling_mc;
	long release_mc;
	long fast_poll_mc;
};

static inline const struct apple_pmp_cooling_limits *
apple_pmp_cooling_limits_for(bool fanless)
{
	static const struct apple_pmp_cooling_limits limits_default = {
		.backstop_mc = APPLE_PMP_BACKSTOP_MC,
		.full_cooling_mc = APPLE_PMP_FULL_COOLING_MC,
		.release_mc = APPLE_PMP_RELEASE_MC,
		.fast_poll_mc = APPLE_PMP_FAST_POLL_MC,
	};
	static const struct apple_pmp_cooling_limits limits_fanless = {
		.backstop_mc = APPLE_PMP_FANLESS_BACKSTOP_MC,
		.full_cooling_mc = APPLE_PMP_FANLESS_FULL_COOLING_MC,
		.release_mc = APPLE_PMP_FANLESS_RELEASE_MC,
		.fast_poll_mc = APPLE_PMP_FANLESS_FAST_POLL_MC,
	};

	return fanless ? &limits_fanless : &limits_default;
}

struct apple_pmp_cooling {
	struct apple_pmp_cooling_limits limits;
	unsigned long long last_ns, good_ns, anchor_ns, release_ns;
	unsigned long long dt_ns;
	long anchor_mc, previous_mc, projected_mc;
	unsigned int good_reads, prediction, level;
	bool hard, anchor_valid;
	int reason; /* 0 startup, 1 sensor, 2 measured heat, 3 prediction, 4 governor, 5 recovery */
};

static inline const struct apple_pmp_cooling_limits *
apple_pmp_cooling_get_limits(const struct apple_pmp_cooling *s)
{
	return s->limits.full_cooling_mc > s->limits.backstop_mc ?
		&s->limits : apple_pmp_cooling_limits_for(false);
}

static inline void apple_pmp_cooling_init_limits(struct apple_pmp_cooling *s,
						 const struct apple_pmp_cooling_limits *limits)
{
	*s = (struct apple_pmp_cooling) {
		.limits = limits ? *limits : *apple_pmp_cooling_limits_for(false),
		.level = 8,
		.hard = true,
	};
}

static inline void apple_pmp_cooling_init(struct apple_pmp_cooling *s)
{
	apple_pmp_cooling_init_limits(s, apple_pmp_cooling_limits_for(false));
}

static inline unsigned int apple_pmp_cooling_level(const struct apple_pmp_cooling *s)
{
	return s->level;
}

/* Whether another valid idle observation can relax the startup backstop. */
static inline bool apple_pmp_cooling_startup_pending(const struct apple_pmp_cooling *s,
						    long mc, int error, unsigned int governor)
{
	const struct apple_pmp_cooling_limits *l = apple_pmp_cooling_get_limits(s);

	return !error && mc < l->release_mc && (s->hard || s->level > governor);
}

/* Sample at the fast cadence whenever a decision could depend on it. */
static inline bool apple_pmp_cooling_fast(const struct apple_pmp_cooling *s,
					  long mc, int error)
{
	const struct apple_pmp_cooling_limits *l = apple_pmp_cooling_get_limits(s);

	return error || s->hard || s->level || mc >= l->fast_poll_mc;
}

/* Retain a governor restriction in the release envelope. Otherwise a trip
 * crossing could drop the governor from maximum cooling to zero in one tick,
 * bypassing the backstop's gradual recovery entirely.
 */
static inline void apple_pmp_cooling_observe(struct apple_pmp_cooling *s,
		unsigned long long now, unsigned int level)
{
	if (level > 8)
		level = 8;
	if (level > s->level) {
		s->level = level;
		s->release_ns = now;
		s->reason = 4;
	}
}

/* A measured rise uses intermediate states across [backstop, full_cooling].
 * For the default 108-115 C envelope: 108 C -> 1, 112 C -> 5, 115 C -> 8.
 * For the fanless 98-105 C envelope: 98 C -> 1, 102 C -> 5, 105 C -> 8.
 * This remains effective even before the thermal governor has run.
 */
static inline unsigned int
apple_pmp_heat_level_for(long mc, const struct apple_pmp_cooling_limits *l)
{
	long span = l->full_cooling_mc - l->backstop_mc;

	if (mc < l->backstop_mc)
		return 0;
	if (mc >= l->full_cooling_mc || span <= 0)
		return 8;
	return (unsigned int)((mc - l->backstop_mc) * 7 / span) + 1;
}

static inline unsigned int apple_pmp_heat_level(long mc)
{
	return apple_pmp_heat_level_for(mc, apple_pmp_cooling_limits_for(false));
}

static inline void apple_pmp_cooling_sample(struct apple_pmp_cooling *s,
		unsigned long long now, long mc, int error)
{
	const struct apple_pmp_cooling_limits *l = apple_pmp_cooling_get_limits(s);
	unsigned long long dt = now - s->anchor_ns;
	unsigned int target;
	bool trend_due = false;

	s->last_ns = now;
	if (error || mc >= l->full_cooling_mc) {
		s->level = 8;
		s->hard = true;
		s->reason = error ? 1 : 2;
		s->good_reads = 0;
		s->good_ns = now;
		s->release_ns = now;
		s->anchor_valid = false;
		s->prediction = 0;
		s->dt_ns = 0;
		s->projected_mc = error ? 0 : mc;
		return;
	}

	if (s->hard) {
		/* Startup/fault recovery needs 200 ms of cool, valid observations.
		 * Repeated sysfs or submission reads cannot count faster than time.
		 */
		if (mc < l->backstop_mc) {
			if (now - s->good_ns >= 20000000ULL) {
				s->good_ns = now;
				if (s->good_reads < 10)
					s->good_reads++;
			}
			if (s->good_reads == 10)
				s->hard = false;
		} else {
			s->good_reads = 0;
			s->good_ns = now;
		}
		/* Exit protection gradually, not minimum -> maximum in one call. */
		s->release_ns = now;
		if (s->hard)
			return;
	}

	if (!s->anchor_valid || dt >= 250000000ULL) {
		/* No slope across idle gaps, faults or power-gated observations. */
		s->anchor_valid = true;
		s->anchor_ns = now;
		s->anchor_mc = mc;
		s->previous_mc = mc;
		s->dt_ns = 0;
		s->projected_mc = mc;
		s->prediction = 0;
	} else if (dt >= 50000000ULL) {
		long rise = 0;

		s->previous_mc = s->anchor_mc;
		s->dt_ns = dt;
		if (mc > s->anchor_mc)
			rise = (mc - s->anchor_mc) * 100000000LL / dt;
		/* A short excursion is not a measured 170 C die. Forecasts only
		 * request a gradual step, with at most 2 C of anticipatory headroom.
		 */
		if (rise > 2000)
			rise = 2000;
		s->projected_mc = mc + rise;
		s->prediction = mc >= l->backstop_mc - 3000 ?
			apple_pmp_heat_level_for(s->projected_mc, l) : 0;
		s->anchor_ns = now;
		s->anchor_mc = mc;
		trend_due = true;
	}

	target = apple_pmp_heat_level_for(mc, l);
	if (target > s->level) {
		s->level = target;
		s->reason = 2;
		s->release_ns = now;
	} else if (trend_due && s->prediction > s->level) {
		s->level++;
		s->reason = 3;
		s->release_ns = now;
	} else if (mc < l->release_mc && s->prediction == 0 &&
		   now - s->release_ns >= 200000000ULL) {
		if (s->level)
			s->level--;
		s->release_ns = now;
		s->reason = s->level ? 5 : 4;
	} else if (mc >= l->release_mc) {
		/* Require a continuous cool interval before releasing a step. */
		s->release_ns = now;
	}
}
#endif
