// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef unsigned long pgoff_t;

#define likely(x) (x)
#define unlikely(x) (x)
#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define round_down(x, y) ((x) & ~((y) - 1))

#define XE_VMA_PTE_4K (1ULL << 0)
#define XE_VMA_PTE_64K (1ULL << 1)
#define XE_VMA_PTE_COMPACT (1ULL << 2)
#define XE_PTE_PS64 (1ULL << 3)
#define XE_PDE_64K (1ULL << 4)

#define XE_COH_NONE 1
#define XE_COH_1WAY 2
#define XE_COH_2WAY 3

enum xe_cache_level {
	XE_CACHE_NONE,
	XE_CACHE_WT,
	XE_CACHE_WB,
};

enum ttm_caching {
	ttm_uncached,
	ttm_write_combined,
	ttm_cached,
};

enum page_walk_action {
	ACTION_SUBTREE,
	ACTION_CONTINUE,
};

struct xe_pat_table_entry {
	u32 value;
	u16 coh_mode;
};

struct xe_device {
	struct {
		bool is_dgfx;
		u16 graphics_verx100;
	} info;
	struct {
		const struct xe_pat_table_entry *table;
		u16 idx[4];
	} pat;
};

#define IS_DGFX(xe) ((xe)->info.is_dgfx)
#define GRAPHICS_VERx100(xe) ((xe)->info.graphics_verx100)
static inline bool xe_warn_on_impl(bool cond)
{
	return cond;
}
#define XE_WARN_ON(cond) xe_warn_on_impl(!!(cond))

static inline u16 xe_pat_index_get_coh_mode(struct xe_device *xe, u16 pat_index)
{
	return xe->pat.table[pat_index].coh_mode;
}

static inline u16 xe_cache_pat_idx(struct xe_device *xe, enum xe_cache_level mode)
{
	return xe->pat.idx[mode];
}

struct ttm_tt {
	enum ttm_caching caching;
};

struct xe_bo {
	struct {
		struct ttm_tt *ttm;
	} ttm;
	bool purged;
};

struct xe_vma {
	struct xe_bo *bo;
	bool is_null;
	struct {
		u16 pat_index;
	} attr;
	struct {
		u64 flags;
	} gpuva;
};

struct xe_res_cursor {
	u64 dma;
	bool is_vram;
};

struct xe_tile {
	struct xe_device *xe;
};

struct xe_pt_ops {
	u64 (*pte_encode_vma)(u64 pte, struct xe_vma *vma, u16 pat_index, u32 pt_level);
	u64 (*pde_encode_bo)(struct xe_bo *bo, u64 bo_offset);
};

struct xe_vm {
	struct xe_device *xe;
	const struct xe_pt_ops *pt_ops;
};

struct xe_ptw {
	int dummy;
};

struct xe_pt {
	struct xe_ptw base;
	struct xe_bo *bo;
	bool is_compact;
};

struct xe_pt_walk {
	const u64 *shifts;
};

struct xe_pt_stage_bind_walk {
	struct xe_pt_walk base;
	struct xe_vm *vm;
	struct xe_tile *tile;
	struct xe_vma *vma;
	struct xe_res_cursor *curs;
	u64 dma_offset;
	u64 va_curs_start;
	u64 l0_end_addr;
	u64 default_vram_pte;
	u64 default_system_pte;
	bool clear_pt;
	bool needs_64K;
};

static const u64 xe_normal_pt_shifts[] = {12, 21, 30, 39, 48};
static const u64 xe_compact_pt_shifts[] = {16, 21, 30, 39, 48};

static u16 g_last_encoded_pat;
static u64 g_last_inserted_pte;

static struct xe_device *tile_to_xe(struct xe_tile *tile)
{
	return tile->xe;
}

static struct xe_bo *xe_vma_bo(struct xe_vma *vma)
{
	return vma->bo;
}

static bool xe_vma_is_null(struct xe_vma *vma)
{
	return vma->is_null;
}

static bool xe_bo_is_purged(struct xe_bo *bo)
{
	return bo->purged;
}

static bool xe_res_is_vram(struct xe_res_cursor *curs)
{
	return curs->is_vram;
}

static u64 xe_res_dma(struct xe_res_cursor *curs)
{
	return curs->dma;
}

static void xe_res_next(struct xe_res_cursor *curs, u64 size)
{
	curs->dma += size;
}

static bool xe_pt_exact_leaf_required_but_invalid(u64 addr, u64 next,
						  unsigned int level,
						  struct xe_pt_stage_bind_walk *xe_walk)
{
	(void)addr;
	(void)next;
	(void)level;
	(void)xe_walk;
	return false;
}

static bool xe_pt_huge_leaf_allowed(u64 addr, u64 next, unsigned int level,
				    struct xe_pt_stage_bind_walk *xe_walk)
{
	(void)addr;
	(void)next;
	(void)level;
	(void)xe_walk;
	return false;
}

static bool xe_pt_is_pte_ps64K(u64 addr, u64 next,
			       struct xe_pt_stage_bind_walk *xe_walk)
{
	(void)addr;
	(void)next;
	(void)xe_walk;
	return false;
}

static int xe_pt_insert_entry(struct xe_pt_stage_bind_walk *xe_walk,
			      struct xe_pt *xe_parent, pgoff_t offset,
			      struct xe_pt *xe_child, u64 pte)
{
	(void)xe_walk;
	(void)xe_parent;
	(void)offset;
	(void)xe_child;
	g_last_inserted_pte = pte;
	return 0;
}

static bool xe_pt_covers(u64 addr, u64 next, unsigned int level,
			 struct xe_pt_walk *walk)
{
	(void)addr;
	(void)next;
	(void)level;
	(void)walk;
	return false;
}

static void *xe_vm_validation_exec(struct xe_vm *vm)
{
	(void)vm;
	return NULL;
}

static struct xe_pt *xe_pt_create(struct xe_vm *vm, struct xe_tile *tile,
				  unsigned int level, void *exec)
{
	(void)vm;
	(void)tile;
	(void)level;
	(void)exec;
	return NULL;
}

static bool IS_ERR(const void *ptr)
{
	(void)ptr;
	return false;
}

static int PTR_ERR(const void *ptr)
{
	(void)ptr;
	return 0;
}

static void xe_pt_set_addr(struct xe_pt *pt, u64 addr)
{
	(void)pt;
	(void)addr;
}

static void xe_pt_populate_empty(struct xe_tile *tile, struct xe_vm *vm,
				 struct xe_pt *pt)
{
	(void)tile;
	(void)vm;
	(void)pt;
}

static bool xe_pt_scan_64K(u64 addr, u64 next,
			   struct xe_pt_stage_bind_walk *xe_walk)
{
	(void)addr;
	(void)next;
	(void)xe_walk;
	return false;
}

static u64 test_pte_encode_vma(u64 pte, struct xe_vma *vma, u16 pat_index,
			       u32 pt_level)
{
	(void)vma;
	(void)pt_level;
	g_last_encoded_pat = pat_index;
	return pte | ((u64)pat_index << 56);
}

static u64 test_pde_encode_bo(struct xe_bo *bo, u64 bo_offset)
{
	(void)bo;
	(void)bo_offset;
	return 0;
}

static const struct xe_pt_ops test_pt_ops = {
	.pte_encode_vma = test_pte_encode_vma,
	.pde_encode_bo = test_pde_encode_bo,
};

#include "extracted.h"

static u16 run_stage_bind(struct xe_device *xe, struct xe_bo *bo,
			  bool is_null, bool is_vram, u16 pat_index)
{
	struct xe_tile tile = { .xe = xe };
	struct xe_vm vm = { .xe = xe, .pt_ops = &test_pt_ops };
	struct xe_vma vma = {
		.bo = bo,
		.is_null = is_null,
		.attr = { .pat_index = pat_index },
	};
	struct xe_res_cursor curs = {
		.dma = 0x100000,
		.is_vram = is_vram,
	};
	struct xe_pt parent = { .is_compact = false };
	struct xe_pt_stage_bind_walk walk = {
		.base = { .shifts = xe_normal_pt_shifts },
		.vm = &vm,
		.tile = &tile,
		.vma = &vma,
		.curs = &curs,
		.va_curs_start = 0x1000,
	};
	struct xe_ptw *child = NULL;
	enum page_walk_action action = ACTION_SUBTREE;
	int ret;

	g_last_encoded_pat = 0xffff;
	g_last_inserted_pte = 0;

	ret = xe_pt_stage_bind_entry(&parent.base, 0, 0, 0x1000, 0x2000,
				     &child, &action, &walk.base);
	assert(ret == 0);
	assert(action == ACTION_CONTINUE);
	return g_last_encoded_pat;
}

int main(void)
{
	static const struct xe_pat_table_entry dg2_pat[] = {
		[0] = { 3, XE_COH_1WAY },
		[1] = { 1, XE_COH_NONE },
		[2] = { 2, XE_COH_NONE },
		[3] = { 0, XE_COH_NONE },
	};
	static const struct xe_pat_table_entry bmg_pat[] = {
		[0] = { 0, XE_COH_NONE },
		[1] = { 2, XE_COH_1WAY },
		[2] = { 3, XE_COH_2WAY },
		[3] = { 0x30, XE_COH_NONE },
	};
	struct xe_device dg2 = {
		.info = { .is_dgfx = true, .graphics_verx100 = 1255 },
		.pat = { .table = dg2_pat, .idx = { [XE_CACHE_NONE] = 3, [XE_CACHE_WT] = 2, [XE_CACHE_WB] = 0 } },
	};
	struct xe_device igpu = {
		.info = { .is_dgfx = false, .graphics_verx100 = 1200 },
		.pat = { .table = dg2_pat, .idx = { [XE_CACHE_NONE] = 3, [XE_CACHE_WT] = 2, [XE_CACHE_WB] = 0 } },
	};
	struct xe_device bmg = {
		.info = { .is_dgfx = true, .graphics_verx100 = 2001 },
		.pat = { .table = bmg_pat, .idx = { [XE_CACHE_NONE] = 3, [XE_CACHE_WT] = 0, [XE_CACHE_WB] = 2 } },
	};
	struct ttm_tt tt_wb = { .caching = ttm_cached };
	struct ttm_tt tt_wc = { .caching = ttm_write_combined };
	struct xe_bo bo_wb = { .ttm = { .ttm = &tt_wb }, .purged = false };
	struct xe_bo bo_wc = { .ttm = { .ttm = &tt_wc }, .purged = false };
	struct xe_bo bo_purged = { .ttm = { .ttm = &tt_wb }, .purged = true };

	/* 1. DGFX (DG2) SMEM with overridden CPU WB + PAT[1] (XE_COH_NONE) -> promoted to PAT[0] (XE_CACHE_WB) */
	assert(run_stage_bind(&dg2, &bo_wb, false, false, 1) == 0);
	assert(run_stage_bind(&dg2, &bo_wb, false, false, 3) == 0);

	/* 2. DGFX (DG2) VRAM keeps requested PAT[1] even if ttm is cached */
	assert(run_stage_bind(&dg2, &bo_wb, false, true, 1) == 1);

	/* 3. DGFX (DG2) SMEM on non-coherent host (ttm_write_combined) is also promoted to PAT[0] (XE_CACHE_WB) */
	assert(run_stage_bind(&dg2, &bo_wc, false, false, 1) == 0);
	assert(run_stage_bind(&dg2, &bo_wc, false, true, 1) == 1);

	/* 4. iGPU keeps requested PAT[1] untouched */
	assert(run_stage_bind(&igpu, &bo_wb, false, false, 1) == 1);

	/* 5. DGFX null / purged / non-BO VMAs keep requested PAT untouched */
	assert(run_stage_bind(&dg2, &bo_purged, false, false, 1) == 1);
	assert(run_stage_bind(&dg2, NULL, true, false, 1) == 1);
	assert(run_stage_bind(&dg2, NULL, false, false, 1) == 1);

	/* 6. DGFX (Xe2/BMG): XE_COH_NONE promoted to PAT[2] (XE_CACHE_WB), but XE_COH_1WAY PAT[1] preserved */
	assert(run_stage_bind(&bmg, &bo_wb, false, false, 0) == 2);
	assert(run_stage_bind(&bmg, &bo_wc, false, false, 0) == 2);
	assert(run_stage_bind(&bmg, &bo_wb, false, false, 1) == 1);
	assert(run_stage_bind(&bmg, &bo_wb, false, true, 0) == 0);

	printf("xe-dgfx-smem-pat: PASS (12/12 assertions)\n");
	return 0;
}
