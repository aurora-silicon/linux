/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CENTAURI_TX_TEST_H
#define _CENTAURI_TX_TEST_H

#include <kunit/test.h>
#include "centauri_tx.h"

/*
 * Shared KUnit tests for the TX fairness helpers in centauri_tx.h. Included
 * by both apple_centauri and apple_centauri_t6050 test suites.
 */
static void centauri_tx_fair_rx_policy_test(struct kunit *test)
{
	struct centauri_tx_fair fair = {};
	unsigned long t = 1000;

	/* Solo upload starts at the high in-flight cap. */
	KUNIT_EXPECT_FALSE(test, centauri_tx_rx_active(&fair, t));
	KUNIT_EXPECT_EQ(test, centauri_tx_inflight_limit(&fair, t, 128, 64), 128);

	/* Zero payload bytes (pure ACKs/pings filtered out) never trip backoff. */
	centauri_tx_note_rx(&fair, 0, t);
	KUNIT_EXPECT_FALSE(test, centauri_tx_rx_active(&fair, t));

	/* Sparse small bursts below threshold expire across windows without tripping. */
	centauri_tx_note_rx(&fair, 16 * 1024, t);
	KUNIT_EXPECT_FALSE(test, centauri_tx_rx_active(&fair, t));
	t += CENTAURI_TX_RX_WINDOW + 1;
	centauri_tx_note_rx(&fair, 16 * 1024, t);
	KUNIT_EXPECT_FALSE(test, centauri_tx_rx_active(&fair, t));

	/* Reaching the busy threshold within one window lowers the cap immediately. */
	centauri_tx_note_rx(&fair, 16 * 1024, t + 1);
	KUNIT_EXPECT_TRUE(test, centauri_tx_rx_active(&fair, t + 1));
	KUNIT_EXPECT_EQ(test, centauri_tx_inflight_limit(&fair, t + 1, 128, 64), 64);

	/* Stays active until CENTAURI_TX_RX_HOLD elapses, then restores solo cap. */
	KUNIT_EXPECT_TRUE(test, centauri_tx_rx_active(&fair,
						      t + CENTAURI_TX_RX_HOLD));
	KUNIT_EXPECT_FALSE(test, centauri_tx_rx_active(&fair,
						       t + 1 + CENTAURI_TX_RX_HOLD));
	KUNIT_EXPECT_EQ(test,
			centauri_tx_inflight_limit(&fair,
						   t + 1 + CENTAURI_TX_RX_HOLD,
						   128, 64),
			128);

	/* Jiffies wraparound where (now + HOLD == 0) uses sentinel 1 cleanly. */
	t = 0UL - CENTAURI_TX_RX_HOLD;
	centauri_tx_note_rx(&fair, CENTAURI_TX_RX_BUSY_BYTES, t);
	KUNIT_EXPECT_EQ(test, fair.rx_active_until, 1UL);
	KUNIT_EXPECT_TRUE(test, centauri_tx_rx_active(&fair, t));
	KUNIT_EXPECT_TRUE(test, centauri_tx_rx_active(&fair, 0UL));
	KUNIT_EXPECT_FALSE(test, centauri_tx_rx_active(&fair, 1UL));

	/* Reset clears an active hold immediately. */
	centauri_tx_note_rx(&fair, CENTAURI_TX_RX_BUSY_BYTES, 5000);
	KUNIT_EXPECT_TRUE(test, centauri_tx_rx_active(&fair, 5000));
	centauri_tx_fair_reset(&fair);
	KUNIT_EXPECT_FALSE(test, centauri_tx_rx_active(&fair, 5000));
}

static void centauri_tx_queue_limit_test(struct kunit *test)
{
	/* Idle firmware allows a full burst up to max_queue. */
	KUNIT_EXPECT_EQ(test, centauri_tx_queue_limit(0, 128, 64, 16), 64);
	KUNIT_EXPECT_EQ(test, centauri_tx_queue_limit(80, 128, 64, 16), 64);
	/* Approaching the cap tapers monotonically down to headroom. */
	KUNIT_EXPECT_EQ(test, centauri_tx_queue_limit(112, 128, 64, 16), 32);
	KUNIT_EXPECT_EQ(test, centauri_tx_queue_limit(128, 128, 64, 16), 16);
	/* Above the cap+headroom budget (e.g. after RX lowers cap) clamps to 1. */
	KUNIT_EXPECT_EQ(test, centauri_tx_queue_limit(140, 128, 64, 16), 4);
	KUNIT_EXPECT_EQ(test, centauri_tx_queue_limit(144, 128, 64, 16), 1);
	KUNIT_EXPECT_EQ(test, centauri_tx_queue_limit(128, 64, 64, 16), 1);
	KUNIT_EXPECT_EQ(test, centauri_tx_queue_limit(64, 64, 64, 16), 16);
}

#endif
