// SPDX-License-Identifier: GPL-2.0-only
/* Synthetic volume keys only. No SEP operation or device access. */
#include <kunit/test.h>
#include <linux/key-type.h>
#include <linux/module.h>
#include <keys/user-type.h>

#include "ans_logon.h"

static void sep_ans_logon_roundtrip(struct kunit *test)
{
	struct sep_ans_logon handle = {};
	struct apple_sep_fv_key volume = {};
	const struct user_key_payload *payload;
	struct key *found;
	key_ref_t duplicate;
	int ret;

	memset(volume.opaque, 0xa5, sizeof(volume.opaque));
	ret = sep_ans_logon_publish(&handle, &volume);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(&volume, 0, sizeof(volume)), NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, handle.ring, current_cred()->thread_keyring);
	KUNIT_EXPECT_EQ(test, handle.key->perm, KEY_POS_SEARCH);
	KUNIT_EXPECT_PTR_EQ(test, handle.key->type, &key_type_logon);
	KUNIT_EXPECT_NULL(test, handle.key->type->read);
	KUNIT_EXPECT_NE(test, handle.key->expiry, TIME64_MAX);

	/* A duplicate publication must not replace the first payload. */
	duplicate = key_create(make_key_ref(handle.ring, true), "logon",
			       handle.key->description, "duplicate", 9,
			       KEY_POS_SEARCH, KEY_ALLOC_IN_QUOTA);
	KUNIT_EXPECT_TRUE(test, IS_ERR(duplicate));
	if (IS_ERR(duplicate))
		KUNIT_EXPECT_EQ(test, PTR_ERR(duplicate), -EEXIST);
	else
		key_ref_put(duplicate);

	memset(volume.opaque, 0x5a, sizeof(volume.opaque));
	KUNIT_EXPECT_EQ(test, sep_ans_logon_publish(&handle, &volume), -EBUSY);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(&volume, 0, sizeof(volume)), NULL);

	/* Same lookup and payload locking as dm-inlinecrypt. */
	found = request_key(&key_type_logon, handle.key->description, NULL);
	KUNIT_EXPECT_PTR_EQ(test, found, handle.key);
	if (IS_ERR(found)) {
		sep_ans_logon_release(&handle);
		return;
	}
	down_read(&found->sem);
	payload = user_key_payload_locked(found);
	KUNIT_EXPECT_NOT_NULL(test, payload);
	if (payload) {
		KUNIT_EXPECT_EQ(test, payload->datalen, 64);
		KUNIT_EXPECT_PTR_EQ(test, memchr_inv(payload->data, 0xa5, payload->datalen), NULL);
	}
	up_read(&found->sem);

	sep_ans_logon_release(&handle);
	KUNIT_EXPECT_NULL(test, handle.key);
	KUNIT_EXPECT_NULL(test, handle.ring);
	KUNIT_EXPECT_EQ(test, key_validate(found), -EKEYREVOKED);
	KUNIT_EXPECT_EQ(test, key_unlink(current_cred()->thread_keyring, found), -ENOENT);
	down_read(&found->sem);
	KUNIT_EXPECT_NULL(test, user_key_payload_locked(found));
	up_read(&found->sem);
	key_put(found);
	sep_ans_logon_release(&handle);
}

static void sep_ans_logon_invalid_key(struct kunit *test)
{
	struct sep_ans_logon handle = {};
	struct apple_sep_fv_key volume = {};

	KUNIT_EXPECT_EQ(test, sep_ans_logon_publish(&handle, &volume), -EINVAL);
	memset(&volume, 0x5a, sizeof(volume));
	KUNIT_EXPECT_EQ(test, sep_ans_logon_publish(&handle, &volume), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(&volume, 0, sizeof(volume)), NULL);
	KUNIT_EXPECT_NULL(test, handle.key);
	KUNIT_EXPECT_NULL(test, handle.ring);
	sep_ans_logon_release(&handle);
}

struct sep_ans_loader {
	bool called;
	struct key *held;
	int result;
};

static int sep_ans_test_load(void *data, const char *arg)
{
	struct sep_ans_loader *loader = data;
	struct key *key;

	loader->called = true;
	if (!str_has_prefix(arg, ":64:logon:aurora-ans:"))
		return -EINVAL;
	key = request_key(&key_type_logon, arg + strlen(":64:logon:"), NULL);
	if (IS_ERR(key))
		return PTR_ERR(key);

	/* Hold a reference to check revocation after the callback returns. */
	loader->held = key;
	return loader->result;
}

static void sep_ans_logon_retry(struct kunit *test)
{
	struct sep_ans_loader first = { .result = -EIO }, retry = {};
	struct apple_sep_fv_key volume = {};
	struct key *ring;
	int ret;

	memset(volume.opaque, 0xa5, sizeof(volume.opaque));
	ret = sep_ans_logon_load(&volume, sep_ans_test_load, &first);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(&volume, 0, sizeof(volume)), NULL);
	KUNIT_ASSERT_NOT_NULL(test, first.held);
	ring = current_cred()->thread_keyring;
	KUNIT_EXPECT_EQ(test, key_validate(first.held), -EKEYREVOKED);
	KUNIT_EXPECT_EQ(test, key_unlink(ring, first.held), -ENOENT);

	/* A replacement table needs its own freshly published reference. */
	memset(volume.opaque, 0xa5, sizeof(volume.opaque));
	ret = sep_ans_logon_load(&volume, sep_ans_test_load, &retry);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(&volume, 0, sizeof(volume)), NULL);
	KUNIT_EXPECT_NOT_NULL(test, retry.held);
	if (retry.held) {
		KUNIT_EXPECT_STRNEQ(test, first.held->description, retry.held->description);
		KUNIT_EXPECT_EQ(test, key_validate(retry.held), -EKEYREVOKED);
		KUNIT_EXPECT_EQ(test, key_unlink(ring, retry.held), -ENOENT);
		key_put(retry.held);
	}
	key_put(first.held);
}

static void sep_ans_logon_reject_before_load(struct kunit *test)
{
	struct apple_sep_fv_key volume = {};
	struct sep_ans_loader loader = {};

	memset(&volume, 0x5a, sizeof(volume));
	KUNIT_EXPECT_EQ(test, sep_ans_logon_load(&volume, sep_ans_test_load, &loader), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(&volume, 0, sizeof(volume)), NULL);
	KUNIT_EXPECT_FALSE(test, loader.called);
	KUNIT_EXPECT_NULL(test, loader.held);
	key_put(loader.held);
}

static struct kunit_case sep_ans_logon_cases[] = {
	KUNIT_CASE(sep_ans_logon_roundtrip),
	KUNIT_CASE(sep_ans_logon_invalid_key),
	KUNIT_CASE(sep_ans_logon_retry),
	KUNIT_CASE(sep_ans_logon_reject_before_load),
	{}
};

static struct kunit_suite sep_ans_logon_suite = {
	.name = "sep-ans-logon",
	.test_cases = sep_ans_logon_cases,
};
kunit_test_suite(sep_ans_logon_suite);

MODULE_LICENSE("GPL");
