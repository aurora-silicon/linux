// SPDX-License-Identifier: GPL-2.0-only
/* Included by centauri_pci.c to exercise the recovery/PM notifier state machine. */
#include <kunit/static_stub.h>
#include <kunit/test.h>

static struct centauri *centauri_test_alloc(struct kunit *test)
{
	struct centauri *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, c);
	mutex_init(&c->boot_lock);
	spin_lock_init(&c->recover_lock);
	INIT_DELAYED_WORK(&c->recover_work, centauri_recover_worker);
	INIT_DELAYED_WORK(&c->boot_work, centauri_boot_worker);
	INIT_LIST_HEAD(&c->owner_node);
	c->warm_reset = true;
	return c;
}

static void centauri_pm_prepare_refuses_active_recovery_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	KUNIT_ASSERT_TRUE(test, centauri_recover_begin(c, true, 2 * HZ, false));
	KUNIT_EXPECT_EQ(test, c->recover_active, 1U);

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_HIBERNATION_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_RESTORE_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);

	centauri_recover_end(c);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);
}

static void centauri_pm_defers_and_requeues_recovery_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_HIBERNATION_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, c->pm_sleeping);

	/* Debugfs boot steps are refused without queuing a deferred recovery. */
	KUNIT_EXPECT_FALSE(test, centauri_recover_begin(c, false, 0, false));
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);

	/* Recovery requests while sleeping are deferred, keeping the shortest delay. */
	KUNIT_EXPECT_FALSE(test, centauri_queue_recovery(c, 10 * HZ));
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 10 * HZ);

	centauri_recovery_request(c, "kunit");
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 2 * HZ);

	/* Longer delays must not push out a shorter deferred restart. */
	KUNIT_EXPECT_FALSE(test, centauri_queue_recovery(c, 10 * HZ));
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 2 * HZ);

	/* A worker racing into its entry check while sleeping defers with 0 delay. */
	centauri_recover_worker(&c->recover_work.work);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 0UL);

	/*
	 * Keep the worker from actually running on a synthetic centauri struct
	 * when PM_POST_* requeues with 0 delay: mark removing before PM_POST_*
	 * here, and verify the non-removing requeue in the retry backoff test.
	 */
	WRITE_ONCE(c->removing, true);
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_HIBERNATION, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));
}

static void centauri_pm_cancels_pending_recovery_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	if (!centauri_wq)
		kunit_skip(test, "centauri_wq not initialized");

	KUNIT_ASSERT_TRUE(test, centauri_queue_recovery(c, 60 * HZ));
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&c->recover_work));

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_GT(test, c->recover_deferred_delay, 10 * HZ);
	KUNIT_EXPECT_LE(test, c->recover_deferred_delay, 60 * HZ);

	/* Removing the device suppresses the PM_POST_* requeue. */
	WRITE_ONCE(c->removing, true);
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_SUSPEND, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));
}

static void centauri_pm_defers_pending_boot_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	if (!centauri_wq)
		kunit_skip(test, "centauri_wq not initialized");

	KUNIT_ASSERT_TRUE(test, queue_delayed_work(centauri_wq, &c->boot_work,
						   60 * HZ));
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&c->boot_work));

	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->boot_work));
	KUNIT_EXPECT_TRUE(test, c->boot_deferred);

	/*
	 * A worker racing into its entry check while sleeping defers the
	 * one-shot boot, not a recovery that would exit before any IPC exists.
	 */
	centauri_boot_worker(&c->boot_work.work);
	KUNIT_EXPECT_TRUE(test, c->boot_deferred);
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);

	/* Removing the device suppresses the PM_POST_* requeue. */
	WRITE_ONCE(c->removing, true);
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_SUSPEND, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, c->boot_deferred);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->boot_work));
}

static void centauri_pm_requeues_deferred_boot_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	if (!centauri_wq)
		kunit_skip(test, "centauri_wq not initialized");

	KUNIT_ASSERT_TRUE(test, queue_delayed_work(centauri_wq, &c->boot_work,
						   60 * HZ));
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, c->boot_deferred);

	/* Hold boot_lock so a requeued worker blocks before its boot steps. */
	mutex_lock(&c->boot_lock);
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_SUSPEND, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);
	KUNIT_EXPECT_FALSE(test, c->boot_deferred);
	KUNIT_EXPECT_TRUE(test, work_busy(&c->boot_work.work));

	/*
	 * The worker's in-lock removing check must stop it before
	 * centauri_rom_boot() touches the synthetic centauri's NULL pdev.
	 */
	WRITE_ONCE(c->removing, true);
	mutex_unlock(&c->boot_lock);
	flush_delayed_work(&c->boot_work);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->boot_work));
}

static void centauri_pm_preserves_retry_backoff_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	if (!centauri_wq)
		kunit_skip(test, "centauri_wq not initialized");

	KUNIT_ASSERT_TRUE(test, centauri_queue_recovery(c, 10 * HZ));
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_GT(test, c->recover_deferred_delay, 5 * HZ);
	KUNIT_EXPECT_LE(test, c->recover_deferred_delay, 10 * HZ);

	/* Vetoed suspend runs POST without sleeping and preserves the retry backoff. */
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_SUSPEND, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, c->pm_sleeping);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&c->recover_work));
	KUNIT_EXPECT_TRUE(test, time_after(c->recover_deadline, jiffies + 5 * HZ));

	WRITE_ONCE(c->removing, true);
	cancel_delayed_work_sync(&c->recover_work);
}

static void centauri_ftab_validate_test(struct kunit *test)
{
	u8 buf[0x80] = {};
	const char *reason = NULL;

	/* Too small or wrong magic fails regardless of require_ticket. */
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, 0x2f, true, &reason), -EINVAL);
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), false, &reason), -EINVAL);

	memcpy(buf + CENTAURI_FTAB_MAGIC_OFF, "rkosftab", 8);

	/* Oversized image is rejected even with valid magic. */
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, SZ_64M + 1, false, &reason), -EINVAL);

	/* Raw FTAB with empty ticket slot: rejected for ROM boot, accepted for adoption. */
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), true, &reason), -EINVAL);
	KUNIT_EXPECT_STREQ(test, reason, "FTAB has no ticket");
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), false, &reason), 0);

	/* Half-populated ticket slot is rejected. */
	put_unaligned_le32(0x40, buf + CENTAURI_FTAB_TICKET_OFF);
	put_unaligned_le32(0, buf + CENTAURI_FTAB_TICKET_LEN);
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), true, &reason), -EINVAL);
	KUNIT_EXPECT_STREQ(test, reason, "FTAB ticket out of bounds");

	put_unaligned_le32(0, buf + CENTAURI_FTAB_TICKET_OFF);
	put_unaligned_le32(0x20, buf + CENTAURI_FTAB_TICKET_LEN);
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), true, &reason), -EINVAL);

	/* Ticket overlapping the FTAB header is rejected. */
	put_unaligned_le32(0x20, buf + CENTAURI_FTAB_TICKET_OFF);
	put_unaligned_le32(0x20, buf + CENTAURI_FTAB_TICKET_LEN);
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), true, &reason), -EINVAL);

	/* Ticket running past EOF or overflowing u32 is rejected. */
	put_unaligned_le32(0x60, buf + CENTAURI_FTAB_TICKET_OFF);
	put_unaligned_le32(0x21, buf + CENTAURI_FTAB_TICKET_LEN);
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), true, &reason), -EINVAL);

	put_unaligned_le32(0xfffffff0U, buf + CENTAURI_FTAB_TICKET_OFF);
	put_unaligned_le32(0x20, buf + CENTAURI_FTAB_TICKET_LEN);
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), true, &reason), -EINVAL);

	/* Valid in-bounds stitched ticket passes. */
	put_unaligned_le32(0x40, buf + CENTAURI_FTAB_TICKET_OFF);
	put_unaligned_le32(0x40, buf + CENTAURI_FTAB_TICKET_LEN);
	KUNIT_EXPECT_EQ(test, centauri_ftab_validate(buf, sizeof(buf), true, &reason), 0);
}

static void centauri_removing_refuses_recovery_and_boot_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);
	u32 step;

	WRITE_ONCE(c->removing, true);

	/* Teardown refuses new recovery starts and never defers or queues work. */
	KUNIT_EXPECT_FALSE(test, centauri_recover_begin(c, false, 0, false));
	KUNIT_EXPECT_FALSE(test, centauri_recover_begin(c, true, 2 * HZ, false));
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);

	KUNIT_EXPECT_FALSE(test, centauri_queue_recovery(c, 2 * HZ));
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));

	/* Even if system sleep is active, teardown must not defer a restart. */
	c->pm_sleeping = true;
	KUNIT_EXPECT_FALSE(test, centauri_recover_begin(c, true, 2 * HZ, false));
	KUNIT_EXPECT_FALSE(test, centauri_queue_recovery(c, 2 * HZ));
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);
	c->pm_sleeping = false;

	/* Every debugfs rom_boot step fails closed with -ENODEV during removal. */
	for (step = 1; step <= 6; step++)
		KUNIT_EXPECT_EQ(test, centauri_boot_step(c, step), -ENODEV);
	KUNIT_EXPECT_FALSE(test, c->inject_stall);
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));
}

static void centauri_ftab_put_entry(u8 *img, unsigned int index, const char tag[4],
				    u32 offset, u32 length)
{
	u8 *entry = img + 0x30 + 16 * index;

	memcpy(entry, tag, 4);
	put_unaligned_le32(offset, entry + 4);
	put_unaligned_le32(length, entry + 8);
}

static void centauri_ftab_entry_test(struct kunit *test)
{
	/* An odd start, so every field read is unaligned. */
	u8 buf[0x81] = {};
	u8 *img = buf + 1;
	const size_t size = 0x80;
	u32 offset = 0x1234, length = 0x5678;

	/* Too small, or no "ftab" directory magic. */
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, 0x2f, "abcd", &offset, &length, false),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, false),
			-EINVAL);
	memcpy(img + 0x24, "ftab", 4);

	/* Empty, oversized, or past-the-end directories. */
	put_unaligned_le32(0, img + 0x28);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, false),
			-EINVAL);
	put_unaligned_le32(257, img + 0x28);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, SZ_64M, "abcd", &offset, &length, false),
			-EINVAL);
	put_unaligned_le32(4, img + 0x28);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, 0x6f, "abcd", &offset, &length, false),
			-EINVAL);

	/* Two entries: the directory ends at 0x50. */
	put_unaligned_le32(2, img + 0x28);
	centauri_ftab_put_entry(img, 0, "abcd", 0x50, 0x10);
	centauri_ftab_put_entry(img, 1, "wxyz", 0x60, 0x20);

	/* A missing tag leaves the outputs alone. */
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "none", &offset, &length, false),
			-ENOENT);
	KUNIT_EXPECT_EQ(test, offset, 0x1234U);
	KUNIT_EXPECT_EQ(test, length, 0x5678U);

	/* Entries starting right after the directory and ending at the image end. */
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, false), 0);
	KUNIT_EXPECT_EQ(test, offset, 0x50U);
	KUNIT_EXPECT_EQ(test, length, 0x10U);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "wxyz", &offset, &length, false), 0);
	KUNIT_EXPECT_EQ(test, offset, 0x60U);
	KUNIT_EXPECT_EQ(test, length, 0x20U);

	/* The first entry with the tag decides, even when it is bad. */
	centauri_ftab_put_entry(img, 1, "abcd", 0x60, 0x20);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, false), 0);
	KUNIT_EXPECT_EQ(test, offset, 0x50U);
	centauri_ftab_put_entry(img, 0, "abcd", 0x50, 0);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, false),
			-EINVAL);

	/* Inside the directory, empty, or one byte past the end. */
	centauri_ftab_put_entry(img, 0, "abcd", 0x4f, 0x10);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, false),
			-EINVAL);
	centauri_ftab_put_entry(img, 0, "abcd", 0x50, 0x31);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, false),
			-EINVAL);

	/* A sparse image may extend past the data up to 64 MiB, and no further. */
	centauri_ftab_put_entry(img, 0, "abcd", 0x50, SZ_64M - 0x50);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, false),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, true), 0);
	KUNIT_EXPECT_EQ(test, length, (u32)(SZ_64M - 0x50));
	centauri_ftab_put_entry(img, 0, "abcd", 0x50, SZ_64M - 0x4f);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, true),
			-EINVAL);

	/* offset + length must not wrap in 32 bits. */
	centauri_ftab_put_entry(img, 0, "abcd", 0xfffffff0U, 0x20);
	KUNIT_EXPECT_EQ(test, centauri_ftab_entry(img, size, "abcd", &offset, &length, true),
			-EINVAL);
}

static void centauri_aspm_sync_null_pdev_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	/* Must be a safe no-op without a PCI device (synthetic test state). */
	centauri_aspm_sync(NULL);
	centauri_aspm_sync(c);
	centauri_aspm_suspend(NULL);
	centauri_aspm_suspend(c);
	KUNIT_EXPECT_FALSE(test, c->aspm_sleep_held);
	centauri_aspm_resume(NULL);
	centauri_aspm_resume(c);
	KUNIT_EXPECT_NULL(test, c->pdev);
}

static void centauri_boot_stage_needs_warm_reset_test(struct kunit *test)
{
	/* ROM (0), boot image loaded (4), and stage 1 proceed via normal boot. */
	KUNIT_EXPECT_FALSE(test, centauri_stage_needs_warm_reset(0));
	KUNIT_EXPECT_FALSE(test, centauri_stage_needs_warm_reset(1));
	KUNIT_EXPECT_FALSE(test, centauri_stage_needs_warm_reset(4));

	/* Already-running OS stage (2) or faulted stages require warm reset. */
	KUNIT_EXPECT_TRUE(test, centauri_stage_needs_warm_reset(2));
	KUNIT_EXPECT_TRUE(test, centauri_stage_needs_warm_reset(3));
	KUNIT_EXPECT_TRUE(test, centauri_stage_needs_warm_reset(0xffffffffU));
}

static void centauri_recover_from_rom_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	/* Cold hibernation restore: the chip waits in its ROM and boots without a reset. */
	KUNIT_EXPECT_TRUE(test, centauri_recover_from_rom(c, 0));

	/* Loaded, running, stopped or unreadable firmware needs the reset. */
	KUNIT_EXPECT_FALSE(test, centauri_recover_from_rom(c, 1));
	KUNIT_EXPECT_FALSE(test, centauri_recover_from_rom(c, 2));
	KUNIT_EXPECT_FALSE(test, centauri_recover_from_rom(c, 4));
	KUNIT_EXPECT_FALSE(test, centauri_recover_from_rom(c, 0xffffffffU));

	/* The retry after a failed boot from ROM does the full reset. */
	c->restart_failed = true;
	KUNIT_EXPECT_FALSE(test, centauri_recover_from_rom(c, 0));
}

/*
 * One page stands for the image, and a reference to it shows when the driver lets go of it. A
 * driver has taken Beta already, so nothing waits here.
 */
static void centauri_image_freed_once_beta_runs_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);
	struct pci_bus *bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	struct pci_dev *fn0 = kunit_kzalloc(test, sizeof(*fn0), GFP_KERNEL);
	struct pci_dev *beta = kunit_kzalloc(test, sizeof(*beta), GFP_KERNEL);
	void *regs = kunit_kzalloc(test, 0x1c, GFP_KERNEL);
	void __iomem *bar = (__force void __iomem *)regs;
	struct page *page;

	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, fn0);
	KUNIT_ASSERT_NOT_NULL(test, beta);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	device_initialize(&fn0->dev);
	device_initialize(&beta->dev);
	INIT_LIST_HEAD(&bus->devices);
	fn0->bus = bus;
	beta->bus = bus;
	beta->devfn = PCI_DEVFN(0, 2);
	beta->dev.driver = &centauri_driver.driver;
	list_add_tail(&beta->bus_list, &bus->devices);

	fn0->dev.coherent_dma_mask = DMA_BIT_MASK(40);
	c->pdev = fn0;
	c->firmware_size = PAGE_SIZE;
	c->firmware = dma_alloc_coherent(&fn0->dev, c->firmware_size, &c->firmware_dma,
					 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c->firmware);
	page = is_vmalloc_addr(c->firmware) ? vmalloc_to_page(c->firmware) :
					      virt_to_page(c->firmware);
	get_page(page);

	/* A restart has just loaded a new image: its IPC start still has to read it. */
	KUNIT_EXPECT_EQ(test, centauri_attach_beta(c), 1);
	KUNIT_EXPECT_NOT_NULL(test, c->firmware);

	/* So does Beta's firmware, until it runs. */
	c->ipc = centauri_test_ipc(test, bar);
	KUNIT_EXPECT_EQ(test, centauri_attach_beta(c), 1);
	KUNIT_EXPECT_NOT_NULL(test, c->firmware);
	KUNIT_EXPECT_EQ(test, page_count(page), 2);

	/* It runs, and its driver has taken the IPC. The removal frees everything itself. */
	writel(2, bar + 0x18);
	writel(2, bar);
	c->removing = true;
	KUNIT_EXPECT_EQ(test, centauri_attach_beta(c), 1);
	KUNIT_EXPECT_NOT_NULL(test, c->firmware);
	c->removing = false;
	KUNIT_EXPECT_EQ(test, centauri_attach_beta(c), 1);
	KUNIT_EXPECT_NULL(test, c->firmware);
	KUNIT_EXPECT_EQ(test, page_count(page), 1);

	/* Nothing is left to free. */
	KUNIT_EXPECT_EQ(test, centauri_attach_beta(c), 1);
	KUNIT_EXPECT_EQ(test, page_count(page), 1);
	put_page(page);
}

static void centauri_beta_fault_routes_to_owner_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);
	struct pci_bus *bus_a = kunit_kzalloc(test, sizeof(*bus_a), GFP_KERNEL);
	struct pci_bus *bus_b = kunit_kzalloc(test, sizeof(*bus_b), GFP_KERNEL);
	struct pci_dev *fn0 = kunit_kzalloc(test, sizeof(*fn0), GFP_KERNEL);
	struct pci_dev *fn2_match = kunit_kzalloc(test, sizeof(*fn2_match), GFP_KERNEL);
	struct pci_dev *fn2_other_slot = kunit_kzalloc(test, sizeof(*fn2_other_slot), GFP_KERNEL);
	struct pci_dev *fn2_other_bus = kunit_kzalloc(test, sizeof(*fn2_other_bus), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, bus_a);
	KUNIT_ASSERT_NOT_NULL(test, bus_b);
	KUNIT_ASSERT_NOT_NULL(test, fn0);
	KUNIT_ASSERT_NOT_NULL(test, fn2_match);
	KUNIT_ASSERT_NOT_NULL(test, fn2_other_slot);
	KUNIT_ASSERT_NOT_NULL(test, fn2_other_bus);

	fn0->bus = bus_a;
	fn0->devfn = PCI_DEVFN(0, 0);
	fn2_match->bus = bus_a;
	fn2_match->devfn = PCI_DEVFN(0, 2);
	fn2_other_slot->bus = bus_a;
	fn2_other_slot->devfn = PCI_DEVFN(1, 2);
	fn2_other_bus->bus = bus_b;
	fn2_other_bus->devfn = PCI_DEVFN(0, 2);

	c->pdev = fn0;
	/* Keep sleep active so queuing records a deferred 0-delay recovery without running HW. */
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);

	mutex_lock(&centauri_owners_lock);
	list_add_tail(&c->owner_node, &centauri_owners);
	c->owner_registered = true;
	mutex_unlock(&centauri_owners_lock);

	/* Mismatched bus or slot must be ignored. */
	apple_centauri_n1_beta_fault(fn2_other_slot, "kunit-other-slot");
	apple_centauri_n1_beta_fault(fn2_other_bus, "kunit-other-bus");
	KUNIT_EXPECT_FALSE(test, c->beta_fault);
	KUNIT_EXPECT_FALSE(test, c->recover_deferred);

	/* Matching function 2 sets beta_fault and queues immediate (0-delay) recovery. */
	apple_centauri_n1_beta_fault(fn2_match, "kunit-beta");
	KUNIT_EXPECT_TRUE(test, c->beta_fault);
	KUNIT_EXPECT_TRUE(test, c->recover_deferred);
	KUNIT_EXPECT_EQ(test, c->recover_deferred_delay, 0UL);

	/* Clean up before leaving sleep so no work runs on synthetic state. */
	WRITE_ONCE(c->removing, true);
	mutex_lock(&centauri_owners_lock);
	list_del_init(&c->owner_node);
	c->owner_registered = false;
	mutex_unlock(&centauri_owners_lock);
	KUNIT_EXPECT_EQ(test,
			centauri_pm_notify(&c->pm_nb, PM_POST_SUSPEND, NULL),
			NOTIFY_DONE);
}

/* A wrong address here is a write to another block: every value is spelled out. */
static void centauri_board_table_test(struct kunit *test)
{
	static const struct centauri_wiring t8142 = {
		0x488028000ULL, 0x48f010000ULL, 0x39a000300ULL, 0x03020000, 0x100c, false,
	};
	static const struct centauri_wiring t8152 = {
		0x388028000ULL, 0x38f010000ULL, 0x31a00000cULL, 0x208, 0, true,
	};
	static const struct {
		const char *compatible, *firmware;
		u32 board_word;
		const struct centauri_wiring *wiring;
	} want[] = {
		{ "apple,j813", "apple/centauri/j813-ftab.bin", 0x00248142, &t8142 },
		{ "apple,j815", "apple/centauri/j815-ftab.bin", 0x00268142, &t8142 },
		{ "apple,j873g", "apple/centauri/j873-ftab.bin", 0x00248152, &t8152 },
		{ "apple,j804", "apple/centauri/j804-ftab.bin", 0x00228152, &t8152 },
		{ "apple,j833ct", "apple/centauri/j833ct-ftab.bin", 0x00268152, &t8152 },
	};
	const struct centauri_board *board = centauri_boards;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(want); i++, board++) {
		KUNIT_ASSERT_NOT_NULL(test, board->compatible);
		KUNIT_EXPECT_STREQ(test, board->compatible, want[i].compatible);
		KUNIT_EXPECT_STREQ(test, board->firmware, want[i].firmware);
		KUNIT_EXPECT_EQ(test, board->board_word, want[i].board_word);
		KUNIT_EXPECT_EQ(test, board->wiring->port, want[i].wiring->port);
		KUNIT_EXPECT_EQ(test, board->wiring->phy, want[i].wiring->phy);
		KUNIT_EXPECT_EQ(test, board->wiring->pad, want[i].wiring->pad);
		KUNIT_EXPECT_EQ(test, board->wiring->tune_130, want[i].wiring->tune_130);
		KUNIT_EXPECT_EQ(test, board->wiring->bridge_id, want[i].wiring->bridge_id);
		KUNIT_EXPECT_EQ(test, board->wiring->keep_port_tables,
				want[i].wiring->keep_port_tables);
	}
	KUNIT_EXPECT_NULL(test, board->compatible);
}

static void centauri_d3hot_pmctrl_test(struct kunit *test)
{
	/* Clears prior state and PME_En when wake is not armed. */
	KUNIT_EXPECT_EQ(test,
			centauri_d3hot_pmctrl(PCI_PM_CTRL_PME_ENABLE | 0x0080, false),
			(u16)(0x0080 | (__force u16)PCI_D3hot));

	/* Sets D3hot and preserves/sets PME_En when wake is armed. */
	KUNIT_EXPECT_EQ(test,
			centauri_d3hot_pmctrl(0x0080, true),
			(u16)(0x0080 | (__force u16)PCI_D3hot | PCI_PM_CTRL_PME_ENABLE));

	/* Null pdev / missing pm_cap helpers must be safe no-ops. */
	centauri_set_d3hot(NULL, false);
	centauri_ensure_d0(NULL);
}

static void centauri_control_sleep_no_ipc_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc(test);

	KUNIT_EXPECT_EQ(test, centauri_control_sleep(c, true), -EIO);
	KUNIT_EXPECT_EQ(test, centauri_control_sleep(c, false), -EIO);
}

static void centauri_test_wifi_unregister(struct centauri *c)
{
	c->wifi = NULL;
}

/* Function 0 on a bus without siblings, with the N1's IPC and Wi-Fi started. */
static struct centauri *centauri_test_alloc_started(struct kunit *test,
						    pci_channel_state_t state)
{
	struct centauri *c = centauri_test_alloc(test);
	struct pci_bus *bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);

	c->pdev = kunit_kzalloc(test, sizeof(*c->pdev), GFP_KERNEL);
	/* Both types are opaque here. The IPC has no buffers, functions or vectors. */
	c->ipc = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	c->wifi = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, c->pdev);
	KUNIT_ASSERT_NOT_NULL(test, c->ipc);
	KUNIT_ASSERT_NOT_NULL(test, c->wifi);
	INIT_LIST_HEAD(&bus->devices);
	c->pdev->bus = bus;
	c->pdev->error_state = state;
	c->link_ready = true;
	kunit_activate_static_stub(test, centauri_wifi_unregister, centauri_test_wifi_unregister);
	return c;
}

/*
 * A restart on a port that its host has given up takes Wi-Fi down, so that no later sleep waits
 * for the chip. It doesn't read the chip (there is no BAR here), and no other try follows.
 */
static void centauri_recover_given_up_port_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc_started(test, pci_channel_io_perm_failure);

	c->beta_fault = true;
	centauri_recover_worker(&c->recover_work.work);
	KUNIT_EXPECT_NULL(test, c->wifi);
	KUNIT_EXPECT_FALSE(test, c->link_ready);
	KUNIT_EXPECT_FALSE(test, c->restart_failed);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->recover_work));
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);

	/* Nor does the one-time start read it, if the sleep came before it. */
	c->link_ready = true;
	centauri_boot_worker(&c->boot_work.work);
	KUNIT_EXPECT_FALSE(test, c->link_ready);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&c->boot_work));
	KUNIT_EXPECT_EQ(test, c->recover_active, 0U);
}

/*
 * Nor does debugfs read it before the restart has run. The status says so, and the boot steps
 * refuse, also on a chip that was never started.
 */
static void centauri_status_given_up_port_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc_started(test, pci_channel_io_perm_failure);
	struct seq_file s = { .private = c, .size = SZ_512 };
	u32 step;

	s.buf = kunit_kzalloc(test, s.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s.buf);
	KUNIT_EXPECT_EQ(test, centauri_status_show(&s, NULL), 0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, "endpoint reads disabled"));

	c->ipc = NULL;
	c->firmware = s.buf;
	c->board = centauri_boards;
	c->pdev->device = 0x1900;
	for (step = 1; step <= 3; step++)
		KUNIT_EXPECT_EQ(test, centauri_boot_step(c, step), -EBUSY);
}

static int centauri_test_enable_device(struct pci_host_bridge *bridge, struct pci_dev *pdev)
{
	return -EIO;
}

/* Loaded again behind such a port, the driver refuses before it enables its function. */
static void centauri_probe_given_up_port_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc_started(test, pci_channel_io_perm_failure);
	struct pci_host_bridge *bridge = kunit_kzalloc(test, sizeof(*bridge), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, bridge);
	bridge->enable_device = centauri_test_enable_device;
	c->pdev->bus->bridge = &bridge->dev;
	device_initialize(&c->pdev->dev);
	KUNIT_EXPECT_EQ(test, centauri_probe(c->pdev, centauri_ids), -ENODEV);
}

static int centauri_test_no_cfg_read(struct pci_bus *bus, unsigned int devfn, int where, int size,
				     u32 *val)
{
	return PCIBIOS_DEVICE_NOT_FOUND;
}

static int centauri_test_no_cfg_write(struct pci_bus *bus, unsigned int devfn, int where, int size,
				      u32 val)
{
	return PCIBIOS_DEVICE_NOT_FOUND;
}

static struct pci_ops centauri_test_no_cfg = {
	.read = centauri_test_no_cfg_read,
	.write = centauri_test_no_cfg_write,
};

/* A function that is only frozen after a PCIe error is no such case: its chip is read. */
static void centauri_recover_frozen_function_test(struct kunit *test)
{
	struct centauri *c = centauri_test_alloc_started(test, pci_channel_io_frozen);
	void *bar = kunit_kzalloc(test, 0x8004, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, bar);
	c->bar = (__force void __iomem *)bar;
	writel(2, c->bar + 0x8000);
	c->pdev->bus->ops = &centauri_test_no_cfg;
	KUNIT_EXPECT_EQ(test, centauri_stage(c), 2U);
	/* Its DMA can't be shown to have stopped here, which ends the restart with a next try. */
	KUNIT_EXPECT_EQ(test, centauri_recover(c), -EBUSY);
	KUNIT_EXPECT_TRUE(test, c->link_ready);
}

static struct kunit_case centauri_pci_cases[] = {
	KUNIT_CASE(centauri_pm_prepare_refuses_active_recovery_test),
	KUNIT_CASE(centauri_pm_defers_and_requeues_recovery_test),
	KUNIT_CASE(centauri_pm_cancels_pending_recovery_test),
	KUNIT_CASE(centauri_pm_defers_pending_boot_test),
	KUNIT_CASE(centauri_pm_requeues_deferred_boot_test),
	KUNIT_CASE(centauri_pm_preserves_retry_backoff_test),
	KUNIT_CASE(centauri_removing_refuses_recovery_and_boot_test),
	KUNIT_CASE(centauri_ftab_validate_test),
	KUNIT_CASE(centauri_ftab_entry_test),
	KUNIT_CASE(centauri_aspm_sync_null_pdev_test),
	KUNIT_CASE(centauri_boot_stage_needs_warm_reset_test),
	KUNIT_CASE(centauri_recover_from_rom_test),
	KUNIT_CASE(centauri_image_freed_once_beta_runs_test),
	KUNIT_CASE(centauri_beta_fault_routes_to_owner_test),
	KUNIT_CASE(centauri_board_table_test),
	KUNIT_CASE(centauri_d3hot_pmctrl_test),
	KUNIT_CASE(centauri_control_sleep_no_ipc_test),
	KUNIT_CASE(centauri_recover_given_up_port_test),
	KUNIT_CASE(centauri_status_given_up_port_test),
	KUNIT_CASE(centauri_probe_given_up_port_test),
	KUNIT_CASE(centauri_recover_frozen_function_test),
	{}
};

static struct kunit_suite centauri_pci_suite = {
	.name = "apple-centauri-pci",
	.test_cases = centauri_pci_cases,
};

kunit_test_suite(centauri_pci_suite);
