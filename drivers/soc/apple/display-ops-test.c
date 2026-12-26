// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by display-ops.c. */

#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kthread.h>

static const int display_ops_test_a, display_ops_test_b;

static void display_ops_lookup_test(struct kunit *test)
{
	static APPLE_DISPLAY_OPS_SLOT(slot);

	/* No provider: the caller takes its fallback and holds nothing. */
	KUNIT_EXPECT_NULL(test, apple_display_ops_get(&slot));
	KUNIT_EXPECT_FALSE(test, rwsem_is_locked(&slot.lock));

	KUNIT_ASSERT_EQ(test, apple_display_ops_register(&slot, &display_ops_test_a), 0);
	KUNIT_EXPECT_EQ(test, apple_display_ops_register(&slot, &display_ops_test_b), -EBUSY);

	/* The refused provider did not replace the first, which a caller holds. */
	KUNIT_EXPECT_PTR_EQ(test, apple_display_ops_get(&slot), (const void *)&display_ops_test_a);
	KUNIT_EXPECT_TRUE(test, rwsem_is_locked(&slot.lock));
	apple_display_ops_put(&slot);
	KUNIT_EXPECT_FALSE(test, rwsem_is_locked(&slot.lock));

	apple_display_ops_unregister(&slot, &display_ops_test_a);
	KUNIT_EXPECT_NULL(test, apple_display_ops_get(&slot));

	/* A provider loaded later is found. */
	KUNIT_ASSERT_EQ(test, apple_display_ops_register(&slot, &display_ops_test_b), 0);
	KUNIT_EXPECT_PTR_EQ(test, apple_display_ops_get(&slot), (const void *)&display_ops_test_b);
	apple_display_ops_put(&slot);
	apple_display_ops_unregister(&slot, &display_ops_test_b);
}

struct display_ops_unload {
	struct apple_display_ops_slot *slot;
	struct completion started, done;
};

static int display_ops_unload_thread(void *data)
{
	struct display_ops_unload *unload = data;

	complete(&unload->started);
	apple_display_ops_unregister(unload->slot, &display_ops_test_a);
	complete(&unload->done);
	return 0;
}

/* A provider's module exit must not get past a call that still runs its code. */
static void display_ops_unload_test(struct kunit *test)
{
	static APPLE_DISPLAY_OPS_SLOT(slot);
	static struct display_ops_unload unload;
	struct task_struct *task;
	const void *ops;

	unload.slot = &slot;
	init_completion(&unload.started);
	init_completion(&unload.done);
	KUNIT_ASSERT_EQ(test, apple_display_ops_register(&slot, &display_ops_test_a), 0);
	ops = apple_display_ops_get(&slot);
	KUNIT_EXPECT_PTR_EQ(test, ops, (const void *)&display_ops_test_a);

	task = kthread_run(display_ops_unload_thread, &unload, "display-ops-unload");
	if (IS_ERR(task)) {
		apple_display_ops_put(&slot);
		apple_display_ops_unregister(&slot, &display_ops_test_a);
		KUNIT_FAIL_AND_ABORT(test, "no thread: %ld", PTR_ERR(task));
	}
	wait_for_completion(&unload.started);
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&unload.done, msecs_to_jiffies(50)), 0UL);

	apple_display_ops_put(&slot);
	wait_for_completion(&unload.done);
	KUNIT_EXPECT_NULL(test, apple_display_ops_get(&slot));
}

/* Every built-in provider registered all of its operations at init. */
static void display_ops_providers_test(struct kunit *test)
{
	const struct apple_pmgr_fabric_ops *fabric = apple_pmgr_fabric_get_ops();
	const struct apple_t6050_dp_ops *t6050 = apple_t6050_dp_get_ops();
	const struct apple_dpxbar_ops *xbar = apple_dpxbar_get_ops();
	const struct apple_atc_dp_ops *atc = apple_atc_dp_get_ops();

	if (IS_BUILTIN(CONFIG_MUX_APPLE_DPXBAR))
		KUNIT_EXPECT_NOT_NULL(test, xbar);
	if (xbar) {
		KUNIT_EXPECT_NOT_NULL(test, xbar->link_configure);
		KUNIT_EXPECT_NOT_NULL(test, xbar->link_up);
		KUNIT_EXPECT_NOT_NULL(test, xbar->link_down);
		KUNIT_EXPECT_NOT_NULL(test, xbar->clocks_on_link);
		KUNIT_EXPECT_NOT_NULL(test, xbar->idle_unselected);
		KUNIT_EXPECT_NOT_NULL(test, xbar->tunnel_select_source);
		KUNIT_EXPECT_NOT_NULL(test, xbar->preselect);
		apple_dpxbar_put_ops();
	}

	if (IS_BUILTIN(CONFIG_PHY_APPLE_ATC))
		KUNIT_EXPECT_NOT_NULL(test, atc);
	if (atc) {
		KUNIT_EXPECT_NOT_NULL(test, atc->tunnel_open);
		KUNIT_EXPECT_NOT_NULL(test, atc->tunnel_rate);
		KUNIT_EXPECT_NOT_NULL(test, atc->tunnel_rate_source);
		apple_atc_dp_put_ops();
	}

	if (IS_BUILTIN(CONFIG_PHY_APPLE_T6050_DP))
		KUNIT_EXPECT_NOT_NULL(test, t6050);
	if (t6050) {
		KUNIT_EXPECT_NOT_NULL(test, t6050->link_config);
		KUNIT_EXPECT_NOT_NULL(test, t6050->tunnel_clock);
		apple_t6050_dp_put_ops();
	}

	if (IS_BUILTIN(CONFIG_APPLE_PMGR_MISC))
		KUNIT_EXPECT_NOT_NULL(test, fabric);
	if (fabric) {
		KUNIT_EXPECT_NOT_NULL(test, fabric->hold);
		KUNIT_EXPECT_NOT_NULL(test, fabric->release);
		apple_pmgr_fabric_put_ops();
	}
}

static struct kunit_case display_ops_test_cases[] = {
	KUNIT_CASE(display_ops_lookup_test),
	KUNIT_CASE(display_ops_unload_test),
	KUNIT_CASE(display_ops_providers_test),
	{}
};

static struct kunit_suite display_ops_test_suite = {
	.name = "apple-display-ops",
	.test_cases = display_ops_test_cases,
};
kunit_test_suite(display_ops_test_suite);
