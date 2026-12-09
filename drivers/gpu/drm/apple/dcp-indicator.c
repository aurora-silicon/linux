// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Software camera indicator: a kernel-owned swap layer on the internal panel.
 *
 * Firmware capture waits for the matching DCP present. Userspace has no
 * plane, property or ioctl for this layer. The gate is kernel-enforced and
 * protects against userspace with a trusted kernel.
 */
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>
#include <linux/soc/apple/display.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_lock.h>

#include "dcp.h"
#include "dcp-internal.h"
#include "dcp-indicator.h"
#include "dcp-privacy-render.h"
#include "plane.h"
#include "trace.h"

#define IND_PRESENT_TIMEOUT	msecs_to_jiffies(1000)
#define IND_FADE_INTERVAL	msecs_to_jiffies(24)

static void dcp_indicator_watch(struct work_struct *work);
static void dcp_indicator_fade(struct work_struct *work);
static void dcp_indicator_resume(struct work_struct *work);
static void dcp_indicator_retry(struct work_struct *work);

int dcp_indicator_probe(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	u32 surf;
	unsigned long top_surf = find_last_bit(dcp->iomfb_surfaces, SWAP_SURFACES);

	spin_lock_init(&ci->lock);
	mutex_init(&ci->ctl);
	init_waitqueue_head(&ci->presented);
	INIT_DELAYED_WORK(&ci->watch, dcp_indicator_watch);
	INIT_DELAYED_WORK(&ci->fade, dcp_indicator_fade);
	INIT_WORK(&ci->resume, dcp_indicator_resume);
	INIT_WORK(&ci->retry, dcp_indicator_retry);

	if (of_property_read_u32(dcp->dev->of_node, "apple,camera-indicator-surface", &surf))
		return 0;
	ci->described = true;
	/* The swap_done hook that confirms the indicator is on the non-H17G presents only. */
	if (dcp_camera_indicator_unsupported(&dcp->hw)) {
		dev_warn(dcp->dev, "no camera indicator: this DCP profile has no swap_done hook\n");
		return 0;
	}
	/* find_last_bit is the bitmap size when no userspace slot is enabled. */
	if (surf >= SWAP_SURFACES || (top_surf != SWAP_SURFACES && surf <= top_surf))
		return dev_err_probe(dcp->dev, -EINVAL,
				     "camera indicator surface %u is not free above surface %lu\n",
				     surf, top_surf);
	ci->surf = surf;
	ci->has_surf = true;
	return 0;
}

/*
 * From the DCP's component unbind, while the DCP and the drm_device are both
 * alive: a drmm action would run after the DCP's memory is gone. surf and
 * has_surf come from the device tree, so the next bind builds the plane again.
 * A request that is still wanted is kept: the first present after the next
 * bind asks for the indicator again.
 */
void dcp_indicator_release(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	/* Before the plane goes: the core may still ask this display to show. */
	if (ci->cp_registered) {
		capture_privacy_provider_unregister(&ci->cp);
		ci->cp_registered = false;
	}
	if (!ci->has_surf)
		return;
	scoped_guard(mutex, &ci->ctl) {
		spin_lock_irqsave(&ci->lock, flags);
		ci->plane = NULL;
		dcp_ind_slot_reset(&ci->slot);
		dcp_ind_suspend(&ci->state);
		spin_unlock_irqrestore(&ci->lock, flags);
	}
	/* No work can be queued once the plane has been cleared under lock. */
	cancel_delayed_work_sync(&ci->watch);
	cancel_delayed_work_sync(&ci->fade);
	cancel_work_sync(&ci->retry);
	cancel_work_sync(&ci->resume);
}

/* Its funcs name the kernel's own framebuffer; userspace cannot create one with them. */
const struct drm_framebuffer_funcs dcp_indicator_fb_funcs = {
	.destroy = drm_gem_fb_destroy,
	.create_handle = drm_gem_fb_create_handle,
};

void dcp_indicator_attach_plane(struct apple_dcp *dcp, struct drm_plane *plane)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	to_apple_plane(plane)->indicator = true;
	guard(mutex)(&ci->ctl);
	spin_lock_irqsave(&ci->lock, flags);
	ci->plane = plane;
	spin_unlock_irqrestore(&ci->lock, flags);
}

struct dcp_indicator_frame {
	/* drm_gem_fb_destroy() frees this allocation through fb. */
	struct drm_framebuffer fb;
	struct dcp_ind_presentation presentation;
	u16 mode_width, mode_height;
	u16 scanout_y;
	u16 x, y;
	unsigned int level;
	bool premultiplied;
};

static struct drm_framebuffer *
dcp_indicator_create_frame(struct drm_device *drm, const struct dcp_privacy_layout *g,
			   const struct drm_display_mode *phys, u16 scanout_y,
			   bool premultiplied, struct dcp_ind_presentation presentation,
			   unsigned int level)
{
	struct drm_mode_fb_cmd2 cmd = {
		.width = g->width,
		.height = g->height,
		.pixel_format = DRM_FORMAT_ARGB8888,
		.pitches[0] = ALIGN(g->width * sizeof(u32), 64),
	};
	struct drm_gem_dma_object *obj;
	struct dcp_indicator_frame *frame;
	unsigned int x, y, stride = cmd.pitches[0] / sizeof(u32);
	unsigned int intensity = DIV_ROUND_CLOSEST(level * 255, DCP_IND_FADE_LEVELS);
	u32 *px;
	int ret;

	obj = drm_gem_dma_create(drm, PAGE_ALIGN(cmd.pitches[0] * cmd.height));
	if (IS_ERR(obj))
		return ERR_CAST(obj);

	frame = kzalloc_obj(*frame);
	if (!frame) {
		drm_gem_object_put(&obj->base);
		return ERR_PTR(-ENOMEM);
	}
	frame->mode_width = phys->hdisplay;
	frame->mode_height = phys->vdisplay;
	frame->scanout_y = scanout_y;
	frame->presentation = presentation;
	frame->x = g->x;
	frame->y = g->y;
	frame->level = level;
	frame->premultiplied = premultiplied;

	px = obj->vaddr;
	for (y = 0; y < cmd.height; y++)
		for (x = 0; x < cmd.width; x++)
			px[y * stride + x] =
				dcp_privacy_pixel(g, presentation.mask, x, y, intensity,
						  premultiplied);

	drm_helper_mode_fill_fb_struct(drm, &frame->fb,
				       drm_get_format_info(drm, cmd.pixel_format, cmd.modifier[0]),
				       &cmd);
	frame->fb.obj[0] = &obj->base;
	ret = drm_framebuffer_init(drm, &frame->fb, &dcp_indicator_fb_funcs);
	if (ret) {
		drm_gem_object_put(&obj->base);
		kfree(frame);
		return ERR_PTR(ret);
	}
	drm_framebuffer_unregister_private(&frame->fb);
	return &frame->fb;
}

/*
 * Allocate a distinct immutable framebuffer for a new geometry. The old
 * plane state and the in-flight swap keep their references. This can also
 * run in a compositor atomic check, with the plane lock already held, so
 * no indicator ctl lock may be taken here.
 */
int dcp_indicator_check_plane(struct apple_dcp *dcp, struct drm_plane_state *ps,
			      const struct drm_crtc_state *cs, bool start)
{
	const struct drm_display_mode *phys = dcp_crtc_phys_mode(cs);
	const struct dcp_panel_cutout *dt = &dcp->cutout;
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct dcp_ind_presentation request;
	struct dcp_privacy_rect aperture, *cutout = NULL;
	struct dcp_privacy_layout g;
	struct drm_framebuffer *fb = ps->fb;
	struct dcp_indicator_frame *frame = NULL;
	unsigned int level;
	u32 rows = dcp->notch_rows;
	u32 panel_rows = READ_ONCE(dcp->notch_panel_rows);
	u32 scanout_y;
	bool premultiplied = ps->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI;

	ps->visible = false;
	if (!cs->active || (!fb && !start))
		return 0;
	scoped_guard(spinlock_irqsave, &ci->lock) {
		request = ci->state.request;
		level = ci->state.level;
	}
	if (!request.mask)
		return 0;

	scanout_y = dcp->notch_height;
	if (!scanout_y)
		scanout_y = dcp_notch_offset(phys, panel_rows ?: dt->panel_height, rows);

	if (dt->width && dt->panel_width == phys->hdisplay &&
	    dt->panel_height == phys->vdisplay + scanout_y) {
		aperture = (struct dcp_privacy_rect){
			.x = dt->x, .y = dt->y,
			.width = dt->width, .height = dt->height,
			.top_radius = dt->top_radius, .bottom_radius = dt->bottom_radius,
		};
		cutout = &aperture;
	}
	if (fb) {
		if (fb->funcs != &dcp_indicator_fb_funcs)
			return -EINVAL;
		frame = container_of(fb, struct dcp_indicator_frame, fb);
	}
	if (frame && frame->mode_width == phys->hdisplay && frame->mode_height == phys->vdisplay &&
	    frame->scanout_y == scanout_y && frame->premultiplied == premultiplied &&
	    frame->level == level && dcp_ind_same_presentation(frame->presentation, request))
		goto place;
	if (!dcp_privacy_layout(phys->hdisplay, phys->vdisplay, scanout_y, rows, cutout, &g))
		return start ? -ERANGE : 0;

	fb = dcp_indicator_create_frame(ps->plane->dev, &g, phys, scanout_y,
					premultiplied, request, level);
	if (IS_ERR(fb))
		return start ? PTR_ERR(fb) : 0;

	drm_atomic_set_fb_for_plane(ps, fb);
	drm_framebuffer_put(fb);
	frame = container_of(fb, struct dcp_indicator_frame, fb);
place:
	ps->src_x = 0;
	ps->src_y = 0;
	ps->src_w = fb->width << 16;
	ps->src_h = fb->height << 16;
	ps->crtc_x = frame->x;
	ps->crtc_y = frame->y;
	ps->crtc_w = fb->width;
	ps->crtc_h = fb->height;
	drm_rect_init(&ps->src, 0, 0, ps->src_w, ps->src_h);
	drm_rect_init(&ps->dst, frame->x, frame->y, fb->width, fb->height);
	ps->visible = true;
	return 0;
}

/* The atomic state the kernel itself commits: the camera outline, or nothing. */
static int dcp_indicator_commit(struct apple_dcp *dcp, bool on, bool wait)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct drm_crtc *crtc;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_commit *state;
	struct drm_plane_state *ps;
	struct drm_crtc_state *cs;
	int ret;

	if (!dcp->crtc || !ci->plane)
		return -ENODEV;
	crtc = &dcp->crtc->base;

	state = drm_atomic_commit_alloc(crtc->dev);
	if (!state)
		return -ENOMEM;
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
retry:
	cs = drm_atomic_get_crtc_state(state, crtc);
	if (IS_ERR(cs)) {
		ret = PTR_ERR(cs);
		goto out;
	}
	ps = drm_atomic_get_plane_state(state, ci->plane);
	if (IS_ERR(ps)) {
		ret = PTR_ERR(ps);
		goto out;
	}
	/*
	 * A swap that carries only the indicator plane has no primary surface, and the H17P
	 * firmware path drops it (backlight prepare -ENODATA), so an off commit never
	 * reached the panel. Re-present the CRTC's other planes with every indicator swap.
	 */
	ret = drm_atomic_add_affected_planes(state, crtc);
	if (ret)
		goto out;
	if (on) {
		if (!cs->active) {
			ret = -ENODEV;
			goto out;
		}
		ret = drm_atomic_set_crtc_for_plane(ps, crtc);
		if (ret)
			goto out;
		ret = dcp_indicator_check_plane(dcp, ps, cs, true);
		if (ret)
			goto out;
	} else {
		ret = drm_atomic_set_crtc_for_plane(ps, NULL);
		if (ret)
			goto out;
		drm_atomic_set_fb_for_plane(ps, NULL);
	}
	WRITE_ONCE(to_apple_plane(ci->plane)->indicator_commit, state);
	ret = wait ? drm_atomic_commit(state) : drm_atomic_nonblocking_commit(state);
	WRITE_ONCE(to_apple_plane(ci->plane)->indicator_commit, NULL);
out:
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}
	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

static void dcp_indicator_end(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	spin_lock_irqsave(&ci->lock, flags);
	dcp_ind_end(&ci->state);
	spin_unlock_irqrestore(&ci->lock, flags);
}

static int dcp_indicator_do_commit(void *ctx, bool on, bool wait)
{
	return dcp_indicator_commit(ctx, on, wait);
}

static void dcp_indicator_queue_retry(void *ctx)
{
	struct apple_dcp *dcp = ctx;

	schedule_work(&dcp->camera_ind.retry);
}

static const struct dcp_ind_ops dcp_indicator_ops = {
	.commit = dcp_indicator_do_commit,
	.queue_retry = dcp_indicator_queue_retry,
};

/* ctl held. A pending flip defers removal to the blocking work item. */
static void dcp_indicator_off(struct apple_dcp *dcp)
{
	int ret = dcp_ind_apply(&dcp->camera_ind.state, false, &dcp_indicator_ops, dcp);

	if (ret)
		dev_warn(dcp->dev, "camera indicator off commit failed: %d\n", ret);
}

static void dcp_indicator_fade(struct work_struct *work)
{
	struct dcp_camera_indicator *ci =
		container_of(work, struct dcp_camera_indicator, fade.work);
	struct apple_dcp *dcp = container_of(ci, struct apple_dcp, camera_ind);
	bool on, more, fading_out;
	int ret;

	guard(mutex)(&ci->ctl);
	if (!ci->plane)
		return;
	scoped_guard(spinlock_irqsave, &ci->lock) {
		fading_out = ci->state.fade == DCP_IND_FADE_OUT;
		if (!dcp_ind_advance_fade(&ci->state))
			return;
		on = ci->state.request.mask;
		more = ci->state.fade != DCP_IND_FADE_NONE;
	}

	/* Wait for this step before scheduling another swap. */
	ret = dcp_indicator_commit(dcp, on, true);
	if (ret) {
		scoped_guard(spinlock_irqsave, &ci->lock) {
			if (fading_out) {
				dcp_ind_end(&ci->state);
			} else if (ret == -ENODEV) {
				dcp_ind_suspend(&ci->state);
			} else {
				/* Keep the active colour and let a later swap use full light. */
				ci->state.level = DCP_IND_FADE_LEVELS;
				ci->state.fade = DCP_IND_FADE_NONE;
			}
		}
		if (fading_out && ret != -ENODEV)
			dcp_indicator_off(dcp);
		return;
	}
	if (more)
		queue_delayed_work(system_percpu_wq, &ci->fade, IND_FADE_INTERVAL);
}

static void dcp_indicator_retry(struct work_struct *work)
{
	struct dcp_camera_indicator *ci =
		container_of(work, struct dcp_camera_indicator, retry);
	struct apple_dcp *dcp = container_of(ci, struct apple_dcp, camera_ind);
	int ret;

	guard(mutex)(&ci->ctl);
	ret = dcp_ind_retry(&ci->state, ci->plane, &dcp_indicator_ops, dcp);
	if (ret) {
		dev_warn(dcp->dev, "camera indicator commit failed: %d\n", ret);
		dcp_indicator_end(dcp);
	}
}

/*
 * One second after a request, an indicator that no present has carried to the
 * panel is withdrawn. The capture gate shares this deadline.
 */
static void dcp_indicator_watch(struct work_struct *work)
{
	struct dcp_camera_indicator *ci =
		container_of(work, struct dcp_camera_indicator, watch.work);
	struct apple_dcp *dcp = container_of(ci, struct apple_dcp, camera_ind);
	unsigned long flags;
	bool pending;

	guard(mutex)(&ci->ctl);
	/* Armed for an earlier request that was stopped and asked for again: the newer watch decides. */
	if (time_before(jiffies, ci->deadline))
		return;
	spin_lock_irqsave(&ci->lock, flags);
	pending = ci->state.state == DCP_IND_PENDING;
	spin_unlock_irqrestore(&ci->lock, flags);
	/* A failed mix transition must leave the running streams' layer alone. */
	if (!pending || ci->active_mask)
		return;

	dev_warn(dcp->dev, "camera indicator not presented within %u ms, withdrawn\n",
		 jiffies_to_msecs(IND_PRESENT_TIMEOUT));
	dcp_indicator_end(dcp);
	dcp_indicator_off(dcp);
}

/* ctl held. Commits the indicator and arms the watch that withdraws it if no present carries it. */
static int dcp_indicator_request(struct apple_dcp *dcp, unsigned int mask)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&ci->lock, flags);
	ret = dcp_ind_begin(&ci->state, mask);
	if (!ret)
		trace_dcp_capture_indicator(dcp, ci->state.request.generation, mask, false);
	spin_unlock_irqrestore(&ci->lock, flags);
	if (ret)
		return ret;

	/* A refused commit changed nothing on the plane, so there is no indicator to take off. */
	ret = dcp_ind_apply(&ci->state, true, &dcp_indicator_ops, dcp);
	if (ret) {
		dcp_indicator_end(dcp);
		return ret;
	}
	/* A panel that was not ready kept the request: the display resuming asks again. */
	spin_lock_irqsave(&ci->lock, flags);
	ret = dcp_ind_wants_resume(&ci->state);
	spin_unlock_irqrestore(&ci->lock, flags);
	if (ret) {
		dev_dbg(dcp->dev, "camera indicator kept: the panel is not ready\n");
		return 0;
	}
	ci->deadline = jiffies + IND_PRESENT_TIMEOUT;
	mod_delayed_work(system_percpu_wq, &ci->watch, IND_PRESENT_TIMEOUT);
	return 0;
}

/*
 * The display resumed and the resume commit is done: the plane came back dark,
 * so the indicator is OFF now and a request that still stands is asked for again.
 * A lit plane is a set(true) that landed after the resume commit; it is left
 * alone (see dcp_ind_display_resumed).
 * ctl and the plane lock are taken in the order dcp_indicator_commit takes them,
 * so a request cannot land between reading the plane and resetting the state.
 */
void dcp_indicator_display_resumed(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci;
	unsigned long flags;
	bool dark;

	/* A CRTC whose DCP is not bound has no drvdata. */
	if (!dcp)
		return;
	ci = &dcp->camera_ind;
	if (!ci->has_surf)
		return;
	guard(mutex)(&ci->ctl);
	if (!ci->plane)
		return;
	drm_modeset_lock(&ci->plane->mutex, NULL);
	dark = !ci->plane->state || !ci->plane->state->visible;
	drm_modeset_unlock(&ci->plane->mutex);
	spin_lock_irqsave(&ci->lock, flags);
	dcp_ind_display_resumed(&ci->state, dark);
	if (ci->plane && dcp_ind_wants_resume(&ci->state))
		schedule_work(&ci->resume);
	spin_unlock_irqrestore(&ci->lock, flags);
}

/* After a DRM rebind: the camera still streams, so the indicator is asked for again. */
static void dcp_indicator_resume(struct work_struct *work)
{
	struct dcp_camera_indicator *ci =
		container_of(work, struct dcp_camera_indicator, resume);
	struct apple_dcp *dcp = container_of(ci, struct apple_dcp, camera_ind);
	unsigned long flags;
	unsigned int mask = 0;
	int ret;

	guard(mutex)(&ci->ctl);
	spin_lock_irqsave(&ci->lock, flags);
	if (ci->plane && dcp_ind_wants_resume(&ci->state))
		mask = ci->state.request.mask;
	spin_unlock_irqrestore(&ci->lock, flags);
	if (!mask)
		return;
	ret = dcp_indicator_request(dcp, mask);
	if (ret)
		dev_warn(dcp->dev, "camera indicator not restored after a display rebind: %d\n", ret);
}

/* ctl held. On stop, a pending flip defers removal to the work item. */
static void dcp_indicator_stop(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	bool fading;

	cancel_delayed_work(&ci->watch);
	scoped_guard(spinlock_irqsave, &ci->lock)
		fading = dcp_ind_stop(&ci->state);
	if (fading && ci->plane)
		queue_delayed_work(system_percpu_wq, &ci->fade, IND_FADE_INTERVAL);
	else if (ci->plane)
		dcp_indicator_off(dcp);
}

/*
 * Whether a CRTC of this DRM device other than @own is enabled. Takes each
 * CRTC lock in turn, after ctl as dcp_indicator_commit() does.
 */
static bool dcp_other_display_lit(struct drm_device *drm, struct drm_crtc *own)
{
	struct drm_crtc *crtc;
	bool lit = false;

	drm_for_each_crtc(crtc, drm) {
		if (crtc == own)
			continue;
		drm_modeset_lock(&crtc->mutex, NULL);
		lit = crtc->state && crtc->state->active;
		drm_modeset_unlock(&crtc->mutex);
		if (lit)
			break;
	}
	return lit;
}

/* ---- capture privacy provider ---- */

static struct apple_dcp *dcp_from_cp(struct capture_privacy_provider *p)
{
	return container_of(p, struct apple_dcp, camera_ind.cp);
}

/*
 * The core asks for @kinds as its presentation @gen. Every call is a new
 * request, even for the mask already shown: the core re-arms after a relight
 * and needs a present that happened after it. Returns -ENODEV while the panel
 * is off; the request is kept and drawn in the first frame when it lights.
 */
static int dcp_cp_show(struct capture_privacy_provider *p, u32 kinds, u64 gen,
		       enum capture_privacy_style style)
{
	struct apple_dcp *dcp = dcp_from_cp(p);
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;
	bool off;
	int ret;

	guard(mutex)(&ci->ctl);
	if (!kinds) {
		scoped_guard(spinlock_irqsave, &ci->lock)
			ci->cp_gen = gen;
		cancel_delayed_work(&ci->watch);
		dcp_indicator_stop(dcp);
		return 0;
	}
	if (!ci->plane)
		return -ENODEV;

	spin_lock_irqsave(&ci->lock, flags);
	ret = dcp_ind_show(&ci->state, kinds);
	if (!ret) {
		ci->cp_gen = gen;
		trace_dcp_capture_indicator(dcp, ci->state.request.generation, kinds, false);
	}
	spin_unlock_irqrestore(&ci->lock, flags);
	if (ret)
		return ret;

	ret = dcp_ind_apply(&ci->state, true, &dcp_indicator_ops, dcp);
	if (ret) {
		dcp_indicator_end(dcp);
		return ret;
	}
	scoped_guard(spinlock_irqsave, &ci->lock)
		off = dcp_ind_wants_resume(&ci->state);
	return off ? -ENODEV : 0;
}

static bool dcp_cp_other_output_lit(struct capture_privacy_provider *p)
{
	struct apple_dcp *dcp = dcp_from_cp(p);
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct drm_crtc *own = dcp->crtc ? &dcp->crtc->base : NULL;

	guard(mutex)(&ci->ctl);
	return ci->plane && dcp_other_display_lit(ci->plane->dev, own);
}

static const struct capture_privacy_provider_ops dcp_cp_ops = {
	.show = dcp_cp_show,
	.other_output_lit = dcp_cp_other_output_lit,
};

/*
 * From the DRM bind, once the indicator plane exists. A display the DT wires
 * capture devices to registers even when its firmware profile cannot report
 * presents (H17G): strict mode then refuses those captures for that reason,
 * instead of for a missing display.
 */
void dcp_indicator_bind(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	int ret;

	if (!ci->described || ci->cp_registered)
		return;
	/* Without the CRTC every capture this display serves would be refused. */
	if (WARN(!dcp->crtc, "%s: capture indicator bound before its CRTC\n", dev_name(dcp->dev)))
		return;
	ci->cp.panel = of_fwnode_handle(dcp->dev->of_node);
	ci->cp.ops = &dcp_cp_ops;
	ci->cp.caps = ci->has_surf ? CAPTURE_PRIVACY_CAP_CONFIRM : 0;
	ret = capture_privacy_provider_register(&ci->cp);
	if (ret) {
		dev_warn(dcp->dev, "capture privacy provider not registered: %d\n", ret);
		return;
	}
	ci->cp_registered = true;
}

/* CRTC enable/disable: every relight re-arms the running captures in the core. */
void dcp_indicator_crtc_lit(struct apple_dcp *dcp, bool lit)
{
	struct dcp_camera_indicator *ci;

	if (!dcp)
		return;
	ci = &dcp->camera_ind;
	if (!ci->cp_registered)
		return;
	if (lit)
		capture_privacy_output_ready(&ci->cp);
	else
		capture_privacy_output_lost(&ci->cp);
}

/*
 * The capture API of the first indicator series, kept until its users call
 * the capture privacy core themselves. One handle per display and kind.
 */
struct dcp_compat_handle {
	struct device_node *np;
	unsigned int bit;
	struct capture_privacy_handle *h;
};

static DEFINE_MUTEX(dcp_compat_lock);
static struct dcp_compat_handle dcp_compat[8];

static struct dcp_compat_handle *dcp_compat_find(struct device_node *np, unsigned int bit)
{
	struct dcp_compat_handle *free = NULL;
	unsigned int i;

	lockdep_assert_held(&dcp_compat_lock);
	for (i = 0; i < ARRAY_SIZE(dcp_compat); i++) {
		if (dcp_compat[i].h && dcp_compat[i].np == np && dcp_compat[i].bit == bit)
			return &dcp_compat[i];
		if (!dcp_compat[i].h && !free)
			free = &dcp_compat[i];
	}
	return free;
}

static int dcp_capture_set(struct device *dev, enum apple_dcp_capture_kind kind, bool on,
			   bool desktop_ok)
{
	struct capture_privacy_handle *h;
	struct dcp_compat_handle *slot;
	enum capture_privacy_cover cover;
	unsigned int bit;

	switch (kind) {
	case APPLE_DCP_CAPTURE_CAMERA:
		bit = CAPTURE_PRIVACY_CAMERA;
		break;
	case APPLE_DCP_CAPTURE_HQ_MIC:
		bit = CAPTURE_PRIVACY_MIC;
		break;
	case APPLE_DCP_CAPTURE_LP_MIC:
		bit = CAPTURE_PRIVACY_MIC_RAW;
		break;
	default:
		return -EINVAL;
	}

	guard(mutex)(&dcp_compat_lock);
	slot = dcp_compat_find(dev->of_node, bit);
	if (!on) {
		if (slot && slot->h) {
			capture_privacy_release(slot->h);
			*slot = (struct dcp_compat_handle){};
		}
		return 0;
	}
	if (!slot)
		return -ENOSPC;
	if (slot->h)
		return -EBUSY;

	h = capture_privacy_acquire(dev, of_fwnode_handle(dev->of_node), bit, NULL, NULL);
	if (IS_ERR(h)) {
		/* The microphones of the first series knew no unsupported display. */
		if (PTR_ERR(h) == -EOPNOTSUPP && kind != APPLE_DCP_CAPTURE_CAMERA)
			return -ENODEV;
		return PTR_ERR(h);
	}
	cover = capture_privacy_cover(h);
	if (cover == CAPTURE_PRIVACY_COVER_DESKTOP && !desktop_ok) {
		capture_privacy_release(h);
		return -ENODEV;
	}
	*slot = (struct dcp_compat_handle){ .np = dev->of_node, .bit = bit, .h = h };
	return cover == CAPTURE_PRIVACY_COVER_DESKTOP ? APPLE_DCP_CAPTURE_PANEL_OFF : 0;
}

/*
 * Old contract: @on admits only once the internal panel confirmed the
 * indicator (0) and refuses with -ENODEV while that panel is off.
 */
int apple_dcp_capture_indicator_set(struct device *dev, enum apple_dcp_capture_kind kind,
				   bool on)
{
	return dcp_capture_set(dev, kind, on, false);
}
EXPORT_SYMBOL_GPL(apple_dcp_capture_indicator_set);

/*
 * Admit a new capture; stop it with apple_dcp_capture_indicator_set(..., false).
 * Returns 0 once the internal panel confirmed the indicator, or
 * APPLE_DCP_CAPTURE_PANEL_OFF when the capture privacy core admitted it for
 * the desktop with the internal panel off. Errors as the core's admission.
 */
int apple_dcp_capture_start(struct device *dev, enum apple_dcp_capture_kind kind)
{
	return dcp_capture_set(dev, kind, true, true);
}
EXPORT_SYMBOL_GPL(apple_dcp_capture_start);

static struct dcp_ind_presentation dcp_indicator_frame_presentation(struct drm_framebuffer *fb)
{
	if (!fb || fb->funcs != &dcp_indicator_fb_funcs)
		return (struct dcp_ind_presentation){};
	return container_of(fb, struct dcp_indicator_frame, fb)->presentation;
}

static void dcp_indicator_swap_done_locked(struct apple_dcp *dcp,
					   struct dcp_ind_presentation shown)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	bool pending = ci->state.state == DCP_IND_PENDING;

	if (!ci->plane)
		return;
	dcp_ind_present_done(&ci->state, shown);
	if (pending && ci->state.state == DCP_IND_LIT) {
		trace_dcp_capture_indicator(dcp, shown.generation, shown.mask, true);
		if (ci->cp_registered)
			capture_privacy_presented(&ci->cp, ci->cp_gen);
		wake_up_all(&ci->presented);
		if (ci->state.fade == DCP_IND_FADE_IN)
			queue_delayed_work(system_percpu_wq, &ci->fade, IND_FADE_INTERVAL);
	}
	/* Release clears the plane under this lock before cancelling queued work. */
	if (dcp_ind_wants_resume(&ci->state))
		schedule_work(&ci->resume);
}

/* A completed present: the first one that carried the indicator confirms it. */
void dcp_indicator_swap_done(struct apple_dcp *dcp, struct drm_framebuffer *slot_fb)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	if (!ci->has_surf)
		return;
	spin_lock_irqsave(&ci->lock, flags);
	dcp_indicator_swap_done_locked(dcp, dcp_indicator_frame_presentation(slot_fb));
	spin_unlock_irqrestore(&ci->lock, flags);
}

bool dcp_indicator_swap_prepare(struct apple_dcp *dcp, bool touched,
				struct drm_framebuffer *slot_fb)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;
	bool force_clear;

	if (!ci->has_surf)
		return false;
	spin_lock_irqsave(&ci->lock, flags);
	force_clear = dcp_ind_slot_prepare(&ci->slot, &ci->state, touched,
					   dcp_indicator_frame_presentation(slot_fb));
	spin_unlock_irqrestore(&ci->lock, flags);
	return force_clear;
}

void dcp_indicator_swap_complete(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	if (!ci->has_surf)
		return;
	spin_lock_irqsave(&ci->lock, flags);
	dcp_indicator_swap_done_locked(dcp, dcp_ind_slot_complete(&ci->slot));
	spin_unlock_irqrestore(&ci->lock, flags);
}

void dcp_indicator_swap_abort(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	if (!ci->has_surf)
		return;
	spin_lock_irqsave(&ci->lock, flags);
	dcp_ind_slot_abort(&ci->slot);
	spin_unlock_irqrestore(&ci->lock, flags);
}

void dcp_indicator_swap_reset(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	if (!ci->has_surf)
		return;
	spin_lock_irqsave(&ci->lock, flags);
	dcp_ind_slot_reset(&ci->slot);
	spin_unlock_irqrestore(&ci->lock, flags);
}
