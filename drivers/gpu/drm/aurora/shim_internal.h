/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared by the C shim files of drm_aurora. Nothing here is exported. The Rust
 * side declares the aurora_shim_*() functions itself, in shim.rs and sleep.rs.
 */
#ifndef DRM_AURORA_SHIM_INTERNAL_H
#define DRM_AURORA_SHIM_INTERNAL_H

#include <linux/atomic.h>
#include <linux/compiler.h>
#include <linux/types.h>

#ifdef CONFIG_ARM64
#include <asm/cpufeature.h>
#include <asm/sysreg.h>
#else
#include <asm/barrier.h>
#endif

struct apple_mbox;
struct apple_rtkit;
struct aurora_sg_cursor;
struct aurora_sg_seek_cache;
struct cpumask;
struct device;
struct dma_fence;
struct drm_device;
struct drm_file;
struct drm_gem_object;
struct drm_syncobj;
struct mm_struct;
struct page;
struct platform_device;
struct sg_table;

#ifdef CONFIG_ARM64
extern size_t aurora_dcache_stride_cached;

static inline size_t aurora_dcache_line_size(void)
{
	size_t stride = READ_ONCE(aurora_dcache_stride_cached);

	if (unlikely(!stride)) {
		u64 ctr = read_sanitised_ftr_reg(SYS_CTR_EL0);

		stride = 4UL << SYS_FIELD_GET(CTR_EL0, DminLine, ctr);
		WRITE_ONCE(aurora_dcache_stride_cached, stride);
	}
	return stride;
}

static inline void aurora_dsb_sy(void)
{
	asm volatile("dsb sy" : : : "memory");
}

static inline void aurora_clean_range_nodsb(const void *addr, size_t len)
{
	size_t stride = aurora_dcache_line_size();
	uintptr_t p = (uintptr_t)addr & ~(stride - 1);
	uintptr_t end = (uintptr_t)addr + len;

	if (!len)
		return;
	for (; p < end; p += stride)
		asm volatile("dc cvac, %0" : : "r"(p) : "memory");
}

static inline void aurora_clean_range(const void *addr, size_t len)
{
	aurora_clean_range_nodsb(addr, len);
	aurora_dsb_sy();
}
#else
static inline void aurora_clean_range(const void *addr, size_t len) {}
/* Non-ARM64 full barrier fallback. */
static inline void aurora_dsb_sy(void) { smp_mb(); }
#endif

/* shim_mem.c: mappings, DMA and firmware memory, cache and TLB maintenance, userptr, SG cursors */
void *aurora_shim_memremap(u64 phys, size_t size, bool is_wb);
void aurora_shim_mem_unmap(void *cpu, bool is_wb);
void *aurora_shim_ioremap_res(struct platform_device *pdev, int idx,
			      const char *name, u64 *phys_out, u64 *size_out);
void aurora_shim_iounmap(void *base);
void *aurora_shim_dma_alloc(struct device *dev, size_t size, u64 *dma_out);
void *aurora_shim_pt_alloc(struct device *dev, u64 *dma_out);
void aurora_shim_dma_free(struct device *dev, size_t size, void *cpu, u64 dma);
void *aurora_shim_mem_new(struct device *dev, size_t nr_pages,
			  unsigned int flags);
unsigned int aurora_shim_mem_chunk_gfp_bits(unsigned int order, bool account);
int aurora_shim_mem_add_chunk(void *handle, unsigned int order);
int aurora_shim_mem_finish(void *handle, u64 *pages_out, size_t max_pages,
			   void **cpu_out);
int aurora_shim_mem_write(void *handle, size_t off, const void *src,
			  size_t len);
long aurora_shim_mem_live(void);
void aurora_shim_fw_free(void *handle);
void *aurora_shim_gem_vmap(struct drm_gem_object *obj, void **cookie_out);
void aurora_shim_gem_vunmap(struct drm_gem_object *obj, void *cookie);
void aurora_shim_clean_range(const void *addr, size_t len);
void aurora_shim_clean_range_nodsb(const void *addr, size_t len);
void aurora_shim_flush_inval_range(const void *addr, size_t len);
void aurora_shim_dsb_sy(void);
void aurora_shim_dsb_ld(void);
void *aurora_shim_memcg_get(void);
void aurora_shim_memcg_put(void *memcg);
void *aurora_shim_memcg_enter(void *memcg);
void aurora_shim_memcg_leave(void *old);
void *aurora_shim_memcg_active(void);
void aurora_shim_tlbi_vmalle1os(void);
void aurora_shim_tlbi_aside1os(u32 asid);
void aurora_shim_tlbi_rvae1os_range_nodsb(u32 asid, u64 va, u64 size);
void aurora_shim_tlbi_pages_nodsb(u32 asid, u64 va, u64 size);
void aurora_shim_zero_wc(void *ptr, size_t len);
u64 aurora_shim_sys_ram_bytes(void);
u64 aurora_shim_available_bytes(void);
void aurora_shim_mem_headroom(u64 *avail_out, u64 *swap_free_out,
			      u64 *evictable_anon_out);
int aurora_shim_userptr_pin(struct device *dev, u64 userptr, u64 size,
			    bool readonly, struct page ***pages_out,
			    unsigned long *nr_pages_out,
			    unsigned long *file_pages_out,
			    struct sg_table **sgt_out,
			    struct mm_struct **mm_out,
			    void **frags_out);
void aurora_shim_userptr_unpin(struct device *dev, struct page **pages,
			       unsigned long nr_pages,
			       unsigned long file_pages, struct sg_table *sgt,
			       bool readonly, struct mm_struct *mm,
			       void *frags);
int aurora_shim_userptr_headroom_selftest(void);
int aurora_shim_sg_cursor_init(struct aurora_sg_cursor *c, struct sg_table *sgt,
			       size_t start, size_t count);
int aurora_shim_sg_cursor_init_indexed(struct aurora_sg_cursor *c,
				       struct aurora_sg_seek_cache *cache,
				       struct sg_table *sgt, u64 backing_gen,
				       size_t start, size_t count);
void aurora_shim_sg_seek_cache_free(struct aurora_sg_seek_cache *cache);
void aurora_shim_sg_cursor_fill(struct aurora_sg_cursor *c, u64 *out, size_t n);
int aurora_shim_sg_cursor_selftest(void);
int aurora_shim_sg_seek_index_selftest(void);
void aurora_shim_gem_set_ro_mmap(struct drm_gem_object *obj);
int aurora_shim_vma_allow(struct drm_gem_object *obj, struct drm_file *file);
void aurora_shim_vma_revoke(struct drm_gem_object *obj, struct drm_file *file);
bool aurora_shim_uat_cont_enabled(void);
void aurora_shim_uat_stat_add(u32 id, s64 delta);
s64 aurora_shim_uat_stat_get(u32 id);
void aurora_shim_huge_mnt_create(struct drm_device *ddev);

#endif /* DRM_AURORA_SHIM_INTERNAL_H */
