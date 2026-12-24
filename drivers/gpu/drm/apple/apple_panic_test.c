// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* The panic screen: what is drawn where, what is refused, and what is kept. */

#include <kunit/test.h>

#include <linux/gfp.h>
#include <linux/iommu.h>
#include <linux/mm.h>

#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_panic.h>
#include <drm/drm_plane.h>

#include "apple_panic.h"
#include "plane.h"

#define TEST_DVA	0x40000000UL
#define TEST_PAGES	64

struct panic_test {
	struct drm_device *drm;
	struct iommu_domain domain;
	/* Page i of the buffer; the pages are not in order in memory. */
	struct page *pages[TEST_PAGES];
	unsigned int lookups;
	unsigned int hole;	/* a page without a mapping, or TEST_PAGES */

	struct drm_gem_dma_object obj;
	struct drm_framebuffer fb;
	struct apple_plane plane;
	struct apple_plane_state state;
	struct drm_scanout_buffer sb;
};

static phys_addr_t panic_test_iova_to_phys(struct iommu_domain *domain, dma_addr_t iova)
{
	struct panic_test *t = container_of(domain, struct panic_test, domain);
	unsigned long page = (iova - TEST_DVA) >> PAGE_SHIFT;

	t->lookups++;
	if (iova < TEST_DVA || page >= TEST_PAGES || page == t->hole)
		return 0;
	return page_to_phys(t->pages[page]) + offset_in_page(iova);
}

static const struct iommu_domain_ops panic_test_domain_ops = {
	.iova_to_phys = panic_test_iova_to_phys,
};

static void panic_test_free_page(void *page)
{
	__free_page(page);
}

/* The mapping's view of the buffer, not the code's. */
static u32 panic_test_read(struct panic_test *t, u32 offset)
{
	return *(u32 *)(page_address(t->pages[offset >> PAGE_SHIFT]) + offset_in_page(offset));
}

static void panic_test_fb(struct panic_test *t, u32 format, u64 modifier, u32 width,
			  u32 height, u32 pitch)
{
	t->fb.format = drm_format_info(format);
	t->fb.modifier = modifier;
	t->fb.width = width;
	t->fb.height = height;
	t->fb.pitches[0] = pitch;
	t->fb.offsets[0] = 0;
	t->state.base.fb = &t->fb;
	t->state.base.visible = true;
	t->state.base.src = DRM_RECT_INIT(0, 0, width << 16, height << 16);
	memset(&t->sb, 0, sizeof(t->sb));
}

static int panic_test_target(struct panic_test *t)
{
	return apple_panic_target_init(&t->plane.panic, &t->state.base, &t->domain, &t->sb);
}

static int panic_test_init(struct kunit *test)
{
	struct panic_test *t;
	struct device *dev;
	int i;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	t->drm = __drm_kunit_helper_alloc_drm_device(test, dev, sizeof(*t->drm), 0,
						     DRIVER_MODESET);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->drm);

	for (i = 0; i < TEST_PAGES; i++) {
		/* Fill from both ends, so that neighbours are not contiguous. */
		int slot = i & 1 ? TEST_PAGES - 1 - i / 2 : i / 2;
		struct page *page = alloc_page(GFP_KERNEL | __GFP_ZERO);

		KUNIT_ASSERT_NOT_NULL(test, page);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, panic_test_free_page,
								page), 0);
		t->pages[slot] = page;
	}
	t->hole = TEST_PAGES;
	t->domain.type = IOMMU_DOMAIN_UNMANAGED;
	t->domain.ops = &panic_test_domain_ops;
	t->obj.base.size = TEST_PAGES * PAGE_SIZE;
	t->obj.base.dev = t->drm;
	t->obj.dma_addr = TEST_DVA;
	t->fb.dev = t->drm;
	t->fb.obj[0] = &t->obj.base;
	t->plane.base.dev = t->drm;
	t->plane.base.type = DRM_PLANE_TYPE_PRIMARY;
	t->state.base.plane = &t->plane.base;
	test->priv = t;
	return 0;
}

/*
 * The reference is Mesa's Interchange decoder (src/aurora/libagx/ax03.cl),
 * which goes the other way, from memory to pixels: sub-block k of a tile is
 * at column k % per_row, row k / per_row of 8x4 blocks, and pixel (x, r) of
 * a sub-block is its element ax_elem(x, r).
 */
static u32 mesa_ax_elem(u32 x, u32 r)
{
	return (x & 1u) | ((r & 1u) << 1) | ((x & 2u) << 1) | ((r & 2u) << 2) |
	       ((x & 4u) << 2);
}

static void panic_ix_offset_test(struct kunit *test)
{
	const u32 cols = 5, rows = 3, per_row = 16 / 8;
	u32 tile, k, x, r, bad = 0;

	for (tile = 0; tile < cols * rows; tile++)
		for (k = 0; k < 8; k++)
			for (r = 0; r < 4; r++)
				for (x = 0; x < 8; x++) {
					u32 px = tile % cols * 16 + k % per_row * 8 + x;
					u32 py = tile / cols * 16 + k / per_row * 4 + r;
					u32 at = tile * 1024 + k * 128 +
						 mesa_ax_elem(x, r) * 4;

					bad += apple_panic_ix_offset(px, py, cols) != at;
				}
	KUNIT_EXPECT_EQ(test, bad, 0);

	/* A few by hand. */
	KUNIT_EXPECT_EQ(test, apple_panic_ix_offset(0, 0, cols), 0);
	KUNIT_EXPECT_EQ(test, apple_panic_ix_offset(1, 0, cols), 4);
	KUNIT_EXPECT_EQ(test, apple_panic_ix_offset(0, 1, cols), 8);
	KUNIT_EXPECT_EQ(test, apple_panic_ix_offset(8, 0, cols), 128);
	KUNIT_EXPECT_EQ(test, apple_panic_ix_offset(0, 4, cols), 256);
	KUNIT_EXPECT_EQ(test, apple_panic_ix_offset(16, 0, cols), 1024);
	KUNIT_EXPECT_EQ(test, apple_panic_ix_offset(0, 16, cols), cols * 1024);
	KUNIT_EXPECT_EQ(test, apple_panic_ix_offset(79, 47, cols), cols * rows * 1024 - 4);
}

/* The bytes of an Interchange surface, all pixels drawn: nothing left, nothing past it. */
static void panic_ix_draw_test(struct kunit *test)
{
	struct panic_test *t = test->priv;
	/* 100x50: partial tiles both ways; 7x4 tiles, metadata for 8x4. */
	const u32 w = 100, h = 50, data = 7 * 4 * 1024, meta = 8 * 4 * 8;
	u32 x, y, i, bad = 0;

	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_APPLE_INTERCHANGE, w, h, w * 4);
	KUNIT_ASSERT_EQ(test, panic_test_target(t), 0);
	KUNIT_EXPECT_EQ(test, t->sb.width, w);
	KUNIT_EXPECT_EQ(test, t->sb.height, h);

	/* Nothing is touched before the first pixel. */
	for (i = 0; i < data + meta; i += 4)
		bad += panic_test_read(t, i) != 0;
	KUNIT_EXPECT_EQ(test, bad, 0);

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			t->sb.set_pixel(&t->sb, x, y, y << 8 | x);
	apple_panic_target_flush(&t->plane.panic);

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			bad += panic_test_read(t, apple_panic_ix_offset(x, y, 7)) !=
			       (0xff000000 | y << 8 | x);
	KUNIT_EXPECT_EQ(test, bad, 0);
	for (i = data; i < data + meta; i += 4)
		bad += panic_test_read(t, i) != 0x7f7f7f7f;
	KUNIT_EXPECT_EQ(test, bad, 0);
	KUNIT_EXPECT_EQ(test, panic_test_read(t, data + meta), 0);
}

/* A linear buffer over pages that are not contiguous, shown in part. */
static void panic_linear_draw_test(struct kunit *test)
{
	struct panic_test *t = test->priv;
	const u32 w = 300, h = 200, pitch = 1280;
	u32 x, y, bad = 0;

	panic_test_fb(t, DRM_FORMAT_ARGB2101010, DRM_FORMAT_MOD_LINEAR, w, h, pitch);
	t->state.base.src = DRM_RECT_INIT(100 << 16, 50 << 16, 200 << 16, 120 << 16);
	KUNIT_ASSERT_EQ(test, panic_test_target(t), 0);
	KUNIT_EXPECT_EQ(test, t->sb.width, 200);
	KUNIT_EXPECT_EQ(test, t->sb.height, 120);

	t->lookups = 0;
	for (y = 0; y < t->sb.height; y++)
		for (x = 0; x < t->sb.width; x++)
			t->sb.set_pixel(&t->sb, x, y, 0x12345678);
	/* Outside the picture: ignored. */
	t->sb.set_pixel(&t->sb, 200, 0, 1);
	t->sb.set_pixel(&t->sb, 0, 120, 1);
	apple_panic_target_flush(&t->plane.panic);

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			bool in = x >= 100 && y >= 50 && y < 170;

			bad += panic_test_read(t, y * pitch + x * 4) != (in ? 0x12345678 : 0);
		}
	KUNIT_EXPECT_EQ(test, bad, 0);
	/* The page is remembered, not looked up for each pixel. */
	KUNIT_EXPECT_LE(test, t->lookups, 2 * h);
}

/* A page that is not mapped is left out. */
static void panic_hole_test(struct kunit *test)
{
	struct panic_test *t = test->priv;
	const u32 pitch = 256, h = 3 * PAGE_SIZE / pitch;

	panic_test_fb(t, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR, 64, h, pitch);
	t->hole = 1;
	KUNIT_ASSERT_EQ(test, panic_test_target(t), 0);
	t->sb.set_pixel(&t->sb, 0, 0, 1);
	t->sb.set_pixel(&t->sb, 0, h / 2, 2);
	t->sb.set_pixel(&t->sb, 0, h - 1, 3);
	apple_panic_target_flush(&t->plane.panic);
	KUNIT_EXPECT_EQ(test, panic_test_read(t, 0), 1);
	KUNIT_EXPECT_EQ(test, panic_test_read(t, h / 2 * pitch), 0);
	KUNIT_EXPECT_EQ(test, panic_test_read(t, (h - 1) * pitch), 3);

	t->hole = 0;
	KUNIT_EXPECT_NE(test, panic_test_target(t), 0);
}

/* The kernel's own buffers have a mapping; the idle cache gets the same pixels. */
static void panic_vaddr_idle_test(struct kunit *test)
{
	struct panic_test *t = test->priv;
	const u32 w = 60, h = 8, pitch = 256;
	u32 *mem, *idle, i;

	mem = kunit_kzalloc(test, pitch * h, GFP_KERNEL);
	idle = kunit_kzalloc(test, pitch * h, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mem);
	KUNIT_ASSERT_NOT_NULL(test, idle);
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, w, h, pitch);
	t->obj.vaddr = mem;
	t->lookups = 0;
	KUNIT_ASSERT_EQ(test, panic_test_target(t), 0);
	t->plane.panic.idle = idle;
	t->plane.panic.idle_pitch = pitch;
	t->plane.panic.idle_size = pitch * h;
	for (i = 0; i < h; i++)
		t->sb.set_pixel(&t->sb, i, i, i + 1);
	apple_panic_target_flush(&t->plane.panic);
	for (i = 0; i < h; i++) {
		KUNIT_EXPECT_EQ(test, mem[i * pitch / 4 + i], 0xff000000 | (i + 1));
		KUNIT_EXPECT_EQ(test, idle[i * pitch / 4 + i], 0xff000000 | (i + 1));
	}
	KUNIT_EXPECT_EQ(test, t->lookups, 0);
}

static void panic_refuse_test(struct kunit *test)
{
	struct panic_test *t = test->priv;

	/* Nothing on screen. */
	KUNIT_EXPECT_NE(test, apple_panic_target_init(&t->plane.panic, NULL, &t->domain,
						      &t->sb), 0);
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, 64, 64, 256);
	KUNIT_EXPECT_EQ(test, panic_test_target(t), 0);
	t->state.base.visible = false;
	KUNIT_EXPECT_NE(test, panic_test_target(t), 0);
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, 64, 64, 256);
	t->state.base.fb = NULL;
	KUNIT_EXPECT_NE(test, panic_test_target(t), 0);

	/* Formats it cannot draw. */
	panic_test_fb(t, DRM_FORMAT_ABGR16161616F, DRM_FORMAT_MOD_LINEAR, 64, 64, 512);
	KUNIT_EXPECT_EQ(test, panic_test_target(t), -EOPNOTSUPP);
	panic_test_fb(t, DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR, 64, 64, 64);
	KUNIT_EXPECT_EQ(test, panic_test_target(t), -EOPNOTSUPP);

	/* The GPU's own layouts, which DCP does not scan out either. */
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_APPLE_GPU_TILED, 64, 64, 256);
	KUNIT_EXPECT_NE(test, panic_test_target(t), 0);
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_APPLE_GPU_TILED_COMPRESSED,
		      64, 64, 256);
	KUNIT_EXPECT_NE(test, panic_test_target(t), 0);

	/* A framebuffer past the end of its object, and a source outside of it. */
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, 64,
		      TEST_PAGES * PAGE_SIZE / 256 + 1, 256);
	KUNIT_EXPECT_NE(test, panic_test_target(t), 0);
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, 64, 64, 256);
	t->state.base.src = DRM_RECT_INIT(1 << 16, 0, 64 << 16, 64 << 16);
	KUNIT_EXPECT_NE(test, panic_test_target(t), 0);

	/* No mapping and no IOMMU to find the pages through. */
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, 64, 64, 256);
	KUNIT_EXPECT_EQ(test, apple_panic_target_init(&t->plane.panic, &t->state.base, NULL,
						      &t->sb), -ENODEV);
}

/* The state DCP was given is followed until it is freed, and not after. */
static void panic_state_lifetime_test(struct kunit *test)
{
	struct panic_test *t = test->priv;
	struct apple_plane_state *next;

	next = kunit_kzalloc(test, sizeof(*next), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, next);
	panic_test_fb(t, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, 64, 64, 256);

	/* Before the first commit. */
	KUNIT_EXPECT_NE(test, apple_panic_get_scanout_buffer(&t->plane.base, &t->sb), 0);

	apple_panic_set_state(&t->plane, &t->state.base);
	KUNIT_EXPECT_PTR_EQ(test, t->plane.panic_state, &t->state.base);

	/* A checked state that never reached DCP goes: the shown one stays. */
	apple_panic_forget_state(&t->plane, &next->base);
	KUNIT_EXPECT_PTR_EQ(test, t->plane.panic_state, &t->state.base);

	/* The next commit is on screen, and then the old state is freed. */
	apple_panic_set_state(&t->plane, &next->base);
	apple_panic_forget_state(&t->plane, &t->state.base);
	KUNIT_EXPECT_PTR_EQ(test, t->plane.panic_state, &next->base);

	/* Freed without a successor, as on unbind or with the CRTC off. */
	apple_panic_forget_state(&t->plane, &next->base);
	KUNIT_EXPECT_NULL(test, t->plane.panic_state);
	KUNIT_EXPECT_NE(test, apple_panic_get_scanout_buffer(&t->plane.base, &t->sb), 0);
}

static struct kunit_case apple_panic_cases[] = {
	KUNIT_CASE(panic_ix_offset_test),
	KUNIT_CASE(panic_ix_draw_test),
	KUNIT_CASE(panic_linear_draw_test),
	KUNIT_CASE(panic_hole_test),
	KUNIT_CASE(panic_vaddr_idle_test),
	KUNIT_CASE(panic_refuse_test),
	KUNIT_CASE(panic_state_lifetime_test),
	{}
};

static struct kunit_suite apple_panic_suite = {
	.name = "apple-drm-panic",
	.init = panic_test_init,
	.test_cases = apple_panic_cases,
};

kunit_test_suite(apple_panic_suite);
