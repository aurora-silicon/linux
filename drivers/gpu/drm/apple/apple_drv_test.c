// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for Apple display controller dumb-buffer sizing.
 */

#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/math.h>
#include <linux/mm.h>

#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_mode.h>
#include <drm/drm_vblank.h>

#include "dcp.h"

/* Matches DART_PAGE_SIZE in apple_drv.c. */
#define APPLE_DART_PAGE_SIZE 16384

static void apple_drm_test_dumb_size_normal(struct kunit *test)
{
	struct drm_device drm = {};
	struct drm_mode_create_dumb args = {
		.width = 2560,
		.height = 1600,
		.bpp = 32,
	};

	KUNIT_ASSERT_EQ(test, apple_drm_size_dumb(&drm, &args), 0);
	KUNIT_EXPECT_EQ(test, args.pitch, 10240U);
	KUNIT_EXPECT_EQ(test, args.size, 16384000ULL);

	args = (struct drm_mode_create_dumb) {
		.width = 1,
		.height = 1,
		.bpp = 32,
	};
	KUNIT_ASSERT_EQ(test, apple_drm_size_dumb(&drm, &args), 0);
	KUNIT_EXPECT_EQ(test, args.pitch, 64U);
	KUNIT_EXPECT_EQ(test, args.size, (u64)PAGE_ALIGN(APPLE_DART_PAGE_SIZE));
}

static void apple_drm_test_dumb_size_overflow(struct kunit *test)
{
	static const struct {
		u32 width;
		u32 height;
		u32 bpp;
	} bad[] = {
		/* 64-byte pitch alignment makes height * pitch overflow u32. */
		{ 1, 0x04000001, 32 },
		{ 65535, 16384, 32 },
		/* DART_PAGE_SIZE rounding wraps u32 size to zero. */
		{ 1, 0x03ffff01, 32 },
		/* Raw pitch exceeds u32. */
		{ 0x40000001, 1, 32 },
		/* 8-bpp width * height overflows u32. */
		{ 0x20000001, 8, 8 },
	};
	struct drm_device drm = {};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		struct drm_mode_create_dumb args = {
			.width = bad[i].width,
			.height = bad[i].height,
			.bpp = bad[i].bpp,
		};

		KUNIT_EXPECT_EQ(test, apple_drm_size_dumb(&drm, &args),
				-EINVAL);
	}
}

static void apple_drm_test_dumb_size_no_bit_wrap(struct kunit *test)
{
	struct drm_device drm = {};
	struct drm_mode_create_dumb args = {
		/* width * bpp overflows u32 in bits, but pitch fits in bytes. */
		.width = 0x20000001,
		.height = 1,
		.bpp = 8,
	};
	u64 want_size = round_up(0x20000040ULL,
				 PAGE_ALIGN(APPLE_DART_PAGE_SIZE));

	KUNIT_ASSERT_EQ(test, apple_drm_size_dumb(&drm, &args), 0);
	KUNIT_EXPECT_EQ(test, args.pitch, 0x20000040U);
	KUNIT_EXPECT_EQ(test, args.size, want_size);
}

static void apple_drm_test_vblank_phase_time(struct kunit *test)
{
	const u64 p120 = 8333333ULL;
	ktime_t anchor = ns_to_ktime(1000000000ULL);
	ktime_t now;

	/* Without an anchor or frame duration, fall back to now. */
	now = ns_to_ktime(1005000000ULL);
	KUNIT_EXPECT_EQ(test, ktime_to_ns(apple_crtc_vblank_phase_time(0, p120, now)),
			ktime_to_ns(now));
	KUNIT_EXPECT_EQ(test, ktime_to_ns(apple_crtc_vblank_phase_time(anchor, 0, now)),
			ktime_to_ns(now));

	/* Exact anchor and mid-frame keep the current period boundary. */
	KUNIT_EXPECT_EQ(test, ktime_to_ns(apple_crtc_vblank_phase_time(anchor, p120, anchor)),
			ktime_to_ns(anchor));
	KUNIT_EXPECT_EQ(test,
			ktime_to_ns(apple_crtc_vblank_phase_time(anchor, p120,
								 ktime_add_ns(anchor, 4000000ULL))),
			ktime_to_ns(anchor));

	/* Multi-frame idle extrapolates cleanly on the anchor's phase grid. */
	now = ktime_add_ns(anchor, 120ULL * p120 + 2500000ULL);
	KUNIT_EXPECT_EQ(test, ktime_to_ns(apple_crtc_vblank_phase_time(anchor, p120, now)),
			ktime_to_ns(ktime_add_ns(anchor, 120ULL * p120)));

	/* Negative elapsed (anchor ahead of now) safely returns now. */
	now = ktime_sub_ns(anchor, 500000ULL);
	KUNIT_EXPECT_EQ(test, ktime_to_ns(apple_crtc_vblank_phase_time(anchor, p120, now)),
			ktime_to_ns(now));
}

static void apple_drm_test_vblank_inactive_crtc(struct kunit *test)
{
	struct drm_device *drm;
	struct drm_vblank_crtc *vblank;
	struct apple_crtc *apple_crtc;

	drm = kunit_kzalloc(test, sizeof(*drm), GFP_KERNEL);
	vblank = kunit_kzalloc(test, sizeof(*vblank), GFP_KERNEL);
	apple_crtc = kunit_kzalloc(test, sizeof(*apple_crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drm);
	KUNIT_ASSERT_NOT_NULL(test, vblank);
	KUNIT_ASSERT_NOT_NULL(test, apple_crtc);

	spin_lock_init(&drm->vbl_lock);
	INIT_LIST_HEAD(&drm->vblank_event_list);
	INIT_LIST_HEAD(&vblank->pending_work);
	drm->vblank = vblank;
	drm->num_crtcs = 1;
	apple_crtc->base.dev = drm;
	apple_crtc->base.index = 0;

	/* Resetting an inactive CRTC marks vblank off until atomic_enable. */
	apple_crtc_reset(&apple_crtc->base);
	KUNIT_EXPECT_EQ(test, vblank->inmodeset, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&vblank->refcount), 1);
	if (apple_crtc->base.state) {
		__drm_atomic_helper_crtc_destroy_state(apple_crtc->base.state);
		kfree(apple_crtc->base.state);
		apple_crtc->base.state = NULL;
	}

	/* Enabling vblank without framedur_ns or crtc_clock fails silently. */
	KUNIT_EXPECT_EQ(test, apple_crtc_enable_vblank(&apple_crtc->base), -EINVAL);
}

static struct kunit_case apple_drm_dumb_create_cases[] = {
	KUNIT_CASE(apple_drm_test_dumb_size_normal),
	KUNIT_CASE(apple_drm_test_dumb_size_overflow),
	KUNIT_CASE(apple_drm_test_dumb_size_no_bit_wrap),
	KUNIT_CASE(apple_drm_test_vblank_phase_time),
	KUNIT_CASE(apple_drm_test_vblank_inactive_crtc),
	{}
};

static struct kunit_suite apple_drm_dumb_create_suite = {
	.name = "apple-drm-dumb-create",
	.test_cases = apple_drm_dumb_create_cases,
};

kunit_test_suite(apple_drm_dumb_create_suite);
