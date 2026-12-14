// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * System sleep support for Aurora AGX GPUs:
 * - GENPD_NOTIFY_PRE_OFF hold across s2idle and commit-deferred deep sleep
 *   (ported from drm/asahi/sleep_pd.c).
 * - AGX fabric (GFXCAXI2AF, sgx + 0x1000000) cold-boot snapshot and write-on-diff
 *   restore after deep-sleep ps_gfx raise (ported from linux#6040).
 * - IRQ-off apple-sleep commit-stop callbacks, ps_gfx power raise/lower, and
 *   PMP report entry handoff (ported from drm/asahi/g17/sleep.c).
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/bug.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm_domain.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/soc/apple/dcp-v27-sleep.h>
#include <linux/soc/apple/mailbox.h>
#include <linux/soc/apple/pmp-report.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/soc/apple/sleep.h>
#include <linux/suspend.h>
#include <linux/types.h>

/* Prototypes for Rust FFI in shim.rs */
int aurora_sleep_pd_init(struct device *dev);
int aurora_sleep_pd_suspend_noirq_hold(struct device *dev, bool hold_firmware);
int aurora_sleep_pd_resume_noirq(struct device *dev);
bool aurora_sleep_via_firmware(void);
bool aurora_sleep_resume_via_firmware(void);
bool aurora_sleep_dry_run(void);
void aurora_g16_fabric_capture(struct device *dev);
int aurora_sleep_pmp_request(struct device *dev, bool enable);
int aurora_sleep_power_auto_off(struct device *dev, u32 *saved_out);
int aurora_sleep_power_raise(struct device *dev, u32 saved);
int aurora_sleep_power_auto_on(struct device *dev, u32 saved);
int aurora_sleep_power_lower(struct device *dev);
void *aurora_sleep_commit_prepare_classic(struct device *dev,
					  struct apple_rtkit *rtk, bool quiet);
void *aurora_sleep_commit_prepare_sksm(struct device *dev,
				       struct apple_rtkit *rtk_pri,
				       struct apple_rtkit *rtk_sec,
				       struct apple_mbox *mbox_pri,
				       struct apple_mbox *mbox_sec,
				       bool bridge);
bool aurora_sleep_commit_finish(void *commit, u32 *saved_out);
int aurora_sleep_rtkit_warm_restart(struct apple_rtkit *rtk);
void aurora_sleep_rtkit_resume_rx(struct apple_rtkit *rtk);
int aurora_sleep_fabric_selftest(void);

#define PS_AUTO_ENABLE		BIT(28)
#define PS_AUTO			GENMASK(27, 24)
#define PS_MIN			GENMASK(19, 16)
#define PS_BUSY			BIT(11)
#define PS_FLAGS		GENMASK(9, 8)
#define PS_ACTUAL		GENMASK(7, 4)
#define PS_TARGET		GENMASK(3, 0)
#define PS_ACTIVE		0xf
#define PS_POLL_US		100
#define PS_TIMEOUT_US		50000

#define SGX_GATING		0xd06030
#define SGX_GATING_HOLD		BIT(2)
#define SGX_BRIDGE		0x1000104
#define SGX_BRIDGE_WORDS	2
#define SGX_BRIDGE_ENABLE	BIT(0)
#define SGX_AGX_FABRIC		0x1000000
#define SGX_AGX_FABRIC_SIZE	0x1000

#define ASC_CPU_STATUS		0x4
#define ASC_CPU_CONTROL		0x44
#define ASC_CPU_CONTROL_RUN	BIT(4)

/* =========================================================================
 * Part 1: genpd PRE_OFF veto hold (s2idle & commit-deferred deep sleep)
 * ========================================================================= */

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

int aurora_sleep_pd_init(struct device *dev)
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

int aurora_sleep_pd_suspend_noirq_hold(struct device *dev, bool hold_firmware)
{
	struct aurora_sleep_pd *hold;
	int ret;

	if (!dev)
		return 0;
	if (pm_suspend_via_firmware() && !hold_firmware)
		return 0;

	if (!dev->pm_domain) {
		if (of_count_phandle_with_args(dev->of_node, "power-domains",
					       "#power-domain-cells") > 1) {
			dev_warn_once(dev,
				      "GPU has multiple power domains; sleep hold requires a single genpd, refusing sleep\n");
			return -EBUSY;
		}
		return 0;
	}

	if (!dev_pm_genpd_is_on(dev))
		return 0;

	hold = devres_find(dev, aurora_sleep_pd_release, NULL, NULL);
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

int aurora_sleep_pd_resume_noirq(struct device *dev)
{
	struct aurora_sleep_pd *hold;

	if (!dev)
		return 0;
	hold = devres_find(dev, aurora_sleep_pd_release, NULL, NULL);
	if (!hold || !hold->active)
		return 0;

	dev_pm_genpd_remove_notifier(dev);
	hold->active = false;
	return 0;
}

bool aurora_sleep_via_firmware(void)
{
	return pm_suspend_via_firmware();
}

bool aurora_sleep_resume_via_firmware(void)
{
	return pm_resume_via_firmware();
}

bool aurora_sleep_dry_run(void)
{
	return apple_sleep_dry_run();
}

/* =========================================================================
 * Part 2: AGX fabric (GFXCAXI2AF) snapshot & write-on-diff restore (#6040)
 * ========================================================================= */

static const u16 aurora_g16_fabric_offs[] = {
	/* Credit / QoS tables */
	0x200, 0x204, 0x208, 0x20c, 0x210,
	0x240, 0x244, 0x248, 0x24c, 0x250, 0x254,
	0x280, 0x284, 0x288, 0x28c, 0x290,
	0x2c0, 0x2c4, 0x2c8, 0x2cc, 0x2d0, 0x2d4,
	/* Timeouts & bridge enables */
	0x034, 0x038, 0x104, 0x108,
	/* Auto-gating & PM control */
	0x600, 0xc00,
	/* Global control last */
	0x000,
};

struct aurora_g16_fabric_snapshot {
	u32 saved[ARRAY_SIZE(aurora_g16_fabric_offs)];
	bool valid;
};

static DEFINE_MUTEX(aurora_g16_fabric_lock);
static struct {
	struct device *dev;
	void __iomem *io;
	struct aurora_g16_fabric_snapshot snap;
} aurora_g16_fabric;

static void aurora_fabric_capture_buf(struct aurora_g16_fabric_snapshot *snap,
				      void __iomem *io)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(aurora_g16_fabric_offs); i++)
		snap->saved[i] = readl(io + aurora_g16_fabric_offs[i]);
	snap->valid = true;
}

static unsigned int
aurora_fabric_restore_buf(const struct aurora_g16_fabric_snapshot *snap,
			  void __iomem *io)
{
	unsigned int restored = 0;
	size_t i;

	if (!snap->valid)
		return 0;

	for (i = 0; i < ARRAY_SIZE(aurora_g16_fabric_offs); i++) {
		u16 off = aurora_g16_fabric_offs[i];

		if (readl(io + off) != snap->saved[i]) {
			writel(snap->saved[i], io + off);
			restored++;
		}
	}

	if (restored)
		(void)readl(io + aurora_g16_fabric_offs[ARRAY_SIZE(aurora_g16_fabric_offs) - 1]);

	return restored;
}

static void __iomem *aurora_sleep_map(struct device_node *np, const char *name,
				      int index, u64 offset, size_t size)
{
	struct resource res;
	int idx = index;

	if (!np)
		return NULL;
	if (name) {
		idx = of_property_match_string(np, "reg-names", name);
		if (idx < 0)
			return NULL;
	}
	if (of_address_to_resource(np, idx, &res))
		return NULL;
	if (offset > resource_size(&res) || size > resource_size(&res) - offset)
		return NULL;

	return ioremap(res.start + offset, size);
}

static bool aurora_sleep_m5_provider(struct device *dev)
{
	return dev && apple_t6050_sleep_described() &&
	       of_device_is_compatible(dev->of_node, "apple,agx-g17s");
}

static bool aurora_sleep_zero_cells(struct device_node *np)
{
	u32 cells;

	return of_device_is_available(np) &&
	       of_property_count_u32_elems(np, "#power-domain-cells") == 1 &&
	       !of_property_read_u32(np, "#power-domain-cells", &cells) && !cells;
}

static int aurora_sleep_m5_dep(struct device_node *np, struct device_node **out)
{
	struct of_phandle_args args;
	int ret;

	if (of_count_phandle_with_args(np, "power-domains", "#power-domain-cells") != 1)
		return -EINVAL;
	ret = of_parse_phandle_with_args(np, "power-domains", "#power-domain-cells", 0, &args);
	if (ret)
		return ret;
	if (args.args_count || !aurora_sleep_zero_cells(args.np)) {
		of_node_put(args.np);
		return -EINVAL;
	}
	*out = args.np;
	return 0;
}

static int aurora_sleep_m5_report_power(struct device_node *np,
					struct device_node **power)
{
	struct device_node *parent;
	u32 id;
	int ret = -EINVAL;

	if (!of_device_is_compatible(np, "apple,t6050-pmp-v2-report-entry") ||
	    !aurora_sleep_zero_cells(np) ||
	    of_property_count_u32_elems(np, "reg") != 1 ||
	    of_property_read_u32(np, "reg", &id) || id >= 64)
		return -EINVAL;
	parent = of_get_parent(np);
	if (parent && of_device_is_available(parent) &&
	    of_device_is_compatible(parent, "apple,t6050-pmp-v2-report"))
		ret = aurora_sleep_m5_dep(np, power);
	of_node_put(parent);
	return ret;
}

static int aurora_sleep_m5_nodes(struct device *dev, struct device_node **power,
				 struct device_node **request, u32 *offset)
{
	struct device_node *np = NULL, *report = NULL, *parent = NULL;
	struct device_node *explicit = NULL, *dep = NULL;
	struct resource res;
	u32 reg[2];
	int ret;

	*power = *request = NULL;
	ret = aurora_sleep_m5_dep(dev->of_node, &np);
	if (ret)
		return ret;
	if (of_device_is_compatible(np, "apple,t6050-pmp-v2-report-entry")) {
		report = np;
		np = NULL;
		ret = aurora_sleep_m5_report_power(report, &np);
		if (ret)
			goto out;
	}
	ret = -EINVAL;
	if (!of_device_is_compatible(np, "apple,t6050-pmgr-pwrstate") ||
	    !aurora_sleep_zero_cells(np) ||
	    of_property_count_u32_elems(np, "reg") != 2 ||
	    of_property_read_u32_array(np, "reg", reg, 2) ||
	    reg[1] != sizeof(u32) || (reg[0] & 3))
		goto out;
	parent = of_get_parent(np);
	if (!parent || !of_device_is_available(parent) ||
	    !of_device_is_compatible(parent, "apple,t6050-pmgr") ||
	    !of_device_is_compatible(parent, "syscon") ||
	    of_address_to_resource(parent, 0, &res) || !(res.flags & IORESOURCE_MEM) ||
	    res.end < res.start || resource_size(&res) < sizeof(u32) ||
	    reg[0] > resource_size(&res) - sizeof(u32))
		goto out;
	if (of_property_present(dev->of_node, "apple,pmp-report-entry")) {
		if (of_property_count_u32_elems(dev->of_node, "apple,pmp-report-entry") != 1)
			goto out;
		explicit = of_parse_phandle(dev->of_node, "apple,pmp-report-entry", 0);
		if (!explicit || (report && explicit != report))
			goto out;
		ret = aurora_sleep_m5_report_power(explicit, &dep);
		if (ret)
			goto out;
		ret = -EINVAL;
		if (dep != np)
			goto out;
		if (!report)
			report = of_node_get(explicit);
	}
	*offset = reg[0];
	*power = np;
	*request = report;
	np = report = NULL;
	ret = 0;
out:
	of_node_put(np);
	of_node_put(report);
	of_node_put(parent);
	of_node_put(explicit);
	of_node_put(dep);
	return ret;
}

static struct device_node *aurora_sleep_ps_node(struct device *dev)
{
	struct device_node *np, *next;

	np = of_parse_phandle(dev->of_node, "power-domains", 0);
	if (np && of_device_is_compatible(np, "apple,t6000-pmp-v2-report-entry")) {
		next = of_parse_phandle(np, "power-domains", 0);
		of_node_put(np);
		np = next;
	}
	return np;
}

static int aurora_sleep_ps(struct device *dev, struct regmap **regmap, u32 *offset)
{
	struct device_node *np;
	int ret;

	if (aurora_sleep_m5_provider(dev)) {
		struct device_node *request, *parent;

		ret = aurora_sleep_m5_nodes(dev, &np, &request, offset);
		if (ret)
			return ret;
		of_node_put(request);
		parent = of_get_parent(np);
		*regmap = parent ? syscon_node_to_regmap(parent) : ERR_PTR(-EINVAL);
		ret = PTR_ERR_OR_ZERO(*regmap);
		of_node_put(parent);
		of_node_put(np);
		return ret;
	}
	np = aurora_sleep_ps_node(dev);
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

	val &= ~(PS_AUTO_ENABLE | PS_AUTO | PS_BUSY | PS_FLAGS | PS_ACTUAL | PS_TARGET);
	if (!of_property_read_u32(dev->of_node, "apple,sleep-ps-min", &ps_min))
		val = (val & ~PS_MIN) | FIELD_PREP(PS_MIN, ps_min & 0xf);
	if (!of_property_read_u32(dev->of_node, "apple,sleep-ps-auto", &ps_auto))
		return val | FIELD_PREP(PS_AUTO, ps_auto) | FIELD_PREP(PS_TARGET, PS_ACTIVE);
	return val | (saved & PS_AUTO) | FIELD_PREP(PS_TARGET, PS_ACTIVE);
}

static void aurora_g16_fabric_release(void *data)
{
	struct device *dev = data;

	mutex_lock(&aurora_g16_fabric_lock);
	if (aurora_g16_fabric.dev == dev) {
		aurora_g16_fabric.dev = NULL;
		aurora_g16_fabric.io = NULL;
		aurora_g16_fabric.snap.valid = false;
	}
	mutex_unlock(&aurora_g16_fabric_lock);
}

void aurora_g16_fabric_capture(struct device *dev)
{
	struct device_node *np;
	struct resource res;
	void __iomem *ps = NULL;
	void __iomem *io;
	u32 offset, val;
	int sgx_idx;

	if (!dev || !dev->of_node)
		return;

	mutex_lock(&aurora_g16_fabric_lock);
	if (aurora_g16_fabric.snap.valid && aurora_g16_fabric.dev == dev)
		goto out_unlock;

	np = aurora_sleep_ps_node(dev);
	if (np && !of_property_read_u32(np, "reg", &offset) && np->parent)
		ps = aurora_sleep_map(np->parent, NULL, 0, offset, 4);
	of_node_put(np);
	if (!ps)
		goto out_unlock;

	val = readl(ps);
	if (FIELD_GET(PS_ACTUAL, val) != PS_ACTIVE) {
		dev_warn(dev, "AGX fabric snapshot skipped: ps_gfx not active (%#x)\n", val);
		iounmap(ps);
		goto out_unlock;
	}
	iounmap(ps);

	sgx_idx = of_property_match_string(dev->of_node, "reg-names", "sgx");
	if (sgx_idx < 0 || of_address_to_resource(dev->of_node, sgx_idx, &res))
		goto out_unlock;
	if (SGX_AGX_FABRIC > resource_size(&res) ||
	    SGX_AGX_FABRIC_SIZE > resource_size(&res) - SGX_AGX_FABRIC)
		goto out_unlock;

	io = devm_ioremap(dev, res.start + SGX_AGX_FABRIC, SGX_AGX_FABRIC_SIZE);
	if (!io)
		goto out_unlock;
	if (devm_add_action(dev, aurora_g16_fabric_release, dev)) {
		devm_iounmap(dev, io);
		goto out_unlock;
	}

	aurora_g16_fabric.dev = dev;
	aurora_g16_fabric.io = io;
	aurora_fabric_capture_buf(&aurora_g16_fabric.snap, io);
	dev_info(dev, "AGX fabric tunables snapshotted (%zu words)\n",
		 ARRAY_SIZE(aurora_g16_fabric_offs));

out_unlock:
	mutex_unlock(&aurora_g16_fabric_lock);
}

static void aurora_g16_fabric_restore(struct device *dev)
{
	unsigned int restored;

	mutex_lock(&aurora_g16_fabric_lock);
	if (!aurora_g16_fabric.snap.valid || aurora_g16_fabric.dev != dev || !aurora_g16_fabric.io)
		goto out_unlock;

	restored = aurora_fabric_restore_buf(&aurora_g16_fabric.snap, aurora_g16_fabric.io);
	if (restored)
		dev_info(dev, "AGX fabric tunables restored (%u/%zu words)\n",
			 restored, ARRAY_SIZE(aurora_g16_fabric_offs));

out_unlock:
	mutex_unlock(&aurora_g16_fabric_lock);
}

/* =========================================================================
 * Part 3: Deep-sleep commit-stop, power transitions, and warm RTKit helpers
 * ========================================================================= */

int aurora_sleep_pmp_request(struct device *dev, bool enable)
{
#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	struct device_node *np = NULL;
	int ret;

	if (!dev || !dev->of_node)
		return 0;

	if (aurora_sleep_m5_provider(dev)) {
		struct device_node *power;
		u32 offset;

		ret = aurora_sleep_m5_nodes(dev, &power, &np, &offset);
		if (ret)
			return ret;
		of_node_put(power);
	} else {
		np = of_parse_phandle(dev->of_node, "apple,pmp-report-entry", 0);
	}
	if (!np)
		return 0;
	ret = apple_pmp_report_entry_request(np, enable);
	of_node_put(np);
	return ret;
#else
	return 0;
#endif
}

int aurora_sleep_power_auto_off(struct device *dev, u32 *saved_out)
{
	struct regmap *regmap;
	u32 offset, val;
	int ret;

	ret = aurora_sleep_ps(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;
	if (saved_out)
		*saved_out = val;
	return regmap_write(regmap, offset, val & ~(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS));
}

/*
 * genpd holds ps_gfx on across deep sleep so it does not re-enable a parent
 * TVM gate cleared by firmware sleep (e.g. apple,t8132-gfx-tvm on M4/J713).
 * Re-enable bit 0 before raising ps_gfx whenever the GFX domain's parent DT
 * node carries that compatible (ported from drm/asahi g16/glue.c).
 */
static int aurora_sleep_tvm_enable(struct device *dev)
{
	struct device_node *gfx, *tvm;
	void __iomem *reg;
	u32 val;
	int ret = 0;

	if (!dev || !dev->of_node)
		return 0;
	gfx = of_parse_phandle(dev->of_node, "power-domains", 0);
	if (!gfx)
		return 0;
	tvm = of_parse_phandle(gfx, "power-domains", 0);
	of_node_put(gfx);
	if (!tvm)
		return 0;
	if (!of_device_is_compatible(tvm, "apple,t8132-gfx-tvm")) {
		of_node_put(tvm);
		return 0;
	}
	reg = of_iomap(tvm, 0);
	of_node_put(tvm);
	if (!reg)
		return -ENOMEM;
	val = readl(reg);
	dev_dbg(dev, "GFX TVM gate after sleep: %#x\n", val);
	if (!(val & BIT(0))) {
		writel(val | BIT(0), reg);
		ret = readl_poll_timeout(reg, val, val & BIT(0), 1, 1000);
	}
	iounmap(reg);
	return ret;
}

int aurora_sleep_power_raise(struct device *dev, u32 saved)
{
	struct regmap *regmap;
	u32 offset, val, cur;
	int ret;

	ret = aurora_sleep_tvm_enable(dev);
	if (ret)
		return ret;
	ret = aurora_sleep_ps(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;

	regmap_write(regmap, offset, aurora_sleep_ps_on(dev, val, saved));
	ret = regmap_read_poll_timeout(regmap, offset, cur,
				       FIELD_GET(PS_ACTUAL, cur) == PS_ACTIVE,
				       PS_POLL_US, PS_TIMEOUT_US);
	if (!ret)
		aurora_g16_fabric_restore(dev);
	return ret;
}

int aurora_sleep_power_auto_on(struct device *dev, u32 saved)
{
	struct regmap *regmap;
	u32 offset, val;
	int ret;

	ret = aurora_sleep_ps(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;

	return regmap_write(regmap, offset,
			    aurora_sleep_ps_on(dev, val, saved) | (saved & PS_AUTO_ENABLE));
}

int aurora_sleep_power_lower(struct device *dev)
{
	struct regmap *regmap;
	u32 offset, val, cur;
	int ret;

	ret = aurora_sleep_ps(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;

	regmap_write(regmap, offset,
		     (val & ~(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS | PS_TARGET)) | PS_FLAGS);
	return regmap_read_poll_timeout(regmap, offset, cur,
					!FIELD_GET(PS_ACTUAL, cur) && !(cur & PS_BUSY),
					PS_POLL_US, PS_TIMEOUT_US);
}

struct aurora_sleep_commit {
	struct device *dev;
	unsigned int count;
	struct apple_rtkit *rtk[2];
	struct apple_mbox *mbox[2];
	void __iomem *cpu[2];
	void __iomem *gating;
	void __iomem *bridge;
	void __iomem *ps;
	struct device_node *request;
	bool ran;
	bool request_owned;
	bool quiet;
	bool auto_disabled;
	u32 saved;
	u32 lowered;
	int idle[2];
	unsigned int idle_us[2];
	int request_ret;
	int lower_ret;
};

static void aurora_sleep_commit_free(struct aurora_sleep_commit *c)
{
	if (!c)
		return;
	if (c->auto_disabled && !c->ran && c->ps) {
		u32 val = readl(c->ps);

		writel(aurora_sleep_ps_on(c->dev, val, c->saved) |
		       (c->saved & PS_AUTO_ENABLE), c->ps);
	}
	if (c->request) {
#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
		if (c->request_owned)
			apple_pmp_report_entry_commit_owned(c->request, false);
#endif
		of_node_put(c->request);
	}
	if (!c->mbox[0] && c->cpu[0])
		iounmap(c->cpu[0]);
	if (c->ps)
		iounmap(c->ps);
	if (c->bridge)
		iounmap(c->bridge);
	if (c->gating)
		iounmap(c->gating);
	kfree(c);
}

static int aurora_sleep_commit_stop_cb(void *data)
{
	struct aurora_sleep_commit *c = data;
	unsigned int i;
	u32 val;

	c->ran = true;
	apple_sleep_note_sub(1);

	if (c->quiet) {
		c->saved = readl(c->ps);
#if IS_ENABLED(CONFIG_APPLE_RTKIT)
		c->idle[0] = apple_rtkit_sleep_idle_polled(c->rtk[0], NULL, &c->idle_us[0]);
		apple_rtkit_mailbox_recv_off(c->rtk[0]);
#endif
#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
		c->request_ret = c->request ?
			apple_pmp_report_entry_withdraw_polled(c->request) : 0;
#endif
		c->lowered = readl(c->ps);
		return (c->idle[0] ? 1 : 0) | (c->request_ret ? 2 : 0);
	}

	apple_sleep_note_sub(2);
	/* Ensure ps_gfx is actively powered before touching ASC/mailbox MMIO with IRQs off:
	 * under hardware auto-PM, polling a gated-off mailbox stalls the fabric into WD2. */
	val = readl(c->ps);
	if (!c->auto_disabled)
		c->saved = val;
	if (FIELD_GET(PS_ACTUAL, val) != PS_ACTIVE) {
		u32 cur;
		int rret;

		writel(aurora_sleep_ps_on(c->dev, val, val), c->ps);
		rret = readl_poll_timeout_atomic(c->ps, cur,
						 FIELD_GET(PS_ACTUAL, cur) == PS_ACTIVE,
						 10, PS_TIMEOUT_US);
		if (rret) {
			c->idle[0] = rret;
			goto lower;
		}
	}
#if IS_ENABLED(CONFIG_APPLE_RTKIT)
	for (i = 0; i < c->count; i++)
		c->idle[i] = apple_rtkit_sleep_idle_polled(c->rtk[i], c->cpu[i], &c->idle_us[i]);
#endif
	apple_sleep_note_sub(3);
	for (i = 0; i < c->count; i++) {
#if IS_ENABLED(CONFIG_APPLE_RTKIT)
		apple_rtkit_mailbox_recv_off(c->rtk[i]);
#endif
		if (c->mbox[i]) {
#if IS_ENABLED(CONFIG_APPLE_MAILBOX)
			apple_mbox_ascwrap_v6_stop_cpu_atomic(c->mbox[i]);
#endif
		} else if (c->cpu[i]) {
			writel(readl(c->cpu[i]) & ~ASC_CPU_CONTROL_RUN, c->cpu[i]);
		}
		if (!i && c->bridge && c->gating)
			writel(readl(c->gating) | SGX_GATING_HOLD, c->gating);
	}
	apple_sleep_note_sub(4);
#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	c->request_ret = c->request ? apple_pmp_report_entry_withdraw_polled(c->request) : 0;
#endif
	apple_sleep_note_sub(5);

	val = readl(c->ps);
	writel(val & ~(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS), c->ps);
	if (c->bridge) {
		for (i = 0; i < SGX_BRIDGE_WORDS; i++)
			writel(readl(c->bridge + 4 * i) & ~SGX_BRIDGE_ENABLE,
			       c->bridge + 4 * i);
	}
	apple_sleep_note_sub(6);

lower:
	val = readl(c->ps);
	writel((val & ~(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS | PS_TARGET)) | PS_FLAGS, c->ps);
	c->lower_ret = readl_poll_timeout_atomic(c->ps, c->lowered,
						 !FIELD_GET(PS_ACTUAL, c->lowered) &&
						 !(c->lowered & PS_BUSY),
						 10, PS_TIMEOUT_US);
	return 0;
}

static int aurora_sleep_prepare_ps_and_reg(struct aurora_sleep_commit *c, bool prepare_auto)
{
	struct device *dev = c->dev;
	struct device_node *np;
	u32 offset;
	int ret = -ENODEV;

	if (aurora_sleep_m5_provider(dev)) {
		struct device_node *parent;

		ret = aurora_sleep_m5_nodes(dev, &np, &c->request, &offset);
		if (ret)
			return ret;
		parent = of_get_parent(np);
		if (parent)
			c->ps = aurora_sleep_map(parent, NULL, 0, offset, 4);
		of_node_put(parent);
		of_node_put(np);
	} else {
		np = aurora_sleep_ps_node(dev);
		if (!np)
			return -ENODEV;
		if (!of_property_read_u32(np, "reg", &offset) && np->parent)
			c->ps = aurora_sleep_map(np->parent, NULL, 0, offset, 4);
		of_node_put(np);
		c->request = of_parse_phandle(dev->of_node, "apple,pmp-report-entry", 0);
	}
	if (!c->ps)
		return -ENODEV;

	if (prepare_auto && !aurora_sleep_m5_provider(dev) &&
	    of_property_present(dev->of_node, "apple,sleep-ps-min")) {
		u32 val = readl(c->ps), cur;

		c->saved = val;
		if ((val & PS_AUTO_ENABLE) || FIELD_GET(PS_ACTUAL, val) != PS_ACTIVE) {
			writel(aurora_sleep_ps_on(dev, val, val), c->ps);
			ret = readl_poll_timeout(c->ps, cur,
						 FIELD_GET(PS_ACTUAL, cur) == PS_ACTIVE &&
						 !(cur & PS_BUSY),
						 PS_POLL_US, PS_TIMEOUT_US);
			if (ret) {
				if (val & PS_AUTO_ENABLE)
					writel(aurora_sleep_ps_on(dev, cur, val) | PS_AUTO_ENABLE,
					       c->ps);
				return ret;
			}
			c->auto_disabled = true;
		}
	}

#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	if (c->request) {
		ret = apple_pmp_report_entry_commit_owned(c->request, true);
		if (!ret)
			c->request_owned = true;
		else if (aurora_sleep_m5_provider(dev))
			return ret;
	}
#endif

	ret = apple_sleep_coproc_register_first(dev, aurora_sleep_commit_stop_cb, c);
	if (ret)
		return ret;
	apple_sleep_coproc_set_ready(dev, true);
	return 0;
}

void *aurora_sleep_commit_prepare_classic(struct device *dev,
					  struct apple_rtkit *rtk, bool quiet)
{
	struct aurora_sleep_commit *c;
	int ret;

	if (!dev || !rtk)
		return NULL;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return NULL;
	c->dev = dev;
	c->count = 1;
	c->rtk[0] = rtk;
	c->quiet = quiet;
	c->cpu[0] = aurora_sleep_map(dev->of_node, "asc", 0, ASC_CPU_CONTROL, 8);
	if (!c->cpu[0] && !quiet) {
		aurora_sleep_commit_free(c);
		return NULL;
	}

	ret = aurora_sleep_prepare_ps_and_reg(c, false);
	if (ret) {
		aurora_sleep_commit_free(c);
		return NULL;
	}
	return c;
}

void *aurora_sleep_commit_prepare_sksm(struct device *dev,
				       struct apple_rtkit *rtk_pri,
				       struct apple_rtkit *rtk_sec,
				       struct apple_mbox *mbox_pri,
				       struct apple_mbox *mbox_sec,
				       bool bridge)
{
	struct aurora_sleep_commit *c;
	int ret;

	if (!dev || !rtk_pri)
		return NULL;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return NULL;
	c->dev = dev;
	c->rtk[0] = rtk_pri;
	c->mbox[0] = mbox_pri;
	c->count = 1;
	if (rtk_sec) {
		c->rtk[1] = rtk_sec;
		c->mbox[1] = mbox_sec;
		c->count = 2;
	}
	c->gating = aurora_sleep_map(dev->of_node, "sgx", 0, SGX_GATING, 4);
	if (bridge)
		c->bridge = aurora_sleep_map(dev->of_node, "sgx", 0, SGX_BRIDGE,
					     4 * SGX_BRIDGE_WORDS);
	if (!c->gating || (bridge && !c->bridge)) {
		aurora_sleep_commit_free(c);
		return NULL;
	}

	ret = aurora_sleep_prepare_ps_and_reg(c, true);
	if (ret) {
		aurora_sleep_commit_free(c);
		return NULL;
	}
	return c;
}

bool aurora_sleep_commit_finish(void *commit, u32 *saved_out)
{
	struct aurora_sleep_commit *c = commit;
	bool ran;

	if (!c)
		return false;

	apple_sleep_coproc_set_ready(c->dev, false);
	apple_sleep_coproc_unregister(c->dev);
	ran = c->ran;
	if (saved_out)
		*saved_out = c->saved;
	aurora_sleep_commit_free(c);
	return ran;
}

int aurora_sleep_rtkit_warm_restart(struct apple_rtkit *rtk)
{
#if IS_ENABLED(CONFIG_APPLE_RTKIT)
	return rtk ? apple_rtkit_warm_restart(rtk) : -EINVAL;
#else
	return -EOPNOTSUPP;
#endif
}

void aurora_sleep_rtkit_resume_rx(struct apple_rtkit *rtk)
{
#if IS_ENABLED(CONFIG_APPLE_RTKIT)
	if (rtk)
		apple_rtkit_resume_rx(rtk);
#endif
}

/* KUnit selftest for AGX fabric snapshot & write-on-diff restore (#6040). */
int aurora_sleep_fabric_selftest(void)
{
	struct aurora_g16_fabric_snapshot snap;
	u8 *buf;
	void __iomem *io;
	size_t i;
	unsigned int restored;

	buf = kzalloc(SGX_AGX_FABRIC_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	io = (__force void __iomem *)buf;

	/* Seed distinct boot-programmed values at every tracked fabric offset. */
	for (i = 0; i < ARRAY_SIZE(aurora_g16_fabric_offs); i++) {
		u16 off = aurora_g16_fabric_offs[i];

		writel(0xa5000000u | (u32)off, io + off);
	}

	/* Verify global control (+0x000) is last in table. */
	if (aurora_g16_fabric_offs[ARRAY_SIZE(aurora_g16_fabric_offs) - 1] != 0x000) {
		kfree(buf);
		return -1;
	}

	/* Exercise the real capture and write-on-diff restore helpers. */
	memset(&snap, 0, sizeof(snap));
	aurora_fabric_capture_buf(&snap, io);
	if (!snap.valid) {
		kfree(buf);
		return -4;
	}

	/* Simulate hardware reset on 3 registers including +0x600 and +0x000. */
	writel(0, io + 0x200);
	writel(0, io + 0x600);
	writel(0, io + 0x000);

	restored = aurora_fabric_restore_buf(&snap, io);
	if (restored != 3) {
		kfree(buf);
		return -2;
	}
	/* Second restore is a no-op (write-on-diff). */
	if (aurora_fabric_restore_buf(&snap, io) != 0) {
		kfree(buf);
		return -5;
	}
	for (i = 0; i < ARRAY_SIZE(aurora_g16_fabric_offs); i++) {
		u16 off = aurora_g16_fabric_offs[i];

		if (readl(io + off) != (0xa5000000u | (u32)off)) {
			kfree(buf);
			return -3;
		}
	}

	kfree(buf);
	return 0;
}
