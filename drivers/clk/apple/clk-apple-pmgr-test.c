// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for Apple Silicon PMGR peripheral clock provider.
 */

#include <kunit/test.h>
#include <linux/align.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "clk-apple-pmgr.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

struct adt_builder {
	u8 *buf;
	size_t cap;
	size_t pos;
};

static void adt_init(struct kunit *test, struct adt_builder *b, size_t cap)
{
	b->buf = kunit_kzalloc(test, cap, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, b->buf);
	b->cap = cap;
	b->pos = 0;
}

static void adt_put_node(struct kunit *test, struct adt_builder *b,
			 u32 nprops, u32 nchildren)
{
	KUNIT_ASSERT_LE(test, b->pos + APPLE_PMGR_ADT_HDR_SIZE, b->cap);
	put_unaligned_le32(nprops, b->buf + b->pos);
	put_unaligned_le32(nchildren, b->buf + b->pos + sizeof(u32));
	b->pos += APPLE_PMGR_ADT_HDR_SIZE;
}

static void adt_put_prop(struct kunit *test, struct adt_builder *b,
			 const char *name, const void *val, u32 len)
{
	size_t span = APPLE_PMGR_ADT_PROP_HDR_SIZE +
		      ALIGN((size_t)len, APPLE_PMGR_ADT_ALIGN);

	KUNIT_ASSERT_LT(test, strlen(name), APPLE_PMGR_ADT_PROP_NAME_SIZE);
	KUNIT_ASSERT_LE(test, b->pos + span, b->cap);
	strscpy((char *)(b->buf + b->pos), name, APPLE_PMGR_ADT_PROP_NAME_SIZE);
	put_unaligned_le32(len, b->buf + b->pos + APPLE_PMGR_ADT_PROP_NAME_SIZE);
	if (len)
		memcpy(b->buf + b->pos + APPLE_PMGR_ADT_PROP_HDR_SIZE, val, len);
	b->pos += span;
}

static void adt_put_str(struct kunit *test, struct adt_builder *b,
			const char *name, const char *str)
{
	adt_put_prop(test, b, name, str, strlen(str) + 1);
}

static void adt_put_u32(struct kunit *test, struct adt_builder *b,
			const char *name, u32 val)
{
	__le32 v = cpu_to_le32(val);

	adt_put_prop(test, b, name, &v, sizeof(v));
}

static void adt_put_u64(struct kunit *test, struct adt_builder *b,
			const char *name, u64 val)
{
	__le64 v = cpu_to_le64(val);

	adt_put_prop(test, b, name, &v, sizeof(v));
}

static void apple_pmgr_clk_test_parse_t8103(struct kunit *test)
{
	struct adt_builder b;
	struct apple_pmgr_clk_adt *adt;
	__le64 ranges[3] = {
		cpu_to_le64(0x0ULL),
		cpu_to_le64(0x200000000ULL),
		cpu_to_le64(0x100000000ULL),
	};
	__le32 freqs[5] = {
		cpu_to_le32(24000000U),
		cpu_to_le32(1600000000U),
		cpu_to_le32(600000000U),
		cpu_to_le32(120000000U),
		cpu_to_le32(900000000U),
	};
	__le64 regs[5] = {
		cpu_to_le64(0xa8000000016e3600ULL),
		cpu_to_le64(0x5400000000000000ULL),
		cpu_to_le64(0xac0000023b0400c8ULL),
		cpu_to_le64(0xac0000023b040104ULL),
		cpu_to_le64(0xb40000023b044000ULL),
	};
	__le32 nclk[5] = {
		cpu_to_le32(0), cpu_to_le32(0), cpu_to_le32(0),
		cpu_to_le32(2), cpu_to_le32(0),
	};
	__le64 pmgr_reg[6] = {
		cpu_to_le64(0x3b700000ULL), cpu_to_le64(0x8c000ULL),
		cpu_to_le64(0x3d280000ULL), cpu_to_le64(0x74000ULL),
		cpu_to_le64(0x3b000000ULL), cpu_to_le64(0x70000ULL),
	};
	__le32 scaler_ids[1] = { cpu_to_le32(258U) };
	__le32 spi4_ids[1] = { cpu_to_le32(259U) };
	__le32 i2c_ids[1] = { cpu_to_le32(4U) };

	adt = kunit_kzalloc(test, sizeof(*adt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adt);
	adt_init(test, &b, 4096);

	/* Root node */
	adt_put_node(test, &b, 2, 1);
	adt_put_str(test, &b, "name", "device-tree");
	adt_put_u32(test, &b, "#address-cells", 2);

	/* /arm-io with 4 children: pmgr (1 grandchild), scaler0, spi4, i2c0 */
	adt_put_node(test, &b, 7, 4);
	adt_put_str(test, &b, "name", "arm-io");
	adt_put_u32(test, &b, "#address-cells", 2);
	adt_put_u32(test, &b, "#size-cells", 2);
	adt_put_prop(test, &b, "ranges", ranges, sizeof(ranges));
	adt_put_prop(test, &b, "clock-frequencies", freqs, sizeof(freqs));
	adt_put_prop(test, &b, "clock-frequencies-regs", regs, sizeof(regs));
	adt_put_prop(test, &b, "clock-frequencies-nclk", nclk, sizeof(nclk));

	/* /arm-io/pmgr with grandchild clpc */
	adt_put_node(test, &b, 2, 1);
	adt_put_str(test, &b, "name", "pmgr");
	adt_put_prop(test, &b, "reg", pmgr_reg, sizeof(pmgr_reg));

	/* /arm-io/pmgr/clpc */
	adt_put_node(test, &b, 1, 0);
	adt_put_str(test, &b, "name", "clpc");

	/* /arm-io/scaler0 */
	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "scaler0");
	adt_put_prop(test, &b, "clock-ids", scaler_ids, sizeof(scaler_ids));

	/* /arm-io/spi4 */
	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "spi4");
	adt_put_prop(test, &b, "clock-ids", spi4_ids, sizeof(spi4_ids));

	/* /arm-io/i2c0 (low ID 4 ignored for table hints) */
	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "i2c0");
	adt_put_prop(test, &b, "clock-ids", i2c_ids, sizeof(i2c_ids));

	KUNIT_ASSERT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), 0);
	KUNIT_EXPECT_EQ(test, adt->die_count, 1U);
	KUNIT_EXPECT_EQ(test, adt->die_stride, APPLE_PMGR_CLK_DEFAULT_STRIDE);
	KUNIT_EXPECT_EQ(test, adt->num_clks, 5U);
	KUNIT_ASSERT_NOT_NULL(test, adt->freqs);
	KUNIT_ASSERT_NOT_NULL(test, adt->regs);
	KUNIT_ASSERT_NOT_NULL(test, adt->nclk);
	KUNIT_ASSERT_NOT_NULL(test, adt->hints);

	KUNIT_EXPECT_EQ(test, adt->freqs[0], 24000000U);
	KUNIT_EXPECT_EQ(test, adt->freqs[2], 600000000U);
	KUNIT_EXPECT_EQ(test, adt->freqs[3], 120000000U);
	KUNIT_EXPECT_EQ(test, adt->regs[2], 0xac0000023b0400c8ULL);
	KUNIT_EXPECT_EQ(test, adt->nclk[3], 2U);
	KUNIT_EXPECT_STREQ(test, adt->hints[0], "");
	KUNIT_EXPECT_STREQ(test, adt->hints[2], "scaler0");
	KUNIT_EXPECT_STREQ(test, adt->hints[3], "spi4");

	KUNIT_ASSERT_EQ(test, adt->num_apertures, 3U);
	KUNIT_EXPECT_EQ(test, adt->apertures[0].start, 0x23b700000ULL);
	KUNIT_EXPECT_EQ(test, adt->apertures[0].size, 0x8c000ULL);
	KUNIT_EXPECT_EQ(test, adt->apertures[2].start, 0x23b000000ULL);
	KUNIT_EXPECT_EQ(test, adt->apertures[2].size, 0x70000ULL);

	apple_pmgr_clk_free_adt(adt);
}

static void apple_pmgr_clk_test_parse_dual_die_and_pmgr_child(struct kunit *test)
{
	struct adt_builder b;
	struct apple_pmgr_clk_adt *adt;
	__le32 freqs[2] = { cpu_to_le32(24000000U), cpu_to_le32(500000000U) };
	__le64 pmgr_reg[2] = {
		cpu_to_le64(0x280600000ULL), cpu_to_le64(0x1fc000ULL),
	};

	adt = kunit_kzalloc(test, sizeof(*adt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adt);
	adt_init(test, &b, 2048);

	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "device-tree");

	adt_put_node(test, &b, 3, 1);
	adt_put_str(test, &b, "name", "arm-io");
	adt_put_u32(test, &b, "die-count", 2);
	adt_put_prop(test, &b, "clock-frequencies", freqs, sizeof(freqs));

	adt_put_node(test, &b, 3, 0);
	adt_put_str(test, &b, "name", "pmgr-child");
	adt_put_u64(test, &b, "die-stride", 0x4000000000ULL);
	adt_put_prop(test, &b, "reg", pmgr_reg, sizeof(pmgr_reg));

	KUNIT_ASSERT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), 0);
	KUNIT_EXPECT_EQ(test, adt->die_count, 2U);
	KUNIT_EXPECT_EQ(test, adt->die_stride, 0x4000000000ULL);
	KUNIT_EXPECT_EQ(test, adt->num_clks, 2U);
	KUNIT_EXPECT_NULL(test, adt->regs);
	KUNIT_EXPECT_NULL(test, adt->nclk);
	KUNIT_ASSERT_EQ(test, adt->num_apertures, 1U);
	KUNIT_EXPECT_EQ(test, adt->apertures[0].start, 0x280600000ULL);

	apple_pmgr_clk_free_adt(adt);
}

static void apple_pmgr_clk_test_parse_t6032_no_die_count(struct kunit *test)
{
	struct adt_builder b;
	struct apple_pmgr_clk_adt *adt;
	struct apple_pmgr_clk d0_clks[4] = {};
	struct apple_pmgr_clk d1_clks[4] = {};
	struct apple_pmgr_clk_die dies[2] = {
		{ .table_clks = d0_clks, .die_id = 0 },
		{ .table_clks = d1_clks, .die_id = 1 },
	};
	struct apple_pmgr_clk_provider prov = {
		.dies = dies,
		.first_die = 0,
		.multi_die_specifier = true,
	};
	__le64 ranges[3] = {
		cpu_to_le64(0x0ULL),
		cpu_to_le64(0x200000000ULL),
		cpu_to_le64(0x400000000ULL),
	};
	__le32 freqs[4] = {
		cpu_to_le32(24000000U),
		cpu_to_le32(300000000U),
		cpu_to_le32(600000000U),
		cpu_to_le32(648000000U),
	};
	__le32 scaler0_ids[1] = { cpu_to_le32(258U) };
	__le32 scaler2_ids[1] = { cpu_to_le32((1U << 28) | 258U) };
	__le32 jpeg2_ids[2] = {
		cpu_to_le32((1U << 28) | 257U),
		cpu_to_le32((1U << 28) | 259U),
	};
	__le32 bogus_ids[1] = { cpu_to_le32(0xffffffffU) };
	__le32 ref_die1_ids[1] = { cpu_to_le32((1U << 28) | APPLE_PMGR_CLK_REF_ID) };

	adt = kunit_kzalloc(test, sizeof(*adt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adt);

	/*
	 * T6032 single-tree ADT: /arm-io omits die-count, and die-1 devices
	 * appear in the same /arm-io tree with bit 28 set in clock-ids.
	 */
	adt_init(test, &b, 4096);
	adt_put_node(test, &b, 2, 1);
	adt_put_str(test, &b, "name", "device-tree");
	adt_put_u32(test, &b, "#address-cells", 2);

	adt_put_node(test, &b, 5, 4);
	adt_put_str(test, &b, "name", "arm-io");
	adt_put_u32(test, &b, "#address-cells", 2);
	adt_put_u32(test, &b, "#size-cells", 2);
	adt_put_prop(test, &b, "ranges", ranges, sizeof(ranges));
	adt_put_prop(test, &b, "clock-frequencies", freqs, sizeof(freqs));

	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "scaler0");
	adt_put_prop(test, &b, "clock-ids", scaler0_ids, sizeof(scaler0_ids));

	/* Same local ID as scaler0 (hint already occupied), die 1 in bit 28 */
	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "scaler2");
	adt_put_prop(test, &b, "clock-ids", scaler2_ids, sizeof(scaler2_ids));

	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "jpeg2");
	adt_put_prop(test, &b, "clock-ids", jpeg2_ids, sizeof(jpeg2_ids));

	/* Out-of-range sentinel must not inflate die_count */
	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "dummy");
	adt_put_prop(test, &b, "clock-ids", bogus_ids, sizeof(bogus_ids));

	KUNIT_ASSERT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), 0);
	KUNIT_EXPECT_EQ(test, adt->die_count, 2U);
	KUNIT_EXPECT_EQ(test, adt->num_clks, 4U);
	KUNIT_EXPECT_STREQ(test, adt->hints[2], "scaler0");
	KUNIT_EXPECT_STREQ(test, adt->hints[1], "jpeg2");
	KUNIT_EXPECT_STREQ(test, adt->hints[3], "jpeg2");

	/* Multi-die provider translates both die-0 and die-1 specifiers cleanly */
	prov.num_dies = adt->die_count;
	prov.num_table_clks = adt->num_clks;
	KUNIT_EXPECT_PTR_EQ(test, apple_pmgr_clk_xlate(&prov, 1, 258U), &d0_clks[2].hw);
	KUNIT_EXPECT_PTR_EQ(test, apple_pmgr_clk_xlate(&prov, 1, (1U << 28) | 258U),
			    &d1_clks[2].hw);
	KUNIT_EXPECT_PTR_EQ(test, apple_pmgr_clk_xlate(&prov, 1, (1U << 28) | 257U),
			    &d1_clks[1].hw);
	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 1, (2U << 28) | 258U)),
			-EINVAL);

	apple_pmgr_clk_free_adt(adt);

	/* Die-1 reference clock ID alone also raises die_count when table is absent */
	adt_init(test, &b, 1024);
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "device-tree");
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "arm-io");
	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "i2c-die1");
	adt_put_prop(test, &b, "clock-ids", ref_die1_ids, sizeof(ref_die1_ids));

	KUNIT_ASSERT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), 0);
	KUNIT_EXPECT_EQ(test, adt->die_count, 2U);
	KUNIT_EXPECT_EQ(test, adt->num_clks, 0U);
	apple_pmgr_clk_free_adt(adt);
}

static void apple_pmgr_clk_test_parse_malformed(struct kunit *test)
{
	struct adt_builder b;
	struct apple_pmgr_clk_adt *adt;
	u8 tiny[4] = {};
	__le32 freqs[2] = { cpu_to_le32(24000000U), cpu_to_le32(100000000U) };
	__le64 bad_regs[1] = { cpu_to_le64(0x0ULL) };
	__le32 bad_nclk[1] = { cpu_to_le32(1U) };
	unsigned int i;

	adt = kunit_kzalloc(test, sizeof(*adt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adt);

	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(NULL, 64, adt), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(tiny, sizeof(tiny), adt), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(tiny, APPLE_PMGR_ADT_MAX_SIZE + 1, adt),
			-EINVAL);

	/* Excessive property count */
	adt_init(test, &b, 64);
	adt_put_node(test, &b, APPLE_PMGR_ADT_MAX_PROPS + 1, 0);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), -E2BIG);

	/* Overflowing property length */
	adt_init(test, &b, 128);
	adt_put_node(test, &b, 1, 0);
	strscpy((char *)(b.buf + b.pos), "name", APPLE_PMGR_ADT_PROP_NAME_SIZE);
	put_unaligned_le32(0x7fffffffU, b.buf + b.pos + APPLE_PMGR_ADT_PROP_NAME_SIZE);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, 128, adt), -EINVAL);

	/* Missing /arm-io */
	adt_init(test, &b, 256);
	adt_put_node(test, &b, 1, 0);
	adt_put_str(test, &b, "name", "device-tree");
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), -ENOENT);

	/* die-count == 0 */
	adt_init(test, &b, 512);
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "device-tree");
	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "arm-io");
	adt_put_u32(test, &b, "die-count", 0);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), -EINVAL);

	/* Mismatched clock-frequencies-regs length */
	adt_init(test, &b, 512);
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "device-tree");
	adt_put_node(test, &b, 3, 0);
	adt_put_str(test, &b, "name", "arm-io");
	adt_put_prop(test, &b, "clock-frequencies", freqs, sizeof(freqs));
	adt_put_prop(test, &b, "clock-frequencies-regs", bad_regs, sizeof(bad_regs));
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), -EINVAL);

	/* Mismatched clock-frequencies-nclk length */
	adt_init(test, &b, 512);
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "device-tree");
	adt_put_node(test, &b, 3, 0);
	adt_put_str(test, &b, "name", "arm-io");
	adt_put_prop(test, &b, "clock-frequencies", freqs, sizeof(freqs));
	adt_put_prop(test, &b, "clock-frequencies-nclk", bad_nclk, sizeof(bad_nclk));
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), -EINVAL);

	/* Zero die-stride */
	adt_init(test, &b, 512);
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "device-tree");
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "arm-io");
	adt_put_node(test, &b, 2, 0);
	adt_put_str(test, &b, "name", "pmgr");
	adt_put_u64(test, &b, "die-stride", 0);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), -EINVAL);

	/* Excessive nesting depth */
	adt_init(test, &b, 4096);
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "device-tree");
	adt_put_node(test, &b, 1, 1);
	adt_put_str(test, &b, "name", "arm-io");
	for (i = 0; i < APPLE_PMGR_ADT_MAX_DEPTH; i++) {
		adt_put_node(test, &b, 1, 1);
		adt_put_str(test, &b, "name", "nested");
	}
	adt_put_node(test, &b, 1, 0);
	adt_put_str(test, &b, "name", "leaf");
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_parse_adt(b.buf, b.pos, adt), -E2BIG);
}

static void apple_pmgr_clk_test_resolve_provider_die(struct kunit *test)
{
	struct apple_pmgr_clk_adt *adt;
	u32 die = 99;

	adt = kunit_kzalloc(test, sizeof(*adt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adt);
	adt->die_count = 2;
	adt->die_stride = 0x2000000000ULL;
	adt->num_apertures = 3;
	adt->apertures[0] = (struct apple_pmgr_clk_aperture){
		.start = 0x28e080000ULL, .size = 0x1c000ULL,
	};
	adt->apertures[1] = (struct apple_pmgr_clk_aperture){
		.start = 0x28e580000ULL, .size = 0xc000ULL,
	};
	adt->apertures[2] = (struct apple_pmgr_clk_aperture){
		.start = 0x502280000ULL, .size = 0x100000ULL,
	};

	/* Die 0 primary aperture */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(adt, true,
								  0x28e080000ULL, &die), 0);
	KUNIT_EXPECT_EQ(test, die, 0U);

	/* Die 0 non-zero reg bank (T6040/T6041 pattern) */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(adt, true,
								  0x502280000ULL, &die), 0);
	KUNIT_EXPECT_EQ(test, die, 0U);

	/* Die 1 via die_stride (T6002 peripheral_clocks_die1 pattern) */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(adt, true,
								  0x228e080000ULL, &die), 0);
	KUNIT_EXPECT_EQ(test, die, 1U);

	/* No apple,pmgr phandle (T6032 / T8132) defaults to die 0 */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(adt, false, 0, &die), 0);
	KUNIT_EXPECT_EQ(test, die, 0U);

	/* Out-of-range physical address must fail instead of aliasing die 0 */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(adt, true,
								  0x628e080000ULL, &die), -ERANGE);

	/* Single-die always resolves to die 0 */
	adt->die_count = 1;
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(adt, true,
								  0x23b700000ULL, &die), 0);
	KUNIT_EXPECT_EQ(test, die, 0U);

	/* Missing ADT falls back to default die stride (t6002 degraded path) */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(NULL, false, 0, &die), 0);
	KUNIT_EXPECT_EQ(test, die, 0U);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(NULL, true,
								  0x28e080000ULL, &die), 0);
	KUNIT_EXPECT_EQ(test, die, 0U);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(NULL, true,
								  0x228e080000ULL, &die), 0);
	KUNIT_EXPECT_EQ(test, die, 1U);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_resolve_provider_die(NULL, true,
								  0x20000000000ULL, &die),
			-ERANGE);
}

static void apple_pmgr_clk_test_classify(struct kunit *test)
{
	static const struct apple_pmgr_clk_aperture aps[] = {
		{ .start = 0x23b000000ULL, .size = 0x70000ULL },
		{ .start = 0x23d200000ULL, .size = 0x80000ULL },
	};
	static const struct apple_pmgr_clk_aperture ncos[] = {
		{ .start = 0x23b044000ULL, .size = 0x14000ULL },
	};
	static const struct apple_pmgr_clk_aperture trunc_aps[] = {
		{ .start = 0x23b048000ULL, .size = sizeof(u32) },
	};
	static const struct apple_pmgr_clk_aperture overlap_aps[] = {
		{ .start = 0x23b048000ULL, .size = sizeof(u32) },
		{ .start = 0x23b048000ULL, .size = APPLE_PMGR_NCO_REGSIZE },
	};
	int ap_idx;

	/* Fixed rates (both older 0x9c and 13.5 0xa8 tags) */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(24000000U, 0xa8000000016e3600ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_FIXED);
	KUNIT_EXPECT_EQ(test, ap_idx, -1);

	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(32768U, 0x9c00000000008000ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_FIXED);

	/* Zero-rate entry with zero address is ADT_ONLY, not FIXED */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(0U, 0ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_ADT_ONLY);

	/* PLL indices */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(1600000000U, 0x5400000000000000ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_PLL);

	/* CLKCFG in SoC aperture (both 0xa0 and 0xac tags) */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(600000000U, 0xac0000023b0400c8ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_CLKCFG);
	KUNIT_EXPECT_EQ(test, ap_idx, 0);

	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(120000000U, 0xa00000023b040104ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_CLKCFG);
	KUNIT_EXPECT_EQ(test, ap_idx, 0);

	/* CLKCFG in AON aperture */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(23986176U, 0xad0000023d240038ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_CLKCFG);
	KUNIT_EXPECT_EQ(test, ap_idx, 1);

	/* NCO channel aligned inside apple,nco window */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(900000000U, 0xb40000023b048000ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_NCO);
	KUNIT_EXPECT_EQ(test, ap_idx, 0);

	/* NCO channel whose full register block overflows the PMGR aperture is rejected */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(900000000U, 0xb40000023b048000ULL, true,
						      trunc_aps, ARRAY_SIZE(trunc_aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_ADT_ONLY);
	KUNIT_EXPECT_EQ(test, ap_idx, -1);

	/* Overlapping full-size aperture still classifies the NCO channel cleanly */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(900000000U, 0xb40000023b048000ULL, true,
						      overlap_aps, ARRAY_SIZE(overlap_aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_NCO);
	KUNIT_EXPECT_EQ(test, ap_idx, 1);

	/* Unaligned address inside aperture rejected to ADT_ONLY */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(600000000U, 0xac0000023b0400c9ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_ADT_ONLY);
	KUNIT_EXPECT_EQ(test, ap_idx, -1);

	/* Address outside any known PMGR aperture rejected to ADT_ONLY */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(600000000U, 0xac00000299000000ULL, true,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_ADT_ONLY);

	/* Missing reg array always yields ADT_ONLY */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_classify(600000000U, 0, false,
						      aps, ARRAY_SIZE(aps),
						      ncos, ARRAY_SIZE(ncos), &ap_idx),
			APPLE_PMGR_CLK_ADT_ONLY);
}

static void apple_pmgr_clk_test_nco_calc_rate(struct kunit *test)
{
	struct apple_pmgr_clk_nco_tbl *tbl;

	tbl = kunit_kzalloc(test, sizeof(*tbl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tbl);
	apple_pmgr_clk_nco_init_tbl(tbl);

	/* Live T8103 J313 NCO channel register tuples at 900 MHz nco_ref */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_nco_calc_rate(tbl, 900000000UL,
							   0x0000074dU, 0x002bf200U, 0xfffd1200U),
			3072000UL);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_nco_calc_rate(tbl, 900000000UL,
							   0x0000045eU, 0x005ad200U, 0xff9f5200U),
			12288000UL);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_nco_calc_rate(tbl, 900000000UL,
							   0x00001bffU, 0x00033fb1U, 0xffffe638U),
			219513UL);

	/* Uninitialized / invalid accumulator increments yield 0 */
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_nco_calc_rate(tbl, 900000000UL, 0, 0, 0), 0UL);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_nco_calc_rate(tbl, 900000000UL,
							   0x0000074dU, BIT(31), 0xfffd1200U),
			0UL);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_nco_calc_rate(tbl, 900000000UL,
							   0x0000074dU, 0x002bf200U, BIT(31) - 1),
			0UL);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_nco_calc_rate(tbl, 0UL,
							   0x0000074dU, 0x002bf200U, 0xfffd1200U),
			0UL);
	KUNIT_EXPECT_EQ(test, apple_pmgr_clk_nco_calc_rate(NULL, 900000000UL,
							   0x0000074dU, 0x002bf200U, 0xfffd1200U),
			0UL);
}

static void apple_pmgr_clk_test_xlate(struct kunit *test)
{
	struct apple_pmgr_clk d0_clks[4] = {};
	struct apple_pmgr_clk d1_clks[4] = {};
	struct apple_pmgr_clk_die dies[2] = {
		{ .table_clks = d0_clks, .die_id = 0 },
		{ .table_clks = d1_clks, .die_id = 1 },
	};
	struct apple_pmgr_clk_provider prov = {
		.dies = dies,
		.first_die = 0,
		.num_dies = 1,
		.num_table_clks = 4,
		.multi_die_specifier = false,
	};
	struct clk_hw *hw;

	/* Single-die / per-die provider */
	KUNIT_EXPECT_PTR_EQ(test, apple_pmgr_clk_xlate(&prov, 1, 4), &dies[0].ref_clk.hw);
	KUNIT_EXPECT_PTR_EQ(test, apple_pmgr_clk_xlate(&prov, 1, 256), &d0_clks[0].hw);
	KUNIT_EXPECT_PTR_EQ(test, apple_pmgr_clk_xlate(&prov, 1, 259), &d0_clks[3].hw);

	/* Invalid cell count, low IDs, out-of-range IDs, and die bits on per-die provider */
	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 0, 4)), -EINVAL);
	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 2, 4)), -EINVAL);
	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 1, 0)), -ENOENT);
	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 1, 5)), -ENOENT);
	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 1, 255)), -ENOENT);
	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 1, 260)), -ENOENT);
	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 1, BIT(28) | 256)), -EINVAL);

	/* Multi-die specifier provider (T6032 ultra_clocks pattern) */
	prov.multi_die_specifier = true;
	prov.num_dies = 2;

	hw = apple_pmgr_clk_xlate(&prov, 1, 258);
	KUNIT_EXPECT_PTR_EQ(test, hw, &d0_clks[2].hw);

	hw = apple_pmgr_clk_xlate(&prov, 1, (1U << 28) | 258);
	KUNIT_EXPECT_PTR_EQ(test, hw, &d1_clks[2].hw);

	hw = apple_pmgr_clk_xlate(&prov, 1, (1U << 28) | 4);
	KUNIT_EXPECT_PTR_EQ(test, hw, &dies[1].ref_clk.hw);

	KUNIT_EXPECT_EQ(test, PTR_ERR(apple_pmgr_clk_xlate(&prov, 1, (2U << 28) | 258)), -EINVAL);
}

static void apple_pmgr_clk_test_sanitize_hint(struct kunit *test)
{
	char out[12];
	const char raw_no_nul[6] = { 's', 'p', 'i', '/', '4', '!' };

	apple_pmgr_clk_sanitize_hint(out, sizeof(out), "scaler0", 8);
	KUNIT_EXPECT_STREQ(test, out, "scaler0");

	apple_pmgr_clk_sanitize_hint(out, sizeof(out), "admac-aop@0", 12);
	KUNIT_EXPECT_STREQ(test, out, "admac-aop_0");

	apple_pmgr_clk_sanitize_hint(out, sizeof(out), raw_no_nul, sizeof(raw_no_nul));
	KUNIT_EXPECT_STREQ(test, out, "spi_4_");

	apple_pmgr_clk_sanitize_hint(out, sizeof(out), "very_long_device_name_here", 27);
	KUNIT_EXPECT_STREQ(test, out, "very_long_d");
}

static void apple_pmgr_clk_test_ccf_live_ops(struct kunit *test)
{
	struct apple_pmgr_clk_nco_tbl *nco_tbl;
	struct apple_pmgr_clk *fixed_clk, *cfg_clk, *nco_clk, *adt_clk;
	struct clk_init_data init = {};
	u32 mock_clkcfg = 0x80100100U;
	u32 mock_nco[5] = { 0x00000000U, 0x0000074dU, 0x002bf200U, 0xfffd1200U, 0x80000000U };
	struct clk *c;

	nco_tbl = kunit_kzalloc(test, sizeof(*nco_tbl), GFP_KERNEL);
	fixed_clk = kunit_kzalloc(test, sizeof(*fixed_clk), GFP_KERNEL);
	cfg_clk = kunit_kzalloc(test, sizeof(*cfg_clk), GFP_KERNEL);
	nco_clk = kunit_kzalloc(test, sizeof(*nco_clk), GFP_KERNEL);
	adt_clk = kunit_kzalloc(test, sizeof(*adt_clk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nco_tbl);
	KUNIT_ASSERT_NOT_NULL(test, fixed_clk);
	KUNIT_ASSERT_NOT_NULL(test, cfg_clk);
	KUNIT_ASSERT_NOT_NULL(test, nco_clk);
	KUNIT_ASSERT_NOT_NULL(test, adt_clk);
	apple_pmgr_clk_nco_init_tbl(nco_tbl);

	/* 1. Fixed 24 MHz reference clock */
	fixed_clk->selector = APPLE_PMGR_CLK_REF_ID;
	fixed_clk->kind = APPLE_PMGR_CLK_FIXED;
	fixed_clk->adt_rate = APPLE_PMGR_CLK_REF_RATE;
	init.name = "kunit_apple_pmgr_ref_4";
	init.ops = apple_pmgr_clk_get_ops(fixed_clk->kind, false, &init.flags);
	KUNIT_EXPECT_TRUE(test, !!(init.flags & CLK_IGNORE_UNUSED));
	fixed_clk->hw.init = &init;
	KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, &fixed_clk->hw), 0);

	c = clk_hw_get_clk(&fixed_clk->hw, "kunit-ref");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c);
	KUNIT_EXPECT_EQ(test, clk_get_rate(c), 24000000UL);
	KUNIT_EXPECT_EQ(test, clk_prepare_enable(c), 0);
	clk_disable_unprepare(c);
	clk_put(c);
	clk_hw_unregister(&fixed_clk->hw);

	/* 2. CLKCFG clock with live read-only MMIO enable tracking */
	cfg_clk->selector = 365;
	cfg_clk->kind = APPLE_PMGR_CLK_CLKCFG;
	cfg_clk->adt_rate = 600000000UL;
	cfg_clk->reg = (__force void __iomem *)&mock_clkcfg;
	memset(&init, 0, sizeof(init));
	init.name = "kunit_apple_pmgr_clkcfg_365";
	init.ops = apple_pmgr_clk_get_ops(cfg_clk->kind, true, &init.flags);
	KUNIT_EXPECT_TRUE(test, !!(init.flags & CLK_IGNORE_UNUSED));
	KUNIT_EXPECT_TRUE(test, !!(init.flags & CLK_GET_RATE_NOCACHE));
	cfg_clk->hw.init = &init;
	KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, &cfg_clk->hw), 0);

	c = clk_hw_get_clk(&cfg_clk->hw, "kunit-scaler");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c);
	KUNIT_EXPECT_EQ(test, clk_get_rate(c), 600000000UL);
	KUNIT_EXPECT_TRUE(test, clk_hw_is_enabled(&cfg_clk->hw));
	KUNIT_EXPECT_EQ(test, clk_prepare_enable(c), 0);
	clk_disable_unprepare(c);
	/* Non-destructive ops must leave hardware register bit 31 intact */
	KUNIT_EXPECT_EQ(test, mock_clkcfg, 0x80100100U);
	mock_clkcfg = 0x00100100U;
	KUNIT_EXPECT_FALSE(test, clk_hw_is_enabled(&cfg_clk->hw));
	clk_put(c);
	clk_hw_unregister(&cfg_clk->hw);

	/* 3. NCO clock with live read-only rate & enable tracking */
	nco_clk->selector = 411;
	nco_clk->kind = APPLE_PMGR_CLK_NCO;
	nco_clk->adt_rate = 900000000UL;
	nco_clk->reg = (__force void __iomem *)mock_nco;
	nco_clk->nco_tbl = nco_tbl;
	memset(&init, 0, sizeof(init));
	init.name = "kunit_apple_pmgr_nco_411";
	init.ops = apple_pmgr_clk_get_ops(nco_clk->kind, true, &init.flags);
	nco_clk->hw.init = &init;
	KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, &nco_clk->hw), 0);

	c = clk_hw_get_clk(&nco_clk->hw, "kunit-nco");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c);
	KUNIT_EXPECT_FALSE(test, clk_hw_is_enabled(&nco_clk->hw));
	KUNIT_EXPECT_EQ(test, clk_get_rate(c), 3072000UL);

	/* Live hardware reprogramming by clk-apple-nco is reflected immediately */
	mock_nco[0] = 0x80000000U;
	mock_nco[1] = 0x0000045eU;
	mock_nco[2] = 0x005ad200U;
	mock_nco[3] = 0xff9f5200U;
	KUNIT_EXPECT_TRUE(test, clk_hw_is_enabled(&nco_clk->hw));
	KUNIT_EXPECT_EQ(test, clk_get_rate(c), 12288000UL);
	clk_put(c);
	clk_hw_unregister(&nco_clk->hw);

	/* 4. ADT-only clock (M3 Ultra / M4 / M5 mode, no MMIO pointer) */
	adt_clk->selector = 417;
	adt_clk->kind = APPLE_PMGR_CLK_ADT_ONLY;
	adt_clk->adt_rate = 648000000UL;
	memset(&init, 0, sizeof(init));
	init.name = "kunit_apple_pmgr_adt_417";
	init.ops = apple_pmgr_clk_get_ops(adt_clk->kind, false, &init.flags);
	KUNIT_EXPECT_TRUE(test, !!(init.flags & CLK_IGNORE_UNUSED));
	adt_clk->hw.init = &init;
	KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, &adt_clk->hw), 0);

	c = clk_hw_get_clk(&adt_clk->hw, "kunit-adt");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c);
	KUNIT_EXPECT_EQ(test, clk_get_rate(c), 648000000UL);
	KUNIT_EXPECT_EQ(test, clk_prepare_enable(c), 0);
	clk_disable_unprepare(c);
	clk_put(c);
	clk_hw_unregister(&adt_clk->hw);
}

static void apple_pmgr_clk_test_calc_map_span(struct kunit *test)
{
	struct apple_pmgr_clk_aperture ap;
	u64 start = 0, end = 0;

	/* Reject aperture start + size u64 overflow. */
	ap = (struct apple_pmgr_clk_aperture){
		.start = U64_MAX - 0x1000ULL,
		.size = 0x2000ULL,
	};
	KUNIT_EXPECT_FALSE(test, apple_pmgr_clk_calc_map_span(&ap, ap.start,
							      ap.start + 4,
							      &start, &end));

	/* Reject zero-size aperture and out-of-range/inverted spans. */
	ap = (struct apple_pmgr_clk_aperture){
		.start = 0x23b700000ULL,
		.size = 0,
	};
	KUNIT_EXPECT_FALSE(test, apple_pmgr_clk_calc_map_span(&ap, ap.start,
							      ap.start + 4,
							      &start, &end));

	ap.size = 0x100000ULL;
	KUNIT_EXPECT_FALSE(test, apple_pmgr_clk_calc_map_span(&ap, ap.start + 8,
							      ap.start + 8,
							      &start, &end));
	KUNIT_EXPECT_FALSE(test, apple_pmgr_clk_calc_map_span(&ap, ap.start - 4,
							      ap.start + 4,
							      &start, &end));
	KUNIT_EXPECT_FALSE(test, apple_pmgr_clk_calc_map_span(&ap, ap.start,
							      ap.start + ap.size + 4,
							      &start, &end));

	/* Guard round_up(max_end, PAGE_SIZE) overflow near U64_MAX. */
	ap = (struct apple_pmgr_clk_aperture){
		.start = U64_MAX - ((u64)PAGE_SIZE - 1),
		.size = (u64)PAGE_SIZE - 1,
	};
	KUNIT_ASSERT_TRUE(test, apple_pmgr_clk_calc_map_span(&ap,
							     U64_MAX - 0x40ULL,
							     U64_MAX,
							     &start, &end));
	KUNIT_EXPECT_EQ(test, start, ap.start);
	KUNIT_EXPECT_EQ(test, end, U64_MAX);

	/* Valid T8103 PMGR aperture aligns to PAGE_SIZE within aperture bounds. */
	ap = (struct apple_pmgr_clk_aperture){
		.start = 0x23b700000ULL,
		.size = 0x100000ULL,
	};
	KUNIT_ASSERT_TRUE(test, apple_pmgr_clk_calc_map_span(&ap,
							     0x23b700200ULL,
							     0x23b700204ULL,
							     &start, &end));
	KUNIT_EXPECT_EQ(test, start, 0x23b700000ULL);
	KUNIT_EXPECT_EQ(test, end, 0x23b700000ULL + (u64)PAGE_SIZE);

	/* Sub-page aperture clamps aligned span to [ap.start, ap.start + ap.size). */
	ap = (struct apple_pmgr_clk_aperture){
		.start = 0x23b044100ULL,
		.size = 0x80ULL,
	};
	KUNIT_ASSERT_TRUE(test, apple_pmgr_clk_calc_map_span(&ap,
							     0x23b044110ULL,
							     0x23b044124ULL,
							     &start, &end));
	KUNIT_EXPECT_EQ(test, start, 0x23b044100ULL);
	KUNIT_EXPECT_EQ(test, end, 0x23b044180ULL);
}

static struct kunit_case apple_pmgr_clk_test_cases[] = {
	KUNIT_CASE(apple_pmgr_clk_test_parse_t8103),
	KUNIT_CASE(apple_pmgr_clk_test_parse_dual_die_and_pmgr_child),
	KUNIT_CASE(apple_pmgr_clk_test_parse_t6032_no_die_count),
	KUNIT_CASE(apple_pmgr_clk_test_parse_malformed),
	KUNIT_CASE(apple_pmgr_clk_test_resolve_provider_die),
	KUNIT_CASE(apple_pmgr_clk_test_classify),
	KUNIT_CASE(apple_pmgr_clk_test_nco_calc_rate),
	KUNIT_CASE(apple_pmgr_clk_test_xlate),
	KUNIT_CASE(apple_pmgr_clk_test_sanitize_hint),
	KUNIT_CASE(apple_pmgr_clk_test_ccf_live_ops),
	KUNIT_CASE(apple_pmgr_clk_test_calc_map_span),
	{}
};

static struct kunit_suite apple_pmgr_clk_test_suite = {
	.name = "apple-pmgr-clocks",
	.test_cases = apple_pmgr_clk_test_cases,
};

kunit_test_suite(apple_pmgr_clk_test_suite);

MODULE_DESCRIPTION("KUnit tests for Apple Silicon PMGR peripheral clocks");
MODULE_LICENSE("Dual MIT/GPL");
