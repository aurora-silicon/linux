// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the Discover Identity data of Type-C partners and cables.
 * The class keeps its own copy: nothing it reads later, for sysfs or for the
 * altmode checks, may come from the storage the port driver passed in.
 */
#include <kunit/device.h>
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/module.h>
#include <linux/poison.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/usb/pd_vdo.h>
#include <linux/usb/typec.h>
#include <linux/usb/typec_dp.h>

#include "class.h"

static const struct usb_pd_identity identity_test_hub = {
	.id_header = VDO_IDH(0, 1, IDH_PTYPE_HUB, 0, IDH_PTYPE_DFP_HOST, 2, 0x1234),
	.cert_stat = 0x11111111,
	.product = 0x22222222,
	.vdo = { (DEV_USB2_CAPABLE | DEV_USB3_CAPABLE) << 24, 0x33333333, 0x44444444 },
};

static const struct usb_pd_identity identity_test_usb2_cable = {
	.id_header = VDO_IDH(0, 0, IDH_PTYPE_PCABLE, 0, 0, 0, 0x1234),
	.cert_stat = 0x55555555,
	.product = 0x66666666,
	.vdo = { 0x40 | CABLE_USB2_ONLY, 0x77777777, 0x88888888 },
};

static const struct usb_pd_identity identity_test_usb4_cable = {
	.id_header = VDO_IDH(0, 0, IDH_PTYPE_PCABLE, 0, 0, 0, 0x5678),
	.cert_stat = 0x99999999,
	.product = 0xaaaaaaaa,
	.vdo = { 0x40 | CABLE_USB4_GEN3, 0xbbbbbbbb, 0xcccccccc },
};

KUNIT_DEFINE_ACTION_WRAPPER(identity_test_unregister_port, typec_unregister_port,
			    struct typec_port *);
KUNIT_DEFINE_ACTION_WRAPPER(identity_test_unregister_partner, typec_unregister_partner,
			    struct typec_partner *);
KUNIT_DEFINE_ACTION_WRAPPER(identity_test_unregister_cable, typec_unregister_cable,
			    struct typec_cable *);
KUNIT_DEFINE_ACTION_WRAPPER(identity_test_unregister_altmode, typec_unregister_altmode,
			    struct typec_altmode *);

/* A port in the host role. */
static struct typec_port *identity_test_port(struct kunit *test)
{
	static const struct typec_capability cap = {
		.type = TYPEC_PORT_DRP,
		.data = TYPEC_PORT_DFP,
		.prefer_role = TYPEC_NO_PREFERRED_ROLE,
	};
	struct typec_port *port;
	struct device *dev;

	dev = kunit_device_register(test, "typec-identity-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	port = typec_register_port(dev, &cap);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, port);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, identity_test_unregister_port,
							port), 0);
	return port;
}

static struct typec_partner *identity_test_partner(struct kunit *test, struct typec_port *port,
						   struct usb_pd_identity *id)
{
	struct typec_partner_desc desc = { .usb_pd = 1, .identity = id };
	struct typec_partner *partner = typec_register_partner(port, &desc);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, partner);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, identity_test_unregister_partner,
							partner), 0);
	return partner;
}

static struct typec_cable *identity_test_cable(struct kunit *test, struct typec_port *port,
					       struct usb_pd_identity *id)
{
	struct typec_cable_desc desc = { .type = USB_PLUG_TYPE_C, .active = 1, .identity = id };
	struct typec_cable *cable = typec_register_cable(port, &desc);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cable);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, identity_test_unregister_cable,
							cable), 0);
	return cable;
}

/* The DisplayPort altmode of @partner, bound to one of @port. */
static struct typec_altmode *identity_test_altmode(struct kunit *test, struct typec_port *port,
						   struct typec_partner *partner)
{
	const struct typec_altmode_desc desc = {
		.svid = USB_TYPEC_DP_SID,
		.mode = USB_TYPEC_DP_MODE,
	};
	struct typec_altmode *alt;

	alt = typec_port_register_altmode(port, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, alt);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, identity_test_unregister_altmode,
							alt), 0);
	alt = typec_partner_register_altmode(partner, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, alt);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, identity_test_unregister_altmode,
							alt), 0);
	return alt;
}

/* The storage of a port driver, which holds @id. */
static struct usb_pd_identity *identity_test_storage(struct kunit *test,
						     const struct usb_pd_identity *id)
{
	struct usb_pd_identity *storage = kunit_kzalloc(test, sizeof(*storage), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, storage);
	*storage = *id;
	return storage;
}

/* The port driver goes away. Without KASAN the poison still shows a late read. */
static void identity_test_free(struct kunit *test, struct usb_pd_identity *storage)
{
	memset(storage, POISON_FREE, sizeof(*storage));
	kunit_kfree(test, storage);
}

static struct device_attribute *identity_test_attr(const struct attribute_group *const *groups,
						   const char *name)
{
	struct attribute **attr;

	for (; groups && *groups; groups++)
		for (attr = (*groups)->attrs; *attr; attr++)
			if (!strcmp((*attr)->name, name))
				return container_of(*attr, struct device_attribute, attr);
	return NULL;
}

/* Reads the attribute @name of @dev as sysfs does. */
static void identity_test_expect(struct kunit *test, struct device *dev, const char *name,
				 const char *want)
{
	struct device_attribute *attr;
	char *buf;

	attr = identity_test_attr(dev->groups, name) ?: identity_test_attr(dev->type->groups, name);
	KUNIT_ASSERT_NOT_NULL_MSG(test, attr, "%s", name);
	buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	attr->show(dev, attr, buf);
	KUNIT_EXPECT_STREQ_MSG(test, buf, want, "%s", name);
	kunit_kfree(test, buf);
}

static void identity_test_expect_id(struct kunit *test, struct device *dev,
				    const struct usb_pd_identity *id)
{
	const struct {
		const char *name;
		u32 vdo;
	} attrs[] = {
		{ "id_header", id->id_header },
		{ "cert_stat", id->cert_stat },
		{ "product", id->product },
		{ "product_type_vdo1", id->vdo[0] },
		{ "product_type_vdo2", id->vdo[1] },
		{ "product_type_vdo3", id->vdo[2] },
	};
	char want[16];
	size_t i;

	for (i = 0; i < ARRAY_SIZE(attrs); i++) {
		snprintf(want, sizeof(want), "0x%08x\n", attrs[i].vdo);
		identity_test_expect(test, dev, attrs[i].name, want);
	}
}

/* Whether sysfs has @name, a file or a directory, under @dev. */
static bool identity_test_in_sysfs(struct device *dev, const char *name)
{
	struct kernfs_node *kn = sysfs_get_dirent(dev->kobj.sd, name);
	bool found = kn;

	sysfs_put(kn);
	return found;
}

static void typec_partner_identity_outlives_driver_test(struct kunit *test)
{
	struct usb_pd_identity *storage = identity_test_storage(test, &identity_test_hub);
	struct typec_port *port = identity_test_port(test);
	struct typec_partner *partner = identity_test_partner(test, port, storage);

	identity_test_free(test, storage);

	KUNIT_EXPECT_TRUE(test, identity_test_in_sysfs(&partner->dev, "identity"));
	identity_test_expect_id(test, &partner->dev, &identity_test_hub);
	identity_test_expect(test, &partner->dev, "type", "hub\n");

	/* The role change reads the identity too, for its uevent. */
	typec_set_data_role(port, TYPEC_DEVICE);
	identity_test_expect(test, &partner->dev, "type", "host\n");
}

/* Drivers register a partner first and learn its identity later. */
static void typec_partner_identity_update_test(struct kunit *test)
{
	const struct usb_pd_identity unknown = {};
	struct usb_pd_identity *storage = identity_test_storage(test, &unknown);
	struct typec_port *port = identity_test_port(test);
	struct typec_partner *partner = identity_test_partner(test, port, storage);

	identity_test_expect_id(test, &partner->dev, &unknown);

	*storage = identity_test_hub;
	KUNIT_EXPECT_EQ(test, typec_partner_set_identity(partner, storage), 0);
	KUNIT_EXPECT_EQ(test, partner->usb_capability, USB_CAPABILITY_USB2 | USB_CAPABILITY_USB3);
	identity_test_free(test, storage);

	identity_test_expect_id(test, &partner->dev, &identity_test_hub);
	identity_test_expect(test, &partner->dev, "type", "hub\n");
}

static void typec_cable_identity_outlives_driver_test(struct kunit *test)
{
	struct usb_pd_identity *storage = identity_test_storage(test, &identity_test_usb2_cable);
	struct typec_port *port = identity_test_port(test);
	struct typec_partner *partner = identity_test_partner(test, port, NULL);
	struct typec_altmode *alt = identity_test_altmode(test, port, partner);
	struct typec_cable *cable = identity_test_cable(test, port, storage);

	identity_test_free(test, storage);

	KUNIT_EXPECT_TRUE(test, identity_test_in_sysfs(&cable->dev, "identity"));
	identity_test_expect_id(test, &cable->dev, &identity_test_usb2_cable);
	identity_test_expect(test, &cable->dev, "type", "passive\n");
	KUNIT_EXPECT_TRUE(test, typec_cable_altmode_unsupported(alt));

	storage = identity_test_storage(test, &identity_test_usb4_cable);
	KUNIT_EXPECT_EQ(test, typec_cable_set_identity(cable, storage), 0);
	identity_test_free(test, storage);

	identity_test_expect_id(test, &cable->dev, &identity_test_usb4_cable);
	KUNIT_EXPECT_FALSE(test, typec_cable_altmode_unsupported(alt));
}

/* A driver that registers no identity gets no files that would read one. */
static void typec_no_identity_test(struct kunit *test)
{
	struct typec_port *port = identity_test_port(test);
	struct typec_partner *partner = identity_test_partner(test, port, NULL);
	struct typec_altmode *alt = identity_test_altmode(test, port, partner);
	struct typec_cable *cable = identity_test_cable(test, port, NULL);

	KUNIT_EXPECT_FALSE(test, identity_test_in_sysfs(&partner->dev, "identity"));
	KUNIT_EXPECT_FALSE(test, identity_test_in_sysfs(&partner->dev, "type"));
	identity_test_expect(test, &partner->dev, "type", "");
	KUNIT_EXPECT_EQ(test, typec_partner_set_identity(partner, &identity_test_hub), -EINVAL);
	typec_set_data_role(port, TYPEC_DEVICE);

	KUNIT_EXPECT_FALSE(test, identity_test_in_sysfs(&cable->dev, "identity"));
	identity_test_expect(test, &cable->dev, "type", "active\n");
	KUNIT_EXPECT_EQ(test, typec_cable_set_identity(cable, &identity_test_usb2_cable), -EINVAL);
	KUNIT_EXPECT_FALSE(test, typec_cable_altmode_unsupported(alt));
}

static struct kunit_case typec_identity_test_cases[] = {
	KUNIT_CASE(typec_partner_identity_outlives_driver_test),
	KUNIT_CASE(typec_partner_identity_update_test),
	KUNIT_CASE(typec_cable_identity_outlives_driver_test),
	KUNIT_CASE(typec_no_identity_test),
	{}
};

static struct kunit_suite typec_identity_test_suite = {
	.name = "typec_identity",
	.test_cases = typec_identity_test_cases,
};

kunit_test_suite(typec_identity_test_suite);

MODULE_DESCRIPTION("KUnit tests for the USB Type-C partner and cable identity");
MODULE_LICENSE("GPL");
