// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint32_t uint32_t;
typedef uint64_t uint64_t;

#define PAGE_SHIFT 14U
#define PAGE_SIZE (1ULL << PAGE_SHIFT)
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define SZ_64 64ULL
#define SZ_1K 1024ULL
#define SZ_4K 4096ULL
#define SZ_64K 65536ULL
#define SZ_2M (2ULL * 1024ULL * 1024ULL)
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define GFP_KERNEL 0
#define LMEM_BAR 2
#define IORESOURCE_MEM_NONPOSTED (1UL << 7)

#define XE_VRAM_FLAGS_NEED64K (1U << 0)
#define XE_BO_FLAG_SYSTEM (1U << 0)
#define XE_BO_FLAG_VRAM0 (1U << 1)
#define XE_BO_FLAG_FORCE_WC (1U << 2)
#define XE_BO_FLAG_NEEDS_CPU_ACCESS (1U << 3)
#define XE_BO_FLAG_GGTT (1U << 4)
#define XE_BO_FLAG_GGTT_INVALIDATE (1U << 5)
#define XE_BO_FLAG_PINNED_NORESTORE (1U << 6)
#define XE_BO_FLAG_VRAM_IF_DGFX(tile) ((tile)->xe->info.is_dgfx ? XE_BO_FLAG_VRAM0 : XE_BO_FLAG_SYSTEM)
#define XE_MEM_POOL_BO_FLAG_INIT_SHADOW_COPY (1U << 0)
#define DRM_XE_GEM_CPU_CACHING_WC 2
#define IS_DGFX(xe) ((xe)->info.is_dgfx)
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define ERR_CAST(p) ((void *)(p))
#define xe_tile_assert(tile, cond) do { (void)(tile); assert(cond); } while (0)
#define xe_tile_err(tile, fmt, ...) do { (void)(tile); } while (0)

enum intel_gtt_view_type {
	INTEL_GTT_VIEW_NORMAL = 0,
	INTEL_GTT_VIEW_ROTATED,
	INTEL_GTT_VIEW_REMAPPED,
};

struct intel_display {
	int unused;
};

struct intel_framebuffer {
	bool pot_stride_remap;
};

struct intel_fb_view {
	struct {
		enum intel_gtt_view_type type;
		struct {
			u32 plane_alignment;
		} remapped;
	} gtt;
};

static bool intel_gtt_view_is_remapped(const typeof(((struct intel_fb_view *)0)->gtt) *gtt)
{
	return gtt->type == INTEL_GTT_VIEW_REMAPPED;
}

static bool intel_fb_needs_pot_stride_remap(const struct intel_framebuffer *fb)
{
	return fb->pot_stride_remap;
}

struct pci_dev {
	unsigned long bar_flags[6];
};

struct drm_device {
	struct pci_dev *dev;
};

struct drm_file {
	int unused;
};

struct drm_mode_create_dumb {
	u32 width;
	u32 height;
	u32 bpp;
	u32 handle;
	u32 pitch;
	u64 size;
};

struct drm_gem_object {
	size_t size;
};

struct ttm_buffer_object {
	struct drm_gem_object base;
};

struct iosys_map {
	bool is_iomem;
	void *vaddr;
};

struct xe_device {
	struct drm_device drm;
	struct {
		bool is_dgfx;
		u32 vram_flags;
	} info;
};

struct xe_tile {
	struct xe_device *xe;
};

struct xe_bo {
	struct ttm_buffer_object ttm;
	struct iosys_map vmap;
};

struct drm_mm {
	u64 start;
	u64 size;
};

struct xe_mem_pool {
	struct xe_bo *bo;
	struct drm_mm base;
	void *cpu_addr;
	bool is_iomem;
};

static struct xe_tile mock_root_tile;
static struct xe_bo mock_bo;
static struct xe_mem_pool mock_pool;
static size_t last_kvzalloc_size;
static u32 last_dumb_flags;
static u64 last_dumb_size;

static struct xe_device *to_xe_device(struct drm_device *dev)
{
	return (struct xe_device *)dev;
}

static struct xe_device *tile_to_xe(struct xe_tile *tile)
{
	return tile->xe;
}

static struct xe_tile *xe_device_get_root_tile(struct xe_device *xe)
{
	mock_root_tile.xe = xe;
	return &mock_root_tile;
}

static struct pci_dev *to_pci_dev(struct pci_dev *d)
{
	return d;
}

static unsigned long pci_resource_flags(struct pci_dev *p, int bar)
{
	return p->bar_flags[bar];
}

static size_t xe_bo_size(struct xe_bo *bo)
{
	return bo->ttm.base.size;
}

static void *drmm_kzalloc(struct drm_device *dev, size_t size, int gfp)
{
	(void)dev;
	(void)gfp;
	assert(size == sizeof(mock_pool));
	memset(&mock_pool, 0, sizeof(mock_pool));
	return &mock_pool;
}

static struct xe_bo *xe_managed_bo_create_pin_map(struct xe_device *xe,
						  struct xe_tile *tile,
						  size_t size, u32 flags)
{
	(void)xe;
	(void)tile;
	(void)flags;
	memset(&mock_bo, 0, sizeof(mock_bo));
	/* Match real xe_bo.c: kernel BO size is rounded up to host PAGE_SIZE. */
	mock_bo.ttm.base.size = ALIGN(size, PAGE_SIZE);
	mock_bo.vmap.is_iomem = true;
	return &mock_bo;
}

static void *kvzalloc(size_t size, int gfp)
{
	(void)gfp;
	last_kvzalloc_size = size;
	return calloc(1, size);
}

static void kvfree(const void *ptr)
{
	free((void *)ptr);
}

static int pool_shadow_init(struct xe_mem_pool *pool)
{
	(void)pool;
	return 0;
}

static void drm_mm_init(struct drm_mm *mm, u64 start, u64 size)
{
	mm->start = start;
	mm->size = size;
}

static void fini_pool_action(struct drm_device *dev, void *arg)
{
	(void)dev;
	(void)arg;
}

static int drmm_add_action_or_reset(struct drm_device *dev,
				    void (*fn)(struct drm_device *, void *),
				    void *arg)
{
	(void)dev;
	(void)fn;
	(void)arg;
	return 0;
}

static int drm_mode_size_dumb(struct drm_device *dev,
			      struct drm_mode_create_dumb *args,
			      u64 pitch_align, u64 size_align)
{
	u64 pitch = ALIGN((u64)args->width * (args->bpp / 8), pitch_align);

	(void)dev;
	args->pitch = (u32)pitch;
	args->size = ALIGN(pitch * args->height, size_align);
	return 0;
}

static struct xe_bo *xe_bo_create_user(struct xe_device *xe, void *vm,
				       size_t size, u16 cpu_caching,
				       u32 flags, void *exec)
{
	(void)xe;
	(void)vm;
	(void)cpu_caching;
	(void)exec;
	last_dumb_flags = flags;
	last_dumb_size = size;
	memset(&mock_bo, 0, sizeof(mock_bo));
	mock_bo.ttm.base.size = size;
	return &mock_bo;
}

static int drm_gem_handle_create(struct drm_file *file,
				 struct drm_gem_object *obj,
				 u32 *handlep)
{
	(void)file;
	(void)obj;
	*handlep = 42;
	return 0;
}

static void drm_gem_object_put(struct drm_gem_object *obj)
{
	(void)obj;
}

#include "extracted.c"

static void test_remapped_plane_alignment(void)
{
	struct intel_display display = {};
	struct intel_framebuffer fb = { .pot_stride_remap = true };
	struct intel_fb_view view;

	intel_fb_view_init(&display, &view, INTEL_GTT_VIEW_REMAPPED, &fb);
	/* DPT/GGTT entries are 4 KiB tiles regardless of 16 KiB host PAGE_SIZE. */
	assert(view.gtt.remapped.plane_alignment == SZ_2M / SZ_4K);
	assert(view.gtt.remapped.plane_alignment == 512U);

	fb.pot_stride_remap = false;
	intel_fb_view_init(&display, &view, INTEL_GTT_VIEW_REMAPPED, &fb);
	assert(view.gtt.remapped.plane_alignment == 0U);
}

static void test_mem_pool_iomem_bounce_size(void)
{
	struct pci_dev pdev = {};
	struct xe_device xe = {
		.drm = { .dev = &pdev },
		.info = { .is_dgfx = true },
	};
	struct xe_tile tile = { .xe = &xe };
	struct xe_mem_pool *pool;

	last_kvzalloc_size = 0;
	pool = xe_mem_pool_init(&tile, SZ_4K, 256, 0);
	assert(!IS_ERR(pool));
	assert(xe_bo_size(pool->bo) == PAGE_SIZE);
	assert(last_kvzalloc_size == xe_bo_size(pool->bo));
	kvfree(pool->cpu_addr);
}

static void test_dumb_create_nonposted(void)
{
	struct pci_dev pdev = {};
	struct xe_device xe = {
		.drm = { .dev = &pdev },
		.info = {
			.is_dgfx = true,
			.vram_flags = XE_VRAM_FLAGS_NEED64K,
		},
	};
	struct drm_file file = {};
	struct drm_mode_create_dumb args = {
		.width = 640,
		.height = 480,
		.bpp = 32,
	};

	/* Posted BAR: VRAM-only dumb buffer preserved. */
	pdev.bar_flags[LMEM_BAR] = 0;
	last_dumb_flags = 0;
	assert(xe_bo_dumb_create(&file, &xe.drm, &args) == 0);
	assert(last_dumb_flags & XE_BO_FLAG_VRAM0);
	assert(!(last_dumb_flags & XE_BO_FLAG_SYSTEM));
	assert((last_dumb_size % SZ_64K) == 0);

	/* Non-posted BAR (Apple Silicon): allow system-memory fallback on fault. */
	pdev.bar_flags[LMEM_BAR] = IORESOURCE_MEM_NONPOSTED;
	last_dumb_flags = 0;
	assert(xe_bo_dumb_create(&file, &xe.drm, &args) == 0);
	assert(last_dumb_flags & XE_BO_FLAG_VRAM0);
	assert(last_dumb_flags & XE_BO_FLAG_SYSTEM);
	assert(last_dumb_flags & XE_BO_FLAG_FORCE_WC);
	assert(last_dumb_flags & XE_BO_FLAG_NEEDS_CPU_ACCESS);
}

static void test_dgx_force_probe_policy(void)
{
	/* With CONFIG_DRM_I915=0 (arm64): DG1/ATS-M/DG2 auto-bind on xe. */
	assert(!dg1_require_force_probe(false));
	assert(!ats_m_require_force_probe(false));
	assert(!dg2_require_force_probe(false));

	/* With CONFIG_DRM_I915=1 (x86): i915 keeps default ownership. */
	assert(dg1_require_force_probe(true));
	assert(ats_m_require_force_probe(true));
	assert(dg2_require_force_probe(true));
}

int main(void)
{
	test_remapped_plane_alignment();
	test_mem_pool_iomem_bounce_size();
	test_dumb_create_nonposted();
	test_dgx_force_probe_policy();
	puts("ok: xe-egpu-16k host tests passed");
	return 0;
}
