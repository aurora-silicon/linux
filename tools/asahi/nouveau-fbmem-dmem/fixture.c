// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t resource_size_t;
typedef uint64_t dma_addr_t;

#define __iomem
#define PAGE_SHIFT 14U
#define PAGE_SIZE (1ULL << PAGE_SHIFT)
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define GFP_KERNEL 0
#define NVKM_BAR1_FB 1
#define NVIF_VMM_PFNMAP_V0_ADDR 0xfffffffffffff000ULL
#define NVIF_VMM_PFNMAP_V0_ADDR_SHIFT 12U
#define NVIF_VMM_PFNMAP_V0_VRAM 0x0000000000000010ULL
#define NVIF_VMM_PFNMAP_V0_W 0x0000000000000002ULL
#define NVIF_VMM_PFNMAP_V0_V 0x0000000000000001ULL
#define NVIF_VMM_PFNMAP_V0_NONE 0x0000000000000000ULL
#define MIGRATE_PFN_MIGRATE (1UL << 1)
#define MIGRATE_PFN_WRITE (1UL << 2)
#define MIGRATE_PFN_COMPOUND (1UL << 3)
#define DMA_BIDIRECTIONAL 0
#define DMA_MAPPING_ERROR (~(dma_addr_t)0)
#define NOUVEAU_APER_VRAM 1
#define NOUVEAU_APER_HOST 0

struct io_mapping {
	resource_size_t base;
	size_t size;
	u8 buf[65536];
};

struct nvkm_device;

struct nvkm_device_func {
	resource_size_t (*resource_addr)(struct nvkm_device *, unsigned int);
	resource_size_t (*resource_size)(struct nvkm_device *, unsigned int);
};

struct nvkm_device {
	const struct nvkm_device_func *func;
	bool bar1_nonposted;
};

static u8 mock_np_buf[65536];
static struct io_mapping mock_wc_mapping;
static int ioremap_np_calls;
static int iounmap_calls;
static int io_mapping_wc_calls;
static int io_mapping_free_calls;

static bool nvkm_device_bar_nonposted(struct nvkm_device *dev, int bar)
{
	(void)bar;
	return dev->bar1_nonposted;
}

static void *kzalloc(size_t sz, int gfp)
{
	(void)gfp;
	return calloc(1, sz);
}

#define kzalloc_obj(x) kzalloc(sizeof(x), GFP_KERNEL)

static void kfree(const void *p)
{
	free((void *)p);
}

static void __iomem *ioremap_np(resource_size_t base, size_t size)
{
	(void)base;
	(void)size;
	ioremap_np_calls++;
	return mock_np_buf;
}

static void iounmap(void __iomem *addr)
{
	assert(addr == mock_np_buf);
	iounmap_calls++;
}

static struct io_mapping *io_mapping_create_wc(resource_size_t base, size_t size)
{
	io_mapping_wc_calls++;
	mock_wc_mapping.base = base;
	mock_wc_mapping.size = size;
	return &mock_wc_mapping;
}

static void io_mapping_free(struct io_mapping *m)
{
	assert(m == &mock_wc_mapping);
	io_mapping_free_calls++;
}

static void __iomem *io_mapping_map_atomic_wc(struct io_mapping *m, unsigned long off)
{
	return m->buf + off;
}

static void io_mapping_unmap_atomic(void __iomem *p)
{
	(void)p;
}

static u32 ioread32(const void __iomem *p)
{
	u32 v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static void iowrite32(u32 v, void __iomem *p)
{
	memcpy(p, &v, sizeof(v));
}

static void wmb(void)
{
}

struct device {
	int unused;
};

struct drm_device {
	struct device *dev;
};

struct nouveau_svmm {
	int unused;
};

struct page {
	unsigned long pfn;
	unsigned int order;
	void *zone_device_data;
	unsigned long vram_paddr;
};

struct folio {
	struct page *page;
};

struct nouveau_dmem_dma_info {
	dma_addr_t dma_addr;
	unsigned long size;
};

struct nouveau_drm;

struct nouveau_dmem {
	struct {
		int (*copy_func)(struct nouveau_drm *, unsigned long, int, u64, int, u64);
		int (*clear_func)(struct nouveau_drm *, unsigned long, int, u64);
	} migrate;
};

struct nouveau_drm {
	struct drm_device *dev;
	struct nouveau_dmem *dmem;
};

static struct page mock_dpage;

static struct page *migrate_pfn_to_page(unsigned long mpfn)
{
	(void)mpfn;
	return NULL;
}

static struct page *nouveau_dmem_page_alloc_locked(struct nouveau_drm *drm, bool is_large)
{
	(void)drm;
	(void)is_large;
	return &mock_dpage;
}

static unsigned long nouveau_dmem_page_addr(struct page *page)
{
	return page->vram_paddr;
}

static unsigned long page_size(struct page *page)
{
	return PAGE_SIZE << page->order;
}

static struct folio mock_folio;
static struct folio *page_folio(struct page *page)
{
	mock_folio.page = page;
	return &mock_folio;
}

static unsigned long folio_nr_pages(struct folio *f)
{
	return 1UL << f->page->order;
}

static unsigned int folio_order(struct folio *f)
{
	return f->page->order;
}

static dma_addr_t dma_map_page(struct device *dev, struct page *p,
			       size_t off, size_t sz, int dir)
{
	(void)dev;
	(void)p;
	(void)off;
	(void)sz;
	(void)dir;
	return 0x100000ULL;
}

static bool dma_mapping_error(struct device *dev, dma_addr_t addr)
{
	(void)dev;
	return addr == DMA_MAPPING_ERROR;
}

static void dma_unmap_page(struct device *dev, dma_addr_t addr, size_t sz, int dir)
{
	(void)dev;
	(void)addr;
	(void)sz;
	(void)dir;
}

static void nouveau_dmem_page_free_locked(struct nouveau_drm *drm, struct page *page)
{
	(void)drm;
	(void)page;
}

static unsigned long page_to_pfn(struct page *page)
{
	return page->pfn;
}

static unsigned long migrate_pfn(unsigned long pfn)
{
	return pfn << 6;
}

static int mock_clear_func(struct nouveau_drm *drm, unsigned long len, int aper, u64 addr)
{
	(void)drm;
	(void)len;
	(void)aper;
	(void)addr;
	return 0;
}

static resource_size_t mock_res_addr(struct nvkm_device *d, unsigned int bar)
{
	(void)d;
	(void)bar;
	return 0x1000000000ULL;
}

static resource_size_t mock_res_size(struct nvkm_device *d, unsigned int bar)
{
	(void)d;
	(void)bar;
	return sizeof(mock_np_buf);
}

static const struct nvkm_device_func mock_dev_func = {
	.resource_addr = mock_res_addr,
	.resource_size = mock_res_size,
};

#include "extracted.c"

static void test_fbmem_nonposted(void)
{
	struct nvkm_device dev = { .func = &mock_dev_func, .bar1_nonposted = true };
	struct nvkm_fbmem *fb;

	ioremap_np_calls = 0;
	iounmap_calls = 0;
	io_mapping_wc_calls = 0;
	io_mapping_free_calls = 0;
	memset(mock_np_buf, 0, sizeof(mock_np_buf));

	fb = fbmem_init(&dev);
	assert(fb != NULL);
	assert(ioremap_np_calls == 1);
	assert(io_mapping_wc_calls == 0);
	assert(fbmem_readback(fb, 0x1c, 0xdeadbeefU));
	assert(fbmem_peek(fb, 0x1c) == 0xdeadbeefU);
	fbmem_fini(fb);
	assert(iounmap_calls == 1);
	assert(io_mapping_free_calls == 0);

	/* Posted BAR1 keeps io_mapping_create_wc. */
	dev.bar1_nonposted = false;
	memset(mock_wc_mapping.buf, 0, sizeof(mock_wc_mapping.buf));
	fb = fbmem_init(&dev);
	assert(fb != NULL);
	assert(ioremap_np_calls == 1);
	assert(io_mapping_wc_calls == 1);
	assert(fbmem_readback(fb, 0x1c, 0xcafebabeU));
	fbmem_fini(fb);
	assert(io_mapping_free_calls == 1);
}

static void test_dmem_vram_pfn_16k(void)
{
	struct device dev = {};
	struct drm_device drm_dev = { .dev = &dev };
	struct nouveau_dmem dmem = { .migrate = { .clear_func = mock_clear_func } };
	struct nouveau_drm drm = { .dev = &drm_dev, .dmem = &dmem };
	struct nouveau_svmm svmm = {};
	struct nouveau_dmem_dma_info dma_info = {};
	u64 pfn = 0;
	unsigned long mpfn;

	memset(&mock_dpage, 0, sizeof(mock_dpage));
	mock_dpage.pfn = 0x55;
	mock_dpage.order = 0;
	mock_dpage.vram_paddr = 0x12340000ULL;

	mpfn = nouveau_dmem_migrate_copy_one(&drm, &svmm,
					     MIGRATE_PFN_MIGRATE | MIGRATE_PFN_WRITE,
					     &dma_info, &pfn);
	assert(mpfn != 0);
	assert((pfn & NVIF_VMM_PFNMAP_V0_V) != 0);
	assert((pfn & NVIF_VMM_PFNMAP_V0_VRAM) != 0);
	assert((pfn & NVIF_VMM_PFNMAP_V0_W) != 0);
	/* VRAM byte address must remain 0x12340000 on 16 KiB PAGE_SHIFT=14 kernels. */
	assert((pfn & NVIF_VMM_PFNMAP_V0_ADDR) == 0x12340000ULL);
}

int main(void)
{
	test_fbmem_nonposted();
	test_dmem_vram_pfn_16k();
	puts("ok: nouveau-fbmem-dmem host tests passed");
	return 0;
}
