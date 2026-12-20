/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef APPLE_SEP_ANS_LOGON_H
#define APPLE_SEP_ANS_LOGON_H

#include <linux/apple-sep-fv.h>
#include <linux/key.h>
#include <linux/random.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/uuid.h>
#include <uapi/linux/keyctl.h>

/*
 * Short-lived handoff to a same-thread dm-inlinecrypt table loader.
 * The caller owns a zero-initialized handle and serializes its lifetime.
 * Publish only a successfully authenticated volume key, after dropping
 * SEP locks. No record, password or separate IV belongs in the keyring.
 */
struct sep_ans_logon {
	struct key *ring;
	struct key *key;
};

/* Last resort for an interrupted table load, in seconds. */
#define SEP_ANS_LOGON_TIMEOUT	30

static inline int sep_ans_logon_publish(struct sep_ans_logon *handle,
					struct apple_sep_fv_key *volume)
{
	char desc[sizeof("aurora-ans:") + UUID_STRING_LEN];
	key_ref_t ring, ref;
	uuid_t nonce;
	int ret;

	if (handle->key) {
		ret = -EBUSY;
		goto out;
	}
	if (memchr_inv(volume->iv, 0, sizeof(volume->iv)) ||
	    !memchr_inv(volume->opaque, 0, sizeof(volume->opaque))) {
		ret = -EINVAL;
		goto out;
	}

	ret = wait_for_random_bytes();
	if (ret)
		goto out;
	uuid_gen(&nonce);
	snprintf(desc, sizeof(desc), "aurora-ans:%pUb", &nonce);

	ring = lookup_user_key(KEY_SPEC_THREAD_KEYRING, KEY_LOOKUP_CREATE, KEY_NEED_WRITE);
	if (IS_ERR(ring)) {
		ret = PTR_ERR(ring);
		goto out;
	}

	/* Never replace an existing key, even on a description collision. */
	ref = key_create(ring, "logon", desc, volume->opaque, sizeof(volume->opaque),
			 KEY_POS_SEARCH, KEY_ALLOC_IN_QUOTA);
	if (IS_ERR(ref)) {
		key_ref_put(ring);
		ret = PTR_ERR(ref);
		goto out;
	}
	handle->ring = key_ref_to_ptr(ring);
	handle->key = key_ref_to_ptr(ref);
	key_set_timeout(handle->key, SEP_ANS_LOGON_TIMEOUT);
out:
	memzero_explicit(volume, sizeof(*volume));
	return ret;
}

/*
 * Call on every exit from table load. This removes only the handoff key.
 * A loaded DM table owns a separate copy until the table is destroyed.
 */
static inline void sep_ans_logon_release(struct sep_ans_logon *handle)
{
	if (!handle->key)
		return;

	key_revoke(handle->key);
	key_unlink(handle->ring, handle->key);
	key_put(handle->key);
	key_put(handle->ring);
	*handle = (struct sep_ans_logon){};
}

#endif
