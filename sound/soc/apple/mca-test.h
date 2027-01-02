/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The capture sync of the cacheable buffers: which ranges are invalidated
 * for an advance of the DMA, laps included. And how late a capture samples,
 * from the apple,rx-delay-bclks of its source ports.
 */
#include <kunit/clk.h>
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/clk-provider.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/sched/task.h>

#define MCA_TEST_RATE		48000
#define MCA_TEST_PERIOD		512
#define MCA_TEST_BUFFER		(4 * MCA_TEST_PERIOD)
/* 12 channels of S16 */
#define MCA_TEST_FRAME		24
#define MCA_TEST_BYTES		(MCA_TEST_BUFFER * MCA_TEST_FRAME)

static s64 mca_test_frames_ns(u64 frames)
{
	return div_u64(frames * NSEC_PER_SEC, MCA_TEST_RATE);
}

static bool mca_test_may_lap(s64 elapsed_ns)
{
	return mca_capture_may_lap(MCA_TEST_RATE, MCA_TEST_BUFFER, MCA_TEST_PERIOD, elapsed_ns);
}

/* A capture samples as late as the slowest of its source ports */
static void mca_rx_delay_of_ports(struct kunit *test)
{
	struct mca_data *mca = kunit_kzalloc(test, struct_size(mca, clusters, 6), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, mca);
	mca->nclusters = 6;

	/* No apple,rx-delay-bclks: no port is late */
	KUNIT_EXPECT_EQ(test, mca_ports_rx_delay(mca, 0x3), 0);

	/* J615: the two speaker ports are one BCLK late, the jack port is not */
	mca->clusters[0].rx_delay = 1;
	mca->clusters[1].rx_delay = 1;
	KUNIT_EXPECT_EQ(test, mca_ports_rx_delay(mca, BIT(0) | BIT(1)), 1);
	KUNIT_EXPECT_EQ(test, mca_ports_rx_delay(mca, BIT(1)), 1);
	KUNIT_EXPECT_EQ(test, mca_ports_rx_delay(mca, BIT(2)), 0);
	KUNIT_EXPECT_EQ(test, mca_ports_rx_delay(mca, BIT(0) | BIT(2)), 1);

	/* Bits past the clusters are ignored */
	KUNIT_EXPECT_EQ(test, mca_ports_rx_delay(mca, BIT(6) | BIT(2)), 0);
}

static void mca_capture_lap_by_time(struct kunit *test)
{
	/* The usual cadence: a period, or a little more under IRQ latency */
	KUNIT_EXPECT_FALSE(test, mca_test_may_lap(0));
	KUNIT_EXPECT_FALSE(test, mca_test_may_lap(mca_test_frames_ns(MCA_TEST_PERIOD)));
	KUNIT_EXPECT_FALSE(test, mca_test_may_lap(mca_test_frames_ns(2 * MCA_TEST_PERIOD)));
	/* From a buffer less a period on, the position may hide a lap */
	KUNIT_EXPECT_TRUE(test,
			  mca_test_may_lap(mca_test_frames_ns(MCA_TEST_BUFFER - MCA_TEST_PERIOD)));
	KUNIT_EXPECT_TRUE(test, mca_test_may_lap(mca_test_frames_ns(MCA_TEST_BUFFER)));
	KUNIT_EXPECT_TRUE(test, mca_test_may_lap(mca_test_frames_ns(3 * MCA_TEST_BUFFER)));
	/* No rate, or a clock that went back: assume the worst */
	KUNIT_EXPECT_TRUE(test, mca_capture_may_lap(0, MCA_TEST_BUFFER, MCA_TEST_PERIOD, 0));
	KUNIT_EXPECT_TRUE(test, mca_test_may_lap(-1));
}

static void mca_capture_ranges_follow_the_dma(struct kunit *test)
{
	size_t off[2], len[2];
	const size_t p = MCA_TEST_PERIOD * MCA_TEST_FRAME;

	/* No advance and no lap: nothing */
	KUNIT_EXPECT_EQ(test, mca_capture_ranges(p, p, MCA_TEST_BYTES, false, off, len), 0U);

	/* Forward */
	KUNIT_ASSERT_EQ(test, mca_capture_ranges(p, 2 * p, MCA_TEST_BYTES, false, off, len), 1U);
	KUNIT_EXPECT_EQ(test, off[0], p);
	KUNIT_EXPECT_EQ(test, len[0], p);

	/* Across the end */
	KUNIT_ASSERT_EQ(test, mca_capture_ranges(3 * p, p, MCA_TEST_BYTES, false, off, len), 2U);
	KUNIT_EXPECT_EQ(test, off[0], 3 * p);
	KUNIT_EXPECT_EQ(test, len[0], (size_t)MCA_TEST_BYTES - 3 * p);
	KUNIT_EXPECT_EQ(test, off[1], (size_t)0);
	KUNIT_EXPECT_EQ(test, len[1], p);

	/* Onto the end exactly */
	KUNIT_ASSERT_EQ(test, mca_capture_ranges(3 * p, 0, MCA_TEST_BYTES, false, off, len), 1U);
	KUNIT_EXPECT_EQ(test, off[0], 3 * p);
	KUNIT_EXPECT_EQ(test, len[0], p);
}

/* An exact lap, or more than one, brings the same or a nearby position back */
static void mca_capture_lap_syncs_everything(struct kunit *test)
{
	size_t off[2], len[2];
	const size_t p = MCA_TEST_PERIOD * MCA_TEST_FRAME;
	bool lap;

	/* Exactly one lap: the same position */
	lap = mca_test_may_lap(mca_test_frames_ns(MCA_TEST_BUFFER));
	KUNIT_ASSERT_EQ(test, mca_capture_ranges(p, p, MCA_TEST_BYTES, lap, off, len), 1U);
	KUNIT_EXPECT_EQ(test, off[0], (size_t)0);
	KUNIT_EXPECT_EQ(test, len[0], (size_t)MCA_TEST_BYTES);

	/* Two laps and a period: what the position shows is only the period */
	lap = mca_test_may_lap(mca_test_frames_ns(2 * MCA_TEST_BUFFER + MCA_TEST_PERIOD));
	KUNIT_ASSERT_EQ(test, mca_capture_ranges(p, 2 * p, MCA_TEST_BYTES, lap, off, len), 1U);
	KUNIT_EXPECT_EQ(test, off[0], (size_t)0);
	KUNIT_EXPECT_EQ(test, len[0], (size_t)MCA_TEST_BYTES);
}

#define MCA_TEST_CLUSTERS	2
#define MCA_TEST_REG_SIZE	0x800
#define MCA_TEST_SWITCH_SIZE	(MCA_TEST_CLUSTERS * SWITCH_STRIDE)

struct mca_test_env {
	struct mca_data *mca;
	struct device *dev;
	struct device *pd_dev[MCA_TEST_CLUSTERS];
	struct snd_soc_dai fe_dai[MCA_TEST_CLUSTERS];
	struct snd_soc_dai be_dai[MCA_TEST_CLUSTERS];
	struct snd_soc_dai *fe_dais[MCA_TEST_CLUSTERS];
	struct snd_soc_dai *be_dais[MCA_TEST_CLUSTERS];
	struct snd_soc_pcm_runtime *fe_rtd[MCA_TEST_CLUSTERS];
	struct snd_soc_pcm_runtime *be_rtd[MCA_TEST_CLUSTERS];
	struct snd_pcm_substream fe_sub[MCA_TEST_CLUSTERS];
	struct snd_pcm_substream be_sub[MCA_TEST_CLUSTERS];
	struct snd_soc_dpcm dpcm[MCA_TEST_CLUSTERS];
};

static void mca_test_cleanup_links(void *data)
{
	struct mca_data *mca = data;
	int i;

	for (i = 0; i < mca->nclusters; i++) {
		if (mca->clusters[i].pd_link) {
			device_link_del(mca->clusters[i].pd_link);
			mca->clusters[i].pd_link = NULL;
		}
	}
}

static struct mca_test_env *mca_test_env_alloc(struct kunit *test)
{
	struct mca_test_env *env;
	struct mca_data *mca;
	void *switch_mem;
	int i;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);

	mca = kunit_kzalloc(test, struct_size(mca, clusters, MCA_TEST_CLUSTERS),
			    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mca);
	env->mca = mca;

	env->dev = kunit_device_register(test, "apple-mca-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, env->dev);
	dev_set_drvdata(env->dev, mca);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_set_active_enabled(env->dev), 0);

	switch_mem = kunit_kzalloc(test, MCA_TEST_SWITCH_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, switch_mem);

	mca->dev = env->dev;
	mca->switch_base = (__force void __iomem *)switch_mem;
	mca->nclusters = MCA_TEST_CLUSTERS;
	mutex_init(&mca->port_mutex);

	for (i = 0; i < MCA_TEST_CLUSTERS; i++) {
		struct mca_cluster *cl = &mca->clusters[i];
		void *regs;

		regs = kunit_kzalloc(test, MCA_TEST_REG_SIZE, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, regs);
		env->pd_dev[i] = kunit_device_register(test, i ? "mca-pd1" : "mca-pd0");
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, env->pd_dev[i]);
		KUNIT_ASSERT_EQ(test,
				devm_pm_runtime_set_active_enabled(env->pd_dev[i]),
				0);

		cl->no = i;
		cl->host = mca;
		cl->base = (__force void __iomem *)regs;
		cl->pd_dev = env->pd_dev[i];
		cl->port_clk_driver = -1;
		cl->consumer_syncgen_port = -1;
		spin_lock_init(&cl->lock);

		env->fe_dai[i].id = i;
		env->fe_dai[i].dev = env->dev;
		env->be_dai[i].id = MCA_TEST_CLUSTERS + i;
		env->be_dai[i].dev = env->dev;

		env->fe_dais[i] = &env->fe_dai[i];
		env->be_dais[i] = &env->be_dai[i];

		env->fe_rtd[i] = kunit_kzalloc(test, sizeof(*env->fe_rtd[i]),
					       GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, env->fe_rtd[i]);
		env->fe_rtd[i]->dev = env->dev;
		env->fe_rtd[i]->dais = &env->fe_dais[i];
		INIT_LIST_HEAD(&env->fe_rtd[i]->dpcm[SNDRV_PCM_STREAM_PLAYBACK].be_clients);
		INIT_LIST_HEAD(&env->fe_rtd[i]->dpcm[SNDRV_PCM_STREAM_PLAYBACK].fe_clients);
		INIT_LIST_HEAD(&env->fe_rtd[i]->dpcm[SNDRV_PCM_STREAM_CAPTURE].be_clients);
		INIT_LIST_HEAD(&env->fe_rtd[i]->dpcm[SNDRV_PCM_STREAM_CAPTURE].fe_clients);

		env->be_rtd[i] = kunit_kzalloc(test, sizeof(*env->be_rtd[i]),
					       GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, env->be_rtd[i]);
		env->be_rtd[i]->dev = env->dev;
		env->be_rtd[i]->dais = &env->be_dais[i];
		INIT_LIST_HEAD(&env->be_rtd[i]->dpcm[SNDRV_PCM_STREAM_PLAYBACK].be_clients);
		INIT_LIST_HEAD(&env->be_rtd[i]->dpcm[SNDRV_PCM_STREAM_PLAYBACK].fe_clients);
		INIT_LIST_HEAD(&env->be_rtd[i]->dpcm[SNDRV_PCM_STREAM_CAPTURE].be_clients);
		INIT_LIST_HEAD(&env->be_rtd[i]->dpcm[SNDRV_PCM_STREAM_CAPTURE].fe_clients);

		env->fe_sub[i].stream = SNDRV_PCM_STREAM_PLAYBACK;
		env->fe_sub[i].private_data = env->fe_rtd[i];
		env->be_sub[i].stream = SNDRV_PCM_STREAM_PLAYBACK;
		env->be_sub[i].private_data = env->be_rtd[i];
	}

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, mca_test_cleanup_links, mca),
			0);

	return env;
}

static void mca_test_link_dpcm(struct mca_test_env *env, int slot,
			       int fe_idx, int be_idx, int stream)
{
	struct snd_soc_dpcm *dpcm = &env->dpcm[slot];

	dpcm->fe = env->fe_rtd[fe_idx];
	dpcm->be = env->be_rtd[be_idx];
	list_add_tail(&dpcm->list_be, &env->fe_rtd[fe_idx]->dpcm[stream].be_clients);
	list_add_tail(&dpcm->list_fe, &env->be_rtd[be_idx]->dpcm[stream].fe_clients);
}

static void mca_crop_mask_negative_and_msb_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, mca_crop_mask(0x3U, -1), 0U);
	KUNIT_EXPECT_EQ(test, mca_crop_mask(0x3U, 0), 0U);
	KUNIT_EXPECT_EQ(test, mca_crop_mask(0x80000001U, 1), 0x1U);
	KUNIT_EXPECT_EQ(test, mca_crop_mask(0x80000003U, 2), 0x3U);
}

static void mca_tdm_and_serdes_bounds_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];
	struct snd_soc_dai *dai = &env->fe_dai[0];

	/* Out-of-range slot counts and unsupported widths must be rejected. */
	KUNIT_EXPECT_EQ(test, mca_fe_set_tdm_slot(dai, 0x1, 0x1, -1, 16), -EINVAL);
	KUNIT_EXPECT_EQ(test, mca_fe_set_tdm_slot(dai, 0x1ffff, 0x1ffff, 17, 16), -EINVAL);
	KUNIT_EXPECT_EQ(test, mca_fe_set_tdm_slot(dai, 0x3, 0x3, 2, 12), -EINVAL);
	KUNIT_EXPECT_EQ(test, mca_fe_set_tdm_slot(dai, 0x0, 0x0, 0, 16), -EINVAL);
	KUNIT_EXPECT_EQ(test, cl->tdm_slots, 0);
	KUNIT_EXPECT_EQ(test, cl->tdm_slot_width, 0);

	/* Valid 16-slot TDM and clearing TDM back to 0/0 succeed. */
	KUNIT_EXPECT_EQ(test, mca_fe_set_tdm_slot(dai, 0xffff, 0xffff, 16, 16), 0);
	KUNIT_EXPECT_EQ(test, cl->tdm_slots, 16);
	KUNIT_EXPECT_EQ(test, mca_fe_set_tdm_slot(dai, 0, 0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, cl->tdm_slots, 0);

	/* SERDES slot field is 4 bits (1..16 slots); 0 and 17 must fail. */
	KUNIT_EXPECT_EQ(test,
			mca_configure_serdes(cl, CLUSTER_TX_OFF, 0x1ffff, 17, 2, 16, true, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			mca_configure_serdes(cl, CLUSTER_TX_OFF, 0x1, 0, 1, 16, true, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, readl(cl->base + CLUSTER_TX_OFF + REG_TX_SERDES_CONF), 0U);
}

static void mca_fe_hw_params_min_bclk_ratio_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];
	struct snd_pcm_hw_params *params;

	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min = 48000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->max = 48000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->min = 2;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->max = 2;
	snd_mask_set_format(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT),
			    SNDRV_PCM_FORMAT_S16_LE);

	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_ASSERT_EQ(test, mca_fe_set_tdm_slot(&env->fe_dai[0], 0x3, 0x3, 2, 16), 0);
	KUNIT_ASSERT_EQ(test, mca_set_bclk_ratio(&env->fe_dai[0], 1), 0);

	/* bclk_ratio < 2 would underflow (bclk_ratio / 2) - 1 to U32_MAX. */
	KUNIT_EXPECT_EQ(test, mca_fe_hw_params(&env->fe_sub[0], params, &env->fe_dai[0]),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_HI_PERIOD), 0U);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_LO_PERIOD), 0U);
}

static void mca_fe_prepare_empty_portmask_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];

	cl->clk_provider = false;
	cl->syncgen_in_use = 0;

	/* No BE linked => portmask is 0; must not program port -1 or leak pd_link. */
	KUNIT_EXPECT_EQ(test, mca_fe_prepare(&env->fe_sub[0], &env->fe_dai[0]), -EINVAL);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_MCLK_SEL), 0U);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_STATUS), 0U);
}

struct mca_race_state {
	struct mca_test_env *env;
	struct task_struct *worker;
	struct completion start_second;
	struct completion second_done;
	atomic_t enable_calls;
	atomic_t disable_calls;
	int second_ret;
};

static int mca_test_fake_enable_clocks(struct mca_cluster *cl)
{
	struct kunit *test = kunit_get_current_test();
	struct mca_race_state *st = test->priv;

	atomic_inc(&st->enable_calls);
	complete(&st->start_second);
	/* Give the concurrent caller a window to race if port_mutex is not held. */
	wait_for_completion_timeout(&st->second_done, msecs_to_jiffies(50));
	return 0;
}

static void mca_test_fake_disable_clocks(struct mca_cluster *cl)
{
	struct kunit *test = kunit_get_current_test();
	struct mca_race_state *st = test->priv;

	atomic_inc(&st->disable_calls);
}

static int mca_test_second_prepare_fn(void *data)
{
	struct mca_race_state *st = data;

	if (wait_for_completion_interruptible_timeout(&st->start_second,
						      msecs_to_jiffies(2000)) > 0)
		st->second_ret = mca_be_prepare(&st->env->be_sub[1],
						&st->env->be_dai[1]);
	complete_all(&st->second_done);

	while (!kthread_should_stop())
		schedule_timeout_interruptible(msecs_to_jiffies(10));
	return 0;
}

static void mca_test_stop_worker(void *data)
{
	struct mca_race_state *st = data;

	complete(&st->start_second);
	if (st->worker) {
		kthread_stop(st->worker);
		put_task_struct(st->worker);
		st->worker = NULL;
	}
}

static void mca_be_prepare_concurrent_enable_race_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *fe_cl = &env->mca->clusters[0];
	struct mca_race_state *st;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	st->env = env;
	init_completion(&st->start_second);
	init_completion(&st->second_done);
	st->second_ret = -EIO;
	test->priv = st;

	fe_cl->clk_provider = true;
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 0, 1, SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_ASSERT_EQ(test, mca_be_startup(&env->be_sub[0], &env->be_dai[0]), 0);
	KUNIT_ASSERT_EQ(test, mca_be_startup(&env->be_sub[1], &env->be_dai[1]), 0);

	kunit_activate_static_stub(test, mca_fe_enable_clocks,
				   mca_test_fake_enable_clocks);
	kunit_activate_static_stub(test, mca_fe_disable_clocks,
				   mca_test_fake_disable_clocks);

	st->worker = kthread_create(mca_test_second_prepare_fn, st,
				    "mca-prepare-race");
	KUNIT_ASSERT_FALSE(test, IS_ERR(st->worker));
	get_task_struct(st->worker);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, mca_test_stop_worker, st),
			0);
	wake_up_process(st->worker);

	KUNIT_EXPECT_EQ(test, mca_be_prepare(&env->be_sub[0], &env->be_dai[0]), 0);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&st->second_done,
						    msecs_to_jiffies(2000)),
			0UL);
	KUNIT_EXPECT_EQ(test, st->second_ret, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&st->enable_calls), 1);
	/*
	 * If port_mutex did not serialize mca_be_prepare(), the worker thread
	 * raced into the real mca_fe_enable_clocks(), creating a duplicate
	 * pd_link and enabling SYNCGEN while the first caller was in flight.
	 */
	KUNIT_EXPECT_NULL(test, fe_cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl(fe_cl->base + REG_SYNCGEN_STATUS), 0U);
	KUNIT_EXPECT_TRUE(test, env->mca->clusters[0].clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK]);
	KUNIT_EXPECT_TRUE(test, env->mca->clusters[1].clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK]);

	/* Shutting down the first BE keeps clocks alive; the second disables once. */
	mca_be_shutdown(&env->be_sub[0], &env->be_dai[0]);
	KUNIT_EXPECT_EQ(test, atomic_read(&st->disable_calls), 0);
	mca_be_shutdown(&env->be_sub[1], &env->be_dai[1]);
	KUNIT_EXPECT_EQ(test, atomic_read(&st->disable_calls), 1);
}

static void mca_be_prepare_no_fe_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);

	/* No FE linked to BE0: mca_be_get_fe() returns NULL. */
	KUNIT_EXPECT_EQ(test, mca_be_prepare(&env->be_sub[0], &env->be_dai[0]), -EINVAL);

	/* Multiple FEs linked to BE0: mca_be_get_fe() also returns NULL. */
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_EXPECT_EQ(test, mca_be_prepare(&env->be_sub[0], &env->be_dai[0]), -EINVAL);
}

static void mca_fe_hw_free_unprepared_no_mmio_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];

	cl->clk_provider = false;
	cl->syncgen_in_use = 0;
	cl->pd_link = NULL;

	/*
	 * Sentinel in REG_SYNCGEN_STATUS: when this stream never prepared
	 * (cluster PD is off), mca_fe_hw_free() must not write MMIO.
	 */
	writel_relaxed(SYNCGEN_STATUS_EN, cl->base + REG_SYNCGEN_STATUS);
	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(&env->fe_sub[0], &env->fe_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);
	KUNIT_EXPECT_NULL(test, cl->pd_link);

	/* Prepared stream disables SYNCGEN and drops pd_link once. */
	writel_relaxed(0, cl->base + REG_SYNCGEN_STATUS);
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(&env->fe_sub[0], &env->fe_dai[0]), 0);
	KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 1 << SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);

	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(&env->fe_sub[0], &env->fe_dai[0]), 0);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_STATUS), 0U);

	/* Duplicate hw_free after teardown must not touch MMIO again. */
	writel_relaxed(SYNCGEN_STATUS_EN, cl->base + REG_SYNCGEN_STATUS);
	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(&env->fe_sub[0], &env->fe_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);
}

static void mca_fe_set_fmt_error_preserves_clk_provider_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];
	struct snd_soc_dai *dai = &env->fe_dai[0];

	/* Unsupported format must not clobber clk_provider. */
	cl->clk_provider = true;
	KUNIT_EXPECT_EQ(test,
			mca_fe_set_fmt(dai, SND_SOC_DAIFMT_BC_FC |
					    SND_SOC_DAIFMT_RIGHT_J |
					    SND_SOC_DAIFMT_NB_IF),
			-EINVAL);
	KUNIT_EXPECT_TRUE(test, cl->clk_provider);
	KUNIT_EXPECT_FALSE(test, cl->fmt_set);

	/* Unsupported frame clock polarity must not clobber clk_provider. */
	cl->clk_provider = false;
	KUNIT_EXPECT_EQ(test,
			mca_fe_set_fmt(dai, SND_SOC_DAIFMT_BP_FP |
					    SND_SOC_DAIFMT_I2S |
					    SND_SOC_DAIFMT_NB_NF),
			-EINVAL);
	KUNIT_EXPECT_FALSE(test, cl->clk_provider);
	KUNIT_EXPECT_FALSE(test, cl->fmt_set);

	/* Valid format commits clk_provider and fmt_set together. */
	KUNIT_EXPECT_EQ(test,
			mca_fe_set_fmt(dai, SND_SOC_DAIFMT_BP_FP |
					    SND_SOC_DAIFMT_I2S |
					    SND_SOC_DAIFMT_NB_IF),
			0);
	KUNIT_EXPECT_TRUE(test, cl->clk_provider);
	KUNIT_EXPECT_TRUE(test, cl->fmt_set);
}

static void mca_be_shutdown_without_fe_cleans_port_state_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *be_cl = &env->mca->clusters[0];
	struct mca_cluster *fe0_cl = &env->mca->clusters[0];
	struct mca_cluster *fe1_cl = &env->mca->clusters[1];

	fe0_cl->clk_provider = true;
	fe1_cl->clk_provider = true;

	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_ASSERT_EQ(test, mca_be_startup(&env->be_sub[0], &env->be_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, be_cl->port_clk_driver, 0);
	KUNIT_EXPECT_TRUE(test, be_cl->port_clk_started[SNDRV_PCM_STREAM_PLAYBACK]);

	/* Unlink FE0 before BE shutdown so mca_be_get_fe() returns NULL. */
	list_del_init(&env->dpcm[0].list_fe);
	list_del_init(&env->dpcm[0].list_be);

	mca_be_shutdown(&env->be_sub[0], &env->be_dai[0]);
	KUNIT_EXPECT_EQ(test, be_cl->port_clk_driver, -1);
	KUNIT_EXPECT_FALSE(test, be_cl->port_clk_started[SNDRV_PCM_STREAM_PLAYBACK]);
	KUNIT_EXPECT_EQ(test, readl(be_cl->base + REG_PORT_ENABLES), 0U);
	KUNIT_EXPECT_EQ(test, readl(be_cl->base + REG_PORT_DATA_SEL), 0U);
	KUNIT_EXPECT_EQ(test, readl(be_cl->base + REG_PORT_CLOCK_SEL), 0U);

	/* Another FE cluster can now drive the port clocks without -EINVAL. */
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_ASSERT_EQ(test, mca_be_startup(&env->be_sub[0], &env->be_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, be_cl->port_clk_driver, 1);

	/* Flipping clk_provider before shutdown must still release port clocks. */
	fe1_cl->clk_provider = false;
	mca_be_shutdown(&env->be_sub[0], &env->be_dai[0]);
	KUNIT_EXPECT_EQ(test, be_cl->port_clk_driver, -1);
	KUNIT_EXPECT_FALSE(test, be_cl->port_clk_started[SNDRV_PCM_STREAM_PLAYBACK]);
	KUNIT_EXPECT_EQ(test, readl(be_cl->base + REG_PORT_ENABLES), 0U);
	KUNIT_EXPECT_EQ(test, readl(be_cl->base + REG_PORT_DATA_SEL), 0U);
	KUNIT_EXPECT_EQ(test, readl(be_cl->base + REG_PORT_CLOCK_SEL), 0U);
}

static void mca_capture_may_lap_overflow_test(struct kunit *test)
{
	/* elapsed_ns + slack_ns wraps u64 below lap_ns: must conservatively assume lap. */
	KUNIT_EXPECT_TRUE(test, mca_capture_may_lap(1, 18000000000UL,
						    10000000000UL, S64_MAX));
	/* buffer_size * NSEC_PER_SEC or period_size * NSEC_PER_SEC overflows u64. */
	KUNIT_EXPECT_TRUE(test, mca_capture_may_lap(48000, 18446744074UL, 512, 0));
	KUNIT_EXPECT_TRUE(test, mca_capture_may_lap(48000, 2048, 18446744074UL, 0));
}

static void mca_capture_ranges_bounds_test(struct kunit *test)
{
	size_t off[2], len[2];
	const size_t p = MCA_TEST_PERIOD * MCA_TEST_FRAME;

	/* Zero-byte buffer produces no ranges, even when lapped. */
	KUNIT_EXPECT_EQ(test, mca_capture_ranges(0, 0, 0, true, off, len), 0U);
	KUNIT_EXPECT_EQ(test, mca_capture_ranges(p, 0, 0, false, off, len), 0U);

	/* Stale from > bytes must not underflow bytes - from; sync full buffer. */
	KUNIT_ASSERT_EQ(test,
			mca_capture_ranges(MCA_TEST_BYTES + p, p,
					   MCA_TEST_BYTES, false, off, len),
			1U);
	KUNIT_EXPECT_EQ(test, off[0], (size_t)0);
	KUNIT_EXPECT_EQ(test, len[0], (size_t)MCA_TEST_BYTES);

	/* from == bytes or to >= bytes must fall back to full buffer sync. */
	KUNIT_ASSERT_EQ(test,
			mca_capture_ranges(MCA_TEST_BYTES, p,
					   MCA_TEST_BYTES, false, off, len),
			1U);
	KUNIT_EXPECT_EQ(test, off[0], (size_t)0);
	KUNIT_EXPECT_EQ(test, len[0], (size_t)MCA_TEST_BYTES);

	KUNIT_ASSERT_EQ(test,
			mca_capture_ranges(p, MCA_TEST_BYTES + p,
					   MCA_TEST_BYTES, false, off, len),
			1U);
	KUNIT_EXPECT_EQ(test, off[0], (size_t)0);
	KUNIT_EXPECT_EQ(test, len[0], (size_t)MCA_TEST_BYTES);
}

static snd_pcm_uframes_t mca_test_pointer_ret;
static unsigned int mca_test_capture_sync_calls;
static size_t mca_test_capture_sync_last_to;

static snd_pcm_uframes_t mca_test_dmaengine_pointer(struct snd_pcm_substream *substream)
{
	return mca_test_pointer_ret;
}

static void mca_test_capture_sync_stub(struct mca_cluster *cl,
				       struct snd_pcm_substream *substream,
				       size_t to)
{
	mca_test_capture_sync_calls++;
	mca_test_capture_sync_last_to = to;
}

static void mca_pointer_xrun_skips_capture_sync_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct snd_soc_dai_link dai_link = { .no_pcm = 0 };
	struct snd_dma_buffer dma_buf = {
		.dev.type = SNDRV_DMA_TYPE_NONCOHERENT,
	};
	struct snd_pcm_runtime runtime = {
		.dma_buffer_p = &dma_buf,
		.frame_bits = MCA_TEST_FRAME * 8,
	};
	struct snd_pcm_substream *sub = &env->fe_sub[0];

	env->fe_rtd[0]->dai_link = &dai_link;
	sub->stream = SNDRV_PCM_STREAM_CAPTURE;
	sub->runtime = &runtime;

	mca_test_capture_sync_calls = 0;
	mca_test_capture_sync_last_to = 0;
	kunit_activate_static_stub(test, mca_dmaengine_pcm_pointer,
				   mca_test_dmaengine_pointer);
	kunit_activate_static_stub(test, mca_capture_sync,
				   mca_test_capture_sync_stub);

	/* SNDRV_PCM_POS_XRUN must not be converted or passed to mca_capture_sync(). */
	mca_test_pointer_ret = SNDRV_PCM_POS_XRUN;
	KUNIT_EXPECT_EQ(test, mca_pointer(NULL, sub), SNDRV_PCM_POS_XRUN);
	KUNIT_EXPECT_EQ(test, mca_test_capture_sync_calls, 0U);

	/* Normal position still syncs up to the reported byte offset. */
	mca_test_pointer_ret = 64;
	KUNIT_EXPECT_EQ(test, mca_pointer(NULL, sub), (snd_pcm_uframes_t)64);
	KUNIT_EXPECT_EQ(test, mca_test_capture_sync_calls, 1U);
	KUNIT_EXPECT_EQ(test, mca_test_capture_sync_last_to,
			(size_t)(64 * MCA_TEST_FRAME));
}

static void mca_fe_hw_free_after_clk_provider_flip_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];

	cl->clk_provider = false;
	cl->syncgen_in_use = 0;
	cl->pd_link = NULL;

	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(&env->fe_sub[0], &env->fe_dai[0]), 0);
	KUNIT_ASSERT_NOT_NULL(test, cl->pd_link);
	KUNIT_ASSERT_EQ(test, cl->syncgen_in_use, 1 << SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_ASSERT_EQ(test, readl(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);

	/*
	 * If clk_provider flips to true before hw_free, hw_free must still
	 * disable SYNCGEN and release pd_link instead of leaking both.
	 */
	cl->clk_provider = true;
	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(&env->fe_sub[0], &env->fe_dai[0]), 0);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_EQ(test, readl(cl->base + REG_SYNCGEN_STATUS), 0U);
}

static void mca_cluster_saved_kind_consumer_playback_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *be_cl = &env->mca->clusters[0];
	struct mca_cluster *fe_cl = &env->mca->clusters[1];

	fe_cl->clk_provider = false;
	mca_test_link_dpcm(env, 0, 1, 0, SNDRV_PCM_STREAM_PLAYBACK);

	KUNIT_ASSERT_EQ(test, mca_be_startup(&env->be_sub[0], &env->be_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, readl(be_cl->base + REG_PORT_DATA_SEL),
			(u32)PORT_DATA_SEL_TXA(1));
	KUNIT_EXPECT_EQ(test, readl(be_cl->base + REG_PORT_ENABLES),
			(u32)PORT_ENABLES_TX_DATA);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(be_cl), (u8)1);

	mca_be_shutdown(&env->be_sub[0], &env->be_dai[0]);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(be_cl), (u8)0);
}

struct mca_probe_stub_state {
	struct device *pd_attach_ret;
	struct device *last_detached;
	int reset_ret;
	unsigned int detach_calls;
	unsigned int rearm_calls;
};

static struct device *mca_test_pd_attach_stub(struct device *dev, unsigned int id)
{
	struct kunit *test = kunit_get_current_test();
	struct mca_probe_stub_state *st = test->priv;

	return st->pd_attach_ret;
}

static void mca_test_pd_detach_stub(struct device *dev, bool power_off)
{
	struct kunit *test = kunit_get_current_test();
	struct mca_probe_stub_state *st = test->priv;

	st->detach_calls++;
	st->last_detached = dev;
}

static int mca_test_reset_stub(struct reset_control *rstc)
{
	struct kunit *test = kunit_get_current_test();
	struct mca_probe_stub_state *st = test->priv;

	return st->reset_ret;
}

static int mca_test_rearm_stub(struct reset_control *rstc)
{
	struct kunit *test = kunit_get_current_test();
	struct mca_probe_stub_state *st = test->priv;

	if (rstc)
		st->rearm_calls++;
	return 0;
}

static void mca_probe_pd_attach_preserves_defer_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_probe_stub_state st = {
		.pd_attach_ret = ERR_PTR(-EPROBE_DEFER),
	};
	int i, ret;

	for (i = 0; i < mca->nclusters; i++)
		mca->clusters[i].pd_dev = NULL;
	mca->rstc = (struct reset_control *)0x1;
	test->priv = &st;

	kunit_activate_static_stub(test, mca_pd_attach_by_id, mca_test_pd_attach_stub);
	kunit_activate_static_stub(test, mca_pd_detach, mca_test_pd_detach_stub);
	kunit_activate_static_stub(test, mca_reset_control_rearm, mca_test_rearm_stub);

	ret = apple_mca_attach_base_pd_and_reset(mca);
	KUNIT_EXPECT_EQ(test, ret, -EPROBE_DEFER);
	KUNIT_EXPECT_NULL(test, mca->pd_link);
	KUNIT_EXPECT_NULL(test, mca->rstc);

	apple_mca_release(mca);
	KUNIT_EXPECT_EQ(test, st.detach_calls, 0U);
	KUNIT_EXPECT_EQ(test, st.rearm_calls, 0U);
}

static void mca_probe_reset_failure_skips_rearm_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_probe_stub_state st = {
		.pd_attach_ret = env->pd_dev[0],
		.reset_ret = -ETIMEDOUT,
	};
	int i, ret;

	for (i = 0; i < mca->nclusters; i++)
		mca->clusters[i].pd_dev = NULL;
	mca->rstc = (struct reset_control *)0x1;
	test->priv = &st;

	kunit_activate_static_stub(test, mca_pd_attach_by_id, mca_test_pd_attach_stub);
	kunit_activate_static_stub(test, mca_pd_detach, mca_test_pd_detach_stub);
	kunit_activate_static_stub(test, mca_reset_control_reset, mca_test_reset_stub);
	kunit_activate_static_stub(test, mca_reset_control_rearm, mca_test_rearm_stub);

	ret = apple_mca_attach_base_pd_and_reset(mca);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, mca->rstc);

	apple_mca_release(mca);
	KUNIT_EXPECT_NULL(test, mca->pd_link);
	KUNIT_EXPECT_NULL(test, mca->pd_dev);
	KUNIT_EXPECT_EQ(test, st.detach_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, st.last_detached, env->pd_dev[0]);
	KUNIT_EXPECT_EQ(test, st.rearm_calls, 0U);
}

static void mca_test_seed_cluster_regs(struct mca_data *mca,
				       struct mca_cluster *fe,
				       struct mca_cluster *be)
{
	size_t j;

	for (j = 0; j < ARRAY_SIZE(mca_saved_regs); j++)
		writel_relaxed(0x1000U + j, fe->base + mca_saved_regs[j]);
	for (j = 0; j < ARRAY_SIZE(mca_saved_status); j++) {
		u32 val = 0x200U + j;

		if (j >= 2 && (j % 2) == 0)
			val |= SERDES_STATUS_EN;
		writel_relaxed(val, fe->base + mca_saved_status[j]);
	}
	writel_relaxed(0xaa550001U, mca->switch_base + REG_DMA_ADAPTER_A(fe->no));
	writel_relaxed(0xaa550002U, mca->switch_base + REG_DMA_ADAPTER_B(fe->no));

	for (j = 0; j < ARRAY_SIZE(mca_saved_port); j++)
		writel_relaxed(0x3000U + j, be->base + mca_saved_port[j]);
}

static void mca_test_wipe_mmio(struct mca_data *mca)
{
	int i;

	memset((__force void *)mca->switch_base, 0, MCA_TEST_SWITCH_SIZE);
	for (i = 0; i < mca->nclusters; i++)
		memset((__force void *)mca->clusters[i].base, 0, MCA_TEST_REG_SIZE);
}

static void mca_test_expect_cluster_regs(struct kunit *test,
					 struct mca_data *mca,
					 struct mca_cluster *fe,
					 struct mca_cluster *be)
{
	size_t j;

	for (j = 0; j < ARRAY_SIZE(mca_saved_regs); j++)
		KUNIT_EXPECT_EQ(test, readl_relaxed(fe->base + mca_saved_regs[j]),
				(u32)(0x1000U + j));
	for (j = 0; j < ARRAY_SIZE(mca_saved_status); j++) {
		u32 expected = 0x200U + j;

		if (j >= 2 && (j % 2) == 0)
			expected |= SERDES_STATUS_EN;
		KUNIT_EXPECT_EQ(test, readl_relaxed(fe->base + mca_saved_status[j]),
				expected);
	}
	KUNIT_EXPECT_EQ(test,
			readl_relaxed(mca->switch_base + REG_DMA_ADAPTER_A(fe->no)),
			0xaa550001U);
	KUNIT_EXPECT_EQ(test,
			readl_relaxed(mca->switch_base + REG_DMA_ADAPTER_B(fe->no)),
			0xaa550002U);
	for (j = 0; j < ARRAY_SIZE(mca_saved_port); j++)
		KUNIT_EXPECT_EQ(test, readl_relaxed(be->base + mca_saved_port[j]),
				(u32)(0x3000U + j));
}

/*
 * Genpd powers switchable audio domains off across s2idle, freeze/thaw, and
 * poweroff/restore, wiping MCA MMIO. All three late/early PM pairs must save
 * and restore both FE (saved_kind == 2) and BE (saved_kind == 1) registers
 * unconditionally without gating on pm_suspend_via_firmware().
 */
static void mca_pm_ops_save_restore_all_sleep_phases_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	/* Put BE on cluster 0 and FE on cluster 1 to also verify ordering. */
	struct mca_cluster *be = &mca->clusters[0];
	struct mca_cluster *fe = &mca->clusters[1];
	struct {
		int (*save)(struct device *dev);
		int (*restore)(struct device *dev);
	} phases[3];
	size_t p;

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "needs CONFIG_PM_SLEEP");

	phases[0].save = apple_mca_pm_ops.suspend_late;
	phases[0].restore = apple_mca_pm_ops.resume_early;
	phases[1].save = apple_mca_pm_ops.freeze_late;
	phases[1].restore = apple_mca_pm_ops.thaw_early;
	phases[2].save = apple_mca_pm_ops.poweroff_late;
	phases[2].restore = apple_mca_pm_ops.restore_early;

	be->port_data_started = true;
	fe->syncgen_in_use = 1;

	for (p = 0; p < ARRAY_SIZE(phases); p++) {
		KUNIT_ASSERT_NOT_NULL(test, phases[p].save);
		KUNIT_ASSERT_NOT_NULL(test, phases[p].restore);

		mca_test_seed_cluster_regs(mca, fe, be);
		KUNIT_ASSERT_EQ(test, phases[p].save(env->dev), 0);
		KUNIT_EXPECT_EQ(test, be->saved_kind, (u8)1);
		KUNIT_EXPECT_EQ(test, fe->saved_kind, (u8)2);

		mca_test_wipe_mmio(mca);
		KUNIT_ASSERT_EQ(test, phases[p].restore(env->dev), 0);
		mca_test_expect_cluster_regs(test, mca, fe, be);
		KUNIT_EXPECT_EQ(test, be->saved_kind, (u8)0);
		KUNIT_EXPECT_EQ(test, fe->saved_kind, (u8)0);
	}

	/* Idempotent when power stayed on (registers not wiped). */
	KUNIT_ASSERT_EQ(test, apple_mca_pm_ops.suspend_late(env->dev), 0);
	KUNIT_ASSERT_EQ(test, apple_mca_pm_ops.resume_early(env->dev), 0);
	mca_test_expect_cluster_regs(test, mca, fe, be);
	KUNIT_EXPECT_EQ(test, be->saved_kind, (u8)0);
	KUNIT_EXPECT_EQ(test, fe->saved_kind, (u8)0);
}

struct mca_test_restore_guard {
	struct kunit *test;
	void __iomem *fe_base;
	unsigned int config_writes_while_disabled;
	unsigned int violations;
};

static struct mca_test_restore_guard *mca_test_active_restore_guard;

static void mca_test_restore_writel_stub(u32 val, void __iomem *addr)
{
	struct mca_test_restore_guard *guard = mca_test_active_restore_guard;

	if (guard && addr >= guard->fe_base &&
	    addr < guard->fe_base + MCA_TEST_REG_SIZE) {
		ptrdiff_t off = (const u8 __force *)addr -
				(const u8 __force *)guard->fe_base;
		size_t j;

		for (j = 0; j < ARRAY_SIZE(mca_saved_regs); j++) {
			if (off != mca_saved_regs[j])
				continue;
			if ((readl_relaxed(guard->fe_base + REG_SYNCGEN_STATUS) &
			     SYNCGEN_STATUS_EN) ||
			    (readl_relaxed(guard->fe_base + REG_STATUS) &
			     STATUS_MCLK_EN) ||
			    (readl_relaxed(guard->fe_base + CLUSTER_RXA_OFF) &
			     SERDES_STATUS_EN) ||
			    (readl_relaxed(guard->fe_base + CLUSTER_TXA_OFF) &
			     SERDES_STATUS_EN) ||
			    (readl_relaxed(guard->fe_base + CLUSTER_RXB_OFF) &
			     SERDES_STATUS_EN) ||
			    (readl_relaxed(guard->fe_base + CLUSTER_TXB_OFF) &
			     SERDES_STATUS_EN))
				guard->violations++;
			else
				guard->config_writes_while_disabled++;
			break;
		}
	}
	writel_relaxed(val, addr);
}

/*
 * When power stays on across sleep (e.g. s2idle, aborted S2R, or thaw),
 * REG_SYNCGEN_STATUS (SYNCGEN_STATUS_EN) and REG_STATUS (STATUS_MCLK_EN)
 * remain set on entry to apple_mca_restore(). Writing REG_SYNCGEN_HI_PERIOD
 * with SYNCGEN_STATUS_EN still set stalls the MCA bus on T8103. Verify every
 * mca_saved_regs[] write happens only while serdes, syncgen, and MCLK enables
 * are cleared, and that all enables are re-applied afterward.
 */
static void mca_pm_ops_restore_disables_before_config_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *be = &mca->clusters[0];
	struct mca_cluster *fe = &mca->clusters[1];
	struct mca_test_restore_guard guard = {
		.test = test,
		.fe_base = fe->base,
	};

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "needs CONFIG_PM_SLEEP");

	be->port_data_started = true;
	fe->syncgen_in_use = 1;
	mca_test_seed_cluster_regs(mca, fe, be);
	/* Ensure STATUS_MCLK_EN and SYNCGEN_STATUS_EN are both live on save. */
	writel_relaxed(0x200U | STATUS_MCLK_EN, fe->base + REG_STATUS);
	writel_relaxed(0x200U | SYNCGEN_STATUS_EN, fe->base + REG_SYNCGEN_STATUS);

	KUNIT_ASSERT_EQ(test, apple_mca_pm_ops.suspend_late(env->dev), 0);

	/* Keep MMIO unwiped (warm sleep: SYNCGEN_STATUS_EN & STATUS_MCLK_EN live). */
	mca_test_active_restore_guard = &guard;
	kunit_activate_static_stub(test, mca_restore_writel,
				   mca_test_restore_writel_stub);

	KUNIT_ASSERT_EQ(test, apple_mca_pm_ops.resume_early(env->dev), 0);
	mca_test_active_restore_guard = NULL;

	KUNIT_EXPECT_EQ(test, guard.violations, 0U);
	KUNIT_EXPECT_EQ(test, guard.config_writes_while_disabled,
			(unsigned int)ARRAY_SIZE(mca_saved_regs));
	KUNIT_EXPECT_EQ(test, readl_relaxed(fe->base + REG_STATUS),
			0x200U | STATUS_MCLK_EN);
	KUNIT_EXPECT_EQ(test, readl_relaxed(fe->base + REG_SYNCGEN_STATUS),
			0x200U | SYNCGEN_STATUS_EN);
	KUNIT_EXPECT_EQ(test, fe->saved_kind, (u8)0);
	KUNIT_EXPECT_EQ(test, be->saved_kind, (u8)0);
}

/*
 * A runtime-suspended MCA device has its power domain off already; late/early
 * sleep callbacks must return immediately without touching MMIO.
 */
static void mca_pm_ops_skips_runtime_suspended_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *fe = &mca->clusters[0];

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "needs CONFIG_PM_SLEEP");

	fe->syncgen_in_use = 1;
	writel_relaxed(0xdeadbeefU, fe->base + REG_MCLK_CONF);

	pm_runtime_disable(env->dev);
	KUNIT_ASSERT_EQ(test, pm_runtime_set_suspended(env->dev), 0);
	KUNIT_ASSERT_TRUE(test, pm_runtime_status_suspended(env->dev));

	KUNIT_EXPECT_EQ(test, apple_mca_pm_ops.suspend_late(env->dev), 0);
	KUNIT_EXPECT_EQ(test, fe->saved_kind, (u8)0);

	/* Even with a non-zero saved_kind, restore must not write MMIO. */
	fe->saved_kind = 2;
	fe->saved[0] = 0x12345678U;
	writel_relaxed(0U, fe->base + REG_MCLK_CONF);
	KUNIT_EXPECT_EQ(test, apple_mca_pm_ops.resume_early(env->dev), 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(fe->base + REG_MCLK_CONF), 0U);
	KUNIT_EXPECT_EQ(test, fe->saved_kind, (u8)2);
}

#ifdef CONFIG_COMMON_CLK
struct mca_test_clk {
	struct clk_hw hw;
	unsigned long rate;
	unsigned int enable_calls;
	unsigned int disable_calls;
	void __iomem *syncgen_status_reg;
	u32 syncgen_status_at_set_rate;
};

static int mca_test_clk_enable(struct clk_hw *hw)
{
	container_of(hw, struct mca_test_clk, hw)->enable_calls++;
	return 0;
}

static void mca_test_clk_disable(struct clk_hw *hw)
{
	container_of(hw, struct mca_test_clk, hw)->disable_calls++;
}

static unsigned long mca_test_clk_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	return container_of(hw, struct mca_test_clk, hw)->rate;
}

static int mca_test_clk_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	return 0;
}

static int mca_test_clk_set_rate(struct clk_hw *hw, unsigned long rate,
				 unsigned long parent_rate)
{
	struct mca_test_clk *clk = container_of(hw, struct mca_test_clk, hw);

	if (clk->syncgen_status_reg)
		clk->syncgen_status_at_set_rate = readl_relaxed(clk->syncgen_status_reg);
	clk->rate = rate;
	return 0;
}

static const struct clk_ops mca_test_clk_ops = {
	.enable = mca_test_clk_enable,
	.disable = mca_test_clk_disable,
	.recalc_rate = mca_test_clk_recalc_rate,
	.determine_rate = mca_test_clk_determine_rate,
	.set_rate = mca_test_clk_set_rate,
};

static int mca_test_fe_hw_params(struct kunit *test, struct mca_test_env *env,
				 unsigned int rate, snd_pcm_format_t format)
{
	struct snd_pcm_hw_params *params;

	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min = rate;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->max = rate;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->min = 2;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->max = 2;
	snd_mask_set_format(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT), format);

	return mca_fe_hw_params(&env->fe_sub[0], params, &env->fe_dai[0]);
}

/* FE 0 plays to both ports at 48 kHz, prepared, then its hw_params are freed */
static struct mca_test_clk *mca_test_play_and_free(struct kunit *test,
						   struct mca_test_env *env)
{
	const int stream = SNDRV_PCM_STREAM_PLAYBACK;
	struct mca_cluster *cl = &env->mca->clusters[0];
	struct clk_init_data init = {
		.name = "mca-test-clk",
		.ops = &mca_test_clk_ops,
	};
	struct mca_test_clk *clk;
	int i;

	clk = kunit_kzalloc(test, sizeof(*clk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clk);
	clk->hw.init = &init;
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &clk->hw), 0);
	cl->clk_parent = clk_hw_get_clk_kunit(test, &clk->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cl->clk_parent);
	cl->clk_provider = true;

	for (i = 0; i < MCA_TEST_CLUSTERS; i++) {
		mca_test_link_dpcm(env, i, 0, i, stream);
		KUNIT_ASSERT_EQ(test, mca_be_startup(&env->be_sub[i], &env->be_dai[i]), 0);
		env->be_rtd[i]->dpcm[stream].state = SND_SOC_DPCM_STATE_HW_PARAMS;
	}
	KUNIT_ASSERT_EQ(test, mca_test_fe_hw_params(test, env, 48000, SNDRV_PCM_FORMAT_S16_LE), 0);
	KUNIT_ASSERT_EQ(test, clk->rate, 48000UL * 32);
	for (i = 0; i < MCA_TEST_CLUSTERS; i++) {
		KUNIT_ASSERT_EQ(test, mca_be_prepare(&env->be_sub[i], &env->be_dai[i]), 0);
		env->be_rtd[i]->dpcm[stream].state = SND_SOC_DPCM_STATE_HW_FREE;
	}
	KUNIT_ASSERT_EQ(test, clk->enable_calls, 1U);
	KUNIT_ASSERT_EQ(test, mca_fe_hw_free(&env->fe_sub[0], &env->fe_dai[0]), 0);

	return clk;
}

/* A PCM kept open gets the clock and frame period of its new hw_params */
static void mca_fe_hw_params_new_rate_test(struct kunit *test)
{
	const int stream = SNDRV_PCM_STREAM_PLAYBACK;
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_test_clk *clk = mca_test_play_and_free(test, env);
	struct mca_cluster *cl = &env->mca->clusters[0];
	int i;

	for (i = 0; i < MCA_TEST_CLUSTERS; i++)
		env->be_rtd[i]->dpcm[stream].state = SND_SOC_DPCM_STATE_HW_PARAMS;
	KUNIT_EXPECT_EQ(test, mca_test_fe_hw_params(test, env, 44100, SNDRV_PCM_FORMAT_S32_LE), 0);
	if (IS_ENABLED(CONFIG_PM))
		KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(cl->pd_dev));
	KUNIT_EXPECT_EQ(test, clk->rate, 44100UL * 64);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_HI_PERIOD), 31U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_LO_PERIOD), 31U);
	KUNIT_EXPECT_EQ(test, clk->disable_calls, 1U);
	KUNIT_EXPECT_NULL(test, cl->pd_link);

	for (i = 0; i < MCA_TEST_CLUSTERS; i++)
		KUNIT_EXPECT_EQ(test, mca_be_prepare(&env->be_sub[i], &env->be_dai[i]), 0);
	KUNIT_EXPECT_EQ(test, clk->enable_calls, 2U);
	KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);

	for (i = 0; i < MCA_TEST_CLUSTERS; i++)
		mca_be_shutdown(&env->be_sub[i], &env->be_dai[i]);
	KUNIT_EXPECT_EQ(test, clk->disable_calls, 2U);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
}

/* A direction that is open, but freed, does not keep its old rate for the other */
static void mca_fe_hw_params_other_freed_test(struct kunit *test)
{
	const int stream = SNDRV_PCM_STREAM_CAPTURE;
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_test_clk *clk = mca_test_play_and_free(test, env);
	struct mca_cluster *cl = &env->mca->clusters[0];
	struct snd_pcm_substream cap_be = env->be_sub[0];
	struct snd_soc_dpcm *cap;
	int i;

	cap = kunit_kzalloc(test, sizeof(*cap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cap);
	cap->fe = env->fe_rtd[0];
	cap->be = env->be_rtd[0];
	env->fe_rtd[0]->dpcm[SNDRV_PCM_STREAM_PLAYBACK].state = SND_SOC_DPCM_STATE_HW_FREE;
	list_add_tail(&cap->list_be, &env->fe_rtd[0]->dpcm[stream].be_clients);
	list_add_tail(&cap->list_fe, &env->be_rtd[0]->dpcm[stream].fe_clients);
	cap_be.stream = stream;
	KUNIT_EXPECT_EQ(test, mca_be_startup(&cap_be, &env->be_dai[0]), 0);
	env->be_rtd[0]->dpcm[stream].state = SND_SOC_DPCM_STATE_HW_PARAMS;

	env->fe_sub[0].stream = stream;
	KUNIT_EXPECT_EQ(test, mca_test_fe_hw_params(test, env, 44100, SNDRV_PCM_FORMAT_S16_LE), 0);
	KUNIT_EXPECT_EQ(test, clk->rate, 44100UL * 32);
	KUNIT_EXPECT_EQ(test, clk->disable_calls, 1U);

	KUNIT_EXPECT_EQ(test, mca_be_prepare(&cap_be, &env->be_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, clk->enable_calls, 2U);

	/* Closing the playback leaves the clocks to the capture */
	for (i = 0; i < MCA_TEST_CLUSTERS; i++)
		mca_be_shutdown(&env->be_sub[i], &env->be_dai[i]);
	KUNIT_EXPECT_EQ(test, clk->disable_calls, 1U);
	KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);
	mca_be_shutdown(&cap_be, &env->be_dai[0]);
	KUNIT_EXPECT_EQ(test, clk->disable_calls, 2U);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
}

/* The clocks stay on for the other direction, or a BE without the new hw_params */
static void mca_fe_hw_params_keeps_used_clocks_test(struct kunit *test)
{
	static const enum snd_soc_dpcm_state configured[] = {
		SND_SOC_DPCM_STATE_HW_PARAMS, SND_SOC_DPCM_STATE_START,
	};
	const int stream = SNDRV_PCM_STREAM_PLAYBACK;
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_test_clk *clk = mca_test_play_and_free(test, env);
	struct mca_cluster *cl = &env->mca->clusters[0];
	int i;

	env->be_rtd[0]->dpcm[stream].state = SND_SOC_DPCM_STATE_HW_PARAMS;
	env->be_rtd[1]->dpcm[stream].state = SND_SOC_DPCM_STATE_PREPARE;
	KUNIT_EXPECT_EQ(test, mca_test_fe_hw_params(test, env, 44100, SNDRV_PCM_FORMAT_S16_LE), 0);
	KUNIT_EXPECT_EQ(test, clk->rate, 48000UL * 32);
	KUNIT_EXPECT_EQ(test, clk->disable_calls, 0U);

	env->be_rtd[1]->dpcm[stream].state = SND_SOC_DPCM_STATE_HW_PARAMS;
	cl->clocks_in_use[SNDRV_PCM_STREAM_CAPTURE] = true;
	KUNIT_EXPECT_EQ(test, mca_test_fe_hw_params(test, env, 44100, SNDRV_PCM_FORMAT_S16_LE), 0);
	KUNIT_EXPECT_EQ(test, clk->rate, 48000UL * 32);
	KUNIT_EXPECT_EQ(test, clk->disable_calls, 0U);
	KUNIT_EXPECT_TRUE(test, cl->clocks_in_use[stream]);
	KUNIT_EXPECT_TRUE(test, env->mca->clusters[1].clocks_in_use[stream]);
	cl->clocks_in_use[SNDRV_PCM_STREAM_CAPTURE] = false;

	/* A capture not prepared yet, or routed to no BE, uses no clocks */
	for (i = 0; i < ARRAY_SIZE(configured); i++) {
		env->fe_rtd[0]->dpcm[SNDRV_PCM_STREAM_CAPTURE].state = configured[i];
		KUNIT_EXPECT_EQ(test, mca_test_fe_hw_params(test, env, 48000,
							    SNDRV_PCM_FORMAT_S16_LE), 0);
		KUNIT_EXPECT_EQ(test, clk->disable_calls, 0U);
		KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);
	}
	env->fe_rtd[0]->dpcm[SNDRV_PCM_STREAM_CAPTURE].state = SND_SOC_DPCM_STATE_HW_FREE;

	for (i = 0; i < MCA_TEST_CLUSTERS; i++)
		mca_be_shutdown(&env->be_sub[i], &env->be_dai[i]);
	KUNIT_EXPECT_EQ(test, clk->disable_calls, 1U);
}

/*
 * A clock-consumer FE (such as Speaker Sense) reconfigured with hw_params()
 * directly from PREPARED must have SYNCGEN_STATUS_EN cleared before
 * REG_SYNCGEN_HI_PERIOD and clk_set_rate() run.
 */
static void mca_fe_hw_params_consumer_clk_rate_syncgen_off_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];
	struct clk_init_data init = {
		.name = "mca-consumer-test-clk",
		.ops = &mca_test_clk_ops,
	};
	struct mca_test_clk *clk;

	clk = kunit_kzalloc(test, sizeof(*clk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clk);
	clk->hw.init = &init;
	clk->syncgen_status_reg = cl->base + REG_SYNCGEN_STATUS;
	clk->syncgen_status_at_set_rate = SYNCGEN_STATUS_EN;
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &clk->hw), 0);
	cl->clk_parent = clk_hw_get_clk_kunit(test, &clk->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cl->clk_parent);

	cl->clk_provider = false;
	cl->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] = true;
	env->fe_sub[0].stream = SNDRV_PCM_STREAM_CAPTURE;
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_CAPTURE);

	KUNIT_ASSERT_EQ(test, mca_test_fe_hw_params(test, env, 48000, SNDRV_PCM_FORMAT_S16_LE), 0);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(&env->fe_sub[0], &env->fe_dai[0]), 0);
	KUNIT_ASSERT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);

	clk->syncgen_status_at_set_rate = SYNCGEN_STATUS_EN;
	KUNIT_EXPECT_EQ(test, mca_test_fe_hw_params(test, env, 44100, SNDRV_PCM_FORMAT_S32_LE), 0);
	KUNIT_EXPECT_EQ(test, clk->syncgen_status_at_set_rate & SYNCGEN_STATUS_EN, 0U);
	KUNIT_EXPECT_EQ(test, clk->rate, 44100UL * 64);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_HI_PERIOD), 31U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_LO_PERIOD), 31U);

	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(&env->fe_sub[0], &env->fe_dai[0]), 0);
}
#endif

static int mca_test_fe_hw_params_sub(struct kunit *test,
				     struct snd_pcm_substream *sub,
				     struct snd_soc_dai *dai,
				     unsigned int rate,
				     snd_pcm_format_t format)
{
	struct snd_pcm_hw_params *params;

	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min = rate;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->max = rate;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->min = 2;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->max = 2;
	snd_mask_set_format(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT), format);

	return mca_fe_hw_params(sub, params, dai);
}

/*
 * ALSA permits calling hw_params() directly from PREPARED without hw_free().
 * For a clock-consumer FE (clk_provider == false, e.g. Speaker Sense), release
 * its syncgen hold first so REG_SYNCGEN_HI_PERIOD is never written while
 * SYNCGEN_STATUS_EN is still set (which stalls the MCA bus on T8103). If the
 * opposite direction still holds syncgen_in_use, leave SYNCGEN enabled and skip
 * programming the SYNCGEN period registers.
 */
static void mca_fe_hw_params_consumer_prepared_releases_syncgen_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];
	struct snd_pcm_substream *cap_sub = &env->fe_sub[0];
	struct snd_pcm_substream play_sub = env->fe_sub[0];

	cl->clk_provider = false;
	cl->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] = true;
	cap_sub->stream = SNDRV_PCM_STREAM_CAPTURE;
	play_sub.stream = SNDRV_PCM_STREAM_PLAYBACK;
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_CAPTURE);
	mca_test_link_dpcm(env, 1, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);

	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, cap_sub, &env->fe_dai[0],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_EXPECT_EQ(test, cl->fe_hw_params_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_HI_PERIOD), 15U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_LO_PERIOD), 15U);

	KUNIT_ASSERT_EQ(test, mca_fe_prepare(cap_sub, &env->fe_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);
	KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);

	/* Reconfigure directly from PREPARED with a new slot width (bclk_ratio 64). */
	KUNIT_EXPECT_EQ(test,
			mca_test_fe_hw_params_sub(test, cap_sub, &env->fe_dai[0],
						  48000, SNDRV_PCM_FORMAT_S32_LE),
			0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS), 0U);
	if (IS_ENABLED(CONFIG_PM))
		KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(cl->pd_dev));
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_HI_PERIOD), 31U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_LO_PERIOD), 31U);
	KUNIT_EXPECT_EQ(test, cl->fe_hw_params_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);

	/* Re-preparing after direct hw_params cleanly re-acquires pd_link and SYNCGEN. */
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(cap_sub, &env->fe_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);
	KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);

	/*
	 * When the opposite direction also holds syncgen_in_use, reconfiguring
	 * capture drops only capture's syncgen bit and skips SYNCGEN period writes.
	 */
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(&play_sub, &env->fe_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use,
			(1 << SNDRV_PCM_STREAM_CAPTURE) | (1 << SNDRV_PCM_STREAM_PLAYBACK));

	KUNIT_EXPECT_EQ(test,
			mca_test_fe_hw_params_sub(test, cap_sub, &env->fe_dai[0],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 1 << SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_HI_PERIOD), 31U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_LO_PERIOD), 31U);
	KUNIT_EXPECT_EQ(test, cl->fe_hw_params_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);

	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(&play_sub, &env->fe_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS), 0U);
	KUNIT_EXPECT_EQ(test, cl->fe_hw_params_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);

	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(cap_sub, &env->fe_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, cl->fe_hw_params_in_use, 0);
}

struct mca_fe_sync_worker_state {
	struct mca_test_env *env;
	struct snd_pcm_substream *sub;
	struct snd_pcm_hw_params *params;
	struct task_struct *worker;
	struct completion started;
	struct completion done;
	int op; /* 0: prepare, 1: hw_free, 2: stress loop */
	int ret;
};

static int mca_fe_sync_worker_fn(void *data)
{
	struct mca_fe_sync_worker_state *st = data;
	int i;

	complete(&st->started);
	if (st->op == 0) {
		st->ret = mca_fe_prepare(st->sub, &st->env->fe_dai[0]);
	} else if (st->op == 1) {
		st->ret = mca_fe_hw_free(st->sub, &st->env->fe_dai[0]);
	} else {
		st->ret = 0;
		for (i = 0; i < 20; i++) {
			st->ret = mca_fe_hw_params(st->sub, st->params,
						   &st->env->fe_dai[0]);
			if (st->ret)
				break;
			st->ret = mca_fe_prepare(st->sub, &st->env->fe_dai[0]);
			if (st->ret)
				break;
			st->ret = mca_fe_hw_params(st->sub, st->params,
						   &st->env->fe_dai[0]);
			if (st->ret)
				break;
			st->ret = mca_fe_prepare(st->sub, &st->env->fe_dai[0]);
			if (st->ret)
				break;
			st->ret = mca_fe_hw_free(st->sub, &st->env->fe_dai[0]);
			if (st->ret)
				break;
		}
	}
	complete_all(&st->done);

	while (!kthread_should_stop())
		schedule_timeout_interruptible(msecs_to_jiffies(10));
	return 0;
}

static void mca_fe_sync_stop_worker(void *data)
{
	struct mca_fe_sync_worker_state *st = data;

	if (st->worker) {
		kthread_stop(st->worker);
		put_task_struct(st->worker);
		st->worker = NULL;
	}
}

static void mca_fe_prepare_hw_free_port_mutex_serialization_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_cluster *cl = &env->mca->clusters[0];
	struct snd_pcm_substream *play_sub = &env->fe_sub[0];
	struct snd_pcm_substream *cap_sub;
	struct snd_pcm_hw_params *params;
	struct mca_fe_sync_worker_state *st;
	int i;

	cl->clk_provider = false;
	cl->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] = true;
	play_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	cap_sub = kunit_kzalloc(test, sizeof(*cap_sub), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cap_sub);
	*cap_sub = *play_sub;
	cap_sub->stream = SNDRV_PCM_STREAM_CAPTURE;

	params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, params);
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min = 48000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->max = 48000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->min = 2;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->max = 2;
	snd_mask_set_format(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT),
			    SNDRV_PCM_FORMAT_S16_LE);

	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 0, 0, SNDRV_PCM_STREAM_CAPTURE);

	/* 1. mca_fe_prepare() must wait for port_mutex before touching syncgen/pd_link. */
	KUNIT_ASSERT_EQ(test, mca_fe_hw_params(play_sub, params, &env->fe_dai[0]), 0);
	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	st->env = env;
	st->sub = play_sub;
	st->op = 0;
	st->ret = -EIO;
	init_completion(&st->started);
	init_completion(&st->done);

	mutex_lock(&env->mca->port_mutex);
	st->worker = kthread_create(mca_fe_sync_worker_fn, st, "mca-fe-prep-lock");
	if (IS_ERR(st->worker)) {
		mutex_unlock(&env->mca->port_mutex);
		KUNIT_FAIL(test, "kthread_create failed");
		return;
	}
	get_task_struct(st->worker);
	if (kunit_add_action_or_reset(test, mca_fe_sync_stop_worker, st)) {
		mutex_unlock(&env->mca->port_mutex);
		KUNIT_FAIL(test, "kunit_add_action_or_reset failed");
		return;
	}
	wake_up_process(st->worker);

	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&st->started, msecs_to_jiffies(2000)),
			0UL);
	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&st->done, msecs_to_jiffies(20)),
			0UL);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS), 0U);
	mutex_unlock(&env->mca->port_mutex);

	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&st->done, msecs_to_jiffies(2000)),
			0UL);
	KUNIT_EXPECT_EQ(test, st->ret, 0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 1 << SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);

	/* 2. mca_fe_hw_free() must wait for port_mutex before releasing syncgen/pd_link. */
	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	st->env = env;
	st->sub = play_sub;
	st->op = 1;
	st->ret = -EIO;
	init_completion(&st->started);
	init_completion(&st->done);

	mutex_lock(&env->mca->port_mutex);
	st->worker = kthread_create(mca_fe_sync_worker_fn, st, "mca-fe-free-lock");
	if (IS_ERR(st->worker)) {
		mutex_unlock(&env->mca->port_mutex);
		KUNIT_FAIL(test, "kthread_create failed");
		return;
	}
	get_task_struct(st->worker);
	if (kunit_add_action_or_reset(test, mca_fe_sync_stop_worker, st)) {
		mutex_unlock(&env->mca->port_mutex);
		KUNIT_FAIL(test, "kunit_add_action_or_reset failed");
		return;
	}
	wake_up_process(st->worker);

	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&st->started, msecs_to_jiffies(2000)),
			0UL);
	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&st->done, msecs_to_jiffies(20)),
			0UL);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 1 << SNDRV_PCM_STREAM_PLAYBACK);
	KUNIT_EXPECT_NOT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, cl->fe_hw_params_in_use, 1 << SNDRV_PCM_STREAM_PLAYBACK);
	mutex_unlock(&env->mca->port_mutex);

	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&st->done, msecs_to_jiffies(2000)),
			0UL);
	KUNIT_EXPECT_EQ(test, st->ret, 0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, cl->fe_hw_params_in_use, 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS), 0U);

	/* 3. Concurrent playback/capture hw_params + prepare + hw_free stress loop. */
	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	st->env = env;
	st->sub = cap_sub;
	st->params = params;
	st->op = 2;
	st->ret = -EIO;
	init_completion(&st->started);
	init_completion(&st->done);

	st->worker = kthread_create(mca_fe_sync_worker_fn, st, "mca-fe-race-stress");
	KUNIT_ASSERT_FALSE(test, IS_ERR(st->worker));
	get_task_struct(st->worker);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, mca_fe_sync_stop_worker, st),
			0);
	wake_up_process(st->worker);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&st->started, msecs_to_jiffies(2000)),
			0UL);

	for (i = 0; i < 20; i++) {
		KUNIT_EXPECT_EQ(test, mca_fe_hw_params(play_sub, params, &env->fe_dai[0]), 0);
		KUNIT_EXPECT_EQ(test, mca_fe_prepare(play_sub, &env->fe_dai[0]), 0);
		KUNIT_EXPECT_EQ(test, mca_fe_hw_params(play_sub, params, &env->fe_dai[0]), 0);
		KUNIT_EXPECT_EQ(test, mca_fe_prepare(play_sub, &env->fe_dai[0]), 0);
		KUNIT_EXPECT_EQ(test, mca_fe_hw_free(play_sub, &env->fe_dai[0]), 0);
	}

	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&st->done, msecs_to_jiffies(5000)),
			0UL);
	KUNIT_EXPECT_EQ(test, st->ret, 0);
	KUNIT_EXPECT_EQ(test, cl->syncgen_in_use, 0);
	KUNIT_EXPECT_NULL(test, cl->pd_link);
	KUNIT_EXPECT_EQ(test, cl->fe_hw_params_in_use, 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(cl->base + REG_SYNCGEN_STATUS), 0U);
}

struct mca_test_setup_restore_guard {
	void __iomem *fe_base;
	void __iomem *dma_a;
	void __iomem *dma_b;
	unsigned int regs_writes;
	unsigned int dma_writes;
	unsigned int status_writes;
};

static void mca_test_setup_restore_writel_stub(u32 val, void __iomem *addr)
{
	struct kunit *test = kunit_get_current_test();
	struct mca_test_setup_restore_guard *guard = test->priv;
	size_t j;

	if (guard) {
		if (addr == guard->dma_a || addr == guard->dma_b) {
			guard->dma_writes++;
		} else if (addr >= guard->fe_base &&
			   addr < guard->fe_base + MCA_TEST_REG_SIZE) {
			ptrdiff_t off = (const u8 __force *)addr -
					(const u8 __force *)guard->fe_base;

			for (j = 0; j < ARRAY_SIZE(mca_saved_regs); j++)
				if (off == mca_saved_regs[j])
					guard->regs_writes++;
			for (j = 0; j < ARRAY_SIZE(mca_saved_status); j++)
				if (off == mca_saved_status[j])
					guard->status_writes++;
		}
	}
	writel_relaxed(val, addr);
}

/*
 * A stream in SETUP (after hw_params(), before prepare()) keeps ps_audio_p
 * powered via mca->dev while its cluster PD (ps_mcaN) is still off. Across any
 * system sleep phase, mca_cluster_saved_kind() must return 3 so configuration
 * and DMA adapter registers survive power-down without accessing
 * mca_saved_status on the powered-off cluster.
 */
static void mca_pm_ops_setup_state_saved_kind3_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *be = &mca->clusters[0];
	struct mca_cluster *fe = &mca->clusters[1];
	struct snd_pcm_substream *fe_sub = &env->fe_sub[1];
	struct {
		int (*save)(struct device *dev);
		int (*restore)(struct device *dev);
	} phases[3];
	size_t p, j;

	fe->clk_provider = false;
	be->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] = true;
	fe_sub->stream = SNDRV_PCM_STREAM_CAPTURE;
	mca_test_link_dpcm(env, 0, 1, 0, SNDRV_PCM_STREAM_CAPTURE);

	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(fe), (u8)0);
	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_EXPECT_EQ(test, fe->fe_hw_params_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);
	KUNIT_EXPECT_NULL(test, fe->pd_link);
	KUNIT_EXPECT_EQ(test, fe->syncgen_in_use, 0);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(fe), (u8)3);

	/* Kind 3 takes precedence over BE-only kind 1 on the same cluster. */
	fe->port_data_started = true;
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(fe), (u8)3);
	fe->port_data_started = false;

	/* Preparing transitions to kind 2; direct hw_params returns to kind 3. */
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(fe_sub, &env->fe_dai[1]), 0);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(fe), (u8)2);
	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S32_LE),
			0);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(fe), (u8)3);

	if (IS_ENABLED(CONFIG_PM_SLEEP)) {
		struct mca_test_setup_restore_guard guard = {
			.fe_base = fe->base,
			.dma_a = mca->switch_base + REG_DMA_ADAPTER_A(fe->no),
			.dma_b = mca->switch_base + REG_DMA_ADAPTER_B(fe->no),
		};

		phases[0].save = apple_mca_pm_ops.suspend_late;
		phases[0].restore = apple_mca_pm_ops.resume_early;
		phases[1].save = apple_mca_pm_ops.freeze_late;
		phases[1].restore = apple_mca_pm_ops.thaw_early;
		phases[2].save = apple_mca_pm_ops.poweroff_late;
		phases[2].restore = apple_mca_pm_ops.restore_early;

		be->port_data_started = true;
		test->priv = &guard;
		kunit_activate_static_stub(test, mca_restore_writel,
					   mca_test_setup_restore_writel_stub);

		for (p = 0; p < ARRAY_SIZE(phases); p++) {
			KUNIT_ASSERT_NOT_NULL(test, phases[p].save);
			KUNIT_ASSERT_NOT_NULL(test, phases[p].restore);

			guard.regs_writes = 0;
			guard.dma_writes = 0;
			guard.status_writes = 0;
			memset(fe->saved_status, 0, sizeof(fe->saved_status));

			for (j = 0; j < ARRAY_SIZE(mca_saved_regs); j++)
				writel_relaxed(0x4000U + j, fe->base + mca_saved_regs[j]);
			for (j = 0; j < ARRAY_SIZE(mca_saved_status); j++)
				writel_relaxed(0xdead0000U + j, fe->base + mca_saved_status[j]);
			writel_relaxed(0x55aa0001U, guard.dma_a);
			writel_relaxed(0x55aa0002U, guard.dma_b);
			for (j = 0; j < ARRAY_SIZE(mca_saved_port); j++)
				writel_relaxed(0x6000U + j, be->base + mca_saved_port[j]);

			KUNIT_ASSERT_EQ(test, phases[p].save(env->dev), 0);
			KUNIT_EXPECT_EQ(test, fe->saved_kind, (u8)3);
			KUNIT_EXPECT_EQ(test, be->saved_kind, (u8)1);
			for (j = 0; j < ARRAY_SIZE(mca_saved_status); j++)
				KUNIT_EXPECT_EQ(test, fe->saved_status[j], 0U);

			mca_test_wipe_mmio(mca);
			for (j = 0; j < ARRAY_SIZE(mca_saved_status); j++)
				writel_relaxed(0xbad00000U + j, fe->base + mca_saved_status[j]);

			KUNIT_ASSERT_EQ(test, phases[p].restore(env->dev), 0);
			KUNIT_EXPECT_EQ(test, guard.regs_writes,
					(unsigned int)ARRAY_SIZE(mca_saved_regs));
			KUNIT_EXPECT_EQ(test, guard.dma_writes, 2U);
			KUNIT_EXPECT_EQ(test, guard.status_writes, 0U);

			for (j = 0; j < ARRAY_SIZE(mca_saved_regs); j++)
				KUNIT_EXPECT_EQ(test,
						readl_relaxed(fe->base + mca_saved_regs[j]),
						(u32)(0x4000U + j));
			for (j = 0; j < ARRAY_SIZE(mca_saved_status); j++)
				KUNIT_EXPECT_EQ(test,
						readl_relaxed(fe->base + mca_saved_status[j]),
						(u32)(0xbad00000U + j));
			KUNIT_EXPECT_EQ(test, readl_relaxed(guard.dma_a), 0x55aa0001U);
			KUNIT_EXPECT_EQ(test, readl_relaxed(guard.dma_b), 0x55aa0002U);
			for (j = 0; j < ARRAY_SIZE(mca_saved_port); j++)
				KUNIT_EXPECT_EQ(test,
						readl_relaxed(be->base + mca_saved_port[j]),
						(u32)(0x6000U + j));
			KUNIT_EXPECT_EQ(test, fe->saved_kind, (u8)0);
			KUNIT_EXPECT_EQ(test, be->saved_kind, (u8)0);
		}
		test->priv = NULL;
		mca_test_wipe_mmio(mca);
	}

	/* hw_free clears fe_hw_params_in_use and returns saved_kind to 0. */
	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(fe_sub, &env->fe_dai[1]), 0);
	KUNIT_EXPECT_EQ(test, fe->fe_hw_params_in_use, 0);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(fe), (u8)0);

	/* shutdown clears fe_hw_params_in_use and syncgen_in_use even without hw_free. */
	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(fe_sub, &env->fe_dai[1]), 0);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(fe), (u8)2);
	mca_fe_shutdown(fe_sub, &env->fe_dai[1]);
	KUNIT_EXPECT_EQ(test, fe->fe_hw_params_in_use, 0);
	KUNIT_EXPECT_EQ(test, fe->syncgen_in_use, 0);
	KUNIT_EXPECT_NULL(test, fe->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(fe->base + REG_SYNCGEN_STATUS), 0U);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(fe), (u8)0);
}

static int mca_test_noop_enable_clocks(struct mca_cluster *cl)
{
	return 0;
}

static void mca_test_noop_disable_clocks(struct mca_cluster *cl)
{
}

static void mca_test_count_early_trigger(struct mca_cluster *cl, bool is_tx, int cmd)
{
	struct kunit *test = kunit_get_current_test();
	unsigned int *calls = test->priv;

	if (calls && !is_tx && cmd == SNDRV_PCM_TRIGGER_START)
		(*calls)++;
}

/*
 * A clock-consumer capture FE (Speaker Sense) stays idle-parked with no
 * pd_link, no SYNCGEN, no BE runtime PM hold, and zero cluster MMIO while its
 * connected BE port has no active clocks, activates synchronously on BE
 * prepare, and parks again on BE shutdown (preserving saved_kind == 1 for a
 * co-located BE such as Headphone Jack on the same cluster).
 */
static void mca_consumer_idle_park_and_be_clock_activation_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *be0 = &mca->clusters[0];
	struct mca_cluster *sense = &mca->clusters[1];
	struct snd_pcm_substream *play_be_sub = &env->be_sub[0];
	struct snd_pcm_substream *sense_fe_sub = &env->fe_sub[1];
	struct snd_pcm_substream sense_be_sub;
	unsigned int reset_calls = 0;

	test->priv = &reset_calls;
	be0->clk_provider = true;
	sense->clk_provider = false;
	sense->fmt_set = true;
	sense->rx_bitstart = 1;
	play_be_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	sense_fe_sub->stream = SNDRV_PCM_STREAM_CAPTURE;
	sense_be_sub = *play_be_sub;
	sense_be_sub.stream = SNDRV_PCM_STREAM_CAPTURE;

	/* Link Speaker Playback FE0 -> BE0 and Speaker Sense FE1 -> BE0. */
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_CAPTURE);

	kunit_activate_static_stub(test, mca_fe_enable_clocks,
				   mca_test_noop_enable_clocks);
	kunit_activate_static_stub(test, mca_fe_disable_clocks,
				   mca_test_noop_disable_clocks);
	kunit_activate_static_stub(test, mca_fe_early_trigger_cl,
				   mca_test_count_early_trigger);

	/* 1. Sense BE startup must not take a runtime PM reference or touch port regs. */
	KUNIT_ASSERT_EQ(test, mca_be_startup(&sense_be_sub, &env->be_dai[0]), 0);
	KUNIT_EXPECT_FALSE(test, be0->be_rpm_held[SNDRV_PCM_STREAM_CAPTURE]);
	KUNIT_EXPECT_EQ(test, readl_relaxed(be0->base + REG_PORT_ENABLES), 0U);

	/* 2. Sense hw_params + prepare + trigger in silence stays parked with zero MMIO. */
	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, sense_fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_TRUE(test, sense->consumer_hw_cfg.valid);
	KUNIT_EXPECT_EQ(test, sense->fe_hw_params_in_use, 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_HI_PERIOD), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + CLUSTER_RX_OFF + REG_RX_SERDES_CONF), 0U);

	KUNIT_ASSERT_EQ(test, mca_fe_prepare(sense_fe_sub, &env->fe_dai[1]), 0);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_TRUE(test, sense->consumer_prepared);
	KUNIT_EXPECT_FALSE(test, sense->consumer_hw_ready);
	KUNIT_EXPECT_NULL(test, sense->pd_link);
	KUNIT_EXPECT_EQ(test, sense->syncgen_in_use, 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_STATUS), 0U);

	/* Co-located BE on the parked sense cluster must stay saved_kind == 1, not 3. */
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(sense), (u8)0);
	sense->port_data_started = true;
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(sense), (u8)1);
	sense->port_data_started = false;

	/* Triggering while parked records consumer_triggered without touching SERDES MMIO. */
	sense->consumer_triggered = true;
	KUNIT_EXPECT_EQ(test,
			mca_fe_trigger(sense_fe_sub, SNDRV_PCM_TRIGGER_START, &env->fe_dai[1]),
			0);
	KUNIT_EXPECT_EQ(test,
			readl_relaxed(sense->base + CLUSTER_RX_OFF + REG_SERDES_STATUS), 0U);

	/* 3. Playback BE startup + prepare synchronously engages the parked consumer. */
	KUNIT_ASSERT_EQ(test, mca_be_startup(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_EXPECT_TRUE(test, be0->be_rpm_held[SNDRV_PCM_STREAM_PLAYBACK]);
	KUNIT_ASSERT_EQ(test, mca_be_prepare(play_be_sub, &env->be_dai[0]), 0);

	KUNIT_EXPECT_FALSE(test, sense->consumer_parked);
	KUNIT_EXPECT_TRUE(test, sense->consumer_hw_ready);
	KUNIT_EXPECT_TRUE(test, sense->consumer_rpm_held);
	KUNIT_EXPECT_NOT_NULL(test, sense->pd_link);
	KUNIT_EXPECT_EQ(test, sense->syncgen_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);
	KUNIT_EXPECT_EQ(test, sense->fe_hw_params_in_use, 1 << SNDRV_PCM_STREAM_CAPTURE);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_MCLK_SEL),
			(u32)SYNCGEN_MCLK_BE_CLK(0));
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_HI_PERIOD), 15U);
	KUNIT_EXPECT_EQ(test,
			readl_relaxed(sense->base + CLUSTER_RX_OFF + REG_SERDES_STATUS),
			(u32)SERDES_STATUS_EN);
	KUNIT_EXPECT_EQ(test, reset_calls, 1U);
	KUNIT_EXPECT_EQ(test, mca_cluster_saved_kind(sense), (u8)2);

	/* 4. Playback BE shutdown parks the consumer cleanly while retaining logical state. */
	mca_be_shutdown(play_be_sub, &env->be_dai[0]);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_FALSE(test, sense->consumer_hw_ready);
	KUNIT_EXPECT_FALSE(test, sense->consumer_rpm_held);
	KUNIT_EXPECT_NULL(test, sense->pd_link);
	KUNIT_EXPECT_EQ(test, sense->syncgen_in_use, 0);
	KUNIT_EXPECT_EQ(test, sense->fe_hw_params_in_use, 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_STATUS), 0U);
	KUNIT_EXPECT_EQ(test,
			readl_relaxed(sense->base + CLUSTER_RX_OFF + REG_SERDES_STATUS), 0U);
	KUNIT_EXPECT_TRUE(test, sense->consumer_prepared);
	KUNIT_EXPECT_TRUE(test, sense->consumer_triggered);
	KUNIT_EXPECT_TRUE(test, sense->consumer_hw_cfg.valid);

	/* 5. Wipe MMIO (simulating audio_p off) and verify Session 2 reprograms cleanly. */
	mca_test_wipe_mmio(mca);
	KUNIT_ASSERT_EQ(test, mca_be_startup(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_ASSERT_EQ(test, mca_be_prepare(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_EXPECT_FALSE(test, sense->consumer_parked);
	KUNIT_EXPECT_TRUE(test, sense->consumer_hw_ready);
	KUNIT_EXPECT_NOT_NULL(test, sense->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_HI_PERIOD), 15U);
	KUNIT_EXPECT_EQ(test,
			readl_relaxed(sense->base + CLUSTER_RX_OFF + REG_SERDES_STATUS),
			(u32)SERDES_STATUS_EN);

	KUNIT_EXPECT_EQ(test, reset_calls, 2U);

	/* Clean teardown. */
	mca_be_shutdown(play_be_sub, &env->be_dai[0]);
	mca_be_shutdown(&sense_be_sub, &env->be_dai[0]);
	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(sense_fe_sub, &env->fe_dai[1]), 0);
	KUNIT_EXPECT_FALSE(test, sense->consumer_prepared);
	KUNIT_EXPECT_FALSE(test, sense->consumer_hw_cfg.valid);
}

static void mca_consumer_park_on_fe_release_clocks_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *be0 = &mca->clusters[0];
	struct mca_cluster *sense = &mca->clusters[1];
	struct snd_pcm_substream *play_fe_sub = &env->fe_sub[0];
	struct snd_pcm_substream *play_be_sub = &env->be_sub[0];
	struct snd_pcm_substream *sense_fe_sub = &env->fe_sub[1];

	be0->clk_provider = true;
	sense->clk_provider = false;
	sense->fmt_set = true;
	play_fe_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	play_be_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	sense_fe_sub->stream = SNDRV_PCM_STREAM_CAPTURE;

	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_CAPTURE);

	kunit_activate_static_stub(test, mca_fe_enable_clocks,
				   mca_test_noop_enable_clocks);
	kunit_activate_static_stub(test, mca_fe_disable_clocks,
				   mca_test_noop_disable_clocks);

	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, sense_fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(sense_fe_sub, &env->fe_dai[1]), 0);
	KUNIT_ASSERT_TRUE(test, sense->consumer_parked);

	KUNIT_ASSERT_EQ(test, mca_be_startup(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_ASSERT_EQ(test, mca_be_prepare(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_ASSERT_FALSE(test, sense->consumer_parked);
	KUNIT_ASSERT_NOT_NULL(test, sense->pd_link);

	/* Reconfiguring playback FE releases BE clocks, which must park sense first. */
	env->be_rtd[0]->dpcm[SNDRV_PCM_STREAM_PLAYBACK].state = SND_SOC_DPCM_STATE_HW_PARAMS;
	mca_fe_release_clocks(be0, play_fe_sub);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_NULL(test, sense->pd_link);
	KUNIT_EXPECT_EQ(test, sense->syncgen_in_use, 0);

	/* Next playback prepare reactivates sense cleanly. */
	KUNIT_ASSERT_EQ(test, mca_be_prepare(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_EXPECT_FALSE(test, sense->consumer_parked);
	KUNIT_EXPECT_NOT_NULL(test, sense->pd_link);

	mca_be_shutdown(play_be_sub, &env->be_dai[0]);
	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(sense_fe_sub, &env->fe_dai[1]), 0);
}

#ifdef CONFIG_COMMON_CLK
static int mca_test_failing_determine_rate(struct clk_hw *hw,
					   struct clk_rate_request *req)
{
	return -EIO;
}

static const struct clk_ops mca_test_fail_clk_ops = {
	.recalc_rate = mca_test_clk_recalc_rate,
	.determine_rate = mca_test_failing_determine_rate,
	.set_rate = mca_test_clk_set_rate,
};

static void mca_consumer_be_prepare_rollback_on_activate_fail_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *be0 = &mca->clusters[0];
	struct mca_cluster *sense = &mca->clusters[1];
	struct snd_pcm_substream *play_be_sub = &env->be_sub[0];
	struct snd_pcm_substream *sense_fe_sub = &env->fe_sub[1];
	struct clk_init_data init = {
		.name = "mca-consumer-fail-clk",
		.ops = &mca_test_fail_clk_ops,
	};
	struct mca_test_clk *fail_clk;

	be0->clk_provider = true;
	sense->clk_provider = false;
	sense->fmt_set = true;
	play_be_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	sense_fe_sub->stream = SNDRV_PCM_STREAM_CAPTURE;

	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_CAPTURE);

	kunit_activate_static_stub(test, mca_fe_enable_clocks,
				   mca_test_noop_enable_clocks);
	kunit_activate_static_stub(test, mca_fe_disable_clocks,
				   mca_test_noop_disable_clocks);

	/* Park sense with valid cached hw_params, then inject a clk_set_rate failure on wake. */
	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, sense_fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(sense_fe_sub, &env->fe_dai[1]), 0);
	KUNIT_ASSERT_TRUE(test, sense->consumer_parked);

	fail_clk = kunit_kzalloc(test, sizeof(*fail_clk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fail_clk);
	fail_clk->rate = 1;
	fail_clk->hw.init = &init;
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &fail_clk->hw), 0);
	sense->clk_parent = clk_hw_get_clk_kunit(test, &fail_clk->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sense->clk_parent);

	KUNIT_ASSERT_EQ(test, mca_be_startup(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, mca_be_prepare(play_be_sub, &env->be_dai[0]), -EINVAL);
	KUNIT_EXPECT_FALSE(test, be0->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK]);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_FALSE(test, sense->consumer_rpm_held);
	KUNIT_EXPECT_NULL(test, sense->pd_link);
	KUNIT_EXPECT_EQ(test, sense->syncgen_in_use, 0);

	/*
	 * Repeated prepare() (e.g. XRUN recovery without shutdown) enters with
	 * clocks_in_use already true: rollback must preserve clocks_in_use so
	 * shutdown still disables fe_clk_cl clocks instead of leaking them.
	 */
	be0->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] = true;
	KUNIT_EXPECT_EQ(test, mca_be_prepare(play_be_sub, &env->be_dai[0]), -EINVAL);
	KUNIT_EXPECT_TRUE(test, be0->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK]);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);

	mca_be_shutdown(play_be_sub, &env->be_dai[0]);
	KUNIT_EXPECT_FALSE(test, be0->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK]);
}

/*
 * On shutdown/clock-release (rollback == false), a multi-BE failover error on
 * consumer cluster 0 must not return early and skip parking consumer cluster 1
 * whose last active BE clock just stopped.
 */
static void mca_consumer_shutdown_failover_error_parks_remaining_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *cl0 = &mca->clusters[0];
	struct mca_cluster *cl1 = &mca->clusters[1];
	struct clk_init_data init = {
		.name = "mca-failover-err-clk",
		.ops = &mca_test_fail_clk_ops,
	};
	struct mca_test_clk *fail_clk;
	int ret;

	/* Both clusters are active gated consumers initially clocked by BE0. */
	cl0->clk_provider = false;
	cl0->fmt_set = true;
	cl0->consumer_prepared = true;
	cl0->consumer_portmask = BIT(0) | BIT(1);
	cl0->consumer_syncgen_port = 0;
	cl0->consumer_parked = false;
	cl0->syncgen_in_use = BIT(SNDRV_PCM_STREAM_CAPTURE);
	cl0->consumer_hw_cfg.valid = true;
	cl0->consumer_hw_cfg.samp_rate = 48000;
	cl0->consumer_hw_cfg.width = 16;
	cl0->consumer_hw_cfg.nchannels = 2;
	cl0->consumer_hw_cfg.bclk_ratio = 64;
	cl0->consumer_hw_cfg.tdm_slots = 2;
	cl0->consumer_hw_cfg.tdm_slot_width = 16;
	cl0->consumer_hw_cfg.tdm_mask = 0x3;
	cl0->consumer_hw_cfg.portmask = BIT(0) | BIT(1);

	cl1->clk_provider = false;
	cl1->fmt_set = true;
	cl1->consumer_prepared = true;
	cl1->consumer_portmask = BIT(0);
	cl1->consumer_syncgen_port = 0;
	cl1->consumer_parked = false;
	cl1->syncgen_in_use = BIT(SNDRV_PCM_STREAM_CAPTURE);
	cl1->pd_link = device_link_add(mca->dev, cl1->pd_dev,
				       DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME |
				       DL_FLAG_RPM_ACTIVE);
	KUNIT_ASSERT_NOT_NULL(test, cl1->pd_link);

	fail_clk = kunit_kzalloc(test, sizeof(*fail_clk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fail_clk);
	fail_clk->rate = 1;
	fail_clk->hw.init = &init;
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &fail_clk->hw), 0);
	cl0->clk_parent = clk_hw_get_clk_kunit(test, &fail_clk->hw, NULL);
	KUNIT_ASSERT_NOT_NULL(test, cl0->clk_parent);

	/* BE0 stops while BE1 stays active: cl0 fails failover, cl1 must still park. */
	cl0->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] = false;
	cl1->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] = true;

	scoped_guard(mutex, &mca->port_mutex)
		ret = mca_sync_consumers_locked(mca, false);

	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_TRUE(test, cl0->consumer_parked);
	KUNIT_EXPECT_EQ(test, cl0->consumer_syncgen_port, -1);
	KUNIT_EXPECT_TRUE(test, cl1->consumer_parked);
	KUNIT_EXPECT_EQ(test, cl1->consumer_syncgen_port, -1);
	KUNIT_EXPECT_NULL(test, cl1->pd_link);
}
#endif

static void mca_base_pd_decoupled_from_asoc_rpm_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *be0 = &mca->clusters[0];
	struct mca_cluster *sense = &mca->clusters[1];
	struct snd_pcm_substream *play_be_sub = &env->be_sub[0];
	struct snd_pcm_substream *sense_fe_sub = &env->fe_sub[1];
	struct device *base_pd;
	struct mca_probe_stub_state st = {};

	base_pd = kunit_device_register(test, "mca-base-pd");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, base_pd);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(base_pd), 0);
	KUNIT_ASSERT_TRUE(test, pm_runtime_status_suspended(base_pd));

	st.pd_attach_ret = base_pd;
	test->priv = &st;
	kunit_activate_static_stub(test, mca_pd_attach_by_id, mca_test_pd_attach_stub);
	kunit_activate_static_stub(test, mca_pd_detach, mca_test_pd_detach_stub);
	kunit_activate_static_stub(test, mca_reset_control_reset, mca_test_reset_stub);
	kunit_activate_static_stub(test, mca_reset_control_rearm, mca_test_rearm_stub);
	kunit_activate_static_stub(test, mca_fe_enable_clocks, mca_test_noop_enable_clocks);
	kunit_activate_static_stub(test, mca_fe_disable_clocks, mca_test_noop_disable_clocks);

	mca->rstc = (struct reset_control *)0x1;
	KUNIT_ASSERT_EQ(test, apple_mca_attach_base_pd_and_reset(mca), 0);
	KUNIT_ASSERT_PTR_EQ(test, mca->pd_dev, base_pd);
	KUNIT_ASSERT_NOT_NULL(test, mca->pd_link);

	/*
	 * env->dev stays runtime-active (simulating ASoC's open PCM / DAPM ref),
	 * yet base_pd must be able to suspend once reset finishes.
	 */
	KUNIT_ASSERT_FALSE(test, pm_runtime_status_suspended(env->dev));
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(base_pd), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(base_pd));

	be0->clk_provider = true;
	sense->clk_provider = false;
	sense->fmt_set = true;
	play_be_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	sense_fe_sub->stream = SNDRV_PCM_STREAM_CAPTURE;
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_CAPTURE);

	/* Parking sense in silence must leave base_pd suspended. */
	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, sense_fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(sense_fe_sub, &env->fe_dai[1]), 0);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_FALSE(test, sense->consumer_rpm_held);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(base_pd));

	if (IS_ENABLED(CONFIG_PM_SLEEP)) {
		/* Sleep ops must skip MMIO when base_pd is suspended even if env->dev is active. */
		be0->syncgen_in_use = 1;
		writel_relaxed(0xdeadbeefU, be0->base + REG_MCLK_CONF);
		KUNIT_EXPECT_EQ(test, apple_mca_pm_ops.suspend_late(env->dev), 0);
		KUNIT_EXPECT_EQ(test, be0->saved_kind, (u8)0);
		be0->saved_kind = 2;
		be0->saved[0] = 0x12345678U;
		writel_relaxed(0U, be0->base + REG_MCLK_CONF);
		KUNIT_EXPECT_EQ(test, apple_mca_pm_ops.resume_early(env->dev), 0);
		KUNIT_EXPECT_EQ(test, readl_relaxed(be0->base + REG_MCLK_CONF), 0U);
		be0->saved_kind = 0;
		be0->syncgen_in_use = 0;
	}

	/* Starting playback BE wakes base_pd and unparks sense; shutdown releases both. */
	KUNIT_ASSERT_EQ(test, mca_be_startup(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_EXPECT_FALSE(test, pm_runtime_status_suspended(base_pd));
	KUNIT_ASSERT_EQ(test, mca_be_prepare(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_EXPECT_FALSE(test, sense->consumer_parked);
	KUNIT_EXPECT_TRUE(test, sense->consumer_rpm_held);
	KUNIT_EXPECT_FALSE(test, pm_runtime_status_suspended(base_pd));

	mca_be_shutdown(play_be_sub, &env->be_dai[0]);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_FALSE(test, sense->consumer_rpm_held);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(base_pd), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(base_pd));

	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(sense_fe_sub, &env->fe_dai[1]), 0);
	mca->clusters[0].pd_dev = NULL;
	mca->clusters[1].pd_dev = NULL;
	apple_mca_release(mca);
	KUNIT_EXPECT_NULL(test, mca->pd_link);
	KUNIT_EXPECT_NULL(test, mca->pd_dev);
}

/*
 * Before mca_fe_set_fmt() commits a clock role, a capture stream must not be
 * treated as a gated consumer. Once a consumer capture is configured/parked,
 * mca_fe_set_fmt() must reject flipping clk_provider with -EBUSY.
 */
static void mca_consumer_fmt_set_and_role_change_guard_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *sense = &mca->clusters[1];
	struct snd_pcm_substream *sense_fe_sub = &env->fe_sub[1];

	sense->clk_provider = false;
	sense->fmt_set = false;
	sense_fe_sub->stream = SNDRV_PCM_STREAM_CAPTURE;
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_CAPTURE);

	KUNIT_EXPECT_FALSE(test, mca_is_gated_consumer(sense, SNDRV_PCM_STREAM_CAPTURE));

	/* Commit consumer clock role via set_fmt(). */
	KUNIT_ASSERT_EQ(test,
			mca_fe_set_fmt(&env->fe_dai[1],
				       SND_SOC_DAIFMT_BC_FC |
				       SND_SOC_DAIFMT_I2S |
				       SND_SOC_DAIFMT_NB_IF),
			0);
	KUNIT_EXPECT_TRUE(test, mca_is_gated_consumer(sense, SNDRV_PCM_STREAM_CAPTURE));

	/* Prepare/park consumer capture, then verify role flip is rejected with -EBUSY. */
	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, sense_fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(sense_fe_sub, &env->fe_dai[1]), 0);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);

	KUNIT_EXPECT_EQ(test,
			mca_fe_set_fmt(&env->fe_dai[1],
				       SND_SOC_DAIFMT_BP_FP |
				       SND_SOC_DAIFMT_I2S |
				       SND_SOC_DAIFMT_NB_IF),
			-EBUSY);
	KUNIT_EXPECT_FALSE(test, sense->clk_provider);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);

	/* Same-role set_fmt() remains allowed; after hw_free() role flip succeeds. */
	KUNIT_EXPECT_EQ(test,
			mca_fe_set_fmt(&env->fe_dai[1],
				       SND_SOC_DAIFMT_BC_FC |
				       SND_SOC_DAIFMT_I2S |
				       SND_SOC_DAIFMT_NB_IF),
			0);
	KUNIT_ASSERT_EQ(test, mca_fe_hw_free(sense_fe_sub, &env->fe_dai[1]), 0);
	mca_fe_shutdown(sense_fe_sub, &env->fe_dai[1]);
	KUNIT_EXPECT_EQ(test,
			mca_fe_set_fmt(&env->fe_dai[1],
				       SND_SOC_DAIFMT_BP_FP |
				       SND_SOC_DAIFMT_I2S |
				       SND_SOC_DAIFMT_NB_IF),
			0);
	KUNIT_EXPECT_TRUE(test, sense->clk_provider);
}

/*
 * If mca_fe_set_fmt(BC_FC) commits the consumer role after mca_pcm_open() left
 * consumer_substream == NULL and the consumer subsequently activates
 * (consumer_rpm_held == true), mca_fe_shutdown() must drop the extra base PD
 * reference so mca_close() does not leak audio_p runtime PM.
 */
static void mca_consumer_late_set_fmt_shutdown_releases_rpm_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *be0 = &mca->clusters[0];
	struct mca_cluster *sense = &mca->clusters[1];
	struct snd_pcm_substream *play_be_sub = &env->be_sub[0];
	struct snd_pcm_substream *sense_fe_sub = &env->fe_sub[1];
	struct device *base_pd;
	struct mca_probe_stub_state st = {};

	base_pd = kunit_device_register(test, "mca-late-fmt-base-pd");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, base_pd);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(base_pd), 0);

	st.pd_attach_ret = base_pd;
	test->priv = &st;
	kunit_activate_static_stub(test, mca_pd_attach_by_id, mca_test_pd_attach_stub);
	kunit_activate_static_stub(test, mca_pd_detach, mca_test_pd_detach_stub);
	kunit_activate_static_stub(test, mca_reset_control_reset, mca_test_reset_stub);
	kunit_activate_static_stub(test, mca_reset_control_rearm, mca_test_rearm_stub);
	kunit_activate_static_stub(test, mca_fe_enable_clocks, mca_test_noop_enable_clocks);
	kunit_activate_static_stub(test, mca_fe_disable_clocks, mca_test_noop_disable_clocks);

	mca->rstc = (struct reset_control *)0x1;
	KUNIT_ASSERT_EQ(test, apple_mca_attach_base_pd_and_reset(mca), 0);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(base_pd), 0);
	KUNIT_ASSERT_TRUE(test, pm_runtime_status_suspended(base_pd));

	be0->clk_provider = true;
	sense->clk_provider = false;
	sense->fmt_set = false;
	sense->consumer_substream = NULL;
	play_be_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	sense_fe_sub->stream = SNDRV_PCM_STREAM_CAPTURE;
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_CAPTURE);

	/* Commit BC_FC after open (consumer_substream remains NULL). */
	KUNIT_ASSERT_EQ(test,
			mca_fe_set_fmt(&env->fe_dai[1],
				       SND_SOC_DAIFMT_BC_FC |
				       SND_SOC_DAIFMT_I2S |
				       SND_SOC_DAIFMT_NB_IF),
			0);
	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, sense_fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(sense_fe_sub, &env->fe_dai[1]), 0);
	KUNIT_ASSERT_TRUE(test, sense->consumer_parked);

	/* Activate consumer via playback BE, then shut down FE while BE stays active. */
	KUNIT_ASSERT_EQ(test, mca_be_startup(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_ASSERT_EQ(test, mca_be_prepare(play_be_sub, &env->be_dai[0]), 0);
	KUNIT_ASSERT_FALSE(test, sense->consumer_parked);
	KUNIT_ASSERT_TRUE(test, sense->consumer_rpm_held);
	KUNIT_ASSERT_EQ(test, sense->consumer_syncgen_port, 0);

	mca_fe_shutdown(sense_fe_sub, &env->fe_dai[1]);
	KUNIT_EXPECT_FALSE(test, sense->consumer_rpm_held);
	KUNIT_EXPECT_FALSE(test, sense->consumer_parked);
	KUNIT_EXPECT_EQ(test, sense->consumer_portmask, 0);
	KUNIT_EXPECT_EQ(test, sense->consumer_syncgen_port, -1);
	KUNIT_EXPECT_NULL(test, sense->pd_link);

	/* Once BE shuts down too, base_pd must suspend cleanly with zero leaked refs. */
	mca_be_shutdown(play_be_sub, &env->be_dai[0]);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(base_pd), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(base_pd));

	mca->clusters[0].pd_dev = NULL;
	mca->clusters[1].pd_dev = NULL;
	apple_mca_release(mca);
}

/*
 * When a gated clock-consumer capture FE is connected to multiple BE ports,
 * stopping the currently programmed SYNCGEN BE port while another BE port in
 * consumer_portmask still has active clocks must re-park and re-activate the
 * consumer onto the remaining active BE port. Starting a second BE port while
 * the programmed BE port is still active must not disturb the running consumer.
 */
static void mca_consumer_multi_be_syncgen_failover_test(struct kunit *test)
{
	struct mca_test_env *env = mca_test_env_alloc(test);
	struct mca_data *mca = env->mca;
	struct mca_cluster *be0 = &mca->clusters[0];
	struct mca_cluster *sense = &mca->clusters[1];
	struct snd_pcm_substream *play_be0_sub = &env->be_sub[0];
	struct snd_pcm_substream *play_be1_sub = &env->be_sub[1];
	struct snd_pcm_substream *sense_fe_sub = &env->fe_sub[1];
	struct snd_soc_dpcm extra_dpcm[2] = {};
	unsigned int reset_calls = 0;

	be0->clk_provider = true;
	sense->clk_provider = false;
	sense->fmt_set = true;
	play_be0_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	play_be1_sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	sense_fe_sub->stream = SNDRV_PCM_STREAM_CAPTURE;

	/* FE0 drives both BE0 and BE1 playback; consumer FE1 listens to both BE0 and BE1. */
	mca_test_link_dpcm(env, 0, 0, 0, SNDRV_PCM_STREAM_PLAYBACK);
	mca_test_link_dpcm(env, 1, 1, 0, SNDRV_PCM_STREAM_CAPTURE);

	extra_dpcm[0].fe = env->fe_rtd[0];
	extra_dpcm[0].be = env->be_rtd[1];
	list_add_tail(&extra_dpcm[0].list_be,
		      &env->fe_rtd[0]->dpcm[SNDRV_PCM_STREAM_PLAYBACK].be_clients);
	list_add_tail(&extra_dpcm[0].list_fe,
		      &env->be_rtd[1]->dpcm[SNDRV_PCM_STREAM_PLAYBACK].fe_clients);

	extra_dpcm[1].fe = env->fe_rtd[1];
	extra_dpcm[1].be = env->be_rtd[1];
	list_add_tail(&extra_dpcm[1].list_be,
		      &env->fe_rtd[1]->dpcm[SNDRV_PCM_STREAM_CAPTURE].be_clients);
	list_add_tail(&extra_dpcm[1].list_fe,
		      &env->be_rtd[1]->dpcm[SNDRV_PCM_STREAM_CAPTURE].fe_clients);

	test->priv = &reset_calls;
	kunit_activate_static_stub(test, mca_fe_enable_clocks, mca_test_noop_enable_clocks);
	kunit_activate_static_stub(test, mca_fe_disable_clocks, mca_test_noop_disable_clocks);
	kunit_activate_static_stub(test, mca_fe_early_trigger_cl, mca_test_count_early_trigger);

	KUNIT_ASSERT_EQ(test,
			mca_test_fe_hw_params_sub(test, sense_fe_sub, &env->fe_dai[1],
						  48000, SNDRV_PCM_FORMAT_S16_LE),
			0);
	KUNIT_ASSERT_EQ(test, mca_fe_prepare(sense_fe_sub, &env->fe_dai[1]), 0);
	KUNIT_ASSERT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_EQ(test, sense->consumer_portmask, (int)(BIT(0) | BIT(1)));
	KUNIT_EXPECT_EQ(test, sense->consumer_syncgen_port, -1);
	sense->consumer_triggered = true;

	/* Activate on BE1 first, then start BE0: must stay on BE1 without glitching. */
	KUNIT_ASSERT_EQ(test, mca_be_startup(play_be1_sub, &env->be_dai[1]), 0);
	KUNIT_ASSERT_EQ(test, mca_be_prepare(play_be1_sub, &env->be_dai[1]), 0);
	KUNIT_EXPECT_FALSE(test, sense->consumer_parked);
	KUNIT_EXPECT_EQ(test, sense->consumer_syncgen_port, 1);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_MCLK_SEL),
			(u32)SYNCGEN_MCLK_BE_CLK(1));
	KUNIT_EXPECT_EQ(test, reset_calls, 1U);

	KUNIT_ASSERT_EQ(test, mca_be_startup(play_be0_sub, &env->be_dai[0]), 0);
	KUNIT_ASSERT_EQ(test, mca_be_prepare(play_be0_sub, &env->be_dai[0]), 0);
	KUNIT_EXPECT_EQ(test, sense->consumer_syncgen_port, 1);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_MCLK_SEL),
			(u32)SYNCGEN_MCLK_BE_CLK(1));
	KUNIT_EXPECT_EQ(test, reset_calls, 1U);

	/* Shut down BE1 while BE0 stays active: SYNCGEN must fail over to BE0. */
	mca_be_shutdown(play_be1_sub, &env->be_dai[1]);
	KUNIT_EXPECT_FALSE(test, sense->consumer_parked);
	KUNIT_EXPECT_TRUE(test, sense->consumer_hw_ready);
	KUNIT_EXPECT_EQ(test, sense->consumer_syncgen_port, 0);
	KUNIT_EXPECT_NOT_NULL(test, sense->pd_link);
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_MCLK_SEL),
			(u32)SYNCGEN_MCLK_BE_CLK(0));
	KUNIT_EXPECT_EQ(test, readl_relaxed(sense->base + REG_SYNCGEN_STATUS),
			(u32)SYNCGEN_STATUS_EN);
	KUNIT_EXPECT_EQ(test,
			readl_relaxed(sense->base + CLUSTER_RX_OFF + REG_SERDES_STATUS),
			(u32)SERDES_STATUS_EN);
	KUNIT_EXPECT_EQ(test, reset_calls, 2U);

	/* Shut down last active BE0: consumer must park cleanly. */
	mca_be_shutdown(play_be0_sub, &env->be_dai[0]);
	KUNIT_EXPECT_TRUE(test, sense->consumer_parked);
	KUNIT_EXPECT_EQ(test, sense->consumer_syncgen_port, -1);
	KUNIT_EXPECT_NULL(test, sense->pd_link);

	KUNIT_EXPECT_EQ(test, mca_fe_hw_free(sense_fe_sub, &env->fe_dai[1]), 0);
}

static struct kunit_case mca_capture_sync_cases[] = {
	KUNIT_CASE(mca_rx_delay_of_ports),
	KUNIT_CASE(mca_capture_lap_by_time),
	KUNIT_CASE(mca_capture_ranges_follow_the_dma),
	KUNIT_CASE(mca_capture_lap_syncs_everything),
	KUNIT_CASE(mca_crop_mask_negative_and_msb_test),
	KUNIT_CASE(mca_tdm_and_serdes_bounds_test),
	KUNIT_CASE(mca_fe_hw_params_min_bclk_ratio_test),
	KUNIT_CASE(mca_fe_prepare_empty_portmask_test),
	KUNIT_CASE(mca_be_prepare_concurrent_enable_race_test),
	KUNIT_CASE(mca_be_prepare_no_fe_test),
	KUNIT_CASE(mca_fe_hw_free_unprepared_no_mmio_test),
	KUNIT_CASE(mca_fe_set_fmt_error_preserves_clk_provider_test),
	KUNIT_CASE(mca_be_shutdown_without_fe_cleans_port_state_test),
	KUNIT_CASE(mca_capture_may_lap_overflow_test),
	KUNIT_CASE(mca_capture_ranges_bounds_test),
	KUNIT_CASE(mca_pointer_xrun_skips_capture_sync_test),
	KUNIT_CASE(mca_fe_hw_free_after_clk_provider_flip_test),
	KUNIT_CASE(mca_cluster_saved_kind_consumer_playback_test),
	KUNIT_CASE(mca_probe_pd_attach_preserves_defer_test),
	KUNIT_CASE(mca_probe_reset_failure_skips_rearm_test),
	KUNIT_CASE(mca_pm_ops_save_restore_all_sleep_phases_test),
	KUNIT_CASE(mca_pm_ops_restore_disables_before_config_test),
	KUNIT_CASE(mca_pm_ops_skips_runtime_suspended_test),
	KUNIT_CASE(mca_fe_hw_params_consumer_prepared_releases_syncgen_test),
	KUNIT_CASE(mca_fe_prepare_hw_free_port_mutex_serialization_test),
	KUNIT_CASE(mca_pm_ops_setup_state_saved_kind3_test),
	KUNIT_CASE(mca_consumer_idle_park_and_be_clock_activation_test),
	KUNIT_CASE(mca_consumer_park_on_fe_release_clocks_test),
	KUNIT_CASE(mca_base_pd_decoupled_from_asoc_rpm_test),
	KUNIT_CASE(mca_consumer_fmt_set_and_role_change_guard_test),
	KUNIT_CASE(mca_consumer_late_set_fmt_shutdown_releases_rpm_test),
	KUNIT_CASE(mca_consumer_multi_be_syncgen_failover_test),
#ifdef CONFIG_COMMON_CLK
	KUNIT_CASE(mca_consumer_be_prepare_rollback_on_activate_fail_test),
	KUNIT_CASE(mca_consumer_shutdown_failover_error_parks_remaining_test),
	KUNIT_CASE(mca_fe_hw_params_new_rate_test),
	KUNIT_CASE(mca_fe_hw_params_other_freed_test),
	KUNIT_CASE(mca_fe_hw_params_keeps_used_clocks_test),
	KUNIT_CASE(mca_fe_hw_params_consumer_clk_rate_syncgen_off_test),
#endif
	{}
};

static struct kunit_suite mca_capture_sync_suite = {
	.name = "apple-mca-capture-sync",
	.test_cases = mca_capture_sync_cases,
};
kunit_test_suite(mca_capture_sync_suite);
