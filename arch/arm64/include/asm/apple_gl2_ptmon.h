/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_APPLE_GL2_PTMON_H
#define __ASM_APPLE_GL2_PTMON_H

#ifndef __ASSEMBLER__

#include <linux/apple_gl2_ftpm.h>
#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/cpumask.h>
#include <linux/jump_label.h>
#include <linux/types.h>

/* ABI v1.4+ constants matching Aura's src/gl2_ptmon_abi.h (up to v1.19) */
#define _GL2_PT_U(x)			x##U
#define _GL2_PT_ULL(x)			x##ULL
#define GL2_PT_ABI_MAJOR		_GL2_PT_U(1)
#define GL2_PT_ABI_MINOR		_GL2_PT_U(19)
#define GL2_PT_ABI_VERSION		((GL2_PT_ABI_MAJOR << 16) | GL2_PT_ABI_MINOR)
#define GL2_PT_ABI_MIN_VERSION		0x00010004U
#define GL2_PT_ABI_V1_6			0x00010006U
#define GL2_PT_ABI_V1_8			0x00010008U
#define GL2_PT_ABI_V1_9			0x00010009U
#define GL2_PT_ABI_V1_10		0x0001000AU
#define GL2_PT_ABI_V1_11		0x0001000BU
#define GL2_PT_ABI_V1_12		0x0001000CU
#define GL2_PT_ABI_V1_13		0x0001000DU
#define GL2_PT_ABI_V1_14		0x0001000EU
#define GL2_PT_ABI_V1_18		0x00010012U
#define GL2_PT_ABI_V1_19		0x00010013U
#define GL2_PT_ABI_FULL_MIN_VERSION	GL2_PT_ABI_V1_13
#define GL2_PT_ERR_ACCES		(-13)
#define GL2_PT_MAX_CPUS			32U
#define GL2_PT_MAX_BATCH		32U
#define GL2_PT_MAX_RANGE		512U
#define GL2_PT_MAX_PATCH_WORDS		64U
#define GL2_PT_DIAG_OP_SLOTS		32U
#define GL2_PT_DIAG_MAGIC		0x474c3244U /* "GL2D" */
#define GL2_PT_DIAG_RO_OFF		0x4000U
#define GL2_PT_DIAG_RESET_OFF		10304U
#define GL2_PT_DIAG_V1_7_SIZE		GL2_PT_DIAG_RESET_OFF
#define GL2_PT_BREADCRUMB_OP_MASK	0xFFFFULL
#define GL2_PT_BREADCRUMB_SEQ_SHIFT	16U

#define GL2_PT_RESET_ST_MASK		0xFFULL
#define GL2_PT_RESET_ST_NONE		0U
#define GL2_PT_RESET_ST_WAITING		1U
#define GL2_PT_RESET_ST_PREP_MMU	2U
#define GL2_PT_RESET_ST_TRAMPOLINE	3U
#define GL2_PT_RESET_ST_IN_GL2		4U
#define GL2_PT_RESET_ST_ARMED		5U
#define GL2_PT_RESET_ST_FAILED		0x80U
#define GL2_PT_RESET_REASON_SHIFT	8U
#define GL2_PT_RESET_DETAIL_SHIFT	16U

#define GL2_PT_CRASH_MAGIC		0x474c3243U /* "GL2C" */
#define GL2_PT_CRASH_VERSION		1U
#define GL2_PT_CRASH_RO_OFF		0x8000U
#define GL2_PT_CRASH_RO_SIZE		128U
#define GL2_PT_CRASH_CPU_INVALID	0xFFFFFFFFU

#define GL2_PT_ABORT_OK_EFAULT		0U
#define GL2_PT_ABORT_SP_BELOW		1U
#define GL2_PT_ABORT_SP_ABOVE		2U
#define GL2_PT_ABORT_NO_LIVE_FRAME	3U
#define GL2_PT_ABORT_RESET_FAIL		4U
#define GL2_PT_ABORT_RESET_BAD_MPIDR	5U
#define GL2_PT_ABORT_RESET_BAD_STATE	6U
#define GL2_PT_ABORT_RESET_EXC		7U

#define GL2_PT_VEC_GXF_ABORT		0x10U
#define GL2_PT_VEC_RESET_FAIL		0x11U

#define GL2_PT_CRASH_F_PANIC_REDIRECT	BIT(0)
#define GL2_PT_CRASH_F_FROM_GUARDED	BIT(1)
#define GL2_PT_CRASH_F_INTACT_FRAME	BIT(2)

/* Opcodes (0x0100..0x011F, 0x0150; 0x0120..0x014F reserved for DMA) */
#define GL2_PT_OP_BASE			0x0100ULL
#define GL2_PT_OP_VERSION		0x0100ULL
#define GL2_PT_OP_GET_CAPS		0x0101ULL
#define GL2_PT_OP_SET_LAYOUT		0x0102ULL
#define GL2_PT_OP_ADOPT			0x0103ULL
#define GL2_PT_OP_RETYPE		0x0104ULL
#define GL2_PT_OP_WRITE_ENTRY		0x0105ULL
#define GL2_PT_OP_WRITE_BATCH		0x0106ULL
#define GL2_PT_OP_XCHG_ENTRY		0x0107ULL
#define GL2_PT_OP_CMPXCHG_ENTRY		0x0108ULL
#define GL2_PT_OP_SWITCH_USER_ROOT	0x0109ULL
#define GL2_PT_OP_APPROVE_EXEC		0x010AULL
#define GL2_PT_OP_PARK			0x010BULL
#define GL2_PT_OP_ARM_CPU		0x010CULL
#define GL2_PT_OP_SET_TCR		0x010DULL
#define GL2_PT_OP_SET_SCTLR		0x010EULL
#define GL2_PT_OP_SET_MAIR		0x010FULL
#define GL2_PT_OP_SET_HCR		0x0110ULL
#define GL2_PT_OP_SET_STAGE2		0x0111ULL
#define GL2_PT_OP_ENTER_GUEST_CTX	0x0112ULL
#define GL2_PT_OP_LEAVE_GUEST_CTX	0x0113ULL
#define GL2_PT_OP_STAGE2_TLBI		0x0114ULL
#define GL2_PT_OP_SET_CPU_START		0x0115ULL
#define GL2_PT_OP_PREPARE_SLEEP		0x0116ULL
#define GL2_PT_OP_DEV_TLBI		0x0117ULL
#define GL2_PT_OP_DEV_TLBI_BATCH	0x0118ULL
#define GL2_PT_OP_SET_USER_PERM		0x0119ULL
#define GL2_PT_OP_WRITE_RANGE		0x011AULL
#define GL2_PT_OP_AT_EXEC		0x011BULL
#define GL2_PT_OP_GET_STATS		0x011CULL
#define GL2_PT_OP_GET_LAST_ERR		0x011DULL
#define GL2_PT_OP_SET_PANIC_ENTRY	0x011EULL
#define GL2_PT_OP_PATCH_EXEC		0x011FULL
#define GL2_PT_OP_DART_REGISTER_MMIO	0x0120ULL
#define GL2_PT_OP_DART_WRITE_MMIO32	0x0121ULL
#define GL2_PT_OP_DART_WRITE_ENTRY	0x0122ULL
#define GL2_PT_OP_DART_CMPXCHG_ENTRY	0x0123ULL
#define GL2_PT_OP_DART_WRITE_RANGE	0x0124ULL
#define GL2_PT_OP_GPU_UAT_REGISTER	0x0130ULL
#define GL2_PT_OP_GPU_UAT_SET_TTB	0x0131ULL
#define GL2_PT_OP_GPU_UAT_WRITE_ENTRY	0x0132ULL
#define GL2_PT_OP_GPU_UAT_WRITE_RANGE	0x0133ULL
#define GL2_PT_OP_GPU_UAT_TLBI		0x0134ULL
#define GL2_PT_OP_SART_REGISTER_MMIO	0x0140ULL
#define GL2_PT_OP_SART_WRITE_MMIO32	0x0141ULL
#define GL2_PT_OP_DMA_CHECK_PA		0x0142ULL
#define GL2_PT_OP_NVMMU_REGISTER_MMIO	0x0143ULL
#define GL2_PT_OP_NVMMU_CONFIG_QUEUE	0x0144ULL
#define GL2_PT_OP_NVMMU_SET_TCB		0x0145ULL
#define GL2_PT_OP_NVMMU_INVAL_TCB	0x0146ULL
#define GL2_PT_OP_NVMMU_RESET_CTRL	0x0147ULL
#define GL2_PT_OP_SET_GUEST_VBAR	0x0150ULL
#define GL2_PT_OP_PRE_ADOPT_WRITE	0x0151ULL
#define GL2_PT_OP_HIBERNATE_BEGIN	0x0152ULL
#define GL2_PT_OP_HIBERNATE_HASH	0x0153ULL
#define GL2_PT_OP_HIBERNATE_FINALIZE	0x0154ULL
#define GL2_PT_OP_HIBERNATE_RESTORE	0x0155ULL
#define GL2_PT_OP_HIBERNATE_PARK	0x0156ULL
#define GL2_PT_OP_SEP_MBOX_SEND		_GL2_PT_ULL(0x0157) /* x1=mmio_pa, x2=msg0, x3=msg1 */
#define GL2_PT_OP_SEP_MBOX_RECV		_GL2_PT_ULL(0x0158) /* x1=mmio_pa, x2=flags(0) */
#define GL2_PT_SEP_RECV_POPPED		(_GL2_PT_ULL(1) << 32)

/* Feature flags returned in x1 by GL2_PT_OP_VERSION */
#define GL2_PT_FEAT_L2_BLOCKS		BIT_ULL(0)
#define GL2_PT_FEAT_BATCH		BIT_ULL(1)
#define GL2_PT_FEAT_XCHG		BIT_ULL(2)
#define GL2_PT_FEAT_EXEC_APPROVE	BIT_ULL(3)
#define GL2_PT_FEAT_READY		BIT_ULL(4)
#define GL2_PT_FEAT_ACTIVE		BIT_ULL(5)
#define GL2_PT_FEAT_LOCKED_EL1		BIT_ULL(6)
#define GL2_PT_FEAT_EXEC_REVOKE		BIT_ULL(7)
#define GL2_PT_FEAT_MON_TTBR0		BIT_ULL(8)
#define GL2_PT_FEAT_PARK		BIT_ULL(9)
#define GL2_PT_FEAT_ARM_GXF		BIT_ULL(10)
#define GL2_PT_FEAT_REG_OPS		BIT_ULL(11)
#define GL2_PT_FEAT_STAGE2		BIT_ULL(12)
#define GL2_PT_FEAT_CPU_LIFECYCLE	BIT_ULL(13)
#define GL2_PT_FEAT_LOCKED_EL0		BIT_ULL(14)
#define GL2_PT_FEAT_HCRX		BIT_ULL(15)
#define GL2_PT_FEAT_ALT_GRANULES	BIT_ULL(16)
#define GL2_PT_FEAT_WRITE_RANGE		BIT_ULL(17)
#define GL2_PT_FEAT_AT_EXEC		BIT_ULL(18)
#define GL2_PT_FEAT_REGS_MODE		BIT_ULL(19)
#define GL2_PT_FEAT_DIAG		BIT_ULL(20)
#define GL2_PT_FEAT_CRASH_REC		BIT_ULL(21)
#define GL2_PT_FEAT_DMA_DART		BIT_ULL(22)
#define GL2_PT_FEAT_DMA_SART		BIT_ULL(23)
#define GL2_PT_FEAT_PATCH_EXEC		BIT_ULL(24)
#define GL2_PT_FEAT_ADOPT_DIAG		BIT_ULL(25)
#define GL2_PT_FEAT_GUEST_VBAR		BIT_ULL(26)
#define GL2_PT_FEAT_DMA_NVMMU		BIT_ULL(27)
#define GL2_PT_FEAT_DMA_GPU_UAT		BIT_ULL(28)
#define GL2_PT_FEAT_PRE_ADOPT_WRITE	BIT_ULL(29)
#define GL2_PT_FEAT_HIBERNATE		BIT_ULL(30)
#define GL2_PT_FEAT_GXF_STICKY_LOCK	(_GL2_PT_ULL(1) << 31)
#define GL2_PT_FEAT_SEP_MBOX		(_GL2_PT_ULL(1) << 32)
#define GL2_PT_FEAT_FTPM_NV		(_GL2_PT_ULL(1) << 33)

/* Capability selectors for GL2_PT_OP_GET_CAPS */
#define GL2_PT_CAP_MAX_BATCH		0ULL
#define GL2_PT_CAP_GRANULE_SHIFT	1ULL
#define GL2_PT_CAP_RAM_BASE		2ULL
#define GL2_PT_CAP_RAM_SIZE		3ULL
#define GL2_PT_CAP_FRAME_TABLE_PA	4ULL
#define GL2_PT_CAP_FRAME_TABLE_SIZE	5ULL
#define GL2_PT_CAP_MAX_CPUS		6ULL
#define GL2_PT_CAP_MON_ASID		7ULL
#define GL2_PT_CAP_TCR_MUTABLE_MASK	8ULL
#define GL2_PT_CAP_SCTLR_MUTABLE_MASK	9ULL
#define GL2_PT_CAP_HCR_GUEST_MUST_SET	10ULL
#define GL2_PT_CAP_HCR_GUEST_MUST_CLR	11ULL
#define GL2_PT_CAP_MAX_RANGE		12ULL
#define GL2_PT_CAP_MODE			13ULL
#define GL2_PT_CAP_DIAG_RO_OFF		14ULL
#define GL2_PT_CAP_DIAG_RO_SIZE		15ULL
#define GL2_PT_CAP_TCR_SET_ONLY_MASK	16ULL
#define GL2_PT_CAP_TCR_CLR_ONLY_MASK	17ULL
#define GL2_PT_CAP_SCTLR_SET_ONLY_MASK	18ULL
#define GL2_PT_CAP_SCTLR_CLR_ONLY_MASK	19ULL
#define GL2_PT_CAP_CRASH_RO_OFF		20ULL
#define GL2_PT_CAP_CRASH_RO_SIZE	21ULL
#define GL2_PT_CAP_MAX_DMA_MMIO		22ULL
#define GL2_PT_CAP_DMA_MMIO_COUNT	23ULL
#define GL2_PT_CAP_MAX_DMA_TTBR_PINS	24ULL
#define GL2_PT_CAP_MAX_PATCH_WORDS	25ULL
#define GL2_PT_CAP_GUEST_VBAR_SLOTS	26ULL
#define GL2_PT_CAP_MAX_DMA_TLBI_PINS	27ULL
#define GL2_PT_CAP_DMA_INV_RO_OFF	28ULL
#define GL2_PT_CAP_DMA_INV_RO_SIZE	29ULL
#define GL2_PT_CAP_DMA_LEAF_RO_OFF	30ULL
#define GL2_PT_CAP_DMA_LEAF_RO_SIZE	31ULL
#define GL2_PT_CAP_MAX_DMA_NVMMU	32ULL
#define GL2_PT_CAP_MAX_DMA_UAT		33ULL
#define GL2_PT_CAP_HW_ROOT_FLAGS	34ULL
#define GL2_PT_CAP_HIB_SNAP_MAX_PAGES	35ULL
#define GL2_PT_CAP_HIB_PARKED_MASK	36ULL
#define GL2_PT_CAP_FTPM_NV_SEQ		_GL2_PT_ULL(37)
#define GL2_PT_CAP_SEP_REV_FLOOR	_GL2_PT_ULL(38)

/* GL2-mediated authenticated S4 hibernation (ABI v1.18) */
#define GL2_PT_HIB_MAGIC		0x474c3248U /* "GL2H" */
#define GL2_PT_HIB_VERSION		1U
#define GL2_PT_HIB_MAX_SNAP_PAGES	128U
#define GL2_PT_HIB_MAX_HASH_BATCH	2048U
#define GL2_PT_HIB_MAX_PBE_PAGES	704U
#define GL2_PT_HIB_MAX_RANGE_PAGES	64U
#define GL2_PT_HIB_PBES_PER_PAGE	(GL2_FTPM_PAGE_SIZE / sizeof(struct gl2_pt_hib_pbe))
#define GL2_PT_HIB_RANGES_PER_PAGE	(GL2_FTPM_PAGE_SIZE / sizeof(struct gl2_pt_hib_range))

/* Physical frame types & RETYPE flags for DMA tables */
#define GL2_PT_FRAME_DART_PT		7ULL
#define GL2_PT_FRAME_GPU_UAT_PT		8ULL
#define GL2_PT_FRAME_NVMMU_TCB		9ULL
#define GL2_PT_RETYPE_DART2		BIT_ULL(2)

/* DMA mediation constants */
#define GL2_PT_MAX_DMA_MMIO		128U
#define GL2_PT_DART_MMIO_F_T8110	BIT_ULL(0)
#define GL2_PT_DART_MMIO_F_DART2_FMT	BIT_ULL(1)
#define GL2_PT_DART_MMIO_F_T8020_USB4	BIT_ULL(2)
#define GL2_PT_SART_MMIO_F_V2		BIT_ULL(0)
#define GL2_PT_SART_MMIO_F_V3		BIT_ULL(1)
#define GL2_PT_SART_MMIO_F_V4		BIT_ULL(2)
#define GL2_PT_DART_PTE_F_MMIO		BIT_ULL(8)
#define GL2_PT_DART_RANGE_SET		0U
#define GL2_PT_DART_RANGE_CLEAR		1U
#define GL2_PT_NVMMU_ROLE_TCB		0ULL
#define GL2_PT_NVMMU_ROLE_PRP		1ULL
#define GL2_PT_NVMMU_MMIO_F_SECURE_LSQ	BIT_ULL(0)
#define GL2_PT_NVMMU_MMIO_F_WRITEQ_32	BIT_ULL(1)
#define GL2_PT_NVMMU_CFG_F_ENABLE_LSQ	BIT_ULL(0)
#define GL2_PT_NVMMU_CFG_F_LSQ_ONLY	BIT_ULL(1)
#define GL2_PT_NVMMU_RESET_F_STOPPED	BIT_ULL(0)
#define GL2_PT_UAT_MAX_REGIONS		4U
#define GL2_PT_UAT_RETYPE_F_CLEAN_POC	BIT_ULL(3)
#define GL2_PT_UAT_ROLE_TTBAT		0ULL
#define GL2_PT_UAT_ROLE_FW_ROOT		1ULL
#define GL2_PT_UAT_ROLE_RES_TABLE	2ULL
#define GL2_PT_UAT_REG_F_CLEAN_POC	BIT_ULL(0)
#define GL2_PT_UAT_REG_OAS_SHIFT	8U
#define GL2_PT_UAT_REG_SEC_ROOT_SHIFT	16U
#define GL2_PT_UAT_PTE_F_MMIO		BIT_ULL(2)
#define GL2_PT_UAT_PTE_F_CLEAN_POC	BIT_ULL(3)
#define GL2_PT_UAT_RANGE_SET		0ULL
#define GL2_PT_UAT_RANGE_CLEAR		1ULL
#define GL2_PT_UAT_RANGE_REPROT		2ULL
#define GL2_PT_UAT_TLBI_ALL		0ULL
#define GL2_PT_UAT_TLBI_ASID		1ULL
#define GL2_PT_UAT_TLBI_INVAL_RESERVED	2ULL

/* Monitor modes returned by GL2_PT_CAP_MODE */
#define GL2_PT_MODE_OFF			0U
#define GL2_PT_MODE_REGS		1U
#define GL2_PT_MODE_FULL		2U

/* Physical frame types for GL2_PT_OP_RETYPE */
#define GL2_PT_FRAME_ORDINARY		0ULL
#define GL2_PT_FRAME_PT			1ULL
#define GL2_PT_FRAME_KERNEL_EXEC	2ULL
#define GL2_PT_FRAME_MONITOR		3ULL
#define GL2_PT_FRAME_S2_PT		4ULL
#define GL2_PT_FRAME_USER_4K_PT		5ULL
#define GL2_PT_FRAME_USER_64K_PT	6ULL

/* GL2_PT_OP_SET_LAYOUT flags */
#define GL2_PT_LAYOUT_USER_LVL_SHIFT	0U
#define GL2_PT_LAYOUT_KERN_LVL_SHIFT	2U
#define GL2_PT_LAYOUT_ASID_IN_TTBR1	BIT_ULL(4)

/* GL2_PT_OP_ADOPT flags (x2) */
#define GL2_PT_ADOPT_LEVEL_MASK		0x3ULL
#define GL2_PT_ADOPT_KERNEL		BIT_ULL(2)
#define GL2_PT_ADOPT_PIN_ROOT		BIT_ULL(3)
#define GL2_PT_ADOPT_ALLOW_MONITOR_GL	BIT_ULL(4)

/* GL2_PT_OP_RETYPE flags (x4) */
#define GL2_PT_RETYPE_KERNEL		BIT_ULL(0)
#define GL2_PT_RETYPE_IS_ROOT		BIT_ULL(1)

/* GL2_PT_OP_WRITE_RANGE modes (x5[15:8]) and accumulated return bits (x1) */
#define GL2_PT_RANGE_SET		0ULL
#define GL2_PT_RANGE_CLEAR		1ULL
#define GL2_PT_RANGE_CHPROT		2ULL
#define GL2_PT_RANGE_LEVEL_MASK		0x3ULL
#define GL2_PT_RANGE_MODE_SHIFT		8U
#define GL2_PT_RANGE_ACC_AF		BIT_ULL(0)
#define GL2_PT_RANGE_ACC_DIRTY		BIT_ULL(1)
#define GL2_PT_RANGE_ACC_DBM		BIT_ULL(2)
#define GL2_PT_RANGE_ACC_CNT_SHIFT	32U

/* GL2_PT_OP_PATCH_EXEC flags (x4, ABI v1.11) */
#define GL2_PT_PATCH_F_RANGE		BIT_ULL(0)
#define GL2_PT_PATCH_F_FILL		BIT_ULL(1)
#define GL2_PT_PATCH_F_LITERAL64	BIT_ULL(2)

/* GL2_PT_OP_SWITCH_USER_ROOT x2 flags */
#define GL2_PT_SWITCH_ASID_MASK		0xFFFFULL
#define GL2_PT_SWITCH_F_CNP		BIT_ULL(16)
#define GL2_PT_SWITCH_F_TCR_MASK	BIT_ULL(17)

/* GL2_PT_OP_PREPARE_SLEEP x1 flags (ABI v1.10) */
#define GL2_PT_SLEEP_F_DISABLE_DCACHE	BIT_ULL(0)
#define GL2_PT_SLEEP_F_ABORT		BIT_ULL(1)

/* GL2_PT_OP_ENTER_GUEST_CTX guest VBAR slot selector (x2[2:1], ABI v1.13) */
#define GL2_PT_MAX_GUEST_VBAR_SLOTS	4U
#define GL2_PT_ENTER_VBAR_SLOT_SHIFT	1U
#define GL2_PT_ENTER_VBAR_SLOT_MASK	(0x3ULL << GL2_PT_ENTER_VBAR_SLOT_SHIFT)

/* GL2_PT_OP_LEAVE_GUEST_CTX x1 flags */
#define GL2_PT_LEAVE_UNPIN_S2		BIT_ULL(0)
#define GL2_PT_LEAVE_SKIP_HCRX		BIT_ULL(1)

/* GL2_PT_OP_STAGE2_TLBI operations (x3) and flags */
#define GL2_PT_S2_TLBI_VMALLS12		0ULL
#define GL2_PT_S2_TLBI_IPA		1ULL
#define GL2_PT_S2_TLBI_IPA_RANGE	2ULL
#define GL2_PT_S2_TLBI_IPA_NSH		3ULL
#define GL2_PT_S2_TLBI_CPU_CTX		4ULL
#define GL2_PT_S2_TLBI_S1E2		5ULL
#define GL2_PT_S2_TLBI_F_LEAF		BIT_ULL(0)
#define GL2_PT_S2_TLBI_F_SKIP_S1	BIT_ULL(1)
#define GL2_PT_S2_TLBI_MAX_PAGES	512U
#define GL2_PT_S2_TLBI_OP_MASK		0xFFULL
#define GL2_PT_S2_TLBI_OP_HAS_VTCR	BIT_ULL(31) /* ABI v1.10 */
#define GL2_PT_S2_TLBI_VTCR_SHIFT	32U

/* Sub-op selectors for GL2_PT_S2_TLBI_S1E2 (x5) */
#define GL2_PT_S1E2_TLBI_VMALLE1IS	0ULL
#define GL2_PT_S1E2_TLBI_VAE1IS		1ULL
#define GL2_PT_S1E2_TLBI_VALE1IS	2ULL
#define GL2_PT_S1E2_TLBI_ASIDE1IS	3ULL
#define GL2_PT_S1E2_TLBI_VAAE1IS	4ULL
#define GL2_PT_S1E2_TLBI_VAALE1IS	5ULL
#define GL2_PT_S1E2_TLBI_RVAE1IS	6ULL
#define GL2_PT_S1E2_TLBI_RVALE1IS	7ULL
#define GL2_PT_S1E2_TLBI_RVAAE1IS	8ULL
#define GL2_PT_S1E2_TLBI_RVAALE1IS	9ULL

/* GL2_PT_OP_AT_EXEC operations and flags */
#define GL2_PT_AT_S1E1R			0U
#define GL2_PT_AT_S1E1W			1U
#define GL2_PT_AT_S1E0R			2U
#define GL2_PT_AT_S1E0W			3U
#define GL2_PT_AT_S1E1RP		4U
#define GL2_PT_AT_S1E1WP		5U
#define GL2_PT_AT_S1E1A			6U
#define GL2_PT_AT_F_PAN			BIT(0)
#define GL2_PT_AT_F_SWITCH_S2		BIT(1)

/* Diagnostics helpers */
#define GL2_PT_CPU_SELF			0xFFFFFFFFULL
#define GL2_PT_STAT_TOTAL_CALLS		0ULL
#define GL2_PT_STAT_TOTAL_ERRORS	1ULL
#define GL2_PT_ERR_INFO_SUMMARY		0ULL
#define GL2_PT_ERR_INFO_ARG0		1ULL
#define GL2_PT_ERR_INFO_ARG1		2ULL
#define GL2_PT_ERR_INFO_SEQ		3ULL
#define GL2_PT_ERR_INFO_CODE		4ULL
#define GL2_PT_ERR_INFO_OP		5ULL
#define GL2_PT_ERR_INFO_ADOPT_PA	6ULL
#define GL2_PT_ERR_INFO_ADOPT_VA	7ULL
#define GL2_PT_ERR_INFO_ADOPT_RULE	8ULL
#define GL2_PT_ERR_INFO_ADOPT_INSN	9ULL
#define GL2_PT_ERR_INFO_ADOPT_PTE	10ULL

#define GL2_PT_ADOPT_REASON_NONE	0U
#define GL2_PT_ADOPT_REASON_PRECOND	1U
#define GL2_PT_ADOPT_REASON_MONITOR_WIN	2U
#define GL2_PT_ADOPT_REASON_TABLE_ATTR	3U
#define GL2_PT_ADOPT_REASON_TABLE_CLAIM	4U
#define GL2_PT_ADOPT_REASON_LEAF_GEOM	5U
#define GL2_PT_ADOPT_REASON_LEAF_WX	6U
#define GL2_PT_ADOPT_REASON_LEAF_FRAME	7U
#define GL2_PT_ADOPT_REASON_FORBID_INSN	8U
#define GL2_PT_ADOPT_REASON_DMA		9U

/* GL2_PT_ADOPT_REASON_DMA subcodes recorded in adopt_fail.rule_id */
#define GL2_DMA_ADOPT_ERR_PD_TOTAL	1U
#define GL2_DMA_ADOPT_ERR_PD_BOUNDS	2U
#define GL2_DMA_ADOPT_ERR_PD_READ	3U
#define GL2_DMA_ADOPT_ERR_PD_NONACTIVE	4U
#define GL2_DMA_ADOPT_ERR_PD_MIXED	5U
#define GL2_DMA_ADOPT_ERR_MON_MAP	6U
#define GL2_DMA_ADOPT_ERR_DART_LIVE	7U
#define GL2_DMA_ADOPT_ERR_SART_SNAP	8U
#define GL2_DMA_ADOPT_ERR_UAT_ADOPT	9U
#define GL2_DMA_ADOPT_ERR_RESET_VECTOR	10U

struct gl2_pt_batch_entry {
	u64 table_pa;
	u64 new_pte;
	u32 index;
	u32 expected_level;
};

static_assert(sizeof(struct gl2_pt_batch_entry) == 24);

struct gl2_pt_cpu_start_req {
	u64 kernel_root_pa;
	u64 tcr_el1;
	u64 mair_el1;
	u64 sctlr_el1;
	u64 vbar_el1;
	u64 entry_va;
	u64 context_arg;
	u64 flags;
};

static_assert(sizeof(struct gl2_pt_cpu_start_req) == 64);

struct gl2_pt_at_req {
	u64 s2_root_pa;
	u64 vttbr_meta;
	u64 vtcr_el2;
	u64 hcr_el2;
	u64 vaddr;
	u32 at_op;
	u32 flags;
	u64 reserved[2];
};

static_assert(sizeof(struct gl2_pt_at_req) == 64);

struct gl2_pt_cpu_diag {
	u64 op_counts[GL2_PT_DIAG_OP_SLOTS];
	s64 last_err;
	u64 last_err_op;
	u64 last_err_arg0;
	u64 last_err_arg1;
	u64 last_err_seq;
	u64 total_calls;
	u64 last_op_entered;
	u64 last_op_completed;
};

static_assert(sizeof(struct gl2_pt_cpu_diag) == 320);

struct gl2_pt_cpu_reset_diag {
	u64 status;
	u64 mpidr;
};

static_assert(sizeof(struct gl2_pt_cpu_reset_diag) == 16);

struct gl2_pt_diag_view {
	u32 magic;
	u32 abi_version;
	u32 mode;
	u32 max_cpus;
	u32 op_slots;
	u32 cpu_stride;
	u64 reserved[5];
	struct gl2_pt_cpu_diag cpus[GL2_PT_MAX_CPUS];
	struct gl2_pt_cpu_reset_diag cpu_reset[GL2_PT_MAX_CPUS];
};

static_assert(offsetof(struct gl2_pt_diag_view, cpu_reset) == GL2_PT_DIAG_RESET_OFF);
static_assert(sizeof(struct gl2_pt_diag_view) == 10816);

#define GL2_PT_DIAG_UAT_SCAN_OFF		10880U
#define GL2_PT_DIAG_UAT_SCAN_LOG_OFF		10928U

#define GL2_PT_UAT_SCAN_ERR_NONE		0U
#define GL2_PT_UAT_SCAN_ERR_BAD_DESC		1U
#define GL2_PT_UAT_SCAN_ERR_BAD_HI_BITS		2U
#define GL2_PT_UAT_SCAN_ERR_CHILD_NOT_RAM	3U
#define GL2_PT_UAT_SCAN_ERR_ROOT_CYCLE		4U
#define GL2_PT_UAT_SCAN_ERR_CHILD_TYPE		5U
#define GL2_PT_UAT_SCAN_ERR_CHILD_UNRES		6U
#define GL2_PT_UAT_SCAN_ERR_CHILD_LEVEL		7U
#define GL2_PT_UAT_SCAN_ERR_CHILD_UNREF		8U
#define GL2_PT_UAT_SCAN_ERR_ROLE_CONFLICT	9U
#define GL2_PT_UAT_SCAN_ERR_LEAF_NOT_ORD	10U
#define GL2_PT_UAT_SCAN_ERR_LEAF_FROZEN		11U
#define GL2_PT_UAT_SCAN_ERR_LEAF_MMIO		12U
#define GL2_PT_UAT_SCAN_ERR_SEC_ROOT		13U
#define GL2_PT_UAT_SCAN_ERR_LEAF_NOT_FW_MEM	14U
#define GL2_PT_UAT_SCAN_ERR_CHILD_UNOWNED	15U
#define GL2_PT_UAT_SCAN_ERR_COUNT		16U
#define GL2_PT_UAT_SCAN_LOG_MAX			8U

#define GL2_PT_UAT_SCAN_F_IN_ADOPT		BIT(0)
#define GL2_PT_UAT_SCAN_F_SEC_ROOT		BIT(1)
#define GL2_PT_UAT_SCAN_F_FROZEN		BIT(2)
#define GL2_PT_UAT_SCAN_F_TGT_LVL_SHIFT		4U

struct gl2_pt_uat_scan_diag {
	u64 seq;
	u64 pte;
	u64 target_pa;
	u64 table_pa;
	u16 entry_idx;
	u8 region_role;
	u8 page_idx;
	u8 level;
	u8 reason;
	u8 target_type;
	u8 flags;
	u64 reserved;
};

static_assert(sizeof(struct gl2_pt_uat_scan_diag) == 48);

struct gl2_pt_uat_scan_entry {
	u64 pte;
	u64 target_pa;
	u64 table_pa;
	u16 entry_idx;
	u8 region_role;
	u8 page_idx;
	u8 level;
	u8 reason;
	u8 target_type;
	u8 flags;
};

static_assert(sizeof(struct gl2_pt_uat_scan_entry) == 32);

struct gl2_pt_uat_scan_log {
	u64 seq;
	u32 total_count;
	u32 recorded;
	u32 reason_counts[GL2_PT_UAT_SCAN_ERR_COUNT];
	struct gl2_pt_uat_scan_entry entries[GL2_PT_UAT_SCAN_LOG_MAX];
};

static_assert(sizeof(struct gl2_pt_uat_scan_log) == 336);

struct gl2_pt_crash_record {
	u32 magic;
	u32 version;
	u64 seq;
	u32 cpu_slot;
	u32 check_failed;
	u32 vector_slot;
	u32 flags;
	u64 op;
	u64 arg0;
	u64 arg1;
	u64 esr_gl1;
	u64 elr_gl1;
	u64 far_gl1;
	u64 spsr_gl1;
	u64 aspsr_gl1;
	u64 sp_at_abort;
	u64 orig_elr_gl1;
	u64 orig_spsr_gl1;
	u64 tcr_at_abort;
};

static_assert(sizeof(struct gl2_pt_crash_record) == 128);
static_assert(offsetof(struct gl2_pt_crash_record, spsr_gl1) == 0x50);

#define GL2_PT_DMA_INV_MAGIC		0x474c3249U /* "GL2I" */
#define GL2_PT_DMA_INV_VERSION		2U
#define GL2_PT_DMA_INV_RO_OFF		0xC000U
#define GL2_PT_DMA_INV_MAX_ENTRIES	128U
#define GL2_PT_DMA_INV_RO_SIZE		3088U

#define GL2_DMA_INV_KIND_NONE		0U
#define GL2_DMA_INV_KIND_DART		1U
#define GL2_DMA_INV_KIND_SART		2U
#define GL2_DMA_INV_KIND_NVMMU		3U
#define GL2_DMA_INV_KIND_CPU_RESET	4U
#define GL2_DMA_INV_KIND_SEP_MBOX	_GL2_PT_U(5)

#define GL2_DMA_INV_S_SCANNING		BIT(0)
#define GL2_DMA_INV_S_READY		BIT(1)
#define GL2_DMA_INV_S_UNMEDIATED	BIT(2)
#define GL2_DMA_INV_S_HAS_CTC		BIT(3)
#define GL2_DMA_INV_S_BOOT_INV		BIT(4)
#define GL2_DMA_INV_S_MON_MAPPED	BIT(5)
#define GL2_DMA_INV_S_SART_SNAP		BIT(6)
#define GL2_DMA_INV_S_PROBED		BIT(7)
#define GL2_DMA_INV_S_DEFER_USB		BIT(8)
#define GL2_DMA_INV_S_ADOPTED		BIT(9)
#define GL2_DMA_INV_S_FAULTED		BIT(10)
#define GL2_DMA_INV_S_RO_ONLY		BIT(11)

#define GL2_DMA_INV_REASON_MEDIATED		0U
#define GL2_DMA_INV_REASON_MEDIATED_QUIESCED	1U
#define GL2_DMA_INV_REASON_UNMED_COMPAT		2U
#define GL2_DMA_INV_REASON_UNMED_GEOMETRY	3U
#define GL2_DMA_INV_REASON_UNMED_DT_PROP	4U
#define GL2_DMA_INV_REASON_UNMED_CONSUMER	5U
#define GL2_DMA_INV_REASON_UNMED_LOCKED		6U
#define GL2_DMA_INV_REASON_UNMED_LIVE_USB	7U
#define GL2_DMA_INV_REASON_UNMED_POWER_FAIL	8U
#define GL2_DMA_INV_REASON_UNMED_FAULT		9U
#define GL2_DMA_INV_REASON_UNMED_LOCKED_CLAIM	10U
#define GL2_DMA_INV_REASON_RO_SEALED		11U
#define GL2_DMA_INV_REASON_UNMED_MISSING_OAS	12U
#define GL2_DMA_INV_REASON_RESET_VECTOR		13U
#define GL2_DMA_INV_REASON_SEP_MBOX		_GL2_PT_U(14)

#define GL2_DMA_PROBE_F_DID_POWER	BIT(0)
#define GL2_DMA_PROBE_F_DEFERRED	BIT(1)
#define GL2_DMA_PROBE_F_ADOPT_RAN	BIT(2)
#define GL2_DMA_PROBE_F_ADOPT_PROMOTED	BIT(3)
#define GL2_DMA_PROBE_F_ADOPT_GATED	BIT(4)
#define GL2_DMA_PROBE_F_USB_RETAINED	BIT(5)
#define GL2_DMA_PROBE_F_ADOPT_SAW_TCR	BIT(6)
#define GL2_DMA_PROBE_F_ADOPT_SAW_TTBR	BIT(7)
#define GL2_DMA_PRE_PS_NONE		0x0FU

struct gl2_pt_dma_inv_entry {
	u64 pa_base;
	u32 size;
	u16 kind;
	u16 flags;
	u16 state;
	u16 tun_count;
	u8 reason;
	u8 probe_flags;
	u8 pre_ps;
	u8 pd_count;
};

struct gl2_pt_dma_inv_view {
	u32 magic;
	u32 version;
	u32 count;
	u16 tunable_total;
	u8 tunable_overflow;
	u8 pad;
	struct gl2_pt_dma_inv_entry entries[GL2_PT_DMA_INV_MAX_ENTRIES];
};

static_assert(sizeof(struct gl2_pt_dma_inv_entry) == 24);
static_assert(sizeof(struct gl2_pt_dma_inv_view) == GL2_PT_DMA_INV_RO_SIZE);

#define GL2_PT_DMA_LEAF_MAGIC		0x474c324cU /* "GL2L" */
#define GL2_PT_DMA_LEAF_VERSION		1U
#define GL2_PT_DMA_LEAF_RO_OFF		0xD000U
#define GL2_PT_DMA_LEAF_MAX_ENTRIES	128U
#define GL2_PT_DMA_LEAF_RO_SIZE		2064U

struct gl2_pt_dma_leaf_entry {
	u64 pa_base;
	u64 size;
};

struct gl2_pt_dma_leaf_view {
	u32 magic;
	u32 version;
	u32 count;
	u32 pad;
	struct gl2_pt_dma_leaf_entry entries[GL2_PT_DMA_LEAF_MAX_ENTRIES];
};

static_assert(sizeof(struct gl2_pt_dma_leaf_entry) == 16);
static_assert(sizeof(struct gl2_pt_dma_leaf_view) == GL2_PT_DMA_LEAF_RO_SIZE);

struct gl2_pt_hib_begin_req {
	u32 snap_page_count;
	u32 reserved;
	u64 snap_pages[GL2_PT_HIB_MAX_SNAP_PAGES];
};

static_assert(sizeof(struct gl2_pt_hib_begin_req) == 1032);

struct gl2_pt_hib_hash_entry {
	u64 orig_pa;
	u64 data_pa;
};

static_assert(sizeof(struct gl2_pt_hib_hash_entry) == 16);

struct gl2_pt_hib_header {
	u32 magic;
	u32 version;
	u64 target_ttbr1;
	u64 reenter_va;
	u64 reserved_ttbr0;
	u64 monitor_va_base;
	u64 carveout_pa;
	u64 ram_base;
	u64 ram_size;
	u64 boot_layout;
	u64 page_count;
	u64 snap_bytes;
	u64 ft_runs;
	u32 snap_page_count;
	u32 flags;
	u64 snap_pages[GL2_PT_HIB_MAX_SNAP_PAGES];
	u8 pages_sha[32];
	u8 snap_sha[32];
	u8 nonce[16];
	u64 nv_seq_floor;
	u64 sep_rev_floor;
	u8 tag[32];
};

#define GL2_PT_HIB_HDR_V1_18_SIZE	1240U
static_assert(sizeof(struct gl2_pt_hib_header) == 1256);

struct gl2_pt_hib_pbe {
	u64 dst_pa;
	u64 src_pa;
};

static_assert(sizeof(struct gl2_pt_hib_pbe) == 16);

struct gl2_pt_hib_range {
	u64 start_pa;
	u64 nr_pages;
};

static_assert(sizeof(struct gl2_pt_hib_range) == 16);

struct gl2_pt_hib_restore_req {
	struct gl2_pt_hib_header hdr;
	u64 pbe_pages_pa;
	u32 pbe_page_count;
	u32 pbe_count;
	u64 range_pages_pa;
	u32 range_page_count;
	u32 range_count;
};

static_assert(sizeof(struct gl2_pt_hib_restore_req) == 1288);

struct apple_gl2_ptmon_kstats {
	u64 op_counts[GL2_PT_DIAG_OP_SLOTS];
	u64 op_errors[GL2_PT_DIAG_OP_SLOTS];
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	u64 op_ticks[GL2_PT_DIAG_OP_SLOTS];
	u64 op_max_ticks[GL2_PT_DIAG_OP_SLOTS];
	u64 total_ticks;
#endif
	u64 total_calls;
	u64 total_errors;
	u64 dma_eagain_retries;
};

struct apple_gl2_ptmon_refusal {
	u64 seq;
	u64 op;
	s64 rc;
	u64 arg0;
	u64 arg1;
	u64 arg2;
	int cpu;
};

enum apple_gl2_ptmon_stage {
	APPLE_GL2_PTMON_STAGE_NONE = 0,
	APPLE_GL2_PTMON_STAGE_PROBE,
	APPLE_GL2_PTMON_STAGE_SETUP,
	APPLE_GL2_PTMON_STAGE_VERSION,
	APPLE_GL2_PTMON_STAGE_CAPS,
	APPLE_GL2_PTMON_STAGE_LAYOUT,
	APPLE_GL2_PTMON_STAGE_ADOPT,
	APPLE_GL2_PTMON_STAGE_ARM,
	APPLE_GL2_PTMON_STAGE_ACTIVE,
};

enum apple_gl2_ptmon_step_id {
	PTMON_STEP_MAP = 0,
	PTMON_STEP_SETUP_CPU,
	PTMON_STEP_VERSION,
	PTMON_STEP_GET_CAPS,
	PTMON_STEP_SET_LAYOUT,
	PTMON_STEP_ADOPT,
	PTMON_STEP_SET_PANIC_ENTRY,
	PTMON_STEP_ARM_CPU,
	PTMON_STEP_REGISTER,
	PTMON_STEP_COUNT,
};

struct apple_gl2_ptmon_step {
	bool done;
	s64 rc;
	u64 val;
	u64 ns;
};

struct apple_gl2_ptmon_selfcheck {
	bool valid;
	bool has_hcrx;
	u32 changed_mask;
	u64 gxf_config;
	u64 sprr_config;
	u64 sprr_kernel;
	u64 sprr_user;
	u64 sctlr_el1;
	u64 tcr_el1;
	u64 ttbr0_el1;
	u64 ttbr1_el1;
	u64 mair_el1;
	u64 hcr_el2;
	u64 hcrx_el2;
	u64 vbar_el1;
	s64 stats_calls_rc;
	u64 stats_calls;
	s64 stats_errs_rc;
	u64 stats_errs;
	s64 last_err_rc;
	u64 last_err_summary;
};

struct apple_gl2_ptmon_cpu_vmsa_sample {
	u64 hw_tcr;
	u64 hw_ttbr0;
	u64 hw_ttbr1;
	u64 exp_tcr;
	u64 exp_ttbr0;
	u64 mm_pgd_pa;
	u64 mm_asid;
	unsigned int mm_page_shift;
	bool exp_valid;
	bool mm_is_init;
};

struct apple_gl2_ptmon_boot_refusal {
	bool valid;
	const char *step;
	s64 rc;
	u64 detail;
	bool has_mon_err;
	s64 mon_err;
	u64 mon_op;
	u64 mon_arg0;
	u64 mon_arg1;
	bool has_adopt_diag;
	u32 adopt_reason;
	u32 adopt_level;
	u32 adopt_rule;
	u32 adopt_insn;
	u64 adopt_pa;
	u64 adopt_va;
	u64 adopt_pte;
};

struct apple_gl2_ptmon_sleep_stats {
	u64 entries;
	u64 wakes;
	u64 last_wake_reset_status;
	u64 last_wake_mpidr;
	s64 last_sleep_rc;
	s64 last_wake_ping_rc;
	bool wake_rearm_failed;
};

struct apple_gl2_ptmon_trace {
	enum apple_gl2_ptmon_stage reached;
	const char *stop_reason;
	struct apple_gl2_ptmon_boot_refusal boot_refusal;
	struct apple_gl2_ptmon_step steps[PTMON_STEP_COUNT];
	struct apple_gl2_ptmon_selfcheck selfcheck;
};

/*
 * Cluster hotplug is serialized by the CPU hotplug write lock. Keep its
 * requests separate from the system suspend broadcast. Each parked target
 * replies in its own slot with HELD, STOPPED or a negative errno.
 */
enum ptmon_cluster_phase {
	PTMON_IDLE,
	PTMON_HOLD,
	PTMON_HELD,
	PTMON_STOP,
	PTMON_STOPPING,
	PTMON_STOPPED,
	PTMON_RELEASE,
};

static inline int ptmon_cluster_reply(int ret, int success)
{
	if (ret > 0)
		ret = -EIO;
	return ret ?: success;
}

static inline bool ptmon_cluster_ack_hold(int *phase, int ret)
{
	int reply = ptmon_cluster_reply(ret, PTMON_HELD);

	return cmpxchg(phase, PTMON_HOLD, reply) == PTMON_HOLD && !ret;
}

static inline bool ptmon_cluster_claim_stop(int *phase)
{
	return cmpxchg(phase, PTMON_STOP, PTMON_STOPPING) == PTMON_STOP;
}

/* A committed target must power off even if the requester timed out. */
static inline bool ptmon_cluster_finish_stop(int *phase, int ret)
{
	int reply = ptmon_cluster_reply(ret, PTMON_STOPPED);

	if (cmpxchg(phase, PTMON_STOPPING, reply) == PTMON_RELEASE) {
		/* Publish the boot path to the next cpu_boot(). */
		smp_store_release(phase, PTMON_IDLE);
	}
	return !ret;
}

/* Record errors but wait for the remaining targets to reply. */
static inline bool ptmon_cluster_replied(int phase, int reply, int *error)
{
	if (phase < 0)
		*error = phase;
	return phase < 0 || phase == reply;
}

static inline void ptmon_cluster_release(int *phase)
{
	/* Only a target in the middle of a stop must clear its own slot. */
	if (xchg(phase, PTMON_RELEASE) != PTMON_STOPPING)
		WRITE_ONCE(*phase, PTMON_IDLE);
}

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON
DECLARE_STATIC_KEY_FALSE(apple_gl2_ptmon_enabled);

static __always_inline bool apple_gl2_ptmon_active(void)
{
	return static_branch_unlikely(&apple_gl2_ptmon_enabled);
}

struct apple_gl2_ret apple_gl2_ptmon_call(u64 op, u64 a0, u64 a1,
					  u64 a2, u64 a3, u64 a4);
u32 apple_gl2_ptmon_mode(void);
u32 apple_gl2_ptmon_abi_version(void);
u64 apple_gl2_ptmon_features(void);
u64 apple_gl2_ptmon_hw_root_flags(void);
u64 apple_gl2_ptmon_hib_snap_max_pages(void);
bool apple_gl2_ptmon_gxf_sticky_lock(void);
bool apple_gl2_ptmon_sep_mbox_mediated(void);
u64 apple_gl2_ptmon_ftpm_nv_seq(void);
u64 apple_gl2_ptmon_sep_rev_floor(void);
u64 apple_gl2_ptmon_mon_asid(void);
u64 apple_gl2_ptmon_tcr_mutable_mask(void);
u64 apple_gl2_ptmon_tcr_set_only_mask(void);
u64 apple_gl2_ptmon_sctlr_mutable_mask(void);
u64 apple_gl2_ptmon_sctlr_clr_only_mask(void);
const struct gl2_pt_diag_view *apple_gl2_ptmon_diag_view(void);
bool apple_gl2_ptmon_has_reset_diag(void);
const struct gl2_pt_uat_scan_diag *apple_gl2_ptmon_uat_scan_diag(void);
const struct gl2_pt_uat_scan_log *apple_gl2_ptmon_uat_scan_log(void);
const struct gl2_pt_crash_record *apple_gl2_ptmon_crash_record(void);
const struct gl2_pt_dma_inv_view *apple_gl2_ptmon_dma_inv(void);
#ifdef CONFIG_ARM64_APPLE_GL2_DMA
bool apple_gl2_dma_page_is_protected(phys_addr_t pa, bool ram_only);
#else
static inline bool apple_gl2_dma_page_is_protected(phys_addr_t pa,
						   bool ram_only)
{
	return false;
}
#endif
u32 apple_gl2_ptmon_dma_inv_bad_version(void);
const struct gl2_pt_dma_leaf_view *apple_gl2_ptmon_dma_leaf(void);
void apple_gl2_ptmon_read_kstats(struct apple_gl2_ptmon_kstats *total);
void apple_gl2_ptmon_read_last_refusal(struct apple_gl2_ptmon_refusal *out);
const char *apple_gl2_ptmon_op_name(u32 slot);
const char *apple_gl2_ptmon_vec_name(u32 vector_slot);
const char *apple_gl2_ptmon_abort_name(u32 check_failed);
const char *apple_gl2_ptmon_adopt_reason_name(u32 reason);
const char *apple_gl2_ptmon_reset_st_name(u32 status_byte);
const struct apple_gl2_ptmon_trace *apple_gl2_ptmon_get_trace(void);
const char *apple_gl2_ptmon_stage_name(enum apple_gl2_ptmon_stage stage);
const char *apple_gl2_ptmon_step_name(enum apple_gl2_ptmon_step_id step);
int apple_gl2_ptmon_sample_cpu_vmsa(unsigned int cpu,
				    struct apple_gl2_ptmon_cpu_vmsa_sample *out);

struct apple_gl2_pgtable_stats {
	u64 write_entry_calls;
	u64 xchg_entry_calls;
	u64 cmpxchg_entry_calls;
	u64 write_range_calls;
	u64 write_range_entries;
	u64 clear_range_calls;
	u64 clear_range_entries;
	u64 wrprotect_range_calls;
	u64 wrprotect_range_entries;
	u64 write_batch_calls;
	u64 write_batch_entries;
	u64 write_batch_range_coalesced;
	u64 write_batch_mon_batches;
	u64 clear_batch_calls;
	u64 clear_batch_entries;
	u64 clear_batch_range_calls;
	u64 clear_batch_xchg_fallbacks;
	u64 table_alloc_calls;
	u64 table_free_calls;
	u64 approve_exec_calls;
	u64 approve_exec_pages;
	u64 revoke_exec_calls;
	u64 revoke_exec_pages;
	u64 patch_exec_calls;
	u64 patch_exec_words;
	u64 nx_skipped_patches;
	u64 unformed_rw_nx_patches;
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	u64 lin_prot_walk_ticks;
	u64 lin_prot_mon_ticks;
	u64 lin_tlbi_ticks;
	u64 lin_tlbi_calls;
	u64 table_alloc_retype_ticks;
	u64 table_free_retype_ticks;
	u64 write_batch_total_ticks;
	u64 write_batch_mon_ticks;
	u64 clear_batch_total_ticks;
	u64 clear_batch_mon_ticks;
#endif
};

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
#define __ptmon_init
#else
#define __ptmon_init	__init
#endif

int __ptmon_init apple_gl2_pgtable_full_activate(u32 kern_lvl, u32 user_lvl,
						 u64 features,
						 phys_addr_t *res_4k_pa,
						 phys_addr_t *res_64k_pa,
						 s64 *adopt_rc_out,
						 u64 *adopt_detail_out);
bool apple_gl2_pgtable_is_adopted(void);
void apple_gl2_pgtable_set_linear_prot(phys_addr_t pa, unsigned int npages,
				       bool ro, unsigned long caller);
void apple_gl2_pgtable_read_stats(struct apple_gl2_pgtable_stats *total);

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
enum apple_gl2_ptmon_we_kind {
	PTMON_WE_DIRECT = 0,
	PTMON_WE_BATCH1,
	PTMON_WE_LIN_RO,
	PTMON_WE_LIN_RW,
	PTMON_WE_NR_KINDS,
};

struct apple_gl2_ptmon_we_site {
	unsigned long ip;
	u64 calls;
	u64 ticks;
	s8 level;
	u8 kind;
};

struct apple_gl2_ptmon_we_snapshot {
	unsigned int nr;
	unsigned int cap;
	u64 total_calls;
	u64 total_ticks;
	u64 overflow_calls;
	u64 overflow_ticks;
	u64 kind_calls[PTMON_WE_NR_KINDS];
	u64 kind_ticks[PTMON_WE_NR_KINDS];
	struct apple_gl2_ptmon_we_site *sites;
};

const char *apple_gl2_ptmon_stop_stage_name(void);
const char *apple_gl2_ptmon_arm_mode_name(void);
const char *apple_gl2_ptmon_adopt_mode_name(void);
const char *apple_gl2_ptmon_on_refuse_name(void);
bool apple_gl2_ptmon_on_refuse_continue(void);
bool apple_gl2_ptmon_stop_is_adopt(void);
int apple_gl2_ptmon_max_secondaries(void);
u64 apple_gl2_ptmon_ttbr0_mismatches(void);
u64 apple_gl2_ptmon_tcr_mismatches(void);
int apple_gl2_ptmon_late_arm(void);
bool apple_gl2_ptmon_is_late_adopt_pending(void);
void apple_gl2_ptmon_late_adopt(void);
void apple_gl2_ptmon_reset_kstats(void);
void apple_gl2_pgtable_reset_stats(void);
void apple_gl2_pgtable_read_we_sites(struct apple_gl2_ptmon_we_snapshot *snap);
#else
static inline bool apple_gl2_ptmon_on_refuse_continue(void)
{
	return false;
}

static inline bool apple_gl2_ptmon_stop_is_adopt(void)
{
	return false;
}

static inline bool apple_gl2_ptmon_is_late_adopt_pending(void)
{
	return false;
}

static inline void apple_gl2_ptmon_late_adopt(void)
{
}
#endif

#ifdef CONFIG_KVM_ARM_HYP_MEDIATION
int __init apple_gl2_kvm_mon_register(void);
void __ptmon_init apple_gl2_kvm_register_guest_vbars(void);
#else
static inline int __init apple_gl2_kvm_mon_register(void)
{
	return 0;
}

static inline void __ptmon_init apple_gl2_kvm_register_guest_vbars(void)
{
}
#endif

struct spin_table_power_ops;

int apple_gl2_ptmon_set_user_perm(u64 perm);
int apple_gl2_ptmon_set_cpu_start(unsigned int cpu,
				  const struct gl2_pt_cpu_start_req *req);
void apple_gl2_ptmon_read_sleep_stats(unsigned int cpu,
				      struct apple_gl2_ptmon_sleep_stats *out);
void apple_gl2_ptmon_log_resume_summary(const struct cpumask *awake);
int apple_gl2_ptmon_set_power_ops(const struct spin_table_power_ops *ops);
int apple_gl2_ptmon_hold_parked(void);
void apple_gl2_ptmon_unhold_parked(void);
int apple_gl2_ptmon_stop_parked(void);
void apple_gl2_ptmon_release_stopped(void);
void apple_gl2_ptmon_release_cpus(const struct cpumask *cpus);
void apple_gl2_ptmon_stop_finished(void);
bool apple_gl2_ptmon_cpu_tracked_off(unsigned int cpu);
void apple_gl2_ptmon_parked_mask(struct cpumask *dst);
int apple_gl2_ptmon_power_off_cpus(const struct cpumask *cpus);
bool apple_gl2_ptmon_devmem_allowed(phys_addr_t pa);
bool apple_gl2_ptmon_user_pfn_allowed(phys_addr_t pa);
#else
struct spin_table_power_ops;

static __always_inline bool apple_gl2_ptmon_active(void)
{
	return false;
}

static inline u64 apple_gl2_ptmon_ftpm_nv_seq(void)
{
	return 0;
}

static inline u64 apple_gl2_ptmon_sep_rev_floor(void)
{
	return 0;
}

static inline int apple_gl2_ptmon_set_user_perm(u64 perm)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_ptmon_set_cpu_start(unsigned int cpu,
						const struct gl2_pt_cpu_start_req *req)
{
	return -EOPNOTSUPP;
}

static inline void apple_gl2_ptmon_read_sleep_stats(unsigned int cpu,
						    struct apple_gl2_ptmon_sleep_stats *out)
{
	if (out)
		*out = (struct apple_gl2_ptmon_sleep_stats){};
}

static inline void apple_gl2_ptmon_log_resume_summary(const struct cpumask *awake)
{
}

static inline int apple_gl2_ptmon_set_power_ops(const struct spin_table_power_ops *ops)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_ptmon_hold_parked(void)
{
	return -EOPNOTSUPP;
}

static inline void apple_gl2_ptmon_unhold_parked(void)
{
}

static inline int apple_gl2_ptmon_stop_parked(void)
{
	return -EOPNOTSUPP;
}

static inline void apple_gl2_ptmon_release_stopped(void)
{
}

static inline void apple_gl2_ptmon_release_cpus(const struct cpumask *cpus)
{
}

static inline void apple_gl2_ptmon_stop_finished(void)
{
}

static inline bool apple_gl2_ptmon_cpu_tracked_off(unsigned int cpu)
{
	return false;
}

static inline void apple_gl2_ptmon_parked_mask(struct cpumask *dst)
{
	cpumask_clear(dst);
}

static inline int apple_gl2_ptmon_power_off_cpus(const struct cpumask *cpus)
{
	return -EOPNOTSUPP;
}
#endif /* CONFIG_ARM64_APPLE_GL2_PTMON */

#endif /* !__ASSEMBLER__ */
#endif /* __ASM_APPLE_GL2_PTMON_H */
