// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon GL2 monitor DMA isolation backend (DART & SART).
 *
 * Connects the neutral apple_gl2_dma_ops interface to Aura's resident GL2
 * monitor (ABI v1.9+) when the monitor is active in GL2_PT_MODE_FULL and
 * advertises GL2_PT_FEAT_DMA_DART and/or GL2_PT_FEAT_DMA_SART.
 *
 * Registered DART and SART MMIO windows are downgraded via arm64's
 * ioremap_prot hook to SPRR slot 11 (G:R, N:RO) preserving the requested
 * Device memory attributes so EL2 reads run natively while all 32-bit writes
 * are mediated inside GL2 through its own private mon_ttbr0 mapping.
 */

#define pr_fmt(fmt) "apple_gl2_dma: " fmt

#include <linux/apple_gl2_dma.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/printk.h>
#include <linux/set_memory.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#include <asm/apple_gl2_ptmon.h>
#include <asm/pgtable.h>

struct apple_gl2_dma_mmio_entry {
	phys_addr_t start;
	size_t size;
};

static DEFINE_RAW_SPINLOCK(gl2_dma_mmio_lock);
static struct apple_gl2_dma_mmio_entry gl2_dma_mmio_ranges[GL2_PT_MAX_DMA_MMIO];
static unsigned int gl2_dma_mmio_count;
static unsigned int gl2_dma_mmio_cap = GL2_PT_MAX_DMA_MMIO;

static bool gl2_dma_ranges_overlap(phys_addr_t a_start, size_t a_size,
				   phys_addr_t b_start, size_t b_size)
{
	phys_addr_t a_end, b_end;

	if (!a_size || !b_size)
		return false;
	a_end = a_start + a_size - 1;
	b_end = b_start + b_size - 1;
	return a_start <= b_end && b_start <= a_end;
}

static int gl2_dma_record_mmio_range(phys_addr_t pa_base, size_t size)
{
	unsigned long flags;
	unsigned int i;
	int ret = 0;

	raw_spin_lock_irqsave(&gl2_dma_mmio_lock, flags);
	for (i = 0; i < gl2_dma_mmio_count; i++) {
		if (gl2_dma_mmio_ranges[i].start == pa_base &&
		    gl2_dma_mmio_ranges[i].size == size)
			goto out;
		if (gl2_dma_ranges_overlap(pa_base, size,
					   gl2_dma_mmio_ranges[i].start,
					   gl2_dma_mmio_ranges[i].size)) {
			ret = -EBUSY;
			goto out;
		}
	}
	if (gl2_dma_mmio_count >= gl2_dma_mmio_cap) {
		ret = -EOVERFLOW;
		goto out;
	}
	gl2_dma_mmio_ranges[gl2_dma_mmio_count].start = pa_base;
	gl2_dma_mmio_ranges[gl2_dma_mmio_count].size = size;
	smp_store_release(&gl2_dma_mmio_count, gl2_dma_mmio_count + 1);
out:
	raw_spin_unlock_irqrestore(&gl2_dma_mmio_lock, flags);
	return ret;
}

/*
 * Check one protected DMA MMIO window [@r_pa, @r_pa + @r_size) against a
 * page-aligned ioremap request [@aligned_pa, @aligned_end).
 *
 * Returns 1 if the request is wholly contained in the window (and downgrades
 * *prot to SPRR slot 11: AP[2]=1, AP[1]=0, UXN=1, PXN=1 => G:R, N:RO, keeping
 * the caller's Device memory attribute index intact), -EACCES on a partial or
 * enclosing overlap, and 0 when disjoint.
 */
static int gl2_dma_check_ioremap_window(phys_addr_t phys_addr, size_t size,
					phys_addr_t aligned_pa,
					phys_addr_t aligned_end,
					phys_addr_t r_pa, size_t r_size,
					pgprot_t *prot)
{
	phys_addr_t rstart, rend;

	if (!r_size || r_pa + r_size < r_pa)
		return 0;

	rstart = r_pa & PAGE_MASK;
	rend = PAGE_ALIGN(r_pa + r_size);
	if (rend < rstart)
		return 0;

	if (aligned_pa >= rend || aligned_end <= rstart)
		return 0;

	if (aligned_pa >= rstart && aligned_end <= rend) {
		if (prot) {
			pteval_t val = pgprot_val(*prot);

			val &= ~(PTE_USER | PTE_WRITE | PTE_DBM);
			val |= PTE_RDONLY | PTE_UXN | PTE_PXN;
			*prot = __pgprot(val);
		}
		return 1;
	}

	if (prot)
		pr_err("refusing ioremap %pa+%#zx partially overlapping protected DMA MMIO %pa+%#zx\n",
		       &phys_addr, size, &rstart, (size_t)(rend - rstart));
	return -EACCES;
}

/*
 * Check whether [@phys_addr, @phys_addr + @size) falls inside or overlaps a
 * protected (non-UNMEDIATED) DMA MMIO window in the monitor's RO_VIEW
 * inventory, falling back to the local claimed list when the view is absent.
 *
 * When @prot is non-NULL, downgrade contained mappings to SPRR slot 11 and
 * log/return -EACCES on partial overlaps. Returns 1 if contained, -EACCES on
 * partial overlap, or 0 if disjoint.
 */
static int gl2_dma_check_protected_mmio(phys_addr_t phys_addr, size_t size,
					pgprot_t *prot)
{
	const struct gl2_pt_dma_inv_view *iv = apple_gl2_ptmon_dma_inv();
	phys_addr_t aligned_pa, aligned_end;
	unsigned int cnt, i;
	int rc;

	if (!size || phys_addr + size < phys_addr)
		return 0;

	aligned_pa = phys_addr & PAGE_MASK;
	aligned_end = PAGE_ALIGN(phys_addr + size);
	if (aligned_end < aligned_pa)
		return 0;

	if (iv && READ_ONCE(iv->magic) == GL2_PT_DMA_INV_MAGIC &&
	    READ_ONCE(iv->version) == GL2_PT_DMA_INV_VERSION) {
		cnt = min_t(u32, READ_ONCE(iv->count),
			    GL2_PT_DMA_INV_MAX_ENTRIES);
		for (i = 0; i < cnt; i++) {
			const struct gl2_pt_dma_inv_entry *e = &iv->entries[i];

			/* Pairs with release store updating state in GL2. */
			if (smp_load_acquire(&e->state) &
			    GL2_DMA_INV_S_UNMEDIATED)
				continue;
			rc = gl2_dma_check_ioremap_window(phys_addr, size,
							  aligned_pa,
							  aligned_end,
							  e->pa_base, e->size,
							  prot);
			if (rc != 0)
				return rc;
		}
		return 0;
	}

	/* Pairs with smp_store_release() in gl2_dma_record_mmio_range(). */
	cnt = smp_load_acquire(&gl2_dma_mmio_count);
	for (i = 0; i < cnt; i++) {
		rc = gl2_dma_check_ioremap_window(phys_addr, size,
						  aligned_pa, aligned_end,
						  gl2_dma_mmio_ranges[i].start,
						  gl2_dma_mmio_ranges[i].size,
						  prot);
		if (rc != 0)
			return rc;
	}
	return 0;
}

static bool gl2_dma_mmio_is_mediated(phys_addr_t pa, size_t size)
{
	return gl2_dma_check_protected_mmio(pa, size, NULL) != 0;
}

static int apple_gl2_dma_ioremap_hook(phys_addr_t phys_addr, size_t size,
				      pgprot_t *prot)
{
	int rc = gl2_dma_check_protected_mmio(phys_addr, size, prot);

	return rc < 0 ? rc : 0;
}

static int gl2_dma_dart_retype_pt(phys_addr_t pa, u32 level, bool is_root,
				  bool is_dart2)
{
	unsigned long va = (unsigned long)phys_to_virt(pa);
	struct apple_gl2_ret ret;
	u64 flags = (is_root ? GL2_PT_RETYPE_IS_ROOT : 0ULL) |
		    (is_dart2 ? GL2_PT_RETYPE_DART2 : 0ULL);
	int rc;

	/* Drop linear-map write permission across the full 16 KiB DART frame */
	rc = set_direct_map_ro_range(va, SZ_16K);
	if (rc)
		return rc;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_DART_PT, level, flags, 0);
	if (ret.rc != 0) {
		WARN_ON_ONCE(set_direct_map_rw_range(va, SZ_16K));
		return (int)ret.rc;
	}
	return 0;
}

static int gl2_dma_dart_untype_pt(phys_addr_t pa)
{
	unsigned long va = (unsigned long)phys_to_virt(pa);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
	if (ret.rc != 0)
		return (int)ret.rc;

	return set_direct_map_rw_range(va, SZ_16K);
}

static int gl2_dma_dart_write_entry(phys_addr_t table_pa, u32 index, u64 pte,
				    u32 level, bool allow_mmio)
{
	u64 lvl_flags = (u64)(level & 3U) |
			(allow_mmio ? GL2_PT_DART_PTE_F_MMIO : 0ULL);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_DART_WRITE_ENTRY, (u64)table_pa,
				   index, pte, lvl_flags, 0);
	return (int)ret.rc;
}

static int gl2_dma_dart_cmpxchg_entry(phys_addr_t table_pa, u32 index,
				      u64 expected_old, u64 new_pte,
				      u32 level, bool allow_mmio,
				      u64 *actual_old_out)
{
	u64 lvl_flags = (u64)(level & 3U) |
			(allow_mmio ? GL2_PT_DART_PTE_F_MMIO : 0ULL);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_DART_CMPXCHG_ENTRY, (u64)table_pa,
				   index, expected_old, new_pte, lvl_flags);
	if (actual_old_out)
		*actual_old_out = ret.val;
	return (int)ret.rc;
}

static int gl2_dma_dart_write_range(phys_addr_t table_pa, u32 start_idx,
				    u32 count, u64 first_pte, u64 pa_step,
				    bool clear, bool allow_mmio,
				    u64 *fail_idx_out)
{
	u64 start_cnt = (u64)start_idx | ((u64)count << 32);
	u64 mode_flags = (clear ? GL2_PT_DART_RANGE_CLEAR : GL2_PT_DART_RANGE_SET) |
			 (allow_mmio ? GL2_PT_DART_PTE_F_MMIO : 0ULL);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_DART_WRITE_RANGE, (u64)table_pa,
				   start_cnt, first_pte, pa_step, mode_flags);
	if (fail_idx_out)
		*fail_idx_out = ret.val;
	return (int)ret.rc;
}

static int gl2_dma_dart_register_mmio(phys_addr_t pa_base, size_t size,
				      u32 flags)
{
	u64 mon_flags = 0ULL;
	struct apple_gl2_ret ret;
	int rc;

	if (flags & APPLE_GL2_DART_MMIO_F_T8110)
		mon_flags |= GL2_PT_DART_MMIO_F_T8110;
	if (flags & APPLE_GL2_DART_MMIO_F_DART2_FMT)
		mon_flags |= GL2_PT_DART_MMIO_F_DART2_FMT;
	if (flags & APPLE_GL2_DART_MMIO_F_T8020_USB4)
		mon_flags |= GL2_PT_DART_MMIO_F_T8020_USB4;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_DART_REGISTER_MMIO, (u64)pa_base,
				   (u64)size, mon_flags, 0, 0);
	if (ret.rc != 0) {
		if (ret.rc != -EOPNOTSUPP)
			pr_err("DART MMIO claim failed: pa=%pa size=%#zx flags=%#x rc=%lld detail=%#llx\n",
			       &pa_base, size, flags, ret.rc, ret.val);
		return (int)ret.rc;
	}

	rc = gl2_dma_record_mmio_range(pa_base, size);
	if (rc)
		pr_err("local MMIO range tracking failed for DART %pa+%#zx (%d)\n",
		       &pa_base, size, rc);
	return rc;
}

static int gl2_dma_dart_write_mmio32(void __iomem *addr, u32 val)
{
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_DART_WRITE_MMIO32,
				   (u64)(uintptr_t)addr, val, 0, 0, 0);
	return (int)ret.rc;
}

static int gl2_dma_sart_register_mmio(phys_addr_t pa_base, size_t size,
				      u32 version_flag)
{
	struct apple_gl2_ret ret;
	int rc;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SART_REGISTER_MMIO, (u64)pa_base,
				   (u64)size, version_flag, 0, 0);
	if (ret.rc != 0) {
		if (ret.rc != -EOPNOTSUPP)
			pr_err("SART MMIO claim failed: pa=%pa size=%#zx ver=%#x rc=%lld detail=%#llx\n",
			       &pa_base, size, version_flag, ret.rc, ret.val);
		return (int)ret.rc;
	}

	rc = gl2_dma_record_mmio_range(pa_base, size);
	if (rc)
		pr_err("local MMIO range tracking failed for SART %pa+%#zx (%d)\n",
		       &pa_base, size, rc);
	return rc;
}

static int gl2_dma_sart_write_mmio32(void __iomem *addr, u32 val)
{
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SART_WRITE_MMIO32,
				   (u64)(uintptr_t)addr, val, 0, 0, 0);
	return (int)ret.rc;
}

static int gl2_dma_check_pa(phys_addr_t pa, size_t size)
{
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_DMA_CHECK_PA, (u64)pa, (u64)size,
				   0, 0, 0);
	return (int)ret.rc;
}

static u32 gl2_dma_tlbi_cap = 64U;

static u32 gl2_dma_dart_get_tlbi_cap(void)
{
	return READ_ONCE(gl2_dma_tlbi_cap);
}

static const struct apple_gl2_dma_ops apple_gl2_dma_backend_ops = {
	.dart_retype_pt		= gl2_dma_dart_retype_pt,
	.dart_untype_pt		= gl2_dma_dart_untype_pt,
	.dart_write_entry	= gl2_dma_dart_write_entry,
	.dart_cmpxchg_entry	= gl2_dma_dart_cmpxchg_entry,
	.dart_write_range	= gl2_dma_dart_write_range,
	.dart_register_mmio	= gl2_dma_dart_register_mmio,
	.dart_write_mmio32	= gl2_dma_dart_write_mmio32,
	.sart_register_mmio	= gl2_dma_sart_register_mmio,
	.sart_write_mmio32	= gl2_dma_sart_write_mmio32,
	.dma_check_pa		= gl2_dma_check_pa,
	.dart_get_tlbi_cap	= gl2_dma_dart_get_tlbi_cap,
	.mmio_is_mediated	= gl2_dma_mmio_is_mediated,
};

static int __init apple_gl2_dma_init(void)
{
	struct apple_gl2_ret cap_ret;
	u64 features;
	bool has_dart, has_sart;
	int rc;

	if (!apple_gl2_ptmon_active() ||
	    apple_gl2_ptmon_mode() != GL2_PT_MODE_FULL)
		return 0;

	features = apple_gl2_ptmon_features();
	has_dart = (features & GL2_PT_FEAT_DMA_DART) != 0;
	has_sart = (features & GL2_PT_FEAT_DMA_SART) != 0;
	if (has_dart && !can_set_direct_map()) {
		pr_err("linear map is not page-granular (rodata=full required); DART DMA mediation unavailable while monitor enforces inventory\n");
		apple_gl2_dma_mark_required(true, false);
		has_dart = false;
	}
	if (!has_dart && !has_sart)
		return 0;

	cap_ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS,
				       GL2_PT_CAP_MAX_DMA_MMIO, 0, 0, 0, 0);
	if (cap_ret.rc == 0 && cap_ret.val > 0)
		gl2_dma_mmio_cap = min_t(unsigned int, cap_ret.val,
					 ARRAY_SIZE(gl2_dma_mmio_ranges));

	cap_ret = apple_gl2_ptmon_call(GL2_PT_OP_GET_CAPS,
				       GL2_PT_CAP_MAX_DMA_TLBI_PINS,
				       0, 0, 0, 0);
	if (cap_ret.rc == 0 && cap_ret.val > 0)
		gl2_dma_tlbi_cap = min_t(u32, cap_ret.val, 64U);

	rc = arm64_ioremap_prot_hook_register(apple_gl2_dma_ioremap_hook);
	if (rc) {
		pr_err("arm64_ioremap_prot_hook_register failed (%d); DMA mediation required by monitor\n",
		       rc);
		apple_gl2_dma_mark_required(has_dart, has_sart);
		return 0;
	}

	rc = apple_gl2_dma_ops_register(&apple_gl2_dma_backend_ops,
					has_dart, has_sart);
	if (rc) {
		pr_err("apple_gl2_dma_ops_register failed (%d); DMA mediation required by monitor\n",
		       rc);
		apple_gl2_dma_mark_required(has_dart, has_sart);
		return 0;
	}

	pr_info("GL2 DMA isolation active (dart=%u sart=%u mmio_cap=%u)\n",
		has_dart ? 1U : 0U, has_sart ? 1U : 0U, gl2_dma_mmio_cap);
	return 0;
}
core_initcall(apple_gl2_dma_init);
