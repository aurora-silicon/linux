/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2026 Ryan Murray */

#ifndef __APPLE_DCP_BACKLIGHT_H__
#define __APPLE_DCP_BACKLIGHT_H__

#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/types.h>

/*
 * Levels a fade passes through are 16.16 nits (_q16): in whole nits a change
 * from 10 to 15 would be five visible steps.  Requests and reports are whole.
 */
#define DCP_BL_NIT		0x10000U

static inline u32 dcp_bl_nits(u32 nits_q16)
{
	return (nits_q16 + DCP_BL_NIT / 2) >> 16;
}

/*
 * A new level fades in over DCP_BL_FADE_US.  Every present takes the fade's
 * level at that moment, so DCP_BL_STEP_US only bounds how often a still
 * screen is presented for it.
 */
#define DCP_BL_FADE_US		250000U
#define DCP_BL_STEP_US		8000U

/*
 * A fade is even in lightness, the cube root of the luminance (CIE L*): even
 * in nits, the first 16 ms from 15 to 283 nits would hold a sixth of the
 * change the eye sees.  Lightness is 16.16, up to the cube root of U16_MAX.
 */
struct dcp_bl_ramp {
	u32 from;
	u32 to;
	/* Times in us */
	u64 start;
	u32 length;
	bool running;
	/* The last write that set the length, 0 for none, and its target. */
	u64 written;
	u32 written_to;
};

static inline u32 dcp_bl_lightness(u32 nits_q16)
{
	u64 rest = (u64)nits_q16 << 32;
	u32 root = 0;
	int shift;

	/* The integer cube root, bit by bit */
	for (shift = 63; shift >= 0; shift -= 3) {
		u64 bit;

		root *= 2;
		bit = 3 * (u64)root * (root + 1) + 1;
		if (rest >> shift >= bit) {
			rest -= bit << shift;
			root++;
		}
	}
	return root;
}

static inline u32 dcp_bl_luminance(u32 lightness)
{
	return (u64)lightness * lightness * lightness >> 32;
}

/* The lightness of a running ramp at @now */
static inline u32 dcp_bl_ramp_at(const struct dcp_bl_ramp *ramp, u64 now)
{
	u64 elapsed = now > ramp->start ? now - ramp->start : 0;

	if (elapsed >= ramp->length)
		return ramp->to;
	if (ramp->to < ramp->from)
		return ramp->from - div_u64((ramp->from - ramp->to) * elapsed, ramp->length);
	return ramp->from + div_u64((ramp->to - ramp->from) * elapsed, ramp->length);
}

static inline u32 dcp_bl_distance(u32 a, u32 b)
{
	return a > b ? a - b : b - a;
}

/*
 * A write at @now sends the panel, now at @level_q16, to @target_q16.  One on
 * its own starts a fade of DCP_BL_FADE_US.  One of a series (a held key, a
 * slider, or a desktop that fades by itself with a write per frame) only
 * moves the target.  Another whole fade from there would hold the panel back
 * until the writes end, and add its time to theirs.  Instead:
 *  - a target that moved slower than the panel does leaves the panel's speed;
 *  - else the panel gets there half an interval after the next write is due,
 *    which settles at the speed of the writes;
 *  - writes within one step count as one, and leave the end where it is;
 *  - no write moves the panel faster than its whole range in DCP_BL_FADE_US.
 */
static inline void dcp_bl_ramp_to(struct dcp_bl_ramp *ramp, u32 level_q16,
				  u32 target_q16, u32 maximum_q16, u64 now)
{
	u32 from = ramp->running ? dcp_bl_ramp_at(ramp, now) : dcp_bl_lightness(level_q16);
	u32 to = dcp_bl_lightness(target_q16);
	u32 fastest = div_u64((u64)dcp_bl_distance(from, to) * DCP_BL_FADE_US,
			      dcp_bl_lightness(maximum_q16));
	u64 since = now - ramp->written;
	u64 end = ramp->start + ramp->length;
	u32 length;

	if (!ramp->written || since >= DCP_BL_FADE_US) {
		length = DCP_BL_FADE_US;
	} else if (since < DCP_BL_STEP_US) {
		length = ramp->running && end > now ? end - now : 0;
	} else {
		u32 span = ramp->running ? dcp_bl_distance(ramp->from, ramp->to) : 0;

		length = since * 3 / 2;
		if ((u64)dcp_bl_distance(ramp->written_to, to) * ramp->length < since * span)
			length = div_u64((u64)dcp_bl_distance(from, to) * ramp->length, span);
		length = min(length, DCP_BL_FADE_US);
	}
	/* The first step of a fade is due at once. */
	ramp->start = !ramp->written || since >= DCP_BL_FADE_US ? now - DCP_BL_STEP_US : now;
	if (!ramp->written || since >= DCP_BL_STEP_US) {
		ramp->written = now;
		ramp->written_to = to;
	}
	ramp->from = from;
	ramp->to = to;
	ramp->length = length > fastest ? length : fastest;
	ramp->running = true;
}

/*
 * Commanded nits, independent of firmware encoding.  target is the requested
 * level and level_q16 the one presented while the panel is lit.  They differ
 * only while a fade runs; dcp_bl_fade_step() supplies its clock.
 */
struct dcp_backlight_state {
	u32 maximum;
	/* Lowest level a request can reach, 0 for none: dcp_bl_set_minimum(). */
	u32 minimum;
	u32 target;
	u32 level_q16;
	u32 actual_q16;
	u32 sent_q16;
	/* Firmware observations confirm output; they never become user requests. */
	u32 reported;
	u64 sequence;
	/* Deferred presents of the current request after a refusal. */
	u8 retries;
	/* Presents carrying a level that the firmware refused, in total. */
	u32 refused;
	/* The refusal that used up the deferred presents is not reported yet. */
	bool retry_report;
	bool ready;
	bool controlled;
	/* An unchanged registration default cannot take over an unknown level. */
	bool preserve_inherited;
	bool dpms_off;
	bool core_blank;
	bool suspended;
	/* Core resume still owes a notification at the unchanged level. */
	bool wake_resume_pending;
	bool dirty;
	bool in_flight;
	/* Fade between lit levels instead of jumping to them. */
	bool fade;
	/* The fade to target, and the time of its last step. */
	struct dcp_bl_ramp ramp;
	u64 now;
	/*
	 * The panel shows a level Linux knows: the loader's reported level, or
	 * one a completed present carried.  A default used for registration
	 * without a loader report is not known until a present carries a level.
	 */
	bool level_known;
	bool report_valid;
};

/* The level a present carries, and the same in whole nits for reports. */
struct dcp_backlight_present {
	u64 sequence;
	u32 nits_q16;
	u32 nits;
};

/*
 * The level rides on a present; there is no separate brightness write.  It
 * is taken once the firmware has accepted the swap and completed it, and
 * dcp_bl_complete() is called on exactly those events.  A present can still
 * be refused: swap_submit answers a non-zero status, or the swap watchdog
 * retires a present the firmware never completed.  Both are logged where
 * they happen.  The firmware gives no reason for a refusal and sends nothing
 * that says when a present would be taken, so on a static display (no other
 * present coming) the refused level is presented again after
 * DCP_BL_RETRY_BASE_MS ms, doubling each time, at most DCP_BL_RETRY_MAX
 * times per request.  After that it stays pending for the next present or
 * request, and dcp_backlight_retry_delay() warns once.  The cause of refusals
 * is not known yet: https://github.com/aurora-silicon/linux/issues/2332
 */
#define DCP_BL_RETRY_MAX	3U
#define DCP_BL_RETRY_BASE_MS	100U

/*
 * Public powerlog reports use millinits.  A report slightly above the panel
 * ceiling describes the brightest level the panel can show, so clamp it; one
 * more than twice the ceiling is not a credible panel level.
 */
static inline int dcp_bl_takeover_nits(u32 maximum, u32 millinits, u32 *nits)
{
	if (!maximum || maximum > INT_MAX / 2000)
		return -EINVAL;
	if (millinits / 1000 > 2 * maximum)
		return -ERANGE;
	*nits = min(millinits / 1000, maximum);
	return 0;
}

/*
 * An inherited level comes from a loader report.  A default level is only
 * reported to userspace; it is never presented on its own (see level_known).
 */
static inline int dcp_bl_init(struct dcp_backlight_state *state, u32 maximum,
			      bool inherited_valid, u32 inherited,
			      bool default_valid, u32 default_nits)
{
	u32 nits;

	if (!maximum || maximum > U16_MAX)
		return -EINVAL;
	if (!inherited_valid && !default_valid)
		return -ENODATA;
	nits = inherited_valid ? inherited : default_nits;
	if (nits > maximum)
		return -ERANGE;

	*state = (struct dcp_backlight_state) {
		.maximum = maximum,
		.target = nits,
		.level_q16 = nits * DCP_BL_NIT,
		.actual_q16 = nits * DCP_BL_NIT,
		.reported = nits,
		.ready = true,
		.level_known = inherited_valid,
		.report_valid = inherited_valid,
	};
	return 0;
}

/*
 * A panel node may name the lowest level a brightness request can reach
 * (apple,min-brightness, in nits).  A request below it, zero included, is
 * raised to it, so a brightness write alone cannot darken such a panel.
 * Blanking, DPMS off and suspend are not requests and still present zero.
 * A loader level below the floor stays until the first request, whereas an
 * uninherited registration default is raised to the floor immediately so a
 * panel that presents its default (such as M4) never presents below it.
 */
static inline int dcp_bl_set_minimum(struct dcp_backlight_state *state, u32 minimum)
{
	if (!state->ready)
		return -ENODATA;
	if (minimum >= state->maximum)
		return -ERANGE;
	state->minimum = minimum;
	if (!state->level_known && !state->controlled && state->target < minimum) {
		state->target = minimum;
		state->level_q16 = minimum * DCP_BL_NIT;
		state->actual_q16 = minimum * DCP_BL_NIT;
	}
	return 0;
}

/* The level a request for @nits reaches on this panel. */
static inline u32 dcp_bl_floor(const struct dcp_backlight_state *state, u32 nits)
{
	return nits < state->minimum ? state->minimum : nits;
}

/*
 * A decoded powerlog sample can seed takeover only before Linux control.
 * It reports the level the panel shows, so the level is then known.
 */
static inline bool dcp_bl_seed(struct dcp_backlight_state *state, u32 nits)
{
	if (!state->ready || state->controlled || nits > state->maximum)
		return false;
	state->target = nits;
	state->level_q16 = nits * DCP_BL_NIT;
	state->actual_q16 = nits * DCP_BL_NIT;
	state->level_known = true;
	return true;
}

/*
 * A report can establish takeover once. After Linux has a level or target,
 * keep the observation separate from target, fade progress and completion.
 * In particular, delayed reports cannot restart a fade or request a resend.
 */
static inline bool dcp_bl_report(struct dcp_backlight_state *state, u32 nits)
{
	if (!state->ready || nits > state->maximum)
		return false;
	state->reported = nits;
	state->report_valid = true;
	if (state->controlled || state->level_known)
		return false;
	return dcp_bl_seed(state, nits);
}

/* Report a usable target until a hint or completed present gives the level. */
static inline int dcp_bl_actual(const struct dcp_backlight_state *state)
{
	if (!state->ready)
		return -ENODATA;
	return state->level_known ? dcp_bl_nits(state->actual_q16) : state->target;
}

static inline bool dcp_bl_lit(const struct dcp_backlight_state *state)
{
	return !state->dpms_off && !state->core_blank && !state->suspended;
}

static inline u32 dcp_bl_effective(const struct dcp_backlight_state *state)
{
	return dcp_bl_lit(state) ? dcp_bl_nits(state->level_q16) : 0;
}

/* Stop a running fade and present the target directly. */
static inline void dcp_bl_jump(struct dcp_backlight_state *state)
{
	state->ramp = (struct dcp_bl_ramp) {};
	state->level_q16 = state->target * DCP_BL_NIT;
	state->dirty = true;
}

/*
 * With fades enabled, a new level for a panel that stays lit at a known level
 * starts a fade from the level presented last, or moves the target of the one
 * that runs, at the time of the last dcp_bl_fade_step().  Blanking, unblanking
 * and a level the panel may not show still jump.
 */
static inline int dcp_bl_request(struct dcp_backlight_state *state, u32 nits,
				 bool core_blank, bool suspended)
{
	bool was_lit = dcp_bl_lit(state);
	bool wake_resume;

	if (!state->ready)
		return -ENODATA;
	if (nits > state->maximum)
		return -ERANGE;
	wake_resume = state->wake_resume_pending && state->core_blank == core_blank && !suspended;
	state->wake_resume_pending = false;
	/*
	 * A blank or suspend change arrives with the level unchanged: it is not
	 * a request, so a loader level below the floor stays.  The same holds
	 * for a matching resume after firmware sleep or an early power-on.
	 */
	if (nits != state->target || (!wake_resume &&
				      state->core_blank == core_blank &&
				      state->suspended == suspended))
		nits = dcp_bl_floor(state, nits);
	/* Save/restore clients may echo the reporting default without a change. */
	if (state->preserve_inherited && !state->controlled && !state->level_known &&
	    state->target == nits) {
		state->core_blank = core_blank;
		state->suspended = suspended;
		return 0;
	}
	/* Core blank/suspend notifications do not establish a panel level. */
	if (!state->controlled && !state->level_known && state->target == nits &&
	    (state->core_blank != core_blank || state->suspended != suspended)) {
		state->core_blank = core_blank;
		state->suspended = suspended;
		return 0;
	}
	state->controlled = true;
	state->retries = 0;
	/*
	 * Until a present carries a level, the panel does not show the target,
	 * so even a request for the reported default has to be presented.
	 */
	if (state->target != nits || state->core_blank != core_blank ||
	    state->suspended != suspended || !state->level_known) {
		state->target = nits;
		state->core_blank = core_blank;
		state->suspended = suspended;
		/* With no hint, the reporting target is the first fade's origin. */
		if (state->fade && (state->level_known || state->preserve_inherited) && was_lit &&
		    dcp_bl_lit(state) && state->level_q16 != nits * DCP_BL_NIT)
			dcp_bl_ramp_to(&state->ramp, state->level_q16, nits * DCP_BL_NIT,
				       state->maximum * DCP_BL_NIT, state->now);
		else
			dcp_bl_jump(state);
	}
	return 0;
}

/*
 * The level of a fade to @target_q16 at @now, for a panel at @level_q16.  The
 * last step is the target itself.  The others stay at a nit or more, as levels
 * between 0 and 1 were never sent, and a step finer than any the panel's DAC
 * takes (1/512, it has eight bits per octave) is left for the next one.
 */
static inline u32 dcp_bl_ramp_step(struct dcp_bl_ramp *ramp, u32 level_q16,
				   u32 target_q16, u64 now)
{
	u32 next;

	if (now >= ramp->start + ramp->length) {
		ramp->running = false;
		return target_q16;
	}
	next = dcp_bl_luminance(dcp_bl_ramp_at(ramp, now));
	if (next < DCP_BL_NIT)
		next = DCP_BL_NIT;
	return dcp_bl_distance(next, level_q16) < level_q16 >> 9 ? level_q16 : next;
}

/* Move a running fade on to @now, in us.  Returns true while the fade runs. */
static inline bool dcp_bl_fade_step(struct dcp_backlight_state *state, u64 now)
{
	u32 level;

	state->now = now;
	if (!state->ramp.running)
		return false;
	level = dcp_bl_ramp_step(&state->ramp, state->level_q16,
				 state->target * DCP_BL_NIT, now);
	if (state->level_q16 != level) {
		state->level_q16 = level;
		state->dirty = true;
	}
	return state->ramp.running;
}

static inline int dcp_bl_dpms(struct dcp_backlight_state *state, bool on)
{
	if (!state->ready) {
		/* Kept for the registration: dcp_bl_start_off(). */
		state->dpms_off = !on;
		return -ENODATA;
	}
	state->controlled = true;
	state->retries = 0;
	if (state->dpms_off != !on) {
		state->dpms_off = !on;
		dcp_bl_jump(state);
	}
	return 0;
}

/*
 * The CRTC went off before the level was registered, as at a start with the
 * lid closed.  The panel is dark, and no present will say so: that needs the
 * CRTC on.  So the level is known, 0, and the target waits for DPMS on.
 */
static inline void dcp_bl_start_off(struct dcp_backlight_state *state)
{
	state->controlled = true;
	state->dpms_off = true;
	state->actual_q16 = 0;
	state->level_known = true;
}

/*
 * Desktop 26.x power cycles reset the deferred retry budget as dcp_bl_dpms()
 * does, while keeping an uncontrolled inherited/default level untouched until
 * userspace chooses one.  A power change jumps; a target chosen while off is
 * restored on enable.  The power-on that ends a system sleep comes before the
 * backlight core's resume clears its suspend and blank marks: the first
 * present would carry 0 nits, and the firmware turns the backlight on at that
 * level.  Light it now, as dcp_bl_wake_lit() does on firmware 27; the core's
 * resume then changes nothing, or restores a blank of the user's own.
 */
static inline void dcp_bl_desktop_power(struct dcp_backlight_state *state,
					bool on)
{
	if (!state->ready)
		return;
	state->retries = 0;
	state->retry_report = false;
	state->dpms_off = !on;
	if (on && state->suspended) {
		/* As dcp_bl_wake_lit(): the core's resume that follows is no request. */
		state->wake_resume_pending = true;
		state->suspended = false;
		state->core_blank = false;
	}
	if (state->controlled)
		dcp_bl_jump(state);
}

/*
 * Firmware 27 may present before DPMS-on and core resume. Only those
 * two conditions end here. An independent blank survives the wake.
 */
static inline int dcp_bl_wake_lit(struct dcp_backlight_state *state)
{
	if (!state->ready)
		return -ENODATA;
	if (state->suspended)
		state->wake_resume_pending = true;
	state->dpms_off = false;
	state->suspended = false;
	state->controlled = true;
	state->retries = 0;
	dcp_bl_jump(state);
	return dcp_bl_effective(state);
}

/*
 * The firmware asked for the level again.  Re-send the effective level once
 * Linux controls it and knows it, unless a present already carries or will
 * carry it.  A default level is never sent this way.
 */
static inline bool dcp_bl_resend(struct dcp_backlight_state *state)
{
	if (!state->ready || !state->controlled || !state->level_known ||
	    state->dirty || state->in_flight)
		return false;
	state->dirty = true;
	return true;
}

static inline void dcp_bl_present_level(struct dcp_backlight_present *present,
					u32 nits_q16)
{
	present->nits_q16 = nits_q16;
	present->nits = dcp_bl_nits(nits_q16);
}

/*
 * Called by the single outbound queue, with a pinned, accepted scanout or a
 * prepared replacement. Soft-off never releases it. A brightness-only present
 * must use the last accepted surface, not a rejected replacement's DRM state.
 */
static inline int dcp_bl_prepare(struct dcp_backlight_state *state,
				 bool have_surface,
				 struct dcp_backlight_present *present)
{
	if (!state->ready || !have_surface)
		return -ENODATA;
	if (state->in_flight)
		return -EBUSY;
	if (!state->dirty)
		return -EALREADY;

	state->controlled = true;
	state->in_flight = true;
	state->dirty = false;
	state->sent_q16 = dcp_bl_lit(state) ? state->level_q16 : 0;
	dcp_bl_present_level(present, state->sent_q16);
	present->sequence = ++state->sequence;
	return 0;
}

/*
 * accepted means both accepted submit and its matching completed present.
 * Rejection/serialization failure cancels the reservation without changing
 * actual. This result is NEVER a framebuffer retirement authorization.
 */
static inline bool dcp_bl_complete(struct dcp_backlight_state *state,
				   u64 sequence, bool accepted)
{
	if (!state->in_flight || sequence != state->sequence)
		return false;
	state->in_flight = false;
	if (accepted) {
		state->actual_q16 = state->sent_q16;
		state->retries = 0;
		state->level_known = true;
	} else {
		state->dirty = true;
		state->refused++;
		if (state->retries <= DCP_BL_RETRY_MAX) {
			state->retries++;
			state->retry_report = state->retries > DCP_BL_RETRY_MAX;
		}
	}
	return true;
}

static inline int dcp_bl_reported_actual(const struct dcp_backlight_state *state, bool strict)
{
	if (strict && !state->level_known)
		return -ENODATA;
	return dcp_bl_nits(state->actual_q16);
}

/* A refused level that has used up its deferred presents. */
static inline bool dcp_bl_retry_exhausted(const struct dcp_backlight_state *state)
{
	return state->ready && state->dirty && !state->in_flight &&
	       state->retries > DCP_BL_RETRY_MAX;
}

/*
 * True once for each exhausted budget, for the refusal that used it up.
 * Later refusals of the same request are counted but not reported again.
 */
static inline bool dcp_bl_retry_exhausted_report(struct dcp_backlight_state *state)
{
	if (!state->retry_report || !dcp_bl_retry_exhausted(state))
		return false;
	state->retry_report = false;
	return true;
}

/* Delay before the next deferred present of a refused level, 0 for none. */
static inline unsigned int dcp_bl_retry_delay(const struct dcp_backlight_state *state)
{
	if (!state->ready || !state->dirty || state->in_flight ||
	    !state->retries || state->retries > DCP_BL_RETRY_MAX)
		return 0;
	return DCP_BL_RETRY_BASE_MS << (state->retries - 1);
}

/* A desktop present can complete before its submit reply arrives. */
struct dcp_backlight_swap {
	struct dcp_backlight_present present;
	u32 id;
	bool pending;
	bool accepted;
	bool completed;
};

static inline int dcp_bl_swap_prepare(struct dcp_backlight_state *state,
				      struct dcp_backlight_swap *swap,
				      u32 id, bool have_surface)
{
	struct dcp_backlight_present present;
	int ret = dcp_bl_prepare(state, have_surface, &present);

	if (ret)
		return ret;
	*swap = (struct dcp_backlight_swap) {
		.present = present,
		.id = id,
		.pending = true,
	};
	return 0;
}

static inline bool dcp_bl_swap_finish(struct dcp_backlight_state *state,
				      struct dcp_backlight_swap *swap,
				      u32 id, bool reply, bool accepted)
{
	if (!swap->pending || swap->id != id)
		return false;
	if (reply)
		swap->accepted = accepted;
	else
		swap->completed = true;
	if ((!reply || accepted) && !(swap->accepted && swap->completed))
		return false;
	swap->pending = false;
	return dcp_bl_complete(state, swap->present.sequence,
			      swap->accepted && swap->completed);
}

static inline void dcp_bl_swap_reset(struct dcp_backlight_state *state,
				     struct dcp_backlight_swap *swap)
{
	state->in_flight = false;
	state->retries = 0;
	state->retry_report = false;
	swap->pending = false;
}

/*
 * Firmware that takes the panel level in each present without the policy
 * above: a DAC value (12.3, 13.5, the 14.7 template) or H17G nits.  Its own
 * reports of the level do not follow the presents.  The present that powers
 * the panel off takes it to 0, and the report goes to 0 with it; the present
 * that lights the panel again after the power-on brings no new report.  On a
 * J414s with 13.5 firmware the report stayed 0 for hours under a panel lit
 * at 500 nits, across nine display power cycles.  Once Linux has
 * presented a level, that level is the panel's; before that, only the
 * firmware's report of the loader's level is known.
 */
struct dcp_bl_presented {
	u32 nits;
	bool valid;
};

static inline void dcp_bl_presented_set(struct dcp_bl_presented *presented,
					u32 nits)
{
	presented->nits = nits;
	presented->valid = true;
}

static inline int dcp_bl_presented_actual(const struct dcp_bl_presented *presented,
					  int reported)
{
	return presented->valid ? presented->nits : reported;
}

struct apple_dcp;

void dcp_backlight_presented(struct apple_dcp *dcp, u32 nits_q16);
bool dcp_backlight_take(struct apple_dcp *dcp);

void dcp_backlight_desktop_power(struct apple_dcp *dcp, bool on);
u32 dcp_backlight_desktop_level(struct apple_dcp *dcp);
bool dcp_backlight_desktop_prepare(struct apple_dcp *dcp, u32 id,
				   bool have_surface, u32 *nits_q16);
void dcp_backlight_desktop_finish(struct apple_dcp *dcp, u32 id,
				  bool reply, bool accepted);
void dcp_backlight_s2r_restore(struct apple_dcp *dcp);
void dcp_backlight_hib_prepare(struct apple_dcp *dcp, bool active);

/*
 * kick only queues work; it must not submit a top-level RPC from the caller.
 * The central IOMFB queue owns surface references, retries, and wire encoding.
 * Configure before registration and keep the callback valid until teardown.
 */
bool dcp_backlight_active(struct apple_dcp *dcp);
bool dcp_backlight_level_known(struct apple_dcp *dcp);
int dcp_backlight_takeover(struct apple_dcp *dcp, u32 millinits);
int dcp_backlight_configure(struct apple_dcp *dcp, u32 maximum,
			    bool inherited_valid, u32 inherited,
			    bool default_valid, u32 default_nits,
			    void (*kick)(struct apple_dcp *dcp));
bool dcp_backlight_seed(struct apple_dcp *dcp, u32 nits);
int dcp_backlight_dpms(struct apple_dcp *dcp, bool on);
int dcp_panel_led_register(void);
void dcp_panel_led_unregister(void);
int dcp_backlight_prepare(struct apple_dcp *dcp, bool have_surface,
			  struct dcp_backlight_present *present);
bool dcp_backlight_complete(struct apple_dcp *dcp, u64 sequence, bool accepted);
bool dcp_backlight_pending(struct apple_dcp *dcp);
bool dcp_backlight_lit(struct apple_dcp *dcp);
bool dcp_backlight_resend(struct apple_dcp *dcp);
int dcp_backlight_try_resend(struct apple_dcp *dcp);
void dcp_backlight_reset_resend(struct apple_dcp *dcp);
int dcp_backlight_wake_lit(struct apple_dcp *dcp);
unsigned int dcp_backlight_retry_delay(struct apple_dcp *dcp);

#endif /* __APPLE_DCP_BACKLIGHT_H__ */
