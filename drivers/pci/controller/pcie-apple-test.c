// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for Apple PCIe host bridge sleep-recovery teardown and
 * quiesce ordering. Included by pcie-apple-core.c when CONFIG_PCIE_APPLE_KUNIT_TEST
 * is enabled.
 */

#include <kunit/platform_device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/irq.h>

/* Every host: first the internal ones, then with @tunnel set the tunneled ones. */
#define for_each_apple_pcie_match(id, tunnel)						\
	for ((tunnel) = 0; (tunnel) < 2; (tunnel)++)					\
		for ((id) = (tunnel) ? apple_pcie_tunnel_of_match : apple_pcie_of_match;	\
		     (id)->compatible[0]; (id)++)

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

/*
 * A tunneled host is scanned for a second or two after a dock is found. An
 * asynchronous probe would hold up the loading of every module meanwhile.
 */
static void apple_pcie_tunnel_probe_type_test(struct kunit *test)
{
	struct device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	const struct of_device_id *id;
	int tunnel;

	for_each_apple_pcie_match(id, tunnel) {
		const struct hw_info *hw = id->data;

		KUNIT_EXPECT_EQ_MSG(test, hw->tunneled, !!tunnel, "%s", id->compatible);
	}
	KUNIT_EXPECT_PTR_EQ(test, apple_pcie_driver.driver.of_match_table,
			    &apple_pcie_of_match[0]);
	KUNIT_EXPECT_PTR_EQ(test, apple_pcie_tunnel_driver.driver.of_match_table,
			    &apple_pcie_tunnel_of_match[0]);
	KUNIT_EXPECT_EQ(test, apple_pcie_driver.driver.probe_type, PROBE_PREFER_ASYNCHRONOUS);
	KUNIT_EXPECT_EQ(test, apple_pcie_tunnel_driver.driver.probe_type, PROBE_FORCE_SYNCHRONOUS);

	/* Code that starts from a PCI device finds the host with either driver. */
	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_EXPECT_FALSE(test, apple_pcie_is_host(NULL));
	KUNIT_EXPECT_FALSE(test, apple_pcie_is_host(dev));
	dev->driver = &apple_pcie_driver.driver;
	KUNIT_EXPECT_TRUE(test, apple_pcie_is_host(dev));
	dev->driver = &apple_pcie_tunnel_driver.driver;
	KUNIT_EXPECT_TRUE(test, apple_pcie_is_host(dev));
}

/*
 * The disk check is registered on the hosts that set their links up again after a deep
 * sleep, and not on a tunnelled host, whose PCIe-C sleep has its own disk handling.
 */
static void apple_pcie_disk_veto_hosts_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103 = NULL, *t8103_pciec = NULL, *t8132 = NULL, *t6050 = NULL;
	struct apple_pcie *pcie;
	int tunnel;

	for_each_apple_pcie_match(id, tunnel) {
		if (!strcmp(id->compatible, "apple,t8103-pcie"))
			t8103 = id->data;
		else if (!strcmp(id->compatible, "apple,t8103-pciec"))
			t8103_pciec = id->data;
		else if (!strcmp(id->compatible, "apple,t8132-pcie"))
			t8132 = id->data;
		else if (!strcmp(id->compatible, "apple,t6050-pcie"))
			t6050 = id->data;
	}
	KUNIT_ASSERT_NOT_NULL(test, t8103);
	KUNIT_ASSERT_NOT_NULL(test, t8103_pciec);
	KUNIT_ASSERT_NOT_NULL(test, t8132);
	KUNIT_ASSERT_NOT_NULL(test, t6050);

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	/* A conventional host: set up again at the wake. */
	pcie->hw = t8103;
	KUNIT_EXPECT_TRUE(test, apple_pcie_s2r_reinit(pcie));
	KUNIT_EXPECT_TRUE(test, apple_pcie_deep_cuts_links(pcie));
	/* A tunnelled host: its PCIe-C sleep handles its disks. */
	pcie->hw = t8103_pciec;
	KUNIT_EXPECT_FALSE(test, apple_pcie_s2r_reinit(pcie));
	KUNIT_EXPECT_FALSE(test, apple_pcie_deep_cuts_links(pcie));
	/* A host with managed SIDs (the radio's two): its other ports are trained again. */
	pcie->hw = t8132;
	pcie->managed_sids = BIT(1) | BIT(2);
	KUNIT_EXPECT_FALSE(test, apple_pcie_s2r_reinit(pcie));
	KUNIT_EXPECT_TRUE(test, apple_pcie_deep_cuts_links(pcie));
	/* An adopted host: its own sleep parks its ports. */
	pcie->hw = t6050;
	pcie->managed_sids = 0;
	KUNIT_EXPECT_FALSE(test, apple_pcie_deep_cuts_links(pcie));
}

#ifdef CONFIG_BLOCK
static void apple_pcie_host_disk_test_submit_bio(struct bio *bio)
{
	bio_io_error(bio);
}

static const struct block_device_operations apple_pcie_host_disk_test_fops = {
	.owner = THIS_MODULE,
	.submit_bio = apple_pcie_host_disk_test_submit_bio,
};

static void apple_pcie_host_disk_test_remove(void *data)
{
	struct gendisk *disk = data;

	del_gendisk(disk);
	put_disk(disk);
}

/*
 * A disk below a function counts as in use only while something has it open, and a disk
 * two levels down (a function below a port) counts once.
 */
static void apple_pcie_disk_in_use_test(struct kunit *test)
{
	struct apple_pcie_tunnel_use use = {};
	struct platform_device *fn, *host, *port;
	struct gendisk *disk;
	struct file *file;

	/* No host bridge behind the device: nothing to check */
	host = kunit_platform_device_alloc(test, "apple-pcie-disk-host", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, host);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, host), 0);
	KUNIT_EXPECT_FALSE(test, apple_pcie_deep_loses_disk(&host->dev));

	port = kunit_platform_device_alloc(test, "apple-pcie-disk-port", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, port);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, port), 0);
	fn = kunit_platform_device_alloc(test, "apple-pcie-disk-test", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fn);
	fn->dev.parent = &port->dev;
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, fn), 0);

	disk = blk_alloc_disk(NULL, NUMA_NO_NODE);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(disk));
	disk->fops = &apple_pcie_host_disk_test_fops;
	strscpy(disk->disk_name, "applepcietest", DISK_NAME_LEN);
	if (device_add_disk(&fn->dev, disk, NULL)) {
		put_disk(disk);
		KUNIT_FAIL_AND_ABORT(test, "no test disk");
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_host_disk_test_remove, disk),
			0);
	apple_pcie_disks_below(&port->dev, &use);
	KUNIT_EXPECT_EQ(test, use.disks, 1);
	KUNIT_EXPECT_EQ(test, use.open, 0);

	file = bdev_file_open_by_dev(disk_devt(disk), BLK_OPEN_READ, NULL, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	use = (struct apple_pcie_tunnel_use){};
	apple_pcie_disks_below(&port->dev, &use);
	KUNIT_EXPECT_EQ(test, use.disks, 1);
	KUNIT_EXPECT_EQ(test, use.open, 1);

	bdev_fput(file);
	/* A kernel thread's last fput is deferred. */
	flush_delayed_fput();
	use = (struct apple_pcie_tunnel_use){};
	apple_pcie_disks_below(&port->dev, &use);
	KUNIT_EXPECT_EQ(test, use.open, 0);
}

static void apple_pcie_host_disk_test_bridge_release(struct device *dev)
{
}

static void apple_pcie_host_disk_test_bridge_del(void *data)
{
	struct device *dev = data;

	device_del(dev);
	put_device(dev);
}

static void apple_pcie_host_disk_test_flags(void *data)
{
	pm_suspend_global_flags = (unsigned long)data;
}

/*
 * The recheck as the sleep is prepared: a disk opened after the veto refuses the deep sleep
 * and asks for the suspend-to-idle retry; with nothing open it lets the sleep go on.
 */
static void apple_pcie_disk_recheck_test(struct kunit *test)
{
	struct platform_device *fn, *host, *port;
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct gendisk *disk;
	struct file *file;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_host_disk_test_flags,
				(void *)(unsigned long)pm_suspend_global_flags), 0);
	pm_suspend_global_flags = 0;

	bridge = kunit_kzalloc(test, sizeof(*bridge), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	device_initialize(&bridge->dev);
	bridge->dev.release = apple_pcie_host_disk_test_bridge_release;
	KUNIT_ASSERT_EQ(test, dev_set_name(&bridge->dev, "apple-pcie-disk-bridge"), 0);
	KUNIT_ASSERT_EQ(test, device_add(&bridge->dev), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_host_disk_test_bridge_del,
							&bridge->dev), 0);

	host = kunit_platform_device_alloc(test, "apple-pcie-recheck-host", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, host);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, host), 0);
	platform_set_drvdata(host, bridge);
	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	pcie->dev = &host->dev;

	port = kunit_platform_device_alloc(test, "apple-pcie-recheck-port", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, port);
	port->dev.parent = &bridge->dev;
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, port), 0);
	fn = kunit_platform_device_alloc(test, "apple-pcie-recheck-fn", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fn);
	fn->dev.parent = &port->dev;
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, fn), 0);

	disk = blk_alloc_disk(NULL, NUMA_NO_NODE);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(disk));
	disk->fops = &apple_pcie_host_disk_test_fops;
	strscpy(disk->disk_name, "applepcierecheck", DISK_NAME_LEN);
	if (device_add_disk(&fn->dev, disk, NULL)) {
		put_disk(disk);
		KUNIT_FAIL_AND_ABORT(test, "no test disk");
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_host_disk_test_remove, disk),
			0);

	/* Attached but not open: the deep sleep goes on. */
	KUNIT_EXPECT_EQ(test, apple_pcie_disk_recheck(pcie->dev), 0);
	KUNIT_EXPECT_FALSE(test, pm_suspend_fallback_s2idle());

	/* Opened after the veto: refused, with the suspend-to-idle retry asked for. */
	file = bdev_file_open_by_dev(disk_devt(disk), BLK_OPEN_READ, NULL, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	KUNIT_EXPECT_EQ(test, apple_pcie_disk_recheck(pcie->dev), -EBUSY);
	KUNIT_EXPECT_TRUE(test, pm_suspend_fallback_s2idle());

	/* Only PM_SUSPEND_PREPARE is answered. */
	pm_suspend_global_flags = 0;
	pcie->disk_check_nb.notifier_call = apple_pcie_disk_check_notify;
	KUNIT_EXPECT_EQ(test, apple_pcie_disk_check_notify(&pcie->disk_check_nb,
							    PM_POST_SUSPEND, NULL), NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, pm_suspend_fallback_s2idle());

	bdev_fput(file);
	flush_delayed_fput();
	KUNIT_EXPECT_EQ(test, apple_pcie_disk_recheck(pcie->dev), 0);
}
#endif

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

/* On every other tunnel an endpoint's BARs fault unless mapped non-posted. */
static void apple_pcie_pciec_posted_bars_test(struct kunit *test)
{
	const struct of_device_id *id;
	int tunnel;

	for_each_apple_pcie_match(id, tunnel) {
		const struct hw_info *hw = id->data;

		KUNIT_EXPECT_EQ_MSG(test, hw->posted_endpoint_bars,
				    !strcmp(id->compatible, "apple,t8103-pciec"),
				    "%s", id->compatible);
	}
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
	KUNIT_EXPECT_PTR_NE(test, t6000, t8103);
	KUNIT_EXPECT_TRUE(test, t8103->s2r_noirq);
	KUNIT_EXPECT_TRUE(test, t8103->s2r_keep_l1_2);
	KUNIT_EXPECT_TRUE(test, t6000->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, t6000->s2r_keep_l1_2);
	KUNIT_EXPECT_FALSE(test, fallback->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, fallback->s2r_keep_l1_2);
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
	const struct hw_info *t6000 = NULL, *t8112 = NULL, *fallback = NULL;
	int t8112_idx = -1, fallback_idx = -1, i = 0;

	for (id = apple_pcie_of_match; id->compatible[0]; id++, i++) {
		if (!strcmp(id->compatible, "apple,t6000-pcie")) {
			t6000 = id->data;
		} else if (!strcmp(id->compatible, "apple,t8112-pcie")) {
			t8112 = id->data;
			t8112_idx = i;
		} else if (!strcmp(id->compatible, "apple,pcie")) {
			fallback = id->data;
			fallback_idx = i;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t6000);
	KUNIT_ASSERT_NOT_NULL(test, t8112);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_EXPECT_LT(test, t8112_idx, fallback_idx);
	KUNIT_EXPECT_PTR_EQ(test, t8112, t6000);
	KUNIT_EXPECT_TRUE(test, t8112->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, t8112->s2r_keep_l1_2);
	KUNIT_EXPECT_FALSE(test, fallback->s2r_noirq);
	KUNIT_EXPECT_EQ(test, t8112->phy_lane_ctl, fallback->phy_lane_ctl);
	KUNIT_EXPECT_EQ(test, t8112->port_msiaddr, fallback->port_msiaddr);
	KUNIT_EXPECT_EQ(test, t8112->port_refclk, fallback->port_refclk);
	KUNIT_EXPECT_EQ(test, t8112->port_perst, fallback->port_perst);
	KUNIT_EXPECT_EQ(test, t8112->port_pme_turn_off, fallback->port_pme_turn_off);
	KUNIT_EXPECT_EQ(test, t8112->port_rid2sid, fallback->port_rid2sid);
	KUNIT_EXPECT_EQ(test, t8112->max_rid2sid, fallback->max_rid2sid);
}

static void apple_pcie_t6020_s2r_noirq_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t6020 = NULL;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t6020-pcie")) {
			t6020 = id->data;
			break;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t6020);
	KUNIT_EXPECT_TRUE(test, t6020->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, t6020->host_resumes_dart);
	KUNIT_EXPECT_EQ(test, t6020->port_perst, PORT_T602X_PERST);
}

static void apple_pcie_t8122_s2r_noirq_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8122 = NULL, *t602x = NULL;
	int t8122_idx = -1, t602x_idx = -1, t8122_count = 0, i = 0;
	struct hw_info expected;

	for (id = apple_pcie_of_match; id->compatible[0]; id++, i++) {
		if (!strcmp(id->compatible, "apple,t8122-pcie")) {
			t8122 = id->data;
			t8122_idx = i;
			t8122_count++;
		} else if (!strcmp(id->compatible, "apple,t6020-pcie")) {
			t602x = id->data;
			t602x_idx = i;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t8122);
	KUNIT_ASSERT_NOT_NULL(test, t602x);
	KUNIT_EXPECT_EQ(test, t8122_count, 1);
	KUNIT_EXPECT_LT(test, t8122_idx, t602x_idx);
	KUNIT_EXPECT_PTR_NE(test, t8122, t602x);
	KUNIT_EXPECT_TRUE(test, t8122->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, t8122->host_resumes_dart);

	/* Nothing else may differ from the fallback the T8122 used before. */
	memcpy(&expected, t602x, sizeof(expected));
	expected.s2r_noirq = true;
	KUNIT_EXPECT_MEMEQ(test, t8122, &expected, sizeof(expected));
}

static void apple_pcie_t8103_pciec_s2idle_hold_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103_pciec = NULL;

	for (id = apple_pcie_tunnel_of_match; id->compatible[0]; id++) {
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

	apple_pcie_hib_links_no_l1_2(pcie, true);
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

/* A root port and its two-function endpoint, both backed by @cfg. */
static struct apple_pcie_l1ss_disable_hw_ctx *
apple_pcie_test_l1ss_link(struct kunit *test, struct apple_pcie_test_cfg *cfg)
{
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
	root_bus->sysdata = cfg;
	bus->sysdata = cfg;

	saved->parent = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(0, 0),
					   PCI_EXP_TYPE_ROOT_PORT);
	saved->parent->subordinate = bus;
	saved->child = apple_pcie_test_fn(test, bus, PCI_DEVFN(0, 0),
					  PCI_EXP_TYPE_ENDPOINT);
	apple_pcie_test_fn(test, bus, PCI_DEVFN(0, 1), PCI_EXP_TYPE_ENDPOINT);
	dhw->saved = saved;
	return dhw;
}

/*
 * A dark wake suspends again with the first sleep's L1SS restore still pending
 * and the endpoint's other functions not answering. L1SS is already off then,
 * so the second teardown takes the record over without reading them.
 */
static void apple_pcie_l1ss_dark_resuspend_test(struct kunit *test)
{
	struct apple_pcie_test_cfg cfg = { .lnkctl = PCI_EXP_LNKCTL_ASPM_L1 };
	struct apple_pcie_l1ss_disable_hw_ctx *dhw = apple_pcie_test_l1ss_link(test, &cfg);
	struct apple_pcie_hib_l1ss *saved = dhw->saved;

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

static void apple_pcie_s2r_rc_setup_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	unsigned int found = 0;
	int tunnel;

	for_each_apple_pcie_match(id, tunnel) {
		const struct hw_info *hw = id->data;

		if (hw == &t6041_hw) {
			KUNIT_EXPECT_TRUE(test, hw->s2r_rc_setup);
			found++;
		} else {
			KUNIT_EXPECT_FALSE_MSG(test, hw->s2r_rc_setup, "%s", id->compatible);
		}
	}
	KUNIT_EXPECT_GT(test, found, 0U);
}

/*
 * The same, after another port refused a sleep and the rollback could not
 * restore this link either: its record also asks for an ASPM rollback.
 */
static void apple_pcie_l1ss_rollback_resuspend_test(struct kunit *test)
{
	struct apple_pcie_test_cfg cfg = {};
	struct apple_pcie_l1ss_disable_hw_ctx *dhw = apple_pcie_test_l1ss_link(test, &cfg);
	struct apple_pcie_hib_l1ss *saved = dhw->saved;

	/* A record taken over by a dark wake carries no Link Control. */
	dhw->pend_has_timing = true;
	dhw->pend_rollback = true;
	dhw->pend.pl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	dhw->pend.cl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), 0);
	KUNIT_EXPECT_TRUE(test, saved->active);
	KUNIT_EXPECT_TRUE(test, saved->hw_cleared);
	KUNIT_EXPECT_TRUE(test, saved->rollback_pending);
	KUNIT_EXPECT_EQ(test, saved->nfn, 0U);

	/* One that does keeps the ASPM bits of every function. */
	memset_startat(saved, 0, pl_ctl2);
	dhw->pend.pl_lnkctl = PCI_EXP_LNKCTL_ASPM_L1;
	dhw->pend.fn_lnkctl[0] = PCI_EXP_LNKCTL_ASPM_L1;
	dhw->pend.fn_lnkctl[1] = PCI_EXP_LNKCTL_ASPMC;
	dhw->pend.fn_devfn[1] = PCI_DEVFN(0, 1);
	dhw->pend.nfn = 2;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), 0);
	KUNIT_EXPECT_TRUE(test, saved->rollback_pending);
	KUNIT_EXPECT_EQ(test, saved->pl_lnkctl, PCI_EXP_LNKCTL_ASPM_L1);
	KUNIT_EXPECT_EQ(test, saved->nfn, 2U);
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_orig_fn_lnkctl(saved, PCI_DEVFN(0, 0), 0),
			PCI_EXP_LNKCTL_ASPM_L1);
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_orig_fn_lnkctl(saved, PCI_DEVFN(0, 1), 0),
			PCI_EXP_LNKCTL_ASPMC);

	/* L1SS on is still a teardown, and still needs every function. */
	cfg.ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), -EIO);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);
}

/*
 * After a T6050 deep sleep whose wake warm-reset the radio, only function 0
 * answers in ROM until the endpoint driver removes the stale functions and
 * rescans after thaw. L1SS restore skips that link cleanly (-ENODEV) instead
 * of failing with -EIO on the retired secondary functions, while sibling ports
 * and non-warm-reset wakes keep normal L1SS restoration.
 */
static void apple_pcie_l1ss_t6050_warm_reset_test(struct kunit *test)
{
	struct apple_pcie_test_cfg cfg = {
		.ctl1 = PCI_L1SS_CTL1_L1SS_MASK,
		.lnkctl = PCI_EXP_LNKCTL_ASPM_L1,
	};
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;
	struct pci_bus *root_bus, *bus0, *bus1;
	struct pci_dev *rp0, *fn0, *fn1, *rp1, *ep1;
	struct apple_pcie_hib_l1ss *saved;
	struct apple_pcie_l1ss_restore_ctx ctx = {};

	bridge = kunit_kzalloc(test, sizeof(*bridge) + sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	pcie = pci_host_bridge_priv(bridge);
	INIT_LIST_HEAD(&pcie->ports);
	INIT_LIST_HEAD(&pcie->hib_l1ss);
	INIT_LIST_HEAD(&pcie->hib_l1ss_pending);
	INIT_LIST_HEAD(&pcie->hib_l1ss_rpm);
	mutex_init(&pcie->hib_l1ss_lock);
	INIT_WORK(&pcie->hib_l1ss_work, apple_pcie_test_noop_work);

	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	bus0 = kunit_kzalloc(test, sizeof(*bus0), GFP_KERNEL);
	bus1 = kunit_kzalloc(test, sizeof(*bus1), GFP_KERNEL);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	KUNIT_ASSERT_NOT_NULL(test, bus0);
	KUNIT_ASSERT_NOT_NULL(test, bus1);
	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, saved);

	INIT_LIST_HEAD(&root_bus->devices);
	INIT_LIST_HEAD(&bus0->devices);
	INIT_LIST_HEAD(&bus1->devices);
	root_bus->ops = &apple_pcie_test_cfg_ops;
	bus0->ops = &apple_pcie_test_cfg_ops;
	bus1->ops = &apple_pcie_test_cfg_ops;
	root_bus->sysdata = &cfg;
	bus0->sysdata = &cfg;
	bus1->sysdata = &cfg;
	bridge->bus = root_bus;

	rp0 = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(0, 0),
				 PCI_EXP_TYPE_ROOT_PORT);
	rp0->subordinate = bus0;
	bus0->self = rp0;
	fn0 = apple_pcie_test_fn(test, bus0, PCI_DEVFN(0, 0),
				 PCI_EXP_TYPE_ENDPOINT);
	fn1 = apple_pcie_test_fn(test, bus0, PCI_DEVFN(0, 1),
				 PCI_EXP_TYPE_ENDPOINT);

	rp1 = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(1, 0),
				 PCI_EXP_TYPE_ROOT_PORT);
	rp1->subordinate = bus1;
	bus1->self = rp1;
	ep1 = apple_pcie_test_fn(test, bus1, PCI_DEVFN(0, 0),
				 PCI_EXP_TYPE_ENDPOINT);

	port->idx = 0;
	list_add_tail(&port->entry, &pcie->ports);
	pcie->t6050_port = port;
	pcie->t6050_woke = true;
	pcie->t6050_warm_done = true;
	pcie->t6050_reset_slot = 0;
	WRITE_ONCE(pcie->t6050_retired_fns, BIT(1) | BIT(2));

	saved->pcie = pcie;
	saved->parent = rp0;
	saved->child = fn0;
	saved->hw_cleared = true;
	ctx.saved = saved;

	/* Warm-reset radio link returns -ENODEV without touching hardware. */
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_restore_l1ss_link(&ctx, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);

	/* Even with hw_cleared == false (dark-wake re-suspend), skip core ASPM recheck. */
	saved->hw_cleared = false;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_restore_l1ss_link(&ctx, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);
	saved->hw_cleared = true;

	/* Sibling port is unaffected by the radio port's warm reset. */
	KUNIT_EXPECT_FALSE(test, apple_pcie_t6050_link_warm_reset(pcie, rp1, ep1));

	/* Keep-alive sleep does not skip restore; a silent function still reports -EIO. */
	pcie->t6050_keep_alive = true;
	KUNIT_EXPECT_FALSE(test, apple_pcie_t6050_link_warm_reset(pcie, rp0, fn0));
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_restore_l1ss_link(&ctx, true), -EIO);
	pcie->t6050_keep_alive = false;

	/* Removing retired functions and function 0 clears t6050_retired_fns. */
	apple_pcie_hib_l1ss_pci_notify(&pcie->hib_l1ss_pci_nb,
				       BUS_NOTIFY_DEL_DEVICE, &fn1->dev);
	KUNIT_EXPECT_EQ(test, READ_ONCE(pcie->t6050_retired_fns), (u8)BIT(2));
	KUNIT_EXPECT_TRUE(test, apple_pcie_t6050_link_warm_reset(pcie, rp0, fn0));
	apple_pcie_hib_l1ss_pci_notify(&pcie->hib_l1ss_pci_nb,
				       BUS_NOTIFY_DEL_DEVICE, &fn0->dev);
	KUNIT_EXPECT_EQ(test, READ_ONCE(pcie->t6050_retired_fns), (u8)0);
	KUNIT_EXPECT_FALSE(test, apple_pcie_t6050_link_warm_reset(pcie, rp0, fn0));
}

static void apple_pcie_t6050_cold_timings_test(struct kunit *test)
{
	u32 off_ms, on_ms;

	KUNIT_EXPECT_FALSE(test, apple_pcie_refclk_delay_valid(99));
	KUNIT_EXPECT_TRUE(test, apple_pcie_refclk_delay_valid(100));
	KUNIT_EXPECT_TRUE(test, apple_pcie_refclk_delay_valid(200000));
	KUNIT_EXPECT_FALSE(test, apple_pcie_refclk_delay_valid(200001));

	/* Absent DT properties preserve the warm-N1 defaults (250 ms / 150 ms). */
	apple_pcie_t6050_resolve_timings(false, 0, false, 0, &off_ms, &on_ms);
	KUNIT_EXPECT_EQ(test, off_ms, 250U);
	KUNIT_EXPECT_EQ(test, on_ms, 150U);

	/* Explicit zero off-time and standard PCIe CEM Tpvperl (100 ms) on-time. */
	apple_pcie_t6050_resolve_timings(true, 0, true, 100, &off_ms, &on_ms);
	KUNIT_EXPECT_EQ(test, off_ms, 0U);
	KUNIT_EXPECT_EQ(test, on_ms, (u32)PCIE_T_PVPERL_MS);

	/* Power-on timing below PCIe CEM Tpvperl is clamped to 100 ms. */
	apple_pcie_t6050_resolve_timings(true, 10, true, 25, &off_ms, &on_ms);
	KUNIT_EXPECT_EQ(test, off_ms, 10U);
	KUNIT_EXPECT_EQ(test, on_ms, (u32)PCIE_T_PVPERL_MS);

	/* Longer explicit timings are honored verbatim. */
	apple_pcie_t6050_resolve_timings(true, 300, true, 200, &off_ms, &on_ms);
	KUNIT_EXPECT_EQ(test, off_ms, 300U);
	KUNIT_EXPECT_EQ(test, on_ms, 200U);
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

static void apple_pcie_sleep_route_test(struct kunit *test)
{
	u32 n1 = T6050_ROUTE(0x102, 3);
	u32 eth = T6050_ROUTE(0x200, 1);

	KUNIT_EXPECT_TRUE(test, apple_pcie_sleep_route(1, 3, 3, n1));
	KUNIT_EXPECT_TRUE(test, apple_pcie_sleep_route(2, 1, 1, eth));
	KUNIT_EXPECT_FALSE(test, apple_pcie_sleep_route(1, 1, 1, eth));
	KUNIT_EXPECT_FALSE(test, apple_pcie_sleep_route(1, 2, 3, n1));
	KUNIT_EXPECT_FALSE(test, apple_pcie_sleep_route(1, 3, 2, n1));
	KUNIT_EXPECT_FALSE(test, apple_pcie_sleep_route(1, 3, 3, n1 & ~PORT_RID2SID_VALID));
	KUNIT_EXPECT_FALSE(test, apple_pcie_sleep_route(0, 1, 1, T6050_ROUTE(0, 1)));
}

static void apple_pcie_managed_slot_set_test(struct kunit *test)
{
	for (unsigned int i = 0; i < 4; i++) {
		unsigned long slots = i ? 2 : 14;

		KUNIT_EXPECT_TRUE(test, apple_pcie_managed_slot_set(i, slots));
		for (int j = 0; j < BITS_PER_LONG; j++)
			KUNIT_EXPECT_FALSE(test, apple_pcie_managed_slot_set(i, slots ^ BIT(j)));
	}
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_slot_set(4, 2));
}

static void apple_pcie_managed_owner_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_previous_wake(true, PM_SUSPEND_ON, true, true));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_previous_wake(false, PM_SUSPEND_ON, true, true));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_previous_wake(true, PM_SUSPEND_MEM, true, true));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_previous_wake(true, PM_SUSPEND_TO_IDLE,
								true, true));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_previous_wake(true, PM_SUSPEND_ON, false, true));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_previous_wake(true, PM_SUSPEND_ON, true, false));

	for (unsigned int i = 0; i < 4; i++) {
		/* Active managed suspend (all parked) and lost port after failed suspend. */
		KUNIT_EXPECT_TRUE(test, apple_pcie_managed_owns_config(15, 15, i));
		KUNIT_EXPECT_TRUE(test, apple_pcie_managed_owns_config(BIT(i), BIT(i), i));
		/* Healthy ports stay unmasked even when a sibling port is lost. */
		KUNIT_EXPECT_FALSE(test, apple_pcie_managed_owns_config(15 ^ BIT(i), 15 ^ BIT(i), i));
		KUNIT_EXPECT_FALSE(test, apple_pcie_managed_owns_config(0, 0, i));
		KUNIT_EXPECT_FALSE(test, apple_pcie_managed_owns_config(15 ^ BIT(i), 15, i));
		KUNIT_EXPECT_FALSE(test, apple_pcie_managed_owns_config(15, 15 ^ BIT(i), i));
	}
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_owns_config(~0UL, ~0UL, 4));
}

static void apple_pcie_managed_order_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_order(0, 0, 0));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_parked(15, 15, 15));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_parked(15, 15, 7));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_parked(7, 7, 7));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_parked(15, 7, 15));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_order(1, 1, 1));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_order(2, 3, 3));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_order(3, 7, 7));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_order(1, 0, 0));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_order(2, 3, 1));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_order(3, 8, 8));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_order(4, 15, 15));
}

static void apple_pcie_managed_radio_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_radio_layout(0, 14, true, false, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_radio_layout(1, 14, true, false, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_radio_layout(0, 2, true, false, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_radio_layout(0, 14, false, false, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_radio_layout(0, 14, true, true, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_radio_layout(0, 14, true, false, true));
}

static void apple_pcie_managed_nic_test(struct kunit *test)
{
	pci_bus_addr_t addr = 0x1020304000ULL;
	u32 lo = lower_32_bits(addr) | PCI_BASE_ADDRESS_MEM_TYPE_64;
	u32 hi = upper_32_bits(addr);

	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_nic_ready(2, 8, 0, 0x60));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_nic_ready(2, 8, 0, 0x62));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_nic_ready(2, 8, 0, 0xff));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_nic_ready(6, 8, 0, 0x60));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_nic_ready(0, 8, 0, 0x60));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_nic_ready(2, 0x10b, 0, 0x60));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_nic_ready(2, 8, PCI_EXP_DEVSTA_TRPND, 0x60));

	/* Enable requires exact PCI_COMMAND_MEMORY and matching 64-bit BAR2/3. */
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(true, false, PCI_COMMAND_MEMORY,
							    lo, hi, addr),
			APPLE_PCIE_NIC_DECODE_READY);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(true, false, 0, lo, hi, addr),
			APPLE_PCIE_NIC_DECODE_BAD);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(true, false,
							    PCI_COMMAND_MEMORY | PCI_COMMAND_IO,
							    lo, hi, addr),
			APPLE_PCIE_NIC_DECODE_BAD);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(true, false,
							    PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER,
							    lo, hi, addr),
			APPLE_PCIE_NIC_DECODE_BAD);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(true, false, PCI_COMMAND_MEMORY,
							    PCI_BASE_ADDRESS_MEM_TYPE_64, 0, addr),
			APPLE_PCIE_NIC_DECODE_BAD);

	/* Rollback accepts preserved decode or soft-reset BAR2/3 + PCI_COMMAND clear. */
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, false, PCI_COMMAND_MEMORY,
							    lo, hi, addr),
			APPLE_PCIE_NIC_DECODE_READY);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, false,
							    PCI_COMMAND_MEMORY |
							    PCI_COMMAND_INTX_DISABLE,
							    lo, hi, addr),
			APPLE_PCIE_NIC_DECODE_READY);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, true, 0,
							    PCI_BASE_ADDRESS_MEM_TYPE_64, 0, addr),
			APPLE_PCIE_NIC_DECODE_RESTORE);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, true, 0, 0, 0, addr),
			APPLE_PCIE_NIC_DECODE_RESTORE);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, true, 0, lo, hi, addr),
			APPLE_PCIE_NIC_DECODE_RESTORE);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, false, 0, lo, hi, addr),
			APPLE_PCIE_NIC_DECODE_RESTORE);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, false, 0,
							    PCI_BASE_ADDRESS_MEM_TYPE_64, 0, addr),
			APPLE_PCIE_NIC_DECODE_BAD);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, true, PCI_COMMAND_MASTER,
							    PCI_BASE_ADDRESS_MEM_TYPE_64, 0, addr),
			APPLE_PCIE_NIC_DECODE_BAD);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, true, PCI_COMMAND_MEMORY,
							    PCI_BASE_ADDRESS_MEM_TYPE_64, 0, addr),
			APPLE_PCIE_NIC_DECODE_BAD);
	KUNIT_EXPECT_EQ(test,
			apple_pcie_managed_nic_decode_state(false, true, 0,
							    lo ^ 0x1000, hi, addr),
			APPLE_PCIE_NIC_DECODE_BAD);
}

static void apple_pcie_managed_pm_test(struct kunit *test)
{
	u16 value = 0;

	KUNIT_EXPECT_EQ(test, apple_pcie_managed_pmcsr(0, 0x8008, true, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0x10b);
	KUNIT_EXPECT_EQ(test, apple_pcie_managed_pmcsr(0, 0x810b, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 8);
	KUNIT_EXPECT_LT(test, apple_pcie_managed_pmcsr(PCI_COMMAND_MASTER, 0, true, &value), 0);
	KUNIT_EXPECT_LT(test, apple_pcie_managed_pmcsr(0, 3, true, &value), 0);
	KUNIT_EXPECT_LT(test, apple_pcie_managed_pmcsr(0, 0x100, true, &value), 0);
	KUNIT_EXPECT_LT(test, apple_pcie_managed_pmcsr(0, 2, false, &value), 0);

	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_d3hot_resets(0x8000, true));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_d3hot_resets(0x8008, true));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_d3hot_resets(0x8000, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_d3hot_resets(0x810b, false));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_d3hot_resets(0x8103, false));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_d3hot_resets(0x0003, false));
}

static void apple_pcie_managed_link_test(struct kunit *test)
{
	u16 gen3_x1 = FIELD_PREP(PCI_EXP_LNKSTA_NLW, 1) | FIELD_PREP(PCI_EXP_LNKSTA_CLS, 3);
	u16 gen1_x1 = FIELD_PREP(PCI_EXP_LNKSTA_NLW, 1) | FIELD_PREP(PCI_EXP_LNKSTA_CLS, 1);
	u16 gen3_x2 = FIELD_PREP(PCI_EXP_LNKSTA_NLW, 2) | FIELD_PREP(PCI_EXP_LNKSTA_CLS, 3);
	u16 no_width = FIELD_PREP(PCI_EXP_LNKSTA_CLS, 3);
	u16 no_speed = FIELD_PREP(PCI_EXP_LNKSTA_NLW, 1);

	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_link_up_x1(gen3_x1));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_link_up_x1(gen1_x1));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_link_up_x1(gen3_x2));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_link_up_x1(no_width));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_link_up_x1(no_speed));

	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_link_match(gen3_x1, gen3_x1, true));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_link_match(gen3_x1, gen1_x1, true));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_link_match(gen3_x1, gen1_x1, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_link_match(no_width, gen3_x1, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_link_match(gen3_x1, no_width, false));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_link_match(gen3_x1, no_speed, false));
}

static void apple_pcie_managed_port_test(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_endpoint(0, 0x106b, 0x1900));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_endpoint(2, 0x1b21, 0x2142));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_endpoint(1, 0x17a0, 0x9755));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_endpoint(2, 0x10ec, 0x8127));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_endpoint(3, 0x1b21, 0x2142));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_port(0, true, true, false, 0, 2));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_port(1, true, true, false, 0, 2));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_port(1, true, false, false, 0, 2));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_port(2, false, false, true, 100, 2));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_port(2, false, false, false, 100, 2));
	KUNIT_EXPECT_TRUE(test, apple_pcie_managed_port(3, false, false, true, 200000, 2));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_port(3, false, false, true, 100, 2));
	KUNIT_EXPECT_FALSE(test, apple_pcie_managed_port(3, false, false, true, 200000, 6));
}

static int apple_pcie_test_no_cfg_read(struct pci_bus *bus, unsigned int devfn, int where,
				       int size, u32 *val)
{
	return PCIBIOS_DEVICE_NOT_FOUND;
}

static int apple_pcie_test_no_cfg_write(struct pci_bus *bus, unsigned int devfn, int where,
					int size, u32 val)
{
	return PCIBIOS_DEVICE_NOT_FOUND;
}

static struct pci_ops apple_pcie_test_no_cfg_ops = {
	.read = apple_pcie_test_no_cfg_read,
	.write = apple_pcie_test_no_cfg_write,
};

/*
 * A port that was given up after a deep sleep has no clock once the next one is over. So its table
 * is left alone when a function behind it is enabled or disabled: by a driver, or by the PCI core,
 * which at each later wake enables again what is still enabled, with or without a driver.
 */
static void apple_pcie_given_up_port_test(struct kunit *test)
{
	const unsigned int table = PORT_T602X_RID2SID / sizeof(u32);
	struct pci_config_window cfg = {};
	struct pci_host_bridge *bridge;
	struct pci_bus *root_bus, *bus;
	unsigned long sid_map = BIT(2);
	struct apple_pcie_port *port;
	struct device_node *np;
	struct apple_pcie *pcie;
	struct pci_dev *fn;
	struct device *dev;
	u32 *regs, entry;

	bridge = kunit_kzalloc(test, sizeof(*bridge) + sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	np = kunit_kzalloc(test, sizeof(*np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, np);
	regs = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	dev_set_drvdata(dev, bridge);
	dev->of_node = np;
	cfg.parent = dev;
	pcie = pci_host_bridge_priv(bridge);
	pcie->dev = dev;
	pcie->hw = &t8152_hw;
	mutex_init(&pcie->lock);
	INIT_LIST_HEAD(&pcie->ports);
	port->pcie = pcie;
	port->base = (__force void __iomem *)regs;
	port->sid_map = &sid_map;
	port->sid_map_sz = 4;
	list_add_tail(&port->entry, &pcie->ports);

	INIT_LIST_HEAD(&root_bus->devices);
	INIT_LIST_HEAD(&bus->devices);
	bridge->bus = root_bus;
	bridge->enable_device = apple_pcie_enable_device;
	bridge->disable_device = apple_pcie_disable_device;
	root_bus->bridge = &bridge->dev;
	root_bus->ops = &apple_pcie_test_no_cfg_ops;
	bus->ops = &apple_pcie_test_no_cfg_ops;
	bus->number = 1;
	bus->parent = root_bus;
	bus->self = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(0, 0), PCI_EXP_TYPE_ROOT_PORT);
	bus->self->subordinate = bus;
	device_initialize(&bus->self->dev);
	/* Like the N1's function 2 once btcentauri has let go of it: still enabled, no driver */
	fn = apple_pcie_test_fn(test, bus, PCI_DEVFN(0, 2), PCI_EXP_TYPE_ENDPOINT);
	fn->sysdata = &cfg;
	fn->l1ss = 0;
	fn->pcie_cap = 0;
	fn->current_state = PCI_D3cold;
	atomic_set(&fn->enable_cnt, 1);
	entry = PORT_RID2SID_VALID | pci_dev_id(fn);
	regs[table + 2] = entry;

	/* As apple_pcie_hib_resume() gives up a port whose link is not back */
	WRITE_ONCE(port->hib_config_blocked, true);
	apple_pcie_hib_disconnect_port(pcie, port);
	KUNIT_EXPECT_TRUE(test, pci_dev_is_disconnected(fn));

	KUNIT_EXPECT_EQ(test, pci_bus_type.pm->resume(&fn->dev), 0);
	KUNIT_EXPECT_EQ(test, apple_pcie_enable_device(bridge, fn), -ENODEV);
	apple_pcie_disable_device(bridge, fn);
	KUNIT_EXPECT_EQ(test, regs[table], 0U);
	KUNIT_EXPECT_EQ(test, regs[table + 2], entry);
	KUNIT_EXPECT_EQ(test, sid_map, BIT(2));

	/* On a port that is not given up the table does follow. */
	WRITE_ONCE(port->hib_config_blocked, false);
	port->sleep_clock_failed = false;
	apple_pcie_disable_device(bridge, fn);
	KUNIT_EXPECT_EQ(test, regs[table + 2], 0U);
	KUNIT_EXPECT_EQ(test, sid_map, 0UL);
}

struct apple_pcie_test_rp_cfg {
	u32 lnkcap;
	u32 lnkcap2;
	u32 l1ss_cap;
};

static int apple_pcie_test_rp_cfg_read(struct pci_bus *bus, unsigned int devfn,
				       int where, int size, u32 *val)
{
	struct apple_pcie_test_rp_cfg *cfg = bus->sysdata;

	if (where == TEST_PCIE_CAP + PCI_EXP_LNKCAP)
		*val = cfg->lnkcap;
	else if (where == TEST_PCIE_CAP + PCI_EXP_LNKCAP2)
		*val = cfg->lnkcap2;
	else if (where == TEST_L1SS_CAP + PCI_L1SS_CAP)
		*val = cfg->l1ss_cap;
	else
		*val = 0;
	return PCIBIOS_SUCCESSFUL;
}

static int apple_pcie_test_rp_cfg_write(struct pci_bus *bus, unsigned int devfn,
					int where, int size, u32 val)
{
	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops apple_pcie_test_rp_cfg_ops = {
	.read = apple_pcie_test_rp_cfg_read,
	.write = apple_pcie_test_rp_cfg_write,
};

static void apple_pcie_s2r_keep_l1_2_test(struct kunit *test)
{
	const struct of_device_id *id;
	struct apple_pcie_test_rp_cfg rp_cfg = {
		.lnkcap = 0x00737812U,
		.lnkcap2 = 0x01800006U,
		.l1ss_cap = 0x0000001fU,
	};
	struct hw_info hw = { .s2r_noirq = true, .s2r_keep_l1_2 = true };
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;
	struct pci_bus *root_bus, *child_bus;
	struct pci_dev *rp, *ep;
	int tunnel;

	for_each_apple_pcie_match(id, tunnel) {
		const struct hw_info *mhw = id->data;

		KUNIT_EXPECT_EQ_MSG(test, mhw->s2r_keep_l1_2,
				    !strcmp(id->compatible, "apple,t8103-pcie"),
				    "%s", id->compatible);
	}

	bridge = kunit_kzalloc(test, sizeof(*bridge) + sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	pcie = pci_host_bridge_priv(bridge);
	pcie->hw = &hw;
	INIT_LIST_HEAD(&pcie->ports);
	INIT_LIST_HEAD(&pcie->hib_l1ss);
	INIT_LIST_HEAD(&pcie->hib_l1ss_pending);
	INIT_LIST_HEAD(&pcie->hib_l1ss_rpm);
	mutex_init(&pcie->hib_l1ss_lock);

	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	child_bus = kunit_kzalloc(test, sizeof(*child_bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	KUNIT_ASSERT_NOT_NULL(test, child_bus);
	INIT_LIST_HEAD(&root_bus->devices);
	INIT_LIST_HEAD(&root_bus->children);
	INIT_LIST_HEAD(&child_bus->devices);
	INIT_LIST_HEAD(&child_bus->children);
	root_bus->ops = &apple_pcie_test_rp_cfg_ops;
	root_bus->sysdata = &rp_cfg;
	child_bus->ops = &apple_pcie_test_rp_cfg_ops;
	child_bus->sysdata = &rp_cfg;
	child_bus->parent = root_bus;
	bridge->bus = root_bus;

	rp = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(0, 0),
				PCI_EXP_TYPE_ROOT_PORT);
	rp->subordinate = child_bus;
	child_bus->self = rp;

	ep = apple_pcie_test_fn(test, child_bus, PCI_DEVFN(0, 0),
				PCI_EXP_TYPE_ENDPOINT);

	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);
	port->idx = 0;
	list_add_tail(&port->entry, &pcie->ports);

	/* Snapshot boot capabilities from the root port. */
	pci_walk_bus(root_bus, apple_pcie_s2r_save_rp_caps, pcie);
	KUNIT_EXPECT_TRUE(test, port->s2r_rp_caps_valid);
	KUNIT_EXPECT_EQ(test, port->s2r_rp_lnkcap, 0x00737812U);
	KUNIT_EXPECT_EQ(test, port->s2r_rp_lnkcap2, 0x01800006U);
	KUNIT_EXPECT_EQ(test, port->s2r_rp_l1ss_cap, 0x0000001fU);

	/* S2R with preserved root-port caps keeps L1.2 enabled and snapshots intact. */
	{
		struct apple_pcie_hib_l1ss *saved;

		saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, saved);
		saved->parent = rp;
		saved->child = ep;
		saved->pl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
		saved->cl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
		list_add_tail(&saved->entry, &pcie->hib_l1ss);

		hw.host_resumes_dart = true;
		port->hib_retrained = true;
		port->l1_2_off = false;
		apple_pcie_hib_links_no_l1_2(pcie, true);
		KUNIT_EXPECT_FALSE(test, port->l1_2_off);
		KUNIT_EXPECT_FALSE(test, port->hib_retrained);
		KUNIT_EXPECT_EQ(test, saved->pl_ctl1, (u32)PCI_L1SS_CTL1_L1SS_MASK);
		KUNIT_EXPECT_EQ(test, saved->cl_ctl1, (u32)PCI_L1SS_CTL1_L1SS_MASK);

		/* S4 hibernation restore fails closed and strips saved L1.2 bits. */
		port->hib_retrained = true;
		port->l1_2_off = false;
		apple_pcie_hib_links_no_l1_2(pcie, false);
		KUNIT_EXPECT_TRUE(test, port->l1_2_off);
		KUNIT_EXPECT_FALSE(test, port->hib_retrained);
		KUNIT_EXPECT_EQ(test, saved->pl_ctl1 & PCI_L1SS_CTL1_L1_2_MASK, 0U);
		KUNIT_EXPECT_EQ(test, saved->cl_ctl1 & PCI_L1SS_CTL1_L1_2_MASK, 0U);
		list_del(&saved->entry);
		hw.host_resumes_dart = false;
	}

	/* S2R fails closed when LNKCAP reverts to hardware default (16 GT/s x4). */
	rp_cfg.lnkcap = 0x00737844U;
	port->hib_retrained = true;
	port->l1_2_off = false;
	apple_pcie_hib_links_no_l1_2(pcie, true);
	KUNIT_EXPECT_TRUE(test, port->l1_2_off);
	KUNIT_EXPECT_FALSE(test, port->hib_retrained);
	rp_cfg.lnkcap = 0x00737812U;

	/* S2R fails closed when LNKCAP exit latency bits change. */
	rp_cfg.lnkcap = 0x00737812U ^ PCI_EXP_LNKCAP_L1EL;
	port->hib_retrained = true;
	port->l1_2_off = false;
	apple_pcie_hib_links_no_l1_2(pcie, true);
	KUNIT_EXPECT_TRUE(test, port->l1_2_off);
	KUNIT_EXPECT_FALSE(test, port->hib_retrained);
	rp_cfg.lnkcap = 0x00737812U;

	/* S2R fails closed when LNKCAP2 reverts to hardware default. */
	rp_cfg.lnkcap2 = 0x0180001eU;
	port->hib_retrained = true;
	port->l1_2_off = false;
	apple_pcie_hib_links_no_l1_2(pcie, true);
	KUNIT_EXPECT_TRUE(test, port->l1_2_off);
	KUNIT_EXPECT_FALSE(test, port->hib_retrained);
	rp_cfg.lnkcap2 = 0x01800006U;

	/* S2R fails closed on L1SS_CAP mismatch or U32_MAX read. */
	rp_cfg.l1ss_cap = U32_MAX;
	port->hib_retrained = true;
	port->l1_2_off = false;
	apple_pcie_hib_links_no_l1_2(pcie, true);
	KUNIT_EXPECT_TRUE(test, port->l1_2_off);
	KUNIT_EXPECT_FALSE(test, port->hib_retrained);
	rp_cfg.l1ss_cap = 0x0000001fU;

	/* Non-opt-in SoC fails closed even on S2R with intact caps. */
	hw.s2r_keep_l1_2 = false;
	port->hib_retrained = true;
	port->l1_2_off = false;
	apple_pcie_hib_links_no_l1_2(pcie, true);
	KUNIT_EXPECT_TRUE(test, port->l1_2_off);
	KUNIT_EXPECT_FALSE(test, port->hib_retrained);
}

#define APPLE_PCIE_MSI_TEST_NVECS	32
#define APPLE_PCIE_MSI_TEST_BASE_IRQ	738

struct apple_pcie_msi_test_parent {
	unsigned int alloc_count;
	unsigned int free_count;
	unsigned long active_mask;
	u32 last_base_hwirq;
};

struct apple_pcie_msi_test_fixture {
	struct fwnode_handle *parent_fwnode;
	struct fwnode_handle *child_fwnode;
	struct irq_domain *parent_domain;
	struct irq_domain *child_domain;
	struct apple_pcie_msi_test_parent parent;
	struct apple_pcie pcie;
};

static struct irq_chip apple_pcie_msi_test_parent_chip = {
	.name = "apple-pcie-msi-test-parent",
};

static int apple_pcie_msi_test_parent_alloc(struct irq_domain *domain,
					    unsigned int virq,
					    unsigned int nr_irqs, void *arg)
{
	struct apple_pcie_msi_test_parent *p = domain->host_data;
	struct irq_fwspec *fwspec = arg;
	unsigned int i;
	u32 hwirq;

	if (!fwspec || fwspec->param_count < 2)
		return -EINVAL;

	hwirq = fwspec->param[fwspec->param_count - 2];
	p->last_base_hwirq = hwirq;

	for (i = 0; i < nr_irqs; i++) {
		irq_domain_set_hwirq_and_chip(domain, virq + i, hwirq + i,
					      &apple_pcie_msi_test_parent_chip,
					      p);
		if (hwirq + i >= APPLE_PCIE_MSI_TEST_BASE_IRQ &&
		    hwirq + i < APPLE_PCIE_MSI_TEST_BASE_IRQ +
				APPLE_PCIE_MSI_TEST_NVECS)
			set_bit(hwirq + i - APPLE_PCIE_MSI_TEST_BASE_IRQ,
				&p->active_mask);
		p->alloc_count++;
	}

	return 0;
}

static void apple_pcie_msi_test_parent_free(struct irq_domain *domain,
					    unsigned int virq,
					    unsigned int nr_irqs)
{
	struct apple_pcie_msi_test_parent *p = domain->host_data;
	unsigned int i;

	for (i = 0; i < nr_irqs; i++) {
		struct irq_data *d = irq_domain_get_irq_data(domain, virq + i);

		if (d && d->hwirq >= APPLE_PCIE_MSI_TEST_BASE_IRQ &&
		    d->hwirq < APPLE_PCIE_MSI_TEST_BASE_IRQ +
			       APPLE_PCIE_MSI_TEST_NVECS)
			clear_bit(d->hwirq - APPLE_PCIE_MSI_TEST_BASE_IRQ,
				  &p->active_mask);
		if (d)
			irq_domain_reset_irq_data(d);
		p->free_count++;
	}
}

static const struct irq_domain_ops apple_pcie_msi_test_parent_ops = {
	.alloc	= apple_pcie_msi_test_parent_alloc,
	.free	= apple_pcie_msi_test_parent_free,
};

static void apple_pcie_msi_test_teardown(void *data)
{
	struct apple_pcie_msi_test_fixture *fix = data;

	if (fix->child_domain)
		irq_domain_remove(fix->child_domain);
	if (fix->parent_domain)
		irq_domain_remove(fix->parent_domain);
	if (fix->child_fwnode)
		irq_domain_free_fwnode(fix->child_fwnode);
	if (fix->parent_fwnode)
		irq_domain_free_fwnode(fix->parent_fwnode);
}

static struct apple_pcie_msi_test_fixture *
apple_pcie_msi_test_setup(struct kunit *test)
{
	struct apple_pcie_msi_test_fixture *fix;

	fix = kunit_kzalloc(test, sizeof(*fix), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fix);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_pcie_msi_test_teardown,
						  fix),
			0);

	mutex_init(&fix->pcie.lock);
	fix->pcie.nvecs = APPLE_PCIE_MSI_TEST_NVECS;
	fix->pcie.bitmap = kunit_kcalloc(test,
					 BITS_TO_LONGS(APPLE_PCIE_MSI_TEST_NVECS),
					 sizeof(unsigned long), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fix->pcie.bitmap);

	fix->parent_fwnode = irq_domain_alloc_named_fwnode("apple-pcie-test-aic");
	KUNIT_ASSERT_NOT_NULL(test, fix->parent_fwnode);
	fix->child_fwnode = irq_domain_alloc_named_fwnode("apple-pcie-test-msi");
	KUNIT_ASSERT_NOT_NULL(test, fix->child_fwnode);

	fix->parent_domain = irq_domain_create_tree(fix->parent_fwnode,
						    &apple_pcie_msi_test_parent_ops,
						    &fix->parent);
	KUNIT_ASSERT_NOT_NULL(test, fix->parent_domain);

	fix->pcie.fwspec.fwnode = fix->parent_fwnode;
	fix->pcie.fwspec.param_count = 3;
	fix->pcie.fwspec.param[0] = 0;
	fix->pcie.fwspec.param[1] = APPLE_PCIE_MSI_TEST_BASE_IRQ;
	fix->pcie.fwspec.param[2] = IRQ_TYPE_EDGE_RISING;

	fix->child_domain = irq_domain_create_hierarchy(fix->parent_domain, 0,
							APPLE_PCIE_MSI_TEST_NVECS,
							fix->child_fwnode,
							&apple_msi_domain_ops,
							&fix->pcie);
	KUNIT_ASSERT_NOT_NULL(test, fix->child_domain);

	return fix;
}

static void apple_pcie_msi_domain_free_frees_parent_test(struct kunit *test)
{
	struct apple_pcie_msi_test_fixture *fix = apple_pcie_msi_test_setup(test);
	int virq;

	virq = irq_domain_alloc_irqs(fix->child_domain, 1, NUMA_NO_NODE, NULL);
	KUNIT_ASSERT_GT(test, virq, 0);
	KUNIT_EXPECT_EQ(test, fix->parent.alloc_count, 1U);
	KUNIT_EXPECT_EQ(test, fix->parent.free_count, 0U);
	KUNIT_EXPECT_EQ(test, fix->parent.active_mask, BIT(0));
	KUNIT_EXPECT_EQ(test, fix->parent.last_base_hwirq,
			APPLE_PCIE_MSI_TEST_BASE_IRQ);
	KUNIT_EXPECT_EQ(test, bitmap_weight(fix->pcie.bitmap,
					    APPLE_PCIE_MSI_TEST_NVECS), 1U);

	irq_domain_free_irqs(virq, 1);

	KUNIT_EXPECT_EQ(test, fix->parent.free_count, 1U);
	KUNIT_EXPECT_EQ(test, fix->parent.active_mask, 0UL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(fix->pcie.bitmap,
					     APPLE_PCIE_MSI_TEST_NVECS));
}

static void apple_pcie_msi_domain_multi_msi_recycle_test(struct kunit *test)
{
	struct apple_pcie_msi_test_fixture *fix = apple_pcie_msi_test_setup(test);
	int cycle, virq;

	for (cycle = 0; cycle < 2; cycle++) {
		virq = irq_domain_alloc_irqs(fix->child_domain, 4,
					     NUMA_NO_NODE, NULL);
		KUNIT_ASSERT_GT(test, virq, 0);
		KUNIT_EXPECT_EQ(test, fix->parent.active_mask, 0xfUL);
		KUNIT_EXPECT_EQ(test, bitmap_weight(fix->pcie.bitmap,
						    APPLE_PCIE_MSI_TEST_NVECS), 4U);

		irq_domain_free_irqs(virq, 4);

		KUNIT_EXPECT_EQ(test, fix->parent.free_count,
				(unsigned int)(4 * (cycle + 1)));
		KUNIT_EXPECT_EQ(test, fix->parent.active_mask, 0UL);
		KUNIT_EXPECT_TRUE(test, bitmap_empty(fix->pcie.bitmap,
						     APPLE_PCIE_MSI_TEST_NVECS));
	}
}

static void apple_pcie_msi_domain_alloc_invalid_nr_irqs_test(struct kunit *test)
{
	struct apple_pcie_msi_test_fixture *fix = apple_pcie_msi_test_setup(test);
	int ret, virq;

	ret = apple_msi_domain_alloc(fix->child_domain, 0, 0, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(fix->pcie.bitmap,
					     APPLE_PCIE_MSI_TEST_NVECS));
	KUNIT_EXPECT_EQ(test, fix->parent.alloc_count, 0U);

	virq = irq_domain_alloc_irqs(fix->child_domain, 3, NUMA_NO_NODE, NULL);
	if (virq > 0)
		irq_domain_free_irqs(virq, 3);
	KUNIT_EXPECT_EQ(test, virq, -EINVAL);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(fix->pcie.bitmap,
					     APPLE_PCIE_MSI_TEST_NVECS));
	KUNIT_EXPECT_EQ(test, fix->parent.alloc_count, 0U);
}

static void apple_pcie_msi_domain_alloc_short_fwspec_test(struct kunit *test)
{
	struct apple_pcie_msi_test_fixture *fix = apple_pcie_msi_test_setup(test);
	int virq;

	set_bit(0, fix->pcie.bitmap);
	fix->pcie.fwspec.param_count = 1;

	virq = irq_domain_alloc_irqs(fix->child_domain, 1, NUMA_NO_NODE, NULL);
	if (virq > 0)
		irq_domain_free_irqs(virq, 1);
	KUNIT_EXPECT_EQ(test, virq, -EINVAL);
	KUNIT_EXPECT_EQ(test, bitmap_weight(fix->pcie.bitmap,
					    APPLE_PCIE_MSI_TEST_NVECS), 1U);
	KUNIT_EXPECT_EQ(test, fix->parent.alloc_count, 0U);
}

static void apple_pcie_msi_domain_free_null_irq_data_test(struct kunit *test)
{
	struct apple_pcie_msi_test_fixture *fix = apple_pcie_msi_test_setup(test);

	set_bit(0, fix->pcie.bitmap);
	/* Unmapped virq (d == NULL) and nr_irqs == 0 must not crash or alter bitmap. */
	apple_msi_domain_free(fix->child_domain, 0, 1);
	apple_msi_domain_free(fix->child_domain, 0, 0);
	KUNIT_EXPECT_EQ(test, bitmap_weight(fix->pcie.bitmap,
					    APPLE_PCIE_MSI_TEST_NVECS), 1U);
}

static void apple_pcie_msi_validate_config_test(struct kunit *test)
{
	struct irq_fwspec fwspec3 = {
		.param_count = 3,
		.param = { 0, APPLE_PCIE_MSI_TEST_BASE_IRQ, IRQ_TYPE_EDGE_RISING },
	};
	struct irq_fwspec fwspec4 = {
		.param_count = 4,
		.param = { 0, 0, 1581, IRQ_TYPE_EDGE_RISING },
	};

	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec3, 32), 0);
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec4, 128), 0);

	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec3, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec3, PORT_MSIMAP_ENABLE),
			-EINVAL);

	fwspec3.param_count = 1;
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec3, 32), -EINVAL);
	fwspec3.param_count = IRQ_DOMAIN_IRQ_SPEC_PARAMS + 1;
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec3, 32), -EINVAL);

	fwspec3.param_count = 3;
	fwspec3.param[1] = U32_MAX - 10;
	KUNIT_EXPECT_EQ(test, apple_msi_validate_config(&fwspec3, 32), -EINVAL);
}

static bool apple_pcie_test_block_runs(void)
{
	return false;
}

static bool apple_pcie_test_left_stopped(void)
{
	return true;
}

/*
 * T8152's ports share a PHY that stops after them in the commit. A port that can't be armed for
 * its stop, here one without its lane's registers, refuses the sleep; on other hosts it is only
 * left out. After a wake that left the block stopped, the ports are given up, and the root
 * complex counts as down without a look at its registers.
 */
static void apple_pcie_t8152_shared_phy_test(struct kunit *test)
{
	struct pci_config_window cfg = {};
	struct pci_host_bridge *bridge;
	struct apple_pcie_port *port;
	struct apple_pcie *pcie;
	u32 *regs;

	bridge = kunit_kzalloc(test, sizeof(*bridge) + sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);
	regs = kunit_kzalloc(test, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	cfg.win = (__force void __iomem *)regs;
	pcie = pci_host_bridge_priv(bridge);
	pcie->cfg = &cfg;
	pcie->axi2af = (__force void __iomem *)regs;
	INIT_LIST_HEAD(&pcie->ports);
	port->base = (__force void __iomem *)regs;
	port->hib_link_up = true;
	list_add_tail(&port->entry, &pcie->ports);

	/* Independent of what this Mac's own last wake left behind */
	kunit_activate_static_stub(test, apple_sleep_pcie_left_stopped,
				   apple_pcie_test_block_runs);
	pcie->hw = &t8103_hw;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_arm_commit_quiesce(pcie), 0);
	pcie->hw = &t8152_hw;
	KUNIT_EXPECT_LT(test, apple_pcie_hib_arm_commit_quiesce(pcie), 0);

	if (!IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		return;
	KUNIT_EXPECT_TRUE(test, apple_pcie_rc_running(pcie));
	kunit_activate_static_stub(test, apple_sleep_pcie_left_stopped,
				   apple_pcie_test_left_stopped);
	KUNIT_EXPECT_FALSE(test, apple_pcie_rc_running(pcie));
	pcie->hib_saved = true;
	apple_pcie_hib_give_up(pcie);
	KUNIT_EXPECT_TRUE(test, port->hib_config_blocked);
	KUNIT_EXPECT_TRUE(test, port->sleep_clock_failed);
	KUNIT_EXPECT_FALSE(test, port->hib_link_up);
	KUNIT_EXPECT_FALSE(test, pcie->hib_saved);
	pcie->hw = &t8103_hw;
	KUNIT_EXPECT_EQ(test, apple_pcie_rc_running(pcie), true);
}

struct apple_pcie_rid2sid_test_ctx {
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;
	struct pci_bus *root_bus;
	struct pci_bus *bus;
	struct pci_dev *fn;
	struct pci_config_window cfg;
	u32 *regs;
	unsigned long sid_map;
	unsigned int table_idx;
};

static struct apple_pcie_rid2sid_test_ctx *
apple_pcie_rid2sid_test_setup(struct kunit *test, const struct hw_info *hw,
			      bool managed, u16 managed_sids, u8 bus_num,
			      u8 devfn)
{
	struct apple_pcie_rid2sid_test_ctx *ctx;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->bridge = kunit_kzalloc(test, sizeof(*ctx->bridge) + sizeof(*ctx->pcie),
				    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->bridge);
	ctx->port = kunit_kzalloc(test, sizeof(*ctx->port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->port);
	ctx->root_bus = kunit_kzalloc(test, sizeof(*ctx->root_bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->root_bus);
	ctx->bus = kunit_kzalloc(test, sizeof(*ctx->bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->bus);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	ctx->regs = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->regs);

	dev_set_drvdata(dev, ctx->bridge);
	ctx->cfg.parent = dev;
	ctx->pcie = pci_host_bridge_priv(ctx->bridge);
	ctx->pcie->dev = dev;
	ctx->pcie->hw = hw;
	ctx->pcie->managed_sids = managed_sids;
	mutex_init(&ctx->pcie->lock);
	INIT_LIST_HEAD(&ctx->pcie->ports);

	ctx->port->pcie = ctx->pcie;
	ctx->port->base = (__force void __iomem *)ctx->regs;
	ctx->port->sid_map = &ctx->sid_map;
	ctx->port->sid_map_sz = 16;
	ctx->port->managed = managed;
	ctx->table_idx = hw->port_rid2sid / 4;
	list_add_tail(&ctx->port->entry, &ctx->pcie->ports);

	INIT_LIST_HEAD(&ctx->root_bus->devices);
	INIT_LIST_HEAD(&ctx->bus->devices);
	ctx->bridge->bus = ctx->root_bus;
	ctx->bridge->enable_device = apple_pcie_enable_device;
	ctx->bridge->disable_device = apple_pcie_disable_device;
	ctx->root_bus->bridge = &ctx->bridge->dev;
	ctx->root_bus->ops = &apple_pcie_test_no_cfg_ops;
	ctx->bus->ops = &apple_pcie_test_no_cfg_ops;
	ctx->bus->number = bus_num;
	ctx->bus->parent = ctx->root_bus;
	ctx->bus->self = apple_pcie_test_fn(test, ctx->root_bus, PCI_DEVFN(0, 0),
					    PCI_EXP_TYPE_ROOT_PORT);
	ctx->bus->self->subordinate = ctx->bus;
	device_initialize(&ctx->bus->self->dev);

	ctx->fn = apple_pcie_test_fn(test, ctx->bus, devfn, PCI_EXP_TYPE_ENDPOINT);
	ctx->fn->sysdata = &ctx->cfg;
	return ctx;
}

static void apple_pcie_rid2sid_idempotent_conventional_test(struct kunit *test)
{
	struct apple_pcie_rid2sid_test_ctx *ctx;
	u32 rid, want;

	ctx = apple_pcie_rid2sid_test_setup(test, &t8103_hw, false, 0, 1,
					    PCI_DEVFN(0, 0));
	rid = pci_dev_id(ctx->fn);
	want = PORT_RID2SID_VALID | (2U << PORT_RID2SID_SID_SHIFT) | rid;

	mutex_lock(&ctx->pcie->lock);
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 2), 0);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(0));
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx], want);

	/* Re-enabling the same (RID, SID) must be idempotent without leaking a CAM slot. */
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 2), 0);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(0));
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx], want);
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx + 1], 0U);

	/* Mapping the same RID to a different SID must fail instead of duplicating the entry. */
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 3), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(0));
	mutex_unlock(&ctx->pcie->lock);

	apple_pcie_disable_device(ctx->bridge, ctx->fn);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, 0UL);
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx], 0U);
}

static void apple_pcie_rid2sid_idempotent_sid_indexed_test(struct kunit *test)
{
	struct apple_pcie_rid2sid_test_ctx *ctx;
	u32 rid, want;

	ctx = apple_pcie_rid2sid_test_setup(test, &t8140_hw, false, 0, 1,
					    PCI_DEVFN(0, 1));
	rid = pci_dev_id(ctx->fn);
	want = PORT_RID2SID_VALID | (3U << PORT_RID2SID_SID_SHIFT) | rid;

	mutex_lock(&ctx->pcie->lock);
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 3), 0);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(3));
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx + 3], want);

	/* Re-enabling the same (RID, SID) must succeed instead of failing with -EBUSY. */
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 3), 0);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(3));
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx + 3], want);

	/* A different RID targeting the same SID must still fail with -EBUSY. */
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid + 1, 3),
			-EBUSY);

	/* A failed-write reserved slot (bit set, HW reg 0) must remain reserved. */
	set_bit(4, &ctx->sid_map);
	ctx->regs[ctx->table_idx + 4] = 0;
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid + 2, 4),
			-EBUSY);
	mutex_unlock(&ctx->pcie->lock);

	apple_pcie_disable_device(ctx->bridge, ctx->fn);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(4));
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx + 3], 0U);
}

static void apple_pcie_rid2sid_idempotent_managed_test(struct kunit *test)
{
	struct apple_pcie_rid2sid_test_ctx *ctx;
	u32 rid, want;

	ctx = apple_pcie_rid2sid_test_setup(test, &t8152_hw, true,
					    BIT(1) | BIT(2), 1, PCI_DEVFN(0, 0));
	rid = pci_dev_id(ctx->fn);
	want = PORT_RID2SID_VALID | (1U << PORT_RID2SID_SID_SHIFT) | rid;

	mutex_lock(&ctx->pcie->lock);
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, 0, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 3),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 1), 0);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(1));
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx + 1], want);

	/* Re-enabling the same managed (RID, SID) is idempotent. */
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 1), 0);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(1));

	/* Different RID on the same SID or same RID on another managed SID fails with -EBUSY. */
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid + 1, 1),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, apple_pcie_rid2sid_enable_locked(ctx->port, ctx->fn, rid, 2), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(1));
	mutex_unlock(&ctx->pcie->lock);

	apple_pcie_disable_device(ctx->bridge, ctx->fn);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, 0UL);
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx + 1], 0U);
}

static void apple_pcie_disable_requires_valid_rid2sid_test(struct kunit *test)
{
	struct apple_pcie_rid2sid_test_ctx *ctx;

	/* RID 0 matches (0 & 0xffff) on an invalid reserved slot if VALID is not checked. */
	ctx = apple_pcie_rid2sid_test_setup(test, &t8103_hw, false, 0, 0,
					    PCI_DEVFN(0, 0));
	KUNIT_ASSERT_EQ(test, pci_dev_id(ctx->fn), 0U);

	/* Slot 0: invalid reserved entry (VALID == 0); Slot 1: real valid entry for RID 0. */
	set_bit(0, &ctx->sid_map);
	ctx->regs[ctx->table_idx + 0] = 0U;
	set_bit(1, &ctx->sid_map);
	ctx->regs[ctx->table_idx + 1] = PORT_RID2SID_VALID | (2U << PORT_RID2SID_SID_SHIFT) | 0U;

	apple_pcie_disable_device(ctx->bridge, ctx->fn);
	KUNIT_EXPECT_EQ(test, ctx->sid_map, BIT(0));
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx + 0], 0U);
	KUNIT_EXPECT_EQ(test, ctx->regs[ctx->table_idx + 1], 0U);
}

static struct kunit_case apple_pcie_sleep_test_cases[] = {
	KUNIT_CASE(apple_pcie_rid2sid_idempotent_conventional_test),
	KUNIT_CASE(apple_pcie_rid2sid_idempotent_sid_indexed_test),
	KUNIT_CASE(apple_pcie_rid2sid_idempotent_managed_test),
	KUNIT_CASE(apple_pcie_disable_requires_valid_rid2sid_test),
	KUNIT_CASE(apple_pcie_managed_slot_set_test),
	KUNIT_CASE(apple_pcie_managed_owner_test),
	KUNIT_CASE(apple_pcie_managed_order_test),
	KUNIT_CASE(apple_pcie_managed_radio_test),
	KUNIT_CASE(apple_pcie_managed_nic_test),
	KUNIT_CASE(apple_pcie_managed_pm_test),
	KUNIT_CASE(apple_pcie_managed_link_test),
	KUNIT_CASE(apple_pcie_managed_port_test),
	KUNIT_CASE(apple_pcie_given_up_port_test),
	KUNIT_CASE(apple_pcie_sleep_route_test),
	KUNIT_CASE(apple_pcie_disk_veto_hosts_test),
	KUNIT_CASE(apple_pcie_tunnel_probe_type_test),
#ifdef CONFIG_BLOCK
	KUNIT_CASE(apple_pcie_disk_in_use_test),
	KUNIT_CASE(apple_pcie_disk_recheck_test),
#endif
	KUNIT_CASE(apple_pcie_remove_quiesces_neo_sleep_test),
	KUNIT_CASE(apple_pcie_remove_quiesces_t6050_sleep_test),
	KUNIT_CASE(apple_pcie_shutdown_quiesces_sleep_works_test),
	KUNIT_CASE(apple_pcie_radio_sleep_managed_test),
	KUNIT_CASE(apple_pcie_adopted_link_up_test),
	KUNIT_CASE(apple_pcie_is_t6050_n1_control_test),
	KUNIT_CASE(apple_pcie_pme_turn_off_offset_test),
	KUNIT_CASE(apple_pcie_pciec_posted_bars_test),
	KUNIT_CASE(apple_pcie_t8103_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t8112_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t6020_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t8122_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t8103_pciec_s2idle_hold_test),
	KUNIT_CASE(apple_pcie_hib_l1ss_locking_test),
	KUNIT_CASE(apple_pcie_l1ss_dark_resuspend_test),
	KUNIT_CASE(apple_pcie_s2r_rc_setup_match_test),
	KUNIT_CASE(apple_pcie_l1ss_rollback_resuspend_test),
	KUNIT_CASE(apple_pcie_l1ss_t6050_warm_reset_test),
	KUNIT_CASE(apple_pcie_t6050_cold_timings_test),
	KUNIT_CASE(apple_pcie_t8140_link_pm_test),
	KUNIT_CASE(apple_pcie_s2r_keep_l1_2_test),
	KUNIT_CASE(apple_pcie_msi_domain_free_frees_parent_test),
	KUNIT_CASE(apple_pcie_msi_domain_multi_msi_recycle_test),
	KUNIT_CASE(apple_pcie_msi_domain_alloc_invalid_nr_irqs_test),
	KUNIT_CASE(apple_pcie_msi_domain_alloc_short_fwspec_test),
	KUNIT_CASE(apple_pcie_msi_domain_free_null_irq_data_test),
	KUNIT_CASE(apple_pcie_msi_validate_config_test),
	KUNIT_CASE(apple_pcie_t8152_shared_phy_test),
	{}
};

static struct kunit_suite apple_pcie_sleep_test_suite = {
	.name = "apple-pcie-sleep",
	.test_cases = apple_pcie_sleep_test_cases,
};
kunit_test_suite(apple_pcie_sleep_test_suite);
