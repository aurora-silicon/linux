// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * T8122/T8132 GFX TVM gate, a parent of the PMGR GFX power domain, and the
 * T8132/T8142/T6041 auxiliary TVM blocks.
 */
#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/build_bug.h>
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
#include <linux/string.h>
#include <linux/suspend.h>
#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/static_stub.h>
#endif

#define GFX_TVM_ENABLE			BIT(0)

/*
 * T8132 PMGR_SOC_TVM domain windows ("soc" at +0x000, "dcs" at +0x400,
 * "disp" at +0xc00).
 *
 * Each domain exposes its enable bit at +0x000 BIT(0) and active status bit
 * at +0x3e0 BIT(1). Lookup tables are pre-loaded by iBoot before OS handoff.
 *
 * T8142 has the same three blocks at a stride of 0x1000 ("soc", "dcs", "disp"),
 * with the status word at +0x2a0 and the active bit at BIT(0), and no GFX one:
 * its GFX domain has no TVM gate for the kernel to operate.
 *
 * T6041 has five SoC-bank blocks ("soc", "dcs0", "dcs1", "disp", "disp2",
 * stride 0x8000, status at +0x250 BIT(1)) and three GFX/AFR-bank blocks
 * ("gfx0", "gfx1", "afr", status at +0x3e0 BIT(1)). Both banks overlap larger
 * PMGR clock and GPU apertures, so T6041 maps them without claiming the memory
 * regions, and none acts as a power-domain gate for ps_gfx.
 */
#define T6041_TVM_SOC_STATUS_OFF	0x250
#define T6041_TVM_GFX_STATUS_OFF	0x3e0
#define T8132_TVM_STATUS_OFF		0x3e0
#define T8142_TVM_STATUS_OFF		0x2a0
#define T6041_TVM_STATUS_ACTIVE		BIT(1)
#define T8132_TVM_STATUS_ACTIVE		BIT(1)
#define T8142_TVM_STATUS_ACTIVE		BIT(0)
#define APPLE_TVM_POLL_US		10
#define APPLE_TVM_TIMEOUT_US		200000
#define APPLE_TVM_MAX_DOMS		8

struct apple_tvm_dom_desc {
	const char *reg_name;
	const char *label;
	u32 status_off;	/* status word in this auxiliary window */
};

static const struct apple_tvm_dom_desc t8132_tvm_doms[] = {
	{
		.reg_name = "dcs",
		.label = "dcs-tvm",
		.status_off = T8132_TVM_STATUS_OFF,
	},
	{
		.reg_name = "disp",
		.label = "disp-tvm",
		.status_off = T8132_TVM_STATUS_OFF,
	},
	{
		.reg_name = "soc",
		.label = "soc-tvm",
		.status_off = T8132_TVM_STATUS_OFF,
	},
};

static const struct apple_tvm_dom_desc t8142_tvm_doms[] = {
	{
		.reg_name = "dcs",
		.label = "dcs-tvm",
		.status_off = T8142_TVM_STATUS_OFF,
	},
	{
		.reg_name = "disp",
		.label = "disp-tvm",
		.status_off = T8142_TVM_STATUS_OFF,
	},
	{
		.reg_name = "soc",
		.label = "soc-tvm",
		.status_off = T8142_TVM_STATUS_OFF,
	},
};

/* Ordered to match the T604x PMGR quiesce sequence (soc disabled last). */
static const struct apple_tvm_dom_desc t6041_tvm_doms[] = {
	{
		.reg_name = "disp2",
		.label = "disp2-tvm",
		.status_off = T6041_TVM_SOC_STATUS_OFF,
	},
	{
		.reg_name = "afr",
		.label = "afr-tvm",
		.status_off = T6041_TVM_GFX_STATUS_OFF,
	},
	{
		.reg_name = "dcs0",
		.label = "dcs0-tvm",
		.status_off = T6041_TVM_SOC_STATUS_OFF,
	},
	{
		.reg_name = "dcs1",
		.label = "dcs1-tvm",
		.status_off = T6041_TVM_SOC_STATUS_OFF,
	},
	{
		.reg_name = "gfx0",
		.label = "gfx0-tvm",
		.status_off = T6041_TVM_GFX_STATUS_OFF,
	},
	{
		.reg_name = "gfx1",
		.label = "gfx1-tvm",
		.status_off = T6041_TVM_GFX_STATUS_OFF,
	},
	{
		.reg_name = "disp",
		.label = "disp-tvm",
		.status_off = T6041_TVM_SOC_STATUS_OFF,
	},
	{
		.reg_name = "soc",
		.label = "soc-tvm",
		.status_off = T6041_TVM_SOC_STATUS_OFF,
	},
};

static_assert(ARRAY_SIZE(t8132_tvm_doms) <= APPLE_TVM_MAX_DOMS);
static_assert(ARRAY_SIZE(t8142_tvm_doms) <= APPLE_TVM_MAX_DOMS);
static_assert(ARRAY_SIZE(t6041_tvm_doms) <= APPLE_TVM_MAX_DOMS);

struct apple_tvm_soc {
	const char *name;
	const struct apple_tvm_dom_desc *doms;
	unsigned int nr_doms;
	u32 status_active;	/* set in the status word while the margin applies */
	bool gfx_gate;	/* the first resource is the GFX control word */
	bool shared_mmio;	/* windows overlap another device's aperture */
};

struct apple_tvm_dom {
	void __iomem *base;
	bool boot_enabled;
	bool active;
};

struct apple_gfx_tvm {
	struct generic_pm_domain genpd;
	struct device *dev;
	const struct apple_tvm_soc *soc;
	void __iomem *reg;
	struct mutex lock; /* serializes auxiliary TVM state and MMIO */
	struct dentry *debugfs;
	struct apple_tvm_dom doms[APPLE_TVM_MAX_DOMS];
	unsigned int nr_doms;
	bool sleep_restored;
};

static u32 apple_tvm_readl(void __iomem *reg)
{
#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(apple_tvm_readl, reg);
#endif
	return readl(reg);
}

static void apple_tvm_writel(u32 val, void __iomem *reg)
{
#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(apple_tvm_writel, val, reg);
#endif
	writel(val, reg);
}

static bool apple_tvm_suspend_via_firmware(void)
{
#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(apple_tvm_suspend_via_firmware);
#endif
	return pm_suspend_via_firmware();
}

static bool apple_tvm_resume_via_firmware(void)
{
#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(apple_tvm_resume_via_firmware);
#endif
	return pm_resume_via_firmware();
}

static bool apple_tvm_restored_cold(void)
{
#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(apple_tvm_restored_cold);
#endif
	return pm_hibernate_restored_cold();
}

static int apple_tvm_dom_write_locked(struct apple_gfx_tvm *tvm,
				      unsigned int id, bool enable)
{
	const struct apple_tvm_dom_desc *desc = &tvm->soc->doms[id];
	struct apple_tvm_dom *dom = &tvm->doms[id];
	void __iomem *ctrl_reg = dom->base;
	void __iomem *status_reg = dom->base + desc->status_off;
	u32 cur, next, val, status;
	int ret;

	cur = apple_tvm_readl(ctrl_reg);
	next = (cur & ~GFX_TVM_ENABLE) | (enable ? GFX_TVM_ENABLE : 0);
	apple_tvm_writel(next, ctrl_reg);

	ret = read_poll_timeout(apple_tvm_readl, val,
				!!(val & GFX_TVM_ENABLE) == enable,
				1, 1000, false, ctrl_reg);
	if (ret) {
		dev_warn(tvm->dev,
			 "%s ctrl poll timeout (%#010x -> %#010x)\n",
			 desc->label, cur, val);
		return ret;
	}

	if (!enable) {
		ret = read_poll_timeout(apple_tvm_readl, status,
					!(status & tvm->soc->status_active),
					APPLE_TVM_POLL_US,
					APPLE_TVM_TIMEOUT_US, false,
					status_reg);
		if (ret) {
			dev_warn(tvm->dev,
				 "%s disable status timeout (%#010x)\n",
				 desc->label, status);
			return ret;
		}
	} else {
		status = apple_tvm_readl(status_reg);
	}

	dev_dbg(tvm->dev, "%s ctrl %#010x -> %#010x status %#010x\n",
		desc->label, cur, val, status);
	return 0;
}

static int apple_tvm_enable_all_locked(struct apple_gfx_tvm *tvm)
{
	unsigned int i;
	int ret = 0;

	/* Enable in reverse of the quiesce order (soc first). */
	for (i = tvm->soc->nr_doms; i-- > 0; ) {
		struct apple_tvm_dom *dom = &tvm->doms[i];
		int err;

		if (!dom->base)
			continue;
		if (dom->active &&
		    (apple_tvm_readl(dom->base) & GFX_TVM_ENABLE))
			continue;
		err = apple_tvm_dom_write_locked(tvm, i, true);
		if (err) {
			dom->active = !!(apple_tvm_readl(dom->base) &
					 GFX_TVM_ENABLE);
			if (!ret)
				ret = err;
			continue;
		}
		dom->active = true;
	}

	return ret;
}

static int apple_tvm_restore_all_locked(struct apple_gfx_tvm *tvm,
					bool stop_on_err)
{
	unsigned int i;
	int ret = 0;

	for (i = 0; i < tvm->soc->nr_doms; i++) {
		struct apple_tvm_dom *dom = &tvm->doms[i];
		int err;

		if (!dom->base || !dom->active)
			continue;
		err = apple_tvm_dom_write_locked(tvm, i, dom->boot_enabled);
		if (err) {
			dom->active = !!(apple_tvm_readl(dom->base) &
					 GFX_TVM_ENABLE);
			if (!ret)
				ret = err;
			if (stop_on_err)
				break;
			continue;
		}
		dom->active = false;
	}

	return ret;
}

static void apple_tvm_iounmap(void *base)
{
	iounmap((__force void __iomem *)base);
}

static void __iomem *apple_tvm_ioremap(struct device *dev,
				       const struct resource *res,
				       bool shared_mmio)
{
	void __iomem *base;
	int ret;

	if (!shared_mmio)
		return devm_ioremap_resource(dev, res);

	if (res->flags & IORESOURCE_MEM_NONPOSTED)
		base = ioremap_np(res->start, resource_size(res));
	else
		base = ioremap(res->start, resource_size(res));
	if (!base)
		return IOMEM_ERR_PTR(-ENOMEM);

	ret = devm_add_action_or_reset(dev, apple_tvm_iounmap,
				       (__force void *)base);
	if (ret)
		return IOMEM_ERR_PTR(ret);

	return base;
}

static void apple_tvm_aux_init(struct platform_device *pdev,
			       struct apple_gfx_tvm *tvm)
{
	struct device *dev = &pdev->dev;
	unsigned int i;

	for (i = 0; i < tvm->soc->nr_doms; i++) {
		const struct apple_tvm_dom_desc *desc = &tvm->soc->doms[i];
		struct resource *res;
		void __iomem *base;

		res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
						   desc->reg_name);
		if (!res)
			continue;
		if (resource_size(res) < desc->status_off + sizeof(u32)) {
			dev_warn(dev, "ignoring undersized %s resource (%pR)\n",
				 desc->label, res);
			continue;
		}
		base = apple_tvm_ioremap(dev, res, tvm->soc->shared_mmio);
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
	unsigned int i;

	if (tvm->reg) {
		u32 gfx_ctrl = readl(tvm->reg);

		seq_printf(s, "%-9s: ctrl=0x%08x en=%d genpd\n",
			   "gfx-tvm", gfx_ctrl, !!(gfx_ctrl & GFX_TVM_ENABLE));
	}

	mutex_lock(&tvm->lock);
	for (i = 0; i < tvm->soc->nr_doms; i++) {
		const struct apple_tvm_dom_desc *desc = &tvm->soc->doms[i];
		struct apple_tvm_dom *dom = &tvm->doms[i];
		u32 ctrl, status;

		if (!dom->base)
			continue;
		ctrl = readl(dom->base);
		status = readl(dom->base + desc->status_off);
		seq_printf(s, "%-9s: ctrl=0x%08x en=%d status=0x%08x active=%d\n",
			   desc->label,
			   ctrl, !!(ctrl & GFX_TVM_ENABLE),
			   status, !!(status & tvm->soc->status_active));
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

static int apple_gfx_tvm_gate_init(struct platform_device *pdev,
				   struct apple_gfx_tvm *tvm)
{
	struct device *dev = &pdev->dev;
	bool active;
	int ret;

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
	if (ret)
		pm_genpd_remove(&tvm->genpd);

	return ret;
}

static int apple_gfx_tvm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_gfx_tvm *tvm;
	int ret;

	tvm = devm_kzalloc(dev, sizeof(*tvm), GFP_KERNEL);
	if (!tvm)
		return -ENOMEM;
	tvm->dev = dev;
	tvm->soc = of_device_get_match_data(dev);
	if (!tvm->soc || tvm->soc->nr_doms > APPLE_TVM_MAX_DOMS)
		return -EINVAL;
	mutex_init(&tvm->lock);
	platform_set_drvdata(pdev, tvm);

	if (tvm->soc->gfx_gate) {
		ret = apple_gfx_tvm_gate_init(pdev, tvm);
		if (ret)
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
	apple_tvm_restore_all_locked(tvm, false);
	mutex_unlock(&tvm->lock);
}

static int apple_gfx_tvm_quiesce(struct apple_gfx_tvm *tvm)
{
	int ret;

	mutex_lock(&tvm->lock);
	ret = apple_tvm_restore_all_locked(tvm, true);
	if (ret) {
		tvm->sleep_restored = !!apple_tvm_enable_all_locked(tvm);
		mutex_unlock(&tvm->lock);
		return ret;
	}
	tvm->sleep_restored = true;
	mutex_unlock(&tvm->lock);
	return 0;
}

static int apple_gfx_tvm_suspend(struct device *dev)
{
	struct apple_gfx_tvm *tvm = dev_get_drvdata(dev);

	if (!tvm || !tvm->nr_doms || !apple_tvm_suspend_via_firmware())
		return 0;

	return apple_gfx_tvm_quiesce(tvm);
}

static int apple_gfx_tvm_poweroff(struct device *dev)
{
	struct apple_gfx_tvm *tvm = dev_get_drvdata(dev);

	if (!tvm || !tvm->nr_doms)
		return 0;

	return apple_gfx_tvm_quiesce(tvm);
}

static int apple_gfx_tvm_resume(struct device *dev)
{
	struct apple_gfx_tvm *tvm = dev_get_drvdata(dev);

	if (!tvm || !tvm->nr_doms)
		return 0;

	mutex_lock(&tvm->lock);
	if (tvm->sleep_restored || apple_tvm_resume_via_firmware())
		tvm->sleep_restored = !!apple_tvm_enable_all_locked(tvm);
	mutex_unlock(&tvm->lock);
	return 0;
}

static int apple_gfx_tvm_restore(struct device *dev)
{
	struct apple_gfx_tvm *tvm = dev_get_drvdata(dev);

	if (!tvm || !tvm->nr_doms)
		return 0;

	mutex_lock(&tvm->lock);
	if (tvm->sleep_restored || apple_tvm_restored_cold())
		tvm->sleep_restored = !!apple_tvm_enable_all_locked(tvm);
	mutex_unlock(&tvm->lock);
	return 0;
}

static void apple_gfx_tvm_complete(struct device *dev)
{
	struct apple_gfx_tvm *tvm = dev_get_drvdata(dev);

	if (!tvm || !tvm->nr_doms)
		return;

	mutex_lock(&tvm->lock);
	if (tvm->sleep_restored)
		tvm->sleep_restored = !!apple_tvm_enable_all_locked(tvm);
	mutex_unlock(&tvm->lock);
}

static const struct dev_pm_ops apple_gfx_tvm_pm_ops = {
	.suspend = pm_sleep_ptr(apple_gfx_tvm_suspend),
	.resume = pm_sleep_ptr(apple_gfx_tvm_resume),
	.freeze = pm_sleep_ptr(apple_gfx_tvm_suspend),
	.thaw = pm_sleep_ptr(apple_gfx_tvm_resume),
	.poweroff = pm_sleep_ptr(apple_gfx_tvm_poweroff),
	.restore = pm_sleep_ptr(apple_gfx_tvm_restore),
	.complete = pm_sleep_ptr(apple_gfx_tvm_complete),
};

static const struct apple_tvm_soc t8132_tvm_soc = {
	.name = "t8132",
	.doms = t8132_tvm_doms,
	.nr_doms = ARRAY_SIZE(t8132_tvm_doms),
	.status_active = T8132_TVM_STATUS_ACTIVE,
	.gfx_gate = true,
};

static const struct apple_tvm_soc t8142_tvm_soc = {
	.name = "t8142",
	.doms = t8142_tvm_doms,
	.nr_doms = ARRAY_SIZE(t8142_tvm_doms),
	.status_active = T8142_TVM_STATUS_ACTIVE,
	.gfx_gate = false,
};

static const struct apple_tvm_soc t6041_tvm_soc = {
	.name = "t6041",
	.doms = t6041_tvm_doms,
	.nr_doms = ARRAY_SIZE(t6041_tvm_doms),
	.status_active = T6041_TVM_STATUS_ACTIVE,
	.gfx_gate = false,
	.shared_mmio = true,
};

static const struct of_device_id apple_gfx_tvm_match[] = {
	{ .compatible = "apple,t8122-gfx-tvm", .data = &t8132_tvm_soc },
	{ .compatible = "apple,t8132-gfx-tvm", .data = &t8132_tvm_soc },
	{ .compatible = "apple,t8142-tvm", .data = &t8142_tvm_soc },
	{ .compatible = "apple,t6041-tvm", .data = &t6041_tvm_soc },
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

#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/device.h>
#include <kunit/test.h>

#define APPLE_TVM_TEST_WIN_WORDS	(0x400 / sizeof(u32))

struct apple_tvm_test_state {
	u32 mem[APPLE_TVM_MAX_DOMS][APPLE_TVM_TEST_WIN_WORDS];
	bool ctrl_stuck[APPLE_TVM_MAX_DOMS];
	bool ctrl_reject_enable[APPLE_TVM_MAX_DOMS];
	bool status_stuck[APPLE_TVM_MAX_DOMS];
	bool status_stays_zero[APPLE_TVM_MAX_DOMS];
	bool fw_suspend;
	bool fw_resume;
	bool cold_restore;
	unsigned int nr_doms;
	unsigned int status_word[APPLE_TVM_MAX_DOMS];
	u32 status_active;
	unsigned int reads;
	unsigned int writes;
	unsigned int write_order[APPLE_TVM_MAX_DOMS];
	unsigned int write_order_len;
};

static struct apple_tvm_test_state *apple_tvm_test_ctx;

static int apple_tvm_test_dom_idx(const void __iomem *reg, unsigned int *off)
{
	struct apple_tvm_test_state *st = apple_tvm_test_ctx;
	uintptr_t addr = (uintptr_t)(__force const void *)reg;
	unsigned int i;

	for (i = 0; i < st->nr_doms; i++) {
		uintptr_t base = (uintptr_t)&st->mem[i][0];

		if (addr >= base && addr < base + sizeof(st->mem[i])) {
			*off = addr - base;
			return i;
		}
	}
	return -1;
}

static u32 apple_tvm_test_readl(void __iomem *reg)
{
	struct apple_tvm_test_state *st = apple_tvm_test_ctx;

	st->reads++;
	return *(u32 *)(__force void *)reg;
}

static void apple_tvm_test_writel(u32 val, void __iomem *reg)
{
	struct apple_tvm_test_state *st = apple_tvm_test_ctx;
	unsigned int off = 0;
	int idx = apple_tvm_test_dom_idx(reg, &off);

	st->writes++;
	if (idx >= 0 && off == 0) {
		if (st->write_order_len < APPLE_TVM_MAX_DOMS)
			st->write_order[st->write_order_len++] = idx;
		if (st->ctrl_stuck[idx] ||
		    (st->ctrl_reject_enable[idx] && (val & GFX_TVM_ENABLE)))
			return;
		st->mem[idx][0] = val;
		if (!st->status_stuck[idx]) {
			u32 status = ((val & GFX_TVM_ENABLE) &&
				      !st->status_stays_zero[idx]) ?
				     st->status_active : 0;

			st->mem[idx][st->status_word[idx]] = status;
		}
		return;
	}
	*(u32 *)(__force void *)reg = val;
}

static bool apple_tvm_test_suspend_via_firmware(void)
{
	return apple_tvm_test_ctx->fw_suspend;
}

static bool apple_tvm_test_resume_via_firmware(void)
{
	return apple_tvm_test_ctx->fw_resume;
}

static bool apple_tvm_test_restored_cold(void)
{
	return apple_tvm_test_ctx->cold_restore;
}

static struct apple_gfx_tvm *
apple_tvm_test_setup_soc(struct kunit *test, const struct apple_tvm_soc *soc,
			 struct apple_tvm_test_state **out_st)
{
	struct apple_tvm_test_state *st;
	struct apple_gfx_tvm *tvm;
	struct device *dev;
	unsigned int i;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	KUNIT_ASSERT_LE(test, soc->nr_doms, (unsigned int)APPLE_TVM_MAX_DOMS);
	st->nr_doms = soc->nr_doms;
	st->status_active = soc->status_active;
	dev = kunit_device_register(test, "apple-gfx-tvm-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	tvm = kunit_kzalloc(test, sizeof(*tvm), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tvm);

	tvm->dev = dev;
	tvm->soc = soc;
	mutex_init(&tvm->lock);
	dev_set_drvdata(dev, tvm);

	for (i = 0; i < soc->nr_doms; i++) {
		KUNIT_ASSERT_LT(test, soc->doms[i].status_off,
				(u32)(APPLE_TVM_TEST_WIN_WORDS * sizeof(u32)));
		st->status_word[i] = soc->doms[i].status_off / sizeof(u32);
		tvm->doms[i].base = (__force void __iomem *)&st->mem[i][0];
		tvm->doms[i].boot_enabled = false;
	}
	tvm->nr_doms = soc->nr_doms;

	apple_tvm_test_ctx = st;
	kunit_activate_static_stub(test, apple_tvm_readl, apple_tvm_test_readl);
	kunit_activate_static_stub(test, apple_tvm_writel, apple_tvm_test_writel);
	kunit_activate_static_stub(test, apple_tvm_suspend_via_firmware,
				   apple_tvm_test_suspend_via_firmware);
	kunit_activate_static_stub(test, apple_tvm_resume_via_firmware,
				   apple_tvm_test_resume_via_firmware);
	kunit_activate_static_stub(test, apple_tvm_restored_cold,
				   apple_tvm_test_restored_cold);

	mutex_lock(&tvm->lock);
	KUNIT_ASSERT_EQ(test, apple_tvm_enable_all_locked(tvm), 0);
	mutex_unlock(&tvm->lock);

	*out_st = st;
	return tvm;
}

static struct apple_gfx_tvm *apple_tvm_test_setup(struct kunit *test,
						  struct apple_tvm_test_state **out_st)
{
	const struct apple_tvm_soc *soc = *(const struct apple_tvm_soc *const *)test->param_value;

	return apple_tvm_test_setup_soc(test, soc, out_st);
}

static void apple_gfx_tvm_suspend_resume_test(struct kunit *test)
{
	struct apple_tvm_test_state *st;
	struct apple_gfx_tvm *tvm = apple_tvm_test_setup(test, &st);
	unsigned int reads_before, writes_before;
	unsigned int i;

	/* s2idle (not firmware sleep): zero MMIO on suspend, resume, and complete. */
	st->fw_suspend = false;
	st->fw_resume = false;
	reads_before = st->reads;
	writes_before = st->writes;
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_suspend(tvm->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_resume(tvm->dev), 0);
	apple_gfx_tvm_complete(tvm->dev);
	KUNIT_EXPECT_EQ(test, st->reads, reads_before);
	KUNIT_EXPECT_EQ(test, st->writes, writes_before);

	/* Firmware deep sleep: all domains disable cleanly and re-enable on resume. */
	st->fw_suspend = true;
	st->fw_resume = true;
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_suspend(tvm->dev), 0);
	for (i = 0; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_FALSE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE, 0U);
	}
	KUNIT_EXPECT_TRUE(test, tvm->sleep_restored);

	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_resume(tvm->dev), 0);
	for (i = 0; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_TRUE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE,
				(u32)GFX_TVM_ENABLE);
	}
	KUNIT_EXPECT_FALSE(test, tvm->sleep_restored);

	reads_before = st->reads;
	writes_before = st->writes;
	apple_gfx_tvm_complete(tvm->dev);
	KUNIT_EXPECT_EQ(test, st->reads, reads_before);
	KUNIT_EXPECT_EQ(test, st->writes, writes_before);

	apple_tvm_test_ctx = NULL;
}

static void apple_gfx_tvm_suspend_partial_timeout_test(struct kunit *test)
{
	struct apple_tvm_test_state *st;
	struct apple_gfx_tvm *tvm = apple_tvm_test_setup(test, &st);
	unsigned int reads_before, writes_before;
	unsigned int i;

	/*
	 * Domain 0 disables cleanly; domain 1 clears ctrl but times out
	 * waiting for status clear. Suspend must fail and roll back so the
	 * aborted suspend does not leave any domain disabled.
	 */
	st->fw_suspend = true;
	st->status_stuck[1] = true;

	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_suspend(tvm->dev), -ETIMEDOUT);
	for (i = 0; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_TRUE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE,
				(u32)GFX_TVM_ENABLE);
	}
	KUNIT_EXPECT_FALSE(test, tvm->sleep_restored);

	reads_before = st->reads;
	writes_before = st->writes;
	apple_gfx_tvm_complete(tvm->dev);
	KUNIT_EXPECT_EQ(test, st->reads, reads_before);
	KUNIT_EXPECT_EQ(test, st->writes, writes_before);

	apple_tvm_test_ctx = NULL;
}

static void apple_gfx_tvm_suspend_abort_complete_test(struct kunit *test)
{
	struct apple_tvm_test_state *st;
	struct apple_gfx_tvm *tvm = apple_tvm_test_setup(test, &st);
	unsigned int reads_before, writes_before;
	unsigned int i;

	/*
	 * When suspend() returns an error, the PM core does not mark
	 * is_suspended and skips resume(), but dpm_complete() always runs
	 * complete() for every prepared device. Verify that a failed rollback
	 * during an aborted suspend is recovered in complete() without calling
	 * resume().
	 */
	KUNIT_EXPECT_PTR_EQ(test, apple_gfx_tvm_pm_ops.complete,
			    pm_sleep_ptr(apple_gfx_tvm_complete));

	st->fw_suspend = true;
	st->fw_resume = false;
	st->status_stuck[0] = true;
	st->ctrl_reject_enable[0] = true;

	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_suspend(tvm->dev), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, st->mem[0][0] & GFX_TVM_ENABLE, 0U);
	KUNIT_EXPECT_FALSE(test, tvm->doms[0].active);
	for (i = 1; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_TRUE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE,
				(u32)GFX_TVM_ENABLE);
	}
	KUNIT_EXPECT_TRUE(test, tvm->sleep_restored);

	/* Register accepts writes again before dpm_complete() runs. */
	st->status_stuck[0] = false;
	st->ctrl_reject_enable[0] = false;
	st->mem[0][st->status_word[0]] = 0;

	apple_gfx_tvm_complete(tvm->dev);
	for (i = 0; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_TRUE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE,
				(u32)GFX_TVM_ENABLE);
	}
	KUNIT_EXPECT_FALSE(test, tvm->sleep_restored);

	/* Once recovered, subsequent complete() is a zero-MMIO no-op. */
	reads_before = st->reads;
	writes_before = st->writes;
	apple_gfx_tvm_complete(tvm->dev);
	KUNIT_EXPECT_EQ(test, st->reads, reads_before);
	KUNIT_EXPECT_EQ(test, st->writes, writes_before);

	apple_tvm_test_ctx = NULL;
}

static void apple_gfx_tvm_suspend_failed_rollback_resume_test(struct kunit *test)
{
	struct apple_tvm_test_state *st;
	struct apple_gfx_tvm *tvm = apple_tvm_test_setup(test, &st);
	unsigned int i;

	/*
	 * If hardware still rejects enable writes through complete() on the
	 * failing cycle, sleep_restored stays true so a subsequent resume
	 * reconciles domain 0 back to enabled once hardware recovers.
	 */
	st->fw_suspend = true;
	st->fw_resume = false;
	st->status_stuck[0] = true;
	st->ctrl_reject_enable[0] = true;

	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_suspend(tvm->dev), -ETIMEDOUT);
	apple_gfx_tvm_complete(tvm->dev);
	KUNIT_EXPECT_EQ(test, st->mem[0][0] & GFX_TVM_ENABLE, 0U);
	KUNIT_EXPECT_FALSE(test, tvm->doms[0].active);
	for (i = 1; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_TRUE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE,
				(u32)GFX_TVM_ENABLE);
	}
	KUNIT_EXPECT_TRUE(test, tvm->sleep_restored);

	st->status_stuck[0] = false;
	st->ctrl_reject_enable[0] = false;
	st->mem[0][st->status_word[0]] = 0;

	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_resume(tvm->dev), 0);
	KUNIT_EXPECT_TRUE(test, tvm->doms[0].active);
	KUNIT_EXPECT_EQ(test, st->mem[0][0] & GFX_TVM_ENABLE,
			(u32)GFX_TVM_ENABLE);
	KUNIT_EXPECT_FALSE(test, tvm->sleep_restored);

	/*
	 * Even if software still tracks active=true while hardware ctrl is 0,
	 * resume reconciles the hardware register back to enabled.
	 */
	st->mem[0][0] = 0;
	st->mem[0][st->status_word[0]] = 0;
	tvm->doms[0].active = true;
	st->fw_resume = true;

	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_resume(tvm->dev), 0);
	KUNIT_EXPECT_TRUE(test, tvm->doms[0].active);
	KUNIT_EXPECT_EQ(test, st->mem[0][0] & GFX_TVM_ENABLE,
			(u32)GFX_TVM_ENABLE);

	apple_tvm_test_ctx = NULL;
}

static void apple_gfx_tvm_hibernation_test(struct kunit *test)
{
	struct apple_tvm_test_state *st;
	struct apple_gfx_tvm *tvm = apple_tvm_test_setup(test, &st);
	unsigned int reads_before, writes_before;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, apple_gfx_tvm_pm_ops.freeze);
	KUNIT_ASSERT_NOT_NULL(test, apple_gfx_tvm_pm_ops.thaw);
	KUNIT_ASSERT_NOT_NULL(test, apple_gfx_tvm_pm_ops.poweroff);
	KUNIT_ASSERT_NOT_NULL(test, apple_gfx_tvm_pm_ops.restore);

	/*
	 * Hibernation freeze and thaw keep auxiliary TVM domains enabled with
	 * zero MMIO (pm_suspend_via_firmware() and pm_resume_via_firmware()
	 * are both false during hibernation).
	 */
	st->fw_suspend = false;
	st->fw_resume = false;
	st->cold_restore = false;
	reads_before = st->reads;
	writes_before = st->writes;
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_pm_ops.freeze(tvm->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_pm_ops.thaw(tvm->dev), 0);
	KUNIT_EXPECT_EQ(test, st->reads, reads_before);
	KUNIT_EXPECT_EQ(test, st->writes, writes_before);
	KUNIT_EXPECT_FALSE(test, tvm->sleep_restored);

	/*
	 * Hibernation poweroff restores auxiliary TVM domains to boot_enabled
	 * even though pm_suspend_via_firmware() is false.
	 */
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_pm_ops.poweroff(tvm->dev), 0);
	for (i = 0; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_FALSE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE, 0U);
	}
	KUNIT_EXPECT_TRUE(test, tvm->sleep_restored);

	/* Re-enable to simulate image state captured after freeze. */
	mutex_lock(&tvm->lock);
	KUNIT_ASSERT_EQ(test, apple_tvm_enable_all_locked(tvm), 0);
	tvm->sleep_restored = false;
	mutex_unlock(&tvm->lock);

	/* In-place test_resume (cold_restore == false): zero MMIO. */
	reads_before = st->reads;
	writes_before = st->writes;
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_pm_ops.restore(tvm->dev), 0);
	KUNIT_EXPECT_EQ(test, st->reads, reads_before);
	KUNIT_EXPECT_EQ(test, st->writes, writes_before);

	/*
	 * Cold hibernation restore: hardware registers start at cold-boot 0
	 * while the restored image tracks active=true and sleep_restored=false.
	 * restore() must re-enable all auxiliary TVM domains.
	 */
	for (i = 0; i < tvm->soc->nr_doms; i++) {
		st->mem[i][0] = 0;
		st->mem[i][st->status_word[i]] = 0;
	}
	st->cold_restore = true;
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_pm_ops.restore(tvm->dev), 0);
	for (i = 0; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_TRUE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE,
				(u32)GFX_TVM_ENABLE);
	}
	KUNIT_EXPECT_FALSE(test, tvm->sleep_restored);

	/* If a domain rejects enable during restore(), complete() retries it. */
	st->mem[0][0] = 0;
	st->mem[0][st->status_word[0]] = 0;
	st->ctrl_reject_enable[0] = true;
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_pm_ops.restore(tvm->dev), 0);
	KUNIT_EXPECT_FALSE(test, tvm->doms[0].active);
	KUNIT_EXPECT_TRUE(test, tvm->sleep_restored);

	st->ctrl_reject_enable[0] = false;
	apple_gfx_tvm_pm_ops.complete(tvm->dev);
	KUNIT_EXPECT_TRUE(test, tvm->doms[0].active);
	KUNIT_EXPECT_EQ(test, st->mem[0][0] & GFX_TVM_ENABLE,
			(u32)GFX_TVM_ENABLE);
	KUNIT_EXPECT_FALSE(test, tvm->sleep_restored);

	apple_tvm_test_ctx = NULL;
}

static void apple_gfx_tvm_shutdown_boot_enabled_test(struct kunit *test)
{
	struct apple_tvm_test_state *st;
	struct apple_gfx_tvm *tvm = apple_tvm_test_setup(test, &st);
	unsigned int i;

	/*
	 * Domain 0 was already enabled at boot; domain 1 times out on disable.
	 * Shutdown (stop_on_err = false) must keep domain 0 enabled, report
	 * the timeout on domain 1, and still disable all remaining domains.
	 */
	tvm->doms[0].boot_enabled = true;
	st->status_stuck[1] = true;

	mutex_lock(&tvm->lock);
	KUNIT_EXPECT_EQ(test, apple_tvm_restore_all_locked(tvm, false),
			-ETIMEDOUT);
	mutex_unlock(&tvm->lock);

	KUNIT_EXPECT_FALSE(test, tvm->doms[0].active);
	KUNIT_EXPECT_EQ(test, st->mem[0][0] & GFX_TVM_ENABLE,
			(u32)GFX_TVM_ENABLE);
	KUNIT_EXPECT_FALSE(test, tvm->doms[1].active);
	KUNIT_EXPECT_EQ(test, st->mem[1][0] & GFX_TVM_ENABLE, 0U);
	for (i = 2; i < tvm->soc->nr_doms; i++) {
		KUNIT_EXPECT_FALSE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE, 0U);
	}

	apple_tvm_test_ctx = NULL;
}

static void apple_gfx_tvm_t6041_mixed_status_test(struct kunit *test)
{
	static const struct {
		const char *reg_name;
		u32 status_off;
		bool idle_zero;
	} expected[] = {
		{ "disp2", 0x250, false },
		{ "afr",   0x3e0, false },
		{ "dcs0",  0x250, false },
		{ "dcs1",  0x250, false },
		{ "gfx0",  0x3e0, true },
		{ "gfx1",  0x3e0, true },
		{ "disp",  0x250, false },
		{ "soc",   0x250, false },
	};
	struct apple_tvm_test_state *st;
	struct apple_gfx_tvm *tvm = apple_tvm_test_setup_soc(test,
							     &t6041_tvm_soc,
							     &st);
	unsigned int writes_before;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, t6041_tvm_soc.nr_doms,
			(unsigned int)ARRAY_SIZE(expected));
	KUNIT_EXPECT_TRUE(test, t6041_tvm_soc.shared_mmio);
	KUNIT_EXPECT_FALSE(test, t6041_tvm_soc.gfx_gate);

	/*
	 * Verify the T6041 table matches the T604x quiesce order and per-bank
	 * status offsets independently of the driver table. Seed the alternate
	 * status offset in every block with the active bit set so polling the
	 * wrong offset would time out on disable, and model idle GPU rails
	 * (gfx0/gfx1) whose status stays 0x00000000 even while enabled.
	 */
	for (i = 0; i < ARRAY_SIZE(expected); i++) {
		unsigned int other_off = (expected[i].status_off == 0x250) ?
					 0x3e0 : 0x250;

		KUNIT_EXPECT_STREQ(test, t6041_tvm_soc.doms[i].reg_name,
				   expected[i].reg_name);
		KUNIT_EXPECT_EQ(test, t6041_tvm_soc.doms[i].status_off,
				expected[i].status_off);
		st->mem[i][other_off / sizeof(u32)] = T6041_TVM_STATUS_ACTIVE;
		if (expected[i].idle_zero) {
			st->status_stays_zero[i] = true;
			st->mem[i][expected[i].status_off / sizeof(u32)] = 0;
		}
	}

	st->fw_suspend = true;
	st->fw_resume = true;
	st->write_order_len = 0;
	writes_before = st->writes;
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_suspend(tvm->dev), 0);
	KUNIT_EXPECT_EQ(test, st->writes - writes_before,
			(unsigned int)ARRAY_SIZE(expected));
	KUNIT_EXPECT_EQ(test, st->write_order_len,
			(unsigned int)ARRAY_SIZE(expected));
	for (i = 0; i < ARRAY_SIZE(expected); i++) {
		KUNIT_EXPECT_EQ(test, st->write_order[i], i);
		KUNIT_EXPECT_FALSE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE, 0U);
	}

	st->write_order_len = 0;
	writes_before = st->writes;
	KUNIT_EXPECT_EQ(test, apple_gfx_tvm_resume(tvm->dev), 0);
	KUNIT_EXPECT_EQ(test, st->writes - writes_before,
			(unsigned int)ARRAY_SIZE(expected));
	KUNIT_EXPECT_EQ(test, st->write_order_len,
			(unsigned int)ARRAY_SIZE(expected));
	for (i = 0; i < ARRAY_SIZE(expected); i++) {
		KUNIT_EXPECT_EQ(test, st->write_order[i],
				(unsigned int)(ARRAY_SIZE(expected) - 1 - i));
		KUNIT_EXPECT_TRUE(test, tvm->doms[i].active);
		KUNIT_EXPECT_EQ(test, st->mem[i][0] & GFX_TVM_ENABLE,
				(u32)GFX_TVM_ENABLE);
		if (expected[i].idle_zero)
			KUNIT_EXPECT_EQ(test,
					st->mem[i][expected[i].status_off / sizeof(u32)],
					0U);
	}

	apple_tvm_test_ctx = NULL;
}

static const struct apple_tvm_soc *const apple_tvm_test_socs[] = {
	&t8132_tvm_soc,
	&t8142_tvm_soc,
	&t6041_tvm_soc,
};

static void apple_tvm_soc_get_desc(const struct apple_tvm_soc *const *soc, char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%s", (*soc)->name);
}

KUNIT_ARRAY_PARAM(apple_tvm_soc, apple_tvm_test_socs, apple_tvm_soc_get_desc);

static struct kunit_case apple_gfx_tvm_cases[] = {
	KUNIT_CASE_PARAM(apple_gfx_tvm_suspend_resume_test,
			 apple_tvm_soc_gen_params),
	KUNIT_CASE_PARAM(apple_gfx_tvm_suspend_partial_timeout_test,
			 apple_tvm_soc_gen_params),
	KUNIT_CASE_PARAM(apple_gfx_tvm_suspend_abort_complete_test,
			 apple_tvm_soc_gen_params),
	KUNIT_CASE_PARAM(apple_gfx_tvm_suspend_failed_rollback_resume_test,
			 apple_tvm_soc_gen_params),
	KUNIT_CASE_PARAM(apple_gfx_tvm_hibernation_test,
			 apple_tvm_soc_gen_params),
	KUNIT_CASE_PARAM(apple_gfx_tvm_shutdown_boot_enabled_test,
			 apple_tvm_soc_gen_params),
	KUNIT_CASE(apple_gfx_tvm_t6041_mixed_status_test),
	{}
};

static struct kunit_suite apple_gfx_tvm_suite = {
	.name = "apple-gfx-tvm",
	.test_cases = apple_gfx_tvm_cases,
};

kunit_test_suite(apple_gfx_tvm_suite);
#endif
