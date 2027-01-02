// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024 Cirrus Logic, Inc. and
//                    Cirrus Logic International Semiconductor Ltd.

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <sound/control.h>
#include <sound/soc.h>
#include <sound/soc-card.h>
#include <sound/soc-component.h>
#include <sound/soc-dpcm.h>

struct soc_card_test_priv {
	struct device *card_dev;
	struct snd_soc_card *card;
};

static const struct snd_kcontrol_new test_card_controls[] = {
	SOC_SINGLE("Fee", SND_SOC_NOPM, 0, 1, 0),
	SOC_SINGLE("Fi", SND_SOC_NOPM, 1, 1, 0),
	SOC_SINGLE("Fo", SND_SOC_NOPM, 2, 1, 0),
	SOC_SINGLE("Fum", SND_SOC_NOPM, 3, 1, 0),
	SOC_SINGLE("Left Fee", SND_SOC_NOPM, 4, 1, 0),
	SOC_SINGLE("Right Fee", SND_SOC_NOPM, 5, 1, 0),
	SOC_SINGLE("Left Fi", SND_SOC_NOPM, 6, 1, 0),
	SOC_SINGLE("Right Fi", SND_SOC_NOPM, 7, 1, 0),
	SOC_SINGLE("Left Fo", SND_SOC_NOPM, 8, 1, 0),
	SOC_SINGLE("Right Fo", SND_SOC_NOPM, 9, 1, 0),
	SOC_SINGLE("Left Fum", SND_SOC_NOPM, 10, 1, 0),
	SOC_SINGLE("Right Fum", SND_SOC_NOPM, 11, 1, 0),
};

static void test_snd_soc_card_get_kcontrol(struct kunit *test)
{
	struct soc_card_test_priv *priv = test->priv;
	struct snd_soc_card *card = priv->card;
	struct snd_kcontrol *kc;
	struct soc_mixer_control *mc;
	int i, ret;

	ret = snd_soc_add_card_controls(card, test_card_controls, ARRAY_SIZE(test_card_controls));
	KUNIT_ASSERT_EQ(test, ret, 0);

	/* Look up every control */
	for (i = 0; i < ARRAY_SIZE(test_card_controls); ++i) {
		kc = snd_soc_card_get_kcontrol(card, test_card_controls[i].name);
		KUNIT_EXPECT_NOT_ERR_OR_NULL_MSG(test, kc, "Failed to find '%s'\n",
						 test_card_controls[i].name);
		if (!kc)
			continue;

		/* Test that it is the correct control */
		mc = (struct soc_mixer_control *)kc->private_value;
		KUNIT_EXPECT_EQ_MSG(test, mc->shift, i, "For '%s'\n", test_card_controls[i].name);
	}

	/* Test some names that should not be found */
	kc = snd_soc_card_get_kcontrol(card, "None");
	KUNIT_EXPECT_NULL(test, kc);

	kc = snd_soc_card_get_kcontrol(card, "Left None");
	KUNIT_EXPECT_NULL(test, kc);

	kc = snd_soc_card_get_kcontrol(card, "Left");
	KUNIT_EXPECT_NULL(test, kc);

	kc = snd_soc_card_get_kcontrol(card, NULL);
	KUNIT_EXPECT_NULL(test, kc);
}

#ifdef CONFIG_PM_SLEEP
struct soc_card_test_resume {
	struct snd_soc_card card;
	struct snd_soc_dai_link link;
	struct snd_soc_dai_link_component codec;
	struct completion started;
	bool resumed;
	bool removed_in_resume;
};

static int soc_card_test_suspend(struct snd_soc_component *component)
{
	return 0;
}

static int soc_card_test_resume(struct snd_soc_component *component)
{
	struct soc_card_test_resume *state = dev_get_drvdata(component->dev);

	complete(&state->started);
	/* As long as a codec that is set up again over a slow bus */
	msleep(50);
	WRITE_ONCE(state->resumed, true);
	return 0;
}

static void soc_card_test_remove(struct snd_soc_component *component)
{
	struct soc_card_test_resume *state = dev_get_drvdata(component->dev);

	state->removed_in_resume = !READ_ONCE(state->resumed);
	/*
	 * Only waits if the core did not. The component is still on the card's
	 * list here, so a failed test leaves no work behind that uses freed memory.
	 */
	flush_work(&component->card->deferred_resume_work);
}

static const struct snd_soc_component_driver soc_card_test_component = {
	.suspend = soc_card_test_suspend,
	.resume = soc_card_test_resume,
	.remove = soc_card_test_remove,
};

static struct snd_soc_dai_driver soc_card_test_dai = {
	.name = "soc-card-test-dai",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
};

KUNIT_DEFINE_ACTION_WRAPPER(soc_card_test_unregister_component,
			    snd_soc_unregister_component, struct device *);
KUNIT_DEFINE_ACTION_WRAPPER(soc_card_test_unregister_card,
			    snd_soc_unregister_card, struct snd_soc_card *);

/* The resume runs in a work item: a component that goes away has to wait for it. */
static void test_snd_soc_card_unbind_in_resume(struct kunit *test)
{
	struct soc_card_test_resume *state;
	struct snd_soc_dai_link *link;
	struct snd_soc_card *card;
	struct device *card_dev, *codec_dev;

	state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, state);
	init_completion(&state->started);
	card = &state->card;
	link = &state->link;

	codec_dev = kunit_device_register(test, "soc-card-test-codec");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, codec_dev);
	dev_set_drvdata(codec_dev, state);
	card_dev = kunit_device_register(test, "soc-card-test-resume");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card_dev);

	KUNIT_ASSERT_EQ(test, snd_soc_register_component(codec_dev, &soc_card_test_component,
							 &soc_card_test_dai, 1), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, soc_card_test_unregister_component,
							codec_dev), 0);

	state->codec.name = dev_name(codec_dev);
	state->codec.dai_name = soc_card_test_dai.name;
	link->name = "Test";
	link->stream_name = "Test";
	link->cpus = &snd_soc_dummy_dlc;
	link->num_cpus = 1;
	link->codecs = &state->codec;
	link->num_codecs = 1;
	card->name = "soc-card-test-resume";
	card->dev = card_dev;
	card->owner = THIS_MODULE;
	card->dai_link = link;
	card->num_links = 1;
	KUNIT_ASSERT_EQ(test, snd_soc_register_card(card), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, soc_card_test_unregister_card,
							card), 0);
	KUNIT_ASSERT_TRUE(test, snd_soc_card_is_instantiated(card));

	KUNIT_ASSERT_EQ(test, snd_soc_suspend(card_dev), 0);
	KUNIT_ASSERT_EQ(test, snd_soc_resume(card_dev), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&state->started, HZ), 0);

	kunit_release_action(test, soc_card_test_unregister_component, codec_dev);
	KUNIT_EXPECT_TRUE(test, state->resumed);
	KUNIT_EXPECT_FALSE(test, state->removed_in_resume);
	KUNIT_EXPECT_FALSE(test, snd_soc_card_is_instantiated(card));
}

struct soc_card_test_dpcm {
	struct snd_soc_card card;
	struct snd_soc_dai_link links[2];
	struct snd_soc_dai_link_component be_cpu;
	struct snd_soc_dpcm dpcm;
	unsigned int prepares;
};

static int soc_card_test_be_prepare(struct snd_pcm_substream *substream, struct snd_soc_dai *dai)
{
	struct soc_card_test_dpcm *state = dev_get_drvdata(dai->dev);

	state->prepares++;
	return 0;
}

static const struct snd_soc_component_driver soc_card_test_be_component = { };

static const struct snd_soc_dai_ops soc_card_test_be_ops = {
	.prepare = soc_card_test_be_prepare,
};

static struct snd_soc_dai_driver soc_card_test_be_dai = {
	.name = "soc-card-test-be",
	.playback = {
		.stream_name = "BE Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &soc_card_test_be_ops,
};

/*
 * A suspend doesn't stop a stream that is prepared but not started. The Back End may have lost
 * its setup all the same, so the prepare after the resume has to reach it.
 */
static void test_snd_soc_card_suspend_prepared(struct kunit *test)
{
	const int stream = SNDRV_PCM_STREAM_PLAYBACK;
	struct snd_soc_pcm_runtime *fe, *be;
	struct snd_pcm_substream *substream;
	struct soc_card_test_dpcm *state;
	struct snd_soc_card *card;
	struct device *card_dev, *be_dev;

	state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, state);
	card = &state->card;

	be_dev = kunit_device_register(test, "soc-card-test-be");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, be_dev);
	dev_set_drvdata(be_dev, state);
	card_dev = kunit_device_register(test, "soc-card-test-dpcm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card_dev);
	KUNIT_ASSERT_EQ(test, snd_soc_register_component(be_dev, &soc_card_test_be_component,
							 &soc_card_test_be_dai, 1), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, soc_card_test_unregister_component,
							be_dev), 0);

	state->links[0].name = "FE";
	state->links[0].stream_name = "FE";
	state->links[0].dynamic = 1;
	state->links[0].cpus = &snd_soc_dummy_dlc;
	state->links[0].num_cpus = 1;
	state->links[0].codecs = &snd_soc_dummy_dlc;
	state->links[0].num_codecs = 1;
	state->be_cpu.name = dev_name(be_dev);
	state->be_cpu.dai_name = soc_card_test_be_dai.name;
	state->links[1].name = "BE";
	state->links[1].stream_name = "BE";
	state->links[1].no_pcm = 1;
	state->links[1].cpus = &state->be_cpu;
	state->links[1].num_cpus = 1;
	state->links[1].codecs = &snd_soc_dummy_dlc;
	state->links[1].num_codecs = 1;
	card->name = "soc-card-test-dpcm";
	card->dev = card_dev;
	card->owner = THIS_MODULE;
	card->dai_link = state->links;
	card->num_links = ARRAY_SIZE(state->links);
	KUNIT_ASSERT_EQ(test, snd_soc_register_card(card), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, soc_card_test_unregister_card,
							card), 0);

	/* Connect them as an open does, with the Back End's parameters set. */
	fe = snd_soc_get_pcm_runtime(card, &state->links[0]);
	be = snd_soc_get_pcm_runtime(card, &state->links[1]);
	KUNIT_ASSERT_NOT_NULL(test, fe);
	KUNIT_ASSERT_NOT_NULL(test, be);
	state->dpcm.fe = fe;
	state->dpcm.be = be;
	list_add(&state->dpcm.list_be, &fe->dpcm[stream].be_clients);
	list_add(&state->dpcm.list_fe, &be->dpcm[stream].fe_clients);
	be->dpcm[stream].state = SND_SOC_DPCM_STATE_HW_PARAMS;
	substream = snd_soc_dpcm_get_substream(fe, stream);
	substream->private_data = fe;

	KUNIT_EXPECT_EQ(test, substream->ops->prepare(substream), 0);
	KUNIT_EXPECT_EQ(test, state->prepares, 1U);
	/* It is set up: another prepare leaves it alone. */
	KUNIT_EXPECT_EQ(test, substream->ops->prepare(substream), 0);
	KUNIT_EXPECT_EQ(test, state->prepares, 1U);

	KUNIT_EXPECT_EQ(test, snd_soc_suspend(card_dev), 0);
	KUNIT_EXPECT_EQ(test, snd_soc_resume(card_dev), 0);
	flush_work(&card->deferred_resume_work);
	/* A start without a prepare is still allowed from this state. */
	KUNIT_EXPECT_EQ(test, be->dpcm[stream].state, SND_SOC_DPCM_STATE_STOP);
	KUNIT_EXPECT_EQ(test, substream->ops->prepare(substream), 0);
	KUNIT_EXPECT_EQ(test, state->prepares, 2U);
	KUNIT_EXPECT_EQ(test, be->dpcm[stream].state, SND_SOC_DPCM_STATE_PREPARE);

	list_del(&state->dpcm.list_be);
	list_del(&state->dpcm.list_fe);
}
#endif /* CONFIG_PM_SLEEP */

static int soc_card_test_case_init(struct kunit *test)
{
	struct soc_card_test_priv *priv;
	struct device *dev;
	int ret;

	priv = kunit_kzalloc(test, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	test->priv = priv;

	priv->card = kunit_kzalloc(test, sizeof(*priv->card), GFP_KERNEL);
	if (!priv->card)
		return -ENOMEM;

	dev = kunit_device_register(test, "sound-soc-card-test");
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	priv->card_dev = get_device(dev);
	if (!priv->card_dev)
		return -ENODEV;

	priv->card->name = "soc-card-test";
	priv->card->dev = priv->card_dev;
	priv->card->owner = THIS_MODULE;

	ret = snd_soc_register_card(priv->card);
	if (ret) {
		put_device(priv->card_dev);
		return ret;
	}

	return 0;
}

static void soc_card_test_case_exit(struct kunit *test)
{
	struct soc_card_test_priv *priv = test->priv;

	if (priv->card)
		snd_soc_unregister_card(priv->card);

	if (priv->card_dev)
		put_device(priv->card_dev);
}

static struct kunit_case soc_card_test_cases[] = {
	KUNIT_CASE(test_snd_soc_card_get_kcontrol),
#ifdef CONFIG_PM_SLEEP
	KUNIT_CASE(test_snd_soc_card_unbind_in_resume),
	KUNIT_CASE(test_snd_soc_card_suspend_prepared),
#endif
	{}
};

static struct kunit_suite soc_card_test_suite = {
	.name = "soc-card",
	.test_cases = soc_card_test_cases,
	.init = soc_card_test_case_init,
	.exit = soc_card_test_case_exit,
};

kunit_test_suites(&soc_card_test_suite);

MODULE_DESCRIPTION("ASoC soc-card KUnit test");
MODULE_LICENSE("GPL");
