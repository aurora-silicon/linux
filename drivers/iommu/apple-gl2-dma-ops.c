// SPDX-License-Identifier: GPL-2.0-only
/*
 * Neutral static-key dispatch layer for Apple DART and SART DMA mediation.
 *
 * When no backend is registered (the default, or when the firmware monitor
 * is absent or running in register-only mode), both static keys remain
 * disabled and callers execute direct page-table and MMIO accesses inline.
 */

#include <linux/apple_gl2_dma.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>

DEFINE_STATIC_KEY_FALSE(apple_gl2_dma_dart_enabled);
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_enabled);

DEFINE_STATIC_KEY_FALSE(apple_gl2_dma_sart_enabled);
EXPORT_SYMBOL_GPL(apple_gl2_dma_sart_enabled);

DEFINE_STATIC_KEY_FALSE(apple_gl2_dma_nvmmu_enabled);
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_enabled);

DEFINE_STATIC_KEY_FALSE(apple_gl2_dma_uat_enabled);
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_enabled);

static DEFINE_MUTEX(apple_gl2_dma_ops_lock);
static const struct apple_gl2_dma_ops *apple_gl2_dma_active_ops;
static u32 apple_gl2_dma_active_mask;
static u32 apple_gl2_dma_req_mask;

void apple_gl2_dma_mark_required_mask(u32 subsys_mask)
{
	u32 cur;

	mutex_lock(&apple_gl2_dma_ops_lock);
	cur = apple_gl2_dma_req_mask | subsys_mask;
	WRITE_ONCE(apple_gl2_dma_req_mask, cur);
	mutex_unlock(&apple_gl2_dma_ops_lock);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_mark_required_mask);

void apple_gl2_dma_mark_required(bool dart, bool sart)
{
	u32 mask = (dart ? APPLE_GL2_DMA_SUBSYS_DART : 0U) |
		   (sart ? APPLE_GL2_DMA_SUBSYS_SART : 0U);

	if (mask)
		apple_gl2_dma_mark_required_mask(mask);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_mark_required);

bool apple_gl2_dma_dart_required(void)
{
	return (READ_ONCE(apple_gl2_dma_req_mask) & APPLE_GL2_DMA_SUBSYS_DART) != 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_required);

bool apple_gl2_dma_sart_required(void)
{
	return (READ_ONCE(apple_gl2_dma_req_mask) & APPLE_GL2_DMA_SUBSYS_SART) != 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_sart_required);

bool apple_gl2_dma_nvmmu_required(void)
{
	return (READ_ONCE(apple_gl2_dma_req_mask) & APPLE_GL2_DMA_SUBSYS_NVMMU) != 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_required);

bool apple_gl2_dma_uat_required(void)
{
	return (READ_ONCE(apple_gl2_dma_req_mask) & APPLE_GL2_DMA_SUBSYS_GPU_UAT) != 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_required);

int apple_gl2_dma_ops_register_mask(const struct apple_gl2_dma_ops *ops,
				    u32 subsys_mask)
{
	bool enable_dart = (subsys_mask & APPLE_GL2_DMA_SUBSYS_DART) != 0;
	bool enable_sart = (subsys_mask & APPLE_GL2_DMA_SUBSYS_SART) != 0;
	bool enable_nvmmu = (subsys_mask & APPLE_GL2_DMA_SUBSYS_NVMMU) != 0;
	bool enable_uat = (subsys_mask & APPLE_GL2_DMA_SUBSYS_GPU_UAT) != 0;
	int ret = 0;

	if (!ops || !subsys_mask ||
	    (subsys_mask & ~(APPLE_GL2_DMA_SUBSYS_DART |
			     APPLE_GL2_DMA_SUBSYS_SART |
			     APPLE_GL2_DMA_SUBSYS_NVMMU |
			     APPLE_GL2_DMA_SUBSYS_GPU_UAT)) != 0)
		return -EINVAL;
	if (enable_dart &&
	    (!ops->dart_retype_pt || !ops->dart_untype_pt ||
	     !ops->dart_write_entry || !ops->dart_cmpxchg_entry ||
	     !ops->dart_write_range || !ops->dart_register_mmio ||
	     !ops->dart_write_mmio32 || !ops->dma_check_pa))
		return -EINVAL;
	if (enable_sart &&
	    (!ops->sart_register_mmio || !ops->sart_write_mmio32 ||
	     !ops->dma_check_pa))
		return -EINVAL;
	if (enable_nvmmu &&
	    (!ops->nvmmu_retype_page || !ops->nvmmu_untype_page ||
	     !ops->nvmmu_register_mmio || !ops->nvmmu_config_queue ||
	     !ops->nvmmu_set_tcb || !ops->nvmmu_inval_tcb ||
	     !ops->nvmmu_reset_ctrl))
		return -EINVAL;
	if (enable_uat &&
	    (!ops->uat_register || !ops->uat_retype_pt || !ops->uat_untype_pt ||
	     !ops->uat_set_ttb || !ops->uat_write_entry ||
	     !ops->uat_write_range || !ops->uat_tlbi))
		return -EINVAL;

	mutex_lock(&apple_gl2_dma_ops_lock);
	if (apple_gl2_dma_active_ops) {
		ret = -EBUSY;
		goto out;
	}

	WRITE_ONCE(apple_gl2_dma_active_ops, ops);
	apple_gl2_dma_active_mask = subsys_mask;
	if (enable_dart)
		static_branch_enable(&apple_gl2_dma_dart_enabled);
	if (enable_sart)
		static_branch_enable(&apple_gl2_dma_sart_enabled);
	if (enable_nvmmu)
		static_branch_enable(&apple_gl2_dma_nvmmu_enabled);
	if (enable_uat)
		static_branch_enable(&apple_gl2_dma_uat_enabled);
out:
	mutex_unlock(&apple_gl2_dma_ops_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_ops_register_mask);

int apple_gl2_dma_ops_register(const struct apple_gl2_dma_ops *ops,
			       bool enable_dart, bool enable_sart)
{
	u32 mask = (enable_dart ? APPLE_GL2_DMA_SUBSYS_DART : 0U) |
		   (enable_sart ? APPLE_GL2_DMA_SUBSYS_SART : 0U);

	return apple_gl2_dma_ops_register_mask(ops, mask);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_ops_register);

void apple_gl2_dma_ops_unregister(const struct apple_gl2_dma_ops *ops)
{
	mutex_lock(&apple_gl2_dma_ops_lock);
	if (!ops || apple_gl2_dma_active_ops != ops) {
		mutex_unlock(&apple_gl2_dma_ops_lock);
		return;
	}
	if (apple_gl2_dma_active_mask & APPLE_GL2_DMA_SUBSYS_DART)
		static_branch_disable(&apple_gl2_dma_dart_enabled);
	if (apple_gl2_dma_active_mask & APPLE_GL2_DMA_SUBSYS_SART)
		static_branch_disable(&apple_gl2_dma_sart_enabled);
	if (apple_gl2_dma_active_mask & APPLE_GL2_DMA_SUBSYS_NVMMU)
		static_branch_disable(&apple_gl2_dma_nvmmu_enabled);
	if (apple_gl2_dma_active_mask & APPLE_GL2_DMA_SUBSYS_GPU_UAT)
		static_branch_disable(&apple_gl2_dma_uat_enabled);
	apple_gl2_dma_active_mask = 0;
	WRITE_ONCE(apple_gl2_dma_active_ops, NULL);
	mutex_unlock(&apple_gl2_dma_ops_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_ops_unregister);

int apple_gl2_dma_dart_retype_pt(phys_addr_t pa, u32 level, bool is_root,
				 bool is_dart2)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!ops || !ops->dart_retype_pt)
		return -EOPNOTSUPP;
	return ops->dart_retype_pt(pa, level, is_root, is_dart2);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_retype_pt);

int apple_gl2_dma_dart_untype_pt(phys_addr_t pa)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!ops || !ops->dart_untype_pt)
		return -EOPNOTSUPP;
	return ops->dart_untype_pt(pa);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_untype_pt);

int apple_gl2_dma_dart_write_entry(phys_addr_t table_pa, u32 index, u64 pte,
				   u32 level, bool allow_mmio)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!ops || !ops->dart_write_entry)
		return -EOPNOTSUPP;
	return ops->dart_write_entry(table_pa, index, pte, level, allow_mmio);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_write_entry);

int apple_gl2_dma_dart_cmpxchg_entry(phys_addr_t table_pa, u32 index,
				     u64 expected_old, u64 new_pte,
				     u32 level, bool allow_mmio,
				     u64 *actual_old_out)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!ops || !ops->dart_cmpxchg_entry)
		return -EOPNOTSUPP;
	return ops->dart_cmpxchg_entry(table_pa, index, expected_old, new_pte,
				       level, allow_mmio, actual_old_out);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_cmpxchg_entry);

int apple_gl2_dma_dart_write_range(phys_addr_t table_pa, u32 start_idx,
				   u32 count, u64 first_pte, u64 pa_step,
				   bool clear, bool allow_mmio,
				   u64 *fail_idx_out)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!ops || !ops->dart_write_range)
		return -EOPNOTSUPP;
	return ops->dart_write_range(table_pa, start_idx, count, first_pte,
				     pa_step, clear, allow_mmio, fail_idx_out);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_write_range);

int apple_gl2_dma_dart_register_mmio(phys_addr_t pa_base, size_t size,
				     u32 flags)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_dart_active() || !ops || !ops->dart_register_mmio)
		return apple_gl2_dma_dart_required() ? -ENODEV : 0;
	return ops->dart_register_mmio(pa_base, size, flags);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_register_mmio);

int apple_gl2_dma_dart_write_mmio32(void __iomem *addr, u32 val)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_dart_active() || !ops || !ops->dart_write_mmio32)
		return -EOPNOTSUPP;
	return ops->dart_write_mmio32(addr, val);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_write_mmio32);

int apple_gl2_dma_sart_register_mmio(phys_addr_t pa_base, size_t size,
				     u32 version_flag)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_sart_active() || !ops || !ops->sart_register_mmio)
		return apple_gl2_dma_sart_required() ? -ENODEV : 0;
	return ops->sart_register_mmio(pa_base, size, version_flag);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_sart_register_mmio);

int apple_gl2_dma_sart_write_mmio32(void __iomem *addr, u32 val)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_sart_active() || !ops || !ops->sart_write_mmio32)
		return -EOPNOTSUPP;
	return ops->sart_write_mmio32(addr, val);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_sart_write_mmio32);

int apple_gl2_dma_check_pa(phys_addr_t pa, size_t size)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if ((!apple_gl2_dma_dart_active() && !apple_gl2_dma_sart_active() &&
	     !apple_gl2_dma_nvmmu_active()) ||
	    !ops || !ops->dma_check_pa)
		return 0;
	return ops->dma_check_pa(pa, size);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_check_pa);

u32 apple_gl2_dma_dart_tlbi_cap(void)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);
	u32 cap;

	if (!apple_gl2_dma_dart_active() || !ops || !ops->dart_get_tlbi_cap)
		return APPLE_GL2_DART_MAX_RANGE;
	cap = ops->dart_get_tlbi_cap();
	return cap ? min_t(u32, cap, APPLE_GL2_DART_MAX_RANGE) :
		     APPLE_GL2_DART_MAX_RANGE;
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_tlbi_cap);

bool apple_gl2_dma_mmio_is_mediated(phys_addr_t pa, size_t size)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if ((!apple_gl2_dma_dart_active() && !apple_gl2_dma_sart_active() &&
	     !apple_gl2_dma_nvmmu_active()) ||
	    !ops || !ops->mmio_is_mediated)
		return false;
	return ops->mmio_is_mediated(pa, size);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_mmio_is_mediated);

int apple_gl2_dma_nvmmu_retype_page(phys_addr_t pa, bool is_prp)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_nvmmu_active() || !ops || !ops->nvmmu_retype_page)
		return -EOPNOTSUPP;
	return ops->nvmmu_retype_page(pa, is_prp);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_retype_page);

int apple_gl2_dma_nvmmu_untype_page(phys_addr_t pa)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_nvmmu_active() || !ops || !ops->nvmmu_untype_page)
		return -EOPNOTSUPP;
	return ops->nvmmu_untype_page(pa);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_untype_page);

int apple_gl2_dma_nvmmu_register_mmio(phys_addr_t pa_base, size_t size,
				      u32 flags, phys_addr_t ctrl_status_pa)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_nvmmu_active() || !ops || !ops->nvmmu_register_mmio)
		return 0;
	return ops->nvmmu_register_mmio(pa_base, size, flags, ctrl_status_pa);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_register_mmio);

int apple_gl2_dma_nvmmu_config_queue(phys_addr_t pa_base, u32 qid, u32 num_tcbs,
				     phys_addr_t tcb_pa, u32 flags)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_nvmmu_active() || !ops || !ops->nvmmu_config_queue)
		return -EOPNOTSUPP;
	return ops->nvmmu_config_queue(pa_base, qid, num_tcbs, tcb_pa, flags);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_config_queue);

int apple_gl2_dma_nvmmu_set_tcb(phys_addr_t pa_base, u32 qid, u32 tag, u32 nprps,
				const void *tcb_req_128b,
				phys_addr_t shadow_prp_pa)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_nvmmu_active() || !ops || !ops->nvmmu_set_tcb)
		return -EOPNOTSUPP;
	return ops->nvmmu_set_tcb(pa_base, qid, tag, nprps, tcb_req_128b,
				  shadow_prp_pa);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_set_tcb);

int apple_gl2_dma_nvmmu_inval_tcb(phys_addr_t pa_base, u32 qid, u32 tag,
				  u32 *stat_out)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_nvmmu_active() || !ops || !ops->nvmmu_inval_tcb)
		return -EOPNOTSUPP;
	return ops->nvmmu_inval_tcb(pa_base, qid, tag, stat_out);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_inval_tcb);

int apple_gl2_dma_nvmmu_reset_ctrl(phys_addr_t pa_base, bool force_stopped)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_nvmmu_active() || !ops || !ops->nvmmu_reset_ctrl)
		return -EOPNOTSUPP;
	return ops->nvmmu_reset_ctrl(pa_base, force_stopped);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_nvmmu_reset_ctrl);

int apple_gl2_dma_uat_register(phys_addr_t pa_base, size_t size, u32 role,
			       u32 flags)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_uat_active() || !ops || !ops->uat_register)
		return 0;
	return ops->uat_register(pa_base, size, role, flags);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_register);

int apple_gl2_dma_uat_retype_pt(phys_addr_t pa, u32 level, bool is_root,
				bool clean_poc)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_uat_active() || !ops || !ops->uat_retype_pt)
		return -EOPNOTSUPP;
	return ops->uat_retype_pt(pa, level, is_root, clean_poc);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_retype_pt);

int apple_gl2_dma_uat_untype_pt(phys_addr_t pa)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_uat_active() || !ops || !ops->uat_untype_pt)
		return -EOPNOTSUPP;
	return ops->uat_untype_pt(pa);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_untype_pt);

int apple_gl2_dma_uat_set_ttb(phys_addr_t ttbat_pa, u32 slot, u64 ttb0,
			      u64 ttb1, bool clean_poc)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_uat_active() || !ops || !ops->uat_set_ttb)
		return -EOPNOTSUPP;
	return ops->uat_set_ttb(ttbat_pa, slot, ttb0, ttb1, clean_poc);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_set_ttb);

int apple_gl2_dma_uat_write_entry(phys_addr_t table_pa, u32 index, u64 pte,
				  u32 level, bool allow_mmio, bool clean_poc)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_uat_active() || !ops || !ops->uat_write_entry)
		return -EOPNOTSUPP;
	return ops->uat_write_entry(table_pa, index, pte, level, allow_mmio,
				    clean_poc);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_write_entry);

int apple_gl2_dma_uat_write_range(phys_addr_t table_pa, u32 start, u32 count,
				  u32 mode, u64 arg2, u64 arg3, bool allow_mmio,
				  bool clean_poc)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_uat_active() || !ops || !ops->uat_write_range)
		return -EOPNOTSUPP;
	return ops->uat_write_range(table_pa, start, count, mode, arg2, arg3,
				    allow_mmio, clean_poc);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_write_range);

int apple_gl2_dma_uat_tlbi(u32 op, u64 arg1)
{
	const struct apple_gl2_dma_ops *ops = READ_ONCE(apple_gl2_dma_active_ops);

	if (!apple_gl2_dma_uat_active() || !ops || !ops->uat_tlbi)
		return -EOPNOTSUPP;
	return ops->uat_tlbi(op, arg1);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_uat_tlbi);
