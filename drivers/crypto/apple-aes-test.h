/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * KUnit regression tests for Apple SIO AES driver lifecycle, CTR bounce
 * buffer wiping, IRQ running-flag ordering, and suspend error unwind.
 */
#include <crypto/internal/engine.h>
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/hrtimer.h>
#include <linux/pm_domain.h>
#include <linux/string.h>

#define APPLE_AES_TEST_MMIO_SIZE	0x400
#define APPLE_AES_TEST_BOUNCE_SIZE	PAGE_SIZE

struct apple_aes_test_engine_guard {
	struct apple_sio_aes *aes;
	bool exited;
};

struct apple_aes_test_bounce_guard {
	struct device *dev;
	void *buf;
	dma_addr_t dma;
	size_t size;
};

struct apple_aes_test_comp {
	struct completion done;
	int err;
};

struct apple_aes_test_irq_sim {
	struct hrtimer timer;
	struct apple_sio_aes *aes;
	bool ctr_bounce_mode;
	bool set_removing_on_irq;
	bool wait_removing_before_irq;
	unsigned int tries;
	bool fired;
	irqreturn_t irqret;
	u32 irq_enable_after;
};

static void apple_aes_test_engine_cleanup(void *data)
{
	struct apple_aes_test_engine_guard *guard = data;

	if (!guard->exited && guard->aes && guard->aes->engine) {
		guard->exited = true;
		apple_sio_aes_exit_engine(guard->aes);
	}
}

static void apple_aes_test_bounce_cleanup(void *data)
{
	struct apple_aes_test_bounce_guard *guard = data;

	if (guard->buf)
		dma_free_noncoherent(guard->dev, guard->size, guard->buf,
				     guard->dma, DMA_BIDIRECTIONAL);
}

static void apple_aes_test_pm_runtime_cleanup(void *data)
{
	struct device *dev = data;

	pm_runtime_disable(dev);
}

static void apple_aes_test_pm_domain_cleanup(void *data)
{
	struct device *dev = data;

	dev->pm_domain = NULL;
}

static void apple_aes_test_hrtimer_cleanup(void *data)
{
	struct hrtimer *timer = data;

	hrtimer_cancel(timer);
}

static void apple_aes_test_complete_cb(void *data, int err)
{
	struct apple_aes_test_comp *comp = data;

	comp->err = err;
	complete(&comp->done);
}

static struct apple_aes_test_engine_guard *
apple_aes_test_setup_engine(struct kunit *test, struct device *dev,
			    struct apple_sio_aes *aes, bool start)
{
	struct apple_aes_test_engine_guard *guard;

	guard = kunit_kzalloc(test, sizeof(*guard), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, guard);

	aes->engine = crypto_engine_alloc_init(dev, false);
	KUNIT_ASSERT_NOT_NULL(test, aes->engine);
	guard->aes = aes;

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_engine_cleanup,
						  guard),
			0);
	if (start)
		KUNIT_ASSERT_EQ(test, crypto_engine_start(aes->engine), 0);

	return guard;
}

static struct apple_sio_aes *
apple_aes_test_alloc_dev(struct kunit *test, const char *name, bool with_mmio)
{
	struct apple_sio_aes *aes;
	struct device *dev;

	dev = kunit_device_register(test, name);
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));

	aes = kunit_kzalloc(test, sizeof(*aes), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aes);
	aes->dev = dev;
	init_completion(&aes->done);
	dev_set_drvdata(dev, aes);

	if (with_mmio) {
		void *mmio;

		mmio = kunit_kzalloc(test, APPLE_AES_TEST_MMIO_SIZE, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, mmio);
		aes->base = (void __iomem *)mmio;
	}

	return aes;
}

static void apple_aes_test_alloc_bounce(struct kunit *test,
					struct apple_sio_aes *aes)
{
	struct apple_aes_test_bounce_guard *guard;

	KUNIT_ASSERT_EQ(test,
			dma_coerce_mask_and_coherent(aes->dev, DMA_BIT_MASK(64)),
			0);

	guard = kunit_kzalloc(test, sizeof(*guard), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, guard);

	aes->bounce = dma_alloc_noncoherent(aes->dev, APPLE_AES_TEST_BOUNCE_SIZE,
					    &aes->bounce_dma, DMA_BIDIRECTIONAL,
					    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aes->bounce);

	guard->dev = aes->dev;
	guard->buf = aes->bounce;
	guard->dma = aes->bounce_dma;
	guard->size = APPLE_AES_TEST_BOUNCE_SIZE;

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_bounce_cleanup,
						  guard),
			0);
}

static struct skcipher_request *
apple_aes_test_alloc_req(struct kunit *test, struct crypto_skcipher **tfm_out,
			 struct apple_aes_test_comp *comp, u32 mode,
			 bool encrypt)
{
	struct skcipher_engine_alg *alg;
	struct crypto_skcipher *tfm;
	struct skcipher_request *req;
	struct apple_sio_aes_ctx *ctx;
	struct apple_sio_aes_reqctx *rctx;

	alg = kunit_kzalloc(test, sizeof(*alg), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, alg);
	*alg = apple_sio_aes_algs[2];

	tfm = kunit_kzalloc(test, sizeof(*tfm) + sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tfm);
	tfm->base.__crt_alg = &alg->base.base;

	ctx = crypto_skcipher_ctx(tfm);
	ctx->keylen = AES_KEYSIZE_128;
	memset(ctx->key, 0x33, AES_KEYSIZE_128);

	req = kunit_kzalloc(test, sizeof(*req) + sizeof(*rctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);

	init_completion(&comp->done);
	comp->err = -EINPROGRESS;

	req->base.tfm = &tfm->base;
	req->base.complete = apple_aes_test_complete_cb;
	req->base.data = comp;

	rctx = skcipher_request_ctx(req);
	rctx->mode = mode;
	rctx->encrypt = encrypt;

	if (tfm_out)
		*tfm_out = tfm;
	return req;
}

static enum hrtimer_restart apple_aes_test_irq_timer(struct hrtimer *timer)
{
	struct apple_aes_test_irq_sim *sim =
		container_of(timer, struct apple_aes_test_irq_sim, timer);
	struct apple_sio_aes *aes = sim->aes;
	u32 enable = readl(aes->base + AES_REG_IRQ_ENABLE);

	if (sim->ctr_bounce_mode) {
		if (!enable || !READ_ONCE(aes->running) ||
		    (sim->wait_removing_before_irq && !READ_ONCE(aes->removing))) {
			if (++sim->tries < 5000) {
				hrtimer_forward_now(timer, ns_to_ktime(500000));
				return HRTIMER_RESTART;
			}
			return HRTIMER_NORESTART;
		}

		/*
		 * Simulate hardware writing 32 bytes (17 ciphertext + 15 raw
		 * CTR keystream padding bytes) into the DMA bounce buffer.
		 */
		memset(aes->bounce, 0xa5, 2 * AES_BLOCK_SIZE);
		if (sim->set_removing_on_irq)
			WRITE_ONCE(aes->removing, true);
		writel(AES_IRQ_FLAG, aes->base + AES_REG_IRQ_STATUS);
		sim->irqret = apple_sio_aes_irq(0, aes);
		sim->fired = true;
		return HRTIMER_NORESTART;
	}

	if (!enable) {
		if (++sim->tries < 200) {
			hrtimer_forward_now(timer, ns_to_ktime(100000));
			return HRTIMER_RESTART;
		}
		return HRTIMER_NORESTART;
	}

	writel(AES_IRQ_UNKNOWN_CMD, aes->base + AES_REG_IRQ_STATUS);
	sim->irqret = apple_sio_aes_irq(0, aes);
	sim->irq_enable_after = readl(aes->base + AES_REG_IRQ_ENABLE);
	sim->fired = true;

	/*
	 * If the IRQ was handled, unblock the FIFO so apple_sio_aes_run()
	 * observes completion immediately. Otherwise leave FIFO full so the
	 * pre-fix run exits quickly via FIFO timeout instead of waiting 1s.
	 */
	if (sim->irqret == IRQ_HANDLED)
		writel(0, aes->base + AES_REG_FIFO_STATUS);

	return HRTIMER_NORESTART;
}

static void apple_aes_do_one_uses_engine_priv_data(struct kunit *test)
{
	struct apple_sio_aes *target, *other;
	struct apple_aes_test_comp comp;
	struct skcipher_request *req;
	struct scatterlist sg;
	u8 *buf;

	target = apple_aes_test_alloc_dev(test, "apple-aes-target", false);
	other = apple_aes_test_alloc_dev(test, "apple-aes-other", false);
	apple_aes_test_setup_engine(test, target->dev, target, false);
	apple_aes_test_setup_engine(test, other->dev, other, false);

	buf = kunit_kzalloc(test, 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	sg_init_one(&sg, buf, 4);
	req = apple_aes_test_alloc_req(test, NULL, &comp, AES_MODE_ECB, true);
	req->src = &sg;
	req->dst = &sg;
	req->cryptlen = AES_BLOCK_SIZE;

	/* Each engine must account only for requests submitted to it. */
	KUNIT_ASSERT_EQ(test, apple_sio_aes_do_one(target->engine, &req->base), 0);
	KUNIT_EXPECT_EQ(test, target->requests, 1ULL);
	KUNIT_EXPECT_EQ(test, target->errors, 1ULL);
	KUNIT_EXPECT_EQ(test, other->requests, 0ULL);
	KUNIT_EXPECT_EQ(test, comp.err, -EINVAL);

	reinit_completion(&comp.done);
	comp.err = -EINPROGRESS;
	KUNIT_ASSERT_EQ(test, apple_sio_aes_do_one(other->engine, &req->base), 0);
	KUNIT_EXPECT_EQ(test, other->requests, 1ULL);
	KUNIT_EXPECT_EQ(test, other->errors, 1ULL);
	KUNIT_EXPECT_EQ(test, target->requests, 1ULL);
	KUNIT_EXPECT_EQ(test, comp.err, -EINVAL);
}

static void apple_aes_queue_rejects_after_clear(struct kunit *test)
{
	struct apple_aes_test_engine_guard *guard;
	struct apple_sio_aes *aes;
	struct apple_aes_test_comp comp;
	struct skcipher_request *req;
	struct scatterlist sg;
	u8 *buf;
	u8 iv[AES_BLOCK_SIZE] = { };
	unsigned long left;

	aes = apple_aes_test_alloc_dev(test, "apple-aes-queue", false);
	guard = apple_aes_test_setup_engine(test, aes->dev, aes, true);

	buf = kunit_kzalloc(test, 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	sg_init_one(&sg, buf, 4);
	req = apple_aes_test_alloc_req(test, NULL, &comp, AES_MODE_CTR, true);
	req->src = &sg;
	req->dst = &sg;
	req->iv = iv;
	req->cryptlen = AES_BLOCK_SIZE + 1;

	/* ECB/CBC reject unaligned lengths regardless of device presence. */
	KUNIT_EXPECT_EQ(test, apple_sio_aes_queue_on(NULL, req, AES_MODE_ECB, true),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_queue_on(NULL, req, AES_MODE_CBC, false),
			-EINVAL);

	/* A missing dispatch target rejects an otherwise valid CTR length. */
	KUNIT_EXPECT_EQ(test, apple_sio_aes_queue_on(NULL, req, AES_MODE_CTR, true),
			-ENODEV);

	/* With the engine active, queueing dispatches through kworker. */
	KUNIT_ASSERT_EQ(test, apple_sio_aes_queue_on(aes, req, AES_MODE_CTR, true),
			-EINPROGRESS);
	left = wait_for_completion_timeout(&comp.done, msecs_to_jiffies(1000));
	KUNIT_ASSERT_GT(test, left, 0UL);
	KUNIT_EXPECT_EQ(test, comp.err, -EINVAL);
	KUNIT_EXPECT_EQ(test, aes->requests, 1ULL);

	/* After detaching the device, reject work even while its engine lives. */
	KUNIT_EXPECT_EQ(test, apple_sio_aes_queue_on(NULL, req, AES_MODE_CTR, true),
			-ENODEV);

	guard->exited = true;
	crypto_engine_exit(aes->engine);
}

static void apple_aes_ctr_bounce_wipe_unaligned_tail(struct kunit *test)
{
	struct apple_aes_test_irq_sim *sim;
	struct apple_aes_test_comp comp;
	struct apple_sio_aes *aes;
	struct skcipher_request *req;
	struct scatterlist src_sg, dst_sg;
	u8 *src, *dst;
	u8 iv[AES_BLOCK_SIZE] = { };
	const unsigned int ctr_len = 17;

	aes = apple_aes_test_alloc_dev(test, "apple-aes-ctr", true);
	apple_aes_test_alloc_bounce(test, aes);
	apple_aes_test_setup_engine(test, aes->dev, aes, false);

	pm_runtime_enable(aes->dev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_pm_runtime_cleanup,
						  aes->dev),
			0);

	src = kunit_kzalloc(test, ctr_len, GFP_KERNEL);
	dst = kunit_kzalloc(test, ctr_len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	memset(src, 0x11, ctr_len);
	iv[AES_BLOCK_SIZE - 1] = 1;
	sg_init_one(&src_sg, src, ctr_len);
	sg_init_one(&dst_sg, dst, ctr_len);

	req = apple_aes_test_alloc_req(test, NULL, &comp, AES_MODE_CTR, true);
	req->src = &src_sg;
	req->dst = &dst_sg;
	req->iv = iv;
	req->cryptlen = ctr_len;

	sim = kunit_kzalloc(test, sizeof(*sim), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sim);
	sim->aes = aes;
	sim->ctr_bounce_mode = true;
	hrtimer_setup(&sim->timer, apple_aes_test_irq_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_hrtimer_cleanup,
						  &sim->timer),
			0);
	hrtimer_start(&sim->timer, ns_to_ktime(200000), HRTIMER_MODE_REL);

	KUNIT_ASSERT_EQ(test, apple_sio_aes_do_one(aes->engine, &req->base), 0);
	hrtimer_cancel(&sim->timer);

	KUNIT_ASSERT_TRUE(test, sim->fired);
	KUNIT_ASSERT_EQ(test, comp.err, 0);
	KUNIT_EXPECT_EQ(test, dst[0], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, dst[16], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, iv[AES_BLOCK_SIZE - 1], (u8)3);

	/* All 32 bytes touched by hardware (17 data + 15 CTR tail) must be zeroed. */
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(aes->bounce, 0, 2 * AES_BLOCK_SIZE),
			    NULL);
}

static void apple_aes_irq_handled_while_unmasked(struct kunit *test)
{
	struct apple_aes_test_irq_sim *sim;
	struct apple_sio_aes *aes;
	struct apple_sio_aes_ctx ctx = { .keylen = AES_KEYSIZE_128 };
	struct apple_sio_aes_reqctx rctx = {
		.mode = AES_MODE_ECB,
		.encrypt = true,
	};
	u8 iv[AES_BLOCK_SIZE] = { };
	int ret;

	aes = apple_aes_test_alloc_dev(test, "apple-aes-irq", true);
	apple_aes_test_alloc_bounce(test, aes);

	/* Keep FIFO full so the timer fires after IRQ_ENABLE is unmasked. */
	writel(AES_FIFO_FULL, aes->base + AES_REG_FIFO_STATUS);

	sim = kunit_kzalloc(test, sizeof(*sim), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sim);
	sim->aes = aes;
	hrtimer_setup(&sim->timer, apple_aes_test_irq_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_hrtimer_cleanup,
						  &sim->timer),
			0);
	hrtimer_start(&sim->timer, ns_to_ktime(100000), HRTIMER_MODE_REL);

	ret = apple_sio_aes_run(aes, &ctx, &rctx, iv, AES_BLOCK_SIZE);
	hrtimer_cancel(&sim->timer);

	KUNIT_ASSERT_TRUE(test, sim->fired);
	KUNIT_EXPECT_EQ(test, sim->irqret, IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, sim->irq_enable_after, 0U);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, readl(aes->base + AES_REG_IRQ_ENABLE), 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(aes->running));
}

static int apple_aes_test_fail_runtime_suspend(struct device *dev)
{
	return -EBUSY;
}

static struct dev_pm_domain apple_aes_test_fail_pm_domain = {
	.ops = {
		.runtime_suspend = apple_aes_test_fail_runtime_suspend,
	},
};

static void apple_aes_suspend_restarts_engine_on_pm_failure(struct kunit *test)
{
	struct apple_sio_aes *aes;
	int ret;

	aes = apple_aes_test_alloc_dev(test, "apple-aes-pm", false);
	apple_aes_test_setup_engine(test, aes->dev, aes, true);

	aes->dev->pm_domain = &apple_aes_test_fail_pm_domain;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_pm_domain_cleanup,
						  aes->dev),
			0);

	pm_runtime_set_active(aes->dev);
	pm_runtime_enable(aes->dev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_pm_runtime_cleanup,
						  aes->dev),
			0);

	ret = apple_sio_aes_suspend(aes->dev);
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_TRUE(test, aes->engine->running);
}

static void apple_aes_irq_stop_and_spurious(struct kunit *test)
{
	struct apple_sio_aes *aes;

	aes = apple_aes_test_alloc_dev(test, "apple-aes-irq-stop", true);

	/* Spurious IRQ while idle must return IRQ_NONE without masking. */
	writel(AES_IRQ_FLAG | AES_IRQ_ERRORS, aes->base + AES_REG_IRQ_ENABLE);
	writel(AES_IRQ_FLAG, aes->base + AES_REG_IRQ_STATUS);
	WRITE_ONCE(aes->running, false);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_irq(0, aes), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, readl(aes->base + AES_REG_IRQ_ENABLE),
			(u32)(AES_IRQ_FLAG | AES_IRQ_ERRORS));

	/* Active with unrelated status bits returns IRQ_NONE. */
	WRITE_ONCE(aes->running, true);
	writel(0, aes->base + AES_REG_IRQ_STATUS);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_irq(0, aes), IRQ_NONE);

	/* Active with completion flag clears IRQ_ENABLE and completes done. */
	writel(AES_IRQ_FLAG, aes->base + AES_REG_IRQ_STATUS);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_irq(0, aes), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, readl(aes->base + AES_REG_IRQ_ENABLE), 0U);
	KUNIT_EXPECT_EQ(test, aes->irq_status, (u32)AES_IRQ_FLAG);
	KUNIT_EXPECT_TRUE(test, completion_done(&aes->done));

	/* Stop masks IRQ_ENABLE and sets AES_CONTROL_STOP. */
	writel(AES_IRQ_FLAG | AES_IRQ_ERRORS, aes->base + AES_REG_IRQ_ENABLE);
	apple_sio_aes_stop(aes);
	KUNIT_EXPECT_EQ(test, readl(aes->base + AES_REG_IRQ_ENABLE), 0U);
	KUNIT_EXPECT_NE(test,
			readl(aes->base + AES_REG_CONTROL) & AES_CONTROL_STOP,
			0U);
}

static void apple_aes_test_algs_cleanup(void *data)
{
	struct apple_sio_aes *aes = data;

	mutex_lock(&apple_sio_aes_lock);
	apple_sio_aes_unregister_algs(aes);
	mutex_unlock(&apple_sio_aes_lock);
}

static void apple_aes_test_require_unregistered(struct kunit *test)
{
	bool busy;

	if (IS_ENABLED(CONFIG_CRYPTO_SELFTESTS))
		kunit_skip(test, "skcipher selftests require live AES hardware");

	mutex_lock(&apple_sio_aes_lock);
	busy = apple_sio_aes_dev;
	mutex_unlock(&apple_sio_aes_lock);
	if (busy)
		kunit_skip(test, "live apple-sio-aes device already registered");
}

/*
 * Unregistering algorithms while a tfm is open must not trigger the static-alg
 * WARN_ON in crypto_unregister_alg(), and re-registering a fresh probe instance
 * followed by freeing the old tfm must destroy only the old dynamic instance
 * without corrupting the new instance's cra_refcnt.
 */
static void apple_aes_dynamic_algs_rebind_with_open_tfm(struct kunit *test)
{
	struct apple_sio_aes *aes1, *aes2;
	struct crypto_skcipher *tfm1, *tfm2;
	struct crypto_alg *old_alg, *new_alg;
	unsigned int i;

	apple_aes_test_require_unregistered(test);

	aes1 = apple_aes_test_alloc_dev(test, "apple-aes-dyn-1", false);
	aes2 = apple_aes_test_alloc_dev(test, "apple-aes-dyn-2", false);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_algs_cleanup,
						  aes1),
			0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_algs_cleanup,
						  aes2),
			0);

	mutex_lock(&apple_sio_aes_lock);
	KUNIT_ASSERT_EQ(test, apple_sio_aes_register_algs(aes1), 0);
	mutex_unlock(&apple_sio_aes_lock);
	for (i = 0; i < ARRAY_SIZE(aes1->algs); i++) {
		KUNIT_ASSERT_NOT_NULL(test, aes1->algs[i]);
		KUNIT_EXPECT_PTR_EQ(test,
				    aes1->algs[i]->eng.base.base.cra_destroy,
				    &apple_sio_aes_alg_destroy);
	}

	tfm1 = crypto_alloc_skcipher("cbc-aes-apple-sio", 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(tfm1));
	old_alg = tfm1->base.__crt_alg;
	KUNIT_EXPECT_PTR_EQ(test, old_alg, &aes1->algs[1]->eng.base.base);

	/* Unregister while tfm1 holds a reference (no WARN_ON). */
	mutex_lock(&apple_sio_aes_lock);
	apple_sio_aes_unregister_algs(aes1);
	mutex_unlock(&apple_sio_aes_lock);
	for (i = 0; i < ARRAY_SIZE(aes1->algs); i++)
		KUNIT_EXPECT_NULL(test, aes1->algs[i]);

	/* Re-register fresh dynamic instances while tfm1 is still open. */
	mutex_lock(&apple_sio_aes_lock);
	KUNIT_ASSERT_EQ(test, apple_sio_aes_register_algs(aes2), 0);
	mutex_unlock(&apple_sio_aes_lock);
	new_alg = &aes2->algs[1]->eng.base.base;
	KUNIT_EXPECT_PTR_NE(test, new_alg, old_alg);

	/* Closing tfm1 frees old_alg via cra_destroy, leaving new_alg intact. */
	crypto_free_skcipher(tfm1);
	KUNIT_EXPECT_EQ(test, refcount_read(&new_alg->cra_refcnt), 1U);

	tfm2 = crypto_alloc_skcipher("cbc-aes-apple-sio", 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(tfm2));
	KUNIT_EXPECT_PTR_EQ(test, tfm2->base.__crt_alg, new_alg);
	crypto_free_skcipher(tfm2);
	KUNIT_EXPECT_EQ(test, refcount_read(&new_alg->cra_refcnt), 1U);

	mutex_lock(&apple_sio_aes_lock);
	apple_sio_aes_unregister_algs(aes2);
	mutex_unlock(&apple_sio_aes_lock);
}

/*
 * Duplicate registration fails inside __crypto_register_alg() (-EEXIST),
 * where crypto_register_alg() calls crypto_alg_put() and runs cra_destroy.
 * apple_sio_aes_register_algs() must not double-free the instance or disturb
 * the existing registration.
 */
static void apple_aes_register_algs_duplicate_unwind(struct kunit *test)
{
	struct apple_sio_aes *aes1, *aes2;
	struct crypto_skcipher *tfm;
	unsigned int i;

	apple_aes_test_require_unregistered(test);

	aes1 = apple_aes_test_alloc_dev(test, "apple-aes-dup-1", false);
	aes2 = apple_aes_test_alloc_dev(test, "apple-aes-dup-2", false);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_algs_cleanup,
						  aes1),
			0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_algs_cleanup,
						  aes2),
			0);

	mutex_lock(&apple_sio_aes_lock);
	KUNIT_ASSERT_EQ(test, apple_sio_aes_register_algs(aes1), 0);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_register_algs(aes2), -EEXIST);
	mutex_unlock(&apple_sio_aes_lock);

	for (i = 0; i < ARRAY_SIZE(aes2->algs); i++)
		KUNIT_EXPECT_NULL(test, aes2->algs[i]);

	tfm = crypto_alloc_skcipher("ecb-aes-apple-sio", 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(tfm));
	KUNIT_EXPECT_PTR_EQ(test, tfm->base.__crt_alg,
			    &aes1->algs[0]->eng.base.base);
	crypto_free_skcipher(tfm);

	mutex_lock(&apple_sio_aes_lock);
	apple_sio_aes_unregister_algs(aes1);
	mutex_unlock(&apple_sio_aes_lock);
}

static void apple_aes_run_rejects_invalid_keylen_and_params(struct kunit *test)
{
	struct apple_sio_aes *aes;
	struct apple_sio_aes_ctx ctx = { };
	struct apple_sio_aes_reqctx rctx = {
		.mode = AES_MODE_ECB,
		.encrypt = true,
	};
	u8 iv[AES_BLOCK_SIZE] = { };
	static const unsigned int bad_keylens[] = { 0, 1, 15, 20, 33, 64 };
	unsigned int i;

	aes = apple_aes_test_alloc_dev(test, "apple-aes-bad-keylen", true);

	for (i = 0; i < ARRAY_SIZE(bad_keylens); i++) {
		ctx.keylen = bad_keylens[i];
		KUNIT_EXPECT_EQ(test,
				apple_sio_aes_run(aes, &ctx, &rctx, iv,
						  AES_BLOCK_SIZE),
				-EINVAL);
	}

	ctx.keylen = AES_KEYSIZE_128;
	rctx.mode = AES_MODE_CBC;
	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_run(aes, &ctx, &rctx, NULL,
					  AES_BLOCK_SIZE),
			-EINVAL);

	rctx.mode = AES_MODE_ECB;
	KUNIT_EXPECT_EQ(test, apple_sio_aes_run(aes, &ctx, &rctx, NULL, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_run(aes, &ctx, &rctx, NULL, 15),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_run(aes, &ctx, &rctx, NULL,
					  AES_BOUNCE_SIZE + AES_BLOCK_SIZE),
			-EINVAL);

	/* None of the rejected runs may touch MMIO control or IRQ registers. */
	KUNIT_EXPECT_EQ(test, readl(aes->base + AES_REG_CONTROL), 0U);
	KUNIT_EXPECT_EQ(test, readl(aes->base + AES_REG_IRQ_ENABLE), 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(aes->running));
}

static void apple_aes_addr_hi_bounds_and_4g_crossing(struct kunit *test)
{
	const struct apple_sio_aes_data d32 = { .revision = 3, .dma_bits = 32 };
	const struct apple_sio_aes_data d42 = { .revision = 5, .dma_bits = 42 };
	const struct apple_sio_aes_data d64 = { .revision = 6, .dma_bits = 64 };
	const struct apple_sio_aes_data d0 = { .revision = 0, .dma_bits = 0 };
	u32 hi = 0xdeadbeef;

	/* Invalid metadata or zero length must fail with -EINVAL. */
	KUNIT_EXPECT_EQ(test, apple_sio_aes_addr_hi(NULL, 0, PAGE_SIZE, &hi),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_addr_hi(&d0, 0, PAGE_SIZE, &hi),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_addr_hi(&d32, 0, 0, &hi), -EINVAL);

	/* 32-bit DMA: exact end of 4 GiB fits; one byte further must fail. */
	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_addr_hi(&d32, BIT_ULL(32) - AES_BOUNCE_SIZE,
					      AES_BOUNCE_SIZE, &hi),
			0);
	KUNIT_EXPECT_EQ(test, hi, 0U);
	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_addr_hi(&d32,
					      BIT_ULL(32) - AES_BOUNCE_SIZE + 1,
					      AES_BOUNCE_SIZE, &hi),
			-ERANGE);

	/* 42-bit DMA: crossing a 4 GiB boundary must fail despite fitting 42 bits. */
	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_addr_hi(&d42, BIT_ULL(32) - PAGE_SIZE,
					      AES_BOUNCE_SIZE, &hi),
			-ERANGE);

	/* 42-bit DMA: valid windows above 4 GiB and at the 42-bit ceiling. */
	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_addr_hi(&d42, BIT_ULL(32),
					      AES_BOUNCE_SIZE, &hi),
			0);
	KUNIT_EXPECT_EQ(test, hi, 0x00010001U);

	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_addr_hi(&d42, BIT_ULL(42) - AES_BOUNCE_SIZE,
					      AES_BOUNCE_SIZE, &hi),
			0);
	KUNIT_EXPECT_EQ(test, hi, 0x03ff03ffU);

	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_addr_hi(&d42, BIT_ULL(42) - PAGE_SIZE,
					      AES_BOUNCE_SIZE, &hi),
			-ERANGE);

	/* Upper 16-bit field limit and u64 addition wrap must fail. */
	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_addr_hi(&d64, BIT_ULL(48), PAGE_SIZE, &hi),
			-ERANGE);
	KUNIT_EXPECT_EQ(test,
			apple_sio_aes_addr_hi(&d64, U64_MAX - 15, 32, &hi),
			-ERANGE);
}

static void apple_aes_do_one_null_iv_invalid_key_and_zero_len(struct kunit *test)
{
	struct apple_sio_aes *aes;
	struct apple_aes_test_comp comp;
	struct crypto_skcipher *tfm;
	struct apple_sio_aes_ctx *ctx;
	struct skcipher_request *req;
	struct scatterlist sg;
	u8 buf[AES_BLOCK_SIZE] = { };
	u8 iv[AES_BLOCK_SIZE] = { 0x42 };

	/* Leave base and bounce NULL and pm_runtime disabled to prove no HW touch. */
	aes = apple_aes_test_alloc_dev(test, "apple-aes-guards", false);
	apple_aes_test_setup_engine(test, aes->dev, aes, false);

	sg_init_one(&sg, buf, sizeof(buf));
	req = apple_aes_test_alloc_req(test, &tfm, &comp, AES_MODE_CBC, true);
	ctx = crypto_skcipher_ctx(tfm);
	req->src = &sg;
	req->dst = &sg;
	req->cryptlen = AES_BLOCK_SIZE;

	/* Missing IV on CBC/CTR must be rejected without dereferencing req->iv. */
	req->iv = NULL;
	KUNIT_EXPECT_EQ(test, apple_sio_aes_queue_on(aes, req, AES_MODE_CBC, true),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_queue_on(aes, req, AES_MODE_CTR, true),
			-EINVAL);
	KUNIT_ASSERT_EQ(test, apple_sio_aes_do_one(aes->engine, &req->base), 0);
	KUNIT_EXPECT_EQ(test, comp.err, -EINVAL);
	KUNIT_EXPECT_EQ(test, aes->requests, 1ULL);
	KUNIT_EXPECT_EQ(test, aes->errors, 1ULL);

	/* Unset keylen must fail in do_one without waking hardware. */
	reinit_completion(&comp.done);
	comp.err = -EINPROGRESS;
	req->iv = iv;
	ctx->keylen = 0;
	KUNIT_ASSERT_EQ(test, apple_sio_aes_do_one(aes->engine, &req->base), 0);
	KUNIT_EXPECT_EQ(test, comp.err, -EINVAL);
	KUNIT_EXPECT_EQ(test, aes->requests, 2ULL);
	KUNIT_EXPECT_EQ(test, aes->errors, 2ULL);

	/* Zero-length valid CBC request succeeds without touching PM or DMA. */
	reinit_completion(&comp.done);
	comp.err = -EINPROGRESS;
	ctx->keylen = AES_KEYSIZE_128;
	req->src = NULL;
	req->dst = NULL;
	req->cryptlen = 0;
	KUNIT_ASSERT_EQ(test, apple_sio_aes_do_one(aes->engine, &req->base), 0);
	KUNIT_EXPECT_EQ(test, comp.err, 0);
	KUNIT_EXPECT_EQ(test, aes->requests, 3ULL);
	KUNIT_EXPECT_EQ(test, aes->errors, 2ULL);
}

static void apple_aes_clear_dev_matches_owner_only(struct kunit *test)
{
	struct apple_sio_aes *aes1, *aes2;
	unsigned long flags;

	apple_aes_test_require_unregistered(test);

	aes1 = apple_aes_test_alloc_dev(test, "apple-aes-clr-1", false);
	aes2 = apple_aes_test_alloc_dev(test, "apple-aes-clr-2", false);

	mutex_lock(&apple_sio_aes_lock);
	spin_lock_irqsave(&apple_sio_aes_dev_lock, flags);
	apple_sio_aes_dev = aes1;
	spin_unlock_irqrestore(&apple_sio_aes_dev_lock, flags);

	/* Clearing a non-owner must leave apple_sio_aes_dev intact. */
	apple_sio_aes_clear_dev(aes2);
	spin_lock_irqsave(&apple_sio_aes_dev_lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, apple_sio_aes_dev, aes1);
	spin_unlock_irqrestore(&apple_sio_aes_dev_lock, flags);

	/* Clearing the owner detaches apple_sio_aes_dev before teardown. */
	apple_sio_aes_clear_dev(aes1);
	spin_lock_irqsave(&apple_sio_aes_dev_lock, flags);
	KUNIT_EXPECT_NULL(test, apple_sio_aes_dev);
	spin_unlock_irqrestore(&apple_sio_aes_dev_lock, flags);
	mutex_unlock(&apple_sio_aes_lock);
}

static unsigned int apple_aes_test_stop_ebusy_left;
static unsigned int apple_aes_test_stop_calls;

static int apple_aes_test_stop_engine_stub(struct crypto_engine *engine)
{
	apple_aes_test_stop_calls++;
	if (apple_aes_test_stop_ebusy_left) {
		apple_aes_test_stop_ebusy_left--;
		return -EBUSY;
	}
	return crypto_engine_stop(engine);
}

static void apple_aes_removing_aborts_before_pm_and_between_chunks(struct kunit *test)
{
	struct apple_aes_test_irq_sim *sim;
	struct apple_aes_test_comp comp;
	struct apple_sio_aes *aes;
	struct skcipher_request *req;
	struct scatterlist src_sg, dst_sg;
	u8 *src, *dst;
	u8 iv[AES_BLOCK_SIZE] = { };

	/* 1. removing=true aborts in queue_on and do_one before touching PM/MMIO/DMA. */
	aes = apple_aes_test_alloc_dev(test, "apple-aes-rem-early", false);
	apple_aes_test_setup_engine(test, aes->dev, aes, false);
	src = kunit_kzalloc(test, 2 * AES_BLOCK_SIZE, GFP_KERNEL);
	dst = kunit_kzalloc(test, 2 * AES_BLOCK_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	sg_init_one(&src_sg, src, 2 * AES_BLOCK_SIZE);
	sg_init_one(&dst_sg, dst, 2 * AES_BLOCK_SIZE);

	req = apple_aes_test_alloc_req(test, NULL, &comp, AES_MODE_CTR, true);
	req->src = &src_sg;
	req->dst = &dst_sg;
	req->iv = iv;
	req->cryptlen = 2 * AES_BLOCK_SIZE;

	WRITE_ONCE(aes->removing, true);
	KUNIT_EXPECT_EQ(test, apple_sio_aes_queue_on(aes, req, AES_MODE_CTR, true),
			-ENODEV);
	KUNIT_ASSERT_EQ(test, apple_sio_aes_do_one(aes->engine, &req->base), 0);
	KUNIT_EXPECT_EQ(test, comp.err, -ENODEV);
	KUNIT_EXPECT_EQ(test, aes->requests, 1ULL);
	KUNIT_EXPECT_EQ(test, aes->errors, 1ULL);
	KUNIT_EXPECT_EQ(test, aes->bytes, 0ULL);

	/*
	 * 2. Setting removing=true while a multi-chunk request is running
	 * aborts at the next chunk boundary without issuing chunk 2.
	 * Low counter word U32_MAX forces a 16-byte chunk split in CTR mode.
	 */
	aes = apple_aes_test_alloc_dev(test, "apple-aes-rem-chunk", true);
	apple_aes_test_alloc_bounce(test, aes);
	pm_runtime_enable(aes->dev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_pm_runtime_cleanup,
						  aes->dev),
			0);
	apple_aes_test_setup_engine(test, aes->dev, aes, false);

	memset(src, 0x22, 2 * AES_BLOCK_SIZE);
	memset(dst, 0x00, 2 * AES_BLOCK_SIZE);
	memset(iv, 0, sizeof(iv));
	put_unaligned_be32(U32_MAX, iv + AES_BLOCK_SIZE - 4);
	reinit_completion(&comp.done);
	comp.err = -EINPROGRESS;

	sim = kunit_kzalloc(test, sizeof(*sim), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sim);
	sim->aes = aes;
	sim->ctr_bounce_mode = true;
	sim->set_removing_on_irq = true;
	hrtimer_setup(&sim->timer, apple_aes_test_irq_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_hrtimer_cleanup,
						  &sim->timer),
			0);
	hrtimer_start(&sim->timer, ns_to_ktime(500000), HRTIMER_MODE_REL);

	KUNIT_ASSERT_EQ(test, apple_sio_aes_do_one(aes->engine, &req->base), 0);
	hrtimer_cancel(&sim->timer);

	KUNIT_ASSERT_TRUE(test, sim->fired);
	KUNIT_EXPECT_EQ(test, comp.err, -ENODEV);
	KUNIT_EXPECT_EQ(test, aes->requests, 1ULL);
	KUNIT_EXPECT_EQ(test, aes->errors, 1ULL);
	KUNIT_EXPECT_EQ(test, aes->bytes, (u64)AES_BLOCK_SIZE);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(aes->bounce, 0, AES_BLOCK_SIZE), NULL);
}

static void apple_aes_exit_engine_drains_backlog_and_retries_ebusy(struct kunit *test)
{
	const unsigned int nreqs = 11;
	struct apple_aes_test_engine_guard *guard;
	struct apple_aes_test_irq_sim *sim;
	struct apple_aes_test_comp *comps;
	struct skcipher_request **reqs;
	struct scatterlist *src_sg, *dst_sg;
	struct apple_sio_aes *aes;
	u8 *src, *dst;
	u8 (*ivs)[AES_BLOCK_SIZE];
	unsigned int i, tries;

	/*
	 * 1. Queue 1 active + 10 backlogged requests (CRYPTO_ENGINE_MAX_QLEN);
	 * hold chunk 1 of req[0] until apple_sio_aes_exit_engine() sets
	 * removing=true, then release it. All 11 requests must abort with
	 * -ENODEV and the engine must drain and destroy its kworker cleanly
	 * without hitting 1s HW timeouts.
	 */
	aes = apple_aes_test_alloc_dev(test, "apple-aes-drain", true);
	apple_aes_test_alloc_bounce(test, aes);
	pm_runtime_enable(aes->dev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_pm_runtime_cleanup,
						  aes->dev),
			0);

	src = kunit_kzalloc(test, 2 * AES_BLOCK_SIZE, GFP_KERNEL);
	dst = kunit_kzalloc(test, 2 * AES_BLOCK_SIZE, GFP_KERNEL);
	src_sg = kunit_kzalloc(test, sizeof(*src_sg), GFP_KERNEL);
	dst_sg = kunit_kzalloc(test, sizeof(*dst_sg), GFP_KERNEL);
	comps = kunit_kcalloc(test, nreqs, sizeof(*comps), GFP_KERNEL);
	reqs = kunit_kcalloc(test, nreqs, sizeof(*reqs), GFP_KERNEL);
	ivs = kunit_kcalloc(test, nreqs, sizeof(*ivs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, src_sg);
	KUNIT_ASSERT_NOT_NULL(test, dst_sg);
	KUNIT_ASSERT_NOT_NULL(test, comps);
	KUNIT_ASSERT_NOT_NULL(test, reqs);
	KUNIT_ASSERT_NOT_NULL(test, ivs);
	sg_init_one(src_sg, src, 2 * AES_BLOCK_SIZE);
	sg_init_one(dst_sg, dst, 2 * AES_BLOCK_SIZE);

	for (i = 0; i < nreqs; i++) {
		put_unaligned_be32(U32_MAX, ivs[i] + AES_BLOCK_SIZE - 4);
		reqs[i] = apple_aes_test_alloc_req(test, NULL, &comps[i],
						   AES_MODE_CTR, true);
		reqs[i]->src = src_sg;
		reqs[i]->dst = dst_sg;
		reqs[i]->iv = ivs[i];
		reqs[i]->cryptlen = 2 * AES_BLOCK_SIZE;
	}

	sim = kunit_kzalloc(test, sizeof(*sim), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sim);
	sim->aes = aes;
	sim->ctr_bounce_mode = true;
	sim->wait_removing_before_irq = true;
	hrtimer_setup(&sim->timer, apple_aes_test_irq_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_aes_test_hrtimer_cleanup,
						  &sim->timer),
			0);

	/*
	 * Register engine teardown last so LIFO cleanup drains the kworker
	 * while pm_runtime, the IRQ timer, and all queued request allocations
	 * are still alive.
	 */
	guard = apple_aes_test_setup_engine(test, aes->dev, aes, true);
	hrtimer_start(&sim->timer, ns_to_ktime(500000), HRTIMER_MODE_REL);

	for (i = 0; i < nreqs; i++) {
		KUNIT_ASSERT_EQ(test,
				apple_sio_aes_queue_on(aes, reqs[i], AES_MODE_CTR, true),
				-EINPROGRESS);
		if (i == 0) {
			for (tries = 0; tries < 200 && !READ_ONCE(aes->running); tries++)
				usleep_range(500, 1000);
			KUNIT_ASSERT_TRUE(test, READ_ONCE(aes->running));
		}
	}

	guard->exited = true;
	apple_sio_aes_exit_engine(aes);
	hrtimer_cancel(&sim->timer);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(aes->removing));
	KUNIT_EXPECT_TRUE(test, sim->fired);
	KUNIT_EXPECT_EQ(test, aes->requests, (u64)nreqs);
	KUNIT_EXPECT_EQ(test, aes->errors, (u64)nreqs);
	KUNIT_EXPECT_EQ(test, aes->bytes, (u64)AES_BLOCK_SIZE);
	for (i = 0; i < nreqs; i++) {
		KUNIT_EXPECT_TRUE(test, completion_done(&comps[i].done));
		KUNIT_EXPECT_EQ(test, comps[i].err, -ENODEV);
	}

	/* 2. Repeated -EBUSY from stop must be retried until the engine stops. */
	aes = apple_aes_test_alloc_dev(test, "apple-aes-ebusy", false);
	guard = apple_aes_test_setup_engine(test, aes->dev, aes, true);
	apple_aes_test_stop_ebusy_left = 2;
	apple_aes_test_stop_calls = 0;
	kunit_activate_static_stub(test, apple_sio_aes_stop_engine,
				   apple_aes_test_stop_engine_stub);

	guard->exited = true;
	apple_sio_aes_exit_engine(aes);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(aes->removing));
	KUNIT_EXPECT_EQ(test, apple_aes_test_stop_calls, 3U);
	KUNIT_EXPECT_EQ(test, apple_aes_test_stop_ebusy_left, 0U);
}

static struct kunit_case apple_aes_test_cases[] = {
	KUNIT_CASE(apple_aes_do_one_uses_engine_priv_data),
	KUNIT_CASE(apple_aes_queue_rejects_after_clear),
	KUNIT_CASE(apple_aes_ctr_bounce_wipe_unaligned_tail),
	KUNIT_CASE(apple_aes_irq_handled_while_unmasked),
	KUNIT_CASE(apple_aes_suspend_restarts_engine_on_pm_failure),
	KUNIT_CASE(apple_aes_irq_stop_and_spurious),
	KUNIT_CASE(apple_aes_dynamic_algs_rebind_with_open_tfm),
	KUNIT_CASE(apple_aes_register_algs_duplicate_unwind),
	KUNIT_CASE(apple_aes_run_rejects_invalid_keylen_and_params),
	KUNIT_CASE(apple_aes_addr_hi_bounds_and_4g_crossing),
	KUNIT_CASE(apple_aes_do_one_null_iv_invalid_key_and_zero_len),
	KUNIT_CASE(apple_aes_clear_dev_matches_owner_only),
	KUNIT_CASE(apple_aes_removing_aborts_before_pm_and_between_chunks),
	KUNIT_CASE(apple_aes_exit_engine_drains_backlog_and_retries_ebusy),
	{}
};

static struct kunit_suite apple_aes_test_suite = {
	.name = "apple-aes",
	.test_cases = apple_aes_test_cases,
};

kunit_test_suite(apple_aes_test_suite);
