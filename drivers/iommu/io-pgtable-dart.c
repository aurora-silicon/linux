// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple DART page table allocator.
 *
 * Copyright (C) 2022 The Asahi Linux Contributors
 *
 * Based on io-pgtable-arm.
 *
 * Copyright (C) 2014 ARM Limited
 *
 * Author: Will Deacon <will.deacon@arm.com>
 */

#define pr_fmt(fmt)	"dart io-pgtable: " fmt

#include <linux/apple_gl2_dma.h>
#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/io-pgtable.h>
#include <linux/kernel.h>
#include <linux/processor.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/types.h>

#include <asm/barrier.h>
#include "iommu-pages.h"

#define DART1_MAX_ADDR_BITS	36

#define DART_MAX_TABLE_BITS	2
#define DART_MAX_TABLES		BIT(DART_MAX_TABLE_BITS)
#define DART_MAX_LEVELS		4 /* Includes TTBR level */

/* Struct accessors */
#define io_pgtable_to_data(x)						\
	container_of((x), struct dart_io_pgtable, iop)

#define io_pgtable_ops_to_data(x)					\
	io_pgtable_to_data(io_pgtable_ops_to_pgtable(x))

#define DART_GRANULE(d)						\
	(sizeof(dart_iopte) << (d)->bits_per_level)
#define DART_PTES_PER_TABLE(d)					\
	(DART_GRANULE(d) >> ilog2(sizeof(dart_iopte)))

#define APPLE_DART_PTE_SUBPAGE_START   GENMASK_ULL(63, 52)
#define APPLE_DART_PTE_SUBPAGE_END     GENMASK_ULL(51, 40)

#define APPLE_DART1_PADDR_MASK	GENMASK_ULL(35, 12)
#define APPLE_DART2_PADDR_MASK	GENMASK_ULL(37, 10)
#define APPLE_DART2_PADDR_SHIFT	(4)

/* Apple DART1 protection bits */
#define APPLE_DART1_PTE_PROT_NO_READ	BIT(8)
#define APPLE_DART1_PTE_PROT_NO_WRITE	BIT(7)
#define APPLE_DART1_PTE_PROT_SP_DIS	BIT(1)

/* Apple DART2 protection bits */
#define APPLE_DART2_PTE_PROT_NO_READ	BIT(3)
#define APPLE_DART2_PTE_PROT_NO_WRITE	BIT(2)
#define APPLE_DART2_PTE_PROT_NO_CACHE	BIT(1)

/* marks PTE as valid */
#define APPLE_DART_PTE_VALID		BIT(0)

/* IOPTE accessors */
#define iopte_deref(pte, d) __va(iopte_to_paddr(pte, d))

struct dart_io_pgtable {
	struct io_pgtable	iop;

	int			levels;
	int			tbl_bits;
	int			bits_per_level;

	void			*pgd[DART_MAX_TABLES];
};

typedef u64 dart_iopte;


static void *dart_alloc_pages(size_t size, gfp_t gfp,
			      struct io_pgtable_cfg *cfg, void *cookie)
{
	if (cfg->alloc)
		return cfg->alloc(cookie, size, gfp);

	return iommu_alloc_pages_sz(gfp, size);
}

static void dart_free_pages(void *pages, size_t size,
			    struct io_pgtable_cfg *cfg, void *cookie)
{
	if (cfg->free)
		cfg->free(cookie, pages, size);
	else
		iommu_free_pages(pages);
}

static inline bool dart_gl2_mediated(const struct dart_io_pgtable *data)
{
	return apple_gl2_dma_dart_active() &&
	       (data->iop.cfg.quirks & IO_PGTABLE_QUIRK_MEDIATED_TABLES);
}

static inline u32 dart_monitor_level(int dart_level)
{
	/*
	 * Map io-pgtable-dart levels (3=4L root, 2=3L root/4L mid, 1=leaf)
	 * to GL2 DART_PT levels (1=4L root, 2=3L root/4L mid, 3=leaf).
	 */
	return (u32)(4 - dart_level);
}

static void *dart_alloc_table(struct dart_io_pgtable *data, size_t size,
			      gfp_t gfp, int dart_level, bool is_root)
{
	struct io_pgtable_cfg *cfg = &data->iop.cfg;
	size_t alloc_sz;
	void *tbl;
	int ret;

	if (!dart_gl2_mediated(data))
		return dart_alloc_pages(size, gfp, cfg, data->iop.cookie);

	alloc_sz = max_t(size_t, size, SZ_16K);
	tbl = dart_alloc_pages(alloc_sz, gfp, cfg, data->iop.cookie);
	if (!tbl)
		return NULL;

	ret = apple_gl2_dma_dart_retype_pt(__pa(tbl),
					   dart_monitor_level(dart_level),
					   is_root,
					   data->iop.fmt == APPLE_DART2);
	if (ret) {
		dart_free_pages(tbl, alloc_sz, cfg, data->iop.cookie);
		return NULL;
	}
	return tbl;
}

static void dart_free_table(struct dart_io_pgtable *data, void *pages,
			    size_t size)
{
	struct io_pgtable_cfg *cfg = &data->iop.cfg;
	size_t alloc_sz;

	if (!dart_gl2_mediated(data)) {
		dart_free_pages(pages, size, cfg, data->iop.cookie);
		return;
	}

	alloc_sz = max_t(size_t, size, SZ_16K);
	{
		int ret = apple_gl2_dma_dart_untype_pt(__pa(pages));

		if (ret == -EBUSY && cfg->tlb && cfg->tlb->tlb_flush_all) {
			io_pgtable_tlb_flush_all(&data->iop);
			ret = apple_gl2_dma_dart_untype_pt(__pa(pages));
		}
		if (WARN_ON_ONCE(ret))
			return;
	}
	dart_free_pages(pages, alloc_sz, cfg, data->iop.cookie);
}

static dart_iopte paddr_to_iopte(phys_addr_t paddr,
				     struct dart_io_pgtable *data)
{
	dart_iopte pte;

	if (data->iop.fmt == APPLE_DART)
		return paddr & APPLE_DART1_PADDR_MASK;

	/* format is APPLE_DART2 */
	pte = paddr >> APPLE_DART2_PADDR_SHIFT;
	pte &= APPLE_DART2_PADDR_MASK;

	return pte;
}

static phys_addr_t iopte_to_paddr(dart_iopte pte,
				  struct dart_io_pgtable *data)
{
	u64 paddr;

	if (data->iop.fmt == APPLE_DART)
		return pte & APPLE_DART1_PADDR_MASK;

	/* format is APPLE_DART2 */
	paddr = pte & APPLE_DART2_PADDR_MASK;
	paddr <<= APPLE_DART2_PADDR_SHIFT;

	return paddr;
}

static inline void dart_write_pte(dart_iopte *ptep, dart_iopte pte)
{
	WRITE_ONCE(*ptep, pte);
}

static inline dart_iopte dart_cmpxchg_pte(dart_iopte *ptep, dart_iopte old,
					  dart_iopte new)
{
	return cmpxchg64_relaxed(ptep, old, new);
}

static int dart_init_pte(struct dart_io_pgtable *data,
			 unsigned long iova, phys_addr_t paddr,
			 dart_iopte prot, int iommu_prot, int num_entries,
			 dart_iopte *leaf_table, int map_idx_start)
{
	dart_iopte *ptep = leaf_table + map_idx_start;
	int i;
	dart_iopte pte = prot;
	size_t sz = data->iop.cfg.pgsize_bitmap;

	for (i = 0; i < num_entries; i++)
		if (READ_ONCE(ptep[i]) & APPLE_DART_PTE_VALID) {
			/* We require an unmap first */
			WARN_ON(READ_ONCE(ptep[i]) & APPLE_DART_PTE_VALID);
			return -EEXIST;
		}

	/* subpage protection: always allow access to the entire page */
	pte |= FIELD_PREP(APPLE_DART_PTE_SUBPAGE_START, 0);
	pte |= FIELD_PREP(APPLE_DART_PTE_SUBPAGE_END, 0xfff);

	pte |= APPLE_DART_PTE_VALID;

	if (dart_gl2_mediated(data)) {
		bool allow_mmio = !!(iommu_prot & IOMMU_MMIO);
		int done = 0;

		while (done < num_entries) {
			u32 chunk = min_t(u32, num_entries - done,
					  APPLE_GL2_DART_MAX_RANGE);
			int ret;

			ret = apple_gl2_dma_dart_write_range(
				__pa(leaf_table), map_idx_start + done, chunk,
				pte | paddr_to_iopte(paddr + done * sz, data),
				sz, false, allow_mmio, NULL);
			if (ret) {
				while (done > 0) {
					u32 rb = min_t(u32, done,
						       APPLE_GL2_DART_MAX_RANGE);
					done -= rb;
					apple_gl2_dma_dart_write_range(
						__pa(leaf_table),
						map_idx_start + done, rb,
						0, 0, true, false, NULL);
				}
				return ret;
			}
			done += chunk;
		}
		return 0;
	}

	for (i = 0; i < num_entries; i++)
		dart_write_pte(&ptep[i],
			       pte | paddr_to_iopte(paddr + i * sz, data));

	return 0;
}

static dart_iopte dart_install_table(dart_iopte *table,
				     dart_iopte *parent_table, u32 parent_idx,
				     dart_iopte curr, int parent_dart_level,
				     struct dart_io_pgtable *data,
				     int *err_out)
{
	dart_iopte old, new;

	*err_out = 0;
	new = paddr_to_iopte(__pa(table), data) | APPLE_DART_PTE_VALID;

	/*
	 * Ensure the table itself is visible before its PTE can be.
	 * Whilst we could get away with cmpxchg64_release below, this
	 * doesn't have any ordering semantics when !CONFIG_SMP.
	 */
	dma_wmb();

	if (dart_gl2_mediated(data)) {
		u64 actual = 0;
		int ret;

		ret = apple_gl2_dma_dart_cmpxchg_entry(
			__pa(parent_table), parent_idx, curr, new,
			dart_monitor_level(parent_dart_level), false, &actual);
		if (ret == 0)
			return curr;
		if (ret == -EAGAIN)
			return (dart_iopte)actual;
		*err_out = ret;
		return 0;
	}

	old = dart_cmpxchg_pte(&parent_table[parent_idx], curr, new);

	return old;
}

static int dart_get_index(struct dart_io_pgtable *data, unsigned long iova, int level)
{
	return (iova >> (level * data->bits_per_level + ilog2(sizeof(dart_iopte)))) &
		((1 << data->bits_per_level) - 1);
}

static int dart_get_last_index(struct dart_io_pgtable *data, unsigned long iova)
{

	return (iova >> (data->bits_per_level + ilog2(sizeof(dart_iopte)))) &
		 ((1 << data->bits_per_level) - 1);
}

static bool dart_iova_valid(const struct dart_io_pgtable *data,
			    unsigned long iova)
{
	return iova < (1ULL << data->iop.cfg.ias);
}

static dart_iopte *dart_get_last(struct dart_io_pgtable *data, unsigned long iova)
{
	dart_iopte pte, *ptep;
	int level = data->levels;
	int tbl;

	if (!dart_iova_valid(data, iova))
		return NULL;

	tbl = dart_get_index(data, iova, level);
	if (tbl >= (1 << data->tbl_bits))
		return NULL;

	ptep = data->pgd[tbl];
	if (!ptep)
		return NULL;

	while (--level > 1) {
		ptep += dart_get_index(data, iova, level);
		pte = READ_ONCE(*ptep);

		/* Valid entry? */
		if (!pte)
			return NULL;

		/* Deref to get next level table */
		ptep = iopte_deref(pte, data);
	}

	return ptep;
}

static dart_iopte dart_prot_to_pte(struct dart_io_pgtable *data,
					   int prot)
{
	dart_iopte pte = 0;

	if (data->iop.fmt == APPLE_DART) {
		pte |= APPLE_DART1_PTE_PROT_SP_DIS;
		if (!(prot & IOMMU_WRITE))
			pte |= APPLE_DART1_PTE_PROT_NO_WRITE;
		if (!(prot & IOMMU_READ))
			pte |= APPLE_DART1_PTE_PROT_NO_READ;
	}
	if (data->iop.fmt == APPLE_DART2) {
		if (!(prot & IOMMU_WRITE))
			pte |= APPLE_DART2_PTE_PROT_NO_WRITE;
		if (!(prot & IOMMU_READ))
			pte |= APPLE_DART2_PTE_PROT_NO_READ;
		if (!(prot & IOMMU_CACHE))
			pte |= APPLE_DART2_PTE_PROT_NO_CACHE;
	}

	return pte;
}

static int dart_map_pages(struct io_pgtable_ops *ops, unsigned long iova,
			      phys_addr_t paddr, size_t pgsize, size_t pgcount,
			      int iommu_prot, gfp_t gfp, size_t *mapped)
{
	struct dart_io_pgtable *data = io_pgtable_ops_to_data(ops);
	struct io_pgtable_cfg *cfg = &data->iop.cfg;
	size_t tblsz = DART_GRANULE(data);
	size_t ias_entries, max_entries;
	int ret = 0, tbl, num_entries, map_idx_start;
	dart_iopte pte, *cptep, *ptep;
	dart_iopte prot;
	int level = data->levels;

	if (WARN_ON(pgsize != cfg->pgsize_bitmap))
		return -EINVAL;

	/* pgsize is the single page size, so a shift divides by it. */
	if (WARN_ON(paddr >> cfg->oas ||
		    pgcount > ((1ULL << cfg->oas) - paddr) >> __ffs(pgsize)))
		return -ERANGE;

	if (!(iommu_prot & (IOMMU_READ | IOMMU_WRITE)))
		return -EINVAL;

	if (!dart_iova_valid(data, iova))
		return -ENOMEM;

	tbl = dart_get_index(data, iova, level);

	if (tbl >= (1 << data->tbl_bits))
		return -ENOMEM;

	if (!pgcount)
		return 0;

	ptep = data->pgd[tbl];
	while (--level > 1) {
		u32 idx = dart_get_index(data, iova, level);
		dart_iopte *table_base = ptep;

		ptep = table_base + idx;
		pte = READ_ONCE(*ptep);

		/* no table present */
		if (!pte) {
			int install_err = 0;

			cptep = dart_alloc_table(data, tblsz, gfp,
						 level - 1, false);
			if (!cptep)
				return -ENOMEM;

			pte = dart_install_table(cptep, table_base, idx, 0,
						 level, data, &install_err);
			if (install_err) {
				dart_free_table(data, cptep, tblsz);
				return install_err;
			}
			if (pte)
				dart_free_table(data, cptep, tblsz);

			/* L2 table is present (now) */
			pte = READ_ONCE(*ptep);
		}

		ptep = iopte_deref(pte, data);
	}

	/* install a leaf entries into L2 table */
	prot = dart_prot_to_pte(data, iommu_prot);
	map_idx_start = dart_get_last_index(data, iova);
	ias_entries = ((1ULL << cfg->ias) - (iova & ~(pgsize - 1))) >> __ffs(pgsize);
	max_entries = min_t(size_t, DART_PTES_PER_TABLE(data) - map_idx_start,
			    ias_entries);
	num_entries = min_t(size_t, pgcount, max_entries);
	ret = dart_init_pte(data, iova, paddr, prot, iommu_prot, num_entries,
			    ptep, map_idx_start);
	if (!ret && mapped)
		*mapped += num_entries * pgsize;

	/*
	 * Synchronise all PTE updates for the new mapping before there's
	 * a chance for anything to kick off a table walk for the new iova.
	 */
	wmb();

	return ret;
}

/*
 * Clear a contiguous run of leaf DART PTEs via the GL2 monitor. The monitor's
 * deferred-TLBI quarantine table may be smaller than APPLE_GL2_DART_MAX_RANGE
 * (e.g. 64 vs 512) or filled by prior chunks / other DARTs, returning -EAGAIN
 * before mutating. Flush this domain's IOTLB on every -EAGAIN retry (up to a
 * bounded count), retrying the initial chunk once after the first flush and
 * then halving immediately down to 1 so 16 flushes cover 512 -> 1 as well as
 * 64 -> 1 without leaking DMA-pinned pages.
 */
#define DART_CLEAR_MAX_EAGAIN_FLUSHES	16

static int dart_clear_range_mediated(struct dart_io_pgtable *data,
				     dart_iopte *leaf_table, u32 start_idx,
				     u32 count, u32 *cleared_out)
{
	u32 max_chunk = apple_gl2_dma_dart_tlbi_cap();
	u32 done = 0;

	if (!max_chunk || max_chunk > APPLE_GL2_DART_MAX_RANGE)
		max_chunk = APPLE_GL2_DART_MAX_RANGE;

	while (done < count) {
		u32 chunk = min_t(u32, count - done, max_chunk);
		unsigned int flushes = 0;
		bool retried_initial = false;
		int rc;

		for (;;) {
			rc = apple_gl2_dma_dart_write_range(
				__pa(leaf_table), start_idx + done, chunk,
				0, 0, true, false, NULL);
			if (rc != -EAGAIN)
				break;
			if (flushes >= DART_CLEAR_MAX_EAGAIN_FLUSHES)
				break;
			io_pgtable_tlb_flush_all(&data->iop);
			flushes++;
			if (!retried_initial) {
				/* Retry initial chunk once after flushing quarantine. */
				retried_initial = true;
				continue;
			}
			if (chunk > 1)
				chunk >>= 1;
			else
				cpu_relax();
		}
		if (rc) {
			if (cleared_out)
				*cleared_out = done;
			return rc;
		}
		if (chunk < max_chunk && count - done > chunk)
			max_chunk = chunk;
		done += chunk;
	}
	if (cleared_out)
		*cleared_out = done;
	return 0;
}

static size_t dart_unmap_pages(struct io_pgtable_ops *ops, unsigned long iova,
				   size_t pgsize, size_t pgcount,
				   struct iommu_iotlb_gather *gather)
{
	struct dart_io_pgtable *data = io_pgtable_ops_to_data(ops);
	struct io_pgtable_cfg *cfg = &data->iop.cfg;
	size_t ias_entries, max_entries;
	int i = 0, num_entries, unmap_idx_start;
	dart_iopte pte, *ptep;

	if (WARN_ON(pgsize != cfg->pgsize_bitmap || !pgcount))
		return 0;

	ptep = dart_get_last(data, iova);

	/* Valid L2 IOPTE pointer? */
	if (WARN_ON(!ptep))
		return 0;

	unmap_idx_start = dart_get_last_index(data, iova);
	ias_entries = ((1ULL << cfg->ias) - (iova & ~(pgsize - 1))) >> __ffs(pgsize);
	max_entries = min_t(size_t, DART_PTES_PER_TABLE(data) - unmap_idx_start,
			    ias_entries);
	num_entries = min_t(size_t, pgcount, max_entries);

	if (dart_gl2_mediated(data)) {
		dart_iopte *leaf_table = ptep;
		u32 to_clear = 0, done = 0;
		int rc;

		while (to_clear < num_entries) {
			pte = READ_ONCE(leaf_table[unmap_idx_start + to_clear]);
			if (WARN_ON(!pte))
				break;
			to_clear++;
		}
		rc = dart_clear_range_mediated(data, leaf_table,
					       unmap_idx_start, to_clear,
					       &done);
		WARN_ON_ONCE(rc);
		for (i = 0; i < done; i++) {
			if (!iommu_iotlb_gather_queued(gather))
				io_pgtable_tlb_add_page(&data->iop, gather,
							iova + i * pgsize,
							pgsize);
		}
		return done * pgsize;
	}

	ptep += unmap_idx_start;
	while (i < num_entries) {
		pte = READ_ONCE(*ptep);
		if (WARN_ON(!pte))
			break;

		/* clear pte */
		dart_write_pte(ptep, 0);

		if (!iommu_iotlb_gather_queued(gather))
			io_pgtable_tlb_add_page(&data->iop, gather,
						iova + i * pgsize, pgsize);

		ptep++;
		i++;
	}

	return i * pgsize;
}

static phys_addr_t dart_iova_to_phys(struct io_pgtable_ops *ops,
					 unsigned long iova)
{
	struct dart_io_pgtable *data = io_pgtable_ops_to_data(ops);
	dart_iopte pte, *ptep;

	ptep = dart_get_last(data, iova);

	/* Valid L2 IOPTE pointer? */
	if (!ptep)
		return 0;

	ptep += dart_get_last_index(data, iova);

	pte = READ_ONCE(*ptep);
	/* Found translation */
	if (pte) {
		iova &= (data->iop.cfg.pgsize_bitmap - 1);
		return iopte_to_paddr(pte, data) | iova;
	}

	/* Ran out of page tables to walk */
	return 0;
}

static struct dart_io_pgtable *
dart_alloc_pgtable(struct io_pgtable_cfg *cfg)
{
	struct dart_io_pgtable *data;
	int levels, max_tbl_bits, tbl_bits, bits_per_level, va_bits, pg_shift;

	/*
	 * Old 4K page DARTs can use up to 4 top-level tables.
	 * Newer ones only ever use a maximum of 1.
	 */
	if (cfg->pgsize_bitmap == SZ_4K)
		max_tbl_bits = DART_MAX_TABLE_BITS;
	else
		max_tbl_bits = 0;

	pg_shift = __ffs(cfg->pgsize_bitmap);
	bits_per_level = pg_shift - ilog2(sizeof(dart_iopte));

	if (cfg->ias <= pg_shift)
		return NULL;

	va_bits = cfg->ias - pg_shift;

	levels = max_t(int, 2, (va_bits - max_tbl_bits + bits_per_level - 1) / bits_per_level);

	if (levels > (DART_MAX_LEVELS - 1))
		return NULL;

	tbl_bits = max_t(int, 0, va_bits - (bits_per_level * levels));

	if (tbl_bits > max_tbl_bits)
		return NULL;

	data = kzalloc_obj(*data);
	if (!data)
		return NULL;

	data->levels = levels + 1; /* Table level counts as one level */
	data->tbl_bits = tbl_bits;
	data->bits_per_level = bits_per_level;

	data->iop.ops = (struct io_pgtable_ops) {
		.map_pages	= dart_map_pages,
		.unmap_pages	= dart_unmap_pages,
		.iova_to_phys	= dart_iova_to_phys,
	};

	return data;
}

static struct io_pgtable *
apple_dart_alloc_pgtable_fmt(struct io_pgtable_cfg *cfg, void *cookie,
			     enum io_pgtable_fmt fmt)
{
	struct dart_io_pgtable *data;
	int i;

	if (!cfg->coherent_walk)
		return NULL;

	if (fmt == APPLE_DART) {
		if (cfg->oas != 36)
			return NULL;
		if (cfg->pgsize_bitmap != SZ_4K && cfg->pgsize_bitmap != SZ_16K)
			return NULL;
	} else {
		if (cfg->oas != 36 && cfg->oas != 42)
			return NULL;
		if (cfg->pgsize_bitmap != SZ_16K)
			return NULL;
	}

	if (cfg->quirks & ~IO_PGTABLE_QUIRK_MEDIATED_TABLES)
		return NULL;

	if (cfg->ias > cfg->oas)
		return NULL;

	data = dart_alloc_pgtable(cfg);
	if (!data)
		return NULL;

	data->iop.fmt = fmt;
	data->iop.cookie = cookie;
	data->iop.cfg = *cfg;

	cfg->apple_dart_cfg.n_ttbrs = 1 << data->tbl_bits;
	cfg->apple_dart_cfg.n_levels = data->levels;

	for (i = 0; i < cfg->apple_dart_cfg.n_ttbrs; ++i) {
		data->pgd[i] = dart_alloc_table(data, DART_GRANULE(data),
						GFP_KERNEL, data->levels - 1,
						true);
		if (!data->pgd[i])
			goto out_free_data;
		cfg->apple_dart_cfg.ttbr[i] = data->pgd[i];
	}

	return &data->iop;

out_free_data:
	while (--i >= 0)
		dart_free_table(data, data->pgd[i], DART_GRANULE(data));
	kfree(data);
	return NULL;
}

static struct io_pgtable *
apple_dart_alloc_pgtable(struct io_pgtable_cfg *cfg, void *cookie)
{
	return apple_dart_alloc_pgtable_fmt(cfg, cookie, APPLE_DART);
}

static struct io_pgtable *
apple_dart2_alloc_pgtable(struct io_pgtable_cfg *cfg, void *cookie)
{
	return apple_dart_alloc_pgtable_fmt(cfg, cookie, APPLE_DART2);
}

static void apple_dart_free_pgtables(struct dart_io_pgtable *data, dart_iopte *ptep, int level)
{
	dart_iopte *start = ptep;
	size_t n_entries = DART_PTES_PER_TABLE(data);

	if (level > 1) {
		size_t idx;

		for (idx = 0; idx < n_entries; idx++) {
			dart_iopte pte = READ_ONCE(start[idx]);

			if (pte) {
				dart_iopte *child = iopte_deref(pte, data);

				if (dart_gl2_mediated(data)) {
					int rc = apple_gl2_dma_dart_write_entry(
						__pa(start), idx, 0,
						dart_monitor_level(level),
						false);
					if (rc == -EAGAIN) {
						io_pgtable_tlb_flush_all(&data->iop);
						rc = apple_gl2_dma_dart_write_entry(
							__pa(start), idx, 0,
							dart_monitor_level(level),
							false);
					}
					WARN_ON_ONCE(rc);
				}
				apple_dart_free_pgtables(data, child, level - 1);
			}
		}
	} else if (dart_gl2_mediated(data)) {
		WARN_ON_ONCE(dart_clear_range_mediated(data, start, 0,
						       n_entries, NULL));
	}
	dart_free_table(data, start, DART_GRANULE(data));
}

static void apple_dart_free_pgtable(struct io_pgtable *iop)
{
	struct dart_io_pgtable *data = io_pgtable_to_data(iop);
	int i;

	for (i = 0; i < (1 << data->tbl_bits) && data->pgd[i]; ++i)
		apple_dart_free_pgtables(data, data->pgd[i], data->levels - 1);

	kfree(data);
}

struct io_pgtable_init_fns io_pgtable_apple_dart_init_fns = {
	.alloc	= apple_dart_alloc_pgtable,
	.free	= apple_dart_free_pgtable,
	.caps	= IO_PGTABLE_CAP_CUSTOM_ALLOCATOR,
};

struct io_pgtable_init_fns io_pgtable_apple_dart2_init_fns = {
	.alloc	= apple_dart2_alloc_pgtable,
	.free	= apple_dart_free_pgtable,
	.caps	= IO_PGTABLE_CAP_CUSTOM_ALLOCATOR,
};

#if IS_ENABLED(CONFIG_IOMMU_IO_PGTABLE_DART_KUNIT_TEST)
#include "io-pgtable-dart-test.c"
#endif
