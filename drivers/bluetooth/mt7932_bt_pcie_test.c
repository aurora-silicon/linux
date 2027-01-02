// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for mt7932_bt_pcie's HCI packet checks, board-file validation,
 * and boot-state / FLR-scope / DMA-release helpers. Built as part of
 * mt7932_bt_pcie.c, so the tests reach its static helpers.
 */
#include <kunit/test.h>

static void bt7932_hci_length_command_test(struct kunit *test)
{
	/* HCI_Reset (0x0c03) and a command carrying two parameter bytes. */
	static const u8 reset[] = { 0x03, 0x0c, 0x00 };
	static const u8 command[] = { 0x1a, 0xfc, 0x02, 0x11, 0x22, 0x33 };

	KUNIT_EXPECT_TRUE(test, bt7932_hci_length(HCI_COMMAND_PKT, reset, sizeof(reset)));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_COMMAND_PKT, reset, 2));
	KUNIT_EXPECT_TRUE(test, bt7932_hci_length(HCI_COMMAND_PKT, command, 5));
	/* One byte short of, and one byte past, the declared length. */
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_COMMAND_PKT, command, 4));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_COMMAND_PKT, command, 6));
}

static void bt7932_hci_length_event_test(struct kunit *test)
{
	/* Command Complete for HCI_Reset with status 0, then one spare byte. */
	static const u8 event[] = { 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00, 0xff };

	KUNIT_EXPECT_TRUE(test, bt7932_hci_length(HCI_EVENT_PKT, event, 6));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_EVENT_PKT, event, 5));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_EVENT_PKT, event, 7));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_EVENT_PKT, event, 1));
}

static void bt7932_hci_length_data_test(struct kunit *test)
{
	/* ACL and ISO lengths are 16-bit; ISO keeps two flag bits on top. */
	static const u8 acl[] = { 0x01, 0x20, 0x02, 0x00, 0xaa, 0xbb };
	static const u8 sco[] = { 0x01, 0x00, 0x01, 0xcc };
	static const u8 iso[] = { 0x01, 0x00, 0x01, 0xc0, 0xdd };
	static const u8 long_acl[] = { 0x01, 0x20, 0x00, 0x01 };

	KUNIT_EXPECT_TRUE(test, bt7932_hci_length(HCI_ACLDATA_PKT, acl, sizeof(acl)));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_ACLDATA_PKT, acl, 5));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_ACLDATA_PKT, acl, 3));
	/* A 256-byte ACL payload must not be satisfied by its header alone. */
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_ACLDATA_PKT, long_acl, sizeof(long_acl)));
	KUNIT_EXPECT_TRUE(test, bt7932_hci_length(HCI_SCODATA_PKT, sco, sizeof(sco)));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_SCODATA_PKT, sco, 3));
	KUNIT_EXPECT_TRUE(test, bt7932_hci_length(HCI_ISODATA_PKT, iso, sizeof(iso)));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_ISODATA_PKT, iso, 4));
}

static bool bt7932_test_wifi_up;

static bool bt7932_test_ready(struct pci_dev *wifi)
{
	return bt7932_test_wifi_up;
}

static void bt7932_wifi_state_test(struct kunit *test)
{
	static struct mt7932_softmac_driver softmac = {
		.driver.driver.name = MT7932_SOFTMAC_NAME,
		.ready = bt7932_test_ready,
	};
	static struct device_driver other = { .name = "vfio-pci" };
	struct pci_dev *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	bt7932_test_wifi_up = true;
	/* No driver, one that has just gone, or a foreign one: try again later. */
	KUNIT_EXPECT_EQ(test, bt7932_wifi_state(wifi, false), -EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, bt7932_wifi_state(wifi, true), -EPROBE_DEFER);
	wifi->dev.driver = &softmac.driver.driver;
	KUNIT_EXPECT_EQ(test, bt7932_wifi_state(wifi, false), -EPROBE_DEFER);
	wifi->dev.driver = &other;
	KUNIT_EXPECT_EQ(test, bt7932_wifi_state(wifi, true), -EPROBE_DEFER);
	/* The optional driver, running and with a failed start. */
	wifi->dev.driver = &softmac.driver.driver;
	KUNIT_EXPECT_EQ(test, bt7932_wifi_state(wifi, true), 0);
	bt7932_test_wifi_up = false;
	KUNIT_EXPECT_EQ(test, bt7932_wifi_state(wifi, true), -ENODEV);
}

static void bt7932_trylock_wifi_test(struct kunit *test)
{
	struct pci_dev *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	unsigned long start;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	mutex_init(&wifi->dev.mutex);
	/* Held as by a removal: give up before mt_function_reset() does. */
	device_lock(&wifi->dev);
	start = jiffies;
	KUNIT_EXPECT_FALSE(test, bt7932_trylock_wifi(wifi));
	KUNIT_EXPECT_LT(test, jiffies_to_msecs(jiffies - start), 450U);
	device_unlock(&wifi->dev);
	KUNIT_EXPECT_TRUE(test, bt7932_trylock_wifi(wifi));
	device_unlock(&wifi->dev);
}

static void bt7932_hci_length_type_test(struct kunit *test)
{
	static const u8 packet[] = { 0x00, 0x00, 0x00, 0x00 };

	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(HCI_VENDOR_PKT, packet, sizeof(packet)));
	KUNIT_EXPECT_FALSE(test, bt7932_hci_length(0, packet, sizeof(packet)));
}

#define BT7932_TEST_PTX_SIZE 198

/* A well-formed container with synthetic record contents. */
static void bt7932_test_ptx(u8 *data)
{
	static const u32 types[] = { 0x101, 0x201, 0x301, 0x401 };
	static const u32 sizes[] = { 14, 44, 44, 0 };
	u32 offset = 96, sum, i, j;

	memset(data, 0, BT7932_TEST_PTX_SIZE);
	memcpy(data, "BLOB", 4);
	put_unaligned_le32(96, data + 4);
	put_unaligned_le16(1, data + 8);
	put_unaligned_le16(ARRAY_SIZE(types), data + 10);
	for (i = 0; i < ARRAY_SIZE(types); i++) {
		u8 *record = data + 16 + i * 20;

		for (j = 0, sum = 0; j < sizes[i]; j++) {
			data[offset + j] = 0x40 + i * 16 + j;
			sum += data[offset + j];
		}
		put_unaligned_le32(types[i], record);
		put_unaligned_le32(offset, record + 4);
		put_unaligned_le32(sizes[i], record + 8);
		put_unaligned_le32(sum, record + 12);
		offset += sizes[i];
	}
}

static void bt7932_validate_ptx_test(struct kunit *test)
{
	u8 *data = kunit_kzalloc(test, BT7932_TEST_PTX_SIZE + 1, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, data);
	bt7932_test_ptx(data);
	KUNIT_EXPECT_EQ(test, bt7932_validate_ptx(data, BT7932_TEST_PTX_SIZE), 0);
	KUNIT_EXPECT_EQ(test, bt7932_validate_ptx(data, BT7932_TEST_PTX_SIZE - 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, bt7932_validate_ptx(data, BT7932_TEST_PTX_SIZE + 1), -EINVAL);

	/* A payload byte that no longer matches its record's checksum. */
	data[120]++;
	KUNIT_EXPECT_EQ(test, bt7932_validate_ptx(data, BT7932_TEST_PTX_SIZE), -EINVAL);

	bt7932_test_ptx(data);
	data[0] = 'b';
	KUNIT_EXPECT_EQ(test, bt7932_validate_ptx(data, BT7932_TEST_PTX_SIZE), -EINVAL);

	/* A record of the wrong type in the first slot. */
	bt7932_test_ptx(data);
	put_unaligned_le32(0x201, data + 16);
	KUNIT_EXPECT_EQ(test, bt7932_validate_ptx(data, BT7932_TEST_PTX_SIZE), -EINVAL);

	/* A record length other than the one its type has. */
	bt7932_test_ptx(data);
	put_unaligned_le32(45, data + 16 + 2 * 20 + 8);
	KUNIT_EXPECT_EQ(test, bt7932_validate_ptx(data, BT7932_TEST_PTX_SIZE), -EINVAL);
}

static void bt7932_boot_state_test(struct kunit *test)
{
	/* Cold ROM states for B0 (rom=0) and B1 (rom=1) with Wi-Fi running. */
	KUNIT_EXPECT_TRUE(test, bt7932_boot_cold(0x8002f000));
	KUNIT_EXPECT_TRUE(test, bt7932_boot_cold(0x8002f010));
	KUNIT_EXPECT_TRUE(test, bt7932_boot_cold(0x8002c810));
	KUNIT_EXPECT_FALSE(test, bt7932_boot_stale(0x8002f000));
	KUNIT_EXPECT_FALSE(test, bt7932_boot_stale(0x8002f010));
	KUNIT_EXPECT_FALSE(test, bt7932_boot_stale(0x8002c810));

	/* Firmware still loaded after a link-up restart (boot & 0xf == 2). */
	KUNIT_EXPECT_FALSE(test, bt7932_boot_cold(0x8002f012));
	KUNIT_EXPECT_TRUE(test, bt7932_boot_stale(0x8002f012));
	KUNIT_EXPECT_TRUE(test, bt7932_boot_stale(0x8002f001));

	/* Unsupported ROM revision or bus error (all-ones) is neither cold nor resettable. */
	KUNIT_EXPECT_FALSE(test, bt7932_boot_cold(0x8002f020));
	KUNIT_EXPECT_FALSE(test, bt7932_boot_stale(0x8002f022));
	KUNIT_EXPECT_FALSE(test, bt7932_boot_cold(U32_MAX));
	KUNIT_EXPECT_FALSE(test, bt7932_boot_stale(U32_MAX));
}

static void bt7932_flr_scope_test(struct kunit *test)
{
	/* Only Bluetooth nibble cleared: Wi-Fi nibble (bits 19:16) untouched. */
	KUNIT_EXPECT_FALSE(test, bt7932_flr_wifi_changed(0x8002f012, 0x8002f010));
	KUNIT_EXPECT_FALSE(test, bt7932_flr_wifi_changed(0x8000f010, 0x8000f010));
	/* Wi-Fi nibble changed across function 1 FLR must trigger warning predicate. */
	KUNIT_EXPECT_TRUE(test, bt7932_flr_wifi_changed(0x8002f012, 0x8000f010));
	KUNIT_EXPECT_FALSE(test, bt7932_flr_wifi_changed(U32_MAX, 0x8002f010));
	KUNIT_EXPECT_FALSE(test, bt7932_flr_wifi_changed(0x8002f012, U32_MAX));
}

static void bt7932_release_dma_test(struct kunit *test)
{
	/* Unretained allocations always release. */
	KUNIT_EXPECT_TRUE(test, bt7932_release_dma(false, false, false));
	KUNIT_EXPECT_TRUE(test, bt7932_release_dma(true, false, false));
	/* Retained allocations release if FLR succeeded OR quiesced drain succeeded. */
	KUNIT_EXPECT_TRUE(test, bt7932_release_dma(true, true, true));
	KUNIT_EXPECT_TRUE(test, bt7932_release_dma(true, false, true));
	KUNIT_EXPECT_TRUE(test, bt7932_release_dma(false, true, true));
	/* Retain DMA only when both FLR and quiesced drain failed. */
	KUNIT_EXPECT_FALSE(test, bt7932_release_dma(false, false, true));
}

static void bt7932_host_supported_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, bt7932_devfn_supported(PCI_DEVFN(0, 1)));
	KUNIT_EXPECT_FALSE(test, bt7932_devfn_supported(PCI_DEVFN(0, 0)));
	KUNIT_EXPECT_FALSE(test, bt7932_devfn_supported(PCI_DEVFN(1, 1)));
	KUNIT_EXPECT_FALSE(test, bt7932_devfn_supported(PCI_DEVFN(0, 2)));
	KUNIT_EXPECT_FALSE(test, bt7932_host_supported(NULL));
}

static struct kunit_case bt7932_test_cases[] = {
	KUNIT_CASE(bt7932_hci_length_command_test),
	KUNIT_CASE(bt7932_hci_length_event_test),
	KUNIT_CASE(bt7932_hci_length_data_test),
	KUNIT_CASE(bt7932_hci_length_type_test),
	KUNIT_CASE(bt7932_wifi_state_test),
	KUNIT_CASE(bt7932_trylock_wifi_test),
	KUNIT_CASE(bt7932_validate_ptx_test),
	KUNIT_CASE(bt7932_boot_state_test),
	KUNIT_CASE(bt7932_flr_scope_test),
	KUNIT_CASE(bt7932_release_dma_test),
	KUNIT_CASE(bt7932_host_supported_test),
	{}
};

static struct kunit_suite bt7932_test_suite = {
	.name = "mt7932-bt-pcie",
	.test_cases = bt7932_test_cases,
};

kunit_test_suite(bt7932_test_suite);
