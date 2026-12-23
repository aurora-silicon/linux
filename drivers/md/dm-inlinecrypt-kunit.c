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

static void inlinecrypt_conflicting_options_test(struct kunit *test)
{
	static const struct {
		char *first;
		char *second;
		int expected;
	} cases[] = {
		{ "keytype:hw-wrapped", "keytype:raw", -EINVAL },
		{ "keytype:raw", "keytype:hw-wrapped", -EINVAL },
		{ "sector_size:4096", "sector_size:512", -EINVAL },
		{ "sector_size:512", "sector_size:4096", -EINVAL },
		{ "keytype:hw-wrapped", "keytype:hw-wrapped", 0 },
		{ "sector_size:4096", "sector_size:4096", 0 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct inlinecrypt_ctx ctx = {
			.key_type = BLK_CRYPTO_KEY_TYPE_RAW,
			.sector_size = SECTOR_SIZE,
		};
		struct dm_target ti = { .private = &ctx };
		char *args[4] = { "3", cases[i].first, cases[i].second, "iv_large_sectors" };
		int ret = inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(args), args);

		KUNIT_EXPECT_EQ_MSG(test, ret, cases[i].expected, "%s %s",
				    cases[i].first, cases[i].second);
	}
}

static void inlinecrypt_numeric_options_test(struct kunit *test)
{
	struct inlinecrypt_ctx ctx = { .sector_size = SECTOR_SIZE };
	struct dm_target ti = { .private = &ctx };
	char *count[2] = { "4294967297", "keytype:raw" };
	char *size[2] = { "1", "sector_size:4294967808" };
	u64 v64 = 42;
	u32 v32 = 42;

	/* Truncation to 32 bits would turn these into 1 and 512. */
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(count), count),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(size), size),
			-EINVAL);
	count[0] = "+1";
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(count), count),
			-EINVAL);
	count[0] = "1x";
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(count), count),
			-EINVAL);
	size[1] = "sector_size:512x";
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(size), size),
			-EINVAL);
	size[1] = "sector_size:+512";
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(size), size),
			-EINVAL);
	size[0] = "0001";
	size[1] = "sector_size:000512";
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr_optional(&ti, ARRAY_SIZE(size), size), 0);
	KUNIT_EXPECT_EQ(test, ctx.sector_size, SECTOR_SIZE);

	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u64("18446744073709551615", &v64), 0);
	KUNIT_EXPECT_EQ(test, v64, U64_MAX);
	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u64("18446744073709551616", &v64),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, v64, U64_MAX);
	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u64("0000", &v64), 0);
	KUNIT_EXPECT_EQ(test, v64, 0);
	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u64("7x", &v64), -EINVAL);
	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u64("+0", &v64), -EINVAL);
	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u64("-1", &v64), -EINVAL);
	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u64("0\n", &v64), -EINVAL);
	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u64("", &v64), -EINVAL);

	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u32("4294967295", &v32), 0);
	KUNIT_EXPECT_EQ(test, v32, U32_MAX);
	KUNIT_EXPECT_EQ(test, inlinecrypt_parse_u32("4294967296", &v32), -EINVAL);
	KUNIT_EXPECT_EQ(test, v32, U32_MAX);
}

#ifdef CONFIG_KEYS
static void inlinecrypt_key_length_test(struct kunit *test)
{
	char overflow[] = ":4294967360:logon:test:key";
	char int_overflow[] = ":2147483648:logon:test:key";
	char signed_val[] = ":+64:logon:test:key";
	char trailing[] = ":64x:logon:test:key";
	char empty[] = "::logon:test:key";
	char valid[] = ":064:logon:test:key";
	char *ref = overflow;

	KUNIT_EXPECT_EQ(test, get_key_size(&ref), -EINVAL);
	KUNIT_EXPECT_STREQ(test, overflow, ":4294967360:logon:test:key");
	ref = int_overflow;
	KUNIT_EXPECT_EQ(test, get_key_size(&ref), -EINVAL);
	KUNIT_EXPECT_STREQ(test, int_overflow, ":2147483648:logon:test:key");
	ref = signed_val;
	KUNIT_EXPECT_EQ(test, get_key_size(&ref), -EINVAL);
	ref = trailing;
	KUNIT_EXPECT_EQ(test, get_key_size(&ref), -EINVAL);
	ref = empty;
	KUNIT_EXPECT_EQ(test, get_key_size(&ref), -EINVAL);
	ref = valid;
	KUNIT_EXPECT_EQ(test, get_key_size(&ref), 64);
	KUNIT_EXPECT_STREQ(test, ref, ":logon:test:key");
	KUNIT_EXPECT_STREQ(test, valid, ":064:logon:test:key");
}

static void inlinecrypt_logon_lifetime_test(struct kunit *test)
{
	u8 payload[64], loaded[BLK_CRYPTO_MAX_ANY_KEY_SIZE] = {};
	u8 replacement[64], reloaded[BLK_CRYPTO_MAX_ANY_KEY_SIZE] = {};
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
			 KEY_POS_SEARCH | KEY_POS_WRITE, KEY_ALLOC_IN_QUOTA);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, key);
	if (IS_ERR_OR_NULL(key))
		goto put_ring;

	KUNIT_EXPECT_EQ(test, inlinecrypt_get_key(ref, loaded, size - 1), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(loaded, 0, sizeof(loaded)), NULL);
	KUNIT_EXPECT_EQ(test, inlinecrypt_get_key(ref, loaded, size), 0);

	/* Updating a logon key affects future loads of the same reference. */
	memset(replacement, 0x5a, sizeof(replacement));
	KUNIT_EXPECT_EQ(test, key_update(key, replacement, size - 1), 0);
	KUNIT_EXPECT_EQ(test, inlinecrypt_get_key(ref, reloaded, size), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(reloaded, 0, sizeof(reloaded)), NULL);
	KUNIT_EXPECT_EQ(test, key_update(key, replacement, size), 0);
	KUNIT_EXPECT_EQ(test, inlinecrypt_get_key(ref, reloaded, size), 0);

	key_revoke(key_ref_to_ptr(key));
	KUNIT_EXPECT_EQ(test, key_unlink(key_ref_to_ptr(ring), key_ref_to_ptr(key)), 0);
	key_ref_put(key);

	/* Existing tables have a copy, while new loads need a live key. */
	KUNIT_EXPECT_MEMEQ(test, loaded, payload, sizeof(payload));
	KUNIT_EXPECT_MEMEQ(test, reloaded, replacement, sizeof(replacement));
	memzero_explicit(reloaded, sizeof(reloaded));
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

static void inlinecrypt_failed_load_test(struct kunit *test)
{
	struct dm_target ti = {};
	char hex[2 * 64 + 1] = {};
	char malformed[] = "aabbccxx";
	char ref[] = ":64:logon:";
	char *args[5] = { "aes-xts-plain64", hex, "invalid", "unused", "0" };

	/* A decoded key must be discarded if a later argument fails. */
	memset(hex, 'a', sizeof(hex) - 1);
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr(&ti, ARRAY_SIZE(args), args), -EINVAL);
	KUNIT_EXPECT_STREQ(test, ti.error, "Invalid iv_offset sector");
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(hex, 0, sizeof(hex)), NULL);
	KUNIT_EXPECT_NULL(test, ti.private);

	memset(hex, 'a', sizeof(hex) - 1);
	args[2] = "18446744073709551616";
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr(&ti, ARRAY_SIZE(args), args), -EINVAL);
	KUNIT_EXPECT_STREQ(test, ti.error, "Invalid iv_offset sector");
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(hex, 0, sizeof(hex)), NULL);
	KUNIT_EXPECT_NULL(test, ti.private);
	args[2] = "invalid";

	args[1] = malformed;
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr(&ti, ARRAY_SIZE(args), args), -EINVAL);
	KUNIT_EXPECT_STREQ(test, ti.error, "Malformed key string");
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(malformed, 0, sizeof(malformed)), NULL);
	KUNIT_EXPECT_NULL(test, ti.private);

	/* get_key_size() can advance past the length prefix. */
	args[1] = ref;
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr(&ti, ARRAY_SIZE(args), args), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(ref, 0, sizeof(ref)), NULL);
	KUNIT_EXPECT_NULL(test, ti.private);
}

static void inlinecrypt_short_table_test(struct kunit *test)
{
	struct dm_target ti = {};
	char hex[] = "aabbccdd";
	char *args[2] = { "aes-xts-plain64", hex };

	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr(&ti, 0, NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, inlinecrypt_ctr(&ti, ARRAY_SIZE(args), args), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(hex, 0, sizeof(hex)), NULL);
}

static void inlinecrypt_hibernation_test(struct kunit *test)
{
	struct inlinecrypt_wrapped_keys keys = {};

	spin_lock_init(&keys.lock);

	/* A table with a wrapped key rules hibernation out, and still can be joined. */
	KUNIT_EXPECT_TRUE(test, inlinecrypt_hold_wrapped(&keys));
	KUNIT_EXPECT_EQ(test, inlinecrypt_pm_notify(&keys.nb, PM_HIBERNATION_PREPARE, NULL),
			notifier_from_errno(-EBUSY));
	KUNIT_EXPECT_TRUE(test, inlinecrypt_hold_wrapped(&keys));
	inlinecrypt_release_wrapped(&keys);
	KUNIT_EXPECT_EQ(test, inlinecrypt_pm_notify(&keys.nb, PM_HIBERNATION_PREPARE, NULL),
			notifier_from_errno(-EBUSY));

	/* Without one it goes on, and none comes until it is over. */
	inlinecrypt_release_wrapped(&keys);
	KUNIT_EXPECT_EQ(test, inlinecrypt_pm_notify(&keys.nb, PM_HIBERNATION_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, inlinecrypt_hold_wrapped(&keys));
	KUNIT_EXPECT_EQ(test, inlinecrypt_pm_notify(&keys.nb, PM_POST_HIBERNATION, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_TRUE(test, inlinecrypt_hold_wrapped(&keys));

	/* Suspend keeps the hardware's keys as far as this target is concerned. */
	KUNIT_EXPECT_EQ(test, inlinecrypt_pm_notify(&keys.nb, PM_SUSPEND_PREPARE, NULL),
			NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, keys.count, 1);
}

static struct kunit_case inlinecrypt_test_cases[] = {
	KUNIT_CASE(inlinecrypt_failed_load_test),
	KUNIT_CASE(inlinecrypt_short_table_test),
	KUNIT_CASE(inlinecrypt_single_unit_test),
	KUNIT_CASE(inlinecrypt_dun_width_test),
	KUNIT_CASE(inlinecrypt_last_sector_test),
	KUNIT_CASE(inlinecrypt_feature_count_test),
	KUNIT_CASE(inlinecrypt_conflicting_options_test),
	KUNIT_CASE(inlinecrypt_numeric_options_test),
#ifdef CONFIG_KEYS
	KUNIT_CASE(inlinecrypt_key_length_test),
	KUNIT_CASE(inlinecrypt_logon_lifetime_test),
#endif
	KUNIT_CASE(inlinecrypt_logon_status_test),
	KUNIT_CASE(inlinecrypt_hibernation_test),
	{}
};

static struct kunit_suite inlinecrypt_test_suite = {
	.name = "dm-inlinecrypt",
	.test_cases = inlinecrypt_test_cases,
};
kunit_test_suite(inlinecrypt_test_suite);
