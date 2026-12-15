/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Userspace ABI for /dev/aurora-attest — Aurora EL2 monitor attestation v1.
 *
 * Exposes a single fresh-challenge attestation exchange with the EL2 monitor
 * (SMCCC64 vendor hypervisor fast calls, AAT1 bounce page). No raw signing
 * primitive, caller-chosen digest, or key import exists in this interface.
 */

#ifndef _UAPI_LINUX_AURORA_ATTEST_H
#define _UAPI_LINUX_AURORA_ATTEST_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define AURORA_ATTEST_ABI_VERSION	1U
#define AURORA_ATTEST_NONCE_LEN		32U
#define AURORA_ATTEST_TPMS_MAX		512U
#define AURORA_ATTEST_SIG_MAX		72U
#define AURORA_ATTEST_DEVICE_MAX	65536U

/**
 * struct aurora_attest_info - Negotiated EL2 monitor attestation capabilities.
 * @version:    Protocol version reported by the monitor (1).
 * @page_size:  Shared bounce page size in bytes (16384).
 * @max_bundle: Maximum total bundle size in bytes (up to 66132).
 * @flags:      Reserved; zero in v1.
 */
struct aurora_attest_info {
	__u32 version;
	__u32 page_size;
	__u32 max_bundle;
	__u32 flags;
};

/**
 * struct aurora_attest_req - Single challenge-bound attestation request/reply.
 * @flags:      In: must be 0.
 * @reserved:   In: must be 0.
 * @nonce:      In: fresh 32-byte server challenge N.
 * @tpms_ptr:   In: userspace pointer for TPMS_ATTEST (no TPM2B size prefix).
 * @tpms_cap:   In: capacity of @tpms_ptr in bytes.
 * @tpms_len:   Out: actual TPMS_ATTEST length in bytes.
 * @sig_ptr:    In: userspace pointer for TPMT_SIGNATURE.
 * @sig_cap:    In: capacity of @sig_ptr in bytes.
 * @sig_len:    Out: actual TPMT_SIGNATURE length in bytes.
 * @device_ptr: In: userspace pointer for device attestation DER.
 * @device_cap: In: capacity of @device_ptr in bytes.
 * @device_len: Out: actual device attestation DER length in bytes.
 */
struct aurora_attest_req {
	__u32 flags;
	__u32 reserved;
	__u8  nonce[AURORA_ATTEST_NONCE_LEN];
	__u64 tpms_ptr;
	__u32 tpms_cap;
	__u32 tpms_len;
	__u64 sig_ptr;
	__u32 sig_cap;
	__u32 sig_len;
	__u64 device_ptr;
	__u32 device_cap;
	__u32 device_len;
};

#define AURORA_ATTEST_IOC_MAGIC		0xB2
#define AURORA_ATTEST_IOC_INFO		_IOR(AURORA_ATTEST_IOC_MAGIC, 0x01, struct aurora_attest_info)
#define AURORA_ATTEST_IOC_COLLECT	_IOWR(AURORA_ATTEST_IOC_MAGIC, 0x02, struct aurora_attest_req)

#endif /* _UAPI_LINUX_AURORA_ATTEST_H */
