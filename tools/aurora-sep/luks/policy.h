/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Native SEP measured-boot policy sealing, safe non-quote TPM2 PCR aliases,
 * recovery keys, and LUKS2 verified-boot token unlock for aurora-sep-luks.
 *
 * Copyright 2026 Dj
 */
#ifndef AURORA_SEP_LUKS_POLICY_H
#define AURORA_SEP_LUKS_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <libcryptsetup.h>
#include <linux/apple_sep_attest.h>

#define POLICY_TOKEN		"aurora-sep-verified"
#define RECOVERY_TOKEN		"aurora-sep-recovery"
#define POLICY_TOKEN_VERSION	1
#define POLICY_PIN_ITERATIONS	100000U
#define POLICY_SECRET_BYTES	32U

#define MBL_HEADER_LEN		88U
#define MBL_ENTRY_LEN		128U
#define MBL_MAX_LEN		16384U

struct policy_enroll_options {
	const char *device;
	const char *banks_spec;
	const char *pcrs_spec;
	const char *key_file;
	const char *pin_file;
	const char *predict_kernel;
	const char *predict_initramfs;
	const char *predict_dtb;
	const char *predict_uki;
	const char *predict_cmdline;
	uint32_t pbkdf2_iterations;
	bool require_enforcing;
	bool pin_prompt;
	bool recovery_key;
	bool prune_stale;
	bool reseal;
};

struct policy_unenroll_options {
	const char *device;
	int token_id;
	bool all;
};

struct policy_recovery_options {
	const char *device;
	const char *key_file;
	uint32_t pbkdf2_iterations;
};

/*
 * Recompute the Aura SEP CSR chain digest from an AURMBL01 measured boot log.
 * Matches drivers/soc/apple/handoff.rs MblHeader::parse() byte-for-byte.
 */
int policy_mbl_recompute_csr(const uint8_t *mbl, size_t mbl_len,
			     uint8_t out_csr[SEP_POLICY_DIGEST_LEN]);

/*
 * Compute the canonical 48-byte SHA-384 policy digest for @bank_mask.
 * Matches drivers/soc/apple/policy_seal.rs compute_policy_digest()
 * byte-for-byte.
 */
int policy_compute_digest(uint32_t bank_mask,
			  const uint8_t csr[SEP_POLICY_DIGEST_LEN],
			  const uint8_t *mbl, size_t mbl_len,
			  const uint8_t *pnon_digest,
			  const uint8_t *os_uuid,
			  uint8_t out_digest[SEP_POLICY_DIGEST_LEN]);

const char *policy_why(int error);
int policy_token_count(struct crypt_device *cd);
bool policy_has_verified_tokens(struct crypt_device *cd);

/*
 * Attempt fail-closed verified-boot unlock across all "aurora-sep-verified"
 * tokens on @cd. Sets @attempted to true if at least one verified token was
 * present, and records the most specific negative errno in @last_err on
 * failure. Returns 0 on success with @vk populated and @vk_len updated.
 */
int policy_try_unlock_volume_key(struct crypt_device *cd, const char *pin_file,
				 uint8_t *vk, size_t *vk_len,
				 bool *attempted, int *last_err);

int cmd_enroll(const struct policy_enroll_options *options);
int cmd_unenroll(const struct policy_unenroll_options *options);
int cmd_recovery_key(const struct policy_recovery_options *options);
int cmd_policy_status(const char *device);

#endif
