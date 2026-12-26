// SPDX-License-Identifier: GPL-2.0-only
/*
 * Volume keys sealed to the Secure Enclave, for ANS inline encryption
 *
 * Copyright 2026 Dj
 *
 * A volume's key is a pair of records the enclave wrapped, a key encryption
 * key made from a 32-byte secret and a volume key under it. The enclave opens
 * the pair for that secret and answers with the volume key wrapped for the
 * storage controller, which is good for this boot only. That goes straight to
 * dm-inlinecrypt, by way of ans_logon.h.
 */

#include <linux/apple-sep-fv.h>
#include <linux/capability.h>
#include <linux/device-mapper.h>
#include <linux/fs.h>
#include <linux/kdev_t.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uuid.h>
#include <crypto/sha2.h>
#include <crypto/utils.h>

#include "ans_logon.h"
#include "ans_volume.h"

#define SECTORS_PER_UNIT	(APPLE_SEP_ANS_SECTOR_SIZE >> SECTOR_SHIFT)

static_assert(APPLE_SEP_ANS_WRAPPED_MAX == APPLE_SEP_FV_MAX_VOLUME_KEY_RECORD_SIZE);
static_assert(APPLE_SEP_ANS_MAC_SIZE == SHA256_DIGEST_SIZE);
static_assert(sizeof(struct apple_sep_ans_record) == 32);
static_assert(APPLE_SEP_ANS_RECORD_MAX ==
	      sizeof(struct apple_sep_ans_record) +
	      2 * APPLE_SEP_ANS_WRAPPED_MAX + APPLE_SEP_ANS_MAC_SIZE);

/* HMAC-SHA256 over the label and the @len record bytes before the MAC. */
void sep_ans_volume_mac(const u8 secret[APPLE_SEP_ANS_SECRET_SIZE],
			const void *record, size_t len,
			u8 mac[APPLE_SEP_ANS_MAC_SIZE])
{
	struct hmac_sha256_ctx ctx;

	hmac_sha256_init_usingrawkey(&ctx, secret, APPLE_SEP_ANS_SECRET_SIZE);
	hmac_sha256_update(&ctx, (const u8 *)APPLE_SEP_ANS_MAC_LABEL,
			   sizeof(APPLE_SEP_ANS_MAC_LABEL));
	hmac_sha256_update(&ctx, record, len);
	hmac_sha256_final(&ctx, mac);
}

/*
 * Check a record against its secret. A wrong secret and a damaged record look
 * the same, and neither reaches the enclave.
 */
static int sep_ans_record_check(const struct apple_sep_ans_key *key)
{
	const struct apple_sep_ans_record *record = (const void *)key->record;
	u8 mac[APPLE_SEP_ANS_MAC_SIZE];
	size_t kek_len, vek_len, body;
	bool same;

	if (key->reserved ||
	    !memchr_inv(key->secret, 0, sizeof(key->secret)) ||
	    key->record_len > sizeof(key->record))
		return -EINVAL;
	if (key->record_len < sizeof(*record) ||
	    memcmp(record->magic, APPLE_SEP_ANS_RECORD_MAGIC, sizeof(record->magic)))
		return -EBADMSG;
	if (le16_to_cpu(record->version) != APPLE_SEP_ANS_RECORD_VERSION)
		return -EPROTONOSUPPORT;

	kek_len = le16_to_cpu(record->kek_len);
	vek_len = le16_to_cpu(record->vek_len);
	body = sizeof(*record) + kek_len + vek_len;
	if (!kek_len || kek_len > APPLE_SEP_ANS_WRAPPED_MAX ||
	    !vek_len || vek_len > APPLE_SEP_ANS_WRAPPED_MAX ||
	    record->reserved || key->record_len != body + sizeof(mac))
		return -EBADMSG;

	sep_ans_volume_mac(key->secret, record, body, mac);
	same = !crypto_memneq(mac, key->record + body, sizeof(mac));
	memzero_explicit(mac, sizeof(mac));
	return same ? 0 : -EBADMSG;
}

/* Have the enclave open a checked record. */
static int sep_ans_record_unwrap(const struct apple_sep_ans_key *key,
				 struct apple_sep_fv_key *volume)
{
	const struct apple_sep_ans_record *record = (const void *)key->record;
	size_t kek_len = le16_to_cpu(record->kek_len);
	int ret;

	ret = apple_sep_fv_unwrap_volume_key(key->secret, sizeof(key->secret),
					     record->data, kek_len,
					     record->data + kek_len,
					     le16_to_cpu(record->vek_len),
					     volume);
	/* The enclave's refusal, not a file permission. */
	return ret == -EACCES ? -EKEYREJECTED : ret;
}

/**
 * sep_ans_volume_verify() - have the enclave open a record, and drop the key
 * @key: the secret and its record
 */
int sep_ans_volume_verify(const struct apple_sep_ans_key *key)
{
	struct apple_sep_fv_key volume;
	int ret;

	ret = sep_ans_record_check(key);
	if (ret)
		return ret;
	ret = sep_ans_record_unwrap(key, &volume);
	/* What ans_logon.h would refuse at the next open. */
	if (!ret && (memchr_inv(volume.iv, 0, sizeof(volume.iv)) ||
		     !memchr_inv(volume.opaque, 0, sizeof(volume.opaque))))
		ret = -EIO;
	memzero_explicit(&volume, sizeof(volume));
	return ret;
}

/**
 * sep_ans_volume_create() - make a volume key that a secret opens
 * @key: in: the secret; out: also its record, or a zeroed record on error
 *
 * The record is handed out only after the enclave has opened it once.
 */
int sep_ans_volume_create(struct apple_sep_ans_key *key)
{
	struct apple_sep_ans_record *record = (void *)key->record;
	size_t kek_len = APPLE_SEP_ANS_WRAPPED_MAX;
	size_t vek_len = APPLE_SEP_ANS_WRAPPED_MAX;
	size_t body;
	uuid_t binding;
	u8 *vek;
	int ret;

	if (key->reserved || key->record_len ||
	    !memchr_inv(key->secret, 0, sizeof(key->secret)))
		return -EINVAL;
	vek = kzalloc(APPLE_SEP_ANS_WRAPPED_MAX, GFP_KERNEL);
	if (!vek)
		return -ENOMEM;
	memset(key->record, 0, sizeof(key->record));

	ret = wait_for_random_bytes();
	if (ret)
		goto out;
	uuid_gen(&binding);
	export_uuid(record->binding, &binding);
	ret = apple_sep_fv_new_sealed_volume_key(record->binding, key->secret,
						 sizeof(key->secret),
						 record->data, &kek_len, vek,
						 &vek_len);
	if (ret == -EACCES)
		ret = -EKEYREJECTED;
	if (ret)
		goto out;
	if (!kek_len || kek_len > APPLE_SEP_ANS_WRAPPED_MAX ||
	    !vek_len || vek_len > APPLE_SEP_ANS_WRAPPED_MAX) {
		ret = -EIO;
		goto out;
	}

	memcpy(record->magic, APPLE_SEP_ANS_RECORD_MAGIC, sizeof(record->magic));
	record->version = cpu_to_le16(APPLE_SEP_ANS_RECORD_VERSION);
	record->kek_len = cpu_to_le16(kek_len);
	record->vek_len = cpu_to_le16(vek_len);
	memcpy(record->data + kek_len, vek, vek_len);
	body = sizeof(*record) + kek_len + vek_len;
	sep_ans_volume_mac(key->secret, record, body, key->record + body);
	key->record_len = body + APPLE_SEP_ANS_MAC_SIZE;

	ret = sep_ans_volume_verify(key);
out:
	kfree_sensitive(vek);
	if (ret) {
		memzero_explicit(key->record, sizeof(key->record));
		key->record_len = 0;
	}
	return ret;
}

/**
 * sep_ans_volume_load() - open a record and hand its key to a table loader
 * @key: the secret and its record
 * @loader: loads a dm-inlinecrypt table, synchronously, on this thread
 * @data: for @loader
 *
 * @loader sees only the name of a logon key, which is gone when this returns.
 */
int sep_ans_volume_load(const struct apple_sep_ans_key *key,
			sep_ans_loader loader, void *data)
{
	struct apple_sep_fv_key volume;
	int ret;

	ret = sep_ans_record_check(key);
	if (ret)
		return ret;
	ret = sep_ans_record_unwrap(key, &volume);
	if (!ret)
		ret = sep_ans_logon_load(&volume, loader, data);
	memzero_explicit(&volume, sizeof(volume));
	return ret;
}

/* Refuse a request no table can be made of before the enclave is asked. */
int sep_ans_volume_check_load(const struct apple_sep_ans_load *load)
{
	u64 end;

	if (load->reserved ||
	    load->flags & ~(APPLE_SEP_ANS_READONLY | APPLE_SEP_ANS_ALLOW_DISCARDS) ||
	    load->dm_major > MAJOR(~0U) || load->dm_minor > MINORMASK ||
	    load->data_major > MAJOR(~0U) || load->data_minor > MINORMASK ||
	    !load->sectors ||
	    !IS_ALIGNED(load->start | load->sectors, SECTORS_PER_UNIT) ||
	    check_add_overflow(load->start, load->sectors, &end) ||
	    end > S64_MAX >> SECTOR_SHIFT)
		return -EINVAL;
	return 0;
}

/* A sep_ans_loader for struct apple_sep_ans_load. */
int sep_ans_volume_load_table(void *data, const char *key_arg)
{
	const struct apple_sep_ans_load *load = data;
	bool discards = load->flags & APPLE_SEP_ANS_ALLOW_DISCARDS;
	char *params;
	int ret;

	params = kasprintf(GFP_KERNEL,
			   "aes-xts-plain64 %s 0 %u:%u %llu %u keytype:hw-wrapped sector_size:%u iv_large_sectors%s",
			   key_arg, load->data_major, load->data_minor,
			   load->start, discards ? 4 : 3, APPLE_SEP_ANS_SECTOR_SIZE,
			   discards ? " allow_discards" : "");
	if (!params)
		return -ENOMEM;
	ret = dm_load_single_target(MKDEV(load->dm_major, load->dm_minor),
				    "inlinecrypt", load->sectors, params,
				    load->flags & APPLE_SEP_ANS_READONLY);
	kfree(params);
	return ret;
}

static long sep_ans_get_info(void __user *arg)
{
	const struct apple_sep_ans_info info = {
		.version = APPLE_SEP_ANS_VERSION,
		.record_version = APPLE_SEP_ANS_RECORD_VERSION,
		.secret_size = APPLE_SEP_ANS_SECRET_SIZE,
		.record_max = APPLE_SEP_ANS_RECORD_MAX,
		.sector_size = APPLE_SEP_ANS_SECTOR_SIZE,
	};

	return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static long sep_ans_ioctl_key(unsigned int cmd, void __user *arg)
{
	struct apple_sep_ans_key *key;
	long ret;

	key = memdup_user(arg, sizeof(*key));
	if (IS_ERR(key))
		return PTR_ERR(key);
	if (cmd == APPLE_SEP_ANS_VERIFY) {
		ret = sep_ans_volume_verify(key);
	} else {
		ret = sep_ans_volume_create(key);
		memzero_explicit(key->secret, sizeof(key->secret));
		if (!ret && copy_to_user(arg, key, sizeof(*key)))
			ret = -EFAULT;
	}
	kfree_sensitive(key);
	return ret;
}

static long sep_ans_ioctl_load(void __user *arg)
{
	struct apple_sep_ans_load *load;
	long ret;

	load = memdup_user(arg, sizeof(*load));
	if (IS_ERR(load))
		return PTR_ERR(load);
	ret = sep_ans_volume_check_load(load);
	if (!ret)
		ret = sep_ans_volume_load(&load->key, sep_ans_volume_load_table, load);
	kfree_sensitive(load);
	return ret;
}

static long sep_ans_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *argp = (void __user *)arg;

	/* The node may have been opened, or its mode changed, by someone else. */
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	switch (cmd) {
	case APPLE_SEP_ANS_GET_INFO:
		return sep_ans_get_info(argp);
	case APPLE_SEP_ANS_CREATE:
	case APPLE_SEP_ANS_VERIFY:
		return sep_ans_ioctl_key(cmd, argp);
	case APPLE_SEP_ANS_LOAD:
		return sep_ans_ioctl_load(argp);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations sep_ans_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = sep_ans_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice sep_ans_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "apple-sep-ans",
	.fops = &sep_ans_fops,
	.mode = 0600,
};
module_misc_device(sep_ans_misc);

MODULE_DESCRIPTION("Secure Enclave volume keys for Apple ANS inline encryption");
MODULE_AUTHOR("Dj <hey@djdev.me>");
MODULE_LICENSE("GPL");
