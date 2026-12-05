// SPDX-License-Identifier: GPL-2.0-only
/* Included by centauri_pci.c to exercise the recovery/PM notifier state machine. */
#include <kunit/test.h>

static struct centauri *centauri_test_alloc(struct kunit *test)
{
	struct centauri *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, c);
	mutex_init(&c->boot_lock);
	spin_lock_init(&c->recover_lock);
	INIT_DELAYED_WORK(&c->recover_work, centauri_recover_worker);
	c->warm_reset = true;
	return c;
}

static void centauri_pm_prepare_refuses_active_recovery_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	KUNIT_ASSERT_TRUE(test, centauri_recover_begin(c, true, 2 * HZ));
	KUNIT_EXPECT_EQ(test, c->recover_active, 1U);

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_HIBERNATION_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_RESTORE_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);

	centauri_recover_end(c);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);
}

static void centauri_pm_defers_and_requeues_recovery_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_HIBERNATION_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, c->pm_sleeping);

	/* Debugfs boot steps are refused without queuing a deferred recovery. */
	KUNIT_EXPECT_FALSE(test, centauri_recover_begin(c, false, 0));
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);

	/* Recovery requests while sleeping are deferred, keeping the shortest delay. */
	KUNIT_EXPECT_FALSE(test, centauri_queue_recovery(c, 10 * HZ));
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 10 * HZ);

	centauri_recovery_request(c, "kunit");
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 2 * HZ);

	/* Longer delays must not push out a shorter deferred restart. */
	KUNIT_EXPECT_FALSE(test, centauri_queue_recovery(c, 10 * HZ));
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 2 * HZ);

	/* A worker racing into its entry check while sleeping defers with 0 delay. */
	centauri_recover_worker(&c->recover_work.work);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 0UL);

	/*
	 * Keep the worker from actually running on a synthetic centauri struct
	 * when PM_POST_* requeues with 0 delay: mark removing before PM_POST_*
	 * here, and verify the non-removing requeue in the retry backoff test.
	 */
	WRITE_ONCE(c->removing, true);
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_HIBERNATION, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));
}

static void centauri_pm_cancels_pending_recovery_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	if (!centauri_wq)
		kunit_skip(test, "centauri_wq not initialized");

	KUNIT_ASSERT_TRUE(test, centauri_queue_recovery(c, 60 * HZ));
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&c->recover_work));

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_GT(test, c->recover_deferred_delay, 10 * HZ);
	KUNIT_EXPECT_LE(test, c->recover_deferred_delay, 60 * HZ);

	/* Removing the device suppresses the PM_POST_* requeue. */
	WRITE_ONCE(c->removing, true);
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_SUSPEND, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));
}

static void centauri_pm_preserves_retry_backoff_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	if (!centauri_wq)
		kunit_skip(test, "centauri_wq not initialized");

	KUNIT_ASSERT_TRUE(test, centauri_queue_recovery(c, 10 * HZ));
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_GT(test, c->recover_deferred_delay, 5 * HZ);
	KUNIT_EXPECT_LE(test, c->recover_deferred_delay, 10 * HZ);

	/* Vetoed suspend runs POST without sleeping and preserves the retry backoff. */
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_SUSPEND, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&c->recover_work));
	KUNIT_EXPECT_TRUE(test, time_after(c->recover_deadline, jiffies + 5 * HZ));

	WRITE_ONCE(c->removing, true);
	cancel_delayed_work_sync(&c->recover_work);
}

static struct kunit_case centauri_pci_cases[] = {
	KUNIT_CASE(centauri_pm_prepare_refuses_active_recovery_test),
	KUNIT_CASE(centauri_pm_defers_and_requeues_recovery_test),
	KUNIT_CASE(centauri_pm_cancels_pending_recovery_test),
	KUNIT_CASE(centauri_pm_preserves_retry_backoff_test),
	{}
};

static struct kunit_suite centauri_pci_suite = {
	.name = "apple-centauri-pci",
	.test_cases = centauri_pci_cases,
};

kunit_test_suite(centauri_pci_suite);
