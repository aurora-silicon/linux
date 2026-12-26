// SPDX-License-Identifier: GPL-2.0-only
/* A pretend enclave and made-up keys only. No SEP operation or disk access. */
#include <kunit/test.h>
#include <linux/apple-sep-fv.h>
#include <linux/cred.h>
#include <linux/key-type.h>
#include <linux/slab.h>
#include <keys/user-type.h>

#include "ans_volume.h"
#include "shim.h"

#define FAKE_KEK_LEN	300
#define FAKE_VEK_LEN	346

/*
 * The pretend enclave remembers one pair and opens it for the secret it was
 * made with. The calls it gets are counted, to see what never reaches it.
 */
struct fake_sep {
	u8 secret[APPLE_SEP_ANS_SECRET_SIZE];
	u8 kek[FAKE_KEK_LEN];
	u8 vek[FAKE_VEK_LEN];
	struct apple_sep_fv_key answer;
	int create_error;
	int unwrap_error;
	unsigned int creates;
	unsigned int unwraps;
};

static int fake_new_sealed_volume_key(void *context, const u8 binding[16],
				      const u8 *secret, size_t secret_len,
				      u8 *kek, size_t *kek_len, u8 *vek,
				      size_t *vek_len)
{
	struct fake_sep *sep = context;

	sep->creates++;
	if (secret_len != sizeof(sep->secret) || !memchr_inv(binding, 0, 16))
		return -EINVAL;
	/* Even a failed call may have written something. */
	memset(kek, 0xee, FAKE_KEK_LEN);
	if (sep->create_error)
		return sep->create_error;
	memcpy(sep->secret, secret, secret_len);
	get_random_bytes(sep->kek, sizeof(sep->kek));
	get_random_bytes(sep->vek, sizeof(sep->vek));
	memcpy(kek, sep->kek, sizeof(sep->kek));
	memcpy(vek, sep->vek, sizeof(sep->vek));
	*kek_len = sizeof(sep->kek);
	*vek_len = sizeof(sep->vek);
	return 0;
}

static int fake_unwrap_volume_key(void *context, const u8 *secret,
				  size_t secret_len, const u8 *kek,
				  size_t kek_len, const u8 *vek,
				  size_t vek_len, struct apple_sep_fv_key *key)
{
	struct fake_sep *sep = context;

	sep->unwraps++;
	if (sep->unwrap_error)
		return sep->unwrap_error;
	if (secret_len != sizeof(sep->secret) ||
	    memcmp(secret, sep->secret, secret_len) ||
	    kek_len != sizeof(sep->kek) || memcmp(kek, sep->kek, kek_len) ||
	    vek_len != sizeof(sep->vek) || memcmp(vek, sep->vek, vek_len))
		return -EACCES;
	*key = sep->answer;
	return 0;
}

/* The other operations must never be used. */
static int fake_unwrap_media_key(void *context, const u8 *wrapped, size_t len,
				 u32 class, struct apple_sep_fv_key *key)
{
	return -EOPNOTSUPP;
}

static int fake_load_class_keys(void *context, const u8 uuid[16],
				const u8 *secret, size_t secret_len,
				const u8 *kek, size_t kek_len, const u8 *vek,
				size_t vek_len)
{
	return -EOPNOTSUPP;
}

static int fake_unload_class_keys(void *context, const u8 uuid[16],
				  const u8 *vek, size_t vek_len)
{
	return -EOPNOTSUPP;
}

static int fake_unwrap_file_key(void *context, const u8 uuid[16], u32 class,
				const u8 *ekwk, size_t ekwk_len, const u8 *ek,
				size_t ek_len, struct apple_sep_fv_key *key)
{
	return -EOPNOTSUPP;
}

static int fake_new_file_key(void *context, const u8 uuid[16], u32 class,
			     u64 crypto_id, u16 revision,
			     struct apple_sep_fv_new_file_key *key)
{
	return -EOPNOTSUPP;
}

static int fake_new_volume_key(void *context, const u8 uuid[16], u8 *record,
			       size_t *len)
{
	return -EOPNOTSUPP;
}

static int fake_retire_volume_key(void *context, const u8 uuid[16],
				  const u8 *record, size_t len)
{
	return -EOPNOTSUPP;
}

static int fake_new_media_key(void *context, const u8 uuid[16], u8 *wrapped)
{
	return -EOPNOTSUPP;
}

static const struct sep_fv_ops fake_ops = {
	.unwrap_media_key = fake_unwrap_media_key,
	.unwrap_volume_key = fake_unwrap_volume_key,
	.load_class_keys = fake_load_class_keys,
	.unload_class_keys = fake_unload_class_keys,
	.unwrap_file_key = fake_unwrap_file_key,
	.new_file_key = fake_new_file_key,
	.new_volume_key = fake_new_volume_key,
	.retire_volume_key = fake_retire_volume_key,
	.new_media_key = fake_new_media_key,
	.new_sealed_volume_key = fake_new_sealed_volume_key,
};

struct ans_volume_ctx {
	struct fake_sep sep;
	struct apple_sep_ans_key key;
	struct apple_sep_ans_key scratch;
};

/* Takes the place of the table loader; looks the key up as the target does. */
struct fake_loader {
	const struct fake_sep *sep;
	unsigned int calls;
	int result;
	bool matched;
	struct key *held;
};

static int fake_load(void *data, const char *arg)
{
	static const char prefix[] = ":64:logon:";
	const struct user_key_payload *payload;
	struct fake_loader *loader = data;
	struct key *key;

	loader->calls++;
	if (!str_has_prefix(arg, prefix))
		return -EINVAL;
	key = request_key(&key_type_logon, arg + strlen(prefix), NULL);
	if (IS_ERR(key))
		return PTR_ERR(key);
	down_read(&key->sem);
	payload = user_key_payload_locked(key);
	loader->matched = payload &&
		payload->datalen == sizeof(loader->sep->answer.opaque) &&
		!memcmp(payload->data, loader->sep->answer.opaque, payload->datalen);
	up_read(&key->sem);

	key_put(loader->held);
	loader->held = key;
	return loader->result;
}

/* The key a loader saw is dead, and out of the thread keyring. */
static void expect_key_gone(struct kunit *test, struct fake_loader *loader)
{
	KUNIT_ASSERT_NOT_NULL(test, loader->held);
	KUNIT_EXPECT_EQ(test, key_validate(loader->held), -EKEYREVOKED);
	KUNIT_EXPECT_EQ(test, key_unlink(current_cred()->thread_keyring, loader->held),
			-ENOENT);
	down_read(&loader->held->sem);
	KUNIT_EXPECT_NULL(test, user_key_payload_locked(loader->held));
	up_read(&loader->held->sem);
	key_put(loader->held);
	loader->held = NULL;
}

/* Sign the scratch record again, so that only the enclave can refuse it. */
static void resign(struct apple_sep_ans_key *key)
{
	size_t body = key->record_len - APPLE_SEP_ANS_MAC_SIZE;

	sep_ans_volume_mac(key->secret, key->record, body, key->record + body);
}

static void ans_volume_create_and_load(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	const struct apple_sep_ans_record *record = (const void *)ctx->key.record;
	struct fake_loader loader = { .sep = &ctx->sep };

	KUNIT_EXPECT_EQ(test, ctx->sep.creates, 1);
	/* The enclave opened the new record before it was handed out. */
	KUNIT_EXPECT_EQ(test, ctx->sep.unwraps, 1);
	KUNIT_EXPECT_MEMEQ(test, record->magic, APPLE_SEP_ANS_RECORD_MAGIC, 8);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(record->version), 1);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(record->kek_len), FAKE_KEK_LEN);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(record->vek_len), FAKE_VEK_LEN);
	KUNIT_EXPECT_EQ(test, ctx->key.record_len, 32 + FAKE_KEK_LEN + FAKE_VEK_LEN + 32);
	KUNIT_EXPECT_MEMEQ(test, record->data, ctx->sep.kek, FAKE_KEK_LEN);
	KUNIT_EXPECT_MEMEQ(test, record->data + FAKE_KEK_LEN, ctx->sep.vek, FAKE_VEK_LEN);

	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->key), 0);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->key, fake_load, &loader), 0);
	KUNIT_EXPECT_EQ(test, loader.calls, 1);
	KUNIT_EXPECT_TRUE(test, loader.matched);
	expect_key_gone(test, &loader);
}

static void ans_volume_record_hides_the_secret(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	size_t i;

	for (i = 0; i + 8 <= ctx->key.record_len; i++) {
		KUNIT_EXPECT_NE(test, memcmp(ctx->key.record + i, ctx->key.secret, 8), 0);
		KUNIT_EXPECT_NE(test, memcmp(ctx->key.record + i, ctx->sep.answer.opaque, 8), 0);
	}
}

static void ans_volume_wrong_secret(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	struct fake_loader loader = { .sep = &ctx->sep };
	unsigned int before = ctx->sep.unwraps;

	ctx->scratch = ctx->key;
	ctx->scratch.secret[31] ^= 1;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->scratch), -EBADMSG);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->scratch, fake_load, &loader), -EBADMSG);
	memset(ctx->scratch.secret, 0, sizeof(ctx->scratch.secret));
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->scratch), -EINVAL);
	/* The enclave counts wrong secrets, so it must not see these. */
	KUNIT_EXPECT_EQ(test, ctx->sep.unwraps, before);

	/* With a good MAC the enclave is what refuses the secret. */
	ctx->scratch = ctx->key;
	ctx->scratch.secret[0] ^= 0x80;
	resign(&ctx->scratch);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->scratch), -EKEYREJECTED);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->scratch, fake_load, &loader),
			-EKEYREJECTED);
	KUNIT_EXPECT_EQ(test, ctx->sep.unwraps, before + 2);
	KUNIT_EXPECT_EQ(test, loader.calls, 0);
}

static void ans_volume_damaged_record(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	struct fake_loader loader = { .sep = &ctx->sep };
	unsigned int before = ctx->sep.unwraps;
	u32 i, len = ctx->key.record_len;

	for (i = 0; i < len; i++) {
		int want = i == 8 || i == 9 ? -EPROTONOSUPPORT : -EBADMSG;

		ctx->scratch = ctx->key;
		ctx->scratch.record[i] ^= 1 << (i % 8);
		KUNIT_ASSERT_EQ_MSG(test, sep_ans_volume_load(&ctx->scratch, fake_load, &loader),
				    want, "byte %u", i);
	}
	for (i = 0; i < len; i++) {
		ctx->scratch = ctx->key;
		ctx->scratch.record_len = i;
		KUNIT_ASSERT_EQ_MSG(test, sep_ans_volume_verify(&ctx->scratch), -EBADMSG,
				    "cut to %u", i);
	}
	ctx->scratch = ctx->key;
	ctx->scratch.record_len++;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->scratch), -EBADMSG);
	ctx->scratch.record_len = APPLE_SEP_ANS_RECORD_MAX + 1;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->scratch), -EINVAL);
	ctx->scratch = ctx->key;
	ctx->scratch.reserved = 1;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->scratch), -EINVAL);

	KUNIT_EXPECT_EQ(test, ctx->sep.unwraps, before);
	KUNIT_EXPECT_EQ(test, loader.calls, 0);
}

/* Lengths a signed record claims are checked too, not only its MAC. */
static void ans_volume_signed_bad_lengths(struct kunit *test)
{
	static const struct {
		u16 kek, vek;
	} bad[] = {
		{ 0, FAKE_KEK_LEN + FAKE_VEK_LEN }, { FAKE_KEK_LEN + FAKE_VEK_LEN, 0 },
		{ 529, FAKE_KEK_LEN + FAKE_VEK_LEN - 529 },
		{ FAKE_KEK_LEN + FAKE_VEK_LEN - 529, 529 }, { U16_MAX, U16_MAX },
		{ FAKE_KEK_LEN + 1, FAKE_VEK_LEN },
	};
	struct ans_volume_ctx *ctx = test->priv;
	struct apple_sep_ans_record *record = (void *)ctx->scratch.record;
	unsigned int i, before = ctx->sep.unwraps;

	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		ctx->scratch = ctx->key;
		record->kek_len = cpu_to_le16(bad[i].kek);
		record->vek_len = cpu_to_le16(bad[i].vek);
		resign(&ctx->scratch);
		KUNIT_EXPECT_EQ_MSG(test, sep_ans_volume_verify(&ctx->scratch), -EBADMSG,
				    "case %u", i);
	}
	KUNIT_EXPECT_EQ(test, ctx->sep.unwraps, before);
}

static void ans_volume_loader_error(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	struct fake_loader loader = { .sep = &ctx->sep, .result = -EIO };

	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->key, fake_load, &loader), -EIO);
	KUNIT_EXPECT_TRUE(test, loader.matched);
	expect_key_gone(test, &loader);
}

static void ans_volume_load_twice(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	struct fake_loader first = { .sep = &ctx->sep }, second = first;

	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->key, fake_load, &first), 0);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->key, fake_load, &second), 0);
	KUNIT_ASSERT_NOT_NULL(test, first.held);
	KUNIT_ASSERT_NOT_NULL(test, second.held);
	KUNIT_EXPECT_STRNEQ(test, first.held->description, second.held->description);
	KUNIT_EXPECT_TRUE(test, second.matched);
	expect_key_gone(test, &first);
	expect_key_gone(test, &second);
}

/* A key ans_logon.h refuses, and one CREATE must not hand out a record for. */
static void ans_volume_unusable_key(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	struct fake_loader loader = { .sep = &ctx->sep };

	ctx->sep.answer.iv[3] = 1;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->key), -EIO);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->key, fake_load, &loader), -EINVAL);
	memset(&ctx->sep.answer, 0, sizeof(ctx->sep.answer));
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->key), -EIO);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->key, fake_load, &loader), -EINVAL);
	KUNIT_EXPECT_EQ(test, loader.calls, 0);

	memset(&ctx->scratch, 0, sizeof(ctx->scratch));
	memset(ctx->scratch.secret, 0x42, sizeof(ctx->scratch.secret));
	KUNIT_EXPECT_EQ(test, sep_ans_volume_create(&ctx->scratch), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->scratch.record_len, 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(ctx->scratch.record, 0, sizeof(ctx->scratch.record)));
}

static void ans_volume_create_errors(struct kunit *test)
{
	static const struct {
		int create, unwrap, want;
	} cases[] = {
		{ -EACCES, 0, -EKEYREJECTED }, { -EPERM, 0, -EPERM },
		{ -EROFS, 0, -EROFS }, { -EAGAIN, 0, -EAGAIN },
		{ -ECANCELED, 0, -ECANCELED }, { 0, -EACCES, -EKEYREJECTED },
		{ 0, -ECANCELED, -ECANCELED }, { 0, -EIO, -EIO },
	};
	struct ans_volume_ctx *ctx = test->priv;
	struct apple_sep_ans_key *key = &ctx->scratch;
	unsigned int i, before;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		ctx->sep.create_error = cases[i].create;
		ctx->sep.unwrap_error = cases[i].unwrap;
		memset(key, 0, sizeof(*key));
		memset(key->secret, 0x42, sizeof(key->secret));
		KUNIT_EXPECT_EQ_MSG(test, sep_ans_volume_create(key), cases[i].want,
				    "case %u", i);
		KUNIT_EXPECT_EQ(test, key->record_len, 0);
		KUNIT_EXPECT_NULL(test, memchr_inv(key->record, 0, sizeof(key->record)));
	}

	/* None of these may make the enclave create anything. */
	before = ctx->sep.creates;
	key->record_len = 1;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_create(key), -EINVAL);
	key->record_len = 0;
	key->reserved = 1;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_create(key), -EINVAL);
	memset(key, 0, sizeof(*key));
	KUNIT_EXPECT_EQ(test, sep_ans_volume_create(key), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->sep.creates, before);
}

static void ans_volume_no_enclave(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	struct fake_loader loader = { .sep = &ctx->sep };

	sep_fv_unregister_v2(&ctx->sep);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_verify(&ctx->key), -ENODEV);
	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&ctx->key, fake_load, &loader), -ENODEV);
	KUNIT_EXPECT_EQ(test, loader.calls, 0);
}

static void ans_volume_load_arguments(struct kunit *test)
{
	static const struct apple_sep_ans_load good = {
		.dm_major = 253, .data_major = 259, .data_minor = 5,
		.start = 32768, .sectors = 8,
	};
	static const struct apple_sep_ans_load bad[] = {
		{ .sectors = 0 }, { .sectors = 7 }, { .sectors = U64_MAX - 7 },
		{ .sectors = 8, .start = 1 }, { .sectors = 8, .start = U64_MAX - 7 },
		{ .sectors = 8, .flags = 4 }, { .sectors = 8, .reserved = 1 },
		{ .sectors = 8, .dm_major = 4096 }, { .sectors = 8, .dm_minor = 1 << 20 },
		{ .sectors = 8, .data_major = 4096 }, { .sectors = 8, .data_minor = 1 << 20 },
	};
	struct apple_sep_ans_load *load = kunit_kzalloc(test, sizeof(*load), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, load);
	*load = good;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_check_load(load), 0);
	load->flags = APPLE_SEP_ANS_READONLY | APPLE_SEP_ANS_ALLOW_DISCARDS;
	load->start = 0;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_check_load(load), 0);

	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		*load = bad[i];
		KUNIT_EXPECT_EQ_MSG(test, sep_ans_volume_check_load(load), -EINVAL,
				    "case %u", i);
	}
}

/* The real loader, for a mapped device that does not exist. */
static void ans_volume_no_mapped_device(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;
	struct apple_sep_ans_load *load = kunit_kzalloc(test, sizeof(*load), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, load);
	load->key = ctx->key;
	load->sectors = 8;
	KUNIT_EXPECT_EQ(test, sep_ans_volume_load(&load->key, sep_ans_volume_load_table, load),
			-ENXIO);
}

static int ans_volume_init(struct kunit *test)
{
	struct ans_volume_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = ctx;
	ret = sep_fv_register_v2(&ctx->sep, &fake_ops);
	if (ret == -EBUSY)
		kunit_skip(test, "a real enclave driver is registered");
	KUNIT_ASSERT_EQ(test, ret, 0);

	get_random_bytes(ctx->sep.answer.opaque, sizeof(ctx->sep.answer.opaque));
	get_random_bytes(ctx->key.secret, sizeof(ctx->key.secret));
	KUNIT_ASSERT_EQ(test, sep_ans_volume_create(&ctx->key), 0);
	return 0;
}

static void ans_volume_exit(struct kunit *test)
{
	struct ans_volume_ctx *ctx = test->priv;

	if (ctx)
		sep_fv_unregister_v2(&ctx->sep);
}

static struct kunit_case ans_volume_cases[] = {
	KUNIT_CASE(ans_volume_create_and_load),
	KUNIT_CASE(ans_volume_record_hides_the_secret),
	KUNIT_CASE(ans_volume_wrong_secret),
	KUNIT_CASE(ans_volume_damaged_record),
	KUNIT_CASE(ans_volume_signed_bad_lengths),
	KUNIT_CASE(ans_volume_loader_error),
	KUNIT_CASE(ans_volume_load_twice),
	KUNIT_CASE(ans_volume_unusable_key),
	KUNIT_CASE(ans_volume_create_errors),
	KUNIT_CASE(ans_volume_no_enclave),
	KUNIT_CASE(ans_volume_load_arguments),
	KUNIT_CASE(ans_volume_no_mapped_device),
	{}
};

static struct kunit_suite ans_volume_suite = {
	.name = "apple-sep-ans-volume",
	.init = ans_volume_init,
	.exit = ans_volume_exit,
	.test_cases = ans_volume_cases,
};

kunit_test_suite(ans_volume_suite);
