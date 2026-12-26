/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_APPLE_GL2_DMA_H
#define __LINUX_APPLE_GL2_DMA_H

#include <linux/errno.h>
#include <linux/io.h>
#include <linux/jump_label.h>
#include <linux/types.h>

/* DART MMIO layout and PTE format flags for apple_gl2_dma_dart_register_mmio() */
#define APPLE_GL2_DART_MMIO_F_T8110	BIT(0) /* T8110 MMIO layout (else T8020/T6000) */
#define APPLE_GL2_DART_MMIO_F_DART2_FMT	BIT(1) /* DART2 PTE format (T6000 & T8110) */
#define APPLE_GL2_DART_MMIO_F_T8020_USB4 BIT(2) /* 64-stream T8020 USB4 MMIO layout */

/* SART revision flags passed to apple_gl2_dma_sart_register_mmio() */
#define APPLE_GL2_SART_VER_V0		0U
#define APPLE_GL2_SART_VER_V2		BIT(0)
#define APPLE_GL2_SART_VER_V3		BIT(1)
#define APPLE_GL2_SART_VER_V4		BIT(2)

/* Maximum entries per mediated DART leaf range update */
#define APPLE_GL2_DART_MAX_RANGE	512U

/* ANS2 NVMMU mediation flags & subsystem bitmask */
#define APPLE_GL2_NVMMU_MMIO_F_SECURE_LSQ	BIT(0)
#define APPLE_GL2_NVMMU_MMIO_F_WRITEQ_32	BIT(1)
#define APPLE_GL2_NVMMU_CFG_F_ENABLE_LSQ	BIT(0)
#define APPLE_GL2_NVMMU_CFG_F_LSQ_ONLY		BIT(1)
#define APPLE_GL2_NVMMU_Q_ASQ			0U
#define APPLE_GL2_NVMMU_Q_IOSQ			1U

#define APPLE_GL2_DMA_SUBSYS_DART		BIT(0)
#define APPLE_GL2_DMA_SUBSYS_SART		BIT(1)
#define APPLE_GL2_DMA_SUBSYS_NVMMU		BIT(2)
#define APPLE_GL2_DMA_SUBSYS_GPU_UAT		BIT(3)

/* GPU UAT mediation roles, range modes, and TLBI operations */
#define APPLE_GL2_UAT_ROLE_TTBAT		0U
#define APPLE_GL2_UAT_ROLE_FW_ROOT		1U
#define APPLE_GL2_UAT_ROLE_RES_TABLE		2U
#define APPLE_GL2_UAT_REG_F_CLEAN_POC		BIT(0)
#define APPLE_GL2_UAT_REG_OAS_SHIFT		8U
#define APPLE_GL2_UAT_REG_SEC_ROOT_SHIFT	16U
#define APPLE_GL2_UAT_RANGE_SET			0U
#define APPLE_GL2_UAT_RANGE_CLEAR		1U
#define APPLE_GL2_UAT_RANGE_REPROT		2U
#define APPLE_GL2_UAT_TLBI_ALL			0U
#define APPLE_GL2_UAT_TLBI_ASID			1U
#define APPLE_GL2_UAT_TLBI_INVAL_RESERVED	2U

/*
 * Neutral DMA mediation backend callbacks (registered at boot by the
 * architecture monitor backend, or temporarily by KUnit tests).
 */
struct apple_gl2_dma_ops {
	int (*dart_retype_pt)(phys_addr_t pa, u32 level, bool is_root, bool is_dart2);
	int (*dart_untype_pt)(phys_addr_t pa);
	int (*dart_write_entry)(phys_addr_t table_pa, u32 index, u64 pte,
				u32 level, bool allow_mmio);
	int (*dart_cmpxchg_entry)(phys_addr_t table_pa, u32 index,
				  u64 expected_old, u64 new_pte,
				  u32 level, bool allow_mmio,
				  u64 *actual_old_out);
	int (*dart_write_range)(phys_addr_t table_pa, u32 start_idx, u32 count,
				u64 first_pte, u64 pa_step, bool clear,
				bool allow_mmio, u64 *fail_idx_out);
	int (*dart_register_mmio)(phys_addr_t pa_base, size_t size, u32 flags);
	int (*dart_write_mmio32)(void __iomem *addr, u32 val);
	int (*sart_register_mmio)(phys_addr_t pa_base, size_t size, u32 version_flag);
	int (*sart_write_mmio32)(void __iomem *addr, u32 val);
	int (*dma_check_pa)(phys_addr_t pa, size_t size);
	u32 (*dart_get_tlbi_cap)(void);
	bool (*mmio_is_mediated)(phys_addr_t pa, size_t size);
	int (*nvmmu_retype_page)(phys_addr_t pa, bool is_prp);
	int (*nvmmu_untype_page)(phys_addr_t pa);
	int (*nvmmu_register_mmio)(phys_addr_t pa_base, size_t size, u32 flags,
				   phys_addr_t ctrl_status_pa);
	int (*nvmmu_config_queue)(phys_addr_t pa_base, u32 qid, u32 num_tcbs,
				  phys_addr_t tcb_pa, u32 flags);
	int (*nvmmu_set_tcb)(phys_addr_t pa_base, u32 qid, u32 tag, u32 nprps,
			     const void *tcb_req_128b, phys_addr_t shadow_prp_pa);
	int (*nvmmu_inval_tcb)(phys_addr_t pa_base, u32 qid, u32 tag,
			       u32 *stat_out);
	int (*nvmmu_reset_ctrl)(phys_addr_t pa_base, bool force_stopped);
	int (*uat_register)(phys_addr_t pa_base, size_t size, u32 role,
			    u32 flags);
	int (*uat_retype_pt)(phys_addr_t pa, u32 level, bool is_root,
			     bool clean_poc);
	int (*uat_untype_pt)(phys_addr_t pa);
	int (*uat_set_ttb)(phys_addr_t ttbat_pa, u32 slot, u64 ttb0, u64 ttb1,
			   bool clean_poc);
	int (*uat_write_entry)(phys_addr_t table_pa, u32 index, u64 pte,
			       u32 level, bool allow_mmio, bool clean_poc);
	int (*uat_write_range)(phys_addr_t table_pa, u32 start, u32 count,
			       u32 mode, u64 arg2, u64 arg3, bool allow_mmio,
			       bool clean_poc);
	int (*uat_tlbi)(u32 op, u64 arg1);
};

#ifdef CONFIG_APPLE_GL2_DMA_MEDIATION

DECLARE_STATIC_KEY_FALSE(apple_gl2_dma_dart_enabled);
DECLARE_STATIC_KEY_FALSE(apple_gl2_dma_sart_enabled);
DECLARE_STATIC_KEY_FALSE(apple_gl2_dma_nvmmu_enabled);
DECLARE_STATIC_KEY_FALSE(apple_gl2_dma_uat_enabled);

static __always_inline bool apple_gl2_dma_dart_active(void)
{
	return static_branch_unlikely(&apple_gl2_dma_dart_enabled);
}

static __always_inline bool apple_gl2_dma_sart_active(void)
{
	return static_branch_unlikely(&apple_gl2_dma_sart_enabled);
}

static __always_inline bool apple_gl2_dma_nvmmu_active(void)
{
	return static_branch_unlikely(&apple_gl2_dma_nvmmu_enabled);
}

static __always_inline bool apple_gl2_dma_uat_active(void)
{
	return static_branch_unlikely(&apple_gl2_dma_uat_enabled);
}

void apple_gl2_dma_mark_required_mask(u32 subsys_mask);
void apple_gl2_dma_mark_required(bool dart, bool sart);
bool apple_gl2_dma_dart_required(void);
bool apple_gl2_dma_sart_required(void);
bool apple_gl2_dma_nvmmu_required(void);
bool apple_gl2_dma_uat_required(void);

int apple_gl2_dma_ops_register_mask(const struct apple_gl2_dma_ops *ops,
				    u32 subsys_mask);
int apple_gl2_dma_ops_register(const struct apple_gl2_dma_ops *ops,
			       bool enable_dart, bool enable_sart);
void apple_gl2_dma_ops_unregister(const struct apple_gl2_dma_ops *ops);

int apple_gl2_dma_dart_retype_pt(phys_addr_t pa, u32 level, bool is_root,
				 bool is_dart2);
int apple_gl2_dma_dart_untype_pt(phys_addr_t pa);
int apple_gl2_dma_dart_write_entry(phys_addr_t table_pa, u32 index, u64 pte,
				   u32 level, bool allow_mmio);
int apple_gl2_dma_dart_cmpxchg_entry(phys_addr_t table_pa, u32 index,
				     u64 expected_old, u64 new_pte,
				     u32 level, bool allow_mmio,
				     u64 *actual_old_out);
int apple_gl2_dma_dart_write_range(phys_addr_t table_pa, u32 start_idx,
				   u32 count, u64 first_pte, u64 pa_step,
				   bool clear, bool allow_mmio,
				   u64 *fail_idx_out);
int apple_gl2_dma_dart_register_mmio(phys_addr_t pa_base, size_t size,
				     u32 flags);
int apple_gl2_dma_dart_write_mmio32(void __iomem *addr, u32 val);
int apple_gl2_dma_sart_register_mmio(phys_addr_t pa_base, size_t size,
				     u32 version_flag);
int apple_gl2_dma_sart_write_mmio32(void __iomem *addr, u32 val);
int apple_gl2_dma_check_pa(phys_addr_t pa, size_t size);
u32 apple_gl2_dma_dart_tlbi_cap(void);
bool apple_gl2_dma_mmio_is_mediated(phys_addr_t pa, size_t size);
int apple_gl2_dma_nvmmu_retype_page(phys_addr_t pa, bool is_prp);
int apple_gl2_dma_nvmmu_untype_page(phys_addr_t pa);
int apple_gl2_dma_nvmmu_register_mmio(phys_addr_t pa_base, size_t size,
				      u32 flags, phys_addr_t ctrl_status_pa);
int apple_gl2_dma_nvmmu_config_queue(phys_addr_t pa_base, u32 qid, u32 num_tcbs,
				     phys_addr_t tcb_pa, u32 flags);
int apple_gl2_dma_nvmmu_set_tcb(phys_addr_t pa_base, u32 qid, u32 tag, u32 nprps,
				const void *tcb_req_128b,
				phys_addr_t shadow_prp_pa);
int apple_gl2_dma_nvmmu_inval_tcb(phys_addr_t pa_base, u32 qid, u32 tag,
				  u32 *stat_out);
int apple_gl2_dma_nvmmu_reset_ctrl(phys_addr_t pa_base, bool force_stopped);
int apple_gl2_dma_uat_register(phys_addr_t pa_base, size_t size, u32 role,
			       u32 flags);
int apple_gl2_dma_uat_retype_pt(phys_addr_t pa, u32 level, bool is_root,
				bool clean_poc);
int apple_gl2_dma_uat_untype_pt(phys_addr_t pa);
int apple_gl2_dma_uat_set_ttb(phys_addr_t ttbat_pa, u32 slot, u64 ttb0,
			      u64 ttb1, bool clean_poc);
/* Returns 0 (no TLBI pin queued), 1 (TLBI pin queued), or negative errno. */
int apple_gl2_dma_uat_write_entry(phys_addr_t table_pa, u32 index, u64 pte,
				  u32 level, bool allow_mmio, bool clean_poc);
int apple_gl2_dma_uat_write_range(phys_addr_t table_pa, u32 start, u32 count,
				  u32 mode, u64 arg2, u64 arg3, bool allow_mmio,
				  bool clean_poc);
int apple_gl2_dma_uat_tlbi(u32 op, u64 arg1);

static __always_inline int apple_gl2_dma_dart_writel(u32 val, void __iomem *addr)
{
	if (apple_gl2_dma_dart_active()) {
		__iowmb();
		return apple_gl2_dma_dart_write_mmio32(addr, val);
	}
	writel(val, addr);
	return 0;
}

static __always_inline int apple_gl2_dma_sart_writel(u32 val, void __iomem *addr)
{
	if (apple_gl2_dma_sart_active()) {
		__iowmb();
		return apple_gl2_dma_sart_write_mmio32(addr, val);
	}
	writel(val, addr);
	return 0;
}

#else /* !CONFIG_APPLE_GL2_DMA_MEDIATION */

static __always_inline bool apple_gl2_dma_dart_active(void)
{
	return false;
}

static __always_inline bool apple_gl2_dma_sart_active(void)
{
	return false;
}

static __always_inline bool apple_gl2_dma_nvmmu_active(void)
{
	return false;
}

static __always_inline bool apple_gl2_dma_uat_active(void)
{
	return false;
}

static inline void apple_gl2_dma_mark_required_mask(u32 subsys_mask)
{
}

static inline void apple_gl2_dma_mark_required(bool dart, bool sart)
{
}

static inline bool apple_gl2_dma_dart_required(void)
{
	return false;
}

static inline bool apple_gl2_dma_sart_required(void)
{
	return false;
}

static inline bool apple_gl2_dma_nvmmu_required(void)
{
	return false;
}

static inline bool apple_gl2_dma_uat_required(void)
{
	return false;
}

static inline int apple_gl2_dma_dart_retype_pt(phys_addr_t pa, u32 level,
					       bool is_root, bool is_dart2)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_dart_untype_pt(phys_addr_t pa)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_dart_write_entry(phys_addr_t table_pa, u32 index,
						 u64 pte, u32 level,
						 bool allow_mmio)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_dart_cmpxchg_entry(phys_addr_t table_pa,
						   u32 index, u64 expected_old,
						   u64 new_pte, u32 level,
						   bool allow_mmio,
						   u64 *actual_old_out)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_dart_write_range(phys_addr_t table_pa,
						 u32 start_idx, u32 count,
						 u64 first_pte, u64 pa_step,
						 bool clear, bool allow_mmio,
						 u64 *fail_idx_out)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_dart_register_mmio(phys_addr_t pa_base,
						   size_t size, u32 flags)
{
	return 0;
}

static inline int apple_gl2_dma_dart_write_mmio32(void __iomem *addr, u32 val)
{
	writel(val, addr);
	return 0;
}

static inline int apple_gl2_dma_sart_register_mmio(phys_addr_t pa_base,
						   size_t size, u32 version_flag)
{
	return 0;
}

static inline int apple_gl2_dma_sart_write_mmio32(void __iomem *addr, u32 val)
{
	writel(val, addr);
	return 0;
}

static inline int apple_gl2_dma_check_pa(phys_addr_t pa, size_t size)
{
	return 0;
}

static inline u32 apple_gl2_dma_dart_tlbi_cap(void)
{
	return APPLE_GL2_DART_MAX_RANGE;
}

static inline bool apple_gl2_dma_mmio_is_mediated(phys_addr_t pa, size_t size)
{
	return false;
}

static inline int apple_gl2_dma_nvmmu_retype_page(phys_addr_t pa, bool is_prp)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_nvmmu_untype_page(phys_addr_t pa)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_nvmmu_register_mmio(phys_addr_t pa_base,
						    size_t size, u32 flags,
						    phys_addr_t ctrl_status_pa)
{
	return 0;
}

static inline int apple_gl2_dma_nvmmu_config_queue(phys_addr_t pa_base, u32 qid,
						   u32 num_tcbs,
						   phys_addr_t tcb_pa,
						   u32 flags)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_nvmmu_set_tcb(phys_addr_t pa_base, u32 qid,
					      u32 tag, u32 nprps,
					      const void *tcb_req_128b,
					      phys_addr_t shadow_prp_pa)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_nvmmu_inval_tcb(phys_addr_t pa_base, u32 qid,
						u32 tag, u32 *stat_out)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_nvmmu_reset_ctrl(phys_addr_t pa_base,
						 bool force_stopped)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_uat_register(phys_addr_t pa_base, size_t size,
					     u32 role, u32 flags)
{
	return 0;
}

static inline int apple_gl2_dma_uat_retype_pt(phys_addr_t pa, u32 level,
					      bool is_root, bool clean_poc)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_uat_untype_pt(phys_addr_t pa)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_uat_set_ttb(phys_addr_t ttbat_pa, u32 slot,
					    u64 ttb0, u64 ttb1, bool clean_poc)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_uat_write_entry(phys_addr_t table_pa, u32 index,
						u64 pte, u32 level,
						bool allow_mmio, bool clean_poc)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_uat_write_range(phys_addr_t table_pa, u32 start,
						u32 count, u32 mode, u64 arg2,
						u64 arg3, bool allow_mmio,
						bool clean_poc)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_dma_uat_tlbi(u32 op, u64 arg1)
{
	return -EOPNOTSUPP;
}

static __always_inline int apple_gl2_dma_dart_writel(u32 val, void __iomem *addr)
{
	writel(val, addr);
	return 0;
}

static __always_inline int apple_gl2_dma_sart_writel(u32 val, void __iomem *addr)
{
	writel(val, addr);
	return 0;
}

#endif /* CONFIG_APPLE_GL2_DMA_MEDIATION */

#ifdef CONFIG_ARM64_APPLE_GL2_DMA
bool apple_gl2_dma_is_sep_mbox(phys_addr_t pa, resource_size_t size);
int apple_gl2_sep_mbox_send(phys_addr_t reg_pa, u64 msg0, u64 msg1);
int apple_gl2_sep_mbox_read_ctrl(phys_addr_t reg_pa, u32 *val_out);
bool apple_gl2_sep_mbox_recv(phys_addr_t recv0_pa, u64 *msg0_out, u32 *msg1_out);
#else
static inline bool apple_gl2_dma_is_sep_mbox(phys_addr_t pa,
					     resource_size_t size)
{
	return false;
}

static inline int apple_gl2_sep_mbox_send(phys_addr_t reg_pa, u64 msg0,
					  u64 msg1)
{
	return -EOPNOTSUPP;
}

static inline int apple_gl2_sep_mbox_read_ctrl(phys_addr_t reg_pa, u32 *val_out)
{
	return -EOPNOTSUPP;
}

static inline bool apple_gl2_sep_mbox_recv(phys_addr_t recv0_pa, u64 *msg0_out,
					   u32 *msg1_out)
{
	return false;
}
#endif

#endif /* __LINUX_APPLE_GL2_DMA_H */
