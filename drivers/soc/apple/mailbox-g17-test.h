/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* CPU-only transport fault injection: normal RAM stands in for the registers.
 * The receive FIFO never empties and the send FIFO never gains space.
 */
#include <kunit/test.h>
#include <linux/irq.h>
#include <linux/kthread.h>
#include <linux/pm_runtime.h>
#include <linux/sched/signal.h>

static void apple_g17_test_rx(struct apple_mbox *mbox,
			      struct apple_mbox_msg msg, void *cookie)
{
	unsigned int *count = cookie;

	(*count)++;
}

static void apple_g17_rx_flood_bounded_test(struct kunit *test)
{
	const struct apple_mbox_hw hw = {
		.i2a_control = 0, .i2a_recv0 = 8, .i2a_recv1 = 16,
		.control_empty = BIT(17),
	};
	struct apple_mbox mbox = { .hw = &hw, .rx = apple_g17_test_rx };
	unsigned int count = 0;
	void *regs = kunit_kzalloc(test, 32, GFP_KERNEL);
	int n;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	mbox.regs = (void __iomem *)regs;
	mbox.ascwrap_v6.role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX;
	mbox.cookie = &count;
	spin_lock_init(&mbox.rx_lock);
	raw_spin_lock_init(&mbox.rx_hw_lock);
	for (n = 0; n < 64; n++)
		KUNIT_ASSERT_EQ(test, apple_mbox_poll(&mbox), APPLE_G17_MBOX_RX_BUDGET);
	KUNIT_EXPECT_EQ(test, count, 64U * APPLE_G17_MBOX_RX_BUDGET);
}

static void apple_g17_tx_stall_bounded_test(struct kunit *test)
{
	const struct apple_mbox_hw hw = { .control_full = BIT(16) };
	struct apple_mbox mbox = { .hw = &hw, .irq_send_empty = -1, .active = true };
	struct apple_mbox_msg msg = { 0 };
	void *regs = kunit_kzalloc(test, 32, GFP_KERNEL);
	int n;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	mbox.regs = (void __iomem *)regs;
	mbox.ascwrap_v6.role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX1;
	writel(BIT(16), mbox.regs);
	spin_lock_init(&mbox.tx_lock);
	for (n = 0; n < 8; n++)
		KUNIT_ASSERT_EQ(test, apple_mbox_send(&mbox, msg, true), -ETIMEDOUT);
	/* The G17 no-IRQ, non-atomic branch must sleep off-lock and expire. */
	KUNIT_EXPECT_EQ(test, apple_mbox_send(&mbox, msg, false), -ETIMEDOUT);
	mbox.active = false;
	KUNIT_EXPECT_EQ(test, apple_mbox_send(&mbox, msg, false), -ENODEV);
	mbox.active = true;
	mbox.removing = true;
	KUNIT_EXPECT_EQ(test, apple_mbox_send(&mbox, msg, false), -ENODEV);
}

/* The receive thread's minimum utilization: request validation, and applying
 * it to an RT thread (the test thread stands in) without losing its policy.
 */
static void apple_g17_rx_util_min_test(struct kunit *test)
{
	struct apple_mbox mbox = {
		.rx_util_min = -1, .rx_util_min_applied = -1,
	};

	/* A hard-IRQ receive handler has no thread to clamp, whatever the role. */
	mbox.ascwrap_v6.role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX;
	KUNIT_EXPECT_EQ(test, apple_mbox_set_rx_util_min(&mbox, 0), -EOPNOTSUPP);
	mbox.rx_threaded = true;
	if (!IS_ENABLED(CONFIG_UCLAMP_TASK)) {
		KUNIT_EXPECT_EQ(test, apple_mbox_set_rx_util_min(&mbox, 0), -EOPNOTSUPP);
		kunit_skip(test, "needs CONFIG_UCLAMP_TASK");
	}
	KUNIT_EXPECT_EQ(test, apple_mbox_set_rx_util_min(&mbox, -2), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_mbox_set_rx_util_min(&mbox, SCHED_CAPACITY_SCALE + 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, mbox.rx_util_min, -1);
#ifdef CONFIG_UCLAMP_TASK
	sched_set_fifo(current);
	KUNIT_ASSERT_EQ(test, apple_mbox_set_rx_util_min(&mbox, 256), 0);
	apple_mbox_apply_rx_util_min(&mbox);
	KUNIT_EXPECT_EQ(test, mbox.rx_util_min_applied, 256);
	KUNIT_EXPECT_EQ(test, current->policy, SCHED_FIFO);
	KUNIT_EXPECT_EQ(test, current->rt_priority, MAX_RT_PRIO / 2);
	KUNIT_EXPECT_EQ(test, (unsigned int)current->uclamp_req[UCLAMP_MIN].value, 256U);
	KUNIT_EXPECT_TRUE(test, current->uclamp_req[UCLAMP_MIN].user_defined);

	/* -1 hands the clamp back to the scheduler's RT default. */
	KUNIT_ASSERT_EQ(test, apple_mbox_set_rx_util_min(&mbox, -1), 0);
	apple_mbox_apply_rx_util_min(&mbox);
	KUNIT_EXPECT_EQ(test, mbox.rx_util_min_applied, -1);
	KUNIT_EXPECT_EQ(test, current->policy, SCHED_FIFO);
	KUNIT_EXPECT_EQ(test, current->rt_priority, MAX_RT_PRIO / 2);
	KUNIT_EXPECT_FALSE(test, current->uclamp_req[UCLAMP_MIN].user_defined);
	sched_set_normal(current, 0);
#endif
}

static void apple_g17_v8_excluded_test(struct kunit *test)
{
	const struct apple_mbox_hw hw = { .control_empty = BIT(17) };
	const struct apple_mbox_hw hw_v8 = { .control_empty = BIT(17), .is_ascwrap_v8 = true };
	struct apple_mbox mbox = { .hw = &hw };
	struct apple_mbox mbox_v8 = { .hw = &hw_v8 };

	/* ASCWrap v6 GFX/GFX1 take the threaded G17 receive handler; ASCWrap v8
	 * stays on apple_mbox_recv_irq() with apple_mbox_v8_rx_irq_guard().
	 */
	mbox.ascwrap_v6.role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX;
	KUNIT_EXPECT_TRUE(test, apple_mbox_is_g17(&mbox));
	mbox.ascwrap_v6.role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX1;
	KUNIT_EXPECT_TRUE(test, apple_mbox_is_g17(&mbox));
	mbox_v8.ascwrap_v6.role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX;
	KUNIT_EXPECT_FALSE(test, apple_mbox_is_g17(&mbox_v8));
	mbox_v8.ascwrap_v6.role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX1;
	KUNIT_EXPECT_FALSE(test, apple_mbox_is_g17(&mbox_v8));
}

struct apple_g17_fast_ctx {
	unsigned int fast_calls;
	unsigned int slow_calls;
	unsigned int remaining;
	unsigned int defer_at;
	bool finite;
	bool accept_fast;
	struct apple_mbox_msg last_slow;
};

static void apple_g17_fast_advance_fifo(struct apple_mbox *mbox,
					struct apple_g17_fast_ctx *ctx)
{
	if (!ctx->finite)
		return;
	if (ctx->remaining > 0)
		ctx->remaining--;
	if (ctx->remaining == 0)
		writel(mbox->hw->control_empty, mbox->regs + mbox->hw->i2a_control);
	else
		writeq(0x10000ULL + ctx->remaining, mbox->regs + mbox->hw->i2a_recv0);
}

static bool apple_g17_test_rx_fast(struct apple_mbox *mbox,
				   struct apple_mbox_msg msg, void *cookie)
{
	struct apple_g17_fast_ctx *ctx = cookie;

	ctx->fast_calls++;
	if (!ctx->accept_fast || (ctx->defer_at && ctx->fast_calls == ctx->defer_at))
		return false;
	apple_g17_fast_advance_fifo(mbox, ctx);
	return true;
}

static void apple_g17_test_rx_slow(struct apple_mbox *mbox,
				   struct apple_mbox_msg msg, void *cookie)
{
	struct apple_g17_fast_ctx *ctx = cookie;

	ctx->slow_calls++;
	ctx->last_slow = msg;
	apple_g17_fast_advance_fifo(mbox, ctx);
}

static void apple_g17_hardirq_fast_defer_and_flood_test(struct kunit *test)
{
	const struct apple_mbox_hw hw = {
		.i2a_control = 0, .i2a_recv0 = 8, .i2a_recv1 = 16,
		.control_empty = BIT(17),
	};
	struct apple_g17_fast_ctx ctx = { .accept_fast = true };
	struct apple_mbox mbox = {
		.hw = &hw,
		.rx = apple_g17_test_rx_slow,
		.rx_fast = apple_g17_test_rx_fast,
		.rx_threaded = true,
		.rx_util_min = -1,
		.rx_util_min_applied = -1,
		.cookie = &ctx,
	};
	void *regs = kunit_kzalloc(test, 32, GFP_KERNEL);
	unsigned int cycle;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	mbox.regs = (void __iomem *)regs;
	mbox.ascwrap_v6.role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX;
	spin_lock_init(&mbox.rx_lock);
	raw_spin_lock_init(&mbox.rx_hw_lock);

	/* Non-fast message defers cleanly to the thread in strict FIFO order. */
	ctx.accept_fast = false;
	writeq(0x12345678ULL, mbox.regs + 8);
	writel(0x20, mbox.regs + 16);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_hardirq(0, &mbox), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_TRUE(test, mbox.rx_deferred_valid);
	KUNIT_EXPECT_EQ(test, ctx.fast_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.slow_calls, 0U);
	/* Mark FIFO empty so thread delivers only the stashed deferred message. */
	writel(BIT(17), mbox.regs);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_FALSE(test, mbox.rx_deferred_valid);
	KUNIT_EXPECT_EQ(test, ctx.slow_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.last_slow.msg0, 0x12345678ULL);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, 0U);

	/* Exact-budget drain that empties the FIFO finishes in hardirq with no flood. */
	ctx = (struct apple_g17_fast_ctx){
		.accept_fast = true,
		.finite = true,
		.remaining = APPLE_G17_MBOX_RX_BUDGET,
	};
	writel(0, mbox.regs);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_hardirq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.fast_calls, (unsigned int)APPLE_G17_MBOX_RX_BUDGET);
	KUNIT_EXPECT_FALSE(test, mbox.rx_flooded);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, 0U);

	/*
	 * Finite burst exceeding one 64-message hardirq budget continues in
	 * threaded fast-path without sleeping and resets the flood streak.
	 */
	ctx = (struct apple_g17_fast_ctx){
		.accept_fast = true,
		.finite = true,
		.remaining = 150,
	};
	writel(0, mbox.regs);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_hardirq(0, &mbox), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, ctx.fast_calls, (unsigned int)APPLE_G17_MBOX_RX_BUDGET);
	KUNIT_EXPECT_TRUE(test, mbox.rx_flooded);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, 1U);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.fast_calls, 150U);
	KUNIT_EXPECT_EQ(test, ctx.slow_calls, 0U);
	KUNIT_EXPECT_FALSE(test, mbox.rx_flooded);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, 0U);

	/* Mid-burst deferral during threaded fast-drain hands off cleanly to rx(). */
	ctx = (struct apple_g17_fast_ctx){
		.accept_fast = true,
		.finite = true,
		.remaining = 100,
		.defer_at = APPLE_G17_MBOX_RX_BUDGET + 6,
	};
	writel(0, mbox.regs);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_hardirq(0, &mbox), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.fast_calls, (unsigned int)APPLE_G17_MBOX_RX_BUDGET + 6U);
	KUNIT_EXPECT_EQ(test, ctx.slow_calls, 100U - (APPLE_G17_MBOX_RX_BUDGET + 5U));
	KUNIT_EXPECT_FALSE(test, mbox.rx_deferred_valid);
	KUNIT_EXPECT_FALSE(test, mbox.rx_flooded);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, 0U);

	/*
	 * Permanently saturated FIFO drains the burst grace window on cycle 1,
	 * then stops doubling in the thread and ramps into progressive backoff.
	 */
	ctx = (struct apple_g17_fast_ctx){ .accept_fast = true };
	writel(0, mbox.regs);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_hardirq(0, &mbox), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, ctx.fast_calls, (unsigned int)APPLE_G17_MBOX_RX_BUDGET);
	KUNIT_EXPECT_TRUE(test, mbox.rx_flooded);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, 1U);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_FALSE(test, mbox.rx_flooded);
	KUNIT_EXPECT_EQ(test, ctx.fast_calls,
			(unsigned int)APPLE_G17_MBOX_RX_BURST_BATCHES *
			APPLE_G17_MBOX_RX_BUDGET);
	KUNIT_EXPECT_EQ(test, ctx.slow_calls, 0U);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak,
			(unsigned int)APPLE_G17_MBOX_RX_BURST_BATCHES);

	for (cycle = APPLE_G17_MBOX_RX_BURST_BATCHES + 1;
	     cycle <= APPLE_G17_MBOX_RX_LIGHT_BACKOFF_STREAK; cycle++) {
		ctx.fast_calls = 0;
		ctx.slow_calls = 0;
		KUNIT_EXPECT_EQ(test, apple_mbox_recv_hardirq(0, &mbox), IRQ_WAKE_THREAD);
		KUNIT_EXPECT_EQ(test, ctx.fast_calls, (unsigned int)APPLE_G17_MBOX_RX_BUDGET);
		KUNIT_EXPECT_TRUE(test, mbox.rx_flooded);
		KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
		KUNIT_EXPECT_FALSE(test, mbox.rx_flooded);
		KUNIT_EXPECT_EQ(test, ctx.fast_calls, (unsigned int)APPLE_G17_MBOX_RX_BUDGET);
		KUNIT_EXPECT_EQ(test, ctx.slow_calls, 0U);
		KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, cycle);
	}

	/* Draining to an empty FIFO resets the flood streak immediately. */
	ctx = (struct apple_g17_fast_ctx){
		.accept_fast = true,
		.finite = true,
		.remaining = 1,
	};
	writel(0, mbox.regs);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_hardirq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.fast_calls, 1U);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, 0U);

	/* Threaded-only (no rx_fast) shares the same burst grace and flood bound. */
	mbox.rx_fast = NULL;
	ctx = (struct apple_g17_fast_ctx){ .finite = true, .remaining = 150 };
	writel(0, mbox.regs);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_hardirq(0, &mbox), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.slow_calls, 150U);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak, 0U);

	ctx = (struct apple_g17_fast_ctx){ 0 };
	writel(0, mbox.regs);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.slow_calls,
			(unsigned int)APPLE_G17_MBOX_RX_BURST_BATCHES *
			APPLE_G17_MBOX_RX_BUDGET);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak,
			(unsigned int)APPLE_G17_MBOX_RX_BURST_BATCHES);
	ctx.slow_calls = 0;
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.slow_calls, (unsigned int)APPLE_G17_MBOX_RX_BUDGET);
	KUNIT_EXPECT_EQ(test, mbox.rx_flood_streak,
			(unsigned int)APPLE_G17_MBOX_RX_BURST_BATCHES + 1U);
}

struct apple_v4_burst_ctx {
	struct apple_mbox_msg seen[8];
	unsigned int count;
	unsigned int remaining;
};

static void apple_v4_burst_load(struct apple_mbox *mbox, unsigned int idx)
{
	writeq(0x1000ULL + idx, mbox->regs + mbox->hw->i2a_recv0);
	writeq(0x20U + idx, mbox->regs + mbox->hw->i2a_recv1);
	writel(0, mbox->regs + mbox->hw->i2a_control);
}

static void apple_v4_burst_rx(struct apple_mbox *mbox,
			      struct apple_mbox_msg msg, void *cookie)
{
	struct apple_v4_burst_ctx *ctx = cookie;

	if (ctx->count < ARRAY_SIZE(ctx->seen))
		ctx->seen[ctx->count] = msg;
	ctx->count++;
	ctx->remaining--;
	if (ctx->remaining)
		apple_v4_burst_load(mbox, ctx->count);
	else
		writel(mbox->hw->control_empty, mbox->regs + mbox->hw->i2a_control);
}

static void apple_v4_outer_lock_drain_test(struct kunit *test)
{
	struct apple_mbox mbox_m3 = { .hw = &apple_mbox_m3_hw };
	struct apple_mbox mbox_g17 = {
		.hw = &apple_mbox_t8140_ascwrap_v6_hw,
		.ascwrap_v6 = { .role = APPLE_MBOX_ASCWRAP_V6_ROLE_GFX },
	};
	struct apple_mbox mbox_threaded = {
		.hw = &apple_mbox_asc_hw,
		.rx_threaded = true,
	};
	struct apple_v4_burst_ctx ctx = { .remaining = 8 };
	struct apple_mbox mbox = {
		.hw = &apple_mbox_asc_hw,
		.rx = apple_v4_burst_rx,
		.cookie = &ctx,
		.active = true,
	};
	struct apple_mbox_msg popped;
	void *regs = kunit_kzalloc(test, APPLE_ASC_MBOX_I2A_RECV1 + sizeof(u64),
				   GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	mbox.regs = (void __iomem *)regs;
	spin_lock_init(&mbox.rx_lock);
	raw_spin_lock_init(&mbox.rx_hw_lock);

	KUNIT_EXPECT_TRUE(test, apple_mbox_rx_uses_outer_lock(&mbox));
	KUNIT_EXPECT_FALSE(test, apple_mbox_rx_uses_outer_lock(&mbox_m3));
	KUNIT_EXPECT_FALSE(test, apple_mbox_rx_uses_outer_lock(&mbox_g17));
	KUNIT_EXPECT_FALSE(test, apple_mbox_rx_uses_outer_lock(&mbox_threaded));

	/* Drain an 8-message ASC v4 burst in FIFO order under rx_lock alone. */
	apple_v4_burst_load(&mbox, 0);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_irq(0, &mbox), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.count, 8U);
	for (i = 0; i < 8; i++) {
		KUNIT_EXPECT_EQ(test, ctx.seen[i].msg0, 0x1000ULL + i);
		KUNIT_EXPECT_EQ(test, ctx.seen[i].msg1, 0x20U + i);
	}
	/* Empty FIFO returns 0 on explicit poll, poll_one, and recv_nowait. */
	KUNIT_EXPECT_EQ(test, apple_mbox_poll(&mbox), 0);
	KUNIT_EXPECT_EQ(test, apple_mbox_poll_one(&mbox), 0);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_nowait(&mbox, &popped), 0);

	/* poll_one and recv_nowait each pop one message cleanly on ASC v4. */
	ctx.count = 0;
	ctx.remaining = 1;
	apple_v4_burst_load(&mbox, 3);
	KUNIT_EXPECT_EQ(test, apple_mbox_poll_one(&mbox), 1);
	KUNIT_EXPECT_EQ(test, ctx.count, 1U);
	KUNIT_EXPECT_EQ(test, ctx.seen[0].msg0, 0x1003ULL);
	KUNIT_EXPECT_EQ(test, ctx.seen[0].msg1, 0x23U);

	apple_v4_burst_load(&mbox, 5);
	KUNIT_EXPECT_EQ(test, apple_mbox_recv_nowait(&mbox, &popped), 1);
	KUNIT_EXPECT_EQ(test, popped.msg0, 0x1005ULL);
	KUNIT_EXPECT_EQ(test, popped.msg1, 0x25U);
}

struct apple_mbox_sigkill_ctx {
	struct apple_mbox *mbox;
	struct apple_mbox_msg msg;
	struct completion ready;
	struct completion go;
	struct completion done;
	int ret;
};

static int apple_mbox_sigkill_sender(void *data)
{
	struct apple_mbox_sigkill_ctx *ctx = data;

	allow_signal(SIGKILL);
	complete(&ctx->ready);
	wait_for_completion(&ctx->go);
	ctx->ret = apple_mbox_send(ctx->mbox, ctx->msg, false);
	complete(&ctx->done);
	return 0;
}

static void apple_mbox_tx_wait_ignores_sigkill_test(struct kunit *test)
{
	const struct apple_mbox_hw hw = {
		.a2i_control = 0,
		.a2i_send0 = 8,
		.a2i_send1 = 16,
		.control_full = BIT(16),
	};
	struct apple_mbox mbox = {
		.hw = &hw,
		.irq_send_empty = 0,
		.tx_irq_unmasked = true,
		.active = true,
	};
	struct apple_mbox_sigkill_ctx ctx = {
		.mbox = &mbox,
		.msg = { .msg0 = 0x008300000000000aULL, .msg1 = 0x21 },
		.ret = -EINVAL,
	};
	struct task_struct *task;
	void *regs = kunit_kzalloc(test, 32, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, regs);
	mbox.regs = (void __iomem *)regs;
	writel(BIT(16), mbox.regs);
	spin_lock_init(&mbox.tx_lock);
	init_completion(&mbox.tx_empty);
	init_completion(&ctx.ready);
	init_completion(&ctx.go);
	init_completion(&ctx.done);

	task = kthread_create(apple_mbox_sigkill_sender, &ctx,
			      "mbox-sigkill-kunit");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	get_task_struct(task);
	wake_up_process(task);

	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx.ready, 2 * HZ), 0UL);
	send_sig(SIGKILL, task, 1);
	complete(&ctx.go);

	/* Pending SIGKILL must not abort the TX FIFO wait with -ERESTARTSYS. */
	msleep(20);
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx.done));

	writel(0, mbox.regs);
	complete_all(&mbox.tx_empty);

	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx.done, 2 * HZ), 0UL);
	put_task_struct(task);

	KUNIT_EXPECT_EQ(test, ctx.ret, 0);
	KUNIT_EXPECT_EQ(test, readq_relaxed(mbox.regs + hw.a2i_send0), ctx.msg.msg0);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_MBOX_MSG1_MSG,
					readq_relaxed(mbox.regs + hw.a2i_send1)),
			ctx.msg.msg1);
}

struct apple_mbox_link_test_ctx {
	struct platform_device *supplier;
	struct platform_device *consumer;
	struct apple_mbox_priv priv;
	struct apple_mbox *got;
	int consumer_probe_ret;
};

static struct apple_mbox_link_test_ctx *apple_mbox_link_ctx;

static int apple_mbox_test_supplier_probe(struct platform_device *pdev)
{
	apple_mbox_link_ctx->priv.mbox.dev = &pdev->dev;
	platform_set_drvdata(pdev, &apple_mbox_link_ctx->priv.mbox);
	return apple_mbox_register_provider(&apple_mbox_link_ctx->priv);
}

static void apple_mbox_test_supplier_remove(struct platform_device *pdev)
{
	apple_mbox_unregister_provider(&apple_mbox_link_ctx->priv);
	platform_set_drvdata(pdev, NULL);
}

static struct platform_driver apple_mbox_test_supplier_drv = {
	.driver = { .name = "apple-mbox-kunit-supplier" },
	.probe = apple_mbox_test_supplier_probe,
	.remove = apple_mbox_test_supplier_remove,
};

static int apple_mbox_test_consumer_probe(struct platform_device *pdev)
{
	apple_mbox_link_ctx->got = apple_mbox_get_from_pdev(&pdev->dev,
							    apple_mbox_link_ctx->supplier);
	return apple_mbox_link_ctx->consumer_probe_ret;
}

static struct platform_driver apple_mbox_test_consumer_drv = {
	.driver = { .name = "apple-mbox-kunit-consumer" },
	.probe = apple_mbox_test_consumer_probe,
};

static void apple_mbox_test_pdev_unregister(void *data)
{
	platform_device_unregister(data);
}

static void apple_mbox_test_pdrv_unregister(void *data)
{
	platform_driver_unregister(data);
}

static void apple_mbox_test_link_ctx_clear(void *data)
{
	apple_mbox_link_ctx = NULL;
}

static bool apple_mbox_test_device_bound(struct device *dev)
{
	bool bound;

	device_lock(dev);
	bound = device_is_bound(dev);
	device_unlock(dev);
	return bound;
}

static void apple_mbox_devlink_supplier_state_test(struct kunit *test)
{
	struct apple_mbox_link_test_ctx *ctx;
	struct apple_mbox *got;

	KUNIT_EXPECT_TRUE(test, apple_mbox_driver.driver.suppress_bind_attrs);
	KUNIT_EXPECT_NULL(test, apple_mbox_driver.remove);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	apple_mbox_link_ctx = ctx;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_test_link_ctx_clear, NULL));

	ctx->supplier = platform_device_register_simple("apple-mbox-kunit-supplier",
							PLATFORM_DEVID_NONE, NULL, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctx->supplier));
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_test_pdev_unregister,
						  ctx->supplier));

	ctx->consumer = platform_device_register_simple("apple-mbox-kunit-consumer",
							PLATFORM_DEVID_NONE, NULL, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctx->consumer));
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_test_pdev_unregister,
						  ctx->consumer));

	/* Unregistered supplier must defer even if drvdata were populated. */
	platform_set_drvdata(ctx->supplier, &ctx->priv.mbox);
	got = apple_mbox_get_from_pdev(&ctx->consumer->dev, ctx->supplier);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(got), -EPROBE_DEFER);
	KUNIT_EXPECT_TRUE(test, list_empty(&ctx->supplier->dev.links.consumers));
	platform_set_drvdata(ctx->supplier, NULL);

	/* Self-link must fail with -EINVAL without locking. */
	got = apple_mbox_get_from_pdev(&ctx->supplier->dev, ctx->supplier);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(got), -EINVAL);

	/* Bind supplier via real platform_driver and register provider. */
	KUNIT_ASSERT_EQ(test, 0, platform_driver_register(&apple_mbox_test_supplier_drv));
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_test_pdrv_unregister,
						  &apple_mbox_test_supplier_drv));
	KUNIT_ASSERT_TRUE(test, apple_mbox_test_device_bound(&ctx->supplier->dev));

	/* Consumer probe deferral must auto-remove the device link. */
	ctx->consumer_probe_ret = -EPROBE_DEFER;
	KUNIT_ASSERT_EQ(test, 0, platform_driver_register(&apple_mbox_test_consumer_drv));
	KUNIT_EXPECT_PTR_EQ(test, ctx->got, &ctx->priv.mbox);
	KUNIT_EXPECT_FALSE(test, apple_mbox_test_device_bound(&ctx->consumer->dev));
	KUNIT_EXPECT_TRUE(test, list_empty(&ctx->supplier->dev.links.consumers));
	platform_driver_unregister(&apple_mbox_test_consumer_drv);

	/* Consumer bind keeps link; consumer unbind auto-removes it. */
	ctx->got = NULL;
	ctx->consumer_probe_ret = 0;
	KUNIT_ASSERT_EQ(test, 0, platform_driver_register(&apple_mbox_test_consumer_drv));
	KUNIT_EXPECT_PTR_EQ(test, ctx->got, &ctx->priv.mbox);
	KUNIT_EXPECT_TRUE(test, apple_mbox_test_device_bound(&ctx->consumer->dev));
	KUNIT_EXPECT_FALSE(test, list_empty(&ctx->supplier->dev.links.consumers));
	platform_driver_unregister(&apple_mbox_test_consumer_drv);
	KUNIT_EXPECT_FALSE(test, apple_mbox_test_device_bound(&ctx->consumer->dev));
	KUNIT_EXPECT_TRUE(test, list_empty(&ctx->supplier->dev.links.consumers));

	/* Unregistering the provider blocks lookups without adding a link. */
	apple_mbox_unregister_provider(&ctx->priv);
	got = apple_mbox_get_from_pdev(&ctx->consumer->dev, ctx->supplier);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(got), -EPROBE_DEFER);
	KUNIT_EXPECT_TRUE(test, list_empty(&ctx->supplier->dev.links.consumers));
}

static irqreturn_t apple_mbox_kunit_dummy_irq(int irq, void *data)
{
	return IRQ_NONE;
}

struct apple_mbox_kunit_irq {
	int irq;
	void *dev_id;
};

static void apple_mbox_kunit_free_irq(void *data)
{
	struct apple_mbox_kunit_irq *ki = data;

	free_irq(ki->irq, ki->dev_id);
}

static void apple_mbox_kunit_free_irq_desc(void *data)
{
	irq_free_desc((unsigned long)data);
}

static void apple_mbox_kunit_pm_disable(void *data)
{
	pm_runtime_disable(data);
}

struct apple_mbox_stop_sender_ctx {
	struct apple_mbox *mbox;
	struct apple_mbox_msg msg;
	struct task_struct *task;
	struct completion ready;
	struct completion done;
	bool started;
	int ret;
};

static int apple_mbox_stop_sender_fn(void *data)
{
	struct apple_mbox_stop_sender_ctx *ctx = data;

	complete(&ctx->ready);
	ctx->ret = apple_mbox_send(ctx->mbox, ctx->msg, false);
	complete(&ctx->done);
	return 0;
}

static void apple_mbox_stop_sender_cleanup(void *data)
{
	struct apple_mbox_stop_sender_ctx *ctx = data;

	if (ctx->started) {
		apple_mbox_stop(ctx->mbox);
		wait_for_completion_timeout(&ctx->done, 2 * HZ);
	} else {
		kthread_stop(ctx->task);
	}
	put_task_struct(ctx->task);
}

/*
 * apple_mbox_stop() must mask and drain an unmasked IRQF_NO_SUSPEND TX-empty
 * interrupt left armed by a waiting sender, abort the woken sender with
 * -ENODEV so it cannot loop and re-unmask irq_send_empty while the FIFO stays
 * full, and remain idempotent on repeated stops.
 */
static void apple_mbox_stop_masks_tx_irq_test(struct kunit *test)
{
	static const struct apple_mbox_hw hw = {
		.a2i_control = 0,
		.a2i_send0 = 8,
		.a2i_send1 = 16,
		.control_full = BIT(16),
	};
	struct apple_mbox_stop_sender_ctx *sender;
	struct platform_device *pdev;
	struct apple_mbox_kunit_irq *ki;
	struct apple_mbox *mbox;
	struct irq_data *irqd;
	void *regs;
	unsigned int i;
	int irq;

	pdev = platform_device_register_simple("apple-mbox-kunit-stop",
					       PLATFORM_DEVID_NONE, NULL, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pdev));
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_test_pdev_unregister, pdev));

	pm_runtime_enable(&pdev->dev);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_kunit_pm_disable, &pdev->dev));
	KUNIT_ASSERT_GE(test, pm_runtime_get_sync(&pdev->dev), 0);

	irq = irq_alloc_desc(0);
	KUNIT_ASSERT_GT(test, irq, 0);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_kunit_free_irq_desc,
						  (void *)(unsigned long)irq));
	irq_set_chip_and_handler(irq, &dummy_irq_chip, handle_simple_irq);

	regs = kunit_kzalloc(test, 32, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	writel(BIT(16), (void __iomem *)regs);

	mbox = kunit_kzalloc(test, sizeof(*mbox), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mbox);
	ki = kunit_kzalloc(test, sizeof(*ki), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ki);
	sender = kunit_kzalloc(test, sizeof(*sender), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sender);
	ki->irq = irq;
	ki->dev_id = mbox;

	KUNIT_ASSERT_EQ(test, 0,
			request_irq(irq, apple_mbox_kunit_dummy_irq,
				    IRQF_NO_AUTOEN | IRQF_NO_SUSPEND,
				    "apple-mbox-kunit", mbox));
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_kunit_free_irq, ki));

	irqd = irq_get_irq_data(irq);
	KUNIT_ASSERT_NOT_NULL(test, irqd);
	KUNIT_ASSERT_TRUE(test, irqd_irq_disabled(irqd));

	mbox->dev = &pdev->dev;
	mbox->hw = &hw;
	mbox->regs = (void __iomem *)regs;
	mbox->irq_recv_not_empty = -ENXIO;
	mbox->irq_send_empty = irq;
	mbox->active = true;
	mutex_init(&mbox->lifecycle_lock);
	spin_lock_init(&mbox->tx_lock);
	init_completion(&mbox->tx_empty);

	sender->mbox = mbox;
	sender->msg.msg0 = 0xdeadbeefULL;
	sender->msg.msg1 = 0x1;
	sender->ret = -EINVAL;
	init_completion(&sender->ready);
	init_completion(&sender->done);

	sender->task = kthread_create(apple_mbox_stop_sender_fn, sender,
				      "mbox-stop-kunit");
	KUNIT_ASSERT_FALSE(test, IS_ERR(sender->task));
	get_task_struct(sender->task);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, apple_mbox_stop_sender_cleanup,
						  sender));
	sender->started = true;
	wake_up_process(sender->task);

	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&sender->ready, 2 * HZ), 0UL);
	for (i = 0; i < 200; i++) {
		unsigned long flags;
		bool unmasked;

		spin_lock_irqsave(&mbox->tx_lock, flags);
		unmasked = mbox->tx_irq_unmasked;
		spin_unlock_irqrestore(&mbox->tx_lock, flags);
		if (unmasked)
			break;
		usleep_range(5000, 6000);
	}
	KUNIT_ASSERT_FALSE(test, irqd_irq_disabled(irqd));

	/*
	 * Stop while the TX FIFO stays full: the woken sender must observe
	 * !mbox->active under tx_lock and return -ENODEV without re-enabling
	 * irq_send_empty.
	 */
	apple_mbox_stop(mbox);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&sender->done, 2 * HZ), 0UL);
	KUNIT_EXPECT_EQ(test, sender->ret, -ENODEV);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(mbox->active));
	KUNIT_EXPECT_FALSE(test, mbox->tx_irq_unmasked);
	KUNIT_EXPECT_TRUE(test, irqd_irq_disabled(irqd));
	KUNIT_EXPECT_TRUE(test, completion_done(&mbox->tx_empty));

	/* A new send after stop must fail immediately and keep the IRQ masked. */
	KUNIT_EXPECT_EQ(test, apple_mbox_send(mbox, sender->msg, false), -ENODEV);
	KUNIT_EXPECT_TRUE(test, irqd_irq_disabled(irqd));

	/* Repeated stop is a no-op and must not increment disable depth past 1. */
	apple_mbox_stop(mbox);
	enable_irq(irq);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irqd));
	disable_irq(irq);
	KUNIT_EXPECT_TRUE(test, irqd_irq_disabled(irqd));
}

static struct kunit_case apple_g17_stall_cases[] = {
	KUNIT_CASE(apple_g17_rx_flood_bounded_test),
	KUNIT_CASE(apple_g17_hardirq_fast_defer_and_flood_test),
	KUNIT_CASE(apple_g17_v8_excluded_test),
	KUNIT_CASE(apple_g17_tx_stall_bounded_test),
	KUNIT_CASE(apple_mbox_tx_wait_ignores_sigkill_test),
	KUNIT_CASE(apple_g17_rx_util_min_test),
	KUNIT_CASE(apple_v4_outer_lock_drain_test),
	KUNIT_CASE(apple_mbox_devlink_supplier_state_test),
	KUNIT_CASE(apple_mbox_stop_masks_tx_irq_test),
	{ }
};
static struct kunit_suite apple_g17_stall_suite = {
	.name = "apple_mbox_g17_stall",
	.test_cases = apple_g17_stall_cases,
};
kunit_test_suite(apple_g17_stall_suite);
