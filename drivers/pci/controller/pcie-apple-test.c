// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for Apple PCIe host bridge sleep-recovery teardown and
 * quiesce ordering. Included by pcie-apple.c when CONFIG_PCIE_APPLE_KUNIT_TEST
 * is enabled.
 */

#include <kunit/test.h>

static void apple_pcie_test_noop_work(struct work_struct *work)
{
}

static int apple_pcie_test_pm_notify(struct notifier_block *nb,
				     unsigned long action, void *data)
{
	return NOTIFY_DONE;
}

static void apple_pcie_test_unregister_pm(void *data)
{
	struct notifier_block *nb = data;

	unregister_pm_notifier(nb);
}

static void apple_pcie_remove_quiesces_neo_sleep_test(struct kunit *test)
{
	struct apple_pcie *pcie;
	struct apple_pcie_neo_cold *cold;

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	cold = kunit_kzalloc(test, sizeof(*cold), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cold);

	pcie->neo_cold = cold;
	INIT_WORK(&pcie->neo_radio_work, apple_pcie_test_noop_work);
	INIT_WORK(&pcie->neo_recover_work, apple_pcie_test_noop_work);
	pcie->neo_pm_nb.notifier_call = apple_pcie_test_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&pcie->neo_pm_nb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_test_unregister_pm,
							&pcie->neo_pm_nb), 0);

	pcie->neo_fn_state[0] = kzalloc(16, GFP_KERNEL);
	pcie->neo_fn_state[1] = kzalloc(16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie->neo_fn_state[0]);
	KUNIT_ASSERT_NOT_NULL(test, pcie->neo_fn_state[1]);

	apple_pcie_quiesce_sleep(pcie, true);

	KUNIT_EXPECT_NULL(test, pcie->neo_cold);
	KUNIT_EXPECT_NULL(test, pcie->neo_pm_nb.notifier_call);
	if (IS_ENABLED(CONFIG_PM_SLEEP))
		KUNIT_EXPECT_EQ(test, unregister_pm_notifier(&pcie->neo_pm_nb), -ENOENT);
	KUNIT_EXPECT_NULL(test, pcie->neo_fn_state[0]);
	KUNIT_EXPECT_NULL(test, pcie->neo_fn_state[1]);
	KUNIT_EXPECT_FALSE(test, queue_work(system_highpri_wq, &pcie->neo_radio_work));
	KUNIT_EXPECT_FALSE(test, queue_work(system_dfl_wq, &pcie->neo_recover_work));
}

static void apple_pcie_remove_quiesces_t6050_sleep_test(struct kunit *test)
{
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);

	pcie->t6050_port = port;
	INIT_WORK(&pcie->t6050_unpark_work, apple_pcie_test_noop_work);
	pcie->t6050_pm_nb.notifier_call = apple_pcie_test_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&pcie->t6050_pm_nb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_test_unregister_pm,
							&pcie->t6050_pm_nb), 0);

	apple_pcie_quiesce_sleep(pcie, true);

	KUNIT_EXPECT_NULL(test, pcie->t6050_pm_nb.notifier_call);
	if (IS_ENABLED(CONFIG_PM_SLEEP))
		KUNIT_EXPECT_EQ(test, unregister_pm_notifier(&pcie->t6050_pm_nb), -ENOENT);
	KUNIT_EXPECT_FALSE(test, queue_work(system_freezable_wq, &pcie->t6050_unpark_work));
}

static void apple_pcie_shutdown_quiesces_sleep_works_test(struct kunit *test)
{
	struct apple_pcie *pcie;
	struct apple_pcie_neo_cold *cold;
	struct apple_pcie_port *port;

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	cold = kunit_kzalloc(test, sizeof(*cold), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cold);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);

	pcie->neo_cold = cold;
	pcie->t6050_port = port;
	INIT_WORK(&pcie->neo_radio_work, apple_pcie_test_noop_work);
	INIT_WORK(&pcie->neo_recover_work, apple_pcie_test_noop_work);
	INIT_WORK(&pcie->t6050_unpark_work, apple_pcie_test_noop_work);

	pcie->neo_pm_nb.notifier_call = apple_pcie_test_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&pcie->neo_pm_nb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_test_unregister_pm,
							&pcie->neo_pm_nb), 0);

	pcie->t6050_pm_nb.notifier_call = apple_pcie_test_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&pcie->t6050_pm_nb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_test_unregister_pm,
							&pcie->t6050_pm_nb), 0);

	apple_pcie_quiesce_sleep(pcie, false);

	KUNIT_EXPECT_FALSE(test, queue_work(system_highpri_wq, &pcie->neo_radio_work));
	KUNIT_EXPECT_FALSE(test, queue_work(system_dfl_wq, &pcie->neo_recover_work));
	KUNIT_EXPECT_FALSE(test, queue_work(system_freezable_wq, &pcie->t6050_unpark_work));
	/* Shutdown keeps PM notifier state intact until device remove. */
	KUNIT_EXPECT_PTR_EQ(test, pcie->neo_pm_nb.notifier_call, &apple_pcie_test_pm_notify);
	KUNIT_EXPECT_PTR_EQ(test, pcie->t6050_pm_nb.notifier_call, &apple_pcie_test_pm_notify);
}

static void apple_pcie_radio_sleep_managed_test(struct kunit *test)
{
	struct device *non_pci, *host;
	struct pci_host_bridge *bridge;
	struct pci_bus *root_bus, *child_bus;
	struct pci_dev *pdev;
	struct device_node *host_np;
	struct property *managed_prop;

	non_pci = kunit_kzalloc(test, sizeof(*non_pci), GFP_KERNEL);
	host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	bridge = kunit_kzalloc(test, sizeof(*bridge), GFP_KERNEL);
	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	child_bus = kunit_kzalloc(test, sizeof(*child_bus), GFP_KERNEL);
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	host_np = kunit_kzalloc(test, sizeof(*host_np), GFP_KERNEL);
	managed_prop = kunit_kzalloc(test, sizeof(*managed_prop), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, non_pci);
	KUNIT_ASSERT_NOT_NULL(test, host);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	KUNIT_ASSERT_NOT_NULL(test, child_bus);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, host_np);
	KUNIT_ASSERT_NOT_NULL(test, managed_prop);
	managed_prop->name = "apple,managed-sids";

	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(NULL));
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(non_pci));

	pdev->dev.bus = &pci_bus_type;
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(&pdev->dev));

	pdev->bus = child_bus;
	child_bus->parent = root_bus;
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(&pdev->dev));

	root_bus->bridge = &bridge->dev;
	bridge->dev.parent = host;
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(&pdev->dev));

	host->of_node = host_np;
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(&pdev->dev));

	host_np->properties = managed_prop;
	KUNIT_EXPECT_TRUE(test, apple_radio_sleep_managed(&pdev->dev));
	/* Outside an active sleep transaction, owned stays false while managed is true. */
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_owned(&pdev->dev));
}

static void apple_pcie_adopted_link_up_test(struct kunit *test)
{
	/* CLKREQ#-capable port: L0 and ASPM L1/L1.2 (BUSY set) are live; L2 or UP=0 are not. */
	KUNIT_EXPECT_TRUE(test, apple_pcie_adopted_link_up(true, PORT_LINKSTS_UP));
	KUNIT_EXPECT_TRUE(test, apple_pcie_adopted_link_up(true, PORT_LINKSTS_UP |
								 PORT_LINKSTS_BUSY));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(true, PORT_LINKSTS_UP |
								  PORT_LINKSTS_L2));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(true, 0));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(true, PORT_LINKSTS_BUSY));

	/* Non-CLKREQ# port preserves the stricter UP-without-BUSY check. */
	KUNIT_EXPECT_TRUE(test, apple_pcie_adopted_link_up(false, PORT_LINKSTS_UP));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(false, PORT_LINKSTS_UP |
								   PORT_LINKSTS_BUSY));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(false, 0));
}

static void apple_pcie_is_t6050_n1_control_test(struct kunit *test)
{
	struct pci_dev *dev;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);

	dev->vendor = PCI_VENDOR_ID_APPLE;
	dev->device = 0x1900;
	KUNIT_EXPECT_TRUE(test, apple_pcie_is_t6050_n1_control(dev));

	dev->device = 0x1901;
	KUNIT_EXPECT_TRUE(test, apple_pcie_is_t6050_n1_control(dev));

	dev->device = 0x1902;
	KUNIT_EXPECT_FALSE(test, apple_pcie_is_t6050_n1_control(dev));

	dev->vendor = 0x17a0;
	dev->device = 0x9755;
	KUNIT_EXPECT_FALSE(test, apple_pcie_is_t6050_n1_control(dev));

	dev->vendor = 0x1234;
	dev->device = 0x1900;
	KUNIT_EXPECT_FALSE(test, apple_pcie_is_t6050_n1_control(dev));
}

static void apple_pcie_pme_turn_off_offset_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103 = NULL, *fallback = NULL, *t8152 = NULL;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t8103-pcie"))
			t8103 = id->data;
		else if (!strcmp(id->compatible, "apple,pcie"))
			fallback = id->data;
		else if (!strcmp(id->compatible, "apple,t8152-pcie"))
			t8152 = id->data;
	}

	KUNIT_ASSERT_NOT_NULL(test, t8103);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_ASSERT_NOT_NULL(test, t8152);
	KUNIT_EXPECT_EQ(test, t8103->port_pme_turn_off, PORT_T8103_PME_TURN_OFF);
	KUNIT_EXPECT_EQ(test, fallback->port_pme_turn_off, PORT_T8103_PME_TURN_OFF);
	KUNIT_EXPECT_EQ(test, t8103->port_pme_turn_off, 0x0008cU);
	KUNIT_EXPECT_EQ(test, t8152->port_pme_turn_off, PORT_PME_TURN_OFF);
	KUNIT_EXPECT_EQ(test, t8152->port_pme_turn_off, 0x00088U);
}

static void apple_pcie_t8103_s2r_noirq_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103 = NULL, *t6000 = NULL, *fallback = NULL;
	int t8103_idx = -1, t6000_idx = -1, fallback_idx = -1, i = 0;

	for (id = apple_pcie_of_match; id->compatible[0]; id++, i++) {
		if (!strcmp(id->compatible, "apple,t8103-pcie")) {
			t8103 = id->data;
			t8103_idx = i;
		} else if (!strcmp(id->compatible, "apple,t6000-pcie")) {
			t6000 = id->data;
			t6000_idx = i;
		} else if (!strcmp(id->compatible, "apple,pcie")) {
			fallback = id->data;
			fallback_idx = i;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t8103);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_ASSERT_NOT_NULL(test, t6000);
	KUNIT_EXPECT_LT(test, t8103_idx, fallback_idx);
	KUNIT_EXPECT_LT(test, t6000_idx, fallback_idx);
	KUNIT_EXPECT_PTR_EQ(test, t6000, t8103);
	KUNIT_EXPECT_TRUE(test, t8103->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, fallback->s2r_noirq);
	KUNIT_EXPECT_EQ(test, t8103->phy_lane_ctl, fallback->phy_lane_ctl);
	KUNIT_EXPECT_EQ(test, t8103->port_msiaddr, fallback->port_msiaddr);
	KUNIT_EXPECT_EQ(test, t8103->port_refclk, fallback->port_refclk);
	KUNIT_EXPECT_EQ(test, t8103->port_perst, fallback->port_perst);
	KUNIT_EXPECT_EQ(test, t8103->port_pme_turn_off, fallback->port_pme_turn_off);
	KUNIT_EXPECT_EQ(test, t8103->port_rid2sid, fallback->port_rid2sid);
	KUNIT_EXPECT_EQ(test, t8103->max_rid2sid, fallback->max_rid2sid);
}

static void apple_pcie_t8112_s2r_noirq_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103 = NULL, *t8112 = NULL, *fallback = NULL;
	int t8112_idx = -1, fallback_idx = -1, i = 0;

	for (id = apple_pcie_of_match; id->compatible[0]; id++, i++) {
		if (!strcmp(id->compatible, "apple,t8103-pcie")) {
			t8103 = id->data;
		} else if (!strcmp(id->compatible, "apple,t8112-pcie")) {
			t8112 = id->data;
			t8112_idx = i;
		} else if (!strcmp(id->compatible, "apple,pcie")) {
			fallback = id->data;
			fallback_idx = i;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t8103);
	KUNIT_ASSERT_NOT_NULL(test, t8112);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_EXPECT_LT(test, t8112_idx, fallback_idx);
	KUNIT_EXPECT_PTR_EQ(test, t8112, t8103);
	KUNIT_EXPECT_TRUE(test, t8112->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, fallback->s2r_noirq);
	KUNIT_EXPECT_EQ(test, t8112->phy_lane_ctl, fallback->phy_lane_ctl);
	KUNIT_EXPECT_EQ(test, t8112->port_msiaddr, fallback->port_msiaddr);
	KUNIT_EXPECT_EQ(test, t8112->port_refclk, fallback->port_refclk);
	KUNIT_EXPECT_EQ(test, t8112->port_perst, fallback->port_perst);
	KUNIT_EXPECT_EQ(test, t8112->port_pme_turn_off, fallback->port_pme_turn_off);
	KUNIT_EXPECT_EQ(test, t8112->port_rid2sid, fallback->port_rid2sid);
	KUNIT_EXPECT_EQ(test, t8112->max_rid2sid, fallback->max_rid2sid);
}

static void apple_pcie_t8103_pciec_s2idle_hold_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103_pciec = NULL;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t8103-pciec")) {
			t8103_pciec = id->data;
			break;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t8103_pciec);
	KUNIT_EXPECT_TRUE(test, t8103_pciec->tunneled);
	KUNIT_EXPECT_FALSE(test, t8103_pciec->tunnel_intr2axi);
	KUNIT_EXPECT_TRUE(test, t8103_pciec->s2idle_hold_domain);
}

static void apple_pcie_hib_l1ss_locking_test(struct kunit *test)
{
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;
	struct pci_bus *root_bus;
	struct pci_dev *parent, *child;
	struct apple_pcie_hib_l1ss *saved, *link_saved;
	struct apple_pcie_l1ss_restore_ctx ctx = {};
	struct hw_info hw = { .host_resumes_dart = true };

	bridge = kunit_kzalloc(test, sizeof(*bridge) + sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	pcie = pci_host_bridge_priv(bridge);
	INIT_LIST_HEAD(&pcie->ports);
	INIT_LIST_HEAD(&pcie->hib_l1ss);
	INIT_LIST_HEAD(&pcie->hib_l1ss_pending);
	INIT_LIST_HEAD(&pcie->hib_l1ss_rpm);
	mutex_init(&pcie->hib_l1ss_lock);
	INIT_WORK(&pcie->hib_l1ss_work, apple_pcie_test_noop_work);
	pcie->hw = &hw;

	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	parent = kunit_kzalloc(test, sizeof(*parent), GFP_KERNEL);
	child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, parent);
	KUNIT_ASSERT_NOT_NULL(test, child);
	device_initialize(&parent->dev);
	device_initialize(&child->dev);
	parent->bus = root_bus;
	parent->devfn = PCI_DEVFN(2, 0);
	parent->current_state = PCI_D3cold;
	child->current_state = PCI_D3cold;

	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);
	port->idx = 2;
	port->hib_retrained = true;
	list_add_tail(&port->entry, &pcie->ports);

	/*
	 * apple_pcie_hib_links_no_l1_2() clears L1.2 bits on retrained root
	 * port snapshots while holding hib_l1ss_lock.
	 */
	link_saved = kzalloc_obj(*link_saved);
	KUNIT_ASSERT_NOT_NULL(test, link_saved);
	link_saved->pcie = pcie;
	link_saved->parent = pci_dev_get(parent);
	link_saved->child = pci_dev_get(child);
	link_saved->pl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	link_saved->cl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	list_add_tail(&link_saved->entry, &pcie->hib_l1ss);

	apple_pcie_hib_links_no_l1_2(pcie);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&pcie->hib_l1ss_lock));
	KUNIT_EXPECT_EQ(test, link_saved->pl_ctl1 & PCI_L1SS_CTL1_L1_2_MASK, 0U);
	KUNIT_EXPECT_EQ(test, link_saved->cl_ctl1 & PCI_L1SS_CTL1_L1_2_MASK, 0U);
	KUNIT_EXPECT_EQ(test, link_saved->pl_ctl1,
			(u32)(PCI_L1SS_CTL1_PCIPM_L1_1 | PCI_L1SS_CTL1_ASPM_L1_1));
	KUNIT_EXPECT_EQ(test, link_saved->cl_ctl1,
			(u32)(PCI_L1SS_CTL1_PCIPM_L1_1 | PCI_L1SS_CTL1_ASPM_L1_1));
	KUNIT_EXPECT_TRUE(test, port->l1_2_off);
	KUNIT_EXPECT_FALSE(test, port->hib_retrained);

	/*
	 * apple_pcie_hib_retain_failed() publishes @saved onto hib_l1ss_pending
	 * and never dereferences @saved after releasing hib_l1ss_lock.
	 */
	saved = kzalloc_obj(*saved);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->pcie = pcie;
	saved->parent = pci_dev_get(parent);
	saved->child = pci_dev_get(child);
	ctx.saved = saved;
	ctx.rollback = true;

	apple_pcie_hib_retain_failed(pcie, saved, &ctx, -EAGAIN);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&pcie->hib_l1ss_lock));
	KUNIT_EXPECT_TRUE(test, ctx.keep_pending);
	KUNIT_EXPECT_TRUE(test, saved->timing_pending);
	KUNIT_EXPECT_TRUE(test, saved->rollback_pending);
	KUNIT_EXPECT_EQ(test, atomic_read(&pcie->hib_l1ss_pending_cnt), 1);

	/* Clean up both records via BUS_NOTIFY_DEL_DEVICE; refs drop back to 1. */
	apple_pcie_hib_l1ss_pci_notify(&pcie->hib_l1ss_pci_nb,
				       BUS_NOTIFY_DEL_DEVICE, &child->dev);
	KUNIT_EXPECT_TRUE(test, list_empty(&pcie->hib_l1ss));
	KUNIT_EXPECT_TRUE(test, list_empty(&pcie->hib_l1ss_pending));
	KUNIT_EXPECT_EQ(test, atomic_read(&pcie->hib_l1ss_pending_cnt), 0);
}

#define TEST_L1SS_CAP	0x200
#define TEST_PCIE_CAP	0x80

struct apple_pcie_test_cfg {
	u32 ctl1;
	u16 lnkctl;
	unsigned int writes;
};

/* A two-function endpoint after its warm reset: only function 0 answers. */
static int apple_pcie_test_cfg_read(struct pci_bus *bus, unsigned int devfn,
				    int where, int size, u32 *val)
{
	struct apple_pcie_test_cfg *cfg = bus->sysdata;

	if (PCI_FUNC(devfn))
		*val = size == 2 ? U16_MAX : U32_MAX;
	else if (where == TEST_L1SS_CAP + PCI_L1SS_CTL1)
		*val = cfg->ctl1;
	else if (where == TEST_PCIE_CAP + PCI_EXP_LNKCTL)
		*val = cfg->lnkctl;
	else
		*val = 0;
	return PCIBIOS_SUCCESSFUL;
}

static int apple_pcie_test_cfg_write(struct pci_bus *bus, unsigned int devfn,
				     int where, int size, u32 val)
{
	struct apple_pcie_test_cfg *cfg = bus->sysdata;

	cfg->writes++;
	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops apple_pcie_test_cfg_ops = {
	.read = apple_pcie_test_cfg_read,
	.write = apple_pcie_test_cfg_write,
};

static struct pci_dev *apple_pcie_test_fn(struct kunit *test, struct pci_bus *bus,
					  unsigned int devfn, int type)
{
	struct pci_dev *pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	pdev->bus = bus;
	pdev->devfn = devfn;
	pdev->l1ss = TEST_L1SS_CAP;
	pdev->pcie_cap = TEST_PCIE_CAP;
	pdev->pcie_flags_reg = FIELD_PREP(PCI_EXP_FLAGS_TYPE, type) | 2;
	pdev->error_state = pci_channel_io_normal;
	list_add_tail(&pdev->bus_list, &bus->devices);
	return pdev;
}

/*
 * A dark wake suspends again with the first sleep's L1SS restore still pending
 * and the endpoint's other functions not answering. L1SS is already off then,
 * so the second teardown takes the record over without reading them.
 */
static void apple_pcie_l1ss_dark_resuspend_test(struct kunit *test)
{
	struct apple_pcie_test_cfg cfg = { .lnkctl = PCI_EXP_LNKCTL_ASPM_L1 };
	struct apple_pcie_l1ss_disable_hw_ctx *dhw;
	struct apple_pcie_hib_l1ss *saved;
	struct pci_bus *root_bus, *bus;

	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	dhw = kunit_kzalloc(test, sizeof(*dhw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	KUNIT_ASSERT_NOT_NULL(test, dhw);
	INIT_LIST_HEAD(&root_bus->devices);
	INIT_LIST_HEAD(&bus->devices);
	root_bus->ops = &apple_pcie_test_cfg_ops;
	bus->ops = &apple_pcie_test_cfg_ops;
	root_bus->sysdata = &cfg;
	bus->sysdata = &cfg;

	saved->parent = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(0, 0),
					   PCI_EXP_TYPE_ROOT_PORT);
	saved->parent->subordinate = bus;
	saved->child = apple_pcie_test_fn(test, bus, PCI_DEVFN(0, 0),
					  PCI_EXP_TYPE_ENDPOINT);
	apple_pcie_test_fn(test, bus, PCI_DEVFN(0, 1), PCI_EXP_TYPE_ENDPOINT);
	dhw->saved = saved;

	/* L1SS on: a teardown needs Link Control of every function. */
	cfg.ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), -EIO);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);

	/* Off already, with the first sleep's record pending. */
	cfg.ctl1 = 0;
	dhw->pend_has_timing = true;
	dhw->pend.pl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	dhw->pend.cl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	dhw->pend.pl_ctl2 = 0x28;
	dhw->pend.cl_ctl2 = 0x29;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), 0);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);
	KUNIT_EXPECT_TRUE(test, saved->active);
	KUNIT_EXPECT_TRUE(test, saved->hw_cleared);
	KUNIT_EXPECT_EQ(test, saved->pl_ctl1, (u32)PCI_L1SS_CTL1_L1SS_MASK);
	KUNIT_EXPECT_EQ(test, saved->cl_ctl1, (u32)PCI_L1SS_CTL1_L1SS_MASK);
	KUNIT_EXPECT_EQ(test, saved->pl_ctl2, 0x28U);
	KUNIT_EXPECT_EQ(test, saved->cl_ctl2, 0x29U);
}

struct apple_pcie_test_link_pm_rec {
	unsigned int calls;
	struct pci_dev *last_dev;
	int last_state;
	int ret;
};

static struct apple_pcie_test_link_pm_rec *apple_pcie_test_link_pm_cur;

static int apple_pcie_test_disable_link_state(struct pci_dev *pdev, int state)
{
	struct apple_pcie_test_link_pm_rec *rec = apple_pcie_test_link_pm_cur;

	rec->calls++;
	rec->last_dev = pdev;
	rec->last_state = state;
	return rec->ret;
}

static void apple_pcie_test_restore_link_pm_fn(void *data)
{
	apple_pcie_disable_link_state_fn = data;
	apple_pcie_test_link_pm_cur = NULL;
}

static void apple_pcie_t8140_link_pm_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8140 = NULL, *t6050 = NULL, *t8103 = NULL;
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct pci_bus *root_bus, *bus;
	struct pci_dev *root, *ep;
	struct apple_pcie_test_link_pm_rec rec = {};
#ifdef CONFIG_PM
	int usage_before;
#endif

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t8140-pcie"))
			t8140 = id->data;
		else if (!strcmp(id->compatible, "apple,t6050-pcie"))
			t6050 = id->data;
		else if (!strcmp(id->compatible, "apple,t8103-pcie"))
			t8103 = id->data;
	}
	KUNIT_ASSERT_NOT_NULL(test, t8140);
	KUNIT_ASSERT_NOT_NULL(test, t6050);
	KUNIT_ASSERT_NOT_NULL(test, t8103);

	bridge = kunit_kzalloc(test, sizeof(*bridge) + sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	pcie = pci_host_bridge_priv(bridge);

	pcie->hw = t8103;
	KUNIT_EXPECT_FALSE(test, apple_pcie_needs_pci_notify(pcie));
	pcie->hw = t6050;
	KUNIT_EXPECT_TRUE(test, apple_pcie_needs_pci_notify(pcie));
	pcie->hw = t8140;
	KUNIT_EXPECT_TRUE(test, apple_pcie_needs_pci_notify(pcie));

	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	INIT_LIST_HEAD(&root_bus->devices);
	INIT_LIST_HEAD(&bus->devices);
	root_bus->bridge = &bridge->dev;
	bus->parent = root_bus;

	root = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(0, 0),
				  PCI_EXP_TYPE_ROOT_PORT);
	device_initialize(&root->dev);
	root->subordinate = bus;
	bus->self = root;
	ep = apple_pcie_test_fn(test, bus, PCI_DEVFN(0, 0),
				PCI_EXP_TYPE_ENDPOINT);
	device_initialize(&ep->dev);

#ifdef CONFIG_PCIEASPM
	root->aspm_l0s_support = 1;
	root->aspm_l1_support = 1;
	ep->aspm_l0s_support = 1;
	ep->aspm_l1_support = 1;
#endif

	apple_pcie_test_link_pm_cur = &rec;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_pcie_test_restore_link_pm_fn,
						  apple_pcie_disable_link_state_fn),
			0);
	apple_pcie_disable_link_state_fn = apple_pcie_test_disable_link_state;

	/* Root port addition strips L0s/L1 caps without taking tunnel PM refs. */
#ifdef CONFIG_PM
	usage_before = atomic_read(&root->dev.power.usage_count);
#endif
	KUNIT_EXPECT_EQ(test,
			apple_pcie_tunnel_pci_notify(&pcie->tunnel_pci_nb,
						     BUS_NOTIFY_ADD_DEVICE,
						     &root->dev),
			NOTIFY_OK);
#ifdef CONFIG_PCIEASPM
	KUNIT_EXPECT_EQ(test, (int)root->aspm_l0s_support, 0);
	KUNIT_EXPECT_EQ(test, (int)root->aspm_l1_support, 0);
#endif
#ifdef CONFIG_PM
	KUNIT_EXPECT_EQ(test, atomic_read(&root->dev.power.usage_count), usage_before);
#endif

	/* Endpoint add/del does not touch tunnel runtime PM refs or endpoint caps. */
#ifdef CONFIG_PM
	usage_before = atomic_read(&ep->dev.power.usage_count);
#endif
	KUNIT_EXPECT_EQ(test,
			apple_pcie_tunnel_pci_notify(&pcie->tunnel_pci_nb,
						     BUS_NOTIFY_ADD_DEVICE,
						     &ep->dev),
			NOTIFY_OK);
#ifdef CONFIG_PCIEASPM
	KUNIT_EXPECT_EQ(test, (int)ep->aspm_l0s_support, 1);
	KUNIT_EXPECT_EQ(test, (int)ep->aspm_l1_support, 1);
#endif
#ifdef CONFIG_PM
	KUNIT_EXPECT_EQ(test, atomic_read(&ep->dev.power.usage_count), usage_before);
#endif
	KUNIT_EXPECT_EQ(test,
			apple_pcie_tunnel_pci_notify(&pcie->tunnel_pci_nb,
						     BUS_NOTIFY_DEL_DEVICE,
						     &ep->dev),
			NOTIFY_OK);
#ifdef CONFIG_PM
	KUNIT_EXPECT_EQ(test, atomic_read(&ep->dev.power.usage_count), usage_before);
#endif

	/* Root bus devices are ignored; secondary bus scan disables all link PM. */
	apple_pcie_neo_disable_link_pm_dev(root, true);
	KUNIT_EXPECT_EQ(test, rec.calls, 0U);

	apple_pcie_neo_disable_link_pm(root, true);
	KUNIT_EXPECT_EQ(test, rec.calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, rec.last_dev, ep);
	KUNIT_EXPECT_EQ(test, rec.last_state, PCIE_LINK_STATE_ALL);

	/* Late driver bind re-asserts link PM off before pci_assign_irq()/probe. */
	KUNIT_EXPECT_EQ(test,
			apple_pcie_tunnel_pci_notify(&pcie->tunnel_pci_nb,
						     BUS_NOTIFY_BIND_DRIVER,
						     &ep->dev),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, rec.calls, 2U);
	KUNIT_EXPECT_PTR_EQ(test, rec.last_dev, ep);
	KUNIT_EXPECT_EQ(test, rec.last_state, PCIE_LINK_STATE_ALL);

	/* -EINVAL (no ASPM link state) is tolerated silently without warning. */
	rec.ret = -EINVAL;
	apple_pcie_neo_disable_link_pm_dev(ep, true);
	KUNIT_EXPECT_EQ(test, rec.calls, 3U);
}

static struct kunit_case apple_pcie_sleep_test_cases[] = {
	KUNIT_CASE(apple_pcie_remove_quiesces_neo_sleep_test),
	KUNIT_CASE(apple_pcie_remove_quiesces_t6050_sleep_test),
	KUNIT_CASE(apple_pcie_shutdown_quiesces_sleep_works_test),
	KUNIT_CASE(apple_pcie_radio_sleep_managed_test),
	KUNIT_CASE(apple_pcie_adopted_link_up_test),
	KUNIT_CASE(apple_pcie_is_t6050_n1_control_test),
	KUNIT_CASE(apple_pcie_pme_turn_off_offset_test),
	KUNIT_CASE(apple_pcie_t8103_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t8112_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t8103_pciec_s2idle_hold_test),
	KUNIT_CASE(apple_pcie_hib_l1ss_locking_test),
	KUNIT_CASE(apple_pcie_l1ss_dark_resuspend_test),
	KUNIT_CASE(apple_pcie_t8140_link_pm_test),
	{}
};

static struct kunit_suite apple_pcie_sleep_test_suite = {
	.name = "apple-pcie-sleep",
	.test_cases = apple_pcie_sleep_test_cases,
};
kunit_test_suite(apple_pcie_sleep_test_suite);
