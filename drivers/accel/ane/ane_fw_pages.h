/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef __ANE_FW_PAGES_H__
#define __ANE_FW_PAGES_H__

#include <drm/drm_mm.h>
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/gfp_types.h>
#include <linux/log2.h>
#include <linux/minmax.h>
#include <linux/mm_types.h>
#include <linux/sizes.h>
#include <linux/types.h>
#include <asm/page.h>

/*
 * Minimum page allocation order for an IOMMU domain's smallest granule, or
 * -EINVAL if @pgsize_bitmap has no page size set.
 */
static inline int ane_fw_pages_granule_order(unsigned long pgsize_bitmap)
{
	if (!pgsize_bitmap)
		return -EINVAL;
	return get_order(1UL << __ffs(pgsize_bitmap));
}

/*
 * The order of the next block of a discontiguous buffer with @remaining
 * pages to go, at most @order (the last order that worked) and at least
 * @min_order: the largest power of two the rest still fills. @remaining is
 * a nonzero multiple of 1 << @min_order.
 */
static inline unsigned int ane_fw_pages_order(unsigned long remaining, unsigned int order,
					      unsigned int min_order)
{
	return max(min_t(unsigned int, order, ilog2(remaining)), min_order);
}

struct page **ane_fw_pages_alloc(size_t size, unsigned int min_order,
				 unsigned int max_order, gfp_t gfp);
void ane_fw_pages_free(struct page **pages, size_t size);

/* Half of the 4 GiB window of both backends. */
#define ANE_FW_WINDOW_HOLD (2ULL * SZ_1G)

/*
 * A window of device addresses. A range given back stays out of use until
 * ANE_FW_WINDOW_HOLD bytes were given back after it: the firmware can still
 * have what it read there before, and DART invalidation does not reach that.
 * Everything else takes the lowest free range, so that programs which stay
 * loaded are close together and leave room for a large one. The caller
 * serializes all calls.
 */
struct ane_fw_window {
	struct drm_mm mm;
	/* struct ane_fw_window_held, oldest first, and the sum of their sizes. */
	struct list_head held;
	u64 held_bytes;
};

void ane_fw_window_init(struct ane_fw_window *w, u64 start, u64 size);
void ane_fw_window_fini(struct ane_fw_window *w);
int ane_fw_window_insert(struct ane_fw_window *w, struct drm_mm_node *node, size_t size);
void ane_fw_window_give_back(struct ane_fw_window *w, struct drm_mm_node *node);

#endif
