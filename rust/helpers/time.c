// SPDX-License-Identifier: GPL-2.0

#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>

__rust_helper void rust_helper_fsleep(unsigned long usecs)
{
	fsleep(usecs);
}

__rust_helper ktime_t rust_helper_ktime_get_real(void)
{
	return ktime_get_real();
}

__rust_helper ktime_t rust_helper_ktime_get_boottime(void)
{
	return ktime_get_boottime();
}

__rust_helper ktime_t rust_helper_ktime_get_clocktai(void)
{
	return ktime_get_clocktai();
}

__rust_helper s64 rust_helper_ktime_to_us(const ktime_t kt)
{
	return ktime_to_us(kt);
}

__rust_helper s64 rust_helper_ktime_to_ms(const ktime_t kt)
{
	return ktime_to_ms(kt);
}

__rust_helper void rust_helper_udelay(unsigned long usec)
{
	udelay(usec);
}

__rust_helper bool rust_helper_hrtimer_is_queued(struct hrtimer *timer)
{
	return hrtimer_is_queued(timer);
}

__rust_helper ktime_t
rust_helper_hrtimer_expires_remaining(const struct hrtimer *timer)
{
	return hrtimer_expires_remaining(timer);
}

__rust_helper u64 rust_helper_hrtimer_forward_now(struct hrtimer *timer,
						  ktime_t interval)
{
	return hrtimer_forward_now(timer, interval);
}

__rust_helper void rust_helper_usleep_range(unsigned long min, unsigned long max)
{
	usleep_range(min, max);
}
