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
#include <linux/export.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/irqflags.h>
#include <linux/mm.h>
#include <linux/printk.h>
#include <linux/ratelimit.h>
#include <linux/set_memory.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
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
static struct apple_gl2_dma_mmio_entry gl2_dma_uat_ranges[GL2_PT_UAT_MAX_REGIONS];
static unsigned int gl2_dma_uat_count;
/* Single 16 KiB physically contiguous page: 128 x 128 B per-CPU NVMMU TCB staging slots */
static void *gl2_dma_nvmmu_req_va;
static phys_addr_t gl2_dma_nvmmu_req_pa;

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
			phys_addr_t pa_base, esz, raw_end;
			u16 st;

			/* Pairs with release store updating state in GL2. */
			st = smp_load_acquire(&e->state);
			if (st & GL2_DMA_INV_S_UNMEDIATED)
				continue;
			pa_base = READ_ONCE(e->pa_base);
			esz = READ_ONCE(e->size);
			if (READ_ONCE(e->kind) == GL2_DMA_INV_KIND_SEP_MBOX &&
			    !(st & GL2_DMA_INV_S_RO_ONLY)) {
				phys_addr_t rstart, rend;

				if (!esz || check_add_overflow(pa_base, esz, &raw_end))
					continue;
				rstart = pa_base & PAGE_MASK;
				rend = PAGE_ALIGN(raw_end);
				if (rend < rstart)
					continue;
				if (aligned_pa < rend && aligned_end > rstart) {
					if (prot)
						pr_err("refusing ioremap %pa+%#zx overlapping unmappable GL2 SEP mailbox %pa+%#zx\n",
						       &phys_addr, size, &rstart,
						       (size_t)(rend - rstart));
					return prot ? -EACCES : 1;
				}
				continue;
			}
			rc = gl2_dma_check_ioremap_window(phys_addr, size,
							  aligned_pa,
							  aligned_end,
							  pa_base, esz,
							  prot);
			if (rc != 0)
				return rc;
		}
	} else {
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
	}

	/*
	 * Registered GPU UAT regions are RAM frames, not in the MMIO RO_VIEW
	 * inventory; always check them so memremap()/ioremap_wc() downgrades
	 * them to RO even when iv is present.
	 */
	cnt = smp_load_acquire(&gl2_dma_uat_count);
	for (i = 0; i < cnt; i++) {
		rc = gl2_dma_check_ioremap_window(phys_addr, size,
						  aligned_pa, aligned_end,
						  gl2_dma_uat_ranges[i].start,
						  gl2_dma_uat_ranges[i].size,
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

/*
 * Whether the page at @pa holds a range the monitor protects. Unlike
 * apple_gl2_dma_mmio_is_mediated() this does not depend on a DMA backend
 * being active: it reads the monitor's inventory and the registered GPU
 * page-table regions directly. With @ram_only the caller knows @pa is RAM
 * and only the GPU regions are checked: the monitor refuses a mediated
 * inventory entry that overlaps RAM, and itself consults the inventory only
 * for non-RAM pages.
 */
bool apple_gl2_dma_page_is_protected(phys_addr_t pa, bool ram_only)
{
	unsigned int cnt, i;

	if (!ram_only)
		return gl2_dma_check_protected_mmio(pa, PAGE_SIZE, NULL) != 0;

	/* Pairs with smp_store_release() in gl2_dma_record_uat_range(). */
	cnt = smp_load_acquire(&gl2_dma_uat_count);
	for (i = 0; i < cnt; i++) {
		phys_addr_t start = gl2_dma_uat_ranges[i].start & PAGE_MASK;
		phys_addr_t end = PAGE_ALIGN(gl2_dma_uat_ranges[i].start +
					     gl2_dma_uat_ranges[i].size);

		if (pa >= start && pa < end)
			return true;
	}
	return false;
}

bool apple_gl2_dma_is_sep_mbox(phys_addr_t pa, resource_size_t size)
{
	const struct gl2_pt_dma_inv_view *iv = apple_gl2_ptmon_dma_inv();
	phys_addr_t aligned_pa, aligned_end;
	unsigned int cnt, i;

	if (!apple_gl2_ptmon_active() ||
	    !(apple_gl2_ptmon_features() & GL2_PT_FEAT_SEP_MBOX))
		return false;
	if (!size || pa + size < pa)
		return false;

	aligned_pa = pa & PAGE_MASK;
	aligned_end = PAGE_ALIGN(pa + size);
	if (aligned_end < aligned_pa)
		return false;

	if (!iv || READ_ONCE(iv->magic) != GL2_PT_DMA_INV_MAGIC ||
	    READ_ONCE(iv->version) != GL2_PT_DMA_INV_VERSION)
		return false;

	cnt = min_t(u32, READ_ONCE(iv->count), GL2_PT_DMA_INV_MAX_ENTRIES);
	for (i = 0; i < cnt; i++) {
		const struct gl2_pt_dma_inv_entry *e = &iv->entries[i];
		phys_addr_t pa_base, esz, raw_end, rstart, rend;
		u16 st;

		if (READ_ONCE(e->kind) != GL2_DMA_INV_KIND_SEP_MBOX)
			continue;
		/* Pairs with release store updating state in GL2. */
		st = smp_load_acquire(&e->state);
		if (st & (GL2_DMA_INV_S_UNMEDIATED | GL2_DMA_INV_S_RO_ONLY))
			continue;
		pa_base = READ_ONCE(e->pa_base);
		esz = READ_ONCE(e->size);
		if (!esz || check_add_overflow(pa_base, esz, &raw_end))
			continue;
		rstart = pa_base & PAGE_MASK;
		rend = PAGE_ALIGN(raw_end);
		if (rend < rstart)
			continue;
		if (aligned_pa >= rstart && aligned_end <= rend)
			return true;
	}
	return false;
}
EXPORT_SYMBOL_GPL(apple_gl2_dma_is_sep_mbox);

int apple_gl2_sep_mbox_send(phys_addr_t reg_pa, u64 msg0, u64 msg1)
{
	struct apple_gl2_ret ret;

	__iowmb();
	ret = apple_gl2_ptmon_call(GL2_PT_OP_SEP_MBOX_SEND,
				   (u64)reg_pa, msg0, msg1, 0, 0);
	if (ret.rc == GL2_PT_ERR_ACCES)
		return -EACCES;
	return (int)ret.rc;
}
EXPORT_SYMBOL_GPL(apple_gl2_sep_mbox_send);

int apple_gl2_sep_mbox_read_ctrl(phys_addr_t reg_pa, u32 *val_out)
{
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SEP_MBOX_RECV, (u64)reg_pa,
				   0, 0, 0, 0);
	if (ret.rc < 0)
		return (int)ret.rc;
	if (val_out)
		*val_out = (u32)ret.val;
	return 0;
}
EXPORT_SYMBOL_GPL(apple_gl2_sep_mbox_read_ctrl);

bool apple_gl2_sep_mbox_recv(phys_addr_t recv0_pa, u64 *msg0_out, u32 *msg1_out)
{
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_SEP_MBOX_RECV, (u64)recv0_pa,
				   0, 0, 0, 0);
	if (ret.rc <= 0 || !((u64)ret.rc & GL2_PT_SEP_RECV_POPPED))
		return false;
	__iormb(ret.val);
	if (msg0_out)
		*msg0_out = ret.val;
	if (msg1_out)
		*msg1_out = (u32)ret.rc;
	return true;
}
EXPORT_SYMBOL_GPL(apple_gl2_sep_mbox_recv);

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

static int gl2_dma_nvmmu_retype_page(phys_addr_t pa, bool is_prp)
{
	unsigned long va = (unsigned long)phys_to_virt(pa);
	struct apple_gl2_ret ret;
	u64 role = is_prp ? GL2_PT_NVMMU_ROLE_PRP : GL2_PT_NVMMU_ROLE_TCB;
	int rc;

	rc = set_direct_map_ro_range(va, SZ_16K);
	if (rc)
		return rc;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_NVMMU_TCB, role, 0, 0);
	if (ret.rc != 0) {
		WARN_ON_ONCE(set_direct_map_rw_range(va, SZ_16K));
		return (int)ret.rc;
	}
	return 0;
}

static int gl2_dma_nvmmu_untype_page(phys_addr_t pa)
{
	unsigned long va = (unsigned long)phys_to_virt(pa);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
	if (ret.rc != 0)
		return (int)ret.rc;

	return set_direct_map_rw_range(va, SZ_16K);
}

static int gl2_dma_nvmmu_register_mmio(phys_addr_t pa_base, size_t size,
				       u32 flags, phys_addr_t ctrl_status_pa)
{
	u64 mon_flags = 0ULL;
	struct apple_gl2_ret ret;
	int rc;

	if (flags & APPLE_GL2_NVMMU_MMIO_F_SECURE_LSQ)
		mon_flags |= GL2_PT_NVMMU_MMIO_F_SECURE_LSQ;
	if (flags & APPLE_GL2_NVMMU_MMIO_F_WRITEQ_32)
		mon_flags |= GL2_PT_NVMMU_MMIO_F_WRITEQ_32;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_NVMMU_REGISTER_MMIO, (u64)pa_base,
				   (u64)size, mon_flags, (u64)ctrl_status_pa, 0);
	if (ret.rc != 0)
		return (int)ret.rc;

	rc = gl2_dma_record_mmio_range(pa_base, size);
	if (rc)
		pr_err("local MMIO range tracking failed for NVMMU %pa+%#zx (%d)\n",
		       &pa_base, size, rc);
	return rc;
}

static int gl2_dma_nvmmu_config_queue(phys_addr_t pa_base, u32 qid, u32 num_tcbs,
				      phys_addr_t tcb_pa, u32 flags)
{
	u64 mon_flags = 0ULL;
	u64 cfg_packed;
	struct apple_gl2_ret ret;

	if (flags & APPLE_GL2_NVMMU_CFG_F_ENABLE_LSQ)
		mon_flags |= GL2_PT_NVMMU_CFG_F_ENABLE_LSQ;
	if (flags & APPLE_GL2_NVMMU_CFG_F_LSQ_ONLY)
		mon_flags |= GL2_PT_NVMMU_CFG_F_LSQ_ONLY;
	cfg_packed = (u64)(qid & 0xFFU) | ((u64)(num_tcbs & 0xFFU) << 8) |
		     (mon_flags << 16);

	ret = apple_gl2_ptmon_call(GL2_PT_OP_NVMMU_CONFIG_QUEUE, (u64)pa_base,
				   cfg_packed, (u64)tcb_pa, 0, 0);
	return (int)ret.rc;
}

static int gl2_dma_nvmmu_set_tcb(phys_addr_t pa_base, u32 qid, u32 tag,
				 u32 nprps, const void *tcb_req_128b,
				 phys_addr_t shadow_prp_pa)
{
	unsigned long irq_flags;
	struct apple_gl2_ret ret;
	unsigned int cpu;
	u64 slot_packed;
	void *slot_va;
	phys_addr_t slot_pa;

	if (unlikely(!gl2_dma_nvmmu_req_va || !tcb_req_128b))
		return -EINVAL;

	slot_packed = (u64)(qid & 0xFFU) | ((u64)(tag & 0xFFU) << 8) |
		      ((u64)(nprps & 0xFFFFU) << 16);

	local_irq_save(irq_flags);
	cpu = smp_processor_id();
	if (unlikely(cpu >= (SZ_16K / 128U))) {
		local_irq_restore(irq_flags);
		return -EINVAL;
	}
	slot_va = (u8 *)gl2_dma_nvmmu_req_va + ((size_t)cpu * 128U);
	slot_pa = gl2_dma_nvmmu_req_pa + ((phys_addr_t)cpu * 128U);
	memcpy(slot_va, tcb_req_128b, 128U);
	ret = apple_gl2_ptmon_call(GL2_PT_OP_NVMMU_SET_TCB, (u64)pa_base,
				   slot_packed, (u64)slot_pa,
				   (u64)shadow_prp_pa, 0);
	memzero_explicit(slot_va, 128U);
	local_irq_restore(irq_flags);

	if (unlikely(ret.rc != 0))
		pr_err_ratelimited("NVMMU SET_TCB refused (q=%u tag=%u nprps=%u rc=%lld)\n",
				   qid, tag, nprps, ret.rc);
	return (int)ret.rc;
}

static int gl2_dma_nvmmu_inval_tcb(phys_addr_t pa_base, u32 qid, u32 tag,
				   u32 *stat_out)
{
	u64 slot_packed = (u64)(qid & 0xFFU) | ((u64)(tag & 0xFFU) << 8);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_NVMMU_INVAL_TCB, (u64)pa_base,
				   slot_packed, 0, 0, 0);
	if (stat_out)
		*stat_out = (u32)ret.val;
	return (int)ret.rc;
}

static int gl2_dma_nvmmu_reset_ctrl(phys_addr_t pa_base, bool force_stopped)
{
	u64 flags = force_stopped ? GL2_PT_NVMMU_RESET_F_STOPPED : 0ULL;
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_NVMMU_RESET_CTRL, (u64)pa_base,
				   flags, 0, 0, 0);
	return (int)ret.rc;
}

static int gl2_dma_record_uat_range(phys_addr_t pa_base, size_t size)
{
	unsigned long flags;
	unsigned int i;
	int ret = 0;

	raw_spin_lock_irqsave(&gl2_dma_mmio_lock, flags);
	for (i = 0; i < gl2_dma_uat_count; i++) {
		if (gl2_dma_uat_ranges[i].start == pa_base &&
		    gl2_dma_uat_ranges[i].size == size)
			goto out;
	}
	if (gl2_dma_uat_count >= ARRAY_SIZE(gl2_dma_uat_ranges)) {
		ret = -ENOSPC;
		goto out;
	}
	gl2_dma_uat_ranges[gl2_dma_uat_count].start = pa_base;
	gl2_dma_uat_ranges[gl2_dma_uat_count].size = size;
	smp_store_release(&gl2_dma_uat_count, gl2_dma_uat_count + 1);
out:
	raw_spin_unlock_irqrestore(&gl2_dma_mmio_lock, flags);
	return ret;
}

static int gl2_dma_uat_register(phys_addr_t pa_base, size_t size, u32 role,
				u32 flags)
{
	struct apple_gl2_ret ret;
	int rc;

	if (!size || !IS_ALIGNED(pa_base, PAGE_SIZE) ||
	    !IS_ALIGNED(size, PAGE_SIZE) || pa_base + size < pa_base)
		return -EINVAL;

	/*
	 * Reserved GPU UAT tables are downgraded read-only before ADOPT and
	 * typed/scanned/pinned inside ADOPT; this call claims an already-adopted
	 * address range and never restores linear-map writability on failure.
	 */
	ret = apple_gl2_ptmon_call(GL2_PT_OP_GPU_UAT_REGISTER, (u64)pa_base,
				   (u64)size, (u64)role, (u64)flags, 0);
	if (ret.rc != 0)
		return (int)ret.rc;

	rc = gl2_dma_record_uat_range(pa_base, size);
	if (rc)
		pr_err("local RO range tracking failed for UAT %pa+%#zx (%d)\n",
		       &pa_base, size, rc);
	return rc;
}

static int gl2_dma_uat_retype_pt(phys_addr_t pa, u32 level, bool is_root,
				 bool clean_poc)
{
	unsigned long va = (unsigned long)phys_to_virt(pa);
	u64 flags = (is_root ? GL2_PT_RETYPE_IS_ROOT : 0ULL) |
		    (clean_poc ? GL2_PT_UAT_RETYPE_F_CLEAN_POC : 0ULL);
	struct apple_gl2_ret ret;
	int rc;

	rc = set_direct_map_ro_range(va, SZ_16K);
	if (rc)
		return rc;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_GPU_UAT_PT, (u64)level, flags,
				   0);
	if (ret.rc != 0) {
		WARN_ON_ONCE(set_direct_map_rw_range(va, SZ_16K));
		return (int)ret.rc;
	}
	return 0;
}

static int gl2_dma_uat_untype_pt(phys_addr_t pa)
{
	unsigned long va = (unsigned long)phys_to_virt(pa);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_RETYPE, (u64)pa,
				   GL2_PT_FRAME_ORDINARY, 0, 0, 0);
	if (ret.rc != 0)
		return (int)ret.rc;

	return set_direct_map_rw_range(va, SZ_16K);
}

static int gl2_dma_uat_set_ttb(phys_addr_t ttbat_pa, u32 slot, u64 ttb0,
			       u64 ttb1, bool clean_poc)
{
	u64 flags = clean_poc ? GL2_PT_UAT_PTE_F_CLEAN_POC : 0ULL;
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GPU_UAT_SET_TTB, (u64)ttbat_pa,
				   (u64)slot, ttb0, ttb1, flags);
	if (unlikely(ret.rc != 0))
		pr_err_ratelimited("GPU_UAT SET_TTB refused (slot=%u rc=%lld)\n",
				   slot, ret.rc);
	return (int)ret.rc;
}

static int gl2_dma_uat_write_entry(phys_addr_t table_pa, u32 index, u64 pte,
				   u32 level, bool allow_mmio, bool clean_poc)
{
	u64 lf = ((u64)level & 0x3ULL) |
		 (allow_mmio ? GL2_PT_UAT_PTE_F_MMIO : 0ULL) |
		 (clean_poc ? GL2_PT_UAT_PTE_F_CLEAN_POC : 0ULL);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GPU_UAT_WRITE_ENTRY, (u64)table_pa,
				   (u64)index, pte, lf, 0);
	if (unlikely(ret.rc != 0)) {
		pr_err_ratelimited("GPU_UAT WRITE_ENTRY refused (tbl=%pa idx=%u lvl=%u rc=%lld)\n",
				   &table_pa, index, level, ret.rc);
		return (int)ret.rc;
	}
	return ret.val ? 1 : 0;
}

static int gl2_dma_uat_write_range(phys_addr_t table_pa, u32 start, u32 count,
				   u32 mode, u64 arg2, u64 arg3,
				   bool allow_mmio, bool clean_poc)
{
	u64 flags = ((u64)mode & 0x3ULL) |
		    (allow_mmio ? GL2_PT_UAT_PTE_F_MMIO : 0ULL) |
		    (clean_poc ? GL2_PT_UAT_PTE_F_CLEAN_POC : 0ULL);
	u64 packed = (u64)(start & 0xFFFFU) | ((u64)(count & 0xFFFFU) << 16) |
		     (flags << 32);
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GPU_UAT_WRITE_RANGE, (u64)table_pa,
				   packed, arg2, arg3, 0);
	if (unlikely(ret.rc != 0))
		pr_err_ratelimited("GPU_UAT WRITE_RANGE refused (tbl=%pa start=%u cnt=%u mode=%u rc=%lld)\n",
				   &table_pa, start, count, mode, ret.rc);
	return (int)ret.rc;
}

static int gl2_dma_uat_tlbi(u32 op, u64 arg1)
{
	struct apple_gl2_ret ret;

	ret = apple_gl2_ptmon_call(GL2_PT_OP_GPU_UAT_TLBI, (u64)op, arg1, 0, 0,
				   0);
	return (int)ret.rc;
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
	.nvmmu_retype_page	= gl2_dma_nvmmu_retype_page,
	.nvmmu_untype_page	= gl2_dma_nvmmu_untype_page,
	.nvmmu_register_mmio	= gl2_dma_nvmmu_register_mmio,
	.nvmmu_config_queue	= gl2_dma_nvmmu_config_queue,
	.nvmmu_set_tcb		= gl2_dma_nvmmu_set_tcb,
	.nvmmu_inval_tcb	= gl2_dma_nvmmu_inval_tcb,
	.nvmmu_reset_ctrl	= gl2_dma_nvmmu_reset_ctrl,
	.uat_register		= gl2_dma_uat_register,
	.uat_retype_pt		= gl2_dma_uat_retype_pt,
	.uat_untype_pt		= gl2_dma_uat_untype_pt,
	.uat_set_ttb		= gl2_dma_uat_set_ttb,
	.uat_write_entry	= gl2_dma_uat_write_entry,
	.uat_write_range	= gl2_dma_uat_write_range,
	.uat_tlbi		= gl2_dma_uat_tlbi,
};

static int __init apple_gl2_dma_init(void)
{
	struct apple_gl2_ret cap_ret;
	u64 features;
	bool has_dart, has_sart, has_nvmmu, has_uat, has_sep_mbox;
	u32 subsys_mask = 0;
	u32 req_mask = 0;
	int rc;

	if (!apple_gl2_ptmon_active() ||
	    apple_gl2_ptmon_mode() != GL2_PT_MODE_FULL)
		return 0;

	features = apple_gl2_ptmon_features();
	has_dart = (features & GL2_PT_FEAT_DMA_DART) != 0;
	has_sart = (features & GL2_PT_FEAT_DMA_SART) != 0;
	has_nvmmu = (features & GL2_PT_FEAT_DMA_NVMMU) != 0;
	has_uat = (features & GL2_PT_FEAT_DMA_GPU_UAT) != 0;
	has_sep_mbox = (features & GL2_PT_FEAT_SEP_MBOX) != 0;
	if ((has_dart || has_nvmmu || has_uat) && !can_set_direct_map()) {
		pr_err("linear map is not page-granular (rodata=full required); DART/NVMMU/UAT DMA mediation unavailable while monitor enforces inventory\n");
		if (has_dart)
			req_mask |= APPLE_GL2_DMA_SUBSYS_DART;
		if (has_nvmmu)
			req_mask |= APPLE_GL2_DMA_SUBSYS_NVMMU;
		if (has_uat)
			req_mask |= APPLE_GL2_DMA_SUBSYS_GPU_UAT;
		has_dart = false;
		has_nvmmu = false;
		has_uat = false;
	}
	if (has_nvmmu) {
		struct page *req_page = alloc_page(GFP_KERNEL | __GFP_ZERO);

		if (!req_page) {
			pr_err("failed to allocate NVMMU staging page; NVMMU mediation unavailable while monitor enforces inventory\n");
			req_mask |= APPLE_GL2_DMA_SUBSYS_NVMMU;
			has_nvmmu = false;
		} else {
			gl2_dma_nvmmu_req_va = page_address(req_page);
			gl2_dma_nvmmu_req_pa = page_to_phys(req_page);
		}
	}
	if (req_mask)
		apple_gl2_dma_mark_required_mask(req_mask);
	if (!has_dart && !has_sart && !has_nvmmu && !has_uat && !has_sep_mbox)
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

	if (has_dart)
		subsys_mask |= APPLE_GL2_DMA_SUBSYS_DART;
	if (has_sart)
		subsys_mask |= APPLE_GL2_DMA_SUBSYS_SART;
	if (has_nvmmu)
		subsys_mask |= APPLE_GL2_DMA_SUBSYS_NVMMU;
	if (has_uat)
		subsys_mask |= APPLE_GL2_DMA_SUBSYS_GPU_UAT;

	rc = arm64_ioremap_prot_hook_register(apple_gl2_dma_ioremap_hook);
	if (rc) {
		pr_err("arm64_ioremap_prot_hook_register failed (%d); DMA mediation required by monitor\n",
		       rc);
		if (subsys_mask)
			apple_gl2_dma_mark_required_mask(subsys_mask);
		return 0;
	}

	if (subsys_mask) {
		rc = apple_gl2_dma_ops_register_mask(&apple_gl2_dma_backend_ops,
						     subsys_mask);
		if (rc) {
			pr_err("apple_gl2_dma_ops_register_mask failed (%d); DMA mediation required by monitor\n",
			       rc);
			apple_gl2_dma_mark_required_mask(subsys_mask);
			return 0;
		}
	}

	pr_info("GL2 DMA isolation active (dart=%u sart=%u nvmmu=%u uat=%u sep_mbox=%u mmio_cap=%u)\n",
		has_dart ? 1U : 0U, has_sart ? 1U : 0U, has_nvmmu ? 1U : 0U,
		has_uat ? 1U : 0U, has_sep_mbox ? 1U : 0U, gl2_dma_mmio_cap);
	return 0;
}
core_initcall(apple_gl2_dma_init);
