// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for usb_hub_port_power_off() and usb_hub_port_power_on().
 *
 * The tests run on a host controller made of software: a USB2 and a
 * SuperSpeed root hub with one port each, peered as on an xHCI, so that the
 * hub driver, the port devices and their runtime PM are the real ones. The
 * controller only keeps the status of its ports, and no device ever connects.
 * Port attributes are written through sysfs, as userspace writes them.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/mount.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/usb/ch11.h>
#include <linux/usb/hcd.h>
#include <linux/usb/of.h>

#include "hub.h"

struct port_power_test_hc {
	spinlock_t lock;	/* protects the port status, as hub_wq reads it too */
	u16 status;
	u16 change;
	unsigned int power_ons;
	bool fail_power_off;
	unsigned int warm_resets;
	unsigned int detect_restarts;
	bool connect_on_warm;
	bool connect_on_detect;
	bool fail_warm_reset;
};

struct port_power_test {
	struct usb_hcd *hcd;
	struct usb_hcd *shared_hcd;
	struct usb_device *hs_root;
	struct usb_device *ss_root;
	struct device *hs_port;
	struct device *ss_port;
	struct vfsmount *sysfs;
};

static const struct {
	struct usb_bos_descriptor bos;
	struct usb_ss_cap_descriptor ss_cap;
} __packed port_power_test_bos = {
	.bos = {
		.bLength = USB_DT_BOS_SIZE,
		.bDescriptorType = USB_DT_BOS,
		.wTotalLength = cpu_to_le16(sizeof(port_power_test_bos)),
		.bNumDeviceCaps = 1,
	},
	.ss_cap = {
		.bLength = USB_DT_USB_SS_CAP_SIZE,
		.bDescriptorType = USB_DT_DEVICE_CAPABILITY,
		.bDevCapabilityType = USB_SS_CAP_TYPE,
		.wSpeedSupported = cpu_to_le16(USB_5GBPS_OPERATION),
		.bFunctionalitySupport = USB_LOW_SPEED_OPERATION,
	},
};

static struct port_power_test_hc *port_power_test_hc(struct usb_hcd *hcd)
{
	return (struct port_power_test_hc *)hcd->hcd_priv;
}

static u16 port_power_test_power_bit(struct usb_hcd *hcd)
{
	return hcd->speed >= HCD_USB3 ? USB_SS_PORT_STAT_POWER : USB_PORT_STAT_POWER;
}

static void port_power_test_set_power(struct usb_hcd *hcd, bool on)
{
	struct port_power_test_hc *hc = port_power_test_hc(hcd);

	if (on) {
		hc->status |= port_power_test_power_bit(hcd);
		hc->power_ons++;
	} else {
		hc->status &= ~port_power_test_power_bit(hcd);
	}
	if (hcd->speed >= HCD_USB3) {
		hc->status &= ~USB_PORT_STAT_LINK_STATE;
		hc->status |= on ? USB_SS_PORT_LS_RX_DETECT : USB_SS_PORT_LS_SS_DISABLED;
	}
}

static bool port_power_test_powered(struct usb_hcd *hcd)
{
	struct port_power_test_hc *hc = port_power_test_hc(hcd);

	guard(spinlock_irqsave)(&hc->lock);
	return hc->status & port_power_test_power_bit(hcd);
}

static unsigned int port_power_test_power_ons(struct usb_hcd *hcd)
{
	struct port_power_test_hc *hc = port_power_test_hc(hcd);

	guard(spinlock_irqsave)(&hc->lock);
	return hc->power_ons;
}

static void port_power_test_hub_descriptor(struct usb_hcd *hcd, struct usb_hub_descriptor *desc)
{
	memset(desc, 0, sizeof(*desc));
	desc->bNbrPorts = 1;
	desc->wHubCharacteristics = cpu_to_le16(HUB_CHAR_INDV_PORT_LPSM | HUB_CHAR_NO_OCPM);
	desc->bPwrOn2PwrGood = 1;
	if (hcd->speed >= HCD_USB3) {
		desc->bDescriptorType = USB_DT_SS_HUB;
		desc->bDescLength = USB_DT_SS_HUB_SIZE;
	} else {
		desc->bDescriptorType = USB_DT_HUB;
		desc->bDescLength = USB_DT_HUB_NONVAR_SIZE + 2;
		desc->u.hs.DeviceRemovable[1] = 0xff;
	}
}

static u16 port_power_test_change_bit(u16 feature)
{
	switch (feature) {
	case USB_PORT_FEAT_C_CONNECTION:
		return USB_PORT_STAT_C_CONNECTION;
	case USB_PORT_FEAT_C_ENABLE:
		return USB_PORT_STAT_C_ENABLE;
	case USB_PORT_FEAT_C_RESET:
		return USB_PORT_STAT_C_RESET;
	case USB_PORT_FEAT_C_BH_PORT_RESET:
		return USB_PORT_STAT_C_BH_RESET;
	case USB_PORT_FEAT_C_PORT_LINK_STATE:
		return USB_PORT_STAT_C_LINK_STATE;
	}
	return 0;
}

static int port_power_test_hub_control(struct usb_hcd *hcd, u16 type_req, u16 value, u16 index,
				       char *buf, u16 length)
{
	struct port_power_test_hc *hc = port_power_test_hc(hcd);

	switch (type_req) {
	case DeviceRequest | USB_REQ_GET_DESCRIPTOR:
		if (hcd->speed < HCD_USB3 || value >> 8 != USB_DT_BOS)
			return -EPIPE;
		length = min_t(u16, length, sizeof(port_power_test_bos));
		memcpy(buf, &port_power_test_bos, length);
		return length;
	case GetHubDescriptor:
		port_power_test_hub_descriptor(hcd, (struct usb_hub_descriptor *)buf);
		return 0;
	case GetHubStatus:
		memset(buf, 0, 4);
		return 0;
	}

	if ((index & 0xff) != 1)
		return -EPIPE;

	guard(spinlock_irqsave)(&hc->lock);
	switch (type_req) {
	case GetPortStatus:
		put_unaligned_le16(hc->status, buf);
		put_unaligned_le16(hc->change, buf + 2);
		return 0;
	case SetPortFeature:
		if (value == USB_PORT_FEAT_POWER)
			port_power_test_set_power(hcd, true);
		else if (value == USB_PORT_FEAT_RESET)
			hc->change |= USB_PORT_STAT_C_RESET;
		else if (value == USB_PORT_FEAT_BH_PORT_RESET) {
			hc->warm_resets++;
			if (hc->fail_warm_reset)
				return -EIO;
			hc->change |= USB_PORT_STAT_C_RESET | USB_PORT_STAT_C_BH_RESET;
			if (hc->connect_on_warm) {
				hc->status &= ~USB_PORT_STAT_LINK_STATE;
				hc->status |= USB_PORT_STAT_CONNECTION | USB_PORT_STAT_ENABLE;
			}
		} else if (value == USB_PORT_FEAT_LINK_STATE) {
			u16 state = (index >> 3) & USB_PORT_STAT_LINK_STATE;

			hc->status &= ~USB_PORT_STAT_LINK_STATE;
			hc->status |= state;
			if (state == USB_SS_PORT_LS_SS_DISABLED)
				hc->status &= ~(USB_PORT_STAT_CONNECTION | USB_PORT_STAT_ENABLE);
			if (state == USB_SS_PORT_LS_RX_DETECT) {
				hc->detect_restarts++;
				if (hc->connect_on_detect) {
					hc->status &= ~USB_PORT_STAT_LINK_STATE;
					hc->status |= USB_PORT_STAT_CONNECTION |
						      USB_PORT_STAT_ENABLE;
				}
			}
		}
		return 0;
	case ClearPortFeature:
		if (value == USB_PORT_FEAT_POWER && hc->fail_power_off) {
			hc->fail_power_off = false;
			return -ENOMEM;
		}
		if (value == USB_PORT_FEAT_POWER)
			port_power_test_set_power(hcd, false);
		else
			hc->change &= ~port_power_test_change_bit(value);
		return 0;
	}
	return -EPIPE;
}

static int port_power_test_reset(struct usb_hcd *hcd)
{
	struct port_power_test_hc *hc = port_power_test_hc(hcd);

	/* As on an xHCI, the primary HCD has the USB2 root hub */
	if (usb_hcd_is_primary_hcd(hcd)) {
		hcd->speed = HCD_USB2;
		hcd->self.root_hub->speed = USB_SPEED_HIGH;
	}
	spin_lock_init(&hc->lock);
	port_power_test_set_power(hcd, false);
	hc->power_ons = 0;

	return 0;
}

static int port_power_test_start(struct usb_hcd *hcd)
{
	hcd->uses_new_polling = 1;
	return 0;
}

static void port_power_test_stop(struct usb_hcd *hcd)
{
}

static int port_power_test_urb_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t mem_flags)
{
	return -ENODEV;
}

static int port_power_test_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status)
{
	return -EINVAL;
}

static int port_power_test_get_frame_number(struct usb_hcd *hcd)
{
	return 0;
}

static int port_power_test_hub_status_data(struct usb_hcd *hcd, char *buf)
{
	return 0;
}

static int port_power_test_raw_port(struct usb_hcd *hcd, int port1)
{
	return hcd->speed >= HCD_USB3 ? port1 + 1 : port1;
}

static const struct hc_driver port_power_test_hc_driver = {
	.description = "usb-port-power-test",
	.product_desc = "USB port power test controller",
	.hcd_priv_size = sizeof(struct port_power_test_hc),
	.flags = HCD_USB3 | HCD_SHARED,
	.reset = port_power_test_reset,
	.start = port_power_test_start,
	.stop = port_power_test_stop,
	.urb_enqueue = port_power_test_urb_enqueue,
	.urb_dequeue = port_power_test_urb_dequeue,
	.get_frame_number = port_power_test_get_frame_number,
	.hub_status_data = port_power_test_hub_status_data,
	.hub_control = port_power_test_hub_control,
	.find_raw_port_number = port_power_test_raw_port,
};

static void port_power_test_put_hcds(void *data)
{
	struct port_power_test *t = data;

	usb_put_hcd(t->shared_hcd);
	usb_put_hcd(t->hcd);
}

static void port_power_test_remove_hcds(void *data)
{
	struct port_power_test *t = data;

	put_device(t->ss_port);
	put_device(t->hs_port);
	usb_remove_hcd(t->shared_hcd);
	usb_remove_hcd(t->hcd);
}

static void port_power_test_unmount(void *data)
{
	kern_unmount(data);
}

/* The hub driver has set up a root hub once it waits for status changes. */
static void port_power_test_wait_hub(struct kunit *test, struct usb_hcd *hcd)
{
	unsigned int ms;

	for (ms = 0; ms < 2000 && !READ_ONCE(hcd->status_urb); ms += 20)
		msleep(20);
	KUNIT_ASSERT_NOT_NULL(test, READ_ONCE(hcd->status_urb));
}

static struct device *port_power_test_port(struct kunit *test, struct usb_device *root)
{
	char *name = kasprintf(GFP_KERNEL, "%s-port1", dev_name(&root->dev));
	struct device *port;

	KUNIT_ASSERT_NOT_NULL(test, name);
	port = device_find_child_by_name(&root->actconfig->interface[0]->dev, name);
	kfree(name);
	KUNIT_ASSERT_NOT_NULL(test, port);

	return port;
}

static int port_power_test_init(struct kunit *test)
{
	struct file_system_type *sysfs_type;
	struct port_power_test *t;
	struct device *dev;
	int ret;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	test->priv = t;

	dev = kunit_device_register(test, "usb-port-power-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	t->hcd = usb_create_hcd(&port_power_test_hc_driver, dev, dev_name(dev));
	KUNIT_ASSERT_NOT_NULL(test, t->hcd);
	t->hcd->skip_phy_initialization = 1;
	t->shared_hcd = usb_create_shared_hcd(&port_power_test_hc_driver, dev, dev_name(dev),
					      t->hcd);
	if (!t->shared_hcd)
		usb_put_hcd(t->hcd);
	KUNIT_ASSERT_NOT_NULL(test, t->shared_hcd);
	ret = kunit_add_action_or_reset(test, port_power_test_put_hcds, t);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = usb_add_hcd(t->hcd, 0, 0);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = usb_add_hcd(t->shared_hcd, 0, 0);
	if (ret)
		usb_remove_hcd(t->hcd);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kunit_add_action_or_reset(test, port_power_test_remove_hcds, t);
	KUNIT_ASSERT_EQ(test, ret, 0);

	t->hs_root = t->hcd->self.root_hub;
	t->ss_root = t->shared_hcd->self.root_hub;
	port_power_test_wait_hub(test, t->hcd);
	port_power_test_wait_hub(test, t->shared_hcd);
	t->hs_port = port_power_test_port(test, t->hs_root);
	t->ss_port = port_power_test_port(test, t->ss_root);
	KUNIT_ASSERT_TRUE(test, port_power_test_powered(t->hcd));
	KUNIT_ASSERT_TRUE(test, port_power_test_powered(t->shared_hcd));

	/* Root hub runtime PM is not what these tests are about. */
	usb_disable_autosuspend(t->hs_root);
	usb_disable_autosuspend(t->ss_root);

	/* sysfs is built in, so its type holds no module reference. */
	sysfs_type = get_fs_type("sysfs");
	KUNIT_ASSERT_NOT_NULL(test, sysfs_type);
	t->sysfs = kern_mount(sysfs_type);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->sysfs);
	ret = kunit_add_action_or_reset(test, port_power_test_unmount, t->sysfs);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

/* Write @val to the attribute @attr of @dev, as userspace does. */
static int port_power_test_write(struct kunit *test, struct device *dev, const char *attr,
				 const char *val)
{
	struct port_power_test *t = test->priv;
	struct path root = { .mnt = t->sysfs, .dentry = t->sysfs->mnt_root };
	char *kpath = kobject_get_path(&dev->kobj, GFP_KERNEL);
	struct file *file;
	loff_t pos = 0;
	ssize_t ret;
	char *path;

	KUNIT_ASSERT_NOT_NULL(test, kpath);
	path = kasprintf(GFP_KERNEL, "%s/%s", kpath + 1, attr);
	kfree(kpath);
	KUNIT_ASSERT_NOT_NULL(test, path);

	file = file_open_root(&root, path, O_WRONLY, 0);
	kfree(path);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	ret = kernel_write(file, val, strlen(val), &pos);
	fput(file);

	return ret < 0 ? ret : 0;
}

/* Let userspace allow runtime PM to switch off both ports. */
static void port_power_test_allow_power_off(struct kunit *test)
{
	struct port_power_test *t = test->priv;

	if (!IS_ENABLED(CONFIG_PM))
		kunit_skip(test, "needs CONFIG_PM");

	KUNIT_ASSERT_EQ(test, port_power_test_write(test, t->hs_port, "power/pm_qos_no_power_off",
						    "0"), 0);
	KUNIT_ASSERT_EQ(test, port_power_test_write(test, t->ss_port, "power/pm_qos_no_power_off",
						    "0"), 0);
}

static int port_power_test_usage(struct device *dev)
{
	return atomic_read(&dev->power.usage_count);
}

/* The port stays off until powered on, and only the given port is switched. */
static void port_power_test_hold(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	unsigned int hs_power_ons = port_power_test_power_ons(t->hcd);
	struct usb_port *ss = to_usb_port(t->ss_port);
	u32 handover = ss->ss_handover_generation;
	int usage = port_power_test_usage(t->ss_port);

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	KUNIT_EXPECT_TRUE(test, ss->ss_handover_seen);
	KUNIT_EXPECT_EQ(test, ss->ss_handover_generation, handover + 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));

	/* A second change of the lanes finds the port held for it */
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, ss->ss_handover_generation, handover + 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));

	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 0);
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->shared_hcd));
	KUNIT_EXPECT_EQ(test, port_power_test_usage(t->ss_port), usage);

	/* Nothing is held any more */
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 1);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, ss->ss_handover_generation, handover + 2);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, port_power_test_usage(t->ss_port), usage);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 2), -EINVAL);
	usb_unlock_device(t->ss_root);

	/* The USB2 root port was never switched */
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->hcd));
	KUNIT_EXPECT_EQ(test, port_power_test_power_ons(t->hcd), hs_power_ons);
}

/*
 * With port power-off allowed, port runtime PM runs while the caller holds
 * the hub: it can neither suspend the held port nor resume it, which would
 * switch its power on, and neither can the resume of its USB2 peer.
 */
static void port_power_test_runtime_pm(struct kunit *test)
{
	struct port_power_test *t = test->priv;

	port_power_test_allow_power_off(test);
	/* The USB2 port, while active, keeps its SuperSpeed peer active */
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(t->hs_port), 0);
	KUNIT_ASSERT_TRUE(test, pm_runtime_active(t->ss_port));

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);

	/* The USB2 port suspends, which lets its peer suspend */
	pm_runtime_put_sync(t->hs_port);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(t->hs_port));
	KUNIT_EXPECT_LT(test, pm_runtime_suspend(t->ss_port), 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(t->ss_port));

	/* The USB2 port resumes, and resumes its peer first */
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(t->hs_port), 0);
	KUNIT_EXPECT_GE(test, pm_runtime_resume(t->ss_port), 0);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));

	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 0);
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->shared_hcd));
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(t->ss_port));
	usb_unlock_device(t->ss_root);
	pm_runtime_put(t->hs_port);
}

/* A port that runtime PM switched off is the caller's to hold, not someone else's */
static void port_power_test_runtime_suspended(struct kunit *test)
{
	struct port_power_test *t = test->priv;

	port_power_test_allow_power_off(test);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(t->hs_port), 0);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(t->ss_port), 0);
	KUNIT_ASSERT_TRUE(test, pm_runtime_suspended(t->ss_port));
	KUNIT_ASSERT_FALSE(test, port_power_test_powered(t->shared_hcd));

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(t->ss_port));

	/* The resume of the USB2 peer leaves it off */
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(t->hs_port), 0);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));

	/* and only the caller switches it on */
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 0);
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->shared_hcd));
	usb_unlock_device(t->ss_root);
	pm_runtime_put(t->hs_port);
}

/* The "disable" attribute can keep a held port off, and then owns it */
static void port_power_test_disable(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	int usage = port_power_test_usage(t->ss_port);

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	usb_unlock_device(t->ss_root);

	/* Not powered on behind the lanes' back */
	KUNIT_EXPECT_EQ(test, port_power_test_write(test, t->ss_port, "disable", "0"), -EBUSY);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));

	/* Kept off: from now on it is userspace's port */
	KUNIT_EXPECT_EQ(test, port_power_test_write(test, t->ss_port, "disable", "1"), 0);
	KUNIT_EXPECT_EQ(test, port_power_test_usage(t->ss_port), usage);

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 1);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	usb_unlock_device(t->ss_root);

	KUNIT_EXPECT_EQ(test, port_power_test_write(test, t->ss_port, "disable", "0"), 0);
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->shared_hcd));
}

/* A disabled port stays userspace's after runtime PM has suspended it */
static void port_power_test_disabled_suspended(struct kunit *test)
{
	struct port_power_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, port_power_test_write(test, t->ss_port, "disable", "1"), 0);
	port_power_test_allow_power_off(test);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(t->hs_port), 0);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(t->ss_port), 0);
	KUNIT_ASSERT_TRUE(test, pm_runtime_suspended(t->ss_port));

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 1);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	usb_unlock_device(t->ss_root);
}

/* The host controller can go away while a port is held off */
static void port_power_test_removed_held(struct kunit *test)
{
	struct port_power_test *t = test->priv;

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	usb_unlock_device(t->ss_root);
}

/* Review: admin-disabled SS port must stay off while the mux changes lanes. */
static void port_power_review_disabled_peer_resume(struct kunit *test)
{
	struct port_power_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, port_power_test_write(test, t->ss_port, "disable", "1"), 0);
	port_power_test_allow_power_off(test);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(t->hs_port), 0);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(t->ss_port), 0);
	KUNIT_ASSERT_TRUE(test, pm_runtime_suspended(t->ss_port));
	KUNIT_ASSERT_FALSE(test, port_power_test_powered(t->shared_hcd));

	/* The same root-hub lock the mux holds over the PIPE/lane change. */
	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	/* A peer resume is not excluded by that root-hub lock. */
	KUNIT_ASSERT_GE(test, pm_runtime_resume_and_get(t->hs_port), 0);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	usb_unlock_device(t->ss_root);
	pm_runtime_put(t->hs_port);
}

/* Review: a failed takeover request must not consume the driver's PM hold. */
static void port_power_review_failed_takeover(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_hc(t->shared_hcd);
	int usage = port_power_test_usage(t->ss_port);

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	usb_unlock_device(t->ss_root);
	scoped_guard(spinlock_irqsave, &hc->lock)
		hc->fail_power_off = true;
	KUNIT_EXPECT_EQ(test, port_power_test_write(test, t->ss_port, "disable", "1"), -ENOMEM);
	KUNIT_EXPECT_EQ(test, port_power_test_usage(t->ss_port), usage + 1);
	usb_lock_device(t->ss_root);
	/* The next PHY update must still own its restoration. */
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 0);
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->shared_hcd));
	usb_unlock_device(t->ss_root);
}

/* A previously repowered administrative port must be off before moving lanes. */
static void port_power_test_disabled_repowered(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_hc(t->shared_hcd);
	int usage = port_power_test_usage(t->ss_port);

	KUNIT_ASSERT_EQ(test, port_power_test_write(test, t->ss_port, "disable", "1"), 0);
	/* Model power restored behind usbcore's back, with disable still set. */
	scoped_guard(spinlock_irqsave, &hc->lock)
		port_power_test_set_power(t->shared_hcd, true);

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));

	/* A failed reassertion must not permit the lane change. */
	scoped_guard(spinlock_irqsave, &hc->lock) {
		port_power_test_set_power(t->shared_hcd, true);
		hc->fail_power_off = true;
	}
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), -ENOMEM);
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->shared_hcd));
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	usb_unlock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, port_power_test_usage(t->ss_port), usage);

	/* Ending the handover leaves ownership with sysfs. */
	KUNIT_EXPECT_EQ(test, port_power_test_write(test, t->ss_port, "disable", "0"), 0);
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->shared_hcd));
}

/* An unpowered port without an administrative owner still needs a PM hold. */
static void port_power_test_unowned_off(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	int usage;

	port_power_test_allow_power_off(test);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(t->hs_port), 0);
	KUNIT_ASSERT_GE(test, pm_runtime_suspend(t->ss_port), 0);
	KUNIT_ASSERT_FALSE(test, port_power_test_powered(t->shared_hcd));
	/* Model an active port whose PM is unavailable and PP is still off. */
	pm_runtime_disable(t->ss_port);
	KUNIT_EXPECT_EQ(test, pm_runtime_set_active(t->ss_port), 0);
	usage = port_power_test_usage(t->ss_port);

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, port_power_test_usage(t->ss_port), usage + 1);
	KUNIT_EXPECT_FALSE(test, port_power_test_powered(t->shared_hcd));
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 0);
	KUNIT_EXPECT_TRUE(test, port_power_test_powered(t->shared_hcd));
	KUNIT_EXPECT_EQ(test, port_power_test_usage(t->ss_port), usage);
	usb_unlock_device(t->ss_root);
	pm_runtime_enable(t->ss_port);
}

/* No device connects to the software HCD for these decision tests. */
static void port_power_test_late_ss_decision(struct kunit *test)
{
	struct usb_device *hs = kunit_kzalloc(test, sizeof(*hs), GFP_KERNEL);
	struct usb_device *ss = kunit_kzalloc(test, sizeof(*ss), GFP_KERNEL);
	struct usb_port *port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	struct usb_port *peer = kunit_kzalloc(test, sizeof(*peer), GFP_KERNEL);
	struct device_node *connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, hs);
	KUNIT_ASSERT_NOT_NULL(test, ss);
	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, peer);
	KUNIT_ASSERT_NOT_NULL(test, connector);
	hs->state = USB_STATE_CONFIGURED;
	hs->speed = USB_SPEED_HIGH;
	hs->descriptor.bDeviceClass = USB_CLASS_HUB;
	ss->state = USB_STATE_CONFIGURED;
	ss->speed = USB_SPEED_SUPER_PLUS;
	ss->descriptor.bDeviceClass = USB_CLASS_HUB;
	port->child = hs;
	port->peer = peer;
	port->connector_node = connector;
	peer->child = ss;
	peer->is_superspeed = true;
	peer->connector_node = connector;

	/* The SS half on the same connector proves USB3 support, even without BOS. */
	KUNIT_EXPECT_TRUE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	hs->speed = USB_SPEED_FULL;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	hs->speed = USB_SPEED_HIGH;
	hs->descriptor.bDeviceClass = USB_CLASS_MASS_STORAGE;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	hs->descriptor.bDeviceClass = USB_CLASS_HUB;
	ss->descriptor.bDeviceClass = USB_CLASS_MASS_STORAGE;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	ss->descriptor.bDeviceClass = USB_CLASS_HUB;

	port->ss_reconnected = true;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	peer->ss_handover_generation++;
	KUNIT_EXPECT_TRUE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	port->ss_reconnect_generation = peer->ss_handover_generation;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	port->ss_reconnected = false;

	port->disabled = true;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	port->disabled = false;
	port->held_off = true;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	port->held_off = false;
	port->port_owner = (struct usb_dev_state *)test;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	port->port_owner = NULL;

	/* A pending request cannot act on an unplug, replacement or changed peer. */
	port->child = NULL;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	port->child = ss;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	port->child = hs;
	peer->child = NULL;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	peer->child = ss;
	peer->connector_node = NULL;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	peer->connector_node = connector;
	ss->state = USB_STATE_NOTATTACHED;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	ss->state = USB_STATE_CONFIGURED;
	hs->state = USB_STATE_NOTATTACHED;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	hs->state = USB_STATE_CONFIGURED;
	port->peer = NULL;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, ss));
	port->peer = peer;
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, NULL, ss));
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect(port, hs, NULL));
	KUNIT_EXPECT_TRUE(test, usb_port_needs_ss_reconnect(port, hs, ss));
}

static void port_power_test_late_ss_attachment(struct kunit *test)
{
	struct usb_port port = { .ss_reconnected = true, .ss_reconnect_pending = true };

	/* A logical scan before the powered-on hub connects keeps the guard. */
	usb_port_ss_reconnect_event(&port, 0, 0);
	KUNIT_EXPECT_TRUE(test, port.ss_reconnected);
	KUNIT_EXPECT_TRUE(test, port.ss_reconnect_pending);

	/* Our own power-on does not request another power cycle. */
	usb_port_ss_reconnect_event(&port, USB_PORT_STAT_CONNECTION, USB_PORT_STAT_C_CONNECTION);
	KUNIT_EXPECT_TRUE(test, port.ss_reconnected);
	KUNIT_EXPECT_FALSE(test, port.ss_reconnect_pending);

	/* A fast unplug/replug may coalesce into a connected change event. */
	usb_port_ss_reconnect_event(&port, USB_PORT_STAT_CONNECTION, USB_PORT_STAT_C_CONNECTION);
	KUNIT_EXPECT_FALSE(test, port.ss_reconnected);

	port.ss_reconnected = true;
	port.ss_reconnect_pending = true;
	port.held_off = true;
	usb_port_ss_reconnect_event(&port, 0, USB_PORT_STAT_C_CONNECTION);
	KUNIT_EXPECT_TRUE(test, port.ss_reconnected);
	KUNIT_EXPECT_TRUE(test, port.ss_reconnect_pending);
	port.held_off = false;
	usb_port_ss_reconnect_event(&port, 0, USB_PORT_STAT_C_CONNECTION);
	KUNIT_EXPECT_FALSE(test, port.ss_reconnected);
	KUNIT_EXPECT_FALSE(test, port.ss_reconnect_pending);
}

#if IS_ENABLED(CONFIG_OF_DYNAMIC)
/* A synthetic J700 graph: fixed USB2 hub at raw 1, SS through a mux at raw 2. */
enum port_graph_node {
	PG_ROOT, PG_HOST, PG_HOST_PORTS, PG_FIXED, PG_FIXED_PORTS, PG_REAR,
	PG_HS_EP, PG_SS_PORT, PG_SS_EP,
	PG_MUX, PG_MUX_IN, PG_MI_EP, PG_MUX_OUT, PG_MO_EP,
	PG_CONNECTOR, PG_CON_HS, PG_CH_EP, PG_CON_SS, PG_CS_EP, PG_COUNT,
};

struct port_graph_test {
	struct of_changeset changes;
	struct device_node *nodes[PG_COUNT];
	struct port_power_test *ports;
	unsigned int count;
	bool applied;
};

static void port_graph_test_cleanup(void *data)
{
	struct port_graph_test *g = data;

	if (g->ports) {
		of_node_put(g->ports->hs_root->dev.of_node);
		of_node_put(g->ports->ss_root->dev.of_node);
		g->ports->hs_root->dev.of_node = NULL;
		g->ports->ss_root->dev.of_node = NULL;
	}
	if (g->applied)
		of_changeset_revert(&g->changes);
	of_changeset_destroy(&g->changes);
	while (g->count)
		of_node_put(g->nodes[--g->count]);
}

/*
 * The highest phandle in the live tree, walked with the exported child
 * iterator: the test can be a module, and for_each_of_allnodes() is not.
 */
static u32 port_graph_test_max_phandle(struct device_node *np)
{
	struct device_node *child;
	u32 max = np->phandle;

	for_each_child_of_node(np, child)
		max = max_t(u32, max, port_graph_test_max_phandle(child));
	return max;
}

static void port_power_test_connector_graph_model(struct kunit *test, bool legacy)
{
	static const struct {
		int parent;
		const char *name;
		int reg;
		int remote;
	} desc[] = {
		[PG_ROOT] = { -1, "usb-port-power-test", -1, -1 },
		[PG_HOST] = { PG_ROOT, "host", -1, -1 },
		[PG_HOST_PORTS] = { PG_HOST, "ports", -1, -1 },
		[PG_FIXED] = { PG_HOST, "hub@1", 1, -1 },
		[PG_FIXED_PORTS] = { PG_FIXED, "ports", -1, -1 },
		[PG_REAR] = { PG_FIXED_PORTS, "port@2", 2, -1 },
		[PG_HS_EP] = { PG_REAR, "endpoint", -1, PG_CH_EP },
		[PG_SS_PORT] = { PG_HOST_PORTS, "port@2", 2, -1 },
		[PG_SS_EP] = { PG_SS_PORT, "endpoint", -1, PG_MI_EP },
		[PG_MUX] = { PG_ROOT, "mux", -1, -1 },
		[PG_MUX_IN] = { PG_MUX, "port@1", 1, -1 },
		[PG_MI_EP] = { PG_MUX_IN, "endpoint", -1, PG_SS_EP },
		[PG_MUX_OUT] = { PG_MUX, "port@0", 0, -1 },
		[PG_MO_EP] = { PG_MUX_OUT, "endpoint", -1, PG_CS_EP },
		[PG_CONNECTOR] = { PG_ROOT, "connector", -1, -1 },
		[PG_CON_HS] = { PG_CONNECTOR, "port@0", 0, -1 },
		[PG_CH_EP] = { PG_CON_HS, "endpoint", -1, PG_HS_EP },
		[PG_CON_SS] = { PG_CONNECTOR, "port@1", 1, -1 },
		[PG_CS_EP] = { PG_CON_SS, "endpoint", -1, PG_MO_EP },
	};
	struct device_node *root __free(device_node) = of_find_node_by_path("/");
	struct device_node *hs __free(device_node) = NULL;
	struct device_node *ss __free(device_node) = NULL;
	struct port_power_test *t = test->priv;
	struct port_graph_test *g;
	struct usb_device *fixed;
	u32 phandle;

	KUNIT_ASSERT_NOT_NULL(test, root);
	phandle = port_graph_test_max_phandle(root);
	KUNIT_ASSERT_LT(test, phandle, (u32)(U32_MAX - PG_COUNT));
	phandle++;
	g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	fixed = kunit_kzalloc(test, sizeof(*fixed), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g);
	KUNIT_ASSERT_NOT_NULL(test, fixed);
	of_changeset_init(&g->changes);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, port_graph_test_cleanup, g), 0);
	for (int i = 0; i < PG_COUNT; i++) {
		struct device_node *parent = desc[i].parent < 0 ? root : g->nodes[desc[i].parent];
		struct device_node *np;
		struct list_head *attach;
		u32 remote = phandle + desc[i].remote;
		int reg = desc[i].reg;
		const char *name = desc[i].name;

		if (legacy && i == PG_SS_PORT) {
			reg = 1;
			name = "port@1";
		}
		np = of_changeset_create_node(&g->changes, parent, name);
		KUNIT_ASSERT_NOT_NULL(test, np);
		g->nodes[i] = np;
		g->count++;
		attach = g->changes.entries.prev;
		KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&g->changes, np,
								"phandle", phandle + i), 0);
		if (reg >= 0)
			KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&g->changes, np,
									"reg", reg), 0);
		if (desc[i].remote >= 0)
			KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&g->changes, np,
									"remote-endpoint",
									remote), 0);
		/* Attach must see the phandle property, as on an unflattened tree. */
		list_move_tail(attach, &g->changes.entries);
	}
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&g->changes, g->nodes[PG_CONNECTOR],
							   "compatible", "usb-c-connector"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_bool(&g->changes, g->nodes[PG_MUX],
							 "mode-switch"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_apply(&g->changes), 0);
	g->applied = true;
	KUNIT_ASSERT_NULL(test, t->hs_root->dev.of_node);
	KUNIT_ASSERT_NULL(test, t->ss_root->dev.of_node);
	t->hs_root->dev.of_node = of_node_get(g->nodes[PG_HOST]);
	t->ss_root->dev.of_node = of_node_get(g->nodes[PG_HOST]);
	g->ports = t;
	fixed->parent = t->hs_root;
	fixed->dev.of_node = g->nodes[PG_FIXED];

	KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->hs_root, 1),
			USB_PORT_CONNECT_TYPE_HARD_WIRED);
	KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->ss_root, 1),
			USB_PORT_CONNECT_TYPE_HOT_PLUG);
	hs = usb_of_get_port_connector(fixed, 2);
	ss = usb_of_get_port_connector(t->ss_root, 1);
	KUNIT_EXPECT_PTR_EQ(test, hs, g->nodes[PG_CONNECTOR]);
	KUNIT_EXPECT_PTR_EQ(test, ss, hs);
	KUNIT_EXPECT_NULL(test, usb_of_get_port_connector(t->hs_root, 1));
	KUNIT_EXPECT_NULL(test, usb_of_get_port_connector(fixed, 1));
}

static void port_power_test_connector_graph(struct kunit *test)
{
	port_power_test_connector_graph_model(test, false);
}

static void port_power_test_connector_graph_legacy(struct kunit *test)
{
	port_power_test_connector_graph_model(test, true);
}

enum role_switch_graph_node {
	RS_ROOT, RS_HOST, RS_HOST_PORTS, RS_PORT0, RS_EP0, RS_PORT1, RS_EP1,
	RS_CON0, RS_CON0_HS, RS_CON0_EP,
	RS_CON1, RS_CON1_SS, RS_CON1_EP,
	RS_COUNT,
};

struct role_switch_graph_opts {
	bool unnamed_port;
	bool role_switch;
	bool disable_con0;
	bool include_port1;
};

static void port_power_test_role_switch_model(struct kunit *test,
					      const struct role_switch_graph_opts *opts)
{
	static const struct {
		int parent;
		const char *name;
		int reg;
		int remote;
	} desc[] = {
		[RS_ROOT] = { -1, "usb-role-switch-test", -1, -1 },
		[RS_HOST] = { RS_ROOT, "host", -1, -1 },
		[RS_HOST_PORTS] = { RS_HOST, "ports", -1, -1 },
		[RS_PORT0] = { RS_HOST_PORTS, "port@0", 0, -1 },
		[RS_EP0] = { RS_PORT0, "endpoint", -1, RS_CON0_EP },
		[RS_PORT1] = { RS_HOST_PORTS, "port@1", 1, -1 },
		[RS_EP1] = { RS_PORT1, "endpoint", -1, RS_CON1_EP },
		[RS_CON0] = { RS_ROOT, "connector0", -1, -1 },
		[RS_CON0_HS] = { RS_CON0, "port@0", 0, -1 },
		[RS_CON0_EP] = { RS_CON0_HS, "endpoint", -1, RS_EP0 },
		[RS_CON1] = { RS_ROOT, "connector1", -1, -1 },
		[RS_CON1_SS] = { RS_CON1, "port@1", 1, -1 },
		[RS_CON1_EP] = { RS_CON1_SS, "endpoint", -1, RS_EP1 },
	};
	struct device_node *root __free(device_node) = of_find_node_by_path("/");
	struct device_node *hs __free(device_node) = NULL;
	struct device_node *ss __free(device_node) = NULL;
	struct port_power_test *t = test->priv;
	struct port_graph_test *g;
	struct usb_device *child_hub;
	u32 phandle;

	BUILD_BUG_ON(ARRAY_SIZE(g->nodes) < RS_COUNT);
	KUNIT_ASSERT_NOT_NULL(test, root);
	phandle = port_graph_test_max_phandle(root);
	KUNIT_ASSERT_LT(test, phandle, (u32)(U32_MAX - RS_COUNT));
	phandle++;
	g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	child_hub = kunit_kzalloc(test, sizeof(*child_hub), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g);
	KUNIT_ASSERT_NOT_NULL(test, child_hub);
	of_changeset_init(&g->changes);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, port_graph_test_cleanup, g), 0);

	for (int i = 0; i < RS_COUNT; i++) {
		int parent_idx = desc[i].parent;
		int reg = desc[i].reg;
		const char *name = desc[i].name;
		struct device_node *parent, *np;
		struct list_head *attach;

		if (opts->unnamed_port && i == RS_HOST_PORTS)
			continue;
		if (!opts->include_port1 &&
		    (i == RS_PORT1 || i == RS_EP1 || i == RS_CON1 ||
		     i == RS_CON1_SS || i == RS_CON1_EP))
			continue;
		if (opts->unnamed_port && i == RS_PORT0) {
			parent_idx = RS_HOST;
			name = "port";
			reg = -1;
		}
		parent = parent_idx < 0 ? root : g->nodes[parent_idx];
		np = of_changeset_create_node(&g->changes, parent, name);
		KUNIT_ASSERT_NOT_NULL(test, np);
		g->nodes[i] = np;
		g->count = i + 1;
		attach = g->changes.entries.prev;
		KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&g->changes, np,
								"phandle", phandle + i), 0);
		if (reg >= 0)
			KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&g->changes, np,
									"reg", reg), 0);
		if (desc[i].remote >= 0)
			KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&g->changes, np,
									"remote-endpoint",
									phandle + desc[i].remote),
					0);
		list_move_tail(attach, &g->changes.entries);
	}
	if (opts->role_switch)
		KUNIT_ASSERT_EQ(test, of_changeset_add_prop_bool(&g->changes, g->nodes[RS_HOST],
								 "usb-role-switch"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&g->changes, g->nodes[RS_CON0],
							   "compatible", "usb-c-connector"), 0);
	if (opts->disable_con0)
		KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&g->changes, g->nodes[RS_CON0],
								   "status", "disabled"), 0);
	if (opts->include_port1)
		KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&g->changes, g->nodes[RS_CON1],
								   "compatible", "usb-c-connector"),
				0);
	KUNIT_ASSERT_EQ(test, of_changeset_apply(&g->changes), 0);
	g->applied = true;
	KUNIT_ASSERT_NULL(test, t->hs_root->dev.of_node);
	KUNIT_ASSERT_NULL(test, t->ss_root->dev.of_node);
	t->hs_root->dev.of_node = of_node_get(g->nodes[RS_HOST]);
	t->ss_root->dev.of_node = of_node_get(g->nodes[RS_HOST]);
	g->ports = t;
	child_hub->parent = t->hs_root;
	child_hub->dev.of_node = g->nodes[RS_HOST];

	if (opts->include_port1) {
		KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->hs_root, 1),
				USB_PORT_CONNECT_TYPE_HOT_PLUG);
		KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->ss_root, 1),
				USB_PORT_CONNECT_TYPE_HOT_PLUG);
		hs = usb_of_get_port_connector(t->hs_root, 1);
		ss = usb_of_get_port_connector(t->ss_root, 1);
		KUNIT_EXPECT_PTR_EQ(test, hs, g->nodes[RS_CON1]);
		KUNIT_EXPECT_PTR_EQ(test, ss, g->nodes[RS_CON1]);
	} else if (opts->role_switch && !opts->disable_con0) {
		KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->hs_root, 1),
				USB_PORT_CONNECT_TYPE_HOT_PLUG);
		KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->ss_root, 1),
				USB_PORT_CONNECT_TYPE_HOT_PLUG);
		hs = usb_of_get_port_connector(t->hs_root, 1);
		ss = usb_of_get_port_connector(t->ss_root, 1);
		KUNIT_EXPECT_PTR_EQ(test, hs, g->nodes[RS_CON0]);
		KUNIT_EXPECT_PTR_EQ(test, ss, hs);
		/* Downstream hubs never fall back to port 0. */
		KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(child_hub, 1),
				USB_PORT_NOT_USED);
		KUNIT_EXPECT_NULL(test, usb_of_get_port_connector(child_hub, 1));
	} else {
		KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->hs_root, 1),
				USB_PORT_NOT_USED);
		KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->ss_root, 1),
				USB_PORT_NOT_USED);
		KUNIT_EXPECT_NULL(test, usb_of_get_port_connector(t->hs_root, 1));
		KUNIT_EXPECT_NULL(test, usb_of_get_port_connector(t->ss_root, 1));
	}

	/* Root port > 1 must never match port 0. */
	KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->hs_root, 2), USB_PORT_NOT_USED);
	KUNIT_EXPECT_EQ(test, usb_of_get_connect_type(t->ss_root, 2), USB_PORT_NOT_USED);
	KUNIT_EXPECT_NULL(test, usb_of_get_port_connector(t->hs_root, 2));
	KUNIT_EXPECT_NULL(test, usb_of_get_port_connector(t->ss_root, 2));
}

static void port_power_test_role_switch_port0(struct kunit *test)
{
	const struct role_switch_graph_opts opts = {
		.role_switch = true,
	};

	port_power_test_role_switch_model(test, &opts);
}

static void port_power_test_role_switch_unnamed_port(struct kunit *test)
{
	const struct role_switch_graph_opts opts = {
		.unnamed_port = true,
		.role_switch = true,
	};

	port_power_test_role_switch_model(test, &opts);
}

static void port_power_test_role_switch_no_prop(struct kunit *test)
{
	const struct role_switch_graph_opts opts = {
		.role_switch = false,
	};

	port_power_test_role_switch_model(test, &opts);
}

static void port_power_test_role_switch_disabled(struct kunit *test)
{
	const struct role_switch_graph_opts opts = {
		.role_switch = true,
		.disable_con0 = true,
	};

	port_power_test_role_switch_model(test, &opts);
}

static void port_power_test_role_switch_port1_precedence(struct kunit *test)
{
	const struct role_switch_graph_opts opts = {
		.role_switch = true,
		.include_port1 = true,
	};

	port_power_test_role_switch_model(test, &opts);
}
#endif

/* Keep the root locked from power-on through retraining, as the PHY does. */
static struct port_power_test_hc *
port_power_test_retrain_begin(struct kunit *test, bool warm, bool detect)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_hc(t->shared_hcd);

	usb_lock_device(t->ss_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_off(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, usb_hub_port_power_on(t->ss_root, 1), 0);
	scoped_guard(spinlock_irqsave, &hc->lock) {
		hc->warm_resets = 0;
		hc->detect_restarts = 0;
		hc->connect_on_warm = warm;
		hc->connect_on_detect = detect;
	}
	return hc;
}

static void port_power_test_retrain_end(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_hc(t->shared_hcd);

	/* The synthetic controller has no device to enumerate after the check. */
	scoped_guard(spinlock_irqsave, &hc->lock) {
		hc->status &= ~(USB_PORT_STAT_CONNECTION | USB_PORT_STAT_ENABLE |
				USB_PORT_STAT_LINK_STATE);
		hc->status |= USB_SS_PORT_LS_RX_DETECT;
	}
	usb_unlock_device(t->ss_root);
}

static void port_power_test_retrain_warm(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_retrain_begin(test, true, false);
	int usage = port_power_test_usage(t->ss_port);

	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, hc->warm_resets, 1U);
	KUNIT_EXPECT_EQ(test, hc->detect_restarts, 0U);
	KUNIT_EXPECT_EQ(test, port_power_test_usage(t->ss_port), usage);
	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->ss_root, 1), 1);
	KUNIT_EXPECT_EQ(test, hc->warm_resets, 1U);
	port_power_test_retrain_end(test);
}

static void port_power_test_retrain_detect(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_retrain_begin(test, false, true);

	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, hc->warm_resets, 1U);
	KUNIT_EXPECT_EQ(test, hc->detect_restarts, 1U);
	port_power_test_retrain_end(test);
}

static void port_power_test_retrain_bounded(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_retrain_begin(test, false, false);

	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->ss_root, 1), -ENOTCONN);
	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->ss_root, 1), 1);
	KUNIT_EXPECT_EQ(test, hc->warm_resets, 1U);
	KUNIT_EXPECT_EQ(test, hc->detect_restarts, 1U);
	port_power_test_retrain_end(test);
}

static void port_power_test_retrain_healthy(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_retrain_begin(test, false, false);

	scoped_guard(spinlock_irqsave, &hc->lock) {
		hc->status &= ~USB_PORT_STAT_LINK_STATE;
		hc->status |= USB_PORT_STAT_CONNECTION | USB_PORT_STAT_ENABLE;
	}
	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->ss_root, 1), 0);
	KUNIT_EXPECT_EQ(test, hc->warm_resets, 0U);
	KUNIT_EXPECT_EQ(test, hc->detect_restarts, 0U);
	port_power_test_retrain_end(test);
}

static void port_power_test_retrain_error(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_retrain_begin(test, false, false);

	hc->fail_warm_reset = true;
	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->ss_root, 1), -EIO);
	KUNIT_EXPECT_EQ(test, hc->warm_resets, 1U);
	KUNIT_EXPECT_EQ(test, hc->detect_restarts, 0U);
	port_power_test_retrain_end(test);
}

static void port_power_test_retrain_owner(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct port_power_test_hc *hc = port_power_test_retrain_begin(test, false, false);

	KUNIT_EXPECT_EQ(test, usb_hub_claim_port(t->ss_root, 1, (void *)t), 0);
	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->ss_root, 1), 1);
	KUNIT_EXPECT_EQ(test, usb_hub_release_port(t->ss_root, 1, (void *)t), 0);
	KUNIT_EXPECT_EQ(test, hc->warm_resets, 0U);
	KUNIT_EXPECT_EQ(test, hc->detect_restarts, 0U);
	port_power_test_retrain_end(test);
	usb_lock_device(t->hs_root);
	KUNIT_EXPECT_EQ(test, usb_hub_port_retrain(t->hs_root, 1), -EOPNOTSUPP);
	usb_unlock_device(t->hs_root);
}

/* A new PHY handover rearms USB2 recovery; its own power cycle never does. */
static void port_power_test_late_ss_handover(struct kunit *test)
{
	struct usb_port *port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	struct usb_port *peer = kunit_kzalloc(test, sizeof(*peer), GFP_KERNEL);
	struct usb_device *hs = kunit_kzalloc(test, sizeof(*hs), GFP_KERNEL);
	struct usb_device *ss = kunit_kzalloc(test, sizeof(*ss), GFP_KERNEL);
	struct usb_device *next = kunit_kzalloc(test, sizeof(*next), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, peer);
	KUNIT_ASSERT_NOT_NULL(test, hs);
	KUNIT_ASSERT_NOT_NULL(test, ss);
	KUNIT_ASSERT_NOT_NULL(test, next);
	port->child = hs;
	port->peer = peer;
	port->ss_reconnected = true;
	peer->is_superspeed = true;
	peer->child = ss;
	port->ss_reconnect_generation = 7;
	peer->ss_handover_generation = 7;
	KUNIT_EXPECT_FALSE(test, usb_port_may_queue_ss_reconnect(port, ss));

	/* A tipd rebind changes SS even while the USB2 hub remains attached. */
	peer->ss_handover_generation++;
	KUNIT_EXPECT_TRUE(test, usb_port_may_queue_ss_reconnect(port, ss));
	port->reconnect_hs = hs;
	port->reconnect_ss = ss;
	KUNIT_EXPECT_FALSE(test, usb_port_may_queue_ss_reconnect(port, ss));
	KUNIT_EXPECT_TRUE(test, usb_port_may_queue_ss_reconnect(port, next));

	/* Completion of the older request must not consume the newer handover. */
	port->ss_reconnect_generation = 7;
	KUNIT_EXPECT_TRUE(test, usb_port_may_queue_ss_reconnect(port, next));
	port->ss_reconnect_generation = peer->ss_handover_generation;
	port->ss_reconnect_pending = true;
	usb_port_ss_reconnect_event(port, USB_PORT_STAT_CONNECTION, USB_PORT_STAT_C_CONNECTION);
	KUNIT_EXPECT_FALSE(test, usb_port_may_queue_ss_reconnect(port, next));
	peer->ss_handover_generation++;
	KUNIT_EXPECT_TRUE(test, usb_port_may_queue_ss_reconnect(port, next));

	peer->ss_handover_generation = U32_MAX;
	port->ss_reconnect_generation = U32_MAX;
	KUNIT_EXPECT_FALSE(test, usb_port_may_queue_ss_reconnect(port, next));
	peer->ss_handover_generation++;
	KUNIT_EXPECT_TRUE(test, usb_port_may_queue_ss_reconnect(port, next));
}

/*
 * Replay of the Neo (J700) VIA VL822 dock storms (klog.txt 2026-12-24/25):
 *  - Storm 2 (25 Dec 18:34..18:37, 38 cycles at 5 s): one late-SS reconnect on
 *    a physical connection, followed 1 s later by both SS and USB2 dropping,
 *    USB2 bouncing twice, and SS re-enumerating at t+3s/t+4s/t+5s. Must fire
 *    at most once on that physical connection (not 38 times).
 *  - Storm 1 (24 Dec 21:58..22:00): dock had already done its boot reconnect;
 *    a brownout drops both halves without a physical unplug, then SS flaps
 *    multiple times. Must fire 0 times during the storm.
 */
static void port_power_test_late_ss_storm_replay(struct kunit *test)
{
	struct usb_port *port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	struct usb_port *peer = kunit_kzalloc(test, sizeof(*peer), GFP_KERNEL);
	struct usb_device *hs = kunit_kzalloc(test, sizeof(*hs), GFP_KERNEL);
	struct usb_device *ss = kunit_kzalloc(test, sizeof(*ss), GFP_KERNEL);
	struct device_node *connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	unsigned long t = 1000 * HZ;
	unsigned int reconnects = 0;

	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, peer);
	KUNIT_ASSERT_NOT_NULL(test, hs);
	KUNIT_ASSERT_NOT_NULL(test, ss);
	KUNIT_ASSERT_NOT_NULL(test, connector);

	hs->state = USB_STATE_CONFIGURED;
	hs->speed = USB_SPEED_HIGH;
	hs->descriptor.bDeviceClass = USB_CLASS_HUB;
	ss->state = USB_STATE_CONFIGURED;
	ss->speed = USB_SPEED_SUPER_PLUS;
	ss->descriptor.bDeviceClass = USB_CLASS_HUB;

	port->child = hs;
	port->peer = peer;
	port->connector_node = connector;
	peer->child = ss;
	peer->is_superspeed = true;
	peer->connector_node = connector;
	peer->peer = port;
	peer->ss_handover_seen = true;
	peer->ss_handover_generation = 1;

	/* Storm 2 replay: 38 consecutive 5-second cycles on one physical plug. */
	for (int cycle = 0; cycle < 38; cycle++) {
		if (usb_port_may_queue_ss_reconnect(port, ss) &&
		    usb_port_needs_ss_reconnect_at(port, hs, ss, t)) {
			reconnects++;
			usb_port_ss_reconnect_record(port, peer->ss_handover_generation, t, t);
			/* t+0.5s: USB2 returns from our power-on, consuming pending. */
			usb_port_ss_reconnect_event_at(port, USB_PORT_STAT_CONNECTION,
						       USB_PORT_STAT_C_CONNECTION, t + HZ / 2);
		}
		/* t+1s: dock drops both SS and USB2, USB2 immediately bounces. */
		usb_port_ss_disconnect_event(peer, t + HZ);
		usb_port_ss_reconnect_event_at(port, 0, USB_PORT_STAT_C_CONNECTION, t + HZ);
		usb_port_ss_reconnect_event_at(port, USB_PORT_STAT_CONNECTION,
					       USB_PORT_STAT_C_CONNECTION, t + HZ);
		/* t+2s: USB2 drops a second time. */
		usb_port_ss_reconnect_event_at(port, 0, USB_PORT_STAT_C_CONNECTION, t + 2 * HZ);
		/* t+3s: USB2 returns; SS connects and immediately drops again. */
		usb_port_ss_reconnect_event_at(port, USB_PORT_STAT_CONNECTION,
					       USB_PORT_STAT_C_CONNECTION, t + 3 * HZ);
		usb_port_ss_disconnect_event(peer, t + 3 * HZ);
		/* t+5s: SS finishes HUB_INIT3 and probes hub_reconnect_ss_peer(). */
		t += 5 * HZ;
	}
	KUNIT_EXPECT_EQ(test, reconnects, 1U);
	KUNIT_EXPECT_FALSE(test, usb_port_may_queue_ss_reconnect(port, ss));
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect_at(port, hs, ss, t));

	/* After 60 s quiet + a real physical unplug/replug, one reconnect works again. */
	t += USB_SS_RECONNECT_STABLE_TIME;
	peer->ss_handover_generation++;
	KUNIT_EXPECT_TRUE(test, usb_port_may_queue_ss_reconnect(port, ss));
	KUNIT_EXPECT_TRUE(test, usb_port_needs_ss_reconnect_at(port, hs, ss, t));
	usb_port_ss_reconnect_record(port, peer->ss_handover_generation, t, t);
	usb_port_ss_reconnect_event_at(port, USB_PORT_STAT_CONNECTION,
				       USB_PORT_STAT_C_CONNECTION, t + HZ / 2);

	/* Storm 1 replay: 27 min later dock browns out on the same physical plug. */
	t += 27 * 60 * HZ;
	usb_port_ss_disconnect_event(peer, t);
	usb_port_ss_reconnect_event_at(port, 0, USB_PORT_STAT_C_CONNECTION, t);
	usb_port_ss_reconnect_event_at(port, USB_PORT_STAT_CONNECTION,
				       USB_PORT_STAT_C_CONNECTION, t + 2 * HZ);
	KUNIT_EXPECT_FALSE(test, usb_port_may_queue_ss_reconnect(port, ss));
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect_at(port, hs, ss, t + 3 * HZ));
}

/* Flapping SS link blocks reconnects even across new PHY handovers. */
static void port_power_test_late_ss_flapping(struct kunit *test)
{
	struct usb_port *port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	struct usb_port *peer = kunit_kzalloc(test, sizeof(*peer), GFP_KERNEL);
	struct usb_device *hs = kunit_kzalloc(test, sizeof(*hs), GFP_KERNEL);
	struct usb_device *ss = kunit_kzalloc(test, sizeof(*ss), GFP_KERNEL);
	struct device_node *connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	unsigned long t = 500 * HZ;

	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, peer);
	KUNIT_ASSERT_NOT_NULL(test, hs);
	KUNIT_ASSERT_NOT_NULL(test, ss);
	KUNIT_ASSERT_NOT_NULL(test, connector);

	hs->state = USB_STATE_CONFIGURED;
	hs->speed = USB_SPEED_HIGH;
	hs->descriptor.bDeviceClass = USB_CLASS_HUB;
	ss->state = USB_STATE_CONFIGURED;
	ss->speed = USB_SPEED_SUPER_PLUS;
	ss->descriptor.bDeviceClass = USB_CLASS_HUB;

	port->child = hs;
	port->peer = peer;
	port->connector_node = connector;
	peer->child = ss;
	peer->is_superspeed = true;
	peer->connector_node = connector;
	peer->peer = port;
	peer->ss_handover_seen = true;
	peer->ss_handover_generation = 1;

	/* An intentional PHY power-off (held_off) does not count as flapping. */
	peer->held_off = true;
	usb_port_ss_disconnect_event(peer, t);
	usb_port_ss_disconnect_event(peer, t + HZ);
	peer->held_off = false;
	KUNIT_EXPECT_FALSE(test, usb_port_ss_is_flapping(peer, t + HZ));

	/* A single unexpected SS drop (e.g. unplug racing tipd) is not flapping yet. */
	usb_port_ss_disconnect_event(peer, t + 2 * HZ);
	KUNIT_EXPECT_FALSE(test, usb_port_ss_is_flapping(peer, t + 3 * HZ));
	KUNIT_EXPECT_TRUE(test, usb_port_needs_ss_reconnect_at(port, hs, ss, t + 3 * HZ));

	/* A second unexpected SS drop inside 30 s declares flapping and defers reconnect. */
	usb_port_ss_disconnect_event(peer, t + 4 * HZ);
	KUNIT_EXPECT_TRUE(test, usb_port_ss_is_flapping(peer, t + 5 * HZ));
	peer->ss_handover_generation++;
	KUNIT_EXPECT_TRUE(test, usb_port_may_queue_ss_reconnect(port, ss));
	KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect_at(port, hs, ss, t + 5 * HZ));
	KUNIT_EXPECT_EQ(test, usb_port_ss_reconnect_delay_at(port, t + 5 * HZ),
			USB_SS_FLAP_WINDOW - HZ);

	/* Still blocked 29 s after the last drop; clears at 30 s. */
	KUNIT_EXPECT_TRUE(test, usb_port_ss_is_flapping(peer, t + 4 * HZ + USB_SS_FLAP_WINDOW - 1));
	KUNIT_EXPECT_EQ(test, usb_port_ss_reconnect_delay_at(port,
							     t + 4 * HZ + USB_SS_FLAP_WINDOW - 1),
			1UL);
	KUNIT_EXPECT_FALSE(test, usb_port_ss_is_flapping(peer, t + 4 * HZ + USB_SS_FLAP_WINDOW));
	KUNIT_EXPECT_EQ(test, usb_port_ss_reconnect_delay_at(port,
							     t + 4 * HZ + USB_SS_FLAP_WINDOW),
			0UL);
	KUNIT_EXPECT_TRUE(test, usb_port_needs_ss_reconnect_at(port, hs, ss,
							       t + 4 * HZ + USB_SS_FLAP_WINDOW));

	/* A single SS drop within 5 s of our own reconnect immediately marks SS flapping. */
	t += 100 * HZ;
	usb_port_ss_reconnect_record(port, peer->ss_handover_generation, t, t);
	usb_port_ss_disconnect_event(peer, t + HZ);
	KUNIT_EXPECT_TRUE(test, usb_port_ss_is_flapping(peer, t + 2 * HZ));

	/* An SS drop during the 200 ms USB2 power-off window also marks SS flapping. */
	t += 100 * HZ;
	peer->ss_handover_generation++;
	peer->ss_disconnect_seen = false;
	peer->ss_flap_count = 0;
	usb_port_ss_disconnect_event(peer, t + HZ / 10);
	usb_port_ss_reconnect_record(port, peer->ss_handover_generation, t, t + HZ / 5);
	KUNIT_EXPECT_TRUE(test, usb_port_ss_is_flapping(peer, t + HZ));
}

/* Exponential backoff bounds repeated handovers and resets after stability. */
static void port_power_test_late_ss_backoff(struct kunit *test)
{
	struct usb_port *port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	struct usb_port *peer = kunit_kzalloc(test, sizeof(*peer), GFP_KERNEL);
	struct usb_device *hs = kunit_kzalloc(test, sizeof(*hs), GFP_KERNEL);
	struct usb_device *ss = kunit_kzalloc(test, sizeof(*ss), GFP_KERNEL);
	struct device_node *connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	unsigned long t = ULONG_MAX - 15 * HZ; /* Exercise jiffies wraparound too. */
	const unsigned long expected[] = {
		10 * HZ, 20 * HZ, 40 * HZ, 80 * HZ, 160 * HZ, 300 * HZ, 300 * HZ
	};

	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, peer);
	KUNIT_ASSERT_NOT_NULL(test, hs);
	KUNIT_ASSERT_NOT_NULL(test, ss);
	KUNIT_ASSERT_NOT_NULL(test, connector);

	hs->state = USB_STATE_CONFIGURED;
	hs->speed = USB_SPEED_HIGH;
	hs->descriptor.bDeviceClass = USB_CLASS_HUB;
	ss->state = USB_STATE_CONFIGURED;
	ss->speed = USB_SPEED_SUPER_PLUS;
	ss->descriptor.bDeviceClass = USB_CLASS_HUB;

	port->child = hs;
	port->peer = peer;
	port->connector_node = connector;
	peer->child = ss;
	peer->is_superspeed = true;
	peer->connector_node = connector;
	peer->peer = port;
	peer->ss_handover_seen = true;
	peer->ss_handover_generation = 1;

	/* Cold boot (gen 0) secondary bounce inside 5 s must not clear ss_reconnected. */
	peer->ss_handover_seen = false;
	peer->ss_handover_generation = 0;
	usb_port_ss_reconnect_record(port, 0, t, t);
	usb_port_ss_reconnect_event_at(port, USB_PORT_STAT_CONNECTION,
				       USB_PORT_STAT_C_CONNECTION, t + HZ / 2);
	usb_port_ss_reconnect_event_at(port, 0, USB_PORT_STAT_C_CONNECTION, t + HZ);
	KUNIT_EXPECT_TRUE(test, port->ss_reconnected);
	KUNIT_EXPECT_TRUE(test, usb_port_ss_reconnect_backed_off(port, t + 5 * HZ));

	/* Reset to test full exponential backoff ladder across repeated handovers. */
	port->ss_reconnected = false;
	port->ss_reconnect_attempted = false;
	port->ss_reconnect_backoff = 0;
	peer->ss_handover_seen = true;
	peer->ss_handover_generation = 1;

	for (size_t i = 0; i < ARRAY_SIZE(expected); i++) {
		KUNIT_EXPECT_TRUE(test, usb_port_needs_ss_reconnect_at(port, hs, ss, t));
		usb_port_ss_reconnect_record(port, peer->ss_handover_generation, t, t);
		KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, expected[i]);

		/* A new handover before backoff expires is queued and deferred. */
		peer->ss_handover_generation++;
		KUNIT_EXPECT_TRUE(test, usb_port_may_queue_ss_reconnect(port, ss));
		KUNIT_EXPECT_FALSE(test, usb_port_needs_ss_reconnect_at(port, hs, ss,
									t + expected[i] - 1));
		KUNIT_EXPECT_EQ(test, usb_port_ss_reconnect_delay_at(port, t + expected[i] - 1),
				1UL);
		/* At >= 60 s, keep a single SS drop in window so backoff reaches the cap. */
		if (expected[i] >= USB_SS_RECONNECT_STABLE_TIME) {
			peer->ss_last_disconnect = t + expected[i] - 10 * HZ;
			peer->ss_disconnect_seen = true;
			peer->ss_flap_count = 1;
		}
		t += expected[i];
	}

	/* When both backoff and flap quiet time apply, delay picks the longer wait. */
	peer->ss_last_disconnect = t - 2 * HZ;
	peer->ss_disconnect_seen = true;
	peer->ss_flap_count = USB_SS_FLAP_THRESHOLD;
	port->ss_last_reconnect = t - 2 * HZ;
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	KUNIT_EXPECT_EQ(test, usb_port_ss_reconnect_delay_at(port, t),
			USB_SS_FLAP_WINDOW - 2 * HZ);

	/* Once quiet for >= 60 s (no recent reconnect or SS drop), backoff resets to 10 s. */
	t += USB_SS_RECONNECT_STABLE_TIME;
	KUNIT_EXPECT_EQ(test, usb_port_ss_reconnect_delay_at(port, t), 0UL);
	KUNIT_EXPECT_TRUE(test, usb_port_needs_ss_reconnect_at(port, hs, ss, t));
	usb_port_ss_reconnect_record(port, peer->ss_handover_generation, t, t);
	KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, USB_SS_RECONNECT_MIN_BACKOFF);
}

struct deferred_retry_ctx {
	struct port_power_test *t;
	struct usb_hub *hs_hub;
	struct usb_port *port;
	struct usb_port *peer;
	__le16 old_chars;
};

static void port_power_test_deferred_retry_cleanup(void *data)
{
	struct deferred_retry_ctx *ctx = data;
	struct usb_device *hs, *ss;

	cancel_delayed_work_sync(&ctx->hs_hub->ss_reconnect_work);
	flush_work(&ctx->hs_hub->events);

	hs = ctx->port->reconnect_hs;
	ss = ctx->port->reconnect_ss;
	ctx->port->reconnect_hs = NULL;
	ctx->port->reconnect_ss = NULL;
	ctx->port->reconnect_delayed = false;
	ctx->port->child = NULL;
	ctx->peer->child = NULL;
	ctx->port->connector_node = NULL;
	ctx->peer->connector_node = NULL;
	ctx->t->hs_root->level = 0;
	ctx->hs_hub->descriptor->wHubCharacteristics = ctx->old_chars;

	usb_put_dev(hs);
	usb_put_dev(ss);
}

static bool port_power_test_wait_reconnect_consumed(struct usb_hub *hs_hub,
						    struct usb_port *port)
{
	for (unsigned int ms = 0; ms < 2000; ms += 20) {
		if (!READ_ONCE(port->reconnect_ss)) {
			flush_work(&hs_hub->events);
			return true;
		}
		msleep(20);
	}
	return false;
}

/*
 * A late-SS reconnect blocked by backoff or the 30 s flap quiet time must be
 * retried automatically once the wait expires instead of being dropped.
 */
static void port_power_test_late_ss_deferred_retry(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct usb_hub *hs_hub = usb_get_intfdata(t->hs_root->actconfig->interface[0]);
	struct usb_port *port = to_usb_port(t->hs_port);
	struct usb_port *peer = to_usb_port(t->ss_port);
	struct usb_hub *ss_hub = kunit_kzalloc(test, sizeof(*ss_hub), GFP_KERNEL);
	struct usb_device *hs = kunit_kzalloc(test, sizeof(*hs), GFP_KERNEL);
	struct usb_device *ss = kunit_kzalloc(test, sizeof(*ss), GFP_KERNEL);
	struct device_node *connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	struct deferred_retry_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	unsigned long deadline, saved_last;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, hs_hub);
	KUNIT_ASSERT_NOT_NULL(test, ss_hub);
	KUNIT_ASSERT_NOT_NULL(test, hs);
	KUNIT_ASSERT_NOT_NULL(test, ss);
	KUNIT_ASSERT_NOT_NULL(test, connector);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	device_initialize(&hs->dev);
	device_initialize(&ss->dev);
	hs->state = USB_STATE_CONFIGURED;
	hs->speed = USB_SPEED_HIGH;
	hs->descriptor.bDeviceClass = USB_CLASS_HUB;
	ss->parent = t->ss_root;
	ss->portnum = 1;
	ss->state = USB_STATE_CONFIGURED;
	ss->speed = USB_SPEED_SUPER_PLUS;
	ss->descriptor.bDeviceClass = USB_CLASS_HUB;
	ss->descriptor.bDeviceProtocol = USB_HUB_PR_SS;
	ss_hub->hdev = ss;

	ctx->t = t;
	ctx->hs_hub = hs_hub;
	ctx->port = port;
	ctx->peer = peer;
	ctx->old_chars = hs_hub->descriptor->wHubCharacteristics;
	ret = kunit_add_action_or_reset(test, port_power_test_deferred_retry_cleanup, ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	/*
	 * Simulate an asymmetric USB2 hub (level 1 vs SS root level 0) whose
	 * power-off returns -EOPNOTSUPP before touching port->child, so the
	 * real hub_wq and ss_reconnect_work paths execute without usb_disconnect.
	 */
	hs_hub->descriptor->wHubCharacteristics = cpu_to_le16(HUB_CHAR_NO_LPSM | HUB_CHAR_NO_OCPM);
	t->hs_root->level = 1;
	port->connector_node = connector;
	peer->connector_node = connector;
	port->child = hs;
	peer->child = ss;
	peer->ss_handover_seen = true;
	peer->ss_handover_generation = 2;
	port->ss_reconnected = true;
	port->ss_reconnect_generation = 1;

	/* 1. Blocked by 10 s backoff: early hub_event keeps it; expiry retries once. */
	port->ss_reconnect_attempted = true;
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	saved_last = jiffies - USB_SS_RECONNECT_MIN_BACKOFF + msecs_to_jiffies(200);
	port->ss_last_reconnect = saved_last;
	deadline = saved_last + USB_SS_RECONNECT_MIN_BACKOFF;

	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
	usb_kick_hub_wq(t->hs_root);
	flush_work(&hs_hub->events);
	if (time_before(jiffies, deadline)) {
		KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
		KUNIT_EXPECT_EQ(test, port->ss_last_reconnect, saved_last);
	}
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_NE(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, 2 * USB_SS_RECONNECT_MIN_BACKOFF);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 2. Blocked by 30 s flap quiet window: retries once quiet time ends. */
	port->ss_reconnect_attempted = false;
	port->ss_reconnect_backoff = 0;
	peer->ss_disconnect_seen = true;
	peer->ss_flap_count = USB_SS_FLAP_THRESHOLD;
	peer->ss_last_disconnect = jiffies - USB_SS_FLAP_WINDOW + msecs_to_jiffies(100);

	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_TRUE(test, port->ss_reconnect_attempted);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 3. Unplug while waiting: request is dropped cleanly with no reconnect attempt. */
	peer->ss_disconnect_seen = false;
	peer->ss_flap_count = 0;
	port->ss_reconnect_attempted = true;
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	saved_last = jiffies - USB_SS_RECONNECT_MIN_BACKOFF + msecs_to_jiffies(200);
	port->ss_last_reconnect = saved_last;

	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
	port->child = NULL;
	hs->state = USB_STATE_NOTATTACHED;
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_EQ(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);
}

static struct usb_hub *port_power_test_init_fake_hub(struct kunit *test,
						     struct usb_device *hdev,
						     unsigned int nports)
{
	struct usb_host_config *cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	struct usb_interface *intf = kunit_kzalloc(test, sizeof(*intf), GFP_KERNEL);
	struct usb_hub *hub = kunit_kzalloc(test, sizeof(*hub), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, cfg);
	KUNIT_ASSERT_NOT_NULL(test, intf);
	KUNIT_ASSERT_NOT_NULL(test, hub);

	hub->ports = kunit_kcalloc(test, nports, sizeof(*hub->ports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hub->ports);
	for (unsigned int i = 0; i < nports; i++) {
		hub->ports[i] = kunit_kzalloc(test, sizeof(*hub->ports[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, hub->ports[i]);
	}

	device_initialize(&hdev->dev);
	hdev->state = USB_STATE_CONFIGURED;
	hdev->speed = USB_SPEED_HIGH;
	hdev->descriptor.bDeviceClass = USB_CLASS_HUB;
	hdev->maxchild = nports;
	cfg->desc.bNumInterfaces = 1;
	cfg->interface[0] = intf;
	hdev->actconfig = cfg;
	hub->hdev = hdev;
	usb_set_intfdata(intf, hub);
	return hub;
}

static struct usb_device *port_power_test_make_intf_dev(struct kunit *test,
							u8 if_class,
							bool configured)
{
	struct usb_device *udev = kunit_kzalloc(test, sizeof(*udev), GFP_KERNEL);
	struct usb_host_config *cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, udev);
	KUNIT_ASSERT_NOT_NULL(test, cfg);

	device_initialize(&udev->dev);
	udev->speed = USB_SPEED_HIGH;
	udev->descriptor.bDeviceClass = USB_CLASS_PER_INTERFACE;
	udev->descriptor.bNumConfigurations = 1;
	cfg->desc.bNumInterfaces = 1;

	if (configured) {
		struct usb_interface *intf = kunit_kzalloc(test, sizeof(*intf), GFP_KERNEL);
		struct usb_host_interface *alts = kunit_kcalloc(test, 2, sizeof(*alts), GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, intf);
		KUNIT_ASSERT_NOT_NULL(test, alts);

		alts[0].desc.bInterfaceClass = if_class;
		alts[0].desc.bInterfaceProtocol = 0x50;
		alts[1].desc.bInterfaceClass = if_class;
		alts[1].desc.bInterfaceProtocol = 0x62;
		intf->altsetting = alts;
		intf->num_altsetting = 2;
		intf->cur_altsetting = &alts[0];
		cfg->interface[0] = intf;
		udev->state = USB_STATE_CONFIGURED;
		udev->actconfig = cfg;
	} else {
		struct usb_interface_cache *intfc =
			kunit_kzalloc(test, struct_size(intfc, altsetting, 1), GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, intfc);
		intfc->num_altsetting = 1;
		intfc->altsetting[0].desc.bInterfaceClass = if_class;
		cfg->intf_cache[0] = intfc;
		udev->state = USB_STATE_ADDRESS;
		udev->config = cfg;
	}

	return udev;
}

/*
 * A delayed late-SS reconnect must never power-cycle a USB2 hub while a mass
 * storage device hangs below either the USB2 or SuperSpeed half of the dock
 * (including behind a nested hub or plugged in during the wait), or while the
 * peer SuperSpeed hub subtree is locked. An immediate cold-plug reconnect
 * still runs.
 */
static void port_power_test_late_ss_delayed_mass_storage(struct kunit *test)
{
	struct port_power_test *t = test->priv;
	struct usb_hub *hs_hub = usb_get_intfdata(t->hs_root->actconfig->interface[0]);
	struct usb_port *port = to_usb_port(t->hs_port);
	struct usb_port *peer = to_usb_port(t->ss_port);
	struct usb_device *hs = kunit_kzalloc(test, sizeof(*hs), GFP_KERNEL);
	struct usb_device *ss = kunit_kzalloc(test, sizeof(*ss), GFP_KERNEL);
	struct usb_device *sub_hdev = kunit_kzalloc(test, sizeof(*sub_hdev), GFP_KERNEL);
	struct usb_device *ss_sub_hdev = kunit_kzalloc(test, sizeof(*ss_sub_hdev), GFP_KERNEL);
	struct device_node *connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	struct deferred_retry_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	struct usb_hub *dock_hub, *sub_hub, *ss_hub, *ss_sub_hub;
	struct usb_device *direct_drive, *nested_drive, *hid_dev;
	struct usb_device *ss_direct_drive, *ss_nested_drive, *ss_eth_dev;
	unsigned long saved_last;
	bool consumed;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, hs_hub);
	KUNIT_ASSERT_NOT_NULL(test, hs);
	KUNIT_ASSERT_NOT_NULL(test, ss);
	KUNIT_ASSERT_NOT_NULL(test, sub_hdev);
	KUNIT_ASSERT_NOT_NULL(test, ss_sub_hdev);
	KUNIT_ASSERT_NOT_NULL(test, connector);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dock_hub = port_power_test_init_fake_hub(test, hs, 2);
	sub_hub = port_power_test_init_fake_hub(test, sub_hdev, 2);
	direct_drive = port_power_test_make_intf_dev(test, USB_CLASS_MASS_STORAGE, true);
	nested_drive = port_power_test_make_intf_dev(test, USB_CLASS_MASS_STORAGE, false);
	hid_dev = port_power_test_make_intf_dev(test, USB_CLASS_HID, true);

	dock_hub->ports[0]->child = sub_hdev;
	sub_hub->ports[0]->child = hid_dev;

	ss_hub = port_power_test_init_fake_hub(test, ss, 2);
	ss->parent = t->ss_root;
	ss->portnum = 1;
	ss->speed = USB_SPEED_SUPER_PLUS;
	ss->descriptor.bDeviceProtocol = USB_HUB_PR_SS;

	ss_sub_hub = port_power_test_init_fake_hub(test, ss_sub_hdev, 2);
	ss_sub_hdev->speed = USB_SPEED_SUPER_PLUS;
	ss_sub_hdev->descriptor.bDeviceProtocol = USB_HUB_PR_SS;

	ss_direct_drive = port_power_test_make_intf_dev(test, USB_CLASS_MASS_STORAGE, true);
	ss_direct_drive->speed = USB_SPEED_SUPER_PLUS;
	ss_nested_drive = port_power_test_make_intf_dev(test, USB_CLASS_MASS_STORAGE, false);
	ss_nested_drive->speed = USB_SPEED_SUPER_PLUS;
	ss_eth_dev = port_power_test_make_intf_dev(test, USB_CLASS_VENDOR_SPEC, true);
	ss_eth_dev->speed = USB_SPEED_SUPER;

	ss_hub->ports[0]->child = ss_sub_hdev;
	ss_sub_hub->ports[0]->child = ss_eth_dev;

	ctx->t = t;
	ctx->hs_hub = hs_hub;
	ctx->port = port;
	ctx->peer = peer;
	ctx->old_chars = hs_hub->descriptor->wHubCharacteristics;
	ret = kunit_add_action_or_reset(test, port_power_test_deferred_retry_cleanup, ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	hs_hub->descriptor->wHubCharacteristics = cpu_to_le16(HUB_CHAR_NO_LPSM | HUB_CHAR_NO_OCPM);
	t->hs_root->level = 1;
	port->connector_node = connector;
	peer->connector_node = connector;
	port->child = hs;
	peer->child = ss;
	peer->ss_handover_seen = true;
	peer->ss_handover_generation = 2;
	port->ss_reconnected = true;
	port->ss_reconnect_generation = 1;

	/* 1. Delayed by backoff with mass storage directly below hs: dropped before cut. */
	dock_hub->ports[1]->child = direct_drive;
	port->ss_reconnect_attempted = true;
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	saved_last = jiffies - USB_SS_RECONNECT_MIN_BACKOFF + msecs_to_jiffies(100);
	port->ss_last_reconnect = saved_last;

	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_FALSE(test, port->reconnect_delayed);
	KUNIT_EXPECT_EQ(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, USB_SS_RECONNECT_MIN_BACKOFF);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 2. Delayed by flap quiet window; drive arrives mid-wait behind a nested USB2 hub. */
	dock_hub->ports[1]->child = NULL;
	port->ss_reconnect_attempted = true;
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	saved_last = jiffies - USB_SS_RECONNECT_STABLE_TIME;
	port->ss_last_reconnect = saved_last;
	peer->ss_disconnect_seen = true;
	peer->ss_flap_count = USB_SS_FLAP_THRESHOLD;
	peer->ss_last_disconnect = jiffies - USB_SS_FLAP_WINDOW + msecs_to_jiffies(150);

	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
	usb_lock_device(sub_hdev);
	sub_hub->ports[1]->child = nested_drive;
	usb_unlock_device(sub_hdev);
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_FALSE(test, port->reconnect_delayed);
	KUNIT_EXPECT_EQ(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, USB_SS_RECONNECT_MIN_BACKOFF);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 3. Delayed by backoff with a USB3 drive directly below ss (hs has no storage). */
	sub_hub->ports[1]->child = NULL;
	ss_hub->ports[1]->child = ss_direct_drive;
	peer->ss_disconnect_seen = false;
	peer->ss_flap_count = 0;
	port->ss_reconnect_attempted = true;
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	saved_last = jiffies - USB_SS_RECONNECT_MIN_BACKOFF + msecs_to_jiffies(100);
	port->ss_last_reconnect = saved_last;

	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_FALSE(test, port->reconnect_delayed);
	KUNIT_EXPECT_EQ(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, USB_SS_RECONNECT_MIN_BACKOFF);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 4. Delayed by flap quiet window; USB3 drive arrives mid-wait behind a nested SS hub. */
	ss_hub->ports[1]->child = NULL;
	port->ss_reconnect_attempted = true;
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	saved_last = jiffies - USB_SS_RECONNECT_STABLE_TIME;
	port->ss_last_reconnect = saved_last;
	peer->ss_disconnect_seen = true;
	peer->ss_flap_count = USB_SS_FLAP_THRESHOLD;
	peer->ss_last_disconnect = jiffies - USB_SS_FLAP_WINDOW + msecs_to_jiffies(200);

	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
	usb_lock_device(ss_sub_hdev);
	ss_sub_hub->ports[1]->child = ss_nested_drive;
	usb_unlock_device(ss_sub_hdev);
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_FALSE(test, port->reconnect_delayed);
	KUNIT_EXPECT_EQ(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, USB_SS_RECONNECT_MIN_BACKOFF);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 5. Busy ss hub lock during delayed retry is treated conservatively without blocking. */
	ss_sub_hub->ports[1]->child = NULL;
	peer->ss_disconnect_seen = false;
	peer->ss_flap_count = 0;
	port->ss_reconnect_attempted = true;
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	saved_last = jiffies - USB_SS_RECONNECT_MIN_BACKOFF + msecs_to_jiffies(100);
	port->ss_last_reconnect = saved_last;

	usb_lock_device(ss);
	hub_reconnect_ss_peer(ss_hub);
	consumed = port_power_test_wait_reconnect_consumed(hs_hub, port);
	usb_unlock_device(ss);
	KUNIT_ASSERT_TRUE(test, consumed);
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_FALSE(test, port->reconnect_delayed);
	KUNIT_EXPECT_EQ(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, USB_SS_RECONNECT_MIN_BACKOFF);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 6. Busy child lock below ss during delayed retry is also treated conservatively. */
	port->ss_reconnect_backoff = USB_SS_RECONNECT_MIN_BACKOFF;
	saved_last = jiffies - USB_SS_RECONNECT_MIN_BACKOFF + msecs_to_jiffies(100);
	port->ss_last_reconnect = saved_last;

	usb_lock_device(ss_sub_hdev);
	hub_reconnect_ss_peer(ss_hub);
	consumed = port_power_test_wait_reconnect_consumed(hs_hub, port);
	usb_unlock_device(ss_sub_hdev);
	KUNIT_ASSERT_TRUE(test, consumed);
	KUNIT_EXPECT_NULL(test, port->reconnect_hs);
	KUNIT_EXPECT_NULL(test, port->reconnect_ss);
	KUNIT_EXPECT_FALSE(test, port->reconnect_delayed);
	KUNIT_EXPECT_EQ(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, port->ss_reconnect_backoff, USB_SS_RECONNECT_MIN_BACKOFF);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 7. Disconnected storage devices (NOTATTACHED) under hs and ss do not block retry. */
	sub_hub->ports[1]->child = nested_drive;
	ss_sub_hub->ports[1]->child = ss_nested_drive;
	nested_drive->state = USB_STATE_NOTATTACHED;
	ss_nested_drive->state = USB_STATE_NOTATTACHED;
	peer->ss_disconnect_seen = true;
	peer->ss_flap_count = USB_SS_FLAP_THRESHOLD;
	peer->ss_last_disconnect = jiffies - USB_SS_FLAP_WINDOW + msecs_to_jiffies(100);
	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_PTR_EQ(test, READ_ONCE(port->reconnect_ss), ss);
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_NE(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);

	/* 8. Immediate (non-delayed) cold-plug reconnect still runs with storage attached. */
	sub_hub->ports[1]->child = NULL;
	ss_sub_hub->ports[1]->child = NULL;
	dock_hub->ports[1]->child = direct_drive;
	ss_hub->ports[1]->child = ss_direct_drive;
	peer->ss_disconnect_seen = false;
	peer->ss_flap_count = 0;
	port->ss_reconnect_attempted = false;
	port->ss_reconnect_backoff = 0;
	saved_last = jiffies - USB_SS_RECONNECT_STABLE_TIME;
	port->ss_last_reconnect = saved_last;

	hub_reconnect_ss_peer(ss_hub);
	KUNIT_ASSERT_TRUE(test, port_power_test_wait_reconnect_consumed(hs_hub, port));
	KUNIT_EXPECT_TRUE(test, port->ss_reconnect_attempted);
	KUNIT_EXPECT_NE(test, port->ss_last_reconnect, saved_last);
	KUNIT_EXPECT_EQ(test, kref_read(&hs->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&ss->dev.kobj.kref), 1U);
}

static struct kunit_case port_power_test_cases[] = {
	KUNIT_CASE(port_power_test_late_ss_delayed_mass_storage),
	KUNIT_CASE(port_power_test_late_ss_deferred_retry),
	KUNIT_CASE(port_power_test_late_ss_storm_replay),
	KUNIT_CASE(port_power_test_late_ss_flapping),
	KUNIT_CASE(port_power_test_late_ss_backoff),
	KUNIT_CASE(port_power_test_late_ss_handover),
	KUNIT_CASE(port_power_test_retrain_warm),
	KUNIT_CASE(port_power_test_retrain_detect),
	KUNIT_CASE(port_power_test_retrain_bounded),
	KUNIT_CASE(port_power_test_retrain_healthy),
	KUNIT_CASE(port_power_test_retrain_error),
	KUNIT_CASE(port_power_test_retrain_owner),
#if IS_ENABLED(CONFIG_OF_DYNAMIC)
	KUNIT_CASE(port_power_test_connector_graph),
	KUNIT_CASE(port_power_test_connector_graph_legacy),
	KUNIT_CASE(port_power_test_role_switch_port0),
	KUNIT_CASE(port_power_test_role_switch_unnamed_port),
	KUNIT_CASE(port_power_test_role_switch_no_prop),
	KUNIT_CASE(port_power_test_role_switch_disabled),
	KUNIT_CASE(port_power_test_role_switch_port1_precedence),
#endif
	KUNIT_CASE(port_power_test_late_ss_decision),
	KUNIT_CASE(port_power_test_late_ss_attachment),
	KUNIT_CASE(port_power_test_hold),
	KUNIT_CASE(port_power_test_runtime_pm),
	KUNIT_CASE(port_power_test_runtime_suspended),
	KUNIT_CASE(port_power_test_disable),
	KUNIT_CASE(port_power_test_disabled_suspended),
	KUNIT_CASE(port_power_test_removed_held),
	KUNIT_CASE(port_power_review_disabled_peer_resume),
	KUNIT_CASE(port_power_test_disabled_repowered),
	KUNIT_CASE(port_power_test_unowned_off),
	KUNIT_CASE(port_power_review_failed_takeover),
	{}
};

static struct kunit_suite port_power_test_suite = {
	.name = "usb-hub-port-power",
	.init = port_power_test_init,
	.test_cases = port_power_test_cases,
};

kunit_test_suite(port_power_test_suite);

MODULE_DESCRIPTION("KUnit tests for USB hub port power switching");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
