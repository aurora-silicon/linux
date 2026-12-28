// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for Apple ISP IOMMU surface initialization, teardown locking,
 * and released-surface reclamation, built into isp-iommu.c.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/sizes.h>
#include <linux/workqueue.h>

struct isp_iommu_test_ctx {
	struct apple_isp *isp;
	unsigned int destroyed;
	u64 destroyed_mask;
	bool saw_still_linked;
	bool saw_nonzero_ref;
};

static bool isp_iommu_test_list_contains(const struct list_head *list,
					 const struct isp_surf *target)
{
	const struct isp_surf *surf;

	list_for_each_entry(surf, list, head) {
		if (surf == target)
			return true;
	}
	return false;
}

static void isp_iommu_test_destroy_stub(struct apple_isp *isp,
					struct isp_surf *surf)
{
	struct kunit *test = kunit_get_current_test();
	struct isp_iommu_test_ctx *ctx;

	KUNIT_ASSERT_NOT_NULL(test, test);
	ctx = test->priv;

	if (refcount_read(&surf->refcount) != 0)
		ctx->saw_nonzero_ref = true;

	if (!list_empty(&surf->head))
		ctx->saw_still_linked = true;

	/*
	 * Teardown must never run with gc_lock held by this task; acquiring
	 * it here also serializes the list check against concurrent peers.
	 */
	lockdep_assert_not_held(&isp->gc_lock);
	mutex_lock(&isp->gc_lock);
	if (isp_iommu_test_list_contains(&isp->gc, surf) ||
	    isp_iommu_test_list_contains(&isp->gc_released, surf))
		ctx->saw_still_linked = true;
	mutex_unlock(&isp->gc_lock);

	ctx->destroyed++;
	if (surf->id < 64)
		ctx->destroyed_mask |= BIT_ULL(surf->id);
	kfree(surf);
}

static struct isp_iommu_test_ctx *isp_iommu_test_setup(struct kunit *test)
{
	struct isp_iommu_test_ctx *ctx;
	struct apple_isp *isp;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	isp = kunit_kzalloc(test, sizeof(*isp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp);
	isp->dev = kunit_device_register(test, "apple-isp-iommu-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->dev);
	isp->shift = 14;
	isp->iova_size = SZ_1M;
	INIT_LIST_HEAD(&isp->gc);
	INIT_LIST_HEAD(&isp->gc_released);
	mutex_init(&isp->gc_lock);

	ctx->isp = isp;
	test->priv = ctx;
	return ctx;
}

static struct isp_surf *isp_iommu_test_make_surf(struct kunit *test,
						 struct apple_isp *isp,
						 u32 id, bool gc,
						 unsigned int refs,
						 struct list_head *list)
{
	struct isp_surf *surf;

	surf = kzalloc_obj(*surf);
	KUNIT_ASSERT_NOT_NULL(test, surf);
	KUNIT_ASSERT_EQ(test, __isp_surf_init(isp, surf, SZ_16K, gc), 0);
	surf->id = id;
	surf->iova = SZ_1M + (dma_addr_t)id * SZ_16K;
	refcount_set(&surf->refcount, refs);
	if (list)
		list_add_tail(&surf->head, list);
	return surf;
}

/*
 * __isp_surf_init() must accept valid sizes up to U32_MAX pages and reject
 * zero, invalid shifts, alignment wraparound, and u32 page-count overflow.
 */
static void isp_iommu_test_surf_init_bounds(struct kunit *test)
{
	static const unsigned long shifts[] = { 12, 14 };
	struct isp_iommu_test_ctx *ctx = isp_iommu_test_setup(test);
	struct apple_isp *isp = ctx->isp;
	struct isp_surf surf;

	for (unsigned int i = 0; i < ARRAY_SIZE(shifts); i++) {
		u64 shift = shifts[i];
		u64 page_size = 1ULL << shift;
		u64 max_valid = (u64)U32_MAX << shift;

		isp->shift = shift;

		memset(&surf, 0, sizeof(surf));
		KUNIT_EXPECT_EQ(test, __isp_surf_init(isp, &surf, 1, false), 0);
		KUNIT_EXPECT_EQ(test, surf.size, page_size);
		KUNIT_EXPECT_EQ(test, surf.num_pages, 1U);
		KUNIT_EXPECT_FALSE(test, surf.gc);
		KUNIT_EXPECT_TRUE(test, list_empty(&surf.head));

		KUNIT_EXPECT_EQ(test,
				__isp_surf_init(isp, &surf, page_size + 1, true),
				0);
		KUNIT_EXPECT_EQ(test, surf.size, 2 * page_size);
		KUNIT_EXPECT_EQ(test, surf.num_pages, 2U);
		KUNIT_EXPECT_TRUE(test, surf.gc);

		KUNIT_EXPECT_EQ(test,
				__isp_surf_init(isp, &surf, max_valid, false),
				0);
		KUNIT_EXPECT_EQ(test, surf.size, max_valid);
		KUNIT_EXPECT_EQ(test, surf.num_pages, U32_MAX);

		KUNIT_EXPECT_EQ(test, __isp_surf_init(isp, &surf, 0, false),
				-EINVAL);
		KUNIT_EXPECT_EQ(test,
				__isp_surf_init(isp, &surf, U64_MAX, false),
				-EOVERFLOW);
		KUNIT_EXPECT_EQ(test,
				__isp_surf_init(isp, &surf,
						U64_MAX - (page_size - 2),
						false),
				-EOVERFLOW);
		KUNIT_EXPECT_EQ(test,
				__isp_surf_init(isp, &surf,
						U64_MAX - (page_size - 1),
						false),
				-EOVERFLOW);
		KUNIT_EXPECT_EQ(test,
				__isp_surf_init(isp, &surf, max_valid + 1,
						false),
				-EOVERFLOW);
		KUNIT_EXPECT_EQ(test,
				__isp_surf_init(isp, &surf,
						((u64)U32_MAX + 1) << shift,
						false),
				-EOVERFLOW);
	}

	isp->shift = BITS_PER_TYPE(u64);
	KUNIT_EXPECT_EQ(test, __isp_surf_init(isp, &surf, SZ_16K, false),
			-EINVAL);
}

/*
 * Both __isp_alloc_surface() and isp_alloc_surface_at() must reject zero,
 * alignment-wrapping, and u32-overflowing sizes before touching page or
 * IOMMU allocations.
 */
static void isp_iommu_test_alloc_rejects_invalid_size(struct kunit *test)
{
	struct isp_iommu_test_ctx *ctx = isp_iommu_test_setup(test);
	struct apple_isp *isp = ctx->isp;
	const u64 page_size = 1ULL << isp->shift;
	const u64 max_valid = (u64)U32_MAX << isp->shift;

	KUNIT_EXPECT_NULL(test, __isp_alloc_surface(isp, 0, true));
	KUNIT_EXPECT_NULL(test, __isp_alloc_surface(isp, isp->iova_size + 1,
						    false));
	KUNIT_EXPECT_NULL(test, __isp_alloc_surface(isp, U64_MAX, true));

	/* Unaligned iova_size where aligned surface size exceeds iova_size. */
	isp->iova_size = page_size + 1;
	KUNIT_EXPECT_NULL(test, __isp_alloc_surface(isp, page_size + 1, false));
	isp->iova_size = SZ_1M;

	KUNIT_EXPECT_NULL(test, isp_alloc_surface_at(isp, SZ_1M, 0));
	KUNIT_EXPECT_NULL(test, isp_alloc_surface_at(isp, SZ_1M, U64_MAX));
	KUNIT_EXPECT_NULL(test,
			  isp_alloc_surface_at(isp, SZ_1M,
					       U64_MAX - (page_size - 2)));
	KUNIT_EXPECT_NULL(test, isp_alloc_surface_at(isp, SZ_1M, max_valid + 1));
	KUNIT_EXPECT_NULL(test,
			  isp_alloc_surface_at(isp, SZ_1M,
					       ((u64)U32_MAX + 1) << isp->shift));

	KUNIT_EXPECT_TRUE(test, list_empty(&isp->gc));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->gc_released));
}

/*
 * isp_free_surface() must unlink a GC surface under gc_lock and release
 * gc_lock before destroying resources.
 */
static void isp_iommu_test_free_surface_unlinks_before_destroy(struct kunit *test)
{
	struct isp_iommu_test_ctx *ctx = isp_iommu_test_setup(test);
	struct apple_isp *isp = ctx->isp;
	struct isp_surf *gc_surf, *rel_surf, *plain_surf;

	kunit_activate_static_stub(test, isp_surf_destroy,
				   isp_iommu_test_destroy_stub);

	gc_surf = isp_iommu_test_make_surf(test, isp, 1, true, 1, &isp->gc);
	rel_surf = isp_iommu_test_make_surf(test, isp, 2, true, 2,
					    &isp->gc_released);
	plain_surf = isp_iommu_test_make_surf(test, isp, 3, false, 1, NULL);

	isp_free_surface(isp, gc_surf);
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 1U);
	KUNIT_EXPECT_EQ(test, ctx->destroyed_mask, BIT_ULL(1));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->gc));

	/* First drop of a refcount-2 GC surface leaves it linked and alive. */
	isp_free_surface(isp, rel_surf);
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&rel_surf->refcount), 1U);
	KUNIT_EXPECT_TRUE(test,
			  isp_iommu_test_list_contains(&isp->gc_released,
						       rel_surf));

	/* Second drop unlinks under gc_lock before calling destroy. */
	isp_free_surface(isp, rel_surf);
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 2U);
	KUNIT_EXPECT_EQ(test, ctx->destroyed_mask, BIT_ULL(1) | BIT_ULL(2));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->gc_released));

	isp_free_surface(isp, plain_surf);
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 3U);
	KUNIT_EXPECT_EQ(test, ctx->destroyed_mask,
			BIT_ULL(1) | BIT_ULL(2) | BIT_ULL(3));

	KUNIT_EXPECT_FALSE(test, ctx->saw_still_linked);
	KUNIT_EXPECT_FALSE(test, ctx->saw_nonzero_ref);
}

struct isp_iommu_free_work {
	struct work_struct work;
	struct apple_isp *isp;
	struct isp_surf *surf;
	struct completion started;
	struct completion done;
};

static void isp_iommu_free_work_fn(struct work_struct *work)
{
	struct isp_iommu_free_work *w =
		container_of(work, struct isp_iommu_free_work, work);

	complete(&w->started);
	isp_free_surface(w->isp, w->surf);
	complete(&w->done);
}

/*
 * Holding gc_lock prevents a concurrent final isp_free_surface() from
 * dropping refcount to 0 and tearing down a GC surface while a peer lookup
 * (such as isp_ane_get_surface()) acquires a reference under gc_lock.
 */
static void isp_iommu_test_free_surface_gc_lock_race(struct kunit *test)
{
	struct isp_iommu_test_ctx *ctx = isp_iommu_test_setup(test);
	struct apple_isp *isp = ctx->isp;
	struct isp_iommu_free_work w;
	struct isp_surf *surf;

	kunit_activate_static_stub(test, isp_surf_destroy,
				   isp_iommu_test_destroy_stub);

	surf = isp_iommu_test_make_surf(test, isp, 4, true, 1, &isp->gc);

	INIT_WORK_ONSTACK(&w.work, isp_iommu_free_work_fn);
	w.isp = isp;
	w.surf = surf;
	init_completion(&w.started);
	init_completion(&w.done);

	mutex_lock(&isp->gc_lock);
	queue_work(system_dfl_wq, &w.work);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&w.started,
						    msecs_to_jiffies(2000)),
			0UL);

	/*
	 * Give the worker time to enter refcount_dec_and_mutex_lock() and
	 * block on gc_lock; the surface must stay alive with refcount 1.
	 */
	usleep_range(5000, 10000);
	KUNIT_EXPECT_EQ(test, refcount_read(&surf->refcount), 1U);
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 0U);
	KUNIT_EXPECT_TRUE(test, isp_iommu_test_list_contains(&isp->gc, surf));

	/* Peer acquires a reference under gc_lock before the worker gets it. */
	refcount_inc(&surf->refcount);
	mutex_unlock(&isp->gc_lock);

	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&w.done,
						    msecs_to_jiffies(2000)),
			0UL);
	flush_work(&w.work);
	destroy_work_on_stack(&w.work);

	/* Worker only dropped 2 -> 1; the surface stays on isp->gc. */
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&surf->refcount), 1U);
	KUNIT_EXPECT_TRUE(test, isp_iommu_test_list_contains(&isp->gc, surf));

	/* Final drop on the test thread unlinks and destroys the surface. */
	isp_free_surface(isp, surf);
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 1U);
	KUNIT_EXPECT_EQ(test, ctx->destroyed_mask, BIT_ULL(4));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->gc));
	KUNIT_EXPECT_FALSE(test, ctx->saw_still_linked);
	KUNIT_EXPECT_FALSE(test, ctx->saw_nonzero_ref);
}

/*
 * isp_free_released_surfaces() must atomically claim refcount 1 -> 0 under
 * gc_lock, leave refcount > 1 surfaces linked directly to isp->gc_released
 * (never on a stack-local list), and reclaim them once the extra ref drops.
 */
static void isp_iommu_test_free_released_mixed_refs(struct kunit *test)
{
	struct isp_iommu_test_ctx *ctx = isp_iommu_test_setup(test);
	struct apple_isp *isp = ctx->isp;
	struct isp_surf *s1;

	kunit_activate_static_stub(test, isp_surf_destroy,
				   isp_iommu_test_destroy_stub);

	isp_iommu_test_make_surf(test, isp, 1, true, 1, &isp->gc_released);
	s1 = isp_iommu_test_make_surf(test, isp, 2, true, 2, &isp->gc_released);
	isp_iommu_test_make_surf(test, isp, 3, true, 1, &isp->gc_released);

	isp_free_released_surfaces(isp);
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 2U);
	KUNIT_EXPECT_EQ(test, ctx->destroyed_mask, BIT_ULL(1) | BIT_ULL(3));
	KUNIT_EXPECT_EQ(test, refcount_read(&s1->refcount), 2U);
	KUNIT_EXPECT_PTR_EQ(test, s1->head.next, &isp->gc_released);
	KUNIT_EXPECT_PTR_EQ(test, s1->head.prev, &isp->gc_released);

	/* Releasing the peer ref lets a subsequent sweep reclaim s1. */
	mutex_lock(&isp->gc_lock);
	refcount_dec(&s1->refcount);
	mutex_unlock(&isp->gc_lock);

	isp_free_released_surfaces(isp);
	KUNIT_EXPECT_EQ(test, ctx->destroyed, 3U);
	KUNIT_EXPECT_EQ(test, ctx->destroyed_mask,
			BIT_ULL(1) | BIT_ULL(2) | BIT_ULL(3));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->gc_released));
	KUNIT_EXPECT_FALSE(test, ctx->saw_still_linked);
	KUNIT_EXPECT_FALSE(test, ctx->saw_nonzero_ref);
}

struct isp_iommu_peer_work {
	struct work_struct work;
	struct apple_isp *isp;
	atomic_t stop;
};

static void isp_iommu_peer_work_fn(struct work_struct *work)
{
	struct isp_iommu_peer_work *w =
		container_of(work, struct isp_iommu_peer_work, work);
	struct apple_isp *isp = w->isp;

	while (!atomic_read(&w->stop)) {
		struct isp_surf *surf;
		u32 held_id = 0;

		mutex_lock(&isp->gc_lock);
		surf = list_first_entry_or_null(&isp->gc_released,
						struct isp_surf, head);
		if (surf) {
			refcount_inc(&surf->refcount);
			held_id = surf->id;
		}
		mutex_unlock(&isp->gc_lock);

		if (!held_id) {
			cond_resched();
			continue;
		}

		cond_resched();

		mutex_lock(&isp->gc_lock);
		list_for_each_entry(surf, &isp->gc_released, head) {
			if (surf->id == held_id) {
				if (refcount_read(&surf->refcount) > 1)
					refcount_dec(&surf->refcount);
				break;
			}
		}
		mutex_unlock(&isp->gc_lock);
	}
}

/*
 * Concurrent peer get/put under gc_lock against isp_free_released_surfaces()
 * must never leave a held surface linked to a dead stack list or tear down a
 * surface while the peer holds a reference.
 */
static void isp_iommu_test_free_released_concurrent_peer(struct kunit *test)
{
	struct isp_iommu_test_ctx *ctx = isp_iommu_test_setup(test);
	struct apple_isp *isp = ctx->isp;
	struct isp_iommu_peer_work w;
	const unsigned int total = 48;

	kunit_activate_static_stub(test, isp_surf_destroy,
				   isp_iommu_test_destroy_stub);

	INIT_WORK_ONSTACK(&w.work, isp_iommu_peer_work_fn);
	w.isp = isp;
	atomic_set(&w.stop, 0);
	queue_work(system_dfl_wq, &w.work);

	for (unsigned int i = 0; i < total; i++) {
		struct isp_surf *surf;

		surf = isp_iommu_test_make_surf(test, isp, i + 1, true, 1,
						NULL);
		mutex_lock(&isp->gc_lock);
		list_add_tail(&surf->head, &isp->gc_released);
		mutex_unlock(&isp->gc_lock);

		isp_free_released_surfaces(isp);
	}

	atomic_set(&w.stop, 1);
	flush_work(&w.work);
	destroy_work_on_stack(&w.work);

	/* Reclaim any surfaces that were still held during the loop. */
	isp_free_released_surfaces(isp);

	KUNIT_EXPECT_EQ(test, ctx->destroyed, total);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->gc_released));
	KUNIT_EXPECT_FALSE(test, ctx->saw_still_linked);
	KUNIT_EXPECT_FALSE(test, ctx->saw_nonzero_ref);
}

static struct kunit_case isp_iommu_test_cases[] = {
	KUNIT_CASE(isp_iommu_test_surf_init_bounds),
	KUNIT_CASE(isp_iommu_test_alloc_rejects_invalid_size),
	KUNIT_CASE(isp_iommu_test_free_surface_unlinks_before_destroy),
	KUNIT_CASE(isp_iommu_test_free_surface_gc_lock_race),
	KUNIT_CASE(isp_iommu_test_free_released_mixed_refs),
	KUNIT_CASE(isp_iommu_test_free_released_concurrent_peer),
	{}
};

static struct kunit_suite isp_iommu_test_suite = {
	.name = "apple-isp-iommu",
	.test_cases = isp_iommu_test_cases,
};

kunit_test_suite(isp_iommu_test_suite);
