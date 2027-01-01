/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_APPLE_GL2_FTPM_H
#define _UAPI_LINUX_APPLE_GL2_FTPM_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* UID1-sealed fTPM persistent-handle NV export/load wire constants (ABI v1.19) */
#define GL2_FTPM_NV_MAGIC		0x474c324eU /* "GL2N" */
#define GL2_FTPM_NV_VERSION		1U
#define GL2_FTPM_NV_FLAG_FULL_UID1	(1U << 0)
#define GL2_FTPM_NV_BLOB_SIZE		1120U

struct gl2_ftpm_nv_blob {
	__u32 magic;
	__u32 version;
	__u32 flags;
	__u32 persist_bitmap;
	__u64 nv_seq;
	__u64 sep_xart_rev_floor;
	__u8 os_uuid[16];
	__u8 iv[16];
	__u8 ciphertext[1024];
	__u8 tag[32];
};

/* Root-only /dev/apple-gl2-ftpm-nv export & SEP xART ratchet ioctls */
#define APPLE_GL2_FTPM_NV_IOC_MAGIC	0xBA

struct apple_gl2_ftpm_nv_export_req {
	__u64 sep_xart_rev_floor;
	__u64 nv_dirty_gen;
	struct gl2_ftpm_nv_blob blob;
};

#define APPLE_GL2_FTPM_NV_IOC_EXPORT \
	_IOWR(APPLE_GL2_FTPM_NV_IOC_MAGIC, 0x01, struct apple_gl2_ftpm_nv_export_req)
#define APPLE_GL2_FTPM_NV_IOC_GET_DIRTY \
	_IOR(APPLE_GL2_FTPM_NV_IOC_MAGIC, 0x02, __u64)
/*
 * Call only after removing or replacing a persistent handle, and export and
 * save the updated NV blob immediately afterward. Adding a handle does not
 * require a ratchet and avoids opening a power-cut window before export.
 */
#define APPLE_GL2_FTPM_NV_IOC_RATCHET_SEP \
	_IO(APPLE_GL2_FTPM_NV_IOC_MAGIC, 0x03)

#endif /* _UAPI_LINUX_APPLE_GL2_FTPM_H */
