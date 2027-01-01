/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * KUnit tests of tas2764_mute(): the amps of an SDZ group (such as the six
 * SN012776 on T6050/T604x or the four/six on T8132) are muted one after the
 * other from the PCM stop, XRUN re-prepare, or suspend, and the CPU DAI stops
 * the TDM clock right after the mute loop returns.
 *
 * Each grouped amp starts its mute ramp immediately so the ramps run
 * concurrently. Once the last unmuted member mutes, the driver waits once for
 * the latest ramp deadline while the TDM clock is still running, and places
 * non-deferred members in software shutdown before returning to the caller.
 * Consecutive mutes cancel any pending deferred shutdown and return early once
 * already shut down; amps outside a group keep the synchronous sequence.
 */
#include <kunit/device.h>
#include <kunit/test.h>

#define TAS2764_MUTE_TEST_AMPS	6

struct tas2764_mute_test_regs {
	unsigned int pwr_ctrl;
	unsigned int int_ltch0;
	unsigned int hidden_page_64;
	/* Register write counters */
	unsigned int mute_writes;
	unsigned int shutdown_writes;
	unsigned int active_writes;
	unsigned int irqz_clr_writes;
	unsigned int hidden_page_writes;
	/* Timestamps of the last PWR_CTRL transitions */
	ktime_t last_mute;
	ktime_t last_shutdown;
	ktime_t last_active;
};

static int tas2764_mute_test_reg_read(void *context, unsigned int reg,
				      unsigned int *val)
{
	struct tas2764_mute_test_regs *regs = context;

	switch (reg) {
	case TAS2764_PWR_CTRL:
		*val = regs->pwr_ctrl;
		break;
	case TAS2764_INT_LTCH0:
		*val = regs->int_ltch0;
		break;
	default:
		*val = 0;
		break;
	}
	return 0;
}

static int tas2764_mute_test_reg_write(void *context, unsigned int reg,
				       unsigned int val)
{
	struct tas2764_mute_test_regs *regs = context;

	switch (reg) {
	case TAS2764_PWR_CTRL:
		switch (val & TAS2764_PWR_CTRL_MASK) {
		case TAS2764_PWR_CTRL_SHUTDOWN:
			regs->shutdown_writes++;
			regs->last_shutdown = ktime_get();
			break;
		case TAS2764_PWR_CTRL_MUTE:
			regs->mute_writes++;
			regs->last_mute = ktime_get();
			break;
		case TAS2764_PWR_CTRL_ACTIVE:
			regs->active_writes++;
			regs->last_active = ktime_get();
			break;
		}
		regs->pwr_ctrl = val;
		break;
	case TAS2764_INT_CLK_CFG:
		if (val & TAS2764_INT_CLK_CFG_IRQZ_CLR) {
			regs->irqz_clr_writes++;
			regs->int_ltch0 = 0;
		}
		break;
	case TAS2764_REG(0xfd, 0x64):
		regs->hidden_page_64 = val;
		regs->hidden_page_writes++;
		break;
	default:
		break;
	}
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
static struct tas2764_mute_test_ctx *
tas2764_mute_test_setup_opts(struct kunit *test, bool grouped,
			     bool deferred_shutdown, bool shutdown_dance)
{
	struct tas2764_mute_test_ctx *ctx;
	int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	tas2764_group_init(&ctx->group);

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
		tas2764->irq = 1;
		tas2764->deferred_shutdown = deferred_shutdown;
		tas2764->shutdown_dance = shutdown_dance;
		tas2764->component = &amp->component;
		INIT_LIST_HEAD(&tas2764->group_node);
		mutex_init(&tas2764->fault_lock);
		INIT_DELAYED_WORK(&tas2764->shutdown_work, tas2764_shutdown_work);
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test, tas2764_mute_test_cancel_work,
							  tas2764), 0);

		if (grouped) {
			tas2764->sdz_group = &ctx->group;
			list_add_tail(&tas2764->group_node, &ctx->group.members);
		}

		amp->regs.pwr_ctrl = TAS2764_PWR_CTRL_BOP_SRC | TAS2764_PWR_CTRL_ACTIVE;
		tas2764->regmap = devm_regmap_init(dev, NULL, &amp->regs,
						   &tas2764_mute_test_regmap_config);
		KUNIT_ASSERT_FALSE(test, IS_ERR(tas2764->regmap));

		mutex_init(&amp->component.io_mutex);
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

static struct tas2764_mute_test_ctx *tas2764_mute_test_setup(struct kunit *test,
							     bool grouped)
{
	return tas2764_mute_test_setup_opts(test, grouped, false, false);
}

static void tas2764_mute_test_range(struct tas2764_mute_test_ctx *ctx,
				    int first, int count, int mute)
{
	int i;

	for (i = first; i < first + count; i++)
		KUNIT_ASSERT_EQ(kunit_get_current_test(),
				tas2764_mute(&ctx->amp[i].dai, mute, SNDRV_PCM_STREAM_PLAYBACK), 0);
}

static void tas2764_mute_test_all(struct tas2764_mute_test_ctx *ctx, int mute)
{
	tas2764_mute_test_range(ctx, 0, TAS2764_MUTE_TEST_AMPS, mute);
}

/*
 * Non-deferred SDZ group stop (T6050/T604x): amps 0..4 mute without sleeping
 * so all six ramps run concurrently; the last amp waits once for the shared
 * 6 ms ramp deadline and puts every amp into software shutdown before
 * returning (and therefore before the CPU DAI stops the TDM clock).
 */
static void tas2764_mute_group_stop_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	struct tas2764_mute_test_amp *last = &ctx->amp[TAS2764_MUTE_TEST_AMPS - 1];
	int i;

	/* First 5 amps mute immediately so their ramps overlap */
	tas2764_mute_test_range(ctx, 0, TAS2764_MUTE_TEST_AMPS - 1, 1);
	for (i = 0; i < TAS2764_MUTE_TEST_AMPS - 1; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_MUTE);
		KUNIT_EXPECT_EQ(test, amp->regs.mute_writes, 1);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 0);
		KUNIT_EXPECT_TRUE(test, amp->tas2764.dac_powered);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
	}

	/* Muting the last amp waits once for the ramp and shuts down the group */
	KUNIT_ASSERT_EQ(test, tas2764_mute(&last->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];
		ktime_t shut_t = amp->regs.last_shutdown;

		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_SHUTDOWN);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
		KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
		KUNIT_EXPECT_FALSE(test, amp->tas2764.unmuted);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
		/* All six MUTE writes landed before any amp entered SHUTDOWN */
		KUNIT_EXPECT_GE(test, ktime_compare(shut_t, last->regs.last_mute), 0);
		/* Every amp's 6 ms ramp finished before its shutdown and before return */
		KUNIT_EXPECT_GE(test, ktime_compare(shut_t, amp->tas2764.ramp_done), 0);
		KUNIT_EXPECT_GE(test, ktime_compare(shut_t, last->tas2764.ramp_done), 0);
		KUNIT_EXPECT_GE(test, ktime_us_delta(shut_t, amp->regs.last_mute),
				TAS2764_RAMP_DOWN_US);
	}
}

/*
 * XRUN recovery on a non-deferred SDZ group: stop finishes the single shared
 * ramp and shuts every amp down before the serializer clock stops, and the
 * immediate sequential unmute brings all six back without any racing timer.
 */
static void tas2764_mute_group_restart_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	int i;

	tas2764_mute_test_all(ctx, 1);
	tas2764_mute_test_all(ctx, 0);

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_ACTIVE);
		KUNIT_EXPECT_EQ(test, amp->regs.active_writes, 1);
		KUNIT_EXPECT_TRUE(test, amp->tas2764.dac_powered);
		KUNIT_EXPECT_TRUE(test, amp->tas2764.unmuted);
		KUNIT_EXPECT_GE(test, ktime_compare(amp->regs.last_active, amp->tas2764.ramp_done),
				0);
	}
}

/*
 * Deferred-shutdown SDZ group (T8132): stop completes the shared 6 ms ramp
 * before returning, leaves stream_stopped set so a stopped TDM clock IRQ is
 * absorbed silently rather than latched as a fault, and an immediate
 * sequential unmute cancels all 150 ms shutdown timers with zero shutdowns.
 */
static void tas2764_mute_group_deferred_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx =
		tas2764_mute_test_setup_opts(test, true, true, false);
	struct tas2764_mute_test_amp *last = &ctx->amp[TAS2764_MUTE_TEST_AMPS - 1];
	int i;

	tas2764_mute_test_all(ctx, 1);

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_MUTE);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 0);
		KUNIT_EXPECT_TRUE(test, amp->tas2764.dac_powered);
		KUNIT_EXPECT_TRUE(test, READ_ONCE(amp->tas2764.stream_stopped));
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
		/* Ramp elapsed before returning to the caller */
		KUNIT_EXPECT_GE(test, ktime_compare(ktime_get(), last->tas2764.ramp_done), 0);

		/* A TDM clock fault latched after stop is ignored while stream_stopped */
		amp->regs.int_ltch0 = TAS2764_INT_LTCH0_TDM_CLOCK;
		KUNIT_EXPECT_EQ(test, tas2764_irq_locked(&amp->tas2764), IRQ_HANDLED);
		KUNIT_EXPECT_EQ(test, amp->tas2764.fault_bits, 0);
		KUNIT_EXPECT_EQ(test, amp->tas2764.fault_events, 0);
		KUNIT_EXPECT_EQ(test, amp->regs.irqz_clr_writes, 1);
	}

	/* Sequential unmute cancels every amp's timer without any shutdown firing */
	tas2764_mute_test_all(ctx, 0);

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 0);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(amp->tas2764.stream_stopped));
		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_ACTIVE);
		KUNIT_EXPECT_EQ(test, amp->regs.active_writes, 1);
	}
}

/*
 * Consecutive mutes on a non-deferred SDZ group (e.g. failed be_prepare()
 * followed by retry, hw_free, or suspend): the second mute sees !dac_powered
 * and returns early without writing MUTE or SHUTDOWN again.
 */
static void tas2764_mute_group_consecutive_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	int i;

	tas2764_mute_test_all(ctx, 1);
	tas2764_mute_test_all(ctx, 1);

	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		KUNIT_EXPECT_EQ(test, amp->regs.mute_writes, 1);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_SHUTDOWN);
		KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
	}
}

/*
 * Consecutive mutes on a deferred-shutdown + shutdown-dance SDZ group:
 * cancelling shutdown_work in both directions avoids racing with the worker,
 * preserves ramp_done and hidden-page state before the worker runs, and
 * returns early on !dac_powered after the worker has shut the amp down.
 */
static void tas2764_mute_deferred_consecutive_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx =
		tas2764_mute_test_setup_opts(test, true, true, true);
	ktime_t saved_ramp[TAS2764_MUTE_TEST_AMPS];
	int i;

	tas2764_mute_test_all(ctx, 1);
	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++)
		saved_ramp[i] = ctx->amp[i].tas2764.ramp_done;

	/*
	 * Shorten the pending timer to 25 ms, then mute again: cancelling the
	 * pending work on mute resets the deadline back to 150 ms, whereas a
	 * bare schedule_delayed_work() would be a no-op and let it fire early.
	 */
	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++)
		mod_delayed_work(system_wq, &ctx->amp[i].tas2764.shutdown_work,
				 msecs_to_jiffies(25));

	/* Second mute while shutdown_work is still pending */
	tas2764_mute_test_all(ctx, 1);
	msleep(50);
	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		KUNIT_EXPECT_EQ(test, amp->regs.mute_writes, 1);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 0);
		KUNIT_EXPECT_EQ(test, amp->regs.hidden_page_writes, 0);
		KUNIT_EXPECT_TRUE(test, amp->tas2764.dac_powered);
		KUNIT_EXPECT_EQ(test, ktime_compare(amp->tas2764.ramp_done, saved_ramp[i]), 0);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
	}

	/* Let shutdown_work run (including the hidden-page shutdown dance) */
	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		flush_delayed_work(&amp->tas2764.shutdown_work);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
		KUNIT_EXPECT_EQ(test, amp->regs.hidden_page_64, 0);
		KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
	}

	/* Third mute after shutdown_work ran: must return early on !dac_powered */
	tas2764_mute_test_all(ctx, 1);
	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];

		KUNIT_EXPECT_EQ(test, amp->regs.mute_writes, 1);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
		KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
				TAS2764_PWR_CTRL_SHUTDOWN);
		KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
	}
}

/* One failed restore must neither power that amp nor block its peers. */
static void tas2764_mute_group_restore_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	struct tas2764_mute_test_amp *amp = &ctx->amp[2];

	tas2764_mute_test_all(ctx, 1);
	amp->tas2764.restore_failed = true;
	tas2764_mute_test_range(ctx, 0, 2, 0);
	KUNIT_EXPECT_EQ(test, tas2764_mute(&amp->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), -EIO);
	tas2764_mute_test_range(ctx, 3, TAS2764_MUTE_TEST_AMPS - 3, 0);

	KUNIT_EXPECT_EQ(test, ctx->amp[1].regs.active_writes, 1);
	KUNIT_EXPECT_EQ(test, ctx->amp[3].regs.active_writes, 1);
	KUNIT_EXPECT_EQ(test, amp->regs.active_writes, 0);
	KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
			TAS2764_PWR_CTRL_SHUTDOWN);
	KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
	KUNIT_EXPECT_FALSE(test, amp->tas2764.unmuted);

	/* A subsequent successful restore allows the same stream to resume. */
	amp->tas2764.restore_failed = false;
	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);
	KUNIT_EXPECT_EQ(test, amp->regs.active_writes, 1);
	KUNIT_EXPECT_TRUE(test, amp->tas2764.unmuted);
}

/* Partial mute followed immediately by unmute still honours the 6 ms ramp */
static void tas2764_mute_group_partial_unmute_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	struct tas2764_mute_test_amp *amp0 = &ctx->amp[0];

	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp0->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	KUNIT_EXPECT_EQ(test, amp0->regs.shutdown_writes, 0);
	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp0->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);
	KUNIT_EXPECT_EQ(test, amp0->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
			TAS2764_PWR_CTRL_ACTIVE);
	KUNIT_EXPECT_GE(test, ktime_compare(amp0->regs.last_active, amp0->tas2764.ramp_done), 0);
}

/* Partial mute (amps 0..2) followed by a full retry shuts all 6 down once */
static void tas2764_mute_group_partial_retry_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	int i;

	tas2764_mute_test_range(ctx, 0, 3, 1);
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_EQ(test, ctx->amp[i].regs.shutdown_writes, 0);

	tas2764_mute_test_all(ctx, 1);
	for (i = 0; i < TAS2764_MUTE_TEST_AMPS; i++) {
		struct tas2764_mute_test_amp *amp = &ctx->amp[i];
		ktime_t shut_t = amp->regs.last_shutdown;

		KUNIT_EXPECT_EQ(test, amp->regs.mute_writes, 1);
		KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
		KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
		KUNIT_EXPECT_GE(test, ktime_compare(shut_t, amp->tas2764.ramp_done), 0);
	}
}

/* Suspend and removal flush finish a partially muted amp's ramp and shutdown */
static void tas2764_mute_group_flush_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, true);
	struct tas2764_mute_test_amp *amp0 = &ctx->amp[0];

	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp0->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	tas2764_flush_shutdown(&amp0->tas2764);

	KUNIT_EXPECT_GE(test, ktime_compare(amp0->regs.last_shutdown, amp0->tas2764.ramp_done), 0);
	KUNIT_EXPECT_EQ(test, amp0->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
			TAS2764_PWR_CTRL_SHUTDOWN);
	KUNIT_EXPECT_EQ(test, amp0->regs.shutdown_writes, 1);
	KUNIT_EXPECT_FALSE(test, amp0->tas2764.dac_powered);
}

/* An amp outside a group (T8103, T6000, ...) keeps the synchronous sequence */
static void tas2764_mute_single_amp_test(struct kunit *test)
{
	struct tas2764_mute_test_ctx *ctx = tas2764_mute_test_setup(test, false);
	struct tas2764_mute_test_amp *amp = &ctx->amp[0];
	ktime_t before = ktime_get();

	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);

	KUNIT_EXPECT_EQ(test, amp->regs.pwr_ctrl & TAS2764_PWR_CTRL_MASK,
			TAS2764_PWR_CTRL_SHUTDOWN);
	KUNIT_EXPECT_EQ(test, amp->regs.mute_writes, 1);
	KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&amp->tas2764.shutdown_work));
	KUNIT_EXPECT_FALSE(test, amp->tas2764.dac_powered);
	/* the ramp-down and the post-shutdown waits happened in the call */
	KUNIT_EXPECT_GE(test, ktime_us_delta(ktime_get(), before), 8000);

	/* Duplicate mute after shutdown is a no-op */
	KUNIT_ASSERT_EQ(test, tas2764_mute(&amp->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	KUNIT_EXPECT_EQ(test, amp->regs.mute_writes, 1);
	KUNIT_EXPECT_EQ(test, amp->regs.shutdown_writes, 1);
}

static struct kunit_case tas2764_mute_test_cases[] = {
	KUNIT_CASE(tas2764_mute_group_stop_test),
	KUNIT_CASE(tas2764_mute_group_restart_test),
	KUNIT_CASE(tas2764_mute_group_restore_test),
	KUNIT_CASE(tas2764_mute_group_deferred_test),
	KUNIT_CASE(tas2764_mute_group_consecutive_test),
	KUNIT_CASE(tas2764_mute_deferred_consecutive_test),
	KUNIT_CASE(tas2764_mute_group_partial_unmute_test),
	KUNIT_CASE(tas2764_mute_group_partial_retry_test),
	KUNIT_CASE(tas2764_mute_group_flush_test),
	KUNIT_CASE(tas2764_mute_single_amp_test),
	{}
};

static struct kunit_suite tas2764_mute_test_suite = {
	.name = "tas2764-mute",
	.test_cases = tas2764_mute_test_cases,
};

kunit_test_suite(tas2764_mute_test_suite);
