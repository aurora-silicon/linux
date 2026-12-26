// SPDX-License-Identifier: GPL-2.0-only
/*
 * sepsim - a stand-in for the Secure Enclave and the storage controller, to
 * run aurora-sep-luks and the kernel's side of it in a virtual machine.
 *
 * The enclave makes records that are HMACs under a made-up fused key (uid=
 * picks the Mac). /dev/sepsim0 is a RAM disk that takes only hardware-wrapped
 * keys, and ciphers each 4 KiB unit with AES-256-XTS under the DUN of its bio.
 * What the enclave hands out is the key masked with random bytes that change
 * whenever this module is loaded, as the real ones change with every boot.
 *
 * For tests only: nothing here is secret.
 */
#include <crypto/sha2.h>
#include <crypto/skcipher.h>
#include <linux/apple-sep-fv.h>
#include <linux/blk-crypto-profile.h>
#include <linux/blkdev.h>
#include <linux/module.h>
#include <linux/random.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "shim.h"

#define UNIT		4096U
#define KEY		APPLE_SEP_FV_OPAQUE_KEY_SIZE
#define KEK_LEN		300
#define VEK_LEN		346
#define TAG		SHA256_DIGEST_SIZE

static unsigned int size_mb = 128;
module_param(size_mb, uint, 0444);
static unsigned int uid = 1;
module_param(uid, uint, 0444);
static bool frozen;	/* no new keys, as with read-only xART storage */
module_param(frozen, bool, 0644);
static int busy;	/* answer this many requests as if still starting */
module_param(busy, int, 0644);
static int creates, unwraps, refusals, evictions;
module_param(creates, int, 0444);
module_param(unwraps, int, 0444);
module_param(refusals, int, 0444);
module_param(evictions, int, 0444);
static ulong crypt_units, plain_units, discard_units;
module_param(crypt_units, ulong, 0444);
module_param(plain_units, ulong, 0444);
module_param(discard_units, ulong, 0444);

static u8 mask[KEY];

/* --------------------------------------------------------------- the enclave */

/* A record's last bytes authenticate the rest, for what it was made from. */
static void tag(const u8 *record, size_t len, const u8 *from, size_t from_len, u8 *out)
{
	struct hmac_sha256_ctx ctx;

	hmac_sha256_init_usingrawkey(&ctx, (const u8 *)&uid, sizeof(uid));
	hmac_sha256_update(&ctx, record, len - TAG);
	hmac_sha256_update(&ctx, from, from_len);
	hmac_sha256_final(&ctx, out);
}

static bool starting(void)
{
	if (!busy)
		return false;
	busy--;
	return true;
}

static int sim_new_sealed(void *context, const u8 binding[16], const u8 *secret,
			  size_t secret_len, u8 *kek, size_t *kek_len, u8 *vek, size_t *vek_len)
{
	if (starting())
		return -EAGAIN;
	if (frozen)
		return -EROFS;
	creates++;
	get_random_bytes(kek, KEK_LEN);
	memcpy(kek, binding, 16);
	tag(kek, KEK_LEN, secret, secret_len, kek + KEK_LEN - TAG);
	get_random_bytes(vek, VEK_LEN);
	memcpy(vek, binding, 16);
	tag(vek, VEK_LEN, kek, KEK_LEN, vek + VEK_LEN - TAG);
	*kek_len = KEK_LEN;
	*vek_len = VEK_LEN;
	return 0;
}

static int sim_unwrap(void *context, const u8 *secret, size_t secret_len, const u8 *kek,
		      size_t kek_len, const u8 *vek, size_t vek_len, struct apple_sep_fv_key *key)
{
	u8 want[TAG];

	if (starting())
		return -EAGAIN;
	unwraps++;
	if (kek_len != KEK_LEN || vek_len != VEK_LEN)
		goto refuse;
	tag(kek, KEK_LEN, secret, secret_len, want);
	if (memcmp(want, kek + KEK_LEN - TAG, TAG))
		goto refuse;
	tag(vek, VEK_LEN, kek, KEK_LEN, want);
	if (memcmp(want, vek + VEK_LEN - TAG, TAG))
		goto refuse;
	for (u8 half = 0; half < 2; half++) {
		struct sha256_ctx ctx;

		sha256_init(&ctx);
		sha256_update(&ctx, &half, 1);
		sha256_update(&ctx, (const u8 *)&uid, sizeof(uid));
		sha256_update(&ctx, vek, vek_len);
		sha256_final(&ctx, key->opaque + 32 * half);
	}
	for (int i = 0; i < KEY; i++)
		key->opaque[i] ^= mask[i];
	return 0;
refuse:
	refusals++;
	return -EACCES;
}

/* The rest of the interface is for APFS. */
static int no_media(void *c, const u8 *w, size_t l, u32 p, struct apple_sep_fv_key *k)
{
	return -EOPNOTSUPP;
}

static int no_load(void *c, const u8 *u, const u8 *s, size_t sl, const u8 *r, size_t rl,
		   const u8 *v, size_t vl)
{
	return -EOPNOTSUPP;
}

static int no_unload(void *c, const u8 *u, const u8 *v, size_t vl)
{
	return -EOPNOTSUPP;
}

static int no_file(void *c, const u8 *u, u32 p, const u8 *e, size_t el, const u8 *k, size_t kl,
		   struct apple_sep_fv_key *key)
{
	return -EOPNOTSUPP;
}

static int no_new_file(void *c, const u8 *u, u32 p, u64 id, u16 rev,
		       struct apple_sep_fv_new_file_key *key)
{
	return -EOPNOTSUPP;
}

static int no_new_volume(void *c, const u8 *u, u8 *r, size_t *l)
{
	return -EOPNOTSUPP;
}

static int no_retire(void *c, const u8 *u, const u8 *r, size_t l)
{
	return -EOPNOTSUPP;
}

static int no_new_media(void *c, const u8 *u, u8 *w)
{
	return -EOPNOTSUPP;
}

static const struct sep_fv_ops sim_ops = {
	.unwrap_media_key	= no_media,
	.unwrap_volume_key	= sim_unwrap,
	.load_class_keys	= no_load,
	.unload_class_keys	= no_unload,
	.unwrap_file_key	= no_file,
	.new_file_key		= no_new_file,
	.new_volume_key		= no_new_volume,
	.retire_volume_key	= no_retire,
	.new_media_key		= no_new_media,
	.new_sealed_volume_key	= sim_new_sealed,
};

/* ------------------------------------------------------------------ the disk */

static struct gendisk *disk;
static struct blk_crypto_profile *profile;
static struct crypto_sync_skcipher *tfm;
static DEFINE_MUTEX(tfm_lock);
static u8 *media;

static int sim_cipher(const struct bio_crypt_ctx *bc, const u8 *from, u8 *to, size_t len,
		      bool encrypt)
{
	SYNC_SKCIPHER_REQUEST_ON_STACK(req, tfm);
	u64 dun = bc->bc_dun[0];
	u8 key[KEY];
	int err;

	for (int i = 0; i < KEY; i++)
		key[i] = bc->bc_key->bytes[i] ^ mask[i];
	mutex_lock(&tfm_lock);
	err = crypto_sync_skcipher_setkey(tfm, key, KEY);
	skcipher_request_set_callback(req, 0, NULL, NULL);
	for (size_t at = 0; at < len && !err; at += UNIT, dun++) {
		__le64 iv[2] = { cpu_to_le64(dun) };
		struct scatterlist src, dst;

		sg_init_table(&src, 1);
		sg_set_page(&src, vmalloc_to_page(from + at), UNIT, offset_in_page(from + at));
		sg_init_table(&dst, 1);
		sg_set_page(&dst, vmalloc_to_page(to + at), UNIT, offset_in_page(to + at));
		skcipher_request_set_crypt(req, &src, &dst, UNIT, iv);
		err = encrypt ? crypto_skcipher_encrypt(req) : crypto_skcipher_decrypt(req);
	}
	skcipher_request_zero(req);
	mutex_unlock(&tfm_lock);
	return err;
}

static blk_status_t sim_transfer(struct bio *bio)
{
	const struct bio_crypt_ctx *bc = bio->bi_crypt_context;
	u64 offset = bio->bi_iter.bi_sector << SECTOR_SHIFT;
	size_t len = bio->bi_iter.bi_size, at = 0;
	struct bvec_iter iter;
	struct bio_vec bv;
	int err = 0;
	u8 *buf;

	if (bio_op(bio) == REQ_OP_DISCARD) {
		memset(media + offset, 0, len);
		discard_units += len / UNIT;
		return BLK_STS_OK;
	}
	if (bio_op(bio) != REQ_OP_READ && bio_op(bio) != REQ_OP_WRITE)
		return BLK_STS_NOTSUPP;
	if (bc && (WARN_ON_ONCE(bc->bc_key->crypto_cfg.key_type !=
				BLK_CRYPTO_KEY_TYPE_HW_WRAPPED) ||
		   WARN_ON_ONCE(bc->bc_key->size != KEY) ||
		   WARN_ON_ONCE(bc->bc_dun[1] | bc->bc_dun[2] | bc->bc_dun[3]) ||
		   WARN_ON_ONCE(!IS_ALIGNED(offset | len, UNIT))))
		return BLK_STS_IOERR;
	buf = __vmalloc(len, GFP_NOIO);
	if (!buf)
		return BLK_STS_RESOURCE;
	if (op_is_write(bio_op(bio))) {
		bio_for_each_segment(bv, bio, iter) {
			memcpy_from_bvec(buf + at, &bv);
			at += bv.bv_len;
		}
		if (bc)
			err = sim_cipher(bc, buf, media + offset, len, true);
		else
			memcpy(media + offset, buf, len);
	} else {
		if (bc)
			err = sim_cipher(bc, media + offset, buf, len, false);
		else
			memcpy(buf, media + offset, len);
		bio_for_each_segment(bv, bio, iter) {
			memcpy_to_bvec(&bv, buf + at);
			at += bv.bv_len;
		}
	}
	vfree(buf);
	if (bc)
		crypt_units += len / UNIT;
	else
		plain_units += len / UNIT;
	return err ? BLK_STS_IOERR : BLK_STS_OK;
}

static void sim_submit_bio(struct bio *bio)
{
	if (bio->bi_iter.bi_size)
		bio->bi_status = sim_transfer(bio);
	bio_endio(bio);
}

static int sim_evict(struct blk_crypto_profile *p, const struct blk_crypto_key *key,
		     unsigned int slot)
{
	evictions++;
	return 0;
}

static const struct block_device_operations sim_fops = {
	.owner		= THIS_MODULE,
	.submit_bio	= sim_submit_bio,
};

static int __init sepsim_init(void)
{
	struct queue_limits lim = {
		.logical_block_size	= UNIT,
		.physical_block_size	= UNIT,
		.max_hw_sectors		= 2048,
		.max_segments		= BIO_MAX_VECS,
		.dma_alignment		= 3,
		.max_hw_discard_sectors	= UINT_MAX >> SECTOR_SHIFT,
		.discard_granularity	= UNIT,
		.features		= BLK_FEAT_WRITE_CACHE | BLK_FEAT_FUA,
	};
	int err = -ENOMEM;

	get_random_bytes(mask, sizeof(mask));
	media = vzalloc((size_t)size_mb << 20);
	/* It holds a lock class key, which lockdep wants in allocated memory. */
	profile = kzalloc_obj(*profile, GFP_KERNEL);
	if (!media || !profile)
		goto free;
	tfm = crypto_alloc_sync_skcipher("xts(aes)", 0, 0);
	if (IS_ERR(tfm)) {
		err = PTR_ERR(tfm);
		goto free;
	}
	disk = blk_alloc_disk(&lim, NUMA_NO_NODE);
	if (IS_ERR(disk)) {
		err = PTR_ERR(disk);
		goto free_tfm;
	}
	disk->fops = &sim_fops;
	strscpy(disk->disk_name, "sepsim0", DISK_NAME_LEN);
	set_capacity(disk, (sector_t)size_mb << (20 - SECTOR_SHIFT));
	err = blk_crypto_profile_init(profile, 0);
	if (err)
		goto put_disk;
	profile->ll_ops.keyslot_evict = sim_evict;
	profile->max_dun_bytes_supported = sizeof(u64);
	profile->key_types_supported = BLK_CRYPTO_KEY_TYPE_HW_WRAPPED;
	profile->modes_supported[BLK_ENCRYPTION_MODE_AES_256_XTS] = UNIT;
	blk_crypto_register(profile, disk->queue);
	err = sep_fv_register_v2(profile, &sim_ops);
	if (err)
		goto destroy_profile;
	err = add_disk(disk);
	if (!err)
		return 0;
	sep_fv_unregister_v2(profile);
destroy_profile:
	blk_crypto_profile_destroy(profile);
put_disk:
	put_disk(disk);
free_tfm:
	crypto_free_sync_skcipher(tfm);
free:
	kfree(profile);
	vfree(media);
	return err;
}
module_init(sepsim_init);

static void __exit sepsim_exit(void)
{
	sep_fv_unregister_v2(profile);
	del_gendisk(disk);
	put_disk(disk);
	blk_crypto_profile_destroy(profile);
	crypto_free_sync_skcipher(tfm);
	kfree(profile);
	vfree(media);
}
module_exit(sepsim_exit);

MODULE_DESCRIPTION("Pretend Secure Enclave and inline-encrypting disk, for tests");
MODULE_LICENSE("GPL");
