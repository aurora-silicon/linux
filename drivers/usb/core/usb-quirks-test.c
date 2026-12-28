// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for USB device and hub quirk matching
 */

#include <kunit/test.h>
#include <kunit/visibility.h>
#include <linux/fwnode.h>
#include <linux/module.h>
#include <linux/usb.h>
#include <linux/usb/quirks.h>
#include <linux/usb/typec.h>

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

/* A hub that no table names gets no quirks. */
static void usb_quirks_generic_hub_test(struct kunit *test)
{
	struct usb_quirks_test *t = usb_quirks_test_hub(test, 0x1d6b, 0x0002);

	KUNIT_EXPECT_EQ(test, usb_detect_device_list_quirks(&t->udev), 0U);
	KUNIT_EXPECT_EQ(test, usb_hub_id_quirks(&t->intf), 0UL);
}

struct usb_hub_typec_test_ctx {
	struct usb_device hdev;
	struct usb_interface intf;
	struct usb_hub hub;
	struct usb_port *port_ptrs[2];
	struct usb_port ports[2];
	struct usb_device dummy_child;
	int get_calls;
	int put_calls;
	int get_ret;
};

static struct usb_hub_typec_test_ctx *hub_typec_active_ctx;

static int hub_typec_test_autopm_get(struct usb_interface *intf)
{
	hub_typec_active_ctx->get_calls++;
	return hub_typec_active_ctx->get_ret;
}

static void hub_typec_test_autopm_put(struct usb_interface *intf)
{
	hub_typec_active_ctx->put_calls++;
}

static struct usb_hub_typec_test_ctx *hub_typec_fixture(struct kunit *test)
{
	struct usb_hub_typec_test_ctx *ctx;
	int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	ctx->hdev.maxchild = 2;
	ctx->intf.dev.parent = &ctx->hdev.dev;
	ctx->hub.intfdev = &ctx->intf.dev;
	ctx->hub.hdev = &ctx->hdev;
	ctx->hub.ports = ctx->port_ptrs;
	ctx->hub.quirk_disable_autosuspend = 1;
	ctx->hub.autosuspend_held = true;
	spin_lock_init(&ctx->hub.typec_pm_lock);

	for (i = 0; i < 2; i++) {
		ctx->port_ptrs[i] = &ctx->ports[i];
		ctx->ports[i].hub = &ctx->hub;
		ctx->ports[i].portnum = i + 1;
		ctx->ports[i].connect_type = USB_PORT_CONNECT_TYPE_HOT_PLUG;
		INIT_LIST_HEAD(&ctx->ports[i].typec_listener.node);
	}

	hub_typec_active_ctx = ctx;
	return ctx;
}

struct hub_typec_test_listener {
	struct usb_typec_connector_listener base;
	enum usb_typec_connector_state last_state;
	int calls;
};

static void hub_typec_test_listener_notify(struct usb_typec_connector_listener *l,
					   enum usb_typec_connector_state state)
{
	struct hub_typec_test_listener *tl =
		container_of(l, struct hub_typec_test_listener, base);

	tl->last_state = state;
	tl->calls++;
}

static void usb_typec_connector_registry_test(struct kunit *test)
{
	struct fwnode_handle fw_a = {};
	struct fwnode_handle fw_b = {};
	struct hub_typec_test_listener l_a1 = {
		.base = { .fwnode = &fw_a, .notify = hub_typec_test_listener_notify },
	};
	struct hub_typec_test_listener l_a2 = {
		.base = { .fwnode = &fw_a, .notify = hub_typec_test_listener_notify },
	};
	struct hub_typec_test_listener l_b = {
		.base = { .fwnode = &fw_b, .notify = hub_typec_test_listener_notify },
	};

	INIT_LIST_HEAD(&l_a1.base.node);
	INIT_LIST_HEAD(&l_a2.base.node);
	INIT_LIST_HEAD(&l_b.base.node);

	/* Listener registered before connector sees UNBOUND, then live updates. */
	usb_typec_connector_register_listener(&l_a1.base);
	KUNIT_EXPECT_EQ(test, l_a1.calls, 1);
	KUNIT_EXPECT_EQ(test, l_a1.last_state, USB_TYPEC_CONNECTOR_UNBOUND);

	KUNIT_ASSERT_EQ(test,
			usb_typec_connector_update(&fw_a, USB_TYPEC_CONNECTOR_IDLE), 0);
	KUNIT_EXPECT_EQ(test, l_a1.calls, 2);
	KUNIT_EXPECT_EQ(test, l_a1.last_state, USB_TYPEC_CONNECTOR_IDLE);

	/* Duplicate state update is deduplicated. */
	KUNIT_ASSERT_EQ(test,
			usb_typec_connector_update(&fw_a, USB_TYPEC_CONNECTOR_IDLE), 0);
	KUNIT_EXPECT_EQ(test, l_a1.calls, 2);

	/* Second listener sharing fw_a (e.g. HS + SS ports) sees current state immediately. */
	usb_typec_connector_register_listener(&l_a2.base);
	KUNIT_EXPECT_EQ(test, l_a2.calls, 1);
	KUNIT_EXPECT_EQ(test, l_a2.last_state, USB_TYPEC_CONNECTOR_IDLE);

	/* Connector fw_b registered before listener in HOST_ACTIVE. */
	KUNIT_ASSERT_EQ(test,
			usb_typec_connector_update(&fw_b, USB_TYPEC_CONNECTOR_HOST_ACTIVE), 0);
	usb_typec_connector_register_listener(&l_b.base);
	KUNIT_EXPECT_EQ(test, l_b.calls, 1);
	KUNIT_EXPECT_EQ(test, l_b.last_state, USB_TYPEC_CONNECTOR_HOST_ACTIVE);

	/* Updating fw_a notifies both fw_a listeners and leaves fw_b untouched. */
	KUNIT_ASSERT_EQ(test,
			usb_typec_connector_update(&fw_a, USB_TYPEC_CONNECTOR_HOST_ACTIVE), 0);
	KUNIT_EXPECT_EQ(test, l_a1.last_state, USB_TYPEC_CONNECTOR_HOST_ACTIVE);
	KUNIT_EXPECT_EQ(test, l_a2.last_state, USB_TYPEC_CONNECTOR_HOST_ACTIVE);
	KUNIT_EXPECT_EQ(test, l_b.calls, 1);

	/* Unregistering fw_a notifies listeners with UNBOUND. */
	usb_typec_connector_unregister(&fw_a);
	KUNIT_EXPECT_EQ(test, l_a1.last_state, USB_TYPEC_CONNECTOR_UNBOUND);
	KUNIT_EXPECT_EQ(test, l_a2.last_state, USB_TYPEC_CONNECTOR_UNBOUND);

	usb_typec_connector_unregister_listener(&l_a1.base);
	usb_typec_connector_unregister_listener(&l_a2.base);
	usb_typec_connector_unregister_listener(&l_b.base);
	usb_typec_connector_unregister(&fw_b);
}

static void usb_hub_typec_autosuspend_lifecycle_test(struct kunit *test)
{
	struct usb_hub_typec_test_ctx *ctx = hub_typec_fixture(test);

	/* Before ports_ready, hub keeps its static hold. */
	ctx->ports[0].typec_state = USB_TYPEC_CONNECTOR_IDLE;
	ctx->ports[1].typec_state = USB_TYPEC_CONNECTOR_IDLE;
	KUNIT_EXPECT_TRUE(test, usb_hub_typec_want_autosuspend_hold(&ctx->hub));
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_TRUE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->put_calls, 0);

	/* With only one of two ports supervised, hub keeps its hold. */
	ctx->hub.ports_ready = true;
	ctx->ports[1].typec_state = USB_TYPEC_CONNECTOR_UNBOUND;
	KUNIT_EXPECT_TRUE(test, usb_hub_typec_want_autosuspend_hold(&ctx->hub));
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_TRUE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->put_calls, 0);

	/* Once both connectors are IDLE, hub releases its hold once. */
	ctx->ports[1].typec_state = USB_TYPEC_CONNECTOR_IDLE;
	KUNIT_EXPECT_FALSE(test, usb_hub_typec_want_autosuspend_hold(&ctx->hub));
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_FALSE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->put_calls, 1);

	/* Redundant sync while already released does not double-put. */
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_EQ(test, ctx->put_calls, 1);

	/* Plugging a USB host partner on port 1 wakes and holds the hub. */
	ctx->ports[0].typec_state = USB_TYPEC_CONNECTOR_HOST_ACTIVE;
	KUNIT_EXPECT_TRUE(test, usb_hub_typec_want_autosuspend_hold(&ctx->hub));
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_TRUE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->get_calls, 1);

	/* Unplugging port 1 while port 2 remains IDLE releases hold again. */
	ctx->ports[0].typec_state = USB_TYPEC_CONNECTOR_IDLE;
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_FALSE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->put_calls, 2);

	/* An attached USB child forces hold even if Type-C reports IDLE. */
	ctx->ports[1].child = &ctx->dummy_child;
	KUNIT_EXPECT_TRUE(test, usb_hub_typec_want_autosuspend_hold(&ctx->hub));
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_TRUE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->get_calls, 2);

	ctx->ports[1].child = NULL;
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_FALSE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->put_calls, 3);

	/* Unbinding a Type-C controller restores the static hold safely. */
	ctx->ports[0].typec_state = USB_TYPEC_CONNECTOR_UNBOUND;
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_TRUE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->get_calls, 3);
}

static void usb_hub_typec_mixed_ports_and_errors_test(struct kunit *test)
{
	struct usb_hub_typec_test_ctx *ctx = hub_typec_fixture(test);

	ctx->hub.ports_ready = true;

	/* Unused port does not block autosuspend when active port is IDLE. */
	ctx->ports[0].connect_type = USB_PORT_NOT_USED;
	ctx->ports[0].typec_state = USB_TYPEC_CONNECTOR_UNBOUND;
	ctx->ports[1].typec_state = USB_TYPEC_CONNECTOR_IDLE;
	KUNIT_EXPECT_FALSE(test, usb_hub_typec_want_autosuspend_hold(&ctx->hub));
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_FALSE(test, ctx->hub.autosuspend_held);
	KUNIT_EXPECT_EQ(test, ctx->put_calls, 1);

	/* Failed autopm get keeps autosuspend_held false so disconnect stays balanced. */
	ctx->get_ret = -ENODEV;
	ctx->ports[1].typec_state = USB_TYPEC_CONNECTOR_HOST_ACTIVE;
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_EQ(test, ctx->get_calls, 1);
	KUNIT_EXPECT_FALSE(test, ctx->hub.autosuspend_held);

	/* Disconnected hub ignores all further transitions. */
	ctx->get_ret = 0;
	ctx->hub.typec_disconnected = true;
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_EQ(test, ctx->get_calls, 1);
	KUNIT_EXPECT_FALSE(test, ctx->hub.autosuspend_held);

	/* A hub without HUB_QUIRK_DISABLE_AUTOSUSPEND never alters PM refs. */
	ctx->hub.typec_disconnected = false;
	ctx->hub.quirk_disable_autosuspend = 0;
	ctx->ports[1].typec_state = USB_TYPEC_CONNECTOR_HOST_ACTIVE;
	usb_hub_typec_sync_autosuspend(&ctx->hub, hub_typec_test_autopm_get,
				       hub_typec_test_autopm_put);
	KUNIT_EXPECT_EQ(test, ctx->get_calls, 1);
}

static struct kunit_case usb_quirks_test_cases[] = {
	KUNIT_CASE(usb_quirks_vl122_test),
	KUNIT_CASE(usb_quirks_vl822_test),
	KUNIT_CASE(usb_quirks_other_via_hub_test),
	KUNIT_CASE(usb_quirks_apple_front_hub_test),
	KUNIT_CASE(usb_quirks_generic_hub_test),
	KUNIT_CASE(usb_typec_connector_registry_test),
	KUNIT_CASE(usb_hub_typec_autosuspend_lifecycle_test),
	KUNIT_CASE(usb_hub_typec_mixed_ports_and_errors_test),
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
