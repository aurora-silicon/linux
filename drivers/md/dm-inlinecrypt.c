// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright 2024 Google LLC
 */

#include <linux/blk-crypto.h>
#include <linux/ctype.h>
#include <linux/device-mapper.h>
#include <linux/hex.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <keys/user-type.h>

#define DM_MSG_PREFIX	"inlinecrypt"

static const struct dm_inlinecrypt_cipher {
	const char *name;
	enum blk_crypto_mode_num mode_num;
} dm_inlinecrypt_ciphers[] = {
	{
		.name = "aes-xts-plain64",
		.mode_num = BLK_ENCRYPTION_MODE_AES_256_XTS,
	},
};

/**
 * struct inlinecrypt_ctx - private data of an inlinecrypt target
 * @dev: the underlying device
 * @start: starting sector of the range of @dev which this target actually maps.
 *	   For this purpose a "sector" is 512 bytes.
 * @cipher_string: the name of the encryption algorithm being used
 * @key_ref: keyring reference used to construct the target, if any
 * @key_size: size of the encryption key in bytes
 * @iv_offset: starting offset for IVs.  IVs are generated as if the target were
 *	       preceded by @iv_offset 512-byte sectors.
 * @sector_size: crypto sector size in bytes (usually 4096)
 * @sector_bits: log2(sector_size)
 * @key_type: type of the key -- either raw or hardware-wrapped
 * @key: the encryption key to use
 * @max_dun: the maximum DUN that may be used (computed from other params)
 * @holds_wrapped: counted in inlinecrypt_wrapped_keys
 */
struct inlinecrypt_ctx {
	struct dm_dev *dev;
	sector_t start;
	const char *cipher_string;
	char *key_ref;
	unsigned int key_size;
	u64 iv_offset;
	unsigned int sector_size;
	unsigned int sector_bits;
	enum blk_crypto_key_type key_type;
	struct blk_crypto_key key;
	u64 max_dun;
	bool holds_wrapped;
};

/*
 * The hardware takes a wrapped key only until it is reset. Hibernation resets
 * it, and the restored kernel would go on with keys that are dead, and with
 * writes in its page cache that can no longer reach the disk. Nothing here can
 * have a key wrapped again. So there is no hibernation while a table holds
 * one, and no such table from the start of hibernation to its end.
 */
struct inlinecrypt_wrapped_keys {
	struct notifier_block nb;
	/* protects what follows */
	spinlock_t lock;
	unsigned int count;
	bool hibernating;
};

static bool inlinecrypt_hold_wrapped(struct inlinecrypt_wrapped_keys *keys)
{
	guard(spinlock)(&keys->lock);
	if (keys->hibernating)
		return false;
	keys->count++;
	return true;
}

static void inlinecrypt_release_wrapped(struct inlinecrypt_wrapped_keys *keys)
{
	guard(spinlock)(&keys->lock);
	keys->count--;
}

static int inlinecrypt_pm_notify(struct notifier_block *nb, unsigned long event,
				 void *unused)
{
	struct inlinecrypt_wrapped_keys *keys =
		container_of(nb, struct inlinecrypt_wrapped_keys, nb);
	unsigned int count;

	switch (event) {
	case PM_HIBERNATION_PREPARE:
		scoped_guard(spinlock, &keys->lock) {
			count = keys->count;
			keys->hibernating = !count;
		}
		if (!count)
			break;
		DMWARN("not hibernating: %u table(s) hold a hardware-wrapped key", count);
		return notifier_from_errno(-EBUSY);
	case PM_POST_HIBERNATION:
		scoped_guard(spinlock, &keys->lock)
			keys->hibernating = false;
		break;
	}
	return NOTIFY_DONE;
}

static struct inlinecrypt_wrapped_keys inlinecrypt_wrapped_keys = {
	.nb.notifier_call = inlinecrypt_pm_notify,
	.lock = __SPIN_LOCK_UNLOCKED(inlinecrypt_wrapped_keys.lock),
};

static const struct dm_inlinecrypt_cipher *
lookup_cipher(const char *cipher_string)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(dm_inlinecrypt_ciphers); i++) {
		if (strcmp(cipher_string, dm_inlinecrypt_ciphers[i].name) == 0)
			return &dm_inlinecrypt_ciphers[i];
	}
	return NULL;
}

static void inlinecrypt_dtr(struct dm_target *ti)
{
	struct inlinecrypt_ctx *ctx = ti->private;

	if (ctx->dev) {
		if (ctx->key.size)
			blk_crypto_evict_key(ctx->dev->bdev, &ctx->key);
		dm_put_device(ti, ctx->dev);
	}
	if (ctx->holds_wrapped)
		inlinecrypt_release_wrapped(&inlinecrypt_wrapped_keys);
	kfree_sensitive(ctx->key_ref);
	kfree_sensitive(ctx->cipher_string);
	kfree_sensitive(ctx);
	ti->private = NULL;
}

static int inlinecrypt_parse_u64_len(const char *s, size_t len, u64 *out)
{
	u64 val = 0;
	size_t i;

	if (!len)
		return -EINVAL;

	for (i = 0; i < len; i++) {
		if (s[i] < '0' || s[i] > '9')
			return -EINVAL;
		if (check_mul_overflow(val, (u64)10, &val) ||
		    check_add_overflow(val, (u64)(s[i] - '0'), &val))
			return -EINVAL;
	}

	*out = val;
	return 0;
}

static int inlinecrypt_parse_u64(const char *s, u64 *out)
{
	return inlinecrypt_parse_u64_len(s, strlen(s), out);
}

static int inlinecrypt_parse_u32_len(const char *s, size_t len, u32 *out)
{
	u64 val;

	if (inlinecrypt_parse_u64_len(s, len, &val) || val > U32_MAX)
		return -EINVAL;

	*out = val;
	return 0;
}

static int inlinecrypt_parse_u32(const char *s, u32 *out)
{
	return inlinecrypt_parse_u32_len(s, strlen(s), out);
}

#ifdef CONFIG_KEYS

static bool contains_whitespace(const char *str)
{
	while (*str)
		if (isspace(*str++))
			return true;
	return false;
}

static int set_key_user(struct key *key, char *key_bytes,
			const unsigned int key_bytes_size)
{
	const struct user_key_payload *ukp;

	ukp = user_key_payload_locked(key);
	if (!ukp)
		return -EKEYREVOKED;

	if (key_bytes_size != ukp->datalen)
		return -EINVAL;

	memcpy(key_bytes, ukp->data, key_bytes_size);

	return 0;
}

static int inlinecrypt_get_keyring_key(const char *key_string, u8 *key_bytes,
					const unsigned int key_bytes_size)
{
	char *key_desc;
	int ret;
	struct key_type *type;
	struct key *key;
	int (*set_key)(struct key *key, char *key_bytes,
				   const unsigned int key_bytes_size);

	/*
	 * Reject key_string with whitespace. dm core currently lacks code for
	 * proper whitespace escaping in arguments on DM_TABLE_STATUS path.
	 */
	if (contains_whitespace(key_string)) {
		DMERR("whitespace chars not allowed in key string");
		return -EINVAL;
	}

	/* look for next ':' separating key_type from key_description */
	key_desc = strchr(key_string, ':');
	if (!key_desc || key_desc == key_string || !strlen(key_desc + 1))
		return -EINVAL;

	if (!strncmp(key_string, "logon:", key_desc - key_string + 1)) {
		type = &key_type_logon;
		set_key = set_key_user;
	} else {
		return -EINVAL;
	}

	key = request_key(type, key_desc + 1, NULL);
	if (IS_ERR(key))
		return PTR_ERR(key);

	down_read(&key->sem);

	ret = set_key(key, (char *)key_bytes, key_bytes_size);

	up_read(&key->sem);
	key_put(key);

	return ret;
}

static int get_key_size(char **key_string)
{
	char *colon;
	u32 key_size;

	if (*key_string[0] != ':') {
		size_t key_hex_size = strlen(*key_string);

		if (key_hex_size > 2 * BLK_CRYPTO_MAX_ANY_KEY_SIZE ||
		    key_hex_size % 2 || !key_hex_size) {
			DMERR("Invalid keysize");
			return -EINVAL;
		}
		return key_hex_size >> 1;
	}

	/* look for next ':' in key string */
	colon = strchr(*key_string + 1, ':');
	if (!colon)
		return -EINVAL;

	if (inlinecrypt_parse_u32_len(*key_string + 1,
				      colon - (*key_string + 1),
				      &key_size) ||
	    key_size > INT_MAX)
		return -EINVAL;

	/* remaining key string should be :<logon|user>:<key_desc> */
	*key_string = colon;

	return key_size;
}

#else

static int inlinecrypt_get_keyring_key(const char *key_string, u8 *key_bytes,
					const unsigned int key_bytes_size)
{
	return -EINVAL;
}

static int get_key_size(char **key_string)
{
	size_t key_hex_size = strlen(*key_string);

	if (*key_string[0] == ':')
		return -EINVAL;

	if (key_hex_size > 2 * BLK_CRYPTO_MAX_ANY_KEY_SIZE ||
	    key_hex_size % 2 || !key_hex_size) {
		DMERR("Invalid keysize");
		return -EINVAL;
	}

	return key_hex_size >> 1;
}

#endif /* CONFIG_KEYS */

static int inlinecrypt_get_key(const char *key_string,
				u8 key[BLK_CRYPTO_MAX_ANY_KEY_SIZE],
				const unsigned int key_size)
{
	int ret = 0;

	if (key_size > BLK_CRYPTO_MAX_ANY_KEY_SIZE) {
		DMERR("Invalid keysize");
		return -EINVAL;
	}

	/* ':' means the key is in kernel keyring, short-circuit normal key processing */
	if (key_string[0] == ':') {
		/* key string should be :<logon|user>:<key_desc> */
		ret = inlinecrypt_get_keyring_key(key_string + 1, key, key_size);
		goto out;
	}

	if (hex2bin(key, key_string, key_size) != 0)
		ret = -EINVAL;

out:
	return ret;
}

static int inlinecrypt_ctr_optional(struct dm_target *ti,
				    unsigned int argc, char **argv)
{
	struct inlinecrypt_ctx *ctx = ti->private;
	struct dm_arg_set as;
	u32 opt_params;
	const char *opt_string;
	bool iv_large_sectors = false;
	bool have_key_type = false, have_sector_size = false;
	u32 sector_size;

	as.argc = argc;
	as.argv = argv;

	/* This is the final group. Never ignore a trailing key type. */
	opt_string = dm_shift_arg(&as);
	if (!opt_string || inlinecrypt_parse_u32(opt_string, &opt_params) ||
	    opt_params > 4 || as.argc != opt_params) {
		ti->error = "Invalid number of feature args";
		return -EINVAL;
	}

	while (opt_params--) {
		opt_string = dm_shift_arg(&as);
		if (!opt_string) {
			ti->error = "Not enough feature arguments";
			return -EINVAL;
		}
		if (str_has_prefix(opt_string, "keytype:")) {
			const char *val = opt_string + strlen("keytype:");
			enum blk_crypto_key_type key_type;

			if (!strcmp(val, "raw")) {
				key_type = BLK_CRYPTO_KEY_TYPE_RAW;
			} else if (!strcmp(val, "hw-wrapped")) {
				key_type = BLK_CRYPTO_KEY_TYPE_HW_WRAPPED;
			} else {
				ti->error = "Invalid block key type";
				return -EINVAL;
			}
			if (have_key_type && key_type != ctx->key_type) {
				ti->error = "Conflicting key types";
				return -EINVAL;
			}
			ctx->key_type = key_type;
			have_key_type = true;
		} else if (!strcmp(opt_string, "allow_discards")) {
			ti->num_discard_bios = 1;
		} else if (str_has_prefix(opt_string, "sector_size:")) {
			const char *val = opt_string + strlen("sector_size:");

			if (inlinecrypt_parse_u32(val, &sector_size) ||
			    sector_size < SECTOR_SIZE || sector_size > 4096 ||
			    !is_power_of_2(sector_size)) {
				ti->error = "Invalid sector_size";
				return -EINVAL;
			}
			if (have_sector_size && sector_size != ctx->sector_size) {
				ti->error = "Conflicting sector sizes";
				return -EINVAL;
			}
			ctx->sector_size = sector_size;
			have_sector_size = true;
		} else if (!strcmp(opt_string, "iv_large_sectors")) {
			iv_large_sectors = true;
		} else {
			ti->error = "Invalid feature arguments";
			return -EINVAL;
		}
	}

	/* dm-inlinecrypt doesn't implement iv_large_sectors=false. */
	if (ctx->sector_size != SECTOR_SIZE && !iv_large_sectors) {
		ti->error = "iv_large_sectors must be specified";
		return -EINVAL;
	}

	return 0;
}

/* Return the required DUN width in bytes, or zero for an invalid range. */
static unsigned int inlinecrypt_dun_bytes(struct inlinecrypt_ctx *ctx, sector_t len)
{
	u64 last_sector;

	/* The last sector can be U64_MAX even when the exclusive end wraps. */
	if (!len || check_add_overflow(ctx->iv_offset, len - 1, &last_sector))
		return 0;

	ctx->max_dun = last_sector >> (ctx->sector_bits - SECTOR_SHIFT);
	/* blk-crypto requires a nonzero width even for a single DUN of 0. */
	return max(1, DIV_ROUND_UP(fls64(ctx->max_dun), 8));
}

/*
 * Construct an inlinecrypt mapping:
 * <cipher> [<key>|:<key_size>:<logon>:<key_description>] <iv_offset> <dev_path> <start>
 *
 * This syntax matches dm-crypt's, but the set of supported functionality has
 * been stripped down.
 */
static int inlinecrypt_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
	struct inlinecrypt_ctx *ctx;
	const struct dm_inlinecrypt_cipher *cipher;
	u8 key_bytes[BLK_CRYPTO_MAX_ANY_KEY_SIZE];
	unsigned int dun_bytes;
	u64 start;
	char *key_arg;
	int err;

	if (argc < 5) {
		ti->error = "Not enough arguments";
		err = -EINVAL;
		goto out;
	}

	ctx = kzalloc_obj(*ctx);
	if (!ctx) {
		ti->error = "Out of memory";
		err = -ENOMEM;
		goto out;
	}
	ti->private = ctx;

	/* <cipher> */
	ctx->cipher_string = kstrdup(argv[0], GFP_KERNEL);
	if (!ctx->cipher_string) {
		ti->error = "Out of memory";
		err = -ENOMEM;
		goto bad;
	}
	cipher = lookup_cipher(ctx->cipher_string);
	if (!cipher) {
		ti->error = "Unsupported cipher";
		err = -EINVAL;
		goto bad;
	}

	/* <key> */
	key_arg = argv[1];
	err = get_key_size(&key_arg);
	if (err < 0) {
		ti->error = "Cannot parse key size";
		goto bad;
	}
	ctx->key_size = err;

	err = inlinecrypt_get_key(key_arg, key_bytes, ctx->key_size);
	if (err) {
		ti->error = "Malformed key string";
		goto bad;
	}

	if (key_arg[0] == ':') {
		ctx->key_ref = kstrdup(key_arg + 1, GFP_KERNEL);
		if (!ctx->key_ref) {
			ti->error = "Out of memory";
			err = -ENOMEM;
			goto bad;
		}
	}

	/* <iv_offset> */
	if (inlinecrypt_parse_u64(argv[2], &ctx->iv_offset)) {
		ti->error = "Invalid iv_offset sector";
		err = -EINVAL;
		goto bad;
	}

	/* <dev_path> */
	err = dm_get_device(ti, argv[3], dm_table_get_mode(ti->table),
			    &ctx->dev);
	if (err) {
		ti->error = "Device lookup failed";
		goto bad;
	}

	/* <start> */
	if (inlinecrypt_parse_u64(argv[4], &start) ||
	    start != (sector_t)start) {
		ti->error = "Invalid start sector";
		err = -EINVAL;
		goto bad;
	}
	ctx->start = start;

	/* optional arguments */
	ctx->sector_size = SECTOR_SIZE;
	ctx->key_type = BLK_CRYPTO_KEY_TYPE_RAW;
	if (argc > 5) {
		err = inlinecrypt_ctr_optional(ti, argc - 5, &argv[5]);
		if (err)
			goto bad;
	}
	ctx->sector_bits = ilog2(ctx->sector_size);
	if (ti->len & ((ctx->sector_size >> SECTOR_SHIFT) - 1)) {
		ti->error = "Device size is not a multiple of sector_size";
		err = -EINVAL;
		goto bad;
	}
	if (ctx->iv_offset & ((ctx->sector_size >> SECTOR_SHIFT) - 1)) {
		ti->error = "Wrong alignment of iv_offset sector";
		err = -EINVAL;
		goto bad;
	}

	dun_bytes = inlinecrypt_dun_bytes(ctx, ti->len);
	if (!dun_bytes) {
		ti->error = "Invalid IV sector range";
		err = -EINVAL;
		goto bad;
	}

	if (ctx->key_type == BLK_CRYPTO_KEY_TYPE_HW_WRAPPED) {
		ctx->holds_wrapped =
			inlinecrypt_hold_wrapped(&inlinecrypt_wrapped_keys);
		if (!ctx->holds_wrapped) {
			ti->error = "No hardware-wrapped keys during hibernation";
			err = -EBUSY;
			goto bad;
		}
	}

	err = blk_crypto_init_key(&ctx->key, key_bytes, ctx->key_size,
				  ctx->key_type, cipher->mode_num,
				  dun_bytes, ctx->sector_size,
				  BLK_CRYPTO_CFG_ALLOW_HW);
	if (err) {
		ti->error = "Error initializing blk-crypto key";
		goto bad;
	}

	err = blk_crypto_start_using_key(ctx->dev->bdev, &ctx->key);
	if (err) {
		ti->error = "Error starting to use blk-crypto";
		goto bad;
	}

	ti->num_flush_bios = 1;

	err = 0;
	goto out;

bad:
	inlinecrypt_dtr(ti);
out:
	/* Wipe the original token, including any keyring size prefix. */
	if (argc > 1)
		memzero_explicit(argv[1], strlen(argv[1]));
	memzero_explicit(key_bytes, sizeof(key_bytes));
	return err;
}

static int inlinecrypt_map(struct dm_target *ti, struct bio *bio)
{
	const struct inlinecrypt_ctx *ctx = ti->private;
	sector_t sector_in_target;
	u64 dun[BLK_CRYPTO_DUN_ARRAY_SIZE] = {};

	bio_set_dev(bio, ctx->dev->bdev);

	/*
	 * If the bio is a device-level request which doesn't target a specific
	 * sector, there's nothing more to do.
	 */
	if (bio_sectors(bio) == 0)
		return DM_MAPIO_REMAPPED;

	/*
	 * The bio should never have an encryption context already, since
	 * dm-inlinecrypt doesn't pass through any inline encryption
	 * capabilities to the layer above it.
	 */
	if (WARN_ON_ONCE(bio_has_crypt_ctx(bio)))
		return DM_MAPIO_KILL;

	/* Map the bio's sector to the underlying device. (512-byte sectors) */
	sector_in_target = dm_target_offset(ti, bio->bi_iter.bi_sector);
	bio->bi_iter.bi_sector = ctx->start + sector_in_target;
	/*
	 * If the bio doesn't have any data (e.g. if it's a DISCARD request),
	 * there's nothing more to do.
	 */
	if (!bio_has_data(bio))
		return DM_MAPIO_REMAPPED;

	/* Calculate the DUN and enforce data-unit (crypto sector) alignment. */
	dun[0] = ctx->iv_offset + sector_in_target; /* 512-byte sectors */
	if (dun[0] & ((ctx->sector_size >> SECTOR_SHIFT) - 1))
		return DM_MAPIO_KILL;
	dun[0] >>= ctx->sector_bits - SECTOR_SHIFT; /* crypto sectors */

	/*
	 * This check isn't necessary as we should have calculated max_dun
	 * correctly, but be safe.
	 */
	if (WARN_ON_ONCE(dun[0] > ctx->max_dun))
		return DM_MAPIO_KILL;

	bio_crypt_set_ctx(bio, &ctx->key, dun, GFP_NOIO);

	/*
	 * Since we've added an encryption context to the bio and
	 * blk-crypto-fallback may be needed to process it, it's necessary to
	 * use the fallback-aware bio submission code rather than
	 * unconditionally returning DM_MAPIO_REMAPPED.
	 *
	 * To get the correct accounting for a dm target in the case where
	 * __blk_crypto_submit_bio() doesn't take ownership of the bio (returns
	 * true), call __blk_crypto_submit_bio() directly and return
	 * DM_MAPIO_REMAPPED in that case, rather than relying on
	 * blk_crypto_submit_bio() which calls submit_bio() in that case.
	 *
	 * TODO: blk-crypto fallback write slow-path currently double-accounts
	 * IO in vmstat, as encrypted bios are submitted via submit_bio().
	 * This does not affect data correctness. Consider fixing this if
	 * a cleaner accounting model for derived bios is introduced.
	 */
	if (__blk_crypto_submit_bio(bio))
		return DM_MAPIO_REMAPPED;
	return DM_MAPIO_SUBMITTED;
}

static void inlinecrypt_status(struct dm_target *ti, status_type_t type,
			       unsigned int status_flags, char *result,
			       unsigned int maxlen)
{
	const struct inlinecrypt_ctx *ctx = ti->private;
	unsigned int i, sz = 0;
	int num_feature_args = 0;

	switch (type) {
	case STATUSTYPE_INFO:
	case STATUSTYPE_IMA:
		result[0] = '\0';
		break;

	case STATUSTYPE_TABLE:
		DMEMIT("%s ", ctx->cipher_string);
		if (ctx->key_ref) {
			DMEMIT(":%u:%s", ctx->key_size, ctx->key_ref);
		} else {
			for (i = 0; i < ctx->key.size; i++)
				DMEMIT("%02x", ctx->key.bytes[i]);
		}
		DMEMIT(" %llu %s %llu", ctx->iv_offset, ctx->dev->name, ctx->start);
		num_feature_args += ctx->key_type == BLK_CRYPTO_KEY_TYPE_HW_WRAPPED;
		num_feature_args += !!ti->num_discard_bios;
		if (ctx->sector_size != SECTOR_SIZE)
			num_feature_args += 2;
		if (num_feature_args != 0) {
			DMEMIT(" %d", num_feature_args);
			if (ctx->key_type == BLK_CRYPTO_KEY_TYPE_HW_WRAPPED)
				DMEMIT(" keytype:hw-wrapped");
			if (ti->num_discard_bios)
				DMEMIT(" allow_discards");
			if (ctx->sector_size != SECTOR_SIZE) {
				DMEMIT(" sector_size:%u", ctx->sector_size);
				DMEMIT(" iv_large_sectors");
			}
		}
		break;
	}
}

static int inlinecrypt_prepare_ioctl(struct dm_target *ti,
				     struct block_device **bdev, unsigned int cmd,
				     unsigned long arg, bool *forward)
{
	const struct inlinecrypt_ctx *ctx = ti->private;
	const struct dm_dev *dev = ctx->dev;

	*bdev = dev->bdev;

	/* Only pass ioctls through if the device sizes match exactly. */
	return ctx->start != 0 || ti->len != bdev_nr_sectors(dev->bdev);
}

static int inlinecrypt_iterate_devices(struct dm_target *ti,
				       iterate_devices_callout_fn fn,
				       void *data)
{
	const struct inlinecrypt_ctx *ctx = ti->private;

	return fn(ti, ctx->dev, ctx->start, ti->len, data);
}

#ifdef CONFIG_BLK_DEV_ZONED
static int inlinecrypt_report_zones(struct dm_target *ti,
				    struct dm_report_zones_args *args,
				    unsigned int nr_zones)
{
	const struct inlinecrypt_ctx *ctx = ti->private;

	return dm_report_zones(ctx->dev->bdev, ctx->start,
			ctx->start + dm_target_offset(ti, args->next_sector),
			args, nr_zones);
}
#else
#define inlinecrypt_report_zones NULL
#endif

static void inlinecrypt_io_hints(struct dm_target *ti,
				 struct queue_limits *limits)
{
	const struct inlinecrypt_ctx *ctx = ti->private;
	const unsigned int sector_size = ctx->sector_size;

	limits->logical_block_size =
		max_t(unsigned int, limits->logical_block_size, sector_size);
	limits->physical_block_size =
		max_t(unsigned int, limits->physical_block_size, sector_size);
	limits->io_min = max_t(unsigned int, limits->io_min, sector_size);
	limits->dma_alignment = limits->logical_block_size - 1;
}

static struct target_type inlinecrypt_target = {
	.name			= "inlinecrypt",
	.version		= {1, 0, 1},
	/*
	 * Do not set DM_TARGET_PASSES_CRYPTO, since dm-inlinecrypt consumes the
	 * crypto capability itself.
	 */
	.features		= DM_TARGET_ZONED_HM,
	.module			= THIS_MODULE,
	.ctr			= inlinecrypt_ctr,
	.dtr			= inlinecrypt_dtr,
	.map			= inlinecrypt_map,
	.status			= inlinecrypt_status,
	.prepare_ioctl		= inlinecrypt_prepare_ioctl,
	.iterate_devices	= inlinecrypt_iterate_devices,
	.report_zones		= inlinecrypt_report_zones,
	.io_hints		= inlinecrypt_io_hints,
};

static int __init dm_inlinecrypt_init(void)
{
	int err;

	err = register_pm_notifier(&inlinecrypt_wrapped_keys.nb);
	if (err)
		return err;
	err = dm_register_target(&inlinecrypt_target);
	if (err)
		unregister_pm_notifier(&inlinecrypt_wrapped_keys.nb);
	return err;
}
module_init(dm_inlinecrypt_init);

static void __exit dm_inlinecrypt_exit(void)
{
	dm_unregister_target(&inlinecrypt_target);
	unregister_pm_notifier(&inlinecrypt_wrapped_keys.nb);
}
module_exit(dm_inlinecrypt_exit);

#ifdef CONFIG_DM_INLINECRYPT_KUNIT_TEST
#include "dm-inlinecrypt-kunit.c"
#endif

MODULE_AUTHOR("Eric Biggers <ebiggers@google.com>");
MODULE_AUTHOR("Linlin Zhang <linlin.zhang@oss.qualcomm.com>");
MODULE_DESCRIPTION(DM_NAME " target for inline encryption");
MODULE_LICENSE("GPL");
