// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Touch ID sensor busy state.
 *
 * On MacBooks the Touch ID sensor is the cap of the power key, so a finger
 * pressed a little too hard during a match also presses the power key. macOS
 * ignores the key while Touch ID reads and for a moment after. The SEP driver
 * marks each sensor capture here (verify, identify, enrolment, a security key
 * touch), and the SMC input driver drops a power key press that comes in
 * during one or within APPLE_TOUCHID_GRACE_MS of its end, so the desktop
 * never sees it and does not lock, suspend or power off.
 *
 * Built in, so that the SEP and SMC input drivers, either of which may be a
 * module, use it without depending on each other.
 */

#include <kunit/static_stub.h>
#include <linux/apple-touchid.h>
#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/export.h>
#include <linux/ktime.h>

static atomic_t touchid_captures = ATOMIC_INIT(0);
static atomic64_t touchid_last_end_ns = ATOMIC64_INIT(0);

void apple_touchid_busy_begin(void)
{
	atomic_inc(&touchid_captures);
}
EXPORT_SYMBOL_GPL(apple_touchid_busy_begin);

void apple_touchid_busy_end(void)
{
	atomic64_set(&touchid_last_end_ns, ktime_get_ns());
	/* Release: whoever sees the count drop also sees the end time. */
	WARN_ON_ONCE(atomic_dec_return_release(&touchid_captures) < 0);
}
EXPORT_SYMBOL_GPL(apple_touchid_busy_end);

/*
 * @at_ns (CLOCK_MONOTONIC) may be earlier than the last end: a press received
 * while the capture still ran and handled after it ended.
 */
static bool touchid_busy_at(int captures, u64 last_end_ns, u64 at_ns)
{
	if (captures > 0)
		return true;
	if (!last_end_ns)
		return false;
	return (s64)(at_ns - last_end_ns) < (s64)APPLE_TOUCHID_GRACE_MS * NSEC_PER_MSEC;
}

/**
 * apple_touchid_busy - whether a power key press at @at_ns belongs to Touch ID
 * @at_ns: CLOCK_MONOTONIC time the press was received
 *
 * Return: true while a sensor capture runs and for APPLE_TOUCHID_GRACE_MS
 * after the last one ended.
 */
bool apple_touchid_busy(u64 at_ns)
{
	int captures;

	KUNIT_STATIC_STUB_REDIRECT(apple_touchid_busy, at_ns);

	captures = atomic_read_acquire(&touchid_captures);
	return touchid_busy_at(captures, atomic64_read(&touchid_last_end_ns), at_ns);
}
EXPORT_SYMBOL_GPL(apple_touchid_busy);

#if IS_ENABLED(CONFIG_APPLE_TOUCHID_BUSY_KUNIT_TEST)
#include "touchid_busy_test.c"
#endif
