// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Ryan Murray */
/*
 * Apple Silicon DisplayPort AUX channel controller driver ("apple,dptx-aux").
 *
 * Manages the AP-side DisplayPort AUX controllers (e.g. T6050/T8142 dptx0-aux
 * and dptx1-aux), exposes a standard struct drm_dp_aux, and coordinates
 * exclusive inactive-link AUX access through the display crossbar.
 */

#include <linux/bits.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/list.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/soc/apple/dp-tunnel.h>

#include <drm/display/drm_dp.h>
#include <drm/display/drm_dp_helper.h>

#include "dptx-aux.h"

#define APPLE_DPTX_AUX_POLL_US		10
#define APPLE_DPTX_AUX_TIMEOUT_US	20000
#define APPLE_DPTX_AUX_AUTOSUSPEND_MS	500

struct apple_dptx_aux {
	struct list_head list;
	struct device *dev;
	void __iomem *regs;
	struct reset_control *reset;
	struct drm_dp_aux drm_aux;
	struct mutex lock; /* serializes target selection and AUX transactions */
	unsigned int xbar_src;
	u32 sel;
	bool has_sel;
	bool initialized;
};

static DEFINE_MUTEX(apple_dptx_aux_list_lock);
static LIST_HEAD(apple_dptx_aux_list);

static u32 apple_dptx_aux_mmio_readl(void *ctx, u32 reg)
{
	struct apple_dptx_aux *aux = ctx;

	return readl(aux->regs + reg);
}

static void apple_dptx_aux_mmio_writel(void *ctx, u32 reg, u32 val)
{
	struct apple_dptx_aux *aux = ctx;

	writel(val, aux->regs + reg);
}

static int apple_dptx_aux_mmio_poll(void *ctx, u32 *sta)
{
	struct apple_dptx_aux *aux = ctx;

	return readl_poll_timeout(aux->regs + APPLE_DPTX_AUX_INT_STA, *sta,
				  *sta & (APPLE_DPTX_AUX_INT_REPLY |
					  APPLE_DPTX_AUX_INT_ERROR),
				  APPLE_DPTX_AUX_POLL_US,
				  APPLE_DPTX_AUX_TIMEOUT_US);
}

static const struct apple_dptx_aux_io apple_dptx_aux_mmio_io = {
	.readl = apple_dptx_aux_mmio_readl,
	.writel = apple_dptx_aux_mmio_writel,
	.poll_int = apple_dptx_aux_mmio_poll,
};

static ssize_t apple_dptx_aux_transfer(struct drm_dp_aux *drm_aux,
				       struct drm_dp_aux_msg *msg)
{
	struct apple_dptx_aux *aux = container_of(drm_aux, struct apple_dptx_aux,
						  drm_aux);
	ssize_t ret;
	int pm_ret;

	mutex_lock(&aux->lock);
	if (!aux->has_sel) {
		mutex_unlock(&aux->lock);
		return -ENODEV;
	}

	pm_ret = pm_runtime_resume_and_get(aux->dev);
	if (pm_ret < 0) {
		mutex_unlock(&aux->lock);
		return pm_ret;
	}

	if (!aux->initialized) {
		pm_ret = apple_dptx_aux_hw_init_io(&apple_dptx_aux_mmio_io,
						   aux, aux->sel);
		if (pm_ret) {
			pm_runtime_put_autosuspend(aux->dev);
			mutex_unlock(&aux->lock);
			return pm_ret;
		}
		aux->initialized = true;
	}

	ret = apple_dptx_aux_transfer_io(&apple_dptx_aux_mmio_io, aux, msg);
	if (ret < 0)
		dev_dbg(aux->dev,
			"AUX transfer err=%zd req=0x%x addr=0x%x ch=0x%x rx=0x%x buf=0x%x sel=0x%x\n",
			ret, msg->request, msg->address,
			readl(aux->regs + APPLE_DPTX_AUX_CH_STA),
			readl(aux->regs + APPLE_DPTX_AUX_RX_COMM),
			readl(aux->regs + APPLE_DPTX_AUX_BUF_CTL),
			readl(aux->regs + APPLE_DPTX_AUX_SEL));

	pm_runtime_mark_last_busy(aux->dev);
	pm_runtime_put_autosuspend(aux->dev);
	mutex_unlock(&aux->lock);
	return ret;
}

/*
 * Acquire an AP AUX controller and temporarily route it through @xbar to
 * (@atc, @local_port) while no main-link video stream is active, invoke @fn
 * with the standard struct drm_dp_aux adapter, and unconditionally restore
 * the prior crossbar route before returning.
 */
int apple_dptx_aux_with_atc(struct device *caller, struct mux_control *xbar,
			    unsigned int atc, unsigned int local_port,
			    int (*fn)(struct drm_dp_aux *aux, void *ctx),
			    void *ctx)
{
	struct apple_dptx_aux *aux = NULL, *cand;
	int sel, ret = -ENODEV;

	if (!caller || !xbar || !fn)
		return -EINVAL;

	sel = apple_dptx_aux_atc_sel(atc, local_port);
	if (sel < 0)
		return sel;

	mutex_lock(&apple_dptx_aux_list_lock);
	list_for_each_entry(cand, &apple_dptx_aux_list, list) {
		ret = apple_dpxbar_aux_acquire(xbar, cand->xbar_src);
		if (!ret) {
			aux = cand;
			break;
		}
	}
	if (!aux) {
		mutex_unlock(&apple_dptx_aux_list_lock);
		dev_dbg(caller, "ap-aux ATC%u dfp=%u: crossbar acquire skipped: %d\n",
			atc, local_port, ret);
		return ret;
	}

	mutex_lock(&aux->lock);
	aux->sel = sel;
	aux->has_sel = true;
	aux->initialized = false;
	mutex_unlock(&aux->lock);

	ret = fn(&aux->drm_aux, ctx);

	mutex_lock(&aux->lock);
	aux->has_sel = false;
	mutex_unlock(&aux->lock);

	apple_dpxbar_aux_release(xbar);
	mutex_unlock(&apple_dptx_aux_list_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_dptx_aux_with_atc);

static int apple_dptx_aux_runtime_suspend(struct device *dev)
{
	struct apple_dptx_aux *aux = dev_get_drvdata(dev);

	aux->initialized = false;
	return 0;
}

static int apple_dptx_aux_runtime_resume(struct device *dev)
{
	struct apple_dptx_aux *aux = dev_get_drvdata(dev);

	aux->initialized = false;
	if (aux->reset)
		return reset_control_reset(aux->reset);
	return 0;
}

static const struct dev_pm_ops apple_dptx_aux_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
	RUNTIME_PM_OPS(apple_dptx_aux_runtime_suspend,
		       apple_dptx_aux_runtime_resume, NULL)
};

static void apple_dptx_aux_unregister(void *data)
{
	struct apple_dptx_aux *aux = data;

	mutex_lock(&apple_dptx_aux_list_lock);
	list_del_init(&aux->list);
	mutex_unlock(&apple_dptx_aux_list_lock);
}

static int apple_dptx_aux_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_dptx_aux *aux;
	u32 ufp = 5;
	int ret;

	aux = devm_kzalloc(dev, sizeof(*aux), GFP_KERNEL);
	if (!aux)
		return -ENOMEM;

	INIT_LIST_HEAD(&aux->list);
	aux->dev = dev;
	mutex_init(&aux->lock);

	of_property_read_u32(dev->of_node, "apple,ufp-endpoint", &ufp);
	if (ufp == 5)
		aux->xbar_src = APPLE_DPXBAR_SRC_AUX0;
	else if (ufp == 6)
		aux->xbar_src = APPLE_DPXBAR_SRC_AUX1;
	else
		return dev_err_probe(dev, -EINVAL,
				     "unsupported apple,ufp-endpoint %u\n", ufp);

	/* Both ADT reg tuples cover the same 0x4000 window; map resource 0 only. */
	aux->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(aux->regs))
		return PTR_ERR(aux->regs);

	aux->reset = devm_reset_control_get_optional_exclusive(dev, NULL);
	if (IS_ERR(aux->reset))
		return dev_err_probe(dev, PTR_ERR(aux->reset),
				     "failed to get reset control\n");

	platform_set_drvdata(pdev, aux);
	pm_runtime_set_autosuspend_delay(dev, APPLE_DPTX_AUX_AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	aux->drm_aux.name = dev_name(dev);
	aux->drm_aux.dev = dev;
	aux->drm_aux.transfer = apple_dptx_aux_transfer;
	drm_dp_aux_init(&aux->drm_aux);

	mutex_lock(&apple_dptx_aux_list_lock);
	list_add_tail(&aux->list, &apple_dptx_aux_list);
	mutex_unlock(&apple_dptx_aux_list_lock);

	ret = devm_add_action_or_reset(dev, apple_dptx_aux_unregister, aux);
	if (ret)
		return ret;

	dev_info(dev, "DisplayPort AUX ready (ufp=%u xbar_src=%u)\n",
		 ufp, aux->xbar_src);
	return 0;
}

static const struct of_device_id apple_dptx_aux_of_match[] = {
	{ .compatible = "apple,t6050-dptx-aux" },
	{ .compatible = "apple,t8142-dptx-aux" },
	{ .compatible = "apple,dptx-aux" },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_dptx_aux_of_match);

static struct platform_driver apple_dptx_aux_driver = {
	.driver = {
		.name = "apple-dptx-aux",
		.of_match_table = apple_dptx_aux_of_match,
		.pm = pm_ptr(&apple_dptx_aux_pm_ops),
	},
	.probe = apple_dptx_aux_probe,
};
module_platform_driver(apple_dptx_aux_driver);

MODULE_DESCRIPTION("Apple Silicon DisplayPort AUX channel driver");
MODULE_LICENSE("Dual MIT/GPL");
