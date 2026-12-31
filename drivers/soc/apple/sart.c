// SPDX-License-Identifier: (GPL-2.0-only OR MIT) AND GPL-2.0-only
/*
 * Apple SART device driver
 * Copyright (C) The Asahi Linux Contributors
 *
 * Apple SART is a simple address filter for some DMA transactions.
 * Regions of physical memory must be added to the SART's allow
 * list before any DMA can target these. Unlike a proper
 * IOMMU no remapping can be done and special support in the
 * consumer driver is required since not all DMA transactions of
 * a single device are subject to SART filtering.
 */

#include <linux/apple_gl2_dma.h>
#include <linux/soc/apple/sart.h>
#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/ratelimit.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/types.h>

#define APPLE_SART_MAX_ENTRIES 16

/* SARTv0 registers */
#define APPLE_SART0_CONFIG(idx)       (0x00 + 4 * (idx))
#define APPLE_SART0_CONFIG_FLAGS      GENMASK(28, 24)
#define APPLE_SART0_CONFIG_SIZE       GENMASK(18, 0)
#define APPLE_SART0_CONFIG_SIZE_SHIFT 12
#define APPLE_SART0_CONFIG_SIZE_MAX   GENMASK(18, 0)

#define APPLE_SART0_PADDR(idx)  (0x40 + 4 * (idx))
#define APPLE_SART0_PADDR_SHIFT 12

#define APPLE_SART0_FLAGS_ALLOW 0xf

/* SARTv2 registers */
#define APPLE_SART2_CONFIG(idx)	      (0x00 + 4 * (idx))
#define APPLE_SART2_CONFIG_FLAGS      GENMASK(31, 24)
#define APPLE_SART2_CONFIG_SIZE	      GENMASK(23, 0)
#define APPLE_SART2_CONFIG_SIZE_SHIFT 12
#define APPLE_SART2_CONFIG_SIZE_MAX   GENMASK(23, 0)

#define APPLE_SART2_PADDR(idx)	(0x40 + 4 * (idx))
#define APPLE_SART2_PADDR_SHIFT 12

#define APPLE_SART2_FLAGS_ALLOW 0xff

/* SARTv3 registers */
#define APPLE_SART3_CONFIG(idx) (0x00 + 4 * (idx))

#define APPLE_SART3_PADDR	0x40
#define APPLE_SART3_PADDR_SHIFT 12

#define APPLE_SART3_SIZE       0x80
#define APPLE_SART3_SIZE_SHIFT 12
#define APPLE_SART3_SIZE_MAX   GENMASK(29, 0)

#define APPLE_SART3_FLAGS_ALLOW 0xff

/* SARTv4 (M5): SARTv3's entries, with the address and size arrays moved up */
#define APPLE_SART4_PADDR 0x60
#define APPLE_SART4_SIZE  0xc0

struct apple_sart_ops {
	void (*get_entry)(struct apple_sart *sart, int index, u8 *flags,
			  phys_addr_t *paddr, size_t *size);
	int (*set_entry)(struct apple_sart *sart, int index, u8 flags,
			 phys_addr_t paddr_shifted, size_t size_shifted);
	/* This is probably a bitfield but the exact meaning of each bit is unknown. */
	unsigned int flags_allow;
	/* SARTv3/v4: where the address and size arrays start */
	unsigned int paddr_reg;
	unsigned int size_reg;
	unsigned int size_shift;
	unsigned int paddr_shift;
	size_t size_max;
	unsigned int gl2_ver_flag;
};

struct apple_sart {
	struct device *dev;
	void __iomem *regs;

	const struct apple_sart_ops *ops;

	/* Protects SART registers, entry bitmaps, and sleep snapshot state */
	spinlock_t lock;
	unsigned long protected_entries;
	unsigned long used_entries;
	/* The registers as they stood before a firmware-driven suspend */
	struct {
		u8 flags;
		phys_addr_t paddr;
		size_t size;
	} saved[APPLE_SART_MAX_ENTRIES];
	bool saved_valid;
	/* saved[] filled by apple_sart_save_now() for this sleep */
	bool saved_early;
	/* ... and not written back yet: apple_sart_restore_early() */
	bool early_pending;
	/* saved[] still holds the last sleep's entries, for apple_sart_replay() */
	bool replay_valid;
	struct ratelimit_state gl2_refuse_rs;
};

static int apple_sart_writel(struct apple_sart *sart, u32 val, u32 off)
{
	int ret = apple_gl2_dma_sart_writel(val, sart->regs + off);

	if (unlikely(ret < 0) && sart->dev && sart->gl2_refuse_rs.interval &&
	    __ratelimit(&sart->gl2_refuse_rs))
		dev_err(sart->dev, "GL2 MMIO write refused: off=%#x val=%#x rc=%d\n",
			off, val, ret);
	return ret;
}

static void sart0_get_entry(struct apple_sart *sart, int index, u8 *flags,
	phys_addr_t *paddr, size_t *size)
{
	u32 cfg = readl(sart->regs + APPLE_SART0_CONFIG(index));
	phys_addr_t paddr_ = readl(sart->regs + APPLE_SART0_PADDR(index));
	size_t size_ = FIELD_GET(APPLE_SART0_CONFIG_SIZE, cfg);

	*flags = FIELD_GET(APPLE_SART0_CONFIG_FLAGS, cfg);
	*size = size_ << APPLE_SART0_CONFIG_SIZE_SHIFT;
	*paddr = paddr_ << APPLE_SART0_PADDR_SHIFT;
}

static int sart0_set_entry(struct apple_sart *sart, int index, u8 flags,
	phys_addr_t paddr_shifted, size_t size_shifted)
{
	u32 cfg;
	int ret;

	cfg = FIELD_PREP(APPLE_SART0_CONFIG_FLAGS, flags);
	cfg |= FIELD_PREP(APPLE_SART0_CONFIG_SIZE, size_shifted);

	if (apple_gl2_dma_sart_active()) {
		ret = apple_sart_writel(sart, 0, APPLE_SART0_CONFIG(index));
		if (ret)
			return ret;
	}
	ret = apple_sart_writel(sart, paddr_shifted, APPLE_SART0_PADDR(index));
	if (ret)
		return ret;
	return apple_sart_writel(sart, cfg, APPLE_SART0_CONFIG(index));
}

static struct apple_sart_ops sart_ops_v0 = {
	.get_entry = sart0_get_entry,
	.set_entry = sart0_set_entry,
	.flags_allow = APPLE_SART0_FLAGS_ALLOW,
	.size_shift = APPLE_SART0_CONFIG_SIZE_SHIFT,
	.paddr_shift = APPLE_SART0_PADDR_SHIFT,
	.size_max = APPLE_SART0_CONFIG_SIZE_MAX,
	.gl2_ver_flag = APPLE_GL2_SART_VER_V0,
};

static void sart2_get_entry(struct apple_sart *sart, int index, u8 *flags,
			    phys_addr_t *paddr, size_t *size)
{
	u32 cfg = readl(sart->regs + APPLE_SART2_CONFIG(index));
	phys_addr_t paddr_ = readl(sart->regs + APPLE_SART2_PADDR(index));
	size_t size_ = FIELD_GET(APPLE_SART2_CONFIG_SIZE, cfg);

	*flags = FIELD_GET(APPLE_SART2_CONFIG_FLAGS, cfg);
	*size = size_ << APPLE_SART2_CONFIG_SIZE_SHIFT;
	*paddr = paddr_ << APPLE_SART2_PADDR_SHIFT;
}

static int sart2_set_entry(struct apple_sart *sart, int index, u8 flags,
			   phys_addr_t paddr_shifted, size_t size_shifted)
{
	u32 cfg;
	int ret;

	cfg = FIELD_PREP(APPLE_SART2_CONFIG_FLAGS, flags);
	cfg |= FIELD_PREP(APPLE_SART2_CONFIG_SIZE, size_shifted);

	if (apple_gl2_dma_sart_active()) {
		ret = apple_sart_writel(sart, 0, APPLE_SART2_CONFIG(index));
		if (ret)
			return ret;
	}
	ret = apple_sart_writel(sart, paddr_shifted, APPLE_SART2_PADDR(index));
	if (ret)
		return ret;
	return apple_sart_writel(sart, cfg, APPLE_SART2_CONFIG(index));
}

static struct apple_sart_ops sart_ops_v2 = {
	.get_entry = sart2_get_entry,
	.set_entry = sart2_set_entry,
	.flags_allow = APPLE_SART2_FLAGS_ALLOW,
	.size_shift = APPLE_SART2_CONFIG_SIZE_SHIFT,
	.paddr_shift = APPLE_SART2_PADDR_SHIFT,
	.size_max = APPLE_SART2_CONFIG_SIZE_MAX,
	.gl2_ver_flag = APPLE_GL2_SART_VER_V2,
};

static void sart3_get_entry(struct apple_sart *sart, int index, u8 *flags,
			    phys_addr_t *paddr, size_t *size)
{
	phys_addr_t paddr_ = readl(sart->regs + sart->ops->paddr_reg + 4 * index);
	size_t size_ = readl(sart->regs + sart->ops->size_reg + 4 * index);

	*flags = readl(sart->regs + APPLE_SART3_CONFIG(index));
	*size = size_ << APPLE_SART3_SIZE_SHIFT;
	*paddr = paddr_ << APPLE_SART3_PADDR_SHIFT;
}

static int sart3_set_entry(struct apple_sart *sart, int index, u8 flags,
			   phys_addr_t paddr_shifted, size_t size_shifted)
{
	int ret;

	if (apple_gl2_dma_sart_active()) {
		ret = apple_sart_writel(sart, 0, APPLE_SART3_CONFIG(index));
		if (ret)
			return ret;
	}
	ret = apple_sart_writel(sart, paddr_shifted, sart->ops->paddr_reg + 4 * index);
	if (ret)
		return ret;
	ret = apple_sart_writel(sart, size_shifted, sart->ops->size_reg + 4 * index);
	if (ret)
		return ret;
	return apple_sart_writel(sart, flags, APPLE_SART3_CONFIG(index));
}

static struct apple_sart_ops sart_ops_v3 = {
	.get_entry = sart3_get_entry,
	.set_entry = sart3_set_entry,
	.flags_allow = APPLE_SART3_FLAGS_ALLOW,
	.paddr_reg = APPLE_SART3_PADDR,
	.size_reg = APPLE_SART3_SIZE,
	.size_shift = APPLE_SART3_SIZE_SHIFT,
	.paddr_shift = APPLE_SART3_PADDR_SHIFT,
	.size_max = APPLE_SART3_SIZE_MAX,
	.gl2_ver_flag = APPLE_GL2_SART_VER_V3,
};

static struct apple_sart_ops sart_ops_v4 = {
	.get_entry = sart3_get_entry,
	.set_entry = sart3_set_entry,
	.flags_allow = APPLE_SART3_FLAGS_ALLOW,
	.paddr_reg = APPLE_SART4_PADDR,
	.size_reg = APPLE_SART4_SIZE,
	.size_shift = APPLE_SART3_SIZE_SHIFT,
	.paddr_shift = APPLE_SART3_PADDR_SHIFT,
	.size_max = APPLE_SART3_SIZE_MAX,
	.gl2_ver_flag = APPLE_GL2_SART_VER_V4,
};

static void apple_sart_scan_protected_locked(struct apple_sart *sart)
{
	int i;

	sart->protected_entries = 0;
	sart->used_entries = 0;

	for (i = 0; i < APPLE_SART_MAX_ENTRIES; ++i) {
		u8 flags;
		size_t size;
		phys_addr_t paddr;

		sart->ops->get_entry(sart, i, &flags, &paddr, &size);

		if (!flags || (!paddr && !size))
			continue;

		dev_dbg(sart->dev,
			"SART bootloader entry: index %02d; flags: 0x%02x; paddr: %pa; size: 0x%zx\n",
			i, flags, &paddr, size);
		set_bit(i, &sart->protected_entries);
	}
}

static int apple_sart_probe(struct platform_device *pdev)
{
	int ret;
	struct apple_sart *sart;
	struct device *dev = &pdev->dev;
	struct resource *res;

	sart = devm_kzalloc_obj(dev, *sart);
	if (!sart)
		return -ENOMEM;

	sart->dev = dev;
	sart->ops = of_device_get_match_data(dev);
	if (!sart->ops)
		return -EINVAL;
	spin_lock_init(&sart->lock);
	ratelimit_state_init(&sart->gl2_refuse_rs, 60 * HZ, 1);

	if (apple_gl2_dma_sart_required() && !apple_gl2_dma_sart_active())
		return dev_err_probe(dev, -ENODEV,
				     "GL2 SART mediation required by monitor but inactive\n");

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (apple_gl2_dma_sart_active() && res) {
		ret = apple_gl2_dma_sart_register_mmio(res->start,
						       resource_size(res),
						       sart->ops->gl2_ver_flag);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to claim SART MMIO with GL2 monitor\n");
	}

	sart->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sart->regs))
		return PTR_ERR(sart->regs);

	apple_sart_scan_protected_locked(sart);
	dev_dbg(dev, "%lu bootloader entries protected\n", hweight_long(sart->protected_entries));

	platform_set_drvdata(pdev, sart);
	device_enable_async_suspend(dev);
	return 0;
}

static struct apple_sart *apple_sart_get_from_pdev(struct device *dev,
						   struct platform_device *sart_pdev)
{
	struct device_link *link;
	struct apple_sart *sart;

	if (dev == &sart_pdev->dev)
		return ERR_PTR(-EINVAL);

	device_lock(&sart_pdev->dev);
	if (!device_is_bound(&sart_pdev->dev) ||
	    READ_ONCE(sart_pdev->dev.links.status) != DL_DEV_DRIVER_BOUND) {
		device_unlock(&sart_pdev->dev);
		return ERR_PTR(-EPROBE_DEFER);
	}

	sart = dev_get_drvdata(&sart_pdev->dev);
	if (!sart) {
		device_unlock(&sart_pdev->dev);
		return ERR_PTR(-EPROBE_DEFER);
	}

	link = device_link_add(dev, &sart_pdev->dev,
			       DL_FLAG_PM_RUNTIME | DL_FLAG_AUTOREMOVE_CONSUMER);
	device_unlock(&sart_pdev->dev);
	if (!link)
		return ERR_PTR(-ENODEV);

	return sart;
}

struct apple_sart *devm_apple_sart_get(struct device *dev)
{
	struct device_node *sart_node;
	struct platform_device *sart_pdev;
	struct apple_sart *sart;

	sart_node = of_parse_phandle(dev->of_node, "apple,sart", 0);
	if (!sart_node)
		return ERR_PTR(-ENODEV);

	sart_pdev = of_find_device_by_node(sart_node);
	of_node_put(sart_node);

	if (!sart_pdev)
		return ERR_PTR(-ENODEV);

	sart = apple_sart_get_from_pdev(dev, sart_pdev);
	put_device(&sart_pdev->dev);

	return sart;
}
EXPORT_SYMBOL_GPL(devm_apple_sart_get);

bool apple_sart_is_inherited_region(struct apple_sart *sart, phys_addr_t paddr,
				    size_t size)
{
	unsigned long irqflags;
	int i;

	if (!size || paddr > PHYS_ADDR_MAX - (size - 1))
		return false;

	spin_lock_irqsave(&sart->lock, irqflags);
	for (i = 0; i < APPLE_SART_MAX_ENTRIES; i++) {
		phys_addr_t base;
		size_t length;
		u8 flags;

		/* Linux never writes protected entries, including during shutdown. */
		if (!test_bit(i, &sart->protected_entries))
			continue;
		sart->ops->get_entry(sart, i, &flags, &base, &length);
		if (flags == sart->ops->flags_allow && paddr >= base &&
		    size <= length && paddr - base <= length - size) {
			spin_unlock_irqrestore(&sart->lock, irqflags);
			return true;
		}
	}
	spin_unlock_irqrestore(&sart->lock, irqflags);
	return false;
}
EXPORT_SYMBOL_GPL(apple_sart_is_inherited_region);

static int sart_encode_region(struct apple_sart *sart, phys_addr_t paddr,
			      size_t size, phys_addr_t *paddr_shifted,
			      size_t *size_shifted)
{
	if (!size || paddr > PHYS_ADDR_MAX - (size - 1))
		return -EINVAL;
	if (size & ((1UL << sart->ops->size_shift) - 1))
		return -EINVAL;
	if (paddr & ((1ULL << sart->ops->paddr_shift) - 1))
		return -EINVAL;

	paddr >>= sart->ops->paddr_shift;
	size >>= sart->ops->size_shift;

	if (paddr > U32_MAX || size > sart->ops->size_max)
		return -EINVAL;

	*paddr_shifted = paddr;
	*size_shifted = size;
	return 0;
}

int apple_sart_add_allowed_region(struct apple_sart *sart, phys_addr_t paddr,
				  size_t size)
{
	phys_addr_t paddr_shifted;
	size_t size_shifted;
	unsigned long irqflags;
	int i, ret;

	ret = sart_encode_region(sart, paddr, size, &paddr_shifted,
				 &size_shifted);
	if (ret) {
		dev_dbg(sart->dev, "invalid region [%pa, 0x%zx]\n", &paddr,
			size);
		return ret;
	}

	if (apple_gl2_dma_sart_active()) {
		ret = apple_gl2_dma_check_pa(paddr, size);
		if (ret)
			return ret;
	}

	spin_lock_irqsave(&sart->lock, irqflags);
	for (i = 0; i < APPLE_SART_MAX_ENTRIES; ++i) {
		if (test_bit(i, &sart->protected_entries) ||
		    test_bit(i, &sart->used_entries))
			continue;

		ret = sart->ops->set_entry(sart, i, sart->ops->flags_allow,
					   paddr_shifted, size_shifted);
		if (ret) {
			spin_unlock_irqrestore(&sart->lock, irqflags);
			return ret;
		}
		set_bit(i, &sart->used_entries);
		if (sart->replay_valid) {
			sart->saved[i].flags = sart->ops->flags_allow;
			sart->saved[i].paddr = paddr;
			sart->saved[i].size = size;
		}
		spin_unlock_irqrestore(&sart->lock, irqflags);

		dev_dbg(sart->dev, "wrote [%pa, 0x%zx] to %d\n", &paddr, size,
			i);
		return 0;
	}
	spin_unlock_irqrestore(&sart->lock, irqflags);

	dev_warn(sart->dev,
		 "no free entries left to add [paddr: 0x%pa, size: 0x%zx]\n",
		 &paddr, size);

	return -EBUSY;
}
EXPORT_SYMBOL_GPL(apple_sart_add_allowed_region);

int apple_sart_remove_allowed_region(struct apple_sart *sart, phys_addr_t paddr,
				     size_t size)
{
	unsigned long irqflags;
	int i;

	if (!size)
		return -EINVAL;

	dev_dbg(sart->dev,
		"will remove [paddr: %pa, size: 0x%zx] from allowed regions\n",
		&paddr, size);

	spin_lock_irqsave(&sart->lock, irqflags);
	for (i = 0; i < APPLE_SART_MAX_ENTRIES; ++i) {
		u8 eflags;
		size_t esize;
		phys_addr_t epaddr;

		if (test_bit(i, &sart->protected_entries))
			continue;

		sart->ops->get_entry(sart, i, &eflags, &epaddr, &esize);

		if (!eflags || epaddr != paddr || esize != size)
			continue;

		int ret = sart->ops->set_entry(sart, i, 0, 0, 0);

		if (ret) {
			spin_unlock_irqrestore(&sart->lock, irqflags);
			return ret;
		}

		clear_bit(i, &sart->used_entries);
		if (sart->replay_valid) {
			sart->saved[i].flags = 0;
			sart->saved[i].paddr = 0;
			sart->saved[i].size = 0;
		}
		spin_unlock_irqrestore(&sart->lock, irqflags);

		dev_dbg(sart->dev, "cleared entry %d\n", i);
		return 0;
	}
	spin_unlock_irqrestore(&sart->lock, irqflags);

	dev_warn(sart->dev, "entry [paddr: 0x%pa, size: 0x%zx] not found\n",
		 &paddr, size);

	return -EINVAL;
}
EXPORT_SYMBOL_GPL(apple_sart_remove_allowed_region);

static void apple_sart_shutdown(struct platform_device *pdev)
{
	struct apple_sart *sart = dev_get_drvdata(&pdev->dev);
	unsigned long irqflags;
	int i;

	spin_lock_irqsave(&sart->lock, irqflags);
	for (i = 0; i < APPLE_SART_MAX_ENTRIES; ++i) {
		if (test_bit(i, &sart->protected_entries))
			continue;

		sart->ops->set_entry(sart, i, 0, 0, 0);
	}
	spin_unlock_irqrestore(&sart->lock, irqflags);
}

/* Neither the bootloader's nor a driver's */
static bool apple_sart_entry_idle(struct apple_sart *sart, int i)
{
	return !test_bit(i, &sart->protected_entries) && !test_bit(i, &sart->used_entries);
}

/*
 * Whether the wake writes entry i back from the snapshot. Before SARTv4: the ones that held
 * something. SARTv4: every entry but the last, used or not: an idle one left as the power left
 * it need not read empty. The last entry reads flags with no address and no size after a sleep
 * without Linux having written them, so it is written back only when it is in use or holds a
 * whole entry; idle, its flags stay as they were found.
 */
static bool apple_sart_wake_entry_zero(struct apple_sart *sart, int i)
{
	return sart->ops == &sart_ops_v4 &&
	       i != APPLE_SART_MAX_ENTRIES - 1 &&
	       apple_sart_entry_idle(sart, i) &&
	       apple_gl2_dma_sart_active();
}

static bool apple_sart_wake_writes(struct apple_sart *sart, int i)
{
	if (sart->ops != &sart_ops_v4) {
		/*
		 * On pre-SARTv4 (v0, v2, v3), an idle entry can read back
		 * non-zero flags with zero address and size after a deep sleep
		 * without Linux having written it; skip rewriting those
		 * flags-only snapshots on wake and replay.
		 */
		if (apple_sart_entry_idle(sart, i) && sart->saved[i].flags &&
		    !sart->saved[i].paddr && !sart->saved[i].size)
			return false;
		return sart->saved[i].size || sart->saved[i].flags;
	}
	if (i != APPLE_SART_MAX_ENTRIES - 1 || !apple_sart_entry_idle(sart, i))
		return true;
	return sart->saved[i].size && sart->saved[i].flags;
}

/*
 * For a coprocessor that gates its SART itself as it powers down for the sleep: its
 * driver saves the entries before that, and the late suspend keeps them.
 */
void apple_sart_save_now(struct apple_sart *sart)
{
	unsigned long irqflags;
	int i;

	spin_lock_irqsave(&sart->lock, irqflags);
	for (i = 0; i < APPLE_SART_MAX_ENTRIES; i++)
		sart->ops->get_entry(sart, i, &sart->saved[i].flags,
				     &sart->saved[i].paddr, &sart->saved[i].size);
	sart->saved_early = true;
	sart->early_pending = true;
	spin_unlock_irqrestore(&sart->lock, irqflags);
}
EXPORT_SYMBOL_GPL(apple_sart_save_now);

static unsigned int apple_sart_write_saved(struct apple_sart *sart)
{
	unsigned int restored = 0;
	int i;

	for (i = 0; i < APPLE_SART_MAX_ENTRIES; i++) {
		if (!apple_sart_wake_writes(sart, i))
			continue;
		bool zero = apple_sart_wake_entry_zero(sart, i);
		u8 wflags = zero ? 0 : sart->saved[i].flags;
		phys_addr_t wpaddr = zero ? 0 : sart->saved[i].paddr;
		size_t wsize = zero ? 0 : sart->saved[i].size;
		int ret;

		ret = sart->ops->set_entry(sart, i, wflags,
					   wpaddr >> sart->ops->paddr_shift,
					   wsize >> sart->ops->size_shift);
		if (ret) {
			dev_warn(sart->dev, "failed to restore entry %d (%d)\n", i, ret);
			continue;
		}
		if (zero)
			memset(&sart->saved[i], 0, sizeof(sart->saved[i]));
		dev_dbg(sart->dev, "wrote back entry %d: flags %#x [%pa + %#zx]%s\n", i,
			wflags, &wpaddr, wsize,
			test_bit(i, &sart->protected_entries) ? " (boot)" : "");
		restored++;
	}
	return restored;
}

/*
 * After apple_sart_save_now(), when the sleep didn't happen: its coprocessor gated the SART
 * all the same, so its driver writes the entries back once the SART answers again. Nothing
 * to do when the wake has written them already.
 */
void apple_sart_restore_early(struct apple_sart *sart)
{
	unsigned long irqflags;
	unsigned int restored;

	spin_lock_irqsave(&sart->lock, irqflags);
	sart->saved_early = false;
	if (!sart->early_pending) {
		spin_unlock_irqrestore(&sart->lock, irqflags);
		return;
	}
	sart->early_pending = false;
	restored = apple_sart_write_saved(sart);
	spin_unlock_irqrestore(&sart->lock, irqflags);
	dev_info(sart->dev, "%u entries written back after a sleep that didn't happen\n",
		 restored);
}
EXPORT_SYMBOL_GPL(apple_sart_restore_early);

/*
 * After apple_sart_save_now(), when the sleep aborted before its coprocessor
 * powered off or gated the SART: drop the early snapshot without touching
 * live hardware so a later suspend snapshots the current entries.
 */
void apple_sart_discard_early(struct apple_sart *sart)
{
	unsigned long irqflags;

	spin_lock_irqsave(&sart->lock, irqflags);
	sart->saved_early = false;
	sart->early_pending = false;
	spin_unlock_irqrestore(&sart->lock, irqflags);
}
EXPORT_SYMBOL_GPL(apple_sart_discard_early);

/*
 * After apple_sart_save_now() across a driver-initiated power cycle (such as s2idle
 * ANS power-off): write all saved entries back, including bootloader-protected ones,
 * and mark the snapshot valid for apple_sart_replay().
 */
void apple_sart_restore(struct apple_sart *sart)
{
	unsigned long irqflags;
	unsigned int restored;

	spin_lock_irqsave(&sart->lock, irqflags);
	sart->saved_early = false;
	if (!sart->early_pending) {
		spin_unlock_irqrestore(&sart->lock, irqflags);
		return;
	}
	sart->early_pending = false;
	restored = apple_sart_write_saved(sart);
	sart->replay_valid = true;
	spin_unlock_irqrestore(&sart->lock, irqflags);
	dev_dbg(sart->dev, "%u entries restored after sleep\n", restored);
}
EXPORT_SYMBOL_GPL(apple_sart_restore);

/*
 * A SART in a domain that a firmware-driven suspend powers off comes back empty,
 * and its coprocessor can't reach its firmware or buffers until the entries are
 * back. This includes the bootloader's, which Linux otherwise never writes.
 */
static int apple_sart_suspend_late(struct device *dev)
{
	struct apple_sart *sart = dev_get_drvdata(dev);
	unsigned long irqflags;
	int i;

	spin_lock_irqsave(&sart->lock, irqflags);
	if (sart->saved_early) {
		sart->saved_early = false;
		sart->replay_valid = false;
		sart->saved_valid = pm_suspend_target_state == PM_SUSPEND_MEM &&
				    pm_suspend_via_firmware();
		spin_unlock_irqrestore(&sart->lock, irqflags);
		return 0;
	}
	sart->saved_valid = false;
	sart->replay_valid = false;
	if (pm_suspend_target_state != PM_SUSPEND_MEM || !pm_suspend_via_firmware()) {
		spin_unlock_irqrestore(&sart->lock, irqflags);
		return 0;
	}

	for (i = 0; i < APPLE_SART_MAX_ENTRIES; i++)
		sart->ops->get_entry(sart, i, &sart->saved[i].flags,
				     &sart->saved[i].paddr, &sart->saved[i].size);
	sart->saved_valid = true;
	spin_unlock_irqrestore(&sart->lock, irqflags);

	return 0;
}

static int apple_sart_resume_noirq(struct device *dev)
{
	struct apple_sart *sart = dev_get_drvdata(dev);
	unsigned long irqflags;
	unsigned int restored;

	spin_lock_irqsave(&sart->lock, irqflags);
	if (!sart->saved_valid || !pm_resume_via_firmware()) {
		sart->saved_valid = false;
		spin_unlock_irqrestore(&sart->lock, irqflags);
		return 0;
	}
	sart->saved_valid = false;
	sart->early_pending = false;

	restored = apple_sart_write_saved(sart);
	sart->replay_valid = true;
	spin_unlock_irqrestore(&sart->lock, irqflags);
	dev_dbg(dev, "%u entries restored after sleep\n", restored);

	return 0;
}

/*
 * A coprocessor's driver calls this right before its run bit. macOS writes the entries back
 * there, config first, then address, then size, so this does the same on SARTv3 and SARTv4.
 * Which entries: apple_sart_wake_writes().
 */
int apple_sart_replay(struct apple_sart *sart)
{
	unsigned long irqflags;
	int i, bad = 0;

	spin_lock_irqsave(&sart->lock, irqflags);
	if ((sart->ops != &sart_ops_v3 && sart->ops != &sart_ops_v4) ||
	    !sart->replay_valid) {
		spin_unlock_irqrestore(&sart->lock, irqflags);
		return -EOPNOTSUPP;
	}

	for (i = 0; i < APPLE_SART_MAX_ENTRIES; i++) {
		phys_addr_t paddr;
		size_t size;
		u8 flags;

		bool zero = apple_sart_wake_entry_zero(sart, i);
		u8 wflags = zero ? 0 : sart->saved[i].flags;
		phys_addr_t wpaddr = zero ? 0 : sart->saved[i].paddr;
		size_t wsize = zero ? 0 : sart->saved[i].size;
		int ret = 0;

		if (!apple_sart_wake_writes(sart, i))
			continue;
		{
			u32 pa_s = wpaddr >> APPLE_SART3_PADDR_SHIFT;
			u32 sz_s = wsize >> APPLE_SART3_SIZE_SHIFT;
			u32 pa_r = sart->ops->paddr_reg + 4 * i;
			u32 sz_r = sart->ops->size_reg + 4 * i;

			if (apple_gl2_dma_sart_active()) {
				/*
				 * Clear CONFIG first so the monitor never observes an
				 * enabled entry with size == 0 while staging PADDR/SIZE.
				 */
				ret = apple_sart_writel(sart, 0, APPLE_SART3_CONFIG(i));
				if (!ret)
					ret = apple_sart_writel(sart, pa_s, pa_r);
				if (!ret)
					ret = apple_sart_writel(sart, sz_s, sz_r);
				if (!ret)
					ret = apple_sart_writel(sart, wflags,
								APPLE_SART3_CONFIG(i));
			} else {
				ret = apple_sart_writel(sart, wflags,
							APPLE_SART3_CONFIG(i));
				if (!ret)
					ret = apple_sart_writel(sart, pa_s, pa_r);
				if (!ret)
					ret = apple_sart_writel(sart, sz_s, sz_r);
			}
		}
		if (ret) {
			bad++;
			dev_warn(sart->dev, "entry %d replay write failed (%d)\n", i, ret);
			continue;
		}
		if (zero)
			memset(&sart->saved[i], 0, sizeof(sart->saved[i]));
		sart->ops->get_entry(sart, i, &flags, &paddr, &size);
		if (flags == wflags && paddr == wpaddr && size == wsize)
			continue;
		bad++;
		dev_warn(sart->dev, "entry %d reads %#x %pa+%#zx, wrote %#x %pa+%#zx\n",
			 i, flags, &paddr, size, wflags, &wpaddr, wsize);
	}
	spin_unlock_irqrestore(&sart->lock, irqflags);

	return bad;
}
EXPORT_SYMBOL_GPL(apple_sart_replay);

static int apple_sart_validate(struct apple_sart *sart, bool managed)
{
	unsigned long irqflags;
	int i, ret = 0;

	spin_lock_irqsave(&sart->lock, irqflags);
	if (sart->ops != &sart_ops_v4 ||
	    (managed ? (!sart->early_pending || sart->saved_early || sart->saved_valid) :
		     !sart->saved_valid)) {
		spin_unlock_irqrestore(&sart->lock, irqflags);
		return -EOPNOTSUPP;
	}
	for (i = 0; i < APPLE_SART_MAX_ENTRIES; i++) {
		phys_addr_t paddr;
		size_t size;
		u8 flags;

		const char *why = NULL;
		bool refused = true;

		sart->ops->get_entry(sart, i, &flags, &paddr, &size);
		if (flags != sart->saved[i].flags || paddr != sart->saved[i].paddr ||
		    size != sart->saved[i].size) {
			why = "changed since the snapshot";
		} else if (apple_sart_entry_idle(sart, i) && flags && !paddr && !size) {
			/*
			 * Nobody's entry, as it stood at the snapshot, with flags and no range: it
			 * admits nothing, and it is what an idle last entry reads after a sleep
			 * (apple_sart_wake_writes()). Named, not refused. An entry of the
			 * bootloader's or of a driver's in that state is still half set.
			 */
			why = "flags without a range, accepted";
			refused = false;
		} else if (!!flags != !!size) {
			why = "half set";
		} else if (!apple_sart_entry_idle(sart, i) && (!flags || !size)) {
			why = "in use and empty";
		}
		if (!why)
			continue;
		/* The line names its entry: the caller only has the number */
		dev_printk(refused ? KERN_WARNING : KERN_DEBUG, sart->dev,
			   "sleep check: entry %d %s: reads %#x %pa+%#zx, snapshot %#x %pa+%#zx, %s%s\n",
			   i, why, flags, &paddr, size, sart->saved[i].flags, &sart->saved[i].paddr,
			   sart->saved[i].size,
			   test_bit(i, &sart->protected_entries) ? "bootloader's" : "",
			   test_bit(i, &sart->used_entries) ? "driver's" :
			   test_bit(i, &sart->protected_entries) ? "" : "unused");
		if (refused)
			ret = -ESTALE;
	}
	spin_unlock_irqrestore(&sart->lock, irqflags);
	return ret;
}

int apple_sart_sleep_validate(struct apple_sart *sart)
{
	return apple_sart_validate(sart, false);
}
EXPORT_SYMBOL_GPL(apple_sart_sleep_validate);

int apple_sart_managed_validate(struct apple_sart *sart)
{
	if (pm_suspend_target_state != PM_SUSPEND_TO_IDLE || pm_suspend_via_firmware())
		return -EOPNOTSUPP;
	return apple_sart_validate(sart, true);
}
EXPORT_SYMBOL_GPL(apple_sart_managed_validate);

static int apple_sart_restore_noirq(struct device *dev)
{
	struct apple_sart *sart = dev_get_drvdata(dev);
	unsigned long irqflags;

	if (!pm_hibernate_restored_cold())
		return apple_sart_resume_noirq(dev);

	spin_lock_irqsave(&sart->lock, irqflags);
	sart->saved_valid = false;
	sart->saved_early = false;
	sart->early_pending = false;
	sart->replay_valid = false;
	apple_sart_scan_protected_locked(sart);
	spin_unlock_irqrestore(&sart->lock, irqflags);

	dev_dbg(dev, "hibernation restore: %lu bootloader entries protected\n",
		hweight_long(sart->protected_entries));

	return 0;
}

static void apple_sart_complete(struct device *dev)
{
	struct apple_sart *sart = dev_get_drvdata(dev);
	unsigned long irqflags;

	/*
	 * A sleep snapshot belongs only to the suspend cycle that took it.
	 * If that suspend aborted before suspend_late() or before resume_noirq()
	 * consumed it, clear saved_early and saved_valid so a later cycle
	 * cannot act on stale entries; keep early_pending intact for consumers
	 * that restore asynchronously.
	 */
	spin_lock_irqsave(&sart->lock, irqflags);
	sart->saved_early = false;
	sart->saved_valid = false;
	spin_unlock_irqrestore(&sart->lock, irqflags);
}

static const struct dev_pm_ops apple_sart_pm_ops = {
	LATE_SYSTEM_SLEEP_PM_OPS(apple_sart_suspend_late, NULL)
	.complete = pm_sleep_ptr(apple_sart_complete),
	.resume_noirq = pm_sleep_ptr(apple_sart_resume_noirq),
	.thaw_noirq = pm_sleep_ptr(apple_sart_resume_noirq),
	.restore_noirq = pm_sleep_ptr(apple_sart_restore_noirq),
};

static const struct of_device_id apple_sart_of_match[] = {
	{
		.compatible = "apple,t6050-sart",
		.data = &sart_ops_v4,
	},
	{
		.compatible = "apple,t8152-sart",
		.data = &sart_ops_v4,
	},
	{
		.compatible = "apple,t6000-sart",
		.data = &sart_ops_v3,
	},
	{
		.compatible = "apple,t8103-sart",
		.data = &sart_ops_v2,
	},
	{
		.compatible = "apple,t8015-sart",
		.data = &sart_ops_v0,
	},
	{}
};
MODULE_DEVICE_TABLE(of, apple_sart_of_match);

static struct platform_driver apple_sart_driver = {
	.driver = {
		.name = "apple-sart",
		.of_match_table = apple_sart_of_match,
		.pm = pm_sleep_ptr(&apple_sart_pm_ops),
		.suppress_bind_attrs = true,
	},
	.probe = apple_sart_probe,
	.shutdown = apple_sart_shutdown,
};

static int __init apple_sart_driver_init(void)
{
	return platform_driver_register(&apple_sart_driver);
}
fs_initcall(apple_sart_driver_init);

static void __exit apple_sart_driver_exit(void)
{
	platform_driver_unregister(&apple_sart_driver);
}
module_exit(apple_sart_driver_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Sven Peter <sven@svenpeter.dev>");
MODULE_DESCRIPTION("Apple SART driver");

#if IS_ENABLED(CONFIG_APPLE_SART_KUNIT_TEST)
#include "sart-test.c"
#endif
