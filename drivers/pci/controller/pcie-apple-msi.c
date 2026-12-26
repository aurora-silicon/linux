// SPDX-License-Identifier: GPL-2.0
/*
 * MSI controller for Apple PCIe ports whose links the bootloader trained.
 *
 * pcie-apple owns the port when Linux brings the link up itself. On T8142
 * (J813) the bootloader trains apcie port 0 and Linux drives the root port as
 * a generic ECAM host, which has no MSI support. The port still turns writes
 * to the MSI doorbell into AIC interrupts through its MSI map; this driver
 * programs that map and provides the parent domain, as pcie-apple does.
 *
 * The map's entries name AIC interrupts from one range that all ports of the
 * root complex share, so the ports of one host use a single controller that
 * programs each port's map from one allocator.
 */

#include <linux/bitmap.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irqchip/irq-msi-lib.h>
#include <linux/irqdomain.h>
#include <linux/log2.h>
#include <linux/minmax.h>
#include <linux/msi.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>

#define PORT_MSICFG		0x0124
#define   PORT_MSICFG_EN	BIT(0)
#define PORT_MSIADDR		0x016c
#define PORT_MSIMAP		0x3800
#define   PORT_MSIMAP_ENABLE	BIT(31)

#define DOORBELL_ADDR		CONFIG_PCIE_APPLE_MSI_DOORBELL_ADDR

struct apple_msi {
	struct mutex lock;
	struct irq_fwspec fwspec;
	unsigned long *bitmap;
	void __iomem **ports;
	unsigned int nports;
	u32 nvecs;
};

static void apple_msi_compose_msg(struct irq_data *data, struct msi_msg *msg)
{
	msg->address_hi = upper_32_bits(DOORBELL_ADDR);
	msg->address_lo = lower_32_bits(DOORBELL_ADDR);
	msg->data = data->hwirq;
}

static int apple_msi_set_wake(struct irq_data *data, unsigned int on)
{
	/* Firmware suspend powers down this bootloader-trained port. */
	if (on && pm_suspend_via_firmware())
		return -EOPNOTSUPP;

	return irq_chip_set_wake_parent(data, on);
}

static struct irq_chip apple_msi_bottom_chip = {
	.name			= "MSI",
	.irq_mask		= irq_chip_mask_parent,
	.irq_unmask		= irq_chip_unmask_parent,
	.irq_eoi		= irq_chip_eoi_parent,
	.irq_set_affinity	= irq_chip_set_affinity_parent,
	.irq_set_type		= irq_chip_set_type_parent,
	.irq_set_wake		= apple_msi_set_wake,
	.irq_compose_msi_msg	= apple_msi_compose_msg,
};

static int apple_msi_validate_config(const struct irq_fwspec *fwspec,
				     u32 nvecs, resource_size_t min_port_size)
{
	u64 map_bytes, map_end;
	u32 last_irq;

	if (!nvecs || nvecs >= PORT_MSIMAP_ENABLE)
		return -EINVAL;
	if (fwspec->param_count < 2 ||
	    fwspec->param_count > IRQ_DOMAIN_IRQ_SPEC_PARAMS)
		return -EINVAL;
	if (check_add_overflow(fwspec->param[fwspec->param_count - 2],
			       nvecs - 1, &last_irq))
		return -EINVAL;
	if (check_mul_overflow((u64)nvecs, (u64)sizeof(u32), &map_bytes) ||
	    check_add_overflow((u64)PORT_MSIMAP, map_bytes, &map_end) ||
	    map_end > min_port_size)
		return -EINVAL;
	return 0;
}

static int apple_msi_domain_alloc(struct irq_domain *domain, unsigned int virq,
				  unsigned int nr_irqs, void *args)
{
	struct apple_msi *msi = domain->host_data;
	struct irq_fwspec fwspec = msi->fwspec;
	unsigned int i;
	int ret, hwirq;

	if (!nr_irqs || !is_power_of_2(nr_irqs))
		return -EINVAL;
	if (fwspec.param_count < 2 ||
	    fwspec.param_count > IRQ_DOMAIN_IRQ_SPEC_PARAMS)
		return -EINVAL;

	mutex_lock(&msi->lock);
	hwirq = bitmap_find_free_region(msi->bitmap, msi->nvecs,
					order_base_2(nr_irqs));
	mutex_unlock(&msi->lock);
	if (hwirq < 0)
		return -ENOSPC;

	fwspec.param[fwspec.param_count - 2] += hwirq;

	ret = irq_domain_alloc_irqs_parent(domain, virq, nr_irqs, &fwspec);
	if (ret) {
		mutex_lock(&msi->lock);
		bitmap_release_region(msi->bitmap, hwirq, order_base_2(nr_irqs));
		mutex_unlock(&msi->lock);
		return ret;
	}

	for (i = 0; i < nr_irqs; i++)
		irq_domain_set_hwirq_and_chip(domain, virq + i, hwirq + i,
					      &apple_msi_bottom_chip, msi);
	return 0;
}

static void apple_msi_domain_free(struct irq_domain *domain, unsigned int virq,
				  unsigned int nr_irqs)
{
	struct irq_data *d = irq_domain_get_irq_data(domain, virq);
	struct apple_msi *msi = domain->host_data;

	if (d && nr_irqs) {
		mutex_lock(&msi->lock);
		bitmap_release_region(msi->bitmap, d->hwirq,
				      order_base_2(nr_irqs));
		mutex_unlock(&msi->lock);
	}
	irq_domain_free_irqs_common(domain, virq, nr_irqs);
}

static const struct irq_domain_ops apple_msi_domain_ops = {
	.alloc	= apple_msi_domain_alloc,
	.free	= apple_msi_domain_free,
};

/* Forward wake from the per-device PCI MSI chip through the map to the AIC. */
static bool apple_msi_init_dev_msi_info(struct device *dev,
					struct irq_domain *domain,
					struct irq_domain *real_parent,
					struct msi_domain_info *info)
{
	if (!msi_lib_init_dev_msi_info(dev, domain, real_parent, info))
		return false;

	if (!info->chip->irq_set_wake)
		info->chip->irq_set_wake = irq_chip_set_wake_parent;
	return true;
}

static const struct msi_parent_ops apple_msi_parent_ops = {
	.supported_flags	= (MSI_GENERIC_FLAGS_MASK	|
				   MSI_FLAG_PCI_MSIX		|
				   MSI_FLAG_MULTI_PCI_MSI),
	.required_flags		= (MSI_FLAG_USE_DEF_DOM_OPS	|
				   MSI_FLAG_USE_DEF_CHIP_OPS	|
				   MSI_FLAG_PCI_MSI_MASK_PARENT),
	.chip_flags		= MSI_CHIP_FLAG_SET_EOI,
	.bus_select_token	= DOMAIN_BUS_PCI_MSI,
	.init_dev_msi_info	= apple_msi_init_dev_msi_info,
};

/* On every port, MSI data N goes to the Nth interrupt of msi-ranges. */
static void apple_msi_hw_init(struct apple_msi *msi)
{
	unsigned int p, i;

	for (p = 0; p < msi->nports; p++) {
		void __iomem *port = msi->ports[p];

		writel(lower_32_bits(DOORBELL_ADDR), port + PORT_MSIADDR);
		for (i = 0; i < msi->nvecs; i++)
			writel(PORT_MSIMAP_ENABLE | i, port + PORT_MSIMAP + 4 * i);
		writel(readl(port + PORT_MSICFG) | PORT_MSICFG_EN, port + PORT_MSICFG);
	}
}

/* The platform wake has brought the port back before device noirq resume. */
static int apple_msi_resume_noirq(struct device *dev)
{
	if (pm_resume_via_firmware())
		apple_msi_hw_init(dev_get_drvdata(dev));
	return 0;
}

#ifdef CONFIG_HIBERNATION
/*
 * After a cold hibernation restore the bootloader has re-trained the port
 * without programming the MSI doorbell or map, so reprogram them before
 * PCI devices resume and before any port cycle snapshots the tables.
 */
static int apple_msi_restore_noirq(struct device *dev)
{
	if (pm_hibernate_restored_cold())
		apple_msi_hw_init(dev_get_drvdata(dev));
	return 0;
}
#endif

static const struct dev_pm_ops apple_msi_pm_ops = {
	.resume_noirq = apple_msi_resume_noirq,
#ifdef CONFIG_HIBERNATION
	.restore_noirq = apple_msi_restore_noirq,
#endif
};

static int apple_msi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fwnode_handle *fwnode = dev_fwnode(dev);
	struct of_phandle_args args = {};
	struct irq_domain_info info = {
		.fwnode		= fwnode,
		.ops		= &apple_msi_domain_ops,
	};
	struct apple_msi *msi;
	void __iomem **ports;
	resource_size_t min_port_size = RESOURCE_SIZE_MAX;
	unsigned int nports;
	int ret;
	u32 i;

	msi = devm_kzalloc(dev, sizeof(*msi), GFP_KERNEL);
	if (!msi)
		return -ENOMEM;
	mutex_init(&msi->lock);

	for (nports = 0; platform_get_resource(pdev, IORESOURCE_MEM, nports); nports++)
		;
	if (!nports)
		return -EINVAL;
	ports = devm_kcalloc(dev, nports, sizeof(*ports), GFP_KERNEL);
	if (!ports)
		return -ENOMEM;
	for (i = 0; i < nports; i++) {
		struct resource *res;

		ports[i] = devm_platform_get_and_ioremap_resource(pdev, i, &res);
		if (IS_ERR(ports[i]))
			return PTR_ERR(ports[i]);
		min_port_size = min(min_port_size, resource_size(res));
	}

	ret = of_parse_phandle_with_args(dev->of_node, "msi-ranges",
					 "#interrupt-cells", 0, &args);
	if (ret)
		return ret;
	ret = of_property_read_u32_index(dev->of_node, "msi-ranges",
					 args.args_count + 1, &msi->nvecs);
	if (ret) {
		of_node_put(args.np);
		return ret;
	}
	of_phandle_args_to_fwspec(args.np, args.args, args.args_count,
				  &msi->fwspec);
	of_node_put(args.np);

	ret = apple_msi_validate_config(&msi->fwspec, msi->nvecs,
					min_port_size);
	if (ret)
		return ret;

	msi->bitmap = devm_bitmap_zalloc(dev, msi->nvecs, GFP_KERNEL);
	if (!msi->bitmap)
		return -ENOMEM;

	info.parent = irq_find_matching_fwspec(&msi->fwspec, DOMAIN_BUS_WIRED);
	if (!info.parent)
		return dev_err_probe(dev, -EPROBE_DEFER, "no parent domain\n");
	info.size = msi->nvecs;
	info.host_data = msi;

	msi->ports = ports;
	msi->nports = nports;
	platform_set_drvdata(pdev, msi);
	apple_msi_hw_init(msi);

	if (!msi_create_parent_irq_domain(&info, &apple_msi_parent_ops))
		return -ENOMEM;
	dev_info(dev, "%u MSIs at %#x\n", msi->nvecs, DOORBELL_ADDR);
	return 0;
}

static const struct of_device_id apple_msi_of_match[] = {
	{ .compatible = "apple,t8142-pcie-msi" },
	{ }
};

static struct platform_driver apple_msi_driver = {
	.probe	= apple_msi_probe,
	.driver	= {
		.name			= "pcie-apple-msi",
		.of_match_table		= apple_msi_of_match,
		.suppress_bind_attrs	= true,
		.pm			= &apple_msi_pm_ops,
	},
};
builtin_platform_driver(apple_msi_driver);

#if IS_ENABLED(CONFIG_PCIE_APPLE_MSI_KUNIT_TEST)
#include <kunit/test.h>
#include <linux/irq.h>

#define APPLE_MSI_TEST_NVECS	32
#define APPLE_MSI_TEST_BASE_IRQ	1741

struct apple_msi_test_parent {
	unsigned int alloc_count;
	unsigned int free_count;
	unsigned long active_mask;
	u32 last_param_count;
	u32 last_base_hwirq;
};

struct apple_msi_test_fixture {
	struct fwnode_handle *parent_fwnode;
	struct fwnode_handle *child_fwnode;
	struct irq_domain *parent_domain;
	struct irq_domain *child_domain;
	struct apple_msi_test_parent parent;
	struct apple_msi msi;
};

static struct irq_chip apple_msi_test_parent_chip = {
	.name = "apple-msi-test-parent",
};

static int apple_msi_test_parent_alloc(struct irq_domain *domain,
				       unsigned int virq,
				       unsigned int nr_irqs, void *arg)
{
	struct apple_msi_test_parent *p = domain->host_data;
	struct irq_fwspec *fwspec = arg;
	unsigned int i;
	u32 hwirq;

	if (!fwspec || fwspec->param_count < 2)
		return -EINVAL;

	p->last_param_count = fwspec->param_count;
	hwirq = fwspec->param[fwspec->param_count - 2];
	p->last_base_hwirq = hwirq;

	for (i = 0; i < nr_irqs; i++) {
		irq_domain_set_hwirq_and_chip(domain, virq + i, hwirq + i,
					      &apple_msi_test_parent_chip, p);
		if (hwirq + i >= APPLE_MSI_TEST_BASE_IRQ &&
		    hwirq + i < APPLE_MSI_TEST_BASE_IRQ + APPLE_MSI_TEST_NVECS)
			set_bit(hwirq + i - APPLE_MSI_TEST_BASE_IRQ,
				&p->active_mask);
		p->alloc_count++;
	}

	return 0;
}

static void apple_msi_test_parent_free(struct irq_domain *domain,
				       unsigned int virq,
				       unsigned int nr_irqs)
{
	struct apple_msi_test_parent *p = domain->host_data;
	unsigned int i;

	for (i = 0; i < nr_irqs; i++) {
		struct irq_data *d = irq_domain_get_irq_data(domain, virq + i);

		if (d && d->hwirq >= APPLE_MSI_TEST_BASE_IRQ &&
		    d->hwirq < APPLE_MSI_TEST_BASE_IRQ + APPLE_MSI_TEST_NVECS)
			clear_bit(d->hwirq - APPLE_MSI_TEST_BASE_IRQ,
				  &p->active_mask);
		if (d)
			irq_domain_reset_irq_data(d);
		p->free_count++;
	}
}

static const struct irq_domain_ops apple_msi_test_parent_ops = {
	.alloc	= apple_msi_test_parent_alloc,
	.free	= apple_msi_test_parent_free,
};

static void apple_msi_test_teardown(void *data)
{
	struct apple_msi_test_fixture *fix = data;

	if (fix->child_domain)
		irq_domain_remove(fix->child_domain);
	if (fix->parent_domain)
		irq_domain_remove(fix->parent_domain);
	if (fix->child_fwnode)
		irq_domain_free_fwnode(fix->child_fwnode);
	if (fix->parent_fwnode)
		irq_domain_free_fwnode(fix->parent_fwnode);
}

static struct apple_msi_test_fixture *
apple_msi_test_setup(struct kunit *test)
{
	struct apple_msi_test_fixture *fix;

	fix = kunit_kzalloc(test, sizeof(*fix), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fix);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_msi_test_teardown,
						  fix),
			0);

	mutex_init(&fix->msi.lock);
	fix->msi.nvecs = APPLE_MSI_TEST_NVECS;
	fix->msi.bitmap = kunit_kcalloc(test,
					BITS_TO_LONGS(APPLE_MSI_TEST_NVECS),
					sizeof(unsigned long), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fix->msi.bitmap);

	fix->parent_fwnode = irq_domain_alloc_named_fwnode("apple-msi-test-aic");
	KUNIT_ASSERT_NOT_NULL(test, fix->parent_fwnode);
	fix->child_fwnode = irq_domain_alloc_named_fwnode("apple-msi-test-msi");
	KUNIT_ASSERT_NOT_NULL(test, fix->child_fwnode);

	fix->parent_domain = irq_domain_create_tree(fix->parent_fwnode,
						    &apple_msi_test_parent_ops,
						    &fix->parent);
	KUNIT_ASSERT_NOT_NULL(test, fix->parent_domain);

	fix->msi.fwspec.fwnode = fix->parent_fwnode;
	fix->msi.fwspec.param_count = 3;
	fix->msi.fwspec.param[0] = 0;
	fix->msi.fwspec.param[1] = APPLE_MSI_TEST_BASE_IRQ;
	fix->msi.fwspec.param[2] = IRQ_TYPE_EDGE_RISING;

	fix->child_domain = irq_domain_create_hierarchy(fix->parent_domain, 0,
							APPLE_MSI_TEST_NVECS,
							fix->child_fwnode,
							&apple_msi_domain_ops,
							&fix->msi);
	KUNIT_ASSERT_NOT_NULL(test, fix->child_domain);

	return fix;
}

static void apple_msi_domain_free_frees_parent_test(struct kunit *test)
{
	struct apple_msi_test_fixture *fix = apple_msi_test_setup(test);
	int virq;

	virq = irq_domain_alloc_irqs(fix->child_domain, 1, NUMA_NO_NODE, NULL);
	KUNIT_ASSERT_GT(test, virq, 0);
	KUNIT_EXPECT_EQ(test, fix->parent.alloc_count, 1U);
	KUNIT_EXPECT_EQ(test, fix->parent.free_count, 0U);
	KUNIT_EXPECT_EQ(test, fix->parent.active_mask, BIT(0));
	KUNIT_EXPECT_EQ(test, fix->parent.last_base_hwirq,
			APPLE_MSI_TEST_BASE_IRQ);
	KUNIT_EXPECT_EQ(test, bitmap_weight(fix->msi.bitmap,
					    APPLE_MSI_TEST_NVECS), 1U);

	irq_domain_free_irqs(virq, 1);

	KUNIT_EXPECT_EQ(test, fix->parent.free_count, 1U);
	KUNIT_EXPECT_EQ(test, fix->parent.active_mask, 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(fix->msi.bitmap,
					     APPLE_MSI_TEST_NVECS));
}

static void apple_msi_domain_multi_msi_recycle_test(struct kunit *test)
{
	struct apple_msi_test_fixture *fix = apple_msi_test_setup(test);
	int cycle, virq;

	for (cycle = 0; cycle < 2; cycle++) {
		virq = irq_domain_alloc_irqs(fix->child_domain, 4,
					     NUMA_NO_NODE, NULL);
		KUNIT_ASSERT_GT(test, virq, 0);
		KUNIT_EXPECT_EQ(test, fix->parent.active_mask, 0xfUL);
		KUNIT_EXPECT_EQ(test, bitmap_weight(fix->msi.bitmap,
						    APPLE_MSI_TEST_NVECS), 4U);

		irq_domain_free_irqs(virq, 4);

		KUNIT_EXPECT_EQ(test, fix->parent.free_count,
				(unsigned int)(4 * (cycle + 1)));
		KUNIT_EXPECT_EQ(test, fix->parent.active_mask, 0UL);
		KUNIT_EXPECT_TRUE(test, bitmap_empty(fix->msi.bitmap,
						     APPLE_MSI_TEST_NVECS));
	}
}

static void apple_msi_domain_alloc_invalid_nr_irqs_test(struct kunit *test)
{
	struct apple_msi_test_fixture *fix = apple_msi_test_setup(test);
	int ret, virq;

	/* Zero vectors must be rejected without consuming a bitmap slot. */
	ret = apple_msi_domain_alloc(fix->child_domain, 0, 0, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(fix->msi.bitmap,
					     APPLE_MSI_TEST_NVECS));
	KUNIT_EXPECT_EQ(test, fix->parent.alloc_count, 0U);

	/*
	 * Non-power-of-two counts would over-allocate order_base_2(nr_irqs)
	 * bits and leak the tail bits when freed one IRQ at a time.
	 */
	virq = irq_domain_alloc_irqs(fix->child_domain, 3, NUMA_NO_NODE, NULL);
	if (virq > 0)
		irq_domain_free_irqs(virq, 3);
	KUNIT_EXPECT_EQ(test, virq, -EINVAL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(fix->msi.bitmap,
					     APPLE_MSI_TEST_NVECS));
	KUNIT_EXPECT_EQ(test, fix->parent.alloc_count, 0U);
}

static void apple_msi_domain_alloc_short_fwspec_test(struct kunit *test)
{
	struct apple_msi_test_fixture *fix = apple_msi_test_setup(test);
	int virq;

	/*
	 * Occupy slot 0 so hwirq=1 would mutate fwspec.param[-1] (param_count)
	 * from 1 to 2 if param_count < 2 is not rejected before indexing.
	 */
	set_bit(0, fix->msi.bitmap);
	fix->msi.fwspec.param_count = 1;

	virq = irq_domain_alloc_irqs(fix->child_domain, 1, NUMA_NO_NODE, NULL);
	if (virq > 0)
		irq_domain_free_irqs(virq, 1);
	KUNIT_EXPECT_EQ(test, virq, -EINVAL);
	KUNIT_EXPECT_EQ(test, bitmap_weight(fix->msi.bitmap,
					    APPLE_MSI_TEST_NVECS), 1U);
	KUNIT_EXPECT_EQ(test, fix->parent.alloc_count, 0U);
}

static void apple_msi_validate_config_test(struct kunit *test)
{
	struct irq_fwspec fwspec = {
		.param_count = 3,
		.param = { 0, APPLE_MSI_TEST_BASE_IRQ, IRQ_TYPE_EDGE_RISING },
	};

	/* Valid T8142 configuration: 32 vectors within an 0x8000 port window. */
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec, 32, 0x8000), 0);
	/* Exact fit at end of port window: PORT_MSIMAP + 32 * 4 = 0x3880. */
	KUNIT_EXPECT_EQ(test,
			apple_msi_validate_config(&fwspec, 32,
						  PORT_MSIMAP + 32 * sizeof(u32)),
			0);

	/* Zero vectors or vectors overlapping PORT_MSIMAP_ENABLE bit. */
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec, 0, 0x8000),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			apple_msi_validate_config(&fwspec, PORT_MSIMAP_ENABLE,
						  RESOURCE_SIZE_MAX),
			-EINVAL);

	/* Port MMIO window too small for PORT_MSIMAP + 4 * nvecs. */
	KUNIT_EXPECT_EQ(test,
			apple_msi_validate_config(&fwspec, 32,
						  PORT_MSIMAP + 32 * sizeof(u32) - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			apple_msi_validate_config(&fwspec, 1, PORT_MSIMAP),
			-EINVAL);

	/* Short or oversized fwspec param_count. */
	fwspec.param_count = 1;
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec, 32, 0x8000),
			-EINVAL);
	fwspec.param_count = IRQ_DOMAIN_IRQ_SPEC_PARAMS + 1;
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec, 32, 0x8000),
			-EINVAL);

	/* Parent AIC interrupt number range wraparound. */
	fwspec.param_count = 3;
	fwspec.param[1] = U32_MAX - 10;
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec, 32, 0x8000),
			-EINVAL);
}

static struct kunit_case apple_msi_test_cases[] = {
	KUNIT_CASE(apple_msi_domain_free_frees_parent_test),
	KUNIT_CASE(apple_msi_domain_multi_msi_recycle_test),
	KUNIT_CASE(apple_msi_domain_alloc_invalid_nr_irqs_test),
	KUNIT_CASE(apple_msi_domain_alloc_short_fwspec_test),
	KUNIT_CASE(apple_msi_validate_config_test),
	{}
};

static struct kunit_suite apple_msi_test_suite = {
	.name = "pcie-apple-msi",
	.test_cases = apple_msi_test_cases,
};

kunit_test_suite(apple_msi_test_suite);
#endif
