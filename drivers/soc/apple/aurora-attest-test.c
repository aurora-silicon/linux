// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for drivers/soc/apple/aurora-attest.c (Aurora EL2 monitor
 * attestation v1 guest transport).
 *
 * Included from aurora-attest.c under CONFIG_APPLE_AURORA_ATTEST_KUNIT_TEST.
 * Uses a deterministic in-memory mock SMCCC monitor matching the public
 * monitor-binding v1 test vector (N = 00..1f, page = 16384, max = 66132)
 * without issuing real HVC instructions.
 */

#include <kunit/test.h>
#include <linux/vmalloc.h>

enum mock_fault_mode {
	MOCK_FAULT_NONE = 0,
	MOCK_FAULT_PENDING_TWICE,
	MOCK_FAULT_BUSY_BEGIN,
	MOCK_FAULT_ZERO_TX_ID,
	MOCK_FAULT_STATE_CHANGED,
	MOCK_FAULT_UNKNOWN_STATUS,
	MOCK_FAULT_BAD_MAGIC,
	MOCK_FAULT_BAD_NONCE,
	MOCK_FAULT_TRAILING_GARBAGE,
	MOCK_FAULT_TOTAL_MISMATCH_CHUNK2,
	MOCK_FAULT_SHORT_CHUNK,
	MOCK_FAULT_ZERO_TPMS_LEN,
	MOCK_FAULT_TRAILING_BUNDLE_BYTE,
};

struct mock_monitor {
	void *bounce;
	phys_addr_t expected_ipa;
	u32 version;
	u32 page_size;
	u32 max_bundle;
	u64 next_tx;
	u64 active_tx;
	u8 snap_nonce[AURORA_ATTEST_NONCE_LEN];
	u8 *bundle;
	u32 bundle_len;
	unsigned int pending_left;
	unsigned int close_count;
	u64 last_closed_tx;
	enum mock_fault_mode fault;
};

static void mock_monitor_hvc(unsigned long a0, unsigned long a1,
			     unsigned long a2, unsigned long a3,
			     struct arm_smccc_res *res, void *ctx)
{
	struct mock_monitor *m = ctx;
	struct aurora_attest_page_hdr *hdr = m->bounce;
	u8 *page_data = (u8 *)m->bounce + AURORA_ATTEST_HDR_LEN;

	memset(res, 0, sizeof(*res));

	switch (a0) {
	case AURORA_ATTEST_SMC_INFO:
		res->a0 = (unsigned long)AURORA_ATTEST_ST_OK;
		res->a1 = m->version;
		res->a2 = m->page_size;
		res->a3 = m->max_bundle;
		return;

	case AURORA_ATTEST_SMC_BEGIN:
		if (m->fault == MOCK_FAULT_BUSY_BEGIN) {
			res->a0 = (unsigned long)AURORA_ATTEST_ST_BUSY;
			return;
		}
		if (a1 != (unsigned long)m->expected_ipa ||
		    le32_to_cpu(hdr->magic) != AURORA_ATTEST_MAGIC ||
		    le16_to_cpu(hdr->version) != AURORA_ATTEST_ABI_VERSION ||
		    le16_to_cpu(hdr->hdr_len) != AURORA_ATTEST_HDR_LEN ||
		    le64_to_cpu(hdr->tx_id) != 0 ||
		    le32_to_cpu(hdr->bundle_len) != 0 ||
		    le32_to_cpu(hdr->chunk_off) != 0 ||
		    le32_to_cpu(hdr->chunk_len) != 0 ||
		    le32_to_cpu(hdr->reserved) != 0) {
			res->a0 = (unsigned long)AURORA_ATTEST_ST_BAD_ARGS;
			return;
		}
		if (m->active_tx) {
			res->a0 = (unsigned long)AURORA_ATTEST_ST_BUSY;
			return;
		}
		memcpy(m->snap_nonce, hdr->nonce, AURORA_ATTEST_NONCE_LEN);
		if (m->fault == MOCK_FAULT_ZERO_TX_ID) {
			res->a0 = (unsigned long)AURORA_ATTEST_ST_OK;
			res->a1 = 0;
			return;
		}
		m->active_tx = ++m->next_tx;
		if (m->fault == MOCK_FAULT_PENDING_TWICE)
			m->pending_left = 2;
		res->a0 = (unsigned long)AURORA_ATTEST_ST_OK;
		res->a1 = (unsigned long)m->active_tx;
		return;

	case AURORA_ATTEST_SMC_READ: {
		u32 off = (u32)a3;
		u32 chunk;

		if (a1 != (unsigned long)m->expected_ipa ||
		    a2 != (unsigned long)m->active_tx || !m->active_tx) {
			res->a0 = (unsigned long)AURORA_ATTEST_ST_UNKNOWN_TX;
			return;
		}
		if (m->pending_left) {
			m->pending_left--;
			res->a0 = (unsigned long)AURORA_ATTEST_ST_PENDING;
			return;
		}
		if (m->fault == MOCK_FAULT_STATE_CHANGED) {
			res->a0 = (unsigned long)AURORA_ATTEST_ST_STATE_CHANGED;
			return;
		}
		if (m->fault == MOCK_FAULT_UNKNOWN_STATUS) {
			res->a0 = (unsigned long)(-99LL);
			return;
		}
		if (off >= m->bundle_len) {
			res->a0 = (unsigned long)AURORA_ATTEST_ST_BAD_ARGS;
			return;
		}
		chunk = min_t(u32, AURORA_ATTEST_CHUNK_MAX, m->bundle_len - off);
		if (m->fault == MOCK_FAULT_SHORT_CHUNK && chunk > 16)
			chunk -= 1;

		memset(m->bounce, 0, AURORA_ATTEST_PAGE_SIZE);
		hdr->magic = cpu_to_le32(m->fault == MOCK_FAULT_BAD_MAGIC ?
					 0x42414421U : AURORA_ATTEST_MAGIC);
		hdr->version = cpu_to_le16(AURORA_ATTEST_ABI_VERSION);
		hdr->hdr_len = cpu_to_le16(AURORA_ATTEST_HDR_LEN);
		hdr->tx_id = cpu_to_le64(m->active_tx);
		{
			u32 blen = m->bundle_len;

			if (m->fault == MOCK_FAULT_TOTAL_MISMATCH_CHUNK2 &&
			    off > 0)
				blen--;
			hdr->bundle_len = cpu_to_le32(blen);
		}
		hdr->chunk_off = cpu_to_le32(off);
		hdr->chunk_len = cpu_to_le32(chunk);
		memcpy(hdr->nonce, m->snap_nonce, AURORA_ATTEST_NONCE_LEN);
		if (m->fault == MOCK_FAULT_BAD_NONCE)
			hdr->nonce[0] ^= 0xff;
		memcpy(page_data, m->bundle + off, chunk);
		if (m->fault == MOCK_FAULT_TRAILING_GARBAGE &&
		    chunk < AURORA_ATTEST_CHUNK_MAX)
			page_data[chunk] = 0xaa;

		res->a0 = (unsigned long)AURORA_ATTEST_ST_OK;
		res->a1 = le32_to_cpu(hdr->bundle_len);
		res->a2 = chunk;
		return;
	}

	case AURORA_ATTEST_SMC_CLOSE:
		m->close_count++;
		m->last_closed_tx = a1;
		if (m->active_tx && a1 == m->active_tx)
			m->active_tx = 0;
		res->a0 = (unsigned long)AURORA_ATTEST_ST_OK;
		return;

	default:
		res->a0 = (unsigned long)AURORA_ATTEST_ST_UNKNOWN_CALL;
		return;
	}
}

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

static void init_mock_adev(struct kunit *test, struct aurora_attest_dev *adev,
			   struct mock_monitor *m, void *bounce)
{
	memset(adev, 0, sizeof(*adev));
	memset(m, 0, sizeof(*m));
	mutex_init(&adev->lock);
	m->bounce = bounce;
	m->expected_ipa = 0x80004000ULL;
	m->version = AURORA_ATTEST_ABI_VERSION;
	m->page_size = AURORA_ATTEST_PAGE_SIZE;
	m->max_bundle = AURORA_ATTEST_BUNDLE_MAX;
	adev->bounce = bounce;
	adev->bounce_ipa = m->expected_ipa;
	adev->poll_delay_us = 0;
	adev->timeout_ms = 1000;
	adev->hvc_fn = mock_monitor_hvc;
	adev->hvc_ctx = m;
}

static void aurora_attest_test_info_and_multichunk_collect(struct kunit *test)
{
	struct aurora_attest_dev adev;
	struct aurora_attest_bundle parsed;
	struct mock_monitor m;
	u8 nonce[AURORA_ATTEST_NONCE_LEN];
	void *bounce;
	u8 *raw;
	u32 raw_len = 0;
	unsigned int i;

	bounce = kunit_kzalloc(test, AURORA_ATTEST_PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bounce);
	init_mock_adev(test, &adev, &m, bounce);

	/* INFO handshake matches proposed v1 bounds (1, 16384, 66132). */
	KUNIT_ASSERT_EQ(test, aurora_attest_query_info(&adev), 0);
	KUNIT_EXPECT_EQ(test, adev.version, 1U);
	KUNIT_EXPECT_EQ(test, adev.page_size, 16384U);
	KUNIT_EXPECT_EQ(test, adev.max_bundle, 66132U);

	/* Public test vector N = 00..1f, multi-chunk bundle spanning 3 READs + PENDING retries. */
	for (i = 0; i < AURORA_ATTEST_NONCE_LEN; i++)
		nonce[i] = (u8)i;
	m.bundle = make_test_bundle(test, 192, 72, 34000, 0, &m.bundle_len);
	m.fault = MOCK_FAULT_PENDING_TWICE;

	raw = kunit_kzalloc(test, AURORA_ATTEST_BUNDLE_MAX, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, raw);

	KUNIT_ASSERT_EQ(test, aurora_attest_collect_raw(&adev, nonce, raw, &raw_len), 0);
	KUNIT_EXPECT_EQ(test, raw_len, m.bundle_len);
	KUNIT_EXPECT_EQ(test, memcmp(raw, m.bundle, m.bundle_len), 0);
	/* Final READ still requires CLOSE, and bounce page is wiped after return. */
	KUNIT_EXPECT_EQ(test, m.close_count, 1U);
	KUNIT_EXPECT_EQ(test, m.active_tx, 0ULL);
	KUNIT_EXPECT_NULL(test, memchr_inv(bounce, 0, AURORA_ATTEST_PAGE_SIZE));

	KUNIT_ASSERT_EQ(test, aurora_attest_parse_bundle(raw, raw_len, &parsed), 0);
	KUNIT_EXPECT_EQ(test, parsed.tpms_len, 192U);
	KUNIT_EXPECT_EQ(test, parsed.sig_len, 72U);
	KUNIT_EXPECT_EQ(test, parsed.device_len, 34000U);
	KUNIT_EXPECT_EQ(test, parsed.tpms[0], 0xa0);
	KUNIT_EXPECT_EQ(test, parsed.sig[0], 0x50);
	KUNIT_EXPECT_EQ(test, parsed.device[0], 0x30);
}

static void aurora_attest_test_info_rejects_bad_negotiation(struct kunit *test)
{
	struct aurora_attest_dev adev;
	struct mock_monitor m;
	void *bounce;

	bounce = kunit_kzalloc(test, AURORA_ATTEST_PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bounce);
	init_mock_adev(test, &adev, &m, bounce);

	m.version = 2;
	KUNIT_EXPECT_EQ(test, aurora_attest_query_info(&adev), -EPROTO);
	m.version = 1;

	m.page_size = 4096;
	KUNIT_EXPECT_EQ(test, aurora_attest_query_info(&adev), -EPROTO);
	m.page_size = 16384;

	m.max_bundle = AURORA_ATTEST_BUNDLE_MAX + 1;
	KUNIT_EXPECT_EQ(test, aurora_attest_query_info(&adev), -EPROTO);
}

static void aurora_attest_test_fail_closed_and_always_close(struct kunit *test)
{
	static const struct {
		enum mock_fault_mode fault;
		int want_err;
		bool expect_close;
		u32 dev_len;
	} cases[] = {
		{ MOCK_FAULT_BUSY_BEGIN, -EBUSY, false, 128 },
		{ MOCK_FAULT_ZERO_TX_ID, -EPROTO, false, 128 },
		{ MOCK_FAULT_STATE_CHANGED, -ERESTART, true, 128 },
		{ MOCK_FAULT_UNKNOWN_STATUS, -EPROTO, true, 128 },
		{ MOCK_FAULT_BAD_MAGIC, -EPROTO, true, 128 },
		{ MOCK_FAULT_BAD_NONCE, -EPROTO, true, 128 },
		{ MOCK_FAULT_TRAILING_GARBAGE, -EPROTO, true, 128 },
		{ MOCK_FAULT_TOTAL_MISMATCH_CHUNK2, -EPROTO, true, 20000 },
		{ MOCK_FAULT_SHORT_CHUNK, -EPROTO, true, 128 },
	};
	struct aurora_attest_dev adev;
	struct mock_monitor m;
	u8 nonce[AURORA_ATTEST_NONCE_LEN] = { 0x42 };
	void *bounce;
	u8 *raw;
	unsigned int i;

	bounce = kunit_kzalloc(test, AURORA_ATTEST_PAGE_SIZE, GFP_KERNEL);
	raw = kunit_kzalloc(test, AURORA_ATTEST_BUNDLE_MAX, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bounce);
	KUNIT_ASSERT_NOT_NULL(test, raw);

	/* All-zero challenge N must be rejected before issuing BEGIN. */
	{
		static const u8 zero_nonce[AURORA_ATTEST_NONCE_LEN];
		u32 zero_len = 0;

		init_mock_adev(test, &adev, &m, bounce);
		KUNIT_ASSERT_EQ(test, aurora_attest_query_info(&adev), 0);
		KUNIT_EXPECT_EQ(test, aurora_attest_collect_raw(&adev, zero_nonce, raw, &zero_len),
				-EINVAL);
		KUNIT_EXPECT_EQ(test, m.close_count, 0U);
		KUNIT_EXPECT_EQ(test, m.active_tx, 0ULL);
	}

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		unsigned int want_close = cases[i].expect_close;
		u32 raw_len = 0;

		init_mock_adev(test, &adev, &m, bounce);
		KUNIT_ASSERT_EQ(test, aurora_attest_query_info(&adev), 0);
		m.bundle = make_test_bundle(test, 64, 64, cases[i].dev_len, 0, &m.bundle_len);
		m.fault = cases[i].fault;

		KUNIT_EXPECT_EQ_MSG(test,
				    aurora_attest_collect_raw(&adev, nonce, raw, &raw_len),
				    cases[i].want_err, "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, m.close_count, want_close,
				    "case %u close_count", i);
		KUNIT_EXPECT_EQ(test, m.active_tx, 0ULL);
		KUNIT_EXPECT_NULL(test, memchr_inv(bounce, 0, AURORA_ATTEST_PAGE_SIZE));
	}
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
		.use_gl2 = true,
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
		.use_gl2 = true,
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
	KUNIT_CASE(aurora_attest_test_info_and_multichunk_collect),
	KUNIT_CASE(aurora_attest_test_info_rejects_bad_negotiation),
	KUNIT_CASE(aurora_attest_test_fail_closed_and_always_close),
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
