// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */
#include <linux/ctype.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_net.h>
#include <linux/clk.h>

#include <defs.h>
#include "debug.h"
#include "core.h"
#include "common.h"
#include "of.h"

static int brcmf_of_parse_ccode_entry(const char *map,
				      struct brcmfmac_pd_cc_entry *entry)
{
	size_t len;
	s32 rev;

	if (!map)
		return -EINVAL;

	len = strlen(map);
	/* String format e.g. US-Q2-86 */
	if (len < 7 || map[2] != '-' || map[5] != '-')
		return -EINVAL;

	if (!isgraph(map[0]) || !isgraph(map[1]) ||
	    !isgraph(map[3]) || !isgraph(map[4]) ||
	    map[0] == '-' || map[1] == '-' ||
	    map[3] == '-' || map[4] == '-')
		return -EINVAL;

	/* Reject leading '+', whitespace, or trailing newline accepted by kstrtos32 */
	if (map[6] == '+' || isspace(map[6]) || map[len - 1] == '\n')
		return -EINVAL;

	if (kstrtos32(map + 6, 10, &rev) || rev < -1)
		return -EINVAL;

	memset(entry, 0, sizeof(*entry));
	entry->iso3166[0] = map[0];
	entry->iso3166[1] = map[1];
	entry->cc[0] = map[3];
	entry->cc[1] = map[4];
	entry->rev = rev;

	return 0;
}

static int brcmf_of_get_country_codes(struct device *dev,
				      struct brcmf_mp_device *settings)
{
	struct device_node *np = dev->of_node;
	struct brcmfmac_pd_cc_entry entry;
	struct brcmfmac_pd_cc *cc;
	int count;
	int valid = 0;
	int i;

	count = of_property_count_strings(np, "brcm,ccode-map");
	if (count <= 0) {
		/* If no explicit country code map is specified, check whether
		 * the trivial map should be used.
		 */
		settings->trivial_ccode_map =
			of_property_read_bool(np, "brcm,ccode-map-trivial");

		/* The property is optional, so return success if it doesn't
		 * exist or is empty. Otherwise propagate the error code.
		 */
		return (count == -EINVAL || count == 0) ? 0 : count;
	}

	cc = devm_kzalloc_flex(dev, *cc, table, count);
	if (!cc)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		const char *map;

		if (of_property_read_string_index(np, "brcm,ccode-map",
						  i, &map))
			continue;

		if (brcmf_of_parse_ccode_entry(map, &entry)) {
			brcmf_err("failed to read country map %s\n", map);
			continue;
		}

		cc->table[valid++] = entry;
		brcmf_dbg(INFO, "%s-%s-%d\n", entry.iso3166, entry.cc,
			  entry.rev);
	}

	if (!valid) {
		devm_kfree(dev, cc);
		settings->trivial_ccode_map =
			of_property_read_bool(np, "brcm,ccode-map-trivial");
		return 0;
	}

	cc->table_size = valid;
	settings->country_codes = cc;

	return 0;
}

static void brcmf_of_read_cal_blob(const struct device_node *np,
				   struct brcmf_mp_device *settings)
{
	const void *prop;
	int cal_size = 0;

	prop = of_get_property(np, "brcm,cal-blob", &cal_size);
	if (prop && cal_size > 0) {
		settings->cal_blob = prop;
		settings->cal_size = cal_size;
	} else {
		settings->cal_blob = NULL;
		settings->cal_size = 0;
	}
}

static char *brcmf_of_devm_kstrdup(struct device *dev, const char *s)
{
	return devm_kstrdup(dev, s, GFP_KERNEL);
}

static int brcmf_of_set_root_board_type(struct device *dev,
					const struct device_node *root,
					struct brcmf_mp_device *settings,
					char *(*dup)(struct device *dev,
						     const char *s))
{
	const char *tmp;
	char *board_type;

	if (!root || of_property_read_string_index(root, "compatible", 0, &tmp))
		return 0;

	/* get rid of '/' in the compatible string to be able to find the FW */
	board_type = dup(dev, tmp);
	if (!board_type)
		return -ENOMEM;

	strreplace(board_type, '/', '-');
	settings->board_type = board_type;

	return 0;
}

int brcmf_of_probe(struct device *dev, enum brcmf_bus_type bus_type,
		   struct brcmf_mp_device *settings)
{
	struct brcmfmac_sdio_pd *sdio = &settings->bus.sdio;
	struct device_node *root, *np = dev->of_node;
	struct of_phandle_args oirq;
	struct clk *clk;
	const char *prop;
	int irq;
	int err;
	u32 irqf;
	u32 val;

	/* Apple ARM64 platforms have their own idea of board type, passed in
	 * via the device tree. They also have an antenna SKU parameter
	 */
	err = of_property_read_string(np, "brcm,board-type", &prop);
	if (!err)
		settings->board_type = prop;

	if (!of_property_read_string(np, "apple,antenna-sku", &prop))
		settings->antenna_sku = prop;

	/* The WLAN calibration blob is normally stored in SROM, but Apple
	 * ARM64 platforms pass it via the DT instead.
	 */
	brcmf_of_read_cal_blob(np, settings);

	/* Set board-type to the first string of the machine compatible prop */
	if (err) {
		root = of_find_node_by_path("/");
		err = brcmf_of_set_root_board_type(dev, root, settings,
						   brcmf_of_devm_kstrdup);
		of_node_put(root);
		if (err)
			return err;
	}

	clk = devm_clk_get_optional_enabled_with_rate(dev, "lpo", 32768);
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	brcmf_dbg(INFO, "%s LPO clock\n", clk ? "enable" : "no");

	if (!np)
		return 0;

	/* The country code map applies to every bus, not only SDIO: Apple
	 * ARM64 platforms describe their PCIe chips with "pci14e4,..." only.
	 */
	err = brcmf_of_get_country_codes(dev, settings);
	if (err)
		brcmf_err("failed to get OF country code map (err=%d)\n", err);

	if (!of_device_is_compatible(np, "brcm,bcm4329-fmac"))
		return 0;

	err = of_get_mac_address(np, settings->mac);
	if (err == -EPROBE_DEFER)
		return err;

	if (bus_type != BRCMF_BUSTYPE_SDIO)
		return 0;

	if (of_property_read_u32(np, "brcm,drive-strength", &val) == 0)
		sdio->drive_strength = val;

	/* make sure there are interrupts defined in the node */
	if (of_irq_parse_one(np, 0, &oirq))
		return 0;

	irq = irq_create_of_mapping(&oirq);
	if (!irq) {
		brcmf_err("interrupt could not be mapped\n");
		return 0;
	}
	irqf = irq_get_trigger_type(irq);

	sdio->oob_irq_supported = true;
	sdio->oob_irq_nr = irq;
	sdio->oob_irq_flags = irqf;

	return 0;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/device.h>
#include <kunit/test.h>

static char *brcmf_of_test_dup_oom(struct device *dev, const char *s)
{
	return NULL;
}

static void brcmf_of_parse_ccode_entry_test(struct kunit *test)
{
	struct brcmfmac_pd_cc_entry entry;

	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-Q2-86", &entry), 0);
	KUNIT_EXPECT_STREQ(test, entry.iso3166, "US");
	KUNIT_EXPECT_STREQ(test, entry.cc, "Q2");
	KUNIT_EXPECT_EQ(test, entry.rev, 86);

	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("JP-JP-0", &entry), 0);
	KUNIT_EXPECT_EQ(test, entry.rev, 0);

	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-US--1", &entry), 0);
	KUNIT_EXPECT_EQ(test, entry.rev, -1);

	/* Trailing garbage, bad revisions, overflow, and malformed codes fail. */
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-Q2-86foo", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-Q2-86\n", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-Q2-bad", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-Q2--2", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			brcmf_of_parse_ccode_entry("US-Q2-99999999999999",
						   &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-Q2- 86", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-Q2-+86", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("--Q2-86", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US----86", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("  -Q2-86", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("US-Q2", &entry),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry("", &entry), -EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_of_parse_ccode_entry(NULL, &entry), -EINVAL);
}

static void brcmf_of_get_country_codes_compact_test(struct kunit *test)
{
	static const char mixed_map[] =
		"bad\0US-Q2-86\0US-Q2-86foo\0US-Q2-bad\0JP-JP-78";
	static const char invalid_map[] = "US-Q2-bad\0GB-E0-12extra";
	struct device *dev;
	struct device_node *np;
	struct property prop_map = {};
	struct property prop_trivial = {};
	struct brcmf_mp_device settings = {};

	dev = kunit_device_register(test, "brcmf-of-ccode");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	np = kunit_kzalloc(test, sizeof(*np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, np);
	dev->of_node = np;

	/* Mixed valid/malformed entries compact to only valid rows. */
	prop_map.name = "brcm,ccode-map";
	prop_map.value = (void *)mixed_map;
	prop_map.length = sizeof(mixed_map);
	np->properties = &prop_map;

	KUNIT_ASSERT_EQ(test, brcmf_of_get_country_codes(dev, &settings), 0);
	KUNIT_ASSERT_NOT_NULL(test, settings.country_codes);
	KUNIT_ASSERT_EQ(test, settings.country_codes->table_size, 2);
	KUNIT_EXPECT_STREQ(test, settings.country_codes->table[0].iso3166, "US");
	KUNIT_EXPECT_STREQ(test, settings.country_codes->table[0].cc, "Q2");
	KUNIT_EXPECT_EQ(test, settings.country_codes->table[0].rev, 86);
	KUNIT_EXPECT_STREQ(test, settings.country_codes->table[1].iso3166, "JP");
	KUNIT_EXPECT_STREQ(test, settings.country_codes->table[1].cc, "JP");
	KUNIT_EXPECT_EQ(test, settings.country_codes->table[1].rev, 78);

	/* All-invalid map must free table and fall back to trivial map flag. */
	memset(&settings, 0, sizeof(settings));
	prop_map.value = (void *)invalid_map;
	prop_map.length = sizeof(invalid_map);
	prop_trivial.name = "brcm,ccode-map-trivial";
	prop_map.next = &prop_trivial;

	KUNIT_ASSERT_EQ(test, brcmf_of_get_country_codes(dev, &settings), 0);
	KUNIT_EXPECT_NULL(test, settings.country_codes);
	KUNIT_EXPECT_TRUE(test, settings.trivial_ccode_map);

	/* Empty (zero-length) property must not install a 0-entry table. */
	memset(&settings, 0, sizeof(settings));
	prop_map.value = NULL;
	prop_map.length = 0;
	KUNIT_EXPECT_EQ(test, brcmf_of_get_country_codes(dev, &settings),
			-ENODATA);
	KUNIT_EXPECT_NULL(test, settings.country_codes);
	KUNIT_EXPECT_TRUE(test, settings.trivial_ccode_map);

	/* Missing property with trivial map enabled succeeds with NULL table. */
	memset(&settings, 0, sizeof(settings));
	np->properties = &prop_trivial;
	KUNIT_EXPECT_EQ(test, brcmf_of_get_country_codes(dev, &settings), 0);
	KUNIT_EXPECT_NULL(test, settings.country_codes);
	KUNIT_EXPECT_TRUE(test, settings.trivial_ccode_map);

	dev->of_node = NULL;
}

static void brcmf_of_cal_blob_and_root_board_type_test(struct kunit *test)
{
	static const u8 cal_data[4] = { 0x11, 0x22, 0x33, 0x44 };
	static const char compat_str[] = "apple,j313/rev1";
	struct device *dev;
	struct device_node *np, *root;
	struct property prop_cal = {};
	struct property prop_compat = {};
	struct brcmf_mp_device settings = {};

	dev = kunit_device_register(test, "brcmf-of-cal");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	np = kunit_kzalloc(test, sizeof(*np), GFP_KERNEL);
	root = kunit_kzalloc(test, sizeof(*root), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, np);
	KUNIT_ASSERT_NOT_NULL(test, root);

	/* Zero-length and negative-length cal-blob properties must be cleared. */
	settings.cal_blob = cal_data;
	settings.cal_size = 99;
	prop_cal.name = "brcm,cal-blob";
	prop_cal.value = (void *)cal_data;
	prop_cal.length = 0;
	np->properties = &prop_cal;
	brcmf_of_read_cal_blob(np, &settings);
	KUNIT_EXPECT_NULL(test, settings.cal_blob);
	KUNIT_EXPECT_EQ(test, settings.cal_size, 0);

	settings.cal_blob = cal_data;
	settings.cal_size = 99;
	prop_cal.length = -4;
	brcmf_of_read_cal_blob(np, &settings);
	KUNIT_EXPECT_NULL(test, settings.cal_blob);
	KUNIT_EXPECT_EQ(test, settings.cal_size, 0);

	/* Positive-length cal-blob is accepted verbatim. */
	prop_cal.length = sizeof(cal_data);
	brcmf_of_read_cal_blob(np, &settings);
	KUNIT_EXPECT_PTR_EQ(test, settings.cal_blob, (const void *)cal_data);
	KUNIT_EXPECT_EQ(test, settings.cal_size, (int)sizeof(cal_data));

	/* Missing root compatible returns 0 without aborting probe. */
	KUNIT_EXPECT_EQ(test,
			brcmf_of_set_root_board_type(dev, root, &settings,
						     brcmf_of_devm_kstrdup),
			0);
	KUNIT_EXPECT_NULL(test, settings.board_type);

	/* OOM in devm_kstrdup must propagate -ENOMEM instead of returning 0. */
	prop_compat.name = "compatible";
	prop_compat.value = (void *)compat_str;
	prop_compat.length = sizeof(compat_str);
	root->properties = &prop_compat;
	KUNIT_EXPECT_EQ(test,
			brcmf_of_set_root_board_type(dev, root, &settings,
						     brcmf_of_test_dup_oom),
			-ENOMEM);
	KUNIT_EXPECT_NULL(test, settings.board_type);

	/* Valid root compatible copies string and replaces '/' with '-'. */
	KUNIT_EXPECT_EQ(test,
			brcmf_of_set_root_board_type(dev, root, &settings,
						     brcmf_of_devm_kstrdup),
			0);
	KUNIT_ASSERT_NOT_NULL(test, settings.board_type);
	KUNIT_EXPECT_STREQ(test, settings.board_type, "apple,j313-rev1");
}

static struct kunit_case brcmf_of_test_cases[] = {
	KUNIT_CASE(brcmf_of_parse_ccode_entry_test),
	KUNIT_CASE(brcmf_of_get_country_codes_compact_test),
	KUNIT_CASE(brcmf_of_cal_blob_and_root_board_type_test),
	{}
};

static struct kunit_suite brcmf_of_test_suite = {
	.name = "brcmfmac-of",
	.test_cases = brcmf_of_test_cases,
};

kunit_test_suite(brcmf_of_test_suite);
#endif
