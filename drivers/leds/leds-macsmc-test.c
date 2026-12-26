// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the MagSafe LED driver: the ACLC value each colour gives, and
 * when the LED is left to the firmware.
 *
 * Static stubs replace the SMC accesses (see MFD_MACSMC_KUNIT_TEST). They only
 * act in the test's own thread, so the cases call the driver's callbacks where
 * the LED core would use its workqueue.
 *
 * Included by leds-macsmc.c.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>

struct macsmc_led_test {
	struct apple_smc smc;
	u8 shmem[256];
	struct macsmc_led *led;
	bool has_key;
	int write_ret;
	unsigned int writes;
	u8 last;
};

static int macsmc_led_test_key_info(struct apple_smc *smc, smc_key key,
				    struct apple_smc_key_info *info)
{
	struct macsmc_led_test *ctx = container_of(smc, struct macsmc_led_test, smc);

	KUNIT_EXPECT_EQ(kunit_get_current_test(), key, SMC_KEY(ACLC));
	return ctx->has_key ? 0 : -ENOENT;
}

static int macsmc_led_test_write(struct apple_smc *smc, smc_key key, const void *buf, size_t size)
{
	struct macsmc_led_test *ctx = container_of(smc, struct macsmc_led_test, smc);
	struct kunit *test = kunit_get_current_test();

	KUNIT_EXPECT_EQ(test, key, SMC_KEY(ACLC));
	KUNIT_EXPECT_EQ(test, size, 1);
	ctx->writes++;
	ctx->last = *(const u8 *)buf;
	return ctx->write_ret;
}

/* What .remove does before the LED is unregistered */
static void macsmc_led_test_release(void *data)
{
	struct macsmc_led_test *ctx = data;

	ctx->write_ret = 0;
	macsmc_led_release(ctx->led, true);
}

static struct macsmc_led_test *macsmc_led_test_ctx(struct kunit *test, bool has_key)
{
	struct macsmc_led_test *ctx;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mutex_init(&ctx->smc.mutex);
	spin_lock_init(&ctx->smc.lock);
	ctx->smc.shmem.iomem = (void __force __iomem *)ctx->shmem;
	ctx->has_key = has_key;
	kunit_activate_static_stub(test, apple_smc_get_key_info, macsmc_led_test_key_info);
	kunit_activate_static_stub(test, apple_smc_write, macsmc_led_test_write);

	dev = kunit_device_register(test, "macsmc-led-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ctx->led = macsmc_led_register(dev, &ctx->smc);
	return ctx;
}

static struct macsmc_led_test *macsmc_led_test_setup(struct kunit *test)
{
	struct macsmc_led_test *ctx = macsmc_led_test_ctx(test, true);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->led);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, macsmc_led_test_release, ctx), 0);
	/* The cases count from here, without the write of the probe */
	ctx->writes = 0;
	return ctx;
}

static int macsmc_led_test_set(struct macsmc_led_test *ctx, unsigned int green,
			       unsigned int amber, enum led_brightness brightness)
{
	ctx->led->subleds[MACSMC_LED_GREEN].intensity = green;
	ctx->led->subleds[MACSMC_LED_AMBER].intensity = amber;
	return macsmc_led_brightness_set(&ctx->led->mc.led_cdev, brightness);
}

#define EXPECT_ACLC(test, ctx, count, value) do {		\
	KUNIT_EXPECT_EQ(test, (ctx)->writes, count);		\
	KUNIT_EXPECT_EQ(test, (ctx)->last, value);		\
} while (0)

static void macsmc_led_test_no_key(struct kunit *test)
{
	struct macsmc_led_test *ctx = macsmc_led_test_ctx(test, false);

	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(ctx->led), -ENODEV);
	KUNIT_EXPECT_EQ(test, ctx->writes, 0);
}

/* An earlier kernel may have left a colour behind: probe hands the LED back once */
static void macsmc_led_test_probe_hands_back(struct kunit *test)
{
	struct macsmc_led_test *ctx = macsmc_led_test_ctx(test, true);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->led);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, macsmc_led_test_release, ctx), 0);
	KUNIT_EXPECT_PTR_EQ(test, ctx->led->mc.led_cdev.trigger, &ctx->led->trigger);
	KUNIT_EXPECT_TRUE(test, ctx->led->automatic);
	EXPECT_ACLC(test, ctx, 1, ACLC_FIRMWARE);
	macsmc_led_release(ctx->led, true);
	macsmc_led_release(ctx->led, false);
	EXPECT_ACLC(test, ctx, 1, ACLC_FIRMWARE);
}

static void macsmc_led_test_colors(struct kunit *test)
{
	struct macsmc_led_test *ctx = macsmc_led_test_setup(test);

	macsmc_led_trigger_deactivate(&ctx->led->mc.led_cdev);
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 1, 0, 1), 0);
	EXPECT_ACLC(test, ctx, 1, ACLC_GREEN);
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 0, 1, 1), 0);
	EXPECT_ACLC(test, ctx, 2, ACLC_AMBER);
	/* Amber wins, and the same value is not written again */
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 1, 1, 1), 0);
	EXPECT_ACLC(test, ctx, 2, ACLC_AMBER);
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 1, 1, 0), 0);
	EXPECT_ACLC(test, ctx, 3, ACLC_OFF);
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 0, 0, 1), 0);
	EXPECT_ACLC(test, ctx, 3, ACLC_OFF);
}

static void macsmc_led_test_trigger(struct kunit *test)
{
	struct macsmc_led_test *ctx = macsmc_led_test_setup(test);
	struct led_classdev *cdev = &ctx->led->mc.led_cdev;

	/* The firmware keeps the LED while the trigger is active */
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 0, 1, 1), 0);
	KUNIT_EXPECT_EQ(test, ctx->writes, 0);

	macsmc_led_trigger_deactivate(cdev);
	KUNIT_EXPECT_EQ(test, ctx->writes, 0);
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 0, 1, 1), 0);
	EXPECT_ACLC(test, ctx, 1, ACLC_AMBER);
	KUNIT_EXPECT_EQ(test, macsmc_led_trigger_activate(cdev), 0);
	EXPECT_ACLC(test, ctx, 2, ACLC_FIRMWARE);
}

static void macsmc_led_test_sleep(struct kunit *test)
{
	struct macsmc_led_test *ctx = macsmc_led_test_setup(test);

	macsmc_led_trigger_deactivate(&ctx->led->mc.led_cdev);
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 1, 0, 1), 0);
	EXPECT_ACLC(test, ctx, 1, ACLC_GREEN);

	macsmc_led_release(ctx->led, true);
	EXPECT_ACLC(test, ctx, 2, ACLC_FIRMWARE);
	/* A late change waits for the resume */
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 0, 1, 1), 0);
	EXPECT_ACLC(test, ctx, 2, ACLC_FIRMWARE);

	macsmc_led_release(ctx->led, false);
	EXPECT_ACLC(test, ctx, 3, ACLC_AMBER);
}

/* A failed write may or may not have reached the SMC, so the next one is sent */
static void macsmc_led_test_failed_write(struct kunit *test)
{
	struct macsmc_led_test *ctx = macsmc_led_test_setup(test);

	macsmc_led_trigger_deactivate(&ctx->led->mc.led_cdev);
	ctx->write_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 0, 1, 1), -ETIMEDOUT);
	EXPECT_ACLC(test, ctx, 1, ACLC_AMBER);

	ctx->write_ret = 0;
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 0, 1, 1), 0);
	EXPECT_ACLC(test, ctx, 2, ACLC_AMBER);
}

/*
 * An error would make the LED core drop the trigger and turn the LED off: the
 * trigger stays, and the next suspend hands the LED back.
 */
static void macsmc_led_test_failed_trigger(struct kunit *test)
{
	struct macsmc_led_test *ctx = macsmc_led_test_setup(test);
	struct led_classdev *cdev = &ctx->led->mc.led_cdev;

	macsmc_led_trigger_deactivate(cdev);
	KUNIT_EXPECT_EQ(test, macsmc_led_test_set(ctx, 0, 1, 1), 0);
	EXPECT_ACLC(test, ctx, 1, ACLC_AMBER);

	ctx->write_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, macsmc_led_trigger_activate(cdev), 0);
	EXPECT_ACLC(test, ctx, 2, ACLC_FIRMWARE);
	KUNIT_EXPECT_TRUE(test, ctx->led->automatic);

	ctx->write_ret = 0;
	macsmc_led_release(ctx->led, true);
	EXPECT_ACLC(test, ctx, 3, ACLC_FIRMWARE);
	macsmc_led_release(ctx->led, false);
	EXPECT_ACLC(test, ctx, 3, ACLC_FIRMWARE);
}

static struct kunit_case macsmc_led_test_cases[] = {
	KUNIT_CASE(macsmc_led_test_no_key),
	KUNIT_CASE(macsmc_led_test_probe_hands_back),
	KUNIT_CASE(macsmc_led_test_colors),
	KUNIT_CASE(macsmc_led_test_trigger),
	KUNIT_CASE(macsmc_led_test_sleep),
	KUNIT_CASE(macsmc_led_test_failed_write),
	KUNIT_CASE(macsmc_led_test_failed_trigger),
	{}
};

static struct kunit_suite macsmc_led_test_suite = {
	.name = "macsmc-led",
	.test_cases = macsmc_led_test_cases,
};
kunit_test_suite(macsmc_led_test_suite);
