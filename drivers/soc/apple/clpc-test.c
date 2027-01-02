// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for Apple SoC CLPC (included directly by clpc.c).
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>

static void apple_clpc_gpu_request_lifetime_test(struct kunit *test)
{
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	u64 updated, sequence;

	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_active(gpu, &updated, &sequence));
	KUNIT_EXPECT_EQ(test, sequence, 0ull);
	/* Provider and one consumer own independent references. */
	kref_get(&gpu->ref);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_active(gpu, &updated, &sequence));
	KUNIT_EXPECT_GT(test, updated, 0ull);
	KUNIT_EXPECT_EQ(test, sequence, 1ull);
	apple_clpc_gpu_put(gpu);
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_active(gpu, &updated, &sequence));
	KUNIT_EXPECT_EQ(test, sequence, 2ull);
	kref_put(&gpu->ref, apple_clpc_gpu_free);
}

static void apple_clpc_gpu_provider_removal_test(struct kunit *test)
{
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	u64 updated, sequence;

	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	kref_get(&gpu->ref);
	/* Provider removal must not leave a late consumer with freed storage. */
	kref_put(&gpu->ref, apple_clpc_gpu_free);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_active(gpu, &updated, &sequence));
	apple_clpc_gpu_set_active(gpu, false);
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_active(gpu, &updated, &sequence));
	apple_clpc_gpu_put(gpu);
}

struct apple_clpc_wake_test {
	struct delayed_work work;
	struct completion done;
};

static void apple_clpc_wake_complete(struct work_struct *work)
{
	struct apple_clpc_wake_test *wake =
		container_of(to_delayed_work(work), struct apple_clpc_wake_test, work);

	complete(&wake->done);
}

static void apple_clpc_gpu_cold_wake_test(struct kunit *test)
{
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	struct apple_clpc_wake_test wake;

	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	INIT_DELAYED_WORK_ONSTACK(&wake.work, apple_clpc_wake_complete);
	init_completion(&wake.done);
	gpu->wake = &wake.work;
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);
	/* Model provider withdrawal before its work storage is destroyed. */
	gpu->wake = NULL;
	cancel_delayed_work_sync(&wake.work);
	destroy_delayed_work_on_stack(&wake.work);
	apple_clpc_gpu_put(gpu);
}

static void apple_clpc_gpu_dense_test(struct kunit *test)
{
	unsigned int streak = 0, i;
	u64 last = 0, sequence = 0;

	/* Two submissions in each of four periods in a row: dense. */
	for (i = 0; i < APPLE_CLPC_GPU_DENSE_SAMPLES - 1; i++) {
		sequence += 2;
		KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_dense_step(&streak, &last,
								   sequence, 2, false));
	}
	sequence += 2;
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_dense_step(&streak, &last,
							  sequence, 2, false));
	/* A quieter period, as every frame of a 60 Hz load has, ends it. */
	sequence += 1;
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_dense_step(&streak, &last,
							   sequence, 2, false));
	KUNIT_EXPECT_EQ(test, streak, 0u);
	/* A late sample counts more than one period: it ends a streak too. */
	for (i = 0; i < APPLE_CLPC_GPU_DENSE_SAMPLES; i++) {
		sequence += 4;
		apple_clpc_gpu_dense_step(&streak, &last, sequence, 2, false);
	}
	KUNIT_EXPECT_EQ(test, streak, APPLE_CLPC_GPU_DENSE_SAMPLES);
	sequence += 40;
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_dense_step(&streak, &last,
							   sequence, 2, true));
	/* No threshold: never dense. */
	streak = APPLE_CLPC_GPU_DENSE_SAMPLES;
	sequence += 10;
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_dense_step(&streak, &last,
							   sequence, 0, false));
}

/* T8132: the GPU driver's reported work, not GFX power, gets the M5/F3 floor. */
static void apple_clpc_t8132_gpu_input_test(struct kunit *test)
{
	struct apple_clpc_hw power_state = apple_clpc_hw_t8132;
	unsigned int demand[APPLE_CLPC_RAILS] = {};
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);

	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t8132.gpu_demand);
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t8132.gpu_input);
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t8132.idle_on_time);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.sustain, 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.map[APPLE_CLPC_DCS][0], 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.map[APPLE_CLPC_DCS][1], 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.map[APPLE_CLPC_DCS][2], 4u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.map[APPLE_CLPC_DCS][3], 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.map[APPLE_CLPC_SOC][0], 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.map[APPLE_CLPC_SOC][1], 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.map[APPLE_CLPC_SOC][2], 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.map[APPLE_CLPC_SOC][3], 3u);

	/* No input, or no work reported: no GPU floor. */
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_input_demand(&apple_clpc_hw_t8132,
							     NULL, demand));
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_input_demand(&apple_clpc_hw_t8132,
							     gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 0u);

	/* Work in flight: DCS 5 and fabric 3. */
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&apple_clpc_hw_t8132,
							    gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);

	/* A table that follows GFX power ignores the input. */
	power_state.gpu_demand = true;
	memset(demand, 0, sizeof(demand));
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_input_demand(&power_state, gpu,
							     demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 0u);

	/* Drained: nothing more is asked; the vote's hold releases it. */
	apple_clpc_gpu_set_active(gpu, false);
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_input_demand(&apple_clpc_hw_t8132,
							     gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 0u);
	apple_clpc_gpu_put(gpu);
}

static void apple_clpc_t6041_policy_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	struct apple_clpc_cluster cl = {};
	unsigned int demand[APPLE_CLPC_RAILS] = {};
	struct apple_clpc_ane ane = {};
	bool running;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	spin_lock_init(&ane.lock);

	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.sustain, 3u);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t6041.gpu_demand);
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t6041.gpu_input);
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t6041.idle_on_time);
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t6040.idle_on_time);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.low_power_khz, 2808000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.low_power_mw, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6040.low_power_khz, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.map[APPLE_CLPC_DCS][0], 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.map[APPLE_CLPC_DCS][1], 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.map[APPLE_CLPC_DCS][2], 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.map[APPLE_CLPC_DCS][3], 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.map[APPLE_CLPC_SOC][0], 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.map[APPLE_CLPC_SOC][1], 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.map[APPLE_CLPC_SOC][2], 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.map[APPLE_CLPC_SOC][3], 3u);

	clpc->hw = &apple_clpc_hw_t6041;
	clpc->ane = &ane;
	clpc->ane_states[APPLE_CLPC_DCS] = clpc->hw->ane[APPLE_CLPC_DCS];
	clpc->ane_states[APPLE_CLPC_SOC] = clpc->hw->ane[APPLE_CLPC_SOC];

	/* Brief low-clocked bursts (< 3 consecutive busy samples) stay suppressed. */
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, cl.streak, 1u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, cl.streak, 2u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);

	/* One quiet sample resets the streak. */
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT - 1, 40);
	KUNIT_EXPECT_EQ(test, cl.streak, 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);

	/* Three consecutive busy samples step across the quartile ladder. */
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, 20);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, 20);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, 20);
	KUNIT_EXPECT_EQ(test, cl.streak, 3u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);

	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);
	KUNIT_EXPECT_FALSE(test, cl.full_hold);

	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 2u);
	KUNIT_EXPECT_FALSE(test, cl.full_hold);

	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 3u);
	KUNIT_EXPECT_TRUE(test, cl.full_hold);

	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT - 1, 80);
	KUNIT_EXPECT_EQ(test, cl.streak, 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);

	apple_clpc_ane_set_active(&ane, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);

	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&apple_clpc_hw_t6041,
							    gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);
	apple_clpc_gpu_put(gpu);
}

static const struct apple_clpc_hw apple_clpc_hw_t8152;
static const struct apple_clpc_hw apple_clpc_hw_t6050;

static void apple_clpc_ane_demand_hold_test(struct kunit *test)
{
	struct apple_clpc_ane ane = {};
	struct apple_clpc_vote vote = {};
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	unsigned int demand[APPLE_CLPC_RAILS] = {};
	unsigned long now = 100, hold = msecs_to_jiffies(APPLE_CLPC_HOLD_MS);
	bool running;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	spin_lock_init(&ane.lock);
	clpc->ane = &ane;
	clpc->hw = &apple_clpc_hw_t8140;
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t8140.idle_on_time);
	clpc->ane_states[APPLE_CLPC_DCS] = clpc->hw->ane[APPLE_CLPC_DCS];
	clpc->ane_states[APPLE_CLPC_SOC] = clpc->hw->ane[APPLE_CLPC_SOC];
	KUNIT_EXPECT_FALSE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	apple_clpc_ane_set_active(&ane, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 4u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, demand[APPLE_CLPC_DCS], now, true), 4u);
	/* Demand continues across samples, without another publication. */
	now += hold;
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, demand[APPLE_CLPC_DCS], now, true), 4u);
	apple_clpc_ane_set_active(&ane, false);
	memset(demand, 0, sizeof(demand));
	KUNIT_EXPECT_FALSE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, demand[APPLE_CLPC_DCS],
					      now + hold - 1, false), 4u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, demand[APPLE_CLPC_DCS],
					      now + hold, false), 0u);
	/* A request completing before the worker runs still earns the hold. */
	apple_clpc_ane_set_active(&ane, true);
	apple_clpc_ane_set_active(&ane, false);
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 4u);
	KUNIT_EXPECT_FALSE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_GT(test, ane.updated_ns, 0ull);
	KUNIT_EXPECT_EQ(test, ane.sequence, 4ull);
	/*
	 * T8132 holds its top qualified DCS and fabric states for the ANE; its
	 * cluster floor comes from the device tree only.
	 */
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.ane[APPLE_CLPC_DCS], 5);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.ane[APPLE_CLPC_SOC], 3);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8132.ane_cluster_khz, 0u);
	KUNIT_EXPECT_NULL(test, apple_clpc_hw_t8132.ane_cluster_machine);
	/* T6040 holds its top qualified DCS and fabric states for the ANE. */
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6040.ane[APPLE_CLPC_DCS], 5);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6040.ane[APPLE_CLPC_SOC], 2);
	/* T8142 holds DCS 7 and fabric 3 while ANE work is in flight. */
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.ane[APPLE_CLPC_DCS], 7);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.ane[APPLE_CLPC_SOC], 3);
	clpc->hw = &apple_clpc_hw_t8142;
	clpc->ane_states[APPLE_CLPC_DCS] = clpc->hw->ane[APPLE_CLPC_DCS];
	clpc->ane_states[APPLE_CLPC_SOC] = clpc->hw->ane[APPLE_CLPC_SOC];
	memset(demand, 0, sizeof(demand));
	apple_clpc_ane_set_active(&ane, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 7u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);
	apple_clpc_ane_set_active(&ane, false);
	/* T6050 holds DCS 6 and fabric 2 while ANE work is in flight. */
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6050.ane[APPLE_CLPC_DCS], 6);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6050.ane[APPLE_CLPC_SOC], 2);
	clpc->hw = &apple_clpc_hw_t6050;
	clpc->ane_states[APPLE_CLPC_DCS] = clpc->hw->ane[APPLE_CLPC_DCS];
	clpc->ane_states[APPLE_CLPC_SOC] = clpc->hw->ane[APPLE_CLPC_SOC];
	memset(demand, 0, sizeof(demand));
	apple_clpc_ane_set_active(&ane, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 2u);
	apple_clpc_ane_set_active(&ane, false);
	memset(demand, 0, sizeof(demand));
	KUNIT_EXPECT_FALSE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	/* T8152 holds DCS 7 and fabric 4 while ANE work is in flight. */
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t8152.idle_on_time);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8152.sustain, 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8152.ane[APPLE_CLPC_DCS], 7);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8152.ane[APPLE_CLPC_SOC], 4);
	clpc->hw = &apple_clpc_hw_t8152;
	clpc->ane_states[APPLE_CLPC_DCS] = clpc->hw->ane[APPLE_CLPC_DCS];
	clpc->ane_states[APPLE_CLPC_SOC] = clpc->hw->ane[APPLE_CLPC_SOC];
	memset(demand, 0, sizeof(demand));
	apple_clpc_ane_set_active(&ane, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 7u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 4u);
	apple_clpc_ane_set_active(&ane, false);
	memset(demand, 0, sizeof(demand));
	KUNIT_EXPECT_FALSE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
}

static void apple_clpc_ane_cluster_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	unsigned long now = 1000;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	mutex_init(&clpc->qos_lock);
	/* No CPU for the cluster: the floor is never requested. */
	clpc->ane_cpu = -ENODEV;
	clpc->ane_cluster_khz = apple_clpc_hw_t6040.ane_cluster_khz;
	apple_clpc_ane_cluster(clpc, true, now);
	KUNIT_EXPECT_FALSE(test, freq_qos_request_active(&clpc->ane_qos));
	KUNIT_EXPECT_EQ(test, clpc->ane_qos_khz, 0u);
	/* The hold runs from the last active sample. */
	KUNIT_EXPECT_TRUE(test, time_before(now, clpc->ane_until));
	KUNIT_EXPECT_FALSE(test, time_before(now + msecs_to_jiffies(APPLE_CLPC_HOLD_MS),
					     clpc->ane_until));
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6040.ane_cluster, 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.ane_cluster, 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.ane_cluster_khz, 4176000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8140.ane_cluster_khz, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8152.ane_cluster_khz, 0u);
}

static void apple_clpc_ane_states_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_ane ane = {};
	unsigned int demand[APPLE_CLPC_RAILS] = { 5, 2 };
	int states[APPLE_CLPC_RAILS] = { 4, 3 };
	bool running;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	clpc->hw = &apple_clpc_hw_t8140;
	clpc->ane = &ane;
	spin_lock_init(&ane.lock);
	apple_clpc_ane_states_set(clpc, states);
	apple_clpc_ane_set_active(&ane, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	/* ANE cannot lower a concurrent CPU/GPU request. */
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);
	states[APPLE_CLPC_DCS] = -1;
	states[APPLE_CLPC_SOC] = 100;
	apple_clpc_ane_states_set(clpc, states);
	KUNIT_EXPECT_EQ(test, clpc->ane_states[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, clpc->ane_states[APPLE_CLPC_SOC], 3u);

	/* gpu_max raises the debugfs rail ceiling above map/gpu on T6050. */
	clpc->hw = &apple_clpc_hw_t6050;
	states[APPLE_CLPC_DCS] = 6;
	states[APPLE_CLPC_SOC] = 3;
	apple_clpc_ane_states_set(clpc, states);
	KUNIT_EXPECT_EQ(test, clpc->ane_states[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, clpc->ane_states[APPLE_CLPC_SOC], 3u);
	states[APPLE_CLPC_DCS] = 100;
	states[APPLE_CLPC_SOC] = 100;
	apple_clpc_ane_states_set(clpc, states);
	KUNIT_EXPECT_EQ(test, clpc->ane_states[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, clpc->ane_states[APPLE_CLPC_SOC], 3u);

	/* Board DT apple,cpu-busy-floor overrides also extend the ceiling. */
	clpc->cpu_top[APPLE_CLPC_DCS] = 7;
	clpc->cpu_top[APPLE_CLPC_SOC] = 4;
	clpc->cpu_top_set = true;
	apple_clpc_ane_states_set(clpc, states);
	KUNIT_EXPECT_EQ(test, clpc->ane_states[APPLE_CLPC_DCS], 7u);
	KUNIT_EXPECT_EQ(test, clpc->ane_states[APPLE_CLPC_SOC], 4u);
}

static void apple_clpc_ane_no_provider_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_ane *ane = NULL;
	unsigned int demand[APPLE_CLPC_RAILS] = {};
	struct device dev = {};
	bool running;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_ane_get(&dev, &ane), 0);
	KUNIT_EXPECT_PTR_EQ(test, ane, NULL);
	apple_clpc_ane_set_active(ane, true);
	apple_clpc_ane_set_active(ane, false);
	apple_clpc_ane_put(ane);
	KUNIT_EXPECT_FALSE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 0u);
}

static void apple_clpc_ane_wake_removal_test(struct kunit *test)
{
	struct apple_clpc_ane *ane = kzalloc_obj(*ane);
	struct apple_clpc_wake_test wake;

	KUNIT_ASSERT_NOT_NULL(test, ane);
	kref_init(&ane->ref);
	spin_lock_init(&ane->lock);
	INIT_DELAYED_WORK_ONSTACK(&wake.work, apple_clpc_wake_complete);
	init_completion(&wake.done);
	ane->wake = &wake.work;
	kref_get(&ane->ref);
	apple_clpc_ane_set_active(ane, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);
	/* Actual removal ordering: detach, drain, drop the provider reference. */
	apple_clpc_ane_detach(ane);
	cancel_delayed_work_sync(&wake.work);
	apple_clpc_ane_owner_put(ane);
	reinit_completion(&wake.done);
	apple_clpc_ane_set_active(ane, false);
	apple_clpc_ane_set_active(ane, true);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&wake.work));
	KUNIT_EXPECT_FALSE(test, completion_done(&wake.done));
	apple_clpc_ane_put(ane);
	destroy_delayed_work_on_stack(&wake.work);
}

static void apple_clpc_cpu_busy_floor_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	clpc->hw = &apple_clpc_hw_t6050;

	/* Without the board override, the top quarter uses the SoC map. */
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_state(clpc, APPLE_CLPC_DCS, 3), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_state(clpc, APPLE_CLPC_SOC, 3), 2u);

	/* With the override active outside low-power, only the top quarter changes. */
	clpc->cpu_top[APPLE_CLPC_DCS] = 6;
	clpc->cpu_top[APPLE_CLPC_SOC] = 3;
	clpc->cpu_top_set = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_state(clpc, APPLE_CLPC_DCS, 2), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_state(clpc, APPLE_CLPC_SOC, 2), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_state(clpc, APPLE_CLPC_DCS, 3), 6u);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_state(clpc, APPLE_CLPC_SOC, 3), 3u);

	/* Under the low-power platform profile, fall back to the SoC map. */
	WRITE_ONCE(clpc->low_power, true);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_state(clpc, APPLE_CLPC_DCS, 3), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_state(clpc, APPLE_CLPC_SOC, 3), 2u);
}

static void apple_clpc_low_power_roundup_test(struct kunit *test)
{
	/* M4 Pro P-cluster OPPs around the 2808 MHz ADT ceiling (J616s). */
	struct cpufreq_frequency_table p_table[] = {
		{ .frequency = 2592000 },
		{ .frequency = 2868000 },
		{ .frequency = 3132000 },
		{ .frequency = 4512000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table e_table[] = {
		{ .frequency = 1020000 },
		{ .frequency = 2592000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	/* T8103 (J313) E and P cluster OPPs around the 1950 MHz ADT ceiling. */
	struct cpufreq_frequency_table t8103_e_table[] = {
		{ .frequency = 600000 },
		{ .frequency = 1704000 },
		{ .frequency = 2064000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table t8103_p_table[] = {
		{ .frequency = 600000 },
		{ .frequency = 1728000 },
		{ .frequency = 1956000 },
		{ .frequency = 2184000 },
		{ .frequency = 3204000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	/* T8112 (J473/J413) E and P cluster OPPs around the 1960 MHz ADT ceiling. */
	struct cpufreq_frequency_table t8112_e_table[] = {
		{ .frequency = 600000 },
		{ .frequency = 1752000 },
		{ .frequency = 2004000 },
		{ .frequency = 2424000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table t8112_p_table[] = {
		{ .frequency = 660000 },
		{ .frequency = 1704000 },
		{ .frequency = 1968000 },
		{ .frequency = 3204000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_policy p_pol = {
		.freq_table = p_table,
		.cpuinfo = { .min_freq = 2592000, .max_freq = 4512000 },
	};
	struct cpufreq_policy e_pol = {
		.freq_table = e_table,
		.cpuinfo = { .min_freq = 1020000, .max_freq = 2592000 },
	};
	struct cpufreq_policy t8103_e_pol = {
		.freq_table = t8103_e_table,
		.cpuinfo = { .min_freq = 600000, .max_freq = 2064000 },
	};
	struct cpufreq_policy t8103_p_pol = {
		.freq_table = t8103_p_table,
		.cpuinfo = { .min_freq = 600000, .max_freq = 3204000 },
	};
	struct cpufreq_policy t8112_e_pol = {
		.freq_table = t8112_e_table,
		.cpuinfo = { .min_freq = 600000, .max_freq = 2424000 },
	};
	struct cpufreq_policy t8112_p_pol = {
		.freq_table = t8112_p_table,
		.cpuinfo = { .min_freq = 660000, .max_freq = 3204000 },
	};
	struct cpufreq_policy no_table_pol = {
		.freq_table = NULL,
		.cpuinfo = { .min_freq = 660000, .max_freq = 3204000 },
	};

	/* Explicit ceiling rounds UP to the first OPP >= 2808 MHz (2868 MHz). */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&p_pol, 2808000),
			2868000u);
	/* Slower cluster below 2808 MHz stays at its max (2592 MHz). */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&e_pol, 2808000),
			2592000u);
	/* T8103 1950 MHz ADT ceiling rounds up to 2064 MHz (E) and 1956 MHz (P). */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&t8103_e_pol, 1950000),
			2064000u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&t8103_p_pol, 1950000),
			1956000u);
	/* T8112 1960 MHz ADT ceiling rounds up to 2004 MHz (E) and 1968 MHz (P). */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&t8112_e_pol, 1960000),
			2004000u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&t8112_p_pol, 1960000),
			1968000u);
	/* Missing machine ceiling (0) must not invent a fallback cap. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&t8112_p_pol, 0),
			3204000u);
	/* NULL freq_table must not dereference NULL; stays at policy max. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&no_table_pol, 1960000),
			3204000u);
}

/*
 * The low-power GPU cap: none outside the power-limited profile; from the
 * target, a step down per reading above it while the GPU is active, to a
 * quarter of the target; an idle GPU or one at its lowest cap leaves the
 * step to the CPU clusters; steps up return to the target.
 */
static void apple_clpc_gpu_cap_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kunit_kzalloc(test, sizeof(*gpu), GFP_KERNEL);
	struct device_node smc_np = {};
	unsigned int i, max_level = 0;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	clpc->gpu = gpu;
	clpc->low_power_khz = 2220000;
	clpc->low_power_mw = 5000;

	/* No SMC to read: no cap, the step stays the CPU's. */
	clpc->low_power = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, -1), -1);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, &max_level), 0u);
	KUNIT_EXPECT_EQ(test, max_level, (unsigned int)APPLE_CLPC_GPU_CAP_MAX_LEVEL);

	/* Without an SMC, an opted-in board holds open-loop level 1. */
	clpc->gpu_power_cap = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, -1), -1);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, &max_level), 1u);
	clpc->gpu_power_cap = false;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, 0), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 0u);

	clpc->smc_np = &smc_np;
	/* Without apple,low-power-gpu-cap the steps stay the CPU's. */
	gpu->active = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, -1), -1);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 0u);
	KUNIT_EXPECT_EQ(test, gpu->cap_level, 0u);
	gpu->active = false;

	clpc->gpu_power_cap = true;
	/* With an SMC but no power target, hold open-loop level 1 until low power ends. */
	clpc->low_power_mw = 0;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, -1), -1);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 1u);
	clpc->low_power = false;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, 0), 0);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 0u);
	clpc->low_power = true;
	clpc->low_power_mw = 5000;

	/* An idle GPU keeps the cap at the target and leaves the step. */
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, -1), -1);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 5000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 0u);

	gpu->active = true;
	for (i = 1; i <= 6; i++) {
		KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, -1), 0);
		KUNIT_EXPECT_EQ(test, gpu->cap_mw, 5000u - i * 625u);
		KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), i);
	}
	/* At a quarter of the target the step goes to the CPU clusters. */
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, -1), -1);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 1250u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 6u);
	/* A step up or no step leaves the cap to apple_clpc_gpu_cap_up(). */
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, 1), 1);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, 0), 0);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 1250u);
	KUNIT_EXPECT_EQ(test, gpu->cap_level, 6u);
	for (i = 1; i <= 6; i++) {
		apple_clpc_gpu_cap_up(clpc);
		KUNIT_EXPECT_EQ(test, gpu->cap_mw, 1250u + i * 625u);
		KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 6u - i);
	}
	apple_clpc_gpu_cap_up(clpc);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 5000u);
	KUNIT_EXPECT_EQ(test, gpu->cap_level, 0u);

	/* Leaving the low-power profile drops the cap. */
	clpc->low_power = false;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, 0), 0);
	KUNIT_EXPECT_EQ(test, gpu->cap_mw, 0u);
	KUNIT_EXPECT_EQ(test, gpu->cap_level, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(NULL), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(NULL, NULL), 0u);
	clpc->smc_np = NULL;
}

static void apple_clpc_thermal_gpu_cap_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kunit_kzalloc(test, sizeof(*gpu), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	clpc->gpu = gpu;
	clpc->hw = &apple_clpc_hw_t6050;
	clpc->low_power_mw = 30000;
	clpc->low_power_gpu_cap_mw = 7500;
	apple_clpc_publish_gpu_cap(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 7500u);

	/* The package budget doubled, but the emergency cap must not. */
	clpc->thermal_held = true;
	apple_clpc_publish_gpu_cap(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 3750u);
	clpc->adapter_gpu_cap_mw = 3000;
	apple_clpc_publish_gpu_cap(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 3000u);
	clpc->adapter_gpu_cap_mw = 0;
	clpc->thermal_held = false;
	apple_clpc_publish_gpu_cap(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 7500u);

	/* A lower target and the no-target fallback still apply. */
	clpc->thermal_held = true;
	clpc->low_power_mw = 9000;
	apple_clpc_publish_gpu_cap(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 2250u);
	clpc->low_power_mw = 0;
	apple_clpc_publish_gpu_cap(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 2000u);
}

static void apple_clpc_profile_choices_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	unsigned long choices = 0;
	const unsigned long low = BIT(PLATFORM_PROFILE_LOW_POWER);
	const unsigned long balanced = BIT(PLATFORM_PROFILE_BALANCED);
	const unsigned long high = BIT(PLATFORM_PROFILE_PERFORMANCE);

	KUNIT_ASSERT_NOT_NULL(test, clpc);

	/* A CPU ceiling works without an SMC and still advertises performance. */
	clpc->low_power_khz = 1960000;
	KUNIT_ASSERT_EQ(test, apple_clpc_profile_probe(clpc, &choices), 0);
	KUNIT_EXPECT_EQ(test, choices, low | balanced | high);

	/* An SMC may support High Power with or without a CPU ceiling. */
	clpc->high_power = true;
	choices = 0;
	KUNIT_ASSERT_EQ(test, apple_clpc_profile_probe(clpc, &choices), 0);
	KUNIT_EXPECT_EQ(test, choices, low | balanced | high);

	/* The apple-smc handler leaves the CPU budget to userspace. */
	clpc->low_power_khz = 0;
	choices = 0;
	KUNIT_ASSERT_EQ(test, apple_clpc_profile_probe(clpc, &choices), 0);
	KUNIT_EXPECT_EQ(test, choices, low | balanced | high);
}

struct apple_clpc_work_probe {
	struct apple_clpc clpc;
	atomic_t work_runs;
	atomic_t idle_runs;
	atomic_t slow_runs;
};

static void apple_clpc_test_work_run(struct work_struct *work)
{
	struct apple_clpc *clpc =
		container_of(to_delayed_work(work), struct apple_clpc, work);
	struct apple_clpc_work_probe *probe =
		container_of(clpc, struct apple_clpc_work_probe, clpc);

	atomic_inc(&probe->work_runs);
}

static void apple_clpc_test_idle_work_run(struct work_struct *work)
{
	struct apple_clpc *clpc =
		container_of(to_delayed_work(work), struct apple_clpc, idle_work);
	struct apple_clpc_work_probe *probe =
		container_of(clpc, struct apple_clpc_work_probe, clpc);

	atomic_inc(&probe->idle_runs);
}

static void apple_clpc_test_slow_work_run(struct work_struct *work)
{
	struct apple_clpc *clpc =
		container_of(to_delayed_work(work), struct apple_clpc, slow_work);
	struct apple_clpc_work_probe *probe =
		container_of(clpc, struct apple_clpc_work_probe, clpc);

	atomic_inc(&probe->slow_runs);
}

static void apple_clpc_profile_ops_test(struct kunit *test)
{
	struct apple_clpc_work_probe *probe = kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	struct apple_clpc *clpc;
	struct device_node smc_np = {};
	struct device dev = {};
	enum platform_profile_option prof = PLATFORM_PROFILE_BALANCED;

	KUNIT_ASSERT_NOT_NULL(test, probe);
	clpc = &probe->clpc;
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	clpc->hw = &apple_clpc_hw_generic;
	clpc->low_power_khz = 1960000;
	clpc->has_pmc = false;
	clpc->stopped = true;
	clpc->profile = PLATFORM_PROFILE_BALANCED;
	dev_set_drvdata(&dev, clpc);

	/* Standalone generic table carries no hardcoded ceiling or power cap. */
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_generic.low_power_khz, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_generic.low_power_mw, 0u);

	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_LOW_POWER), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_get(&dev, &prof), 0);
	KUNIT_EXPECT_EQ(test, prof, PLATFORM_PROFILE_LOW_POWER);
	KUNIT_EXPECT_TRUE(test, clpc->low_power);

	/* Static standalone ceiling (low_power_mw == 0) must not queue periodic work. */
	WRITE_ONCE(clpc->stopped, false);
	apple_clpc_queue(clpc, true);
	flush_delayed_work(&clpc->work);
	flush_delayed_work(&clpc->idle_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->idle_runs), 0);

	/* A power target without an SMC to read keeps the static ceiling: no polling. */
	clpc->low_power_mw = 15000;
	apple_clpc_queue(clpc, true);
	flush_delayed_work(&clpc->work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 0);

	/* With the SMC as well, standalone low-power schedules 100 ms polling. */
	clpc->smc_np = &smc_np;
	apple_clpc_queue(clpc, true);
	flush_delayed_work(&clpc->work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 1);
	WRITE_ONCE(clpc->stopped, true);
	cancel_delayed_work_sync(&clpc->work);
	cancel_delayed_work_sync(&clpc->idle_work);
	clpc->smc_np = NULL;
	clpc->low_power_mw = 0;

	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_PERFORMANCE), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_get(&dev, &prof), 0);
	KUNIT_EXPECT_EQ(test, prof, PLATFORM_PROFILE_PERFORMANCE);
	KUNIT_EXPECT_FALSE(test, clpc->low_power);

	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_BALANCED), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_get(&dev, &prof), 0);
	KUNIT_EXPECT_EQ(test, prof, PLATFORM_PROFILE_BALANCED);
	KUNIT_EXPECT_FALSE(test, clpc->low_power);

	free_cpumask_var(clpc->covered);
}

static void apple_clpc_t8142_policy_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	unsigned int demand[APPLE_CLPC_RAILS] = {};
	struct apple_clpc_ane ane = {};
	bool running;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	spin_lock_init(&ane.lock);

	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.sustain, 3u);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t8142.gpu_demand);
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t8142.gpu_input);
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t8142.idle_on_time);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.low_power_khz, 2220000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.map[APPLE_CLPC_DCS][0], 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.map[APPLE_CLPC_DCS][1], 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.map[APPLE_CLPC_DCS][2], 6u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.map[APPLE_CLPC_DCS][3], 7u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.map[APPLE_CLPC_SOC][0], 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.map[APPLE_CLPC_SOC][1], 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.map[APPLE_CLPC_SOC][2], 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t8142.map[APPLE_CLPC_SOC][3], 4u);

	clpc->hw = &apple_clpc_hw_t8142;
	clpc->ane = &ane;
	clpc->ane_states[APPLE_CLPC_DCS] = clpc->hw->ane[APPLE_CLPC_DCS];
	clpc->ane_states[APPLE_CLPC_SOC] = clpc->hw->ane[APPLE_CLPC_SOC];

	apple_clpc_ane_set_active(&ane, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_ane_input_demand(clpc, demand, &running));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 7u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);

	memset(demand, 0, sizeof(demand));
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&apple_clpc_hw_t8142,
							    gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 7u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 4u);
	apple_clpc_gpu_put(gpu);
}

struct apple_clpc_cpg_test_state {
	u64 regs[2];
	unsigned int reads;
	unsigned int writes;
	int floor_ret;
	u32 last_floor;
	unsigned int floor_calls;
};

static struct apple_clpc_cpg_test_state *apple_clpc_cpg_test_ctx;

static int apple_clpc_cpg_fake_floor_update(struct apple_clpc *clpc, u32 floor)
{
	struct apple_clpc_cpg_test_state *st = apple_clpc_cpg_test_ctx;

	st->floor_calls++;
	st->last_floor = floor;
	return st->floor_ret;
}

static u64 apple_clpc_cpg_fake_readq(void __iomem *reg)
{
	struct apple_clpc_cpg_test_state *st = apple_clpc_cpg_test_ctx;

	st->reads++;
	return *(u64 *)(__force void *)reg;
}

static void apple_clpc_cpg_fake_writeq(u64 val, void __iomem *reg)
{
	struct apple_clpc_cpg_test_state *st = apple_clpc_cpg_test_ctx;

	st->writes++;
	*(u64 *)(__force void *)reg = val;
}

static void apple_clpc_cpg_test_ctx_clear(void *unused)
{
	apple_clpc_cpg_test_ctx = NULL;
}

static struct apple_clpc *
apple_clpc_cpg_test_init(struct kunit *test, struct apple_clpc_cpg_test_state *st,
			 unsigned int nr_regs, bool stub_floor)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	apple_clpc_cpg_test_ctx = st;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_clpc_cpg_test_ctx_clear, NULL),
			0);
	kunit_activate_static_stub(test, apple_clpc_cpg_readq,
				   apple_clpc_cpg_fake_readq);
	kunit_activate_static_stub(test, apple_clpc_cpg_writeq,
				   apple_clpc_cpg_fake_writeq);
	if (stub_floor)
		kunit_activate_static_stub(test, apple_clpc_floor_update,
					   apple_clpc_cpg_fake_floor_update);
	clpc->nr_cpg_regs = nr_regs;
	for (i = 0; i < nr_regs; i++)
		clpc->cpg_regs[i] = (__force void __iomem *)&st->regs[i];
	return clpc;
}

static void apple_clpc_cpg_keepalive_transitions_test(struct kunit *test)
{
	struct apple_clpc_cpg_test_state st = {
		.regs = { 0x056000fcULL, 0x056000fcULL },
	};
	struct apple_clpc *clpc = apple_clpc_cpg_test_init(test, &st, 2, false);

	/* Boot init: hardware already has BIT(0)=0 -> reads both, writes 0. */
	apple_clpc_cpg_keepalive_set(clpc, false, true);
	KUNIT_EXPECT_EQ(test, st.reads, 2U);
	KUNIT_EXPECT_EQ(test, st.writes, 0U);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_active);
	KUNIT_EXPECT_TRUE(test, clpc->cpg_keepalive_synced);
	KUNIT_EXPECT_EQ(test, clpc->cpg_keepalive_transitions, 0ULL);

	/* dcs == 0 while already synced inactive -> idempotent no-op. */
	apple_clpc_cpg_keepalive_sync(clpc, 0);
	KUNIT_EXPECT_EQ(test, st.reads, 2U);
	KUNIT_EXPECT_EQ(test, st.writes, 0U);

	/* dcs 0 -> 1 asserts BIT(0) on both clusters, preserving [63:1]. */
	apple_clpc_cpg_keepalive_sync(clpc, 1);
	KUNIT_EXPECT_EQ(test, st.reads, 4U);
	KUNIT_EXPECT_EQ(test, st.writes, 2U);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x056000fdULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x056000fdULL);
	KUNIT_EXPECT_TRUE(test, clpc->cpg_keepalive_active);
	KUNIT_EXPECT_EQ(test, clpc->cpg_keepalive_transitions, 1ULL);

	/* dcs 1 -> 5 -> 5 stays active with zero MMIO accesses. */
	apple_clpc_cpg_keepalive_sync(clpc, 5);
	apple_clpc_cpg_keepalive_sync(clpc, 5);
	KUNIT_EXPECT_EQ(test, st.reads, 4U);
	KUNIT_EXPECT_EQ(test, st.writes, 2U);
	KUNIT_EXPECT_EQ(test, clpc->cpg_keepalive_transitions, 1ULL);

	/* Simulate hardware upper status bits changing while active. */
	st.regs[0] = 0x078000fdULL;
	st.regs[1] = 0x078000fdULL;

	/* dcs 5 -> 0 clears BIT(0) while preserving live upper [63:1]. */
	apple_clpc_cpg_keepalive_sync(clpc, 0);
	KUNIT_EXPECT_EQ(test, st.reads, 6U);
	KUNIT_EXPECT_EQ(test, st.writes, 4U);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x078000fcULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x078000fcULL);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_active);
	KUNIT_EXPECT_EQ(test, clpc->cpg_keepalive_transitions, 2ULL);

	/* Re-asserting under dcs=5 restores BIT(0) on the updated upper bits. */
	apple_clpc_cpg_keepalive_sync(clpc, 5);
	KUNIT_EXPECT_EQ(test, st.reads, 8U);
	KUNIT_EXPECT_EQ(test, st.writes, 6U);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x078000fdULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x078000fdULL);
	KUNIT_EXPECT_TRUE(test, clpc->cpg_keepalive_active);
	KUNIT_EXPECT_EQ(test, clpc->cpg_keepalive_transitions, 3ULL);
}

static void apple_clpc_cpg_keepalive_suspend_resume_test(struct kunit *test)
{
	struct apple_clpc_cpg_test_state st = {
		.regs = { 0x056000fcULL, 0x056000fcULL },
	};
	struct apple_clpc *clpc = apple_clpc_cpg_test_init(test, &st, 2, false);

	/* Active load sets BIT(0) = 1. */
	apple_clpc_cpg_keepalive_sync(clpc, 5);
	KUNIT_EXPECT_EQ(test, st.regs[0] & APPLE_CLPC_CPG_PERF_BIT, 1ULL);
	KUNIT_EXPECT_EQ(test, st.regs[1] & APPLE_CLPC_CPG_PERF_BIT, 1ULL);

	/* Suspend/halt clears BIT(0) = 0 and invalidates shadow. */
	apple_clpc_cpg_keepalive_set(clpc, false, true);
	clpc->cpg_keepalive_synced = false;
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x056000fcULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x056000fcULL);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_active);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_synced);

	/* Simulate S2R resume where hardware comes back with stale BIT(0)=1. */
	st.regs[0] = 0x056000fdULL;
	st.regs[1] = 0x056000fdULL;
	clpc->cpg_keepalive_synced = false;
	apple_clpc_cpg_keepalive_set(clpc, false, true);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x056000fcULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x056000fcULL);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_active);
	KUNIT_EXPECT_TRUE(test, clpc->cpg_keepalive_synced);

	/* Post-resume load cleanly re-asserts BIT(0)=1. */
	apple_clpc_cpg_keepalive_sync(clpc, 2);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x056000fdULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x056000fdULL);
	KUNIT_EXPECT_TRUE(test, clpc->cpg_keepalive_active);
}

static void apple_clpc_cpg_keepalive_absent_test(struct kunit *test)
{
	struct apple_clpc_cpg_test_state st = {};
	struct apple_clpc *clpc = apple_clpc_cpg_test_init(test, &st, 0, false);

	/* Absent DT property (nr_cpg_regs == 0): 100% no-op everywhere. */
	apple_clpc_cpg_keepalive_set(clpc, false, true);
	apple_clpc_cpg_keepalive_sync(clpc, 0);
	apple_clpc_cpg_keepalive_sync(clpc, 1);
	apple_clpc_cpg_keepalive_sync(clpc, 5);
	apple_clpc_cpg_keepalive_sync(clpc, 0);
	apple_clpc_cpg_keepalive_set(clpc, false, true);
	KUNIT_EXPECT_EQ(test, st.reads, 0U);
	KUNIT_EXPECT_EQ(test, st.writes, 0U);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_active);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_synced);
	KUNIT_EXPECT_EQ(test, clpc->cpg_keepalive_transitions, 0ULL);
}

static void apple_clpc_cpg_keepalive_floor_reject_test(struct kunit *test)
{
	struct apple_clpc_cpg_test_state st = {
		.regs = { 0x056000fcULL, 0x056000fcULL },
	};
	struct apple_clpc *clpc = apple_clpc_cpg_test_init(test, &st, 2, true);
	struct apple_clpc_ane ane = {};

	KUNIT_ASSERT_TRUE(test, alloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	spin_lock_init(&ane.lock);

	clpc->hw = &apple_clpc_hw_t8132;
	clpc->has_pmc = true;
	clpc->stopped = true;
	clpc->ane = &ane;
	clpc->ane_states[APPLE_CLPC_DCS] = 1;

	apple_clpc_cpg_keepalive_set(clpc, false, true);

	/* Rejected 0 -> 1 floor write leaves keep-alive bits clear. */
	apple_clpc_ane_set_active(&ane, true);
	st.floor_ret = -EIO;
	apple_clpc_sample(clpc);
	KUNIT_EXPECT_EQ(test, st.floor_calls, 1U);
	KUNIT_EXPECT_EQ(test, clpc->update_errors, 1UL);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x056000fcULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x056000fcULL);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_active);

	/* Subsequent accepted 0 -> 1 floor write asserts both bits. */
	st.floor_ret = 0;
	apple_clpc_sample(clpc);
	KUNIT_EXPECT_EQ(test, st.floor_calls, 2U);
	KUNIT_EXPECT_EQ(test, clpc->update_errors, 1UL);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x056000fdULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x056000fdULL);
	KUNIT_EXPECT_TRUE(test, clpc->cpg_keepalive_active);

	/* Rejected 1 -> 0 floor write keeps both bits asserted. */
	apple_clpc_ane_set_active(&ane, false);
	clpc->vote[APPLE_CLPC_DCS].last_demand =
		jiffies - msecs_to_jiffies(APPLE_CLPC_HOLD_MS) - 1;
	st.floor_ret = -EIO;
	apple_clpc_sample(clpc);
	KUNIT_EXPECT_EQ(test, st.floor_calls, 3U);
	KUNIT_EXPECT_EQ(test, clpc->update_errors, 2UL);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x056000fdULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x056000fdULL);
	KUNIT_EXPECT_TRUE(test, clpc->cpg_keepalive_active);

	/* Subsequent accepted 1 -> 0 floor write clears both bits. */
	st.floor_ret = 0;
	apple_clpc_sample(clpc);
	KUNIT_EXPECT_EQ(test, st.floor_calls, 4U);
	KUNIT_EXPECT_EQ(test, clpc->update_errors, 2UL);
	KUNIT_EXPECT_EQ(test, st.regs[0], 0x056000fcULL);
	KUNIT_EXPECT_EQ(test, st.regs[1], 0x056000fcULL);
	KUNIT_EXPECT_FALSE(test, clpc->cpg_keepalive_active);
	free_cpumask_var(clpc->covered);
}

static struct kunit_case apple_clpc_cases[] = {
	KUNIT_CASE(apple_clpc_cpu_busy_floor_test),
	KUNIT_CASE(apple_clpc_cpg_keepalive_transitions_test),
	KUNIT_CASE(apple_clpc_cpg_keepalive_suspend_resume_test),
	KUNIT_CASE(apple_clpc_cpg_keepalive_absent_test),
	KUNIT_CASE(apple_clpc_cpg_keepalive_floor_reject_test),
	KUNIT_CASE(apple_clpc_ane_demand_hold_test),
	KUNIT_CASE(apple_clpc_ane_states_test),
	KUNIT_CASE(apple_clpc_ane_cluster_test),
	KUNIT_CASE(apple_clpc_ane_no_provider_test),
	KUNIT_CASE(apple_clpc_ane_wake_removal_test),
	KUNIT_CASE(apple_clpc_t8132_gpu_input_test),
	KUNIT_CASE(apple_clpc_t8142_policy_test),
	KUNIT_CASE(apple_clpc_t6041_policy_test),
	KUNIT_CASE(apple_clpc_gpu_dense_test),
	KUNIT_CASE(apple_clpc_gpu_cold_wake_test),
	KUNIT_CASE(apple_clpc_gpu_request_lifetime_test),
	KUNIT_CASE(apple_clpc_gpu_provider_removal_test),
	KUNIT_CASE(apple_clpc_low_power_roundup_test),
	KUNIT_CASE(apple_clpc_gpu_cap_test),
	KUNIT_CASE(apple_clpc_thermal_gpu_cap_test),
	KUNIT_CASE(apple_clpc_profile_choices_test),
	KUNIT_CASE(apple_clpc_profile_ops_test),
	{}
};

static struct kunit_suite apple_clpc_suite = {
	.name = "apple-clpc-gpu",
	.test_cases = apple_clpc_cases,
};

kunit_test_suite(apple_clpc_suite);

/* A cpufreq table out of order, with an invalid entry, as a driver may give it. */
static struct cpufreq_policy *apple_clpc_test_policy(struct kunit *test)
{
	static const unsigned int khz[] = {
		600000, CPUFREQ_ENTRY_INVALID, 1200000, 2000000, 1500000,
	};
	struct cpufreq_frequency_table *table;
	struct cpufreq_policy *policy;
	unsigned int i;

	policy = kunit_kzalloc(test, sizeof(*policy), GFP_KERNEL);
	table = kunit_kcalloc(test, ARRAY_SIZE(khz) + 1, sizeof(*table), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, policy);
	KUNIT_ASSERT_NOT_NULL(test, table);
	for (i = 0; i < ARRAY_SIZE(khz); i++)
		table[i].frequency = khz[i];
	table[i].frequency = CPUFREQ_TABLE_END;
	policy->freq_table = table;
	policy->cpuinfo.min_freq = 600000;
	policy->cpuinfo.max_freq = 2000000;
	return policy;
}

static void apple_clpc_step_khz_test(struct kunit *test)
{
	struct cpufreq_policy *policy = apple_clpc_test_policy(test);

	/* One table step either way, whatever the table order. */
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 1200000, true), 1500000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 1500000, true), 2000000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 1500000, false), 1200000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 1200000, false), 600000u);
	/* Off the table: the nearest entry in that direction. */
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 1300000, true), 1500000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 1300000, false), 1200000u);
	/*
	 * No step past either end: @khz back. The invalid entry sits above
	 * every real one, so these up steps are the ones that would pick it.
	 */
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 2000000, true), 2000000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 600000, false), 600000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 2100000, true), 2100000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 0, false), 0u);

	/*
	 * The lookup apple_clpc_profile_limit() makes for the low-power top: the
	 * first entry at or above low_power_khz, so a value between two entries
	 * rounds up and an exact entry is kept. Its max_freq fallback is not
	 * covered here.
	 */
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 1400000 - 1, true), 1500000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 1500000 - 1, true), 1500000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 600000 - 1, true), 600000u);
	/* Above the table nothing is found and @khz comes back. */
	KUNIT_EXPECT_EQ(test, apple_clpc_step_khz(policy, 2100000 - 1, true), 2100000u - 1);
}

static void apple_clpc_steps_first_test(struct kunit *test)
{
	/* Down: the higher ceiling first; on a tie, the faster cluster. */
	KUNIT_EXPECT_TRUE(test, apple_clpc_steps_first(2000000, 2000000, 1500000, 3000000, false));
	KUNIT_EXPECT_FALSE(test, apple_clpc_steps_first(1500000, 3000000, 2000000, 2000000, false));
	KUNIT_EXPECT_TRUE(test, apple_clpc_steps_first(1500000, 3000000, 1500000, 2000000, false));
	KUNIT_EXPECT_FALSE(test, apple_clpc_steps_first(1500000, 2000000, 1500000, 3000000, false));

	/* Up: the lower ceiling first; on a tie, the slower cluster. */
	KUNIT_EXPECT_TRUE(test, apple_clpc_steps_first(1500000, 3000000, 2000000, 2000000, true));
	KUNIT_EXPECT_FALSE(test, apple_clpc_steps_first(2000000, 2000000, 1500000, 3000000, true));
	KUNIT_EXPECT_TRUE(test, apple_clpc_steps_first(1500000, 2000000, 1500000, 3000000, true));
	KUNIT_EXPECT_FALSE(test, apple_clpc_steps_first(1500000, 3000000, 1500000, 2000000, true));

	/* Identical clusters: the one already picked keeps the step. */
	KUNIT_EXPECT_FALSE(test, apple_clpc_steps_first(1500000, 2000000, 1500000, 2000000, true));
	KUNIT_EXPECT_FALSE(test, apple_clpc_steps_first(1500000, 2000000, 1500000, 2000000, false));
}

static void apple_clpc_vote_test(struct kunit *test)
{
	unsigned long hold = msecs_to_jiffies(APPLE_CLPC_HOLD_MS);
	/*
	 * Start so that the hold deadline wraps to 0 while its last held
	 * sample is still ULONG_MAX: a compare that is not wrap-safe drops
	 * the vote early there.
	 */
	unsigned long t0 = ULONG_MAX - (hold - 1);
	struct apple_clpc_vote vote = {};

	KUNIT_ASSERT_GT(test, hold, 1ul);
	KUNIT_ASSERT_EQ(test, t0 + hold - 1, ULONG_MAX);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 0, t0, false), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 5, t0, true), 5u);
	/* No demand: the state holds for APPLE_CLPC_HOLD_MS, then drops. */
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 0, t0 + hold - 1, false), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 0, t0 + hold, false), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 0, t0 + 2 * hold, false), 0u);

	/* A new demand replaces the state at once, down as well as up. */
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 7, t0 + 2 * hold, true), 7u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 2, t0 + 2 * hold + 1, true), 2u);
	/* and restarts the hold. */
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 0, t0 + 3 * hold, false), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&vote, 0, t0 + 3 * hold + 1, false), 0u);
}

static void apple_clpc_floor_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_hw *hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	unsigned int state[APPLE_CLPC_RAILS] = {};

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	clpc->hw = hw;

	/* Each rail's state in its own nibble of the PMC floor word. */
	hw->rail[APPLE_CLPC_DCS] = 0;
	hw->rail[APPLE_CLPC_SOC] = 1;
	KUNIT_EXPECT_EQ(test, apple_clpc_floor(clpc, state), 0u);
	state[APPLE_CLPC_DCS] = 5;
	state[APPLE_CLPC_SOC] = 3;
	KUNIT_EXPECT_EQ(test, apple_clpc_floor(clpc, state), 0x35u);

	/* The rail numbers come from the table, not the rail order. */
	hw->rail[APPLE_CLPC_DCS] = 2;
	hw->rail[APPLE_CLPC_SOC] = 0;
	KUNIT_EXPECT_EQ(test, apple_clpc_floor(clpc, state), 0x503u);

	/* A state wider than a nibble cannot spill into another rail. */
	state[APPLE_CLPC_DCS] = 0x1f;
	state[APPLE_CLPC_SOC] = 0x10;
	KUNIT_EXPECT_EQ(test, apple_clpc_floor(clpc, state), 0xf00u);
}

static void apple_clpc_quartile_sustain_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_hw hw_sustain1 = apple_clpc_hw_t6041;
	struct apple_clpc_cluster p_cl = { .capacity_dmips = 1024 };
	struct apple_clpc_cluster e_cl = { .capacity_dmips = 668 };

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	clpc->hw = &apple_clpc_hw_t6041;
	clpc->max_capacity_dmips = 1024;

	/* q = 1 (25-49%, upper boundary 49) requires 3 consecutive busy samples. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 49);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 49);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 2u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 49);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 3u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);

	/* Idle sample resets the streak. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT - 1, 49);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);

	/* q = 2 (50-74%) rejects a single-sample spike and resets on idle. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 50);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT - 1, 50);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);

	/* Repeated isolated q = 2 spikes (even at 74%) never lift the floor. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 74);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT - 1, 74);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 0u);

	/* Two consecutive busy samples in q = 2 lift to DCS 3 / SOC 2. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 50);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 74);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 2u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 2u);

	/* Idle resets before verifying instant q = 3 lift. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT - 1, 74);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 0u);

	/* q = 3 (>= 75%) still lifts immediately on the first busy sample. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 75);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 3u);

	/* Ramping from q = 1 to q = 2 lifts on the second consecutive busy sample. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT - 1, 75);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 2u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 2u);

	/* Low-power profile keeps the full 3-sample sustain in q = 2 and q = 3. */
	WRITE_ONCE(clpc->low_power, true);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT - 1, 60);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 2u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 3u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 2u);
	WRITE_ONCE(clpc->low_power, false);

	/* True E-cluster keeps the full 3-sample sustain in q = 2. */
	apple_clpc_cluster_step(clpc, &e_cl, APPLE_CLPC_BUSY_PCT, 60);
	apple_clpc_cluster_step(clpc, &e_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, e_cl.streak, 2u);
	KUNIT_EXPECT_EQ(test, e_cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, e_cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &e_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, e_cl.streak, 3u);
	KUNIT_EXPECT_EQ(test, e_cl.request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, e_cl.request[APPLE_CLPC_SOC], 1u);

	/* A SoC with hw->sustain < 2 is never raised above hw->sustain. */
	hw_sustain1.sustain = 1;
	clpc->hw = &hw_sustain1;
	p_cl.streak = 0;
	p_cl.heavy_streak = 0;
	p_cl.sustained = false;
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, p_cl.streak, 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 2u);
}

static void apple_clpc_profile_step_busy_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct cpufreq_policy *slow = apple_clpc_test_policy(test);
	struct cpufreq_policy *fast = apple_clpc_test_policy(test);
	struct cpufreq_policy *policies[APPLE_CLPC_MAX_CLUSTERS] = { slow, fast };
	unsigned int next_khz = 0;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	slow->cpuinfo.max_freq = 1500000;
	fast->cpuinfo.max_freq = 2000000;
	clpc->nr_clusters = 2;
	clpc->clusters[0].top_khz = 1500000;
	clpc->clusters[0].max_khz = 1500000;
	clpc->clusters[1].top_khz = 2000000;
	clpc->clusters[1].max_khz = 2000000;

	/*
	 * GPU/display holding PHPC above low_power_mw while all CPU clusters
	 * are below APPLE_CLPC_BUSY_PCT over the PHPC interval must not step
	 * any cluster down, even if the short PMC sampler window read busy.
	 */
	clpc->clusters[0].busy = 100;
	clpc->clusters[1].busy = 100;
	clpc->clusters[0].power_busy = 10;
	clpc->clusters[1].power_busy = APPLE_CLPC_BUSY_PCT - 1;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step(clpc, policies, -1, &next_khz), -1);

	/*
	 * Only the busy cluster is eligible to step down, even when an idle
	 * cluster sits at a higher ceiling.
	 */
	clpc->clusters[0].power_busy = APPLE_CLPC_BUSY_PCT;
	clpc->clusters[1].power_busy = 20;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step(clpc, policies, -1, &next_khz), 0);
	KUNIT_EXPECT_EQ(test, next_khz, 1200000u);

	/* When both clusters are busy, apple_clpc_steps_first() ordering applies. */
	clpc->clusters[0].power_busy = 80;
	clpc->clusters[1].power_busy = 60;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step(clpc, policies, -1, &next_khz), 1);
	KUNIT_EXPECT_EQ(test, next_khz, 1500000u);

	/*
	 * Never step a cluster down onto its lowest table row (cpuinfo.min_freq),
	 * even when busy.
	 */
	clpc->clusters[0].max_khz = 1200000;
	clpc->clusters[1].max_khz = 1500000;
	clpc->clusters[0].power_busy = 100;
	clpc->clusters[1].power_busy = 100;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step(clpc, policies, -1, &next_khz), 1);
	KUNIT_EXPECT_EQ(test, next_khz, 1200000u);
	clpc->clusters[1].max_khz = 1200000;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step(clpc, policies, -1, &next_khz), -1);

	/*
	 * Stepping back up when PHPC falls below 90% restores idle clusters too,
	 * lowest ceiling first (slower cluster on a tie).
	 */
	clpc->clusters[0].power_busy = 0;
	clpc->clusters[1].power_busy = 0;
	clpc->clusters[0].max_khz = 1200000;
	clpc->clusters[1].max_khz = 1200000;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step(clpc, policies, 1, &next_khz), 0);
	KUNIT_EXPECT_EQ(test, next_khz, 1500000u);

	/* Zero step does nothing regardless of busy state. */
	clpc->clusters[0].power_busy = 100;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step(clpc, policies, 0, &next_khz), -1);
}

static void apple_clpc_gpu_busy_clear_test(struct kunit *test)
{
	struct apple_clpc_hw hw = apple_clpc_hw_t6041;
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	unsigned int demand[APPLE_CLPC_RAILS] = {};

	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	hw.gpu_busy[APPLE_CLPC_DCS][0] = 1;
	hw.gpu_busy[APPLE_CLPC_DCS][1] = 2;
	hw.gpu_busy[APPLE_CLPC_DCS][2] = 4;
	hw.gpu_busy[APPLE_CLPC_DCS][3] = 5;
	hw.gpu_busy[APPLE_CLPC_SOC][3] = 3;
	hw.gpu_busy_mid = 160;
	hw.gpu_busy_high = 500;
	hw.gpu_busy_top = 800;

	/* Brief inactivity preserves the reported busy share across paced frames. */
	apple_clpc_gpu_set_active(gpu, true);
	apple_clpc_gpu_set_busy(gpu, 15);
	gpu->level = 0;
	gpu->level_since = jiffies - msecs_to_jiffies(APPLE_CLPC_GPU_DOWN_MS);
	apple_clpc_gpu_set_active(gpu, false);
	KUNIT_EXPECT_TRUE(test, gpu->busy_valid);
	KUNIT_EXPECT_EQ(test, gpu->busy, 15u);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&hw, gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 0u);

	/* Explicit clear_busy returns the next burst to the top column at once. */
	apple_clpc_gpu_clear_busy(gpu);
	KUNIT_EXPECT_FALSE(test, gpu->busy_valid);
	memset(demand, 0, sizeof(demand));
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&hw, gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);

	/* Releasing the consumer clears activity, busy_valid, and reported GPU power. */
	kref_get(&gpu->ref);
	apple_clpc_gpu_set_busy(gpu, 15);
	apple_clpc_gpu_set_power_mw(gpu, 4200);
	apple_clpc_gpu_set_active(gpu, false);
	KUNIT_EXPECT_EQ(test, READ_ONCE(gpu->power_mw), 4200u);
	apple_clpc_gpu_put(gpu);
	KUNIT_EXPECT_FALSE(test, gpu->active);
	KUNIT_EXPECT_FALSE(test, gpu->busy_valid);
	KUNIT_EXPECT_EQ(test, READ_ONCE(gpu->power_mw), 0u);
	kref_put(&gpu->ref, apple_clpc_gpu_free);
}

static void apple_clpc_t6050_gpu_fabric_test(struct kunit *test)
{
	static const u32 ladder[APPLE_CLPC_RAILS * APPLE_CLPC_LEVELS] = {
		1, 4, 4, 6,
		0, 2, 2, 3,
	};
	static const u32 too_high[APPLE_CLPC_RAILS * APPLE_CLPC_LEVELS] = {
		1, 4, 4, 6,
		0, 2, 2, 4,
	};
	static const u32 permille[3] = { 160, 500, 800 };
	struct apple_clpc_hw hw = {};
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	unsigned int demand[APPLE_CLPC_RAILS] = {};
	struct device dev = {};

	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);

	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6050.gpu[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6050.gpu[APPLE_CLPC_SOC], 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6050.gpu_max[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6050.gpu_max[APPLE_CLPC_SOC], 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6050.ane[APPLE_CLPC_SOC], 2u);

	/* Without a DT ladder, the fallback GPU floor stays at DCS 6 / fabric 2. */
	apple_clpc_gpu_set_active(gpu, true);
	apple_clpc_gpu_set_busy(gpu, 850);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&apple_clpc_hw_t6050,
							    gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 2u);

	KUNIT_EXPECT_TRUE(test, apple_clpc_dt_apply(&dev, &apple_clpc_hw_t6050,
						    &hw, ladder,
						    ARRAY_SIZE(ladder),
						    permille,
						    ARRAY_SIZE(permille)));
	/*
	 * Verify all four busy bands in ascending order so the down-step hold
	 * does not interfere: < 160 permille stays at DCS 1 / fabric 0,
	 * 160-799 permille uses DCS 4 / fabric 2, and >= 800 lifts to DCS 6 /
	 * fabric 3.
	 */
	memset(demand, 0, sizeof(demand));
	apple_clpc_gpu_set_busy(gpu, 100);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&hw, gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 0u);

	memset(demand, 0, sizeof(demand));
	apple_clpc_gpu_set_busy(gpu, 200);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&hw, gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 4u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 2u);

	memset(demand, 0, sizeof(demand));
	apple_clpc_gpu_set_busy(gpu, 600);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&hw, gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 4u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 2u);

	memset(demand, 0, sizeof(demand));
	apple_clpc_gpu_set_busy(gpu, 850);
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_input_demand(&hw, gpu, demand));
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, demand[APPLE_CLPC_SOC], 3u);

	/* Fabric state 4 does not exist on T6050 and stays rejected. */
	KUNIT_EXPECT_FALSE(test, apple_clpc_dt_apply(&dev, &apple_clpc_hw_t6050,
						     &hw, too_high,
						     ARRAY_SIZE(too_high),
						     permille,
						     ARRAY_SIZE(permille)));
	kref_put(&gpu->ref, apple_clpc_gpu_free);
}

static void apple_clpc_all_core_window_test(struct kunit *test)
{
	struct apple_clpc_cluster cl = {};
	unsigned long now = 1000;
	unsigned long step = msecs_to_jiffies(APPLE_CLPC_POWER_MS);
	unsigned long hold = msecs_to_jiffies(APPLE_CLPC_ALL_CORE_HOLD_MS);

	KUNIT_EXPECT_FALSE(test, apple_clpc_all_core_window_step(&cl, false, now,
								 APPLE_CLPC_ALL_CORE_HOLD_MS));
	KUNIT_EXPECT_TRUE(test, apple_clpc_all_core_window_step(&cl, true, now,
								APPLE_CLPC_ALL_CORE_HOLD_MS));
	KUNIT_EXPECT_TRUE(test, apple_clpc_all_core_window_step(&cl, false, now + step,
								APPLE_CLPC_ALL_CORE_HOLD_MS));
	KUNIT_EXPECT_FALSE(test, apple_clpc_all_core_window_step(&cl, false, now + hold,
								 APPLE_CLPC_ALL_CORE_HOLD_MS));
	KUNIT_EXPECT_TRUE(test, apple_clpc_all_core_window_step(&cl, true, now + hold, 0));
	KUNIT_EXPECT_FALSE(test, apple_clpc_all_core_window_step(&cl, false, now + hold + step, 0));
}

static void apple_clpc_sustained_power_test(struct kunit *test)
{
	struct cpufreq_frequency_table tbl[] = {
		{ .frequency = 1260000 },
		{ .frequency = 2088000 },
		{ .frequency = 2616000 },
		{ .frequency = 3096000 },
		{ .frequency = 3468000 },
		{ .frequency = 3624000 },
		{ .frequency = 3756000 },
		{ .frequency = 3876000 },
		{ .frequency = 3936000 },
		{ .frequency = 4464000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_policy *pol = kunit_kzalloc(test, sizeof(*pol), GFP_KERNEL);
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct device_node *dummy_smc = kunit_kzalloc(test, sizeof(*dummy_smc), GFP_KERNEL);
	unsigned int tops[APPLE_CLPC_MAX_CLUSTERS] = {};
	unsigned int khz;

	KUNIT_ASSERT_NOT_NULL(test, pol);
	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, dummy_smc);
	pol->freq_table = tbl;
	pol->cpuinfo.min_freq = 1260000;
	pol->cpuinfo.max_freq = 4464000;

	/* Over budget steps down from all-core ceiling 3936 -> 3876 -> 3756 -> 3624. */
	khz = apple_clpc_sustained_step(pol, 0, 3936000, 3096000, -1);
	KUNIT_EXPECT_EQ(test, khz, 3876000u);
	khz = apple_clpc_sustained_step(pol, khz, 3936000, 3096000, -1);
	KUNIT_EXPECT_EQ(test, khz, 3756000u);
	khz = apple_clpc_sustained_step(pol, khz, 3936000, 3096000, -1);
	KUNIT_EXPECT_EQ(test, khz, 3624000u);

	/* Neutral reading holds current ceiling. */
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step(pol, khz, 3936000, 3096000, 0), 3624000u);

	/* Explicit per-cluster floor (3096 MHz) prevents dropping further. */
	khz = apple_clpc_sustained_step(pol, 3096000, 3936000, 3096000, -1);
	KUNIT_EXPECT_EQ(test, khz, 3096000u);

	/* Without an explicit floor, fallback clamps at >= max_freq / 2 (2616 MHz). */
	khz = apple_clpc_sustained_step(pol, 2616000, 3936000, 0, -1);
	KUNIT_EXPECT_EQ(test, khz, 2616000u);

	/* Under budget steps back up and releases to 0 once reaching top. */
	khz = apple_clpc_sustained_step(pol, 3876000, 3936000, 3096000, 1);
	KUNIT_EXPECT_EQ(test, khz, 0u);

	/* Exiting all-core load releases immediately to 0. */
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step(pol, 3624000, 0, 3096000, 0), 0u);

	/* Defensive zero floor_khz with zero max_freq must not underflow. */
	pol->cpuinfo.min_freq = 0;
	pol->cpuinfo.max_freq = 0;
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step(pol, 0, 3936000, 0, -1), 3876000u);

	/* Sustained step direction hysteresis (92% up threshold) and large-target safety. */
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step_dir(12419, 13500), 1);
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step_dir(12420, 13500), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step_dir(13500, 13500), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step_dir(13501, 13500), -1);
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step_dir(APPLE_CLPC_MAX_SUSTAINED_MW,
							    APPLE_CLPC_MAX_SUSTAINED_MW), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step_dir(INT_MAX, INT_MAX), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_step_dir(0, INT_MAX), 1);

	/* Hotplug win_online < 2 must never jump sustained_top up to max_freq, and
	 * exiting all-core must not trigger a trailing SMC poll for stale power_khz.
	 */
	clpc->clusters[1].all_core_khz = 3936000;
	clpc->clusters[1].all_core_held = true;
	clpc->clusters[1].win_online = 4;
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_top_khz(&clpc->clusters[1], 3936000, 4464000),
			3936000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_top_khz(&clpc->clusters[1], 0, 4464000),
			4464000u);
	clpc->clusters[1].win_online = 1;
	KUNIT_EXPECT_EQ(test, apple_clpc_sustained_top_khz(&clpc->clusters[1], 0, 4464000), 0u);

	clpc->nr_clusters = 2;
	clpc->sustained_mw = 13500;
	clpc->nr_sustained_keys = 2;
	clpc->smc_np = dummy_smc;
	clpc->clusters[1].power_khz = 3516000;
	tops[1] = 3936000;
	KUNIT_EXPECT_TRUE(test, apple_clpc_sustained_poll_needed(clpc, tops));
	tops[1] = 0;
	KUNIT_EXPECT_FALSE(test, apple_clpc_sustained_poll_needed(clpc, tops));
}

static void apple_clpc_all_core_and_e_cap_test(struct kunit *test)
{
	struct cpufreq_frequency_table e_tbl[] = {
		{ .frequency = 1020000 },
		{ .frequency = 2808000 },
		{ .frequency = 2892000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table p_tbl[] = {
		{ .frequency = 1260000 },
		{ .frequency = 3096000 },
		{ .frequency = 3936000 },
		{ .frequency = 4464000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_policy *e_pol = kunit_kzalloc(test, sizeof(*e_pol), GFP_KERNEL);
	struct cpufreq_policy *p_pol = kunit_kzalloc(test, sizeof(*p_pol), GFP_KERNEL);
	struct cpufreq_policy *policies[] = { e_pol, p_pol };
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, e_pol);
	KUNIT_ASSERT_NOT_NULL(test, p_pol);
	KUNIT_ASSERT_NOT_NULL(test, clpc);
	e_pol->freq_table = e_tbl;
	e_pol->cpuinfo.min_freq = 1020000;
	e_pol->cpuinfo.max_freq = 2892000;
	p_pol->freq_table = p_tbl;
	p_pol->cpuinfo.min_freq = 1260000;
	p_pol->cpuinfo.max_freq = 4464000;
	clpc->nr_clusters = 2;

	/* OPP validation accepts real OPPs and rejects non-OPP frequencies. */
	KUNIT_EXPECT_EQ(test, apple_clpc_validate_opp_khz(NULL, NULL, "test", p_pol, 3936000),
			3936000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_validate_opp_khz(NULL, NULL, "test", p_pol, 3900000),
			0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_validate_opp_khz(NULL, NULL, "test", e_pol, 2808000),
			2808000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_validate_opp_khz(NULL, NULL, "test", p_pol, 2808000),
			0u);

	/* J604 binding: P has all-core 3936 MHz; E has slow-cluster busy cap 2808 MHz only. */
	clpc->clusters[0].slow_busy_khz = 2808000;
	clpc->clusters[1].all_core_khz = 3936000;
	clpc->clusters[0].win_online = 6;
	clpc->clusters[1].win_online = 4;

	/* All-core ceiling applies to P only when all P-cores are held busy. */
	KUNIT_EXPECT_EQ(test, apple_clpc_all_core_khz(&clpc->clusters[1]), 0u);
	clpc->clusters[1].all_core_held = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_all_core_khz(&clpc->clusters[1]), 3936000u);

	/* All 6 E-cores busy with P idle stays completely uncapped (E-only untouched). */
	clpc->clusters[0].win_nbusy = 6;
	clpc->clusters[0].all_core_held = true;
	clpc->clusters[0].max_khz = apple_clpc_all_core_khz(&clpc->clusters[0]);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);
	clpc->clusters[1].all_core_held = false;
	clpc->clusters[1].win_nbusy = 0;
	clpc->clusters[1].busy = 10;
	apple_clpc_e_cap(clpc, policies);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);

	/* Transient 4 ms P spike without 100 ms P occupancy must not cap E. */
	clpc->clusters[1].busy = 95;
	apple_clpc_e_cap(clpc, policies);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);
	clpc->clusters[1].busy = 0;

	/* Partial E load (2/6 or 4/6 E-cores) with one P thread busy stays uncapped. */
	clpc->clusters[0].all_core_held = false;
	clpc->clusters[0].win_nbusy = 2;
	clpc->clusters[1].win_nbusy = 1;
	apple_clpc_e_cap(clpc, policies);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);

	clpc->clusters[0].win_nbusy = 4;
	apple_clpc_e_cap(clpc, policies);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);

	/* Mixed 4P+2E (all P held busy, partial E) stays uncapped. */
	clpc->clusters[0].win_nbusy = 2;
	clpc->clusters[1].win_nbusy = 4;
	clpc->clusters[1].all_core_held = true;
	apple_clpc_e_cap(clpc, policies);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);

	/* Near-saturated E (5/6 E-cores >= 80%) with busy P caps E to 2808 MHz. */
	clpc->clusters[0].win_nbusy = 5;
	clpc->clusters[1].win_nbusy = 1;
	clpc->clusters[1].all_core_held = false;
	apple_clpc_e_cap(clpc, policies);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 2808000u);

	/* Saturated E held from all-core with busy P caps E to 2808 MHz. */
	clpc->clusters[0].max_khz = 0;
	clpc->clusters[0].win_nbusy = 0;
	clpc->clusters[0].all_core_held = true;
	apple_clpc_e_cap(clpc, policies);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 2808000u);

	/* Existing lower ceiling is preserved. */
	clpc->clusters[0].max_khz = 2000000;
	apple_clpc_e_cap(clpc, policies);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 2000000u);

	/* A held ceiling is sampled on time until it drops; low power has its own rule. */
	KUNIT_EXPECT_FALSE(test, apple_clpc_board_limited(clpc));
	clpc->has_all_core = true;
	KUNIT_EXPECT_TRUE(test, apple_clpc_board_limited(clpc));
	clpc->low_power = true;
	KUNIT_EXPECT_FALSE(test, apple_clpc_board_limited(clpc));
	clpc->low_power = false;
	clpc->clusters[0].max_khz = 0;
	KUNIT_EXPECT_FALSE(test, apple_clpc_board_limited(clpc));
}

static int apple_clpc_test_smc_key_info(struct apple_smc *smc, smc_key key,
					struct apple_smc_key_info *info)
{
	if (key == _SMC_KEY("PP0b") || key == _SMC_KEY("PPbb")) {
		info->type_code = _SMC_KEY("flt ");
		info->size = sizeof(u32);
		info->flags = APPLE_SMC_READABLE;
		return 0;
	}
	if (key == _SMC_KEY("BADT")) {
		info->type_code = _SMC_KEY("ui32");
		info->size = sizeof(u32);
		info->flags = APPLE_SMC_READABLE;
		return 0;
	}
	return -ENOENT;
}

static void apple_clpc_sustained_key_validation_test(struct kunit *test)
{
	struct apple_smc_key_info good = {
		.type_code = _SMC_KEY("flt "),
		.size = sizeof(u32),
		.flags = APPLE_SMC_READABLE,
	};
	struct apple_smc_key_info bad_type = {
		.type_code = _SMC_KEY("ui32"),
		.size = sizeof(u32),
		.flags = APPLE_SMC_READABLE,
	};
	struct apple_smc_key_info bad_size = {
		.type_code = _SMC_KEY("flt "),
		.size = sizeof(u16),
		.flags = APPLE_SMC_READABLE,
	};
	struct apple_smc_key_info unreadable = {
		.type_code = _SMC_KEY("flt "),
		.size = sizeof(u32),
		.flags = 0,
	};
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_smc *dummy_smc = kunit_kzalloc(test, sizeof(*dummy_smc), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, dummy_smc);

	KUNIT_EXPECT_TRUE(test, apple_clpc_smc_key_is_flt(&good));
	KUNIT_EXPECT_FALSE(test, apple_clpc_smc_key_is_flt(&bad_type));
	KUNIT_EXPECT_FALSE(test, apple_clpc_smc_key_is_flt(&bad_size));
	KUNIT_EXPECT_FALSE(test, apple_clpc_smc_key_is_flt(&unreadable));

	kunit_activate_static_stub(test, apple_clpc_smc_key_info,
				   apple_clpc_test_smc_key_info);

	/* Valid readable flt keys pass and latch validation. */
	clpc->smc = dummy_smc;
	clpc->sustained_mw = 13500;
	clpc->nr_sustained_keys = 2;
	clpc->sustained_keys[0] = _SMC_KEY("PP0b");
	clpc->sustained_keys[1] = _SMC_KEY("PPbb");
	KUNIT_EXPECT_TRUE(test, apple_clpc_validate_sustained_keys(clpc));
	KUNIT_EXPECT_TRUE(test, clpc->sustained_keys_validated);
	KUNIT_EXPECT_EQ(test, clpc->nr_sustained_keys, 2u);
	KUNIT_EXPECT_EQ(test, clpc->sustained_mw, 13500u);

	/* Non-flt key disables sustained regulation. */
	clpc->sustained_keys_validated = false;
	clpc->sustained_keys[1] = _SMC_KEY("BADT");
	KUNIT_EXPECT_FALSE(test, apple_clpc_validate_sustained_keys(clpc));
	KUNIT_EXPECT_FALSE(test, clpc->sustained_keys_validated);
	KUNIT_EXPECT_EQ(test, clpc->nr_sustained_keys, 0u);
	KUNIT_EXPECT_EQ(test, clpc->sustained_mw, 0u);

	/* Missing key disables sustained regulation. */
	clpc->sustained_mw = 13500;
	clpc->nr_sustained_keys = 2;
	clpc->sustained_keys[0] = _SMC_KEY("PP0b");
	clpc->sustained_keys[1] = _SMC_KEY("NOPE");
	KUNIT_EXPECT_FALSE(test, apple_clpc_validate_sustained_keys(clpc));
	KUNIT_EXPECT_FALSE(test, clpc->sustained_keys_validated);
	KUNIT_EXPECT_EQ(test, clpc->nr_sustained_keys, 0u);
	KUNIT_EXPECT_EQ(test, clpc->sustained_mw, 0u);
}

static void apple_clpc_capacity_ceiling_test(struct kunit *test)
{
	struct cpufreq_frequency_table e_table[] = {
		{ .frequency = 1020000 },
		{ .frequency = 2352000 },
		{ .frequency = 2964000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table p_table[] = {
		{ .frequency = 1260000 },
		{ .frequency = 2220000 },
		{ .frequency = 4464000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_policy e_pol = {
		.freq_table = e_table,
		.cpuinfo = { .min_freq = 1020000, .max_freq = 2964000 },
	};
	struct cpufreq_policy p_pol = {
		.freq_table = p_table,
		.cpuinfo = { .min_freq = 1260000, .max_freq = 4464000 },
	};
	unsigned int target;

	/* P-cluster (1024/1024) stays at 2220 MHz. */
	target = apple_clpc_cluster_low_power_khz(2220000, 1024, 1024);
	KUNIT_EXPECT_EQ(test, target, 2220000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_low_power_top_khz(&p_pol, target), 2220000u);

	/* E-cluster (671 vs 1024) needs 3388 MHz (> 2964 max) -> uncapped at 2964 MHz. */
	target = apple_clpc_cluster_low_power_khz(2220000, 671, 1024);
	KUNIT_EXPECT_GT(test, target, 2964000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_low_power_top_khz(&e_pol, target), 2964000u);

	/* Missing capacity metadata falls back to the raw frequency ceiling. */
	KUNIT_EXPECT_EQ(test, apple_clpc_cluster_low_power_khz(2220000, 0, 1024), 2220000u);
	KUNIT_EXPECT_EQ(test, apple_clpc_cluster_low_power_khz(2220000, 671, 0), 2220000u);
}

static void apple_clpc_energy_power_test(struct kunit *test)
{
	int mw, last = -1;
	bool fresh;

	/* 4e9 ticks at 25 pJ/tick over 100 ms (1e8 ns) = 1000 mW exactly. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_energy_delta_mw(1000, 1000 + 4000000000ULL,
						   100000000ULL, 25),
			1000);
	/* 20e9 ticks at 25 pJ/tick over 100 ms = 5000 mW. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_energy_delta_mw(0, 20000000000ULL,
						   100000000ULL, 25),
			5000);
	/* Counter reset/wrap or zero window yields -ENODATA. */
	KUNIT_EXPECT_EQ(test, apple_clpc_energy_delta_mw(500, 499, 100000000ULL, 25),
			-ENODATA);
	KUNIT_EXPECT_EQ(test, apple_clpc_energy_delta_mw(0, 1000, 0, 25),
			-ENODATA);
	/* Combined power takes max(hw, smc) when both exist, else whichever is valid. */
	KUNIT_EXPECT_EQ(test, apple_clpc_combine_power_mw(5400, 4800), 5400);
	KUNIT_EXPECT_EQ(test, apple_clpc_combine_power_mw(4100, 5600), 5600);
	KUNIT_EXPECT_EQ(test, apple_clpc_combine_power_mw(4100, -ENODEV), 4100);
	KUNIT_EXPECT_EQ(test, apple_clpc_combine_power_mw(-EAGAIN, 5200), 5200);
	KUNIT_EXPECT_EQ(test, apple_clpc_combine_power_mw(-EAGAIN, -ENODEV), -ENODEV);

	/* Fresh 1 Hz SMC reading acts once in either direction or holds in the 90..100% band. */
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(3800, 5600, &last, 5000, &mw, &fresh), -1);
	KUNIT_EXPECT_TRUE(test, fresh);
	KUNIT_EXPECT_EQ(test, mw, 5600);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(3800, 4750, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_TRUE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(3200, 4200, &last, 5000, &mw, &fresh), 1);
	KUNIT_EXPECT_TRUE(test, fresh);

	/* Stale SMC between 1 Hz updates must not oscillate in either direction. */
	last = 5600;
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(3800, 5600, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_FALSE(test, fresh);
	last = 3800;
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(3200, 3800, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_FALSE(test, fresh);

	/* A fresh 100 ms hardware burst above target steps down at once despite stale low SMC. */
	last = 2800;
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(9000, 2800, &last, 5000, &mw, &fresh), -1);
	KUNIT_EXPECT_TRUE(test, fresh);
	KUNIT_EXPECT_EQ(test, mw, 9000);

	/* Losing whole-package feedback cannot allow hardware-only boosts. */
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(3200, -EIO, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_FALSE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(6200, -EIO, &last, 5000, &mw, &fresh), -1);
	KUNIT_EXPECT_TRUE(test, fresh);

	/* Without SMC, hardware energy drives both down and up cleanly. */
	last = -1;
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(6200, -ENODEV, &last, 5000, &mw, &fresh), -1);
	KUNIT_EXPECT_TRUE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(4700, -ENODEV, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_TRUE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(3200, -ENODEV, &last, 5000, &mw, &fresh), 1);
	KUNIT_EXPECT_TRUE(test, fresh);

	/* With only an SMC, never interpret zero or a retried sample as headroom. */
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(-ENODEV, 0, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_FALSE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(-ENODEV, 5600, &last, 5000, &mw, &fresh), -1);
	KUNIT_EXPECT_TRUE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(-ENODEV, 4200, &last, 5000, &mw, &fresh), 1);
	KUNIT_EXPECT_TRUE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(-ENODEV, 0, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_FALSE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(-ENODEV, -EIO, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_FALSE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(-ENODEV, 4200, &last, 5000, &mw, &fresh), 0);
	KUNIT_EXPECT_FALSE(test, fresh);
	KUNIT_EXPECT_EQ(test, apple_clpc_power_step(-ENODEV, 4100, &last, 5000, &mw, &fresh), 1);
	KUNIT_EXPECT_TRUE(test, fresh);
}

static void apple_clpc_profile_reset_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct device dev = {};
	unsigned int cpu;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	clpc->win_wall = kunit_kcalloc(test, nr_cpu_ids, sizeof(*clpc->win_wall), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clpc->win_wall);
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	clpc->profile = PLATFORM_PROFILE_BALANCED;
	clpc->nr_clusters = 2;
	clpc->stopped = true;
	dev_set_drvdata(&dev, clpc);

	/* Entering low-power resets stale ceilings, win_wall, and cached power readings. */
	for_each_possible_cpu(cpu)
		clpc->win_wall[cpu] = 123456;
	clpc->clusters[0].max_khz = 3936000;
	clpc->clusters[0].power_khz = 3516000;
	clpc->clusters[0].all_core_held = true;
	clpc->clusters[1].max_khz = 2808000;
	clpc->power_mw = 15800;
	clpc->sustained_power_mw = 14200;
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_LOW_POWER), 0);
	KUNIT_EXPECT_TRUE(test, clpc->low_power);
	for_each_possible_cpu(cpu)
		KUNIT_EXPECT_EQ(test, clpc->win_wall[cpu], 0ULL);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].power_khz, 0u);
	KUNIT_EXPECT_FALSE(test, clpc->clusters[0].all_core_held);
	KUNIT_EXPECT_EQ(test, clpc->clusters[1].max_khz, 0u);
	KUNIT_EXPECT_EQ(test, clpc->power_mw, -1);
	KUNIT_EXPECT_EQ(test, clpc->sustained_power_mw, -1);

	/* Redundant low-power set preserves active stepped ceiling, win_wall, and power reading. */
	for_each_possible_cpu(cpu)
		clpc->win_wall[cpu] = 234567;
	clpc->clusters[0].max_khz = 1800000;
	clpc->power_mw = 15500;
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_LOW_POWER), 0);
	KUNIT_EXPECT_TRUE(test, clpc->low_power);
	for_each_possible_cpu(cpu)
		KUNIT_EXPECT_EQ(test, clpc->win_wall[cpu], 234567ULL);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 1800000u);
	KUNIT_EXPECT_EQ(test, clpc->power_mw, 15500);

	/* Leaving low-power clears ceilings, win_wall, and cached power readings. */
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_BALANCED), 0);
	KUNIT_EXPECT_FALSE(test, clpc->low_power);
	for_each_possible_cpu(cpu)
		KUNIT_EXPECT_EQ(test, clpc->win_wall[cpu], 0ULL);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].power_khz, 0u);
	KUNIT_EXPECT_FALSE(test, clpc->clusters[0].all_core_held);
	KUNIT_EXPECT_EQ(test, clpc->clusters[1].max_khz, 0u);
	KUNIT_EXPECT_EQ(test, clpc->power_mw, -1);
	KUNIT_EXPECT_EQ(test, clpc->sustained_power_mw, -1);

	/* Switching between non-low-power profiles leaves state untouched. */
	for_each_possible_cpu(cpu)
		clpc->win_wall[cpu] = 345678;
	clpc->clusters[0].max_khz = 3936000;
	clpc->clusters[0].power_khz = 3516000;
	clpc->clusters[0].all_core_held = true;
	clpc->power_mw = 14000;
	clpc->sustained_power_mw = 13800;
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_PERFORMANCE), 0);
	KUNIT_EXPECT_FALSE(test, clpc->low_power);
	for_each_possible_cpu(cpu)
		KUNIT_EXPECT_EQ(test, clpc->win_wall[cpu], 345678ULL);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 3936000u);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].power_khz, 3516000u);
	KUNIT_EXPECT_TRUE(test, clpc->clusters[0].all_core_held);
	KUNIT_EXPECT_EQ(test, clpc->power_mw, 14000);
	KUNIT_EXPECT_EQ(test, clpc->sustained_power_mw, 13800);

	WRITE_ONCE(apple_clpc_current_profile, PLATFORM_PROFILE_BALANCED);
	free_cpumask_var(clpc->covered);
}

static void apple_clpc_t8140_idle_gpu_wake_test(struct kunit *test)
{
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_wake_test wake;
	struct apple_clpc_idle_timer dummy_timer;

	KUNIT_ASSERT_NOT_NULL(test, gpu);
	KUNIT_ASSERT_NOT_NULL(test, clpc);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	clpc->has_pmc = true;
	clpc->gpu = gpu;
	clpc->hw = &apple_clpc_hw_t8140;

	/* Without per-CPU idle_timers, gpu_demand leaves gpu->wake unset. */
	apple_clpc_gpu_wake_init(clpc);
	KUNIT_EXPECT_PTR_EQ(test, gpu->wake, NULL);
	KUNIT_EXPECT_EQ(test, gpu->wake_delay, 0ul);

	/* With per-CPU idle_timers, T8140 wires a delayed wake (not delay 0). */
	clpc->idle_timers = (__force struct apple_clpc_idle_timer __percpu *)&dummy_timer;
	apple_clpc_gpu_wake_init(clpc);
	KUNIT_EXPECT_PTR_EQ(test, gpu->wake, &clpc->work);
	KUNIT_EXPECT_GT(test, gpu->wake_delay, 0ul);

	/* Delayed wake fires both on cold active edge and repeated active submits. */
	INIT_DELAYED_WORK_ONSTACK(&wake.work, apple_clpc_wake_complete);
	init_completion(&wake.done);
	gpu->wake = &wake.work;
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);

	reinit_completion(&wake.done);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);

	gpu->wake = NULL;
	cancel_delayed_work_sync(&wake.work);
	destroy_delayed_work_on_stack(&wake.work);

	/* Non-gpu_demand SoCs keep immediate (delay 0) cold publication wakes. */
	clpc->hw = &apple_clpc_hw_t8132;
	apple_clpc_gpu_wake_init(clpc);
	KUNIT_EXPECT_PTR_EQ(test, gpu->wake, &clpc->work);
	KUNIT_EXPECT_EQ(test, gpu->wake_delay, 0ul);

	gpu->wake = NULL;
	apple_clpc_gpu_put(gpu);
}

static void apple_clpc_t6031_low_power_test(struct kunit *test)
{
	/*
	 * Operating points of the T6031 (t6031-base.dtsi): the lowest, those
	 * around the limits below, and the highest.
	 */
	struct cpufreq_frequency_table e_table[] = {
		{ .frequency = 1020000 },
		{ .frequency = 2484000 },
		{ .frequency = 2568000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table p_table[] = {
		{ .frequency = 1092000 },
		{ .frequency = 2424000 },
		{ .frequency = 2616000 },
		{ .frequency = 2808000 },
		{ .frequency = 2988000 },
		{ .frequency = 4056000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_policy e_pol = {
		.freq_table = e_table,
		.cpuinfo = { .min_freq = 1020000, .max_freq = 2568000 },
	};
	struct cpufreq_policy p_pol = {
		.freq_table = p_table,
		.cpuinfo = { .min_freq = 1092000, .max_freq = 4056000 },
	};
	struct apple_clpc_work_probe *probe = kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	struct apple_clpc *clpc;
	struct device_node smc_np = {};

	KUNIT_ASSERT_NOT_NULL(test, probe);
	clpc = &probe->clpc;

	/*
	 * Both limits, 2616 MHz (14-inch) and 2808 MHz (16-inch), are P-cluster
	 * operating points, so the P-cluster stops there. They are above the
	 * E-cluster's highest, 2568 MHz, so it is not limited.
	 */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&e_pol, 2616000),
			2568000u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&p_pol, 2616000),
			2616000u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&e_pol, 2808000),
			2568000u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&p_pol, 2808000),
			2808000u);

	/* No Mac has this limit: it is made up to lie between two points and round up. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_low_power_top_khz(&p_pol, 2700000),
			2808000u);

	/* Standalone power-limited low-power queues 100 ms polling once an SMC exists. */
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	clpc->hw = &apple_clpc_hw_generic;
	clpc->low_power_khz = 2808000;
	clpc->low_power_mw = 30000;
	clpc->has_pmc = false;
	clpc->low_power = true;
	clpc->stopped = false;
	apple_clpc_queue(clpc, true);
	flush_delayed_work(&clpc->work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 0);
	clpc->smc_np = &smc_np;
	apple_clpc_queue(clpc, true);
	flush_delayed_work(&clpc->work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 1);
	WRITE_ONCE(clpc->stopped, true);
	cancel_delayed_work_sync(&clpc->work);
	cancel_delayed_work_sync(&clpc->idle_work);
	clpc->smc_np = NULL;
	free_cpumask_var(clpc->covered);
}

static struct cpufreq_policy *
apple_clpc_test_no_policy(const struct apple_clpc_cluster *cl)
{
	return NULL;
}

static void apple_clpc_policy_lifecycle_test(struct kunit *test)
{
	struct apple_clpc_work_probe *probe = kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	struct apple_clpc *clpc;
	struct cpufreq_policy *pol = kunit_kzalloc(test, sizeof(*pol), GFP_KERNEL);
	struct device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	struct apple_clpc_policy_snap snap[APPLE_CLPC_MAX_CLUSTERS] = {};
	unsigned int next_khz = 0;
	unsigned int sib = nr_cpu_ids > 1 ? 1 : 0;

	KUNIT_ASSERT_NOT_NULL(test, probe);
	clpc = &probe->clpc;
	KUNIT_ASSERT_NOT_NULL(test, pol);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->clusters[0].cpus, GFP_KERNEL));
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&pol->related_cpus, GFP_KERNEL));
	dev_set_drvdata(dev, clpc);

	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	freq_constraints_init(&pol->constraints);
	clpc->stopped = true;
	clpc->nr_clusters = 1;
	clpc->clusters[0].policy_cpu = 0;
	cpumask_set_cpu(0, clpc->clusters[0].cpus);
	cpumask_set_cpu(sib, clpc->clusters[0].cpus);
	cpumask_set_cpu(sib, pol->related_cpus);
	clpc->ane_cpu = sib;
	clpc->ane_cluster_khz = 2000000;

	/* Without a registered policy notifier, ANE QoS must not attach. */
	clpc->policy_nb_added = false;
	apple_clpc_ane_cluster(clpc, true, 1000);
	KUNIT_EXPECT_FALSE(test, freq_qos_request_active(&clpc->ane_qos));
	KUNIT_EXPECT_EQ(test, clpc->ane_qos_khz, 0u);

	/*
	 * CPUFREQ_CREATE_POLICY must mark recreation without acquiring
	 * sample_lock or qos_lock (preventing policy->rwsem lock inversion).
	 */
	mutex_lock(&clpc->sample_lock);
	mutex_lock(&clpc->qos_lock);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_policy_notify(&clpc->policy_nb,
						 CPUFREQ_CREATE_POLICY, pol),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 1);
	mutex_unlock(&clpc->qos_lock);
	mutex_unlock(&clpc->sample_lock);

	/*
	 * CPUFREQ_REMOVE_POLICY matches via related_cpus intersection even when
	 * policy_cpu is not in related_cpus, removes QoS and flags reset.
	 */
	KUNIT_ASSERT_GE(test,
			freq_qos_add_request(&pol->constraints,
					     &clpc->clusters[0].max_qos,
					     FREQ_QOS_MAX,
					     FREQ_QOS_MAX_DEFAULT_VALUE),
			0);
	KUNIT_ASSERT_GE(test,
			freq_qos_add_request(&pol->constraints, &clpc->ane_qos,
					     FREQ_QOS_MIN,
					     FREQ_QOS_MIN_DEFAULT_VALUE),
			0);
	clpc->ane_qos_khz = 2000000;
	KUNIT_EXPECT_EQ(test,
			apple_clpc_policy_notify(&clpc->policy_nb,
						 CPUFREQ_REMOVE_POLICY, pol),
			NOTIFY_OK);
	KUNIT_EXPECT_FALSE(test, freq_qos_request_active(&clpc->clusters[0].max_qos));
	KUNIT_EXPECT_TRUE(test, clpc->clusters[0].max_qos_reset);
	KUNIT_EXPECT_FALSE(test, freq_qos_request_active(&clpc->ane_qos));
	KUNIT_EXPECT_EQ(test, clpc->ane_qos_khz, 0u);

	/* Snapshot picker ignores inactive/invalid policies cleanly. */
	clpc->clusters[0].power_busy = APPLE_CLPC_BUSY_PCT;
	clpc->clusters[0].top_khz = 2500000;
	clpc->clusters[0].max_khz = 2500000;
	snap[0].valid = false;
	snap[0].min_freq = 600000;
	snap[0].max_freq = 3000000;
	snap[0].down_khz = 2000000;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step_snap(clpc, snap, -1, &next_khz), -1);
	snap[0].valid = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_profile_step_snap(clpc, snap, -1, &next_khz), 0);
	KUNIT_EXPECT_EQ(test, next_khz, 2000000u);

	/*
	 * CPU online under low power marks policy_recreated without taking
	 * sample_lock or qos_lock (handles new_policy=false reactivation).
	 */
	atomic_set(&clpc->policy_recreated, 0);
	clpc->low_power_khz = 2200000;
	clpc->low_power = true;
	mutex_lock(&clpc->sample_lock);
	mutex_lock(&clpc->qos_lock);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_online(sib, &clpc->cpuhp_node), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 1);
	mutex_unlock(&clpc->qos_lock);
	mutex_unlock(&clpc->sample_lock);

	/*
	 * If CLPC cpuhp ran before cpufreq reactivated an online CPU's policy,
	 * apple_clpc_profile_limit() keeps policy_recreated armed for retry,
	 * and a standalone static-ceiling profile switch schedules clpc->work.
	 */
	clpc->has_pmc = false;
	clpc->low_power_mw = 0;
	clpc->low_power = false;
	clpc->stopped = false;
	cpumask_copy(clpc->covered, cpu_possible_mask);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	cpumask_clear(clpc->clusters[0].cpus);
	cpumask_set_cpu(0, clpc->clusters[0].cpus);
	atomic_set(&clpc->policy_recreated, 0);
	kunit_activate_static_stub(test, apple_clpc_cluster_policy_get,
				   apple_clpc_test_no_policy);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_profile_set(dev, PLATFORM_PROFILE_LOW_POWER),
			0);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 1);
	flush_delayed_work(&clpc->work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 1);
	cancel_delayed_work_sync(&clpc->work);
	cancel_delayed_work_sync(&clpc->idle_work);
	clpc->stopped = true;
	kunit_deactivate_static_stub(test, apple_clpc_cluster_policy_get);

	/* Leaving low power clears an offline cluster's active max_qos ceiling. */
	KUNIT_ASSERT_GE(test,
			freq_qos_add_request(&pol->constraints,
					     &clpc->clusters[0].max_qos,
					     FREQ_QOS_MAX, 2200000),
			0);
	clpc->clusters[0].max_khz = 2200000;
	clpc->low_power = false;
	clpc->power_next = jiffies;
	cpumask_clear(clpc->clusters[0].cpus);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX),
			FREQ_QOS_MAX_DEFAULT_VALUE);
	freq_qos_remove_request(&clpc->clusters[0].max_qos);

	WRITE_ONCE(apple_clpc_current_profile, PLATFORM_PROFILE_BALANCED);
	free_cpumask_var(pol->related_cpus);
	free_cpumask_var(clpc->clusters[0].cpus);
	free_cpumask_var(clpc->covered);
}

static void apple_clpc_float_to_mw_test(struct kunit *test)
{
	/* Zero and subnormals return 0 mW. */
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0x00000000u), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0x007fffffu), 0);

	/* Tiny normal exponents (biased < 87) avoid >=64-bit shift UB and underflow to 0. */
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0x00800000u), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(86u << 23), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(87u << 23), 0);

	/* Normal measurements: 0.5 W -> 500 mW, 15.0 W -> 15000 mW. */
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0x3f000000u), 500);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0x41700000u), 15000);

	/* Large exponents saturate to INT_MAX without signed int overflow. */
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw((148u << 23) | 0x7fffffu), INT_MAX);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(149u << 23), INT_MAX);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(150u << 23), INT_MAX);

	/* Negative, Inf, and NaN return -ENODATA. */
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0x80000000u), -ENODATA);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0xbf800000u), -ENODATA);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0x7f800000u), -ENODATA);
	KUNIT_EXPECT_EQ(test, apple_clpc_float_to_mw(0x7fc00000u), -ENODATA);
}

/*
 * Static standalone low-power ceilings (low_power_mw == 0) do not poll while
 * idle, and s2idle does not offline secondary CPUs. Resuming in low-power
 * clears cached max_khz values, so apple_clpc_resume() must arm a single
 * restore pass to re-populate max_khz and refresh max_qos; resuming in
 * balanced must leave work unqueued.
 */
static void apple_clpc_resume_static_low_power_test(struct kunit *test)
{
	struct apple_clpc_work_probe *probe = kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	struct apple_clpc *clpc;
	struct device dev = {};

	KUNIT_ASSERT_NOT_NULL(test, probe);
	clpc = &probe->clpc;
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	clpc->hw = &apple_clpc_hw_generic;
	clpc->has_pmc = false;
	clpc->low_power_khz = 1950000;
	clpc->low_power_mw = 0;
	clpc->nr_clusters = 2;
	clpc->clusters[0].max_khz = 2064000;
	clpc->clusters[1].max_khz = 1956000;
	clpc->profile = PLATFORM_PROFILE_LOW_POWER;
	clpc->low_power = true;
	clpc->stopped = true;
	dev_set_drvdata(&dev, clpc);

	KUNIT_EXPECT_EQ(test, apple_clpc_resume(&dev), 0);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].max_khz, 0u);
	KUNIT_EXPECT_EQ(test, clpc->clusters[1].max_khz, 0u);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 1);
	flush_delayed_work(&clpc->work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 1);
	WRITE_ONCE(clpc->stopped, true);
	cancel_delayed_work_sync(&clpc->work);
	cancel_delayed_work_sync(&clpc->idle_work);

	/* Resuming outside low-power must not queue unnecessary work. */
	atomic_set(&probe->work_runs, 0);
	atomic_set(&probe->idle_runs, 0);
	clpc->profile = PLATFORM_PROFILE_BALANCED;
	clpc->low_power = false;
	atomic_set(&clpc->policy_recreated, 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_resume(&dev), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 0);
	flush_delayed_work(&clpc->work);
	flush_delayed_work(&clpc->idle_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->idle_runs), 0);
	WRITE_ONCE(clpc->stopped, true);
	cancel_delayed_work_sync(&clpc->work);
	cancel_delayed_work_sync(&clpc->idle_work);

	free_cpumask_var(clpc->covered);
}

static void apple_clpc_smc_profile_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct device_node smc = {}, other = {};
	struct device dev = {};

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	clpc->dev = &dev;
	clpc->smc_np = &smc;
	clpc->profile = PLATFORM_PROFILE_BALANCED;
	scoped_guard(mutex, &apple_clpc_clients_lock)
		list_add_tail(&clpc->list, &apple_clpc_providers);

	KUNIT_EXPECT_EQ(test, apple_clpc_smc_profile(&smc), -ENODEV);
	scoped_guard(mutex, &apple_clpc_clients_lock)
		clpc->profile_registered = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_smc_profile(NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, apple_clpc_smc_profile(&other), -ENODEV);
	KUNIT_EXPECT_EQ(test, apple_clpc_smc_profile(&smc),
			PLATFORM_PROFILE_BALANCED);
	WRITE_ONCE(clpc->profile, PLATFORM_PROFILE_LOW_POWER);
	KUNIT_EXPECT_EQ(test, apple_clpc_smc_profile(&smc),
			PLATFORM_PROFILE_LOW_POWER);
	WRITE_ONCE(clpc->profile, PLATFORM_PROFILE_PERFORMANCE);
	KUNIT_EXPECT_EQ(test, apple_clpc_smc_profile(&smc),
			PLATFORM_PROFILE_PERFORMANCE);
	scoped_guard(mutex, &apple_clpc_clients_lock)
		list_del_init(&clpc->list);
	KUNIT_EXPECT_EQ(test, apple_clpc_smc_profile(&smc), -ENODEV);
}

static void apple_clpc_gpu_profile_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kunit_kzalloc(test, sizeof(*gpu), GFP_KERNEL);
	struct device dev = {};

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	mutex_init(&clpc->idle_lock);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	spin_lock_init(&gpu->lock);
	gpu->profile = PLATFORM_PROFILE_BALANCED;
	INIT_LIST_HEAD(&clpc->list);
	clpc->dev = &dev;
	clpc->hw = &apple_clpc_hw_generic;
	clpc->gpu = gpu;
	clpc->stopped = true;
	clpc->profile = PLATFORM_PROFILE_BALANCED;
	dev_set_drvdata(&dev, clpc);

	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_profile(NULL), PLATFORM_PROFILE_BALANCED);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_profile(gpu), PLATFORM_PROFILE_BALANCED);

	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_LOW_POWER), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_profile(gpu), PLATFORM_PROFILE_LOW_POWER);

	/* high_power is false so performance does not require a live SMC write here. */
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_PERFORMANCE), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_profile(gpu), PLATFORM_PROFILE_PERFORMANCE);

	/* Failed High Power SMC write must leave the mirrored profile unchanged. */
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_BALANCED), 0);
	clpc->high_power = true;
	KUNIT_EXPECT_LT(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_PERFORMANCE), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_profile(gpu), PLATFORM_PROFILE_BALANCED);
	clpc->high_power = false;

	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_PERFORMANCE), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_profile(gpu), PLATFORM_PROFILE_PERFORMANCE);

	/*
	 * Unbind resets the mirrored profile back to balanced on the lingering handle.
	 * apple_clpc_stop() frees clpc->covered via apple_clpc_free_clusters().
	 */
	apple_clpc_stop(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_profile(gpu), PLATFORM_PROFILE_BALANCED);
}

static void apple_clpc_active_profile_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct device dev = {};

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	mutex_init(&clpc->idle_lock);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	INIT_LIST_HEAD(&clpc->list);
	clpc->dev = &dev;
	clpc->hw = &apple_clpc_hw_generic;
	clpc->stopped = true;
	clpc->profile = PLATFORM_PROFILE_BALANCED;
	dev_set_drvdata(&dev, clpc);

	/* Works standalone even when no GPU CLPC handle exists. */
	KUNIT_EXPECT_EQ(test, apple_clpc_active_profile(), PLATFORM_PROFILE_BALANCED);
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_LOW_POWER), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_active_profile(), PLATFORM_PROFILE_LOW_POWER);
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_PERFORMANCE), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_active_profile(), PLATFORM_PROFILE_PERFORMANCE);

	/* Failed High Power SMC write leaves the mirrored profile unchanged. */
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_BALANCED), 0);
	clpc->high_power = true;
	KUNIT_EXPECT_LT(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_PERFORMANCE), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_active_profile(), PLATFORM_PROFILE_BALANCED);
	clpc->high_power = false;

	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(&dev, PLATFORM_PROFILE_LOW_POWER), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_active_profile(), PLATFORM_PROFILE_LOW_POWER);
	apple_clpc_stop(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_active_profile(), PLATFORM_PROFILE_BALANCED);
}

static bool apple_clpc_adapter_test_drop_buic;
static bool apple_clpc_adapter_test_bad_pstr;
static int apple_clpc_adapter_test_key_err;

static int apple_clpc_test_adapter_key_info(struct apple_smc *smc, smc_key key,
					    struct apple_smc_key_info *info)
{
	if (apple_clpc_adapter_test_key_err)
		return apple_clpc_adapter_test_key_err;
	memset(info, 0, sizeof(*info));
	info->flags = APPLE_SMC_READABLE;
	if (key == SMC_KEY(CHIS) || key == SMC_KEY(ACPW)) {
		info->size = sizeof(u32);
		info->type_code = _SMC_KEY("ui32");
		return 0;
	}
	if (key == SMC_KEY(BUIC)) {
		if (apple_clpc_adapter_test_drop_buic)
			return -EIO;
		info->size = sizeof(u8);
		info->type_code = _SMC_KEY("ui8 ");
		return 0;
	}
	if (key == SMC_KEY(PSTR)) {
		info->size = sizeof(u32);
		info->type_code = apple_clpc_adapter_test_bad_pstr ?
				  _SMC_KEY("ui32") : _SMC_KEY("flt ");
		return 0;
	}
	return -ENOENT;
}

static void apple_clpc_adapter_key_validation_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct device_node smc_np = {};
	struct apple_smc *dummy_smc = (struct apple_smc *)0x1234;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	clpc->smc_np = &smc_np;
	clpc->smc = dummy_smc;
	apple_clpc_adapter_test_drop_buic = false;
	apple_clpc_adapter_test_bad_pstr = false;
	apple_clpc_adapter_test_key_err = 0;
	kunit_activate_static_stub(test, apple_clpc_smc_key_info,
				   apple_clpc_test_adapter_key_info);

	/* Transient SMC errors must not permanently disable validation. */
	apple_clpc_adapter_test_key_err = -EBUSY;
	KUNIT_EXPECT_FALSE(test, apple_clpc_validate_adapter_keys(clpc));
	KUNIT_EXPECT_FALSE(test, clpc->adapter_keys_checked);
	apple_clpc_adapter_test_key_err = -EAGAIN;
	KUNIT_EXPECT_FALSE(test, apple_clpc_validate_adapter_keys(clpc));
	KUNIT_EXPECT_FALSE(test, clpc->adapter_keys_checked);
	apple_clpc_adapter_test_key_err = -ETIMEDOUT;
	KUNIT_EXPECT_FALSE(test, apple_clpc_validate_adapter_keys(clpc));
	KUNIT_EXPECT_FALSE(test, clpc->adapter_keys_checked);
	apple_clpc_adapter_test_key_err = 0;

	/* Laptop with CHIS, ACPW, BUIC, and flt PSTR enables adapter cap. */
	KUNIT_EXPECT_TRUE(test, apple_clpc_validate_adapter_keys(clpc));
	KUNIT_EXPECT_TRUE(test, clpc->adapter_keys_checked);
	KUNIT_EXPECT_TRUE(test, clpc->adapter_keys_supported);

	/* Desktop without BUIC (-EIO from SMC) disables adapter cap on first check. */
	clpc->adapter_keys_checked = false;
	clpc->adapter_keys_supported = false;
	apple_clpc_adapter_test_drop_buic = true;
	KUNIT_EXPECT_FALSE(test, apple_clpc_validate_adapter_keys(clpc));
	KUNIT_EXPECT_TRUE(test, clpc->adapter_keys_checked);
	KUNIT_EXPECT_FALSE(test, clpc->adapter_keys_supported);

	/* Non-flt PSTR is rejected and latched. */
	clpc->adapter_keys_checked = false;
	clpc->adapter_keys_supported = false;
	apple_clpc_adapter_test_drop_buic = false;
	apple_clpc_adapter_test_bad_pstr = true;
	KUNIT_EXPECT_FALSE(test, apple_clpc_validate_adapter_keys(clpc));
	KUNIT_EXPECT_TRUE(test, clpc->adapter_keys_checked);
	apple_clpc_adapter_test_bad_pstr = false;
}

static void apple_clpc_adapter_cap_policy_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kunit_kzalloc(test, sizeof(*gpu), GFP_KERNEL);
	struct device_node smc_np = {};
	struct apple_clpc_policy_snap snap[APPLE_CLPC_MAX_CLUSTERS] = {};
	unsigned int target_140, target_70, floor_140, delta_140, khz = 0;
	int step, pick;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	clpc->gpu = gpu;
	clpc->smc_np = &smc_np;
	clpc->low_power_khz = 2800000;
	clpc->low_power_mw = 15000;
	clpc->gpu_power_cap = true;
	clpc->has_pmc = true;
	clpc->nr_clusters = 2;

	/* Target math and bounds: 92% of ACPW, invalid/out-of-range -> 0. */
	target_140 = apple_clpc_adapter_target_mw(140000);
	target_70 = apple_clpc_adapter_target_mw(70000);
	KUNIT_EXPECT_EQ(test, target_140, 128800u);
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_target_mw(100000), 92000u);
	KUNIT_EXPECT_EQ(test, target_70, 64400u);
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_target_mw(0), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_target_mw(1000), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_target_mw(1000000), 0u);

	/* SoC hysteresis: engage <= 25%, stay active 26..29%, release >= 30% or AC off. */
	KUNIT_EXPECT_FALSE(test, apple_clpc_adapter_should_cap(false, true, 26, 140000));
	KUNIT_EXPECT_TRUE(test, apple_clpc_adapter_should_cap(false, true, 25, 140000));
	KUNIT_EXPECT_TRUE(test, apple_clpc_adapter_should_cap(true, true, 29, 140000));
	KUNIT_EXPECT_FALSE(test, apple_clpc_adapter_should_cap(true, true, 30, 140000));
	KUNIT_EXPECT_FALSE(test, apple_clpc_adapter_should_cap(true, false, 20, 140000));
	KUNIT_EXPECT_FALSE(test, apple_clpc_adapter_should_cap(true, true, 20, 0));

	/* Deadband: > target steps down, < 90% steps up, [90%..100%] holds. */
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_step_dir(135000, target_140), -1);
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_step_dir(125000, target_140), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_step_dir(110000, target_140), 1);

	/* Light GPU load (<= floor) leaves GPU uncapped and spills straight to CPUs. */
	clpc->adapter_cap_active = true;
	clpc->adapter_target_mw = target_140;
	floor_140 = apple_clpc_adapter_gpu_floor_mw(target_140);
	delta_140 = apple_clpc_adapter_gpu_delta_mw(target_140);
	gpu->active = true;
	gpu->power_mw = 3000;
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_gpu_down(clpc, -1), -1);
	KUNIT_EXPECT_EQ(test, clpc->adapter_gpu_cap_mw, 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 0u);

	/* GPU-first shedding seeded from live gpu->power_mw (80 W). */
	gpu->power_mw = 80000;

	step = apple_clpc_adapter_gpu_down(clpc, -1);
	KUNIT_EXPECT_EQ(test, step, 0);
	KUNIT_EXPECT_EQ(test, clpc->adapter_gpu_cap_mw, 80000u - delta_140);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 80000u - delta_140);
	KUNIT_EXPECT_GT(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 0u);
	KUNIT_EXPECT_TRUE(test, apple_clpc_adapter_limited(clpc));

	/* Walk GPU cap down to floor; next step spills over to busy CPU cluster only. */
	while (clpc->adapter_gpu_cap_mw > floor_140)
		KUNIT_EXPECT_EQ(test, apple_clpc_adapter_gpu_down(clpc, -1), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_gpu_down(clpc, -1), -1);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL),
			(unsigned int)APPLE_CLPC_GPU_CAP_MAX_LEVEL);

	/* Cluster 0 idle, Cluster 1 busy -> only Cluster 1 steps down. */
	snap[0] = (struct apple_clpc_policy_snap){
		.valid = true, .min_freq = 1000000, .max_freq = 4000000,
		.adapter_down_khz = 3600000, .adapter_up_khz = 4000000,
	};
	snap[1] = (struct apple_clpc_policy_snap){
		.valid = true, .min_freq = 1000000, .max_freq = 4200000,
		.adapter_down_khz = 3800000, .adapter_up_khz = 4200000,
	};
	clpc->clusters[0].busy = 10;
	clpc->clusters[1].busy = 90;
	pick = apple_clpc_pick_adapter_step_snap(clpc, snap, -1, &khz);
	KUNIT_EXPECT_EQ(test, pick, 1);
	KUNIT_EXPECT_EQ(test, khz, 3800000u);
	clpc->clusters[1].adapter_khz = khz;

	/* Recovery: CPU cluster steps back up first, then GPU steps up to clear. */
	pick = apple_clpc_pick_adapter_step_snap(clpc, snap, 1, &khz);
	KUNIT_EXPECT_EQ(test, pick, 1);
	KUNIT_EXPECT_EQ(test, khz, 0u);
	clpc->clusters[1].adapter_khz = khz;
	KUNIT_EXPECT_EQ(test, apple_clpc_pick_adapter_step_snap(clpc, snap, 1, &khz), -1);

	while (clpc->adapter_gpu_cap_mw)
		apple_clpc_adapter_gpu_up(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 0u);
	KUNIT_EXPECT_FALSE(test, apple_clpc_adapter_limited(clpc));

	/* Adapter wattage swap (140 W -> 70 W) clamps existing GPU cap immediately. */
	clpc->adapter_gpu_cap_mw = 100000;
	clpc->adapter_target_mw = target_70;
	KUNIT_EXPECT_EQ(test, apple_clpc_adapter_gpu_down(clpc, 0), 0);
	KUNIT_EXPECT_EQ(test, clpc->adapter_gpu_cap_mw, target_70);

	/* Coexistence with low-power cap: stricter wins, leaving low-power keeps adapter. */
	clpc->low_power = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, 0), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 15000u);
	clpc->low_power = false;
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_cap_down(clpc, 0), 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), target_70);

	/* Clear releases everything cleanly. */
	apple_clpc_adapter_clear(clpc);
	KUNIT_EXPECT_FALSE(test, clpc->adapter_cap_active);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 0u);
}

struct apple_clpc_adapter_stub_state {
	int state_ret;
	bool soc_valid_on_err;
	bool ac_online;
	u8 soc;
	unsigned int acpw_mw;
	int pstr_mw;
};

static struct apple_clpc_adapter_stub_state apple_clpc_adapter_stub;

static int apple_clpc_test_read_adapter_state(struct apple_clpc *clpc,
					      bool *ac_online, u8 *soc,
					      unsigned int *acpw_mw)
{
	if (apple_clpc_adapter_stub.state_ret) {
		if (apple_clpc_adapter_stub.soc_valid_on_err)
			*soc = apple_clpc_adapter_stub.soc;
		return apple_clpc_adapter_stub.state_ret;
	}
	*ac_online = apple_clpc_adapter_stub.ac_online;
	*soc = apple_clpc_adapter_stub.soc;
	*acpw_mw = apple_clpc_adapter_stub.acpw_mw;
	return 0;
}

static int apple_clpc_test_read_pstr_mw(struct apple_clpc *clpc)
{
	return apple_clpc_adapter_stub.pstr_mw;
}

static void apple_clpc_adapter_profile_limit_test(struct kunit *test)
{
	struct apple_clpc_work_probe *probe = kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kunit_kzalloc(test, sizeof(*gpu), GFP_KERNEL);
	struct device_node smc_np = {};
	struct device dev = {};
	struct apple_clpc *clpc;
	unsigned long now;

	KUNIT_ASSERT_NOT_NULL(test, probe);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	clpc = &probe->clpc;
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->clusters[0].cpus, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	clpc->hw = &apple_clpc_hw_generic;
	clpc->smc_np = &smc_np;
	clpc->gpu = gpu;
	clpc->adapter_keys_checked = true;
	clpc->adapter_keys_supported = true;
	clpc->nr_clusters = 1;
	gpu->active = true;
	gpu->power_mw = 80000;
	dev_set_drvdata(&dev, clpc);

	kunit_activate_static_stub(test, apple_clpc_read_adapter_state,
				   apple_clpc_test_read_adapter_state);
	kunit_activate_static_stub(test, apple_clpc_read_pstr_mw,
				   apple_clpc_test_read_pstr_mw);

	/* Healthy battery stays idle and backs off polling to IDLE_MS (30 s). */
	apple_clpc_adapter_stub = (struct apple_clpc_adapter_stub_state){
		.ac_online = true, .soc = 80, .acpw_mw = 0, .pstr_mw = 150000,
	};
	clpc->power_next = jiffies;
	clpc->adapter_next = jiffies;
	now = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_FALSE(test, clpc->adapter_cap_active);
	KUNIT_EXPECT_EQ(test, clpc->adapter_soc, (u8)80);
	KUNIT_EXPECT_GE(test, (long)(clpc->adapter_next - now),
			(long)msecs_to_jiffies(APPLE_CLPC_ADAPTER_IDLE_MS - 100));

	/* Low battery + overload engages cap immediately at 1 s cadence. */
	apple_clpc_adapter_stub = (struct apple_clpc_adapter_stub_state){
		.ac_online = true, .soc = 25, .acpw_mw = 140000, .pstr_mw = 145000,
	};
	clpc->power_next = jiffies;
	clpc->adapter_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_TRUE(test, clpc->adapter_cap_active);
	KUNIT_EXPECT_GT(test, clpc->adapter_gpu_cap_mw, 0u);
	KUNIT_EXPECT_TRUE(test, apple_clpc_adapter_limited(clpc));

	/* Offline cluster drops its adapter ceiling instead of staying stuck limited. */
	clpc->clusters[0].adapter_khz = 3000000;
	clpc->power_next = jiffies;
	clpc->adapter_next = jiffies + HZ;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].adapter_khz, 0u);

	/* Fast release: load drops below 50% of target -> clears caps in 1 tick. */
	apple_clpc_adapter_stub.pstr_mw = 40000;
	clpc->clusters[0].adapter_khz = 3000000;
	clpc->power_next = jiffies;
	clpc->adapter_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_TRUE(test, clpc->adapter_cap_active);
	KUNIT_EXPECT_EQ(test, clpc->adapter_gpu_cap_mw, 0u);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].adapter_khz, 0u);
	KUNIT_EXPECT_FALSE(test, apple_clpc_adapter_limited(clpc));

	/* Transient read errors / PD blip hold cap for 2 ticks, clear on 3rd. */
	apple_clpc_adapter_stub.pstr_mw = 145000;
	clpc->power_next = jiffies;
	clpc->adapter_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_TRUE(test, apple_clpc_adapter_limited(clpc));

	apple_clpc_adapter_stub.state_ret = -ENODATA;
	apple_clpc_adapter_stub.soc_valid_on_err = false;
	clpc->power_next = jiffies;
	clpc->adapter_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_TRUE(test, clpc->adapter_cap_active);
	KUNIT_EXPECT_EQ(test, clpc->adapter_errors, (u8)1);
	KUNIT_EXPECT_EQ(test, clpc->adapter_soc, (u8)25);

	/* Valid BUIC with out-of-range ACPW (-ENODATA) still refreshes adapter_soc. */
	apple_clpc_adapter_stub.soc_valid_on_err = true;
	apple_clpc_adapter_stub.soc = 26;
	clpc->power_next = jiffies;
	clpc->adapter_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_TRUE(test, clpc->adapter_cap_active);
	KUNIT_EXPECT_EQ(test, clpc->adapter_errors, (u8)2);
	KUNIT_EXPECT_EQ(test, clpc->adapter_soc, (u8)26);

	apple_clpc_adapter_stub.soc = 30;
	clpc->power_next = jiffies;
	clpc->adapter_next = jiffies;
	now = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_FALSE(test, clpc->adapter_cap_active);
	KUNIT_EXPECT_FALSE(test, apple_clpc_adapter_limited(clpc));
	KUNIT_EXPECT_EQ(test, clpc->adapter_soc, (u8)30);
	KUNIT_EXPECT_GE(test, (long)(clpc->adapter_next - now),
			(long)msecs_to_jiffies(APPLE_CLPC_ADAPTER_IDLE_MS - 100));

	/* Standalone CLPC (!has_pmc) queues deferrable idle_work when supported
	 * and leaves gpu->wake unset and apple_clpc_gpu_has_demand() false.
	 */
	clpc->has_pmc = false;
	apple_clpc_gpu_wake_init(clpc);
	KUNIT_EXPECT_NULL(test, clpc->gpu->wake);
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_has_demand(NULL));
	KUNIT_EXPECT_FALSE(test, apple_clpc_gpu_has_demand(clpc->gpu));
	clpc->gpu->has_demand = true;
	KUNIT_EXPECT_TRUE(test, apple_clpc_gpu_has_demand(clpc->gpu));
	clpc->gpu->has_demand = false;
	apple_clpc_queue(clpc, true);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->idle_work));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->work));
	cancel_delayed_work_sync(&clpc->idle_work);

	/* Standalone CLPC stops polling once desktop opt-out is latched. */
	clpc->adapter_keys_supported = false;
	apple_clpc_queue(clpc, true);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->idle_work));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->work));

	/* Standalone CLPC resume with a held adapter ceiling schedules a refresh pass. */
	clpc->adapter_keys_supported = true;
	clpc->clusters[0].adapter_khz = 3000000;
	clpc->stopped = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_resume(&dev), 0);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].adapter_khz, 0u);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 1);
	flush_delayed_work(&clpc->work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 1);

	WRITE_ONCE(clpc->stopped, true);
	cancel_delayed_work_sync(&clpc->work);
	cancel_delayed_work_sync(&clpc->idle_work);
	free_cpumask_var(clpc->clusters[0].cpus);
	free_cpumask_var(clpc->covered);
}

static void apple_clpc_ecluster_map_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_hw *zero_fabric_hw = kunit_kzalloc(test, sizeof(*zero_fabric_hw),
							     GFP_KERNEL);
	struct apple_clpc_cluster *cl = kunit_kzalloc(test, sizeof(*cl), GFP_KERNEL);
	unsigned int q;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, zero_fabric_hw);
	KUNIT_ASSERT_NOT_NULL(test, cl);
	clpc->hw = &apple_clpc_hw_t6041;
	clpc->max_capacity_dmips = 1024;
	cl->capacity_dmips = 668;

	/* T6041 true E-cluster keeps the 3-sample sustain streak even at 80%. */
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->streak, 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->streak, 2u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 0u);

	/* On the 3rd busy sample, E-cluster uses gentler DCS {0,1,3,3} / SOC {0,0,1,1}. */
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 20);
	KUNIT_EXPECT_EQ(test, cl->streak, 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 0u);

	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 0u);

	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 1u);

	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 1u);

	/* Opted-in SoCs with a 0 fabric map are never raised above hw->map. */
	*zero_fabric_hw = apple_clpc_hw_t6041;
	for (q = 0; q < APPLE_CLPC_LEVELS; q++)
		zero_fabric_hw->map[APPLE_CLPC_SOC][q] = 0;
	clpc->hw = zero_fabric_hw;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 0u);

	/* Sibling opted-in SoCs (T8132, T6040, T8142) keep E-cluster clamping. */
	clpc->hw = &apple_clpc_hw_t6040;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 1u);

	memset(cl, 0, sizeof(*cl));
	cl->capacity_dmips = 754;
	clpc->hw = &apple_clpc_hw_t8132;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 0u);
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 1u);

	memset(cl, 0, sizeof(*cl));
	cl->capacity_dmips = 671;
	clpc->hw = &apple_clpc_hw_t8142;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 0u);
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 1u);

	/* P-cluster stays completely untouched: 1-sample lift and full DCS 5 / SOC 3. */
	memset(cl, 0, sizeof(*cl));
	cl->capacity_dmips = 1024;
	clpc->hw = &apple_clpc_hw_t6041;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->streak, 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 3u);

	/* Missing or symmetric capacity stays on the full table. */
	memset(cl, 0, sizeof(*cl));
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->streak, 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 3u);

	/*
	 * T8140 (2P+4E, map DCS {1,2,3,4} / SOC {0,0,0,0}, pmp_backoff=true)
	 * is opted out so its 4-core E-cluster (712 vs 1024) still reaches
	 * DCS 4 at top frequency while keeping the 3-sample sustain streak in
	 * the lower half and leaving fabric at 0.
	 */
	memset(cl, 0, sizeof(*cl));
	cl->capacity_dmips = 712;
	clpc->hw = &apple_clpc_hw_t8140;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->streak, 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 4u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 0u);

	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 0u);

	cl->streak = 0;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, cl->streak, 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 0u);
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, cl->streak, 2u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 0u);
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, cl->streak, 3u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 2u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 0u);

	/*
	 * T6050 M-cluster (794 vs 1024) is opted out of the E-cluster map:
	 * it lifts on the 1st busy sample, uses the full P/M table, and
	 * honors apple,cpu-busy-floor (e.g. J775c DCS 6 / SOC 3).
	 */
	memset(cl, 0, sizeof(*cl));
	cl->capacity_dmips = 794;
	clpc->hw = &apple_clpc_hw_t6050;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->streak, 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 2u);

	clpc->cpu_top_set = true;
	clpc->cpu_top[APPLE_CLPC_DCS] = 6;
	clpc->cpu_top[APPLE_CLPC_SOC] = 3;
	cl->streak = 0;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->streak, 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 3u);
	clpc->cpu_top_set = false;

	/* T8152 (800 vs 1024) is opted out and stays on the full table. */
	memset(cl, 0, sizeof(*cl));
	cl->capacity_dmips = 800;
	clpc->hw = &apple_clpc_hw_t8152;
	apple_clpc_cluster_step(clpc, cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, cl->streak, 1u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_DCS], 7u);
	KUNIT_EXPECT_EQ(test, cl->request[APPLE_CLPC_SOC], 4u);
}

static void apple_clpc_gpu_noop_wake_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kzalloc_obj(*gpu);
	struct apple_clpc_hw hw = apple_clpc_hw_t6041;
	struct apple_clpc_ane ane = {};
	struct apple_clpc_wake_test wake;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	kref_init(&gpu->ref);
	spin_lock_init(&gpu->lock);
	spin_lock_init(&ane.lock);
	INIT_DELAYED_WORK(&wake.work, apple_clpc_wake_complete);
	init_completion(&wake.done);

	hw.gpu_busy[APPLE_CLPC_DCS][0] = 0;
	hw.gpu_busy[APPLE_CLPC_DCS][1] = 2;
	hw.gpu_busy[APPLE_CLPC_DCS][2] = 4;
	hw.gpu_busy[APPLE_CLPC_DCS][3] = 5;
	hw.gpu_busy[APPLE_CLPC_SOC][3] = 3;
	hw.gpu_busy_mid = 160;
	hw.gpu_busy_high = 500;
	hw.gpu_busy_top = 800;

	clpc->has_pmc = true;
	clpc->hw = &hw;
	clpc->gpu = gpu;
	clpc->ane = &ane;
	apple_clpc_gpu_wake_init(clpc);
	gpu->wake = &wake.work;

	/* Cold boot (!busy_valid) still wakes immediately. */
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);
	cancel_delayed_work_sync(&wake.work);

	/* Light paced submit (busy < mid, level == 0, ANE idle) skips no-op wake. */
	apple_clpc_gpu_set_busy(gpu, 20);
	gpu->level = 0;
	apple_clpc_gpu_set_active(gpu, false);
	reinit_completion(&wake.done);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&wake.work));
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&wake.done,
							  msecs_to_jiffies(20)), 0ul);

	/* Crossing busy >= mid while already active wakes the sampler at once. */
	apple_clpc_gpu_set_busy(gpu, 200);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);
	cancel_delayed_work_sync(&wake.work);

	/* Clearing busy_valid while already active after a skipped wake also wakes. */
	apple_clpc_gpu_set_busy(gpu, 20);
	gpu->level = 0;
	apple_clpc_gpu_set_active(gpu, false);
	reinit_completion(&wake.done);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&wake.work));
	apple_clpc_gpu_clear_busy(gpu);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);
	cancel_delayed_work_sync(&wake.work);

	/* Non-zero hysteresis level still wakes on cold active edge. */
	apple_clpc_gpu_set_busy(gpu, 20);
	gpu->level = 1;
	apple_clpc_gpu_set_active(gpu, false);
	reinit_completion(&wake.done);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);
	cancel_delayed_work_sync(&wake.work);

	/* Active ANE overlap still wakes on cold active edge. */
	gpu->level = 0;
	apple_clpc_gpu_set_active(gpu, false);
	apple_clpc_ane_set_active(&ane, true);
	reinit_completion(&wake.done);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);
	cancel_delayed_work_sync(&wake.work);
	apple_clpc_ane_set_active(&ane, false);

	/* Non-zero level-0 ladder (e.g. DCS 1) never skips cold active wake. */
	hw.gpu_busy[APPLE_CLPC_DCS][0] = 1;
	apple_clpc_gpu_wake_init(clpc);
	gpu->wake = &wake.work;
	apple_clpc_gpu_set_active(gpu, false);
	reinit_completion(&wake.done);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);
	cancel_delayed_work_sync(&wake.work);

	/* Without a DT ladder, cold active wake is never skipped. */
	clpc->hw = &apple_clpc_hw_t6041;
	apple_clpc_gpu_wake_init(clpc);
	gpu->wake = &wake.work;
	apple_clpc_gpu_set_active(gpu, false);
	reinit_completion(&wake.done);
	apple_clpc_gpu_set_active(gpu, true);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wake.done, HZ), 0ul);

	gpu->wake = NULL;
	cancel_delayed_work_sync(&wake.work);
	apple_clpc_gpu_put(gpu);
}

static void apple_clpc_slow_delay_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct device_node smc_np = {};
	unsigned long now = jiffies;
	unsigned long power_max = max(msecs_to_jiffies(APPLE_CLPC_POWER_MS), 1UL);
	unsigned long adapter_max =
		max(msecs_to_jiffies(APPLE_CLPC_ADAPTER_STEP_MS), 1UL);

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	clpc->nr_clusters = 2;

	/* No active slow limiter -> 0 (no timed idle wakeup). */
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), 0UL);

	/* Board ceiling held -> wakes at power_next, clamped to [1, POWER_MS]. */
	clpc->has_all_core = true;
	clpc->clusters[0].max_khz = 3000000;
	clpc->power_next = now + max(power_max / 2, 1UL);
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now),
			max(power_max / 2, 1UL));
	clpc->power_next = now;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), 1UL);
	clpc->power_next = now + power_max + HZ;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), power_max);
	clpc->clusters[0].max_khz = 0;
	clpc->has_all_core = false;

	/* Adapter-limited only (GPU cap or CPU adapter_khz) -> max(power_next, adapter_next). */
	clpc->adapter_gpu_cap_mw = 60000;
	clpc->power_next = now + power_max;
	clpc->adapter_next = now + adapter_max;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), adapter_max);
	clpc->adapter_gpu_cap_mw = 0;
	clpc->clusters[0].adapter_khz = 3000000;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), adapter_max);
	clpc->power_next = now + adapter_max;
	clpc->adapter_next = now + power_max;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), adapter_max);
	clpc->power_next = now;
	clpc->adapter_next = now;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), 1UL);
	clpc->adapter_next = now + adapter_max + 5 * HZ;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), adapter_max);
	clpc->clusters[0].adapter_khz = 0;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), 0UL);
	clpc->adapter_gpu_cap_mw = 60000;

	/* Low-power package target (100 ms) takes precedence over 1000 ms adapter cap. */
	clpc->low_power_khz = 2808000;
	clpc->low_power_mw = 30000;
	clpc->smc_np = &smc_np;
	clpc->low_power = true;
	clpc->power_next = now + power_max;
	clpc->adapter_next = now + adapter_max;
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, now), power_max);
}

/* The M5 Air's P cluster, as cpufreq has it. */
static struct cpufreq_frequency_table apple_clpc_t8142_p_table[] = {
	{ .frequency = 300000 },
	{ .frequency = 1308000 },
	{ .frequency = 2220000 },
	{ .frequency = 4464000 },
	{ .frequency = CPUFREQ_TABLE_END },
};

static struct cpufreq_policy *apple_clpc_test_thermal_policy;

static struct cpufreq_policy *
apple_clpc_test_thermal_policy_get(const struct apple_clpc_cluster *cl)
{
	if (apple_clpc_test_thermal_policy)
		kobject_get(&apple_clpc_test_thermal_policy->kobj);
	return apple_clpc_test_thermal_policy;
}

static void apple_clpc_test_thermal_policy_release(struct kobject *kobj)
{
}

static const struct kobj_type apple_clpc_test_thermal_policy_ktype = {
	.release = apple_clpc_test_thermal_policy_release,
};

/* The SMC's "Thermal pressure initiated Sleep", as macsmc passes it on. */
static void apple_clpc_test_thermal_demand(struct apple_clpc *clpc)
{
	clpc->thermal_nb.notifier_call(&clpc->thermal_nb, APPLE_SMC_THERMAL_SLEEP_DEMAND, NULL);
}

static void apple_clpc_test_thermal_expire(struct apple_clpc *clpc)
{
	clpc->thermal_until = jiffies;
}

/*
 * The fanless M5 Air under a load its case can't get rid of: the SMC asks for a
 * sleep, and cuts the power if nothing gets cooler. CPUs and GPU slow down at
 * once, whatever the profile, stay slow for the hold time and come back.
 */
static void apple_clpc_thermal_demand_test(struct kunit *test)
{
	struct apple_clpc_work_probe *probe = kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	struct cpufreq_policy *pol = kunit_kzalloc(test, sizeof(*pol), GFP_KERNEL);
	struct apple_clpc_gpu *gpu = kunit_kzalloc(test, sizeof(*gpu), GFP_KERNEL);
	struct device *dev = kunit_device_register(test, "apple-clpc-thermal-test");
	struct device_node smc_np = {};
	struct apple_clpc *clpc;
	unsigned int max_level;

	KUNIT_ASSERT_NOT_NULL(test, probe);
	KUNIT_ASSERT_NOT_NULL(test, pol);
	KUNIT_ASSERT_NOT_NULL(test, gpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	clpc = &probe->clpc;
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->clusters[0].cpus, GFP_KERNEL));
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&pol->cpus, GFP_KERNEL));

	init_rwsem(&pol->rwsem);
	kobject_init(&pol->kobj, &apple_clpc_test_thermal_policy_ktype);
	freq_constraints_init(&pol->constraints);
	cpumask_set_cpu(0, pol->cpus);
	pol->freq_table = apple_clpc_t8142_p_table;
	pol->cpuinfo.min_freq = 300000;
	pol->cpuinfo.max_freq = 4464000;
	apple_clpc_test_thermal_policy = pol;
	kunit_activate_static_stub(test, apple_clpc_cluster_policy_get,
				   apple_clpc_test_thermal_policy_get);

	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	mutex_init(&clpc->idle_lock);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	dev_set_drvdata(dev, clpc);
	clpc->dev = dev;
	clpc->hw = &apple_clpc_hw_t8142;
	clpc->smc_np = &smc_np;
	clpc->adapter_keys_checked = true;
	clpc->low_power_khz = apple_clpc_hw_t8142.low_power_khz;
	clpc->low_power_mw = 9000;
	clpc->gpu_power_cap = true;
	clpc->gpu = gpu;
	clpc->policy_nb_added = true;
	clpc->nr_clusters = 1;
	cpumask_copy(clpc->covered, cpu_possible_mask);
	cpumask_set_cpu(0, clpc->clusters[0].cpus);
	clpc->thermal_until = jiffies;
	apple_clpc_thermal_nb_register(clpc);
	KUNIT_EXPECT_EQ(test, clpc->thermal_nb_added, IS_REACHABLE(CONFIG_MFD_MACSMC));

	/* Balanced, and cool: no limits, and no timed work to look for any. */
	clpc->power_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX),
			FREQ_QOS_MAX_DEFAULT_VALUE);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, jiffies), 0UL);

	/* The request wakes the sampler, whose next pass is not due yet. */
	clpc->power_next = jiffies + 10 * HZ;
	apple_clpc_test_thermal_demand(clpc);
	flush_delayed_work(&clpc->work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 1);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 2250u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, &max_level),
			(unsigned int)APPLE_CLPC_GPU_CAP_MAX_LEVEL);

	/* Held while the CPUs idle, with a pass on time to end it. */
	KUNIT_EXPECT_GT(test, apple_clpc_slow_delay(clpc, jiffies), 0UL);
	KUNIT_EXPECT_LE(test, apple_clpc_slow_delay(clpc, jiffies),
			max(msecs_to_jiffies(APPLE_CLPC_ADAPTER_STEP_MS), 1UL));
	clpc->power_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 2250u);

	/* No profile lifts the limits. */
	clpc->stopped = true;
	KUNIT_EXPECT_EQ(test, apple_clpc_profile_set(dev, PLATFORM_PROFILE_PERFORMANCE), 0);
	clpc->stopped = false;
	clpc->power_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 2250u);

	/* A cluster that comes back online, and a sleep, queue a pass to limit it again. */
	atomic_set(&clpc->policy_recreated, 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_online(0, &clpc->cpuhp_node), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 1);
	atomic_set(&clpc->policy_recreated, 0);
	KUNIT_EXPECT_EQ(test, apple_clpc_resume(dev), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 1);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 2250u);

	/* Over: everything back in one pass, though none is due. */
	apple_clpc_test_thermal_expire(clpc);
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, jiffies), 1UL);
	clpc->power_next = jiffies + 10 * HZ;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX),
			FREQ_QOS_MAX_DEFAULT_VALUE);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap(gpu), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_gpu_power_cap_level(gpu, NULL), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_slow_delay(clpc, jiffies), 0UL);

	/*
	 * A board with no other ceiling than this one. A cluster that was off when the request
	 * came is limited at the next pass after it is back, whoever queued that pass.
	 */
	clpc->low_power_khz = 0;
	clpc->low_power_mw = 0;
	KUNIT_EXPECT_TRUE(test, apple_clpc_wants_cpuhp(clpc));
	apple_clpc_test_thermal_policy = NULL;
	apple_clpc_test_thermal_demand(clpc);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX),
			FREQ_QOS_MAX_DEFAULT_VALUE);
	atomic_set(&clpc->policy_recreated, 0);
	apple_clpc_test_thermal_policy = pol;
	clpc->power_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);
	apple_clpc_test_thermal_expire(clpc);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX),
			FREQ_QOS_MAX_DEFAULT_VALUE);

	/* The last CPU of a limited cluster goes off: cpufreq keeps the policy and its requests. */
	apple_clpc_test_thermal_demand(clpc);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);
	cpumask_clear(pol->cpus);
	cpumask_clear(clpc->clusters[0].cpus);
	clpc->power_next = jiffies;
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);

	/* A CPU may be back before cpufreq uses the policy again. */
	cpumask_set_cpu(0, clpc->clusters[0].cpus);
	KUNIT_EXPECT_EQ(test, apple_clpc_cpu_online(0, &clpc->cpuhp_node), 0);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->policy_recreated), 1);
	cpumask_set_cpu(0, pol->cpus);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX), 1308000);

	/* If the hold ends while the cluster is off, the limit goes as well. */
	cpumask_clear(pol->cpus);
	cpumask_clear(clpc->clusters[0].cpus);
	apple_clpc_test_thermal_expire(clpc);
	apple_clpc_profile_limit(clpc);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol->constraints, FREQ_QOS_MAX),
			FREQ_QOS_MAX_DEFAULT_VALUE);

	if (clpc->thermal_nb_added)
		KUNIT_EXPECT_EQ(test, apple_smc_unregister_thermal_notifier(&clpc->thermal_nb), 0);
	WRITE_ONCE(clpc->stopped, true);
	cancel_delayed_work_sync(&clpc->work);
	cancel_delayed_work_sync(&clpc->idle_work);
	cancel_delayed_work_sync(&clpc->slow_work);
	if (freq_qos_request_active(&clpc->clusters[0].max_qos))
		freq_qos_remove_request(&clpc->clusters[0].max_qos);
	kunit_deactivate_static_stub(test, apple_clpc_cluster_policy_get);
	apple_clpc_test_thermal_policy = NULL;
	free_cpumask_var(pol->cpus);
	free_cpumask_var(clpc->clusters[0].cpus);
	free_cpumask_var(clpc->covered);
}

static void apple_clpc_slow_idle_queue_test(struct kunit *test)
{
	struct apple_clpc_work_probe *probe =
		kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	struct apple_clpc_hw hw_defer = apple_clpc_hw_t6041;
	struct apple_clpc *clpc;
	unsigned long power_delay = max(msecs_to_jiffies(APPLE_CLPC_POWER_MS), 1UL);
	unsigned long adapter_delay =
		max(msecs_to_jiffies(APPLE_CLPC_ADAPTER_STEP_MS), 1UL);
	unsigned int cpu, i;

	KUNIT_ASSERT_NOT_NULL(test, probe);
	clpc = &probe->clpc;
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	mutex_init(&clpc->sample_lock);
	mutex_init(&clpc->qos_lock);
	mutex_init(&clpc->idle_lock);
	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	INIT_DEFERRABLE_WORK(&clpc->idle_work, apple_clpc_test_idle_work_run);
	INIT_DELAYED_WORK(&clpc->slow_work, apple_clpc_test_slow_work_run);
	clpc->hw = &apple_clpc_hw_t6041;
	clpc->has_pmc = true;
	clpc->stopped = false;

	clpc->idle_timers = alloc_percpu(struct apple_clpc_idle_timer);
	KUNIT_ASSERT_NOT_NULL(test, clpc->idle_timers);
	for_each_possible_cpu(cpu) {
		struct apple_clpc_idle_timer *t =
			per_cpu_ptr(clpc->idle_timers, cpu);

		t->clpc = clpc;
		timer_setup(&t->timer, apple_clpc_idle_timer_fn,
			    TIMER_DEFERRABLE | TIMER_PINNED);
	}
	cpumask_clear(&clpc->idle_online_cpus);

	if (!tick_nohz_full_enabled()) {
		/* Settled idle: zero periodic work, idle timers armed. */
		apple_clpc_queue_ex(clpc, true, 0);
		KUNIT_EXPECT_EQ(test, atomic_read(&clpc->idle_armed),
				APPLE_CLPC_IDLE_ARMED);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->work));
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->idle_work));
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->slow_work));

		/*
		 * Adapter/power/board slow limiter on idle PMC path: arm idle
		 * timers AND schedule slow_work, never spinning fast work at 4 ms.
		 */
		apple_clpc_queue_ex(clpc, true, adapter_delay);
		KUNIT_EXPECT_EQ(test, atomic_read(&clpc->idle_armed),
				APPLE_CLPC_IDLE_ARMED);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->work));
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->idle_work));
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->slow_work));
		flush_delayed_work(&clpc->slow_work);
		KUNIT_EXPECT_EQ(test, atomic_read(&probe->slow_runs), 1);
		KUNIT_EXPECT_EQ(test, atomic_read(&probe->work_runs), 0);

		/*
		 * Contrasting async poke race: a GPU/ANE wake already pending on
		 * clpc->work must be preserved while slow_work is cancelled so
		 * burst wake latency never regresses.
		 */
		apple_clpc_queue_ex(clpc, true, power_delay);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->slow_work));
		mod_delayed_work(system_freezable_power_efficient_wq,
				 &clpc->work, HZ);
		apple_clpc_queue_ex(clpc, true, power_delay);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->work));
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->slow_work));
		cancel_delayed_work_sync(&clpc->work);

		/*
		 * Contrasting 0 -> 1 -> 0 busy/idle oscillation under slow cap:
		 * busy cancels slow_work and runs fast work; returning to idle
		 * cancels fast work and re-arms idle_timers + slow_work.
		 */
		for (i = 0; i < 16; i++) {
			apple_clpc_queue_ex(clpc, false, 0);
			KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->work));
			KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->slow_work));
			KUNIT_EXPECT_EQ(test, atomic_read(&clpc->idle_armed),
					APPLE_CLPC_IDLE_OFF);
			cancel_delayed_work_sync(&clpc->work);

			apple_clpc_queue_ex(clpc, true,
					    (i & 1) ? adapter_delay : power_delay);
			KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->work));
			KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->slow_work));
			KUNIT_EXPECT_EQ(test, atomic_read(&clpc->idle_armed),
					APPLE_CLPC_IDLE_ARMED);
		}
	}

	/*
	 * Halt must drain slow_work alongside work, idle_work, and idle_timers.
	 * Use has_pmc=false around halt here because no real PMC device exists.
	 */
	clpc->has_pmc = false;
	apple_clpc_halt(clpc);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->work));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->idle_work));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->slow_work));
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->idle_armed), APPLE_CLPC_IDLE_OFF);

	free_percpu(clpc->idle_timers);
	clpc->idle_timers = NULL;

	/*
	 * !idle_on_time SoCs (M1/M2/M3) without idle_timers queue deferrable
	 * idle_work + non-deferrable slow_work instead of 4 ms fast work.
	 */
	hw_defer.idle_on_time = false;
	clpc->hw = &hw_defer;
	clpc->has_pmc = true;
	WRITE_ONCE(clpc->stopped, false);
	apple_clpc_queue_ex(clpc, true, power_delay);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->work));
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->idle_work));
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->slow_work));

	apple_clpc_queue_ex(clpc, false, 0);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&clpc->work));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->idle_work));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->slow_work));

	WRITE_ONCE(clpc->stopped, true);
	cancel_delayed_work_sync(&clpc->work);
	cancel_delayed_work_sync(&clpc->idle_work);
	cancel_delayed_work_sync(&clpc->slow_work);
	free_cpumask_var(clpc->covered);
}

static u64 apple_clpc_test_fake_wall;
static u64 apple_clpc_test_fake_idle;

static u64 apple_clpc_test_fake_cpu_idle_time(unsigned int cpu, u64 *wall)
{
	*wall = apple_clpc_test_fake_wall;
	return apple_clpc_test_fake_idle;
}

/*
 * Verify HZ <= 250 idle arm delay is at least 1 jiffy, and low-capacity
 * E-cluster idle timers debounce single 4 ms busy blips (requiring 2
 * consecutive busy samples) while >= 8 ms busy windows and P-core timers wake
 * clpc->work immediately.
 */
static void apple_clpc_idle_arm_and_debounce_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_idle_timer t = {};

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_EXPECT_GE(test, apple_clpc_idle_arm_delay(), 1UL);

	clpc->hw = &apple_clpc_hw_t8142;
	clpc->max_capacity_dmips = 1024;
	clpc->nr_clusters = 2;
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->clusters[0].cpus, GFP_KERNEL));
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&clpc->clusters[1].cpus, GFP_KERNEL));
	cpumask_set_cpu(0, clpc->clusters[0].cpus);
	clpc->clusters[0].capacity_dmips = 1024;
	if (nr_cpu_ids > 1)
		cpumask_set_cpu(1, clpc->clusters[1].cpus);
	clpc->clusters[1].capacity_dmips = 671;

	KUNIT_EXPECT_FALSE(test, apple_clpc_cpu_is_low_cap(clpc, 0));
	if (nr_cpu_ids > 1)
		KUNIT_EXPECT_TRUE(test, apple_clpc_cpu_is_low_cap(clpc, 1));

	INIT_DELAYED_WORK(&clpc->work, apple_clpc_test_work_run);
	t.clpc = clpc;
	timer_setup(&t.timer, apple_clpc_idle_timer_fn,
		    TIMER_DEFERRABLE | TIMER_PINNED);
	kunit_activate_static_stub(test, apple_clpc_cpu_idle_time,
				   apple_clpc_test_fake_cpu_idle_time);

	/* 1. Low-cap E-core: single 4 ms busy blip (100% busy) must not wake. */
	atomic_set(&clpc->idle_armed, APPLE_CLPC_IDLE_ARMED);
	t.low_cap = true;
	t.busy_streak = 0;
	t.last_wall = 10000;
	t.last_idle = 10000;
	apple_clpc_test_fake_wall = 14000;
	apple_clpc_test_fake_idle = 10000;
	apple_clpc_idle_timer_fn(&t.timer);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->idle_armed), APPLE_CLPC_IDLE_ARMED);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&clpc->work));
	KUNIT_EXPECT_EQ(test, t.busy_streak, 1u);

	/* An idle 4 ms sample resets the streak. */
	apple_clpc_test_fake_wall = 18000;
	apple_clpc_test_fake_idle = 14000;
	apple_clpc_idle_timer_fn(&t.timer);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->idle_armed), APPLE_CLPC_IDLE_ARMED);
	KUNIT_EXPECT_EQ(test, t.busy_streak, 0u);

	/* Two consecutive 4 ms busy samples wake clpc->work on the second. */
	apple_clpc_test_fake_wall = 22000;
	apple_clpc_test_fake_idle = 14000;
	apple_clpc_idle_timer_fn(&t.timer);
	KUNIT_EXPECT_EQ(test, atomic_read(&clpc->idle_armed), APPLE_CLPC_IDLE_ARMED);
	KUNIT_EXPECT_EQ(test, t.busy_streak, 1u);

	apple_clpc_test_fake_wall = 26000;
	apple_clpc_test_fake_idle = 14000;
	apple_clpc_idle_timer_fn(&t.timer);
	KUNIT_EXPECT_GE(test, atomic_read(&clpc->idle_armed), APPLE_CLPC_IDLE_WOKEN);
	KUNIT_EXPECT_EQ(test, t.busy_streak, 0u);
	cancel_delayed_work_sync(&clpc->work);
	timer_delete_sync(&t.timer);

	/* 2. Low-cap E-core: >= 8 ms busy window wakes on the first callback. */
	atomic_set(&clpc->idle_armed, APPLE_CLPC_IDLE_ARMED);
	t.busy_streak = 0;
	t.last_wall = 30000;
	t.last_idle = 30000;
	apple_clpc_test_fake_wall = 38000;
	apple_clpc_test_fake_idle = 30000;
	apple_clpc_idle_timer_fn(&t.timer);
	KUNIT_EXPECT_GE(test, atomic_read(&clpc->idle_armed), APPLE_CLPC_IDLE_WOKEN);
	cancel_delayed_work_sync(&clpc->work);
	timer_delete_sync(&t.timer);

	/* 3. P-core (low_cap = false): single 4 ms busy sample wakes immediately. */
	atomic_set(&clpc->idle_armed, APPLE_CLPC_IDLE_ARMED);
	t.low_cap = false;
	t.busy_streak = 0;
	t.last_wall = 40000;
	t.last_idle = 40000;
	apple_clpc_test_fake_wall = 44000;
	apple_clpc_test_fake_idle = 40000;
	apple_clpc_idle_timer_fn(&t.timer);
	KUNIT_EXPECT_GE(test, atomic_read(&clpc->idle_armed), APPLE_CLPC_IDLE_WOKEN);
	cancel_delayed_work_sync(&clpc->work);
	timer_delete_sync(&t.timer);

	free_cpumask_var(clpc->clusters[0].cpus);
	free_cpumask_var(clpc->clusters[1].cpus);
}

static void apple_clpc_cluster_level_test(struct kunit *test)
{
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_cluster cl;
	unsigned int level, i;

	KUNIT_ASSERT_NOT_NULL(test, clpc);

	/*
	 * Fleet-wide min_freq -> level 0 (q = 0) across all CLPC SoCs whose
	 * hardware minimum OPP sits at or above 25% of max_freq.
	 */
	/* T8140 (MacBook Neo A18 Pro): E-cluster 816/2424 MHz (33.7%), P 744/4044 (18.4%). */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(816000, 816000, 2424000, 2424000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1140000, 816000, 2424000, 2424000),
			47u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(744000, 744000, 4044000, 4044000),
			0u);

	/* T8132 (M4): E-cluster 900/2892 MHz (31.1%). */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(900000, 900000, 2892000, 2892000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1080000, 900000, 2892000, 2892000),
			37u);

	/* T6040/T6041 (M4 Pro/Max): E 1020/2592 MHz (39.4%), P 1260/4512 MHz (27.9%). */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1020000, 1020000, 2592000, 2592000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1404000, 1020000, 2592000, 2592000),
			54u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1260000, 1260000, 4512000, 4512000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1512000, 1260000, 4512000, 4512000),
			33u);
	/* Partial ceiling above min_freq (Low Power 2808 MHz): min still reaches q=0. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1260000, 1260000, 2808000, 4512000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(2808000, 1260000, 2808000, 4512000),
			62u);
	/* High scaling_min_freq / ANE QoS keeps hardware cpuinfo.min_freq unchanged. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(3756000, 1260000, 4512000, 4512000),
			83u);

	/* T8152 (M6): E 972/2940 (33.1%), high-floor E 1584/2940 (53.9%), P/M 1440/4788 (30.1%). */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(972000, 972000, 2940000, 2940000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1152000, 972000, 2940000, 2940000),
			39u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1584000, 1584000, 2940000, 2940000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1980000, 1584000, 2940000, 2940000),
			67u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1440000, 1440000, 4788000, 4788000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1728000, 1440000, 4788000, 4788000),
			36u);

	/* T8142/T6050 (300 MHz min OPP, already < 25%) stay at q=0. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(300000, 300000, 4608000, 4608000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1800000, 300000, 4608000, 4608000),
			39u);

	/*
	 * Ceiling pinning a busy cluster to min_freq (policy->max <= min_freq)
	 * skips the q=0 shortcut and keeps raw frequency percentage.
	 */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(816000, 816000, 816000, 2424000),
			33u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1020000, 1020000, 1020000, 2592000),
			39u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1260000, 1260000, 1260000, 4512000),
			27u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1584000, 1584000, 1584000, 2940000),
			53u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(816000, 816000, 0, 2424000),
			33u);

	/* Single-OPP cluster (min_freq == max_freq) is never demoted to q=0. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(816000, 816000, 816000, 816000),
			100u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(1020000, 1020000, 2592000, 1020000),
			100u);

	/* Zero/boundary inputs and 32-bit overflow protection. */
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(816000, 816000, 2424000, 0),
			0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_cluster_level(0, 0, 0, 0), 0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(0, 0, 2424000, 2424000), 0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(816000, 0, 2424000, 2424000),
			33u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(815999, 816000, 2424000, 2424000),
			0u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(3000000, 816000, 2424000, 2424000),
			100u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(UINT_MAX / 2, 1000000,
						 UINT_MAX, UINT_MAX),
			49u);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_cluster_level(UINT_MAX, 1000000,
						 UINT_MAX, UINT_MAX),
			100u);

	/* End-to-end rail votes: T8140 E-cluster min_freq -> q=0 (DCS 1 / SOC 0). */
	clpc->hw = &apple_clpc_hw_t8140;
	clpc->max_capacity_dmips = 1024;
	memset(&cl, 0, sizeof(cl));
	cl.capacity_dmips = 712;
	level = apple_clpc_cluster_level(816000, 816000, 2424000, 2424000);
	for (i = 0; i < 3; i++)
		apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);
	level = apple_clpc_cluster_level(1140000, 816000, 2424000, 2424000);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 2u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);

	/* End-to-end rail votes: T8132 E-cluster min_freq -> q=0 (DCS 1 / SOC 0). */
	clpc->hw = &apple_clpc_hw_t8132;
	memset(&cl, 0, sizeof(cl));
	cl.capacity_dmips = 668;
	level = apple_clpc_cluster_level(900000, 900000, 2892000, 2892000);
	for (i = 0; i < 3; i++)
		apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);
	level = apple_clpc_cluster_level(1080000, 900000, 2892000, 2892000);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 2u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);

	/* End-to-end rail votes: T6040 P-cluster min_freq -> q=0 (DCS 1 / SOC 0). */
	clpc->hw = &apple_clpc_hw_t6040;
	memset(&cl, 0, sizeof(cl));
	cl.capacity_dmips = 1024;
	level = apple_clpc_cluster_level(1260000, 1260000, 4512000, 4512000);
	for (i = 0; i < 3; i++)
		apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);
	level = apple_clpc_cluster_level(1260000, 1260000, 1260000, 4512000);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 2u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 1u);

	/* End-to-end rail votes: T6041 E/P-cluster min_freq -> q=0 (DCS 0 / SOC 0). */
	clpc->hw = &apple_clpc_hw_t6041;
	memset(&cl, 0, sizeof(cl));
	cl.capacity_dmips = 668;
	level = apple_clpc_cluster_level(1020000, 1020000, 2592000, 2592000);
	for (i = 0; i < 3; i++)
		apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);
	memset(&cl, 0, sizeof(cl));
	cl.capacity_dmips = 1024;
	level = apple_clpc_cluster_level(1260000, 1260000, 4512000, 4512000);
	for (i = 0; i < 3; i++)
		apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);
	level = apple_clpc_cluster_level(1512000, 1260000, 4512000, 4512000);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);

	/*
	 * End-to-end rail votes: T8152 (M6) high-floor E-cluster (53.9%) at
	 * min_freq stays suppressed for 2 busy samples (q=0 requires full
	 * 3-sample sustain, not q=2's 2-sample lift) and then asks DCS 2 / SOC 1;
	 * when pinned to min_freq by policy->max it keeps q=2 (DCS 6 / SOC 3).
	 */
	clpc->hw = &apple_clpc_hw_t8152;
	memset(&cl, 0, sizeof(cl));
	cl.capacity_dmips = 1024;
	level = apple_clpc_cluster_level(1584000, 1584000, 2940000, 2940000);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 0u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 0u);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 2u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 1u);

	memset(&cl, 0, sizeof(cl));
	cl.capacity_dmips = 1024;
	level = apple_clpc_cluster_level(1584000, 1584000, 1584000, 2940000);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	apple_clpc_cluster_step(clpc, &cl, APPLE_CLPC_BUSY_PCT, level);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_DCS], 6u);
	KUNIT_EXPECT_EQ(test, cl.request[APPLE_CLPC_SOC], 3u);
}

static int apple_clpc_noop_floor_update(struct apple_clpc *clpc, u32 floor)
{
	return 0;
}

static void apple_clpc_noop_sample_cluster(struct apple_clpc *clpc,
					   struct apple_clpc_cluster *cl)
{
}

static void apple_clpc_t6041_stepped_hold_test(struct kunit *test)
{
	unsigned long hold = msecs_to_jiffies(APPLE_CLPC_HOLD_MS);
	unsigned long initial = max_t(unsigned long,
				      msecs_to_jiffies(APPLE_CLPC_HOLD_INITIAL_MS),
				      1);
	unsigned long step = max_t(unsigned long,
				   msecs_to_jiffies(APPLE_CLPC_HOLD_STEP_MS), 1);
	unsigned long t0 = ULONG_MAX - (initial - 1);
	unsigned long t1, t2;
	struct apple_clpc *clpc = kunit_kzalloc(test, sizeof(*clpc), GFP_KERNEL);
	struct apple_clpc_cluster p_cl = { .capacity_dmips = 1024 };
	struct apple_clpc_cluster e_cl = { .capacity_dmips = 668 };
	struct apple_clpc_vote dcs_vote = {}, soc_vote = {};
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, clpc);
	KUNIT_ASSERT_GT(test, hold, initial);
	KUNIT_ASSERT_GT(test, initial, step);

	/* Only T6041 opts into stepped hold and sustained q=2 DCS promotion. */
	KUNIT_EXPECT_TRUE(test, apple_clpc_hw_t6041.stepped_hold);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6041.sustained_q2_dcs, 4u);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t8132.stepped_hold);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t8140.stepped_hold);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t6040.stepped_hold);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t8142.stepped_hold);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t8152.stepped_hold);
	KUNIT_EXPECT_FALSE(test, apple_clpc_hw_t6050.stepped_hold);
	KUNIT_EXPECT_EQ(test, apple_clpc_hw_t6040.sustained_q2_dcs, 0u);

	/* T6040 q=2 keeps the full flat 32 ms hold (stepped_hold=false). */
	clpc->hw = &apple_clpc_hw_t6040;
	clpc->max_capacity_dmips = 1024;
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 55);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 55);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 2u);
	KUNIT_EXPECT_TRUE(test, p_cl.full_hold);
	KUNIT_EXPECT_EQ(test,
			apple_clpc_vote(&dcs_vote, 5, t0,
					p_cl.full_hold || !clpc->hw->stepped_hold),
			5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial, false), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial + step, false), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + hold - 1, false), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + hold, false), 0u);

	/*
	 * T6041 brief q=2 P-cluster spike (DCS 3, SOC 2): holds flat for
	 * APPLE_CLPC_HOLD_INITIAL_MS (12 ms, > 120 Hz frame) across jiffies
	 * wrap-around, then steps down by one rail state every
	 * APPLE_CLPC_HOLD_STEP_MS (8 ms).
	 */
	clpc->hw = &apple_clpc_hw_t6041;
	memset(&p_cl, 0, sizeof(p_cl));
	p_cl.capacity_dmips = 1024;
	memset(&dcs_vote, 0, sizeof(dcs_vote));
	memset(&soc_vote, 0, sizeof(soc_vote));
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 55);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 55);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 2u);
	KUNIT_EXPECT_FALSE(test, p_cl.full_hold);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 3, t0, p_cl.full_hold), 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 2, t0, p_cl.full_hold), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial - 1, false), 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 0, t0 + initial - 1, false), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial, false), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 0, t0 + initial, false), 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial + step - 1, false), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 0, t0 + initial + step - 1, false), 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial + step, false), 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 0, t0 + initial + step, false), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial + 2 * step, false), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 0, t0 + initial + 2 * step, false), 0u);

	/* q=1 (120 Hz scroll): DCS 1 / SOC 0, flat for 12 ms then 1 -> 0. */
	p_cl.streak = 0;
	p_cl.heavy_streak = 0;
	p_cl.sustained = false;
	for (i = 0; i < 3; i++)
		apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 40);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 1u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 0u);
	KUNIT_EXPECT_FALSE(test, p_cl.full_hold);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 1, t0, p_cl.full_hold), 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial - 1, false), 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial, false), 0u);

	/*
	 * Contrasting q=3 peak-preservation test: a single busy sample in the
	 * top quartile (>= 75%) requests DCS 5 / SOC 3 with full_hold=true and
	 * never dips until the full APPLE_CLPC_HOLD_MS has elapsed.
	 */
	p_cl.streak = 0;
	p_cl.heavy_streak = 0;
	p_cl.sustained = false;
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 5u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 3u);
	KUNIT_EXPECT_TRUE(test, p_cl.full_hold);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 5, t0, p_cl.full_hold), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 3, t0, p_cl.full_hold), 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + initial, false), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 0, t0 + initial, false), 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + hold - 1, false), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 0, t0 + hold - 1, false), 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + hold, false), 0u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&soc_vote, 0, t0 + hold, false), 0u);

	/*
	 * q=3 ramp-down preservation: a lower-frequency busy sample (q=1 or
	 * q=2) arriving while q=3's original full_hold window has not expired
	 * preserves flat hold until that window expires, without extending it
	 * permanently for later q=1 scrolling.
	 */
	t1 = t0 + 1;
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 5, t0, true), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 3, t1, false), 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t1 + initial, false), 3u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + hold - 1, false), 3u);
	/* Same for q=3 -> q=1 ramp-down; once t0 + hold passes, stepped decay resumes. */
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 5, t0, true), 5u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 2, t1, false), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t1 + initial, false), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + hold - 1, false), 2u);
	t2 = t0 + hold;
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 2, t2, false), 2u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t2 + initial, false), 1u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t2 + initial + step, false), 0u);

	/*
	 * Sustained heavy q=2 load (APPLE_CLPC_HEAVY_STREAK busy samples):
	 * promotes DCS 3 -> DCS 4 and earns full_hold=true. A single idle dip
	 * halves heavy_streak instead of zeroing it so async/lock gaps keep
	 * sustained=true and DCS 4 + flat hold when busy resumes.
	 */
	p_cl.streak = 0;
	p_cl.heavy_streak = 0;
	p_cl.sustained = false;
	for (i = 0; i < APPLE_CLPC_HEAVY_STREAK - 1; i++) {
		apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
		KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS],
				i == 0 ? 0u : 3u);
		KUNIT_EXPECT_FALSE(test, p_cl.full_hold);
	}
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 4u);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_SOC], 2u);
	KUNIT_EXPECT_TRUE(test, p_cl.full_hold);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 4, t0, p_cl.full_hold), 4u);

	/* Single idle dip halves heavy_streak (8 -> 4), keeping sustained=true. */
	apple_clpc_cluster_step(clpc, &p_cl, 0, 60);
	KUNIT_EXPECT_EQ(test, p_cl.heavy_streak, APPLE_CLPC_HEAVY_STREAK / 2);
	KUNIT_EXPECT_TRUE(test, p_cl.sustained);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + 1, false), 4u);

	/* Resuming busy (2-sample q=2 sustain) stays sustained with DCS 4 and full_hold=true. */
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, p_cl.heavy_streak, APPLE_CLPC_HEAVY_STREAK / 2 + 1);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 60);
	KUNIT_EXPECT_EQ(test, p_cl.heavy_streak, APPLE_CLPC_HEAVY_STREAK / 2 + 2);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 4u);
	KUNIT_EXPECT_TRUE(test, p_cl.full_hold);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 4, t0 + 2, p_cl.full_hold), 4u);

	/* Next idle dip still holds DCS 4 flat for the full APPLE_CLPC_HOLD_MS. */
	apple_clpc_cluster_step(clpc, &p_cl, 0, 60);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + 2 + initial, false), 4u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + 2 + hold - 1, false), 4u);
	KUNIT_EXPECT_EQ(test, apple_clpc_vote(&dcs_vote, 0, t0 + 2 + hold, false), 0u);

	/* Low-Power mode (2808 MHz = 62%, q=2) also promotes sustained load to DCS 4. */
	WRITE_ONCE(clpc->low_power, true);
	p_cl.streak = 0;
	p_cl.heavy_streak = 0;
	p_cl.sustained = false;
	for (i = 0; i < APPLE_CLPC_HEAVY_STREAK - 1; i++)
		apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 62);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 3u);
	apple_clpc_cluster_step(clpc, &p_cl, APPLE_CLPC_BUSY_PCT, 62);
	KUNIT_EXPECT_EQ(test, p_cl.request[APPLE_CLPC_DCS], 4u);
	KUNIT_EXPECT_TRUE(test, p_cl.full_hold);
	WRITE_ONCE(clpc->low_power, false);

	/* Low-capacity E-cluster always uses stepped decay and never promotes DCS 4. */
	for (i = 0; i < APPLE_CLPC_HEAVY_STREAK; i++)
		apple_clpc_cluster_step(clpc, &e_cl, APPLE_CLPC_BUSY_PCT, 80);
	KUNIT_EXPECT_EQ(test, e_cl.request[APPLE_CLPC_DCS], 3u);
	KUNIT_EXPECT_EQ(test, e_cl.request[APPLE_CLPC_SOC], 1u);
	KUNIT_EXPECT_FALSE(test, e_cl.full_hold);

	/*
	 * Entering pmc_idle clears stale heavy_streak/sustained across clusters
	 * so an arbitrarily late wake does not immediately promote to DCS 4 +
	 * 32 ms flat hold, while an active single dip during a held floor still
	 * retains sustained hysteresis.
	 */
	KUNIT_ASSERT_TRUE(test, alloc_cpumask_var(&clpc->covered, GFP_KERNEL));
	cpumask_copy(clpc->covered, cpu_possible_mask);
	if (!zalloc_cpumask_var(&clpc->clusters[0].cpus, GFP_KERNEL)) {
		free_cpumask_var(clpc->covered);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate cluster cpumask");
	}
	clpc->has_pmc = true;
	clpc->stopped = true;
	clpc->nr_clusters = 1;
	clpc->clusters[0].capacity_dmips = 1024;
	clpc->clusters[0].heavy_streak = APPLE_CLPC_HEAVY_STREAK;
	clpc->clusters[0].sustained = true;
	clpc->clusters[0].full_hold = true;
	clpc->vote[APPLE_CLPC_DCS].state = 4;
	clpc->vote[APPLE_CLPC_DCS].peak = 4;
	clpc->vote[APPLE_CLPC_DCS].full_hold = true;
	clpc->vote[APPLE_CLPC_DCS].last_demand = jiffies;
	clpc->vote[APPLE_CLPC_DCS].full_hold_until = jiffies + hold;
	kunit_activate_static_stub(test, apple_clpc_floor_update,
				   apple_clpc_noop_floor_update);

	apple_clpc_sample(clpc);
	KUNIT_EXPECT_NE(test, clpc->last_floor, 0u);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].heavy_streak,
			APPLE_CLPC_HEAVY_STREAK / 2);
	KUNIT_EXPECT_TRUE(test, clpc->clusters[0].sustained);

	clpc->clusters[0].heavy_streak = APPLE_CLPC_HEAVY_STREAK;
	clpc->clusters[0].sustained = true;
	clpc->clusters[0].full_hold = true;
	clpc->vote[APPLE_CLPC_DCS].last_demand = jiffies - hold - 1;
	clpc->vote[APPLE_CLPC_DCS].full_hold_until = jiffies - 1;
	apple_clpc_sample(clpc);
	KUNIT_EXPECT_EQ(test, clpc->last_floor, 0u);
	KUNIT_EXPECT_EQ(test, clpc->clusters[0].heavy_streak, 0u);
	KUNIT_EXPECT_FALSE(test, clpc->clusters[0].sustained);
	KUNIT_EXPECT_FALSE(test, clpc->clusters[0].full_hold);
	free_cpumask_var(clpc->clusters[0].cpus);

	/*
	 * Multi-cluster full_hold tie-breaking: when two clusters vote the same
	 * rail state (e.g. brief q=2 SOC 2 vs sustained q=2 SOC 2), full_hold
	 * wins regardless of cluster order, while a zero-demand cluster never
	 * upgrades a brief cluster's vote.
	 */
	kunit_activate_static_stub(test, apple_clpc_sample_cluster,
				   apple_clpc_noop_sample_cluster);
	clpc->nr_clusters = 2;

	memset(clpc->vote, 0, sizeof(clpc->vote));
	memset(clpc->clusters, 0, 2 * sizeof(clpc->clusters[0]));
	clpc->clusters[0].request[APPLE_CLPC_DCS] = 3;
	clpc->clusters[0].request[APPLE_CLPC_SOC] = 2;
	clpc->clusters[0].full_hold = false;
	clpc->clusters[1].request[APPLE_CLPC_DCS] = 4;
	clpc->clusters[1].request[APPLE_CLPC_SOC] = 2;
	clpc->clusters[1].full_hold = true;
	apple_clpc_sample(clpc);
	KUNIT_EXPECT_EQ(test, clpc->vote[APPLE_CLPC_DCS].state, 4u);
	KUNIT_EXPECT_TRUE(test, clpc->vote[APPLE_CLPC_DCS].full_hold);
	KUNIT_EXPECT_EQ(test, clpc->vote[APPLE_CLPC_SOC].state, 2u);
	KUNIT_EXPECT_TRUE(test, clpc->vote[APPLE_CLPC_SOC].full_hold);

	memset(clpc->vote, 0, sizeof(clpc->vote));
	memset(clpc->clusters, 0, 2 * sizeof(clpc->clusters[0]));
	clpc->clusters[0].request[APPLE_CLPC_DCS] = 4;
	clpc->clusters[0].request[APPLE_CLPC_SOC] = 2;
	clpc->clusters[0].full_hold = true;
	clpc->clusters[1].request[APPLE_CLPC_DCS] = 3;
	clpc->clusters[1].request[APPLE_CLPC_SOC] = 2;
	clpc->clusters[1].full_hold = false;
	apple_clpc_sample(clpc);
	KUNIT_EXPECT_EQ(test, clpc->vote[APPLE_CLPC_DCS].state, 4u);
	KUNIT_EXPECT_TRUE(test, clpc->vote[APPLE_CLPC_DCS].full_hold);
	KUNIT_EXPECT_EQ(test, clpc->vote[APPLE_CLPC_SOC].state, 2u);
	KUNIT_EXPECT_TRUE(test, clpc->vote[APPLE_CLPC_SOC].full_hold);

	memset(clpc->vote, 0, sizeof(clpc->vote));
	memset(clpc->clusters, 0, 2 * sizeof(clpc->clusters[0]));
	clpc->clusters[0].request[APPLE_CLPC_DCS] = 3;
	clpc->clusters[0].request[APPLE_CLPC_SOC] = 2;
	clpc->clusters[0].full_hold = false;
	clpc->clusters[1].full_hold = true;
	apple_clpc_sample(clpc);
	KUNIT_EXPECT_EQ(test, clpc->vote[APPLE_CLPC_DCS].state, 3u);
	KUNIT_EXPECT_FALSE(test, clpc->vote[APPLE_CLPC_DCS].full_hold);
	KUNIT_EXPECT_EQ(test, clpc->vote[APPLE_CLPC_SOC].state, 2u);
	KUNIT_EXPECT_FALSE(test, clpc->vote[APPLE_CLPC_SOC].full_hold);

	free_cpumask_var(clpc->covered);
}

static struct kunit_case apple_clpc_policy_cases[] = {
	KUNIT_CASE(apple_clpc_step_khz_test),
	KUNIT_CASE(apple_clpc_steps_first_test),
	KUNIT_CASE(apple_clpc_vote_test),
	KUNIT_CASE(apple_clpc_floor_test),
	KUNIT_CASE(apple_clpc_quartile_sustain_test),
	KUNIT_CASE(apple_clpc_cluster_level_test),
	KUNIT_CASE(apple_clpc_profile_step_busy_test),
	KUNIT_CASE(apple_clpc_gpu_busy_clear_test),
	KUNIT_CASE(apple_clpc_t6050_gpu_fabric_test),
	KUNIT_CASE(apple_clpc_all_core_window_test),
	KUNIT_CASE(apple_clpc_sustained_power_test),
	KUNIT_CASE(apple_clpc_all_core_and_e_cap_test),
	KUNIT_CASE(apple_clpc_sustained_key_validation_test),
	KUNIT_CASE(apple_clpc_capacity_ceiling_test),
	KUNIT_CASE(apple_clpc_energy_power_test),
	KUNIT_CASE(apple_clpc_profile_reset_test),
	KUNIT_CASE(apple_clpc_t8140_idle_gpu_wake_test),
	KUNIT_CASE(apple_clpc_t6031_low_power_test),
	KUNIT_CASE(apple_clpc_policy_lifecycle_test),
	KUNIT_CASE(apple_clpc_float_to_mw_test),
	KUNIT_CASE(apple_clpc_resume_static_low_power_test),
	KUNIT_CASE(apple_clpc_smc_profile_test),
	KUNIT_CASE(apple_clpc_gpu_profile_test),
	KUNIT_CASE(apple_clpc_active_profile_test),
	KUNIT_CASE(apple_clpc_adapter_key_validation_test),
	KUNIT_CASE(apple_clpc_adapter_cap_policy_test),
	KUNIT_CASE(apple_clpc_adapter_profile_limit_test),
	KUNIT_CASE(apple_clpc_idle_arm_and_debounce_test),
	KUNIT_CASE(apple_clpc_ecluster_map_test),
	KUNIT_CASE(apple_clpc_gpu_noop_wake_test),
	KUNIT_CASE(apple_clpc_slow_delay_test),
	KUNIT_CASE(apple_clpc_slow_idle_queue_test),
	KUNIT_CASE(apple_clpc_thermal_demand_test),
	KUNIT_CASE(apple_clpc_t6041_stepped_hold_test),
	{}
};

static struct kunit_suite apple_clpc_policy_suite = {
	.name = "apple-clpc-policy",
	.test_cases = apple_clpc_policy_cases,
};

kunit_test_suite(apple_clpc_policy_suite);
