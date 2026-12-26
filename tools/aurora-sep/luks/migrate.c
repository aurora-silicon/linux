// SPDX-License-Identifier: GPL-2.0-only
/*
 * Crash-safe in-place migration between Software LUKS2 (aes-xts-plain64) and
 * FileVault SEP ANS (aurora_sep_ans-xts-plain64), plus one-pass crash-safe
 * plaintext <-> SEP ANS encryption and decryption.
 *
 * Copyright 2026 Dj
 *
 * Crash-safety guarantees:
 *  - Ping-pong double-buffered 4 KiB checkpoints (Copy A / Copy B), each
 *    protected by SHA-256 and a strictly monotonic sequence number.
 *  - For SW <-> ANS in-place migration, the active hotzone chunk is backed up
 *    in ciphertext (never plaintext!) inside unused LUKS2 keyslot slack before
 *    any sector of that chunk is overwritten in place.
 *  - Target keys stored in checkpoints for resume are AES-256-GCM wrapped
 *    under HKDF(source_key); no plaintext key ever touches disk.
 *  - The active LUKS2 header is stamped with mandatory requirement
 *    "aurora-migrate-in-progress" before the first chunk write so neither
 *    cryptsetup nor aurora-sep-luks can accidentally mount a half-migrated
 *    volume.
 *  - The complete target LUKS2 header + keyslot 0 is staged in the journal
 *    before offset 0 is overwritten, so even a power cut mid-header-commit is
 *    fully recoverable via `aurora-sep-luks migrate --resume`.
 */

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "common.h"
#include "header.h"
#include "kernel.h"
#include "migrate.h"
#include "record.h"

#define MIGRATE_MAGIC		"AURMIGR1"
#define ANCHOR_MAGIC		"AURMIGA1"
#define MIGRATE_VERSION		1U

#define CP_SIZE			4096U
#define ANCHOR_SIZE		4096U
#define SRC_HDR_MAX		65536U
#define TARGET_HDR_MAX		(512U << 10)

#define J_OFF_CP_A		0ULL
#define J_OFF_CP_B		4096ULL
#define J_OFF_SRC_HDR		8192ULL
#define J_OFF_TARGET_HDR	(J_OFF_SRC_HDR + SRC_HDR_MAX)		/* 73728 */
#define J_OFF_HOTZONE		(J_OFF_TARGET_HDR + TARGET_HDR_MAX)	/* 598016 */

#define CHUNK_DEFAULT		(1U << 20)	/* 1 MiB */
#define CHUNK_MID		(512U << 10)
#define CHUNK_MIN		(256U << 10)

enum migrate_mode {
	MODE_SW_TO_ANS = 1,
	MODE_ANS_TO_SW = 2,
	MODE_PLAIN_TO_ANS = 3,
	MODE_ANS_TO_PLAIN = 4,
	MODE_SW_TO_PLAIN = 5,
};

enum migrate_state {
	STATE_INIT = 1,
	STATE_MOVED_FIRST_16M = 2,
	STATE_BETWEEN_CHUNKS = 3,
	STATE_IN_CHUNK = 4,
	STATE_FINALIZING_FIRST_16M = 5,
	STATE_WIPE_TAIL = 6,
	STATE_COMMIT_HEADER = 7,
	STATE_DONE = 8,
	STATE_RESTORE_SUPERS = 9,
};

struct migrate_checkpoint {
	uint8_t magic[8];
	uint32_t version;
	uint32_t mode;
	uint32_t state;
	uint32_t chunk_size;
	uint64_t seq;
	uint64_t data_offset;
	uint64_t data_size;
	uint64_t plain_size;
	uint64_t moved_offset;
	uint64_t journal_base;
	uint64_t sw_iv_tweak;
	uint64_t next_offset;
	uint64_t hotzone_offset;
	uint32_t hotzone_len;
	uint32_t sw_sector_size;
	uint32_t sw_key_size;
	uint32_t src_hdr_len;
	uint32_t target_hdr_len;
	uint32_t wrapped_key_len;
	uint32_t ans_record_len;
	uint32_t pbkdf2_iterations;
	uint8_t hotzone_sha256[32];
	uint8_t target_hdr_sha256[32];
	uint8_t wrapped_key_nonce[12];
	uint8_t wrapped_key_tag[16];
	uint8_t wrapped_key_ct[64];
	uint8_t ans_record[APPLE_SEP_ANS_RECORD_MAX];
	char uuid[40];
	uint8_t btrfs_mirrors;
	uint8_t reserved[CP_SIZE - 1 - 8 - 4 * 4 - 9 * 8 - 8 * 4 - 32 - 32 - 12 - 16 - 64 -
			 APPLE_SEP_ANS_RECORD_MAX - 40 - 32];
	uint8_t checksum[32];
};

_Static_assert(sizeof(struct migrate_checkpoint) == CP_SIZE,
	       "migrate_checkpoint must be 4096 bytes");

struct migrate_anchor {
	uint8_t magic[8];
	uint32_t version;
	uint32_t reserved0;
	uint64_t journal_base;
	uint64_t data_offset;
	uint8_t reserved[ANCHOR_SIZE - 8 - 8 - 16 - 32];
	uint8_t checksum[32];
};

_Static_assert(sizeof(struct migrate_anchor) == ANCHOR_SIZE,
	       "migrate_anchor must be 4096 bytes");

/* ----------------------------------------------------- mock fault injection */

#ifdef AURORA_SEP_LUKS_MOCK
static void maybe_fault(const char *tag, uint64_t index, int raw_fd,
			uint64_t corrupt_off, size_t corrupt_len)
{
	const char *spec = getenv("AURORA_TEST_FAULT");
	char want[128];

	if (!spec || !*spec)
		return;
	snprintf(want, sizeof(want), "%s:%" PRIu64, tag, index);
	if (strcmp(spec, tag) && strcmp(spec, want))
		return;
	if (raw_fd >= 0 && corrupt_len) {
		size_t n = corrupt_len >= 4096 ? (corrupt_len & ~(size_t)4095) : 4096;
		void *mem = NULL;

		if (!posix_memalign(&mem, 4096, n)) {
			uint8_t *junk = mem;

			for (size_t i = 0; i < n; i++)
				junk[i] = (uint8_t)(0xA5 ^ (i & 0xff));
			(void)write_all(raw_fd, junk, n, (off_t)corrupt_off);
			(void)fdatasync(raw_fd);
			free(junk);
		}
	}
	_exit(99);
}
#else
static inline void maybe_fault(const char *tag, uint64_t index, int raw_fd,
			       uint64_t corrupt_off, size_t corrupt_len)
{
	(void)tag;
	(void)index;
	(void)raw_fd;
	(void)corrupt_off;
	(void)corrupt_len;
}
#endif

/* ----------------------------------------------------------- crypto helpers */

static bool sha256_buf(const void *data, size_t len, uint8_t out[32])
{
	unsigned int out_len = 0;

	return EVP_Digest(data, len, out, &out_len, EVP_sha256(), NULL) == 1 &&
	       out_len == 32;
}

static void *aligned_alloc_4k(size_t len)
{
	void *p = NULL;
	size_t aligned = (len + 4095U) & ~(size_t)4095U;

	if (!aligned)
		aligned = 4096;
	if (posix_memalign(&p, 4096, aligned))
		return NULL;
	memset(p, 0, aligned);
	return p;
}

/*
 * Software LUKS2 aes-xts-plain64 encryption/decryption.
 * LUKS2 plain64 always computes IV in 512-byte sector units:
 *   iv_sector = iv_tweak + (byte_offset / 512)
 * even when sector_size is 4096 (verified empirically against cryptsetup 2.8.8).
 */
static int sw_xts_crypt(const uint8_t *key, uint32_t key_size, uint32_t sector_size,
			uint64_t iv_tweak, uint64_t byte_off, bool encrypt,
			const uint8_t *in, uint8_t *out, size_t len)
{
	const EVP_CIPHER *cipher = key_size == 64 ? EVP_aes_256_xts() :
				   key_size == 32 ? EVP_aes_128_xts() : NULL;
	EVP_CIPHER_CTX *ctx;
	int ret = -EINVAL;

	if (!cipher || (sector_size != 512 && sector_size != 4096) ||
	    (byte_off % sector_size) || (len % sector_size))
		return -EINVAL;
	ctx = EVP_CIPHER_CTX_new();
	if (!ctx)
		return -ENOMEM;
	ret = -EIO;
	for (size_t pos = 0; pos < len; pos += sector_size) {
		uint64_t iv_sec = iv_tweak + ((byte_off + pos) / 512ULL);
		uint64_t le_sec = htole64(iv_sec);
		uint8_t iv[16] = {};
		int outl = 0;

		memcpy(iv, &le_sec, sizeof(le_sec));
		if (EVP_CipherInit_ex(ctx, cipher, NULL, key, iv, encrypt ? 1 : 0) != 1 ||
		    EVP_CIPHER_CTX_set_padding(ctx, 0) != 1 ||
		    EVP_CipherUpdate(ctx, out + pos, &outl, in + pos, (int)sector_size) != 1 ||
		    outl != (int)sector_size)
			goto out;
	}
	ret = 0;
out:
	EVP_CIPHER_CTX_free(ctx);
	return ret;
}

static bool derive_wrap_key(const uint8_t *src_key, size_t src_len, uint8_t out[32])
{
	static const uint8_t label[] = "aurora-sep-luks migrate key-wrap v1";
	unsigned int len = 0;

	return HMAC(EVP_sha256(), src_key, (int)src_len, label, sizeof(label),
		    out, &len) && len == 32;
}

static bool wrap_target_key(const uint8_t *src_key, size_t src_len,
			    const uint8_t *target_key, size_t target_len,
			    uint8_t nonce[12], uint8_t ct[64], uint8_t tag[16])
{
	uint8_t wrap_key[32];
	EVP_CIPHER_CTX *ctx = NULL;
	int outl = 0, finl = 0;
	bool ok = false;

	if (target_len > 64 ||
	    getrandom(nonce, 12, 0) != 12 ||
	    !derive_wrap_key(src_key, src_len, wrap_key))
		return false;
	ctx = EVP_CIPHER_CTX_new();
	if (ctx &&
	    EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
	    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, NULL) == 1 &&
	    EVP_EncryptInit_ex(ctx, NULL, NULL, wrap_key, nonce) == 1 &&
	    EVP_EncryptUpdate(ctx, ct, &outl, target_key, (int)target_len) == 1 &&
	    EVP_EncryptFinal_ex(ctx, ct + outl, &finl) == 1 &&
	    (size_t)(outl + finl) == target_len &&
	    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1)
		ok = true;
	EVP_CIPHER_CTX_free(ctx);
	OPENSSL_cleanse(wrap_key, sizeof(wrap_key));
	return ok;
}

static bool unwrap_target_key(const uint8_t *src_key, size_t src_len,
			      const uint8_t nonce[12], const uint8_t ct[64],
			      size_t target_len, const uint8_t tag[16],
			      uint8_t *target_out)
{
	uint8_t wrap_key[32];
	EVP_CIPHER_CTX *ctx = NULL;
	int outl = 0, finl = 0;
	bool ok = false;

	if (target_len > 64 || !derive_wrap_key(src_key, src_len, wrap_key))
		return false;
	ctx = EVP_CIPHER_CTX_new();
	if (ctx &&
	    EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
	    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, NULL) == 1 &&
	    EVP_DecryptInit_ex(ctx, NULL, NULL, wrap_key, nonce) == 1 &&
	    EVP_DecryptUpdate(ctx, target_out, &outl, ct, (int)target_len) == 1 &&
	    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, (void *)tag) == 1 &&
	    EVP_DecryptFinal_ex(ctx, target_out + outl, &finl) == 1 &&
	    (size_t)(outl + finl) == target_len)
		ok = true;
	EVP_CIPHER_CTX_free(ctx);
	OPENSSL_cleanse(wrap_key, sizeof(wrap_key));
	return ok;
}

/* ----------------------------------------------------- checkpoint & anchor */

static bool checkpoint_valid(const struct migrate_checkpoint *cp)
{
	uint8_t want[32];

	if (memcmp(cp->magic, MIGRATE_MAGIC, 8) ||
	    le32toh(cp->version) != MIGRATE_VERSION ||
	    !le64toh(cp->seq))
		return false;
	if (!sha256_buf(cp, offsetof(struct migrate_checkpoint, checksum), want))
		return false;
	return !CRYPTO_memcmp(want, cp->checksum, sizeof(want));
}

static bool checkpoint_write(int fd, uint64_t journal_base, struct migrate_checkpoint *cp)
{
	uint64_t next_seq = le64toh(cp->seq) + 1;
	uint64_t slot_off = (next_seq & 1ULL) ? J_OFF_CP_A : J_OFF_CP_B;
	uint8_t *buf = aligned_alloc_4k(CP_SIZE);
	bool ok = false;

	if (!buf)
		return false;
	memcpy(cp->magic, MIGRATE_MAGIC, 8);
	cp->version = htole32(MIGRATE_VERSION);
	cp->seq = htole64(next_seq);
	if (sha256_buf(cp, offsetof(struct migrate_checkpoint, checksum), cp->checksum)) {
		memcpy(buf, cp, CP_SIZE);
		ok = write_all(fd, buf, CP_SIZE, (off_t)(journal_base + slot_off)) &&
		     !fdatasync(fd);
	}
	free(buf);
	return ok;
}

static bool checkpoint_read_latest(int fd, uint64_t journal_base,
				   struct migrate_checkpoint *out)
{
	uint8_t *buf = aligned_alloc_4k(2 * CP_SIZE);
	struct migrate_checkpoint a, b;
	bool va = false, vb = false;

	if (!buf)
		return false;
	if (read_all(fd, buf, 2 * CP_SIZE, (off_t)journal_base)) {
		memcpy(&a, buf, CP_SIZE);
		memcpy(&b, buf + CP_SIZE, CP_SIZE);
		va = checkpoint_valid(&a);
		vb = checkpoint_valid(&b);
	}
	free(buf);
	if (!va && !vb)
		return false;
	if (va && (!vb || le64toh(a.seq) >= le64toh(b.seq)))
		*out = a;
	else
		*out = b;
	return true;
}

static bool anchor_valid(const struct migrate_anchor *a)
{
	uint8_t want[32];

	if (memcmp(a->magic, ANCHOR_MAGIC, 8) || le32toh(a->version) != MIGRATE_VERSION)
		return false;
	if (!sha256_buf(a, offsetof(struct migrate_anchor, checksum), want))
		return false;
	return !CRYPTO_memcmp(want, a->checksum, sizeof(want));
}

static bool anchor_write(int fd, uint64_t anchor_off, uint64_t journal_base,
			 uint64_t data_offset)
{
	struct migrate_anchor *a = aligned_alloc_4k(ANCHOR_SIZE);
	bool ok = false;

	if (!a)
		return false;
	memcpy(a->magic, ANCHOR_MAGIC, 8);
	a->version = htole32(MIGRATE_VERSION);
	a->journal_base = htole64(journal_base);
	a->data_offset = htole64(data_offset);
	if (sha256_buf(a, offsetof(struct migrate_anchor, checksum), a->checksum))
		ok = write_all(fd, (const uint8_t *)a, ANCHOR_SIZE, (off_t)anchor_off) &&
		     !fdatasync(fd);
	free(a);
	return ok;
}

static bool anchor_probe(int fd, uint64_t anchor_off, struct migrate_anchor *out)
{
	uint8_t *buf = aligned_alloc_4k(ANCHOR_SIZE);
	bool ok = false;

	if (!buf)
		return false;
	if (read_all(fd, buf, ANCHOR_SIZE, (off_t)anchor_off)) {
		memcpy(out, buf, ANCHOR_SIZE);
		ok = anchor_valid(out);
	}
	free(buf);
	return ok;
}

static bool zero_range(int fd, uint64_t off, uint64_t len)
{
	const size_t step = 256U << 10;
	uint8_t *zeroes = aligned_alloc_4k(step);
	bool ok = true;

	if (!zeroes)
		return false;
	while (len && ok) {
		size_t n = len < step ? (size_t)len : step;

		ok = write_all(fd, zeroes, n, (off_t)off);
		off += n;
		len -= n;
	}
	free(zeroes);
	return ok && !fdatasync(fd);
}

static int open_direct_raw(int orig_fd)
{
	int fd = open(fd_path(orig_fd).text, O_RDWR | O_CLOEXEC | O_DIRECT);

	if (fd < 0 && errno == EINVAL)
		fd = open(fd_path(orig_fd).text, O_RDWR | O_CLOEXEC);
	return fd;
}

static bool pick_journal_layout(uint64_t keyslots_end, uint64_t data_offset,
				uint64_t *journal_base_out, uint32_t *chunk_out)
{
	static const uint32_t chunks[] = { CHUNK_DEFAULT, CHUNK_MID, CHUNK_MIN };
	uint64_t start = (keyslots_end + 4095ULL) & ~4095ULL;

	if (data_offset <= start + ANCHOR_SIZE)
		return false;
	for (size_t i = 0; i < sizeof(chunks) / sizeof(*chunks); i++) {
		uint64_t need = J_OFF_HOTZONE + chunks[i] + ANCHOR_SIZE;

		if (data_offset - start >= need) {
			uint64_t jbase = (data_offset - ANCHOR_SIZE -
					  (J_OFF_HOTZONE + chunks[i])) & ~4095ULL;

			if (jbase >= start) {
				*journal_base_out = jbase;
				*chunk_out = chunks[i];
				return true;
			}
		}
	}
	return false;
}

/* Open a temporary ANS dm-inlinecrypt mapping on @disk using @key. */
static int open_temp_ans_map(const struct disk *disk, uint64_t data_offset,
			     uint64_t data_size, const char *uuid,
			     const struct apple_sep_ans_key *key, bool readonly,
			     char map_name[static 64])
{
	struct apple_sep_ans_load *load = crypt_safe_alloc(sizeof(*load));
	struct mapping map;
	uint32_t rnd = 0;
	char dm_uuid[128];
	int ret = -ENOMEM;

	if (!load)
		return ret;
	if (getrandom(&rnd, sizeof(rnd), 0) != (ssize_t)sizeof(rnd)) {
		ret = -errno;
		goto out;
	}
	snprintf(map_name, 64, "aurora-migrate-%d-%08x", (int)getpid(), rnd);
	snprintf(dm_uuid, sizeof(dm_uuid), UUID_PREFIX "MIGRATE-%s-%08x", uuid, rnd);
	ret = map_create(map_name, dm_uuid, &map);
	if (ret)
		goto out;
	memset(load, 0, sizeof(*load));
	load->key = *key;
	load->dm_major = map.major;
	load->dm_minor = map.minor;
	load->data_major = disk->major;
	load->data_minor = disk->minor;
	load->start = data_offset / 512ULL;
	load->sectors = data_size / 512ULL;
	load->flags = readonly ? APPLE_SEP_ANS_READONLY : 0;
	ret = ask_enclave(ENCLAVE_LOAD, load);
	if (!ret)
		ret = map_resume(map_name);
	if (ret)
		(void)map_remove(map_name);
out:
	crypt_safe_free(load);
	return ret;
}

/* Write the staged final header from journal to offset 0, block 0 last. */
static int commit_staged_header(const char *device, int raw_fd, uint64_t journal_base,
				struct migrate_checkpoint *cp)
{
	uint32_t hdr_len = le32toh(cp->target_hdr_len);
	uint64_t data_offset = le64toh(cp->data_offset);
	uint8_t *hdr = NULL;
	uint8_t got_sha[32];
	int ret = -EIO;

	if (!hdr_len || hdr_len > TARGET_HDR_MAX || (hdr_len % 4096U))
		return -EBADMSG;
	hdr = aligned_alloc_4k(hdr_len);
	if (!hdr)
		return -ENOMEM;
	if (!read_all(raw_fd, hdr, hdr_len, (off_t)(journal_base + J_OFF_TARGET_HDR))) {
		complain("%s: cannot read staged target header from journal", device);
		goto out;
	}
	if (!sha256_buf(hdr, hdr_len, got_sha) ||
	    CRYPTO_memcmp(got_sha, cp->target_hdr_sha256, 32)) {
		complain("%s: staged target header checksum mismatch", device);
		ret = -EBADMSG;
		goto out;
	}
	cp->state = htole32(STATE_COMMIT_HEADER);
	if (!checkpoint_write(raw_fd, journal_base, cp)) {
		complain("%s: cannot commit header checkpoint", device);
		goto out;
	}
	maybe_fault("mid_header_commit", 0, raw_fd, 0, 4096);
	if (!write_header_buf(device, raw_fd, hdr, hdr_len))
		goto out;
	/* Clear residual old keyslots and the journal region cleanly. */
	if (data_offset > hdr_len &&
	    !zero_range(raw_fd, hdr_len, data_offset - hdr_len)) {
		complain("%s: cannot wipe migration journal", device);
		goto out;
	}
	disk_flush_cache(raw_fd);
	ret = 0;
out:
	free(hdr);
	return ret;
}

static bool confirm_migrate(const char *device, const char *desc)
{
	char answer[8] = "";

	fprintf(stderr, "This will %s on %s in place. Type YES to go on: ", desc, device);
	return fgets(answer, sizeof(answer), stdin) && !strcmp(answer, "YES\n");
}

/* ------------------------------------------- SW <-> ANS core chunk executor */

static int run_sw_ans_chunks(const char *device, int io_raw_fd, const struct disk *disk,
			     struct migrate_checkpoint *cp,
			     const uint8_t *sw_key, uint32_t sw_key_size,
			     const struct apple_sep_ans_key *ans_key)
{
	uint32_t mode = le32toh(cp->mode);
	uint64_t data_offset = le64toh(cp->data_offset);
	uint64_t data_size = le64toh(cp->data_size);
	uint64_t journal_base = le64toh(cp->journal_base);
	uint32_t chunk_size = le32toh(cp->chunk_size);
	uint32_t sw_sector_size = le32toh(cp->sw_sector_size);
	uint64_t sw_iv_tweak = le64toh(cp->sw_iv_tweak);
	char map_name[64] = "";
	struct map_io *ans_io = NULL;
	uint8_t *buf_ct = aligned_alloc_4k(chunk_size);
	uint8_t *buf_pt = aligned_alloc_4k(chunk_size);
	int ret = -ENOMEM;

	if (!buf_ct || !buf_pt)
		goto out;

	ret = open_temp_ans_map(disk, data_offset, data_size, cp->uuid, ans_key,
				mode == MODE_ANS_TO_SW, map_name);
	if (ret) {
		complain("%s: cannot open temporary ANS mapping: %s", device, why(ret));
		goto out;
	}
	ret = map_io_open(map_name, io_raw_fd, data_offset, data_size,
			  mode == MODE_ANS_TO_SW, &ans_io);
	if (ret) {
		complain("%s: cannot open I/O on %s: %s", device, map_name, strerror(-ret));
		goto out_map;
	}

	/* Recover an interrupted hotzone chunk first, if power cut mid-chunk. */
	if (le32toh(cp->state) == STATE_IN_CHUNK) {
		uint64_t hz_off = le64toh(cp->hotzone_offset);
		uint32_t hz_len = le32toh(cp->hotzone_len);
		uint8_t sha[32];

		if (!hz_len || hz_len > chunk_size || (hz_len % 4096U) ||
		    hz_off + hz_len > data_size) {
			complain("%s: invalid hotzone metadata in checkpoint", device);
			ret = -EBADMSG;
			goto out_io;
		}
		if (!read_all(io_raw_fd, buf_ct, hz_len,
			      (off_t)(journal_base + J_OFF_HOTZONE)) ||
		    !sha256_buf(buf_ct, hz_len, sha) ||
		    CRYPTO_memcmp(sha, cp->hotzone_sha256, 32)) {
			complain("%s: hotzone journal backup failed SHA-256 verification", device);
			ret = -EBADMSG;
			goto out_io;
		}
		if (mode == MODE_SW_TO_ANS) {
			ret = sw_xts_crypt(sw_key, sw_key_size, sw_sector_size, sw_iv_tweak,
					   hz_off, false, buf_ct, buf_pt, hz_len);
			if (ret || map_io_pwrite(ans_io, buf_pt, hz_len, hz_off) != (ssize_t)hz_len ||
			    map_io_sync(ans_io)) {
				complain("%s: failed replaying SW->ANS hotzone at %" PRIu64,
					 device, hz_off);
				ret = ret ?: -EIO;
				goto out_io;
			}
		} else {
			if (!write_all(io_raw_fd, buf_ct, hz_len,
				       (off_t)(data_offset + hz_off)) ||
			    fdatasync(io_raw_fd)) {
				complain("%s: failed replaying ANS->SW hotzone at %" PRIu64,
					 device, hz_off);
				ret = -EIO;
				goto out_io;
			}
		}
		cp->state = htole32(STATE_BETWEEN_CHUNKS);
		cp->next_offset = htole64(hz_off + hz_len);
		cp->hotzone_len = 0;
		if (!checkpoint_write(io_raw_fd, journal_base, cp)) {
			complain("%s: cannot commit recovered chunk checkpoint", device);
			ret = -EIO;
			goto out_io;
		}
	}

	maybe_fault("before_first_chunk", 0, -1, 0, 0);

	/* Main crash-safe chunk transformation loop. */
	for (uint64_t off = le64toh(cp->next_offset); off < data_size;) {
		uint64_t rem = data_size - off;
		uint32_t len = rem < chunk_size ? (uint32_t)rem : chunk_size;
		uint64_t chunk_idx = off / chunk_size;

		if (mode == MODE_SW_TO_ANS) {
			if (!read_all(io_raw_fd, buf_ct, len, (off_t)(data_offset + off))) {
				complain("%s: read failed at %" PRIu64, device, off);
				ret = -EIO;
				goto out_io;
			}
			/* Store source SW ciphertext (never plaintext) in hotzone journal. */
			if (!write_all(io_raw_fd, buf_ct, len,
				       (off_t)(journal_base + J_OFF_HOTZONE)) ||
			    fdatasync(io_raw_fd) ||
			    !sha256_buf(buf_ct, len, cp->hotzone_sha256)) {
				complain("%s: hotzone journal write failed at %" PRIu64,
					 device, off);
				ret = -EIO;
				goto out_io;
			}
			cp->state = htole32(STATE_IN_CHUNK);
			cp->next_offset = htole64(off);
			cp->hotzone_offset = htole64(off);
			cp->hotzone_len = htole32(len);
			if (!checkpoint_write(io_raw_fd, journal_base, cp)) {
				complain("%s: hotzone checkpoint write failed", device);
				ret = -EIO;
				goto out_io;
			}
			maybe_fault("mid_chunk_corrupt", chunk_idx, io_raw_fd,
				    data_offset + off, len / 2);
			ret = sw_xts_crypt(sw_key, sw_key_size, sw_sector_size, sw_iv_tweak,
					   off, false, buf_ct, buf_pt, len);
			if (ret) {
				complain("%s: AES-XTS decrypt failed at %" PRIu64, device, off);
				goto out_io;
			}
			if (map_io_pwrite(ans_io, buf_pt, len, off) != (ssize_t)len ||
			    map_io_sync(ans_io)) {
				complain("%s: ANS write failed at %" PRIu64, device, off);
				ret = -EIO;
				goto out_io;
			}
			maybe_fault("after_chunk_write", chunk_idx, -1, 0, 0);
		} else {
			if (map_io_pread(ans_io, buf_pt, len, off) != (ssize_t)len) {
				complain("%s: ANS read failed at %" PRIu64, device, off);
				ret = -EIO;
				goto out_io;
			}
			ret = sw_xts_crypt(sw_key, sw_key_size, sw_sector_size, sw_iv_tweak,
					   off, true, buf_pt, buf_ct, len);
			if (ret) {
				complain("%s: AES-XTS encrypt failed at %" PRIu64, device, off);
				goto out_io;
			}
			/* Store target SW ciphertext (never plaintext) in hotzone journal. */
			if (!write_all(io_raw_fd, buf_ct, len,
				       (off_t)(journal_base + J_OFF_HOTZONE)) ||
			    fdatasync(io_raw_fd) ||
			    !sha256_buf(buf_ct, len, cp->hotzone_sha256)) {
				complain("%s: hotzone journal write failed at %" PRIu64,
					 device, off);
				ret = -EIO;
				goto out_io;
			}
			cp->state = htole32(STATE_IN_CHUNK);
			cp->next_offset = htole64(off);
			cp->hotzone_offset = htole64(off);
			cp->hotzone_len = htole32(len);
			if (!checkpoint_write(io_raw_fd, journal_base, cp)) {
				complain("%s: hotzone checkpoint write failed", device);
				ret = -EIO;
				goto out_io;
			}
			maybe_fault("mid_chunk_corrupt", chunk_idx, io_raw_fd,
				    data_offset + off, len / 2);
			if (!write_all(io_raw_fd, buf_ct, len, (off_t)(data_offset + off)) ||
			    fdatasync(io_raw_fd)) {
				complain("%s: ciphertext write failed at %" PRIu64, device, off);
				ret = -EIO;
				goto out_io;
			}
			maybe_fault("after_chunk_write", chunk_idx, -1, 0, 0);
		}
		off += len;
		cp->state = htole32(STATE_BETWEEN_CHUNKS);
		cp->next_offset = htole64(off);
		cp->hotzone_len = 0;
		if (!checkpoint_write(io_raw_fd, journal_base, cp)) {
			complain("%s: progress checkpoint failed", device);
			ret = -EIO;
			goto out_io;
		}
		maybe_fault("after_chunk_commit", chunk_idx, -1, 0, 0);
	}
	ret = 0;
out_io:
	map_io_close(ans_io);
out_map:
	if (map_name[0])
		(void)map_remove(map_name);
out:
	if (buf_pt) {
		OPENSSL_cleanse(buf_pt, chunk_size);
		free(buf_pt);
	}
	free(buf_ct);
	return ret;
}

/* ------------------------------------------- SW -> ANS / ANS -> SW commands */

static int migrate_to_ans(const struct migrate_options *options)
{
	struct apple_sep_ans_key *ans_key = crypt_safe_alloc(sizeof(*ans_key));
	uint8_t *sw_key = crypt_safe_alloc(64);
	size_t sw_key_len = 64;
	struct crypt_device *cd = NULL;
	struct passphrase pass = {};
	struct sw_volume sw;
	struct disk disk;
	struct migrate_checkpoint *cp = NULL;
	uint8_t *src_hdr = NULL, *target_hdr = NULL;
	size_t target_hdr_len = 0;
	uint64_t data_size, journal_base = 0;
	uint32_t chunk_size = 0;
	int fd = -1, io_raw_fd = -1, ret, status = EXIT_FAILURE;
	char uuid_out[40];

	if (!ans_key || !sw_key)
		goto out;
	fd = claim_disk(options->device, O_RDWR, &disk);
	if (fd < 0 || !check_disk(options->device, &disk) ||
	    !check_partition(options->device, fd, &disk) ||
	    !check_apfs(options->device, fd) || check_driver())
		goto out;
	if (crypt_init(&cd, fd_path(fd).text) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		complain("%s: not a LUKS2 volume", options->device);
		goto out;
	}
	ret = header_read_sw(cd, &sw);
	if (ret == -EINPROGRESS) {
		complain("%s: migration already in progress; run migrate --resume",
			 options->device);
		goto out;
	}
	if (ret == -ENOENT) {
		complain("%s: already a Secure Enclave ANS volume", options->device);
		goto out;
	}
	if (ret) {
		complain("%s: unsupported software LUKS2 volume (%s)",
			 options->device, strerror(-ret));
		goto out;
	}
	data_size = sw.size;
	if (!data_size && disk.bytes > sw.offset)
		data_size = (disk.bytes - sw.offset) & -(uint64_t)APPLE_SEP_ANS_SECTOR_SIZE;
	if (!data_size || sw.offset > disk.bytes || data_size > disk.bytes - sw.offset) {
		complain("%s: invalid data size", options->device);
		goto out;
	}
	if (sw.hdr_size * 2 > SRC_HDR_MAX ||
	    !pick_journal_layout(sw.keyslots_end, sw.offset, &journal_base, &chunk_size)) {
		complain("%s: not enough free LUKS2 keyslot space for crash-safe journal",
			 options->device);
		goto out;
	}
	if (options->dry_run) {
		printf("plan:      SW LUKS2 (%s, %u-bit, %uB sectors) -> FileVault SEP ANS\n",
		       sw.cipher, sw.key_size * 8, sw.sector_size);
		printf("device:    %s (UUID %s)\n", options->device, sw.uuid);
		printf("data:      offset %" PRIu64 ", size %" PRIu64 " bytes\n",
		       sw.offset, data_size);
		printf("journal:   offset %" PRIu64 ", chunk %u bytes (ciphertext-only, crash-safe)\n",
		       journal_base, chunk_size);
		status = EXIT_SUCCESS;
		goto out;
	}
	if (!options->yes && !confirm_migrate(options->device,
					      "migrate SW LUKS2 to FileVault SEP ANS")) {
		complain("nothing changed");
		goto out;
	}
	sw_key_len = sw.key_size;
	ret = get_volume_key(cd, options->key_file, sw_key, &sw_key_len, &pass);
	if (ret || sw_key_len != sw.key_size) {
		complain("%s: nothing opens it", options->device);
		status = EXIT_PASSPHRASE;
		goto out;
	}
	if (!pass.bytes || !pass.len) {
		complain("%s: a passphrase or --key-file is required for the new ANS header",
			 options->device);
		goto out;
	}

	/* Count extra keyslots so the user knows to re-enroll secondary tokens/keys. */
	{
		int slots = 0;

		for (int i = 0; i < crypt_keyslot_max(CRYPT_LUKS2); i++)
			slots += crypt_keyslot_status(cd, i) >= CRYPT_SLOT_ACTIVE;
		if (slots > 1)
			fprintf(stderr, "Note: %d additional keyslot(s) will need re-enrollment "
				"after migration.\n", slots - 1);
	}

	if (options->prepared_header) {
		struct stat st;
		int hfd = open(options->prepared_header, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		int mfd = -1;

		if (hfd < 0 || !persistent_storage(options->prepared_header) ||
		    fstat(hfd, &st) || st.st_size <= 0 ||
		    (size_t)st.st_size > TARGET_HDR_MAX || (st.st_size % 4096)) {
			complain("%s: invalid prepared ANS header", options->prepared_header);
			if (hfd >= 0)
				close(hfd);
			goto out;
		}
		target_hdr_len = (size_t)st.st_size;
		target_hdr = aligned_alloc_4k(target_hdr_len);
		if (!target_hdr || !read_all(hfd, target_hdr, target_hdr_len, 0)) {
			close(hfd);
			goto out;
		}
		close(hfd);
		mfd = memory_file(disk.bytes);
		if (mfd < 0 || !write_all(mfd, target_hdr, target_hdr_len, 0)) {
			if (mfd >= 0)
				close(mfd);
			goto out;
		}
		ret = read_ans_volume_fd(mfd, &pass, ans_key, uuid_out);
		close(mfd);
		if (ret) {
			complain("%s: cannot unlock prepared ANS header with volume passphrase",
				 options->prepared_header);
			status = EXIT_PASSPHRASE;
			goto out;
		}
		if (strcmp(uuid_out, sw.uuid)) {
			complain("%s: prepared header UUID %s does not match source %s",
				 options->prepared_header, uuid_out, sw.uuid);
			goto out;
		}
		ret = ask_enclave(ENCLAVE_VERIFY, ans_key);
		if (ret) {
			complain("%s: prepared ANS header failed enclave check: %s",
				 options->prepared_header, why(ret));
			status = exit_for(ret);
			goto out;
		}
		if (!check_writable(options->device, fd))
			goto out;
	} else {
		/* Rehearse target ANS header and check writability BEFORE creating a SEP key. */
		if (!new_secret(ans_key) || !record_placeholder(ans_key))
			goto out;
		ret = build_ans_header_image(disk.bytes, sw.offset, sw.uuid,
					     options->pbkdf2_iterations, &pass, ans_key,
					     &target_hdr, &target_hdr_len, uuid_out);
		free(target_hdr);
		target_hdr = NULL;
		if (ret || target_hdr_len > TARGET_HDR_MAX) {
			complain("cannot build target ANS LUKS2 header");
			goto out;
		}
		if (!check_writable(options->device, fd))
			goto out;

		/* Mint real SEP volume key now that all preconditions succeeded. */
		ret = new_record(ans_key);
		if (ret) {
			complain("no key was made: %s", why_no_key(ret));
			status = exit_for(ret);
			goto out;
		}
		ret = build_ans_header_image(disk.bytes, sw.offset, sw.uuid,
					     options->pbkdf2_iterations, &pass, ans_key,
					     &target_hdr, &target_hdr_len, uuid_out);
		if (ret || target_hdr_len > TARGET_HDR_MAX) {
			complain("cannot finish target ANS LUKS2 header");
			goto out;
		}
	}

	/* Stage source header, target header, checkpoint, anchor, and migration flag. */
	src_hdr = aligned_alloc_4k(sw.hdr_size * 2);
	cp = calloc(1, sizeof(*cp));
	if (!src_hdr || !cp ||
	    !read_all(fd, src_hdr, sw.hdr_size * 2, 0)) {
		complain("%s: cannot read source LUKS2 header", options->device);
		goto out;
	}
	if (!write_all(fd, src_hdr, sw.hdr_size * 2,
		       (off_t)(journal_base + J_OFF_SRC_HDR)) ||
	    !write_all(fd, target_hdr, target_hdr_len,
		       (off_t)(journal_base + J_OFF_TARGET_HDR)) ||
	    fdatasync(fd)) {
		complain("%s: cannot stage headers into journal", options->device);
		goto out;
	}
	cp->mode = htole32(MODE_SW_TO_ANS);
	cp->state = htole32(STATE_BETWEEN_CHUNKS);
	cp->chunk_size = htole32(chunk_size);
	cp->data_offset = htole64(sw.offset);
	cp->data_size = htole64(data_size);
	cp->journal_base = htole64(journal_base);
	cp->sw_iv_tweak = htole64(sw.iv_tweak);
	cp->sw_sector_size = htole32(sw.sector_size);
	cp->sw_key_size = htole32(sw.key_size);
	cp->src_hdr_len = htole32((uint32_t)(sw.hdr_size * 2));
	cp->target_hdr_len = htole32((uint32_t)target_hdr_len);
	cp->wrapped_key_len = htole32(APPLE_SEP_ANS_SECRET_SIZE);
	cp->ans_record_len = htole32(ans_key->record_len);
	memcpy(cp->ans_record, ans_key->record, ans_key->record_len);
	snprintf(cp->uuid, sizeof(cp->uuid), "%s", sw.uuid);
	if (!sha256_buf(target_hdr, target_hdr_len, cp->target_hdr_sha256) ||
	    !wrap_target_key(sw_key, sw.key_size, ans_key->secret,
			     APPLE_SEP_ANS_SECRET_SIZE,
			     cp->wrapped_key_nonce, cp->wrapped_key_ct,
			     cp->wrapped_key_tag) ||
	    !checkpoint_write(fd, journal_base, cp) ||
	    !anchor_write(fd, sw.offset - ANCHOR_SIZE, journal_base, sw.offset)) {
		complain("%s: cannot initialize migration checkpoint", options->device);
		goto out;
	}

	/* Mark the active on-disk LUKS2 header so nothing activates it mid-migration. */
	if (!header_set_migrating(src_hdr, sw.hdr_size * 2, true) ||
	    !write_all(fd, src_hdr, sw.hdr_size * 2, 0) ||
	    fdatasync(fd)) {
		complain("%s: cannot mark header as migrating", options->device);
		goto out;
	}
	disk_flush_cache(fd);
	crypt_free(cd);
	cd = NULL;

	/* Hand device ownership to dm-inlinecrypt while keeping O_DIRECT raw fd open. */
	io_raw_fd = open_direct_raw(fd);
	if (io_raw_fd < 0) {
		complain("%s: cannot open raw I/O fd: %s", options->device, strerror(errno));
		goto out;
	}
	close(fd);
	fd = -1;

	ret = run_sw_ans_chunks(options->device, io_raw_fd, &disk, cp,
				sw_key, sw.key_size, ans_key);
	if (ret) {
		status = exit_for(ret);
		goto out;
	}
	ret = commit_staged_header(options->device, io_raw_fd, journal_base, cp);
	if (ret)
		goto out;

	/* Verify the migrated ANS volume opens cleanly from disk. */
	ret = read_ans_volume_fd(io_raw_fd, &pass, ans_key, uuid_out);
	if (!ret)
		ret = ask_enclave(ENCLAVE_VERIFY, ans_key);
	if (ret) {
		complain("%s: migrated ANS volume verification failed: %s",
			 options->device, why(ret));
		status = exit_for(ret);
		goto out;
	}
	printf("%s: migrated SW LUKS2 -> FileVault SEP ANS (volume %s)\n",
	       options->device, uuid_out);
	status = EXIT_SUCCESS;
out:
	free(cp);
	free(src_hdr);
	free(target_hdr);
	crypt_free(cd);
	crypt_safe_free(pass.bytes);
	crypt_safe_free(sw_key);
	crypt_safe_free(ans_key);
	if (io_raw_fd >= 0)
		close(io_raw_fd);
	if (fd >= 0)
		close(fd);
	return status;
}

static int migrate_to_sw(const struct migrate_options *options)
{
	struct apple_sep_ans_key *ans_key = crypt_safe_alloc(sizeof(*ans_key));
	uint8_t *sw_key = crypt_safe_alloc(64);
	struct crypt_device *cd = NULL;
	struct passphrase pass = {};
	struct volume vol;
	struct disk disk;
	struct migrate_checkpoint *cp = NULL;
	uint8_t *src_hdr = NULL, *target_hdr = NULL;
	size_t target_hdr_len = 0;
	uint64_t hdr_size = 0, ks_end = 0, data_size, journal_base = 0;
	uint32_t chunk_size = 0;
	int fd = -1, io_raw_fd = -1, ret, status = EXIT_FAILURE;
	char uuid[40], uuid_out[40];

	if (!ans_key || !sw_key)
		goto out;
	fd = claim_disk(options->device, O_RDWR, &disk);
	if (fd < 0 || !check_disk(options->device, &disk) ||
	    !check_partition(options->device, fd, &disk) ||
	    !check_apfs(options->device, fd) || check_driver())
		goto out;
	if (crypt_init(&cd, fd_path(fd).text) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		complain("%s: not a LUKS2 volume", options->device);
		goto out;
	}
	ret = header_read(cd, &vol, ans_key);
	if (ret == -EINPROGRESS) {
		complain("%s: migration already in progress; run migrate --resume",
			 options->device);
		goto out;
	}
	if (ret) {
		complain_header(options->device, ret);
		goto out;
	}
	if (header_keyslots_bounds(cd, &hdr_size, &ks_end)) {
		complain("%s: cannot inspect LUKS2 keyslots", options->device);
		goto out;
	}
	data_size = vol.size;
	if (!data_size && disk.bytes > vol.offset)
		data_size = (disk.bytes - vol.offset) & -(uint64_t)APPLE_SEP_ANS_SECTOR_SIZE;
	if (!data_size || vol.offset > disk.bytes || data_size > disk.bytes - vol.offset) {
		complain("%s: invalid data size", options->device);
		goto out;
	}
	if (hdr_size * 2 > SRC_HDR_MAX ||
	    !pick_journal_layout(ks_end, vol.offset, &journal_base, &chunk_size)) {
		complain("%s: not enough free LUKS2 keyslot space for crash-safe journal",
			 options->device);
		goto out;
	}
	snprintf(uuid, sizeof(uuid), "%s", crypt_get_uuid(cd));
	if (options->dry_run) {
		printf("plan:      FileVault SEP ANS -> SW LUKS2 (aes-xts-plain64, 512-bit, 4096B sectors)\n");
		printf("device:    %s (UUID %s)\n", options->device, uuid);
		printf("data:      offset %" PRIu64 ", size %" PRIu64 " bytes\n",
		       vol.offset, data_size);
		printf("journal:   offset %" PRIu64 ", chunk %u bytes (ciphertext-only, crash-safe)\n",
		       journal_base, chunk_size);
		status = EXIT_SUCCESS;
		goto out;
	}
	if (!options->yes && !confirm_migrate(options->device,
					      "migrate FileVault SEP ANS to SW LUKS2")) {
		complain("nothing changed");
		goto out;
	}
	{
		size_t slen = APPLE_SEP_ANS_SECRET_SIZE;

		ret = get_volume_key(cd, options->key_file, ans_key->secret, &slen, &pass);
		if (ret || slen != APPLE_SEP_ANS_SECRET_SIZE) {
			complain("%s: nothing opens it", options->device);
			status = EXIT_PASSPHRASE;
			goto out;
		}
	}
	if (!pass.bytes || !pass.len) {
		complain("%s: a passphrase or --key-file is required for the new SW header",
			 options->device);
		goto out;
	}
	ret = ask_enclave(ENCLAVE_VERIFY, ans_key);
	if (ret) {
		complain("%s: cannot open ANS record: %s", options->device, why(ret));
		status = exit_for(ret);
		goto out;
	}
	if (getrandom(sw_key, 64, 0) != 64) {
		complain("no random numbers: %s", strerror(errno));
		goto out;
	}
	ret = build_sw_header_image(disk.bytes, vol.offset, uuid,
				    options->pbkdf2_iterations, &pass,
				    sw_key, 64, APPLE_SEP_ANS_SECTOR_SIZE,
				    &target_hdr, &target_hdr_len, uuid_out);
	if (ret || target_hdr_len > TARGET_HDR_MAX) {
		complain("cannot build target SW LUKS2 header");
		goto out;
	}
	if (!check_writable(options->device, fd))
		goto out;

	src_hdr = aligned_alloc_4k(hdr_size * 2);
	cp = calloc(1, sizeof(*cp));
	if (!src_hdr || !cp || !read_all(fd, src_hdr, hdr_size * 2, 0)) {
		complain("%s: cannot read source ANS header", options->device);
		goto out;
	}
	if (!write_all(fd, src_hdr, hdr_size * 2, (off_t)(journal_base + J_OFF_SRC_HDR)) ||
	    !write_all(fd, target_hdr, target_hdr_len,
		       (off_t)(journal_base + J_OFF_TARGET_HDR)) ||
	    fdatasync(fd)) {
		complain("%s: cannot stage headers into journal", options->device);
		goto out;
	}
	cp->mode = htole32(MODE_ANS_TO_SW);
	cp->state = htole32(STATE_BETWEEN_CHUNKS);
	cp->chunk_size = htole32(chunk_size);
	cp->data_offset = htole64(vol.offset);
	cp->data_size = htole64(data_size);
	cp->journal_base = htole64(journal_base);
	cp->sw_iv_tweak = 0;
	cp->sw_sector_size = htole32(APPLE_SEP_ANS_SECTOR_SIZE);
	cp->sw_key_size = htole32(64);
	cp->src_hdr_len = htole32((uint32_t)(hdr_size * 2));
	cp->target_hdr_len = htole32((uint32_t)target_hdr_len);
	cp->wrapped_key_len = htole32(64);
	cp->ans_record_len = htole32(ans_key->record_len);
	memcpy(cp->ans_record, ans_key->record, ans_key->record_len);
	snprintf(cp->uuid, sizeof(cp->uuid), "%s", uuid);
	if (!sha256_buf(target_hdr, target_hdr_len, cp->target_hdr_sha256) ||
	    !wrap_target_key(ans_key->secret, APPLE_SEP_ANS_SECRET_SIZE,
			     sw_key, 64, cp->wrapped_key_nonce,
			     cp->wrapped_key_ct, cp->wrapped_key_tag) ||
	    !checkpoint_write(fd, journal_base, cp) ||
	    !anchor_write(fd, vol.offset - ANCHOR_SIZE, journal_base, vol.offset)) {
		complain("%s: cannot initialize migration checkpoint", options->device);
		goto out;
	}
	if (!header_set_migrating(src_hdr, hdr_size * 2, true) ||
	    !write_all(fd, src_hdr, hdr_size * 2, 0) ||
	    fdatasync(fd)) {
		complain("%s: cannot mark header as migrating", options->device);
		goto out;
	}
	disk_flush_cache(fd);
	crypt_free(cd);
	cd = NULL;

	io_raw_fd = open_direct_raw(fd);
	if (io_raw_fd < 0) {
		complain("%s: cannot open raw I/O fd: %s", options->device, strerror(errno));
		goto out;
	}
	close(fd);
	fd = -1;

	ret = run_sw_ans_chunks(options->device, io_raw_fd, &disk, cp, sw_key, 64, ans_key);
	if (ret) {
		status = exit_for(ret);
		goto out;
	}
	ret = commit_staged_header(options->device, io_raw_fd, journal_base, cp);
	if (ret)
		goto out;

	/* Verify resulting SW LUKS2 header unlocks cleanly. */
	{
		uint8_t *check_vk = crypt_safe_alloc(64);
		size_t check_len = 64;

		if (check_vk && !crypt_init(&cd, fd_path(io_raw_fd).text) &&
		    !crypt_load(cd, CRYPT_LUKS2, NULL)) {
			struct crypt_keyslot_context *ctx;

			if (!crypt_keyslot_context_init_by_passphrase(cd, pass.bytes,
								      pass.len, &ctx)) {
				int r = crypt_volume_key_get_by_keyslot_context(
					cd, CRYPT_ANY_SLOT, (char *)check_vk,
					&check_len, ctx);
				crypt_keyslot_context_free(ctx);
				if (r >= 0 && check_len == 64 &&
				    !CRYPTO_memcmp(check_vk, sw_key, 64))
					status = EXIT_SUCCESS;
			}
		}
		crypt_safe_free(check_vk);
	}
	if (status != EXIT_SUCCESS) {
		complain("%s: migrated SW LUKS2 volume verification failed", options->device);
		goto out;
	}
	printf("%s: migrated FileVault SEP ANS -> SW LUKS2 (volume %s)\n",
	       options->device, uuid_out);
out:
	free(cp);
	free(src_hdr);
	free(target_hdr);
	crypt_free(cd);
	crypt_safe_free(pass.bytes);
	crypt_safe_free(sw_key);
	crypt_safe_free(ans_key);
	if (io_raw_fd >= 0)
		close(io_raw_fd);
	if (fd >= 0)
		close(fd);
	return status;
}

/* --------------------------------- Plaintext <-> ANS one-pass crash-safe I/O */

int migrate_prepare_ans_header(const char *device, uint64_t data_offset,
			       const char *uuid, uint32_t pbkdf2_iterations,
			       const char *key_file, const char *out_path,
			       char uuid_out[static 40])
{
	struct apple_sep_ans_key *ans_key = crypt_safe_alloc(sizeof(*ans_key));
	struct passphrase pass = {};
	struct disk disk;
	uint8_t *image = NULL;
	size_t image_len = 0;
	int dfd = -1, out_fd = -1, ret, status = EXIT_FAILURE;

	if (!ans_key)
		goto out;
	dfd = open(device, O_RDONLY | O_CLOEXEC);
	if (dfd < 0 || disk_get(dfd, &disk) || !check_disk(device, &disk) ||
	    !check_partition(device, dfd, &disk) || !check_apfs(device, dfd) ||
	    check_driver())
		goto out;
	if (!new_passphrase(NULL, key_file, &pass) || !new_secret(ans_key) ||
	    !record_placeholder(ans_key))
		goto out;
	ret = build_ans_header_image(disk.bytes, data_offset, uuid, pbkdf2_iterations,
				     &pass, ans_key, &image, &image_len, uuid_out);
	free(image);
	image = NULL;
	if (ret || image_len > TARGET_HDR_MAX) {
		complain("cannot rehearse ANS header");
		goto out;
	}
	ret = new_record(ans_key);
	if (ret) {
		complain("no key was made: %s", why_no_key(ret));
		status = exit_for(ret);
		goto out;
	}
	ret = build_ans_header_image(disk.bytes, data_offset, uuid, pbkdf2_iterations,
				     &pass, ans_key, &image, &image_len, uuid_out);
	if (ret || image_len > TARGET_HDR_MAX) {
		complain("cannot build ANS header");
		goto out;
	}
	out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (out_fd < 0 || !write_all(out_fd, image, image_len, 0) ||
	    fsync(out_fd) || !sync_parent(out_path)) {
		complain("%s: cannot write prepared ANS header: %s", out_path, strerror(errno));
		goto out;
	}
	status = EXIT_SUCCESS;
out:
	free(image);
	crypt_safe_free(pass.bytes);
	crypt_safe_free(ans_key);
	if (out_fd >= 0)
		close(out_fd);
	if (dfd >= 0)
		close(dfd);
	return status;
}

/* Execute backward datashift + moved-16M encrypt + tail wipe + final commit. */
static int run_plain_to_ans_steps(const char *device, int io_raw_fd,
				  const struct disk *disk,
				  struct migrate_checkpoint *cp,
				  const struct apple_sep_ans_key *ans_key)
{
	uint64_t data_offset = le64toh(cp->data_offset);	/* 16 MiB */
	uint64_t data_size = le64toh(cp->data_size);		/* disk - 16 MiB */
	uint64_t plain_size = le64toh(cp->plain_size);		/* disk - 32 MiB */
	uint64_t moved_offset = le64toh(cp->moved_offset);	/* disk - 16 MiB */
	uint64_t journal_base = le64toh(cp->journal_base);
	uint32_t chunk_size = le32toh(cp->chunk_size);
	uint32_t hdr_len = le32toh(cp->target_hdr_len);
	char map_name[64] = "";
	struct map_io *ans_io = NULL;
	uint8_t *buf = aligned_alloc_4k(chunk_size);
	int ret = -ENOMEM;

	if (!buf)
		goto out;

	/*
	 * If power cut in STATE_MOVED_FIRST_16M (while checkpoint was still in
	 * slack space), migrate target_hdr + checkpoint into primary journal
	 * inside [0, 16 MiB) and stamp offset 0 as migrating before backward walk.
	 */
	if (le32toh(cp->state) == STATE_MOVED_FIRST_16M) {
		uint64_t slack_jbase = le64toh(cp->journal_base);
		uint64_t prim_jbase = data_offset - ANCHOR_SIZE - J_OFF_HOTZONE;
		uint8_t *hdr = aligned_alloc_4k(hdr_len);
		uint8_t *mig_hdr = aligned_alloc_4k(hdr_len);

		prim_jbase &= ~4095ULL;
		if (!hdr || !mig_hdr ||
		    !read_all(io_raw_fd, hdr, hdr_len,
			      (off_t)(slack_jbase + J_OFF_TARGET_HDR))) {
			free(hdr);
			free(mig_hdr);
			ret = -EIO;
			goto out;
		}
		memcpy(mig_hdr, hdr, hdr_len);
		if (!header_set_migrating(mig_hdr, hdr_len, true) ||
		    !write_all(io_raw_fd, hdr, hdr_len,
			       (off_t)(prim_jbase + J_OFF_TARGET_HDR)) ||
		    fdatasync(io_raw_fd)) {
			free(hdr);
			free(mig_hdr);
			ret = -EIO;
			goto out;
		}
		cp->journal_base = htole64(prim_jbase);
		cp->state = htole32(STATE_BETWEEN_CHUNKS);
		cp->next_offset = htole64(plain_size);
		if (!checkpoint_write(io_raw_fd, prim_jbase, cp) ||
		    !anchor_write(io_raw_fd, data_offset - ANCHOR_SIZE,
				  prim_jbase, data_offset) ||
		    !write_all(io_raw_fd, mig_hdr, hdr_len, 0) ||
		    fdatasync(io_raw_fd)) {
			free(hdr);
			free(mig_hdr);
			ret = -EIO;
			goto out;
		}
		journal_base = prim_jbase;
		free(hdr);
		free(mig_hdr);
	}

	if (le32toh(cp->state) == STATE_BETWEEN_CHUNKS ||
	    le32toh(cp->state) == STATE_FINALIZING_FIRST_16M) {
		ret = open_temp_ans_map(disk, data_offset, data_size, cp->uuid,
					ans_key, false, map_name);
		if (ret) {
			complain("%s: cannot open temporary ANS mapping: %s",
				 device, why(ret));
			goto out;
		}
		ret = map_io_open(map_name, io_raw_fd, data_offset, data_size,
				  false, &ans_io);
		if (ret) {
			complain("%s: cannot open ANS I/O: %s", device, strerror(-ret));
			goto out_map;
		}
	}

	/* Walk backward from plain_size down to data_offset (16 MiB). Zero overlap! */
	if (le32toh(cp->state) == STATE_BETWEEN_CHUNKS) {
		uint64_t cursor = le64toh(cp->next_offset);
		uint64_t idx = 0;

		maybe_fault("before_first_chunk", 0, -1, 0, 0);
		while (cursor > data_offset) {
			uint64_t avail = cursor - data_offset;
			uint32_t len = avail < chunk_size ? (uint32_t)avail : chunk_size;
			uint64_t src_off = cursor - len;

			if (!read_all(io_raw_fd, buf, len, (off_t)src_off)) {
				complain("%s: plaintext read failed at %" PRIu64,
					 device, src_off);
				ret = -EIO;
				goto out_io;
			}
			if (map_io_pwrite(ans_io, buf, len, src_off) != (ssize_t)len ||
			    map_io_sync(ans_io)) {
				complain("%s: ANS encrypt write failed at %" PRIu64,
					 device, src_off);
				ret = -EIO;
				goto out_io;
			}
			maybe_fault("after_chunk_write", idx, -1, 0, 0);
			cursor = src_off;
			cp->next_offset = htole64(cursor);
			if (!checkpoint_write(io_raw_fd, journal_base, cp)) {
				complain("%s: backward datashift checkpoint failed", device);
				ret = -EIO;
				goto out_io;
			}
			maybe_fault("after_chunk_commit", idx, -1, 0, 0);
			idx++;
		}
		cp->state = htole32(STATE_FINALIZING_FIRST_16M);
		cp->next_offset = 0;
		if (!checkpoint_write(io_raw_fd, journal_base, cp)) {
			ret = -EIO;
			goto out_io;
		}
	}

	/* Encrypt the original [0, 16 MiB) saved at [moved_offset, moved_offset+16M). */
	if (le32toh(cp->state) == STATE_FINALIZING_FIRST_16M) {
		for (uint64_t off = le64toh(cp->next_offset); off < data_offset;) {
			uint64_t rem = data_offset - off;
			uint32_t len = rem < chunk_size ? (uint32_t)rem : chunk_size;

			if (!read_all(io_raw_fd, buf, len, (off_t)(moved_offset + off))) {
				complain("%s: failed reading moved first 16 MiB", device);
				ret = -EIO;
				goto out_io;
			}
			if (map_io_pwrite(ans_io, buf, len, off) != (ssize_t)len ||
			    map_io_sync(ans_io)) {
				complain("%s: failed encrypting moved first 16 MiB", device);
				ret = -EIO;
				goto out_io;
			}
			off += len;
			cp->next_offset = htole64(off);
			if (!checkpoint_write(io_raw_fd, journal_base, cp)) {
				ret = -EIO;
				goto out_io;
			}
		}
		cp->state = htole32(STATE_WIPE_TAIL);
		if (!checkpoint_write(io_raw_fd, journal_base, cp)) {
			ret = -EIO;
			goto out_io;
		}
	}

	if (ans_io) {
		map_io_close(ans_io);
		ans_io = NULL;
	}
	if (map_name[0]) {
		(void)map_remove(map_name);
		map_name[0] = '\0';
	}

	/* Wipe temporary moved plaintext copy in [moved_offset, disk->bytes). */
	if (le32toh(cp->state) == STATE_WIPE_TAIL) {
		maybe_fault("before_wipe_tail", 0, -1, 0, 0);
		if (!zero_range(io_raw_fd, moved_offset, disk->bytes - moved_offset)) {
			complain("%s: failed wiping slack plaintext copy", device);
			ret = -EIO;
			goto out;
		}
	}

	ret = commit_staged_header(device, io_raw_fd, journal_base, cp);
	goto out;

out_io:
	map_io_close(ans_io);
out_map:
	if (map_name[0])
		(void)map_remove(map_name);
out:
	if (buf) {
		OPENSSL_cleanse(buf, chunk_size);
		free(buf);
	}
	return ret;
}

int migrate_plain_to_ans(const char *device, const char *key_file,
			 const char *prepared_header, uint32_t pbkdf2_iterations,
			 bool experimental, bool yes, char uuid_out[static 40])
{
	struct apple_sep_ans_key *ans_key = crypt_safe_alloc(sizeof(*ans_key));
	struct passphrase pass = {};
	struct disk disk;
	struct migrate_checkpoint *cp = NULL;
	uint8_t *target_hdr = NULL, *copy_buf = NULL;
	size_t target_hdr_len = 0;
	uint64_t plain_size, moved_offset, slack_jbase;
	int fd = -1, io_raw_fd = -1, ret, status = EXIT_FAILURE;

	if (!experimental) {
		complain("encrypting to FileVault SEP ANS needs --experimental");
		return EXIT_USAGE;
	}
	if (!ans_key)
		goto out;
	fd = claim_disk(device, O_RDWR, &disk);
	if (fd < 0 || !check_disk(device, &disk) ||
	    !check_partition(device, fd, &disk) || !check_apfs(device, fd) ||
	    check_driver())
		goto out;
	if (disk.bytes < 64ULL << 20 || (disk.bytes % APPLE_SEP_ANS_SECTOR_SIZE)) {
		complain("%s: needs at least 64 MiB and 4096-byte size alignment", device);
		goto out;
	}
	if (!yes && !confirm_migrate(device, "encrypt plaintext partition in place to SEP ANS")) {
		complain("nothing changed");
		goto out;
	}
	if (prepared_header) {
		struct stat st;
		int hfd = open(prepared_header, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		int mfd = -1;

		if (hfd < 0 || !persistent_storage(prepared_header) ||
		    fstat(hfd, &st) || st.st_size <= 0 ||
		    (size_t)st.st_size > TARGET_HDR_MAX || (st.st_size % 4096)) {
			complain("%s: invalid prepared ANS header", prepared_header);
			if (hfd >= 0)
				close(hfd);
			goto out;
		}
		target_hdr_len = (size_t)st.st_size;
		target_hdr = aligned_alloc_4k(target_hdr_len);
		if (!target_hdr || !read_all(hfd, target_hdr, target_hdr_len, 0)) {
			close(hfd);
			goto out;
		}
		close(hfd);
		mfd = memory_file(disk.bytes);
		if (mfd < 0 || !write_all(mfd, target_hdr, target_hdr_len, 0)) {
			if (mfd >= 0)
				close(mfd);
			goto out;
		}
		if (key_file) {
			if (!read_key_file(NULL, key_file, &pass)) {
				close(mfd);
				goto out;
			}
			ret = read_ans_volume_fd(mfd, &pass, ans_key, uuid_out);
		} else {
			struct crypt_device *hcd = NULL;
			struct volume hvol;

			ret = crypt_init(&hcd, fd_path(mfd).text);
			if (!ret)
				ret = crypt_load(hcd, CRYPT_LUKS2, NULL);
			if (!ret)
				ret = header_read(hcd, &hvol, ans_key);
			if (!ret)
				ret = get_secret(hcd, NULL, ans_key->secret);
			if (!ret)
				snprintf(uuid_out, 40, "%s", crypt_get_uuid(hcd));
			crypt_free(hcd);
		}
		close(mfd);
		if (ret) {
			complain("%s: cannot unlock prepared ANS header", prepared_header);
			status = EXIT_PASSPHRASE;
			goto out;
		}
		ret = ask_enclave(ENCLAVE_VERIFY, ans_key);
		if (ret) {
			complain("%s: prepared ANS header failed enclave check: %s",
				 prepared_header, why(ret));
			status = exit_for(ret);
			goto out;
		}
		if (!check_writable(device, fd))
			goto out;
	} else {
		if (!new_passphrase(NULL, key_file, &pass) || !new_secret(ans_key) ||
		    !record_placeholder(ans_key))
			goto out;
		ret = build_ans_header_image(disk.bytes, HEADER_BYTES, NULL,
					     pbkdf2_iterations, &pass, ans_key,
					     &target_hdr, &target_hdr_len, uuid_out);
		free(target_hdr);
		target_hdr = NULL;
		if (ret || target_hdr_len > TARGET_HDR_MAX || !check_writable(device, fd))
			goto out;
		ret = new_record(ans_key);
		if (ret) {
			complain("no key was made: %s", why_no_key(ret));
			status = exit_for(ret);
			goto out;
		}
		ret = build_ans_header_image(disk.bytes, HEADER_BYTES, NULL,
					     pbkdf2_iterations, &pass, ans_key,
					     &target_hdr, &target_hdr_len, uuid_out);
		if (ret || target_hdr_len > TARGET_HDR_MAX)
			goto out;
	}

	plain_size = disk.bytes - REDUCE_BYTES;
	moved_offset = disk.bytes - HEADER_BYTES;
	slack_jbase = (moved_offset - ANCHOR_SIZE - J_OFF_HOTZONE) & ~4095ULL;

	/* Step 1: Copy original plaintext [0, 16 MiB) -> [disk - 16 MiB, disk). */
	copy_buf = aligned_alloc_4k(CHUNK_DEFAULT);
	if (!copy_buf)
		goto out;
	for (uint64_t off = 0; off < HEADER_BYTES; off += CHUNK_DEFAULT) {
		if (!read_all(fd, copy_buf, CHUNK_DEFAULT, (off_t)off) ||
		    !write_all(fd, copy_buf, CHUNK_DEFAULT, (off_t)(moved_offset + off))) {
			complain("%s: failed staging first 16 MiB to tail slack", device);
			goto out;
		}
	}
	if (fdatasync(fd)) {
		complain("%s: fsync failed", device);
		goto out;
	}

	/* Step 2: Write slack checkpoint + staged target_hdr in free slack space. */
	cp = calloc(1, sizeof(*cp));
	if (!cp)
		goto out;
	if (!write_all(fd, target_hdr, target_hdr_len,
		       (off_t)(slack_jbase + J_OFF_TARGET_HDR)) ||
	    fdatasync(fd)) {
		complain("%s: failed staging target header in slack", device);
		goto out;
	}
	cp->mode = htole32(MODE_PLAIN_TO_ANS);
	cp->state = htole32(STATE_MOVED_FIRST_16M);
	cp->chunk_size = htole32(CHUNK_DEFAULT);
	cp->data_offset = htole64(HEADER_BYTES);
	cp->data_size = htole64(disk.bytes - HEADER_BYTES);
	cp->plain_size = htole64(plain_size);
	cp->moved_offset = htole64(moved_offset);
	cp->journal_base = htole64(slack_jbase);
	cp->next_offset = htole64(plain_size);
	cp->target_hdr_len = htole32((uint32_t)target_hdr_len);
	cp->ans_record_len = htole32(ans_key->record_len);
	memcpy(cp->ans_record, ans_key->record, ans_key->record_len);
	snprintf(cp->uuid, sizeof(cp->uuid), "%s", uuid_out);
	if (!sha256_buf(target_hdr, target_hdr_len, cp->target_hdr_sha256) ||
	    !checkpoint_write(fd, slack_jbase, cp) ||
	    !anchor_write(fd, moved_offset - ANCHOR_SIZE, slack_jbase, HEADER_BYTES)) {
		complain("%s: failed writing slack checkpoint", device);
		goto out;
	}
	maybe_fault("after_moved_16m", 0, -1, 0, 0);

	disk_flush_cache(fd);
	io_raw_fd = open_direct_raw(fd);
	if (io_raw_fd < 0) {
		complain("%s: cannot open raw I/O fd: %s", device, strerror(errno));
		goto out;
	}
	close(fd);
	fd = -1;

	ret = run_plain_to_ans_steps(device, io_raw_fd, &disk, cp, ans_key);
	if (ret) {
		status = exit_for(ret);
		goto out;
	}
	if (pass.bytes) {
		ret = read_ans_volume_fd(io_raw_fd, &pass, ans_key, uuid_out);
		if (!ret)
			ret = ask_enclave(ENCLAVE_VERIFY, ans_key);
		if (ret) {
			complain("%s: new ANS volume verification failed: %s",
				 device, why(ret));
			status = exit_for(ret);
			goto out;
		}
	}
	printf("%s: encrypted plaintext -> FileVault SEP ANS (volume %s)\n",
	       device, uuid_out);
	status = EXIT_SUCCESS;
out:
	free(copy_buf);
	free(cp);
	free(target_hdr);
	crypt_safe_free(pass.bytes);
	crypt_safe_free(ans_key);
	if (io_raw_fd >= 0)
		close(io_raw_fd);
	if (fd >= 0)
		close(fd);
	return status;
}

/* Btrfs superblock mirrors at 64 KiB, 64 MiB and 256 GiB. */
static const uint64_t super_offsets[] = { BTRFS_SUPER_OFFSET, 64ULL << 20, 256ULL << 30 };

#define ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))
#define SUPER_COUNT	ARRAY_SIZE(super_offsets)
#define SUPER_BACKUP	(SUPER_COUNT * BTRFS_SUPER_LEN)

static void mask_btrfs_supers(struct migrate_checkpoint *cp, uint8_t *buf,
			      uint64_t off, uint32_t len)
{
	for (size_t i = 0; i < SUPER_COUNT; i++) {
		uint64_t pos = super_offsets[i];
		uint8_t *magic;

		if (pos < off || pos - off + BTRFS_SUPER_LEN > len)
			continue;
		magic = buf + (pos - off) + BTRFS_MAGIC_OFF;
		if (!memcmp(magic, BTRFS_MAGIC, 8)) {
			memset(magic, 0, 8);
			cp->btrfs_mirrors |= 1U << i;
		}
	}
}

/*
 * Only after all ciphertext has been consumed, use the vacant tail as a
 * redo log. Save whole masked sectors so even a torn 4 KiB write to the
 * primary is replayable. No filesystem metadata goes to the boot partition.
 */
static bool restore_btrfs_supers(int fd, int hdr_fd, struct migrate_checkpoint *cp,
				 uint8_t *buf)
{
	uint64_t tail = le64toh(cp->data_size);
	uint8_t hash[32];

	if (!cp->btrfs_mirrors)
		return true;
	if (le32toh(cp->state) == STATE_BETWEEN_CHUNKS) {
		memset(buf, 0, SUPER_BACKUP);
		for (size_t i = 0; i < SUPER_COUNT; i++) {
			if ((cp->btrfs_mirrors & (1U << i)) &&
			    !read_all(fd, buf + i * BTRFS_SUPER_LEN, BTRFS_SUPER_LEN,
				      (off_t)super_offsets[i]))
				return false;
		}
		if (!sha256_buf(buf, SUPER_BACKUP, cp->hotzone_sha256) ||
		    !write_all(fd, buf, SUPER_BACKUP, (off_t)tail) || fdatasync(fd))
			return false;
		cp->state = htole32(STATE_RESTORE_SUPERS);
		if (!checkpoint_write(hdr_fd, 0, cp))
			return false;
		maybe_fault("before_restore_supers", 0, -1, 0, 0);
	}
	if (le32toh(cp->state) == STATE_RESTORE_SUPERS) {
		if (!read_all(fd, buf, SUPER_BACKUP, (off_t)tail) ||
		    !sha256_buf(buf, SUPER_BACKUP, hash) ||
		    CRYPTO_memcmp(hash, cp->hotzone_sha256, sizeof(hash)))
			return false;
		/* Publish the primary last, after all backup writes are durable. */
		for (size_t i = SUPER_COUNT; i-- > 0; ) {
			uint8_t *sb = buf + i * BTRFS_SUPER_LEN;

			if (!(cp->btrfs_mirrors & (1U << i)))
				continue;
			memcpy(sb + BTRFS_MAGIC_OFF, BTRFS_MAGIC, 8);
			maybe_fault("mid_super_restore", i, fd, super_offsets[i], BTRFS_SUPER_LEN);
			if (!write_all(fd, sb, BTRFS_SUPER_LEN, (off_t)super_offsets[i]) ||
			    fdatasync(fd))
				return false;
		}
		cp->state = htole32(STATE_WIPE_TAIL);
		if (!checkpoint_write(hdr_fd, 0, cp))
			return false;
		maybe_fault("after_restore_supers", 0, -1, 0, 0);
	}
	if (le32toh(cp->state) != STATE_WIPE_TAIL || !zero_range(fd, tail, SUPER_BACKUP))
		return false;
	cp->state = htole32(STATE_DONE);
	if (!checkpoint_write(hdr_fd, 0, cp))
		return false;
	maybe_fault("after_decrypt_done", 0, -1, 0, 0);
	return true;
}

static int run_to_plain_steps(const char *device, int io_raw_fd, int hdr_fd,
			      const char *header_file, const struct disk *disk,
			      struct migrate_checkpoint *cp,
			      const struct apple_sep_ans_key *ans_key,
			      const uint8_t *sw_key)
{
	uint32_t mode = le32toh(cp->mode);
	uint64_t data_offset = le64toh(cp->data_offset);
	uint64_t data_size = le64toh(cp->data_size);
	uint32_t chunk_size = le32toh(cp->chunk_size);
	char map_name[64] = "";
	struct map_io *ans_io = NULL;
	uint8_t *buf = aligned_alloc_4k(chunk_size);
	uint8_t *ct_buf = mode == MODE_SW_TO_PLAIN ? aligned_alloc_4k(chunk_size) : NULL;
	int ret = -ENOMEM;

	if (chunk_size < SUPER_BACKUP || chunk_size > data_offset ||
	    data_size > disk->bytes || disk->bytes - data_size < data_offset ||
	    le64toh(cp->next_offset) > data_size ||
	    (le32toh(cp->state) != STATE_BETWEEN_CHUNKS &&
	     le64toh(cp->next_offset) != data_size)) {
		ret = -EINVAL;
		goto out;
	}
	/* A later boot may already have expanded the filesystem into the tail. */
	if (le32toh(cp->state) == STATE_DONE) {
		ret = 0;
		goto out;
	}
	if (!buf || (mode == MODE_SW_TO_PLAIN && !ct_buf))
		goto out;
	if (mode == MODE_ANS_TO_PLAIN) {
		ret = open_temp_ans_map(disk, data_offset, data_size, cp->uuid, ans_key,
					true, map_name);
		if (ret) {
			complain("%s: cannot open temporary ANS mapping: %s", device, why(ret));
			goto out;
		}
		ret = map_io_open(map_name, io_raw_fd, data_offset, data_size, true, &ans_io);
		if (ret) {
			complain("%s: cannot open ANS I/O: %s", device, strerror(-ret));
			goto out_map;
		}
	}

	maybe_fault("before_first_chunk", 0, -1, 0, 0);
	/* Forward datashift [data_offset+off ..] -> [off ..]. Zero overlap since chunk <= offset! */
	for (uint64_t off = le64toh(cp->next_offset); off < data_size;) {
		uint64_t rem = data_size - off;
		uint32_t len = rem < chunk_size ? (uint32_t)rem : chunk_size;
		uint64_t idx = off / chunk_size;

		if (mode == MODE_ANS_TO_PLAIN) {
			if (map_io_pread(ans_io, buf, len, off) != (ssize_t)len) {
				complain("%s: ANS decrypt read failed at %" PRIu64, device, off);
				ret = -EIO;
				goto out_io;
			}
		} else {
			if (!read_all(io_raw_fd, ct_buf, len, (off_t)(data_offset + off))) {
				complain("%s: SW ciphertext read failed at %" PRIu64, device, off);
				ret = -EIO;
				goto out_io;
			}
			ret = sw_xts_crypt(sw_key, le32toh(cp->sw_key_size),
					   le32toh(cp->sw_sector_size),
					   le64toh(cp->sw_iv_tweak),
					   off, false, ct_buf, buf, len);
			if (ret) {
				complain("%s: SW XTS decrypt failed at %" PRIu64, device, off);
				goto out_io;
			}
		}
		/* Only checkpoint the mask with its chunk. A retry re-reads ciphertext. */
		mask_btrfs_supers(cp, buf, off, len);
		if (!write_all(io_raw_fd, buf, len, (off_t)off) || fdatasync(io_raw_fd)) {
			complain("%s: plaintext write failed at %" PRIu64, device, off);
			ret = -EIO;
			goto out_io;
		}
		maybe_fault("after_chunk_write", idx, -1, 0, 0);
		off += len;
		cp->next_offset = htole64(off);
		if (!checkpoint_write(hdr_fd, 0, cp)) {
			complain("%s: detached header checkpoint write failed", header_file);
			ret = -EIO;
			goto out_io;
		}
		maybe_fault("after_chunk_commit", idx, -1, 0, 0);
	}
	if (ans_io) {
		map_io_close(ans_io);
		ans_io = NULL;
	}
	if (map_name[0]) {
		(void)map_remove(map_name);
		map_name[0] = '\0';
	}

	/* Wipe old ciphertext tail [data_size, disk->bytes) cleanly. */
	if (le32toh(cp->state) == STATE_BETWEEN_CHUNKS &&
	    !zero_range(io_raw_fd, data_size, disk->bytes - data_size)) {
		complain("%s: failed wiping ciphertext tail", device);
		ret = -EIO;
		goto out;
	}
	if (!restore_btrfs_supers(io_raw_fd, hdr_fd, cp, buf)) {
		complain("%s: cannot restore Btrfs superblocks, resume with %s",
			 device, header_file);
		ret = -EIO;
		goto out;
	}
	disk_flush_cache(io_raw_fd);
	ret = 0;
	goto out;

out_io:
	if (ans_io)
		map_io_close(ans_io);
out_map:
	if (map_name[0])
		(void)map_remove(map_name);
out:
	free(ct_buf);
	if (buf) {
		OPENSSL_cleanse(buf, chunk_size);
		free(buf);
	}
	return ret;
}

int migrate_ans_to_plain(const char *device, const char *key_file,
			 const char *header_file, bool yes)
{
	struct apple_sep_ans_key *ans_key = crypt_safe_alloc(sizeof(*ans_key));
	struct crypt_device *cd = NULL;
	struct volume vol;
	struct disk disk;
	struct migrate_checkpoint *cp = NULL;
	uint8_t *hdr_copy = NULL;
	uint64_t hdr_size = 0, ks_end = 0, data_size;
	size_t saved_len;
	int fd = -1, io_raw_fd = -1, hdr_fd = -1, ret, status = EXIT_FAILURE;
	char uuid[40];

	if (!header_file || !*header_file) {
		complain("decrypting FileVault SEP ANS requires --header-file on persistent storage");
		return EXIT_USAGE;
	}
	if (!ans_key)
		goto out;
	fd = claim_disk(device, O_RDWR, &disk);
	if (fd < 0 || !check_disk(device, &disk) ||
	    !check_partition(device, fd, &disk) || !check_apfs(device, fd) ||
	    check_driver())
		goto out;
	if (crypt_init(&cd, fd_path(fd).text) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		complain("%s: not a LUKS2 volume", device);
		goto out;
	}
	ret = header_read(cd, &vol, ans_key);
	if (ret) {
		complain_header(device, ret);
		goto out;
	}
	if (header_keyslots_bounds(cd, &hdr_size, &ks_end)) {
		complain("%s: cannot read keyslot bounds", device);
		goto out;
	}
	data_size = vol.size;
	if (!data_size && disk.bytes > vol.offset)
		data_size = (disk.bytes - vol.offset) & -(uint64_t)APPLE_SEP_ANS_SECTOR_SIZE;
	if (!data_size || vol.offset < CHUNK_DEFAULT ||
	    vol.offset > disk.bytes || data_size > disk.bytes - vol.offset) {
		complain("%s: invalid volume geometry for decrypt", device);
		goto out;
	}
	snprintf(uuid, sizeof(uuid), "%s", crypt_get_uuid(cd));
	if (!yes && !confirm_migrate(device, "decrypt FileVault SEP ANS volume to plaintext")) {
		complain("nothing changed");
		goto out;
	}
	ret = get_secret(cd, key_file, ans_key->secret);
	if (ret) {
		complain("%s: nothing opens it", device);
		status = EXIT_PASSPHRASE;
		goto out;
	}
	ret = ask_enclave(ENCLAVE_VERIFY, ans_key);
	if (ret) {
		complain("%s: enclave rejected record: %s", device, why(ret));
		status = exit_for(ret);
		goto out;
	}
	saved_len = (size_t)((ks_end + 4095ULL) & ~4095ULL);
	if (saved_len > vol.offset)
		saved_len = (size_t)vol.offset;
	hdr_copy = aligned_alloc_4k(saved_len);
	cp = calloc(1, sizeof(*cp));
	if (!hdr_copy || !cp || !read_all(fd, hdr_copy, saved_len, 0)) {
		complain("%s: cannot read ANS LUKS2 header", device);
		goto out;
	}

	/* Persist full source ANS header + initial checkpoint before touching disk. */
	hdr_fd = open(header_file, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (hdr_fd < 0) {
		complain("%s: cannot create detached header file: %s",
			 header_file, strerror(errno));
		goto out;
	}
	if (!write_all(hdr_fd, hdr_copy, saved_len, (off_t)J_OFF_TARGET_HDR) ||
	    fdatasync(hdr_fd)) {
		complain("%s: cannot write detached header backup", header_file);
		goto out;
	}
	cp->mode = htole32(MODE_ANS_TO_PLAIN);
	cp->state = htole32(STATE_BETWEEN_CHUNKS);
	cp->chunk_size = htole32(CHUNK_DEFAULT);
	cp->data_offset = htole64(vol.offset);
	cp->data_size = htole64(data_size);
	cp->plain_size = htole64(data_size);
	cp->journal_base = 0;
	cp->next_offset = 0;
	cp->target_hdr_len = htole32((uint32_t)saved_len);
	cp->ans_record_len = htole32(ans_key->record_len);
	memcpy(cp->ans_record, ans_key->record, ans_key->record_len);
	snprintf(cp->uuid, sizeof(cp->uuid), "%s", uuid);
	if (!sha256_buf(hdr_copy, saved_len, cp->target_hdr_sha256) ||
	    !checkpoint_write(hdr_fd, 0, cp) || fsync(hdr_fd) || !sync_parent(header_file)) {
		complain("%s: cannot commit initial decrypt checkpoint", header_file);
		goto out;
	}

	disk_flush_cache(fd);
	crypt_free(cd);
	cd = NULL;

	io_raw_fd = open_direct_raw(fd);
	if (io_raw_fd < 0) {
		complain("%s: cannot open raw I/O fd: %s", device, strerror(errno));
		goto out;
	}
	close(fd);
	fd = -1;

	ret = run_to_plain_steps(device, io_raw_fd, hdr_fd, header_file,
				 &disk, cp, ans_key, NULL);
	if (ret) {
		status = exit_for(ret);
		goto out;
	}
	printf("%s: decrypted FileVault SEP ANS -> plaintext (%" PRIu64 " bytes)\n",
	       device, data_size);
	status = EXIT_SUCCESS;
out:
	free(hdr_copy);
	free(cp);
	crypt_free(cd);
	crypt_safe_free(ans_key);
	if (hdr_fd >= 0)
		close(hdr_fd);
	if (io_raw_fd >= 0)
		close(io_raw_fd);
	if (fd >= 0)
		close(fd);
	return status;
}

int migrate_sw_to_plain(const char *device, const char *key_file,
			const char *header_file, bool yes)
{
	uint8_t *sw_key = crypt_safe_alloc(64);
	size_t sw_key_len = 64;
	struct crypt_device *cd = NULL;
	struct sw_volume sw;
	struct disk disk;
	struct migrate_checkpoint *cp = NULL;
	uint8_t *hdr_copy = NULL;
	uint64_t data_size;
	size_t saved_len;
	int fd = -1, io_raw_fd = -1, hdr_fd = -1, ret, status = EXIT_FAILURE;

	if (!header_file || !*header_file) {
		complain("decrypting SW LUKS2 requires --header-file on persistent storage");
		return EXIT_USAGE;
	}
	if (!sw_key)
		goto out;
	fd = claim_disk(device, O_RDWR, &disk);
	if (fd < 0 || !check_partition(device, fd, &disk) || !check_apfs(device, fd))
		goto out;
	if (crypt_init(&cd, fd_path(fd).text) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		complain("%s: not a LUKS2 volume", device);
		goto out;
	}
	ret = header_read_sw(cd, &sw);
	if (ret == -EINPROGRESS) {
		complain("%s: migration already in progress; run migrate --resume", device);
		goto out;
	}
	if (ret) {
		complain("%s: unsupported software LUKS2 volume (%s)", device, strerror(-ret));
		goto out;
	}
	data_size = sw.size;
	if (!data_size && disk.bytes > sw.offset)
		data_size = (disk.bytes - sw.offset) & -(uint64_t)APPLE_SEP_ANS_SECTOR_SIZE;
	if (!data_size || sw.offset < CHUNK_DEFAULT ||
	    sw.offset > disk.bytes || data_size > disk.bytes - sw.offset) {
		complain("%s: invalid volume geometry for decrypt", device);
		goto out;
	}
	if (!yes && !confirm_migrate(device, "decrypt Software LUKS2 volume to plaintext")) {
		complain("nothing changed");
		goto out;
	}
	sw_key_len = sw.key_size;
	ret = get_volume_key(cd, key_file, sw_key, &sw_key_len, NULL);
	if (ret || sw_key_len != sw.key_size) {
		complain("%s: nothing opens it", device);
		status = EXIT_PASSPHRASE;
		goto out;
	}
	saved_len = (size_t)((sw.keyslots_end + 4095ULL) & ~4095ULL);
	if (saved_len > sw.offset)
		saved_len = (size_t)sw.offset;
	hdr_copy = aligned_alloc_4k(saved_len);
	cp = calloc(1, sizeof(*cp));
	if (!hdr_copy || !cp || !read_all(fd, hdr_copy, saved_len, 0)) {
		complain("%s: cannot read SW LUKS2 header", device);
		goto out;
	}

	hdr_fd = open(header_file, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (hdr_fd < 0) {
		complain("%s: cannot create detached header file: %s",
			 header_file, strerror(errno));
		goto out;
	}
	if (!write_all(hdr_fd, hdr_copy, saved_len, (off_t)J_OFF_TARGET_HDR) ||
	    fdatasync(hdr_fd)) {
		complain("%s: cannot write detached header backup", header_file);
		goto out;
	}
	cp->mode = htole32(MODE_SW_TO_PLAIN);
	cp->state = htole32(STATE_BETWEEN_CHUNKS);
	cp->chunk_size = htole32(CHUNK_DEFAULT);
	cp->data_offset = htole64(sw.offset);
	cp->data_size = htole64(data_size);
	cp->sw_iv_tweak = htole64(sw.iv_tweak);
	cp->sw_sector_size = htole32(sw.sector_size);
	cp->sw_key_size = htole32(sw.key_size);
	cp->next_offset = 0;
	cp->target_hdr_len = htole32((uint32_t)saved_len);
	snprintf(cp->uuid, sizeof(cp->uuid), "%s", sw.uuid);
	if (!checkpoint_write(hdr_fd, 0, cp) || fsync(hdr_fd) || !sync_parent(header_file)) {
		complain("%s: cannot write detached checkpoint", header_file);
		goto out;
	}
	disk_flush_cache(fd);
	crypt_free(cd);
	cd = NULL;

	io_raw_fd = open_direct_raw(fd);
	if (io_raw_fd < 0) {
		complain("%s: cannot open raw I/O fd: %s", device, strerror(errno));
		goto out;
	}
	close(fd);
	fd = -1;

	ret = run_to_plain_steps(device, io_raw_fd, hdr_fd, header_file,
				 &disk, cp, NULL, sw_key);
	if (ret) {
		status = exit_for(ret);
		goto out;
	}
	printf("%s: decrypted SW LUKS2 -> plaintext (%" PRIu64 " bytes)\n",
	       device, data_size);
	status = EXIT_SUCCESS;
out:
	free(hdr_copy);
	free(cp);
	crypt_free(cd);
	crypt_safe_free(sw_key);
	if (hdr_fd >= 0)
		close(hdr_fd);
	if (io_raw_fd >= 0)
		close(io_raw_fd);
	if (fd >= 0)
		close(fd);
	return status;
}

/* ------------------------------------------------------------------- resume */

static bool find_on_disk_journal(int fd, uint64_t disk_bytes,
				 struct migrate_checkpoint *cp_out,
				 uint64_t *journal_base_out)
{
	uint64_t candidates[4];
	size_t n = 0;
	struct migrate_checkpoint best = {};
	bool found = false;

	if (disk_bytes >= HEADER_BYTES)
		candidates[n++] = HEADER_BYTES - ANCHOR_SIZE;
	if (disk_bytes >= REDUCE_BYTES)
		candidates[n++] = REDUCE_BYTES - ANCHOR_SIZE;
	if (disk_bytes >= HEADER_BYTES + ANCHOR_SIZE)
		candidates[n++] = disk_bytes - HEADER_BYTES - ANCHOR_SIZE;
	/* Also check custom data_offset if primary header at 0 is readable. */
	{
		struct crypt_device *cd = NULL;

		if (!crypt_init(&cd, fd_path(fd).text) && !crypt_load(cd, CRYPT_LUKS2, NULL)) {
			uint64_t off = crypt_get_data_offset(cd) * 512ULL;

			if (off >= ANCHOR_SIZE && off <= disk_bytes)
				candidates[n++] = off - ANCHOR_SIZE;
		}
		crypt_free(cd);
	}

	for (size_t i = 0; i < n; i++) {
		struct migrate_anchor a;
		struct migrate_checkpoint cp;

		if (!anchor_probe(fd, candidates[i], &a))
			continue;
		if (!checkpoint_read_latest(fd, le64toh(a.journal_base), &cp))
			continue;
		if (!found || le64toh(cp.seq) > le64toh(best.seq)) {
			best = cp;
			*journal_base_out = le64toh(a.journal_base);
			found = true;
		}
	}
	if (found)
		*cp_out = best;
	return found;
}

/* Unlock key from a backed-up LUKS2 header image + keyslots still on @disk_fd. */
static int unlock_from_backed_up_header(int disk_fd, uint64_t disk_bytes,
					uint64_t hdr_at, uint32_t hdr_len,
					uint64_t data_offset, const char *key_file,
					uint8_t *key_out, size_t *key_len)
{
	int mfd = memory_file(disk_bytes);
	struct crypt_device *cd = NULL;
	uint8_t *buf = NULL;
	int ret = -ENOMEM;

	if (mfd < 0)
		return ret;
	buf = aligned_alloc_4k(data_offset);
	if (!buf)
		goto out;
	/* Copy keyslots area from disk, then overlay clean backed-up binary+JSON headers. */
	if (!read_all(disk_fd, buf, data_offset, 0) ||
	    !read_all(disk_fd, buf, hdr_len, (off_t)hdr_at) ||
	    !write_all(mfd, buf, data_offset, 0)) {
		ret = -EIO;
		goto out;
	}
	ret = crypt_init(&cd, fd_path(mfd).text);
	if (!ret)
		ret = crypt_load(cd, CRYPT_LUKS2, NULL);
	if (!ret)
		ret = get_volume_key(cd, key_file, key_out, key_len, NULL);
out:
	crypt_free(cd);
	free(buf);
	close(mfd);
	return ret;
}

static int migrate_resume(const struct migrate_options *options)
{
	struct apple_sep_ans_key *ans_key = crypt_safe_alloc(sizeof(*ans_key));
	uint8_t *sw_key = crypt_safe_alloc(64);
	struct migrate_checkpoint *cp = calloc(1, sizeof(*cp));
	struct disk disk;
	uint64_t journal_base = 0;
	int fd = -1, io_raw_fd = -1, hdr_fd = -1, ret, status = EXIT_FAILURE;

	if (!ans_key || !sw_key || !cp)
		goto out;
	fd = claim_disk(options->device, O_RDWR, &disk);
	if (fd < 0 || !check_partition(options->device, fd, &disk) ||
	    !check_apfs(options->device, fd))
		goto out;

	/* Detached header resume path (ANS -> Plaintext or SW -> Plaintext). */
	if (options->header_file) {
		uint32_t saved_len, dmode;
		uint8_t *saved_hdr;
		int mfd;
		struct crypt_device *cd = NULL;
		struct volume vol;

		if (!persistent_storage(options->header_file))
			goto out;
		hdr_fd = open(options->header_file, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
		if (hdr_fd < 0 || !checkpoint_read_latest(hdr_fd, 0, cp) ||
		    fsync(hdr_fd) || !sync_parent(options->header_file)) {
			complain("%s: no valid decrypt checkpoint found",
				 options->header_file);
			goto out;
		}
		dmode = le32toh(cp->mode);
		if (dmode != MODE_ANS_TO_PLAIN && dmode != MODE_SW_TO_PLAIN) {
			complain("%s: unsupported detached checkpoint mode %u",
				 options->header_file, dmode);
			goto out;
		}
		if (dmode == MODE_ANS_TO_PLAIN &&
		    (!check_disk(options->device, &disk) || check_driver()))
			goto out;
		saved_len = le32toh(cp->target_hdr_len);
		saved_hdr = aligned_alloc_4k(saved_len);
		mfd = memory_file(disk.bytes);
		if (!saved_hdr || mfd < 0 ||
		    !read_all(hdr_fd, saved_hdr, saved_len, (off_t)J_OFF_TARGET_HDR) ||
		    !write_all(mfd, saved_hdr, saved_len, 0)) {
			free(saved_hdr);
			if (mfd >= 0)
				close(mfd);
			goto out;
		}
		free(saved_hdr);
		ret = crypt_init(&cd, fd_path(mfd).text);
		if (!ret)
			ret = crypt_load(cd, CRYPT_LUKS2, NULL);
		if (!ret) {
			if (dmode == MODE_ANS_TO_PLAIN) {
				ret = header_read(cd, &vol, ans_key);
				if (!ret)
					ret = get_secret(cd, options->key_file, ans_key->secret);
			} else {
				size_t klen = le32toh(cp->sw_key_size);

				ret = get_volume_key(cd, options->key_file, sw_key, &klen, NULL);
				if (!ret && klen != le32toh(cp->sw_key_size))
					ret = -EBADMSG;
			}
		}
		crypt_free(cd);
		close(mfd);
		if (ret) {
			complain("%s: nothing opens detached header", options->header_file);
			status = EXIT_PASSPHRASE;
			goto out;
		}
		io_raw_fd = open_direct_raw(fd);
		if (io_raw_fd < 0)
			goto out;
		close(fd);
		fd = -1;
		ret = run_to_plain_steps(options->device, io_raw_fd, hdr_fd,
					 options->header_file, &disk, cp,
					 dmode == MODE_ANS_TO_PLAIN ? ans_key : NULL,
					 dmode == MODE_SW_TO_PLAIN ? sw_key : NULL);
		if (!ret) {
			if (!options->keep_header && !shred_and_unlink(options->header_file))
				complain("%s: failed to remove recovery header",
					 options->header_file);
			printf("%s: resumed %s -> plaintext decrypt cleanly\n",
			       options->device,
			       dmode == MODE_ANS_TO_PLAIN ? "ANS" : "SW");
			status = EXIT_SUCCESS;
		} else {
			status = exit_for(ret);
		}
		goto out;
	}

	if (!check_disk(options->device, &disk) || check_driver())
		goto out;

	/* On-disk journal resume path (SW->ANS, ANS->SW, PLAIN->ANS). */
	if (!find_on_disk_journal(fd, disk.bytes, cp, &journal_base)) {
		complain("%s: no interrupted migration checkpoint found", options->device);
		goto out;
	}
	cp->journal_base = htole64(journal_base);

	/* If interrupted during final header commit, no keys are even needed! */
	if (le32toh(cp->state) == STATE_COMMIT_HEADER) {
		ret = commit_staged_header(options->device, fd, journal_base, cp);
		if (!ret) {
			printf("%s: resumed and finished final header commit\n", options->device);
			status = EXIT_SUCCESS;
		}
		goto out;
	}

	uint32_t mode = le32toh(cp->mode);

	if (mode == MODE_SW_TO_ANS || mode == MODE_ANS_TO_SW) {
		uint32_t src_hdr_len = le32toh(cp->src_hdr_len);
		uint64_t data_offset = le64toh(cp->data_offset);

		if (mode == MODE_SW_TO_ANS) {
			size_t klen = le32toh(cp->sw_key_size);

			ret = unlock_from_backed_up_header(
				fd, disk.bytes, journal_base + J_OFF_SRC_HDR, src_hdr_len,
				data_offset, options->key_file, sw_key, &klen);
			if (ret || klen != le32toh(cp->sw_key_size)) {
				complain("%s: nothing opens backed-up SW header", options->device);
				status = EXIT_PASSPHRASE;
				goto out;
			}
			ans_key->record_len = le32toh(cp->ans_record_len);
			if (ans_key->record_len > sizeof(ans_key->record)) {
				complain("%s: damaged ANS record in checkpoint", options->device);
				goto out;
			}
			memcpy(ans_key->record, cp->ans_record, ans_key->record_len);
			if (!unwrap_target_key(sw_key, klen, cp->wrapped_key_nonce,
					       cp->wrapped_key_ct,
					       APPLE_SEP_ANS_SECRET_SIZE,
					       cp->wrapped_key_tag, ans_key->secret)) {
				complain("%s: cannot unwrap target ANS secret from checkpoint",
					 options->device);
				goto out;
			}
		} else {
			size_t slen = APPLE_SEP_ANS_SECRET_SIZE;

			ret = unlock_from_backed_up_header(
				fd, disk.bytes, journal_base + J_OFF_SRC_HDR, src_hdr_len,
				data_offset, options->key_file, ans_key->secret, &slen);
			if (ret || slen != APPLE_SEP_ANS_SECRET_SIZE) {
				complain("%s: nothing opens backed-up ANS header", options->device);
				status = EXIT_PASSPHRASE;
				goto out;
			}
			ans_key->record_len = le32toh(cp->ans_record_len);
			if (ans_key->record_len > sizeof(ans_key->record)) {
				complain("%s: damaged ANS record in checkpoint", options->device);
				goto out;
			}
			memcpy(ans_key->record, cp->ans_record, ans_key->record_len);
			if (!unwrap_target_key(ans_key->secret, APPLE_SEP_ANS_SECRET_SIZE,
					       cp->wrapped_key_nonce, cp->wrapped_key_ct,
					       le32toh(cp->sw_key_size),
					       cp->wrapped_key_tag, sw_key)) {
				complain("%s: cannot unwrap target SW key from checkpoint",
					 options->device);
				goto out;
			}
		}
		disk_flush_cache(fd);
		io_raw_fd = open_direct_raw(fd);
		if (io_raw_fd < 0)
			goto out;
		close(fd);
		fd = -1;

		ret = run_sw_ans_chunks(options->device, io_raw_fd, &disk, cp,
					sw_key, le32toh(cp->sw_key_size), ans_key);
		if (!ret)
			ret = commit_staged_header(options->device, io_raw_fd,
						   journal_base, cp);
		if (!ret) {
			printf("%s: resumed %s migration cleanly\n", options->device,
			       mode == MODE_SW_TO_ANS ? "SW -> ANS" : "ANS -> SW");
			status = EXIT_SUCCESS;
		} else {
			status = exit_for(ret);
		}
		goto out;
	}

	if (mode == MODE_PLAIN_TO_ANS) {
		uint32_t hdr_len = le32toh(cp->target_hdr_len);
		uint8_t *staged = aligned_alloc_4k(hdr_len);
		int mfd = memory_file(disk.bytes);
		struct crypt_device *cd = NULL;
		struct volume vol;

		if (!staged || mfd < 0 ||
		    !read_all(fd, staged, hdr_len,
			      (off_t)(journal_base + J_OFF_TARGET_HDR)) ||
		    !write_all(mfd, staged, hdr_len, 0)) {
			free(staged);
			if (mfd >= 0)
				close(mfd);
			goto out;
		}
		free(staged);
		ret = crypt_init(&cd, fd_path(mfd).text);
		if (!ret)
			ret = crypt_load(cd, CRYPT_LUKS2, NULL);
		if (!ret)
			ret = header_read(cd, &vol, ans_key);
		if (!ret)
			ret = get_secret(cd, options->key_file, ans_key->secret);
		crypt_free(cd);
		close(mfd);
		if (ret) {
			complain("%s: nothing opens staged ANS header", options->device);
			status = EXIT_PASSPHRASE;
			goto out;
		}
		disk_flush_cache(fd);
		io_raw_fd = open_direct_raw(fd);
		if (io_raw_fd < 0)
			goto out;
		close(fd);
		fd = -1;

		ret = run_plain_to_ans_steps(options->device, io_raw_fd, &disk, cp, ans_key);
		if (!ret) {
			printf("%s: resumed plaintext -> ANS encryption cleanly\n",
			       options->device);
			status = EXIT_SUCCESS;
		} else {
			status = exit_for(ret);
		}
		goto out;
	}

	complain("%s: unknown migration mode %u", options->device, mode);
out:
	free(cp);
	crypt_safe_free(sw_key);
	crypt_safe_free(ans_key);
	if (hdr_fd >= 0)
		close(hdr_fd);
	if (io_raw_fd >= 0)
		close(io_raw_fd);
	if (fd >= 0)
		close(fd);
	return status;
}

bool migrate_has_pending_journal(const char *device, const char *header_file)
{
	struct migrate_checkpoint *cp = calloc(1, sizeof(*cp));
	struct disk disk;
	uint64_t jbase = 0;
	bool found = false;
	int fd = -1;

	if (!cp)
		return false;
	if (header_file) {
		int hfd = open(header_file, O_RDONLY | O_CLOEXEC);

		if (hfd >= 0) {
			found = checkpoint_read_latest(hfd, 0, cp);
			close(hfd);
		}
	}
	if (!found) {
		fd = open(device, O_RDONLY | O_CLOEXEC);
		if (fd >= 0 && !disk_get(fd, &disk))
			found = find_on_disk_journal(fd, disk.bytes, cp, &jbase);
	}
	if (fd >= 0)
		close(fd);
	free(cp);
	return found;
}

int cmd_migrate(const struct migrate_options *options)
{
	switch (options->action) {
	case MIGRATE_ACTION_TO_ANS:
		if (!options->experimental && !options->dry_run) {
			complain("migrate --to-ans needs --experimental: only J700 is verified across reboot");
			return EXIT_USAGE;
		}
		return migrate_to_ans(options);
	case MIGRATE_ACTION_TO_SW:
		return migrate_to_sw(options);
	case MIGRATE_ACTION_RESUME:
		return migrate_resume(options);
	default:
		return usage();
	}
}
