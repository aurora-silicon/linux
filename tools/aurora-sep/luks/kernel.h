/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What aurora-sep-luks asks of the kernel. kernel.c does it for real; the
 * tests link tests/mock-kernel.c in its place. Functions return 0 or -errno.
 */
#ifndef AURORA_SEP_LUKS_KERNEL_H
#define AURORA_SEP_LUKS_KERNEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <linux/apple-sep-ans.h>
#include <linux/apple_sep_attest.h>

struct crypt_device;

struct disk {
	uint64_t bytes;
	unsigned int major, minor;
};

struct mapping {
	bool exists;
	bool live;		/* has an active table */
	int users;
	unsigned int major, minor;
	char uuid[129];
};

struct map_io;

/* The enclave driver; loads its module if needed. */
int ans_info(struct apple_sep_ans_info *info);
int ans_create(struct apple_sep_ans_key *key);
int ans_verify(const struct apple_sep_ans_key *key);
int ans_load(const struct apple_sep_ans_load *load);

/* Native SEP measured-boot attestation and policy sealing (/dev/sep-attest). */
int sep_attest_info(struct sep_attest_info *info);
int sep_attest_mbl_read(uint8_t *buf, size_t cap, size_t *out_len);
int sep_policy_info(struct sep_attest_policy_info *info);
int sep_policy_seal(struct sep_attest_policy_seal *req);
int sep_policy_unseal(struct sep_attest_policy_unseal *req);
int sep_policy_lock_unseal(void);
int sep_policy_unseal_locked(bool *locked);

/* Activate a standard Software LUKS2 mapping using an unlocked volume key. */
int sw_map_activate(struct crypt_device *cd, const char *name,
		    const uint8_t *vk, size_t vk_len,
		    bool readonly, bool discards);

/* Open @path (with O_EXCL iff @exclusive) and query its disk geometry; returns fd >= 0 or -errno. */
int disk_open(const char *path, int mode, bool exclusive, struct disk *disk);
/* Size and number of the block device open at @fd. */
int disk_get(int fd, struct disk *disk);
/* Whether its controller takes enclave keys for 4096-byte units; -ENOTSUP. */
int disk_takes_enclave_keys(const struct disk *disk);
/* Flush kernel page cache on a block device (no-op on files/mock). */
void disk_flush_cache(int fd);

/*
 * The type of the partition open at @fd: a GUID from the disk's GPT, in lower
 * case. -ENODEV for a device that is no partition of a disk, -ENODATA for a
 * partition whose type cannot be read.
 */
#define PART_TYPE_LEN	36
int disk_part_type(int fd, const struct disk *disk, char type[static PART_TYPE_LEN + 1]);

/* Mapped devices. A new one has no table, and takes no I/O until resumed. */
int map_create(const char *name, const char *uuid, struct mapping *map);
int map_resume(const char *name);
int map_remove(const char *name);
int map_get(const char *name, struct mapping *map);

/*
 * Direct block I/O to an active ANS mapping. Buffers and offsets must be
 * 4096-byte aligned. In kernel.c this opens /dev/mapper/@name with O_DIRECT;
 * in mock-kernel.c it performs AES-256-XTS (iv_large_sectors) over @raw_fd
 * using the simulated enclave key loaded into @name.
 */
int map_io_open(const char *name, int raw_fd, uint64_t data_offset,
		uint64_t data_size, bool readonly, struct map_io **out);
ssize_t map_io_pread(struct map_io *io, void *buf, size_t len, uint64_t off);
ssize_t map_io_pwrite(struct map_io *io, const void *buf, size_t len, uint64_t off);
int map_io_sync(struct map_io *io);
void map_io_close(struct map_io *io);

#endif
