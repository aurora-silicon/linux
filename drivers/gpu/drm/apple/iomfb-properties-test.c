// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <kunit/test.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "dcp-link.h"
#include "iomfb-properties.h"

#define D(n) APPLE_DCP_LINK_TAG('D', n)

struct property_test {
	struct iomfb_properties props;
	u8 in[4168];
	u8 out[0xc04];
};

static int property_test_init(struct kunit *test)
{
	test->priv = kunit_kzalloc(test, sizeof(struct property_test), GFP_KERNEL);
	return test->priv ? 0 : -ENOMEM;
}

static void property_test_exit(struct kunit *test)
{
	struct property_test *t = test->priv;
	unsigned int i;

	iomfb_property_discard_chunk(&t->props);
	for (i = 0; i < t->props.count; i++)
		kvfree(t->props.raw[i].data);
}

static void property_transfer(struct kunit *test)
{
	struct property_test *t = test->priv;
	struct iomfb_properties *p = &t->props;
	const struct iomfb_raw_property *prop;
	int ret;

	put_unaligned_le32(4, t->in);
	ret = iomfb_property_write(p, &iomfb_panel_limits, D(127), t->in, 4, &prop);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, prop);

	memcpy(t->in, "abc", 3);
	put_unaligned_le32(3, t->in + 0x1004);
	ret = iomfb_property_write(p, &iomfb_panel_limits, D(128), t->in, 0x1008, &prop);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, prop);
	KUNIT_EXPECT_EQ(test, p->count, 0);

	/* The end message supplies the key. Only now can readers see the value. */
	strscpy(t->in, "TimingElements");
	ret = iomfb_property_write(p, &iomfb_panel_limits, D(129), t->in, 64, &prop);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, prop);
	KUNIT_EXPECT_STREQ(test, prop->key, "TimingElements");
	KUNIT_EXPECT_EQ(test, prop->size, 3);
	KUNIT_EXPECT_NULL(test, p->chunk);
	KUNIT_EXPECT_EQ(test, p->bytes, 3);

	memset(t->in, 0, 76);
	strscpy(t->in + 4, "TimingElements", 64);
	put_unaligned_le32(2, t->in + 68);
	KUNIT_EXPECT_EQ(test, iomfb_property_read(p, t->in, t->out), -ENOSPC);
	put_unaligned_le32(3, t->in + 68);
	KUNIT_ASSERT_EQ(test, iomfb_property_read(p, t->in, t->out), 0);
	KUNIT_EXPECT_MEMEQ(test, t->out, "abc", 3);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(t->out + 0xc00), 3);
}

static void property_refused_replacement(struct kunit *test)
{
	const struct iomfb_property_limits limits = { .max_size = 8, .max_bytes = 3 };
	struct property_test *t = test->priv;
	struct iomfb_properties *p = &t->props;
	struct iomfb_raw_property *old;
	const struct iomfb_raw_property *prop;
	int ret;

	strscpy(t->in, "Transport");
	strscpy(t->in + 64, "DP", 64);
	ret = iomfb_property_write(p, &limits, D(567), t->in, 128, &prop);
	KUNIT_ASSERT_EQ(test, ret, 0);
	strscpy(t->in + 64, "HDMI", 64);
	ret = iomfb_property_write(p, &limits, D(567), t->in, 128, &prop);
	KUNIT_EXPECT_EQ(test, ret, -ENOSPC);
	KUNIT_EXPECT_NULL(test, prop);

	put_unaligned_le32(3, t->in);
	ret = iomfb_property_write(p, &limits, D(127), t->in, 4, &prop);
	KUNIT_ASSERT_EQ(test, ret, 0);
	put_unaligned_le32(1, t->in + 0x1000);
	ret = iomfb_property_write(p, &limits, D(128), t->in, 0x1008, &prop);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	iomfb_property_discard_chunk(p);
	old = iomfb_property_find(p, 0, "Transport");
	KUNIT_ASSERT_NOT_NULL(test, old);
	KUNIT_EXPECT_MEMEQ(test, old->data, "DP", 2);
	KUNIT_EXPECT_EQ(test, p->bytes, 2);
	KUNIT_EXPECT_EQ(test, p->count, 1);
}

static void property_service_and_removal(struct kunit *test)
{
	struct property_test *t = test->priv;
	struct iomfb_properties *p = &t->props;
	const struct iomfb_raw_property *prop;
	int ret;

	strscpy(t->in, "ColorElements");
	ret = iomfb_property_write(p, &iomfb_panel_limits, D(552), t->in, 4164, &prop);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, prop);
	KUNIT_EXPECT_STREQ(test, prop->key, "ColorElements");

	/* A nullable dictionary is acknowledged without replacing the value. */
	t->in[4160] = 1;
	ret = iomfb_property_write(p, &iomfb_panel_limits, D(561), t->in, 4164, &prop);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, prop);

	memset(t->in, 0, sizeof(t->in));
	put_unaligned_le32(42, t->in);
	strscpy(t->in + 4, "ColorElements", 64);
	ret = iomfb_property_write(p, &iomfb_panel_limits, D(413), t->in, 4168, &prop);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, prop);
	iomfb_property_remove(p, "ColorElements");
	KUNIT_EXPECT_NULL(test, iomfb_property_find(p, 0, "ColorElements"));
	KUNIT_EXPECT_NOT_NULL(test, iomfb_property_find(p, 42, "ColorElements"));
	KUNIT_EXPECT_EQ(test, p->count, 1);
	KUNIT_EXPECT_EQ(test, p->bytes, 4096);
}

static struct kunit_case property_cases[] = {
	KUNIT_CASE(property_transfer),
	KUNIT_CASE(property_refused_replacement),
	KUNIT_CASE(property_service_and_removal),
	{}
};

static struct kunit_suite property_suite = {
	.name = "apple-dcp-properties",
	.init = property_test_init,
	.exit = property_test_exit,
	.test_cases = property_cases,
};

kunit_test_suite(property_suite);
