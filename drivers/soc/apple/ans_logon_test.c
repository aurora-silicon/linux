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

static struct kunit_case sep_ans_logon_cases[] = {
	KUNIT_CASE(sep_ans_logon_roundtrip),
	KUNIT_CASE(sep_ans_logon_invalid_key),
	{}
};

static struct kunit_suite sep_ans_logon_suite = {
	.name = "sep-ans-logon",
	.test_cases = sep_ans_logon_cases,
};
kunit_test_suite(sep_ans_logon_suite);

MODULE_LICENSE("GPL");
