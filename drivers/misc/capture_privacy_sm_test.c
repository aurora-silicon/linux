// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Capture privacy state machine and policy. Builds as a KUnit suite and as a
 * plain program:
 *   gcc -DCAPTURE_PRIVACY_USERSPACE -o cp-sm-test capture_privacy_sm_test.c && ./cp-sm-test
 */
#ifdef CAPTURE_PRIVACY_USERSPACE
#include <stdio.h>
#include <string.h>
struct kunit { int fail; };
struct kunit_case { void (*run)(struct kunit *test); const char *name; };
struct kunit_suite { const char *name; struct kunit_case *test_cases; };
#define KUNIT_CASE(f) { f, #f }
#define KUNIT_EXPECT_EQ(t, a, b) do {					\
	if ((long long)(a) != (long long)(b)) {				\
		printf("FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b); \
		(t)->fail = 1;						\
	}								\
} while (0)
#define KUNIT_ASSERT_EQ(t, a, b) KUNIT_EXPECT_EQ(t, a, b)
#define KUNIT_EXPECT_TRUE(t, a) KUNIT_EXPECT_EQ(t, !!(a), 1)
#define KUNIT_EXPECT_FALSE(t, a) KUNIT_EXPECT_EQ(t, !!(a), 0)
#else
#include <kunit/test.h>
#include <linux/module.h>
#include <linux/string.h>
#endif

#include "capture_privacy_sm.h"
#include "capture_privacy_theme.h"

#define CAM 1u
#define MIC 2u
#define RAW 4u

/* Strict mode refuses while the display driver that will show it is not bound. */
static void cp_strict_no_provider_refuses(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, false, false, false, 0, CAM), -ENODEV);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_LOCKED, false, false, false, 0, MIC), -ENODEV);
}

/*
 * No provider by design (nomodeset, a disabled display): not applicable in
 * every mode, admitted uncovered. So is a kind its display driver can draw
 * no indicator for. A provider that can confirm is never by design.
 */
static void cp_no_provider_by_design_admits(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, false, false, true, 0, CAM), 1);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_LOCKED, false, false, true, 0, RAW), 1);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, false, false, true, CAM, CAM), -EBUSY);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, true, false, true, 0, MIC), 1);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_LOCKED, true, false, true, 0, RAW), 1);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, true, true, true, 0, CAM), 0);
}

/* A display that cannot report its presents cannot confirm: strict refuses. */
static void cp_strict_unconfirmable_provider_refuses(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, true, false, false, 0, CAM),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_LOCKED, true, false, false, 0, RAW),
			-EOPNOTSUPP);
}

static void cp_strict_with_provider_goes_on(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, true, true, false, 0, CAM), 0);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, true, true, false, CAM, MIC), 0);
}

/* Mode off admits without asking anyone, display or not. */
static void cp_off_admits_uncovered(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_OFF, false, false, false, 0, CAM), 1);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_OFF, true, true, false, 0, CAM), 1);
}

static void cp_same_kind_twice_busy(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_STRICT, true, true, false, CAM, CAM), -EBUSY);
	KUNIT_EXPECT_EQ(test, cp_admission_check(CP_MODE_OFF, true, true, false, CAM, CAM), -EBUSY);
}

/* Admitted only by the present that carried the request, never before. */
static void cp_admit_only_after_present(struct kunit *test)
{
	struct cp_sm sm = {};
	u64 gen = cp_sm_begin(&sm, CAM);

	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_PENDING);
	KUNIT_EXPECT_EQ(test, sm.shown, CAM);
	KUNIT_EXPECT_FALSE(test, cp_sm_confirmed(&sm));
	KUNIT_EXPECT_TRUE(test, cp_sm_presented(&sm, gen));
	KUNIT_EXPECT_TRUE(test, cp_sm_finish(&sm, true, CP_COVER_KERNEL));
	KUNIT_EXPECT_EQ(test, sm.active, CAM);
	KUNIT_EXPECT_EQ(test, sm.uncovered, 0);
}

/* The admission is a single present: no intermediate step is needed or accepted. */
static void cp_admit_single_present(struct kunit *test)
{
	struct cp_sm sm = {};
	u64 gen = cp_sm_begin(&sm, MIC);

	KUNIT_EXPECT_TRUE(test, cp_sm_presented(&sm, gen));
	/* A second present of the same generation changes nothing. */
	KUNIT_EXPECT_FALSE(test, cp_sm_presented(&sm, gen));
	KUNIT_EXPECT_TRUE(test, cp_sm_finish(&sm, true, CP_COVER_KERNEL));
}

/* A stale present (older generation) cannot confirm a newer request. */
static void cp_stale_present_ignored(struct kunit *test)
{
	struct cp_sm sm = {};
	u64 old = cp_sm_begin(&sm, CAM);

	cp_sm_finish(&sm, false, CP_COVER_KERNEL);
	cp_sm_request(&sm);
	cp_sm_begin(&sm, CAM);
	KUNIT_EXPECT_FALSE(test, cp_sm_presented(&sm, old));
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_PENDING);
	KUNIT_EXPECT_FALSE(test, cp_sm_finish(&sm, true, CP_COVER_KERNEL));
	KUNIT_EXPECT_EQ(test, sm.active, 0);
}

/* Timeout: the kind is dropped and nothing else changes. */
static void cp_refusal_keeps_running(struct kunit *test)
{
	struct cp_sm sm = {};
	u64 gen = cp_sm_begin(&sm, CAM);

	cp_sm_presented(&sm, gen);
	cp_sm_finish(&sm, true, CP_COVER_KERNEL);
	cp_sm_begin(&sm, MIC);
	KUNIT_EXPECT_EQ(test, sm.shown, CAM | MIC);
	KUNIT_EXPECT_FALSE(test, cp_sm_finish(&sm, false, CP_COVER_KERNEL));
	KUNIT_EXPECT_EQ(test, sm.active, CAM);
	KUNIT_EXPECT_EQ(test, sm.pending, 0);
	cp_sm_request(&sm);
	KUNIT_EXPECT_EQ(test, sm.shown, CAM);
}

/* A release during an admission makes a new request that still carries the pending kind. */
static void cp_release_during_admission(struct kunit *test)
{
	struct cp_sm sm = {};
	u64 gen = cp_sm_begin(&sm, CAM);

	cp_sm_presented(&sm, gen);
	cp_sm_finish(&sm, true, CP_COVER_KERNEL);
	gen = cp_sm_begin(&sm, MIC);
	KUNIT_EXPECT_TRUE(test, cp_sm_release(&sm, CAM));
	gen = cp_sm_request(&sm);
	KUNIT_EXPECT_EQ(test, sm.shown, MIC);
	KUNIT_EXPECT_TRUE(test, cp_sm_presented(&sm, gen));
	KUNIT_EXPECT_TRUE(test, cp_sm_finish(&sm, true, CP_COVER_KERNEL));
	KUNIT_EXPECT_EQ(test, sm.active, MIC);
}

/* The confirmed mix must carry every running kind plus the new one. */
static void cp_mix_must_match(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM, .state = CP_SM_LIT, .shown = CAM };
	u64 gen = cp_sm_begin(&sm, RAW);

	sm.shown = RAW;	/* a provider bug: shown without the camera */
	cp_sm_presented(&sm, gen);
	KUNIT_EXPECT_FALSE(test, cp_sm_finish(&sm, true, CP_COVER_KERNEL));
	KUNIT_EXPECT_EQ(test, sm.active, CAM);
}

static void cp_release_unknown_kind(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM };

	KUNIT_EXPECT_FALSE(test, cp_sm_release(&sm, MIC));
	KUNIT_EXPECT_EQ(test, sm.active, CAM);
}

/* Blank with the keep policy: captures keep running and the panel is LOST. */
static void cp_lost_keep_policy(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM | MIC, .state = CP_SM_LIT, .shown = CAM | MIC };

	KUNIT_EXPECT_EQ(test, cp_sm_lost(&sm, false), 0);
	KUNIT_EXPECT_EQ(test, sm.active, CAM | MIC);
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_LOST);
}

/* Blank with the revoke policy: every running capture is revoked. */
static void cp_lost_revoke_policy(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM | MIC, .state = CP_SM_LIT, .shown = CAM | MIC };

	KUNIT_EXPECT_EQ(test, cp_sm_lost(&sm, true), CAM | MIC);
	KUNIT_EXPECT_EQ(test, sm.active, 0);
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_OFF);
}

/* A present issued before the blank cannot confirm after it. */
static void cp_lost_ignores_presents(struct kunit *test)
{
	struct cp_sm sm = {};
	u64 gen = cp_sm_begin(&sm, CAM);

	cp_sm_lost(&sm, false);
	KUNIT_EXPECT_FALSE(test, cp_sm_presented(&sm, gen));
	KUNIT_EXPECT_FALSE(test, cp_sm_finish(&sm, true, CP_COVER_KERNEL));
}

/* Every relight re-arms: a running capture needs a new confirmation. */
static void cp_relight_rearms(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM, .state = CP_SM_LIT, .shown = CAM, .gen = 5 };
	u64 gen;

	cp_sm_lost(&sm, false);
	KUNIT_EXPECT_TRUE(test, cp_sm_ready(&sm));
	gen = cp_sm_request(&sm);
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_PENDING);
	KUNIT_EXPECT_FALSE(test, cp_sm_presented(&sm, 5));
	KUNIT_EXPECT_TRUE(test, cp_sm_presented(&sm, gen));
	KUNIT_EXPECT_TRUE(test, cp_sm_confirmed(&sm));
}

/* A relight with nothing running is nothing to do. */
static void cp_relight_idle(struct kunit *test)
{
	struct cp_sm sm = {};

	KUNIT_EXPECT_FALSE(test, cp_sm_ready(&sm));
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_OFF);
}

/* A rebind (provider back) is a relight too, even without a prior blank. */
static void cp_rebind_rearms_lit(struct kunit *test)
{
	struct cp_sm sm = { .active = MIC, .state = CP_SM_LIT, .shown = MIC };

	KUNIT_EXPECT_TRUE(test, cp_sm_ready(&sm));
}

/* A re-arm that is not confirmed in strict mode revokes the running captures. */
static void cp_rearm_failure_revokes(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM | RAW };

	cp_sm_ready(&sm);
	cp_sm_request(&sm);
	KUNIT_EXPECT_EQ(test, cp_sm_rearm_failed(&sm, CP_MODE_STRICT), CAM | RAW);
	KUNIT_EXPECT_EQ(test, sm.active, 0);
}

static void cp_rearm_confirmed_keeps(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM };
	u64 gen;

	cp_sm_ready(&sm);
	gen = cp_sm_request(&sm);
	cp_sm_presented(&sm, gen);
	KUNIT_EXPECT_EQ(test, cp_sm_rearm_failed(&sm, CP_MODE_STRICT), 0);
	KUNIT_EXPECT_EQ(test, sm.active, CAM);
}

/* Panel off at admission: mode 1 admits only with another display lit, mode 2 never. */
static void cp_panel_off_policy(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, cp_panel_off_admits(CP_MODE_STRICT, true));
	KUNIT_EXPECT_FALSE(test, cp_panel_off_admits(CP_MODE_STRICT, false));
	KUNIT_EXPECT_FALSE(test, cp_panel_off_admits(CP_MODE_LOCKED, true));
}

/* Desktop-covered captures become the kernel's when the panel lights. */
static void cp_desktop_cover_to_kernel(struct kunit *test)
{
	struct cp_sm sm = {};

	sm.pending = CAM;
	KUNIT_EXPECT_TRUE(test, cp_sm_finish(&sm, true, CP_COVER_DESKTOP));
	KUNIT_EXPECT_EQ(test, sm.uncovered, CAM);
	KUNIT_EXPECT_TRUE(test, cp_sm_ready(&sm));
	KUNIT_EXPECT_EQ(test, sm.uncovered, 0);
}

/* The runtime knob: up only, 2 locks, bad values refused. */
static void cp_mode_raise_only(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_OFF, 1), 0);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_OFF, 2), 0);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_STRICT, 2), 0);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_STRICT, 1), 0);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_STRICT, 0), -EPERM);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_LOCKED, 1), -EPERM);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_LOCKED, 0), -EPERM);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_LOCKED, 2), -EPERM);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_OFF, 3), -EINVAL);
	KUNIT_EXPECT_EQ(test, cp_mode_change(CP_MODE_OFF, -1), -EINVAL);
}

/* panel_off: continue -> revoke only, nothing once locked; the style has no lock. */
static void cp_panel_off_raise_only(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, cp_panel_off_change(CP_MODE_STRICT, CP_PANEL_OFF_CONTINUE,
						  CP_PANEL_OFF_REVOKE), 0);
	KUNIT_EXPECT_EQ(test, cp_panel_off_change(CP_MODE_OFF, CP_PANEL_OFF_REVOKE,
						  CP_PANEL_OFF_CONTINUE), -EPERM);
	KUNIT_EXPECT_EQ(test, cp_panel_off_change(CP_MODE_STRICT, CP_PANEL_OFF_REVOKE,
						  CP_PANEL_OFF_REVOKE), 0);
	KUNIT_EXPECT_EQ(test, cp_panel_off_change(CP_MODE_LOCKED, CP_PANEL_OFF_CONTINUE,
						  CP_PANEL_OFF_REVOKE), -EPERM);
	KUNIT_EXPECT_EQ(test, cp_panel_off_change(CP_MODE_LOCKED, CP_PANEL_OFF_REVOKE,
						  CP_PANEL_OFF_REVOKE), -EPERM);
	KUNIT_EXPECT_EQ(test, cp_panel_off_change(CP_MODE_STRICT, CP_PANEL_OFF_CONTINUE, 2),
			-EINVAL);
}

/* camera: a camera with its own light is gated only once opted in; auto -> on only. */
static void cp_camera_light_opt_in(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, cp_camera_gated(CP_CAMERA_AUTO, false));
	KUNIT_EXPECT_FALSE(test, cp_camera_gated(CP_CAMERA_AUTO, true));
	KUNIT_EXPECT_TRUE(test, cp_camera_gated(CP_CAMERA_ON, false));
	KUNIT_EXPECT_TRUE(test, cp_camera_gated(CP_CAMERA_ON, true));

	KUNIT_EXPECT_EQ(test, cp_camera_change(CP_MODE_STRICT, CP_CAMERA_AUTO, CP_CAMERA_ON), 0);
	KUNIT_EXPECT_EQ(test, cp_camera_change(CP_MODE_OFF, CP_CAMERA_AUTO, CP_CAMERA_ON), 0);
	KUNIT_EXPECT_EQ(test, cp_camera_change(CP_MODE_STRICT, CP_CAMERA_ON, CP_CAMERA_AUTO),
			-EPERM);
	KUNIT_EXPECT_EQ(test, cp_camera_change(CP_MODE_STRICT, CP_CAMERA_ON, CP_CAMERA_ON), 0);
	KUNIT_EXPECT_EQ(test, cp_camera_change(CP_MODE_LOCKED, CP_CAMERA_AUTO, CP_CAMERA_ON),
			-EPERM);
	KUNIT_EXPECT_EQ(test, cp_camera_change(CP_MODE_STRICT, CP_CAMERA_AUTO, 2), -EINVAL);
}

/* Raised to revoke while dark: what ran on across the blank stops, the rest stays. */
static void cp_panel_off_raised_revokes_continued(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM, .state = CP_SM_LIT, .shown = CAM };

	KUNIT_EXPECT_EQ(test, cp_sm_lost(&sm, false), 0);
	KUNIT_EXPECT_EQ(test, sm.continued, CAM);
	/* A mic admitted with the panel off (another display lit, desktop covers it). */
	sm.active |= MIC;
	sm.uncovered |= CAM | MIC;
	KUNIT_EXPECT_EQ(test, cp_sm_panel_off_raised(&sm), CAM);
	KUNIT_EXPECT_EQ(test, sm.active, MIC);
	KUNIT_EXPECT_EQ(test, sm.uncovered, MIC);
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_LOST);
	/* Nothing left to revoke on a second raise. */
	KUNIT_EXPECT_EQ(test, cp_sm_panel_off_raised(&sm), 0);
}

/* A relight ends "ran on across the blank"; a later raise revokes nothing. */
static void cp_ready_clears_continued(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM, .state = CP_SM_LIT, .shown = CAM };

	cp_sm_lost(&sm, false);
	KUNIT_EXPECT_TRUE(test, cp_sm_ready(&sm));
	KUNIT_EXPECT_EQ(test, sm.continued, 0);
	KUNIT_EXPECT_EQ(test, cp_sm_panel_off_raised(&sm), 0);
	KUNIT_EXPECT_EQ(test, sm.active, CAM);
}

/* A frame without the indicator on a lit panel: kernel-covered captures go, desktop ones stay. */
static void cp_uncovered_revokes_kernel_covered(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM | MIC, .uncovered = MIC, .state = CP_SM_LIT,
			    .shown = CAM | MIC };

	KUNIT_EXPECT_EQ(test, cp_sm_uncovered(&sm), CAM);
	KUNIT_EXPECT_EQ(test, sm.active, MIC);
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_LIT);
	KUNIT_EXPECT_EQ(test, cp_sm_uncovered(&sm), 0);
	sm.uncovered = 0;
	KUNIT_EXPECT_EQ(test, cp_sm_uncovered(&sm), MIC);
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_OFF);
}

/* Raising from off: captures admitted uncovered must be confirmed like a relight. */
static void cp_raise_covers_running(struct kunit *test)
{
	struct cp_sm sm = {};

	KUNIT_EXPECT_FALSE(test, cp_sm_mode_raised(&sm));
	sm.pending = MIC;
	cp_sm_finish(&sm, true, CP_COVER_NONE);
	KUNIT_EXPECT_EQ(test, sm.uncovered, MIC);
	KUNIT_EXPECT_TRUE(test, cp_sm_mode_raised(&sm));
	KUNIT_EXPECT_EQ(test, sm.uncovered, 0);
	cp_sm_request(&sm);
	KUNIT_EXPECT_EQ(test, cp_sm_rearm_failed(&sm, CP_MODE_STRICT), MIC);
}

static void cp_off_never_revokes(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM, .state = CP_SM_PENDING, .shown = CAM };

	KUNIT_EXPECT_EQ(test, cp_sm_rearm_failed(&sm, CP_MODE_OFF), 0);
}

/* Releasing the last kind on a lost panel leaves nothing to show on relight. */
static void cp_release_while_lost(struct kunit *test)
{
	struct cp_sm sm = { .active = CAM, .state = CP_SM_LIT, .shown = CAM };

	cp_sm_lost(&sm, false);
	KUNIT_EXPECT_FALSE(test, cp_sm_release(&sm, CAM));
	KUNIT_EXPECT_EQ(test, sm.state, CP_SM_OFF);
	KUNIT_EXPECT_FALSE(test, cp_sm_ready(&sm));
}

static void cp_theme_color_validation(struct kunit *test)
{
	/* Built-in and popular vivid accent colours pass. */
	KUNIT_EXPECT_TRUE(test, cp_theme_color_valid(0x5fc481));
	KUNIT_EXPECT_TRUE(test, cp_theme_color_valid(0xcf5665));
	KUNIT_EXPECT_TRUE(test, cp_theme_color_valid(0xd98847));
	KUNIT_EXPECT_TRUE(test, cp_theme_color_valid(0xa6e3a1));
	KUNIT_EXPECT_TRUE(test, cp_theme_color_valid(0xa3be8c));
	KUNIT_EXPECT_TRUE(test, cp_theme_color_valid(0x38bdf8));

	/* Black, white, dark UI bars, greys and near-white pastels fail. */
	KUNIT_EXPECT_FALSE(test, cp_theme_color_valid(0x000000));
	KUNIT_EXPECT_FALSE(test, cp_theme_color_valid(0xffffff));
	KUNIT_EXPECT_FALSE(test, cp_theme_color_valid(0x808080));
	KUNIT_EXPECT_FALSE(test, cp_theme_color_valid(0x1e1e2e));
	KUNIT_EXPECT_FALSE(test, cp_theme_color_valid(0x2e3440));
	KUNIT_EXPECT_FALSE(test, cp_theme_color_valid(0xf2f2f2));
	KUNIT_EXPECT_FALSE(test, cp_theme_color_valid(0xf0fff0));
	KUNIT_EXPECT_FALSE(test, cp_theme_color_valid(0x015fc481));
}

static void cp_theme_cfg_validation(struct kunit *test)
{
	struct capture_privacy_theme_cfg cfg = {
		.version = CAPTURE_PRIVACY_UAPI_VERSION,
	};

	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), 0);

	/* Valid absolute placement + custom size + custom colours. */
	cfg.style = CAPTURE_PRIVACY_THEME_STYLE_DOT;
	cfg.placement = CAPTURE_PRIVACY_PLACE_ABS;
	cfg.pos_x = 2400;
	cfg.pos_y = 1500;
	cfg.dot_size_pt = 10;
	cfg.camera_rgb = 0x38bdf8;
	cfg.mic_rgb = 0xf43f5e;
	cfg.mic_raw_rgb = 0xf59e0b;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), 0);

	/* Wrong version, non-zero flags, non-zero reserved or sprite_mask fail. */
	cfg.version = 99;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.version = CAPTURE_PRIVACY_UAPI_VERSION;
	cfg.flags = 1;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.flags = 0;
	cfg.sprite_mask = 1;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.sprite_mask = 0;
	cfg.reserved[4] = 1;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.reserved[4] = 0;

	/* Outline cannot use arbitrary absolute coordinates. */
	cfg.style = CAPTURE_PRIVACY_THEME_STYLE_OUTLINE;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.style = CAPTURE_PRIVACY_THEME_STYLE_DOT;

	/* Default placement rejects stray pos_x/pos_y. */
	cfg.placement = CAPTURE_PRIVACY_PLACE_DEFAULT;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.pos_x = 0;
	cfg.pos_y = 0;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), 0);

	/* Dot size floor and ceiling enforced. */
	cfg.dot_size_pt = CAPTURE_PRIVACY_MIN_DOT_PT - 1;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.dot_size_pt = CAPTURE_PRIVACY_MAX_DOT_PT + 1;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.dot_size_pt = CAPTURE_PRIVACY_MIN_DOT_PT;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), 0);

	/* Stealth colours rejected. */
	cfg.camera_rgb = 0x1e1e2e;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.camera_rgb = 0x38bdf8;
	cfg.mic_rgb = 0x808080;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
	cfg.mic_rgb = 0xf43f5e;
	cfg.mic_raw_rgb = 0xffffff;
	KUNIT_EXPECT_EQ(test, cp_theme_cfg_validate(&cfg), -EINVAL);
}

static void cp_sprite_header_validation(struct kunit *test)
{
	struct capture_privacy_sprite_upload u = {
		.version = CAPTURE_PRIVACY_UAPI_VERSION,
		.slot = CAPTURE_PRIVACY_SLOT_CAMERA,
		.format = CAPTURE_PRIVACY_FMT_ARGB8888,
		.width = 16,
		.height = 16,
		.pixels = 0x1000,
	};

	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), 0);
	/* Explicit aligned stride works; misaligned or undersized fails. */
	u.stride = 16 * 4 + 16;
	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), 0);
	u.stride = 16 * 4 - 4;
	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), -EINVAL);
	u.stride = 16 * 4 + 2;
	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), -EINVAL);
	u.stride = 0;

	/* Pixel budget cap (256 * 128 = 32768 > 16384) rejected; 256 * 64 passes. */
	u.width = 256;
	u.height = 64;
	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), 0);
	u.height = 128;
	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), -EINVAL);
	u.width = 11;
	u.height = 16;
	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), -EINVAL);
	u.width = 16;
	u.slot = CAPTURE_PRIVACY_SLOT_MAX;
	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), -EINVAL);

	/* Explicit clear request (all zero geometry/ptr/format) passes. */
	memset(&u, 0, sizeof(u));
	u.version = CAPTURE_PRIVACY_UAPI_VERSION;
	u.slot = CAPTURE_PRIVACY_SLOT_BOTH;
	KUNIT_EXPECT_TRUE(test, cp_sprite_upload_is_clear(&u));
	KUNIT_EXPECT_EQ(test, cp_sprite_upload_header_valid(&u), 0);
}

static void cp_sprite_pixel_validation(struct kunit *test)
{
	static u32 buf[32 * 32];
	struct cp_sprite_metrics m;
	unsigned int x, y;

	/* Valid vivid chromatic 16x16 icon centered inside 32x32 canvas. */
	memset(buf, 0, sizeof(buf));
	for (y = 8; y < 24; y++)
		for (x = 8; x < 24; x++)
			buf[y * 32 + x] = 0xff5fc481U;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(32, 32, buf, &m), 0);
	KUNIT_EXPECT_EQ(test, m.vis_x, 8);
	KUNIT_EXPECT_EQ(test, m.vis_y, 8);
	KUNIT_EXPECT_EQ(test, m.vis_w, 16);
	KUNIT_EXPECT_EQ(test, m.vis_h, 16);
	KUNIT_EXPECT_EQ(test, m.solid_pixels, 256);
	KUNIT_EXPECT_TRUE(test, m.has_chromatic_vis);

	/* Valid monochrome high-contrast badge: white glyph on black pill. */
	memset(buf, 0, sizeof(buf));
	for (y = 4; y < 28; y++) {
		for (x = 4; x < 28; x++) {
			bool inner = x >= 10 && x < 22 && y >= 10 && y < 22;

			buf[y * 32 + x] = inner ? 0xffffffffU : 0xff000000U;
		}
	}
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(32, 32, buf, &m), 0);
	KUNIT_EXPECT_TRUE(test, m.has_internal_contrast);

	/* Reject: all transparent. */
	memset(buf, 0, sizeof(buf));
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(32, 32, buf, NULL), -EINVAL);

	/* Reject: translucent 50% and below-floor (203) alpha ghost sprites. */
	for (y = 0; y < 32 * 32; y++)
		buf[y] = 0x805fc481U;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(32, 32, buf, NULL), -EINVAL);
	for (y = 0; y < 32 * 32; y++)
		buf[y] = (203U << 24) | 0x5fc481U;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(32, 32, buf, NULL), -EINVAL);

	/* Reject: tiny 8x8 speck inside 32x32 transparent canvas. */
	memset(buf, 0, sizeof(buf));
	for (y = 0; y < 8; y++)
		for (x = 0; x < 8; x++)
			buf[y * 32 + x] = 0xff5fc481U;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(32, 32, buf, NULL), -EINVAL);

	/* Reject: 4 corner blocks trying to spoof 32x32 bbox with sparse coverage. */
	memset(buf, 0, sizeof(buf));
	for (y = 0; y < 4; y++) {
		for (x = 0; x < 4; x++) {
			buf[y * 32 + x] = 0xff5fc481U;
			buf[y * 32 + (28 + x)] = 0xff5fc481U;
			buf[(28 + y) * 32 + x] = 0xff5fc481U;
			buf[(28 + y) * 32 + (28 + x)] = 0xff5fc481U;
		}
	}
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(32, 32, buf, NULL), -EINVAL);

	/* Reject: solid all-black, all-white, mid-grey and dark-theme stealth sprites. */
	for (y = 0; y < 16 * 16; y++)
		buf[y] = 0xff000000U;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(16, 16, buf, NULL), -EINVAL);
	for (y = 0; y < 16 * 16; y++)
		buf[y] = 0xffffffffU;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(16, 16, buf, NULL), -EINVAL);
	for (y = 0; y < 16 * 16; y++)
		buf[y] = 0xff808080U;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(16, 16, buf, NULL), -EINVAL);
	for (y = 0; y < 16 * 16; y++)
		buf[y] = 0xff1e1e2eU;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(16, 16, buf, NULL), -EINVAL);

	/* Reject: all-black with 1 bright pixel trying to spoof internal contrast. */
	for (y = 0; y < 16 * 16; y++)
		buf[y] = 0xff000000U;
	buf[0] = 0xffffffffU;
	KUNIT_EXPECT_EQ(test, cp_sprite_validate(16, 16, buf, NULL), -EINVAL);
}

static struct kunit_case cp_sm_cases[] = {
	KUNIT_CASE(cp_strict_no_provider_refuses),
	KUNIT_CASE(cp_no_provider_by_design_admits),
	KUNIT_CASE(cp_strict_unconfirmable_provider_refuses),
	KUNIT_CASE(cp_strict_with_provider_goes_on),
	KUNIT_CASE(cp_off_admits_uncovered),
	KUNIT_CASE(cp_same_kind_twice_busy),
	KUNIT_CASE(cp_admit_only_after_present),
	KUNIT_CASE(cp_admit_single_present),
	KUNIT_CASE(cp_stale_present_ignored),
	KUNIT_CASE(cp_refusal_keeps_running),
	KUNIT_CASE(cp_release_during_admission),
	KUNIT_CASE(cp_mix_must_match),
	KUNIT_CASE(cp_release_unknown_kind),
	KUNIT_CASE(cp_lost_keep_policy),
	KUNIT_CASE(cp_lost_revoke_policy),
	KUNIT_CASE(cp_lost_ignores_presents),
	KUNIT_CASE(cp_relight_rearms),
	KUNIT_CASE(cp_relight_idle),
	KUNIT_CASE(cp_rebind_rearms_lit),
	KUNIT_CASE(cp_rearm_failure_revokes),
	KUNIT_CASE(cp_rearm_confirmed_keeps),
	KUNIT_CASE(cp_panel_off_policy),
	KUNIT_CASE(cp_desktop_cover_to_kernel),
	KUNIT_CASE(cp_mode_raise_only),
	KUNIT_CASE(cp_panel_off_raise_only),
	KUNIT_CASE(cp_camera_light_opt_in),
	KUNIT_CASE(cp_panel_off_raised_revokes_continued),
	KUNIT_CASE(cp_ready_clears_continued),
	KUNIT_CASE(cp_uncovered_revokes_kernel_covered),
	KUNIT_CASE(cp_raise_covers_running),
	KUNIT_CASE(cp_off_never_revokes),
	KUNIT_CASE(cp_release_while_lost),
	KUNIT_CASE(cp_theme_color_validation),
	KUNIT_CASE(cp_theme_cfg_validation),
	KUNIT_CASE(cp_sprite_header_validation),
	KUNIT_CASE(cp_sprite_pixel_validation),
	{}
};

static struct kunit_suite cp_sm_suite = {
	.name = "capture-privacy-sm",
	.test_cases = cp_sm_cases,
};

#ifdef CAPTURE_PRIVACY_USERSPACE
int main(void)
{
	int bad = 0;

	for (struct kunit_case *c = cp_sm_suite.test_cases; c->run; c++) {
		struct kunit t = { 0 };

		c->run(&t);
		printf("%s %s\n", t.fail ? "not ok" : "ok", c->name);
		bad |= t.fail;
	}
	return bad;
}
#else
kunit_test_suite(cp_sm_suite);
MODULE_DESCRIPTION("Capture privacy state machine tests");
MODULE_LICENSE("Dual MIT/GPL");
#endif
