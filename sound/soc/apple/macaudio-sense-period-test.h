/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * KUnit tests for Speaker Sense front-end period-size constraints in
 * macaudio_fe_startup().
 */
#include <kunit/test.h>
#include <linux/sizes.h>
#include <sound/pcm_params.h>

struct macaudio_sense_period_fixture {
	struct macaudio_snd_data ma;
	struct macaudio_link_props link_props[MACAUDIO_NUM_FE_LINKS];
	struct snd_soc_dai_link dai_link;
	struct snd_soc_pcm_runtime rtd;
	struct snd_card snd_card;
	struct snd_pcm pcm;
	struct snd_pcm_substream substream;
	struct snd_pcm_runtime runtime;
};

static struct macaudio_sense_period_fixture *
macaudio_sense_period_fixture_alloc(struct kunit *test, unsigned int link_id)
{
	struct macaudio_sense_period_fixture *f;
	struct snd_pcm_hw_constraints *constrs;
	int k, stream;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	memcpy(f->link_props, macaudio_fe_link_props, sizeof(f->link_props));
	f->ma.link_props = f->link_props;
	f->ma.max_channels = 6;
	snd_soc_card_set_drvdata(&f->ma.card, &f->ma);

	f->dai_link.id = link_id;
	f->rtd.card = &f->ma.card;
	f->rtd.dai_link = &f->dai_link;
	INIT_LIST_HEAD(&f->rtd.list);
	for_each_pcm_streams(stream) {
		INIT_LIST_HEAD(&f->rtd.dpcm[stream].be_clients);
		INIT_LIST_HEAD(&f->rtd.dpcm[stream].fe_clients);
	}

	f->pcm.card = &f->snd_card;
	f->substream.pcm = &f->pcm;
	f->substream.private_data = &f->rtd;
	f->substream.runtime = &f->runtime;

	constrs = &f->runtime.hw_constraints;
	for (k = SNDRV_PCM_HW_PARAM_FIRST_MASK;
	     k <= SNDRV_PCM_HW_PARAM_LAST_MASK; k++)
		snd_mask_any(constrs_mask(constrs, k));
	for (k = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL;
	     k <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; k++)
		snd_interval_any(constrs_interval(constrs, k));

	return f;
}

static int macaudio_sense_refine_period(struct snd_pcm_substream *substream,
					unsigned int min_frames,
					unsigned int max_frames,
					struct snd_pcm_hw_params *out)
{
	struct snd_interval *period;

	_snd_pcm_hw_params_any(out);
	period = hw_param_interval(out, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
	period->min = min_frames;
	period->max = max_frames;
	period->integer = 1;

	return snd_pcm_hw_refine(substream, out);
}

static void macaudio_sense_startup_constrains_period_size(struct kunit *test)
{
	struct macaudio_sense_period_fixture *f;
	struct snd_pcm_hw_params *params;
	const struct snd_interval *period, *channels, *rate;

	f = macaudio_sense_period_fixture_alloc(test, 2);
	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);

	/* Must return 0, not 1 from snd_pcm_hw_constraint_minmax() */
	KUNIT_ASSERT_EQ(test, macaudio_fe_startup(&f->substream), 0);
	KUNIT_EXPECT_EQ(test, f->substream.wait_time, MAX_SCHEDULE_TIMEOUT);

	period = constrs_interval(&f->runtime.hw_constraints,
				  SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
	KUNIT_EXPECT_EQ(test, period->min, MACAUDIO_SENSE_MIN_PERIOD_FRAMES);
	KUNIT_EXPECT_EQ(test, period->max, UINT_MAX);

	channels = constrs_interval(&f->runtime.hw_constraints,
				    SNDRV_PCM_HW_PARAM_CHANNELS);
	KUNIT_EXPECT_EQ(test, channels->min, 0U);
	KUNIT_EXPECT_EQ(test, channels->max, UINT_MAX);

	rate = constrs_interval(&f->runtime.hw_constraints,
				SNDRV_PCM_HW_PARAM_RATE);
	KUNIT_EXPECT_EQ(test, rate->min, 0U);
	KUNIT_EXPECT_EQ(test, rate->max, UINT_MAX);

	/* Sub-floor periods are rejected */
	KUNIT_EXPECT_EQ(test,
			macaudio_sense_refine_period(&f->substream, 48, 48, params),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			macaudio_sense_refine_period(&f->substream,
						     MACAUDIO_SENSE_MIN_PERIOD_FRAMES - 1,
						     MACAUDIO_SENSE_MIN_PERIOD_FRAMES - 1,
						     params),
			-EINVAL);

	/* 512 (v2 protection quantum), 2730, and 4096 (speakersafetyd) pass */
	KUNIT_EXPECT_EQ(test,
			macaudio_sense_refine_period(&f->substream,
						     MACAUDIO_SENSE_MIN_PERIOD_FRAMES,
						     MACAUDIO_SENSE_MIN_PERIOD_FRAMES,
						     params),
			0);
	KUNIT_EXPECT_EQ(test, params_period_size(params),
			MACAUDIO_SENSE_MIN_PERIOD_FRAMES);

	KUNIT_EXPECT_EQ(test,
			macaudio_sense_refine_period(&f->substream, 2730, 2730, params),
			0);
	KUNIT_EXPECT_EQ(test, params_period_size(params), 2730U);

	KUNIT_EXPECT_EQ(test,
			macaudio_sense_refine_period(&f->substream, 4096, 4096, params),
			0);
	KUNIT_EXPECT_EQ(test, params_period_size(params), 4096U);

	/* Unconstrained negotiation lands on at least 512 frames */
	KUNIT_EXPECT_EQ(test,
			macaudio_sense_refine_period(&f->substream, 0, UINT_MAX, params),
			0);
	KUNIT_EXPECT_EQ(test,
			hw_param_interval_c(params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min,
			MACAUDIO_SENSE_MIN_PERIOD_FRAMES);
}

static void macaudio_sense_startup_propagates_constraint_error(struct kunit *test)
{
	struct macaudio_sense_period_fixture *f;

	f = macaudio_sense_period_fixture_alloc(test, 2);
	KUNIT_ASSERT_GE(test,
			snd_pcm_hw_constraint_minmax(&f->runtime,
						     SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
						     1, 256),
			0);

	KUNIT_EXPECT_EQ(test, macaudio_fe_startup(&f->substream), -EINVAL);
}

static void macaudio_sense_period_fits_transport_bounds(struct kunit *test)
{
	static const struct {
		unsigned int channels;
		unsigned int sample_bytes;
		unsigned int buffer_bytes_max;
		bool check_mca_divisible;
	} cases[] = {
		{ 2, 2, 512 * 1024 * 6, true },
		{ 4, 2, 512 * 1024 * 6, true },
		{ 8, 2, 512 * 1024 * 6, true },
		{ 12, 2, 512 * 1024 * 6, true },
		{ 16, 2, 512 * 1024 * 6, true },
		{ 16, 4, 512 * 1024 * 6, true },
		{ 12, 2, SZ_1M, false },
		{ 2, 4, SZ_1M, false },
	};
	struct snd_pcm_hw_params *params;
	unsigned int i;

	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);

	/* speakersafetyd reads 4096-frame blocks across all Apple configs */
	KUNIT_EXPECT_EQ(test, 4096U % MACAUDIO_SENSE_MIN_PERIOD_FRAMES, 0U);

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		unsigned int frame_bytes = cases[i].channels * cases[i].sample_bytes;
		unsigned int period_bytes = MACAUDIO_SENSE_MIN_PERIOD_FRAMES * frame_bytes;
		unsigned int max_period_frames = SZ_64K / frame_bytes;
		unsigned int max_buf_frames = cases[i].buffer_bytes_max / frame_bytes;
		struct macaudio_sense_period_fixture *f;

		KUNIT_EXPECT_GE(test, period_bytes, 256U);
		KUNIT_EXPECT_LE(test, period_bytes, (unsigned int)SZ_64K);
		KUNIT_EXPECT_LE(test, 2U * period_bytes, cases[i].buffer_bytes_max);
		if (cases[i].check_mca_divisible)
			KUNIT_EXPECT_EQ(test,
					max_buf_frames % MACAUDIO_SENSE_MIN_PERIOD_FRAMES,
					0U);

		f = macaudio_sense_period_fixture_alloc(test, 2);
		KUNIT_ASSERT_GE(test,
				snd_pcm_hw_constraint_minmax(&f->runtime,
							     SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
							     256U / frame_bytes,
							     max_period_frames),
				0);
		KUNIT_ASSERT_EQ(test, macaudio_fe_startup(&f->substream), 0);
		KUNIT_EXPECT_EQ(test,
				macaudio_sense_refine_period(&f->substream,
							     MACAUDIO_SENSE_MIN_PERIOD_FRAMES,
							     MACAUDIO_SENSE_MIN_PERIOD_FRAMES,
							     params),
				0);
		KUNIT_EXPECT_EQ(test, params_period_size(params),
				MACAUDIO_SENSE_MIN_PERIOD_FRAMES);
	}
}

static void macaudio_non_sense_fe_keeps_unconstrained_period(struct kunit *test)
{
	struct snd_pcm_hw_params *params;
	unsigned int link_id;

	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);

	for (link_id = 0; link_id < 2; link_id++) {
		struct macaudio_sense_period_fixture *f;
		const struct snd_interval *period, *channels, *rate;
		unsigned int expected_max_rate;

		f = macaudio_sense_period_fixture_alloc(test, link_id);
		KUNIT_ASSERT_EQ(test, macaudio_fe_startup(&f->substream), 0);

		period = constrs_interval(&f->runtime.hw_constraints,
					  SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
		KUNIT_EXPECT_EQ(test, period->min, 0U);
		KUNIT_EXPECT_EQ(test, period->max, UINT_MAX);

		channels = constrs_interval(&f->runtime.hw_constraints,
					    SNDRV_PCM_HW_PARAM_CHANNELS);
		KUNIT_EXPECT_EQ(test, channels->max, f->ma.max_channels);

		expected_max_rate = MACAUDIO_MAX_BCLK_FREQ /
				    f->link_props[link_id].bclk_ratio;
		rate = constrs_interval(&f->runtime.hw_constraints,
					SNDRV_PCM_HW_PARAM_RATE);
		KUNIT_EXPECT_EQ(test, rate->max, expected_max_rate);

		/* Low-latency periods remain permitted on Primary/Secondary */
		KUNIT_EXPECT_EQ(test,
				macaudio_sense_refine_period(&f->substream, 48, 48, params),
				0);
		KUNIT_EXPECT_EQ(test, params_period_size(params), 48U);
	}
}

static struct kunit_case macaudio_sense_period_cases[] = {
	KUNIT_CASE(macaudio_sense_startup_constrains_period_size),
	KUNIT_CASE(macaudio_sense_startup_propagates_constraint_error),
	KUNIT_CASE(macaudio_sense_period_fits_transport_bounds),
	KUNIT_CASE(macaudio_non_sense_fe_keeps_unconstrained_period),
	{}
};

static struct kunit_suite macaudio_sense_period_suite = {
	.name = "apple-macaudio-sense-period",
	.test_cases = macaudio_sense_period_cases,
};

kunit_test_suite(macaudio_sense_period_suite);
