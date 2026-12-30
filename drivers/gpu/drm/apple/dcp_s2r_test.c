// SPDX-License-Identifier: GPL-2.0-only
/* Included by dcp.c to verify DART wake ordering on s2r_disp_dart_with_dcp pipelines. */
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <kunit/of.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>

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
	DCP_S2R_TEST_13_5_A500,
	DCP_S2R_TEST_13_5_IDLE,
	DCP_S2R_TEST_MAILBOX_OFF,
	DCP_S2R_TEST_DISP_STREAMS_OFF,
	DCP_S2R_TEST_DCP_STREAMS_OFF,
	DCP_S2R_TEST_RETAIN_SESSION,
	DCP_S2R_TEST_RELEASE_PIODMA,
};

struct dcp_s2r_test_ctx {
	struct apple_dcp *dcp;
	struct device dev;
	struct device dcp_dart;
	struct device disp_dart;
	struct device_node node;
	enum dcp_s2r_test_op ops[16];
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
	int rtkit_wake_ret;
	int domains_off_ret;
	int domains_on_ret;
	unsigned int mailbox_off_calls;
	unsigned int retain_session_calls;
	unsigned int release_piodma_calls;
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
	return ctx->domains_off_ret;
}

static int dcp_s2r_test_domains_on(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->domains_on_saw_up = dcp->s2r_domains_up;
	if (!ctx->domains_on_ret)
		dcp->s2r_domains_up = true;
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_DOMAINS_ON);
	return ctx->domains_on_ret;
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
	return ctx->rtkit_wake_ret;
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

	spin_lock_init(&ctx->dcp->mode_state.lock);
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
	atomic_set(&ctx->dcp->iomfb.opaque_x_state, IOMFB_OPAQUE_X_READY);
	KUNIT_ASSERT_EQ(test, dcp_s2r_ext_start(ctx->dcp, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->dcp->iomfb.opaque_x_state),
			IOMFB_OPAQUE_X_READY);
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
	WRITE_ONCE(ctx->dcp->panel_curve_checked, true);
	KUNIT_ASSERT_EQ(test, dcp_s2r_warm_restart(ctx->dcp), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->dcp->iomfb.opaque_x_state),
			IOMFB_OPAQUE_X_READY);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->dcp->panel_curve_checked));
	KUNIT_EXPECT_EQ(test, ctx->nops, 4U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_S2R_TEST_DCP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_S2R_TEST_DISP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_WARM_RTKIT_BOOT);
	KUNIT_EXPECT_EQ(test, ctx->dcp_streams, dcp_s2r_t8103.dcp_streams);
	KUNIT_EXPECT_EQ(test, ctx->disp_streams, dcp_s2r_t8103.disp_streams);
}

/*
 * T8142 DCPExt on firmware 27.2 sends the opaque-X property (0x4f); restarting
 * its firmware in dcp_s2r_ext_start() drops that state so it is sent again.
 * Pipes without opaque-X (T8103) leave opaque_x_state untouched.
 */
static void dcp_s2r_t8142_dcpext_wake_resets_opaque_x(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8142_dcpext);
	struct apple_dcp *dcp = ctx->dcp;

	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	dcp_set_xrgb_alpha(dcp, dcp->fw_compat);
	KUNIT_ASSERT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0x4fU);
	atomic_set(&dcp->iomfb.opaque_x_state, IOMFB_OPAQUE_X_READY);

	KUNIT_ASSERT_EQ(test, dcp_s2r_ext_start(dcp, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp->iomfb.opaque_x_state),
			IOMFB_OPAQUE_X_WAITING);

	atomic_set(&dcp->iomfb.opaque_x_state, IOMFB_OPAQUE_X_READY);
	KUNIT_ASSERT_EQ(test, dcp_s2r_ext_start(dcp, false), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp->iomfb.opaque_x_state),
			IOMFB_OPAQUE_X_WAITING);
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

static bool dcp_s2r_test_sleep_tested_false(const char *compat)
{
	struct kunit *test = kunit_get_current_test();

	KUNIT_EXPECT_STREQ(test, compat, "apple,t6020-sleep");
	return false;
}

static bool dcp_s2r_test_sleep_tested_true(const char *compat)
{
	struct kunit *test = kunit_get_current_test();

	KUNIT_EXPECT_STREQ(test, compat, "apple,t6020-sleep");
	return true;
}

/* Check the board gate after selecting the external processor's layout. */
static void dcp_s2r_t6020_gated_by_sleep_tested(struct kunit *test)
{
	struct property power = { .name = "apple,display-power" };
	struct device_node node = {
		.name = "dcpext",
		.full_name = "dcpext",
		.properties = &power,
	};
	struct device dev = { .init_name = "dcp-s2r-t6020-gate-test", .of_node = &node };
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = &dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_methods);
	dcp->index = 1;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;

	kunit_activate_static_stub(test, dcp_s2r_sleep_tested, dcp_s2r_test_sleep_tested_false);
	dcp->hw = apple_dcp_hw_t6020;
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->hw.s2r);
	dcp->hw = apple_dcp_hw_t6020_dcpext;
	dcp_s2r_t6020_ext_init(dcp);
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_FALSE(test, dcp_s2r_ext_capable(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_ext_idle_capable(dcp));

	/* The board gate does not apply to T8142. */
	dcp->hw = apple_dcp_hw_t8142;
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->hw.s2r);
	dcp->hw = apple_dcp_hw_t8142_dcpext;
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_TRUE(test, dcp_s2r_ext_capable(dcp));

	kunit_activate_static_stub(test, dcp_s2r_sleep_tested, dcp_s2r_test_sleep_tested_true);
	dcp->hw = apple_dcp_hw_t6020;
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->hw.s2r);
	dcp->hw = apple_dcp_hw_t6020_dcpext;
	dcp_s2r_t6020_ext_init(dcp);
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_TRUE(test, dcp_s2r_ext_capable(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_ext_idle_capable(dcp));

	/* Keep 13.5 restart available without enabling the firmware-27 stop. */
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->hw = apple_dcp_hw_t6020;
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->hw.s2r);
	KUNIT_EXPECT_PTR_EQ(test, dcp_s2r_13_5_layout(dcp), &dcp_s2r_t6020);

	dcp->fw_compat = DCP_FIRMWARE_H17P;
	dcp->hw = apple_dcp_hw_t8142;
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->hw.s2r);
	dcp->hw = apple_dcp_hw_t8142_dcpext;
	dcp_s2r_gate_static_layout(dcp);
	KUNIT_EXPECT_TRUE(test, dcp_s2r_ext_capable(dcp));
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
		{ "dcp-wrong-bank", 3, DCP_FIRMWARE_V_27_0 },
		{ "dcp2", 3, DCP_FIRMWARE_V_27_0, 0x1e8, 0x1e0, 0x1d0, .ext_idle = true },
		{ "dcp3", 4, DCP_FIRMWARE_V_27_0, 0x238, 0x230, 0x220, .ext_idle = true },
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

	kunit_activate_static_stub(test, dcp_s2r_sleep_tested, dcp_s2r_test_sleep_tested_true);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct dcp_s2r_layout *l;

		dev.of_node = of_get_child_by_name(root, cases[i].node);
		KUNIT_ASSERT_NOT_NULL(test, dev.of_node);
		of_node_put_kunit(test, dev.of_node);
		dcp->hw = apple_dcp_hw_t6020_dcpext;
		dcp->fw_compat = cases[i].fw;
		dcp->index = cases[i].index;
		dcp_s2r_t6020_ext_init(dcp);
		dcp_s2r_gate_static_layout(dcp);
		dcp_s2r_check_dt(dcp);
		l = dcp_s2r_13_5_layout(dcp);
		if (cases[i].fw == DCP_FIRMWARE_V_13_5 && cases[i].cpu) {
			KUNIT_ASSERT_NOT_NULL(test, l);
			KUNIT_EXPECT_EQ(test, l->disp_cpu, cases[i].cpu);
			KUNIT_EXPECT_EQ(test, l->disp_fe, cases[i].fe);
			KUNIT_EXPECT_EQ(test, l->disp_sys, cases[i].sys);
		} else {
			KUNIT_EXPECT_NULL(test, l);
		}
		if (cases[i].fw == DCP_FIRMWARE_V_27_0 && cases[i].cpu) {
			const struct dcp_s2r_layout *s2r = dcp_s2r_layout(dcp);

			KUNIT_ASSERT_NOT_NULL(test, s2r);
			KUNIT_EXPECT_EQ(test, s2r->disp_cpu, cases[i].cpu);
			KUNIT_EXPECT_EQ(test, s2r->disp_fe, cases[i].fe);
			KUNIT_EXPECT_EQ(test, s2r->disp_sys, cases[i].sys);
			KUNIT_EXPECT_EQ(test, s2r->dcp_streams, (u32)BIT(5));
			KUNIT_EXPECT_EQ(test, s2r->disp_streams, (u32)(BIT(0) | BIT(4)));
		}
		KUNIT_EXPECT_EQ(test, dcp_s2r_ext_capable(dcp), cases[i].ext_idle);
		KUNIT_EXPECT_EQ(test, dcp_ext_idle_capable(dcp), cases[i].ext_idle);
	}

	/* Untested T602x boards keep DISPEXT2/3 firmware-27 S2R gated off. */
	kunit_activate_static_stub(test, dcp_s2r_sleep_tested, dcp_s2r_test_sleep_tested_false);
	dev.of_node = of_get_child_by_name(root, "dcp2");
	KUNIT_ASSERT_NOT_NULL(test, dev.of_node);
	of_node_put_kunit(test, dev.of_node);
	dcp->hw = apple_dcp_hw_t6020_dcpext;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->index = 3;
	dcp_s2r_t6020_ext_init(dcp);
	dcp_s2r_gate_static_layout(dcp);
	dcp_s2r_check_dt(dcp);
	KUNIT_EXPECT_FALSE(test, dcp_s2r_ext_capable(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_ext_idle_capable(dcp));
}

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

/* T8112 13.5 layout and external-processor selection. */
static void dcp_s2r_t8112_13_5_layout(struct kunit *test)
{
	struct device_node node = { .name = "dcp", .full_name = "dcp" };
	struct device dev = { .init_name = "dcp-t8112-13-5-test", .of_node = &node };
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	const struct dcp_s2r_layout *l;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = &dev;

	dcp->hw = apple_dcp_hw_t8112;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	l = dcp_s2r_13_5_layout(dcp);
	KUNIT_ASSERT_PTR_EQ(test, l, &dcp_s2r_t8112);
	KUNIT_EXPECT_EQ(test, l->disp_cpu, 0x10000U);
	KUNIT_EXPECT_EQ(test, l->disp_fe, 0x378U);
	KUNIT_EXPECT_EQ(test, l->disp_sys, 0x370U);
	KUNIT_EXPECT_FALSE(test, dcp_s2r_13_5_is_ext(dcp));

	/* Primary DCP driving HDMI-A (e.g. J473) routes through the external 13.5 path. */
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	KUNIT_EXPECT_TRUE(test, dcp_s2r_13_5_is_ext(dcp));
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_Unknown;

	/* Missing apple,display-power clears hw.s2r and disables 13.5 S2R. */
	dcp->hw.s2r = false;
	KUNIT_EXPECT_NULL(test, dcp_s2r_13_5_layout(dcp));

	/* Firmware 27 does not take the 13.5 path. */
	dcp->hw = apple_dcp_hw_t8112;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	KUNIT_EXPECT_NULL(test, dcp_s2r_13_5_layout(dcp));

	/* T8112 DCPEXT sets s2r_ext (not external_processor). */
	dcp->hw = apple_dcp_hw_t8112_dcpext;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	l = dcp_s2r_13_5_layout(dcp);
	KUNIT_ASSERT_PTR_EQ(test, l, &dcp_s2r_t8112_ext);
	KUNIT_EXPECT_EQ(test, l->disp_cpu, 0x3c8U);
	KUNIT_EXPECT_EQ(test, l->disp_fe, 0x388U);
	KUNIT_EXPECT_EQ(test, l->disp_sys, 0x380U);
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

static void dcp_s2r_test_unused_work(struct work_struct *work)
{
}

/*
 * dcp_platform_remove() must unregister s2r_pm_nb (and hib_nb + cancel
 * hib_restore_work) before tearing down works or device state, and the
 * subsequent devres unwind must be an idempotent no-op.
 */
static void dcp_s2r_remove_unregisters_pm_notifiers(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8142);
	struct apple_dcp *dcp = ctx->dcp;
	struct platform_device pdev = {};

	pdev.dev = ctx->dev;
	platform_set_drvdata(&pdev, dcp);
	dcp->dev = &pdev.dev;

	/* An external DCP without a session only needs its two works disabled. */
	dcp->external = true;
	INIT_DELAYED_WORK(&dcp->typec_reconnect_wq, dcp_s2r_test_unused_work);
	INIT_WORK(&dcp->external_work, dcp_s2r_test_unused_work);

	INIT_WORK(&dcp->s2r_prewarm_work, dcp_s2r_prewarm_work);
	INIT_WORK(&dcp->ext_link_work, dcp_ext_link_work);
	INIT_DELAYED_WORK(&dcp->ext_plug_wq, dcp_ext_plug_work);
	INIT_DELAYED_WORK(&dcp->s2r_prewarm_off_wq, dcp_s2r_prewarm_off_work);
	INIT_DELAYED_WORK(&dcp->dpms_ext_wq, dcp_dpms_ext_work);

	dcp->s2r_pm_nb.notifier_call = dcp_s2r_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&dcp->s2r_pm_nb), 0);
	dcp->s2r_pm_nb_registered = true;

#ifdef CONFIG_HIBERNATION
	int starting_before = atomic_read(&dcp_hib_ext_starting);
	int idle_before = atomic_read(&dcp_hib_ext_idle);

	INIT_WORK(&dcp->hib_restore_work, dcp_hib_restore_work);
	dcp->hib_nb.notifier_call = dcp_hib_pm_notify;
	dcp->hib_nb.priority = -5;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&dcp->hib_nb), 0);
	dcp->hib_nb_registered = true;
	dcp->hib_ext_start_pending = true;
	atomic_inc(&dcp_hib_ext_starting);
	dcp->hib_ext_idle_pending = true;
	atomic_inc(&dcp_hib_ext_idle);
#endif

	dcp_platform_remove(&pdev);

	KUNIT_EXPECT_FALSE(test, dcp->s2r_pm_nb_registered);
	KUNIT_EXPECT_EQ(test, unregister_pm_notifier(&dcp->s2r_pm_nb), -ENOENT);
	/* Idempotent repeat (as devm unwind runs after .remove()). */
	dcp_s2r_pm_unregister(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_pm_nb_registered);

#ifdef CONFIG_HIBERNATION
	KUNIT_EXPECT_FALSE(test, dcp->hib_nb_registered);
	KUNIT_EXPECT_FALSE(test, dcp->hib_ext_start_pending);
	KUNIT_EXPECT_FALSE(test, dcp->hib_ext_idle_pending);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_hib_ext_starting), starting_before);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_hib_ext_idle), idle_before);
	KUNIT_EXPECT_EQ(test, unregister_pm_notifier(&dcp->hib_nb), -ENOENT);
	/* Idempotent repeat must not double-decrement barriers or unregister twice. */
	dcp_hib_release(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->hib_nb_registered);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_hib_ext_starting), starting_before);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_hib_ext_idle), idle_before);
#endif
}

/*
 * T6000's external DCPs lose their power in a deep sleep as the internal one does: both
 * are stopped for it (hw.sleep_13_5), and only the external one, which has no panel,
 * gives its DPTX link back first.
 */
static void dcp_s2r_t6000_dcpext_sleep_13_5(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;

	dcp->hw = apple_dcp_hw_t6000_dcpext;
	KUNIT_EXPECT_TRUE(test, dcp->hw.sleep_13_5);
	KUNIT_EXPECT_TRUE(test, dcp->hw.sleep_dp2hdmi_off);
	/* Not the 13.5 restart path, which has no T6000 layout. */
	KUNIT_EXPECT_NULL(test, dcp_s2r_13_5_layout(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_sleep_13_5_ext(dcp));
	/* A refused sleep power-cycles it and starts it with an IOP init, as the panel's. */
	KUNIT_EXPECT_TRUE(test, dcp_sleep_13_5_cold(dcp));

	dcp->hw = apple_dcp_hw_t6000;
	dcp->panel.width_mm = 302;
	KUNIT_EXPECT_TRUE(test, dcp->hw.sleep_13_5);
	KUNIT_EXPECT_FALSE(test, dcp_sleep_13_5_ext(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_sleep_13_5_cold(dcp));
}

/* T6000 firmware-27 layout selection and indexed external layouts. */
static void dcp_s2r_t6000_layout(struct kunit *test)
{
	struct device_node node = { .name = "dcp", .full_name = "dcp" };
	struct device dev = { .init_name = "dcp-t6000-s2r-test", .of_node = &node };
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	const struct dcp_s2r_layout *l;
	static const struct {
		u32 index;
		u32 cpu;
		u32 fe;
	} ext_cases[] = {
		{ 1, 0x280, 0x258 },
		{ 2, 0x2a8, 0x260 },
		{ 3, 0x1e8, 0x1d0 },
		{ 4, 0x228, 0x210 },
	};
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = &dev;

	/* Internal T6000 DCP: 27.2 uses dcp_s2r_t6000; 13.5 stays on sleep_13_5. */
	dcp->hw = apple_dcp_hw_t6000;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	l = dcp_s2r_layout(dcp);
	KUNIT_ASSERT_PTR_EQ(test, l, &dcp_s2r_t6000);
	KUNIT_EXPECT_EQ(test, l->disp_cpu, 0x350U);
	KUNIT_EXPECT_EQ(test, l->disp_fe, 0x328U);
	KUNIT_EXPECT_EQ(test, l->disp_sys, 0U);
	KUNIT_EXPECT_EQ(test, l->dcp_streams, (u32)BIT(0));
	KUNIT_EXPECT_EQ(test, l->disp_streams, (u32)(BIT(0) | BIT(4)));
	KUNIT_EXPECT_TRUE(test, dcp_s2r_capable(dcp));

	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	KUNIT_EXPECT_FALSE(test, dcp_s2r_capable(dcp));
	KUNIT_EXPECT_NULL(test, dcp_s2r_13_5_layout(dcp));

	/* External T6000 DCPs index dcp_s2r_t6000_ext[0..3], not T8142's table. */
	dcp->hw = apple_dcp_hw_t6000_dcpext;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	for (i = 0; i < ARRAY_SIZE(ext_cases); i++) {
		dcp->index = ext_cases[i].index;
		l = dcp_s2r_layout(dcp);
		KUNIT_ASSERT_PTR_EQ(test, l, &dcp_s2r_t6000_ext[i]);
		KUNIT_EXPECT_EQ(test, l->disp_cpu, ext_cases[i].cpu);
		KUNIT_EXPECT_EQ(test, l->disp_fe, ext_cases[i].fe);
		KUNIT_EXPECT_EQ(test, l->disp_sys, 0U);
		KUNIT_EXPECT_EQ(test, l->dcp_streams, (u32)BIT(0));
		KUNIT_EXPECT_EQ(test, l->disp_streams, (u32)(BIT(0) | BIT(4)));
	}

	/* T8142 external indexed layouts keep resolving dcp_s2r_t8142_ext[0..1]. */
	dcp->hw = apple_dcp_hw_t8142_dcpext;
	dcp->index = 1;
	KUNIT_EXPECT_PTR_EQ(test, dcp_s2r_layout(dcp), &dcp_s2r_t8142_ext[0]);
	dcp->index = 2;
	KUNIT_EXPECT_PTR_EQ(test, dcp_s2r_layout(dcp), &dcp_s2r_t8142_ext[1]);
}

/*
 * An internal DCP whose firmware took the pipe down at start-up (broken or
 * absent panel) must skip set_power_state(0)/D572 during quiesce and skip
 * set_power_state(1)/D572 after warm restart on resume.
 */
static void dcp_s2r_pipe_off_since_start(struct kunit *test)
{
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_quiesce_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	static const struct dcp_s2r_test_ops wake_ops = {
		.d572_timeout_ms = 20,
	};
	u32 status = 0;

	dcp->s2r_refused_off = false;
	dcp->hw = apple_dcp_hw_t6000;
	dcp->active = false;
	dcp_s2r_dart_power(dcp, 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->pipe_off));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->pipe_off_since_start));

	ctx->idle_ret = 0;
	KUNIT_EXPECT_EQ(test, dcp_s2r_quiesce(dcp, &status), 0);
	KUNIT_EXPECT_EQ(test, ctx->power_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->a500_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->idle_calls, 1U);

	dcp->s2r_test_ops = &wake_ops;
	KUNIT_EXPECT_EQ(test, dcp_s2r_display_on(dcp), 0);
	KUNIT_EXPECT_EQ(test, ctx->power_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->nops, 1U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_ON);
}

#ifdef CONFIG_HIBERNATION
struct dcp_hib_restore_test_work {
	struct apple_dcp dcp;
	atomic_t ran;
};

static void dcp_hib_restore_test_work_fn(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(work, struct apple_dcp,
					     hib_restore_work);
	struct dcp_hib_restore_test_work *tw =
		container_of(dcp, struct dcp_hib_restore_test_work, dcp);

	msleep(50);
	atomic_inc(&tw->ran);
}

/*
 * PM_RESTORE_PREPARE must mark dcp_hib_in_progress (paired with the existing
 * PM_POST_RESTORE clear) and flush any in-flight hib_restore_work before
 * hibernation_restore() quiesces devices.
 */
static void dcp_hib_restore_prepare_pm_notify(struct kunit *test)
{
	struct dcp_hib_restore_test_work *tw;
	struct apple_dcp *dcp;
	bool prev_hib = READ_ONCE(dcp_hib_in_progress);

	tw = kunit_kzalloc(test, sizeof(*tw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tw);
	dcp = &tw->dcp;
	INIT_WORK(&dcp->hib_restore_work, dcp_hib_restore_test_work_fn);
	dcp->hib_nb.notifier_call = dcp_hib_pm_notify;

	WRITE_ONCE(dcp_hib_in_progress, false);
	KUNIT_EXPECT_EQ(test,
			dcp_hib_global_notify(&dcp_hib_global_nb,
					      PM_RESTORE_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, dcp_hibernating());

	/* Queue restore work and confirm PM_RESTORE_PREPARE flushes it. */
	KUNIT_ASSERT_TRUE(test, queue_work(system_long_wq, &dcp->hib_restore_work));
	KUNIT_EXPECT_EQ(test,
			dcp_hib_pm_notify(&dcp->hib_nb, PM_RESTORE_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, atomic_read(&tw->ran), 1);
	flush_work(&dcp->hib_restore_work);

	/*
	 * Aborted restore: PM_POST_RESTORE clears dcp_hib_in_progress and
	 * replays the external link when hib_link_released was set at prepare.
	 */
	KUNIT_EXPECT_EQ(test,
			dcp_hib_global_notify(&dcp_hib_global_nb,
					      PM_POST_RESTORE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, dcp_hibernating());

	WRITE_ONCE(dcp->hib_phase, DCP_HIB_NONE);
	dcp->hib_link_released = true;
	KUNIT_EXPECT_EQ(test,
			dcp_hib_pm_notify(&dcp->hib_nb, PM_POST_RESTORE, NULL),
			NOTIFY_DONE);
	flush_work(&dcp->hib_restore_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&tw->ran), 2);

	WRITE_ONCE(dcp_hib_in_progress, prev_hib);
}

/*
 * T8103 (13.5) internal and external DCPs support cold hibernation restart
 * without a desktop_state allocation, and freeze must hold their PMGR power
 * domains up (wakeup_path) so genpd_suspend_noirq() does not power-gate
 * disp0_cpu0/dispext_cpu0 out from under the running firmware and locked
 * T8020 display DARTs.
 */
static void dcp_hib_test_noop_work(struct work_struct *work)
{
}

static void dcp_hib_13_5_test_hws(struct kunit *test,
				  const struct apple_dcp_hw_data *const *hws,
				  size_t count)
{
	u32 dummy_shmem;
	unsigned int i;

	for (i = 0; i < count; i++) {
		struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, hws[i]);
		struct apple_dcp *dcp = ctx->dcp;
		struct device *dev = dcp->dev;

		dcp->fw_compat = DCP_FIRMWARE_V_13_5;
		dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
		dcp->rtk = (struct apple_rtkit *)0x1;
		dcp->shmem = &dummy_shmem;
		dcp->hib_rx_held = true;
		dev_set_drvdata(dev, dcp);
		INIT_DELAYED_WORK(&dcp->backlight.fade_work, dcp_hib_test_noop_work);
		INIT_DELAYED_WORK(&dcp->brightness.fade_work, dcp_hib_test_noop_work);
		INIT_DELAYED_WORK(&dcp->backlight.retry_work, dcp_hib_test_noop_work);
		INIT_DELAYED_WORK(&dcp->swap_watchdog_wq, dcp_swap_watchdog);

		KUNIT_EXPECT_TRUE(test, dcp_hib_is_13_5(dcp));
		KUNIT_EXPECT_EQ(test, dcp_hib_is_ext(dcp), i == 1);
		KUNIT_EXPECT_TRUE(test, dcp_hib_can_restart(dcp));

		/* Without shmem, restart capability is false. */
		dcp->shmem = NULL;
		KUNIT_EXPECT_FALSE(test, dcp_hib_can_restart(dcp));
		dcp->shmem = &dummy_shmem;

		/*
		 * Freeze marks wakeup_path when s2r_disp_dart_with_dcp && !crashed,
		 * skips it when crashed or when !s2r_disp_dart_with_dcp, and
		 * .poweroff never marks wakeup_path.
		 */
		dcp->hib_typec_disabled = true;
		dev->power.wakeup_path = false;
		KUNIT_EXPECT_EQ(test, dcp_platform_freeze(dev), 0);
		KUNIT_EXPECT_TRUE(test, device_may_wakeup(dev) ||
				  dev->power.wakeup_path);

		dev->power.wakeup_path = false;
		WRITE_ONCE(dcp->crashed, true);
		KUNIT_EXPECT_EQ(test, dcp_platform_freeze(dev), 0);
		KUNIT_EXPECT_FALSE(test, dev->power.wakeup_path);
		WRITE_ONCE(dcp->crashed, false);

		dev->power.wakeup_path = false;
		dcp->hw.s2r_disp_dart_with_dcp = false;
		KUNIT_EXPECT_EQ(test, dcp_platform_freeze(dev), 0);
		KUNIT_EXPECT_FALSE(test, dev->power.wakeup_path);
		dcp->hw.s2r_disp_dart_with_dcp = true;

		dev->power.wakeup_path = false;
		KUNIT_EXPECT_EQ(test, dcp_platform_poweroff(dev), 0);
		KUNIT_EXPECT_TRUE(test, dcp->hib_poweroff_entered);
		KUNIT_EXPECT_FALSE(test, dev->power.wakeup_path);
		dcp->hib_poweroff_entered = false;

		/*
		 * Quiescing a 13.5 DCP (desktop == NULL) must clear the live
		 * session state, pipe_off flags, channel depths, and (for a
		 * non-external DCP such as J274 HDMI) any live AV endpoint
		 * before dcp_hib_start_13_5() calls avep_init() again.
		 */
		{
			struct apple_dcp_afkep *avep = NULL;

			if (i == 0) {
				avep = kunit_kzalloc(test, sizeof(*avep), GFP_KERNEL);
				KUNIT_ASSERT_NOT_NULL(test, avep);
				afk_ep_init_state(avep);
				dcp->avep = avep;
			}
			WRITE_ONCE(dcp->active, true);
			WRITE_ONCE(dcp->mode_state.valid, true);
			WRITE_ONCE(dcp->pipe_off, true);
			WRITE_ONCE(dcp->pipe_off_since_start, true);
			dcp->ch_cmd.depth = 1;
			dcp->ch_cb.depth = 1;
			dcp_hib_quiesce(dcp);
			if (avep) {
				KUNIT_EXPECT_TRUE(test, avep->stopping);
				KUNIT_EXPECT_NULL(test, dcp->avep);
			}
		}
		KUNIT_EXPECT_EQ(test, READ_ONCE(dcp->hib_phase), DCP_HIB_QUIESCED);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->active));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->mode_state.valid));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->pipe_off));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->pipe_off_since_start));
		KUNIT_EXPECT_EQ(test, dcp->ch_cmd.depth, 0);
		KUNIT_EXPECT_EQ(test, dcp->ch_cb.depth, 0);
	}
}

static void dcp_hib_t8103_13_5_can_restart_and_freeze(struct kunit *test)
{
	static const struct apple_dcp_hw_data *const hws[] = {
		&apple_dcp_hw_t8103,
		&apple_dcp_hw_t8103_dcpext,
	};

	dcp_hib_13_5_test_hws(test, hws, ARRAY_SIZE(hws));
}

static void dcp_hib_t8112_13_5_can_restart_and_freeze(struct kunit *test)
{
	static const struct apple_dcp_hw_data *const hws[] = {
		&apple_dcp_hw_t8112,
		&apple_dcp_hw_t8112_dcpext,
	};

	dcp_hib_13_5_test_hws(test, hws, ARRAY_SIZE(hws));
}

#define DCP_HIB_PIODMA_TEST_SLOTS	4

struct dcp_hib_piodma_test_dom {
	struct iommu_domain domain;
	unsigned long iova[DCP_HIB_PIODMA_TEST_SLOTS];
	size_t size[DCP_HIB_PIODMA_TEST_SLOTS];
	bool used[DCP_HIB_PIODMA_TEST_SLOTS];
	bool fail_unmap;
	unsigned int unmap_calls;
};

static int dcp_hib_piodma_test_map_pages(struct iommu_domain *domain,
					 unsigned long iova, phys_addr_t paddr,
					 size_t pgsize, size_t pgcount,
					 int prot, gfp_t gfp, size_t *mapped)
{
	struct dcp_hib_piodma_test_dom *dom =
		container_of(domain, struct dcp_hib_piodma_test_dom, domain);
	size_t len = pgsize * pgcount;
	unsigned int i;
	int free_slot = -1;

	for (i = 0; i < DCP_HIB_PIODMA_TEST_SLOTS; i++) {
		if (!dom->used[i]) {
			if (free_slot < 0)
				free_slot = i;
			continue;
		}
		if (iova < dom->iova[i] + dom->size[i] &&
		    dom->iova[i] < iova + len)
			return -EEXIST;
	}
	if (free_slot < 0)
		return -ENOMEM;

	dom->used[free_slot] = true;
	dom->iova[free_slot] = iova;
	dom->size[free_slot] = len;
	*mapped = len;
	return 0;
}

static size_t dcp_hib_piodma_test_unmap_pages(struct iommu_domain *domain,
					      unsigned long iova, size_t pgsize,
					      size_t pgcount,
					      struct iommu_iotlb_gather *gather)
{
	struct dcp_hib_piodma_test_dom *dom =
		container_of(domain, struct dcp_hib_piodma_test_dom, domain);
	size_t len = pgsize * pgcount;
	unsigned int i;

	dom->unmap_calls++;
	if (dom->fail_unmap)
		return 0;
	for (i = 0; i < DCP_HIB_PIODMA_TEST_SLOTS; i++) {
		if (dom->used[i] && dom->iova[i] == iova && dom->size[i] == len) {
			dom->used[i] = false;
			return len;
		}
	}
	return 0;
}

static const struct iommu_domain_ops dcp_hib_piodma_test_ops = {
	.map_pages = dcp_hib_piodma_test_map_pages,
	.unmap_pages = dcp_hib_piodma_test_unmap_pages,
};

static void dcp_hib_release_memdescs_unmaps_piodma(struct kunit *test)
{
	const unsigned int order = get_order(SZ_16K);
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8103);
	struct apple_dcp *dcp = ctx->dcp;
	struct dcp_hib_piodma_test_dom *dom;
	struct page *page;
	struct sg_table sgt = {};
	unsigned int cycle, id;

	dom = kunit_kzalloc(test, sizeof(*dom), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dom);
	page = alloc_pages(GFP_KERNEL | __GFP_ZERO, order);
	KUNIT_ASSERT_NOT_NULL(test, page);
	if (sg_alloc_table(&sgt, 1, GFP_KERNEL)) {
		__free_pages(page, order);
		KUNIT_FAIL_AND_ABORT(test, "sg_alloc_table failed");
	}
	sg_set_page(sgt.sgl, page, SZ_16K, 0);

	dom->domain.type = IOMMU_DOMAIN_UNMANAGED;
	dom->domain.pgsize_bitmap = SZ_16K;
	dom->domain.ops = &dcp_hib_piodma_test_ops;
	dcp->iommu_dom = &dom->domain;
	set_bit(0, dcp->memdesc_map);

	/*
	 * Across repeated cold hibernation restarts, releasing old session
	 * memdescs must unmap every piodma translation so the next session can
	 * map the same IOVAs again without hitting -EEXIST.
	 */
	for (cycle = 0; cycle < 4; cycle++) {
		for (id = 1; id <= DCP_HIB_PIODMA_TEST_SLOTS; id++) {
			dma_addr_t dva = 0xfbd40000 + (id - 1) * SZ_16K;
			ssize_t mapped;

			mapped = iommu_map_sgtable(dcp->iommu_dom, dva, &sgt,
						   IOMMU_READ | IOMMU_WRITE);
			KUNIT_ASSERT_EQ(test, mapped, (ssize_t)SZ_16K);
			set_bit(id, dcp->memdesc_map);
			dcp->memdesc[id].dva = dva;
			dcp->memdesc[id].size = SZ_16K;
			dcp->memdesc[id].piodma_mapped = true;
		}

		dcp_hib_release_memdescs(dcp);

		for (id = 1; id <= DCP_HIB_PIODMA_TEST_SLOTS; id++) {
			KUNIT_EXPECT_FALSE(test, test_bit(id, dcp->memdesc_map));
			KUNIT_EXPECT_FALSE(test, dcp->memdesc[id].piodma_mapped);
			KUNIT_EXPECT_EQ(test, dcp->memdesc[id].dva, (dma_addr_t)0);
			KUNIT_EXPECT_EQ(test, dcp->memdesc[id].size, (size_t)0);
			KUNIT_EXPECT_FALSE(test, dom->used[id - 1]);
		}
	}
	KUNIT_EXPECT_EQ(test, dom->unmap_calls, 4U * DCP_HIB_PIODMA_TEST_SLOTS);

	/* A failed piodma unmap keeps the descriptor pinned rather than freeing it. */
	KUNIT_ASSERT_EQ(test, iommu_map_sgtable(dcp->iommu_dom, 0xfbd40000, &sgt,
						IOMMU_READ | IOMMU_WRITE),
			(ssize_t)SZ_16K);
	set_bit(1, dcp->memdesc_map);
	dcp->memdesc[1].dva = 0xfbd40000;
	dcp->memdesc[1].size = SZ_16K;
	dcp->memdesc[1].piodma_mapped = true;

	dom->fail_unmap = true;
	dcp_hib_release_memdescs(dcp);
	KUNIT_EXPECT_TRUE(test, test_bit(1, dcp->memdesc_map));
	KUNIT_EXPECT_TRUE(test, dcp->memdesc[1].piodma_mapped);

	dom->fail_unmap = false;
	dcp_hib_release_memdescs(dcp);
	KUNIT_EXPECT_FALSE(test, test_bit(1, dcp->memdesc_map));
	KUNIT_EXPECT_FALSE(test, dcp->memdesc[1].piodma_mapped);
	KUNIT_EXPECT_FALSE(test, dom->used[0]);

	sg_free_table(&sgt);
	__free_pages(page, order);
}
#endif

static int dcp_s2r_test_13_5_dpms_a500(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->a500_calls++;
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_13_5_A500);
	return 0;
}

static int dcp_s2r_test_13_5_dpms_idle(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->idle_calls++;
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_13_5_IDLE);
	return ctx->idle_ret;
}

static void dcp_s2r_test_13_5_dpms_mailbox_off(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->mailbox_off_calls++;
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_MAILBOX_OFF);
}

static int dcp_s2r_test_13_5_dpms_streams(struct device *dev, u32 streams,
					  bool on, bool flush)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_EQ(test, flush, !on);
	if (dev == &ctx->dcp_dart) {
		ctx->dcp_streams = streams;
		dcp_s2r_test_push(ctx, on ? DCP_S2R_TEST_DCP_STREAMS_ON :
					    DCP_S2R_TEST_DCP_STREAMS_OFF);
	} else {
		KUNIT_EXPECT_PTR_EQ(test, dev, &ctx->disp_dart);
		ctx->disp_streams = streams;
		dcp_s2r_test_push(ctx, on ? DCP_S2R_TEST_DISP_STREAMS_ON :
					    DCP_S2R_TEST_DISP_STREAMS_OFF);
	}
	return ctx->streams_ret;
}

static void dcp_s2r_test_noop_work(struct work_struct *work)
{
}

struct dcp_s2r_test_saved_state {
	enum system_states sys_state;
#ifdef CONFIG_SUSPEND
	suspend_state_t suspend_target;
#endif
};

static void dcp_s2r_test_restore_state(void *data)
{
	struct dcp_s2r_test_saved_state *saved = data;

	system_state = saved->sys_state;
#ifdef CONFIG_SUSPEND
	pm_suspend_target_state = saved->suspend_target;
#endif
}

static struct dcp_s2r_test_ctx *dcp_s2r_t8103_13_5_dpms_setup(struct kunit *test,
							      u32 *dummy_shmem)
{
	struct dcp_s2r_test_saved_state *saved;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_setup(test, &apple_dcp_hw_t8103);
	struct apple_dcp *dcp = ctx->dcp;

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->sys_state = system_state;
#ifdef CONFIG_SUSPEND
	saved->suspend_target = pm_suspend_target_state;
#endif
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_s2r_test_restore_state,
							saved), 0);
	system_state = SYSTEM_RUNNING;
#ifdef CONFIG_SUSPEND
	pm_suspend_target_state = PM_SUSPEND_ON;
#endif

	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	dcp->panel.width_mm = 286;
	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	dcp->shmem = dummy_shmem;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	mutex_init(&dcp->s2r_prewarm_lock);
	spin_lock_init(&dcp->hdr.lock);
	INIT_WORK(&dcp->s2r_prewarm_work, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->s2r_prewarm_off_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->dpms_ext_wq, dcp_s2r_test_noop_work);
	dev_set_drvdata(dcp->dev, dcp);

	kunit_activate_static_stub(test, dcp_s2r_find_darts, dcp_s2r_test_find_darts);
	kunit_activate_static_stub(test, dcp_s2r_put_darts, dcp_s2r_test_put_darts);
	kunit_activate_static_stub(test, dcp_s2r_13_5_a500, dcp_s2r_test_13_5_dpms_a500);
	kunit_activate_static_stub(test, dcp_13_5_rtkit_idle, dcp_s2r_test_13_5_dpms_idle);
	kunit_activate_static_stub(test, dcp_s2r_idle_undo, dcp_s2r_test_idle_undo);
	kunit_activate_static_stub(test, dcp_s2r_mailbox_off, dcp_s2r_test_13_5_dpms_mailbox_off);
	kunit_activate_static_stub(test, dcp_s2r_dart_display_streams,
				   dcp_s2r_test_13_5_dpms_streams);
	kunit_activate_static_stub(test, dcp_s2r_domains_off, dcp_s2r_test_domains_off);
	kunit_activate_static_stub(test, dcp_s2r_13_5_t8103_rtkit_wake,
				   dcp_s2r_test_t8103_13_5_rtkit_wake);
	kunit_activate_static_stub(test, dcp_s2r_rtkit_crashed, dcp_s2r_test_rtkit_crashed);
	return ctx;
}

/*
 * Only internal T8103 panels on 13.5 firmware with apple,display-power
 * (hw.s2r) opt into DPMS/s2idle power-gating; desktop HDMI outputs,
 * external DCPs, and non-13.5 firmware are excluded.
 */
static void dcp_s2r_t8103_13_5_dpms_capable(struct kunit *test)
{
	u32 dummy_shmem = 0;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_EXPECT_TRUE(test, dcp_13_5_dpms_capable(dcp));

#ifdef CONFIG_SUSPEND
	pm_suspend_target_state = PM_SUSPEND_ON;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_cycles(dcp));
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_cycles(dcp));
	pm_suspend_target_state = PM_SUSPEND_ON;
#endif

	/* Fixed-HDMI desktop T8103 (no panel / primary external) is excluded. */
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	KUNIT_EXPECT_FALSE(test, dcp_13_5_dpms_capable(dcp));
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_eDP;

	dcp->panel.width_mm = 0;
	KUNIT_EXPECT_FALSE(test, dcp_13_5_dpms_capable(dcp));
	dcp->panel.width_mm = 286;

	/* Missing apple,display-power (cleared at probe) disables DPMS gating. */
	dcp->hw.s2r = false;
	KUNIT_EXPECT_FALSE(test, dcp_13_5_dpms_capable(dcp));
	dcp->hw.s2r = true;

	/* Non-13.5 firmware uses dcp_s2r_capable() instead. */
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	KUNIT_EXPECT_FALSE(test, dcp_13_5_dpms_capable(dcp));
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;

	/* External T8103 DCPExt uses runtime ext_idle, not panel DPMS. */
	dcp->hw = apple_dcp_hw_t8103_dcpext;
	KUNIT_EXPECT_FALSE(test, dcp_13_5_dpms_capable(dcp));
}

/*
 * T8103 13.5 DPMS off must run A500 -> idle -> mailbox off -> clear RUN ->
 * stop display/DCP DART streams -> domains off, and DPMS on must run
 * domains on -> wake DCP/display DART streams -> retaining-context RTKit wake,
 * cleanly across repeated cycles.
 */
static void dcp_s2r_t8103_13_5_dpms_off_on_order(struct kunit *test)
{
	u32 dummy_shmem = 0;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	struct apple_dcp *dcp = ctx->dcp;
	unsigned int cycle;

	for (cycle = 0; cycle < 2; cycle++) {
		ctx->nops = 0;
		ctx->put_darts_calls = 0;
		ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
			APPLE_DCP_COPROC_CPU_CONTROL_RUN;

		KUNIT_ASSERT_TRUE(test, dcp_dpms_power_off(dcp));
		KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
		KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->sleep_cold_stopped));
		KUNIT_EXPECT_EQ(test,
				ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] &
				APPLE_DCP_COPROC_CPU_CONTROL_RUN, 0U);
		KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
		KUNIT_ASSERT_EQ(test, ctx->nops, 6U);
		KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_13_5_A500);
		KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_S2R_TEST_13_5_IDLE);
		KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_S2R_TEST_MAILBOX_OFF);
		KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_DISP_STREAMS_OFF);
		KUNIT_EXPECT_EQ(test, ctx->ops[4], DCP_S2R_TEST_DCP_STREAMS_OFF);
		KUNIT_EXPECT_EQ(test, ctx->ops[5], DCP_S2R_TEST_DOMAINS_OFF);
		KUNIT_EXPECT_EQ(test, ctx->disp_streams, dcp_s2r_t8103.disp_streams);
		KUNIT_EXPECT_EQ(test, ctx->dcp_streams, dcp_s2r_t8103.dcp_streams);

		ctx->nops = 0;
		ctx->put_darts_calls = 0;
		ctx->domains_on_saw_up = true;

		KUNIT_ASSERT_TRUE(test, dcp_dpms_power_on(dcp));
		KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
		KUNIT_EXPECT_FALSE(test, ctx->domains_on_saw_up);
		KUNIT_EXPECT_TRUE(test, dcp->s2r_domains_up);
		KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
		KUNIT_ASSERT_EQ(test, ctx->nops, 4U);
		KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_ON);
		KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_S2R_TEST_DCP_STREAMS_ON);
		KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_S2R_TEST_DISP_STREAMS_ON);
		KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_T8103_13_5_RTKIT_WAKE);
	}
}

/*
 * Refused idle or missing DCP DART during T8103 13.5 DPMS off must unwind
 * cleanly and leave the firmware running (pipe-off fallback) with no crash.
 */
static void dcp_s2r_t8103_13_5_dpms_off_unwind(struct kunit *test)
{
	u32 dummy_shmem = 0;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	struct apple_dcp *dcp = ctx->dcp;

	/* Missing DCP DART aborts before A500 or RTKit idle. */
	ctx->find_darts_missing_dcp = true;
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));

	/* Refused RTKit idle undoes AP power and keeps RUN set. */
	ctx->find_darts_missing_dcp = false;
	ctx->put_darts_calls = 0;
	ctx->idle_ret = -EBUSY;
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_EQ(test, ctx->undo_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->mailbox_off_calls, 0U);
	KUNIT_EXPECT_NE(test,
			ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] &
			APPLE_DCP_COPROC_CPU_CONTROL_RUN, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));

	/* Refused RTKit idle when RTKit already crashed must not call idle_undo. */
	ctx->undo_calls = 0;
	ctx->rtkit_crashed = true;
	ctx->idle_ret = -ETIMEDOUT;
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_EQ(test, ctx->undo_calls, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	ctx->rtkit_crashed = false;

	/* Reboot/shutdown suppresses DPMS power-gating cleanly. */
	ctx->idle_ret = 0;
	ctx->nops = 0;
	system_state = SYSTEM_RESTART;
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	system_state = SYSTEM_RUNNING;

	/*
	 * Partial failure after quiesce/halt (s2r_fw_down == true) must still set
	 * dpms_powered_off = true alongside crashed + sleep_cold_stopped so
	 * shutdown skips piodma/RTKit teardown over dark or uncertain DARTs.
	 */
	ctx->streams_ret = -EIO;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->sleep_cold_stopped));
	ctx->nops = 0;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_on(dcp));
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	system_state = SYSTEM_RESTART;
	KUNIT_EXPECT_TRUE(test, dcp_shutdown_domains_off(dcp));
	system_state = SYSTEM_RUNNING;

	/* Same invariant when dcp_s2r_domains_off() fails after stream stop. */
	dcp->dpms_powered_off = false;
	WRITE_ONCE(dcp->s2r_fw_down, false);
	WRITE_ONCE(dcp->crashed, false);
	WRITE_ONCE(dcp->sleep_cold_stopped, false);
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	ctx->streams_ret = 0;
	ctx->domains_off_ret = -EIO;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->sleep_cold_stopped));
	/* Subsequent DPMS on must refuse to re-enter domains/DART/RTKit wake. */
	ctx->nops = 0;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_on(dcp));
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	system_state = SYSTEM_RESTART;
	KUNIT_EXPECT_TRUE(test, dcp_shutdown_domains_off(dcp));
	system_state = SYSTEM_RUNNING;
}

/*
 * Failed T8103 13.5 RTKit wake during DPMS on must stop mailbox RX, clear RUN,
 * and latch crashed + sleep_cold_stopped without clearing s2r_fw_down.
 */
static void dcp_s2r_t8103_13_5_dpms_on_wake_fail(struct kunit *test)
{
	u32 dummy_shmem = 0;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_ASSERT_TRUE(test, dcp_dpms_power_off(dcp));
	ctx->nops = 0;
	ctx->mailbox_off_calls = 0;
	ctx->rtkit_wake_ret = -ETIMEDOUT;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;

	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_on(dcp));
	KUNIT_EXPECT_EQ(test, ctx->mailbox_off_calls, 1U);
	KUNIT_EXPECT_EQ(test,
			ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] &
			APPLE_DCP_COPROC_CPU_CONTROL_RUN, 0U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->sleep_cold_stopped));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);

	/* Repeated DPMS on after wake failure refuses to touch domains or RTKit. */
	ctx->nops = 0;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_on(dcp));
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
}

#ifdef CONFIG_PM_SLEEP
/*
 * System suspend/resume while a T8103 13.5 internal panel is already DPMS
 * powered off must not touch stopped firmware or DARTs; s2idle resume keeps
 * domains off without extra work. Under CONFIG_HIBERNATION, freeze refuses
 * s2r_fw_down and dcp_hib_prepare() wakes firmware before freeze.
 */
static void dcp_s2r_t8103_13_5_dpms_sleep_guards(struct kunit *test)
{
	u32 dummy_shmem = 0;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	struct apple_dcp *dcp = ctx->dcp;
	struct device *dev = dcp->dev;

	KUNIT_ASSERT_TRUE(test, dcp_dpms_power_off(dcp));
	ctx->nops = 0;
	ctx->put_darts_calls = 0;
	dev->power.wakeup_path = false;

	KUNIT_EXPECT_EQ(test, dcp_platform_suspend(dev), 0);
	KUNIT_EXPECT_TRUE(test, device_may_wakeup(dev) || dev->power.wakeup_path);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_13_5_stopped);
	KUNIT_EXPECT_FALSE(test, dcp->sleep_fw_runs);
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);

	/* s2idle resume (!pm_resume_via_firmware): stays off without touching HW. */
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(dev), 0);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);

	/* Deep-sleep resume (pm_resume_via_firmware): re-gates domains while DPMS stays off. */
	ctx->nops = 0;
	ctx->put_darts_calls = 0;
	pm_set_resume_via_firmware();
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(dev), 0);
	pm_suspend_clear_flags();
	KUNIT_ASSERT_EQ(test, ctx->nops, 1U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_OFF);
	KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->sleep_cold_stopped));
	ctx->nops = 0;

#ifdef CONFIG_HIBERNATION
	/* Direct freeze while firmware is down must be refused safely. */
	KUNIT_EXPECT_EQ(test, dcp_platform_freeze(dev), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);

	/* Hibernation prepare wakes firmware cleanly before freeze. */
	KUNIT_EXPECT_EQ(test, dcp_hib_prepare(dcp), 0);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_ASSERT_EQ(test, ctx->nops, 4U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_T8103_13_5_RTKIT_WAKE);

	/* Power off again to test failed deep-sleep re-gating latch. */
	ctx->nops = 0;
	KUNIT_ASSERT_TRUE(test, dcp_dpms_power_off(dcp));
#endif

	/* Failed deep-sleep domain re-gating latches crashed + sleep_cold_stopped. */
	ctx->nops = 0;
	ctx->put_darts_calls = 0;
	ctx->domains_off_ret = -EIO;
	pm_set_resume_via_firmware();
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(dev), 0);
	pm_suspend_clear_flags();
	ctx->domains_off_ret = 0;
	KUNIT_ASSERT_EQ(test, ctx->nops, 1U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_OFF);
	KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->sleep_cold_stopped));
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));

	/* Later DPMS on and hibernation prepare must not run domains_on over on domains. */
	ctx->nops = 0;
	KUNIT_EXPECT_TRUE(test, dcp_dpms_power_on(dcp));
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
#ifdef CONFIG_HIBERNATION
	KUNIT_EXPECT_EQ(test, dcp_hib_prepare(dcp), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
#endif

	/* Repeated deep-sleep resume must not re-gate once cold-stopped or crashed. */
	ctx->nops = 0;
	ctx->put_darts_calls = 0;
	pm_set_resume_via_firmware();
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(dev), 0);
	pm_suspend_clear_flags();
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 0U);

	WRITE_ONCE(dcp->sleep_cold_stopped, false);
	WRITE_ONCE(dcp->crashed, true);
	ctx->nops = 0;
	ctx->put_darts_calls = 0;
	pm_set_resume_via_firmware();
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(dev), 0);
	pm_suspend_clear_flags();
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 0U);

	WRITE_ONCE(dcp->sleep_cold_stopped, true);
	WRITE_ONCE(dcp->crashed, false);
	ctx->nops = 0;
	ctx->put_darts_calls = 0;
	pm_set_resume_via_firmware();
	KUNIT_EXPECT_EQ(test, dcp_platform_resume(dev), 0);
	pm_suspend_clear_flags();
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
	KUNIT_EXPECT_EQ(test, ctx->put_darts_calls, 0U);
}
#endif

static int dcp_s2r_test_retain_live_session(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->retain_session_calls++;
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_RETAIN_SESSION);
	WRITE_ONCE(dcp->retain_dma, true);
	return 0;
}

static void dcp_s2r_test_release_piodma(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->release_piodma_calls++;
	dcp_s2r_test_push(ctx, DCP_S2R_TEST_RELEASE_PIODMA);
}

static void dcp_s2r_test_release_halted_session(void *data)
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

static void dcp_s2r_t8103_13_5_dpms_init_unbind_works(struct apple_dcp *dcp)
{
	device_initialize(dcp->dev);
	mutex_init(&dcp->iomfb.lock);
	mutex_init(&dcp->hpd_mutex);
	mutex_init(&dcp->tb_event_lock);
	spin_lock_init(&dcp->relink_lock);
	spin_lock_init(&dcp->backlight.lock);
	spin_lock_init(&dcp->camera_ind.lock);
	mutex_init(&dcp->fb_mirror_lock);
	xa_init(&dcp->fb_mirrors);
	INIT_WORK(&dcp->camera_ind.kick, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->camera_ind.notify, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->dimensions_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->swap_watchdog_wq, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->vblank_wq, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->external_stop_work, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->external_stop_retry_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->peer_recall_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->hdmi_converter_off_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->bl_fallback_wq, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->bl_register_wq, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->bl_update_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->backlight.fade_work, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->brightness.fade_work, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->backlight.retry_work, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->typec_reconnect_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->placeholder_edid_wq, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->t8132_port_work, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->typec_relink_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->typec_dropped_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->announce_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->hdmi_settle_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->hdmi_recheck_wq, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->hdmi_reclaim_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->link_recovery_wq, dcp_s2r_test_noop_work);
	INIT_WORK(&dcp->tb_event_work, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->hotplug_retrain_retry_wq, dcp_s2r_test_noop_work);
	INIT_DELAYED_WORK(&dcp->hybrid_wq, dcp_s2r_test_noop_work);
}

/*
 * Runtime dcp_comp_unbind() while a T8103 13.5 internal panel is DPMS-off must
 * wake domains/DARTs/firmware before endpoint/piodma/RTKit teardown, retain
 * the live session via dcp_retain_live_session() if waking fails or the panel
 * already cold-stopped while dark, and leave shutdown dark unbind untouched.
 */
static void dcp_s2r_t8103_13_5_dpms_unbind(struct kunit *test)
{
	u32 dummy_shmem = 0;
	struct dcp_s2r_test_ctx *ctx;
	struct apple_dcp *dcp;

	/* 1. Runtime unbind while DPMS-off wakes cleanly before halt and piodma release. */
	ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	dcp = ctx->dcp;
	dcp_s2r_t8103_13_5_dpms_init_unbind_works(dcp);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dcp_s2r_test_release_halted_session,
						  dcp->dev),
			0);
	kunit_activate_static_stub(test, dcp_retain_live_session,
				   dcp_s2r_test_retain_live_session);
	kunit_activate_static_stub(test, dcp_release_piodma_iommu_dev,
				   dcp_s2r_test_release_piodma);

	KUNIT_ASSERT_TRUE(test, dcp_dpms_power_off(dcp));
	dcp->shmem = NULL;
	ctx->nops = 0;
	ctx->retain_session_calls = 0;
	ctx->release_piodma_calls = 0;

	dcp_comp_unbind(dcp->dev, NULL, NULL);

	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, dcp_session_retained(dcp->dev));
	KUNIT_EXPECT_EQ(test, ctx->retain_session_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->release_piodma_calls, 1U);
	KUNIT_ASSERT_EQ(test, ctx->nops, 7U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_DOMAINS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[1], DCP_S2R_TEST_DCP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[2], DCP_S2R_TEST_DISP_STREAMS_ON);
	KUNIT_EXPECT_EQ(test, ctx->ops[3], DCP_S2R_TEST_T8103_13_5_RTKIT_WAKE);
	KUNIT_EXPECT_EQ(test, ctx->ops[4], DCP_S2R_TEST_13_5_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->ops[5], DCP_S2R_TEST_MAILBOX_OFF);
	KUNIT_EXPECT_EQ(test, ctx->ops[6], DCP_S2R_TEST_RELEASE_PIODMA);

	/* 2. Failed wake inside dcp_comp_unbind() retains live session and skips piodma. */
	ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	dcp = ctx->dcp;
	dcp_s2r_t8103_13_5_dpms_init_unbind_works(dcp);
	KUNIT_ASSERT_TRUE(test, dcp_dpms_power_off(dcp));
	dcp->shmem = NULL;
	ctx->nops = 0;
	ctx->retain_session_calls = 0;
	ctx->release_piodma_calls = 0;
	ctx->rtkit_wake_ret = -ETIMEDOUT;

	dcp_comp_unbind(dcp->dev, NULL, NULL);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_EQ(test, ctx->retain_session_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->release_piodma_calls, 0U);

	/* 3. Partial DPMS-off failure (crashed + cold-stopped) retains without wake attempt. */
	ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	dcp = ctx->dcp;
	dcp_s2r_t8103_13_5_dpms_init_unbind_works(dcp);
	ctx->domains_off_ret = -EIO;
	KUNIT_ASSERT_TRUE(test, dcp_dpms_power_off(dcp));
	dcp->shmem = NULL;
	ctx->nops = 0;
	ctx->retain_session_calls = 0;
	ctx->release_piodma_calls = 0;

	dcp_comp_unbind(dcp->dev, NULL, NULL);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_EQ(test, ctx->retain_session_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->release_piodma_calls, 0U);
	KUNIT_ASSERT_EQ(test, ctx->nops, 1U);
	KUNIT_EXPECT_EQ(test, ctx->ops[0], DCP_S2R_TEST_RETAIN_SESSION);

	/* 4. Shutdown unbind while DPMS-off skips wake, retain, and piodma teardown. */
	ctx = dcp_s2r_t8103_13_5_dpms_setup(test, &dummy_shmem);
	dcp = ctx->dcp;
	dcp_s2r_t8103_13_5_dpms_init_unbind_works(dcp);
	KUNIT_ASSERT_TRUE(test, dcp_dpms_power_off(dcp));
	dcp->shmem = NULL;
	ctx->nops = 0;
	ctx->retain_session_calls = 0;
	ctx->release_piodma_calls = 0;
	system_state = SYSTEM_RESTART;

	dcp_comp_unbind(dcp->dev, NULL, NULL);

	system_state = SYSTEM_RUNNING;
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->retain_dma));
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_EQ(test, ctx->retain_session_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->release_piodma_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->nops, 0U);
}

struct dcp_s2r_ext_hdmi_dpms_ctx {
	struct apple_dcp *dcp;
	struct device dev;
	struct device dcp_dart;
	struct device disp_dart;
	struct device_node node;
	struct property power_prop;
	struct apple_connector connector;
	struct platform_device pdev;
	u32 coproc_regs[0x50 / sizeof(u32)];
	int hpd_level;
	unsigned int hpd_low_reads;
	int hpd_after_low;
	int disconnect_ret;
	int a500_ret;
	int rtkit_stop_ret;
	int streams_off_ret;
	int domains_off_ret;
	int dptx_connect_ret;
	bool audio_dma_busy;
	bool crash_on_hpd_delay;
	bool pipe_powered;
	bool last_quiesce_flush_hotplug;
	bool dptx_connect_saw_poweron_hpd;
	unsigned int poweroff_calls;
	unsigned int poweron_calls;
	unsigned int hpd_reads;
	unsigned int wake_hpd_delay_calls;
	unsigned int wake_hpd_waited_ms;
	unsigned int refresh_hotplug_calls;
	unsigned int disable_work_calls;
	unsigned int enable_work_calls;
	unsigned int irq_disable_calls;
	unsigned int irq_enable_calls;
	unsigned int irq_unmask_calls;
	unsigned int dptx_settle_calls;
	unsigned int disconnect_calls;
	unsigned int quiesce_calls;
	unsigned int dcp_dart_dark_on;
	unsigned int dcp_dart_dark_off;
	unsigned int disp_dart_dark_on;
	unsigned int disp_dart_dark_off;
	unsigned int a500_calls;
	unsigned int rtkit_stop_calls;
	unsigned int idle_undo_calls;
	unsigned int streams_off_calls;
	unsigned int streams_on_calls;
	unsigned int domains_off_calls;
	unsigned int domains_on_calls;
	unsigned int rtkit_wake_cycled_calls;
	unsigned int rtkit_wake_sleep_calls;
	unsigned int reinit_hdmi_calls;
	unsigned int dptx_connect_calls;
	unsigned int wait_hpd_ready_calls;
	unsigned int disconnected_hpd_calls;
	unsigned int put_darts_calls;
};

static struct dcp_s2r_ext_hdmi_dpms_ctx *
dcp_s2r_ext_hdmi_dpms_current(struct kunit **out_test)
{
	struct kunit *test = kunit_get_current_test();

	if (out_test)
		*out_test = test;
	return test ? test->priv : NULL;
}

static void dcp_s2r_ext_hdmi_dpms_noop_work(struct work_struct *work)
{
}

static bool dcp_s2r_ext_hdmi_dpms_stub_poweroff(struct apple_dcp *dcp,
						bool pipe_unplugged)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->poweroff_calls++;
	ctx->pipe_powered = false;
	return true;
}

static void dcp_s2r_ext_hdmi_dpms_stub_poweron(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->poweron_calls++;
	ctx->pipe_powered = true;
}

static int dcp_s2r_ext_hdmi_dpms_stub_hpd(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->hpd_reads++;
	if (ctx->hpd_low_reads) {
		ctx->hpd_low_reads--;
		if (!ctx->hpd_low_reads)
			ctx->hpd_level = ctx->hpd_after_low;
		return 0;
	}
	return ctx->hpd_level;
}

static void dcp_s2r_ext_hdmi_dpms_stub_wake_hpd_delay(unsigned int ms)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->wake_hpd_delay_calls++;
	ctx->wake_hpd_waited_ms += ms;
	if (ctx->crash_on_hpd_delay)
		WRITE_ONCE(ctx->dcp->crashed, true);
}

static void dcp_s2r_ext_hdmi_dpms_stub_refresh_hotplug(struct apple_connector *con)
{
	struct kunit *test;
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, con, &ctx->connector);
	ctx->refresh_hotplug_calls++;
}

static void dcp_s2r_ext_hdmi_dpms_stub_disable_work(struct apple_dcp *dcp,
						    bool release_cable,
						    bool sync_peer_recall)
{
	struct kunit *test;
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(&test);

	KUNIT_EXPECT_FALSE(test, release_cable);
	KUNIT_EXPECT_FALSE(test, sync_peer_recall);
	ctx->disable_work_calls++;
	WRITE_ONCE(dcp->typec_work_enabled, false);
}

static void dcp_s2r_ext_hdmi_dpms_stub_enable_work(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->enable_work_calls++;
	WRITE_ONCE(dcp->typec_work_enabled, true);
}

static void dcp_s2r_ext_hdmi_dpms_stub_irq_disable(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	if (dcp->hdmi_hpd_irq && !dcp->s2r_hdmi_irq_disabled) {
		ctx->irq_disable_calls++;
		dcp->s2r_hdmi_irq_disabled = true;
	}
}

static void dcp_s2r_ext_hdmi_dpms_stub_irq_enable(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	if (dcp->hdmi_hpd_irq && dcp->s2r_hdmi_irq_disabled) {
		ctx->irq_enable_calls++;
		dcp->s2r_hdmi_irq_disabled = false;
	}
}

static void dcp_s2r_ext_hdmi_dpms_stub_irq_unmask(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	if (dcp->hdmi_hpd_irq && dcp->s2r_hdmi_irq_disabled) {
		ctx->irq_unmask_calls++;
		dcp->s2r_hdmi_irq_disabled = false;
	}
}

static bool dcp_s2r_ext_hdmi_dpms_stub_audio_busy(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	return ctx->audio_dma_busy;
}

static int dcp_s2r_ext_hdmi_dpms_stub_pmc_preflight(struct apple_dcp *dcp)
{
	return 0;
}

static void dcp_s2r_ext_hdmi_dpms_stub_dptx_settle(struct apple_dcp *dcp,
						   ktime_t deadline,
						   const char *when)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->dptx_settle_calls++;
}

static int dcp_s2r_ext_hdmi_dpms_stub_disconnect(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->disconnect_calls++;
	return ctx->disconnect_ret;
}

static void dcp_s2r_ext_hdmi_dpms_stub_quiesce(struct apple_dcp *dcp,
					       bool flush_hotplug)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->quiesce_calls++;
	ctx->last_quiesce_flush_hotplug = flush_hotplug;
}

static void dcp_s2r_ext_hdmi_dpms_stub_find_darts(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	dcp->s2r_dcp_dart = &ctx->dcp_dart;
	dcp->s2r_disp_dart = &ctx->disp_dart;
}

static void dcp_s2r_ext_hdmi_dpms_stub_put_darts(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->put_darts_calls++;
	dcp->s2r_dcp_dart = NULL;
	dcp->s2r_disp_dart = NULL;
}

static int dcp_s2r_ext_hdmi_dpms_stub_power_dark(struct device *dev, bool dark)
{
	struct kunit *test;
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(&test);

	if (dev == &ctx->dcp_dart) {
		if (dark)
			ctx->dcp_dart_dark_on++;
		else
			ctx->dcp_dart_dark_off++;
	} else {
		KUNIT_EXPECT_PTR_EQ(test, dev, &ctx->disp_dart);
		if (dark)
			ctx->disp_dart_dark_on++;
		else
			ctx->disp_dart_dark_off++;
	}
	return 0;
}

static int dcp_s2r_ext_hdmi_dpms_stub_500(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->a500_calls++;
	return ctx->a500_ret;
}

static int dcp_s2r_ext_hdmi_dpms_stub_rtkit_stop(struct apple_dcp *dcp,
						 void __iomem *control)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->rtkit_stop_calls++;
	if (!ctx->rtkit_stop_ret)
		writel(0, control);
	return ctx->rtkit_stop_ret;
}

static void dcp_s2r_ext_hdmi_dpms_stub_idle_undo(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->idle_undo_calls++;
}

static int dcp_s2r_ext_hdmi_dpms_stub_streams(struct device *dev, u32 streams,
					      bool on, bool flush)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	if (on) {
		ctx->streams_on_calls++;
		return 0;
	}
	ctx->streams_off_calls++;
	return ctx->streams_off_ret;
}

static int dcp_s2r_ext_hdmi_dpms_stub_gapf_ready(struct device *dev)
{
	return 0;
}

static int dcp_s2r_ext_hdmi_dpms_stub_domains_off(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->domains_off_calls++;
	if (ctx->domains_off_ret)
		return ctx->domains_off_ret;
	dcp->s2r_domains_up = false;
	dcp->ext_idle_domains_off = true;
	dcp->ext_idle_power = DCP_EXT_POWER_OFF;
	return 0;
}

static int dcp_s2r_ext_hdmi_dpms_stub_domains_on(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->domains_on_calls++;
	dcp->s2r_domains_up = true;
	dcp->ext_idle_domains_off = false;
	dcp->ext_idle_power = DCP_EXT_POWER_ON;
	return 0;
}

static int dcp_s2r_ext_hdmi_dpms_stub_rtkit_wake(struct apple_dcp *dcp,
						 void __iomem *control,
						 bool cycled)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	if (cycled)
		ctx->rtkit_wake_cycled_calls++;
	else
		ctx->rtkit_wake_sleep_calls++;
	writel(APPLE_DCP_COPROC_CPU_CONTROL_RUN, control);
	return 0;
}

static void dcp_s2r_ext_hdmi_dpms_stub_reinit_hdmi(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->reinit_hdmi_calls++;
}

static int dcp_s2r_ext_hdmi_dpms_stub_dptx_connect(struct apple_dcp *dcp, u32 port)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->dptx_connect_calls++;
	ctx->dptx_connect_saw_poweron_hpd = READ_ONCE(dcp->typec_poweron_hpd);
	return ctx->dptx_connect_ret;
}

static unsigned long dcp_s2r_ext_hdmi_dpms_stub_wait_hpd(struct apple_dcp *dcp)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->wait_hpd_ready_calls++;
	return 1;
}

static void dcp_s2r_ext_hdmi_dpms_stub_disconnected(struct apple_connector *con)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_current(NULL);

	ctx->disconnected_hpd_calls++;
	dcp_mode_invalidate(&ctx->dcp->mode_state);
	WRITE_ONCE(con->connected, false);
}

static struct dcp_s2r_ext_hdmi_dpms_ctx *
dcp_s2r_ext_hdmi_dpms_setup(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx =
		kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	struct apple_dcp *dcp;

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	ctx->dcp = dcp;
	ctx->hpd_level = 1;
	ctx->pipe_powered = true;

	ctx->power_prop.name = "apple,display-power";
	ctx->node.name = "dcpext0";
	ctx->node.full_name = "dcpext0";
	ctx->node.properties = &ctx->power_prop;
	ctx->dev.init_name = "dcp-hdmi-dpms-test";
	ctx->dev.of_node = &ctx->node;
	ctx->dev.driver = &apple_platform_driver.driver;
	dev_set_drvdata(&ctx->dev, dcp);
	ctx->dcp_dart.init_name = "dcp-hdmi-dpms-dcp-dart";
	ctx->disp_dart.init_name = "dcp-hdmi-dpms-disp-dart";

	dcp->dev = &ctx->dev;
	dcp->hw = apple_dcp_hw_t8132_dcpext_v27;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_methods);
	dcp->s2r_dt_layout_ok = true;
	dcp->s2r_dt_layout = dcp_s2r_t8140;
	dcp->rtk = (struct apple_rtkit *)1;
	dcp->coproc_reg = (void __iomem *)ctx->coproc_regs;
	ctx->coproc_regs[APPLE_DCP_COPROC_CPU_CONTROL / sizeof(u32)] =
		APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->hdmi_hpd = (struct gpio_desc *)1;
	dcp->hdmi_hpd_irq = 42;
	dcp->hdmi_off_ready = true;
	dcp->connector = &ctx->connector;
	dcp->fixed_connector = &ctx->connector;
	dcp->ext_idle_initialized = true;
	dcp->ext_idle_state = DCP_EXT_IDLE_ON;
	dcp->ext_idle_power = DCP_EXT_POWER_ON;
	dcp->typec_work_enabled = true;

	spin_lock_init(&dcp->mode_state.lock);
	spin_lock_init(&dcp->hdr.lock);
	spin_lock_init(&dcp->v27_idle_lock);
	mutex_init(&dcp->hdmi_off_lock);
	mutex_init(&dcp->ext_idle_lock);
	mutex_init(&dcp->hpd_mutex);
	mutex_init(&dcp->dcpavserv.lock);
	mutex_init(&dcp->iomfb.lock);
	mutex_init(&dcp->s2r_prewarm_lock);
	INIT_LIST_HEAD(&dcp->iomfb.pending);
	INIT_WORK(&dcp->s2r_prewarm_work, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->s2r_prewarm_off_wq, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->dpms_ext_wq, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->ext_idle_wq, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->swap_watchdog_wq, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->hdmi_off_unplug_wq, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->peer_recall_wq, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->iomfb.edr_tick, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->v27_idle_cache_work, dcp_s2r_ext_hdmi_dpms_noop_work);
	init_waitqueue_head(&dcp->channels_idle_wq);
	init_completion(&dcp->typec_iomfb_hpd_ready);
	complete_all(&dcp->typec_iomfb_hpd_ready);
	platform_set_drvdata(&ctx->pdev, dcp);
	test->priv = ctx;

	kunit_activate_static_stub(test, _dcp_poweroff,
				   dcp_s2r_ext_hdmi_dpms_stub_poweroff);
	kunit_activate_static_stub(test, _dcp_poweron,
				   dcp_s2r_ext_hdmi_dpms_stub_poweron);
	kunit_activate_static_stub(test, dcp_fixed_hdmi_hpd_level,
				   dcp_s2r_ext_hdmi_dpms_stub_hpd);
	kunit_activate_static_stub(test, dcp_disable_typec_work_opts,
				   dcp_s2r_ext_hdmi_dpms_stub_disable_work);
	kunit_activate_static_stub(test, dcp_enable_typec_work,
				   dcp_s2r_ext_hdmi_dpms_stub_enable_work);
	kunit_activate_static_stub(test, dcp_s2r_hdmi_irq_disable,
				   dcp_s2r_ext_hdmi_dpms_stub_irq_disable);
	kunit_activate_static_stub(test, dcp_s2r_hdmi_irq_enable,
				   dcp_s2r_ext_hdmi_dpms_stub_irq_enable);
	kunit_activate_static_stub(test, dcp_s2r_hdmi_irq_unmask,
				   dcp_s2r_ext_hdmi_dpms_stub_irq_unmask);
	kunit_activate_static_stub(test, dcp_audio_dma_busy,
				   dcp_s2r_ext_hdmi_dpms_stub_audio_busy);
	kunit_activate_static_stub(test, dcp_s2r_pmc_preflight,
				   dcp_s2r_ext_hdmi_dpms_stub_pmc_preflight);
	kunit_activate_static_stub(test, dcp_s2r_ext_dptx_settle,
				   dcp_s2r_ext_hdmi_dpms_stub_dptx_settle);
	kunit_activate_static_stub(test, dcp_s2r_ext_disconnect,
				   dcp_s2r_ext_hdmi_dpms_stub_disconnect);
	kunit_activate_static_stub(test, dcp_s2r_ext_quiesce_endpoints_opts,
				   dcp_s2r_ext_hdmi_dpms_stub_quiesce);
	kunit_activate_static_stub(test, dcp_s2r_find_darts,
				   dcp_s2r_ext_hdmi_dpms_stub_find_darts);
	kunit_activate_static_stub(test, dcp_s2r_put_darts,
				   dcp_s2r_ext_hdmi_dpms_stub_put_darts);
	kunit_activate_static_stub(test, dcp_s2r_dart_power_dark,
				   dcp_s2r_ext_hdmi_dpms_stub_power_dark);
	kunit_activate_static_stub(test, dcp_s2r_500,
				   dcp_s2r_ext_hdmi_dpms_stub_500);
	kunit_activate_static_stub(test, dcp_s2r_ext_rtkit_sleep_stop,
				   dcp_s2r_ext_hdmi_dpms_stub_rtkit_stop);
	kunit_activate_static_stub(test, dcp_s2r_idle_undo,
				   dcp_s2r_ext_hdmi_dpms_stub_idle_undo);
	kunit_activate_static_stub(test, dcp_s2r_dart_display_streams,
				   dcp_s2r_ext_hdmi_dpms_stub_streams);
	kunit_activate_static_stub(test, dcp_s2r_dart_gapf_ready,
				   dcp_s2r_ext_hdmi_dpms_stub_gapf_ready);
	kunit_activate_static_stub(test, dcp_s2r_ext_domains_off,
				   dcp_s2r_ext_hdmi_dpms_stub_domains_off);
	kunit_activate_static_stub(test, dcp_s2r_ext_domains_on,
				   dcp_s2r_ext_hdmi_dpms_stub_domains_on);
	kunit_activate_static_stub(test, dcp_s2r_ext_rtkit_wake,
				   dcp_s2r_ext_hdmi_dpms_stub_rtkit_wake);
	kunit_activate_static_stub(test, dcp_ext_dpms_reinit_hdmi,
				   dcp_s2r_ext_hdmi_dpms_stub_reinit_hdmi);
	kunit_activate_static_stub(test, dcp_dptx_connect,
				   dcp_s2r_ext_hdmi_dpms_stub_dptx_connect);
	kunit_activate_static_stub(test, dcp_wait_hdmi_hpd_ready,
				   dcp_s2r_ext_hdmi_dpms_stub_wait_hpd);
	kunit_activate_static_stub(test, dcp_hdmi_wake_hpd_delay,
				   dcp_s2r_ext_hdmi_dpms_stub_wake_hpd_delay);
	kunit_activate_static_stub(test, dcp_queue_hotplug_refresh,
				   dcp_s2r_ext_hdmi_dpms_stub_refresh_hotplug);
	kunit_activate_static_stub(test, disconnected_hpd_event,
				   dcp_s2r_ext_hdmi_dpms_stub_disconnected);

	return ctx;
}

/*
 * Connected fixed-HDMI external DCP (e.g. J773g T8132 fw 27.2): DPMS off must
 * stop the firmware and lower display domains without flushing hotplug_wq under
 * mode_config.mutex; DPMS on must warm-restart, reinit HDMI, reconnect DPTX,
 * wait for IOMFB hotplug readiness, re-enable HPD IRQ, and power on IOMFB.
 */
static void dcp_s2r_ext_hdmi_dpms_power_down_and_wake(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	dcp_poweroff(&ctx->pdev);

	KUNIT_EXPECT_EQ(test, ctx->poweroff_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->disable_work_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->irq_disable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_EQ(test, ctx->dptx_settle_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->disconnect_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->quiesce_calls, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->last_quiesce_flush_hotplug);
	KUNIT_EXPECT_EQ(test, ctx->disp_dart_dark_on, 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcp_dart_dark_on, 1U);
	KUNIT_EXPECT_EQ(test, ctx->a500_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->streams_off_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->domains_off_calls, 1U);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->hdmi_dpms_disconnected));
	KUNIT_EXPECT_FALSE(test, dcp->s2r_domains_up);
	KUNIT_EXPECT_TRUE(test, dcp->ext_idle_domains_off);
	KUNIT_EXPECT_EQ(test, dcp->ext_idle_power, DCP_EXT_POWER_OFF);
	KUNIT_EXPECT_TRUE(test, dcp->iomfb.presentation_paused);
	KUNIT_EXPECT_FALSE(test, completion_done(&dcp->typec_iomfb_hpd_ready));

	dcp->dcpavserv.edid_failures = DCPAVSERV_EDID_RETRIES;
	KUNIT_ASSERT_EQ(test, dcp_poweron(&ctx->pdev), 0);

	KUNIT_EXPECT_EQ(test, ctx->domains_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->disp_dart_dark_off, 1U);
	KUNIT_EXPECT_EQ(test, ctx->streams_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_wake_cycled_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->enable_work_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->reinit_hdmi_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->wake_hpd_delay_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->dptx_connect_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->dptx_connect_saw_poweron_hpd);
	KUNIT_EXPECT_EQ(test, ctx->wait_hpd_ready_calls, 1U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->typec_poweron_hpd));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->connector.edid_invalidation_pending));
	KUNIT_EXPECT_EQ(test, dcp->dcpavserv.edid_failures, 0U);
	KUNIT_EXPECT_EQ(test, ctx->refresh_hotplug_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->irq_enable_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_EQ(test, ctx->poweron_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->hdmi_dpms_disconnected));
	KUNIT_EXPECT_FALSE(test, dcp->iomfb.presentation_paused);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
}

/*
 * Transient low-HPD blink on wake: a display or converter that drops HPD for
 * about a second around standby or power-up must not report an unplug when HPD
 * rises within DCP_HDMI_OFF_UNPLUG_MS; it must reconnect cleanly and refresh
 * the connector metadata.
 */
static void dcp_s2r_ext_hdmi_dpms_transient_low_hpd_on_wake(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	dcp_poweroff(&ctx->pdev);
	KUNIT_ASSERT_TRUE(test, dcp->dpms_powered_off);

	ctx->hpd_reads = 0;
	ctx->hpd_low_reads = 20;
	ctx->hpd_after_low = 1;
	KUNIT_ASSERT_EQ(test, dcp_poweron(&ctx->pdev), 0);

	KUNIT_EXPECT_EQ(test, ctx->disconnected_hpd_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->wake_hpd_waited_ms, 20U * DCP_HDMI_WAKE_HPD_POLL_MS);
	KUNIT_EXPECT_EQ(test, ctx->hpd_reads, 21U);
	KUNIT_EXPECT_EQ(test, ctx->dptx_connect_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->dptx_connect_saw_poweron_hpd);
	KUNIT_EXPECT_EQ(test, ctx->wait_hpd_ready_calls, 1U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->typec_poweron_hpd));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->connector.edid_invalidation_pending));
	KUNIT_EXPECT_EQ(test, ctx->refresh_hotplug_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->irq_enable_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_EQ(test, ctx->poweron_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->hdmi_dpms_disconnected));
}

/*
 * HDMI unplugged while DPMS-powered-off: DPMS on must wake the firmware, wait
 * through DCP_HDMI_OFF_UNPLUG_MS with HPD staying low, report
 * disconnected_hpd_event(), re-enable HPD IRQ, skip DPTX connect, and still
 * power on IOMFB so the active CRTC is never left on an unpowered pipe. A
 * subsequent CRTC power-off balances _dcp_poweroff(), while a crash during the
 * wake HPD wait still aborts before _dcp_poweron().
 */
static void dcp_s2r_ext_hdmi_dpms_unplugged_on_wake(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	WRITE_ONCE(dcp->ext272_pipe_off, true);
	dcp_poweroff(&ctx->pdev);
	KUNIT_ASSERT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, ctx->pipe_powered);

	ctx->hpd_level = 0;
	KUNIT_ASSERT_EQ(test, dcp_poweron(&ctx->pdev), 0);

	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->hdmi_dpms_disconnected));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->ext272_pipe_off));
	KUNIT_EXPECT_FALSE(test, dcp_external_pipe_off(&ctx->pdev));
	KUNIT_EXPECT_EQ(test, ctx->wake_hpd_waited_ms,
			(unsigned int)DCP_HDMI_OFF_UNPLUG_MS);
	KUNIT_EXPECT_EQ(test, ctx->disconnected_hpd_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->refresh_hotplug_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->irq_enable_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_EQ(test, ctx->dptx_connect_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->poweron_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->pipe_powered);

	/* Userspace disabling the CRTC after unplug balances _dcp_poweroff(). */
	dcp_poweroff(&ctx->pdev);
	KUNIT_EXPECT_EQ(test, ctx->poweroff_calls, 2U);
	KUNIT_EXPECT_FALSE(test, ctx->pipe_powered);
	KUNIT_EXPECT_EQ(test, ctx->disconnected_hpd_calls, 2U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);

	/* A crash latched during the wake HPD poll must still skip _dcp_poweron(). */
	ctx->hpd_level = 1;
	KUNIT_ASSERT_EQ(test, dcp_poweron(&ctx->pdev), 0);
	KUNIT_EXPECT_TRUE(test, ctx->pipe_powered);
	dcp_poweroff(&ctx->pdev);
	KUNIT_ASSERT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, ctx->pipe_powered);

	ctx->hpd_level = 0;
	ctx->crash_on_hpd_delay = true;
	KUNIT_EXPECT_EQ(test, dcp_poweron(&ctx->pdev), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->disconnected_hpd_calls, 2U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
	KUNIT_EXPECT_EQ(test, ctx->poweron_calls, 2U);
	KUNIT_EXPECT_FALSE(test, ctx->pipe_powered);
}

struct dcp_s2r_hdmi_relink_fixture {
	struct drm_device drm;
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	struct drm_encoder encoder;
	struct drm_framebuffer fb;
	struct drm_display_mode *mode;
	unsigned int enable_calls;
	unsigned int relink_enables;
	bool relink_saw_active_changed;
	bool relink_called_poweron;
	bool relink_modeset_saw_pipe_powered;
};

static struct dcp_s2r_hdmi_relink_fixture *
to_dcp_s2r_hdmi_relink(struct drm_device *drm)
{
	return container_of(drm, struct dcp_s2r_hdmi_relink_fixture, drm);
}

static enum drm_connector_status
dcp_s2r_hdmi_relink_detect(struct drm_connector *connector, bool force)
{
	return dcp_connector_connected(to_apple_connector(connector)) ?
	       connector_status_connected : connector_status_disconnected;
}

static int dcp_s2r_hdmi_relink_get_modes(struct drm_connector *connector)
{
	return 0;
}

/*
 * Mirrors apple_crtc_atomic_enable(): dcp_poweron() only runs on active_changed,
 * route start, or dcp_external_pipe_off(). A connectors_changed relink from
 * dcp_hotplug() skips dcp_poweron() and relies on IOMFB already being powered.
 */
static void dcp_s2r_hdmi_relink_crtc_enable(struct drm_crtc *crtc,
					    struct drm_atomic_commit *commit)
{
	struct dcp_s2r_hdmi_relink_fixture *fix = to_dcp_s2r_hdmi_relink(crtc->dev);
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = fix->ctx;
	struct apple_dcp *dcp = ctx->dcp;
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(commit, crtc);
	bool needs_poweron = crtc_state->active &&
			     (crtc_state->active_changed ||
			      dcp_crtc_needs_route_start(dcp) ||
			      dcp_external_pipe_off(&ctx->pdev));

	fix->enable_calls++;
	if (!crtc_state->active_changed && crtc_state->connectors_changed) {
		fix->relink_enables++;
		fix->relink_saw_active_changed = crtc_state->active_changed;
		fix->relink_called_poweron = needs_poweron;
	}
	if (needs_poweron)
		dcp_poweron(&ctx->pdev);
	if (crtc_state->active && READ_ONCE(ctx->connector.connected)) {
		if (!crtc_state->active_changed && crtc_state->connectors_changed)
			fix->relink_modeset_saw_pipe_powered = ctx->pipe_powered;
		/* Firmware swallows modesets/swaps when IOMFB was left powered off. */
		if (ctx->pipe_powered) {
			dcp_mode_begin(&dcp->mode_state);
			dcp_mode_finish(&dcp->mode_state, true, &ctx->connector.connected);
		}
	}
}

static void dcp_s2r_hdmi_relink_crtc_disable(struct drm_crtc *crtc,
					     struct drm_atomic_commit *commit)
{
	struct dcp_s2r_hdmi_relink_fixture *fix = to_dcp_s2r_hdmi_relink(crtc->dev);
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = fix->ctx;
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(commit, crtc);

	if (crtc_state->active)
		return;
	dcp_mode_invalidate(&ctx->dcp->mode_state);
	dcp_poweroff(&ctx->pdev);
}

static const struct drm_crtc_funcs dcp_s2r_hdmi_relink_crtc_funcs = {
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

static const struct drm_crtc_helper_funcs dcp_s2r_hdmi_relink_crtc_helpers = {
	.atomic_enable = dcp_s2r_hdmi_relink_crtc_enable,
	.atomic_disable = dcp_s2r_hdmi_relink_crtc_disable,
};

static void dcp_s2r_hdmi_relink_plane_update(struct drm_plane *plane,
					     struct drm_atomic_commit *commit)
{
}

static const struct drm_plane_helper_funcs dcp_s2r_hdmi_relink_plane_helpers = {
	.atomic_update = dcp_s2r_hdmi_relink_plane_update,
};

static const struct drm_connector_funcs dcp_s2r_hdmi_relink_connector_funcs = {
	.detect = dcp_s2r_hdmi_relink_detect,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_connector_helper_funcs dcp_s2r_hdmi_relink_connector_helpers = {
	.get_modes = dcp_s2r_hdmi_relink_get_modes,
};

static void dcp_s2r_hdmi_relink_fb_destroy(struct drm_framebuffer *fb)
{
	drm_framebuffer_cleanup(fb);
}

static const struct drm_framebuffer_funcs dcp_s2r_hdmi_relink_fb_funcs = {
	.destroy = dcp_s2r_hdmi_relink_fb_destroy,
};

static void dcp_s2r_hdmi_relink_cleanup(void *data)
{
	struct dcp_s2r_hdmi_relink_fixture *fix = data;
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = fix->ctx;

	disable_delayed_work_sync(&ctx->dcp->hotplug_retrain_retry_wq);
	cancel_delayed_work_sync(&ctx->dcp->iomfb.timeout);
	cancel_work_sync(&ctx->dcp->vblank_wq);
	disable_work_sync(&ctx->connector.hotplug_wq);
	cancel_work_sync(&ctx->connector.bl_sync_wq);
	cancel_work_sync(&ctx->connector.bl_commit_wq);
	apple_connector_invalidate_edid(&ctx->connector);
	apple_connector_backlight_early_unregister(&ctx->connector);
	drm_atomic_helper_shutdown(&fix->drm);
	drm_framebuffer_put(&fix->fb);
}

static int dcp_s2r_hdmi_relink_commit(struct dcp_s2r_hdmi_relink_fixture *fix,
				      bool active, bool init)
{
	struct drm_connector_state *conn_state;
	struct drm_plane_state *plane_state;
	struct drm_modeset_acquire_ctx mctx;
	struct drm_crtc_state *crtc_state;
	struct drm_atomic_commit *commit;
	int ret;

	drm_modeset_acquire_init(&mctx, 0);
retry:
	commit = drm_atomic_commit_alloc(&fix->drm);
	if (!commit) {
		ret = -ENOMEM;
		goto out;
	}
	commit->acquire_ctx = &mctx;
	crtc_state = drm_atomic_get_crtc_state(commit, fix->crtc);
	if (IS_ERR(crtc_state)) {
		ret = PTR_ERR(crtc_state);
		goto put;
	}
	crtc_state->active = active;
	if (init) {
		conn_state = drm_atomic_get_connector_state(commit, &fix->ctx->connector.base);
		if (IS_ERR(conn_state)) {
			ret = PTR_ERR(conn_state);
			goto put;
		}
		plane_state = drm_atomic_get_plane_state(commit, fix->plane);
		if (IS_ERR(plane_state)) {
			ret = PTR_ERR(plane_state);
			goto put;
		}
		ret = drm_atomic_set_crtc_for_connector(conn_state, fix->crtc) ?:
		      drm_atomic_set_mode_for_crtc(crtc_state, fix->mode) ?:
		      drm_atomic_set_crtc_for_plane(plane_state, fix->crtc);
		if (ret)
			goto put;
		drm_atomic_set_fb_for_plane(plane_state, &fix->fb);
		plane_state->crtc_w = fix->mode->hdisplay;
		plane_state->crtc_h = fix->mode->vdisplay;
		plane_state->src_w = fix->mode->hdisplay << 16;
		plane_state->src_h = fix->mode->vdisplay << 16;
	}
	ret = drm_atomic_commit(commit);
put:
	drm_atomic_commit_put(commit);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&mctx);
		goto retry;
	}
out:
	drm_modeset_drop_locks(&mctx);
	drm_modeset_acquire_fini(&mctx);
	return ret;
}

/*
 * Delayed HPD rise after an unplugged HDMI DPMS wake: the CRTC goes active
 * while HPD stays low through DCP_HDMI_OFF_UNPLUG_MS, so when the display
 * raises HPD a moment later dcp_hotplug() takes dcp_external_commit_relink()
 * (connectors_changed without active_changed) and apple_crtc_atomic_enable()
 * does not call dcp_poweron() again. Verify IOMFB is already powered on when
 * that relink modeset runs.
 */
static void dcp_s2r_ext_hdmi_dpms_unplugged_wake_relink(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	struct dcp_s2r_hdmi_relink_fixture *fix;
	struct apple_crtc *apple_crtc;
	struct device *drm_dev;
	int ret;

	drm_dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drm_dev);
	fix = drm_kunit_helper_alloc_drm_device(test, drm_dev,
						struct dcp_s2r_hdmi_relink_fixture,
						drm, DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fix);
	fix->ctx = ctx;

	INIT_DELAYED_WORK(&dcp->hotplug_retrain_retry_wq, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_DELAYED_WORK(&dcp->iomfb.timeout, iomfb_queue_timeout);
	INIT_WORK(&dcp->vblank_wq, dcp_s2r_ext_hdmi_dpms_noop_work);
	INIT_WORK(&ctx->connector.hotplug_wq, dcp_hotplug);
	apple_connector_edid_init(&ctx->connector);
	apple_connector_backlight_init(&ctx->connector);
	apple_connector_set_pipeline(&ctx->connector, &ctx->pdev);
	dcp->nr_modes = 1;
	WRITE_ONCE(ctx->connector.connected, true);

	fix->plane = drm_kunit_helper_create_primary_plane(test, &fix->drm, NULL,
							   &dcp_s2r_hdmi_relink_plane_helpers,
							   NULL, 0, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fix->plane);
	apple_crtc = drmm_kzalloc(&fix->drm, sizeof(*apple_crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, apple_crtc);
	apple_crtc->dcp = &ctx->pdev;
	fix->crtc = &apple_crtc->base;
	ret = drmm_crtc_init_with_planes(&fix->drm, fix->crtc, fix->plane, NULL,
					 &dcp_s2r_hdmi_relink_crtc_funcs, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drm_crtc_helper_add(fix->crtc, &dcp_s2r_hdmi_relink_crtc_helpers);
	ret = drmm_encoder_init(&fix->drm, &fix->encoder, NULL, DRM_MODE_ENCODER_TMDS, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	fix->encoder.possible_crtcs = drm_crtc_mask(fix->crtc);
	ret = drmm_connector_init(&fix->drm, &ctx->connector.base,
				  &dcp_s2r_hdmi_relink_connector_funcs,
				  DRM_MODE_CONNECTOR_HDMIA, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drm_connector_helper_add(&ctx->connector.base, &dcp_s2r_hdmi_relink_connector_helpers);
	ctx->connector.base.polled = DRM_CONNECTOR_POLL_HPD;
	KUNIT_ASSERT_EQ(test, drm_connector_attach_encoder(&ctx->connector.base,
							   &fix->encoder), 0);
	drm_mode_config_reset(&fix->drm);
	dev_set_uevent_suppress(fix->drm.primary->kdev, true);

	fix->mode = drm_kunit_display_mode_from_cea_vic(test, &fix->drm, 16);
	KUNIT_ASSERT_NOT_NULL(test, fix->mode);
	fix->fb.dev = &fix->drm;
	fix->fb.format = drm_format_info(DRM_FORMAT_XRGB8888);
	fix->fb.width = fix->mode->hdisplay;
	fix->fb.height = fix->mode->vdisplay;
	fix->fb.pitches[0] = fix->mode->hdisplay * 4;
	fix->fb.modifier = DRM_FORMAT_MOD_LINEAR;
	KUNIT_ASSERT_EQ(test, drm_framebuffer_init(&fix->drm, &fix->fb,
						   &dcp_s2r_hdmi_relink_fb_funcs), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcp_s2r_hdmi_relink_cleanup,
							fix), 0);

	/* 1. Initial active scanout, then DPMS off powers the external DCP down. */
	KUNIT_ASSERT_EQ(test, dcp_s2r_hdmi_relink_commit(fix, true, true), 0);
	KUNIT_ASSERT_TRUE(test, fix->crtc->state->active);
	KUNIT_ASSERT_TRUE(test, ctx->pipe_powered);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(dcp->mode_state.valid));

	KUNIT_ASSERT_EQ(test, dcp_s2r_hdmi_relink_commit(fix, false, false), 0);
	KUNIT_ASSERT_FALSE(test, fix->crtc->state->active);
	KUNIT_ASSERT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_ASSERT_FALSE(test, ctx->pipe_powered);

	/* 2. Wake with HPD staying low: unplug reported, CRTC active, IOMFB powered on. */
	ctx->hpd_level = 0;
	KUNIT_ASSERT_EQ(test, dcp_s2r_hdmi_relink_commit(fix, true, false), 0);
	KUNIT_ASSERT_TRUE(test, fix->crtc->state->active);
	KUNIT_EXPECT_EQ(test, ctx->disconnected_hpd_calls, 1U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->connector.connected));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->mode_state.valid));
	KUNIT_EXPECT_EQ(test, ctx->poweron_calls, 2U);
	KUNIT_EXPECT_TRUE(test, ctx->pipe_powered);

	/* Unplug hotplug runs while desktop keeps the CRTC active. */
	dcp_hotplug(&ctx->connector.hotplug_wq);
	KUNIT_ASSERT_TRUE(test, fix->crtc->state->active);
	KUNIT_EXPECT_TRUE(test, ctx->pipe_powered);

	/* 3. Display raises HPD later: dcp_hotplug() relinks via connectors_changed. */
	ctx->hpd_level = 1;
	WRITE_ONCE(ctx->connector.connected, true);
	dcp_hotplug(&ctx->connector.hotplug_wq);

	KUNIT_EXPECT_EQ(test, fix->relink_enables, 1U);
	KUNIT_EXPECT_FALSE(test, fix->relink_saw_active_changed);
	KUNIT_EXPECT_FALSE(test, fix->relink_called_poweron);
	KUNIT_EXPECT_TRUE(test, fix->relink_modeset_saw_pipe_powered);
	KUNIT_EXPECT_EQ(test, ctx->poweron_calls, 2U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->mode_state.valid));
	KUNIT_EXPECT_EQ(test, ctx->connector.base.state->link_status,
			(u64)DRM_LINK_STATUS_GOOD);
}

/*
 * Active audio DMA suppresses external DPMS power-down; dcp_audio_dma_get()
 * while powered off wakes and pins audio while preserving hdmi_dpms_disconnected
 * for a later dcp_poweron(); fabric-locked dcp_ext_idle_wake() unmasks IRQ
 * directly without calling dcp_fabric_hdmi_resume().
 */
static void dcp_s2r_ext_hdmi_dpms_audio_and_fabric_wake(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	/* Active audio DMA suppresses power-off and unwinds cleanly. */
	ctx->audio_dma_busy = true;
	dcp_poweroff(&ctx->pdev);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_EQ(test, ctx->a500_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->domains_off_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->enable_work_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->irq_enable_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);

	/* Audio wake while DPMS-off wakes firmware and pins audio; CRTC wake still reconnects. */
	ctx->audio_dma_busy = false;
	dcp_poweroff(&ctx->pdev);
	KUNIT_ASSERT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(dcp->hdmi_dpms_disconnected));

	KUNIT_ASSERT_EQ(test, dcp_audio_dma_get(&ctx->dev), 0);
	KUNIT_EXPECT_EQ(test, dcp->ext_idle_audio_users, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->hdmi_dpms_disconnected));
	KUNIT_EXPECT_EQ(test, ctx->reinit_hdmi_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->irq_enable_calls, 2U);

	KUNIT_ASSERT_EQ(test, dcp_poweron(&ctx->pdev), 0);
	KUNIT_EXPECT_EQ(test, ctx->dptx_connect_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->wait_hpd_ready_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->poweron_calls, 1U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->hdmi_dpms_disconnected));
	dcp_audio_dma_put(&ctx->dev);
	KUNIT_EXPECT_EQ(test, dcp->ext_idle_audio_users, 0U);

	/* Direct dcp_ext_idle_wake() unmasks IRQ without taking dcp_typec_fabric_lock. */
	dcp_poweroff(&ctx->pdev);
	KUNIT_ASSERT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_ASSERT_EQ(test, dcp_ext_idle_wake(dcp), 0);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_EQ(test, ctx->irq_unmask_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->irq_enable_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->reinit_hdmi_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_hdmi_irq_disabled);
}

/*
 * Deep sleep (dcp_s2r_ext_suspend/resume) and s2idle (dcp_platform_suspend/resume)
 * must keep an already DPMS-powered-off fixed-HDMI DCP off without touching
 * powered-off DART registers, then let a later DPMS on wake cleanly.
 */
static void dcp_s2r_ext_hdmi_dpms_sleep_and_s2idle(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	unsigned int streams_off_before;

	dcp_poweroff(&ctx->pdev);
	KUNIT_ASSERT_TRUE(test, dcp->dpms_powered_off);
	streams_off_before = ctx->streams_off_calls;

	/* Deep sleep suspend/resume skips DART stream stop and preserves DPMS-off state. */
	KUNIT_ASSERT_EQ(test, dcp_s2r_ext_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_stopped);
	KUNIT_EXPECT_EQ(test, ctx->streams_off_calls, streams_off_before);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);

	KUNIT_ASSERT_EQ(test, dcp_s2r_resume(dcp), 0);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_stopped);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_dark_held);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_EQ(test, ctx->domains_on_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_wake_cycled_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_wake_sleep_calls, 0U);

	/* s2idle suspend/resume records s2r_dpms_s2idle and keeps firmware off. */
	KUNIT_ASSERT_EQ(test, dcp_platform_suspend(&ctx->dev), 0);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_dpms_s2idle);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);

	KUNIT_ASSERT_EQ(test, dcp_platform_resume(&ctx->dev), 0);
	KUNIT_EXPECT_FALSE(test, dcp->s2r_dpms_s2idle);
	KUNIT_EXPECT_TRUE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));

	/* Later DPMS on still wakes and reconnects cleanly. */
	KUNIT_ASSERT_EQ(test, dcp_poweron(&ctx->pdev), 0);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_EQ(test, ctx->domains_on_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->dptx_connect_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->poweron_calls, 1U);
}

/*
 * Failure unwinding: DPTX withdrawal failure and refused RTKit idle restore
 * workers/IRQ (and reconnect HDMI if withdrawn) without marking crashed;
 * DART stream stop failure after s2r_fw_down skips domain power-off and
 * latches crashed with workers/IRQ disabled.
 */
static void dcp_s2r_ext_hdmi_dpms_failure_unwind(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	/* DPTX withdrawal failure unwinds without calling dcp_dptx_connect(). */
	ctx->disconnect_ret = -ETIMEDOUT;
	dcp_poweroff(&ctx->pdev);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_EQ(test, ctx->enable_work_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->irq_enable_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->dptx_connect_calls, 0U);

	/* Refused RTKit idle with CPU running undoes idle, reopens DARTs, reconnects HDMI. */
	ctx->disconnect_ret = 0;
	ctx->rtkit_stop_ret = -ETIMEDOUT;
	dcp_poweroff(&ctx->pdev);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_FALSE(test, dcp->iomfb.presentation_paused);
	KUNIT_EXPECT_EQ(test, ctx->idle_undo_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcp_dart_dark_off, 1U);
	KUNIT_EXPECT_EQ(test, ctx->disp_dart_dark_off, 1U);
	KUNIT_EXPECT_EQ(test, ctx->dptx_connect_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->enable_work_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->irq_enable_calls, 2U);

	/* DART stream stop failure after s2r_fw_down never lowers domains and latches crashed. */
	ctx->rtkit_stop_ret = 0;
	ctx->streams_off_ret = -ETIMEDOUT;
	dcp_poweroff(&ctx->pdev);
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->s2r_fw_down));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_EQ(test, ctx->domains_off_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->disp_dart_dark_off, 2U);
	KUNIT_EXPECT_EQ(test, ctx->enable_work_calls, 2U);
	KUNIT_EXPECT_TRUE(test, dcp->s2r_hdmi_irq_disabled);
}

/* Non-eligible outputs (Type-C, active borrow, missing power prop, yielded HDMI) stay untouched. */
static void dcp_s2r_ext_hdmi_dpms_non_eligible(struct kunit *test)
{
	struct dcp_s2r_ext_hdmi_dpms_ctx *ctx = dcp_s2r_ext_hdmi_dpms_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_EXPECT_TRUE(test, dcp_ext_hdmi_dpms_capable(dcp));

	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	KUNIT_EXPECT_FALSE(test, dcp_ext_hdmi_dpms_capable(dcp));
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;

	dcp->active_typec_route = (struct apple_dcp_typec_route *)1;
	KUNIT_EXPECT_FALSE(test, dcp_ext_hdmi_dpms_capable(dcp));
	dcp->active_typec_route = NULL;

	ctx->node.properties = NULL;
	KUNIT_EXPECT_FALSE(test, dcp_ext_hdmi_dpms_capable(dcp));
	ctx->node.properties = &ctx->power_prop;

	WRITE_ONCE(dcp->hdmi_yielded, true);
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_EQ(test, ctx->disable_work_calls, 0U);
	WRITE_ONCE(dcp->hdmi_yielded, false);

	WRITE_ONCE(dcp->peer_reserved, dcp);
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_EQ(test, ctx->disable_work_calls, 0U);
	WRITE_ONCE(dcp->peer_reserved, NULL);

	WRITE_ONCE(dcp->peer_owner, dcp);
	KUNIT_EXPECT_FALSE(test, dcp_dpms_power_off(dcp));
	KUNIT_EXPECT_FALSE(test, dcp->dpms_powered_off);
	KUNIT_EXPECT_EQ(test, ctx->disable_work_calls, 0U);
	WRITE_ONCE(dcp->peer_owner, NULL);
}

static struct kunit_case dcp_s2r_cases[] = {
	KUNIT_CASE(dcp_s2r_ext_hdmi_dpms_power_down_and_wake),
	KUNIT_CASE(dcp_s2r_ext_hdmi_dpms_transient_low_hpd_on_wake),
	KUNIT_CASE(dcp_s2r_ext_hdmi_dpms_unplugged_on_wake),
	KUNIT_CASE(dcp_s2r_ext_hdmi_dpms_unplugged_wake_relink),
	KUNIT_CASE(dcp_s2r_ext_hdmi_dpms_audio_and_fabric_wake),
	KUNIT_CASE(dcp_s2r_ext_hdmi_dpms_sleep_and_s2idle),
	KUNIT_CASE(dcp_s2r_ext_hdmi_dpms_failure_unwind),
	KUNIT_CASE(dcp_s2r_ext_hdmi_dpms_non_eligible),
	KUNIT_CASE(dcp_s2r_t6020_gated_by_sleep_tested),
	KUNIT_CASE(dcp_s2r_south_pmgr_layout),
	KUNIT_CASE(dcp_s2r_t6000_dcpext_sleep_13_5),
	KUNIT_CASE(dcp_s2r_t6000_layout),
	KUNIT_CASE(dcp_s2r_pipe_off_since_start),
	KUNIT_CASE(dcp_s2r_t8103_13_5_layout),
	KUNIT_CASE(dcp_s2r_t8112_13_5_layout),
	KUNIT_CASE(dcp_s2r_t8103_13_5_resume_order),
	KUNIT_CASE(dcp_s2r_t8103_13_5_resume_dart_fail),
	KUNIT_CASE(dcp_s2r_t8103_13_5_suspend_missing_dcp_dart),
	KUNIT_CASE(dcp_s2r_t8103_13_5_resume_missing_dcp_dart),
	KUNIT_CASE(dcp_s2r_t8103_13_5_dpms_capable),
	KUNIT_CASE(dcp_s2r_t8103_13_5_dpms_off_on_order),
	KUNIT_CASE(dcp_s2r_t8103_13_5_dpms_off_unwind),
	KUNIT_CASE(dcp_s2r_t8103_13_5_dpms_on_wake_fail),
#ifdef CONFIG_PM_SLEEP
	KUNIT_CASE(dcp_s2r_t8103_13_5_dpms_sleep_guards),
#endif
	KUNIT_CASE(dcp_s2r_t8103_13_5_dpms_unbind),
	KUNIT_CASE(dcp_s2r_t8103_dcpext_wake_order),
	KUNIT_CASE(dcp_s2r_t8140_dcpext_wake_order),
	KUNIT_CASE(dcp_s2r_t8103_warm_restart_wake_order),
	KUNIT_CASE(dcp_s2r_t8142_dcpext_wake_resets_opaque_x),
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
	KUNIT_CASE(dcp_s2r_remove_unregisters_pm_notifiers),
#ifdef CONFIG_HIBERNATION
	KUNIT_CASE(dcp_hib_restore_prepare_pm_notify),
	KUNIT_CASE(dcp_hib_t8103_13_5_can_restart_and_freeze),
	KUNIT_CASE(dcp_hib_t8112_13_5_can_restart_and_freeze),
	KUNIT_CASE(dcp_hib_release_memdescs_unmaps_piodma),
#endif
	{}
};

static struct kunit_suite dcp_s2r_suite = {
	.name = "apple-dcp-s2r",
	.test_cases = dcp_s2r_cases,
};

kunit_test_suite(dcp_s2r_suite);
