// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for ANE engine-busy CPU cluster boost release timing,
 * cpufreq policy notifier lifetime, and suspend release. Included by
 * ane_boost.c when KUnit is reachable.
 */
#include <kunit/test.h>
#include <kunit/visibility.h>
#include <linux/delay.h>
#include <linux/kobject.h>

struct ane_boost_test_state {
	struct ane_device ane;
	unsigned int saved_idle_ms;
};

static void ane_boost_test_cleanup(void *data)
{
	struct ane_boost_test_state *s = data;

	ane_boost_exit(&s->ane);
	WRITE_ONCE(boost_idle_ms, s->saved_idle_ms);
	kfree(s);
}

static struct ane_boost_test_state *ane_boost_test_setup(struct kunit *test)
{
	struct ane_boost_test_state *s;
	int ret;

	s = kzalloc_obj(*s, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->saved_idle_ms = READ_ONCE(boost_idle_ms);

	ret = kunit_add_action_or_reset(test, ane_boost_test_cleanup, s);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = ane_boost_init(&s->ane);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return s;
}

static bool ane_boost_test_is_on(struct ane_boost *b)
{
	bool on;

	mutex_lock(&b->lock);
	on = b->on;
	mutex_unlock(&b->lock);
	return on;
}

static void ane_boost_test_wait_off(struct ane_boost *b, unsigned int max_ms)
{
	unsigned int waited;

	for (waited = 0; waited < max_ms; waited += 20) {
		if (!ane_boost_test_is_on(b) && !delayed_work_pending(&b->off))
			return;
		msleep(20);
	}
	flush_delayed_work(&b->off);
}

struct ane_boost_fake_policy {
	struct cpufreq_policy policy;
	bool *freed;
};

static void ane_boost_fake_policy_release(struct kobject *kobj)
{
	struct cpufreq_policy *policy =
		container_of(kobj, struct cpufreq_policy, kobj);
	struct ane_boost_fake_policy *fp =
		container_of(policy, struct ane_boost_fake_policy, policy);

	if (fp->freed)
		*fp->freed = true;
	kfree(fp);
}

static const struct kobj_type ane_boost_fake_ktype = {
	.release = ane_boost_fake_policy_release,
};

static struct cpufreq_policy *
ane_boost_test_alloc_policy(struct kunit *test, u32 max_freq, bool *freed)
{
	struct ane_boost_fake_policy *fp;

	fp = kzalloc_obj(*fp, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fp);
	fp->freed = freed;
	if (freed)
		*freed = false;
	init_rwsem(&fp->policy.rwsem);
	freq_constraints_init(&fp->policy.constraints);
	kobject_init(&fp->policy.kobj, &ane_boost_fake_ktype);
	fp->policy.cpuinfo.max_freq = max_freq;
	return &fp->policy;
}

static void ane_boost_idle_increase_rearms_test(struct kunit *test)
{
	struct ane_boost_test_state *s = ane_boost_test_setup(test);
	struct ane_boost *b = &s->ane.boost;

	/*
	 * Arm boost release with a short idle delay, then raise boost_idle_ms
	 * before the delayed work runs. When the initial timer expires early,
	 * ane_boost_off_work() must re-arm for the remaining delay instead of
	 * leaving the boost stuck on indefinitely.
	 */
	WRITE_ONCE(boost_idle_ms, 20);
	ane_boost_begin(&s->ane);
	KUNIT_ASSERT_TRUE(test, ane_boost_test_is_on(b));

	ane_boost_end(&s->ane);
	WRITE_ONCE(boost_idle_ms, 80);

	/* Trigger the early expiry deterministically before the 80 ms deadline. */
	flush_delayed_work(&b->off);
	KUNIT_EXPECT_TRUE(test, ane_boost_test_is_on(b));
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&b->off));

	/* Once the raised deadline passes, the re-armed work must drop boost. */
	ane_boost_test_wait_off(b, 500);
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));
}

static void ane_boost_idle_positive_controls_test(struct kunit *test)
{
	struct ane_boost_test_state *s = ane_boost_test_setup(test);
	struct ane_boost *b = &s->ane.boost;

	/* Normal idle expiry drops boost after the unchanged delay. */
	WRITE_ONCE(boost_idle_ms, 20);
	ane_boost_begin(&s->ane);
	KUNIT_ASSERT_TRUE(test, ane_boost_test_is_on(b));
	ane_boost_end(&s->ane);
	ane_boost_test_wait_off(b, 500);
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));

	/* Lowering boost_idle_ms to 0 while pending drops boost immediately. */
	WRITE_ONCE(boost_idle_ms, 200);
	ane_boost_begin(&s->ane);
	KUNIT_ASSERT_TRUE(test, ane_boost_test_is_on(b));
	ane_boost_end(&s->ane);
	WRITE_ONCE(boost_idle_ms, 0);
	flush_delayed_work(&b->off);
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));

	/* A new submit running when off_work fires must keep boost active. */
	WRITE_ONCE(boost_idle_ms, 20);
	ane_boost_begin(&s->ane);
	ane_boost_end(&s->ane);
	ane_boost_begin(&s->ane);
	flush_delayed_work(&b->off);
	KUNIT_EXPECT_TRUE(test, ane_boost_test_is_on(b));
	ane_boost_end(&s->ane);
	ane_boost_test_wait_off(b, 500);
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));
}

static void ane_boost_policy_remove_while_active_no_uaf_test(struct kunit *test)
{
	struct ane_boost_test_state *s = ane_boost_test_setup(test);
	struct ane_boost *b = &s->ane.boost;
	struct cpufreq_policy *policy;
	bool freed = false;

	WRITE_ONCE(boost_idle_ms, 100);
	policy = ane_boost_test_alloc_policy(test, 3204000, &freed);

	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_CREATE_POLICY,
						  policy), NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, kref_read(&policy->kobj.kref), 2U);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			FREQ_QOS_MIN_DEFAULT_VALUE);

	ane_boost_begin(&s->ane);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			3204000);

	/*
	 * Policy teardown while boost is active must remove the QoS request
	 * and release the kobject reference before the policy is freed and
	 * poisoned under slub_debug=FPZ.
	 */
	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_REMOVE_POLICY,
						  policy), NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			FREQ_QOS_MIN_DEFAULT_VALUE);
	KUNIT_EXPECT_EQ(test, kref_read(&policy->kobj.kref), 1U);

	kobject_put(&policy->kobj);
	KUNIT_ASSERT_TRUE(test, freed);

	/* Subsequent off-work, suspend, and exit must not touch freed memory. */
	ane_boost_end(&s->ane);
	WRITE_ONCE(boost_idle_ms, 0);
	flush_delayed_work(&b->off);
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));
	ane_boost_suspend(&s->ane);
	ane_boost_exit(&s->ane);
}

static void ane_boost_policy_dedup_and_hot_add_test(struct kunit *test)
{
	struct ane_boost_test_state *s = ane_boost_test_setup(test);
	struct ane_boost *b = &s->ane.boost;
	struct cpufreq_policy *pol_a, *pol_b;
	bool freed_a = false, freed_b = false;

	WRITE_ONCE(boost_idle_ms, 20);
	pol_a = ane_boost_test_alloc_policy(test, 2064000, &freed_a);

	/* Duplicate CREATE_POLICY notifications must deduplicate by policy. */
	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_CREATE_POLICY,
						  pol_a), NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_CREATE_POLICY,
						  pol_a), NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, kref_read(&pol_a->kobj.kref), 2U);
	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_REMOVE_POLICY,
						  pol_a), NOTIFY_OK);
	kobject_put(&pol_a->kobj);
	KUNIT_EXPECT_TRUE(test, freed_a);

	/* Hot-adding a policy while boost is already active applies max_freq. */
	pol_a = ane_boost_test_alloc_policy(test, 2064000, &freed_a);
	pol_b = ane_boost_test_alloc_policy(test, 3204000, &freed_b);
	ane_boost_begin(&s->ane);
	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_CREATE_POLICY,
						  pol_a), NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol_a->constraints,
						  FREQ_QOS_MIN),
			2064000);
	if (b->nslots >= 2) {
		KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb,
							  CPUFREQ_CREATE_POLICY,
							  pol_b), NOTIFY_OK);
		KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol_b->constraints,
							  FREQ_QOS_MIN),
				3204000);
	}

	/* Idle expiry lowers all tracked policies cleanly. */
	ane_boost_end(&s->ane);
	ane_boost_test_wait_off(b, 500);
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol_a->constraints,
						  FREQ_QOS_MIN),
			FREQ_QOS_MIN_DEFAULT_VALUE);
	if (b->nslots >= 2) {
		KUNIT_EXPECT_EQ(test, freq_qos_read_value(&pol_b->constraints,
							  FREQ_QOS_MIN),
				FREQ_QOS_MIN_DEFAULT_VALUE);
		KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb,
							  CPUFREQ_REMOVE_POLICY,
							  pol_b), NOTIFY_OK);
	}
	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_REMOVE_POLICY,
						  pol_a), NOTIFY_OK);
	kobject_put(&pol_a->kobj);
	kobject_put(&pol_b->kobj);
	KUNIT_EXPECT_TRUE(test, freed_a);
	KUNIT_EXPECT_TRUE(test, freed_b);

	/* CREATE_POLICY during stopping must be ignored. */
	pol_a = ane_boost_test_alloc_policy(test, 2064000, &freed_a);
	atomic_set(&b->stopping, 1);
	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_CREATE_POLICY,
						  pol_a), NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, kref_read(&pol_a->kobj.kref), 1U);
	kobject_put(&pol_a->kobj);
	KUNIT_EXPECT_TRUE(test, freed_a);
}

static void ane_boost_suspend_drops_pending_and_recovery_test(struct kunit *test)
{
	struct ane_boost_test_state *s = ane_boost_test_setup(test);
	struct ane_boost *b = &s->ane.boost;
	struct cpufreq_policy *policy;
	bool freed = false;

	WRITE_ONCE(boost_idle_ms, 5000);
	policy = ane_boost_test_alloc_policy(test, 3204000, &freed);
	KUNIT_EXPECT_EQ(test, ane_boost_policy_cb(&b->nb, CPUFREQ_CREATE_POLICY,
						  policy), NOTIFY_OK);

	/* Idle pending boost is dropped immediately by ane_boost_suspend(). */
	ane_boost_begin(&s->ane);
	ane_boost_end(&s->ane);
	KUNIT_ASSERT_TRUE(test, ane_boost_test_is_on(b));
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&b->off));
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			3204000);

	ane_boost_suspend(&s->ane);
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&b->off));
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			FREQ_QOS_MIN_DEFAULT_VALUE);

	/* Non-recovery suspend while busy preserves active submit boost. */
	ane_boost_begin(&s->ane);
	ane_boost_suspend(&s->ane);
	KUNIT_EXPECT_TRUE(test, ane_boost_test_is_on(b));
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			3204000);

	/* Recovery suspend clears busy and drops boost before power cycle. */
	s->ane.recovering = true;
	ane_boost_suspend(&s->ane);
	s->ane.recovering = false;
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));
	KUNIT_EXPECT_FALSE(test, b->busy);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			FREQ_QOS_MIN_DEFAULT_VALUE);

	/* Wedged system sleep likewise clears busy and drops CPU boost. */
	ane_boost_begin(&s->ane);
	KUNIT_EXPECT_TRUE(test, ane_boost_test_is_on(b));
	s->ane.sleep_wedged = true;
	ane_boost_suspend(&s->ane);
	s->ane.sleep_wedged = false;
	KUNIT_EXPECT_FALSE(test, ane_boost_test_is_on(b));
	KUNIT_EXPECT_FALSE(test, b->busy);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			FREQ_QOS_MIN_DEFAULT_VALUE);

	/* Next submit after suspend/recovery re-applies boost cleanly. */
	ane_boost_begin(&s->ane);
	KUNIT_EXPECT_TRUE(test, ane_boost_test_is_on(b));
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints,
						  FREQ_QOS_MIN),
			3204000);

	ane_boost_exit(&s->ane);
	KUNIT_EXPECT_EQ(test, kref_read(&policy->kobj.kref), 1U);
	kobject_put(&policy->kobj);
	KUNIT_EXPECT_TRUE(test, freed);
}

static struct kunit_case ane_boost_test_cases[] = {
	KUNIT_CASE(ane_boost_idle_increase_rearms_test),
	KUNIT_CASE(ane_boost_idle_positive_controls_test),
	KUNIT_CASE(ane_boost_policy_remove_while_active_no_uaf_test),
	KUNIT_CASE(ane_boost_policy_dedup_and_hot_add_test),
	KUNIT_CASE(ane_boost_suspend_drops_pending_and_recovery_test),
	{}
};

static struct kunit_suite ane_boost_test_suite = {
	.name = "ane-boost",
	.test_cases = ane_boost_test_cases,
};

kunit_test_suite(ane_boost_test_suite);

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
