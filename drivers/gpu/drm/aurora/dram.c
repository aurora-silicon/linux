// SPDX-License-Identifier: GPL-2.0-only
/*
 * System-wide DRAM traffic on Apple unified memory. Sample one striped
 * channel or plane and scale by the live channel or plane count. This
 * is an estimate, especially for short intervals or skewed access patterns.
 */
#include <linux/device.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/math.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/reboot.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#define PLANE_STRIDE	0x40000
#define PERF_OFFSET	0x28000
#define PERF_SIZE	0x4000
#define AMCC_DCS_READ	0x1020
#define AMCC_DCS_WRITE	0x1028
#define AMCC_DCS_MASK	(BIT_ULL(4) | BIT_ULL(5))

/* The channel PMU uses 32-bit controls and 64-bit event counts. */
#define DCS_CONTROL	0x580
#define DCS_ENABLE	0x584
#define DCS_COUNT(n)	(0x4000 + 8 * (n))
#define DCS_TRANSFER	0x03ff001a
#define DCS_FILTER	0x8
#define DCS_FILTER_RD	0x31
#define DCS_FILTER_WR	0x32

/*
 * Local users can read system-wide traffic. Sample on a fixed period, so
 * that a reader only chooses where an epoch starts, and drop precision a
 * monitor does not need.
 */
#define DRAM_PERIOD	(HZ / 4)
#define DRAM_IDLE	(60 * HZ)
#define DRAM_RETRY	HZ
#define DRAM_QUANTUM	SZ_16M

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

void aurora_shim_dram_traffic_register(struct device *dev);

struct aurora_dram {
	struct device *dev;
	struct device_attribute attr;
	struct notifier_block pm;
	struct notifier_block reboot;
	struct delayed_work tick;
	struct mutex lock;
	void __iomem *regs;
	const struct dcs_layout *dcs;
	unsigned int scale;
	bool suspended;
	int error;
	unsigned long retry;
	unsigned long last_read;
	u64 epoch;
	u64 sampled_ns;
	u64 read_bytes;
	u64 write_bytes;
	u64 owned;
};

static u32 dcs_mask(const struct dcs_layout *dcs)
{
	return 3U << dcs->first_slot;
}

/*
 * The direction filter is the third selector word. Leave the other
 * filters untouched. T8132 has an extra word with all sources selected.
 */
static bool dcs_slots_match(struct aurora_dram *dram, bool active)
{
	const struct dcs_layout *dcs = dram->dcs;
	void __iomem *base = dram->regs + dcs->selector;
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

static void dram_report(struct aurora_dram *dram, u64 reads, u64 writes)
{
	dram->read_bytes = round_down(reads * dram->scale, DRAM_QUANTUM);
	dram->write_bytes = round_down(writes * dram->scale, DRAM_QUANTUM);
}

static void dcs_stop(struct aurora_dram *dram, bool rollback)
{
	const struct dcs_layout *dcs = dram->dcs;
	void __iomem *base = dram->regs + dcs->selector;
	u32 enabled = readl(dram->regs + DCS_ENABLE);

	if (enabled == U32_MAX)
		goto failed;
	/* Do not undo another owner's configuration after a takeover. */
	if (!rollback && (readl(dram->regs + DCS_CONTROL) != dcs->control ||
			  !dcs_slots_match(dram, true))) {
		dram->owned = 0;
		return;
	}
	writel(enabled & ~dcs_mask(dcs), dram->regs + DCS_ENABLE);
	enabled = readl(dram->regs + DCS_ENABLE);
	if (enabled & dcs_mask(dcs))
		goto failed;

	writel(0, base);
	writel(0, base + DCS_FILTER);
	writel(0, base + dcs->stride);
	writel(0, base + dcs->stride + DCS_FILTER);
	if (!enabled && readl(dram->regs + DCS_CONTROL) == dcs->control)
		writel(0, dram->regs + DCS_CONTROL);
	if (!dcs_slots_match(dram, false) ||
	    (!enabled && readl(dram->regs + DCS_CONTROL)))
		goto failed;
	dram->owned = 0;
	return;
failed:
	dev_warn_ratelimited(dram->dev, "failed to restore DRAM channel counters\n");
}

static int dcs_sample(struct aurora_dram *dram)
{
	const struct dcs_layout *dcs = dram->dcs;
	void __iomem *base = dram->regs + dcs->selector;
	bool starting = !dram->owned;

	/* Leave preconfigured counters alone, even when disabled. */
	if (starting) {
		if (readl(dram->regs + DCS_ENABLE) || readl(dram->regs + DCS_CONTROL) ||
		    !dcs_slots_match(dram, false))
			return -EBUSY;

		/* Select all transfers, then filter the two slots by direction. */
		writel(DCS_TRANSFER, base);
		writel(DCS_FILTER_RD, base + DCS_FILTER);
		writel(DCS_TRANSFER, base + dcs->stride);
		writel(DCS_FILTER_WR, base + dcs->stride + DCS_FILTER);
		dram->owned = dcs_mask(dcs);
		if (!dcs_slots_match(dram, true))
			goto fail;
		writel(dcs->control, dram->regs + DCS_CONTROL);
		writel(dcs_mask(dcs), dram->regs + DCS_ENABLE);
	}
	if (readl(dram->regs + DCS_ENABLE) != dcs_mask(dcs) ||
	    readl(dram->regs + DCS_CONTROL) != dcs->control ||
	    !dcs_slots_match(dram, true))
		goto fail;

	dram_report(dram, readq(dram->regs + DCS_COUNT(dcs->first_slot)),
		    readq(dram->regs + DCS_COUNT(dcs->first_slot + 1)));
	return 0;
fail:
	dram->epoch = 0;
	dcs_stop(dram, starting);
	return starting ? -EIO : -EBUSY;
}

/* Only release our settings. Never reset the counters themselves. */
static void dram_stop(struct aurora_dram *dram)
{
	u64 val;

	dram->epoch = 0;
	if (!dram->owned)
		return;
	if (dram->dcs) {
		dcs_stop(dram, false);
		return;
	}
	val = readq(dram->regs);
	if (val != U64_MAX)
		writeq(val & ~dram->owned, dram->regs);
	if (readq(dram->regs) & dram->owned)
		dev_warn_ratelimited(dram->dev, "failed to disable DRAM counters\n");
	else
		dram->owned = 0;
}

static int amcc_sample(struct aurora_dram *dram)
{
	u64 val;

	val = readq(dram->regs);
	if (val == U64_MAX)
		return -EIO;
	if ((val & AMCC_DCS_MASK) != AMCC_DCS_MASK) {
		dram->owned |= AMCC_DCS_MASK & ~val;
		writeq(val | AMCC_DCS_MASK, dram->regs);
		val = readq(dram->regs);
		if (val == U64_MAX || (val & AMCC_DCS_MASK) != AMCC_DCS_MASK) {
			dram_stop(dram);
			return -EIO;
		}
		dram->epoch = 0;
	}
	dram_report(dram, readq(dram->regs + AMCC_DCS_READ),
		    readq(dram->regs + AMCC_DCS_WRITE));
	return 0;
}

static int dram_sample(struct aurora_dram *dram)
{
	dram->error = dram->dcs ? dcs_sample(dram) : amcc_sample(dram);
	if (dram->error) {
		/* Readers cannot make a failing start touch the hardware faster. */
		dram->retry = jiffies + DRAM_RETRY;
		return dram->error;
	}
	dram->sampled_ns = ktime_get_ns();
	if (!dram->epoch)
		dram->epoch = dram->sampled_ns;
	return 0;
}

/* Sample while there are readers. Suspend, reboot and errors end the epoch. */
static void dram_tick(struct work_struct *work)
{
	struct aurora_dram *dram = container_of(to_delayed_work(work), struct aurora_dram, tick);

	guard(mutex)(&dram->lock);
	if (!dram->epoch)
		return;
	if (time_after(jiffies, dram->last_read + DRAM_IDLE) || dram_sample(dram)) {
		dram_stop(dram);
		return;
	}
	queue_delayed_work(system_dfl_wq, &dram->tick, DRAM_PERIOD);
}

static ssize_t dram_traffic_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aurora_dram *dram = container_of(attr, struct aurora_dram, attr);
	int ret;

	guard(mutex)(&dram->lock);
	if (dram->suspended)
		return -EAGAIN;

	dram->last_read = jiffies;
	if (!dram->epoch) {
		if (dram->error && time_before(jiffies, dram->retry))
			return dram->error;
		ret = dram_sample(dram);
		if (ret)
			return ret;
		/* A tick from an earlier epoch may still be pending. */
		mod_delayed_work(system_dfl_wq, &dram->tick, DRAM_PERIOD);
	}
	return sysfs_emit(buf, "%llu %llu %llu %llu\n", dram->epoch, dram->sampled_ns,
			  dram->read_bytes, dram->write_bytes);
}

static int dram_pm(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct aurora_dram *dram = container_of(nb, struct aurora_dram, pm);

	guard(mutex)(&dram->lock);
	switch (action) {
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
	case PM_SUSPEND_PREPARE:
		dram->suspended = true;
		dram_stop(dram);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
	case PM_POST_SUSPEND:
		dram->suspended = false;
		break;
	}
	return NOTIFY_OK;
}

static int dram_reboot(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct aurora_dram *dram = container_of(nb, struct aurora_dram, reboot);

	guard(mutex)(&dram->lock);
	dram->suspended = true;
	dram_stop(dram);
	return NOTIFY_OK;
}

static void dram_unregister(void *data)
{
	struct aurora_dram *dram = data;

	device_remove_file(dram->dev, &dram->attr);
	unregister_pm_notifier(&dram->pm);
	cancel_delayed_work_sync(&dram->tick);
	dram_stop(dram);
}

static bool amcc_map(struct aurora_dram *dram, struct device_node *np)
{
	struct resource first, plane, bank = {
		.name = "aurora-dram",
		.flags = IORESOURCE_MEM | IORESOURCE_MEM_NONPOSTED,
	};
	int planes;

	/* Single die, up to eight controllers with four planes each. */
	planes = of_address_count(np);
	if (planes <= 0 || planes > 32 || planes % 4 ||
	    of_address_to_resource(np, 0, &first) ||
	    of_address_to_resource(np, 1, &plane) ||
	    plane.start != first.start + PLANE_STRIDE)
		return false;

	/* Plane 1's counter bank is separate from the cache control window. */
	bank.start = plane.start + PERF_OFFSET;
	bank.end = bank.start + PERF_SIZE - 1;
	dram->regs = devm_ioremap_resource(dram->dev, &bank);
	dram->scale = planes;
	return !IS_ERR(dram->regs);
}

static void dcs_unmap(void *data)
{
	struct aurora_dram *dram = data;

	iounmap(dram->regs);
}

static bool dcs_map(struct aurora_dram *dram, struct device_node *np)
{
	struct resource res;
	int channels;

	if (of_device_is_compatible(np, "apple,t8103-mcc")) {
		/* The third MCC range contains eight equally spaced channels. */
		if (of_address_to_resource(np, 2, &res) ||
		    resource_size(&res) != 8 * PLANE_STRIDE)
			return false;
		channels = resource_size(&res) / PLANE_STRIDE;
		dram->dcs = &t8103_dcs;
	} else {
		struct device_node *child __free(device_node) = of_get_child_by_name(np, "dcs");

		/* Each populated channel is described by its gate at offset 0x20. */
		if (!child || !of_device_is_available(child))
			return false;
		channels = of_address_count(child);
		if (channels <= 0 || channels > 8 || of_address_to_resource(child, 0, &res) ||
		    (res.start & (SZ_2M - 1)) != 0x20)
			return false;
		res.start -= 0x20;
		dram->dcs = &t8132_dcs;
	}

	/*
	 * The MCC driver owns the channel aperture for power gating. Map
	 * the first channel through its counters with non-posted accesses.
	 */
	dram->scale = channels * dram->dcs->bytes_per_event;
	dram->regs = ioremap_np(res.start, DCS_COUNT(dram->dcs->first_slot + 2));
	if (!dram->regs)
		return false;
	return !devm_add_action_or_reset(dram->dev, dcs_unmap, dram);
}

/* Optional telemetry must never prevent render device registration. */
void aurora_shim_dram_traffic_register(struct device *dev)
{
	static const struct of_device_id mcc_match[] = {
		{ .compatible = "apple,t6050-mcc" },
		{ .compatible = "apple,t8103-mcc" },
		{ .compatible = "apple,t8132-mcc" },
		{}
	};
	struct device_node *np __free(device_node) = of_find_matching_node(NULL, mcc_match);
	struct aurora_dram *dram;

	if (!np || !of_device_is_available(np))
		return;
	dram = devm_kzalloc(dev, sizeof(*dram), GFP_KERNEL);
	if (!dram)
		return;
	dram->dev = dev;
	if (of_device_is_compatible(np, "apple,t6050-mcc")) {
		if (!amcc_map(dram, np))
			return;
	} else if (!dcs_map(dram, np)) {
		return;
	}

	mutex_init(&dram->lock);
	INIT_DELAYED_WORK(&dram->tick, dram_tick);
	dram->pm.notifier_call = dram_pm;
	if (register_pm_notifier(&dram->pm))
		return;
	sysfs_attr_init(&dram->attr.attr);
	dram->attr.attr.name = "dram_traffic";
	dram->attr.attr.mode = 0444;
	dram->attr.show = dram_traffic_show;
	if (device_create_file(dev, &dram->attr)) {
		unregister_pm_notifier(&dram->pm);
		return;
	}
	if (devm_add_action_or_reset(dev, dram_unregister, dram))
		return;
	dram->reboot.notifier_call = dram_reboot;
	if (devm_register_reboot_notifier(dev, &dram->reboot))
		devm_release_action(dev, dram_unregister, dram);
}
