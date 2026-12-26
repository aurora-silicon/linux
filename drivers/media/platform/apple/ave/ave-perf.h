/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _APPLE_AVE_PERF_H_
#define _APPLE_AVE_PERF_H_

#include <linux/math64.h>
#include <linux/time64.h>
#include <linux/types.h>

#define AVE_PERF_WINDOW_MS	500
#define AVE_PERF_BURST_MS	100
/*
 * Above 1080p30 (62,208 px/ms) and below the unboosted M1 Max throughput
 * (~92,000 px/ms for 4K Main 10), so high-rate streams keep the floor on
 * even once boosting lowers hardware utilization.
 */
#define AVE_PERF_PX_PER_MS	80000
/*
 * In-flight time thresholds (% of elapsed wall time) for synchronous clients
 * such as VA-API that submit one frame at a time (waiting == 0) and for
 * small-frame or slower-codec encodes below AVE_PERF_PX_PER_MS. Boosting
 * shortens each frame 2-3x and lowers in-flight time accordingly, so the exit
 * threshold must stay below ENTER divided by that gain to avoid toggling.
 */
#define AVE_PERF_BUSY_ENTER_PCT	65
#define AVE_PERF_BUSY_EXIT_PCT	20
/* Fallback for queued async clients that build a backlog before a window elapses. */
#define AVE_PERF_WAITING	2

struct ave_perf_rate {
	u64 start_ns;
	u64 start_busy_ns;
	u64 pixels;
	bool high;
};

static inline bool ave_perf_busy_pct(u64 busy_ns, u64 elapsed_ns,
				     unsigned int pct)
{
	return busy_ns * 100 >= elapsed_ns * pct;
}

/*
 * Account @pixels of work with cumulative in-flight @busy_ns (ignored when
 * @busy_valid is false, e.g. with B-frames) and @waiting frames queued behind
 * it, and report whether the performance floor is needed. Caller serialises
 * access.
 */
static inline bool ave_perf_rate_high(struct ave_perf_rate *r, u64 now_ns,
				      u64 busy_ns, bool busy_valid, u32 pixels,
				      unsigned int waiting)
{
	u64 elapsed_ns = r->start_ns && now_ns > r->start_ns ?
			 now_ns - r->start_ns : 0;
	u64 elapsed_ms = div_u64(elapsed_ns, NSEC_PER_MSEC);
	u64 busy_delta;

	if (!busy_valid)
		r->start_busy_ns = busy_ns;
	busy_delta = busy_ns > r->start_busy_ns ?
		     busy_ns - r->start_busy_ns : 0;

	if (!r->start_ns || elapsed_ms >= AVE_PERF_WINDOW_MS) {
		if (!r->start_ns || elapsed_ms >= 2 * AVE_PERF_WINDOW_MS) {
			r->high = false;
		} else {
			unsigned int busy_pct = r->high ? AVE_PERF_BUSY_EXIT_PCT :
							  AVE_PERF_BUSY_ENTER_PCT;

			r->high = r->pixels >= elapsed_ms * AVE_PERF_PX_PER_MS ||
				  ave_perf_busy_pct(busy_delta, elapsed_ns, busy_pct);
		}
		r->start_ns = now_ns;
		r->start_busy_ns = busy_ns;
		r->pixels = 0;
	} else if (!r->high && elapsed_ms >= AVE_PERF_BURST_MS &&
		   ave_perf_busy_pct(busy_delta, elapsed_ns, AVE_PERF_BUSY_ENTER_PCT)) {
		r->high = true;
	}

	r->pixels += pixels;
	return r->high || waiting >= AVE_PERF_WAITING ||
	       r->pixels >= AVE_PERF_WINDOW_MS * AVE_PERF_PX_PER_MS;
}

#endif
