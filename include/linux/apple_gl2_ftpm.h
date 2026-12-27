/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_APPLE_GL2_FTPM_H
#define __LINUX_APPLE_GL2_FTPM_H

#include <linux/atomic.h>
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/ioctl.h>
#include <linux/of.h>
#include <linux/types.h>

/*
 * Shared ABI with Aura's resident GL2 fTPM monitor (src/gl2_ftpm_abi.h).
 *
 * Contiguous 464 KiB (29 x 16 KiB) physical carveout mapped into one
 * contiguous kernel VA window with per-region hardware SPRR slots:
 *
 *   [0x00000, 0x20000)  CODE    128 KiB  SPRR slot 0  (G:RX, N:--)
 *   [0x20000, 0x40000)  STATE   128 KiB  SPRR slot 1  (G:RW, N:--)
 *   [0x40000, 0x50000)  RO_VIEW  64 KiB  SPRR slot 8  (G:RW, N:RO)
 *   [0x50000, 0x54000)  MAILBOX  16 KiB  SPRR slot 3  (G:RW, N:RW)
 *   [0x54000, 0x74000)  STACKS  128 KiB  SPRR slot 1  (G:RW, N:--)
 */

#define GL2_FTPM_PAGE_SIZE	0x4000U

#define GL2_FTPM_CODE_OFF	0x00000U
#define GL2_FTPM_CODE_SIZE	0x20000U
#define GL2_FTPM_STATE_OFF	0x20000U
#define GL2_FTPM_STATE_SIZE	0x20000U
#define GL2_FTPM_RO_OFF		0x40000U
#define GL2_FTPM_RO_SIZE	0x10000U
#define GL2_FTPM_MBOX_OFF	0x50000U
#define GL2_FTPM_MBOX_SIZE	0x04000U
#define GL2_FTPM_STACKS_OFF	0x54000U
#define GL2_FTPM_STACKS_SIZE	0x20000U
#define GL2_FTPM_TOTAL_SIZE	0x74000U

#define GL2_FTPM_MAX_CPUS	32U
#define GL2_FTPM_CPU_STACK_SIZE	0x1000U

#define GL2_FTPM_SETUP_OFF	0x0000U
#define GL2_FTPM_ENTRY_OFF	0x0100U
#define GL2_FTPM_ABORT_OFF	0x0200U
#define GL2_FTPM_VECTORS_OFF	0x0800U

#define GL2_FTPM_STATE_MAGIC	0x474c3253U /* "GL2S" */
#define GL2_FTPM_RO_MAGIC	0x474c3252U /* "GL2R" */
#define GL2_FTPM_PING_MAGIC	0x474c3254U /* "GL2T" */
#define GL2_FTPM_BLOB_MAGIC	0x474c3242U /* "GL2B" */
#define GL2_FTPM_ATTEST_MAGIC	0x474c3241U /* "GL2A" */
#define GL2_FTPM_ATTEST_VERSION	1U
#define GL2_FTPM_TCG_LOG_CAP	6144U
#define GL2_FTPM_ABI_VERSION	1U

#define GL2_FTPM_PCR_COUNT	24U
#define GL2_FTPM_SHA256_SIZE	32U
#define GL2_FTPM_MAX_EVENTS	64U
#define GL2_FTPM_EVENT_DESC_LEN	80U
#define GL2_FTPM_MAX_TPM_BUF	4096U
#define GL2_FTPM_MAX_SEAL_LEN	1024U

#define GL2_FTPM_OP_PING	0ULL
#define GL2_FTPM_OP_SUBMIT_TPM2	1ULL
#define GL2_FTPM_OP_INFO	2ULL
#define GL2_FTPM_OP_SEAL	4ULL
#define GL2_FTPM_OP_UNSEAL	5ULL
#define GL2_FTPM_OP_ATTEST_QUOTE 6ULL
/* x1 = sep_xart_rev_floor -> resp_buf = struct gl2_ftpm_nv_blob (1120 B) */
#define GL2_FTPM_OP_EXPORT_NV	7ULL

/* UID1-sealed fTPM persistent-handle NV export/load wire constants (ABI v1.19) */
#define GL2_FTPM_NV_MAGIC		0x474c324eU /* "GL2N" */
#define GL2_FTPM_NV_VERSION		1U
#define GL2_FTPM_NV_FLAG_FULL_UID1	(1U << 0)
#define GL2_FTPM_NV_BLOB_SIZE		1120U

/* Hardware-rooted secret availability flags in GL2_PT_CAP_HW_ROOT_FLAGS */
#define GL2_FTPM_HW_FLAG_SLOT1_LOCKED	BIT(0)
#define GL2_FTPM_HW_FLAG_SLOT0_ACTIVE	BIT(1)
#define GL2_FTPM_HW_FLAG_HMAC_ISOLATED	BIT(2)
#define GL2_FTPM_HW_FLAG_UID1_LOCKED	BIT(3)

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
	u64 cmd_count;
	u64 boot_epoch;
	u8 ak_id[GL2_FTPM_SHA256_SIZE];
	u8 pcrs[GL2_FTPM_PCR_COUNT][GL2_FTPM_SHA256_SIZE];
	struct gl2_ftpm_event log[GL2_FTPM_MAX_EVENTS];

	/* Optional extension inside the first page, zero on older firmware. */
	u32 attest_magic;
	u32 attest_version;
	u32 tcg_log_len;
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

struct gl2_ftpm_attest_reply {
	u32 magic;
	u32 version;
	u8 binding_digest[32];
	u8 ak_spki[91];
	u8 tpms[145];
	u8 sig[72];
};

struct gl2_ftpm_sealed_hdr {
	u32 magic;
	u32 version;
	u32 pcr_mask;
	u32 data_len;
	u8 salt[16];
	u8 mac[GL2_FTPM_SHA256_SIZE];
};

struct gl2_ftpm_nv_blob {
	u32 magic;
	u32 version;
	u32 flags;
	u32 persist_bitmap;
	u64 nv_seq;
	u64 sep_xart_rev_floor;
	u8 os_uuid[16];
	u8 iv[16];
	u8 ciphertext[1024];
	u8 tag[32];
};

static_assert(sizeof(struct gl2_ftpm_nv_blob) == GL2_FTPM_NV_BLOB_SIZE);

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

struct apple_gl2_ret {
	s64 rc;
	u64 val;
};

/*
 * One-shot latch for gating userspace SEP DAK attestation based on firmware
 * device-tree presence of the fTPM carveout node (independent of runtime driver
 * activation, probe success, or auto_init). State encoding: 0 = unprobed,
 * 1 = open (absent), 2 = gated (present).
 */
static inline bool apple_gl2_ftpm_dak_gate_check(atomic_t *cached,
						 bool (*dt_present)(void))
{
	int v = atomic_read(cached);

	if (likely(v))
		return v == 2;
	v = dt_present() ? 2 : 1;
	atomic_cmpxchg(cached, 0, v);
	return atomic_read(cached) == 2;
}

#ifdef CONFIG_TCG_APPLE_GL2_FTPM
struct apple_gl2_ret apple_gl2_genter(u64 x0, u64 x1, u64 x2,
				      u64 x3, u64 x4, u64 x5);
struct apple_gl2_ret apple_gl2_call(u64 op, u64 a0, u64 a1,
				    u64 a2, u64 a3, u64 a4);
struct apple_gl2_ret apple_gl2_call_arm_cpu(u64 op, u64 arm_flags);
int apple_gl2_map_carveout(phys_addr_t phys_base, unsigned long *va_out);
unsigned long apple_gl2_get_va_base(void);
int apple_gl2_setup_boot_cpu(u64 lock_mode);
void apple_gl2_gxf_hold_enable(void);
void apple_gl2_gxf_release_enable(void);
void apple_gl2_set_gxf_armed(void);
bool apple_gl2_is_gxf_armed(void);
bool apple_gl2_ftpm_dt_present(void);
bool apple_gl2_ftpm_active(void);
int apple_gl2_ftpm_attest_quote(const u8 nonce[32],
				struct gl2_ftpm_attest_reply *out);
void apple_gl2_ftpm_register_sep_attest(void *ctx,
					int (*fn)(void *ctx,
						  const u8 digest[32],
						  u8 *out_der, size_t cap,
						  size_t *out_len));
void apple_gl2_ftpm_unregister_sep_attest(void *ctx);
int apple_gl2_ftpm_sep_attest_dak(const u8 digest[32], u8 *out_der,
				  size_t cap, size_t *out_len);
#else
static inline struct apple_gl2_ret apple_gl2_call(u64 op, u64 a0, u64 a1,
						  u64 a2, u64 a3, u64 a4)
{
	return (struct apple_gl2_ret){ .rc = -EOPNOTSUPP, .val = 0 };
}

static inline unsigned long apple_gl2_get_va_base(void)
{
	return 0;
}

static inline bool apple_gl2_is_gxf_armed(void)
{
	return false;
}

static inline bool apple_gl2_ftpm_dt_present(void)
{
	struct device_node *np =
		of_find_compatible_node(NULL, NULL, "aurora,gl2-ftpm-v2");

	if (!np)
		np = of_find_compatible_node(NULL, NULL, "aurora,gl2-ftpm-v1");
	of_node_put(np);
	return np;
}

static inline bool apple_gl2_ftpm_active(void)
{
	return false;
}

static inline int apple_gl2_ftpm_attest_quote(const u8 nonce[32],
					      struct gl2_ftpm_attest_reply *out)
{
	return -ENODEV;
}

static inline void
apple_gl2_ftpm_register_sep_attest(void *ctx,
				   int (*fn)(void *ctx, const u8 digest[32],
					     u8 *out_der, size_t cap,
					     size_t *out_len))
{
}

static inline void apple_gl2_ftpm_unregister_sep_attest(void *ctx)
{
}

static inline int apple_gl2_ftpm_sep_attest_dak(const u8 digest[32],
						u8 *out_der, size_t cap,
						size_t *out_len)
{
	return -ENODEV;
}
#endif

#endif /* __LINUX_APPLE_GL2_FTPM_H */
