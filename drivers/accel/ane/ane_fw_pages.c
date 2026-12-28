// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Discontiguous backing for ANE buffers. The engine sees memory only through
 * its DARTs, so a buffer needs to be contiguous in the engine's address
 * space only: it is built from blocks of at least 1 << min_order pages (the
 * DART granule), each physically contiguous and naturally aligned, and the
 * caller maps them at consecutive DVAs. A large program then loads without a
 * contiguous allocation the size of the program (CMA, or the buddy
 * allocator's largest order).
 */
#include <linux/err.h>
#include <linux/gfp.h>
#include <linux/list.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include "ane_fw_pages.h"
#include "ane_mem.h"

/**
 * ane_fw_pages_alloc - zeroed pages for a buffer the engine sees through its DARTs
 * @size: bytes, a nonzero multiple of PAGE_SIZE << @min_order
 * @min_order: order of the smallest block: the DART granule
 * @max_order: order of the largest block to try
 * @gfp: allocation flags of the smallest blocks (__GFP_ACCOUNT also charges
 *       the page array)
 *
 * Blocks start at the largest order the remaining size fills, as dma-iommu
 * builds its buffers, and fall back to smaller ones; an order that failed is
 * not tried again for this buffer. Only the smallest blocks reclaim as @gfp
 * permits: the larger ones are opportunistic (__GFP_NORETRY). No failure
 * warns: userspace chooses the size.
 *
 * Every block is split into order-0 pages, so each page has its own
 * reference, as vm_insert_pages() and vmap() want; pages[i * (1 << min_order)]
 * starts a physically contiguous block of at least 1 << min_order pages,
 * naturally aligned.
 *
 * Return: the page array (kvfree()d by ane_fw_pages_free()), or an ERR_PTR.
 */
struct page **ane_fw_pages_alloc(size_t size, unsigned int min_order,
				 unsigned int max_order, gfp_t gfp)
{
	unsigned long count = size >> PAGE_SHIFT, done = 0;
	unsigned long next_check = SZ_4M >> PAGE_SHIFT;
	unsigned int order;
	struct page **pages;
	int ret = -ENOMEM;

	if (!size || min_order > MAX_PAGE_ORDER ||
	    !IS_ALIGNED(size, PAGE_SIZE << min_order) || (gfp & __GFP_COMP))
		return ERR_PTR(-EINVAL);
	if ((gfp & __GFP_ACCOUNT) && !ane_mem_has_headroom(size))
		return ERR_PTR(-ENOMEM);
	gfp |= __GFP_ZERO | __GFP_NOWARN;
	pages = kvcalloc(count, sizeof(*pages),
			 GFP_KERNEL | (gfp & __GFP_ACCOUNT) | __GFP_NOWARN);
	if (!pages)
		return ERR_PTR(-ENOMEM);
	order = clamp(max_order, min_order, (unsigned int)MAX_PAGE_ORDER);
	while (done < count) {
		struct page *page;

		if (gfp & __GFP_ACCOUNT) {
			if (fatal_signal_pending(current)) {
				ret = -EINTR;
				goto fail;
			}
			if (done >= next_check) {
				if (!ane_mem_has_headroom((u64)(count - done) << PAGE_SHIFT))
					goto fail;
				next_check = done + (SZ_4M >> PAGE_SHIFT);
			}
		}
		order = ane_fw_pages_order(count - done, order, min_order);
		page = alloc_pages(order > min_order ?
				   (gfp & ~__GFP_RETRY_MAYFAIL) | __GFP_NORETRY : gfp,
				   order);
		if (!page) {
			if (order == min_order)
				goto fail;
			order--;
			continue;
		}
		if (order)
			split_page(page, order);
		for (unsigned long i = 0; i < 1UL << order; i++)
			pages[done + i] = page + i;
		done += 1UL << order;
	}
	return pages;

fail:
	ane_fw_pages_free(pages, done << PAGE_SHIFT);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(ane_fw_pages_alloc);

/* Free the first @size bytes of pages and the array; NULL is a no-op. */
void ane_fw_pages_free(struct page **pages, size_t size)
{
	if (!pages)
		return;
	for (unsigned long i = 0; i < size >> PAGE_SHIFT; i++)
		__free_page(pages[i]);
	kvfree(pages);
}
EXPORT_SYMBOL_GPL(ane_fw_pages_free);

struct ane_fw_window_held {
	struct list_head entry;
	struct drm_mm_node node;
};

void ane_fw_window_init(struct ane_fw_window *w, u64 start, u64 size)
{
	drm_mm_init(&w->mm, start, size);
	INIT_LIST_HEAD(&w->held);
	w->held_bytes = 0;
}
EXPORT_SYMBOL_GPL(ane_fw_window_init);

static bool ane_fw_window_release_oldest(struct ane_fw_window *w)
{
	struct ane_fw_window_held *held;

	held = list_first_entry_or_null(&w->held, struct ane_fw_window_held, entry);
	if (!held)
		return false;
	list_del(&held->entry);
	w->held_bytes -= held->node.size;
	drm_mm_remove_node(&held->node);
	kfree(held);
	return true;
}

void ane_fw_window_fini(struct ane_fw_window *w)
{
	while (ane_fw_window_release_oldest(w))
		;
	drm_mm_takedown(&w->mm);
}
EXPORT_SYMBOL_GPL(ane_fw_window_fini);

/* The lowest free range. Held ranges are used only when nothing else fits. */
int ane_fw_window_insert(struct ane_fw_window *w, struct drm_mm_node *node, size_t size)
{
	int ret;

	do {
		ret = drm_mm_insert_node_generic(&w->mm, node, size, SZ_16K, 0,
						 DRM_MM_INSERT_LOW);
	} while (ret == -ENOSPC && ane_fw_window_release_oldest(w));
	return ret;
}
EXPORT_SYMBOL_GPL(ane_fw_window_insert);

/* Give back a range whose memory is unmapped, and hold it back for a while. */
void ane_fw_window_give_back(struct ane_fw_window *w, struct drm_mm_node *node)
{
	struct ane_fw_window_held *held = kzalloc_obj(*held), *oldest;

	if (held) {
		held->node.start = node->start;
		held->node.size = node->size;
	}
	drm_mm_remove_node(node);
	/* Without a record of it, the range is free at once. */
	if (!held || drm_mm_reserve_node(&w->mm, &held->node)) {
		kfree(held);
		return;
	}
	list_add_tail(&held->entry, &w->held);
	w->held_bytes += held->node.size;
	oldest = list_first_entry(&w->held, struct ane_fw_window_held, entry);
	while (w->held_bytes - oldest->node.size >= ANE_FW_WINDOW_HOLD) {
		ane_fw_window_release_oldest(w);
		oldest = list_first_entry(&w->held, struct ane_fw_window_held, entry);
	}
}
EXPORT_SYMBOL_GPL(ane_fw_window_give_back);

MODULE_DESCRIPTION("Discontiguous page backing for Apple Neural Engine buffers");
MODULE_LICENSE("Dual MIT/GPL");
