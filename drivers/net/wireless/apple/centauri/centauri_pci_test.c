// SPDX-License-Identifier: GPL-2.0-only
/* Included by centauri_pci.c to exercise the recovery/PM notifier state machine. */
#include <kunit/device.h>
#include <kunit/test.h>

static struct centauri *centauri_test_alloc(struct kunit *test)
{
	struct centauri *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, c);
	mutex_init(&c->boot_lock);
	spin_lock_init(&c->recover_lock);
	INIT_DELAYED_WORK(&c->recover_work, centauri_recover_worker);
	INIT_DELAYED_WORK(&c->boot_work, centauri_boot_worker);
	c->warm_reset = true;
	return c;
}

static const struct centauri_soc centauri_test_soc = { .chip_id = 0x8142 };
static const struct centauri_board centauri_test_board = {
	.firmware = "old-ftab.bin", .board_word = 0x00248142,
};

static struct device *centauri_test_node(struct kunit *test, const struct property_entry *props)
{
	struct device *dev = kunit_device_register(test, "centauri-node");

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, device_create_managed_software_node(dev, props, NULL), 0);
	return dev;
}

/* The ROM is told what the device tree says, or nothing: never a guess from a wrong value. */
static void centauri_board_word_test(struct kunit *test)
{
	static const struct {
		u32 value, listed, unlisted;
	} cases[] = {
		{ 0x00248142, 0x00248142, 0x00248142 },
		{ 0x00268142, 0, 0x00268142 },	/* another board of this SoC */
		{ 0x00248152, 0, 0 },		/* another SoC */
		{ 0, 0, 0 },
	};
	const struct centauri_board *board = &centauri_test_board;
	const struct centauri_soc *soc = &centauri_test_soc;
	struct device *dev;
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct property_entry props[] = {
			PROPERTY_ENTRY_U32("apple,centauri-platform-id", cases[i].value),
			{}
		};

		dev = centauri_test_node(test, props);
		KUNIT_EXPECT_EQ(test, centauri_board_word(dev, soc, board), cases[i].listed);
		KUNIT_EXPECT_EQ(test, centauri_board_word(dev, soc, NULL), cases[i].unlisted);
		KUNIT_EXPECT_EQ(test, centauri_board_word(dev, NULL, board), 0U);
		kunit_device_unregister(test, dev);
	}
}

/* A tree from before the property: only a board in the table has a word. */
static void centauri_board_word_absent_test(struct kunit *test)
{
	static const struct property_entry none[] = { {} };
	static const struct property_entry empty[] = {
		PROPERTY_ENTRY_BOOL("apple,centauri-platform-id"),
		{}
	};
	const struct centauri_board *board = &centauri_test_board;
	const struct centauri_soc *soc = &centauri_test_soc;
	struct device *dev = centauri_test_node(test, none);

	KUNIT_EXPECT_EQ(test, centauri_board_word(dev, soc, board), 0x00248142U);
	KUNIT_EXPECT_EQ(test, centauri_board_word(dev, soc, NULL), 0U);
	KUNIT_EXPECT_EQ(test, centauri_board_word(dev, NULL, board), 0U);
	kunit_device_unregister(test, dev);

	/* The property without a value is a wrong one, not a missing one. */
	dev = centauri_test_node(test, empty);
	KUNIT_EXPECT_EQ(test, centauri_board_word(dev, soc, board), 0U);
}

static void centauri_firmware_names_test(struct kunit *test)
{
	static const char * const two[] = { "new-ftab.bin", "old-ftab.bin" };
	static const struct property_entry none[] = { {} };
	static const struct property_entry one_name[] = {
		PROPERTY_ENTRY_STRING("firmware-name", "new-ftab.bin"),
		{}
	};
	static const struct property_entry two_names[] = {
		PROPERTY_ENTRY_STRING_ARRAY("firmware-name", two),
		{}
	};
	const struct centauri_board *board = &centauri_test_board;
	const char *names[CENTAURI_FW_NAMES];
	struct device *dev = centauri_test_node(test, none);

	KUNIT_EXPECT_EQ(test, centauri_firmware_names(dev, NULL, names), 0);
	KUNIT_ASSERT_EQ(test, centauri_firmware_names(dev, board, names), 1);
	KUNIT_EXPECT_STREQ(test, names[0], "old-ftab.bin");
	kunit_device_unregister(test, dev);

	dev = centauri_test_node(test, one_name);
	KUNIT_EXPECT_EQ(test, centauri_firmware_names(dev, NULL, names), 1);
	KUNIT_ASSERT_EQ(test, centauri_firmware_names(dev, board, names), 2);
	KUNIT_EXPECT_STREQ(test, names[0], "new-ftab.bin");
	KUNIT_EXPECT_STREQ(test, names[1], "old-ftab.bin");
	kunit_device_unregister(test, dev);

	dev = centauri_test_node(test, two_names);
	KUNIT_EXPECT_EQ(test, centauri_firmware_names(dev, NULL, names), 2);
	/* The table's name is not tried twice. */
	KUNIT_ASSERT_EQ(test, centauri_firmware_names(dev, board, names), 2);
	KUNIT_EXPECT_STREQ(test, names[0], "new-ftab.bin");
	KUNIT_EXPECT_STREQ(test, names[1], "old-ftab.bin");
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

static struct kunit_case centauri_pci_cases[] = {
	KUNIT_CASE(centauri_board_word_test),
	KUNIT_CASE(centauri_board_word_absent_test),
	KUNIT_CASE(centauri_firmware_names_test),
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
	{}
};

static struct kunit_suite centauri_pci_suite = {
	.name = "apple-centauri-pci",
	.test_cases = centauri_pci_cases,
};

kunit_test_suite(centauri_pci_suite);
