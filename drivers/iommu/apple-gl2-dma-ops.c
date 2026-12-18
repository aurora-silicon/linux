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

static DEFINE_MUTEX(apple_gl2_dma_ops_lock);
static const struct apple_gl2_dma_ops *apple_gl2_dma_active_ops;
static bool apple_gl2_dma_dart_reg;
static bool apple_gl2_dma_sart_reg;
static bool apple_gl2_dma_dart_req;
static bool apple_gl2_dma_sart_req;

void apple_gl2_dma_mark_required(bool dart, bool sart)
{
	if (dart)
		WRITE_ONCE(apple_gl2_dma_dart_req, true);
	if (sart)
		WRITE_ONCE(apple_gl2_dma_sart_req, true);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_mark_required);

bool apple_gl2_dma_dart_required(void)
{
	return READ_ONCE(apple_gl2_dma_dart_req);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_dart_required);

bool apple_gl2_dma_sart_required(void)
{
	return READ_ONCE(apple_gl2_dma_sart_req);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_sart_required);

int apple_gl2_dma_ops_register(const struct apple_gl2_dma_ops *ops,
			       bool enable_dart, bool enable_sart)
{
	int ret = 0;

	if (!ops || (!enable_dart && !enable_sart))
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

	mutex_lock(&apple_gl2_dma_ops_lock);
	if (apple_gl2_dma_active_ops) {
		ret = -EBUSY;
		goto out;
	}

	WRITE_ONCE(apple_gl2_dma_active_ops, ops);
	apple_gl2_dma_dart_reg = enable_dart;
	apple_gl2_dma_sart_reg = enable_sart;
	if (enable_dart)
		static_branch_enable(&apple_gl2_dma_dart_enabled);
	if (enable_sart)
		static_branch_enable(&apple_gl2_dma_sart_enabled);
out:
	mutex_unlock(&apple_gl2_dma_ops_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_ops_register);

void apple_gl2_dma_ops_unregister(const struct apple_gl2_dma_ops *ops)
{
	mutex_lock(&apple_gl2_dma_ops_lock);
	if (!ops || apple_gl2_dma_active_ops != ops) {
		mutex_unlock(&apple_gl2_dma_ops_lock);
		return;
	}
	if (apple_gl2_dma_dart_reg) {
		static_branch_disable(&apple_gl2_dma_dart_enabled);
		apple_gl2_dma_dart_reg = false;
	}
	if (apple_gl2_dma_sart_reg) {
		static_branch_disable(&apple_gl2_dma_sart_enabled);
		apple_gl2_dma_sart_reg = false;
	}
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
		return READ_ONCE(apple_gl2_dma_dart_req) ? -ENODEV : 0;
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
		return READ_ONCE(apple_gl2_dma_sart_req) ? -ENODEV : 0;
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

	if ((!apple_gl2_dma_dart_active() && !apple_gl2_dma_sart_active()) ||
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

	if ((!apple_gl2_dma_dart_active() && !apple_gl2_dma_sart_active()) ||
	    !ops || !ops->mmio_is_mediated)
		return false;
	return ops->mmio_is_mediated(pa, size);
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_mmio_is_mediated);
