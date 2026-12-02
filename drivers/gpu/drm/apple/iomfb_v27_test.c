// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Aurora Silicon */

/*
 * Firmware 27 is selected by the firmware-compat a DCP reports, on every SoC:
 * 27 or later runs the firmware-27 instance when the build has a complete
 * method table and is not started otherwise; older firmware is left to the
 * older interfaces. These tests cover that rule and the in-tree tables.
 */

#include <kunit/test.h>
#include <linux/module.h>
#include <linux/string.h>

#include "dcp-link.h"
#include "dcp.h"
#include "dcp-internal.h"
#include "iomfb.h"
#include "iomfb_v27.h"

static enum dcp_v27_admission admission(const char *compat)
{
	const struct dcp_method_entry *methods;
	unsigned int num_missing;
	const char *missing;

	return dcp_v27_admission(compat, &methods, &missing, &num_missing);
}

/* Builds with a complete table start, whatever SoC reports them. */
static void v27_complete_table_admits_test(struct kunit *test)
{
	const struct dcp_method_entry *methods;
	unsigned int num_missing;
	const char *missing;

	KUNIT_EXPECT_EQ(test, dcp_v27_admission("27.2.0", &methods, &missing,
						&num_missing),
			DCP_V27_ADMITTED);
	KUNIT_EXPECT_PTR_EQ(test, methods, iomfb_v27_methods("27.2.0"));
	KUNIT_EXPECT_PTR_EQ(test, missing, NULL);
	KUNIT_EXPECT_EQ(test, num_missing, 0U);
	KUNIT_EXPECT_EQ(test, admission("27.0.0"), DCP_V27_ADMITTED);
}

/* 27 or later without a usable table is refused, never handed down. */
static void v27_unusable_table_refuses_test(struct kunit *test)
{
	const struct dcp_method_entry *methods;
	unsigned int num_missing;
	const char *missing;

	KUNIT_EXPECT_EQ(test, admission("27.1.0"), DCP_V27_NO_TABLE);
	KUNIT_EXPECT_EQ(test, admission("28.0.0"), DCP_V27_NO_TABLE);
	KUNIT_EXPECT_EQ(test, dcp_v27_admission("27.3.0", &methods, &missing,
						&num_missing),
			DCP_V27_INCOMPLETE);
	KUNIT_EXPECT_NOT_NULL(test, missing);
	KUNIT_EXPECT_GT(test, num_missing, 0U);
}

/* Older firmware keeps the 26.x, 14.x and 13.x selection. */
static void v27_older_firmware_not_v27_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, admission("26.6.2"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("26.5.2"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("14.7.0"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("13.5.0"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("12.3.0"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("UNKNOWN"), DCP_V27_NOT_V27);
}

/* D003 bandwidth replies: a scratch slot at 0x40 in a 0x100-byte window */
#define V27_BW_SCRATCH 0x2a0040ULL
#define V27_BW_OFFSET 0x40
#define V27_BW_WINDOW 0x100

static void v27_rt_bw_fill(u8 *out, size_t size)
{
	memset(out, 0xa5, size);
}

/* The short layout carries the slot address and a zero status. */
static void v27_rt_bw_short_reply_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct apple_dcp_h17p_rt_bw_reply reply;

	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	KUNIT_ASSERT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_OFFSET, V27_BW_WINDOW,
						  false), 0);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.scratch), V27_BW_SCRATCH);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.clock_request), 0ULL);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.status), 0U);
}

/* The extended layout also names the slot's offset in its window and size. */
static void v27_rt_bw_extended_reply_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct dcp_v27_rt_bw_extended_reply reply;

	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	KUNIT_ASSERT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_OFFSET, V27_BW_WINDOW,
						  false), 0);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.scratch), V27_BW_SCRATCH);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.clock_request), 0ULL);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_offset), V27_BW_OFFSET);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_size), 8U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.status), 0U);

	/* The last 8 bytes of the window are still a whole slot. */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW - 8, V27_BW_WINDOW,
						  false), 0);
}

/* Doorbell-backed 4-byte scratch slots leave the extended slot fields clear. */
static void v27_rt_bw_doorbell_reply_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct dcp_v27_rt_bw_extended_reply reply, before;

	/* 4-byte aligned offset (e.g. 0x14) succeeds with zero slot offset/size. */
	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	KUNIT_ASSERT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0x14, V27_BW_WINDOW, true), 0);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.scratch), V27_BW_SCRATCH);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.clock_request), 0ULL);
	KUNIT_EXPECT_EQ(test, reply.unknown_10, 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_offset), 0U);
	KUNIT_EXPECT_EQ(test, reply.unknown_18, 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_size), 0U);
	KUNIT_EXPECT_EQ(test, reply.unknown_20[0], 0U);
	KUNIT_EXPECT_EQ(test, reply.unknown_20[1], 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.status), 0U);

	/* 8-byte aligned doorbell slot (e.g. 0x18) also leaves slot fields clear. */
	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	KUNIT_ASSERT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0x18, V27_BW_WINDOW, true), 0);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_offset), 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_size), 0U);

	/* The last 4 bytes of the window still fit a 4-byte register. */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW - 4, V27_BW_WINDOW,
						  true), 0);

	/* Misaligned or out-of-window doorbell slots fail without writing out. */
	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	before = reply;
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0x12, V27_BW_WINDOW, true),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0, 2, true), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW, V27_BW_WINDOW,
						  true), -EINVAL);
	KUNIT_EXPECT_MEMEQ(test, &reply, &before, sizeof(reply));
}

/* A short request, an unknown reply size or a null config writes nothing. */
static void v27_rt_bw_malformed_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct apple_dcp_h17p_rt_bw_request null_config = {
		.config_null = cpu_to_le32(1),
	};
	u8 out[0x40], before[0x40];
	static const u32 bad_out[] = { 0, 0x10, 0x18, 0x28, 0x30, 0x40 };
	unsigned int i;

	v27_rt_bw_fill(out, sizeof(out));
	memcpy(before, out, sizeof(out));

	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, 0x2c, &request, 0,
						  V27_BW_SCRATCH, V27_BW_OFFSET,
						  V27_BW_WINDOW, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, 0x14, &request, 3,
						  V27_BW_SCRATCH, V27_BW_OFFSET,
						  V27_BW_WINDOW, false), -EINVAL);
	for (i = 0; i < ARRAY_SIZE(bad_out); i++)
		KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, bad_out[i], &request,
							  sizeof(request),
							  V27_BW_SCRATCH,
							  V27_BW_OFFSET,
							  V27_BW_WINDOW, false),
				-EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, 0x14, &null_config,
						  sizeof(null_config),
						  V27_BW_SCRATCH, V27_BW_OFFSET,
						  V27_BW_WINDOW, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, 0x2c, &null_config,
						  sizeof(null_config),
						  V27_BW_SCRATCH, V27_BW_OFFSET,
						  V27_BW_WINDOW, false), -EINVAL);
	KUNIT_EXPECT_MEMEQ(test, out, before, sizeof(out));
}

/* The extended reply refuses slots that are unaligned or under 8 bytes. */
static void v27_rt_bw_short_slot_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct dcp_v27_rt_bw_extended_reply reply, before;

	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	before = reply;

	/* A 4-byte aligned offset cannot hold an 8-byte slot in device memory. */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0x14, V27_BW_WINDOW, false),
			-EINVAL);
	/* A 4-byte slot at the end of the window */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW - 4, V27_BW_WINDOW,
						  false), -EINVAL);
	/* A window of only 4 bytes, and an offset past the window */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0, 4, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW, V27_BW_WINDOW,
						  false), -EINVAL);
	KUNIT_EXPECT_MEMEQ(test, &reply, &before, sizeof(reply));
}

/*
 * The HDMI PQ element goes through SDR first only on a 27.x HDMI link that
 * is not settled or lost its mode, and only when PQ is asked for.
 */
static void v27_hdmi_pq_from_sdr_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hdmi_hpd = (struct gpio_desc *)dcp;	/* any non-NULL descriptor */
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->pq_requested = true;

	/* Boot, wake or HPD low: not settled. */
	KUNIT_EXPECT_TRUE(test, dcp_hdmi_pq_from_sdr(dcp, false));
	/* A running link that a compositor switches to HDR. */
	dcp->hdmi_link_settled = true;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, false));
	/* The firmware set the link up again itself and dropped the mode. */
	KUNIT_EXPECT_TRUE(test, dcp_hdmi_pq_from_sdr(dcp, true));

	dcp->hdmi_link_settled = false;
	dcp->pq_requested = false;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, true));
	dcp->pq_requested = true;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, true));
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->hdmi_hpd = NULL;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, true));
	dcp->hdmi_hpd = (struct gpio_desc *)dcp;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, true));
}

static struct kunit_case v27_cases[] = {
	KUNIT_CASE(v27_complete_table_admits_test),
	KUNIT_CASE(v27_unusable_table_refuses_test),
	KUNIT_CASE(v27_older_firmware_not_v27_test),
	KUNIT_CASE(v27_rt_bw_short_reply_test),
	KUNIT_CASE(v27_rt_bw_extended_reply_test),
	KUNIT_CASE(v27_rt_bw_doorbell_reply_test),
	KUNIT_CASE(v27_rt_bw_malformed_test),
	KUNIT_CASE(v27_rt_bw_short_slot_test),
	KUNIT_CASE(v27_hdmi_pq_from_sdr_test),
	{}
};

static struct kunit_suite v27_suite = {
	.name = "apple-dcp-v27",
	.test_cases = v27_cases,
};

kunit_test_suite(v27_suite);

MODULE_LICENSE("Dual MIT/GPL");
