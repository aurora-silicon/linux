// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hold the GPU's attached power domain across system sleep when GPU firmware
 * stays live past genpd's suspend_noirq().
 *
 * When a system sleep does not hand control to platform firmware
 * (!pm_suspend_via_firmware()), the GPU driver leaves its firmware running.
 * Some backends also keep firmware running across suspend_noirq() during
 * firmware-driven sleep and defer halting it to the sleep commit hook.
 * genpd would otherwise power the GPU's domain (such as ps_gfx, or
 * pmp_report_gfx and its parent ps_gfx) off in genpd_suspend_noirq(), cutting
 * power under the live coprocessor.
 *
 * Register a temporary GENPD_NOTIFY_PRE_OFF veto notifier on the GPU device's
 * own genpd for the noirq sleep window, matching pcie-apple's consumer-side
 * hold without changing any other power domain.
 *
 * Also stop the GPU firmware for a deep sleep, on the GPUs whose driver has no
 * firmware sleep of its own (T6000), at the sleep's commit, and start it again from the
 * sleep's .finish: see asahi_sleep_fw_park_at_prepare().
 */

#include <linux/bug.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/soc/apple/sleep.h>
#include <linux/suspend.h>
#include <linux/types.h>

#include "sleep_pd.h"

/* The ASC's CPU control word, and its status word after it. */
#define ASAHI_ASC_CPU_CONTROL	0x44
#define ASAHI_ASC_CPU_SIZE	8
#define ASAHI_ASC_CPU_RUN	BIT(4)
/* The AP's ON after the endpoints are started again, as for the display coprocessors */
#define ASAHI_FW_AP_ON_MS	2000

struct asahi_sleep_pd {
	struct notifier_block nb;
	bool active;
	void __iomem *cpu_control;
	/* Its stop registered for this sleep's commit, with the RTKit it stops */
	struct apple_rtkit *rtk;
	bool armed;
	/* The commit ran that stop, and what the firmware answered to its idle */
	bool commit_ran;
	int commit_ret;
	/* It did not start again: only the next deep sleep's power cut brings it back. */
	bool stopped;
	/* Parks it from the sleep's .prepare: see asahi_sleep_fw_park_at_prepare() */
	struct notifier_block prepare_nb;
	struct device *dev;
	void (*park)(struct device *dev);
	/* And starts it again from the sleep's .finish */
	struct notifier_block finish_nb;
	void (*unpark)(struct device *dev);
};

/* IRQ-safe domains invoke power notifiers in atomic context. */
static int asahi_sleep_pd_notify(struct notifier_block *nb,
				 unsigned long action, void *data)
{
	if (action != GENPD_NOTIFY_PRE_OFF)
		return NOTIFY_OK;
	return notifier_from_errno(-EBUSY);
}

static void asahi_sleep_pd_release(struct device *dev, void *res)
{
	struct asahi_sleep_pd *hold = res;

	if (hold->park) {
		apple_sleep_prepare_notifier_unregister(&hold->prepare_nb);
		apple_sleep_finish_notifier_unregister(&hold->finish_nb);
	}
	if (hold->armed) {
		apple_sleep_coproc_unregister(dev);
		hold->armed = false;
	}
	if (hold->active) {
		dev_pm_genpd_remove_notifier(dev);
		hold->active = false;
	}
	if (hold->cpu_control)
		iounmap(hold->cpu_control);
}

int asahi_sleep_pd_init(struct device *dev)
{
	struct asahi_sleep_pd *hold;

	hold = devres_alloc(asahi_sleep_pd_release, sizeof(*hold), GFP_KERNEL);
	if (!hold)
		return -ENOMEM;

	hold->nb.notifier_call = asahi_sleep_pd_notify;
	devres_add(dev, hold);
	return 0;
}

int asahi_sleep_pd_suspend_noirq_hold(struct device *dev, bool hold_firmware)
{
	struct asahi_sleep_pd *hold;
	int ret;

	hold = devres_find(dev, asahi_sleep_pd_release, NULL, NULL);
	/*
	 * A GPU whose firmware the sleep's commit stops: it runs until then, so its domain must
	 * not lose power before. Without a stop registered, the sleep must not go on.
	 */
	if (pm_suspend_via_firmware() && hold && hold->park) {
		if (!hold->armed)
			return -EBUSY;
		hold_firmware = true;
	}
	if (pm_suspend_via_firmware() && !hold_firmware)
		return 0;

	/*
	 * Every current GPU node attaches a single power domain (M2 attaches
	 * pmp_report_gfx with APPLE_USE_PMP, which keeps ps_gfx up as its
	 * parent), so dev->pm_domain is a single genpd that
	 * dev_pm_genpd_is_on() and dev_pm_genpd_add_notifier() target
	 * directly. For a multi-domain GPU node, genpd_dev_pm_attach() leaves
	 * dev->pm_domain unset, so dev_pm_genpd_is_on() would return false and
	 * genpd would power those domains off under live GPU firmware; refuse
	 * sleep with -EBUSY rather than failing open.
	 */
	if (!dev->pm_domain) {
		if (of_count_phandle_with_args(dev->of_node, "power-domains",
					       "#power-domain-cells") > 1) {
			dev_warn_once(dev,
				      "GPU has multiple power domains; sleep hold only supports a single genpd, refusing sleep\n");
			return -EBUSY;
		}
		return 0;
	}

	if (!dev_pm_genpd_is_on(dev))
		return 0;

	if (WARN_ON_ONCE(!hold))
		return -EBUSY;

	if (hold->active)
		return 0;

	ret = dev_pm_genpd_add_notifier(dev, &hold->nb);
	if (ret == -EEXIST) {
		dev_warn(dev, "genpd already has a power notifier; refusing sleep\n");
		return -EBUSY;
	}
	if (ret)
		return ret;

	hold->active = true;
	return 0;
}

int asahi_sleep_pd_suspend_noirq(struct device *dev)
{
	return asahi_sleep_pd_suspend_noirq_hold(dev, false);
}

static struct asahi_sleep_pd *asahi_sleep_pd_get(struct device *dev)
{
	return devres_find(dev, asahi_sleep_pd_release, NULL, NULL);
}

static void __iomem *asahi_sleep_cpu_control(struct device *dev, struct asahi_sleep_pd *hold)
{
	struct resource *res;

	if (hold->cpu_control)
		return hold->cpu_control;
	res = platform_get_resource_byname(to_platform_device(dev), IORESOURCE_MEM, "asc");
	if (!res || resource_size(res) < ASAHI_ASC_CPU_CONTROL + ASAHI_ASC_CPU_SIZE)
		return NULL;
	/* As the bus asks: a posted access to the ASC ends in an SError on these SoCs */
	if (res->flags & IORESOURCE_MEM_NONPOSTED)
		hold->cpu_control = ioremap_np(res->start + ASAHI_ASC_CPU_CONTROL,
					       ASAHI_ASC_CPU_SIZE);
	else
		hold->cpu_control = ioremap(res->start + ASAHI_ASC_CPU_CONTROL, ASAHI_ASC_CPU_SIZE);
	return hold->cpu_control;
}

/*
 * The sleep's commit, past its last refusal: interrupts off, the other CPUs stopped, nothing
 * else running. AP idle and IOP idle over the polled mailbox, as at a park, then receiving off
 * and RUN cleared. The mailbox is detached at .finish, after the wake, as nothing here may
 * sleep. One that did not start again after an earlier sleep has nothing to be told and is
 * stopped as it is. A failed idle can't refuse the sleep any more: the firmware is stopped all
 * the same and is not started again after the wake.
 */
static int asahi_sleep_fw_commit_stop(void *data)
{
	struct asahi_sleep_pd *hold = data;
	unsigned int us = 0;
	int ret = 0;

	hold->commit_ran = true;
	if (!hold->stopped) {
		apple_rtkit_polled_begin(hold->rtk);
		ret = apple_rtkit_polled_ap_idle(hold->rtk, &us);
		if (!ret)
			ret = apple_rtkit_polled_iop_idle(hold->rtk, &us);
		apple_rtkit_polled_end(hold->rtk);
	}
	apple_rtkit_mailbox_recv_off(hold->rtk);
	writel_relaxed(readl_relaxed(hold->cpu_control) & ~ASAHI_ASC_CPU_RUN, hold->cpu_control);
	hold->commit_ret = ret;
	return ret;
}

/**
 * asahi_sleep_fw_park() - Have the GPU firmware stopped at the deep sleep's commit
 * @dev: the GPU
 * @rtk: its RTKit
 *
 * From the sleep's .prepare. The firmware keeps running, and its power domain stays on through
 * the noirq phase. Its stop is registered with the sleep driver as one that runs first at the
 * commit, after the last refusal (apple_sleep_coproc_register_first()), and the GPU's port goes
 * down only after it. So a sleep given up anywhere before the commit, in a dry run too, leaves
 * the firmware running and has nothing to start again.
 *
 * Return: 0, or the error with which nothing is registered: the GPU's suspend_noirq then gives
 * the sleep up, before its domain could lose power under the running firmware.
 */
int asahi_sleep_fw_park(struct device *dev, struct apple_rtkit *rtk)
{
	struct asahi_sleep_pd *hold = asahi_sleep_pd_get(dev);
	int ret;

	if (!hold)
		return -ENODEV;
	if (hold->armed)
		return 0;
	if (!asahi_sleep_cpu_control(dev, hold))
		return -ENODEV;
	hold->rtk = rtk;
	hold->commit_ran = false;
	hold->commit_ret = 0;
	ret = apple_sleep_coproc_register_first(dev, asahi_sleep_fw_commit_stop, hold);
	if (ret) {
		dev_err(dev, "GPU firmware can't be stopped at the sleep's commit: %d\n", ret);
		return ret;
	}
	apple_sleep_coproc_set_ready(dev, true);
	hold->armed = true;
	return 0;
}

static int asahi_sleep_prepare_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct asahi_sleep_pd *hold = container_of(nb, struct asahi_sleep_pd, prepare_nb);

	hold->park(hold->dev);
	return NOTIFY_OK;
}

static int asahi_sleep_finish_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct asahi_sleep_pd *hold = container_of(nb, struct asahi_sleep_pd, finish_nb);

	hold->unpark(hold->dev);
	return NOTIFY_OK;
}

/**
 * asahi_sleep_fw_park_at_prepare() - Have the GPU firmware stopped at the sleep's commit
 * @dev: the GPU, being probed
 * @park: registers the stop at the sleep's .prepare, through asahi_sleep_fw_park() with its
 *	  RTKit
 * @unpark: starts it again, or leaves it running, through asahi_sleep_fw_unpark() with its RTKit
 *
 * The sleep's .finish, which follows every .prepare, given up or not, starts a firmware stopped
 * at the commit again: after the PMP's restart and the AOP's wake notice, before the SMC is told
 * of the wake. Unregistered with the GPU's binding.
 *
 * Return: 0 or a negative error.
 */
int asahi_sleep_fw_park_at_prepare(struct device *dev, void (*park)(struct device *dev),
				   void (*unpark)(struct device *dev))
{
	struct asahi_sleep_pd *hold = asahi_sleep_pd_get(dev);
	int ret;

	if (!hold)
		return -ENODEV;
	if (hold->park)
		return 0;
	hold->dev = dev;
	hold->prepare_nb.notifier_call = asahi_sleep_prepare_notify;
	hold->finish_nb.notifier_call = asahi_sleep_finish_notify;
	hold->park = park;
	hold->unpark = unpark;
	ret = apple_sleep_finish_notifier_register(&hold->finish_nb);
	if (!ret) {
		ret = apple_sleep_prepare_notifier_register(&hold->prepare_nb);
		if (ret)
			apple_sleep_finish_notifier_unregister(&hold->finish_nb);
	}
	if (ret)
		hold->park = NULL;
	return ret;
}

/*
 * After the power cut, with the CPU still stopped: the mailbox and handshake afresh with the
 * buffers kept, RUN, the IOP's INIT and endpoint map, every endpoint started again, then the
 * AP's ON.
 */
static int asahi_sleep_fw_restart(struct apple_rtkit *rtk, void __iomem *ctl)
{
	u32 control = readl_relaxed(ctl);
	int ret;

	ret = apple_rtkit_reinit_keep(rtk);
	if (ret)
		return ret;
	writel_relaxed(control | ASAHI_ASC_CPU_RUN, ctl);
	ret = apple_rtkit_wake_keep_ap(rtk);
	if (ret)
		return ret;
	ret = apple_rtkit_restart_started_eps(rtk);
	if (ret)
		return ret;
	return apple_rtkit_ap_power_timeout(rtk, true, ASAHI_FW_AP_ON_MS);
}

/**
 * asahi_sleep_fw_unpark() - Start the GPU firmware stopped at the sleep's commit again
 * @dev: the GPU
 * @rtk: its RTKit
 *
 * From the sleep's .finish, which follows every sleep that reached its .prepare, given up or
 * not, and before the SMC is told of the wake. The stop is unregistered. A sleep given up before
 * its commit never ran it: the firmware is running, and nothing is done. After the commit only a
 * real sleep comes back here (else the machine restarts): the mailbox is detached and the
 * firmware started again with its buffers kept. The GPU's .resume calls it again, and then finds
 * nothing to do.
 *
 * Return: 0, or the error with which the firmware stays stopped.
 */
int asahi_sleep_fw_unpark(struct device *dev, struct apple_rtkit *rtk)
{
	struct asahi_sleep_pd *hold = asahi_sleep_pd_get(dev);
	int ret;

	if (!hold || !hold->armed)
		return 0;
	hold->armed = false;
	apple_sleep_coproc_unregister(dev);
	if (!hold->commit_ran) {
		dev_info(dev, "sleep ended before its commit: GPU firmware left running\n");
		return 0;
	}
	hold->commit_ran = false;
	apple_rtkit_detach_keep(rtk);
	if (hold->commit_ret) {
		dev_err(dev, "GPU firmware did not idle at the sleep's commit: %d; the next deep sleep starts it\n",
			hold->commit_ret);
		hold->stopped = true;
		return hold->commit_ret;
	}
	ret = asahi_sleep_fw_restart(rtk, hold->cpu_control);
	hold->stopped = ret;
	if (ret)
		dev_err(dev, "GPU firmware did not start again: %d; the next deep sleep starts it\n",
			ret);
	else
		dev_info(dev, "GPU firmware stopped at the sleep's commit and started again\n");
	return ret;
}

int asahi_sleep_pd_resume_noirq(struct device *dev)
{
	struct asahi_sleep_pd *hold;

	hold = devres_find(dev, asahi_sleep_pd_release, NULL, NULL);
	if (!hold || !hold->active)
		return 0;

	dev_pm_genpd_remove_notifier(dev);
	hold->active = false;
	return 0;
}
