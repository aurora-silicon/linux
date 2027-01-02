// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;
typedef uint32_t u32;

#define PAGE_SIZE TEST_PAGE_SIZE
#define SZ_4K (4ULL * 1024)
#define SZ_64K (64ULL * 1024)
#define SZ_1M (1024ULL * 1024)
#define SZ_2M (2ULL * 1024 * 1024)
#define SZ_4M (4ULL * 1024 * 1024)
#define SZ_8M (8ULL * 1024 * 1024)

#define MAX_PREEMPTDISABLE_TRANSFER SZ_8M
#define MAX_CCS_LIMITED_TRANSFER SZ_4M

#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))
#define max_t(type, a, b) ((type)(a) > (type)(b) ? (type)(a) : (type)(b))
#define round_down(x, y) ((x) & ~((u64)(y) - 1))
#define IS_ALIGNED(x, a) (((x) & ((u64)(a) - 1)) == 0)

__attribute__((unused))
static u64 roundup_pow_of_two(u64 v)
{
	u64 p = 1;

	while (p < v)
		p <<= 1;
	return p;
}

struct xe_device {
	bool is_dgfx;
	bool has_flat_ccs;
	bool needs_ccs_emit;
	u64 ccs_ratio;
};

struct xe_tile {
	struct xe_device *xe;
};

struct xe_migrate {
	struct xe_tile *tile;
	u64 min_chunk_size;
};

struct xe_res_cursor {
	u64 size;
	u64 remaining;
	u32 mem_type;
};

#define IS_DGFX(xe) ((xe)->is_dgfx)

static struct xe_device *tile_to_xe(struct xe_tile *tile)
{
	return tile->xe;
}

static bool xe_device_has_flat_ccs(struct xe_device *xe)
{
	return xe->has_flat_ccs;
}

__attribute__((unused))
static bool xe_migrate_needs_ccs_emit(struct xe_device *xe)
{
	return xe->needs_ccs_emit;
}

static u64 xe_device_ccs_bytes(struct xe_device *xe, u64 size)
{
	return size / xe->ccs_ratio;
}

static bool mem_type_is_vram(u32 mem_type)
{
	return mem_type == 1;
}

#include "extracted.h"

static void verify_eviction_ccs_alignment(struct xe_device *xe, u64 total_size,
					  u64 vram_block_size)
{
	struct xe_tile tile = { .xe = xe };
	struct xe_migrate m = {
		.tile = &tile,
		.min_chunk_size = xe_migrate_min_chunk_size(xe),
	};
	struct xe_res_cursor vram_cur = {
		.size = vram_block_size,
		.remaining = total_size,
		.mem_type = 1,
	};
	u64 ccs_start = 0;

	while (vram_cur.remaining) {
		u64 chunk = xe_migrate_res_sizes(&m, &vram_cur);

		assert(chunk > 0);
		assert(chunk <= vram_cur.remaining);
		assert(IS_ALIGNED(ccs_start, PAGE_SIZE));

		ccs_start += xe_device_ccs_bytes(xe, chunk);
		vram_cur.remaining -= chunk;
		if (vram_cur.size > chunk)
			vram_cur.size -= chunk;
		else
			vram_cur.size = vram_block_size < vram_cur.remaining ?
					vram_block_size : vram_cur.remaining;
	}
}

int main(void)
{
	/* DG2 (256:1 CCS ratio): 1 MiB at 4K, 4 MiB at 16K. */
	struct xe_device dg2 = {
		.is_dgfx = true,
		.has_flat_ccs = true,
		.needs_ccs_emit = true,
		.ccs_ratio = 256,
	};
	assert(xe_migrate_min_chunk_size(&dg2) == (u64)PAGE_SIZE * 256);
	assert(xe_migrate_min_chunk_size(&dg2) <= MAX_PREEMPTDISABLE_TRANSFER);
	/* 6 MiB BO in 2 MiB VRAM blocks: triggers multiple passes & ccs_it advances. */
	verify_eviction_ccs_alignment(&dg2, 6 * SZ_1M, SZ_2M);
	/* 12 MiB BO in 1 MiB VRAM blocks (fragmented): must stay PAGE_SIZE-aligned. */
	verify_eviction_ccs_alignment(&dg2, 12 * SZ_1M, SZ_1M);
	/* 10 MiB BO in 5 MiB VRAM block: non-power-of-two block rounds down to min_chunk. */
	verify_eviction_ccs_alignment(&dg2, 10 * SZ_1M, 5 * SZ_1M);

	/* Xe2 dGPU (512:1 CCS ratio): 2 MiB at 4K, 8 MiB at 16K. */
	struct xe_device xe2 = {
		.is_dgfx = true,
		.has_flat_ccs = true,
		.needs_ccs_emit = true,
		.ccs_ratio = 512,
	};
	assert(xe_migrate_min_chunk_size(&xe2) == (u64)PAGE_SIZE * 512);
	assert(xe_migrate_min_chunk_size(&xe2) <= MAX_PREEMPTDISABLE_TRANSFER);
	verify_eviction_ccs_alignment(&xe2, 12 * SZ_1M, 6 * SZ_1M);

	/* Non-power-of-two CCS ratio exercises roundup_pow_of_two(). */
	struct xe_device odd_ccs = {
		.is_dgfx = true,
		.has_flat_ccs = true,
		.needs_ccs_emit = true,
		.ccs_ratio = 384, /* 64K / 384 = 170 -> 16K*64K/170 = 6316128 -> 8 MiB */
	};
	u64 odd_chunk = xe_migrate_min_chunk_size(&odd_ccs);

	assert((odd_chunk & (odd_chunk - 1)) == 0);
	assert(odd_chunk >= (u64)PAGE_SIZE * 384);

	/* Non-CCS dGPU keeps SZ_64K minimum chunk size. */
	struct xe_device no_ccs = {
		.is_dgfx = true,
		.has_flat_ccs = false,
		.needs_ccs_emit = false,
		.ccs_ratio = 256,
	};
	assert(xe_migrate_min_chunk_size(&no_ccs) == SZ_64K);

	printf("xe-migrate-ccs-chunk (PAGE_SIZE=%lu): PASS\n", (unsigned long)PAGE_SIZE);
	return 0;
}
