// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for USB device and hub quirk matching
 */

#include <kunit/test.h>
#include <kunit/visibility.h>
#include <linux/module.h>
#include <linux/usb.h>
#include <linux/usb/quirks.h>

/* hub.h includes usb.h, which has no include guard */
#include "hub.h"

struct usb_quirks_test {
	struct usb_device udev;
	struct usb_interface intf;
	struct usb_host_interface alt;
};

static struct usb_quirks_test *usb_quirks_test_hub(struct kunit *test, u16 vid, u16 pid)
{
	struct usb_quirks_test *t;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);

	t->udev.descriptor.idVendor = cpu_to_le16(vid);
	t->udev.descriptor.idProduct = cpu_to_le16(pid);
	t->udev.descriptor.bDeviceClass = USB_CLASS_HUB;
	t->alt.desc.bInterfaceClass = USB_CLASS_HUB;
	t->intf.altsetting = &t->alt;
	t->intf.cur_altsetting = &t->alt;
	t->intf.num_altsetting = 1;
	t->intf.dev.parent = &t->udev.dev;

	return t;
}

/*
 * The VIA Labs VL122 hub on the Apple J700 signals no remote wakeup while it is
 * suspended, neither for its own ports nor from below. It stays out of autosuspend
 * and keeps its wakeup setting, and is kept awake in suspend-to-idle instead.
 */
static void usb_quirks_vl122_test(struct kunit *test)
{
	struct usb_quirks_test *t = usb_quirks_test_hub(test, 0x2109, 0x2122);
	u32 quirks = usb_detect_device_list_quirks(&t->udev);

	KUNIT_EXPECT_FALSE(test, quirks & USB_QUIRK_IGNORE_REMOTE_WAKEUP);
	KUNIT_EXPECT_TRUE(test, quirks & USB_QUIRK_HUB_NO_SUSPENDED_WAKEUP);
	KUNIT_EXPECT_TRUE(test, quirks & USB_QUIRK_HUB_NO_SUSPENDED_PORT_WAKEUP);
	KUNIT_EXPECT_TRUE(test, usb_hub_id_quirks(&t->intf) & HUB_QUIRK_DISABLE_AUTOSUSPEND);
}

/*
 * The VIA Labs VL822 USB 2.0 hub passes on no remote wakeup from below while it
 * is suspended. It is kept awake in suspend-to-idle and keeps its autosuspend.
 */
static void usb_quirks_vl822_test(struct kunit *test)
{
	struct usb_quirks_test *t = usb_quirks_test_hub(test, 0x2109, 0x2822);

	KUNIT_EXPECT_EQ(test, usb_detect_device_list_quirks(&t->udev),
			USB_QUIRK_HUB_NO_SUSPENDED_WAKEUP);
	KUNIT_EXPECT_EQ(test, usb_hub_id_quirks(&t->intf), 0UL);
}

/* Another VIA Labs hub keeps its own device quirk and no hub quirk. */
static void usb_quirks_other_via_hub_test(struct kunit *test)
{
	struct usb_quirks_test *t = usb_quirks_test_hub(test, 0x2109, 0x2817);

	KUNIT_EXPECT_EQ(test, usb_detect_device_list_quirks(&t->udev), USB_QUIRK_NO_LPM);
	KUNIT_EXPECT_EQ(test, usb_hub_id_quirks(&t->intf), 0UL);
}

/*
 * The internal front USB-C hub on the M6 Mac mini (J873g, 05ac:800f USB2 and
 * 05ac:8010 USB3.1) signals a plug into a suspended port, so neither half is
 * kept out of autosuspend. The USB 2.0 half holds that signal back for up to
 * 2 seconds after it was suspended, unless it was primed for it before.
 */
static void usb_quirks_apple_front_hub_test(struct kunit *test)
{
	struct usb_quirks_test *usb2 = usb_quirks_test_hub(test, 0x05ac, 0x800f);
	struct usb_quirks_test *usb3 = usb_quirks_test_hub(test, 0x05ac, 0x8010);

	KUNIT_EXPECT_EQ(test, usb_hub_id_quirks(&usb2->intf),
			(unsigned long)HUB_QUIRK_SLOW_WAKEUP);
	KUNIT_EXPECT_EQ(test, usb_hub_id_quirks(&usb3->intf), 0UL);
}

static const struct usb_device_descriptor usb_quirks_realtek_hub = {
	.bLength = USB_DT_DEVICE_SIZE,
	.bDescriptorType = USB_DT_DEVICE,
	.bcdUSB = cpu_to_le16(0x0210),
	.bDeviceClass = USB_CLASS_HUB,
	.bDeviceProtocol = USB_HUB_PR_HS_SINGLE_TT,
	.bMaxPacketSize0 = 64,
	.idVendor = cpu_to_le16(0x0bda),
	.idProduct = cpu_to_le16(0x5423),
	.bcdDevice = cpu_to_le16(0x0104),
	.bNumConfigurations = 1,
};

/*
 * A Realtek hub that answers as 0b00 instead of 0bda after a reset, or the other
 * way round, is still the same hub. One that differs in anything else as well is
 * another, and so is a device that isn't a hub.
 */
static void usb_quirks_realtek_hub_vendor_id_test(struct kunit *test)
{
	struct usb_device_descriptor old = usb_quirks_realtek_hub;
	struct usb_device_descriptor new = old;

	KUNIT_EXPECT_FALSE(test, usb_device_descriptor_changed(&old, &new));
	new.idVendor = cpu_to_le16(0x0b00);
	KUNIT_EXPECT_FALSE(test, usb_device_descriptor_changed(&old, &new));
	KUNIT_EXPECT_FALSE(test, usb_device_descriptor_changed(&new, &old));
	KUNIT_EXPECT_FALSE(test, usb_device_descriptor_changed(&new, &new));

	new.idProduct = cpu_to_le16(0x0423);
	KUNIT_EXPECT_TRUE(test, usb_device_descriptor_changed(&old, &new));
	new.idProduct = old.idProduct;
	new.bcdDevice = cpu_to_le16(0x0105);
	KUNIT_EXPECT_TRUE(test, usb_device_descriptor_changed(&old, &new));
	new.bcdDevice = old.bcdDevice;
	new.bNumConfigurations = 2;
	KUNIT_EXPECT_TRUE(test, usb_device_descriptor_changed(&old, &new));
	new.bNumConfigurations = old.bNumConfigurations;
	new.bDeviceClass = USB_CLASS_PER_INTERFACE;
	KUNIT_EXPECT_TRUE(test, usb_device_descriptor_changed(&old, &new));

	/* A disk or a card reader: its vendor ID is part of what tells it apart. */
	old.bDeviceClass = USB_CLASS_PER_INTERFACE;
	KUNIT_EXPECT_TRUE(test, usb_device_descriptor_changed(&old, &new));
}

/*
 * Any other vendor ID that differs is another hub, even with all the rest equal:
 * neither of the two IDs above goes with a third one, whichever side it is on.
 */
static void usb_quirks_other_hub_vendor_id_test(struct kunit *test)
{
	static const u16 realtek[] = { 0x0bda, 0x0b00 };
	/* Hub vendors, no ID at all, and the two IDs off by a bit or byte-swapped. */
	static const u16 others[] = {
		0x05e3, 0x2109, 0x0424, 0x0451, 0x04b4, 0x05ac, 0x1d6b, 0x0000, 0xffff,
		0x0bdb, 0x0bd8, 0x0b01, 0x0a00, 0xda0b, 0x000b,
	};
	struct usb_device_descriptor old = usb_quirks_realtek_hub;
	struct usb_device_descriptor new = old;
	unsigned int i, j;

	for (i = 0; i < ARRAY_SIZE(others); i++) {
		for (j = 0; j < ARRAY_SIZE(realtek); j++) {
			old.idVendor = cpu_to_le16(realtek[j]);
			new.idVendor = cpu_to_le16(others[i]);
			KUNIT_EXPECT_TRUE_MSG(test, usb_device_descriptor_changed(&old, &new),
					      "%04x to %04x", realtek[j], others[i]);
			KUNIT_EXPECT_TRUE_MSG(test, usb_device_descriptor_changed(&new, &old),
					      "%04x to %04x", others[i], realtek[j]);
		}
		for (j = 0; j < ARRAY_SIZE(others); j++) {
			old.idVendor = cpu_to_le16(others[j]);
			new.idVendor = cpu_to_le16(others[i]);
			KUNIT_EXPECT_EQ_MSG(test, usb_device_descriptor_changed(&old, &new), i != j,
					    "%04x to %04x", others[j], others[i]);
		}
	}
}

/* A hub that no table names gets no quirks. */
static void usb_quirks_generic_hub_test(struct kunit *test)
{
	struct usb_quirks_test *t = usb_quirks_test_hub(test, 0x1d6b, 0x0002);

	KUNIT_EXPECT_EQ(test, usb_detect_device_list_quirks(&t->udev), 0U);
	KUNIT_EXPECT_EQ(test, usb_hub_id_quirks(&t->intf), 0UL);
}

static struct kunit_case usb_quirks_test_cases[] = {
	KUNIT_CASE(usb_quirks_vl122_test),
	KUNIT_CASE(usb_quirks_vl822_test),
	KUNIT_CASE(usb_quirks_other_via_hub_test),
	KUNIT_CASE(usb_quirks_apple_front_hub_test),
	KUNIT_CASE(usb_quirks_realtek_hub_vendor_id_test),
	KUNIT_CASE(usb_quirks_other_hub_vendor_id_test),
	KUNIT_CASE(usb_quirks_generic_hub_test),
	{}
};

static struct kunit_suite usb_quirks_test_suite = {
	.name = "usb_quirks",
	.test_cases = usb_quirks_test_cases,
};

kunit_test_suite(usb_quirks_test_suite);

MODULE_DESCRIPTION("KUnit tests for USB device and hub quirk matching");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
