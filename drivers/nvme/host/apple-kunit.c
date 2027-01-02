// SPDX-License-Identifier: GPL-2.0
/*
 * Included by apple.c: KUnit tests for Apple NVMe request handling.
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/ioremap.h>
#include <kunit/device.h>
#include <kunit/test.h>

static void apple_nvme_test_cancel_timer(void *data)
{
	struct apple_nvme *anv = data;

	hrtimer_cancel(&anv->late_cqe_timer);
}

/* A controller whose NVMMU registers are plain memory. */
static struct apple_nvme *apple_nvme_test_anv(struct kunit *test,
					      const struct apple_nvme_hw *hw)
{
	struct apple_nvme *anv = kunit_kzalloc(test, sizeof(*anv), GFP_KERNEL);
	void *regs = kunit_kzalloc(test, APPLE_NVMMU_TCB_STAT + sizeof(u32),
				   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, anv);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	anv->hw = hw;
	anv->mmio_nvmmu = (__force void __iomem *)regs;
	anv->adminq.is_adminq = true;
	spin_lock_init(&anv->lock);
	hrtimer_setup(&anv->late_cqe_timer, apple_nvme_late_cqe_timer,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_nvme_test_cancel_timer,
						  anv),
			0);
	return anv;
}

static u32 apple_nvme_test_reg(struct apple_nvme *anv, unsigned int off)
{
	return le32_to_cpup((__force __le32 *)(anv->mmio_nvmmu + off));
}

static void apple_nvme_test_set_reg(struct apple_nvme *anv, unsigned int off,
				    u32 val)
{
	*(__force __le32 *)(anv->mmio_nvmmu + off) = cpu_to_le32(val);
}

static void apple_nvme_test_nvmmu_resource(struct kunit *test)
{
	struct resource regs[] = {
		DEFINE_RES_MEM_NAMED(0, SZ_256K, "nvme"),
		DEFINE_RES_MEM_NAMED(SZ_1M, SZ_16K, "ans"),
		DEFINE_RES_MEM_NAMED(SZ_2M, SZ_256K, "nvmmu"),
	};
	struct platform_device pdev = { .resource = regs, .num_resources = 2 };
	const struct apple_nvme_hw *hw = &apple_nvme_t8132_hw;

	/* A shared window must include the last complete TCB register. */
	regs[0].end = APPLE_NVMMU_TCB_STAT + sizeof(u32) - 1;
	KUNIT_EXPECT_PTR_EQ(test, apple_nvme_nvmmu_resource(&pdev, hw, regs), &regs[0]);
	regs[0].end--;
	KUNIT_EXPECT_PTR_EQ(test, apple_nvme_nvmmu_resource(&pdev, hw, regs),
			    ERR_PTR(-EINVAL));

	/* Short legacy windows need the separate range, in either order. */
	pdev.num_resources = 3;
	regs[0].end = SZ_64K - 1;
	KUNIT_EXPECT_PTR_EQ(test, apple_nvme_nvmmu_resource(&pdev, hw, regs), &regs[2]);
	swap(regs[1], regs[2]);
	KUNIT_EXPECT_PTR_EQ(test, apple_nvme_nvmmu_resource(&pdev, hw, regs), &regs[1]);

	/* Only T8132 can use the alias in a full-sized split layout. */
	regs[0].end = SZ_256K - 1;
	KUNIT_EXPECT_PTR_EQ(test, apple_nvme_nvmmu_resource(&pdev, hw, regs), &regs[0]);
	KUNIT_EXPECT_PTR_EQ(test, apple_nvme_nvmmu_resource(&pdev, &apple_nvme_t8140_hw,
							    regs), &regs[1]);
	regs[1].name = "ans";
	regs[2].name = "unnamed";
	KUNIT_EXPECT_PTR_EQ(test, apple_nvme_nvmmu_resource(&pdev, hw, regs),
			    ERR_PTR(-EINVAL));
}

/* The invalidation writes the tag and reports a non-zero status as -EIO. */
static void apple_nvme_test_inval_status(struct kunit *test)
{
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t6050_hw);

	KUNIT_EXPECT_EQ(test, apple_nvmmu_inval(&anv->ioq, 5), 0);
	KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, APPLE_NVMMU_TCB_INVAL), 5);

	apple_nvme_test_set_reg(anv, APPLE_NVMMU_TCB_STAT, 1);
	KUNIT_EXPECT_EQ(test, apple_nvmmu_inval(&anv->adminq, 1), -EIO);
	KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, APPLE_NVMMU_TCB_INVAL), 1);

	apple_nvme_test_set_reg(anv, APPLE_NVMMU_TCB_STAT, 0x80000000);
	KUNIT_EXPECT_EQ(test, apple_nvmmu_inval(&anv->ioq, 63), -EIO);

	apple_nvme_test_set_reg(anv, APPLE_NVMMU_TCB_STAT, 0);
	KUNIT_EXPECT_EQ(test, apple_nvmmu_inval(&anv->ioq, 63), 0);
}

/* The fault attribute reports a failure even when the NVMMU succeeded. */
static void apple_nvme_test_inval_fault_injection(struct kunit *test)
{
#ifdef CONFIG_FAULT_INJECTION_DEBUG_FS
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t6050_hw);
	struct fault_attr saved = apple_nvme_fail_inval;

	apple_nvme_fail_inval.probability = 100;
	apple_nvme_fail_inval.interval = 1;
	atomic_set(&apple_nvme_fail_inval.times, 1);
	KUNIT_EXPECT_EQ(test, apple_nvmmu_inval(&anv->ioq, 3), -EIO);
	/* One failure only, as configured. */
	KUNIT_EXPECT_EQ(test, apple_nvmmu_inval(&anv->ioq, 3), 0);
	apple_nvme_fail_inval = saved;
#else
	kunit_skip(test, "needs CONFIG_FAULT_INJECTION_DEBUG_FS");
#endif
}

/* A stale request is held until a controller stop completes after it. */
static void apple_nvme_test_stale_held_until_stop(struct kunit *test)
{
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t6050_hw);
	struct apple_nvme_iod *iod = kunit_kzalloc(test, sizeof(*iod), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, iod);
	KUNIT_EXPECT_FALSE(test, apple_nvme_tcb_stale_held(anv, iod));

	iod->tcb_stale = true;
	iod->tcb_stale_stops = atomic_read(&anv->stops);
	KUNIT_EXPECT_TRUE(test, apple_nvme_tcb_stale_held(anv, iod));
	apple_nvme_count_stop(anv);
	KUNIT_EXPECT_FALSE(test, apple_nvme_tcb_stale_held(anv, iod));

	/* A stop that completed before the failure does not count. */
	iod->tcb_stale_stops = atomic_read(&anv->stops);
	KUNIT_EXPECT_TRUE(test, apple_nvme_tcb_stale_held(anv, iod));

	/* Nor does the counter wrapping around. */
	atomic_set(&anv->stops, -1);
	iod->tcb_stale_stops = atomic_read(&anv->stops);
	KUNIT_EXPECT_TRUE(test, apple_nvme_tcb_stale_held(anv, iod));
	apple_nvme_count_stop(anv);
	KUNIT_EXPECT_FALSE(test, apple_nvme_tcb_stale_held(anv, iod));
}

/*
 * The tests below drive the driver's completion queue poll, cancel and
 * stop accounting on real blk-mq requests. The I/O queue's completion
 * queue, TCBs and doorbell are plain memory; the requests carry no data.
 */
struct apple_nvme_test_ctx {
	struct apple_nvme *anv;
	struct request_queue *q;
	struct request_queue *admin_q;
	/* Tags of the requests that ended. */
	unsigned long ended;
	unsigned long admin_ended;
	struct completion end_io;
};

static void apple_nvme_test_free_set(void *set)
{
	blk_mq_free_tag_set(set);
}

static void apple_nvme_test_free_queue(void *q)
{
	blk_mq_destroy_queue(q);
	blk_put_queue(q);
}

/* Lets a test that failed end its requests, so that its queue goes away. */
static void apple_nvme_test_release_all(void *anv)
{
	apple_nvme_count_stop(anv);
	apple_nvme_cancel_tagsets(anv);
}

static void apple_nvme_test_add_set(struct kunit *test,
				    struct blk_mq_tag_set *set,
				    struct apple_nvme_queue *q)
{
	int ret;

	set->ops = &apple_nvme_mq_admin_ops;
	set->nr_hw_queues = 1;
	set->queue_depth = 4;
	/* Only aborted requests time out during a test. */
	set->timeout = 3600 * HZ;
	set->numa_node = NUMA_NO_NODE;
	set->cmd_size = sizeof(struct apple_nvme_iod);
	set->driver_data = q;
	KUNIT_ASSERT_EQ(test, blk_mq_alloc_tag_set(set), 0);
	ret = kunit_add_action_or_reset(test, apple_nvme_test_free_set, set);
	KUNIT_ASSERT_EQ(test, ret, 0);
}

static struct apple_nvme_test_ctx *
apple_nvme_test_ctx(struct kunit *test, const struct apple_nvme_hw *hw)
{
	struct apple_nvme_test_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx),
							 GFP_KERNEL);
	struct apple_nvme_queue *ioq;
	struct apple_nvme *anv;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_completion(&ctx->end_io);
	anv = apple_nvme_test_anv(test, hw);
	ctx->anv = anv;
	/*
	 * An aborted request goes to the timeout handler, which would read
	 * registers that are not there; this makes it re-arm the timer.
	 */
	anv->quarantined = true;

	ioq = &anv->ioq;
	ioq->cqes = kunit_kcalloc(test, apple_nvme_queue_depth(ioq),
				  sizeof(*ioq->cqes), GFP_KERNEL);
	ioq->tcbs = kunit_kcalloc(test, hw->max_queue_depth,
				  sizeof(*ioq->tcbs), GFP_KERNEL);
	ioq->cq_db = (__force u32 __iomem *)kunit_kzalloc(test, sizeof(u32),
							   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ioq->cqes);
	KUNIT_ASSERT_NOT_NULL(test, ioq->tcbs);
	KUNIT_ASSERT_NOT_NULL(test, (__force void *)ioq->cq_db);
	WRITE_ONCE(ioq->cq_state, apple_nvme_cq_state(0, 1));
	anv->adminq.cqes = kunit_kcalloc(test,
					 apple_nvme_queue_depth(&anv->adminq),
					 sizeof(*anv->adminq.cqes), GFP_KERNEL);
	anv->adminq.cq_db = (__force u32 __iomem *)kunit_kzalloc(test,
								 sizeof(u32),
								 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, anv->adminq.cqes);
	KUNIT_ASSERT_NOT_NULL(test, (__force void *)anv->adminq.cq_db);
	WRITE_ONCE(anv->adminq.cq_state, apple_nvme_cq_state(0, 1));

	apple_nvme_test_add_set(test, &anv->admin_tagset, &anv->adminq);
	apple_nvme_test_add_set(test, &anv->tagset, ioq);
	anv->ctrl.admin_tagset = &anv->admin_tagset;
	anv->ctrl.tagset = &anv->tagset;

	ctx->admin_q = blk_mq_alloc_queue(&anv->admin_tagset, NULL, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctx->admin_q));
	ret = kunit_add_action_or_reset(test, apple_nvme_test_free_queue,
					ctx->admin_q);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ctx->q = blk_mq_alloc_queue(&anv->tagset, NULL, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctx->q));
	ret = kunit_add_action_or_reset(test, apple_nvme_test_free_queue,
					ctx->q);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kunit_add_action_or_reset(test, apple_nvme_test_release_all, anv);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return ctx;
}

static enum rq_end_io_ret apple_nvme_test_end_io(struct request *req,
						 blk_status_t status,
						 const struct io_comp_batch *iob)
{
	struct apple_nvme_test_ctx *ctx = req->end_io_data;

	if (req->q == ctx->admin_q)
		ctx->admin_ended |= BIT(req->tag);
	else
		set_bit(req->tag, &ctx->ended);
	complete(&ctx->end_io);
	return RQ_END_IO_FREE;
}

static struct request *apple_nvme_test_start_on(struct kunit *test,
						struct apple_nvme_test_ctx *ctx,
						struct request_queue *q)
{
	struct apple_nvme_iod *iod;
	struct request *req;

	req = blk_mq_alloc_request(q, REQ_OP_DRV_IN, BLK_MQ_REQ_NOWAIT);
	KUNIT_ASSERT_FALSE(test, IS_ERR(req));
	iod = blk_mq_rq_to_pdu(req);
	memset(&iod->cmd, 0, sizeof(iod->cmd));
	iod->tcb_aes = false;
	iod->tcb_stale = false;
	iod->tcb_stale_stops = 0;
	req->rq_flags |= RQF_QUIET;
	/* Fail it when cancelled instead of requeueing it. */
	req->cmd_flags |= REQ_FAILFAST_DRIVER;
	req->end_io = apple_nvme_test_end_io;
	req->end_io_data = ctx;
	nvme_req(req)->cmd->common.command_id = nvme_cid(req);
	blk_mq_start_request(req);
	return req;
}

/* An I/O command submitted to the controller. */
static struct request *apple_nvme_test_start(struct kunit *test,
					     struct apple_nvme_test_ctx *ctx)
{
	return apple_nvme_test_start_on(test, ctx, ctx->q);
}

/* An admin command submitted to the controller. */
static struct request *
apple_nvme_test_start_admin(struct kunit *test,
			    struct apple_nvme_test_ctx *ctx)
{
	return apple_nvme_test_start_on(test, ctx, ctx->admin_q);
}

/* The controller posts a completion for req at the CQ head. */
static void apple_nvme_test_post(struct apple_nvme_queue *q, struct request *req)
{
	u32 state = READ_ONCE(q->cq_state);
	struct nvme_completion *cqe = &q->cqes[apple_nvme_cq_head(state)];

	cqe->command_id = nvme_cid(req);
	cqe->status = cpu_to_le16(apple_nvme_cq_phase(state));
}

static bool apple_nvme_test_stale(struct request *req)
{
	return ((struct apple_nvme_iod *)blk_mq_rq_to_pdu(req))->tcb_stale;
}

/*
 * A disable that stopped the controller reaps its last completions before
 * it counts the stop. A TCB that fails to invalidate in that poll is fenced
 * by the stop, so the cancel that follows releases its request along with
 * those that failed before and with the rest.
 */
static void apple_nvme_test_final_poll_fenced(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t6050_hw);
	struct apple_nvme *anv = ctx->anv;
	unsigned int stops = atomic_read(&anv->stops);
	struct request *a, *b, *c;
	struct apple_nvme_iod *iod;
	unsigned long all;

	a = apple_nvme_test_start(test, ctx);
	b = apple_nvme_test_start(test, ctx);
	c = apple_nvme_test_start(test, ctx);
	all = BIT(a->tag) | BIT(b->tag) | BIT(c->tag);
	iod = blk_mq_rq_to_pdu(b);
	apple_nvme_test_set_reg(anv, APPLE_NVMMU_TCB_STAT, 1);

	/* a fails while the controller runs: it stays in flight. */
	apple_nvme_test_post(&anv->ioq, a);
	apple_nvme_handle_cq(&anv->ioq, true);
	KUNIT_EXPECT_TRUE(test, apple_nvme_test_stale(a));
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(a), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0UL);

	/*
	 * b fails in the poll that ends the disable, once CC.EN is clear.
	 * Its iod stays with the tag set after it ends, as read below.
	 */
	apple_nvme_test_post(&anv->ioq, b);
	KUNIT_EXPECT_NE(test, apple_nvme_test_reg(anv, APPLE_NVMMU_TCB_INVAL),
			nvme_cid(b));
	apple_nvme_reap_and_cancel(anv, true);
	KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, APPLE_NVMMU_TCB_INVAL),
			iod->cmd.common.command_id);
	KUNIT_EXPECT_TRUE(test, iod->tcb_stale);
	KUNIT_EXPECT_EQ(test, iod->tcb_stale_stops, stops);
	KUNIT_EXPECT_EQ(test, (unsigned int)atomic_read(&anv->stops), stops + 1);
	KUNIT_EXPECT_EQ(test, ctx->ended, all);
	KUNIT_EXPECT_FALSE(test, apple_nvme_has_stale(anv));
}

/*
 * Pre-M4 with a controller that could not be stopped: the cancel leaves the
 * request whose TCB failed in flight, and returns, rather than complete it
 * and wait for it. Resetting ANS is the stop that releases it.
 */
static void apple_nvme_test_no_stop_keeps_in_flight(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme *anv = ctx->anv;
	struct request *a, *c;
	unsigned long ta, tc;

	a = apple_nvme_test_start(test, ctx);
	c = apple_nvme_test_start(test, ctx);
	ta = BIT(a->tag);
	tc = BIT(c->tag);
	apple_nvme_test_set_reg(anv, APPLE_NVMMU_TCB_STAT, 1);
	apple_nvme_test_post(&anv->ioq, a);

	apple_nvme_reap_and_cancel(anv, false);
	KUNIT_EXPECT_TRUE(test, apple_nvme_test_stale(a));
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(a), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, tc);
	KUNIT_EXPECT_TRUE(test, apple_nvme_has_stale(anv));

	/* Another cancel without a stop changes nothing. */
	apple_nvme_cancel_tagsets(anv);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(a), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, tc);

	apple_nvme_reset_fenced(anv);
	KUNIT_EXPECT_EQ(test, ctx->ended, ta | tc);
	KUNIT_EXPECT_FALSE(test, apple_nvme_has_stale(anv));
}

/* A second completion for a request already held does not complete it. */
static void apple_nvme_test_second_cqe_ignored(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t6050_hw);
	struct apple_nvme *anv = ctx->anv;
	struct request *a;
	unsigned long ta;

	a = apple_nvme_test_start(test, ctx);
	ta = BIT(a->tag);
	apple_nvme_test_set_reg(anv, APPLE_NVMMU_TCB_STAT, 1);
	apple_nvme_test_post(&anv->ioq, a);
	apple_nvme_handle_cq(&anv->ioq, true);
	KUNIT_EXPECT_TRUE(test, apple_nvme_test_stale(a));

	apple_nvme_test_set_reg(anv, APPLE_NVMMU_TCB_STAT, 0);
	apple_nvme_test_post(&anv->ioq, a);
	apple_nvme_handle_cq(&anv->ioq, true);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(a), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0UL);

	apple_nvme_reap_and_cancel(anv, true);
	KUNIT_EXPECT_EQ(test, ctx->ended, ta);
}

/*
 * Invalid SGL teardown in apple_nvme_setup_prps() must return allocated PRP
 * blocks to prp_small_pool (npages == 0) or prp_page_pool (npages >= 1) and
 * reset iod->npages to -1 so nothing leaks or double-frees on unwind.
 */
static void apple_nvme_test_bad_sgl_prp_cleanup(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme *anv = ctx->anv;
	struct request *req = apple_nvme_test_start(test, ctx);
	struct apple_nvme_iod *iod = blk_mq_rq_to_pdu(req);
	struct nvme_rw_command cmnd = {};
	struct device *dev;
	void *dummy, *p0, *p1, *a0, *a1;
	dma_addr_t d0, d1, da0, da1;
	blk_status_t ret;

	dev = kunit_device_register(test, "nvme-apple-prp-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(64)), 0);
	anv->dev = dev;

	anv->prp_small_pool = dmam_pool_create("prp list 256", dev, 256, 256, 0);
	KUNIT_ASSERT_NOT_NULL(test, anv->prp_small_pool);
	anv->prp_page_pool = dmam_pool_create("prp list page", dev,
					      NVME_CTRL_PAGE_SIZE,
					      NVME_CTRL_PAGE_SIZE, 0);
	KUNIT_ASSERT_NOT_NULL(test, anv->prp_page_pool);

	iod->sg = kunit_kzalloc(test, apple_nvme_iod_alloc_size(), GFP_KERNEL);
	dummy = kunit_kzalloc(test, NVME_CTRL_PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, iod->sg);
	KUNIT_ASSERT_NOT_NULL(test, dummy);

	/* Small pool (npages == 0): 2 PRP entries needed, short second segment. */
	p0 = dma_pool_alloc(anv->prp_small_pool, GFP_KERNEL, &d0);
	KUNIT_ASSERT_NOT_NULL(test, p0);
	dma_pool_free(anv->prp_small_pool, p0, d0);

	sg_init_table(iod->sg, 2);
	sg_set_buf(&iod->sg[0], dummy, NVME_CTRL_PAGE_SIZE);
	sg_set_buf(&iod->sg[1], dummy, NVME_CTRL_PAGE_SIZE / 2);
	sg_dma_address(&iod->sg[0]) = 0x10000;
	sg_dma_len(&iod->sg[0]) = NVME_CTRL_PAGE_SIZE;
	sg_dma_address(&iod->sg[1]) = 0x20000;
	sg_dma_len(&iod->sg[1]) = NVME_CTRL_PAGE_SIZE / 2;
	iod->nents = 2;
	req->nr_phys_segments = 2;
	req->__data_len = 3 * NVME_CTRL_PAGE_SIZE;

	/* The driver warns about the first bad list only. */
	kunit_warning_suppress(test)
		ret = apple_nvme_setup_prps(anv, req, &cmnd);
	req->nr_phys_segments = 0;
	req->__data_len = 0;
	KUNIT_EXPECT_EQ(test, ret, BLK_STS_IOERR);
	KUNIT_EXPECT_EQ(test, iod->npages, -1);

	a0 = dma_pool_alloc(anv->prp_small_pool, GFP_KERNEL, &da0);
	KUNIT_ASSERT_NOT_NULL(test, a0);
	KUNIT_EXPECT_PTR_EQ(test, a0, p0);
	KUNIT_EXPECT_EQ(test, da0, d0);
	dma_pool_free(anv->prp_small_pool, a0, da0);

	/* Page pool (npages == 1): 33 PRP entries needed, short second segment. */
	p0 = dma_pool_alloc(anv->prp_page_pool, GFP_KERNEL, &d0);
	KUNIT_ASSERT_NOT_NULL(test, p0);
	dma_pool_free(anv->prp_page_pool, p0, d0);

	req->nr_phys_segments = 2;
	req->__data_len = 34 * NVME_CTRL_PAGE_SIZE;

	ret = apple_nvme_setup_prps(anv, req, &cmnd);
	req->nr_phys_segments = 0;
	req->__data_len = 0;
	KUNIT_EXPECT_EQ(test, ret, BLK_STS_IOERR);
	KUNIT_EXPECT_EQ(test, iod->npages, -1);

	a0 = dma_pool_alloc(anv->prp_page_pool, GFP_KERNEL, &da0);
	KUNIT_ASSERT_NOT_NULL(test, a0);
	KUNIT_EXPECT_PTR_EQ(test, a0, p0);
	KUNIT_EXPECT_EQ(test, da0, d0);
	dma_pool_free(anv->prp_page_pool, a0, da0);

	/* Chained page pool (npages == 2): both PRP pages must be freed. */
	p0 = dma_pool_alloc(anv->prp_page_pool, GFP_KERNEL, &d0);
	p1 = dma_pool_alloc(anv->prp_page_pool, GFP_KERNEL, &d1);
	KUNIT_ASSERT_NOT_NULL(test, p0);
	KUNIT_ASSERT_NOT_NULL(test, p1);
	dma_pool_free(anv->prp_page_pool, p1, d1);
	dma_pool_free(anv->prp_page_pool, p0, d0);

	sg_dma_len(&iod->sg[0]) = 513 * NVME_CTRL_PAGE_SIZE;
	req->nr_phys_segments = 2;
	req->__data_len = 515 * NVME_CTRL_PAGE_SIZE;

	ret = apple_nvme_setup_prps(anv, req, &cmnd);
	req->nr_phys_segments = 0;
	req->__data_len = 0;
	KUNIT_EXPECT_EQ(test, ret, BLK_STS_IOERR);
	KUNIT_EXPECT_EQ(test, iod->npages, -1);

	a0 = dma_pool_alloc(anv->prp_page_pool, GFP_KERNEL, &da0);
	a1 = dma_pool_alloc(anv->prp_page_pool, GFP_KERNEL, &da1);
	KUNIT_ASSERT_NOT_NULL(test, a0);
	KUNIT_ASSERT_NOT_NULL(test, a1);
	KUNIT_EXPECT_TRUE(test, (a0 == p0 && a1 == p1) || (a0 == p1 && a1 == p0));
	KUNIT_EXPECT_TRUE(test, (da0 == d0 && da1 == d1) || (da0 == d1 && da1 == d0));
	dma_pool_free(anv->prp_page_pool, a0, da0);
	dma_pool_free(anv->prp_page_pool, a1, da1);

	apple_nvme_reap_and_cancel(anv, true);
}

/*
 * Verify the lockless peek in apple_nvme_poll(): empty queues, disabled queues,
 * and detached/retained/fenced controllers return 0 before touching anv->lock,
 * while live completions (including CQ wrap-around phase flips) are reaped and
 * accounted identically.
 */
static void apple_nvme_test_poll_lockless_peek(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme *anv = ctx->anv;
	struct apple_nvme_queue *ioq = &anv->ioq;
	struct blk_mq_hw_ctx hctx = { .driver_data = ioq };
	DEFINE_IO_COMP_BATCH(iob);
	unsigned int depth = apple_nvme_queue_depth(ioq);
	struct request *req;
	unsigned int i;

	WRITE_ONCE(anv->quarantined, false);
	apple_nvme_enable_queue(ioq);

	/* Empty enabled queue returns 0 without setting polled_cqes. */
	KUNIT_EXPECT_FALSE(test, apple_nvme_cqe_pending(ioq));
	KUNIT_EXPECT_EQ(test, apple_nvme_poll(&hctx, &iob), 0);
	KUNIT_EXPECT_FALSE(test, anv->polled_cqes);
	KUNIT_EXPECT_TRUE(test, rq_list_empty(&iob.req_list));

	/* Pending CQE is ignored when disabled, detached, retained, or fenced. */
	req = apple_nvme_test_start(test, ctx);
	apple_nvme_test_post(ioq, req);
	KUNIT_EXPECT_TRUE(test, apple_nvme_cqe_pending(ioq));

	WRITE_ONCE(ioq->enabled, false);
	KUNIT_EXPECT_EQ(test, apple_nvme_poll(&hctx, &iob), 0);
	apple_nvme_enable_queue(ioq);

	WRITE_ONCE(anv->detached, true);
	KUNIT_EXPECT_EQ(test, apple_nvme_poll(&hctx, &iob), 0);
	WRITE_ONCE(anv->detached, false);

	WRITE_ONCE(anv->quarantined, true);
	KUNIT_EXPECT_EQ(test, apple_nvme_poll(&hctx, &iob), 0);
	WRITE_ONCE(anv->quarantined, false);

	WRITE_ONCE(anv->m5.phase, APPLE_M5_ANS_PREPARED);
	KUNIT_EXPECT_EQ(test, apple_nvme_poll(&hctx, &iob), 0);
	WRITE_ONCE(anv->m5.phase, APPLE_M5_ANS_LIVE);
	KUNIT_EXPECT_FALSE(test, anv->polled_cqes);

	/* Reaping the live completion drains the CQE and sets polled_cqes. */
	KUNIT_EXPECT_EQ(test, apple_nvme_poll(&hctx, &iob), 1);
	apple_nvme_finish_completions(&iob, &(struct rq_list){});
	KUNIT_EXPECT_TRUE(test, anv->polled_cqes);
	/* A single queue shared by several CPUs defers end_io to a softirq. */
	blk_mq_tagset_wait_completed_request(&anv->tagset);
	KUNIT_EXPECT_EQ(test, ctx->ended, BIT(req->tag));
	KUNIT_EXPECT_EQ(test, apple_nvme_cq_head(READ_ONCE(ioq->cq_state)), 1U);
	KUNIT_EXPECT_EQ(test, apple_nvme_cq_phase(READ_ONCE(ioq->cq_state)), 1U);
	KUNIT_EXPECT_FALSE(test, apple_nvme_cqe_pending(ioq));
	KUNIT_EXPECT_EQ(test, apple_nvme_poll(&hctx, &iob), 0);

	/* Advance across full ring wrap-around so cq_phase flips 1 -> 0 cleanly. */
	for (i = 1; i <= depth; i++) {
		u32 before = READ_ONCE(ioq->cq_state);
		u8 expected_phase = i < depth ? 1 : 0;

		KUNIT_ASSERT_EQ(test, apple_nvme_cq_phase(before), expected_phase);
		KUNIT_ASSERT_FALSE(test, apple_nvme_cqe_pending(ioq));
		ctx->ended = 0;
		anv->polled_cqes = false;
		req = apple_nvme_test_start(test, ctx);
		apple_nvme_test_post(ioq, req);
		KUNIT_ASSERT_TRUE(test, apple_nvme_cqe_pending(ioq));
		KUNIT_ASSERT_EQ(test, apple_nvme_poll(&hctx, &iob), 1);
		apple_nvme_finish_completions(&iob, &(struct rq_list){});
		blk_mq_tagset_wait_completed_request(&anv->tagset);
		KUNIT_ASSERT_EQ(test, ctx->ended, BIT(req->tag));
		KUNIT_ASSERT_TRUE(test, anv->polled_cqes);
	}
	KUNIT_EXPECT_EQ(test, apple_nvme_cq_head(READ_ONCE(ioq->cq_state)), 1U);
	KUNIT_EXPECT_EQ(test, apple_nvme_cq_phase(READ_ONCE(ioq->cq_state)), 0U);
	KUNIT_EXPECT_FALSE(test, apple_nvme_cqe_pending(ioq));
	KUNIT_EXPECT_EQ(test, apple_nvme_poll(&hctx, &iob), 0);

	WRITE_ONCE(anv->quarantined, true);
}

struct apple_nvme_late_cqe_test_state {
	struct apple_nvme_late_cqe_ops ops;
	ktime_t now;
	bool lock_seen_held;
	bool lock_state_unknown;
	unsigned int post_iter;
	struct apple_nvme_queue *post_q;
	struct request *post_req;
	unsigned int poll_iter;
	unsigned int disable_iter;
	unsigned int fence_iter;
	struct request *relock_post_req;
	struct blk_mq_hw_ctx *steal_hctx;
	struct io_comp_batch *steal_iob;
	unsigned int steal_roundtrip;
	unsigned int second_post_iter;
	struct request *second_post_req;
	unsigned int timer_armed;
	ktime_t timer_delay;
};

static struct apple_nvme_late_cqe_test_state *
apple_nvme_late_cqe_state(struct apple_nvme *anv)
{
	return container_of(anv->late_cqe_ops,
			    struct apple_nvme_late_cqe_test_state, ops);
}

static ktime_t apple_nvme_test_late_now(struct apple_nvme *anv)
{
	return apple_nvme_late_cqe_state(anv)->now;
}

static void apple_nvme_test_late_delay(struct apple_nvme *anv)
{
	struct apple_nvme_late_cqe_test_state *st =
		apple_nvme_late_cqe_state(anv);
	unsigned int iter = st->ops.wait_iters;

	if (IS_ENABLED(CONFIG_LOCKDEP)) {
		int held = lockdep_is_held(&anv->lock);

		if (held < 0)
			st->lock_state_unknown = true;
		else if (held)
			st->lock_seen_held = true;
	} else if (spin_trylock(&anv->lock)) {
		spin_unlock(&anv->lock);
	} else {
		st->lock_seen_held = true;
	}

	st->now = ktime_add_us(st->now, 1);

	if (st->post_iter && iter == st->post_iter && st->post_req)
		apple_nvme_test_post(st->post_q ?: &anv->ioq, st->post_req);
	if (st->second_post_iter && iter == st->second_post_iter &&
	    st->second_post_req)
		apple_nvme_test_post(&anv->ioq, st->second_post_req);
	if (st->poll_iter && iter == st->poll_iter)
		apple_nvme_mark_polled_cqes(anv);
	if (st->disable_iter && iter == st->disable_iter) {
		apple_nvme_disable_queue(&anv->ioq);
		apple_nvme_disable_queue(&anv->adminq);
	}
	if (st->fence_iter && iter == st->fence_iter)
		WRITE_ONCE(anv->m5.phase, APPLE_M5_ANS_PREPARED);
}

static void apple_nvme_test_late_before_relock(struct apple_nvme *anv)
{
	struct apple_nvme_late_cqe_test_state *st =
		apple_nvme_late_cqe_state(anv);

	if (st->relock_post_req && st->ops.lock_roundtrips == 1)
		apple_nvme_test_post(&anv->ioq, st->relock_post_req);
	if (st->steal_hctx && st->steal_iob &&
	    st->ops.lock_roundtrips == st->steal_roundtrip)
		apple_nvme_poll(st->steal_hctx, st->steal_iob);
}

static void apple_nvme_test_late_arm_timer(struct apple_nvme *anv,
					   ktime_t delay)
{
	struct apple_nvme_late_cqe_test_state *st =
		apple_nvme_late_cqe_state(anv);

	st->timer_armed++;
	st->timer_delay = delay;
}

static void apple_nvme_test_account_irq(struct apple_nvme *anv,
					struct apple_nvme_queue *q,
					struct request *req)
{
	unsigned long flags;

	spin_lock_irqsave(&anv->lock, flags);
	apple_nvme_account_irq_submit(q, req);
	spin_unlock_irqrestore(&anv->lock, flags);
}

/*
 * When a poller already consumed completions (polled_cqes == true) and no
 * interrupt-driven or admin command is in flight (irq_inflight == 0),
 * apple_nvme_irq() claims the interrupt immediately and skips the late wait.
 */
static void apple_nvme_test_irq_polled_idle_skips_late_wait(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme *anv = ctx->anv;
	struct blk_mq_hw_ctx hctx = { .driver_data = &anv->ioq };
	DEFINE_IO_COMP_BATCH(iob);
	struct apple_nvme_late_cqe_test_state st = {
		.ops = {
			.now = apple_nvme_test_late_now,
			.delay = apple_nvme_test_late_delay,
			.before_relock = apple_nvme_test_late_before_relock,
			.arm_timer = apple_nvme_test_late_arm_timer,
		},
	};
	struct request *polled_req;

	WRITE_ONCE(anv->quarantined, false);
	apple_nvme_enable_queue(&anv->ioq);
	anv->late_cqe_ops = &st.ops;

	polled_req = apple_nvme_test_start(test, ctx);
	polled_req->cmd_flags |= REQ_POLLED;
	apple_nvme_test_post(&anv->ioq, polled_req);
	KUNIT_ASSERT_EQ(test, apple_nvme_poll(&hctx, &iob), 1);
	apple_nvme_finish_completions(&iob, &(struct rq_list){});
	KUNIT_ASSERT_EQ(test, ctx->ended, BIT(polled_req->tag));
	KUNIT_ASSERT_TRUE(test, READ_ONCE(anv->polled_cqes));
	KUNIT_ASSERT_EQ(test, READ_ONCE(anv->irq_inflight), 0U);

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_HANDLED);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->polled_cqes));
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, 0U);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 0U);
	KUNIT_EXPECT_EQ(test, st.timer_armed, 0U);

	anv->late_cqe_ops = NULL;
	WRITE_ONCE(anv->quarantined, true);
}

/*
 * Even when polled_cqes is already set (for instance by a timeout reap of an
 * earlier command), apple_nvme_irq() must still run the lockless late-CQE wait
 * whenever irq_inflight > 0 so a late admin or IRQ completion is never
 * stranded, and still claim the interrupt if no late CQE lands in the window.
 */
static void apple_nvme_test_irq_polled_inflight_waits_late_cqe(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme *anv = ctx->anv;
	struct apple_nvme_late_cqe_test_state st;
	struct request *earlier_req, *admin_req;

	WRITE_ONCE(anv->quarantined, false);
	apple_nvme_enable_queue(&anv->ioq);
	apple_nvme_enable_queue(&anv->adminq);

	/*
	 * Reap an earlier I/O command as apple_nvme_timeout() does, setting
	 * the controller-wide polled_cqes flag.
	 */
	earlier_req = apple_nvme_test_start(test, ctx);
	apple_nvme_test_account_irq(anv, &anv->ioq, earlier_req);
	apple_nvme_test_post(&anv->ioq, earlier_req);
	KUNIT_ASSERT_TRUE(test, apple_nvme_handle_cq(&anv->ioq, false));
	blk_mq_tagset_wait_completed_request(&anv->tagset);
	KUNIT_ASSERT_EQ(test, ctx->ended, BIT(earlier_req->tag));
	KUNIT_ASSERT_TRUE(test, READ_ONCE(anv->polled_cqes));
	KUNIT_ASSERT_EQ(test, READ_ONCE(anv->irq_inflight), 0U);

	/*
	 * An admin command is now in flight and its CQE becomes visible at
	 * 8 us. A single IRQ must wait locklessly and complete it cleanly.
	 */
	admin_req = apple_nvme_test_start_admin(test, ctx);
	apple_nvme_test_account_irq(anv, &anv->adminq, admin_req);
	KUNIT_ASSERT_EQ(test, READ_ONCE(anv->irq_inflight), 1U);

	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.post_iter = 8;
	st.post_q = &anv->adminq;
	st.post_req = admin_req;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_HANDLED);
	blk_mq_tagset_wait_completed_request(&anv->admin_tagset);
	KUNIT_EXPECT_EQ(test, ctx->admin_ended, BIT(admin_req->tag));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->polled_cqes));
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->irq_inflight), 0U);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, 8U);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);

	/*
	 * When polled_cqes is set and an admin command stays in flight past
	 * the 100 us window, the wait still runs locklessly with 1 lock
	 * round-trip and apple_nvme_irq() still returns IRQ_HANDLED.
	 */
	ctx->admin_ended = 0;
	admin_req = apple_nvme_test_start_admin(test, ctx);
	apple_nvme_test_account_irq(anv, &anv->adminq, admin_req);
	apple_nvme_mark_polled_cqes(anv);

	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.ops.arm_timer = apple_nvme_test_late_arm_timer;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx->admin_ended, 0UL);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->polled_cqes));
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->irq_inflight), 1U);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, APPLE_NVME_LATE_CQE_US);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);
	KUNIT_EXPECT_EQ(test, st.timer_armed, 1U);
	KUNIT_EXPECT_EQ(test, ktime_to_us(st.timer_delay),
			(s64)APPLE_NVME_LATE_CQE_US);

	/* Complete the remaining admin request cleanly before teardown. */
	apple_nvme_test_post(&anv->adminq, admin_req);
	KUNIT_EXPECT_TRUE(test, apple_nvme_handle_cq(&anv->adminq, false));
	blk_mq_tagset_wait_completed_request(&anv->admin_tagset);
	KUNIT_EXPECT_EQ(test, ctx->admin_ended, BIT(admin_req->tag));
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->irq_inflight), 0U);

	anv->late_cqe_ops = NULL;
	WRITE_ONCE(anv->quarantined, true);
}

/*
 * Verify lockless late-CQE waiting: a CQE arriving after N iterations is
 * reaped with a single lock round-trip while anv->lock stays unlocked across
 * the wait, and poller claim, queue disable, and M5 fencing terminate promptly.
 */
static void apple_nvme_test_late_cqe_lockless_wait(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme *anv = ctx->anv;
	struct apple_nvme_late_cqe_test_state st;
	struct request *req;

	WRITE_ONCE(anv->quarantined, false);
	apple_nvme_enable_queue(&anv->ioq);

	/* Late CQE arrives on iteration 7: caught with 1 lock round-trip. */
	req = apple_nvme_test_start(test, ctx);
	apple_nvme_test_account_irq(anv, &anv->ioq, req);
	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.post_iter = 7;
	st.post_req = req;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_HANDLED);
	blk_mq_tagset_wait_completed_request(&anv->tagset);
	KUNIT_EXPECT_EQ(test, ctx->ended, BIT(req->tag));
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->irq_inflight), 0U);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, 7U);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);

	/* Poller claims CQE on iteration 5 with irq_inflight == 0. */
	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.poll_iter = 5;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_HANDLED);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->polled_cqes));
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, 5U);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);

	/* Queues disabled on iteration 4 abort wait immediately. */
	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.disable_iter = 4;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, 4U);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);
	apple_nvme_enable_queue(&anv->ioq);

	/* M5 sleep fence on iteration 3 aborts wait immediately. */
	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.fence_iter = 3;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, 3U);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);
	WRITE_ONCE(anv->m5.phase, APPLE_M5_ANS_LIVE);

	anv->late_cqe_ops = NULL;
	WRITE_ONCE(anv->quarantined, true);
}

/*
 * Verify empty late-CQE waits, CQE arrival racing with lock reacquisition at
 * timeout expiry, and poller CQE steal while an IRQ command stays in flight.
 */
static void apple_nvme_test_late_cqe_empty_and_relock_race(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme *anv = ctx->anv;
	struct blk_mq_hw_ctx hctx = { .driver_data = &anv->ioq };
	DEFINE_IO_COMP_BATCH(steal_iob);
	struct apple_nvme_late_cqe_test_state st;
	struct request *req, *polled_req, *irq_req;

	WRITE_ONCE(anv->quarantined, false);
	apple_nvme_enable_queue(&anv->ioq);

	/* Full empty wait takes 100 iterations with only 1 lock round-trip. */
	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, APPLE_NVME_LATE_CQE_US);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);

	/* CQE landing after timeout expiry but before relock is not missed. */
	ctx->ended = 0;
	req = apple_nvme_test_start(test, ctx);
	apple_nvme_test_account_irq(anv, &anv->ioq, req);
	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.relock_post_req = req;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_HANDLED);
	blk_mq_tagset_wait_completed_request(&anv->tagset);
	KUNIT_EXPECT_EQ(test, ctx->ended, BIT(req->tag));
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->irq_inflight), 0U);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, APPLE_NVME_LATE_CQE_US);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);

	/*
	 * Poller steals a polled CQE right before relock while an IRQ command
	 * is still in flight: wait continues locklessly and catches the late
	 * IRQ completion on iteration 10.
	 */
	ctx->ended = 0;
	polled_req = apple_nvme_test_start(test, ctx);
	polled_req->cmd_flags |= REQ_POLLED;
	irq_req = apple_nvme_test_start(test, ctx);
	apple_nvme_test_account_irq(anv, &anv->ioq, irq_req);
	KUNIT_ASSERT_EQ(test, READ_ONCE(anv->irq_inflight), 1U);

	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.post_iter = 5;
	st.post_req = polled_req;
	st.steal_hctx = &hctx;
	st.steal_iob = &steal_iob;
	st.steal_roundtrip = 1;
	st.second_post_iter = 10;
	st.second_post_req = irq_req;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_HANDLED);
	apple_nvme_finish_completions(&steal_iob, &(struct rq_list){});
	blk_mq_tagset_wait_completed_request(&anv->tagset);
	KUNIT_EXPECT_EQ(test, ctx->ended,
			BIT(polled_req->tag) | BIT(irq_req->tag));
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->irq_inflight), 0U);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, 10U);
	KUNIT_EXPECT_EQ(test, st.ops.lock_roundtrips, 2U);
	KUNIT_EXPECT_FALSE(test, st.lock_state_unknown);
	KUNIT_EXPECT_FALSE(test, st.lock_seen_held);

	anv->late_cqe_ops = NULL;
	WRITE_ONCE(anv->quarantined, true);
}

/*
 * When polled_cqes is set and only non-admin I/O is in flight (admin_inflight
 * == 0), apple_nvme_irq() claims the interrupt immediately without spinning
 * and arms late_cqe_timer to reap any coalesced late I/O CQE.
 */
static void apple_nvme_test_irq_polled_io_defers_to_timer(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme *anv = ctx->anv;
	struct apple_nvme_late_cqe_test_state st;
	struct request *io_req;
	unsigned long expected_tag;

	WRITE_ONCE(anv->quarantined, false);
	apple_nvme_enable_queue(&anv->ioq);

	io_req = apple_nvme_test_start(test, ctx);
	expected_tag = BIT(io_req->tag);
	apple_nvme_test_account_irq(anv, &anv->ioq, io_req);
	apple_nvme_mark_polled_cqes(anv);
	KUNIT_ASSERT_EQ(test, READ_ONCE(anv->irq_inflight), 1U);
	KUNIT_ASSERT_EQ(test, READ_ONCE(anv->admin_inflight), 0U);

	memset(&st, 0, sizeof(st));
	st.ops.now = apple_nvme_test_late_now;
	st.ops.delay = apple_nvme_test_late_delay;
	st.ops.before_relock = apple_nvme_test_late_before_relock;
	st.ops.arm_timer = apple_nvme_test_late_arm_timer;
	anv->late_cqe_ops = &st.ops;

	KUNIT_EXPECT_EQ(test, apple_nvme_irq(0, anv), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, st.ops.wait_iters, 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->polled_cqes));
	KUNIT_EXPECT_EQ(test, st.timer_armed, 1U);
	KUNIT_EXPECT_EQ(test, ktime_to_us(st.timer_delay),
			(s64)APPLE_NVME_LATE_CQE_US);

	/* Firing the fallback timer reaps the late I/O CQE cleanly. */
	apple_nvme_test_post(&anv->ioq, io_req);
	KUNIT_EXPECT_EQ(test, apple_nvme_late_cqe_timer(&anv->late_cqe_timer),
			HRTIMER_NORESTART);
	/* blk-mq can run end_io in a softirq after the timer returns. */
	if (wait_for_completion_timeout(&ctx->end_io, 5 * HZ))
		KUNIT_EXPECT_EQ(test, ctx->ended, expected_tag);
	else
		KUNIT_FAIL(test, "timed out waiting for I/O completion");
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->irq_inflight), 0U);

	anv->late_cqe_ops = NULL;
	WRITE_ONCE(anv->quarantined, true);
}

static void apple_nvme_test_shutdown_timeout(struct kunit *test)
{
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t6050_hw);
	enum system_states off = SYSTEM_POWER_OFF;
	ktime_t now = ms_to_ktime(1000);

	anv->ctrl.shutdown_timeout = 5;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 0U);
	anv->removing = true;
	anv->final_shutdown_start = now;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, false, off, now), 0U);
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, SYSTEM_RESTART, now), 5000U);
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, SYSTEM_HALT, now), 5000U);

	/* CAP of a J714s. A CAP.TO of 120 s must not use up the 20 s budget. */
	anv->ctrl.cap = 0x20f00100fdULL;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 15000U);
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, ktime_add_ms(now, 4000)),
			11000U);
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, ktime_add_ms(now, 15000)),
			0U);
	anv->ctrl.cap = 255ULL << 24;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 15000U);
	anv->ctrl.cap = 0;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 20000U);

	/* CAP.TO of 5 half-seconds costs three whole seconds in core. */
	anv->ctrl.cap = 5ULL << 24;
	now = ktime_add_ms(now, 500);
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 16500U);
	KUNIT_EXPECT_EQ(test, anv->ctrl.shutdown_timeout, 5U);
	anv->ctrl.shutdown_timeout = 0;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 0U);
	anv->ctrl.shutdown_timeout = 2;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 2000U);
	anv->ctrl.shutdown_timeout = 7;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 7000U);
	anv->ctrl.shutdown_timeout = 40;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 16500U);
	now = ktime_add_ms(now, 16500);
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 0U);
	anv->ctrl.cap = 255ULL << 24;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 0U);

	anv->hw = &apple_nvme_t8152_hw;
	anv->ctrl.shutdown_timeout = 5;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 5000U);
	anv->final_shutdown_start = 0;
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, true, off, now), 5000U);
	KUNIT_EXPECT_EQ(test, apple_nvme_shn_timeout_ms(anv, false, off, now), 0U);
}

struct apple_nvme_test_shn {
	unsigned int checks;
	unsigned int crash_at;
	u32 status;
};

/* Leave the first poll pending, then deliver the firmware response. */
static bool apple_nvme_test_shn_crashed(struct apple_nvme *anv)
{
	struct apple_nvme_test_shn *shn = kunit_get_current_test()->priv;

	if (++shn->checks == 3 && shn->status)
		apple_nvme_test_set_reg(anv, NVME_REG_CSTS, shn->status);
	return shn->checks == shn->crash_at;
}

static struct apple_nvme *apple_nvme_test_shn_init(struct kunit *test,
						   struct apple_nvme_test_shn *shn)
{
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t6050_hw);

	test->priv = shn;
	kunit_activate_static_stub(test, apple_nvme_shn_crashed, apple_nvme_test_shn_crashed);
	anv->ctrl.ops = &nvme_ctrl_ops;
	anv->mmio_nvme = anv->mmio_nvmmu;
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY);
	return anv;
}

static void apple_nvme_test_shn_skip(struct kunit *test)
{
	static const struct {
		u32 cc, csts;
	} cases[] = {
		{ 0, NVME_CSTS_RDY },
		{ NVME_CC_ENABLE, 0 },
		{ NVME_CC_ENABLE, NVME_CSTS_RDY | NVME_CSTS_CFS },
		{ NVME_CC_ENABLE, NVME_CSTS_RDY | NVME_CSTS_SHST_OCCUR },
		{ NVME_CC_ENABLE | NVME_CC_SHN_NORMAL, NVME_CSTS_RDY },
	};
	struct apple_nvme_test_shn shn = { .crash_at = 1 };
	struct apple_nvme *anv = apple_nvme_test_shn_init(test, &shn);
	unsigned int i;

	KUNIT_EXPECT_EQ(test, apple_nvme_send_shn(anv, 0), 0);
	KUNIT_EXPECT_EQ(test, shn.checks, 0U);
	KUNIT_EXPECT_EQ(test, apple_nvme_send_shn(anv, 10), 0);
	KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, NVME_REG_CC), NVME_CC_ENABLE);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		apple_nvme_test_set_reg(anv, NVME_REG_CC, cases[i].cc);
		apple_nvme_test_set_reg(anv, NVME_REG_CSTS, cases[i].csts);
		KUNIT_EXPECT_EQ(test, apple_nvme_send_shn(anv, 10), 0);
		KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, NVME_REG_CC), cases[i].cc);
	}
	KUNIT_EXPECT_EQ(test, shn.checks, ARRAY_SIZE(cases) + 1);
}

static void apple_nvme_test_shn_poll(struct kunit *test)
{
	static const struct {
		u32 status;
		unsigned int crash_at;
		int result;
	} cases[] = {
		{ NVME_CSTS_SHST_CMPLT, 0, 0 },
		{ NVME_CSTS_CFS | NVME_CSTS_SHST_CMPLT, 0, -EIO },
		{ NVME_CSTS_RDY, 3, -EIO },
		{ NVME_CSTS_RDY, 0, -ETIMEDOUT },
	};
	struct apple_nvme_test_shn shn;
	struct apple_nvme *anv = apple_nvme_test_shn_init(test, &shn);
	u32 cc = NVME_CC_ENABLE | NVME_CC_IOSQES;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		shn.checks = 0;
		shn.crash_at = cases[i].crash_at;
		shn.status = cases[i].status;
		apple_nvme_test_set_reg(anv, NVME_REG_CC, cc);
		apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY);
		KUNIT_EXPECT_EQ(test, apple_nvme_send_shn(anv, 100), cases[i].result);
		if (cases[i].result != -ETIMEDOUT)
			KUNIT_EXPECT_EQ(test, shn.checks, 3U);
		KUNIT_EXPECT_EQ(test, anv->ctrl.ctrl_config, cc | NVME_CC_SHN_NORMAL);
		KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, NVME_REG_CC),
				cc | NVME_CC_SHN_NORMAL);

		/* Even a failed notification must allow the normal CC.EN clear. */
		apple_nvme_test_set_reg(anv, NVME_REG_CSTS, 0);
		KUNIT_EXPECT_EQ(test, nvme_disable_ctrl(&anv->ctrl, false), 0);
		KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, NVME_REG_CC), NVME_CC_IOSQES);
	}
}

/* A crash ends the wait for the controller to stop, but doesn't count as a stop. */
static void apple_nvme_test_stop_crashed(struct kunit *test)
{
	struct apple_nvme_test_shn shn = { .crash_at = 1 };
	struct apple_nvme *anv = apple_nvme_test_shn_init(test, &shn);
	ktime_t start;
	s64 ms;

	anv->dev = kunit_device_register(test, "nvme-apple-stop");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, anv->dev);
	anv->ctrl.device = anv->dev;
	anv->ctrl.cap = 12ULL << 24;	/* 6 s */

	/* Crashed before the stop, and during it. */
	for (; shn.crash_at <= 21; shn.crash_at += 20) {
		shn.checks = 0;
		anv->ctrl.ctrl_config = NVME_CC_ENABLE | NVME_CC_IOSQES;
		start = ktime_get();
		KUNIT_EXPECT_NE(test, apple_nvme_stop_ctrl(anv), 0);
		ms = ktime_ms_delta(ktime_get(), start);
		KUNIT_EXPECT_LT(test, ms, 4000);
		KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, NVME_REG_CC), NVME_CC_IOSQES);
	}

	/* Without a crash, the controller gets all of its time. */
	anv->ctrl.cap = 4ULL << 24;	/* 2 s */
	shn.checks = 0;
	shn.crash_at = 0;
	start = ktime_get();
	KUNIT_EXPECT_EQ(test, apple_nvme_stop_ctrl(anv), -ENODEV);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), start), 1900);

	/* Stopped is stopped, crashed or not. */
	shn.checks = 0;
	shn.crash_at = 1;
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, 0);
	KUNIT_EXPECT_EQ(test, apple_nvme_stop_ctrl(anv), 0);
}

/*
 * Every readiness state, and what a probe or reset, a producer that hands ANS over
 * disabled, and a hibernation restore each make of it.
 */
static void apple_nvme_test_readiness(struct kunit *test)
{
	static const struct {
		u32 control, boot, cc, csts;
		enum apple_nvme_readiness state;
	} cases[] = {
#define RUN	APPLE_ANS_COPROC_CPU_CONTROL_RUN
#define BOOT_OK	APPLE_ANS_BOOT_STATUS_OK
		{ 0, BOOT_OK, NVME_CC_ENABLE, NVME_CSTS_RDY, APPLE_NVME_NOT_BOOTED },
		{ (u32)~RUN, BOOT_OK, 0, 0, APPLE_NVME_NOT_BOOTED },
		{ RUN, 0, NVME_CC_ENABLE, NVME_CSTS_RDY, APPLE_NVME_NOT_BOOTED },
		{ RUN, BOOT_OK ^ 1, 0, 0, APPLE_NVME_NOT_BOOTED },
		{ 0, BOOT_OK, 0, NVME_CSTS_CFS, APPLE_NVME_NOT_BOOTED },
		{ RUN, BOOT_OK, 0, NVME_CSTS_CFS, APPLE_NVME_FATAL },
		{ RUN, BOOT_OK, NVME_CC_ENABLE, NVME_CSTS_CFS, APPLE_NVME_FATAL },
		{ RUN, BOOT_OK, NVME_CC_ENABLE, NVME_CSTS_RDY | NVME_CSTS_CFS,
		  APPLE_NVME_FATAL },
		{ RUN, BOOT_OK, NVME_CC_ENABLE, 0, APPLE_NVME_CHANGING },
		{ RUN, BOOT_OK, 0, NVME_CSTS_RDY, APPLE_NVME_CHANGING },
		{ RUN, BOOT_OK, 0, 0, APPLE_NVME_DISABLED },
		{ RUN, BOOT_OK, NVME_CC_ENABLE, NVME_CSTS_RDY, APPLE_NVME_ENABLED },
		/* Bits other than the ones above don't count. */
		{ ~0, BOOT_OK, ~NVME_CC_ENABLE, NVME_CSTS_SHST_CMPLT, APPLE_NVME_DISABLED },
		{ ~0, BOOT_OK, ~0, NVME_CSTS_RDY | NVME_CSTS_SHST_CMPLT, APPLE_NVME_ENABLED },
#undef BOOT_OK
#undef RUN
	};
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t6050_hw);
	__le32 *coproc = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, coproc);
	anv->mmio_nvme = anv->mmio_nvmmu;
	anv->mmio_coproc = (__force void __iomem *)coproc;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		bool disabled = cases[i].state == APPLE_NVME_DISABLED;
		bool enabled = cases[i].state == APPLE_NVME_ENABLED;

		coproc[APPLE_ANS_COPROC_CPU_CONTROL / sizeof(*coproc)] =
			cpu_to_le32(cases[i].control);
		apple_nvme_test_set_reg(anv, APPLE_ANS_BOOT_STATUS, cases[i].boot);
		apple_nvme_test_set_reg(anv, NVME_REG_CC, cases[i].cc);
		apple_nvme_test_set_reg(anv, NVME_REG_CSTS, cases[i].csts);

		KUNIT_EXPECT_EQ_MSG(test, apple_nvme_readiness(anv), cases[i].state,
				    "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, apple_nvme_can_adopt_restored_rtkit(anv), disabled,
				    "case %u", i);

		anv->hw = &apple_nvme_t6050_hw;
		anv->handoff_disabled = false;
		KUNIT_EXPECT_EQ_MSG(test, apple_nvme_can_adopt_rtkit(anv), enabled,
				    "case %u", i);
		anv->handoff_disabled = true;
		KUNIT_EXPECT_EQ_MSG(test, apple_nvme_can_adopt_rtkit(anv), disabled,
				    "case %u", i);

		/* Pre-M4 is never adopted at probe, whatever its state. */
		anv->hw = &apple_nvme_t8103_hw;
		KUNIT_EXPECT_FALSE_MSG(test, apple_nvme_can_adopt_rtkit(anv), "case %u", i);
		anv->handoff_disabled = false;
		KUNIT_EXPECT_FALSE_MSG(test, apple_nvme_can_adopt_rtkit(anv), "case %u", i);
	}
}

struct apple_nvme_test_range {
	phys_addr_t sart_base;
	size_t sart_size;
	/* The SART allows everything, to test the checks behind it. */
	bool sart_any;
	/* Pages that count as nomap. */
	unsigned long nomap_pfn;
	unsigned long nomap_pages;
};

static bool apple_nvme_test_sart_inherited(struct apple_nvme *anv, phys_addr_t paddr,
					   size_t size)
{
	struct apple_nvme_test_range *r = kunit_get_current_test()->priv;

	return r->sart_any ||
	       (paddr >= r->sart_base && size <= r->sart_size &&
		paddr - r->sart_base <= r->sart_size - size);
}

static bool apple_nvme_test_pfn_is_nomap(unsigned long pfn)
{
	struct apple_nvme_test_range *r = kunit_get_current_test()->priv;

	return pfn >= r->nomap_pfn && pfn - r->nomap_pfn < r->nomap_pages;
}

static struct apple_nvme *apple_nvme_test_range_anv(struct kunit *test,
						    struct apple_nvme_test_range *r)
{
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t8140_hw);

	anv->dev = kunit_device_register(test, "nvme-apple-crashlog");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, anv->dev);
	anv->inherited_rtkit = true;
	test->priv = r;
	kunit_activate_static_stub(test, apple_nvme_sart_inherited,
				   apple_nvme_test_sart_inherited);
	return anv;
}

static int apple_nvme_test_range_setup(struct apple_nvme *anv,
				       struct apple_rtkit_shmem *bfr,
				       dma_addr_t iova, size_t size)
{
	*bfr = (struct apple_rtkit_shmem){ .iova = iova, .size = size };
	return apple_nvme_sart_dma_setup(anv, bfr);
}

/* A physical range without memory or devices: it can be mapped, but never read. */
static phys_addr_t apple_nvme_test_free_range(struct kunit *test, size_t size)
{
	phys_addr_t base;

	for (base = BIT_ULL(38); base < BIT_ULL(40); base += SZ_1G) {
		if (region_intersects(base, size, IORESOURCE_MEM, IORES_DESC_NONE) ==
		    REGION_DISJOINT && !pfn_valid(PHYS_PFN(base)))
			return base;
	}
	kunit_skip(test, "no free physical range");
}

/* A nomap crashlog buffer is mapped, without the DMA API, and unmapped again. */
static void apple_nvme_test_crashlog_nomap(struct kunit *test)
{
	phys_addr_t base = apple_nvme_test_free_range(test, 4 * PAGE_SIZE);
	struct apple_nvme_test_range r = {
		.sart_base = base,
		.sart_size = 4 * PAGE_SIZE,
		.nomap_pfn = PHYS_PFN(base),
		.nomap_pages = 2,
	};
	struct apple_nvme *anv = apple_nvme_test_range_anv(test, &r);
	struct apple_rtkit_shmem bfr;

	kunit_activate_static_stub(test, apple_nvme_pfn_is_nomap,
				   apple_nvme_test_pfn_is_nomap);

	/* Need not end on a page boundary. */
	KUNIT_ASSERT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, base, PAGE_SIZE + SZ_1K), 0);
	KUNIT_EXPECT_TRUE(test, is_ioremap_addr(bfr.buffer));
	KUNIT_EXPECT_TRUE(test, bfr.is_mapped);
	KUNIT_EXPECT_FALSE(test, bfr.needs_dma_sync);
	KUNIT_EXPECT_EQ(test, bfr.iova, (dma_addr_t)base);
	apple_nvme_sart_dma_destroy(anv, &bfr);

	/* Only partly nomap, at either end, down to the page a last byte is in. */
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, base, 3 * PAGE_SIZE), -EINVAL);
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, base, 2 * PAGE_SIZE + SZ_1K),
			-EINVAL);
	r.nomap_pfn++;
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, base, 2 * PAGE_SIZE), -EINVAL);
	r.nomap_pfn--;

	/* Outside the inherited SART entry, or partly so. */
	r.sart_size = PAGE_SIZE;
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, base, 2 * PAGE_SIZE), -EINVAL);
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, base + PAGE_SIZE, PAGE_SIZE),
			-EINVAL);

	/* A session this kernel started has no inherited buffers. */
	anv->inherited_rtkit = false;
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, base, PAGE_SIZE), -EINVAL);
}

/* Whatever the SART allows, these are never mapped. */
static void apple_nvme_test_crashlog_refused(struct kunit *test)
{
	struct apple_nvme_test_range r = { .sart_any = true };
	struct apple_nvme *anv = apple_nvme_test_range_anv(test, &r);
	void *ram = kunit_kzalloc(test, 2 * PAGE_SIZE, GFP_KERNEL);
	struct apple_rtkit_shmem bfr;

	KUNIT_ASSERT_NOT_NULL(test, ram);
	/* Memory the kernel allocated. */
	KUNIT_EXPECT_FALSE(test, apple_nvme_pfn_is_nomap(PHYS_PFN(virt_to_phys(ram))));
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, virt_to_phys(ram), PAGE_SIZE),
			-EINVAL);
	/* No memory at all. */
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr,
						    apple_nvme_test_free_range(test, PAGE_SIZE),
						    PAGE_SIZE),
			-EINVAL);

	/* Even if every page passed as nomap: wrapping and empty ranges. */
	r.nomap_pages = ULONG_MAX;
	kunit_activate_static_stub(test, apple_nvme_pfn_is_nomap,
				   apple_nvme_test_pfn_is_nomap);
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, -(dma_addr_t)PAGE_SIZE,
						    2 * PAGE_SIZE),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, SZ_1G, -(size_t)SZ_4K), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_nvme_test_range_setup(anv, &bfr, SZ_1G, 0), -EINVAL);
}

static int apple_nvme_test_find_nomap(struct resource *res, void *data)
{
	struct resource *found = data;

	if (resource_size(res) < 2 * PAGE_SIZE || !pfn_valid(PHYS_PFN(res->start)) ||
	    !apple_nvme_pfn_is_nomap(PHYS_PFN(res->start)))
		return 0;
	*found = *res;
	return 1;
}

/* The same with real nomap memory, where the machine has some. */
static void apple_nvme_test_crashlog_nomap_memory(struct kunit *test)
{
	struct apple_nvme_test_range r = { .sart_any = true };
	struct apple_nvme *anv = apple_nvme_test_range_anv(test, &r);
	struct resource res = {};
	struct apple_rtkit_shmem bfr;
	u8 *copy = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, copy);
	if (walk_iomem_res_desc(IORES_DESC_NONE, IORESOURCE_MEM, 0, -1, &res,
				apple_nvme_test_find_nomap) != 1)
		kunit_skip(test, "no nomap memory");

	KUNIT_ASSERT_EQ(test,
			apple_nvme_test_range_setup(anv, &bfr, res.start, PAGE_SIZE + SZ_1K), 0);
	KUNIT_EXPECT_TRUE(test, is_ioremap_addr(bfr.buffer));
	KUNIT_EXPECT_FALSE(test, bfr.needs_dma_sync);
	memcpy(copy, bfr.buffer, PAGE_SIZE);
	apple_nvme_sart_dma_destroy(anv, &bfr);

	/* It ends where the kernel's own memory begins. */
	if (region_intersects(res.end + 1, PAGE_SIZE, IORESOURCE_SYSTEM_RAM,
			      IORES_DESC_NONE) == REGION_INTERSECTS)
		KUNIT_EXPECT_EQ(test,
				apple_nvme_test_range_setup(anv, &bfr,
							    res.end + 1 - PAGE_SIZE,
							    2 * PAGE_SIZE),
				-EINVAL);
}

struct apple_nvme_test_pd {
	struct dev_pm_domain domain;
	unsigned int detach_calls;
	bool last_power_off;
};

static void apple_nvme_test_pd_detach(struct device *dev, bool power_off)
{
	struct apple_nvme_test_pd *pd =
		container_of(dev->pm_domain, struct apple_nvme_test_pd, domain);

	pd->detach_calls++;
	pd->last_power_off = power_off;
}

static void apple_nvme_test_clear_pm_domain(void *data)
{
	struct device *dev = data;

	dev->pm_domain = NULL;
}

/*
 * apple_nvme_detach_genpd() must tolerate NULL array pointers (e.g., partial
 * allocation failure), skip ERR_PTR slots, clear detached pointers and
 * pd_count so repeated calls are idempotent, and leave retained controllers
 * alone.
 */
static void apple_nvme_test_detach_genpd_null_and_idempotent(struct kunit *test)
{
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t8103_hw);
	struct device *consumer, *pd0;
	struct device *pd_devs[2] = { };
	struct device_link *pd_links[2] = { };
	struct apple_nvme_test_pd test_pd = {
		.domain.detach = apple_nvme_test_pd_detach,
	};

	/* Both arrays NULL with pd_count > 1 must not dereference NULL. */
	anv->pd_count = 2;
	anv->pd_dev = NULL;
	anv->pd_link = NULL;
	apple_nvme_detach_genpd(anv);
	KUNIT_EXPECT_EQ(test, anv->pd_count, 0);

	/* pd_link NULL with ERR_PTR slot in pd_dev must scrub slots safely. */
	pd_devs[0] = ERR_PTR(-EPROBE_DEFER);
	pd_devs[1] = NULL;
	anv->pd_count = 2;
	anv->pd_dev = pd_devs;
	anv->pd_link = NULL;
	apple_nvme_detach_genpd(anv);
	KUNIT_EXPECT_PTR_EQ(test, pd_devs[0], NULL);
	KUNIT_EXPECT_PTR_EQ(test, pd_devs[1], NULL);
	KUNIT_EXPECT_EQ(test, anv->pd_count, 0);

	/* Real device link + pm_domain detach must run once across double detach. */
	consumer = kunit_device_register(test, "nvme-genpd-consumer");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, consumer);
	pd0 = kunit_device_register(test, "nvme-genpd-pd0");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pd0);

	pd0->pm_domain = &test_pd.domain;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_nvme_test_clear_pm_domain,
						  pd0),
			0);

	pd_devs[0] = pd0;
	pd_devs[1] = ERR_PTR(-EPROBE_DEFER);
	pd_links[0] = device_link_add(consumer, pd0, DL_FLAG_STATELESS);
	KUNIT_ASSERT_NOT_NULL(test, pd_links[0]);
	pd_links[1] = NULL;

	anv->pd_count = 2;
	anv->pd_dev = pd_devs;
	anv->pd_link = pd_links;

	/* Retained/quarantined controllers keep their domains attached. */
	WRITE_ONCE(anv->quarantined, true);
	apple_nvme_detach_genpd(anv);
	KUNIT_EXPECT_EQ(test, test_pd.detach_calls, 0U);
	KUNIT_EXPECT_EQ(test, anv->pd_count, 2);
	KUNIT_EXPECT_NOT_NULL(test, pd_links[0]);

	/* Unretained detach cleans once and nulls slots; second call is a no-op. */
	WRITE_ONCE(anv->quarantined, false);
	apple_nvme_detach_genpd(anv);
	KUNIT_EXPECT_EQ(test, test_pd.detach_calls, 1U);
	KUNIT_EXPECT_TRUE(test, test_pd.last_power_off);
	KUNIT_EXPECT_PTR_EQ(test, pd_links[0], NULL);
	KUNIT_EXPECT_PTR_EQ(test, pd_devs[0], NULL);
	KUNIT_EXPECT_PTR_EQ(test, pd_devs[1], NULL);
	KUNIT_EXPECT_EQ(test, anv->pd_count, 0);

	apple_nvme_detach_genpd(anv);
	KUNIT_EXPECT_EQ(test, test_pd.detach_calls, 1U);
}

/*
 * apple_nvme_remove_dead_ctrl_work() must release the driver while still
 * holding the nvme_ctrl reference that keeps anv and anv->dev alive. Putting
 * the controller first frees anv when devres has already dropped its kref,
 * turning device_release_driver(anv->dev) into a slab UAF.
 */
static void apple_nvme_test_remove_dead_ctrl_work_order(struct kunit *test)
{
	struct device *dev;
	struct apple_nvme *anv;
	unsigned int refs_before;
	int ret;

	dev = kunit_device_register(test, "nvme-dead-ctrl");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	refs_before = kref_read(&dev->kobj.kref);

	anv = kzalloc_obj(*anv);
	KUNIT_ASSERT_NOT_NULL(test, anv);
	anv->dev = get_device(dev);
	kref_init(&anv->ref);
	INIT_WORK(&anv->remove_work, apple_nvme_remove_dead_ctrl_work);

	ret = nvme_init_ctrl(&anv->ctrl, anv->dev, &nvme_ctrl_ops, 0);
	if (ret) {
		kref_put(&anv->ref, apple_nvme_release);
		KUNIT_FAIL(test, "nvme_init_ctrl failed: %d", ret);
		return;
	}

	KUNIT_ASSERT_TRUE(test, queue_work(nvme_wq, &anv->remove_work));
	flush_workqueue(nvme_wq);

	/*
	 * anv->ref was 1 (simulating post-devres teardown), so nvme_put_ctrl()
	 * at the end of remove_work must have freed anv and dropped its device
	 * reference without triggering a UAF in device_release_driver().
	 */
	KUNIT_EXPECT_EQ(test, kref_read(&dev->kobj.kref), refs_before);
}

static void apple_nvme_test_inline_crypto_key_size(struct kunit *test)
{
	static const unsigned int sizes[] = {
		32, 63, 64, 65, BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE,
	};
	u8 opaque[BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE] = {};
	struct blk_crypto_key key;
	int i;

	for (i = 0; i < ARRAY_SIZE(sizes); i++) {
		KUNIT_ASSERT_EQ(test, blk_crypto_init_key(&key, opaque, sizes[i],
				BLK_CRYPTO_KEY_TYPE_HW_WRAPPED,
				BLK_ENCRYPTION_MODE_AES_256_XTS, 8, 4096,
				BLK_CRYPTO_CFG_ALLOW_HW), 0);
		kunit_warning_suppress(test) {
			KUNIT_EXPECT_EQ_MSG(test, apple_nvme_crypto_key_supported(&key),
					    sizes[i] == 64, "size %u", sizes[i]);
			KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
		}
	}
}

/* Synthetic bytes only. No controller, SEP or live request is involved. */
static void apple_nvme_test_inline_crypto_tcb(struct kunit *test)
{
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t8103_hw);
	struct apple_nvme_queue *q = &anv->ioq;
	struct apple_nvmmu_tcb tcb = {};
	struct nvme_command sqe = {};
	struct blk_crypto_key key;
	struct bio_crypt_ctx ctx = {
		.bc_key = &key,
		.bc_dun = { 0x0102030405060708ULL },
	};
	const u8 iv[] = { 8, 7, 6, 5, 4, 3, 2, 1 };
	struct apple_nvme_iod *iod;
	struct request *req;
	u8 opaque[64], expected[64] = {};
	int i;

	for (i = 0; i < sizeof(opaque); i++)
		opaque[i] = i + 1;
	KUNIT_ASSERT_EQ(test, blk_crypto_init_key(&key, opaque, sizeof(opaque),
			BLK_CRYPTO_KEY_TYPE_HW_WRAPPED,
			BLK_ENCRYPTION_MODE_AES_256_XTS, 8, 4096,
			BLK_CRYPTO_CFG_ALLOW_HW), 0);

	req = kunit_kzalloc(test, sizeof(*req) + sizeof(*iod), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	iod = blk_mq_rq_to_pdu(req);
	iod->q = q;
	q->tcbs = &tcb;
	q->sqes = &sqe;
	req->crypt_ctx = &ctx;
	iod->cmd.common.opcode = nvme_cmd_write;
	iod->cmd.common.dptr.prp1 = cpu_to_le64(4096);
	memset(tcb._aes_unk, 0xff, sizeof(tcb._aes_unk));
	apple_nvme_fill_tcb(q, req);
	KUNIT_EXPECT_TRUE(test, iod->tcb_aes);
	KUNIT_EXPECT_EQ(test, tcb.dma_flags,
			APPLE_ANS_TCB_AES | APPLE_ANS_TCB_DMA_TO_DEVICE);
	KUNIT_EXPECT_MEMEQ(test, tcb.aes_iv, iv, sizeof(iv));
	memcpy(expected, opaque, 4);
	memcpy(expected + 16, opaque + 16, 48);
	KUNIT_EXPECT_MEMEQ(test, tcb._aes_unk, expected, sizeof(expected));

	apple_nvme_unmap_rq(req);
	KUNIT_EXPECT_FALSE(test, iod->tcb_aes);
	KUNIT_EXPECT_EQ(test, tcb.dma_flags, APPLE_ANS_TCB_DMA_TO_DEVICE);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(tcb.aes_iv, 0, sizeof(tcb.aes_iv)), NULL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(tcb._aes_unk, 0, sizeof(tcb._aes_unk)), NULL);

	/* Reuse the tag for a plain read. */
	req->crypt_ctx = NULL;
	iod->cmd.common.opcode = nvme_cmd_read;
	apple_nvme_fill_tcb(q, req);
	KUNIT_EXPECT_FALSE(test, iod->tcb_aes);
	KUNIT_EXPECT_EQ(test, tcb.dma_flags, APPLE_ANS_TCB_DMA_FROM_DEVICE);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(tcb.aes_iv, 0, sizeof(tcb.aes_iv)), NULL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(tcb._aes_unk, 0, sizeof(tcb._aes_unk)), NULL);
}

/*
 * Two disables with no reset in between, as when a request times out on a
 * controller that died: the one unfreeze of the reset lets I/O in again.
 */
static void apple_nvme_test_freeze_once(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct nvme_ctrl *ctrl = &ctx->anv->ctrl;
	struct nvme_ns *ns = kunit_kzalloc(test, sizeof(*ns), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ns);
	KUNIT_ASSERT_EQ(test, init_srcu_struct(&ctrl->srcu), 0);
	INIT_LIST_HEAD(&ctrl->namespaces);
	ns->queue = ctx->q;
	list_add_tail_rcu(&ns->list, &ctrl->namespaces);

	WRITE_ONCE(ctrl->state, NVME_CTRL_LIVE);
	apple_nvme_start_freeze(ctx->anv);
	WRITE_ONCE(ctrl->state, NVME_CTRL_RESETTING);
	apple_nvme_start_freeze(ctx->anv);
	KUNIT_EXPECT_EQ(test, ctx->q->mq_freeze_depth, 1);

	nvme_unfreeze(ctrl);
	KUNIT_EXPECT_EQ(test, ctx->q->mq_freeze_depth, 0);
	/* Let the queue go away even if the count was wrong. */
	while (ctx->q->mq_freeze_depth)
		blk_mq_unfreeze_queue_non_owner(ctx->q);

	list_del_rcu(&ns->list);
	cleanup_srcu_struct(&ctrl->srcu);
}

struct apple_nvme_test_sleep {
	struct apple_nvme anv;
	enum nvme_ctrl_state end_state;
	bool reset_done;
	bool stopped;
	bool stopped_early;
};

static void apple_nvme_test_slow_reset(struct work_struct *work)
{
	struct apple_nvme_test_sleep *s =
		container_of(work, struct apple_nvme_test_sleep, anv.ctrl.reset_work);

	msleep(100);
	WRITE_ONCE(s->anv.ctrl.state, s->end_state);
	WRITE_ONCE(s->reset_done, true);
}

static void apple_nvme_test_no_scan(struct work_struct *work)
{
}

/* Ends the suspend here: the rest of it needs the coprocessor. */
static int apple_nvme_test_sleep_disable(struct apple_nvme *anv, bool shutdown)
{
	struct apple_nvme_test_sleep *s =
		container_of(anv, struct apple_nvme_test_sleep, anv);

	s->stopped = true;
	s->stopped_early = !READ_ONCE(s->reset_done);
	return -EIO;
}

/*
 * Pre-M4: a sleep right after a wake lets the reset of that wake finish
 * before it stops the controller, and is refused if the reset left it down.
 */
static void apple_nvme_test_suspend_waits_for_reset(struct kunit *test)
{
	struct apple_nvme_test_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct device *dev = kunit_device_register(test, "nvme-apple-sleep");

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	s->anv.hw = &apple_nvme_t8103_hw;
	s->anv.dev = dev;
	spin_lock_init(&s->anv.ctrl.lock);
	init_waitqueue_head(&s->anv.ctrl.state_wq);
	dev_set_drvdata(dev, &s->anv);
	INIT_WORK(&s->anv.recovery_work, apple_nvme_test_no_scan);
	INIT_WORK(&s->anv.ctrl.reset_work, apple_nvme_test_slow_reset);
	INIT_WORK(&s->anv.ctrl.scan_work, apple_nvme_test_no_scan);
	kunit_activate_static_stub(test, apple_nvme_disable, apple_nvme_test_sleep_disable);

	s->end_state = NVME_CTRL_LIVE;
	WRITE_ONCE(s->anv.ctrl.state, NVME_CTRL_RESETTING);
	queue_work(system_dfl_wq, &s->anv.ctrl.reset_work);
	KUNIT_EXPECT_EQ(test, apple_nvme_suspend(dev), -EIO);
	KUNIT_EXPECT_TRUE(test, s->stopped);
	KUNIT_EXPECT_FALSE(test, s->stopped_early);
	KUNIT_EXPECT_EQ(test, nvme_ctrl_state(&s->anv.ctrl), NVME_CTRL_RESETTING);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(s->anv.suspended));
	flush_work(&s->anv.ctrl.reset_work);

	s->stopped = false;
	s->end_state = NVME_CTRL_CONNECTING;
	queue_work(system_dfl_wq, &s->anv.ctrl.reset_work);
	KUNIT_EXPECT_EQ(test, apple_nvme_suspend(dev), -EBUSY);
	KUNIT_EXPECT_FALSE(test, s->stopped);
	flush_work(&s->anv.ctrl.reset_work);
}

static struct apple_nvme_test_ctx *apple_nvme_test_scan_ctx;

/* As nvme_start_ctrl() does at the end of a reset. */
static void apple_nvme_test_reset_then_scan(struct work_struct *work)
{
	struct nvme_ctrl *ctrl = container_of(work, struct nvme_ctrl, reset_work);

	WRITE_ONCE(ctrl->state, NVME_CTRL_LIVE);
	queue_work(system_dfl_wq, &ctrl->scan_work);
}

/* One Identify of the scan, which the controller answers after 100 ms. */
static void apple_nvme_test_scan(struct work_struct *work)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_scan_ctx;
	struct request *req;

	req = blk_mq_alloc_request(ctx->admin_q, REQ_OP_DRV_IN, BLK_MQ_REQ_NOWAIT);
	if (IS_ERR(req))
		return;
	req->rq_flags |= RQF_QUIET;
	req->cmd_flags |= REQ_FAILFAST_DRIVER;
	req->end_io = apple_nvme_test_end_io;
	req->end_io_data = ctx;
	nvme_req(req)->cmd->common.command_id = nvme_cid(req);
	blk_mq_start_request(req);
	msleep(100);
	apple_nvme_test_post(&ctx->anv->adminq, req);
	apple_nvme_handle_cq(&ctx->anv->adminq, false);
	wait_for_completion_timeout(&ctx->end_io, HZ);
}

static bool apple_nvme_test_sleep_wanted(struct apple_nvme *anv)
{
	return true;
}

/*
 * M4 and later: a deep sleep right after a wake. The scan that the wake's reset
 * started has an admin command in flight, and no reset cancels it after the
 * sleep, so it has to end before the queues stop.
 */
static void apple_nvme_test_suspend_waits_for_scan(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8142_hw);
	struct device *dev = kunit_device_register(test, "nvme-apple-scan");
	void *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	struct apple_nvme *anv = ctx->anv;
	struct nvme_ctrl *ctrl = &anv->ctrl;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, init_srcu_struct(&ctrl->srcu), 0);
	INIT_LIST_HEAD(&ctrl->namespaces);
	spin_lock_init(&ctrl->lock);
	init_waitqueue_head(&ctrl->state_wq);
	mutex_init(&anv->disable_lock);
	ctrl->admin_q = ctx->admin_q;
	ctrl->device = dev;
	ctrl->io_timeout = NVME_IO_TIMEOUT;
	anv->dev = dev;
	anv->quarantined = false;
	/* The controller has taken the shutdown notification at once. */
	anv->mmio_nvme = (__force void __iomem *)regs;
	writel(NVME_CSTS_SHST_CMPLT, anv->mmio_nvme + NVME_REG_CSTS);
	apple_nvme_enable_queue(&anv->adminq);
	apple_nvme_enable_queue(&anv->ioq);
	dev_set_drvdata(dev, anv);
	INIT_WORK(&anv->recovery_work, apple_nvme_test_no_scan);
	INIT_WORK(&ctrl->reset_work, apple_nvme_test_reset_then_scan);
	INIT_WORK(&ctrl->scan_work, apple_nvme_test_scan);
	apple_nvme_test_scan_ctx = ctx;
	kunit_activate_static_stub(test, apple_nvme_sleep_wanted, apple_nvme_test_sleep_wanted);

	WRITE_ONCE(ctrl->state, NVME_CTRL_RESETTING);
	queue_work(system_dfl_wq, &ctrl->reset_work);
	KUNIT_EXPECT_EQ(test, apple_nvme_suspend(dev), 0);
	KUNIT_EXPECT_TRUE(test, anv->sleep_stop);
	KUNIT_EXPECT_FALSE(test, apple_nvme_queue_enabled(&anv->adminq));
	KUNIT_EXPECT_NE_MSG(test, ctx->admin_ended, 0,
			    "the scan's command was in flight when the queues stopped");
	flush_work(&ctrl->reset_work);
	flush_work(&ctrl->scan_work);
	KUNIT_EXPECT_NE_MSG(test, ctx->admin_ended, 0, "the scan's command never ended");

	nvme_unfreeze(ctrl);
	nvme_unquiesce_io_queues(ctrl);
	nvme_unquiesce_admin_queue(ctrl);
	cleanup_srcu_struct(&ctrl->srcu);
}

static bool apple_nvme_test_ans_on;

static int apple_nvme_test_disable_ok(struct apple_nvme *anv, bool shutdown)
{
	return 0;
}

static bool apple_nvme_test_ans_running(struct apple_nvme *anv)
{
	return apple_nvme_test_ans_on;
}

/* ANS acknowledges the first half of the shutdown and then nothing. */
static int apple_nvme_test_shutdown_fails(struct apple_nvme *anv)
{
	apple_nvme_test_ans_on = false;
	return -ETIME;
}

/*
 * Pre-M4: no resume follows a sleep that this driver refused, so the suspend
 * itself has to bring the controller back that it stopped.
 */
static void apple_nvme_test_refused_sleep_restarts(struct kunit *test)
{
	struct apple_nvme_test_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct device *dev = kunit_device_register(test, "nvme-apple-refused");
	void *coproc = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_NULL(test, coproc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	s->anv.hw = &apple_nvme_t8103_hw;
	s->anv.dev = dev;
	s->anv.mmio_coproc = (__force void __iomem *)coproc;
	s->anv.ctrl.device = dev;
	spin_lock_init(&s->anv.ctrl.lock);
	init_waitqueue_head(&s->anv.ctrl.state_wq);
	dev_set_drvdata(dev, &s->anv);
	INIT_WORK(&s->anv.recovery_work, apple_nvme_test_no_scan);
	INIT_WORK(&s->anv.ctrl.reset_work, apple_nvme_test_slow_reset);
	INIT_WORK(&s->anv.ctrl.scan_work, apple_nvme_test_no_scan);
	WRITE_ONCE(s->anv.ctrl.state, NVME_CTRL_LIVE);
	s->end_state = NVME_CTRL_LIVE;
	apple_nvme_test_ans_on = true;
	kunit_activate_static_stub(test, apple_nvme_disable, apple_nvme_test_disable_ok);
	kunit_activate_static_stub(test, apple_nvme_ans_running, apple_nvme_test_ans_running);
	kunit_activate_static_stub(test, apple_nvme_rtkit_shutdown,
				   apple_nvme_test_shutdown_fails);

	KUNIT_EXPECT_EQ(test, apple_nvme_suspend(dev), -ETIME);
	flush_work(&s->anv.ctrl.reset_work);
	KUNIT_EXPECT_TRUE(test, s->reset_done);
	KUNIT_EXPECT_FALSE(test, s->anv.fw_sleep_restart);
}

struct apple_nvme_test_remove {
	struct work_struct work;
	struct completion done;
	struct apple_nvme *anv;
};

static void apple_nvme_test_remove_work(struct work_struct *work)
{
	struct apple_nvme_test_remove *r =
		container_of(work, struct apple_nvme_test_remove, work);

	apple_nvme_remove_ioq(r->anv, false);
	complete(&r->done);
}

/*
 * The disable after an admin timeout runs while the command that timed out
 * still has its tag: it must not wait for a tag to delete the I/O queues.
 */
static void apple_nvme_test_remove_ioq_no_tag(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme_test_remove *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, r);
	ctx->anv->ctrl.admin_q = ctx->admin_q;
	for (i = 0; i < ctx->anv->admin_tagset.queue_depth; i++)
		apple_nvme_test_start_admin(test, ctx);

	r->anv = ctx->anv;
	init_completion(&r->done);
	INIT_WORK(&r->work, apple_nvme_test_remove_work);
	queue_work(system_dfl_wq, &r->work);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&r->done, 2 * HZ), 0);

	/* Free the tags, so that the work ends even if it did wait. */
	apple_nvme_test_release_all(ctx->anv);
	flush_work(&r->work);
}

struct apple_nvme_test_m5_freeze {
	struct work_struct work;
	struct apple_nvme *anv;
	int depth_before;
	int depth_after;
};

static void apple_nvme_test_m5_freeze_work(struct work_struct *work)
{
	struct apple_nvme_test_m5_freeze *f =
		container_of(work, struct apple_nvme_test_m5_freeze, work);

	f->depth_before = lockdep_depth(current);
	apple_nvme_m5_freeze_admin(f->anv);
	f->depth_after = lockdep_depth(current);
}

/*
 * M5 suspend freezes admin_q inside an async PM workqueue and resume unfreezes
 * it from another task. Freezing without an owner avoids leaking lockdep's
 * queue usage lock out of the workqueue worker.
 */
static void apple_nvme_test_m5_admin_freeze_non_owner(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct apple_nvme_test_m5_freeze *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, f);
	ctx->anv->ctrl.admin_q = ctx->admin_q;
	f->anv = ctx->anv;
	INIT_WORK(&f->work, apple_nvme_test_m5_freeze_work);

	queue_work(system_dfl_wq, &f->work);
	flush_work(&f->work);

	KUNIT_EXPECT_EQ(test, f->depth_after, f->depth_before);
	KUNIT_EXPECT_EQ(test, ctx->admin_q->mq_freeze_depth, 1);
#ifdef CONFIG_LOCKDEP
	KUNIT_EXPECT_NE(test, debug_locks, 0);
#endif

	apple_nvme_m5_unfreeze_admin(ctx->anv);
	KUNIT_EXPECT_EQ(test, ctx->admin_q->mq_freeze_depth, 0);
#ifdef CONFIG_LOCKDEP
	KUNIT_EXPECT_NE(test, debug_locks, 0);
#endif
}

struct apple_nvme_test_m5_prepare_state {
	unsigned int media_calls;
	bool lock_held_in_media;
	enum apple_nvme_m5_phase phase_in_media;
	bool suspended_in_media;
	bool freeze_during_media;
	int media_ret;
};

static struct apple_nvme_test_m5_prepare_state *apple_nvme_test_m5_prep;

static bool apple_nvme_test_m5_managed_true(void)
{
	return true;
}

static bool apple_nvme_test_m5_rtkit_true(struct apple_nvme *anv)
{
	return true;
}

static int apple_nvme_test_m5_check_media_stub(struct apple_nvme *anv,
					       bool resume)
{
	struct apple_nvme_test_m5_prepare_state *st = apple_nvme_test_m5_prep;

	st->media_calls++;
	st->lock_held_in_media = mutex_is_locked(&anv->disable_lock);
	st->phase_in_media = READ_ONCE(anv->m5.phase);
	st->suspended_in_media = READ_ONCE(anv->suspended);
	if (st->freeze_during_media) {
		anv->m5.resume_digest_valid = true;
		set_bit(NVME_CTRL_FROZEN, &anv->ctrl.flags);
	}
	return st->media_ret;
}

static void apple_nvme_test_m5_noop_work(struct work_struct *work)
{
}

/*
 * Managed M5 prepare must verify disable_lock and controller health/freeze
 * state before calling blocking media I/O or reinitializing rebuild_done,
 * release disable_lock during the media read, and revalidate under
 * disable_lock afterwards.
 */
static void apple_nvme_test_m5_prepare_checks_before_media(struct kunit *test)
{
	struct resource regs[] = {
		{
			.start = 0,
			.end = SZ_64K - 1,
			.name = "nvme",
			.flags = IORESOURCE_MEM | IORESOURCE_MEM_NONPOSTED,
		},
		{
			.start = SZ_1M,
			.end = SZ_1M + SZ_16K - 1,
			.name = "ans",
			.flags = IORESOURCE_MEM | IORESOURCE_MEM_NONPOSTED,
		},
		{
			.start = SZ_2M,
			.end = SZ_2M + SZ_256K - 1,
			.name = "nvmmu",
			.flags = IORESOURCE_MEM | IORESOURCE_MEM_NONPOSTED,
		},
	};
	struct platform_device pdev = {
		.resource = regs,
		.num_resources = ARRAY_SIZE(regs),
	};
	struct apple_nvme *anv = apple_nvme_test_anv(test, &apple_nvme_t6050_hw);
	struct apple_nvme_test_m5_prepare_state st = {};

	anv->dev = &pdev.dev;
	anv->lsq_in_nvmmu = true;
	anv->sart = (struct apple_sart *)1;
	anv->ctrl.quirks = NVME_QUIRK_NO_FUA;
	anv->owns_rtkit = true;
	mutex_init(&anv->disable_lock);
	spin_lock_init(&anv->event_lock);
	INIT_WORK(&anv->ctrl.reset_work, apple_nvme_test_m5_noop_work);
	INIT_WORK(&anv->ctrl.scan_work, apple_nvme_test_m5_noop_work);
	INIT_WORK(&anv->recovery_work, apple_nvme_test_m5_noop_work);
	INIT_DELAYED_WORK(&anv->flush_dwork, apple_nvme_test_m5_noop_work);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_LIVE);
	WRITE_ONCE(anv->m5.phase, APPLE_M5_ANS_LIVE);
	init_completion(&anv->m5.rebuild_done);
	complete(&anv->m5.rebuild_done);

	apple_nvme_test_m5_prep = &st;
	kunit_activate_static_stub(test, apple_nvme_m5_managed_ans,
				   apple_nvme_test_m5_managed_true);
	kunit_activate_static_stub(test, apple_nvme_m5_rtkit_running,
				   apple_nvme_test_m5_rtkit_true);
	kunit_activate_static_stub(test, apple_nvme_m5_check_media,
				   apple_nvme_test_m5_check_media_stub);

	/* Contended disable_lock rejects before media I/O or init_completion. */
	mutex_lock(&anv->disable_lock);
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_prepare(anv), -EBUSY);
	mutex_unlock(&anv->disable_lock);
	KUNIT_EXPECT_EQ(test, st.media_calls, 0U);
	KUNIT_EXPECT_TRUE(test, completion_done(&anv->m5.rebuild_done));

	/* Frozen controller rejects before media I/O or init_completion. */
	set_bit(NVME_CTRL_FROZEN, &anv->ctrl.flags);
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_prepare(anv), -EBUSY);
	clear_bit(NVME_CTRL_FROZEN, &anv->ctrl.flags);
	KUNIT_EXPECT_EQ(test, st.media_calls, 0U);
	KUNIT_EXPECT_TRUE(test, completion_done(&anv->m5.rebuild_done));

	/* Non-LIVE controller state rejects before media I/O or init_completion. */
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_RESETTING);
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_prepare(anv), -EBUSY);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_LIVE);
	KUNIT_EXPECT_EQ(test, st.media_calls, 0U);
	KUNIT_EXPECT_TRUE(test, completion_done(&anv->m5.rebuild_done));

	/* Quarantined, removing, or recovery-pending rejects before media I/O. */
	WRITE_ONCE(anv->quarantined, true);
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_prepare(anv), -EBUSY);
	WRITE_ONCE(anv->quarantined, false);
	WRITE_ONCE(anv->removing, true);
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_prepare(anv), -EBUSY);
	WRITE_ONCE(anv->removing, false);
	set_bit(APPLE_NVME_RECOVERY_PENDING, &anv->recovery_flags);
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_prepare(anv), -EBUSY);
	clear_bit(APPLE_NVME_RECOVERY_PENDING, &anv->recovery_flags);
	KUNIT_EXPECT_EQ(test, st.media_calls, 0U);
	KUNIT_EXPECT_TRUE(test, completion_done(&anv->m5.rebuild_done));

	/* Media read runs unlocked and leaves phase LIVE on failure. */
	st.media_ret = -EIO;
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_prepare(anv), -EIO);
	KUNIT_EXPECT_EQ(test, st.media_calls, 1U);
	KUNIT_EXPECT_FALSE(test, st.lock_held_in_media);
	KUNIT_EXPECT_EQ(test, st.phase_in_media, APPLE_M5_ANS_LIVE);
	KUNIT_EXPECT_FALSE(test, st.suspended_in_media);
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->m5.phase), APPLE_M5_ANS_LIVE);
	KUNIT_EXPECT_TRUE(test, completion_done(&anv->m5.rebuild_done));

	/* Concurrent freeze during media read is caught on re-check. */
	st.media_ret = 0;
	st.freeze_during_media = true;
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_prepare(anv), -EBUSY);
	clear_bit(NVME_CTRL_FROZEN, &anv->ctrl.flags);
	KUNIT_EXPECT_EQ(test, st.media_calls, 2U);
	KUNIT_EXPECT_FALSE(test, anv->m5.resume_digest_valid);
	KUNIT_EXPECT_EQ(test, READ_ONCE(anv->m5.phase), APPLE_M5_ANS_LIVE);
	KUNIT_EXPECT_TRUE(test, completion_done(&anv->m5.rebuild_done));

	apple_nvme_test_m5_prep = NULL;
}

struct apple_nvme_test_m5_media_state {
	struct apple_nvme *anv;
	struct gendisk *disk;
	struct work_struct sync_work;
	struct completion sync_done;
	struct block_device *bdev_seen;
	unsigned int calls;
	unsigned int disk_refs_in_bio;
	bool srcu_held_in_bio;
	bool sync_completed;
	u8 fill_byte;
	int ret;
};

static struct apple_nvme_test_m5_media_state *apple_nvme_test_m5_media;

static void apple_nvme_test_m5_srcu_sync_work(struct work_struct *work)
{
	struct apple_nvme_test_m5_media_state *st =
		container_of(work, struct apple_nvme_test_m5_media_state, sync_work);

	synchronize_srcu(&st->anv->ctrl.srcu);
	complete(&st->sync_done);
}

static int apple_nvme_test_m5_read_media_stub(struct block_device *bdev,
					      struct page *page)
{
	struct apple_nvme_test_m5_media_state *st = apple_nvme_test_m5_media;

	st->calls++;
	st->bdev_seen = bdev;
	st->disk_refs_in_bio = kref_read(&disk_to_dev(st->disk)->kobj.kref);
#ifdef CONFIG_DEBUG_LOCK_ALLOC
	st->srcu_held_in_bio = debug_lockdep_rcu_enabled() &&
			       srcu_read_lock_held(&st->anv->ctrl.srcu);
#endif
	reinit_completion(&st->sync_done);
	queue_work(system_dfl_wq, &st->sync_work);
	st->sync_completed = !!wait_for_completion_timeout(&st->sync_done, 2 * HZ);

	memset(page_address(page), st->fill_byte, PAGE_SIZE);
	return st->ret;
}

static void apple_nvme_test_put_disk(void *disk)
{
	put_disk(disk);
}

/*
 * apple_nvme_m5_check_media() must drop ctrl.srcu before blocking on media I/O
 * while holding a disk reference across the bio so concurrent namespace
 * removal cannot deadlock on synchronize_srcu() or free the disk.
 */
static void apple_nvme_test_m5_check_media_drops_srcu(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t6050_hw);
	struct apple_nvme *anv = ctx->anv;
	struct nvme_ns_head *head = kunit_kzalloc(test, sizeof(*head), GFP_KERNEL);
	struct nvme_ns *ns = kunit_kzalloc(test, sizeof(*ns), GFP_KERNEL);
	struct apple_nvme_test_m5_media_state *st =
		kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	struct gendisk *disk;
	unsigned int ref_before;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, head);
	KUNIT_ASSERT_NOT_NULL(test, ns);
	KUNIT_ASSERT_NOT_NULL(test, st);
	KUNIT_ASSERT_EQ(test, init_srcu_struct(&anv->ctrl.srcu), 0);
	INIT_LIST_HEAD(&anv->ctrl.namespaces);

	disk = blk_mq_alloc_disk(&anv->tagset, NULL, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(disk));
	ret = kunit_add_action_or_reset(test, apple_nvme_test_put_disk, disk);
	KUNIT_ASSERT_EQ(test, ret, 0);

	head->ns_id = apple_nvme_t6050_sleep_policy.flush_nsid;
	ns->head = head;
	ns->disk = disk;
	ns->queue = disk->queue;
	set_bit(NVME_NS_READY, &ns->flags);
	list_add_tail_rcu(&ns->list, &anv->ctrl.namespaces);

	st->anv = anv;
	st->disk = disk;
	init_completion(&st->sync_done);
	INIT_WORK(&st->sync_work, apple_nvme_test_m5_srcu_sync_work);
	apple_nvme_test_m5_media = st;
	kunit_activate_static_stub(test, apple_nvme_m5_read_media_page,
				   apple_nvme_test_m5_read_media_stub);

	ref_before = kref_read(&disk_to_dev(disk)->kobj.kref);
	st->fill_byte = 0x5a;
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_check_media(anv, false), 0);
	flush_work(&st->sync_work);
	KUNIT_EXPECT_EQ(test, st->calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, st->bdev_seen, disk->part0);
	KUNIT_EXPECT_EQ(test, st->disk_refs_in_bio, ref_before + 1);
	KUNIT_EXPECT_FALSE(test, st->srcu_held_in_bio);
	KUNIT_EXPECT_TRUE(test, st->sync_completed);
	KUNIT_EXPECT_EQ(test, kref_read(&disk_to_dev(disk)->kobj.kref), ref_before);
	KUNIT_EXPECT_TRUE(test, anv->m5.resume_digest_valid);

	/* Matching resume media verifies cleanly and consumes the digest. */
	st->sync_completed = false;
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_check_media(anv, true), 0);
	flush_work(&st->sync_work);
	KUNIT_EXPECT_TRUE(test, st->sync_completed);
	KUNIT_EXPECT_FALSE(test, anv->m5.resume_digest_valid);
	KUNIT_EXPECT_EQ(test, kref_read(&disk_to_dev(disk)->kobj.kref), ref_before);

	/* Mismatched resume media returns -EILSEQ and drops the disk ref. */
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_check_media(anv, false), 0);
	flush_work(&st->sync_work);
	st->fill_byte = 0xa5;
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_check_media(anv, true), -EILSEQ);
	flush_work(&st->sync_work);
	KUNIT_EXPECT_FALSE(test, anv->m5.resume_digest_valid);
	KUNIT_EXPECT_EQ(test, kref_read(&disk_to_dev(disk)->kobj.kref), ref_before);

	/* Dead disks are skipped without issuing media I/O. */
	set_bit(GD_DEAD, &disk->state);
	KUNIT_EXPECT_EQ(test, apple_nvme_m5_check_media(anv, false), -ENOENT);
	clear_bit(GD_DEAD, &disk->state);
	KUNIT_EXPECT_EQ(test, st->calls, 4U);

	apple_nvme_test_m5_media = NULL;
	list_del_rcu(&ns->list);
	cleanup_srcu_struct(&anv->ctrl.srcu);
}

struct apple_nvme_test_quarantine_state {
	unsigned int calls;
	int last_error;
	bool lock_held;
};

static struct apple_nvme_test_quarantine_state *apple_nvme_test_qstate;

static void apple_nvme_test_quarantine_stub(struct apple_nvme *anv, int error)
{
	struct apple_nvme_test_quarantine_state *qs = apple_nvme_test_qstate;

	if (qs) {
		qs->calls++;
		qs->last_error = error;
		qs->lock_held = mutex_is_locked(&anv->disable_lock);
	}
	WRITE_ONCE(anv->quarantined, true);
}

static bool apple_nvme_test_not_crashed(struct apple_nvme *anv)
{
	return false;
}

static int apple_nvme_test_clear_rdy_write32(struct nvme_ctrl *ctrl, u32 off,
					     u32 val)
{
	struct apple_nvme *anv = ctrl_to_apple_nvme(ctrl);

	writel(val, anv->mmio_nvme + off);
	if (off == NVME_REG_CC && !(val & NVME_CC_ENABLE))
		writel(0, anv->mmio_nvme + NVME_REG_CSTS);
	return 0;
}

static const struct nvme_ctrl_ops apple_nvme_test_stopping_ops = {
	.name = "apple-nvme-test",
	.reg_read32 = apple_nvme_reg_read32,
	.reg_write32 = apple_nvme_test_clear_rdy_write32,
	.reg_read64 = apple_nvme_reg_read64,
};

/*
 * Pre-M4 non-LIVE timeouts must fence DMA by clearing CC.EN and waiting for
 * CSTS.RDY == 0 before completing a request; if the controller refuses to
 * stop, DMA-bearing requests stay in flight and CONNECTING/DELETING
 * controllers are quarantined. RESETTING I/O timeouts defer to the owning
 * disable, while dataless admin commands can still unblock remove_ioq().
 */
static void apple_nvme_test_pre_m4_timeout_fences_dma(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct device *dev = kunit_device_register(test, "nvme-pre-m4-to");
	struct apple_nvme_test_quarantine_state qs = {};
	struct apple_nvme *anv = ctx->anv;
	struct request *req, *io_req, *adm_dma, *adm_nodma;
	struct apple_nvme_iod *iod;
	unsigned int stops;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, init_srcu_struct(&anv->ctrl.srcu), 0);
	INIT_LIST_HEAD(&anv->ctrl.namespaces);
	anv->dev = dev;
	anv->mmio_nvme = anv->mmio_nvmmu;
	anv->ctrl.ops = &nvme_ctrl_ops;
	anv->ctrl.admin_q = ctx->admin_q;
	anv->ctrl.cap = 0;
	anv->ctrl.ctrl_config = NVME_CC_ENABLE;
	mutex_init(&anv->disable_lock);
	spin_lock_init(&anv->ctrl.lock);
	init_waitqueue_head(&anv->ctrl.state_wq);
	WRITE_ONCE(anv->quarantined, false);

	apple_nvme_test_qstate = &qs;
	kunit_activate_static_stub(test, apple_nvme_shn_crashed,
				   apple_nvme_test_not_crashed);
	kunit_activate_static_stub(test, apple_nvme_quarantine,
				   apple_nvme_test_quarantine_stub);

	/*
	 * 1. CONNECTING timeout when CSTS.RDY stays set: stop fails, request
	 *    stays in flight with tcb_stale set, and controller is quarantined.
	 */
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_CONNECTING);
	req = apple_nvme_test_start_admin(test, ctx);
	iod = blk_mq_rq_to_pdu(req);
	iod->cmd.common.dptr.prp1 = cpu_to_le64(0x1000);

	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(req), BLK_EH_RESET_TIMER);
	KUNIT_EXPECT_TRUE(test, iod->tcb_stale);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(req), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->admin_ended, 0UL);
	KUNIT_EXPECT_EQ(test, qs.calls, 1U);
	KUNIT_EXPECT_TRUE(test, qs.lock_held);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(anv->quarantined));

	/*
	 * 2. DELETING timeout when controller clears CSTS.RDY cleanly: stop
	 *    succeeds, stops counter advances, and request completes cleanly.
	 */
	WRITE_ONCE(anv->quarantined, false);
	anv->ctrl.ops = &apple_nvme_test_stopping_ops;
	anv->ctrl.ctrl_config = NVME_CC_ENABLE;
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_DELETING);
	stops = atomic_read(&anv->stops);

	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(req), BLK_EH_DONE);
	blk_mq_tagset_wait_completed_request(&anv->admin_tagset);
	KUNIT_EXPECT_EQ(test, (unsigned int)atomic_read(&anv->stops), stops + 1);
	KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, NVME_REG_CC), 0U);
	KUNIT_EXPECT_EQ(test, ctx->admin_ended, BIT(req->tag));

	/*
	 * 3. RESETTING I/O timeout defers to owning disable without touching
	 *    CC or completing the request.
	 */
	anv->ctrl.ops = &nvme_ctrl_ops;
	anv->ctrl.ctrl_config = NVME_CC_ENABLE;
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_RESETTING);
	io_req = apple_nvme_test_start(test, ctx);

	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(io_req), BLK_EH_RESET_TIMER);
	KUNIT_EXPECT_EQ(test, apple_nvme_test_reg(anv, NVME_REG_CC), NVME_CC_ENABLE);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(io_req), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0UL);

	/*
	 * 4. RESETTING admin timeout while disable_lock is already held by
	 *    disable_legacy_locked(): DMA-bearing command stays pinned without
	 *    blocking on disable_lock, while dataless Delete SQ/CQ completes.
	 */
	ctx->admin_ended = 0;
	adm_dma = apple_nvme_test_start_admin(test, ctx);
	iod = blk_mq_rq_to_pdu(adm_dma);
	iod->cmd.common.dptr.prp1 = cpu_to_le64(0x2000);
	adm_nodma = apple_nvme_test_start_admin(test, ctx);

	mutex_lock(&anv->disable_lock);
	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(adm_dma), BLK_EH_RESET_TIMER);
	KUNIT_EXPECT_TRUE(test, iod->tcb_stale);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(adm_dma), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, qs.calls, 1U);

	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(adm_nodma), BLK_EH_DONE);
	mutex_unlock(&anv->disable_lock);
	blk_mq_tagset_wait_completed_request(&anv->admin_tagset);
	KUNIT_EXPECT_EQ(test, ctx->admin_ended, BIT(adm_nodma->tag));

	apple_nvme_test_qstate = NULL;
	WRITE_ONCE(anv->quarantined, true);
	nvme_unquiesce_io_queues(&anv->ctrl);
	nvme_unquiesce_admin_queue(&anv->ctrl);
	cleanup_srcu_struct(&anv->ctrl.srcu);
}

struct apple_nvme_test_recovery_count {
	atomic_t runs;
};

static struct apple_nvme_test_recovery_count *apple_nvme_test_rcount;

static void apple_nvme_test_recovery_stub(struct work_struct *work)
{
	if (apple_nvme_test_rcount)
		atomic_inc(&apple_nvme_test_rcount->runs);
}

/*
 * Pre-M4 LIVE timeouts must transition LIVE -> RESETTING and schedule
 * recovery_work once, returning BLK_EH_RESET_TIMER so concurrent timeouts
 * cannot race apple_nvme_disable_legacy_locked().
 */
static void apple_nvme_test_pre_m4_live_timeout_uses_recovery(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct device *dev = kunit_device_register(test, "nvme-pre-m4-live");
	struct apple_nvme_test_recovery_count rc = { .runs = ATOMIC_INIT(0) };
	struct apple_nvme *anv = ctx->anv;
	struct request *a, *b;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	anv->dev = dev;
	anv->mmio_nvme = anv->mmio_nvmmu;
	spin_lock_init(&anv->ctrl.lock);
	init_waitqueue_head(&anv->ctrl.state_wq);
	INIT_WORK(&anv->recovery_work, apple_nvme_test_recovery_stub);
	WRITE_ONCE(anv->quarantined, false);
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_LIVE);

	apple_nvme_test_rcount = &rc;
	kunit_activate_static_stub(test, apple_nvme_shn_crashed,
				   apple_nvme_test_not_crashed);

	a = apple_nvme_test_start(test, ctx);
	b = apple_nvme_test_start(test, ctx);

	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(a), BLK_EH_RESET_TIMER);
	KUNIT_EXPECT_EQ(test, nvme_ctrl_state(&anv->ctrl), NVME_CTRL_RESETTING);
	KUNIT_EXPECT_TRUE(test, anv->recover_to_live);
	KUNIT_EXPECT_TRUE(test, test_bit(APPLE_NVME_RECOVERY_PENDING,
					 &anv->recovery_flags));

	/* Second timeout sees RESETTING and does not queue another disable. */
	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(b), BLK_EH_RESET_TIMER);
	flush_work(&anv->recovery_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&rc.runs), 1);

	apple_nvme_test_rcount = NULL;
	WRITE_ONCE(anv->quarantined, true);
}

/*
 * Pre-M4 shutdown disable (remove/shutdown/suspend) must take disable_lock
 * and quarantine returning -EIO if the controller refuses to stop while a
 * stale TCB request remains in flight.
 */
static void apple_nvme_test_pre_m4_disable_shutdown_quarantines_stale(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct device *dev = kunit_device_register(test, "nvme-pre-m4-dis");
	struct apple_nvme_test_quarantine_state qs = {};
	struct apple_nvme *anv = ctx->anv;
	struct request *a;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, init_srcu_struct(&anv->ctrl.srcu), 0);
	INIT_LIST_HEAD(&anv->ctrl.namespaces);
	anv->dev = dev;
	anv->mmio_nvme = anv->mmio_nvmmu;
	anv->ctrl.ops = &nvme_ctrl_ops;
	anv->ctrl.admin_q = ctx->admin_q;
	anv->ctrl.cap = 0;
	anv->ctrl.ctrl_config = NVME_CC_ENABLE;
	mutex_init(&anv->disable_lock);
	spin_lock_init(&anv->ctrl.lock);
	init_waitqueue_head(&anv->ctrl.state_wq);
	WRITE_ONCE(anv->quarantined, false);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_DELETING);

	/* CFS + RDY stays stuck; CQE TCB invalidation fails on final reap. */
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY | NVME_CSTS_CFS);
	apple_nvme_test_set_reg(anv, APPLE_NVMMU_TCB_STAT, 1);

	a = apple_nvme_test_start(test, ctx);
	apple_nvme_test_post(&anv->ioq, a);

	apple_nvme_test_qstate = &qs;
	kunit_activate_static_stub(test, apple_nvme_shn_crashed,
				   apple_nvme_test_not_crashed);
	kunit_activate_static_stub(test, apple_nvme_quarantine,
				   apple_nvme_test_quarantine_stub);

	KUNIT_EXPECT_EQ(test, apple_nvme_disable(anv, true), -EIO);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->legacy_disabling));
	KUNIT_EXPECT_EQ(test, qs.calls, 1U);
	KUNIT_EXPECT_TRUE(test, qs.lock_held);
	KUNIT_EXPECT_EQ(test, qs.last_error, -EIO);
	KUNIT_EXPECT_TRUE(test, apple_nvme_test_stale(a));
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(a), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0UL);

	apple_nvme_test_qstate = NULL;
	nvme_unquiesce_io_queues(&anv->ctrl);
	nvme_unquiesce_admin_queue(&anv->ctrl);
	cleanup_srcu_struct(&anv->ctrl.srcu);
}

/*
 * In NVME_CTRL_DELETING while apple_nvme_disable_legacy_locked() holds
 * disable_lock (remove, shutdown, or reset-failure), timeouts must not
 * deadlock on disable_lock: I/O defers to the disable, DMA-bearing admin
 * commands stay pinned without calling apple_nvme_quarantine_legacy(), and
 * dataless Delete SQ/CQ completes so apple_nvme_remove_ioq() can return.
 */
static void apple_nvme_test_pre_m4_deleting_disable_no_deadlock(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct device *dev = kunit_device_register(test, "nvme-pre-m4-del");
	struct apple_nvme_test_quarantine_state qs = {};
	struct apple_nvme *anv = ctx->anv;
	struct request *io_req, *adm_dma, *adm_nodma;
	struct apple_nvme_iod *iod;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	anv->dev = dev;
	anv->mmio_nvme = anv->mmio_nvmmu;
	anv->ctrl.ops = &nvme_ctrl_ops;
	anv->ctrl.admin_q = ctx->admin_q;
	anv->ctrl.cap = 0;
	anv->ctrl.ctrl_config = NVME_CC_ENABLE;
	mutex_init(&anv->disable_lock);
	spin_lock_init(&anv->ctrl.lock);
	init_waitqueue_head(&anv->ctrl.state_wq);
	WRITE_ONCE(anv->quarantined, false);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_DELETING);
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY);

	apple_nvme_test_qstate = &qs;
	kunit_activate_static_stub(test, apple_nvme_shn_crashed,
				   apple_nvme_test_not_crashed);
	kunit_activate_static_stub(test, apple_nvme_quarantine,
				   apple_nvme_test_quarantine_stub);

	io_req = apple_nvme_test_start(test, ctx);
	adm_dma = apple_nvme_test_start_admin(test, ctx);
	iod = blk_mq_rq_to_pdu(adm_dma);
	iod->cmd.common.dptr.prp1 = cpu_to_le64(0x3000);
	adm_nodma = apple_nvme_test_start_admin(test, ctx);

	mutex_lock(&anv->disable_lock);
	WRITE_ONCE(anv->legacy_disabling, true);

	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(io_req), BLK_EH_RESET_TIMER);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(io_req), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0UL);

	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(adm_dma), BLK_EH_RESET_TIMER);
	KUNIT_EXPECT_TRUE(test, iod->tcb_stale);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(adm_dma), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, qs.calls, 0U);

	KUNIT_EXPECT_EQ(test, apple_nvme_timeout(adm_nodma), BLK_EH_DONE);
	WRITE_ONCE(anv->legacy_disabling, false);
	mutex_unlock(&anv->disable_lock);

	blk_mq_tagset_wait_completed_request(&anv->admin_tagset);
	KUNIT_EXPECT_EQ(test, ctx->admin_ended, BIT(adm_nodma->tag));
	KUNIT_EXPECT_EQ(test, qs.calls, 0U);

	apple_nvme_test_qstate = NULL;
	WRITE_ONCE(anv->quarantined, true);
}

struct apple_nvme_test_shutdown_state {
	unsigned int disable_calls;
	enum nvme_ctrl_state state_in_disable;
	bool removing_in_disable;
	bool shutdown_arg;
};

static struct apple_nvme_test_shutdown_state *apple_nvme_test_sdstate;

static int apple_nvme_test_shutdown_disable_stub(struct apple_nvme *anv,
						 bool shutdown)
{
	struct apple_nvme_test_shutdown_state *st = apple_nvme_test_sdstate;

	if (st) {
		st->disable_calls++;
		st->state_in_disable = nvme_ctrl_state(&anv->ctrl);
		st->removing_in_disable = READ_ONCE(anv->removing);
		st->shutdown_arg = shutdown;
	}
	return -EIO;
}

/*
 * apple_nvme_shutdown() must move ctrl.state out of LIVE to DELETING before
 * apple_nvme_disable(anv, true) so admin Delete SQ/CQ timeouts cannot loop in
 * the LIVE branch while removing is set, and apple_nvme_start_freeze() must
 * still freeze namespaces in DELETING && removing during shutdown.
 */
static void apple_nvme_test_pre_m4_shutdown_transitions_to_deleting(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct platform_device *pdev;
	struct apple_nvme_test_shutdown_state st = {};
	struct apple_nvme *anv = ctx->anv;
	struct nvme_ns *ns = kunit_kzalloc(test, sizeof(*ns), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ns);
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, init_srcu_struct(&anv->ctrl.srcu), 0);
	INIT_LIST_HEAD(&anv->ctrl.namespaces);
	ns->queue = ctx->q;
	list_add_tail_rcu(&ns->list, &anv->ctrl.namespaces);

	anv->dev = &pdev->dev;
	spin_lock_init(&anv->event_lock);
	spin_lock_init(&anv->ctrl.lock);
	init_waitqueue_head(&anv->ctrl.state_wq);
	INIT_DELAYED_WORK(&anv->flush_dwork, apple_nvme_test_m5_noop_work);
	INIT_WORK(&anv->recovery_work, apple_nvme_test_m5_noop_work);
	INIT_WORK(&anv->ctrl.reset_work, apple_nvme_test_m5_noop_work);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_LIVE);
	platform_set_drvdata(pdev, anv);

	apple_nvme_test_sdstate = &st;
	kunit_activate_static_stub(test, apple_nvme_disable,
				   apple_nvme_test_shutdown_disable_stub);

	apple_nvme_shutdown(pdev);
	KUNIT_EXPECT_EQ(test, st.disable_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.state_in_disable, NVME_CTRL_DELETING);
	KUNIT_EXPECT_TRUE(test, st.removing_in_disable);
	KUNIT_EXPECT_TRUE(test, st.shutdown_arg);

	/* Shutdown in DELETING && final_shutdown_start freezes namespaces once. */
	KUNIT_EXPECT_NE(test, READ_ONCE(anv->final_shutdown_start), 0);
	apple_nvme_start_freeze(anv);
	KUNIT_EXPECT_EQ(test, ctx->q->mq_freeze_depth, 1);
	nvme_unfreeze(&anv->ctrl);
	KUNIT_EXPECT_EQ(test, ctx->q->mq_freeze_depth, 0);

	/* Remove in DELETING && removing without final_shutdown_start must not freeze. */
	WRITE_ONCE(anv->final_shutdown_start, 0);
	apple_nvme_start_freeze(anv);
	KUNIT_EXPECT_EQ(test, ctx->q->mq_freeze_depth, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(NVME_CTRL_FROZEN, &anv->ctrl.flags));

	apple_nvme_test_sdstate = NULL;
	list_del_rcu(&ns->list);
	cleanup_srcu_struct(&anv->ctrl.srcu);
}

/*
 * When apple_nvme_stop_ctrl() fails (!stopped), any started in-flight
 * DMA-bearing request that never posted a CQE must still be marked tcb_stale
 * at the current anv->stops rather than cancelled and DMA-unmapped while
 * CC.EN/CSTS.RDY remains set: recovery fences it on ANS reset, and shutdown
 * quarantines the controller.
 */
static void apple_nvme_test_pre_m4_nostop_fences_dma_without_cqe(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct device *dev = kunit_device_register(test, "nvme-pre-m4-nocqe");
	struct apple_nvme_test_quarantine_state qs = {};
	struct apple_nvme *anv = ctx->anv;
	struct request *dma_req, *nodma_req;
	struct apple_nvme_iod *iod;
	unsigned long tdma, tnodma;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, init_srcu_struct(&anv->ctrl.srcu), 0);
	INIT_LIST_HEAD(&anv->ctrl.namespaces);
	anv->dev = dev;
	anv->mmio_nvme = anv->mmio_nvmmu;
	anv->ctrl.ops = &nvme_ctrl_ops;
	anv->ctrl.admin_q = ctx->admin_q;
	anv->ctrl.cap = 0;
	anv->ctrl.ctrl_config = NVME_CC_ENABLE;
	mutex_init(&anv->disable_lock);
	spin_lock_init(&anv->ctrl.lock);
	init_waitqueue_head(&anv->ctrl.state_wq);
	WRITE_ONCE(anv->quarantined, false);

	apple_nvme_test_qstate = &qs;
	kunit_activate_static_stub(test, apple_nvme_shn_crashed,
				   apple_nvme_test_not_crashed);
	kunit_activate_static_stub(test, apple_nvme_quarantine,
				   apple_nvme_test_quarantine_stub);

	/* 1. Recovery disable (!shutdown): DMA request stays pinned until ANS reset. */
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_RESETTING);
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY | NVME_CSTS_CFS);

	dma_req = apple_nvme_test_start(test, ctx);
	iod = blk_mq_rq_to_pdu(dma_req);
	iod->cmd.common.dptr.prp1 = cpu_to_le64(0x4000);
	nodma_req = apple_nvme_test_start(test, ctx);
	tdma = BIT(dma_req->tag);
	tnodma = BIT(nodma_req->tag);

	KUNIT_EXPECT_EQ(test, apple_nvme_disable(anv, false), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->legacy_disabling));
	KUNIT_EXPECT_TRUE(test, iod->tcb_stale);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(dma_req), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, tnodma);
	KUNIT_EXPECT_TRUE(test, apple_nvme_has_stale(anv));
	KUNIT_EXPECT_EQ(test, qs.calls, 0U);

	/* ANS reset advances stops and cancels the pinned DMA request. */
	apple_nvme_reset_fenced(anv);
	KUNIT_EXPECT_EQ(test, ctx->ended, tdma | tnodma);
	KUNIT_EXPECT_FALSE(test, apple_nvme_has_stale(anv));

	/* 2. Shutdown disable: unfenced DMA request with no CQE triggers quarantine. */
	ctx->ended = 0;
	nvme_unquiesce_io_queues(&anv->ctrl);
	nvme_unquiesce_admin_queue(&anv->ctrl);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_DELETING);
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY | NVME_CSTS_CFS);

	dma_req = apple_nvme_test_start(test, ctx);
	iod = blk_mq_rq_to_pdu(dma_req);
	iod->cmd.common.dptr.prp1 = cpu_to_le64(0x5000);

	KUNIT_EXPECT_EQ(test, apple_nvme_disable(anv, true), -EIO);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->legacy_disabling));
	KUNIT_EXPECT_TRUE(test, iod->tcb_stale);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(dma_req), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0UL);
	KUNIT_EXPECT_EQ(test, qs.calls, 1U);
	KUNIT_EXPECT_TRUE(test, qs.lock_held);
	KUNIT_EXPECT_EQ(test, qs.last_error, -EIO);

	apple_nvme_test_qstate = NULL;
	nvme_unquiesce_io_queues(&anv->ctrl);
	nvme_unquiesce_admin_queue(&anv->ctrl);
	cleanup_srcu_struct(&anv->ctrl.srcu);
}

struct apple_nvme_test_unblock_admin {
	struct delayed_work dwork;
	struct apple_nvme *anv;
	bool timed_out;
};

static void apple_nvme_test_unblock_admin_work(struct work_struct *work)
{
	struct apple_nvme_test_unblock_admin *u =
		container_of(to_delayed_work(work),
			     struct apple_nvme_test_unblock_admin, dwork);

	WRITE_ONCE(u->timed_out, true);
	apple_nvme_test_release_all(u->anv);
}

/*
 * apple_nvme_disable_legacy_locked(..., true) must not sleep waiting for an
 * admin tag in apple_nvme_remove_ioq(): if a stuck DMA-bearing admin command
 * already holds the only admin tag while the controller refuses CC.EN = 0,
 * NVME_SUBMIT_NOWAIT lets disable proceed to stop, pin, and quarantine.
 */
static void apple_nvme_test_pre_m4_disable_shutdown_busy_admin_tag(struct kunit *test)
{
	struct apple_nvme_test_ctx *ctx = apple_nvme_test_ctx(test,
							      &apple_nvme_t8103_hw);
	struct device *dev = kunit_device_register(test, "nvme-pre-m4-busyadm");
	struct apple_nvme_test_unblock_admin *u;
	struct apple_nvme_test_quarantine_state qs = {};
	struct apple_nvme *anv = ctx->anv;
	struct request *adm_dma = NULL;
	struct apple_nvme_iod *iod;
	unsigned int i;
	int ret;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	u = kunit_kzalloc(test, sizeof(*u), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, u);
	KUNIT_ASSERT_EQ(test, init_srcu_struct(&anv->ctrl.srcu), 0);
	INIT_LIST_HEAD(&anv->ctrl.namespaces);

	anv->dev = dev;
	anv->mmio_nvme = anv->mmio_nvmmu;
	anv->ctrl.ops = &nvme_ctrl_ops;
	anv->ctrl.admin_q = ctx->admin_q;
	anv->ctrl.cap = 0;
	anv->ctrl.shutdown_timeout = 0;
	anv->ctrl.ctrl_config = NVME_CC_ENABLE;
	mutex_init(&anv->disable_lock);
	spin_lock_init(&anv->ctrl.lock);
	init_waitqueue_head(&anv->ctrl.state_wq);
	WRITE_ONCE(anv->quarantined, false);
	WRITE_ONCE(anv->ctrl.state, NVME_CTRL_DELETING);
	apple_nvme_test_set_reg(anv, NVME_REG_CC, NVME_CC_ENABLE);
	apple_nvme_test_set_reg(anv, NVME_REG_CSTS, NVME_CSTS_RDY);
	apple_nvme_enable_queue(&anv->ioq);

	apple_nvme_test_qstate = &qs;
	kunit_activate_static_stub(test, apple_nvme_shn_crashed,
				   apple_nvme_test_not_crashed);
	kunit_activate_static_stub(test, apple_nvme_quarantine,
				   apple_nvme_test_quarantine_stub);

	for (i = 0; i < anv->admin_tagset.queue_depth; i++) {
		struct request *rq = apple_nvme_test_start_admin(test, ctx);

		if (!adm_dma) {
			adm_dma = rq;
			iod = blk_mq_rq_to_pdu(adm_dma);
			iod->cmd.common.dptr.prp1 = cpu_to_le64(0x6000);
		}
	}
	KUNIT_ASSERT_NOT_NULL(test, adm_dma);

	u->anv = anv;
	INIT_DELAYED_WORK(&u->dwork, apple_nvme_test_unblock_admin_work);
	queue_delayed_work(system_dfl_wq, &u->dwork, 2 * HZ);

	ret = apple_nvme_disable(anv, true);
	cancel_delayed_work_sync(&u->dwork);

	KUNIT_EXPECT_FALSE(test, READ_ONCE(u->timed_out));
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(anv->legacy_disabling));
	iod = blk_mq_rq_to_pdu(adm_dma);
	KUNIT_EXPECT_TRUE(test, iod->tcb_stale);
	KUNIT_EXPECT_EQ(test, blk_mq_rq_state(adm_dma), MQ_RQ_IN_FLIGHT);
	KUNIT_EXPECT_EQ(test, qs.calls, 1U);
	KUNIT_EXPECT_TRUE(test, qs.lock_held);
	KUNIT_EXPECT_EQ(test, qs.last_error, -EIO);

	apple_nvme_test_qstate = NULL;
	nvme_unquiesce_io_queues(&anv->ctrl);
	nvme_unquiesce_admin_queue(&anv->ctrl);
	cleanup_srcu_struct(&anv->ctrl.srcu);
}

static struct kunit_case apple_nvme_test_cases[] = {
	KUNIT_CASE(apple_nvme_test_shutdown_timeout),
	KUNIT_CASE(apple_nvme_test_shn_skip),
	KUNIT_CASE(apple_nvme_test_shn_poll),
	KUNIT_CASE_SLOW(apple_nvme_test_stop_crashed),
	KUNIT_CASE(apple_nvme_test_readiness),
	KUNIT_CASE(apple_nvme_test_crashlog_nomap),
	KUNIT_CASE(apple_nvme_test_crashlog_refused),
	KUNIT_CASE(apple_nvme_test_crashlog_nomap_memory),
	KUNIT_CASE(apple_nvme_test_inline_crypto_key_size),
	KUNIT_CASE(apple_nvme_test_inline_crypto_tcb),
	KUNIT_CASE(apple_nvme_test_nvmmu_resource),
	KUNIT_CASE(apple_nvme_test_inval_status),
	KUNIT_CASE(apple_nvme_test_inval_fault_injection),
	KUNIT_CASE(apple_nvme_test_stale_held_until_stop),
	KUNIT_CASE(apple_nvme_test_final_poll_fenced),
	KUNIT_CASE(apple_nvme_test_no_stop_keeps_in_flight),
	KUNIT_CASE(apple_nvme_test_second_cqe_ignored),
	KUNIT_CASE(apple_nvme_test_bad_sgl_prp_cleanup),
	KUNIT_CASE(apple_nvme_test_poll_lockless_peek),
	KUNIT_CASE(apple_nvme_test_irq_polled_idle_skips_late_wait),
	KUNIT_CASE(apple_nvme_test_irq_polled_inflight_waits_late_cqe),
	KUNIT_CASE(apple_nvme_test_irq_polled_io_defers_to_timer),
	KUNIT_CASE(apple_nvme_test_late_cqe_lockless_wait),
	KUNIT_CASE(apple_nvme_test_late_cqe_empty_and_relock_race),
	KUNIT_CASE(apple_nvme_test_detach_genpd_null_and_idempotent),
	KUNIT_CASE(apple_nvme_test_remove_dead_ctrl_work_order),
	KUNIT_CASE(apple_nvme_test_freeze_once),
	KUNIT_CASE(apple_nvme_test_suspend_waits_for_reset),
	KUNIT_CASE(apple_nvme_test_suspend_waits_for_scan),
	KUNIT_CASE(apple_nvme_test_refused_sleep_restarts),
	KUNIT_CASE(apple_nvme_test_remove_ioq_no_tag),
	KUNIT_CASE(apple_nvme_test_m5_admin_freeze_non_owner),
	KUNIT_CASE(apple_nvme_test_m5_prepare_checks_before_media),
	KUNIT_CASE(apple_nvme_test_m5_check_media_drops_srcu),
	KUNIT_CASE(apple_nvme_test_pre_m4_timeout_fences_dma),
	KUNIT_CASE(apple_nvme_test_pre_m4_live_timeout_uses_recovery),
	KUNIT_CASE(apple_nvme_test_pre_m4_disable_shutdown_quarantines_stale),
	KUNIT_CASE(apple_nvme_test_pre_m4_deleting_disable_no_deadlock),
	KUNIT_CASE(apple_nvme_test_pre_m4_shutdown_transitions_to_deleting),
	KUNIT_CASE(apple_nvme_test_pre_m4_nostop_fences_dma_without_cqe),
	KUNIT_CASE(apple_nvme_test_pre_m4_disable_shutdown_busy_admin_tag),
	{}
};

static struct kunit_suite apple_nvme_test_suite = {
	.name = "nvme-apple",
	.test_cases = apple_nvme_test_cases,
};
kunit_test_suite(apple_nvme_test_suite);
