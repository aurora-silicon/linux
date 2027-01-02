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
	init_completion(&sensor->drdy_done);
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

static void sep_sensor_test_remove_cleanup(void *data)
{
	struct spi_device *spi = data;

	if (spi_get_drvdata(spi))
		sep_sensor_remove(spi);
}

struct sep_sensor_test_wait {
	struct spi_device *spi;
	unsigned int timeout_ms;
	int rc;
	bool kthread_started;
	struct completion started;
	struct completion done;
};

static int sep_sensor_test_irq_wait_fn(void *data)
{
	struct sep_sensor_test_wait *w = data;
	struct sep_sensor_lifetime *sensor;

	complete(&w->started);
	sensor = sep_lock_sensor();
	if (!sensor) {
		w->rc = -ENODEV;
	} else {
		w->rc = sep_sensor_irq_wait_sensor(sensor, true, w->timeout_ms);
		sep_unlock_sensor(sensor);
	}
	complete_all(&w->done);
	return 0;
}

static void sep_sensor_test_wait_cleanup(void *data)
{
	struct sep_sensor_test_wait *w = data;

	if (w->spi && spi_get_drvdata(w->spi))
		sep_sensor_remove(w->spi);
	if (w->kthread_started)
		wait_for_completion(&w->done);
}

static bool sep_sensor_test_wait_for_waiter(struct sep_sensor_lifetime *sensor)
{
	int i;

	for (i = 0; i < 200; i++) {
		unsigned int waiters;

		mutex_lock(&sensor->lock);
		waiters = sensor->irq_waiters;
		mutex_unlock(&sensor->lock);
		if (waiters > 0)
			return true;
		usleep_range(1000, 2000);
	}
	return false;
}

/* Draining stale DRDY completions must clear all queued edges without reinit. */
static void sep_sensor_drdy_drain_clears_queued_signals(struct kunit *test)
{
	struct sep_sensor_lifetime sensor = {};

	init_completion(&sensor.drdy_done);
	complete(&sensor.drdy_done);
	complete(&sensor.drdy_done);
	complete(&sensor.drdy_done);

	sep_sensor_drdy_drain_locked(&sensor);
	KUNIT_EXPECT_FALSE(test, try_wait_for_completion(&sensor.drdy_done));
}

/* IRQ setup, arm, and wait must refuse or skip operations while asleep. */
static void sep_sensor_irq_ops_refuse_asleep_sensor(struct kunit *test)
{
	struct spi_device *spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	struct sep_sensor_lifetime *sensor;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  sep_sensor_test_remove_cleanup,
						  spi),
			0);
	sensor = sep_sensor_test_bind_fake(test, spi);
	KUNIT_ASSERT_NOT_NULL(test, sensor);

	KUNIT_EXPECT_EQ(test, sep_sensor_suspend(&spi->dev), 0);
	KUNIT_EXPECT_EQ(test, sep_sensor_irq_setup(), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, sep_sensor_irq_wait(10), -ESHUTDOWN);
	complete(&sensor->drdy_done);
	mutex_lock(&sensor->lock);
	sep_sensor_irq_arm_sensor(sensor, true);
	mutex_unlock(&sensor->lock);
	KUNIT_EXPECT_TRUE(test, try_wait_for_completion(&sensor->drdy_done));

	KUNIT_EXPECT_EQ(test, sep_sensor_resume(&spi->dev), 0);
	complete(&sensor->drdy_done);
	mutex_lock(&sensor->lock);
	sep_sensor_irq_arm_sensor(sensor, true);
	mutex_unlock(&sensor->lock);
	KUNIT_EXPECT_FALSE(test, try_wait_for_completion(&sensor->drdy_done));
	KUNIT_EXPECT_EQ(test, sep_sensor_irq_setup(), -ENODEV);
	KUNIT_EXPECT_EQ(test, sep_sensor_irq_wait(10), -ENODEV);
}

/*
 * Waiting on DRDY must drop sensor->lock so suspend proceeds immediately, wakes
 * the waiter, and reports -ESHUTDOWN even if resume races before re-lock.
 */
static void sep_sensor_irq_wait_wakes_on_suspend_without_stalling(struct kunit *test)
{
	struct spi_device *spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	struct sep_sensor_test_wait *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	struct sep_sensor_lifetime *sensor;
	struct task_struct *task;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_ASSERT_NOT_NULL(test, w);
	w->spi = spi;
	w->timeout_ms = 5000;
	init_completion(&w->started);
	init_completion(&w->done);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  sep_sensor_test_wait_cleanup,
						  w),
			0);
	sensor = sep_sensor_test_bind_fake(test, spi);

	task = kthread_run(sep_sensor_test_irq_wait_fn, w, "sep-drdy-susp");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	w->kthread_started = true;
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&w->started, 2 * HZ));
	KUNIT_ASSERT_TRUE(test, sep_sensor_test_wait_for_waiter(sensor));

	KUNIT_EXPECT_EQ(test, sep_sensor_suspend(&spi->dev), 0);
	KUNIT_EXPECT_EQ(test, sep_sensor_resume(&spi->dev), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&w->done, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->rc, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, sensor->irq_waiters, 0U);
}

/*
 * Remove must not stall on a thread waiting in DRDY and must wake it to return
 * -ENODEV while refcounting keeps @sensor alive until the waiter unlocks.
 */
static void sep_sensor_irq_wait_wakes_on_remove_without_stalling(struct kunit *test)
{
	struct spi_device *spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	struct sep_sensor_test_wait *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	struct sep_sensor_lifetime *sensor;
	struct task_struct *task;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_ASSERT_NOT_NULL(test, w);
	w->spi = spi;
	w->timeout_ms = 5000;
	init_completion(&w->started);
	init_completion(&w->done);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  sep_sensor_test_wait_cleanup,
						  w),
			0);
	sensor = sep_sensor_test_bind_fake(test, spi);

	task = kthread_run(sep_sensor_test_irq_wait_fn, w, "sep-drdy-rm");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	w->kthread_started = true;
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&w->started, 2 * HZ));
	KUNIT_ASSERT_TRUE(test, sep_sensor_test_wait_for_waiter(sensor));

	sep_sensor_remove(spi);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&w->done, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->rc, -ENODEV);
	KUNIT_EXPECT_NULL(test, sep_lock_sensor());
}

struct sep_sensor_test_lock_wait {
	struct spi_device *spi;
	struct sep_sensor_lifetime *held_sensor;
	bool kthread_started;
	struct completion started;
	struct completion done;
	struct sep_sensor_lifetime *got;
};

static int sep_sensor_test_lock_fn(void *data)
{
	struct sep_sensor_test_lock_wait *lw = data;

	complete(&lw->started);
	lw->got = sep_lock_sensor();
	if (lw->got)
		sep_unlock_sensor(lw->got);
	complete_all(&lw->done);
	return 0;
}

static void sep_sensor_test_lock_wait_cleanup(void *data)
{
	struct sep_sensor_test_lock_wait *lw = data;

	if (lw->held_sensor) {
		struct sep_sensor_lifetime *held = lw->held_sensor;

		lw->held_sensor = NULL;
		sep_unlock_sensor(held);
	}
	if (lw->kthread_started)
		wait_for_completion(&lw->done);
	if (lw->spi && spi_get_drvdata(lw->spi))
		sep_sensor_remove(lw->spi);
}

/*
 * A caller waiting for sensor->lock inside sep_lock_sensor() must not hold
 * sep_sensor_registry_lock across the wait.
 */
static void sep_sensor_lock_releases_registry_before_sensor_lock(struct kunit *test)
{
	struct spi_device *spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	struct spi_device *other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	struct sep_sensor_test_lock_wait *lw = kunit_kzalloc(test, sizeof(*lw), GFP_KERNEL);
	struct sep_sensor_lifetime *sensor, *locked;
	struct task_struct *task;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_ASSERT_NOT_NULL(test, other);
	KUNIT_ASSERT_NOT_NULL(test, lw);
	lw->spi = spi;
	init_completion(&lw->started);
	init_completion(&lw->done);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  sep_sensor_test_lock_wait_cleanup,
						  lw),
			0);
	sensor = sep_sensor_test_bind_fake(test, spi);
	locked = sep_lock_sensor();
	lw->held_sensor = locked;
	KUNIT_ASSERT_PTR_EQ(test, locked, sensor);

	task = kthread_run(sep_sensor_test_lock_fn, lw, "sep-lock-wait");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	lw->kthread_started = true;
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&lw->started, 2 * HZ));
	usleep_range(5000, 10000);

	/* sep_sensor_probe() takes sep_sensor_registry_lock and must not stall. */
	KUNIT_EXPECT_EQ(test, sep_sensor_probe(other), -EBUSY);
	KUNIT_EXPECT_FALSE(test, completion_done(&lw->done));

	lw->held_sensor = NULL;
	sep_unlock_sensor(sensor);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&lw->done, 2 * HZ));
	KUNIT_EXPECT_PTR_EQ(test, lw->got, sensor);
}

/* Transfer helpers must reject zero lengths and lengths exceeding U32_MAX. */
static void sep_sensor_xfer_rejects_zero_and_over_u32_len(struct kunit *test)
{
	struct spi_device *fake_spi = kunit_kzalloc(test, sizeof(*fake_spi), GFP_KERNEL);
	struct spi_device *saved_spi;
	size_t over_u32 = (size_t)U32_MAX + 1;
	u8 buf[4] = {};

	KUNIT_ASSERT_NOT_NULL(test, fake_spi);
	mutex_lock(&sep_sensor_registry_lock);
	saved_spi = sep_spi;
	sep_spi = fake_spi;

	KUNIT_EXPECT_EQ(test, sep_sensor_xfer_locked(buf, buf, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, sep_sensor_xfer_tx_locked(buf, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, sep_sensor_xfer2_locked(buf, 0, buf, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, sep_sensor_xfer2_locked(buf, 1, buf, 0), -EINVAL);

	if (sizeof(size_t) > sizeof(u32)) {
		KUNIT_EXPECT_EQ(test, sep_sensor_xfer_locked(buf, buf, over_u32), -EINVAL);
		KUNIT_EXPECT_EQ(test, sep_sensor_xfer_tx_locked(buf, over_u32), -EINVAL);
		KUNIT_EXPECT_EQ(test, sep_sensor_xfer2_locked(buf, over_u32, buf, 1), -EINVAL);
		KUNIT_EXPECT_EQ(test, sep_sensor_xfer2_locked(buf, 1, buf, over_u32), -EINVAL);
	}

	sep_spi = saved_spi;
	mutex_unlock(&sep_sensor_registry_lock);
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
	KUNIT_CASE(sep_sensor_drdy_drain_clears_queued_signals),
	KUNIT_CASE(sep_sensor_irq_ops_refuse_asleep_sensor),
	KUNIT_CASE(sep_sensor_irq_wait_wakes_on_suspend_without_stalling),
	KUNIT_CASE(sep_sensor_irq_wait_wakes_on_remove_without_stalling),
	KUNIT_CASE(sep_sensor_lock_releases_registry_before_sensor_lock),
	KUNIT_CASE(sep_sensor_xfer_rejects_zero_and_over_u32_len),
	{}
};

static struct kunit_suite sep_sensor_sleep_suite = {
	.name = "apple_sep_sensor_sleep",
	.init = sep_sensor_test_init,
	.test_cases = sep_sensor_sleep_cases,
};

kunit_test_suite(sep_sensor_sleep_suite);
