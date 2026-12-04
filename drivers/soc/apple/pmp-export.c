// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/soc/apple/pmp.h>
#include <linux/soc/apple/pmp-display.h>
#include <linux/soc/apple/pmp-report.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/soc/apple/dart.h>
#include <linux/soc/apple/sleep.h>
#include <linux/suspend.h>
#include <linux/unaligned.h>

/* Join removal and serialize the firmware's untagged power reply stream. */
static DEFINE_MUTEX(pmp_lock);
static const void *pmp_data;
static struct device *pmp_device;
/* The firmware is stopped for a system sleep. */
static bool pmp_asleep;

/*
 * The reset vector (DT reg "iorvbar"), where one is described: iBoot points it at the
 * firmware SRAM and locks it, and a sleep that cuts the PMP's power resets it.
 */
#define PMP_IORVBAR_LOCK	BIT_ULL(0)
static void __iomem *pmp_iorvbar;
static u64 pmp_iorvbar_boot;

static void apple_pmp_iorvbar_init(struct device *dev)
{
	int idx = of_property_match_string(dev->of_node, "reg-names", "iorvbar");

	pmp_iorvbar = idx >= 0 ? of_iomap(dev->of_node, idx) : NULL;
	if (pmp_iorvbar)
		pmp_iorvbar_boot = readq(pmp_iorvbar);
}

/* Before the firmware starts again: what iBoot left, unless it is still there, locked. */
static void apple_pmp_iorvbar_restore(struct device *dev)
{
	u64 now;

	if (!pmp_iorvbar)
		return;
	now = readq(pmp_iorvbar);
	if (now & PMP_IORVBAR_LOCK)
		return;
	writeq(pmp_iorvbar_boot, pmp_iorvbar);
	dev_dbg(dev, "reset vector %#llx after the sleep, %#llx written back\n", now,
		pmp_iorvbar_boot);
}

/*
 * T6000 power-cycles its PMP for a deep sleep, as macOS does: at the stop, once its
 * CPU is idle, its own power state and then its SRAM's go to 0, the SRAM copied in between;
 * at the start both come back up, the SRAM first, and the firmware boots from its reset vector
 * and sets itself up again. The memory clock is the PMP's while it has power: the sleep's
 * quiesce steps it down only once the PMP's power state reads 0. Its DART goes down and comes
 * back with it, as macOS saves and restores it around the power cut: its interrupt off and
 * its state saved once the CPU stopped, written back before the CPU runs again.
 */
#define PMP_PS_TARGET		GENMASK(3, 0)
#define PMP_PS_ACTUAL		GENMASK(7, 4)
#define PMP_PS_WAS_GATED	GENMASK(9, 8)	/* write one to clear */
#define PMP_PS_DEV_DISABLE	BIT(10)
#define PMP_PS_BUSY		BIT(11)
#define PMP_PS_AUTO_MIN		GENMASK(19, 16)
#define PMP_PS_AUTO_ENABLE	BIT(28)
#define PMP_PS_BIT30		BIT(30)
#define PMP_PS_ACTIVE		0xf
/* 0x2ee00 ticks of 24 MHz */
#define PMP_PS_TIMEOUT_US	8000

/* In the ASC, after the CPU control word */
#define PMP_ASC_CPU_STATUS	4
#define PMP_ASC_CPU_STATUS_IDLE	GENMASK(1, 0)
#define PMP_ASC_CPU_RUN		BIT(4)

struct apple_pmp_ps {
	void __iomem *reg;
	u32 saved;
};

/* What the commit's stop left: the start after the sleep follows it. */
enum apple_pmp_pc_state {
	PMP_PC_NONE,
	/* Its idle was refused: the firmware runs on. */
	PMP_PC_RUNNING,
	/* Idled, its CPU never idle: not powered down, and it cannot boot again. */
	PMP_PC_IDLED,
	/* Idled, stopped, both power states at 0. */
	PMP_PC_DOWN,
};

static struct {
	struct apple_pmp_ps pmp, sram;
	enum apple_pmp_pc_state state;
	/* The PMP's DART (its iommus) and that DART's interrupt */
	struct device *dart;
	int dart_irq;
} pmp_pc;

static bool apple_pmp_pc_described(void)
{
	return pmp_pc.pmp.reg && pmp_pc.sram.reg && pmp_pc.dart;
}

/*
 * The DART's own runtime PM callbacks, called directly: its runtime PM state is the system
 * sleep's by now, and the stop runs with interrupts off.
 */
static int apple_pmp_dart(bool up)
{
	const struct dev_pm_ops *pm = pmp_pc.dart->driver ? pmp_pc.dart->driver->pm : NULL;
	int ret = -ENODEV;

	if (!up) {
		/* One CPU, interrupts off: no handler of it can be running */
		disable_irq_nosync(pmp_pc.dart_irq);
		if (pm && pm->runtime_suspend)
			ret = pm->runtime_suspend(pmp_pc.dart);
		return ret;
	}
	if (pm && pm->runtime_resume)
		ret = pm->runtime_resume(pmp_pc.dart);
	enable_irq(pmp_pc.dart_irq);
	return ret;
}

static void apple_pmp_dart_init(struct device *dev)
{
	struct device_node *np = of_parse_phandle(dev->of_node, "iommus", 0);
	struct platform_device *pdev = np ? of_find_device_by_node(np) : NULL;
	int irq;

	of_node_put(np);
	if (!pdev)
		return;
	irq = platform_get_irq(pdev, 0);
	if (irq < 0) {
		put_device(&pdev->dev);
		return;
	}
	pmp_pc.dart = &pdev->dev;
	pmp_pc.dart_irq = irq;
}

static void __iomem *apple_pmp_ps_map(struct device_node *ps_np)
{
	struct device_node *parent = of_get_parent(ps_np);
	struct resource res;
	void __iomem *reg = NULL;
	u32 off;

	if (parent && !of_address_to_resource(parent, 0, &res) &&
	    !of_property_read_u32(ps_np, "reg", &off))
		reg = ioremap_np(res.start + off, 4);
	of_node_put(parent);
	return reg;
}

/* The PMP's power state (its power domain) and, next to it, the one labelled pms_sram. */
static void apple_pmp_pc_init(struct device *dev)
{
	struct device_node *ps_np, *parent, *child;
	const char *label;

	/* A PMP whose reset vector and SRAM the DT says survive its power cut */
	if (of_property_match_string(dev->of_node, "reg-names", "iorvbar") < 0 ||
	    !of_property_present(dev->of_node, "apple,sram-keep"))
		return;
	ps_np = of_parse_phandle(dev->of_node, "power-domains", 0);
	if (!ps_np)
		return;
	pmp_pc.pmp.reg = apple_pmp_ps_map(ps_np);
	parent = of_get_parent(ps_np);
	of_node_put(ps_np);
	for_each_child_of_node(parent, child) {
		if (!of_property_read_string(child, "label", &label) &&
		    !strcmp(label, "pms_sram")) {
			pmp_pc.sram.reg = apple_pmp_ps_map(child);
			of_node_put(child);
			break;
		}
	}
	of_node_put(parent);
	if (pmp_pc.pmp.reg && pmp_pc.sram.reg)
		apple_pmp_dart_init(dev);
	if (apple_pmp_pc_described())
		return;
	if (pmp_pc.pmp.reg)
		iounmap(pmp_pc.pmp.reg);
	if (pmp_pc.sram.reg)
		iounmap(pmp_pc.sram.reg);
	memset(&pmp_pc, 0, sizeof(pmp_pc));
}

static void apple_pmp_pc_exit(void)
{
	if (pmp_pc.pmp.reg)
		iounmap(pmp_pc.pmp.reg);
	if (pmp_pc.sram.reg)
		iounmap(pmp_pc.sram.reg);
	if (pmp_pc.dart)
		put_device(pmp_pc.dart);
	memset(&pmp_pc, 0, sizeof(pmp_pc));
}

static int apple_pmp_ps_wait(struct apple_pmp_ps *ps, u32 mask, u32 val)
{
	u32 v;

	return readl_poll_timeout_atomic(ps->reg, v, (v & mask) == val, 1, PMP_PS_TIMEOUT_US);
}

/* The PMGR waits out BUSY after each write of a lower target, as macOS does. */
static int apple_pmp_ps_write(struct apple_pmp_ps *ps, u32 val)
{
	writel(val, ps->reg);
	if (FIELD_GET(PMP_PS_TARGET, val) == PMP_PS_ACTIVE)
		return 0;
	return apple_pmp_ps_wait(ps, PMP_PS_BUSY, 0);
}

/* The lowest state the PMGR may take the domain to by itself */
static void apple_pmp_ps_set_auto_min(struct apple_pmp_ps *ps, u32 level)
{
	u32 r = readl(ps->reg);

	apple_pmp_ps_write(ps, (r & ~(PMP_PS_AUTO_MIN | PMP_PS_WAS_GATED)) |
			   FIELD_PREP(PMP_PS_AUTO_MIN, level));
}

/* A domain's target state: auto PM is left only from the active state */
static int apple_pmp_ps_set_level(struct apple_pmp_ps *ps, u32 level, bool auto_enable)
{
	u32 r = readl(ps->reg), w;
	int ret;

	if (FIELD_GET(PMP_PS_TARGET, r) == level && !!(r & PMP_PS_AUTO_ENABLE) == auto_enable &&
	    !(r & (PMP_PS_BIT30 | PMP_PS_DEV_DISABLE)))
		return 0;
	if (r & PMP_PS_AUTO_ENABLE) {
		if (FIELD_GET(PMP_PS_TARGET, r) != PMP_PS_ACTIVE)
			return -EINVAL;
		w = r & ~(PMP_PS_AUTO_ENABLE | PMP_PS_WAS_GATED);
		apple_pmp_ps_write(ps, w);
		apple_pmp_ps_wait(ps, PMP_PS_ACTUAL, FIELD_PREP(PMP_PS_ACTUAL, PMP_PS_ACTIVE));
	} else {
		w = r & ~PMP_PS_WAS_GATED;
	}
	w = (w & ~PMP_PS_TARGET) | level;
	apple_pmp_ps_write(ps, level == PMP_PS_ACTIVE ? w : w | PMP_PS_WAS_GATED);
	ret = apple_pmp_ps_wait(ps, PMP_PS_ACTUAL, FIELD_PREP(PMP_PS_ACTUAL, level));
	if (auto_enable) {
		w |= PMP_PS_AUTO_ENABLE;
		apple_pmp_ps_write(ps, w);
	}
	if (w & PMP_PS_BIT30) {
		w &= ~PMP_PS_BIT30;
		apple_pmp_ps_write(ps, w);
	}
	if (w & PMP_PS_DEV_DISABLE) {
		w &= ~PMP_PS_DEV_DISABLE;
		apple_pmp_ps_write(ps, w);
	}
	return ret;
}

/* As the PMGR powers a device up: its auto-min level, then active */
static int apple_pmp_ps_power_up(struct apple_pmp_ps *ps)
{
	apple_pmp_ps_set_auto_min(ps, FIELD_GET(PMP_PS_AUTO_MIN, ps->saved));
	return apple_pmp_ps_set_level(ps, PMP_PS_ACTIVE, ps->saved & PMP_PS_AUTO_ENABLE);
}

int apple_pmp_register(struct device *dev, const void *data)
{
	int ret = 0;

	guard(mutex)(&pmp_lock);
	if (pmp_data)
		ret = -EBUSY;
	else {
		pmp_data = data;
		pmp_device = dev;
		apple_pmp_iorvbar_init(dev);
		apple_pmp_pc_init(dev);
	}
	return ret;
}

void apple_pmp_unregister(const void *data)
{
	guard(mutex)(&pmp_lock);
	if (pmp_data == data) {
		pmp_data = NULL;
		pmp_device = NULL;
		if (pmp_iorvbar)
			iounmap(pmp_iorvbar);
		pmp_iorvbar = NULL;
		apple_pmp_pc_exit();
	}
}

int apple_pmp_link_device(struct device *consumer)
{
	struct device_node *node;
	struct device *supplier = NULL;
	struct device_link *link;

	node = of_parse_phandle(consumer->of_node, "apple,pmp", 0);
	if (!node)
		return -EINVAL;
	scoped_guard(mutex, &pmp_lock) {
		if (pmp_device && pmp_device->of_node == node && device_is_bound(pmp_device))
			supplier = get_device(pmp_device);
	}
	of_node_put(node);
	if (!supplier)
		return -EPROBE_DEFER;
	link = device_link_add(consumer, supplier, DL_FLAG_AUTOREMOVE_CONSUMER);
	put_device(supplier);
	return link ? 0 : -EINVAL;
}
EXPORT_SYMBOL_GPL(apple_pmp_link_device);

int apple_pmp_set_device_power(u8 command, u16 device_id, u32 enabled)
{
	bool report_gfx;
	int ret;

	if ((command != 0x0e && command != 0x0f) || device_id > 15 || enabled > 1)
		return -EINVAL;
	guard(mutex)(&pmp_lock);
	if (!pmp_data)
		return -ENODEV;
	if (pmp_asleep)
		return -EAGAIN;
	/* The matched native report must be ready; never use an elapsed-time fallback. */
	ret = apple_pmp_report_wait_supplier_ready(pmp_device, 5000);
	if (ret)
		return ret;
	/* T6030 needs both the RTKit power vote and the PTD bandwidth report. */
	report_gfx = IS_ENABLED(CONFIG_APPLE_T6030_GPU_PMP_LINK) &&
		     command == 0x0f && device_id == 5 &&
		     of_device_is_compatible(pmp_device->of_node, "apple,t6030-pmp-v2");
	if (report_gfx) {
		ret = apple_pmp_report_check_t6030_gfx(pmp_device);
		if (ret)
			return ret;
	}
	if (report_gfx && !enabled) {
		ret = apple_pmp_report_set_t6030_gfx(pmp_device, false);
		if (ret) {
			/* Clearing was written before the ACK timed out. Restore it. */
			apple_pmp_report_set_t6030_gfx(pmp_device, true);
			return ret;
		}
	}
	ret = apple_pmp_send_power_command(pmp_data, command, device_id, enabled);
	/* Power is unknown after a lost reply; assert the report conservatively. */
	if (report_gfx && !enabled && ret)
		apple_pmp_report_set_t6030_gfx(pmp_device, true);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_pmp_set_device_power);

/* The ADT's iop-pmp-nub soc-device records: u32 ID at 0, the device's name at 116. */
#define PMP_SOC_DEVICE_BYTES	0x7c
#define PMP_SOC_DEVICE_NAME	116

/* The ID of the first soc-device record named @name in the PMP's apple,tunable-soc-device. */
static int apple_pmp_soc_device_id(const struct device_node *np, const char *name, u16 *id)
{
	char want[8] = {};
	const u8 *table;
	int len, i;

	if (strlen(name) > sizeof(want))
		return -EINVAL;
	memcpy(want, name, strlen(name));
	table = of_get_property(np, "apple,tunable-soc-device", &len);
	if (!table || len <= 0 || len % PMP_SOC_DEVICE_BYTES)
		return -ENODEV;
	for (i = 0; i < len; i += PMP_SOC_DEVICE_BYTES) {
		u32 rec_id;

		if (memcmp(table + i + PMP_SOC_DEVICE_NAME, want, sizeof(want)))
			continue;
		rec_id = get_unaligned_le32(table + i);
		/* The device-power command carries a four-bit ID. */
		if (rec_id > 15)
			return -ERANGE;
		*id = rec_id;
		return 0;
	}
	return -ENODEV;
}

/*
 * T602x (M2 Pro, Max and Ultra) GPU firmware 27.2: the PMP grants the GPU clusters on the RTKit
 * device-power vote for the soc-device record named AGX (ID 11 on T6020/T6021, the record whose
 * PTD request bit the pmp-gfx report entry sets), as T6030's firmware needs its AGX vote. The
 * caller owns the vote. Returns -EPROBE_DEFER until an available PMP has registered.
 */
int apple_pmp_t602x_agx_vote(bool enable)
{
	struct device_node *np;
	bool available;
	u16 id;
	int ret;

	scoped_guard(mutex, &pmp_lock) {
		if (pmp_data) {
			if (pmp_asleep)
				return -EAGAIN;
			if (!of_device_is_compatible(pmp_device->of_node, "apple,t6020-pmp-v2"))
				return -ENODEV;
			ret = apple_pmp_soc_device_id(pmp_device->of_node, "AGX", &id);
			if (ret)
				return ret;
			return apple_pmp_send_power_command(pmp_data, 0x0f, id, enable);
		}
	}
	np = of_find_compatible_node(NULL, NULL, "apple,t6020-pmp-v2");
	available = np && of_device_is_available(np);
	of_node_put(np);
	return available ? -EPROBE_DEFER : -ENODEV;
}
EXPORT_SYMBOL_GPL(apple_pmp_t602x_agx_vote);

/* Reassert after startup, including a report left set by an earlier failure. */
int apple_pmp_t6030_gpu_ready(void)
{
	int ret;

	guard(mutex)(&pmp_lock);
	if (!pmp_data)
		return -ENODEV;
	if (pmp_asleep)
		return -EAGAIN;
	ret = apple_pmp_report_set_t6030_gfx(pmp_device, false);
	if (ret)
		return ret;
	return apple_pmp_report_set_t6030_gfx(pmp_device, true);
}
EXPORT_SYMBOL_GPL(apple_pmp_t6030_gpu_ready);

/*
 * The PMP's idle is a point of no return: an idled PMP doesn't come back with its power kept,
 * and only a real sleep restarts it. Where the sleep driver can take them, its idle
 * and stop move to the sleep's last step, after every refusal: a refused sleep then finds it
 * still running, and the GPU's request, withdrawn at the commit, reaches a running PMP.
 */
static struct apple_pmp_commit_stop pmp_commit;
static bool pmp_commit_registered, pmp_commit_used, pmp_rx_held;

/*
 * T6000, interrupts off: AP and IOP idle, the outbox off, the CPU idle and stopped, its DART
 * down, then its power state to 0, the SRAM copied with the SRAM still powered, and the SRAM's
 * power state to 0. A CPU that never goes idle is not powered down: without the power cut it
 * cannot start again, and macOS panics there.
 */
static int apple_pmp_t6000_stop(struct apple_pmp_commit_stop *c)
{
	void __iomem *status = c->control + PMP_ASC_CPU_STATUS;
	unsigned int us;
	size_t i;
	u32 st;
	int ret;

	apple_rtkit_polled_begin(c->rtk);
	ret = apple_rtkit_polled_ap_idle(c->rtk, &us);
	if (!ret)
		ret = apple_rtkit_polled_iop_idle(c->rtk, &us);
	apple_rtkit_polled_end(c->rtk);
	if (ret) {
		pmp_pc.state = PMP_PC_RUNNING;
		return ret;
	}
	pmp_pc.state = PMP_PC_IDLED;
	apple_rtkit_mailbox_recv_off(c->rtk);
	ret = readl_poll_timeout_atomic(status, st, st & PMP_ASC_CPU_STATUS_IDLE, 1000, 10000);
	if (ret)
		return ret;
	writel(readl(c->control) & ~PMP_ASC_CPU_RUN, c->control);
	apple_pmp_dart(false);
	pmp_pc.pmp.saved = readl(pmp_pc.pmp.reg);
	pmp_pc.sram.saved = readl(pmp_pc.sram.reg);
	pmp_pc.state = PMP_PC_DOWN;
	apple_pmp_ps_set_level(&pmp_pc.pmp, 0, false);
	for (i = 0; c->sram && i < c->count; i++)
		c->words[i] = readl_relaxed(c->sram + 4 * i);
	apple_pmp_ps_set_level(&pmp_pc.sram, 0, false);
	return 0;
}

/* Interrupts off, one CPU: what apple_pmp_sleep() does, through pointers taken before. */
static int apple_pmp_commit_stop_fn(void *unused)
{
	struct apple_pmp_commit_stop *c = &pmp_commit;
	unsigned int us;
	size_t i;
	int ret;

	/* A T600x PMP's last requests: withdrawn, DVFS at idle (pmp-report.c) */
	apple_pmp_report_sleep_tail(pmp_device);
	if (apple_pmp_pc_described())
		return apple_pmp_t6000_stop(c);
	ret = apple_rtkit_sleep_idle_polled(c->rtk, c->control, &us);
	apple_rtkit_mailbox_recv_off(c->rtk);
	if (!c->control)
		apple_rtkit_mailbox_status(c->rtk);
	for (i = 0; c->sram && i < c->count; i++)
		c->words[i] = readl_relaxed(c->sram + 4 * i);
	/* Told to idle, it can't carry on whatever it answered: the sleep goes on. The value is
	 * reported before the timer.
	 */
	return ret;
}

/*
 * Whether the PMP's stop can go to the sleep's last step: the sleep driver is built and the
 * DT has a sleep controller for it (apple_pmp_commit_available() registers there).
 */
static bool apple_pmp_sleep_controller(void)
{
	struct device_node *np;

	if (!IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		return false;
	for_each_node_by_name(np, "sleep-controller") {
		if (of_device_is_available(np)) {
			of_node_put(np);
			return true;
		}
	}
	return false;
}

/*
 * Retained J713 power votes have no teardown. Where the PMP registers with the sleep driver,
 * an unbind leaves the firmware running, and a commit with it running reset the SoC (seen on
 * T8140): its sleep registration is what refuses then, every sleep until reboot, since a
 * rebind can't register again. Nothing in that is particular to one SoC.
 */
bool apple_pmp_keep_bound(void)
{
	return apple_pmp_display_retained_board() || apple_pmp_sleep_controller();
}

/* Whether the sleep's last step takes the PMP: registered with the sleep driver, once. */
static bool apple_pmp_commit_available(struct device *dev)
{
	void __iomem *asc = NULL;
	int idx;

	if (pmp_commit_registered)
		return true;
	/*
	 * A T6000 PMP's own stop clears its RUN bit and takes its power away: the sleep driver
	 * gets no ASC, which it would otherwise stop after it, unpowered.
	 */
	if (apple_pmp_pc_described()) {
		if (apple_sleep_coproc_register(dev, NULL, false, apple_pmp_commit_stop_fn, NULL))
			return false;
		pmp_commit_registered = true;
		return true;
	}
	/*
	 * On T6030 macOS never reads ASC CPU_STATUS or clears CPU_CONTROL_RUN
	 * at the PMP's commit stop (t29-mac-t331cap-8B9ClHbz, HV recs 1397438..1397459);
	 * it sends the idle pair, disables mailbox receive, reads mailbox +0x0 once,
	 * and lowers the PMP power word.
	 */
	if (!of_device_is_compatible(dev->of_node, "apple,t6030-pmp-v2")) {
		idx = of_property_match_string(dev->of_node, "reg-names", "asc");
		asc = idx >= 0 ? of_iomap(dev->of_node, idx) : NULL;
		if (!asc)
			return false;
	}
	if (apple_sleep_coproc_register(dev, asc, false, apple_pmp_commit_stop_fn, NULL)) {
		if (asc)
			iounmap(asc);
		return false;
	}
	if (of_device_is_compatible(dev->of_node, "apple,t6030-pmp-v2")) {
		struct device_node *dart_np = of_parse_phandle(dev->of_node, "iommus", 0);

		if (dart_np) {
			int ret = apple_dart_set_pmp_sleep(dart_np);

			of_node_put(dart_np);
			if (ret)
				dev_warn(dev, "could not mark PMP DART for sleep gating: %d\n",
					 ret);
		}
	}
	pmp_commit_registered = true;

	return true;
}

static int apple_pmp_commit_prepare(struct device *dev)
{
	int ret;

	ret = apple_pmp_sleep_prepare(pmp_data, &pmp_commit);
	if (ret)
		return ret;
	/*
	 * Hold RX across T6030 sleep so an early HELLO stays queued until
	 * apple-dart restores pmp_dart and RTKit is ready for a warm restart.
	 */
	if (of_device_is_compatible(dev->of_node, "apple,t6030-pmp-v2") && pmp_commit.rtk) {
		apple_rtkit_hold_rx(pmp_commit.rtk);
		pmp_rx_held = true;
	}
	apple_sleep_coproc_set_ready(dev, true);
	pmp_commit_used = true;
	dev_dbg(dev, "idle and stop left for the sleep's commit\n");

	return 0;
}

/*
 * T6020: at the sleep's commit, interrupts off, the firmware answers no idle request
 * (SET_AP_PWR_STATE(IDLE) unanswered for 200 ms on two J414s, aurora-silicon/linux#3336),
 * and the commit after it never reaches the sleep. The same stop here, interrupts on, idles
 * it in about 22 ms, and both units slept and woke with it. Its stop stays in suspend_late:
 * a sleep refused after this leaves the firmware stopped until the next real sleep.
 */
static bool apple_pmp_stop_late(struct device *dev)
{
	return of_device_is_compatible(dev->of_node, "apple,t6020-pmp-v2");
}

static int apple_pmp_suspend_late(struct device *dev)
{
	bool at_commit = false;
	int ret;

	if (!pm_suspend_via_firmware())
		return 0;

	guard(mutex)(&pmp_lock);
	if (pmp_device != dev || pmp_asleep)
		return 0;
	if (apple_pmp_stop_late(dev)) {
		/*
		 * A dry run stops before the commit, and nothing restarts a stopped firmware
		 * without a real sleep: it stays running, and what its stop needs is checked.
		 */
		if (apple_sleep_dry_run()) {
			ret = apple_pmp_sleep_prepare(pmp_data, &pmp_commit);
			if (ret)
				return dev_err_probe(dev, ret, "firmware can't stop for sleep\n");
			dev_info(dev, "dry run: firmware left running, %zu bytes of SRAM to keep\n",
				 pmp_commit.count * sizeof(u32));
			return 0;
		}
	} else {
		at_commit = apple_pmp_commit_available(dev);
		/* Idled any earlier, a refusal after it would leave it stopped. */
		if (!at_commit && apple_sleep_commit_stops_coprocs()) {
			dev_err(dev, "no stop at the sleep's commit: refusing the sleep\n");
			return -EBUSY;
		}
	}
	apple_pmp_report_sleep(dev, at_commit);
	ret = at_commit ? apple_pmp_commit_prepare(dev) : apple_pmp_sleep(pmp_data);
	if (ret) {
		apple_pmp_report_wake(dev, false);
		return dev_err_probe(dev, ret, "firmware did not go idle for sleep\n");
	}
	pmp_asleep = true;

	return 0;
}

/*
 * T6000, after every sleep its stop ran in, given up or not: a PMP that was powered down starts
 * cold, its SRAM's power and image first, then its own power, its DART, its reset vector and
 * the boot. One whose CPU never went idle cannot boot again; one whose idle was refused runs on.
 */
static int apple_pmp_t6000_start(struct device *dev)
{
	enum apple_pmp_pc_state state = pmp_pc.state;
	int ret;

	pmp_pc.state = PMP_PC_NONE;
	if (state == PMP_PC_RUNNING)
		return 0;
	if (state == PMP_PC_IDLED) {
		apple_rtkit_set_recv_enabled(pmp_commit.rtk, true);
		return -EIO;
	}
	/* Nothing is written into a domain that did not come up */
	ret = apple_pmp_ps_power_up(&pmp_pc.sram);
	if (!ret)
		ret = apple_pmp_sram_restore(pmp_data);
	if (!ret)
		ret = apple_pmp_ps_power_up(&pmp_pc.pmp);
	if (ret) {
		/* The DART stays down; only its interrupt comes back, as it went */
		enable_irq(pmp_pc.dart_irq);
		return ret;
	}
	apple_pmp_dart(true);
	apple_pmp_iorvbar_restore(dev);
	if (ret)
		return ret;
	/* A fresh RTKit state before RUN, so the HELLO cannot be lost */
	ret = apple_pmp_reinit(pmp_data);
	if (ret)
		return ret;
	apple_rtkit_set_recv_enabled(pmp_commit.rtk, true);
	writel(readl(pmp_commit.control) | PMP_ASC_CPU_RUN, pmp_commit.control);
	return apple_pmp_boot(pmp_data);
}

static int apple_pmp_resume_early(struct device *dev)
{
	int ret;

	guard(mutex)(&pmp_lock);
	if (!pmp_asleep)
		return 0;
	/* Left for the commit: if the sleep was refused before it, the firmware never idled. */
	if (pmp_commit_used) {
		bool stopped = apple_sleep_coproc_stopped(dev);
		int wake_err = apple_sleep_coproc_wake_error(dev);

		/* Keep the coprocessor stopped and RX held until a real wake restores power. */
		if (wake_err)
			return pm_resume_via_firmware() ? wake_err : 0;

		pmp_commit_used = false;
		apple_sleep_coproc_set_ready(dev, false);
		if (!pm_resume_via_firmware() && !stopped) {
			if (pmp_rx_held) {
				pmp_rx_held = false;
				apple_rtkit_resume_rx(pmp_commit.rtk);
			}
			pmp_asleep = false;
			apple_pmp_report_wake(dev, true);
			dev_info(dev, "sleep refused before the commit: firmware never stopped\n");
			return 0;
		}
	}
	if (pmp_pc.state != PMP_PC_NONE) {
		pmp_asleep = false;
		ret = apple_pmp_t6000_start(dev);
		if (ret) {
			dev_err(dev, "firmware did not come back from sleep: %d\n", ret);
			apple_pmp_report_wake_unstarted(dev);
		} else {
			apple_pmp_report_wake(dev, true);
		}
		return 0;
	}
	/* A stopped firmware doesn't restart with its power kept: the next real sleep does. */
	if (!pm_resume_via_firmware()) {
		if (pmp_rx_held) {
			pmp_rx_held = false;
			apple_rtkit_resume_rx(pmp_commit.rtk);
		}
		dev_warn(dev, "sleep refused: firmware stays stopped until a real sleep\n");
		return 0;
	}
	pmp_asleep = false;
	pmp_rx_held = false;
	apple_pmp_iorvbar_restore(dev);
	ret = apple_pmp_wake(pmp_data);
	if (ret)
		dev_err(dev, "firmware did not come back from sleep: %d\n", ret);
	else
		dev_dbg(dev, "firmware back from sleep\n");
	/* Requests go back either way: consumers read them from the report too. */
	apple_pmp_report_wake(dev, true);

	return 0;
}

const struct dev_pm_ops apple_pmp_pm_ops = {
	LATE_SYSTEM_SLEEP_PM_OPS(apple_pmp_suspend_late, apple_pmp_resume_early)
};
