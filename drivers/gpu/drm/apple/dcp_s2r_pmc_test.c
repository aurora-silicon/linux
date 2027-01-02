// SPDX-License-Identifier: GPL-2.0-only
/*
 * Included by dcp.c: verify DPMS power-on retry behavior when PMC interface
 * restoration or post-start boot/display-on fails on the first unblank and
 * succeeds on a subsequent unblank.
 */
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>

#define DCP_S2R_PMC_COPROC_SIZE	(APPLE_DCP_COPROC_CPU_STATUS + sizeof(u32))

struct dcp_s2r_pmc_test_ctx {
	struct apple_dcp dcp;
	u32 ps_regs[4];
	u32 coproc_regs[DCP_S2R_PMC_COPROC_SIZE / sizeof(u32)];
	unsigned int pmc_on_calls;
	unsigned int pmc_off_calls;
	unsigned int boot_calls;
	unsigned int display_on_calls;
	unsigned int fail_pmc_until;
	unsigned int fail_boot_until;
	unsigned int fail_display_until;
	unsigned int skip_d572_until;
	unsigned int stop_streams_calls;
	unsigned int fail_stop_streams_until;
	unsigned int mailbox_off_calls;
	unsigned int disp_streams_off_calls;
	/* DISP_CPU never reports the state it is asked for. */
	bool cpu_stuck;
	/* ... and reports this one instead (0: whatever it had). */
	u32 cpu_stuck_state;
	int pmc_check_ret;
	bool pmc_check_override;
	bool fail_pmc_off;
	bool pmc_off_rollback_failed;
	int pmc_off_check_ret;
	unsigned int fail_disp_streams_off_until;
	unsigned int map_power_calls;
	/* The first map_power() call that fails, 0 for none. */
	unsigned int fail_map_power_from;
	u32 boot_cpu_control;
	u32 display_cpu_control;
};

static const struct dcp_s2r_layout dcp_s2r_pmc_test_layout = {
	.disp_sys = 0x4,
	.disp_fe = 0x8,
	.disp_cpu = 0xc,
};

static void dcp_s2r_pmc_test_noop(struct work_struct *work)
{
}

static int dcp_s2r_pmc_test_map_power(struct apple_dcp *dcp, void __iomem **ps,
				      void __iomem **pwrgate, void __iomem **pmc)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	ctx->map_power_calls++;
	if (ctx->fail_map_power_from && ctx->map_power_calls >= ctx->fail_map_power_from)
		return -ENOMEM;
	*ps = (void __iomem __force *)ctx->ps_regs;
	*pwrgate = NULL;
	*pmc = NULL;
	return 0;
}

static void dcp_s2r_pmc_test_ps_sync(struct apple_dcp *dcp, void __iomem *reg)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);
	u32 val = readl(reg);

	if (ctx->cpu_stuck &&
	    reg == (void __iomem __force *)&ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4]) {
		if (ctx->cpu_stuck_state)
			writel((val & ~GENMASK(7, 4)) |
			       FIELD_PREP(GENMASK(7, 4), ctx->cpu_stuck_state), reg);
		return;
	}

	val = (val & ~GENMASK(7, 4)) | FIELD_PREP(GENMASK(7, 4), val & GENMASK(3, 0));
	writel(val, reg);
}

static int dcp_s2r_pmc_test_pmc_check(struct apple_dcp *dcp)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	if (ctx->pmc_check_override || ctx->pmc_check_ret)
		return ctx->pmc_check_ret;
	return dcp->s2r_pmc_off ? -EALREADY : 0;
}

static int dcp_s2r_pmc_test_pmc_off(struct apple_dcp *dcp)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	ctx->pmc_off_calls++;
	if (ctx->fail_pmc_off) {
		if (ctx->pmc_off_rollback_failed) {
			ctx->pmc_check_override = true;
			ctx->pmc_check_ret = -EIO;
		} else if (ctx->pmc_off_check_ret) {
			ctx->pmc_check_override = true;
			ctx->pmc_check_ret = ctx->pmc_off_check_ret;
		}
		return -EIO;
	}
	ctx->pmc_check_override = false;
	return 0;
}

static int dcp_s2r_pmc_test_pmc_on(struct apple_dcp *dcp)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	ctx->pmc_on_calls++;
	if (ctx->pmc_on_calls <= ctx->fail_pmc_until)
		return -EIO;
	ctx->pmc_check_override = false;
	ctx->pmc_check_ret = 0;
	return 0;
}

static int dcp_s2r_pmc_test_boot(struct apple_dcp *dcp)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	ctx->boot_calls++;
	ctx->boot_cpu_control = ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4];
	if (ctx->boot_calls <= ctx->fail_boot_until)
		return -ETIMEDOUT;
	return 0;
}

static int dcp_s2r_pmc_test_display_on(struct apple_dcp *dcp)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	ctx->display_on_calls++;
	ctx->display_cpu_control = ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4];
	if (ctx->display_on_calls <= ctx->fail_display_until)
		return -ETIMEDOUT;
	if (ctx->display_on_calls > ctx->skip_d572_until)
		dcp_s2r_dart_power(dcp, 1);
	return 0;
}

/* The display DART streams: stopped, unless the test fails the stop. */
static int dcp_s2r_pmc_test_stop_streams(struct apple_dcp *dcp)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	ctx->stop_streams_calls++;
	if (ctx->stop_streams_calls <= ctx->fail_stop_streams_until)
		return -ETIMEDOUT;
	return 0;
}

static int dcp_s2r_pmc_test_disp_streams_off(struct apple_dcp *dcp)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	ctx->disp_streams_off_calls++;
	if (ctx->disp_streams_off_calls <= ctx->fail_disp_streams_off_until)
		return -ETIMEDOUT;
	return 0;
}

static void dcp_s2r_pmc_test_mailbox_off(struct apple_dcp *dcp)
{
	struct dcp_s2r_pmc_test_ctx *ctx = container_of(dcp, struct dcp_s2r_pmc_test_ctx, dcp);

	ctx->mailbox_off_calls++;
}

static const struct dcp_s2r_test_ops dcp_s2r_pmc_test_ops = {
	.map_power = dcp_s2r_pmc_test_map_power,
	.ps_sync = dcp_s2r_pmc_test_ps_sync,
	.pmc_check = dcp_s2r_pmc_test_pmc_check,
	.pmc_off = dcp_s2r_pmc_test_pmc_off,
	.pmc_on = dcp_s2r_pmc_test_pmc_on,
	.boot = dcp_s2r_pmc_test_boot,
	.display_on = dcp_s2r_pmc_test_display_on,
	.stop_streams = dcp_s2r_pmc_test_stop_streams,
	.mailbox_off = dcp_s2r_pmc_test_mailbox_off,
	.disp_streams_off = dcp_s2r_pmc_test_disp_streams_off,
	.d572_timeout_ms = 20,
};

static void dcp_s2r_pmc_test_teardown(void *data)
{
	struct dcp_s2r_pmc_test_ctx *ctx = data;

	iomfb_queue_stop(&ctx->dcp);
	cancel_work_sync(&ctx->dcp.s2r_prewarm_work);
	cancel_delayed_work_sync(&ctx->dcp.s2r_prewarm_off_wq);
	cancel_delayed_work_sync(&ctx->dcp.dpms_ext_wq);
}

static struct dcp_s2r_pmc_test_ctx *
dcp_s2r_pmc_test_init(struct kunit *test, unsigned int fail_pmc_until,
		      unsigned int fail_boot_until, unsigned int fail_display_until,
		      unsigned int skip_d572_until)
{
	struct dcp_s2r_pmc_test_ctx *ctx;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dev = kunit_device_register(test, "dcp-s2r-pmc");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ctx->dcp.dev = dev;
	ctx->dcp.fw_compat = DCP_FIRMWARE_V_27_0;
	ctx->dcp.hw.s2r = true;
	ctx->dcp.hw.s2r_layout = &dcp_s2r_pmc_test_layout;
	ctx->dcp.coproc_reg = (void __iomem __force *)ctx->coproc_regs;
	ctx->dcp.s2r_test_ops = &dcp_s2r_pmc_test_ops;
	ctx->fail_pmc_until = fail_pmc_until;
	ctx->fail_boot_until = fail_boot_until;
	ctx->fail_display_until = fail_display_until;
	ctx->skip_d572_until = skip_d572_until;

	init_completion(&ctx->dcp.s2r_dart_done);
	mutex_init(&ctx->dcp.s2r_dart_lock);
	init_waitqueue_head(&ctx->dcp.channels_idle_wq);
	iomfb_queue_init(&ctx->dcp);
	INIT_WORK(&ctx->dcp.s2r_prewarm_work, dcp_s2r_pmc_test_noop);
	INIT_DELAYED_WORK(&ctx->dcp.s2r_prewarm_off_wq, dcp_s2r_pmc_test_noop);
	INIT_DELAYED_WORK(&ctx->dcp.dpms_ext_wq, dcp_s2r_pmc_test_noop);
	mutex_init(&ctx->dcp.s2r_prewarm_lock);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_s2r_pmc_test_teardown, ctx), 0);

	return ctx;
}

static void dcp_s2r_pmc_dpms_retry_after_failure(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 1, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;
	dcp->iomfb.presentation_paused = true;

	/* First unblank: PMC restore fails, so DPMS-off and S2R flags stay armed. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, dcp->iomfb.presentation_paused);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4], 0U);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4], 0U);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4], 0U);

	/* Second unblank: retries PMC restore, raises FE/CPU, boots, and clears state. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_EXPECT_FALSE(test, dcp->iomfb.presentation_paused);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4], 0xffU);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4],
			(u32)(0xffU | BIT(28)));
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4],
			(u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);

	/* Third unblank: already powered on, does not re-run restore. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 2U);
}

static void dcp_s2r_pmc_dpms_retry_after_boot_failure(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 1, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;
	dcp->iomfb.presentation_paused = true;

	/* First unblank: boot handshake fails after CPU RUN; unwind restores stopped state. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_cpu_control, (u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4], 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, dcp->iomfb.presentation_paused);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4],
			(u32)GENMASK(9, 8));

	/* Second unblank: starts cleanly from stopped/off state and succeeds. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_cpu_control, (u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4],
			(u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_EXPECT_FALSE(test, dcp->iomfb.presentation_paused);
}

static void dcp_s2r_pmc_dpms_retry_after_display_on_failure(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 1, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;
	dcp->iomfb.presentation_paused = true;

	/* First unblank: display-on fails after boot; unwind stops CPU and domains. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_cpu_control, (u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4], 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, dcp->iomfb.presentation_paused);

	/* Second unblank: starts cleanly from stopped/off state and succeeds. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4],
			(u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_EXPECT_FALSE(test, dcp->iomfb.presentation_paused);
}

static void dcp_s2r_pmc_dpms_retry_after_d572_timeout(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 1);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;
	dcp->iomfb.presentation_paused = true;

	/*
	 * First unblank: set_power_state(1) succeeds but D572 never arrives;
	 * unwind and keep retry flags.
	 */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_cpu_control, (u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4], 0U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_active);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, dcp->iomfb.presentation_paused);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4],
			(u32)GENMASK(9, 8));

	/* Second unblank: D572 arrives; starts cleanly from stopped/off state and succeeds. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4],
			(u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_active);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_EXPECT_FALSE(test, dcp->iomfb.presentation_paused);
}

static void dcp_s2r_pmc_dpms_stream_stop_failure_keeps_domains(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 1, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->fail_stop_streams_until = 1;
	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;
	dcp->iomfb.presentation_paused = true;

	/*
	 * Display-on fails and the unwind cannot stop the display DART streams:
	 * the CPU is stopped, but the domains and the PMC interface stay up and
	 * the DCP is marked crashed.
	 */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->stop_streams_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4], 0U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
}

/*
 * The resume's firmware start (dcp_s2r_prewarm_work()) fails its boot. The
 * DCP is left as DPMS off left it, stopped and powered down, and not crashed,
 * only when the unwind could stop the streams and lower the domains.
 */
static struct dcp_s2r_pmc_test_ctx *dcp_s2r_pmc_prewarm_failed_boot(struct kunit *test,
								    unsigned int fail_streams,
								    unsigned int fail_map_from)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 1, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->fail_stop_streams_until = fail_streams;
	ctx->fail_map_power_from = fail_map_from;
	/* Never dereferenced: the mailbox goes off through the test hook. */
	dcp->rtk = (struct apple_rtkit *)ctx;
	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;

	dcp_s2r_prewarm_work(&dcp->s2r_prewarm_work);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->mailbox_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->stop_streams_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / 4], 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_fw_down);
	return ctx;
}

static void dcp_s2r_pmc_prewarm_failure_unwinds(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_prewarm_failed_boot(test, 0, 0);

	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->dcp.s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, ctx->dcp.s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, ctx->dcp.crashed);
}

static void dcp_s2r_pmc_prewarm_stream_stop_failure_crashes(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_prewarm_failed_boot(test, 1, 0);

	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_TRUE(test, ctx->dcp.s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, ctx->dcp.s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, ctx->dcp.crashed);
}

static void dcp_s2r_pmc_prewarm_power_off_failure_crashes(struct kunit *test)
{
	/* The domains' power-on maps them first; the unwind's power-off cannot. */
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_prewarm_failed_boot(test, 0, 2);

	KUNIT_EXPECT_EQ(test, ctx->map_power_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_TRUE(test, ctx->dcp.s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, ctx->dcp.crashed);
}

/*
 * D572 turned the display DART on before the start failed: the unwind drains it
 * before the DCP's, and a failed drain leaves the domains up.
 */
static void dcp_s2r_pmc_dpms_disp_drain_before_power_off(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 1, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;

	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->disp_streams_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->stop_streams_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
}

static void dcp_s2r_pmc_dpms_disp_drain_failure_keeps_domains(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 1, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->fail_disp_streams_off_until = 1;
	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;

	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->disp_streams_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->stop_streams_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
}

/*
 * DISP_CPU never comes up: the power-on lowers CPU, FE, the PMC interface it
 * raised and SYS again, since s2r_domains_up stays clear and no unwind would.
 */
/* Domains a failed start left up undrained are not started over by the next unblank. */
static void dcp_s2r_pmc_dpms_no_retry_after_failed_drain(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 1, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->fail_disp_streams_off_until = 1;
	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;

	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);

	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->disp_streams_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
}

static void dcp_s2r_pmc_cpu_timeout_rolls_back(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->cpu_stuck = true;
	dcp->s2r_pmc_off = true;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_FALSE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] &
			   (BIT(28) | GENMASK(3, 0)));
}

/* ... and when the PMC interface will not go off, SYS stays up and the DCP is crashed. */
static void dcp_s2r_pmc_cpu_timeout_rollback_failure_crashes(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->cpu_stuck = true;
	ctx->fail_pmc_off = true;
	dcp->s2r_pmc_off = true;
	KUNIT_ASSERT_EQ(test, dcp_s2r_warm_restart(dcp), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));

	ctx->cpu_stuck = false;
	ctx->fail_pmc_off = false;
	KUNIT_EXPECT_EQ(test, dcp_s2r_warm_restart(dcp), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
}

/* A PMC interface already on, not raised by this power-on: SYS stays up under it. */
static void dcp_s2r_pmc_cpu_timeout_keeps_sys_under_pmc(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->cpu_stuck = true;
	dcp->s2r_pmc_off = false;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
}

/* Without a PMC interface, SYS goes down. */
static void dcp_s2r_pmc_cpu_timeout_lowers_sys_without_pmc(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->cpu_stuck = true;
	ctx->pmc_check_ret = -ENODEV;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
}

/* A CPU stuck between states: the rollback cannot confirm it off. */
static void dcp_s2r_pmc_cpu_timeout_stuck_cpu_crashes(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->cpu_stuck = true;
	ctx->cpu_stuck_state = 0x5;
	dcp->s2r_pmc_off = true;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
}

static void dcp_s2r_pmc_dpms_fw_already_up(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->dpms_powered_off = true;
	dcp->s2r_fw_down = false;
	dcp->s2r_pmc_off = true;

	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_off);
}

/*
 * PMC restore fails without confirming the interface off (e.g. boost stuck on):
 * DISP_SYS stays up, the failure is latched, and later restarts refuse with -EIO.
 */
static void dcp_s2r_pmc_restore_failure_keeps_sys_and_latches(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 1, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->s2r_pmc_off = true;
	ctx->pmc_check_ret = -EIO;

	KUNIT_ASSERT_EQ(test, dcp_s2r_warm_restart(dcp), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));

	ctx->pmc_check_ret = 0;
	KUNIT_EXPECT_EQ(test, dcp_s2r_warm_restart(dcp), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
}

/*
 * When PMC restore fails while leaving the interface reported on, dcp tries to
 * turn it off before lowering SYS; if that off fails, SYS stays up and latches.
 */
static void dcp_s2r_pmc_restore_left_on_rollback_failure_latches(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 2, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->s2r_pmc_off = true;
	ctx->pmc_check_override = true;
	ctx->pmc_check_ret = 0;

	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));

	ctx->pmc_check_override = true;
	ctx->fail_pmc_off = true;
	KUNIT_ASSERT_EQ(test, dcp_s2r_warm_restart(dcp), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 2U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
}

/*
 * Once s2r_start_stuck is latched, neither external wake start nor the
 * refused-sleep power-cycle path clears crashed or touches the domains.
 */
static void dcp_s2r_pmc_ext_stuck_refuses_start_and_cycle(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->hw.s2r_ext = true;
	ctx->cpu_stuck = true;
	ctx->fail_pmc_off = true;
	dcp->s2r_pmc_off = true;

	KUNIT_ASSERT_EQ(test, dcp_s2r_domains_on(dcp), -ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, dcp->s2r_start_stuck);
	KUNIT_ASSERT_TRUE(test, dcp->crashed);

	ctx->cpu_stuck = false;
	ctx->fail_pmc_off = false;
	KUNIT_EXPECT_EQ(test, dcp_s2r_ext_start(dcp, false), -EIO);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_EQ(test, dcp_s2r_ext_start(dcp, true), -EIO);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_EQ(test, dcp_s2r_ext_cycle(dcp), -EIO);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_EQ(test, dcp_s2r_refused_domains_off(dcp), -EIO);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_EQ(test, ctx->map_power_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
}

/*
 * When clearing BWR and rolling back boost both fail during dcp_s2r_domains_off(),
 * pmc_check() returns -EIO: s2r_pmc_off stays clear (DISP_SYS is not lowered),
 * s2r_pmc_restore records the pending restoration, and the next DPMS unblank
 * restores PMC before starting FE/CPU.
 */
static void dcp_s2r_pmc_off_rollback_failure_restores_on_unblank(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->fail_pmc_off = true;
	ctx->pmc_off_rollback_failed = true;
	dcp->s2r_domains_up = true;
	dcp->s2r_fw_down = true;
	dcp->iomfb.presentation_paused = true;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4] = 0xffU | BIT(28);
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4] = 0xffU;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] = 0xffU | BIT(28);

	KUNIT_ASSERT_EQ(test, dcp_s2r_domains_off(dcp), -EIO);
	dcp->dpms_powered_off = true;
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_restore);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4],
			(u32)GENMASK(9, 8));

	/* Repeated domains_off sees -EIO and does not lower DISP_SYS. */
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_off(dcp), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));

	/* Next unblank restores PMC before raising FE/CPU and starting display. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_restore);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_EXPECT_FALSE(test, dcp->iomfb.presentation_paused);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4], 0xffU);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4],
			(u32)(0xffU | BIT(28)));
}

/*
 * If PMC restoration fails on the unblank following a failed domains_off rollback,
 * FE and CPU remain lowered, DISP_SYS stays up, and s2r_start_stuck latches.
 */
static void dcp_s2r_pmc_off_rollback_failure_blocks_fe_cpu_if_restore_fails(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 1, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->fail_pmc_off = true;
	ctx->pmc_off_rollback_failed = true;
	dcp->s2r_domains_up = true;
	dcp->s2r_fw_down = true;
	dcp->iomfb.presentation_paused = true;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4] = 0xffU | BIT(28);
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4] = 0xffU;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] = 0xffU | BIT(28);

	KUNIT_ASSERT_EQ(test, dcp_s2r_domains_off(dcp), -EIO);
	dcp->dpms_powered_off = true;
	KUNIT_ASSERT_TRUE(test, dcp->s2r_pmc_restore);
	KUNIT_ASSERT_FALSE(test, dcp->s2r_pmc_off);

	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_pmc_restore);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4],
			(u32)GENMASK(9, 8));

	/* Latched stuck: subsequent unblank does not retry or raise FE/CPU. */
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4],
			(u32)GENMASK(9, 8));
}

/*
 * Verify that when PMC off fails (with either rollback failure or immediate PMC
 * restoration) and DISP_CPU never reaches off, DISP_SYS stays up,
 * s2r_start_stuck latches, and a subsequent unblank refuses to restart.
 */
static void dcp_s2r_pmc_verify_off_cpu_timeout(struct kunit *test, bool rollback_failed,
					       int off_check_ret, bool expect_pmc_restore,
					       unsigned int expected_pmc_on)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->fail_pmc_off = true;
	ctx->pmc_off_rollback_failed = rollback_failed;
	ctx->pmc_off_check_ret = off_check_ret;
	ctx->cpu_stuck = true;
	dcp->s2r_domains_up = true;
	dcp->s2r_fw_down = true;
	dcp->iomfb.presentation_paused = true;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4] = 0xffU | BIT(28);
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4] = 0xffU;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] = 0xffU | BIT(28);

	KUNIT_ASSERT_EQ(test, dcp_s2r_domains_off(dcp), -ETIMEDOUT);
	dcp->dpms_powered_off = true;
	KUNIT_EXPECT_EQ(test, ctx->pmc_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, expected_pmc_on);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pmc_off);
	KUNIT_EXPECT_EQ(test, dcp->s2r_pmc_restore, expect_pmc_restore);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_NE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4],
			(u32)GENMASK(9, 8));
	KUNIT_EXPECT_EQ(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4],
			(u32)GENMASK(9, 8));
	{
		u32 cpu_ps = FIELD_GET(GENMASK(7, 4),
				       ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4]);

		KUNIT_EXPECT_EQ(test, cpu_ps, 0xfU);
	}

	/* Even with PMC restoration able to succeed, unblank must not restart. */
	ctx->cpu_stuck = false;
	ctx->fail_pmc_off = false;
	dcp_dpms_power_on(dcp);
	KUNIT_EXPECT_EQ(test, ctx->pmc_on_calls, expected_pmc_on);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_start_stuck);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_FALSE(test, ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] &
			   (BIT(28) | GENMASK(3, 0)));
}

static void dcp_s2r_pmc_off_rollback_failure_cpu_timeout_blocks_restart(struct kunit *test)
{
	dcp_s2r_pmc_verify_off_cpu_timeout(test, true, 0, true, 0U);
}

static void dcp_s2r_pmc_off_restore_cpu_timeout_blocks_restart(struct kunit *test)
{
	dcp_s2r_pmc_verify_off_cpu_timeout(test, false, -EALREADY, false, 1U);
}

/*
 * When a late sleep refusal happens after sleep_display_off() already lowered
 * DISP_CPU/FE/SYS (PS_ACTUAL, PS_TARGET, and auto-gating all clear),
 * dcp_s2r_refused_domains_off() must mark the domains off and return 0 without
 * touching the unpowered DART.
 */
static void dcp_s2r_pmc_refused_already_off_skips_dart(struct kunit *test)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->s2r_domains_up = true;
	dcp->s2r_dcp_dart = NULL;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4] = 0;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4] = 0;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] = 0;

	KUNIT_EXPECT_EQ(test, dcp_s2r_refused_domains_off(dcp), 0);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_EQ(test, ctx->map_power_calls, 1U);

	/* External DCP also records its idle power state as off. */
	dcp->hw.s2r_ext = true;
	dcp->s2r_domains_up = true;
	dcp->ext_idle_domains_off = false;
	dcp->ext_idle_power = DCP_EXT_POWER_ON;

	KUNIT_EXPECT_EQ(test, dcp_s2r_refused_domains_off(dcp), 0);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->ext_idle_domains_off);
	KUNIT_EXPECT_EQ(test, dcp->ext_idle_power, DCP_EXT_POWER_OFF);
	KUNIT_EXPECT_EQ(test, ctx->map_power_calls, 2U);

	/* Auto-gated idle CPU (PS_ACTUAL == 0, PS_TARGET == 0xf, BIT(28) set) must not skip. */
	dcp->s2r_domains_up = true;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] = 0x1000000fU;

	KUNIT_EXPECT_EQ(test, dcp_s2r_refused_domains_off(dcp), -ENODEV);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_EQ(test, ctx->map_power_calls, 3U);

	/* Target-on or auto-gating-only CPU words must also continue to teardown. */
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] = 0x0000000fU;
	KUNIT_EXPECT_EQ(test, dcp_s2r_refused_domains_off(dcp), -ENODEV);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_EQ(test, ctx->map_power_calls, 4U);

	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] = 0x10000000U;
	KUNIT_EXPECT_EQ(test, dcp_s2r_refused_domains_off(dcp), -ENODEV);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_EQ(test, ctx->map_power_calls, 5U);

	/* If any display domain is still powered, continue to the DART path. */
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4] = 0;
	ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_sys / 4] = 0xffU;

	KUNIT_EXPECT_EQ(test, dcp_s2r_refused_domains_off(dcp), -ENODEV);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_EQ(test, ctx->map_power_calls, 6U);
}

#ifdef CONFIG_SUSPEND
/*
 * T8142: a dcpext whose pipe goes on while the internal one is off crashes, so
 * dcp_ext_hold() lights the internal pipe first. A deep sleep's wake replays
 * the external CRTC from the DRM resume, where the internal pipe can be off:
 * a dark wake left it off, and the full wake after it found the lid closed.
 */
static void dcp_s2r_pmc_ext_hold_clear(void *data)
{
	struct dcp_s2r_pmc_test_ctx *ext = data;

	dcp_ext_release(&ext->dcp);
	scoped_guard(mutex, &dcp_ext_hold_lock)
		dcp_ext_hold_int = NULL;
	pm_suspend_clear_flags();
	pm_suspend_target_state = PM_SUSPEND_ON;
}

static void dcp_s2r_pmc_ext_hold_check(struct kunit *test, bool in_resume)
{
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct dcp_s2r_pmc_test_ctx *ext;
	struct apple_dcp *dcp = &ctx->dcp;

	ext = kunit_kzalloc(test, sizeof(*ext), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	ext->dcp.hw.ext_holds_int_pipe = true;
	ext->dcp.hw.external_processor = true;

	/* Never dereferenced: the firmware starts through the test hooks. */
	dcp->rtk = (struct apple_rtkit *)ctx;
	dcp->hw.ext_holds_int_pipe = true;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_ASSERT_TRUE(test, dcp_s2r_capable(dcp));

	/* Stopped by the sleep with its pipe on, as in clamshell use. */
	dcp->s2r_stopped = true;
	dcp->s2r_fw_down = true;
	dcp->s2r_pmc_off = true;

	scoped_guard(mutex, &dcp_ext_hold_lock)
		dcp_ext_hold_int = dcp;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_s2r_pmc_ext_hold_clear, ext), 0);

	pm_suspend_target_state = PM_SUSPEND_MEM;
	pm_suspend_clear_flags();
	pm_set_suspend_via_firmware();
	pm_set_resume_via_firmware();
	pm_set_dark_wake();
	dcp_s2r_resume(dcp);
	KUNIT_ASSERT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_ASSERT_TRUE(test, dcp->s2r_fw_down);

	/* The full wake. The start it may queue does nothing here, as with the lid closed. */
	pm_suspend_clear_flags();
	pm_set_suspend_via_firmware();
	pm_set_resume_via_firmware();
	dcp_s2r_resume(dcp);
	KUNIT_ASSERT_TRUE(test, dcp->s2r_fw_down);

	if (!in_resume)
		pm_suspend_target_state = PM_SUSPEND_ON;
	/* dcp_poweron() of the external CRTC. */
	dcp_ext_hold(&ext->dcp);
	KUNIT_EXPECT_EQ(test, ctx->boot_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->display_on_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_fw_down);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
}

static void dcp_s2r_pmc_ext_hold_lights_after_resume(struct kunit *test)
{
	dcp_s2r_pmc_ext_hold_check(test, false);
}

static void dcp_s2r_pmc_ext_hold_lights_in_deep_resume(struct kunit *test)
{
	dcp_s2r_pmc_ext_hold_check(test, true);
}
#endif

#if IS_ENABLED(CONFIG_OF_DYNAMIC)
struct dcp_s2r_pmc_test_cs {
	struct of_changeset cs;
	bool applied;
};

static void dcp_s2r_pmc_test_cs_release(void *data)
{
	struct dcp_s2r_pmc_test_cs *t = data;

	if (t->applied)
		of_changeset_revert(&t->cs);
	of_changeset_destroy(&t->cs);
}

static struct of_changeset *dcp_s2r_pmc_test_cs(struct kunit *test,
						struct dcp_s2r_pmc_test_cs **out)
{
	struct dcp_s2r_pmc_test_cs *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	of_changeset_init(&t->cs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_s2r_pmc_test_cs_release, t), 0);
	*out = t;
	return &t->cs;
}

static void dcp_s2r_pmc_test_cs_apply(struct kunit *test, struct dcp_s2r_pmc_test_cs *t)
{
	KUNIT_ASSERT_EQ(test, of_changeset_apply(&t->cs), 0);
	t->applied = true;
}

KUNIT_DEFINE_ACTION_WRAPPER(dcp_s2r_pmc_test_node_put, of_node_put, struct device_node *);

static struct device_node *dcp_s2r_pmc_test_node(struct kunit *test, struct of_changeset *cs,
						 struct device_node *parent, const char *name)
{
	struct device_node *np = of_changeset_create_node(cs, parent, name);

	KUNIT_ASSERT_NOT_NULL(test, np);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_s2r_pmc_test_node_put, np), 0);
	return np;
}

static phandle dcp_s2r_pmc_test_free_phandle(phandle from)
{
	struct device_node *np;

	while ((np = of_find_node_by_phandle(from))) {
		of_node_put(np);
		from++;
	}
	return from;
}

struct dcp_s2r_pmc_bridge_spy {
	struct dcp_s2r_pmc_test_ctx *ctx;
	struct device_node *last_np;
	unsigned int calls;
	u32 fe_at_call;
	u32 cpu_at_call;
	int ret;
};

static int dcp_s2r_pmc_test_reapply_bridge_stub(struct device_node *np)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_s2r_pmc_bridge_spy *spy = test->priv;

	spy->calls++;
	spy->last_np = np;
	spy->fe_at_call = spy->ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_fe / 4];
	spy->cpu_at_call = spy->ctx->ps_regs[dcp_s2r_pmc_test_layout.disp_cpu / 4];
	return spy->ret;
}

/*
 * dcp_s2r_domains_on() raises DISP_FE directly via MMIO outside genpd, so it
 * must re-apply the domain's idle bridge once the domains are up (and skip it
 * on rollback), resolving DISP_FE across direct, reset-anchored, and wrapper
 * power-domain topologies while rejecting domains in another PMGR bank.
 */
static void dcp_s2r_pmc_domains_on_reapplies_idle_bridge(struct kunit *test)
{
	static atomic_t instance = ATOMIC_INIT(0);
	static const u32 pmgr_reg[4] = { 0x2, 0x3b700000, 0x0, 0x14000 };
	static const u32 other_pmgr_reg[4] = { 0x2, 0x3d280000, 0x0, 0x4000 };
	static const u32 fe_reg[2] = { 0x8, 4 };
	static const u32 cpu_reg[2] = { 0xc, 4 };
	struct dcp_s2r_pmc_test_ctx *ctx = dcp_s2r_pmc_test_init(test, 0, 0, 0, 0);
	struct dcp_s2r_pmc_bridge_spy spy = { .ctx = ctx };
	struct dcp_s2r_pmc_test_cs *tree, *links;
	struct device_node *box, *pmgr, *other_pmgr, *dcp_power, *other_power;
	struct device_node *ps_fe, *ps_cpu, *ps_other_fe, *pmp_wrap, *non_pmgr_rst;
	struct device_node *n_dcp_reset, *n_dcp_wrap, *n_dcp_direct, *n_dcp_fallback;
	struct device_node *n_dcp_wrong_pmgr, *n_dcp_other_bank;
	struct device_node *found;
	struct of_changeset *cs;
	struct apple_dcp *dcp = &ctx->dcp;
	char name[48];
	phandle ph;

	if (!of_root)
		kunit_skip(test, "no device tree");

	cs = dcp_s2r_pmc_test_cs(test, &tree);
	snprintf(name, sizeof(name), "kunit-dcp-idle-bridge-%d", atomic_inc_return(&instance));
	box = dcp_s2r_pmc_test_node(test, cs, of_root, name);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, box, "status", "disabled"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, box, "#address-cells", 2), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, box, "#size-cells", 2), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(cs, box, "ranges", NULL, 0), 0);

	pmgr = dcp_s2r_pmc_test_node(test, cs, box, "power-management@23b700000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, pmgr, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, pmgr, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(cs, pmgr, "reg", pmgr_reg,
							      ARRAY_SIZE(pmgr_reg)), 0);

	ps_fe = dcp_s2r_pmc_test_node(test, cs, pmgr, "power-controller@8");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, ps_fe, "compatible",
							   "apple,t8103-pmgr-pwrstate"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(cs, ps_fe, "reg", fe_reg,
							      ARRAY_SIZE(fe_reg)), 0);

	ps_cpu = dcp_s2r_pmc_test_node(test, cs, pmgr, "power-controller@c");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, ps_cpu, "compatible",
							   "apple,pmgr-pwrstate"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(cs, ps_cpu, "reg", cpu_reg,
							      ARRAY_SIZE(cpu_reg)), 0);

	other_pmgr = dcp_s2r_pmc_test_node(test, cs, box, "power-management@23d280000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, other_pmgr, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, other_pmgr, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(cs, other_pmgr, "reg",
							      other_pmgr_reg,
							      ARRAY_SIZE(other_pmgr_reg)), 0);

	ps_other_fe = dcp_s2r_pmc_test_node(test, cs, other_pmgr, "power-controller@8");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, ps_other_fe, "compatible",
							   "apple,pmgr-pwrstate"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(cs, ps_other_fe, "reg", fe_reg,
							      ARRAY_SIZE(fe_reg)), 0);

	dcp_power = dcp_s2r_pmc_test_node(test, cs, box, "display-power@23b700000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(cs, dcp_power, "reg", pmgr_reg,
							      ARRAY_SIZE(pmgr_reg)), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, dcp_power, "reg-names", "ps"), 0);

	other_power = dcp_s2r_pmc_test_node(test, cs, box, "display-power@23d280000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(cs, other_power, "reg",
							      other_pmgr_reg,
							      ARRAY_SIZE(other_pmgr_reg)), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, other_power, "reg-names", "ps"), 0);

	pmp_wrap = dcp_s2r_pmc_test_node(test, cs, box, "report@9");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, pmp_wrap, "compatible",
							   "apple,t8112-pmp-v2-report-entry"), 0);

	non_pmgr_rst = dcp_s2r_pmc_test_node(test, cs, box, "reset-controller");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, non_pmgr_rst, "compatible",
							   "apple,other-reset"), 0);

	n_dcp_reset = dcp_s2r_pmc_test_node(test, cs, box, "dcp-reset");
	n_dcp_wrap = dcp_s2r_pmc_test_node(test, cs, box, "dcp-wrap");
	n_dcp_direct = dcp_s2r_pmc_test_node(test, cs, box, "dcp-direct");
	n_dcp_fallback = dcp_s2r_pmc_test_node(test, cs, box, "dcp-fallback");
	n_dcp_wrong_pmgr = dcp_s2r_pmc_test_node(test, cs, box, "dcp-wrong-pmgr");
	n_dcp_other_bank = dcp_s2r_pmc_test_node(test, cs, box, "dcp-other-bank");
	dcp_s2r_pmc_test_cs_apply(test, tree);

	ph = dcp_s2r_pmc_test_free_phandle(0x7fff4000);
	ps_fe->phandle = ph;
	ps_cpu->phandle = dcp_s2r_pmc_test_free_phandle(ph + 1);
	ps_other_fe->phandle = dcp_s2r_pmc_test_free_phandle(ps_cpu->phandle + 1);
	dcp_power->phandle = dcp_s2r_pmc_test_free_phandle(ps_other_fe->phandle + 1);
	other_power->phandle = dcp_s2r_pmc_test_free_phandle(dcp_power->phandle + 1);
	pmp_wrap->phandle = dcp_s2r_pmc_test_free_phandle(other_power->phandle + 1);
	non_pmgr_rst->phandle = dcp_s2r_pmc_test_free_phandle(pmp_wrap->phandle + 1);

	cs = dcp_s2r_pmc_test_cs(test, &links);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, ps_cpu, "power-domains",
							ps_fe->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, pmp_wrap, "power-domains",
							ps_cpu->phandle), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_reset, "apple,display-power",
							dcp_power->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_reset, "resets",
							ps_cpu->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_reset, "power-domains",
							pmp_wrap->phandle), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_wrap, "apple,display-power",
							dcp_power->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_wrap, "power-domains",
							pmp_wrap->phandle), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_direct, "apple,display-power",
							dcp_power->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_direct, "power-domains",
							ps_fe->phandle), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_fallback, "apple,display-power",
							dcp_power->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_fallback, "resets",
							non_pmgr_rst->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_fallback, "power-domains",
							ps_cpu->phandle), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_wrong_pmgr, "apple,display-power",
							other_power->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_wrong_pmgr, "resets",
							ps_cpu->phandle), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_other_bank, "apple,display-power",
							dcp_power->phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, n_dcp_other_bank, "power-domains",
							ps_other_fe->phandle), 0);
	dcp_s2r_pmc_test_cs_apply(test, links);

	test->priv = &spy;
	kunit_activate_static_stub(test, dcp_s2r_reapply_idle_bridge,
				   dcp_s2r_pmc_test_reapply_bridge_stub);

	/* Success path: re-applies idle bridge on ps_fe after FE and CPU reach active state. */
	dcp->dev->of_node = n_dcp_reset;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), 0);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_EQ(test, spy.calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, spy.last_np, ps_fe);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(7, 4), spy.fe_at_call), 0xfU);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(7, 4), spy.cpu_at_call), 0xfU);

	/* Non-fatal bridge helper errors must not fail domain power-on. */
	spy.ret = -EOPNOTSUPP;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), 0);
	KUNIT_EXPECT_EQ(test, spy.calls, 2U);
	spy.ret = -EPERM;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), 0);
	KUNIT_EXPECT_EQ(test, spy.calls, 3U);
	spy.ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), 0);
	KUNIT_EXPECT_EQ(test, spy.calls, 4U);
	spy.ret = 0;

	/* Rollback on DISP_CPU timeout must not touch idle-bridge tuning. */
	memset(ctx->ps_regs, 0, sizeof(ctx->ps_regs));
	dcp->s2r_domains_up = false;
	ctx->cpu_stuck = true;
	KUNIT_EXPECT_EQ(test, dcp_s2r_domains_on(dcp), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_EQ(test, spy.calls, 4U);
	ctx->cpu_stuck = false;

	/* Wrapper domain (pmp-v2 report), direct FE, and non-PMGR resets fallback all resolve. */
	dcp->dev->of_node = n_dcp_wrap;
	found = dcp_s2r_find_fe_pd(dcp, dcp_s2r_pmc_test_layout.disp_fe);
	KUNIT_EXPECT_PTR_EQ(test, found, ps_fe);
	of_node_put(found);

	dcp->dev->of_node = n_dcp_direct;
	found = dcp_s2r_find_fe_pd(dcp, dcp_s2r_pmc_test_layout.disp_fe);
	KUNIT_EXPECT_PTR_EQ(test, found, ps_fe);
	of_node_put(found);

	dcp->dev->of_node = n_dcp_fallback;
	found = dcp_s2r_find_fe_pd(dcp, dcp_s2r_pmc_test_layout.disp_fe);
	KUNIT_EXPECT_PTR_EQ(test, found, ps_fe);
	of_node_put(found);

	/* Wrong PMGR bank (both directions), missing display-power, and zero offset return NULL. */
	dcp->dev->of_node = n_dcp_wrong_pmgr;
	KUNIT_EXPECT_NULL(test, dcp_s2r_find_fe_pd(dcp, dcp_s2r_pmc_test_layout.disp_fe));

	dcp->dev->of_node = n_dcp_other_bank;
	KUNIT_EXPECT_NULL(test, dcp_s2r_find_fe_pd(dcp, dcp_s2r_pmc_test_layout.disp_fe));

	dcp->dev->of_node = non_pmgr_rst;
	KUNIT_EXPECT_NULL(test, dcp_s2r_find_fe_pd(dcp, dcp_s2r_pmc_test_layout.disp_fe));

	dcp->dev->of_node = n_dcp_reset;
	KUNIT_EXPECT_NULL(test, dcp_s2r_find_fe_pd(dcp, 0));

	dcp->dev->of_node = NULL;
}
#endif

static struct kunit_case dcp_s2r_pmc_cases[] = {
	KUNIT_CASE(dcp_s2r_pmc_dpms_retry_after_failure),
	KUNIT_CASE(dcp_s2r_pmc_dpms_retry_after_boot_failure),
	KUNIT_CASE(dcp_s2r_pmc_dpms_retry_after_display_on_failure),
	KUNIT_CASE(dcp_s2r_pmc_dpms_retry_after_d572_timeout),
	KUNIT_CASE(dcp_s2r_pmc_dpms_stream_stop_failure_keeps_domains),
	KUNIT_CASE(dcp_s2r_pmc_dpms_disp_drain_before_power_off),
	KUNIT_CASE(dcp_s2r_pmc_dpms_disp_drain_failure_keeps_domains),
	KUNIT_CASE(dcp_s2r_pmc_dpms_no_retry_after_failed_drain),
	KUNIT_CASE(dcp_s2r_pmc_cpu_timeout_rolls_back),
	KUNIT_CASE(dcp_s2r_pmc_cpu_timeout_rollback_failure_crashes),
	KUNIT_CASE(dcp_s2r_pmc_cpu_timeout_keeps_sys_under_pmc),
	KUNIT_CASE(dcp_s2r_pmc_cpu_timeout_lowers_sys_without_pmc),
	KUNIT_CASE(dcp_s2r_pmc_cpu_timeout_stuck_cpu_crashes),
	KUNIT_CASE(dcp_s2r_pmc_prewarm_failure_unwinds),
	KUNIT_CASE(dcp_s2r_pmc_prewarm_stream_stop_failure_crashes),
	KUNIT_CASE(dcp_s2r_pmc_prewarm_power_off_failure_crashes),
	KUNIT_CASE(dcp_s2r_pmc_dpms_fw_already_up),
	KUNIT_CASE(dcp_s2r_pmc_restore_failure_keeps_sys_and_latches),
	KUNIT_CASE(dcp_s2r_pmc_restore_left_on_rollback_failure_latches),
	KUNIT_CASE(dcp_s2r_pmc_ext_stuck_refuses_start_and_cycle),
	KUNIT_CASE(dcp_s2r_pmc_off_rollback_failure_restores_on_unblank),
	KUNIT_CASE(dcp_s2r_pmc_off_rollback_failure_blocks_fe_cpu_if_restore_fails),
	KUNIT_CASE(dcp_s2r_pmc_off_rollback_failure_cpu_timeout_blocks_restart),
	KUNIT_CASE(dcp_s2r_pmc_off_restore_cpu_timeout_blocks_restart),
	KUNIT_CASE(dcp_s2r_pmc_refused_already_off_skips_dart),
#ifdef CONFIG_SUSPEND
	KUNIT_CASE(dcp_s2r_pmc_ext_hold_lights_after_resume),
	KUNIT_CASE(dcp_s2r_pmc_ext_hold_lights_in_deep_resume),
#endif
#if IS_ENABLED(CONFIG_OF_DYNAMIC)
	KUNIT_CASE(dcp_s2r_pmc_domains_on_reapplies_idle_bridge),
#endif
	{}
};

static struct kunit_suite dcp_s2r_pmc_suite = {
	.name = "apple-dcp-s2r-pmc",
	.test_cases = dcp_s2r_pmc_cases,
};

kunit_test_suite(dcp_s2r_pmc_suite);
