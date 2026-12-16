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
#define GL2_FTPM_CORE_SIZE		0xb4000U
#define GL2_FTPM_TOTAL_SIZE		GL2_FTPM_CORE_SIZE
#define GL2_PPL_TABLE_OFF		GL2_FTPM_CORE_SIZE
#define GL2_PPL_FTE_MAX_SIZE		0x8000000U
#define GL2_PPL_L2_WRC_MAX_SIZE		0x8000U
#define GL2_PPL_META_MAX_SIZE		0x8008000U
#define GL2_PPL_MAX_PAGES		0x2000000U

#define GL2_FTPM_MAX_CPUS		64U
#define GL2_FTPM_CPU_STACK_SIZE		0x2000U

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
#define GL2_FTPM_ABI_VERSION		3U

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

/* Open-PPL (GL2 Page-Table & MMIO Monitor) opcodes */
#define GL2_PPL_OP_INFO			16ULL
#define GL2_PPL_OP_LOCK_GXF		17ULL
#define GL2_PPL_OP_LOCK_VMSA		18ULL
#define GL2_PPL_OP_SET_TTBR0		19ULL
#define GL2_PPL_OP_WRITE_PTE		20ULL
#define GL2_PPL_OP_CMPXCHG_PTE		21ULL
#define GL2_PPL_OP_XCHG_PTE		22ULL
#define GL2_PPL_OP_PT_PROMOTE		23ULL
#define GL2_PPL_OP_PT_DEMOTE		24ULL
#define GL2_PPL_OP_REGISTER_MMIO	25ULL
#define GL2_PPL_OP_SET_ENFORCE		26ULL
#define GL2_PPL_OP_WRITE_HCR		27ULL
#define GL2_PPL_OP_QUERY_PA		28ULL
#define GL2_PPL_OP_PROBE_REG		29ULL
#define GL2_PPL_OP_SET_TTBR1		30ULL
#define GL2_PPL_OP_CLEAR_VMSA		31ULL
#define GL2_PPL_OP_WRITE_GXF		32ULL
#define GL2_PPL_OP_SET_TCR		33ULL
#define GL2_PPL_OP_SET_SCTLR		34ULL
#define GL2_PPL_OP_SWITCH_MM		35ULL
#define GL2_PPL_OP_DMA_CHECK_PA		36ULL
#define GL2_PPL_OP_LOAD_STAGE2		37ULL
#define GL2_PPL_OP_WRITE_HCRX		38ULL
#define GL2_PPL_OP_WRITE_S2_PTE		39ULL
#define GL2_PPL_OP_CMPXCHG_S2_PTE	40ULL
#define GL2_PPL_OP_MMIO_WRITE32		41ULL
#define GL2_PPL_OP_LOCK_MMIO_VA		42ULL
#define GL2_PPL_OP_S2_PT_DEMOTE		43ULL

#define GL2_PPL_SWITCH_MM_KEEP_TG0	(~0ULL)

/* 4-bit physical page ownership types stored in PPL_TABLE */
#define GL2_PPL_TYPE_NORMAL		0U
#define GL2_PPL_TYPE_PT_L0		1U
#define GL2_PPL_TYPE_PT_L1		2U
#define GL2_PPL_TYPE_PT_L2		3U
#define GL2_PPL_TYPE_PT_L3_KERN		4U
#define GL2_PPL_TYPE_PT_L3		GL2_PPL_TYPE_PT_L3_KERN
#define GL2_PPL_TYPE_PT_L3_USER		5U
#define GL2_PPL_TYPE_PRIVATE		6U
#define GL2_PPL_TYPE_RO_VIEW		7U
#define GL2_PPL_TYPE_MAILBOX		8U
#define GL2_PPL_TYPE_S2_PT		9U
#define GL2_PPL_TYPE_PT_L0_USER		10U
#define GL2_PPL_TYPE_PT_L1_USER		11U
#define GL2_PPL_TYPE_PT_L2_USER		12U
#define GL2_PPL_TYPE_RESERVED		15U

#define GL2_PPL_MMIO_KIND_DART		1U
#define GL2_PPL_MMIO_KIND_SART		2U
#define GL2_PPL_MMIO_KIND_SEP		3U
#define GL2_PPL_MMIO_KIND_GPU_UAT	4U
#define GL2_PPL_MMIO_FLAG_ALLOW_RO	(1U << 0)
#define GL2_PPL_MMIO_FLAG_DMA_GUARD	(1U << 1)
#define GL2_PPL_MMIO_FLAG_GL2_MEDIATED	(1U << 2)
#define GL2_PPL_MMIO_FLAG_DART_T8110	(1U << 3)
#define GL2_PPL_MMIO_FLAG_SART_V4	(1U << 3)

#define GL2_PPL_REG_GXF_CONFIG		0ULL
#define GL2_PPL_REG_VMSA_LOCK		1ULL
#define GL2_PPL_REG_SPRR_CONFIG		2ULL
#define GL2_PPL_REG_TTBR0		3ULL
#define GL2_PPL_REG_TTBR1		4ULL
#define GL2_PPL_REG_HCR_EL2		5ULL
#define GL2_PPL_REG_SPR_LOCKDOWN	6ULL

#define GL2_PPL_CAP_PRESENT		(1ULL << 0)
#define GL2_PPL_CAP_ENFORCING		(1ULL << 1)
#define GL2_PPL_CAP_GXF_LOCKED		(1ULL << 2)
#define GL2_PPL_CAP_VMSA_LOCKED		(1ULL << 3)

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
	u32 ppl_enforcing;
	u32 ppl_pt_pages;
	u32 ppl_mmio_count;
	u32 ppl_gxf_locked;
	u32 ppl_vmsa_locked;
	u32 ppl_reserved0;
	u64 ppl_dram_base;
	u64 ppl_dram_size;
	u64 ppl_pte_writes;
	u64 ppl_pte_rejected;
	u64 ppl_gxf_config;
	u64 ppl_vmsa_lock;
	u64 ppl_trap_count;
	u64 ppl_last_trap_esr;
	u64 ppl_last_trap_elr;
	u64 ppl_mmio_writes;
	u64 ppl_mmio_rejected;
	u64 ppl_s2_pte_writes;
	u64 ppl_s2_pte_rejected;
	u32 ppl_s2_pt_pages;
	u32 ppl_mmio_locked_pages;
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
typedef int (*apple_gl2_sep_seal_fn)(const u8 key[32], u8 *out_blob,
				     size_t cap, size_t *out_len);
typedef int (*apple_gl2_sep_unseal_fn)(const u8 *blob, size_t blob_len,
				       u8 out_key[32]);

#ifdef CONFIG_ARM64
/*
 * Direct inline GL2 transition for hot-path callers once GXF_CONFIG_EL1 is
 * hardware-locked persistent across all CPUs (apple_gl2_gxf_locked).
 * Hardware genter atomically masks DAIF and gexit restores caller DAIF, so
 * no local_irq_save/restore or GXF_CONFIG_EL1 probe is needed. Preserves x18
 * across genter for Shadow Call Stack safety.
 */
static __always_inline s64 apple_gl2_genter_direct(u64 x0, u64 x1, u64 x2,
						   u64 x3, u64 *out_x1)
{
	register u64 r0 asm("x0") = x0;
	register u64 r1 asm("x1") = x1;
	register u64 r2 asm("x2") = x2;
	register u64 r3 asm("x3") = x3;

	asm volatile(
		"str x18, [sp, #-16]!\n"
		".inst 0x00201420\n" /* genter */
		"ldr x18, [sp], #16\n"
		: "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
		:
		: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
		  "x12", "x13", "x14", "x15", "x16", "x17",
		  "memory", "cc");
	if (out_x1)
		*out_x1 = r1;
	return (s64)r0;
}
#endif

#if IS_ENABLED(CONFIG_TCG_APPLE_GL2_FTPM)
bool apple_gl2_ftpm_active(void);
bool apple_gl2_ftpm_pa_protected(phys_addr_t pa, size_t size);
phys_addr_t apple_gl2_ftpm_carveout_phys(void);
const struct gl2_ftpm_ro_view *apple_gl2_ftpm_ro_view(void);
s64 apple_gl2_call(u64 op, u64 arg0, u64 arg1, u64 arg2, u64 *out_x1);
void apple_gl2_set_cpu_gxf_persistent(bool persistent);
bool apple_gl2_cpu_gxf_persistent(void);
int apple_gl2_ftpm_attest_quote(const u8 nonce[32],
				struct gl2_ftpm_attest_reply *out);
void apple_gl2_ftpm_register_sep_attest(void *ctx, apple_gl2_sep_attest_fn fn);
void apple_gl2_ftpm_unregister_sep_attest(void *ctx);
int apple_gl2_ftpm_sep_attest_dak(const u8 digest[32], u8 *out_der,
				  size_t cap, size_t *out_len);
void apple_gl2_ftpm_register_sep_seal(apple_gl2_sep_seal_fn seal,
				      apple_gl2_sep_unseal_fn unseal);
void apple_gl2_ftpm_unregister_sep_seal(void);
bool apple_gl2_ftpm_sep_seal_ready(void);
int apple_gl2_ftpm_copy_tcg_log(struct device *dev, void **buf_out,
				size_t *len_out);
void apple_gl2_ftpm_wfi_rearm(void);
u64 apple_gl2_wfi_rearm_count(void);
#else
static inline bool apple_gl2_ftpm_active(void) { return false; }
static inline bool apple_gl2_ftpm_pa_protected(phys_addr_t pa, size_t size)
{
	return false;
}
static inline phys_addr_t apple_gl2_ftpm_carveout_phys(void) { return 0; }
static inline const struct gl2_ftpm_ro_view *apple_gl2_ftpm_ro_view(void)
{
	return NULL;
}
static inline s64 apple_gl2_call(u64 op, u64 arg0, u64 arg1, u64 arg2,
				 u64 *out_x1)
{
	return -ENODEV;
}
static inline void apple_gl2_set_cpu_gxf_persistent(bool persistent) {}
static inline bool apple_gl2_cpu_gxf_persistent(void) { return false; }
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
static inline void apple_gl2_ftpm_register_sep_seal(apple_gl2_sep_seal_fn seal,
						    apple_gl2_sep_unseal_fn unseal)
{
}
static inline void apple_gl2_ftpm_unregister_sep_seal(void) {}
static inline bool apple_gl2_ftpm_sep_seal_ready(void) { return false; }
static inline int apple_gl2_ftpm_copy_tcg_log(struct device *dev,
					      void **buf_out, size_t *len_out)
{
	return -ENODEV;
}
static inline void apple_gl2_ftpm_wfi_rearm(void) {}
static inline u64 apple_gl2_wfi_rearm_count(void) { return 0; }
#endif

#ifdef CONFIG_ARM64_APPLE_GL2_PPL
u64 apple_gl2_ppl_get_target_gxf_lock(void);
u64 apple_gl2_ppl_get_target_vmsa_lock(void);
void apple_gl2_ppl_boot_lockdown(void);
void apple_gl2_ppl_track_mmio_va(void __iomem *va, size_t size);
void apple_gl2_ppl_mmio_write32(u32 val, void __iomem *addr);
#else
static inline u64 apple_gl2_ppl_get_target_gxf_lock(void) { return 0; }
static inline u64 apple_gl2_ppl_get_target_vmsa_lock(void) { return 0; }
static inline void apple_gl2_ppl_boot_lockdown(void) {}
static inline void apple_gl2_ppl_track_mmio_va(void __iomem *va, size_t size) {}
static inline void apple_gl2_ppl_mmio_write32(u32 val, void __iomem *addr) {}
#endif

#endif /* _LINUX_APPLE_GL2_FTPM_H */
