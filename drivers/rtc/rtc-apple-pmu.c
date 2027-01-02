// SPDX-License-Identifier: GPL-2.0-only
/* Apple PMU clock and retained-power alarm. */

#include <linux/bitops.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_wakeirq.h>
#include <linux/regmap.h>
#include <linux/rtc.h>
#include <linux/slab.h>
#include <linux/soc/apple/sleep.h>
#include <linux/suspend.h>
#include <linux/unaligned.h>
#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/nvmem-provider.h>
#include <linux/workqueue.h>
#endif

#define APPLE_PMU_RTC_ARM		BIT(6)
#define APPLE_PMU_RTC_ALARM		BIT(0)
#define APPLE_PMU_RTC_HZ_SHIFT	16
/* The suspend-to-idle limit, where the alarm is all that wakes the system. */
#define APPLE_PMU_RTC_MAX_DELAY	3600
/*
 * Firmware leaves unscheduled comparators near the end of 32-bit time, either
 * at the top of the 32-bit raw comparator or near 2^32 - 1 day in wall-clock
 * seconds (early 2106, e.g. 0xfffeae80 = 2^32 - 86400 on Baku/J700). Cap
 * validation to APPLE_PMU_RTC_MAX_DELAY inside either window on PMUs with a
 * wider max_delay so probe disarms boot sentinels and set_alarm() and
 * alarm_enable() enforce the exact same reserved ranges.
 */
#define APPLE_PMU_RTC_SENTINEL_MIN	(U32_MAX - APPLE_PMU_RTC_MAX_DELAY)
#define APPLE_PMU_RTC_WALL_SENTINEL_MIN	((s64)U32_MAX - 86400 - APPLE_PMU_RTC_MAX_DELAY)
#define APPLE_PMU_RTC_WALL_SENTINEL_MAX	((s64)U32_MAX + APPLE_PMU_RTC_MAX_DELAY)
/*
 * How long a firmware sleep's entry may take besides the SMC's waits: about 1 s was measured on
 * a T6020. alarmtimer_suspend() leaves the same 2 s before its own timers.
 */
#define APPLE_PMU_RTC_ENTRY_MS	2000

/*
 * Register offsets within the PMIC's SPMI RTC block, plus the historical
 * default block base for devicetrees that omit apple,rtc-base. The counter
 * is six bytes at 65536 Hz; the comparator is four bytes of whole counter
 * seconds.
 */
struct apple_pmu_rtc_hw {
	u16 base;
	u16 control;
	u16 counter;
	u16 compare;
	u16 mask;
	u16 event;
	u8 event_bit;
	u8 control_event_bit;
	u8 monitor_bit;
	bool offset_in_seconds;
	/* How far ahead an alarm may be, in seconds */
	u32 max_delay;
};

static const struct apple_pmu_rtc_hw apple_pmu_rtc_baku = {
	.base = 0xf800,
	.control = 0x00,
	.counter = 0x02,
	.compare = 0x08,
	.mask = 0x0e,
	.event = 0x0c,
	.event_bit = BIT(0),
	.offset_in_seconds = true,
	/* As far as the comparator reaches: macOS's own deep-sleep wakes use it. */
	.max_delay = U32_MAX,
};

static const struct apple_pmu_rtc_hw apple_pmu_rtc_abbey = {
	.base = 0x2000,
	.control = 0x00,
	.counter = 0x02,
	.compare = 0x08,
	.mask = 0x0e,
	.event = 0x00,
	.event_bit = BIT(1),
	.monitor_bit = BIT(0),
	/* As far as the comparator reaches: macOS's own deep-sleep wakes use it. */
	.max_delay = U32_MAX,
};

/*
 * M1 (t8103, Sera at 0xd000): Baku's layout with the offset in 1/32768 s
 * and firmware-driven deep sleep wakes via the PMU RTC.
 */
static const struct apple_pmu_rtc_hw apple_pmu_rtc_sera = {
	.base = 0xd000,
	.control = 0x00,
	.counter = 0x02,
	.compare = 0x08,
	.mask = 0x0e,
	.event = 0x0c,
	.event_bit = BIT(0),
	.monitor_bit = BIT(0),
	/* As far as the comparator reaches: firmware-driven deep sleep wakes use it. */
	.max_delay = U32_MAX,
};

/*
 * M2 (t8112, Stowe at 0xf800) and M3 (t8122): Baku's layout with the offset
 * in 1/32768 s and firmware-driven deep sleep wakes via the PMU RTC.
 */
static const struct apple_pmu_rtc_hw apple_pmu_rtc_stowe = {
	.base = 0xf800,
	.control = 0x00,
	.counter = 0x02,
	.compare = 0x08,
	.mask = 0x0e,
	.event = 0x0c,
	.event_bit = BIT(0),
	.monitor_bit = BIT(0),
	/* As far as the comparator reaches: firmware-driven deep sleep wakes use it. */
	.max_delay = U32_MAX,
};

/* M1 Pro, Max and Ultra (t600x), offset in 1/32768 s */
static const struct apple_pmu_rtc_hw apple_pmu_rtc_maverick = {
	.base = 0x1400,
	.control = 0x01,
	.counter = 0x06,
	.compare = 0x0c,
	.mask = 0xc2,
	.event = 0xc0,
	.event_bit = BIT(0),
	.control_event_bit = BIT(1),
	.monitor_bit = BIT(0),
	.max_delay = APPLE_PMU_RTC_MAX_DELAY,
};

struct apple_pmu_rtc {
	const struct apple_pmu_rtc_hw *hw;
	u16 base;
	struct regmap *map;
	struct nvmem_cell *offset;
	struct rtc_device *clock;
	/* Serialize comparator updates and interrupt acknowledgment. */
	struct mutex transaction;
	int interrupt;
	bool irq_enabled;
	bool io_failed;
};

static u16 apple_pmu_rtc_reg(const struct apple_pmu_rtc *rtc, u16 offset)
{
	return rtc->base + offset;
}

static int apple_pmu_rtc_counter(struct apple_pmu_rtc *rtc, u64 *ticks)
{
	u8 count[8] = {};
	int error;

	error = regmap_bulk_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->counter),
				 count, 6);
	if (error)
		return error;
	*ticks = get_unaligned_le64(count);
	return 0;
}

/* Return the offset in 1/65536 second units, matching the PMU counter. */
static int apple_pmu_rtc_offset(struct apple_pmu_rtc *rtc, s64 *ticks)
{
	__le64 raw = 0;
	u64 offset;
	size_t bytes;
	void *value;

#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_pmu_rtc_offset, rtc, ticks);
#endif
	/* The SMC RTC can update this cell, so do not cache it at probe. */
	value = nvmem_cell_read(rtc->offset, &bytes);
	if (IS_ERR(value))
		return PTR_ERR(value);
	if (bytes != (rtc->hw->offset_in_seconds ? 8 : 6)) {
		kfree(value);
		return -EINVAL;
	}
	memcpy(&raw, value, bytes);
	kfree(value);
	offset = le64_to_cpu(raw);
	/*
	 * Nothing has been stored yet: the counter alone is the time since
	 * the PMU first powered up, not the wall-clock time.
	 */
	if (!offset)
		return -EINVAL;
	if (rtc->hw->offset_in_seconds) {
		if (offset > RTC_TIMESTAMP_END_9999 - U32_MAX)
			return -ERANGE;
		*ticks = offset << APPLE_PMU_RTC_HZ_SHIFT;
	} else {
		/* Abbey stores a signed 48-bit offset in 1/32768 seconds. */
		*ticks = sign_extend64(offset, 47) * 2;
	}
	return 0;
}

static int apple_pmu_rtc_read_time(struct device *dev, struct rtc_time *time)
{
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);
	u64 counter;
	s64 epoch, secs;
	int error;

	guard(mutex)(&rtc->transaction);
	error = apple_pmu_rtc_offset(rtc, &epoch);
	if (error)
		return error;
	error = apple_pmu_rtc_counter(rtc, &counter);
	if (error)
		return error;
	secs = ((s64)counter + epoch) >> APPLE_PMU_RTC_HZ_SHIFT;
	if (secs < 0 || secs > RTC_TIMESTAMP_END_9999)
		return -ERANGE;
	rtc_time64_to_tm(secs, time);
	return 0;
}

/*
 * Baku's offset is in whole seconds, and this sets it as the SMC RTC does: the
 * counter rounded to the nearest second, so the clock is at most half a second off.
 */
static int apple_pmu_rtc_set_time(struct device *dev, struct rtc_time *time)
{
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);
	__le64 value;
	u64 counter;
	s64 offset;
	int error;

	guard(mutex)(&rtc->transaction);
	error = apple_pmu_rtc_counter(rtc, &counter);
	if (error)
		return error;
	offset = rtc_tm_to_time64(time) -
		 (s64)((counter + BIT(APPLE_PMU_RTC_HZ_SHIFT - 1)) >> APPLE_PMU_RTC_HZ_SHIFT);
	/* Zero is the unset sentinel, so refuse to store it. */
	if (offset <= 0 || offset > RTC_TIMESTAMP_END_9999 - U32_MAX)
		return -ERANGE;
	value = cpu_to_le64(offset);
	error = nvmem_cell_write(rtc->offset, &value, sizeof(value));
	return error < 0 ? error : 0;
}

/* All comparator/control accesses are serialized with the IRQ thread. */
static int apple_pmu_rtc_ack_alarm(struct apple_pmu_rtc *rtc)
{
	unsigned int control = 0;
	int error;

	/*
	 * The event is W1C. Abbey shares the byte with ARM and MONITOR;
	 * the other PMUs have a dedicated event register. Preserve the control bits
	 * when acknowledging, rather than writing only the event bit.
	 */
	if (rtc->hw->event == rtc->hw->control) {
		error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->event), &control);
		if (error)
			return error;
	}
	return regmap_write(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->event), control | rtc->hw->event_bit);
}

static int apple_pmu_rtc_arm(struct apple_pmu_rtc *rtc, bool enable)
{
	unsigned int control;
	int error;

	error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->control), &control);
	if (error)
		return error;
	/* Do not acknowledge a shared W1C event as a side effect of RMW. */
	if (rtc->hw->event == rtc->hw->control)
		control &= ~rtc->hw->event_bit;
	/* Maverick clears its additional fired latch when this bit is zero. */
	control &= ~rtc->hw->control_event_bit;
	control &= ~APPLE_PMU_RTC_ARM;
	if (enable)
		control |= APPLE_PMU_RTC_ARM;
	control |= rtc->hw->monitor_bit;
	return regmap_write(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->control), control);
}

static int apple_pmu_rtc_stop_alarm(struct apple_pmu_rtc *rtc)
{
	int error;

	error = regmap_update_bits(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->mask),
				   APPLE_PMU_RTC_ALARM, APPLE_PMU_RTC_ALARM);
	if (error)
		return error;
	error = apple_pmu_rtc_arm(rtc, false);
	if (error)
		return error;
	return apple_pmu_rtc_ack_alarm(rtc);
}

static int apple_pmu_rtc_start_alarm(struct apple_pmu_rtc *rtc)
{
	int error;

	error = apple_pmu_rtc_ack_alarm(rtc);
	if (!error)
		error = regmap_update_bits(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->mask),
					   APPLE_PMU_RTC_ALARM, 0);
	if (!error)
		error = apple_pmu_rtc_arm(rtc, true);
	if (error)
		apple_pmu_rtc_stop_alarm(rtc);
	return error;
}

static int apple_pmu_rtc_validate_alarm(struct apple_pmu_rtc *rtc, u64 comparator,
					const s64 *epoch)
{
	u64 counter, delta;
	s64 off = 0, now, alarm_sec = 0;
	u32 max_delay = rtc->hw->max_delay;
	bool have_off = false;
	int error;

	error = apple_pmu_rtc_counter(rtc, &counter);
	if (error)
		return error;
	if (comparator <= (counter >> APPLE_PMU_RTC_HZ_SHIFT))
		return -ETIME;
	delta = comparator - (counter >> APPLE_PMU_RTC_HZ_SHIFT);
	if (delta <= max_delay && delta <= (u32)APPLE_PMU_RTC_MAX_DELAY)
		return 0;
	if (max_delay > APPLE_PMU_RTC_MAX_DELAY) {
		if (comparator >= APPLE_PMU_RTC_SENTINEL_MIN) {
			max_delay = APPLE_PMU_RTC_MAX_DELAY;
		} else {
			if (epoch) {
				off = *epoch;
			} else {
				error = apple_pmu_rtc_offset(rtc, &off);
				if (error)
					return error;
			}
			have_off = true;
			alarm_sec = (s64)comparator + (off >> APPLE_PMU_RTC_HZ_SHIFT);
			if (alarm_sec >= APPLE_PMU_RTC_WALL_SENTINEL_MIN &&
			    alarm_sec <= APPLE_PMU_RTC_WALL_SENTINEL_MAX)
				max_delay = APPLE_PMU_RTC_MAX_DELAY;
		}
	}
	if (delta <= max_delay)
		return 0;
	/*
	 * Fractional counter+offset carry shifts read_time() up by at most one
	 * second relative to (counter >> 16) + (offset >> 16), so only a
	 * comparator at max_delay + 1 on a sub-second-offset PMU needs the
	 * offset to check against read_time() + max_delay.
	 */
	if (rtc->hw->offset_in_seconds || delta > (u64)max_delay + 1)
		return -ERANGE;
	if (!have_off) {
		if (epoch) {
			off = *epoch;
		} else {
			error = apple_pmu_rtc_offset(rtc, &off);
			if (error)
				return error;
		}
		alarm_sec = (s64)comparator + (off >> APPLE_PMU_RTC_HZ_SHIFT);
	}
	now = ((s64)counter + off) >> APPLE_PMU_RTC_HZ_SHIFT;
	if (alarm_sec - now > max_delay)
		return -ERANGE;
	return 0;
}

static int apple_pmu_rtc_read_alarm(struct device *dev, struct rtc_wkalrm *alarm)
{
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);
	unsigned int control, event, mask;
	__le32 comparator;
	s64 epoch, secs;
	int error;

	guard(mutex)(&rtc->transaction);
	error = apple_pmu_rtc_offset(rtc, &epoch);
	if (error)
		return error;
	error = regmap_bulk_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->compare),
				 &comparator, sizeof(comparator));
	if (!error)
		error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->control), &control);
	if (!error)
		error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->event), &event);
	if (!error)
		error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->mask), &mask);
	if (error)
		return error;
	secs = (epoch >> APPLE_PMU_RTC_HZ_SHIFT) + le32_to_cpu(comparator);
	if (secs < 0 || secs > RTC_TIMESTAMP_END_9999)
		return -ERANGE;
	rtc_time64_to_tm(secs, &alarm->time);
	alarm->enabled = (control & APPLE_PMU_RTC_ARM) && !(mask & APPLE_PMU_RTC_ALARM);
	alarm->pending = !!(event & rtc->hw->event_bit);
	return 0;
}

static int apple_pmu_rtc_set_alarm(struct device *dev, struct rtc_wkalrm *alarm)
{
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);
	__le32 comparator, readback;
	s64 epoch, deadline;
	int error;

	guard(mutex)(&rtc->transaction);
	if (rtc->io_failed)
		return -EIO;
	error = apple_pmu_rtc_offset(rtc, &epoch);
	if (error)
		return error;
	/* Rounding the offset down lets fractional offsets fire up to 1 s late. */
	deadline = rtc_tm_to_time64(&alarm->time) - (epoch >> APPLE_PMU_RTC_HZ_SHIFT);
	if (deadline < 0 || deadline > U32_MAX)
		return -ERANGE;
	error = apple_pmu_rtc_validate_alarm(rtc, deadline, &epoch);
	if (error)
		return error;
	error = apple_pmu_rtc_stop_alarm(rtc);
	if (error)
		return error;
	comparator = cpu_to_le32(deadline);
	error = regmap_bulk_write(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->compare),
				  &comparator, sizeof(comparator));
	if (error)
		return error;
	error = regmap_bulk_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->compare),
				 &readback, sizeof(readback));
	if (error)
		return error;
	if (readback != comparator)
		return -EIO;
	if (alarm->enabled)
		return apple_pmu_rtc_start_alarm(rtc);
	return 0;
}

static int apple_pmu_rtc_alarm_enable(struct device *dev, unsigned int enable)
{
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);
	__le32 comparator;
	int error;

	guard(mutex)(&rtc->transaction);
	if (!enable)
		return apple_pmu_rtc_stop_alarm(rtc);
	if (rtc->io_failed)
		return -EIO;
	error = regmap_bulk_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->compare),
				 &comparator, sizeof(comparator));
	if (error)
		return error;
	error = apple_pmu_rtc_validate_alarm(rtc, le32_to_cpu(comparator), NULL);
	return error ?: apple_pmu_rtc_start_alarm(rtc);
}

static void apple_pmu_rtc_irq_disable_nosync(int irq)
{
#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_pmu_rtc_irq_disable_nosync, irq);
#endif
	disable_irq_nosync(irq);
}

static irqreturn_t apple_pmu_rtc_interrupt(int irq, void *context)
{
	struct device *dev = context;
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);
	unsigned int event;
	int error;

	mutex_lock(&rtc->transaction);
	error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->event), &event);
	if (!error && (event & rtc->hw->event_bit))
		error = apple_pmu_rtc_stop_alarm(rtc);
	if (error) {
		rtc->io_failed = true;
		if (rtc->irq_enabled) {
			rtc->irq_enabled = false;
			apple_pmu_rtc_irq_disable_nosync(irq);
		}
	}
	mutex_unlock(&rtc->transaction);
	if (error) {
		dev_err(dev, "cannot acknowledge RTC interrupt: %d\n", error);
		pm_wakeup_dev_event(dev, 0, true);
		return IRQ_HANDLED;
	}
	if (!(event & rtc->hw->event_bit))
		return IRQ_NONE;
	if (device_may_wakeup(dev))
		pm_wakeup_dev_event(dev, 0, true);
	rtc_update_irq(rtc->clock, 1, RTC_IRQF | RTC_AF);
	return IRQ_HANDLED;
}

/*
 * Firmware leaves the alarm armed even when it has no wake scheduled, with
 * the comparator set close to the end of 32-bit time. Keep an alarm that is
 * still pending within the supported range, so that the RTC core picks it
 * up at registration, and disarm anything else.
 */
static int apple_pmu_rtc_init_alarm(struct apple_pmu_rtc *rtc)
{
	unsigned int control, mask;
	__le32 comparator;
	int error;

	error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->control), &control);
	if (!error)
		error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->mask), &mask);
	if (!error)
		error = regmap_bulk_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->compare),
					 &comparator, sizeof(comparator));
	if (error)
		return error;
	if ((control & APPLE_PMU_RTC_ARM) && !(mask & APPLE_PMU_RTC_ALARM)) {
		error = apple_pmu_rtc_validate_alarm(rtc, le32_to_cpu(comparator), NULL);
		if (!error)
			return 0;
		if (error != -ETIME && error != -ERANGE && error != -EINVAL)
			return error;
	}
	return apple_pmu_rtc_stop_alarm(rtc);
}

/* The others' offsets are set through the SMC RTC. */
static const struct rtc_class_ops apple_pmu_rtc_ops = {
	.read_time = apple_pmu_rtc_read_time,
	.read_alarm = apple_pmu_rtc_read_alarm,
	.set_alarm = apple_pmu_rtc_set_alarm,
	.alarm_irq_enable = apple_pmu_rtc_alarm_enable,
};

static const struct rtc_class_ops apple_pmu_rtc_seconds_ops = {
	.read_time = apple_pmu_rtc_read_time,
	.set_time = apple_pmu_rtc_set_time,
	.read_alarm = apple_pmu_rtc_read_alarm,
	.set_alarm = apple_pmu_rtc_set_alarm,
	.alarm_irq_enable = apple_pmu_rtc_alarm_enable,
};

static bool apple_pmu_rtc_restored_cold(void)
{
#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_pmu_rtc_restored_cold);
#endif
	return pm_hibernate_restored_cold() > 0;
}

static int apple_pmu_rtc_restore(struct device *dev)
{
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);
	int error;

	if (!apple_pmu_rtc_restored_cold())
		return 0;

	guard(mutex)(&rtc->transaction);
	if (rtc->io_failed)
		return 0;
	error = apple_pmu_rtc_init_alarm(rtc);
	if (error)
		dev_err(dev, "cannot reinitialize RTC alarm after hibernation restore: %d\n",
			error);
	return error;
}

static int apple_pmu_rtc_prepare(struct device *dev)
{
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);

	guard(mutex)(&rtc->transaction);
	if (rtc->io_failed)
		return -EBUSY;
	/*
	 * A firmware-driven suspend programs the wake sources itself, and the
	 * alarm stays armed in the PMU, which stays powered. Only a sleep state
	 * without either has no way to bring the alarm back. Hibernation has no
	 * suspend target: the machine wakes from it by a cold boot, which needs
	 * nothing from the alarm.
	 */
	if (pm_suspend_target_state != PM_SUSPEND_ON &&
	    pm_suspend_target_state != PM_SUSPEND_TO_IDLE && !pm_suspend_via_firmware())
		return -EBUSY;
	return 0;
}

static int apple_pmu_rtc_check_due_locked(struct apple_pmu_rtc *rtc,
					  unsigned int smc_ms)
{
	unsigned int control, mask;
	__le32 comparator;
	u64 counter, due, limit;
	int error;

	if (rtc->io_failed)
		return -EBUSY;
	error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->control), &control);
	if (!error)
		error = regmap_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->mask), &mask);
	if (!error)
		error = regmap_bulk_read(rtc->map, apple_pmu_rtc_reg(rtc, rtc->hw->compare),
					 &comparator, sizeof(comparator));
	if (!error)
		error = apple_pmu_rtc_counter(rtc, &counter);
	if (error)
		return error;
	if (!(control & APPLE_PMU_RTC_ARM) || (mask & APPLE_PMU_RTC_ALARM))
		return 0;
	due = (u64)le32_to_cpu(comparator) << APPLE_PMU_RTC_HZ_SHIFT;
	limit = ((u64)(APPLE_PMU_RTC_ENTRY_MS + smc_ms) << APPLE_PMU_RTC_HZ_SHIFT) / MSEC_PER_SEC;
	/* An alarm whose time has come already is the interrupt's. */
	return due > counter && due - counter < limit ? -EBUSY : 0;
}

/*
 * The end of a firmware sleep's entry runs with interrupts off, and its commit clears what the
 * PMU raised meanwhile, so an alarm that fires there never wakes the system. Refuse the sleep
 * if that can happen. Not in suspend_late: T6020's PMP stops there and stays stopped if the
 * sleep is refused after that. The alarmtimer device is a child of the RTC's, so an alarm it
 * sets for this sleep is set by now.
 */
static int apple_pmu_rtc_suspend(struct device *dev)
{
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);
	int error;

	guard(mutex)(&rtc->transaction);
	if (rtc->io_failed)
		return -EBUSY;
	if (!pm_suspend_via_firmware() || !device_may_wakeup(dev))
		return 0;
	error = apple_pmu_rtc_check_due_locked(rtc, apple_sleep_smc_entry_ms());
	if (error == -EBUSY)
		dev_info(dev, "sleep refused: the alarm may be due before it is entered\n");
	return error;
}

static const struct dev_pm_ops apple_pmu_rtc_pm = {
	.prepare = apple_pmu_rtc_prepare,
	.suspend = apple_pmu_rtc_suspend,
	.restore = apple_pmu_rtc_restore,
};

static void apple_pmu_rtc_irq_enable(int irq)
{
#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_pmu_rtc_irq_enable, irq);
#endif
	enable_irq(irq);
}

static void apple_pmu_rtc_irq_disable(int irq)
{
#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_pmu_rtc_irq_disable, irq);
#endif
	disable_irq(irq);
}

static void apple_pmu_rtc_irq_sync(int irq)
{
#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_pmu_rtc_irq_sync, irq);
#endif
	synchronize_irq(irq);
}

static int apple_pmu_rtc_register_device(struct rtc_device *rtc)
{
#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_pmu_rtc_register_device, rtc);
#endif
	return devm_rtc_register_device(rtc);
}

static void apple_pmu_rtc_release(void *context)
{
	struct device *dev = context;
	struct apple_pmu_rtc *rtc = dev_get_drvdata(dev);

	if (rtc->interrupt > 0) {
		bool was_enabled;

		mutex_lock(&rtc->transaction);
		was_enabled = rtc->irq_enabled;
		rtc->irq_enabled = false;
		mutex_unlock(&rtc->transaction);

		if (was_enabled)
			apple_pmu_rtc_irq_disable(rtc->interrupt);
		else
			apple_pmu_rtc_irq_sync(rtc->interrupt);
		dev_pm_clear_wake_irq(dev);
	}
	mutex_lock(&rtc->transaction);
	if (apple_pmu_rtc_stop_alarm(rtc))
		dev_err(dev, "cannot disable RTC alarm on removal\n");
	mutex_unlock(&rtc->transaction);
	device_init_wakeup(dev, false);
}

static int apple_pmu_rtc_activate(struct device *dev, struct apple_pmu_rtc *rtc)
{
	int error;

	error = devm_add_action_or_reset(dev, apple_pmu_rtc_release, dev);
	if (error)
		return error;
	error = apple_pmu_rtc_register_device(rtc->clock);
	if (error)
		return error;
	if (rtc->interrupt > 0) {
		mutex_lock(&rtc->transaction);
		rtc->irq_enabled = true;
		mutex_unlock(&rtc->transaction);
		apple_pmu_rtc_irq_enable(rtc->interrupt);
	}
	return 0;
}

static u16 apple_pmu_rtc_span(const struct apple_pmu_rtc_hw *hw)
{
	u16 end = hw->control + 1;

	end = max_t(u16, end, hw->counter + 6);
	end = max_t(u16, end, hw->compare + 4);
	end = max_t(u16, end, hw->mask + 1);
	end = max_t(u16, end, hw->event + 1);
	return end;
}

static int apple_pmu_rtc_parse_base(struct device *dev, struct apple_pmu_rtc *rtc)
{
	u32 base;
	u16 span = apple_pmu_rtc_span(rtc->hw);
	int error;

	error = of_property_read_u32(dev->of_node, "apple,rtc-base", &base);
	if (!error) {
		if (base > 0xffff || (u64)base + span > 0x10000)
			return dev_err_probe(dev, -EINVAL,
					     "invalid apple,rtc-base %#x (span %#x)\n",
					     base, span);
		rtc->base = base;
		return 0;
	}
	if (error == -EINVAL) {
		rtc->base = rtc->hw->base;
		return 0;
	}
	return dev_err_probe(dev, error, "failed to read apple,rtc-base\n");
}

static int apple_pmu_rtc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_pmu_rtc *rtc;
	int error;

	rtc = devm_kzalloc(dev, sizeof(*rtc), GFP_KERNEL);
	if (!rtc)
		return -ENOMEM;
	rtc->hw = of_device_get_match_data(dev);
	if (!rtc->hw)
		return -EINVAL;
	error = apple_pmu_rtc_parse_base(dev, rtc);
	if (error)
		return error;
	rtc->map = dev_get_regmap(dev->parent, NULL);
	if (!rtc->map)
		return dev_err_probe(dev, -EPROBE_DEFER, "PMIC regmap unavailable\n");
	rtc->offset = devm_nvmem_cell_get(dev, "rtc_offset");
	if (IS_ERR(rtc->offset))
		return dev_err_probe(dev, PTR_ERR(rtc->offset), "RTC offset unavailable\n");
	/*
	 * Optional. T6050's PMU has the alarm interrupt, but its generation 4 SPMI controller
	 * cannot be described as an interrupt controller yet, so the device tree does not name
	 * it. The host is then not told of an alarm while it runs; the armed alarm still wakes
	 * the SoC from a sleep.
	 */
	rtc->interrupt = platform_get_irq_optional(pdev, 0);
	if (rtc->interrupt < 0 && rtc->interrupt != -ENXIO)
		return rtc->interrupt;
	mutex_init(&rtc->transaction);
	platform_set_drvdata(pdev, rtc);
	rtc->clock = devm_rtc_allocate_device(dev);
	if (IS_ERR(rtc->clock))
		return PTR_ERR(rtc->clock);
	rtc->clock->ops = rtc->hw->offset_in_seconds ? &apple_pmu_rtc_seconds_ops :
						       &apple_pmu_rtc_ops;
	rtc->clock->range_min = 0;
	rtc->clock->range_max = RTC_TIMESTAMP_END_9999;
	rtc->clock->alarm_offset_max = rtc->hw->max_delay;
	clear_bit(RTC_FEATURE_UPDATE_INTERRUPT, rtc->clock->features);
	error = device_init_wakeup(dev, true);
	if (error)
		return error;
	/*
	 * Let the IRQ core wake the system before the thread acknowledges the
	 * alarm over the parent PMIC's SPMI regmap. Off-domain wake routing is
	 * still supplied by the platform sleep implementation.
	 */
	if (rtc->interrupt > 0) {
		error = devm_request_threaded_irq(dev, rtc->interrupt, NULL,
						  apple_pmu_rtc_interrupt,
						  IRQF_NO_AUTOEN | IRQF_ONESHOT,
						  dev_name(dev), dev);
		if (error)
			goto disable_wakeup;
		error = dev_pm_set_wake_irq(dev, rtc->interrupt);
		if (error)
			goto disable_wakeup;
	}
	error = apple_pmu_rtc_init_alarm(rtc);
	if (error)
		goto disable_wakeup;
	error = apple_pmu_rtc_activate(dev, rtc);
	if (error)
		return error;
	device_enable_async_suspend(dev);
	return 0;

disable_wakeup:
	dev_pm_clear_wake_irq(dev);
	device_init_wakeup(dev, false);
	return error;
}

static const struct of_device_id apple_pmu_rtc_match[] = {
	{ .compatible = "apple,t8140-pmu-rtc", .data = &apple_pmu_rtc_baku },
	/* Older device trees have only this name */
	{ .compatible = "apple,j700-pmu-rtc", .data = &apple_pmu_rtc_baku },
	{ .compatible = "apple,t6041-pmu-rtc", .data = &apple_pmu_rtc_abbey },
	{ .compatible = "apple,t8103-pmu-rtc", .data = &apple_pmu_rtc_sera },
	{ .compatible = "apple,t8112-pmu-rtc", .data = &apple_pmu_rtc_stowe },
	{ .compatible = "apple,t6000-pmu-rtc", .data = &apple_pmu_rtc_maverick },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_pmu_rtc_match);

static struct platform_driver apple_pmu_rtc_driver = {
	.probe = apple_pmu_rtc_probe,
	.driver = {
		.name = "apple-pmu-rtc",
		.of_match_table = apple_pmu_rtc_match,
		.pm = &apple_pmu_rtc_pm,
	},
};
module_platform_driver(apple_pmu_rtc_driver);

MODULE_AUTHOR("Eryk Wieliczko <github@wieliczko.ninja>");
MODULE_DESCRIPTION("Apple PMU RTC alarm with retained-power s2idle");
MODULE_LICENSE("GPL");

#if IS_ENABLED(CONFIG_RTC_DRV_APPLE_PMU_KUNIT_TEST)
struct apple_pmu_rtc_test_ctx {
	struct kunit *test;
	struct device *dev;
	struct apple_pmu_rtc *rtc;
	u8 regs[0x100];
	u8 nvmem[8];
	struct nvmem_cell_lookup lookup;
	int reg_error;
	int reg_dev_error;
	int irq_depth;
	int enable_calls;
	int disable_calls;
	int disable_nosync_calls;
	int sync_calls;
	bool rtc_registered;
	char log[128];
	size_t log_len;
	struct work_struct irq_work;
	bool race_irq_on_disable;
	bool restored_cold;
	unsigned int reg_ops;
	s64 offset_ticks;
};

static struct apple_pmu_rtc_test_ctx *apple_pmu_rtc_test_active;

static void apple_pmu_rtc_test_log(struct apple_pmu_rtc_test_ctx *ctx,
				   const char *what)
{
	ctx->log_len += scnprintf(ctx->log + ctx->log_len,
				  sizeof(ctx->log) - ctx->log_len,
				  "%s ", what);
}

static int apple_pmu_rtc_test_reg_read(void *context, unsigned int reg,
				       unsigned int *val)
{
	struct apple_pmu_rtc_test_ctx *ctx = context;
	unsigned int off = reg - ctx->rtc->base;

	ctx->reg_ops++;
	if (ctx->reg_error)
		return ctx->reg_error;
	if (off >= sizeof(ctx->regs))
		return -EINVAL;
	*val = ctx->regs[off];
	return 0;
}

static int apple_pmu_rtc_test_reg_write(void *context, unsigned int reg,
					unsigned int val)
{
	struct apple_pmu_rtc_test_ctx *ctx = context;
	unsigned int off = reg - ctx->rtc->base;

	ctx->reg_ops++;
	if (ctx->reg_error)
		return ctx->reg_error;
	if (off >= sizeof(ctx->regs))
		return -EINVAL;
	if (off == ctx->rtc->hw->event)
		ctx->regs[off] = (val & ~ctx->rtc->hw->event_bit) |
				 (ctx->regs[off] & ctx->rtc->hw->event_bit & ~val);
	else
		ctx->regs[off] = val;
	return 0;
}

static const struct regmap_config apple_pmu_rtc_test_regmap_cfg = {
	.reg_bits = 16,
	.val_bits = 8,
	.reg_read = apple_pmu_rtc_test_reg_read,
	.reg_write = apple_pmu_rtc_test_reg_write,
	.disable_locking = true,
};

static void apple_pmu_rtc_test_irq_work(struct work_struct *work)
{
	struct apple_pmu_rtc_test_ctx *ctx =
		container_of(work, struct apple_pmu_rtc_test_ctx, irq_work);

	apple_pmu_rtc_interrupt(ctx->rtc->interrupt, ctx->dev);
}

static void apple_pmu_rtc_test_stub_enable(int irq)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_active;

	ctx->enable_calls++;
	ctx->irq_depth++;
	apple_pmu_rtc_test_log(ctx, "irq_en");
}

static void apple_pmu_rtc_test_stub_disable(int irq)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_active;

	ctx->disable_calls++;
	ctx->irq_depth--;
	apple_pmu_rtc_test_log(ctx, "irq_dis");
	if (ctx->race_irq_on_disable) {
		ctx->race_irq_on_disable = false;
		/*
		 * Simulate an in-flight IRQ thread hitting an SPMI error while
		 * disable_irq() waits for it. If release() held rtc->transaction
		 * across disable_irq(), this would deadlock.
		 */
		schedule_work(&ctx->irq_work);
		flush_work(&ctx->irq_work);
	}
}

static void apple_pmu_rtc_test_stub_disable_nosync(int irq)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_active;

	ctx->disable_nosync_calls++;
	ctx->irq_depth--;
	apple_pmu_rtc_test_log(ctx, "irq_dis_nosync");
}

static void apple_pmu_rtc_test_stub_sync(int irq)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_active;

	ctx->sync_calls++;
	apple_pmu_rtc_test_log(ctx, "irq_sync");
}

static void apple_pmu_rtc_test_unreg_rtc(void *data)
{
	struct apple_pmu_rtc_test_ctx *ctx = data;

	ctx->rtc_registered = false;
	apple_pmu_rtc_test_log(ctx, "rtc_unreg");
}

static bool apple_pmu_rtc_test_stub_restored_cold(void)
{
	return apple_pmu_rtc_test_active->restored_cold;
}

static int apple_pmu_rtc_test_stub_offset(struct apple_pmu_rtc *rtc, s64 *ticks)
{
	*ticks = apple_pmu_rtc_test_active->offset_ticks;
	return 0;
}

static int apple_pmu_rtc_test_stub_reg_dev(struct rtc_device *rtc)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_active;
	int ret;

	if (ctx->reg_dev_error)
		return ctx->reg_dev_error;
	ret = devm_add_action_or_reset(ctx->dev, apple_pmu_rtc_test_unreg_rtc, ctx);
	if (ret)
		return ret;
	ctx->rtc_registered = true;
	apple_pmu_rtc_test_log(ctx, "rtc_reg");
	return 0;
}

static void apple_pmu_rtc_test_free_irq(void *data)
{
	struct apple_pmu_rtc_test_ctx *ctx = data;

	apple_pmu_rtc_test_log(ctx, "free_irq");
}

static struct apple_pmu_rtc_test_ctx *apple_pmu_rtc_test_setup(struct kunit *test,
							       int irq)
{
	struct apple_pmu_rtc_test_ctx *ctx;
	struct device *dev;
	struct apple_pmu_rtc *rtc;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	ctx->test = test;

	dev = kunit_device_register(test, "apple-pmu-rtc-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ctx->dev = dev;

	rtc = kunit_kzalloc(test, sizeof(*rtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, rtc);
	rtc->hw = &apple_pmu_rtc_sera;
	rtc->base = apple_pmu_rtc_sera.base;
	rtc->interrupt = irq;
	mutex_init(&rtc->transaction);
	ctx->rtc = rtc;

	rtc->map = devm_regmap_init(dev, NULL, ctx, &apple_pmu_rtc_test_regmap_cfg);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, rtc->map);

	/* Start with alarm armed so removal must disarm it. */
	ctx->regs[rtc->hw->control] = APPLE_PMU_RTC_ARM;
	ctx->regs[rtc->hw->mask] = 0;

	dev_set_drvdata(dev, rtc);
	KUNIT_ASSERT_EQ(test, device_init_wakeup(dev, true), 0);

	apple_pmu_rtc_test_active = ctx;
	kunit_activate_static_stub(test, apple_pmu_rtc_irq_enable,
				   apple_pmu_rtc_test_stub_enable);
	kunit_activate_static_stub(test, apple_pmu_rtc_irq_disable,
				   apple_pmu_rtc_test_stub_disable);
	kunit_activate_static_stub(test, apple_pmu_rtc_irq_disable_nosync,
				   apple_pmu_rtc_test_stub_disable_nosync);
	kunit_activate_static_stub(test, apple_pmu_rtc_irq_sync,
				   apple_pmu_rtc_test_stub_sync);
	kunit_activate_static_stub(test, apple_pmu_rtc_register_device,
				   apple_pmu_rtc_test_stub_reg_dev);
	kunit_activate_static_stub(test, apple_pmu_rtc_restored_cold,
				   apple_pmu_rtc_test_stub_restored_cold);
	return ctx;
}

static void apple_pmu_rtc_test_lifo_teardown(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);
	void *group;

	group = devres_open_group(ctx->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	KUNIT_ASSERT_EQ(test, devm_add_action_or_reset(ctx->dev,
						       apple_pmu_rtc_test_free_irq,
						       ctx), 0);
	KUNIT_ASSERT_EQ(test, apple_pmu_rtc_activate(ctx->dev, ctx->rtc), 0);
	KUNIT_EXPECT_TRUE(test, ctx->rtc_registered);
	KUNIT_EXPECT_TRUE(test, ctx->rtc->irq_enabled);
	KUNIT_EXPECT_EQ(test, ctx->irq_depth, 1);
	KUNIT_EXPECT_EQ(test, ctx->enable_calls, 1);

	devres_release_group(ctx->dev, group);

	KUNIT_EXPECT_STREQ(test, ctx->log,
			   "rtc_reg irq_en rtc_unreg irq_dis free_irq ");
	KUNIT_EXPECT_FALSE(test, ctx->rtc_registered);
	KUNIT_EXPECT_FALSE(test, ctx->rtc->irq_enabled);
	KUNIT_EXPECT_EQ(test, ctx->irq_depth, 0);
	KUNIT_EXPECT_EQ(test, ctx->disable_calls, 1);
	KUNIT_EXPECT_EQ(test, ctx->sync_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->rtc->hw->control] & APPLE_PMU_RTC_ARM, 0U);
	KUNIT_EXPECT_FALSE(test, device_may_wakeup(ctx->dev));
}

static void apple_pmu_rtc_test_register_fail_no_disable(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);
	void *group;

	ctx->reg_dev_error = -ENOMEM;
	group = devres_open_group(ctx->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	KUNIT_ASSERT_EQ(test, devm_add_action_or_reset(ctx->dev,
						       apple_pmu_rtc_test_free_irq,
						       ctx), 0);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_activate(ctx->dev, ctx->rtc), -ENOMEM);
	KUNIT_EXPECT_EQ(test, ctx->enable_calls, 0);
	KUNIT_EXPECT_FALSE(test, ctx->rtc->irq_enabled);

	devres_release_group(ctx->dev, group);

	KUNIT_EXPECT_STREQ(test, ctx->log, "irq_sync free_irq ");
	KUNIT_EXPECT_EQ(test, ctx->disable_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->disable_nosync_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->sync_calls, 1);
	KUNIT_EXPECT_EQ(test, ctx->irq_depth, 0);
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->rtc->hw->control] & APPLE_PMU_RTC_ARM, 0U);
	KUNIT_EXPECT_FALSE(test, device_may_wakeup(ctx->dev));
}

static void apple_pmu_rtc_test_spmi_error_then_release(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);
	void *group;

	group = devres_open_group(ctx->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	KUNIT_ASSERT_EQ(test, devm_add_action_or_reset(ctx->dev,
						       apple_pmu_rtc_test_free_irq,
						       ctx), 0);
	KUNIT_ASSERT_EQ(test, apple_pmu_rtc_activate(ctx->dev, ctx->rtc), 0);

	ctx->reg_error = -EIO;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_interrupt(7, ctx->dev), IRQ_HANDLED);
	KUNIT_EXPECT_TRUE(test, ctx->rtc->io_failed);
	KUNIT_EXPECT_FALSE(test, ctx->rtc->irq_enabled);
	KUNIT_EXPECT_EQ(test, ctx->disable_nosync_calls, 1);
	KUNIT_EXPECT_EQ(test, ctx->irq_depth, 0);

	ctx->reg_error = 0;
	devres_release_group(ctx->dev, group);

	KUNIT_EXPECT_STREQ(test, ctx->log,
			   "rtc_reg irq_en irq_dis_nosync rtc_unreg irq_sync free_irq ");
	KUNIT_EXPECT_EQ(test, ctx->disable_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->disable_nosync_calls, 1);
	KUNIT_EXPECT_EQ(test, ctx->sync_calls, 1);
	KUNIT_EXPECT_EQ(test, ctx->irq_depth, 0);
}

static void apple_pmu_rtc_test_release_irq_race(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);
	void *group;

	INIT_WORK(&ctx->irq_work, apple_pmu_rtc_test_irq_work);
	group = devres_open_group(ctx->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	KUNIT_ASSERT_EQ(test, devm_add_action_or_reset(ctx->dev,
						       apple_pmu_rtc_test_free_irq,
						       ctx), 0);
	KUNIT_ASSERT_EQ(test, apple_pmu_rtc_activate(ctx->dev, ctx->rtc), 0);

	ctx->reg_error = -EIO;
	ctx->race_irq_on_disable = true;
	devres_release_group(ctx->dev, group);

	KUNIT_EXPECT_TRUE(test, ctx->rtc->io_failed);
	KUNIT_EXPECT_FALSE(test, ctx->rtc->irq_enabled);
	KUNIT_EXPECT_EQ(test, ctx->disable_calls, 1);
	KUNIT_EXPECT_EQ(test, ctx->disable_nosync_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->irq_depth, 0);
	KUNIT_EXPECT_STREQ(test, ctx->log,
			   "rtc_reg irq_en rtc_unreg irq_dis free_irq ");
}

static void apple_pmu_rtc_test_no_irq_lifecycle(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, -ENXIO);
	void *group;

	group = devres_open_group(ctx->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	KUNIT_ASSERT_EQ(test, apple_pmu_rtc_activate(ctx->dev, ctx->rtc), 0);
	devres_release_group(ctx->dev, group);

	KUNIT_EXPECT_STREQ(test, ctx->log, "rtc_reg rtc_unreg ");
	KUNIT_EXPECT_EQ(test, ctx->enable_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->disable_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->disable_nosync_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->sync_calls, 0);
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->rtc->hw->control] & APPLE_PMU_RTC_ARM, 0U);
	KUNIT_EXPECT_FALSE(test, device_may_wakeup(ctx->dev));
}

static void apple_pmu_rtc_test_set_alarm(struct apple_pmu_rtc_test_ctx *ctx, u32 seconds)
{
	put_unaligned_le32(seconds, &ctx->regs[ctx->rtc->hw->compare]);
}

static int apple_pmu_rtc_check_due(struct apple_pmu_rtc *rtc, unsigned int smc_ms)
{
	guard(mutex)(&rtc->transaction);
	return apple_pmu_rtc_check_due_locked(rtc, smc_ms);
}

static void apple_pmu_rtc_test_suspend_alarm_due(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);
	const struct apple_pmu_rtc_hw *hw = ctx->rtc->hw;

	/* The counter is at 1000.5 s, and the alarm armed and unmasked. */
	put_unaligned_le64((1000ULL << APPLE_PMU_RTC_HZ_SHIFT) + 0x8000, &ctx->regs[hw->counter]);

	pm_set_suspend_via_firmware();
	apple_pmu_rtc_test_set_alarm(ctx, 1001);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), -EBUSY);
	apple_pmu_rtc_test_set_alarm(ctx, 1002);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), -EBUSY);
	/* Longer than the sleep entry of every Mac this can run on. */
	apple_pmu_rtc_test_set_alarm(ctx, 1010);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), 0);

	/* The SMC's waits come on top. */
	apple_pmu_rtc_test_set_alarm(ctx, 1003);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_check_due(ctx->rtc, 500), 0);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_check_due(ctx->rtc, 501), -EBUSY);

	/* No alarm to lose: past, masked, disarmed, not a wake source, suspend-to-idle. */
	apple_pmu_rtc_test_set_alarm(ctx, 1000);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), 0);
	apple_pmu_rtc_test_set_alarm(ctx, 1001);
	ctx->regs[hw->mask] = APPLE_PMU_RTC_ALARM;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), 0);
	ctx->regs[hw->mask] = 0;
	ctx->regs[hw->control] = 0;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), 0);
	ctx->regs[hw->control] = APPLE_PMU_RTC_ARM;
	device_set_wakeup_enable(ctx->dev, false);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), 0);
	device_set_wakeup_enable(ctx->dev, true);
	pm_suspend_clear_flags();
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), 0);

	pm_set_suspend_via_firmware();
	ctx->reg_error = -EIO;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), -EIO);
	pm_suspend_clear_flags();
}

static int apple_pmu_rtc_test_nvmem_read(void *priv, unsigned int offset,
					 void *val, size_t bytes)
{
	struct apple_pmu_rtc_test_ctx *ctx = priv;

	if (offset + bytes > sizeof(ctx->nvmem))
		return -EINVAL;
	memcpy(val, ctx->nvmem + offset, bytes);
	return 0;
}

static int apple_pmu_rtc_test_nvmem_write(void *priv, unsigned int offset,
					  void *val, size_t bytes)
{
	struct apple_pmu_rtc_test_ctx *ctx = priv;

	if (offset + bytes > sizeof(ctx->nvmem))
		return -EINVAL;
	memcpy(ctx->nvmem + offset, val, bytes);
	return 0;
}

static void apple_pmu_rtc_test_del_lookup(void *data)
{
	struct apple_pmu_rtc_test_ctx *ctx = data;

	nvmem_del_cell_lookups(&ctx->lookup, 1);
}

KUNIT_DEFINE_ACTION_WRAPPER(apple_pmu_rtc_test_cell_put, nvmem_cell_put,
			    struct nvmem_cell *);

static struct apple_pmu_rtc_test_ctx *
apple_pmu_rtc_test_setup_nvmem(struct kunit *test,
			       const struct apple_pmu_rtc_hw *hw)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);
	struct nvmem_cell_info *cell;
	struct nvmem_config cfg = {};
	struct nvmem_device *nvmem;
	struct device *provider;

	memset(ctx->regs, 0, sizeof(ctx->regs));
	ctx->rtc->hw = hw;
	ctx->rtc->base = hw->base;

	cell = kunit_kzalloc(test, sizeof(*cell), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cell);
	cell->name = "rtc_offset";
	cell->offset = 0;
	cell->bytes = hw->offset_in_seconds ? 8 : 6;

	provider = kunit_device_register(test, "apple-pmu-rtc-nvmem");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, provider);
	cfg.dev = provider;
	cfg.name = "apple-pmu-rtc-test";
	cfg.id = NVMEM_DEVID_AUTO;
	cfg.cells = cell;
	cfg.ncells = 1;
	cfg.ignore_wp = true;
	cfg.reg_read = apple_pmu_rtc_test_nvmem_read;
	cfg.reg_write = apple_pmu_rtc_test_nvmem_write;
	cfg.size = sizeof(ctx->nvmem);
	cfg.priv = ctx;

	nvmem = devm_nvmem_register(provider, &cfg);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, nvmem);

	ctx->lookup.nvmem_name = nvmem_dev_name(nvmem);
	ctx->lookup.cell_name = "rtc_offset";
	ctx->lookup.dev_id = dev_name(ctx->dev);
	ctx->lookup.con_id = "rtc_offset";
	nvmem_add_cell_lookups(&ctx->lookup, 1);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							apple_pmu_rtc_test_del_lookup,
							ctx), 0);

	ctx->rtc->offset = nvmem_cell_get(ctx->dev, "rtc_offset");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->rtc->offset);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							apple_pmu_rtc_test_cell_put,
							ctx->rtc->offset), 0);
	return ctx;
}

static void apple_pmu_rtc_test_unset_offset_tick(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx =
		apple_pmu_rtc_test_setup_nvmem(test, &apple_pmu_rtc_abbey);
	const struct apple_pmu_rtc_hw *hw = ctx->rtc->hw;
	const time64_t now = 1700000000LL;
	struct rtc_wkalrm alrm = { .enabled = 1 };
	struct rtc_time tm = {};
	u8 le[8];

	put_unaligned_le64(1000ULL << APPLE_PMU_RTC_HZ_SHIFT, &ctx->regs[hw->counter]);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_time(ctx->dev, &tm), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_alarm(ctx->dev, &alrm), -EINVAL);
	rtc_time64_to_tm(now, &alrm.time);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_set_alarm(ctx->dev, &alrm), -EINVAL);

	/* Unset offset with a firmware-armed sentinel disarms instead of failing probe. */
	ctx->regs[hw->control] = APPLE_PMU_RTC_ARM;
	ctx->regs[hw->mask] = 0;
	apple_pmu_rtc_test_set_alarm(ctx, 0xfffeae80U);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_init_alarm(ctx->rtc), 0);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->control] & APPLE_PMU_RTC_ARM, 0U);

	/* Once a non-zero 48-bit 32768 Hz offset is stored, read_time() succeeds. */
	put_unaligned_le64((u64)(now - 1000) << 15, le);
	memcpy(ctx->nvmem, le, 6);
	KUNIT_ASSERT_EQ(test, apple_pmu_rtc_read_time(ctx->dev, &tm), 0);
	KUNIT_EXPECT_EQ(test, rtc_tm_to_time64(&tm), now);
}

static void apple_pmu_rtc_test_unset_offset_secs(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx =
		apple_pmu_rtc_test_setup_nvmem(test, &apple_pmu_rtc_baku);
	const struct apple_pmu_rtc_hw *hw = ctx->rtc->hw;
	const time64_t now = 1700000000LL;
	struct rtc_time tm = {};

	put_unaligned_le64(1000ULL << APPLE_PMU_RTC_HZ_SHIFT, &ctx->regs[hw->counter]);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_time(ctx->dev, &tm), -EINVAL);

	/* Unset offset with Baku's boot sentinel disarms instead of failing probe. */
	ctx->regs[hw->control] = APPLE_PMU_RTC_ARM;
	ctx->regs[hw->mask] = 0;
	apple_pmu_rtc_test_set_alarm(ctx, 0xfffeae80U);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_init_alarm(ctx->rtc), 0);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->control] & APPLE_PMU_RTC_ARM, 0U);

	/* set_time() refuses to store the zero unset sentinel. */
	rtc_time64_to_tm(1000, &tm);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_set_time(ctx->dev, &tm), -ERANGE);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(ctx->nvmem), 0ULL);

	/* Storing a valid wall-clock time makes read_time() succeed. */
	rtc_time64_to_tm(now, &tm);
	KUNIT_ASSERT_EQ(test, apple_pmu_rtc_set_time(ctx->dev, &tm), 0);
	KUNIT_ASSERT_EQ(test, apple_pmu_rtc_read_time(ctx->dev, &tm), 0);
	KUNIT_EXPECT_EQ(test, rtc_tm_to_time64(&tm), now);
}

static void apple_pmu_rtc_test_hibernate_restore(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);
	const struct apple_pmu_rtc_hw *hw = ctx->rtc->hw;

	put_unaligned_le64(100ULL << APPLE_PMU_RTC_HZ_SHIFT, &ctx->regs[hw->counter]);
	apple_pmu_rtc_test_set_alarm(ctx, U32_MAX);
	ctx->regs[hw->control] = APPLE_PMU_RTC_ARM | hw->monitor_bit;
	ctx->regs[hw->mask] = 0;
	ctx->regs[hw->event] = hw->event_bit;

	/* Non-cold restore performs no I/O and keeps the alarm untouched. */
	ctx->restored_cold = false;
	ctx->reg_ops = 0;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_pm.restore(ctx->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->reg_ops, 0U);
	KUNIT_EXPECT_NE(test, ctx->regs[hw->control] & APPLE_PMU_RTC_ARM, 0U);

	/* Cold hibernation restore disarms firmware boot sentinels and clears latched events. */
	ctx->restored_cold = true;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_pm.restore(ctx->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->control] & APPLE_PMU_RTC_ARM, 0U);
	KUNIT_EXPECT_NE(test, ctx->regs[hw->mask] & APPLE_PMU_RTC_ALARM, 0U);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->event] & hw->event_bit, 0U);

	/* Cold restore preserves a valid near-term pending alarm. */
	apple_pmu_rtc_test_set_alarm(ctx, 200);
	ctx->regs[hw->control] = APPLE_PMU_RTC_ARM | hw->monitor_bit;
	ctx->regs[hw->mask] = 0;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_pm.restore(ctx->dev), 0);
	KUNIT_EXPECT_NE(test, ctx->regs[hw->control] & APPLE_PMU_RTC_ARM, 0U);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->mask] & APPLE_PMU_RTC_ALARM, 0U);

	/* Cold restore propagates SPMI errors. */
	ctx->reg_error = -EIO;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_pm.restore(ctx->dev), -EIO);
	ctx->reg_error = 0;

	/* After a fatal IRQ I/O error, restore does not touch the broken bus. */
	ctx->rtc->io_failed = true;
	ctx->reg_ops = 0;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_pm.restore(ctx->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->reg_ops, 0U);
}

static void apple_pmu_rtc_test_hibernate_restore_nvmem(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx =
		apple_pmu_rtc_test_setup_nvmem(test, &apple_pmu_rtc_baku);
	const struct apple_pmu_rtc_hw *hw = ctx->rtc->hw;
	const u64 offset_secs = 1700000000ULL;
	const u32 wall_sentinel_cmp = 0xfffeae80U - (u32)offset_secs;

	put_unaligned_le64(100ULL << APPLE_PMU_RTC_HZ_SHIFT,
			   &ctx->regs[hw->counter]);
	ctx->restored_cold = true;

	/*
	 * Cold restore with a valid NVMEM offset disarms firmware's
	 * 0xfffeae80 wall-clock sentinel and clears latched events.
	 */
	put_unaligned_le64(offset_secs, ctx->nvmem);
	apple_pmu_rtc_test_set_alarm(ctx, wall_sentinel_cmp);
	ctx->regs[hw->control] = APPLE_PMU_RTC_ARM | hw->monitor_bit;
	ctx->regs[hw->mask] = 0;
	ctx->regs[hw->event] = hw->event_bit;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_pm.restore(ctx->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->control] & APPLE_PMU_RTC_ARM, 0U);
	KUNIT_EXPECT_NE(test, ctx->regs[hw->mask] & APPLE_PMU_RTC_ALARM, 0U);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->event] & hw->event_bit, 0U);

	/*
	 * Cold restore with a valid NVMEM offset preserves a genuine
	 * >1h alarm outside both raw and wall-clock sentinel windows.
	 */
	apple_pmu_rtc_test_set_alarm(ctx, 100 + 7200);
	ctx->regs[hw->control] = APPLE_PMU_RTC_ARM | hw->monitor_bit;
	ctx->regs[hw->mask] = 0;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_pm.restore(ctx->dev), 0);
	KUNIT_EXPECT_NE(test, ctx->regs[hw->control] & APPLE_PMU_RTC_ARM, 0U);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->mask] & APPLE_PMU_RTC_ALARM, 0U);

	/*
	 * Cold restore with an unset zero NVMEM offset disarms a
	 * firmware-armed sentinel instead of failing with -EINVAL.
	 */
	memset(ctx->nvmem, 0, sizeof(ctx->nvmem));
	apple_pmu_rtc_test_set_alarm(ctx, 0xfffeae80U);
	ctx->regs[hw->control] = APPLE_PMU_RTC_ARM | hw->monitor_bit;
	ctx->regs[hw->mask] = 0;
	ctx->regs[hw->event] = hw->event_bit;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_pm.restore(ctx->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->control] & APPLE_PMU_RTC_ARM, 0U);
	KUNIT_EXPECT_NE(test, ctx->regs[hw->mask] & APPLE_PMU_RTC_ALARM, 0U);
	KUNIT_EXPECT_EQ(test, ctx->regs[hw->event] & hw->event_bit, 0U);
}

static void apple_pmu_rtc_test_suspend_io_failed(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);

	ctx->rtc->io_failed = true;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_prepare(ctx->dev), -EBUSY);

	/* Must refuse s2idle / non-firmware suspend and !device_may_wakeup too. */
	pm_suspend_clear_flags();
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), -EBUSY);
	device_set_wakeup_enable(ctx->dev, false);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), -EBUSY);

	/* Must refuse firmware suspend and direct check_due as well. */
	device_set_wakeup_enable(ctx->dev, true);
	pm_set_suspend_via_firmware();
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_suspend(ctx->dev), -EBUSY);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_check_due(ctx->rtc, 0), -EBUSY);
	pm_suspend_clear_flags();
}

static void apple_pmu_rtc_test_wall_range(struct kunit *test)
{
	struct apple_pmu_rtc_test_ctx *ctx = apple_pmu_rtc_test_setup(test, 7);
	struct rtc_time tm;
	struct rtc_wkalrm alarm;

	kunit_activate_static_stub(test, apple_pmu_rtc_offset,
				   apple_pmu_rtc_test_stub_offset);

	put_unaligned_le64(100ULL << APPLE_PMU_RTC_HZ_SHIFT,
			   &ctx->regs[ctx->rtc->hw->counter]);
	apple_pmu_rtc_test_set_alarm(ctx, 100);

	/* Negative offset pushing wall-clock time below 0 -> -ERANGE. */
	ctx->offset_ticks = -(200LL << APPLE_PMU_RTC_HZ_SHIFT);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_time(ctx->dev, &tm), -ERANGE);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_alarm(ctx->dev, &alarm), -ERANGE);

	/* Large positive offset pushing wall-clock time past 9999 -> -ERANGE. */
	ctx->offset_ticks = (RTC_TIMESTAMP_END_9999 - 50LL) << APPLE_PMU_RTC_HZ_SHIFT;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_time(ctx->dev, &tm), -ERANGE);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_alarm(ctx->dev, &alarm), -ERANGE);

	/* In-range offset succeeds in both read_time and read_alarm. */
	ctx->offset_ticks = 1000LL << APPLE_PMU_RTC_HZ_SHIFT;
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_time(ctx->dev, &tm), 0);
	KUNIT_EXPECT_EQ(test, rtc_tm_to_time64(&tm), 1100LL);
	KUNIT_EXPECT_EQ(test, apple_pmu_rtc_read_alarm(ctx->dev, &alarm), 0);
	KUNIT_EXPECT_EQ(test, rtc_tm_to_time64(&alarm.time), 1100LL);
}

static struct kunit_case apple_pmu_rtc_test_cases[] = {
	KUNIT_CASE(apple_pmu_rtc_test_lifo_teardown),
	KUNIT_CASE(apple_pmu_rtc_test_register_fail_no_disable),
	KUNIT_CASE(apple_pmu_rtc_test_spmi_error_then_release),
	KUNIT_CASE(apple_pmu_rtc_test_release_irq_race),
	KUNIT_CASE(apple_pmu_rtc_test_no_irq_lifecycle),
	KUNIT_CASE(apple_pmu_rtc_test_suspend_alarm_due),
	KUNIT_CASE(apple_pmu_rtc_test_unset_offset_tick),
	KUNIT_CASE(apple_pmu_rtc_test_unset_offset_secs),
	KUNIT_CASE(apple_pmu_rtc_test_hibernate_restore),
	KUNIT_CASE(apple_pmu_rtc_test_hibernate_restore_nvmem),
	KUNIT_CASE(apple_pmu_rtc_test_suspend_io_failed),
	KUNIT_CASE(apple_pmu_rtc_test_wall_range),
	{}
};

static struct kunit_suite apple_pmu_rtc_test_suite = {
	.name = "apple-pmu-rtc-lifecycle",
	.test_cases = apple_pmu_rtc_test_cases,
};

kunit_test_suite(apple_pmu_rtc_test_suite);
#endif
