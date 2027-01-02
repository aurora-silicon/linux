// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Capture indicator: a kernel-owned swap surface on the internal panel.
 *
 * The capture privacy core (drivers/misc/capture_privacy.c) decides which
 * captures run; this display is its provider. The indicator is not a DRM
 * plane. The driver draws it into an immutable buffer of its own and every
 * swap of the CRTC fills a reserved swap slot with it, whatever the
 * compositor commits, so no userspace commit can drop, move or cover it.
 * A completed swap that carried an image reports that image's request to
 * the core, which admits a capture only then.
 *
 * The gate protects against userspace with a trusted kernel. It is not the
 * hardware-composited secure layer some Apple devices have.
 */
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <linux/soc/apple/display.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_lock.h>

#include <kunit/static_stub.h>

#include "dcp.h"
#include "dcp-internal.h"
#include "dcp-indicator.h"
#include "dcp-privacy-render.h"
#include "plane.h"
#include "trace.h"

/*
 * The swap's surface id for the indicator slot. Planes use their DRM object
 * id, which the DRM core allocates from 1 upwards: this one is far above any.
 */
#define DCP_INDICATOR_SURFACE_ID	0xfffe

static_assert(DCP_IND_STYLE_AUTO == CAPTURE_PRIVACY_STYLE_AUTO);
static_assert(DCP_IND_STYLE_OUTLINE == CAPTURE_PRIVACY_STYLE_OUTLINE);
static_assert(DCP_IND_STYLE_DOT == CAPTURE_PRIVACY_STYLE_DOT);
static_assert(DCP_PRIVACY_CAMERA == CAPTURE_PRIVACY_CAMERA);
static_assert(DCP_PRIVACY_HQ_MIC == CAPTURE_PRIVACY_MIC);
static_assert(DCP_PRIVACY_RAW_MIC == CAPTURE_PRIVACY_MIC_RAW);
static_assert(DCP_IND_MASK_CAMERA == CAPTURE_PRIVACY_CAMERA);
static_assert(DCP_IND_MASK_MIC == (CAPTURE_PRIVACY_MIC | CAPTURE_PRIVACY_MIC_RAW));
static_assert(DCP_PRIVACY_MIN_DOT_PT == CAPTURE_PRIVACY_MIN_DOT_PT);
static_assert(DCP_PRIVACY_MAX_DOT_PT == CAPTURE_PRIVACY_MAX_DOT_PT);
static_assert(DCP_PRIVACY_MIN_SPRITE_DIM == CAPTURE_PRIVACY_MIN_SPRITE_DIM);
static_assert(DCP_PRIVACY_MAX_SPRITE_WIDTH == CAPTURE_PRIVACY_MAX_SPRITE_WIDTH);
static_assert(DCP_PRIVACY_MAX_SPRITE_HEIGHT == CAPTURE_PRIVACY_MAX_SPRITE_HEIGHT);

static void dcp_indicator_kick(struct work_struct *work);
static void dcp_indicator_notify(struct work_struct *work);
static enum dcp_ind_panel dcp_indicator_panel(const struct apple_dcp *dcp);

/* Its funcs mark the kernel's own images; no userspace framebuffer has them. */
static const struct drm_framebuffer_funcs dcp_indicator_fb_funcs = {
	.destroy = drm_gem_fb_destroy,
};

static struct dcp_indicator_frame *dcp_indicator_frame_of(struct drm_framebuffer *fb)
{
	if (!fb || fb->funcs != &dcp_indicator_fb_funcs)
		return NULL;
	return container_of(fb, struct dcp_indicator_frame, fb);
}

void dcp_indicator_frame_put(struct dcp_indicator_frame *frame)
{
	if (frame)
		drm_framebuffer_put(&frame->fb);
}

static struct dcp_indicator_frame *dcp_indicator_frame_get(struct dcp_indicator_frame *frame)
{
	if (frame)
		drm_framebuffer_get(&frame->fb);
	return frame;
}

/*
 * Called right after every allocation of a DCP (the pipe, iBoot and failsafe
 * probes; the M4 backend hangs off one of those), before any probe path can
 * return early: the CRTC hooks and unbind take this state on every DCP.
 */
void dcp_indicator_init(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;

	spin_lock_init(&ci->lock);
	mutex_init(&ci->build);
	mutex_init(&ci->notify_lock);
	INIT_WORK(&ci->kick, dcp_indicator_kick);
	INIT_WORK(&ci->notify, dcp_indicator_notify);
}

int dcp_indicator_probe(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long top_surf = find_last_bit(dcp->iomfb_surfaces, SWAP_SURFACES);
	u32 surf;

	if (of_property_read_u32(dcp->dev->of_node, "apple,camera-indicator-surface", &surf))
		return 0;
	ci->described = true;
	/* find_last_bit is the bitmap size when no userspace slot is enabled. */
	if (surf >= SWAP_SURFACES || (top_surf != SWAP_SURFACES && surf <= top_surf))
		return dev_err_probe(dcp->dev, -EINVAL,
				     "camera indicator surface %u is not free above surface %lu\n",
				     surf, top_surf);
	ci->surf = surf;
	ci->has_surf = true;
	return 0;
}

/* Drop every image this display holds. The H17 scanout snapshots hold their own. */
static void dcp_indicator_drop_frames(struct dcp_camera_indicator *ci)
{
	struct dcp_indicator_frame *cur, *pending, *presented;
	unsigned long flags;

	spin_lock_irqsave(&ci->lock, flags);
	cur = ci->cur;
	pending = ci->pending;
	presented = ci->presented;
	ci->cur = ci->pending = ci->presented = NULL;
	spin_unlock_irqrestore(&ci->lock, flags);
	dcp_indicator_frame_put(cur);
	dcp_indicator_frame_put(pending);
	dcp_indicator_frame_put(presented);
}

static void dcp_indicator_publish(struct apple_dcp *dcp,
				  const struct dcp_indicator_frame *frame)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct dcp_ind_visible vis = {};
	unsigned long flags;

	if (frame)
		vis = dcp_ind_visible_from_frame_ex(frame->shown.mask, frame->used_dot,
						    frame->used_custom,
						    dcp_indicator_panel(dcp),
						    frame->geometry.scanout_y,
						    frame->vis.x, frame->vis.y,
						    frame->vis.w, frame->vis.h);
	spin_lock_irqsave(&ci->lock, flags);
	if (ci->bound && !dcp_ind_visible_equal(ci->visible, vis)) {
		ci->visible = vis;
		schedule_work(&ci->notify);
	}
	spin_unlock_irqrestore(&ci->lock, flags);
}

static void dcp_indicator_notify(struct work_struct *work)
{
	struct dcp_camera_indicator *ci = container_of(work, struct dcp_camera_indicator, notify);
	struct dcp_ind_visible vis;
	char env_buf[96];
	char *envp[2] = { env_buf, NULL };
	unsigned long flags;

	spin_lock_irqsave(&ci->lock, flags);
	vis = ci->visible;
	spin_unlock_irqrestore(&ci->lock, flags);

	snprintf(env_buf, sizeof(env_buf), "CAPTURE_INDICATOR=%s %u %u %u %u %s",
		 dcp_ind_visible_state_name(vis.state),
		 vis.x, vis.y, vis.width, vis.height,
		 dcp_ind_visible_style_name(vis.style));

	guard(mutex)(&ci->notify_lock);
	if (!ci->kdev)
		return;
	sysfs_notify(&ci->kdev->kobj, NULL, "capture_indicator");
	kobject_uevent_env(&ci->kdev->kobj, KOBJ_CHANGE, envp);
}

void dcp_indicator_connector_register(struct apple_dcp *dcp, struct device *kdev)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;

	guard(mutex)(&ci->notify_lock);
	ci->kdev = kdev;
}

void dcp_indicator_connector_unregister(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;

	scoped_guard(mutex, &ci->notify_lock)
		ci->kdev = NULL;
	cancel_work_sync(&ci->notify);
}

ssize_t dcp_indicator_sysfs_show(struct apple_dcp *dcp, char *buf)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct dcp_ind_visible vis;
	unsigned long flags;

	spin_lock_irqsave(&ci->lock, flags);
	vis = ci->visible;
	spin_unlock_irqrestore(&ci->lock, flags);

	return sysfs_emit(buf, "%s %u %u %u %u %s\n",
			  dcp_ind_visible_state_name(vis.state),
			  vis.x, vis.y, vis.width, vis.height,
			  dcp_ind_visible_style_name(vis.style));
}

static void dcp_indicator_notify_ready(struct capture_privacy_provider *cp)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_indicator_notify_ready, cp);

	capture_privacy_output_ready(cp);
}

static void dcp_indicator_notify_lost(struct capture_privacy_provider *cp)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_indicator_notify_lost, cp);

	capture_privacy_output_lost(cp);
}

/*
 * From the DCP's component unbind, while the DCP and the drm_device are both
 * alive. The provider goes first, so the core asks nothing of a display that
 * is going away; captures it admitted are handled by the core's panel-off
 * policy, and the next bind registers again and re-arms them.
 */
void dcp_indicator_release(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct capture_privacy_theme *old_theme;
	unsigned long flags;
	bool unregister;

	spin_lock_irqsave(&ci->lock, flags);
	unregister = ci->cp_registered;
	ci->cp_registered = false;
	spin_unlock_irqrestore(&ci->lock, flags);
	if (unregister)
		capture_privacy_provider_unregister(&ci->cp);
	spin_lock_irqsave(&ci->lock, flags);
	WRITE_ONCE(ci->bound, false);
	ci->lit = false;
	ci->want = (struct dcp_ind_presentation){};
	old_theme = ci->want_theme;
	ci->want_theme = NULL;
	ci->visible = (struct dcp_ind_visible){};
	spin_unlock_irqrestore(&ci->lock, flags);
	capture_privacy_theme_put(old_theme);
	cancel_work_sync(&ci->kick);
	cancel_work_sync(&ci->notify);
	dcp_indicator_drop_frames(ci);
}

static enum dcp_ind_panel dcp_indicator_panel(const struct apple_dcp *dcp)
{
	const struct dcp_panel_cutout *dt = &dcp->cutout;

	if (!dt->width)
		return DCP_IND_PANEL_BASIC;
	return dt->y ? DCP_IND_PANEL_PILL : DCP_IND_PANEL_NOTCH;
}

/* The geometry a swap of @cs scans out. */
static struct dcp_ind_geometry dcp_indicator_geometry(const struct apple_dcp *dcp,
						      const struct drm_crtc_state *cs)
{
	const struct drm_display_mode *phys = dcp_crtc_phys_mode(cs);
	u32 panel_rows = READ_ONCE(dcp->notch_panel_rows);
	u32 scanout_y = dcp->notch_height;

	if (!scanout_y)
		scanout_y = dcp_notch_offset(phys, panel_rows ?: dcp->cutout.panel_height,
					     dcp->notch_rows);
	return (struct dcp_ind_geometry){
		.mode_width = phys->hdisplay,
		.mode_height = phys->vdisplay,
		.scanout_y = scanout_y,
		/* The H17P swap surface has no is_premultiplied flag. */
		.premultiplied = dcp->fw_compat != DCP_FIRMWARE_H17P,
	};
}

static const struct capture_privacy_sprite *
dcp_indicator_theme_sprite(const struct capture_privacy_theme *theme, u32 mask)
{
	bool cam = !!(mask & CAPTURE_PRIVACY_CAMERA);
	bool hq = !!(mask & CAPTURE_PRIVACY_MIC);
	bool raw = !!(mask & CAPTURE_PRIVACY_MIC_RAW);

	if (!theme || !mask)
		return NULL;
	if (cam && (hq || raw))
		return theme->sprites[CAPTURE_PRIVACY_SLOT_BOTH];
	if (cam)
		return theme->sprites[CAPTURE_PRIVACY_SLOT_CAMERA];
	if (raw && !hq)
		return theme->sprites[CAPTURE_PRIVACY_SLOT_MIC_RAW] ?:
		       theme->sprites[CAPTURE_PRIVACY_SLOT_MIC];
	return theme->sprites[CAPTURE_PRIVACY_SLOT_MIC];
}

static struct dcp_privacy_palette
dcp_indicator_theme_palette(const struct capture_privacy_theme *theme)
{
	struct dcp_privacy_palette pal = dcp_privacy_default_palette();

	if (theme) {
		if (theme->camera_rgb)
			pal.camera = theme->camera_rgb;
		if (theme->mic_rgb)
			pal.hq_mic = theme->mic_rgb;
		if (theme->mic_raw_rgb)
			pal.raw_mic = theme->mic_raw_rgb;
	}
	return pal;
}

static void dcp_indicator_bounds_meta(const struct apple_dcp *dcp,
				      struct dcp_ind_geometry geo,
				      struct dcp_privacy_rect *aperture,
				      const struct dcp_privacy_rect **cutout_out,
				      int *join_left, int *join_right,
				      struct dcp_privacy_corners *corners)
{
	const struct dcp_panel_cutout *dt = &dcp->cutout;
	const struct dcp_panel_geometry *pg = &dcp->panel_geom;

	*cutout_out = NULL;
	*join_left = 0;
	*join_right = 0;
	*corners = (struct dcp_privacy_corners){};

	if (dt->width && dt->panel_width == geo.mode_width &&
	    dt->panel_height == geo.mode_height + geo.scanout_y) {
		*aperture = (struct dcp_privacy_rect){
			.x = dt->x, .y = dt->y,
			.width = dt->width, .height = dt->height,
			.top_radius = dt->top_radius, .bottom_radius = dt->bottom_radius,
		};
		*cutout_out = aperture;
	}
	if (pg->valid && pg->panel_width == geo.mode_width &&
	    pg->panel_height == geo.mode_height + geo.scanout_y) {
		*join_left = pg->cutout_join_left;
		*join_right = pg->cutout_join_right;
		if (pg->corners.valid) {
			*corners = (struct dcp_privacy_corners){
				.top_left = pg->corners.top_left,
				.top_right = pg->corners.top_right,
				.bottom_right = pg->corners.bottom_right,
				.bottom_left = pg->corners.bottom_left,
				.valid = true,
			};
		}
	}
}

struct dcp_ind_render_plan {
	const struct capture_privacy_sprite *sprite;
	struct dcp_privacy_palette pal;
	struct dcp_privacy_layout outline;
	struct dcp_privacy_dot dot;
	struct dcp_privacy_sprite_place sp;
	bool use_custom;
	bool use_dot;
	int left, top, width, height;
};

static bool dcp_indicator_plan_theme(const struct apple_dcp *dcp,
				     struct dcp_ind_presentation shown,
				     struct dcp_ind_geometry geo,
				     const struct capture_privacy_theme *theme,
				     struct dcp_ind_render_plan *plan)
{
	struct dcp_privacy_rect aperture;
	const struct dcp_privacy_rect *cutout;
	struct dcp_privacy_corners corners;
	const struct capture_privacy_sprite *sprite;
	int join_left, join_right, scale;
	bool abs_place;

	if (!theme)
		return false;

	*plan = (struct dcp_ind_render_plan){};
	dcp_indicator_bounds_meta(dcp, geo, &aperture, &cutout,
				  &join_left, &join_right, &corners);
	scale = dcp_privacy_dot_scale(geo.mode_width, dcp->panel.width_mm);
	abs_place = theme->placement == CAPTURE_PRIVACY_PLACE_ABS;

	sprite = dcp_indicator_theme_sprite(theme, shown.mask);
	if (sprite) {
		if (!dcp_privacy_sprite_layout(geo.mode_width, geo.mode_height,
					       geo.scanout_y, dcp->notch_rows,
					       scale, cutout, join_left, join_right,
					       &corners, sprite->width, sprite->height,
					       sprite->vis_x, sprite->vis_y,
					       sprite->vis_w, sprite->vis_h,
					       abs_place, theme->pos_x, theme->pos_y,
					       shown.dx_pt, shown.dy_pt, &plan->sp))
			return false;
		plan->sprite = sprite;
		plan->use_custom = true;
		plan->left = plan->sp.surf_x;
		plan->top = plan->sp.surf_y;
		plan->width = plan->sp.surf_w;
		plan->height = plan->sp.surf_h;
		return true;
	}

	plan->pal = dcp_indicator_theme_palette(theme);
	if (shown.shape == DCP_IND_SHAPE_DOT ||
	    (abs_place && shown.shape != DCP_IND_SHAPE_OUTLINE)) {
		if (!dcp_privacy_custom_dot_layout(geo.mode_width, geo.mode_height,
						   geo.scanout_y, dcp->notch_rows,
						   scale, cutout,
						   join_left, join_right, &corners,
						   theme->dot_size_pt, abs_place,
						   theme->pos_x, theme->pos_y,
						   shown.dx_pt, shown.dy_pt,
						   &plan->dot))
			return false;
		plan->use_dot = true;
		plan->left = plan->dot.x;
		plan->top = plan->dot.y;
		plan->width = plan->dot.width;
		plan->height = plan->dot.height;
		return true;
	}

	if (!dcp_privacy_layout(geo.mode_width, geo.mode_height, geo.scanout_y,
				dcp->notch_rows, cutout, &plan->outline))
		return false;
	plan->left = plan->outline.x;
	plan->top = plan->outline.y;
	plan->width = plan->outline.width;
	plan->height = plan->outline.height;
	return true;
}

static bool dcp_indicator_plan_default(const struct apple_dcp *dcp,
				       struct dcp_ind_presentation shown,
				       struct dcp_ind_geometry geo,
				       struct dcp_ind_render_plan *plan)
{
	struct dcp_privacy_rect aperture;
	const struct dcp_privacy_rect *cutout;
	struct dcp_privacy_corners corners;
	int join_left, join_right, scale;

	*plan = (struct dcp_ind_render_plan){
		.pal = dcp_privacy_default_palette(),
	};
	dcp_indicator_bounds_meta(dcp, geo, &aperture, &cutout,
				  &join_left, &join_right, &corners);
	scale = dcp_privacy_dot_scale(geo.mode_width, dcp->panel.width_mm);

	if (shown.shape == DCP_IND_SHAPE_DOT &&
	    dcp_privacy_dot_layout(geo.mode_width, geo.mode_height,
				   geo.scanout_y ? 0 : dcp->notch_rows,
				   scale, geo.scanout_y ? NULL : cutout,
				   shown.dx_pt, shown.dy_pt, &plan->dot)) {
		plan->use_dot = true;
		plan->left = plan->dot.x;
		plan->top = plan->dot.y;
		plan->width = plan->dot.width;
		plan->height = plan->dot.height;
		return true;
	}

	if (!dcp_privacy_layout(geo.mode_width, geo.mode_height, geo.scanout_y,
				dcp->notch_rows, cutout, &plan->outline))
		return false;
	plan->left = plan->outline.x;
	plan->top = plan->outline.y;
	plan->width = plan->outline.width;
	plan->height = plan->outline.height;
	return true;
}

/*
 * Draw @shown for @geo according to @plan into a new immutable image and
 * describe it for DCP. The caller resolves @plan and validates colour
 * visibility beforehand so draw() never switches palettes internally.
 */
static struct dcp_indicator_frame *
dcp_indicator_draw(struct apple_dcp *dcp, struct dcp_ind_presentation shown,
		   struct dcp_ind_geometry geo,
		   const struct dcp_ind_render_plan *plan)
{
	struct drm_device *drm;
	struct drm_mode_fb_cmd2 cmd = {
		.pixel_format = DRM_FORMAT_ARGB8888,
		.width = plan->width,
		.height = plan->height,
	};
	struct drm_gem_dma_object *obj;
	struct dcp_indicator_frame *frame;
	unsigned int x, y, stride;
	u32 *px;
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(dcp_indicator_draw, dcp, shown, geo, plan);

	drm = dcp->crtc->base.dev;
	cmd.pitches[0] = ALIGN(plan->width * sizeof(u32), 64);
	stride = cmd.pitches[0] / sizeof(u32);
	obj = drm_gem_dma_create(drm, PAGE_ALIGN(cmd.pitches[0] * cmd.height));
	if (IS_ERR(obj))
		return NULL;
	frame = kzalloc_obj(*frame);
	if (!frame) {
		drm_gem_object_put(&obj->base);
		return NULL;
	}
	frame->shown = shown;
	frame->geometry = geo;

	/* Static: drawn once at full brightness, never faded. */
	px = obj->vaddr;
	if (plan->use_custom) {
		const struct capture_privacy_sprite *sprite = plan->sprite;

		memset(px, 0, (size_t)cmd.pitches[0] * cmd.height);
		for (y = 0; y < sprite->height; y++) {
			for (x = 0; x < sprite->width; x++) {
				u32 argb = sprite->pixels[y * sprite->width + x];

				px[(plan->sp.off_y + y) * stride + plan->sp.off_x + x] =
					dcp_privacy_sprite_pixel(argb, geo.premultiplied);
			}
		}
	} else {
		for (y = 0; y < cmd.height; y++)
			for (x = 0; x < cmd.width; x++)
				px[y * stride + x] = plan->use_dot ?
					dcp_privacy_dot_pixel_palette(&plan->dot, shown.mask,
								      x, y, geo.premultiplied,
								      plan->pal) :
					dcp_privacy_pixel_palette(&plan->outline, shown.mask,
								  x, y, 255, geo.premultiplied,
								  plan->pal);
	}

	drm_helper_mode_fill_fb_struct(drm, &frame->fb,
				       drm_get_format_info(drm, cmd.pixel_format, cmd.modifier[0]),
				       &cmd);
	frame->fb.obj[0] = &obj->base;
	ret = drm_framebuffer_init(drm, &frame->fb, &dcp_indicator_fb_funcs);
	if (ret) {
		drm_gem_object_put(&obj->base);
		kfree(frame);
		return NULL;
	}
	/* Not in the framebuffer IDR: no userspace handle can name it. */
	drm_framebuffer_unregister_private(&frame->fb);

	ret = apple_surface_describe(&frame->fb, geo.premultiplied, DRM_COLOR_YCBCR_BT709,
				     DRM_COLOR_YCBCR_FULL_RANGE, DCP_INDICATOR_SURFACE_ID,
				     dcp_surface_element_geometry(dcp), &frame->surf,
				     &frame->iova);
	if (ret) {
		drm_framebuffer_put(&frame->fb);
		return NULL;
	}
	frame->src = (struct dcp_rect){ .w = plan->width, .h = plan->height };
	frame->dst = (struct dcp_rect){
		.x = plan->left, .y = plan->top, .w = plan->width, .h = plan->height,
	};
	if (plan->use_custom) {
		frame->vis = (struct dcp_rect){
			.x = plan->sp.vis_x, .y = plan->sp.vis_y,
			.w = plan->sp.vis_w, .h = plan->sp.vis_h,
		};
	} else if (plan->use_dot) {
		int vis_x, vis_y, vis_w, vis_h;

		dcp_privacy_dot_bounds(&plan->dot, &vis_x, &vis_y, &vis_w, &vis_h);
		frame->vis = (struct dcp_rect){
			.x = vis_x, .y = vis_y, .w = vis_w, .h = vis_h,
		};
	} else {
		frame->vis = frame->dst;
	}
	frame->used_dot = plan->use_dot;
	frame->used_custom = plan->use_custom;
	return frame;
}

/*
 * The CRTC's colour matrix and gamma table apply after blending, to the
 * indicator's slot as to every other: a DRM master could black it out and
 * still have its presents confirmed. Such a swap carries no image and the
 * core is told the panel is uncovered.
 */
static bool dcp_indicator_colour_visible(const struct drm_crtc_state *cs, u32 mask)
{
	const struct drm_color_ctm *ctm;
	const struct drm_color_lut *lut;

	KUNIT_STATIC_STUB_REDIRECT(dcp_indicator_colour_visible, cs, mask);

	ctm = cs->ctm ? cs->ctm->data : NULL;
	lut = cs->gamma_lut ? cs->gamma_lut->data : NULL;

	static_assert(sizeof(struct drm_color_lut) == 4 * sizeof(u16));
	return dcp_privacy_mask_survives(mask, ctm ? ctm->matrix : NULL,
					 lut ? &lut->red : NULL,
					 lut ? drm_color_lut_size(cs->gamma_lut) : 0, 4);
}

static bool dcp_indicator_theme_colour_visible(const struct drm_crtc_state *cs, u32 mask,
					       const struct capture_privacy_theme *theme)
{
	const struct drm_color_ctm *ctm;
	const struct drm_color_lut *lut;
	const u64 *mat;
	const u16 *lut_data;
	unsigned int lut_len;
	const struct capture_privacy_sprite *sprite;

	KUNIT_STATIC_STUB_REDIRECT(dcp_indicator_theme_colour_visible, cs, mask, theme);

	ctm = cs->ctm ? cs->ctm->data : NULL;
	lut = cs->gamma_lut ? cs->gamma_lut->data : NULL;
	mat = ctm ? ctm->matrix : NULL;
	lut_data = lut ? &lut->red : NULL;
	lut_len = lut ? drm_color_lut_size(cs->gamma_lut) : 0;

	sprite = dcp_indicator_theme_sprite(theme, mask);
	if (sprite)
		return dcp_privacy_sprite_survives(sprite->pixels, sprite->width,
						   sprite->height,
						   CAPTURE_PRIVACY_MIN_ALPHA,
						   sprite->has_internal_contrast,
						   mat, lut_data, lut_len, 4);
	return dcp_privacy_palette_mask_survives(mask, dcp_indicator_theme_palette(theme),
						 mat, lut_data, lut_len, 4);
}

/* Whether the swaps of this display carry the indicator from now on. */
bool dcp_indicator_wanted(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;

	if (!ci->has_surf)
		return false;
	guard(spinlock_irqsave)(&ci->lock);
	return ci->want.mask;
}

/*
 * The image the swap of @cs must carry, with a reference for the swap; NULL
 * when nothing is wanted. Called from the swap builder for every swap of the
 * CRTC. A request or geometry the current image does not match is drawn here,
 * so the first swap after a modeset or a new request already carries it.
 */
struct dcp_indicator_frame *dcp_indicator_swap_frame(struct apple_dcp *dcp,
						     const struct drm_crtc_state *cs)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct dcp_indicator_frame *frame = NULL, *old = NULL;
	struct capture_privacy_theme *theme;
	struct dcp_ind_presentation want;
	struct dcp_ind_render_plan plan;
	struct dcp_ind_geometry geo;
	bool use_theme = false, fell_back_geom = false, fell_back_colour = false;
	unsigned long flags;

	if (!ci->has_surf || !cs->active)
		return NULL;
	geo = dcp_indicator_geometry(dcp, cs);

	spin_lock_irqsave(&ci->lock, flags);
	want = ci->want;
	theme = capture_privacy_theme_get(ci->want_theme);
	spin_unlock_irqrestore(&ci->lock, flags);
	if (!want.mask) {
		capture_privacy_theme_put(theme);
		return NULL;
	}

	/*
	 * Resolve whether @theme fits @geo and survives @cs's colour stages
	 * before cache lookup so @geo.force_default matches the palette that
	 * will be drawn and every swap validates the selected palette.
	 */
	if (theme) {
		if (!dcp_indicator_plan_theme(dcp, want, geo, theme, &plan)) {
			geo.force_default = true;
			fell_back_geom = true;
		} else if (!dcp_indicator_theme_colour_visible(cs, want.mask, theme)) {
			geo.force_default = true;
			fell_back_colour = true;
		} else {
			use_theme = true;
		}
	}

	if (!use_theme && !dcp_indicator_colour_visible(cs, want.mask)) {
		dev_warn_ratelimited(dcp->dev,
				     "capture indicator: hidden by the CRTC colour matrix or gamma\n");
		dcp_indicator_uncovered(dcp);
		capture_privacy_theme_put(theme);
		return NULL;
	}

	spin_lock_irqsave(&ci->lock, flags);
	if (ci->bound && ci->cur &&
	    dcp_ind_image_current(ci->cur->shown, want) &&
	    dcp_ind_same_geometry(ci->cur->geometry, geo))
		frame = dcp_indicator_frame_get(ci->cur);
	spin_unlock_irqrestore(&ci->lock, flags);
	if (frame) {
		capture_privacy_theme_put(theme);
		return frame;
	}

	if (fell_back_geom)
		dev_info_ratelimited(dcp->dev,
				     "capture indicator: custom theme does not fit %ux%u, falling back to built-in default\n",
				     geo.mode_width, geo.mode_height);
	else if (fell_back_colour)
		dev_info_ratelimited(dcp->dev,
				     "capture indicator: custom theme hidden by CRTC colour stages, falling back to built-in default\n");

	scoped_guard(mutex, &ci->build) {
		if (use_theme) {
			frame = dcp_indicator_draw(dcp, want, geo, &plan);
			if (!frame) {
				if (dcp_indicator_colour_visible(cs, want.mask)) {
					geo.force_default = true;
					if (dcp_indicator_plan_default(dcp, want, geo, &plan))
						frame = dcp_indicator_draw(dcp, want, geo, &plan);
				} else {
					dev_warn_ratelimited(dcp->dev,
							     "capture indicator: hidden by the CRTC colour matrix or gamma\n");
				}
			}
		} else if (dcp_indicator_plan_default(dcp, want, geo, &plan)) {
			frame = dcp_indicator_draw(dcp, want, geo, &plan);
		}
	}
	capture_privacy_theme_put(theme);
	if (!frame) {
		dev_warn_ratelimited(dcp->dev, "capture indicator: no image for %ux%u\n",
				     geo.mode_width, geo.mode_height);
		dcp_indicator_uncovered(dcp);
		return NULL;
	}
	spin_lock_irqsave(&ci->lock, flags);
	/* A newer request meanwhile: this swap still carries what it drew. */
	if (ci->bound && dcp_ind_image_current(frame->shown, ci->want)) {
		old = ci->cur;
		ci->cur = dcp_indicator_frame_get(frame);
	}
	spin_unlock_irqrestore(&ci->lock, flags);
	dcp_indicator_frame_put(old);
	trace_dcp_capture_indicator(dcp, want.gen, want.mask, false);
	return frame;
}

/*
 * This swap of a lit panel goes out without the image the core asked for: a
 * broken invariant, which the core counts and, in strict mode, revokes on.
 */
void dcp_indicator_uncovered(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	KUNIT_STATIC_STUB_REDIRECT(dcp_indicator_uncovered, dcp);

	spin_lock_irqsave(&ci->lock, flags);
	if (ci->cp_registered)
		capture_privacy_uncovered(&ci->cp);
	spin_unlock_irqrestore(&ci->lock, flags);
}

/* A completed present that carried @frame (or no image): tell the core. */
static void dcp_indicator_presented(struct apple_dcp *dcp, struct dcp_indicator_frame *frame)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;
	u64 gen;

	if (!frame)
		return;
	gen = dcp_ind_confirms(frame->shown);
	if (!gen)
		return;
	trace_dcp_capture_indicator(dcp, gen, frame->shown.mask, true);
	spin_lock_irqsave(&ci->lock, flags);
	if (ci->cp_registered)
		capture_privacy_presented(&ci->cp, gen);
	spin_unlock_irqrestore(&ci->lock, flags);
}

/*
 * Swaps without an H17P scanout snapshot (older firmware, H17G): the swap
 * about to be submitted carries @frame (the reference moves to the slot).
 * Returns true when the swap must enable the slot as a null surface to take
 * the old image off the panel.
 */
bool dcp_indicator_swap_prepare(struct apple_dcp *dcp, struct dcp_indicator_frame *frame)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct dcp_indicator_frame *old, *stale = NULL;
	unsigned long flags;
	bool clears;

	if (!ci->has_surf) {
		dcp_indicator_frame_put(frame);
		return false;
	}
	spin_lock_irqsave(&ci->lock, flags);
	/* Drawn before an unbind cleared the request: it must not outlive it. */
	if (!ci->bound) {
		stale = frame;
		frame = NULL;
	}
	clears = dcp_ind_slot_clears(frame, ci->presented);
	old = ci->pending;
	ci->pending = frame;
	ci->pending_armed = false;
	spin_unlock_irqrestore(&ci->lock, flags);
	dcp_indicator_frame_put(old);
	dcp_indicator_frame_put(stale);
	return clears;
}

/*
 * The firmware started the prepared swap as @swap_id. Only that swap's
 * completion promotes its image: a late completion of an earlier, aborted
 * swap must not confirm what this one carries.
 */
void dcp_indicator_swap_started(struct apple_dcp *dcp, u32 swap_id)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;

	if (!ci->has_surf)
		return;
	spin_lock_irqsave(&ci->lock, flags);
	ci->pending_id = swap_id;
	ci->pending_armed = true;
	spin_unlock_irqrestore(&ci->lock, flags);
}

/*
 * Swap @swap_id completed; if it is the prepared one, its image (or none) is
 * now the panel's. @displayed: the firmware reported it on screen (H17G), or
 * cannot say (older firmware, whose completions are presents). Only a
 * displayed present confirms.
 */
void dcp_indicator_swap_complete(struct apple_dcp *dcp, u32 swap_id, bool displayed)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct dcp_indicator_frame *old, *shown;
	unsigned long flags;

	if (!ci->has_surf)
		return;
	spin_lock_irqsave(&ci->lock, flags);
	if (!ci->pending_armed || ci->pending_id != swap_id) {
		spin_unlock_irqrestore(&ci->lock, flags);
		return;
	}
	ci->pending_armed = false;
	old = ci->presented;
	ci->presented = ci->pending;
	ci->pending = NULL;
	shown = dcp_indicator_frame_get(ci->presented);
	spin_unlock_irqrestore(&ci->lock, flags);
	if (displayed) {
		dcp_indicator_publish(dcp, shown);
		dcp_indicator_presented(dcp, shown);
	}
	dcp_indicator_frame_put(shown);
	dcp_indicator_frame_put(old);
}

/* No snapshot: a rejected or timed-out swap leaves the panel as it was. */
void dcp_indicator_swap_abort(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct dcp_indicator_frame *old;
	unsigned long flags;

	if (!ci->has_surf)
		return;
	spin_lock_irqsave(&ci->lock, flags);
	old = ci->pending;
	ci->pending = NULL;
	ci->pending_armed = false;
	spin_unlock_irqrestore(&ci->lock, flags);
	dcp_indicator_frame_put(old);
}

/* No snapshot: power-off, sleep, shutdown: nothing is on the panel any more. */
void dcp_indicator_swap_reset(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct dcp_indicator_frame *pending, *presented;
	unsigned long flags;

	if (!ci->has_surf)
		return;
	spin_lock_irqsave(&ci->lock, flags);
	pending = ci->pending;
	presented = ci->presented;
	ci->pending = ci->presented = NULL;
	ci->pending_armed = false;
	spin_unlock_irqrestore(&ci->lock, flags);
	dcp_indicator_frame_put(pending);
	dcp_indicator_frame_put(presented);
	dcp_indicator_publish(dcp, NULL);
}

/* H17: a completed present whose scanout snapshot holds @slot_fb in the indicator slot. */
void dcp_indicator_swap_done(struct apple_dcp *dcp, struct drm_framebuffer *slot_fb)
{
	struct dcp_indicator_frame *frame;

	if (!dcp->camera_ind.has_surf)
		return;
	frame = dcp_indicator_frame_of(slot_fb);
	dcp_indicator_publish(dcp, frame);
	dcp_indicator_presented(dcp, frame);
}

/*
 * Present the CRTC again so that its next swap carries what is wanted now.
 * A commit of the CRTC and its planes, unchanged: the swap builder adds the
 * indicator. Runs without any indicator lock held across the commit.
 */
static void dcp_indicator_kick(struct work_struct *work)
{
	struct dcp_camera_indicator *ci = container_of(work, struct dcp_camera_indicator, kick);
	struct apple_dcp *dcp = container_of(ci, struct apple_dcp, camera_ind);
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_commit *state;
	struct drm_crtc_state *cs;
	struct drm_crtc *crtc;
	int ret;

	if (!READ_ONCE(ci->bound) || !dcp->crtc)
		return;
	crtc = &dcp->crtc->base;
	state = drm_atomic_commit_alloc(crtc->dev);
	if (!state)
		return;
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
retry:
	/*
	 * A capture can open before the DRM device's first reset gives the CRTC
	 * its state. Nothing is on the panel yet: not ready.
	 */
	ret = drm_modeset_lock(&crtc->mutex, &ctx);
	if (ret)
		goto out;
	if (!crtc->state)
		goto out;
	cs = drm_atomic_get_crtc_state(state, crtc);
	if (IS_ERR(cs)) {
		ret = PTR_ERR(cs);
		goto out;
	}
	/* Dark: the CRTC lighting again re-arms through the core. */
	ret = 0;
	if (!cs->active)
		goto out;
	/* A swap with no primary surface is dropped on H17P: present every plane again. */
	ret = drm_atomic_add_affected_planes(state, crtc);
	if (ret)
		goto out;
	ret = drm_atomic_commit(state);
out:
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}
	if (ret)
		dev_warn(dcp->dev, "capture indicator present failed: %d\n", ret);
	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

/* ---- capture privacy provider ---- */

static struct apple_dcp *dcp_from_cp(struct capture_privacy_provider *p)
{
	return container_of(p, struct apple_dcp, camera_ind.cp);
}

/*
 * The core asks for @kinds as its request @gen, in @style. Every swap from
 * here on carries it; the kick makes sure one comes soon. A style change
 * keeps @kinds and @gen: the next swap carries the new image in place of the
 * old one, so no frame is without an indicator. Returns -ENODEV while the
 * panel is off; the request is kept and drawn in the first frame when it
 * lights.
 */
static int dcp_cp_show(struct capture_privacy_provider *p, u32 kinds, u64 gen,
		       const struct capture_privacy_look *look)
{
	enum capture_privacy_style style = look->style;
	struct apple_dcp *dcp = dcp_from_cp(p);
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	struct capture_privacy_theme *new_theme, *old_theme;
	unsigned long flags;
	bool lit, bound;

	new_theme = kinds ? capture_privacy_theme_get(look->theme) : NULL;
	spin_lock_irqsave(&ci->lock, flags);
	bound = ci->bound;
	if (!bound) {
		spin_unlock_irqrestore(&ci->lock, flags);
		capture_privacy_theme_put(new_theme);
		return kinds ? -ENODEV : 0;
	}
	ci->style = style;
	old_theme = ci->want_theme;
	ci->want_theme = new_theme;
	ci->want = (struct dcp_ind_presentation){
		.gen = kinds ? gen : 0,
		.theme_seq = new_theme ? new_theme->seq : 0,
		.mask = kinds,
		.shape = dcp_ind_shape(style, dcp_indicator_panel(dcp)),
		.dx_pt = look->dx_pt,
		.dy_pt = look->dy_pt,
	};
	lit = ci->lit;
	if (lit)
		schedule_work(&ci->kick);
	spin_unlock_irqrestore(&ci->lock, flags);
	capture_privacy_theme_put(old_theme);
	if (!kinds)
		return 0;
	return ci->has_surf && lit ? 0 : -ENODEV;
}

static bool dcp_cp_active_geometry(struct apple_dcp *dcp,
				   struct dcp_ind_geometry *geo)
{
	struct drm_crtc *crtc = dcp->crtc ? &dcp->crtc->base : NULL;
	bool found = false;

	*geo = (struct dcp_ind_geometry){};
	if (crtc && READ_ONCE(dcp->camera_ind.bound)) {
		drm_modeset_lock(&crtc->mutex, NULL);
		if (crtc->state && crtc->state->active) {
			*geo = dcp_indicator_geometry(dcp, crtc->state);
			found = true;
		}
		drm_modeset_unlock(&crtc->mutex);
	}
	if (!found && dcp->panel_geom.valid &&
	    dcp->panel_geom.panel_width && dcp->panel_geom.panel_height) {
		geo->mode_width = dcp->panel_geom.panel_width;
		geo->mode_height = dcp->panel_geom.panel_height;
		geo->scanout_y = 0;
		geo->premultiplied = dcp->fw_compat != DCP_FIRMWARE_H17P;
		found = true;
	}
	return found;
}

static int dcp_cp_validate_look(struct capture_privacy_provider *p,
				const struct capture_privacy_look *look)
{
	struct apple_dcp *dcp = dcp_from_cp(p);
	const struct capture_privacy_theme *theme = look ? look->theme : NULL;
	struct drm_crtc *crtc = dcp->crtc ? &dcp->crtc->base : NULL;
	struct dcp_ind_geometry geo;
	struct dcp_privacy_rect aperture;
	const struct dcp_privacy_rect *cutout;
	struct dcp_privacy_corners corners;
	struct dcp_privacy_dot dot;
	int join_left, join_right, scale;
	bool abs_place;
	unsigned int i, loaded = 0;

	if (!theme)
		return 0;

	/* Verify active CRTC colour stages do not hide the proposed theme/sprites. */
	if (crtc && READ_ONCE(dcp->camera_ind.bound)) {
		bool colour_ok = true;

		drm_modeset_lock(&crtc->mutex, NULL);
		if (crtc->state && crtc->state->active) {
			const struct drm_crtc_state *cs = crtc->state;
			const struct drm_color_ctm *ctm = cs->ctm ? cs->ctm->data : NULL;
			const struct drm_color_lut *lut =
				cs->gamma_lut ? cs->gamma_lut->data : NULL;
			const u64 *mat = ctm ? ctm->matrix : NULL;
			const u16 *lut_data = lut ? &lut->red : NULL;
			unsigned int lut_len = lut ? drm_color_lut_size(cs->gamma_lut) : 0;

			for (i = 0; i < CAPTURE_PRIVACY_SLOT_MAX && colour_ok; i++) {
				const struct capture_privacy_sprite *s = theme->sprites[i];

				if (s && !dcp_privacy_sprite_survives(s->pixels, s->width,
								      s->height,
								      CAPTURE_PRIVACY_MIN_ALPHA,
								      s->has_internal_contrast,
								      mat, lut_data, lut_len, 4))
					colour_ok = false;
			}
			if (colour_ok) {
				u32 pal_mask = 0;

				if (!theme->sprites[CAPTURE_PRIVACY_SLOT_CAMERA] ||
				    theme->camera_rgb)
					pal_mask |= CAPTURE_PRIVACY_CAMERA;
				if (!theme->sprites[CAPTURE_PRIVACY_SLOT_MIC] ||
				    theme->mic_rgb)
					pal_mask |= CAPTURE_PRIVACY_MIC;
				if ((!theme->sprites[CAPTURE_PRIVACY_SLOT_MIC_RAW] &&
				     !theme->sprites[CAPTURE_PRIVACY_SLOT_MIC]) ||
				    theme->mic_raw_rgb)
					pal_mask |= CAPTURE_PRIVACY_MIC_RAW;
				if (pal_mask) {
					struct dcp_privacy_palette pal =
						dcp_indicator_theme_palette(theme);

					if (!dcp_privacy_palette_mask_survives(pal_mask, pal, mat,
									       lut_data, lut_len,
									       4))
						colour_ok = false;
				}
			}
		}
		drm_modeset_unlock(&crtc->mutex);
		if (!colour_ok)
			return -EINVAL;
	}

	if (!dcp_cp_active_geometry(dcp, &geo))
		return 0;

	dcp_indicator_bounds_meta(dcp, geo, &aperture, &cutout,
				  &join_left, &join_right, &corners);
	scale = dcp_privacy_dot_scale(geo.mode_width, dcp->panel.width_mm);
	abs_place = theme->placement == CAPTURE_PRIVACY_PLACE_ABS;

	for (i = 0; i < CAPTURE_PRIVACY_SLOT_MAX; i++) {
		const struct capture_privacy_sprite *s = theme->sprites[i];

		if (!s)
			continue;
		loaded++;
		if (!dcp_privacy_sprite_layout(geo.mode_width, geo.mode_height,
					       geo.scanout_y, dcp->notch_rows,
					       scale, cutout, join_left, join_right,
					       &corners, s->width, s->height,
					       s->vis_x, s->vis_y, s->vis_w, s->vis_h,
					       abs_place, theme->pos_x, theme->pos_y,
					       look->dx_pt, look->dy_pt, NULL))
			return abs_place ? -ERANGE : -EINVAL;
	}

	if ((abs_place && loaded < CAPTURE_PRIVACY_SLOT_MAX) || theme->dot_size_pt) {
		if (!dcp_privacy_custom_dot_layout(geo.mode_width, geo.mode_height,
						   geo.scanout_y, dcp->notch_rows,
						   scale, cutout, join_left, join_right,
						   &corners, theme->dot_size_pt,
						   abs_place, theme->pos_x, theme->pos_y,
						   look->dx_pt, look->dy_pt, &dot))
			return abs_place ? -ERANGE : -EINVAL;
	}

	return 0;
}

static void dcp_cp_get_geometry(struct capture_privacy_provider *p,
				u32 *width, u32 *height, u32 *scale)
{
	struct apple_dcp *dcp = dcp_from_cp(p);
	struct dcp_ind_geometry geo;

	if (!dcp_cp_active_geometry(dcp, &geo)) {
		*width = 0;
		*height = 0;
		*scale = 0;
		return;
	}
	*width = geo.mode_width;
	*height = geo.mode_height;
	*scale = dcp_privacy_dot_scale(geo.mode_width, dcp->panel.width_mm);
}

/* Whether a CRTC of this DRM device other than this display's is enabled. */
static bool dcp_cp_other_output_lit(struct capture_privacy_provider *p)
{
	struct apple_dcp *dcp = dcp_from_cp(p);
	struct drm_crtc *own = dcp->crtc ? &dcp->crtc->base : NULL;
	struct drm_crtc *crtc;
	bool lit = false;

	if (!own || !READ_ONCE(dcp->camera_ind.bound))
		return false;
	drm_for_each_crtc(crtc, own->dev) {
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

static const struct capture_privacy_provider_ops dcp_cp_ops = {
	.show = dcp_cp_show,
	.other_output_lit = dcp_cp_other_output_lit,
	.validate_look = dcp_cp_validate_look,
	.get_geometry = dcp_cp_get_geometry,
};

/*
 * Whether this DCP's swaps go through the shared swap builder
 * (iomfb_template.c), the only one that fills the indicator's slot. The M4
 * backend and the native 14.7 and 26.6 backends build their own swaps.
 */
static bool dcp_indicator_backend_fills(const struct apple_dcp *dcp)
{
	return !iomfb_is_m4(dcp) && dcp->fw_compat != DCP_FIRMWARE_V_14_7 &&
	       dcp->fw_compat != DCP_FIRMWARE_V_26_6;
}

/*
 * From the DRM bind, once the CRTC exists. Every profile of the shared swap
 * builder reports its presents (H17P from the scanout snapshot, H17G and
 * older firmware from the swap completion). A display whose backend never
 * fills the slot still registers when the DT wires capture devices to it, and
 * says that it can draw no indicator: strict mode lets its microphones run
 * uncovered and refuses a gated camera. One that fills the slot but could not
 * reserve the surface is refused as unconfirmable.
 */
void dcp_indicator_bind(struct apple_dcp *dcp)
{
	struct dcp_camera_indicator *ci = &dcp->camera_ind;
	unsigned long flags;
	int ret;

	if (!ci->described)
		return;
	/* Every allocation of a DCP must call dcp_indicator_init(). */
	if (WARN(!ci->kick.func, "%s: capture indicator not initialised\n", dev_name(dcp->dev)))
		return;
	/* Without the CRTC every capture this display serves would be refused. */
	if (WARN(!dcp->crtc, "%s: capture indicator bound before its CRTC\n", dev_name(dcp->dev)))
		return;
	spin_lock_irqsave(&ci->lock, flags);
	if (ci->cp_registered || ci->bound) {
		spin_unlock_irqrestore(&ci->lock, flags);
		return;
	}
	WRITE_ONCE(ci->bound, true);
	spin_unlock_irqrestore(&ci->lock, flags);
	ci->cp.panel = of_fwnode_handle(dcp->dev->of_node);
	ci->cp.ops = &dcp_cp_ops;
	if (!dcp_indicator_backend_fills(dcp))
		ci->cp.caps = CAPTURE_PRIVACY_CAP_NO_INDICATOR;
	else
		ci->cp.caps = ci->has_surf ? CAPTURE_PRIVACY_CAP_CONFIRM : 0;
	ret = capture_privacy_provider_register(&ci->cp);
	if (ret) {
		spin_lock_irqsave(&ci->lock, flags);
		WRITE_ONCE(ci->bound, false);
		spin_unlock_irqrestore(&ci->lock, flags);
		dev_warn(dcp->dev, "capture privacy provider not registered: %d\n", ret);
		return;
	}
	spin_lock_irqsave(&ci->lock, flags);
	ci->cp_registered = true;
	if (ci->lit)
		dcp_indicator_notify_ready(&ci->cp);
	spin_unlock_irqrestore(&ci->lock, flags);
}

/* CRTC enable/disable: every relight re-arms the running captures in the core. */
void dcp_indicator_crtc_lit(struct apple_dcp *dcp, bool lit)
{
	struct dcp_camera_indicator *ci;
	unsigned long flags;

	if (!dcp)
		return;
	ci = &dcp->camera_ind;
	spin_lock_irqsave(&ci->lock, flags);
	ci->lit = lit;
	if (ci->cp_registered) {
		if (lit)
			dcp_indicator_notify_ready(&ci->cp);
		else
			dcp_indicator_notify_lost(&ci->cp);
	}
	spin_unlock_irqrestore(&ci->lock, flags);
	if (!lit)
		dcp_indicator_publish(dcp, NULL);
}

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include <drm/drm_kunit_helpers.h>
#include <kunit/device.h>
#include <kunit/test.h>

#include "iomfb.h"
#include "iomfb_v27.h"

static atomic_t dcp_ind_test_notify_runs;
static atomic_t dcp_ind_test_kick_runs;

static void dcp_ind_test_notify_work(struct work_struct *work)
{
	atomic_inc(&dcp_ind_test_notify_runs);
}

static void dcp_ind_test_kick_work(struct work_struct *work)
{
	atomic_inc(&dcp_ind_test_kick_runs);
}

static void dcp_indicator_release_blocks_late_work_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dcp_camera_indicator *ci;
	struct dcp_indicator_frame *frame;
	struct capture_privacy_look look = {
		.style = CAPTURE_PRIVACY_STYLE_AUTO,
	};
	int ret;

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	frame = kunit_kzalloc(test, sizeof(*frame), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, frame);

	dcp_indicator_init(dcp);
	ci = &dcp->camera_ind;
	INIT_WORK(&ci->notify, dcp_ind_test_notify_work);
	INIT_WORK(&ci->kick, dcp_ind_test_kick_work);

	atomic_set(&dcp_ind_test_notify_runs, 0);
	atomic_set(&dcp_ind_test_kick_runs, 0);

	frame->fb.funcs = &dcp_indicator_fb_funcs;
	frame->shown.mask = DCP_IND_MASK_CAMERA;
	frame->used_dot = true;
	frame->vis = (struct dcp_rect){ .x = 16, .y = 8, .w = 8, .h = 8 };

	/* Bound control: H17P swap completion publishes state and queues notify. */
	ci->has_surf = true;
	ci->bound = true;
	ci->lit = true;
	dcp_indicator_swap_done(dcp, &frame->fb);
	flush_work(&ci->notify);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_ind_test_notify_runs), 1);
	KUNIT_EXPECT_EQ(test, ci->visible.state, DCP_IND_STATE_CAMERA);

	/* Unbind clears visible state and drains pending work. */
	dcp_indicator_release(dcp);
	atomic_set(&dcp_ind_test_notify_runs, 0);
	atomic_set(&dcp_ind_test_kick_runs, 0);
	KUNIT_EXPECT_FALSE(test, ci->bound);
	KUNIT_EXPECT_EQ(test, ci->visible.state, DCP_IND_STATE_OFF);

	/* Late H17P present completion after release must not publish or queue notify. */
	dcp_indicator_swap_done(dcp, &frame->fb);
	KUNIT_EXPECT_FALSE(test, work_pending(&ci->notify));
	flush_work(&ci->notify);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_ind_test_notify_runs), 0);
	KUNIT_EXPECT_EQ(test, ci->visible.state, DCP_IND_STATE_OFF);

	/* Late direct publish (non-H17P path) after release must also stay quiet. */
	dcp_indicator_publish(dcp, frame);
	KUNIT_EXPECT_FALSE(test, work_pending(&ci->notify));
	flush_work(&ci->notify);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_ind_test_notify_runs), 0);
	KUNIT_EXPECT_EQ(test, ci->visible.state, DCP_IND_STATE_OFF);

	/* Late dcp_cp_show() after release must not queue kick. */
	ret = dcp_cp_show(&ci->cp, DCP_IND_MASK_CAMERA, 1, &look);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_FALSE(test, work_pending(&ci->kick));
	flush_work(&ci->kick);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_ind_test_kick_runs), 0);
}

static void dcp_indicator_v3_validate_and_release_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dcp_camera_indicator *ci;
	struct capture_privacy_theme *theme;
	struct capture_privacy_look look = {
		.style = CAPTURE_PRIVACY_STYLE_DOT,
	};

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp_indicator_init(dcp);
	ci = &dcp->camera_ind;
	INIT_WORK(&ci->notify, dcp_ind_test_notify_work);
	INIT_WORK(&ci->kick, dcp_ind_test_kick_work);

	/* Simulated 14" notched panel with rounded corners (3024x1964, 2x). */
	dcp->panel.width_mm = 302;
	dcp->notch_rows = 74;
	dcp->cutout = (struct dcp_panel_cutout){
		.panel_width = 3024, .panel_height = 1964,
		.x = 1312, .y = 0, .width = 400, .height = 74,
		.bottom_radius = 20,
	};
	dcp->panel_geom = (struct dcp_panel_geometry){
		.panel_width = 3024, .panel_height = 1964,
		.corners = { .top_left = 32, .top_right = 32,
			     .bottom_right = 32, .bottom_left = 32,
			     .valid = true },
		.valid = true,
	};

	theme = kzalloc_obj(*theme);
	KUNIT_ASSERT_NOT_NULL(test, theme);
	kref_init(&theme->ref);
	theme->seq = 42;
	theme->style = CAPTURE_PRIVACY_THEME_STYLE_DOT;
	theme->placement = CAPTURE_PRIVACY_PLACE_ABS;
	theme->pos_x = 100;
	theme->pos_y = 100;
	look.theme = theme;

	/* Valid on-screen placement clears cutout and rounded corners. */
	KUNIT_EXPECT_EQ(test, dcp_cp_validate_look(&ci->cp, &look), 0);

	/* Inside notch cutout: rejected. */
	theme->pos_x = 1400;
	theme->pos_y = 20;
	KUNIT_EXPECT_EQ(test, dcp_cp_validate_look(&ci->cp, &look), -ERANGE);

	/* Hidden behind top-left rounded corner mask: rejected. */
	theme->pos_x = 0;
	theme->pos_y = 0;
	KUNIT_EXPECT_EQ(test, dcp_cp_validate_look(&ci->cp, &look), -ERANGE);

	/* Clipped past right/bottom scanout edge: rejected. */
	theme->pos_x = 3020;
	theme->pos_y = 500;
	KUNIT_EXPECT_EQ(test, dcp_cp_validate_look(&ci->cp, &look), -ERANGE);

	/* Retained theme ref is updated on show() and dropped cleanly on release(). */
	theme->pos_x = 200;
	theme->pos_y = 200;
	ci->has_surf = true;
	ci->bound = true;
	ci->lit = true;
	KUNIT_EXPECT_EQ(test, dcp_cp_show(&ci->cp, DCP_IND_MASK_CAMERA, 1, &look), 0);
	KUNIT_EXPECT_EQ(test, ci->want.theme_seq, 42ULL);
	KUNIT_EXPECT_PTR_EQ(test, ci->want_theme, theme);
	KUNIT_EXPECT_EQ(test, kref_read(&theme->ref), 2U);

	dcp_indicator_release(dcp);
	KUNIT_EXPECT_NULL(test, ci->want_theme);
	KUNIT_EXPECT_EQ(test, kref_read(&theme->ref), 1U);
	capture_privacy_theme_put(theme);
}

struct dcp_ind_swap_test_ctx {
	bool theme_visible;
	bool default_visible;
	bool fail_theme_draw;
	unsigned int theme_vis_calls;
	unsigned int default_vis_calls;
	unsigned int draw_calls;
	unsigned int default_draw_calls;
	unsigned int uncovered_calls;
	unsigned int starts;
};

static void dcp_ind_test_frame_free(struct kref *kref)
{
	struct dcp_indicator_frame *frame =
		container_of(kref, struct dcp_indicator_frame, fb.base.refcount);

	kfree(frame);
}

static bool dcp_ind_test_colour_visible_stub(const struct drm_crtc_state *cs, u32 mask)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_ind_swap_test_ctx *ctx = test->priv;

	ctx->default_vis_calls++;
	return ctx->default_visible;
}

static bool dcp_ind_test_theme_colour_visible_stub(const struct drm_crtc_state *cs, u32 mask,
						   const struct capture_privacy_theme *theme)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_ind_swap_test_ctx *ctx = test->priv;

	ctx->theme_vis_calls++;
	return ctx->theme_visible;
}

static struct dcp_indicator_frame *
dcp_ind_test_draw_stub(struct apple_dcp *dcp, struct dcp_ind_presentation shown,
		       struct dcp_ind_geometry geo,
		       const struct dcp_ind_render_plan *plan)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_ind_swap_test_ctx *ctx = test->priv;
	struct dcp_indicator_frame *frame;

	ctx->draw_calls++;
	if (geo.force_default)
		ctx->default_draw_calls++;
	else if (ctx->fail_theme_draw)
		return NULL;

	frame = kzalloc_obj(*frame);
	if (!frame)
		return NULL;
	kref_init(&frame->fb.base.refcount);
	frame->fb.base.free_cb = dcp_ind_test_frame_free;
	frame->fb.funcs = &dcp_indicator_fb_funcs;
	frame->shown = shown;
	frame->geometry = geo;
	frame->vis = (struct dcp_rect){ .w = plan->width, .h = plan->height };
	frame->used_dot = plan->use_dot;
	frame->used_custom = plan->use_custom;
	return frame;
}

static void dcp_ind_test_uncovered_stub(struct apple_dcp *dcp)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_ind_swap_test_ctx *ctx = test->priv;

	ctx->uncovered_calls++;
}

static void dcp_indicator_v3_fallback_colour_check_test(struct kunit *test)
{
	struct dcp_ind_swap_test_ctx ctx = {
		.theme_visible = true,
		.default_visible = false,
	};
	struct apple_dcp *dcp;
	struct dcp_camera_indicator *ci;
	struct capture_privacy_theme *theme;
	struct capture_privacy_sprite *sprite;
	struct capture_privacy_look look = {
		.style = CAPTURE_PRIVACY_STYLE_DOT,
	};
	struct drm_crtc_state cs = {
		.active = true,
	};
	struct dcp_indicator_frame *frame;

	test->priv = &ctx;
	kunit_activate_static_stub(test, dcp_indicator_colour_visible,
				   dcp_ind_test_colour_visible_stub);
	kunit_activate_static_stub(test, dcp_indicator_theme_colour_visible,
				   dcp_ind_test_theme_colour_visible_stub);
	kunit_activate_static_stub(test, dcp_indicator_draw, dcp_ind_test_draw_stub);
	kunit_activate_static_stub(test, dcp_indicator_uncovered, dcp_ind_test_uncovered_stub);

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = kunit_device_register(test, "dcp-ind-fallback");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dcp->dev));
	dcp->panel.width_mm = 286;
	dcp_indicator_init(dcp);
	ci = &dcp->camera_ind;
	INIT_WORK(&ci->notify, dcp_ind_test_notify_work);
	INIT_WORK(&ci->kick, dcp_ind_test_kick_work);

	theme = kzalloc_obj(*theme);
	KUNIT_ASSERT_NOT_NULL(test, theme);
	kref_init(&theme->ref);
	theme->seq = 7;
	theme->style = CAPTURE_PRIVACY_THEME_STYLE_DOT;
	theme->placement = CAPTURE_PRIVACY_PLACE_ABS;
	theme->pos_x = 2400;
	theme->pos_y = 1500;
	theme->dot_size_pt = 10;
	theme->camera_rgb = 0x38bdf8;
	look.theme = theme;

	ci->has_surf = true;
	ci->bound = true;
	ci->lit = true;
	KUNIT_ASSERT_EQ(test, dcp_cp_show(&ci->cp, DCP_IND_MASK_CAMERA, 1, &look), 0);

	/* Previously valid placement at 2560x1600 draws themed frame while theme is visible. */
	cs.mode.hdisplay = 2560;
	cs.mode.vdisplay = 1600;
	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	KUNIT_EXPECT_FALSE(test, frame->geometry.force_default);
	KUNIT_EXPECT_TRUE(test, frame->used_dot);
	KUNIT_EXPECT_EQ(test, ctx.draw_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 0U);
	dcp_indicator_frame_put(frame);

	/*
	 * Geometry shrinks so (2400, 1500) no longer fits; theme stays visible
	 * while the built-in default palette is hidden. Must return no frame
	 * and report uncovered, including on a repeat swap.
	 */
	cs.mode.hdisplay = 1920;
	cs.mode.vdisplay = 1200;
	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.draw_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.default_vis_calls, 1U);

	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.draw_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.default_vis_calls, 2U);

	/*
	 * Once the default palette becomes visible, fallback draws and caches
	 * with force_default=true; hiding the default again must not reuse the
	 * cached fallback frame even though theme_visible is still true.
	 */
	ctx.default_visible = true;
	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	KUNIT_EXPECT_TRUE(test, frame->geometry.force_default);
	KUNIT_EXPECT_EQ(test, ctx.draw_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.default_draw_calls, 1U);
	dcp_indicator_frame_put(frame);

	/* Repeat swap while default stays visible reuses the cached default frame. */
	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	KUNIT_EXPECT_TRUE(test, frame->geometry.force_default);
	KUNIT_EXPECT_EQ(test, ctx.draw_calls, 2U);
	dcp_indicator_frame_put(frame);

	/* Hide default again: repeat swaps must reject cached frame and report uncovered. */
	ctx.default_visible = false;
	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 3U);

	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 4U);

	/* Same check when a custom sprite placement no longer fits after geometry change. */
	sprite = kvzalloc(struct_size(sprite, pixels, 16 * 16), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sprite);
	sprite->pixel_count = 16 * 16;
	kref_init(&sprite->ref);
	sprite->width = 16;
	sprite->height = 16;
	sprite->vis_w = 16;
	sprite->vis_h = 16;
	theme->sprites[CAPTURE_PRIVACY_SLOT_CAMERA] = sprite;

	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 5U);

	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 6U);

	dcp_indicator_release(dcp);
	capture_privacy_theme_put(theme);
}

static void dcp_indicator_v3_retry_colour_check_test(struct kunit *test)
{
	struct dcp_ind_swap_test_ctx ctx = {
		.theme_visible = true,
		.default_visible = false,
		.fail_theme_draw = true,
	};
	struct apple_dcp *dcp;
	struct dcp_camera_indicator *ci;
	struct capture_privacy_theme *theme;
	struct capture_privacy_look look = {
		.style = CAPTURE_PRIVACY_STYLE_DOT,
	};
	struct drm_crtc_state cs = {
		.active = true,
		.mode = { .hdisplay = 2560, .vdisplay = 1600 },
	};
	struct dcp_indicator_frame *frame;

	test->priv = &ctx;
	kunit_activate_static_stub(test, dcp_indicator_colour_visible,
				   dcp_ind_test_colour_visible_stub);
	kunit_activate_static_stub(test, dcp_indicator_theme_colour_visible,
				   dcp_ind_test_theme_colour_visible_stub);
	kunit_activate_static_stub(test, dcp_indicator_draw, dcp_ind_test_draw_stub);
	kunit_activate_static_stub(test, dcp_indicator_uncovered, dcp_ind_test_uncovered_stub);

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = kunit_device_register(test, "dcp-ind-retry");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dcp->dev));
	dcp->panel.width_mm = 286;
	dcp_indicator_init(dcp);
	ci = &dcp->camera_ind;
	INIT_WORK(&ci->notify, dcp_ind_test_notify_work);
	INIT_WORK(&ci->kick, dcp_ind_test_kick_work);

	theme = kzalloc_obj(*theme);
	KUNIT_ASSERT_NOT_NULL(test, theme);
	kref_init(&theme->ref);
	theme->seq = 8;
	theme->style = CAPTURE_PRIVACY_THEME_STYLE_DOT;
	theme->placement = CAPTURE_PRIVACY_PLACE_ABS;
	theme->pos_x = 2400;
	theme->pos_y = 1500;
	theme->dot_size_pt = 10;
	theme->camera_rgb = 0x38bdf8;
	look.theme = theme;

	ci->has_surf = true;
	ci->bound = true;
	ci->lit = true;
	KUNIT_ASSERT_EQ(test, dcp_cp_show(&ci->cp, DCP_IND_MASK_CAMERA, 1, &look), 0);

	/* Theme draw fails and default palette is hidden: no retry draw, report uncovered. */
	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.default_vis_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.default_draw_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 1U);

	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.default_vis_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.default_draw_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 2U);

	/* When default is visible, retry draws with force_default=true. */
	ctx.default_visible = true;
	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	KUNIT_EXPECT_TRUE(test, frame->geometry.force_default);
	KUNIT_EXPECT_EQ(test, ctx.default_draw_calls, 1U);
	dcp_indicator_frame_put(frame);

	/* Hiding default again must not reuse the cached retry frame. */
	ctx.default_visible = false;
	frame = dcp_indicator_swap_frame(dcp, &cs);
	KUNIT_EXPECT_NULL(test, frame);
	KUNIT_EXPECT_EQ(test, ctx.default_draw_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.uncovered_calls, 3U);

	dcp_indicator_release(dcp);
	capture_privacy_theme_put(theme);
}

struct dcp_ind_bind_test_ctx {
	unsigned int ready_calls;
	unsigned int lost_calls;
};

static void dcp_ind_test_clear_of_node(void *data)
{
	struct device *dev = data;

	dev->of_node = NULL;
}

static int dcp_ind_test_dummy_show(struct capture_privacy_provider *p, u32 kinds, u64 gen,
				   const struct capture_privacy_look *look)
{
	return 0;
}

static const struct capture_privacy_provider_ops dcp_ind_test_dummy_ops = {
	.show = dcp_ind_test_dummy_show,
};

static void dcp_ind_test_notify_ready_stub(struct capture_privacy_provider *cp)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_ind_bind_test_ctx *ctx = test->priv;
	struct dcp_camera_indicator *ci = container_of(cp, struct dcp_camera_indicator, cp);

	lockdep_assert_held(&ci->lock);
	ctx->ready_calls++;
	capture_privacy_output_ready(cp);
}

static void dcp_ind_test_notify_lost_stub(struct capture_privacy_provider *cp)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_ind_bind_test_ctx *ctx = test->priv;
	struct dcp_camera_indicator *ci = container_of(cp, struct dcp_camera_indicator, cp);

	lockdep_assert_held(&ci->lock);
	ctx->lost_calls++;
	capture_privacy_output_lost(cp);
}

static void dcp_indicator_bind_failure_rolls_back_bound_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dcp_camera_indicator *ci;
	struct apple_crtc *crtc;
	struct device_node *np;
	struct capture_privacy_provider blocker = {
		.ops = &dcp_ind_test_dummy_ops,
		.caps = CAPTURE_PRIVACY_CAP_CONFIRM,
	};

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	crtc = kunit_kzalloc(test, sizeof(*crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, crtc);
	np = kunit_kzalloc(test, sizeof(*np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_init(np);
	np->full_name = "dcp-ind-bind-fail-test";

	dcp->dev = kunit_device_register(test, "dcp-ind-bind-fail");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dcp->dev));
	dcp->crtc = crtc;
	dcp_indicator_init(dcp);
	ci = &dcp->camera_ind;
	INIT_WORK(&ci->notify, dcp_ind_test_notify_work);
	INIT_WORK(&ci->kick, dcp_ind_test_kick_work);
	ci->described = true;
	ci->has_surf = true;

	/* Missing of_node causes register() to fail (-EINVAL): bound must roll back. */
	dcp_indicator_bind(dcp);
	KUNIT_EXPECT_FALSE(test, ci->bound);
	KUNIT_EXPECT_FALSE(test, ci->cp_registered);

	/* Competing provider on the same fwnode causes -EBUSY: bound must roll back. */
	dcp->dev->of_node = np;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_ind_test_clear_of_node,
							dcp->dev), 0);
	blocker.panel = of_fwnode_handle(np);
	KUNIT_ASSERT_EQ(test, capture_privacy_provider_register(&blocker), 0);

	dcp_indicator_bind(dcp);
	KUNIT_EXPECT_FALSE(test, ci->bound);
	KUNIT_EXPECT_FALSE(test, ci->cp_registered);

	/* Once the competing provider detaches, a retry binds cleanly. */
	capture_privacy_provider_unregister(&blocker);
	dcp_indicator_bind(dcp);
	KUNIT_EXPECT_TRUE(test, ci->bound);
	KUNIT_EXPECT_TRUE(test, ci->cp_registered);
	KUNIT_EXPECT_NOT_NULL(test, ci->cp.priv);

	dcp_indicator_release(dcp);
	KUNIT_EXPECT_FALSE(test, ci->bound);
	KUNIT_EXPECT_FALSE(test, ci->cp_registered);
	KUNIT_EXPECT_NULL(test, ci->cp.priv);
}

static void dcp_indicator_bind_replays_lit_and_serializes_events_test(struct kunit *test)
{
	struct dcp_ind_bind_test_ctx ctx = {};
	struct apple_dcp *dcp;
	struct dcp_camera_indicator *ci;
	struct apple_crtc *crtc;
	struct device_node *np;
	struct dcp_indicator_frame *frame;
	struct capture_privacy_theme *theme;
	struct capture_privacy_look look = {
		.style = CAPTURE_PRIVACY_STYLE_AUTO,
	};

	test->priv = &ctx;
	kunit_activate_static_stub(test, dcp_indicator_notify_ready,
				   dcp_ind_test_notify_ready_stub);
	kunit_activate_static_stub(test, dcp_indicator_notify_lost,
				   dcp_ind_test_notify_lost_stub);

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	crtc = kunit_kzalloc(test, sizeof(*crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, crtc);
	np = kunit_kzalloc(test, sizeof(*np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_init(np);
	np->full_name = "dcp-ind-bind-lit-test";
	frame = kunit_kzalloc(test, sizeof(*frame), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	frame->fb.funcs = &dcp_indicator_fb_funcs;
	frame->shown.mask = DCP_IND_MASK_CAMERA;
	frame->shown.gen = 1;

	dcp->dev = kunit_device_register(test, "dcp-ind-bind-lit");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dcp->dev));
	dcp->dev->of_node = np;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_ind_test_clear_of_node,
							dcp->dev), 0);
	dcp->crtc = crtc;
	dcp_indicator_init(dcp);
	ci = &dcp->camera_ind;
	INIT_WORK(&ci->notify, dcp_ind_test_notify_work);
	INIT_WORK(&ci->kick, dcp_ind_test_kick_work);
	ci->described = true;
	ci->has_surf = true;

	/* CRTC lights before bind: bind must replay output_ready under ci->lock. */
	dcp_indicator_crtc_lit(dcp, true);
	KUNIT_EXPECT_TRUE(test, ci->lit);
	KUNIT_EXPECT_EQ(test, ctx.ready_calls, 0U);

	dcp_indicator_bind(dcp);
	KUNIT_EXPECT_TRUE(test, ci->bound);
	KUNIT_EXPECT_TRUE(test, ci->cp_registered);
	KUNIT_EXPECT_EQ(test, ctx.ready_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.lost_calls, 0U);

	/* Exercise live provider callbacks and core notifications under PROVE_LOCKING. */
	theme = kzalloc_obj(*theme);
	KUNIT_ASSERT_NOT_NULL(test, theme);
	kref_init(&theme->ref);
	theme->seq = 9;
	look.theme = theme;
	KUNIT_EXPECT_EQ(test, dcp_cp_show(&ci->cp, DCP_IND_MASK_CAMERA, 1, &look), 0);
	KUNIT_EXPECT_EQ(test, kref_read(&theme->ref), 2U);
	dcp_indicator_swap_done(dcp, &frame->fb);
	dcp_indicator_uncovered(dcp);

	dcp_indicator_crtc_lit(dcp, false);
	KUNIT_EXPECT_EQ(test, ctx.lost_calls, 1U);
	dcp_indicator_crtc_lit(dcp, true);
	KUNIT_EXPECT_EQ(test, ctx.ready_calls, 2U);

	/* Release clears cp_registered before unregister and drops retained theme ref. */
	dcp_indicator_release(dcp);
	KUNIT_EXPECT_FALSE(test, ci->bound);
	KUNIT_EXPECT_FALSE(test, ci->cp_registered);
	KUNIT_EXPECT_FALSE(test, ci->lit);
	KUNIT_EXPECT_EQ(test, kref_read(&theme->ref), 1U);

	/* Late show after release must not retain theme ref; late lit/dark must stay quiet. */
	KUNIT_EXPECT_EQ(test, dcp_cp_show(&ci->cp, DCP_IND_MASK_CAMERA, 2, &look), -ENODEV);
	KUNIT_EXPECT_EQ(test, kref_read(&theme->ref), 1U);
	dcp_indicator_crtc_lit(dcp, true);
	dcp_indicator_crtc_lit(dcp, false);
	KUNIT_EXPECT_EQ(test, ctx.ready_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.lost_calls, 1U);

	/* Re-binding while CRTC is dark must not replay output_ready. */
	dcp_indicator_bind(dcp);
	KUNIT_EXPECT_TRUE(test, ci->bound);
	KUNIT_EXPECT_TRUE(test, ci->cp_registered);
	KUNIT_EXPECT_EQ(test, ctx.ready_calls, 2U);

	dcp_indicator_release(dcp);
	capture_privacy_theme_put(theme);
}

/*
 * Stop at swap_start. Inspect what the real flush built, then feed the
 * scanout holder the slot mask and the completion separately.
 */
static void dcp_ind_test_start(struct apple_dcp *dcp, const struct dcp_method_entry *call,
			       dcp_callback_t cb, void *cookie)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_ind_swap_test_ctx *ctx = test->priv;

	KUNIT_EXPECT_STREQ(test, call->name, "dcpep_swap_start");
	ctx->starts++;
}

static void dcp_ind_test_drop_scanouts(void *data)
{
	struct apple_dcp *dcp = data;
	struct iomfb_scanout_h17p *s, *tmp;

	dcp_indicator_release(dcp);
	iomfb_queue_stop(dcp);
	guard(mutex)(&dcp->iomfb.lock);
	list_for_each_entry_safe(s, tmp, &dcp->iomfb.dropped, link) {
		list_del_init(&s->link);
		iomfb_scanout_put_h17p(dcp, s);
	}
	iomfb_scanout_put_h17p(dcp, dcp->iomfb.next_scanout);
	s = dcp->iomfb.scanout;
	dcp->iomfb.scanout = NULL;
	iomfb_scanout_put_h17p(dcp, s);
}

/* Queue input is immutable. The indicator request is sampled later. */
static void dcp_ind_test_flush(struct kunit *test, struct apple_dcp *dcp, u32 mask)
{
	struct dcp_ind_swap_test_ctx *ctx = test->priv;
	struct iomfb_atomic_input *in = &dcp->iomfb.flush_input;
	struct dcp_swap_submit_req_h17p *req = &dcp->swap.h17p;
	struct iomfb_scanout_h17p *next;
	struct dcp_indicator_frame *frame;
	unsigned int before = ctx->starts;

	next = kzalloc_obj(*next);
	KUNIT_ASSERT_NOT_NULL(test, next);
	INIT_LIST_HEAD(&next->link);
	next->fb[0] = in->fb[0];
	drm_framebuffer_get(next->fb[0]);
	scoped_guard(mutex, &dcp->iomfb.lock) {
		dcp->iomfb.next_scanout = next;
		dcp->iomfb.owner = current;
		iomfb_flush_input_v27(dcp, in);
		dcp->iomfb.owner = NULL;
		req->swap.swap_id = ctx->starts;
		iomfb_present_sent_h17p(dcp, req, NULL);
	}
	KUNIT_ASSERT_EQ(test, ctx->starts, before + 1);
	KUNIT_EXPECT_FALSE(test, req->surf_null[0]);
	KUNIT_EXPECT_EQ(test, req->surf_iova[0], in->iova[0]);
	KUNIT_EXPECT_EQ(test, !!req->surf_null[1], !mask);
	KUNIT_ASSERT_FALSE_MSG(test, req->surf[0].base.has_compr_info && !req->surf_null[1],
			       "compressed primary with indicator mask %#x", mask);
	frame = dcp_indicator_frame_of(next->fb[1]);
	KUNIT_ASSERT_EQ(test, !!frame, !!mask);
	if (frame) {
		KUNIT_EXPECT_EQ(test, frame->shown.mask, mask);
		KUNIT_EXPECT_EQ(test, frame->shown.gen, dcp->camera_ind.want.gen);
	}
}

static void dcp_ind_test_shown(struct kunit *test, struct apple_dcp *dcp, bool shown)
{
	struct dcp_ind_swap_test_ctx *ctx = test->priv;
	bool retire;

	scoped_guard(mutex, &dcp->iomfb.lock)
		retire = iomfb_present_complete_h17p(dcp, ctx->starts, shown);
	KUNIT_ASSERT_TRUE(test, retire);
	KUNIT_ASSERT_NULL(test, dcp->iomfb.next_scanout);
	KUNIT_ASSERT_NOT_NULL(test, dcp->iomfb.scanout);
}

static void dcp_ind_test_primary_free(struct kref *ref)
{
	KUNIT_FAIL(kunit_get_current_test(), "lost the test's primary framebuffer reference");
}

struct dcp_ind_test_display {
	struct drm_device drm;
	struct drm_framebuffer fb;
	struct drm_gem_dma_object obj;
};

/*
 * The capture can start before the primary flip, during its commit or
 * after the indicator has been sampled. It may end and start again before
 * the previous clear completes. An undisplayed clear still owes the panel
 * a null slot even though the retained scanout has no indicator.
 */
static void dcp_indicator_h17p_scanout_test(struct kunit *test)
{
	static const u8 visible[] = {
		DCP_IND_STATE_OFF, DCP_IND_STATE_CAMERA, DCP_IND_STATE_MIC, DCP_IND_STATE_BOTH,
		DCP_IND_STATE_MIC, DCP_IND_STATE_BOTH, DCP_IND_STATE_MIC, DCP_IND_STATE_BOTH,
	};
	struct dcp_ind_test_display *display;
	struct dcp_ind_swap_test_ctx ctx = {};
	struct drm_plane *plane;
	struct capture_privacy_look look = {};
	struct dcp_camera_indicator *ci;
	struct iomfb_atomic_input *in;
	struct drm_gem_dma_object *obj;
	struct drm_framebuffer *fb;
	struct apple_dcp *dcp;
	u64 gen = 0;
	unsigned int i, j;

	test->priv = &ctx;
	kunit_activate_static_stub(test, dcp_indicator_draw, dcp_ind_test_draw_stub);
	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dcp->dev);
	dcp->connector = kunit_kzalloc(test, sizeof(*dcp->connector), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->connector);
	dcp->connector->connected = true;
	dcp->mode_state.valid = true;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.v27_variant = DCP_V27_VARIANT_H17P;
	dcp->v27_methods = iomfb_v27_variant_methods("27.2.0", dcp->hw.v27_variant);
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_methods);
	dcp->hw.supports_interchange = true;
	set_bit(0, dcp->iomfb_surfaces);
	dcp->panel.width_mm = 286;
	dcp->test_push = dcp_ind_test_start;
	iomfb_queue_init(dcp);
	dcp_indicator_init(dcp);
	ci = &dcp->camera_ind;
	INIT_WORK(&ci->kick, dcp_ind_test_kick_work);
	ci->has_surf = true;
	ci->bound = true;
	ci->lit = true;
	ci->surf = 1;
	display = drm_kunit_helper_alloc_drm_device(test, dcp->dev, struct dcp_ind_test_display,
						    drm, DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, display);
	plane = apple_plane_init(&display->drm, 1, 0, true, true, false, false,
				 DRM_PLANE_TYPE_PRIMARY, dcp_supports_interchange(dcp),
				 true, false, true);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, plane);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_ind_test_drop_scanouts, dcp), 0);
	fb = &display->fb;
	kref_init(&fb->base.refcount);
	fb->base.free_cb = dcp_ind_test_primary_free;
	obj = &display->obj;
	fb->format = drm_format_info(DRM_FORMAT_XRGB2101010);
	fb->width = 1920;
	fb->height = 1080;
	fb->pitches[0] = fb->width * 4;
	fb->obj[0] = &obj->base;
	obj->base.size = SZ_16M;
	obj->dma_addr = SZ_16M;
	KUNIT_ASSERT_TRUE(test, drm_plane_has_format(plane, fb->format->format,
						     DRM_FORMAT_MOD_LINEAR));
	if (drm_plane_has_format(plane, fb->format->format, DRM_FORMAT_MOD_APPLE_INTERCHANGE))
		fb->modifier = DRM_FORMAT_MOD_APPLE_INTERCHANGE;
	in = &dcp->iomfb.flush_input;
	in->mode.hdisplay = fb->width;
	in->mode.vdisplay = fb->height;
	in->phys_mode = in->mode;
	in->enable = true;
	in->active = true;
	in->primary_only = true;
	in->primary_shown = true;
	in->slots = BIT(0);
	in->shown = BIT(0);
	in->fb[0] = fb;
	in->src_rect[0] = (struct dcp_rect){ .w = fb->width, .h = fb->height };
	in->dst_rect[0] = in->src_rect[0];
	KUNIT_ASSERT_EQ(test, apple_surface_describe(fb, true, DRM_COLOR_YCBCR_BT709,
						     DRM_COLOR_YCBCR_FULL_RANGE, 1, true,
						     &in->surf[0], &in->iova[0]), 0);

	static_assert(ARRAY_SIZE(visible) == CAPTURE_PRIVACY_KINDS + 1);
	for (i = 0; i < ARRAY_SIZE(visible); i++) {
		for (j = 0; j < ARRAY_SIZE(visible); j++) {
			/* A request between the input snapshot and its flush. */
			KUNIT_ASSERT_EQ(test, dcp_cp_show(&ci->cp, i, ++gen, &look), 0);
			dcp_ind_test_flush(test, dcp, i);
			/* A newer request cannot change the frame in flight. */
			KUNIT_ASSERT_EQ(test, dcp_cp_show(&ci->cp, j, ++gen, &look), 0);
			dcp_ind_test_shown(test, dcp, true);
			KUNIT_EXPECT_EQ(test, ci->visible.state, visible[i]);
			dcp_ind_test_flush(test, dcp, j);
			if (i || j)
				KUNIT_EXPECT_TRUE(test, dcp->swap.h17p.swap.swap_enabled & BIT(1));
			dcp_ind_test_shown(test, dcp, false);
			KUNIT_EXPECT_EQ(test, ci->visible.state, visible[i]);

			/* Retry the new image after a missed swap. */
			dcp_ind_test_flush(test, dcp, j);
			if (i || j)
				KUNIT_EXPECT_TRUE(test, dcp->swap.h17p.swap.swap_enabled & BIT(1));
			dcp_ind_test_shown(test, dcp, true);
			KUNIT_EXPECT_EQ(test, ci->visible.state, visible[j]);
			KUNIT_EXPECT_TRUE(test, list_empty(&dcp->iomfb.dropped));

			/* A dropped clear, then a request during the second clear. */
			KUNIT_ASSERT_EQ(test, dcp_cp_show(&ci->cp, 0, 0, &look), 0);
			dcp_ind_test_flush(test, dcp, 0);
			dcp_ind_test_shown(test, dcp, false);
			KUNIT_EXPECT_EQ(test, !list_empty(&dcp->iomfb.dropped), !!j);
			dcp_ind_test_flush(test, dcp, 0);
			KUNIT_EXPECT_EQ(test, !!(dcp->swap.h17p.swap.swap_enabled & BIT(1)), !!j);
			KUNIT_ASSERT_EQ(test, dcp_cp_show(&ci->cp, i, ++gen, &look), 0);
			dcp_ind_test_shown(test, dcp, true);
			KUNIT_EXPECT_TRUE(test, list_empty(&dcp->iomfb.dropped));
			KUNIT_EXPECT_EQ(test, ci->visible.state, DCP_IND_STATE_OFF);
			KUNIT_EXPECT_PTR_EQ(test, dcp->iomfb.scanout->fb[0], fb);
			/* One test reference and one held for scanout. */
			KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(fb), 2);
		}
	}
}

static struct kunit_case dcp_indicator_release_test_cases[] = {
	KUNIT_CASE(dcp_indicator_h17p_scanout_test),
	KUNIT_CASE(dcp_indicator_release_blocks_late_work_test),
	KUNIT_CASE(dcp_indicator_v3_validate_and_release_test),
	KUNIT_CASE(dcp_indicator_v3_fallback_colour_check_test),
	KUNIT_CASE(dcp_indicator_v3_retry_colour_check_test),
	KUNIT_CASE(dcp_indicator_bind_failure_rolls_back_bound_test),
	KUNIT_CASE(dcp_indicator_bind_replays_lit_and_serializes_events_test),
	{}
};

static struct kunit_suite dcp_indicator_release_test_suite = {
	.name = "apple-dcp-indicator-release",
	.test_cases = dcp_indicator_release_test_cases,
};

kunit_test_suite(dcp_indicator_release_test_suite);
/* of_node_init() in the bind tests uses of_node_ktype */
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
#endif
