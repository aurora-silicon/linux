/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_APPLE_SEP_ATTEST_H
#define _UAPI_LINUX_APPLE_SEP_ATTEST_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* /dev/sep-attest, ABI 1. All fields are little endian. */
struct sep_attest_info {
	__u32 version;
	__u32 sks_ready;
	__u32 pnon_available;
	__u32 machine_refkey_present;
	__u32 handoff_active;
	__u32 csr_locked;
	__u32 mbl_len;
	__u8 csr_slot_uuid[16];
	__u32 csr_slot_flags;
	__u8 csr_digest[48];
};

/*
 * len is the capacity at data on entry and the returned byte count on
 * success. PNON returns the complete hrPB frame for 0x26, 0x36 or 0x3e.
 * MBL reads up to len bytes from the given offset, returning 0 bytes at EOF.
 */
struct sep_attest_read {
	__aligned_u64 data;
	__u32 len;
	__u32 op_or_offset;
};

/* Returns the raw DAK attestation of the cached machine reference key. */
struct sep_attest_dak {
	__aligned_u64 data;
	__u32 len;
	__u32 salt_len; /* 16..32; SKS caps oska(DAK) salt at 32 bytes */
	__u8 salt[48];
};

#define ATTEST_INFO_CMD		_IOR('A', 0, struct sep_attest_info)
#define ATTEST_OSKA_DAK_CMD	_IOWR('A', 1, struct sep_attest_dak)
#define ATTEST_PNON_RO_CMD	_IOWR('A', 2, struct sep_attest_read)
#define ATTEST_MBL_READ_CMD	_IOWR('A', 3, struct sep_attest_read)

/*
 * Native SEP measured-boot policy sealing (ABI 1). All fields are little
 * endian.
 *
 * Binds secrets (such as LUKS2 unlock keyslot material) to the kernel-validated
 * Aura SEP CSR measured boot log (AURMBL01), SEP LocalPolicy nonce digest
 * (pnon), and OS install UUID, encrypted under the Mac's SEP machine ref-key
 * (ECIES / oecd).
 *
 * No TPM2_Quote, TPM2_Certify, or EK/AIK quote commands exist on this device;
 * remote attestation uses ATTEST_OSKA_DAK_CMD and ATTEST_MBL_READ_CMD.
 */
#define SEP_POLICY_ABI_VERSION		1

#define SEP_POLICY_BANK_CSR_FINAL	(1U << 0)
#define SEP_POLICY_BANK_STAGE1_INFO	(1U << 1)
#define SEP_POLICY_BANK_STAGE2		(1U << 2)
#define SEP_POLICY_BANK_UBOOT		(1U << 3)
#define SEP_POLICY_BANK_DTB		(1U << 4)
#define SEP_POLICY_BANK_KERNEL		(1U << 5)
#define SEP_POLICY_BANK_INITRAMFS	(1U << 6)
#define SEP_POLICY_BANK_CMDLINE		(1U << 7)
#define SEP_POLICY_BANK_SECBOOT_POLICY	(1U << 8)
#define SEP_POLICY_BANK_UKI		(1U << 9)
#define SEP_POLICY_BANK_LOCAL_POLICY	(1U << 10)
#define SEP_POLICY_BANK_OS_UUID		(1U << 11)

#define SEP_POLICY_BANK_ALL		((1U << 12) - 1U)
#define SEP_POLICY_BANK_BOOT_CHAIN	(SEP_POLICY_BANK_STAGE1_INFO | \
					 SEP_POLICY_BANK_STAGE2 | \
					 SEP_POLICY_BANK_UBOOT | \
					 SEP_POLICY_BANK_DTB | \
					 SEP_POLICY_BANK_KERNEL | \
					 SEP_POLICY_BANK_INITRAMFS | \
					 SEP_POLICY_BANK_CMDLINE | \
					 SEP_POLICY_BANK_SECBOOT_POLICY | \
					 SEP_POLICY_BANK_UKI)
#define SEP_POLICY_BANK_DEFAULT		(SEP_POLICY_BANK_BOOT_CHAIN | \
					 SEP_POLICY_BANK_OS_UUID)

#define SEP_POLICY_FLAG_REQUIRE_ENFORCING	(1U << 0)
#define SEP_POLICY_FLAG_EXPLICIT_DIGEST		(1U << 1)
#define SEP_POLICY_FLAG_PIN_AUTH		(1U << 2)
#define SEP_POLICY_FLAG_GEN_RANDOM		(1U << 3)

#define SEP_POLICY_SEAL_FLAGS_MASK	(SEP_POLICY_FLAG_REQUIRE_ENFORCING | \
					 SEP_POLICY_FLAG_EXPLICIT_DIGEST | \
					 SEP_POLICY_FLAG_PIN_AUTH | \
					 SEP_POLICY_FLAG_GEN_RANDOM)
#define SEP_POLICY_UNSEAL_FLAGS_MASK	(SEP_POLICY_FLAG_PIN_AUTH)

#define SEP_POLICY_SECRET_MIN		16
#define SEP_POLICY_SECRET_MAX		64
#define SEP_POLICY_DIGEST_LEN		48
#define SEP_POLICY_PIN_AUTH_LEN		32
#define SEP_POLICY_BLOB_MAX		384

struct sep_attest_policy_info {
	__u32 version;
	__u32 available_banks;
	__u32 enforcing_chain;
	__u32 handoff_locked;
	__u32 has_pnon_digest;
	__u32 has_os_uuid;
	__u32 sks_ready;
	__u32 machine_refkey_present;
	__u8 os_uuid[16];
	__u8 pnon_digest[SEP_POLICY_DIGEST_LEN];
	__u8 csr_digest[SEP_POLICY_DIGEST_LEN];
};

struct sep_attest_policy_seal {
	__u32 flags;
	__u32 bank_mask;
	__u32 secret_len;
	__u32 sealed_len;
	__u8 policy_digest[SEP_POLICY_DIGEST_LEN];
	__u8 pin_auth[SEP_POLICY_PIN_AUTH_LEN];
	__u8 secret[SEP_POLICY_SECRET_MAX];
	__u8 sealed[SEP_POLICY_BLOB_MAX];
};

struct sep_attest_policy_unseal {
	__u32 flags;
	__u32 bank_mask;
	__u32 policy_flags;
	__u32 secret_len;
	__u32 sealed_len;
	__u32 reserved;
	__u8 policy_digest[SEP_POLICY_DIGEST_LEN];
	__u8 pin_auth[SEP_POLICY_PIN_AUTH_LEN];
	__u8 secret[SEP_POLICY_SECRET_MAX];
	__u8 sealed[SEP_POLICY_BLOB_MAX];
};

#define ATTEST_POLICY_INFO_CMD		_IOR('A', 4, struct sep_attest_policy_info)
#define ATTEST_POLICY_SEAL_CMD		_IOWR('A', 5, struct sep_attest_policy_seal)
#define ATTEST_POLICY_UNSEAL_CMD	_IOWR('A', 6, struct sep_attest_policy_unseal)
/*
 * One-way per-boot latch disabling ATTEST_POLICY_UNSEAL_CMD (-EKEYREVOKED)
 * until restart. Sealing remains available; state reports 0 (open) or 1 (locked).
 */
#define ATTEST_POLICY_LOCK_UNSEAL_CMD	_IO('A', 7)
#define ATTEST_POLICY_UNSEAL_STATE_CMD	_IOR('A', 8, __u32)

#endif
