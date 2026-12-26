/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared internal helpers for aurora-sep-luks, migrate, and root commands.
 *
 * Copyright 2026 Dj
 */
#ifndef AURORA_SEP_LUKS_COMMON_H
#define AURORA_SEP_LUKS_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <libcryptsetup.h>
#include <linux/apple-sep-ans.h>

#include "kernel.h"

#define BTRFS_SUPER_OFFSET	65536ULL
#define BTRFS_SUPER_LEN		4096U
#define BTRFS_MAGIC		"_BHRfS_M"
#define BTRFS_MAGIC_OFF		0x40U
#define HEADER_BYTES	(16U << 20)
#define REDUCE_BYTES	(32U << 20)
#define UUID_PREFIX	"AURORA-SEP-ANS-"
#define PASSPHRASE_MAX	512
#define PIN_MAX		128

enum {
	EXIT_USAGE = 2,
	EXIT_PASSPHRASE = 3,	/* no keyslot opens */
	EXIT_ENCLAVE = 4,	/* the enclave refused, or the record is damaged */
};

enum enclave_request {
	ENCLAVE_CREATE,
	ENCLAVE_VERIFY,
	ENCLAVE_LOAD,
};

struct passphrase {
	char *bytes;		/* crypt_safe_free() */
	size_t len;
};

struct fd_path {
	char text[32];
};

[[gnu::format(printf, 1, 2)]]
void complain(const char *format, ...);
int usage(void);

const char *why(int error);
const char *why_no_key(int error);
int exit_for(int error);
int check_driver(void);
int ask_enclave(enum enclave_request request, void *arg);
bool new_secret(struct apple_sep_ans_key *key);
int new_record(struct apple_sep_ans_key *key);

bool prompt_passphrase(const char *question, size_t max, struct passphrase *out);
bool read_key_file(struct crypt_device *cd, const char *path, struct passphrase *out);
bool new_passphrase(struct crypt_device *cd, const char *key_file,
		    struct passphrase *out);
int secret_from_passphrase(struct crypt_device *cd, const struct passphrase *pass,
			   uint8_t *secret);
int get_secret(struct crypt_device *cd, const char *key_file, uint8_t *secret);
int get_volume_key(struct crypt_device *cd, const char *key_file,
		   uint8_t *vk, size_t *vk_len, struct passphrase *used_pass);
int get_volume_key_opts(struct crypt_device *cd, const char *key_file,
			const char *pin_file, bool allow_policy,
			bool no_fallback, bool no_prompt,
			uint8_t *vk, size_t *vk_len,
			struct passphrase *used_pass);

struct fd_path fd_path(int fd);
int claim_disk(const char *path, int mode, struct disk *disk);
int open_disk_shared(const char *path, int mode, struct disk *disk);
bool check_disk(const char *path, const struct disk *disk);
bool check_partition(const char *path, int fd, const struct disk *disk);
bool check_apfs(const char *path, int fd);
bool read_all(int fd, uint8_t *bytes, size_t len, off_t at);
bool write_all(int fd, const uint8_t *bytes, size_t len, off_t at);
bool shred_and_unlink(const char *path);
bool sync_parent(const char *path);
bool persistent_storage(const char *path);
bool check_writable(const char *path, int fd);
int memory_file(uint64_t bytes);
bool write_header_buf(const char *path, int fd, const uint8_t *image, size_t len);
void complain_header(const char *device, int error);
bool parse_iterations(const char *text, uint32_t *value);
bool good_name(const char *name);
int read_ans_volume_fd(int fd, const struct passphrase *pass,
		       struct apple_sep_ans_key *key, char uuid[static 40]);

/* Build a complete ANS LUKS2 header (headers + keyslot 0) in a memfd. */
int build_ans_header_image(uint64_t disk_bytes, uint64_t data_offset,
			   const char *uuid, uint32_t pbkdf2_iterations,
			   const struct passphrase *pass,
			   const struct apple_sep_ans_key *key,
			   uint8_t **image_out, size_t *image_len_out,
			   char uuid_out[static 40]);

/* Build a complete SW LUKS2 header (headers + keyslot 0) in a memfd. */
int build_sw_header_image(uint64_t disk_bytes, uint64_t data_offset,
			  const char *uuid, uint32_t pbkdf2_iterations,
			  const struct passphrase *pass,
			  const uint8_t *vk, size_t vk_len,
			  uint32_t sector_size,
			  uint8_t **image_out, size_t *image_len_out,
			  char uuid_out[static 40]);

#endif
