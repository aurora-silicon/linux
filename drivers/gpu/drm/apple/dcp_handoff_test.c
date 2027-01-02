// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by dcp.c: the boot loader handoff state the driver reads before
 * it starts a display coprocessor. dcp_external_is_idle() runs on a fake
 * coprocessor register window; dcp_boot_show_notch(), which boot_show_notch()
 * applies to /chosen, on nodes of the test's own. Nothing here reads or
 * writes the device tree, so the suite is safe next to a probing display.
 */
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/of.h>

#include "dcp-lifecycle.h"

#define DCP_HANDOFF_COPROC_SIZE	(APPLE_DCP_COPROC_CPU_STATUS + sizeof(u32))

static struct apple_dcp *dcp_handoff_coproc(struct kunit *test, u32 control, u32 status)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	void *regs = kunit_kzalloc(test, DCP_HANDOFF_COPROC_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	*(u32 *)(regs + APPLE_DCP_COPROC_CPU_CONTROL) = control;
	*(u32 *)(regs + APPLE_DCP_COPROC_CPU_STATUS) = status;
	dcp->coproc_reg = (void __iomem __force *)regs;
	return dcp;
}

static void dcp_handoff_external_idle(struct kunit *test)
{
	const u32 run = APPLE_DCP_COPROC_CPU_CONTROL_RUN;
	const u32 stopped = APPLE_DCP_COPROC_CPU_STATUS_STOPPED;
	const u32 idle = APPLE_DCP_COPROC_CPU_STATUS_IDLE;
	const u32 others = ~(u32)APPLE_DCP_COPROC_CPU_STATUS_RUNNING;
	unsigned int bits;

	/* Inherited idle: the CPU enabled, and stopped and idle in its status. */
	KUNIT_EXPECT_TRUE(test, dcp_external_is_idle(dcp_handoff_coproc(test, run,
									  stopped | idle)));

	/* Every other combination of the three bits is not. */
	for (bits = 0; bits < 7; bits++) {
		u32 control = bits & 1 ? run : 0;
		u32 status = (bits & 2 ? stopped : 0) | (bits & 4 ? idle : 0);

		KUNIT_EXPECT_FALSE_MSG(test,
				       dcp_external_is_idle(dcp_handoff_coproc(test, control,
									       status)),
				       "control %#x status %#x", control, status);
	}

	/*
	 * Other bits in either register do not change the answer. RUNNING is
	 * left out of them: whether the idle check should refuse it next to
	 * STOPPED and IDLE is not this test's to pin.
	 */
	KUNIT_EXPECT_TRUE(test, dcp_external_is_idle(dcp_handoff_coproc(test, ~0u, others)));
	KUNIT_EXPECT_FALSE(test, dcp_external_is_idle(dcp_handoff_coproc(test, ~run, others)));
	KUNIT_EXPECT_FALSE(test, dcp_external_is_idle(dcp_handoff_coproc(test, ~0u,
									   others & ~idle)));
	KUNIT_EXPECT_FALSE(test, dcp_external_is_idle(dcp_handoff_coproc(test, ~0u,
									   others & ~stopped)));
}

/*
 * dcp_boot_show_notch() on a node of the test's own, never part of the
 * device tree, with asahi,show-notch holding @length bytes at @value.
 */
static bool dcp_handoff_notch(const void *value, int length)
{
	struct property prop = {
		.name = "asahi,show-notch",
		.length = length,
		.value = (void *)value,
	};
	struct device_node chosen = { .properties = &prop };

	return dcp_boot_show_notch(&chosen);
}

#define dcp_handoff_notch_string(s)	dcp_handoff_notch(s, sizeof(s))

static void dcp_handoff_boot_notch(struct kunit *test)
{
	static const char unterminated[] = { '1' };
	static const __be32 cell = cpu_to_be32(1);
	struct property other = {
		.name = "bootargs",
		.length = sizeof("1"),
		.value = "1",
	};
	struct device_node chosen = {};

	/* Absent, or no /chosen at all: the notch rows stay out of the mode. */
	KUNIT_EXPECT_FALSE(test, dcp_boot_show_notch(NULL));
	KUNIT_EXPECT_FALSE(test, dcp_boot_show_notch(&chosen));
	chosen.properties = &other;
	KUNIT_EXPECT_FALSE(test, dcp_boot_show_notch(&chosen));
	/* Only the string "1" the boot loader writes shows the notch. */
	KUNIT_EXPECT_TRUE(test, dcp_handoff_notch_string("1"));
	KUNIT_EXPECT_FALSE(test, dcp_handoff_notch_string("0"));
	KUNIT_EXPECT_FALSE(test, dcp_handoff_notch_string(""));
	KUNIT_EXPECT_FALSE(test, dcp_handoff_notch_string("10"));
	KUNIT_EXPECT_FALSE(test, dcp_handoff_notch_string("yes"));
	/* A cell, an empty property or an unterminated "1" is not that string. */
	KUNIT_EXPECT_FALSE(test, dcp_handoff_notch(&cell, sizeof(cell)));
	KUNIT_EXPECT_FALSE(test, dcp_handoff_notch(NULL, 0));
	KUNIT_EXPECT_FALSE(test, dcp_handoff_notch(unterminated, sizeof(unterminated)));
}

/* aura's aurora,show-notch; asahi,show-notch only when it is absent. */
static void dcp_handoff_boot_notch_names(struct kunit *test)
{
	struct property legacy = {
		.name = "asahi,show-notch",
		.length = sizeof("1"),
		.value = "1",
	};
	struct property renamed = {
		.name = "aurora,show-notch",
		.length = sizeof("1"),
		.value = "1",
	};
	struct device_node chosen = { .properties = &renamed };

	KUNIT_EXPECT_TRUE(test, dcp_boot_show_notch(&chosen));
	/* Both present: the aurora, value wins. */
	renamed.next = &legacy;
	renamed.value = "0";
	KUNIT_EXPECT_FALSE(test, dcp_boot_show_notch(&chosen));
	/* Empty, NUL-only, or unterminated aurora, falls back to asahi,. */
	renamed.value = "";
	renamed.length = 0;
	KUNIT_EXPECT_TRUE(test, dcp_boot_show_notch(&chosen));
	renamed.length = 1;
	KUNIT_EXPECT_TRUE(test, dcp_boot_show_notch(&chosen));
	renamed.value = "0";
	renamed.length = 1;
	KUNIT_EXPECT_TRUE(test, dcp_boot_show_notch(&chosen));
}

static void dcp_handoff_live_rtkit_buf_valid(struct kunit *test)
{
	/* Firmware-placed (is_mapped == 1) uses RTKit's 4 KiB granularity. */
	KUNIT_EXPECT_TRUE(test, dcp_rtkit_live_buf_valid(1, 0x276000, SZ_64K, 1));
	KUNIT_EXPECT_TRUE(test, dcp_rtkit_live_buf_valid(8, 0x277000, SZ_4K, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(1, 0x276800, SZ_64K, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(1, 0x276000, 0x800, 1));

	/* A firmware-placed OSLog buffer gives its size in bytes (T6050 dcpext). */
	KUNIT_EXPECT_TRUE(test, dcp_rtkit_live_buf_valid(8, 0x100039b4000ULL, 0x5ff8, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(8, 0x100039b4800ULL, 0x5ff8, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(2, 0x100039b4000ULL, 0x5ff8, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(8, 0x100039b4000ULL, 0x5ff8, 0));

	/* Loader-allocated (is_mapped == 0) must be host page-aligned. */
	KUNIT_EXPECT_TRUE(test, dcp_rtkit_live_buf_valid(2, 0xf10004000ULL, PAGE_SIZE, 0));
	KUNIT_EXPECT_TRUE(test, dcp_rtkit_live_buf_valid(4, 0xf10000000ULL, PAGE_SIZE, 0));
	if (PAGE_SIZE > SZ_4K) {
		KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(2, 0xf10001000ULL, PAGE_SIZE, 0));
		KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(2, 0xf10004000ULL, SZ_4K, 0));
	}

	/* Endpoint, flag, size and wraparound bounds. */
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(0, 0x276000, SZ_64K, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(3, 0x276000, SZ_64K, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(1, 0x276000, SZ_64K, 2));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(1, 0x276000, 0, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(1, 0x276000, SZ_16M + SZ_4K, 1));
	KUNIT_EXPECT_FALSE(test, dcp_rtkit_live_buf_valid(1, U64_MAX - SZ_4K + 1, SZ_4K, 1));
}

/*
 * Where dcp_start() releases a display handed over running: right after
 * iomfb_start_rtkit() on a Type-C output, deferred until IOMFB is active
 * (dcp_enable_dp2hdmi_hpd()) on a fixed port.
 */
static void dcp_handoff_adopted_release_order(struct kunit *test)
{
	struct apple_dcp_typec_route route = {};
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);

	/* A USB-C connector (T8103 dcpext): right after iomfb_start_rtkit(). */
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	KUNIT_EXPECT_TRUE(test, dcp_adopted_release_after_iomfb(dcp));

	/* A fixed HDMI or DP port wired to the DPTX PHY: deferred until active. */
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	KUNIT_EXPECT_FALSE(test, dcp_adopted_release_after_iomfb(dcp));
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_DisplayPort;
	KUNIT_EXPECT_FALSE(test, dcp_adopted_release_after_iomfb(dcp));
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_Unknown;
	KUNIT_EXPECT_FALSE(test, dcp_adopted_release_after_iomfb(dcp));

	/* A hybrid whose Type-C route is already bound: right after iomfb_start_rtkit(). */
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->active_typec_route = &route;
	KUNIT_EXPECT_TRUE(test, dcp_adopted_release_after_iomfb(dcp));
}

struct dcp_handoff_scanout_ctx {
	unsigned int retired_calls;
	unsigned int release_calls;
	unsigned int poweroff_calls;
	unsigned int connect_calls;
	int release_ret;
	int hpd_level;
};

static struct dcp_handoff_scanout_ctx *dcp_handoff_scanout_cur;

static void dcp_handoff_notify_retired_stub(struct apple_dcp *dcp)
{
	dcp_handoff_scanout_cur->retired_calls++;
}

static int dcp_handoff_release_dptx_stub(struct apple_dcp *dcp)
{
	dcp_handoff_scanout_cur->release_calls++;
	return dcp_handoff_scanout_cur->release_ret;
}

static int dcp_handoff_hdmi_hpd_stub(struct apple_dcp *dcp)
{
	return dcp_handoff_scanout_cur->hpd_level;
}

static bool dcp_handoff_poweroff_stub(struct apple_dcp *dcp, bool pipe_unplugged)
{
	dcp_handoff_scanout_cur->poweroff_calls++;
	return false;
}

static int dcp_handoff_dptx_connect_stub(struct apple_dcp *dcp, u32 port)
{
	dcp_handoff_scanout_cur->connect_calls++;
	return 0;
}

static struct apple_dcp *
dcp_handoff_scanout_dcp(struct kunit *test, struct device *dev,
			struct dcp_handoff_scanout_ctx *ctx)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_epic_service *svc = kunit_kzalloc(test, sizeof(*svc), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, svc);
	svc->enabled = true;
	dcp->dev = dev;
	dcp->boot_surface_pending = true;
	dcp->boot_scanout_reserved = true;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->hdmi_hpd = (struct gpio_desc *)1;
	dcp->dptxport[0].enabled = true;
	dcp->dptxport[0].service = svc;
	memset(ctx, 0, sizeof(*ctx));
	dcp_handoff_scanout_cur = ctx;
	return dcp;
}

/*
 * Headless and unplugged-before-probe fixed-HDMI startup must retire the boot
 * scanout so apple-mcc can enable SLC, while connected boots and failed
 * adopted DPTX releases keep boot_surface_pending until a displayed swap.
 */
static void dcp_handoff_headless_fixed_hdmi_retire(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "dcp-handoff-hdmi");
	struct dcp_handoff_scanout_ctx ctx;
	struct apple_dcp *dcp;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	kunit_activate_static_stub(test, dcp_notify_boot_scanout_retired,
				   dcp_handoff_notify_retired_stub);
	kunit_activate_static_stub(test, dcp_release_adopted_dptx,
				   dcp_handoff_release_dptx_stub);
	kunit_activate_static_stub(test, dcp_fixed_hdmi_hpd_level,
				   dcp_handoff_hdmi_hpd_stub);
	kunit_activate_static_stub(test, _dcp_poweroff,
				   dcp_handoff_poweroff_stub);
	kunit_activate_static_stub(test, dcp_dptx_connect,
				   dcp_handoff_dptx_connect_stub);

	/* 1. Headless adopted fixed-HDMI boot (nr_modes == 0, HPD low): retires. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->rtkit_adopted = true;
	dcp->adopted_dptx_release_pending = true;
	atomic_set(&dcp->boot_scanout_state, DCP_BOOT_SCANOUT_ADOPTED_UNRELEASED);
	dcp_boot_scanout_startup(dcp, false, false);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_EQ(test, ctx.release_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.poweroff_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.connect_calls, 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 1U);
	/* Idempotent: a subsequent retire notifies nothing. */
	KUNIT_EXPECT_FALSE(test, dcp_retire_boot_scanout(dcp));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 1U);

	/* 2. Headless unadopted fixed-HDMI boot (no live RTKit, HPD low): retires. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp_boot_scanout_startup(dcp, false, false);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_EQ(test, ctx.release_calls, 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 1U);

	/* 3. Monitor lit by loader, unplugged before probe: unplug arrives after check. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->rtkit_adopted = true;
	dcp->adopted_dptx_release_pending = true;
	atomic_set(&dcp->boot_scanout_state, DCP_BOOT_SCANOUT_ADOPTED_UNRELEASED);
	dcp_boot_scanout_startup(dcp, false, true);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	/* Firmware still reported connected: must wait for dcpep_cb_hotplug(0). */
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);
	dcp_boot_scanout_fw_hotplug(dcp, false);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 1U);

	/* 4. Unplugged before probe: unplug arrives before reconnect check. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->rtkit_adopted = true;
	dcp->adopted_dptx_release_pending = true;
	atomic_set(&dcp->boot_scanout_state, DCP_BOOT_SCANOUT_ADOPTED_UNRELEASED);
	dcp_boot_scanout_startup(dcp, false, true);
	dcp_boot_scanout_fw_hotplug(dcp, false);
	/* Release has not run yet and HPD not sampled: must stay pending. */
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 1U);

	/* 5. Connected HDMI boot (HPD high): release unplug must NOT retire early. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	ctx.hpd_level = 1;
	dcp->rtkit_adopted = true;
	dcp->adopted_dptx_release_pending = true;
	atomic_set(&dcp->boot_scanout_state, DCP_BOOT_SCANOUT_ADOPTED_UNRELEASED);
	dcp_boot_scanout_startup(dcp, false, true);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_EQ(test, ctx.connect_calls, 1U);
	dcp_boot_scanout_fw_hotplug(dcp, false);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);

	/* 6. Failed adopted DPTX release: fail closed even with HPD low and unplug. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	ctx.release_ret = -ETIMEDOUT;
	dcp->rtkit_adopted = true;
	dcp->adopted_dptx_release_pending = true;
	atomic_set(&dcp->boot_scanout_state, DCP_BOOT_SCANOUT_ADOPTED_UNRELEASED);
	dcp_boot_scanout_startup(dcp, false, false);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	dcp_boot_scanout_fw_hotplug(dcp, false);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);

	/* 7. Unreadable HPD GPIO (< 0): fail closed. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	ctx.hpd_level = -EIO;
	dcp_boot_scanout_startup(dcp, false, false);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);

	/* 8. Active mode or hotplug-connect before unplug cancels unplugged retirement. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp_boot_scanout_startup(dcp, false, true);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	dcp_boot_scanout_fw_hotplug(dcp, true);
	dcp_boot_scanout_fw_hotplug(dcp, false);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);

	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->mode_state.valid = true;
	dcp_boot_scanout_startup(dcp, false, false);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);
}

/*
 * Type-C headless startup and absent internal panels also retire boot scanout,
 * while live Type-C cables and connected panels remain pending.
 */
static void dcp_handoff_headless_typec_and_panel_retire(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "dcp-handoff-typec");
	struct dcp_handoff_scanout_ctx ctx;
	struct apple_dcp_typec_route route = {};
	struct apple_dcp *dcp;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	kunit_activate_static_stub(test, dcp_notify_boot_scanout_retired,
				   dcp_handoff_notify_retired_stub);
	kunit_activate_static_stub(test, dcp_dptx_connect,
				   dcp_handoff_dptx_connect_stub);

	/* Type-C unplugged: unplug callback before res_is_main_display() is preserved. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	dcp->hdmi_hpd = NULL;
	dcp_boot_scanout_fw_hotplug(dcp, false);
	dcp_boot_scanout_startup(dcp, false, true);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 1U);

	/*
	 * Adopted release completing after startup unplugged check still retires
	 * without waiting for another hotplug event.
	 */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	dcp->hdmi_hpd = NULL;
	dcp->rtkit_adopted = true;
	atomic_set(&dcp->boot_scanout_state, DCP_BOOT_SCANOUT_ADOPTED_UNRELEASED);
	dcp_boot_scanout_startup(dcp, false, false);
	dcp_boot_scanout_note_unplugged(dcp);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);
	dcp_boot_scanout_adopted_released(dcp);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 1U);

	/* Type-C with cable connected: must stay pending. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	dcp->hdmi_hpd = NULL;
	dcp->typec_cable_connected = true;
	dcp_boot_scanout_startup(dcp, false, false);
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_EQ(test, ctx.connect_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);

	/* Hybrid with active Type-C route: must stay pending even if HDMI HPD is low. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->active_typec_route = &route;
	dcp_boot_scanout_startup(dcp, false, false);
	dcp_boot_scanout_note_unplugged(dcp);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);

	/* Internal main display with absent panel (0 modes): retires at startup. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->hdmi_hpd = NULL;
	dcp->main_display = true;
	dcp_boot_scanout_startup(dcp, true, false);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 1U);

	/* Internal main display with modes: stays pending for displayed KMS swap. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->hdmi_hpd = NULL;
	dcp->main_display = true;
	dcp->panel.width_mm = 300;
	dcp_boot_scanout_startup(dcp, true, true);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);

	/* Unreserved record clears boot_surface_pending without notifying MCC. */
	dcp = dcp_handoff_scanout_dcp(test, dev, &ctx);
	dcp->hdmi_hpd = NULL;
	dcp->boot_scanout_reserved = false;
	dcp_boot_scanout_startup(dcp, true, false);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->boot_surface_pending));
	KUNIT_EXPECT_EQ(test, ctx.retired_calls, 0U);
}

static bool dcp_handoff_up_in_release;
static unsigned int dcp_handoff_releases;

static int dcp_handoff_release_stub(struct apple_dcp *dcp)
{
	dcp_handoff_up_in_release = READ_ONCE(dcp->adopted_dptx_up);
	dcp_handoff_releases++;
	return 0;
}

/*
 * The loader's display counts as up through its whole release, so that nothing
 * is sent to its services meanwhile, and no longer once a display is connected.
 */
static void dcp_handoff_adopted_up_until_released(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_epic_service *svc = kunit_kzalloc(test, sizeof(*svc), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, svc);
	svc->enabled = true;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->dptxport[0].enabled = true;
	dcp->dptxport[0].service = svc;
	dcp->adopted_dptx_up = true;
	dcp->adopted_dptx_release_pending = true;
	dcp_handoff_up_in_release = false;
	dcp_handoff_releases = 0;
	kunit_activate_static_stub(test, dcp_release_adopted_dptx, dcp_handoff_release_stub);

	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_EQ(test, dcp_handoff_releases, 1U);
	KUNIT_EXPECT_TRUE(test, dcp_handoff_up_in_release);
	KUNIT_EXPECT_FALSE(test, dcp->adopted_dptx_up);

	/* A port whose service is gone is not released, and holds nothing back. */
	dcp->adopted_dptx_up = true;
	dcp->adopted_dptx_release_pending = true;
	dcp->dptxport[0].enabled = false;
	KUNIT_EXPECT_EQ(test, dcp_enable_dp2hdmi_hpd(dcp), 0);
	KUNIT_EXPECT_EQ(test, dcp_handoff_releases, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->adopted_dptx_up);
}

/* What a loader states about a T8152 processor, for dcp_rtkit_left_running(). */
struct dcp_handoff_statement {
	const char *name;
	bool main_dcp;
	bool node_running;	/* apple,rtkit-running in its node */
	bool no_chosen;
	int chosen_running;	/* apple,dcp-rtkit-running, -1: absent */
	u32 width, height;	/* the boot framebuffer, 0: none */
	const char *status;	/* and its status, NULL: absent */
	bool running;		/* the answer */
};

static bool dcp_handoff_left_running(const struct dcp_handoff_statement *st)
{
	static const char main_dcp[] = "apple,t8152-dcp\0apple,dcp";
	static const char dcpext[] = "apple,t8152-dcpext\0apple,dcpext";
	__be32 state = cpu_to_be32(st->chosen_running);
	__be32 width = cpu_to_be32(st->width), height = cpu_to_be32(st->height);
	struct property running = { .name = "apple,rtkit-running" };
	struct property compatible = {
		.name = "compatible",
		.length = st->main_dcp ? sizeof(main_dcp) : sizeof(dcpext),
		.value = (void *)(st->main_dcp ? main_dcp : dcpext),
		.next = st->node_running ? &running : NULL,
	};
	struct device_node node = {
		.name = "dcp", .full_name = "dcp", .properties = &compatible,
	};
	struct property fb_props[] = {
		{ .name = "compatible", .length = sizeof("simple-framebuffer"),
		  .value = "simple-framebuffer", .next = &fb_props[1] },
		{ .name = "width", .length = sizeof(width), .value = &width,
		  .next = &fb_props[2] },
		{ .name = "height", .length = sizeof(height), .value = &height,
		  .next = st->status ? &fb_props[3] : NULL },
		{ .name = "status", .length = st->status ? strlen(st->status) + 1 : 0,
		  .value = (void *)st->status },
	};
	struct device_node fb = {
		.name = "framebuffer", .full_name = "framebuffer", .properties = fb_props,
	};
	struct property chosen_state = {
		.name = "apple,dcp-rtkit-running", .length = sizeof(state), .value = &state,
	};
	struct device_node chosen = {
		.name = "chosen", .full_name = "chosen",
		.properties = st->chosen_running >= 0 ? &chosen_state : NULL,
		.child = st->width ? &fb : NULL,
	};

	of_node_init(&node);
	of_node_init(&fb);
	of_node_init(&chosen);
	return dcp_rtkit_left_running(&node, st->no_chosen ? NULL : &chosen);
}

static void dcp_handoff_rtkit_left_running(struct kunit *test)
{
	static const struct dcp_handoff_statement rows[] = {
		/* The main processor, by the loader's word. */
		{ .name = "main lit", .main_dcp = true, .chosen_running = 1,
		  .width = 3840, .height = 2160, .running = true },
		{ .name = "main never started", .main_dcp = true, .chosen_running = 0,
		  .width = 640, .height = 1136 },
		{ .name = "main asleep, another lit", .main_dcp = true, .chosen_running = 0,
		  .width = 3840, .height = 2160 },
		/* An older loader says nothing: asleep, unless an earlier stage lit a display. */
		{ .name = "main, nothing lit", .main_dcp = true, .chosen_running = -1,
		  .width = 640, .height = 1136 },
		{ .name = "main, no framebuffer", .main_dcp = true, .chosen_running = -1 },
		{ .name = "main, no /chosen", .main_dcp = true, .no_chosen = true },
		{ .name = "main, framebuffer off", .main_dcp = true, .chosen_running = -1,
		  .width = 3840, .height = 2160, .status = "disabled" },
		{ .name = "main lit earlier", .main_dcp = true, .chosen_running = -1,
		  .width = 3840, .height = 2160, .running = true },
		{ .name = "main lit earlier at 640x480", .main_dcp = true, .chosen_running = -1,
		  .width = 640, .height = 480, .status = "okay", .running = true },
		/* An external one, by its own node alone. */
		{ .name = "external lit", .node_running = true, .chosen_running = -1,
		  .width = 3840, .height = 2160, .running = true },
		{ .name = "external, nothing lit", .chosen_running = -1,
		  .width = 640, .height = 1136 },
		{ .name = "external, main lit", .chosen_running = 1,
		  .width = 3840, .height = 2160 },
		{ .name = "external, main lit earlier", .chosen_running = -1,
		  .width = 3840, .height = 2160 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rows); i++)
		KUNIT_EXPECT_EQ_MSG(test, dcp_handoff_left_running(&rows[i]), rows[i].running,
				    "%s", rows[i].name);
}

static struct kunit_case dcp_handoff_cases[] = {
	KUNIT_CASE(dcp_handoff_rtkit_left_running),
	KUNIT_CASE(dcp_handoff_external_idle),
	KUNIT_CASE(dcp_handoff_boot_notch),
	KUNIT_CASE(dcp_handoff_boot_notch_names),
	KUNIT_CASE(dcp_handoff_live_rtkit_buf_valid),
	KUNIT_CASE(dcp_handoff_adopted_release_order),
	KUNIT_CASE(dcp_handoff_headless_fixed_hdmi_retire),
	KUNIT_CASE(dcp_handoff_headless_typec_and_panel_retire),
	KUNIT_CASE(dcp_handoff_adopted_up_until_released),
	{}
};

static struct kunit_suite dcp_handoff_suite = {
	.name = "apple-dcp-handoff",
	.test_cases = dcp_handoff_cases,
};

kunit_test_suite(dcp_handoff_suite);
