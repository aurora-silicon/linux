// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Copyright (C) The Asahi Linux Contributors
 */

#ifndef __APPLE_PLANE_H__
#define __APPLE_PLANE_H__

#include <drm/drm_color_mgmt.h>
#include <drm/drm_plane.h>
#include <drm/drm_rect.h>

#include <linux/types.h>

#include "apple_panic.h"
#include "dcp-scale.h"
#include "iomfb_plane.h"

struct apple_plane {
	struct drm_plane base;
	u32 iomfb_surf;
	/* A cursor: DCP scans out its fb, or a padded shadow copy (see plane.c). */
	bool cursor;
	/* Cursor only: the plane's copy job and its late publication. */
	struct apple_cursor_queue *cursor_q;
#ifdef CONFIG_DRM_PANIC
	/* Primary only, under the panic lock: the state DCP was last given. */
	struct drm_plane_state *panic_state;
	struct apple_panic_target panic;
#endif
};

#define to_apple_plane(x) container_of(x, struct apple_plane, base)

struct apple_dcp;
struct dcp_fb_reference;
struct drm_crtc_state;
struct drm_framebuffer;
struct drm_format_info;
struct drm_mode_fb_cmd2;
struct apple_cursor_fb;
struct dma_fence;
struct drm_file;
struct drm_format_info;
struct drm_mode_fb_cmd2;

struct apple_plane_layout {
	struct dcp_image_layout image;
	u32 width;
	u32 height;
	u32 offset;
	u32 stride;
	u32 size;
	u32 tile_size;
};

struct apple_plane_state {
	struct drm_plane_state base;
	struct dcp_surface surf;
	struct dcp_rect src_rect;
	struct dcp_rect dst_rect;
	struct dcp_rect scaled_dst;
	bool has_scaled_dst;
	u64 iova;
	struct dcp_fb_reference *retirement;

	/*
	 * The layout atomic_check() validated for layout_fb, kept for
	 * atomic_update() of the same state. Not carried to a duplicate.
	 */
	struct apple_plane_layout layouts[DCP_SURF_MAX_PLANES];
	const struct drm_framebuffer *layout_fb;
	u32 buf_size;
	bool layout_element_geometry;
	bool layout_valid;
	/* Cursor only: the padded copy, and the fb and source rect it was made from. */
	struct drm_framebuffer *shadow;
	struct drm_framebuffer *shadow_src;
	struct drm_rect shadow_rect;
	/* Cursor only: viewport cached at atomic_check() for scaled/underscanned commits. */
	struct dcp_scale_viewport cursor_vp;
	bool cursor_scaled;
	/* Cursor only: the shadow was ready when this state was committed. */
	bool shadow_live;
	/* Cursor only: DCP scans out the fb itself, no shadow needed. */
	bool direct;
	/*
	 * Cursor only: a kernel commit of the plane as it is, which makes no
	 * new copy: a shadow copied too late, or a cursor change DCP lacks.
	 */
	bool publish;
	/* Cursor only: the copy job, queued once the commit swapped its state. */
	struct apple_cursor_fb *job;
	/* Cursor only, direct: the fences the commit waits for, and the in-fence. */
	struct dma_fence *wait_fence;
	struct dma_fence *in_fence;
	/* Cursor only, direct: a fence failed or did not signal in time. */
	bool unready;
	/* Cursor only: the in-fence the plane's image came with, and that image. */
	struct dma_fence *producer;
	struct drm_framebuffer *producer_fb;
};

#define to_apple_plane_state(x) container_of(x, struct apple_plane_state, base)

int apple_surface_describe(struct drm_framebuffer *fb, bool premultiplied,
			   enum drm_color_encoding encoding, enum drm_color_range range,
			   u32 surface_id, bool element_geometry,
			   struct dcp_surface *surf, u64 *iova);
bool apple_crtc_overlays_xrgb8888(const struct drm_crtc_state *crtc_state);
struct drm_framebuffer *apple_plane_scanout_fb(struct drm_plane_state *state);
struct drm_framebuffer *apple_plane_reserve_fb(struct drm_plane_state *state);
void apple_cursor_queue_job(struct drm_plane *plane,
			    struct drm_plane_state *new_state);
void apple_cursor_commit_tail(struct drm_plane *plane,
			      struct drm_atomic_commit *commit,
			      struct drm_plane_state *old_state,
			      struct drm_plane_state *new_state);
void apple_cursor_quiesce(struct drm_device *dev);
void apple_cursor_resync_later(struct drm_crtc *crtc);
struct drm_framebuffer *
apple_cursor_src_fb_create(struct drm_device *dev, struct drm_file *file,
			   const struct drm_format_info *info,
			   const struct drm_mode_fb_cmd2 *mode_cmd, bool dirty);

struct drm_plane *apple_plane_init(struct drm_device *dev,
				   unsigned long possible_crtcs,
				   u32 iomfb_surf,
				   bool supports_l10r,
				   bool supports_xrgb2101010,
				   bool xrgb_is_alpha,
				   bool xrgb_opaque_x,
				   enum drm_plane_type type,
				   bool interchange,
				   bool premultiplied, bool native26,
				   bool element_geometry);
struct drm_plane *apple_plane_init_v14_7(struct drm_device *dev,
					 unsigned long possible_crtcs,
					 u32 iomfb_surf,
					 enum drm_plane_type type,
					 bool internal_v14_7);

struct drm_plane *apple_plane_init_cursor(struct drm_device *dev,
					  unsigned long possible_crtcs,
					  u32 iomfb_surf);

/* T8132 internal panel: the qualified single-surface firmware profile. */
struct drm_plane *apple_plane_init_v26_6(struct drm_device *dev,
				      unsigned long possible_crtcs, u32 iomfb_surf);

#if IS_ENABLED(CONFIG_KUNIT)
extern const struct drm_plane_helper_funcs apple_primary_plane_helper_funcs;
bool apple_overlay_blocked(struct apple_dcp *dcp,
			   const struct drm_atomic_commit *commit,
			   const struct drm_plane_state *old,
			   const struct drm_plane_state *new);
const u32 *apple_plane_primary_formats(bool supports_l10r,
				       bool supports_xrgb2101010,
				       bool xrgb_is_alpha, bool xrgb_opaque_x,
				       bool native26, u32 *num_fmts);
#endif

int apple_plane_get_fb_layout(struct drm_framebuffer *fb, bool element_geometry,
			      struct apple_plane_layout *planes, u32 *buf_size);
int apple_plane_fb_extent(const struct drm_format_info *fmt,
			  const struct drm_mode_fb_cmd2 *mode_cmd, u64 *end);

#endif /* __APPLE_PLANE_H__ */
