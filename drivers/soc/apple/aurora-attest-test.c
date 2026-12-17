// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for drivers/soc/apple/aurora-attest.c (Aurora attestation v1
 * transport).
 *
 * Included from aurora-attest.c under CONFIG_APPLE_AURORA_ATTEST_KUNIT_TEST.
 */

#include <kunit/test.h>
#include <linux/vmalloc.h>

static u8 *make_test_bundle(struct kunit *test, u32 tpms_len, u32 sig_len,
			    u32 dev_len, u32 extra_tail, u32 *out_len)
{
	u32 total = AURORA_ATTEST_BUNDLE_HDR_LEN + tpms_len + sig_len + dev_len + extra_tail;
	u8 *buf = kunit_kzalloc(test, total, GFP_KERNEL);
	u32 i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	put_unaligned_le32(tpms_len, buf + 0);
	put_unaligned_le32(sig_len, buf + 4);
	put_unaligned_le32(dev_len, buf + 8);
	for (i = 0; i < tpms_len; i++)
		buf[12 + i] = (u8)(0xa0 ^ i);
	for (i = 0; i < sig_len; i++)
		buf[12 + tpms_len + i] = (u8)(0x50 ^ i);
	for (i = 0; i < dev_len; i++)
		buf[12 + tpms_len + sig_len + i] = (u8)(0x30 ^ (i & 0xff));
	*out_len = total;
	return buf;
}

static void aurora_attest_test_bundle_bounds_rejected(struct kunit *test)
{
	struct aurora_attest_bundle parsed;
	u8 *buf;
	u32 len;

	/* Zero TPMS length refused. */
	buf = make_test_bundle(test, 0, 64, 128, 0, &len);
	KUNIT_EXPECT_EQ(test, aurora_attest_parse_bundle(buf, len, &parsed), -EPROTO);

	/* Oversized TPMS (> 512) and TPMT_SIGNATURE (> 72) refused. */
	buf = make_test_bundle(test, AURORA_ATTEST_TPMS_MAX + 1, 64, 128, 0, &len);
	KUNIT_EXPECT_EQ(test, aurora_attest_parse_bundle(buf, len, &parsed), -EPROTO);
	buf = make_test_bundle(test, 64, AURORA_ATTEST_SIG_MAX + 1, 128, 0, &len);
	KUNIT_EXPECT_EQ(test, aurora_attest_parse_bundle(buf, len, &parsed), -EPROTO);

	/* Extra trailing byte after declared lengths refused. */
	buf = make_test_bundle(test, 64, 64, 128, 1, &len);
	KUNIT_EXPECT_EQ(test, aurora_attest_parse_bundle(buf, len, &parsed), -EPROTO);

	/* Maximum valid bundle (12 + 512 + 72 + 65536 = 66132) accepted. */
	buf = make_test_bundle(test, AURORA_ATTEST_TPMS_MAX, AURORA_ATTEST_SIG_MAX,
			       AURORA_ATTEST_DEVICE_MAX, 0, &len);
	KUNIT_ASSERT_EQ(test, len, AURORA_ATTEST_BUNDLE_MAX);
	KUNIT_EXPECT_EQ(test, aurora_attest_parse_bundle(buf, len, &parsed), 0);
}

static struct {
	int quote_rc;
	int sep_rc;
	size_t sep_len;
	u8 seen_nonce[AURORA_ATTEST_NONCE_LEN];
	u8 seen_digest[32];
	u8 reply_digest[32];
	u8 reply_ak_spki[91];
	u8 reply_tpms[145];
	u8 reply_sig[72];
} mock_gl2;

static int mock_gl2_quote(const u8 nonce[32], struct gl2_ftpm_attest_reply *out)
{
	memcpy(mock_gl2.seen_nonce, nonce, 32);
	if (mock_gl2.quote_rc)
		return mock_gl2.quote_rc;
	out->magic = GL2_FTPM_ATTEST_MAGIC;
	out->version = GL2_FTPM_ATTEST_VERSION;
	memcpy(out->binding_digest, mock_gl2.reply_digest, 32);
	memcpy(out->ak_spki, mock_gl2.reply_ak_spki, sizeof(out->ak_spki));
	memcpy(out->tpms, mock_gl2.reply_tpms, sizeof(out->tpms));
	memcpy(out->sig, mock_gl2.reply_sig, sizeof(out->sig));
	return 0;
}

static int mock_gl2_sep_dak(const u8 digest[32], u8 *out_der, size_t cap,
			    size_t *out_len)
{
	memcpy(mock_gl2.seen_digest, digest, 32);
	if (mock_gl2.sep_rc)
		return mock_gl2.sep_rc;
	if (mock_gl2.sep_len <= cap)
		memset(out_der, 0x5c, mock_gl2.sep_len);
	*out_len = mock_gl2.sep_len;
	return 0;
}

static void aurora_attest_test_gl2_collect_success(struct kunit *test)
{
	struct aurora_attest_dev adev = {
		.version = AURORA_ATTEST_ABI_VERSION,
		.page_size = AURORA_ATTEST_PAGE_SIZE,
		.max_bundle = AURORA_ATTEST_BUNDLE_MAX,
		.quote_fn = mock_gl2_quote,
		.sep_dak_fn = mock_gl2_sep_dak,
	};
	struct aurora_attest_bundle parsed;
	u8 nonce[AURORA_ATTEST_NONCE_LEN];
	u8 ak_spki[AURORA_ATTEST_AK_SPKI_MAX];
	u32 bundle_len = 0, ak_spki_len = 0;
	u8 *bundle;
	int ret;

	memset(&mock_gl2, 0, sizeof(mock_gl2));
	memset(nonce, 0x11, sizeof(nonce));
	memset(mock_gl2.reply_digest, 0x22, sizeof(mock_gl2.reply_digest));
	memset(mock_gl2.reply_ak_spki, 0x33, sizeof(mock_gl2.reply_ak_spki));
	memset(mock_gl2.reply_tpms, 0x44, sizeof(mock_gl2.reply_tpms));
	memset(mock_gl2.reply_sig, 0x55, sizeof(mock_gl2.reply_sig));
	mock_gl2.sep_len = 128;

	bundle = kunit_kzalloc(test, AURORA_ATTEST_BUNDLE_MAX, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bundle);

	ret = aurora_attest_collect_gl2(&adev, nonce, bundle, &bundle_len,
					ak_spki, &ak_spki_len);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_MEMEQ(test, mock_gl2.seen_nonce, nonce, sizeof(nonce));
	KUNIT_EXPECT_MEMEQ(test, mock_gl2.seen_digest, mock_gl2.reply_digest, 32);
	KUNIT_EXPECT_EQ(test, ak_spki_len, 91U);
	KUNIT_EXPECT_MEMEQ(test, ak_spki, mock_gl2.reply_ak_spki, 91);

	KUNIT_ASSERT_EQ(test, aurora_attest_parse_bundle(bundle, bundle_len,
							 &parsed), 0);
	KUNIT_EXPECT_EQ(test, parsed.tpms_len, 145U);
	KUNIT_EXPECT_EQ(test, parsed.sig_len, 72U);
	KUNIT_EXPECT_EQ(test, parsed.device_len, 128U);
	KUNIT_EXPECT_MEMEQ(test, parsed.tpms, mock_gl2.reply_tpms, 145);
	KUNIT_EXPECT_MEMEQ(test, parsed.sig, mock_gl2.reply_sig, 72);
}

static void aurora_attest_test_gl2_collect_errors(struct kunit *test)
{
	struct aurora_attest_dev adev = {
		.max_bundle = AURORA_ATTEST_BUNDLE_MAX,
		.quote_fn = mock_gl2_quote,
		.sep_dak_fn = mock_gl2_sep_dak,
	};
	u8 zero_nonce[AURORA_ATTEST_NONCE_LEN] = {};
	u8 nonce[AURORA_ATTEST_NONCE_LEN];
	u8 ak_spki[AURORA_ATTEST_AK_SPKI_MAX];
	u32 bundle_len = 0, ak_spki_len = 0;
	u8 *bundle;

	memset(nonce, 0x7a, sizeof(nonce));
	bundle = kunit_kzalloc(test, AURORA_ATTEST_BUNDLE_MAX, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bundle);

	/* All-zero challenge rejected before calling quote_fn. */
	KUNIT_EXPECT_EQ(test, aurora_attest_collect_gl2(&adev, zero_nonce,
							bundle, &bundle_len,
							ak_spki, &ak_spki_len),
			-EINVAL);

	/* Quote error propagates. */
	memset(&mock_gl2, 0, sizeof(mock_gl2));
	mock_gl2.quote_rc = -EOPNOTSUPP;
	KUNIT_EXPECT_EQ(test, aurora_attest_collect_gl2(&adev, nonce,
							bundle, &bundle_len,
							ak_spki, &ak_spki_len),
			-EOPNOTSUPP);

	/* SEP DAK error propagates. */
	mock_gl2.quote_rc = 0;
	mock_gl2.sep_rc = -ENODEV;
	KUNIT_EXPECT_EQ(test, aurora_attest_collect_gl2(&adev, nonce,
							bundle, &bundle_len,
							ak_spki, &ak_spki_len),
			-ENODEV);

	/* Empty or oversized SEP DER rejected. */
	mock_gl2.sep_rc = 0;
	mock_gl2.sep_len = 0;
	KUNIT_EXPECT_EQ(test, aurora_attest_collect_gl2(&adev, nonce,
							bundle, &bundle_len,
							ak_spki, &ak_spki_len),
			-EPROTO);
	mock_gl2.sep_len = AURORA_ATTEST_DEVICE_MAX + 1;
	KUNIT_EXPECT_EQ(test, aurora_attest_collect_gl2(&adev, nonce,
							bundle, &bundle_len,
							ak_spki, &ak_spki_len),
			-EPROTO);
}

static bool mock_dt_val;
static int mock_dt_calls;

static bool mock_dt_probe(void)
{
	mock_dt_calls++;
	return mock_dt_val;
}

static void aurora_attest_test_dak_gate_latches_from_dt(struct kunit *test)
{
	atomic_t cache_present = ATOMIC_INIT(0);
	atomic_t cache_absent = ATOMIC_INIT(0);

	/* Present in DT -> gated (true) and latched even if probe later flips. */
	mock_dt_val = true;
	mock_dt_calls = 0;
	KUNIT_EXPECT_TRUE(test, apple_gl2_ftpm_dak_gate_check(&cache_present,
							      mock_dt_probe));
	mock_dt_val = false;
	KUNIT_EXPECT_TRUE(test, apple_gl2_ftpm_dak_gate_check(&cache_present,
							      mock_dt_probe));
	KUNIT_EXPECT_EQ(test, mock_dt_calls, 1);

	/* Absent in DT -> open (false) and latched even if probe later flips. */
	mock_dt_val = false;
	mock_dt_calls = 0;
	KUNIT_EXPECT_FALSE(test, apple_gl2_ftpm_dak_gate_check(&cache_absent,
							       mock_dt_probe));
	mock_dt_val = true;
	KUNIT_EXPECT_FALSE(test, apple_gl2_ftpm_dak_gate_check(&cache_absent,
							       mock_dt_probe));
	KUNIT_EXPECT_EQ(test, mock_dt_calls, 1);
}

static struct kunit_case aurora_attest_test_cases[] = {
	KUNIT_CASE(aurora_attest_test_bundle_bounds_rejected),
	KUNIT_CASE(aurora_attest_test_gl2_collect_success),
	KUNIT_CASE(aurora_attest_test_gl2_collect_errors),
	KUNIT_CASE(aurora_attest_test_dak_gate_latches_from_dt),
	{}
};

static struct kunit_suite aurora_attest_test_suite = {
	.name = "aurora-attest",
	.test_cases = aurora_attest_test_cases,
};

kunit_test_suite(aurora_attest_test_suite);
