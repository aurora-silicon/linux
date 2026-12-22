// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* KUnit tests for the fingerprint sensor's system sleep. No hardware is touched. */

#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/kthread.h>

struct sep_fake_hw {
	/* 's' for a send, '0' and '1' for power writes, in order. */
	char calls[8];
	unsigned int ncalls;
	u8 sent[16];
	size_t sent_len;
	int send_rc;
	int power_rc;
};

static struct sep_fake_hw *sep_fake(void)
{
	return kunit_get_current_test()->priv;
}

static void sep_fake_note(struct sep_fake_hw *f, char call)
{
	if (f->ncalls < ARRAY_SIZE(f->calls))
		f->calls[f->ncalls++] = call;
}

static int sep_fake_send(const void *tx, size_t len)
{
	struct sep_fake_hw *f = sep_fake();

	sep_fake_note(f, 's');
	f->sent_len = min(len, sizeof(f->sent));
	memcpy(f->sent, tx, f->sent_len);
	return f->send_rc;
}

static int sep_fake_set_power(int on)
{
	struct sep_fake_hw *f = sep_fake();

	sep_fake_note(f, on ? '1' : '0');
	return f->power_rc;
}

static const struct sep_sensor_hw sep_fake_hw = {
	.set_power = sep_fake_set_power,
	.send = sep_fake_send,
};

static int sep_sensor_test_init(struct kunit *test)
{
	test->priv = kunit_kzalloc(test, sizeof(struct sep_fake_hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, test->priv);
	return 0;
}

static void sep_sensor_sleep_sends_the_command_then_cuts_power(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = true };

	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_locked(&sensor, &sep_fake_hw), 0);
	KUNIT_ASSERT_EQ(test, f->ncalls, 2U);
	KUNIT_EXPECT_MEMEQ(test, f->calls, "s0", 2);
	KUNIT_EXPECT_EQ(test, f->sent_len, sizeof(sep_sensor_cmd_sleep));
	KUNIT_EXPECT_MEMEQ(test, f->sent, sep_sensor_cmd_sleep, sizeof(sep_sensor_cmd_sleep));
	KUNIT_EXPECT_FALSE(test, sensor.powered);
	KUNIT_EXPECT_TRUE(test, sensor.asleep);
}

static void sep_sensor_sleep_leaves_an_unpowered_sensor_alone(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = false };

	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_locked(&sensor, &sep_fake_hw), 0);
	KUNIT_EXPECT_EQ(test, f->ncalls, 0U);
	KUNIT_EXPECT_FALSE(test, sensor.powered);
	KUNIT_EXPECT_TRUE(test, sensor.asleep);
}

static void sep_sensor_sleep_cuts_power_when_the_command_fails(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = true };

	f->send_rc = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_locked(&sensor, &sep_fake_hw), 0);
	KUNIT_ASSERT_EQ(test, f->ncalls, 2U);
	KUNIT_EXPECT_MEMEQ(test, f->calls, "s0", 2);
	KUNIT_EXPECT_FALSE(test, sensor.powered);
}

static void sep_sensor_sleep_counts_a_failed_power_off_as_on(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = true };

	f->power_rc = -EIO;
	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_locked(&sensor, &sep_fake_hw), -EIO);
	KUNIT_EXPECT_TRUE(test, sensor.powered);
	KUNIT_EXPECT_TRUE(test, sensor.asleep);
}

static void sep_sensor_requests_wait_for_the_resume(struct kunit *test)
{
	struct sep_sensor_lifetime sensor = { .powered = true };
	struct device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_EXPECT_EQ(test, sep_sensor_awake_locked(&sensor), 0);
	sep_sensor_sleep_locked(&sensor, &sep_fake_hw);
	KUNIT_EXPECT_EQ(test, sep_sensor_awake_locked(&sensor), -ESHUTDOWN);

	dev_set_drvdata(dev, &sensor);
	KUNIT_EXPECT_EQ(test, sep_sensor_resume(dev), 0);
	KUNIT_EXPECT_EQ(test, sep_sensor_awake_locked(&sensor), 0);
	/* The resume powers nothing: the next bring-up does. */
	KUNIT_EXPECT_FALSE(test, sensor.powered);
	KUNIT_EXPECT_EQ(test, ((struct sep_fake_hw *)test->priv)->ncalls, 2U);
}

static void sep_sensor_power_writes_are_tracked(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = {};

	KUNIT_EXPECT_EQ(test, sep_sensor_write_power(&sensor, &sep_fake_hw, 1), 0);
	KUNIT_EXPECT_TRUE(test, sensor.powered);
	KUNIT_EXPECT_EQ(test, sep_sensor_write_power(&sensor, &sep_fake_hw, 0), 0);
	KUNIT_EXPECT_FALSE(test, sensor.powered);

	f->power_rc = -EIO;
	KUNIT_EXPECT_EQ(test, sep_sensor_write_power(&sensor, &sep_fake_hw, 1), -EIO);
	KUNIT_EXPECT_TRUE(test, sensor.powered);
	sensor.powered = false;
	KUNIT_EXPECT_EQ(test, sep_sensor_write_power(&sensor, &sep_fake_hw, 0), -EIO);
	KUNIT_EXPECT_TRUE(test, sensor.powered);
}

/* Framed like the driver's other commands: 0x80, opcode, then the length at 3. */
static void sep_sensor_sleep_command_is_framed(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, sizeof(sep_sensor_cmd_sleep), (size_t)7);
	KUNIT_EXPECT_EQ(test, sep_sensor_cmd_sleep[0], (u8)0x80);
	KUNIT_EXPECT_EQ(test, sep_sensor_cmd_sleep[1], (u8)0x31);
	KUNIT_EXPECT_EQ(test, (size_t)get_unaligned_le16(&sep_sensor_cmd_sleep[3]),
			sizeof(sep_sensor_cmd_sleep));
}

struct sep_sensor_test_remove {
	struct spi_device *spi;
	struct completion started;
	struct completion done;
};

static int sep_sensor_test_remove_fn(void *data)
{
	struct sep_sensor_test_remove *rm = data;

	complete(&rm->started);
	sep_sensor_remove(rm->spi);
	complete(&rm->done);
	return 0;
}

static struct sep_sensor_lifetime *
sep_sensor_test_bind_fake(struct kunit *test, struct spi_device *spi)
{
	struct sep_sensor_lifetime *sensor, *prev;

	sensor = kzalloc_obj(*sensor);
	KUNIT_ASSERT_NOT_NULL(test, sensor);
	mutex_init(&sensor->lock);
	refcount_set(&sensor->refs, 1);

	mutex_lock(&sep_sensor_registry_lock);
	prev = sep_active_sensor;
	if (!prev) {
		spi_set_drvdata(spi, sensor);
		sep_active_sensor = sensor;
	}
	mutex_unlock(&sep_sensor_registry_lock);
	if (prev) {
		sep_sensor_put(sensor);
		KUNIT_ASSERT_NULL(test, prev);
	}
	return sensor;
}

/*
 * Holding sensor->lock across a concurrent sep_sensor_remove() must keep
 * @sensor alive even after remove finishes and drops the binding reference,
 * so the caller's mutex_unlock() slowpath never touches freed slab memory.
 */
static void sep_sensor_remove_keeps_lifetime_until_unlock(struct kunit *test)
{
	struct spi_device *spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	struct sep_sensor_lifetime *sensor, *locked;
	struct sep_sensor_test_remove rm;
	struct task_struct *task;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	sensor = sep_sensor_test_bind_fake(test, spi);

	locked = sep_lock_sensor();
	KUNIT_ASSERT_PTR_EQ(test, locked, sensor);
	KUNIT_EXPECT_EQ(test, refcount_read(&sensor->refs), 2U);

	rm.spi = spi;
	init_completion(&rm.started);
	init_completion(&rm.done);
	task = kthread_run(sep_sensor_test_remove_fn, &rm, "sep-sensor-rm");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&rm.started, 2 * HZ));

	/* Remove must block on sensor->lock while the caller holds it. */
	KUNIT_EXPECT_FALSE(test, wait_for_completion_timeout(&rm.done, HZ / 20));

	/*
	 * Split mutex_unlock() and sep_sensor_put() to deterministically cover
	 * the worst-case interleaving where remove returns and drops its ref
	 * before the unlocking caller finishes.
	 */
	mutex_unlock(&sensor->lock);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&rm.done, 2 * HZ));

	KUNIT_EXPECT_NULL(test, spi_get_drvdata(spi));
	KUNIT_EXPECT_NULL(test, sep_lock_sensor());
	KUNIT_EXPECT_EQ(test, refcount_read(&sensor->refs), 1U);

	sep_sensor_put(sensor);
}

/*
 * Repeated concurrent sep_unlock_sensor() vs sep_sensor_remove() stress to
 * catch mutex slowpath slab UAFs under slub_debug=FPZ and DEBUG_MUTEXES.
 */
static void sep_sensor_unlock_remove_race_stress(struct kunit *test)
{
	struct spi_device *spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	struct sep_sensor_test_remove rm;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	for (i = 0; i < 64; i++) {
		struct sep_sensor_lifetime *sensor, *locked;
		struct task_struct *task;

		sensor = sep_sensor_test_bind_fake(test, spi);
		locked = sep_lock_sensor();
		KUNIT_ASSERT_PTR_EQ(test, locked, sensor);

		rm.spi = spi;
		init_completion(&rm.started);
		init_completion(&rm.done);
		task = kthread_run(sep_sensor_test_remove_fn, &rm,
				   "sep-sensor-race");
		KUNIT_ASSERT_FALSE(test, IS_ERR(task));
		KUNIT_ASSERT_TRUE(test,
				  wait_for_completion_timeout(&rm.started, 2 * HZ));
		/* Give remove time to queue as a contended waiter on sensor->lock. */
		usleep_range(50, 150);

		sep_unlock_sensor(sensor);
		KUNIT_ASSERT_TRUE(test,
				  wait_for_completion_timeout(&rm.done, 2 * HZ));
		KUNIT_EXPECT_NULL(test, spi_get_drvdata(spi));
		KUNIT_EXPECT_NULL(test, sep_lock_sensor());
	}
}

/* A rejected probe (-EBUSY) must free its own lifetime without disturbing active. */
static void sep_sensor_probe_busy_drops_rejected_lifetime(struct kunit *test)
{
	struct spi_device *active_spi = kunit_kzalloc(test, sizeof(*active_spi), GFP_KERNEL);
	struct spi_device *other_spi = kunit_kzalloc(test, sizeof(*other_spi), GFP_KERNEL);
	struct sep_sensor_lifetime *sensor;

	KUNIT_ASSERT_NOT_NULL(test, active_spi);
	KUNIT_ASSERT_NOT_NULL(test, other_spi);
	sensor = sep_sensor_test_bind_fake(test, active_spi);

	KUNIT_EXPECT_EQ(test, sep_sensor_probe(other_spi), -EBUSY);
	KUNIT_EXPECT_NULL(test, spi_get_drvdata(other_spi));
	KUNIT_EXPECT_PTR_EQ(test, spi_get_drvdata(active_spi), sensor);
	KUNIT_EXPECT_EQ(test, refcount_read(&sensor->refs), 1U);

	sep_sensor_remove(active_spi);
	KUNIT_EXPECT_NULL(test, spi_get_drvdata(active_spi));
	KUNIT_EXPECT_NULL(test, sep_lock_sensor());
}

static struct kunit_case sep_sensor_sleep_cases[] = {
	KUNIT_CASE(sep_sensor_sleep_sends_the_command_then_cuts_power),
	KUNIT_CASE(sep_sensor_sleep_leaves_an_unpowered_sensor_alone),
	KUNIT_CASE(sep_sensor_sleep_cuts_power_when_the_command_fails),
	KUNIT_CASE(sep_sensor_sleep_counts_a_failed_power_off_as_on),
	KUNIT_CASE(sep_sensor_requests_wait_for_the_resume),
	KUNIT_CASE(sep_sensor_power_writes_are_tracked),
	KUNIT_CASE(sep_sensor_sleep_command_is_framed),
	KUNIT_CASE(sep_sensor_remove_keeps_lifetime_until_unlock),
	KUNIT_CASE(sep_sensor_unlock_remove_race_stress),
	KUNIT_CASE(sep_sensor_probe_busy_drops_rejected_lifetime),
	{}
};

static struct kunit_suite sep_sensor_sleep_suite = {
	.name = "apple_sep_sensor_sleep",
	.init = sep_sensor_test_init,
	.test_cases = sep_sensor_sleep_cases,
};

kunit_test_suite(sep_sensor_sleep_suite);
