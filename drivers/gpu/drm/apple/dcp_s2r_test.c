// SPDX-License-Identifier: GPL-2.0-only
/* Included by dcp.c to verify DART wake ordering on s2r_disp_dart_with_dcp pipelines. */
#include <kunit/of.h>
#include <kunit/platform_device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/driver.h>
#include <linux/irq_sim.h>
#include <linux/irqdesc.h>

enum dcp_s2r_test_op {
	DCP_S2R_TEST_GAPF = 1,
	DCP_S2R_TEST_EXT_DOMAINS_ON,
	DCP_S2R_TEST_DOMAINS_OFF,
	DCP_S2R_TEST_DOMAINS_ON,
	DCP_S2R_TEST_POWER_DARK_OFF,
	DCP_S2R_TEST_DCP_STREAMS_ON,
	DCP_S2R_TEST_DISP_STREAMS_ON,
	DCP_S2R_TEST_EXT_RTKIT_CYCLED,
	DCP_S2R_TEST_EXT_RTKIT_SLEEP,
	DCP_S2R_TEST_WARM_RTKIT_BOOT,
	DCP_S2R_TEST_T8103_13_5_RTKIT_WAKE,
	DCP_S2R_TEST_EXT_WITHDRAW_DPTX,
};

struct dcp_s2r_test_ctx {
	struct apple_dcp *dcp;
	struct device dev;
	struct device dcp_dart;
	struct device disp_dart;
	struct device_node node;
	enum dcp_s2r_test_op ops[8];
	u32 coproc_regs[0x50 / sizeof(u32)];
	u32 dcp_streams;
	u32 disp_streams;
	unsigned int nops;
	unsigned int idle_calls;
	unsigned int undo_calls;
	unsigned int put_darts_calls;
	unsigned int a500_calls;
	int idle_ret;
	int streams_ret;
	int power_ret;
	unsigned int power_calls;
	bool power_d572;
	bool power_leaves_call;
	bool rtkit_crashed;
	bool domains_on_saw_up;
	bool find_darts_missing_dcp;
	bool withdraw_saw_hpd_done;
	bool withdraw_saw_crtc_off;
};

static struct dcp_s2r_test_ctx *dcp_s2r_test_current(struct kunit **out_test)
{
	struct kunit *test = kunit_get_current_test();

	if (out_test)
		*out_test = test;
	return test ? test->priv : NULL;
}

static void dcp_s2r_test_push(struct dcp_s2r_test_ctx *ctx, enum dcp_s2r_test_op op)
{
	struct kunit *test = kunit_get_current_test();

	KUNIT_ASSERT_LT(test, ctx->nops, (unsigned int)ARRAY_SIZE(ctx->ops));
	ctx->ops[ctx->nops++] = op;
}

static int dcp_s2r_test_gapf_ready(struct device *dev)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dev, &ctx->dcp_dart);
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_GAPF);
	return 0;
}

static int dcp_s2r_test_ext_domains_on(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_EXT_DOMAINS_ON);
	/* As the real power-on does once the CPU reads on. */
	dcp->ext_idle_domains_off = false;
	return 0;
}

static int dcp_s2r_test_domains_off(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp->s2r_domains_up = false;
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_DOMAINS_OFF);
	return 0;
}

static int dcp_s2r_test_domains_on(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->domains_on_saw_up = dcp->s2r_domains_up;
	dcp->s2r_domains_up = true;
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_DOMAINS_ON);
	return 0;
}

static int dcp_s2r_test_power_dark(struct device *dev, bool dark)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dev, &ctx->disp_dart);
	KUNIT_EXPECT_FALSE(test, dark);
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_POWER_DARK_OFF);
	return 0;
}

static int dcp_s2r_test_display_streams(struct device *dev, u32 streams, bool on, bool flush)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_TRUE(test, on);
	KUNIT_EXPECT_FALSE(test, flush);
	if (dev == &ctx->dcp_dart) {
		ctx->dcp_streams = streams;
		dcp_s2r_test_push(ctx, DCP_S2R_TEST_DCP_STREAMS_ON);
	} else {
		KUNIT_EXPECT_PTR_EQ(test, dev, &ctx->disp_dart);
		ctx->disp_streams = streams;
		dcp_s2r_test_push(ctx, DCP_S2R_TEST_DISP_STREAMS_ON);
	}
	return ctx->streams_ret;
}

static int dcp_s2r_test_ext_rtkit_wake(struct apple_dcp *dcp, void __iomem *control, bool cycled)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_s2r_test_push(ctx, cycled ? DCP_S2R_TEST_EXT_RTKIT_CYCLED :
					DCP_S2R_TEST_EXT_RTKIT_SLEEP);
	return 0;
}

static int dcp_s2r_test_warm_rtkit_boot(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_WARM_RTKIT_BOOT);
	return 0;
}

static int dcp_s2r_test_t8103_13_5_rtkit_wake(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_T8103_13_5_RTKIT_WAKE);
	return 0;
}

static void dcp_s2r_test_put_darts(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->put_darts_calls++;
	dcp->s2r_dcp_dart = NULL;
	dcp->s2r_disp_dart = NULL;
}

static bool dcp_s2r_test_13_5_wanted(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	return true;
}

static void dcp_s2r_test_find_darts(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	dcp->s2r_dcp_dart = ctx->find_darts_missing_dcp ? NULL : &ctx->dcp_dart;
	dcp->s2r_disp_dart = &ctx->disp_dart;
}

static int dcp_s2r_test_13_5_a500(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->a500_calls++;
	return 0;
}

static int dcp_s2r_test_ext_withdraw_dptx(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->withdraw_saw_hpd_done = completion_done(&dcp->typec_iomfb_hpd_ready);
	ctx->withdraw_saw_crtc_off = READ_ONCE(dcp->typec_crtc_off);
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_EXT_WITHDRAW_DPTX);
	return 0;
}

static struct dcp_s2r_test_ctx *dcp_s2r_test_setup(struct kunit *test,
						   const struct apple_dcp_hw_data *hw)
{
	struct dcp_s2r_test_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dcp = kunit_kzalloc(test, sizeof(*ctx->dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dcp);

	ctx->node.name = "dcp";
	ctx->node.full_name = "dcp";
	ctx->dev.init_name = "dcp-s2r-test";
	ctx->dev.of_node = &ctx->node;
	ctx->dcp_dart.init_name = "dcp-s2r-dcp-dart";
	ctx->disp_dart.init_name = "dcp-s2r-disp-dart";

	ctx->dcp->dev = &ctx->dev;
	ctx->dcp->hw = *hw;
	ctx->dcp->rtk = (struct apple_rtkit *)1;
	ctx->dcp->s2r_dcp_dart = &ctx->dcp_dart;
	ctx->dcp->s2r_disp_dart = &ctx->disp_dart;
	test->priv = ctx;

	kunit_activate_static_stub(test, dcp_s2r_dart_gapf_ready, dcp_s2r_test_gapf_ready);
	kunit_activate_static_stub(test, dcp_s2r_ext_domains_on, dcp_s2r_test_ext_domains_on);
	kunit_activate_static_stub(test, dcp_s2r_domains_on, dcp_s2r_test_domains_on);
	kunit_activate_static_stub(test, dcp_s2r_dart_power_dark, dcp_s2r_test_power_dark);
	kunit_activate_static_stub(test, dcp_s2r_dart_display_streams,
				   dcp_s2r_test_display_streams);
	kunit_activate_static_stub(test, dcp_s2r_ext_rtkit_wake, dcp_s2r_test_ext_rtkit_wake);
	kunit_activate_static_stub(test, dcp_s2r_warm_rtkit_boot, dcp_s2r_test_warm_rtkit_boot);
	kunit_activate_static_stub(test, dcp_external_withdraw_dptx_locked,
				   dcp_s2r_test_ext_withdraw_dptx);

	return ctx;
}

/*
 * T8103 DCPExt: dcp_s2r_ext_start() must not clear display_dark before
 * apple_dart_display_streams(s2r_disp_dart, ..., true, false) restores TTBR/TCR
 * and runs the post-restore TLB invalidation on dark exit.
 */
static void dcp_s2r_t8103_dcpext_wake_order(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8103_dcpext);

	ctx->dcp->ext_idle_domains_off = true;
	KUNIT_ASSERT_EQ(test, dcp_s2r_ext_start(ctx->dcp, true), 0);
	KUNIT_EXPECT_FALSE(test, ctx->dcp->ext_idle_domains_off);
	KUNIT_EXPECT_EQ(test, ctx->nops, 5U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_GAPF);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_S2R_TEST_EXT_DOMAINS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_S2R_TEST_DCP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_DISP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[4], DCP_S2R_TEST_EXT_RTKIT_CYCLED);
	KUNIT_EXPECT_EQ(test, ctx->dcp_streams, dcp_s2r_t8103_ext.dcp_streams);
	KUNIT_EXPECT_EQ(test, ctx->disp_streams, dcp_s2r_t8103_ext.disp_streams);

	ctx->nops = 0;
	ctx->dcp->ext_idle_domains_off = true;
	KUNIT_ASSERT_EQ(test, dcp_s2r_ext_start(ctx->dcp, false), 0);
	KUNIT_EXPECT_FALSE(test, ctx->dcp->ext_idle_domains_off);
	KUNIT_EXPECT_EQ(test, ctx->nops, 5U);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_S2R_TEST_DCP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_DISP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[4], DCP_S2R_TEST_EXT_RTKIT_SLEEP);
}

/* External DCPs without s2r_disp_dart_with_dcp clear dark mode after domain power-on. */
static void dcp_s2r_t8140_dcpext_wake_order(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8140_external);

	KUNIT_ASSERT_EQ(test, dcp_s2r_ext_start(ctx->dcp, true), 0);
	KUNIT_EXPECT_EQ(test, ctx->nops, 5U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_GAPF);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_S2R_TEST_EXT_DOMAINS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_S2R_TEST_POWER_DARK_OFF);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_DCP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[4], DCP_S2R_TEST_EXT_RTKIT_CYCLED);
	KUNIT_EXPECT_EQ(test, ctx->dcp_streams, dcp_s2r_t8140.dcp_streams);
}

/* T8103 internal DCP warm restart keeps the same wake ordering. */
static void dcp_s2r_t8103_warm_restart_wake_order(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8103);

	/*
	 * Only a firmware 27 panel sends the opaque-X property again after a
	 * warm restart (iomfb_opaque_x_restarted()); this pipe keeps its state.
	 */
	atomic_set(&ctx->dcp->iomfb.opaque_x_state, IOMFB_OPAQUE_X_READY);
	KUNIT_ASSERT_EQ(test, dcp_s2r_warm_restart(ctx->dcp), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->dcp->iomfb.opaque_x_state),
			IOMFB_OPAQUE_X_READY);
	KUNIT_EXPECT_EQ(test, ctx->nops, 4U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_S2R_TEST_DCP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_S2R_TEST_DISP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_WARM_RTKIT_BOOT);
	KUNIT_EXPECT_EQ(test, ctx->dcp_streams, dcp_s2r_t8103.dcp_streams);
	KUNIT_EXPECT_EQ(test, ctx->disp_streams, dcp_s2r_t8103.disp_streams);
}

/*
 * T8142 DCPExt (V27 Type-C): DPMS power-off keeps DPTX up, so deep-sleep
 * dcp_external_stop_locked() is what drops the link. It must reinitialize
 * typec_iomfb_hpd_ready and mark typec_crtc_off before lowering HPD so
 * resume waits for IOMFB's fresh VideoInterface/HPD before powering on and
 * setting the mode, and the synthetic unplug does not drop the connector.
 */
static void dcp_s2r_t8142_dcpext_stop_rearms_hpd_ready(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8142_dcpext);
	struct apple_dcp *dcp = ctx->dcp;

	mutex_init(&dcp->external_lock);
	mutex_init(&dcp->hpd_mutex);
	mutex_init(&dcp->iomfb.lock);
	init_completion(&dcp->typec_iomfb_hpd_ready);
	complete_all(&dcp->typec_iomfb_hpd_ready);

	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	dcp->typec_cable_connected = true;
	dcp->dptxport[0].enabled = true;
	dcp->dptxport[0].connected = true;

	scoped_guard(mutex, &dcp->external_lock)
		KUNIT_ASSERT_EQ(test, dcp_external_stop_locked(dcp, dcp->external_generation), 0);

	KUNIT_EXPECT_EQ(test, ctx->nops, 1U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_EXT_WITHDRAW_DPTX);
	KUNIT_EXPECT_FALSE(test, ctx->withdraw_saw_hpd_done);
	KUNIT_EXPECT_TRUE(test, ctx->withdraw_saw_crtc_off);
	KUNIT_EXPECT_FALSE(test, completion_done(&dcp->typec_iomfb_hpd_ready));
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_TRUE(test, dcp->external_stopped);
	KUNIT_EXPECT_TRUE(test, dcp->typec_crtc_off);
}

/*
 * Retained external H17P pipes handle unplugs through dcp_external_hotplug()
 * while presentation is paused; link withdrawal must not pre-set
 * typec_crtc_off or disturb typec_iomfb_hpd_ready.
 */
static void dcp_s2r_t8140_retained_ext_stop_unchanged(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8140_external);
	struct apple_dcp *dcp = ctx->dcp;

	mutex_init(&dcp->external_lock);
	mutex_init(&dcp->hpd_mutex);
	mutex_init(&dcp->iomfb.lock);
	init_completion(&dcp->typec_iomfb_hpd_ready);
	complete_all(&dcp->typec_iomfb_hpd_ready);

	dcp->fw_compat = DCP_FIRMWARE_H17P;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	dcp->typec_cable_connected = true;
	dcp->dptxport[0].enabled = true;
	dcp->dptxport[0].connected = true;

	scoped_guard(mutex, &dcp->external_lock)
		KUNIT_ASSERT_EQ(test, dcp_external_stop_locked(dcp, dcp->external_generation), 0);

	KUNIT_EXPECT_EQ(test, ctx->nops, 1U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_EXT_WITHDRAW_DPTX);
	KUNIT_EXPECT_TRUE(test, ctx->withdraw_saw_hpd_done);
	KUNIT_EXPECT_FALSE(test, ctx->withdraw_saw_crtc_off);
	KUNIT_EXPECT_TRUE(test, completion_done(&dcp->typec_iomfb_hpd_ready));
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_TRUE(test, dcp->external_stopped);
	KUNIT_EXPECT_TRUE(test, dcp->typec_crtc_off);
}

static int dcp_s2r_test_500(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->a500_calls++;
	return 0;
}

/*
 * set_power_state(0)'s chain: with power_d572 the firmware's D572(0) has come by the time it
 * returns (on time, or late after a timeout), and with power_leaves_call its last call is
 * still unanswered.
 */
static int dcp_s2r_test_power(struct apple_dcp *dcp, bool on, bool named_calls, bool oob)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	KUNIT_EXPECT_FALSE(test, on);
	ctx->power_calls++;
	if (ctx->power_leaves_call)
		dcp->ch_cmd.depth = 1;
	if (ctx->power_d572)
		dcp_s2r_dart_power(dcp, 0);
	return ctx->power_ret;
}

static const struct dcp_s2r_test_ops dcp_s2r_test_short_d572 = {
	.d572_timeout_ms = 20,
};

static int dcp_s2r_test_rtkit_idle(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->idle_calls++;
	return ctx->idle_ret;
}

static bool dcp_s2r_test_rtkit_crashed(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	return ctx->rtkit_crashed;
}

static void dcp_s2r_test_idle_undo(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->undo_calls++;
}

static struct dcp_s2r_test_ctx *dcp_s2r_quiesce_test_setup(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8140);
	struct apple_dcp *dcp = ctx->dcp;

	/*
	 * dcp_s2r_quiesce() runs dcp_s2r_put_darts() on entry and error; clear
	 * the unreferenced dummy device pointers from dcp_s2r_test_setup().
	 */
	dcp->s2r_dcp_dart = NULL;
	dcp->s2r_disp_dart = NULL;
	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	dcp->s2r_refused_off = true;
	mutex_init(&dcp->s2r_dart_lock);
	init_completion(&dcp->s2r_dart_done);
	init_waitqueue_head(&dcp->channels_idle_wq);

	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_STATUS / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_STATUS_IDLE | APPLE_DCP_COPROC_CPU_STATUS_STOPPED;

	kunit_activate_static_stub(test, dcp_s2r_500, dcp_s2r_test_500);
	kunit_activate_static_stub(test, dcp_s2r_rtkit_idle, dcp_s2r_test_rtkit_idle);
	kunit_activate_static_stub(test, dcp_s2r_rtkit_crashed, dcp_s2r_test_rtkit_crashed);
	kunit_activate_static_stub(test, dcp_s2r_idle_undo, dcp_s2r_test_idle_undo);
	kunit_activate_static_stub(test, dcp_s2r_power, dcp_s2r_test_power);

	return ctx;
}

/* A sleep that sends set_power_state(0): the display on, the firmware not crashed. */
static struct dcp_s2r_test_ctx *dcp_s2r_quiesce_power_setup(struct kunit *test, int power_ret,
							    bool d572)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_test_setup(test);

	ctx->dcp->s2r_refused_off = false;
	ctx->dcp->s2r_test_ops = &dcp_s2r_test_short_d572;
	ctx->power_ret = power_ret;
	ctx->power_d572 = d572;
	ctx->idle_ret = 0;
	ctx->rtkit_crashed = false;
	return ctx;
}

/*
 * A refused RTKit idle must not send a second apple_rtkit_idle_with() while AP
 * power may already be idle: fail straight into the undo path and leave the
 * running firmware marked s2r_refused_off.
 */
static void dcp_s2r_quiesce_refused_idle_no_retry(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_test_setup(test);
	u32 status = 0;

	ctx->idle_ret = -ETIME;
	ctx->rtkit_crashed = false;

	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(ctx->dcp, &status), -ETIME);
	KUNIT_EXPECT_EQ(test, ctx->idle_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->undo_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->dcp->s2r_refused_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->dcp->crashed));
}

/*
 * If RTKit reports a crash during the idle attempt, do not send AP on or leave
 * s2r_refused_off pretending the firmware is still running.
 */
static void dcp_s2r_quiesce_crashed_idle_skips_undo(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_test_setup(test);
	u32 status = 0;

	ctx->idle_ret = -ETIME;
	ctx->rtkit_crashed = true;
	ctx->dcp->s2r_refused_off = true;

	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(ctx->dcp, &status), -ETIME);
	KUNIT_EXPECT_EQ(test, ctx->idle_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->undo_calls, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->dcp->s2r_refused_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->dcp->crashed));
}

/*
 * set_power_state(0) answered after its time, its D572 come: the display is off as on
 * time, and the stop goes on to A500 and idle with the firmware not marked crashed.
 */
static void dcp_s2r_quiesce_late_power_off_continues(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_power_setup(test, -ETIMEDOUT, true);
	u32 status = 0;

	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(ctx->dcp, &status), 0);
	KUNIT_EXPECT_EQ(test, ctx->power_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->a500_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->idle_calls, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->dcp->s2r_refused_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->dcp->crashed));
}

/* Late and no D572 either: the display isn't known to be off, as before. */
static void dcp_s2r_quiesce_late_power_off_no_d572(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_power_setup(test, -ETIMEDOUT, false);
	u32 status = 0;

	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(ctx->dcp, &status), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->a500_calls, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->dcp->s2r_refused_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->dcp->crashed));
}

/* A firmware that crashed gets no wait. */
static void dcp_s2r_quiesce_power_off_crashed_no_wait(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_power_setup(test, -ETIMEDOUT, true);
	u32 status = 0;

	ctx->rtkit_crashed = true;
	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(ctx->dcp, &status), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->a500_calls, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->dcp->s2r_refused_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->dcp->crashed));
}

/*
 * D572 come but set_power_state(0) still unanswered: no A500 on the busy channel. Refused
 * with the display off and the firmware left running, so the next sleep needs no second
 * power-off.
 */
static void dcp_s2r_quiesce_late_power_off_call_pending(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_power_setup(test, -ETIMEDOUT, true);
	u32 status = 0;

	ctx->power_leaves_call = true;
	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(ctx->dcp, &status), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->a500_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->undo_calls, 0U);
	KUNIT_EXPECT_TRUE(test, ctx->dcp->s2r_refused_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->dcp->crashed));
}

/* On time, as before: one wait, no late path. */
static void dcp_s2r_quiesce_power_off_on_time(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_power_setup(test, 0, true);
	u32 status = 0;

	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(ctx->dcp, &status), 0);
	KUNIT_EXPECT_EQ(test, ctx->a500_calls, 1U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->dcp->crashed));
}

static void dcp_s2r_quiesce_idle_success(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_test_setup(test);
	u32 status = 0;

	ctx->idle_ret = 0;
	ctx->rtkit_crashed = false;

	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(ctx->dcp, &status), 0);
	KUNIT_EXPECT_EQ(test, ctx->idle_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->undo_calls, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->dcp->s2r_refused_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->dcp->crashed));
	KUNIT_EXPECT_EQ(test, status,
			(u32)(APPLE_DCP_COPROC_CPU_STATUS_IDLE |
			      APPLE_DCP_COPROC_CPU_STATUS_STOPPED));
}

/* A phandle into the wrong PMGR must not arm a stop it cannot restart. */
static void dcp_s2r_south_pmgr_layout(struct kunit *test)
{
	static const struct {
		const char *node;
		u32 index;
		enum dcp_firmware_version fw;
		u32 cpu, fe, sys;
		bool ext_idle;
	} cases[] = {
		{ "dcp2", 3, DCP_FIRMWARE_V_13_5, 0x1e8, 0x1e0, 0x1d0 },
		{ "dcp3", 4, DCP_FIRMWARE_V_13_5, 0x238, 0x230, 0x220 },
		{ "dcp-wrong-bank", 3, DCP_FIRMWARE_V_13_5 },
		{ "dcp2", 5, DCP_FIRMWARE_V_13_5 },
		{ "dcp2", 3, DCP_FIRMWARE_V_27_0 },
		{ "dcp3", 4, DCP_FIRMWARE_V_27_0 },
		{ "dcp-base", 1, DCP_FIRMWARE_V_27_0, .ext_idle = true },
		{ "dcp-base", 2, DCP_FIRMWARE_V_27_0, .ext_idle = true },
	};
	struct device_node *root;
	struct device dev = { .init_name = "dcp-south-pmgr-test" };
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	u32 na, ns;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = &dev;
	/* The fixture has the same root cell sizes as the Apple trees and QEMU virt. */
	if (of_property_read_u32(of_root, "#address-cells", &na) || na != 2 ||
	    of_property_read_u32(of_root, "#size-cells", &ns) || ns != 2)
		kunit_skip(test, "fixture requires a 64-bit root address and size");
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_methods);
	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, dcp_south_pmgr_test), 0);
	root = of_find_node_by_path("/dcp-south-pmgr-test");
	KUNIT_ASSERT_NOT_NULL(test, root);
	of_node_put_kunit(test, root);

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct dcp_s2r_layout *l;

		dev.of_node = of_get_child_by_name(root, cases[i].node);
		KUNIT_ASSERT_NOT_NULL(test, dev.of_node);
		of_node_put_kunit(test, dev.of_node);
		dcp->hw = apple_dcp_hw_t6020_dcpext;
		/* Even with untested layouts admitted, 27 must not use the 13.5 words. */
		dcp->hw.s2r_untested = false;
		dcp->fw_compat = cases[i].fw;
		dcp->index = cases[i].index;
		dcp_s2r_t6020_ext_init(dcp);
		dcp_s2r_check_dt(dcp);
		l = dcp_s2r_13_5_layout(dcp);
		if (cases[i].cpu) {
			KUNIT_ASSERT_NOT_NULL(test, l);
			KUNIT_EXPECT_EQ(test, l->disp_cpu, cases[i].cpu);
			KUNIT_EXPECT_EQ(test, l->disp_fe, cases[i].fe);
			KUNIT_EXPECT_EQ(test, l->disp_sys, cases[i].sys);
		} else {
			KUNIT_EXPECT_NULL(test, l);
		}
		/* The new windows do not extend the 27 stop/idle paths beyond DISPEXT0/1. */
		KUNIT_EXPECT_EQ(test, dcp_s2r_ext_capable(dcp), cases[i].ext_idle);
		KUNIT_EXPECT_EQ(test, dcp_ext_idle_capable(dcp), cases[i].ext_idle);
	}
}

#if IS_ENABLED(CONFIG_APPLE_SOC_SLEEP) && IS_ENABLED(CONFIG_GPIOLIB)
struct dcp_s2r_replay_case {
	const char *name;
	int masked;
	int post_enable;
	bool plugged;
};

struct dcp_s2r_recheck_case {
	const char *name;
	unsigned int first_error;
	bool persistent;
};

struct dcp_s2r_hdmi_test {
	struct apple_dcp dcp;
	struct kunit *test;
	struct apple_connector connector;
	struct apple_epic_service service;
	struct gpio_chip gpio;
	struct completion hotplug;
	struct completion unplug_report;
	struct completion service_request;
	bool service_live;
	enum {
		DCP_TEST_NO_PENDING_HPD,
		DCP_TEST_FINISH_CONNECT,
		DCP_TEST_FINISH_UNPLUG,
		DCP_TEST_FINISH_EDGE,
		DCP_TEST_RUN_HPD_THREAD,
	} pending_hpd;
	bool low_during_suspend;
	struct device_node node;
	bool converter_pulse;
	bool pulse_rise_irq;
	int pulse_pair_sample;
	u64 pulse_start_ns;
	bool pulse_during_release;
	bool pulse_during_quiesce;
	bool replug_during_release;
	bool fail_first_masked_sample;
	bool unplug_while_masked;
	bool unplug_after_sample;
	unsigned int fail_unmasked_sample;
	bool fail_all_unmasked;
	const struct dcp_s2r_replay_case *replay;
	const struct dcp_s2r_recheck_case *recheck;
	unsigned int masked_errors;
	unsigned int post_enable_reads;
	unsigned int retries_in_irq;
	unsigned int first_retry_budget;
	unsigned int post_enable_errors;
	unsigned int irq_errors;
	bool connected_in_irq;
	unsigned int retry_reads;
	unsigned int connects;
	unsigned int poweroffs;
	bool retry_read_error;
	bool recovered_hpd;
	bool defer_unplug;
	struct completion deliver_unplug;
	struct work_struct *unplug_worker;
	bool firmware_unplug;
	int release_hpd;
	bool reported_at_release;
	u64 generation_at_release;
	int level;
	int release_error;
	unsigned int releases;
	unsigned int drains;
	int prepare_error;
	int saved_ext_sleep;
};

static void dcp_s2r_test_hpd_pulse(struct dcp_s2r_hdmi_test *ctx)
{
	WRITE_ONCE(ctx->level, 1);
	dcp_dp2hdmi_hpd_edge(ctx->dcp.hdmi_hpd_irq, &ctx->dcp);
	WRITE_ONCE(ctx->level, 0);
	dcp_dp2hdmi_hpd_edge(ctx->dcp.hdmi_hpd_irq, &ctx->dcp);
}

static int dcp_s2r_test_hpd(struct gpio_chip *gc, unsigned int line)
{
	struct dcp_s2r_hdmi_test *ctx = gpiochip_get_data(gc);

	/* Let the held report run after suspend has cleared the connector snapshot. */
	if (ctx->defer_unplug && current_work()) {
		ctx->unplug_worker = current_work();
		if (!wait_for_completion_timeout(&ctx->deliver_unplug, 2 * HZ))
			return -ETIMEDOUT;
		return READ_ONCE(ctx->level);
	}

	/* Deliver both edges between two low reads through the production top half. */
	if (ctx->pulse_pair_sample && !ctx->dcp.s2r_hdmi_irq_disabled &&
	    !--ctx->pulse_pair_sample)
		dcp_s2r_test_hpd_pulse(ctx);
	if (ctx->converter_pulse) {
		u64 now = ktime_get_ns();

		if (!ctx->pulse_start_ns)
			ctx->pulse_start_ns = now;
		if (now - ctx->pulse_start_ns < NSEC_PER_MSEC)
			return 0;
		/* Deliver the modeled rise before returning the recovered level. */
		if (ctx->pulse_rise_irq && smp_load_acquire(&ctx->dcp.hdmi_hpd_count_only)) {
			ctx->pulse_rise_irq = false;
			generic_handle_irq_safe(ctx->dcp.hdmi_hpd_irq);
		}
		return 1;
	}
	if (ctx->low_during_suspend && (READ_ONCE(ctx->dcp.hdmi_hpd_count_only) ||
					READ_ONCE(ctx->dcp.s2r_hdmi_irq_disabled)))
		return 0;
	if (ctx->fail_first_masked_sample && ctx->dcp.s2r_hdmi_irq_disabled) {
		ctx->fail_first_masked_sample = false;
		/* The next sample sees a plug that arrived while the IRQ was masked. */
		WRITE_ONCE(ctx->level, 1);
		return -EIO;
	}
	if (ctx->unplug_while_masked && ctx->dcp.s2r_hdmi_irq_disabled) {
		int sampled = ctx->level;

		ctx->unplug_while_masked = false;
		WRITE_ONCE(ctx->level, 0);
		if (ctx->firmware_unplug)
			disconnected_hpd_event(&ctx->connector);
		if (ctx->unplug_after_sample)
			return sampled;
	}
	if ((ctx->replay || ctx->recheck) && current_work() == &ctx->dcp.hdmi_recheck_wq.work) {
		ctx->retry_reads++;
		if (ctx->retry_read_error)
			return -EIO;
		if (ctx->recheck && ctx->retry_reads == ctx->recheck->first_error + 1)
			ctx->first_retry_budget = ctx->dcp.hdmi_hpd_retries;
		if (ctx->recheck && (ctx->retry_reads == ctx->recheck->first_error ||
				     (ctx->recheck->persistent &&
				      ctx->retry_reads > ctx->recheck->first_error)))
			return -EIO;
		return READ_ONCE(ctx->level);
	}

	if (ctx->replay) {
		if (irqd_irq_disabled(irq_get_irq_data(ctx->dcp.hdmi_hpd_irq))) {
			if (ctx->replay->masked < 0)
				ctx->masked_errors++;
			return ctx->replay->masked;
		}
		if (ctx->recovered_hpd)
			return READ_ONCE(ctx->level);
		if (kunit_get_current_test()) {
			/* A low post-enable sample makes replay read the GPIO once more. */
			if (++ctx->post_enable_reads == 1 && ctx->replay->post_enable == 0)
				return 0;
			ctx->post_enable_errors++;
		} else {
			ctx->irq_errors++;
		}
		return -EIO;
	}
	/* Inject the error in suspend/resume, independently of the threaded IRQ's read. */
	if (kunit_get_current_test() && !ctx->unplug_while_masked &&
	    !ctx->dcp.s2r_hdmi_irq_disabled &&
	    (ctx->fail_all_unmasked || (ctx->fail_unmasked_sample && !--ctx->fail_unmasked_sample)))
		return -EIO;
	return READ_ONCE(ctx->level);
}

static irqreturn_t dcp_s2r_test_hotplug(int irq, void *data)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(data, struct dcp_s2r_hdmi_test, dcp);

	if (ctx->replay || ctx->recheck) {
		irqreturn_t ret = dcp_dp2hdmi_hpd(irq, data);

		/* The worker synchronizes this IRQ before touching the port. */
		if (ctx->recheck)
			WRITE_ONCE(ctx->level, 1);
		ctx->retries_in_irq = ctx->dcp.hdmi_hpd_retries;
		ctx->connected_in_irq = ctx->dcp.dptxport[0].connected;
		complete(&ctx->hotplug);
		return ret;
	}

	if (gpiod_get_value_cansleep(ctx->dcp.hdmi_hpd) > 0) {
		complete(&ctx->hotplug);
		if (ctx->pending_hpd) {
			bool count_only;

			if (read_poll_timeout(smp_load_acquire, count_only, count_only, 100,
					      USEC_PER_SEC, false, &ctx->dcp.hdmi_hpd_count_only))
				return IRQ_HANDLED;
			if (ctx->pending_hpd == DCP_TEST_RUN_HPD_THREAD) {
				ctx->pending_hpd = DCP_TEST_NO_PENDING_HPD;
				return dcp_dp2hdmi_hpd(irq, data);
			}
			if (ctx->pending_hpd == DCP_TEST_FINISH_UNPLUG) {
				WRITE_ONCE(ctx->level, 0);
				disconnected_hpd_event(&ctx->connector);
			} else if (ctx->pending_hpd == DCP_TEST_FINISH_EDGE) {
				WRITE_ONCE(ctx->dcp.hdmi_hpd_suppressed, true);
			} else {
				WRITE_ONCE(ctx->dcp.dptxport[0].connected, true);
			}
			ctx->pending_hpd = DCP_TEST_NO_PENDING_HPD;
		}
	}
	return IRQ_HANDLED;
}

static void dcp_s2r_test_unplug_report(struct work_struct *work)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(work, struct dcp_s2r_hdmi_test,
						     connector.hotplug_wq);

	complete(&ctx->unplug_report);
}

static void dcp_s2r_test_noop_work(struct work_struct *work)
{
}

static int dcp_s2r_test_release_display(struct apple_dcp *dcp, u32 port)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);
	struct kunit *test = ctx->test;

	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->level), ctx->release_hpd);
	KUNIT_EXPECT_EQ(test, port, 0U);
	KUNIT_EXPECT_PTR_EQ(test, dcp->dptxport[port].service, &ctx->service);
	ctx->reported_at_release = dcp->hdmi_s2r_reported;
	ctx->generation_at_release = dcp->hdmi_presence.generation;
	ctx->releases++;
	if (ctx->release_error)
		return ctx->release_error;
	if (ctx->replug_during_release)
		WRITE_ONCE(ctx->level, 1);
	if (ctx->pulse_during_release)
		dcp_s2r_test_hpd_pulse(ctx);
	return 0;
}

static int dcp_s2r_test_typec_release(struct apple_dcp *dcp, s64 ms[2])
{
	dcp->active_typec_route = NULL;
	ms[0] = 0;
	ms[1] = 0;
	return 1;
}

static int dcp_s2r_test_hdmi_drain(struct apple_dcp *dcp)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_s2r_hdmi_test *ctx = test->priv;

	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	if (ctx->pulse_during_quiesce) {
		WRITE_ONCE(ctx->level, 1);
		KUNIT_EXPECT_EQ(test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
		WRITE_ONCE(ctx->level, 0);
		KUNIT_EXPECT_EQ(test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
	}
	ctx->drains++;
	return 0;
}

static int dcp_s2r_test_hdmi_prepare(struct apple_dcp *dcp)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);

	if (ctx->prepare_error)
		return ctx->prepare_error;
	dcp_hdmi_disable(dcp);
	dcp->sleep_v27->phase = V27_PREPARED;
	return 0;
}

static int dcp_s2r_test_hdmi_restart(struct apple_dcp *dcp)
{
	dcp_hdmi_enable(dcp);
	dcp->sleep_v27->phase = V27_LIVE;
	return 0;
}

static void dcp_s2r_test_dispose_irq(void *data)
{
	struct apple_dcp *dcp = data;

	irq_dispose_mapping(dcp->hdmi_hpd_irq);
}

static struct dcp_s2r_hdmi_test *dcp_s2r_hdmi_setup(struct kunit *test)
{
	static const char compat[] = "apple,t6050-dcpext";
	static u8 args[8];
	static struct property props[] = {
		{ .name = "compatible", .value = (void *)compat, .length = sizeof(compat),
		  .next = &props[1] },
		{ .name = "apple,sleep-power-args", .value = args, .length = sizeof(args),
		  .next = &props[2] },
		{ .name = "apple,sleep-a500-args", .value = args, .length = sizeof(args) },
	};
	struct dcp_s2r_hdmi_test *ctx;
	struct platform_device_info info = { .name = "dcp-s2r-hdmi", .id = PLATFORM_DEVID_NONE };
	struct platform_device *pdev;
	struct irq_domain *domain;
	struct apple_dcp *dcp;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->test = test;
	test->priv = ctx;
	dcp = &ctx->dcp;
	dcp->test_dptx_release = dcp_s2r_test_release_display;
	pdev = kunit_platform_device_register_full(test, &info);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	platform_set_drvdata(pdev, dcp);
	dev = &pdev->dev;
	ctx->gpio = (struct gpio_chip) {
		.label = dev_name(dev), .parent = dev, .get = dcp_s2r_test_hpd,
		.base = -1, .ngpio = 1,
	};
	KUNIT_ASSERT_EQ(test, devm_gpiochip_add_data(dev, &ctx->gpio, ctx), 0);
	dcp->hdmi_hpd = gpio_device_get_desc(ctx->gpio.gpiodev, 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dcp->hdmi_hpd);

	domain = devm_irq_domain_create_sim(dev, NULL, 1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, domain);
	dcp->hdmi_hpd_irq = irq_create_mapping(domain, 0);
	KUNIT_ASSERT_GT(test, dcp->hdmi_hpd_irq, 0);
	KUNIT_ASSERT_EQ(test, devm_add_action_or_reset(dev, dcp_s2r_test_dispose_irq, dcp), 0);
	init_completion(&ctx->hotplug);
	KUNIT_ASSERT_EQ(test, devm_request_threaded_irq(dev, dcp->hdmi_hpd_irq,
							dcp_dp2hdmi_hpd_edge,
							dcp_s2r_test_hotplug, IRQF_ONESHOT,
							dev_name(dev), dcp), 0);
	dcp->dev = dev;
	ctx->node.properties = props;
	dev->of_node = &ctx->node;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_test_clear_of_node, dev), 0);
	dcp->hw = apple_dcp_hw_t6050_dcpext;
	dcp->active = true;
	dcp->retain_dma = true;
	dcp->rtk = (struct apple_rtkit *)ctx;
	dcp->connector = &ctx->connector;
	dcp->fixed_connector = dcp->connector;
	mutex_init(&dcp->modes_lock);
	mutex_init(&dcp->hdmi_off_lock);
	dcp_fabric_init(dcp);
	spin_lock_init(&dcp->mode_state.lock);
	init_completion(&ctx->unplug_report);
	KUNIT_ASSERT_EQ(test, devm_work_autocancel(dev, &ctx->connector.hotplug_wq,
						   dcp_s2r_test_unplug_report), 0);
	KUNIT_ASSERT_EQ(test, devm_work_autocancel(dev, &ctx->connector.bl_sync_wq,
						   dcp_s2r_test_noop_work), 0);
	KUNIT_ASSERT_EQ(test, devm_work_autocancel(dev, &dcp->vblank_wq,
						   dcp_s2r_test_noop_work), 0);
	mutex_init(&dcp->hpd_mutex);
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	KUNIT_ASSERT_EQ(test, dcp_hdmi_init(dcp), 0);
	dcp_hdmi_enable(dcp);
	dcp->dptxport[0].service = &ctx->service;
	dcp->dptxport[0].enabled = true;
	dcp->dptxport[0].connected = true;
	kunit_activate_static_stub(test, dcp_v27_ext_quiesce, dcp_s2r_test_hdmi_drain);
	kunit_activate_static_stub(test, dcp_v27_prepare_firmware, dcp_s2r_test_hdmi_prepare);
	kunit_activate_static_stub(test, dcp_v27_reopen_live, dcp_s2r_test_hdmi_restart);

	return ctx;
}

static void dcp_s2r_test_restore_ext_sleep(void *data)
{
	struct dcp_s2r_hdmi_test *ctx = data;

	t6050_ext_sleep = ctx->saved_ext_sleep;
}

static void dcp_s2r_test_set_release(struct kunit *test, bool enable)
{
	struct dcp_s2r_hdmi_test *ctx = test->priv;

	ctx->saved_ext_sleep = t6050_ext_sleep;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_s2r_test_restore_ext_sleep,
							ctx), 0);
	t6050_ext_sleep = enable;
}

static void dcp_s2r_v27_fixed_hdmi(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	dcp_s2r_test_set_release(test, true);

	/* A high GPIO vetoes suspend even before DRM has reported the sink. */
	ctx->level = 1;
	KUNIT_EXPECT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);
	KUNIT_EXPECT_EQ(test, ctx->drains, 0U);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));

	/* The physical cable also vetoes sleep with an idle RemotePort. */
	dcp->dptxport[0].connected = false;
	KUNIT_EXPECT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);

	dcp->dptxport[0].connected = true;
	ctx->level = 0;
	ctx->prepare_error = -ECANCELED;
	KUNIT_EXPECT_EQ(test, dcp_v27_sleep_suspend(dcp), -ECANCELED);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_EQ(test, ctx->drains, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27_torn);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27->ext_torn);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);

	/* A plug after successful preparation must reach the handler on resume. */
	dcp->dptxport[0].connected = true;
	ctx->prepare_error = 0;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_ASSERT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_ASSERT_TRUE(test, irqd_irq_disabled(irq));
	ctx->level = 1;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_EXPECT_EQ(test, ctx->releases, 2U);
	KUNIT_EXPECT_EQ(test, ctx->drains, 2U);
}

static void dcp_s2r_v27_hdmi_plug_gpio_error(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->dptxport[0].connected = false;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_ASSERT_TRUE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
	ctx->level = 1;
	ctx->fail_unmasked_sample = 2;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(dcp->hdmi_hpd), -EIO);
}

static void dcp_s2r_v27_hdmi_masked_plug(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp->dptxport[0].connected = false;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_ASSERT_TRUE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
	WRITE_ONCE(ctx->level, 1);
	ctx->fail_all_unmasked = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(dcp->hdmi_hpd), -EIO);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
}

static int dcp_s2r_test_connect_port(struct apple_dcp *dcp, u32 port)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);

	ctx->connects++;
	dcp->dptxport[port].connected = true;
	return 0;
}

static void dcp_s2r_test_drain_replay(void *data)
{
	struct apple_dcp *dcp = data;

	synchronize_irq(dcp->hdmi_hpd_irq);
	disable_delayed_work_sync(&dcp->hdmi_recheck_wq);
}

static void dcp_s2r_test_enable_recheck(struct kunit *test, struct apple_dcp *dcp)
{
	enable_delayed_work(&dcp->hdmi_recheck_wq);
	KUNIT_ASSERT_EQ(test, devm_add_action_or_reset(dcp->dev, dcp_s2r_test_drain_replay, dcp),
			0);
	dcp->test_dptx_connect = dcp_s2r_test_connect_port;
	dcp->dptxport[0].connected = false;
}

static int dcp_s2r_test_unplug_during_connect(struct apple_dcp *dcp, u32 port)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);

	/* The IRQ handles the unplug before the retry has a link to release. */
	ctx->level = 0;
	dcp_dp2hdmi_hpd(dcp->hdmi_hpd_irq, dcp);
	return dcp_s2r_test_connect_port(dcp, port);
}

static void dcp_s2r_desktop_unplug_during_connect(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_enable_recheck(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	dcp->test_dptx_connect = dcp_s2r_test_unplug_during_connect;
	ctx->level = 1;
	dcp->hdmi_hpd_retries = 1;
	mod_delayed_work(system_freezable_wq, &dcp->hdmi_recheck_wq, 0);
	flush_delayed_work(&dcp->hdmi_recheck_wq);

	KUNIT_EXPECT_EQ(test, ctx->connects, 1U);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
}

static const struct dcp_s2r_replay_case dcp_s2r_replay_cases[] = {
	{ "masked high, recover low", 1, -EIO, false },
	{ "masked high, recover high", 1, -EIO, true },
	{ "all reads fail, recover low", -EIO, -EIO, false },
	{ "all reads fail, recover high", -EIO, -EIO, true },
	{ "low then fallback read fails", 0, 0, true },
};

KUNIT_ARRAY_PARAM_DESC(dcp_s2r_replay, dcp_s2r_replay_cases, name);

static void dcp_s2r_v27_hdmi_replay_read_error(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	const struct dcp_s2r_replay_case *param = test->param_value;
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_enable_recheck(test, dcp);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_ASSERT_TRUE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
	ctx->level = param->plugged;
	ctx->replay = param;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_EXPECT_EQ(test, ctx->masked_errors, (unsigned int)(param->masked < 0));
	KUNIT_EXPECT_EQ(test, ctx->post_enable_errors, 1U);
	KUNIT_EXPECT_EQ(test, ctx->irq_errors, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->connected_in_irq);
	KUNIT_EXPECT_EQ(test, ctx->retries_in_irq, 5U);
	flush_delayed_work(&dcp->hdmi_recheck_wq);
	KUNIT_EXPECT_EQ(test, ctx->retry_reads, param->plugged ? 2U : 1U);
	KUNIT_EXPECT_EQ(test, ctx->connects, (unsigned int)param->plugged);
	KUNIT_EXPECT_EQ(test, dcp->dptxport[0].connected, param->plugged);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_hpd_retries, 0U);
}

struct dcp_s2r_reconnect_case {
	const char *name;
	bool desktop;
	bool plugged;
	bool port_connected;
	bool resume;
	bool persistent;
	bool edge;
};

static const struct dcp_s2r_reconnect_case dcp_s2r_reconnect_cases[] = {
	{ "fixed HDMI recovers low" },
	{ "fixed HDMI recovers high", .plugged = true },
	{ "desktop HDMI recovers low", .desktop = true },
	{ "desktop HDMI recovers high", .desktop = true, .plugged = true },
	{ "desktop idle port recovers low", .desktop = true, .port_connected = true },
	{ "resume recovers low", .resume = true },
	{ "resume recovers high", .resume = true, .plugged = true },
	{ "bring-up exhausts five reads", .persistent = true },
	{ "resume edge recovers low", .resume = true, .edge = true },
	{ "bring-up edge recovers high", .edge = true, .plugged = true },
};

KUNIT_ARRAY_PARAM_DESC(dcp_s2r_reconnect, dcp_s2r_reconnect_cases, name);

static void dcp_s2r_test_poweroff(struct apple_dcp *dcp, bool pipe_unplugged)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);

	KUNIT_EXPECT_TRUE(ctx->test, dcp_fabric_test_locked());
	KUNIT_EXPECT_FALSE(ctx->test, pipe_unplugged);
	ctx->poweroffs++;
}

static void dcp_s2r_hdmi_reconnect_read_error(struct kunit *test)
{
	static const struct dcp_s2r_replay_case error = { .masked = -EIO };
	const struct dcp_s2r_reconnect_case *param = test->param_value;
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	unsigned int i;

	dcp_s2r_test_enable_recheck(test, dcp);
	if (param->desktop)
		dcp->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	dcp->test_poweroff = dcp_s2r_test_poweroff;
	dcp->dptxport[0].connected = param->port_connected;
	ctx->connector.connected = param->resume;
	ctx->retry_read_error = param->persistent;
	ctx->replay = &error;
	ctx->level = param->plugged;
	if (param->resume) {
		dcp_s2r_hdmi_irq_disable(dcp);
		dcp_fixed_hdmi_reconnect(dcp, false);
		dcp_s2r_hdmi_irq_enable(dcp);
	} else {
		/* Probe requests the IRQ disabled. */
		disable_irq(dcp->hdmi_hpd_irq);
		KUNIT_ASSERT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	}
	KUNIT_EXPECT_EQ(test, ctx->masked_errors, 1U);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_reconnect_action, param->resume ?
			DCP_HDMI_RECONNECT_UNPLUG : DCP_HDMI_RECONNECT_POWEROFF);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_hpd_retries, 5U);

	if (param->edge) {
		ctx->recovered_hpd = true;
		KUNIT_ASSERT_EQ(test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
		KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
		KUNIT_EXPECT_EQ(test, dcp->hdmi_reconnect_action, DCP_HDMI_RECONNECT_NONE);
	}
	for (i = 0; i < 5; i++)
		flush_delayed_work(&dcp->hdmi_recheck_wq);
	if (param->persistent)
		KUNIT_EXPECT_EQ(test, ctx->retry_reads, 5U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_recheck_wq));
	KUNIT_EXPECT_EQ(test, ctx->connects, (unsigned int)param->plugged);
	KUNIT_EXPECT_EQ(test, dcp->dptxport[0].connected, param->plugged);
	KUNIT_EXPECT_EQ(test, ctx->releases, (unsigned int)param->port_connected);
	KUNIT_EXPECT_EQ(test, ctx->connector.connected, param->resume && param->plugged);
	KUNIT_EXPECT_EQ(test, ctx->poweroffs, (unsigned int)(!param->resume && !param->plugged &&
							     !param->persistent));
	KUNIT_EXPECT_EQ(test, dcp->hdmi_reconnect_action, DCP_HDMI_RECONNECT_NONE);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_hpd_retries, 0U);
}

static void dcp_s2r_test_plug_during_poweroff(struct apple_dcp *dcp, bool pipe_unplugged)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);

	dcp_s2r_test_poweroff(dcp, pipe_unplugged);
	ctx->recovered_hpd = true;
	WRITE_ONCE(ctx->level, 1);
	KUNIT_EXPECT_EQ(ctx->test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
	KUNIT_EXPECT_FALSE(ctx->test, READ_ONCE(dcp->dptxport[0].connected));
}

static void dcp_s2r_hdmi_plug_during_poweroff(struct kunit *test)
{
	static const struct dcp_s2r_replay_case error = { .masked = -EIO };
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_enable_recheck(test, dcp);
	ctx->replay = &error;
	dcp->test_poweroff = dcp_s2r_test_plug_during_poweroff;
	disable_irq(dcp->hdmi_hpd_irq);
	KUNIT_ASSERT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	flush_delayed_work(&dcp->hdmi_recheck_wq);
	synchronize_irq(dcp->hdmi_hpd_irq);
	KUNIT_EXPECT_EQ(test, ctx->poweroffs, 1U);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 1);
	KUNIT_EXPECT_EQ(test, ctx->connects, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->connected_in_irq);
}

/* Run the bring-up retry while the idle port is in count-only mode. */
static int dcp_s2r_test_flush_hdmi_retry(struct apple_dcp *dcp, s64 ms[2])
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);
	struct kunit *test = ctx->test;

	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->hdmi_hpd_count_only));
	flush_delayed_work(&dcp->hdmi_recheck_wq);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_hpd_suppressed);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_reconnect_action, DCP_HDMI_RECONNECT_POWEROFF);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_hpd_retries, 0U);
	KUNIT_EXPECT_EQ(test, ctx->poweroffs, 0U);
	ms[0] = 0;
	ms[1] = 0;
	return 0;
}

static void dcp_s2r_v27_hdmi_refused_poweroff(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, true);
	dcp_s2r_test_enable_recheck(test, dcp);
	dcp->test_poweroff = dcp_s2r_test_poweroff;
	ctx->fail_unmasked_sample = 1;
	disable_irq(dcp->hdmi_hpd_irq);
	KUNIT_ASSERT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_ASSERT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_ASSERT_EQ(test, dcp->hdmi_reconnect_action, DCP_HDMI_RECONNECT_POWEROFF);
	kunit_activate_static_stub(test, dcp_fabric_sleep_release, dcp_s2r_test_flush_hdmi_retry);

	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_hpd_retries, 5U);
	KUNIT_EXPECT_TRUE(test, flush_delayed_work(&dcp->hdmi_recheck_wq));
	KUNIT_EXPECT_EQ(test, ctx->poweroffs, 1U);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_reconnect_action, DCP_HDMI_RECONNECT_NONE);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_hpd_retries, 0U);
}

static void dcp_s2r_v27_hdmi_converter_pulse(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	s64 edges;

	ctx->converter_pulse = true;
	KUNIT_EXPECT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_NE(test, ctx->pulse_start_ns, 0ULL);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);

	/* Keep the top half active without scheduling converter firmware work. */
	dcp_hdmi_disable(dcp);
	ctx->converter_pulse = false;
	ctx->pulse_pair_sample = 2;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_qualify_low(dcp, DCP_HDMI_RELEASE_STALE, &edges));
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), edges + 2);

	/* Edges arriving by the locked GPIO recheck invalidate a qualified low. */
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_qualify_low(dcp, DCP_HDMI_RELEASE_STALE, &edges));
	ctx->pulse_pair_sample = 1;
	KUNIT_EXPECT_EQ(test, dcp_hdmi_release_low(dcp, DCP_HDMI_RELEASE_STALE, edges), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), edges + 2);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);
}

static int dcp_s2r_test_converter_irq(struct apple_dcp *dcp)
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	ctx->service_live = !irqd_irq_disabled(irq) && !READ_ONCE(dcp->hdmi_hpd_count_only) &&
			    READ_ONCE(dcp->dptxport[0].connected);
	complete(&ctx->service_request);
	return 0;
}

static const struct dcp_s2r_test_ops dcp_s2r_converter_ops = {
	.hdmi_sink_irq = dcp_s2r_test_converter_irq,
};

static void dcp_s2r_v27_hdmi_refused_service(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->level = 1;
	ctx->connector.connected = true;
	init_completion(&ctx->service_request);
	dcp->s2r_test_ops = &dcp_s2r_converter_ops;

	/* Start suspend with a plug thread still bringing up the fixed link. */
	dcp->dptxport[0].connected = false;
	ctx->pending_hpd = DCP_TEST_FINISH_CONNECT;
	KUNIT_ASSERT_EQ(test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_ASSERT_FALSE(test, READ_ONCE(dcp->dptxport[0].connected));

	/* HPD falls while the plug thread owns the oneshot IRQ and rises during qualification. */
	ctx->converter_pulse = true;
	ctx->pulse_rise_irq = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 2);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->service_request, HZ), 0UL);
	KUNIT_EXPECT_TRUE(test, ctx->service_live);
}

static void dcp_s2r_test_idle_pulse(struct kunit *test, struct dcp_s2r_hdmi_test *ctx)
{
	struct apple_dcp *dcp = &ctx->dcp;
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	/* The falling IRQ and its thread have finished before ordinary suspend. */
	dcp->dptxport[0].connected = false;
	KUNIT_ASSERT_EQ(test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
	synchronize_irq(dcp->hdmi_hpd_irq);
	KUNIT_ASSERT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 1);
	KUNIT_ASSERT_FALSE(test, dcp->hdmi_hpd_suppressed);
	KUNIT_ASSERT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_ASSERT_FALSE(test, completion_done(&ctx->hotplug));

	ctx->converter_pulse = true;
	ctx->pulse_rise_irq = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 2);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_hpd_suppressed);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_hpd_count_only);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	synchronize_irq(dcp->hdmi_hpd_irq);

	/* Both qualification samples read low around a counted rise and fall. */
	ctx->converter_pulse = false;
	ctx->pulse_pair_sample = 2;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 4);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_hpd_suppressed);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_hpd_count_only);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
}

static void dcp_s2r_v27_hdmi_idle_pulse(struct kunit *test)
{
	dcp_s2r_test_idle_pulse(test, dcp_s2r_hdmi_setup(test));
}

static void dcp_s2r_v27_hdmi_release_off(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_idle_pulse(test, ctx);

	/* A stale port vetoes sleep and survives the refusal's HPD replay. */
	KUNIT_ASSERT_FALSE(test, ctx->connector.connected);
	dcp->dptxport[0].connected = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));

	/* An idle port may sleep. Dark re-entry inherits one mask until full wake. */
	dcp->dptxport[0].connected = false;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_ASSERT_TRUE(test, irqd_irq_disabled(irq));
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, true), 0);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_TRUE(test, irqd_irq_disabled(irq));
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, irqd_irq_disabled(irq));
	ctx->level = 1;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);
	KUNIT_EXPECT_EQ(test, ctx->drains, 0U);
}

static void dcp_s2r_v27_hdmi_suppressed_edge(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	s64 edges;

	dcp_s2r_test_set_release(test, true);
	dcp->fixed_phy = kunit_kzalloc(test, sizeof(*dcp->fixed_phy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->fixed_phy);
	ctx->level = 1;
	ctx->connector.connected = true;
	init_completion(&ctx->service_request);
	dcp->s2r_test_ops = &dcp_s2r_converter_ops;

	/* Split the rising edge across the snapshot. Its second half latches it during drain. */
	ctx->pending_hpd = DCP_TEST_FINISH_EDGE;
	edges = atomic64_inc_return(&dcp->hdmi_hpd_edges);
	irq_wake_thread(dcp->hdmi_hpd_irq, dcp);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), edges);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->service_request, HZ), 0UL);
	KUNIT_EXPECT_TRUE(test, ctx->service_live);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_hpd_suppressed);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
}

static void dcp_s2r_v27_hdmi_suppressed_thread(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	/* The rising edge wakes a thread before suspend snapshots the count. */
	dcp->dptxport[0].connected = false;
	ctx->level = 1;
	ctx->pending_hpd = DCP_TEST_RUN_HPD_THREAD;
	KUNIT_ASSERT_EQ(test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_ASSERT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 1);

	/* HPD stays low through both cable checks and recovers on rollback. */
	ctx->low_during_suspend = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 1);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_hpd_suppressed);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
}

static void dcp_s2r_v27_hdmi_replug_before_mask(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	dcp_s2r_test_set_release(test, true);

	/* The cable veto sees a rise even if its IRQ has not run. */
	ctx->replug_during_release = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);

	/* The rise was recorded, but the converter is low again at the veto. */
	dcp_hdmi_disable(dcp);
	ctx->level = 0;
	dcp->dptxport[0].connected = true;
	ctx->replug_during_release = false;
	ctx->pulse_during_release = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 2);
	KUNIT_EXPECT_EQ(test, ctx->releases, 2U);
	KUNIT_EXPECT_EQ(test, ctx->drains, 2U);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
}

static void dcp_s2r_v27_hdmi_final_read_error(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	dcp_s2r_test_set_release(test, true);
	ctx->fail_first_masked_sample = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_FALSE(test, ctx->fail_first_masked_sample);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 0);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
}

static void dcp_s2r_v27_hdmi_replug_during_quiesce(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	dcp_s2r_test_set_release(test, true);

	/* After stale HDMI release, the converter pulses low before the veto. */
	ctx->pulse_during_quiesce = true;
	ctx->prepare_error = -ECANCELED;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_EQ(test, ctx->drains, 1U);
	KUNIT_EXPECT_EQ(test, ctx->level, 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 2);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));

	/* A Type-C release alone must observe the same pair of edges. */
	dcp->active_typec_route = &dcp->typec_routes[0];
	kunit_activate_static_stub(test, dcp_fabric_sleep_release, dcp_s2r_test_typec_release);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_EQ(test, ctx->drains, 2U);
	KUNIT_EXPECT_EQ(test, ctx->level, 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 4);
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->hotplug));
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));

	WRITE_ONCE(ctx->level, 1);
	KUNIT_ASSERT_EQ(test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
}

static void dcp_s2r_test_hdmi_fabric(struct kunit *test, struct apple_dcp *dcp)
{
	dcp->fixed_phy = kunit_kzalloc(test, sizeof(*dcp->fixed_phy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->fixed_phy);
	dcp->nr_typec_routes = 1;
}

/* Recheck reads presence, samples it for the update, then reads HPD before and after debounce. */
static const struct dcp_s2r_recheck_case dcp_s2r_recheck_cases[] = {
	{ "presence read fails", 1, false },
	{ "post-debounce read fails", 4, false },
	{ "persistent error after debounce", 4, true },
};

KUNIT_ARRAY_PARAM_DESC(dcp_s2r_recheck, dcp_s2r_recheck_cases, name);

static void dcp_s2r_v27_hdmi_recheck_read_error(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	const struct dcp_s2r_recheck_case *param = test->param_value;
	struct apple_dcp *dcp = &ctx->dcp;
	unsigned int i;

	if (dcp_typec_ordered_dual_stream())
		kunit_skip(test, "ordered dual-stream routes do not settle HPD");
	dcp_s2r_test_hdmi_fabric(test, dcp);
	dcp_s2r_test_enable_recheck(test, dcp);
	ctx->recheck = param;
	/* The IRQ sees low and clears an earlier retry. HPD rises before oneshot unmask. */
	dcp->hdmi_hpd_retries = 1;
	KUNIT_ASSERT_EQ(test, generic_handle_irq_safe(dcp->hdmi_hpd_irq), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_EXPECT_EQ(test, ctx->retries_in_irq, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->connected_in_irq);

	/* Drain the ordinary recheck, up to five retries and the final settle recheck. */
	for (i = 0; i < 7; i++)
		flush_delayed_work(&dcp->hdmi_recheck_wq);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->hdmi_recheck_wq));
	KUNIT_EXPECT_EQ(test, dcp->hdmi_hpd_retries, 0U);
	/* Five failing presence reads, or one complete update plus one stable sample. */
	KUNIT_EXPECT_EQ(test, ctx->first_retry_budget, 5U);
	KUNIT_EXPECT_EQ(test, ctx->retry_reads, param->first_error + 5);
	KUNIT_EXPECT_EQ(test, ctx->connects, (unsigned int)!param->persistent);
	KUNIT_EXPECT_EQ(test, dcp->dptxport[0].connected, !param->persistent);
}

static void dcp_s2r_test_retry_unplug(struct kunit *test, struct dcp_s2r_hdmi_test *ctx)
{
	struct apple_dcp *dcp = &ctx->dcp;
	u64 generation = ctx->generation_at_release;

	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_s2r_reported);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_unplug_notify_owed);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation, generation);

	ctx->release_error = 0;
	dcp_v27_hdmi_sample(dcp, NULL);
	dcp_v27_hdmi_sample(dcp, NULL);
	KUNIT_EXPECT_EQ(test, ctx->releases, 2U);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_unplug_notify_owed);
	if (!dcp_typec_ordered_dual_stream())
		KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation, generation + 1);
}

static struct dcp_s2r_hdmi_test *dcp_s2r_hdmi_standby_setup(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	KUNIT_ASSERT_EQ(test, devm_delayed_work_autocancel(dcp->dev, &dcp->hdmi_off_unplug_wq,
							   dcp_hdmi_off_unplug_work), 0);
	dcp->hdmi_off_ready = true;
	dcp->hdmi_crtc_off = true;
	dcp->v27_sleep_transport = true;
	ctx->connector.connected = true;
	return ctx;
}

static void dcp_s2r_v27_hdmi_stale_release(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, true);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27_hdmi);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27_torn);
	if (!dcp_typec_ordered_dual_stream())
		KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation,
				ctx->generation_at_release + 1);
	KUNIT_EXPECT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
}

static int dcp_s2r_test_set_hpd(struct apple_epic_service *service, bool high)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_s2r_hdmi_test *ctx = test->priv;

	KUNIT_EXPECT_PTR_EQ(test, service, &ctx->service);
	KUNIT_EXPECT_FALSE(test, high);
	return 0;
}

/* The Type-C lookup runs after the early edge check, just before fixed HDMI release. */
static int dcp_s2r_test_pulse_before_release(struct apple_dcp *dcp, s64 ms[2])
{
	struct dcp_s2r_hdmi_test *ctx = container_of(dcp, struct dcp_s2r_hdmi_test, dcp);

	WRITE_ONCE(ctx->level, 0);
	generic_handle_irq_safe(dcp->hdmi_hpd_irq);
	WRITE_ONCE(ctx->level, 1);
	generic_handle_irq_safe(dcp->hdmi_hpd_irq);
	return 0;
}

static void dcp_s2r_v27_hdmi_pulse_before_release(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, true);
	dcp->fixed_phy = kunit_kzalloc(test, sizeof(*dcp->fixed_phy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->fixed_phy);
	ctx->level = 1;
	ctx->release_hpd = 1;
	ctx->connector.connected = true;
	init_completion(&ctx->service_request);
	dcp->s2r_test_ops = &dcp_s2r_converter_ops;
	kunit_activate_static_stub(test, dcp_fabric_sleep_release,
				   dcp_s2r_test_pulse_before_release);
	kunit_activate_static_stub(test, dptxport_set_hpd, dcp_s2r_test_set_hpd);

	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 2);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_TRUE(test, ctx->connector.connected);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27_hdmi);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->service_request, HZ), 0UL);
	KUNIT_EXPECT_TRUE(test, ctx->service_live);
}

static const struct dcp_s2r_replay_case dcp_s2r_wake_hpd_cases[] = {
	{ "immediate high", 1, 1, true },
	{ "failed IRQ recovers low", -EIO, -EIO, false },
	{ "low before retry", -EIO, 0, false },
};

KUNIT_ARRAY_PARAM_DESC(dcp_s2r_wake_hpd, dcp_s2r_wake_hpd_cases, name);

static void dcp_s2r_v27_hdmi_live_release(struct kunit *test)
{
	const struct dcp_s2r_replay_case *param = test->param_value;
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_standby_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	bool read_error = param->masked < 0;

	dcp_s2r_test_set_release(test, true);
	dcp_s2r_test_enable_recheck(test, dcp);
	dcp->fixed_phy = kunit_kzalloc(test, sizeof(*dcp->fixed_phy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->fixed_phy);
	dcp->dptxport[0].connected = true;
	ctx->release_hpd = 1;
	ctx->level = 1;
	kunit_activate_static_stub(test, dptxport_set_hpd, dcp_s2r_test_set_hpd);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_off_hotplug(dcp, false));
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, ctx->reported_at_release);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_ASSERT_TRUE(test, dcp->sleep_v27_hdmi);
	KUNIT_EXPECT_TRUE(test, dcp->sleep_v27_torn);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_s2r_reported);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_off_unplug_armed);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);

	if (read_error) {
		ctx->replay = param;
		ctx->recovered_hpd = !param->post_enable;
		ctx->level = 0;
	}
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
	if (read_error) {
		if (param->post_enable < 0) {
			KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
			KUNIT_EXPECT_EQ(test, ctx->retries_in_irq, 5U);
		} else {
			KUNIT_EXPECT_FALSE(test, completion_done(&ctx->hotplug));
		}
		KUNIT_EXPECT_EQ(test, ctx->masked_errors, 1U);
		KUNIT_EXPECT_EQ(test, dcp->hdmi_reconnect_action, DCP_HDMI_RECONNECT_UNPLUG);
		flush_delayed_work(&dcp->hdmi_recheck_wq);
		KUNIT_EXPECT_EQ(test, ctx->retry_reads, 1U);
	}
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_unplug_notify_owed);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27_hdmi);
	KUNIT_EXPECT_EQ(test, ctx->connects, (unsigned int)!read_error);
	KUNIT_EXPECT_EQ(test, dcp->dptxport[0].connected, !read_error);
}

static void dcp_s2r_v27_hdmi_standby(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_standby_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct delayed_work *dw = &dcp->hdmi_off_unplug_wq;
	unsigned long start;

	dcp_s2r_hdmi_irq_disable(dcp);
	start = jiffies;
	dcp_v27_hdmi_sample(dcp, NULL);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(dw));
	KUNIT_EXPECT_TRUE(test, time_after_eq(dw->timer.expires,
					      start + msecs_to_jiffies(DCP_HDMI_OFF_UNPLUG_MS)));
	KUNIT_EXPECT_TRUE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	fsleep(USEC_PER_MSEC);
	WRITE_ONCE(ctx->level, 1);
	dcp_s2r_hdmi_irq_enable(dcp);
	dcp_v27_hdmi_sample(dcp, NULL);
	KUNIT_ASSERT_FALSE(test, delayed_work_pending(dw));

	/* A second standby pulse at 2500 ms needs its own three seconds. */
	msleep(2499);
	WRITE_ONCE(ctx->level, 0);
	start = jiffies;
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_off_hotplug(dcp, false));
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(dw));
	KUNIT_EXPECT_TRUE(test, time_after_eq(dw->timer.expires,
					      start + msecs_to_jiffies(DCP_HDMI_OFF_UNPLUG_MS)));
	msleep(500);
	/* An old worker that lost the lock to the re-arm must leave the new hold alone. */
	dcp_hdmi_off_unplug_work(&dw->work);
	KUNIT_EXPECT_TRUE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(dw));
	msleep(500);
	WRITE_ONCE(ctx->level, 1);
	flush_delayed_work(dw);
	KUNIT_EXPECT_TRUE(test, ctx->connector.connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);

	/* An unplug during refusal starts the standby hold under either release policy. */
	WRITE_ONCE(ctx->level, 1);
	ctx->unplug_while_masked = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_TRUE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_s2r_reported);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_unplug_notify_owed);
	KUNIT_ASSERT_TRUE(test, flush_delayed_work(dw));
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
}

static void dcp_s2r_v27_hdmi_standby_no_irq(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_standby_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	int irq = dcp->hdmi_hpd_irq;

	dcp->hdmi_hpd_irq = 0;
	KUNIT_EXPECT_TRUE(test, dcp_hdmi_off_hotplug(dcp, false));
	KUNIT_EXPECT_TRUE(test, flush_delayed_work(&dcp->hdmi_off_unplug_wq));
	dcp->hdmi_hpd_irq = irq;
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_off_unplug_armed);
}

static void dcp_s2r_v27_hdmi_standby_retry(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_standby_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	ctx->release_error = -EIO;
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_off_hotplug(dcp, false));
	KUNIT_ASSERT_TRUE(test, cancel_delayed_work_sync(&dcp->hdmi_off_unplug_wq));
	dcp_hdmi_off_unplug_work(&dcp->hdmi_off_unplug_wq.work);
	dcp_s2r_test_retry_unplug(test, ctx);
}

static void dcp_s2r_v27_hdmi_standby_late_rise(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_standby_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct delayed_work *dw = &dcp->hdmi_off_unplug_wq;
	unsigned long start;

	/* Run the real pulse classifier without a firmware endpoint to notify. */
	dcp->dptxport[0].service = NULL;
	atomic64_set(&dcp->hdmi_hpd_edges, 7);
	dcp_s2r_hdmi_irq_disable(dcp);
	dcp_hdmi_drain_pulse(dcp);
	dcp_v27_hdmi_sample(dcp, NULL);
	dcp_s2r_hdmi_irq_enable(dcp);
	dcp_v27_hdmi_sample(dcp, NULL);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(dw));
	KUNIT_EXPECT_EQ(test, dcp->hdmi_off_unplug_edges, 7);

	/* The 1000 ms rise gets no plug callback. The 2500 ms fall gets an unplug. */
	WRITE_ONCE(ctx->level, 1);
	KUNIT_ASSERT_EQ(test, dcp_dp2hdmi_hpd_edge(dcp->hdmi_hpd_irq, dcp), IRQ_HANDLED);
	WRITE_ONCE(ctx->level, 0);
	KUNIT_ASSERT_EQ(test, dcp_dp2hdmi_hpd_edge(dcp->hdmi_hpd_irq, dcp), IRQ_HANDLED);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_off_hotplug(dcp, false));
	start = jiffies;
	/* Execute the original deadline, then recover before the new deadline. */
	KUNIT_ASSERT_TRUE(test, flush_delayed_work(dw));
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(dw));
	KUNIT_EXPECT_TRUE(test, time_after_eq(dw->timer.expires,
					      start + msecs_to_jiffies(DCP_HDMI_OFF_UNPLUG_MS)));
	KUNIT_EXPECT_EQ(test, dcp->hdmi_off_unplug_edges, 9);
	WRITE_ONCE(ctx->level, 1);
	dcp_dp2hdmi_hpd_edge(dcp->hdmi_hpd_irq, dcp);
	KUNIT_ASSERT_TRUE(test, flush_delayed_work(dw));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(dw));
	KUNIT_EXPECT_TRUE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->unplug_report));
}

static void dcp_s2r_v27_hdmi_falling_hpd(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	/* Exercise the refusal path with the attached display left running. */
	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	ctx->connector.connected = true;
	ctx->level = 1;
	ctx->unplug_while_masked = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->level, 0);
	if (!dcp_typec_ordered_dual_stream())
		KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.state, DCP_FABRIC_SETTLING);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));

	/* The GPIO returned high just as the cable left, before unmask. */
	ctx->connector.connected = true;
	dcp->dptxport[0].connected = true;
	ctx->level = 1;
	ctx->unplug_while_masked = true;
	ctx->unplug_after_sample = true;
	ctx->replug_during_release = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 2U);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
}

static void dcp_s2r_v27_hdmi_firmware_unplug(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	ctx->connector.connected = true;
	ctx->level = 1;
	ctx->unplug_while_masked = true;
	ctx->firmware_unplug = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_FALSE(test, ctx->unplug_while_masked);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_s2r_reported);
	if (!dcp_typec_ordered_dual_stream())
		KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation,
				ctx->generation_at_release + 1);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);

	/* A port already stale at the snapshot still vetoes sleep. */
	dcp->dptxport[0].connected = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
}

static void dcp_s2r_v27_hdmi_unplug_during_drain(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	ctx->connector.connected = true;
	ctx->level = 1;
	ctx->pending_hpd = DCP_TEST_FINISH_UNPLUG;
	irq_wake_thread(dcp->hdmi_hpd_irq, dcp);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->pending_hpd, DCP_TEST_NO_PENDING_HPD);
	KUNIT_EXPECT_TRUE(test, ctx->reported_at_release);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	if (!dcp_typec_ordered_dual_stream())
		KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation,
				ctx->generation_at_release + 1);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
}

static void dcp_s2r_v27_hdmi_firmware_unplug_retry(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	ctx->connector.connected = true;
	ctx->level = 1;
	ctx->unplug_while_masked = true;
	ctx->firmware_unplug = true;
	ctx->release_error = -EIO;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_TRUE(test, ctx->reported_at_release);
	dcp_s2r_test_retry_unplug(test, ctx);
}

static void dcp_s2r_test_finish_unplug(struct kunit *test, struct dcp_s2r_hdmi_test *ctx)
{
	struct apple_dcp *dcp = &ctx->dcp;

	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_unplug_notify_owed);
	KUNIT_EXPECT_EQ(test, ctx->releases, 1U);
	if (!dcp_typec_ordered_dual_stream())
		KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation,
				ctx->generation_at_release + 1);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
}

/* A settling fabric takes one unmasked presence sample before v27 samples for release. */
static void dcp_s2r_fail_unplug_read(struct dcp_s2r_hdmi_test *ctx, unsigned int read)
{
	ctx->fail_unmasked_sample = read + !dcp_typec_ordered_dual_stream();
}

static void dcp_s2r_v27_hdmi_unplug_gpio_error(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	ctx->connector.connected = true;
	ctx->level = 1;
	ctx->unplug_while_masked = true;
	ctx->firmware_unplug = true;
	ctx->unplug_after_sample = true;
	dcp_s2r_fail_unplug_read(ctx, 1);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->fail_unmasked_sample, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_s2r_reported);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_unplug_notify_owed);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);
	/* Only the fabric's ordinary resume sample advanced the generation. */
	if (!dcp_typec_ordered_dual_stream())
		KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation, 1);

	dcp_s2r_test_finish_unplug(test, ctx);
}

/* The replay sample, the two debounce reads, and the final check under the fabric lock. */
static const unsigned int dcp_s2r_unplug_reads[] = { 1, 2, 3, 4 };
KUNIT_ARRAY_PARAM(dcp_s2r_unplug_read, dcp_s2r_unplug_reads, NULL);

static void dcp_s2r_v27_hdmi_late_firmware_unplug(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	ctx->connector.connected = true;
	ctx->level = 1;
	ctx->unplug_while_masked = true;
	ctx->unplug_after_sample = true;
	dcp_s2r_fail_unplug_read(ctx, *(const unsigned int *)test->param_value);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->level, 0);
	KUNIT_EXPECT_EQ(test, ctx->fail_unmasked_sample, 0U);
	KUNIT_ASSERT_TRUE(test, ctx->connector.connected);
	KUNIT_ASSERT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_s2r_reported);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);

	disconnected_hpd_event(&ctx->connector);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_unplug_notify_owed);
	dcp_s2r_test_finish_unplug(test, ctx);
}

static void dcp_s2r_v27_hdmi_retry_release(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	enum dcp_hdmi_release_scope scope = DCP_HDMI_RELEASE_CONNECTED;
	s64 edges;

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	ctx->connector.connected = true;
	ctx->release_error = -EIO;
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_qualify_low(dcp, scope, &edges));
	KUNIT_ASSERT_EQ(test, dcp_hdmi_release_low(dcp, scope, edges), -EIO);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_unplug_notify_owed);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation, 0);

	ctx->release_error = 0;
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_qualify_low(dcp, scope, &edges));
	KUNIT_ASSERT_EQ(test, dcp_hdmi_release_low(dcp, scope, edges), 1);
	KUNIT_EXPECT_EQ(test, ctx->releases, 2U);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_unplug_notify_owed);
	if (!dcp_typec_ordered_dual_stream())
		KUNIT_EXPECT_EQ(test, dcp->hdmi_presence.generation, 1);
	KUNIT_EXPECT_EQ(test, dcp_hdmi_release_low(dcp, scope, edges), 0);
}

static const bool dcp_s2r_held_while_masked[] = { false, true };
KUNIT_ARRAY_PARAM(dcp_s2r_held_unplug, dcp_s2r_held_while_masked, NULL);

static void dcp_s2r_v27_hdmi_held_unplug(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	bool masked_unplug = *(const bool *)test->param_value;

	dcp_s2r_test_set_release(test, false);
	dcp_s2r_test_hdmi_fabric(test, dcp);
	dcp->v27_sleep_transport = true;
	ctx->defer_unplug = true;
	init_completion(&ctx->deliver_unplug);
	ctx->unplug_while_masked = masked_unplug;
	ctx->unplug_after_sample = masked_unplug;
	if (masked_unplug)
		dcp_s2r_fail_unplug_read(ctx, 1);
	ctx->connector.connected = true;
	ctx->level = 1;
	dcp_hdmi_powered_on(dcp);
	dcp_hdmi_hpd_observed(dcp, false, false);
	dcp_hdmi_hpd_observed(dcp, true, true);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	KUNIT_EXPECT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->level, masked_unplug ? 0 : 1);
	KUNIT_EXPECT_EQ(test, ctx->fail_unmasked_sample, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->hdmi_s2r_reported);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_release_retry, masked_unplug);
	KUNIT_EXPECT_EQ(test, dcp->hdmi_unplug_notify_owed, masked_unplug);
	KUNIT_EXPECT_TRUE(test, ctx->connector.connected);
	KUNIT_EXPECT_EQ(test, ctx->releases, 0U);

	/* The next debounce sample must deliver the firmware's held report. */
	WRITE_ONCE(ctx->level, 0);
	complete_all(&ctx->deliver_unplug);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->unplug_report, 2 * HZ), 0UL);
	KUNIT_EXPECT_FALSE(test, ctx->connector.connected);
	KUNIT_ASSERT_NOT_NULL(test, ctx->unplug_worker);
	flush_work(ctx->unplug_worker);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].connected);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_release_retry);
	KUNIT_EXPECT_TRUE(test, dcp->hdmi_unplug_notify_owed);
	dcp_s2r_test_finish_unplug(test, ctx);
}

static void dcp_s2r_test_dark_resume(struct kunit *test, struct dcp_s2r_hdmi_test *ctx)
{
	struct apple_dcp *dcp = &ctx->dcp;

	ctx->level = 0;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	ctx->level = 1;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, true), 0);
	synchronize_irq(dcp->hdmi_hpd_irq);
	KUNIT_EXPECT_TRUE(test, irqd_irq_disabled(irq_get_irq_data(dcp->hdmi_hpd_irq)));
	KUNIT_EXPECT_TRUE(test, dcp->sleep_v27->ext_dark_owed);
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->hotplug));
}

static void dcp_s2r_v27_hdmi_dark_idle_pulse(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	dcp->dptxport[0].connected = false;
	dcp_s2r_test_dark_resume(test, ctx);
	KUNIT_ASSERT_FALSE(test, dcp->dptxport[0].connected);
	ctx->converter_pulse = true;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_NE(test, ctx->pulse_start_ns, 0ULL);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);

	/* Both samples are low, but the live IRQ saw an intervening rise and fall. */
	ctx->converter_pulse = false;
	dcp_s2r_test_dark_resume(test, ctx);
	ctx->level = 0;
	ctx->pulse_pair_sample = 2;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic64_read(&dcp->hdmi_hpd_edges), 2);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
}

static void dcp_s2r_v27_hdmi_dark_wake(struct kunit *test)
{
	struct dcp_s2r_hdmi_test *ctx = dcp_s2r_hdmi_setup(test);
	struct apple_dcp *dcp = &ctx->dcp;
	struct irq_data *irq = irq_get_irq_data(dcp->hdmi_hpd_irq);

	dcp_s2r_test_set_release(test, true);

	/* This external DCP has the v27 transport without a display-method sleep node. */
	dcp->v27_sleep_transport = true;
	KUNIT_ASSERT_EQ(test, dcp_s2r_pm_register(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->s2r_pm_nb.notifier_call);

	/* Another device vetoes re-entry before this one suspends. */
	dcp_s2r_test_dark_resume(test, ctx);
	dcp->s2r_pm_nb.notifier_call(&dcp->s2r_pm_nb, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27->ext_dark_owed);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);

	/* This device vetoes re-entry because the cable is still there. */
	dcp_s2r_test_dark_resume(test, ctx);
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), -EBUSY);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27->ext_dark_owed);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);

	/* Re-entry succeeds. One full resume balances the original mask. */
	dcp_s2r_test_dark_resume(test, ctx);
	ctx->level = 0;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_suspend(dcp), 0);
	ctx->level = 1;
	KUNIT_ASSERT_EQ(test, dcp_v27_sleep_resume(dcp, false), 0);
	KUNIT_EXPECT_FALSE(test, irqd_irq_disabled(irq));
	KUNIT_EXPECT_FALSE(test, dcp->sleep_v27->ext_dark_owed);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->hotplug, HZ), 0UL);
}
#endif

/* T8103 13.5 layout and external-processor selection. */
static void dcp_s2r_t8103_13_5_layout(struct kunit *test)
{
	struct device_node node = { .name = "dcp", .full_name = "dcp" };
	struct device dev = { .init_name = "dcp-t8103-13-5-test", .of_node = &node };
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	const struct dcp_s2r_layout *l;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = &dev;

	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	l = dcp_s2r_13_5_layout(dcp);
	KUNIT_ASSERT_PTR_EQ(test, l, &dcp_s2r_t8103);
	KUNIT_EXPECT_EQ(test, l->disp_cpu, 0x10018U);
	KUNIT_EXPECT_EQ(test, l->disp_fe, 0x360U);
	KUNIT_EXPECT_EQ(test, l->disp_sys, 0U);
	KUNIT_EXPECT_FALSE(test, dcp_s2r_13_5_is_ext(dcp));

	/* Missing apple,display-power clears hw.s2r and disables 13.5 S2R. */
	dcp->hw.s2r = false;
	KUNIT_EXPECT_NULL(test, dcp_s2r_13_5_layout(dcp));

	/* Firmware 27 does not take the 13.5 path. */
	dcp->hw = apple_dcp_hw_t8103;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	KUNIT_EXPECT_NULL(test, dcp_s2r_13_5_layout(dcp));

	/* T8103 DCPEXT sets s2r_ext (not external_processor). */
	dcp->hw = apple_dcp_hw_t8103_dcpext;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	l = dcp_s2r_13_5_layout(dcp);
	KUNIT_ASSERT_PTR_EQ(test, l, &dcp_s2r_t8103_ext);
	KUNIT_EXPECT_EQ(test, l->disp_cpu, 0x378U);
	KUNIT_EXPECT_EQ(test, l->disp_fe, 0x368U);
	KUNIT_EXPECT_EQ(test, l->disp_sys, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_s2r_13_5_is_ext(dcp));

	dcp->hw.s2r_ext = false;
	KUNIT_EXPECT_NULL(test, dcp_s2r_13_5_layout(dcp));
}

/*
 * T8103 13.5 resume must power-cycle domains on a refused sleep (!real), skip
 * domains_off on a real sleep, restore both T8020 DARTs before starting RTKit,
 * and run the M1 retaining-context RTKit wake handshake.
 */
static void dcp_s2r_t8103_13_5_resume_order(struct kunit *test)
{
	static const struct apple_dcp_hw_data *const hws[] = {
		&apple_dcp_hw_t8103,
		&apple_dcp_hw_t8103_dcpext,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		static const bool seq[] = { false, true, false, true };
		struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, hws[i]);
		struct apple_dcp *dcp = ctx->dcp;
		const struct dcp_s2r_layout *l = hws[i]->s2r_layout;
		unsigned int s;

		dcp->fw_compat = DCP_FIRMWARE_V_13_5;
		dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
		kunit_activate_static_stub(test, dcp_s2r_domains_off,
					   dcp_s2r_test_domains_off);
		kunit_activate_static_stub(test, dcp_s2r_13_5_t8103_rtkit_wake,
					   dcp_s2r_test_t8103_13_5_rtkit_wake);
		kunit_activate_static_stub(test, dcp_s2r_put_darts,
					   dcp_s2r_test_put_darts);

		/*
		 * Walk boot -> refused -> real -> refused -> real and confirm
		 * s2r_domains_up is always cleared before domains_on() and set
		 * afterwards, with domains_off() called only on refused sleeps.
		 */
		for (s = 0; s < ARRAY_SIZE(seq); s++) {
			bool real = seq[s];
			unsigned int idx = 0;

			ctx->nops = 0;
			ctx->put_darts_calls = 0;
			ctx->domains_on_saw_up = true;
			dcp->s2r_dcp_dart = &ctx->dcp_dart;
			dcp->s2r_disp_dart = &ctx->disp_dart;

			KUNIT_ASSERT_TRUE(test, dcp_s2r_13_5_t8103_resume(dcp, real));
			KUNIT_EXPECT_FALSE(test, ctx->domains_on_saw_up);
			KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
			KUNIT_EXPECT_EQ(test, ctx->nops, real ? 4U : 5U);
			if (!real)
				KUNIT_EXPECT_EQ(test, ctx->ops[idx++], DCP_S2R_TEST_DOMAINS_OFF);
			KUNIT_EXPECT_EQ(test, ctx->ops[idx++], DCP_S2R_TEST_DOMAINS_ON);
			KUNIT_EXPECT_EQ(test, ctx->ops[idx++], DCP_S2R_TEST_DCP_STREAMS_ON);
			KUNIT_EXPECT_EQ(test, ctx->ops[idx++], DCP_S2R_TEST_DISP_STREAMS_ON);
			KUNIT_EXPECT_EQ(test, ctx->ops[idx++], DCP_S2R_TEST_T8103_13_5_RTKIT_WAKE);
			KUNIT_EXPECT_EQ(test, ctx->dcp_streams, l->dcp_streams);
			KUNIT_EXPECT_EQ(test, ctx->disp_streams, l->disp_streams);
			KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
			KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
			KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->sleep_cold_stopped));
		}
	}
}

/* Failed T8020 DART restore must abort before waking RTKit and mark the DCP stopped. */
static void dcp_s2r_t8103_13_5_resume_dart_fail(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8103);
	struct apple_dcp *dcp = ctx->dcp;

	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	ctx->streams_ret = -EIO;
	kunit_activate_static_stub(test, dcp_s2r_domains_off, dcp_s2r_test_domains_off);
	kunit_activate_static_stub(test, dcp_s2r_13_5_t8103_rtkit_wake,
				   dcp_s2r_test_t8103_13_5_rtkit_wake);
	kunit_activate_static_stub(test, dcp_s2r_put_darts, dcp_s2r_test_put_darts);

	KUNIT_EXPECT_FALSE(test, dcp_s2r_13_5_t8103_resume(dcp, true));
	KUNIT_EXPECT_EQ(test, ctx->nops, 2U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_S2R_TEST_DCP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->sleep_cold_stopped));
}

/*
 * Missing DCP DART on T8103 13.5 suspend must refuse the sleep before
 * touching links, pipe_off/A500, or RTKit, and release any partial DART ref.
 */
static void dcp_s2r_t8103_13_5_suspend_missing_dcp_dart(struct kunit *test)
{
	static const struct apple_dcp_hw_data *const hws[] = {
		&apple_dcp_hw_t8103,
		&apple_dcp_hw_t8103_dcpext,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, hws[i]);
		struct apple_dcp *dcp = ctx->dcp;

		dcp->fw_compat = DCP_FIRMWARE_V_13_5;
		dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
		dcp->pipe_off = false;
		ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
			APPLE_DCP_COPROC_CPU_CONTROL_RUN;
		ctx->find_darts_missing_dcp = true;

		kunit_activate_static_stub(test, dcp_s2r_13_5_wanted,
					   dcp_s2r_test_13_5_wanted);
		kunit_activate_static_stub(test, dcp_s2r_find_darts,
					   dcp_s2r_test_find_darts);
		kunit_activate_static_stub(test, dcp_s2r_put_darts,
					   dcp_s2r_test_put_darts);
		kunit_activate_static_stub(test, dcp_s2r_13_5_a500,
					   dcp_s2r_test_13_5_a500);

		KUNIT_EXPECT_EQ(test, dcp_s2r_13_5_suspend(dcp), -ENODEV);
		KUNIT_EXPECT_FALSE(test, dcp->s2r_13_5_stopped);
		KUNIT_EXPECT_EQ(test, ctx->a500_calls, 0U);
		KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
		KUNIT_EXPECT_NULL(test, dcp->s2r_dcp_dart);
		KUNIT_EXPECT_NULL(test, dcp->s2r_disp_dart);
		KUNIT_EXPECT_EQ(test,
				ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)],
				(u32)APPLE_DCP_COPROC_CPU_CONTROL_RUN);
	}
}

/*
 * Missing DCP DART on T8103 13.5 resume must fail closed without starting
 * RTKit, release any partial DART ref, and mark the DCP crashed/stopped.
 */
static void dcp_s2r_t8103_13_5_resume_missing_dcp_dart(struct kunit *test)
{
	static const struct apple_dcp_hw_data *const hws[] = {
		&apple_dcp_hw_t8103,
		&apple_dcp_hw_t8103_dcpext,
	};
	static const bool modes[] = { false, true };
	unsigned int i, m;

	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		for (m = 0; m < ARRAY_SIZE(modes); m++) {
			struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, hws[i]);
			struct apple_dcp *dcp = ctx->dcp;

			dcp->fw_compat = DCP_FIRMWARE_V_13_5;
			dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
			dcp->s2r_dcp_dart = NULL;
			dcp->s2r_disp_dart = &ctx->disp_dart;

			kunit_activate_static_stub(test, dcp_s2r_domains_off,
						   dcp_s2r_test_domains_off);
			kunit_activate_static_stub(test, dcp_s2r_13_5_t8103_rtkit_wake,
						   dcp_s2r_test_t8103_13_5_rtkit_wake);
			kunit_activate_static_stub(test, dcp_s2r_put_darts,
						   dcp_s2r_test_put_darts);

			KUNIT_EXPECT_FALSE(test, dcp_s2r_13_5_t8103_resume(dcp, modes[m]));
			KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
			KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
			KUNIT_EXPECT_NULL(test, dcp->s2r_dcp_dart);
			KUNIT_EXPECT_NULL(test, dcp->s2r_disp_dart);
			KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
			KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->sleep_cold_stopped));
		}
	}
}

static struct kunit_case dcp_s2r_cases[] = {
	KUNIT_CASE(dcp_s2r_south_pmgr_layout),
#if IS_ENABLED(CONFIG_APPLE_SOC_SLEEP) && IS_ENABLED(CONFIG_GPIOLIB)
	KUNIT_CASE(dcp_s2r_v27_fixed_hdmi),
	KUNIT_CASE(dcp_s2r_v27_hdmi_stale_release),
	KUNIT_CASE_PARAM(dcp_s2r_v27_hdmi_live_release, dcp_s2r_wake_hpd_gen_params),
	KUNIT_CASE(dcp_s2r_v27_hdmi_plug_gpio_error),
	KUNIT_CASE(dcp_s2r_v27_hdmi_masked_plug),
	KUNIT_CASE(dcp_s2r_desktop_unplug_during_connect),
	KUNIT_CASE_PARAM(dcp_s2r_v27_hdmi_replay_read_error, dcp_s2r_replay_gen_params),
	KUNIT_CASE_PARAM(dcp_s2r_v27_hdmi_recheck_read_error, dcp_s2r_recheck_gen_params),
	KUNIT_CASE_PARAM(dcp_s2r_hdmi_reconnect_read_error, dcp_s2r_reconnect_gen_params),
	KUNIT_CASE(dcp_s2r_v27_hdmi_pulse_before_release),
	KUNIT_CASE(dcp_s2r_hdmi_plug_during_poweroff),
	KUNIT_CASE(dcp_s2r_v27_hdmi_refused_poweroff),
	KUNIT_CASE(dcp_s2r_v27_hdmi_converter_pulse),
	KUNIT_CASE(dcp_s2r_v27_hdmi_refused_service),
	KUNIT_CASE(dcp_s2r_v27_hdmi_idle_pulse),
	KUNIT_CASE(dcp_s2r_v27_hdmi_release_off),
	KUNIT_CASE(dcp_s2r_v27_hdmi_suppressed_edge),
	KUNIT_CASE(dcp_s2r_v27_hdmi_suppressed_thread),
	KUNIT_CASE(dcp_s2r_v27_hdmi_replug_before_mask),
	KUNIT_CASE(dcp_s2r_v27_hdmi_final_read_error),
	KUNIT_CASE(dcp_s2r_v27_hdmi_replug_during_quiesce),
	KUNIT_CASE(dcp_s2r_v27_hdmi_standby),
	KUNIT_CASE(dcp_s2r_v27_hdmi_standby_no_irq),
	KUNIT_CASE(dcp_s2r_v27_hdmi_standby_retry),
	KUNIT_CASE(dcp_s2r_v27_hdmi_standby_late_rise),
	KUNIT_CASE(dcp_s2r_v27_hdmi_falling_hpd),
	KUNIT_CASE(dcp_s2r_v27_hdmi_firmware_unplug),
	KUNIT_CASE(dcp_s2r_v27_hdmi_unplug_during_drain),
	KUNIT_CASE(dcp_s2r_v27_hdmi_firmware_unplug_retry),
	KUNIT_CASE(dcp_s2r_v27_hdmi_unplug_gpio_error),
	KUNIT_CASE_PARAM(dcp_s2r_v27_hdmi_late_firmware_unplug, dcp_s2r_unplug_read_gen_params),
	KUNIT_CASE(dcp_s2r_v27_hdmi_retry_release),
	KUNIT_CASE_PARAM(dcp_s2r_v27_hdmi_held_unplug, dcp_s2r_held_unplug_gen_params),
	KUNIT_CASE(dcp_s2r_v27_hdmi_dark_idle_pulse),
	KUNIT_CASE(dcp_s2r_v27_hdmi_dark_wake),
#endif
	KUNIT_CASE(dcp_s2r_t8103_13_5_layout),
	KUNIT_CASE(dcp_s2r_t8103_13_5_resume_order),
	KUNIT_CASE(dcp_s2r_t8103_13_5_resume_dart_fail),
	KUNIT_CASE(dcp_s2r_t8103_13_5_suspend_missing_dcp_dart),
	KUNIT_CASE(dcp_s2r_t8103_13_5_resume_missing_dcp_dart),
	KUNIT_CASE(dcp_s2r_t8103_dcpext_wake_order),
	KUNIT_CASE(dcp_s2r_t8140_dcpext_wake_order),
	KUNIT_CASE(dcp_s2r_t8103_warm_restart_wake_order),
	KUNIT_CASE(dcp_s2r_t8142_dcpext_stop_rearms_hpd_ready),
	KUNIT_CASE(dcp_s2r_t8140_retained_ext_stop_unchanged),
	KUNIT_CASE(dcp_s2r_quiesce_refused_idle_no_retry),
	KUNIT_CASE(dcp_s2r_quiesce_crashed_idle_skips_undo),
	KUNIT_CASE(dcp_s2r_quiesce_idle_success),
	KUNIT_CASE(dcp_s2r_quiesce_late_power_off_continues),
	KUNIT_CASE(dcp_s2r_quiesce_late_power_off_no_d572),
	KUNIT_CASE(dcp_s2r_quiesce_power_off_crashed_no_wait),
	KUNIT_CASE(dcp_s2r_quiesce_late_power_off_call_pending),
	KUNIT_CASE(dcp_s2r_quiesce_power_off_on_time),
	{}
};

static struct kunit_suite dcp_s2r_suite = {
	.name = "apple-dcp-s2r",
	.test_cases = dcp_s2r_cases,
};

kunit_test_suite(dcp_s2r_suite);
