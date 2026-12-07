/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Software camera indicator: pure state and policy.
 *
 * The kernel draws a small green dot on a swap layer that userspace cannot
 * address. It is best effort: the camera never waits on it and never
 * depends on it. It is NOT the secure indicator Apple's firmware draws
 * outside the OS: root who can run its own kernel defeats it.
 */
#ifndef DCP_INDICATOR_H
#define DCP_INDICATOR_H

#include <linux/types.h>
#include <linux/errno.h>
#ifndef DCP_IND_USERSPACE
#include <drm/drm_crtc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_plane.h>
#endif

enum dcp_ind_state {
	DCP_IND_OFF,
	/* Requested; no present carrying the dot has completed yet. */
	DCP_IND_PENDING,
	/* A present carrying the dot completed. */
	DCP_IND_LIT,
};

/*
 * The dot is sized in millimetres on the panel, not in pixels, so it looks the
 * same on every panel: about the size of the camera-in-use dot macOS draws,
 * inset from the top-right corner by enough to clear a rounded panel corner.
 */
#define DCP_IND_DOT_UM		2000
#define DCP_IND_INSET_UM	1000
/* Below this an antialiased circle no longer reads as a dot. */
#define DCP_IND_DOT_MIN		8
/*
 * The side of the surface, and of the buffer: the surface is the whole
 * framebuffer. It is larger than the dot, transparent around it, and larger
 * than the 32x32 DCP needs of a blended surface (see plane.c).
 */
#define DCP_IND_SURF		64
/*
 * A panel whose width is unknown: the dot and inset above at 9 pixels per
 * millimetre, the density of the internal panels the indicator is wired on
 * (8.6 to 10.0).
 */
#define DCP_IND_FALLBACK_DOT	18
#define DCP_IND_FALLBACK_INSET	9
/* Apple system green. */
#define DCP_IND_RGB		0x34c759

/*
 * Where the dot goes: a square surface of side pixels at (x, y) on the CRTC,
 * with the dot of diameter dot in its top-right corner. The surface reaches
 * left of and below the dot and is transparent there.
 */
struct dcp_ind_geometry {
	unsigned int dot;
	unsigned int side;
	unsigned int x, y;
};

/* Micrometres on a panel width_mm wide to pixels of a mode hdisplay wide, rounded. */
static inline unsigned int dcp_ind_um_to_px(unsigned int um, unsigned int hdisplay,
					    unsigned int width_mm)
{
	return (um * hdisplay + width_mm * 500) / (width_mm * 1000);
}

/*
 * The geometry for a mode hdisplay x vdisplay on a panel width_mm wide (0:
 * unknown). The pixels per millimetre are those of the mode, so a scaled mode
 * gets the same physical dot. -ERANGE: the mode cannot hold the surface.
 */
static inline int dcp_ind_geometry(unsigned int hdisplay, unsigned int vdisplay,
				   unsigned int width_mm, struct dcp_ind_geometry *g)
{
	unsigned int dot = DCP_IND_FALLBACK_DOT, inset = DCP_IND_FALLBACK_INSET;
	unsigned int side = DCP_IND_SURF;

	/* width-mm is at most 2550 mm (dcp-panel-adt.c), so this cannot overflow. */
	if (width_mm && width_mm <= 2550 && hdisplay <= 16384) {
		dot = dcp_ind_um_to_px(DCP_IND_DOT_UM, hdisplay, width_mm);
		inset = dcp_ind_um_to_px(DCP_IND_INSET_UM, hdisplay, width_mm);
	}
	if (dot < DCP_IND_DOT_MIN)
		dot = DCP_IND_DOT_MIN;
	if (dot > side)
		dot = side;
	if (side > hdisplay || side > vdisplay)
		return -ERANGE;
	/* DCP takes no surface that reaches off the screen. */
	if (inset > hdisplay - side)
		inset = hdisplay - side;
	if (inset > vdisplay - side)
		inset = vdisplay - side;
	g->dot = dot;
	g->side = side;
	g->x = hdisplay - inset - side;
	g->y = inset;
	return 0;
}

/*
 * Paint a side x side ARGB8888 buffer (pitch: side pixels): transparent but
 * for a dot of diameter dot in its top-right corner. The edge is antialiased:
 * each pixel's alpha is the share of 4x4 subsamples inside the circle.
 * Pre-multiplied blending takes the colour scaled by that alpha, coverage
 * blending the colour itself; either way a pixel outside the dot is 0,
 * transparent in both.
 */
static inline void dcp_ind_paint(uint32_t *px, unsigned int side, unsigned int dot,
				 bool premultiplied)
{
	/* In eighths of a pixel: subsamples sit at 1, 3, 5 and 7 in each pixel. */
	int cx = 8 * (int)side - 4 * (int)dot, cy = 4 * (int)dot, r = 4 * (int)dot;
	unsigned int x, y, i, j;

	for (y = 0; y < side; y++) {
		for (x = 0; x < side; x++) {
			unsigned int n = 0, a, c, rgb = 0;

			for (j = 0; j < 4; j++) {
				for (i = 0; i < 4; i++) {
					int dx = 8 * (int)x + 1 + 2 * (int)i - cx;
					int dy = 8 * (int)y + 1 + 2 * (int)j - cy;

					n += dx * dx + dy * dy <= r * r;
				}
			}
			a = (n * 255 + 8) / 16;
			for (c = 0; c < 24 && a; c += 8) {
				unsigned int v = (DCP_IND_RGB >> c) & 0xff;

				rgb |= (premultiplied ? (v * a + 127) / 255 : v) << c;
			}
			px[y * side + x] = a ? (uint32_t)a << 24 | rgb : 0;
		}
	}
}

struct dcp_indicator {
	enum dcp_ind_state state;
	/* Requested and not ended: it survives a DRM unbind, so the next bind shows it again. */
	bool wanted;
	/* A commit refused for a pending flip, and which one is being retried. */
	enum {
		DCP_IND_RETRY_NONE,
		DCP_IND_RETRY_ON,
		DCP_IND_RETRY_OFF,
	} retry;
};

/* One owner at a time: a second request cannot reset a running one. */
static inline int dcp_ind_begin(struct dcp_indicator *ind)
{
	if (ind->state != DCP_IND_OFF)
		return -EBUSY;
	ind->state = DCP_IND_PENDING;
	ind->wanted = true;
	/* This request puts the dot on again, so a retried off has no meaning. */
	ind->retry = DCP_IND_RETRY_NONE;
	return 0;
}

/* A completed present: the first one that carried the dot confirms it. */
static inline void dcp_ind_present_done(struct dcp_indicator *ind, bool dot_shown)
{
	if (ind->state == DCP_IND_PENDING && dot_shown)
		ind->state = DCP_IND_LIT;
}

/* The request is over: stopped, failed or withdrawn. An on retry has no request left. */
static inline void dcp_ind_end(struct dcp_indicator *ind)
{
	ind->state = DCP_IND_OFF;
	ind->wanted = false;
	ind->retry = DCP_IND_RETRY_NONE;
}

/* The plane is gone (DRM unbind) but the camera may still stream: keep the request. */
static inline void dcp_ind_suspend(struct dcp_indicator *ind)
{
	ind->state = DCP_IND_OFF;
	ind->retry = DCP_IND_RETRY_NONE;
}

struct dcp_ind_ops {
	int (*commit)(void *ctx, bool on, bool wait);
	void (*queue_retry)(void *ctx);
};

/* A pending flip gets one blocking commit from the work item. */
static inline int dcp_ind_commit(struct dcp_indicator *ind, bool on,
				 const struct dcp_ind_ops *ops, void *ctx, bool wait)
{
	int ret = ops->commit(ctx, on, wait);

	ind->retry = DCP_IND_RETRY_NONE;
	if (ret == -EBUSY && !wait) {
		ind->retry = on ? DCP_IND_RETRY_ON : DCP_IND_RETRY_OFF;
		ops->queue_retry(ctx);
		return 0;
	}
	if (ret == -ENODEV) {
		/* Nothing is lit, and the request (wanted) is kept. */
		ind->state = DCP_IND_OFF;
		return 0;
	}
	return ret;
}

static inline int dcp_ind_apply(struct dcp_indicator *ind, bool on,
				const struct dcp_ind_ops *ops, void *ctx)
{
	return dcp_ind_commit(ind, on, ops, ctx, false);
}

/* Do not poll or requeue if the blocking commit fails. */
static inline int dcp_ind_retry(struct dcp_indicator *ind, bool plane,
				const struct dcp_ind_ops *ops, void *ctx)
{
	if (!plane || ind->retry == DCP_IND_RETRY_NONE)
		return 0;
	return dcp_ind_commit(ind, ind->retry == DCP_IND_RETRY_ON, ops, ctx, true);
}

/*
 * The display came back (system resume) and the resume commit is done. The
 * reserved plane comes back dark: suspend disabled it, and the resume commit
 * that names the kernel's framebuffer is put back to that disabled state
 * (DCP_IND_PLANE_RESTORE). So the dot is OFF again and a kept request asks
 * anew. A lit plane here means a set(true) landed between the resume commit
 * and this call: its commit is already on the panel, and resetting its state
 * would make the new request an unchanged plane, no swap would follow, and the
 * watch would withdraw the dot.
 */
static inline void dcp_ind_display_resumed(struct dcp_indicator *ind, bool plane_dark)
{
	if (plane_dark)
		dcp_ind_suspend(ind);
}

/* Wanted but not on the panel: the next present after a rebind asks again. */
static inline bool dcp_ind_wants_resume(const struct dcp_indicator *ind)
{
	return ind->wanted && ind->state == DCP_IND_OFF;
}

/*
 * Non-H17 IOMFB templates do not retain a full per-present scanout snapshot:
 * track the indicator slot's presented and in-flight framebuffer pointers
 * alongside the indicator state.
 */
struct dcp_ind_slot {
	struct drm_framebuffer *presented;
	struct drm_framebuffer *pending;
};

/*
 * Prepare a non-H17 swap for the indicator slot. Returns true when the slot
 * was not touched by the commit, still holds a presented framebuffer, and the
 * indicator is no longer wanted, so the caller must emit a null-layer update.
 */
static inline bool dcp_ind_slot_prepare(struct dcp_ind_slot *slot,
					const struct dcp_indicator *ind,
					bool touched,
					struct drm_framebuffer *fb)
{
	if (touched) {
		slot->pending = fb;
		return false;
	}
	if (slot->presented && !ind->wanted) {
		slot->pending = NULL;
		return true;
	}
	slot->pending = slot->presented;
	return false;
}

/* Complete a non-H17 swap: promote the in-flight slot fb and return it. */
static inline struct drm_framebuffer *dcp_ind_slot_complete(struct dcp_ind_slot *slot)
{
	slot->presented = slot->pending;
	return slot->presented;
}

/* Roll back a rejected or timed-out non-H17 swap without changing presented. */
static inline void dcp_ind_slot_abort(struct dcp_ind_slot *slot)
{
	slot->pending = slot->presented;
}

/* Drop both presented and in-flight state (power-off, sleep, shutdown, release). */
static inline void dcp_ind_slot_reset(struct dcp_ind_slot *slot)
{
	slot->presented = NULL;
	slot->pending = NULL;
}

enum dcp_ind_plane_action {
	DCP_IND_PLANE_PASS,
	DCP_IND_PLANE_RESTORE,
	DCP_IND_PLANE_REJECT,
};

/*
 * The reserved plane belongs to the kernel. A commit that clears it (FB_ID=0
 * and CRTC_ID=0), as the console restore does for every plane, still succeeds
 * and the plane is put back to the state it had. Any other userspace change (a
 * client's own framebuffer, a move, a property) is refused with -EINVAL, so a
 * compositor sees it in its TEST_ONLY commit and falls back instead of having
 * its buffer silently dropped. Carried unchanged, or disabled with the CRTC it
 * sits on (DPMS off, suspend, shutdown), the plane is left alone. The kernel's
 * own framebuffer is not userspace: suspend saves it and resume commits it
 * back, and refusing that would fail the resume, so it is put back like a clear
 * (the display resuming then asks for the dot again).
 */
static inline enum dcp_ind_plane_action dcp_ind_plane_policy(bool reserved_plane,
							      bool kernel_commit, bool unchanged,
							      bool crtc_going_off, bool has_fb,
							      bool has_crtc, bool own_fb)
{
	if (!reserved_plane || kernel_commit || unchanged || crtc_going_off)
		return DCP_IND_PLANE_PASS;
	if ((!has_fb && !has_crtc) || (own_fb && has_fb))
		return DCP_IND_PLANE_RESTORE;
	return DCP_IND_PLANE_REJECT;
}

/*
 * Gathers what dcp_ind_plane_policy() needs from the plane states of a commit.
 * old_crtc_state is the new state of the CRTC the plane sat on, or NULL when the
 * commit does not touch it.
 */
static inline enum dcp_ind_plane_action
dcp_ind_plane_check(const struct drm_plane_state *old, const struct drm_plane_state *new,
		    const struct drm_crtc_state *old_crtc_state, bool kernel_commit,
		    const struct drm_framebuffer_funcs *own_fb_funcs)
{
	bool unchanged = new->fb == old->fb && new->crtc == old->crtc &&
			 new->crtc_x == old->crtc_x && new->crtc_y == old->crtc_y &&
			 new->crtc_w == old->crtc_w && new->crtc_h == old->crtc_h &&
			 new->src_x == old->src_x && new->src_y == old->src_y &&
			 new->src_w == old->src_w && new->src_h == old->src_h &&
			 new->alpha == old->alpha &&
			 new->pixel_blend_mode == old->pixel_blend_mode &&
			 new->rotation == old->rotation;
	bool going_off = !new->fb && !new->crtc && old_crtc_state && !old_crtc_state->active;

	return dcp_ind_plane_policy(true, kernel_commit, unchanged, going_off, new->fb,
				    new->crtc, new->fb && new->fb->funcs == own_fb_funcs);
}

#endif /* DCP_INDICATOR_H */
