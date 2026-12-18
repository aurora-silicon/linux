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
};

#ifdef CONFIG_APPLE_GL2_DMA_MEDIATION

DECLARE_STATIC_KEY_FALSE(apple_gl2_dma_dart_enabled);
DECLARE_STATIC_KEY_FALSE(apple_gl2_dma_sart_enabled);

static __always_inline bool apple_gl2_dma_dart_active(void)
{
	return static_branch_unlikely(&apple_gl2_dma_dart_enabled);
}

static __always_inline bool apple_gl2_dma_sart_active(void)
{
	return static_branch_unlikely(&apple_gl2_dma_sart_enabled);
}

void apple_gl2_dma_mark_required(bool dart, bool sart);
bool apple_gl2_dma_dart_required(void);
bool apple_gl2_dma_sart_required(void);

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

#endif /* __LINUX_APPLE_GL2_DMA_H */
