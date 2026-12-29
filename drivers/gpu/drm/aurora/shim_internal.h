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

#include "sleep.h"

struct apple_mbox;
struct apple_rtkit;
struct aurora_adt_gpu_classic;
struct aurora_clpc_ctx;
struct aurora_pm_ctx;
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

/*
 * Host waiters on compute-only fences, in shim_fence.c. The effort code reads
 * them with a barrier that pairs with aurora_out_enable_signaling().
 */
extern atomic_t aurora_out_compute_waiters;
extern atomic64_t aurora_out_compute_waits;

/* Set while the active context runs below full effort, in shim_clpc.c. */
extern atomic_t aurora_m5_below_full;

void __aurora_clpc_boost_for_waiter(void);

/* Runs under dma_fence->lock for each compute wait, so the usual case is inline. */
static inline void aurora_clpc_boost_for_waiter(void)
{
	if (likely(!atomic_read(&aurora_m5_below_full)))
		return;
	__aurora_clpc_boost_for_waiter();
}

bool aurora_max_capacity_cpus(struct cpumask *mask);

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

/* shim.c: RTKit, mailbox, display, timer, sysfs and module glue */
bool aurora_shim_cond_resched_or_fatal(void);
struct apple_mbox *aurora_shim_mbox_get(struct device *dev, int idx);
int aurora_shim_mbox_check_lifecycle(struct device *dev, int idx);
int aurora_shim_mbox_start_cpu(struct apple_mbox *mbox);
bool aurora_shim_mbox_stop_cpu(struct apple_mbox *mbox);
int aurora_shim_psd_set(struct device *dev, const char *name, u32 target);
int aurora_shim_rtkit_boot_with_log(struct apple_rtkit *rtk, u64 log_msg,
				    const atomic_t *shmem_ready,
				    const atomic_t *crashed);
int aurora_shim_display_prepare(struct device *dev, const char *compat);
u64 aurora_shim_timer_freq(void);
u64 aurora_shim_timer_counter(void);
u64 aurora_shim_coarse_now_ns(void);
int aurora_shim_rtkit_set_rx_util_min(struct apple_rtkit *rtk, int util_min);
void aurora_shim_save_crash_log(struct device *dev, const void *log,
				size_t size);
bool aurora_shim_module_try_get(void);
void aurora_shim_warn_render_target(struct device *dev, int err, u32 width,
				    u32 height, u32 layers, u32 samples,
				    u32 utile_w, u32 utile_h, u64 tilemap,
				    u64 record, u64 tpc, u64 need, u64 avail);
int aurora_shim_classic_vertex_clustering(void);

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

/* shim_fence.c: output fences, timelines, backlogs and progress fences */
bool aurora_shim_fence_is_signaled(struct dma_fence *fence);
int aurora_shim_fence_leaves(struct dma_fence *head, struct dma_fence **out,
			     int capacity);
void *aurora_shim_out_alloc(void);
void aurora_shim_out_free(void *prealloc);
struct dma_fence *aurora_shim_out_init(void *prealloc, int error);
void aurora_shim_out_resolve(struct dma_fence *fence,
			     struct dma_fence *const *in, u32 count, int error);
struct dma_fence *aurora_shim_out_arm(void *prealloc,
				      struct dma_fence *const *in, u32 count,
				      int error);
struct dma_fence *aurora_shim_out_arm_exported(void *prealloc,
					       struct dma_fence *const *in,
					       u32 count, int error,
					       bool compute_only);
void aurora_shim_out_mark_exported(struct dma_fence *fence, bool compute_only);
void aurora_shim_out_waiters(u32 *waiters_out, u64 *waits_out);
void aurora_shim_out_compute_waiters(u32 *waiters_out, u64 *waits_out);
void aurora_shim_out_keep(struct dma_fence *fence, u32 vm, u64 backlog,
			  u64 seq);
struct dma_fence *aurora_shim_out_published(struct dma_fence *fence, u32 vm);
void *aurora_shim_timeline_alloc(u64 *completed_ptr);
void aurora_shim_timeline_detach(void *timeline);
void *aurora_shim_timeline_node_alloc(void);
void aurora_shim_timeline_node_free(void *node);
void aurora_shim_timeline_arm_syncobj(void *timeline, void *node,
				      struct drm_syncobj *syncobj,
				      struct dma_fence *chain_fence,
				      struct dma_fence *cb_fence, u64 point);
struct dma_fence *aurora_shim_timeline_scope_prev(void *timeline,
						  struct dma_fence *prev);
void *aurora_shim_backlog_pool_alloc(void);
void aurora_shim_backlog_pool_destroy(void *pool_ptr);
void *aurora_shim_backlog_alloc_pooled(void *pool_ptr, void (*fn)(void *),
				       void *ctx, u32 util_min);
void *aurora_shim_backlog_alloc(void (*fn)(void *), void *ctx, u32 util_min);
void aurora_shim_backlog_kick(void *backlog);
int aurora_shim_backlog_selftest(int *cpus, int *policy, int *prio, int *online);
bool aurora_shim_backlog_arm(void *backlog, u32 slot, struct dma_fence *fence);
void aurora_shim_backlog_stop(void *backlog);
void aurora_shim_backlog_free(void *backlog);
void *aurora_shim_progress_alloc(void);
u64 aurora_shim_progress_observe(void *progress);
int aurora_shim_progress_wait(void *progress, u64 observed, u64 slice_ns,
			      struct dma_fence **out);
void aurora_shim_progress_notify(void *progress);
void aurora_shim_progress_free(void *progress);
void aurora_shim_signal_draining(struct dma_fence **fences, unsigned int n);

/* shim_work.c: work items, timers and CPU selection */
void *aurora_shim_rt_worker_alloc(void);
void aurora_shim_rt_worker_destroy(void *rt_worker);
void *aurora_shim_work_alloc(void (*fn)(void *), void *ctx);
void *aurora_shim_work_alloc_rt(void *rt_worker, void (*fn)(void *), void *ctx);
bool aurora_shim_work_queue(void *work_ctx);
void aurora_shim_work_disable(void *work_ctx);
void aurora_shim_work_destroy(void *work_ctx);
void *aurora_shim_delayed_work_alloc(void (*fn)(void *), void *ctx);
bool aurora_shim_delayed_work_arm(void *dwork_ctx, unsigned int delay_ms);
bool aurora_shim_delayed_work_mod(void *dwork_ctx, unsigned int delay_ms);
void aurora_shim_delayed_work_cancel(void *dwork_ctx);
void aurora_shim_delayed_work_destroy(void *dwork_ctx);
void *aurora_shim_hrtimer_alloc(u64 (*fn)(void *), void *ctx);
bool aurora_shim_hrtimer_arm(void *timer_ctx, u64 delay_ns);
void aurora_shim_hrtimer_cancel(void *timer_ctx);
void aurora_shim_hrtimer_disable(void *timer_ctx);
void aurora_shim_hrtimer_destroy(void *timer_ctx);
void aurora_shim_recv_early_enter(void);
void aurora_shim_recv_early_exit(void);
int aurora_shim_mbox_irq_selftest(void (*fn)(void *), void *ctx);
bool aurora_shim_max_cap_selftest(const unsigned long *caps, unsigned int nr,
				  u64 *mask_out);
void aurora_shim_cpu_capacity_bounds(u32 *max_non_top_out, u32 *top_out);

/* shim_of.c: device tree and ADT properties */
int aurora_shim_of_mem_region(struct device *dev, const char *name,
			      u64 *phys_out, u64 *size_out, void **cpu_out,
			      bool *is_wb_out);
int aurora_shim_of_mem_region_count(struct device *dev);
int aurora_shim_of_mem_region_at(struct device *dev, int idx,
				 u64 *phys_out, u64 *size_out);
int aurora_shim_of_read_u32_array(struct device *dev, const char *prop,
				  u32 *out, size_t count);
int aurora_shim_of_read_u32_array_exact(struct device *dev, const char *prop,
					u32 *out, size_t count);
int aurora_shim_of_read_u64_array_exact(struct device *dev, const char *prop,
					u64 *out, size_t count);
int aurora_shim_of_read_chosen_string(const char *prop, char *out,
				      size_t max_len);
int aurora_shim_of_read_opps(struct device *dev, u32 *freq_mhz, u32 *volt_mv,
			     u32 *sram_mv, u32 *volt1_mv, u32 *sram1_mv,
			     u32 *lanes_out, size_t max_count);
int aurora_shim_of_read_aux_opps(struct device *dev, u32 *freq_mhz,
				 u32 *volt0_mv, u32 *volt1_mv,
				 u32 *sram_floor_mv_out, u32 *lanes_out,
				 size_t max_count);
int aurora_shim_of_read_opp_cells(struct device *dev, const char *table, u64 *hz,
				  u32 *core_uv, u32 *sram_uv, u32 *cells,
				  u32 *sram_cells, size_t max_cells,
				  size_t max_count);
int aurora_shim_of_read_v27_2_opps(struct device *dev, const char *table,
				   u64 *hz, u32 *pwr_mw, u32 *volt_mv,
				   u32 *cells, size_t max_cells,
				   size_t max_count);
int aurora_shim_of_read_adt_sram(u8 *out, size_t max_bytes);
int aurora_shim_of_read_u32_var(struct device *dev, const char *prop,
				u32 *out, size_t max_count);
int aurora_shim_pmp_t602x_agx_vote(bool enable);
int aurora_shim_adt_read_gpu_classic(struct aurora_adt_gpu_classic *out);
int aurora_shim_adt_read_gpu_opps(u32 *freq_mhz, u32 *aux_freq_mhz,
				  u32 *volt_mv, u32 *sram_mv, size_t max_count);

/* shim_clpc.c: CLPC, thermal zones, fans and CPU frequency floors */
int aurora_shim_clpc_get(struct device *dev, struct aurora_clpc_ctx **out);
bool aurora_shim_clpc_has_gpu(const struct aurora_clpc_ctx *ctx);
void aurora_shim_clpc_set_core_probe(struct aurora_clpc_ctx *ctx,
				     bool (*powered)(void *), void *data);
u32 aurora_shim_clpc_power_cap_level(const struct aurora_clpc_ctx *ctx,
				     u32 *max_level);
void aurora_shim_clpc_set_effort(struct aurora_clpc_ctx *ctx, void *effort_ptr,
				 bool demand_effort);
void aurora_shim_clpc_poke_effort(struct aurora_clpc_ctx *ctx, u32 effort,
				  u64 seen_compute_waits);
u64 aurora_shim_clpc_poke_seq(struct aurora_clpc_ctx *ctx);
void aurora_shim_clpc_drained(struct aurora_clpc_ctx *ctx, u64 seq);
void aurora_shim_clpc_note_submissions(struct aurora_clpc_ctx *ctx, u32 count);
void aurora_shim_clpc_set_power_mw(struct aurora_clpc_ctx *ctx, u32 power_mw);
u32 aurora_shim_clpc_power_cap(struct aurora_clpc_ctx *ctx);
u32 aurora_shim_clpc_profile(const struct aurora_clpc_ctx *ctx);
int aurora_shim_zone_temp(const char *name, int *temp);
int aurora_shim_zone_passive(const char *name, int *temp);
int aurora_shim_fans_request(struct device *dev, unsigned int permille,
			     unsigned int min_step_rpm);
void aurora_shim_clpc_put(struct aurora_clpc_ctx *ctx);
void *aurora_shim_feed_qos_alloc(unsigned int floor_pct);
bool aurora_shim_feed_qos_apply(void *ctx, bool enabled);
void aurora_shim_feed_qos_begin_stop(void *ctx);
void aurora_shim_feed_qos_destroy(void *ctx);
void aurora_shim_clpc_set_busy(struct aurora_clpc_ctx *ctx, u32 permille);
void aurora_shim_clpc_clear_busy(struct aurora_clpc_ctx *ctx);

/* shim_pm.c: power domains, system sleep and Stage A restart */
struct aurora_pm_ctx *aurora_shim_pm_attach(struct device *dev,
					    bool is_classic, bool prepare_pmp);
void aurora_shim_pm_post_fw_ready(struct aurora_pm_ctx *ctx);
int aurora_shim_set_auto_pm(struct device *dev, bool enable);
void aurora_shim_pm_detach(struct aurora_pm_ctx *ctx);
void *aurora_shim_pm_post_register(void (*post_suspend)(void *data), void *data);
void aurora_shim_pm_post_unregister(void *ptr);

#endif /* DRM_AURORA_SHIM_INTERNAL_H */
