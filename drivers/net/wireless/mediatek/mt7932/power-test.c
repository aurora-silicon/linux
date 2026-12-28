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
	unsigned long last_exchange = 0;
	unsigned long now = 10 * HZ;
	unsigned int i;

	/*
	 * Multicast/broadcast bursts (e.g. LAN SSDP/mDNS) must never increment
	 * window->frames or trigger an exchange or burst hold.
	 */
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1, now,
					   MT7932_PS_BUSY_FRAMES * 2, false,
					   false, false),
			0);
	KUNIT_EXPECT_EQ(test, rx.frames, 0U);
	KUNIT_EXPECT_EQ(test, rx.last_unicast, 0UL);
	KUNIT_EXPECT_EQ(test, last_exchange, 0UL);

	/* Lone 1 Hz one-way unicast and interleaved multicast never trigger a hold. */
	for (i = 0; i < 4; i++, now += HZ) {
		KUNIT_EXPECT_EQ(test,
				mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
						   now, 4, false, false, false),
				0);
		KUNIT_EXPECT_EQ(test,
				mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
						   now, 1, true, true, false),
				0);
	}
	KUNIT_EXPECT_EQ(test, last_exchange, 0UL);

	/*
	 * Isolated background keepalives (Tailscale UDP 41641 and HTTPS TCP
	 * 443 with trailing TCP ACK) every 1.5 s or 2.5 s must stay in PS
	 * without waking CAM.
	 */
	now += 2 * HZ;
	for (i = 0; i < 6; i++) {
		unsigned long t = now + i * msecs_to_jiffies(1500);

		/* Client TX -> beacon-delayed RX -> trailing TX ACK (1 ms later). */
		KUNIT_EXPECT_EQ(test,
				mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
						   t, 1, true, true, false),
				0);
		KUNIT_EXPECT_EQ(test,
				mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
						   t + msecs_to_jiffies(90), 1,
						   true, false, false),
				0);
		KUNIT_EXPECT_EQ(test,
				mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
						   t + msecs_to_jiffies(91), 1,
						   true, true, false),
				0);
		/* Extra trailing RX within MT7932_PS_EXCHANGE_MIN_GAP is debounced. */
		KUNIT_EXPECT_EQ(test,
				mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
						   t + msecs_to_jiffies(95), 1,
						   true, false, false),
				0);
	}

	/*
	 * Server-initiated keepalive (RX -> TX ACK -> delayed RX ACK at 250 ms)
	 * must not falsely confirm a second exchange by re-using the consumed TX.
	 */
	rx = (struct mt7932_ps_window) {};
	tx = (struct mt7932_ps_window) {};
	last_exchange = 0;
	now = 40 * HZ;
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1, now, 1,
					   true, false, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1, now + 1,
					   1, true, true, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
					   now + msecs_to_jiffies(250), 1, true,
					   false, false),
			0);

	/*
	 * 1 Hz ping: ping #1 primes without waking CAM, ping #2 (including
	 * worst-case beacon phase jitter) confirms a second distinct exchange
	 * and enters CAM, and pings #3..N renew seamlessly while suppressed.
	 */
	rx = (struct mt7932_ps_window) {};
	tx = (struct mt7932_ps_window) {};
	last_exchange = 0;
	now = 50 * HZ;
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1, now, 1,
					   true, true, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
					   now + msecs_to_jiffies(10), 1, true,
					   false, false),
			0);
	KUNIT_EXPECT_NE(test, last_exchange, 0UL);
	/* Ping #2 at +1000 ms with 200 ms beacon delay -> delta 1190 ms <= 1300 ms. */
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
					   now + HZ, 1, true, true, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
					   now + HZ + msecs_to_jiffies(200), 1,
					   true, false, false),
			MT7932_PS_EXCHANGE);
	/* Ping #3 while already suppressed renews immediately. */
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
					   now + 2 * HZ, 1, true, true, true),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
					   now + 2 * HZ + 1, 1, true, false,
					   true),
			MT7932_PS_EXCHANGE);

	/*
	 * Interactive SSH typing: two distinct exchanges separated by 200 ms
	 * escalate immediately on the second exchange.
	 */
	rx = (struct mt7932_ps_window) {};
	tx = (struct mt7932_ps_window) {};
	last_exchange = 0;
	now = 60 * HZ;
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1, now, 1,
					   true, true, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
					   now + msecs_to_jiffies(90), 1, true,
					   false, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
					   now + msecs_to_jiffies(200), 1, true,
					   true, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
					   now + msecs_to_jiffies(290), 1, true,
					   false, false),
			MT7932_PS_EXCHANGE);

	/*
	 * Outbound unicast burst (>= MT7932_PS_TX_BURST_FRAMES within 250 ms)
	 * escalates without waiting for a second RTT; fewer TX frames or
	 * inbound-only RX bursts do not.
	 */
	rx = (struct mt7932_ps_window) {};
	tx = (struct mt7932_ps_window) {};
	last_exchange = 0;
	now = 70 * HZ;
	for (i = 0; i < MT7932_PS_TX_BURST_FRAMES - 1; i++)
		KUNIT_EXPECT_EQ(test,
				mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
						   now + i, 1, true, true,
						   false),
				0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
					   now + MT7932_PS_WINDOW, 1, true,
					   true, false),
			MT7932_PS_EXCHANGE);
	for (i = 0; i < MT7932_PS_TX_BURST_FRAMES; i++)
		KUNIT_EXPECT_EQ(test,
				mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
						   now + 2 * HZ + i, 1, true,
						   false, false),
				0);

	/* Jiffies wraparound across 0 preserves priming and confirmation. */
	rx = (struct mt7932_ps_window) {};
	tx = (struct mt7932_ps_window) {};
	last_exchange = 0;
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1,
					   ULONG_MAX, 1, true, true, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1, 0, 1,
					   true, false, false),
			0);
	KUNIT_EXPECT_EQ(test, last_exchange, 1UL);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&tx, &rx, &last_exchange, 1, HZ, 1,
					   true, true, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1, HZ + 2,
					   1, true, false, false),
			MT7932_PS_EXCHANGE);

	/* Cross-CPU slightly older stamp never clobbers a newer last_exchange. */
	last_exchange = 80 * HZ;
	tx.last_unicast = 80 * HZ - 2;
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1,
					   80 * HZ - 1, 1, true, false, false),
			0);
	KUNIT_EXPECT_EQ(test, last_exchange, 80 * HZ);

	/* Generation bump resets the unicast window; busy threshold returns burst. */
	rx = (struct mt7932_ps_window) {};
	tx = (struct mt7932_ps_window) {};
	last_exchange = 0;
	now = 90 * HZ;
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 1, now,
					   MT7932_PS_BUSY_FRAMES - 1, true,
					   false, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 2, now, 1,
					   true, false, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 2, now,
					   MT7932_PS_BUSY_FRAMES - 2, true,
					   false, false),
			0);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 2, now, 1,
					   true, false, false),
			MT7932_PS_BURST);
	KUNIT_EXPECT_EQ(test,
			mt7932_ps_activity(&rx, &tx, &last_exchange, 2, now, 1,
					   true, false, false),
			0);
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
	unsigned int i;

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

	/* Multicast bursts must never wake from FAST_PSP. */
	spin_lock_irqsave(&m->response_lock, flags);
	for (i = 0; i < MT7932_PS_BUSY_FRAMES + 4; i++)
		mt_power_note_rx(m, false);
	spin_unlock_irqrestore(&m->response_lock, flags);
	KUNIT_EXPECT_EQ(test, atomic_read(&m->ps_pending), 0);
	KUNIT_EXPECT_FALSE(test, m->ps_suppressed);

	/*
	 * Single keepalive exchange (TX -> RX -> trailing TX ACK) primes
	 * ps_last_exchange but must stay in FAST_PSP without waking CAM.
	 */
	spin_lock_irqsave(&m->data_lock, flags);
	mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
	spin_lock_irqsave(&m->response_lock, flags);
	mt_power_note_rx(m, true);
	spin_unlock_irqrestore(&m->response_lock, flags);
	spin_lock_irqsave(&m->data_lock, flags);
	mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
	KUNIT_EXPECT_EQ(test, atomic_read(&m->ps_pending), 0);
	KUNIT_EXPECT_FALSE(test, m->ps_suppressed);
	KUNIT_EXPECT_NE(test, READ_ONCE(m->ps_last_exchange), 0UL);
	KUNIT_EXPECT_EQ(test, ctx->commands, 2U);

	/*
	 * A second distinct exchange after MT7932_PS_EXCHANGE_MIN_GAP (such
	 * as a 1 Hz ping or interactive SSH keystroke) switches to CAM (mode 0).
	 */
	WRITE_ONCE(m->ps_last_exchange,
		   (jiffies - MT7932_PS_EXCHANGE_MIN_GAP) ?: 1);
	spin_lock_irqsave(&m->data_lock, flags);
	mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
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

	/* Successful retry restores mode 2 and clears ps_last_exchange. */
	cancel_delayed_work_sync(&m->power_hold_work);
	ctx->error = 0;
	mt_power_hold_work(&m->power_hold_work.work);
	KUNIT_EXPECT_FALSE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, READ_ONCE(m->ps_last_exchange), 0UL);
	KUNIT_EXPECT_EQ(test, ctx->commands, 5U);
	KUNIT_EXPECT_EQ(test, ctx->mode, 2);

	/* A lone keepalive right after restoring PS stays in FAST_PSP. */
	spin_lock_irqsave(&m->data_lock, flags);
	m->ps_tx.frames = 0;
	mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
	spin_lock_irqsave(&m->response_lock, flags);
	mt_power_note_rx(m, true);
	spin_unlock_irqrestore(&m->response_lock, flags);
	KUNIT_EXPECT_EQ(test, atomic_read(&m->ps_pending), 0);
	KUNIT_EXPECT_FALSE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, ctx->commands, 5U);

	/* Outbound unicast TX burst wakes CAM; suspend cancels hold and restores mode 2. */
	spin_lock_irqsave(&m->data_lock, flags);
	for (i = 0; i < MT7932_PS_TX_BURST_FRAMES; i++)
		mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
	flush_delayed_work(&m->power_hold_work);
	KUNIT_EXPECT_TRUE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, ctx->mode, 0);
	WRITE_ONCE(m->idle.requested, true);
	mt_power_suspend_hold(m);
	KUNIT_EXPECT_FALSE(test, m->ps_suppressed);
	KUNIT_EXPECT_EQ(test, READ_ONCE(m->ps_last_exchange), 0UL);
	KUNIT_EXPECT_EQ(test, ctx->mode, 2);

	/* While s2idle is requested, incoming traffic must not re-arm a hold. */
	spin_lock_irqsave(&m->data_lock, flags);
	for (i = 0; i < MT7932_PS_TX_BURST_FRAMES; i++)
		mt_power_note_tx(m, true);
	spin_unlock_irqrestore(&m->data_lock, flags);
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
