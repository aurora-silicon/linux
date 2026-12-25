/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note OR MIT */
/* Copyright 2026 Dj */
/*
 * Volume keys that only the Secure Enclave can open, for disks encrypted by
 * the ANS storage controller (/dev/apple-sep-ans, root only).
 *
 * Userspace keeps two things: a 32-byte random secret, held by a LUKS2 header
 * and protected by its keyslots, and a record, which is not secret. Opening a
 * volume hands both to the kernel. The kernel has the Secure Enclave open the
 * record with the secret and loads the resulting key into a device-mapper
 * table. The key never crosses this interface, in either direction: not the
 * AES key, which stays in the enclave, and not its form wrapped for the
 * storage controller, which is good until the next boot.
 */

#ifndef _UAPI_LINUX_APPLE_SEP_ANS_H
#define _UAPI_LINUX_APPLE_SEP_ANS_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define APPLE_SEP_ANS_VERSION		1

#define APPLE_SEP_ANS_SECRET_SIZE	32
#define APPLE_SEP_ANS_SECTOR_SIZE	4096
#define APPLE_SEP_ANS_WRAPPED_MAX	528
#define APPLE_SEP_ANS_MAC_SIZE		32

#define APPLE_SEP_ANS_RECORD_MAGIC	"AURSEANS"
#define APPLE_SEP_ANS_RECORD_VERSION	1
#define APPLE_SEP_ANS_MAC_LABEL		"aurora-sep-ans record v1"

/**
 * struct apple_sep_ans_record - what a volume keeps next to its keyslots
 * @magic: %APPLE_SEP_ANS_RECORD_MAGIC, without its NUL
 * @version: %APPLE_SEP_ANS_RECORD_VERSION
 * @kek_len: length of the wrapped key encryption key
 * @vek_len: length of the wrapped volume key
 * @reserved: 0
 * @binding: random identifier both keys were made for
 * @data: the wrapped key encryption key, the wrapped volume key, then
 *        HMAC-SHA256 over %APPLE_SEP_ANS_MAC_LABEL (with its NUL) and all the
 *        bytes of the record before the HMAC, with the secret as the key
 *
 * The HMAC lets the kernel refuse a wrong secret or a damaged record without
 * asking the enclave. It is not what protects the key: the enclave checks the
 * secret again.
 */
struct apple_sep_ans_record {
	__u8 magic[8];
	__le16 version;
	__le16 kek_len;
	__le16 vek_len;
	__le16 reserved;
	__u8 binding[16];
	__u8 data[];
};

/* sizeof(struct apple_sep_ans_record) + 2 * WRAPPED_MAX + MAC_SIZE */
#define APPLE_SEP_ANS_RECORD_MAX	1120

/**
 * struct apple_sep_ans_info - what the kernel supports
 * @version: %APPLE_SEP_ANS_VERSION
 * @record_version: newest record version
 * @secret_size: bytes in a secret
 * @record_max: most bytes in a record
 * @sector_size: encryption unit; volumes start and end on a multiple of it
 * @reserved: 0
 */
struct apple_sep_ans_info {
	__u32 version;
	__u32 record_version;
	__u32 secret_size;
	__u32 record_max;
	__u32 sector_size;
	__u32 reserved[3];
};

/**
 * struct apple_sep_ans_key - a secret and its record
 * @secret: the secret; must be random, not a password
 * @record_len: bytes used in @record
 * @reserved: must be 0
 * @record: a struct apple_sep_ans_record
 */
struct apple_sep_ans_key {
	__u8 secret[APPLE_SEP_ANS_SECRET_SIZE];
	__u32 record_len;
	__u32 reserved;
	__u8 record[APPLE_SEP_ANS_RECORD_MAX];
};

#define APPLE_SEP_ANS_READONLY		(1U << 0)
#define APPLE_SEP_ANS_ALLOW_DISCARDS	(1U << 1)

/**
 * struct apple_sep_ans_load - load a volume's key into a mapped device
 * @key: the volume's secret and record
 * @dm_major: major number of an existing device-mapper device
 * @dm_minor: its minor number
 * @data_major: major number of the encrypted block device
 * @data_minor: its minor number
 * @start: first encrypted 512-byte sector on that device
 * @sectors: length of the encrypted area in 512-byte sectors
 * @flags: %APPLE_SEP_ANS_READONLY, %APPLE_SEP_ANS_ALLOW_DISCARDS
 * @reserved: must be 0
 */
struct apple_sep_ans_load {
	struct apple_sep_ans_key key;
	__u32 dm_major;
	__u32 dm_minor;
	__u32 data_major;
	__u32 data_minor;
	__u64 start;
	__u64 sectors;
	__u32 flags;
	__u32 reserved;
};

#define APPLE_SEP_ANS_IOC_MAGIC 0xB1

#define APPLE_SEP_ANS_GET_INFO	_IOR(APPLE_SEP_ANS_IOC_MAGIC, 0x50, struct apple_sep_ans_info)

/*
 * Make a volume key that @secret opens. The caller fills in @secret and sets
 * @record_len to 0; the record comes back with @secret zeroed. The enclave has
 * opened the record once by then.
 */
#define APPLE_SEP_ANS_CREATE	_IOWR(APPLE_SEP_ANS_IOC_MAGIC, 0x51, struct apple_sep_ans_key)

/* Have the enclave open a record, and drop the key. */
#define APPLE_SEP_ANS_VERIFY	_IOW(APPLE_SEP_ANS_IOC_MAGIC, 0x52, struct apple_sep_ans_key)

/*
 * Open a record and load a table with its key into the inactive slot of a
 * mapped device. The caller resumes the device to use it, and removes the
 * device to have the kernel forget the key.
 *
 * CREATE, VERIFY and LOAD fail with
 *	EBADMSG		the secret is not the record's, or the record is damaged
 *	EKEYREJECTED	the enclave refused; also a record from another Mac
 *	EPROTONOSUPPORT	the record is of a newer version
 *	EAGAIN		the enclave is still starting; try again
 *	ENODEV		no enclave driver
 *	EROFS, EPERM	CREATE only: the enclave may not write its storage now
 *	ENOSPC		CREATE only: its storage is nearly full
 *	ECANCELED	an active xart_guard stopped the enclave from changing a
 *			record that Linux did not make. On CREATE, do not try
 *			again under the same guard: what the enclave wrote
 *			before the refusal stays.
 */
#define APPLE_SEP_ANS_LOAD	_IOW(APPLE_SEP_ANS_IOC_MAGIC, 0x53, struct apple_sep_ans_load)

#endif /* _UAPI_LINUX_APPLE_SEP_ANS_H */
