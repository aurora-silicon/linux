// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * ane_t6021_rtclient_pm.c — T6021 (H14 / M2) ANE multi-domain genpd and power
 * gate management, firmware restart/recovery, and system/runtime PM.
 */

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>

#include "ane_pm.h"
#include "ane_t6021_rtclient.h"

/*
 * A job that hangs the engine leaves the ANE CPU busy: clearing RUN never
 * brings STOPPED. The vendor driver then powers the CPU off through its
 * power controller and cold-starts the firmware later; it never resets the
 * live CPU domain (doing so resets the SoC). 1: power the CPU and engine
 * domains off through genpd (children first, each PMGR transition run by
 * its state machine, the DARTs kept powered), read them all back off and
 * cold-boot. 0: keep the instance quarantined until reboot.
 */
unsigned int ane_t6021_hung_stop = 1;
module_param_named(hung_stop, ane_t6021_hung_stop, uint, 0644);
MODULE_PARM_DESC(hung_stop,
		 "After a hung job (T8112: ANE CPU left busy; H16: session quarantined): 1 power the ANE off through its power domains and cold-boot (default), 0 keep it quarantined until reboot.");

/* How long a busy CPU may take to stop by itself before it is powered off. */
unsigned int ane_t6021_hung_settle_ms = 100;
module_param_named(hung_settle_ms, ane_t6021_hung_settle_ms, uint, 0644);
MODULE_PARM_DESC(hung_settle_ms,
		 "Extra wait after a hung job before the power-off (T8112: for STOPPED; H16: after RUN clear) (ms, default 100, max 60000).");

static LIST_HEAD(ane_rtclient_pd_list);
static DEFINE_MUTEX(ane_rtclient_pd_lock);
static bool ane_rtclient_pinned;

static void ane_rtclient_pd_free(struct ane_rtclient_pd *pd)
{
	list_del(&pd->list);
	if (pd->pwgate_base)
		iounmap(pd->pwgate_base);
	kfree(pd->pd_dev);
	kfree(pd->pd_link);
	kfree(pd);
}

/*
 * T8112 power gate. A word in the "set" window gates the ANE: bits 29:28
 * set (the word reads 0x30000000) is closed, both clear is open. It must be
 * open before the ANE CPU power state (ane_sys_cpu) turns on and is closed
 * again after that state turns off, with ane_sys, the parent, on both
 * times. power-domains[0] is ane_sys_cpu, and genpd calls this notifier
 * after ane_sys is on and before ane_sys_cpu is written (PRE_ON), and
 * after ane_sys_cpu is off and before ane_sys goes off (OFF), which is that
 * order. Only the two known values are written. Any other word fails the
 * power-up without a write.
 */
#define ANE_PWGATE_CLOSED	GENMASK(29, 28)
#define ANE_PWGATE_POLL_US	10
#define ANE_PWGATE_TIMEOUT_US	100000

static int ane_rtclient_pwgate_notify(struct notifier_block *nb,
				      unsigned long action, void *data)
{
	struct ane_rtclient_pd *pd =
		container_of(nb, struct ane_rtclient_pd, pwgate_nb);
	u32 gate;
	int ret;

	if (action == GENPD_NOTIFY_OFF)
		WRITE_ONCE(pd->cpu_off_count, pd->cpu_off_count + 1);
	if (!pd->pwgate)
		return action == GENPD_NOTIFY_OFF ||
		       action == GENPD_NOTIFY_PRE_ON ? NOTIFY_OK : NOTIFY_DONE;

	switch (action) {
	case GENPD_NOTIFY_PRE_ON:
		gate = readl(pd->pwgate);
		if (!(gate & ANE_PWGATE_CLOSED))
			return NOTIFY_OK;
		if (gate != ANE_PWGATE_CLOSED) {
			dev_err(pd->dev, "power gate word %#x is not a known state\n",
				gate);
			return notifier_from_errno(-EIO);
		}
		writel(0, pd->pwgate);
		ret = readl_poll_timeout_atomic(pd->pwgate, gate,
						!(gate & ANE_PWGATE_CLOSED),
						ANE_PWGATE_POLL_US,
						ANE_PWGATE_TIMEOUT_US);
		if (ret) {
			writel(ANE_PWGATE_CLOSED, pd->pwgate);
			dev_err(pd->dev, "power gate did not open (word %#x)\n",
				gate);
			return notifier_from_errno(ret);
		}
		pd->pwgate_opened = true;
		return NOTIFY_OK;
	case GENPD_NOTIFY_OFF:
		if (!pd->pwgate_opened)
			return NOTIFY_OK;
		pd->pwgate_opened = false;
		writel(ANE_PWGATE_CLOSED, pd->pwgate);
		ret = readl_poll_timeout_atomic(pd->pwgate, gate,
						(gate & ANE_PWGATE_CLOSED) ==
						ANE_PWGATE_CLOSED,
						ANE_PWGATE_POLL_US,
						ANE_PWGATE_TIMEOUT_US);
		if (ret)
			dev_warn(pd->dev, "power gate did not close (word %#x)\n",
				 gate);
		return NOTIFY_OK;
	default:
		return NOTIFY_DONE;
	}
}

/*
 * Register the power-domains[0] notifier before its device link is created:
 * the link resumes the domain at once. Every SoC on the legacy restart path
 * gets it (system resume needs the power-off count); only T8112 also has
 * the power gate.
 */
static int ane_rtclient_pwgate_add(struct ane_rtclient *ane,
				   struct ane_rtclient_pd *pd)
{
	int ret;

	if ((!ane->soc->pwgate_off && ane->soc->platform) || pd->pwgate_nb_added)
		return 0;
	if (ane->soc->pwgate_off && !pd->pwgate_base) {
		pd->pwgate_base = of_iomap(ane->dev->of_node, 2);
		if (!pd->pwgate_base)
			return -ENOMEM;
		pd->pwgate = pd->pwgate_base + ane->soc->pwgate_off;
	}
	pd->pwgate_nb.notifier_call = ane_rtclient_pwgate_notify;
	ret = dev_pm_genpd_add_notifier(pd->pd_dev[0], &pd->pwgate_nb);
	/* Without the count, system resume trusts the PM core (the gate is
	 * required, the count only makes resume stricter).
	 */
	if (ret)
		return ane->soc->pwgate_off ? ret : 0;
	pd->pwgate_nb_added = true;
	return 0;
}

int ane_rtclient_attach_genpd(struct ane_rtclient *ane)
{
	struct device *dev = ane->dev;
	struct ane_rtclient_pd *pd = NULL;
	int count, i, err = 0;

	count = of_count_phandle_with_args(dev->of_node, "power-domains",
					   "#power-domain-cells");
	if (count == -ENOENT)
		return 0;
	if (count < 0)
		return count;
	if (count <= 1)
		return 0;

	mutex_lock(&ane_rtclient_pd_lock);
	list_for_each_entry(pd, &ane_rtclient_pd_list, list)
		if (pd->dev == dev)
			goto found;

	pd = kzalloc_obj(*pd);
	if (!pd) {
		err = -ENOMEM;
		goto out;
	}
	INIT_LIST_HEAD(&pd->list);
	pd->dev = dev;
	pd->pd_dev = kcalloc(count, sizeof(*pd->pd_dev), GFP_KERNEL);
	pd->pd_link = kcalloc(count, sizeof(*pd->pd_link), GFP_KERNEL);
	if (!pd->pd_dev || !pd->pd_link) {
		ane_rtclient_pd_free(pd);
		pd = NULL;
		err = -ENOMEM;
		goto out;
	}
	list_add_tail(&pd->list, &ane_rtclient_pd_list);

found:
	for (i = pd->count; i < count; i++) {
		if (!pd->pd_dev[i]) {
			pd->pd_dev[i] = dev_pm_domain_attach_by_id(dev, i);
			if (IS_ERR_OR_NULL(pd->pd_dev[i])) {
				err = IS_ERR(pd->pd_dev[i]) ?
				      PTR_ERR(pd->pd_dev[i]) : -ENODEV;
				pd->pd_dev[i] = NULL;
				goto out;
			}
		}
		if (i == 0) {
			err = ane_rtclient_pwgate_add(ane, pd);
			if (err)
				goto out;
		}
		if (!pd->pd_link[i]) {
			if (!ane_rtclient_pinned) {
				if (!try_module_get(THIS_MODULE)) {
					err = -ENODEV;
					goto out;
				}
				ane_rtclient_pinned = true;
			}
			pd->pd_link[i] =
				device_link_add(dev, pd->pd_dev[i],
						DL_FLAG_STATELESS |
						DL_FLAG_PM_RUNTIME |
						DL_FLAG_RPM_ACTIVE);
			if (!pd->pd_link[i]) {
				err = -EINVAL;
				goto out;
			}
		}
		pd->count = i + 1;
	}

	dev_dbg(dev, "BOOT-PHASE genpd domains attached: %d\n", count);
out:
	mutex_unlock(&ane_rtclient_pd_lock);
	return err;
}

void ane_rtclient_detach_genpd(struct device *dev)
{
	struct ane_rtclient_pd *pd, *tmp;
	int count, i;

	count = of_count_phandle_with_args(dev->of_node, "power-domains",
					   "#power-domain-cells");
	if (count <= 1)
		return;

	mutex_lock(&ane_rtclient_pd_lock);
	list_for_each_entry_safe(pd, tmp, &ane_rtclient_pd_list, list) {
		if (pd->dev != dev)
			continue;
		for (i = count - 1; i >= 0; i--) {
			if (pd->pd_link[i])
				device_link_del(pd->pd_link[i]);
			/*
			 * genpd keeps a notifier past detach, so drop it first.
			 * The domain may then go off with the gate open, the
			 * state between the two power-up steps.
			 */
			if (i == 0 && pd->pwgate_nb_added) {
				dev_pm_genpd_remove_notifier(pd->pd_dev[0]);
				pd->pwgate_nb_added = false;
			}
			if (pd->pd_dev[i])
				dev_pm_domain_detach(pd->pd_dev[i], true);
		}
		ane_rtclient_pd_free(pd);
		if (list_empty(&ane_rtclient_pd_list) && ane_rtclient_pinned) {
			module_put(THIS_MODULE);
			ane_rtclient_pinned = false;
		}
		break;
	}
	mutex_unlock(&ane_rtclient_pd_lock);
}

static int ane_rtclient_engine_accessible(struct ane_rtclient *ane)
{
	if (FIELD_GET(ANE_PS_ACTUAL,
		      readl(ane->pmgr + ane->soc->ps_cpu_off)) != ANE_PS_ON)
		return -EIO;
	if (ane->soc->pwgate_off &&
	    (IS_ERR_OR_NULL(ane->set) ||
	     readl(ane->set + ane->soc->pwgate_off) & GENMASK(29, 28)))
		return -EACCES;
	return 0;
}

static bool ane_rtclient_domains_off(struct ane_rtclient_cycle *cycle)
{
	struct ane_rtclient *ane = cycle->ane;

	if (readl(ane->pmgr + ane->soc->ps_cpu_off) & ANE_PS_ACTUAL)
		return false;
	/* Firmware controls these seven PMGR words itself. Logical genpd
	 * state alone cannot prove they stayed off during CPU shutdown.
	 */
	for (int i = 0; i < 7; i++)
		if (readl(ane->pmgr + ane->engine_ps_off + i * 8) & ANE_PS_ACTUAL)
			return false;
	for (int i = 0; i < cycle->pd->count; i++)
		if (dev_pm_genpd_is_on(cycle->pd->pd_dev[i]))
			return false;
	return true;
}

static int ane_rtclient_verify_off(void *ctx)
{
	struct ane_rtclient_cycle *cycle = ctx;
	bool off;

	return read_poll_timeout(ane_rtclient_domains_off, off, off,
				100, 100000, false, cycle);
}

static void ane_rtclient_reap_retired(struct ane_rtclient *ane)
{
	struct ane_rtclient_retired *r, *next;

	list_for_each_entry_safe(r, next, &ane->retired, node) {
		for (u32 i = 0; i < r->allocated; i++)
			if (r->buffers[i].cpu)
				dma_free_coherent(ane->dev, r->buffers[i].size,
						  r->buffers[i].cpu, r->buffers[i].dma);
		devm_kfree(ane->dev, r->buffers);
		if (r->boot.pool)
			dma_free_coherent(ane->dev, ANE_T6021_BOOT_POOL_SIZE,
					  r->boot.pool, r->boot.pool_dva);
		if (r->boot.ipc)
			dma_free_coherent(ane->dev, r->boot.ipc_size,
					  r->boot.ipc, r->boot.ipc_dva);
		if (r->boot.heap)
			dma_free_coherent(ane->dev, r->boot.heap_size,
					  r->boot.heap, r->boot.heap_dva);
		list_del(&r->node);
		kfree(r);
	}
	ane->retired_bytes = 0;
	ane->retired_allocated = 0;
	ane->retired_count = 0;
}

/* Ask the firmware to shut down and wait until its dispatcher took the
 * command. Only a live, idle instance can take it: after a timeout the
 * command worker is blocked and nothing can overtake the stuck command, so
 * this is never tried then.
 */
static int ane_rtclient_rs_power_down(void *ctx)
{
	struct ane_rtclient_restart *rs = ctx;
	struct ane_rtclient *ane = rs->ane;
	u16 mark;
	int ret;

	if (!ane->cmd_buf)
		return -ENODEV;
	memset(ane->cmd_buf->cpu, 0, SZ_16K);
	ret = ane_rtclient_legacy_post(ane, ane->cmd_buf,
				       ANE_T6021_POWER_DOWN_LEN,
				       ANE_T6021_CMD_POWER_DOWN, 1);
	/* Nothing was posted: the instance keeps serving. */
	rs->live = ret == -EINVAL;
	if (!ret)
		ret = read_poll_timeout(ane_rtclient_cmd_mark, mark, !mark, 50,
					100000, false, ane->cmd_buf);
	dev_info(ane->dev, "restart: POWER_DOWN %s %d (CPU_STATUS %#x)\n",
		 ret ? "not taken" : "taken", ret,
		 readl(ane->engine + ANE_ASC_CPU_STATUS));
	return ret;
}

/* The shutdown path ends in WFI. IDLE is also set at ordinary idle points,
 * so require it on twenty reads 100 us apart after the command was taken.
 */
static int ane_rtclient_rs_wait_idle(void *ctx)
{
	struct ane_rtclient_restart *rs = ctx;
	void __iomem *st = rs->ane->engine + ANE_ASC_CPU_STATUS;
	unsigned long until = jiffies + msecs_to_jiffies(100);
	unsigned int run = 0;

	while (time_before(jiffies, until)) {
		run = readl(st) & ANE_ASC_CPU_STATUS_IDLE ? run + 1 : 0;
		if (run >= 20)
			return 0;
		usleep_range(100, 150);
	}
	return -ETIMEDOUT;
}

/* Clear RUN (read-modify-write, read back), then require STOPPED with RUN
 * clear. Nothing is powered off unless this returns zero.
 */
static int ane_rtclient_rs_halt(void *ctx)
{
	struct ane_rtclient_restart *rs = ctx;
	struct ane_rtclient *ane = rs->ane;
	void __iomem *ctl = ane->engine + ANE_ASC_CPU_CONTROL;
	u32 status;
	int ret;

	ret = ane_rtclient_engine_accessible(ane);
	if (ret)
		return ret;
	writel(readl(ctl) & ~ANE_ASC_CPU_CONTROL_RUN, ctl);
	readl(ctl);
	ret = readl_poll_timeout(ane->engine + ANE_ASC_CPU_STATUS, status,
				 (status & ANE_ASC_CPU_STATUS_STOPPED) &&
				 !(status & ANE_ASC_CPU_STATUS_RUNNING),
				 100, 100000);
	if (!ret && (readl(ctl) & ANE_ASC_CPU_CONTROL_RUN))
		ret = -EBUSY;
	dev_info(ane->dev, "restart: ASC stop %s: CPU_STATUS %#x CPU_CONTROL %#x\n",
		 ret ? "NOT proven" : "proven", status, readl(ctl));
	/* RUN is clear but the core never stopped: a busy core, not a gone one. */
	if (ret == -ETIMEDOUT && !(readl(ctl) & ANE_ASC_CPU_CONTROL_RUN))
		return ANE_T6021_ASC_BUSY;
	return ret;
}

static void ane_rtclient_log_ps(struct ane_rtclient *ane, const char *what)
{
	u32 ps[7] = {};

	if (ane->engine_ps_valid)
		for (int i = 0; i < 7; i++)
			ps[i] = readl(ane->pmgr + ane->engine_ps_off + i * 8);
	dev_info(ane->dev,
		 "%s: PMGR cpu %#x engine %#x %#x %#x %#x %#x %#x %#x\n", what,
		 readl(ane->pmgr + ane->soc->ps_cpu_off), ps[0], ps[1], ps[2],
		 ps[3], ps[4], ps[5], ps[6]);
}

/*
 * A busy core after a timeout (unplanned only): give it hung_settle_ms to
 * stop by itself, then let the power cycle contain it. Only the PMGR power
 * state machines act on it, children first; nothing touches the engine
 * once its domains start to go off.
 */
static int ane_rtclient_rs_contain(void *ctx)
{
	struct ane_rtclient_restart *rs = ctx;
	struct ane_rtclient *ane = rs->ane;
	u32 status;
	int ret;

	if (!ane_t6021_hung_stop || !rs->unplanned)
		return -EOPNOTSUPP;
	ret = ane_rtclient_engine_accessible(ane);
	if (ret)
		return ret;
	ret = readl_poll_timeout(ane->engine + ANE_ASC_CPU_STATUS, status,
				 (status & ANE_ASC_CPU_STATUS_STOPPED) &&
				 !(status & ANE_ASC_CPU_STATUS_RUNNING),
				 1000, min(ane_t6021_hung_settle_ms, 60000U) * 1000ULL);
	if (!ret) {
		dev_info(ane->dev, "restart: ASC stopped late (CPU_STATUS %#x)\n",
			 status);
		return 0;
	}
	ane_rtclient_log_ps(ane, "restart: busy ASC");
	dev_info(ane->dev,
		 "restart: ASC busy after a hung job (CPU_STATUS %#x); powering the ANE off through its domains\n",
		 status);
	rs->busy = true;
	return 0;
}

/*
 * Keep the ANE DARTs (and with them ane_sys, the outer supply) powered while
 * a busy core goes off, so translation stays up for anything still in flight.
 */
static void ane_rtclient_hold_darts(struct ane_rtclient_restart *rs)
{
	struct device_node *np = rs->ane->dev->of_node;
	struct of_phandle_args args;

	for (int i = 0; rs->darts < ANE_RTCLIENT_MAX_DARTS &&
	     !of_parse_phandle_with_args(np, "iommus", "#iommu-cells", i, &args);
	     i++) {
		struct platform_device *pdev = of_find_device_by_node(args.np);

		of_node_put(args.np);
		if (!pdev)
			continue;
		if (pm_runtime_resume_and_get(&pdev->dev) < 0) {
			dev_warn(rs->ane->dev, "restart: %s not held powered\n",
				 dev_name(&pdev->dev));
			put_device(&pdev->dev);
			continue;
		}
		rs->dart[rs->darts++] = &pdev->dev;
	}
}

static void ane_rtclient_release_darts(struct ane_rtclient_restart *rs)
{
	while (rs->darts) {
		struct device *dart = rs->dart[--rs->darts];

		pm_runtime_put(dart);
		put_device(dart);
	}
}

/* Shared post-power-transition admission, including system resume. */
static int ane_rtclient_rs_ready(void *ctx)
{
	struct ane_rtclient_restart *rs = ctx;
	struct ane_rtclient *ane = rs->ane;
	u32 status;
	int ret;

	ret = ane_rtclient_engine_accessible(ane);
	if (ret)
		return ret;
	status = readl(ane->engine + ANE_ASC_CPU_STATUS);
	if ((status & ANE_ASC_CPU_STATUS_RUNNING) ||
	    !(status & ANE_ASC_CPU_STATUS_STOPPED) ||
	    (readl(ane->engine + ANE_ASC_CPU_CONTROL) & ANE_ASC_CPU_CONTROL_RUN))
		return -EBUSY;
	return 0;
}

static int ane_rtclient_rs_power_cycle(void *ctx)
{
	struct ane_rtclient_restart *rs = ctx;
	struct ane_rtclient *ane = rs->ane;
	int ret;

	if (rs->busy)
		ane_rtclient_hold_darts(rs);
	/* Probe retains one consumer reference for this firmware lifetime. */
	ret = ane_pm_cycle(ane->dev, rs->cycle.pd->pd_dev, rs->cycle.pd->count,
			   ane_rtclient_verify_off, &rs->cycle);
	ane_rtclient_release_darts(rs);
	if (rs->busy)
		ane_rtclient_log_ps(ane, ret ? "restart: busy ASC cycle failed" :
				    "restart: busy ASC cycled");
	if (ret)
		return ret;
	/* The cold CPU must read STOPPED with RUN clear before it boots. */
	return ane_rtclient_rs_ready(ctx);
}

static int ane_rtclient_rs_boot(void *ctx)
{
	struct ane_rtclient_restart *rs = ctx;
	struct ane_rtclient *ane = rs->ane;
	struct ane_rtclient_retired *retired = rs->retired;
	struct ane_t6021 *a = ane->fw;
	int ret;

	/* No old allocation is discarded until the new boot is validated. */
	retired->buffers = ane->legacy_buffers;
	retired->allocated = ane->legacy_allocated;
	retired->bytes = ane->legacy_bytes;
	retired->boot = (struct ane_t6021_boot_allocs) {
		.pool = a->boot_pool, .pool_dva = a->boot_pool_iova,
		.ipc = a->boot_ipc, .ipc_dva = a->boot_ipc_iova,
		.ipc_size = a->boot_ipc_size,
		.heap = a->boot_heap, .heap_dva = a->boot_heap_iova,
		.heap_size = a->boot_heap_size,
	};
	list_add_tail(&retired->node, &ane->retired);
	rs->retired = NULL;
	ane->retired_count++;
	ane->retired_bytes += retired->bytes;
	ane->retired_allocated += retired->allocated;
	ane_t6021_boot_release_pin(a);
	a->boot_pool = NULL;
	a->boot_ipc = NULL;
	a->boot_heap = NULL;
	a->boot_pool_iova = 0;
	a->boot_ipc_iova = 0;
	a->boot_heap_iova = 0;
	a->boot_ipc_size = 0;
	a->boot_heap_size = 0;
	ane->legacy_buffers = rs->fresh;
	rs->fresh = NULL;
	ane->legacy_allocated = 0;
	ane->legacy_live = 0;
	ane->legacy_bytes = 0;
	ane->legacy_malloc_cursor = 0;
	memset(ane->legacy_cmd_cursor, 0, sizeof(ane->legacy_cmd_cursor));
	memset(ane->channels, 0, sizeof(ane->channels));
	memset(ane->channel_snapshot, 0, sizeof(ane->channel_snapshot));
	ane->cmd_buf = NULL;
	ane->chman_ok = false;
	ane->held = false;
	ane_t6021_fw_perf_mode = false;

	ret = ane_t6021_fwload_reload(a);
	if (ret)
		return ret;
	ret = ane_t6021_boot_start(a, 0, ane_t6021_fw_start_table_mode, 0);
	ane->held = a->cpu_started;
	if (ret || !a->fw_alive || !a->booted)
		return ret ?: -ETIMEDOUT;
	ane_rtclient_validate_chman(ane);
	if (!ane->chman_ok ||
	    !ane_t6021_chman_host_init(a->boot_ipc, a->boot_ipc_size,
				       a->boot_ipc_iova))
		return -EPROTO;
	dma_wmb();
	writel(ANE_T6021_BOOT_ACK,
	       ane_rtclient_engine_ptr(ane, ANE_MBI_SCRATCH0 + 4 * 3,
				       sizeof(u32)));
	ret = ane_rtclient_legacy_alloc(ane, SZ_16K);
	if (ret < 0)
		return ret;
	ane->cmd_buf = &ane->legacy_buffers[ret];
	memset(ane->cmd_buf->cpu, 0, SZ_16K);
	/* The firmware lock still fences commands; BO_INIT also checks recovering.
	 * Clearing the old latch lets transport validation detect a new error.
	 */
	atomic_set(&ane_t6021_quarantined, 0);
	ret = ane_rtclient_legacy_exchange(ane, ane->cmd_buf, 16, 0x03, 1,
					   jiffies + msecs_to_jiffies(3000));
	if (!ret && !READ_ONCE(((u32 *)ane->cmd_buf->cpu)[2]))
		ret = -EPROTO;
	if (ret)
		return ret;
	if (ane->desired_perf) {
		ret = ane_rtclient_send_perf_mode(ane, jiffies + msecs_to_jiffies(3000));
		if (ret)
			return ret;
	}
	return atomic_read(&ane_t6021_quarantined) ? -EIO : 0;
}

static const struct ane_t6021_restart_ops ane_rtclient_restart_ops = {
	.power_down = ane_rtclient_rs_power_down,
	.wait_idle = ane_rtclient_rs_wait_idle,
	.halt = ane_rtclient_rs_halt,
	.contain = ane_rtclient_rs_contain,
	.power_cycle = ane_rtclient_rs_power_cycle,
	.boot = ane_rtclient_rs_boot,
};

/* Allocate the lifetime owner's transaction before either PM path stops it.
 * The same transaction survives the system power boundary in sleep_restart.
 */
static int ane_rtclient_rs_prepare(struct ane_rtclient_restart *rs)
{
	struct ane_rtclient *ane = rs->ane;
	struct ane_t6021 *a = ane->fw;
	struct ane_rtclient_pd *pd;
	unsigned int domains = ane->soc->soc == 0x8112 ? 7 : 8;

	lockdep_assert_held(&ane_t6021_fw_lock);
	if (!ane->registered)
		return -EOPNOTSUPP;
	/* Only the qualified, Linux-owned legacy boot profile can restart.
	 * Borrowed firmware, RTKit and later-generation ownership stay fenced.
	 */
	if (ane->soc->platform || !a || ane->rtk ||
	    !ane_t6021_legacy_only || !ane_t6021_scratch3_ack ||
	    !ane_t6021_legacy_query || ane_t6021_fw_start_rtb_mode ||
	    ane_t6021_fw_start_table_mode != 2 || !ane_t6021_fwload_recoverable(a))
		return -EOPNOTSUPP;
	/* Keep failed-boot retention bounded and charged against existing caps. */
	if (ane->retired_count >= 2 || ane_t6021_bo_epoch == U64_MAX)
		return -ENOSPC;
	mutex_lock(&ane_rtclient_pd_lock);
	list_for_each_entry(pd, &ane_rtclient_pd_list, list)
		if (pd->dev == ane->dev && pd->count == domains)
			rs->cycle.pd = pd;
	mutex_unlock(&ane_rtclient_pd_lock);
	if (!rs->cycle.pd || !ane->engine_ps_valid)
		return -EOPNOTSUPP;
	rs->retired = kzalloc_obj(*rs->retired);
	if (!rs->retired)
		return -ENOMEM;
	rs->fresh = devm_kcalloc(ane->dev, ANE_LEGACY_ALLOCS, sizeof(*rs->fresh),
				 GFP_KERNEL);
	if (!rs->fresh) {
		kfree(rs->retired);
		return -ENOMEM;
	}

	WRITE_ONCE(ane->recovering, true);
	cancel_delayed_work_sync(&ane->poll_work);
	return 0;
}

/* Commit or retain the lifetime owner's transaction in exactly one place. */
static int ane_rtclient_rs_finish(struct ane_rtclient_restart *rs, bool planned,
				  enum ane_t6021_restart_stage stage, int ret)
{
	struct ane_rtclient *ane = rs->ane;

	lockdep_assert_held(&ane_t6021_fw_lock);
	if (ret)
		goto failed;
	/* Opaque IDs never alias a new firmware instance; programs files still
	 * hold load again on their next use. Advance the BO epoch only after
	 * old DMA and the new boot are verified.
	 */
	ane_t6021_bo_new_epoch();
	ane_t6021_progtab_restarted(&ane_t6021_progtab, &ane_t6021_progtab_ops,
				    ane);
	ane_rtclient_reap_retired(ane);
	WRITE_ONCE(ane->recovering, false);
	ane->sleep_pm.state = ANE_T6021_PM_ACTIVE;
	dev_info(ane->dev, "firmware %s; programs reload on next use\n",
		 planned ? "restarted" : "recovered");
	return 0;

failed:
	if (rs->fresh)
		devm_kfree(ane->dev, rs->fresh);
	kfree(rs->retired);
	/* A POWER_DOWN that was never posted left the instance in service.
	 * Once posted, the firmware is shut down or about to be.
	 */
	if (!rs->live)
		atomic_set(&ane_t6021_quarantined, 1);
	WRITE_ONCE(ane->recovering, false);
	dev_err(ane->dev,
		"firmware %s failed at %s: %d; DMA backing and any live-CPU pin retained\n",
		planned ? "restart" : "recovery",
		stage == ANE_T6021_RESTART_STOP ? "the ASC stop" :
		stage == ANE_T6021_RESTART_CYCLE ? "the power cycle" : "the boot",
		ret);
	return ret;
}

/*
 * Cold-restart the Linux-owned firmware. @planned: the instance is live and
 * idle (the caller holds the firmware lock, so no command or call is in
 * flight) and is asked to shut down first. Otherwise a command timed out
 * and only the RUN clear is tried. The ASC must be proven stopped before
 * its domains go off; if it is not, nothing changes and the device stays
 * quarantined with every mapping, its power claim and its pin.
 */
static int __ane_rtclient_recover(struct ane_rtclient *ane, bool planned)
{
	struct ane_rtclient_restart rs = {
		.ane = ane, .cycle.ane = ane, .unplanned = !planned,
	};
	enum ane_t6021_restart_stage stage = ANE_T6021_RESTART_STOP;
	int ret;

	lockdep_assert_held(&ane_t6021_fw_lock);
	if (!ane->registered)
		return -EOPNOTSUPP;
	if (!planned && !atomic_read(&ane_t6021_quarantined))
		return 0;
	ret = ane_rtclient_rs_prepare(&rs);
	if (ret)
		return ret;
	ret = ane_t6021_restart_run(&ane_rtclient_restart_ops, &rs, planned, &stage);
	return ane_rtclient_rs_finish(&rs, planned, stage, ret);
}

int ane_rtclient_recover(struct ane_rtclient *ane)
{
	return __ane_rtclient_recover(ane,
		!atomic_read(&ane_t6021_quarantined) &&
		ane->sleep_pm.state == ANE_T6021_PM_FAILED);
}

/*
 * The restart for room: every resident program is HELD (its load or unload
 * outcome is unknown), so none can be given back, and a new one must load.
 */
int ane_rtclient_restart(struct ane_rtclient *ane)
{
	int ret;

	if (atomic_read(&ane_t6021_quarantined))
		return -EIO;
	dev_info(ane->dev, "restart: %u programs resident, none can be unloaded\n",
		 ane_t6021_progtab_resident(&ane_t6021_progtab));
	ret = __ane_rtclient_recover(ane, true);
	return ret == -EOPNOTSUPP || ret == -ENOSPC ? -ENOSPC : ret;
}

/* System PM owns the supplier transition and holds a consumer reference.
 * Reuse the lifetime stop/boot/commit boundaries without invoking the
 * runtime power-cycle transaction. Runtime PM is disabled in the late/noirq
 * phases, after this stop and before the normal resume callback.
 */
static int ane_rtclient_sleep_stop(void *ctx)
{
	struct ane_rtclient *ane = ctx;
	struct ane_rtclient_restart *rs;
	bool planned = !atomic_read(&ane_t6021_quarantined);
	int ret;

	lockdep_assert_held(&ane_t6021_fw_lock);
	/* A quarantined instance (its recovery failed) cannot shut down;
	 * with hung_stop its busy core goes off with the sleep instead.
	 */
	if ((!planned && !ane_t6021_hung_stop) || ane->sleep_restart)
		return -EBUSY;
	rs = kzalloc_obj(*rs);
	if (!rs)
		return -ENOMEM;
	rs->ane = ane;
	rs->cycle.ane = ane;
	rs->unplanned = !planned;
	ret = ane_rtclient_rs_prepare(rs);
	if (ret)
		goto free;
	ret = ane_t6021_restart_stop(&ane_rtclient_restart_ops, rs, planned);
	if (ret) {
		ane_rtclient_rs_finish(rs, true, ANE_T6021_RESTART_STOP, ret);
		goto free;
	}
	rs->cpu_off_known = rs->cycle.pd->pwgate_nb_added;
	rs->cpu_off_mark = READ_ONCE(rs->cycle.pd->cpu_off_count);
	ane->sleep_restart = rs;
	ane->sleep_deferred = false;
	ane->sleep_cycle = false;
	return 0;
free:
	kfree(rs);
	return ret;
}

/*
 * System resume. The firmware boot takes about 1.2 s on a T8112, so it never
 * runs here: resume only queues the work below, and the first client that
 * beats the work finishes the restart itself (ane_rtclient_admit()). Until
 * then submissions are held off as for any SUSPENDED device. Probe holds a
 * runtime PM reference for the firmware lifetime, so the domains stay up
 * between resume and the work.
 *
 * The stopped ASC may only cold-start after its CPU domain went off. A
 * suspend that aborted before genpd powered the domains off (a wake event
 * during the device phase) resumes a CPU that was only halted; booting it
 * then fails and leaves the firmware half-started. The work power-cycles
 * that CPU first.
 */
static int ane_rtclient_sleep_restart(void *ctx)
{
	struct ane_rtclient *ane = ctx;
	struct ane_rtclient_restart *rs = ane->sleep_restart;

	lockdep_assert_held(&ane_t6021_fw_lock);
	if (!rs)
		return -EIO;
	if (rs->cpu_off_known &&
	    READ_ONCE(rs->cycle.pd->cpu_off_count) == rs->cpu_off_mark) {
		if (!ane->sleep_cycle)
			dev_info(ane->dev,
				 "resume: CPU domain stayed on through the sleep; restart after a power cycle\n");
		ane->sleep_cycle = true;
	}
	WRITE_ONCE(ane->sleep_deferred, true);
	queue_work(system_freezable_wq, &ane->sleep_work);
	return ANE_T6021_PM_RESTART_DEFERRED;
}

/* The deferred half: runtime power cycle (verified off) if needed, then boot. */
static int ane_rtclient_sleep_restart_deferred(void *ctx)
{
	struct ane_rtclient *ane = ctx;
	struct ane_rtclient_restart *rs = ane->sleep_restart;
	enum ane_t6021_restart_stage stage = ANE_T6021_RESTART_CYCLE;
	bool cycle = ane->sleep_cycle;
	int ret;

	lockdep_assert_held(&ane_t6021_fw_lock);
	if (!rs)
		return -EIO;
	ane->sleep_restart = NULL;
	ane->sleep_cycle = false;
	ret = cycle ? ane_rtclient_rs_power_cycle(rs) : ane_rtclient_rs_ready(rs);
	if (!ret) {
		stage = ANE_T6021_RESTART_BOOT;
		ret = ane_rtclient_rs_boot(rs);
	}
	ret = ane_rtclient_rs_finish(rs, true, stage, ret);
	kfree(rs);
	/* Cleared only now: wedged_show() reads it without the lock. */
	WRITE_ONCE(ane->sleep_deferred, false);
	return ret;
}

/*
 * A FAILED device is suspended: the engine stays out until reboot, but its
 * CPU may only lose power once it is proven stopped (or already unpowered).
 * Clear RUN and require STOPPED, as the restart's halt does. If that cannot
 * be proven only this suspend is refused.
 */
static int ane_rtclient_sleep_park(void *ctx)
{
	struct ane_rtclient *ane = ctx;
	void __iomem *ctl = ane->engine + ANE_ASC_CPU_CONTROL;
	u32 status;
	int ret;

	lockdep_assert_held(&ane_t6021_fw_lock);
	if (!ane->registered || ane_rtclient_engine_accessible(ane))
		return 0;
	/* A halted instance cannot take POWER_DOWN: recovery must cycle. */
	atomic_set(&ane_t6021_quarantined, 1);
	status = readl(ane->engine + ANE_ASC_CPU_STATUS);
	if ((status & ANE_ASC_CPU_STATUS_STOPPED) &&
	    !(status & ANE_ASC_CPU_STATUS_RUNNING) &&
	    !(readl(ctl) & ANE_ASC_CPU_CONTROL_RUN))
		return 0;
	writel(readl(ctl) & ~ANE_ASC_CPU_CONTROL_RUN, ctl);
	readl(ctl);
	ret = readl_poll_timeout(ane->engine + ANE_ASC_CPU_STATUS, status,
				 (status & ANE_ASC_CPU_STATUS_STOPPED) &&
				 !(status & ANE_ASC_CPU_STATUS_RUNNING),
				 100, 100000);
	if (!ret && (readl(ctl) & ANE_ASC_CPU_CONTROL_RUN))
		ret = -EBUSY;
	/* A busy core (RUN clear, never STOPPED) is contained by the same
	 * domain power-off the sleep performs anyway.
	 */
	if (ret == -ETIMEDOUT && ane_t6021_hung_stop && !(readl(ctl) & ANE_ASC_CPU_CONTROL_RUN)) {
		ane_rtclient_log_ps(ane, "suspend while unavailable: busy ASC");
		dev_info(ane->dev,
			 "suspend while unavailable: ASC busy (CPU_STATUS %#x); its domains go off with the sleep\n",
			 status);
		return 0;
	}
	dev_info(ane->dev, "suspend while unavailable: ASC stop %s (CPU_STATUS %#x)\n",
		 ret ? "NOT proven, sleep refused" : "proven", status);
	return ret;
}

const struct ane_t6021_pm_ops ane_rtclient_sleep_ops = {
	.stop = ane_rtclient_sleep_stop,
	.restart = ane_rtclient_sleep_restart,
	.restart_deferred = ane_rtclient_sleep_restart_deferred,
	.park = ane_rtclient_sleep_park,
};

/* Finish a deferred sleep restart. Caller holds the firmware mutex. */
static void ane_rtclient_sleep_finish(struct ane_rtclient *ane)
{
	int ret;

	lockdep_assert_held(&ane_t6021_fw_lock);
	if (!ane->sleep_deferred)
		return;
	ret = ane_t6021_pm_restart_deferred(&ane->sleep_pm);
	if (ret)
		dev_err(ane->dev, "deferred restart after resume failed: %d\n", ret);
}

/* Freezable: never runs between a suspend and its resume. */
void ane_rtclient_sleep_work(struct work_struct *work)
{
	struct ane_rtclient *ane =
		container_of(work, struct ane_rtclient, sleep_work);

	mutex_lock(&ane_t6021_fw_lock);
	ane_rtclient_sleep_finish(ane);
	mutex_unlock(&ane_t6021_fw_lock);
}

/* Submission admission: a client that beats the work finishes the restart. */
int ane_rtclient_admit(struct ane_rtclient *ane)
{
	ane_rtclient_sleep_finish(ane);
	return ane_t6021_pm_submit_error(ane->sleep_pm.state);
}

static struct ane_t6021_pm *ane_rtclient_get_sleep_pm(struct device *dev)
{
	struct ane_rtclient *ane = dev_get_drvdata(dev);

	return &ane->sleep_pm;
}

/*
 * One platform driver binds the H13/H14 rtclient and, through the shared
 * firmware platform, the H16 backend, each with its own drvdata. Dispatch by
 * generation: the rtclient sleep path must never see an H16 device.
 */
static bool ane_rtclient_is_platform(struct device *dev)
{
	return ane_fw_sleep_path(ane_rtclient_platform(dev->of_node,
						       of_device_get_match_data(dev))) ==
	       ANE_SLEEP_FW_BACKEND;
}

static int __maybe_unused ane_rtclient_sleep_pm_suspend(struct device *dev)
{
	if (ane_rtclient_is_platform(dev))
		return ane_fw_platform_suspend(dev);
	if (!dev_get_drvdata(dev))
		return 0;
	return ane_t6021_pm_suspend(ane_rtclient_get_sleep_pm(dev));
}

static int __maybe_unused ane_rtclient_sleep_pm_resume(struct device *dev)
{
	if (ane_rtclient_is_platform(dev))
		return ane_fw_platform_resume(dev);
	if (!dev_get_drvdata(dev))
		return 0;
	return ane_t6021_pm_resume(ane_rtclient_get_sleep_pm(dev));
}

static int __maybe_unused ane_rtclient_runtime_suspend(struct device *dev)
{
	return ane_rtclient_is_platform(dev) ? ane_fw_platform_runtime_suspend(dev) : 0;
}

static int __maybe_unused ane_rtclient_runtime_resume(struct device *dev)
{
	return ane_rtclient_is_platform(dev) ? ane_fw_platform_runtime_resume(dev) : 0;
}

const struct dev_pm_ops ane_rtclient_sleep_pm = {
	SYSTEM_SLEEP_PM_OPS(ane_rtclient_sleep_pm_suspend, ane_rtclient_sleep_pm_resume)
	RUNTIME_PM_OPS(ane_rtclient_runtime_suspend, ane_rtclient_runtime_resume, NULL)
};
