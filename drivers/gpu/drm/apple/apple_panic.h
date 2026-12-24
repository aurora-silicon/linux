/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef __APPLE_PANIC_H__
#define __APPLE_PANIC_H__

#include <linux/types.h>

struct apple_plane;
struct drm_device;
struct drm_framebuffer;
struct drm_gem_dma_object;
struct drm_plane;
struct drm_plane_state;
struct drm_scanout_buffer;
struct iommu_domain;

/*
 * What the panic handler draws into: the framebuffer DCP was last given and,
 * when DCP shows its idle cache instead, that cache. Filled and used under
 * the device's panic lock only. It holds no references: get_scanout_buffer()
 * fills it anew from &apple_plane.panic_state for each panic screen.
 */
struct apple_panic_target {
	/* The framebuffer: a kernel mapping, or its pages found by DVA. */
	void *vaddr;
	struct iommu_domain *domain;
	dma_addr_t dva;
	/* The page the last pixel was in. */
	dma_addr_t page_dva;
	void *page;

	/* The displayed part of it, in pixels. */
	u32 x, y;
	/* Bytes per row, or tiles per row if it is Interchange. */
	u32 pitch;
	u32 meta_offset, meta_size, size;
	bool interchange;
	/* Interchange: the metadata says that all tiles are uncompressed. */
	bool raw;
	/* The X bits of a format without alpha. */
	u32 opaque;

	/* The idle cache: a linear copy of the whole framebuffer, or NULL. */
	void *idle;
	u32 idle_pitch;
	size_t idle_size;
};

#ifdef CONFIG_DRM_PANIC
/* DCP is about to be given @state, or is no longer showing it. */
void apple_panic_set_state(struct apple_plane *plane, struct drm_plane_state *state);
void apple_panic_forget_state(struct apple_plane *plane, struct drm_plane_state *state);
/* Replace a pointer that get_scanout_buffer() follows; the old one is unused after. */
void apple_panic_replace_obj(struct drm_device *drm, struct drm_gem_dma_object **slot,
			     struct drm_gem_dma_object *obj, size_t *slot_size, size_t size);

int apple_panic_get_scanout_buffer(struct drm_plane *plane, struct drm_scanout_buffer *sb);
void apple_panic_flush(struct drm_plane *plane);

#define APPLE_PANIC_PLANE_HELPER_FUNCS \
	.get_scanout_buffer = apple_panic_get_scanout_buffer, \
	.panic_flush = apple_panic_flush

#if IS_ENABLED(CONFIG_KUNIT)
u32 apple_panic_ix_offset(u32 x, u32 y, u32 tiles_per_row);
int apple_panic_target_init(struct apple_panic_target *t, const struct drm_plane_state *state,
			    struct iommu_domain *domain, struct drm_scanout_buffer *sb);
void apple_panic_target_flush(struct apple_panic_target *t);
#endif
#else
static inline void apple_panic_set_state(struct apple_plane *plane,
					 struct drm_plane_state *state) { }
static inline void apple_panic_forget_state(struct apple_plane *plane,
					    struct drm_plane_state *state) { }
static inline void apple_panic_replace_obj(struct drm_device *drm,
					   struct drm_gem_dma_object **slot,
					   struct drm_gem_dma_object *obj,
					   size_t *slot_size, size_t size)
{
	*slot = obj;
	*slot_size = size;
}

#define APPLE_PANIC_PLANE_HELPER_FUNCS \
	.get_scanout_buffer = NULL
#endif

#endif
