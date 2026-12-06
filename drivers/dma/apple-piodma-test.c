// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the Apple PCIe PIODMA stop handling, included from
 * apple-piodma.c.
 *
 * The engine is a plain memory register file: it is seen stopped once
 * FIFO_STATUS reports the whole FIFO available, and an engine whose FIFO
 * never drains does not stop.
 *
 * Copyright The Aurora Silicon Contributors
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/kthread.h>

/* Up to the last map register */
#define PIODMA_TEST_ENGINE_SIZE		(APPLE_PIODMA_REG_MAP_BASE + \
					 APPLE_PIODMA_ROUTE_COUNT * \
					 APPLE_PIODMA_REG_MAP_STRIDE)
#define PIODMA_TEST_FABRIC_SIZE		0x10
#define PIODMA_TEST_WAIT_MS		2000

struct piodma_test {
	struct apple_piodma piodma;
	atomic_t freed;
	atomic_t callbacks;
	enum dmaengine_tx_result result;
	struct completion synchronized;
	bool sync_started;
};

static struct piodma_test *to_piodma_test(struct virt_dma_desc *vd)
{
	return container_of(to_apple_piodma(vd->tx.chan), struct piodma_test,
			    piodma);
}

static void piodma_test_desc_free(struct virt_dma_desc *vd)
{
	atomic_inc(&to_piodma_test(vd)->freed);
	apple_piodma_desc_free(vd);
}

static void piodma_test_callback(void *param,
				 const struct dmaengine_result *result)
{
	struct piodma_test *t = param;

	t->result = result->result;
	atomic_inc(&t->callbacks);
}

static u32 piodma_test_reg(struct piodma_test *t, u32 reg)
{
	return readl(t->piodma.engine + reg);
}

static void piodma_test_set_stuck(struct piodma_test *t, bool stuck)
{
	writel(stuck ? 0 : APPLE_PIODMA_FIFO_DEPTH,
	       t->piodma.engine + APPLE_PIODMA_REG_FIFO_STATUS);
}

static struct piodma_test *piodma_test_alloc(struct kunit *test)
{
	struct apple_piodma *piodma;
	struct piodma_test *t;
	struct device *dev;

	dev = kunit_device_register(test, "apple-piodma-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	piodma = &t->piodma;
	piodma->dev = dev;
	piodma->engine = (void __iomem *)kunit_kzalloc(test,
			PIODMA_TEST_ENGINE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (void __force *)piodma->engine);
	piodma->fabric = (void __iomem *)kunit_kzalloc(test,
			PIODMA_TEST_FABRIC_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (void __force *)piodma->fabric);
	piodma->slot = kunit_kzalloc(test, sizeof(*piodma->slot), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, piodma->slot);
	piodma->irq = 0;

	mutex_init(&piodma->reset_lock);
	INIT_DELAYED_WORK(&piodma->reset_work, apple_piodma_reset_work);
	piodma->vc.desc_free = piodma_test_desc_free;
	piodma->dma.dev = dev;
	INIT_LIST_HEAD(&piodma->dma.channels);
	vchan_init(&piodma->vc, &piodma->dma);
	init_completion(&t->synchronized);

	/* As after runtime resume: configured and running. */
	piodma_test_set_stuck(t, false);
	KUNIT_ASSERT_EQ(test, apple_piodma_hw_init(piodma), 0);
	test->priv = t;
	return t;
}

static void piodma_test_exit(struct kunit *test)
{
	struct piodma_test *t = test->priv;
	unsigned long flags;

	if (!t)
		return;
	piodma_test_set_stuck(t, false);
	spin_lock_irqsave(&t->piodma.vc.lock, flags);
	t->piodma.suspended = false;
	spin_unlock_irqrestore(&t->piodma.vc.lock, flags);
	if (t->sync_started)
		wait_for_completion(&t->synchronized);
	apple_piodma_terminate_all(&t->piodma.vc.chan);
	apple_piodma_synchronize(&t->piodma.vc.chan);
	cancel_delayed_work_sync(&t->piodma.reset_work);
	vchan_free_chan_resources(&t->piodma.vc);
	tasklet_kill(&t->piodma.vc.task);
	mutex_destroy(&t->piodma.reset_lock);
}

static void piodma_test_submit(struct kunit *test, struct piodma_test *t,
			       dma_addr_t dst, dma_addr_t src)
{
	struct dma_async_tx_descriptor *tx;

	tx = apple_piodma_prep_memcpy(&t->piodma.vc.chan, dst, src, SZ_64,
				      DMA_PREP_INTERRUPT);
	KUNIT_ASSERT_NOT_NULL(test, tx);
	tx->callback_result = piodma_test_callback;
	tx->callback_param = t;
	KUNIT_ASSERT_GE(test, dmaengine_submit(tx), 0);
}

static int piodma_test_synchronize_fn(void *data)
{
	struct piodma_test *t = data;

	apple_piodma_synchronize(&t->piodma.vc.chan);
	complete_all(&t->synchronized);
	return 0;
}

static bool piodma_test_synced(struct piodma_test *t, unsigned int ms)
{
	return wait_for_completion_timeout(&t->synchronized,
					   msecs_to_jiffies(ms));
}

static bool piodma_test_wait(atomic_t *counter, int value)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(PIODMA_TEST_WAIT_MS);

	while (atomic_read(counter) < value) {
		if (time_after(jiffies, timeout))
			return false;
		msleep(20);
	}
	return true;
}

/* A stopped engine: synchronize returns and the request is freed. */
static void piodma_terminate_stopped_test(struct kunit *test)
{
	struct piodma_test *t = piodma_test_alloc(test);

	piodma_test_submit(test, t, SZ_8K, SZ_4K);
	apple_piodma_issue_pending(&t->piodma.vc.chan);
	KUNIT_EXPECT_TRUE(test, piodma_test_reg(t, APPLE_PIODMA_REG_COMMAND) &
			  APPLE_PIODMA_COMMAND_RUN);

	apple_piodma_terminate_all(&t->piodma.vc.chan);
	apple_piodma_synchronize(&t->piodma.vc.chan);
	KUNIT_EXPECT_FALSE(test, t->piodma.stopping);
	KUNIT_EXPECT_FALSE(test, t->piodma.halted);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->freed), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->callbacks), 0);
}

/*
 * An engine that does not stop: synchronize waits, and keeps the request,
 * until the engine is seen stopped.
 */
static void piodma_terminate_unconfirmed_test(struct kunit *test)
{
	struct piodma_test *t = piodma_test_alloc(test);
	struct task_struct *task;

	piodma_test_submit(test, t, SZ_8K, SZ_4K);
	apple_piodma_issue_pending(&t->piodma.vc.chan);
	piodma_test_set_stuck(t, true);
	apple_piodma_terminate_all(&t->piodma.vc.chan);
	KUNIT_EXPECT_TRUE(test, t->piodma.stopping);

	task = kthread_run(piodma_test_synchronize_fn, t, "piodma-test-sync");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	t->sync_started = true;
	/* Several stop attempts, each failing. */
	KUNIT_EXPECT_FALSE(test, piodma_test_synced(t, 5 * APPLE_PIODMA_RESET_RETRY_MS));
	KUNIT_EXPECT_TRUE(test, t->piodma.stopping);
	KUNIT_EXPECT_TRUE(test, t->piodma.halted);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->freed), 0);

	piodma_test_set_stuck(t, false);
	KUNIT_EXPECT_TRUE(test, piodma_test_synced(t, PIODMA_TEST_WAIT_MS));
	KUNIT_EXPECT_FALSE(test, t->piodma.stopping);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->freed), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->callbacks), 0);
}

/*
 * A request that failed on an engine that does not stop: its client is not
 * told before the engine is seen stopped, and the next request waits.
 */
static void piodma_failed_unconfirmed_test(struct kunit *test)
{
	struct piodma_test *t = piodma_test_alloc(test);
	struct apple_piodma *piodma = &t->piodma;
	struct apple_piodma_desc *first;
	u32 packet1;

	piodma_test_submit(test, t, SZ_8K, SZ_4K);
	piodma_test_submit(test, t, SZ_16K, SZ_4K);
	apple_piodma_issue_pending(&piodma->vc.chan);
	first = piodma->active;
	KUNIT_ASSERT_NOT_NULL(test, first);
	packet1 = le32_to_cpu(piodma->slot->packet[1]);

	/* An error interrupt, and the engine does not stop. */
	piodma_test_set_stuck(t, true);
	writel(BIT(1), piodma->engine + APPLE_PIODMA_REG_IRQ_STATUS);
	KUNIT_EXPECT_EQ(test, apple_piodma_irq(0, piodma), IRQ_HANDLED);
	writel(0, piodma->engine + APPLE_PIODMA_REG_IRQ_STATUS);
	KUNIT_EXPECT_PTR_EQ(test, piodma->failed, first);
	KUNIT_EXPECT_NULL(test, piodma->active);
	KUNIT_EXPECT_TRUE(test, piodma->stopping);

	flush_delayed_work(&piodma->reset_work);
	msleep(2 * APPLE_PIODMA_RESET_RETRY_MS);
	KUNIT_EXPECT_TRUE(test, piodma->stopping);
	KUNIT_EXPECT_PTR_EQ(test, piodma->failed, first);
	KUNIT_EXPECT_NULL(test, piodma->active);
	KUNIT_EXPECT_FALSE(test, piodma_test_reg(t, APPLE_PIODMA_REG_COMMAND) &
			   APPLE_PIODMA_COMMAND_RUN);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(piodma->slot->packet[1]), packet1);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->callbacks), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->freed), 0);

	/* Seen stopped: the failure is reported and the next request runs. */
	piodma_test_set_stuck(t, false);
	flush_delayed_work(&piodma->reset_work);
	KUNIT_EXPECT_FALSE(test, piodma->stopping);
	KUNIT_EXPECT_NULL(test, piodma->failed);
	KUNIT_EXPECT_NOT_NULL(test, piodma->active);
	KUNIT_EXPECT_PTR_NE(test, piodma->active, first);
	KUNIT_EXPECT_TRUE(test, piodma_test_reg(t, APPLE_PIODMA_REG_COMMAND) &
			  APPLE_PIODMA_COMMAND_RUN);
	KUNIT_EXPECT_TRUE(test, piodma_test_wait(&t->callbacks, 1));
	KUNIT_EXPECT_EQ(test, t->result, DMA_TRANS_ABORTED);
	KUNIT_EXPECT_TRUE(test, piodma_test_wait(&t->freed, 1));
}

/* Terminating a failed request on an engine that does not stop holds it. */
static void piodma_failed_terminate_test(struct kunit *test)
{
	struct piodma_test *t = piodma_test_alloc(test);
	struct apple_piodma *piodma = &t->piodma;
	struct task_struct *task;

	piodma_test_submit(test, t, SZ_8K, SZ_4K);
	apple_piodma_issue_pending(&piodma->vc.chan);
	piodma_test_set_stuck(t, true);
	writel(BIT(1), piodma->engine + APPLE_PIODMA_REG_IRQ_STATUS);
	apple_piodma_irq(0, piodma);
	writel(0, piodma->engine + APPLE_PIODMA_REG_IRQ_STATUS);
	apple_piodma_terminate_all(&piodma->vc.chan);
	KUNIT_EXPECT_NULL(test, piodma->failed);

	task = kthread_run(piodma_test_synchronize_fn, t, "piodma-test-sync");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	t->sync_started = true;
	KUNIT_EXPECT_FALSE(test, piodma_test_synced(t, 3 * APPLE_PIODMA_RESET_RETRY_MS));
	KUNIT_EXPECT_EQ(test, atomic_read(&t->freed), 0);

	piodma_test_set_stuck(t, false);
	KUNIT_EXPECT_TRUE(test, piodma_test_synced(t, PIODMA_TEST_WAIT_MS));
	KUNIT_EXPECT_EQ(test, atomic_read(&t->freed), 1);
	/* A terminated request's client is not called back. */
	KUNIT_EXPECT_EQ(test, atomic_read(&t->callbacks), 0);
}

struct piodma_link_mock {
	struct device dev;
	struct apple_piodma *piodma;
	int holds;
	int gets;
	int puts;
	int running_on_put;
	int fail_ret;
};

static int piodma_test_link_get(struct device *host)
{
	struct piodma_link_mock *m = container_of(host, struct piodma_link_mock, dev);

	m->gets++;
	if (m->fail_ret)
		return m->fail_ret;
	m->holds++;
	return 0;
}

static void piodma_test_link_put(struct device *host)
{
	struct piodma_link_mock *m = container_of(host, struct piodma_link_mock, dev);

	if (m->piodma &&
	    (readl(m->piodma->engine + APPLE_PIODMA_REG_COMMAND) &
	     APPLE_PIODMA_COMMAND_RUN))
		m->running_on_put++;
	m->puts++;
	m->holds--;
}

/*
 * Address-width parsing and IOMMU aperture validation:
 * - T8132's 1 TiB+ PCIe DART window is refused cleanly with -EOPNOTSUPP;
 * - low 36-bit windows (T8122, T6041) and unforced apertures pass;
 * - out-of-range apple,address-bits values are rejected with -EINVAL.
 */
static void piodma_aperture_validation_test(struct kunit *test)
{
	__be32 bits_35 = cpu_to_be32(35);
	__be32 bits_36 = cpu_to_be32(36);
	__be32 bits_42 = cpu_to_be32(42);
	__be32 bits_43 = cpu_to_be32(43);
	struct property prop = { .name = "apple,address-bits",
				 .length = sizeof(bits_36) };
	struct device_node np = {};
	struct device dev = { .of_node = &np };
	u32 addr_bits = 0;

	/* Absent property defaults to the 36-bit packet width. */
	KUNIT_EXPECT_EQ(test, apple_piodma_parse_addr_bits(&dev, &addr_bits), 0);
	KUNIT_EXPECT_EQ(test, addr_bits, APPLE_PIODMA_PACKET_BITS);

	/* Valid 36-bit and 42-bit hardware widths are accepted. */
	np.properties = &prop;
	prop.value = &bits_36;
	KUNIT_EXPECT_EQ(test, apple_piodma_parse_addr_bits(&dev, &addr_bits), 0);
	KUNIT_EXPECT_EQ(test, addr_bits, 36);

	prop.value = &bits_42;
	KUNIT_EXPECT_EQ(test, apple_piodma_parse_addr_bits(&dev, &addr_bits), 0);
	KUNIT_EXPECT_EQ(test, addr_bits, 42);

	/* Out-of-range widths are rejected. */
	prop.value = &bits_35;
	KUNIT_EXPECT_EQ(test, apple_piodma_parse_addr_bits(&dev, &addr_bits), -EINVAL);
	prop.value = &bits_43;
	KUNIT_EXPECT_EQ(test, apple_piodma_parse_addr_bits(&dev, &addr_bits), -EINVAL);

	/* Unforced aperture passes. */
	KUNIT_EXPECT_EQ(test,
			apple_piodma_validate_aperture(false, 0x10000100000ULL,
						       0x1003fefffffULL,
						       APPLE_PIODMA_PACKET_MASK),
			0);
	/* T8122/T6041 low aperture passes. */
	KUNIT_EXPECT_EQ(test,
			apple_piodma_validate_aperture(true, 0, 0x3fffffffULL,
						       APPLE_PIODMA_PACKET_MASK),
			0);
	/* T8132 J713 1 TiB+ aperture is refused cleanly with -EOPNOTSUPP. */
	KUNIT_EXPECT_EQ(test,
			apple_piodma_validate_aperture(true, 0x10000100000ULL,
						       0x1003fefffffULL,
						       APPLE_PIODMA_PACKET_MASK),
			-EOPNOTSUPP);
	/* Aperture too small for the 16 KiB arena is refused. */
	KUNIT_EXPECT_EQ(test,
			apple_piodma_validate_aperture(true, 0, APPLE_PIODMA_ARENA_SIZE - 2,
						       APPLE_PIODMA_PACKET_MASK),
			-EOPNOTSUPP);
	/* Unaligned 16 KiB window starting at 4 KiB holds no 16 KiB-aligned arena. */
	KUNIT_EXPECT_EQ(test,
			apple_piodma_validate_aperture(true, SZ_4K,
						       SZ_4K + APPLE_PIODMA_ARENA_SIZE - 1,
						       APPLE_PIODMA_PACKET_MASK),
			-EOPNOTSUPP);
	/* Unaligned start with a full 16 KiB-aligned arena inside passes. */
	KUNIT_EXPECT_EQ(test,
			apple_piodma_validate_aperture(true, SZ_4K,
						       2 * APPLE_PIODMA_ARENA_SIZE - 1,
						       APPLE_PIODMA_PACKET_MASK),
			0);
	/* Aperture starting at the top edge of 36-bit reach overflows the mask. */
	KUNIT_EXPECT_EQ(test,
			apple_piodma_validate_aperture(true,
						       APPLE_PIODMA_PACKET_MASK - SZ_4K + 1,
						       APPLE_PIODMA_PACKET_MASK + SZ_16K,
						       APPLE_PIODMA_PACKET_MASK),
			-EOPNOTSUPP);
}

/*
 * Runtime PM holds the PCIe host out of ASPM L1 substates while the engine is
 * active, releases the hold on hw_init failure or suspend, and never leaks or
 * double-releases.
 */
static void piodma_pcie_link_hold_test(struct kunit *test)
{
	struct piodma_test *t = piodma_test_alloc(test);
	struct apple_piodma *piodma = &t->piodma;
	struct piodma_link_mock *mock;

	mock = kunit_kzalloc(test, sizeof(*mock), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mock);
	mock->piodma = piodma;
	dev_set_drvdata(piodma->dev, piodma);
	piodma->pcie_host = &mock->dev;
	piodma->link_get = piodma_test_link_get;
	piodma->link_put = piodma_test_link_put;

	/* Normal runtime resume acquires the hold; suspend releases it. */
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_resume(piodma->dev), 0);
	KUNIT_EXPECT_TRUE(test, piodma->link_held);
	KUNIT_EXPECT_EQ(test, mock->holds, 1);
	KUNIT_EXPECT_EQ(test, mock->gets, 1);

	/* A second resume while already held does not double-acquire. */
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_resume(piodma->dev), 0);
	KUNIT_EXPECT_EQ(test, mock->holds, 1);
	KUNIT_EXPECT_EQ(test, mock->gets, 1);

	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_suspend(piodma->dev), 0);
	KUNIT_EXPECT_FALSE(test, piodma->link_held);
	KUNIT_EXPECT_EQ(test, mock->holds, 0);
	KUNIT_EXPECT_EQ(test, mock->puts, 1);

	/* Repeated suspend does not underflow. */
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_suspend(piodma->dev), 0);
	KUNIT_EXPECT_EQ(test, mock->holds, 0);
	KUNIT_EXPECT_EQ(test, mock->puts, 1);

	/* If hw_init fails during resume, the link hold is unwound. */
	piodma_test_set_stuck(t, true);
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_resume(piodma->dev), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, piodma->link_held);
	KUNIT_EXPECT_EQ(test, mock->holds, 0);
	piodma_test_set_stuck(t, false);

	/* If link_get fails, resume fails without touching the engine. */
	mock->fail_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_resume(piodma->dev), -EBUSY);
	KUNIT_EXPECT_FALSE(test, piodma->link_held);
	KUNIT_EXPECT_EQ(test, mock->holds, 0);
	mock->fail_ret = 0;

	/*
	 * Forced suspend with an active request stops the engine before
	 * releasing the L1SS hold, refuses suspend (-EBUSY) while keeping the
	 * hold if the engine does not become idle, and replays the cut-off
	 * chunk on resume once stopped.
	 */
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_resume(piodma->dev), 0);
	{
		struct apple_piodma_desc desc = {
			.src = SZ_64K,
			.dst = SZ_128K,
			.len = SZ_4K,
		};

		piodma->active = &desc;
		piodma_test_set_stuck(t, true);
		KUNIT_EXPECT_EQ(test, apple_piodma_runtime_suspend(piodma->dev), -EBUSY);
		KUNIT_EXPECT_TRUE(test, piodma->link_held);
		KUNIT_EXPECT_EQ(test, mock->holds, 1);

		piodma_test_set_stuck(t, false);
		cancel_delayed_work_sync(&piodma->reset_work);
		KUNIT_EXPECT_EQ(test, apple_piodma_runtime_suspend(piodma->dev), 0);
		KUNIT_EXPECT_FALSE(test, piodma->link_held);
		KUNIT_EXPECT_EQ(test, mock->holds, 0);
		KUNIT_EXPECT_PTR_EQ(test, piodma->active, &desc);

		KUNIT_EXPECT_EQ(test, apple_piodma_runtime_resume(piodma->dev), 0);
		KUNIT_EXPECT_TRUE(test, piodma->link_held);
		KUNIT_EXPECT_EQ(test, mock->holds, 1);
		KUNIT_EXPECT_EQ(test,
				readl(piodma->engine + APPLE_PIODMA_REG_COMMAND) &
				APPLE_PIODMA_COMMAND_RUN,
				APPLE_PIODMA_COMMAND_RUN);

		piodma->active = NULL;
		writel(0, piodma->engine + APPLE_PIODMA_REG_COMMAND);
		KUNIT_EXPECT_EQ(test, apple_piodma_runtime_suspend(piodma->dev), 0);
		KUNIT_EXPECT_EQ(test, mock->running_on_put, 0);
	}
}

/*
 * Forced suspend timeout with an active request returns -EBUSY, keeps the L1SS
 * hold, and queues reset_work. Once the engine stops and reset_work succeeds,
 * the retained active chunk is replayed instead of stalling with active set.
 */
static void piodma_suspend_timeout_replay_test(struct kunit *test)
{
	struct piodma_test *t = piodma_test_alloc(test);
	struct apple_piodma *piodma = &t->piodma;
	struct piodma_link_mock *mock;
	struct apple_piodma_desc *active;
	u8 initial_tag;

	mock = kunit_kzalloc(test, sizeof(*mock), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mock);
	mock->piodma = piodma;
	dev_set_drvdata(piodma->dev, piodma);
	piodma->pcie_host = &mock->dev;
	piodma->link_get = piodma_test_link_get;
	piodma->link_put = piodma_test_link_put;

	KUNIT_ASSERT_EQ(test, apple_piodma_runtime_resume(piodma->dev), 0);
	piodma_test_submit(test, t, SZ_8K, SZ_4K);
	apple_piodma_issue_pending(&piodma->vc.chan);
	active = piodma->active;
	KUNIT_ASSERT_NOT_NULL(test, active);
	initial_tag = piodma->tag;
	KUNIT_EXPECT_TRUE(test, piodma_test_reg(t, APPLE_PIODMA_REG_COMMAND) &
			  APPLE_PIODMA_COMMAND_RUN);

	/* Stuck engine: suspend refuses (-EBUSY), keeps hold, queues reset_work. */
	piodma_test_set_stuck(t, true);
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_suspend(piodma->dev), -EBUSY);
	KUNIT_EXPECT_TRUE(test, piodma->link_held);
	KUNIT_EXPECT_EQ(test, mock->holds, 1);
	KUNIT_EXPECT_FALSE(test, piodma->suspended);
	KUNIT_EXPECT_TRUE(test, piodma->halted);
	KUNIT_EXPECT_TRUE(test, piodma->stopping);
	KUNIT_EXPECT_PTR_EQ(test, piodma->active, active);

	/* Engine becomes idle: reset_work re-inits and replays the retained chunk. */
	piodma_test_set_stuck(t, false);
	flush_delayed_work(&piodma->reset_work);
	KUNIT_EXPECT_FALSE(test, piodma->halted);
	KUNIT_EXPECT_FALSE(test, piodma->stopping);
	KUNIT_EXPECT_PTR_EQ(test, piodma->active, active);
	KUNIT_EXPECT_TRUE(test, piodma_test_reg(t, APPLE_PIODMA_REG_COMMAND) &
			  APPLE_PIODMA_COMMAND_RUN);
	KUNIT_EXPECT_NE(test, piodma->tag, initial_tag);

	/* Completion IRQ for the replayed chunk completes the descriptor normally. */
	writel(FIELD_PREP(APPLE_PIODMA_TAG, piodma->tag),
	       piodma->engine + APPLE_PIODMA_REG_COMPLETED_TAG);
	writel(0, piodma->engine + APPLE_PIODMA_REG_COMMAND);
	writel(APPLE_PIODMA_IRQ_COMPLETION,
	       piodma->engine + APPLE_PIODMA_REG_IRQ_STATUS);
	KUNIT_EXPECT_EQ(test, apple_piodma_irq(0, piodma), IRQ_HANDLED);
	writel(0, piodma->engine + APPLE_PIODMA_REG_IRQ_STATUS);
	KUNIT_EXPECT_NULL(test, piodma->active);
	KUNIT_EXPECT_TRUE(test, piodma_test_wait(&t->callbacks, 1));
	KUNIT_EXPECT_EQ(test, t->result, DMA_TRANS_NOERROR);
	KUNIT_EXPECT_TRUE(test, piodma_test_wait(&t->freed, 1));
	KUNIT_EXPECT_EQ(test, mock->running_on_put, 0);
}

/*
 * Reset work queued behind a failed request must not restart a queued
 * descriptor during or after a successful suspend window before resume
 * re-acquires the PCIe L1SS hold.
 */
static void piodma_suspend_reset_interleaving_test(struct kunit *test)
{
	struct piodma_test *t = piodma_test_alloc(test);
	struct apple_piodma *piodma = &t->piodma;
	struct piodma_link_mock *mock;
	struct apple_piodma_desc *first;

	mock = kunit_kzalloc(test, sizeof(*mock), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mock);
	mock->piodma = piodma;
	dev_set_drvdata(piodma->dev, piodma);
	piodma->pcie_host = &mock->dev;
	piodma->link_get = piodma_test_link_get;
	piodma->link_put = piodma_test_link_put;

	KUNIT_ASSERT_EQ(test, apple_piodma_runtime_resume(piodma->dev), 0);
	piodma_test_submit(test, t, SZ_8K, SZ_4K);
	piodma_test_submit(test, t, SZ_16K, SZ_4K);
	apple_piodma_issue_pending(&piodma->vc.chan);
	first = piodma->active;
	KUNIT_ASSERT_NOT_NULL(test, first);

	/*
	 * Error IRQ fails the first request and queues reset_work while a
	 * second descriptor is waiting. Keep stuck briefly so reset_work
	 * reschedules, then make the engine idle before suspend runs.
	 */
	piodma_test_set_stuck(t, true);
	writel(BIT(1), piodma->engine + APPLE_PIODMA_REG_IRQ_STATUS);
	KUNIT_EXPECT_EQ(test, apple_piodma_irq(0, piodma), IRQ_HANDLED);
	writel(0, piodma->engine + APPLE_PIODMA_REG_IRQ_STATUS);
	KUNIT_EXPECT_PTR_EQ(test, piodma->failed, first);
	KUNIT_EXPECT_NULL(test, piodma->active);
	flush_delayed_work(&piodma->reset_work);

	/* Suspend observes idle, marks suspended, releases L1SS, cancels work. */
	piodma_test_set_stuck(t, false);
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_suspend(piodma->dev), 0);
	KUNIT_EXPECT_TRUE(test, piodma->suspended);
	KUNIT_EXPECT_TRUE(test, piodma->halted);
	KUNIT_EXPECT_FALSE(test, piodma->link_held);
	KUNIT_EXPECT_EQ(test, mock->holds, 0);
	KUNIT_EXPECT_EQ(test, mock->running_on_put, 0);
	KUNIT_EXPECT_NULL(test, piodma->active);
	KUNIT_EXPECT_FALSE(test, piodma_test_reg(t, APPLE_PIODMA_REG_COMMAND) &
			   APPLE_PIODMA_COMMAND_RUN);

	/*
	 * Even if an already-dispatched reset_work callback executes after
	 * suspend released L1SS, the suspended gate prevents re-init or queue
	 * restart while the link hold is dropped.
	 */
	apple_piodma_reset_work(&piodma->reset_work.work);
	KUNIT_EXPECT_TRUE(test, piodma->suspended);
	KUNIT_EXPECT_TRUE(test, piodma->halted);
	KUNIT_EXPECT_FALSE(test, piodma->link_held);
	KUNIT_EXPECT_NULL(test, piodma->active);
	KUNIT_EXPECT_PTR_EQ(test, piodma->failed, first);
	KUNIT_EXPECT_FALSE(test, piodma_test_reg(t, APPLE_PIODMA_REG_COMMAND) &
			   APPLE_PIODMA_COMMAND_RUN);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->callbacks), 0);

	/* Resume re-acquires L1SS, completes the failed request, and runs the second. */
	KUNIT_EXPECT_EQ(test, apple_piodma_runtime_resume(piodma->dev), 0);
	KUNIT_EXPECT_FALSE(test, piodma->suspended);
	KUNIT_EXPECT_FALSE(test, piodma->halted);
	KUNIT_EXPECT_FALSE(test, piodma->stopping);
	KUNIT_EXPECT_TRUE(test, piodma->link_held);
	KUNIT_EXPECT_EQ(test, mock->holds, 1);
	KUNIT_EXPECT_NULL(test, piodma->failed);
	KUNIT_EXPECT_NOT_NULL(test, piodma->active);
	KUNIT_EXPECT_PTR_NE(test, piodma->active, first);
	KUNIT_EXPECT_TRUE(test, piodma_test_reg(t, APPLE_PIODMA_REG_COMMAND) &
			  APPLE_PIODMA_COMMAND_RUN);
	KUNIT_EXPECT_TRUE(test, piodma_test_wait(&t->callbacks, 1));
	KUNIT_EXPECT_EQ(test, t->result, DMA_TRANS_ABORTED);
	KUNIT_EXPECT_TRUE(test, piodma_test_wait(&t->freed, 1));
	KUNIT_EXPECT_EQ(test, mock->running_on_put, 0);
}

static struct kunit_case apple_piodma_stop_test_cases[] = {
	KUNIT_CASE(piodma_terminate_stopped_test),
	KUNIT_CASE_SLOW(piodma_terminate_unconfirmed_test),
	KUNIT_CASE_SLOW(piodma_failed_unconfirmed_test),
	KUNIT_CASE_SLOW(piodma_failed_terminate_test),
	KUNIT_CASE(piodma_aperture_validation_test),
	KUNIT_CASE(piodma_pcie_link_hold_test),
	KUNIT_CASE(piodma_suspend_timeout_replay_test),
	KUNIT_CASE_SLOW(piodma_suspend_reset_interleaving_test),
	{}
};

static struct kunit_suite apple_piodma_stop_test_suite = {
	.name = "apple-piodma-stop",
	.exit = piodma_test_exit,
	.test_cases = apple_piodma_stop_test_cases,
};

kunit_test_suite(apple_piodma_stop_test_suite);
