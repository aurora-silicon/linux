// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Aurora Silicon */
/*
 * The fixed HDMI converter port's hotplug ownership and the external SDR colour policy
 * (dcp_fixed_hdmi_pcon(), dcp_sdr_default_rgb_policy()).
 */
#include <kunit/test.h>
#include <linux/module.h>

#include "dcp-fabric.h"
#include "dcp-internal.h"

static void fixed_hdmi_pcon_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	static struct apple_dcp_typec_route route;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	/* Pointer identity only: the predicate never dereferences them. */
	dcp->fixed_phy = (struct phy *)test;
	dcp->hdmi_hpd = (struct gpio_desc *)test;
	dcp->desktop_external = true;
	KUNIT_EXPECT_TRUE(test, dcp_fixed_hdmi_pcon(dcp));

	/* A Type-C display borrowing the pipeline keeps the AP-owned HPD path. */
	dcp->active_typec_route = &route;
	KUNIT_EXPECT_FALSE(test, dcp_fixed_hdmi_pcon(dcp));
	dcp->active_typec_route = NULL;

	/* Not a desktop-firmware external (e.g. the M2 Mac mini's primary-DCP HDMI). */
	dcp->desktop_external = false;
	KUNIT_EXPECT_FALSE(test, dcp_fixed_hdmi_pcon(dcp));
	dcp->desktop_external = true;

	dcp->hdmi_hpd = NULL;
	KUNIT_EXPECT_FALSE(test, dcp_fixed_hdmi_pcon(dcp));
	dcp->hdmi_hpd = (struct gpio_desc *)test;
	dcp->fixed_phy = NULL;
	KUNIT_EXPECT_FALSE(test, dcp_fixed_hdmi_pcon(dcp));
}

static void sdr_default_rgb_policy_test(struct kunit *test)
{
	/* Firmware 27 externals (unchanged) and desktop 26 externals prefer sRGB-class SDR. */
	KUNIT_EXPECT_TRUE(test, dcp_sdr_default_rgb_policy(DCP_FIRMWARE_V_27_0, false, false));
	KUNIT_EXPECT_TRUE(test, dcp_sdr_default_rgb_policy(DCP_FIRMWARE_V_26_6_DESKTOP, true, false));
	/* Panels keep their own SDR pick. */
	KUNIT_EXPECT_FALSE(test, dcp_sdr_default_rgb_policy(DCP_FIRMWARE_V_27_0, false, true));
	KUNIT_EXPECT_FALSE(test, dcp_sdr_default_rgb_policy(DCP_FIRMWARE_V_26_6_DESKTOP, true, true));
	/* Other firmware generations are unchanged. */
	KUNIT_EXPECT_FALSE(test, dcp_sdr_default_rgb_policy(DCP_FIRMWARE_V_13_5, false, false));
}

static struct kunit_case dcp_fixed_hdmi_cases[] = {
	KUNIT_CASE(fixed_hdmi_pcon_test),
	KUNIT_CASE(sdr_default_rgb_policy_test),
	{}
};

static struct kunit_suite dcp_fixed_hdmi_suite = {
	.name = "apple-dcp-fixed-hdmi",
	.test_cases = dcp_fixed_hdmi_cases,
};
kunit_test_suite(dcp_fixed_hdmi_suite);
