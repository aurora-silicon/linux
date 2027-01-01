/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CENTAURI_TX_H
#define _CENTAURI_TX_H

#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/types.h>

/*
 * Shared TX backpressure policy for apple_centauri and apple_centauri_t6050.
 *
 * The N1 firmware shares a single TX ring (ring 25) and owns A-MPDU TXOP
 * scheduling. Keeping a deep in-flight queue (128+ frames) lets pure uploads
 * saturate aggregation, but starves concurrent downloads for half-duplex air
 * time. Track bulk unicast RX payload bytes (excluding pure TCP ACKs and ICMP
 * pings, which stay at or below CENTAURI_TX_RX_DATA_MIN_LEN bytes after
 * eth_type_trans()) and lower the TX in-flight cap while downloads are active.
 */
#define CENTAURI_TX_RX_DATA_MIN_LEN	128U
#define CENTAURI_TX_RX_WINDOW		msecs_to_jiffies(100)
#define CENTAURI_TX_RX_HOLD		msecs_to_jiffies(250)
#define CENTAURI_TX_RX_BUSY_BYTES	(32U * 1024U)

struct centauri_tx_fair {
	unsigned long window_start;
	unsigned long rx_active_until;
	unsigned int window_bytes;
};

static inline void centauri_tx_fair_reset(struct centauri_tx_fair *fair)
{
	fair->window_start = 0;
	fair->window_bytes = 0;
	WRITE_ONCE(fair->rx_active_until, 0);
}

/*
 * Record unicast RX payload bytes from frames larger than
 * CENTAURI_TX_RX_DATA_MIN_LEN. Owned by the RX path; publishes one timestamp
 * so the TX path never nests the RX and TX locks.
 */
static inline void centauri_tx_note_rx(struct centauri_tx_fair *fair,
				       unsigned int data_bytes,
				       unsigned long now)
{
	if (!data_bytes)
		return;
	if (!fair->window_bytes ||
	    time_after(now, fair->window_start + CENTAURI_TX_RX_WINDOW)) {
		fair->window_start = now;
		fair->window_bytes = 0;
	}
	if (fair->window_bytes >= CENTAURI_TX_RX_BUSY_BYTES -
	    min(data_bytes, CENTAURI_TX_RX_BUSY_BYTES)) {
		unsigned long until = (now + CENTAURI_TX_RX_HOLD) ?: 1;

		WRITE_ONCE(fair->rx_active_until, until);
		fair->window_start = now;
		fair->window_bytes = 0;
		return;
	}
	fair->window_bytes += data_bytes;
}

static inline bool centauri_tx_rx_active(const struct centauri_tx_fair *fair,
					 unsigned long now)
{
	unsigned long until = READ_ONCE(fair->rx_active_until);

	if (!until || !time_before(now, until))
		return false;
	/*
	 * Bound the age so a stale non-zero timestamp cannot re-trigger after
	 * a half-range jiffies wraparound on 32-bit builds. Allow +1 for the
	 * (now + HOLD == 0 -> 1) substitution.
	 */
	return until - now <= CENTAURI_TX_RX_HOLD + 1;
}

static inline u32 centauri_tx_inflight_limit(const struct centauri_tx_fair *fair,
					     unsigned long now,
					     u32 solo_limit,
					     u32 shared_limit)
{
	return centauri_tx_rx_active(fair, now) ? shared_limit : solo_limit;
}

/*
 * Cap the driver-side FIFO between net_transmit() and ring 25 so excess frames
 * wait in the qdisc (fq_codel) instead of piling up behind bulk uploads. While
 * the firmware ring is empty a burst may fill up to @max_queue; once firmware
 * approaches @cap, keep only @headroom frames buffered in the driver.
 */
static inline unsigned int centauri_tx_queue_limit(u32 inflight, u32 cap,
						   unsigned int max_queue,
						   unsigned int headroom)
{
	u32 budget = cap + headroom;

	if (inflight >= budget)
		return 1;
	return clamp_t(unsigned int, budget - inflight, 1, max_queue);
}

#endif
