// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>

#include "mt7932.h"

struct mt_power_test_context {
	struct kunit *test;
	struct mt7932 *m;
	unsigned int commands;
	u8 mode;
	int error;
};

static int mt_power_test_send(struct mt7932 *m, const void *data, size_t length)
{
	struct mt_power_test_context *ctx = m->power_test_context;
	const u8 *body = data;

	lockdep_assert_held(&m->command_mutex);
	KUNIT_EXPECT_EQ(ctx->test, length, (size_t)4);
	if (length != 4)
		return -EINVAL;
	KUNIT_EXPECT_EQ(ctx->test, body[0], 0); /* owned BSS0 */
	KUNIT_EXPECT_EQ(ctx->test, body[2], 0);
	KUNIT_EXPECT_EQ(ctx->test, body[3], 0);
	ctx->commands++;
	ctx->mode = body[1];
	return ctx->error;
}

static void mt_power_test_device_release(struct device *dev)
{
}

static void mt_power_test_cleanup(void *data)
{
	struct mt7932 *m = data;

	cancel_work_sync(&m->power_work);
	cancel_delayed_work_sync(&m->power_hold_work);
	put_device(&m->pdev->dev);
}

static int mt_power_test_init(struct kunit *test)
{
	struct mt_power_test_context *ctx;
	struct mt7932 *m;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	m = kunit_kzalloc(test, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->pdev = kunit_kzalloc(test, sizeof(*m->pdev), GFP_KERNEL);
	if (!m->pdev)
		return -ENOMEM;
	device_initialize(&m->pdev->dev);
	m->pdev->dev.release = mt_power_test_device_release;
	ret = dev_set_name(&m->pdev->dev, "mt7932-power-test");
	if (ret) {
		put_device(&m->pdev->dev);
		return ret;
	}
	mutex_init(&m->command_mutex);
	spin_lock_init(&m->response_lock);
	spin_lock_init(&m->data_lock);
	INIT_WORK(&m->power_work, mt_power_work);
	INIT_DELAYED_WORK(&m->power_hold_work, mt_power_hold_work);
	ret = kunit_add_action_or_reset(test, mt_power_test_cleanup, m);
	if (ret)
		return ret;
	m->rf_ready = true;
	m->peer_valid = true;
	m->power_test_send = mt_power_test_send;
	m->power_test_context = ctx;
	ctx->m = m;
	ctx->test = test;
	test->priv = ctx;
	return 0;
}

static int mt_power_test_prejoin(struct mt7932 *m)
{
	int ret;

	mutex_lock(&m->command_mutex);
	ret = mt_power_init(m);
	mutex_unlock(&m->command_mutex);
	return ret;
}

static void mt_power_test_run(struct mt7932 *m)
{
	schedule_work(&m->power_work);
	flush_work(&m->power_work);
}

static void mt_power_awake_after_join_test(struct kunit *test)
{
	struct mt_power_test_context *ctx = test->priv;
	struct mt7932 *m = ctx->m;
	unsigned int join;

	/* The old cache skipped the second SET in every mode-0 association.
	 * Exercise reconnect too: each session must submit both phases again.
	 */
	for (join = 0; join < 2; join++) {
		m->connected = false;
		KUNIT_ASSERT_EQ(test, mt_power_test_prejoin(m), 0);
		KUNIT_EXPECT_EQ(test, ctx->commands, join * 2 + 1);
		KUNIT_EXPECT_EQ(test, ctx->mode, 0);
		KUNIT_EXPECT_FALSE(test, m->power_applied_valid);
		m->connected = true;
		mt_power_test_run(m);
		KUNIT_EXPECT_EQ(test, ctx->commands, join * 2 + 2);
		KUNIT_EXPECT_EQ(test, ctx->mode, 0);
		KUNIT_EXPECT_TRUE(test, m->power_applied_valid);
		/* Deduplication remains valid within this associated session. */
		mt_power_test_run(m);
		KUNIT_EXPECT_EQ(test, ctx->commands, join * 2 + 2);
	}
}

static void mt_power_tim_gates_sleep_test(struct kunit *test)
{
	struct mt_power_test_context *ctx = test->priv;
	struct mt7932 *m = ctx->m;
	unsigned int mode;

	for (mode = 1; mode <= 2; mode++) {
		m->power_mode = mode;
		KUNIT_ASSERT_EQ(test, mt_power_test_prejoin(m), 0);
		KUNIT_EXPECT_FALSE(test, m->power_tim);
		m->connected = true;
		mt_power_test_run(m);
		KUNIT_EXPECT_EQ(test, ctx->commands, mode * 2 - 1);
		KUNIT_EXPECT_FALSE(test, m->power_applied_valid);
		m->power_tim = true;
		mt_power_test_run(m);
		KUNIT_EXPECT_EQ(test, ctx->commands, mode * 2);
		KUNIT_EXPECT_EQ(test, ctx->mode, mode);
		KUNIT_EXPECT_EQ(test, m->power_applied, mode);
	}
}

static void mt_power_failed_submission_retry_test(struct kunit *test)
{
	struct mt_power_test_context *ctx = test->priv;
	struct mt7932 *m = ctx->m;

	ctx->error = -EIO;
	KUNIT_EXPECT_EQ(test, mt_power_test_prejoin(m), -EIO);
	KUNIT_EXPECT_FALSE(test, m->power_applied_valid);
	ctx->error = 0;
	KUNIT_ASSERT_EQ(test, mt_power_test_prejoin(m), 0);
	m->connected = true;
	ctx->error = -EIO;
	mt_power_test_run(m);
	KUNIT_EXPECT_FALSE(test, m->power_applied_valid);
	ctx->error = 0;
	mt_power_test_run(m);
	KUNIT_EXPECT_EQ(test, ctx->commands, 4U);
	KUNIT_EXPECT_TRUE(test, m->power_applied_valid);
}

static void mt_power_terminal_session_test(struct kunit *test)
{
	struct mt_power_test_context *ctx = test->priv;
	struct mt7932 *m = ctx->m;
	unsigned int state;

	KUNIT_ASSERT_EQ(test, mt_power_test_prejoin(m), 0);
	for (state = 0; state < 6; state++) {
		m->stopping = state == 0;
		m->rf_ready = state != 1;
		m->connected = state != 2;
		m->disconnecting = state == 3;
		m->peer_valid = state != 4;
		m->link_failed = state == 5;
		mt_power_test_run(m);
		KUNIT_EXPECT_EQ(test, ctx->commands, 1U);
		KUNIT_EXPECT_FALSE(test, m->power_applied_valid);
	}
}

static void mt_power_ps_activity_test(struct kunit *test)
{
	struct mt7932_ps_window rx = {}, tx = {};
	unsigned long now = 10 * HZ;
	unsigned int i;

	/* Multicast and lone 1 Hz one-way traffic never trigger a hold. */
	for (i = 0; i < 4; i++, now += HZ) {
		KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 1, now, 4, false, false), 0);
		KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&tx, &rx, 1, now, 1, true, true), 0);
	}
	now += HZ;
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&tx, &rx, 1, now, 1, false, true), 0);
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 1, now, 1, true, false), 0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, 1, now + MT7932_PS_EXCHANGE_WINDOW + 1,
					   1, true, true),
			0);

	/*
	 * Bidirectional unicast pairs across the 500 ms exchange window so
	 * even a beacon-delayed reply pairs with its request.
	 */
	now += 2 * HZ;
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&tx, &rx, 1, now, 1, true, true), 0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, 1, now + MT7932_PS_EXCHANGE_WINDOW,
					   1, true, false),
			MT7932_PS_EXCHANGE);
	now += 2 * HZ;
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 1, now, 1, true, false), 0);
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&tx, &rx, 1, now + 1, 1, true, true),
			MT7932_PS_EXCHANGE);

	/* Outbound TX pairs within MT7932_PS_WINDOW; inbound RX pairs do not. */
	now += 2 * HZ;
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&tx, &rx, 1, now, 1, true, true), 0);
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&tx, &rx, 1, now + MT7932_PS_WINDOW,
						 1, true, true),
			MT7932_PS_EXCHANGE);
	now += 2 * HZ;
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 1, now, 1, true, false), 0);
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 1, now + 1, 1, true, false), 0);

	/* Jiffies wraparound across 0 preserves exchange pairing. */
	rx = (struct mt7932_ps_window) {};
	tx = (struct mt7932_ps_window) {};
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&tx, &rx, 1, ULONG_MAX, 1, true, true), 0);
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 1, 0, 1, true, false),
			MT7932_PS_EXCHANGE);

	/* Generation bump resets the window; busy threshold returns burst. */
	now = 50 * HZ;
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, 1, now, MT7932_PS_BUSY_FRAMES - 1,
					   false, false),
			0);
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 2, now, 1, false, false), 0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, 2, now, MT7932_PS_BUSY_FRAMES - 2,
					   false, false),
			0);
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 2, now, 1, false, false),
			MT7932_PS_BURST);
	KUNIT_EXPECT_EQ(test, mt7932_ps_activity(&rx, &tx, 2, now, 1, false, false), 0);
}

static void mt_power_ps_delay_test(struct kunit *test)
{
	struct mt7932_ps_window rx = {}, tx = {};
	struct mt7932_ps_hold hold = {};
	unsigned long now = 20 * HZ;
	unsigned long delay;

	/* Interactive exchange holds for 1200 ms without enabling long_hold. */
	tx.last_unicast = now;
	rx.last_unicast = now;
	delay = mt7932_ps_delay(&hold, false, &rx, &tx, now, 10, MT7932_PS_EXCHANGE);
	KUNIT_EXPECT_EQ(test, delay, MT7932_PS_SAMPLE);
	KUNIT_EXPECT_EQ(test, hold.until, now + MT7932_PS_EXCHANGE_TIME);
	KUNIT_EXPECT_FALSE(test, hold.long_hold);

	/* Stale exchange older than MT7932_PS_EXCHANGE_TIME does not start a hold. */
	delay = mt7932_ps_delay(&hold, false, &rx, &tx,
				now + MT7932_PS_EXCHANGE_TIME, 10, MT7932_PS_EXCHANGE);
	KUNIT_EXPECT_EQ(test, delay, 0UL);

	/* Burst hold runs for 2 s and renews only at >= MT7932_PS_IDLE_FRAMES fps. */
	hold.frames = 10;
	hold.sampled_at = now;
	delay = mt7932_ps_delay(&hold, false, &rx, &tx, now, 10, MT7932_PS_BURST);
	KUNIT_EXPECT_EQ(test, delay, MT7932_PS_SAMPLE);
	KUNIT_EXPECT_EQ(test, hold.until, now + MT7932_PS_IDLE_TIME);
	KUNIT_EXPECT_TRUE(test, hold.long_hold);

	/* Rate >= 128 fps renews the 2 s hold. */
	hold.frames = 10;
	hold.sampled_at = now;
	delay = mt7932_ps_delay(&hold, true, &rx, &tx, now + HZ, 10 + MT7932_PS_IDLE_FRAMES, 0);
	KUNIT_EXPECT_EQ(test, delay, MT7932_PS_SAMPLE);
	KUNIT_EXPECT_EQ(test, hold.until, now + HZ + MT7932_PS_IDLE_TIME);
	KUNIT_EXPECT_TRUE(test, hold.long_hold);

	/*
	 * Low rate + lone exchange while > 1200 ms remains on a 2 s burst hold
	 * neither renews the burst hold nor moves hold.until.
	 */
	hold.frames = 10 + MT7932_PS_IDLE_FRAMES;
	hold.sampled_at = now + HZ;
	tx.last_unicast = now + HZ + MT7932_PS_SAMPLE;
	delay = mt7932_ps_delay(&hold, true, &rx, &tx, now + HZ + MT7932_PS_SAMPLE,
				hold.frames + 10, MT7932_PS_EXCHANGE);
	KUNIT_EXPECT_EQ(test, hold.until, now + HZ + MT7932_PS_IDLE_TIME);
	KUNIT_EXPECT_TRUE(test, hold.long_hold);
	KUNIT_EXPECT_EQ(test, delay, MT7932_PS_SAMPLE);

	/*
	 * Once < 1200 ms remains, a fresh exchange extends only to its own
	 * 1200 ms deadline and clears long_hold instead of renewing 2 s.
	 */
	hold.sampled_at = now + HZ;
	tx.last_unicast = now + 2 * HZ;
	delay = mt7932_ps_delay(&hold, true, &rx, &tx, now + 2 * HZ,
				hold.frames + MT7932_PS_IDLE_FRAMES - 1, MT7932_PS_EXCHANGE);
	KUNIT_EXPECT_EQ(test, hold.until, now + 2 * HZ + MT7932_PS_EXCHANGE_TIME);
	KUNIT_EXPECT_FALSE(test, hold.long_hold);
	KUNIT_EXPECT_EQ(test, delay, MT7932_PS_SAMPLE);

	/* Expiry returns 0 so the worker restores firmware PS. */
	delay = mt7932_ps_delay(&hold, true, &rx, &tx, hold.until,
				hold.frames + 1, 0);
	KUNIT_EXPECT_EQ(test, delay, 0UL);
}

static void mt_power_dynamic_hold_worker_test(struct kunit *test)
{
	struct mt_power_test_context *ctx = test->priv;
	struct mt7932 *m = ctx->m;
	unsigned long flags;

	m->power_mode = 2;
	KUNIT_ASSERT_EQ(test, mt_power_test_prejoin(m), 0);
	m->connected = true;

	/* Before TIM discovery, traffic must not arm a PS hold. */
	spin_lock_irqsave(&m->data_lock, flags);
	mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
	spin_lock_irqsave(&m->response_lock, flags);
	mt_power_note_rx(m, true);
	spin_unlock_irqrestore(&m->response_lock, flags);
	KUNIT_EXPECT_EQ(test, atomic_read(&m->ps_pending), 0);

	/* TIM arrives -> baseline power_work submits FAST_PSP (mode 2). */
	WRITE_ONCE(m->power_tim, true);
	mt_power_test_run(m);
	KUNIT_EXPECT_EQ(test, ctx->commands, 2U);
	KUNIT_EXPECT_EQ(test, ctx->mode, 2);

	/* Lone unicast TX + multicast RX must not wake from FAST_PSP. */
	spin_lock_irqsave(&m->data_lock, flags);
	mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
	spin_lock_irqsave(&m->response_lock, flags);
	mt_power_note_rx(m, false);
	spin_unlock_irqrestore(&m->response_lock, flags);
	KUNIT_EXPECT_EQ(test, atomic_read(&m->ps_pending), 0);
	KUNIT_EXPECT_FALSE(test, m->ps_suppressed);

	/* Matching unicast RX pairs into an exchange -> hold switches to CAM (mode 0). */
	spin_lock_irqsave(&m->response_lock, flags);
	mt_power_note_rx(m, true);
	spin_unlock_irqrestore(&m->response_lock, flags);
	flush_delayed_work(&m->power_hold_work);
	KUNIT_EXPECT_TRUE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, ctx->commands, 3U);
	KUNIT_EXPECT_EQ(test, ctx->mode, 0);

	/* power_work must not override an active hold back to mode 2. */
	mt_power_test_run(m);
	KUNIT_EXPECT_EQ(test, ctx->commands, 3U);
	KUNIT_EXPECT_EQ(test, ctx->mode, 0);

	/* Failed restore retries cleanly while keeping ps_suppressed latched. */
	cancel_delayed_work_sync(&m->power_hold_work);
	mutex_lock(&m->command_mutex);
	m->ps_hold.until = jiffies - 1;
	mutex_unlock(&m->command_mutex);
	ctx->error = -EIO;
	mt_power_hold_work(&m->power_hold_work.work);
	KUNIT_EXPECT_TRUE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, ctx->commands, 4U);
	KUNIT_EXPECT_EQ(test, ctx->mode, 2);

	/* Successful retry restores mode 2 and releases the hold. */
	cancel_delayed_work_sync(&m->power_hold_work);
	ctx->error = 0;
	mt_power_hold_work(&m->power_hold_work.work);
	KUNIT_EXPECT_FALSE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, ctx->commands, 5U);
	KUNIT_EXPECT_EQ(test, ctx->mode, 2);

	/* Suspend cancels an active hold and restores mode 2 before sleep. */
	spin_lock_irqsave(&m->data_lock, flags);
	mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
	spin_lock_irqsave(&m->response_lock, flags);
	mt_power_note_rx(m, true);
	spin_unlock_irqrestore(&m->response_lock, flags);
	flush_delayed_work(&m->power_hold_work);
	KUNIT_EXPECT_TRUE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, ctx->mode, 0);
	WRITE_ONCE(m->idle.requested, true);
	mt_power_suspend_hold(m);
	KUNIT_EXPECT_FALSE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, ctx->mode, 2);

	/* While s2idle is requested, incoming traffic must not re-arm a hold. */
	spin_lock_irqsave(&m->data_lock, flags);
	mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
	spin_lock_irqsave(&m->response_lock, flags);
	mt_power_note_rx(m, true);
	spin_unlock_irqrestore(&m->response_lock, flags);
	KUNIT_EXPECT_EQ(test, atomic_read(&m->ps_pending), 0);
}

static struct kunit_case mt_power_test_cases[] = {
	KUNIT_CASE(mt_power_awake_after_join_test),
	KUNIT_CASE(mt_power_tim_gates_sleep_test),
	KUNIT_CASE(mt_power_failed_submission_retry_test),
	KUNIT_CASE(mt_power_terminal_session_test),
	KUNIT_CASE(mt_power_ps_activity_test),
	KUNIT_CASE(mt_power_ps_delay_test),
	KUNIT_CASE(mt_power_dynamic_hold_worker_test),
	{}
};

static struct kunit_suite mt_power_test_suite = {
	.name = "mt7932-power",
	.init = mt_power_test_init,
	.test_cases = mt_power_test_cases,
};

kunit_test_suite(mt_power_test_suite);
