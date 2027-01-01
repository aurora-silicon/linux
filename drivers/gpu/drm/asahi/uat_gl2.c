// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * C bridge between the Rust Apple GPU (asahi) UAT page-table/TTBAT code and
 * the GL2 DMA isolation layer (ABI v1.16, GL2_PT_FRAME_GPU_UAT_PT).
 */

#include <linux/apple_gl2_dma.h>
#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/types.h>

#include "uat_gl2.h"

static atomic64_t asahi_gl2_uat_tlbi_gen = ATOMIC64_INIT(0);
static atomic64_t asahi_gl2_uat_tlbi_done = ATOMIC64_INIT(0);

static void asahi_gl2_uat_mark_dirty(void)
{
	atomic64_inc_return_release(&asahi_gl2_uat_tlbi_gen);
}

static void asahi_gl2_uat_advance_done(u64 gen)
{
	s64 done = atomic64_read(&asahi_gl2_uat_tlbi_done);

	while ((u64)done < gen &&
	       !atomic64_try_cmpxchg_release(&asahi_gl2_uat_tlbi_done, &done,
					     (s64)gen))
		;
}

bool asahi_gl2_uat_required(void)
{
	return apple_gl2_dma_uat_required();
}

int asahi_gl2_uat_register(u64 pa_base, size_t size, u32 role, u32 flags)
{
	return apple_gl2_dma_uat_register((phys_addr_t)pa_base, size, role,
					  flags);
}

int asahi_gl2_uat_retype_pt(u64 pa, u32 level, bool is_root, bool clean_poc)
{
	return apple_gl2_dma_uat_retype_pt((phys_addr_t)pa, level, is_root,
					   clean_poc);
}

int asahi_gl2_uat_untype_pt(u64 pa)
{
	return apple_gl2_dma_uat_untype_pt((phys_addr_t)pa);
}

int asahi_gl2_uat_set_ttb(u64 ttbat_pa, u32 slot, u64 ttb0, u64 ttb1,
			  bool clean_poc)
{
	int rc = apple_gl2_dma_uat_set_ttb((phys_addr_t)ttbat_pa, slot, ttb0,
					   ttb1, clean_poc);

	if (!rc)
		asahi_gl2_uat_mark_dirty();
	return rc;
}

int asahi_gl2_uat_write_entry(u64 table_pa, u32 index, u64 pte, u32 level,
			      bool allow_mmio, bool clean_poc)
{
	int rc = apple_gl2_dma_uat_write_entry((phys_addr_t)table_pa, index,
					       pte, level, allow_mmio,
					       clean_poc);

	if (rc > 0) {
		asahi_gl2_uat_mark_dirty();
		return 0;
	}
	return rc;
}

int asahi_gl2_uat_write_range(u64 table_pa, u32 start, u32 count, u32 mode,
			      u64 arg2, u64 arg3, bool allow_mmio,
			      bool clean_poc)
{
	int rc = apple_gl2_dma_uat_write_range((phys_addr_t)table_pa, start,
					       count, mode, arg2, arg3,
					       allow_mmio, clean_poc);

	if (!rc && mode == APPLE_GL2_UAT_RANGE_CLEAR)
		asahi_gl2_uat_mark_dirty();
	return rc;
}

int asahi_gl2_uat_tlbi(u32 op, u64 arg1)
{
	u64 gen = 0;
	int rc;

	if (op == APPLE_GL2_UAT_TLBI_ALL || op == APPLE_GL2_UAT_TLBI_ASID)
		gen = (u64)atomic64_read_acquire(&asahi_gl2_uat_tlbi_gen);
	rc = apple_gl2_dma_uat_tlbi(op, arg1);
	if (!rc && (op == APPLE_GL2_UAT_TLBI_ALL ||
		    op == APPLE_GL2_UAT_TLBI_ASID))
		asahi_gl2_uat_advance_done(gen);
	return rc;
}

void asahi_gl2_uat_drain_if_dirty(void)
{
	u64 gen = (u64)atomic64_read_acquire(&asahi_gl2_uat_tlbi_gen);

	if (likely(gen == (u64)atomic64_read(&asahi_gl2_uat_tlbi_done)))
		return;
	if (!apple_gl2_dma_uat_tlbi(APPLE_GL2_UAT_TLBI_ALL, 0))
		asahi_gl2_uat_advance_done(gen);
}

int asahi_gl2_uat_read_u32(struct device *dev, const char *prop, u32 *out)
{
	if (!dev || !dev->of_node || !prop || !out)
		return -EINVAL;
	return of_property_read_u32(dev->of_node, prop, out);
}

int asahi_gl2_uat_check_mmio_allowed(struct device *dev, u64 pa, u64 size)
{
	struct device_node *np;
	const __be32 *fp;
	u64 pstart, pend, cur;
	int idx, len = 0, ac = 0, sc = 0, ec = 0, nent = 0;

	if (!size)
		return 0;
	if (!dev || !dev->of_node)
		return -EINVAL;
	np = dev->of_node;
	pstart = pa & ~(SZ_16K - 1ULL);
	if (pa > U64_MAX - (size - 1ULL) ||
	    pa + (size - 1ULL) > U64_MAX - SZ_16K)
		return -EINVAL;
	pend = ((pa + (size - 1ULL)) + SZ_16K) & ~(SZ_16K - 1ULL);

	fp = of_get_property(np, "apple,fw-mmio-ranges", &len);
	if (fp && len > 0) {
		int i;

		ac = of_n_addr_cells(np);
		sc = of_n_size_cells(np);
		ec = ac + sc;
		if (ac < 1 || ac > 2 || sc < 1 || sc > 2 ||
		    (len % (ec * 4)) != 0) {
			dev_err(dev,
				"GL2 UAT: malformed apple,fw-mmio-ranges (len=%d ac=%d sc=%d)\n",
				len, ac, sc);
			return -EINVAL;
		}
		nent = len / (ec * 4);
		for (i = 0; i < nent; i++) {
			const __be32 *e = fp + i * ec;
			u64 fpa = of_read_number(e, ac);
			u64 fsz = of_read_number(e + ac, sc);

			if (!fsz)
				continue;
			if ((fpa & (SZ_16K - 1ULL)) || (fsz & (SZ_16K - 1ULL)) ||
			    fpa > U64_MAX - fsz) {
				dev_err(dev,
					"GL2 UAT: unaligned or invalid apple,fw-mmio-ranges[%d] %#llx+%#llx\n",
					i, fpa, fsz);
				return -EINVAL;
			}
		}
	}

	/* Advance cursor across adjacent or overlapping reg and apple,fw-mmio-ranges entries. */
	cur = pstart;
	while (cur < pend) {
		u64 next = cur;
		int i;

		for (idx = 0; ; idx++) {
			struct resource res;
			u64 r0, r1;

			if (of_address_to_resource(np, idx, &res))
				break;
			if (!resource_size(&res))
				continue;
			r0 = (u64)res.start & ~(SZ_16K - 1ULL);
			r1 = ((u64)res.end + SZ_16K) & ~(SZ_16K - 1ULL);
			if (r0 <= cur && r1 > next)
				next = r1;
		}
		for (i = 0; i < nent; i++) {
			const __be32 *e = fp + i * ec;
			u64 fpa = of_read_number(e, ac);
			u64 fsz = of_read_number(e + ac, sc);

			if (!fsz)
				continue;
			if (fpa <= cur && fpa + fsz > next)
				next = fpa + fsz;
		}
		if (next == cur)
			break;
		cur = next;
	}
	if (cur >= pend)
		return 0;

	dev_err(dev,
		"GL2 UAT: firmware MMIO address range %#llx+%#llx is missing from DT apple,fw-mmio-ranges and reg\n",
		pa, size);
	return -EACCES;
}
