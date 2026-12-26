// SPDX-License-Identifier: GPL-2.0-only
/*
 * cs42l83-i2c.c -- CS42L83 ALSA SoC audio driver for I2C
 *
 * Based on cs42l42-i2c.c:
 *   Copyright 2016, 2022 Cirrus Logic, Inc.
 */

#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <sound/soc.h>

#include "cs42l42.h"

/*
 * The register restore after a sleep is about 100 ms of I2C writes, and the PM core waits
 * for every device resume before user space thaws. ASoC holds the card from user space
 * until its own deferred resume, so the restore runs from there when ASoC suspended the
 * codec, the same way for every machine with this codec. When ASoC did not suspend it
 * (a path kept powered over the sleep) the device's resume restores the registers itself.
 */
#define CS42L83_POWERED_WAIT_MS 1000

static const struct reg_default cs42l83_reg_defaults[] = {
	{ CS42L42_FRZ_CTL,			0x00 },
	{ CS42L42_SRC_CTL,			0x10 },
	{ CS42L42_MCLK_CTL,			0x00 }, /* <- only deviation from CS42L42 */
	{ CS42L42_SFTRAMP_RATE,			0xA4 },
	{ CS42L42_SLOW_START_ENABLE,		0x70 },
	{ CS42L42_I2C_DEBOUNCE,			0x88 },
	{ CS42L42_I2C_STRETCH,			0x03 },
	{ CS42L42_I2C_TIMEOUT,			0xB7 },
	{ CS42L42_PWR_CTL1,			0xFF },
	{ CS42L42_PWR_CTL2,			0x84 },
	{ CS42L42_PWR_CTL3,			0x20 },
	{ CS42L42_RSENSE_CTL1,			0x40 },
	{ CS42L42_RSENSE_CTL2,			0x00 },
	{ CS42L42_OSC_SWITCH,			0x00 },
	{ CS42L42_RSENSE_CTL3,			0x1B },
	{ CS42L42_TSENSE_CTL,			0x1B },
	{ CS42L42_TSRS_INT_DISABLE,		0x00 },
	{ CS42L42_HSDET_CTL1,			0x77 },
	{ CS42L42_HSDET_CTL2,			0x00 },
	{ CS42L42_HS_SWITCH_CTL,		0xF3 },
	{ CS42L42_HS_CLAMP_DISABLE,		0x00 },
	{ CS42L42_MCLK_SRC_SEL,			0x00 },
	{ CS42L42_SPDIF_CLK_CFG,		0x00 },
	{ CS42L42_FSYNC_PW_LOWER,		0x00 },
	{ CS42L42_FSYNC_PW_UPPER,		0x00 },
	{ CS42L42_FSYNC_P_LOWER,		0xF9 },
	{ CS42L42_FSYNC_P_UPPER,		0x00 },
	{ CS42L42_ASP_CLK_CFG,			0x00 },
	{ CS42L42_ASP_FRM_CFG,			0x10 },
	{ CS42L42_FS_RATE_EN,			0x00 },
	{ CS42L42_IN_ASRC_CLK,			0x00 },
	{ CS42L42_OUT_ASRC_CLK,			0x00 },
	{ CS42L42_PLL_DIV_CFG1,			0x00 },
	{ CS42L42_ADC_OVFL_INT_MASK,		0x01 },
	{ CS42L42_MIXER_INT_MASK,		0x0F },
	{ CS42L42_SRC_INT_MASK,			0x0F },
	{ CS42L42_ASP_RX_INT_MASK,		0x1F },
	{ CS42L42_ASP_TX_INT_MASK,		0x0F },
	{ CS42L42_CODEC_INT_MASK,		0x03 },
	{ CS42L42_SRCPL_INT_MASK,		0x7F },
	{ CS42L42_VPMON_INT_MASK,		0x01 },
	{ CS42L42_PLL_LOCK_INT_MASK,		0x01 },
	{ CS42L42_TSRS_PLUG_INT_MASK,		0x0F },
	{ CS42L42_PLL_CTL1,			0x00 },
	{ CS42L42_PLL_DIV_FRAC0,		0x00 },
	{ CS42L42_PLL_DIV_FRAC1,		0x00 },
	{ CS42L42_PLL_DIV_FRAC2,		0x00 },
	{ CS42L42_PLL_DIV_INT,			0x40 },
	{ CS42L42_PLL_CTL3,			0x10 },
	{ CS42L42_PLL_CAL_RATIO,		0x80 },
	{ CS42L42_PLL_CTL4,			0x03 },
	{ CS42L42_LOAD_DET_EN,			0x00 },
	{ CS42L42_HSBIAS_SC_AUTOCTL,		0x03 },
	{ CS42L42_WAKE_CTL,			0xC0 },
	{ CS42L42_ADC_DISABLE_MUTE,		0x00 },
	{ CS42L42_TIPSENSE_CTL,			0x02 },
	{ CS42L42_MISC_DET_CTL,			0x03 },
	{ CS42L42_MIC_DET_CTL1,			0x1F },
	{ CS42L42_MIC_DET_CTL2,			0x2F },
	{ CS42L42_DET_INT1_MASK,		0xE0 },
	{ CS42L42_DET_INT2_MASK,		0xFF },
	{ CS42L42_HS_BIAS_CTL,			0xC2 },
	{ CS42L42_ADC_CTL,			0x00 },
	{ CS42L42_ADC_VOLUME,			0x00 },
	{ CS42L42_ADC_WNF_HPF_CTL,		0x71 },
	{ CS42L42_DAC_CTL1,			0x00 },
	{ CS42L42_DAC_CTL2,			0x02 },
	{ CS42L42_HP_CTL,			0x0D },
	{ CS42L42_CLASSH_CTL,			0x07 },
	{ CS42L42_MIXER_CHA_VOL,		0x3F },
	{ CS42L42_MIXER_ADC_VOL,		0x3F },
	{ CS42L42_MIXER_CHB_VOL,		0x3F },
	{ CS42L42_EQ_COEF_IN0,			0x00 },
	{ CS42L42_EQ_COEF_IN1,			0x00 },
	{ CS42L42_EQ_COEF_IN2,			0x00 },
	{ CS42L42_EQ_COEF_IN3,			0x00 },
	{ CS42L42_EQ_COEF_RW,			0x00 },
	{ CS42L42_EQ_COEF_OUT0,			0x00 },
	{ CS42L42_EQ_COEF_OUT1,			0x00 },
	{ CS42L42_EQ_COEF_OUT2,			0x00 },
	{ CS42L42_EQ_COEF_OUT3,			0x00 },
	{ CS42L42_EQ_INIT_STAT,			0x00 },
	{ CS42L42_EQ_START_FILT,		0x00 },
	{ CS42L42_EQ_MUTE_CTL,			0x00 },
	{ CS42L42_SP_RX_CH_SEL,			0x04 },
	{ CS42L42_SP_RX_ISOC_CTL,		0x04 },
	{ CS42L42_SP_RX_FS,			0x8C },
	{ CS42l42_SPDIF_CH_SEL,			0x0E },
	{ CS42L42_SP_TX_ISOC_CTL,		0x04 },
	{ CS42L42_SP_TX_FS,			0xCC },
	{ CS42L42_SPDIF_SW_CTL1,		0x3F },
	{ CS42L42_SRC_SDIN_FS,			0x40 },
	{ CS42L42_SRC_SDOUT_FS,			0x40 },
	{ CS42L42_SPDIF_CTL1,			0x01 },
	{ CS42L42_SPDIF_CTL2,			0x00 },
	{ CS42L42_SPDIF_CTL3,			0x00 },
	{ CS42L42_SPDIF_CTL4,			0x42 },
	{ CS42L42_ASP_TX_SZ_EN,			0x00 },
	{ CS42L42_ASP_TX_CH_EN,			0x00 },
	{ CS42L42_ASP_TX_CH_AP_RES,		0x0F },
	{ CS42L42_ASP_TX_CH1_BIT_MSB,		0x00 },
	{ CS42L42_ASP_TX_CH1_BIT_LSB,		0x00 },
	{ CS42L42_ASP_TX_HIZ_DLY_CFG,		0x00 },
	{ CS42L42_ASP_TX_CH2_BIT_MSB,		0x00 },
	{ CS42L42_ASP_TX_CH2_BIT_LSB,		0x00 },
	{ CS42L42_ASP_RX_DAI0_EN,		0x00 },
	{ CS42L42_ASP_RX_DAI0_CH1_AP_RES,	0x03 },
	{ CS42L42_ASP_RX_DAI0_CH1_BIT_MSB,	0x00 },
	{ CS42L42_ASP_RX_DAI0_CH1_BIT_LSB,	0x00 },
	{ CS42L42_ASP_RX_DAI0_CH2_AP_RES,	0x03 },
	{ CS42L42_ASP_RX_DAI0_CH2_BIT_MSB,	0x00 },
	{ CS42L42_ASP_RX_DAI0_CH2_BIT_LSB,	0x00 },
	{ CS42L42_ASP_RX_DAI0_CH3_AP_RES,	0x03 },
	{ CS42L42_ASP_RX_DAI0_CH3_BIT_MSB,	0x00 },
	{ CS42L42_ASP_RX_DAI0_CH3_BIT_LSB,	0x00 },
	{ CS42L42_ASP_RX_DAI0_CH4_AP_RES,	0x03 },
	{ CS42L42_ASP_RX_DAI0_CH4_BIT_MSB,	0x00 },
	{ CS42L42_ASP_RX_DAI0_CH4_BIT_LSB,	0x00 },
	{ CS42L42_ASP_RX_DAI1_CH1_AP_RES,	0x03 },
	{ CS42L42_ASP_RX_DAI1_CH1_BIT_MSB,	0x00 },
	{ CS42L42_ASP_RX_DAI1_CH1_BIT_LSB,	0x00 },
	{ CS42L42_ASP_RX_DAI1_CH2_AP_RES,	0x03 },
	{ CS42L42_ASP_RX_DAI1_CH2_BIT_MSB,	0x00 },
	{ CS42L42_ASP_RX_DAI1_CH2_BIT_LSB,	0x00 },
};

/*
 * This is all the same as for CS42L42 but we
 * replace the on-reset register defaults.
 */
static const struct regmap_config cs42l83_regmap = {
	.reg_bits = 8,
	.val_bits = 8,

	.readable_reg = cs42l42_readable_register,
	.volatile_reg = cs42l42_volatile_register,

	.ranges = &cs42l42_page_range,
	.num_ranges = 1,

	.max_register = CS42L42_MAX_REGISTER,
	.reg_defaults = cs42l83_reg_defaults,
	.num_reg_defaults = ARRAY_SIZE(cs42l83_reg_defaults),
	.cache_type = REGCACHE_MAPLE,

	.use_single_read = true,
	.use_single_write = true,
};

static void cs42l83_restore_locked_with(struct cs42l42_private *cs42l83,
					void (*restore_fn)(struct device *))
{
	lockdep_assert_held(&cs42l83->restore_lock);
	if (!cs42l83->restore_pending)
		return;
	cs42l83->restore_pending = false;
	restore_fn(cs42l83->dev);
}

static void cs42l83_restore_locked(struct cs42l42_private *cs42l83)
{
	cs42l83_restore_locked_with(cs42l83, cs42l42_resume_restore);
}

/* ASoC suspends the codec only while it's idle, and resumes it from its card resume. */
static int cs42l83_component_suspend(struct snd_soc_component *component)
{
	struct cs42l42_private *cs42l83 = snd_soc_component_get_drvdata(component);

	guard(mutex)(&cs42l83->restore_lock);
	cs42l83->asoc_suspended = true;
	return 0;
}

/*
 * From ASoC's deferred card resume, before DAPM and before user space may use the card. It
 * can come before the device's resume has powered the codec up: wait for that. Whichever
 * order the two take the lock in, the restore runs once, on a powered codec.
 */
static int cs42l83_component_resume(struct snd_soc_component *component)
{
	struct cs42l42_private *cs42l83 = snd_soc_component_get_drvdata(component);

	if (!wait_for_completion_timeout(&cs42l83->powered,
					 msecs_to_jiffies(CS42L83_POWERED_WAIT_MS)))
		dev_dbg(cs42l83->dev, "card resumed before the codec\n");

	guard(mutex)(&cs42l83->restore_lock);
	cs42l83->asoc_suspended = false;
	cs42l83_restore_locked(cs42l83);
	return 0;
}

static int cs42l83_i2c_probe(struct i2c_client *i2c_client)
{
	struct device *dev = &i2c_client->dev;
	struct snd_soc_component_driver *component_drv;
	struct cs42l42_private *cs42l83;
	struct regmap *regmap;
	int ret;

	cs42l83 = devm_kzalloc_obj(dev, *cs42l83);
	if (!cs42l83)
		return -ENOMEM;

	regmap = devm_regmap_init_i2c(i2c_client, &cs42l83_regmap);
	if (IS_ERR(regmap))
		return dev_err_probe(&i2c_client->dev, PTR_ERR(regmap),
				     "regmap_init() failed\n");

	cs42l83->devid = CS42L83_CHIP_ID;
	cs42l83->dev = dev;
	cs42l83->regmap = regmap;
	cs42l83->irq = i2c_client->irq;
	mutex_init(&cs42l83->restore_lock);
	init_completion(&cs42l83->powered);
	complete_all(&cs42l83->powered);

	component_drv = devm_kmemdup(dev, &cs42l42_soc_component, sizeof(cs42l42_soc_component),
				     GFP_KERNEL);
	if (!component_drv)
		return -ENOMEM;
	component_drv->suspend = cs42l83_component_suspend;
	component_drv->resume = cs42l83_component_resume;

	ret = cs42l42_common_probe_hw(cs42l83);
	if (ret)
		return ret;

	ret = cs42l42_init(cs42l83);
	if (ret)
		goto err_remove;

	ret = snd_soc_register_component(dev, component_drv, &cs42l42_dai, 1);
	if (ret < 0)
		goto err_remove;

	device_enable_async_suspend(dev);
	return 0;

err_remove:
	cs42l42_common_remove(cs42l83);
	return ret;
}

static void cs42l83_i2c_remove(struct i2c_client *i2c_client)
{
	struct cs42l42_private *cs42l83 = dev_get_drvdata(&i2c_client->dev);

	cs42l42_common_remove(cs42l83);
}

static int __cs42l83_i2c_suspend(struct device *dev,
				 int (*suspend_fn)(struct device *),
				 void (*restore_fn)(struct device *))
{
	struct cs42l42_private *cs42l83 = dev_get_drvdata(dev);
	int ret;

	scoped_guard(mutex, &cs42l83->restore_lock)
		cs42l83_restore_locked_with(cs42l83, restore_fn);
	reinit_completion(&cs42l83->powered);

	ret = suspend_fn(dev);
	if (ret)
		complete_all(&cs42l83->powered);

	return ret;
}

/* A restore still due from the last wake goes first: the shutdown runs on the codec. */
static int cs42l83_i2c_suspend(struct device *dev)
{
	return __cs42l83_i2c_suspend(dev, cs42l42_suspend,
				     cs42l42_resume_restore);
}

static int __cs42l83_i2c_resume(struct device *dev,
				int (*resume_fn)(struct device *),
				void (*restore_fn)(struct device *))
{
	struct cs42l42_private *cs42l83 = dev_get_drvdata(dev);
	int ret;

	ret = resume_fn(dev);
	if (ret) {
		complete_all(&cs42l83->powered);
		return ret;
	}

	scoped_guard(mutex, &cs42l83->restore_lock) {
		bool defer = cs42l83->init_done && cs42l83->asoc_suspended;

		cs42l83->restore_pending = defer;
		complete_all(&cs42l83->powered);
		if (!defer)
			restore_fn(dev);
	}

	return 0;
}

static int cs42l83_i2c_resume(struct device *dev)
{
	return __cs42l83_i2c_resume(dev, cs42l42_resume,
				    cs42l42_resume_restore);
}

static const struct dev_pm_ops cs42l83_i2c_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(cs42l83_i2c_suspend, cs42l83_i2c_resume)
};

static const struct of_device_id __maybe_unused cs42l83_of_match[] = {
	{ .compatible = "cirrus,cs42l83", },
	{}
};
MODULE_DEVICE_TABLE(of, cs42l83_of_match);

static struct i2c_driver cs42l83_i2c_driver = {
	.driver = {
		.name = "cs42l83",
		.pm = pm_ptr(&cs42l83_i2c_pm_ops),
		.of_match_table = of_match_ptr(cs42l83_of_match),
		},
	.probe = cs42l83_i2c_probe,
	.remove = cs42l83_i2c_remove,
};

module_i2c_driver(cs42l83_i2c_driver);

MODULE_DESCRIPTION("ASoC CS42L83 I2C driver");
MODULE_AUTHOR("Martin Povišer <povik+lin@cutebit.org>");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("SND_SOC_CS42L42_CORE");

#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/platform_device.h>
#include <kunit/test.h>
#include <linux/platform_device.h>

struct cs42l83_kunit_env {
	struct cs42l42_private cs42l83;
	struct platform_device *pdev;
	unsigned int restore_calls;
	bool restore_held_lock;
	bool powered_when_restoring;
};

static struct cs42l83_kunit_env *cs42l83_kunit_setup(struct kunit *test)
{
	struct cs42l83_kunit_env *env;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);

	env->pdev = kunit_platform_device_alloc(test, "cs42l83-pm-kunit",
						PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, env->pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, env->pdev), 0);

	env->cs42l83.dev = &env->pdev->dev;
	mutex_init(&env->cs42l83.restore_lock);
	init_completion(&env->cs42l83.powered);
	complete_all(&env->cs42l83.powered);
	dev_set_drvdata(&env->pdev->dev, &env->cs42l83);

	return env;
}

static int cs42l83_kunit_suspend_fail(struct device *dev)
{
	return -EIO;
}

static int cs42l83_kunit_suspend_ok(struct device *dev)
{
	return 0;
}

static int cs42l83_kunit_resume_ok(struct device *dev)
{
	return 0;
}

static int cs42l83_kunit_resume_fail(struct device *dev)
{
	return -ETIMEDOUT;
}

static void cs42l83_kunit_record_restore(struct device *dev)
{
	struct cs42l42_private *cs42l83 = dev_get_drvdata(dev);
	struct cs42l83_kunit_env *env =
		container_of(cs42l83, struct cs42l83_kunit_env, cs42l83);

	lockdep_assert_held(&cs42l83->restore_lock);
	env->restore_calls++;
	env->restore_held_lock = mutex_is_locked(&cs42l83->restore_lock);
	env->powered_when_restoring = completion_done(&cs42l83->powered);
}

static void cs42l83_suspend_failure_restores_powered_test(struct kunit *test)
{
	struct cs42l83_kunit_env *env = cs42l83_kunit_setup(test);
	struct cs42l42_private *cs42l83 = &env->cs42l83;
	struct snd_soc_component comp = { .dev = &env->pdev->dev };

	cs42l83->init_done = true;
	cs42l83->asoc_suspended = true;
	cs42l83->restore_pending = true;

	/*
	 * Failed suspend must still drain any pending restore under
	 * restore_lock and re-complete powered so component_resume does not
	 * stall waiting for a resume that PM core will never call.
	 */
	KUNIT_EXPECT_EQ(test,
			__cs42l83_i2c_suspend(&env->pdev->dev,
					      cs42l83_kunit_suspend_fail,
					      cs42l83_kunit_record_restore),
			-EIO);
	KUNIT_EXPECT_EQ(test, env->restore_calls, 1U);
	KUNIT_EXPECT_TRUE(test, env->restore_held_lock);
	KUNIT_EXPECT_FALSE(test, cs42l83->restore_pending);
	KUNIT_EXPECT_TRUE(test, completion_done(&cs42l83->powered));

	/* Component resume returns without stalling or double-restoring. */
	KUNIT_EXPECT_EQ(test, cs42l83_component_resume(&comp), 0);
	KUNIT_EXPECT_FALSE(test, cs42l83->asoc_suspended);
	KUNIT_EXPECT_EQ(test, env->restore_calls, 1U);

	/* Successful suspend leaves powered uncompleted until resume. */
	KUNIT_EXPECT_EQ(test,
			__cs42l83_i2c_suspend(&env->pdev->dev,
					      cs42l83_kunit_suspend_ok,
					      cs42l83_kunit_record_restore),
			0);
	KUNIT_EXPECT_FALSE(test, completion_done(&cs42l83->powered));
}

static void cs42l83_direct_resume_holds_restore_lock_test(struct kunit *test)
{
	struct cs42l83_kunit_env *env = cs42l83_kunit_setup(test);
	struct cs42l42_private *cs42l83 = &env->cs42l83;

	cs42l83->init_done = true;
	cs42l83->asoc_suspended = false;
	reinit_completion(&cs42l83->powered);

	/* Direct (!defer) resume must run restore_fn while holding restore_lock. */
	KUNIT_EXPECT_EQ(test,
			__cs42l83_i2c_resume(&env->pdev->dev,
					     cs42l83_kunit_resume_ok,
					     cs42l83_kunit_record_restore),
			0);
	KUNIT_EXPECT_EQ(test, env->restore_calls, 1U);
	KUNIT_EXPECT_TRUE(test, env->restore_held_lock);
	KUNIT_EXPECT_TRUE(test, env->powered_when_restoring);
	KUNIT_EXPECT_FALSE(test, cs42l83->restore_pending);
	KUNIT_EXPECT_TRUE(test, completion_done(&cs42l83->powered));
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&cs42l83->restore_lock));
}

static void cs42l83_deferred_and_failed_resume_test(struct kunit *test)
{
	struct cs42l83_kunit_env *env = cs42l83_kunit_setup(test);
	struct cs42l42_private *cs42l83 = &env->cs42l83;

	cs42l83->init_done = true;
	cs42l83->asoc_suspended = true;
	reinit_completion(&cs42l83->powered);

	/* Deferred resume arms restore_pending and signals powered without restoring. */
	KUNIT_EXPECT_EQ(test,
			__cs42l83_i2c_resume(&env->pdev->dev,
					     cs42l83_kunit_resume_ok,
					     cs42l83_kunit_record_restore),
			0);
	KUNIT_EXPECT_EQ(test, env->restore_calls, 0U);
	KUNIT_EXPECT_TRUE(test, cs42l83->restore_pending);
	KUNIT_EXPECT_TRUE(test, completion_done(&cs42l83->powered));

	/* Failed resume still completes powered and skips restore. */
	cs42l83->restore_pending = false;
	reinit_completion(&cs42l83->powered);
	KUNIT_EXPECT_EQ(test,
			__cs42l83_i2c_resume(&env->pdev->dev,
					     cs42l83_kunit_resume_fail,
					     cs42l83_kunit_record_restore),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, env->restore_calls, 0U);
	KUNIT_EXPECT_FALSE(test, cs42l83->restore_pending);
	KUNIT_EXPECT_TRUE(test, completion_done(&cs42l83->powered));
}

static struct kunit_case cs42l83_pm_cases[] = {
	KUNIT_CASE(cs42l83_suspend_failure_restores_powered_test),
	KUNIT_CASE(cs42l83_direct_resume_holds_restore_lock_test),
	KUNIT_CASE(cs42l83_deferred_and_failed_resume_test),
	{}
};

static struct kunit_suite cs42l83_pm_suite = {
	.name = "cs42l83-pm",
	.test_cases = cs42l83_pm_cases,
};

kunit_test_suite(cs42l83_pm_suite);
#endif
