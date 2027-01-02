// SPDX-License-Identifier: GPL-2.0-only
/* Copyright 2023 Eileen Yoon <eyn@gmx.com> */

#include <linux/bits.h>
#include <linux/iommu.h>
#include <linux/limits.h>
#include <linux/overflow.h>
#include <linux/refcount.h>
#include <linux/scatterlist.h>
#include <linux/vmalloc.h>

#include "isp-iommu.h"

#if IS_ENABLED(CONFIG_VIDEO_APPLE_ISP_KUNIT_TEST)
#include <kunit/static_stub.h>
#endif

static void isp_surf_free_pages(struct isp_surf *surf)
{
	for (u32 i = 0; i < surf->num_pages && surf->pages[i] != NULL; i++) {
		__free_page(surf->pages[i]);
	}
	kvfree(surf->pages);
}

static int isp_surf_alloc_pages(struct isp_surf *surf)
{
	surf->pages = kvmalloc_array(surf->num_pages, sizeof(*surf->pages),
				     GFP_KERNEL);
	if (!surf->pages)
		return -ENOMEM;

	for (u32 i = 0; i < surf->num_pages; i++) {
		surf->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (surf->pages[i] == NULL)
			goto free_pages;
	}

	return 0;

free_pages:
	isp_surf_free_pages(surf);
	return -ENOMEM;
}

int isp_surf_vmap(struct apple_isp *isp, struct isp_surf *surf)
{
	surf->virt = vmap(surf->pages, surf->num_pages, VM_MAP,
			  pgprot_writecombine(PAGE_KERNEL));
	if (surf->virt == NULL) {
		dev_err(isp->dev, "failed to vmap size 0x%llx\n", surf->size);
		return -EINVAL;
	}

	return 0;
}

static void isp_surf_vunmap(struct apple_isp *isp, struct isp_surf *surf)
{
	if (surf->virt)
		vunmap(surf->virt);
	surf->virt = NULL;
}

static void isp_surf_unreserve_iova(struct apple_isp *isp,
				    struct isp_surf *surf)
{
	if (surf->iova_reserved)
		mtree_erase(&isp->iovas, surf->iova >> isp->shift);
	surf->iova_reserved = false;
}

/*
 * The IOVA range starts at the top of the firmware heap. Hand out the lowest
 * free range of whole IOMMU pages above it.
 */
static int isp_surf_reserve_iova(struct apple_isp *isp, struct isp_surf *surf)
{
	u64 page_size, heap_aligned, iova_end, first64, last_end, pages64;
	unsigned long first, last, pages, index;
	int err;

	if (!surf->size || isp->shift >= BITS_PER_TYPE(u64))
		return -EINVAL;

	page_size = 1ULL << isp->shift;
	if (check_add_overflow(isp->fw.heap_top, page_size - 1, &heap_aligned))
		return -EOVERFLOW;
	first64 = heap_aligned >> isp->shift;

	if (check_add_overflow(isp->fw.heap_top, isp->iova_size, &iova_end))
		return -EOVERFLOW;
	last_end = iova_end >> isp->shift;
	if (!last_end || first64 >= last_end)
		return -ENOSPC;

	if (check_add_overflow(surf->size, page_size - 1, &pages64))
		return -EOVERFLOW;
	pages64 >>= isp->shift;
	if (!pages64 || pages64 > last_end - first64)
		return -ENOSPC;

	first = first64;
	last = last_end - 1;
	pages = pages64;
	if (first != first64 || last != last_end - 1 || pages != pages64)
		return -EOVERFLOW;

	err = mtree_alloc_range(&isp->iovas, &index, surf, pages, first, last,
				GFP_KERNEL);
	if (err < 0) {
		dev_err(isp->dev, "failed to reserve 0x%llx of iova space\n",
			surf->size);
		return err;
	}

	surf->iova = (dma_addr_t)index << isp->shift;
	surf->iova_reserved = true;

	return 0;
}

static void isp_surf_iommu_unmap(struct apple_isp *isp, struct isp_surf *surf)
{
	iommu_unmap(isp->domain, surf->iova, surf->size);
	sg_free_table(&surf->sgt);
}

static int isp_surf_iommu_map(struct apple_isp *isp, struct isp_surf *surf)
{
	ssize_t mapped;
	int err;

	err = sg_alloc_table_from_pages(&surf->sgt, surf->pages,
					surf->num_pages, 0, surf->size,
					GFP_KERNEL);
	if (err < 0) {
		dev_err(isp->dev, "failed to alloc sgt from pages\n");
		return err;
	}

	mapped = iommu_map_sgtable(isp->domain, surf->iova, &surf->sgt,
				   IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE);
	if (mapped < 0 || (u64)mapped < surf->size) {
		dev_err(isp->dev, "failed to iommu_map sgt to iova %pad\n",
			&surf->iova);
		if (mapped > 0)
			iommu_unmap(isp->domain, surf->iova, mapped);
		sg_free_table(&surf->sgt);
		return mapped < 0 ? mapped : -ENXIO;
	}

	return 0;
}

static int __isp_surf_init(struct apple_isp *isp, struct isp_surf *surf,
			   u64 size, bool gc)
{
	u64 page_size, aligned, pages;

	if (!size || isp->shift >= BITS_PER_TYPE(u64))
		return -EINVAL;

	page_size = 1ULL << isp->shift;
	if (check_add_overflow(size, page_size - 1, &aligned))
		return -EOVERFLOW;
	aligned &= ~(page_size - 1);

	pages = aligned >> isp->shift;
	if (pages > U32_MAX)
		return -EOVERFLOW;

	INIT_LIST_HEAD(&surf->head);
	surf->iova_reserved = false;
	surf->virt = NULL;
	surf->size = aligned;
	surf->num_pages = pages;
	surf->gc = gc;
	return 0;
}

struct isp_surf *__isp_alloc_surface(struct apple_isp *isp, u64 size, bool gc)
{
	struct isp_surf *surf;
	int err;

	/*
	 * The firmware chooses the size of the extra heap and of SHAREDMALLOC
	 * surfaces. Nothing larger than the IOVA range can be mapped, and the
	 * bound also keeps the page count within 32 bits.
	 */
	if (!size || size > isp->iova_size) {
		dev_err_ratelimited(isp->dev, "invalid surface size 0x%llx\n",
				    size);
		return NULL;
	}

	surf = kzalloc(sizeof(*surf), GFP_KERNEL);
	if (!surf)
		return NULL;

	err = __isp_surf_init(isp, surf, size, gc);
	if (err < 0 || surf->size > isp->iova_size) {
		dev_err_ratelimited(isp->dev, "invalid surface size 0x%llx\n",
				    size);
		goto free_surf;
	}

	err = isp_surf_alloc_pages(surf);
	if (err < 0) {
		dev_err(isp->dev, "failed to allocate %d pages\n",
			surf->num_pages);
		goto free_surf;
	}

	err = isp_surf_reserve_iova(isp, surf);
	if (err < 0) {
		dev_err(isp->dev, "failed to reserve 0x%llx of iova space\n",
			surf->size);
		goto free_pages;
	}

	err = isp_surf_iommu_map(isp, surf);
	if (err < 0) {
		dev_err(isp->dev,
			"failed to iommu_map size 0x%llx to iova %pad\n",
			surf->size, &surf->iova);
		goto unreserve_iova;
	}

	refcount_set(&surf->refcount, 1);
	if (surf->gc) {
		mutex_lock(&isp->gc_lock);
		list_add_tail(&surf->head, &isp->gc);
		mutex_unlock(&isp->gc_lock);
	}

	return surf;

unreserve_iova:
	isp_surf_unreserve_iova(isp, surf);
free_pages:
	isp_surf_free_pages(surf);
free_surf:
	kfree(surf);
	return NULL;
}

struct isp_surf *isp_alloc_surface_vmap(struct apple_isp *isp, u64 size)
{
	int err;

	struct isp_surf *surf = __isp_alloc_surface(isp, size, false);
	if (!surf)
		return NULL;

	err = isp_surf_vmap(isp, surf);
	if (err < 0) {
		dma_addr_t iova_end = surf->iova + surf->size;
		dev_err(isp->dev, "failed to vmap iova %pad - %pad\n",
			&surf->iova, &iova_end);
		isp_free_surface(isp, surf);
		return NULL;
	}

	return surf;
}

/* A surface at a fixed IOVA, outside the range the others come from. */
struct isp_surf *isp_alloc_surface_at(struct apple_isp *isp, dma_addr_t iova,
				      u64 size)
{
	struct isp_surf *surf;
	u64 end;
	int err;

	surf = kzalloc_obj(*surf);
	if (!surf)
		return NULL;

	err = __isp_surf_init(isp, surf, size, false);
	if (err < 0) {
		dev_err_ratelimited(isp->dev, "invalid surface size 0x%llx\n",
				    size);
		goto free_surf;
	}
	if (!IS_ALIGNED(iova, 1ULL << isp->shift) ||
	    check_add_overflow((u64)iova, surf->size, &end)) {
		dev_err_ratelimited(isp->dev, "invalid fixed iova %pad size 0x%llx\n",
				    &iova, surf->size);
		goto free_surf;
	}
	surf->iova = iova;

	if (isp_surf_alloc_pages(surf) < 0)
		goto free_surf;

	if (isp_surf_iommu_map(isp, surf) < 0)
		goto free_pages;

	refcount_set(&surf->refcount, 1);
	return surf;

free_pages:
	isp_surf_free_pages(surf);
free_surf:
	kfree(surf);
	return NULL;
}

static void isp_surf_destroy(struct apple_isp *isp, struct isp_surf *surf)
{
#if IS_ENABLED(CONFIG_VIDEO_APPLE_ISP_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(isp_surf_destroy, isp, surf);
#endif
	isp_surf_vunmap(isp, surf);
	isp_surf_iommu_unmap(isp, surf);
	isp_surf_unreserve_iova(isp, surf);
	isp_surf_free_pages(surf);
	kfree(surf);
}

void isp_free_surface(struct apple_isp *isp, struct isp_surf *surf)
{
	if (surf->gc) {
		if (!refcount_dec_and_mutex_lock(&surf->refcount,
						 &isp->gc_lock))
			return;
		list_del_init(&surf->head);
		mutex_unlock(&isp->gc_lock);
	} else if (!refcount_dec_and_test(&surf->refcount)) {
		return;
	}

	isp_surf_destroy(isp, surf);
}

/*
 * Free the SHAREDMALLOC surfaces the firmware has released. Only call this
 * once the firmware no longer uses them: after the stream that released them
 * has stopped, or after the firmware has stopped.
 */
void isp_free_released_surfaces(struct apple_isp *isp)
{
	struct isp_surf *surf, *tmp;
	LIST_HEAD(released);

	mutex_lock(&isp->gc_lock);
	/* A surface the ANE still maps stays until it lets go (isp-ane.c). */
	list_for_each_entry_safe(surf, tmp, &isp->gc_released, head) {
		if (refcount_dec_if_one(&surf->refcount))
			list_move_tail(&surf->head, &released);
	}
	mutex_unlock(&isp->gc_lock);

	list_for_each_entry_safe(surf, tmp, &released, head) {
		list_del_init(&surf->head);
		isp_dbg(isp, "shared surface freed: iova %pad size 0x%llx\n",
			&surf->iova, surf->size);
		isp_surf_destroy(isp, surf);
	}
}

int apple_isp_iommu_map_sgt(struct apple_isp *isp, struct isp_surf *surf,
			    struct sg_table *sgt, u64 size)
{
	u64 page_size, map_size = 0, orig_size;
	struct scatterlist *sg;
	dma_addr_t orig_iova;
	ssize_t mapped;
	unsigned int i;
	int err;

	if (!sgt || !sgt->orig_nents || isp->shift >= BITS_PER_TYPE(u64))
		return -EINVAL;
	if (surf->iova_reserved)
		return -EBUSY;

	page_size = 1ULL << isp->shift;

	/*
	 * An imported attachment can cover more memory than the V4L2
	 * plane length. Reserve enough IOVA for everything we will map.
	 */
	for_each_sgtable_sg(sgt, sg, i) {
		if (sg_dma_is_bus_address(sg) ||
		    !IS_ALIGNED(sg_phys(sg), page_size) ||
		    !sg->length || !IS_ALIGNED(sg->length, page_size))
			return -EINVAL;
		if (check_add_overflow(map_size, (u64)sg->length, &map_size))
			return -EOVERFLOW;
	}

	if (!size || map_size < size || map_size > isp->iova_size)
		return -EINVAL;

	orig_size = surf->size;
	orig_iova = surf->iova;
	surf->size = map_size;
	err = isp_surf_reserve_iova(isp, surf);
	if (err < 0) {
		surf->size = orig_size;
		dev_err(isp->dev, "failed to reserve 0x%llx of iova space\n",
			map_size);
		return err;
	}

	mapped = iommu_map_sgtable(isp->domain, surf->iova, sgt,
				   IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE);
	if (mapped < 0 || (u64)mapped != surf->size) {
		dev_err(isp->dev, "failed to iommu_map sgt to iova %pad\n",
			&surf->iova);
		if (mapped > 0)
			iommu_unmap(isp->domain, surf->iova, mapped);
		isp_surf_unreserve_iova(isp, surf);
		surf->iova = orig_iova;
		surf->size = orig_size;
		return mapped < 0 ? mapped : -ENXIO;
	}
	return 0;
}

void apple_isp_iommu_unmap_sgt(struct apple_isp *isp, struct isp_surf *surf)
{
	if (!surf->iova_reserved)
		return;

	iommu_unmap(isp->domain, surf->iova, surf->size);
	isp_surf_unreserve_iova(isp, surf);
}

#if IS_ENABLED(CONFIG_VIDEO_APPLE_ISP_KUNIT_TEST)
#include "isp-iommu-test.c"
#endif

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_VIDEO_APPLE_ISP_KUNIT_TEST) && \
	IS_ENABLED(CONFIG_IOMMU_API) && !defined(MODULE)
struct isp_iommu_fake_domain {
	struct iommu_domain domain;
	unsigned int map_calls;
	unsigned int unmap_calls;
	int map_ret;
};

static int isp_iommu_fake_map_pages(struct iommu_domain *domain,
				    unsigned long iova, phys_addr_t paddr,
				    size_t pgsize, size_t pgcount, int prot,
				    gfp_t gfp, size_t *mapped)
{
	struct isp_iommu_fake_domain *fake =
		container_of(domain, struct isp_iommu_fake_domain, domain);

	fake->map_calls++;
	if (fake->map_ret)
		return fake->map_ret;
	*mapped = pgsize * pgcount;
	return 0;
}

static size_t isp_iommu_fake_unmap_pages(struct iommu_domain *domain,
					 unsigned long iova, size_t pgsize,
					 size_t pgcount,
					 struct iommu_iotlb_gather *gather)
{
	struct isp_iommu_fake_domain *fake =
		container_of(domain, struct isp_iommu_fake_domain, domain);

	fake->unmap_calls++;
	return pgsize * pgcount;
}

static const struct iommu_domain_ops isp_iommu_fake_ops = {
	.map_pages = isp_iommu_fake_map_pages,
	.unmap_pages = isp_iommu_fake_unmap_pages,
};

static void isp_iommu_bounds_destroy_mt(void *data)
{
	mtree_destroy(data);
}

static struct apple_isp *isp_iommu_bounds_setup(struct kunit *test,
						struct isp_iommu_fake_domain **fake_out)
{
	struct isp_iommu_fake_domain *fake;
	struct apple_isp *isp;

	isp = kunit_kzalloc(test, sizeof(*isp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp);
	isp->dev = kunit_device_register(test, "apple-isp-iommu-bounds");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->dev);

	fake = kunit_kzalloc(test, sizeof(*fake), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake);
	fake->domain.type = IOMMU_DOMAIN_UNMANAGED;
	fake->domain.ops = &isp_iommu_fake_ops;
	fake->domain.pgsize_bitmap = PAGE_SIZE | SZ_16K;

	isp->domain = &fake->domain;
	isp->shift = 14;
	isp->fw.heap_top = SZ_1M;
	isp->iova_size = SZ_64K;
	INIT_LIST_HEAD(&isp->gc);
	INIT_LIST_HEAD(&isp->gc_released);
	mutex_init(&isp->gc_lock);
	mt_init_flags(&isp->iovas, MT_FLAGS_ALLOC_RANGE);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  isp_iommu_bounds_destroy_mt,
						  &isp->iovas),
			0);

	if (fake_out)
		*fake_out = fake;
	return isp;
}

static void isp_iommu_reserve_iova_underflow_test(struct kunit *test)
{
	struct apple_isp *isp = isp_iommu_bounds_setup(test, NULL);
	struct isp_surf surf = { .size = SZ_16K };
	int err;

	/* Zero iova_size at heap_top=0 must not underflow last to ULONG_MAX. */
	isp->fw.heap_top = 0;
	isp->iova_size = 0;
	err = isp_surf_reserve_iova(isp, &surf);
	KUNIT_EXPECT_LT(test, err, 0);
	KUNIT_EXPECT_FALSE(test, surf.iova_reserved);
	isp_surf_unreserve_iova(isp, &surf);

	/* Sub-page iova_size at heap_top=0 must not underflow last. */
	isp->iova_size = SZ_4K;
	err = isp_surf_reserve_iova(isp, &surf);
	KUNIT_EXPECT_LT(test, err, 0);
	KUNIT_EXPECT_FALSE(test, surf.iova_reserved);
	isp_surf_unreserve_iova(isp, &surf);

	/* Wrapping heap_top + iova_size must not wrap first/last to 0. */
	isp->fw.heap_top = U64_MAX - SZ_16K + 1;
	isp->iova_size = SZ_32K;
	err = isp_surf_reserve_iova(isp, &surf);
	KUNIT_EXPECT_LT(test, err, 0);
	KUNIT_EXPECT_FALSE(test, surf.iova_reserved);
	isp_surf_unreserve_iova(isp, &surf);

	/* Unaligned heap_top leaving first > last must be rejected. */
	isp->fw.heap_top = SZ_16K + 1;
	isp->iova_size = SZ_16K;
	err = isp_surf_reserve_iova(isp, &surf);
	KUNIT_EXPECT_LT(test, err, 0);
	KUNIT_EXPECT_FALSE(test, surf.iova_reserved);
	isp_surf_unreserve_iova(isp, &surf);
}

static void isp_iommu_map_sgt_double_map_leak_test(struct kunit *test)
{
	struct isp_iommu_fake_domain *fake;
	struct apple_isp *isp = isp_iommu_bounds_setup(test, &fake);
	struct isp_surf surf = {};
	struct sg_table sgt = {};
	struct page *page;
	dma_addr_t first_iova;

	isp->shift = PAGE_SHIFT;
	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_EQ(test,
			sg_alloc_table_from_pages(&sgt, &page, 1, 0, PAGE_SIZE,
						  GFP_KERNEL),
			0);

	KUNIT_ASSERT_EQ(test,
			apple_isp_iommu_map_sgt(isp, &surf, &sgt, PAGE_SIZE),
			0);
	first_iova = surf.iova;

	/* Mapping an already-reserved surface must fail without leaking IOVA. */
	KUNIT_EXPECT_EQ(test,
			apple_isp_iommu_map_sgt(isp, &surf, &sgt, PAGE_SIZE),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, surf.iova, first_iova);

	apple_isp_iommu_unmap_sgt(isp, &surf);
	KUNIT_EXPECT_NULL(test, mtree_load(&isp->iovas,
					   first_iova >> isp->shift));
	mtree_erase(&isp->iovas, first_iova >> isp->shift);

	sg_free_table(&sgt);
	__free_page(page);
}

static void isp_iommu_map_sgt_oversize_and_rollback_test(struct kunit *test)
{
	struct isp_iommu_fake_domain *fake;
	struct apple_isp *isp = isp_iommu_bounds_setup(test, &fake);
	struct isp_surf surf = { .size = 0x1234 };
	struct sg_table sgt = {};
	struct page *pages[2];

	isp->shift = PAGE_SHIFT;
	isp->iova_size = PAGE_SIZE;
	pages[0] = alloc_page(GFP_KERNEL | __GFP_ZERO);
	pages[1] = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, pages[0]);
	KUNIT_ASSERT_NOT_NULL(test, pages[1]);
	KUNIT_ASSERT_EQ(test,
			sg_alloc_table_from_pages(&sgt, pages, 2, 0,
						  2 * PAGE_SIZE, GFP_KERNEL),
			0);

	/* Oversize sgt must fail without clobbering surf->size. */
	KUNIT_EXPECT_LT(test,
			apple_isp_iommu_map_sgt(isp, &surf, &sgt, 2 * PAGE_SIZE),
			0);
	KUNIT_EXPECT_EQ(test, surf.size, (u64)0x1234);
	KUNIT_EXPECT_FALSE(test, surf.iova_reserved);
	KUNIT_EXPECT_EQ(test, fake->map_calls, 0U);

	/* Zero iova_size must fail rather than underflow and map at IOVA 0. */
	isp->fw.heap_top = 0;
	isp->iova_size = 0;
	KUNIT_EXPECT_LT(test,
			apple_isp_iommu_map_sgt(isp, &surf, &sgt, PAGE_SIZE),
			0);
	KUNIT_EXPECT_FALSE(test, surf.iova_reserved);
	apple_isp_iommu_unmap_sgt(isp, &surf);

	sg_free_table(&sgt);
	__free_page(pages[0]);
	__free_page(pages[1]);
}

static void isp_iommu_map_sgt_iommu_fail_rollback_test(struct kunit *test)
{
	struct isp_iommu_fake_domain *fake;
	struct apple_isp *isp = isp_iommu_bounds_setup(test, &fake);
	struct isp_surf surf = { .size = 0x1234, .iova = 0x5678 };
	struct sg_table sgt = {};
	struct page *page;

	isp->shift = PAGE_SHIFT;
	fake->map_ret = -ENOMEM;
	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_EQ(test,
			sg_alloc_table_from_pages(&sgt, &page, 1, 0, PAGE_SIZE,
						  GFP_KERNEL),
			0);

	/* IOMMU mapping failure must roll back surf->size and surf->iova. */
	KUNIT_EXPECT_EQ(test,
			apple_isp_iommu_map_sgt(isp, &surf, &sgt, PAGE_SIZE),
			-ENOMEM);
	KUNIT_EXPECT_FALSE(test, surf.iova_reserved);
	KUNIT_EXPECT_EQ(test, surf.size, (u64)0x1234);
	KUNIT_EXPECT_EQ(test, surf.iova, (dma_addr_t)0x5678);
	KUNIT_EXPECT_TRUE(test, mtree_empty(&isp->iovas));

	sg_free_table(&sgt);
	__free_page(page);
}

static struct kunit_case isp_iommu_bounds_test_cases[] = {
	KUNIT_CASE(isp_iommu_reserve_iova_underflow_test),
	KUNIT_CASE(isp_iommu_map_sgt_double_map_leak_test),
	KUNIT_CASE(isp_iommu_map_sgt_oversize_and_rollback_test),
	KUNIT_CASE(isp_iommu_map_sgt_iommu_fail_rollback_test),
	{}
};

static struct kunit_suite isp_iommu_bounds_test_suite = {
	.name = "apple-isp-iommu-bounds",
	.test_cases = isp_iommu_bounds_test_cases,
};

kunit_test_suite(isp_iommu_bounds_test_suite);
#endif
