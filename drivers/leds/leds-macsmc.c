// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Apple SMC MagSafe connector LED
 *
 * The SMC firmware drives the LED in the MagSafe plug itself: amber while the
 * battery charges, green when it does not. Its ACLC key overrides that with a
 * fixed state, and writing 0 hands the LED back to the firmware. The LED has a
 * green and an amber colour and no brightness steps, and shows one colour at a
 * time.
 *
 * The key is absent on machines without a MagSafe LED.
 */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/led-class-multicolor.h>
#include <linux/leds.h>
#include <linux/mfd/macsmc.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm.h>

/*
 * ACLC values. The SMC also has blinking and one-shot error patterns, which are
 * not used here.
 */
#define ACLC_FIRMWARE	0
#define ACLC_OFF	1
#define ACLC_GREEN	3
#define ACLC_AMBER	4

/* No ACLC value: nothing written yet, or the last write failed */
#define ACLC_UNKNOWN	(-1)

enum {
	MACSMC_LED_GREEN,
	MACSMC_LED_AMBER,
	MACSMC_LED_COLORS
};

struct macsmc_led {
	struct device *dev;
	struct apple_smc *smc;
	struct led_classdev_mc mc;
	struct mc_subled subleds[MACSMC_LED_COLORS];
	/* Hands the LED to the firmware. The type makes it private to this LED. */
	struct led_trigger trigger;
	struct led_hw_trigger_type trigger_type;

	/* Serializes the ACLC writes and the state below */
	struct mutex lock;
	/* The state the LED class asked for */
	u8 wanted;
	/*
	 * Last value written. Kept here because the key cannot be read back: it
	 * returns the previous value right after a write, and the state the
	 * firmware chose once the LED is handed back.
	 */
	int written;
	/* The macsmc-auto trigger is active */
	bool automatic;
	/* The system sleeps or the driver goes away */
	bool released;
};

static struct macsmc_led *macsmc_led_from_cdev(struct led_classdev *cdev)
{
	return container_of(lcdev_to_mccdev(cdev), struct macsmc_led, mc);
}

/* Bring the SMC in line with the state, writing only when the value changes */
static int macsmc_led_sync(struct macsmc_led *led)
{
	u8 val = led->automatic || led->released ? ACLC_FIRMWARE : led->wanted;
	int ret;

	lockdep_assert_held(&led->lock);

	if (led->written == val)
		return 0;

	ret = apple_smc_write_u8(led->smc, SMC_KEY(ACLC), val);
	led->written = ret < 0 ? ACLC_UNKNOWN : val;
	return ret < 0 ? ret : 0;
}

static int macsmc_led_brightness_set(struct led_classdev *cdev, enum led_brightness brightness)
{
	struct macsmc_led *led = macsmc_led_from_cdev(cdev);

	guard(mutex)(&led->lock);

	led_mc_calc_color_components(&led->mc, brightness);
	/* One colour at a time: amber wins when both are asked for */
	if (led->subleds[MACSMC_LED_AMBER].brightness)
		led->wanted = ACLC_AMBER;
	else if (led->subleds[MACSMC_LED_GREEN].brightness)
		led->wanted = ACLC_GREEN;
	else
		led->wanted = ACLC_OFF;

	return macsmc_led_sync(led);
}

static int macsmc_led_trigger_activate(struct led_classdev *cdev)
{
	struct macsmc_led *led = macsmc_led_from_cdev(cdev);
	int ret;

	guard(mutex)(&led->lock);
	led->automatic = true;
	ret = macsmc_led_sync(led);
	/*
	 * Not returned: the LED core would drop the trigger and turn the LED
	 * off. The next suspend, resume or shutdown writes the key again.
	 */
	if (ret)
		dev_warn(led->dev, "failed to hand back the LED: %d\n", ret);
	return 0;
}

/* Writes nothing: the LED core sets the brightness next */
static void macsmc_led_trigger_deactivate(struct led_classdev *cdev)
{
	struct macsmc_led *led = macsmc_led_from_cdev(cdev);

	guard(mutex)(&led->lock);
	led->automatic = false;
}

static bool macsmc_led_trigger_hw_offloaded(struct led_classdev *cdev)
{
	return true;
}

/* Give the LED to the firmware, or take it back in the state last asked for */
static void macsmc_led_release(struct macsmc_led *led, bool release)
{
	int ret;

	guard(mutex)(&led->lock);
	led->released = release;
	ret = macsmc_led_sync(led);
	if (ret)
		dev_warn(led->dev, "failed to %s the LED: %d\n", release ? "hand back" : "restore",
			 ret);
}

static struct macsmc_led *macsmc_led_register(struct device *dev, struct apple_smc *smc)
{
	struct led_classdev *cdev;
	struct macsmc_led *led;
	int ret;

	if (!apple_smc_key_exists(smc, SMC_KEY(ACLC)))
		return ERR_PTR(-ENODEV);

	led = devm_kzalloc_obj(dev, *led);
	if (!led)
		return ERR_PTR(-ENOMEM);

	led->dev = dev;
	led->smc = smc;
	/*
	 * ACLC may still hold a state from before a reset that skipped .shutdown,
	 * so activating the default trigger hands the LED back.
	 */
	led->wanted = ACLC_FIRMWARE;
	led->written = ACLC_UNKNOWN;
	ret = devm_mutex_init(dev, &led->lock);
	if (ret)
		return ERR_PTR(ret);

	led->subleds[MACSMC_LED_GREEN].color_index = LED_COLOR_ID_GREEN;
	led->subleds[MACSMC_LED_GREEN].intensity = 1;
	led->subleds[MACSMC_LED_AMBER].color_index = LED_COLOR_ID_AMBER;
	led->mc.subled_info = led->subleds;
	led->mc.num_colors = MACSMC_LED_COLORS;

	led->trigger.name = "macsmc-auto";
	led->trigger.trigger_type = &led->trigger_type;
	led->trigger.activate = macsmc_led_trigger_activate;
	led->trigger.deactivate = macsmc_led_trigger_deactivate;
	led->trigger.hw_offloaded = macsmc_led_trigger_hw_offloaded;

	cdev = &led->mc.led_cdev;
	cdev->name = "macsmc:multicolor:" LED_FUNCTION_CHARGING;
	cdev->max_brightness = 1;
	cdev->brightness_set_blocking = macsmc_led_brightness_set;
	cdev->trigger_type = &led->trigger_type;
	cdev->default_trigger = led->trigger.name;
	cdev->hw_control_trigger = led->trigger.name;

	ret = devm_led_trigger_register(dev, &led->trigger);
	if (ret)
		return ERR_PTR(ret);

	ret = devm_led_classdev_multicolor_register(dev, &led->mc);
	if (ret)
		return ERR_PTR(ret);

	return led;
}

static int macsmc_led_probe(struct platform_device *pdev)
{
	struct macsmc_led *led;

	led = macsmc_led_register(&pdev->dev, dev_get_drvdata(pdev->dev.parent));
	if (IS_ERR(led))
		return PTR_ERR(led);

	platform_set_drvdata(pdev, led);
	return 0;
}

/* Also before the LED is unregistered, which would otherwise turn it off */
static void macsmc_led_shutdown(struct platform_device *pdev)
{
	macsmc_led_release(platform_get_drvdata(pdev), true);
}

static int macsmc_led_suspend(struct device *dev)
{
	macsmc_led_release(dev_get_drvdata(dev), true);
	return 0;
}

static int macsmc_led_resume(struct device *dev)
{
	macsmc_led_release(dev_get_drvdata(dev), false);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(macsmc_led_pm_ops, macsmc_led_suspend, macsmc_led_resume);

static struct platform_driver macsmc_led_driver = {
	.driver = {
		.name = "macsmc-led",
		.pm = pm_sleep_ptr(&macsmc_led_pm_ops),
	},
	.probe = macsmc_led_probe,
	.remove = macsmc_led_shutdown,
	.shutdown = macsmc_led_shutdown,
};
module_platform_driver(macsmc_led_driver);

MODULE_DESCRIPTION("Apple SMC MagSafe connector LED driver");
MODULE_LICENSE("Dual MIT/GPL");
MODULE_ALIAS("platform:macsmc-led");

#if IS_ENABLED(CONFIG_LEDS_MACSMC_KUNIT_TEST)
#include "leds-macsmc-test.c"
#endif
