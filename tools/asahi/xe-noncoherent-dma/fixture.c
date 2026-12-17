// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host unit tests for xe_tt_map_sg() DMA CPU-cache sync on non-coherent hosts.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;

#define PAGE_SHIFT 14
#define GFP_KERNEL 0
#define DMA_BIDIRECTIONAL 0
#define DMA_ATTR_SKIP_CPU_SYNC (1UL << 5)
#define TTM_TT_FLAG_EXTERNAL (1U << 2)
#define TTM_TT_FLAG_EXTERNAL_MAPPABLE (1U << 3)
#define XE_WARN_ON(cond) ((void)(cond))

#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))

struct device {
	bool dma_coherent;
};

struct drm_device {
	struct device *dev;
};

struct xe_device {
	struct drm_device drm;
};

struct sg_table {
	int dummy;
};

struct page {
	int dummy;
};

struct ttm_tt {
	struct page **pages;
	unsigned long num_pages;
	unsigned int page_flags;
};

struct xe_ttm_tt {
	struct ttm_tt ttm;
	struct sg_table sgt;
	struct sg_table *sg;
};

static unsigned long g_last_dma_attrs = ~0UL;
static int g_dma_map_calls;
static int g_sg_free_calls;
static int g_dma_map_ret;

static inline bool dev_is_dma_coherent(struct device *dev)
{
	return dev->dma_coherent;
}

static unsigned int xe_sg_segment_size(struct device *dev)
{
	(void)dev;
	return 1U << 20;
}

static int sg_alloc_table_from_pages_segment(struct sg_table *sgt,
					     struct page **pages,
					     unsigned int n_pages,
					     unsigned int offset,
					     unsigned long size,
					     unsigned int max_segment,
					     unsigned int gfp)
{
	(void)sgt;
	(void)pages;
	(void)n_pages;
	(void)offset;
	(void)size;
	(void)max_segment;
	(void)gfp;
	return 0;
}

static void sg_free_table(struct sg_table *sgt)
{
	(void)sgt;
	g_sg_free_calls++;
}

static int dma_map_sgtable(struct device *dev, struct sg_table *sgt,
			   int dir, unsigned long attrs)
{
	(void)dev;
	(void)sgt;
	(void)dir;
	g_dma_map_calls++;
	g_last_dma_attrs = attrs;
	return g_dma_map_ret;
}

#include "extracted.h"

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); \
		return 1; \
	} \
} while (0)

int main(void)
{
	struct device dev = { .dma_coherent = false };
	struct xe_device xe = { .drm = { .dev = &dev } };
	struct xe_ttm_tt xe_tt = { .ttm = { .num_pages = 4 } };

	/* Non-coherent host: MUST NOT skip CPU cache sync on map */
	g_dma_map_calls = 0;
	g_last_dma_attrs = ~0UL;
	g_dma_map_ret = 0;
	CHECK(xe_tt_map_sg(&xe, &xe_tt.ttm) == 0);
	CHECK(g_dma_map_calls == 1);
	CHECK((g_last_dma_attrs & DMA_ATTR_SKIP_CPU_SYNC) == 0);
	CHECK(xe_tt.sg == &xe_tt.sgt);

	/* Coherent host: preserves DMA_ATTR_SKIP_CPU_SYNC */
	dev.dma_coherent = true;
	xe_tt.sg = NULL;
	g_dma_map_calls = 0;
	g_last_dma_attrs = ~0UL;
	CHECK(xe_tt_map_sg(&xe, &xe_tt.ttm) == 0);
	CHECK(g_dma_map_calls == 1);
	CHECK((g_last_dma_attrs & DMA_ATTR_SKIP_CPU_SYNC) != 0);

	/* Error path frees sgt and clears xe_tt->sg */
	dev.dma_coherent = false;
	xe_tt.sg = NULL;
	g_sg_free_calls = 0;
	g_dma_map_ret = -12;
	CHECK(xe_tt_map_sg(&xe, &xe_tt.ttm) == -12);
	CHECK(g_sg_free_calls == 1);
	CHECK(xe_tt.sg == NULL);

	printf("xe-noncoherent-dma: 3/3 PASS\n");
	return 0;
}
