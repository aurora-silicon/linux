// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by dockchannel-hid.c to exercise the probe-time GPIO check. */
#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/test.h>
#include <linux/gpio/driver.h>

OF_OVERLAY_DECLARE(dockchannel_hid_gpio_kunit);

struct dchid_gpio_test {
	struct gpio_chip gc;
	unsigned int requested;
	unsigned int freed;
};

static struct device_node *dchid_gpio_test_node(struct kunit *test, const char *path)
{
	struct device_node *np = of_find_node_by_path(path);

	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_put_kunit(test, np);
	return np;
}

static int dchid_gpio_test_request(struct gpio_chip *gc, unsigned int offset)
{
	struct dchid_gpio_test *ctx = gpiochip_get_data(gc);

	ctx->requested |= BIT(offset);
	return 0;
}

static void dchid_gpio_test_free(struct gpio_chip *gc, unsigned int offset)
{
	struct dchid_gpio_test *ctx = gpiochip_get_data(gc);

	ctx->freed |= BIT(offset);
}

static int dchid_gpio_test_get_direction(struct gpio_chip *gc, unsigned int offset)
{
	return GPIO_LINE_DIRECTION_IN;
}

static int dchid_gpio_test_direction_input(struct gpio_chip *gc, unsigned int offset)
{
	return 0;
}

static int dchid_gpio_test_get(struct gpio_chip *gc, unsigned int offset)
{
	return 0;
}

/* The controller has a node but no driver yet: probe has to wait for it. */
static void dchid_child_gpio_defer_test(struct kunit *test)
{
	struct device_node *np = dchid_gpio_test_node(test, "/dchid-gpio-kunit/enabled");

	KUNIT_EXPECT_EQ(test, dchid_check_child_gpios(np), -EPROBE_DEFER);
}

/* The driver ignores a disabled interface, so its lines must not hold up probe. */
static void dchid_child_gpio_disabled_test(struct kunit *test)
{
	struct device_node *np = dchid_gpio_test_node(test, "/dchid-gpio-kunit/disabled");

	KUNIT_EXPECT_EQ(test, dchid_check_child_gpios(np), 0);
}

/* With the controller there, every line is found and handed back. */
static void dchid_child_gpio_release_test(struct kunit *test)
{
	struct device_node *np = dchid_gpio_test_node(test, "/dchid-gpio-kunit/enabled");
	struct device_node *gpio = dchid_gpio_test_node(test, "/dchid-gpio-kunit/gpio");
	struct dchid_gpio_test *ctx;
	struct device *dev;

	/* Allocated before the device, so it outlives the chip on cleanup. */
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dev = kunit_device_register(test, "dchid-gpio");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ctx->gc.label = "dchid-gpio-kunit";
	ctx->gc.parent = dev;
	ctx->gc.fwnode = of_fwnode_handle(gpio);
	ctx->gc.owner = THIS_MODULE;
	ctx->gc.base = -1;
	ctx->gc.ngpio = 4;
	ctx->gc.request = dchid_gpio_test_request;
	ctx->gc.free = dchid_gpio_test_free;
	ctx->gc.get_direction = dchid_gpio_test_get_direction;
	ctx->gc.direction_input = dchid_gpio_test_direction_input;
	ctx->gc.get = dchid_gpio_test_get;
	KUNIT_ASSERT_EQ(test, devm_gpiochip_add_data(dev, &ctx->gc, ctx), 0);

	KUNIT_EXPECT_EQ(test, dchid_check_child_gpios(np), 0);
	KUNIT_EXPECT_EQ(test, ctx->requested, BIT(1) | BIT(2));
	KUNIT_EXPECT_EQ(test, ctx->freed, BIT(1) | BIT(2));
}

static int dchid_gpio_test_init(struct kunit *test)
{
	return of_overlay_apply_kunit(test, dockchannel_hid_gpio_kunit);
}

static struct kunit_case dchid_gpio_cases[] = {
	KUNIT_CASE(dchid_child_gpio_defer_test),
	KUNIT_CASE(dchid_child_gpio_disabled_test),
	KUNIT_CASE(dchid_child_gpio_release_test),
	{}
};

static struct kunit_suite dchid_gpio_suite = {
	.name = "dockchannel-hid-gpio",
	.init = dchid_gpio_test_init,
	.test_cases = dchid_gpio_cases,
};

kunit_test_suite(dchid_gpio_suite);
