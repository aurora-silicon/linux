// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Apple T8140 memory cache controller: system level cache allocation
 *
 * The boot firmware enables and powers the cache ways of every plane but
 * leaves allocation disabled, so the cache holds no data. This driver allows
 * allocation once the devices that took over DMA from the bootloader are
 * bound, and disables allocation and flushes the cache again on shutdown.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/apple/mcc.h>
#include <linux/suspend.h>

#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
#include <kunit/static_stub.h>
#endif

#define MCC_ALLOC_DISABLE	0x82c
#define MCC_CACHE_WAYS		0x2800
#define MCC_CACHE_WAYS_ENABLED	GENMASK(4, 0)
#define MCC_CACHE_POWER		0x2804
#define MCC_CACHE_WAYS_POWERED	GENMASK(30, 24)
#define MCC_CACHE_TAGS_POWERED	GENMASK(14, 8)
#define MCC_CACHE_FLUSH		0x2844
#define MCC_CACHE_FLUSH_BUSY	BIT(0)

/*
 * T8103 MCC broadcast, SLC plane ways, and per-channel DCS low-power controls.
 * Boot firmware leaves DCS_CTL_PWR_GATE clear on all eight channels, keeping
 * the ps_dcs0..7 PMGR domains permanently active at idle. Each of the four SLC
 * planes exposes its active way count control at +0x1c00 and powered data/tag
 * way counts in +0x1c04 bits [14:10] and [9:5].
 */
#define T8103_MCC_BCAST_LP	0x004
#define T8103_MCC_BCAST_LP_EN	(BIT(29) | BIT(28))
#define T8103_MCC_NPLANES	4
#define T8103_MCC_PLANE_STRIDE	0x40000
#define T8103_MCC_WAYS		0x1c00
#define T8103_MCC_WAYS_STATUS	0x1c04
#define T8103_MCC_WAYS_DATA	GENMASK(14, 10)
#define T8103_MCC_WAYS_TAG	GENMASK(9, 5)
#define T8103_MCC_PLANE_LEN	(T8103_MCC_WAYS_STATUS + sizeof(u32))
#define T8103_DCS_NCHAN		8
#define T8103_DCS_STRIDE	0x40000
#define T8103_DCS_CTL		0x00c
#define T8103_DCS_CTL_CLK_GATE	BIT(8)
#define T8103_DCS_CTL_PWR_GATE	BIT(12)
#define T8103_DCS_CTL_LP	(T8103_DCS_CTL_PWR_GATE | T8103_DCS_CTL_CLK_GATE)

/*
 * Per-channel DCS_CTL dynamic power gating (T8132 at +0x20, T8142 at +0x24).
 * Boot firmware enables dynamic clock gating (BIT(8)) but leaves dynamic
 * power gating (BIT(12)) clear on populated channels, keeping DCS0..7
 * powered on across idle and suspend-to-idle.
 */
#define MCC_MAX_DCS_CH		32
#define MCC_DCS_CTL_PWR_GATE	BIT(12)

/*
 * T6041 PMGR power-state words guarding per-channel DCS_CTL accesses.
 * Fused-off channels on 24-channel binned parts read zero for both target
 * and actual state; dynamically clock- or power-gated channels fault with an
 * SError if DCS_CTL is accessed while inactive.
 */
#define MCC_MAX_PMGR_BANKS	8
#define MCC_PMGR_RESET		BIT(31)
#define MCC_PMGR_AUTO_ENABLE	BIT(28)
#define MCC_PMGR_AUTO_STATE	GENMASK(27, 24)
#define MCC_PMGR_PS_RESET	BIT(12)
#define MCC_PMGR_BUSY		BIT(11)
#define MCC_PMGR_DEV_DISABLE	BIT(10)
#define MCC_PMGR_PS_ACTUAL	GENMASK(7, 4)
#define MCC_PMGR_PS_TARGET	GENMASK(3, 0)
#define MCC_PMGR_PS_ACTIVE	0xf
#define MCC_PMGR_UNSAFE_FLAGS	(MCC_PMGR_RESET | MCC_PMGR_PS_RESET | \
				 MCC_PMGR_BUSY | MCC_PMGR_DEV_DISABLE)

/*
 * T600x AMCC apertures hold four DCS blocks each, 2 MiB apart starting at
 * +0x200000 (16 channels on T6000, 32 per die on T6001/T6002). Firmware
 * enables clock gating (BIT(8)) in DCS_CTL (+0x10) but leaves power gating
 * (BIT(12)) clear.
 */
#define T6000_DCS_PER_AMCC	4
#define T6000_DCS_BLOCK(k)	((resource_size_t)((k) + 1) * SZ_2M)
#define T6000_DCS_BLOCK_LEN	0x20
#define T6000_DCS_CTL		0x10
#define T6000_AMCC_MIN_SIZE	\
	(T6000_DCS_BLOCK(T6000_DCS_PER_AMCC - 1) + T6000_DCS_BLOCK_LEN)

/* T6050: eight AMCCs of four planes on each die, 64 planes on two dies. */
#define MCC_MAX_PLANES		64
#define MCC_FLUSH_TIMEOUT_US	100000

/* What sets an SoC's cache controller apart. */
struct apple_mcc_hw {
	/* T8122, T8132, T6030, T6031: the enabled cache is retained until a drain qualifies. */
	bool retained;
	/* Retained: the cache planes behind each multicast aperture, 0x40000 apart. */
	unsigned int amcc_planes;
	/* Retained: expected +0x1c04 status (masked with 0x3ff0) when a plane is powered on. */
	u32 slc_status_on;
	/* A deep sleep also turns the ways off, and the wake puts the boot's way count back. */
	bool ways_off;
	/* T8103: DCS dynamic clock and power gating, plus optional s2idle SLC power-off. */
	bool dcs_lp;
	/* T600x: no cache control here; per-channel DCS_CTL power gating inside AMCC regs. */
	bool dcs_amcc_pg;
	/* T8132, T8142, T6041: enable per-channel DCS_CTL dynamic power gating from DT windows. */
	bool dcs_pg;
	/* T6041: require PMGR domain guards before mapping or accessing DCS_CTL windows. */
	bool dcs_pg_pmgr;
	/* T8103, T8132: flush and power off the SLC planes across suspend-to-idle. */
	bool s2idle_slc_off;
};

static const struct apple_mcc_hw apple_mcc_t8103_hw = {
	.dcs_lp = true,
	.s2idle_slc_off = true,
};
static const struct apple_mcc_hw apple_mcc_t6000_hw = { .dcs_amcc_pg = true };
static const struct apple_mcc_hw apple_mcc_t8122_hw = {
	.retained = true,
	.amcc_planes = 2,
	.slc_status_on = 0x2100,
};

/* T6030: two AMCCs of three planes each (the ADT's plane-count-per-amcc). */
static const struct apple_mcc_hw apple_mcc_t6030_hw = {
	.retained = true,
	.amcc_planes = 3,
	.slc_status_on = 0x2100,
};

/*
 * T6031: eight AMCCs of four 12-way planes each (48 MiB SLC); +0x1c04 encodes
 * data and tag ways in bits [13:9] and [8:4] ((12 << 9) | (12 << 4) = 0x18c0).
 */
static const struct apple_mcc_hw apple_mcc_t6031_hw = {
	.retained = true,
	.amcc_planes = 4,
	.slc_status_on = 0x18c0,
};

static const struct apple_mcc_hw apple_mcc_t8132_hw = {
	.retained = true,
	.amcc_planes = 2,
	.slc_status_on = 0x2100,
	.dcs_pg = true,
	.s2idle_slc_off = true,
};
static const struct apple_mcc_hw apple_mcc_t8140_hw = { };
/* T8152 has no skip-mcc-off-to-s2r: the ways go off for a deep sleep. */
static const struct apple_mcc_hw apple_mcc_ways_off_hw = { .ways_off = true };
/* T8142: ways go off for deep sleep; optional dcs-ctl child carries per-channel DCS_CTL words. */
static const struct apple_mcc_hw apple_mcc_t8142_hw = {
	.ways_off = true,
	.dcs_pg = true,
};

/* T6041: ways go off for deep sleep; optional DCS child carries PMGR-guarded channels. */
static const struct apple_mcc_hw apple_mcc_t6041_hw = {
	.ways_off = true,
	.dcs_pg = true,
	.dcs_pg_pmgr = true,
};

struct apple_mcc {
	struct device *dev;
	void __iomem *planes[MCC_MAX_PLANES];
	unsigned int nr_planes;
	void __iomem *bcast;
	void __iomem *dcs;
	resource_size_t dcs_stride;
	u32 bcast_lp_saved;
	u32 dcs_ctl_saved[T8103_DCS_NCHAN];
	bool dcs_lp;
	bool dcs_amcc_pg;
	void __iomem *dcs_ctl[MCC_MAX_DCS_CH];
	void __iomem *dcs_ps[MCC_MAX_DCS_CH];
	void __iomem *amcc_ps[MCC_MAX_DCS_CH];
	u32 dcs_ctl_boot[MCC_MAX_DCS_CH];
	unsigned int nr_dcs_ctl;
	bool dcs_pg_pmgr;
	bool dcs_pg_active;
	bool dcs_pg_sleep_restored;
	bool enabled;
	bool retained;
	unsigned int amcc_planes;
	u32 slc_status_on;
	bool s2idle_slc_off;
	/*
	 * T8142 and T6041: a deep sleep also turns the cache's ways off, where no
	 * skip-mcc-off-to-s2r is set, and the wake puts the boot's way count back.
	 */
	bool ways_off;
	u32 ways;
	/* Turned off for a sleep, to be turned back on after it. */
	bool sleep_disabled;
	bool s2idle_disabled;
	/* Turned off for good by removal or a boot DMA detach. */
	bool turned_off;
	struct apple_mcc_boot_dma_consumer boot_dma;
};

static void apple_mcc_writel(struct apple_mcc *mcc, unsigned int plane,
			     u32 value, u32 offset)
{
#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_writel, mcc, plane, value, offset);
#endif
	writel(value, mcc->planes[plane] + offset);
}

static u32 apple_mcc_dcs_ctl_readl(struct apple_mcc *mcc, unsigned int ch)
{
#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_dcs_ctl_readl, mcc, ch);
#endif
	return readl(mcc->dcs_ctl[ch]);
}

static void apple_mcc_dcs_ctl_writel(struct apple_mcc *mcc, unsigned int ch,
				     u32 value)
{
#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_dcs_ctl_writel, mcc, ch, value);
#endif
	writel(value, mcc->dcs_ctl[ch]);
}

static u32 apple_mcc_pmgr_readl(struct apple_mcc *mcc, void __iomem *reg)
{
#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_pmgr_readl, mcc, reg);
#endif
	return readl(reg);
}

static bool apple_mcc_pmgr_ps_populated(u32 val)
{
	return !!(val & (MCC_PMGR_PS_TARGET | MCC_PMGR_PS_ACTUAL));
}

/*
 * Runtime PMGR guard for T6041 DCS_CTL accesses: populated ps_amcc* (from
 * iBoot) and ps_dcs_* (with AUTO_ENABLE armed by apple_pmgr_ps_auto_init,
 * preserving iBoot's AUTO_STATE=0xf) run with AUTO_STATE=0xf, keeping
 * hardware auto-PM pinned at active (0xf). Reject any channel whose PMGR
 * domain is in reset, busy, disabled, not active, or armed with
 * AUTO_STATE < 0xf.
 */
static bool apple_mcc_pmgr_ps_active(u32 val)
{
	if (val & MCC_PMGR_UNSAFE_FLAGS)
		return false;
	if (FIELD_GET(MCC_PMGR_PS_TARGET, val) != MCC_PMGR_PS_ACTIVE ||
	    FIELD_GET(MCC_PMGR_PS_ACTUAL, val) != MCC_PMGR_PS_ACTIVE)
		return false;
	if ((val & MCC_PMGR_AUTO_ENABLE) &&
	    FIELD_GET(MCC_PMGR_AUTO_STATE, val) != MCC_PMGR_PS_ACTIVE)
		return false;
	return true;
}

static bool apple_mcc_dcs_ch_accessible(struct apple_mcc *mcc, unsigned int ch)
{
	if (!mcc->amcc_ps[ch] || !mcc->dcs_ps[ch])
		return false;
	return apple_mcc_pmgr_ps_active(apple_mcc_pmgr_readl(mcc, mcc->amcc_ps[ch])) &&
	       apple_mcc_pmgr_ps_active(apple_mcc_pmgr_readl(mcc, mcc->dcs_ps[ch]));
}

static unsigned int apple_mcc_dcs_pg_enable(struct apple_mcc *mcc, bool save)
{
	unsigned int ch, enabled = 0, skipped = 0;
	bool wrote = false;

	if (!mcc->nr_dcs_ctl)
		return 0;

	for (ch = 0; ch < mcc->nr_dcs_ctl; ch++) {
		u32 val;

		if (mcc->dcs_pg_pmgr && !apple_mcc_dcs_ch_accessible(mcc, ch)) {
			skipped++;
			continue;
		}

		val = apple_mcc_dcs_ctl_readl(mcc, ch);
		if (save && !mcc->dcs_pg_pmgr)
			mcc->dcs_ctl_boot[ch] = val;
		if (!(val & MCC_DCS_CTL_PWR_GATE)) {
			apple_mcc_dcs_ctl_writel(mcc, ch,
						 val | MCC_DCS_CTL_PWR_GATE);
			wrote = true;
		}
		enabled++;
	}
	if (wrote) {
		/* Ensure per-channel power-gating writes complete before returning. */
		wmb();
	}
	if (enabled)
		mcc->dcs_pg_active = true;
	if (skipped && mcc->dev)
		dev_warn(mcc->dev,
			 "skipped %u inactive DCS channel%s while enabling power gating\n",
			 skipped, skipped == 1 ? "" : "s");
	return enabled;
}

static void apple_mcc_dcs_pg_restore(struct apple_mcc *mcc)
{
	unsigned int ch;

	if (!mcc->dcs_pg_active)
		return;

	/*
	 * On T6041, leave DCS_CTL untouched on teardown (unbind, boot-DMA
	 * detach, or shutdown) while PMP is running and BIT(12) is armed:
	 * clearing/re-arming PMGR AUTO_ENABLE with PMP active freezes the SoC,
	 * and polling PMGR before touching DCS_CTL still leaves a TOCTOU
	 * SError window against PMP or hardware auto-PM gating a channel at
	 * idle. Reboot/poweroff resets the block, t6041-sleep preserves BIT(12)
	 * across S2R while memory domains are manual-active, and a rebind or
	 * kexec'd kernel observes BIT(12) already set.
	 */
	if (mcc->dcs_pg_pmgr) {
		mcc->dcs_pg_active = false;
		return;
	}

	for (ch = 0; ch < mcc->nr_dcs_ctl; ch++) {
		u32 cur = apple_mcc_dcs_ctl_readl(mcc, ch);
		u32 next = (cur & ~MCC_DCS_CTL_PWR_GATE) |
			   (mcc->dcs_ctl_boot[ch] & MCC_DCS_CTL_PWR_GATE);

		if (next != cur)
			apple_mcc_dcs_ctl_writel(mcc, ch, next);
	}
	/* Ensure restored DCS_CTL bits complete before sleep or teardown. */
	wmb();
	mcc->dcs_pg_active = false;
}

/* Plane @p of a retained cache, counting the planes of every multicast aperture in turn. */
static void __iomem *apple_mcc_retained_plane(struct apple_mcc *mcc, unsigned int p)
{
	return mcc->planes[p / mcc->amcc_planes] + (p % mcc->amcc_planes) * 0x40000;
}

/*
 * As traced on macOS: both multicast apertures to 0, then each plane's status counts down to 0
 * while it writes back. Nothing allocates from here on, so whatever runs after this goes straight
 * to memory. A write-back that doesn't finish refuses the sleep, as the data would be lost.
 */
static int apple_mcc_disable_t8132(struct apple_mcc *mcc)
{
	u32 first, status;
	ktime_t start;
	unsigned int a, p;

#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_disable_t8132, mcc);
#endif
	start = ktime_get();
	first = readl(mcc->planes[0] + 0x1c04);
	for (a = 0; a < mcc->nr_planes; a++)
		writel(0, mcc->planes[a] + 0x1c1c00);
	/* Complete the multicast requests before observing per-plane status. */
	mb();
	for (p = 0; p < mcc->nr_planes * mcc->amcc_planes; p++) {
		void __iomem *plane = apple_mcc_retained_plane(mcc, p);

		if (readl_poll_timeout_atomic(plane + 0x1c04, status, !status, 10,
					      MCC_FLUSH_TIMEOUT_US)) {
			dev_err(mcc->dev, "plane %u write-back timed out: status %#x\n", p, status);
			return -ETIMEDOUT;
		}
	}
	dev_dbg(mcc->dev, "cache written back in %lld us, status was %#x\n",
		 ktime_us_delta(ktime_get(), start), first);
	return 0;
}

/*
 * T8132 powers the whole cache through two multicast apertures: 1 turns it on,
 * and 0 writes it back and turns it off, see apple_mcc_disable_t8132().
 */
static int apple_mcc_enable_t8132(struct apple_mcc *mcc)
{
	u32 control, status;
	bool off = true, on = true;
	unsigned int a, p;
	int ret;

#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_enable_t8132, mcc);
#endif
	for (p = 0; p < mcc->nr_planes * mcc->amcc_planes; p++) {
		void __iomem *plane = apple_mcc_retained_plane(mcc, p);

		control = readl(plane + 0x1c00);
		status = readl(plane + 0x1c04);
		off &= !control && !status;
		on &= control == 1 && (status & 0x3ff0) == mcc->slc_status_on;
	}
	if (on)
		return 0;
	if (!off)
		return -EBUSY;
	for (a = 0; a < mcc->nr_planes; a++)
		writel(1, mcc->planes[a] + 0x1c1c00);
	/* Complete the multicast requests before observing per-plane status. */
	mb();
	for (p = 0; p < mcc->nr_planes * mcc->amcc_planes; p++) {
		void __iomem *plane = apple_mcc_retained_plane(mcc, p);

		ret = readl_poll_timeout(plane + 0x1c04, status,
					 (status & 0x3ff0) == mcc->slc_status_on,
					 100, 10000);
		if (ret) {
			/* Not confirmed on: off again, so that no sleep finds it allocating. */
			apple_mcc_disable_t8132(mcc);
			return ret;
		}
	}
	return 0;
}

/* An enabled boot framebuffer that names @supplier as its display hardware. */
static bool apple_mcc_scans_boot_framebuffer(struct device_node *supplier)
{
	struct device_node *fb, *display;

	for_each_compatible_node(fb, NULL, "simple-framebuffer") {
		if (!of_device_is_available(fb))
			continue;
		display = of_parse_phandle(fb, "display", 0);
		of_node_put(display);
		if (display && display == supplier) {
			of_node_put(fb);
			return true;
		}
	}
	return false;
}

static int apple_mcc_wait_boot_dma(struct device *dev)
{
	struct of_phandle_iterator it;
	int ret;

	/* A detached node's suppliers can no longer be confirmed. */
	if (of_node_check_flag(dev->of_node, OF_DETACHED))
		return -ENODEV;

	of_for_each_phandle(&it, ret, dev->of_node, "apple,boot-dma-devices", NULL, 0) {
		struct platform_device *pdev;
		bool bound;

		/*
		 * An empty entry names no device. A phandle that resolves to
		 * no node is a device tree error that a retry cannot fix, and
		 * leaves its boot DMA unconfirmed: keep allocation off.
		 */
		if (!it.node) {
			if (!it.phandle)
				continue;
			return dev_err_probe(dev, -EINVAL,
					     "boot DMA supplier phandle %#x does not resolve\n",
					     it.phandle);
		}
		if (of_node_check_flag(it.node, OF_DETACHED)) {
			of_node_put(it.node);
			return -ENODEV;
		}

		/*
		 * A display controller scanning out the boot framebuffer keeps
		 * that DMA running whether or not its node is enabled or bound,
		 * until its driver reports a displayed swap of its own.
		 */
		if (apple_mcc_scans_boot_framebuffer(it.node)) {
			ret = apple_mcc_boot_scanout_ready(dev, it.node);
			if (ret) {
				ret = dev_err_probe(dev, ret,
						    "waiting for %pOF to retire boot scanout\n",
						    it.node);
				of_node_put(it.node);
				return ret;
			}
		}

		pdev = of_find_device_by_node(it.node);
		bound = pdev && device_is_bound(&pdev->dev);

		if (pdev)
			put_device(&pdev->dev);
		/* A disabled DT node can still have DMA left running. */
		if (!bound) {
			ret = dev_err_probe(dev, -EPROBE_DEFER, "waiting for %pOF to bind\n",
					    it.node);
			of_node_put(it.node);
			return ret;
		}
	}

	return ret == -ENOENT ? 0 : ret;
}

/* Under apple_mcc_boot_dma_lock(): the last check before allocation is enabled. */
static bool apple_mcc_boot_dma_detached(struct device *dev)
{
	struct of_phandle_iterator it;
	int ret;

	if (of_node_check_flag(dev->of_node, OF_DETACHED))
		return true;
	of_for_each_phandle(&it, ret, dev->of_node, "apple,boot-dma-devices", NULL, 0) {
		/* The first walk resolved it: a node that went is detached. */
		if (!it.node) {
			if (it.phandle)
				return true;
			continue;
		}
		if (of_node_check_flag(it.node, OF_DETACHED)) {
			of_node_put(it.node);
			return true;
		}
	}
	return false;
}

static bool apple_mcc_plane_ready(struct apple_mcc *mcc, unsigned int plane)
{
	void __iomem *regs = mcc->planes[plane];
	u32 ways = FIELD_GET(MCC_CACHE_WAYS_ENABLED, readl(regs + MCC_CACHE_WAYS));
	u32 powered = FIELD_GET(MCC_CACHE_WAYS_POWERED, readl(regs + MCC_CACHE_POWER));
	u32 flush = readl(regs + MCC_CACHE_FLUSH);

	if (ways && powered == ways && !(flush & MCC_CACHE_FLUSH_BUSY))
		return true;

	dev_warn(mcc->dev, "plane %u not ready: %u ways enabled, %u powered, flush %#x\n",
		 plane, ways, powered, flush);
	return false;
}

/* Stop allocating on the first @count planes, then write back and invalidate them. */
static int apple_mcc_disable_planes(struct apple_mcc *mcc, unsigned int count)
{
	unsigned int i;
	int ret = 0;
	u32 val;

	for (i = 0; i < count; i++) {
		apple_mcc_writel(mcc, i, 1, MCC_ALLOC_DISABLE);
		apple_mcc_writel(mcc, i, 1, MCC_CACHE_FLUSH);
	}

	for (i = 0; i < count; i++) {
		if (readl_poll_timeout_atomic(mcc->planes[i] + MCC_CACHE_FLUSH, val,
					      !(val & MCC_CACHE_FLUSH_BUSY), 10,
					      MCC_FLUSH_TIMEOUT_US)) {
			dev_err(mcc->dev, "plane %u flush timed out\n", i);
			ret = -ETIMEDOUT;
		}
	}

	return ret;
}

static bool apple_mcc_ways_match(struct apple_mcc *mcc, u32 ways)
{
	unsigned int i;

	for (i = 0; i < mcc->nr_planes; i++) {
		if (FIELD_GET(MCC_CACHE_WAYS_ENABLED,
			      readl(mcc->planes[i] + MCC_CACHE_WAYS)) != ways)
			return false;
	}

	return true;
}

/*
 * AppleT8142MCC's mccEnableCacheMode and aura's cold-boot enable: every plane's way count,
 * then each plane's data and tag ways (0x2804 [30:24] and [14:8]) waited for until both
 * read it. macOS waits without a limit.
 */
static int apple_mcc_set_ways(struct apple_mcc *mcc, u32 ways)
{
	unsigned int i;
	u32 val;
	int ret;

	for (i = 0; i < mcc->nr_planes; i++)
		apple_mcc_writel(mcc, i, ways, MCC_CACHE_WAYS);

	for (i = 0; i < mcc->nr_planes; i++) {
		ret = readl_poll_timeout_atomic(mcc->planes[i] + MCC_CACHE_POWER, val,
						FIELD_GET(MCC_CACHE_WAYS_POWERED, val) == ways &&
						FIELD_GET(MCC_CACHE_TAGS_POWERED, val) == ways,
						10, MCC_FLUSH_TIMEOUT_US);
		if (ret) {
			dev_err(mcc->dev, "plane %u ways did not reach %u: %#x\n", i, ways, val);
			return ret;
		}
	}

	return 0;
}

static int apple_mcc_enable(struct apple_mcc *mcc)
{
	unsigned int i;

	for (i = 0; i < mcc->nr_planes; i++)
		if (!apple_mcc_plane_ready(mcc, i))
			return -EBUSY;

	for (i = 0; i < mcc->nr_planes; i++) {
		apple_mcc_writel(mcc, i, 0, MCC_ALLOC_DISABLE);
		if (readl(mcc->planes[i] + MCC_ALLOC_DISABLE)) {
			dev_err(mcc->dev, "plane %u did not enable allocation\n", i);
			/*
			 * The driver will not bind, so nothing disables these
			 * planes on shutdown: disable the ones enabled so far,
			 * and this one, whose state is unknown, now.
			 */
			apple_mcc_disable_planes(mcc, i + 1);
			return -EIO;
		}
	}

	return 0;
}

static int apple_mcc_quiesce(struct apple_mcc *mcc)
{
	int ret;

	if (!mcc->enabled || mcc->retained)
		return 0;

	ret = apple_mcc_disable_planes(mcc, mcc->nr_planes);
	if (ret)
		return ret;
	mcc->enabled = false;
	return 0;
}

/* Turn allocation off for good: removal, or a boot DMA node detached. */
static void apple_mcc_turn_off(struct apple_mcc *mcc)
{
	/*
	 * On T6041 (dcs_pg_pmgr), skip live-PMP DCS_CTL restore on removal or
	 * boot-DMA detach just as shutdown does, and clear tracking state.
	 */
	if (mcc->dcs_pg_pmgr)
		mcc->dcs_pg_active = false;
	else
		apple_mcc_dcs_pg_restore(mcc);
	mcc->dcs_pg_sleep_restored = false;
	/* Without this driver nothing writes T8132's cache back before a deep sleep. */
	if (mcc->retained) {
		if (mcc->sleep_disabled || mcc->s2idle_disabled)
			mcc->turned_off = true;
		else if (!mcc->turned_off && !apple_mcc_disable_t8132(mcc))
			mcc->turned_off = true;
		mcc->enabled = false;
		return;
	}
	/* Off for good, even if the write-back timed out. */
	apple_mcc_quiesce(mcc);
	mcc->enabled = false;
}

/*
 * The detach notifier, under the boot DMA lock. Only the disable and its
 * write-back: marked not enabled, nothing later writes this cache back.
 */
static void apple_mcc_boot_dma_lost(struct apple_mcc_boot_dma_consumer *consumer)
{
	struct apple_mcc *mcc = container_of(consumer, struct apple_mcc, boot_dma);

	dev_warn(mcc->dev, "boot DMA node detached: system level cache allocation off\n");
	apple_mcc_turn_off(mcc);
	/* Nor does a wake turn it back on. */
	mcc->s2idle_disabled = false;
	mcc->sleep_disabled = false;
}

static u32 apple_mcc_t8103_plane_readl(struct apple_mcc *mcc,
				       unsigned int plane, u32 offset)
{
#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_t8103_plane_readl, mcc, plane, offset);
#endif
	return readl(mcc->planes[plane] + offset);
}

static void apple_mcc_t8103_plane_writel(struct apple_mcc *mcc,
					 unsigned int plane, u32 value,
					 u32 offset)
{
#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_t8103_plane_writel, mcc, plane, value, offset);
#endif
	writel(value, mcc->planes[plane] + offset);
}

static int apple_mcc_t8103_slc_set_ways(struct apple_mcc *mcc, u32 ways)
{
	unsigned int p;
	int ret = 0;

	for (p = 0; p < mcc->nr_planes; p++)
		apple_mcc_t8103_plane_writel(mcc, p, ways, T8103_MCC_WAYS);
	/* Complete per-plane way updates before polling status registers. */
	mb();

	for (p = 0; p < mcc->nr_planes; p++) {
		u32 status;
		int err;

		err = read_poll_timeout_atomic(apple_mcc_t8103_plane_readl, status,
					       FIELD_GET(T8103_MCC_WAYS_DATA, status) == ways &&
					       FIELD_GET(T8103_MCC_WAYS_TAG, status) == ways,
					       10, MCC_FLUSH_TIMEOUT_US, false,
					       mcc, p, T8103_MCC_WAYS_STATUS);
		if (err) {
			dev_err(mcc->dev,
				"plane %u SLC ways did not reach %u: status %#x\n",
				p, ways, status);
			if (!ret)
				ret = err;
		}
	}

	return ret;
}

/*
 * Flush and power off all four T8103 SLC planes across suspend-to-idle by
 * verifying each plane's +0x1c00 control register matches its active +0x1c04
 * data and tag way counts, writing 0 to each plane's +0x1c00 register directly
 * (avoiding the global broadcast switch while PMP remains running in s2idle),
 * and waiting for data and tag way counts in +0x1c04 to reach 0. On timeout,
 * restore the saved way count before refusing s2idle so no plane is left
 * powered off.
 */
static int apple_mcc_t8103_slc_off(struct apple_mcc *mcc)
{
	ktime_t start;
	unsigned int p;
	u32 ways = 0;
	int ret;

#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_t8103_slc_off, mcc);
#endif
	if (!mcc->nr_planes)
		return 0;

	for (p = 0; p < mcc->nr_planes; p++) {
		u32 ctrl = apple_mcc_t8103_plane_readl(mcc, p, T8103_MCC_WAYS);
		u32 status = apple_mcc_t8103_plane_readl(mcc, p, T8103_MCC_WAYS_STATUS);
		u32 data = FIELD_GET(T8103_MCC_WAYS_DATA, status);
		u32 tag = FIELD_GET(T8103_MCC_WAYS_TAG, status);

		if (!data || ctrl != data || data != tag || (p && data != ways)) {
			dev_warn_ratelimited(mcc->dev,
					     "skipping s2idle SLC power-off: plane %u ctrl %#x status %#x\n",
					     p, ctrl, status);
			return 0;
		}
		ways = data;
	}

	start = ktime_get();
	ret = apple_mcc_t8103_slc_set_ways(mcc, 0);
	if (ret) {
		if (apple_mcc_t8103_slc_set_ways(mcc, ways))
			dev_err(mcc->dev,
				"failed to restore T8103 SLC ways (%u) after s2idle timeout\n",
				ways);
		return ret;
	}

	mcc->ways = ways;
	mcc->s2idle_disabled = true;
	dev_dbg(mcc->dev, "T8103 SLC %u ways powered off across %u planes in %lld us\n",
		ways, mcc->nr_planes, ktime_us_delta(ktime_get(), start));
	return 0;
}

static int apple_mcc_t8103_slc_on(struct apple_mcc *mcc)
{
	ktime_t start;
	int ret;

#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_t8103_slc_on, mcc);
#endif
	if (!mcc->nr_planes || !mcc->ways)
		return 0;

	start = ktime_get();
	ret = apple_mcc_t8103_slc_set_ways(mcc, mcc->ways);
	if (ret)
		return ret;

	dev_dbg(mcc->dev, "T8103 SLC %u ways restored across %u planes in %lld us\n",
		mcc->ways, mcc->nr_planes, ktime_us_delta(ktime_get(), start));
	return 0;
}

static void apple_mcc_t8103_enable_lp(struct apple_mcc *mcc, bool save)
{
	unsigned int ch;
	u32 val;

	val = readl(mcc->bcast + T8103_MCC_BCAST_LP);
	if (save)
		mcc->bcast_lp_saved = val;
	if ((val & T8103_MCC_BCAST_LP_EN) != T8103_MCC_BCAST_LP_EN)
		writel(val | T8103_MCC_BCAST_LP_EN, mcc->bcast + T8103_MCC_BCAST_LP);

	for (ch = 0; ch < T8103_DCS_NCHAN; ch++) {
		void __iomem *reg = mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL;

		val = readl(reg);
		if (save)
			mcc->dcs_ctl_saved[ch] = val;
		if ((val & T8103_DCS_CTL_LP) != T8103_DCS_CTL_LP)
			writel(val | T8103_DCS_CTL_LP, reg);
	}
	/* Ensure broadcast and per-channel low-power writes complete before returning. */
	wmb();
}

static void apple_mcc_t8103_restore_lp(struct apple_mcc *mcc)
{
	unsigned int ch;
	u32 cur, next;

	for (ch = 0; ch < T8103_DCS_NCHAN; ch++) {
		void __iomem *reg = mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL;

		cur = readl(reg);
		next = (cur & ~T8103_DCS_CTL_LP) |
		       (mcc->dcs_ctl_saved[ch] & T8103_DCS_CTL_LP);
		if (next != cur)
			writel(next, reg);
	}
	cur = readl(mcc->bcast + T8103_MCC_BCAST_LP);
	next = (cur & ~T8103_MCC_BCAST_LP_EN) |
	       (mcc->bcast_lp_saved & T8103_MCC_BCAST_LP_EN);
	if (next != cur)
		writel(next, mcc->bcast + T8103_MCC_BCAST_LP);
	/* Ensure restored DCS and broadcast control writes complete before unbind/shutdown. */
	wmb();
}

static void apple_mcc_iounmap(void *base)
{
	iounmap((void __force __iomem *)base);
}

static void __iomem *apple_mcc_ioremap_np(struct device *dev,
					  resource_size_t base,
					  resource_size_t size)
{
	void __iomem *reg;

#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_ioremap_np, dev, base, size);
#endif
	reg = ioremap_np(base, size);
	if (!reg)
		return NULL;
	if (devm_add_action_or_reset(dev, apple_mcc_iounmap,
				     (void __force *)reg))
		return NULL;

	return reg;
}

static int apple_mcc_probe_dcs_amcc_pg(struct platform_device *pdev,
				       struct apple_mcc *mcc)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	unsigned int amcc, blk, ch = 0;

	/* Map and validate every channel before touching any hardware register. */
	for (amcc = 0; (res = platform_get_resource(pdev, IORESOURCE_MEM, amcc)); amcc++) {
		if (MCC_MAX_DCS_CH - ch < T6000_DCS_PER_AMCC)
			return dev_err_probe(dev, -EINVAL,
					     "more than %u DCS channels\n",
					     MCC_MAX_DCS_CH);
		if (resource_size(res) < T6000_AMCC_MIN_SIZE)
			return dev_err_probe(dev, -EINVAL,
					     "AMCC%u aperture %pR too small\n",
					     amcc, res);

		for (blk = 0; blk < T6000_DCS_PER_AMCC; blk++) {
			resource_size_t base = res->start + T6000_DCS_BLOCK(blk);
			void __iomem *reg;

			/* Leave surrounding AMCC error/sleep ranges unrequested. */
			reg = apple_mcc_ioremap_np(dev, base, T6000_DCS_BLOCK_LEN);
			if (!reg)
				return dev_err_probe(dev, -ENOMEM,
						     "cannot map AMCC%u DCS%u\n",
						     amcc, blk);

			mcc->dcs_ctl[ch++] = reg + T6000_DCS_CTL;
		}
	}
	if (!ch)
		return dev_err_probe(dev, -EINVAL, "no AMCC memory apertures\n");

	mcc->nr_dcs_ctl = ch;
	mcc->dcs_amcc_pg = true;
	platform_set_drvdata(pdev, mcc);
	apple_mcc_dcs_pg_enable(mcc, true);
	dev_info(dev, "DCS dynamic power gating enabled on %u channels\n", ch);
	return 0;
}

static int apple_mcc_t8103_map_planes(struct platform_device *pdev,
				      const struct apple_mcc_hw *hw,
				      struct apple_mcc *mcc)
{
	struct device *dev = &pdev->dev;
	struct resource *planes_res;
	resource_size_t min_planes_size;
	unsigned int p;

	if (!hw->s2idle_slc_off)
		return 0;

	planes_res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	min_planes_size = (resource_size_t)(T8103_MCC_NPLANES - 1) * T8103_MCC_PLANE_STRIDE +
			  T8103_MCC_PLANE_LEN;
	if (!planes_res || resource_size(planes_res) < min_planes_size) {
		dev_dbg(dev, "MCC plane aperture unavailable; leaving SLC powered in s2idle\n");
		return 0;
	}

	for (p = 0; p < T8103_MCC_NPLANES; p++) {
		resource_size_t base = planes_res->start +
				       (resource_size_t)p * T8103_MCC_PLANE_STRIDE;

		/*
		 * Map each plane non-posted (posted writes to T8103 MCC
		 * registers raise SError) without claiming surrounding ranges
		 * shared with PMP, error-handler, and sleep.
		 */
		mcc->planes[p] = apple_mcc_ioremap_np(dev, base, T8103_MCC_PLANE_LEN);
		if (!mcc->planes[p])
			return dev_err_probe(dev, -ENOMEM,
					     "cannot map MCC plane %u\n", p);
	}

	mcc->nr_planes = T8103_MCC_NPLANES;
	mcc->s2idle_slc_off = true;
	return 0;
}

static int apple_mcc_probe_t8103(struct platform_device *pdev,
				 const struct apple_mcc_hw *hw,
				 struct apple_mcc *mcc)
{
	struct device *dev = &pdev->dev;
	struct resource *bcast_res, *dcs_res;
	resource_size_t min_dcs_size;
	int ret;

	bcast_res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	dcs_res = platform_get_resource(pdev, IORESOURCE_MEM, 2);
	min_dcs_size = (resource_size_t)(T8103_DCS_NCHAN - 1) * T8103_DCS_STRIDE +
		       T8103_DCS_CTL + sizeof(u32);
	if (!bcast_res || resource_size(bcast_res) < T8103_MCC_BCAST_LP + sizeof(u32))
		return dev_err_probe(dev, -EINVAL, "MCC broadcast aperture too small\n");
	if (!dcs_res || resource_size(dcs_res) < min_dcs_size)
		return dev_err_probe(dev, -EINVAL, "DCS channel aperture too small\n");

	mcc->bcast = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(mcc->bcast))
		return PTR_ERR(mcc->bcast);
	mcc->dcs = devm_platform_ioremap_resource(pdev, 2);
	if (IS_ERR(mcc->dcs))
		return PTR_ERR(mcc->dcs);

	ret = apple_mcc_t8103_map_planes(pdev, hw, mcc);
	if (ret)
		return ret;

	mcc->dcs_stride = T8103_DCS_STRIDE;
	mcc->dcs_lp = true;
	platform_set_drvdata(pdev, mcc);
	apple_mcc_t8103_enable_lp(mcc, true);
	dev_info(dev, "DCS dynamic clock and power gating enabled on %u channels\n",
		 T8103_DCS_NCHAN);
	if (mcc->s2idle_slc_off)
		dev_info(dev, "s2idle SLC power-off enabled on %u planes\n", mcc->nr_planes);
	return 0;
}

struct apple_mcc_pmgr_bank {
	struct device_node *np;
	void __iomem *base;
	resource_size_t size;
};

struct apple_mcc_ps_resolver {
	struct device *dev;
	struct apple_mcc_pmgr_bank banks[MCC_MAX_PMGR_BANKS];
	unsigned int nbanks;
};

static void apple_mcc_ps_resolver_cleanup(struct apple_mcc_ps_resolver *r)
{
	unsigned int i;

	for (i = 0; i < r->nbanks; i++) {
		if (r->banks[i].base)
			iounmap(r->banks[i].base);
		of_node_put(r->banks[i].np);
	}
}

static int apple_mcc_ps_resolver_commit(struct apple_mcc_ps_resolver *r)
{
	unsigned int i;
	int ret;

	for (i = 0; i < r->nbanks; i++) {
		void __iomem *base = r->banks[i].base;

		if (!base)
			continue;
		r->banks[i].base = NULL;
		ret = devm_add_action_or_reset(r->dev, apple_mcc_iounmap,
					       (void __force *)base);
		if (ret)
			return ret;
	}
	return 0;
}

static void __iomem *apple_mcc_resolve_ps_node(struct apple_mcc_ps_resolver *r,
					       struct device_node *ps_np)
{
	struct apple_mcc_pmgr_bank *bank = NULL;
	struct device_node *parent;
	unsigned int i;
	u32 off;

	if (of_property_read_u32(ps_np, "reg", &off) || (off & 3)) {
		dev_warn(r->dev, "%pOF: invalid PMGR PS reg offset\n", ps_np);
		return IOMEM_ERR_PTR(-EINVAL);
	}

	parent = of_get_parent(ps_np);
	if (!parent) {
		dev_warn(r->dev, "%pOF: missing PMGR parent node\n", ps_np);
		return IOMEM_ERR_PTR(-EINVAL);
	}

	for (i = 0; i < r->nbanks; i++) {
		if (r->banks[i].np == parent) {
			bank = &r->banks[i];
			break;
		}
	}

	if (!bank) {
		struct resource res;
		void __iomem *base;

		if (r->nbanks >= MCC_MAX_PMGR_BANKS) {
			dev_warn(r->dev, "%pOF: more than %u PMGR banks\n",
				 parent, MCC_MAX_PMGR_BANKS);
			of_node_put(parent);
			return IOMEM_ERR_PTR(-ENOSPC);
		}
		if (of_address_to_resource(parent, 0, &res) ||
		    resource_size(&res) < sizeof(u32)) {
			dev_warn(r->dev, "%pOF: invalid PMGR parent aperture\n",
				 parent);
			of_node_put(parent);
			return IOMEM_ERR_PTR(-EINVAL);
		}
		base = ioremap_np(res.start, resource_size(&res));
		if (!base) {
			dev_warn(r->dev, "%pOF: cannot map PMGR bank %pR\n",
				 parent, &res);
			of_node_put(parent);
			return IOMEM_ERR_PTR(-ENOMEM);
		}
		bank = &r->banks[r->nbanks++];
		bank->np = of_node_get(parent);
		bank->base = base;
		bank->size = resource_size(&res);
	}
	of_node_put(parent);

	if (off > bank->size || bank->size - off < sizeof(u32)) {
		dev_warn(r->dev, "%pOF: offset %#x exceeds parent size %pa\n",
			 ps_np, off, &bank->size);
		return IOMEM_ERR_PTR(-EINVAL);
	}

	return bank->base + off;
}

static int apple_mcc_attach_dcs_pmgr(struct device *dev, struct apple_mcc *mcc,
				     const struct resource *regs,
				     void __iomem *const *dcs_ps,
				     void __iomem *const *amcc_ps,
				     unsigned int count)
{
	unsigned int i;

	if (!count)
		return dev_err_probe(dev, -EINVAL, "no DCS register apertures\n");
	if (count > MCC_MAX_DCS_CH - mcc->nr_dcs_ctl)
		return dev_err_probe(dev, -EINVAL, "too many DCS channels\n");

	for (i = 0; i < count; i++) {
		if (resource_size(&regs[i]) < sizeof(u32))
			return dev_err_probe(dev, -EINVAL,
					     "DCS register aperture too small\n");
		if (!dcs_ps[i] || !amcc_ps[i])
			return dev_err_probe(dev, -EINVAL,
					     "missing PMGR domain for DCS channel %u\n", i);
	}

	for (i = 0; i < count; i++) {
		u32 amcc_val = apple_mcc_pmgr_readl(mcc, amcc_ps[i]);
		u32 dcs_val = apple_mcc_pmgr_readl(mcc, dcs_ps[i]);
		void __iomem *reg;

		/* Skip channels fused off on binned parts without touching DCS_CTL. */
		if (!apple_mcc_pmgr_ps_populated(amcc_val) ||
		    !apple_mcc_pmgr_ps_populated(dcs_val))
			continue;

		/* Non-posted without exclusive claim: t6041-sleep maps dcs0..7 too. */
		reg = apple_mcc_ioremap_np(dev, regs[i].start,
					   resource_size(&regs[i]));
		if (!reg) {
			mcc->nr_dcs_ctl = 0;
			return dev_err_probe(dev, -ENOMEM,
					     "cannot map DCS channel %u\n", i);
		}

		mcc->dcs_ctl[mcc->nr_dcs_ctl] = reg;
		mcc->dcs_ps[mcc->nr_dcs_ctl] = dcs_ps[i];
		mcc->amcc_ps[mcc->nr_dcs_ctl] = amcc_ps[i];
		mcc->nr_dcs_ctl++;
	}

	return 0;
}

static int apple_mcc_map_dcs_ctl_pmgr(struct device *dev,
				      struct device_node *child,
				      struct apple_mcc *mcc)
{
	struct apple_mcc_ps_resolver r = { .dev = dev };
	struct resource *regs = NULL;
	void __iomem **dcs_ps = NULL;
	void __iomem **amcc_ps = NULL;
	struct resource res;
	void *grp;
	unsigned int nr_regs = 0, i;
	int nr_dcs_ps, nr_amcc_ps, ret;

	while (!of_address_to_resource(child, nr_regs, &res)) {
		if (nr_regs == MCC_MAX_DCS_CH)
			return dev_err_probe(dev, -EINVAL, "too many DCS channels\n");
		nr_regs++;
	}
	if (!nr_regs)
		return dev_err_probe(dev, -EINVAL,
				     "no DCS register apertures in %pOFn\n", child);

	nr_dcs_ps = of_count_phandle_with_args(child, "apple,dcs-domains", NULL);
	nr_amcc_ps = of_count_phandle_with_args(child, "apple,amcc-domains", NULL);
	if (nr_dcs_ps < 0 || nr_amcc_ps < 0 ||
	    (unsigned int)nr_dcs_ps != nr_regs ||
	    (unsigned int)nr_amcc_ps != nr_regs)
		return dev_err_probe(dev, -EINVAL,
				     "DCS PMGR domain count mismatch (%d/%d vs %u)\n",
				     nr_dcs_ps, nr_amcc_ps, nr_regs);

	grp = devres_open_group(dev, NULL, GFP_KERNEL);
	if (!grp)
		return -ENOMEM;

	regs = kcalloc(nr_regs, sizeof(*regs), GFP_KERNEL);
	dcs_ps = kcalloc(nr_regs, sizeof(*dcs_ps), GFP_KERNEL);
	amcc_ps = kcalloc(nr_regs, sizeof(*amcc_ps), GFP_KERNEL);
	if (!regs || !dcs_ps || !amcc_ps) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < nr_regs; i++) {
		struct device_node *ps_np;
		void __iomem *ps;

		ret = of_address_to_resource(child, i, &regs[i]);
		if (ret)
			goto out;

		ps_np = of_parse_phandle(child, "apple,dcs-domains", i);
		if (!ps_np) {
			ret = dev_err_probe(dev, -EINVAL,
					    "apple,dcs-domains[%u]: unresolved phandle\n", i);
			goto out;
		}
		ps = apple_mcc_resolve_ps_node(&r, ps_np);
		of_node_put(ps_np);
		if (IS_ERR(ps)) {
			ret = PTR_ERR(ps);
			goto out;
		}
		dcs_ps[i] = ps;

		ps_np = of_parse_phandle(child, "apple,amcc-domains", i);
		if (!ps_np) {
			ret = dev_err_probe(dev, -EINVAL,
					    "apple,amcc-domains[%u]: unresolved phandle\n", i);
			goto out;
		}
		ps = apple_mcc_resolve_ps_node(&r, ps_np);
		of_node_put(ps_np);
		if (IS_ERR(ps)) {
			ret = PTR_ERR(ps);
			goto out;
		}
		amcc_ps[i] = ps;
	}

	ret = apple_mcc_attach_dcs_pmgr(dev, mcc, regs, dcs_ps, amcc_ps, nr_regs);
	if (!ret && mcc->nr_dcs_ctl)
		ret = apple_mcc_ps_resolver_commit(&r);
out:
	if (ret) {
		mcc->nr_dcs_ctl = 0;
		devres_release_group(dev, grp);
	} else {
		devres_remove_group(dev, grp);
	}
	kfree(amcc_ps);
	kfree(dcs_ps);
	kfree(regs);
	apple_mcc_ps_resolver_cleanup(&r);
	return ret;
}

static int apple_mcc_map_dcs_ctl(struct device *dev,
				 const struct apple_mcc_hw *hw,
				 struct apple_mcc *mcc)
{
	bool seen_dcs_ctl = false;

	for_each_available_child_of_node_scoped(dev->of_node, child) {
		bool is_dcs_ctl = of_node_name_eq(child, "dcs-ctl");
		struct resource res;
		unsigned int idx;
		int ret;

		if (hw->dcs_pg_pmgr) {
			if (!is_dcs_ctl)
				continue;
			if (seen_dcs_ctl) {
				dev_warn(dev, "ignoring extra DCS child node %pOFn\n",
					 child);
				continue;
			}
			seen_dcs_ctl = true;
			ret = apple_mcc_map_dcs_ctl_pmgr(dev, child, mcc);
			if (ret) {
				dev_warn(dev, "skipping DCS dynamic power gating: %d\n",
					 ret);
				mcc->nr_dcs_ctl = 0;
			}
			continue;
		}

		if (!is_dcs_ctl && !of_node_name_eq(child, "dcs"))
			continue;
		if (!hw->dcs_pg) {
			if (is_dcs_ctl)
				continue;
			return dev_err_probe(dev, -EINVAL,
					     "unexpected DCS child node %pOFn\n", child);
		}

		for (idx = 0; !of_address_to_resource(child, idx, &res); idx++) {
			void __iomem *reg;

			if (mcc->nr_dcs_ctl == MCC_MAX_DCS_CH)
				return dev_err_probe(dev, -EINVAL,
						     "too many DCS channels\n");
			if (resource_size(&res) < sizeof(u32))
				return dev_err_probe(dev, -EINVAL,
						     "DCS register aperture too small\n");
			if (is_dcs_ctl) {
				reg = apple_mcc_ioremap_np(dev, res.start,
							   resource_size(&res));
				if (!reg)
					return dev_err_probe(dev, -ENOMEM,
							     "cannot map DCS channel %u\n",
							     mcc->nr_dcs_ctl);
			} else {
				reg = devm_ioremap_resource(dev, &res);
				if (IS_ERR(reg))
					return PTR_ERR(reg);
			}
			mcc->dcs_ctl[mcc->nr_dcs_ctl++] = reg;
		}
		if (!idx)
			return dev_err_probe(dev, -EINVAL,
					     "no DCS register apertures in %pOFn\n", child);
	}

	return 0;
}

static int apple_mcc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct apple_mcc_hw *hw;
	struct apple_mcc *mcc;
	unsigned int dcs_pg_enabled = 0;
	int ret;

	mcc = devm_kzalloc(dev, sizeof(*mcc), GFP_KERNEL);
	if (!mcc)
		return -ENOMEM;

	hw = of_device_get_match_data(dev);
	if (!hw)
		return -ENODEV;

	mcc->dev = dev;
	if (hw->dcs_lp)
		return apple_mcc_probe_t8103(pdev, hw, mcc);
	if (hw->dcs_amcc_pg)
		return apple_mcc_probe_dcs_amcc_pg(pdev, mcc);

	INIT_LIST_HEAD(&mcc->boot_dma.link);
	mcc->boot_dma.dev = dev;
	mcc->boot_dma.lost = apple_mcc_boot_dma_lost;
	mcc->retained = hw->retained;
	mcc->amcc_planes = hw->amcc_planes;
	mcc->slc_status_on = hw->slc_status_on;
	mcc->s2idle_slc_off = hw->s2idle_slc_off;
	mcc->ways_off = hw->ways_off;
	mcc->dcs_pg_pmgr = hw->dcs_pg_pmgr;
	while (platform_get_resource(pdev, IORESOURCE_MEM, mcc->nr_planes)) {
		struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, mcc->nr_planes);

		if (mcc->nr_planes == MCC_MAX_PLANES)
			return dev_err_probe(dev, -EINVAL, "too many planes\n");
		if (resource_size(res) < (mcc->retained ? 0x1c1c04 : 0x4000))
			return dev_err_probe(dev, -EINVAL, "cache register aperture too small\n");
		mcc->planes[mcc->nr_planes] = devm_platform_ioremap_resource(pdev, mcc->nr_planes);
		if (IS_ERR(mcc->planes[mcc->nr_planes]))
			return PTR_ERR(mcc->planes[mcc->nr_planes]);
		mcc->nr_planes++;
	}
	if (!mcc->nr_planes)
		return dev_err_probe(dev, -EINVAL, "no planes\n");

	ret = apple_mcc_map_dcs_ctl(dev, hw, mcc);
	if (ret)
		return ret;

	ret = apple_mcc_wait_boot_dma(dev);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, mcc);

	/*
	 * A node detached after this check is flagged before, and notified
	 * after, the enable below: the notifier finds this controller
	 * registered and turns allocation off again. The lock is held across
	 * the enable, including a failed enable's write-back of the planes it
	 * reached (up to MCC_FLUSH_TIMEOUT_US each), which delays a detach.
	 */
	apple_mcc_boot_dma_lock();
	if (apple_mcc_boot_dma_detached(dev)) {
		apple_mcc_boot_dma_unlock();
		return -ENODEV;
	}
	/* Allocation is only a performance setting: leave a cache that is not ready alone. */
	ret = mcc->retained ? apple_mcc_enable_t8132(mcc) : apple_mcc_enable(mcc);
	if (!ret) {
		mcc->enabled = true;
		dcs_pg_enabled = apple_mcc_dcs_pg_enable(mcc, true);
		apple_mcc_boot_dma_register_locked(&mcc->boot_dma);
	}
	apple_mcc_boot_dma_unlock();
	if (ret == -EBUSY)
		return 0;
	if (ret)
		return ret;

	if (mcc->ways_off)
		mcc->ways = FIELD_GET(MCC_CACHE_WAYS_ENABLED,
				      readl(mcc->planes[0] + MCC_CACHE_WAYS));
	dev_info(dev, "system level cache allocation enabled on %u planes\n", mcc->nr_planes);
	if (dcs_pg_enabled)
		dev_info(dev, "DCS dynamic power gating enabled on %u channels\n",
			 dcs_pg_enabled);
	return 0;
}

static void apple_mcc_remove(struct platform_device *pdev)
{
	struct apple_mcc *mcc = platform_get_drvdata(pdev);

	if (mcc->dcs_amcc_pg) {
		apple_mcc_dcs_pg_restore(mcc);
		return;
	}
	if (mcc->dcs_lp) {
		apple_mcc_t8103_restore_lp(mcc);
		return;
	}
	/* After this, the detach notifier no longer reaches this controller. */
	apple_mcc_boot_dma_unregister(&mcc->boot_dma);
	apple_mcc_turn_off(mcc);
}

static void apple_mcc_shutdown(struct platform_device *pdev)
{
	struct apple_mcc *mcc = platform_get_drvdata(pdev);

	if (!mcc)
		return;
	if (mcc->dcs_amcc_pg) {
		apple_mcc_dcs_pg_restore(mcc);
		return;
	}
	if (mcc->dcs_lp) {
		apple_mcc_t8103_restore_lp(mcc);
		return;
	}
	apple_mcc_boot_dma_lock();
	/*
	 * On T6041, leave DCS_CTL untouched at shutdown while the PMP is still
	 * running: reboot/poweroff resets the block, and a kexec'd kernel only
	 * observes BIT(12) already set.
	 */
	if (mcc->dcs_pg_pmgr)
		mcc->dcs_pg_active = false;
	else
		apple_mcc_dcs_pg_restore(mcc);
	apple_mcc_quiesce(mcc);
	mcc->enabled = false;
	apple_mcc_boot_dma_unlock();
}

/*
 * A deep sleep takes the cache's power with the rest of the SoC: stop allocating and write it
 * back first, as at shutdown, and allocate again after. T8103 and T8132 also flush and power off
 * their SLC planes across suspend-to-idle while keeping DCS dynamic power gating active.
 */
static int apple_mcc_suspend_locked(struct device *dev)
{
	struct apple_mcc *mcc = dev_get_drvdata(dev);
	bool via_fw = pm_suspend_via_firmware();
	bool dcs_was_active;
	bool s2idle_slc;
	int ret;

	if (mcc->dcs_amcc_pg)
		return 0;
	if (mcc->dcs_lp) {
		if (!via_fw && mcc->s2idle_slc_off &&
		    pm_suspend_target_state == PM_SUSPEND_TO_IDLE)
			return apple_mcc_t8103_slc_off(mcc);
		return 0;
	}
	s2idle_slc = !via_fw && mcc->retained && mcc->s2idle_slc_off &&
		     mcc->enabled &&
		     pm_suspend_target_state == PM_SUSPEND_TO_IDLE;
	if (!via_fw && !s2idle_slc)
		return 0;
	dcs_was_active = via_fw && mcc->dcs_pg_active && !mcc->dcs_pg_pmgr;
	/* T8132's cache is written back even if probe left it alone: nothing else does. */
	if (mcc->retained) {
		if (dcs_was_active)
			apple_mcc_dcs_pg_restore(mcc);
		ret = apple_mcc_disable_t8132(mcc);
		if (ret) {
			if (dcs_was_active)
				apple_mcc_dcs_pg_enable(mcc, false);
			return ret;
		}
		mcc->dcs_pg_sleep_restored = dcs_was_active;
		mcc->sleep_disabled = mcc->enabled;
		mcc->s2idle_disabled = s2idle_slc;
		mcc->enabled = false;
		return 0;
	}
	if (dcs_was_active)
		apple_mcc_dcs_pg_restore(mcc);
	if (!mcc->enabled) {
		mcc->dcs_pg_sleep_restored = dcs_was_active;
		return 0;
	}
	ret = apple_mcc_quiesce(mcc);
	if (ret) {
		unsigned int i;

		for (i = 0; i < mcc->nr_planes; i++) {
			if (!(readl(mcc->planes[i] + MCC_CACHE_FLUSH) &
			      MCC_CACHE_FLUSH_BUSY))
				apple_mcc_writel(mcc, i, 0, MCC_ALLOC_DISABLE);
		}
		if (dcs_was_active)
			apple_mcc_dcs_pg_enable(mcc, false);
		return ret;
	}
	mcc->dcs_pg_sleep_restored = dcs_was_active;
	/*
	 * T8142 and T6041 have no skip-mcc-off-to-s2r (T8140's J700 does), so the ways are turned
	 * off before the sleep: way count 0. The flush above (the kext's own cacheFlush) has
	 * written everything back already, so a timeout here loses nothing and only leaves
	 * the ways as they were.
	 *
	 * On T6041, DCS_CTL is left untouched here: during normal runtime ps_amcc* and ps_dcs_*
	 * stay at AUTO_STATE=0xf (active), while t6041-sleep snapshots pre-sleep DCS_CTL after
	 * holding memory domains manual-active and re-arms BIT(12) on wake only once memory
	 * readiness is confirmed and before AUTO_ENABLE is restored. Clearing BIT(12) here would
	 * clobber that snapshot, and touching DCS_CTL in resume_noirq would race with a late wake.
	 */
	if (mcc->ways_off && mcc->ways)
		apple_mcc_set_ways(mcc, 0);
	mcc->sleep_disabled = true;

	return 0;
}

static int apple_mcc_resume_locked(struct device *dev)
{
	struct apple_mcc *mcc = dev_get_drvdata(dev);
	bool was_s2idle = mcc->s2idle_disabled;
	int ret;

	mcc->s2idle_disabled = false;
	if (mcc->dcs_lp) {
		if (was_s2idle) {
			ret = apple_mcc_t8103_slc_on(mcc);
			if (ret)
				dev_warn(dev, "system level cache ways stay off after s2idle: %d\n",
					 ret);
			apple_mcc_t8103_enable_lp(mcc, false);
		} else if (pm_suspend_via_firmware()) {
			apple_mcc_t8103_enable_lp(mcc, false);
		}
		return 0;
	}
	if (mcc->dcs_amcc_pg) {
		/* Re-apply if firmware sleep did not preserve DCS_CTL. */
		if (pm_suspend_via_firmware() && mcc->dcs_pg_active)
			apple_mcc_dcs_pg_enable(mcc, false);
		return 0;
	}
	if (!mcc->sleep_disabled)
		goto restore_dcs;
	mcc->sleep_disabled = false;
	/* The way count the boot set, back (it reads 0 after the power loss, or after the above). */
	if (mcc->ways_off && mcc->ways && !apple_mcc_ways_match(mcc, mcc->ways))
		apple_mcc_set_ways(mcc, mcc->ways);
	/* Only a performance setting: a cache not ready after the wake stays off. */
	ret = mcc->retained ? apple_mcc_enable_t8132(mcc) : apple_mcc_enable(mcc);
	mcc->enabled = !ret;
	if (ret)
		dev_warn(dev, "system level cache allocation stays off after the sleep: %d\n", ret);
restore_dcs:
	if (mcc->dcs_pg_sleep_restored || (was_s2idle && mcc->dcs_pg_active)) {
		mcc->dcs_pg_sleep_restored = false;
		apple_mcc_dcs_pg_enable(mcc, false);
	}

	return 0;
}

/*
 * Serialized with the OF detach notifier, which may turn allocation off
 * and cancel the enable after the wake. Noirq callbacks may sleep, and
 * nothing taken under the lock takes it again.
 */
static int apple_mcc_suspend_noirq(struct device *dev)
{
	int ret;

	apple_mcc_boot_dma_lock();
	ret = apple_mcc_suspend_locked(dev);
	apple_mcc_boot_dma_unlock();
	return ret;
}

static int apple_mcc_resume_noirq(struct device *dev)
{
	int ret;

	apple_mcc_boot_dma_lock();
	ret = apple_mcc_resume_locked(dev);
	apple_mcc_boot_dma_unlock();
	return ret;
}

#ifdef CONFIG_HIBERNATION
static int apple_mcc_restored_cold(void)
{
#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
	KUNIT_STATIC_STUB_REDIRECT(apple_mcc_restored_cold);
#endif
	return pm_hibernate_restored_cold();
}

static int apple_mcc_restore_noirq(struct device *dev)
{
	struct apple_mcc *mcc = dev_get_drvdata(dev);
	int ret;

	if (!apple_mcc_restored_cold())
		return 0;

	apple_mcc_boot_dma_lock();
	if (mcc->dcs_lp) {
		apple_mcc_t8103_enable_lp(mcc, false);
		apple_mcc_boot_dma_unlock();
		return 0;
	}
	if (mcc->enabled) {
		if (mcc->ways_off && mcc->ways && !apple_mcc_ways_match(mcc, mcc->ways))
			apple_mcc_set_ways(mcc, mcc->ways);
		ret = mcc->retained ? apple_mcc_enable_t8132(mcc) : apple_mcc_enable(mcc);
		mcc->enabled = !ret;
		if (ret)
			dev_warn(dev, "system level cache allocation stays off after hibernation: %d\n",
				 ret);
	}
	if (mcc->dcs_pg_active)
		apple_mcc_dcs_pg_enable(mcc, false);
	apple_mcc_boot_dma_unlock();
	return 0;
}
#endif

static const struct dev_pm_ops apple_mcc_pm_ops = {
	.suspend_noirq = pm_sleep_ptr(apple_mcc_suspend_noirq),
	.resume_noirq = pm_sleep_ptr(apple_mcc_resume_noirq),
	.freeze_noirq = pm_sleep_ptr(apple_mcc_suspend_noirq),
	.thaw_noirq = pm_sleep_ptr(apple_mcc_resume_noirq),
	.poweroff_noirq = pm_sleep_ptr(apple_mcc_suspend_noirq),
#ifdef CONFIG_HIBERNATION
	.restore_noirq = apple_mcc_restore_noirq,
#else
	.restore_noirq = pm_sleep_ptr(apple_mcc_resume_noirq),
#endif
};

static const struct of_device_id apple_mcc_of_match[] = {
	{ .compatible = "apple,t8103-mcc", .data = &apple_mcc_t8103_hw },
	{ .compatible = "apple,t6000-mcc", .data = &apple_mcc_t6000_hw },
	{ .compatible = "apple,t8122-mcc", .data = &apple_mcc_t8122_hw },
	{ .compatible = "apple,t6030-mcc", .data = &apple_mcc_t6030_hw },
	{ .compatible = "apple,t6031-mcc", .data = &apple_mcc_t6031_hw },
	{ .compatible = "apple,t8132-mcc", .data = &apple_mcc_t8132_hw },
	{ .compatible = "apple,t8142-mcc", .data = &apple_mcc_t8142_hw },
	{ .compatible = "apple,t8152-mcc", .data = &apple_mcc_ways_off_hw },
	{ .compatible = "apple,t6041-mcc", .data = &apple_mcc_t6041_hw },
	{ .compatible = "apple,t8140-mcc", .data = &apple_mcc_t8140_hw },
	{ .compatible = "apple,t6050-mcc", .data = &apple_mcc_t8140_hw },
	{}
};
MODULE_DEVICE_TABLE(of, apple_mcc_of_match);

static struct platform_driver apple_mcc_driver = {
	.driver = {
		.name = "apple-mcc",
		.of_match_table = apple_mcc_of_match,
		.pm = pm_sleep_ptr(&apple_mcc_pm_ops),
	},
	.probe = apple_mcc_probe,
	.remove = apple_mcc_remove,
	.shutdown = apple_mcc_shutdown,
};
module_platform_driver(apple_mcc_driver);

MODULE_AUTHOR("Ryan Murray <ryan@aurorasilicon.org>");
MODULE_DESCRIPTION("Apple T8140 system level cache allocation");
MODULE_LICENSE("Dual MIT/GPL");

#if IS_ENABLED(CONFIG_APPLE_MCC_KUNIT_TEST)
#include "mcc-test.c"
#endif
