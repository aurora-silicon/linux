/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * KUnit tests for TAS2764 hwmon die temperature and fault reporting.
 */
#include <kunit/device.h>
#include <kunit/test.h>

struct tas2764_hwmon_test_regs {
	unsigned int temp;
	int read_err;
};

static int tas2764_hwmon_test_reg_read(void *context, unsigned int reg,
				       unsigned int *val)
{
	struct tas2764_hwmon_test_regs *regs = context;

	if (regs->read_err)
		return regs->read_err;

	if (reg == TAS2764_TEMP)
		*val = regs->temp;
	else
		*val = 0;

	return 0;
}

static int tas2764_hwmon_test_reg_write(void *context, unsigned int reg,
					unsigned int val)
{
	return 0;
}

static const struct regmap_config tas2764_hwmon_test_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xffff,
	.writeable_reg = tas2764_writeable_register,
	.volatile_reg = tas2764_volatile_register,
	.reg_read = tas2764_hwmon_test_reg_read,
	.reg_write = tas2764_hwmon_test_reg_write,
	.cache_type = REGCACHE_RBTREE,
};

struct tas2764_hwmon_test_ctx {
	struct device *dev;
	struct tas2764_priv tas2764;
	struct tas2764_hwmon_test_regs regs;
};

static struct tas2764_hwmon_test_ctx *
tas2764_hwmon_test_setup(struct kunit *test)
{
	struct tas2764_hwmon_test_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dev = kunit_device_register(test, "tas2764-hwmon-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctx->dev));

	ctx->tas2764.dev = ctx->dev;
	ctx->tas2764.devid = DEVID_TAS2764;
	ctx->tas2764.regmap = devm_regmap_init(ctx->dev, NULL, &ctx->regs,
					       &tas2764_hwmon_test_regmap_config);
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctx->tas2764.regmap));
	dev_set_drvdata(ctx->dev, &ctx->tas2764);

	return ctx;
}

static void tas2764_hwmon_temp_valid_clears_fault(struct kunit *test)
{
	struct tas2764_hwmon_test_ctx *ctx = tas2764_hwmon_test_setup(test);
	long val;

	ctx->regs.temp = 113;
	KUNIT_EXPECT_EQ(test,
			tas2764_hwmon_read(ctx->dev, hwmon_temp,
					   hwmon_temp_input, 0, &val),
			0);
	KUNIT_EXPECT_EQ(test, val, 20000L);

	val = 0x5a5a;
	KUNIT_EXPECT_EQ(test,
			tas2764_hwmon_read(ctx->dev, hwmon_temp,
					   hwmon_temp_fault, 0, &val),
			0);
	KUNIT_EXPECT_EQ(test, val, 0L);
}

static void tas2764_hwmon_temp_zero_reports_fault(struct kunit *test)
{
	struct tas2764_hwmon_test_ctx *ctx = tas2764_hwmon_test_setup(test);
	long val = 0;

	ctx->regs.temp = 0;
	KUNIT_EXPECT_EQ(test,
			tas2764_hwmon_read(ctx->dev, hwmon_temp,
					   hwmon_temp_input, 0, &val),
			-ENODATA);

	val = 0;
	KUNIT_EXPECT_EQ(test,
			tas2764_hwmon_read(ctx->dev, hwmon_temp,
					   hwmon_temp_fault, 0, &val),
			0);
	KUNIT_EXPECT_EQ(test, val, 1L);
}

static void tas2764_hwmon_temp_cache_only_reports_fault(struct kunit *test)
{
	struct tas2764_hwmon_test_ctx *ctx = tas2764_hwmon_test_setup(test);
	long val = 0;

	ctx->regs.temp = 113;
	regcache_cache_only(ctx->tas2764.regmap, true);

	KUNIT_EXPECT_EQ(test,
			tas2764_hwmon_read(ctx->dev, hwmon_temp,
					   hwmon_temp_input, 0, &val),
			-ENODATA);

	val = 0;
	KUNIT_EXPECT_EQ(test,
			tas2764_hwmon_read(ctx->dev, hwmon_temp,
					   hwmon_temp_fault, 0, &val),
			0);
	KUNIT_EXPECT_EQ(test, val, 1L);
}

static void tas2764_hwmon_temp_io_error_propagates(struct kunit *test)
{
	struct tas2764_hwmon_test_ctx *ctx = tas2764_hwmon_test_setup(test);
	long val = 0;

	ctx->regs.read_err = -EIO;
	KUNIT_EXPECT_EQ(test,
			tas2764_hwmon_read(ctx->dev, hwmon_temp,
					   hwmon_temp_input, 0, &val),
			-EIO);
	KUNIT_EXPECT_EQ(test,
			tas2764_hwmon_read(ctx->dev, hwmon_temp,
					   hwmon_temp_fault, 0, &val),
			-EIO);
}

static struct kunit_case tas2764_hwmon_test_cases[] = {
	KUNIT_CASE(tas2764_hwmon_temp_valid_clears_fault),
	KUNIT_CASE(tas2764_hwmon_temp_zero_reports_fault),
	KUNIT_CASE(tas2764_hwmon_temp_cache_only_reports_fault),
	KUNIT_CASE(tas2764_hwmon_temp_io_error_propagates),
	{}
};

static struct kunit_suite tas2764_hwmon_test_suite = {
	.name = "tas2764-hwmon",
	.test_cases = tas2764_hwmon_test_cases,
};

kunit_test_suite(tas2764_hwmon_test_suite);
