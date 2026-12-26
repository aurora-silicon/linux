// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for USB Type-C partner and cable identity lifetime and late
 * Discover Identity updates. Included from class.c to exercise the sysfs
 * show callbacks directly.
 */

#include <kunit/device.h>
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/gfp.h>
#include <linux/slab.h>

static void typec_class_test_free_page(void *page)
{
	free_page((unsigned long)page);
}

static char *typec_class_test_alloc_sysfs_buf(struct kunit *test)
{
	char *buf = (char *)get_zeroed_page(GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, typec_class_test_free_page, buf), 0);
	return buf;
}

static struct typec_port *typec_class_test_register_port(struct kunit *test)
{
	struct typec_capability *cap;
	struct typec_port *port;
	struct device *dev;

	dev = kunit_device_register(test, "typec-class-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	cap = kunit_kzalloc(test, sizeof(*cap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cap);
	cap->type = TYPEC_PORT_DRP;
	cap->data = TYPEC_PORT_DFP;
	cap->revision = USB_TYPEC_REV_1_2;
	cap->pd_revision = 0x0300;

	port = typec_register_port(dev, cap);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, port);
	return port;
}

static void typec_partner_identity_late_update_test(struct kunit *test)
{
	struct typec_port *port = typec_class_test_register_port(test);
	char *buf = typec_class_test_alloc_sysfs_buf(test);
	struct usb_pd_identity *src;
	struct typec_partner_desc desc = { .usb_pd = 1 };
	struct typec_partner *partner;

	src = kzalloc(sizeof(*src), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	desc.identity = src;

	partner = typec_register_partner(port, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, partner);

	KUNIT_EXPECT_GT(test, id_header_show(&partner->dev, &dev_attr_id_header, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0x00000000\n");

	/* Late Discover Identity updates the driver's struct in place. */
	src->id_header = ((u32)IDH_PTYPE_HUB << 27) | 0x1234;
	src->cert_stat = 0xdeadbeef;
	src->product = 0xabcd0001;
	src->vdo[0] = (u32)DEV_USB3_CAPABLE << 24;
	KUNIT_EXPECT_EQ(test, typec_partner_set_identity(partner), 0);

	KUNIT_EXPECT_GT(test, id_header_show(&partner->dev, &dev_attr_id_header, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0x08001234\n");
	KUNIT_EXPECT_GT(test, cert_stat_show(&partner->dev, &dev_attr_cert_stat, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0xdeadbeef\n");
	KUNIT_EXPECT_GT(test, product_show(&partner->dev, &dev_attr_product, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0xabcd0001\n");
	KUNIT_EXPECT_GT(test,
			product_type_vdo1_show(&partner->dev, &dev_attr_product_type_vdo1, buf),
			0);
	KUNIT_EXPECT_STREQ(test, buf, "0x04000000\n");
	KUNIT_EXPECT_GT(test, type_show(&partner->dev, &dev_attr_type, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "hub\n");
	KUNIT_EXPECT_TRUE(test, !!(partner->usb_capability & USB_CAPABILITY_USB3));

	typec_unregister_partner(partner);
	kfree(src);
	typec_unregister_port(port);
}

static void typec_partner_identity_survives_source_free_test(struct kunit *test)
{
	struct typec_port *port = typec_class_test_register_port(test);
	char *buf = typec_class_test_alloc_sysfs_buf(test);
	struct usb_pd_identity *src;
	struct typec_partner_desc desc = { .usb_pd = 1 };
	struct typec_partner *partner;

	src = kzalloc(sizeof(*src), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	src->id_header = ((u32)IDH_PTYPE_HUB << 27) | 0x05ac;
	src->cert_stat = 0x11223344;
	src->product = 0x55667788;
	src->vdo[0] = (u32)DEV_USB3_CAPABLE << 24;
	desc.identity = src;

	partner = typec_register_partner(port, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, partner);
	KUNIT_EXPECT_EQ(test, typec_partner_set_identity(partner), 0);

	/* Keep a reference to the partner device while the port driver frees src. */
	get_device(&partner->dev);
	typec_unregister_partner(partner);
	memset(src, 0x5a, sizeof(*src));
	kfree(src);

	KUNIT_EXPECT_GT(test, id_header_show(&partner->dev, &dev_attr_id_header, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0x080005ac\n");
	KUNIT_EXPECT_GT(test, cert_stat_show(&partner->dev, &dev_attr_cert_stat, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0x11223344\n");
	KUNIT_EXPECT_GT(test, product_show(&partner->dev, &dev_attr_product, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0x55667788\n");
	KUNIT_EXPECT_GT(test, type_show(&partner->dev, &dev_attr_type, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "hub\n");
	KUNIT_EXPECT_EQ(test, typec_partner_set_identity(partner), -EINVAL);

	put_device(&partner->dev);
	typec_unregister_port(port);
}

static void typec_cable_identity_late_update_test(struct kunit *test)
{
	struct typec_port *port = typec_class_test_register_port(test);
	char *buf = typec_class_test_alloc_sysfs_buf(test);
	struct usb_pd_identity *src;
	struct typec_cable_desc desc = { .type = USB_PLUG_TYPE_C };
	struct typec_cable *cable;

	src = kzalloc(sizeof(*src), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	desc.identity = src;

	cable = typec_register_cable(port, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cable);

	KUNIT_EXPECT_GT(test, id_header_show(&cable->dev, &dev_attr_id_header, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0x00000000\n");

	src->id_header = ((u32)IDH_PTYPE_PCABLE << 27) | 0x05ac;
	src->vdo[0] = 0x2; /* USB 3.2 Gen 2 */
	KUNIT_EXPECT_EQ(test, typec_cable_set_identity(cable), 0);

	KUNIT_EXPECT_GT(test, id_header_show(&cable->dev, &dev_attr_id_header, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0x180005ac\n");
	KUNIT_EXPECT_GT(test,
			product_type_vdo1_show(&cable->dev, &dev_attr_product_type_vdo1, buf),
			0);
	KUNIT_EXPECT_STREQ(test, buf, "0x00000002\n");
	KUNIT_EXPECT_GT(test, type_show(&cable->dev, &dev_attr_type, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "passive\n");

	typec_unregister_cable(cable);
	kfree(src);
	typec_unregister_port(port);
}

static void typec_cable_identity_survives_source_free_test(struct kunit *test)
{
	struct typec_port *port = typec_class_test_register_port(test);
	char *buf = typec_class_test_alloc_sysfs_buf(test);
	struct usb_pd_identity *src;
	struct typec_cable_desc desc = { .type = USB_PLUG_TYPE_C };
	struct typec_cable *cable;

	src = kzalloc(sizeof(*src), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	src->id_header = ((u32)IDH_PTYPE_PCABLE << 27) | 0x05ac;
	src->vdo[0] = 0x2;
	desc.identity = src;

	cable = typec_register_cable(port, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cable);
	KUNIT_EXPECT_EQ(test, typec_cable_set_identity(cable), 0);

	get_device(&cable->dev);
	typec_unregister_cable(cable);
	memset(src, 0x5a, sizeof(*src));
	kfree(src);

	KUNIT_EXPECT_GT(test, id_header_show(&cable->dev, &dev_attr_id_header, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "0x180005ac\n");
	KUNIT_EXPECT_GT(test,
			product_type_vdo1_show(&cable->dev, &dev_attr_product_type_vdo1, buf),
			0);
	KUNIT_EXPECT_STREQ(test, buf, "0x00000002\n");
	KUNIT_EXPECT_GT(test, type_show(&cable->dev, &dev_attr_type, buf), 0);
	KUNIT_EXPECT_STREQ(test, buf, "passive\n");
	KUNIT_EXPECT_EQ(test, typec_cable_set_identity(cable), -EINVAL);

	put_device(&cable->dev);
	typec_unregister_port(port);
}

static struct kunit_case typec_class_test_cases[] = {
	KUNIT_CASE(typec_partner_identity_late_update_test),
	KUNIT_CASE(typec_partner_identity_survives_source_free_test),
	KUNIT_CASE(typec_cable_identity_late_update_test),
	KUNIT_CASE(typec_cable_identity_survives_source_free_test),
	{}
};

static struct kunit_suite typec_class_test_suite = {
	.name = "typec-class",
	.test_cases = typec_class_test_cases,
};

kunit_test_suite(typec_class_test_suite);
