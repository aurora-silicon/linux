// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for Bluetooth HCI sync lifecycle state. Built as part of
 * net/bluetooth/hci_sync.c.
 */
#include <kunit/test.h>

struct hci_sync_kunit_priv {
	int open_ret;
	unsigned int open_calls;
	unsigned int close_calls;
};

static int hci_sync_kunit_open(struct hci_dev *hdev)
{
	struct hci_sync_kunit_priv *priv = hci_get_drvdata(hdev);

	priv->open_calls++;
	return priv->open_ret;
}

static int hci_sync_kunit_close(struct hci_dev *hdev)
{
	struct hci_sync_kunit_priv *priv = hci_get_drvdata(hdev);

	priv->close_calls++;
	return 0;
}

static int hci_sync_kunit_send(struct hci_dev *hdev, struct sk_buff *skb)
{
	kfree_skb(skb);
	return 0;
}

static void hci_sync_kunit_cleanup_dev(void *data)
{
	struct hci_dev *hdev = data;

	if (hdev->workqueue) {
		destroy_workqueue(hdev->workqueue);
		hdev->workqueue = NULL;
	}
	if (hdev->req_workqueue) {
		destroy_workqueue(hdev->req_workqueue);
		hdev->req_workqueue = NULL;
	}
	hci_free_dev(hdev);
}

static struct hci_dev *hci_sync_kunit_alloc_dev(struct kunit *test,
						struct hci_sync_kunit_priv **priv_out)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev;

	priv = kunit_kzalloc(test, sizeof(*priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, priv);

	hdev = hci_alloc_dev();
	KUNIT_ASSERT_NOT_NULL(test, hdev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, hci_sync_kunit_cleanup_dev, hdev),
			0);

	hdev->workqueue = alloc_ordered_workqueue("bt-kunit-wq", 0);
	KUNIT_ASSERT_NOT_NULL(test, hdev->workqueue);
	hdev->req_workqueue = alloc_ordered_workqueue("bt-kunit-req", 0);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_workqueue);

	hdev->bus = HCI_VIRTUAL;
	hdev->open = hci_sync_kunit_open;
	hdev->close = hci_sync_kunit_close;
	hdev->send = hci_sync_kunit_send;
	hci_set_drvdata(hdev, priv);

	*priv_out = priv;
	return hdev;
}

static void hci_sync_kunit_mark_up(struct hci_dev *hdev)
{
	hci_dev_hold(hdev);
	set_bit(HCI_RUNNING, &hdev->flags);
	set_bit(HCI_UP, &hdev->flags);
}

/*
 * Closing a suspended controller (e.g. power-off or rfkill during a deferred
 * post-sleep resume window) must clear all suspend and pause flags so a
 * skipped hci_resume_dev() cannot wedge future power-on cycles.
 */
static void hci_dev_close_sync_clears_suspend_state_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_alloc_dev(test, &priv);
	int ret;

	hci_sync_kunit_mark_up(hdev);
	hdev->suspended = true;
	hdev->scanning_paused = true;
	hdev->discovery_paused = true;
	hdev->advertising_paused = true;
	hdev->suspend_state = BT_SUSPEND_CONFIGURE_WAKE;

	hci_req_sync_lock(hdev);
	ret = hci_dev_close_sync(hdev);
	hci_req_sync_unlock(hdev);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, priv->close_calls, 1U);
	KUNIT_EXPECT_FALSE(test, test_bit(HCI_UP, &hdev->flags));
	KUNIT_EXPECT_FALSE(test, hdev->suspended);
	KUNIT_EXPECT_FALSE(test, hdev->scanning_paused);
	KUNIT_EXPECT_FALSE(test, hdev->discovery_paused);
	KUNIT_EXPECT_FALSE(test, hdev->advertising_paused);
	KUNIT_EXPECT_EQ(test, hdev->suspend_state, BT_RUNNING);

	/* A subsequent deferred hci_resume_dev() sees !HCI_UP and stays clean. */
	KUNIT_EXPECT_EQ(test, hci_resume_dev(hdev), 0);
	KUNIT_EXPECT_FALSE(test, hdev->suspended);
	KUNIT_EXPECT_FALSE(test, hdev->scanning_paused);
	KUNIT_EXPECT_FALSE(test, hdev->discovery_paused);
	KUNIT_EXPECT_FALSE(test, hdev->advertising_paused);
	KUNIT_EXPECT_EQ(test, hdev->suspend_state, BT_RUNNING);
}

/*
 * If hci_reset_dev_sync() closes a suspended controller and reopen fails,
 * the controller must not stay stuck in suspended/paused state for the next
 * user power-on attempt.
 */
static void hci_reset_dev_sync_open_failure_clears_suspend_state_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_alloc_dev(test, &priv);
	int ret;

	hci_sync_kunit_mark_up(hdev);
	priv->open_ret = -EIO;
	baswap(&hdev->bdaddr, &(bdaddr_t){ { 1, 2, 3, 4, 5, 6 } });
	hdev->suspended = true;
	hdev->scanning_paused = true;
	hdev->discovery_paused = true;
	hdev->advertising_paused = true;
	hdev->suspend_state = BT_SUSPEND_DISCONNECT;

	hci_req_sync_lock(hdev);
	ret = hci_reset_dev_sync(hdev);
	hci_req_sync_unlock(hdev);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, priv->close_calls, 1U);
	KUNIT_EXPECT_EQ(test, priv->open_calls, 1U);
	KUNIT_EXPECT_FALSE(test, test_bit(HCI_UP, &hdev->flags));
	KUNIT_EXPECT_FALSE(test, hdev->suspended);
	KUNIT_EXPECT_FALSE(test, hdev->scanning_paused);
	KUNIT_EXPECT_FALSE(test, hdev->discovery_paused);
	KUNIT_EXPECT_FALSE(test, hdev->advertising_paused);
	KUNIT_EXPECT_EQ(test, hdev->suspend_state, BT_RUNNING);
}

/*
 * Real hci_suspend_sync() followed by hci_dev_close_sync() must reset all
 * suspend state set by the suspend sequence.
 */
static void hci_suspend_then_close_sync_clears_state_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_alloc_dev(test, &priv);
	int ret;

	hci_sync_kunit_mark_up(hdev);

	hci_req_sync_lock(hdev);
	ret = hci_suspend_sync(hdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, hdev->suspended);
	KUNIT_EXPECT_TRUE(test, hdev->scanning_paused);
	KUNIT_EXPECT_EQ(test, hdev->suspend_state, BT_SUSPEND_DISCONNECT);

	ret = hci_dev_close_sync(hdev);
	hci_req_sync_unlock(hdev);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, hdev->suspended);
	KUNIT_EXPECT_FALSE(test, hdev->scanning_paused);
	KUNIT_EXPECT_FALSE(test, hdev->discovery_paused);
	KUNIT_EXPECT_FALSE(test, hdev->advertising_paused);
	KUNIT_EXPECT_EQ(test, hdev->suspend_state, BT_RUNNING);
}

static struct kunit_case hci_sync_test_cases[] = {
	KUNIT_CASE(hci_dev_close_sync_clears_suspend_state_test),
	KUNIT_CASE(hci_reset_dev_sync_open_failure_clears_suspend_state_test),
	KUNIT_CASE(hci_suspend_then_close_sync_clears_state_test),
	{}
};

static struct kunit_suite hci_sync_test_suite = {
	.name = "bt_hci_sync",
	.test_cases = hci_sync_test_cases,
};

kunit_test_suite(hci_sync_test_suite);
