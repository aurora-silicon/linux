// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for SEP cryptographic shims (crypto_shim.c).
 */

#include <kunit/test.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>

static const u8 sep_test_key32[32] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
	0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
};

static const u8 sep_test_iv16[16] = {
	0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
	0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
};

static const u8 sep_test_iv12[12] = {
	0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
	0xb8, 0xb9, 0xba, 0xbb,
};

static void sep_gcm16_roundtrip_and_aad(struct kunit *test)
{
	static const u8 aad[13] = "sep-test-aad!";
	static const u8 pt[29] = "SEP secret payload 0123456789";
	size_t total = sizeof(aad) + sizeof(pt) + SEP_GCM_TAG_LEN;
	u8 *buf = kunit_kzalloc(test, total, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	memcpy(buf, aad, sizeof(aad));
	memcpy(buf + sizeof(aad), pt, sizeof(pt));

	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				sizeof(aad), buf, total, sizeof(pt)),
			0);
	/* Ciphertext must differ from plaintext. */
	KUNIT_EXPECT_NE(test, memcmp(buf + sizeof(aad), pt, sizeof(pt)), 0);

	KUNIT_ASSERT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				sizeof(aad), buf, total, sizeof(pt)),
			0);
	KUNIT_EXPECT_EQ(test, memcmp(buf + sizeof(aad), pt, sizeof(pt)), 0);
}

static void sep_gcm12_roundtrip_and_aad(struct kunit *test)
{
	static const u8 aad[12] = "sep-aad-1234";
	static const u8 pt[24] = "AES-GCM 12-byte IV data!";
	size_t total = sizeof(aad) + sizeof(pt) + SEP_GCM_TAG_LEN;
	u8 *buf = kunit_kzalloc(test, total, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	memcpy(buf, aad, sizeof(aad));
	memcpy(buf + sizeof(aad), pt, sizeof(pt));

	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), buf, total, sizeof(pt)),
			0);
	KUNIT_EXPECT_NE(test, memcmp(buf + sizeof(aad), pt, sizeof(pt)), 0);

	KUNIT_ASSERT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), buf, total, sizeof(pt)),
			0);
	KUNIT_EXPECT_EQ(test, memcmp(buf + sizeof(aad), pt, sizeof(pt)), 0);
}

static void sep_gcm16_bad_tag_does_not_leak_plaintext(struct kunit *test)
{
	static const u8 aad[12] = "sep-ecies-ad";
	static const u8 pt[32] = "TOP-SECRET-KEY-MATERIAL-01234567";
	size_t total = sizeof(aad) + sizeof(pt) + SEP_GCM_TAG_LEN;
	u8 *buf = kunit_kzalloc(test, total, GFP_KERNEL);
	u8 saved_ct[sizeof(pt)];

	KUNIT_ASSERT_NOT_NULL(test, buf);
	memcpy(buf, aad, sizeof(aad));
	memcpy(buf + sizeof(aad), pt, sizeof(pt));

	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				sizeof(aad), buf, total, sizeof(pt)),
			0);
	memcpy(saved_ct, buf + sizeof(aad), sizeof(pt));

	/* Flip one bit in the authentication tag. */
	buf[total - 1] ^= 0x01;

	KUNIT_EXPECT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				sizeof(aad), buf, total, sizeof(pt)),
			-EBADMSG);
	/* Buffer must remain untouched ciphertext, never decrypted plaintext. */
	KUNIT_EXPECT_NE(test, memcmp(buf + sizeof(aad), pt, sizeof(pt)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(buf + sizeof(aad), saved_ct, sizeof(pt)), 0);
}

static void sep_gcm16_bad_aad_does_not_leak_plaintext(struct kunit *test)
{
	static const u8 aad[12] = "sep-ecies-ad";
	static const u8 pt[32] = "ANOTHER-SECRET-KEY-BLOB-89abcdef";
	size_t total = sizeof(aad) + sizeof(pt) + SEP_GCM_TAG_LEN;
	u8 *buf = kunit_kzalloc(test, total, GFP_KERNEL);
	u8 saved_ct[sizeof(pt)];

	KUNIT_ASSERT_NOT_NULL(test, buf);
	memcpy(buf, aad, sizeof(aad));
	memcpy(buf + sizeof(aad), pt, sizeof(pt));

	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				sizeof(aad), buf, total, sizeof(pt)),
			0);
	memcpy(saved_ct, buf + sizeof(aad), sizeof(pt));

	/* Tamper with AAD while leaving ciphertext and tag intact. */
	buf[0] ^= 0x80;

	KUNIT_EXPECT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				sizeof(aad), buf, total, sizeof(pt)),
			-EBADMSG);
	KUNIT_EXPECT_NE(test, memcmp(buf + sizeof(aad), pt, sizeof(pt)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(buf + sizeof(aad), saved_ct, sizeof(pt)), 0);
}

static void sep_gcm12_rejects_u32_length_truncation(struct kunit *test)
{
	u8 *buf = kunit_kzalloc(test, 64, GFP_KERNEL);
	size_t huge = (size_t)1 << 32;

	KUNIT_ASSERT_NOT_NULL(test, buf);

	/* 4 GiB AAD silently truncates to 0 in aead_request_set_ad() if unchecked. */
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				huge, buf, huge + 32, 0),
			-EINVAL);

	/* 4 GiB payload silently truncates to 0 in aead_request_set_crypt(). */
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				16, buf, huge + 64, huge),
			-EINVAL);
}

static void sep_hmac_rejects_u32_length_truncation(struct kunit *test)
{
	u8 out[32] = { };
	size_t huge = (size_t)1 << 32;

	/* 4 GiB keylen truncates to 0 in crypto_shash_setkey() if unchecked. */
	KUNIT_EXPECT_EQ(test,
			sep_hmac_sha256(sep_test_key32, huge,
					sep_test_iv16, sizeof(sep_test_iv16),
					out),
			-EINVAL);

	/* 4 GiB datalen truncates to 0 in crypto_shash_digest() if unchecked. */
	KUNIT_EXPECT_EQ(test,
			sep_hmac_sha256(sep_test_key32, sizeof(sep_test_key32),
					sep_test_iv16, huge, out),
			-EINVAL);
}

static void sep_gcm_rejects_size_t_overflow_and_limits(struct kunit *test)
{
	u8 *buf = kunit_kzalloc(test, 64, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);

	/*
	 * Previously bypassed `aadlen + datalen + 16 < aadlen`:
	 * 0 + (SIZE_MAX - 15) + 16 wraps to 0; 16 + SIZE_MAX + 16 wraps to 31.
	 */
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				0, buf, 64, SIZE_MAX - SEP_GCM_TAG_LEN + 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				16, buf, 64, SIZE_MAX),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				16, buf, 64, SIZE_MAX),
			-EINVAL);

	/* Exceeds NIST SP 800-38D 32-bit counter / 64-bit bit-length limits. */
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				0, buf, SIZE_MAX, SEP_GCM16_MAX_DATA + 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				SEP_GCM16_MAX_AAD + 1, buf, SIZE_MAX, 0),
			-EINVAL);

	/* NULL pointers must be rejected cleanly. */
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, NULL, 32, sep_test_iv16, 16, 0, buf, 64, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, sep_test_key32, 32, NULL, 16, 0, buf, 64, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			sep_gcm(1, sep_test_key32, 32, sep_test_iv16, 16, 0,
				NULL, 64, 0),
			-EINVAL);
}

static void sep_test_vfree_action(void *data)
{
	vfree(data);
}

static void sep_gcm12_vmalloc_multipage_roundtrip(struct kunit *test)
{
	static const u8 aad[13] = "sep-vmalloc!!";
	size_t pt_len = PAGE_SIZE + 123;
	size_t off = 37;
	size_t total = sizeof(aad) + pt_len + SEP_GCM_TAG_LEN;
	size_t alloc_len = off + total + 64;
	u8 *raw, *buf, *orig_pt, *saved_ct;
	size_t i;

	raw = vmalloc(alloc_len);
	KUNIT_ASSERT_NOT_NULL(test, raw);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sep_test_vfree_action,
						  raw),
			0);
	orig_pt = vmalloc(pt_len);
	KUNIT_ASSERT_NOT_NULL(test, orig_pt);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sep_test_vfree_action,
						  orig_pt),
			0);
	saved_ct = vmalloc(pt_len);
	KUNIT_ASSERT_NOT_NULL(test, saved_ct);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sep_test_vfree_action,
						  saved_ct),
			0);

	buf = raw + off;
	for (i = 0; i < pt_len; i++)
		orig_pt[i] = (u8)((i * 31 + 7) & 0xff);
	memcpy(buf, aad, sizeof(aad));
	memcpy(buf + sizeof(aad), orig_pt, pt_len);
	memset(buf + sizeof(aad) + pt_len, 0, SEP_GCM_TAG_LEN);

	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), buf, total, pt_len),
			0);
	KUNIT_EXPECT_NE(test, memcmp(buf + sizeof(aad), orig_pt, pt_len), 0);
	memcpy(saved_ct, buf + sizeof(aad), pt_len);

	/* Flip a tag bit: decrypt must fail with -EBADMSG without leaking plaintext. */
	buf[total - 1] ^= 0x01;
	KUNIT_EXPECT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), buf, total, pt_len),
			-EBADMSG);
	KUNIT_EXPECT_EQ(test, memcmp(buf + sizeof(aad), saved_ct, pt_len), 0);
	buf[total - 1] ^= 0x01;

	/* Valid decrypt across multiple vmalloc pages must recover exact plaintext. */
	KUNIT_ASSERT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), buf, total, pt_len),
			0);
	KUNIT_EXPECT_EQ(test, memcmp(buf + sizeof(aad), orig_pt, pt_len), 0);
}

static void sep_gcm12_stack_buf_roundtrip(struct kunit *test)
{
	static const u8 aad[12] = "sep-stack-ad";
	static const u8 pt[32] = "STACK-VMAP-SECRET-PAYLOAD-012345";
	u8 stack_buf[sizeof(aad) + sizeof(pt) + SEP_GCM_TAG_LEN];

	memcpy(stack_buf, aad, sizeof(aad));
	memcpy(stack_buf + sizeof(aad), pt, sizeof(pt));
	memset(stack_buf + sizeof(aad) + sizeof(pt), 0, SEP_GCM_TAG_LEN);

	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), stack_buf, sizeof(stack_buf),
				sizeof(pt)),
			0);
	KUNIT_EXPECT_NE(test, memcmp(stack_buf + sizeof(aad), pt, sizeof(pt)), 0);

	KUNIT_ASSERT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), stack_buf, sizeof(stack_buf),
				sizeof(pt)),
			0);
	KUNIT_EXPECT_EQ(test, memcmp(stack_buf + sizeof(aad), pt, sizeof(pt)), 0);
}

static u8 sep_test_static_buf[12 + 32 + SEP_GCM_TAG_LEN];

static void sep_gcm12_static_buf_roundtrip(struct kunit *test)
{
	static const u8 aad[12] = "sep-static!!";
	static const u8 pt[32] = "STATIC-BSS-NONLINEAR-BUFFER-6789";
	u8 saved_ct[sizeof(pt)];

	memcpy(sep_test_static_buf, aad, sizeof(aad));
	memcpy(sep_test_static_buf + sizeof(aad), pt, sizeof(pt));
	memset(sep_test_static_buf + sizeof(aad) + sizeof(pt), 0,
	       SEP_GCM_TAG_LEN);

	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), sep_test_static_buf,
				sizeof(sep_test_static_buf), sizeof(pt)),
			0);
	KUNIT_EXPECT_NE(test,
			memcmp(sep_test_static_buf + sizeof(aad), pt,
			       sizeof(pt)),
			0);
	memcpy(saved_ct, sep_test_static_buf + sizeof(aad), sizeof(pt));

	/* Tampered tag must fail and leave static buffer ciphertext untouched. */
	sep_test_static_buf[sizeof(sep_test_static_buf) - 1] ^= 0x80;
	KUNIT_EXPECT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), sep_test_static_buf,
				sizeof(sep_test_static_buf), sizeof(pt)),
			-EBADMSG);
	KUNIT_EXPECT_EQ(test,
			memcmp(sep_test_static_buf + sizeof(aad), saved_ct,
			       sizeof(pt)),
			0);
	sep_test_static_buf[sizeof(sep_test_static_buf) - 1] ^= 0x80;

	KUNIT_ASSERT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), sep_test_static_buf,
				sizeof(sep_test_static_buf), sizeof(pt)),
			0);
	KUNIT_EXPECT_EQ(test,
			memcmp(sep_test_static_buf + sizeof(aad), pt,
			       sizeof(pt)),
			0);
}

static void sep_gcm12_bad_tag_does_not_leak_plaintext(struct kunit *test)
{
	static const u8 aad[12] = "sep-gcm12-ad";
	static const u8 pt[32] = "GCM12-SECRET-KEY-MATERIAL-012345";
	size_t total = sizeof(aad) + sizeof(pt) + SEP_GCM_TAG_LEN;
	u8 *buf = kunit_kzalloc(test, total, GFP_KERNEL);
	u8 saved_ct[sizeof(pt)];

	KUNIT_ASSERT_NOT_NULL(test, buf);
	memcpy(buf, aad, sizeof(aad));
	memcpy(buf + sizeof(aad), pt, sizeof(pt));

	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), buf, total, sizeof(pt)),
			0);
	memcpy(saved_ct, buf + sizeof(aad), sizeof(pt));

	/* Flip one bit in the tag: decrypt must fail without writing plaintext. */
	buf[total - 1] ^= 0x01;
	KUNIT_EXPECT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv12, sizeof(sep_test_iv12),
				sizeof(aad), buf, total, sizeof(pt)),
			-EBADMSG);
	KUNIT_EXPECT_NE(test, memcmp(buf + sizeof(aad), pt, sizeof(pt)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(buf + sizeof(aad), saved_ct, sizeof(pt)), 0);
}

static void sep_gf_mult_vectors_and_edge_cases(struct kunit *test)
{
	static const u8 zero[16] = { 0 };
	static const u8 one[16] = { 0x80 };
	static const u8 x1[16] = { 0x40 };
	static const u8 x127[16] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
	};
	static const u8 poly_r[16] = { 0xe1 };
	static const u8 a[16] = {
		0x66, 0xe9, 0x4b, 0xd4, 0xef, 0x8a, 0x2c, 0x3b,
		0x88, 0x4c, 0xfa, 0x59, 0xca, 0x34, 0x2b, 0x2e,
	};
	static const u8 b[16] = {
		0x03, 0x88, 0xda, 0xce, 0x60, 0xb6, 0xa3, 0x92,
		0xf3, 0x28, 0xc2, 0xb9, 0x71, 0xb2, 0xfe, 0x78,
	};
	static const u8 expected_ab[16] = {
		0x5e, 0x2e, 0xc7, 0x46, 0x91, 0x70, 0x62, 0x88,
		0x2c, 0x85, 0xb0, 0x68, 0x53, 0x53, 0xde, 0xb7,
	};
	u8 out[16], rev[16];

	/* Identity (1 = 0x80||0^120) and zero element. */
	sep_gf_mult(a, one, out);
	KUNIT_EXPECT_MEMEQ(test, out, a, sizeof(out));
	sep_gf_mult(one, a, out);
	KUNIT_EXPECT_MEMEQ(test, out, a, sizeof(out));
	sep_gf_mult(zero, a, out);
	KUNIT_EXPECT_MEMEQ(test, out, zero, sizeof(out));
	sep_gf_mult(a, zero, out);
	KUNIT_EXPECT_MEMEQ(test, out, zero, sizeof(out));

	/* Polynomial reduction: x^127 * x = R = 0xe1||0^120. */
	sep_gf_mult(x127, x1, out);
	KUNIT_EXPECT_MEMEQ(test, out, poly_r, sizeof(out));
	sep_gf_mult(x1, x127, out);
	KUNIT_EXPECT_MEMEQ(test, out, poly_r, sizeof(out));

	/* Full product, commutativity, and in-place aliasing. */
	sep_gf_mult(a, b, out);
	KUNIT_EXPECT_MEMEQ(test, out, expected_ab, sizeof(out));
	sep_gf_mult(b, a, rev);
	KUNIT_EXPECT_MEMEQ(test, rev, expected_ab, sizeof(rev));
	memcpy(out, a, sizeof(out));
	sep_gf_mult(out, b, out);
	KUNIT_EXPECT_MEMEQ(test, out, expected_ab, sizeof(out));
}

static void sep_gcm16_kat_vectors(struct kunit *test)
{
	/* AES-128-GCM, 16-byte IV, empty AAD and empty plaintext. */
	static const u8 k128[16] = {
		0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
		0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08,
	};
	static const u8 iv1[16] = {
		0x93, 0x13, 0x22, 0x5d, 0xf8, 0x84, 0x06, 0xe5,
		0x55, 0x90, 0x9c, 0x5a, 0xff, 0x52, 0x69, 0xaa,
	};
	static const u8 v1_tag[16] = {
		0x13, 0xfa, 0xe3, 0xfc, 0xfa, 0x10, 0x7a, 0xd4,
		0xff, 0x98, 0x66, 0x13, 0x4e, 0x04, 0x1e, 0x0b,
	};

	/* AES-128-GCM, 16-byte IV, partial-block AAD (13 B) + payload (29 B). */
	static const u8 v2_aad[13] = {
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xfe, 0xed, 0xfa, 0xce, 0xde,
	};
	static const u8 v2_pt[29] = {
		0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
		0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
		0x86, 0xa7, 0xa9, 0x53, 0x15, 0x34, 0xf7, 0xda,
		0x2e, 0x4c, 0x30, 0x3d, 0x8a,
	};
	static const u8 v2_ct[29] = {
		0x47, 0xf4, 0xdd, 0x68, 0x9a, 0xbd, 0xbe, 0xe5,
		0x00, 0xad, 0x1a, 0xe9, 0x4a, 0x43, 0x27, 0xc5,
		0x37, 0x16, 0xe3, 0x2c, 0x8c, 0x6c, 0xc9, 0x92,
		0xa5, 0xbd, 0xc9, 0x2f, 0xb6,
	};
	static const u8 v2_tag[16] = {
		0xf4, 0xf2, 0x7f, 0xcf, 0x1f, 0xec, 0xde, 0x80,
		0x0c, 0xa7, 0x71, 0x31, 0x40, 0x64, 0x89, 0xc0,
	};

	/* AES-256-GCM, 16-byte IV, multi-block AAD (20 B) + payload (60 B). */
	static const u8 v3_aad[20] = {
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xab, 0xad, 0xda, 0xd2,
	};
	static const u8 v3_pt[60] = {
		0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
		0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
		0x86, 0xa7, 0xa9, 0x53, 0x15, 0x34, 0xf7, 0xda,
		0x2e, 0x4c, 0x30, 0x3d, 0x8a, 0x31, 0x8a, 0x72,
		0x1c, 0x3c, 0x0c, 0x95, 0x95, 0x68, 0x09, 0x53,
		0x2f, 0xcf, 0x0e, 0x24, 0x49, 0xa6, 0xb5, 0x25,
		0xb1, 0x6a, 0xed, 0xf5, 0xaa, 0x0d, 0xe6, 0x57,
		0xba, 0x63, 0x7b, 0x39,
	};
	static const u8 v3_ct[60] = {
		0xf3, 0x92, 0x11, 0x99, 0xe0, 0x49, 0xcb, 0x93,
		0x66, 0xc7, 0x16, 0x74, 0x42, 0xe1, 0xab, 0x0a,
		0x04, 0xe2, 0xea, 0x2a, 0x6b, 0x00, 0xa6, 0x76,
		0xd3, 0x5e, 0x5a, 0x8b, 0x93, 0x04, 0xac, 0xf5,
		0x10, 0xad, 0xea, 0xf6, 0x00, 0xbb, 0xb6, 0xee,
		0xc1, 0xc6, 0x3e, 0x86, 0x51, 0xe4, 0x02, 0xd5,
		0xab, 0x50, 0x4a, 0x97, 0x7e, 0x08, 0x4b, 0x76,
		0x5c, 0x5a, 0x05, 0x5d,
	};
	static const u8 v3_tag[16] = {
		0x34, 0x29, 0xcc, 0x24, 0xc4, 0x92, 0x38, 0x32,
		0x6e, 0x19, 0xda, 0x2b, 0x0e, 0x43, 0x67, 0xd4,
	};
	u8 buf1[SEP_GCM_TAG_LEN] = { 0 };
	u8 buf2[sizeof(v2_aad) + sizeof(v2_pt) + SEP_GCM_TAG_LEN];
	u8 buf3[sizeof(v3_aad) + sizeof(v3_pt) + SEP_GCM_TAG_LEN];

	/* Vector 1: empty AAD & empty plaintext. */
	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, k128, sizeof(k128), iv1, sizeof(iv1),
				0, buf1, sizeof(buf1), 0),
			0);
	KUNIT_EXPECT_MEMEQ(test, buf1, v1_tag, sizeof(v1_tag));
	KUNIT_ASSERT_EQ(test,
			sep_gcm(0, k128, sizeof(k128), iv1, sizeof(iv1),
				0, buf1, sizeof(buf1), 0),
			0);

	/* Vector 2: partial-block AAD + partial-block plaintext (AES-128). */
	memcpy(buf2, v2_aad, sizeof(v2_aad));
	memcpy(buf2 + sizeof(v2_aad), v2_pt, sizeof(v2_pt));
	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, k128, sizeof(k128), iv1, sizeof(iv1),
				sizeof(v2_aad), buf2, sizeof(buf2),
				sizeof(v2_pt)),
			0);
	KUNIT_EXPECT_MEMEQ(test, buf2 + sizeof(v2_aad), v2_ct, sizeof(v2_ct));
	KUNIT_EXPECT_MEMEQ(test, buf2 + sizeof(v2_aad) + sizeof(v2_pt), v2_tag,
			   sizeof(v2_tag));
	KUNIT_ASSERT_EQ(test,
			sep_gcm(0, k128, sizeof(k128), iv1, sizeof(iv1),
				sizeof(v2_aad), buf2, sizeof(buf2),
				sizeof(v2_pt)),
			0);
	KUNIT_EXPECT_MEMEQ(test, buf2 + sizeof(v2_aad), v2_pt, sizeof(v2_pt));

	/* Vector 3: multi-block AAD + multi-block plaintext (AES-256). */
	memcpy(buf3, v3_aad, sizeof(v3_aad));
	memcpy(buf3 + sizeof(v3_aad), v3_pt, sizeof(v3_pt));
	KUNIT_ASSERT_EQ(test,
			sep_gcm(1, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				sizeof(v3_aad), buf3, sizeof(buf3),
				sizeof(v3_pt)),
			0);
	KUNIT_EXPECT_MEMEQ(test, buf3 + sizeof(v3_aad), v3_ct, sizeof(v3_ct));
	KUNIT_EXPECT_MEMEQ(test, buf3 + sizeof(v3_aad) + sizeof(v3_pt), v3_tag,
			   sizeof(v3_tag));
	KUNIT_ASSERT_EQ(test,
			sep_gcm(0, sep_test_key32, sizeof(sep_test_key32),
				sep_test_iv16, sizeof(sep_test_iv16),
				sizeof(v3_aad), buf3, sizeof(buf3),
				sizeof(v3_pt)),
			0);
	KUNIT_EXPECT_MEMEQ(test, buf3 + sizeof(v3_aad), v3_pt, sizeof(v3_pt));
}

static struct kunit_case sep_crypto_shim_test_cases[] = {
	KUNIT_CASE(sep_gcm16_roundtrip_and_aad),
	KUNIT_CASE(sep_gcm12_roundtrip_and_aad),
	KUNIT_CASE(sep_gcm16_bad_tag_does_not_leak_plaintext),
	KUNIT_CASE(sep_gcm16_bad_aad_does_not_leak_plaintext),
	KUNIT_CASE(sep_gcm12_bad_tag_does_not_leak_plaintext),
	KUNIT_CASE(sep_gcm12_rejects_u32_length_truncation),
	KUNIT_CASE(sep_hmac_rejects_u32_length_truncation),
	KUNIT_CASE(sep_gcm_rejects_size_t_overflow_and_limits),
	KUNIT_CASE(sep_gcm12_vmalloc_multipage_roundtrip),
	KUNIT_CASE(sep_gcm12_stack_buf_roundtrip),
	KUNIT_CASE(sep_gcm12_static_buf_roundtrip),
	KUNIT_CASE(sep_gf_mult_vectors_and_edge_cases),
	KUNIT_CASE(sep_gcm16_kat_vectors),
	{}
};

static struct kunit_suite sep_crypto_shim_test_suite = {
	.name = "apple_sep_crypto_shim",
	.test_cases = sep_crypto_shim_test_cases,
};

kunit_test_suite(sep_crypto_shim_test_suite);
