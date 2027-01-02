// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* KUnit tests for M4 (firmware 26.x) panel layer-0 colour curve clearing. */

#include <kunit/device.h>
#include <kunit/test.h>

struct m4_curve {
	struct iomfb_m4 dcp;
	u32 version, type;
	u32 get_status, set_status;
	int get_ret, set_ret;
	unsigned int gets, sets;
	u64 masks[4];
	bool bad_request;
};

static struct m4_curve *m4_curve_current;

static int m4_curve_call(void *cookie, unsigned int method, bool remote,
			 const void *in, u32 in_size, void *out, u32 out_size)
{
	struct m4_curve *s = m4_curve_current;
	const struct dcp_iomfb_block_args *args = in;
	u64 mask = le64_to_cpu(args->params[2]);

	memset(out, 0, out_size);
	s->bad_request |= remote || le32_to_cpu(args->block_type) != 0x34 ||
			  le32_to_cpu(args->param_count) != 4;
	if (method == 120) {
		s->gets++;
		s->bad_request |= in_size != 92 || out_size != 4100 || mask != 7 ||
				  get_unaligned_le64((const u8 *)in + 84) != 0x290;
		if (s->get_ret)
			return s->get_ret;
		put_unaligned_le32(s->version, out);
		put_unaligned_le32(s->type, (u8 *)out + 8);
		put_unaligned_le32(s->get_status, (u8 *)out + 4096);
		return 0;
	}
	s->bad_request |= method != 119 || in_size != 4204 || out_size != 4 ||
			  get_unaligned_le32((const u8 *)in + 84) != 1 ||
			  get_unaligned_le32((const u8 *)in + 92) != 0 ||
			  get_unaligned_le64((const u8 *)in + 0x1054) != 0x290;
	if (s->sets < ARRAY_SIZE(s->masks))
		s->masks[s->sets] = mask;
	s->sets++;
	if (s->set_ret)
		return s->set_ret;
	put_unaligned_le32(s->set_status, out);
	return 0;
}

static struct m4_curve *m4_curve_setup(struct kunit *test, u32 version, u32 type)
{
	struct m4_curve *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct device *dev = kunit_device_register(test, "dcp-m4-curve");

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	s->dcp.dev = dev;
	mutex_init(&s->dcp.lock);
	s->version = version;
	s->type = type;
	m4_curve_current = s;
	kunit_activate_static_stub(test, dcp_m4_runtime_call, m4_curve_call);
	return s;
}

static int m4_curve_clear(struct m4_curve *s)
{
	guard(mutex)(&s->dcp.lock);
	return iomfb_m4_clear_curve(&s->dcp);
}

/* A leftover curve goes: all channels, then the first alone, once a session. */
static void m4_curve_active(struct kunit *test)
{
	struct m4_curve *s = m4_curve_setup(test, 1, 4);

	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	KUNIT_EXPECT_EQ(test, s->gets, 1U);
	KUNIT_ASSERT_EQ(test, s->sets, 2U);
	KUNIT_EXPECT_EQ(test, s->masks[0], 7ULL);
	KUNIT_EXPECT_EQ(test, s->masks[1], 1ULL);
	KUNIT_EXPECT_FALSE(test, s->bad_request);

	/* Losing panel state re-arms the check for the next PQ frame. */
	iomfb_m4_matrix_lost(&s->dcp);
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	KUNIT_EXPECT_EQ(test, s->gets, 2U);
	KUNIT_EXPECT_EQ(test, s->sets, 4U);
	KUNIT_EXPECT_FALSE(test, s->bad_request);
}

/* No curve, or a layout this driver doesn't know: only read. */
static void m4_curve_absent(struct kunit *test)
{
	struct m4_curve *s = m4_curve_setup(test, 1, 0);

	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	s->dcp.curve_checked = false;
	s->version = 2;
	s->type = 4;
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	KUNIT_EXPECT_EQ(test, s->gets, 2U);
	KUNIT_EXPECT_EQ(test, s->sets, 0U);
	KUNIT_EXPECT_FALSE(test, s->bad_request);
}

/* A firmware refusal is non-fatal to the swap and not repeated. */
static void m4_curve_refused(struct kunit *test)
{
	struct m4_curve *s = m4_curve_setup(test, 1, 4);

	s->set_status = 1;
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	KUNIT_EXPECT_EQ(test, s->sets, 1U);
	s->dcp.curve_checked = false;
	s->get_status = 1;
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	KUNIT_EXPECT_EQ(test, s->gets, 2U);
	KUNIT_EXPECT_EQ(test, s->sets, 1U);
}

/* Transport failures are returned so the caller does not swap on a dead link. */
static void m4_curve_transport_error(struct kunit *test)
{
	struct m4_curve *s = m4_curve_setup(test, 1, 4);

	s->get_ret = -EIO;
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), -EIO);
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), 0);
	s->dcp.curve_checked = false;
	s->get_ret = 0;
	s->set_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, m4_curve_clear(s), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, s->gets, 2U);
	KUNIT_EXPECT_EQ(test, s->sets, 1U);
}

static struct kunit_case m4_curve_cases[] = {
	KUNIT_CASE(m4_curve_active),
	KUNIT_CASE(m4_curve_absent),
	KUNIT_CASE(m4_curve_refused),
	KUNIT_CASE(m4_curve_transport_error),
	{}
};

static struct kunit_suite m4_curve_suite = {
	.name = "dcp_m4_curve",
	.test_cases = m4_curve_cases,
};

kunit_test_suite(m4_curve_suite);
