// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Copyright (C) The Asahi Linux Contributors
 */

#include <drm/drm_atomic_uapi.h>

#include "plane.h"
#include "dcp.h"

#include "dcp.h"
#include "dcp-internal.h"
#include "iomfb_internal.h"

#include "iomfb_plane.h"
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_panic_helper.h>
#include <drm/drm_plane.h>

#include <kunit/visibility.h>
#include <linux/align.h>
#include <linux/completion.h>
#include <linux/dma-buf.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-array.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/dma-resv.h>
#include <linux/iosys-map.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

/* dma_buf_vmap_unlocked() for imported cursor framebuffers */
MODULE_IMPORT_NS("DMA_BUF");

#define APPLE_GPU_CACHELINE	16
/* AVD aligns each region of a P030 (V4L2 AX03) Interchange image to this. */
#define APPLE_IX_P030_ALIGN	128
#define FRAC_16_16(mult, div)    (((mult) << 16) / (div))

/*
 * Bits per pixel of a plane in its Interchange tiles, which hold their
 * pixels without padding. A format block that holds a whole number of
 * bits per pixel gives that number.
 *
 * P030 puts three 10-bit samples and 2 padding bits in each 32-bit
 * block. Its Interchange image, as AVD writes it and DCP reads it as the
 * compressed form of p420, has no padding: 10 bits per Y sample and 20
 * bits per CbCr pair. P230 uses the same block, but its Interchange
 * packing is not known, so it stays linear.
 */
static int apple_plane_ix_bpp(const struct drm_format_info *fmt, u32 plane,
			      u32 *bpp)
{
	u32 bw = drm_format_info_block_width(fmt, plane);
	u32 bh = drm_format_info_block_height(fmt, plane);
	u32 bits = fmt->char_per_block[plane] * 8;
	u32 block_pixels;

	if (fmt->format == DRM_FORMAT_P030) {
		*bpp = plane ? 20 : 10;
		return 0;
	}

	if (!bw || !bh || check_mul_overflow(bw, bh, &block_pixels) || !bits ||
	    bits % block_pixels)
		return -EINVAL;
	*bpp = bits / block_pixels;

	return 0;
}

static bool apple_plane_is_ix_p030(const struct drm_format_info *fmt,
				   u64 modifier)
{
	return fmt->format == DRM_FORMAT_P030 &&
	       modifier == DRM_FORMAT_MOD_APPLE_INTERCHANGE;
}

/*
 * Whether a plane can scan out @fmt as Interchange. P030 goes to DCP as
 * p420 with its element geometry, which only firmware 27 surfaces carry;
 * the surface of older firmware describes it as 1x1 elements of 1 byte,
 * which has not been verified, so P030 Interchange stays off there.
 */
static bool apple_plane_ix_supported(const struct drm_format_info *fmt,
				     bool element_geometry)
{
	u32 bpp;

	if (fmt->format == DRM_FORMAT_P030 && !element_geometry)
		return false;
	for (u32 i = 0; i < fmt->num_planes; i++)
		if (apple_plane_ix_bpp(fmt, i, &bpp))
			return false;

	return true;
}

static bool apple_plane_mod_supported(struct drm_plane *plane, u32 format,
				      u64 modifier, bool element_geometry)
{
	const struct drm_format_info *fmt = drm_format_info(format);
	unsigned int i;

	if (!fmt)
		return false;

	/* The callback replaces DRM's generic modifier-list validation. */
	for (i = 0; i < plane->modifier_count; i++)
		if (modifier == plane->modifiers[i])
			break;
	if (i == plane->modifier_count)
		return false;

	switch (modifier) {
	case DRM_FORMAT_MOD_LINEAR:
	case DRM_FORMAT_MOD_INVALID:
		return true;
	case DRM_FORMAT_MOD_APPLE_INTERCHANGE:
		return apple_plane_ix_supported(fmt, element_geometry);
	default:
		return false;
	}
}

static bool apple_plane_format_mod_supported(struct drm_plane *plane,
					     u32 format, u64 modifier)
{
	return apple_plane_mod_supported(plane, format, modifier, false);
}

/* For a plane whose DCP surface carries element geometry. */
static bool apple_plane_format_mod_supported_eg(struct drm_plane *plane,
						u32 format, u64 modifier)
{
	return apple_plane_mod_supported(plane, format, modifier, true);
}

static int apple_get_ix_layout(u32 width, u32 height,
			       const struct drm_format_info *fmt, u32 plane,
			       struct apple_plane_layout *out)
{
	struct dcp_image_layout *layout = &out->image;
	u32 bpp, tile_bits, meta_tile_w, meta_tile_h, tiles, bytes, align;
	int ret;

	ret = apple_plane_ix_bpp(fmt, plane, &bpp);
	if (ret)
		return ret;

	/*
	 * Compression subtiles are always 16x16 with 8 bytes of metadata,
	 * but IOMFB requires values relative to the image tile dimensions.
	 */
	if (fmt->is_yuv && plane == 0) {
		layout->tile_w = 32;
		layout->tile_h = 32;
		layout->meta_tile_bytes = 32;
	} else {
		layout->tile_w = 16;
		layout->tile_h = 16;
		layout->meta_tile_bytes = 8;
	}

	layout->width_tiles = (width - 1) / layout->tile_w + 1;
	layout->height_tiles = (height - 1) / layout->tile_h + 1;
	/*
	 * A tile is a whole number of bytes: 1280 for a 32x32 P030 Y tile at
	 * 10 bits, 640 for a 16x16 P030 CbCr tile at 20 bits.
	 */
	if (check_mul_overflow(layout->tile_w * layout->tile_h, bpp,
			       &tile_bits) || tile_bits % 8)
		return -EINVAL;
	layout->tile_bytes = tile_bits / 8;
	/*
	 * Each plane's tiles, and then its metadata, start on a region
	 * boundary. AVD writes P030 with 128-byte regions (a 128x64 image
	 * ends at 15744); other Interchange surfaces use the GPU cache line.
	 */
	align = fmt->format == DRM_FORMAT_P030 ? APPLE_IX_P030_ALIGN :
						 APPLE_GPU_CACHELINE;
	if (layout->tile_bytes > U16_MAX ||
	    check_mul_overflow(layout->width_tiles, layout->tile_bytes,
			       &out->stride) ||
	    check_mul_overflow(out->stride, layout->height_tiles, &bytes) ||
	    check_add_overflow(bytes, align - 1, &bytes))
		return -EINVAL;
	layout->meta_offset = bytes & ~(align - 1);

	/* The rounded dimensions and all wire-format sizes must fit u32. */
	if (width > BIT(31) || height > BIT(31))
		return -EINVAL;
	meta_tile_w = DIV_ROUND_UP(roundup_pow_of_two(width), layout->tile_w);
	meta_tile_h = DIV_ROUND_UP(roundup_pow_of_two(height), layout->tile_h);
	if (check_mul_overflow(meta_tile_w, meta_tile_h, &tiles) ||
	    check_mul_overflow(tiles, layout->meta_tile_bytes, &bytes) ||
	    check_add_overflow(bytes, align - 1, &bytes))
		return -EINVAL;
	layout->meta_size = bytes & ~(align - 1);
	if (check_add_overflow(layout->meta_offset, layout->meta_size,
			       &out->size))
		return -EINVAL;
	out->tile_size = layout->tile_bytes;

	return 0;
}

/*
 * The surface stride given to DCP. A P030 pitch counts 4 bytes per 3
 * pixels with padding, which matches no row of the dense Interchange
 * tiles, so P030 Interchange gives the Y tile row stride the planes are
 * built from (307200 bytes at 7680 wide). Other surfaces keep their Y
 * pitch.
 */
static u32 apple_plane_dcp_stride(const struct drm_framebuffer *fb,
				  const struct apple_plane_layout *planes)
{
	if (apple_plane_is_ix_p030(fb->format, fb->modifier))
		return planes[0].stride;

	return fb->pitches[0];
}

static bool apple_plane_element_geometry(struct drm_crtc *crtc)
{
	struct apple_dcp *dcp = platform_get_drvdata(to_apple_crtc(crtc)->dcp);

	return dcp_surface_element_geometry(dcp);
}

/*
 * Lay out every plane relative to plane 0. Framebuffer creation, the
 * atomic check and the surface update all use this, so the buffer that
 * was admitted is the buffer DCP is told about.
 *
 * Interchange planes do not use the pitches: each plane is its tiles
 * followed by its metadata, sized from the tile layout. They must follow
 * each other in plane order without overlap, so no plane's data or
 * metadata is read as part of another plane. *buf_size is the furthest
 * plane end, data and metadata included.
 */
static int apple_plane_layout(const struct drm_format_info *fmt, u32 width,
			      u32 height, u64 modifier, const u32 *pitches,
			      const u32 *offsets, bool element_geometry,
			      struct apple_plane_layout *planes, u32 *buf_size)
{
	u32 end, prev_end = 0;
	int ret;

	if (!width || !height || !fmt->hsub || !fmt->vsub ||
	    !fmt->num_planes || fmt->num_planes > DCP_SURF_MAX_PLANES)
		return -EINVAL;

	*buf_size = 0;
	for (u32 i = 0; i < fmt->num_planes; i++) {
		struct apple_plane_layout *p = &planes[i];

		if (offsets[i] < offsets[0])
			return -EINVAL;
		*p = (struct apple_plane_layout){
			.width = i ? DIV_ROUND_UP_ULL(width, fmt->hsub) : width,
			.height = i ? DIV_ROUND_UP_ULL(height, fmt->vsub) :
				      height,
			.offset = offsets[i] - offsets[0],
		};
		if (!p->width || !p->height)
			return -EINVAL;

		switch (modifier) {
		case DRM_FORMAT_MOD_APPLE_INTERCHANGE:
			ret = apple_get_ix_layout(p->width, p->height, fmt, i,
						  p);
			if (ret)
				return ret;
			if (p->offset < prev_end ||
			    (apple_plane_is_ix_p030(fmt, modifier) &&
			     !IS_ALIGNED(offsets[i], APPLE_IX_P030_ALIGN)))
				return -EINVAL;
			break;
		case DRM_FORMAT_MOD_INVALID:
		case DRM_FORMAT_MOD_LINEAR:
			if (!pitches[i] || pitches[i] & 63 ||
			    check_mul_overflow(p->height, pitches[i], &p->size))
				return -EINVAL;
			p->image.tile_w = drm_format_info_block_width(fmt, i);
			p->image.tile_h = drm_format_info_block_height(fmt, i);
			/* tile_size is bytes per element, not pixels. */
			p->tile_size = element_geometry ? fmt->char_per_block[i] :
				       p->image.tile_w * p->image.tile_h;
			p->stride = pitches[i];
			break;
		default:
			return -EINVAL;
		}

		if (check_add_overflow(p->offset, p->size, &end))
			return -EINVAL;
		prev_end = end;
		*buf_size = max(*buf_size, end);
	}

	return 0;
}

/* The end of the surface in its GEM object, for framebuffer creation. */
int apple_plane_fb_extent(const struct drm_format_info *fmt,
			  const struct drm_mode_fb_cmd2 *mode_cmd, u64 *end)
{
	struct apple_plane_layout layouts[DCP_SURF_MAX_PLANES];
	u32 buf_size;
	int ret;

	ret = apple_plane_layout(fmt, mode_cmd->width, mode_cmd->height,
				 mode_cmd->modifier[0], mode_cmd->pitches,
				 mode_cmd->offsets, false, layouts, &buf_size);
	if (ret)
		return ret;
	*end = (u64)mode_cmd->offsets[0] + buf_size;

	return 0;
}

static int apple_plane_get_fb_layout(struct drm_framebuffer *fb,
				     bool element_geometry,
				     struct apple_plane_layout *planes,
				     u32 *buf_size)
{
	const struct drm_format_info *fmt = fb->format;
	struct drm_gem_dma_object *first;
	int ret;

	if (!fmt->num_planes || fmt->num_planes > DCP_SURF_MAX_PLANES)
		return -EINVAL;
	first = drm_fb_dma_get_gem_obj(fb, 0);
	if (!first)
		return -EINVAL;
	/* DCP currently uses one GEM object for the whole surface. */
	for (u32 i = 1; i < fmt->num_planes; i++)
		if (drm_fb_dma_get_gem_obj(fb, i) != first)
			return -EINVAL;
	if (fb->modifier == DRM_FORMAT_MOD_APPLE_INTERCHANGE &&
	    !apple_plane_ix_supported(fmt, element_geometry))
		return -EINVAL;

	ret = apple_plane_layout(fmt, fb->width, fb->height, fb->modifier,
				 fb->pitches, fb->offsets, element_geometry,
				 planes, buf_size);
	if (ret)
		return ret;

	/*
	 * Keep every DCP read inside the object. *buf_size is the furthest
	 * plane end, so this bounds each plane's data and, for Interchange,
	 * its metadata (which ends the plane), and the surface size DCP is
	 * given.
	 */
	if ((u64)fb->offsets[0] + *buf_size > first->base.size)
		return -EINVAL;

	/* DCP reads every P030 Interchange region from a 128-byte boundary. */
	if (apple_plane_is_ix_p030(fmt, fb->modifier))
		for (u32 i = 0; i < fmt->num_planes; i++)
			if (!IS_ALIGNED(first->dma_addr + fb->offsets[i],
					APPLE_IX_P030_ALIGN))
				return -EINVAL;

	return 0;
}

static bool apple_plane_is_scaled(const struct apple_dcp *target,
				  const struct drm_crtc_state *crtc_state,
				  bool underscan)
{
	const struct drm_display_mode *phys = dcp_crtc_phys_mode(crtc_state);

	return target && dcp_scaling_supported(target) &&
	       phys->hdisplay && phys->vdisplay &&
	       (underscan ||
		crtc_state->mode.hdisplay != phys->hdisplay ||
		crtc_state->mode.vdisplay != phys->vdisplay);
}

static int apple_plane_map_scaled(const struct drm_plane_state *state,
				  const struct drm_crtc_state *crtc_state,
				  const struct dcp_scale_viewport *vp,
				  struct dcp_rect *dst)
{
	return dcp_scale_map_dst_rect(vp, crtc_state->mode.hdisplay,
				      crtc_state->mode.vdisplay,
				      state->dst.x1, state->dst.y1,
				      state->dst.x2, state->dst.y2, dst);
}

static int apple_plane_scaled_viewport(struct apple_dcp *target,
				       const struct drm_crtc_state *crtc_state,
				       struct drm_crtc *crtc,
				       struct drm_atomic_commit *commit,
				       const struct drm_display_mode **phys_out,
				       struct dcp_scale_viewport *vp)
{
	const struct drm_display_mode *phys = dcp_crtc_phys_mode(crtc_state);
	unsigned int scaling_mode = dcp_commit_scaling_mode(target, crtc, commit);
	u32 hborder, vborder;
	int ret;

	ret = dcp_scale_compute_viewport(crtc_state->mode.hdisplay,
					 crtc_state->mode.vdisplay,
					 phys->hdisplay, phys->vdisplay,
					 scaling_mode, vp);
	if (ret)
		return ret;

	if (apple_commit_underscan(target, crtc, commit, &hborder, &vborder)) {
		hborder = dcp_scale_underscan_border(phys->hdisplay, hborder);
		hborder = dcp_scale_limit_border(crtc_state->mode.hdisplay, vp->w,
						 phys->hdisplay, hborder);
		vborder = dcp_scale_underscan_border(phys->vdisplay, vborder);
		vborder = dcp_scale_limit_border(crtc_state->mode.vdisplay, vp->h,
						 phys->vdisplay, vborder);
		ret = dcp_scale_inset_viewport(vp, phys->hdisplay, phys->vdisplay,
					       hborder, vborder);
		if (ret)
			return ret;
	}

	if (phys_out)
		*phys_out = phys;
	return 0;
}

static u32 apple_plane_format_bpp(const struct drm_format_info *fmt)
{
	u32 total_bits = 0;

	if (!fmt || !fmt->num_planes)
		return DCP_SCALE_MIN_RGB_BPP;
	for (u32 i = 0; i < fmt->num_planes; i++) {
		u32 bw = drm_format_info_block_width(fmt, i);
		u32 bh = drm_format_info_block_height(fmt, i);
		u32 div = bw * bh;

		if (i)
			div *= fmt->hsub * fmt->vsub;
		if (!div)
			return DCP_SCALE_MAX_RGB_BPP;
		total_bits += DIV_ROUND_UP(fmt->char_per_block[i] * 8U, div);
	}
	return max(DIV_ROUND_UP(total_bits, 8U), 1U);
}

static int apple_plane_check_scaled(struct apple_dcp *target,
				    struct drm_plane_state *new_plane_state,
				    const struct drm_crtc_state *crtc_state,
				    struct drm_atomic_commit *commit)
{
	struct apple_plane_state *apple_state = to_apple_plane_state(new_plane_state);
	const struct drm_display_mode *phys = dcp_crtc_phys_mode(crtc_state);
	struct dcp_scale_limits lim = dcp_scale_limits_for_mode(target, phys);
	u32 bpp = apple_plane_format_bpp(new_plane_state->fb ?
					 new_plane_state->fb->format : NULL);
	u32 phys_clock = phys->clock > 0 ? phys->clock : 0;
	struct drm_rect src;
	unsigned int scaling_mode =
		dcp_commit_scaling_mode(target, new_plane_state->crtc, commit);
	struct dcp_scale_viewport vp;
	struct dcp_rect src_rect, phys_dst, full_dst;
	u32 hborder, vborder;
	int ret;

	drm_rect_fp_to_int(&src, &new_plane_state->src);
	if (src.x1 < 0 || src.y1 < 0 ||
	    drm_rect_width(&src) <= 0 || drm_rect_height(&src) <= 0)
		return -ERANGE;

	src_rect = (struct dcp_rect){
		.x = src.x1,
		.y = src.y1,
		.w = drm_rect_width(&src),
		.h = drm_rect_height(&src),
	};

	ret = dcp_scale_compute_viewport(crtc_state->mode.hdisplay,
					 crtc_state->mode.vdisplay,
					 phys->hdisplay, phys->vdisplay,
					 scaling_mode, &vp);
	if (ret)
		return ret;

	ret = apple_plane_map_scaled(new_plane_state, crtc_state, &vp, &phys_dst);
	if (ret)
		return ret;

	ret = dcp_scale_validate_hw_rect(&src_rect, &phys_dst,
					 phys->hdisplay, phys->vdisplay, &lim);
	if (ret)
		return ret;
	ret = dcp_scale_validate_hw_bw(&src_rect, &phys_dst, bpp,
				       phys_clock, phys->htotal, &lim);
	if (ret)
		return ret;

	/* A plane that fits without underscan is then fitted inside the borders. */
	if (apple_commit_underscan(target, new_plane_state->crtc, commit,
				   &hborder, &vborder)) {
		hborder = dcp_scale_underscan_border(phys->hdisplay, hborder);
		hborder = dcp_scale_limit_border(crtc_state->mode.hdisplay, vp.w,
						 phys->hdisplay, hborder);
		vborder = dcp_scale_underscan_border(phys->vdisplay, vborder);
		vborder = dcp_scale_limit_border(crtc_state->mode.vdisplay, vp.h,
						 phys->vdisplay, vborder);
		ret = dcp_scale_inset_viewport(&vp, phys->hdisplay, phys->vdisplay,
					       hborder, vborder);
		if (ret)
			return ret;
		full_dst = phys_dst;
		ret = apple_plane_map_scaled(new_plane_state, crtc_state, &vp, &phys_dst);
		if (ret)
			return ret;
		dcp_scale_keep_min_dst(&phys_dst, &src_rect, &full_dst,
				       phys->hdisplay, phys->vdisplay);
		ret = dcp_scale_validate_hw_rect(&src_rect, &phys_dst,
						 phys->hdisplay, phys->vdisplay, &lim);
		if (ret)
			return ret;
		ret = dcp_scale_validate_hw_bw(&src_rect, &phys_dst, bpp,
					       phys_clock, phys->htotal, &lim);
		if (ret)
			return ret;
	}

	apple_state->scaled_dst = phys_dst;
	apple_state->has_scaled_dst = true;
	return 0;
}

/* Whether @new asks for the picture and the place that @old has. */
static bool apple_plane_same_request(const struct drm_plane_state *old,
				     const struct drm_plane_state *new)
{
	return old->crtc == new->crtc && old->fb == new->fb &&
	       old->crtc_x == new->crtc_x && old->crtc_y == new->crtc_y &&
	       old->crtc_w == new->crtc_w && old->crtc_h == new->crtc_h &&
	       old->src_x == new->src_x && old->src_y == new->src_y &&
	       old->src_w == new->src_w && old->src_h == new->src_h;
}

/*
 * No layer is left for the auxiliary overlay while the capture indicator is on
 * (iomfb_overlay_yields_h17p()): a commit must not turn it on, move it or give
 * it a new picture, so that the compositor draws it on the primary. The
 * driver's own commits, a mode set, and resume present the overlay as it was,
 * which must not fail.
 */
VISIBLE_IF_KUNIT bool apple_overlay_blocked(struct apple_dcp *dcp,
					    const struct drm_atomic_commit *commit,
					    const struct drm_plane_state *old,
					    const struct drm_plane_state *new)
{
	if (!dcp->overlay_has_surf || new->plane->type != DRM_PLANE_TYPE_OVERLAY ||
	    to_apple_plane(new->plane)->iomfb_surf != dcp->overlay_surf)
		return false;
	if (commit->duplicated ||
	    (old && old->visible && apple_plane_same_request(old, new)))
		return false;
	return dcp_indicator_wanted(dcp);
}

static int apple_plane_atomic_check(struct drm_plane *plane,
				    struct drm_atomic_commit *commit)
{
	struct drm_plane_state *new_plane_state;
	struct apple_plane_state *apple_state;
	struct drm_crtc_state *crtc_state;
	struct platform_device *pdev;
	struct apple_dcp *target;
	struct drm_framebuffer *fb;
	struct drm_rect *dst, src;
	u32 src_w, src_h, dst_w, dst_h;
	bool scaled, element_geometry;
	int ret;

	new_plane_state = drm_atomic_get_new_plane_state(commit, plane);
	apple_state = to_apple_plane_state(new_plane_state);
	apple_state->has_scaled_dst = false;
	apple_state->layout_valid = false;

	if (!new_plane_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_crtc_state(commit, new_plane_state->crtc);
	if (IS_ERR(crtc_state))
		return PTR_ERR(crtc_state);

	pdev = to_apple_crtc(new_plane_state->crtc)->dcp;
	target = pdev ? platform_get_drvdata(pdev) : NULL;
	fb = new_plane_state->fb;

	if (target && dcp_is_ext26(target) && fb && !iomfb_ext26_backing_fresh(target, fb))
		return -EINVAL;
	if (target && dcp_is_ext26(target) && fb &&
	    (plane->type != DRM_PLANE_TYPE_PRIMARY || fb->format->format != DRM_FORMAT_XRGB8888 ||
	     fb->modifier != DRM_FORMAT_MOD_LINEAR || fb->offsets[0] ||
	     crtc_state->vrr_enabled || new_plane_state->rotation != DRM_MODE_ROTATE_0 ||
	     new_plane_state->src_x || new_plane_state->src_y ||
	     new_plane_state->src_w != ((u32)crtc_state->mode.hdisplay << 16) ||
	     new_plane_state->src_h != ((u32)crtc_state->mode.vdisplay << 16) ||
	     new_plane_state->crtc_x || new_plane_state->crtc_y ||
	     new_plane_state->crtc_w != crtc_state->mode.hdisplay ||
	     new_plane_state->crtc_h != crtc_state->mode.vdisplay ||
	     fb->width != crtc_state->mode.hdisplay || fb->height != crtc_state->mode.vdisplay))
		return -EINVAL;

	scaled = apple_plane_is_scaled(target, crtc_state,
				       apple_commit_underscan(target, new_plane_state->crtc,
							      commit, NULL, NULL));

	/*
	 * DCP limits downscaling to 2x and upscaling to 4x. Attempting to
	 * scale outside these bounds errors out when swapping.
	 *
	 * This function also takes care of clipping the src/dest rectangles,
	 * which is required for correct operation. Partially off-screen
	 * surfaces may appear corrupted.
	 *
	 * H17P's external pipe rejects scaling and requires the primary
	 * to cover the frame. Check both here so a TEST_ONLY commit can
	 * fall back to composition. A 1:1 crop covering the CRTC is fine.
	 * The rule is the same on firmware 27 (hw.single_full_frame).
	 */
	if (target && (dcp_is_external_h17p(target) || target->hw.single_full_frame))
		ret = drm_atomic_helper_check_plane_state(new_plane_state, crtc_state,
							  DRM_PLANE_NO_SCALING,
							  DRM_PLANE_NO_SCALING,
							  plane->type != DRM_PLANE_TYPE_PRIMARY,
							  true);
	else
		ret = drm_atomic_helper_check_plane_state(new_plane_state, crtc_state,
							  scaled ? 1 : FRAC_16_16(1, 4),
							  scaled ? INT_MAX : FRAC_16_16(2, 1),
							  true, true);
	if (ret < 0)
		return ret;

	element_geometry = apple_plane_element_geometry(new_plane_state->crtc);
	ret = apple_plane_get_fb_layout(new_plane_state->fb, element_geometry,
					apple_state->layouts,
					&apple_state->buf_size);
	if (ret)
		return ret;
	apple_state->layout_fb = new_plane_state->fb;
	apple_state->layout_element_geometry = element_geometry;
	apple_state->layout_valid = true;

	if (!new_plane_state->visible)
		return 0;

	if (target &&
	    apple_overlay_blocked(target, commit,
				  drm_atomic_get_old_plane_state(commit, plane),
				  new_plane_state))
		return -EINVAL;

	if (scaled)
		return apple_plane_check_scaled(target, new_plane_state,
						crtc_state, commit);

	/*
	 * DCP does not allow a surface to clip off the screen, and will crash
	 * if any blended surface is smaller than 32x32. Reject the atomic op
	 * if the plane will crash DCP.
	 *
	 * This is most pertinent to cursors. Userspace should fall back to
	 * software cursors if the plane check is rejected.
	 */
	dst = &new_plane_state->dst;
	if (drm_rect_width(dst) < 32 || drm_rect_height(dst) < 32) {
		dev_err_once(commit->dev->dev,
			"Plane operation would have crashed DCP! Rejected!\n\
			DCP requires 32x32 of every plane to be within screen space.\n\
			Your compositor asked to overlay [%dx%d, %dx%d] on %dx%d.\n\
			This is not supported, and your compositor should have\n\
			switched to software compositing when this operation failed.\n\
			You should not have noticed this at all. If your screen\n\
			froze/hitched, or your compositor crashed, please report\n\
			this to the your compositor's developers. We will not\n\
			throw this error again until you next reboot.\n",
			dst->x1, dst->y1, dst->x2, dst->y2,
			crtc_state->mode.hdisplay, crtc_state->mode.vdisplay);
		return -EINVAL;
	}

	/*
	 * Validate the post-clip integer pixel rectangles that
	 * drm_to_dcp_rect_fp() submits on the wire: clipping or fractional
	 * source coordinates can truncate src below dst / 4 after the helper's
	 * fixed-point scaling check.
	 */
	drm_rect_fp_to_int(&src, &new_plane_state->src);
	if (drm_rect_width(&src) <= 0 || drm_rect_height(&src) <= 0)
		return -ERANGE;

	src_w = drm_rect_width(&src);
	src_h = drm_rect_height(&src);
	dst_w = drm_rect_width(dst);
	dst_h = drm_rect_height(dst);
	if ((u64)dst_w > (u64)src_w * 4 || (u64)dst_h > (u64)src_h * 4 ||
	    (u64)src_w > (u64)dst_w * 2 || (u64)src_h > (u64)dst_h * 2)
		return -ERANGE;

	if (target && dcp_scaling_supported(target) &&
	    (src_w != dst_w || src_h != dst_h)) {
		const struct drm_display_mode *phys = dcp_crtc_phys_mode(crtc_state);
		struct dcp_scale_limits lim = dcp_scale_limits_for_mode(target, phys);
		struct dcp_rect src_rect = { .w = src_w, .h = src_h };
		struct dcp_rect dst_rect = { .w = dst_w, .h = dst_h };
		u32 bpp = apple_plane_format_bpp(fb ? fb->format : NULL);

		ret = dcp_scale_validate_hw_bw(&src_rect, &dst_rect, bpp,
					       phys->clock > 0 ? phys->clock : 0,
					       phys->htotal, &lim);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * Whether @crtc_state shows an overlay together with an XRGB8888 or XBGR8888
 * primary. Once a swap has a second surface, firmware 27 blends the primary as
 * well and takes its fourth byte as straight alpha: with the X = R that AGX
 * stores there, colours with little red turn black (linux#7089). DCP has no
 * format that ignores that byte, and is_premultiplied, set for these formats,
 * does not help. XRGB2101010 is not affected.
 *
 * Every plane is fixed to one CRTC, and a commit with @crtc_state holds that
 * CRTC's lock, so the state of a plane outside the commit can be read here.
 */
bool apple_crtc_overlays_xrgb8888(const struct drm_crtc_state *crtc_state)
{
	const struct drm_plane_state *state;
	bool xrgb = false, overlay = false;
	struct drm_plane *plane;

	drm_atomic_crtc_state_for_each_plane_state(plane, state, crtc_state) {
		if (!state->visible || !state->fb)
			continue;
		if (plane->type == DRM_PLANE_TYPE_PRIMARY)
			xrgb = state->fb->format->format == DRM_FORMAT_XRGB8888 ||
			       state->fb->format->format == DRM_FORMAT_XBGR8888;
		else if (plane->type == DRM_PLANE_TYPE_OVERLAY)
			overlay = true;
	}
	return xrgb && overlay;
}

/*
 * DRM specifies rectangles as start and end coordinates.  DCP specifies
 * rectangles as a start coordinate and a width/height. Convert a DRM rectangle
 * to a DCP rectangle.
 */
static struct dcp_rect drm_to_dcp_rect(const struct drm_rect *rect)
{
	return (struct dcp_rect){ .x = rect->x1,
				  .y = rect->y1,
				  .w = drm_rect_width(rect),
				  .h = drm_rect_height(rect),
	};
}

static struct dcp_rect drm_to_dcp_rect_fp(const struct drm_rect *fp_rect)
{
	struct drm_rect rect;
	drm_rect_fp_to_int(&rect, fp_rect);
	return drm_to_dcp_rect(&rect);
}

/*
 * Transparent border around a cursor shadow copy, the largest cursor, and
 * the least of a surface DCP takes on screen. Up to DCP_SCALE_MAX_DOWNSCALE
 * downscaling requires up to 2 * (APPLE_CURSOR_MIN - 1) = 62 source pixels
 * of border per side to satisfy DCP's 32x32 minimum destination extent.
 */
#define APPLE_CURSOR_PAD	64
#define APPLE_CURSOR_MAX	256
#define APPLE_CURSOR_MIN	32
#define APPLE_CURSOR_PITCH	((APPLE_CURSOR_MAX + 2 * APPLE_CURSOR_PAD) * 4)

/*
 * One axis of a visible cursor: [@d1, @d2) is its part of [0, @size) on
 * screen. DCP takes no surface with less than APPLE_CURSOR_MIN pixels on
 * screen. An engine pair gives each engine @split pixels
 * (dcp_peer_split_swap_v27()), [0, @split) and [@split, 2 * @split), with
 * APPLE_CURSOR_MIN <= @split <= @size - APPLE_CURSOR_MIN; columns past
 * both, such as an odd last one, are on neither, and are left out. One
 * engine (@split 0) takes all of [0, @size). Where the image has less than
 * the minimum on an engine, take in pixels around it: a cursor across
 * @split grows to the minimum on both sides, any other grows within its own
 * side, leaving the other engine nothing. Those pixels are the transparent
 * border of a shadow copy, no more than APPLE_CURSOR_PAD - 1 of them on a
 * side, whatever the split. *@padded: the rect takes in such pixels.
 * False: nothing to show.
 */
static bool apple_cursor_axis(int d1, int d2, int size, int split,
			      u32 *dst, u32 *len, bool *padded)
{
	int lo = 0, hi = split ? min(2 * split, size) : size, grow, before, c1, c2;

	d2 = min(d2, hi);
	if (d1 >= d2)
		return false;
	c1 = d1;
	c2 = d2;
	if (split && d1 < split && d2 > split) {
		d1 = min(d1, split - APPLE_CURSOR_MIN);
		d2 = max(d2, split + APPLE_CURSOR_MIN);
	} else {
		if (split && d2 <= split)
			hi = split;
		else if (split)
			lo = split;
		grow = max(APPLE_CURSOR_MIN - (d2 - d1), 0);
		before = min(grow, d1 - lo);
		d1 -= before;
		d2 = min(d2 + grow - before, hi);
	}

	*dst = d1;
	*len = d2 - d1;
	*padded = d1 != c1 || d2 != c2;
	return true;
}

/*
 * DCP crashes on a blended surface with less than 32x32 on screen. Rather
 * than fail the commit (and with it the compositor's frame), show a rect
 * that is at least 32x32 on each engine and wholly on screen. *@fits: the
 * image alone gives that, so DCP can scan out the fb itself; otherwise the
 * rect takes in the transparent border of a shadow copy. @direct: give
 * @src in the fb, not in the shadow. An engine pair splits the screen at
 * @split (dcp_peer_split_width_v27()); one engine (@split 0) takes the
 * whole width. False: nothing to show, on an output under 32x32, or with a
 * split that leaves an engine less than 32 columns.
 */
static bool apple_cursor_rects(const struct drm_plane_state *base,
			       const struct drm_display_mode *mode, u32 split,
			       bool direct, bool *fits, struct dcp_rect *src,
			       struct dcp_rect *dst)
{
	const struct drm_rect *d = &base->dst;
	/* Where the image's first pixel is: the fb's source origin, or past the border. */
	int ox = direct ? base->src_x >> 16 : APPLE_CURSOR_PAD;
	int oy = direct ? base->src_y >> 16 : APPLE_CURSOR_PAD;
	bool padx, pady;
	u32 dx, dy, w, h;

	if (mode->hdisplay < APPLE_CURSOR_MIN || mode->vdisplay < APPLE_CURSOR_MIN ||
	    (split && (split < APPLE_CURSOR_MIN ||
		       split > mode->hdisplay - APPLE_CURSOR_MIN)) ||
	    !apple_cursor_axis(d->x1, d->x2, mode->hdisplay, split, &dx, &w, &padx) ||
	    !apple_cursor_axis(d->y1, d->y2, mode->vdisplay, 0, &dy, &h, &pady))
		return false;
	if (fits)
		*fits = !padx && !pady;
	*src = (struct dcp_rect){
		.x = ox + (int)dx - base->crtc_x,
		.y = oy + (int)dy - base->crtc_y,
		.w = w,
		.h = h,
	};
	*dst = (struct dcp_rect){ .x = dx, .y = dy, .w = w, .h = h };
	return true;
}

static struct apple_dcp *apple_cursor_dcp(struct drm_crtc *crtc)
{
	return platform_get_drvdata(to_apple_crtc(crtc)->dcp);
}

static bool apple_cursor_scaled_rects(const struct drm_plane_state *base,
				      const struct drm_crtc_state *crtc_state,
				      struct apple_dcp *target,
				      const struct drm_display_mode *phys,
				      const struct dcp_scale_viewport *vp,
				      u32 split,
				      struct dcp_rect *src_out,
				      struct dcp_rect *dst_out)
{
	struct dcp_scale_limits lim = dcp_scale_limits_for_mode(target, phys);
	u32 src_orig_x = base->src_x >> 16;
	u32 src_orig_y = base->src_y >> 16;
	u32 src_orig_w = base->src_w >> 16;
	u32 src_orig_h = base->src_h >> 16;
	struct drm_rect src_i;
	u32 vis_ox, vis_oy, vis_w, vis_h;
	bool clip_l, clip_r, clip_t, clip_b;

	drm_rect_fp_to_int(&src_i, &base->src);
	if (src_i.x1 < 0 || src_i.y1 < 0 ||
	    drm_rect_width(&src_i) <= 0 || drm_rect_height(&src_i) <= 0)
		return false;
	if ((u32)src_i.x1 < src_orig_x || (u32)src_i.y1 < src_orig_y ||
	    (u32)src_i.x2 > src_orig_x + src_orig_w ||
	    (u32)src_i.y2 > src_orig_y + src_orig_h)
		return false;

	vis_w = (u32)drm_rect_width(&src_i);
	vis_h = (u32)drm_rect_height(&src_i);
	vis_ox = APPLE_CURSOR_PAD + ((u32)src_i.x1 - src_orig_x);
	vis_oy = APPLE_CURSOR_PAD + ((u32)src_i.y1 - src_orig_y);
	clip_l = (u32)src_i.x1 > src_orig_x;
	clip_r = (u32)src_i.x2 < src_orig_x + src_orig_w;
	clip_t = (u32)src_i.y1 > src_orig_y;
	clip_b = (u32)src_i.y2 < src_orig_y + src_orig_h;

	return dcp_scale_cursor_rects(vp,
				      crtc_state->mode.hdisplay,
				      crtc_state->mode.vdisplay,
				      phys->hdisplay, phys->vdisplay,
				      split, &lim,
				      base->dst.x1, base->dst.y1,
				      base->dst.x2, base->dst.y2,
				      vis_ox, vis_oy, vis_w, vis_h,
				      clip_l, clip_r, clip_t, clip_b,
				      APPLE_CURSOR_PAD,
				      src_orig_w + 2 * APPLE_CURSOR_PAD,
				      src_orig_h + 2 * APPLE_CURSOR_PAD,
				      src_out, dst_out);
}

/*
 * The cursor's rects for the engines that scan out its CRTC now: the
 * commit's mode set, which sets an engine pair up or tears it down as the
 * firmware decides, ran before its planes are updated, and the present
 * goes out split as the pair is then. The check took that split, or both
 * a mode set may give, into account (apple_cursor_atomic_check()). False,
 * for a split it could not foresee: no safe rect, the cursor is hidden for
 * this commit.
 */
static bool apple_cursor_update_rects(struct apple_plane_state *as,
				      const struct drm_crtc_state *crtc_state)
{
	struct drm_plane_state *base = &as->base;
	const struct drm_display_mode *mode = &crtc_state->mode;
	struct apple_dcp *dcp = apple_cursor_dcp(base->crtc);
	u32 split = dcp_peer_split_width_v27(dcp);
	bool fits;

	if (as->cursor_scaled) {
		const struct drm_display_mode *phys = dcp_crtc_phys_mode(crtc_state);

		if (apple_cursor_scaled_rects(base, crtc_state, dcp, phys,
					      &as->cursor_vp, split,
					      &as->src_rect, &as->dst_rect))
			return true;
		as->shadow_live = false;
		return false;
	}

	if (apple_cursor_rects(base, mode, split, as->direct, &fits, &as->src_rect,
			       &as->dst_rect) && (fits || !as->direct))
		return true;
	if (as->direct)
		as->unready = true;
	else
		as->shadow_live = false;
	return false;
}

static u32 drm_format_to_dcp(u32 drm, enum drm_color_range range)
{
	bool fr = range == DRM_COLOR_YCBCR_FULL_RANGE;
	switch (drm) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
		return DCP_FORMAT_BGRA;

	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		return DCP_FORMAT_RGBA;

	case DRM_FORMAT_XRGB2101010:
	case DRM_FORMAT_ARGB2101010:
		return DCP_FORMAT_L10R;

	case DRM_FORMAT_ABGR16161616F:
		return DCP_FORMAT_AhGR;

	/* semi planar YCbCr formats, limited and full range */
	case DRM_FORMAT_NV12:
		return fr ? DCP_FORMAT_420F : DCP_FORMAT_420V;
	case DRM_FORMAT_NV16:
		return fr ? DCP_FORMAT_422F : DCP_FORMAT_422V;
	case DRM_FORMAT_NV24:
		return fr ? DCP_FORMAT_444F : DCP_FORMAT_444V;

	/* semi planar 10-bit YCbCr formats, limited and full range */
	case DRM_FORMAT_P010:
		return fr ? DCP_FORMAT_XF20 : DCP_FORMAT_X420;
	case DRM_FORMAT_P210:
		return fr ? DCP_FORMAT_XF22 : DCP_FORMAT_X422;
	/* semi planar 10-bit YCbCr formats, 3x1 blocks, limited and full range */
	case DRM_FORMAT_P030:
		return fr ? DCP_FORMAT_PF20 : DCP_FORMAT_P420;
	case DRM_FORMAT_P230:
		return fr ? DCP_FORMAT_PF22 : DCP_FORMAT_P422;
	/*
	 * TODO: missing DRM fourccs for P410 / P430
	 */
#if defined(DRM_FORMAT_P410)
	case DRM_FORMAT_P410:
		return fr ? DCP_FORMAT_XF44 : DCP_FORMAT_X444;
#endif
#if defined(DRM_FORMAT_P430)
	case DRM_FORMAT_P430:
		return fr ? DCP_FORMAT_PF44 : DCP_FORMAT_P444;
#endif
	}

	pr_warn("DRM format %X not supported in DCP\n", drm);
	return 0;
}

static enum dcp_xfer_func get_xfer_func(bool is_yuv, enum drm_color_encoding enc)
{
	if (!is_yuv)
		return DCP_XFER_FUNC_SRGB;

	switch (enc) {
	case DRM_COLOR_YCBCR_BT601:
		return DCP_XFER_FUNC_BT601;
	case DRM_COLOR_YCBCR_BT709:
	case DRM_COLOR_YCBCR_BT2020:
		return DCP_XFER_FUNC_BT1886;
	default:
		return DCP_XFER_FUNC_SRGB;
	}
}

static enum dcp_colorspace get_colorspace(bool is_yuv,
					  enum drm_color_encoding enc)
{
	if (!is_yuv)
		return DCP_COLORSPACE_P3_D65;

	switch (enc) {
	case DRM_COLOR_YCBCR_BT601:
		return DCP_COLORSPACE_BT601;
	case DRM_COLOR_YCBCR_BT709:
		return DCP_COLORSPACE_BT709;
	case DRM_COLOR_YCBCR_BT2020:
		return DCP_COLORSPACE_BT2020;
	default:
		return DCP_COLORSPACE_P3_D65;
	}
}

/* Describe @fb, whose layout apple_plane_get_fb_layout() gave, as a DCP surface. */
static void apple_surface_describe_layout(struct drm_framebuffer *fb, bool premultiplied,
					  enum drm_color_encoding encoding,
					  enum drm_color_range range, u32 surface_id,
					  bool element_geometry,
					  const struct apple_plane_layout *layouts,
					  u32 buf_size, struct dcp_surface *surf, u64 *iova)
{
	const struct drm_format_info *fmt = fb->format;
	struct drm_gem_dma_object *obj;
	bool is_premultiplied = premultiplied;

	/*
	 * DCP doesn't support XBGR8 / XRGB8 / XRGB2101010 natively. Blending as
	 * pre-multiplied alpha with a black background can be used as
	 * workaround for the bottommost plane.
	 */
	if (fmt->format == DRM_FORMAT_XRGB8888 ||
	    fmt->format == DRM_FORMAT_XBGR8888 ||
	    fmt->format == DRM_FORMAT_XRGB2101010)
		is_premultiplied = true;

	*surf = (struct dcp_surface){
		.is_premultiplied = is_premultiplied,
		.plane_cnt = fb->format->num_planes,
		.plane_cnt2 = fb->format->num_planes,
		.format = drm_format_to_dcp(fmt->format, range),
		.xfer_func = get_xfer_func(fmt->is_yuv, encoding),
		.colorspace = get_colorspace(fmt->is_yuv, encoding),
		.stride = apple_plane_dcp_stride(fb, layouts),
		.width = fb->width,
		.height = fb->height,
		.surface_id = surface_id,
		.buf_size = buf_size,

		/* Only used for compressed or multiplanar surfaces before firmware 27 */
		.pix_size = 1,
		.pel_w = 1,
		.pel_h = 1,
		.has_comp = 1,
		.has_planes = 1,
		.has_compr_info = 1,
	};

	if (element_geometry) {
		/*
		 * Bytes per element, and the element's width and height in
		 * pixels. Interchange P030 goes to DCP as p420 with P030's own
		 * element, 4 bytes per 3x1 pixels; its dense tiles are
		 * described by the plane and compression info.
		 */
		surf->pix_size = fmt->char_per_block[0];
		surf->pel_w = drm_format_info_block_width(fmt, 0);
		surf->pel_h = drm_format_info_block_height(fmt, 0);
		/* Present only when compression_info describes a compressed plane */
		surf->has_compr_info = fb->modifier == DRM_FORMAT_MOD_APPLE_INTERCHANGE;
	}

	/* Populate plane information for planar formats */
	for (int i = 0; fb->format->num_planes && i < fb->format->num_planes; i++) {
		const struct apple_plane_layout *p = &layouts[i];
		const struct dcp_image_layout *layout = &p->image;

		surf->planes[i] = (struct dcp_plane_info){
			.width = p->width,
			.height = p->height,
			.base = p->offset,
			.offset = p->offset,
			.tile_w = layout->tile_w,
			.tile_h = layout->tile_h,
			.stride = p->stride,
			.size = p->size,
			.tile_size = p->tile_size,
		};

		switch (fb->modifier) {
		case DRM_FORMAT_MOD_APPLE_INTERCHANGE:
			surf->planes[i].address_fmt = DCP_ADDR_FMT_INTERCHANGE_TILED;

			surf->compression_info[i] = (struct dcp_compression_info) {
				.tile_w = layout->tile_w,
				.tile_h = layout->tile_h,
				.data_offset = surf->planes[i].offset,
				.metadata_offset = surf->planes[i].offset + layout->meta_offset,
				.meta_bytes = layout->meta_tile_bytes,
				.tiles_w = layout->width_tiles,
				.tiles_h = layout->height_tiles,
				.tile_bytes = layout->tile_bytes,
				.row_stride = p->stride,
				.compression_type = DCP_COMPRESSION_INTERCHANGE,
			};
			break;
		case DRM_FORMAT_MOD_INVALID:
		case DRM_FORMAT_MOD_LINEAR:
			surf->planes[i].address_fmt = DCP_ADDR_FMT_LINEAR;
			break;
		default:
			break;
		}
	}

	/* the obvious helper call drm_fb_dma_get_gem_addr() adjusts
	 * the address for source x/y offsets. Since IOMFB has a direct
	 * support source position prefer that.
	 */
	*iova = 0;
	obj = drm_fb_dma_get_gem_obj(fb, 0);
	if (obj)
		*iova = obj->dma_addr + fb->offsets[0];
}

/*
 * Describe @fb as a DCP surface. Planes and the kernel's own indicator surface
 * (dcp-indicator.c) both go through this, so DCP is told about a buffer the
 * same way whoever filled the swap slot.
 */
int apple_surface_describe(struct drm_framebuffer *fb, bool premultiplied,
			   enum drm_color_encoding encoding, enum drm_color_range range,
			   u32 surface_id, bool element_geometry,
			   struct dcp_surface *surf, u64 *iova)
{
	struct apple_plane_layout layouts[DCP_SURF_MAX_PLANES];
	u32 buf_size;
	int ret;

	ret = apple_plane_get_fb_layout(fb, element_geometry, layouts, &buf_size);
	if (ret)
		return ret;

	apple_surface_describe_layout(fb, premultiplied, encoding, range, surface_id,
				      element_geometry, layouts, buf_size, surf, iova);
	return 0;
}

static void apple_plane_atomic_update(struct drm_plane *plane,
				      struct drm_atomic_commit *commit)
{
	struct drm_plane_state *base = drm_atomic_get_new_plane_state(commit, plane);
	struct apple_plane_state *new_state;
	bool premultiplied, element_geometry;
	struct drm_framebuffer *fb;

	if (!base)
		return;

	new_state = to_apple_plane_state(base);
	fb = apple_plane_scanout_fb(base);
	if (!fb) {
		memset(&new_state->surf, 0, sizeof(new_state->surf));
		return;
	}

	new_state->src_rect = drm_to_dcp_rect_fp(&base->src);
	new_state->dst_rect = new_state->has_scaled_dst ?
			      new_state->scaled_dst :
			      drm_to_dcp_rect(&base->dst);
	if (to_apple_plane(plane)->cursor && base->visible &&
	    !apple_cursor_update_rects(new_state,
				       drm_atomic_get_new_crtc_state(commit, base->crtc))) {
		memset(&new_state->surf, 0, sizeof(new_state->surf));
		return;
	}

	premultiplied = base->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI;
	element_geometry = apple_plane_element_geometry(base->crtc);

	/* atomic_check() already laid out this framebuffer for this CRTC. */
	if (new_state->layout_valid && new_state->layout_fb == fb &&
	    new_state->layout_element_geometry == element_geometry) {
		apple_surface_describe_layout(fb, premultiplied,
					      base->color_encoding, base->color_range,
					      plane->base.id, element_geometry,
					      new_state->layouts, new_state->buf_size,
					      &new_state->surf, &new_state->iova);
		return;
	}

	if (WARN_ON_ONCE(apple_surface_describe(fb, premultiplied,
						base->color_encoding, base->color_range,
						plane->base.id, element_geometry,
						&new_state->surf, &new_state->iova)))
		memset(&new_state->surf, 0, sizeof(new_state->surf));
}

static void apple_plane_cleanup_fb(struct drm_plane *plane,
				   struct drm_plane_state *state)
{
	struct apple_plane_state *apple_state = to_apple_plane_state(state);
	struct dcp_fb_reference *entry = apple_state->retirement;

	if (!entry)
		return;

	apple_state->retirement = NULL;
	drm_framebuffer_put(entry->fb);
	kfree(entry);
}

static int apple_plane_prepare_fb(struct drm_plane *plane,
				  struct drm_plane_state *state)
{
	struct drm_plane_state *old;
	struct apple_dcp *dcp;
	struct dcp_fb_reference *entry;
	int ret;

	ret = drm_gem_plane_helper_prepare_fb(plane, state);
	if (ret)
		return ret;

	old = drm_atomic_get_old_plane_state(state->state, plane);
	if (!old || !old->crtc || !old->fb || old->fb == state->fb)
		return 0;

	/*
	 * M4 and the H17P external queue pin their own scanout. On H17P
	 * the completed, pending and dropped snapshots cover every surface
	 * firmware may still read. DRM's old state can instead be a rejected
	 * present. Retaining each of those until a completion is unbounded.
	 */
	dcp = platform_get_drvdata(to_apple_crtc(old->crtc)->dcp);
	if (iomfb_is_m4(dcp) || (dcp_hw_is_h17p_external(&dcp->hw) && iomfb_uses_queue(dcp)))
		return 0;

	entry = kzalloc_obj(*entry);
	if (!entry)
		return -ENOMEM;

	drm_framebuffer_get(old->fb);
	entry->fb = old->fb;
	to_apple_plane_state(state)->retirement = entry;
	return 0;
}

/*
 * The copy job's reference to a client's framebuffer. The last put of an
 * imported one detaches it from its DMA-BUF under the buffer's reservation
 * lock, with no bound, and the job ends where an unbind may wait for it
 * (apple_cursor_quiesce()): so it goes to the cursor workqueue instead
 * (apple_cursor_ref_put_later()), which holds the device until it is done.
 * Module exit drains it (destroy_workqueue()). Allocated with the
 * reference, in the ioctl.
 */
struct apple_cursor_ref {
	struct work_struct work;
	struct drm_framebuffer *fb;
};

/*
 * The kernel mapping of an imported cursor image and its unmap, done on the
 * cursor workqueue with the final put of the framebuffer's GEM object (@obj)
 * and of the device (@dev): the unmap and the release of the import both
 * take the buffer's reservation lock, with no bound, so no framebuffer put
 * does them. Module exit drains it (destroy_workqueue()).
 */
struct apple_cursor_unmap {
	struct work_struct work;
	struct dma_buf *dmabuf;
	struct iosys_map map;
	struct drm_gem_object *obj;
	struct drm_device *dev;
};

/*
 * A client framebuffer of an imported image small enough for the cursor
 * plane, mapped before it is registered (apple_cursor_src_fb_create()):
 * the exporter's map takes the buffer's reservation lock with no bound,
 * and there no modeset lock is held, so no commit, publish work or unbind
 * waits for it. An image the exporter has CPU access hooks for, or cannot
 * map, takes the plain GEM framebuffer, which the cursor plane refuses.
 */
struct apple_cursor_src_fb {
	struct drm_framebuffer base;
	struct apple_cursor_unmap *unmap;
};

#define to_apple_cursor_src_fb(x) container_of(x, struct apple_cursor_src_fb, base)

/*
 * A cursor shadow: its own buffer, freed with the framebuffer once no plane
 * state, copy job or present scanout refers to it. The plane's copy job
 * (apple_cursor_copy_work()) fills it in from @map, holding a reference to
 * it, to the cursor framebuffer (@src), which keeps @map, and to the fences
 * it waits for: the image's producer (@fence) and the fences
 * drm_gem_plane_helper_prepare_fb() took for the commit (@prepared), each
 * checked for an error even once signalled, and the writes the image's
 * reservation held when the job published its read (@writes, checked, and
 * for an imported image @imported, not checked). The read fence (@read),
 * in the image's reservation since then, keeps a new writer off the image
 * until the job is done, ran or not. @ready is 0 until then, then 1, or -1
 * if it could not; DCP is given only a ready shadow, and a ready shadow is
 * never written. @ready and @missed are under the queue's lock.
 */
struct apple_cursor_fb {
	struct drm_framebuffer base;
	struct completion done;
	struct apple_cursor_ref *src;
	struct drm_rect rect;
	struct iosys_map map;
	struct dma_fence *fence;
	struct dma_fence *prepared;
	struct dma_fence *writes;
	struct dma_fence *imported;
	struct dma_fence *read;
	int ready;
	/* A commit of this shadow gave up waiting for it. */
	bool missed;
};

#define to_apple_cursor_fb(x) container_of(x, struct apple_cursor_fb, base)

/*
 * A cursor plane's copies: one job at a time, and one waiting (@next),
 * which a newer one replaces. @late: a shadow ready only after its commit
 * gave up on it, for @publish to show. @resync: a commit of the plane as
 * it is, for @publish, as a present went out without the cursor change
 * that DCP still has to get (apple_cursor_resync_later()). @closed: no new
 * job, as the device goes away (apple_cursor_quiesce()).
 *
 * @resync_crtc: the CRTC that @resync commits.
 */
struct apple_cursor_queue {
	/*
	 * Protects @next, @late, @resync, @resync_crtc, @closed, and each
	 * shadow's @ready and @missed.
	 */
	spinlock_t lock;
	struct drm_plane *plane;
	struct work_struct copy;
	struct work_struct publish;
	struct apple_cursor_fb *next;
	struct apple_cursor_fb *late;
	struct drm_crtc *resync_crtc;
	bool resync;
	bool closed;
};

/* The copy job's bound on the cursor's fences, as apple_wait_for_fences(). */
#define APPLE_CURSOR_FENCE_TIMEOUT_MS	1000
/* How long a commit waits for its copy; past it, the copy shows it later. */
#define APPLE_CURSOR_PUBLISH_MS		100

static void apple_cursor_ref_work(struct work_struct *work)
{
	struct apple_cursor_ref *ref = container_of(work, struct apple_cursor_ref, work);
	struct drm_device *dev = ref->fb->dev;

	drm_framebuffer_put(ref->fb);
	kfree(ref);
	drm_dev_put(dev);
}

static struct apple_cursor_ref *apple_cursor_ref_get(struct drm_framebuffer *fb)
{
	struct apple_cursor_ref *ref = kzalloc_obj(*ref);

	if (!ref)
		return NULL;
	INIT_WORK(&ref->work, apple_cursor_ref_work);
	drm_framebuffer_get(fb);
	ref->fb = fb;
	return ref;
}

/* On the cursor workqueue, with the device held: an unbind may wait here. */
static void apple_cursor_ref_put_later(struct apple_cursor_ref *ref)
{
	if (!ref)
		return;
	drm_dev_get(ref->fb->dev);
	queue_work(apple_cursor_wq(), &ref->work);
}

/* A copy job's read of the cursor image, in the image's reservation. */
struct apple_cursor_read {
	struct dma_fence base;
	/* The fence's own lock (dma_fence_init()). */
	spinlock_t lock;
};

static const char *apple_cursor_read_driver_name(struct dma_fence *fence)
{
	return "apple-drm";
}

static const char *apple_cursor_read_timeline_name(struct dma_fence *fence)
{
	return "cursor-copy";
}

static const struct dma_fence_ops apple_cursor_read_ops = {
	.get_driver_name = apple_cursor_read_driver_name,
	.get_timeline_name = apple_cursor_read_timeline_name,
};

/* The copy job is done with the image: it copied it, failed or never ran. */
static void apple_cursor_read_done(struct apple_cursor_fb *cfb)
{
	if (!cfb->read)
		return;
	dma_fence_signal(cfb->read);
	dma_fence_put(cfb->read);
	cfb->read = NULL;
}

/* A shadow that failed before its job ran still holds what the job would drop. */
static void apple_cursor_fb_destroy(struct drm_framebuffer *fb)
{
	struct apple_cursor_fb *cfb = to_apple_cursor_fb(fb);

	apple_cursor_read_done(cfb);
	dma_fence_put(cfb->fence);
	dma_fence_put(cfb->prepared);
	dma_fence_put(cfb->writes);
	dma_fence_put(cfb->imported);
	apple_cursor_ref_put_later(cfb->src);
	drm_gem_object_put(fb->obj[0]);
	drm_framebuffer_cleanup(fb);
	kfree(cfb);
}

static const struct drm_framebuffer_funcs apple_cursor_fb_funcs = {
	.destroy = apple_cursor_fb_destroy,
};

struct drm_framebuffer *apple_plane_scanout_fb(struct drm_plane_state *state)
{
	struct apple_plane_state *as = to_apple_plane_state(state);

	if (!to_apple_plane(state->plane)->cursor)
		return state->fb;
	/* A direct image is hidden as a shadow is, while it is not ready. */
	if (as->direct)
		return as->unready ? NULL : state->fb;
	return as->shadow_live ? as->shadow : NULL;
}

/*
 * What DCP may read for @state once its commit runs, for the slots' budget
 * (dcp_reserve_scanout()): a cursor's shadow, ready or not, in place of the
 * client's image it copies.
 */
struct drm_framebuffer *apple_plane_reserve_fb(struct drm_plane_state *state)
{
	struct apple_plane_state *as = to_apple_plane_state(state);

	if (!to_apple_plane(state->plane)->cursor || as->direct)
		return state->fb;
	return as->shadow;
}

static void apple_plane_drop_shadow(struct apple_plane_state *state)
{
	if (state->shadow)
		drm_framebuffer_put(state->shadow);
	if (state->shadow_src)
		drm_framebuffer_put(state->shadow_src);
	state->shadow = NULL;
	state->shadow_src = NULL;
}

/*
 * Whether signalled @fence failed: a chain and an array signal with no
 * error of their own when a fence in them failed, so look at each fence
 * they hold too.
 */
static bool apple_cursor_fence_failed(struct dma_fence *fence)
{
	struct dma_fence_unwrap iter;
	struct dma_fence *f;
	bool failed = false;

	if (dma_fence_get_status(fence) < 0)
		return true;
	/* The walk drops its reference to the fence it holds only at its end. */
	dma_fence_unwrap_for_each(f, &iter, fence)
		if (dma_fence_get_status(f) < 0)
			failed = true;
	return failed;
}

/*
 * @fence as the fences it is made of now, each held in an array of its own:
 * a chain drops a link once it signals (dma_fence_chain_walk()), and with
 * it the error of one that failed, where an array keeps every fence it got.
 * A fence that holds no others, or one that cannot be copied, is taken as
 * it is.
 */
static struct dma_fence *apple_cursor_fence_snapshot(struct dma_fence *fence)
{
	struct dma_fence_array *array;
	struct dma_fence_unwrap iter;
	unsigned int count = 0, i = 0;
	struct dma_fence **fences;
	struct dma_fence *f;

	if (!fence || !dma_fence_is_container(fence))
		return dma_fence_get(fence);
	/* Each walk runs to its end, which drops its reference. */
	dma_fence_unwrap_for_each(f, &iter, fence)
		count++;
	fences = count ? kmalloc_objs(*fences, count) : NULL;
	if (!fences)
		return dma_fence_get(fence);
	/* A chain only loses links: the second walk finds no more. */
	dma_fence_unwrap_for_each(f, &iter, fence)
		if (i < count)
			fences[i++] = dma_fence_get(f);
	array = i ? dma_fence_array_create(i, fences, dma_fence_context_alloc(1), 1) : NULL;
	if (array)
		return &array->base;
	while (i)
		dma_fence_put(fences[--i]);
	kfree(fences);
	return dma_fence_get(fence);
}

/*
 * Whether @resv holds a write that still runs, not counting the kernel's
 * own fences (DMA_RESV_USAGE_KERNEL), such as a move of the buffer.
 */
static bool apple_cursor_resv_writer(struct dma_resv *resv)
{
	struct dma_resv_iter cursor;
	struct dma_fence *fence;
	bool writer = false;

	dma_resv_iter_begin(&cursor, resv, DMA_RESV_USAGE_WRITE);
	dma_resv_for_each_fence_unlocked(&cursor, fence) {
		if (dma_resv_iter_is_restarted(&cursor))
			writer = false;
		if (dma_resv_iter_usage(&cursor) == DMA_RESV_USAGE_WRITE)
			writer = true;
	}
	dma_resv_iter_end(&cursor);
	return writer;
}

/*
 * Wait for @fences until @deadline, skipping a NULL one. False if one still
 * runs then or, with @check, signalled an error: such a fence never drew
 * the image.
 */
static bool apple_cursor_fences_done(struct dma_fence **fences, unsigned int count,
				     unsigned long deadline, bool check)
{
	unsigned int i;
	long left;
	int status;

	for (i = 0; i < count; i++) {
		if (!fences[i])
			continue;
		left = (long)(deadline - jiffies);
		if (!dma_fence_is_signaled(fences[i]) && left > 0)
			dma_fence_wait_timeout(fences[i], false, left);
		status = dma_fence_get_status(fences[i]);
		if (!status ||
		    (check && (status < 0 || apple_cursor_fence_failed(fences[i]))))
			return false;
	}
	return true;
}

/*
 * Copy the cursor into the shadow, inside its transparent border, once the
 * cursor's fences have signalled without an error, all within one bound.
 *
 * Every wait here ends at @deadline, so the job, and an unbind that waits
 * for it, takes at most that long and the copy. The job does not call
 * dma_buf_begin_cpu_access(): its wait for the buffer's writers has no
 * bound, and a writer added after the wait here would hold the job. An
 * imported cursor is mapped only from an exporter with no CPU access hooks
 * (apple_cursor_src_fb_create()), for which that call only waits for the
 * buffer's writers: the wait for its writes (@imported) here does the same
 * within the bound. A CPU read needs no wait for other readers.
 */
static int apple_cursor_copy(struct apple_cursor_fb *cfb)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(APPLE_CURSOR_FENCE_TIMEOUT_MS);
	struct drm_framebuffer *fb = cfb->src->fb;
	const struct drm_rect *src = &cfb->rect;
	u8 *dst = to_drm_gem_dma_obj(cfb->base.obj[0])->vaddr;
	u32 cpp = fb->format->cpp[0];
	int y;

	if (!apple_cursor_fences_done(&cfb->fence, 1, deadline, true) ||
	    !apple_cursor_fences_done(&cfb->prepared, 1, deadline, true) ||
	    !apple_cursor_fences_done(&cfb->writes, 1, deadline, true) ||
	    !apple_cursor_fences_done(&cfb->imported, 1, deadline, false))
		return -ETIMEDOUT;

	memset(dst, 0, cfb->base.pitches[0] * cfb->base.height);
	for (y = src->y1; y < src->y2; y++)
		iosys_map_memcpy_from(dst + (y - src->y1 + APPLE_CURSOR_PAD) *
					    cfb->base.pitches[0] +
				      APPLE_CURSOR_PAD * cpp, &cfb->map,
				      fb->offsets[0] + y * fb->pitches[0] +
				      src->x1 * cpp, drm_rect_width(src) * cpp);
	return 0;
}

static void apple_cursor_unmap_work(struct work_struct *work)
{
	struct apple_cursor_unmap *u = container_of(work, struct apple_cursor_unmap, work);

	struct drm_device *dev = u->dev;

	dma_buf_vunmap_unlocked(u->dmabuf, &u->map);
	dma_buf_put(u->dmabuf);
	drm_gem_object_put(u->obj);
	kfree(u);
	drm_dev_put(dev);
}

/*
 * drm_gem_fb_destroy() without its put of the GEM object: the cleanup drops
 * the handle reference drm_framebuffer_init() took on @fb->obj[0] while the
 * framebuffer's own reference still holds it, then the work takes that
 * reference.
 */
static void apple_cursor_src_fb_destroy(struct drm_framebuffer *fb)
{
	struct apple_cursor_src_fb *sfb = to_apple_cursor_src_fb(fb);
	struct apple_cursor_unmap *u = sfb->unmap;

	drm_framebuffer_cleanup(fb);
	u->obj = fb->obj[0];
	u->dev = fb->dev;
	drm_dev_get(u->dev);
	kfree(sfb);
	queue_work(apple_cursor_wq(), &u->work);
}

static const struct drm_framebuffer_funcs apple_cursor_src_fb_funcs = {
	.destroy	= apple_cursor_src_fb_destroy,
	.create_handle	= drm_gem_fb_create_handle,
};

static const struct drm_framebuffer_funcs apple_cursor_src_fb_funcs_dirty = {
	.destroy	= apple_cursor_src_fb_destroy,
	.create_handle	= drm_gem_fb_create_handle,
	.dirty		= drm_atomic_helper_dirtyfb,
};

/*
 * For drm_mode_config_funcs.fb_create, with a cursor plane: an imported
 * single-plane image of at most APPLE_CURSOR_MAX square, whose exporter
 * lets the kernel map it, gets a framebuffer that keeps a kernel mapping of
 * it (struct apple_cursor_src_fb). The mapping is made from the object the
 * handle names before the framebuffer that holds that object is
 * registered, as drm_gem_fb_init_with_funcs() would, so no lookup finds it
 * unmapped. NULL for any other image, which takes the plain GEM
 * framebuffer, as does one these checks refuse, for its own checks.
 */
struct drm_framebuffer *
apple_cursor_src_fb_create(struct drm_device *dev, struct drm_file *file,
			   const struct drm_format_info *info,
			   const struct drm_mode_fb_cmd2 *mode_cmd, bool dirty)
{
	struct apple_cursor_src_fb *sfb = NULL;
	struct apple_cursor_unmap *u = NULL;
	struct drm_gem_object *obj;
	struct dma_buf *dmabuf;
	u64 min_size;
	int ret = 0;

	if (info->num_planes != 1 || mode_cmd->width > APPLE_CURSOR_MAX ||
	    mode_cmd->height > APPLE_CURSOR_MAX || !mode_cmd->height ||
	    !drm_any_plane_has_format(dev, mode_cmd->pixel_format,
				      mode_cmd->modifier[0]))
		return NULL;
	obj = drm_gem_object_lookup(file, mode_cmd->handles[0]);
	if (!obj)
		return NULL;
	min_size = (u64)(mode_cmd->height - 1) * mode_cmd->pitches[0] +
		   drm_format_info_min_pitch(info, 0, mode_cmd->width) +
		   mode_cmd->offsets[0];
	if (!drm_gem_is_imported(obj) || obj->size < min_size)
		goto put_obj;
	dmabuf = obj->import_attach->dmabuf;
	/* The copy does not call them (apple_cursor_copy()). */
	if (dmabuf->ops->begin_cpu_access || dmabuf->ops->end_cpu_access)
		goto put_obj;

	sfb = kzalloc_obj(*sfb);
	u = kzalloc_obj(*u);
	if (!sfb || !u) {
		ret = -ENOMEM;
		goto free;
	}
	if (dma_buf_vmap_unlocked(dmabuf, &u->map))
		goto free;
	INIT_WORK(&u->work, apple_cursor_unmap_work);
	get_dma_buf(dmabuf);
	u->dmabuf = dmabuf;
	sfb->unmap = u;

	drm_helper_mode_fill_fb_struct(dev, &sfb->base, info, mode_cmd);
	sfb->base.obj[0] = obj;
	ret = drm_framebuffer_init(dev, &sfb->base,
				   dirty ? &apple_cursor_src_fb_funcs_dirty :
					   &apple_cursor_src_fb_funcs);
	if (!ret)
		return &sfb->base;
	dma_buf_vunmap_unlocked(dmabuf, &u->map);
	dma_buf_put(dmabuf);
free:
	kfree(u);
	kfree(sfb);
put_obj:
	drm_gem_object_put(obj);
	return ret ? ERR_PTR(ret) : NULL;
}

/*
 * The kernel mapping of @fb's image, for the copy: a local buffer's own, or
 * the one an imported image got with its framebuffer. False if it has none.
 */
static bool apple_cursor_src_map(struct drm_framebuffer *fb, struct iosys_map *map)
{
	struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);

	iosys_map_clear(map);
	if (!obj)
		return false;
	if (!drm_gem_is_imported(obj))
		iosys_map_set_vaddr(map, to_drm_gem_dma_obj(obj)->vaddr);
	else if (fb->funcs == &apple_cursor_src_fb_funcs ||
		 fb->funcs == &apple_cursor_src_fb_funcs_dirty)
		*map = to_apple_cursor_src_fb(fb)->unmap->map;
	return !iosys_map_is_null(map);
}

/*
 * Drop what the copy of @cfb holds, and give its result: to the commit
 * waiting for it, or, if that commit gave up on it, to the publish work.
 * Nothing here waits: the cursor framebuffer, and with it the mapping of an
 * imported image, is put later (apple_cursor_ref_work()).
 */
static void apple_cursor_copy_finish(struct apple_cursor_queue *q,
				     struct apple_cursor_fb *cfb, int ready)
{
	struct apple_cursor_fb *put = cfb;
	bool publish = false;

	iosys_map_clear(&cfb->map);
	apple_cursor_read_done(cfb);
	dma_fence_put(cfb->fence);
	cfb->fence = NULL;
	dma_fence_put(cfb->prepared);
	cfb->prepared = NULL;
	dma_fence_put(cfb->writes);
	cfb->writes = NULL;
	dma_fence_put(cfb->imported);
	cfb->imported = NULL;
	apple_cursor_ref_put_later(cfb->src);
	cfb->src = NULL;

	spin_lock(&q->lock);
	cfb->ready = ready;
	complete_all(&cfb->done);
	if (ready > 0 && cfb->missed && !q->closed) {
		/* The job's reference goes to @late; a shadow already there is older. */
		put = q->late;
		q->late = cfb;
		publish = true;
	}
	spin_unlock(&q->lock);
	if (publish)
		queue_work(apple_cursor_wq(), &q->publish);
	if (put)
		drm_framebuffer_put(&put->base);
}

static void apple_cursor_copy_work(struct work_struct *work)
{
	struct apple_cursor_queue *q = container_of(work, struct apple_cursor_queue, copy);
	struct apple_cursor_fb *cfb;
	int ret;

	for (;;) {
		spin_lock(&q->lock);
		cfb = q->next;
		q->next = NULL;
		spin_unlock(&q->lock);
		if (!cfb)
			return;
		ret = apple_cursor_copy(cfb);
		if (ret)
			dev_warn_ratelimited(q->plane->dev->dev,
					     "cursor image not ready or failed (%d), cursor hidden\n",
					     ret);
		apple_cursor_copy_finish(q, cfb, ret ? -1 : 1);
	}
}

/*
 * A copy done after its commit gave up on it: show it with a commit of the
 * plane as it is, if the plane still asks for that shadow and it is not on
 * screen yet. For @resync, commit the cursor plane, the CRTC and its
 * primary plane as they are, while DCP still lacks a cursor change and the
 * CRTC is on, shown or hidden: that present carries the cursor, or the null
 * slot of a hidden one, to DCP again. Neither commit makes a new copy
 * (apple_cursor_needs_copy()), so neither maps an image while the device
 * is held.
 */
static void apple_cursor_publish_work(struct work_struct *work)
{
	struct apple_cursor_queue *q = container_of(work, struct apple_cursor_queue, publish);
	struct drm_plane *plane = q->plane;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc_state *crtc_state;
	struct drm_atomic_commit *state;
	struct apple_plane_state *as;
	struct apple_cursor_fb *cfb;
	struct drm_plane_state *ps;
	struct drm_crtc *crtc;
	bool publish, resync;
	int idx, ret;

	spin_lock(&q->lock);
	cfb = q->late;
	q->late = NULL;
	crtc = q->resync ? q->resync_crtc : NULL;
	q->resync = false;
	spin_unlock(&q->lock);
	if (!cfb && !crtc)
		return;
	if (!drm_dev_enter(plane->dev, &idx))
		goto put;
	state = drm_atomic_commit_alloc(plane->dev);
	if (!state)
		goto exit;
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
retry:
	ret = drm_modeset_lock(&plane->mutex, &ctx);
	if (!ret && crtc)
		ret = drm_modeset_lock(&crtc->mutex, &ctx);
	if (ret)
		goto out;
	as = to_apple_plane_state(plane->state);
	publish = cfb && as->shadow == &cfb->base && !as->shadow_live && !as->direct &&
		  plane->state->crtc && plane->state->visible;
	resync = crtc && crtc->state->active &&
		 dcp_cursor_resync(to_apple_crtc(crtc)->dcp);
	if (!publish && !resync)
		goto out;
	if (resync) {
		crtc_state = drm_atomic_get_crtc_state(state, crtc);
		ps = IS_ERR(crtc_state) || !crtc->primary ? ERR_CAST(crtc_state) :
			drm_atomic_get_plane_state(state, crtc->primary);
		if (IS_ERR(ps)) {
			ret = PTR_ERR(ps);
			goto out;
		}
	}
	ps = drm_atomic_get_plane_state(state, plane);
	if (IS_ERR(ps)) {
		ret = PTR_ERR(ps);
		goto out;
	}
	to_apple_plane_state(ps)->publish = true;
	ret = drm_atomic_commit(state);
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
exit:
	drm_dev_exit(idx);
put:
	if (cfb)
		drm_framebuffer_put(&cfb->base);
}

/*
 * @crtc sent a present without a cursor change that DCP has not got yet
 * (dcp_cursor_resync()), as the commit was checked before that was known:
 * commit its cursor plane again, as no other commit may come.
 */
void apple_cursor_resync_later(struct drm_crtc *crtc)
{
	struct apple_cursor_queue *q;
	struct drm_plane *plane;
	bool queue;

	drm_for_each_plane(plane, crtc->dev) {
		if (plane->type != DRM_PLANE_TYPE_CURSOR ||
		    !(plane->possible_crtcs & drm_crtc_mask(crtc)))
			continue;
		q = to_apple_plane(plane)->cursor_q;
		if (!q)
			continue;
		spin_lock(&q->lock);
		queue = !q->closed;
		if (queue) {
			q->resync = true;
			q->resync_crtc = crtc;
		}
		spin_unlock(&q->lock);
		if (queue)
			queue_work(apple_cursor_wq(), &q->publish);
	}
}

/*
 * No new copy and no late commit from here on, and none left running: the
 * device is going away, or its registration failed.
 */
void apple_cursor_quiesce(struct drm_device *dev)
{
	struct apple_cursor_fb *next, *late;
	struct apple_cursor_queue *q;
	struct drm_plane *plane;

	drm_for_each_plane(plane, dev) {
		if (plane->type != DRM_PLANE_TYPE_CURSOR)
			continue;
		q = to_apple_plane(plane)->cursor_q;
		if (!q)
			continue;
		spin_lock(&q->lock);
		q->closed = true;
		next = q->next;
		q->next = NULL;
		spin_unlock(&q->lock);
		if (next)
			apple_cursor_copy_finish(q, next, -1);
		disable_work_sync(&q->copy);
		disable_work_sync(&q->publish);
		spin_lock(&q->lock);
		late = q->late;
		q->late = NULL;
		spin_unlock(&q->lock);
		if (late)
			drm_framebuffer_put(&late->base);
	}
}

/* A kernel-private framebuffer for a @w x @h cursor and its padding. */
static struct drm_framebuffer *apple_cursor_shadow_fb(struct drm_plane *plane,
						      u32 format, u32 w, u32 h)
{
	struct drm_device *drm = plane->dev;
	struct drm_mode_fb_cmd2 cmd = {
		.width = w + 2 * APPLE_CURSOR_PAD,
		.height = h + 2 * APPLE_CURSOR_PAD,
		.pixel_format = format,
		.pitches[0] = APPLE_CURSOR_PITCH,
	};
	struct drm_gem_dma_object *obj;
	struct apple_cursor_fb *cfb;
	int ret;

	obj = drm_gem_dma_create(drm, APPLE_CURSOR_PITCH * cmd.height);
	if (IS_ERR(obj))
		return ERR_CAST(obj);
	cfb = kzalloc_obj(*cfb);
	if (!cfb) {
		ret = -ENOMEM;
		goto err_put;
	}
	init_completion(&cfb->done);
	drm_helper_mode_fill_fb_struct(drm, &cfb->base,
				       drm_get_format_info(drm, format, cmd.modifier[0]),
				       &cmd);
	cfb->base.obj[0] = &obj->base;
	/*
	 * DRM has no way to set up a framebuffer without an id: only
	 * drm_framebuffer_init() sets the release that drm_framebuffer_put()
	 * calls and the list drm_framebuffer_cleanup() leaves, and it
	 * registers the id. Until the unregister below, a privileged client
	 * that names that id can take a handle to the shadow's buffer (GETFB2),
	 * as with the camera indicator (dcp_indicator_attach_plane()); it
	 * could already write the cursor image the shadow copies.
	 */
	ret = drm_framebuffer_init(drm, &cfb->base, &apple_cursor_fb_funcs);
	if (ret) {
		kfree(cfb);
		goto err_put;
	}
	/* Kernel-private: userspace must not find it by id. */
	drm_framebuffer_unregister_private(&cfb->base);
	return &cfb->base;

err_put:
	drm_gem_object_put(&obj->base);
	return ERR_PTR(ret);
}

/*
 * The cursor image needs a new copy when its framebuffer or source rect
 * changes, when the last copy failed, when it comes with a fence (an
 * in-fence, or a write to the buffer that is still running), or when the
 * commit damages it. As in DRM, a commit without FB_DAMAGE_CLIPS damages all
 * of it; only clips that miss the cursor let a move of the same buffer keep
 * the shadow it has. A kernel commit of the plane as it is (@publish) never
 * copies: it may run while the device is held, and a copy maps the image,
 * which may wait for its exporter. A shadow it lacks, or one that failed,
 * hides the cursor until the next commit of the client.
 */
static bool apple_cursor_needs_copy(struct drm_plane_state *old,
				    struct drm_plane_state *state,
				    const struct drm_rect *src)
{
	struct apple_plane_state *as = to_apple_plane_state(state);
	struct drm_rect damage;

	if (as->publish)
		return false;
	if (!as->shadow || as->shadow_src != state->fb ||
	    !drm_rect_equals(&as->shadow_rect, src) ||
	    READ_ONCE(to_apple_cursor_fb(as->shadow)->ready) < 0)
		return true;
	return state->fence || !old || drm_atomic_helper_damage_merged(old, state, &damage);
}

/*
 * Publish the read of @cfb's job in the reservation of the image @obj (an
 * imported image's is its dma-buf's), and take the writes the job waits for
 * under the same lock: a writer that comes later waits for the read, and the
 * job does not wait for it. Each read fence has a context of its own: a
 * reservation keeps only the later of two fences of one context, and a job
 * cancelled before its commit swaps in signals while an older copy runs.
 */
static int apple_cursor_read_begin(struct apple_cursor_fb *cfb,
				   struct drm_gem_object *obj,
				   enum dma_resv_usage usage)
{
	struct apple_cursor_read *read = kzalloc_obj(*read);
	int ret;

	if (!read)
		return -ENOMEM;
	spin_lock_init(&read->lock);
	dma_fence_init(&read->base, &apple_cursor_read_ops, &read->lock,
		       dma_fence_context_alloc(1), 1);
	cfb->read = &read->base;

	ret = dma_resv_lock_interruptible(obj->resv, NULL);
	if (ret)
		return ret;
	ret = dma_resv_reserve_fences(obj->resv, 1);
	if (!ret)
		ret = dma_resv_get_singleton(obj->resv, usage, &cfb->writes);
	/* An exporter's writes, as dma_buf_begin_cpu_access() waits for them. */
	if (!ret && drm_gem_is_imported(obj) && usage != DMA_RESV_USAGE_WRITE)
		ret = dma_resv_get_singleton(obj->resv, DMA_RESV_USAGE_WRITE,
					     &cfb->imported);
	if (!ret)
		dma_resv_add_fence(obj->resv, cfb->read, DMA_RESV_USAGE_READ);
	dma_resv_unlock(obj->resv);
	return ret;
}

/*
 * Everything a copy can fail on, in the ioctl: the shadow, and the mapping
 * of the cursor image, which apple_cursor_atomic_check() made sure of and
 * the framebuffer keeps. Nothing here waits for the exporter. The copy
 * itself waits for @fence and for the fences of the commit, as
 * drm_gem_plane_helper_prepare_fb() took them (@prepared), in the
 * plane's job: its own references, as a reservation drops a fence once it
 * signalled, and with it the error of one that failed. The commit tail
 * takes the shadow only once it is ready (apple_cursor_commit_tail()).
 */
static int apple_cursor_prepare_copy(struct drm_plane *plane,
				     struct drm_plane_state *old,
				     struct drm_plane_state *state,
				     struct dma_fence *fence,
				     struct dma_fence *prepared,
				     enum dma_resv_usage usage)
{
	struct apple_plane_state *as = to_apple_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	struct apple_cursor_fb *cfb;
	struct drm_framebuffer *shadow;
	struct drm_rect src;
	int ret;

	drm_rect_init(&src, state->src_x >> 16, state->src_y >> 16,
		      state->src_w >> 16, state->src_h >> 16);
	if (!apple_cursor_needs_copy(old, state, &src))
		return 0;

	shadow = apple_cursor_shadow_fb(plane, fb->format->format,
					drm_rect_width(&src), drm_rect_height(&src));
	if (IS_ERR(shadow))
		return PTR_ERR(shadow);
	cfb = to_apple_cursor_fb(shadow);
	if (!apple_cursor_src_map(fb, &cfb->map)) {
		drm_framebuffer_put(shadow);
		return -EINVAL;
	}
	/* The job's own references: it may outlive this commit. */
	cfb->src = apple_cursor_ref_get(fb);
	if (!cfb->src) {
		drm_framebuffer_put(shadow);
		return -ENOMEM;
	}

	cfb->rect = src;
	cfb->fence = dma_fence_get(fence);
	cfb->prepared = dma_fence_get(prepared);
	ret = apple_cursor_read_begin(cfb, drm_gem_fb_get_obj(fb, 0), usage);
	if (ret) {
		drm_framebuffer_put(shadow);
		return ret;
	}
	drm_framebuffer_get(shadow);
	/* Queued once the commit swapped its state (apple_cursor_queue_job()). */
	as->job = cfb;

	apple_plane_drop_shadow(as);
	drm_framebuffer_get(fb);
	as->shadow = shadow;
	as->shadow_src = fb;
	as->shadow_rect = src;
	return 0;
}

/* What a commit of @as holds until it is swapped in, or fails. */
static void apple_cursor_release_commit(struct apple_plane_state *as)
{
	struct apple_cursor_fb *cfb = as->job;

	dma_fence_put(as->wait_fence);
	dma_fence_put(as->in_fence);
	as->wait_fence = NULL;
	as->in_fence = NULL;
	if (!cfb)
		return;
	/* A job never queued: no commit waits for it. */
	as->job = NULL;
	apple_cursor_copy_finish(to_apple_plane(as->base.plane)->cursor_q, cfb, -1);
}

/*
 * Start the copy of @new_state, now that its commit has swapped it in. A
 * commit that fails before that leaves the waiting job alone: it may be
 * the copy that the plane's state, kept by that failure, waits for.
 */
void apple_cursor_queue_job(struct drm_plane *plane,
			    struct drm_plane_state *new_state)
{
	struct apple_plane_state *as = to_apple_plane_state(new_state);
	struct apple_cursor_queue *q = to_apple_plane(plane)->cursor_q;
	struct apple_cursor_fb *cfb = as->job, *prev;

	if (!cfb)
		return;
	as->job = NULL;
	spin_lock(&q->lock);
	if (q->closed) {
		spin_unlock(&q->lock);
		apple_cursor_copy_finish(q, cfb, -1);
		return;
	}
	/* One copy waits at most: this one replaces one not started yet. */
	prev = q->next;
	q->next = cfb;
	spin_unlock(&q->lock);
	if (prev)
		apple_cursor_copy_finish(q, prev, -1);
	queue_work(apple_cursor_wq(), &q->copy);
}

/*
 * A direct image is ready once the fences its commit waited for signalled
 * without an error. apple_wait_for_fences() drops a fence that did not
 * signal in time, and does not look at errors; the in-fence is checked on
 * its own, as the chain drm_gem_plane_helper_prepare_fb() puts it in hides
 * its error.
 */
static bool apple_cursor_direct_ready(struct apple_plane_state *as)
{
	struct dma_fence *fence = as->wait_fence;

	if (fence && (!dma_fence_is_signaled(fence) || apple_cursor_fence_failed(fence)))
		return false;
	return !as->in_fence || (dma_fence_get_status(as->in_fence) > 0 &&
				 !apple_cursor_fence_failed(as->in_fence));
}

/*
 * The commit tail's part, after the fence wait and before the present:
 * hide a direct image whose fences failed or timed out, and take the
 * shadow if its copy is done, waiting a bounded while for a copy this
 * commit started. A copy done later is shown by a commit of its own
 * (apple_cursor_publish_work()). A CRTC that is off sends no present, which
 * would note whether it shows the cursor (iomfb_atomic_start()): note it
 * for the presents it replays.
 */
void apple_cursor_commit_tail(struct drm_plane *plane,
			      struct drm_atomic_commit *commit,
			      struct drm_plane_state *old_state,
			      struct drm_plane_state *new_state)
{
	struct apple_plane_state *as = to_apple_plane_state(new_state);
	struct apple_cursor_queue *q = to_apple_plane(plane)->cursor_q;
	struct drm_crtc *crtc = new_state->crtc ?: old_state->crtc;
	struct drm_crtc_state *crtc_state;
	struct apple_cursor_fb *cfb;

	if (!to_apple_plane(plane)->cursor)
		return;

	if (as->direct && new_state->fb) {
		as->unready = !apple_cursor_direct_ready(as);
		if (as->unready)
			dev_warn_ratelimited(plane->dev->dev,
					     "cursor image not ready or failed, cursor hidden\n");
	}
	apple_cursor_release_commit(as);

	if (!as->direct && as->shadow) {
		cfb = to_apple_cursor_fb(as->shadow);
		if (as->shadow != to_apple_plane_state(old_state)->shadow)
			wait_for_completion_timeout(&cfb->done,
						    msecs_to_jiffies(APPLE_CURSOR_PUBLISH_MS));
		spin_lock(&q->lock);
		as->shadow_live = cfb->ready > 0;
		if (!cfb->ready)
			cfb->missed = true;
		spin_unlock(&q->lock);
	}

	crtc_state = crtc ? drm_atomic_get_new_crtc_state(commit, crtc) : NULL;
	if (crtc_state && !crtc_state->active)
		iomfb_cursor_off_h17p(platform_get_drvdata(to_apple_crtc(crtc)->dcp),
				      !(new_state->crtc && new_state->visible &&
					apple_plane_scanout_fb(new_state)));
}

/* Make @fence the producer of @fb's image in @as, or drop the one it has. */
static void apple_cursor_set_producer(struct apple_plane_state *as,
				      struct dma_fence *fence,
				      struct drm_framebuffer *fb)
{
	dma_fence_put(as->producer);
	if (as->producer_fb)
		drm_framebuffer_put(as->producer_fb);
	as->producer = dma_fence_get(fence);
	as->producer_fb = fence ? fb : NULL;
	if (as->producer_fb)
		drm_framebuffer_get(as->producer_fb);
}

/*
 * The image's producer is this commit's in-fence or, with none, the writer
 * of the buffer the commit waits for. With neither, as no writer of the
 * buffer still runs as the commit is prepared, it is the one the
 * same image came with (@producer of @producer_fb, kept in the plane state
 * as it is duplicated): a producer that failed or has not signalled yet
 * keeps a move or replay of the same image, or a state the kernel
 * duplicated for a modeset or a resume, off screen too. A new writer the
 * commit waits for replaces it; a fence of the kernel's own, such as a
 * move of the buffer, does not, and the commit and the copy wait for it as
 * well. Only a commit that swapped its state in makes its in-fence the
 * plane's. Each fence is kept as the fences it is made of at prepare
 * (apple_cursor_fence_snapshot()), so that none that fails later is lost.
 *
 * DCP reads a direct image as any plane's fb, and a shadow as its own: the
 * scanouts of the presents hold both until the firmware is past them
 * (iomfb_scanout_prepare_h17p()), so the plane takes no retirement entry.
 */
static int apple_cursor_prepare_fb(struct drm_plane *plane,
				   struct drm_plane_state *state)
{
	struct drm_plane_state *old = drm_atomic_get_old_plane_state(state->state, plane);
	struct apple_plane_state *as = to_apple_plane_state(state);
	/* The in-fence itself: the helper chains it, and a chain hides its error. */
	struct dma_fence *explicit = apple_cursor_fence_snapshot(state->fence);
	/* An in-fence overrules implicit fencing (drm_gem_plane_helper_prepare_fb()). */
	enum dma_resv_usage usage = explicit ? DMA_RESV_USAGE_KERNEL :
					       DMA_RESV_USAGE_WRITE;
	struct drm_gem_object *obj = state->fb ? drm_gem_fb_get_obj(state->fb, 0) : NULL;
	struct dma_fence *prepared = NULL;
	bool writer;
	int ret;

	/* Before the helper: a writer it takes but this misses is still waited for. */
	writer = !explicit && obj && apple_cursor_resv_writer(obj->resv);
	ret = drm_gem_plane_helper_prepare_fb(plane, state);
	if (ret)
		goto out;
	prepared = apple_cursor_fence_snapshot(state->fence);
	/* With no in-fence, the writer the helper took (@prepared) produced it. */
	if (explicit || writer || as->producer_fb != state->fb)
		apple_cursor_set_producer(as, explicit ?: prepared, state->fb);
	else
		explicit = dma_fence_get(as->producer);

	if (as->direct || !state->fb || !state->visible)
		apple_plane_drop_shadow(as);
	else
		ret = apple_cursor_prepare_copy(plane, old, state, explicit, prepared,
						usage);
	if (ret)
		goto out;
	/* The commit tail checks them (apple_cursor_direct_ready()). */
	if (as->direct && state->fb && state->visible) {
		as->wait_fence = prepared;
		as->in_fence = explicit;
		prepared = NULL;
		explicit = NULL;
	}
out:
	dma_fence_put(prepared);
	dma_fence_put(explicit);
	return ret;
}

/* DCP can scan out @state's fb as it scans out an overlay's. */
static bool apple_cursor_fb_direct(struct drm_plane_state *state)
{
	struct apple_plane_layout layouts[DCP_SURF_MAX_PLANES];
	u32 buf_size;

	return state->fb->modifier == DRM_FORMAT_MOD_LINEAR &&
	       state->fb->format->num_planes == 1 &&
	       !apple_plane_get_fb_layout(state->fb,
					  apple_plane_element_geometry(state->crtc),
					  layouts, &buf_size);
}

/*
 * A cursor never fails the check for its position, so the compositor's
 * frame never fails with it: apple_cursor_rects() puts at least 32x32 on
 * each engine, and a cursor wholly off screen is not visible. DCP scans out
 * the cursor's fb itself when the image alone has 32x32 on each engine,
 * and a padded shadow copy only near an edge or the engines' split.
 *
 * The split is not known here: the firmware sets an engine pair up at a
 * mode set (dcp_peer_modeset_v27()), for timings one engine drives too, and
 * a mode set of an earlier commit may not have run yet. So the image goes
 * direct only if it fits one engine, the pair installed now, and, on a
 * display a pair may scan out (dcp_peer_may_pair_v27()), a pair split at
 * half the width as a mode set installs it. The update takes the split as
 * it is then (apple_cursor_update_rects()).
 */
static int apple_cursor_atomic_check(struct drm_plane *plane,
				     struct drm_atomic_commit *commit)
{
	struct drm_plane_state *state = drm_atomic_get_new_plane_state(commit, plane);
	struct apple_plane_state *as = to_apple_plane_state(state);
	const struct drm_display_mode *mode;
	struct drm_crtc_state *crtc_state;
	struct platform_device *pdev;
	struct apple_dcp *target;
	struct dcp_rect src, dst;
	struct apple_dcp *dcp;
	struct iosys_map map;
	bool scaled, fits, f;
	int ret;

	as->direct = false;
	as->cursor_scaled = false;
	/* The helper would keep it: drm_gem_plane_helper_prepare_fb(). */
	if (!state->fb && state->fence)
		return -EINVAL;
	if (!state->crtc)
		return 0;

	crtc_state = drm_atomic_get_crtc_state(commit, state->crtc);
	if (IS_ERR(crtc_state))
		return PTR_ERR(crtc_state);

	pdev = to_apple_crtc(state->crtc)->dcp;
	target = pdev ? platform_get_drvdata(pdev) : NULL;
	scaled = apple_plane_is_scaled(target, crtc_state,
				       apple_commit_underscan(target, state->crtc,
							      commit, NULL, NULL));

	ret = drm_atomic_helper_check_plane_state(state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  true, true);
	if (ret)
		return ret;
	if (!state->fb)
		return 0;

	/* The shadow holds whole pixels, at most APPLE_CURSOR_MAX square. */
	if ((state->src_x | state->src_y | state->src_w | state->src_h) & 0xffff ||
	    state->src_w > APPLE_CURSOR_MAX << 16 ||
	    state->src_h > APPLE_CURSOR_MAX << 16)
		return -EINVAL;

	/*
	 * The copy reads the image through a kernel mapping: a local buffer's
	 * own, or the one an imported image got as its framebuffer was made
	 * (apple_cursor_src_fb_create()), not in a commit, as the exporter's
	 * map may wait without a bound. Refuse an image without one, wherever
	 * the cursor is, so that a cursor never fails a commit for its
	 * position.
	 */
	if (!apple_cursor_src_map(state->fb, &map))
		return -EINVAL;

	if (!state->visible)
		return 0;

	/*
	 * On a scaled or underscanned CRTC, map the cursor through the same
	 * viewport as the primary and always scan out from the padded shadow
	 * copy so DCP places and scales it in physical panel coordinates.
	 */
	if (scaled) {
		const struct drm_display_mode *phys;
		struct dcp_scale_viewport vp;

		ret = apple_plane_scaled_viewport(target, crtc_state, state->crtc,
						  commit, &phys, &vp);
		if (ret)
			return ret;
		as->cursor_vp = vp;
		as->cursor_scaled = true;
		if (!apple_cursor_scaled_rects(state, crtc_state, target, phys,
					       &vp, 0, &src, &dst))
			state->visible = false;
		return 0;
	}

	/* Nothing on screen that DCP can take: too small an output. */
	mode = &crtc_state->mode;
	if (!apple_cursor_rects(state, mode, 0, false, &fits, &src, &dst)) {
		state->visible = false;
		return 0;
	}
	dcp = apple_cursor_dcp(state->crtc);
	if (fits && dcp_peer_may_pair_v27(dcp))
		fits = apple_cursor_rects(state, mode, mode->hdisplay / 2, false, &f,
					  &src, &dst) && f;
	if (fits)
		fits = apple_cursor_rects(state, mode, dcp_peer_split_width_v27(dcp),
					  false, &f, &src, &dst) && f;
	if (fits)
		as->direct = apple_cursor_fb_direct(state);

	return 0;
}

static void apple_cursor_cleanup_fb(struct drm_plane *plane,
				    struct drm_plane_state *state)
{
	apple_cursor_release_commit(to_apple_plane_state(state));
	apple_plane_cleanup_fb(plane, state);
}

static const struct drm_plane_helper_funcs apple_cursor_plane_helper_funcs = {
	.prepare_fb	= apple_cursor_prepare_fb,
	.cleanup_fb	= apple_cursor_cleanup_fb,
	.atomic_check	= apple_cursor_atomic_check,
	.atomic_update	= apple_plane_atomic_update,
};

VISIBLE_IF_KUNIT const struct drm_plane_helper_funcs apple_primary_plane_helper_funcs = {
	.prepare_fb	= apple_plane_prepare_fb,
	.cleanup_fb	= apple_plane_cleanup_fb,
	.atomic_check	= apple_plane_atomic_check,
	.atomic_update	= apple_plane_atomic_update,
	.get_scanout_buffer = drm_fb_dma_get_scanout_buffer,
};

static const struct drm_plane_helper_funcs apple_plane_helper_funcs = {
	.prepare_fb	= apple_plane_prepare_fb,
	.cleanup_fb	= apple_plane_cleanup_fb,
	.atomic_check	= apple_plane_atomic_check,
	.atomic_update	= apple_plane_atomic_update,
};

/* drm_atomic_helper_plane_create_state() for struct apple_plane_state */
static struct drm_plane_state *apple_plane_create_state(struct drm_plane *plane)
{
	struct apple_plane_state *state = kzalloc_obj(*state);

	if (!state)
		return ERR_PTR(-ENOMEM);

	__drm_atomic_helper_plane_state_init(&state->base, plane);

	return &state->base;
}

static struct drm_plane_state *
apple_plane_duplicate_state(struct drm_plane *plane)
{
	struct apple_plane_state *apple_plane_state, *old_apple_plane_state;

	if (!plane->state)
		return NULL;

	old_apple_plane_state = to_apple_plane_state(plane->state);
	apple_plane_state = kzalloc(sizeof(*apple_plane_state), GFP_KERNEL);
	if (!apple_plane_state)
		return NULL;

	__drm_atomic_helper_plane_duplicate_state(plane, &apple_plane_state->base);

	apple_plane_state->surf = old_apple_plane_state->surf;
	apple_plane_state->src_rect = old_apple_plane_state->src_rect;
	apple_plane_state->dst_rect = old_apple_plane_state->dst_rect;
	apple_plane_state->scaled_dst = old_apple_plane_state->scaled_dst;
	apple_plane_state->has_scaled_dst = old_apple_plane_state->has_scaled_dst;
	apple_plane_state->iova = old_apple_plane_state->iova;
	apple_plane_state->shadow = old_apple_plane_state->shadow;
	apple_plane_state->shadow_src = old_apple_plane_state->shadow_src;
	apple_plane_state->shadow_rect = old_apple_plane_state->shadow_rect;
	apple_plane_state->cursor_vp = old_apple_plane_state->cursor_vp;
	apple_plane_state->cursor_scaled = old_apple_plane_state->cursor_scaled;
	if (apple_plane_state->shadow)
		drm_framebuffer_get(apple_plane_state->shadow);
	if (apple_plane_state->shadow_src)
		drm_framebuffer_get(apple_plane_state->shadow_src);
	apple_cursor_set_producer(apple_plane_state, old_apple_plane_state->producer,
				  old_apple_plane_state->producer_fb);

	return &apple_plane_state->base;
}

static void apple_plane_destroy_state(struct drm_plane *plane,
				      struct drm_plane_state *state)
{
	apple_plane_cleanup_fb(plane, state);
	apple_cursor_release_commit(to_apple_plane_state(state));
	apple_plane_drop_shadow(to_apple_plane_state(state));
	apple_cursor_set_producer(to_apple_plane_state(state), NULL, NULL);
	drm_atomic_helper_plane_destroy_state(plane, state);
}

static const struct drm_plane_funcs apple_plane_funcs = {
	.update_plane		= drm_atomic_helper_update_plane,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.atomic_create_state	= apple_plane_create_state,
	.atomic_duplicate_state = apple_plane_duplicate_state,
	.atomic_destroy_state	= apple_plane_destroy_state,
	.format_mod_supported = apple_plane_format_mod_supported,
	DRM_PANIC_PLANE_FUNCS,
};

static const struct drm_plane_funcs apple_plane_funcs_eg = {
	.update_plane		= drm_atomic_helper_update_plane,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.atomic_create_state	= apple_plane_create_state,
	.atomic_duplicate_state = apple_plane_duplicate_state,
	.atomic_destroy_state	= apple_plane_destroy_state,
	.format_mod_supported = apple_plane_format_mod_supported_eg,
	DRM_PANIC_PLANE_FUNCS,
};

/*
 * Table of supported formats, mapping from DRM fourccs to DCP fourccs.
 *
 * For future work, DCP supports more formats not listed, including YUV
 * formats, an extra RGBA format, and a biplanar RGB10_A8 format (fourcc b3a8)
 * used for HDR.
 *
 * Note: we don't have non-alpha formats but userspace breaks without XRGB. It
 * doesn't matter for the primary plane, but cursors/overlays must not
 * advertise formats without alpha.
 */
static const u32 dcp_primary_formats[] = {
	DRM_FORMAT_ABGR16161616F,
	DRM_FORMAT_XRGB2101010,
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV16,
	DRM_FORMAT_NV24,
	DRM_FORMAT_P010,
	DRM_FORMAT_P210,
#if defined(DRM_FORMAT_P410)
	DRM_FORMAT_P410,
#endif
	DRM_FORMAT_P030,
	DRM_FORMAT_P230,
#if defined(DRM_FORMAT_P430)
	DRM_FORMAT_P430,
#endif
};

/* The H17P alpha semantics of 10-bit XRGB are unknown. */
static const u32 dcp_primary_formats_h17p[] = {
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV16,
	DRM_FORMAT_NV24,
	DRM_FORMAT_P010,
	DRM_FORMAT_P210,
#if defined(DRM_FORMAT_P410)
	DRM_FORMAT_P410,
#endif
	DRM_FORMAT_P030,
};

static const u32 dcp_overlay_formats[] = {
	DRM_FORMAT_ABGR16161616F,
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV16,
	DRM_FORMAT_NV24,
	DRM_FORMAT_P010,
	DRM_FORMAT_P210,
#if defined(DRM_FORMAT_P410)
	DRM_FORMAT_P410,
#endif
	DRM_FORMAT_P030,
	DRM_FORMAT_P230,
#if defined(DRM_FORMAT_P430)
	DRM_FORMAT_P430,
#endif
};

/*
 * Firmware 27 that blends XRGB's X byte as alpha, on a panel whose pipe
 * takes it as opaque once the opaque-X property is set, with the id
 * verified for the build (iomfb_v27_opaque_x_offers_xrgb()): the alpha
 * formats, and XRGB8888 and XBGR8888
 * for compositors that ask for them first. What the 2-bit X of 10-bit
 * XRGB does there is unmeasured, so XRGB2101010 stays out.
 */
static const u32 dcp_primary_formats_opaque_x[] = {
	DRM_FORMAT_ABGR16161616F,
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV16,
	DRM_FORMAT_NV24,
	DRM_FORMAT_P010,
	DRM_FORMAT_P210,
#if defined(DRM_FORMAT_P410)
	DRM_FORMAT_P410,
#endif
	DRM_FORMAT_P030,
	DRM_FORMAT_P230,
#if defined(DRM_FORMAT_P430)
	DRM_FORMAT_P430,
#endif
};

/*
 * Formats for the 12.x firmware which does not support "l10r" / ARGB2101010
 */
static const u32 dcp_primary_formats_12_x[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV16,
	DRM_FORMAT_NV24,
	DRM_FORMAT_P010,
	DRM_FORMAT_P210,
#if defined(DRM_FORMAT_P410)
	DRM_FORMAT_P410,
#endif
};

static const u32 dcp_overlay_formats_12_x[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV16,
	DRM_FORMAT_NV24,
	DRM_FORMAT_P010,
	DRM_FORMAT_P210,
#if defined(DRM_FORMAT_P410)
	DRM_FORMAT_P410,
#endif
};

static u64 format_modifiers[] = {
	DRM_FORMAT_MOD_APPLE_INTERCHANGE,
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID
};

static u64 format_modifiers_no_ix[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID
};

/* The formats a primary plane offers; see apple_plane_init(). */
VISIBLE_IF_KUNIT const u32 *apple_plane_primary_formats(bool supports_l10r,
							bool supports_xrgb2101010,
							bool xrgb_is_alpha,
							bool xrgb_opaque_x,
							bool native26,
							u32 *num_fmts)
{
	static const u32 native_formats[] = { DRM_FORMAT_XRGB8888 };

	if (native26) {
		*num_fmts = ARRAY_SIZE(native_formats);
		return native_formats;
	}
	if (xrgb_is_alpha && xrgb_opaque_x) {
		*num_fmts = ARRAY_SIZE(dcp_primary_formats_opaque_x);
		return dcp_primary_formats_opaque_x;
	}
	if (xrgb_is_alpha) {
		/*
		 * The firmware blends the X byte as alpha and this pipe has no
		 * opaque-X property: offer only formats with alpha, so that
		 * compositors write it instead of leaving whatever the
		 * renderer stored there.
		 */
		*num_fmts = ARRAY_SIZE(dcp_overlay_formats);
		return dcp_overlay_formats;
	}
	if (supports_l10r && supports_xrgb2101010) {
		*num_fmts = ARRAY_SIZE(dcp_primary_formats);
		return dcp_primary_formats;
	}
	if (supports_l10r) {
		*num_fmts = ARRAY_SIZE(dcp_primary_formats_h17p);
		return dcp_primary_formats_h17p;
	}
	*num_fmts = ARRAY_SIZE(dcp_primary_formats_12_x);
	return dcp_primary_formats_12_x;
}

/*
 * @xrgb_is_alpha: the firmware blends XRGB's X byte as alpha.
 * @xrgb_opaque_x: the DCP sends the property that makes its pipe take X as
 * opaque, verified for its build (iomfb_v27_opaque_x_offers_xrgb()), so
 * XRGB is offered all the same.
 */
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
				   bool element_geometry)
{
	const struct drm_plane_funcs *funcs = element_geometry ?
		&apple_plane_funcs_eg : &apple_plane_funcs;
	struct apple_plane *plane;
	unsigned int blend_modes;
	const u32 *fmts;
	u32 num_fmts;
	int ret;

	switch (type) {
	case DRM_PLANE_TYPE_PRIMARY:
		fmts = apple_plane_primary_formats(supports_l10r,
						   supports_xrgb2101010,
						   xrgb_is_alpha, xrgb_opaque_x,
						   native26, &num_fmts);
		plane = drmm_universal_plane_alloc(dev, struct apple_plane, base, possible_crtcs,
				       funcs, fmts, num_fmts,
				       interchange ? format_modifiers : format_modifiers_no_ix,
				       type, NULL);
		break;
	case DRM_PLANE_TYPE_OVERLAY:
	case DRM_PLANE_TYPE_CURSOR:
		if (supports_l10r) {
			fmts = dcp_overlay_formats;
			num_fmts = ARRAY_SIZE(dcp_overlay_formats);
		} else {
			fmts = dcp_overlay_formats_12_x;
			num_fmts = ARRAY_SIZE(dcp_overlay_formats_12_x);
		}
		plane = drmm_universal_plane_alloc(dev, struct apple_plane, base, possible_crtcs,
				       funcs, fmts, num_fmts,
				       interchange ? format_modifiers : format_modifiers_no_ix,
				       type, NULL);
		break;
	default:
		return ERR_PTR(-EINVAL);
	}

	if (IS_ERR(plane))
		return ERR_PTR(PTR_ERR(plane));

	/*
	 * The surface flag is_premultiplied selects pre-multiplied blending;
	 * without it DCP applies the alpha channel as coverage. Firmware whose
	 * swap surface has no such flag only blends by coverage.
	 */
	blend_modes = BIT(DRM_MODE_BLEND_COVERAGE);
	if (premultiplied)
		blend_modes |= BIT(DRM_MODE_BLEND_PREMULTI);
	ret = drm_plane_create_blend_mode_property(&plane->base, blend_modes);
	if (ret)
		return ERR_PTR(ret);

	drm_plane_create_color_properties(&plane->base,
					  (1 << DRM_COLOR_ENCODING_MAX) - 1,
					  (1 << DRM_COLOR_RANGE_MAX) - 1,
					  DRM_COLOR_YCBCR_BT709,
					  DRM_COLOR_YCBCR_LIMITED_RANGE);

	if (type == DRM_PLANE_TYPE_PRIMARY)
		drm_plane_helper_add(&plane->base, &apple_primary_plane_helper_funcs);
	else
		drm_plane_helper_add(&plane->base, &apple_plane_helper_funcs);

	plane->iomfb_surf = iomfb_surf;

	return &plane->base;
}

/* Cursor formats: four bytes per pixel with alpha, so the copy is the same. */
static const u32 dcp_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_ARGB2101010,
};

/*
 * A cursor plane scanned out from a padded copy of each new cursor image
 * (apple_cursor_prepare_copy()), so that it can sit at any position.
 */
struct drm_plane *apple_plane_init_cursor(struct drm_device *dev,
					  unsigned long possible_crtcs,
					  u32 iomfb_surf)
{
	struct apple_cursor_queue *q;
	struct apple_plane *plane;
	int ret;

	plane = drmm_universal_plane_alloc(dev, struct apple_plane, base, possible_crtcs,
					   &apple_plane_funcs, dcp_cursor_formats,
					   ARRAY_SIZE(dcp_cursor_formats),
					   format_modifiers_no_ix, DRM_PLANE_TYPE_CURSOR, NULL);
	if (IS_ERR(plane))
		return ERR_CAST(plane);

	ret = drm_plane_create_blend_mode_property(&plane->base,
						   BIT(DRM_MODE_BLEND_COVERAGE) |
						   BIT(DRM_MODE_BLEND_PREMULTI));
	if (ret)
		return ERR_PTR(ret);

	/* Damage to the same buffer asks for a new copy (apple_cursor_needs_copy()). */
	drm_plane_enable_fb_damage_clips(&plane->base);
	q = drmm_kzalloc(dev, sizeof(*q), GFP_KERNEL);
	if (!q)
		return ERR_PTR(-ENOMEM);
	spin_lock_init(&q->lock);
	INIT_WORK(&q->copy, apple_cursor_copy_work);
	INIT_WORK(&q->publish, apple_cursor_publish_work);
	q->plane = &plane->base;

	drm_plane_helper_add(&plane->base, &apple_cursor_plane_helper_funcs);
	plane->iomfb_surf = iomfb_surf;
	plane->cursor = true;
	plane->cursor_q = q;
	return &plane->base;
}

/* The formats the T6030 (14.x firmware) external and 26.6 scanout were qualified with. */
static const u32 dcp_primary_formats_14_7_8bit[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
};

/* The formats the T6030 (14.7 firmware) internal panel scanout was qualified with. */
static const u32 dcp_primary_formats_14_7[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB2101010,
	DRM_FORMAT_ARGB2101010,
};

struct drm_plane *apple_plane_init_v14_7(struct drm_device *dev,
					 unsigned long possible_crtcs,
					 u32 iomfb_surf,
					 enum drm_plane_type type,
					 bool internal_v14_7)
{
	const u32 *formats = internal_v14_7 ? dcp_primary_formats_14_7 :
					      dcp_primary_formats_14_7_8bit;
	unsigned int format_count = internal_v14_7 ?
				    ARRAY_SIZE(dcp_primary_formats_14_7) :
				    ARRAY_SIZE(dcp_primary_formats_14_7_8bit);
	struct apple_plane *plane;
	int ret;

	if (type != DRM_PLANE_TYPE_PRIMARY)
		return ERR_PTR(-EINVAL);

	plane = drmm_universal_plane_alloc(dev, struct apple_plane, base, possible_crtcs,
					   &apple_plane_funcs, formats, format_count,
					   format_modifiers_no_ix, type, NULL);
	if (IS_ERR(plane))
		return ERR_CAST(plane);

	/*
	 * v14.7 sets surface[2] (is_premultiplied) only for opaque XRGB
	 * formats; ARGB surfaces pass 0 so DCP blends alpha as coverage.
	 */
	ret = drm_plane_create_blend_mode_property(&plane->base,
						   BIT(DRM_MODE_BLEND_COVERAGE));
	if (ret)
		return ERR_PTR(ret);

	drm_plane_helper_add(&plane->base, &apple_primary_plane_helper_funcs);
	plane->iomfb_surf = iomfb_surf;

	return &plane->base;
}

#if IS_ENABLED(CONFIG_DRM_APPLE_DCP_T8132)
#include "iomfb_m4_present.h"

static const u32 dcp_primary_formats_v26_6[] = {
	DRM_FORMAT_XRGB2101010,
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
};

static int apple_plane_atomic_check_v26_6(struct drm_plane *plane,
					struct drm_atomic_commit *commit)
{
	struct drm_plane_state *new = drm_atomic_get_new_plane_state(commit, plane);
	struct drm_crtc_state *crtc_state;
	struct dcp_m4_frame frame;
	int ret;

	if (!new->crtc)
		return 0;
	crtc_state = drm_atomic_get_crtc_state(commit, new->crtc);
	if (IS_ERR(crtc_state))
		return PTR_ERR(crtc_state);
	ret = drm_atomic_helper_check_plane_state(new, crtc_state,
						DRM_PLANE_NO_SCALING,
						DRM_PLANE_NO_SCALING, false, true);
	if (ret)
		return ret;
	if (!new->visible)
		return crtc_state->active ? -EINVAL : 0;
	return iomfb_m4_plane_frame(new, crtc_state->mode.hdisplay,
				     crtc_state->mode.vdisplay, &frame);
}

static const struct drm_plane_helper_funcs apple_primary_plane_helper_funcs_v26_6 = {
	.prepare_fb = apple_plane_prepare_fb,
	.cleanup_fb = apple_plane_cleanup_fb,
	.atomic_check = apple_plane_atomic_check_v26_6,
	.atomic_update = apple_plane_atomic_update,
	.get_scanout_buffer = drm_fb_dma_get_scanout_buffer,
};

struct drm_plane *apple_plane_init_v26_6(struct drm_device *dev,
				      unsigned long possible_crtcs, u32 iomfb_surf)
{
	struct apple_plane *plane;
	int ret;

	plane = drmm_universal_plane_alloc(dev, struct apple_plane, base,
					   possible_crtcs, &apple_plane_funcs,
					   dcp_primary_formats_v26_6,
					   ARRAY_SIZE(dcp_primary_formats_v26_6),
					   format_modifiers,
					   DRM_PLANE_TYPE_PRIMARY, NULL);
	if (IS_ERR(plane))
		return ERR_CAST(plane);

	/*
	 * v26.6 sets surface[2] (is_premultiplied) only for XRGB8888;
	 * ARGB8888 surfaces pass 0 so DCP blends alpha as coverage.
	 */
	ret = drm_plane_create_blend_mode_property(&plane->base,
						   BIT(DRM_MODE_BLEND_COVERAGE));
	if (ret)
		return ERR_PTR(ret);

	drm_plane_helper_add(&plane->base, &apple_primary_plane_helper_funcs_v26_6);
	plane->iomfb_surf = iomfb_surf;
	return &plane->base;
}
#endif
