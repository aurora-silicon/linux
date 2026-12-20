// SPDX-License-Identifier: GPL-2.0-only
/* Included by dm-inlinecrypt.c */
#include <kunit/test.h>
#include <linux/uuid.h>
#include <uapi/linux/keyctl.h>

static void inlinecrypt_single_unit_test(struct kunit *test)
{
	struct inlinecrypt_ctx ctx = { .sector_bits = SECTOR_SHIFT };

	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 1), 1);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, 0);

	ctx.sector_bits = 12;
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 8), 1);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, 0);
}

static void inlinecrypt_dun_width_test(struct kunit *test)
{
	struct inlinecrypt_ctx ctx = { .sector_bits = 12, .iv_offset = 254 * 8 };

	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 16), 1);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, 255);
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 24), 2);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, 256);
}

static void inlinecrypt_last_sector_test(struct kunit *test)
{
	struct inlinecrypt_ctx ctx = { .sector_bits = SECTOR_SHIFT, .iv_offset = U64_MAX };

	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 0), 0);
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 1), 8);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, U64_MAX);
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 2), 0);

	ctx.sector_bits = 12;
	ctx.iv_offset = U64_MAX - 7;
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 8), 8);
	KUNIT_EXPECT_EQ(test, ctx.max_dun, U64_MAX >> 3);
	KUNIT_EXPECT_EQ(test, inlinecrypt_dun_bytes(&ctx, 16), 0);
}

static void inlinecrypt_feature_count_test(struct kunit *test)
{
	struct inlinecrypt_ctx ctx = {
		.key_type = BLK_CRYPTO_KEY_TYPE_RAW,
		.sector_size = SECTOR_SIZE,
	};
	struct dm_target ti = { .private = &ctx };
	char *args[5] = { "3", "allow_discards", "sector_size:4096",
			  "iv_large_sectors", "keytype:hw-wrapped" };
	char *empty[2] = { "0", "keytype:hw-wrapped" };

	KUNIT_ASSERT_EQ(test, inlinecrypt_ctr_optional(&ti, 1, empty), 0);
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(empty), empty),
			-EINVAL);

	/* The last feature must not be silently dropped. */
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(args), args),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, ti.num_discard_bios, 0);
	KUNIT_EXPECT_EQ(test, ctx.sector_size, SECTOR_SIZE);

	args[0] = "4";
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(args) - 1, args),
			-EINVAL);
	KUNIT_ASSERT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(args), args), 0);
	KUNIT_EXPECT_EQ(test, ctx.key_type, BLK_CRYPTO_KEY_TYPE_HW_WRAPPED);
	KUNIT_EXPECT_EQ(test, ctx.sector_size, 4096);
	KUNIT_EXPECT_EQ(test, ti.num_discard_bios, 1);
}

#ifdef CONFIG_KEYS
static void inlinecrypt_logon_lifetime_test(struct kunit *test)
{
	u8 payload[64], loaded[BLK_CRYPTO_MAX_ANY_KEY_SIZE] = {};
	char desc[sizeof("inlinecrypt:") + UUID_STRING_LEN];
	char arg[sizeof(":64:logon:") + sizeof(desc)];
	char *ref = arg;
	key_ref_t ring, key;
	uuid_t nonce;
	int size;

	memset(payload, 0xa5, sizeof(payload));
	uuid_gen(&nonce);
	snprintf(desc, sizeof(desc), "inlinecrypt:%pUb", &nonce);
	snprintf(arg, sizeof(arg), ":64:logon:%s", desc);
	size = get_key_size(&ref);
	KUNIT_ASSERT_EQ(test, size, sizeof(payload));

	ring = lookup_user_key(KEY_SPEC_THREAD_KEYRING, KEY_LOOKUP_CREATE, KEY_NEED_WRITE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ring);
	key = key_create(ring, "logon", desc, payload, sizeof(payload),
			 KEY_POS_SEARCH, KEY_ALLOC_IN_QUOTA);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, key);
	if (IS_ERR_OR_NULL(key))
		goto put_ring;

	KUNIT_EXPECT_EQ(test, inlinecrypt_get_key(ref, loaded, size - 1), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(loaded, 0, sizeof(loaded)), NULL);
	KUNIT_EXPECT_EQ(test, inlinecrypt_get_key(ref, loaded, size), 0);
	key_revoke(key_ref_to_ptr(key));
	KUNIT_EXPECT_EQ(test, key_unlink(key_ref_to_ptr(ring), key_ref_to_ptr(key)), 0);
	key_ref_put(key);

	/* Existing tables have a copy, while new loads need a live key. */
	KUNIT_EXPECT_MEMEQ(test, loaded, payload, sizeof(payload));
	memzero_explicit(loaded, sizeof(loaded));
	KUNIT_EXPECT_EQ(test, inlinecrypt_get_key(ref, loaded, size), -ENOKEY);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(loaded, 0, sizeof(loaded)), NULL);
put_ring:
	key_ref_put(ring);
}
#endif

static void inlinecrypt_logon_status_test(struct kunit *test)
{
	struct dm_dev dev = { .name = "7:1" };
	struct inlinecrypt_ctx ctx = {
		.dev = &dev,
		.cipher_string = "aes-xts-plain64",
		.key_ref = "logon:test:k",
		.key_size = 64,
		.key_type = BLK_CRYPTO_KEY_TYPE_HW_WRAPPED,
		.sector_size = 4096,
		.start = 8,
	};
	struct dm_target ti = { .private = &ctx };
	char result[256];
	size_t len;

	ctx.key.size = ctx.key_size;
	memset(ctx.key.bytes, 0xa5, ctx.key_size);
	inlinecrypt_status(&ti, STATUSTYPE_TABLE, 0, result, sizeof(result));
	len = str_has_prefix(result, "aes-xts-plain64 :64:logon:test:k 0 7:1 8 ");
	KUNIT_ASSERT_NE(test, len, 0);
	KUNIT_EXPECT_STREQ(test, result + len,
			   "3 keytype:hw-wrapped sector_size:4096 iv_large_sectors");
}

static struct kunit_case inlinecrypt_test_cases[] = {
	KUNIT_CASE(inlinecrypt_single_unit_test),
	KUNIT_CASE(inlinecrypt_dun_width_test),
	KUNIT_CASE(inlinecrypt_last_sector_test),
	KUNIT_CASE(inlinecrypt_feature_count_test),
#ifdef CONFIG_KEYS
	KUNIT_CASE(inlinecrypt_logon_lifetime_test),
#endif
	KUNIT_CASE(inlinecrypt_logon_status_test),
	{}
};

static struct kunit_suite inlinecrypt_test_suite = {
	.name = "dm-inlinecrypt",
	.test_cases = inlinecrypt_test_cases,
};
kunit_test_suite(inlinecrypt_test_suite);
