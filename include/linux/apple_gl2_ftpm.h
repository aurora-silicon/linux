/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_APPLE_GL2_FTPM_H
#define _LINUX_APPLE_GL2_FTPM_H

#include <linux/errno.h>
#include <linux/types.h>

struct device;

#define GL2_FTPM_PAGE_SIZE		0x4000U

#define GL2_FTPM_CODE_OFF		0x00000U
#define GL2_FTPM_CODE_SIZE		0x10000U
#define GL2_FTPM_STATE_OFF		0x10000U
#define GL2_FTPM_STATE_SIZE		0x10000U
#define GL2_FTPM_RO_OFF			0x20000U
#define GL2_FTPM_RO_SIZE		0x10000U
#define GL2_FTPM_MBOX_OFF		0x30000U
#define GL2_FTPM_MBOX_SIZE		0x04000U
#define GL2_FTPM_STACKS_OFF		0x34000U
#define GL2_FTPM_STACKS_SIZE		0x80000U
#define GL2_FTPM_TOTAL_SIZE		0xb4000U

#define GL2_FTPM_MAX_CPUS		32U
#define GL2_FTPM_CPU_STACK_SIZE		0x4000U

#define GL2_FTPM_SETUP_OFF		0x0000U
#define GL2_FTPM_ENTRY_OFF		0x0200U
#define GL2_FTPM_ABORT_OFF		0x0400U
#define GL2_FTPM_VECTORS_OFF		0x0800U

#define GL2_FTPM_STATE_MAGIC		0x474c3253U /* "GL2S" */
#define GL2_FTPM_RO_MAGIC		0x474c3252U /* "GL2R" */
#define GL2_FTPM_PING_MAGIC		0x474c3254U /* "GL2T" */
#define GL2_FTPM_BLOB_MAGIC		0x474c3242U /* "GL2B" */
#define GL2_FTPM_QUOTE_MAGIC		0x474c3251U /* "GL2Q" */
#define GL2_FTPM_ATTEST_MAGIC		0x474c3241U /* "GL2A" */
#define GL2_FTPM_ABI_VERSION		2U

#define GL2_FTPM_AK_HANDLE		0x80000000U
#define GL2_FTPM_AK_SPKI_LEN		91U
#define GL2_FTPM_ECDSA_SIG_LEN		64U

#define GL2_FTPM_PCR_COUNT		24U
#define GL2_FTPM_SHA256_SIZE		32U
#define GL2_FTPM_MAX_EVENTS		64U
#define GL2_FTPM_EVENT_DESC_LEN		80U
#define GL2_FTPM_TCG_LOG_CAP		16384U
#define GL2_FTPM_MAX_TPM_BUF		4096U
#define GL2_FTPM_MAX_SEAL_LEN		1024U
#define GL2_FTPM_ATTEST_TPMS_MAX	512U
#define GL2_FTPM_ATTEST_SIG_MAX		72U

#define GL2_FTPM_OP_PING		0ULL
#define GL2_FTPM_OP_SUBMIT_TPM2		1ULL
#define GL2_FTPM_OP_INFO		2ULL
#define GL2_FTPM_OP_QUOTE		3ULL
#define GL2_FTPM_OP_SEAL		4ULL
#define GL2_FTPM_OP_UNSEAL		5ULL
#define GL2_FTPM_OP_ATTEST_QUOTE	6ULL

struct gl2_ftpm_event {
	u32 pcr_index;
	u32 event_type;
	u64 seq;
	u8 digest[GL2_FTPM_SHA256_SIZE];
	char desc[GL2_FTPM_EVENT_DESC_LEN];
};

struct gl2_ftpm_ro_view {
	u32 magic;
	u32 version;
	u32 pcr_count;
	u32 pcr_gen;
	u32 event_count;
	u32 boot_measured_mask;
	u32 secboot_enforcing;
	u32 tcg_log_len;
	u64 cmd_count;
	u64 boot_epoch;
	u32 ak_spki_len;
	u32 reserved0;
	u8 ak_spki[96];
	u8 ak_id[GL2_FTPM_SHA256_SIZE];
	u8 pcrs[GL2_FTPM_PCR_COUNT][GL2_FTPM_SHA256_SIZE];
	struct gl2_ftpm_event log[GL2_FTPM_MAX_EVENTS];
	u8 tcg_log[GL2_FTPM_TCG_LOG_CAP];
};

struct gl2_ftpm_mailbox {
	u32 req_seq;
	s32 last_rc;
	u32 cmd_len;
	u32 resp_len;
	u8 cmd_buf[GL2_FTPM_MAX_TPM_BUF];
	u8 resp_buf[GL2_FTPM_MAX_TPM_BUF];
};

struct gl2_ftpm_quote {
	u32 magic;
	u32 version;
	u32 pcr_mask;
	u32 pcr_gen;
	u64 boot_epoch;
	u8 ak_id[GL2_FTPM_SHA256_SIZE];
	u8 nonce[GL2_FTPM_SHA256_SIZE];
	u8 pcr_digest[GL2_FTPM_SHA256_SIZE];
	u8 sig_r[32];
	u8 sig_s[32];
};

struct gl2_ftpm_attest_reply {
	u32 magic;
	u32 version;
	u32 tpms_len;
	u32 sig_len;
	u32 ak_spki_len;
	u32 reserved;
	u8 binding_digest[GL2_FTPM_SHA256_SIZE];
	u8 pcr_digest[GL2_FTPM_SHA256_SIZE];
	u8 ak_spki[96];
	u8 tpms[GL2_FTPM_ATTEST_TPMS_MAX];
	u8 sig[GL2_FTPM_ATTEST_SIG_MAX];
};

struct gl2_ftpm_sealed_hdr {
	u32 magic;
	u32 version;
	u32 pcr_mask;
	u32 data_len;
	u8 salt[16];
	u8 mac[GL2_FTPM_SHA256_SIZE];
};

typedef int (*apple_gl2_sep_attest_fn)(void *ctx, const u8 digest[32],
				       u8 *out_der, size_t cap,
				       size_t *out_len);

#if IS_ENABLED(CONFIG_TCG_APPLE_GL2_FTPM)
bool apple_gl2_ftpm_active(void);
bool apple_gl2_ftpm_pa_protected(phys_addr_t pa, size_t size);
int apple_gl2_ftpm_attest_quote(const u8 nonce[32],
				struct gl2_ftpm_attest_reply *out);
void apple_gl2_ftpm_register_sep_attest(void *ctx, apple_gl2_sep_attest_fn fn);
void apple_gl2_ftpm_unregister_sep_attest(void *ctx);
int apple_gl2_ftpm_sep_attest_dak(const u8 digest[32], u8 *out_der,
				  size_t cap, size_t *out_len);
int apple_gl2_ftpm_copy_tcg_log(struct device *dev, void **buf_out,
				size_t *len_out);
#else
static inline bool apple_gl2_ftpm_active(void) { return false; }
static inline bool apple_gl2_ftpm_pa_protected(phys_addr_t pa, size_t size)
{
	return false;
}
static inline int apple_gl2_ftpm_attest_quote(const u8 nonce[32],
					      struct gl2_ftpm_attest_reply *out)
{
	return -ENODEV;
}
static inline void apple_gl2_ftpm_register_sep_attest(void *ctx,
						      apple_gl2_sep_attest_fn fn)
{
}
static inline void apple_gl2_ftpm_unregister_sep_attest(void *ctx) {}
static inline int apple_gl2_ftpm_sep_attest_dak(const u8 digest[32],
						u8 *out_der, size_t cap,
						size_t *out_len)
{
	return -ENODEV;
}
static inline int apple_gl2_ftpm_copy_tcg_log(struct device *dev,
					      void **buf_out, size_t *len_out)
{
	return -ENODEV;
}
#endif

#endif /* _LINUX_APPLE_GL2_FTPM_H */
