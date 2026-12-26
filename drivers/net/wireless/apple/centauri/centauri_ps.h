/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CENTAURI_PS_H
#define _CENTAURI_PS_H

#include <linux/bits.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/types.h>

/*
 * Dynamic power-save hold policy shared by apple_centauri and
 * apple_centauri_t6050.
 *
 * Firmware power save (command 7, mode 0) dozes between beacons. Hold it off
 * (mode 3) during:
 *  - interactive exchanges: unicast traffic in both directions within
 *    PS_WINDOW, or >= 2 outbound unicast TX frames within PS_WINDOW (such as
 *    parallel DNS or TCP connection setup, without waking on lone 1 Hz
 *    one-way keepalives), held for PS_EXCHANGE_TIME (400 ms);
 *  - volume bursts: PS_BUSY_FRAMES (48) in one direction within PS_WINDOW
 *    (192 frames/s), held for PS_IDLE_TIME (2 s) and renewed while total
 *    traffic stays at or above PS_IDLE_FRAMES (128 frames/s).
 *
 * PS_IDLE_FRAMES governs burst holds so sustained background traffic below
 * 128 frames/s lets a two-second hold release cleanly once a burst ends,
 * while PS_EXCHANGE_TIME spans beacon intervals, typing cadences, and
 * sequential WAN handshakes without thrashing firmware command 7.
 */
#define PS_WINDOW		(HZ / 4)
#define PS_BUSY_FRAMES		48
#define PS_IDLE_FRAMES		128
#define PS_IDLE_TIME		(2 * HZ)
#define PS_SAMPLE		(HZ / 2)
#define PS_EXCHANGE_TIME	msecs_to_jiffies(400)

#define PS_EXCHANGE		BIT(0)
#define PS_BURST		BIT(1)

struct centauri_wifi_ps_window {
	unsigned long start, last_unicast;
	unsigned int frames, gen;
};

struct centauri_wifi_ps_hold {
	unsigned long frames, sampled_at, until;
	bool long_hold;
};

static inline int centauri_ps_activity(struct centauri_wifi_ps_window *window,
				       const struct centauri_wifi_ps_window *other,
				       unsigned int gen, unsigned long now,
				       unsigned int frames, bool unicast,
				       bool tx_pair)
{
	unsigned long stamp = now ?: 1;
	bool exchange = false;

	if (unicast) {
		unsigned long prev = window->last_unicast;
		unsigned long last;

		/*
		 * Each direction owns its timestamp. A simultaneous unrelated
		 * packet can be missed; this hint never nests the ring locks.
		 */
		WRITE_ONCE(window->last_unicast, stamp);
		last = READ_ONCE(other->last_unicast);
		exchange = (last && stamp - last <= PS_WINDOW) ||
			   (tx_pair && prev && stamp - prev <= PS_WINDOW);
	}
	if (window->gen != gen || time_after(now, window->start + PS_WINDOW)) {
		window->start = now;
		window->frames = 0;
		window->gen = gen;
	}
	window->frames += frames;
	if (window->frames < PS_BUSY_FRAMES)
		return exchange ? PS_EXCHANGE : 0;
	window->frames = 0;
	return PS_BURST;
}

/*
 * Hold off power save across interactive exchanges (PS_EXCHANGE_TIME) and
 * sustained bursts (PS_IDLE_TIME). Only a volume burst enables rate-based
 * renewal; a lone exchange never extends a two-second hold.
 */
static inline unsigned long
centauri_ps_delay(struct centauri_wifi_ps_hold *hold, bool suppressed,
		  const struct centauri_wifi_ps_window *rx,
		  const struct centauri_wifi_ps_window *tx,
		  unsigned long now, unsigned long frames, int activity)
{
	unsigned long elapsed = now - hold->sampled_at;

	if (!suppressed) {
		hold->long_hold = false;
		hold->until = now;
	}
	if ((activity & PS_BURST) ||
	    (hold->long_hold && elapsed &&
	     (frames - hold->frames) * HZ >= PS_IDLE_FRAMES * elapsed)) {
		hold->long_hold = true;
		hold->until = now + PS_IDLE_TIME;
	} else if (activity & PS_EXCHANGE) {
		unsigned long stamp = now ?: 1;
		unsigned long rx_last = READ_ONCE(rx->last_unicast);
		unsigned long tx_last = READ_ONCE(tx->last_unicast);
		unsigned long age = PS_EXCHANGE_TIME;

		/* Include time spent waiting for the worker or the mutex. */
		if (rx_last)
			age = min(age, time_after(rx_last, stamp) ? 0UL : stamp - rx_last);
		if (tx_last)
			age = min(age, time_after(tx_last, stamp) ? 0UL : stamp - tx_last);
		if (age < PS_EXCHANGE_TIME &&
		    time_after(now + PS_EXCHANGE_TIME - age, hold->until)) {
			hold->long_hold = false;
			hold->until = now + PS_EXCHANGE_TIME - age;
		}
	}
	if (time_before(now, hold->until))
		return min(PS_SAMPLE, hold->until - now);
	return 0;
}

#endif /* _CENTAURI_PS_H */
