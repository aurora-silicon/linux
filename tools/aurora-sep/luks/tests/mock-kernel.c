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
 *	whole-disk	if there, disks are no partitions
 *	part-type	the type of every partition, unreadable if empty; without
 *			this file, that of a Linux file system
 *	map-NAME	a mapping: struct map_file
 */
#include <endian.h>
#include <errno.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "kernel.h"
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
