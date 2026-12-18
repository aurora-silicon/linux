// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <crypto/sha2.h>
#include <kunit/test.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "ane_fw_platform.h"
#include "ane_h16_boot.h"
#include "ane_h16_boot_data.h"
#include "ane_h16_preload.h"

static void ane_preload_ranges_test(struct kunit *test)
{
	const struct ane_fw_platform soc = {
		.preload_dva = { 0x10000000000, 0x100000c0000 },
		.preload_size = { 0xc0000, 0x2ac000 },
	};
	u64 phys[] = { 0x100000000, 0x200000000 };
	u64 size[] = { 0xc0000, 0x2ac000 };
	u64 dva[] = { 0x10000000000, 0x100000c0000 };

	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
	/* Physical placement may change independently on every boot. */
	phys[0] = 0x300000000;
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
	phys[0] = phys[1] + SZ_16K;
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
	phys[0] = phys[1] - size[0];
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
	phys[0]++;
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
	phys[0] = 0;
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
	phys[0] = U64_MAX - SZ_16K + 1;
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
	phys[0] = 0x100000000;
	size[1] -= SZ_16K;
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
	size[1] = 0x2ac000;
	dva[0] = 0x100000c0000;
	dva[1] = 0x10000000000;
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(&soc, phys, size, dva));
}

static void ane_preload_physical_order_test(struct kunit *test)
{
	const struct ane_fw_platform platform = {
		.preload_dva = { SZ_1M, SZ_1M + SZ_16K },
		.preload_size = { SZ_16K, SZ_32K },
	};
	const u64 *size = platform.preload_size;
	const u64 *dva = platform.preload_dva;
	u64 phys[] = { SZ_2M + SZ_32K, SZ_2M };

	/* DATA can precede TEXT and touch its boundary in physical memory. */
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(&platform, phys, size, dva));
	phys[0] -= SZ_16K;
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(&platform, phys, size, dva));

	/* DATA's end must not wrap, even if its base is valid and aligned. */
	phys[0] = SZ_2M;
	phys[1] = U64_MAX - SZ_16K + 1;
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(&platform, phys, size, dva));
}

static void ane_preload_layout_matches_test(struct kunit *test)
{
	static const struct ane_fw_platform alt = {
		.preload_dva = { SZ_1M, SZ_1M + SZ_32K },
		.preload_size = { SZ_32K, SZ_64K },
	};
	static const struct ane_fw_platform primary = {
		.preload_dva = { SZ_2M, SZ_2M + SZ_16K },
		.preload_size = { SZ_16K, SZ_32K },
		.next_build = &alt,
	};
	u64 phys[] = { SZ_4M, SZ_8M };
	u64 unmatched_size[] = { SZ_16K, SZ_64K };

	KUNIT_EXPECT_TRUE(test, ane_fw_preload_layout_matches(&primary, phys,
							      primary.preload_size,
							      primary.preload_dva));
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_layout_matches(&primary, phys,
							      alt.preload_size,
							      alt.preload_dva));
	/* A stub layout not listed in the platform chain must not match. */
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_layout_matches(&primary, phys,
							       unmatched_size,
							       alt.preload_dva));
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_layout_matches(NULL, phys,
							       primary.preload_size,
							       primary.preload_dva));
}

/*
 * H16 and H17 devices (any firmware platform) take the backend's sleep path,
 * never the rtclient one; only the H13/H14 rtclient (no platform) does.
 */
static void ane_platform_sleep_path_test(struct kunit *test)
{
	static const struct ane_fw_platform h16 = { .soc = 0x6041 }, h17 = { .soc = 0x8140 };

	KUNIT_EXPECT_EQ(test, ane_fw_sleep_path(&h16), ANE_SLEEP_FW_BACKEND);
	KUNIT_EXPECT_EQ(test, ane_fw_sleep_path(&h17), ANE_SLEEP_FW_BACKEND);
	KUNIT_EXPECT_EQ(test, ane_fw_sleep_path(NULL), ANE_SLEEP_RTCLIENT);
}

/*
 * Only the staged backend's platform (H17, Exclave-owned firmware) binds
 * the device for the backend; H16 keeps its own probe; the rtclient has no
 * platform. A bound H17 device still takes the backend's sleep path.
 */
static void ane_platform_staged_bind_test(struct kunit *test)
{
	static const struct ane_fw_platform h16 = { .soc = 0x6041, .owner = ANE_FW_OWNER_AP },
		h17 = { .soc = 0x8140, .owner = ANE_FW_OWNER_EXCLAVE };

	KUNIT_EXPECT_TRUE(test, ane_fw_platform_staged(&h17));
	KUNIT_EXPECT_FALSE(test, ane_fw_platform_staged(&h16));
	KUNIT_EXPECT_FALSE(test, ane_fw_platform_staged(NULL));
	KUNIT_EXPECT_EQ(test, ane_fw_sleep_path(&h17), ANE_SLEEP_FW_BACKEND);
}

#if IS_BUILTIN(CONFIG_DRM_ACCEL_ANE) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_FW_KUNIT_TEST)
/* M3 (T8122) H15: four address ranges, five DAPF records at DART0 + 0x4000, cold sleep. */
static void ane_t8122_platform_test(struct kunit *test)
{
	struct platform_device *pdev = platform_device_alloc("ane-t8122", -1);
	u64 phys[] = { 0x100000000, 0x200000000 };

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.soc, 0x8122U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.chip_family, 15U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.ane_type, 0xb0U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.hwx_subtype, 6U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.reg_count, 4U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.reg_sizes[0], 0x1800000U);
	KUNIT_EXPECT_STREQ(test, ane_t8122_platform.reg_names[2], "aux-0");
	KUNIT_EXPECT_STREQ(test, ane_t8122_platform.reg_names[3], "engine-hi");
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.reg_sizes[3], 0x7dc000U);
	KUNIT_EXPECT_FALSE(test, ane_t8122_platform.has_xl);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.dapf_dart, 0U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.dapf_offset, 0x4000U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.dapf_count, 5);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.power_words[0], 0x438U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.irq_role, ANE_FW_IRQ_CHANNELS);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.peer_doorbell, 0x1460000U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.peer_doorbell_value, 0x1U);
	KUNIT_EXPECT_EQ(test, ane_t8122_platform.peer_spill_dsid, 0xeU);
	KUNIT_EXPECT_TRUE(test, ane_t8122_platform.sleep_cold);
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(&ane_t8122_platform, phys,
							    ane_t8122_platform.preload_size,
							    ane_t8122_platform.preload_dva));
	KUNIT_EXPECT_EQ(test, ane_fw_platform_preflight(pdev, &ane_t8122_platform), -EINVAL);
	platform_device_put(pdev);
}

/* M3 Pro (T6030) H15: seven address ranges, aux-0 PWGATE on domain 1, five DAPF records, cold sleep. */
static void ane_t6030_platform_test(struct kunit *test)
{
	const struct ane_fw_platform *p = &ane_t6030_platform;
	struct platform_device *pdev = platform_device_alloc("ane-t6030", -1);
	u64 phys[] = { 0x100000000, 0x200000000 };

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_EXPECT_EQ(test, p->soc, 0x6030U);
	KUNIT_EXPECT_EQ(test, p->chip_family, 15U);
	KUNIT_EXPECT_EQ(test, p->ane_type, 0xc0U);
	KUNIT_EXPECT_EQ(test, p->hwx_subtype, 6U);
	KUNIT_EXPECT_EQ(test, p->reg_count, 7U);
	KUNIT_EXPECT_EQ(test, p->reg_sizes[0], 0x1800000U);
	KUNIT_EXPECT_STREQ(test, p->reg_names[2], "aux-0");
	KUNIT_EXPECT_STREQ(test, p->reg_names[5], "aux-4");
	KUNIT_EXPECT_STREQ(test, p->reg_names[6], "engine-hi");
	KUNIT_EXPECT_EQ(test, p->reg_sizes[6], 0x7dc000U);
	KUNIT_EXPECT_STREQ(test, p->pwgate_window, "aux-0");
	KUNIT_EXPECT_EQ(test, p->pwgate_offset, 0x2b6cU);
	KUNIT_EXPECT_EQ(test, p->pwgate_domain, 1U);
	KUNIT_EXPECT_FALSE(test, p->has_xl);
	KUNIT_EXPECT_EQ(test, p->dapf_dart, 0U);
	KUNIT_EXPECT_EQ(test, p->dapf_offset, 0x4000U);
	KUNIT_EXPECT_EQ(test, p->dapf_count, 5);
	KUNIT_EXPECT_EQ(test, p->power_words[0], 0x498U);
	KUNIT_EXPECT_EQ(test, p->irq_role, ANE_FW_IRQ_CHANNELS);
	KUNIT_EXPECT_EQ(test, p->peer_doorbell, 0x1460000U);
	KUNIT_EXPECT_EQ(test, p->peer_doorbell_value, 0x1U);
	KUNIT_EXPECT_EQ(test, p->peer_spill_dsid, 0xeU);
	KUNIT_EXPECT_TRUE(test, p->sleep_cold);
	KUNIT_ASSERT_EQ(test, p->h16_profile_count, 2U);
	KUNIT_ASSERT_NOT_NULL(test, p->h16_profiles[0].preload);
	KUNIT_EXPECT_MEMEQ(test, p->h16_profiles[0].preload,
			   &ane_h16_preload_26b123_t6030,
			   sizeof(ane_h16_preload_26b123_t6030));
	KUNIT_EXPECT_STREQ(test, p->h16_profiles[1].identity, "H15 T6030 27.2 26B123 J516s");
	KUNIT_EXPECT_TRUE(test, p->require_cold_boot);
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(p, phys,
							    p->preload_size,
							    p->preload_dva));
	KUNIT_EXPECT_EQ(test, ane_fw_platform_preflight(pdev, p), -ENODEV);
	platform_device_put(pdev);
}

/* M3 Max (T6031) H15: seven address ranges, 0x500 PMGR words, five DAPF records, cold sleep. */
static void ane_t6031_platform_test(struct kunit *test)
{
	const struct ane_fw_platform *p = &ane_t6031_platform;
	struct platform_device *pdev = platform_device_alloc("ane-t6031", -1);
	u64 phys[] = { 0x100000000, 0x200000000 };

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_EXPECT_EQ(test, p->soc, 0x6031U);
	KUNIT_EXPECT_EQ(test, p->chip_family, 15U);
	KUNIT_EXPECT_EQ(test, p->ane_type, 0xe0U);
	KUNIT_EXPECT_EQ(test, p->hwx_subtype, 6U);
	KUNIT_EXPECT_EQ(test, p->reg_count, 7U);
	KUNIT_EXPECT_EQ(test, p->reg_sizes[0], 0x1800000U);
	KUNIT_EXPECT_EQ(test, p->reg_sizes[1], 0x10000U);
	KUNIT_EXPECT_STREQ(test, p->reg_names[4], "aux-3");
	KUNIT_EXPECT_STREQ(test, p->reg_names[5], "aux-4");
	KUNIT_EXPECT_STREQ(test, p->reg_names[6], "engine-hi");
	KUNIT_EXPECT_EQ(test, p->reg_sizes[6], 0x7dc000U);
	KUNIT_EXPECT_NULL(test, p->pwgate_window);
	KUNIT_EXPECT_FALSE(test, p->has_xl);
	KUNIT_EXPECT_EQ(test, p->dapf_dart, 0U);
	KUNIT_EXPECT_EQ(test, p->dapf_offset, 0x4000U);
	KUNIT_EXPECT_EQ(test, p->dapf_count, 5);
	KUNIT_EXPECT_EQ(test, p->power_count, 5U);
	KUNIT_EXPECT_EQ(test, p->power_words[0], 0x520U);
	KUNIT_EXPECT_EQ(test, p->power_words[1], 0x5a8U);
	KUNIT_EXPECT_EQ(test, p->power_words[4], 0x5c0U);
	KUNIT_EXPECT_TRUE(test, p->sleep_cold);
	KUNIT_ASSERT_EQ(test, p->h16_profile_count, 1U);
	KUNIT_EXPECT_STREQ(test, p->h16_profiles[0].identity, "H15 T6031 27.2 26B123");
	KUNIT_EXPECT_TRUE(test, p->require_cold_boot);
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(p, phys,
							    p->preload_size,
							    p->preload_dva));
	KUNIT_EXPECT_EQ(test, ane_fw_platform_preflight(pdev, p), -ENODEV);
	platform_device_put(pdev);
}

/*
 * M2 (T8112) 27.2: five address ranges (split engine) and seven domains under ANE_SYS,
 * the "set" power gate, four DAPF records, the mailbox-owned interrupt line,
 * the J473 preload pin. A node without DT has no hand-off and keeps the
 * legacy path.
 */
static void ane_t8112_platform_test(struct kunit *test)
{
	const struct ane_fw_platform *p = &ane_t8112_platform;
	struct platform_device *pdev = platform_device_alloc("ane-t8112", -1);
	u64 phys[] = { 0x80093c000, 0x800be8000 };
	u64 dva[] = { 0x800000000, 0x8000d8000 };
	u64 size[] = { 0xd8000, 0x614000 };

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_EXPECT_EQ(test, p->soc, 0x8112U);
	KUNIT_EXPECT_EQ(test, p->chip_family, 14U);
	KUNIT_EXPECT_EQ(test, p->ane_type, 0x80U);
	KUNIT_EXPECT_EQ(test, p->hwx_subtype, 5U);
	KUNIT_EXPECT_EQ(test, p->reg_count, 5U);
	KUNIT_EXPECT_EQ(test, p->reg_sizes[0], 0x1800000U);
	KUNIT_EXPECT_STREQ(test, p->reg_names[2], "set");
	KUNIT_EXPECT_STREQ(test, p->reg_names[4], "engine-hi");
	KUNIT_EXPECT_EQ(test, p->reg_sizes[4], 0x7dc000U);
	KUNIT_EXPECT_STREQ(test, p->pwgate_window, "set");
	KUNIT_EXPECT_EQ(test, p->pwgate_offset, 0x8b8U);
	KUNIT_EXPECT_EQ(test, p->domain_count, 7);
	KUNIT_EXPECT_LE(test, p->domain_count, ANE_FW_DOMAINS_MAX);
	KUNIT_EXPECT_TRUE(test, p->sys_parent);
	KUNIT_EXPECT_TRUE(test, p->dart_reattach);
	KUNIT_EXPECT_FALSE(test, ane_t8122_platform.dart_reattach);
	KUNIT_EXPECT_EQ(test, p->power_count, 8U);
	KUNIT_EXPECT_EQ(test, p->power_words[0], 0x4a8U);
	KUNIT_EXPECT_EQ(test, p->irq_role, ANE_FW_IRQ_MAILBOX);
	KUNIT_EXPECT_EQ(test, p->scratch, 0x1840048U);
	KUNIT_EXPECT_EQ(test, p->mailbox, 0x1408000U);
	KUNIT_EXPECT_EQ(test, p->dapf_offset, 0x4000U);
	KUNIT_EXPECT_EQ(test, p->dapf_count, 4);
	KUNIT_EXPECT_FALSE(test, p->has_xl);
	KUNIT_EXPECT_TRUE(test, p->sleep_cold);
	KUNIT_EXPECT_FALSE(test, p->sleep_warm);
	KUNIT_ASSERT_EQ(test, p->h16_profile_count, 2U);
	KUNIT_EXPECT_STREQ(test, p->h16_profiles[0].identity,
			   "H14 T8112 27.2 26B123 (iBoot-filled ranges zeroed)");
	KUNIT_EXPECT_STREQ(test, p->h16_profiles[1].identity, "H14 T8112 27.2 26B123 J473");
	KUNIT_EXPECT_EQ(test, p->h16_profiles[0].preload->text_size, 0xd8000U);
	KUNIT_EXPECT_EQ(test, p->h16_profiles[0].preload->data_size, 0x614000U);
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(p, phys, size, dva));
	/* Another layout (the T8122's) is not this build. */
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(p, phys,
							     ane_t8122_platform.preload_size,
							     ane_t8122_platform.preload_dva));
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_handoff(NULL, p));
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_handoff(pdev->dev.of_node, p));
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_handoff(pdev->dev.of_node, NULL));
	KUNIT_EXPECT_EQ(test, ane_fw_platform_preflight(pdev, p), -EINVAL);
	platform_device_put(pdev);
}

/* One engine: no aux-3, five DAPF records; a node without DT is refused. */
static void ane_t8132_platform_test(struct kunit *test)
{
	struct platform_device *pdev = platform_device_alloc("ane-t8132", -1);

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_EXPECT_EQ(test, ane_t8132_platform.reg_count, 7U);
	KUNIT_EXPECT_EQ(test, ane_t8132_platform.reg_sizes[0], 0x1800000U);
	KUNIT_EXPECT_STREQ(test, ane_t8132_platform.reg_names[5], "aux-4");
	KUNIT_EXPECT_STREQ(test, ane_t8132_platform.reg_names[6], "engine-hi");
	KUNIT_EXPECT_EQ(test, ane_t8132_platform.reg_sizes[6], 0x7b4000U);
	KUNIT_EXPECT_FALSE(test, ane_t8132_platform.has_xl);
	KUNIT_EXPECT_TRUE(test, ane_h16_platform.has_xl);
	KUNIT_EXPECT_EQ(test, ane_h16_platform.reg_count, 8U);
	KUNIT_EXPECT_EQ(test, ane_h16_platform.reg_sizes[0], 0x1800000U);
	KUNIT_EXPECT_STREQ(test, ane_h16_platform.reg_names[7], "engine-hi");
	KUNIT_EXPECT_EQ(test, ane_h16_platform.reg_sizes[7], 0x7b4000U);
	KUNIT_EXPECT_EQ(test, ane_t8132_platform.dapf_count, 5);
	KUNIT_EXPECT_EQ(test, ane_h16_platform.dapf_count, 4);
	KUNIT_EXPECT_EQ(test, ane_t8132_platform.power_words[0], 0x570U);
	/* No DT, resources or preload: refused before any of them is used. */
	KUNIT_EXPECT_EQ(test, ane_fw_platform_preflight(pdev, &ane_t8132_platform),
			-EINVAL);
	platform_device_put(pdev);
}

/*
 * T8132: the 26.6.2 and 27.2 builds each admit their own preload layout and
 * not the other's, and keep the M4 engine description.
 */
static void ane_t8132_builds_test(struct kunit *test)
{
	const struct ane_fw_platform *b25 = &ane_t8132_platform, *b27 = b25->next_build;
	const struct ane_fw_platform *builds[] = { b25, b27 };
	u64 phys[] = { 0x100000000, 0x200000000 };
	unsigned int i, j;

	KUNIT_ASSERT_NOT_NULL(test, b27);
	KUNIT_EXPECT_NULL(test, b27->next_build);
	KUNIT_EXPECT_EQ(test, b27->preload_size[0], 0xbc000ULL);
	KUNIT_EXPECT_EQ(test, b27->preload_size[1], 0x2b0000ULL);
	KUNIT_EXPECT_EQ(test, b27->preload_dva[1], 0x100000bc000ULL);
	for (i = 0; i < ARRAY_SIZE(builds); i++) {
		const struct ane_fw_platform *b = builds[i];

		KUNIT_EXPECT_EQ(test, b->soc, 0x8132U);
		KUNIT_EXPECT_EQ(test, b->owner, ANE_FW_OWNER_AP);
		KUNIT_EXPECT_EQ(test, b->dapf_count, 5);
		KUNIT_EXPECT_EQ(test, b->power_words[0], 0x570U);
		KUNIT_EXPECT_NOT_NULL(test, b->build_name);
		KUNIT_EXPECT_GT(test, b->h16_profile_count, 0U);
		for (j = 0; j < ARRAY_SIZE(builds); j++)
			KUNIT_EXPECT_EQ(test, ane_fw_preload_ranges_valid(builds[j], phys,
									  b->preload_size,
									  b->preload_dva),
					i == j);
	}
	/* Without a hand-off in DT the SoC's own data stays selected. */
	KUNIT_EXPECT_PTR_EQ(test, ane_fw_platform_build(NULL, b27), b27);
}

/*
 * T6050: the 27.0 and 27.2 builds each admit their own preload layout and
 * not the other's, and each has a code pin over two ordered TEXT sections.
 */
static void ane_t6050_builds_test(struct kunit *test)
{
	const struct ane_fw_platform *b27_0 = &ane_t6050_platform, *b27_2 = b27_0->next_build;
	const struct ane_fw_platform *b27_3;
	const struct ane_fw_platform *builds[3];
	u64 phys[] = { 0x100000000, 0x200000000 };
	unsigned int i, j;

	KUNIT_ASSERT_NOT_NULL(test, b27_2);
	b27_3 = b27_2->next_build;
	KUNIT_ASSERT_NOT_NULL(test, b27_3);
	KUNIT_EXPECT_NULL(test, b27_3->next_build);
	KUNIT_EXPECT_NOT_NULL(test, b27_3->text_pin);
	builds[0] = b27_0;
	builds[1] = b27_2;
	builds[2] = b27_3;
	KUNIT_EXPECT_NOT_NULL(test, b27_0->text_pin);
	/* 26B8125 (the K boards) shares 26B123's layout, with its own code pin */
	KUNIT_ASSERT_NOT_NULL(test, b27_2->text_code_pin_alt);
	KUNIT_EXPECT_NE(test, memcmp(b27_2->text_code_pin, b27_2->text_code_pin_alt, SHA256_DIGEST_SIZE), 0);
	KUNIT_EXPECT_NULL(test, b27_0->text_code_pin_alt);
	for (i = 0; i < ARRAY_SIZE(builds); i++) {
		const struct ane_fw_platform *b = builds[i];

		KUNIT_EXPECT_EQ(test, b->soc, 0x6050U);
		KUNIT_EXPECT_EQ(test, b->irq_role, ANE_FW_IRQ_CHANNELS);
		KUNIT_EXPECT_TRUE(test, b->text_pin || b->text_code_pin);
		KUNIT_EXPECT_NOT_NULL(test, b->build_name);
		if (b->text_code_pin) {
			KUNIT_EXPECT_LT(test, (u64)b->text_env[0].offset + b->text_env[0].size,
					(u64)b->text_env[1].offset + 1);
			KUNIT_EXPECT_LE(test, (u64)b->text_env[1].offset + b->text_env[1].size,
					b->preload_size[0]);
		}
		for (j = 0; j < ARRAY_SIZE(builds); j++)
			KUNIT_EXPECT_EQ(test, ane_fw_preload_ranges_valid(builds[j], phys,
									  b->preload_size,
									  b->preload_dva),
					i == j);
	}
}

/*
 * T8140: the 26.6.2 and 27.2 builds each admit their own preload layout and
 * not the other's and share the engine description; 26.6.2 keeps its loaded
 * TEXT pin, 27.2 has a code pin over two ordered TEXT sections.
 */
static void ane_t8140_builds_test(struct kunit *test)
{
	const struct ane_fw_platform *b26 = &ane_h17_platform, *b27 = b26->next_build;
	const struct ane_fw_platform *builds[] = { b26, b27 };
	u64 phys[] = { 0x100000000, 0x200000000 };
	unsigned int i, j;

	KUNIT_ASSERT_NOT_NULL(test, b27);
	KUNIT_EXPECT_NULL(test, b27->next_build);
	KUNIT_EXPECT_NOT_NULL(test, b26->text_pin);
	KUNIT_EXPECT_NULL(test, b26->text_code_pin);
	KUNIT_EXPECT_NULL(test, b27->text_pin);
	KUNIT_ASSERT_NOT_NULL(test, b27->text_code_pin);
	KUNIT_EXPECT_EQ(test, b27->preload_size[0], 0xbc000ULL);
	KUNIT_EXPECT_EQ(test, b27->preload_size[1], 0x2b0000ULL);
	KUNIT_EXPECT_EQ(test, b27->preload_dva[1], 0x100000bc000ULL);
	KUNIT_EXPECT_LE(test, (u64)b27->text_env[0].offset + b27->text_env[0].size,
			(u64)b27->text_env[1].offset);
	KUNIT_EXPECT_LE(test, (u64)b27->text_env[1].offset + b27->text_env[1].size,
			b27->preload_size[0]);
	for (i = 0; i < ARRAY_SIZE(builds); i++) {
		const struct ane_fw_platform *b = builds[i];

		KUNIT_EXPECT_EQ(test, b->soc, 0x8140U);
		KUNIT_EXPECT_EQ(test, b->ane_type, 0x200U);
		KUNIT_EXPECT_EQ(test, b->owner, ANE_FW_OWNER_EXCLAVE);
		KUNIT_EXPECT_EQ(test, b->irq_role, ANE_FW_IRQ_CHANNELS);
		KUNIT_EXPECT_EQ(test, b->dart_revision, 0x203);
		KUNIT_EXPECT_EQ(test, b->bridge_op_count, 0U);
		KUNIT_EXPECT_NOT_NULL(test, b->build_name);
		for (j = 0; j < ARRAY_SIZE(builds); j++)
			KUNIT_EXPECT_EQ(test, ane_fw_preload_ranges_valid(builds[j], phys,
									  b->preload_size,
									  b->preload_dva),
					i == j);
	}
	/* Without a hand-off in DT the SoC's own data stays selected. */
	KUNIT_EXPECT_PTR_EQ(test, ane_fw_platform_build(NULL, b26), b26);
}

/*
 * T8142: both firmware builds carry the AXI2AF bridge register updates with
 * aligned offsets inside the engine window, disjoint clear/set masks, and
 * non-empty transitions; the T8140 platform stays untouched.
 */
static void ane_t8142_bridge_ops_test(struct kunit *test)
{
	const struct ane_fw_platform *b27_0 = &ane_t8142_platform, *b27_2 = b27_0->next_build;
	const struct ane_fw_platform *builds[] = { b27_0, b27_2 };
	unsigned int i, j;

	KUNIT_ASSERT_NOT_NULL(test, b27_2);
	KUNIT_EXPECT_NULL(test, b27_2->next_build);
	KUNIT_EXPECT_EQ(test, ane_h17_platform.irq_role, ANE_FW_IRQ_CHANNELS);
	KUNIT_EXPECT_EQ(test, ane_h17_platform.peer_doorbell, 0x1660000U);
	KUNIT_EXPECT_EQ(test, ane_h17_platform.peer_doorbell_value, 0x1U);
	KUNIT_EXPECT_EQ(test, ane_h17_platform.peer_spill_dsid, 0xeU);
	KUNIT_EXPECT_EQ(test, ane_h17_platform.bridge_op_count, 0U);
	for (i = 0; i < ARRAY_SIZE(builds); i++) {
		const struct ane_fw_platform *b = builds[i];

		KUNIT_EXPECT_EQ(test, b->soc, 0x8142U);
		KUNIT_ASSERT_NOT_NULL(test, b->bridge_ops);
		KUNIT_ASSERT_EQ(test, b->bridge_op_count, 25U);
		for (j = 0; j < b->bridge_op_count; j++) {
			const struct ane_fw_bridge_op *op = &b->bridge_ops[j];

			KUNIT_EXPECT_TRUE(test, IS_ALIGNED(op->offset, 4));
			KUNIT_EXPECT_LE(test, op->offset + 4, b->reg_sizes[0]);
			KUNIT_EXPECT_EQ(test, op->clear & op->set, 0U);
			KUNIT_EXPECT_NE(test, op->clear | op->set, 0U);
		}
	}
	/* Preserves untouched reset bits and stays idempotent once applied. */
	KUNIT_EXPECT_EQ(test, ane_fw_bridge_op_apply(0x10000008U, &b27_0->bridge_ops[12]),
			0x90000010U);
	KUNIT_EXPECT_EQ(test, ane_fw_bridge_op_apply(0x90000010U, &b27_0->bridge_ops[12]),
			0x90000010U);
	KUNIT_EXPECT_EQ(test, ane_fw_bridge_op_apply(0x000413b6U, &b27_0->bridge_ops[16]),
			0x000413b1U);
	KUNIT_EXPECT_EQ(test, ane_fw_bridge_op_apply(0xffff0030U, &b27_0->bridge_ops[22]),
			0x00110071U);
	KUNIT_EXPECT_EQ(test, ane_fw_bridge_op_apply(0x00000001U, &b27_0->bridge_ops[24]),
			0x00000000U);
}

/*
 * M6 (T8152) H18G: four Gen3 DARTs (revision 0x300), three DAPF records,
 * shifted IPI/scratch block, telemetry at +0x19cc000, no host CE step, and
 * 26A434 preload layout with two ordered TEXT environment sections.
 */
static void ane_t8152_platform_test(struct kunit *test)
{
	const struct ane_fw_platform *p = &ane_t8152_platform;
	u64 phys[] = { 0x100000000, 0x200000000 };

	KUNIT_EXPECT_EQ(test, p->soc, 0x8152U);
	KUNIT_EXPECT_EQ(test, p->chip_family, 18U);
	KUNIT_EXPECT_EQ(test, p->ane_type, 0x310U);
	KUNIT_EXPECT_EQ(test, p->hwx_subtype, 11U);
	KUNIT_EXPECT_EQ(test, p->owner, ANE_FW_OWNER_EXCLAVE);
	KUNIT_EXPECT_TRUE(test, ane_fw_platform_staged(p));
	KUNIT_EXPECT_EQ(test, p->reg_count, 4U);
	KUNIT_EXPECT_EQ(test, p->reg_sizes[1], 0x1c000U);
	KUNIT_EXPECT_EQ(test, p->reg_sizes[3], 0x80U);
	KUNIT_EXPECT_STREQ(test, p->reg_names[3], "mailbox");
	KUNIT_EXPECT_TRUE(test, p->postoffice_mbox);
	KUNIT_EXPECT_FALSE(test, ane_h17_platform.postoffice_mbox);
	KUNIT_EXPECT_EQ(test, p->scratch, 0x18a0024U);
	KUNIT_EXPECT_EQ(test, p->doorbell, 0x18a4000U);
	KUNIT_EXPECT_EQ(test, p->irq_status, 0x18ac000U);
	KUNIT_EXPECT_EQ(test, p->irq_ack, 0x18b0000U);
	KUNIT_EXPECT_EQ(test, ane_fw_telemetry_offset(p), 0x19cc000U);
	KUNIT_EXPECT_EQ(test, ane_fw_telemetry_offset(&ane_h17_platform), 0x196c000U);
	KUNIT_EXPECT_TRUE(test, p->no_ce);
	KUNIT_EXPECT_FALSE(test, ane_h17_platform.no_ce);
	KUNIT_EXPECT_STREQ(test, p->dart_compatible, "apple,t8152-ane-dart");
	KUNIT_EXPECT_EQ(test, p->dart_revision, 0x300U);
	KUNIT_EXPECT_EQ(test, ane_fw_dart_count(p), 4U);
	KUNIT_EXPECT_EQ(test, ane_fw_dart_count(&ane_h17_platform), 3U);
	KUNIT_EXPECT_EQ(test, p->dapf_count, 3);
	KUNIT_EXPECT_EQ(test, p->pmgr_sys, 0x9e0U);
	KUNIT_EXPECT_EQ(test, p->pmgr_cpu, 0xc000U);
	KUNIT_EXPECT_EQ(test, p->pmgr_subblock, 0xc020U);
	KUNIT_EXPECT_NOT_NULL(test, p->text_code_pin);
	KUNIT_EXPECT_LT(test, (u64)p->text_env[0].offset + p->text_env[0].size,
			(u64)p->text_env[1].offset + 1);
	KUNIT_EXPECT_LE(test, (u64)p->text_env[1].offset + p->text_env[1].size,
			p->preload_size[0]);
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(p, phys,
							    p->preload_size,
							    p->preload_dva));
	KUNIT_ASSERT_NOT_NULL(test, p->next_build);
	KUNIT_EXPECT_NULL(test, p->next_build->next_build);
	KUNIT_EXPECT_NOT_NULL(test, p->next_build->text_code_pin);
	KUNIT_EXPECT_NULL(test, p->next_build->text_pin);
	/* 26B7124 (J804, J833ct) shares 26B123's layout, with its own code pin */
	KUNIT_ASSERT_NOT_NULL(test, p->next_build->text_code_pin_alt);
	KUNIT_EXPECT_NE(test, memcmp(p->next_build->text_code_pin,
				     p->next_build->text_code_pin_alt,
				     SHA256_DIGEST_SIZE), 0);
	KUNIT_EXPECT_NULL(test, p->text_code_pin_alt);
	KUNIT_EXPECT_LT(test, (u64)p->next_build->text_env[0].offset +
			p->next_build->text_env[0].size,
			(u64)p->next_build->text_env[1].offset + 1);
	KUNIT_EXPECT_LE(test, (u64)p->next_build->text_env[1].offset +
			p->next_build->text_env[1].size,
			p->next_build->preload_size[0]);
	KUNIT_EXPECT_TRUE(test, ane_fw_preload_ranges_valid(p->next_build, phys,
							    p->next_build->preload_size,
							    p->next_build->preload_dva));
	KUNIT_EXPECT_FALSE(test, ane_fw_preload_ranges_valid(p, phys,
							     p->next_build->preload_size,
							     p->next_build->preload_dva));
}
#endif

static void ane_platform_legacy_reg_test(struct kunit *test)
{
	static const char * const split_names[] = { "engine", "pmgr", "engine-hi" };
	static const u32 h15_sizes[] = { 0x1800000, 0x18000, 0x7dc000 };
	static const u32 h16_sizes[] = { 0x1800000, 0x18000, 0x7b4000 };
	static const char * const plain_names[] = { "engine", "pmgr" };
	static const u32 plain_sizes[] = { 0x2000000, 0x18000 };
	const struct ane_fw_platform h15 = {
		.reg_names = split_names,
		.reg_sizes = h15_sizes,
		.reg_count = ARRAY_SIZE(split_names),
		.engine_hi_off = 0x1824000,
	};
	const struct ane_fw_platform h16 = {
		.reg_names = split_names,
		.reg_sizes = h16_sizes,
		.reg_count = ARRAY_SIZE(split_names),
		.engine_hi_off = 0x184c000,
	};
	const struct ane_fw_platform no_off = {
		.reg_names = split_names,
		.reg_sizes = h15_sizes,
		.reg_count = ARRAY_SIZE(split_names),
		.engine_hi_off = 0,
	};
	const struct ane_fw_platform ovf = {
		.reg_names = split_names,
		.reg_sizes = h15_sizes,
		.reg_count = ARRAY_SIZE(split_names),
		.engine_hi_off = U32_MAX,
	};
	const struct ane_fw_platform plain = {
		.reg_names = plain_names,
		.reg_sizes = plain_sizes,
		.reg_count = ARRAY_SIZE(plain_names),
	};
	const u64 h15_split[] = { 0x1800000, 0x18000, 0x7dc000 };
	const u64 h16_split[] = { 0x1800000, 0x18000, 0x7b4000 };
	const u64 legacy_ok[] = { 0x2000000, 0x18000, 0 };
	const u64 legacy_short[] = { 0x1800000, 0x18000, 0 };
	const u64 legacy_bad_pmgr[] = { 0x2000000, 0x10000, 0 };
	const u64 split_missing[] = { 0x1800000, 0x18000, 0 };

	/* Split form matches. */
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 3, false, true, h15_split), 0);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h16, 3, false, true, h16_split), 0);
	/* Legacy unsplit 32 MiB form matches both H14/H15 and H16 offsets. */
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 2, false, false, legacy_ok), 0);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h16, 2, false, false, legacy_ok), 0);
	/* Rejections: stray engine-hi, wrong engine size, extra reg, missing hi, bad pmgr. */
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 2, false, true, legacy_ok), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 2, false, false, legacy_short), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 2, false, false, legacy_bad_pmgr), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 2, true, false, legacy_ok), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 3, true, true, h15_split), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 3, false, false, split_missing), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, 1, false, false, legacy_ok), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&h15, -EINVAL, false, false, legacy_ok), -EINVAL);
	/* Missing engine_hi_off, overflow, and non-split tables refuse one-fewer-name form. */
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&no_off, 2, false, false, legacy_ok), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&ovf, 2, false, false, legacy_ok), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&plain, 2, false, false, legacy_ok), 0);
	KUNIT_EXPECT_EQ(test, ane_fw_platform_check_reg_sizes(&plain, 1, false, false, legacy_ok), -EINVAL);
}

static void ane_engine_chunk_test(struct kunit *test)
{
	u8 __iomem *b0 = (u8 __iomem *)0x10000000UL;
	u8 __iomem *b1 = (u8 __iomem *)0x20000000UL;
	const struct ane_engine_chunk chunks[2] = {
		{ .off = 0, .size = 0x1800000, .base = b0 },
		{ .off = 0x1824000, .size = 0x7dc000, .base = b1 },
	};
	u32 hi_off = 0;

	/* Lookup boundaries, gap, straddling, zero count, and overflow. */
	KUNIT_EXPECT_PTR_EQ(test, ane_engine_chunk_lookup(chunks, 2, 0, 4), (void __iomem *)b0);
	KUNIT_EXPECT_PTR_EQ(test, ane_engine_chunk_lookup(chunks, 2, 0x17ffffc, 4),
			    (void __iomem *)(b0 + 0x17ffffc));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 2, 0x17ffffd, 4));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 2, 0x1800000, 4));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 2, 0x1823ffc, 4));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 2, 0x1823ffe, 4));
	KUNIT_EXPECT_PTR_EQ(test, ane_engine_chunk_lookup(chunks, 2, 0x1824000, 4),
			    (void __iomem *)b1);
	KUNIT_EXPECT_PTR_EQ(test, ane_engine_chunk_lookup(chunks, 2, 0x1fffffc, 4),
			    (void __iomem *)(b1 + 0x7dbffc));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 2, 0x1fffffd, 4));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 2, 0x2000000, 4));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 1, 0x1824000, 4));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 0, 0, 4));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 2, 0, 0x1800001));
	KUNIT_EXPECT_NULL(test, ane_engine_chunk_lookup(chunks, 2, U32_MAX - 1, 4));

	/* Probe range validation for engine-hi. */
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x284000000ULL, 0x1800000,
							0x285824000ULL, 0x7dc000, &hi_off), 0);
	KUNIT_EXPECT_EQ(test, hi_off, 0x1824000U);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x1000, 0x1000, 0x2000, 0x1000, &hi_off), 0);
	KUNIT_EXPECT_EQ(test, hi_off, 0x1000U);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x1000, 0x1000, 0x1fff, 0x1000, &hi_off), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x2000, 0x1000, 0x1000, 0x1000, &hi_off), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x1000, 0, 0x2000, 0x1000, &hi_off), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x1000, 0x1000, 0x2000, 0, &hi_off), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x1000, (u64)U32_MAX + 1, 0x200000000ULL, 4, &hi_off), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x1000, 4, 0x2000, (u64)U32_MAX + 1, &hi_off), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x1000, 0x1000, 0x1000ULL + U32_MAX - 3, 4, &hi_off), -EINVAL);
	KUNIT_EXPECT_EQ(test, ane_engine_chunk_check_hi(0x1000, 0x1000, 0x1000ULL + U32_MAX - 4, 4, &hi_off), 0);
}

static struct kunit_case ane_fw_platform_cases[] = {
#if IS_BUILTIN(CONFIG_DRM_ACCEL_ANE) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_FW_KUNIT_TEST)
	KUNIT_CASE(ane_t8122_platform_test),
	KUNIT_CASE(ane_t6030_platform_test),
	KUNIT_CASE(ane_t6031_platform_test),
	KUNIT_CASE(ane_t8112_platform_test),
	KUNIT_CASE(ane_t8132_platform_test),
	KUNIT_CASE(ane_t8132_builds_test),
	KUNIT_CASE(ane_t6050_builds_test),
	KUNIT_CASE(ane_t8140_builds_test),
	KUNIT_CASE(ane_t8142_bridge_ops_test),
	KUNIT_CASE(ane_t8152_platform_test),
#endif
	KUNIT_CASE(ane_platform_legacy_reg_test),
	KUNIT_CASE(ane_engine_chunk_test),
	KUNIT_CASE(ane_platform_staged_bind_test),
	KUNIT_CASE(ane_platform_sleep_path_test),
	KUNIT_CASE(ane_preload_ranges_test),
	KUNIT_CASE(ane_preload_physical_order_test),
	KUNIT_CASE(ane_preload_layout_matches_test),
	{}
};

static struct kunit_suite ane_fw_platform_suite = {
	.name = "ane-fw-platform",
	.test_cases = ane_fw_platform_cases,
};

kunit_test_suite(ane_fw_platform_suite);

MODULE_DESCRIPTION("KUnit tests for ANE firmware preload range validation");
MODULE_LICENSE("Dual MIT/GPL");
