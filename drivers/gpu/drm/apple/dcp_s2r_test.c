// SPDX-License-Identifier: GPL-2.0-only
/* Included by dcp.c to verify DART wake ordering on s2r_disp_dart_with_dcp pipelines. */
#include <kunit/static_stub.h>
#include <kunit/test.h>

enum dcp_s2r_test_op {
	DCP_S2R_TEST_GAPF = 1,
	DCP_S2R_TEST_EXT_DOMAINS_ON,
	DCP_S2R_TEST_DOMAINS_ON,
	DCP_S2R_TEST_POWER_DARK_OFF,
	DCP_S2R_TEST_DCP_STREAMS_ON,
	DCP_S2R_TEST_DISP_STREAMS_ON,
	DCP_S2R_TEST_EXT_RTKIT_CYCLED,
	DCP_S2R_TEST_EXT_RTKIT_SLEEP,
	DCP_S2R_TEST_WARM_RTKIT_BOOT,
	DCP_S2R_TEST_EXT_WITHDRAW_DPTX,
};

struct dcp_s2r_test_ctx {
	struct apple_dcp *dcp;
	struct device dev;
	struct device dcp_dart;
	struct device disp_dart;
	struct device_node node;
	enum dcp_s2r_test_op ops[8];
	u32 dcp_streams;
	u32 disp_streams;
	unsigned int nops;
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
	return 0;
}

static int dcp_s2r_test_domains_on(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_s2r_test_ctx *ctx = dcp_s2r_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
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
	return 0;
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

	KUNIT_ASSERT_EQ(test, dcp_s2r_warm_restart(ctx->dcp), 0);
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

/*
 * T6020 internal and external DCP S2R layouts stay off on boards whose
 * apple,t6020-sleep node lacks apple,sleep-tested (e.g. J416s, J474s, T6021,
 * T6022) and on non-v27 firmware; they enable automatically on firmware 27.x
 * once the board marks apple,t6020-sleep with apple,sleep-tested (J414s).
 */
static void dcp_s2r_t6020_gated_by_sleep_tested(struct kunit *test)
{
	static const char compat[] = "apple,t6020-dcpext";
	struct property props[] = {
		{ .name = "apple,display-power", .next = &props[1] },
		{ .name = "compatible", .length = sizeof(compat),
		  .value = (void *)compat },
	};
	struct device_node node = {
		.name = "dcpext",
		.full_name = "dcpext",
		.properties = props,
	};
	struct device dev = {
		.init_name = "dcp-s2r-t6020-gate-test",
		.of_node = &node,
	};
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = &dev;
	dcp->hw = apple_dcp_hw_t6020_dcpext;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_methods);
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;

	/* Untested T6020 board on fw 27.2: internal, external S2R and ext-idle stay off. */
	kunit_activate_static_stub(test, dcp_s2r_sleep_tested, dcp_s2r_test_sleep_tested_false);
	KUNIT_EXPECT_FALSE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t6020,
							       DCP_FIRMWARE_V_27_0));
	KUNIT_EXPECT_FALSE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t6020_dcpext,
							       DCP_FIRMWARE_V_27_0));
	KUNIT_EXPECT_FALSE(test, dcp_s2r_ext_capable(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_ext_idle_capable(dcp));

	/* Board with apple,sleep-tested on apple,t6020-sleep (J414s): enabled on fw 27.x. */
	kunit_activate_static_stub(test, dcp_s2r_sleep_tested, dcp_s2r_test_sleep_tested_true);
	KUNIT_EXPECT_TRUE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t6020,
							      DCP_FIRMWARE_V_27_0));
	KUNIT_EXPECT_TRUE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t6020_dcpext,
							      DCP_FIRMWARE_V_27_0));
	KUNIT_EXPECT_TRUE(test, dcp_s2r_ext_capable(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_ext_idle_capable(dcp));

	/* Even on a sleep-tested board, v27-only layouts stay off on 26.x / 13.5 firmware. */
	KUNIT_EXPECT_FALSE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t6020,
							       DCP_FIRMWARE_H17P));
	KUNIT_EXPECT_FALSE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t6020,
							       DCP_FIRMWARE_V_13_5));

	/* T8142 (already sleep-tested on J813/J815) stays v27-only without the T6020 DT gate. */
	kunit_activate_static_stub(test, dcp_s2r_sleep_tested, dcp_s2r_test_sleep_tested_false);
	KUNIT_EXPECT_TRUE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t8142,
							      DCP_FIRMWARE_V_27_0));
	KUNIT_EXPECT_TRUE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t8142_dcpext,
							      DCP_FIRMWARE_V_27_0));
	KUNIT_EXPECT_FALSE(test, dcp_s2r_static_layout_allowed(&apple_dcp_hw_t8142,
							       DCP_FIRMWARE_H17P));
}

static struct kunit_case dcp_s2r_cases[] = {
	KUNIT_CASE(dcp_s2r_t8103_dcpext_wake_order),
	KUNIT_CASE(dcp_s2r_t8140_dcpext_wake_order),
	KUNIT_CASE(dcp_s2r_t8103_warm_restart_wake_order),
	KUNIT_CASE(dcp_s2r_t8142_dcpext_stop_rearms_hpd_ready),
	KUNIT_CASE(dcp_s2r_t8140_retained_ext_stop_unchanged),
	KUNIT_CASE(dcp_s2r_t6020_gated_by_sleep_tested),
	{}
};

static struct kunit_suite dcp_s2r_suite = {
	.name = "apple-dcp-s2r",
	.test_cases = dcp_s2r_cases,
};

kunit_test_suite(dcp_s2r_suite);
