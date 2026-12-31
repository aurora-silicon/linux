// SPDX-License-Identifier: GPL-2.0-only
/*
 * DRAM traffic on Apple unified memory, as a system PMU.
 *
 * The memory controller counts transfers per DRAM channel or per plane. Count
 * one striped channel or plane and scale by how many the machine has. A die's
 * traffic goes through its own planes, so count a plane on each die and add
 * them up. The result is an estimate, especially for short intervals or skewed
 * access patterns.
 */
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/perf_event.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>

#define PLANE_STRIDE	0x40000
#define PERF_OFFSET	0x28000
#define PERF_SIZE	0x4000

/*
 * The plane counters use 64-bit registers. Bit n of the control register
 * enables count n. Reads and writes have a count each, next to each other.
 */
#define AMCC_COUNT(n)	(0x1000 + 8 * (n))
#define T6050_AMCC_SLOT	4
#define T8142_AMCC_SLOT	5

/* The channel counters use 32-bit controls and 64-bit event counts. */
#define DCS_CONTROL	0x580
#define DCS_ENABLE	0x584
#define DCS_COUNT(n)	(0x4000 + 8 * (n))
#define DCS_TRANSFER	0x03ff001a
#define DCS_FILTER	0x8
#define DCS_FILTER_RD	0x31
#define DCS_FILTER_WR	0x32
#define T8112_DCS_CHANNELS	8

/* Do not let a failing start touch the hardware on every read. */
#define MCC_PMU_RETRY	HZ

/* Each write event ID must immediately follow its matching read event ID. */
enum {
	MCC_PMU_READ,
	MCC_PMU_WRITE,
	MCC_PMU_READ_DIE0,
	MCC_PMU_WRITE_DIE0,
	MCC_PMU_READ_DIE1,
	MCC_PMU_WRITE_DIE1,
	MCC_PMU_EVENTS,
};

struct dcs_layout {
	u32 control;
	u32 first_slot;
	u32 selector;
	u32 stride;
	u32 bytes_per_event;
};

static const struct dcs_layout t8103_dcs = {
	.control = 0x71,
	.first_slot = 7,
	.selector = 0x618,
	.stride = 20,
	.bytes_per_event = 32,
};

static const struct dcs_layout t8132_dcs = {
	.control = 0x3ff1,
	.first_slot = 5,
	.selector = 0x608,
	.stride = 24,
	.bytes_per_event = 64,
};

struct apple_mcc_pmu {
	struct pmu pmu;
	struct device *dev;
	struct notifier_block pm;
	struct notifier_block reboot;
	/* Everything below, and the hardware counters. */
	raw_spinlock_t lock;
	void __iomem *regs;
	/* The same counters on the second die of a two-die T6050, or NULL. */
	void __iomem *regs_die1;
	const struct dcs_layout *dcs;
	/* The plane count for reads. The one for writes follows it. */
	unsigned int amcc_slot;
	unsigned int scale;
	unsigned int users;
	bool running;
	bool suspended;
	bool failed;
	unsigned long retry;
	u64 owned;
	u64 owned_die1;
	u64 last[MCC_PMU_EVENTS];
	u64 bytes[MCC_PMU_EVENTS];
};

static struct platform_device *apple_mcc_pmu_pdev;

static const struct of_device_id apple_mcc_pmu_of_match[] = {
	{ .compatible = "apple,t6050-mcc" },
	{ .compatible = "apple,t8103-mcc" },
	{ .compatible = "apple,t8112-mcc" },
	{ .compatible = "apple,t8132-mcc" },
	{ .compatible = "apple,t8142-mcc" },
	{}
};
MODULE_DEVICE_TABLE(of, apple_mcc_pmu_of_match);

static struct apple_mcc_pmu *to_mcc_pmu(struct pmu *pmu)
{
	return container_of(pmu, struct apple_mcc_pmu, pmu);
}

static u32 dcs_mask(const struct dcs_layout *dcs)
{
	return 3U << dcs->first_slot;
}

/*
 * The direction filter is the third selector word. Leave the other
 * filters untouched. T8132 has an extra word with all sources selected.
 */
static bool dcs_slots_match(struct apple_mcc_pmu *mcc, bool active)
{
	const struct dcs_layout *dcs = mcc->dcs;
	void __iomem *base = mcc->regs + dcs->selector;
	unsigned int i, offset;

	for (i = 0; i < 2; i++, base += dcs->stride) {
		for (offset = 0; offset < dcs->stride; offset += sizeof(u32)) {
			u32 expected = offset == 0x14 ? 0x7f : 0;

			if (active && !offset)
				expected = DCS_TRANSFER;
			if (active && offset == DCS_FILTER)
				expected = i ? DCS_FILTER_WR : DCS_FILTER_RD;
			if (readl(base + offset) != expected)
				return false;
		}
	}
	return true;
}

static bool dcs_counting(struct apple_mcc_pmu *mcc)
{
	const struct dcs_layout *dcs = mcc->dcs;
	u32 enabled = readl(mcc->regs + DCS_ENABLE);

	return enabled != U32_MAX &&
	       (enabled & dcs_mask(dcs)) == dcs_mask(dcs) &&
	       readl(mcc->regs + DCS_CONTROL) == dcs->control &&
	       dcs_slots_match(mcc, true);
}

static void dcs_stop(struct apple_mcc_pmu *mcc, bool rollback)
{
	const struct dcs_layout *dcs = mcc->dcs;
	void __iomem *base = mcc->regs + dcs->selector;
	u32 enabled = readl(mcc->regs + DCS_ENABLE);

	if (enabled == U32_MAX)
		goto failed;
	/* Do not undo another owner's configuration after a takeover. */
	if (!rollback && (readl(mcc->regs + DCS_CONTROL) != dcs->control ||
			  !dcs_slots_match(mcc, true))) {
		mcc->owned = 0;
		return;
	}
	writel(enabled & ~dcs_mask(dcs), mcc->regs + DCS_ENABLE);
	enabled = readl(mcc->regs + DCS_ENABLE);
	if (enabled & dcs_mask(dcs))
		goto failed;

	writel(0, base);
	writel(0, base + DCS_FILTER);
	writel(0, base + dcs->stride);
	writel(0, base + dcs->stride + DCS_FILTER);
	if (!enabled && readl(mcc->regs + DCS_CONTROL) == dcs->control)
		writel(0, mcc->regs + DCS_CONTROL);
	if (!dcs_slots_match(mcc, false) ||
	    (!enabled && readl(mcc->regs + DCS_CONTROL)))
		goto failed;
	mcc->owned = 0;
	return;
failed:
	dev_warn_ratelimited(mcc->dev, "failed to restore DRAM channel counters\n");
}

static int dcs_start(struct apple_mcc_pmu *mcc)
{
	const struct dcs_layout *dcs = mcc->dcs;
	void __iomem *base = mcc->regs + dcs->selector;

	/* Share counters another driver already configured the same way. */
	if (dcs_counting(mcc))
		return 0;

	/* Leave preconfigured counters alone, even when disabled. */
	if (readl(mcc->regs + DCS_ENABLE) || readl(mcc->regs + DCS_CONTROL) ||
	    !dcs_slots_match(mcc, false))
		return -EBUSY;

	/* Select all transfers, then filter the two slots by direction. */
	writel(DCS_TRANSFER, base);
	writel(DCS_FILTER_RD, base + DCS_FILTER);
	writel(DCS_TRANSFER, base + dcs->stride);
	writel(DCS_FILTER_WR, base + dcs->stride + DCS_FILTER);
	mcc->owned = dcs_mask(dcs);
	if (!dcs_slots_match(mcc, true))
		goto fail;
	writel(dcs->control, mcc->regs + DCS_CONTROL);
	writel(dcs_mask(dcs), mcc->regs + DCS_ENABLE);
	if (!dcs_counting(mcc))
		goto fail;
	return 0;
fail:
	dcs_stop(mcc, true);
	return -EIO;
}

static int dcs_read(struct apple_mcc_pmu *mcc, u64 *raw)
{
	const struct dcs_layout *dcs = mcc->dcs;

	if (!dcs_counting(mcc))
		return -EBUSY;
	raw[MCC_PMU_READ] = readq(mcc->regs + DCS_COUNT(dcs->first_slot));
	raw[MCC_PMU_WRITE] = readq(mcc->regs + DCS_COUNT(dcs->first_slot + 1));
	return 0;
}

static u64 amcc_mask(struct apple_mcc_pmu *mcc)
{
	return 3ULL << mcc->amcc_slot;
}

/* Only release our settings. Never reset the counters themselves. */
static void amcc_stop_die(struct apple_mcc_pmu *mcc, void __iomem *regs, u64 *owned)
{
	u64 val;

	if (!*owned)
		return;
	val = readq(regs);
	if (val != U64_MAX)
		writeq(val & ~*owned, regs);
	if (readq(regs) & *owned)
		dev_warn_ratelimited(mcc->dev, "failed to disable DRAM counters\n");
	else
		*owned = 0;
}

static void amcc_stop(struct apple_mcc_pmu *mcc)
{
	amcc_stop_die(mcc, mcc->regs, &mcc->owned);
	if (mcc->regs_die1)
		amcc_stop_die(mcc, mcc->regs_die1, &mcc->owned_die1);
}

static int amcc_start_die(struct apple_mcc_pmu *mcc, void __iomem *regs, u64 *owned)
{
	u64 mask = amcc_mask(mcc);
	u64 val = readq(regs);

	if (val == U64_MAX)
		return -EIO;
	if ((val & mask) == mask)
		return 0;

	*owned |= mask & ~val;
	writeq(val | mask, regs);
	val = readq(regs);
	if (val == U64_MAX || (val & mask) != mask) {
		amcc_stop_die(mcc, regs, owned);
		return -EIO;
	}
	return 0;
}

/* On an error the caller stops whatever did start. */
static int amcc_start(struct apple_mcc_pmu *mcc)
{
	int ret = amcc_start_die(mcc, mcc->regs, &mcc->owned);

	if (!ret && mcc->regs_die1)
		ret = amcc_start_die(mcc, mcc->regs_die1, &mcc->owned_die1);
	return ret;
}

static int amcc_read_die(struct apple_mcc_pmu *mcc, void __iomem *regs, u64 *raw)
{
	u64 mask = amcc_mask(mcc);
	u64 val = readq(regs);
	u64 rd, wr;

	if (val == U64_MAX)
		return -EIO;
	/* Something else disabled the counters. Start again later. */
	if ((val & mask) != mask)
		return -EAGAIN;
	rd = readq(regs + AMCC_COUNT(mcc->amcc_slot));
	wr = readq(regs + AMCC_COUNT(mcc->amcc_slot + 1));
	/* The sum over the dies would hide an unpowered register. */
	if (rd == U64_MAX || wr == U64_MAX)
		return -EIO;
	raw[MCC_PMU_READ] = rd;
	raw[MCC_PMU_WRITE] = wr;
	return 0;
}

static int amcc_read(struct apple_mcc_pmu *mcc, u64 *raw)
{
	int ret;

	if (!mcc->regs_die1)
		return amcc_read_die(mcc, mcc->regs, raw);

	ret = amcc_read_die(mcc, mcc->regs, &raw[MCC_PMU_READ_DIE0]);
	if (ret)
		return ret;
	ret = amcc_read_die(mcc, mcc->regs_die1, &raw[MCC_PMU_READ_DIE1]);
	if (ret)
		return ret;

	/* Keep the aggregate reset check on the sum of the raw counts. */
	raw[MCC_PMU_READ] = raw[MCC_PMU_READ_DIE0] + raw[MCC_PMU_READ_DIE1];
	raw[MCC_PMU_WRITE] = raw[MCC_PMU_WRITE_DIE0] + raw[MCC_PMU_WRITE_DIE1];
	return 0;
}

static int apple_mcc_pmu_hw_read(struct apple_mcc_pmu *mcc, u64 *raw)
{
	int ret = mcc->dcs ? dcs_read(mcc, raw) : amcc_read(mcc, raw);

	/* An unpowered register reads as all ones. That is not a count. */
	if (!ret && (raw[MCC_PMU_READ] == U64_MAX || raw[MCC_PMU_WRITE] == U64_MAX))
		return -EIO;
	return ret;
}

static void apple_mcc_pmu_hw_stop(struct apple_mcc_pmu *mcc)
{
	lockdep_assert_held(&mcc->lock);

	mcc->running = false;
	if (!mcc->owned && !mcc->owned_die1)
		return;
	if (mcc->dcs)
		dcs_stop(mcc, false);
	else
		amcc_stop(mcc);
}

/* Traffic before the start is not ours to count. */
static void apple_mcc_pmu_hw_start(struct apple_mcc_pmu *mcc)
{
	int ret;

	lockdep_assert_held(&mcc->lock);

	ret = mcc->dcs ? dcs_start(mcc) : amcc_start(mcc);
	if (!ret)
		ret = apple_mcc_pmu_hw_read(mcc, mcc->last);
	if (ret) {
		apple_mcc_pmu_hw_stop(mcc);
		mcc->retry = jiffies + MCC_PMU_RETRY;
		/* Say so once. The events just do not advance. */
		if (!mcc->failed)
			dev_warn(mcc->dev, "cannot start the DRAM counters: %d\n", ret);
		mcc->failed = true;
		return;
	}
	mcc->failed = false;
	mcc->running = true;
}

static unsigned int apple_mcc_pmu_num_events(struct apple_mcc_pmu *mcc)
{
	return mcc->regs_die1 ? MCC_PMU_EVENTS : MCC_PMU_READ_DIE0;
}

/*
 * Fold the hardware counts into the byte totals. Counting starts here with
 * the first event, and again after a suspend or after something else took
 * the counters.
 */
static void apple_mcc_pmu_update(struct apple_mcc_pmu *mcc)
{
	u64 raw[MCC_PMU_EVENTS];
	unsigned int i;

	lockdep_assert_held(&mcc->lock);

	if (!mcc->users || mcc->suspended)
		return;
	if (!mcc->running) {
		if (time_after_eq(jiffies, mcc->retry))
			apple_mcc_pmu_hw_start(mcc);
		return;
	}
	if (apple_mcc_pmu_hw_read(mcc, raw)) {
		apple_mcc_pmu_hw_stop(mcc);
		mcc->retry = jiffies + MCC_PMU_RETRY;
		return;
	}
	for (i = 0; i < apple_mcc_pmu_num_events(mcc); i++) {
		/* A count that went backwards was reset. Skip the interval. */
		if (raw[i] >= mcc->last[i])
			mcc->bytes[i] += (raw[i] - mcc->last[i]) * mcc->scale;
		mcc->last[i] = raw[i];
	}
}

static void apple_mcc_pmu_event_read(struct perf_event *event)
{
	struct apple_mcc_pmu *mcc = to_mcc_pmu(event->pmu);
	struct hw_perf_event *hwc = &event->hw;
	u64 now, prev;

	guard(raw_spinlock_irqsave)(&mcc->lock);
	apple_mcc_pmu_update(mcc);
	now = mcc->bytes[hwc->config];
	prev = local64_xchg(&hwc->prev_count, now);
	local64_add(now - prev, &event->count);
}

static void apple_mcc_pmu_event_start(struct perf_event *event, int flags)
{
	struct apple_mcc_pmu *mcc = to_mcc_pmu(event->pmu);
	struct hw_perf_event *hwc = &event->hw;

	scoped_guard(raw_spinlock_irqsave, &mcc->lock) {
		apple_mcc_pmu_update(mcc);
		local64_set(&hwc->prev_count, mcc->bytes[hwc->config]);
	}
	hwc->state = 0;
}

static void apple_mcc_pmu_event_stop(struct perf_event *event, int flags)
{
	struct hw_perf_event *hwc = &event->hw;

	if (hwc->state & PERF_HES_STOPPED)
		return;
	apple_mcc_pmu_event_read(event);
	hwc->state |= PERF_HES_STOPPED | PERF_HES_UPTODATE;
}

/*
 * The hardware counts while an event is scheduled. An event is scheduled only
 * after perf has checked that its owner may count system-wide, so opening an
 * event without that privilege does not touch the hardware.
 */
static int apple_mcc_pmu_event_add(struct perf_event *event, int flags)
{
	struct apple_mcc_pmu *mcc = to_mcc_pmu(event->pmu);

	scoped_guard(raw_spinlock_irqsave, &mcc->lock) {
		mcc->users++;
		apple_mcc_pmu_update(mcc);
	}
	event->hw.state = PERF_HES_STOPPED | PERF_HES_UPTODATE;
	if (flags & PERF_EF_START)
		apple_mcc_pmu_event_start(event, PERF_EF_RELOAD);
	return 0;
}

static void apple_mcc_pmu_event_del(struct perf_event *event, int flags)
{
	struct apple_mcc_pmu *mcc = to_mcc_pmu(event->pmu);

	apple_mcc_pmu_event_stop(event, PERF_EF_UPDATE);

	guard(raw_spinlock_irqsave)(&mcc->lock);
	if (!--mcc->users)
		apple_mcc_pmu_hw_stop(mcc);
}

static int apple_mcc_pmu_event_init(struct perf_event *event)
{
	struct apple_mcc_pmu *mcc = to_mcc_pmu(event->pmu);

	if (event->attr.type != event->pmu->type)
		return -ENOENT;
	if (is_sampling_event(event) || event->attach_state & PERF_ATTACH_TASK)
		return -EOPNOTSUPP;
	if (event->cpu < 0 || event->attr.config >= MCC_PMU_EVENTS)
		return -EINVAL;
	if (event->attr.config >= apple_mcc_pmu_num_events(mcc))
		return -ENOENT;

	event->hw.config = event->attr.config;
	return 0;
}

PMU_FORMAT_ATTR(event, "config:0-2");

static struct attribute *apple_mcc_pmu_format_attrs[] = {
	&format_attr_event.attr,
	NULL
};

static const struct attribute_group apple_mcc_pmu_format_group = {
	.name = "format",
	.attrs = apple_mcc_pmu_format_attrs,
};

static ssize_t apple_mcc_pmu_event_show(struct device *dev, struct device_attribute *attr,
					char *buf)
{
	struct perf_pmu_events_attr *event = container_of(attr, struct perf_pmu_events_attr, attr);

	return sysfs_emit(buf, "event=0x%llx\n", event->id);
}

static ssize_t apple_mcc_pmu_unit_show(struct device *dev, struct device_attribute *attr,
				       char *buf)
{
	return sysfs_emit(buf, "Bytes\n");
}

static struct attribute *apple_mcc_pmu_event_attrs[] = {
	PMU_EVENT_ATTR_ID(read_bytes, apple_mcc_pmu_event_show, MCC_PMU_READ),
	PMU_EVENT_ATTR_ID(read_bytes.unit, apple_mcc_pmu_unit_show, MCC_PMU_READ),
	PMU_EVENT_ATTR_ID(write_bytes, apple_mcc_pmu_event_show, MCC_PMU_WRITE),
	PMU_EVENT_ATTR_ID(write_bytes.unit, apple_mcc_pmu_unit_show, MCC_PMU_WRITE),
	PMU_EVENT_ATTR_ID(read_bytes_die0, apple_mcc_pmu_event_show, MCC_PMU_READ_DIE0),
	PMU_EVENT_ATTR_ID(read_bytes_die0.unit, apple_mcc_pmu_unit_show, MCC_PMU_READ_DIE0),
	PMU_EVENT_ATTR_ID(write_bytes_die0, apple_mcc_pmu_event_show, MCC_PMU_WRITE_DIE0),
	PMU_EVENT_ATTR_ID(write_bytes_die0.unit, apple_mcc_pmu_unit_show, MCC_PMU_WRITE_DIE0),
	PMU_EVENT_ATTR_ID(read_bytes_die1, apple_mcc_pmu_event_show, MCC_PMU_READ_DIE1),
	PMU_EVENT_ATTR_ID(read_bytes_die1.unit, apple_mcc_pmu_unit_show, MCC_PMU_READ_DIE1),
	PMU_EVENT_ATTR_ID(write_bytes_die1, apple_mcc_pmu_event_show, MCC_PMU_WRITE_DIE1),
	PMU_EVENT_ATTR_ID(write_bytes_die1.unit, apple_mcc_pmu_unit_show, MCC_PMU_WRITE_DIE1),
	NULL
};

static umode_t apple_mcc_pmu_event_is_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	struct apple_mcc_pmu *mcc = to_mcc_pmu(dev_get_drvdata(kobj_to_dev(kobj)));
	struct perf_pmu_events_attr *event;

	event = container_of(attr, struct perf_pmu_events_attr, attr.attr);
	return event->id < apple_mcc_pmu_num_events(mcc) ? attr->mode : 0;
}

static const struct attribute_group apple_mcc_pmu_events_group = {
	.name = "events",
	.attrs = apple_mcc_pmu_event_attrs,
	.is_visible = apple_mcc_pmu_event_is_visible,
};

static const struct attribute_group *apple_mcc_pmu_groups[] = {
	&apple_mcc_pmu_format_group,
	&apple_mcc_pmu_events_group,
	NULL
};

/* The counters do not survive sleep. Count again from the resume. */
static int apple_mcc_pmu_pm(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct apple_mcc_pmu *mcc = container_of(nb, struct apple_mcc_pmu, pm);

	guard(raw_spinlock_irqsave)(&mcc->lock);
	switch (action) {
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
	case PM_SUSPEND_PREPARE:
		apple_mcc_pmu_update(mcc);
		apple_mcc_pmu_hw_stop(mcc);
		mcc->suspended = true;
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
	case PM_POST_SUSPEND:
		mcc->suspended = false;
		mcc->retry = jiffies;
		apple_mcc_pmu_update(mcc);
		break;
	}
	return NOTIFY_OK;
}

static int apple_mcc_pmu_reboot(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct apple_mcc_pmu *mcc = container_of(nb, struct apple_mcc_pmu, reboot);

	guard(raw_spinlock_irqsave)(&mcc->lock);
	apple_mcc_pmu_hw_stop(mcc);
	mcc->suspended = true;
	return NOTIFY_OK;
}

/* Map the counters of the die whose planes start at index @base. */
static void __iomem *amcc_map_die(struct apple_mcc_pmu *mcc, struct device_node *np, int base)
{
	struct resource first, plane, bank = {
		.name = "apple-mcc-pmu",
		.flags = IORESOURCE_MEM | IORESOURCE_MEM_NONPOSTED,
	};

	if (of_address_to_resource(np, base, &first) ||
	    of_address_to_resource(np, base + 1, &plane) ||
	    plane.start != first.start + PLANE_STRIDE)
		return IOMEM_ERR_PTR(-ENODEV);

	/* Plane 1's counter bank is separate from the cache control window. */
	bank.start = plane.start + PERF_OFFSET;
	bank.end = bank.start + PERF_SIZE - 1;
	return devm_ioremap_resource(mcc->dev, &bank);
}

static int amcc_map(struct apple_mcc_pmu *mcc, struct device_node *np, unsigned int slot)
{
	int planes = of_address_count(np);

	/*
	 * Up to eight controllers with four planes each on a die. Two dies
	 * have 64 planes, those of the first die first.
	 */
	if (planes <= 0 || planes % 4 || (planes > 32 && planes != 64))
		return -ENODEV;

	mcc->regs = amcc_map_die(mcc, np, 0);
	if (IS_ERR(mcc->regs))
		return PTR_ERR(mcc->regs);
	if (planes == 64) {
		void __iomem *regs = amcc_map_die(mcc, np, 32);

		if (IS_ERR(regs))
			return PTR_ERR(regs);
		mcc->regs_die1 = regs;
	}

	/*
	 * This is measured, not derived. Under known CPU and GPU loads a count
	 * stands for 32 bytes of its die's traffic on M5 Max, but for 64 on
	 * M5 Ultra, where a die has 32 planes too. Why is not known. Scaling
	 * by the planes of one die would report half the traffic there.
	 */
	mcc->scale = planes;
	mcc->amcc_slot = slot;
	return 0;
}

static void dcs_unmap(void *data)
{
	struct apple_mcc_pmu *mcc = data;

	iounmap(mcc->regs);
}

static int dcs_range_channels(bool t8112, resource_size_t size)
{
	if (t8112)
		return size == SZ_32M ? T8112_DCS_CHANNELS : -ENODEV;
	return size == 8 * PLANE_STRIDE ? 8 : -ENODEV;
}

static int dcs_map(struct apple_mcc_pmu *mcc, struct device_node *np)
{
	struct resource res;
	int channels;

	if (of_device_is_compatible(np, "apple,t8103-mcc") ||
	    of_device_is_compatible(np, "apple,t8112-mcc")) {
		bool t8112 = of_device_is_compatible(np, "apple,t8112-mcc");

		/*
		 * The third MCC range starts at channel 0 and spans the eight
		 * DRAM channels (2 MiB on T8103, 32 MiB on T8112).
		 */
		if (of_address_to_resource(np, 2, &res))
			return -ENODEV;
		channels = dcs_range_channels(t8112, resource_size(&res));
		if (channels < 0)
			return channels;
		mcc->dcs = &t8103_dcs;
	} else {
		struct device_node *child __free(device_node) = of_get_child_by_name(np, "dcs");

		/* Each populated channel is described by its gate at offset 0x20. */
		if (!child || !of_device_is_available(child))
			return -ENODEV;
		channels = of_address_count(child);
		if (channels <= 0 || channels > 8 || of_address_to_resource(child, 0, &res) ||
		    (res.start & (SZ_2M - 1)) != 0x20)
			return -ENODEV;
		res.start -= 0x20;
		mcc->dcs = &t8132_dcs;
	}

	/*
	 * The MCC driver owns the channel aperture for power gating. Map
	 * the first channel through its counters with non-posted accesses.
	 */
	mcc->scale = channels * mcc->dcs->bytes_per_event;
	mcc->regs = ioremap_np(res.start, DCS_COUNT(mcc->dcs->first_slot + 2));
	if (!mcc->regs)
		return -ENOMEM;
	return devm_add_action_or_reset(mcc->dev, dcs_unmap, mcc);
}

static void apple_mcc_pmu_unregister(void *data)
{
	struct apple_mcc_pmu *mcc = data;

	perf_pmu_unregister(&mcc->pmu);
	unregister_pm_notifier(&mcc->pm);
	guard(raw_spinlock_irqsave)(&mcc->lock);
	apple_mcc_pmu_hw_stop(mcc);
}

static int apple_mcc_pmu_probe(struct platform_device *pdev)
{
	struct device_node *np __free(device_node) =
		of_find_matching_node(NULL, apple_mcc_pmu_of_match);
	struct device *dev = &pdev->dev;
	struct apple_mcc_pmu *mcc;
	int ret;

	if (!np || !of_device_is_available(np))
		return -ENODEV;
	mcc = devm_kzalloc(dev, sizeof(*mcc), GFP_KERNEL);
	if (!mcc)
		return -ENOMEM;
	mcc->dev = dev;
	raw_spin_lock_init(&mcc->lock);
	mcc->retry = jiffies;

	/* The M5 family counts per controller plane, the others per channel. */
	if (of_device_is_compatible(np, "apple,t6050-mcc"))
		ret = amcc_map(mcc, np, T6050_AMCC_SLOT);
	else if (of_device_is_compatible(np, "apple,t8142-mcc"))
		ret = amcc_map(mcc, np, T8142_AMCC_SLOT);
	else
		ret = dcs_map(mcc, np);
	if (ret)
		return ret;

	mcc->pmu = (struct pmu) {
		.module = THIS_MODULE,
		.parent = dev,
		.task_ctx_nr = perf_invalid_context,
		.scope = PERF_PMU_SCOPE_SYS_WIDE,
		.capabilities = PERF_PMU_CAP_NO_EXCLUDE | PERF_PMU_CAP_NO_INTERRUPT,
		.attr_groups = apple_mcc_pmu_groups,
		.event_init = apple_mcc_pmu_event_init,
		.add = apple_mcc_pmu_event_add,
		.del = apple_mcc_pmu_event_del,
		.start = apple_mcc_pmu_event_start,
		.stop = apple_mcc_pmu_event_stop,
		.read = apple_mcc_pmu_event_read,
	};
	mcc->pm.notifier_call = apple_mcc_pmu_pm;
	ret = register_pm_notifier(&mcc->pm);
	if (ret)
		return ret;
	ret = perf_pmu_register(&mcc->pmu, "apple_mcc", -1);
	if (ret) {
		unregister_pm_notifier(&mcc->pm);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, apple_mcc_pmu_unregister, mcc);
	if (ret)
		return ret;

	mcc->reboot.notifier_call = apple_mcc_pmu_reboot;
	return devm_register_reboot_notifier(dev, &mcc->reboot);
}

static struct platform_driver apple_mcc_pmu_driver = {
	.driver = {
		.name = "apple-mcc-pmu",
		.suppress_bind_attrs = true,
	},
	.probe = apple_mcc_pmu_probe,
};

/*
 * The MCC driver binds the memory controller node, and only on machines
 * where it takes over the system level cache. The counters do not depend
 * on that, so they get a device of their own.
 */
static int __init apple_mcc_pmu_init(void)
{
	struct device_node *np __free(device_node) =
		of_find_matching_node(NULL, apple_mcc_pmu_of_match);
	int ret;

	if (!np || !of_device_is_available(np))
		return -ENODEV;

	ret = platform_driver_register(&apple_mcc_pmu_driver);
	if (ret)
		return ret;

	apple_mcc_pmu_pdev = platform_device_register_simple("apple-mcc-pmu", PLATFORM_DEVID_NONE,
							     NULL, 0);
	if (IS_ERR(apple_mcc_pmu_pdev)) {
		platform_driver_unregister(&apple_mcc_pmu_driver);
		return PTR_ERR(apple_mcc_pmu_pdev);
	}
	return 0;
}
module_init(apple_mcc_pmu_init);

static void __exit apple_mcc_pmu_exit(void)
{
	platform_device_unregister(apple_mcc_pmu_pdev);
	platform_driver_unregister(&apple_mcc_pmu_driver);
}
module_exit(apple_mcc_pmu_exit);

MODULE_AUTHOR("Erik Bourget <erik@ebourget.net>");
MODULE_DESCRIPTION("Apple memory controller DRAM traffic PMU");
MODULE_LICENSE("GPL");

#if IS_ENABLED(CONFIG_APPLE_MCC_PMU_KUNIT_TEST)
#include "apple_mcc_pmu-test.c"
#endif
