// SPDX-License-Identifier: GPL-2.0-only
/*
 * System-wide DRAM traffic on Apple unified memory. The AMCC stripes data
 * across planes. Sample one plane and scale by the live plane count. This
 * is an estimate, especially for short intervals or skewed access patterns.
 */
#include <linux/device.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#define PLANE_STRIDE	0x40000
#define PERF_OFFSET	0x28000
#define PERF_SIZE	0x4000
#define DCS_READ	0x1020
#define DCS_WRITE	0x1028
#define DCS_MASK	(BIT_ULL(4) | BIT_ULL(5))

void aurora_shim_dram_traffic_register(struct device *dev);

struct aurora_dram {
	struct device *dev;
	struct device_attribute attr;
	struct notifier_block pm;
	struct notifier_block reboot;
	struct delayed_work idle;
	struct mutex lock;
	void __iomem *regs;
	unsigned int planes;
	bool suspended;
	u64 epoch;
	u64 sampled_ns;
	u64 read_bytes;
	u64 write_bytes;
	u64 owned;
};

/* Only clear enables we set. Never reset the counters themselves. */
static void dram_stop(struct aurora_dram *dram)
{
	u64 val;

	dram->epoch = 0;
	if (!dram->owned)
		return;
	val = readq(dram->regs);
	if (val != U64_MAX)
		writeq(val & ~dram->owned, dram->regs);
	if (readq(dram->regs) & dram->owned)
		dev_warn_ratelimited(dram->dev, "failed to disable DRAM counters\n");
	else
		dram->owned = 0;
}

static void dram_idle(struct work_struct *work)
{
	struct aurora_dram *dram = container_of(to_delayed_work(work), struct aurora_dram, idle);

	guard(mutex)(&dram->lock);
	/* A reader may have rearmed the timeout while we waited for the lock. */
	if (!delayed_work_pending(&dram->idle))
		dram_stop(dram);
}

static ssize_t dram_traffic_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aurora_dram *dram = container_of(attr, struct aurora_dram, attr);
	u64 val;

	guard(mutex)(&dram->lock);
	if (dram->suspended)
		return -EAGAIN;

	/* Share at most 20 samples/s across all unprivileged readers. */
	if (dram->epoch && ktime_get_ns() - dram->sampled_ns < 50 * NSEC_PER_MSEC)
		goto emit;

	val = readq(dram->regs);
	if (val == U64_MAX)
		return -EIO;
	if ((val & DCS_MASK) != DCS_MASK) {
		dram->owned |= DCS_MASK & ~val;
		writeq(val | DCS_MASK, dram->regs);
		val = readq(dram->regs);
		if (val == U64_MAX || (val & DCS_MASK) != DCS_MASK) {
			dram_stop(dram);
			return -EIO;
		}
		dram->epoch = 0;
	}
	if (!dram->epoch)
		dram->epoch = ktime_get_ns();

	dram->read_bytes = readq(dram->regs + DCS_READ) * dram->planes;
	dram->write_bytes = readq(dram->regs + DCS_WRITE) * dram->planes;
	dram->sampled_ns = ktime_get_ns();
	mod_delayed_work(system_dfl_wq, &dram->idle, 60 * HZ);
emit:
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
	cancel_delayed_work_sync(&dram->idle);
	dram_stop(dram);
}

/* Optional telemetry must never prevent render device registration. */
void aurora_shim_dram_traffic_register(struct device *dev)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "apple,t6050-mcc");
	struct resource first, plane, bank = {
		.name = "aurora-dram",
		.flags = IORESOURCE_MEM | IORESOURCE_MEM_NONPOSTED,
	};
	struct aurora_dram *dram;
	int planes;

	if (!np || !of_device_is_available(np))
		return;
	/* Single die, up to eight controllers with four planes each. */
	planes = of_address_count(np);
	if (planes <= 0 || planes > 32 || planes % 4 ||
	    of_address_to_resource(np, 0, &first) ||
	    of_address_to_resource(np, 1, &plane) ||
	    plane.start != first.start + PLANE_STRIDE)
		return;

	dram = devm_kzalloc(dev, sizeof(*dram), GFP_KERNEL);
	if (!dram)
		return;
	/* Plane 1's counter bank is separate from the cache control window. */
	bank.start = plane.start + PERF_OFFSET;
	bank.end = bank.start + PERF_SIZE - 1;
	dram->regs = devm_ioremap_resource(dev, &bank);
	if (IS_ERR(dram->regs))
		return;

	dram->dev = dev;
	dram->planes = planes;
	mutex_init(&dram->lock);
	INIT_DELAYED_WORK(&dram->idle, dram_idle);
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
