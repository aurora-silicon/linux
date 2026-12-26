// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/module.h>

#include "ave-perf.h"

#define PIXELS_1080P	(1920 * 1080)
#define PIXELS_4K	(3840 * 2160)

/* Feed @frames at @fps with @busy_pct in-flight time and @waiting queued; return high count. */
static unsigned int feed_busy_valid(struct ave_perf_rate *r, u64 *now,
				    u64 *busy, bool busy_valid,
				    unsigned int frames, unsigned int fps,
				    u32 pixels, unsigned int busy_pct,
				    unsigned int waiting)
{
	u64 step = NSEC_PER_SEC / fps;
	unsigned int high = 0;

	while (frames--) {
		high += ave_perf_rate_high(r, *now, *busy, busy_valid, pixels,
					   waiting);
		*now += step;
		*busy += step * busy_pct / 100;
	}
	return high;
}

static unsigned int feed_busy(struct ave_perf_rate *r, u64 *now, u64 *busy,
			      unsigned int frames, unsigned int fps, u32 pixels,
			      unsigned int busy_pct, unsigned int waiting)
{
	return feed_busy_valid(r, now, busy, true, frames, fps, pixels,
			       busy_pct, waiting);
}

static unsigned int feed(struct ave_perf_rate *r, u64 *now, unsigned int frames,
			 unsigned int fps, u32 pixels, unsigned int waiting)
{
	u64 busy = 0;

	return feed_busy(r, now, &busy, frames, fps, pixels, 0, waiting);
}

static void ave_perf_realtime_1080p30_stays_low(struct kunit *test)
{
	struct ave_perf_rate r = {};
	u64 now = 5ULL * NSEC_PER_SEC;
	u64 busy = 0;

	/* 36% in-flight time matches measured 1080p30 H.264 on M1 Pro. */
	KUNIT_EXPECT_EQ(test, feed_busy(&r, &now, &busy, 300, 30, PIXELS_1080P, 36, 0), 0U);
}

static void ave_perf_fast_streams_go_high(struct kunit *test)
{
	static const struct {
		unsigned int fps;
		u32 pixels;
	} streams[] = {
		{ 60, PIXELS_1080P },
		{ 30, PIXELS_4K },
		/* A 4K Main 10 transcode held back by the missing level */
		{ 11, PIXELS_4K },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(streams); i++) {
		struct ave_perf_rate r = {};
		u64 now = 5ULL * NSEC_PER_SEC;

		feed(&r, &now, streams[i].fps, streams[i].fps, streams[i].pixels, 0);
		KUNIT_EXPECT_EQ_MSG(test, feed(&r, &now, 100, streams[i].fps, streams[i].pixels, 0),
				    100U, "stream %u", i);
	}
}

/* A transcode of small frames never reaches the pixel rate. */
static void ave_perf_backlog_goes_high(struct kunit *test)
{
	struct ave_perf_rate r = {};
	u64 now = 5ULL * NSEC_PER_SEC;

	KUNIT_EXPECT_EQ(test, feed(&r, &now, 300, 200, 640 * 360, 1), 0U);
	KUNIT_EXPECT_EQ(test, feed(&r, &now, 300, 200, 640 * 360, 8), 300U);
	KUNIT_EXPECT_EQ(test, feed(&r, &now, 300, 200, 640 * 360, 0), 0U);
}

/* Synchronous VA-API clients submit one frame at a time (waiting == 0). */
static void ave_perf_sync_saturation_goes_high(struct kunit *test)
{
	struct ave_perf_rate r = {};
	u64 now = 5ULL * NSEC_PER_SEC;
	u64 busy = 0;

	/* Unpaced 360p at 250 fps (~58k px/ms < 80k) with 80% in-flight time. */
	KUNIT_EXPECT_GT(test, feed_busy(&r, &now, &busy, 100, 250, 640 * 360, 80, 0), 60U);
	/* Boosting drops a paced stream's in-flight time ~3x; 25% must hold without toggling. */
	KUNIT_EXPECT_EQ(test, feed_busy(&r, &now, &busy, 180, 30, PIXELS_1080P, 25, 0), 180U);
	/* Boosted 1080p30 H.264 (~15%) falls below the exit threshold and releases cleanly. */
	feed_busy(&r, &now, &busy, 30, 30, PIXELS_1080P, 15, 0);
	KUNIT_EXPECT_EQ(test, feed_busy(&r, &now, &busy, 60, 30, PIXELS_1080P, 15, 0), 0U);
}

/* B-frame sessions hold frames in flight at ~100% even at low frame rates. */
static void ave_perf_bframes_ignore_inflight(struct kunit *test)
{
	struct ave_perf_rate r = {};
	u64 now = 5ULL * NSEC_PER_SEC;
	u64 busy = 0;

	KUNIT_EXPECT_EQ(test, feed_busy_valid(&r, &now, &busy, false, 120, 30,
					      PIXELS_1080P, 100, 0), 0U);
	/* Leaving B-frames must not carry the accumulated busy counter over as a burst. */
	KUNIT_EXPECT_EQ(test, feed_busy_valid(&r, &now, &busy, true, 120, 30,
					      PIXELS_1080P, 35, 0), 0U);
}

static void ave_perf_two_sessions_add_up(struct kunit *test)
{
	struct ave_perf_rate r = {};
	u64 now = 5ULL * NSEC_PER_SEC;

	feed(&r, &now, 60, 60, PIXELS_1080P, 0);
	KUNIT_EXPECT_TRUE(test, ave_perf_rate_high(&r, now, 0, true, PIXELS_1080P, 0));
}

static void ave_perf_pause_and_slowdown_go_low(struct kunit *test)
{
	struct ave_perf_rate r = {};
	u64 now = 5ULL * NSEC_PER_SEC;

	KUNIT_ASSERT_GT(test, feed(&r, &now, 60, 30, PIXELS_4K, 0), 0U);
	now += 10ULL * NSEC_PER_SEC;
	KUNIT_EXPECT_FALSE(test, ave_perf_rate_high(&r, now, 0, true, PIXELS_4K, 0));

	KUNIT_ASSERT_GT(test, feed(&r, &now, 60, 30, PIXELS_4K, 0), 0U);
	feed(&r, &now, 60, 30, PIXELS_1080P, 0);
	KUNIT_EXPECT_EQ(test, feed(&r, &now, 60, 30, PIXELS_1080P, 0), 0U);
}

static void ave_perf_paired_mctf_goes_high(struct kunit *test)
{
	struct ave_perf_rate r = {};
	u64 now = 5ULL * NSEC_PER_SEC;

	/* Paired MCTF frames run two full-frame passes (~124k px/ms at 1080p30). */
	feed(&r, &now, 30, 30, 2 * PIXELS_1080P, 0);
	KUNIT_EXPECT_EQ(test, feed(&r, &now, 60, 30, 2 * PIXELS_1080P, 0), 60U);
}

static struct kunit_case ave_perf_cases[] = {
	KUNIT_CASE(ave_perf_realtime_1080p30_stays_low),
	KUNIT_CASE(ave_perf_fast_streams_go_high),
	KUNIT_CASE(ave_perf_backlog_goes_high),
	KUNIT_CASE(ave_perf_sync_saturation_goes_high),
	KUNIT_CASE(ave_perf_bframes_ignore_inflight),
	KUNIT_CASE(ave_perf_two_sessions_add_up),
	KUNIT_CASE(ave_perf_pause_and_slowdown_go_low),
	KUNIT_CASE(ave_perf_paired_mctf_goes_high),
	{}
};

static struct kunit_suite ave_perf_suite = {
	.name = "apple-ave-perf",
	.test_cases = ave_perf_cases,
};

kunit_test_suite(ave_perf_suite);

MODULE_DESCRIPTION("Apple AVE performance level tests");
MODULE_LICENSE("GPL");
