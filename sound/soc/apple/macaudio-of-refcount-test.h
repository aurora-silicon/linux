/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * KUnit tests verifying OF device_node refcount balance across
 * macaudio_parse_of(), probe unwind (-EPROBE_DEFER / errors), Speaker Sense
 * link truncation, and platform driver remove.
 */
#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/test.h>
#include <linux/kref.h>

static struct device_node *macaudio_of_test_node(struct kunit *test,
						 const char *name)
{
	struct device_node *np = of_find_node_by_name(NULL, name);

	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_put_kunit(test, np);
	return np;
}

static unsigned int macaudio_of_refcount(const struct device_node *np)
{
	return kref_read(&np->kobj.kref);
}

static int macaudio_of_test_set_tdm_slot(struct snd_soc_dai *dai,
					 unsigned int tx_mask,
					 unsigned int rx_mask,
					 int slots, int slot_width)
{
	return 0;
}

static const struct snd_soc_dai_ops macaudio_of_test_fe_dai_ops = {
	.set_tdm_slot = macaudio_of_test_set_tdm_slot,
};

static struct snd_soc_dai_driver macaudio_of_test_cpu_be_dais[] = {
	{
		.name = "kunit-be-cpu-0",
		.playback = {
			.stream_name = "KUnit BE0 Playback",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
		.capture = {
			.stream_name = "KUnit BE0 Capture",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
	},
	{
		.name = "kunit-be-cpu-1",
		.playback = {
			.stream_name = "KUnit BE1 Playback",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
		.capture = {
			.stream_name = "KUnit BE1 Capture",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
	},
};

static struct snd_soc_dai_driver macaudio_of_test_cpu_full_dais[] = {
	{
		.name = "kunit-be-cpu-0",
		.playback = {
			.stream_name = "KUnit BE0 Playback",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
		.capture = {
			.stream_name = "KUnit BE0 Capture",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
	},
	{
		.name = "kunit-be-cpu-1",
		.playback = {
			.stream_name = "KUnit BE1 Playback",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
		.capture = {
			.stream_name = "KUnit BE1 Capture",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
	},
	{
		.name = "mca-pcm-0",
		.ops = &macaudio_of_test_fe_dai_ops,
		.playback = {
			.stream_name = "PCM0 TX",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
		.capture = {
			.stream_name = "PCM0 RX",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
	},
	{
		.name = "mca-pcm-1",
		.ops = &macaudio_of_test_fe_dai_ops,
		.playback = {
			.stream_name = "PCM1 TX",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S32_LE,
		},
	},
};

static struct snd_soc_dai_driver macaudio_of_test_codec_dai = {
	.name = "kunit-codec",
	.playback = {
		.stream_name = "KUnit Codec Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S32_LE,
	},
	.capture = {
		.stream_name = "KUnit Codec Capture",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S32_LE,
	},
};

static const struct snd_soc_component_driver macaudio_of_test_cpu_comp = {
	.name = "macaudio-kunit-cpu",
};

static const struct snd_soc_dapm_widget macaudio_of_test_hp_widgets[] = {
	SND_SOC_DAPM_OUTPUT("Jack HP"),
	SND_SOC_DAPM_INPUT("Jack HS"),
};

static const struct snd_soc_component_driver macaudio_of_test_hp_comp = {
	.name = "macaudio-kunit-hp",
	.dapm_widgets = macaudio_of_test_hp_widgets,
	.num_dapm_widgets = ARRAY_SIZE(macaudio_of_test_hp_widgets),
};

static const struct snd_soc_component_driver macaudio_of_test_spk_comp = {
	.name = "macaudio-kunit-spk",
};

static void macaudio_of_test_register_comp(struct kunit *test,
					   const char *dev_name,
					   struct device_node *np,
					   const struct snd_soc_component_driver *comp,
					   struct snd_soc_dai_driver *dais,
					   int num_dais)
{
	struct device *dev;
	int ret;

	dev = kunit_device_register(test, dev_name);
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	dev->of_node = np;

	ret = devm_snd_soc_register_component(dev, comp, dais, num_dais);
	KUNIT_ASSERT_EQ(test, ret, 0);
}

struct macaudio_of_test_env {
	struct device_node *cpu;
	struct device_node *cpu_nosense;
	struct device_node *cpu_missing;
	struct device_node *codec_a;
	struct device_node *codec_b;
	struct device_node *codec_hp;
	struct device_node *codec_missing;
};

static void macaudio_of_test_setup_env(struct kunit *test,
				       struct macaudio_of_test_env *env,
				       bool with_fe)
{
	env->cpu = macaudio_of_test_node(test, "macaudio-kunit-of-cpu");
	env->cpu_nosense = macaudio_of_test_node(test, "macaudio-kunit-of-cpu-nosense");
	env->cpu_missing = macaudio_of_test_node(test, "macaudio-kunit-of-cpu-missing");
	env->codec_a = macaudio_of_test_node(test, "macaudio-kunit-of-codec-a");
	env->codec_b = macaudio_of_test_node(test, "macaudio-kunit-of-codec-b");
	env->codec_hp = macaudio_of_test_node(test, "macaudio-kunit-of-codec-hp");
	env->codec_missing = macaudio_of_test_node(test, "macaudio-kunit-of-codec-missing");

	if (with_fe)
		macaudio_of_test_register_comp(test, "of-cpu-fe", env->cpu,
					       &macaudio_of_test_cpu_comp,
					       macaudio_of_test_cpu_full_dais,
					       ARRAY_SIZE(macaudio_of_test_cpu_full_dais));
	else
		macaudio_of_test_register_comp(test, "of-cpu", env->cpu,
					       &macaudio_of_test_cpu_comp,
					       macaudio_of_test_cpu_be_dais,
					       ARRAY_SIZE(macaudio_of_test_cpu_be_dais));

	macaudio_of_test_register_comp(test, "of-cpu-nosense", env->cpu_nosense,
				       &macaudio_of_test_cpu_comp,
				       macaudio_of_test_cpu_be_dais,
				       ARRAY_SIZE(macaudio_of_test_cpu_be_dais));
	macaudio_of_test_register_comp(test, "of-codec-a", env->codec_a,
				       &macaudio_of_test_spk_comp,
				       &macaudio_of_test_codec_dai, 1);
	macaudio_of_test_register_comp(test, "of-codec-b", env->codec_b,
				       &macaudio_of_test_spk_comp,
				       &macaudio_of_test_codec_dai, 1);
	macaudio_of_test_register_comp(test, "of-codec-hp", env->codec_hp,
				       &macaudio_of_test_hp_comp,
				       &macaudio_of_test_codec_dai, 1);
}

static void macaudio_of_test_pdev_unregister(void *data)
{
	platform_device_unregister(data);
	/* A worker drops the references of the card's device links. */
	device_link_wait_removal();
}

/*
 * Mid-BE codec -EPROBE_DEFER releases:
 * - the failing codec phandle from macaudio_parse_of_component(),
 * - the earlier codec parsed in the same BE (be_index == 1), and
 * - all nodes from the previously completed BE (be_index == 0).
 */
static void macaudio_of_refcount_be_codec_defer(struct kunit *test)
{
	struct macaudio_of_test_env env;
	struct device_node *card_np, *link_np, *cpu_child, *codec_child;
	struct device *card_dev;
	struct macaudio_snd_data *ma;
	unsigned int cpu_base, a_base, b_base, miss_base;
	unsigned int link_base, cpu_ch_base, codec_ch_base;
	int ret;

	macaudio_of_test_setup_env(test, &env, false);
	card_np = macaudio_of_test_node(test, "macaudio-kunit-of-card-be-defer");
	link_np = of_get_child_by_name(card_np, "dai-link-0");
	KUNIT_ASSERT_NOT_NULL(test, link_np);
	of_node_put_kunit(test, link_np);
	cpu_child = of_get_child_by_name(link_np, "cpu");
	KUNIT_ASSERT_NOT_NULL(test, cpu_child);
	of_node_put_kunit(test, cpu_child);
	codec_child = of_get_child_by_name(link_np, "codec");
	KUNIT_ASSERT_NOT_NULL(test, codec_child);
	of_node_put_kunit(test, codec_child);

	cpu_base = macaudio_of_refcount(env.cpu);
	a_base = macaudio_of_refcount(env.codec_a);
	b_base = macaudio_of_refcount(env.codec_b);
	miss_base = macaudio_of_refcount(env.codec_missing);
	link_base = macaudio_of_refcount(link_np);
	cpu_ch_base = macaudio_of_refcount(cpu_child);
	codec_ch_base = macaudio_of_refcount(codec_child);

	card_dev = kunit_device_register(test, "of-card-be-defer");
	KUNIT_ASSERT_FALSE(test, IS_ERR(card_dev));
	card_dev->of_node = card_np;

	ma = devm_kzalloc(card_dev, sizeof(*ma), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ma);
	ma->card.dev = card_dev;
	ma->cfg = &macaudio_fallback_cfg;

	ret = macaudio_parse_of(ma);
	KUNIT_EXPECT_EQ(test, ret, -EPROBE_DEFER);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_a), a_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_b), b_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_missing), miss_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(link_np), link_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(cpu_child), cpu_ch_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(codec_child), codec_ch_base);

	kunit_device_unregister(test, card_dev);
}

/*
 * CPU DAI -EPROBE_DEFER after codecs have already been parsed for the same BE
 * releases both the failing CPU phandle and all codecs parsed for that BE.
 */
static void macaudio_of_refcount_be_cpu_defer(struct kunit *test)
{
	struct macaudio_of_test_env env;
	struct device_node *card_np;
	struct device *card_dev;
	struct macaudio_snd_data *ma;
	unsigned int cpu_miss_base, a_base, b_base;
	int ret;

	macaudio_of_test_setup_env(test, &env, false);
	card_np = macaudio_of_test_node(test, "macaudio-kunit-of-card-cpu-defer");

	cpu_miss_base = macaudio_of_refcount(env.cpu_missing);
	a_base = macaudio_of_refcount(env.codec_a);
	b_base = macaudio_of_refcount(env.codec_b);

	card_dev = kunit_device_register(test, "of-card-cpu-defer");
	KUNIT_ASSERT_FALSE(test, IS_ERR(card_dev));
	card_dev->of_node = card_np;

	ma = devm_kzalloc(card_dev, sizeof(*ma), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ma);
	ma->card.dev = card_dev;
	ma->cfg = &macaudio_fallback_cfg;

	ret = macaudio_parse_of(ma);
	KUNIT_EXPECT_EQ(test, ret, -EPROBE_DEFER);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu_missing), cpu_miss_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_a), a_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_b), b_base);

	kunit_device_unregister(test, card_dev);
}

/*
 * Error while parsing a subsequent dai-link releases all OF node references
 * acquired for earlier dai-links as well as the failing child node.
 */
static void macaudio_of_refcount_later_link_error(struct kunit *test)
{
	struct macaudio_of_test_env env;
	struct device_node *card_np, *link1_np;
	struct device *card_dev;
	struct macaudio_snd_data *ma;
	unsigned int cpu_base, hp_base, link1_base;
	int ret;

	macaudio_of_test_setup_env(test, &env, false);
	card_np = macaudio_of_test_node(test, "macaudio-kunit-of-card-later-err");
	link1_np = of_get_child_by_name(card_np, "dai-link-1");
	KUNIT_ASSERT_NOT_NULL(test, link1_np);
	of_node_put_kunit(test, link1_np);

	cpu_base = macaudio_of_refcount(env.cpu);
	hp_base = macaudio_of_refcount(env.codec_hp);
	link1_base = macaudio_of_refcount(link1_np);

	card_dev = kunit_device_register(test, "of-card-later-err");
	KUNIT_ASSERT_FALSE(test, IS_ERR(card_dev));
	card_dev->of_node = card_np;

	ma = devm_kzalloc(card_dev, sizeof(*ma), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ma);
	ma->card.dev = card_dev;
	ma->cfg = &macaudio_fallback_cfg;

	ret = macaudio_parse_of(ma);
	KUNIT_EXPECT_LT(test, ret, 0);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(link1_np), link1_base);

	kunit_device_unregister(test, card_dev);
}

/*
 * Sense-less card truncates the Speaker Sense FE link via memmove; devm unwind
 * releases the shifted BE references exactly once with no leak or double-put.
 */
static void macaudio_of_refcount_sense_dropped_unwind(struct kunit *test)
{
	struct macaudio_of_test_env env;
	struct device_node *card_np;
	struct device *card_dev;
	struct macaudio_snd_data *ma;
	unsigned int cpu_base, hp_base;
	int ret;

	macaudio_of_test_setup_env(test, &env, false);
	card_np = macaudio_of_test_node(test, "macaudio-kunit-of-card-nosense");

	cpu_base = macaudio_of_refcount(env.cpu_nosense);
	hp_base = macaudio_of_refcount(env.codec_hp);

	card_dev = kunit_device_register(test, "of-card-nosense");
	KUNIT_ASSERT_FALSE(test, IS_ERR(card_dev));
	card_dev->of_node = card_np;

	ma = devm_kzalloc(card_dev, sizeof(*ma), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ma);
	ma->card.dev = card_dev;
	ma->cfg = &macaudio_fallback_cfg;

	ret = macaudio_parse_of(ma);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, ma->has_sense, 0);
	/* 2 retained FE links (Primary, Secondary) + 1 BE link */
	KUNIT_EXPECT_EQ(test, ma->card.num_links, 3);
	/* The trailing vacated slot after memmove is cleared */
	KUNIT_EXPECT_NULL(test, ma->card.dai_link[ma->card.num_links].cpus);
	KUNIT_EXPECT_NULL(test, ma->card.dai_link[ma->card.num_links].codecs);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu_nosense), cpu_base + 1);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base + 1);

	/* Simulates probe failure/deferral unwind or driver remove */
	kunit_device_unregister(test, card_dev);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu_nosense), cpu_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base);
}

/*
 * Multi-BE card with Speaker Sense retained (J313 config): all CPU and codec
 * references stay held until devm teardown and then drop back to baseline.
 */
static void macaudio_of_refcount_sense_kept_unwind(struct kunit *test)
{
	struct macaudio_of_test_env env;
	struct device_node *card_np;
	struct device *card_dev;
	struct macaudio_snd_data *ma;
	unsigned int cpu_base, a_base, b_base, hp_base;
	int ret;

	macaudio_of_test_setup_env(test, &env, false);
	card_np = macaudio_of_test_node(test, "macaudio-kunit-of-card-sense");

	cpu_base = macaudio_of_refcount(env.cpu);
	a_base = macaudio_of_refcount(env.codec_a);
	b_base = macaudio_of_refcount(env.codec_b);
	hp_base = macaudio_of_refcount(env.codec_hp);

	card_dev = kunit_device_register(test, "of-card-sense");
	KUNIT_ASSERT_FALSE(test, IS_ERR(card_dev));
	card_dev->of_node = card_np;

	ma = devm_kzalloc(card_dev, sizeof(*ma), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ma);
	ma->card.dev = card_dev;
	ma->cfg = &macaudio_j313_cfg;

	ret = macaudio_parse_of(ma);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, ma->has_sense, 1);
	/* 3 FE links + 2 Speaker BEs + 1 Headphones BE */
	KUNIT_EXPECT_EQ(test, ma->card.num_links, 6);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base + 3);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_a), a_base + 1);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_b), b_base + 1);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base + 1);

	kunit_device_unregister(test, card_dev);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_a), a_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_b), b_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base);
}

static struct platform_device *
macaudio_of_test_add_pdev(struct kunit *test, const char *name,
			  struct device_node *card_np)
{
	struct platform_device *pdev;
	int ret;

	pdev = platform_device_alloc(name, PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	device_set_node(&pdev->dev, of_fwnode_handle(of_node_get(card_np)));

	ret = platform_device_add(pdev);
	if (ret) {
		platform_device_put(pdev);
		KUNIT_FAIL(test, "platform_device_add failed: %d", ret);
		return NULL;
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							macaudio_of_test_pdev_unregister,
							pdev), 0);
	return pdev;
}

/*
 * Full platform_probe() error after macaudio_parse_of():
 * ma_of_codec_a lacks "Jack HP"/"Jack HS" DAPM widgets, so macaudio_parse_of()
 * succeeds and snd_soc_register_card() fails in macaudio_late_probe(); probe
 * unwind triggers devm teardown and releases every BE OF node reference.
 */
static void macaudio_of_refcount_platform_probe_error(struct kunit *test)
{
	struct macaudio_of_test_env env;
	struct device_node *card_np;
	struct platform_device *pdev;
	unsigned int cpu_base, a_base, card_base;

	macaudio_of_test_setup_env(test, &env, true);
	card_np = macaudio_of_test_node(test, "macaudio-kunit-of-card-probe-err");

	cpu_base = macaudio_of_refcount(env.cpu);
	a_base = macaudio_of_refcount(env.codec_a);
	card_base = macaudio_of_refcount(card_np);

	pdev = macaudio_of_test_add_pdev(test, "macaudio-kunit-err", card_np);
	KUNIT_ASSERT_NOT_NULL(test, pdev);

	KUNIT_EXPECT_NULL(test, pdev->dev.driver);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_a), a_base);

	kunit_release_action(test, macaudio_of_test_pdev_unregister, pdev);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_a), a_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(card_np), card_base);
}

/*
 * Full platform_probe() when ASoC defers card instantiation (missing FE DAI
 * "mca-pcm-0" keeps the card on ASoC's unbind_card_list): references stay held
 * while the driver remains bound and are released once the device is removed.
 */
static void macaudio_of_refcount_platform_deferred_remove(struct kunit *test)
{
	struct macaudio_of_test_env env;
	struct device_node *card_np;
	struct platform_device *pdev;
	struct macaudio_snd_data *ma;
	unsigned int cpu_base, hp_base, card_base;

	macaudio_of_test_setup_env(test, &env, false);
	card_np = macaudio_of_test_node(test, "macaudio-kunit-of-card-plat");

	cpu_base = macaudio_of_refcount(env.cpu);
	hp_base = macaudio_of_refcount(env.codec_hp);
	card_base = macaudio_of_refcount(card_np);

	pdev = macaudio_of_test_add_pdev(test, "macaudio-kunit-defer", card_np);
	KUNIT_ASSERT_NOT_NULL(test, pdev);

	KUNIT_ASSERT_PTR_EQ(test, pdev->dev.driver, &macaudio_snd_driver.driver);
	ma = dev_get_drvdata(&pdev->dev);
	KUNIT_ASSERT_NOT_NULL(test, ma);
	KUNIT_EXPECT_FALSE(test, ma->card.instantiated);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base + 1);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base + 1);

	kunit_release_action(test, macaudio_of_test_pdev_unregister, pdev);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(card_np), card_base);
}

/*
 * Full platform_probe() -> snd_soc_register_card() instantiation ->
 * platform_remove() -> snd_soc_unregister_card() -> devm teardown:
 * references stay held while the card is registered and drop back to
 * baseline once the platform device is removed.
 */
static void macaudio_of_refcount_platform_probe_remove(struct kunit *test)
{
	struct macaudio_of_test_env env;
	struct device_node *card_np;
	struct platform_device *pdev;
	struct macaudio_snd_data *ma;
	unsigned int cpu_base, hp_base, card_base;

	macaudio_of_test_setup_env(test, &env, true);
	card_np = macaudio_of_test_node(test, "macaudio-kunit-of-card-plat");

	cpu_base = macaudio_of_refcount(env.cpu);
	hp_base = macaudio_of_refcount(env.codec_hp);
	card_base = macaudio_of_refcount(card_np);

	pdev = macaudio_of_test_add_pdev(test, "macaudio-kunit-bound", card_np);
	KUNIT_ASSERT_NOT_NULL(test, pdev);

	KUNIT_ASSERT_PTR_EQ(test, pdev->dev.driver, &macaudio_snd_driver.driver);
	ma = dev_get_drvdata(&pdev->dev);
	KUNIT_ASSERT_NOT_NULL(test, ma);
	KUNIT_EXPECT_TRUE(test, ma->card.instantiated);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base + 1);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base + 1);

	/* Triggers macaudio_snd_platform_remove() then devres_release_all() */
	kunit_release_action(test, macaudio_of_test_pdev_unregister, pdev);

	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.cpu), cpu_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(env.codec_hp), hp_base);
	KUNIT_EXPECT_EQ(test, macaudio_of_refcount(card_np), card_base);
}

static int macaudio_of_refcount_test_init(struct kunit *test)
{
	return of_overlay_apply_kunit(test, macaudio_kunit);
}

static struct kunit_case macaudio_of_refcount_cases[] = {
	KUNIT_CASE(macaudio_of_refcount_be_codec_defer),
	KUNIT_CASE(macaudio_of_refcount_be_cpu_defer),
	KUNIT_CASE(macaudio_of_refcount_later_link_error),
	KUNIT_CASE(macaudio_of_refcount_sense_dropped_unwind),
	KUNIT_CASE(macaudio_of_refcount_sense_kept_unwind),
	KUNIT_CASE(macaudio_of_refcount_platform_probe_error),
	KUNIT_CASE(macaudio_of_refcount_platform_deferred_remove),
	KUNIT_CASE(macaudio_of_refcount_platform_probe_remove),
	{}
};

static struct kunit_suite macaudio_of_refcount_suite = {
	.name = "apple-macaudio-of-refcount",
	.init = macaudio_of_refcount_test_init,
	.test_cases = macaudio_of_refcount_cases,
};

kunit_test_suite(macaudio_of_refcount_suite);
