// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit test for INTx routing through PCI bridges to a root port that is both
 * the interrupt controller and the interrupt-map for the pins behind it.
 *
 * The devices only exist in the config space below:
 *
 *  00:00.0 root port, the only device with a node in the device tree
 *  `- 01:00.0 bridge
 *     01:04.x endpoint, behind no bridge
 *     `- 02:01.0 bridge
 *        02:00.x endpoint, behind one bridge
 *        `- 03:02.0 bridge
 *           03:00.x endpoint, behind two bridges
 *           `- 04:00.x endpoint, behind three bridges
 *
 * Functions 0 to 3 of each endpoint use INTA to INTD.
 */
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_pci.h>
#include <linux/pci.h>

#include <kunit/resource.h>
#include <kunit/test.h>

#define PORT_PHANDLE	0x70636965

struct of_irq_test {
	struct of_changeset cset;
	struct device_node *host;
	struct device_node *port;
	struct irq_domain *domain;
	struct pci_host_bridge *bridge;
};

static bool of_irq_test_is_bridge(unsigned int bus, unsigned int devfn)
{
	static const unsigned int devfns[] = {
		PCI_DEVFN(0, 0), PCI_DEVFN(0, 0), PCI_DEVFN(1, 0), PCI_DEVFN(2, 0),
	};

	return bus < ARRAY_SIZE(devfns) && devfn == devfns[bus];
}

static bool of_irq_test_is_endpoint(unsigned int bus, unsigned int devfn)
{
	return bus >= 1 && bus <= 4 && PCI_FUNC(devfn) < 4 &&
	       PCI_SLOT(devfn) == (bus == 1 ? 4 : 0);
}

static u32 of_irq_test_config(unsigned int bus, unsigned int devfn, int reg)
{
	bool bridge = of_irq_test_is_bridge(bus, devfn);

	if (!bridge && !of_irq_test_is_endpoint(bus, devfn))
		return ~0;

	switch (reg) {
	case PCI_VENDOR_ID:
		return 0x0001fffe;
	case PCI_CLASS_REVISION:
		return (bridge ? PCI_CLASS_BRIDGE_PCI : PCI_CLASS_NOT_DEFINED) << 16;
	case PCI_CACHE_LINE_SIZE:
		return (bridge ? PCI_HEADER_TYPE_BRIDGE : PCI_HEADER_TYPE_MFD) << 16;
	case PCI_PRIMARY_BUS:
		return bridge ? 4 << 16 | (bus + 1) << 8 | bus : 0;
	case PCI_INTERRUPT_LINE:
		return bridge ? 0 : (PCI_FUNC(devfn) + 1) << 8;
	default:
		return 0;
	}
}

static int of_irq_test_read(struct pci_bus *bus, unsigned int devfn, int where,
			    int size, u32 *val)
{
	*val = of_irq_test_config(bus->number, devfn, where & ~3);
	*val >>= (where & 3) * 8;
	if (size < 4)
		*val &= BIT(size * 8) - 1;

	return PCIBIOS_SUCCESSFUL;
}

static int of_irq_test_write(struct pci_bus *bus, unsigned int devfn, int where,
			     int size, u32 val)
{
	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops of_irq_test_pci_ops = {
	.read = of_irq_test_read,
	.write = of_irq_test_write,
};

static int of_irq_test_domain_map(struct irq_domain *domain, unsigned int virq,
				  irq_hw_number_t hwirq)
{
	irq_set_chip_and_handler(virq, &dummy_irq_chip, handle_simple_irq);
	return 0;
}

static const struct irq_domain_ops of_irq_test_domain_ops = {
	.map = of_irq_test_domain_map,
	.xlate = irq_domain_xlate_onecell,
};

static void of_irq_test_destroy_changeset(void *cset)
{
	of_changeset_destroy(cset);
}

static void of_irq_test_remove_nodes(void *data)
{
	struct of_irq_test *priv = data;

	of_node_set_flag(priv->host, OF_DYNAMIC);
	of_node_set_flag(priv->port, OF_DYNAMIC);
	of_changeset_revert(&priv->cset);
}

static void of_irq_test_remove_domain(void *domain)
{
	irq_domain_remove(domain);
}

static void of_irq_test_free_bridge(void *bridge)
{
	pci_free_host_bridge(bridge);
}

static void of_irq_test_remove_bus(void *bus)
{
	pci_lock_rescan_remove();
	pci_stop_root_bus(bus);
	pci_remove_root_bus(bus);
	pci_unlock_rescan_remove();
}

/* The same properties as the root ports in arch/arm64/boot/dts/apple/ */
static int of_irq_test_add_nodes(struct of_irq_test *priv)
{
	static const u32 reg[5];
	static const u32 mask[] = { 0, 0, 0, 7 };
	static const u32 map[] = {
		0, 0, 0, 1, PORT_PHANDLE, 0, 0, 0, 0,
		0, 0, 0, 2, PORT_PHANDLE, 0, 0, 0, 1,
		0, 0, 0, 3, PORT_PHANDLE, 0, 0, 0, 2,
		0, 0, 0, 4, PORT_PHANDLE, 0, 0, 0, 3,
	};
	struct of_changeset *cset = &priv->cset;

	priv->host = of_changeset_create_node(cset, of_root, "pcie-kunit");
	if (!priv->host)
		return -ENOMEM;

	priv->port = of_changeset_create_node(cset, priv->host, "pci@0,0");
	if (!priv->port)
		return -ENOMEM;

	return of_changeset_add_prop_u32(cset, priv->host, "#address-cells", 3) ?:
	       of_changeset_add_prop_u32(cset, priv->host, "#size-cells", 2) ?:
	       of_changeset_add_prop_u32_array(cset, priv->port, "reg", reg, ARRAY_SIZE(reg)) ?:
	       of_changeset_add_prop_u32(cset, priv->port, "#address-cells", 3) ?:
	       of_changeset_add_prop_u32(cset, priv->port, "#size-cells", 2) ?:
	       of_changeset_add_prop_bool(cset, priv->port, "interrupt-controller") ?:
	       of_changeset_add_prop_u32(cset, priv->port, "#interrupt-cells", 1) ?:
	       of_changeset_add_prop_u32_array(cset, priv->port, "interrupt-map-mask",
					       mask, ARRAY_SIZE(mask)) ?:
	       of_changeset_add_prop_u32_array(cset, priv->port, "interrupt-map",
					       map, ARRAY_SIZE(map));
}

static int of_irq_test_init(struct kunit *test)
{
	struct of_irq_test *priv;
	struct device_node *np;
	int ret;

	if (!of_root)
		kunit_skip(test, "no device tree to add the test nodes to");

	priv = kunit_kzalloc(test, sizeof(*priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, priv);
	test->priv = priv;

	np = of_find_node_by_phandle(PORT_PHANDLE);
	of_node_put(np);
	KUNIT_ASSERT_NULL(test, np);

	of_changeset_init(&priv->cset);
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, of_irq_test_destroy_changeset,
							   &priv->cset));
	KUNIT_ASSERT_EQ(test, 0, of_irq_test_add_nodes(priv));
	KUNIT_ASSERT_EQ(test, 0, of_changeset_apply(&priv->cset));
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, of_irq_test_remove_nodes, priv));
	priv->port->phandle = PORT_PHANDLE;

	/* Pass for firmware's nodes: the PCI core removes dynamic ones itself. */
	of_node_clear_flag(priv->host, OF_DYNAMIC);
	of_node_clear_flag(priv->port, OF_DYNAMIC);

	priv->domain = irq_domain_create_linear(of_fwnode_handle(priv->port), PCI_NUM_INTX,
						&of_irq_test_domain_ops, NULL);
	KUNIT_ASSERT_NOT_NULL(test, priv->domain);
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, of_irq_test_remove_domain,
							   priv->domain));

	priv->bridge = pci_alloc_host_bridge(0);
	KUNIT_ASSERT_NOT_NULL(test, priv->bridge);
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, of_irq_test_free_bridge,
							   priv->bridge));
	priv->bridge->dev.of_node = priv->host;
	priv->bridge->ops = &of_irq_test_pci_ops;

	pci_lock_rescan_remove();
	ret = pci_scan_root_bus_bridge(priv->bridge);
	if (!ret)
		pci_bus_add_devices(priv->bridge->bus);
	pci_unlock_rescan_remove();
	KUNIT_ASSERT_EQ(test, 0, ret);

	return kunit_add_action_or_reset(test, of_irq_test_remove_bus, priv->bridge->bus);
}

struct of_irq_test_param {
	const char *desc;
	unsigned int bus;
	unsigned int slot;
	int hwirq[PCI_NUM_INTX];
};

/* Each bridge passes on the pins of the device in slot n rotated by n. */
static const struct of_irq_test_param of_irq_test_params[] = {
	{ "behind no bridge",		1, 4, { 0, 1, 2, 3 } },
	{ "behind one bridge",		2, 0, { 0, 1, 2, 3 } },
	{ "behind two bridges",		3, 0, { 1, 2, 3, 0 } },
	{ "behind three bridges",	4, 0, { 3, 0, 1, 2 } },
};

KUNIT_ARRAY_PARAM_DESC(of_irq_test, of_irq_test_params, desc);

static void of_irq_test_intx(struct kunit *test)
{
	const struct of_irq_test_param *param = test->param_value;
	struct of_irq_test *priv = test->priv;
	int domain_nr = pci_domain_nr(priv->bridge->bus);

	for (int i = 0; i < PCI_NUM_INTX; i++) {
		struct irq_data *data;
		struct pci_dev *pdev;
		int hwirq = -1;
		int virq;

		pdev = pci_get_domain_bus_and_slot(domain_nr, param->bus,
						   PCI_DEVFN(param->slot, i));
		KUNIT_ASSERT_NOT_NULL(test, pdev);

		/* With generated nodes, the routing is in their interrupt-map. */
		KUNIT_EXPECT_EQ(test,
				of_property_present(pdev->bus->self->dev.of_node, "interrupt-map"),
				param->bus == 1 || IS_ENABLED(CONFIG_PCI_DYNAMIC_OF_NODES));

		virq = of_irq_parse_and_map_pci(pdev, 0, 0);
		pci_dev_put(pdev);

		data = irq_domain_get_irq_data(priv->domain, virq);
		if (data)
			hwirq = data->hwirq;
		irq_dispose_mapping(virq);

		KUNIT_EXPECT_EQ_MSG(test, hwirq, param->hwirq[i], "INT%c", 'A' + i);
	}
}

static struct kunit_case of_irq_test_cases[] = {
	KUNIT_CASE_PARAM(of_irq_test_intx, of_irq_test_gen_params),
	{}
};

static struct kunit_suite of_irq_test_suite = {
	.name = "pci-of-irq",
	.init = of_irq_test_init,
	.test_cases = of_irq_test_cases,
};

kunit_test_suite(of_irq_test_suite);

MODULE_DESCRIPTION("KUnit test for PCI INTx routing in the device tree");
MODULE_LICENSE("GPL");
