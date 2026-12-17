/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * KUnit tests of tas2764_mute(): the amps of an SDZ group (the six SN012776
 * of a T6050 MacBook Pro) are muted one after the other from the PCM's stop,
 * so they must not each sleep through the ramp-down and the shutdown.  Their
 * ramps run concurrently; the shutdown follows from a work item, and a
 * restart (XRUN recovery) cancels it and waits only for what is left of the
 * ramp.  An amp outside a group keeps the synchronous sequence.
 */
#include <kunit/device.h>
#include <kunit/test.h>

#define TAS2764_MUTE_TEST_AMPS	6

struct tas2764_mute_test_regs {
	unsigned int pwr_ctrl;
	/* PWR_CTRL writes that put the amp in software shutdown */
	unsigned int shutdown_writes;
	/* The amp's mode went from muted to active, with the ramp running */
	unsigned int active_writes;
	/* The test's view of the ramp: set when the mute write lands */
	ktime_t last_mute;
};

static int tas2764_mute_test_reg_read(void *context, unsigned int reg,
				      unsigned int *val)
{
	struct tas2764_mute_test_regs *regs = context;

	*val = reg == TAS2764_PWR_CTRL ? regs->pwr_ctrl : 0;
	return 0;
}

static int tas2764_mute_test_reg_write(void *context, unsigned int reg,
				       unsigned int val)
{
	struct tas2764_mute_test_regs *regs = context;

	if (reg != TAS2764_PWR_CTRL)
		return 0;
	switch (val & TAS2764_PWR_CTRL_MASK) {
	case TAS2764_PWR_CTRL_SHUTDOWN:
		regs->shutdown_writes++;
		break;
	case TAS2764_PWR_CTRL_MUTE:
		regs->last_mute = ktime_get();
		break;
	case TAS2764_PWR_CTRL_ACTIVE:
		regs->active_writes++;
		break;
	}
	regs->pwr_ctrl = val;
	return 0;
}

static const struct regmap_config tas2764_mute_test_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xffff,
	.writeable_reg = tas2764_writeable_register,
	.volatile_reg = tas2764_volatile_register,
	.reg_read = tas2764_mute_test_reg_read,
	.reg_write = tas2764_mute_test_reg_write,
	.cache_type = REGCACHE_RBTREE,
};

struct tas2764_mute_test_amp {
	struct tas2764_priv tas2764;
	struct snd_soc_component component;
	struct snd_soc_dai dai;
	struct tas2764_mute_test_regs regs;
};

struct tas2764_mute_test_ctx {
	struct tas2764_sdz_group group;
	struct tas2764_mute_test_amp amp[TAS2764_MUTE_TEST_AMPS];
};

static void tas2764_mute_test_cancel_work(void *data)
{
	cancel_delayed_work_sync(&((struct tas2764_priv *)data)->shutdown_work);
}

/* Six amps running a stream (powered, unmuted), in a group or alone */
static struct tas2764_mute_test_ctx *tas2764_mute_test_setup(struct kunit *test,
							     bool grouped)
{
	struct tas2764_mute_test_ctx *ctx;
	int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];
		struct tas2764_priv *tas2764 = &amp->tas2764;
		char name[24];
		struct device *dev;

		snprintf(name, sizeof(name), "tas2764-mute-test%d", i);
		dev = kunit_device_register(test, name);
		KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
		tas2764->dev = dev;
		tas2764->devid = DEVID_SN012776;
		tas2764->sdz_group = grouped ? &ctx->group : NULL;
		tas2764->component = &amp->component;
		INIT_DELAYED_WORK(&tas2764->shutdown_work, tas2764_shutdown_work);
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test, tas2764_mute_test_cancel_work,
							  tas2764), 0);

		amp->regs.pwr_ctrl = TAS2764_PWR_CTRL_BOP_SRC | TAS2764_PWR_CTRL_ACTIVE;
		tas2764->regmap = devm_regmap_init(dev, NULL, &amp->regs,
						   &tas2764_mute_test_regmap_config);
		KUNIT_ASSERT_FALSE(test, IS_ERR(tas2764->regmap));

		amp->component.dev = dev;
		amp->component.regmap = tas2764->regmap;
		snd_soc_component_set_drvdata(&amp->component, tas2764);
		amp->dai.component = &amp->component;
		dev_set_drvdata(dev, tas2764);

		tas2764->dac_powered = true;
		tas2764->unmuted = true;
	}
	return ctx;
}

static void tas2764_mute_test_all(struct tas2764_mute_test_ctx *ctx, int mute)
{
	int i;

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++)
		KUNIT_ASSERT_EQ(kunit_get_current_test(),
				tas2764_mute(&ctx->amp[i].dai, mute, SNDRV_PCM_STREAM_PLAYBACK), 0);
}

/* The stop of a group mutes every amp and leaves the shutdown to a work item */
static void tas2764_mute_group_stop_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	int i;

	tas2764_mute_test_all(ctx, 1);

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		/* muted at once: no sleep ahead of the next amp's mute ... */
		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_MUTE);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 0);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
		/* ... and a ramp deadline that is the datasheet's wait after the mute */
		KUNIT_EXPECT_GE(test, ktime_us_delta(amp->tas2764.ramp_done, amp->regs.last_mute),
				TAS2764_RAMP_DOWN_US - 1000);
	}

	/* The work shuts each amp down, never before its ramp is over */
	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		flush_delayed_work(&amp->tas2764.shutdown_work);
		KUNIT_EXPECT_GE(test, ktime_get(), amp->tas2764.ramp_done);
		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_SHUTDOWN);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
		KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
	}
}

/*
 * XRUN recovery: stop, then at once start. No amp is shut down and powered up
 * again, and no amp is unmuted before its own ramp-down has elapsed.
 */
static void tas2764_mute_group_restart_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	int i;

	tas2764_mute_test_all(ctx, 1);
	tas2764_mute_test_all(ctx, 0);

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 0);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_ACTIVE);
		KUNIT_EXPECT_EQ(test, amp->regs.active_writes, 1);
		KUNIT_EXPECT_TRUE(test, amp->tas2764.unmuted);
		/* the unmute of the last amp came after every amp's ramp */
		KUNIT_EXPECT_GE(test, ktime_get(), amp->tas2764.ramp_done);
	}
}

/* A restart after the work ran powers the amp up as it always did */
static void tas2764_mute_group_restart_after_shutdown_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	struct tas2764_mute_test_amp *amp = &ctx->amp[0];

	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	flush_delayed_work(&amp->tas2764.shutdown_work);
	KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);

	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);
	KUNIT_EXPECT_TRUE(test, amp->tas2764.dac_powered);
	KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
			TAS2764_PWR_CTRL_ACTIVE);
}

/* Suspend and removal flush the shutdown at once, still after the ramp */
static void tas2764_mute_group_flush_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	struct tas2764_mute_test_amp *amp = &ctx->amp[0];

	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	tas2764_flush_shutdown(&amp->tas2764);

	KUNIT_EXPECT_GE(test, ktime_get(), amp->tas2764.ramp_done);
	KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
			TAS2764_PWR_CTRL_SHUTDOWN);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
}

/* An amp outside a group (T8103, T6000, ...) keeps the stop's own sequence */
static void tas2764_mute_single_amp_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, false);
	struct tas2764_mute_test_amp *amp = &ctx->amp[0];
	ktime_t before = ktime_get();

	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);

	KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
			TAS2764_PWR_CTRL_SHUTDOWN);
	KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
	KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
	/* the ramp-down and the post-shutdown waits happened in the call */
	KUNIT_EXPECT_GE(test, ktime_us_delta(ktime_get(), before), 8000);
}

static struct kunit_case tas2764_mute_test_cases[] = {
	KUNIT_CASE(tas2764_mute_group_stop_test),
	KUNIT_CASE(tas2764_mute_group_restart_test),
	KUNIT_CASE(tas2764_mute_group_restart_after_shutdown_test),
	KUNIT_CASE(tas2764_mute_group_flush_test),
	KUNIT_CASE(tas2764_mute_single_amp_test),
	{}
};

static struct kunit_suite tas2764_mute_test_suite = {
	.name = "tas2764-mute",
	.test_cases = tas2764_mute_test_cases,
};

kunit_test_suite(tas2764_mute_test_suite);
