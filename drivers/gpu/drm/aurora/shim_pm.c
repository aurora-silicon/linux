// SPDX-License-Identifier: GPL-2.0-only
/* Power domains, system sleep and Stage A restart. */

#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/soc/apple/mailbox.h>
#include <linux/soc/apple/pmgr-pwrstate.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/soc/apple/sleep.h>
#include <linux/soc/apple/pmp.h>
#if IS_REACHABLE(CONFIG_APPLE_PMP)
#include <linux/soc/apple/pmp-display.h>
#endif
#include <linux/soc/apple/pmp-report.h>

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
#include <kunit/test.h>
#endif

#include "shim_internal.h"

#define AURORA_MAX_PDS 8

struct aurora_pm_ctx {
	struct device *dev;
	int count;
	bool is_classic;
	bool rpm_adopted;
	bool rpm_enabled;
	bool rpm_active;
	struct device *pds[AURORA_MAX_PDS];
	struct device_link *links[AURORA_MAX_PDS];
	struct device_node *pmp_report_np;
	bool pmp_report_active;
};

static int aurora_sleep_resolve_domains(struct device_node *gpu,
					struct device_node **ps_out,
					struct device_node **req_out);

#define AURORA_PS_RESET_MASK	(BIT(31) | GENMASK(12, 10))
#define AURORA_PS_AUTO_ENABLE	BIT(28)
#define AURORA_PS_AUTO		GENMASK(27, 24)
#define AURORA_PS_MIN		GENMASK(19, 16)
#define AURORA_PS_BUSY		BIT(11)
#define AURORA_PS_FLAGS		GENMASK(9, 8)
#define AURORA_PS_ACTUAL	GENMASK(7, 4)
#define AURORA_PS_TARGET	GENMASK(3, 0)
#define AURORA_PS_ACTIVE	0xf

/* An auto-idled or active PMGR domain can answer SGX accesses without a forced raise. */
static bool aurora_pm_ps_live(u32 word)
{
	return !(word & AURORA_PS_BUSY) &&
	       FIELD_GET(AURORA_PS_TARGET, word) == AURORA_PS_ACTIVE &&
	       (FIELD_GET(AURORA_PS_ACTUAL, word) == AURORA_PS_ACTIVE ||
		(word & AURORA_PS_AUTO_ENABLE));
}

/* Only a deliberately lowered (zeroed) domain may be raised by probe. */
static bool aurora_pm_ps_unexpected_off(u32 word)
{
	return !aurora_pm_ps_live(word) &&
	       (word & (AURORA_PS_BUSY | AURORA_PS_TARGET |
			AURORA_PS_ACTUAL | AURORA_PS_AUTO_ENABLE));
}

/*
 * Mirror drm/asahi's G17 probe power handoff (asahi_g17_power_for_probe):
 * unwrap a single PMP report entry to its PMGR power-state node, inspect the
 * live hardware word, record the bootloader handoff via apple_pmgr_ps_handoff(),
 * and adopt an already-live domain without forcing pm_runtime_resume_and_get().
 *
 * Returns 1 to adopt live bootloader power state, 0 to fall through to runtime
 * PM raise (cleanly lowered domain or non-PMGR power topology), or a negative
 * errno (e.g. -EIO if a non-live domain carries unexpected bits).
 */
static int aurora_probe_adopt_live_power(struct device *dev)
{
	struct device_node *ps_np = NULL;
	struct regmap *regmap;
	u32 offset, word, saved;
	bool live;
	int ret;

	if (!dev || !dev->of_node)
		return 0;

	ret = aurora_sleep_resolve_domains(dev->of_node, &ps_np, NULL);
	if (ret)
		return 0;

	ret = of_property_read_u32(ps_np, "reg", &offset);
	if (ret) {
		of_node_put(ps_np);
		return 0;
	}
	regmap = ps_np->parent ? syscon_node_to_regmap(ps_np->parent) : ERR_PTR(-EINVAL);
	if (IS_ERR(regmap)) {
		of_node_put(ps_np);
		return 0;
	}

	ret = regmap_read(regmap, offset, &word);
	if (ret) {
		of_node_put(ps_np);
		return ret;
	}

	dev_info(dev, "Aurora GPU domain at probe: %#x\n", word);
	live = aurora_pm_ps_live(word);
	if (aurora_pm_ps_unexpected_off(word)) {
		of_node_put(ps_np);
		return -EIO;
	}

	ret = apple_pmgr_ps_handoff(ps_np, live ? word : 0, &saved);
	of_node_put(ps_np);
	if (ret)
		return dev_err_probe(dev, ret, "GPU power handoff unavailable\n");

	return live ? 1 : 0;
}

struct aurora_pm_ctx *aurora_shim_pm_attach(struct device *dev,
					    bool is_classic, bool prepare_pmp)
{
	struct aurora_pm_ctx *ctx;
	bool adopt_live = is_classic;
	int i, n, ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	ctx->dev = dev;
	ctx->is_classic = is_classic;

	n = dev ? of_count_phandle_with_args(dev->of_node, "power-domains",
					     "#power-domain-cells") : 0;
	if (n > 1) {
		if (n > AURORA_MAX_PDS)
			n = AURORA_MAX_PDS;
		for (i = 0; i < n; i++) {
			struct device *pd = dev_pm_domain_attach_by_id(dev, i);

			if (IS_ERR(pd)) {
				ret = PTR_ERR(pd);
				goto err;
			}
			ctx->pds[i] = pd;
			ctx->count = i + 1;
			ctx->links[i] = device_link_add(
				dev, pd,
				DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME |
				DL_FLAG_RPM_ACTIVE);
			if (!ctx->links[i]) {
				ret = -ENODEV;
				goto err;
			}
		}
	}

	if (dev && !is_classic && n == 1) {
		ret = aurora_probe_adopt_live_power(dev);
		if (ret < 0)
			goto err;
		adopt_live = ret > 0;
	}

	if (dev) {
		if (adopt_live) {
			/* Adopt already-live bootloader power state without forcing a raise */
			pm_runtime_get_noresume(dev);
			pm_runtime_set_active(dev);
			pm_runtime_enable(dev);
			ctx->rpm_adopted = true;
			ctx->rpm_enabled = true;
			ctx->rpm_active = true;
		} else {
			pm_runtime_enable(dev);
			ret = pm_runtime_resume_and_get(dev);
			if (ret < 0 && ret != -EACCES && ret != -ENOSYS) {
				pm_runtime_disable(dev);
				goto err;
			}
			ctx->rpm_enabled = true;
			/* pm_runtime_resume_and_get() already called put_noidle() on error. */
			ctx->rpm_active = (ret == 0);
		}
	}

#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	if (dev && dev->of_node) {
		ctx->pmp_report_np = of_parse_phandle(dev->of_node,
						      "apple,pmp-report-entry", 0);
		/* On non-Classic chips request immediately; Classic defers until post-FW-ready */
		if (ctx->pmp_report_np && !is_classic) {
			if (!apple_pmp_report_entry_request(ctx->pmp_report_np, true))
				ctx->pmp_report_active = true;
		}
	}
#endif

#if IS_REACHABLE(CONFIG_APPLE_PMP)
	if (dev && prepare_pmp) {
		ret = apple_pmp_j713_gpu_prepare(dev);
		if (ret == -EPROBE_DEFER)
			goto err;
	}
#endif

	return ctx;

err:
	aurora_shim_pm_detach(ctx);
	return ERR_PTR(ret);
}

/* -EOPNOTSUPP: PMGR does not manage automatic PM on @dev's domain. */
int aurora_shim_set_auto_pm(struct device *dev, bool enable)
{
	return apple_pmgr_ps_set_auto_pm(dev, enable);
}

void aurora_shim_pm_post_fw_ready(struct aurora_pm_ctx *ctx)
{
	if (!ctx)
		return;
#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	if (ctx->pmp_report_np && !ctx->pmp_report_active) {
		if (!apple_pmp_report_entry_request(ctx->pmp_report_np, true))
			ctx->pmp_report_active = true;
	}
#endif
}

void aurora_shim_pm_detach(struct aurora_pm_ctx *ctx)
{
	int i;

	if (!ctx)
		return;
#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	if (ctx->pmp_report_np) {
		if (ctx->pmp_report_active)
			apple_pmp_report_entry_request(ctx->pmp_report_np, false);
		of_node_put(ctx->pmp_report_np);
		ctx->pmp_report_np = NULL;
	}
#endif
	if (ctx->dev && ctx->rpm_enabled) {
		ctx->rpm_enabled = false;
		if (ctx->rpm_active) {
			ctx->rpm_active = false;
			if (ctx->rpm_adopted)
				pm_runtime_put_noidle(ctx->dev);
			else
				pm_runtime_put_sync(ctx->dev);
		}
		pm_runtime_disable(ctx->dev);
	}
	for (i = ctx->count - 1; i >= 0; i--) {
		if (ctx->links[i])
			device_link_del(ctx->links[i]);
		if (ctx->pds[i])
			dev_pm_domain_detach(ctx->pds[i], true);
	}
	kfree(ctx);
}

/* Stage A deep-sleep-assisted controlled warm restart (J773g and J700). */

#define AURORA_PS_POLL_US	100
#define AURORA_PS_BUSY_SETTLE_US 1000
#define AURORA_PS_TIMEOUT_US	50000
#define AURORA_ASC_CPU_CONTROL	0x44
#define AURORA_ASC_CPU_STATUS	0x4
#define AURORA_ASC_CPU_RUN	BIT(4)
#define AURORA_MBOX_RECV_STOPPED BIT(1)
#define AURORA_MBOX_STOP_TIMEOUT_US 10000

struct aurora_sleep_pd {
	struct notifier_block nb;
	bool active;
};

static int aurora_sleep_pd_notify(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	if (action != GENPD_NOTIFY_PRE_OFF)
		return NOTIFY_OK;
	return notifier_from_errno(-EBUSY);
}

static void aurora_sleep_pd_release(struct device *dev, void *res)
{
	struct aurora_sleep_pd *hold = res;

	if (hold->active) {
		dev_pm_genpd_remove_notifier(dev);
		hold->active = false;
	}
}

/* Until the driver unbinds: @vetoes says whether a deep sleep has to be a light one. */
int aurora_shim_sleep_deep_veto(struct device *dev, bool (*vetoes)(struct device *dev))
{
	return devm_apple_sleep_deep_veto(dev, vetoes);
}

int aurora_shim_sleep_pd_init(struct device *dev)
{
	struct aurora_sleep_pd *hold;

	if (!dev)
		return 0;
	hold = devres_alloc(aurora_sleep_pd_release, sizeof(*hold), GFP_KERNEL);
	if (!hold)
		return -ENOMEM;
	hold->nb.notifier_call = aurora_sleep_pd_notify;
	devres_add(dev, hold);
	return 0;
}

int aurora_shim_sleep_pd_suspend_noirq_hold(struct device *dev, bool hold_firmware)
{
	struct aurora_sleep_pd *hold;
	int ret;

	if (!dev)
		return 0;
	if (pm_suspend_via_firmware() && !hold_firmware)
		return 0;
	if (!dev->pm_domain) {
		if (of_count_phandle_with_args(dev->of_node, "power-domains",
					       "#power-domain-cells") > 1)
			return -EBUSY;
		return 0;
	}
	if (!dev_pm_genpd_is_on(dev))
		return 0;
	hold = devres_find(dev, aurora_sleep_pd_release, NULL, NULL);
	if (!hold)
		return -ENODEV;
	if (hold->active)
		return 0;
	ret = dev_pm_genpd_add_notifier(dev, &hold->nb);
	if (ret)
		return ret;
	hold->active = true;
	return 0;
}

int aurora_shim_sleep_pd_resume_noirq_release(struct device *dev)
{
	struct aurora_sleep_pd *hold;

	if (!dev)
		return 0;
	hold = devres_find(dev, aurora_sleep_pd_release, NULL, NULL);
	if (hold && hold->active) {
		dev_pm_genpd_remove_notifier(dev);
		hold->active = false;
	}
	return 0;
}

bool aurora_shim_pm_suspend_via_firmware(void)
{
	return pm_suspend_via_firmware();
}

bool aurora_shim_pm_resume_via_firmware(void)
{
	return pm_resume_via_firmware();
}

struct aurora_pm_post {
	struct notifier_block nb;
	void (*post_suspend)(void *data);
	void *data;
};

/*
 * PM_POST_SUSPEND, once per system suspend and after user space is thawed. A dark wake leaves the
 * GPU stopped for the sleep that follows it. When that sleep fails before the PM core reaches the
 * GPU's .prepare, its .complete does not run either, and only this tells the driver that no
 * further resume is coming.
 */
static int aurora_pm_post_cb(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct aurora_pm_post *post = container_of(nb, struct aurora_pm_post, nb);

	if (action == PM_POST_SUSPEND)
		post->post_suspend(post->data);
	return NOTIFY_DONE;
}

void *aurora_shim_pm_post_register(void (*post_suspend)(void *data), void *data)
{
	struct aurora_pm_post *post = kzalloc(sizeof(*post), GFP_KERNEL);
	int ret;

	if (!post)
		return ERR_PTR(-ENOMEM);
	post->nb.notifier_call = aurora_pm_post_cb;
	post->post_suspend = post_suspend;
	post->data = data;
	ret = register_pm_notifier(&post->nb);
	if (ret) {
		kfree(post);
		return ERR_PTR(ret);
	}
	return post;
}

/* Returns once no callback runs any more. */
void aurora_shim_pm_post_unregister(void *ptr)
{
	struct aurora_pm_post *post = ptr;

	unregister_pm_notifier(&post->nb);
	kfree(post);
}

bool aurora_shim_pm_dark_wake(void)
{
	return pm_dark_wake();
}

u64 aurora_shim_sleep_resume_count(void)
{
	return apple_sleep_resume_count();
}

/*
 * Walk the GPU's single power-domain link to the PMGR power-state node (under
 * a syscon PMGR controller) and any associated PMP report entry (either
 * wrapping the PMGR node in power-domains or named by apple,pmp-report-entry).
 */
static int aurora_sleep_resolve_domains(struct device_node *gpu,
					struct device_node **ps_out,
					struct device_node **req_out)
{
	struct device_node *dom, *ps, *req = NULL;

	if (!gpu)
		return -EINVAL;
	dom = of_parse_phandle(gpu, "power-domains", 0);
	if (!dom)
		return -ENODEV;

	if (dom->parent && !IS_ERR(syscon_node_to_regmap(dom->parent))) {
		ps = dom;
		req = of_parse_phandle(gpu, "apple,pmp-report-entry", 0);
	} else {
		struct device_node *explicit;

		if (of_count_phandle_with_args(dom, "power-domains",
					       "#power-domain-cells") != 1) {
			of_node_put(dom);
			return -ENODEV;
		}
		ps = of_parse_phandle(dom, "power-domains", 0);
		if (!ps || !ps->parent ||
		    IS_ERR(syscon_node_to_regmap(ps->parent))) {
			of_node_put(ps);
			of_node_put(dom);
			return -ENODEV;
		}
		explicit = of_parse_phandle(gpu, "apple,pmp-report-entry", 0);
		if (explicit && explicit != dom) {
			of_node_put(explicit);
			of_node_put(ps);
			of_node_put(dom);
			return -EINVAL;
		}
		of_node_put(explicit);
		req = dom;
	}

	if (ps_out)
		*ps_out = ps;
	else
		of_node_put(ps);
	if (req_out)
		*req_out = req;
	else
		of_node_put(req);
	return 0;
}

static struct device_node *aurora_sleep_ps_node(struct device *dev)
{
	struct device_node *ps = NULL;

	if (!dev || aurora_sleep_resolve_domains(dev->of_node, &ps, NULL))
		return NULL;
	return ps;
}

static int aurora_sleep_ps_regmap(struct device *dev, struct regmap **regmap, u32 *offset)
{
	struct device_node *np = aurora_sleep_ps_node(dev);
	int ret;

	if (!np)
		return -EINVAL;
	ret = of_property_read_u32(np, "reg", offset);
	if (!ret) {
		*regmap = np->parent ? syscon_node_to_regmap(np->parent) : ERR_PTR(-EINVAL);
		ret = PTR_ERR_OR_ZERO(*regmap);
	}
	of_node_put(np);
	return ret;
}

static u32 aurora_sleep_ps_on(struct device *dev, u32 val, u32 saved)
{
	u32 ps_auto, ps_min;

	val &= ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_AUTO | AURORA_PS_BUSY |
		 AURORA_PS_FLAGS | AURORA_PS_ACTUAL | AURORA_PS_TARGET);
	if (!of_property_read_u32(dev->of_node, "apple,sleep-ps-min", &ps_min))
		val = (val & ~AURORA_PS_MIN) | FIELD_PREP(AURORA_PS_MIN, ps_min & 0xf);
	else
		val = (val & ~AURORA_PS_MIN) | (saved & AURORA_PS_MIN);
	if (!of_property_read_u32(dev->of_node, "apple,sleep-ps-auto", &ps_auto))
		return val | FIELD_PREP(AURORA_PS_AUTO, ps_auto) |
		       FIELD_PREP(AURORA_PS_TARGET, AURORA_PS_ACTIVE);
	return val | (saved & AURORA_PS_AUTO) | FIELD_PREP(AURORA_PS_TARGET, AURORA_PS_ACTIVE);
}

int aurora_shim_g16_tvm_enable(struct device *dev)
{
	struct device_node *gfx, *tvm;
	void __iomem *reg;
	u32 val;
	int ret = 0;

	if (!dev || !dev->of_node)
		return -EINVAL;
	gfx = aurora_sleep_ps_node(dev);
	if (!gfx)
		return -EINVAL;
	tvm = of_parse_phandle(gfx, "power-domains", 0);
	of_node_put(gfx);
	if (!tvm)
		return 0;
	if (!of_device_is_compatible(tvm, "apple,t8132-gfx-tvm") &&
	    !of_device_is_compatible(tvm, "apple,t8122-gfx-tvm")) {
		of_node_put(tvm);
		return 0;
	}
	reg = of_iomap(tvm, 0);
	of_node_put(tvm);
	if (!reg)
		return -ENOMEM;
	val = readl(reg);
	if (!(val & BIT(0))) {
		writel(val | BIT(0), reg);
		ret = readl_poll_timeout(reg, val, val & BIT(0), 1, 1000);
	}
	iounmap(reg);
	return ret;
}

int aurora_shim_g16_hold_for_snapshot(struct device *dev)
{
	/* Unlike normal probe, a snapshot requires confirmation that GFX is active. */
	return apple_pmgr_ps_set_auto_pm(dev, false);
}

int aurora_shim_sleep_power_lower(struct device *dev, u32 flags)
{
	struct regmap *regmap;
	u32 offset, val, cur;
	int ret;

	ret = aurora_sleep_ps_regmap(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;
	val &= ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS | AURORA_PS_TARGET);
	ret = regmap_write(regmap, offset, val | AURORA_PS_FLAGS);
	if (ret)
		return ret;
	if (flags & AURORA_SLEEP_F_BUSY_TOLERANT_LOWER) {
		ret = regmap_read_poll_timeout(regmap, offset, cur,
					       !FIELD_GET(AURORA_PS_ACTUAL, cur) &&
					       !FIELD_GET(AURORA_PS_TARGET, cur) &&
					       !(cur & AURORA_PS_AUTO_ENABLE),
					       AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
		if (!ret && (cur & AURORA_PS_BUSY)) {
			/* Busy-tolerant domains may reach off (ACTUAL=0) with BUSY latched. */
			regmap_read_poll_timeout(regmap, offset, cur,
						 !(cur & AURORA_PS_BUSY),
						 AURORA_PS_POLL_US, AURORA_PS_BUSY_SETTLE_US);
		}
		return ret;
	}
	return regmap_read_poll_timeout(regmap, offset, cur,
					!FIELD_GET(AURORA_PS_ACTUAL, cur) &&
					!(cur & AURORA_PS_BUSY),
					AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
}

int aurora_shim_sleep_power_raise(struct device *dev, u32 saved, u32 flags)
{
	struct regmap *regmap;
	u32 offset, val, cur;
	int ret;

	ret = aurora_sleep_ps_regmap(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;
	ret = regmap_write(regmap, offset, aurora_sleep_ps_on(dev, val, saved));
	if (ret)
		return ret;
	if (flags & AURORA_SLEEP_F_STRICT_RAISE_POLL)
		return regmap_read_poll_timeout(regmap, offset, cur,
						FIELD_GET(AURORA_PS_ACTUAL, cur) ==
						AURORA_PS_ACTIVE &&
						!(cur & (AURORA_PS_BUSY | AURORA_PS_AUTO_ENABLE)),
						AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
	return regmap_read_poll_timeout(regmap, offset, cur,
					FIELD_GET(AURORA_PS_ACTUAL, cur) == AURORA_PS_ACTIVE,
					AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
}

int aurora_shim_sleep_power_auto_on(struct device *dev, u32 saved)
{
	struct regmap *regmap;
	u32 offset, val;
	int ret;

	ret = aurora_sleep_ps_regmap(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;
	return regmap_write(regmap, offset,
			    aurora_sleep_ps_on(dev, val, saved) |
			    (saved & AURORA_PS_AUTO_ENABLE));
}

int aurora_shim_rtkit_sleep_return(struct apple_rtkit *rtk, void __iomem *cpu)
{
	/*
	 * Only reached with the wake proven by the resume counter. pm_resume_via_firmware() may
	 * be clear by now: a failed sleep after a dark wake resets it.
	 */
	return apple_rtkit_slept_return(rtk, cpu);
}

int aurora_shim_rtkit_prepare_restart(struct apple_rtkit *rtk, void __iomem *cpu)
{
	int ret;

	if (!rtk || !cpu)
		return -EINVAL;
	ret = apple_rtkit_warm_restart(rtk);
	apple_rtkit_resume_rx(rtk);
	if (ret)
		return ret;
	ret = apple_rtkit_mbox_restore(rtk);
	if (ret)
		return ret;
	writel(readl(cpu) | AURORA_ASC_CPU_RUN, cpu);
	/* Order ASC RUN release before RTKit boot handshake. */
	mb();
	return apple_rtkit_boot(rtk);
}

int aurora_shim_sleep_pmp_restore(struct device *dev, bool required)
{
	struct device_node *req = NULL;
	int ret;

	if (!dev || !dev->of_node)
		return required ? -ENODEV : 0;
	ret = aurora_sleep_resolve_domains(dev->of_node, NULL, &req);
	if (ret || !req)
		return required ? -ENODEV : 0;
	ret = apple_pmp_report_entry_request(req, true);
	of_node_put(req);
	return ret;
}

u64 aurora_shim_readq(const void __iomem *ptr)
{
	return readq(ptr);
}

void aurora_shim_writeq(u64 val, void __iomem *ptr)
{
	writeq(val, ptr);
}

static bool aurora_sleep_is_pmgr_pwrstate(const struct device_node *np)
{
	return of_device_is_compatible(np, "apple,pmgr-pwrstate") ||
	       of_device_is_compatible(np, "apple,t8103-pmgr-pwrstate");
}

static bool aurora_sleep_topology_supported(bool classic, bool dual, int domains, int mailboxes)
{
	if (classic && dual)
		return false;
	return domains == 1 && mailboxes == (dual ? 2 : 1);
}

static bool aurora_sleep_g16_resources(struct device_node *gpu, struct device_node *ps)
{
	struct device_node *tvm __free(device_node) = of_parse_phandle(ps, "power-domains", 0);
	struct resource res;
	int idx;

	idx = of_property_match_string(gpu, "reg-names", "asc");
	if (idx < 0 || of_address_to_resource(gpu, idx, &res) ||
	    resource_size(&res) < AURORA_ASC_CPU_CONTROL + 8)
		return false;

	/*
	 * GFX may have no outer gate, or regular PMGR parents (e.g. T6030
	 * ps_gpx/ps_afr). If a TVM gate is present, it must be restorable.
	 */
	if (!tvm)
		return !of_property_present(ps, "power-domains");
	if (aurora_sleep_is_pmgr_pwrstate(tvm))
		return true;
	return of_device_is_available(tvm) &&
	       (of_device_is_compatible(tvm, "apple,t8132-gfx-tvm") ||
		of_device_is_compatible(tvm, "apple,t8122-gfx-tvm")) &&
	       !of_address_to_resource(tvm, 0, &res) && resource_size(&res) >= sizeof(u32);
}

static bool aurora_sleep_g17_resources(struct device_node *ps, struct device_node *req,
				       u32 flags, const struct aurora_sleep_peer *peers)
{
	struct device_node *power __free(device_node) = NULL;
	u32 id;

	if (req) {
		if (!IS_REACHABLE(CONFIG_APPLE_PMP_REPORT) || !of_device_is_available(req) ||
		    !req->parent || !of_device_is_available(req->parent) ||
		    of_property_read_u32(req, "reg", &id))
			return false;
		power = of_parse_phandle(req, "power-domains", 0);
		if (power != ps)
			return false;
	} else if (flags & AURORA_SLEEP_F_FABRIC_BRIDGE) {
		return false;
	}

	if (!peers[0].mbox || !apple_mbox_ascwrap_v6_cpu_control(peers[0].mbox))
		return false;
	if (flags & AURORA_SLEEP_F_DUAL_ASC)
		return peers[1].rtk && peers[0].rtk != peers[1].rtk &&
		       peers[1].mbox && peers[0].mbox != peers[1].mbox &&
		       apple_mbox_ascwrap_v6_cpu_control(peers[1].mbox);
	return !peers[1].rtk && !peers[1].mbox;
}

bool aurora_shim_stage_a_supported(struct device *dev, u32 flags,
				   const struct aurora_sleep_peer *peers)
{
	struct device_node *ps __free(device_node) = NULL;
	struct device_node *req __free(device_node) = NULL;
	bool classic = flags & AURORA_SLEEP_F_CLASSIC;
	bool dual = flags & AURORA_SLEEP_F_DUAL_ASC;
	struct device_node *gpu;
	struct resource res;
	u32 offset;
	int domains, mailboxes;

	if (!IS_ENABLED(CONFIG_APPLE_SOC_SLEEP) || !dev || !dev->of_node ||
	    !dev->pm_domain || !peers[0].rtk || !apple_sleep_resume_count_available())
		return false;

	gpu = dev->of_node;
	domains = of_count_phandle_with_args(gpu, "power-domains", "#power-domain-cells");
	mailboxes = of_count_phandle_with_args(gpu, "mboxes", "#mbox-cells");
	if (!aurora_sleep_topology_supported(classic, dual, domains, mailboxes))
		return false;

	/* The atomic stop maps the PMGR word directly. Wake uses its syscon. */
	if (aurora_sleep_resolve_domains(gpu, &ps, &req))
		return false;
	if (!ps || !of_device_is_available(ps) ||
	    !aurora_sleep_is_pmgr_pwrstate(ps) ||
	    of_property_read_u32(ps, "reg", &offset) || !IS_ALIGNED(offset, sizeof(u32)) ||
	    !ps->parent || of_address_to_resource(ps->parent, 0, &res) ||
	    (u64)offset + sizeof(u32) > resource_size(&res) ||
	    IS_ERR(syscon_node_to_regmap(ps->parent)))
		return false;

	if (classic) {
		if ((flags & AURORA_SLEEP_F_COMMIT_SRAM) && req &&
		    (!IS_REACHABLE(CONFIG_APPLE_PMP_REPORT) || !of_device_is_available(req) ||
		     !req->parent || !of_device_is_available(req->parent)))
			return false;
		return !peers[0].mbox && !peers[1].rtk && aurora_sleep_g16_resources(gpu, ps);
	}
	return aurora_sleep_g17_resources(ps, req, flags, peers);
}

struct aurora_sleep_commit {
	struct device *dev;
	u32 flags;
	struct aurora_sleep_peer peer[2];
	void __iomem *cpu[2];
	void __iomem *ps;
	void __iomem *bridge;
	void __iomem *gating;
	struct device_node *request;
	unsigned int count;
	bool ran;
	int idle_ret[2];
	unsigned int idle_us[2];
	u32 status[2];
	u32 saved;
	u32 lowered;
	int request_ret;
	int lower_ret;
	bool lower_busy_latched;
	bool auto_disabled;
	bool early_pmp_withdrawn;
};

static void aurora_sleep_commit_free(struct aurora_sleep_commit *c)
{
	if (c->auto_disabled && !c->ran && c->ps) {
		u32 val = readl(c->ps);

		if (val != U32_MAX)
			writel(aurora_sleep_ps_on(c->dev, val, c->saved) |
			       (c->saved & AURORA_PS_AUTO_ENABLE), c->ps);
	}
	if (c->early_pmp_withdrawn && !c->ran && c->request)
		apple_pmp_report_entry_request(c->request, true);
	if (c->request) {
		apple_pmp_report_entry_commit_owned(c->request, false);
		of_node_put(c->request);
	}
	/* G17P borrows both CPU mappings from the mailbox providers. */
	if (!c->peer[0].mbox && c->cpu[0])
		iounmap(c->cpu[0]);
	if (c->ps)
		iounmap(c->ps);
	kfree(c);
}

#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
static void __iomem *aurora_sleep_map_res(struct device_node *np, const char *name,
					u64 offset, size_t len)
{
	struct resource res;
	int idx = name ? of_property_match_string(np, "reg-names", name) : 0;

	if (idx < 0)
		return NULL;
	if (of_address_to_resource(np, idx, &res))
		return NULL;
	if (offset + len > resource_size(&res))
		return NULL;
	if (res.flags & IORESOURCE_MEM_NONPOSTED)
		return ioremap_np(res.start + offset, len);
	return ioremap(res.start + offset, len);
}

static int aurora_sleep_commit_error(const struct aurora_sleep_commit *c)
{
	return c->idle_ret[0] ?: c->idle_ret[1] ?: c->request_ret ?: c->lower_ret;
}

static bool aurora_sleep_mmio_valid(u32 val)
{
	return val != U32_MAX;
}

static bool aurora_sleep_ps_lowered(u32 val, bool allow_busy)
{
	if (!aurora_sleep_mmio_valid(val))
		return false;
	if (FIELD_GET(AURORA_PS_ACTUAL, val) || FIELD_GET(AURORA_PS_TARGET, val) ||
	    (val & AURORA_PS_AUTO_ENABLE))
		return false;
	return allow_busy || !(val & AURORA_PS_BUSY);
}

static bool aurora_sleep_ps_manual_active(u32 val)
{
	u32 bad = AURORA_PS_RESET_MASK | AURORA_PS_AUTO_ENABLE | AURORA_PS_MIN;

	return aurora_sleep_mmio_valid(val) && !(val & bad) &&
	       FIELD_GET(AURORA_PS_ACTUAL, val) == AURORA_PS_ACTIVE &&
	       FIELD_GET(AURORA_PS_TARGET, val) == AURORA_PS_ACTIVE;
}

static int aurora_sleep_commit_sram_check(void *data)
{
	struct aurora_sleep_commit *c = data;
	u32 val;

	return readl_poll_timeout_atomic(c->ps, val, aurora_sleep_ps_manual_active(val),
					 1, AURORA_PS_TIMEOUT_US);
}

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
static void aurora_sleep_commit_error_test(struct kunit *test)
{
	struct aurora_sleep_commit c = {};

	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), 0);
	c.lower_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), -ETIMEDOUT);
	c.request_ret = -ENODEV;
	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), -ENODEV);
	c.idle_ret[1] = -EIO;
	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), -EIO);
	c.idle_ret[0] = -EBUSY;
	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), -EBUSY);
}

static void aurora_sleep_topology_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, aurora_sleep_topology_supported(true, false, 1, 1));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_topology_supported(false, false, 1, 1));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(false, false, 1, 2));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_topology_supported(false, true, 1, 2));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(true, true, 1, 2));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(true, false, 1, 2));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(false, true, 1, 1));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(true, false, -EINVAL, 1));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(true, false, 0, 1));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(false, true, 2, 2));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(false, true, 1, -ENOENT));
}

static void aurora_sleep_readback_guard_test(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, aurora_sleep_mmio_valid(U32_MAX));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_mmio_valid(0));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_mmio_valid(AURORA_ASC_CPU_RUN));

	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(U32_MAX, true));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(U32_MAX, false));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(AURORA_PS_AUTO_ENABLE, true));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(AURORA_PS_ACTUAL, true));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(AURORA_PS_TARGET, true));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_ps_lowered(AURORA_PS_BUSY, true));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(AURORA_PS_BUSY, false));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_ps_lowered(0x0f002100, true));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_ps_lowered(0x0f002100, false));

	KUNIT_EXPECT_TRUE(test, aurora_sleep_ps_manual_active(0x0f0021ff));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_manual_active(U32_MAX));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_manual_active(0x0f0021ff | AURORA_PS_AUTO_ENABLE));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_manual_active(0x0f0021ff | AURORA_PS_BUSY));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_manual_active(0x0f0421ff));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_manual_active(0x0f00210f));
}

static void aurora_pm_probe_live_test(struct kunit *test)
{
	/* Active domain (target=0xf, actual=0xf) and auto-idled domain (target=0xf, auto=1). */
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_live(0x000000ff));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_unexpected_off(0x000000ff));
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_live(AURORA_PS_AUTO_ENABLE | 0x0004004f));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_unexpected_off(AURORA_PS_AUTO_ENABLE | 0x0004004f));

	/* Cleanly lowered domain (all four state fields zero) may be raised by probe. */
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(0));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_unexpected_off(0));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(0x00040000));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_unexpected_off(0x00040000));

	/* Unexpected non-live states (busy, target!=0xf with auto, or actual!=0xf without auto). */
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(AURORA_PS_BUSY | 0xff));
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_unexpected_off(AURORA_PS_BUSY | 0xff));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(0x0000004f));
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_unexpected_off(0x0000004f));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(AURORA_PS_AUTO_ENABLE | 0x44));
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_unexpected_off(AURORA_PS_AUTO_ENABLE | 0x44));
}

static struct kunit_case aurora_sleep_cases[] = {
	KUNIT_CASE(aurora_sleep_topology_test),
	KUNIT_CASE(aurora_sleep_commit_error_test),
	KUNIT_CASE(aurora_sleep_readback_guard_test),
	KUNIT_CASE(aurora_pm_probe_live_test),
	{}
};

static struct kunit_suite aurora_sleep_suite = {
	.name = "aurora_sleep",
	.test_cases = aurora_sleep_cases,
};

kunit_test_suite(aurora_sleep_suite);
#endif

static void aurora_sleep_stop_peer(struct aurora_sleep_commit *c, unsigned int i)
{
	u32 val, ctrl;

	c->status[i] = readl(c->cpu[i] + AURORA_ASC_CPU_STATUS);
	apple_rtkit_mailbox_recv_off(c->peer[i].rtk);
	if (c->peer[i].mbox) {
		apple_mbox_ascwrap_v6_stop_cpu_atomic(c->peer[i].mbox);
	} else {
		ctrl = readl(c->cpu[i]);
		if (!aurora_sleep_mmio_valid(c->status[i]) ||
		    !aurora_sleep_mmio_valid(ctrl)) {
			if (!c->idle_ret[i])
				c->idle_ret[i] = -EIO;
			return;
		}
		writel(ctrl & ~AURORA_ASC_CPU_RUN, c->cpu[i]);
	}
	ctrl = readl(c->cpu[i]);
	if ((!aurora_sleep_mmio_valid(ctrl) || (ctrl & AURORA_ASC_CPU_RUN)) &&
	    !c->idle_ret[i])
		c->idle_ret[i] = -EIO;
	if (!i && c->gating) {
		val = readl(c->gating);
		if (!aurora_sleep_mmio_valid(val)) {
			if (!c->idle_ret[i])
				c->idle_ret[i] = -EIO;
		} else {
			writel(val | BIT(2), c->gating);
		}
	}
}

static int aurora_sleep_commit_stop_sram(struct aurora_sleep_commit *c)
{
	u32 val, mbox;
	int ret;

	c->ran = true;
	val = readl(c->ps);
	if (!aurora_sleep_ps_manual_active(val)) {
		c->lower_ret = -EBUSY;
		return c->lower_ret;
	}
	c->saved = val;

	c->idle_ret[0] = apple_rtkit_sleep_idle_polled(c->peer[0].rtk, NULL,
						       &c->idle_us[0]);
	if (c->idle_ret[0])
		return c->idle_ret[0];

	apple_rtkit_mailbox_recv_off(c->peer[0].rtk);
	ret = read_poll_timeout_atomic(apple_rtkit_mailbox_status, mbox,
				       !aurora_sleep_mmio_valid(mbox) ||
				       (mbox & AURORA_MBOX_RECV_STOPPED),
				       10, AURORA_MBOX_STOP_TIMEOUT_US, false,
				       c->peer[0].rtk);
	if (ret || !aurora_sleep_mmio_valid(mbox)) {
		c->idle_ret[0] = ret ?: -EIO;
		return c->idle_ret[0];
	}

	if (!aurora_sleep_ps_manual_active(readl(c->ps))) {
		c->idle_ret[0] = -EIO;
		return c->idle_ret[0];
	}
	c->status[0] = readl(c->cpu[0]);
	if (!aurora_sleep_mmio_valid(c->status[0])) {
		c->idle_ret[0] = -EIO;
		return c->idle_ret[0];
	}
	writel(0, c->cpu[0]);
	if (!aurora_sleep_mmio_valid(readl(c->cpu[0]))) {
		c->idle_ret[0] = -EIO;
		return c->idle_ret[0];
	}
	writel(0, c->cpu[0]);

	if (c->request) {
		c->request_ret = apple_pmp_report_entry_withdraw_polled(c->request);
		if (c->request_ret)
			return c->request_ret;
	}

	val = readl(c->ps);
	if (!aurora_sleep_ps_manual_active(val)) {
		c->lower_ret = -EIO;
		return c->lower_ret;
	}
	writel(val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS), c->ps);
	val = readl(c->ps);
	if (!aurora_sleep_ps_manual_active(val)) {
		c->lower_ret = -EIO;
		return c->lower_ret;
	}
	writel((val & ~AURORA_PS_TARGET) | AURORA_PS_FLAGS, c->ps);
	c->lower_ret = readl_poll_timeout_atomic(c->ps, c->lowered,
						 aurora_sleep_ps_lowered(c->lowered, false),
						 10, AURORA_PS_TIMEOUT_US);
	return aurora_sleep_commit_error(c);
}

static int aurora_sleep_commit_stop(void *data)
{
	struct aurora_sleep_commit *c = data;
	bool raise = c->flags & AURORA_SLEEP_F_COMMIT_RAISES;
	u32 val, auto_en = 0;
	unsigned int i;

	if (c->flags & AURORA_SLEEP_F_COMMIT_SRAM)
		return aurora_sleep_commit_stop_sram(c);

	c->ran = true;
	/* The GPU is already idle-off. Leave the power domain to platform sleep. */
	if (c->flags & AURORA_SLEEP_F_IDLE_OFF) {
		c->idle_ret[0] = apple_rtkit_sleep_idle_polled(c->peer[0].rtk, c->cpu[0],
							       &c->idle_us[0]);
		if (!c->idle_ret[0])
			aurora_sleep_stop_peer(c, 0);
		return aurora_sleep_commit_error(c);
	}
	if (raise) {
		val = readl(c->ps);
		c->saved = val;
		if (!aurora_sleep_mmio_valid(val)) {
			c->lower_ret = -EIO;
			return aurora_sleep_commit_error(c);
		}
		auto_en = val & AURORA_PS_AUTO_ENABLE;
		if (FIELD_GET(AURORA_PS_ACTUAL, val) != AURORA_PS_ACTIVE &&
		    FIELD_GET(AURORA_PS_TARGET, val) &&
		    (FIELD_GET(AURORA_PS_ACTUAL, val) || auto_en)) {
			u32 on = (val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_AUTO |
					  AURORA_PS_BUSY | AURORA_PS_FLAGS |
					  AURORA_PS_ACTUAL | AURORA_PS_TARGET)) |
				 FIELD_PREP(AURORA_PS_AUTO, AURORA_PS_ACTIVE) |
				 FIELD_PREP(AURORA_PS_TARGET, AURORA_PS_ACTIVE);

			writel(on, c->ps);
			readl_poll_timeout_atomic(c->ps, val,
						  !aurora_sleep_mmio_valid(val) ||
						  FIELD_GET(AURORA_PS_ACTUAL, val) ==
						  AURORA_PS_ACTIVE,
						  10, AURORA_PS_TIMEOUT_US);
			c->saved = val;
			if (!aurora_sleep_mmio_valid(val)) {
				c->lower_ret = -EIO;
				return aurora_sleep_commit_error(c);
			}
		}
		if (FIELD_GET(AURORA_PS_ACTUAL, val) != AURORA_PS_ACTIVE) {
			c->idle_ret[0] = -ENODEV;
			c->idle_ret[1] = -ENODEV;
		} else {
			for (i = 0; i < c->count; i++) {
				c->idle_ret[i] =
					apple_rtkit_sleep_idle_polled(c->peer[i].rtk,
								      c->cpu[i],
								      &c->idle_us[i]);
				aurora_sleep_stop_peer(c, i);
			}
			val = readl(c->ps);
			if (!aurora_sleep_mmio_valid(val)) {
				c->lower_ret = -EIO;
				return aurora_sleep_commit_error(c);
			}
		}
		c->saved = (val & ~AURORA_PS_AUTO_ENABLE) | auto_en;
	} else {
		for (i = 0; i < c->count; i++)
			c->idle_ret[i] =
				apple_rtkit_sleep_idle_polled(c->peer[i].rtk,
							      c->cpu[i],
							      &c->idle_us[i]);
		for (i = 0; i < c->count; i++)
			aurora_sleep_stop_peer(c, i);
	}
	if (c->request)
		c->request_ret = apple_pmp_report_entry_withdraw_polled(c->request);

	if (raise) {
		val = c->saved;
	} else {
		val = readl(c->ps);
		if (!c->auto_disabled)
			c->saved = val;
	}
	if (!aurora_sleep_mmio_valid(val)) {
		c->lower_ret = -EIO;
		return aurora_sleep_commit_error(c);
	}
	writel(val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS), c->ps);
	if (c->bridge) {
		u32 b0 = readl(c->bridge);
		u32 b1 = readl(c->bridge + 4);

		if (!aurora_sleep_mmio_valid(b0) || !aurora_sleep_mmio_valid(b1)) {
			c->lower_ret = -EIO;
			return aurora_sleep_commit_error(c);
		}
		writel(b0 & ~BIT(0), c->bridge);
		writel(b1 & ~BIT(0), c->bridge + 4);
	}
	val = readl(c->ps);
	if (!aurora_sleep_mmio_valid(val)) {
		c->lower_ret = -EIO;
		return aurora_sleep_commit_error(c);
	}
	writel((val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY |
			AURORA_PS_FLAGS | AURORA_PS_TARGET)) |
	       AURORA_PS_FLAGS, c->ps);
	if (c->flags & AURORA_SLEEP_F_BUSY_TOLERANT_LOWER) {
		c->lower_ret = readl_poll_timeout_atomic(c->ps, c->lowered,
							 aurora_sleep_ps_lowered(c->lowered, true),
							 10, AURORA_PS_TIMEOUT_US);
		if (!c->lower_ret && (c->lowered & AURORA_PS_BUSY)) {
			/* Busy-tolerant domains may reach off (ACTUAL=0) with BUSY latched. */
			if (readl_poll_timeout_atomic(c->ps, c->lowered,
						      aurora_sleep_ps_lowered(c->lowered, false),
						      10, AURORA_PS_BUSY_SETTLE_US))
				c->lower_busy_latched = true;
		}
	} else {
		c->lower_ret = readl_poll_timeout_atomic(c->ps, c->lowered,
							 aurora_sleep_ps_lowered(c->lowered, false),
							 10, AURORA_PS_TIMEOUT_US);
	}
	return aurora_sleep_commit_error(c);
}
#endif

/* The SGX SRAM window answers only while ps_gfx is held manually at full power. */
int aurora_shim_sleep_sram_ready(struct device *dev)
{
#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
	struct regmap *regmap;
	u32 offset, val;
	int ret;

	ret = aurora_sleep_ps_regmap(dev, &regmap, &offset);
	if (ret)
		return ret;
	return regmap_read_poll_timeout(regmap, offset, val,
					aurora_sleep_ps_manual_active(val),
					AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
#else
	return -EOPNOTSUPP;
#endif
}

void *aurora_shim_sleep_commit_prepare(struct device *dev, u32 flags,
				       const struct aurora_sleep_peer *peers,
				       void __iomem *bridge, void __iomem *gating)
{
#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
	struct aurora_sleep_commit *c;
	struct device_node *ps = NULL, *req = NULL;
	unsigned int i;
	u32 offset;
	int ret = -ENODEV;

	if (!apple_sleep_commit_stops_coprocs() ||
	    !aurora_shim_stage_a_supported(dev, flags, peers))
		return ERR_PTR(-EOPNOTSUPP);
	c = kzalloc_obj(*c);
	if (!c)
		return ERR_PTR(-ENOMEM);
	c->dev = dev;
	c->flags = flags;
	memcpy(c->peer, peers, sizeof(c->peer));
	if (aurora_sleep_resolve_domains(dev->of_node, &ps, &req))
		goto err;
	if (!of_property_read_u32(ps, "reg", &offset) && ps->parent)
		c->ps = aurora_sleep_map_res(ps->parent, NULL, offset, 4);
	of_node_put(ps);
	if (!c->ps)
		goto err;
	if (!(flags & AURORA_SLEEP_F_CLASSIC)) {
		c->count = (flags & AURORA_SLEEP_F_DUAL_ASC) ? 2 : 1;
		if (flags & AURORA_SLEEP_F_FABRIC_BRIDGE) {
			if (!bridge || !gating || !req)
				goto err;
			c->bridge = bridge;
			c->gating = gating;
		}
		if (c->count > 1 && !peers[1].rtk)
			goto err;
		for (i = 0; i < c->count; i++) {
			c->cpu[i] = apple_mbox_ascwrap_v6_cpu_control(peers[i].mbox);
			if (!c->cpu[i])
				goto err;
		}
		if (flags & AURORA_SLEEP_F_PREPARE_DISABLE_AUTO) {
			u32 val = readl(c->ps), cur;

			if (!aurora_sleep_mmio_valid(val)) {
				ret = -EIO;
				goto err;
			}
			c->saved = val;
			if ((val & AURORA_PS_AUTO_ENABLE) ||
			    FIELD_GET(AURORA_PS_ACTUAL, val) != AURORA_PS_ACTIVE) {
				writel(aurora_sleep_ps_on(dev, val, val), c->ps);
				ret = readl_poll_timeout(c->ps, cur,
							 !aurora_sleep_mmio_valid(cur) ||
							 (FIELD_GET(AURORA_PS_ACTUAL, cur) ==
							  AURORA_PS_ACTIVE &&
							  !(cur & AURORA_PS_BUSY)),
							 AURORA_PS_POLL_US,
							 AURORA_PS_TIMEOUT_US);
				if (ret || !aurora_sleep_mmio_valid(cur)) {
					if (aurora_sleep_mmio_valid(cur) &&
					    (val & AURORA_PS_AUTO_ENABLE))
						writel(aurora_sleep_ps_on(dev, cur, val) |
						       AURORA_PS_AUTO_ENABLE, c->ps);
					ret = ret ?: -EIO;
					goto err;
				}
				c->auto_disabled = true;
			}
		}
		if (req) {
			ret = apple_pmp_report_entry_commit_owned(req, true);
			if (ret)
				goto err;
			c->request = req;
			req = NULL;
		}
	} else {
		c->count = 1;
		c->cpu[0] = aurora_sleep_map_res(dev->of_node, "asc", AURORA_ASC_CPU_CONTROL, 8);
		if (!c->cpu[0])
			goto err;
		if (!(flags & AURORA_SLEEP_F_COMMIT_SRAM)) {
			of_node_put(req);
			req = NULL;
		} else if (req) {
			ret = apple_pmp_report_entry_commit_owned(req, true);
			if (ret)
				goto err;
			c->request = req;
			req = NULL;
		}
	}
	ret = apple_sleep_coproc_register_first(dev, aurora_sleep_commit_stop, c);
	if (ret)
		goto err;
	if (flags & AURORA_SLEEP_F_COMMIT_SRAM) {
		ret = apple_sleep_coproc_set_last_check(dev, aurora_sleep_commit_sram_check);
		if (ret) {
			apple_sleep_coproc_unregister(dev);
			goto err;
		}
	}
	apple_sleep_coproc_set_ready(dev, true);
	if ((flags & AURORA_SLEEP_F_COMMIT_SRAM) && c->request) {
		ret = apple_pmp_report_entry_request(c->request, false);
		if (ret) {
			apple_sleep_coproc_unregister(dev);
			apple_pmp_report_entry_request(c->request, true);
			goto err;
		}
		c->early_pmp_withdrawn = true;
	}
	return c;
err:
	of_node_put(req);
	aurora_sleep_commit_free(c);
	return ERR_PTR(ret);
#else
	return ERR_PTR(-EOPNOTSUPP);
#endif
}

void *aurora_shim_sleep_stop_now(struct device *dev, u32 flags,
				 const struct aurora_sleep_peer *peers)
{
#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
	struct aurora_sleep_commit *c;
	struct device_node *np;
	unsigned int i;
	u32 offset, val, mbox = 0;

	if (!aurora_shim_stage_a_supported(dev, flags, peers))
		return ERR_PTR(-EOPNOTSUPP);
	c = kzalloc_obj(*c);
	if (!c)
		return ERR_PTR(-ENOMEM);
	c->dev = dev;
	memcpy(c->peer, peers, sizeof(c->peer));
	c->count = 1;
	c->ran = true;

	np = aurora_sleep_ps_node(dev);
	if (np && !of_property_read_u32(np, "reg", &offset) && np->parent)
		c->ps = aurora_sleep_map_res(np->parent, NULL, offset, 4);
	of_node_put(np);
	if (!c->ps) {
		aurora_sleep_commit_free(c);
		return ERR_PTR(-ENODEV);
	}
	c->cpu[0] = aurora_sleep_map_res(dev->of_node, "asc", AURORA_ASC_CPU_CONTROL, 8);
	if (!c->cpu[0]) {
		aurora_sleep_commit_free(c);
		return ERR_PTR(-ENODEV);
	}

	c->saved = readl(c->ps);
	c->idle_ret[0] = apple_rtkit_sleep_idle_polled(c->peer[0].rtk, NULL, &c->idle_us[0]);

	apple_rtkit_mailbox_recv_off(c->peer[0].rtk);
	for (i = 0; i < 1000; i++) {
		mbox = apple_rtkit_mailbox_status(c->peer[0].rtk);
		if (mbox & BIT(1))
			break;
		usleep_range(10, 20);
	}
	apple_rtkit_hold_rx(c->peer[0].rtk);

	c->status[0] = readl(c->cpu[0]);
	writel(0, c->cpu[0]);
	readl(c->cpu[0]);
	writel(0, c->cpu[0]);

#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	np = of_parse_phandle(dev->of_node, "apple,pmp-report-entry", 0);
	if (np) {
		c->request_ret = apple_pmp_report_entry_request(np, false);
		of_node_put(np);
	}
#endif

	val = readl(c->ps);
	writel(val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS), c->ps);
	val = readl(c->ps);
	writel((val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS |
			AURORA_PS_TARGET)) | AURORA_PS_FLAGS, c->ps);
	c->lower_ret = readl_poll_timeout(c->ps, c->lowered,
					  !FIELD_GET(AURORA_PS_ACTUAL, c->lowered) &&
					  !(c->lowered & AURORA_PS_BUSY),
					  AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
	dev_info(dev,
		 "Stage C prepare stop: idle=%d in %u us mbox=%#x ctl=%#x pmp=%d ps=%#x->%#x (%d)\n",
		 c->idle_ret[0], c->idle_us[0], mbox, c->status[0],
		 c->request_ret, c->saved, c->lowered, c->lower_ret);
	return c;
#else
	return ERR_PTR(-EOPNOTSUPP);
#endif
}

bool aurora_shim_sleep_commit_finish(void *ptr, u32 *saved, bool *ok_out)
{
	struct aurora_sleep_commit *c = ptr;
	bool stopped = false;

	*ok_out = false;
	if (!c)
		return false;
#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
	stopped = apple_sleep_coproc_stopped(c->dev) || c->ran;
	if (c->ran && (c->flags & AURORA_SLEEP_F_IDLE_OFF))
		c->lower_ret = apple_sleep_coproc_wake_error(c->dev);
	apple_sleep_coproc_unregister(c->dev);
	if (c->ran) {
		*saved = c->saved;
		*ok_out = !aurora_sleep_commit_error(c);
		if (!*ok_out)
			dev_warn(c->dev,
				 "Stage A stop: idle=%d/%d PMP=%d lower=%d status=%#x/%#x ps=%#x->%#x\n",
				 c->idle_ret[0], c->idle_ret[1], c->request_ret, c->lower_ret,
				 c->status[0], c->status[1], c->saved, c->lowered);
		else
			dev_info(c->dev, "Stage A stopped: idle_us=%u/%u ps=%#x->%#x%s\n",
				 c->idle_us[0], c->idle_us[1], c->saved, c->lowered,
				 c->lower_busy_latched ? " (busy_latched)" : "");
	}
#endif
	aurora_sleep_commit_free(c);
	return stopped;
}
