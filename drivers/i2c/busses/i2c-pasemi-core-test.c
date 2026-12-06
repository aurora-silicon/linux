// SPDX-License-Identifier: GPL-2.0-only
/* Included by i2c-pasemi-core.c to exercise the real transfer entry points. */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/pm_domain.h>

struct pasemi_pm_test {
	struct pasemi_smbus smbus;
	int resume_error;
	int resumes;
};

static int pasemi_test_resume(struct device *dev)
{
	struct pasemi_pm_test *ctx = dev_get_drvdata(dev);

	ctx->resumes++;
	return ctx->resume_error;
}

static struct dev_pm_domain pasemi_test_domain = {
	.ops.runtime_resume = pasemi_test_resume,
};

static void pasemi_test_disable_pm(void *arg)
{
	struct device *dev = arg;

	pm_runtime_disable(dev);
	pm_runtime_dont_use_autosuspend(dev);
	dev->pm_domain = NULL;
}

static int pasemi_pm_test_init(struct kunit *test)
{
	struct pasemi_pm_test *ctx;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dev = kunit_device_register(test, "pasemi-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev_set_drvdata(dev, ctx);
	dev->pm_domain = &pasemi_test_domain;
	ctx->smbus.dev = dev;
	ctx->smbus.runtime_pm = true;
	ctx->smbus.adapter.algo_data = &ctx->smbus;
	/* A baseline reference of one prevents autosuspend racing assertions. */
	pm_runtime_set_autosuspend_delay(dev, -1);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	test->priv = ctx;
	return kunit_add_action_or_reset(test, pasemi_test_disable_pm, dev);
}

static void pasemi_i2c_resume_failure_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	struct i2c_msg msg = { .addr = 0x10 };

	ctx->resume_error = -EIO;
	/* ioaddr is NULL: neither path may access MMIO after a failed resume. */
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msg, 1), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->resumes, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->smbus.dev->power.usage_count), 1);
}

static void pasemi_smb_resume_failure_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	union i2c_smbus_data data;
	int ret;

	ctx->resume_error = -EIO;
	ret = pasemi_smb_xfer(&ctx->smbus.adapter, 0x10, 0, I2C_SMBUS_READ,
			      0, I2C_SMBUS_BYTE_DATA, &data);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, ctx->resumes, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->smbus.dev->power.usage_count), 1);
}

static void pasemi_test_mmio(struct kunit *test, u32 status)
{
	struct pasemi_pm_test *ctx = test->priv;
	void *regs = kunit_kzalloc(test, 0x30, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, regs);
	ctx->smbus.ioaddr = (void __iomem __force *)regs;
	iowrite32(status, ctx->smbus.ioaddr + REG_SMSTA);
}

static void pasemi_i2c_busy_failure_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	struct i2c_msg msg = { .addr = 0x10 };

	pasemi_test_mmio(test, SMSTA_XIP);
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msg, 1), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->resumes, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->smbus.dev->power.usage_count), 1);
}

static void pasemi_smb_invalid_failure_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	union i2c_smbus_data data;
	int ret;

	pasemi_test_mmio(test, SMSTA_MTE);
	ret = pasemi_smb_xfer(&ctx->smbus.adapter, 0x10, 0, I2C_SMBUS_READ,
			      0, -1, &data);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->resumes, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->smbus.dev->power.usage_count), 1);
}

static void pasemi_i2c_zero_len_write_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	u8 guard[2] = { 0x5a, 0xa5 };
	struct i2c_msg msg = {
		.addr = 0x10,
		.flags = 0,
		.len = 0,
		.buf = &guard[1],
	};

	pasemi_test_mmio(test, SMSTA_XEN | SMSTA_MTE);
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msg, 1), 1);
	/* Must emit START|addr|STOP without reading msg->buf[-1]. */
	KUNIT_ASSERT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO),
			(u32)(MTXFIFO_START | 0x20 | MTXFIFO_STOP));

	/* NULL and ZERO_SIZE_PTR (from i2c-dev I2C_RDWR) must not be dereferenced. */
	iowrite32(0, ctx->smbus.ioaddr + REG_MTXFIFO);
	msg.buf = NULL;
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msg, 1), 1);
	KUNIT_EXPECT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO),
			(u32)(MTXFIFO_START | 0x20 | MTXFIFO_STOP));

	iowrite32(0, ctx->smbus.ioaddr + REG_MTXFIFO);
	msg.buf = ZERO_SIZE_PTR;
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msg, 1), 1);
	KUNIT_EXPECT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO),
			(u32)(MTXFIFO_START | 0x20 | MTXFIFO_STOP));
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->smbus.dev->power.usage_count), 1);
}

static void pasemi_i2c_zero_len_read_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	struct i2c_msg msg = {
		.addr = 0x10,
		.flags = I2C_M_RD,
		.len = 0,
		.buf = NULL,
	};

	pasemi_test_mmio(test, SMSTA_XEN | SMSTA_MTE);
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msg, 1), 1);
	KUNIT_EXPECT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO),
			(u32)(MTXFIFO_START | 0x21 | MTXFIFO_STOP));
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->smbus.dev->power.usage_count), 1);
}

static void pasemi_i2c_oversized_read_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	u8 *buf = kunit_kzalloc(test, 512, GFP_KERNEL);
	u8 reg = 0x01;
	struct i2c_msg msgs[2] = {
		{ .addr = 0x10, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = 0x10, .flags = I2C_M_RD, .len = 256, .buf = buf },
	};

	KUNIT_ASSERT_NOT_NULL(test, buf);
	pasemi_test_mmio(test, SMSTA_XEN | SMSTA_MTE);

	/* Single read > 255 bytes must be rejected without touching MMIO or PM. */
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msgs[1], 1),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO), 0U);
	KUNIT_EXPECT_EQ(test, ctx->resumes, 0);

	/* 512-byte read (BIT(9) = MTXFIFO_STOP) must also be rejected. */
	msgs[1].len = 512;
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msgs[1], 1),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO), 0U);

	/* Combined write+read must reject before writing the first message. */
	msgs[1].len = 256;
	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, msgs, 2),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO), 0U);
	KUNIT_EXPECT_EQ(test, ctx->resumes, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->smbus.dev->power.usage_count), 1);
}

static void pasemi_i2c_max_read_len_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	u8 *buf = kunit_kzalloc(test, MTXFIFO_DATA_M, GFP_KERNEL);
	struct i2c_msg msg = {
		.addr = 0x10,
		.flags = I2C_M_RD,
		.len = MTXFIFO_DATA_M,
		.buf = buf,
	};

	KUNIT_ASSERT_NOT_NULL(test, buf);
	pasemi_test_mmio(test, SMSTA_XEN | SMSTA_MTE);
	iowrite32(0x42, ctx->smbus.ioaddr + REG_MRXFIFO);

	KUNIT_EXPECT_EQ(test, pasemi_i2c_xfer(&ctx->smbus.adapter, &msg, 1), 1);
	KUNIT_EXPECT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO),
			(u32)(MTXFIFO_DATA_M | MTXFIFO_READ | MTXFIFO_STOP));
	KUNIT_EXPECT_EQ(test, buf[0], 0x42);
	KUNIT_EXPECT_EQ(test, buf[MTXFIFO_DATA_M - 1], 0x42);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->smbus.dev->power.usage_count), 1);
}

static void pasemi_i2c_adapter_quirks_test(struct kunit *test)
{
	struct pasemi_pm_test *ctx = test->priv;
	u8 *buf = kunit_kzalloc(test, 256, GFP_KERNEL);
	struct i2c_msg msg = {
		.addr = 0x10,
		.flags = I2C_M_RD,
		.len = 256,
		.buf = buf,
	};
	int resumes_before;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	pasemi_test_mmio(test, SMSTA_XEN | SMSTA_MTE);
	KUNIT_ASSERT_EQ(test, pasemi_i2c_register_adapter(&ctx->smbus), 0);
	KUNIT_ASSERT_NOT_NULL(test, ctx->smbus.adapter.quirks);
	KUNIT_EXPECT_EQ(test, ctx->smbus.adapter.quirks->max_read_len,
			(u16)MTXFIFO_DATA_M);

	resumes_before = ctx->resumes;
	KUNIT_EXPECT_EQ(test, i2c_transfer(&ctx->smbus.adapter, &msg, 1),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ioread32(ctx->smbus.ioaddr + REG_MTXFIFO), 0U);
	KUNIT_EXPECT_EQ(test, ctx->resumes, resumes_before);
}

static struct kunit_case pasemi_pm_test_cases[] = {
	KUNIT_CASE(pasemi_i2c_resume_failure_test),
	KUNIT_CASE(pasemi_smb_resume_failure_test),
	KUNIT_CASE(pasemi_i2c_busy_failure_test),
	KUNIT_CASE(pasemi_smb_invalid_failure_test),
	KUNIT_CASE(pasemi_i2c_zero_len_write_test),
	KUNIT_CASE(pasemi_i2c_zero_len_read_test),
	KUNIT_CASE(pasemi_i2c_oversized_read_test),
	KUNIT_CASE(pasemi_i2c_max_read_len_test),
	KUNIT_CASE(pasemi_i2c_adapter_quirks_test),
	{}
};

static struct kunit_suite pasemi_pm_test_suite = {
	.name = "i2c-pasemi-runtime-pm",
	.init = pasemi_pm_test_init,
	.test_cases = pasemi_pm_test_cases,
};

kunit_test_suite(pasemi_pm_test_suite);
