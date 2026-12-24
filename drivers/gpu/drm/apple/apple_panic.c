// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * The DRM panic screen.
 *
 * After a panic nothing can be asked of DCP: a swap is a sequence of RTKit
 * messages with replies and callbacks that need interrupts, workqueues and
 * locks a stopped CPU may hold. DCP itself goes on scanning out the last
 * framebuffer it was given, so the panic screen is drawn into that one, in
 * place, by the CPU.
 *
 * A compositor's framebuffer belongs to the GPU driver and has no kernel
 * mapping. Its pages are found through the display's own IOMMU mapping,
 * which exists for as long as the framebuffer does. That takes no preparation
 * per frame and leaves nothing behind that could outlive the framebuffer.
 */

#include <linux/align.h>
#include <linux/cacheflush.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/string.h>

#include <drm/drm_device.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_panic.h>
#include <drm/drm_plane.h>
#include <drm/drm_rect.h>

#include <kunit/visibility.h>

#include "../drm_panic_internal.h"
#include "apple_panic.h"
#include "dcp.h"
#include "plane.h"

#define IX_TILE		16	/* pixels, both ways */
#define IX_TILE_BYTES	(IX_TILE * IX_TILE * 4)
/*
 * Interchange metadata has a byte for each 8x4 block. This one says that the
 * block's 32 pixels of 4 bytes are stored as they are
 * (AIL_COMP_UNCOMPRESSED_4 in Mesa).
 */
#define IX_META_RAW_4	0x7f

/*
 * Byte offset of a 4-byte pixel in an Interchange surface whose blocks are
 * all uncompressed (AIL_TILING_INTERCHANGE in Mesa): 16x16 tiles in rows, in
 * a tile 8x4 blocks in rows, in a block the pixels in Z-order, x first.
 */
VISIBLE_IF_KUNIT u32 apple_panic_ix_offset(u32 x, u32 y, u32 tiles_per_row)
{
	u32 tile = y / IX_TILE * tiles_per_row + x / IX_TILE;
	u32 block = (y >> 2 & 3) << 1 | (x >> 3 & 1);
	u32 pixel = (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2;

	return tile * IX_TILE_BYTES + (block << 5 | pixel) * 4;
}

/*
 * The CPU address of a byte of the framebuffer, good up to the end of its
 * page, or NULL. No locks, no allocation: DART's page table is in memory.
 */
static void *apple_panic_addr(struct apple_panic_target *t, u32 offset)
{
	dma_addr_t dva, page;
	phys_addr_t phys;

	if (t->vaddr)
		return t->vaddr + offset;

	dva = t->dva + offset;
	page = ALIGN_DOWN(dva, PAGE_SIZE);
	if (page != t->page_dva) {
		t->page_dva = page;
		phys = iommu_iova_to_phys(t->domain, page);
		/* Only RAM has an address in the linear map. */
		t->page = phys && pfn_is_map_memory(PHYS_PFN(phys)) ?
			  phys_to_virt(phys) : NULL;
	}

	return t->page ? t->page + offset_in_page(dva) : NULL;
}

static void apple_panic_clean(struct apple_panic_target *t, u32 offset, u32 size)
{
	while (size) {
		u32 len = min_t(u32, size, PAGE_SIZE - offset_in_page(t->dva + offset));
		void *p = apple_panic_addr(t, offset);

		if (p)
			dcache_clean_poc((unsigned long)p, (unsigned long)p + len);
		offset += len;
		size -= len;
	}
}

/*
 * Mark all of the surface uncompressed, before the first pixel is written:
 * from then on any content of a tile is valid, and DCP never decompresses
 * pixels as if they were compressed data.
 */
static void apple_panic_ix_raw(struct apple_panic_target *t)
{
	u32 offset = t->meta_offset, size = t->meta_size;

	while (size) {
		u32 len = min_t(u32, size, PAGE_SIZE - offset_in_page(t->dva + offset));
		void *p = apple_panic_addr(t, offset);

		if (p)
			memset(p, IX_META_RAW_4, len);
		offset += len;
		size -= len;
	}
	apple_panic_clean(t, t->meta_offset, t->meta_size);
	t->raw = true;
}

static void apple_panic_set_pixel(struct drm_scanout_buffer *sb, unsigned int x,
				  unsigned int y, u32 color)
{
	struct apple_panic_target *t = sb->private;
	u32 offset;
	u32 *p;

	if (x >= sb->width || y >= sb->height)
		return;
	x += t->x;
	y += t->y;
	color |= t->opaque;

	if (t->interchange) {
		if (!t->raw)
			apple_panic_ix_raw(t);
		offset = apple_panic_ix_offset(x, y, t->pitch);
	} else {
		offset = y * t->pitch + x * 4;
	}
	p = apple_panic_addr(t, offset);
	if (p)
		WRITE_ONCE(*p, color);
	if (t->idle)
		WRITE_ONCE(*(u32 *)(t->idle + (size_t)y * t->idle_pitch + x * 4), color);
}

/*
 * The formats a desktop is scanned out in that the panic screen can draw.
 * Half floats and YCbCr are not among them.
 */
static bool apple_panic_format(u32 format, u32 *opaque)
{
	switch (format) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_XBGR8888:
		/* Some firmware blends the X byte as alpha. */
		*opaque = GENMASK(31, 24);
		return true;
	case DRM_FORMAT_XRGB2101010:
		*opaque = GENMASK(31, 30);
		return true;
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_ARGB2101010:
		*opaque = 0;
		return true;
	default:
		return false;
	}
}

VISIBLE_IF_KUNIT int apple_panic_target_init(struct apple_panic_target *t,
					     const struct drm_plane_state *state,
					     struct iommu_domain *domain,
					     struct drm_scanout_buffer *sb)
{
	struct apple_plane_layout layouts[DCP_SURF_MAX_PLANES];
	struct drm_framebuffer *fb = state ? state->fb : NULL;
	struct drm_gem_dma_object *obj;
	u32 buf_size, width, height;

	*t = (struct apple_panic_target){ .page_dva = DMA_MAPPING_ERROR };

	if (!fb || !state->visible)
		return -EINVAL;
	if (!apple_panic_format(fb->format->format, &t->opaque))
		return -EOPNOTSUPP;

	/* Refuses the modifiers DCP does not take, and bounds all offsets. */
	if (apple_plane_get_fb_layout(fb, false, layouts, &buf_size))
		return -EINVAL;

	/* Another CRTC may show another part of the same framebuffer. */
	if (state->src.x1 < 0 || state->src.y1 < 0)
		return -EINVAL;
	t->x = state->src.x1 >> 16;
	t->y = state->src.y1 >> 16;
	width = drm_rect_width(&state->src) >> 16;
	height = drm_rect_height(&state->src) >> 16;
	if (!width || !height || t->x + width > fb->width || t->y + height > fb->height)
		return -EINVAL;

	obj = drm_fb_dma_get_gem_obj(fb, 0);
	if (obj->vaddr)
		t->vaddr = obj->vaddr + fb->offsets[0];
	else if (domain)
		t->domain = domain;
	else
		return -ENODEV;
	t->dva = obj->dma_addr + fb->offsets[0];
	t->size = buf_size;

	if (fb->modifier == DRM_FORMAT_MOD_APPLE_INTERCHANGE) {
		t->interchange = true;
		t->pitch = layouts[0].image.width_tiles;
		t->meta_offset = layouts[0].image.meta_offset;
		t->meta_size = layouts[0].image.meta_size;
	} else {
		t->pitch = fb->pitches[0];
	}

	/* A buffer whose pages cannot be written is no use to anybody. */
	if (!apple_panic_addr(t, 0) || !apple_panic_addr(t, buf_size - 1))
		return -ENODEV;

	sb->format = fb->format;
	sb->width = width;
	sb->height = height;
	sb->pitch[0] = fb->pitches[0];
	sb->set_pixel = apple_panic_set_pixel;
	sb->private = t;

	return 0;
}

/* DCP reads memory, not the CPU's caches. */
VISIBLE_IF_KUNIT void apple_panic_target_flush(struct apple_panic_target *t)
{
	apple_panic_clean(t, 0, t->size);
	if (t->idle)
		dcache_clean_poc((unsigned long)t->idle,
				 (unsigned long)t->idle + t->idle_size);
}

int apple_panic_get_scanout_buffer(struct drm_plane *plane, struct drm_scanout_buffer *sb)
{
	struct apple_plane *aplane = to_apple_plane(plane);
	struct drm_plane_state *state = aplane->panic_state;
	struct apple_panic_target *t = &aplane->panic;
	int ret;

	ret = apple_panic_target_init(t, state,
				      iommu_get_domain_for_dev(drm_dev_dma_dev(plane->dev)),
				      sb);
	if (ret)
		return ret;

	if (state->crtc)
		t->idle = dcp_panic_idle_cache(to_apple_crtc(state->crtc)->dcp, state->fb,
					       &t->idle_pitch, &t->idle_size);
	return 0;
}

void apple_panic_flush(struct drm_plane *plane)
{
	apple_panic_target_flush(&to_apple_plane(plane)->panic);
}

/*
 * &drm_plane.state is the state of the newest commit, which may still wait
 * for the GPU: DCP shows the framebuffer of the state before it. So remember
 * the state each commit hands to DCP. It lives until the commit after it is
 * done, and apple_panic_forget_state() is called before it is freed.
 */
void apple_panic_set_state(struct apple_plane *plane, struct drm_plane_state *state)
{
	unsigned long flags;

	drm_panic_lock(plane->base.dev, flags);
	plane->panic_state = state;
	drm_panic_unlock(plane->base.dev, flags);
}

void apple_panic_forget_state(struct apple_plane *plane, struct drm_plane_state *state)
{
	unsigned long flags;

	drm_panic_lock(plane->base.dev, flags);
	if (plane->panic_state == state)
		plane->panic_state = NULL;
	drm_panic_unlock(plane->base.dev, flags);
}

void apple_panic_replace_obj(struct drm_device *drm, struct drm_gem_dma_object **slot,
			     struct drm_gem_dma_object *obj, size_t *slot_size, size_t size)
{
	unsigned long flags;

	drm_panic_lock(drm, flags);
	*slot = obj;
	*slot_size = size;
	drm_panic_unlock(drm, flags);
}
