// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by apple-spmi-nvmem.c: the provider as the driver registers it, on a
 * register map in memory. Userspace cannot write the PMIC's registers through
 * the whole-device sysfs file, whatever force_ro says, while the kernel still
 * writes the cells its consumers declare.
 */
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/limits.h>
#include <linux/string.h>

#include "internals.h"

struct apple_spmi_nvmem_test {
	u8 regs[0x10000];
};

static int apple_spmi_nvmem_test_reg_read(void *context, unsigned int reg, unsigned int *val)
{
	struct apple_spmi_nvmem_test *t = context;

	*val = t->regs[reg];
	return 0;
}

static int apple_spmi_nvmem_test_reg_write(void *context, unsigned int reg, unsigned int val)
{
	struct apple_spmi_nvmem_test *t = context;

	t->regs[reg] = val;
	return 0;
}

/* The driver's register layout (apple_spmi_regmap_config), on the array above */
static const struct regmap_config apple_spmi_nvmem_test_regmap_config = {
	.reg_bits	= 16,
	.val_bits	= 8,
	.max_register	= 0xffff,
	.reg_read	= apple_spmi_nvmem_test_reg_read,
	.reg_write	= apple_spmi_nvmem_test_reg_write,
};

static struct nvmem_device *apple_spmi_nvmem_test_register(struct kunit *test,
							   struct apple_spmi_nvmem_test **regs)
{
	struct apple_spmi_nvmem_test *t;
	struct nvmem_device *nvmem;
	struct regmap *regmap;
	struct device *dev;

	dev = kunit_device_register(test, "apple-spmi-nvmem-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);

	regmap = devm_regmap_init(dev, NULL, t, &apple_spmi_nvmem_test_regmap_config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, regmap);

	nvmem = apple_spmi_nvmem_register(dev, regmap);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, nvmem);
	*regs = t;
	return nvmem;
}

/*
 * The whole-device file: root reads it, nobody writes it, not with read_only
 * cleared either, and force_ro is shown but cannot be stored.
 */
static void apple_spmi_nvmem_sysfs_read_only_test(struct kunit *test)
{
	u8 offset[6] = { 1, 2, 3, 4, 5, 6 }, out[6] = {};
	const struct attribute_group *group;
	const struct bin_attribute *raw;
	struct device_attribute *force_ro;
	struct apple_spmi_nvmem_test *t;
	struct nvmem_device *nvmem;
	struct kobject *kobj;
	int i;

	nvmem = apple_spmi_nvmem_test_register(test, &t);
	kobj = &nvmem->dev.kobj;
	KUNIT_ASSERT_NOT_NULL(test, nvmem->dev.groups);
	group = nvmem->dev.groups[0];
	raw = group->bin_attrs[0];
	KUNIT_ASSERT_STREQ(test, raw->attr.name, "nvmem");

	KUNIT_EXPECT_EQ(test, group->is_bin_visible(kobj, raw, 0), (umode_t)0400);

	t->regs[0x2100] = 0x5a;
	KUNIT_EXPECT_EQ(test, raw->write(NULL, kobj, raw, (char *)offset, 0x2100, sizeof(offset)),
			(ssize_t)-EPERM);
	KUNIT_EXPECT_EQ(test, t->regs[0x2100], 0x5a);

	for (i = 0; group->attrs[i]; i++)
		if (!strcmp(group->attrs[i]->name, "force_ro"))
			break;
	KUNIT_ASSERT_NOT_NULL(test, group->attrs[i]);
	KUNIT_EXPECT_EQ(test, group->is_visible(kobj, group->attrs[i], i), (umode_t)0444);
	force_ro = container_of(group->attrs[i], struct device_attribute, attr);
	KUNIT_EXPECT_EQ(test, force_ro->store(&nvmem->dev, force_ro, "0", 1), (ssize_t)-EPERM);

	/* As if read_only were cleared, by force_ro or otherwise */
	nvmem->read_only = false;
	KUNIT_EXPECT_EQ(test, group->is_bin_visible(kobj, raw, 0), (umode_t)0400);
	KUNIT_EXPECT_EQ(test, raw->write(NULL, kobj, raw, (char *)offset, 0x2100, sizeof(offset)),
			(ssize_t)-EPERM);
	KUNIT_EXPECT_EQ(test, t->regs[0x2100], 0x5a);

	KUNIT_EXPECT_EQ(test, raw->read(NULL, kobj, raw, (char *)out, 0x2100, sizeof(out)),
			(ssize_t)sizeof(out));
	KUNIT_EXPECT_EQ(test, out[0], 0x5a);
}

/*
 * The kernel's consumers still write their cells: a byte cell (the RTC offset)
 * and a bit-field cell sharing its byte (the panic count above the boot error
 * count).
 */
static void apple_spmi_nvmem_cell_write_test(struct kunit *test)
{
	struct nvmem_cell_info rtc_offset = {
		.name = "rtc-offset", .offset = 0x2100, .bytes = 6,
	};
	struct nvmem_cell_info panic_count = {
		.name = "panic-count", .offset = 0xf802, .bytes = 1, .bit_offset = 4, .nbits = 4,
	};
	u8 offset[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
	struct apple_spmi_nvmem_test *t;
	struct nvmem_device *nvmem;
	u8 count = 3;

	nvmem = apple_spmi_nvmem_test_register(test, &t);

	KUNIT_EXPECT_EQ(test, nvmem_device_cell_write(nvmem, &rtc_offset, offset), 6);
	KUNIT_EXPECT_MEMEQ(test, &t->regs[0x2100], offset, sizeof(offset));

	t->regs[0xf802] = 0x05;
	KUNIT_EXPECT_EQ(test, nvmem_device_cell_write(nvmem, &panic_count, &count), 1);
	KUNIT_EXPECT_EQ(test, t->regs[0xf802], 0x35);
}

/*
 * Raw kernel writes through nvmem_device_write() must honor nvmem->read_only
 * even when the provider supplies a reg_write callback.
 */
static void apple_spmi_nvmem_device_write_read_only_test(struct kunit *test)
{
	u8 payload[4] = { 0xaa, 0xbb, 0xcc, 0xdd };
	struct apple_spmi_nvmem_test *t;
	struct nvmem_device *nvmem;

	nvmem = apple_spmi_nvmem_test_register(test, &t);
	t->regs[0x2100] = 0x5a;

	nvmem->read_only = true;
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0x2100, sizeof(payload), payload),
			-EROFS);
	KUNIT_EXPECT_EQ(test, t->regs[0x2100], 0x5a);

	nvmem->read_only = false;
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0x2100, sizeof(payload), payload),
			(int)sizeof(payload));
	KUNIT_EXPECT_MEMEQ(test, &t->regs[0x2100], payload, sizeof(payload));
}

struct apple_spmi_id_test_ctrl {
	u8 id_bytes[APPLE_SPMI_PMIC_ID_SIZE];
	unsigned int read_calls;
	unsigned int write_calls;
	u8 last_opc;
	u8 last_sid;
	u16 last_addr;
	size_t last_len;
};

static int apple_spmi_id_test_read_cmd(struct spmi_controller *ctrl, u8 opc,
				       u8 sid, u16 saddr, u8 *buf, size_t len)
{
	struct apple_spmi_id_test_ctrl *ctx = spmi_controller_get_drvdata(ctrl);

	ctx->read_calls++;
	ctx->last_opc = opc;
	ctx->last_sid = sid;
	ctx->last_addr = saddr;
	ctx->last_len = len;
	if (opc != SPMI_CMD_EXT_READ || saddr >= APPLE_SPMI_PMIC_ID_SIZE ||
	    len > APPLE_SPMI_PMIC_ID_SIZE - saddr)
		return -EIO;
	memcpy(buf, &ctx->id_bytes[saddr], len);
	return 0;
}

static int apple_spmi_id_test_write_cmd(struct spmi_controller *ctrl, u8 opc,
					u8 sid, u16 saddr, const u8 *buf,
					size_t len)
{
	struct apple_spmi_id_test_ctrl *ctx = spmi_controller_get_drvdata(ctrl);

	ctx->write_calls++;
	return -EIO;
}

static void apple_spmi_id_test_put_sdev(void *data)
{
	spmi_device_put(data);
}

/*
 * Auxiliary read-only Maverick and Simetra endpoints expose only the 10-byte
 * identity window via a single extended SPMI read, rejecting out-of-bounds
 * kernel reads and every write path without issuing bus traffic.
 */
static void apple_spmi_nvmem_pmic_id_bounds_test(struct kunit *test)
{
	static const u8 expected[APPLE_SPMI_PMIC_ID_SIZE] = {
		0x41, 0x32, 0x10, 0x05, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc
	};
	u8 out[16] = {};
	u8 payload[4] = { 0xde, 0xad, 0xbe, 0xef };
	struct apple_spmi_id_test_ctrl *ctx;
	const struct attribute_group *group;
	const struct bin_attribute *raw;
	struct device_attribute *force_ro;
	struct spmi_controller *ctrl;
	struct nvmem_device *nvmem;
	struct spmi_device *sdev;
	struct device *ctrl_dev;
	struct device *nvmem_dev;
	struct kobject *kobj;
	int i;

	ctrl_dev = kunit_device_register(test, "apple-spmi-id-ctrl");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctrl_dev);

	ctrl = devm_spmi_controller_alloc(ctrl_dev, sizeof(*ctx));
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctrl));
	ctrl->read_cmd = apple_spmi_id_test_read_cmd;
	ctrl->write_cmd = apple_spmi_id_test_write_cmd;
	ctx = spmi_controller_get_drvdata(ctrl);
	memcpy(ctx->id_bytes, expected, sizeof(expected));

	sdev = spmi_device_alloc(ctrl);
	KUNIT_ASSERT_NOT_NULL(test, sdev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							apple_spmi_id_test_put_sdev,
							sdev), 0);
	sdev->usid = 0xf;

	nvmem_dev = kunit_device_register(test, "apple-spmi-id-nvmem");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, nvmem_dev);

	nvmem = apple_spmi_pmic_id_register(nvmem_dev, sdev);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, nvmem);

	kobj = &nvmem->dev.kobj;
	KUNIT_ASSERT_NOT_NULL(test, nvmem->dev.groups);
	group = nvmem->dev.groups[0];
	raw = group->bin_attrs[0];
	KUNIT_ASSERT_STREQ(test, raw->attr.name, "nvmem");

	KUNIT_EXPECT_EQ(test, nvmem->size, (size_t)APPLE_SPMI_PMIC_ID_SIZE);
	KUNIT_EXPECT_TRUE(test, nvmem->read_only);
	KUNIT_EXPECT_EQ(test, group->is_bin_visible(kobj, raw, 0), (umode_t)0400);
	KUNIT_EXPECT_EQ(test, group->bin_size(kobj, raw, 0), (size_t)APPLE_SPMI_PMIC_ID_SIZE);

	/* Full 10-byte sysfs read uses one extended SPMI read at offset 0. */
	KUNIT_EXPECT_EQ(test, raw->read(NULL, kobj, raw, (char *)out, 0,
					APPLE_SPMI_PMIC_ID_SIZE),
			(ssize_t)APPLE_SPMI_PMIC_ID_SIZE);
	KUNIT_EXPECT_MEMEQ(test, out, expected, APPLE_SPMI_PMIC_ID_SIZE);
	KUNIT_EXPECT_EQ(test, ctx->read_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_opc, (u8)SPMI_CMD_EXT_READ);
	KUNIT_EXPECT_EQ(test, ctx->last_sid, (u8)0xf);
	KUNIT_EXPECT_EQ(test, ctx->last_addr, (u16)0);
	KUNIT_EXPECT_EQ(test, ctx->last_len, (size_t)APPLE_SPMI_PMIC_ID_SIZE);

	/* Valid trailing 4-byte read from offset 6 issues one 4-byte SPMI read. */
	memset(out, 0, sizeof(out));
	KUNIT_EXPECT_EQ(test, raw->read(NULL, kobj, raw, (char *)out, 6, 4), (ssize_t)4);
	KUNIT_EXPECT_MEMEQ(test, out, &expected[6], 4);
	KUNIT_EXPECT_EQ(test, ctx->read_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->last_addr, (u16)6);
	KUNIT_EXPECT_EQ(test, ctx->last_len, (size_t)4);

	/* Unclamped raw->read past the 10-byte window fails before touching the bus. */
	KUNIT_EXPECT_EQ(test, raw->read(NULL, kobj, raw, (char *)out, 6, sizeof(out)),
			(ssize_t)-ERANGE);
	KUNIT_EXPECT_EQ(test, raw->read(NULL, kobj, raw, (char *)out,
					APPLE_SPMI_PMIC_ID_SIZE, 4), (ssize_t)-ERANGE);
	KUNIT_EXPECT_EQ(test, ctx->read_calls, 2U);

	/* Sysfs write and force_ro store are always denied. */
	KUNIT_EXPECT_EQ(test, raw->write(NULL, kobj, raw, (char *)payload, 0, sizeof(payload)),
			(ssize_t)-EPERM);
	for (i = 0; group->attrs[i]; i++)
		if (!strcmp(group->attrs[i]->name, "force_ro"))
			break;
	KUNIT_ASSERT_NOT_NULL(test, group->attrs[i]);
	force_ro = container_of(group->attrs[i], struct device_attribute, attr);
	KUNIT_EXPECT_EQ(test, force_ro->store(&nvmem->dev, force_ro, "0", 1), (ssize_t)-EPERM);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 0U);

	/* Kernel callers bypass sysfs size; out-of-bounds reads fail before bus I/O. */
	memset(out, 0, sizeof(out));
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 0, APPLE_SPMI_PMIC_ID_SIZE, out),
			APPLE_SPMI_PMIC_ID_SIZE);
	KUNIT_EXPECT_MEMEQ(test, out, expected, APPLE_SPMI_PMIC_ID_SIZE);
	KUNIT_EXPECT_EQ(test, ctx->read_calls, 3U);

	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 6, 4, out), 4);
	KUNIT_EXPECT_MEMEQ(test, out, &expected[6], 4);
	KUNIT_EXPECT_EQ(test, ctx->read_calls, 4U);

	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 0, 0, out), -EINVAL);
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, APPLE_SPMI_PMIC_ID_SIZE, 1, out), -ERANGE);
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 6, 5, out), -ERANGE);
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, UINT_MAX, 1, out), -ERANGE);
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 1, SIZE_MAX, out), -ERANGE);
	KUNIT_EXPECT_EQ(test, ctx->read_calls, 4U);

	/* Kernel writes fail under read_only and even if read_only were cleared. */
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0, sizeof(payload), payload), -EROFS);
	nvmem->read_only = false;
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0, sizeof(payload), payload), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, raw->write(NULL, kobj, raw, (char *)payload, 0, sizeof(payload)),
			(ssize_t)-EPERM);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 0U);
}

static void apple_spmi_nvmem_pmic_id_only_match_test(struct kunit *test)
{
	struct device_node np, child;
	struct property prop_compat, prop_ro;

	if (!IS_ENABLED(CONFIG_OF))
		kunit_skip(test, "CONFIG_OF is disabled");

	memset(&np, 0, sizeof(np));
	memset(&child, 0, sizeof(child));
	of_node_init(&np);
	of_node_init(&child);

	prop_ro = (struct property){
		.name = "read-only",
	};
	prop_compat = (struct property){
		.name = "compatible",
		.value = "apple,simetra-pmic\0apple,spmi-nvmem",
		.length = sizeof("apple,simetra-pmic\0apple,spmi-nvmem"),
		.next = &prop_ro,
	};
	np.properties = &prop_compat;

	KUNIT_EXPECT_TRUE(test, apple_spmi_pmic_id_only(&np));

	/* Child node disqualifies the ID-only path. */
	np.child = &child;
	KUNIT_EXPECT_FALSE(test, apple_spmi_pmic_id_only(&np));
	np.child = NULL;

	/* Missing read-only disqualifies the ID-only path. */
	prop_compat.next = NULL;
	KUNIT_EXPECT_FALSE(test, apple_spmi_pmic_id_only(&np));
	prop_compat.next = &prop_ro;

	/* Auxiliary Maverick matches when read-only and childless; primary with child does not. */
	prop_compat.value = "apple,maverick-pmic\0apple,spmi-nvmem";
	prop_compat.length = sizeof("apple,maverick-pmic\0apple,spmi-nvmem");
	KUNIT_EXPECT_TRUE(test, apple_spmi_pmic_id_only(&np));
	np.child = &child;
	KUNIT_EXPECT_FALSE(test, apple_spmi_pmic_id_only(&np));
	np.child = NULL;

	/* Other PMIC compatibles (such as primary Sera) keep the full regmap provider. */
	prop_compat.value = "apple,sera-pmic\0apple,spmi-nvmem";
	prop_compat.length = sizeof("apple,sera-pmic\0apple,spmi-nvmem");
	KUNIT_EXPECT_FALSE(test, apple_spmi_pmic_id_only(&np));

	KUNIT_EXPECT_FALSE(test, apple_spmi_pmic_id_only(NULL));
}

/*
 * The full 16-bit register file spans 0x0000..=0xffff (65536 bytes), so
 * register 0xffff must be readable and writable while 0x10000 is rejected,
 * and zero-byte reads/writes must return -EINVAL rather than succeeding.
 */
static void apple_spmi_nvmem_size_and_zero_len_test(struct kunit *test)
{
	const struct attribute_group *group;
	const struct bin_attribute *raw;
	struct apple_spmi_nvmem_test *t;
	struct nvmem_device *nvmem;
	struct kobject *kobj;
	u8 pair[2] = { 0x3c, 0xc3 };
	u8 out[2] = {};
	u8 byte = 0xa5;

	nvmem = apple_spmi_nvmem_test_register(test, &t);
	kobj = &nvmem->dev.kobj;
	KUNIT_ASSERT_NOT_NULL(test, nvmem->dev.groups);
	group = nvmem->dev.groups[0];
	raw = group->bin_attrs[0];

	KUNIT_EXPECT_EQ(test, nvmem->size, (size_t)0x10000);
	KUNIT_EXPECT_EQ(test, group->bin_size(kobj, raw, 0), (size_t)0x10000);

	/* Register 0xffff is accessible via both kernel API and sysfs read. */
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0xffff, 1, &byte), 1);
	KUNIT_EXPECT_EQ(test, t->regs[0xffff], byte);
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 0xffff, 1, out), 1);
	KUNIT_EXPECT_EQ(test, out[0], byte);

	out[0] = 0;
	KUNIT_EXPECT_EQ(test, raw->read(NULL, kobj, raw, (char *)out, 0xffff, 1),
			(ssize_t)1);
	KUNIT_EXPECT_EQ(test, out[0], byte);

	/* Two-byte access ending at 0xffff succeeds; past 0xffff fails with -ERANGE. */
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0xfffe, sizeof(pair), pair),
			(int)sizeof(pair));
	KUNIT_EXPECT_MEMEQ(test, &t->regs[0xfffe], pair, sizeof(pair));
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 0xfffe, sizeof(out), out),
			(int)sizeof(out));
	KUNIT_EXPECT_MEMEQ(test, out, pair, sizeof(pair));

	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 0x10000, 1, out), -ERANGE);
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0x10000, 1, &byte), -ERANGE);
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 0xffff, 2, out), -ERANGE);
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0xffff, 2, pair), -ERANGE);

	/* Zero-byte reads and writes are rejected with -EINVAL. */
	KUNIT_EXPECT_EQ(test, nvmem_device_read(nvmem, 0, 0, out), -EINVAL);
	KUNIT_EXPECT_EQ(test, nvmem_device_write(nvmem, 0, 0, &byte), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_spmi_nvmem_read(nvmem->priv, 0, out, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_spmi_nvmem_write(nvmem->priv, 0, &byte, 0), -EINVAL);
}

static struct kunit_case apple_spmi_nvmem_test_cases[] = {
	KUNIT_CASE(apple_spmi_nvmem_sysfs_read_only_test),
	KUNIT_CASE(apple_spmi_nvmem_cell_write_test),
	KUNIT_CASE(apple_spmi_nvmem_device_write_read_only_test),
	KUNIT_CASE(apple_spmi_nvmem_pmic_id_bounds_test),
	KUNIT_CASE(apple_spmi_nvmem_pmic_id_only_match_test),
	KUNIT_CASE(apple_spmi_nvmem_size_and_zero_len_test),
	{}
};

static struct kunit_suite apple_spmi_nvmem_test_suite = {
	.name = "apple-spmi-nvmem",
	.test_cases = apple_spmi_nvmem_test_cases,
};

kunit_test_suite(apple_spmi_nvmem_test_suite);
