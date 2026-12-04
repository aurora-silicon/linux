// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* T8122/T8132 GFX TVM gate, a parent of the PMGR GFX power domain. */
#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_domain.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/suspend.h>

#define GFX_TVM_ENABLE			BIT(0)

/*
 * T8132 PMGR_SOC_TVM domain windows ("dcs" at +0x400, "disp" at +0xc00).
 *
 * Each domain exposes its enable bit at +0x000 BIT(0) and active status bit
 * at +0x3e0 BIT(1). Lookup tables are pre-loaded by iBoot before OS handoff.
 */
#define APPLE_TVM_STATUS_OFF		0x3e0
#define APPLE_TVM_STATUS_ACTIVE		BIT(1)
#define APPLE_TVM_POLL_US		10
#define APPLE_TVM_TIMEOUT_US		200000

enum apple_tvm_dom_id {
	APPLE_TVM_DOM_DCS,
	APPLE_TVM_DOM_DISP,
	APPLE_TVM_DOM_MAX,
};

struct apple_tvm_dom_desc {
	const char *reg_name;
	const char *label;
};

static const struct apple_tvm_dom_desc apple_tvm_dom_descs[APPLE_TVM_DOM_MAX] = {
	[APPLE_TVM_DOM_DCS] = {
		.reg_name = "dcs",
		.label = "dcs-tvm",
	},
	[APPLE_TVM_DOM_DISP] = {
		.reg_name = "disp",
		.label = "disp-tvm",
	},
};

struct apple_tvm_dom {
	void __iomem *base;
	bool boot_enabled;
	bool active;
};

struct apple_gfx_tvm {
	struct generic_pm_domain genpd;
	struct device *dev;
	void __iomem *reg;
	struct mutex lock; /* serializes auxiliary TVM state and MMIO */
	struct dentry *debugfs;
	struct apple_tvm_dom doms[APPLE_TVM_DOM_MAX];
	unsigned int nr_doms;
	bool sleep_restored;
};

static int apple_tvm_dom_write_locked(struct apple_gfx_tvm *tvm,
				      enum apple_tvm_dom_id id, bool enable)
{
	const struct apple_tvm_dom_desc *desc = &apple_tvm_dom_descs[id];
	struct apple_tvm_dom *dom = &tvm->doms[id];
	void __iomem *ctrl_reg = dom->base;
	void __iomem *status_reg = dom->base + APPLE_TVM_STATUS_OFF;
	u32 cur, next, val, status;
	int ret;

	cur = readl(ctrl_reg);
	next = (cur & ~GFX_TVM_ENABLE) | (enable ? GFX_TVM_ENABLE : 0);
	writel(next, ctrl_reg);

	ret = readl_poll_timeout(ctrl_reg, val,
				 !!(val & GFX_TVM_ENABLE) == enable,
				 1, 1000);
	if (ret) {
		dev_warn(tvm->dev,
			 "%s ctrl poll timeout (%#010x -> %#010x)\n",
			 desc->label, cur, val);
		return ret;
	}

	if (!enable) {
		ret = readl_poll_timeout(status_reg, status,
					 !(status & APPLE_TVM_STATUS_ACTIVE),
					 APPLE_TVM_POLL_US,
					 APPLE_TVM_TIMEOUT_US);
		if (ret) {
			dev_warn(tvm->dev,
				 "%s disable status timeout (%#010x)\n",
				 desc->label, status);
			return ret;
		}
	} else {
		status = readl(status_reg);
	}

	dev_dbg(tvm->dev, "%s ctrl %#010x -> %#010x status %#010x\n",
		desc->label, cur, val, status);
	return 0;
}

static void apple_tvm_enable_all_locked(struct apple_gfx_tvm *tvm)
{
	unsigned int i;

	for (i = 0; i < APPLE_TVM_DOM_MAX; i++) {
		struct apple_tvm_dom *dom = &tvm->doms[i];

		if (!dom->base || dom->active)
			continue;
		if (!apple_tvm_dom_write_locked(tvm, i, true))
			dom->active = true;
	}
}

static void apple_tvm_restore_all_locked(struct apple_gfx_tvm *tvm)
{
	unsigned int i;

	for (i = 0; i < APPLE_TVM_DOM_MAX; i++) {
		struct apple_tvm_dom *dom = &tvm->doms[i];

		if (!dom->base || !dom->active)
			continue;
		if (!apple_tvm_dom_write_locked(tvm, i, dom->boot_enabled))
			dom->active = false;
	}
}

static void apple_tvm_aux_init(struct platform_device *pdev,
			       struct apple_gfx_tvm *tvm)
{
	struct device *dev = &pdev->dev;
	unsigned int i;

	for (i = 0; i < APPLE_TVM_DOM_MAX; i++) {
		const struct apple_tvm_dom_desc *desc = &apple_tvm_dom_descs[i];
		struct resource *res;
		void __iomem *base;

		res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
						   desc->reg_name);
		if (!res)
			continue;
		if (resource_size(res) < APPLE_TVM_STATUS_OFF + sizeof(u32)) {
			dev_warn(dev, "ignoring undersized %s resource (%pR)\n",
				 desc->label, res);
			continue;
		}
		base = devm_ioremap_resource(dev, res);
		if (IS_ERR(base)) {
			dev_warn(dev, "failed to map %s: %pe\n",
				 desc->label, base);
			continue;
		}
		tvm->doms[i].base = base;
		tvm->doms[i].boot_enabled = !!(readl(base) & GFX_TVM_ENABLE);
		tvm->nr_doms++;
	}
}

static int apple_tvm_status_show(struct seq_file *s, void *unused)
{
	struct apple_gfx_tvm *tvm = s->private;
	u32 gfx_ctrl = readl(tvm->reg);
	unsigned int i;

	seq_printf(s, "%-8s: ctrl=0x%08x en=%d genpd\n",
		   "gfx-tvm", gfx_ctrl, !!(gfx_ctrl & GFX_TVM_ENABLE));

	mutex_lock(&tvm->lock);
	for (i = 0; i < APPLE_TVM_DOM_MAX; i++) {
		struct apple_tvm_dom *dom = &tvm->doms[i];
		u32 ctrl, status;

		if (!dom->base)
			continue;
		ctrl = readl(dom->base);
		status = readl(dom->base + APPLE_TVM_STATUS_OFF);
		seq_printf(s, "%-8s: ctrl=0x%08x en=%d status=0x%08x active=%d\n",
			   apple_tvm_dom_descs[i].label,
			   ctrl, !!(ctrl & GFX_TVM_ENABLE),
			   status, !!(status & APPLE_TVM_STATUS_ACTIVE));
	}
	mutex_unlock(&tvm->lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(apple_tvm_status);

static int apple_gfx_tvm_set(struct generic_pm_domain *genpd, bool enabled)
{
	struct apple_gfx_tvm *tvm = container_of(genpd, struct apple_gfx_tvm, genpd);
	u32 value = readl(tvm->reg);

	/* Only the GFX enable bit is owned by this domain. */
	value = (value & ~GFX_TVM_ENABLE) | (enabled ? GFX_TVM_ENABLE : 0);
	writel(value, tvm->reg);
	return readl_poll_timeout_atomic(tvm->reg, value,
					 !!(value & GFX_TVM_ENABLE) == enabled,
					 1, 1000);
}

static int apple_gfx_tvm_on(struct generic_pm_domain *genpd)
{
	return apple_gfx_tvm_set(genpd, true);
}

static int apple_gfx_tvm_off(struct generic_pm_domain *genpd)
{
	return apple_gfx_tvm_set(genpd, false);
}

static int apple_gfx_tvm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_gfx_tvm *tvm;
	bool active;
	int ret;

	tvm = devm_kzalloc(dev, sizeof(*tvm), GFP_KERNEL);
	if (!tvm)
		return -ENOMEM;
	tvm->dev = dev;
	mutex_init(&tvm->lock);
	platform_set_drvdata(pdev, tvm);
	tvm->reg = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(tvm->reg))
		return PTR_ERR(tvm->reg);

	active = readl(tvm->reg) & GFX_TVM_ENABLE;
	tvm->genpd.name = "gfx-tvm";
	tvm->genpd.flags = GENPD_FLAG_IRQ_SAFE;
	if (active)
		tvm->genpd.flags |= GENPD_FLAG_DEFER_OFF | GENPD_FLAG_ACTIVE_WAKEUP;
	tvm->genpd.power_on = apple_gfx_tvm_on;
	tvm->genpd.power_off = apple_gfx_tvm_off;
	ret = pm_genpd_init(&tvm->genpd, NULL, !active);
	if (ret)
		return ret;
	ret = of_genpd_add_provider_simple(dev->of_node, &tvm->genpd);
	if (ret) {
		pm_genpd_remove(&tvm->genpd);
		return ret;
	}

	apple_tvm_aux_init(pdev, tvm);
	if (tvm->nr_doms) {
		mutex_lock(&tvm->lock);
		apple_tvm_enable_all_locked(tvm);
		mutex_unlock(&tvm->lock);

		tvm->debugfs = debugfs_create_dir("apple-tvm", NULL);
		debugfs_create_file("status", 0444, tvm->debugfs, tvm,
				    &apple_tvm_status_fops);
	}

	return 0;
}

static void apple_gfx_tvm_shutdown(struct platform_device *pdev)
{
	struct apple_gfx_tvm *tvm = platform_get_drvdata(pdev);

	if (!tvm || !tvm->nr_doms)
		return;

	debugfs_remove_recursive(tvm->debugfs);
	tvm->debugfs = NULL;

	mutex_lock(&tvm->lock);
	apple_tvm_restore_all_locked(tvm);
	mutex_unlock(&tvm->lock);
}

static int apple_gfx_tvm_suspend(struct device *dev)
{
	struct apple_gfx_tvm *tvm = dev_get_drvdata(dev);

	if (!tvm || !tvm->nr_doms || !pm_suspend_via_firmware())
		return 0;

	mutex_lock(&tvm->lock);
	apple_tvm_restore_all_locked(tvm);
	tvm->sleep_restored = true;
	mutex_unlock(&tvm->lock);
	return 0;
}

static int apple_gfx_tvm_resume(struct device *dev)
{
	struct apple_gfx_tvm *tvm = dev_get_drvdata(dev);

	if (!tvm || !tvm->nr_doms)
		return 0;

	mutex_lock(&tvm->lock);
	if (tvm->sleep_restored || pm_resume_via_firmware()) {
		tvm->sleep_restored = false;
		apple_tvm_enable_all_locked(tvm);
	}
	mutex_unlock(&tvm->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(apple_gfx_tvm_pm_ops,
				apple_gfx_tvm_suspend,
				apple_gfx_tvm_resume);

static const struct of_device_id apple_gfx_tvm_match[] = {
	{ .compatible = "apple,t8122-gfx-tvm" },
	{ .compatible = "apple,t8132-gfx-tvm" },
	{ }
};

/* The domain is a permanent SoC resource; consumers can outlive probe. */
static struct platform_driver apple_gfx_tvm_driver = {
	.probe = apple_gfx_tvm_probe,
	.shutdown = apple_gfx_tvm_shutdown,
	.driver = {
		.name = "apple-gfx-tvm",
		.of_match_table = apple_gfx_tvm_match,
		.pm = pm_sleep_ptr(&apple_gfx_tvm_pm_ops),
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(apple_gfx_tvm_driver);
