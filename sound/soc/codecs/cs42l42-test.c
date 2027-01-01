// SPDX-License-Identifier: GPL-2.0-only
//
// KUnit tests for the clock switching in cs42l42_mute_stream().
//
// The codec runs from its internal oscillator while no stream is active.
// Unmuting the first stream moves it onto SCLK, through the PLL if the
// selected clock configuration needs one. Once the codec has left the
// oscillator it needs a working clock to answer on I2C, so these tests
// check when that switch happens and when it must not happen.

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kthread.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/sched/task.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <sound/core.h>
#include <sound/cs42l42.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "../soc-internal.h"
#include "cs42l42.h"

/* Room for a write-back of the whole register cache */
#define CS42L42_TEST_MAX_WRITES		256

#define CS42L42_TEST_HP_MUTE_MASK	(CS42L42_HP_ANA_AMUTE_MASK | \
					 CS42L42_HP_ANA_BMUTE_MASK)

/* PLL_LOCK_STATUS bit polled by cs42l42_mute_stream() */
#define CS42L42_TEST_PLL_LOCKED		BIT(0)

struct cs42l42_test_write {
	unsigned int reg;
	unsigned int val;
};

struct cs42l42_test_priv {
	struct kunit *test;

	struct cs42l42_private cs42l42;
	struct snd_soc_component component;
	struct snd_soc_dai dai;
	struct snd_soc_card soc_card;
	struct snd_card card;

	/* Register contents seen by the driver */
	u8 *regs;

	/* Every register write made by the driver, in order */
	struct cs42l42_test_write writes[CS42L42_TEST_MAX_WRITES];
	unsigned int num_writes;

	unsigned int num_lock_reads;
	bool pll_locks;

	/* Fail register access while the codec has no clock, as its I2C port does */
	bool needs_clock;
	unsigned int num_dead_accesses;

	/*
	 * A host trigger @stop_cmd on @stop_substream, run from inside the driver right
	 * after its first access to @stop_reg: a PLL lock read that saw the lock, or the
	 * write that moves the codec onto SCLK. It ends the host clock.
	 */
	struct snd_pcm_substream *stop_substream;
	int stop_cmd;
	unsigned int stop_reg;
	bool stopped;

	/* Teardown order and IRQ lifecycle tracking */
	unsigned int teardown_seq;
	unsigned int irq_startup_count;
	unsigned int irq_shutdown_count;
	unsigned int irq_shutdown_seq;
	unsigned int comp_remove_seq;
	unsigned int pwr_ctl1_seq;
	unsigned int fail_read_reg;
	unsigned int fail_read_skip;

	/*
	 * Park resume_unmute_work inside the CS42L42_PLL_LOCK_STATUS poll so
	 * concurrent hw_params()/pll_config()/src_config() races can be tested
	 * deterministically.
	 */
	struct completion pll_poll_entered;
	struct completion pll_poll_release;
	bool park_on_pll_poll;
};

static void cs42l42_test_host_stop(struct cs42l42_test_priv *priv, unsigned int reg)
{
	if (!priv->stop_substream || priv->stopped || reg != priv->stop_reg)
		return;

	priv->stopped = true;
	priv->pll_locks = false;
	KUNIT_EXPECT_EQ(priv->test, priv->dai.driver->ops->trigger(priv->stop_substream,
								   priv->stop_cmd,
								   &priv->dai), 0);
}

struct cs42l42_test_clk_param {
	unsigned int sclk;
	unsigned int rate;
	bool pll_divout_step;
};

struct cs42l42_test_power_param {
	unsigned int state;
	const char *name;
};

/* Clock configurations that run the codec from the PLL */
static const struct cs42l42_test_clk_param cs42l42_test_pll_clks[] = {
	{ .sclk = 1536000, .rate = 48000, .pll_divout_step = true },
	{ .sclk = 3072000, .rate = 48000, .pll_divout_step = false },
};

static const struct cs42l42_test_power_param cs42l42_test_low_power[] = {
	{ .state = SNDRV_CTL_POWER_D1, .name = "D1" },
	{ .state = SNDRV_CTL_POWER_D2, .name = "D2" },
	{ .state = SNDRV_CTL_POWER_D3hot, .name = "D3hot" },
	{ .state = SNDRV_CTL_POWER_D3cold, .name = "D3cold" },
};

struct cs42l42_test_stop_param {
	int cmd;
	/* The trigger that clocks the stream again afterwards */
	int restart_cmd;
	const char *name;
};

/* The host triggers that end SCLK, which can come while the resume unmute work runs */
static const struct cs42l42_test_stop_param cs42l42_test_stops[] = {
	{ SNDRV_PCM_TRIGGER_STOP, SNDRV_PCM_TRIGGER_START, "STOP" },
	{ SNDRV_PCM_TRIGGER_SUSPEND, SNDRV_PCM_TRIGGER_RESUME, "SUSPEND" },
	{ SNDRV_PCM_TRIGGER_PAUSE_PUSH, SNDRV_PCM_TRIGGER_PAUSE_RELEASE, "PAUSE_PUSH" },
};

/*
 * The codec runs from its oscillator, from SCLK, or from the PLL that SCLK feeds.
 * @pll_locks stands for a running SCLK.
 */
static bool cs42l42_test_codec_clocked(struct cs42l42_test_priv *priv)
{
	if (!(priv->regs[CS42L42_OSC_SWITCH] & CS42L42_SCLK_PRESENT_MASK))
		return true;
	if (!priv->pll_locks)
		return false;

	return !(priv->regs[CS42L42_MCLK_SRC_SEL] & CS42L42_MCLK_SRC_SEL_MASK) ||
	       (priv->regs[CS42L42_PLL_CTL1] & CS42L42_PLL_START_MASK);
}

static int cs42l42_test_reg_read(void *context, unsigned int reg, unsigned int *val)
{
	struct cs42l42_test_priv *priv = context;

	if (reg > CS42L42_MAX_REGISTER)
		return -EINVAL;

	if (priv->needs_clock && !cs42l42_test_codec_clocked(priv)) {
		priv->num_dead_accesses++;
		return -EIO;
	}

	if (priv->fail_read_reg && reg == priv->fail_read_reg) {
		if (priv->fail_read_skip)
			priv->fail_read_skip--;
		else
			return -EIO;
	}

	if (reg == CS42L42_PLL_LOCK_STATUS) {
		priv->num_lock_reads++;
		if (priv->park_on_pll_poll) {
			priv->park_on_pll_poll = false;
			complete(&priv->pll_poll_entered);
			wait_for_completion_timeout(&priv->pll_poll_release,
						    msecs_to_jiffies(2000));
		}
		*val = priv->pll_locks ? CS42L42_TEST_PLL_LOCKED : 0;
		if (*val)
			cs42l42_test_host_stop(priv, reg);
		return 0;
	}

	*val = priv->regs[reg];

	return 0;
}

static int cs42l42_test_reg_write(void *context, unsigned int reg, unsigned int val)
{
	struct cs42l42_test_priv *priv = context;

	if (reg > CS42L42_MAX_REGISTER)
		return -EINVAL;

	if (priv->needs_clock && !cs42l42_test_codec_clocked(priv)) {
		priv->num_dead_accesses++;
		return -EIO;
	}

	if (priv->num_writes < ARRAY_SIZE(priv->writes)) {
		priv->writes[priv->num_writes].reg = reg;
		priv->writes[priv->num_writes].val = val;
		priv->num_writes++;
	} else {
		KUNIT_FAIL(priv->test, "write log full at reg %#x", reg);
	}

	priv->regs[reg] = val;
	if (reg == CS42L42_PWR_CTL1 && val == 0xff)
		priv->pwr_ctl1_seq = ++priv->teardown_seq;
	if (reg != CS42L42_OSC_SWITCH || val == CS42L42_SCLK_PRESENT_MASK)
		cs42l42_test_host_stop(priv, reg);

	return 0;
}

static const struct regmap_config cs42l42_test_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = CS42L42_MAX_REGISTER,
	.reg_read = cs42l42_test_reg_read,
	.reg_write = cs42l42_test_reg_write,
	.cache_type = REGCACHE_NONE,
};

static void cs42l42_test_clear_log(struct cs42l42_test_priv *priv)
{
	priv->num_writes = 0;
	priv->num_lock_reads = 0;
}

/* Index of the first write to @reg at or after index @from, or -1 */
static int cs42l42_test_find_write(struct cs42l42_test_priv *priv,
				   unsigned int reg, int from)
{
	unsigned int i;

	for (i = max(from, 0); i < priv->num_writes; i++) {
		if (priv->writes[i].reg == reg)
			return i;
	}

	return -1;
}

/* Index of the last write to @reg, or -1 */
static int cs42l42_test_last_write(struct cs42l42_test_priv *priv, unsigned int reg)
{
	unsigned int i;

	for (i = priv->num_writes; i > 0; i--) {
		if (priv->writes[i - 1].reg == reg)
			return i - 1;
	}

	return -1;
}

static unsigned int cs42l42_test_count_writes(struct cs42l42_test_priv *priv,
					      unsigned int reg)
{
	unsigned int i, n = 0;

	for (i = 0; i < priv->num_writes; i++) {
		if (priv->writes[i].reg == reg)
			n++;
	}

	return n;
}

/* Select the clock configuration the way hw_params does */
static void cs42l42_test_set_clk(struct kunit *test, unsigned int sclk,
				 unsigned int rate)
{
	struct cs42l42_test_priv *priv = test->priv;

	KUNIT_ASSERT_EQ(test, cs42l42_pll_config(&priv->component, sclk, rate), 0);
	cs42l42_test_clear_log(priv);
}

static void cs42l42_test_set_power(struct cs42l42_test_priv *priv, unsigned int state)
{
	snd_power_change_state(priv->soc_card.snd_card, state);
}

/*
 * Check that the writes logged since the last clear are a complete switch
 * from the oscillator to SCLK through the PLL, with the headphone unmuted
 * last. The PLL output divider is only rewritten if it still holds the
 * startup value from cs42l42_pll_config(), so @check_divout must be false
 * when an earlier unmute has already set the final value.
 */
static void cs42l42_test_expect_switch_to_pll(struct kunit *test,
					      const struct cs42l42_test_clk_param *param,
					      bool check_divout)
{
	struct cs42l42_test_priv *priv = test->priv;
	int pll_start, divout, mclk_sel, sclk, hp;

	pll_start = cs42l42_test_find_write(priv, CS42L42_PLL_CTL1, 0);
	KUNIT_ASSERT_GE(test, pll_start, 0);
	KUNIT_EXPECT_TRUE(test, priv->writes[pll_start].val & CS42L42_PLL_START_MASK);

	divout = cs42l42_test_find_write(priv, CS42L42_PLL_CTL3, pll_start);
	if (check_divout && param->pll_divout_step)
		KUNIT_EXPECT_GT(test, divout, pll_start);
	else if (check_divout)
		KUNIT_EXPECT_LT(test, divout, 0);

	/* The PLL output must only be selected once the PLL has locked */
	KUNIT_EXPECT_GT(test, priv->num_lock_reads, 0);
	mclk_sel = cs42l42_test_find_write(priv, CS42L42_MCLK_SRC_SEL, pll_start);
	KUNIT_ASSERT_GT(test, mclk_sel, pll_start);
	KUNIT_EXPECT_EQ(test, priv->writes[mclk_sel].val & CS42L42_MCLK_SRC_SEL_MASK,
			CS42L42_MCLK_SRC_SEL_MASK);

	sclk = cs42l42_test_find_write(priv, CS42L42_OSC_SWITCH, mclk_sel);
	KUNIT_ASSERT_GT(test, sclk, mclk_sel);
	KUNIT_EXPECT_EQ(test, priv->writes[sclk].val, CS42L42_SCLK_PRESENT_MASK);

	hp = cs42l42_test_find_write(priv, CS42L42_HP_CTL, sclk);
	KUNIT_ASSERT_GT(test, hp, sclk);
	KUNIT_EXPECT_EQ(test, priv->writes[hp].val & CS42L42_TEST_HP_MUTE_MASK, 0);
}

/*
 * ASoC resume sets the card to D2, unmutes the playback DAIs that were
 * active at suspend and only then sets D0. That early unmute must not move
 * the codec off the oscillator: the stream is still suspended and SCLK may
 * not be running yet. It is held for the host's trigger instead.
 */
static void cs42l42_test_unmute_below_d0_does_nothing(struct kunit *test)
{
	const struct cs42l42_test_power_param *param = test->param_value;
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");

	/* A PLL configuration whose PLL would lock if it were started */
	cs42l42_test_set_clk(test, clk->sclk, clk->rate);
	cs42l42_test_set_power(priv, param->state);

	KUNIT_EXPECT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);

	KUNIT_EXPECT_EQ(test, priv->num_writes, 0);
	KUNIT_EXPECT_EQ(test, priv->num_lock_reads, 0);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK,
			CS42L42_TEST_HP_MUTE_MASK);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_OSC_SWITCH], 0);
	KUNIT_EXPECT_TRUE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK, &priv->cs42l42.resume_unmute));
}

/*
 * Use real ALSA RESUME/PREPARE ioctls and the ASoC trigger installed by
 * soc_new_pcm(). Only the host DAI and prepare callback are synthetic: the
 * host prepare, and the host trigger that starts or resumes the stream,
 * supply a working clock, so the codec's PLL locks from then on.
 */
struct cs42l42_test_pcm {
	struct snd_soc_pcm_runtime rtd;
	struct snd_soc_dai_link link;
	struct snd_soc_dai_link_ch_map map;
	struct snd_soc_dai cpu;
	struct snd_soc_dai_driver cpu_driver;
	struct snd_soc_dai *dais[2];
	struct snd_pcm_runtime runtime;
	struct snd_pcm_mmap_status status;
	struct snd_pcm_mmap_control control;
	struct snd_pcm_runtime capture_runtime;
	struct snd_pcm_mmap_status capture_status;
	struct snd_pcm_group linked_group;
	struct snd_pcm_file pcm_file;
	struct file file;
	struct cs42l42_test_priv *priv;
	unsigned int resumes;
	unsigned int suspends;
	unsigned int prepares;
	/* Whether the host trigger gets SCLK running */
	bool host_clocks;
};

static int cs42l42_test_cpu_trigger(struct snd_pcm_substream *substream,
				    int cmd, struct snd_soc_dai *dai)
{
	struct cs42l42_test_pcm *pcm = container_of(snd_soc_substream_to_rtd(substream),
						 struct cs42l42_test_pcm, rtd);

	if (cmd == SNDRV_PCM_TRIGGER_RESUME)
		pcm->resumes++;
	else if (cmd == SNDRV_PCM_TRIGGER_SUSPEND)
		pcm->suspends++;
	if (cmd == SNDRV_PCM_TRIGGER_START || cmd == SNDRV_PCM_TRIGGER_RESUME)
		pcm->priv->pll_locks = pcm->host_clocks;
	return 0;
}

static const struct snd_soc_dai_ops cs42l42_test_cpu_ops = {
	.trigger = cs42l42_test_cpu_trigger,
};

static int cs42l42_test_pcm_prepare(struct snd_pcm_substream *substream)
{
	struct cs42l42_test_pcm *pcm = container_of(snd_soc_substream_to_rtd(substream),
						 struct cs42l42_test_pcm, rtd);
	int ret;

	pcm->prepares++;
	pcm->priv->pll_locks = true;
	ret = snd_soc_pcm_dai_prepare(substream);
	if (ret)
		return ret;
	return cs42l42_mute_stream(&pcm->priv->dai, 0, substream->stream);
}

static int cs42l42_test_pcm_ioctl(struct snd_pcm_substream *substream,
				  unsigned int cmd, void *arg)
{
	return cmd == SNDRV_PCM_IOCTL1_RESET ? 0 : -EINVAL;
}

static void cs42l42_test_pcm_free(void *data)
{
	struct cs42l42_test_pcm *pcm = data;
	int stream;

	if (pcm->rtd.pcm) {
		for_each_pcm_streams(stream) {
			struct snd_pcm_substream *substream;

			substream = pcm->rtd.pcm->streams[stream].substream;
			if (!substream)
				continue;
			substream->runtime = NULL;
			if (snd_pcm_stream_linked(substream)) {
				list_move(&substream->link_list, &substream->self_group.substreams);
				substream->group = &substream->self_group;
			}
		}
	}
	snd_card_free(pcm->rtd.card->snd_card);
}

static struct cs42l42_test_pcm *cs42l42_test_pcm_init(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;
	struct snd_pcm_substream *substream;
	struct snd_card *card;
	int ret;

	pcm = kunit_kzalloc(test, sizeof(*pcm), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	KUNIT_ASSERT_EQ(test, snd_card_new(priv->component.dev, -1, NULL,
					   THIS_MODULE, 0, &card), 0);
	priv->soc_card.snd_card = card;
	priv->soc_card.dev = priv->component.dev;
	pcm->priv = priv;
	pcm->host_clocks = true;
	pcm->rtd.dev = priv->component.dev;
	pcm->rtd.card = &priv->soc_card;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cs42l42_test_pcm_free, pcm), 0);
	pcm->rtd.dai_link = &pcm->link;
	pcm->rtd.dais = pcm->dais;
	pcm->link.name = "cs42l42-resume-test";
	pcm->link.stream_name = pcm->link.name;
	pcm->link.num_cpus = 1;
	pcm->link.num_codecs = 1;
	pcm->link.ch_maps = &pcm->map;
	pcm->cpu_driver = cs42l42_dai;
	pcm->cpu_driver.ops = &cs42l42_test_cpu_ops;
	pcm->cpu.driver = &pcm->cpu_driver;
	pcm->cpu.name = "clock-provider";
	pcm->cpu.dev = priv->component.dev;
	pcm->cpu.component = &priv->component;
	pcm->dais[0] = &pcm->cpu;
	pcm->dais[1] = &priv->dai;
	/* As when a card is bound */
	mutex_lock(&client_mutex);
	ret = soc_new_pcm(&pcm->rtd);
	mutex_unlock(&client_mutex);
	KUNIT_ASSERT_EQ(test, ret, 0);
	pcm->rtd.ops.prepare = cs42l42_test_pcm_prepare;
	pcm->rtd.ops.ioctl = cs42l42_test_pcm_ioctl;
	substream = pcm->rtd.pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;
	substream->private_data = &pcm->rtd;
	substream->runtime = &pcm->runtime;
	pcm->runtime.status = &pcm->status;
	pcm->runtime.control = &pcm->control;
	pcm->runtime.info = SNDRV_PCM_INFO_RESUME;
	pcm->runtime.suspended_state = SNDRV_PCM_STATE_RUNNING;
	pcm->runtime.period_size = 128;
	mutex_init(&pcm->runtime.buffer_mutex);
	init_waitqueue_head(&pcm->runtime.sleep);
	init_waitqueue_head(&pcm->runtime.tsleep);
	pcm->pcm_file.substream = substream;
	pcm->file.private_data = &pcm->pcm_file;
	return pcm;
}

static long cs42l42_test_pcm_command(struct cs42l42_test_pcm *pcm, unsigned int cmd)
{
	return snd_pcm_f_ops[SNDRV_PCM_STREAM_PLAYBACK].unlocked_ioctl(&pcm->file, cmd, 0);
}

/*
 * Prepare and start a playback stream at D0, then suspend it the way ASoC
 * does: mute at suspend, PCM suspended, and the host no longer clocking.
 * Then the card resume's unmute at D2, and D0.
 */
static struct cs42l42_test_pcm *cs42l42_test_suspend_resume(struct kunit *test)
{
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;

	pcm = cs42l42_test_pcm_init(test);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D0);
	cs42l42_test_set_clk(test, clk->sclk, clk->rate);
	__snd_pcm_set_state(&pcm->runtime, SNDRV_PCM_STATE_SETUP);
	KUNIT_ASSERT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_PREPARE), 0);
	KUNIT_EXPECT_TRUE(test, pcm->runtime.info & SNDRV_PCM_INFO_RESUME);
	KUNIT_ASSERT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));

	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D3hot);
	KUNIT_ASSERT_EQ(test, cs42l42_mute_stream(&priv->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	KUNIT_ASSERT_EQ(test, priv->cs42l42.stream_use, 0);
	__snd_pcm_set_state(&pcm->runtime, SNDRV_PCM_STATE_SUSPENDED);
	priv->pll_locks = false;
	cs42l42_test_clear_log(priv);

	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D2);
	KUNIT_ASSERT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);
	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D0);

	/* Nothing touched the clocks before the host runs the stream again */
	KUNIT_EXPECT_EQ(test, priv->num_writes, 0);
	KUNIT_EXPECT_EQ(test, priv->num_lock_reads, 0);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);

	return pcm;
}

/*
 * PCM RESUME needs no new prepare: the host's RESUME trigger clocks the ASP,
 * and the held unmute then moves the codec onto SCLK and unmutes it.
 */
static void cs42l42_test_resume_unmutes_after_host_trigger(struct kunit *test)
{
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);

	KUNIT_EXPECT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);

	KUNIT_EXPECT_EQ(test, pcm->resumes, 1);
	KUNIT_EXPECT_EQ(test, pcm->prepares, 1);
	KUNIT_EXPECT_EQ(test, pcm->runtime.state, SNDRV_PCM_STATE_RUNNING);
	cs42l42_test_expect_switch_to_pll(test, clk, false);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					  &priv->cs42l42.resume_unmute));
}

/* A prepare instead of RESUME unmutes as usual, and the held unmute is gone */
static void cs42l42_test_resume_prepare_replaces_held_unmute(struct kunit *test)
{
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);

	KUNIT_ASSERT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_PREPARE), 0);
	KUNIT_EXPECT_EQ(test, pcm->prepares, 2);
	KUNIT_EXPECT_EQ(test, pcm->runtime.state, SNDRV_PCM_STATE_PREPARED);
	cs42l42_test_expect_switch_to_pll(test, clk, false);
	KUNIT_EXPECT_FALSE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					  &priv->cs42l42.resume_unmute));

	/* Starting it later does not switch a second time */
	cs42l42_test_clear_log(priv);
	KUNIT_EXPECT_EQ(test, priv->dai.driver->ops->trigger(pcm->pcm_file.substream,
							     SNDRV_PCM_TRIGGER_START,
							     &priv->dai), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);
	KUNIT_EXPECT_EQ(test, priv->num_writes, 0);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
}

/* A mute before the host runs the stream drops the held unmute */
static void cs42l42_test_resume_mute_drops_held_unmute(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);

	KUNIT_ASSERT_EQ(test, cs42l42_mute_stream(&priv->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	cs42l42_test_clear_log(priv);
	KUNIT_EXPECT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);

	KUNIT_EXPECT_EQ(test, pcm->resumes, 1);
	KUNIT_EXPECT_EQ(test, priv->num_writes, 0);
	KUNIT_EXPECT_EQ(test, priv->num_lock_reads, 0);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);
}

/*
 * If the host does not clock the stream after its RESUME trigger, the PLL
 * does not lock: the codec stays on the oscillator with the headphone muted,
 * and a prepare later does the whole switch.
 */
static void cs42l42_test_resume_without_host_clock(struct kunit *test)
{
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);
	pcm->host_clocks = false;

	KUNIT_EXPECT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);

	KUNIT_EXPECT_GT(test, priv->num_lock_reads, 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_OSC_SWITCH), 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_OSC_SWITCH], 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_PLL_CTL1] & CS42L42_PLL_START_MASK, 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK,
			CS42L42_TEST_HP_MUTE_MASK);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					 &priv->cs42l42.resume_unmute));

	/* Stopped and prepared again, it switches */
	cs42l42_test_clear_log(priv);
	__snd_pcm_set_state(&pcm->runtime, SNDRV_PCM_STATE_SETUP);
	KUNIT_ASSERT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_PREPARE), 0);
	cs42l42_test_expect_switch_to_pll(test, clk, false);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
}

/*
 * A PLL that fails to lock after RESUME keeps the unmute held: with no new
 * prepare, the stream's next trigger from a clocking host switches the codec
 * onto SCLK and unmutes it.
 */
static void cs42l42_test_resume_pll_fail_keeps_held_unmute(struct kunit *test)
{
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;
	struct snd_pcm_substream *substream;
	struct cs42l42_test_pcm *pcm;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);
	substream = pcm->pcm_file.substream;
	pcm->host_clocks = false;

	KUNIT_EXPECT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);
	KUNIT_EXPECT_GT(test, priv->num_lock_reads, 0);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK,
			CS42L42_TEST_HP_MUTE_MASK);
	KUNIT_EXPECT_TRUE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					 &priv->cs42l42.resume_unmute));

	/* The host clocks the next START: host DAI first, then the codec DAI */
	pcm->host_clocks = true;
	cs42l42_test_clear_log(priv);
	KUNIT_EXPECT_EQ(test, cs42l42_test_cpu_trigger(substream, SNDRV_PCM_TRIGGER_START,
						       &pcm->cpu), 0);
	KUNIT_EXPECT_EQ(test, priv->dai.driver->ops->trigger(substream,
							     SNDRV_PCM_TRIGGER_START,
							     &priv->dai), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);

	KUNIT_EXPECT_EQ(test, pcm->prepares, 1);
	cs42l42_test_expect_switch_to_pll(test, clk, false);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					  &priv->cs42l42.resume_unmute));
}

/* The host clocks the stream again with @cmd, host DAI first, and the work runs */
static void cs42l42_test_host_restart(struct kunit *test, struct cs42l42_test_pcm *pcm,
				      int cmd)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct snd_pcm_substream *substream = pcm->pcm_file.substream;

	priv->stop_substream = NULL;
	priv->pll_locks = true;
	cs42l42_test_clear_log(priv);
	KUNIT_EXPECT_EQ(test, priv->dai.driver->ops->trigger(substream, cmd, &priv->dai), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);
}

/*
 * The host stops, suspends or pauses the stream after the resume unmute work has
 * seen the PLL lock but before it moved the codec onto SCLK. The codec must stay on
 * the oscillator with the PLL stopped and the headphone muted, and the unmute stays
 * held for the stream's next trigger.
 */
static void cs42l42_test_resume_stop_after_pll_lock(struct kunit *test)
{
	const struct cs42l42_test_stop_param *param = test->param_value;
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);
	priv->stop_substream = pcm->pcm_file.substream;
	priv->stop_cmd = param->cmd;
	priv->stop_reg = CS42L42_PLL_LOCK_STATUS;

	KUNIT_EXPECT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);

	KUNIT_ASSERT_TRUE(test, priv->stopped);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_MCLK_SRC_SEL), 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_OSC_SWITCH), 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_HP_CTL), 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_PLL_CTL1] & CS42L42_PLL_START_MASK, 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK,
			CS42L42_TEST_HP_MUTE_MASK);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					 &priv->cs42l42.resume_unmute));

	/* The next trigger from a clocking host does the whole switch */
	cs42l42_test_host_restart(test, pcm, param->restart_cmd);
	cs42l42_test_expect_switch_to_pll(test, clk, false);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
	KUNIT_EXPECT_FALSE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					  &priv->cs42l42.resume_unmute));
}

/*
 * The host stops, suspends or pauses the stream while the work moves the codec onto
 * SCLK. The headphone stays muted and the unmute held. The codec stays on SCLK as a
 * stream stopped at D0 does until its mute; the next trigger only unmutes, and a
 * mute instead goes back to the oscillator.
 */
static void cs42l42_test_resume_stop_during_switch(struct kunit *test)
{
	const struct cs42l42_test_stop_param *param = test->param_value;
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;
	int hp;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);
	priv->stop_substream = pcm->pcm_file.substream;
	priv->stop_cmd = param->cmd;
	priv->stop_reg = CS42L42_OSC_SWITCH;

	KUNIT_EXPECT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	flush_work(&priv->cs42l42.resume_unmute_work);

	KUNIT_ASSERT_TRUE(test, priv->stopped);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_OSC_SWITCH], CS42L42_SCLK_PRESENT_MASK);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_HP_CTL), 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK,
			CS42L42_TEST_HP_MUTE_MASK);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
	KUNIT_EXPECT_TRUE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					 &priv->cs42l42.resume_unmute));

	/* The next trigger unmutes without a second switch */
	cs42l42_test_host_restart(test, pcm, param->restart_cmd);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_OSC_SWITCH), 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_PLL_CTL1), 0);
	hp = cs42l42_test_last_write(priv, CS42L42_HP_CTL);
	KUNIT_ASSERT_GE(test, hp, 0);
	KUNIT_EXPECT_EQ(test, priv->writes[hp].val & CS42L42_TEST_HP_MUTE_MASK, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					  &priv->cs42l42.resume_unmute));

	/* and the mute that ends the stream goes back to the oscillator */
	cs42l42_test_clear_log(priv);
	KUNIT_EXPECT_EQ(test, cs42l42_mute_stream(&priv->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_OSC_SWITCH], 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_PLL_CTL1] & CS42L42_PLL_START_MASK, 0);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);
}

/* A SoundWire codec is clocked by its bus: the D2 unmute goes ahead */
static void cs42l42_test_soundwire_unmutes_below_d0(struct kunit *test)
{
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[1];
	struct cs42l42_test_priv *priv = test->priv;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	priv->cs42l42.sdw_peripheral = kunit_kzalloc(test, sizeof(*priv->cs42l42.sdw_peripheral),
						     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, priv->cs42l42.sdw_peripheral);
	cs42l42_test_set_clk(test, clk->sclk, clk->rate);
	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D2);

	KUNIT_EXPECT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);

	cs42l42_test_expect_switch_to_pll(test, clk, false);
	KUNIT_EXPECT_FALSE(test, test_bit(SNDRV_PCM_STREAM_PLAYBACK,
					  &priv->cs42l42.resume_unmute));
}

static void cs42l42_test_capture_resume_remains_supported(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pcm *pcm;
	struct snd_pcm_substream *capture;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_pcm_init(test);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	capture = pcm->rtd.pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream;
	capture->private_data = &pcm->rtd;
	capture->runtime = &pcm->capture_runtime;
	pcm->capture_runtime.info = SNDRV_PCM_INFO_RESUME;
	pcm->capture_runtime.status = &pcm->capture_status;
	pcm->capture_runtime.suspended_state = SNDRV_PCM_STATE_RUNNING;
	__snd_pcm_set_state(&pcm->capture_runtime, SNDRV_PCM_STATE_SUSPENDED);
	pcm->pcm_file.substream = capture;
	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D0);
	KUNIT_ASSERT_EQ(test, snd_soc_pcm_dai_prepare(capture), 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	KUNIT_EXPECT_EQ(test, pcm->resumes, 1);
	KUNIT_EXPECT_EQ(test, pcm->suspends, 0);
	KUNIT_EXPECT_EQ(test, pcm->capture_runtime.state, SNDRV_PCM_STATE_RUNNING);
	KUNIT_EXPECT_EQ(test, priv->num_writes, 0);
}

/* At D0 with a locked PLL the codec moves onto the PLL output and SCLK */
static void cs42l42_test_unmute_pll_locked(struct kunit *test)
{
	const struct cs42l42_test_clk_param *param = test->param_value;
	struct cs42l42_test_priv *priv = test->priv;

	cs42l42_test_set_clk(test, param->sclk, param->rate);

	KUNIT_EXPECT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);

	cs42l42_test_expect_switch_to_pll(test, param, true);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK, 0);
}

/*
 * If the PLL does not lock the codec must stay on the oscillator with the
 * PLL stopped and the headphone muted, and the error must be returned.
 */
static void cs42l42_test_unmute_pll_lock_timeout(struct kunit *test)
{
	const struct cs42l42_test_clk_param *param = test->param_value;
	struct cs42l42_test_priv *priv = test->priv;
	int pll_stop;

	cs42l42_test_set_clk(test, param->sclk, param->rate);
	priv->pll_locks = false;

	KUNIT_EXPECT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK),
			-ETIMEDOUT);
	KUNIT_EXPECT_GT(test, priv->num_lock_reads, 0);

	/* The PLL was started, then stopped again */
	pll_stop = cs42l42_test_last_write(priv, CS42L42_PLL_CTL1);
	KUNIT_ASSERT_GE(test, pll_stop, 0);
	KUNIT_EXPECT_EQ(test, priv->writes[pll_stop].val & CS42L42_PLL_START_MASK, 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_PLL_CTL1] & CS42L42_PLL_START_MASK, 0);

	/* Still on the oscillator */
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_MCLK_SRC_SEL), 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_MCLK_SRC_SEL] & CS42L42_MCLK_SRC_SEL_MASK, 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_OSC_SWITCH), 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_OSC_SWITCH], 0);

	/* Headphone still muted, stream not counted as running */
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_HP_CTL), 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL] & CS42L42_TEST_HP_MUTE_MASK,
			CS42L42_TEST_HP_MUTE_MASK);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);
}

/*
 * A failed unmute leaves stream_use clear, so the next unmute retries the
 * whole switch instead of assuming the codec is already on SCLK.
 */
static void cs42l42_test_unmute_after_pll_lock_timeout(struct kunit *test)
{
	const struct cs42l42_test_clk_param *param = test->param_value;
	struct cs42l42_test_priv *priv = test->priv;

	cs42l42_test_set_clk(test, param->sclk, param->rate);

	priv->pll_locks = false;
	KUNIT_EXPECT_LT(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);

	cs42l42_test_clear_log(priv);
	priv->pll_locks = true;
	KUNIT_EXPECT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);

	cs42l42_test_expect_switch_to_pll(test, param, false);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
}

/* Muting the last stream goes back to the oscillator, then stops the PLL */
static void cs42l42_test_mute_returns_to_osc(struct kunit *test)
{
	const struct cs42l42_test_clk_param *param = test->param_value;
	struct cs42l42_test_priv *priv = test->priv;
	int hp, osc, mclk_sel, pll_stop;

	cs42l42_test_set_clk(test, param->sclk, param->rate);
	KUNIT_ASSERT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);
	cs42l42_test_clear_log(priv);

	KUNIT_EXPECT_EQ(test, cs42l42_mute_stream(&priv->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);

	hp = cs42l42_test_find_write(priv, CS42L42_HP_CTL, 0);
	KUNIT_ASSERT_GE(test, hp, 0);
	KUNIT_EXPECT_EQ(test, priv->writes[hp].val & CS42L42_TEST_HP_MUTE_MASK,
			CS42L42_TEST_HP_MUTE_MASK);

	osc = cs42l42_test_find_write(priv, CS42L42_OSC_SWITCH, hp);
	KUNIT_ASSERT_GT(test, osc, hp);
	KUNIT_EXPECT_EQ(test, priv->writes[osc].val, 0);

	mclk_sel = cs42l42_test_find_write(priv, CS42L42_MCLK_SRC_SEL, osc);
	KUNIT_ASSERT_GT(test, mclk_sel, osc);
	KUNIT_EXPECT_EQ(test, priv->writes[mclk_sel].val & CS42L42_MCLK_SRC_SEL_MASK, 0);

	pll_stop = cs42l42_test_find_write(priv, CS42L42_PLL_CTL1, mclk_sel);
	KUNIT_ASSERT_GT(test, pll_stop, mclk_sel);
	KUNIT_EXPECT_EQ(test, priv->writes[pll_stop].val & CS42L42_PLL_START_MASK, 0);

	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, 0);
}

/* Without the PLL the codec goes straight onto SCLK, no lock poll */
static void cs42l42_test_unmute_no_pll(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	int sclk, hp;

	/* SCLK is used directly as MCLK */
	cs42l42_test_set_clk(test, 12288000, 48000);
	priv->pll_locks = false;

	KUNIT_EXPECT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);

	KUNIT_EXPECT_EQ(test, priv->num_lock_reads, 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_PLL_CTL1), 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_MCLK_SRC_SEL), 0);

	sclk = cs42l42_test_find_write(priv, CS42L42_OSC_SWITCH, 0);
	KUNIT_ASSERT_GE(test, sclk, 0);
	KUNIT_EXPECT_EQ(test, priv->writes[sclk].val, CS42L42_SCLK_PRESENT_MASK);

	hp = cs42l42_test_find_write(priv, CS42L42_HP_CTL, sclk);
	KUNIT_ASSERT_GT(test, hp, sclk);
	KUNIT_EXPECT_EQ(test, priv->writes[hp].val & CS42L42_TEST_HP_MUTE_MASK, 0);

	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
}

static int cs42l42_test_case_init(struct kunit *test)
{
	struct cs42l42_test_priv *priv;
	struct regmap *regmap;
	struct device *dev;

	priv = kunit_kzalloc(test, sizeof(*priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, priv);
	priv->test = test;
	test->priv = priv;

	priv->regs = kunit_kzalloc(test, CS42L42_MAX_REGISTER + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, priv->regs);

	dev = kunit_device_register(test, "cs42l42_test_drv");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	regmap = devm_regmap_init(dev, NULL, priv, &cs42l42_test_regmap_config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, regmap);

	/* Construct the minimal set of driver structs */
	priv->cs42l42.dev = dev;
	priv->cs42l42.regmap = regmap;
	cs42l42_init_streams(&priv->cs42l42);

	priv->component.dev = dev;
	priv->component.card = &priv->soc_card;
	mutex_init(&priv->component.io_mutex);
	snd_soc_component_init_regmap(&priv->component, regmap);
	snd_soc_component_set_drvdata(&priv->component, &priv->cs42l42);

	priv->dai.component = &priv->component;
	priv->dai.dev = dev;
	priv->dai.name = cs42l42_dai.name;
	priv->dai.driver = &cs42l42_dai;

	priv->soc_card.snd_card = &priv->card;
#ifdef CONFIG_PM
	init_waitqueue_head(&priv->card.power_sleep);
	snd_refcount_init(&priv->card.power_ref);
#endif
	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D0);

	/* Idle codec: on the oscillator, PLL stopped, headphone muted */
	priv->regs[CS42L42_HP_CTL] = CS42L42_TEST_HP_MUTE_MASK;
	priv->pll_locks = true;
	init_completion(&priv->pll_poll_entered);
	init_completion(&priv->pll_poll_release);

	return 0;
}

static void cs42l42_test_case_exit(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;

	complete_all(&priv->pll_poll_release);
	cancel_work_sync(&priv->cs42l42.resume_unmute_work);
}

static void cs42l42_test_clk_desc(const struct cs42l42_test_clk_param *param, char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "SCLK %u Hz, %u Hz", param->sclk, param->rate);
}

static void cs42l42_test_stop_desc(const struct cs42l42_test_stop_param *param, char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%s", param->name);
}

static void cs42l42_test_power_desc(const struct cs42l42_test_power_param *param, char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%s", param->name);
}

KUNIT_ARRAY_PARAM(cs42l42_test_pll_clks, cs42l42_test_pll_clks, cs42l42_test_clk_desc);
KUNIT_ARRAY_PARAM(cs42l42_test_low_power, cs42l42_test_low_power, cs42l42_test_power_desc);
KUNIT_ARRAY_PARAM(cs42l42_test_stops, cs42l42_test_stops, cs42l42_test_stop_desc);

struct cs42l42_test_probe_cleanup {
	struct cs42l42_private *cs42l42;
	bool removed;
};

static unsigned int cs42l42_test_irq_startup(struct irq_data *d)
{
	struct cs42l42_test_priv *priv = irq_data_get_irq_chip_data(d);

	priv->irq_startup_count++;
	return 0;
}

static void cs42l42_test_irq_shutdown(struct irq_data *d)
{
	struct cs42l42_test_priv *priv = irq_data_get_irq_chip_data(d);

	priv->irq_shutdown_count++;
	priv->irq_shutdown_seq = ++priv->teardown_seq;
}

static void cs42l42_test_irq_noop(struct irq_data *d)
{
}

static struct irq_chip cs42l42_test_irq_chip = {
	.name		= "cs42l42-test",
	.irq_startup	= cs42l42_test_irq_startup,
	.irq_shutdown	= cs42l42_test_irq_shutdown,
	.irq_mask	= cs42l42_test_irq_noop,
	.irq_unmask	= cs42l42_test_irq_noop,
};

static void cs42l42_test_free_irq_desc(void *data)
{
	unsigned int irq = (unsigned long)data;

	irq_set_chip_and_handler(irq, NULL, NULL);
	irq_set_chip_data(irq, NULL);
	irq_free_desc(irq);
}

static void cs42l42_test_setup_irq(struct kunit *test, struct cs42l42_test_priv *priv)
{
	int irq;

	irq = irq_alloc_desc(NUMA_NO_NODE);
	KUNIT_ASSERT_GE(test, irq, 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_free_irq_desc,
						  (void *)(unsigned long)irq),
			0);
	irq_set_chip_and_handler(irq, &cs42l42_test_irq_chip, handle_simple_irq);
	irq_set_chip_data(irq, priv);
	irq_clear_status_flags(irq, IRQ_NOREQUEST);
	priv->cs42l42.irq = irq;
}

static void cs42l42_test_probe_cleanup_action(void *data)
{
	struct cs42l42_test_probe_cleanup *cleanup = data;

	if (!cleanup->removed)
		cs42l42_common_remove(cleanup->cs42l42);
}

static struct cs42l42_test_probe_cleanup *
cs42l42_test_probe_with_cleanup(struct kunit *test, struct cs42l42_test_priv *priv,
				const struct snd_soc_component_driver *comp_drv)
{
	struct cs42l42_test_probe_cleanup *cleanup;

	cleanup = kunit_kzalloc(test, sizeof(*cleanup), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cleanup);
	cleanup->cs42l42 = &priv->cs42l42;

	KUNIT_ASSERT_EQ(test,
			cs42l42_common_probe(&priv->cs42l42, comp_drv, &cs42l42_dai),
			0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_probe_cleanup_action,
						  cleanup),
			0);
	return cleanup;
}

static void cs42l42_test_component_remove(struct snd_soc_component *component)
{
	struct cs42l42_private *cs42l42 = snd_soc_component_get_drvdata(component);
	struct cs42l42_test_priv *priv = container_of(cs42l42, struct cs42l42_test_priv, cs42l42);

	priv->comp_remove_seq = ++priv->teardown_seq;
}

static const struct snd_soc_component_driver cs42l42_test_soc_component = {
	.remove		= cs42l42_test_component_remove,
	.endianness	= 1,
};

static void cs42l42_test_unregister_card_action(void *data)
{
	snd_soc_unregister_card(data);
}

static void cs42l42_test_common_remove_unregisters_component(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	struct cs42l42_test_probe_cleanup *cleanup;
	struct snd_soc_aux_dev *aux_dev;
	struct snd_soc_card *card;
	struct device *card_dev;

	cs42l42_test_setup_irq(test, priv);

	cleanup = cs42l42_test_probe_with_cleanup(test, priv, &cs42l42_test_soc_component);
	KUNIT_ASSERT_EQ(test, priv->irq_startup_count, 1);
	KUNIT_ASSERT_NOT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));

	/* Bind the component to a card so unregistration runs card teardown. */
	card_dev = kunit_device_register(test, "cs42l42_test_card");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card_dev);

	aux_dev = kunit_kzalloc(test, sizeof(*aux_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aux_dev);
	aux_dev->dlc.name = dev_name(cs42l42->dev);

	card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, card);
	card->name = "cs42l42-teardown-test";
	card->dev = card_dev;
	card->owner = THIS_MODULE;
	card->aux_dev = aux_dev;
	card->num_aux_devs = 1;

	KUNIT_ASSERT_EQ(test, snd_soc_register_card(card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_unregister_card_action, card),
			0);
	KUNIT_ASSERT_TRUE(test, card->instantiated);

	cs42l42->init_done = true;
	priv->teardown_seq = 0;
	priv->irq_shutdown_seq = 0;
	priv->comp_remove_seq = 0;
	priv->pwr_ctl1_seq = 0;

	cs42l42_common_remove(cs42l42);
	cleanup->removed = true;

	/*
	 * cs42l42_common_remove() must free the IRQ before unregistering the
	 * ASoC component (so the IRQ thread cannot race with card/jack
	 * teardown), and unregister the component synchronously before writing
	 * power-down registers.
	 */
	KUNIT_EXPECT_EQ(test, priv->irq_shutdown_count, 1);
	KUNIT_EXPECT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_PWR_CTL1], 0xff);
	KUNIT_EXPECT_GT(test, priv->irq_shutdown_seq, 0);
	KUNIT_EXPECT_GT(test, priv->comp_remove_seq, priv->irq_shutdown_seq);
	KUNIT_EXPECT_GT(test, priv->pwr_ctl1_seq, priv->comp_remove_seq);
}

static void cs42l42_test_init_error_preserves_probe_resources(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	struct cs42l42_test_probe_cleanup *cleanup;

	cs42l42_test_setup_irq(test, priv);
	cs42l42->devid = CS42L42_CHIP_ID;
	cleanup = cs42l42_test_probe_with_cleanup(test, priv, &cs42l42_soc_component);
	KUNIT_ASSERT_EQ(test, priv->irq_startup_count, 1);
	KUNIT_ASSERT_NOT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));

	/* Mismatched DEVID must fail init without releasing IRQ or component. */
	KUNIT_EXPECT_EQ(test, cs42l42_init(cs42l42), -ENODEV);
	KUNIT_EXPECT_FALSE(test, cs42l42->init_done);
	KUNIT_EXPECT_EQ(test, priv->irq_shutdown_count, 0);
	KUNIT_EXPECT_NOT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));

	/*
	 * An error reaching err_shutdown (after matching DEVID) must power down
	 * codec registers while still leaving probe resources to common_remove.
	 */
	priv->regs[CS42L42_DEVID_AB] = 0x42;
	priv->regs[CS42L42_DEVID_CD] = 0xa4;
	priv->regs[CS42L42_DEVID_E] = 0x20;
	priv->fail_read_reg = CS42L42_REVID;

	KUNIT_EXPECT_EQ(test, cs42l42_init(cs42l42), -EIO);
	KUNIT_EXPECT_FALSE(test, cs42l42->init_done);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_PWR_CTL1], 0xff);
	KUNIT_EXPECT_EQ(test, priv->irq_shutdown_count, 0);
	KUNIT_EXPECT_NOT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));

	/* Caller unwind via cs42l42_common_remove() must release IRQ and component once. */
	cs42l42_common_remove(cs42l42);
	cleanup->removed = true;
	KUNIT_EXPECT_EQ(test, priv->irq_shutdown_count, 1);
	KUNIT_EXPECT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));
}

static void cs42l42_test_set_jack_before_init_unplugged(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	struct snd_soc_component *comp;
	struct snd_soc_aux_dev *aux_dev;
	struct snd_soc_card *card;
	struct snd_soc_jack *jack;
	struct device *card_dev;

	cs42l42_test_setup_irq(test, priv);
	cs42l42->devid = CS42L42_CHIP_ID;
	cs42l42_test_probe_with_cleanup(test, priv, &cs42l42_soc_component);

	KUNIT_EXPECT_EQ(test, cs42l42->hs_type, CS42L42_PLUG_INVALID);
	KUNIT_EXPECT_EQ(test, cs42l42->plug_state, CS42L42_TS_UNPLUG);

	comp = snd_soc_lookup_component(cs42l42->dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, comp);

	card_dev = kunit_device_register(test, "cs42l42_test_jack_card");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card_dev);

	aux_dev = kunit_kzalloc(test, sizeof(*aux_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aux_dev);
	aux_dev->dlc.name = dev_name(cs42l42->dev);

	card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, card);
	card->name = "cs42l42-jack-test";
	card->dev = card_dev;
	card->owner = THIS_MODULE;
	card->aux_dev = aux_dev;
	card->num_aux_devs = 1;

	KUNIT_ASSERT_EQ(test, snd_soc_register_card(card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_unregister_card_action, card),
			0);

	jack = kunit_kzalloc(test, sizeof(*jack), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, jack);
	KUNIT_ASSERT_EQ(test,
			snd_soc_card_jack_new(card, "Headset", SND_JACK_HEADSET, jack),
			0);

	/*
	 * Calling set_jack() before cs42l42_init() (e.g. SoundWire attach order)
	 * must leave an empty jack unplugged instead of reporting SND_JACK_HEADSET.
	 */
	KUNIT_ASSERT_EQ(test, snd_soc_component_set_jack(comp, jack, NULL), 0);
	KUNIT_EXPECT_EQ(test, jack->status, 0);

	/* A stale reported headset status must also clear to unplugged. */
	snd_soc_jack_report(jack, SND_JACK_HEADSET, SND_JACK_HEADSET);
	KUNIT_ASSERT_EQ(test, jack->status, SND_JACK_HEADSET);
	KUNIT_ASSERT_EQ(test, snd_soc_component_set_jack(comp, jack, NULL), 0);
	KUNIT_EXPECT_EQ(test, jack->status, 0);
}

static void cs42l42_test_i2c_probe_inits_before_register(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	struct cs42l42_test_probe_cleanup *cleanup;
	struct snd_soc_component *comp;
	struct snd_soc_aux_dev *aux_dev;
	struct snd_soc_card *card;
	struct snd_soc_jack *jack;
	struct device *card_dev;

	cs42l42_test_setup_irq(test, priv);
	cs42l42->devid = CS42L42_CHIP_ID;
	priv->regs[CS42L42_DEVID_AB] = 0x42;
	priv->regs[CS42L42_DEVID_CD] = 0xa4;
	priv->regs[CS42L42_DEVID_E] = 0x20;
	priv->regs[CS42L42_REVID] = 0xa1;
	priv->regs[CS42L42_TSRS_PLUG_STATUS] = 0x00;

	cleanup = kunit_kzalloc(test, sizeof(*cleanup), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cleanup);
	cleanup->cs42l42 = cs42l42;

	KUNIT_ASSERT_EQ(test, cs42l42_common_probe_hw(cs42l42), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_probe_cleanup_action,
						  cleanup),
			0);

	/* Hardware bring-up must initialize jack state without exposing ASoC yet. */
	KUNIT_EXPECT_EQ(test, priv->irq_startup_count, 1);
	KUNIT_EXPECT_EQ(test, cs42l42->hs_type, CS42L42_PLUG_INVALID);
	KUNIT_EXPECT_EQ(test, cs42l42->plug_state, CS42L42_TS_UNPLUG);
	KUNIT_EXPECT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));

	/* Init completes before component registration. */
	KUNIT_ASSERT_EQ(test, cs42l42_init(cs42l42), 0);
	KUNIT_EXPECT_TRUE(test, cs42l42->init_done);
	KUNIT_EXPECT_EQ(test, cs42l42->hs_type, CS42L42_PLUG_INVALID);
	KUNIT_EXPECT_EQ(test, cs42l42->plug_state, CS42L42_TS_UNPLUG);
	KUNIT_EXPECT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));

	KUNIT_ASSERT_EQ(test,
			snd_soc_register_component(cs42l42->dev, &cs42l42_soc_component,
						   &cs42l42_dai, 1),
			0);
	comp = snd_soc_lookup_component(cs42l42->dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, comp);

	card_dev = kunit_device_register(test, "cs42l42_test_i2c_card");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card_dev);
	aux_dev = kunit_kzalloc(test, sizeof(*aux_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aux_dev);
	aux_dev->dlc.name = dev_name(cs42l42->dev);

	card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, card);
	card->name = "cs42l42-i2c-order-test";
	card->dev = card_dev;
	card->owner = THIS_MODULE;
	card->aux_dev = aux_dev;
	card->num_aux_devs = 1;

	KUNIT_ASSERT_EQ(test, snd_soc_register_card(card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_unregister_card_action, card),
			0);

	jack = kunit_kzalloc(test, sizeof(*jack), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, jack);
	KUNIT_ASSERT_EQ(test,
			snd_soc_card_jack_new(card, "Headset", SND_JACK_HEADSET, jack),
			0);
	KUNIT_ASSERT_EQ(test, snd_soc_component_set_jack(comp, jack, NULL), 0);
	KUNIT_EXPECT_EQ(test, jack->status, 0);

	cs42l42_common_remove(cs42l42);
	cleanup->removed = true;
	KUNIT_EXPECT_EQ(test, priv->irq_shutdown_count, 1);
	KUNIT_EXPECT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));
}

static void cs42l42_test_i2c_init_error_unwinds_without_component(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	struct cs42l42_test_probe_cleanup *cleanup;

	cs42l42_test_setup_irq(test, priv);
	cs42l42->devid = CS42L42_CHIP_ID;

	cleanup = kunit_kzalloc(test, sizeof(*cleanup), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cleanup);
	cleanup->cs42l42 = cs42l42;

	KUNIT_ASSERT_EQ(test, cs42l42_common_probe_hw(cs42l42), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_probe_cleanup_action,
						  cleanup),
			0);

	KUNIT_EXPECT_EQ(test, cs42l42_init(cs42l42), -ENODEV);
	KUNIT_EXPECT_FALSE(test, cs42l42->init_done);
	KUNIT_EXPECT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));

	cs42l42_common_remove(cs42l42);
	cleanup->removed = true;
	KUNIT_EXPECT_EQ(test, priv->irq_shutdown_count, 1);
	KUNIT_EXPECT_NULL(test, snd_soc_lookup_component(cs42l42->dev, NULL));
}

struct cs42l42_test_pll_race {
	struct cs42l42_test_priv *priv;
	struct snd_pcm_substream *substream;
	struct snd_pcm_hw_params *params;
	struct task_struct *worker;
	struct completion started;
	struct completion done;
	unsigned int sclk;
	unsigned int rate;
	int op; /* 0: pll_config, 1: src_config, 2: pcm_hw_params */
	int ret;
};

static int cs42l42_test_pll_race_fn(void *data)
{
	struct cs42l42_test_pll_race *race = data;
	struct cs42l42_test_priv *priv = race->priv;

	complete(&race->started);
	if (race->op == 0) {
		race->ret = cs42l42_pll_config(&priv->component, race->sclk, race->rate);
	} else if (race->op == 1) {
		cs42l42_src_config(&priv->component, race->rate);
		race->ret = 0;
	} else {
		race->ret = priv->dai.driver->ops->hw_params(race->substream,
							     race->params, &priv->dai);
	}
	complete_all(&race->done);

	while (!kthread_should_stop())
		schedule_timeout_interruptible(msecs_to_jiffies(10));
	return 0;
}

static void cs42l42_test_pll_race_stop(void *data)
{
	struct cs42l42_test_pll_race *race = data;

	complete_all(&race->priv->pll_poll_release);
	if (race->worker) {
		kthread_stop(race->worker);
		put_task_struct(race->worker);
		race->worker = NULL;
	}
}

static struct cs42l42_test_pll_race *
cs42l42_test_start_pll_race_worker(struct kunit *test, struct cs42l42_test_priv *priv,
				   int op, unsigned int sclk, unsigned int rate,
				   struct snd_pcm_substream *substream,
				   struct snd_pcm_hw_params *params)
{
	struct cs42l42_test_pll_race *race;

	race = kunit_kzalloc(test, sizeof(*race), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, race);
	race->priv = priv;
	race->substream = substream;
	race->params = params;
	race->sclk = sclk;
	race->rate = rate;
	race->op = op;
	race->ret = -EIO;
	init_completion(&race->started);
	init_completion(&race->done);

	race->worker = kthread_create(cs42l42_test_pll_race_fn, race, "cs42l42-pll-race");
	KUNIT_ASSERT_FALSE(test, IS_ERR(race->worker));
	get_task_struct(race->worker);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_pll_race_stop, race),
			0);
	wake_up_process(race->worker);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&race->started, msecs_to_jiffies(2000)),
			0UL);
	return race;
}

/*
 * Park resume_unmute_work inside the CS42L42_PLL_LOCK_STATUS poll (while
 * stream_use is still 0) and invoke cs42l42_pll_config() concurrently with a
 * bypass clock (12.288 MHz, mclk_src_sel == 0). stream_lock must serialize
 * pll_config() until the resume switch finishes and sets stream_use, so it
 * cannot overwrite pll_config or stop the PLL with PLL_CTL1=0 mid-switch.
 */
static void cs42l42_test_resume_unmute_serializes_pll_config(struct kunit *test)
{
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pll_race *race;
	struct cs42l42_test_pcm *pcm;
	int orig_pll_cfg;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);
	orig_pll_cfg = priv->cs42l42.pll_config;

	reinit_completion(&priv->pll_poll_entered);
	reinit_completion(&priv->pll_poll_release);
	priv->park_on_pll_poll = true;

	KUNIT_ASSERT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&priv->pll_poll_entered,
						    msecs_to_jiffies(2000)),
			0UL);

	/* stream_use is still 0 while resume_unmute_work waits for PLL lock. */
	KUNIT_ASSERT_EQ(test, priv->cs42l42.stream_use, 0);

	race = cs42l42_test_start_pll_race_worker(test, priv, 0, 12288000, 48000,
						  NULL, NULL);

	/* Must stay blocked on stream_lock without mutating pll_config. */
	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&race->done, msecs_to_jiffies(20)),
			0UL);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.pll_config, orig_pll_cfg);

	complete(&priv->pll_poll_release);
	flush_work(&priv->cs42l42.resume_unmute_work);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&race->done, msecs_to_jiffies(2000)),
			0UL);

	KUNIT_EXPECT_EQ(test, race->ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.pll_config, orig_pll_cfg);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
	KUNIT_EXPECT_TRUE(test, priv->regs[CS42L42_PLL_CTL1] & CS42L42_PLL_START_MASK);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_PLL_DIV_INT), 0U);
	cs42l42_test_expect_switch_to_pll(test, clk, false);
}

/*
 * Park resume_unmute_work inside the CS42L42_PLL_LOCK_STATUS poll and invoke
 * cs42l42_pcm_hw_params() for capture at 96 kHz (SCLK 6.144 MHz) and
 * cs42l42_src_config() concurrently. Under stream_lock, hw_params must wait
 * until resume_unmute_work finishes switching to SCLK, then observe stream_use
 * non-zero and return -EBUSY without rewriting PLL dividers, FSYNC, or SRC.
 */
static void cs42l42_test_resume_unmute_serializes_hw_params_and_src(struct kunit *test)
{
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[0];
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_test_pll_race *hw_race, *src_race;
	struct snd_pcm_substream *capture;
	struct snd_pcm_hw_params *params;
	struct cs42l42_test_pcm *pcm;
	int orig_pll_cfg;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");
	pcm = cs42l42_test_suspend_resume(test);
	orig_pll_cfg = priv->cs42l42.pll_config;

	/* Seed 48 kHz SRC setting before racing with a 96 kHz reconfiguration. */
	cs42l42_src_config(&priv->component, 48000);
	cs42l42_test_clear_log(priv);

	capture = pcm->rtd.pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream;
	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min = 96000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->max = 96000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->min = 2;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->max = 2;
	snd_mask_set_format(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT),
			    SNDRV_PCM_FORMAT_S32_LE);

	reinit_completion(&priv->pll_poll_entered);
	reinit_completion(&priv->pll_poll_release);
	priv->park_on_pll_poll = true;

	KUNIT_ASSERT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&priv->pll_poll_entered,
						    msecs_to_jiffies(2000)),
			0UL);
	KUNIT_ASSERT_EQ(test, priv->cs42l42.stream_use, 0);

	hw_race = cs42l42_test_start_pll_race_worker(test, priv, 2, 0, 96000,
						     capture, params);
	src_race = cs42l42_test_start_pll_race_worker(test, priv, 1, 0, 96000,
						      NULL, NULL);

	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&hw_race->done, msecs_to_jiffies(20)),
			0UL);
	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&src_race->done, msecs_to_jiffies(20)),
			0UL);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.pll_config, orig_pll_cfg);

	complete(&priv->pll_poll_release);
	flush_work(&priv->cs42l42.resume_unmute_work);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&hw_race->done, msecs_to_jiffies(2000)),
			0UL);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&src_race->done, msecs_to_jiffies(2000)),
			0UL);

	KUNIT_EXPECT_EQ(test, hw_race->ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, src_race->ret, 0);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.pll_config, orig_pll_cfg);
	KUNIT_EXPECT_EQ(test, priv->cs42l42.stream_use, BIT(SNDRV_PCM_STREAM_PLAYBACK));
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_PLL_DIV_INT), 0U);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_FSYNC_P_LOWER), 0U);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_ASP_TX_CH_AP_RES), 0U);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_IN_ASRC_CLK), 0U);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_OUT_ASRC_CLK), 0U);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_IN_ASRC_CLK] & CS42L42_CLK_IASRC_SEL_MASK,
			CS42L42_CLK_IASRC_SEL_6 << CS42L42_CLK_IASRC_SEL_SHIFT);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_OUT_ASRC_CLK] & CS42L42_CLK_OASRC_SEL_MASK,
			CS42L42_CLK_IASRC_SEL_6 << CS42L42_CLK_OASRC_SEL_SHIFT);
	cs42l42_test_expect_switch_to_pll(test, clk, false);

	/*
	 * Once the stream is muted back to the oscillator (stream_use == 0),
	 * the same 96 kHz hw_params succeeds and updates PLL, FSYNC, and SRC.
	 */
	KUNIT_ASSERT_EQ(test, cs42l42_mute_stream(&priv->dai, 1, SNDRV_PCM_STREAM_PLAYBACK), 0);
	KUNIT_EXPECT_EQ(test, priv->dai.driver->ops->hw_params(capture, params, &priv->dai), 0);
	KUNIT_EXPECT_NE(test, priv->cs42l42.pll_config, orig_pll_cfg);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_IN_ASRC_CLK] & CS42L42_CLK_IASRC_SEL_MASK,
			CS42L42_CLK_IASRC_SEL_12 << CS42L42_CLK_IASRC_SEL_SHIFT);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_OUT_ASRC_CLK] & CS42L42_CLK_OASRC_SEL_MASK,
			CS42L42_CLK_IASRC_SEL_12 << CS42L42_CLK_OASRC_SEL_SHIFT);
}

static bool cs42l42_test_cached_volatile_reg(struct device *dev,
					     unsigned int reg)
{
	return reg == CS42L42_CODEC_STATUS;
}

static const struct regmap_config cs42l42_test_cached_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = CS42L42_MAX_REGISTER,
	.reg_read = cs42l42_test_reg_read,
	.reg_write = cs42l42_test_reg_write,
	.volatile_reg = cs42l42_test_cached_volatile_reg,
	.cache_type = REGCACHE_MAPLE,
};

static void cs42l42_test_suspend_regmap_read_error(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	struct regmap *cached;
	unsigned int val = 0;

	cached = devm_regmap_init(cs42l42->dev, NULL, priv,
				  &cs42l42_test_cached_regmap_config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cached);
	cs42l42->regmap = cached;
	dev_set_drvdata(cs42l42->dev, cs42l42);
	mutex_init(&cs42l42->irq_lock);
	cs42l42->init_done = true;

	/* Seed pre-shutdown hardware state and mark PDN_DONE immediately ready. */
	priv->regs[CS42L42_HP_CTL] = 0x05;
	priv->regs[CS42L42_ASP_RX_DAI0_EN] = 0x03;
	priv->regs[CS42L42_PWR_CTL1] = 0x20;
	priv->regs[CS42L42_CODEC_STATUS] = CS42L42_PDN_DONE_MASK;
	priv->fail_read_reg = CS42L42_HP_CTL;

	KUNIT_ASSERT_EQ(test, cs42l42_suspend(cs42l42->dev), 0);
	KUNIT_EXPECT_TRUE(test, cs42l42->suspended);

	/*
	 * Successfully saved registers must hold their pre-shutdown values in
	 * the cache, whereas a register whose read failed must be dropped from
	 * cache rather than poisoned with stack garbage or the shutdown value.
	 */
	KUNIT_EXPECT_EQ(test, regmap_read(cached, CS42L42_ASP_RX_DAI0_EN, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 0x03U);
	KUNIT_EXPECT_EQ(test, regmap_read(cached, CS42L42_PWR_CTL1, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 0x20U);
	KUNIT_EXPECT_EQ(test, regmap_read(cached, CS42L42_HP_CTL, &val), -EBUSY);

	/* Restore must sync valid registers without flushing garbage to HP_CTL. */
	priv->fail_read_reg = 0;
	priv->regs[CS42L42_HP_CTL] = 0x00;
	priv->regs[CS42L42_ASP_RX_DAI0_EN] = 0x00;
	priv->regs[CS42L42_PWR_CTL1] = 0xff;
	cs42l42_test_clear_log(priv);
	cs42l42_resume_restore(cs42l42->dev);

	KUNIT_EXPECT_FALSE(test, cs42l42->suspended);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_ASP_RX_DAI0_EN], 0x03U);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_PWR_CTL1], 0x20U);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_HP_CTL), 0U);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_HP_CTL], 0x00U);
}

struct cs42l42_test_capture_sleep_param {
	/* SCLK already runs when the registers are written back */
	bool sclk_at_restore;
	/* User space prepares the stream again instead of PCM RESUME */
	bool prepare;
	const char *name;
};

static const struct cs42l42_test_capture_sleep_param cs42l42_test_capture_sleeps[] = {
	{ .sclk_at_restore = true, .name = "RESUME, SCLK back before the codec" },
	{ .sclk_at_restore = false, .name = "RESUME, SCLK back at the trigger" },
	{ .sclk_at_restore = true, .prepare = true, .name = "PREPARE" },
};

static void cs42l42_test_capture_sleep_desc(const struct cs42l42_test_capture_sleep_param *param,
					    char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%s", param->name);
}

KUNIT_ARRAY_PARAM(cs42l42_test_capture_sleeps, cs42l42_test_capture_sleeps,
		  cs42l42_test_capture_sleep_desc);

/* What a reset leaves in the codec: the driver's own register defaults */
static void cs42l42_test_reset_codec(struct cs42l42_test_priv *priv)
{
	unsigned int i;

	memset(priv->regs, 0, CS42L42_MAX_REGISTER + 1);
	for (i = 0; i < cs42l42_regmap.num_reg_defaults; i++)
		priv->regs[cs42l42_regmap.reg_defaults[i].reg] =
			cs42l42_regmap.reg_defaults[i].def;
	priv->regs[CS42L42_CODEC_STATUS] = CS42L42_PDN_DONE_MASK;
}

/*
 * ASoC's card suspend does not mute a capture stream, so one that is open over a
 * sleep has the codec on the PLL when the driver saves the registers and resets
 * it. The write-back must leave the reset codec on its oscillator, where it still
 * answers and gets all its registers back, jack interrupt masks included. The
 * stream moves it onto the PLL again once the host runs it.
 */
static void cs42l42_test_capture_open_over_sleep(struct kunit *test)
{
	const struct cs42l42_test_capture_sleep_param *param = test->param_value;
	const struct cs42l42_test_clk_param *clk = &cs42l42_test_pll_clks[1];
	const unsigned int plug_mask = CS42L42_RS_PLUG_MASK | CS42L42_RS_UNPLUG_MASK;
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	/* The driver's register map and cache, without the I2C paging */
	const struct regmap_config config = {
		.reg_bits = 16,
		.val_bits = 8,
		.max_register = CS42L42_MAX_REGISTER,
		.reg_read = cs42l42_test_reg_read,
		.reg_write = cs42l42_test_reg_write,
		.readable_reg = cs42l42_readable_register,
		.volatile_reg = cs42l42_volatile_register,
		.reg_defaults = cs42l42_regmap.reg_defaults,
		.num_reg_defaults = cs42l42_regmap.num_reg_defaults,
		.cache_type = cs42l42_regmap.cache_type,
	};
	struct snd_pcm_substream *capture;
	struct cs42l42_test_pcm *pcm;
	int start, pll, sclk;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "card power state needs CONFIG_PM");

	cs42l42_test_reset_codec(priv);
	cs42l42->regmap = devm_regmap_init(cs42l42->dev, NULL, priv, &config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cs42l42->regmap);
	snd_soc_component_init_regmap(&priv->component, cs42l42->regmap);
	dev_set_drvdata(cs42l42->dev, cs42l42);
	mutex_init(&cs42l42->irq_lock);
	cs42l42->init_done = true;
	priv->needs_clock = true;

	pcm = cs42l42_test_pcm_init(test);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	capture = pcm->rtd.pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream;
	capture->private_data = &pcm->rtd;
	capture->runtime = &pcm->capture_runtime;
	pcm->capture_runtime.info = SNDRV_PCM_INFO_RESUME;
	pcm->capture_runtime.status = &pcm->capture_status;
	pcm->capture_runtime.suspended_state = SNDRV_PCM_STATE_RUNNING;
	pcm->pcm_file.substream = capture;

	/* A headset microphone being recorded, with the jack interrupts on */
	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D0);
	KUNIT_ASSERT_EQ(test, regmap_write(cs42l42->regmap, CS42L42_TSRS_PLUG_INT_MASK,
					   plug_mask), 0);
	cs42l42_test_set_clk(test, clk->sclk, clk->rate);
	KUNIT_ASSERT_EQ(test, cs42l42_test_pcm_prepare(capture), 0);
	KUNIT_ASSERT_EQ(test, cs42l42->stream_use, BIT(SNDRV_PCM_STREAM_CAPTURE));
	KUNIT_ASSERT_EQ(test, priv->regs[CS42L42_OSC_SWITCH], CS42L42_SCLK_PRESENT_MASK);

	/* The host keeps SCLK running until after the codec's suspend */
	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D3hot);
	KUNIT_ASSERT_EQ(test, priv->dai.driver->ops->trigger(capture, SNDRV_PCM_TRIGGER_SUSPEND,
							     &priv->dai), 0);
	__snd_pcm_set_state(&pcm->capture_runtime, SNDRV_PCM_STATE_SUSPENDED);
	cs42l42_test_clear_log(priv);
	KUNIT_ASSERT_EQ(test, cs42l42_suspend(cs42l42->dev), 0);
	KUNIT_EXPECT_EQ(test, priv->num_dead_accesses, 0);

	cs42l42_test_reset_codec(priv);
	priv->pll_locks = param->sclk_at_restore;
	cs42l42_test_clear_log(priv);

	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D2);
	KUNIT_ASSERT_EQ(test, cs42l42_resume(cs42l42->dev), 0);
	cs42l42_resume_restore(cs42l42->dev);
	cs42l42_test_set_power(priv, SNDRV_CTL_POWER_D0);

	KUNIT_EXPECT_EQ(test, priv->num_dead_accesses, 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_TSRS_PLUG_INT_MASK], plug_mask);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_OSC_SWITCH], 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_MCLK_SRC_SEL], 0);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_PLL_CTL1], 0);
	KUNIT_EXPECT_EQ(test, cs42l42->stream_use, 0);

	cs42l42_test_clear_log(priv);
	if (param->prepare)
		KUNIT_ASSERT_EQ(test, cs42l42_test_pcm_prepare(capture), 0);
	else
		KUNIT_ASSERT_EQ(test, cs42l42_test_pcm_command(pcm, SNDRV_PCM_IOCTL_RESUME), 0);
	flush_work(&cs42l42->resume_unmute_work);

	start = cs42l42_test_find_write(priv, CS42L42_PLL_CTL1, 0);
	pll = cs42l42_test_find_write(priv, CS42L42_MCLK_SRC_SEL, 0);
	sclk = cs42l42_test_find_write(priv, CS42L42_OSC_SWITCH, 0);
	KUNIT_EXPECT_GE(test, start, 0);
	KUNIT_EXPECT_GT(test, pll, start);
	KUNIT_EXPECT_GT(test, sclk, pll);
	KUNIT_EXPECT_GT(test, priv->num_lock_reads, 0);
	KUNIT_EXPECT_EQ(test, priv->num_dead_accesses, 0);
	KUNIT_EXPECT_EQ(test, cs42l42->stream_use, BIT(SNDRV_PCM_STREAM_CAPTURE));
	KUNIT_EXPECT_EQ(test, cs42l42->resume_unmute, 0);
}

static void cs42l42_test_hw_params_error_preserves_asp_regs(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct snd_pcm_substream *playback, *capture;
	struct snd_pcm_hw_params *params;
	struct cs42l42_test_pcm *pcm;

	pcm = cs42l42_test_pcm_init(test);
	playback = pcm->rtd.pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;
	capture = pcm->rtd.pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream;

	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->min = 2;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->max = 2;
	snd_mask_set_format(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT),
			    SNDRV_PCM_FORMAT_S32_LE);

	/* Unsupported clock/rate (-EINVAL) must not mutate playback ASP regs. */
	priv->cs42l42.sclk = 1234567;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min = 48000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->max = 48000;
	priv->regs[CS42L42_ASP_RX_DAI0_CH1_AP_RES] = 0xaa;
	priv->regs[CS42L42_ASP_RX_DAI0_EN] = 0x00;
	priv->regs[CS42L42_SP_RX_CH_SEL] = 0x55;
	cs42l42_test_clear_log(priv);

	KUNIT_EXPECT_EQ(test, priv->dai.driver->ops->hw_params(playback, params, &priv->dai),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, priv->num_writes, 0U);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_ASP_RX_DAI0_CH1_AP_RES], 0xaaU);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_ASP_RX_DAI0_EN], 0x00U);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_SP_RX_CH_SEL], 0x55U);

	/* Active stream conflict (-EBUSY) must not mutate capture ASP regs. */
	priv->cs42l42.sclk = 0;
	cs42l42_test_set_clk(test, 1536000, 48000);
	priv->pll_locks = true;
	KUNIT_ASSERT_EQ(test, cs42l42_mute_stream(&priv->dai, 0, SNDRV_PCM_STREAM_PLAYBACK), 0);

	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min = 96000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->max = 96000;
	priv->regs[CS42L42_ASP_TX_CH_AP_RES] = 0x33;
	priv->regs[CS42L42_ASP_TX_CH2_BIT_LSB] = 0x44;
	cs42l42_test_clear_log(priv);

	KUNIT_EXPECT_EQ(test, priv->dai.driver->ops->hw_params(capture, params, &priv->dai),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, priv->num_writes, 0U);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_ASP_TX_CH_AP_RES], 0x33U);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_ASP_TX_CH2_BIT_LSB], 0x44U);
}

static void cs42l42_test_unplug_clears_hs_type_for_set_jack(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	struct snd_soc_component *comp;
	struct snd_soc_aux_dev *aux_dev;
	struct snd_soc_card *card;
	struct snd_soc_jack *jack;
	struct device *card_dev;

	cs42l42_test_setup_irq(test, priv);
	cs42l42->devid = CS42L42_CHIP_ID;
	cs42l42_test_probe_with_cleanup(test, priv, &cs42l42_soc_component);

	comp = snd_soc_lookup_component(cs42l42->dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, comp);

	card_dev = kunit_device_register(test, "cs42l42_test_unplug_card");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card_dev);
	aux_dev = kunit_kzalloc(test, sizeof(*aux_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aux_dev);
	aux_dev->dlc.name = dev_name(cs42l42->dev);

	card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, card);
	card->name = "cs42l42-unplug";
	card->dev = card_dev;
	card->owner = THIS_MODULE;
	card->aux_dev = aux_dev;
	card->num_aux_devs = 1;

	KUNIT_ASSERT_EQ(test, snd_soc_register_card(card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_unregister_card_action, card),
			0);

	jack = kunit_kzalloc(test, sizeof(*jack), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, jack);
	KUNIT_ASSERT_EQ(test,
			snd_soc_card_jack_new(card, "Headset", SND_JACK_HEADSET, jack),
			0);

	/* Simulate an active plugged headset before unplug IRQ arrives. */
	cs42l42->init_done = true;
	cs42l42->plug_state = CS42L42_TS_PLUG;
	cs42l42->hs_type = CS42L42_PLUG_CTIA;
	KUNIT_ASSERT_EQ(test, snd_soc_component_set_jack(comp, jack, NULL), 0);
	KUNIT_EXPECT_EQ(test, jack->status, SND_JACK_HEADSET);

	/* Mask all interrupts except tip-sense unplug. */
	priv->regs[CS42L42_ADC_OVFL_INT_MASK] = 0xff;
	priv->regs[CS42L42_MIXER_INT_MASK] = 0xff;
	priv->regs[CS42L42_SRC_INT_MASK] = 0xff;
	priv->regs[CS42L42_ASP_RX_INT_MASK] = 0xff;
	priv->regs[CS42L42_ASP_TX_INT_MASK] = 0xff;
	priv->regs[CS42L42_CODEC_INT_MASK] = 0xff;
	priv->regs[CS42L42_DET_INT1_MASK] = 0xff;
	priv->regs[CS42L42_DET_INT2_MASK] = 0xff;
	priv->regs[CS42L42_SRCPL_INT_MASK] = 0xff;
	priv->regs[CS42L42_VPMON_INT_MASK] = 0xff;
	priv->regs[CS42L42_PLL_LOCK_INT_MASK] = 0xff;
	priv->regs[CS42L42_TSRS_PLUG_INT_MASK] = 0x00;
	priv->regs[CS42L42_TSRS_PLUG_STATUS] =
		CS42L42_TS_UNPLUG << CS42L42_TS_PLUG_SHIFT;

	KUNIT_ASSERT_EQ(test, cs42l42_irq_thread(0, cs42l42), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, cs42l42->plug_state, CS42L42_TS_UNPLUG);
	KUNIT_EXPECT_EQ(test, cs42l42->hs_type, CS42L42_PLUG_INVALID);
	KUNIT_EXPECT_EQ(test, jack->status, 0);

	/* Re-attaching the jack after unplug must keep it reported unplugged. */
	KUNIT_ASSERT_EQ(test, snd_soc_component_set_jack(comp, jack, NULL), 0);
	KUNIT_EXPECT_EQ(test, jack->status, 0);
}

static void cs42l42_test_detect_and_button_read_errors(struct kunit *test)
{
	struct cs42l42_test_priv *priv = test->priv;
	struct cs42l42_private *cs42l42 = &priv->cs42l42;
	struct snd_soc_component *comp;
	struct snd_soc_aux_dev *aux_dev;
	struct snd_soc_card *card;
	struct snd_soc_jack *jack;
	struct device *card_dev;

	cs42l42_test_setup_irq(test, priv);
	cs42l42->devid = CS42L42_CHIP_ID;
	cs42l42_test_probe_with_cleanup(test, priv, &cs42l42_soc_component);

	comp = snd_soc_lookup_component(cs42l42->dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, comp);

	card_dev = kunit_device_register(test, "cs42l42_test_det_err_card");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card_dev);
	aux_dev = kunit_kzalloc(test, sizeof(*aux_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aux_dev);
	aux_dev->dlc.name = dev_name(cs42l42->dev);

	card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, card);
	card->name = "cs42l42-det";
	card->dev = card_dev;
	card->owner = THIS_MODULE;
	card->aux_dev = aux_dev;
	card->num_aux_devs = 1;

	KUNIT_ASSERT_EQ(test, snd_soc_register_card(card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cs42l42_test_unregister_card_action, card),
			0);

	jack = kunit_kzalloc(test, sizeof(*jack), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, jack);
	KUNIT_ASSERT_EQ(test,
			snd_soc_card_jack_new(card, "Headset",
					      SND_JACK_HEADSET | SND_JACK_BTN_0 |
					      SND_JACK_BTN_1 | SND_JACK_BTN_2 |
					      SND_JACK_BTN_3, jack),
			0);

	/* TSRS_PLUG_STATUS read error during init must leave plug_state UNPLUG. */
	priv->regs[CS42L42_DEVID_AB] = 0x42;
	priv->regs[CS42L42_DEVID_CD] = 0xa4;
	priv->regs[CS42L42_DEVID_E] = 0x20;
	priv->regs[CS42L42_REVID] = 0xa1;
	cs42l42->plug_state = CS42L42_TS_PLUG;
	priv->fail_read_reg = CS42L42_TSRS_PLUG_STATUS;
	KUNIT_ASSERT_EQ(test, cs42l42_init(cs42l42), 0);
	KUNIT_EXPECT_EQ(test, cs42l42->plug_state, CS42L42_TS_UNPLUG);
	KUNIT_EXPECT_EQ(test, cs42l42->hs_type, CS42L42_PLUG_INVALID);

	KUNIT_ASSERT_EQ(test, snd_soc_component_set_jack(comp, jack, NULL), 0);
	KUNIT_EXPECT_EQ(test, jack->status, 0);

	/* HS_DET_STATUS read error during auto-detect must keep PLUG_INVALID. */
	priv->regs[CS42L42_ADC_OVFL_INT_MASK] = 0xff;
	priv->regs[CS42L42_MIXER_INT_MASK] = 0xff;
	priv->regs[CS42L42_SRC_INT_MASK] = 0xff;
	priv->regs[CS42L42_ASP_RX_INT_MASK] = 0xff;
	priv->regs[CS42L42_ASP_TX_INT_MASK] = 0xff;
	priv->regs[CS42L42_CODEC_INT_MASK] = 0x00;
	priv->regs[CS42L42_CODEC_STATUS] = CS42L42_HSDET_AUTO_DONE_MASK;
	priv->regs[CS42L42_DET_INT1_MASK] = 0xff;
	priv->regs[CS42L42_DET_INT2_MASK] = 0xff;
	priv->regs[CS42L42_SRCPL_INT_MASK] = 0xff;
	priv->regs[CS42L42_VPMON_INT_MASK] = 0xff;
	priv->regs[CS42L42_PLL_LOCK_INT_MASK] = 0xff;
	priv->regs[CS42L42_TSRS_PLUG_INT_MASK] = 0xff;
	cs42l42->hs_type = CS42L42_PLUG_CTIA;
	priv->fail_read_reg = CS42L42_HS_DET_STATUS;

	cs42l42_test_clear_log(priv);
	KUNIT_ASSERT_EQ(test, cs42l42_irq_thread(0, cs42l42), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, cs42l42->hs_type, CS42L42_PLUG_INVALID);
	KUNIT_EXPECT_EQ(test, jack->status, 0);

	/*
	 * Manual fallback read error on HS_DET_STATUS must also clear hs_type
	 * to PLUG_INVALID without writing CS42L42_HS_SWITCH_CTL from garbage.
	 */
	priv->regs[CS42L42_CODEC_INT_MASK] = 0x00;
	priv->regs[CS42L42_CODEC_STATUS] = CS42L42_HSDET_AUTO_DONE_MASK;
	priv->regs[CS42L42_HS_DET_STATUS] =
		CS42L42_PLUG_HEADPHONE << CS42L42_HSDET_TYPE_SHIFT;
	priv->regs[CS42L42_TSRS_PLUG_INT_MASK] = 0xff;
	cs42l42->hs_type = CS42L42_PLUG_CTIA;
	priv->fail_read_reg = CS42L42_HS_DET_STATUS;
	priv->fail_read_skip = 1;
	cs42l42_test_clear_log(priv);

	KUNIT_ASSERT_EQ(test, cs42l42_irq_thread(0, cs42l42), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, cs42l42->hs_type, CS42L42_PLUG_INVALID);
	KUNIT_EXPECT_EQ(test, jack->status, 0);
	KUNIT_EXPECT_EQ(test, cs42l42_test_count_writes(priv, CS42L42_HS_SWITCH_CTL), 1U);
	priv->fail_read_skip = 0;

	/* DET_STATUS2 read error on button press must report no phantom button. */
	cs42l42->plug_state = CS42L42_TS_PLUG;
	cs42l42->btn_det_event_dbnce = 0;
	priv->regs[CS42L42_CODEC_INT_MASK] = 0xff;
	priv->regs[CS42L42_TSRS_PLUG_INT_MASK] = 0xff;
	priv->regs[CS42L42_DET_INT2_MASK] = 0x00;
	priv->regs[CS42L42_DET_INT_STATUS2] = CS42L42_M_DETECT_FT_MASK;
	priv->fail_read_reg = CS42L42_DET_STATUS2;
	cs42l42_test_clear_log(priv);

	KUNIT_ASSERT_EQ(test, cs42l42_irq_thread(0, cs42l42), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, jack->status, 0);
	KUNIT_EXPECT_GE(test, cs42l42_test_count_writes(priv, CS42L42_MIC_DET_CTL1), 2U);
	KUNIT_EXPECT_EQ(test, priv->regs[CS42L42_DET_INT2_MASK] &
			CS42L42_M_DETECT_FT_MASK, 0U);
}

static struct kunit_case cs42l42_test_cases[] = {
	KUNIT_CASE_PARAM(cs42l42_test_unmute_below_d0_does_nothing,
			 cs42l42_test_low_power_gen_params),
	KUNIT_CASE(cs42l42_test_resume_unmutes_after_host_trigger),
	KUNIT_CASE(cs42l42_test_resume_prepare_replaces_held_unmute),
	KUNIT_CASE(cs42l42_test_resume_mute_drops_held_unmute),
	KUNIT_CASE(cs42l42_test_resume_without_host_clock),
	KUNIT_CASE(cs42l42_test_resume_pll_fail_keeps_held_unmute),
	KUNIT_CASE_PARAM(cs42l42_test_resume_stop_after_pll_lock, cs42l42_test_stops_gen_params),
	KUNIT_CASE_PARAM(cs42l42_test_resume_stop_during_switch, cs42l42_test_stops_gen_params),
	KUNIT_CASE(cs42l42_test_soundwire_unmutes_below_d0),
	KUNIT_CASE(cs42l42_test_capture_resume_remains_supported),
	KUNIT_CASE_PARAM(cs42l42_test_unmute_pll_locked, cs42l42_test_pll_clks_gen_params),
	KUNIT_CASE_PARAM(cs42l42_test_unmute_pll_lock_timeout, cs42l42_test_pll_clks_gen_params),
	KUNIT_CASE_PARAM(cs42l42_test_unmute_after_pll_lock_timeout,
			 cs42l42_test_pll_clks_gen_params),
	KUNIT_CASE_PARAM(cs42l42_test_mute_returns_to_osc, cs42l42_test_pll_clks_gen_params),
	KUNIT_CASE(cs42l42_test_unmute_no_pll),
	KUNIT_CASE(cs42l42_test_common_remove_unregisters_component),
	KUNIT_CASE(cs42l42_test_init_error_preserves_probe_resources),
	KUNIT_CASE(cs42l42_test_set_jack_before_init_unplugged),
	KUNIT_CASE(cs42l42_test_i2c_probe_inits_before_register),
	KUNIT_CASE(cs42l42_test_i2c_init_error_unwinds_without_component),
	KUNIT_CASE(cs42l42_test_resume_unmute_serializes_pll_config),
	KUNIT_CASE(cs42l42_test_resume_unmute_serializes_hw_params_and_src),
	KUNIT_CASE(cs42l42_test_suspend_regmap_read_error),
	KUNIT_CASE_PARAM(cs42l42_test_capture_open_over_sleep,
			 cs42l42_test_capture_sleeps_gen_params),
	KUNIT_CASE(cs42l42_test_hw_params_error_preserves_asp_regs),
	KUNIT_CASE(cs42l42_test_unplug_clears_hs_type_for_set_jack),
	KUNIT_CASE(cs42l42_test_detect_and_button_read_errors),
	{ } /* terminator */
};

static struct kunit_suite cs42l42_test_suite = {
	.name = "snd-soc-cs42l42-test",
	.init = cs42l42_test_case_init,
	.exit = cs42l42_test_case_exit,
	.test_cases = cs42l42_test_cases,
};

kunit_test_suite(cs42l42_test_suite);

MODULE_IMPORT_NS("SND_SOC_CS42L42_CORE");
MODULE_DESCRIPTION("KUnit test for Cirrus Logic cs42l42 codec driver");
MODULE_LICENSE("GPL");
