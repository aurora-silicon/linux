// SPDX-License-Identifier: GPL-2.0-only
/*
 * A pretend kernel for the tests of aurora-sep-luks. An enclave whose records
 * are HMACs under a made-up fused key, disks that are plain files, and
 * mappings that are files too, all in $MOCK_DIR:
 *
 *	uid		the enclave's fused key; a new one is another Mac
 *	calls		what was asked of the enclave, one line each
 *	answers		what the enclave said to each record that reached it
 *	fail-OP		"ERRNO COUNT SKIP": COUNT requests of kind OP fail, after
 *			SKIP more that do not
 *	plain-disk	if there, disks take no enclave keys
 *	busy-disk	if there, exclusive disk opens (O_EXCL) fail with EBUSY
 *	whole-disk	if there, disks are no partitions
 *	part-type	the type of every partition, unreadable if empty; without
 *			this file, that of a Linux file system
 *	map-NAME	a mapping: struct map_file
 *	sep-unseal-locked  if there, one-way policy unseal latch is engaged
 */
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <libcryptsetup.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "kernel.h"
#include "policy.h"
#include "record.h"

#define KEK_LEN		300
#define VEK_LEN		346
#define TAG_LEN		32

struct map_file {
	char uuid[129];
	uint32_t minor;
	uint32_t loaded, live;
	uint32_t data_minor, flags;
	uint64_t start, sectors;
	uint8_t key[32];
};

struct map_io {
	int raw_fd;
	uint64_t data_offset;
	uint64_t data_size;
	bool readonly;
	uint8_t xts_key[64];
};

static const char *at(const char *name)
{
	static char path[4096];
	const char *dir = getenv("MOCK_DIR");

	if (!dir)
		abort();
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	return path;
}

static bool read_file(const char *name, void *data, size_t len)
{
	FILE *f = fopen(at(name), "rb");
	bool good = f && fread(data, 1, len, f) == len;

	if (f)
		fclose(f);
	return good;
}

static void write_file(const char *name, const char *mode, const void *data, size_t len)
{
	FILE *f = fopen(at(name), mode);

	if (!f || fwrite(data, 1, len, f) != len || fclose(f))
		abort();
}

/* Note the request; fail it if a test wants that. */
static int called(const char *op)
{
	char name[32], line[32];
	int error, count, skip;
	FILE *f;

	snprintf(line, sizeof(line), "%s\n", op);
	write_file("calls", "ab", line, strlen(line));
	snprintf(name, sizeof(name), "fail-%s", op);
	f = fopen(at(name), "r");
	if (!f)
		return 0;
	if (fscanf(f, "%d %d %d", &error, &count, &skip) != 3)
		abort();
	fclose(f);
	if (!count)
		return 0;
	snprintf(line, sizeof(line), "%d %d %d\n", error, skip ? count : count - 1,
		 skip ? skip - 1 : 0);
	write_file(name, "wb", line, strlen(line));
	return skip ? 0 : -error;
}

/* A record's last bytes authenticate the rest, for what it was made from. */
static void tag(const uint8_t *record, size_t len, const uint8_t *from, size_t from_len,
		uint8_t out[TAG_LEN])
{
	uint8_t uid[32], message[2048];

	if (!read_file("uid", uid, sizeof(uid))) {
		if (getrandom(uid, sizeof(uid), 0) != sizeof(uid))
			abort();
		write_file("uid", "wb", uid, sizeof(uid));
	}
	memcpy(message, record, len - TAG_LEN);
	memcpy(message + len - TAG_LEN, from, from_len);
	if (!HMAC(EVP_sha256(), uid, sizeof(uid), message, len - TAG_LEN + from_len, out, NULL))
		abort();
}

static int enclave_unwrap(const struct apple_sep_ans_key *key, uint8_t volume[32])
{
	const struct apple_sep_ans_record *record = (const void *)key->record;
	const uint8_t *kek = record->data, *vek = kek + KEK_LEN;
	uint8_t want[TAG_LEN];

	if (key->record_len != sizeof(*record) + KEK_LEN + VEK_LEN + APPLE_SEP_ANS_MAC_SIZE)
		return -EKEYREJECTED;
	tag(kek, KEK_LEN, key->secret, sizeof(key->secret), want);
	if (memcmp(want, kek + KEK_LEN - TAG_LEN, TAG_LEN))
		return -EKEYREJECTED;
	tag(vek, VEK_LEN, kek, KEK_LEN, want);
	if (memcmp(want, vek + VEK_LEN - TAG_LEN, TAG_LEN))
		return -EKEYREJECTED;
	return EVP_Digest(vek, VEK_LEN, volume, NULL, EVP_sha256(), NULL) ? 0 : -EIO;
}

static int unwrap(const struct apple_sep_ans_key *key, uint8_t volume[32])
{
	const char *answer;
	int ret;

	if (!record_mac_good(key))
		return -EBADMSG;
	ret = enclave_unwrap(key, volume);
	answer = ret ? "refused\n" : "opened\n";
	write_file("answers", "ab", answer, strlen(answer));
	return ret;
}

int ans_info(struct apple_sep_ans_info *info)
{
	*info = (struct apple_sep_ans_info){
		.version = APPLE_SEP_ANS_VERSION,
		.record_version = APPLE_SEP_ANS_RECORD_VERSION,
		.secret_size = APPLE_SEP_ANS_SECRET_SIZE,
		.record_max = APPLE_SEP_ANS_RECORD_MAX,
		.sector_size = APPLE_SEP_ANS_SECTOR_SIZE,
	};
	return called("info");
}

int ans_create(struct apple_sep_ans_key *key)
{
	struct apple_sep_ans_record *record = (void *)key->record;
	uint8_t *kek = record->data, *vek = kek + KEK_LEN;
	int ret = called("create");

	if (ret)
		return ret;
	if (key->record_len || key->reserved)
		return -EINVAL;
	memcpy(record->magic, APPLE_SEP_ANS_RECORD_MAGIC, sizeof(record->magic));
	record->version = htole16(APPLE_SEP_ANS_RECORD_VERSION);
	record->kek_len = htole16(KEK_LEN);
	record->vek_len = htole16(VEK_LEN);
	if (getrandom(record->binding, 16, 0) != 16 ||
	    getrandom(kek, KEK_LEN - TAG_LEN, 0) != KEK_LEN - TAG_LEN ||
	    getrandom(vek, VEK_LEN - TAG_LEN, 0) != VEK_LEN - TAG_LEN)
		return -EIO;
	tag(kek, KEK_LEN, key->secret, sizeof(key->secret), kek + KEK_LEN - TAG_LEN);
	tag(vek, VEK_LEN, kek, KEK_LEN, vek + VEK_LEN - TAG_LEN);
	key->record_len = sizeof(*record) + KEK_LEN + VEK_LEN + APPLE_SEP_ANS_MAC_SIZE;
	if (!record_sign(key))
		return -EIO;
	memset(key->secret, 0, sizeof(key->secret));
	return 0;
}

int ans_verify(const struct apple_sep_ans_key *key)
{
	uint8_t volume[32];
	int ret = called("verify");

	return ret ? ret : unwrap(key, volume);
}

/* Call @visit for every mapping until it returns true. */
static bool each_map(bool (*visit)(const char *file, struct map_file *map, void *data), void *data)
{
	glob_t found = {};
	bool stop = false;

	if (!glob(at("map-*"), 0, NULL, &found))
		for (size_t i = 0; i < found.gl_pathc && !stop; i++) {
			const char *file = strrchr(found.gl_pathv[i], '/') + 1;
			struct map_file map;

			if (!read_file(file, &map, sizeof(map)))
				abort();
			stop = visit(file, &map, data);
		}
	globfree(&found);
	return stop;
}

static bool load_into(const char *file, struct map_file *map, void *data)
{
	const struct apple_sep_ans_load *load = data;

	if (map->minor != load->dm_minor)
		return false;
	map->loaded = 1;
	map->data_minor = load->data_minor;
	map->start = load->start;
	map->sectors = load->sectors;
	map->flags = load->flags;
	if (unwrap(&load->key, map->key))
		abort();
	write_file(file, "wb", map, sizeof(*map));
	return true;
}

int ans_load(const struct apple_sep_ans_load *load)
{
	uint8_t volume[32];
	int ret = called("load");

	if (!ret)
		ret = unwrap(&load->key, volume);
	if (ret)
		return ret;
	return each_map(load_into, (void *)load) ? 0 : -ENXIO;
}

int disk_open(const char *path, int mode, bool exclusive, struct disk *disk)
{
	int fd, ret;

	if (exclusive && !access(at("busy-disk"), F_OK))
		return -EBUSY;
	fd = open(path, mode | (exclusive ? O_EXCL : 0) | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = disk_get(fd, disk);
	if (ret) {
		close(fd);
		return ret;
	}
	return fd;
}

int disk_get(int fd, struct disk *disk)
{
	struct stat st;

	if (fstat(fd, &st))
		return -errno;
	disk->bytes = st.st_size;
	disk->major = 259;
	disk->minor = st.st_ino & 0xfffff;
	return 0;
}

void disk_flush_cache(int fd)
{
	(void)fsync(fd);
}

int disk_takes_enclave_keys(const struct disk *disk)
{
	(void)disk;
	return access(at("plain-disk"), F_OK) ? 0 : -ENOTSUP;
}

int disk_part_type(int fd, const struct disk *disk, char type[static PART_TYPE_LEN + 1])
{
	(void)fd;
	(void)disk;
	if (!access(at("whole-disk"), F_OK))
		return -ENODEV;
	strcpy(type, "0fc63daf-8483-4772-8e79-3d69d8477de4");
	if (!access(at("part-type"), F_OK) && !read_file("part-type", type, PART_TYPE_LEN))
		return -ENODATA;
	return 0;
}

static bool same_uuid(const char *file, struct map_file *map, void *data)
{
	(void)file;
	return !strcmp(map->uuid, data);
}

static bool next_minor(const char *file, struct map_file *map, void *data)
{
	uint32_t *minor = data;

	(void)file;
	if (map->minor >= *minor)
		*minor = map->minor + 1;
	return false;
}

int map_create(const char *name, const char *uuid, struct mapping *map)
{
	struct map_file file = {};
	char path[160];

	snprintf(path, sizeof(path), "map-%s", name);
	if (!access(at(path), F_OK) || each_map(same_uuid, (void *)uuid))
		return -EBUSY;
	snprintf(file.uuid, sizeof(file.uuid), "%s", uuid);
	each_map(next_minor, &file.minor);
	write_file(path, "wb", &file, sizeof(file));
	return map_get(name, map);
}

int map_resume(const char *name)
{
	struct map_file file;
	char path[160];
	int ret = called("resume");

	snprintf(path, sizeof(path), "map-%s", name);
	if (!read_file(path, &file, sizeof(file)))
		return -ENXIO;
	if (ret || !file.loaded)
		return ret ? ret : -EINVAL;
	file.live = 1;
	write_file(path, "wb", &file, sizeof(file));
	return 0;
}

int map_remove(const char *name)
{
	char path[160];
	int ret = called("remove");

	snprintf(path, sizeof(path), "map-%s", name);
	return ret ? ret : unlink(at(path)) ? -errno : 0;
}

int map_get(const char *name, struct mapping *map)
{
	struct map_file file;
	char path[160];

	memset(map, 0, sizeof(*map));
	snprintf(path, sizeof(path), "map-%s", name);
	if (!read_file(path, &file, sizeof(file)))
		return 0;
	map->exists = true;
	map->live = file.live;
	map->major = 253;
	map->minor = file.minor;
	memcpy(map->uuid, file.uuid, sizeof(map->uuid));
	return 0;
}

/*
 * Simulated ANS inline encryption: AES-256-XTS with 4096-byte sectors and
 * iv_large_sectors (DUN = byte_offset / 4096), matching dm-inlinecrypt.
 */
static int mock_ans_xts(const uint8_t key[64], bool encrypt, uint64_t byte_off,
			const uint8_t *in, uint8_t *out, size_t len)
{
	EVP_CIPHER_CTX *ctx;
	int ret = -EIO;

	if ((byte_off % APPLE_SEP_ANS_SECTOR_SIZE) || (len % APPLE_SEP_ANS_SECTOR_SIZE))
		return -EINVAL;
	ctx = EVP_CIPHER_CTX_new();
	if (!ctx)
		return -ENOMEM;
	for (size_t pos = 0; pos < len; pos += APPLE_SEP_ANS_SECTOR_SIZE) {
		uint64_t dun = (byte_off + pos) / APPLE_SEP_ANS_SECTOR_SIZE;
		uint8_t iv[16] = {};
		uint64_t le_dun = htole64(dun);
		int outl = 0;

		memcpy(iv, &le_dun, sizeof(le_dun));
		if (EVP_CipherInit_ex(ctx, EVP_aes_256_xts(), NULL, key, iv,
				      encrypt ? 1 : 0) != 1 ||
		    EVP_CIPHER_CTX_set_padding(ctx, 0) != 1 ||
		    EVP_CipherUpdate(ctx, out + pos, &outl, in + pos,
				     APPLE_SEP_ANS_SECTOR_SIZE) != 1 ||
		    outl != APPLE_SEP_ANS_SECTOR_SIZE)
			goto out;
	}
	ret = 0;
out:
	EVP_CIPHER_CTX_free(ctx);
	return ret;
}

int map_io_open(const char *name, int raw_fd, uint64_t data_offset,
		uint64_t data_size, bool readonly, struct map_io **out)
{
	struct map_file file;
	struct map_io *io;
	char path[160];

	snprintf(path, sizeof(path), "map-%s", name);
	if (!read_file(path, &file, sizeof(file)) || !file.live)
		return -ENXIO;
	io = calloc(1, sizeof(*io));
	if (!io)
		return -ENOMEM;
	io->raw_fd = raw_fd;
	io->data_offset = data_offset;
	io->data_size = data_size;
	io->readonly = readonly;
	if (!HMAC(EVP_sha256(), file.key, sizeof(file.key),
		  (const uint8_t *)"mock-ans-xts-k1", 15, io->xts_key, NULL) ||
	    !HMAC(EVP_sha256(), file.key, sizeof(file.key),
		  (const uint8_t *)"mock-ans-xts-k2", 15, io->xts_key + 32, NULL)) {
		free(io);
		return -EIO;
	}
	*out = io;
	return 0;
}

ssize_t map_io_pread(struct map_io *io, void *buf, size_t len, uint64_t off)
{
	void *mem = NULL;
	uint8_t *ct;
	size_t done = 0;
	int ret;

	if (off > io->data_size || len > io->data_size - off)
		return -EINVAL;
	if (!len)
		return 0;
	if (posix_memalign(&mem, APPLE_SEP_ANS_SECTOR_SIZE, len))
		return -ENOMEM;
	ct = mem;
	while (done < len) {
		ssize_t n = pread(io->raw_fd, ct + done, len - done,
				  (off_t)(io->data_offset + off + done));

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			free(ct);
			return n < 0 ? -errno : -EIO;
		}
		done += (size_t)n;
	}
	ret = mock_ans_xts(io->xts_key, false, off, ct, buf, len);
	free(ct);
	return ret ? ret : (ssize_t)len;
}

ssize_t map_io_pwrite(struct map_io *io, const void *buf, size_t len, uint64_t off)
{
	void *mem = NULL;
	uint8_t *ct;
	size_t done = 0;
	int ret;

	if (io->readonly)
		return -EROFS;
	if (off > io->data_size || len > io->data_size - off)
		return -EINVAL;
	if (!len)
		return 0;
	if (posix_memalign(&mem, APPLE_SEP_ANS_SECTOR_SIZE, len))
		return -ENOMEM;
	ct = mem;
	ret = mock_ans_xts(io->xts_key, true, off, buf, ct, len);
	if (ret) {
		free(ct);
		return ret;
	}
	while (done < len) {
		ssize_t n = pwrite(io->raw_fd, ct + done, len - done,
				   (off_t)(io->data_offset + off + done));

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			free(ct);
			return n < 0 ? -errno : -EIO;
		}
		done += (size_t)n;
	}
	free(ct);
	return (ssize_t)len;
}

int map_io_sync(struct map_io *io)
{
	return fdatasync(io->raw_fd) ? -errno : 0;
}

void map_io_close(struct map_io *io)
{
	if (!io)
		return;
	OPENSSL_cleanse(io->xts_key, sizeof(io->xts_key));
	free(io);
}

/* ------------------------------------------- simulated /dev/sep-attest */

#define MOCK_POLICY_MAGIC	"AURSEPP1"
#define MOCK_POLICY_VER		1U
#define MOCK_POLICY_HDR_LEN	136U
#define MOCK_GCM_IV_LEN		12U
#define MOCK_GCM_TAG_LEN	16U

static const uint8_t mock_csr_slot_uuid[16] = {
	0xeb, 0xf9, 0x55, 0xd9, 0xc5, 0x65, 0x5d, 0x26,
	0xa5, 0x9b, 0xab, 0xed, 0xaa, 0xfd, 0xcc, 0x7f,
};

static bool read_file_var(const char *name, uint8_t *buf, size_t cap, size_t *out_len)
{
	FILE *f = fopen(at(name), "rb");
	size_t n;

	if (!f)
		return false;
	n = fread(buf, 1, cap, f);
	if (ferror(f) || !feof(f)) {
		fclose(f);
		return false;
	}
	fclose(f);
	*out_len = n;
	return true;
}

static void mock_refkey_sym(uint8_t out_key[32])
{
	uint8_t uid[32];

	if (!read_file("uid", uid, sizeof(uid))) {
		if (getrandom(uid, sizeof(uid), 0) != sizeof(uid))
			abort();
		write_file("uid", "wb", uid, sizeof(uid));
	}
	if (!HMAC(EVP_sha256(), uid, sizeof(uid),
		  (const uint8_t *)"mock-sep-machine-refkey", 23, out_key, NULL))
		abort();
	OPENSSL_cleanse(uid, sizeof(uid));
}

static void mock_ensure_default_mbl(void)
{
	static const struct {
		uint32_t type;
		const char *name;
		uint8_t fill;
	} evs[] = {
		{ 1, "stage1", 0x11 },
		{ 2, "stage2", 0x22 },
		{ 3, "u-boot", 0x33 },
		{ 4, "dtb", 0x44 },
		{ 5, "vmlinuz", 0x55 },
		{ 6, "initramfs", 0x66 },
		{ 7, "cmdline", 0x77 },
		{ 8, "secboot", 0x88 },
		{ 9, "uki", 0x99 },
	};
	size_t n = sizeof(evs) / sizeof(*evs);
	size_t total = MBL_HEADER_LEN + n * MBL_ENTRY_LEN;
	uint8_t buf[MBL_HEADER_LEN + 9 * MBL_ENTRY_LEN];
	uint8_t csr[SEP_POLICY_DIGEST_LEN];
	uint32_t v;

	if (!access(at("sep-mbl"), F_OK))
		return;
	memset(buf, 0, sizeof(buf));
	memcpy(buf, "AURMBL01", 8);
	v = htole32(1);
	memcpy(buf + 8, &v, 4);
	v = htole32((uint32_t)n);
	memcpy(buf + 12, &v, 4);
	v = htole32(6);
	memcpy(buf + 16, &v, 4);
	v = htole32((uint32_t)total);
	memcpy(buf + 20, &v, 4);
	memcpy(buf + 24, mock_csr_slot_uuid, 16);
	for (size_t i = 0; i < n; i++) {
		uint8_t *e = buf + MBL_HEADER_LEN + i * MBL_ENTRY_LEN;

		v = htole32((uint32_t)i);
		memcpy(e, &v, 4);
		v = htole32(evs[i].type);
		memcpy(e + 4, &v, 4);
		v = htole32(1);
		memcpy(e + 8, &v, 4);
		memset(e + 16, evs[i].fill, 48);
		snprintf((char *)e + 64, 64, "%s", evs[i].name);
	}
	if (policy_mbl_recompute_csr(buf, total, csr))
		abort();
	memcpy(buf + 40, csr, sizeof(csr));
	write_file("sep-mbl", "wb", buf, total);
}

static bool mock_get_pnon(uint8_t out[SEP_POLICY_DIGEST_LEN])
{
	if (!access(at("sep-no-pnon"), F_OK))
		return false;
	if (read_file("sep-pnon-digest", out, SEP_POLICY_DIGEST_LEN))
		return true;
	memset(out, 0xaa, SEP_POLICY_DIGEST_LEN);
	write_file("sep-pnon-digest", "wb", out, SEP_POLICY_DIGEST_LEN);
	return true;
}

static bool mock_get_os_uuid(uint8_t out[16])
{
	static const uint8_t dflt[16] = {
		0x41, 0x55, 0x52, 0x4f, 0x52, 0x41, 0x4f, 0x53,
		0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
	};

	if (!access(at("sep-no-os-uuid"), F_OK))
		return false;
	if (read_file("sep-os-uuid", out, 16))
		return true;
	memcpy(out, dflt, 16);
	write_file("sep-os-uuid", "wb", out, 16);
	return true;
}

static int mock_load_mbl(uint8_t *buf, size_t cap, size_t *out_len,
			 uint8_t csr[SEP_POLICY_DIGEST_LEN], bool *locked_out)
{
	if (!access(at("sep-no-handoff"), F_OK))
		return -ENODATA;
	mock_ensure_default_mbl();
	if (!read_file_var("sep-mbl", buf, cap, out_len) || *out_len < MBL_HEADER_LEN)
		return -EINVAL;
	if (policy_mbl_recompute_csr(buf, *out_len, csr))
		return -EINVAL;
	*locked_out = access(at("sep-csr-unlocked"), F_OK) != 0;
	return 0;
}

static bool mock_pin_tag(const uint8_t salt[16], const uint8_t pin_auth[SEP_POLICY_PIN_AUTH_LEN],
			 uint32_t bank_mask, uint32_t policy_flags,
			 const uint8_t digest[SEP_POLICY_DIGEST_LEN], uint8_t out[32])
{
	uint8_t msg[18 + SEP_POLICY_PIN_AUTH_LEN + 4 + 4 + SEP_POLICY_DIGEST_LEN];
	uint32_t bm = htole32(bank_mask);
	uint32_t pf = htole32(policy_flags);
	unsigned int len = 0;
	bool ok;

	memcpy(msg, "AURORA-SEP-PIN-V1", 18);
	memcpy(msg + 18, pin_auth, SEP_POLICY_PIN_AUTH_LEN);
	memcpy(msg + 50, &bm, 4);
	memcpy(msg + 54, &pf, 4);
	memcpy(msg + 58, digest, SEP_POLICY_DIGEST_LEN);
	ok = HMAC(EVP_sha256(), salt, 16, msg, sizeof(msg), out, &len) && len == 32;
	OPENSSL_cleanse(msg, sizeof(msg));
	return ok;
}

int sep_attest_info(struct sep_attest_info *info)
{
	uint8_t mbl[MBL_MAX_LEN], csr[SEP_POLICY_DIGEST_LEN];
	size_t mbl_len = 0;
	bool locked = false;
	int ret = called("attest-info");

	if (ret)
		return ret;
	memset(info, 0, sizeof(*info));
	info->version = 1;
	info->sks_ready = 1;
	info->pnon_available = access(at("sep-no-pnon"), F_OK) != 0;
	info->machine_refkey_present = 1;
	if (!mock_load_mbl(mbl, sizeof(mbl), &mbl_len, csr, &locked)) {
		info->handoff_active = 1;
		info->csr_locked = locked ? 1 : 0;
		info->mbl_len = (uint32_t)mbl_len;
		memcpy(info->csr_slot_uuid, mock_csr_slot_uuid, 16);
		info->csr_slot_flags = locked ? 6 : 2;
		memcpy(info->csr_digest, csr, sizeof(csr));
	}
	return 0;
}

int sep_attest_mbl_read(uint8_t *buf, size_t cap, size_t *out_len)
{
	uint8_t csr[SEP_POLICY_DIGEST_LEN];
	bool locked = false;
	int ret = called("attest-mbl");

	if (ret)
		return ret;
	return mock_load_mbl(buf, cap, out_len, csr, &locked);
}

int sep_policy_info(struct sep_attest_policy_info *info)
{
	uint8_t mbl[MBL_MAX_LEN], csr[SEP_POLICY_DIGEST_LEN];
	size_t mbl_len = 0;
	bool locked = false;
	int ret = called("policy-info");

	if (ret)
		return ret;
	memset(info, 0, sizeof(*info));
	info->version = SEP_POLICY_ABI_VERSION;
	info->enforcing_chain = access(at("sep-not-enforcing"), F_OK) != 0;
	info->sks_ready = 1;
	info->machine_refkey_present = 1;
	info->has_pnon_digest = mock_get_pnon(info->pnon_digest) ? 1 : 0;
	info->has_os_uuid = mock_get_os_uuid(info->os_uuid) ? 1 : 0;
	if (!mock_load_mbl(mbl, sizeof(mbl), &mbl_len, csr, &locked)) {
		info->handoff_locked = locked ? 1 : 0;
		memcpy(info->csr_digest, csr, sizeof(csr));
		if (locked) {
			info->available_banks |= SEP_POLICY_BANK_CSR_FINAL;
			for (size_t off = MBL_HEADER_LEN; off + MBL_ENTRY_LEN <= mbl_len;
			     off += MBL_ENTRY_LEN) {
				uint32_t ty;

				memcpy(&ty, mbl + off + 4, 4);
				ty = le32toh(ty);
				if (ty >= 1 && ty <= 9)
					info->available_banks |= 1U << ty;
			}
		}
	}
	if (info->has_pnon_digest)
		info->available_banks |= SEP_POLICY_BANK_LOCAL_POLICY;
	if (info->has_os_uuid)
		info->available_banks |= SEP_POLICY_BANK_OS_UUID;
	return 0;
}

int sep_policy_seal(struct sep_attest_policy_seal *req)
{
	uint8_t mbl[MBL_MAX_LEN], csr[SEP_POLICY_DIGEST_LEN];
	uint8_t pnon[SEP_POLICY_DIGEST_LEN], os_uuid[16];
	uint8_t payload[MOCK_POLICY_HDR_LEN + SEP_POLICY_SECRET_MAX];
	uint8_t pin_auth[SEP_POLICY_PIN_AUTH_LEN], pin_salt[16] = {}, pin_tag[32] = {};
	uint8_t secret[SEP_POLICY_SECRET_MAX], key[32], iv[MOCK_GCM_IV_LEN];
	uint8_t digest[SEP_POLICY_DIGEST_LEN];
	bool locked = false, has_pnon, has_uuid, enforcing;
	uint32_t pflags, v;
	size_t mbl_len = 0, plen;
	EVP_CIPHER_CTX *ctx = NULL;
	int outl = 0, finl = 0, ret;

	ret = called("policy-seal");
	if (ret)
		return ret;
	memcpy(pin_auth, req->pin_auth, sizeof(pin_auth));
	OPENSSL_cleanse(req->pin_auth, sizeof(req->pin_auth));
	if (!(req->flags & SEP_POLICY_FLAG_GEN_RANDOM))
		memcpy(secret, req->secret, sizeof(secret));
	OPENSSL_cleanse(req->secret, sizeof(req->secret));
	req->sealed_len = 0;
	memset(req->sealed, 0, sizeof(req->sealed));

	if ((req->flags & ~SEP_POLICY_SEAL_FLAGS_MASK) || !req->bank_mask ||
	    (req->bank_mask & ~SEP_POLICY_BANK_ALL) ||
	    req->secret_len < SEP_POLICY_SECRET_MIN ||
	    req->secret_len > SEP_POLICY_SECRET_MAX) {
		ret = -EINVAL;
		goto out;
	}
	ret = mock_load_mbl(mbl, sizeof(mbl), &mbl_len, csr, &locked);
	if (ret)
		goto out;
	if (!locked) {
		ret = -EACCES;
		goto out;
	}
	has_pnon = mock_get_pnon(pnon);
	has_uuid = mock_get_os_uuid(os_uuid);
	enforcing = access(at("sep-not-enforcing"), F_OK) != 0;

	if ((req->bank_mask & SEP_POLICY_BANK_OS_UUID) && !has_uuid) {
		ret = -ENOKEY;
		goto out;
	}
	if (req->flags & SEP_POLICY_FLAG_EXPLICIT_DIGEST) {
		struct sep_attest_policy_info info;

		ret = sep_policy_info(&info);
		if (ret)
			goto out;
		if (req->bank_mask & ~info.available_banks) {
			ret = -EINVAL;
			goto out;
		}
		memcpy(digest, req->policy_digest, sizeof(digest));
	} else {
		if ((req->flags & SEP_POLICY_FLAG_REQUIRE_ENFORCING) && !enforcing) {
			ret = -EACCES;
			goto out;
		}
		ret = policy_compute_digest(req->bank_mask, csr, mbl, mbl_len,
					    has_pnon ? pnon : NULL,
					    has_uuid ? os_uuid : NULL, digest);
		if (ret)
			goto out;
	}
	if (req->flags & SEP_POLICY_FLAG_GEN_RANDOM) {
		if (getrandom(secret, req->secret_len, 0) != (ssize_t)req->secret_len) {
			ret = -EIO;
			goto out;
		}
	}
	pflags = req->flags & (SEP_POLICY_FLAG_REQUIRE_ENFORCING | SEP_POLICY_FLAG_PIN_AUTH);
	if (pflags & SEP_POLICY_FLAG_PIN_AUTH) {
		if (getrandom(pin_salt, sizeof(pin_salt), 0) != sizeof(pin_salt) ||
		    !mock_pin_tag(pin_salt, pin_auth, req->bank_mask, pflags, digest, pin_tag)) {
			ret = -EIO;
			goto out;
		}
	}

	plen = MOCK_POLICY_HDR_LEN + req->secret_len;
	memset(payload, 0, plen);
	memcpy(payload, MOCK_POLICY_MAGIC, 8);
	v = htole32(MOCK_POLICY_VER);
	memcpy(payload + 8, &v, 4);
	v = htole32(pflags);
	memcpy(payload + 12, &v, 4);
	v = htole32(req->bank_mask);
	memcpy(payload + 16, &v, 4);
	memcpy(payload + 20, digest, SEP_POLICY_DIGEST_LEN);
	if (req->bank_mask & SEP_POLICY_BANK_OS_UUID)
		memcpy(payload + 68, os_uuid, 16);
	memcpy(payload + 84, pin_salt, 16);
	memcpy(payload + 100, pin_tag, 32);
	v = htole32(req->secret_len);
	memcpy(payload + 132, &v, 4);
	memcpy(payload + 136, secret, req->secret_len);

	if (MOCK_GCM_IV_LEN + plen + MOCK_GCM_TAG_LEN > SEP_POLICY_BLOB_MAX) {
		ret = -EOVERFLOW;
		goto out;
	}
	mock_refkey_sym(key);
	if (getrandom(iv, sizeof(iv), 0) != sizeof(iv)) {
		ret = -EIO;
		goto out;
	}
	ctx = EVP_CIPHER_CTX_new();
	if (!ctx ||
	    EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1 ||
	    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, sizeof(iv), NULL) != 1 ||
	    EVP_EncryptInit_ex(ctx, NULL, NULL, key, iv) != 1 ||
	    EVP_EncryptUpdate(ctx, req->sealed + MOCK_GCM_IV_LEN, &outl,
			      payload, (int)plen) != 1 ||
	    EVP_EncryptFinal_ex(ctx, req->sealed + MOCK_GCM_IV_LEN + outl, &finl) != 1 ||
	    (size_t)(outl + finl) != plen ||
	    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, MOCK_GCM_TAG_LEN,
				req->sealed + MOCK_GCM_IV_LEN + plen) != 1) {
		ret = -EIO;
		goto out;
	}
	memcpy(req->sealed, iv, MOCK_GCM_IV_LEN);
	req->sealed_len = (uint32_t)(MOCK_GCM_IV_LEN + plen + MOCK_GCM_TAG_LEN);
	memcpy(req->policy_digest, digest, sizeof(digest));
	if (req->flags & SEP_POLICY_FLAG_GEN_RANDOM)
		memcpy(req->secret, secret, req->secret_len);
	ret = 0;
out:
	EVP_CIPHER_CTX_free(ctx);
	OPENSSL_cleanse(key, sizeof(key));
	OPENSSL_cleanse(payload, sizeof(payload));
	OPENSSL_cleanse(pin_auth, sizeof(pin_auth));
	OPENSSL_cleanse(pin_salt, sizeof(pin_salt));
	OPENSSL_cleanse(pin_tag, sizeof(pin_tag));
	OPENSSL_cleanse(secret, sizeof(secret));
	return ret;
}

int sep_policy_unseal(struct sep_attest_policy_unseal *req)
{
	uint8_t mbl[MBL_MAX_LEN], csr[SEP_POLICY_DIGEST_LEN];
	uint8_t pnon[SEP_POLICY_DIGEST_LEN], os_uuid[16];
	uint8_t payload[MOCK_POLICY_HDR_LEN + SEP_POLICY_SECRET_MAX];
	uint8_t pin_auth[SEP_POLICY_PIN_AUTH_LEN], expected_tag[32];
	uint8_t key[32], live_digest[SEP_POLICY_DIGEST_LEN];
	bool locked = false, has_pnon, has_uuid, enforcing;
	uint32_t ver, pflags, bank_mask, slen;
	size_t mbl_len = 0, plen;
	EVP_CIPHER_CTX *ctx = NULL;
	int outl = 0, finl = 0, ret;

	ret = called("policy-unseal");
	if (ret)
		return ret;
	memcpy(pin_auth, req->pin_auth, sizeof(pin_auth));
	OPENSSL_cleanse(req->pin_auth, sizeof(req->pin_auth));
	OPENSSL_cleanse(req->secret, sizeof(req->secret));
	req->bank_mask = 0;
	req->policy_flags = 0;
	req->secret_len = 0;
	memset(req->policy_digest, 0, sizeof(req->policy_digest));

	if (req->reserved || (req->flags & ~SEP_POLICY_UNSEAL_FLAGS_MASK) ||
	    !req->sealed_len || req->sealed_len > SEP_POLICY_BLOB_MAX) {
		ret = -EINVAL;
		goto out;
	}
	if (!access(at("sep-unseal-locked"), F_OK)) {
		ret = -EKEYREVOKED;
		goto out;
	}
	ret = mock_load_mbl(mbl, sizeof(mbl), &mbl_len, csr, &locked);
	if (ret)
		goto out;
	if (!locked) {
		ret = -EACCES;
		goto out;
	}
	if (req->sealed_len <= MOCK_GCM_IV_LEN + MOCK_GCM_TAG_LEN) {
		ret = -EKEYREJECTED;
		goto out;
	}
	plen = req->sealed_len - MOCK_GCM_IV_LEN - MOCK_GCM_TAG_LEN;
	if (plen > sizeof(payload)) {
		ret = -EKEYREJECTED;
		goto out;
	}
	mock_refkey_sym(key);
	ctx = EVP_CIPHER_CTX_new();
	if (!ctx ||
	    EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1 ||
	    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, MOCK_GCM_IV_LEN, NULL) != 1 ||
	    EVP_DecryptInit_ex(ctx, NULL, NULL, key, req->sealed) != 1 ||
	    EVP_DecryptUpdate(ctx, payload, &outl, req->sealed + MOCK_GCM_IV_LEN,
			      (int)plen) != 1 ||
	    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, MOCK_GCM_TAG_LEN,
				(void *)(req->sealed + MOCK_GCM_IV_LEN + plen)) != 1 ||
	    EVP_DecryptFinal_ex(ctx, payload + outl, &finl) != 1 ||
	    (size_t)(outl + finl) != plen) {
		ret = -EKEYREJECTED;
		goto out;
	}

	/* Opt-in fixture for testing the LUKS keyslot independently of the tag check. */
	if (!access(at("capture-policy-payload"), F_OK))
		write_file("capture-policy-payload", "wb", payload, plen);

	if (plen < MOCK_POLICY_HDR_LEN + SEP_POLICY_SECRET_MIN ||
	    memcmp(payload, MOCK_POLICY_MAGIC, 8)) {
		ret = -EBADMSG;
		goto out;
	}
	memcpy(&ver, payload + 8, 4);
	memcpy(&pflags, payload + 12, 4);
	memcpy(&bank_mask, payload + 16, 4);
	memcpy(&slen, payload + 132, 4);
	ver = le32toh(ver);
	pflags = le32toh(pflags);
	bank_mask = le32toh(bank_mask);
	slen = le32toh(slen);
	if (ver != MOCK_POLICY_VER ||
	    (pflags & ~(SEP_POLICY_FLAG_REQUIRE_ENFORCING | SEP_POLICY_FLAG_PIN_AUTH)) ||
	    !bank_mask || (bank_mask & ~SEP_POLICY_BANK_ALL) ||
	    slen < SEP_POLICY_SECRET_MIN || slen > SEP_POLICY_SECRET_MAX ||
	    plen != MOCK_POLICY_HDR_LEN + slen) {
		ret = -EBADMSG;
		goto out;
	}

	has_pnon = mock_get_pnon(pnon);
	has_uuid = mock_get_os_uuid(os_uuid);
	enforcing = access(at("sep-not-enforcing"), F_OK) != 0;

	if ((pflags & SEP_POLICY_FLAG_REQUIRE_ENFORCING) && !enforcing) {
		ret = -EACCES;
		goto out;
	}
	if (bank_mask & SEP_POLICY_BANK_OS_UUID) {
		if (!has_uuid) {
			ret = -ENOKEY;
			goto out;
		}
		if (CRYPTO_memcmp(os_uuid, payload + 68, 16)) {
			ret = -EXDEV;
			goto out;
		}
	}
	ret = policy_compute_digest(bank_mask, csr, mbl, mbl_len,
				    has_pnon ? pnon : NULL,
				    has_uuid ? os_uuid : NULL, live_digest);
	if (ret)
		goto out;
	if (CRYPTO_memcmp(live_digest, payload + 20, SEP_POLICY_DIGEST_LEN)) {
		ret = -EKEYREJECTED;
		goto out;
	}
	if (pflags & SEP_POLICY_FLAG_PIN_AUTH) {
		if (!(req->flags & SEP_POLICY_FLAG_PIN_AUTH)) {
			ret = -ENOANO;
			goto out;
		}
		if (!mock_pin_tag(payload + 84, pin_auth, bank_mask, pflags,
				  payload + 20, expected_tag) ||
		    CRYPTO_memcmp(expected_tag, payload + 100, 32)) {
			ret = -EACCES;
			goto out;
		}
	}
	req->bank_mask = bank_mask;
	req->policy_flags = pflags;
	req->secret_len = slen;
	memcpy(req->policy_digest, payload + 20, SEP_POLICY_DIGEST_LEN);
	memcpy(req->secret, payload + 136, slen);
	ret = 0;
out:
	EVP_CIPHER_CTX_free(ctx);
	OPENSSL_cleanse(key, sizeof(key));
	OPENSSL_cleanse(payload, sizeof(payload));
	OPENSSL_cleanse(pin_auth, sizeof(pin_auth));
	OPENSSL_cleanse(expected_tag, sizeof(expected_tag));
	return ret;
}

int sep_policy_lock_unseal(void)
{
	int ret = called("policy-lock-unseal");

	if (ret)
		return ret;
	write_file("sep-unseal-locked", "wb", "1\n", 2);
	return 0;
}

int sep_policy_unseal_locked(bool *locked)
{
	int ret = called("policy-unseal-state");

	if (ret)
		return ret;
	*locked = access(at("sep-unseal-locked"), F_OK) == 0;
	return 0;
}

int sw_map_activate(struct crypt_device *cd, const char *name,
		    const uint8_t *vk, size_t vk_len,
		    bool readonly, bool discards)
{
	struct map_file file = {};
	char path[160], uuid[129];
	const char *luuid = crypt_get_uuid(cd);
	int ret = called("sw-activate");

	if (ret)
		return ret;
	snprintf(uuid, sizeof(uuid), "CRYPT-LUKS2-%s", luuid ? luuid : "");
	snprintf(path, sizeof(path), "map-%s", name);
	if (!access(at(path), F_OK) || each_map(same_uuid, uuid))
		return -EBUSY;
	snprintf(file.uuid, sizeof(file.uuid), "%s", uuid);
	each_map(next_minor, &file.minor);
	file.loaded = 1;
	file.live = 1;
	file.flags = (readonly ? APPLE_SEP_ANS_READONLY : 0) |
		     (discards ? APPLE_SEP_ANS_ALLOW_DISCARDS : 0);
	if (!EVP_Digest(vk, vk_len, file.key, NULL, EVP_sha256(), NULL))
		return -EIO;
	write_file(path, "wb", &file, sizeof(file));
	return 0;
}
