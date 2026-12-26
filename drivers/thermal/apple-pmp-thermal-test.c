// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the Apple PMP thermal driver
 *
 * They call the functions of the driver itself, on this file's copy of it. The
 * temperatures and the cpufreq policies come from the test, and nothing is
 * published to a GPU.
 */
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kobject.h>
#include <linux/platform_device.h>
#include <linux/soc/apple/pmp-telemetry.h>

static u64 pmp_test_gpu_epoch(const struct apple_pmp_sensor_data *data)
{
	return 0;
}

static void pmp_test_gpu_publish(const struct apple_pmp_sensor_data *data, u64 epoch,
				 unsigned int level, u64 sample_ns)
{
}

/* The PMP driver needs Rust, which these tests do not. */
#define apple_pmp_gpu_epoch	pmp_test_gpu_epoch
#define apple_pmp_gpu_publish	pmp_test_gpu_publish

/* This copy must never bind to a real PMP. */
#undef module_platform_driver
#define module_platform_driver(drv) \
	static struct platform_driver * const pmp_test_driver __maybe_unused = &(drv)

#include "apple-pmp-thermal.c"

#define PMP_TEST_MIN_KHZ	1000000
#define PMP_TEST_MAX_KHZ	3000000

static struct cpufreq_frequency_table pmp_test_table[] = {
	{ .frequency = PMP_TEST_MIN_KHZ },
	{ .frequency = 2000000 },
	{ .frequency = PMP_TEST_MAX_KHZ },
	{ .frequency = CPUFREQ_TABLE_END },
};

struct pmp_test {
	struct apple_pmp_sensor_data sensors;
	long mc;
	struct cpufreq_policy policy[2];
	struct work_struct work;
	struct completion sampled;
	bool cpus_idle;
};

/* The policies are the test's memory: no last reference frees them. */
static const struct kobj_type pmp_test_policy_ktype = {};

static int pmp_test_read(void *cookie, unsigned int channel, long *value)
{
	struct pmp_test *t = cookie;

	*value = t->mc;
	return 0;
}

/* As apple_pmp_poll_work() begins. */
static void pmp_test_sample(struct work_struct *work)
{
	struct pmp_test *t = container_of(work, struct pmp_test, work);

	t->cpus_idle = apple_pmp_cpus_idle(ktime_get_ns());
	apple_pmp_sample(t->cpus_idle);
	complete(&t->sampled);
}

static int pmp_test_init(struct kunit *test)
{
	struct pmp_test *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	test->priv = t;
	t->sensors.read = pmp_test_read;
	t->sensors.cookie = t;
	INIT_WORK(&t->work, pmp_test_sample);
	init_completion(&t->sampled);

	/* As apple_pmp_thermal_probe() and apple_pmp_thermal_setup() do. */
	pmp_thermal.sensors = &t->sensors;
	pmp_thermal.critical = (struct apple_pmp_confirmation) {};
	pmp_thermal.critical_dumped = false;
	apple_pmp_power_init(&pmp_thermal.power);
	apple_pmp_cooling_init(&pmp_thermal.cooling);
	pmp_thermal.enabled = true;
	return 0;
}

static void pmp_test_exit(struct kunit *test)
{
	if (test->priv)
		apple_pmp_thermal_cleanup();
}

static s32 pmp_test_max(struct cpufreq_policy *policy)
{
	return freq_qos_read_value(&policy->constraints, FREQ_QOS_MAX);
}

/* The driver holds cluster @i, which is cool: its guard limits nothing. */
static struct cpufreq_policy *pmp_test_cluster(struct kunit *test, unsigned int i)
{
	struct apple_pmp_cluster *c = &pmp_thermal.clusters[i];
	struct pmp_test *t = test->priv;
	struct cpufreq_policy *policy = &t->policy[i];
	int ret;

	policy->cpu = cpumask_first(cpu_online_mask);
	policy->freq_table = pmp_test_table;
	policy->freq_table_sorted = CPUFREQ_TABLE_SORTED_ASCENDING;
	policy->cpuinfo.min_freq = PMP_TEST_MIN_KHZ;
	policy->cpuinfo.max_freq = PMP_TEST_MAX_KHZ;
	init_rwsem(&policy->rwsem);
	freq_constraints_init(&policy->constraints);
	kobject_init(&policy->kobj, &pmp_test_policy_ktype);

	/* apple_pmp_discover_clusters() returns a policy with a reference. */
	kobject_get(&policy->kobj);
	c->policy = policy;
	cpus_read_lock();
	ret = apple_pmp_add_cluster(i);
	cpus_read_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, pmp_test_max(policy), PMP_TEST_MIN_KHZ);

	ret = freq_qos_update_request(&c->guard, FREQ_QOS_MAX_DEFAULT_VALUE);
	KUNIT_ASSERT_GE(test, ret, 0);
	KUNIT_EXPECT_EQ(test, pmp_test_max(policy), PMP_TEST_MAX_KHZ);
	return policy;
}

/* A cluster fails to come online: cpufreq frees its policy, the other one stays. */
static void pmp_test_policy_removed(struct kunit *test)
{
	struct cpufreq_policy *kept = pmp_test_cluster(test, 0);
	struct cpufreq_policy *gone = pmp_test_cluster(test, 1);
	struct pmp_test *t = test->priv;
	unsigned int i;
	int ret;

	cpus_read_lock();
	ret = apple_pmp_policy_notify(&apple_pmp_policy_nb, CPUFREQ_REMOVE_POLICY, gone);
	cpus_read_unlock();
	KUNIT_EXPECT_EQ(test, ret, NOTIFY_OK);

	/* cpufreq_policy_free() waits until its own reference is the last one. */
	KUNIT_EXPECT_EQ(test, kref_read(&gone->kobj.kref), 1);
	/* The requests of the guard and of the cooling device are gone too. */
	KUNIT_EXPECT_TRUE(test, plist_head_empty(&gone->constraints.max_freq.list));

	/* The other cluster is still held back, and a critical die is still seen. */
	t->mc = APPLE_PMP_CRITICAL_MC;
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ(test, apple_pmp_sample(false), 0);
		fsleep(6000);
	}
	KUNIT_EXPECT_TRUE(test, pmp_thermal.critical.confirmed);
	KUNIT_EXPECT_EQ(test, kref_read(&kept->kobj.kref), 2);
	KUNIT_EXPECT_EQ(test, pmp_test_max(kept), PMP_TEST_MIN_KHZ);
}

/* A CPU that cpufreq did not take must not come online. */
static void pmp_test_cpu_without_policy(struct kunit *test)
{
	unsigned int cpu = cpumask_first(cpu_online_mask);

	if (cpufreq_cpu_policy(cpu))
		kunit_skip(test, "a cpufreq driver has this CPU");
	KUNIT_EXPECT_EQ(test, apple_pmp_cpu_online(cpu), -ENODEV);
}

/* Critical temperatures count while CPU hotplug does not finish. */
static void pmp_test_hotplug_busy(struct kunit *test)
{
	struct pmp_test *t = test->priv;
	unsigned long left;

	t->mc = APPLE_PMP_CRITICAL_MC;
	pmp_thermal.idle.cpus_idle = true;
	cpus_write_lock();
	queue_work(system_dfl_wq, &t->work);
	left = wait_for_completion_timeout(&t->sampled, 10 * HZ);
	cpus_write_unlock();
	/* A sample that waited for the lock ends now. */
	flush_work(&t->work);

	KUNIT_EXPECT_NE(test, left, 0UL);
	KUNIT_EXPECT_EQ(test, pmp_thermal.critical.count, 1U);
	/* The CPUs count as busy, whatever the last answer was. */
	KUNIT_EXPECT_FALSE(test, t->cpus_idle);
}

static struct kunit_case pmp_test_cases[] = {
	KUNIT_CASE(pmp_test_policy_removed),
	KUNIT_CASE(pmp_test_cpu_without_policy),
	KUNIT_CASE(pmp_test_hotplug_busy),
	{}
};

static struct kunit_suite pmp_test_suite = {
	.name = "apple-pmp-thermal",
	.init = pmp_test_init,
	.exit = pmp_test_exit,
	.test_cases = pmp_test_cases,
};

kunit_test_suite(pmp_test_suite);
