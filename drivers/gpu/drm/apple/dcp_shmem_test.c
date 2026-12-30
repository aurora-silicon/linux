// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by dcp.c to verify coherent DMA lifecycle of the 1 MiB dcp->shmem
 * arena across unbind, devres probe rollback, retain_dma, shutdown with dark
 * display domains, hibernation restart reuse, non-hibernation reinit, and
 * 13.5 coprocessor quiescing before RTKit/shmem release.
 */
#include <kunit/platform_device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/dma-mapping.h>

enum dcp_shmem_test_op {
	DCP_SHMEM_OP_RAISE = 1,
	DCP_SHMEM_OP_RESTORE_AUTO,
	DCP_SHMEM_OP_A500,
	DCP_SHMEM_OP_IDLE,
	DCP_SHMEM_OP_IDLE_UNDO,
	DCP_SHMEM_OP_MBOX_OFF,
	DCP_SHMEM_OP_RTKIT_FREE,
	DCP_SHMEM_OP_RTKIT_RETAIN,
};

struct dcp_shmem_test_ctx {
	struct platform_device *pdev;
	struct apple_dcp *dcp;
	u32 coproc_regs[0x50 / sizeof(u32)];
	unsigned int rtkit_free_calls;
	unsigned int rtkit_retain_calls;
	unsigned int retain_session_calls;
	unsigned int send_calls;
	u8 last_send_ep;
	u64 last_send_msg;
	bool shmem_alive_during_rtkit_free;
	bool domains_off;
	enum dcp_coproc_power coproc_power;
	bool coproc_auto_enable;
	bool clear_run_on_idle_fail;
	bool crash_on_idle_fail;
	bool system_running;
	int retain_session_ret;
	int raise_ret;
	int idle_ret;
	enum dcp_shmem_test_op ops[16];
	unsigned int nops;
};

static void dcp_shmem_test_push(struct dcp_shmem_test_ctx *ctx,
				enum dcp_shmem_test_op op)
{
	if (ctx->nops < ARRAY_SIZE(ctx->ops))
		ctx->ops[ctx->nops++] = op;
}

static struct dcp_shmem_test_ctx *dcp_shmem_test_current(struct kunit **out)
{
	struct kunit *test = kunit_get_current_test();

	if (out)
		*out = test;
	return test ? test->priv : NULL;
}

static void dcp_shmem_test_rtkit_free(struct apple_rtkit *rtk, bool retain)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_NOT_NULL(test, rtk);
	ctx->shmem_alive_during_rtkit_free = !!ctx->dcp->shmem;
	if (retain) {
		ctx->rtkit_retain_calls++;
		dcp_shmem_test_push(ctx, DCP_SHMEM_OP_RTKIT_RETAIN);
	} else {
		ctx->rtkit_free_calls++;
		dcp_shmem_test_push(ctx, DCP_SHMEM_OP_RTKIT_FREE);
	}
}

static int dcp_shmem_test_retain_live_session(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->retain_session_calls++;
	if (ctx->retain_session_ret)
		return ctx->retain_session_ret;
	WRITE_ONCE(dcp->retain_dma, true);
	return 0;
}

static int dcp_shmem_test_a500(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_shmem_test_push(ctx, DCP_SHMEM_OP_A500);
	return 0;
}

static int dcp_shmem_test_rtkit_idle(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_shmem_test_push(ctx, DCP_SHMEM_OP_IDLE);
	if (ctx->idle_ret) {
		if (ctx->clear_run_on_idle_fail)
			ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] = 0;
		if (ctx->crash_on_idle_fail)
			WRITE_ONCE(dcp->crashed, true);
	}
	return ctx->idle_ret;
}

static void dcp_shmem_test_idle_undo(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_shmem_test_push(ctx, DCP_SHMEM_OP_IDLE_UNDO);
}

static void dcp_shmem_test_mailbox_off(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_shmem_test_push(ctx, DCP_SHMEM_OP_MBOX_OFF);
}

static bool dcp_shmem_test_shutdown_domains_off(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	return ctx->domains_off;
}

static enum dcp_coproc_power dcp_shmem_test_coproc_power_state(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	return ctx->coproc_power;
}

static int dcp_shmem_test_coproc_raise_retained(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);
	bool had_auto = ctx->coproc_power == DCP_COPROC_POWER_RETAINED ||
			ctx->coproc_auto_enable;

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_shmem_test_push(ctx, DCP_SHMEM_OP_RAISE);
	if (ctx->raise_ret < 0)
		return ctx->raise_ret;
	ctx->coproc_power = DCP_COPROC_POWER_FULL;
	ctx->coproc_auto_enable = false;
	return had_auto ? 1 : 0;
}

static void dcp_shmem_test_coproc_restore_auto(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_shmem_test_push(ctx, DCP_SHMEM_OP_RESTORE_AUTO);
	ctx->coproc_auto_enable = true;
}

static bool dcp_shmem_test_system_running(void)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(NULL);

	return ctx ? ctx->system_running : true;
}

static int dcp_shmem_test_send(struct apple_dcp *dcp, u8 endpoint, u64 message)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->send_calls++;
	ctx->last_send_ep = endpoint;
	ctx->last_send_msg = message;
	return 0;
}

static void dcp_shmem_test_release_session(void *data)
{
	struct device *dev = data;
	struct dcp_session_ref *session, *next;
	LIST_HEAD(released);
	unsigned long flags;

	spin_lock_irqsave(&dcp_retained_sessions_lock, flags);
	list_for_each_entry_safe(session, next, &dcp_retained_sessions, link) {
		if (session->dev == dev)
			list_move_tail(&session->link, &released);
	}
	spin_unlock_irqrestore(&dcp_retained_sessions_lock, flags);

	list_for_each_entry_safe(session, next, &released, link) {
		list_del(&session->link);
		dcp_retain_live_session_abort(session);
	}
}

static void dcp_shmem_test_reclaim(void *data)
{
	struct apple_dcp *dcp = data;

	iomfb_free_shmem(dcp);
}

static struct dcp_shmem_test_ctx *dcp_shmem_test_setup(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx;
	struct platform_device *pdev;
	struct apple_dcp *dcp;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = ctx;

	pdev = kunit_platform_device_alloc(test, "apple-dcp-shmem-test",
					   PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, pdev), 0);

	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	KUNIT_ASSERT_EQ(test, ret, 0);

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = &pdev->dev;
	dcp->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	dcp->rtk = (struct apple_rtkit *)0x1;
	dcp->test_send = dcp_shmem_test_send;
	init_waitqueue_head(&dcp->channels_idle_wq);

	/* Guarantee no leaked 1 MiB DMA buffer or session ref on test exit. */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dcp_shmem_test_reclaim,
						  dcp),
			0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  dcp_shmem_test_release_session,
						  &pdev->dev),
			0);

	ctx->pdev = pdev;
	ctx->dcp = dcp;
	ctx->coproc_power = DCP_COPROC_POWER_FULL;
	ctx->system_running = true;

	kunit_activate_static_stub(test, dcp_rtkit_free,
				   dcp_shmem_test_rtkit_free);
	kunit_activate_static_stub(test, dcp_shutdown_domains_off,
				   dcp_shmem_test_shutdown_domains_off);
	kunit_activate_static_stub(test, dcp_coproc_power_state,
				   dcp_shmem_test_coproc_power_state);
	kunit_activate_static_stub(test, dcp_coproc_raise_retained,
				   dcp_shmem_test_coproc_raise_retained);
	kunit_activate_static_stub(test, dcp_coproc_restore_auto,
				   dcp_shmem_test_coproc_restore_auto);
	kunit_activate_static_stub(test, dcp_system_running,
				   dcp_shmem_test_system_running);
	kunit_activate_static_stub(test, dcp_retain_live_session,
				   dcp_shmem_test_retain_live_session);
	kunit_activate_static_stub(test, dcp_s2r_13_5_a500,
				   dcp_shmem_test_a500);
	kunit_activate_static_stub(test, dcp_13_5_rtkit_idle,
				   dcp_shmem_test_rtkit_idle);
	kunit_activate_static_stub(test, dcp_s2r_idle_undo,
				   dcp_shmem_test_idle_undo);
	kunit_activate_static_stub(test, dcp_s2r_mailbox_off,
				   dcp_shmem_test_mailbox_off);
	return ctx;
}

/*
 * Normal unbind releases dcp->rtk via dcp_release_rtkit(), which must stop
 * RTKit first and then free the 1 MiB dcp->shmem buffer and clear shmem_iova.
 */
static void dcp_shmem_unbind_frees_after_rtkit_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	KUNIT_ASSERT_NE(test, dcp->shmem_iova, (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, ctx->send_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_send_ep, (u8)IOMFB_ENDPOINT);

	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_TRUE(test, ctx->shmem_alive_during_rtkit_free);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 0U);
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);

	/* Repeated call after shmem is cleared must be a safe no-op. */
	iomfb_free_shmem(dcp);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);
}

/*
 * Probe/bind rollback through devres_release_group() runs dcp_release_rtkit()
 * and must reclaim dcp->shmem before the DMA domain and context are torn down.
 */
static void dcp_shmem_probe_rollback_frees_via_devres_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *group;

	group = devres_open_group(dcp->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	KUNIT_ASSERT_EQ(test,
			devm_add_action_or_reset(dcp->dev, dcp_release_rtkit,
						 dcp),
			0);
	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	KUNIT_ASSERT_NE(test, dcp->shmem_iova, (dma_addr_t)0);

	devres_release_group(dcp->dev, group);

	KUNIT_EXPECT_TRUE(test, ctx->shmem_alive_during_rtkit_free);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 0U);
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);
}

/*
 * A retained live firmware session (retain_dma) must never free dcp->shmem
 * or drop its DART mapping on unbind.
 */
static void dcp_shmem_retain_dma_preserves_buffer_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *orig_shmem;
	dma_addr_t orig_iova;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	orig_shmem = dcp->shmem;
	orig_iova = dcp->shmem_iova;
	KUNIT_ASSERT_NOT_NULL(test, orig_shmem);
	KUNIT_ASSERT_NE(test, orig_iova, (dma_addr_t)0);

	WRITE_ONCE(dcp->retain_dma, true);
	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->quiescing));
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_PTR_EQ(test, dcp->shmem, orig_shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, orig_iova);
}

/*
 * Shutdown after display power domains and the display DART have already been
 * turned off must retain dcp->shmem rather than unmapping against a dark DART.
 */
static void dcp_shmem_shutdown_domains_off_preserves_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *orig_shmem;
	dma_addr_t orig_iova;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	orig_shmem = dcp->shmem;
	orig_iova = dcp->shmem_iova;
	KUNIT_ASSERT_NOT_NULL(test, orig_shmem);
	KUNIT_ASSERT_NE(test, orig_iova, (dma_addr_t)0);

	ctx->domains_off = true;
	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->quiescing));
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_PTR_EQ(test, dcp->shmem, orig_shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, orig_iova);
}

/*
 * Hibernation restart (DCP_HIB_RESTARTING) must reuse and zero the existing
 * dcp->shmem arena in place, while a non-hibernation restart must replace it
 * cleanly without leaking the previous allocation.
 */
static void dcp_shmem_hib_reuse_and_reinit_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *orig_shmem;
	dma_addr_t orig_iova;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	orig_shmem = dcp->shmem;
	orig_iova = dcp->shmem_iova;
	KUNIT_ASSERT_NOT_NULL(test, orig_shmem);
	KUNIT_ASSERT_NE(test, orig_iova, (dma_addr_t)0);

	if (IS_ENABLED(CONFIG_HIBERNATION)) {
		((u8 *)dcp->shmem)[0] = 0x5a;
		WRITE_ONCE(dcp->hib_phase, DCP_HIB_RESTARTING);
		KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
		KUNIT_EXPECT_PTR_EQ(test, dcp->shmem, orig_shmem);
		KUNIT_EXPECT_EQ(test, dcp->shmem_iova, orig_iova);
		KUNIT_EXPECT_EQ(test, ((u8 *)dcp->shmem)[0], (u8)0);
		KUNIT_EXPECT_EQ(test, ctx->send_calls, 2U);
		WRITE_ONCE(dcp->hib_phase, DCP_HIB_NONE);
	}

	/* Non-hibernation reinitialization frees the old buffer cleanly. */
	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	KUNIT_ASSERT_NE(test, dcp->shmem_iova, (dma_addr_t)0);

	dcp_release_rtkit(dcp);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);
}

/*
 * Releasing RTKit while the coprocessor still has CPU_CONTROL_RUN asserted
 * must fail closed into retaining live DMA rather than unmapping RTKit buffers
 * and dcp->shmem out from under a running coprocessor.
 */
static void dcp_shmem_live_coproc_retains_dma_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *orig_shmem;
	dma_addr_t orig_iova;

	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	orig_shmem = dcp->shmem;
	orig_iova = dcp->shmem_iova;
	KUNIT_ASSERT_NOT_NULL(test, orig_shmem);
	KUNIT_ASSERT_NE(test, orig_iova, (dma_addr_t)0);

	/* Even if retaining the session fails with -ENOMEM, DMA stays pinned. */
	ctx->retain_session_ret = -ENOMEM;
	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_EQ(test, ctx->retain_session_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->quiescing));
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_PTR_EQ(test, dcp->shmem, orig_shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, orig_iova);
}

/*
 * T8103 13.5 runtime unbind must A500 + idle RTKit + disable mailbox + clear
 * CPU_CONTROL_RUN and mark the session halted (refusing later re-probes or
 * component rebinds with -EBUSY because dcp_data DRAM is loaded once at boot),
 * while still allowing dcp_release_rtkit() to free RTKit buffers and dcp->shmem
 * cleanly without DART faults.
 */
static void dcp_shmem_unbind_13_5_halts_and_frees_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	struct platform_device *other;

	other = kunit_platform_device_alloc(test, "apple-dcp-shmem-other",
					    PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, other), 0);

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);

	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;

	dcp_unbind_stop_13_5(dcp);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->quiescing));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_EQ(test,
			ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL /
					 sizeof(u32)] &
				APPLE_DCP_COPROC_CPU_CONTROL_RUN,
			0U);
	KUNIT_EXPECT_FALSE(test, dcp_coproc_running(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_session_retained(dcp->dev));
	KUNIT_EXPECT_FALSE(test, dcp_session_retained(&other->dev));

	/* Repeated mark on the same device must deduplicate cleanly. */
	dcp_mark_session_halted(dcp);
	KUNIT_EXPECT_TRUE(test, dcp_session_retained(dcp->dev));

	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_TRUE(test, ctx->shmem_alive_during_rtkit_free);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->retain_session_calls, 0U);
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);

	KUNIT_ASSERT_EQ(test, ctx->nops, 5U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_SHMEM_OP_RAISE);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_SHMEM_OP_A500);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_SHMEM_OP_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_SHMEM_OP_MBOX_OFF);
	KUNIT_EXPECT_EQ(test, ctx->ops[4], DCP_SHMEM_OP_RTKIT_FREE);
}

/*
 * If 13.5 RTKit idle fails during unbind, undo AP idle, retain the live
 * session, leave CPU_CONTROL_RUN asserted, and keep both RTKit buffers and
 * dcp->shmem mapped.
 */
static void dcp_shmem_unbind_13_5_idle_fail_retains_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *orig_shmem;
	dma_addr_t orig_iova;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	orig_shmem = dcp->shmem;
	orig_iova = dcp->shmem_iova;

	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->idle_ret = -ETIME;

	dcp_unbind_stop_13_5(dcp);

	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_NE(test,
			ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL /
					 sizeof(u32)] &
				APPLE_DCP_COPROC_CPU_CONTROL_RUN,
			0U);
	KUNIT_EXPECT_EQ(test, ctx->retain_session_calls, 1U);

	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, dcp->shmem, orig_shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, orig_iova);
	KUNIT_ASSERT_EQ(test, ctx->nops, 5U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_SHMEM_OP_RAISE);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_SHMEM_OP_A500);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_SHMEM_OP_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_SHMEM_OP_IDLE_UNDO);
	KUNIT_EXPECT_EQ(test, ctx->ops[4], DCP_SHMEM_OP_RTKIT_RETAIN);
}

/*
 * During system shutdown/restart (system_state > SYSTEM_RUNNING), halting a
 * 13.5 DCP must still stop the coprocessor and free RTKit/shmem cleanly
 * without allocating a retained-session entry or pinning the module.
 */
static void dcp_shmem_unbind_13_5_shutdown_no_pin_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);

	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->system_running = false;

	dcp_unbind_stop_13_5(dcp);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->quiescing));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_FALSE(test, dcp_coproc_running(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_session_retained(dcp->dev));

	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 0U);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);
}

/*
 * After a failed 13.5 resume (sleep_cold_stopped), on an error-pointer
 * coproc_reg, or when DISP_CPU is not at full power, dcp_coproc_running() and
 * dcp_unbind_stop_13_5() must skip MMIO reads against APPLE_DCP_COPROC_CPU_CONTROL.
 */
static void dcp_shmem_sleep_cold_stopped_skips_coproc_mmio_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void __iomem *unmapped_sentinel = (void __iomem *)0xdeadbeefUL;

	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;

	/* 1. sleep_cold_stopped suppresses MMIO reads and 13.5 unbind stop. */
	dcp->coproc_reg = unmapped_sentinel;
	WRITE_ONCE(dcp->sleep_cold_stopped, true);
	KUNIT_EXPECT_FALSE(test, dcp_coproc_running(dcp));
	dcp_unbind_stop_13_5(dcp);
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	WRITE_ONCE(dcp->sleep_cold_stopped, false);

	/* 2. ERR_PTR coproc_reg must not be dereferenced. */
	dcp->coproc_reg = IOMEM_ERR_PTR(-ENODEV);
	KUNIT_EXPECT_FALSE(test, dcp_coproc_running(dcp));
	dcp_unbind_stop_13_5(dcp);
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);

	/* 3. Powered-off DISP_CPU domain skips MMIO reads and 13.5 unbind stop. */
	dcp->coproc_reg = unmapped_sentinel;
	ctx->coproc_power = DCP_COPROC_POWER_OFF;
	KUNIT_EXPECT_FALSE(test, dcp_coproc_running(dcp));
	dcp_unbind_stop_13_5(dcp);
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
}

/*
 * A live non-13.5 coprocessor in hardware PS_AUTO_ENABLE retention
 * (e.g. PS_ACTUAL == 4) must retain live DMA without reading coproc_reg.
 */
static void dcp_shmem_retained_non13_5_retains_dma_test(struct kunit *test)
{
	void __iomem *unmapped_sentinel = (void __iomem *)0xdeadbeefUL;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	dcp->coproc_reg = unmapped_sentinel;
	ctx->coproc_power = DCP_COPROC_POWER_RETAINED;
	KUNIT_EXPECT_TRUE(test, dcp_coproc_running(dcp));
	dcp_release_rtkit(dcp);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 0U);
	KUNIT_EXPECT_NOT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
}

/*
 * A live 13.5 coprocessor in hardware PS_AUTO_ENABLE retention raises cpu_pd,
 * quiesces and halts firmware, and then frees RTKit DMA and shmem cleanly.
 */
static void dcp_shmem_retained_13_5_raises_and_halts_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->coproc_reg = (void __iomem __force *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->coproc_power = DCP_COPROC_POWER_RETAINED;
	dcp_unbind_stop_13_5(dcp);
	KUNIT_ASSERT_EQ(test, ctx->nops, 4U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_SHMEM_OP_RAISE);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_SHMEM_OP_A500);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_SHMEM_OP_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_SHMEM_OP_MBOX_OFF);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->retain_dma));
	/* Halted domain must keep PS_AUTO_ENABLE cleared. */
	KUNIT_EXPECT_FALSE(test, ctx->coproc_auto_enable);
	dcp_release_rtkit(dcp);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 0U);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
}

/*
 * When 13.5 RTKit idle fails after holding an auto-retained domain full,
 * AP idle undo and PS_AUTO_ENABLE restore run only if firmware is still
 * running (!crashed && RUN); both are skipped if firmware self-halted or
 * crashed.
 */
static void dcp_shmem_retained_13_5_idle_fail_restores_auto_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->coproc_reg = (void __iomem __force *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->coproc_power = DCP_COPROC_POWER_RETAINED;
	ctx->idle_ret = -ETIME;

	dcp_unbind_stop_13_5(dcp);

	KUNIT_ASSERT_EQ(test, ctx->nops, 5U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_SHMEM_OP_RAISE);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_SHMEM_OP_A500);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_SHMEM_OP_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_SHMEM_OP_IDLE_UNDO);
	KUNIT_EXPECT_EQ(test, ctx->ops[4], DCP_SHMEM_OP_RESTORE_AUTO);
	KUNIT_EXPECT_TRUE(test, ctx->coproc_auto_enable);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));

	/* Firmware self-halting (RUN == 0, !crashed) skips undo and restore. */
	WRITE_ONCE(dcp->retain_dma, false);
	ctx->nops = 0;
	ctx->coproc_auto_enable = true;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->clear_run_on_idle_fail = true;
	dcp_unbind_stop_13_5(dcp);
	KUNIT_ASSERT_EQ(test, ctx->nops, 3U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_SHMEM_OP_RAISE);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_SHMEM_OP_A500);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_SHMEM_OP_IDLE);
	KUNIT_EXPECT_FALSE(test, ctx->coproc_auto_enable);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	ctx->clear_run_on_idle_fail = false;

	/* Crashed firmware skips both AP idle undo and PS_AUTO_ENABLE restore. */
	WRITE_ONCE(dcp->retain_dma, false);
	ctx->nops = 0;
	ctx->coproc_auto_enable = true;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->crash_on_idle_fail = true;
	dcp_unbind_stop_13_5(dcp);
	KUNIT_ASSERT_EQ(test, ctx->nops, 3U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_SHMEM_OP_RAISE);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_SHMEM_OP_A500);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_SHMEM_OP_IDLE);
	KUNIT_EXPECT_FALSE(test, ctx->coproc_auto_enable);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
}

/*
 * When raising a retained 13.5 CPU domain fails at unbind, skip coproc_reg
 * MMIO and retain live RTKit DMA and shmem buffers.
 */
static void dcp_shmem_retained_13_5_raise_fail_retains_test(struct kunit *test)
{
	void __iomem *unmapped_sentinel = (void __iomem *)0xdeadbeefUL;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->coproc_reg = unmapped_sentinel;
	ctx->coproc_power = DCP_COPROC_POWER_RETAINED;
	ctx->raise_ret = -ETIMEDOUT;
	dcp_unbind_stop_13_5(dcp);
	KUNIT_ASSERT_EQ(test, ctx->nops, 1U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_SHMEM_OP_RAISE);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	dcp_release_rtkit(dcp);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 0U);
	KUNIT_EXPECT_NOT_NULL(test, dcp->shmem);
}

/*
 * When 13.5 RTKit idle fails inside dcp_unbind_stop_13_5(), dcp->retain_dma is
 * already set on return; dcp_unbind_quiesce_coproc() must still pin drm_dev via
 * drm_dev_get() once so dcp_unlink() never leaves dangling crtc/connector pointers.
 */
static void dcp_shmem_unbind_13_5_idle_fail_pins_drm_dev_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	struct drm_device *drm;
	struct apple_crtc *crtc;

	drm = kunit_kzalloc(test, sizeof(*drm), GFP_KERNEL);
	crtc = kunit_kzalloc(test, sizeof(*crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drm);
	KUNIT_ASSERT_NOT_NULL(test, crtc);
	kref_init(&drm->ref);
	crtc->base.dev = drm;
	dcp->crtc = crtc;

	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->idle_ret = -ETIME;

	dcp_unbind_quiesce_coproc(dcp);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_TRUE(test, dcp->drm_retained);
	KUNIT_EXPECT_EQ(test, kref_read(&drm->ref), 2U);

	/* Calling again must not double-pin drm_dev. */
	dcp_unbind_quiesce_coproc(dcp);
	KUNIT_EXPECT_EQ(test, kref_read(&drm->ref), 2U);
}

/*
 * A non-13.5 DCP whose coprocessor is still running at unbind must also retain
 * live DMA and pin drm_dev once via drm_dev_get().
 */
static void dcp_shmem_unbind_live_coproc_pins_drm_dev_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	struct drm_device *drm;
	struct apple_crtc *crtc;

	drm = kunit_kzalloc(test, sizeof(*drm), GFP_KERNEL);
	crtc = kunit_kzalloc(test, sizeof(*crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drm);
	KUNIT_ASSERT_NOT_NULL(test, crtc);
	kref_init(&drm->ref);
	crtc->base.dev = drm;
	dcp->crtc = crtc;

	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;

	dcp_unbind_quiesce_coproc(dcp);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_TRUE(test, dcp->drm_retained);
	KUNIT_EXPECT_EQ(test, kref_read(&drm->ref), 2U);

	dcp_unbind_quiesce_coproc(dcp);
	KUNIT_EXPECT_EQ(test, kref_read(&drm->ref), 2U);
}

static struct kunit_case dcp_shmem_test_cases[] = {
	KUNIT_CASE(dcp_shmem_unbind_frees_after_rtkit_test),
	KUNIT_CASE(dcp_shmem_probe_rollback_frees_via_devres_test),
	KUNIT_CASE(dcp_shmem_retain_dma_preserves_buffer_test),
	KUNIT_CASE(dcp_shmem_shutdown_domains_off_preserves_test),
	KUNIT_CASE(dcp_shmem_hib_reuse_and_reinit_test),
	KUNIT_CASE(dcp_shmem_live_coproc_retains_dma_test),
	KUNIT_CASE(dcp_shmem_unbind_13_5_halts_and_frees_test),
	KUNIT_CASE(dcp_shmem_unbind_13_5_idle_fail_retains_test),
	KUNIT_CASE(dcp_shmem_unbind_13_5_shutdown_no_pin_test),
	KUNIT_CASE(dcp_shmem_sleep_cold_stopped_skips_coproc_mmio_test),
	KUNIT_CASE(dcp_shmem_unbind_13_5_idle_fail_pins_drm_dev_test),
	KUNIT_CASE(dcp_shmem_unbind_live_coproc_pins_drm_dev_test),
	KUNIT_CASE(dcp_shmem_retained_non13_5_retains_dma_test),
	KUNIT_CASE(dcp_shmem_retained_13_5_raises_and_halts_test),
	KUNIT_CASE(dcp_shmem_retained_13_5_idle_fail_restores_auto_test),
	KUNIT_CASE(dcp_shmem_retained_13_5_raise_fail_retains_test),
	{}
};

static struct kunit_suite dcp_shmem_test_suite = {
	.name = "apple-dcp-shmem",
	.test_cases = dcp_shmem_test_cases,
};

kunit_test_suite(dcp_shmem_test_suite);
