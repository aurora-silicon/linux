// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for Bluetooth HCI sync lifecycle state. Built as part of
 * net/bluetooth/hci_sync.c.
 */
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>

struct hci_sync_kunit_priv {
	int open_ret;
	int send_ret;
	unsigned int open_calls;
	unsigned int close_calls;
	unsigned int send_calls;
	u16 last_sent_opcode;
	struct sk_buff *send_rsp;
	struct completion *send_entered;
	struct completion sent;
	bool complete_on_send;
	unsigned int create_conn_calls;
	int connect_status;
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
	struct hci_sync_kunit_priv *priv = hci_get_drvdata(hdev);
	u16 opcode = hci_skb_opcode(skb);

	priv->send_calls++;
	priv->last_sent_opcode = opcode;
	if (opcode == HCI_OP_CREATE_CONN)
		priv->create_conn_calls++;
	if (priv->send_entered)
		complete(priv->send_entered);
	if (priv->send_ret < 0)
		return priv->send_ret;
	if (priv->complete_on_send)
		hci_cmd_sync_complete(hdev, 0, opcode, hci_skb_req_seq(skb),
				      priv->send_rsp);
	kfree_skb(skb);
	return 0;
}

static void hci_sync_kunit_cleanup_dev(void *data)
{
	struct hci_dev *hdev = data;

	hci_dev_set_flag(hdev, HCI_CMD_DRAIN_WORKQUEUE);
	cancel_work_sync(&hdev->cmd_work);
	cancel_delayed_work_sync(&hdev->cmd_timer);
	cancel_delayed_work_sync(&hdev->ncmd_timer);
	cancel_work_sync(&hdev->cmd_work);
	cancel_work_sync(&hdev->cmd_sync_cancel_work);
	hci_cmd_q_purge(&hdev->cmd_q);
	if (hdev->workqueue) {
		destroy_workqueue(hdev->workqueue);
		hdev->workqueue = NULL;
	}
	if (hdev->req_workqueue) {
		destroy_workqueue(hdev->req_workqueue);
		hdev->req_workqueue = NULL;
	}
	kfree_skb(hdev->sent_cmd);
	hdev->sent_cmd = NULL;
	if (hdev->req_skb) {
		struct sock *sk = hci_skb_sk(hdev->req_skb);

		hci_skb_sk(hdev->req_skb) = NULL;
		if (sk)
			sock_put(sk);
		kfree_skb(hdev->req_skb);
		hdev->req_skb = NULL;
	}
	kfree_skb(hdev->req_rsp);
	hdev->req_rsp = NULL;
	if (test_and_clear_bit(HCI_UP, &hdev->flags))
		hci_dev_put(hdev);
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

struct hci_sync_kunit_complete_work {
	struct work_struct work;
	struct hci_dev *hdev;
	struct sk_buff *rsp;
	u32 req_seq;
	struct completion started;
	struct completion done;
};

static void hci_sync_kunit_complete_fn(struct work_struct *work)
{
	struct hci_sync_kunit_complete_work *w =
		container_of(work, struct hci_sync_kunit_complete_work, work);

	complete(&w->started);
	hci_cmd_sync_complete(w->hdev, 0, HCI_OP_NOP, w->req_seq, w->rsp);
	complete(&w->done);
}

/*
 * hci_cmd_sync_complete() must publish req_result, req_rsp, and HCI_REQ_DONE
 * together under req_wait_q.lock before blocking on hdev->lock, so waiters
 * never observe HCI_REQ_DONE with a NULL req_rsp and __hci_cmd_sync_status_sk()
 * returns the response payload's non-zero status instead of converting
 * -ENODATA into false success.
 */
static void hci_cmd_sync_rsp_visible_before_done_test(struct kunit *test)
{
	struct hci_sync_kunit_complete_work *cw;
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev;
	struct sk_buff *cmd_skb, *rsp_skb, *rsp_while_locked = NULL;
	struct sk_buff *req_skb_while_locked = NULL;
	unsigned long started_rem, done_rem, flags;
	u32 status_while_locked = 0;
	int status, tries;

	/* Allocate cw before hdev so LIFO teardown destroys req_workqueue first. */
	cw = kunit_kzalloc(test, sizeof(*cw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cw);
	hdev = hci_sync_kunit_alloc_dev(test, &priv);

	cmd_skb = bt_skb_alloc(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cmd_skb);
	rsp_skb = bt_skb_alloc(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rsp_skb);
	*(u8 *)skb_put(rsp_skb, 1) = 0x12;

	hci_skb_req_seq(cmd_skb) = 1;
	hdev->req_skb = cmd_skb;
	hdev->req_seq = 1;
	WRITE_ONCE(hdev->req_status, HCI_REQ_PEND);

	cw->hdev = hdev;
	cw->rsp = rsp_skb;
	cw->req_seq = 1;
	init_completion(&cw->started);
	init_completion(&cw->done);
	INIT_WORK(&cw->work, hci_sync_kunit_complete_fn);

	/*
	 * Hold hdev->lock so hci_cmd_sync_complete() blocks after publishing
	 * HCI_REQ_DONE + req_rsp and before freeing hdev->req_skb.
	 */
	hci_dev_lock(hdev);
	queue_work(hdev->req_workqueue, &cw->work);
	started_rem = wait_for_completion_timeout(&cw->started, 2 * HZ);
	if (started_rem) {
		for (tries = 0; tries < 200; tries++) {
			spin_lock_irqsave(&hdev->req_wait_q.lock, flags);
			status_while_locked = hdev->req_status;
			rsp_while_locked = hdev->req_rsp;
			spin_unlock_irqrestore(&hdev->req_wait_q.lock, flags);
			if (status_while_locked == HCI_REQ_DONE)
				break;
			usleep_range(1000, 2000);
		}
		req_skb_while_locked = hdev->req_skb;
	}
	hci_dev_unlock(hdev);

	done_rem = wait_for_completion_timeout(&cw->done, 2 * HZ);
	flush_work(&cw->work);

	KUNIT_ASSERT_NE(test, started_rem, 0UL);
	KUNIT_ASSERT_NE(test, done_rem, 0UL);
	KUNIT_EXPECT_EQ(test, status_while_locked, (u32)HCI_REQ_DONE);
	KUNIT_EXPECT_PTR_EQ(test, rsp_while_locked, rsp_skb);
	KUNIT_EXPECT_PTR_EQ(test, req_skb_while_locked, cmd_skb);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_DONE);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, 0U);
	KUNIT_EXPECT_PTR_EQ(test, hdev->req_rsp, rsp_skb);
	KUNIT_EXPECT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, refcount_read(&rsp_skb->users), 2U);

	/* Stale req_rsp left on hdev is drained cleanly on next __hci_cmd_sync_sk(). */
	WRITE_ONCE(hdev->req_status, 0);

	/* End-to-end __hci_cmd_sync_status_sk() must return rsp status 0x12. */
	hci_sync_kunit_mark_up(hdev);
	atomic_set(&hdev->cmd_cnt, 1);
	priv->send_rsp = rsp_skb;
	priv->complete_on_send = true;
	hci_req_sync_lock(hdev);
	status = __hci_cmd_sync_status_sk(hdev, 0x0c03, 0, NULL, 0, HZ, NULL);
	hci_req_sync_unlock(hdev);
	flush_workqueue(hdev->workqueue);

	KUNIT_EXPECT_EQ(test, status, 0x12);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), 0U);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, 0U);
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);
	KUNIT_EXPECT_EQ(test, refcount_read(&rsp_skb->users), 1U);
	kfree_skb(rsp_skb);
}

/*
 * If command A's hci_cmd_sync_complete() blocks waiting for hdev->lock while
 * command A finishes early and command B starts (and even replaces req_skb),
 * command A's completion must neither deliver A's response to B nor free B's
 * req_skb once hdev->lock is released.
 */
static void hci_cmd_sync_no_cross_delivery_on_lock_contention_test(struct kunit *test)
{
	struct hci_sync_kunit_complete_work *cw;
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev;
	struct sk_buff *cmd_a_skb, *cmd_b_skb, *rsp_a, *rsp_b;
	struct sk_buff *a_rsp = NULL, *b_rsp_after_a = NULL;
	unsigned long started_rem, done_rem, flags;
	u32 b_status_after_a = 0;
	int tries;

	cw = kunit_kzalloc(test, sizeof(*cw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cw);
	hdev = hci_sync_kunit_alloc_dev(test, &priv);

	cmd_a_skb = bt_skb_alloc(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cmd_a_skb);
	cmd_b_skb = bt_skb_alloc(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cmd_b_skb);
	rsp_a = bt_skb_alloc(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rsp_a);
	*(u8 *)skb_put(rsp_a, 1) = 0xaa;
	rsp_b = bt_skb_alloc(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rsp_b);
	*(u8 *)skb_put(rsp_b, 1) = 0xbb;

	hci_skb_req_seq(cmd_a_skb) = 1;
	hci_skb_req_seq(cmd_b_skb) = 2;
	hdev->req_skb = cmd_a_skb;
	hdev->req_seq = 1;
	WRITE_ONCE(hdev->req_status, HCI_REQ_PEND);

	cw->hdev = hdev;
	cw->rsp = rsp_a;
	cw->req_seq = 1;
	init_completion(&cw->started);
	init_completion(&cw->done);
	INIT_WORK(&cw->work, hci_sync_kunit_complete_fn);

	hci_dev_lock(hdev);
	queue_work(hdev->req_workqueue, &cw->work);
	started_rem = wait_for_completion_timeout(&cw->started, 2 * HZ);
	if (started_rem) {
		for (tries = 0; tries < 200; tries++) {
			if (READ_ONCE(hdev->req_status) != HCI_REQ_PEND)
				break;
			usleep_range(1000, 2000);
		}
		/*
		 * Simulate command A ending early and command B arming
		 * HCI_REQ_PEND + superseding req_skb while A's completion is
		 * still waiting for hdev->lock.
		 */
		spin_lock_irqsave(&hdev->req_wait_q.lock, flags);
		a_rsp = hdev->req_rsp;
		hdev->req_rsp = NULL;
		hdev->req_result = 0;
		hdev->req_seq = 2;
		WRITE_ONCE(hdev->req_status, HCI_REQ_PEND);
		spin_unlock_irqrestore(&hdev->req_wait_q.lock, flags);
		kfree_skb(a_rsp);
		kfree_skb(hdev->req_skb);
		hdev->req_skb = cmd_b_skb;
	}
	hci_dev_unlock(hdev);

	done_rem = wait_for_completion_timeout(&cw->done, 2 * HZ);
	flush_work(&cw->work);

	spin_lock_irqsave(&hdev->req_wait_q.lock, flags);
	b_status_after_a = hdev->req_status;
	b_rsp_after_a = hdev->req_rsp;
	spin_unlock_irqrestore(&hdev->req_wait_q.lock, flags);

	KUNIT_ASSERT_NE(test, started_rem, 0UL);
	KUNIT_ASSERT_NE(test, done_rem, 0UL);
	KUNIT_EXPECT_PTR_EQ(test, a_rsp, rsp_a);
	KUNIT_EXPECT_EQ(test, b_status_after_a, (u32)HCI_REQ_PEND);
	KUNIT_EXPECT_NULL(test, b_rsp_after_a);
	KUNIT_EXPECT_PTR_EQ(test, hdev->req_skb, cmd_b_skb);
	KUNIT_EXPECT_EQ(test, refcount_read(&rsp_a->users), 1U);

	/* Command B must still receive its own response cleanly. */
	hci_cmd_sync_complete(hdev, 0, HCI_OP_NOP, 2, rsp_b);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_DONE);
	KUNIT_EXPECT_PTR_EQ(test, hdev->req_rsp, rsp_b);
	KUNIT_EXPECT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, refcount_read(&rsp_a->users), 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&rsp_b->users), 2U);

	kfree_skb(hdev->req_rsp);
	hdev->req_rsp = NULL;
	kfree_skb(rsp_a);
	kfree_skb(rsp_b);
}

struct hci_sync_kunit_eintr_ctx {
	struct hci_dev *hdev;
	struct sk_buff *res;
	struct completion entered_wait;
	struct completion done;
};

static int hci_sync_kunit_eintr_thread(void *data)
{
	struct hci_sync_kunit_eintr_ctx *ctx = data;

	allow_signal(SIGKILL);
	hci_req_sync_lock(ctx->hdev);
	ctx->res = __hci_cmd_sync_sk(ctx->hdev, 0x0c03, 0, NULL, 0, 5 * HZ, NULL);
	hci_req_sync_unlock(ctx->hdev);
	complete(&ctx->done);
	return 0;
}

/*
 * Signal interruption (-ERESTARTSYS) in __hci_cmd_sync_sk() must clear
 * req_status and req_rsp so a late completion is ignored without leaking
 * req_rsp, and any raced req_rsp is freed before returning -EINTR.
 */
static void hci_cmd_sync_eintr_cleanup_test(struct kunit *test)
{
	struct hci_sync_kunit_eintr_ctx *ctx;
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev;
	struct task_struct *task;
	struct sk_buff *late_rsp;
	unsigned long entered_rem, done_rem = 0;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	hdev = hci_sync_kunit_alloc_dev(test, &priv);
	ctx->hdev = hdev;

	hci_sync_kunit_mark_up(hdev);
	atomic_set(&hdev->cmd_cnt, 1);
	init_completion(&ctx->entered_wait);
	init_completion(&ctx->done);
	priv->send_entered = &ctx->entered_wait;
	priv->complete_on_send = false;

	task = kthread_create(hci_sync_kunit_eintr_thread, ctx,
			      "bt-eintr-kunit");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	get_task_struct(task);
	wake_up_process(task);

	entered_rem = wait_for_completion_timeout(&ctx->entered_wait, 2 * HZ);
	if (entered_rem) {
		msleep(20);
		send_sig(SIGKILL, task, 1);
		done_rem = wait_for_completion_timeout(&ctx->done, 2 * HZ);
	}
	if (!done_rem) {
		send_sig(SIGKILL, task, 1);
		hci_cmd_sync_cancel_sync(hdev, -ECANCELED);
		wait_for_completion_timeout(&ctx->done, 5 * HZ);
	}

	put_task_struct(task);
	flush_workqueue(hdev->workqueue);

	KUNIT_ASSERT_NE(test, entered_rem, 0UL);
	KUNIT_ASSERT_NE(test, done_rem, 0UL);
	KUNIT_EXPECT_EQ(test, PTR_ERR(ctx->res), -EINTR);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), 0U);
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);

	/* Late completion after -EINTR must not populate req_rsp or leak skb. */
	late_rsp = bt_skb_alloc(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, late_rsp);
	hci_cmd_sync_complete(hdev, 0, 0x0c03, 1, late_rsp);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), 0U);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, 0U);
	KUNIT_EXPECT_FALSE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);
	KUNIT_EXPECT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, refcount_read(&late_rsp->users), 1U);
	kfree_skb(late_rsp);
}

/*
 * hci_cmd_sync_cancel() and hci_cmd_sync_cancel_sync() must normalize negative
 * errors under req_wait_q.lock and block a subsequent hci_cmd_sync_complete()
 * from overwriting req_result or leaking req_rsp.
 */
static void hci_cmd_sync_cancel_serialization_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_alloc_dev(test, &priv);
	struct sk_buff *rsp_skb;

	rsp_skb = bt_skb_alloc(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rsp_skb);

	hdev->req_seq = 1;
	hci_dev_set_flag(hdev, HCI_CMD_PENDING);
	WRITE_ONCE(hdev->req_status, HCI_REQ_PEND);
	hci_cmd_sync_cancel_sync(hdev, -ENODEV);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_CANCELED);
	KUNIT_EXPECT_EQ(test, hdev->req_result, (u32)ENODEV);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, 0U);
	KUNIT_EXPECT_FALSE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));

	hci_cmd_sync_complete(hdev, 0, HCI_OP_NOP, 1, rsp_skb);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_CANCELED);
	KUNIT_EXPECT_EQ(test, hdev->req_result, (u32)ENODEV);
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);
	KUNIT_EXPECT_EQ(test, refcount_read(&rsp_skb->users), 1U);

	hdev->req_seq = 2;
	hci_dev_set_flag(hdev, HCI_CMD_PENDING);
	WRITE_ONCE(hdev->req_status, HCI_REQ_PEND);
	hci_cmd_sync_cancel(hdev, -ECANCELED);
	flush_work(&hdev->cmd_sync_cancel_work);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_CANCELED);
	KUNIT_EXPECT_EQ(test, hdev->req_result, (u32)ECANCELED);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, 0U);
	KUNIT_EXPECT_FALSE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));

	hci_cmd_sync_complete(hdev, 0, HCI_OP_NOP, 2, rsp_skb);
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);
	KUNIT_EXPECT_EQ(test, refcount_read(&rsp_skb->users), 1U);
	kfree_skb(rsp_skb);
}

static struct sk_buff *hci_sync_kunit_alloc_cc_evt(struct kunit *test,
						   u16 opcode, u8 status)
{
	struct hci_ev_cmd_complete *cc;
	struct hci_event_hdr *hdr;
	struct sk_buff *skb;

	skb = bt_skb_alloc(sizeof(*hdr) + sizeof(*cc) + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hci_skb_pkt_type(skb) = HCI_EVENT_PKT;

	hdr = skb_put(skb, sizeof(*hdr));
	hdr->evt = HCI_EV_CMD_COMPLETE;
	hdr->plen = sizeof(*cc) + 1;

	cc = skb_put(skb, sizeof(*cc));
	cc->ncmd = 1;
	cc->opcode = cpu_to_le16(opcode);
	*(u8 *)skb_put(skb, 1) = status;

	return skb;
}

static struct sk_buff *hci_sync_kunit_alloc_le_ext_adv_evt(struct kunit *test)
{
	struct hci_ev_le_ext_adv_report *rep;
	struct hci_ev_le_meta *meta;
	struct hci_event_hdr *hdr;
	struct sk_buff *skb;

	skb = bt_skb_alloc(sizeof(*hdr) + sizeof(*meta) + sizeof(*rep),
			   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hci_skb_pkt_type(skb) = HCI_EVENT_PKT;

	hdr = skb_put(skb, sizeof(*hdr));
	hdr->evt = HCI_EV_LE_META;
	hdr->plen = sizeof(*meta) + sizeof(*rep);

	meta = skb_put(skb, sizeof(*meta));
	meta->subevent = HCI_EV_LE_EXT_ADV_REPORT;

	rep = skb_put(skb, sizeof(*rep));
	rep->num = 0;

	return skb;
}

static struct sk_buff *hci_sync_kunit_alloc_inq_complete_evt(struct kunit *test)
{
	struct hci_ev_status *ev;
	struct hci_event_hdr *hdr;
	struct sk_buff *skb;

	skb = bt_skb_alloc(sizeof(*hdr) + sizeof(*ev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hci_skb_pkt_type(skb) = HCI_EVENT_PKT;

	hdr = skb_put(skb, sizeof(*hdr));
	hdr->evt = HCI_EV_INQUIRY_COMPLETE;
	hdr->plen = sizeof(*ev);

	ev = skb_put(skb, sizeof(*ev));
	ev->status = 0;

	return skb;
}

static int hci_sync_kunit_try_arm_req(struct hci_dev *hdev, u16 opcode,
				      u8 event, struct sock *sk, u32 *seq_out)
{
	struct hci_request req;
	struct sk_buff *old_rsp;
	unsigned long flags;
	u32 seq;

	hci_request_init(&req, hdev);
	hci_cmd_sync_add(&req, opcode, 0, NULL, event, sk);
	if (req.err)
		return req.err;

	spin_lock_irqsave(&hdev->req_wait_q.lock, flags);
	seq = ++hdev->req_seq_next;
	if (!seq)
		seq = ++hdev->req_seq_next;
	old_rsp = hdev->req_rsp;
	hdev->req_rsp = NULL;
	hdev->req_result = 0;
	hdev->req_seq = seq;
	WRITE_ONCE(hdev->req_status, HCI_REQ_PEND);
	spin_unlock_irqrestore(&hdev->req_wait_q.lock, flags);
	kfree_skb(old_rsp);

	if (seq_out)
		*seq_out = seq;
	return hci_req_sync_run(&req, seq);
}

static u32 hci_sync_kunit_arm_req(struct kunit *test, struct hci_dev *hdev,
				  u16 opcode, u8 event, struct sock *sk)
{
	u32 seq = 0;

	KUNIT_ASSERT_EQ(test,
			hci_sync_kunit_try_arm_req(hdev, opcode, event, sk,
						   &seq),
			0);
	return seq;
}

/*
 * When in-flight sync command A is cancelled (e.g. hci_suspend_dev() before
 * hci_suspend_sync()) and command B starts, A's late CMD_COMPLETE must never
 * complete B — whether it arrives before B is dequeued (rejected by req_seq)
 * or after B is sent (req_skb already superseded with B, dropping A's sk ref).
 */
static void hci_cmd_sync_suspend_cancel_then_send_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev;
	struct sock *dummy_sk;
	u32 seq_a, seq_b, seq_c, seq_d;

	/* Allocate dummy_sk before hdev so LIFO cleanup releases sk refs first. */
	dummy_sk = kunit_kzalloc(test, sizeof(*dummy_sk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy_sk);
	refcount_set(&dummy_sk->sk_refcnt, 1);

	hdev = hci_sync_kunit_alloc_dev(test, &priv);

	hci_sync_kunit_mark_up(hdev);
	atomic_set(&hdev->cmd_cnt, 1);

	/* Part 1: A's late CMD_COMPLETE arrives while B is queued, before B sends. */
	seq_a = hci_sync_kunit_arm_req(test, hdev, 0xfc01, 0, dummy_sk);
	flush_work(&hdev->cmd_work);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hci_skb_req_seq(hdev->req_skb), seq_a);
	KUNIT_EXPECT_EQ(test, refcount_read(&dummy_sk->sk_refcnt), 2U);

	hci_cmd_sync_cancel_sync(hdev, EHOSTDOWN);
	KUNIT_EXPECT_FALSE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));

	/* Hold cmd_cnt at 0 so B sits in cmd_q while A's late completion arrives. */
	atomic_set(&hdev->cmd_cnt, 0);
	seq_b = hci_sync_kunit_arm_req(test, hdev, 0xfc02, 0, NULL);
	KUNIT_EXPECT_NE(test, seq_b, seq_a);

	hci_event_packet(hdev, hci_sync_kunit_alloc_cc_evt(test, 0xfc01, 0x11));
	/* A's CMD_COMPLETE restores cmd_cnt=1 and kicks cmd_work to send B. */
	flush_work(&hdev->cmd_work);
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_PEND);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, seq_b);
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);
	KUNIT_EXPECT_EQ(test, refcount_read(&dummy_sk->sk_refcnt), 1U);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hci_skb_opcode(hdev->req_skb), (u16)0xfc02);
	KUNIT_EXPECT_EQ(test, hci_skb_req_seq(hdev->req_skb), seq_b);
	KUNIT_EXPECT_TRUE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));

	/* Complete B with its own response. */
	hci_event_packet(hdev, hci_sync_kunit_alloc_cc_evt(test, 0xfc02, 0x22));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_DONE);
	KUNIT_EXPECT_EQ(test, hdev->req_result, 0x22U);
	KUNIT_EXPECT_NOT_NULL(test, hdev->req_rsp);
	kfree_skb(hdev->req_rsp);
	hdev->req_rsp = NULL;

	/* Part 2: D sends and supersedes C's stale req_skb before C's late CC arrives. */
	atomic_set(&hdev->cmd_cnt, 1);
	seq_c = hci_sync_kunit_arm_req(test, hdev, 0xfc03, 0, dummy_sk);
	flush_work(&hdev->cmd_work);
	KUNIT_EXPECT_EQ(test, refcount_read(&dummy_sk->sk_refcnt), 2U);

	hci_cmd_sync_cancel_sync(hdev, EHOSTDOWN);
	atomic_set(&hdev->cmd_cnt, 1);
	seq_d = hci_sync_kunit_arm_req(test, hdev, 0xfc04, 0, NULL);
	flush_work(&hdev->cmd_work);

	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hci_skb_opcode(hdev->req_skb), (u16)0xfc04);
	KUNIT_EXPECT_EQ(test, hci_skb_req_seq(hdev->req_skb), seq_d);
	KUNIT_EXPECT_NE(test, seq_d, seq_c);
	KUNIT_EXPECT_TRUE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));
	KUNIT_EXPECT_EQ(test, refcount_read(&dummy_sk->sk_refcnt), 1U);

	/* C's late CMD_COMPLETE must not clear HCI_CMD_PENDING or complete D. */
	hci_event_packet(hdev, hci_sync_kunit_alloc_cc_evt(test, 0xfc03, 0x33));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_PEND);
	KUNIT_EXPECT_TRUE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);

	/* D's valid CMD_COMPLETE completes D cleanly. */
	hci_event_packet(hdev, hci_sync_kunit_alloc_cc_evt(test, 0xfc04, 0x44));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_DONE);
	KUNIT_EXPECT_EQ(test, hdev->req_result, 0x44U);
	KUNIT_EXPECT_NOT_NULL(test, hdev->req_rsp);
	kfree_skb(hdev->req_rsp);
	hdev->req_rsp = NULL;
	flush_workqueue(hdev->workqueue);
}

/*
 * A cancelled unsent sync command A waiting for an event (hci_skb_event != 0)
 * queued ahead of B must be dropped before hci_send_frame() (with its sk ref
 * released) instead of claiming HCI_CMD_PENDING/req_skb and breaking B.
 */
static void hci_cmd_sync_cancelled_unsent_event_cmd_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev;
	struct sock *dummy_sk;
	u32 seq_b;

	/* Allocate dummy_sk before hdev so LIFO cleanup releases sk refs first. */
	dummy_sk = kunit_kzalloc(test, sizeof(*dummy_sk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy_sk);
	refcount_set(&dummy_sk->sk_refcnt, 1);

	hdev = hci_sync_kunit_alloc_dev(test, &priv);

	hci_sync_kunit_mark_up(hdev);
	atomic_set(&hdev->cmd_cnt, 0);

	/* Queue A (with event != 0 and sk ref) while cmd_cnt == 0, then cancel A. */
	hci_sync_kunit_arm_req(test, hdev, HCI_OP_INQUIRY,
			       HCI_EV_INQUIRY_COMPLETE, dummy_sk);
	KUNIT_EXPECT_EQ(test, refcount_read(&dummy_sk->sk_refcnt), 2U);
	hci_cmd_sync_cancel_sync(hdev, ECANCELED);

	/* Queue active command B behind stale unsent A, then release cmd_cnt. */
	seq_b = hci_sync_kunit_arm_req(test, hdev, 0xfc05, 0, NULL);
	atomic_set(&hdev->cmd_cnt, 1);
	queue_work(hdev->workqueue, &hdev->cmd_work);
	flush_workqueue(hdev->workqueue);

	/* A must never hit hdev->send(); its sk ref must be dropped; B must be sent. */
	KUNIT_EXPECT_EQ(test, priv->send_calls, 1U);
	KUNIT_EXPECT_EQ(test, priv->last_sent_opcode, (u16)0xfc05);
	KUNIT_EXPECT_EQ(test, refcount_read(&dummy_sk->sk_refcnt), 1U);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hci_skb_opcode(hdev->req_skb), (u16)0xfc05);
	KUNIT_EXPECT_EQ(test, hci_skb_req_seq(hdev->req_skb), seq_b);
	KUNIT_EXPECT_TRUE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));

	/* B's CMD_COMPLETE must succeed cleanly. */
	hci_event_packet(hdev, hci_sync_kunit_alloc_cc_evt(test, 0xfc05, 0x55));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_DONE);
	KUNIT_EXPECT_EQ(test, hdev->req_result, 0x55U);
	KUNIT_EXPECT_NOT_NULL(test, hdev->req_rsp);
	kfree_skb(hdev->req_rsp);
	hdev->req_rsp = NULL;
	flush_workqueue(hdev->workqueue);
}

/*
 * Back-to-back HCI_OP_NOP event waits (e.g. hci_le_pa_create_sync()) have no
 * wire opcode; req_seq (including U32_MAX -> 1 wraparound skipping 0) must
 * distinguish them cleanly.
 */
static void hci_cmd_sync_nop_event_wait_seq_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_alloc_dev(test, &priv);
	u32 seq_a, seq_b;

	KUNIT_EXPECT_LE(test, sizeof(struct bt_skb_cb),
			sizeof_field(struct sk_buff, cb));

	hci_sync_kunit_mark_up(hdev);
	hdev->req_seq_next = U32_MAX;
	atomic_set(&hdev->cmd_cnt, 1);

	/* Wraparound must produce seq_a == 1 (never 0). */
	seq_a = hci_sync_kunit_arm_req(test, hdev, HCI_OP_NOP,
				       HCI_EV_LE_EXT_ADV_REPORT, NULL);
	KUNIT_EXPECT_EQ(test, seq_a, 1U);
	flush_work(&hdev->cmd_work);
	KUNIT_EXPECT_EQ(test, priv->send_calls, 0U);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hci_skb_req_seq(hdev->req_skb), seq_a);

	/* Cancel wait A and start wait B on the same subevent before B dequeues. */
	hci_cmd_sync_cancel_sync(hdev, ETIMEDOUT);
	atomic_set(&hdev->cmd_cnt, 0);
	seq_b = hci_sync_kunit_arm_req(test, hdev, HCI_OP_NOP,
				       HCI_EV_LE_EXT_ADV_REPORT, NULL);
	KUNIT_EXPECT_EQ(test, seq_b, 2U);

	/* Event matching A's stale req_skb must be rejected for B and drop A's req_skb. */
	hci_event_packet(hdev, hci_sync_kunit_alloc_le_ext_adv_evt(test));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_PEND);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, seq_b);
	KUNIT_EXPECT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);

	/* Now dequeue wait B and deliver its own LE Meta event. */
	atomic_set(&hdev->cmd_cnt, 1);
	queue_work(hdev->workqueue, &hdev->cmd_work);
	flush_work(&hdev->cmd_work);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hci_skb_req_seq(hdev->req_skb), seq_b);

	hci_event_packet(hdev, hci_sync_kunit_alloc_le_ext_adv_evt(test));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_DONE);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, 0U);
	KUNIT_EXPECT_NULL(test, hdev->req_skb);
	kfree_skb(hdev->req_rsp);
	hdev->req_rsp = NULL;
	flush_workqueue(hdev->workqueue);
}

/*
 * Serializing hci_send_cmd_sync() with __hci_cmd_sync_sk() exit under
 * req_wait_q.lock ensures a racing send of an exited request neither sends on
 * the wire nor leaves HCI_CMD_PENDING/req_skb armed.
 */
static void hci_cmd_sync_smp_send_vs_exit_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_alloc_dev(test, &priv);
	unsigned long flags;
	u32 seq_b;
	int err;

	hci_sync_kunit_mark_up(hdev);
	atomic_set(&hdev->cmd_cnt, 1);

	/*
	 * Hold hdev->lock so cmd_work blocks right before entering the
	 * serialized check in hci_send_cmd_sync(), then simulate
	 * __hci_cmd_sync_sk() exiting on another CPU.
	 */
	hci_dev_lock(hdev);
	err = hci_sync_kunit_try_arm_req(hdev, 0xfc06, 0, NULL, NULL);
	if (!err) {
		usleep_range(2000, 4000);

		spin_lock_irqsave(&hdev->req_wait_q.lock, flags);
		hdev->req_seq = 0;
		WRITE_ONCE(hdev->req_status, 0);
		hdev->req_result = 0;
		hci_dev_clear_flag(hdev, HCI_CMD_PENDING);
		spin_unlock_irqrestore(&hdev->req_wait_q.lock, flags);
	}
	hci_dev_unlock(hdev);
	KUNIT_ASSERT_EQ(test, err, 0);

	flush_workqueue(hdev->workqueue);

	KUNIT_EXPECT_EQ(test, priv->send_calls, 0U);
	KUNIT_EXPECT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_FALSE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));

	/* Next request B must proceed cleanly. */
	seq_b = hci_sync_kunit_arm_req(test, hdev, 0xfc07, 0, NULL);
	flush_work(&hdev->cmd_work);
	KUNIT_EXPECT_EQ(test, priv->send_calls, 1U);
	KUNIT_EXPECT_EQ(test, priv->last_sent_opcode, (u16)0xfc07);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hci_skb_req_seq(hdev->req_skb), seq_b);
	hci_event_packet(hdev, hci_sync_kunit_alloc_cc_evt(test, 0xfc07, 0x00));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_DONE);
	kfree_skb(hdev->req_rsp);
	hdev->req_rsp = NULL;
	flush_workqueue(hdev->workqueue);
}

/*
 * Send failure on a sync command rolls back req_skb (including sk ref) and
 * cancels only that request; send failure on an unrelated non-sync command
 * must not cancel an active sync waiter.
 */
static void hci_cmd_sync_send_fail_rollback_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev;
	struct sock *dummy_sk;
	struct sk_buff *res;
	u32 seq_b;

	/* Allocate dummy_sk before hdev so LIFO cleanup releases sk refs first. */
	dummy_sk = kunit_kzalloc(test, sizeof(*dummy_sk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy_sk);
	refcount_set(&dummy_sk->sk_refcnt, 1);

	hdev = hci_sync_kunit_alloc_dev(test, &priv);

	hci_sync_kunit_mark_up(hdev);
	atomic_set(&hdev->cmd_cnt, 1);
	priv->send_ret = -EIO;

	hci_req_sync_lock(hdev);
	res = __hci_cmd_sync_sk(hdev, 0xfc08, 0, NULL, 0, HZ, dummy_sk);
	hci_req_sync_unlock(hdev);
	flush_workqueue(hdev->workqueue);

	KUNIT_EXPECT_EQ(test, PTR_ERR(res), -EIO);
	KUNIT_EXPECT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, 0U);
	KUNIT_EXPECT_FALSE(test, hci_dev_test_flag(hdev, HCI_CMD_PENDING));
	KUNIT_EXPECT_EQ(test, refcount_read(&dummy_sk->sk_refcnt), 1U);

	/* Non-sync hci_send_cmd() send failure must not cancel an active sync wait. */
	priv->send_ret = 0;
	atomic_set(&hdev->cmd_cnt, 1);
	seq_b = hci_sync_kunit_arm_req(test, hdev, HCI_OP_INQUIRY,
				       HCI_EV_INQUIRY_COMPLETE, NULL);
	flush_work(&hdev->cmd_work);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);

	priv->send_ret = -EIO;
	atomic_set(&hdev->cmd_cnt, 1);
	KUNIT_ASSERT_EQ(test, hci_send_cmd(hdev, 0xfc09, 0, NULL), 0);
	flush_work(&hdev->cmd_work);

	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_PEND);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, seq_b);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);
	KUNIT_EXPECT_EQ(test, hci_skb_opcode(hdev->req_skb), (u16)HCI_OP_INQUIRY);
	flush_workqueue(hdev->workqueue);
}

/*
 * A non-sync hci_send_cmd() completing while an event-waiting sync command is
 * active in req_skb must not hijack req_skb or complete the sync command early.
 */
static void hci_cmd_sync_non_sync_cmd_does_not_complete_event_wait_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_alloc_dev(test, &priv);
	u32 seq_b;

	hci_sync_kunit_mark_up(hdev);
	atomic_set(&hdev->cmd_cnt, 1);

	seq_b = hci_sync_kunit_arm_req(test, hdev, HCI_OP_INQUIRY,
				       HCI_EV_INQUIRY_COMPLETE, NULL);
	flush_work(&hdev->cmd_work);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);

	/* Send a non-sync command and complete it via CMD_COMPLETE. */
	atomic_set(&hdev->cmd_cnt, 1);
	KUNIT_ASSERT_EQ(test, hci_send_cmd(hdev, 0xfc0a, 0, NULL), 0);
	flush_work(&hdev->cmd_work);
	KUNIT_EXPECT_EQ(test, hci_skb_opcode(hdev->req_skb), (u16)HCI_OP_INQUIRY);
	KUNIT_EXPECT_EQ(test, hci_skb_req_seq(hdev->req_skb), seq_b);

	hci_event_packet(hdev, hci_sync_kunit_alloc_cc_evt(test, 0xfc0a, 0x00));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_PEND);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, seq_b);
	KUNIT_EXPECT_NULL(test, hdev->req_rsp);
	KUNIT_ASSERT_NOT_NULL(test, hdev->req_skb);

	/* Now deliver the actual Inquiry Complete event for B. */
	hci_event_packet(hdev, hci_sync_kunit_alloc_inq_complete_evt(test));
	KUNIT_EXPECT_EQ(test, READ_ONCE(hdev->req_status), (u32)HCI_REQ_DONE);
	KUNIT_EXPECT_EQ(test, hdev->req_seq, 0U);
	KUNIT_EXPECT_NULL(test, hdev->req_skb);
	kfree_skb(hdev->req_rsp);
	hdev->req_rsp = NULL;
	flush_workqueue(hdev->workqueue);
}

static void hci_sync_kunit_connect_cfm(struct hci_conn *conn, u8 status)
{
	struct hci_sync_kunit_priv *priv = hci_get_drvdata(conn->hdev);

	priv->connect_status = status;
}

static bdaddr_t hci_sync_kunit_dst = { { 6, 5, 4, 3, 2, 1 } };

static int hci_sync_kunit_connect_acl(struct hci_dev *hdev, u16 timeout)
{
	struct hci_conn *conn;

	hci_dev_lock(hdev);
	conn = hci_connect_acl(hdev, &hci_sync_kunit_dst, BT_SECURITY_LOW,
			       HCI_AT_NO_BONDING, CONN_REASON_L2CAP_CHAN,
			       timeout);
	if (!IS_ERR(conn))
		conn->connect_cfm_cb = hci_sync_kunit_connect_cfm;
	hci_dev_unlock(hdev);

	return PTR_ERR_OR_ZERO(conn);
}

/* A powered BR/EDR controller that is set up for sleep */
static struct hci_dev *
hci_sync_kunit_suspended_dev(struct kunit *test,
			     struct hci_sync_kunit_priv **priv)
{
	struct hci_dev *hdev = hci_sync_kunit_alloc_dev(test, priv);

	hci_sync_kunit_mark_up(hdev);
	hci_dev_set_flag(hdev, HCI_BREDR_ENABLED);
	hdev->acl_mtu = 1021;
	init_completion(&(*priv)->sent);
	(*priv)->send_entered = &(*priv)->sent;
	(*priv)->connect_status = -1;

	KUNIT_ASSERT_EQ(test, hci_suspend_dev(hdev), 0);
	KUNIT_ASSERT_TRUE(test, hdev->suspended);

	return hdev;
}

/*
 * User space still runs between PM_SUSPEND_PREPARE and the freezer, and again
 * between the thaw and PM_POST_SUSPEND. A connection it asks for in there must
 * fail without a page: the page holds req_lock until the device answers or the
 * attempt times out, and hci_resume_dev() waits for that lock.
 */
static void hci_connect_acl_while_suspended_test(struct kunit *test)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_suspended_dev(test, &priv);
	unsigned long start, resume_time;

	/* The device does not answer: nothing completes the command. */
	KUNIT_ASSERT_EQ(test, hci_sync_kunit_connect_acl(hdev, 2 * HZ), 0);
	if (!wait_for_completion_timeout(&priv->sent, HZ / 5))
		flush_work(&hdev->cmd_sync_work);

	start = jiffies;
	KUNIT_EXPECT_EQ(test, hci_resume_dev(hdev), 0);
	resume_time = jiffies - start;

	KUNIT_EXPECT_FALSE(test, hdev->suspended);
	KUNIT_EXPECT_LT(test, resume_time, (unsigned long)HZ);
	KUNIT_EXPECT_EQ(test, priv->create_conn_calls, 0U);
	KUNIT_EXPECT_EQ(test, priv->connect_status, HCI_ERROR_LOCAL_HOST_TERM);
	KUNIT_EXPECT_EQ(test, hci_conn_count(hdev), 0U);

	/* After the resume the same connection is tried again. */
	flush_work(&hdev->cmd_sync_work);
	priv->create_conn_calls = 0;
	KUNIT_EXPECT_EQ(test, hci_sync_kunit_connect_acl(hdev, HZ / 10), 0);
	flush_work(&hdev->cmd_sync_work);
	flush_work(&hdev->cmd_work);
	KUNIT_EXPECT_EQ(test, priv->create_conn_calls, 1U);

	hci_dev_lock(hdev);
	hci_conn_hash_flush(hdev);
	hci_dev_unlock(hdev);
	flush_workqueue(hdev->workqueue);
}

/*
 * Change the connection once hci_acl_create_conn_sync() has started and waits
 * for hdev->lock. It is not ours to fail then and must survive.
 */
static void hci_sync_kunit_suspended_conn_taken(struct kunit *test, u8 state,
						u8 abort_reason)
{
	struct hci_sync_kunit_priv *priv;
	struct hci_dev *hdev = hci_sync_kunit_suspended_dev(test, &priv);
	struct hci_conn *conn;
	int err;

	/* cmd_sync_work needs this lock to run the queued connection. */
	hci_req_sync_lock(hdev);
	err = hci_sync_kunit_connect_acl(hdev, HZ / 10);
	hci_dev_lock(hdev);
	hci_req_sync_unlock(hdev);
	msleep(50);
	conn = hci_conn_hash_lookup_ba(hdev, ACL_LINK, &hci_sync_kunit_dst);
	if (conn) {
		conn->state = state;
		conn->abort_reason = abort_reason;
	}
	hci_dev_unlock(hdev);
	flush_work(&hdev->cmd_sync_work);
	flush_work(&hdev->cmd_work);

	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_NOT_NULL(test, conn);
	KUNIT_EXPECT_EQ(test, priv->create_conn_calls, 0U);
	KUNIT_EXPECT_EQ(test, priv->connect_status, -1);

	hci_dev_lock(hdev);
	KUNIT_EXPECT_PTR_EQ(test, conn,
			    hci_conn_hash_lookup_ba(hdev, ACL_LINK,
						    &hci_sync_kunit_dst));
	hci_conn_hash_flush(hdev);
	hci_dev_unlock(hdev);
	flush_workqueue(hdev->workqueue);
}

/* The device connected to us: that connection uses the same hci_conn. */
static void hci_connect_acl_suspended_incoming_test(struct kunit *test)
{
	hci_sync_kunit_suspended_conn_taken(test, BT_CONFIG, 0);
}

/* hci_abort_conn() marked it: abort_conn_sync() reports the reason. */
static void hci_connect_acl_suspended_abort_test(struct kunit *test)
{
	hci_sync_kunit_suspended_conn_taken(test, BT_OPEN,
					    HCI_ERROR_REMOTE_USER_TERM);
}

static struct kunit_case hci_sync_test_cases[] = {
	KUNIT_CASE(hci_dev_close_sync_clears_suspend_state_test),
	KUNIT_CASE(hci_reset_dev_sync_open_failure_clears_suspend_state_test),
	KUNIT_CASE(hci_suspend_then_close_sync_clears_state_test),
	KUNIT_CASE(hci_cmd_sync_rsp_visible_before_done_test),
	KUNIT_CASE(hci_cmd_sync_no_cross_delivery_on_lock_contention_test),
	KUNIT_CASE(hci_cmd_sync_eintr_cleanup_test),
	KUNIT_CASE(hci_cmd_sync_cancel_serialization_test),
	KUNIT_CASE(hci_cmd_sync_suspend_cancel_then_send_test),
	KUNIT_CASE(hci_cmd_sync_cancelled_unsent_event_cmd_test),
	KUNIT_CASE(hci_cmd_sync_nop_event_wait_seq_test),
	KUNIT_CASE(hci_cmd_sync_smp_send_vs_exit_test),
	KUNIT_CASE(hci_cmd_sync_send_fail_rollback_test),
	KUNIT_CASE(hci_cmd_sync_non_sync_cmd_does_not_complete_event_wait_test),
	KUNIT_CASE(hci_connect_acl_while_suspended_test),
	KUNIT_CASE(hci_connect_acl_suspended_incoming_test),
	KUNIT_CASE(hci_connect_acl_suspended_abort_test),
	{}
};

static struct kunit_suite hci_sync_test_suite = {
	.name = "bt_hci_sync",
	.test_cases = hci_sync_test_cases,
};

kunit_test_suite(hci_sync_test_suite);
