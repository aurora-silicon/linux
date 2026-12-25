// SPDX-License-Identifier: GPL-2.0-only

#include <linux/arch_topology.h>
#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/cpufreq.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/debug_locks.h>
#include <linux/delay.h>
#include <linux/devcoredump.h>
#include <linux/device.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/highmem.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irq_work.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/llist.h>
#include <linux/lockdep.h>
#include <linux/memcontrol.h>
#include <linux/mfd/macsmc.h>
#include <linux/mfd/syscon.h>
#include <linux/mm.h>
#include <linux/mm_subpage.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/percpu.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_qos.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/scatterlist.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/topology.h>
#include <linux/shmem_fs.h>
#include <linux/sizes.h>
#include <uapi/linux/sched/types.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/soc/apple/clpc.h>
#include <linux/soc/apple/display.h>
#include <linux/soc/apple/mailbox.h>
#include <linux/soc/apple/pmgr-misc.h>
#include <linux/soc/apple/pmgr-pwrstate.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/soc/apple/sleep.h>
#include <linux/thermal.h>
#include <linux/timekeeping.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <drm/drm_device.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_syncobj.h>

#ifdef CONFIG_ARM64
#include <asm/arch_timer.h>
#include <asm/cache.h>
#include <asm/cpufeature.h>
#include <asm/cputype.h>
#endif

#include <linux/soc/apple/pmp.h>
#if IS_REACHABLE(CONFIG_APPLE_PMP)
#include <linux/soc/apple/pmp-display.h>
#endif
#include <linux/soc/apple/pmp-report.h>

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>
#endif

#include "sleep.h"

#define AURORA_MAX_PDS 8

struct aurora_pm_ctx {
	struct device *dev;
	int count;
	bool is_classic;
	bool rpm_adopted;
	bool rpm_enabled;
	bool rpm_active;
	struct device *pds[AURORA_MAX_PDS];
	struct device_link *links[AURORA_MAX_PDS];
	struct device_node *pmp_report_np;
	bool pmp_report_active;
};

static int aurora_sleep_resolve_domains(struct device_node *gpu,
					struct device_node **ps_out,
					struct device_node **req_out);

#define AURORA_PS_AUTO_ENABLE	BIT(28)
#define AURORA_PS_AUTO		GENMASK(27, 24)
#define AURORA_PS_MIN		GENMASK(19, 16)
#define AURORA_PS_BUSY		BIT(11)
#define AURORA_PS_FLAGS		GENMASK(9, 8)
#define AURORA_PS_ACTUAL	GENMASK(7, 4)
#define AURORA_PS_TARGET	GENMASK(3, 0)
#define AURORA_PS_ACTIVE	0xf

/* An auto-idled or active PMGR domain can answer SGX accesses without a forced raise. */
static bool aurora_pm_ps_live(u32 word)
{
	return !(word & AURORA_PS_BUSY) &&
	       FIELD_GET(AURORA_PS_TARGET, word) == AURORA_PS_ACTIVE &&
	       (FIELD_GET(AURORA_PS_ACTUAL, word) == AURORA_PS_ACTIVE ||
		(word & AURORA_PS_AUTO_ENABLE));
}

/* Only a deliberately lowered (zeroed) domain may be raised by probe. */
static bool aurora_pm_ps_unexpected_off(u32 word)
{
	return !aurora_pm_ps_live(word) &&
	       (word & (AURORA_PS_BUSY | AURORA_PS_TARGET |
			AURORA_PS_ACTUAL | AURORA_PS_AUTO_ENABLE));
}

struct aurora_pm_ctx *aurora_shim_pm_attach(struct device *dev,
					    bool is_classic, bool prepare_pmp);
void aurora_shim_pm_post_fw_ready(struct aurora_pm_ctx *ctx);
int aurora_shim_set_auto_pm(struct device *dev, bool enable);
void aurora_shim_pm_detach(struct aurora_pm_ctx *ctx);
int aurora_shim_of_mem_region(struct device *dev, const char *name,
			      u64 *phys_out, u64 *size_out, void **cpu_out,
			      bool *is_wb_out);
int aurora_shim_of_mem_region_count(struct device *dev);
int aurora_shim_of_mem_region_at(struct device *dev, int idx,
				 u64 *phys_out, u64 *size_out);
void *aurora_shim_memremap(u64 phys, size_t size, bool is_wb);
void aurora_shim_mem_unmap(void *cpu, bool is_wb);
void *aurora_shim_ioremap_res(struct platform_device *pdev, int idx,
			      const char *name, u64 *phys_out, u64 *size_out);
void aurora_shim_iounmap(void *base);
void *aurora_shim_dma_alloc(struct device *dev, size_t size, u64 *dma_out);
void *aurora_shim_pt_alloc(struct device *dev, u64 *dma_out);
void aurora_shim_dma_free(struct device *dev, size_t size, void *cpu, u64 dma);
bool aurora_shim_cond_resched_or_fatal(void);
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
void *aurora_shim_gem_vmap(struct drm_gem_object *obj, void **cookie_out);
void aurora_shim_gem_vunmap(struct drm_gem_object *obj, void *cookie);
void aurora_shim_clean_range(const void *addr, size_t len);
void aurora_shim_clean_range_nodsb(const void *addr, size_t len);
void aurora_shim_flush_inval_range(const void *addr, size_t len);
void aurora_shim_dsb_sy(void);
void aurora_shim_dsb_ld(void);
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
bool aurora_shim_max_cap_selftest(const unsigned long *caps, unsigned int nr,
				  u64 *mask_out);
bool aurora_shim_backlog_arm(void *backlog, u32 slot, struct dma_fence *fence);
void aurora_shim_backlog_stop(void *backlog);
void aurora_shim_backlog_free(void *backlog);
void *aurora_shim_progress_alloc(void);
u64 aurora_shim_progress_observe(void *progress);
int aurora_shim_progress_wait(void *progress, u64 observed, u64 slice_ns,
			      struct dma_fence **out);
void aurora_shim_progress_notify(void *progress);
void aurora_shim_progress_free(void *progress);
void *aurora_shim_memcg_get(void);
void aurora_shim_memcg_put(void *memcg);
void *aurora_shim_memcg_enter(void *memcg);
void aurora_shim_memcg_leave(void *old);
void *aurora_shim_memcg_active(void);
void aurora_shim_signal_draining(struct dma_fence **fences, unsigned int n);
void aurora_shim_tlbi_vmalle1os(void);
void aurora_shim_tlbi_aside1os(u32 asid);
void aurora_shim_tlbi_rvae1os_range(u32 asid, u64 va, u64 size);
void aurora_shim_tlbi_pages(u32 asid, u64 va, u64 size);
void aurora_shim_zero_wc(void *ptr, size_t len);
struct apple_mbox *aurora_shim_mbox_get(struct device *dev, int idx);
int aurora_shim_mbox_check_lifecycle(struct device *dev, int idx);
int aurora_shim_mbox_start_cpu(struct apple_mbox *mbox);
bool aurora_shim_mbox_stop_cpu(struct apple_mbox *mbox);
int aurora_shim_psd_set(struct device *dev, const char *name, u32 target);
int aurora_shim_rtkit_boot_with_log(struct apple_rtkit *rtk, u64 log_msg,
				    const atomic_t *shmem_ready,
				    const atomic_t *crashed);
int aurora_shim_display_prepare(struct device *dev, const char *compat);
u64 aurora_shim_sys_ram_bytes(void);
u64 aurora_shim_available_bytes(void);
u64 aurora_shim_timer_freq(void);
u64 aurora_shim_timer_counter(void);
u64 aurora_shim_coarse_now_ns(void);
int aurora_shim_of_read_u32_array(struct device *dev, const char *prop,
				  u32 *out, size_t count);
int aurora_shim_of_read_u32_array_exact(struct device *dev, const char *prop,
					u32 *out, size_t count);
int aurora_shim_of_read_u64_array_exact(struct device *dev, const char *prop,
					u64 *out, size_t count);
int aurora_shim_of_read_chosen_string(const char *prop, char *out,
				      size_t max_len);
struct aurora_clpc_ctx;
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
int aurora_shim_clpc_get(struct device *dev, struct aurora_clpc_ctx **out);
bool aurora_shim_clpc_has_gpu(const struct aurora_clpc_ctx *ctx);
u32 aurora_shim_clpc_power_cap_level(const struct aurora_clpc_ctx *ctx,
				     u32 *max_level);
void aurora_shim_clpc_set_effort(struct aurora_clpc_ctx *ctx, void *effort_ptr,
				 bool demand_effort, bool split_effort);
void aurora_shim_clpc_poke_effort(struct aurora_clpc_ctx *ctx, u32 effort,
				  u64 seen_waits);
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
int aurora_shim_rtkit_set_rx_util_min(struct apple_rtkit *rtk, int util_min);
void aurora_shim_save_crash_log(struct device *dev, const void *log,
				size_t size);
void aurora_shim_cpu_capacity_bounds(u32 *max_non_top_out, u32 *top_out);
bool aurora_shim_module_try_get(void);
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
struct aurora_sg_cursor;
struct aurora_sg_seek_cache;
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
void aurora_shim_warn_render_target(struct device *dev, int err, u32 width,
				    u32 height, u32 layers, u32 samples,
				    u32 utile_w, u32 utile_h, u64 tilemap,
				    u64 record, u64 tpc, u64 need, u64 avail);

static int aurora_ro_gem_mmap(struct drm_gem_object *obj,
			      struct vm_area_struct *vma)
{
	if (vma->vm_flags & VM_WRITE)
		return -EACCES;
	vm_flags_clear(vma, VM_MAYWRITE);
	return drm_gem_shmem_object_mmap(obj, vma);
}

static struct drm_gem_object_funcs aurora_ro_shmem_funcs;
static bool aurora_ro_funcs_ready;
static DEFINE_SPINLOCK(aurora_ro_funcs_lock);

void aurora_shim_gem_set_ro_mmap(struct drm_gem_object *obj)
{
	if (!obj || !obj->funcs)
		return;
	if (!smp_load_acquire(&aurora_ro_funcs_ready)) {
		unsigned long flags;

		spin_lock_irqsave(&aurora_ro_funcs_lock, flags);
		if (!aurora_ro_funcs_ready) {
			aurora_ro_shmem_funcs = *obj->funcs;
			aurora_ro_shmem_funcs.mmap = aurora_ro_gem_mmap;
			smp_store_release(&aurora_ro_funcs_ready, true);
		}
		spin_unlock_irqrestore(&aurora_ro_funcs_lock, flags);
	}
	obj->funcs = &aurora_ro_shmem_funcs;
}

#ifdef CONFIG_ARM64
static size_t aurora_dcache_stride_cached;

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

static void aurora_shim_flush_inval_range_nodsb(const void *addr, size_t len)
{
	size_t stride = aurora_dcache_line_size();
	uintptr_t p = (uintptr_t)addr & ~(stride - 1);
	uintptr_t end = (uintptr_t)addr + len;

	if (!len)
		return;
	for (; p < end; p += stride)
		asm volatile("dc civac, %0" : : "r"(p) : "memory");
}
#else
static void aurora_shim_flush_inval_range_nodsb(const void *addr, size_t len) {}
#endif

static void aurora_shim_pages_write(struct page **pages, size_t off,
				    const void *src, size_t len)
{
	size_t end = off + len;

	while (off < end) {
		size_t in = offset_in_page(off);
		size_t n = min_t(size_t, PAGE_SIZE - in, end - off);
		void *va = kmap_local_page(pages[off >> PAGE_SHIFT]);

		if (src) {
			memcpy(va + in, src, n);
			src += n;
		} else {
			memset(va + in, 0, n);
		}
		aurora_shim_clean_range_nodsb(va + in, n);
		kunmap_local(va);
		off += n;
		cond_resched();
	}
#ifdef CONFIG_ARM64
	asm volatile("dsb sy" : : : "memory");
#endif
}

int aurora_shim_vma_allow(struct drm_gem_object *obj, struct drm_file *file)
{
	if (!obj || !file)
		return -EINVAL;
	return drm_vma_node_allow(&obj->vma_node, file);
}

void aurora_shim_vma_revoke(struct drm_gem_object *obj, struct drm_file *file)
{
	if (obj && file)
		drm_vma_node_revoke(&obj->vma_node, file);
}

/*
 * Mirror drm/asahi's G17 probe power handoff (asahi_g17_power_for_probe):
 * unwrap a single PMP report entry to its PMGR power-state node, inspect the
 * live hardware word, record the bootloader handoff via apple_pmgr_ps_handoff(),
 * and adopt an already-live domain without forcing pm_runtime_resume_and_get().
 *
 * Returns 1 to adopt live bootloader power state, 0 to fall through to runtime
 * PM raise (cleanly lowered domain or non-PMGR power topology), or a negative
 * errno (e.g. -EIO if a non-live domain carries unexpected bits).
 */
static int aurora_probe_adopt_live_power(struct device *dev)
{
	struct device_node *ps_np = NULL;
	struct regmap *regmap;
	u32 offset, word, saved;
	bool live;
	int ret;

	if (!dev || !dev->of_node)
		return 0;

	ret = aurora_sleep_resolve_domains(dev->of_node, &ps_np, NULL);
	if (ret)
		return 0;

	ret = of_property_read_u32(ps_np, "reg", &offset);
	if (ret) {
		of_node_put(ps_np);
		return 0;
	}
	regmap = ps_np->parent ? syscon_node_to_regmap(ps_np->parent) : ERR_PTR(-EINVAL);
	if (IS_ERR(regmap)) {
		of_node_put(ps_np);
		return 0;
	}

	ret = regmap_read(regmap, offset, &word);
	if (ret) {
		of_node_put(ps_np);
		return ret;
	}

	dev_info(dev, "Aurora GPU domain at probe: %#x\n", word);
	live = aurora_pm_ps_live(word);
	if (aurora_pm_ps_unexpected_off(word)) {
		of_node_put(ps_np);
		return -EIO;
	}

	ret = apple_pmgr_ps_handoff(ps_np, live ? word : 0, &saved);
	of_node_put(ps_np);
	if (ret)
		return dev_err_probe(dev, ret, "GPU power handoff unavailable\n");

	return live ? 1 : 0;
}

struct aurora_pm_ctx *aurora_shim_pm_attach(struct device *dev,
					    bool is_classic, bool prepare_pmp)
{
	struct aurora_pm_ctx *ctx;
	bool adopt_live = is_classic;
	int i, n, ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	ctx->dev = dev;
	ctx->is_classic = is_classic;

	n = dev ? of_count_phandle_with_args(dev->of_node, "power-domains",
					     "#power-domain-cells") : 0;
	if (n > 1) {
		if (n > AURORA_MAX_PDS)
			n = AURORA_MAX_PDS;
		for (i = 0; i < n; i++) {
			struct device *pd = dev_pm_domain_attach_by_id(dev, i);

			if (IS_ERR(pd)) {
				ret = PTR_ERR(pd);
				goto err;
			}
			ctx->pds[i] = pd;
			ctx->count = i + 1;
			ctx->links[i] = device_link_add(
				dev, pd,
				DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME |
				DL_FLAG_RPM_ACTIVE);
			if (!ctx->links[i]) {
				ret = -ENODEV;
				goto err;
			}
		}
	}

	if (dev && !is_classic && n == 1) {
		ret = aurora_probe_adopt_live_power(dev);
		if (ret < 0)
			goto err;
		adopt_live = ret > 0;
	}

	if (dev) {
		if (adopt_live) {
			/* Adopt already-live bootloader power state without forcing a raise */
			pm_runtime_get_noresume(dev);
			pm_runtime_set_active(dev);
			pm_runtime_enable(dev);
			ctx->rpm_adopted = true;
			ctx->rpm_enabled = true;
			ctx->rpm_active = true;
		} else {
			pm_runtime_enable(dev);
			ret = pm_runtime_resume_and_get(dev);
			if (ret < 0 && ret != -EACCES && ret != -ENOSYS) {
				pm_runtime_disable(dev);
				goto err;
			}
			ctx->rpm_enabled = true;
			/* pm_runtime_resume_and_get() already called put_noidle() on error. */
			ctx->rpm_active = (ret == 0);
		}
	}

#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	if (dev && dev->of_node) {
		ctx->pmp_report_np = of_parse_phandle(dev->of_node,
						      "apple,pmp-report-entry", 0);
		/* On non-Classic chips request immediately; Classic defers until post-FW-ready */
		if (ctx->pmp_report_np && !is_classic) {
			if (!apple_pmp_report_entry_request(ctx->pmp_report_np, true))
				ctx->pmp_report_active = true;
		}
	}
#endif

#if IS_REACHABLE(CONFIG_APPLE_PMP)
	if (dev && prepare_pmp) {
		ret = apple_pmp_j713_gpu_prepare(dev);
		if (ret == -EPROBE_DEFER)
			goto err;
	}
#endif

	return ctx;

err:
	aurora_shim_pm_detach(ctx);
	return ERR_PTR(ret);
}

/* -EOPNOTSUPP: PMGR does not manage automatic PM on @dev's domain. */
int aurora_shim_set_auto_pm(struct device *dev, bool enable)
{
	return apple_pmgr_ps_set_auto_pm(dev, enable);
}

void aurora_shim_pm_post_fw_ready(struct aurora_pm_ctx *ctx)
{
	if (!ctx)
		return;
#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	if (ctx->pmp_report_np && !ctx->pmp_report_active) {
		if (!apple_pmp_report_entry_request(ctx->pmp_report_np, true))
			ctx->pmp_report_active = true;
	}
#endif
}

void aurora_shim_pm_detach(struct aurora_pm_ctx *ctx)
{
	int i;

	if (!ctx)
		return;
#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	if (ctx->pmp_report_np) {
		if (ctx->pmp_report_active)
			apple_pmp_report_entry_request(ctx->pmp_report_np, false);
		of_node_put(ctx->pmp_report_np);
		ctx->pmp_report_np = NULL;
	}
#endif
	if (ctx->dev && ctx->rpm_enabled) {
		ctx->rpm_enabled = false;
		if (ctx->rpm_active) {
			ctx->rpm_active = false;
			if (ctx->rpm_adopted)
				pm_runtime_put_noidle(ctx->dev);
			else
				pm_runtime_put_sync(ctx->dev);
		}
		pm_runtime_disable(ctx->dev);
	}
	for (i = ctx->count - 1; i >= 0; i--) {
		if (ctx->links[i])
			device_link_del(ctx->links[i]);
		if (ctx->pds[i])
			dev_pm_domain_detach(ctx->pds[i], true);
	}
	kfree(ctx);
}

int aurora_shim_of_mem_region(struct device *dev, const char *name,
			      u64 *phys_out, u64 *size_out, void **cpu_out,
			      bool *is_wb_out)
{
	struct device_node *np;
	struct reserved_mem *rmem;
	struct resource res;
	int idx;
	u64 phys, size;
	bool no_map;
	void *cpu;

	if (!dev || !dev->of_node)
		return -ENODEV;

	idx = of_property_match_string(dev->of_node, "memory-region-names", name);
	if (idx < 0)
		return -ENOENT;

	np = of_parse_phandle(dev->of_node, "memory-region", idx);
	if (!np)
		return -ENOENT;

	no_map = of_property_read_bool(np, "no-map");
	rmem = of_reserved_mem_lookup(np);
	if (rmem) {
		phys = rmem->base;
		size = rmem->size;
	} else if (!of_address_to_resource(np, 0, &res)) {
		phys = res.start;
		size = resource_size(&res);
	} else {
		of_node_put(np);
		return -EINVAL;
	}
	of_node_put(np);

	if (!size)
		return -EINVAL;

	if (no_map)
		cpu = memremap(phys, size, MEMREMAP_WC);
	else
		cpu = memremap(phys, size, MEMREMAP_WB);
	if (!cpu)
		return -ENOMEM;

	*phys_out = phys;
	*size_out = size;
	*cpu_out = cpu;
	*is_wb_out = !no_map;
	return 0;
}

int aurora_shim_of_mem_region_count(struct device *dev)
{
	int count;

	if (!dev || !dev->of_node)
		return 0;

	count = of_count_phandle_with_args(dev->of_node, "memory-region", NULL);
	return count > 0 ? count : 0;
}

int aurora_shim_of_mem_region_at(struct device *dev, int idx,
				 u64 *phys_out, u64 *size_out)
{
	struct device_node *np;
	struct reserved_mem *rmem;
	struct resource res;
	u64 phys, size;

	if (!dev || !dev->of_node || idx < 0)
		return -EINVAL;

	np = of_parse_phandle(dev->of_node, "memory-region", idx);
	if (!np)
		return -ENOENT;
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}

	rmem = of_reserved_mem_lookup(np);
	if (rmem) {
		phys = rmem->base;
		size = rmem->size;
	} else if (!of_address_to_resource(np, 0, &res)) {
		phys = res.start;
		size = resource_size(&res);
	} else {
		of_node_put(np);
		return -EINVAL;
	}
	of_node_put(np);

	if (!size)
		return -ENODEV;

	*phys_out = phys;
	*size_out = size;
	return 0;
}

void *aurora_shim_memremap(u64 phys, size_t size, bool is_wb)
{
	unsigned long flags = is_wb ? MEMREMAP_WB : MEMREMAP_WC;

	if (!is_wb &&
	    region_intersects(phys, size, IORESOURCE_SYSTEM_RAM,
			      IORES_DESC_NONE) == REGION_INTERSECTS)
		flags = MEMREMAP_WB;
	return memremap(phys, size, flags);
}

void aurora_shim_mem_unmap(void *cpu, bool is_wb)
{
	(void)is_wb;
	if (cpu)
		memunmap(cpu);
}

void *aurora_shim_ioremap_res(struct platform_device *pdev, int idx,
			      const char *name, u64 *phys_out, u64 *size_out)
{
	struct resource *res = NULL;
	void __iomem *base;
	resource_size_t sz;

	if (name)
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res && idx >= 0)
		res = platform_get_resource(pdev, IORESOURCE_MEM, idx);
	if (!res)
		return NULL;

	sz = resource_size(res);
	/* Clamp ASC mapping to 0x4000 so it never overlaps adjacent mbox at +0x8000 */
	if (name && !strcmp(name, "asc") && sz > 0x4000)
		sz = 0x4000;

	if (res->flags & IORESOURCE_MEM_NONPOSTED)
		base = ioremap_np(res->start, sz);
	else
		base = ioremap(res->start, sz);
	if (!base)
		return NULL;
	if (phys_out)
		*phys_out = res->start;
	if (size_out)
		*size_out = sz;
	return (void __force *)base;
}

void aurora_shim_iounmap(void *base)
{
	if (base)
		iounmap((void __iomem __force *)base);
}

static void *aurora_alloc_mapped_page(struct device *dev, gfp_t gfp, u64 *dma_out)
{
	struct page *page = alloc_page(gfp);

	if (!page)
		return NULL;
	if (dev) {
		dma_addr_t dma = dma_map_page(dev, page, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);

		if (dma_mapping_error(dev, dma)) {
			__free_page(page);
			return NULL;
		}
		*dma_out = (u64)dma;
	} else {
		*dma_out = (u64)page_to_phys(page);
	}
	return page_address(page);
}

void *aurora_shim_dma_alloc(struct device *dev, size_t size, u64 *dma_out)
{
	dma_addr_t dma = 0;
	void *cpu;

#ifdef CONFIG_ARM64
	BUILD_BUG_ON(PAGE_SIZE != 16384);
#endif

	if (size <= PAGE_SIZE)
		return aurora_alloc_mapped_page(dev, GFP_KERNEL | __GFP_ZERO, dma_out);

	if (dev) {
		cpu = dma_alloc_coherent(dev, size, &dma, GFP_KERNEL | __GFP_ZERO);
		if (cpu)
			*dma_out = (u64)dma;
		return cpu;
	}
	cpu = kzalloc(size, GFP_KERNEL);
	if (cpu)
		*dma_out = (u64)virt_to_phys(cpu);
	return cpu;
}

void *aurora_shim_pt_alloc(struct device *dev, u64 *dma_out)
{
	return aurora_alloc_mapped_page(dev, GFP_KERNEL_ACCOUNT | __GFP_ZERO, dma_out);
}

bool aurora_shim_cond_resched_or_fatal(void)
{
	cond_resched();
	return fatal_signal_pending(current);
}

void aurora_shim_dma_free(struct device *dev, size_t size, void *cpu, u64 dma)
{
	if (!cpu)
		return;
	if (size <= PAGE_SIZE) {
		struct page *page = virt_to_page(cpu);

		if (dev)
			dma_unmap_page(dev, (dma_addr_t)dma, PAGE_SIZE, DMA_BIDIRECTIONAL);
		__free_page(page);
		return;
	}
	if (dev)
		dma_free_coherent(dev, size, cpu, (dma_addr_t)dma);
	else
		kfree(cpu);
}

#define AURORA_MEM_WC		BIT(0)
#define AURORA_MEM_VMAP		BIT(1)
#define AURORA_MEM_ACCOUNT	BIT(2)

struct aurora_mem_chunk {
	struct page *page;
	dma_addr_t dma;
	unsigned int order;
};

struct aurora_fw_mem {
	struct device *dev;
	/* Every page of the object in order, for vmap and CPU writes. */
	struct page **pages;
	/* The chunks the pages came in, each freed as allocated. */
	struct aurora_mem_chunk *chunks;
	void *cpu;
	size_t nr_pages;
	size_t filled;
	size_t nr_chunks;
	unsigned int flags;
	bool vmapped;
};

/* Objects allocated and not yet freed, for the KUnit cases. */
static atomic_long_t aurora_mem_live = ATOMIC_LONG_INIT(0);

void *aurora_shim_mem_new(struct device *dev, size_t nr_pages,
			  unsigned int flags)
{
	struct aurora_fw_mem *m;

	if (!nr_pages)
		return NULL;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return NULL;
	m->dev = dev;
	m->nr_pages = nr_pages;
	m->flags = flags;
	m->pages = kvcalloc(nr_pages, sizeof(*m->pages), GFP_KERNEL);
	m->chunks = kvcalloc(nr_pages, sizeof(*m->chunks), GFP_KERNEL);
	if (!m->pages || !m->chunks) {
		kvfree(m->chunks);
		kvfree(m->pages);
		kfree(m);
		return NULL;
	}
	atomic_long_inc(&aurora_mem_live);
	return m;
}

static gfp_t aurora_shim_mem_chunk_gfp(unsigned int order, bool account)
{
	gfp_t gfp = GFP_KERNEL | __GFP_ZERO;

	if (account)
		gfp |= __GFP_ACCOUNT;
	if (order)
		gfp = (gfp & ~__GFP_DIRECT_RECLAIM) | __GFP_NORETRY |
		      __GFP_NOWARN | __GFP_NOMEMALLOC;
	return gfp;
}

unsigned int aurora_shim_mem_chunk_gfp_bits(unsigned int order, bool account)
{
	gfp_t gfp = aurora_shim_mem_chunk_gfp(order, account);
	unsigned int bits = 0;

	if (gfp & __GFP_DIRECT_RECLAIM)
		bits |= BIT(0);
	if (gfp & __GFP_KSWAPD_RECLAIM)
		bits |= BIT(1);
	if (gfp & __GFP_ZERO)
		bits |= BIT(2);
	if (gfp & __GFP_ACCOUNT)
		bits |= BIT(3);
	if (gfp & __GFP_NORETRY)
		bits |= BIT(4);
	return bits;
}

int aurora_shim_mem_add_chunk(void *handle, unsigned int order)
{
	struct aurora_fw_mem *m = handle;
	struct page *page;
	dma_addr_t dma;
	size_t i, n;

	if (!m || order > MAX_PAGE_ORDER)
		return -EINVAL;
	n = (size_t)1 << order;
	if (n > m->nr_pages - m->filled)
		return -EINVAL;
	page = alloc_pages(aurora_shim_mem_chunk_gfp(order,
						      m->flags & AURORA_MEM_ACCOUNT),
			   order);
	if (!page)
		return -ENOMEM;
	if (m->flags & AURORA_MEM_WC)
		aurora_shim_flush_inval_range_nodsb(page_address(page),
						    PAGE_SIZE << order);
	if (m->dev) {
		dma = dma_map_page_attrs(m->dev, page, 0, PAGE_SIZE << order,
					 DMA_BIDIRECTIONAL,
					 m->flags & AURORA_MEM_WC ?
					 DMA_ATTR_SKIP_CPU_SYNC : 0);
		if (dma_mapping_error(m->dev, dma)) {
			__free_pages(page, order);
			return -ENOMEM;
		}
	} else {
		dma = (dma_addr_t)page_to_phys(page);
	}
	m->chunks[m->nr_chunks++] = (struct aurora_mem_chunk){
		.page = page, .dma = dma, .order = order,
	};
	for (i = 0; i < n; i++)
		m->pages[m->filled + i] = page + i;
	m->filled += n;
	return 0;
}

int aurora_shim_mem_finish(void *handle, u64 *pages_out, size_t max_pages,
			   void **cpu_out)
{
	struct aurora_fw_mem *m = handle;
	size_t i;

	if (!m || !pages_out || !cpu_out || m->filled != m->nr_pages ||
	    m->nr_pages > max_pages)
		return -EINVAL;

	for (i = 0; i < m->nr_chunks; i++) {
		const struct aurora_mem_chunk *c = &m->chunks[i];
		size_t j, n = (size_t)1 << c->order;

		for (j = 0; j < n; j++)
			*pages_out++ = c->dma + j * PAGE_SIZE;
	}
	if (m->flags & AURORA_MEM_WC)
		aurora_shim_dsb_sy();
	*cpu_out = NULL;
	if (!(m->flags & AURORA_MEM_VMAP))
		return 0;
	if (m->flags & AURORA_MEM_WC) {
		m->cpu = vmap(m->pages, m->nr_pages, VM_MAP,
			      pgprot_writecombine(PAGE_KERNEL));
		m->vmapped = true;
	} else if (m->nr_pages == 1) {
		m->cpu = page_address(m->pages[0]);
		m->vmapped = false;
	} else {
		m->cpu = vmap(m->pages, m->nr_pages, VM_MAP, PAGE_KERNEL);
		m->vmapped = true;
	}
	if (!m->cpu)
		return -ENOMEM;
	*cpu_out = m->cpu;
	return 0;
}

int aurora_shim_mem_write(void *handle, size_t off, const void *src,
			  size_t len)
{
	struct aurora_fw_mem *m = handle;
	size_t end;

	if (!m || m->filled != m->nr_pages)
		return -EINVAL;
	if (!len)
		return 0;
	if (check_add_overflow(off, len, &end) ||
	    end > m->nr_pages * PAGE_SIZE)
		return -EINVAL;
	aurora_shim_pages_write(m->pages, off, src, len);
	return 0;
}

long aurora_shim_mem_live(void)
{
	return atomic_long_read(&aurora_mem_live);
}

void aurora_shim_fw_free(void *handle)
{
	struct aurora_fw_mem *m = handle;
	size_t i;

	if (!m)
		return;
	if (m->vmapped && m->cpu)
		vunmap(m->cpu);
	for (i = 0; i < m->nr_chunks; i++) {
		struct aurora_mem_chunk *c = &m->chunks[i];

		if (m->dev)
			dma_unmap_page(m->dev, c->dma, PAGE_SIZE << c->order,
				       DMA_BIDIRECTIONAL);
		__free_pages(c->page, c->order);
	}
	kvfree(m->chunks);
	kvfree(m->pages);
	kfree(m);
	atomic_long_dec(&aurora_mem_live);
}

struct aurora_work_ctx {
	union {
		struct work_struct work;
		struct kthread_work kwork;
	};
	struct kthread_worker *rt_worker;
	spinlock_t rt_lock; /* serializes rt_disabled with kthread_queue_work */
	bool rt_disabled;
	void (*fn)(void *);
	void *ctx;
};

static void aurora_work_trampoline(struct work_struct *w)
{
	struct aurora_work_ctx *item = container_of(w, struct aurora_work_ctx, work);

	if (item->fn)
		item->fn(item->ctx);
}

static void aurora_rt_work_trampoline(struct kthread_work *w)
{
	struct aurora_work_ctx *item = container_of(w, struct aurora_work_ctx, kwork);

	if (item->fn)
		item->fn(item->ctx);
}

/*
 * Sets @mask to the possible CPUs of the highest capacity. Returns whether that is a strict,
 * non-empty subset of the possible CPUs: false where every CPU has the same capacity.
 */
static bool aurora_max_capacity_cpus(struct cpumask *mask)
{
	unsigned long top = 0;
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		top = max(top, arch_scale_cpu_capacity(cpu));
	cpumask_clear(mask);
	for_each_possible_cpu(cpu)
		if (arch_scale_cpu_capacity(cpu) == top)
			cpumask_set_cpu(cpu, mask);
	return !cpumask_empty(mask) && !cpumask_equal(mask, cpu_possible_mask);
}

void *aurora_shim_rt_worker_alloc(void)
{
	struct kthread_worker *worker;
	cpumask_var_t top_cpus;

	worker = kthread_create_worker(0, "aurora_rt_ev");
	if (IS_ERR(worker))
		return NULL;
	sched_set_fifo_low(worker->task);
	/*
	 * Event retirement runs on the highest-capacity CPUs where the SoC has smaller ones too,
	 * so a wakeup does not land on an efficiency core while the performance cores are busy.
	 * A preferred affinity (unlike a bound one) follows CPU hotplug and isolation: with none
	 * of these CPUs online the worker runs on the housekeeping CPUs. Without the mask the
	 * worker keeps the default affinity.
	 */
	if (zalloc_cpumask_var(&top_cpus, GFP_KERNEL)) {
		if (aurora_max_capacity_cpus(top_cpus) &&
		    cpumask_intersects(top_cpus, cpu_online_mask))
			kthread_affine_preferred(worker->task, top_cpus);
		free_cpumask_var(top_cpus);
	}
	wake_up_process(worker->task);
	return worker;
}

void aurora_shim_rt_worker_destroy(void *rt_worker)
{
	if (rt_worker)
		kthread_destroy_worker(rt_worker);
}

static struct aurora_work_ctx *aurora_work_alloc_common(void *rt_worker,
							void (*fn)(void *), void *ctx)
{
	struct aurora_work_ctx *item = fn ? kzalloc(sizeof(*item), GFP_KERNEL) : NULL;

	if (!item)
		return NULL;
	item->fn = fn;
	item->ctx = ctx;
	if (rt_worker) {
		spin_lock_init(&item->rt_lock);
		kthread_init_work(&item->kwork, aurora_rt_work_trampoline);
		item->rt_worker = rt_worker;
	} else {
		INIT_WORK(&item->work, aurora_work_trampoline);
	}
	return item;
}

void *aurora_shim_work_alloc(void (*fn)(void *), void *ctx)
{
	return aurora_work_alloc_common(NULL, fn, ctx);
}

void *aurora_shim_work_alloc_rt(void *rt_worker, void (*fn)(void *), void *ctx)
{
	return rt_worker ? aurora_work_alloc_common(rt_worker, fn, ctx) : NULL;
}

/*
 * Pure helper shared by the KUnit test: sets *@mask_out to the bitmask of indices
 * holding the highest capacity in @caps[0..@nr) and returns true iff that is a
 * strict, non-empty subset of all @nr CPUs.
 */
static bool aurora_select_max_cap_mask(const unsigned long *caps,
				       unsigned int nr, u64 *mask_out)
{
	unsigned long max_cap = 0;
	unsigned int i, count = 0;
	u64 mask = 0;

	if (!caps || !nr || nr > 64) {
		if (mask_out)
			*mask_out = 0;
		return false;
	}
	for (i = 0; i < nr; i++)
		max_cap = max(max_cap, caps[i]);
	for (i = 0; i < nr; i++) {
		if (caps[i] == max_cap) {
			mask |= BIT_ULL(i);
			count++;
		}
	}
	if (mask_out)
		*mask_out = mask;
	return count > 0 && count < nr;
}

/*
 * Pick an online CPU of the highest capacity for event/completion work so a
 * submission or IRQ passing through an efficiency core does not pin work there.
 * Returns @cur if it already has maximum capacity (fast path on P-cores and
 * uniform topologies) or -1 if no max-capacity CPU is online.
 */
static int aurora_pick_max_cap_online_cpu(int cur)
{
	unsigned long max_cap = 0;
	int cpu, best = -1;

	for_each_possible_cpu(cpu)
		max_cap = max(max_cap, arch_scale_cpu_capacity(cpu));
	if (cur >= 0 && arch_scale_cpu_capacity(cur) == max_cap)
		return cur;
	for_each_online_cpu(cpu) {
		if (arch_scale_cpu_capacity(cpu) == max_cap) {
			best = cpu;
			if (cpu >= cur)
				break;
		}
	}
	return best;
}

bool aurora_shim_work_queue(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;
	int cur, target;
	bool queued;

	if (!item)
		return false;
	if (item->rt_worker) {
		unsigned long flags;
		bool rt_queued = false;

		spin_lock_irqsave(&item->rt_lock, flags);
		if (!item->rt_disabled)
			rt_queued = kthread_queue_work(item->rt_worker, &item->kwork);
		spin_unlock_irqrestore(&item->rt_lock, flags);
		return rt_queued;
	}
	cur = get_cpu();
	target = aurora_pick_max_cap_online_cpu(cur);
	if (target >= 0 && target != cur)
		queued = schedule_work_on(target, &item->work);
	else
		queued = schedule_work(&item->work);
	put_cpu();
	return queued;
}

void aurora_shim_work_disable(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;

	if (!item)
		return;
	if (item->rt_worker) {
		unsigned long flags;

		spin_lock_irqsave(&item->rt_lock, flags);
		item->rt_disabled = true;
		spin_unlock_irqrestore(&item->rt_lock, flags);
		kthread_cancel_work_sync(&item->kwork);
		return;
	}
	disable_work_sync(&item->work);
}

void aurora_shim_work_flush(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;

	if (!item)
		return;
	if (item->rt_worker) {
		kthread_flush_work(&item->kwork);
		return;
	}
	flush_work(&item->work);
}

void aurora_shim_work_enable(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;

	if (!item)
		return;
	if (item->rt_worker) {
		unsigned long flags;

		spin_lock_irqsave(&item->rt_lock, flags);
		item->rt_disabled = false;
		spin_unlock_irqrestore(&item->rt_lock, flags);
		return;
	}
	enable_work(&item->work);
}

void aurora_shim_work_destroy(void *work_ctx)
{
	struct aurora_work_ctx *item = work_ctx;

	if (!item)
		return;
	if (item->rt_worker) {
		aurora_shim_work_disable(item);
		kfree(item);
		return;
	}
	cancel_work_sync(&item->work);
	kfree(item);
}

struct aurora_dwork_ctx {
	struct delayed_work dwork;
	void (*fn)(void *);
	void *ctx;
};

static void aurora_dwork_trampoline(struct work_struct *w)
{
	struct aurora_dwork_ctx *item =
		container_of(to_delayed_work(w), struct aurora_dwork_ctx, dwork);

	item->fn(item->ctx);
}

void *aurora_shim_delayed_work_alloc(void (*fn)(void *), void *ctx)
{
	struct aurora_dwork_ctx *item;

	if (!fn)
		return NULL;
	item = kzalloc(sizeof(*item), GFP_KERNEL);
	if (!item)
		return NULL;
	INIT_DELAYED_WORK(&item->dwork, aurora_dwork_trampoline);
	item->fn = fn;
	item->ctx = ctx;
	return item;
}

bool aurora_shim_delayed_work_arm(void *dwork_ctx, unsigned int delay_ms)
{
	struct aurora_dwork_ctx *item = dwork_ctx;

	if (!item)
		return false;
	return queue_delayed_work(system_dfl_wq, &item->dwork,
				  msecs_to_jiffies(delay_ms));
}

bool aurora_shim_delayed_work_mod(void *dwork_ctx, unsigned int delay_ms)
{
	struct aurora_dwork_ctx *item = dwork_ctx;

	if (!item)
		return false;
	return mod_delayed_work(system_dfl_wq, &item->dwork,
				msecs_to_jiffies(delay_ms));
}

/* Cancel a pending run and wait for a running one; a later arm queues it again. */
void aurora_shim_delayed_work_cancel(void *dwork_ctx)
{
	struct aurora_dwork_ctx *item = dwork_ctx;

	if (item)
		cancel_delayed_work_sync(&item->dwork);
}

void aurora_shim_delayed_work_destroy(void *dwork_ctx)
{
	struct aurora_dwork_ctx *item = dwork_ctx;

	if (!item)
		return;
	cancel_delayed_work_sync(&item->dwork);
	kfree(item);
}

/*
 * The mailbox passes firmware events on in its primary interrupt handler, with a
 * raw_spinlock_t held (APPLE_RTKIT_RECV_EARLY_RAW). Handling them takes
 * spinlock_t locks: those of the driver, and those of dma_fence, CLPC and the PMP
 * floor. This violates lock nesting. It is not a problem without PREEMPT_RT, where
 * a spinlock_t does not sleep. With PREEMPT_RT the driver does not set the flag,
 * and the events come from the mailbox's interrupt thread. Therefore tell lockdep
 * that a spinlock_t is valid here.
 */
#if defined(CONFIG_PROVE_RAW_LOCK_NESTING) && !defined(CONFIG_PREEMPT_RT)
static DEFINE_WAIT_OVERRIDE_MAP(aurora_recv_early_map, LD_WAIT_CONFIG);

void aurora_shim_recv_early_enter(void)
{
	lock_map_acquire_try(&aurora_recv_early_map);
}

void aurora_shim_recv_early_exit(void)
{
	lock_map_release(&aurora_recv_early_map);
}
#endif

#if IS_BUILTIN(CONFIG_KUNIT)
struct aurora_mbox_irq_test {
	struct irq_work work;
	raw_spinlock_t lock;
	void (*fn)(void *);
	void *ctx;
	bool hardirq;
};

static void aurora_mbox_irq_test_work(struct irq_work *work)
{
	struct aurora_mbox_irq_test *t =
		container_of(work, struct aurora_mbox_irq_test, work);
	unsigned long flags;

	t->hardirq = in_hardirq();
	raw_spin_lock_irqsave(&t->lock, flags);
	t->fn(t->ctx);
	raw_spin_unlock_irqrestore(&t->lock, flags);
}

/*
 * Call @fn as the mailbox calls its client: in hard interrupt context, with a
 * raw_spinlock_t held. Returns -ENODEV if it did not run there, and -EDEADLK if
 * lockdep reported a fault meanwhile (it turns itself off then).
 */
int aurora_shim_mbox_irq_selftest(void (*fn)(void *), void *ctx)
{
	struct aurora_mbox_irq_test t = {
		.work = IRQ_WORK_INIT_HARD(aurora_mbox_irq_test_work),
		.fn = fn,
		.ctx = ctx,
	};
	int lockdep = READ_ONCE(debug_locks);

	raw_spin_lock_init(&t.lock);
	irq_work_queue(&t.work);
	irq_work_sync(&t.work);
	if (!t.hardirq)
		return -ENODEV;
	return READ_ONCE(debug_locks) == lockdep ? 0 : -EDEADLK;
}
#endif

struct aurora_hrtimer_ctx {
	struct hrtimer timer;
	spinlock_t lock;
	u64 (*fn)(void *);
	void *ctx;
	u64 rearm_ns;
	bool in_cb;
	bool disabled;
};

static enum hrtimer_restart aurora_hrtimer_trampoline(struct hrtimer *t)
{
	struct aurora_hrtimer_ctx *item =
		container_of(t, struct aurora_hrtimer_ctx, timer);
	unsigned long flags;
	u64 next_ns;
	bool disabled;

	spin_lock_irqsave(&item->lock, flags);
	disabled = item->disabled;
	item->rearm_ns = 0;
	if (!disabled)
		item->in_cb = true;
	spin_unlock_irqrestore(&item->lock, flags);
	if (disabled)
		return HRTIMER_NORESTART;

	next_ns = item->fn(item->ctx);

	spin_lock_irqsave(&item->lock, flags);
	item->in_cb = false;
	if (item->disabled) {
		item->rearm_ns = 0;
		spin_unlock_irqrestore(&item->lock, flags);
		return HRTIMER_NORESTART;
	}
	if (item->rearm_ns) {
		next_ns = next_ns ? min(next_ns, item->rearm_ns) : item->rearm_ns;
		item->rearm_ns = 0;
	}
	if (!next_ns) {
		spin_unlock_irqrestore(&item->lock, flags);
		return HRTIMER_NORESTART;
	}
	{
		ktime_t rel = ns_to_ktime(next_ns);

		/* A concurrent aurora_shim_hrtimer_arm() before trampoline entry
		 * locked item->lock may have already queued this timer.
		 */
		if (hrtimer_is_queued(t)) {
			if (ktime_compare(hrtimer_expires_remaining(t), rel) > 0)
				hrtimer_start(t, rel, HRTIMER_MODE_REL);
			spin_unlock_irqrestore(&item->lock, flags);
			return HRTIMER_NORESTART;
		}
		hrtimer_forward_now(t, rel);
	}
	spin_unlock_irqrestore(&item->lock, flags);
	return HRTIMER_RESTART;
}

void *aurora_shim_hrtimer_alloc(u64 (*fn)(void *), void *ctx)
{
	struct aurora_hrtimer_ctx *item;

	if (!fn)
		return NULL;
	item = kzalloc(sizeof(*item), GFP_KERNEL);
	if (!item)
		return NULL;
	spin_lock_init(&item->lock);
	/* Not _HARD: @fn and the trampoline take spinlock_t locks. */
	hrtimer_setup(&item->timer, aurora_hrtimer_trampoline, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	item->fn = fn;
	item->ctx = ctx;
	return item;
}

bool aurora_shim_hrtimer_arm(void *timer_ctx, u64 delay_ns)
{
	struct aurora_hrtimer_ctx *item = timer_ctx;
	unsigned long flags;
	bool armed = false;

	if (!item || !delay_ns)
		return false;
	spin_lock_irqsave(&item->lock, flags);
	if (!item->disabled) {
		ktime_t rel = ns_to_ktime(delay_ns);

		if (!hrtimer_active(&item->timer)) {
			item->rearm_ns = 0;
			hrtimer_start(&item->timer, rel, HRTIMER_MODE_REL);
		} else if (hrtimer_is_queued(&item->timer)) {
			if (ktime_compare(hrtimer_expires_remaining(&item->timer), rel) > 0) {
				if (hrtimer_try_to_cancel(&item->timer) >= 0) {
					item->rearm_ns = 0;
					hrtimer_start(&item->timer, rel, HRTIMER_MODE_REL);
				} else if (item->in_cb) {
					/* Callback started racing with cancel: latch rearm_ns. */
					item->rearm_ns = item->rearm_ns ?
						min(item->rearm_ns, delay_ns) : delay_ns;
				} else {
					/* Callback is entering or exiting outside item->lock:
					 * start directly so a NORESTART return cannot drop us.
					 */
					item->rearm_ns = 0;
					hrtimer_start(&item->timer, rel, HRTIMER_MODE_REL);
				}
			}
			/* Else: already queued to fire within <= rel, strictly after the
			 * caller's state publication; leave it untouched without latching
			 * an unnecessary extra rearm_ns.
			 */
		} else if (item->in_cb) {
			/* Callback is currently running and may have already snapshotted
			 * before the caller published new work: latch rearm_ns so returning
			 * NORESTART re-arms instead of dropping the request.
			 */
			item->rearm_ns = item->rearm_ns ?
				min(item->rearm_ns, delay_ns) : delay_ns;
		} else {
			/* Timer is active but outside item->in_cb (either entering before
			 * locking or returning NORESTART/RESTART after unlocking):
			 * rearm_ns may already have been consumed, so start directly.
			 */
			item->rearm_ns = 0;
			hrtimer_start(&item->timer, rel, HRTIMER_MODE_REL);
		}
		armed = true;
	}
	spin_unlock_irqrestore(&item->lock, flags);
	return armed;
}

void aurora_shim_hrtimer_cancel(void *timer_ctx)
{
	struct aurora_hrtimer_ctx *item = timer_ctx;
	unsigned long flags;

	if (!item)
		return;
	spin_lock_irqsave(&item->lock, flags);
	item->rearm_ns = 0;
	spin_unlock_irqrestore(&item->lock, flags);
	hrtimer_cancel(&item->timer);
}

void aurora_shim_hrtimer_disable(void *timer_ctx)
{
	struct aurora_hrtimer_ctx *item = timer_ctx;
	unsigned long flags;

	if (!item)
		return;
	spin_lock_irqsave(&item->lock, flags);
	item->disabled = true;
	item->rearm_ns = 0;
	spin_unlock_irqrestore(&item->lock, flags);
	hrtimer_cancel(&item->timer);
}

void aurora_shim_hrtimer_destroy(void *timer_ctx)
{
	struct aurora_hrtimer_ctx *item = timer_ctx;

	if (!item)
		return;
	aurora_shim_hrtimer_disable(item);
	kfree(item);
}

void *aurora_shim_gem_vmap(struct drm_gem_object *obj, void **cookie_out)
{
	struct iosys_map *map;
	int ret;

	if (!obj || !cookie_out)
		return NULL;
	map = kzalloc(sizeof(*map), GFP_KERNEL);
	if (!map)
		return NULL;
	ret = drm_gem_vmap(obj, map);
	if (ret || map->is_iomem || !map->vaddr) {
		if (!ret)
			drm_gem_vunmap(obj, map);
		kfree(map);
		return NULL;
	}
	*cookie_out = map;
	return map->vaddr;
}

void aurora_shim_gem_vunmap(struct drm_gem_object *obj, void *cookie)
{
	struct iosys_map *map = cookie;

	if (!map)
		return;
	if (obj)
		drm_gem_vunmap(obj, map);
	kfree(map);
}

#ifdef CONFIG_ARM64
void aurora_shim_clean_range_nodsb(const void *addr, size_t len)
{
	size_t stride = aurora_dcache_line_size();
	uintptr_t p = (uintptr_t)addr & ~(stride - 1);
	uintptr_t end = (uintptr_t)addr + len;

	if (!len)
		return;
	for (; p < end; p += stride)
		asm volatile("dc cvac, %0" : : "r"(p) : "memory");
}

void aurora_shim_clean_range(const void *addr, size_t len)
{
	aurora_shim_clean_range_nodsb(addr, len);
	asm volatile("dsb sy" : : : "memory");
}

void aurora_shim_flush_inval_range(const void *addr, size_t len)
{
	aurora_shim_flush_inval_range_nodsb(addr, len);
	asm volatile("dsb sy" : : : "memory");
}

void aurora_shim_dsb_sy(void) { asm volatile("dsb sy" : : : "memory"); }
void aurora_shim_dsb_ld(void) { asm volatile("dsb ld" : : : "memory"); }
#else
void aurora_shim_clean_range_nodsb(const void *addr, size_t len) {}
void aurora_shim_clean_range(const void *addr, size_t len) {}
void aurora_shim_flush_inval_range(const void *addr, size_t len) {}
/* Non-ARM64 full barrier fallback. */
void aurora_shim_dsb_sy(void) { smp_mb(); }
/* Non-ARM64 read barrier fallback. */
void aurora_shim_dsb_ld(void) { smp_rmb(); }
#endif

bool aurora_shim_fence_is_signaled(struct dma_fence *fence)
{
	if (!fence || !dma_fence_is_signaled(fence))
		return false;
	/* Pair with setting SIGNALED_BIT before the caller reads fence->error. */
	smp_rmb();
	return true;
}

#define AURORA_OUT_CHILDREN 8

struct aurora_out {
	/* First: dma_fence_free() frees the whole object. */
	struct dma_fence base;
	spinlock_t lock;
	/* Children not ended yet, plus the arming guard. */
	atomic_t pending;
	struct dma_fence *children[AURORA_OUT_CHILDREN];
	struct aurora_out_cb {
		struct dma_fence_cb cb;
		struct aurora_out *out;
	} cbs[AURORA_OUT_CHILDREN];
	struct irq_work work;
	struct llist_node ready;
	bool kept;
	bool resolved;
	bool exported;
	bool compute_only;
	bool waited;
	bool compute_waited;
	u32 published_vm;
	u64 backlog;
	u64 backlog_seq;
	struct dma_fence published;
};

static atomic_t aurora_out_waiters = ATOMIC_INIT(0);
static atomic64_t aurora_out_waits = ATOMIC64_INIT(0);
static atomic_t aurora_out_compute_waiters = ATOMIC_INIT(0);
static atomic64_t aurora_out_compute_waits = ATOMIC64_INIT(0);
static DEFINE_PER_CPU(int, aurora_out_chaining);

static void aurora_clpc_boost_for_waiter(void);

static const struct dma_fence_ops aurora_out_ops;
/* The ready list of the completion pass running on this CPU, if any. */
static DEFINE_PER_CPU(struct llist_head *, aurora_out_active);
/* Output fences one completion pass completes itself; more go to irq_work. */
#define AURORA_OUT_BATCH 64
/* base.error while no child reported one (stock's scope keeps it so). */
#define AURORA_OUT_NO_ERROR 1

static const char *aurora_out_driver_name(struct dma_fence *fence)
{
	return "aurora-agx";
}

static const char *aurora_out_timeline_name(struct dma_fence *fence)
{
	return "aurora-kick";
}

static bool aurora_out_signaled(struct dma_fence *fence)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);

	if (atomic_read_acquire(&out->pending))
		return false;
	cmpxchg(&fence->error, AURORA_OUT_NO_ERROR, 0);
	return true;
}

static void aurora_out_unwait_locked(struct aurora_out *out)
{
	if (out->waited) {
		out->waited = false;
		atomic_dec(&aurora_out_waiters);
	}
	if (out->compute_waited) {
		out->compute_waited = false;
		atomic_dec(&aurora_out_compute_waiters);
	}
}

static bool aurora_out_enable_signaling(struct dma_fence *fence)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);

	/* The children's callbacks went in with the fence. */
	if (aurora_out_signaled(fence))
		return false;
	if (out->exported && !__this_cpu_read(aurora_out_chaining) &&
	    !out->waited) {
		out->waited = true;
		atomic_inc(&aurora_out_waiters);
		atomic64_inc(&aurora_out_waits);
		if (out->compute_only) {
			out->compute_waited = true;
			atomic_inc(&aurora_out_compute_waiters);
			atomic64_inc(&aurora_out_compute_waits);
		}
		/*
		 * Pair with aurora_shim_clpc_poke_effort(): order the waiter
		 * counter increments before reading aurora_m5_below_full.
		 */
		smp_mb();
		aurora_clpc_boost_for_waiter();
	}
	return true;
}

static void aurora_out_release(struct dma_fence *fence)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&out->lock, flags);
	aurora_out_unwait_locked(out);
	spin_unlock_irqrestore(&out->lock, flags);

	for (i = 0; i < ARRAY_SIZE(out->children); i++)
		dma_fence_put(out->children[i]);
	dma_fence_free(fence);
}

static const struct dma_fence_ops aurora_out_ops = {
	.get_driver_name = aurora_out_driver_name,
	.get_timeline_name = aurora_out_timeline_name,
	.enable_signaling = aurora_out_enable_signaling,
	.signaled = aurora_out_signaled,
	.release = aurora_out_release,
};

static const char *aurora_out_published_name(struct dma_fence *fence)
{
	return "aurora-publish";
}

/* The published fence holds a reference on its output fence, which embeds it. */
static void aurora_out_published_release(struct dma_fence *fence)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, published);

	dma_fence_put(&out->base);
}

static const struct dma_fence_ops aurora_out_published_ops = {
	.get_driver_name = aurora_out_driver_name,
	.get_timeline_name = aurora_out_published_name,
	.release = aurora_out_published_release,
};

/*
 * Signal @out, whose children all ended, and put the reference completing it held.
 *
 * A signalled output fence needs its children no more. Put them here and not when it is
 * released: a child can be an output fence too, and releasing one inside the release of
 * another nests on the stack. Each output fence completes after its children, so none of
 * them has children of its own left here.
 */
static void aurora_out_complete(struct aurora_out *out)
{
	struct dma_fence *children[AURORA_OUT_CHILDREN];
	unsigned long flags;
	unsigned int i;

	cmpxchg(&out->base.error, AURORA_OUT_NO_ERROR, 0);
	dma_fence_signal(&out->base);
	/* aurora_out_expand() takes its references under the lock. */
	spin_lock_irqsave(&out->lock, flags);
	aurora_out_unwait_locked(out);
	for (i = 0; i < ARRAY_SIZE(children); i++) {
		children[i] = out->children[i];
		out->children[i] = NULL;
	}
	spin_unlock_irqrestore(&out->lock, flags);
	for (i = 0; i < ARRAY_SIZE(children); i++)
		dma_fence_put(children[i]);
	dma_fence_put(&out->base);
}

static void aurora_out_work(struct irq_work *work)
{
	aurora_out_complete(container_of(work, struct aurora_out, work));
}

/* A child of @out ended with @error. The last one queues its completion. */
static void aurora_out_arrived(struct aurora_out *out, int error)
{
	struct llist_head *ready;

	if (error < 0)
		cmpxchg(&out->base.error, AURORA_OUT_NO_ERROR, error);
	if (!atomic_dec_and_test(&out->pending))
		return;
	dma_fence_get(&out->base);
	preempt_disable();
	ready = __this_cpu_read(aurora_out_active);
	if (ready)
		llist_add(&out->ready, ready);
	preempt_enable();
	/* No completion pass runs here to complete it. */
	if (!ready)
		irq_work_queue(&out->work);
}

static void aurora_out_callback(struct dma_fence *child, struct dma_fence_cb *cb)
{
	struct aurora_out *out = container_of(cb, struct aurora_out_cb, cb)->out;

	aurora_out_arrived(out, child->error);
	dma_fence_put(&out->base);
}

void *aurora_shim_out_alloc(void)
{
	struct aurora_out *out = kzalloc(sizeof(*out), GFP_KERNEL);

	if (out) {
		spin_lock_init(&out->lock);
		init_irq_work(&out->work, aurora_out_work);
	}
	return out;
}

/* Free an output fence aurora_shim_out_alloc returned and nothing armed. */
void aurora_shim_out_free(void *prealloc)
{
	kfree(prealloc);
}

struct dma_fence *aurora_shim_out_init(void *prealloc, int error)
{
	struct aurora_out *out = prealloc;

	dma_fence_init(&out->base, &aurora_out_ops, &out->lock,
		       dma_fence_context_alloc(1), 1);
	out->base.error = error ?: AURORA_OUT_NO_ERROR;
	out->kept = false;
	out->resolved = false;
	out->exported = false;
	out->compute_only = false;
	out->waited = false;
	out->compute_waited = false;
	out->backlog = 0;
	out->backlog_seq = 0;
	/* The guard keeps it pending until it is resolved. */
	atomic_set(&out->pending, 1);
	return &out->base;
}

void aurora_shim_out_keep(struct dma_fence *fence, u32 vm, u64 backlog,
			  u64 seq)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);
	unsigned long flags;

	dma_fence_init(&out->published, &aurora_out_published_ops, &out->lock,
		       dma_fence_context_alloc(1), 1);
	/* Put by the published fence's release. */
	dma_fence_get(&out->base);
	spin_lock_irqsave(&out->lock, flags);
	out->published_vm = vm;
	out->backlog = backlog;
	out->backlog_seq = seq;
	out->kept = true;
	spin_unlock_irqrestore(&out->lock, flags);
}

struct dma_fence *aurora_shim_out_published(struct dma_fence *fence, u32 vm)
{
	struct aurora_out *out;
	struct dma_fence *p = NULL;
	unsigned long flags;

	if (rcu_access_pointer(fence->ops) != &aurora_out_ops)
		return NULL;
	out = container_of(fence, struct aurora_out, base);
	spin_lock_irqsave(&out->lock, flags);
	if (out->kept && !out->resolved && out->published_vm == vm)
		p = dma_fence_get(&out->published);
	spin_unlock_irqrestore(&out->lock, flags);
	return p;
}

static void aurora_out_collect_nonexported(struct dma_fence *f,
					   struct dma_fence **dst,
					   unsigned int *n,
					   unsigned int reserve,
					   int *err_out,
					   unsigned int depth)
{
	unsigned int limit;

	if (!f || reserve >= AURORA_OUT_CHILDREN)
		return;
	limit = AURORA_OUT_CHILDREN - reserve;
	if (*n >= limit)
		return;
	if (depth < 4 && rcu_access_pointer(f->ops) == &aurora_out_ops) {
		struct aurora_out *sub = container_of(f, struct aurora_out, base);
		struct dma_fence *sub_ch[AURORA_OUT_CHILDREN];
		unsigned int i, sub_n = 0;
		unsigned long flags;
		bool unwrap = false;
		int sub_err = 0;

		spin_lock_irqsave(&sub->lock, flags);
		if (sub->exported && sub->resolved) {
			unwrap = true;
			sub_err = READ_ONCE(sub->base.error);
			for (i = 0; i < ARRAY_SIZE(sub->children); i++) {
				if (sub->children[i])
					sub_ch[sub_n++] = dma_fence_get(sub->children[i]);
			}
		}
		spin_unlock_irqrestore(&sub->lock, flags);

		if (unwrap) {
			if (sub_err < 0 && *err_out >= 0)
				*err_out = sub_err;
			if (*n + sub_n <= limit) {
				for (i = 0; i < sub_n; i++) {
					unsigned int rem = reserve + (sub_n - 1 - i);

					aurora_out_collect_nonexported(sub_ch[i], dst,
								       n, rem, err_out,
								       depth + 1);
					dma_fence_put(sub_ch[i]);
				}
				return;
			}
			for (i = 0; i < sub_n; i++)
				dma_fence_put(sub_ch[i]);
		}
	}
	dst[(*n)++] = dma_fence_get(f);
}

void aurora_shim_out_resolve(struct dma_fence *fence,
			     struct dma_fence *const *in, u32 count, int error)
{
	struct aurora_out *out = container_of(fence, struct aurora_out, base);
	struct dma_fence *non_null[AURORA_OUT_CHILDREN];
	struct dma_fence *resolved[AURORA_OUT_CHILDREN];
	unsigned long flags;
	unsigned int i, valid = 0, n = 0;
	int eff_err = error;
	bool kept;

	/*
	 * Unwrap exported aurora_out inputs to their non-exported children
	 * before locking out->lock, so internal scope chaining never sets
	 * DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT on an exported fence. Reserve one
	 * slot per remaining sibling input so unwrapping can never drop a
	 * sibling fence when AURORA_OUT_CHILDREN fills up.
	 */
	for (i = 0; i < count && valid < AURORA_OUT_CHILDREN; i++) {
		if (in[i])
			non_null[valid++] = in[i];
	}
	for (i = 0; i < valid; i++)
		aurora_out_collect_nonexported(non_null[i], resolved, &n,
					       valid - 1 - i, &eff_err, 0);

	if (eff_err < 0)
		cmpxchg(&out->base.error, AURORA_OUT_NO_ERROR, eff_err);
	/* aurora_out_expand() reads them under the lock. */
	spin_lock_irqsave(&out->lock, flags);
	for (i = 0; i < n; i++)
		out->children[i] = resolved[i];
	out->resolved = true;
	kept = out->kept;
	spin_unlock_irqrestore(&out->lock, flags);
	/* Its children are set: a waiter on the published fence finds them. */
	if (kept) {
		if (eff_err < 0)
			dma_fence_set_error(&out->published, eff_err);
		dma_fence_signal(&out->published);
		dma_fence_put(&out->published);
	}
	atomic_add(n, &out->pending);
	preempt_disable();
	this_cpu_inc(aurora_out_chaining);
	for (i = 0; i < n; i++) {
		out->cbs[i].out = out;
		dma_fence_get(&out->base);
		if (dma_fence_add_callback(out->children[i], &out->cbs[i].cb,
					   aurora_out_callback)) {
			aurora_out_arrived(out, out->children[i]->error);
			dma_fence_put(&out->base);
		}
	}
	this_cpu_dec(aurora_out_chaining);
	preempt_enable();
	if (atomic_dec_and_test(&out->pending)) {
		/* Every child had ended: nothing else completes it. */
		dma_fence_get(&out->base);
		aurora_out_complete(out);
	}
}

struct dma_fence *aurora_shim_out_arm(void *prealloc,
				      struct dma_fence *const *in, u32 count,
				      int error)
{
	struct dma_fence *fence = aurora_shim_out_init(prealloc, error);

	aurora_shim_out_resolve(fence, in, count, 0);
	return fence;
}

struct dma_fence *aurora_shim_out_arm_exported(void *prealloc,
					       struct dma_fence *const *in,
					       u32 count, int error,
					       bool compute_only)
{
	struct dma_fence *fence = aurora_shim_out_init(prealloc, error);
	struct aurora_out *out = container_of(fence, struct aurora_out, base);

	out->exported = true;
	out->compute_only = compute_only;
	aurora_shim_out_resolve(fence, in, count, 0);
	return fence;
}

void aurora_shim_out_mark_exported(struct dma_fence *fence, bool compute_only)
{
	struct aurora_out *out;
	unsigned long flags;

	if (!fence || rcu_access_pointer(fence->ops) != &aurora_out_ops)
		return;
	out = container_of(fence, struct aurora_out, base);
	spin_lock_irqsave(&out->lock, flags);
	out->exported = true;
	out->compute_only = compute_only;
	spin_unlock_irqrestore(&out->lock, flags);
}

void aurora_shim_out_waiters(u32 *waiters_out, u64 *waits_out)
{
	if (waiters_out)
		*waiters_out = (u32)max(0, atomic_read_acquire(&aurora_out_waiters));
	if (waits_out)
		*waits_out = (u64)atomic64_read_acquire(&aurora_out_waits);
}

void aurora_shim_out_compute_waiters(u32 *waiters_out, u64 *waits_out)
{
	if (waiters_out)
		*waiters_out = (u32)max(0, atomic_read_acquire(&aurora_out_compute_waiters));
	if (waits_out)
		*waits_out = (u64)atomic64_read_acquire(&aurora_out_compute_waits);
}

struct aurora_timeline {
	spinlock_t lock;
	struct kref ref;
	u64 *completed_ptr;
	u64 completed;
	struct dma_fence *last_chain;
	/* Non-exported mirror chain of inner hardware fences for scope chaining. */
	struct dma_fence *inner_chain;
	struct list_head pending;
};

struct aurora_timeline_node {
	struct list_head link;
	struct dma_fence_cb cb;
	struct dma_fence_cb prev_cb;
	struct dma_fence *prev_fence;
	struct dma_fence_chain *inner_chain_node;
	struct aurora_timeline *tl;
	u64 point;
	atomic_t remaining;
	bool done;
};

static void aurora_timeline_release(struct kref *ref)
{
	struct aurora_timeline *tl =
		container_of(ref, struct aurora_timeline, ref);

	dma_fence_put(tl->last_chain);
	dma_fence_put(tl->inner_chain);
	kfree(tl);
}

void *aurora_shim_timeline_alloc(u64 *completed_ptr)
{
	struct aurora_timeline *tl = kzalloc(sizeof(*tl), GFP_KERNEL);

	if (!tl)
		return NULL;
	spin_lock_init(&tl->lock);
	kref_init(&tl->ref);
	tl->completed_ptr = completed_ptr;
	INIT_LIST_HEAD(&tl->pending);
	return tl;
}

void aurora_shim_timeline_detach(void *p)
{
	struct aurora_timeline *tl = p;
	struct dma_fence *old_chain, *old_inner;
	unsigned long flags;

	if (!tl)
		return;
	spin_lock_irqsave(&tl->lock, flags);
	tl->completed_ptr = NULL;
	old_chain = tl->last_chain;
	tl->last_chain = NULL;
	old_inner = tl->inner_chain;
	tl->inner_chain = NULL;
	spin_unlock_irqrestore(&tl->lock, flags);
	dma_fence_put(old_chain);
	dma_fence_put(old_inner);
	kref_put(&tl->ref, aurora_timeline_release);
}

void *aurora_shim_timeline_node_alloc(void)
{
	struct aurora_timeline_node *node = kzalloc(sizeof(*node), GFP_KERNEL);

	if (!node)
		return NULL;
	node->inner_chain_node = dma_fence_chain_alloc();
	if (!node->inner_chain_node) {
		kfree(node);
		return NULL;
	}
	return node;
}

void aurora_shim_timeline_node_free(void *p)
{
	struct aurora_timeline_node *node = p;

	if (!node)
		return;
	dma_fence_chain_free(node->inner_chain_node);
	kfree(node);
}

static void aurora_timeline_mark_done(struct aurora_timeline_node *node)
{
	struct aurora_timeline *tl = node->tl;
	struct aurora_timeline_node *cur, *tmp;
	unsigned long flags;
	LIST_HEAD(freed);

	spin_lock_irqsave(&tl->lock, flags);
	node->done = true;
	list_for_each_entry_safe(cur, tmp, &tl->pending, link) {
		if (!cur->done)
			break;
		if (cur->point > tl->completed)
			tl->completed = cur->point;
		list_move_tail(&cur->link, &freed);
	}
	if (tl->completed_ptr)
		smp_store_release(tl->completed_ptr, tl->completed);
	spin_unlock_irqrestore(&tl->lock, flags);

	list_for_each_entry_safe(cur, tmp, &freed, link) {
		list_del(&cur->link);
		dma_fence_put(cur->prev_fence);
		kfree(cur);
		kref_put(&tl->ref, aurora_timeline_release);
	}
}

static void aurora_timeline_part_done(struct aurora_timeline_node *node)
{
	if (atomic_dec_and_test(&node->remaining))
		aurora_timeline_mark_done(node);
}

static void aurora_timeline_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct aurora_timeline_node *node =
		container_of(cb, struct aurora_timeline_node, cb);

	aurora_timeline_part_done(node);
}

static void aurora_timeline_prev_cb(struct dma_fence *fence,
				    struct dma_fence_cb *cb)
{
	struct aurora_timeline_node *node =
		container_of(cb, struct aurora_timeline_node, prev_cb);

	aurora_timeline_part_done(node);
}

static void aurora_timeline_arm_inner(struct aurora_timeline *tl,
				      struct aurora_timeline_node *node,
				      struct dma_fence *fence,
				      struct dma_fence *prev,
				      struct dma_fence *chain_ref,
				      u64 point)
{
	struct dma_fence *old_chain = NULL;
	struct dma_fence *old_inner = NULL;
	struct dma_fence *drop_prev = NULL;
	struct dma_fence *arm_prev = NULL;
	struct dma_fence_chain *drop_ic = NULL;
	unsigned long flags;

	if (!tl || !node || !fence || !point) {
		dma_fence_put(prev);
		dma_fence_put(chain_ref);
		aurora_shim_timeline_node_free(node);
		return;
	}
	node->tl = tl;
	node->point = point;
	node->done = false;
	node->prev_fence = NULL;

	spin_lock_irqsave(&tl->lock, flags);
	if (point <= tl->completed ||
	    (!list_empty(&tl->pending) &&
	     point <= list_last_entry(&tl->pending,
				      struct aurora_timeline_node,
				      link)->point)) {
		spin_unlock_irqrestore(&tl->lock, flags);
		dma_fence_put(prev);
		dma_fence_put(chain_ref);
		aurora_shim_timeline_node_free(node);
		return;
	}
	if (prev && prev != tl->last_chain) {
		arm_prev = prev;
		node->prev_fence = prev;
		atomic_set(&node->remaining, 2);
	} else {
		drop_prev = prev;
		atomic_set(&node->remaining, 1);
	}
	old_inner = tl->inner_chain;
	if (chain_ref && node->inner_chain_node) {
		struct dma_fence_chain *ic = node->inner_chain_node;
		struct dma_fence *prev_inner = NULL;

		node->inner_chain_node = NULL;
		if (prev && prev == tl->last_chain && old_inner)
			prev_inner = dma_fence_get(old_inner);
		else if (prev)
			prev_inner = dma_fence_get(prev);
		dma_fence_chain_init(ic, prev_inner, dma_fence_get(fence), point);
		tl->inner_chain = &ic->base;
	} else {
		drop_ic = node->inner_chain_node;
		node->inner_chain_node = NULL;
		tl->inner_chain = NULL;
	}
	old_chain = tl->last_chain;
	tl->last_chain = chain_ref;
	kref_get(&tl->ref);
	list_add_tail(&node->link, &tl->pending);
	spin_unlock_irqrestore(&tl->lock, flags);

	if (old_inner) {
		struct dma_fence *iter;

		/* Walk the chain once to trigger garbage collection. */
		dma_fence_chain_for_each(iter, old_inner)
			continue;
	}

	dma_fence_put(old_chain);
	dma_fence_put(old_inner);
	dma_fence_put(drop_prev);
	dma_fence_chain_free(drop_ic);

	if (arm_prev) {
		bool done;

		preempt_disable();
		this_cpu_inc(aurora_out_chaining);
		done = dma_fence_add_callback(arm_prev, &node->prev_cb,
					      aurora_timeline_prev_cb) != 0;
		this_cpu_dec(aurora_out_chaining);
		preempt_enable();
		if (done)
			aurora_timeline_part_done(node);
	}

	if (dma_fence_add_callback(fence, &node->cb, aurora_timeline_cb))
		aurora_timeline_part_done(node);
}

void aurora_shim_timeline_arm_syncobj(void *p, void *prealloc,
				      struct drm_syncobj *syncobj,
				      struct dma_fence *chain_fence,
				      struct dma_fence *cb_fence, u64 point)
{
	struct dma_fence *chain_ref = NULL;
	struct dma_fence *prev = NULL;
	struct dma_fence *head = drm_syncobj_fence_get(syncobj);

	if (head) {
		struct dma_fence *found = head;
		struct dma_fence_chain *c = to_dma_fence_chain(found);

		if (c && c->base.seqno == point && c->fence == chain_fence) {
			chain_ref = found;
		} else {
			if (dma_fence_chain_find_seqno(&found, point) == 0 &&
			    found) {
				c = to_dma_fence_chain(found);
				if (c && c->base.seqno == point &&
				    c->fence == chain_fence)
					chain_ref = found;
				else
					prev = found;
			} else {
				dma_fence_put(found);
			}
		}
		if (chain_ref) {
			c = to_dma_fence_chain(chain_ref);
			rcu_read_lock();
			prev = dma_fence_get_rcu_safe(&c->prev);
			rcu_read_unlock();
		}
	}

	aurora_timeline_arm_inner(p, prealloc, cb_fence, prev, chain_ref, point);
}

struct dma_fence *aurora_shim_timeline_scope_prev(void *p,
						  struct dma_fence *prev)
{
	struct aurora_timeline *tl = p;
	struct dma_fence *res = NULL;
	unsigned long flags;

	if (!tl || !prev)
		return NULL;
	spin_lock_irqsave(&tl->lock, flags);
	if (prev == tl->last_chain && tl->inner_chain)
		res = dma_fence_get(tl->inner_chain);
	spin_unlock_irqrestore(&tl->lock, flags);
	return res;
}

/* A fence the backlog's function runs after (aurora_shim_backlog_arm). */
struct aurora_backlog_wait {
	struct dma_fence_cb cb;
	/* The fence the callback was added to, with a reference; NULL for none. */
	struct dma_fence *fence;
	atomic_t fired;
	struct aurora_backlog *b;
};

#define AURORA_BACKLOG_POOL_MAX 16

struct aurora_backlog_pool_entry {
	struct kthread_worker *worker;
	u32 util_min;
};

struct aurora_backlog_pool {
	struct mutex lock;
	struct aurora_backlog_pool_entry entries[AURORA_BACKLOG_POOL_MAX];
	unsigned int count;
	bool draining;
};

struct aurora_backlog {
	struct kthread_work work;
	/* The worker; NULL once stopping. */
	struct kthread_worker *worker;
	struct aurora_backlog_pool *pool;
	u32 util_min;
	spinlock_t lock;
	bool stopping;
	/* One per lane of the queue's backlog, each waiting for its oldest kept part. */
	struct aurora_backlog_wait wait[2];
	void (*fn)(void *);
	void *ctx;
};

static void aurora_backlog_apply_uclamp(struct task_struct *task, u32 util_min)
{
#ifdef CONFIG_UCLAMP_TASK
	u32 floor = min_t(u32, util_min, SCHED_CAPACITY_SCALE);

	if (task->uclamp_req[UCLAMP_MIN].value != floor) {
		struct sched_attr attr = {
			.sched_policy = SCHED_FIFO,
			.sched_priority = 1,
			.sched_flags = SCHED_FLAG_KEEP_ALL |
				       SCHED_FLAG_UTIL_CLAMP_MIN,
			.sched_util_min = floor,
		};

		sched_setattr_nocheck(task, &attr);
	}
#else
	(void)task;
	(void)util_min;
#endif
}

void *aurora_shim_backlog_pool_alloc(void)
{
	struct aurora_backlog_pool *pool = kzalloc(sizeof(*pool), GFP_KERNEL);

	if (!pool)
		return NULL;
	mutex_init(&pool->lock);
	return pool;
}

void aurora_shim_backlog_pool_destroy(void *pool_ptr)
{
	struct aurora_backlog_pool *pool = pool_ptr;
	struct kthread_worker *to_destroy[AURORA_BACKLOG_POOL_MAX];
	unsigned int i, n;

	if (!pool)
		return;
	mutex_lock(&pool->lock);
	pool->draining = true;
	n = pool->count;
	for (i = 0; i < n; i++)
		to_destroy[i] = pool->entries[i].worker;
	pool->count = 0;
	mutex_unlock(&pool->lock);

	for (i = 0; i < n; i++)
		kthread_destroy_worker(to_destroy[i]);
	mutex_destroy(&pool->lock);
	kfree(pool);
}

static void aurora_backlog_work(struct kthread_work *work)
{
	struct aurora_backlog *b = container_of(work, struct aurora_backlog, work);

	b->fn(b->ctx);
}

/* Queue @b's work unless it is stopping, as stock's rt_sub_queue_locked. */
static void aurora_backlog_queue(struct aurora_backlog *b)
{
	unsigned long flags;

	spin_lock_irqsave(&b->lock, flags);
	if (!b->stopping)
		kthread_queue_work(b->worker, &b->work);
	spin_unlock_irqrestore(&b->lock, flags);
}

static void aurora_backlog_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct aurora_backlog_wait *w = container_of(cb, struct aurora_backlog_wait, cb);

	aurora_backlog_queue(w->b);
	atomic_set_release(&w->fired, 1);
}

void *aurora_shim_backlog_alloc_pooled(void *pool_ptr, void (*fn)(void *),
				       void *ctx, u32 util_min)
{
	struct aurora_backlog_pool *pool = pool_ptr;
	struct aurora_backlog *b = kzalloc(sizeof(*b), GFP_KERNEL);
	struct kthread_worker *worker = NULL;
	u32 cur_util = 0;

	if (!b)
		return NULL;
	spin_lock_init(&b->lock);
	b->wait[0].b = b;
	b->wait[1].b = b;
	kthread_init_work(&b->work, aurora_backlog_work);
	b->fn = fn;
	b->ctx = ctx;
	b->pool = pool;
	b->util_min = util_min;

	if (pool) {
		mutex_lock(&pool->lock);
		if (!pool->draining && pool->count > 0) {
			pool->count--;
			worker = pool->entries[pool->count].worker;
			cur_util = pool->entries[pool->count].util_min;
		}
		mutex_unlock(&pool->lock);
	}

	if (worker) {
		b->worker = worker;
		if (cur_util != util_min)
			aurora_backlog_apply_uclamp(worker->task, util_min);
		return b;
	}

	b->worker = kthread_create_worker(0, "aurora_backlog");
	if (IS_ERR(b->worker)) {
		kfree(b);
		return NULL;
	}
	sched_set_fifo_low(b->worker->task);
	{
		cpumask_var_t max_cpus;

		if (zalloc_cpumask_var(&max_cpus, GFP_KERNEL)) {
			if (aurora_max_capacity_cpus(max_cpus) &&
			    cpumask_intersects(max_cpus, cpu_online_mask))
				set_cpus_allowed_ptr(b->worker->task, max_cpus);
			free_cpumask_var(max_cpus);
		}
	}
	if (util_min > 0)
		aurora_backlog_apply_uclamp(b->worker->task, util_min);
	/*
	 * kthread_create_worker() leaves the task unstarted in
	 * TASK_UNINTERRUPTIBLE until its first wakeup; wake it now so an
	 * idle or pooled worker enters kthread_worker_fn() and parks in
	 * TASK_INTERRUPTIBLE instead of tripping hung_task.
	 */
	wake_up_process(b->worker->task);
	return b;
}

void *aurora_shim_backlog_alloc(void (*fn)(void *), void *ctx, u32 util_min)
{
	return aurora_shim_backlog_alloc_pooled(NULL, fn, ctx, util_min);
}

/* Run @backlog's function soon, on its worker. */
void aurora_shim_backlog_kick(void *backlog)
{
	aurora_backlog_queue(backlog);
}

bool aurora_shim_backlog_arm(void *backlog, u32 slot, struct dma_fence *fence)
{
	struct aurora_backlog *b = backlog;
	struct aurora_backlog_wait *w = &b->wait[slot & 1];

	if (w->fence) {
		if (!atomic_read_acquire(&w->fired)) {
			if (w->fence == fence)
				return true;
			/*
			 * If the fence signalled, its callback has returned:
			 * the signaller holds the fence lock across it. The
			 * pass it queued may be this one, so arm @fence too.
			 */
			dma_fence_remove_callback(w->fence, &w->cb);
		}
		dma_fence_put(w->fence);
		w->fence = NULL;
	}
	atomic_set(&w->fired, 0);
	w->fence = dma_fence_get(fence);
	if (dma_fence_add_callback(fence, &w->cb, aurora_backlog_cb)) {
		dma_fence_put(w->fence);
		w->fence = NULL;
		return false;
	}
	return true;
}

void aurora_shim_backlog_stop(void *backlog)
{
	struct aurora_backlog *b = backlog;
	struct aurora_backlog_pool *pool = b->pool;
	struct kthread_worker *worker;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&b->lock, flags);
	b->stopping = true;
	worker = b->worker;
	b->worker = NULL;
	spin_unlock_irqrestore(&b->lock, flags);
	for (i = 0; i < ARRAY_SIZE(b->wait); i++) {
		struct aurora_backlog_wait *w = &b->wait[i];

		if (w->fence) {
			dma_fence_remove_callback(w->fence, &w->cb);
			dma_fence_put(w->fence);
			w->fence = NULL;
		}
	}
	if (worker) {
		bool recycled = false;

		kthread_cancel_work_sync(&b->work);
		if (pool) {
			mutex_lock(&pool->lock);
			if (!pool->draining && pool->count < AURORA_BACKLOG_POOL_MAX) {
				pool->entries[pool->count].worker = worker;
				pool->entries[pool->count].util_min = b->util_min;
				pool->count++;
				recycled = true;
			}
			mutex_unlock(&pool->lock);
		}
		if (!recycled)
			kthread_destroy_worker(worker);
	}
}

/* Free a stopped @backlog. */
void aurora_shim_backlog_free(void *backlog)
{
	kfree(backlog);
}

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
static const char *aurora_backlog_test_name(struct dma_fence *fence)
{
	return "aurora-backlog-test";
}

static const struct dma_fence_ops aurora_backlog_test_ops = {
	.get_driver_name = aurora_backlog_test_name,
	.get_timeline_name = aurora_backlog_test_name,
};

static DEFINE_SPINLOCK(aurora_backlog_test_lock);

static struct dma_fence *aurora_backlog_test_fence(struct kunit *test, u64 seqno)
{
	struct dma_fence *fence = kzalloc(sizeof(*fence), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_init(fence, &aurora_backlog_test_ops,
		       &aurora_backlog_test_lock, 1, seqno);
	return fence;
}

static void aurora_backlog_test_fn(void *ctx)
{
	complete(ctx);
}

static void aurora_backlog_arm_signalled_test(struct kunit *test)
{
	DECLARE_COMPLETION_ONSTACK(ran);
	struct dma_fence *first = aurora_backlog_test_fence(test, 1);
	struct dma_fence *second = aurora_backlog_test_fence(test, 2);
	struct aurora_backlog *b;

	b = aurora_shim_backlog_alloc(aurora_backlog_test_fn, &ran, 0);
	KUNIT_ASSERT_NOT_NULL(test, b);

	KUNIT_EXPECT_TRUE(test, aurora_shim_backlog_arm(b, 0, first));
	dma_fence_signal(first);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ran, HZ), 0);
	reinit_completion(&ran);

	/* The pass runs before the callback that queued it stores this. */
	atomic_set(&b->wait[0].fired, 0);
	KUNIT_EXPECT_TRUE(test, aurora_shim_backlog_arm(b, 0, second));
	KUNIT_EXPECT_PTR_EQ(test, b->wait[0].fence, second);
	dma_fence_signal(second);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ran, HZ), 0);

	aurora_shim_backlog_stop(b);
	aurora_shim_backlog_free(b);
	dma_fence_put(second);
	dma_fence_put(first);
}

static struct kunit_case aurora_backlog_cases[] = {
	KUNIT_CASE(aurora_backlog_arm_signalled_test),
	{}
};

static struct kunit_suite aurora_backlog_suite = {
	.name = "aurora_backlog",
	.test_cases = aurora_backlog_cases,
};

kunit_test_suite(aurora_backlog_suite);
#endif

struct aurora_progress {
	spinlock_t lock;
	/* The fence the next pass signals, with a reference; NULL without waiters. */
	struct dma_fence *fence;
	atomic64_t passes;
	u64 context;
	u64 seqno;
	struct hrtimer timer;
};

struct aurora_progress_fence {
	struct dma_fence base;
	spinlock_t lock;
};

static const char *aurora_progress_timeline_name(struct dma_fence *fence)
{
	return "aurora-progress";
}

static const struct dma_fence_ops aurora_progress_ops = {
	.get_driver_name = aurora_out_driver_name,
	.get_timeline_name = aurora_progress_timeline_name,
};

static void aurora_progress_signal(struct aurora_progress *p)
{
	struct dma_fence *fence;
	unsigned long flags;

	spin_lock_irqsave(&p->lock, flags);
	fence = p->fence;
	WRITE_ONCE(p->fence, NULL);
	if (fence)
		dma_fence_signal(fence);
	spin_unlock_irqrestore(&p->lock, flags);
	dma_fence_put(fence);
}

/*
 * Bounded timeout wake for submission backpressure / ring-room waits (strictly
 * admission timeout enforcement, never fence completion or event retirement).
 */
static enum hrtimer_restart aurora_progress_timer(struct hrtimer *timer)
{
	aurora_progress_signal(container_of(timer, struct aurora_progress, timer));
	return HRTIMER_NORESTART;
}

void *aurora_shim_progress_alloc(void)
{
	struct aurora_progress *p = kzalloc(sizeof(*p), GFP_KERNEL);

	if (p) {
		spin_lock_init(&p->lock);
		p->context = dma_fence_context_alloc(1);
		/* Not _HARD: the callback signals a fence under spinlock_t locks. */
		hrtimer_setup(&p->timer, aurora_progress_timer, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL);
	}
	return p;
}

u64 aurora_shim_progress_observe(void *progress)
{
	struct aurora_progress *p = progress;

	return atomic64_read_acquire(&p->passes);
}

int aurora_shim_progress_wait(void *progress, u64 observed, u64 slice_ns,
			      struct dma_fence **out)
{
	struct aurora_progress *p = progress;
	struct aurora_progress_fence *nf = NULL;
	struct dma_fence *fence;
	unsigned long flags;

	*out = NULL;
	for (;;) {
		if (atomic64_read(&p->passes) != observed) {
			kfree(nf);
			return 1;
		}
		spin_lock_irqsave(&p->lock, flags);
		fence = p->fence;
		if (!fence && nf) {
			spin_lock_init(&nf->lock);
			dma_fence_init(&nf->base, &aurora_progress_ops,
				       &nf->lock, p->context, ++p->seqno);
			/* @p holds the reference init took, until it signals. */
			fence = &nf->base;
			WRITE_ONCE(p->fence, fence);
			nf = NULL;
			hrtimer_start(&p->timer, ns_to_ktime(slice_ns),
				      HRTIMER_MODE_REL);
		}
		if (fence)
			dma_fence_get(fence);
		spin_unlock_irqrestore(&p->lock, flags);
		if (fence) {
			kfree(nf);
			break;
		}
		nf = kzalloc(sizeof(*nf), GFP_NOWAIT);
		if (!nf)
			return -ENOMEM;
	}
	smp_mb();
	if (atomic64_read(&p->passes) != observed) {
		dma_fence_put(fence);
		return 1;
	}
	*out = fence;
	return 0;
}

void aurora_shim_progress_notify(void *progress)
{
	struct aurora_progress *p = progress;

	if (!p)
		return;
	atomic64_inc(&p->passes);
	/* Pairs with the barrier in aurora_shim_progress_wait(). */
	smp_mb__after_atomic();
	if (!READ_ONCE(p->fence))
		return;
	hrtimer_try_to_cancel(&p->timer);
	aurora_progress_signal(p);
}

/* Signal what still waits and free @progress. */
void aurora_shim_progress_free(void *progress)
{
	struct aurora_progress *p = progress;

	if (!p)
		return;
	hrtimer_cancel(&p->timer);
	aurora_progress_signal(p);
	kfree(p);
}

struct aurora_backlog_probe {
	struct completion done;
	int cpus;
	int online;
	int policy;
	int prio;
};

static void aurora_backlog_probe_fn(void *ctx)
{
	struct aurora_backlog_probe *p = ctx;
	cpumask_var_t max_cpus;

	cpus_read_lock();
	p->cpus = cpumask_weight_and(current->cpus_ptr, cpu_online_mask);
	p->online = num_online_cpus();
	if (zalloc_cpumask_var(&max_cpus, GFP_KERNEL)) {
		if (aurora_max_capacity_cpus(max_cpus) &&
		    cpumask_intersects(max_cpus, cpu_online_mask))
			p->online = cpumask_weight_and(max_cpus, cpu_online_mask);
		free_cpumask_var(max_cpus);
	}
	cpus_read_unlock();
	p->policy = current->policy;
	p->prio = current->rt_priority;
	complete(&p->done);
}

int aurora_shim_backlog_selftest(int *cpus, int *policy, int *prio, int *online)
{
	struct aurora_backlog_probe p = {
		.cpus = 0,
		.online = 0,
		.policy = -1,
		.prio = -1,
	};
	void *b;
	int ret = 0;

	init_completion(&p.done);
	b = aurora_shim_backlog_alloc(aurora_backlog_probe_fn, &p, 0);
	if (!b)
		return -ENOMEM;
	aurora_shim_backlog_kick(b);
	if (!wait_for_completion_timeout(&p.done, msecs_to_jiffies(1000)))
		ret = -ETIMEDOUT;
	aurora_shim_backlog_stop(b);
	aurora_shim_backlog_free(b);
	*cpus = p.cpus;
	*online = p.online;
	*policy = p.policy;
	*prio = p.prio;
	return ret;
}

bool aurora_shim_max_cap_selftest(const unsigned long *caps, unsigned int nr,
				  u64 *mask_out)
{
	return aurora_select_max_cap_mask(caps, nr, mask_out);
}

void aurora_shim_signal_draining(struct dma_fence **fences, unsigned int n)
{
	struct llist_head ready = LLIST_HEAD_INIT(ready);
	struct llist_node *nodes, *node, *next;
	unsigned int i, completed = 0;
	unsigned long flags;

	preempt_disable();
	if (__this_cpu_read(aurora_out_active)) {
		for (i = 0; i < n; i++)
			dma_fence_signal(fences[i]);
		preempt_enable();
		return;
	}
	__this_cpu_write(aurora_out_active, &ready);
	for (i = 0; i < n; i++)
		dma_fence_signal(fences[i]);
	for (;;) {
		/* An interrupt must not add to the list after its last empty check. */
		local_irq_save(flags);
		nodes = llist_del_all(&ready);
		if (!nodes)
			__this_cpu_write(aurora_out_active, NULL);
		local_irq_restore(flags);
		if (!nodes)
			break;
		llist_for_each_safe(node, next, nodes) {
			struct aurora_out *out =
				container_of(node, struct aurora_out, ready);

			if (completed == AURORA_OUT_BATCH) {
				irq_work_queue(&out->work);
				continue;
			}
			aurora_out_complete(out);
			completed++;
		}
	}
	preempt_enable();
}

static unsigned int aurora_out_expand(struct dma_fence *fence,
				      struct dma_fence *children[AURORA_OUT_CHILDREN],
				      u64 *backlog, u64 *seq)
{
	struct aurora_out *out;
	unsigned long flags;
	unsigned int i, n = 0;

	*backlog = 0;
	*seq = 0;
	if (rcu_access_pointer(fence->ops) != &aurora_out_ops)
		return 0;
	/* Set once (aurora_shim_out_resolve), cleared once it signalled (aurora_out_complete). */
	out = container_of(fence, struct aurora_out, base);
	spin_lock_irqsave(&out->lock, flags);
	for (i = 0; i < ARRAY_SIZE(out->children); i++)
		if (out->children[i])
			children[n++] = dma_fence_get(out->children[i]);
	if (out->kept && !out->resolved) {
		*backlog = out->backlog;
		*seq = out->backlog_seq;
	}
	spin_unlock_irqrestore(&out->lock, flags);
	return n;
}

/* The most leaves aurora_shim_fence_leaves() returns. */
#define AURORA_FENCE_LEAVES_MAX 8

/* Bounds for iterative nested container unwrapping in aurora_shim_fence_leaves(). */
#define AURORA_FENCE_STACK_MAX	32
#define AURORA_FENCE_SEEN_MAX	64
#define AURORA_FENCE_VISITS_MAX	128

static inline bool aurora_fence_is_container(struct dma_fence *f)
{
	return dma_fence_is_chain(f) || dma_fence_is_array(f) ||
	       rcu_access_pointer(f->ops) == &aurora_out_ops;
}

static bool aurora_fence_seen_chain(struct dma_fence **seen, unsigned int *n_seen,
				    struct dma_fence *chain, bool *overflow)
{
	unsigned int i;

	for (i = 0; i < *n_seen; i++) {
		if (seen[i] == chain)
			return true;
	}
	if (*n_seen >= AURORA_FENCE_SEEN_MAX) {
		*overflow = true;
		return false;
	}
	seen[(*n_seen)++] = dma_fence_get(chain);
	return false;
}

int aurora_shim_fence_leaves(struct dma_fence *head, struct dma_fence **out,
			     int capacity)
{
	struct dma_fence *stack[AURORA_FENCE_STACK_MAX];
	struct dma_fence *seen[AURORA_FENCE_SEEN_MAX];
	struct dma_fence *sub[AURORA_OUT_CHILDREN];
	/* The backlog and place of each kept output fence in @out, 0 for others. */
	u64 backlog[AURORA_FENCE_LEAVES_MAX], seq[AURORA_FENCE_LEAVES_MAX];
	unsigned int sp = 0, n_seen = 0, visits = 0;
	int n = 0, ret = 0;

	if (WARN_ON_ONCE(capacity > AURORA_FENCE_LEAVES_MAX))
		capacity = AURORA_FENCE_LEAVES_MAX;
	if (READ_ONCE(head->error) < 0)
		return -ECANCELED;

	stack[sp++] = dma_fence_get(head);
	while (sp) {
		struct dma_fence *cur = stack[--sp];
		struct dma_fence *last_chain = NULL;
		struct dma_fence_unwrap iter;
		struct dma_fence *f;

		if (READ_ONCE(cur->error) < 0) {
			dma_fence_put(cur);
			ret = -ECANCELED;
			goto err_cleanup;
		}
		dma_fence_unwrap_for_each(f, &iter, cur) {
			u64 b, s;
			unsigned int i, m;
			bool signaled;

			if (iter.chain && iter.chain != last_chain) {
				if (READ_ONCE(iter.chain->error) < 0) {
					dma_fence_put(iter.chain);
					dma_fence_put(cur);
					ret = -ECANCELED;
					goto err_cleanup;
				}
				if (dma_fence_is_chain(iter.chain)) {
					bool overflow = false;

					if (aurora_fence_seen_chain(seen, &n_seen,
								    iter.chain,
								    &overflow)) {
						dma_fence_put(iter.chain);
						break;
					}
					if (overflow) {
						dma_fence_put(iter.chain);
						dma_fence_put(cur);
						ret = -ENOSPC;
						goto err_cleanup;
					}
				}
				last_chain = iter.chain;
			}
			if (++visits > AURORA_FENCE_VISITS_MAX) {
				dma_fence_put(iter.chain);
				dma_fence_put(cur);
				ret = -ENOSPC;
				goto err_cleanup;
			}
			/* The signaled callback may itself publish an error. */
			signaled = aurora_shim_fence_is_signaled(f);
			if (READ_ONCE(f->error) < 0) {
				dma_fence_put(iter.chain);
				dma_fence_put(cur);
				ret = -ECANCELED;
				goto err_cleanup;
			}
			if (signaled)
				continue;
			/* @b is non-zero only for @f itself, a kept fence not resolved. */
			m = aurora_out_expand(f, sub, &b, &s);
			/* Resolve can publish an error with otherwise healthy children.
			 * Check again after taking the snapshot under the output lock.
			 */
			if (m && READ_ONCE(f->error) < 0) {
				while (m)
					dma_fence_put(sub[--m]);
				dma_fence_put(iter.chain);
				dma_fence_put(cur);
				ret = -ECANCELED;
				goto err_cleanup;
			}
			if (!m) {
				sub[0] = dma_fence_get(f);
				m = 1;
			}
			for (i = 0; i < m; i++) {
				bool nested = sub[i] != f && aurora_fence_is_container(sub[i]);
				int j;

				/* A signaled chain can still contain a failed member. */
				signaled = !nested && aurora_shim_fence_is_signaled(sub[i]);
				if (READ_ONCE(sub[i]->error) < 0) {
					while (i < m)
						dma_fence_put(sub[i++]);
					dma_fence_put(iter.chain);
					dma_fence_put(cur);
					ret = -ECANCELED;
					goto err_cleanup;
				}
				if (nested) {
					if (sp >= AURORA_FENCE_STACK_MAX) {
						while (i < m)
							dma_fence_put(sub[i++]);
						dma_fence_put(iter.chain);
						dma_fence_put(cur);
						ret = -ENOSPC;
						goto err_cleanup;
					}
					stack[sp++] = sub[i];
					continue;
				}
				if (signaled) {
					dma_fence_put(sub[i]);
					continue;
				}
				for (j = 0; j < n; j++) {
					if (out[j] == sub[i])
						break;
					if (b && backlog[j] == b) {
						if (s > seq[j]) {
							swap(out[j], sub[i]);
							seq[j] = s;
						}
						break;
					}
					if (sub[i]->context &&
					    out[j]->context == sub[i]->context) {
						if (dma_fence_is_later(sub[i], out[j]))
							swap(out[j], sub[i]);
						break;
					}
				}
				if (j < n) {
					dma_fence_put(sub[i]);
					continue;
				}
				if (n == capacity) {
					while (i < m)
						dma_fence_put(sub[i++]);
					dma_fence_put(iter.chain);
					dma_fence_put(cur);
					ret = -ENOSPC;
					goto err_cleanup;
				}
				backlog[n] = b;
				seq[n] = s;
				out[n++] = sub[i];
			}
		}
		dma_fence_put(cur);
	}

	while (n_seen)
		dma_fence_put(seen[--n_seen]);
	return n;

err_cleanup:
	while (sp)
		dma_fence_put(stack[--sp]);
	while (n_seen)
		dma_fence_put(seen[--n_seen]);
	while (n)
		dma_fence_put(out[--n]);
	return ret;
}

#ifdef CONFIG_ARM64
void aurora_shim_tlbi_vmalle1os(void)
{
	asm volatile(".arch armv8.4-a\n\tdsb sy\n\ttlbi vmalle1os\n\tdsb sy" : : : "memory");
}

void aurora_shim_tlbi_aside1os(u32 asid)
{
	u64 val = (u64)asid << 48;

	asm volatile(".arch armv8.4-a\n\tdsb sy\n\ttlbi aside1os, %0\n\tdsb sy"
		     : : "r"(val) : "memory");
}

static void aurora_shim_tlbi_vae1os(u32 asid, u64 va)
{
	u64 val = ((u64)asid << 48) | ((va >> 12) & 0xffffffffffcULL);

	asm volatile(".arch armv8.4-a\n\ttlbi vae1os, %0" : : "r"(val) : "memory");
}

void aurora_shim_tlbi_rvae1os_range(u32 asid, u64 va, u64 size)
{
	u64 pages = size >> 14, cur_va = va;

	aurora_shim_dsb_sy();
	while (pages > 0) {
		u32 scale = 0;
		u64 num, covered, arg;

		while (scale < 3 && (pages >> (5 * (scale + 1) + 1)) > 0)
			scale++;
		num = min_t(u64, 31, (pages >> (5 * scale + 1)));
		if (!num) {
			aurora_shim_tlbi_vae1os(asid, cur_va);
			cur_va += 16384;
			pages--;
			continue;
		}
		covered = (num + 1) << (5 * scale + 1);
		if (covered > pages) {
			num--;
			covered = (num + 1) << (5 * scale + 1);
		}
		arg = ((u64)asid << 48) | (2ULL << 46) | ((u64)scale << 44) |
		      (num << 39) | ((cur_va >> 14) & GENMASK_ULL(36, 0));
		asm volatile(".arch armv8.4-a\n\ttlbi rvae1os, %0" : : "r"(arg) : "memory");
		cur_va += covered << 14;
		pages -= covered;
	}
	aurora_shim_dsb_sy();
}

void aurora_shim_tlbi_pages(u32 asid, u64 va, u64 size)
{
	u64 page = va >> 14, end = (va + size + 16383) >> 14;

	aurora_shim_dsb_sy();
	for (; page < end; page++)
		aurora_shim_tlbi_vae1os(asid, page << 14);
	aurora_shim_dsb_sy();
}
#else
/* Non-ARM64 ordering fallback for TLBI. */
void aurora_shim_tlbi_vmalle1os(void) { smp_mb(); }
/* Non-ARM64 ordering fallback for ASID TLBI. */
void aurora_shim_tlbi_aside1os(u32 asid) { smp_mb(); }
void aurora_shim_tlbi_rvae1os_range(u32 asid, u64 va, u64 size) {}
void aurora_shim_tlbi_pages(u32 asid, u64 va, u64 size) {}
#endif

void aurora_shim_zero_wc(void *ptr, size_t len)
{
	memset_io((void __iomem __force *)ptr, 0, len);
}

#if IS_ENABLED(CONFIG_APPLE_MAILBOX)
struct apple_mbox *aurora_shim_mbox_get(struct device *dev, int idx)
{
	struct apple_mbox *mb = apple_mbox_get(dev, idx);

	return IS_ERR(mb) ? NULL : mb;
}

int aurora_shim_mbox_check_lifecycle(struct device *dev, int idx)
{
	struct apple_mbox *mb = apple_mbox_get(dev, idx);

	if (IS_ERR(mb))
		return PTR_ERR(mb);
	return apple_mbox_ascwrap_v6_require_safe_cpu_lifecycle(mb);
}

int aurora_shim_mbox_start_cpu(struct apple_mbox *mbox)
{
	return mbox ? apple_mbox_ascwrap_v6_start_cpu(mbox) : 0;
}

bool aurora_shim_mbox_stop_cpu(struct apple_mbox *mbox)
{
	return mbox && apple_mbox_ascwrap_v6_stop_cpu(mbox) == 0;
}
#else
struct apple_mbox *aurora_shim_mbox_get(struct device *dev, int idx) { return NULL; }
int aurora_shim_mbox_check_lifecycle(struct device *dev, int idx) { return -ENODEV; }
int aurora_shim_mbox_start_cpu(struct apple_mbox *mbox) { return 0; }
bool aurora_shim_mbox_stop_cpu(struct apple_mbox *mbox) { return false; }
#endif

int aurora_shim_psd_set(struct device *dev, const char *name, u32 target)
{
	struct resource *res;
	void __iomem *base;
	int i, ret = -ETIMEDOUT;

	if (!dev || !name)
		return -EINVAL;
	res = platform_get_resource_byname(to_platform_device(dev),
					   IORESOURCE_MEM, name);
	if (!res || resource_size(res) < 0xc0)
		return -ENODEV;

	base = (res->flags & IORESOURCE_MEM_NONPOSTED) ?
		ioremap_np(res->start, resource_size(res)) :
		ioremap(res->start, resource_size(res));
	if (!base)
		return -ENOMEM;

	if ((readl(base + 0x80) & 7) == target) {
		ret = 0;
		goto out;
	}

	writel(target, base + 0x90);
	/* Reading +0x80 clears +0xbc ack; poll ack first, then sample state. */
	for (i = 0; i < 1000; i++) {
		if ((readl(base + 0xbc) & BIT(0)) || i >= 5) {
			if ((readl(base + 0x80) & 7) == target) {
				ret = 0;
				break;
			}
		}
		usleep_range(1000, 1200);
	}
	if (ret)
		dev_err(dev, "Aurora GPU: PSD %s -> %u timed out\n",
			name, target);
out:
	iounmap(base);
	return ret;
}

#if IS_ENABLED(CONFIG_APPLE_RTKIT)
struct aurora_boot_log_ctx {
	struct apple_rtkit *rtk;
	u64 log_msg;
	const atomic_t *shmem_ready;
	const atomic_t *crashed;
	int result;
};

static void aurora_boot_log_cb(void *data)
{
	struct aurora_boot_log_ctx *ctx = data;
	unsigned long deadline = jiffies + msecs_to_jiffies(1000);

	while (!atomic_read(ctx->shmem_ready)) {
		if (atomic_read(ctx->crashed)) {
			ctx->result = -EIO;
			return;
		}
		if (time_after(jiffies, deadline)) {
			ctx->result = -ETIMEDOUT;
			return;
		}
		usleep_range(500, 1000);
	}
	ctx->result = apple_rtkit_send_message(ctx->rtk, 1, ctx->log_msg,
					       NULL, false);
}
#endif

int aurora_shim_rtkit_boot_with_log(struct apple_rtkit *rtk, u64 log_msg,
				    const atomic_t *shmem_ready,
				    const atomic_t *crashed)
{
#if IS_ENABLED(CONFIG_APPLE_RTKIT)
	struct aurora_boot_log_ctx ctx = {
		.rtk = rtk,
		.log_msg = log_msg,
		.shmem_ready = shmem_ready,
		.crashed = crashed,
	};
	int ret = apple_rtkit_boot_with(rtk, aurora_boot_log_cb, &ctx);

	return ret ? ret : ctx.result;
#else
	(void)rtk;
	(void)log_msg;
	(void)shmem_ready;
	(void)crashed;
	return 0;
#endif
}

u64 aurora_shim_available_bytes(void)
{
	return (u64)max_t(long, 0, si_mem_available()) << PAGE_SHIFT;
}

u64 aurora_shim_sys_ram_bytes(void)
{
	struct sysinfo si;

	si_meminfo(&si);
	return (u64)si.totalram * si.mem_unit;
}

u64 aurora_shim_timer_freq(void)
{
#ifdef CONFIG_ARM64
	u64 f = arch_timer_get_cntfrq();

	return f ? f : 24000000ULL;
#else
	return 24000000ULL;
#endif
}

u64 aurora_shim_timer_counter(void)
{
#ifdef CONFIG_ARM64
	return __arch_counter_get_cntpct();
#else
	return ktime_get_raw_ns();
#endif
}

u64 aurora_shim_coarse_now_ns(void)
{
	return ktime_get_coarse_ns();
}

int aurora_shim_of_read_u32_array(struct device *dev, const char *prop,
				  u32 *out, size_t count)
{
	if (!dev || !dev->of_node)
		return -ENODEV;
	return of_property_read_u32_array(dev->of_node, prop, out, count);
}

/* As in the G16 backend, only a native display handed over this boot
 * must be published before we power the GPU. Otherwise keep the boot fb.
 */
int aurora_shim_display_prepare(struct device *dev, const char *compat)
{
#if IS_ENABLED(CONFIG_DRM_APPLE)
	struct device_node *np = of_find_compatible_node(NULL, NULL, compat);
	int ret = 0;

	if (np && of_device_is_available(np))
		ret = apple_drm_link_device(dev, np);
	of_node_put(np);
	return ret;
#else
	return 0;
#endif
}

int aurora_shim_of_read_u32_array_exact(struct device *dev, const char *prop,
					u32 *out, size_t count)
{
	int n;

	if (!dev || !dev->of_node)
		return -ENODEV;
	n = of_property_count_u32_elems(dev->of_node, prop);
	if (n < 0)
		return n;
	if ((size_t)n != count)
		return -EINVAL;
	return of_property_read_u32_array(dev->of_node, prop, out, count);
}

int aurora_shim_of_read_u64_array_exact(struct device *dev, const char *prop,
					u64 *out, size_t count)
{
	int n;

	if (!dev || !dev->of_node)
		return -ENODEV;
	n = of_property_count_elems_of_size(dev->of_node, prop, sizeof(u64));
	if (n < 0)
		return n;
	if ((size_t)n != count)
		return -EINVAL;
	return of_property_read_u64_array(dev->of_node, prop, out, count);
}

int aurora_shim_of_read_chosen_string(const char *prop, char *out,
				      size_t max_len)
{
	const char *val = NULL;
	int ret;

	if (!prop || !out || !max_len)
		return -EINVAL;
	if (!of_chosen)
		return -ENOENT;
	ret = of_property_read_string(of_chosen, prop, &val);
	if (ret)
		return ret;
	if (!val || !*val)
		return -ENOENT;
	if (strscpy(out, val, max_len) < 0)
		return -E2BIG;
	return 0;
}

int aurora_shim_of_read_opps(struct device *dev, u32 *freq_mhz, u32 *volt_mv,
			     u32 *sram_mv, u32 *volt1_mv, u32 *sram1_mv,
			     u32 *lanes_out, size_t max_count)
{
	struct device_node *opp_np, *child;
	u32 lanes = 1;
	int n = 0;

	if (lanes_out)
		*lanes_out = 1;
	if (!dev || !dev->of_node || max_count < 2)
		return 0;

	opp_np = of_parse_phandle(dev->of_node, "operating-points-v2", 0);
	if (!opp_np)
		return 0;

	for_each_available_child_of_node(opp_np, child) {
		u64 hz = 0;
		u32 uv0 = 0, uv1 = 0, suv0 = 0, suv1 = 0;
		bool has_sram_prop = false;

		if ((size_t)n >= max_count) {
			of_node_put(child);
			break;
		}
		if (of_property_read_u64(child, "opp-hz", &hz))
			continue;
		if (of_property_read_u32_index(child, "opp-microvolt", 0, &uv0))
			continue;
		freq_mhz[n] = (u32)div_u64(hz, 1000000ULL);
		volt_mv[n] = uv0 / 1000U;

		if (!of_property_read_u32_index(child, "opp-microvolt-sram", 0, &suv0) &&
		    suv0 >= 100000U) {
			has_sram_prop = true;
			sram_mv[n] = max(volt_mv[n], suv0 / 1000U);
			if (!of_property_read_u32_index(child, "opp-microvolt", 1, &uv1) &&
			    uv1 >= 100000U) {
				lanes = 2;
				if (volt1_mv)
					volt1_mv[n] = uv1 / 1000U;
			} else if (volt1_mv) {
				volt1_mv[n] = volt_mv[n];
			}
			if (!of_property_read_u32_index(child, "opp-microvolt-sram", 1, &suv1) &&
			    suv1 >= 100000U) {
				if (sram1_mv)
					sram1_mv[n] = max(volt1_mv ? volt1_mv[n] : volt_mv[n],
							  suv1 / 1000U);
			} else if (sram1_mv) {
				sram1_mv[n] = sram_mv[n];
			}
		} else {
			if (!of_property_read_u32_index(child, "opp-microvolt", 1, &uv1) &&
			    uv1 >= 100000U)
				sram_mv[n] = max(volt_mv[n], uv1 / 1000U);
			else
				sram_mv[n] = max(volt_mv[n], 720U);
			if (volt1_mv)
				volt1_mv[n] = volt_mv[n];
			if (sram1_mv)
				sram1_mv[n] = sram_mv[n];
		}
		(void)has_sram_prop;
		n++;
	}
	of_node_put(opp_np);
	if (lanes_out)
		*lanes_out = lanes;
	return n;
}

int aurora_shim_of_read_opp_cells(struct device *dev, const char *table, u64 *hz,
				  u32 *core_uv, u32 *sram_uv, u32 *cells,
				  u32 *sram_cells, size_t max_cells,
				  size_t max_count)
{
	struct device_node *opp_np, *child;
	int n = 0, ret = 0;

	if (!dev || !dev->of_node)
		return -ENODEV;
	opp_np = of_parse_phandle(dev->of_node, table, 0);
	if (!opp_np)
		return -ENODEV;

	for_each_child_of_node(opp_np, child) {
		int nc, ns;

		if ((size_t)n >= max_count) {
			ret = -EINVAL;
			of_node_put(child);
			break;
		}
		nc = of_property_count_u32_elems(child, "opp-microvolt");
		ns = of_property_count_u32_elems(child, "opp-microvolt-sram");
		if (ns == -EINVAL)
			ns = 0;
		if (nc <= 0 || (size_t)nc > max_cells || ns < 0 ||
		    (size_t)ns > max_cells ||
		    of_property_read_u64(child, "opp-hz", &hz[n]) ||
		    of_property_read_u32_array(child, "opp-microvolt",
					       &core_uv[n * max_cells], nc) ||
		    (ns && of_property_read_u32_array(child, "opp-microvolt-sram",
						      &sram_uv[n * max_cells],
						      ns))) {
			ret = -EINVAL;
			of_node_put(child);
			break;
		}
		cells[n] = nc;
		sram_cells[n] = ns;
		n++;
	}
	of_node_put(opp_np);
	return ret ? ret : n;
}

int aurora_shim_of_read_aux_opps(struct device *dev, u32 *freq_mhz,
				 u32 *volt0_mv, u32 *volt1_mv,
				 u32 *sram_floor_mv_out, u32 *lanes_out,
				 size_t max_count)
{
	struct device_node *opp_np, *child;
	u32 floor_uv = 0, lanes = 1;
	int n = 0;

	if (sram_floor_mv_out)
		*sram_floor_mv_out = 0;
	if (lanes_out)
		*lanes_out = 1;
	if (!dev || !dev->of_node || max_count < 2)
		return 0;

	opp_np = of_parse_phandle(dev->of_node, "apple,afr-opp", 0);
	if (!opp_np)
		return 0;

	if (!of_property_read_u32(dev->of_node, "apple,csafr-min-sram-microvolt",
				  &floor_uv) && sram_floor_mv_out)
		*sram_floor_mv_out = floor_uv / 1000U;

	for_each_available_child_of_node(opp_np, child) {
		u64 hz = 0;
		u32 uv0 = 0, uv1 = 0;

		if ((size_t)n >= max_count) {
			of_node_put(child);
			break;
		}
		if (of_property_read_u64(child, "opp-hz", &hz))
			continue;
		if (of_property_read_u32_index(child, "opp-microvolt", 0, &uv0))
			continue;
		freq_mhz[n] = (u32)div_u64(hz, 1000000ULL);
		volt0_mv[n] = uv0 / 1000U;
		if (!of_property_read_u32_index(child, "opp-microvolt", 1, &uv1) &&
		    uv1 >= 100000U) {
			lanes = 2;
			if (volt1_mv)
				volt1_mv[n] = uv1 / 1000U;
		} else if (volt1_mv) {
			volt1_mv[n] = 0;
		}
		n++;
	}
	of_node_put(opp_np);
	if (lanes_out)
		*lanes_out = lanes;
	return n;
}

int aurora_shim_of_read_v27_2_opps(struct device *dev, const char *table,
				   u64 *hz, u32 *pwr_mw, u32 *volt_mv,
				   u32 *cells, size_t max_cells,
				   size_t max_count)
{
	struct device_node *opp_np, *child;
	int n = 0;

	if (!dev || !dev->of_node || !table || max_cells == 0 || max_count == 0)
		return -EINVAL;
	opp_np = of_parse_phandle(dev->of_node, table, 0);
	if (!opp_np)
		return -ENODEV;

	for_each_available_child_of_node(opp_np, child) {
		u64 f = 0;
		u32 pw = 0;
		int vc, j;

		if ((size_t)n >= max_count) {
			of_node_put(child);
			break;
		}
		if (of_property_read_u64(child, "opp-hz", &f))
			continue;
		vc = of_property_count_u32_elems(child, "opp-microvolt");
		if (vc <= 0 || (size_t)vc > max_cells) {
			of_node_put(child);
			of_node_put(opp_np);
			return -EINVAL;
		}
		for (j = 0; j < vc; j++) {
			u32 uv = 0;

			if (of_property_read_u32_index(child, "opp-microvolt", j, &uv)) {
				of_node_put(child);
				of_node_put(opp_np);
				return -EINVAL;
			}
			volt_mv[(size_t)n * max_cells + (size_t)j] = uv / 1000U;
		}
		if (!of_property_read_u32(child, "opp-microwatt", &pw))
			pwr_mw[n] = pw / 1000U;
		else
			pwr_mw[n] = 0;
		hz[n] = f;
		cells[n] = (u32)vc;
		n++;
	}
	of_node_put(opp_np);
	return n;
}

int aurora_shim_of_read_adt_sram(u8 *out, size_t max_bytes)
{
	struct device_node *np;
	const void *prop;
	int len = 0;

	if (!out || max_bytes == 0)
		return 0;
	np = of_find_node_by_path("/chosen/aurora-gpu-resources/sgx");
	if (!np)
		return 0;
	prop = of_get_property(np, "adt-perf-states-sram", &len);
	if (!prop || len <= 0 || (size_t)len > max_bytes) {
		of_node_put(np);
		return 0;
	}
	memcpy(out, prop, (size_t)len);
	of_node_put(np);
	return len;
}

int aurora_shim_of_read_u32_var(struct device *dev, const char *prop,
				u32 *out, size_t max_count)
{
	int count;

	if (!dev || !dev->of_node || !prop || !out || max_count == 0)
		return 0;
	count = of_property_count_u32_elems(dev->of_node, prop);
	if (count <= 0)
		return 0;
	if ((size_t)count > max_count)
		return -EINVAL;
	if (of_property_read_u32_array(dev->of_node, prop, out, (size_t)count))
		return -EINVAL;
	return count;
}

int aurora_shim_pmp_t602x_agx_vote(bool enable)
{
	return apple_pmp_t602x_agx_vote(enable);
}

static inline u32 aurora_adt_le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int aurora_adt_prop_end(const u8 *buf, size_t len, size_t at, size_t *end_out)
{
	u32 plen, padded;

	if (at > len || len - at < 36)
		return -EINVAL;
	plen = aurora_adt_le32(buf + at + 32) & 0x7fffffffU;
	if (plen > len || plen > 0x200000U)
		return -EINVAL;
	padded = (plen + 3U) & ~3U;
	if (padded > len - (at + 36))
		return -EINVAL;
	*end_out = at + 36 + padded;
	return 0;
}

static int aurora_adt_node_end(const u8 *buf, size_t len, size_t node,
			       unsigned int depth, unsigned int *nodes,
			       size_t *end_out)
{
	u32 n_props, n_children, i;
	size_t at;
	int ret;

	if (depth > 32 || *nodes >= 16384 || node > len || len - node < 8)
		return -EINVAL;
	(*nodes)++;
	n_props = aurora_adt_le32(buf + node);
	n_children = aurora_adt_le32(buf + node + 4);
	if (n_props > 4096 || n_children > 1024)
		return -EINVAL;
	at = node + 8;
	for (i = 0; i < n_props; i++) {
		ret = aurora_adt_prop_end(buf, len, at, &at);
		if (ret)
			return ret;
	}
	for (i = 0; i < n_children; i++) {
		ret = aurora_adt_node_end(buf, len, at, depth + 1, nodes, &at);
		if (ret)
			return ret;
	}
	*end_out = at;
	return 0;
}

static const u8 *aurora_adt_get_prop(const u8 *buf, size_t len, size_t node,
				     const char *name, size_t *plen_out)
{
	u32 n_props, i;
	size_t at, end, nlen = strlen(name);

	if (node > len || len - node < 8)
		return NULL;
	n_props = aurora_adt_le32(buf + node);
	if (n_props > 4096)
		return NULL;
	at = node + 8;
	for (i = 0; i < n_props; i++) {
		size_t klen;

		if (aurora_adt_prop_end(buf, len, at, &end))
			return NULL;
		klen = strnlen((const char *)(buf + at), 32);
		if (klen == nlen && memcmp(buf + at, name, nlen) == 0) {
			u32 plen = aurora_adt_le32(buf + at + 32) & 0x7fffffffU;

			if (plen_out)
				*plen_out = plen;
			return buf + at + 36;
		}
		at = end;
	}
	return NULL;
}

static int aurora_adt_find_child(const u8 *buf, size_t len, size_t node,
				 const char *child_name, size_t *child_out)
{
	u32 n_props, n_children, i;
	size_t at, target_len = strlen(child_name);

	if (node > len || len - node < 8)
		return -EINVAL;
	n_props = aurora_adt_le32(buf + node);
	n_children = aurora_adt_le32(buf + node + 4);
	if (n_props > 4096 || n_children > 1024)
		return -EINVAL;
	at = node + 8;
	for (i = 0; i < n_props; i++) {
		if (aurora_adt_prop_end(buf, len, at, &at))
			return -EINVAL;
	}
	for (i = 0; i < n_children; i++) {
		size_t nlen = 0, next_at = 0;
		unsigned int nodes = 0;
		const u8 *nm = aurora_adt_get_prop(buf, len, at, "name", &nlen);

		if (nm && nlen == target_len + 1 &&
		    memcmp(nm, child_name, target_len) == 0 &&
		    nm[target_len] == '\0') {
			*child_out = at;
			return 0;
		}
		if (aurora_adt_node_end(buf, len, at, 0, &nodes, &next_at))
			return -EINVAL;
		at = next_at;
	}
	return -ENOENT;
}

static u64 aurora_adt_le64(const u8 *p)
{
	return (u64)aurora_adt_le32(p) | ((u64)aurora_adt_le32(p + 4) << 32);
}

#define AURORA_ADT_CLASSIC_MAX_TABLES 8
#define AURORA_ADT_DIE_STRIDE 0x2000000000ULL

static bool aurora_adt_decode_aux(const u8 *data, size_t len,
				  u32 *dies_out, u32 *count_out,
				  u32 floor_mv_out[2], u32 freq_out[16],
				  u32 volt_out[2][16])
{
	u64 dies, count;
	size_t d, i;

	if (!data || len < 24)
		return false;
	dies = aurora_adt_le64(data);
	count = aurora_adt_le64(data + 8);
	if ((dies != 1 && dies != 2) || count < 2 || count > 16 ||
	    len != (size_t)(16 + dies * count * 16 + dies * 8))
		return false;
	for (d = 0; d < (size_t)dies; d++) {
		u64 floor_uv = aurora_adt_le64(data + 16 +
					       (size_t)(dies * count) * 16 +
					       d * 8);

		if (floor_uv < 100000ULL || floor_uv > 1300000ULL)
			return false;
		floor_mv_out[d] = (u32)(floor_uv / 1000ULL);
		for (i = 0; i < (size_t)count; i++) {
			size_t off = 16 + (d * (size_t)count + i) * 16;
			u64 uv = aurora_adt_le64(data + off);
			u64 hz = aurora_adt_le64(data + off + 8);
			u32 mhz;

			if (uv < 100000ULL || uv > 1300000ULL ||
			    hz < 1000000ULL || hz > 3000000000ULL)
				return false;
			mhz = (u32)(hz / 1000000ULL);
			if (d == 0)
				freq_out[i] = mhz;
			else if (mhz != freq_out[i])
				return false;
			volt_out[d][i] = (u32)((uv + 999ULL) / 1000ULL);
		}
	}
	*dies_out = (u32)dies;
	*count_out = (u32)count;
	return true;
}

static u32 aurora_adt_count_mccs(const u8 *buf, size_t sz, size_t arm_io,
				 u32 cs_dies, u32 afr_dies)
{
	size_t mcc = 0, plen = 0, at;
	const u8 *reg;
	u32 count = 0, die0_count = 0, die1_count = 0, dies;
	bool in_die1 = false;
	u64 die0_base = 0, next = 0;

	if (aurora_adt_find_child(buf, sz, arm_io, "mcc", &mcc))
		return 0;
	reg = aurora_adt_get_prop(buf, sz, mcc, "reg", &plen);
	if (!reg || (plen % 16) != 0)
		return 0;
	for (at = 0; at < plen; at += 16) {
		u64 base = aurora_adt_le64(reg + at);
		u64 size = aurora_adt_le64(reg + at + 8);

		if (size != 0x2000000ULL) {
			if (count != 0)
				return 0;
			continue;
		}
		if (base > U64_MAX - size)
			return 0;
		if (count == 0) {
			die0_base = base;
			die0_count = 1;
		} else if (base == next) {
			if (in_die1)
				die1_count++;
			else
				die0_count++;
		} else if (!in_die1 && die0_base <= U64_MAX - AURORA_ADT_DIE_STRIDE &&
			   base == die0_base + AURORA_ADT_DIE_STRIDE) {
			in_die1 = true;
			die1_count = 1;
		} else {
			return 0;
		}
		next = base + size;
		count++;
	}
	/* Each available clock table must cover the same dies as the MCC windows. */
	dies = in_die1 ? 2 : 1;
	if ((cs_dies && cs_dies != dies) || (afr_dies && afr_dies != dies))
		return 0;
	if (in_die1 && die1_count != die0_count)
		return 0;
	if (count < 1 || count > 64)
		return 0;
	return count;
}

static bool aurora_adt_match_layout_clusters(const u32 *freq,
					     const u32 core_mv[AURORA_ADT_CLASSIC_MAX_TABLES][32],
					     const u32 *sram_freq,
					     const u32 sram_mv[AURORA_ADT_CLASSIC_MAX_TABLES][32],
					     u32 tables, size_t rows,
					     const u8 *main_idx, const u8 *aux_idx,
					     u32 *freq_out, u32 *aux_out,
					     u32 *volt_out, u32 *sram_out,
					     size_t stride)
{
	size_t i;
	u32 t;

	for (i = 0; i < rows; i++) {
		u8 m = main_idx[i];
		u8 a = aux_idx[i];

		if (freq[m] != sram_freq[m] || freq[a] != sram_freq[a])
			return false;
		for (t = 0; t < tables; t++) {
			if (core_mv[t][m] != core_mv[t][a] ||
			    sram_mv[t][m] != sram_mv[t][a])
				return false;
		}
		freq_out[i] = freq[m];
		aux_out[i] = freq[a];
		for (t = 0; t < tables; t++) {
			volt_out[t * stride + i] = core_mv[t][m];
			sram_out[t * stride + i] = sram_mv[t][m];
		}
	}
	return true;
}

struct aurora_adt_raw_perf {
	u32 freq[32];
	u32 sram_freq[32];
	u32 volt[AURORA_ADT_CLASSIC_MAX_TABLES][32];
	u32 sram_volt[AURORA_ADT_CLASSIC_MAX_TABLES][32];
};

struct aurora_adt_gpu_classic {
	u32 rows;
	u32 tables;
	u32 freq_mhz[16];
	u32 aux_freq_mhz[16];
	u32 volt_mv[AURORA_ADT_CLASSIC_MAX_TABLES][16];
	u32 sram_mv[AURORA_ADT_CLASSIC_MAX_TABLES][16];
	u32 cs_dies;
	u32 cs_count;
	u32 cs_sram_floor_mv[2];
	u32 cs_freq_mhz[16];
	u32 cs_volt_mv[2][16];
	u32 afr_dies;
	u32 afr_count;
	u32 afr_sram_floor_mv[2];
	u32 afr_freq_mhz[16];
	u32 afr_volt_mv[2][16];
	u32 memory_controllers;
	u32 power_sample_clks;
	u32 avg_power_filter_tc_ms;
};

int aurora_shim_adt_read_gpu_classic(struct aurora_adt_gpu_classic *out);

int aurora_shim_adt_read_gpu_classic(struct aurora_adt_gpu_classic *out)
{
	static const u8 lay9_m[9]   = { 0, 1, 2, 3, 5, 7, 9, 11, 13 };
	static const u8 lay9_a[9]   = { 0, 1, 2, 3, 4, 6, 8, 10, 12 };
	static const u8 lay10_m[10] = { 0, 1, 2, 3, 5, 7, 9, 11, 13, 15 };
	static const u8 lay10_a[10] = { 0, 1, 2, 3, 4, 6, 8, 10, 12, 14 };
	static const u8 lay11_m[11] = { 0, 1, 2, 3, 4, 6, 8, 10, 12, 14, 15 };
	static const u8 lay11_a[11] = { 0, 1, 2, 3, 4, 5, 7, 9, 11, 13, 15 };
	struct device_node *rmem, *child;
	struct resource res;
	bool found = false;
	void *map;
	u8 *buf;
	struct aurora_adt_raw_perf *raw = NULL;
	size_t sz, arm_io = 0, sgx = 0, pmgr = 0, clpc = 0, plen = 0;
	const u8 *p_cnt, *p_tbl, *p_states, *p_sram, *p_cs, *p_afr, *p_clks, *p_tc;
	u32 count, tables = 1, i, t;
	int rows = 0;

	if (!out)
		return 0;
	memset(out, 0, sizeof(*out));

	rmem = of_find_node_by_path("/reserved-memory");
	if (!rmem)
		return 0;

	for_each_available_child_of_node(rmem, child) {
		const char *label = NULL;

		if (!of_device_is_compatible(child, "phram"))
			continue;
		if (of_property_read_string(child, "label", &label) ||
		    strcmp(label, "adt") != 0)
			continue;
		if (of_property_present(child, "reusable"))
			continue;
		if (of_address_to_resource(child, 0, &res) == 0) {
			found = true;
			of_node_put(child);
			break;
		}
	}
	of_node_put(rmem);
	if (!found)
		return 0;

	sz = (size_t)resource_size(&res);
	if (!res.start || sz < 64 || sz > 0x200000U)
		return 0;

	map = memremap(res.start, sz, MEMREMAP_WB);
	if (!map)
		return 0;
	buf = kvmalloc(sz, GFP_KERNEL);
	if (buf)
		memcpy(buf, map, sz);
	memunmap(map);
	if (!buf)
		return 0;

	raw = kzalloc_obj(*raw, GFP_KERNEL);
	if (!raw)
		goto out;

	if (aurora_adt_find_child(buf, sz, 0, "arm-io", &arm_io) ||
	    aurora_adt_find_child(buf, sz, arm_io, "sgx", &sgx))
		goto out;

	p_cnt = aurora_adt_get_prop(buf, sz, sgx, "perf-state-count", &plen);
	if (!p_cnt || plen != 4)
		goto out;
	count = aurora_adt_le32(p_cnt);
	if (count < 2 || count > 32)
		goto out;

	p_tbl = aurora_adt_get_prop(buf, sz, sgx, "perf-state-table-count", &plen);
	if (p_tbl) {
		if (plen != 4)
			goto out;
		tables = aurora_adt_le32(p_tbl);
		if (tables < 1 || tables > AURORA_ADT_CLASSIC_MAX_TABLES)
			goto out;
	}

	p_states = aurora_adt_get_prop(buf, sz, sgx, "perf-states", &plen);
	if (!p_states || plen < (size_t)tables * count * 8)
		goto out;
	p_sram = aurora_adt_get_prop(buf, sz, sgx, "perf-states-sram", &plen);
	if (!p_sram || plen < (size_t)tables * count * 8)
		goto out;

	for (t = 0; t < tables; t++) {
		const u8 *tc = p_states + (size_t)t * count * 8;
		const u8 *ts = p_sram + (size_t)t * count * 8;

		for (i = 0; i < count; i++) {
			u32 hz = aurora_adt_le32(tc + i * 8);
			u32 mv = aurora_adt_le32(tc + i * 8 + 4);
			u32 shz = aurora_adt_le32(ts + i * 8);
			u32 smv = aurora_adt_le32(ts + i * 8 + 4);

			if (hz > 3000000000U || shz > 3000000000U ||
			    ((i == 0) != (hz == 0)) || ((i == 0) != (shz == 0)) ||
			    mv < 100 || mv > 1100 || smv < 100 || smv > 1100)
				goto out;
			if (t == 0) {
				raw->freq[i] = hz / 1000000U;
				raw->sram_freq[i] = shz / 1000000U;
			} else if (hz / 1000000U != raw->freq[i] ||
				   shz / 1000000U != raw->sram_freq[i]) {
				goto out;
			}
			raw->volt[t][i] = mv;
			raw->sram_volt[t][i] = smv;
		}
	}

	if (count == 14 &&
	    aurora_adt_match_layout_clusters(raw->freq, raw->volt,
					     raw->sram_freq, raw->sram_volt,
					     tables, 9, lay9_m, lay9_a,
					     out->freq_mhz, out->aux_freq_mhz,
					     &out->volt_mv[0][0], &out->sram_mv[0][0], 16)) {
		rows = 9;
	} else if (count == 16 &&
		   aurora_adt_match_layout_clusters(raw->freq, raw->volt,
						    raw->sram_freq, raw->sram_volt,
						    tables, 10, lay10_m, lay10_a,
						    out->freq_mhz, out->aux_freq_mhz,
						    &out->volt_mv[0][0], &out->sram_mv[0][0], 16)) {
		rows = 10;
	} else if (count == 16 &&
		   aurora_adt_match_layout_clusters(raw->freq, raw->volt,
						    raw->sram_freq, raw->sram_volt,
						    tables, 11, lay11_m, lay11_a,
						    out->freq_mhz, out->aux_freq_mhz,
						    &out->volt_mv[0][0], &out->sram_mv[0][0], 16)) {
		rows = 11;
	} else if (count <= (tables > 1 ? 11U : 16U)) {
		bool ok = true;

		for (i = 0; i < count; i++) {
			if (raw->freq[i] != raw->sram_freq[i]) {
				ok = false;
				break;
			}
			out->freq_mhz[i] = raw->freq[i];
			out->aux_freq_mhz[i] = raw->freq[i];
			for (t = 0; t < tables; t++) {
				out->volt_mv[t][i] = raw->volt[t][i];
				out->sram_mv[t][i] = raw->sram_volt[t][i];
			}
		}
		if (ok)
			rows = (int)count;
	}

	if (rows >= 2) {
		out->rows = (u32)rows;
		out->tables = tables;
		p_cs = aurora_adt_get_prop(buf, sz, sgx, "cs-perf-states", &plen);
		if (p_cs)
			aurora_adt_decode_aux(p_cs, plen, &out->cs_dies,
					      &out->cs_count,
					      out->cs_sram_floor_mv,
					      out->cs_freq_mhz, out->cs_volt_mv);
		p_afr = aurora_adt_get_prop(buf, sz, sgx, "afr-perf-states", &plen);
		if (p_afr)
			aurora_adt_decode_aux(p_afr, plen, &out->afr_dies,
					      &out->afr_count,
					      out->afr_sram_floor_mv,
					      out->afr_freq_mhz, out->afr_volt_mv);
		out->memory_controllers = aurora_adt_count_mccs(buf, sz, arm_io,
								out->cs_dies, out->afr_dies);
		p_clks = aurora_adt_get_prop(buf, sz, sgx,
					     "gpu-pwr-sample-period-aic-clks", &plen);
		if (p_clks && plen == 4)
			out->power_sample_clks = aurora_adt_le32(p_clks);
		if (!aurora_adt_find_child(buf, sz, arm_io, "pmgr", &pmgr) &&
		    !aurora_adt_find_child(buf, sz, pmgr, "clpc", &clpc)) {
			p_tc = aurora_adt_get_prop(buf, sz, clpc,
						   "cpu-avg-limiter-input-tc", &plen);
			if (p_tc && plen == 4)
				out->avg_power_filter_tc_ms = aurora_adt_le32(p_tc);
		}
	}

out:
	kfree(raw);
	kvfree(buf);
	return rows;
}

int aurora_shim_adt_read_gpu_opps(u32 *freq_mhz, u32 *aux_freq_mhz,
				  u32 *volt_mv, u32 *sram_mv, size_t max_count);

int aurora_shim_adt_read_gpu_opps(u32 *freq_mhz, u32 *aux_freq_mhz,
				  u32 *volt_mv, u32 *sram_mv, size_t max_count)
{
	struct aurora_adt_gpu_classic *classic;
	int rows;
	size_t n, i;

	if (!freq_mhz || !aux_freq_mhz || !volt_mv || !sram_mv || max_count < 2)
		return 0;
	classic = kzalloc_obj(*classic, GFP_KERNEL);
	if (!classic)
		return 0;
	rows = aurora_shim_adt_read_gpu_classic(classic);
	if (rows < 2 || classic->tables != 1) {
		kfree(classic);
		return 0;
	}
	n = min_t(size_t, (size_t)rows, max_count);
	for (i = 0; i < n; i++) {
		freq_mhz[i] = classic->freq_mhz[i];
		aux_freq_mhz[i] = classic->aux_freq_mhz[i];
		volt_mv[i] = classic->volt_mv[0][i];
		sram_mv[i] = classic->sram_mv[0][i];
	}
	kfree(classic);
	return (int)n;
}

#define AURORA_CLPC_IDLE_MS 50
#define AURORA_CLPC_EFFORT_IDLE_MS 2
#define AURORA_CLPC_EFFORT_FULL 0x10000U
#define AURORA_CLPC_EFFORT_TABLE_MAX 16U
#define AURORA_CLPC_EFFORT_LIGHT_ENTER 160U
#define AURORA_CLPC_EFFORT_LIGHT_EXIT 180U
/*
 * Frequency-invariant continuous GPU effort controller (T6041 Balanced):
 *   work_norm = exec_permille * eff_win / 0x10000
 *   req_util  = ceil(exec_permille * eff_win * 16 / 10000)   (1.6x headroom)
 *   req_frame = ceil(max_run_us * eff_win / 4500)            (120 Hz margin)
 * Instant UP to smallest OPP >= max(req_util, req_frame); opp01 (338 MHz) is
 * bounded to <110/120 permille predicted duty and <3500/4000 us predicted run
 * (enter/stay) so high-fps light loads stay above FeedDetector's gap/duty gate.
 * Light loads (work_norm < 160 permille) descend immediately to max(down, 1)
 * and then to opp01 on the next window (400 ms total); moderate loads use
 * damped midpoint decay with 8% deadband and 1-window hold; FeedDetector
 * force_full from a sub-full rung snaps to FULL and holds 10 windows (~2 s).
 * In-flight wall-time lift guards: 5.0 ms at opp01, 6.5 ms at opp02..sub-full.
 */
#define AURORA_CLPC_HEADROOM_NUM 16U
#define AURORA_CLPC_HEADROOM_DEN 10U
#define AURORA_CLPC_FRAME_BUDGET_US 4500U
#define AURORA_CLPC_FRAME_FULL_US 8000U
#define AURORA_CLPC_SAT_PERMILLE 850U
#define AURORA_CLPC_OPP01_ENTER_DUTY_PERMILLE 110U
#define AURORA_CLPC_OPP01_STAY_DUTY_PERMILLE 120U
#define AURORA_CLPC_OPP01_ENTER_RUN_US 3500U
#define AURORA_CLPC_OPP01_STAY_RUN_US 4000U
#define AURORA_CLPC_DOWN_DEADBAND_PCT 8U
#define AURORA_CLPC_DOWN_HOLD_WINDOWS 1U
#define AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS 10U
#define AURORA_CLPC_LIFT_OPP01_US 5000U
#define AURORA_CLPC_LIFT_SUBFULL_US 6500U
#define AURORA_CLPC_LIFT_OPP01_NS \
	((u64)AURORA_CLPC_LIFT_OPP01_US * NSEC_PER_USEC)
#define AURORA_CLPC_LIFT_SUBFULL_NS \
	((u64)AURORA_CLPC_LIFT_SUBFULL_US * NSEC_PER_USEC)
#define AURORA_CLPC_PROFILE_BALANCED	0U
#define AURORA_CLPC_PROFILE_LOW_POWER	1U
#define AURORA_CLPC_PROFILE_PERFORMANCE	2U

struct aurora_clpc_ctx {
	struct apple_clpc_gpu *gpu;
	void *effort_ptr;
	aurora_clpc_in_flight_fn in_flight_fn;
	void *in_flight_arg;
	struct mutex lock;
	/* Serializes active transitions and effort writes, inside lock when both are held. */
	spinlock_t state_lock;
	atomic64_t poke_seq;
	struct work_struct wake_work;
	struct delayed_work idle_work;
	struct hrtimer effort_timer;
	struct hrtimer lift_timer;
	atomic_t active;
	atomic_t effort_held;
	atomic_t effort_value;
	atomic_t dying;
	u64 drain_seq;
	u64 busy_start_ns;
	u32 effort_table[AURORA_CLPC_EFFORT_TABLE_MAX];
	u32 effort_table_len;
	u32 effort_idx;
	u32 window_effort;
	u32 work_norm;
	u8 down_hold;
	bool force_full_hold;
	bool gpu_busy;
	bool busy_valid;
	bool effort_light;
	bool force_full;
	bool boost_busy;
	bool clpc_busy_scaled;
	u32 busy_permille;
	u32 busy_exec_permille;
	bool pmgr_tracked;
	bool pmgr_busy;
	bool demand_effort;
	bool split_effort;
	u32 demand_target;
	unsigned long last_poke_jiffies;
#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
	atomic_t kunit_active_calls;
	atomic_t kunit_inactive_calls;
	atomic_t kunit_clear_busy_calls;
	bool kunit_clpc_busy_valid;
	u32 kunit_last_clpc_busy;
	bool kunit_has_profile_override;
	u32 kunit_profile_override;
#endif
};

/*
 * Active demand-effort M5 context for immediate host-waiter lift from
 * aurora_out_enable_signaling().
 * Lock order: ctx->lock -> aurora_m5_effort_lock -> ctx->state_lock;
 *             dma_fence->lock -> aurora_m5_effort_lock -> ctx->state_lock.
 */
static DEFINE_SPINLOCK(aurora_m5_effort_lock);
static struct aurora_clpc_ctx *aurora_m5_effort_ctx;
static atomic_t aurora_m5_below_full = ATOMIC_INIT(0);

static inline void aurora_clpc_write_effort(void *ptr, u32 val)
{
	u32 *p = ptr;

	if (!p)
		return;
	WRITE_ONCE(p[1], 0);
	WRITE_ONCE(p[0], val);
	aurora_shim_clean_range(p, 64);
	aurora_shim_dsb_sy();
}

static inline void aurora_m5_sync_below_full(const struct aurora_clpc_ctx *ctx)
{
	bool below = ctx->demand_effort && ctx->effort_ptr &&
		     !atomic_read(&ctx->dying) && atomic_read(&ctx->active) &&
		     (u32)atomic_read(&ctx->effort_value) < AURORA_CLPC_EFFORT_FULL;

	if (ctx->demand_effort)
		atomic_set(&aurora_m5_below_full, below ? 1 : 0);
}

static void aurora_clpc_boost_for_waiter(void)
{
	struct aurora_clpc_ctx *ctx;
	unsigned long flags;

	if (likely(!atomic_read(&aurora_m5_below_full)))
		return;
	spin_lock_irqsave(&aurora_m5_effort_lock, flags);
	ctx = aurora_m5_effort_ctx;
	if (ctx) {
		spin_lock(&ctx->state_lock);
		if (!atomic_read(&ctx->dying) && atomic_read(&ctx->active) &&
		    ctx->demand_effort && ctx->effort_ptr &&
		    (u32)atomic_read(&ctx->effort_value) < AURORA_CLPC_EFFORT_FULL) {
			hrtimer_try_to_cancel(&ctx->effort_timer);
			ctx->demand_target = AURORA_CLPC_EFFORT_FULL;
			atomic_set(&ctx->effort_held, 1);
			atomic_set(&ctx->effort_value, AURORA_CLPC_EFFORT_FULL);
			aurora_clpc_write_effort(ctx->effort_ptr,
						 AURORA_CLPC_EFFORT_FULL);
			atomic_set(&aurora_m5_below_full, 0);
		}
		spin_unlock(&ctx->state_lock);
	}
	spin_unlock_irqrestore(&aurora_m5_effort_lock, flags);
}

static bool aurora_clpc_is_perf_profile(const struct aurora_clpc_ctx *ctx)
{
#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
	if (READ_ONCE(ctx->kunit_has_profile_override))
		return READ_ONCE(ctx->kunit_profile_override) ==
		       AURORA_CLPC_PROFILE_PERFORMANCE;
#endif
	if (!ctx->gpu)
		return false;
	return apple_clpc_gpu_profile(ctx->gpu) == PLATFORM_PROFILE_PERFORMANCE;
}

static void aurora_clpc_reset_continuous_locked(struct aurora_clpc_ctx *ctx)
{
	lockdep_assert_held(&ctx->state_lock);
	if (ctx->effort_table_len >= 2)
		WRITE_ONCE(ctx->effort_idx, ctx->effort_table_len - 1);
	else
		WRITE_ONCE(ctx->effort_idx, 0);
	ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
	ctx->work_norm = 0;
	ctx->down_hold = 0;
	ctx->force_full_hold = false;
	WRITE_ONCE(ctx->effort_light, false);
}

static bool aurora_clpc_effort_light_locked(const struct aurora_clpc_ctx *ctx)
{
	if (!ctx->busy_valid || !ctx->effort_light)
		return false;
	if (!ctx->demand_effort && ctx->effort_table_len >= 2 &&
	    (ctx->force_full || aurora_clpc_is_perf_profile(ctx) ||
	     ctx->effort_idx + 1 >= ctx->effort_table_len))
		return false;
	return true;
}

static u32 aurora_clpc_effort_target_locked(const struct aurora_clpc_ctx *ctx)
{
	if (ctx->demand_effort)
		return ctx->demand_target;
	if (ctx->effort_table_len < 2 || !ctx->busy_valid ||
	    ctx->force_full || aurora_clpc_is_perf_profile(ctx))
		return AURORA_CLPC_EFFORT_FULL;
	return ctx->effort_table[min(ctx->effort_idx,
				     ctx->effort_table_len - 1)];
}

static u32 aurora_clpc_scale_busy(u32 permille, u32 effort)
{
	return (u32)(((u64)permille * effort + (AURORA_CLPC_EFFORT_FULL >> 1)) /
		     AURORA_CLPC_EFFORT_FULL);
}

static u32 aurora_clpc_reported_busy_locked(const struct aurora_clpc_ctx *ctx,
					    bool *scaled)
{
	u32 target;

	if (ctx->effort_table_len >= 2 && !ctx->demand_effort &&
	    ctx->boost_busy) {
		*scaled = false;
		return 1000U;
	}
	target = aurora_clpc_effort_target_locked(ctx);
	if (ctx->effort_table_len >= 2 && !ctx->demand_effort &&
	    target < AURORA_CLPC_EFFORT_FULL) {
		*scaled = true;
		return ctx->work_norm;
	}
	*scaled = false;
	return ctx->busy_permille;
}

static void aurora_clpc_push_busy_locked(struct aurora_clpc_ctx *ctx,
					 u32 reported, bool scaled)
{
	lockdep_assert_held(&ctx->state_lock);
	WRITE_ONCE(ctx->clpc_busy_scaled, scaled);
#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
	WRITE_ONCE(ctx->kunit_last_clpc_busy, reported);
	WRITE_ONCE(ctx->kunit_clpc_busy_valid, true);
#endif
	if (ctx->gpu)
		apple_clpc_gpu_set_busy(ctx->gpu, reported);
}

static void aurora_clpc_clear_busy_locked(struct aurora_clpc_ctx *ctx)
{
	lockdep_assert_held(&ctx->state_lock);
	WRITE_ONCE(ctx->clpc_busy_scaled, false);
#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
	WRITE_ONCE(ctx->kunit_clpc_busy_valid, false);
	atomic_inc(&ctx->kunit_clear_busy_calls);
#endif
	if (ctx->gpu)
		apple_clpc_gpu_clear_busy(ctx->gpu);
}

static void aurora_clpc_gpu_set_inactive(struct aurora_clpc_ctx *ctx)
{
#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
	atomic_inc(&ctx->kunit_inactive_calls);
#endif
	if (ctx->gpu)
		apple_clpc_gpu_set_active(ctx->gpu, false);
}

static void aurora_clpc_restore_unscaled_busy_locked(struct aurora_clpc_ctx *ctx)
{
	if (ctx->clpc_busy_scaled && ctx->busy_valid) {
		u32 reported = (ctx->effort_table_len >= 2 &&
				!ctx->demand_effort && ctx->boost_busy) ?
			       1000U : ctx->busy_permille;

		aurora_clpc_push_busy_locked(ctx, reported, false);
	}
}

static bool aurora_clpc_need_effort_update(const struct aurora_clpc_ctx *ctx,
					   bool has_demand_val, u32 effort)
{
	u32 cur;

	if (!atomic_read(&ctx->effort_held))
		return true;
	cur = (u32)atomic_read(&ctx->effort_value);
	if (READ_ONCE(ctx->demand_effort))
		return has_demand_val && cur != effort;
	if (!cur)
		return true;
	if ((cur != AURORA_CLPC_EFFORT_FULL ||
	     READ_ONCE(ctx->clpc_busy_scaled)) &&
	    (READ_ONCE(ctx->force_full) || aurora_clpc_is_perf_profile(ctx)))
		return true;
	return false;
}

static bool aurora_clpc_effort_try_clear_locked(struct aurora_clpc_ctx *ctx)
{
	if (atomic_read(&ctx->dying) || !atomic_read(&ctx->effort_held))
		return false;
	if (ctx->gpu_busy || (u64)atomic64_read(&ctx->poke_seq) != ctx->drain_seq)
		return false;
	if (!ctx->split_effort || !aurora_clpc_effort_light_locked(ctx))
		return false;
	atomic_set(&ctx->effort_held, 0);
	atomic_set(&ctx->effort_value, 0);
	aurora_clpc_write_effort(ctx->effort_ptr, 0);
	aurora_m5_sync_below_full(ctx);
	return true;
}

static enum hrtimer_restart aurora_clpc_effort_timer_fn(struct hrtimer *timer)
{
	struct aurora_clpc_ctx *ctx =
		container_of(timer, struct aurora_clpc_ctx, effort_timer);
	unsigned long flags;

	spin_lock_irqsave(&ctx->state_lock, flags);
	aurora_clpc_effort_try_clear_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	return HRTIMER_NORESTART;
}

static u64 aurora_clpc_lift_ns_locked(const struct aurora_clpc_ctx *ctx)
{
	return ctx->effort_idx == 0 ? AURORA_CLPC_LIFT_OPP01_NS :
				      AURORA_CLPC_LIFT_SUBFULL_NS;
}

static void aurora_clpc_sync_lift_locked(struct aurora_clpc_ctx *ctx)
{
	u64 now_ns, elapsed_ns, lift_ns, rem_ns;

	lockdep_assert_held(&ctx->state_lock);
	if (atomic_read(&ctx->dying) || !ctx->gpu_busy ||
	    !atomic_read(&ctx->active) || ctx->demand_effort ||
	    ctx->effort_table_len < 2 ||
	    aurora_clpc_effort_target_locked(ctx) >= AURORA_CLPC_EFFORT_FULL) {
		hrtimer_try_to_cancel(&ctx->lift_timer);
		return;
	}
	now_ns = ktime_get_ns();
	if (!ctx->busy_start_ns || now_ns < ctx->busy_start_ns)
		ctx->busy_start_ns = now_ns;
	lift_ns = aurora_clpc_lift_ns_locked(ctx);
	elapsed_ns = now_ns - ctx->busy_start_ns;
	if (elapsed_ns >= lift_ns) {
		WRITE_ONCE(ctx->effort_idx, ctx->effort_table_len - 1);
		ctx->down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
		ctx->force_full_hold = false;
		ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
		hrtimer_try_to_cancel(&ctx->lift_timer);
		return;
	}
	rem_ns = lift_ns - elapsed_ns;
	hrtimer_start(&ctx->lift_timer, ns_to_ktime(rem_ns),
		      HRTIMER_MODE_REL_SOFT);
}

static bool aurora_clpc_lift_try_locked(struct aurora_clpc_ctx *ctx)
{
	u64 now_ns, lift_ns;

	lockdep_assert_held(&ctx->state_lock);
	if (atomic_read(&ctx->dying) || !ctx->gpu_busy ||
	    !atomic_read(&ctx->active) || ctx->demand_effort ||
	    ctx->effort_table_len < 2 ||
	    aurora_clpc_effort_target_locked(ctx) >= AURORA_CLPC_EFFORT_FULL)
		return false;
	if (!ctx->busy_start_ns)
		return false;
	now_ns = ktime_get_ns();
	lift_ns = aurora_clpc_lift_ns_locked(ctx);
	if (now_ns < ctx->busy_start_ns ||
	    now_ns - ctx->busy_start_ns < lift_ns)
		return false;
	WRITE_ONCE(ctx->effort_idx, ctx->effort_table_len - 1);
	ctx->down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
	ctx->force_full_hold = false;
	ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
	if (ctx->effort_ptr &&
	    (u32)atomic_read(&ctx->effort_value) != AURORA_CLPC_EFFORT_FULL) {
		atomic_set(&ctx->effort_held, 1);
		atomic_set(&ctx->effort_value, AURORA_CLPC_EFFORT_FULL);
		aurora_clpc_write_effort(ctx->effort_ptr,
					 AURORA_CLPC_EFFORT_FULL);
	}
	aurora_clpc_restore_unscaled_busy_locked(ctx);
	return true;
}

static enum hrtimer_restart aurora_clpc_lift_timer_fn(struct hrtimer *timer)
{
	struct aurora_clpc_ctx *ctx =
		container_of(timer, struct aurora_clpc_ctx, lift_timer);
	unsigned long flags;

	spin_lock_irqsave(&ctx->state_lock, flags);
	aurora_clpc_lift_try_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	return HRTIMER_NORESTART;
}

static void aurora_clpc_step_continuous_locked(struct aurora_clpc_ctx *ctx,
					       u32 clamped_exec,
					       u32 max_run_us,
					       bool forced_now)
{
	u32 n = ctx->effort_table_len;
	u32 top_idx = n - 1;
	u32 cur_idx = min(ctx->effort_idx, top_idx);
	u32 eff_win = forced_now ? AURORA_CLPC_EFFORT_FULL : ctx->window_effort;
	u32 eff0 = ctx->effort_table[0];
	u32 work_norm, min_idx, up_idx, next_idx, i;
	u64 pred_duty_0, pred_run_0, req_util, req_frame, req;
	bool opp01_ok;

	lockdep_assert_held(&ctx->state_lock);
	if (!eff_win || eff_win > AURORA_CLPC_EFFORT_FULL)
		eff_win = AURORA_CLPC_EFFORT_FULL;

	work_norm = aurora_clpc_scale_busy(clamped_exec, eff_win);
	ctx->work_norm = work_norm;

	if (work_norm < AURORA_CLPC_EFFORT_LIGHT_ENTER)
		WRITE_ONCE(ctx->effort_light, true);
	else if (work_norm >= AURORA_CLPC_EFFORT_LIGHT_EXIT)
		WRITE_ONCE(ctx->effort_light, false);

	if (forced_now) {
		WRITE_ONCE(ctx->effort_idx, top_idx);
		if (ctx->down_hold < AURORA_CLPC_DOWN_HOLD_WINDOWS)
			ctx->down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
		ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
		return;
	}

	pred_duty_0 = DIV_ROUND_UP_ULL((u64)clamped_exec * eff_win, eff0);
	pred_run_0 = DIV_ROUND_UP_ULL((u64)max_run_us * eff_win, eff0);
	if (cur_idx == 0)
		opp01_ok = pred_duty_0 < AURORA_CLPC_OPP01_STAY_DUTY_PERMILLE &&
			   pred_run_0 < AURORA_CLPC_OPP01_STAY_RUN_US;
	else
		opp01_ok = pred_duty_0 < AURORA_CLPC_OPP01_ENTER_DUTY_PERMILLE &&
			   pred_run_0 < AURORA_CLPC_OPP01_ENTER_RUN_US;
	min_idx = opp01_ok ? 0U : 1U;

	if (clamped_exec >= AURORA_CLPC_SAT_PERMILLE ||
	    max_run_us >= AURORA_CLPC_FRAME_FULL_US) {
		req = AURORA_CLPC_EFFORT_FULL;
	} else {
		req_util = DIV_ROUND_UP_ULL((u64)clamped_exec * eff_win *
					    AURORA_CLPC_HEADROOM_NUM,
					    (u64)AURORA_CLPC_HEADROOM_DEN *
					    1000U);
		req_frame = DIV_ROUND_UP_ULL((u64)max_run_us * eff_win,
					     AURORA_CLPC_FRAME_BUDGET_US);
		req = min_t(u64, AURORA_CLPC_EFFORT_FULL,
			    max(req_util, req_frame));
	}

	up_idx = top_idx;
	for (i = min_idx; i < n; i++) {
		if (ctx->effort_table[i] >= req) {
			up_idx = i;
			break;
		}
	}

	next_idx = cur_idx;
	if (up_idx > cur_idx) {
		next_idx = up_idx;
		ctx->down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
		ctx->force_full_hold = false;
	} else if (up_idx == cur_idx) {
		if (!ctx->force_full_hold)
			ctx->down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
	} else {
		u32 down_idx = cur_idx;

		for (i = min_idx; i < cur_idx; i++) {
			if (req * 100ULL <= (u64)ctx->effort_table[i] *
			    (100U - AURORA_CLPC_DOWN_DEADBAND_PCT)) {
				down_idx = i;
				break;
			}
		}
		if (down_idx < cur_idx) {
			if (ctx->force_full_hold && ctx->down_hold > 0) {
				ctx->down_hold--;
				if (!ctx->down_hold)
					ctx->force_full_hold = false;
			} else if (work_norm < AURORA_CLPC_EFFORT_LIGHT_ENTER) {
				next_idx = cur_idx > 1 ? max(down_idx, 1U) : 0U;
				ctx->down_hold = 0;
			} else if (ctx->down_hold > 0) {
				ctx->down_hold--;
			} else {
				next_idx = (cur_idx + down_idx) / 2;
			}
		} else if (!ctx->force_full_hold) {
			ctx->down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
		}
	}

	WRITE_ONCE(ctx->effort_idx, next_idx);
	ctx->window_effort = ctx->effort_table[next_idx];
}

static void aurora_clpc_wake_fn(struct work_struct *work)
{
	struct aurora_clpc_ctx *ctx =
		container_of(work, struct aurora_clpc_ctx, wake_work);

	mutex_lock(&ctx->lock);
	if (!atomic_read(&ctx->dying) && atomic_read(&ctx->active)) {
		if (ctx->pmgr_tracked && !ctx->pmgr_busy &&
		    apple_pmgr_gpu_busy_get() == 0)
			smp_store_release(&ctx->pmgr_busy, true);
		if (ctx->gpu)
			apple_clpc_gpu_set_active(ctx->gpu, true);
	}
	mutex_unlock(&ctx->lock);
}

void aurora_shim_clpc_quiesce(struct aurora_clpc_ctx *ctx)
{
	unsigned long flags;
	bool put_pmgr;

	if (!ctx)
		return;
	cancel_delayed_work_sync(&ctx->idle_work);
	cancel_work_sync(&ctx->wake_work);
	mutex_lock(&ctx->lock);
	spin_lock_irqsave(&ctx->state_lock, flags);
	atomic_set(&ctx->active, 0);
	atomic_set(&ctx->effort_held, 0);
	atomic_set(&ctx->effort_value, 0);
	WRITE_ONCE(ctx->gpu_busy, false);
	ctx->busy_start_ns = 0;
	WRITE_ONCE(ctx->busy_valid, false);
	aurora_clpc_reset_continuous_locked(ctx);
	WRITE_ONCE(ctx->force_full, false);
	WRITE_ONCE(ctx->boost_busy, false);
	ctx->busy_permille = 0;
	ctx->busy_exec_permille = 0;
	ctx->demand_target = 0;
	aurora_clpc_write_effort(ctx->effort_ptr, 0);
	aurora_m5_sync_below_full(ctx);
	aurora_clpc_clear_busy_locked(ctx);
	put_pmgr = ctx->pmgr_busy;
	WRITE_ONCE(ctx->pmgr_busy, false);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	hrtimer_cancel(&ctx->effort_timer);
	hrtimer_cancel(&ctx->lift_timer);
	aurora_clpc_gpu_set_inactive(ctx);
	if (put_pmgr)
		apple_pmgr_gpu_busy_put();
	mutex_unlock(&ctx->lock);
}

static void aurora_clpc_idle_fn(struct work_struct *work)
{
	struct aurora_clpc_ctx *ctx =
		container_of(to_delayed_work(work), struct aurora_clpc_ctx, idle_work);
	unsigned long idle_jiffies = msecs_to_jiffies(AURORA_CLPC_IDLE_MS);
	u64 seq = atomic64_read(&ctx->poke_seq);
	unsigned long flags, last, elapsed;
	bool put_pmgr;

	/* Sample the sequence before testing the idle interval. */
	smp_rmb();
	last = READ_ONCE(ctx->last_poke_jiffies);
	elapsed = jiffies - last;

	if (atomic_read(&ctx->dying))
		return;

	if (elapsed < idle_jiffies) {
		mod_delayed_work(system_dfl_wq, &ctx->idle_work,
				 max_t(unsigned long, 1, idle_jiffies - elapsed));
		return;
	}

	mutex_lock(&ctx->lock);
	if (atomic_read(&ctx->dying)) {
		mutex_unlock(&ctx->lock);
		return;
	}
	if (ctx->in_flight_fn && ctx->in_flight_fn(ctx->in_flight_arg)) {
		mutex_unlock(&ctx->lock);
		mod_delayed_work(system_dfl_wq, &ctx->idle_work, idle_jiffies);
		return;
	}
	spin_lock_irqsave(&ctx->state_lock, flags);
	if (atomic_read(&ctx->dying)) {
		spin_unlock_irqrestore(&ctx->state_lock, flags);
		mutex_unlock(&ctx->lock);
		return;
	}
	atomic_set(&ctx->active, 0);
	smp_mb();
	if (atomic64_read(&ctx->poke_seq) != seq || READ_ONCE(ctx->last_poke_jiffies) != last) {
		u32 eff = ctx->demand_effort ? ctx->demand_target :
					       AURORA_CLPC_EFFORT_FULL;

		atomic_set(&ctx->active, 1);
		WRITE_ONCE(ctx->gpu_busy, true);
		if (!ctx->busy_start_ns)
			ctx->busy_start_ns = ktime_get_ns();
		hrtimer_try_to_cancel(&ctx->effort_timer);
		hrtimer_try_to_cancel(&ctx->lift_timer);
		ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
		atomic_set(&ctx->effort_held, 1);
		atomic_set(&ctx->effort_value, eff);
		aurora_clpc_write_effort(ctx->effort_ptr, eff);
		aurora_m5_sync_below_full(ctx);
		if (!ctx->demand_effort)
			aurora_clpc_restore_unscaled_busy_locked(ctx);
		spin_unlock_irqrestore(&ctx->state_lock, flags);
		mutex_unlock(&ctx->lock);
		if (ctx->gpu)
			queue_work(system_dfl_wq, &ctx->wake_work);
		mod_delayed_work(system_dfl_wq, &ctx->idle_work, idle_jiffies);
		return;
	}

	atomic_set(&ctx->effort_held, 0);
	atomic_set(&ctx->effort_value, 0);
	WRITE_ONCE(ctx->gpu_busy, false);
	ctx->busy_start_ns = 0;
	aurora_clpc_reset_continuous_locked(ctx);
	WRITE_ONCE(ctx->force_full, false);
	WRITE_ONCE(ctx->boost_busy, false);
	ctx->busy_permille = 0;
	ctx->busy_exec_permille = 0;
	ctx->demand_target = 0;
	hrtimer_try_to_cancel(&ctx->effort_timer);
	hrtimer_try_to_cancel(&ctx->lift_timer);
	aurora_clpc_write_effort(ctx->effort_ptr, 0);
	aurora_m5_sync_below_full(ctx);
	if (ctx->effort_table_len < 2 || ctx->demand_effort ||
	    aurora_clpc_is_perf_profile(ctx) || !ctx->busy_valid) {
		WRITE_ONCE(ctx->busy_valid, false);
		WRITE_ONCE(ctx->clpc_busy_scaled, false);
		/*
		 * Leave the CLPC busy share alone here: power::ClpcBusyShare
		 * owns it across 50-100 ms gaps and clears it on IdleReset
		 * after CLPC_BUSY_IDLE_RESET_NS (100 ms).
		 */
	} else {
		/*
		 * Keep busy_valid=true at 0 permille across Balanced/Low-Power
		 * lulls on continuous-table chips so the next light frame wakes
		 * at level 0 instead of slamming CLPC's unknown/top DCS 5
		 * column for 400 ms, while resetting effort_idx to FULL keeps
		 * cold heavy bursts at full 0x10000 effort until a fresh window
		 * is measured.
		 */
		aurora_clpc_push_busy_locked(ctx, 0, false);
	}
	put_pmgr = ctx->pmgr_busy;
	WRITE_ONCE(ctx->pmgr_busy, false);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	aurora_clpc_gpu_set_inactive(ctx);
	if (put_pmgr)
		apple_pmgr_gpu_busy_put();
	mutex_unlock(&ctx->lock);
}

static void aurora_clpc_ctx_init(struct aurora_clpc_ctx *ctx,
				 struct apple_clpc_gpu *gpu)
{
	ctx->gpu = gpu;
	mutex_init(&ctx->lock);
	spin_lock_init(&ctx->state_lock);
	atomic64_set(&ctx->poke_seq, 0);
	INIT_WORK(&ctx->wake_work, aurora_clpc_wake_fn);
	INIT_DELAYED_WORK(&ctx->idle_work, aurora_clpc_idle_fn);
	hrtimer_setup(&ctx->effort_timer, aurora_clpc_effort_timer_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);
	hrtimer_setup(&ctx->lift_timer, aurora_clpc_lift_timer_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);
	ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
	ctx->down_hold = 0;
	ctx->force_full_hold = false;
	atomic_set(&ctx->active, 0);
	atomic_set(&ctx->effort_held, 0);
	atomic_set(&ctx->effort_value, 0);
}

int aurora_shim_clpc_get(struct device *dev, struct aurora_clpc_ctx **out)
{
	struct apple_clpc_gpu *gpu = NULL;
	struct aurora_clpc_ctx *ctx;
	int ret;

	*out = NULL;
	if (!dev)
		return 0;

	ret = apple_clpc_gpu_get(dev, &gpu);
	if (ret == -EPROBE_DEFER || ret == -ENOMEM)
		return ret;
	if (ret)
		gpu = NULL;

	if (!gpu && !IS_ENABLED(CONFIG_APPLE_PMGR_MISC))
		return 0;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		if (gpu)
			apple_clpc_gpu_put(gpu);
		return -ENOMEM;
	}
	aurora_clpc_ctx_init(ctx, gpu);
	/* Only track PMGR GPU busy directly on chips without a CLPC GPU input. */
	if (!apple_clpc_gpu_has_demand(gpu) && IS_ENABLED(CONFIG_APPLE_PMGR_MISC)) {
		apple_pmgr_gpu_tracking_start();
		ctx->pmgr_tracked = true;
	}
	*out = ctx;
	return 0;
}

bool aurora_shim_clpc_has_gpu(const struct aurora_clpc_ctx *ctx)
{
	return ctx && ctx->gpu;
}

u32 aurora_shim_clpc_power_cap_level(const struct aurora_clpc_ctx *ctx,
				     u32 *max_level)
{
	unsigned int max_lvl = 0;
	unsigned int lvl = 0;

	if (ctx && ctx->gpu)
		lvl = apple_clpc_gpu_power_cap_level(ctx->gpu, &max_lvl);
	if (max_level)
		*max_level = max_lvl;
	return lvl;
}

void aurora_shim_clpc_set_in_flight_cb(struct aurora_clpc_ctx *ctx,
				       aurora_clpc_in_flight_fn fn, void *arg)
{
	if (!ctx)
		return;
	mutex_lock(&ctx->lock);
	ctx->in_flight_fn = fn;
	ctx->in_flight_arg = arg;
	mutex_unlock(&ctx->lock);
}

void aurora_shim_clpc_set_effort_table(struct aurora_clpc_ctx *ctx,
				       const u32 *efforts, u32 count)
{
	u32 valid_table[AURORA_CLPC_EFFORT_TABLE_MAX];
	u32 valid_count = 0, i;
	unsigned long flags;

	if (!ctx)
		return;
	if (efforts && count >= 2 && count <= AURORA_CLPC_EFFORT_TABLE_MAX) {
		bool ok = true;
		u32 prev = 0;

		for (i = 0; i < count; i++) {
			u32 val = efforts[i];

			if (!val || val <= prev || val > AURORA_CLPC_EFFORT_FULL) {
				ok = false;
				break;
			}
			valid_table[i] = val;
			prev = val;
		}
		if (ok && valid_table[count - 1] == AURORA_CLPC_EFFORT_FULL)
			valid_count = count;
	}

	mutex_lock(&ctx->lock);
	spin_lock_irqsave(&ctx->state_lock, flags);
	if (valid_count >= 2) {
		u32 old_target = aurora_clpc_effort_target_locked(ctx);
		u32 old_len = ctx->effort_table_len;
		u32 new_idx = valid_count - 1;

		memcpy(ctx->effort_table, valid_table,
		       valid_count * sizeof(u32));
		WRITE_ONCE(ctx->effort_table_len, valid_count);
		if (old_len >= 2) {
			for (i = 0; i < valid_count; i++) {
				if (ctx->effort_table[i] >= old_target) {
					new_idx = i;
					break;
				}
			}
			WRITE_ONCE(ctx->effort_idx, new_idx);
			if (ctx->window_effort < ctx->effort_table[new_idx])
				ctx->window_effort = ctx->effort_table[new_idx];
		} else {
			WRITE_ONCE(ctx->effort_idx, valid_count - 1);
			ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
			ctx->down_hold = 0;
			ctx->force_full_hold = false;
		}
	} else {
		WRITE_ONCE(ctx->effort_table_len, 0);
		WRITE_ONCE(ctx->effort_idx, 0);
		ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
		ctx->down_hold = 0;
		ctx->force_full_hold = false;
	}
	if (!atomic_read(&ctx->dying) && !ctx->demand_effort) {
		u32 target;

		aurora_clpc_sync_lift_locked(ctx);
		target = aurora_clpc_effort_target_locked(ctx);

		if (ctx->effort_ptr && atomic_read(&ctx->active) &&
		    atomic_read(&ctx->effort_held) &&
		    (u32)atomic_read(&ctx->effort_value) != target) {
			atomic_set(&ctx->effort_value, target);
			aurora_clpc_write_effort(ctx->effort_ptr, target);
		}
		if (target == AURORA_CLPC_EFFORT_FULL) {
			aurora_clpc_restore_unscaled_busy_locked(ctx);
		} else if (ctx->busy_valid && ctx->clpc_busy_scaled) {
			bool scaled = false;
			u32 reported =
				aurora_clpc_reported_busy_locked(ctx, &scaled);

			aurora_clpc_push_busy_locked(ctx, reported, scaled);
		}
	}
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	mutex_unlock(&ctx->lock);
}

void aurora_shim_clpc_set_force_full(struct aurora_clpc_ctx *ctx,
				     bool force_full, bool boost_busy)
{
	unsigned long flags;

	if (!ctx || atomic_read(&ctx->dying))
		return;
	if (READ_ONCE(ctx->force_full) == force_full &&
	    READ_ONCE(ctx->boost_busy) == boost_busy)
		return;
	spin_lock_irqsave(&ctx->state_lock, flags);
	if (!atomic_read(&ctx->dying) &&
	    (ctx->force_full != force_full || ctx->boost_busy != boost_busy)) {
		bool force_changed = ctx->force_full != force_full;
		bool boost_changed = ctx->boost_busy != boost_busy;
		bool boost_rising = boost_busy && !ctx->boost_busy;

		if (ctx->force_full || force_full)
			ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
		WRITE_ONCE(ctx->force_full, force_full);
		WRITE_ONCE(ctx->boost_busy, boost_busy);
		if (ctx->effort_table_len >= 2 && !ctx->demand_effort &&
		    boost_rising &&
		    (ctx->effort_idx < ctx->effort_table_len - 1 ||
		     ctx->force_full_hold)) {
			WRITE_ONCE(ctx->effort_idx,
				   ctx->effort_table_len - 1);
			ctx->down_hold = AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS;
			ctx->force_full_hold = true;
		}
		if (ctx->effort_table_len >= 2 && !ctx->demand_effort &&
		    force_changed) {
			aurora_clpc_sync_lift_locked(ctx);
			if (force_full) {
				hrtimer_try_to_cancel(&ctx->effort_timer);
				if (ctx->effort_ptr && atomic_read(&ctx->active) &&
				    (READ_ONCE(ctx->gpu_busy) ||
				     atomic_read(&ctx->effort_held)) &&
				    (u32)atomic_read(&ctx->effort_value) !=
				    AURORA_CLPC_EFFORT_FULL) {
					atomic_set(&ctx->effort_held, 1);
					atomic_set(&ctx->effort_value,
						   AURORA_CLPC_EFFORT_FULL);
					aurora_clpc_write_effort(ctx->effort_ptr,
								 AURORA_CLPC_EFFORT_FULL);
				}
			} else if (ctx->effort_ptr && atomic_read(&ctx->active) &&
				   atomic_read(&ctx->effort_held)) {
				u32 target = aurora_clpc_effort_target_locked(ctx);

				if ((u32)atomic_read(&ctx->effort_value) != target) {
					atomic_set(&ctx->effort_value, target);
					aurora_clpc_write_effort(ctx->effort_ptr, target);
				}
			}
		}
		if (ctx->effort_table_len >= 2 && !ctx->demand_effort &&
		    ctx->busy_valid && (boost_changed || force_changed)) {
			bool scaled = false;
			u32 reported =
				aurora_clpc_reported_busy_locked(ctx, &scaled);

			aurora_clpc_push_busy_locked(ctx, reported, scaled);
		}
	}
	spin_unlock_irqrestore(&ctx->state_lock, flags);
}

void aurora_shim_clpc_set_effort(struct aurora_clpc_ctx *ctx, void *effort_ptr,
				 bool demand_effort, bool split_effort)
{
	unsigned long flags;

	if (!ctx)
		return;
	mutex_lock(&ctx->lock);
	spin_lock_irqsave(&aurora_m5_effort_lock, flags);
	spin_lock(&ctx->state_lock);
	ctx->effort_ptr = effort_ptr;
	WRITE_ONCE(ctx->demand_effort, demand_effort);
	WRITE_ONCE(ctx->split_effort, effort_ptr && split_effort);
	if (effort_ptr && demand_effort && !atomic_read(&ctx->dying)) {
		aurora_m5_effort_ctx = ctx;
	} else if (aurora_m5_effort_ctx == ctx) {
		aurora_m5_effort_ctx = NULL;
		atomic_set(&aurora_m5_below_full, 0);
	}
	if (!effort_ptr) {
		atomic_set(&ctx->effort_held, 0);
		atomic_set(&ctx->effort_value, 0);
	} else if (atomic_read(&ctx->effort_held) && !atomic_read(&ctx->dying)) {
		u32 target;

		if (!ctx->demand_effort)
			aurora_clpc_sync_lift_locked(ctx);
		target = aurora_clpc_effort_target_locked(ctx);
		atomic_set(&ctx->effort_value, target);
		aurora_clpc_write_effort(effort_ptr, target);
		if (!ctx->demand_effort && target == AURORA_CLPC_EFFORT_FULL)
			aurora_clpc_restore_unscaled_busy_locked(ctx);
	}
	aurora_m5_sync_below_full(ctx);
	spin_unlock(&ctx->state_lock);
	spin_unlock_irqrestore(&aurora_m5_effort_lock, flags);
	if (!effort_ptr || !split_effort)
		hrtimer_cancel(&ctx->effort_timer);
	if (!effort_ptr)
		hrtimer_cancel(&ctx->lift_timer);
	mutex_unlock(&ctx->lock);
}

void aurora_shim_clpc_poke_effort(struct aurora_clpc_ctx *ctx, u32 effort,
				  u64 seen_waits)
{
	unsigned long flags;
	bool need_wake = false;

	if (!ctx || atomic_read(&ctx->dying))
		return;
	if (ctx->gpu)
		apple_clpc_gpu_set_active(ctx->gpu, true);
#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
	atomic_inc(&ctx->kunit_active_calls);
#endif
	atomic64_inc_return(&ctx->poke_seq);
	WRITE_ONCE(ctx->last_poke_jiffies, jiffies);
	/* Pair with the idle worker's and drain handler's barriers. */
	smp_mb();
	if (unlikely(!atomic_read(&ctx->active) ||
		     aurora_clpc_need_effort_update(ctx, true, effort) ||
		     !READ_ONCE(ctx->gpu_busy))) {
		spin_lock_irqsave(&ctx->state_lock, flags);
		if (!atomic_read(&ctx->dying)) {
			bool was_active = atomic_read(&ctx->active) != 0;
			bool was_held = atomic_read(&ctx->effort_held) != 0;
			u32 target;

			if (ctx->force_full || aurora_clpc_is_perf_profile(ctx))
				ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
			if (!ctx->gpu_busy) {
				WRITE_ONCE(ctx->gpu_busy, true);
				ctx->busy_start_ns = ktime_get_ns();
			}
			hrtimer_try_to_cancel(&ctx->effort_timer);
			if (!was_active) {
				atomic_set(&ctx->active, 1);
				need_wake = true;
			}
			if (ctx->demand_effort) {
				if (effort < AURORA_CLPC_EFFORT_FULL &&
				    ctx->effort_ptr) {
					atomic_set(&aurora_m5_below_full, 1);
					/*
					 * Dekker pairing with aurora_out_enable_signaling():
					 * order below_full=1 before reading waiter counters.
					 */
					smp_mb();
					if (atomic_read(&aurora_out_waiters) > 0 ||
					    (u64)atomic64_read(&aurora_out_waits) != seen_waits)
						effort = AURORA_CLPC_EFFORT_FULL;
				}
				ctx->demand_target = effort;
				target = effort;
			} else {
				aurora_clpc_sync_lift_locked(ctx);
				target = aurora_clpc_effort_target_locked(ctx);
				if (target > ctx->window_effort)
					ctx->window_effort = target;
			}
			if (!was_active || !was_held ||
			    (u32)atomic_read(&ctx->effort_value) != target) {
				atomic_set(&ctx->effort_held, 1);
				atomic_set(&ctx->effort_value, target);
				aurora_clpc_write_effort(ctx->effort_ptr, target);
			}
			aurora_m5_sync_below_full(ctx);
			if (!ctx->demand_effort &&
			    target == AURORA_CLPC_EFFORT_FULL)
				aurora_clpc_restore_unscaled_busy_locked(ctx);
		}
		spin_unlock_irqrestore(&ctx->state_lock, flags);
		if (need_wake) {
			if (ctx->gpu)
				queue_work(system_dfl_wq, &ctx->wake_work);
			mod_delayed_work(system_dfl_wq, &ctx->idle_work,
					 msecs_to_jiffies(AURORA_CLPC_IDLE_MS));
		}
	}

	/*
	 * On chips without a CLPC GPU input, confirm apple-pmgr-misc fabric,
	 * DCS, and display rails synchronously before ringing the GPU doorbell
	 * and retry on the next poke if a prior call raced suspend (-EAGAIN).
	 * Checking need_wake || !smp_load_acquire(&ctx->pmgr_busy) serializes
	 * behind any in-progress idle/quiesce clear_active() under ctx->lock.
	 */
	if (ctx->pmgr_tracked &&
	    unlikely(need_wake || !smp_load_acquire(&ctx->pmgr_busy))) {
		mutex_lock(&ctx->lock);
		if (!atomic_read(&ctx->dying) && atomic_read(&ctx->active) &&
		    !ctx->pmgr_busy && apple_pmgr_gpu_busy_get() == 0) {
			smp_store_release(&ctx->pmgr_busy, true);
			mod_delayed_work(system_dfl_wq, &ctx->idle_work,
					 msecs_to_jiffies(AURORA_CLPC_IDLE_MS));
		}
		mutex_unlock(&ctx->lock);
	}
}

void aurora_shim_clpc_repoke_effort(struct aurora_clpc_ctx *ctx)
{
	unsigned long flags;
	bool need_wake = false;

	if (!ctx || atomic_read(&ctx->dying))
		return;
	atomic64_inc_return(&ctx->poke_seq);
	WRITE_ONCE(ctx->last_poke_jiffies, jiffies);
	/* Pair with the idle worker's and drain handler's barriers. */
	smp_mb();
	if (unlikely(!atomic_read(&ctx->active) ||
		     aurora_clpc_need_effort_update(ctx, false, 0) ||
		     !READ_ONCE(ctx->gpu_busy))) {
		spin_lock_irqsave(&ctx->state_lock, flags);
		if (!atomic_read(&ctx->dying)) {
			bool was_active = atomic_read(&ctx->active) != 0;
			bool was_held = atomic_read(&ctx->effort_held) != 0;
			u32 target;

			if (ctx->force_full || aurora_clpc_is_perf_profile(ctx))
				ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
			if (!ctx->gpu_busy) {
				WRITE_ONCE(ctx->gpu_busy, true);
				ctx->busy_start_ns = ktime_get_ns();
			}
			hrtimer_try_to_cancel(&ctx->effort_timer);
			if (!was_active) {
				atomic_set(&ctx->active, 1);
				need_wake = true;
			}
			if (!ctx->demand_effort)
				aurora_clpc_sync_lift_locked(ctx);
			target = aurora_clpc_effort_target_locked(ctx);
			if (!ctx->demand_effort && target > ctx->window_effort)
				ctx->window_effort = target;
			if (!was_active || !was_held ||
			    (u32)atomic_read(&ctx->effort_value) != target) {
				atomic_set(&ctx->effort_held, 1);
				atomic_set(&ctx->effort_value, target);
				aurora_clpc_write_effort(ctx->effort_ptr, target);
			}
			aurora_m5_sync_below_full(ctx);
			if (!ctx->demand_effort &&
			    target == AURORA_CLPC_EFFORT_FULL)
				aurora_clpc_restore_unscaled_busy_locked(ctx);
		}
		spin_unlock_irqrestore(&ctx->state_lock, flags);
		if (need_wake) {
			if (ctx->gpu)
				apple_clpc_gpu_set_active(ctx->gpu, true);
			if (ctx->gpu || ctx->pmgr_tracked)
				queue_work(system_dfl_wq, &ctx->wake_work);
			mod_delayed_work(system_dfl_wq, &ctx->idle_work,
					 msecs_to_jiffies(AURORA_CLPC_IDLE_MS));
		}
	}
}

bool aurora_shim_clpc_is_ultra_light(const struct aurora_clpc_ctx *ctx)
{
	if (!ctx || atomic_read(&ctx->dying))
		return false;
	return !READ_ONCE(ctx->demand_effort) &&
	       READ_ONCE(ctx->effort_table_len) >= 2 &&
	       READ_ONCE(ctx->busy_valid) &&
	       READ_ONCE(ctx->effort_idx) == 0 &&
	       !READ_ONCE(ctx->force_full) &&
	       !aurora_clpc_is_perf_profile(ctx);
}

u64 aurora_shim_clpc_poke_seq(const struct aurora_clpc_ctx *ctx)
{
	u64 seq;

	if (!ctx)
		return 0;
	seq = (u64)atomic64_read(&ctx->poke_seq);
	/* Order the snapshot before the caller's in-flight slot check. */
	smp_mb();
	return seq;
}

void aurora_shim_clpc_drained(struct aurora_clpc_ctx *ctx, u64 poke_seq)
{
	unsigned long flags;

	if (!ctx || atomic_read(&ctx->dying))
		return;
	spin_lock_irqsave(&ctx->state_lock, flags);
	if (!atomic_read(&ctx->dying) && ctx->gpu_busy) {
		if (ctx->force_full || aurora_clpc_is_perf_profile(ctx))
			ctx->window_effort = AURORA_CLPC_EFFORT_FULL;
		WRITE_ONCE(ctx->gpu_busy, false);
		/* Pair with poke()'s barrier after incrementing poke_seq. */
		smp_mb();
		if ((u64)atomic64_read(&ctx->poke_seq) != poke_seq) {
			WRITE_ONCE(ctx->gpu_busy, true);
			ctx->busy_start_ns = ktime_get_ns();
			aurora_clpc_sync_lift_locked(ctx);
			spin_unlock_irqrestore(&ctx->state_lock, flags);
			return;
		}
		ctx->busy_start_ns = 0;
		hrtimer_try_to_cancel(&ctx->lift_timer);
		ctx->drain_seq = poke_seq;
		if (ctx->effort_ptr && ctx->split_effort &&
		    atomic_read(&ctx->active) &&
		    atomic_read(&ctx->effort_held) &&
		    atomic_read(&ctx->effort_value) &&
		    aurora_clpc_effort_light_locked(ctx))
			hrtimer_start(&ctx->effort_timer,
				      ms_to_ktime(AURORA_CLPC_EFFORT_IDLE_MS),
				      HRTIMER_MODE_REL_SOFT);
	}
	spin_unlock_irqrestore(&ctx->state_lock, flags);
}

void aurora_shim_clpc_set_power_mw(struct aurora_clpc_ctx *ctx, u32 power_mw)
{
	if (!ctx || !ctx->gpu || atomic_read(&ctx->dying))
		return;
	apple_clpc_gpu_set_power_mw(ctx->gpu, power_mw);
}

void aurora_shim_clpc_set_busy_exec(struct aurora_clpc_ctx *ctx,
				    u32 permille, u32 exec_permille,
				    u32 max_run_us)
{
	unsigned long flags;
	u32 clamped, clamped_exec;

	if (!ctx || atomic_read(&ctx->dying))
		return;
	clamped = min(permille, 1000U);
	clamped_exec = min(exec_permille, 1000U);
	spin_lock_irqsave(&ctx->state_lock, flags);
	if (!atomic_read(&ctx->dying)) {
		u32 target, cur, reported;
		bool scaled = false;

		ctx->busy_permille = clamped;
		ctx->busy_exec_permille = clamped_exec;
		WRITE_ONCE(ctx->busy_valid, true);
		if (ctx->effort_table_len >= 2 && !ctx->demand_effort) {
			bool forced_now = ctx->force_full ||
					  aurora_clpc_is_perf_profile(ctx);

			aurora_clpc_step_continuous_locked(ctx, clamped_exec,
							   max_run_us,
							   forced_now);
		} else {
			if (clamped < AURORA_CLPC_EFFORT_LIGHT_ENTER)
				WRITE_ONCE(ctx->effort_light, true);
			else if (clamped >= AURORA_CLPC_EFFORT_LIGHT_EXIT)
				WRITE_ONCE(ctx->effort_light, false);
			ctx->work_norm = clamped_exec;
		}
		aurora_clpc_sync_lift_locked(ctx);
		target = aurora_clpc_effort_target_locked(ctx);
		cur = (u32)atomic_read(&ctx->effort_value);
		if (!aurora_clpc_effort_light_locked(ctx)) {
			hrtimer_try_to_cancel(&ctx->effort_timer);
			if (ctx->effort_ptr && atomic_read(&ctx->active) &&
			    (READ_ONCE(ctx->gpu_busy) ||
			     atomic_read(&ctx->effort_held)) &&
			    (!atomic_read(&ctx->effort_held) || cur != target)) {
				atomic_set(&ctx->effort_held, 1);
				atomic_set(&ctx->effort_value, target);
				aurora_clpc_write_effort(ctx->effort_ptr, target);
				aurora_m5_sync_below_full(ctx);
			}
		} else if (ctx->effort_ptr && atomic_read(&ctx->active) &&
			   atomic_read(&ctx->effort_held) && cur != target) {
			atomic_set(&ctx->effort_value, target);
			aurora_clpc_write_effort(ctx->effort_ptr, target);
			aurora_m5_sync_below_full(ctx);
		}
		reported = aurora_clpc_reported_busy_locked(ctx, &scaled);
		aurora_clpc_push_busy_locked(ctx, reported, scaled);
	}
	spin_unlock_irqrestore(&ctx->state_lock, flags);
}

void aurora_shim_clpc_set_busy(struct aurora_clpc_ctx *ctx, u32 permille);
void aurora_shim_clpc_set_busy(struct aurora_clpc_ctx *ctx, u32 permille)
{
	aurora_shim_clpc_set_busy_exec(ctx, permille, permille, 0);
}

void aurora_shim_clpc_idle_reset(struct aurora_clpc_ctx *ctx)
{
	unsigned long flags;

	if (!ctx || atomic_read(&ctx->dying))
		return;
	spin_lock_irqsave(&ctx->state_lock, flags);
	if (!atomic_read(&ctx->dying)) {
		u32 cur = (u32)atomic_read(&ctx->effort_value);
		u32 target;

		aurora_clpc_reset_continuous_locked(ctx);
		ctx->busy_permille = 0;
		ctx->busy_exec_permille = 0;
		hrtimer_try_to_cancel(&ctx->effort_timer);
		hrtimer_try_to_cancel(&ctx->lift_timer);
		target = aurora_clpc_effort_target_locked(ctx);
		if (ctx->effort_ptr && atomic_read(&ctx->active) &&
		    (READ_ONCE(ctx->gpu_busy) ||
		     atomic_read(&ctx->effort_held)) &&
		    (!atomic_read(&ctx->effort_held) || cur != target)) {
			atomic_set(&ctx->effort_held, 1);
			atomic_set(&ctx->effort_value, target);
			aurora_clpc_write_effort(ctx->effort_ptr, target);
			aurora_m5_sync_below_full(ctx);
		}
		if (ctx->effort_table_len < 2 || ctx->demand_effort ||
		    aurora_clpc_is_perf_profile(ctx)) {
			WRITE_ONCE(ctx->busy_valid, false);
			aurora_clpc_clear_busy_locked(ctx);
		} else {
			bool scaled = false;
			u32 reported;

			WRITE_ONCE(ctx->busy_valid, true);
			reported = aurora_clpc_reported_busy_locked(ctx, &scaled);
			aurora_clpc_push_busy_locked(ctx, reported, scaled);
		}
	}
	spin_unlock_irqrestore(&ctx->state_lock, flags);
}

void aurora_shim_clpc_clear_busy(struct aurora_clpc_ctx *ctx);
void aurora_shim_clpc_clear_busy(struct aurora_clpc_ctx *ctx)
{
	unsigned long flags;

	if (!ctx || atomic_read(&ctx->dying))
		return;
	spin_lock_irqsave(&ctx->state_lock, flags);
	if (!atomic_read(&ctx->dying)) {
		u32 cur = (u32)atomic_read(&ctx->effort_value);
		u32 target;

		WRITE_ONCE(ctx->busy_valid, false);
		aurora_clpc_reset_continuous_locked(ctx);
		ctx->busy_permille = 0;
		ctx->busy_exec_permille = 0;
		hrtimer_try_to_cancel(&ctx->effort_timer);
		hrtimer_try_to_cancel(&ctx->lift_timer);
		target = aurora_clpc_effort_target_locked(ctx);
		if (ctx->effort_ptr && atomic_read(&ctx->active) &&
		    (READ_ONCE(ctx->gpu_busy) ||
		     atomic_read(&ctx->effort_held)) &&
		    (!atomic_read(&ctx->effort_held) || cur != target)) {
			atomic_set(&ctx->effort_held, 1);
			atomic_set(&ctx->effort_value, target);
			aurora_clpc_write_effort(ctx->effort_ptr, target);
			aurora_m5_sync_below_full(ctx);
		}
		aurora_clpc_clear_busy_locked(ctx);
	}
	spin_unlock_irqrestore(&ctx->state_lock, flags);
}

u32 aurora_shim_clpc_power_cap(struct aurora_clpc_ctx *ctx)
{
	if (!ctx || !ctx->gpu || atomic_read(&ctx->dying))
		return 0;
	return apple_clpc_gpu_power_cap(ctx->gpu);
}

u32 aurora_shim_clpc_profile(const struct aurora_clpc_ctx *ctx)
{
	enum platform_profile_option prof;

	if (!ctx || !ctx->gpu || atomic_read(&ctx->dying))
		return AURORA_CLPC_PROFILE_BALANCED;
	prof = apple_clpc_gpu_profile(ctx->gpu);
	switch (prof) {
	case PLATFORM_PROFILE_LOW_POWER:
		return AURORA_CLPC_PROFILE_LOW_POWER;
	case PLATFORM_PROFILE_PERFORMANCE:
		return AURORA_CLPC_PROFILE_PERFORMANCE;
	default:
		return AURORA_CLPC_PROFILE_BALANCED;
	}
}

static struct device *aurora_macsmc_hwmon_lock(void)
{
	struct device *dev;

	dev = bus_find_device(&platform_bus_type, NULL, "macsmc-hwmon",
			      device_match_name);
	if (!dev)
		return NULL;
	device_lock(dev);
	if (!dev->driver) {
		device_unlock(dev);
		put_device(dev);
		return NULL;
	}
	return dev;
}

static void aurora_macsmc_hwmon_unlock(struct device *dev)
{
	device_unlock(dev);
	put_device(dev);
}

#if IS_ENABLED(CONFIG_THERMAL)
static int aurora_zone_passive_trip(struct thermal_trip *trip, void *data)
{
	int *temp = data;

	if (trip->type == THERMAL_TRIP_PASSIVE &&
	    (*temp == THERMAL_TEMP_INVALID || trip->temperature < *temp))
		*temp = trip->temperature;
	return 0;
}

static int aurora_zone_read(const char *name, int *temp, bool passive_trip)
{
	struct device *hwmon;
	struct thermal_zone_device *zone;
	int ret;

	if (!name || !temp)
		return -EINVAL;
	hwmon = aurora_macsmc_hwmon_lock();
	if (!hwmon)
		return -ENODEV;
	zone = thermal_zone_get_zone_by_name(name);
	if (IS_ERR_OR_NULL(zone)) {
		ret = zone ? PTR_ERR(zone) : -ENODEV;
	} else if (!passive_trip) {
		ret = thermal_zone_get_temp(zone, temp);
	} else {
		int passive = THERMAL_TEMP_INVALID;

		thermal_zone_for_each_trip(zone, aurora_zone_passive_trip, &passive);
		ret = passive == THERMAL_TEMP_INVALID ? -ENODATA : (*temp = passive, 0);
	}
	aurora_macsmc_hwmon_unlock(hwmon);
	return ret;
}

int aurora_shim_zone_temp(const char *name, int *temp)
{
	return aurora_zone_read(name, temp, false);
}

int aurora_shim_zone_passive(const char *name, int *temp)
{
	return aurora_zone_read(name, temp, true);
}
#else
int aurora_shim_zone_temp(const char *name, int *temp) { return -ENODEV; }
int aurora_shim_zone_passive(const char *name, int *temp) { return -ENODEV; }
#endif

int aurora_shim_fans_request(struct device *dev, unsigned int permille,
			     unsigned int min_step_rpm)
{
	struct device *hwmon = dev;
	int ret;

	if (!hwmon) {
		hwmon = aurora_macsmc_hwmon_lock();
		if (!hwmon)
			return permille ? -ENODEV : 0;
	}
	ret = macsmc_hwmon_fans_request(hwmon, permille, min_step_rpm);
	if (!dev)
		aurora_macsmc_hwmon_unlock(hwmon);
	return ret;
}

bool aurora_shim_module_try_get(void)
{
	return try_module_get(THIS_MODULE);
}

void aurora_shim_clpc_put(struct aurora_clpc_ctx *ctx)
{
	unsigned long flags;

	if (!ctx)
		return;
	spin_lock_irqsave(&aurora_m5_effort_lock, flags);
	spin_lock(&ctx->state_lock);
	atomic_set(&ctx->dying, 1);
	atomic_set(&ctx->active, 0);
	atomic_set(&ctx->effort_held, 0);
	atomic_set(&ctx->effort_value, 0);
	WRITE_ONCE(ctx->gpu_busy, false);
	ctx->busy_start_ns = 0;
	WRITE_ONCE(ctx->busy_valid, false);
	aurora_clpc_reset_continuous_locked(ctx);
	WRITE_ONCE(ctx->force_full, false);
	WRITE_ONCE(ctx->boost_busy, false);
	WRITE_ONCE(ctx->clpc_busy_scaled, false);
	ctx->busy_permille = 0;
	ctx->busy_exec_permille = 0;
	ctx->demand_target = 0;
	if (aurora_m5_effort_ctx == ctx) {
		aurora_m5_effort_ctx = NULL;
		atomic_set(&aurora_m5_below_full, 0);
	}
	spin_unlock(&ctx->state_lock);
	spin_unlock_irqrestore(&aurora_m5_effort_lock, flags);
	hrtimer_cancel(&ctx->effort_timer);
	hrtimer_cancel(&ctx->lift_timer);
	/* Disable idle_work BEFORE wake_work because idle_work can re-queue wake_work. */
	disable_delayed_work_sync(&ctx->idle_work);
	disable_work_sync(&ctx->wake_work);
	aurora_clpc_write_effort(READ_ONCE(ctx->effort_ptr), 0);
	WRITE_ONCE(ctx->effort_ptr, NULL);
	if (ctx->gpu) {
		apple_clpc_gpu_set_active(ctx->gpu, false);
		apple_clpc_gpu_clear_busy(ctx->gpu);
		apple_clpc_gpu_put(ctx->gpu);
	}
	if (READ_ONCE(ctx->pmgr_busy)) {
		apple_pmgr_gpu_busy_put();
		WRITE_ONCE(ctx->pmgr_busy, false);
	}
	if (ctx->pmgr_tracked) {
		apple_pmgr_gpu_tracking_stop();
		ctx->pmgr_tracked = false;
	}
	kfree(ctx);
}

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
static u32 aurora_clpc_read_effort(const u32 *effort)
{
	return READ_ONCE(effort[0]);
}

static void aurora_clpc_kunit_poke(struct aurora_clpc_ctx *ctx)
{
	aurora_shim_clpc_poke_effort(ctx, 0x10000U, 0);
}

static void aurora_clpc_kunit_quiesce_action(void *data)
{
	struct aurora_clpc_ctx *ctx = data;

	aurora_shim_clpc_set_in_flight_cb(ctx, NULL, NULL);
	aurora_shim_clpc_quiesce(ctx);
}

static struct aurora_clpc_ctx *aurora_clpc_kunit_new_ctx(struct kunit *test,
							 u32 **effort_out)
{
	struct aurora_clpc_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	u32 *effort = kunit_kzalloc(test, 64, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, effort);
	aurora_clpc_ctx_init(ctx, NULL);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aurora_clpc_kunit_quiesce_action, ctx),
			0);
	*effort_out = effort;
	return ctx;
}

static void aurora_clpc_effort_light_drain_test(struct kunit *test)
{
	u32 *effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);

	aurora_shim_clpc_set_effort(ctx, effort, false, true);
	aurora_shim_clpc_set_busy(ctx, 20);
	aurora_clpc_kunit_poke(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 1);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);

	/* While work is still running (not drained), effort stays at full. */
	usleep_range(5000, 6000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/*
	 * Once a light (<160 permille) frame drains, effort drops after the
	 * 2 ms drain delay while ctx->active keeps its 50 ms hold.
	 */
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_value), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 1);

	/* Next paced 60 Hz frame restores full effort immediately on poke. */
	aurora_clpc_kunit_poke(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_held), 1);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 1);
}

static void aurora_clpc_effort_heavy_and_unknown_hold_test(struct kunit *test)
{
	u32 *effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	unsigned long flags;
	bool cleared;

	aurora_shim_clpc_set_effort(ctx, effort, false, true);

	/* Unknown busy share fails safe and holds full effort across drain. */
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	usleep_range(5000, 6000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/* Heavy busy share (>=160 permille from unknown) keeps the full 50 ms hold. */
	aurora_shim_clpc_set_busy(ctx, AURORA_CLPC_EFFORT_LIGHT_ENTER);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	usleep_range(5000, 6000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/*
	 * Rising busy share above the exit threshold exits light mode so a
	 * timer callback racing with set_busy() cannot clear effort.
	 */
	aurora_shim_clpc_set_busy(ctx, 20);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_set_busy(ctx, AURORA_CLPC_EFFORT_LIGHT_EXIT);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	spin_lock_irqsave(&ctx->state_lock, flags);
	cleared = aurora_clpc_effort_try_clear_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	KUNIT_EXPECT_FALSE(test, cleared);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/* Clearing busy share back to unknown also prevents light-drain clear. */
	aurora_shim_clpc_set_busy(ctx, 20);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_clear_busy(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	spin_lock_irqsave(&ctx->state_lock, flags);
	cleared = aurora_clpc_effort_try_clear_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	KUNIT_EXPECT_FALSE(test, cleared);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0x10000U);

	/*
	 * Chips with split_effort disabled (MacBook Neo / A18 Pro) keep the
	 * full 50 ms effort hold even in a light busy window.
	 */
	aurora_shim_clpc_set_effort(ctx, effort, false, false);
	aurora_shim_clpc_set_busy(ctx, 20);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	spin_lock_irqsave(&ctx->state_lock, flags);
	cleared = aurora_clpc_effort_try_clear_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	KUNIT_EXPECT_FALSE(test, cleared);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0x10000U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_held), 1);
}

static void aurora_clpc_effort_hysteresis_and_restore_test(struct kunit *test)
{
	u32 *effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	unsigned long flags;

	aurora_shim_clpc_set_effort(ctx, effort, false, true);

	/* 150 permille (<160) enters light mode and drops effort after drain. */
	aurora_shim_clpc_set_busy(ctx, 150);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_value), 0);

	/* 170 permille stays in light mode without thrashing across 160..180 (light_effort=0). */
	aurora_shim_clpc_set_busy(ctx, 170);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);

	/* 185 permille (>=180) exits light mode when light_effort=0 and holds effort. */
	aurora_shim_clpc_set_busy(ctx, 185);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/* Dropping back to 170 permille holds heavy mode without thrashing. */
	aurora_shim_clpc_set_busy(ctx, 170);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/* Rising to >=180 permille while work is busy restores effort if cleared. */
	aurora_shim_clpc_set_busy(ctx, 150);
	aurora_clpc_kunit_poke(ctx);
	spin_lock_irqsave(&ctx->state_lock, flags);
	atomic_set(&ctx->effort_held, 0);
	atomic_set(&ctx->effort_value, 0);
	aurora_clpc_write_effort(ctx->effort_ptr, 0);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	aurora_shim_clpc_set_busy(ctx, 185);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_held), 1);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);

	/* force_full and Performance profile are no-ops when light_effort == 0. */
	aurora_shim_clpc_set_busy(ctx, 100);
	aurora_shim_clpc_set_force_full(ctx, true, false);
	WRITE_ONCE(ctx->kunit_profile_override, AURORA_CLPC_PROFILE_PERFORMANCE);
	WRITE_ONCE(ctx->kunit_has_profile_override, true);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_value), 0);
	WRITE_ONCE(ctx->kunit_has_profile_override, false);
	aurora_shim_clpc_set_force_full(ctx, false, false);
}

static const u32 aurora_clpc_kunit_t6041_efforts[10] = {
	0x36d5U, 0x6443U, 0x8123U, 0x95e7U, 0xab51U,
	0xbfc2U, 0xd4d9U, 0xdfe1U, 0xee7bU, 0x10000U,
};

static const u32 aurora_clpc_kunit_t6041_mhz[10] = {
	338U, 618U, 796U, 924U, 1056U, 1182U, 1312U, 1380U, 1470U, 1578U,
};

static void aurora_clpc_kunit_detach_timers(struct aurora_clpc_ctx *ctx)
{
	cancel_delayed_work_sync(&ctx->idle_work);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	hrtimer_cancel(&ctx->effort_timer);
	hrtimer_cancel(&ctx->lift_timer);
}

static u32 aurora_clpc_kunit_freq_for_effort(u32 effort)
{
	u32 i;

	if (!effort || effort >= AURORA_CLPC_EFFORT_FULL)
		return 1578U;
	for (i = 0; i < ARRAY_SIZE(aurora_clpc_kunit_t6041_efforts); i++) {
		if (effort <= aurora_clpc_kunit_t6041_efforts[i])
			return aurora_clpc_kunit_t6041_mhz[i];
	}
	return 1578U;
}

/*
 * Closed-loop frequency-scaled GPU model:
 *   scale(f, alpha) = alpha * (1578 / f) + (1 - alpha)
 * where alpha_pct is 100 for pure compute-bound and 50 for memory-bound.
 */
static u32 aurora_clpc_kunit_model_step(struct aurora_clpc_ctx *ctx,
					const u32 *effort, u32 work_at_full,
					u32 frame_us_at_full, u32 alpha_pct)
{
	u32 freq_mhz = aurora_clpc_kunit_freq_for_effort(aurora_clpc_read_effort(effort));
	u64 num_scale = (u64)alpha_pct * 1578U + (u64)(100U - alpha_pct) * freq_mhz;
	u64 den_scale = 100ULL * freq_mhz;
	u32 exec_permille = min_t(u64, 1000U,
				  DIV_ROUND_CLOSEST_ULL((u64)work_at_full * num_scale,
							den_scale));
	u32 max_run_us = (u32)DIV_ROUND_CLOSEST_ULL((u64)frame_us_at_full * num_scale,
						    den_scale);

	aurora_shim_clpc_set_busy_exec(ctx, exec_permille, exec_permille, max_run_us);
	return aurora_clpc_read_effort(effort);
}

static void aurora_clpc_effort_continuous_ramp_and_decay_test(struct kunit *test)
{
	u32 *effort, *plain_effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	struct aurora_clpc_ctx *plain = aurora_clpc_kunit_new_ctx(test, &plain_effort);
	static const u32 bad_nonmono[3] = { 0x6443U, 0x36d5U, 0x10000U };
	static const u32 bad_top[3] = { 0x36d5U, 0x6443U, 0xee7bU };
	static const u32 bad_zero[2] = { 0U, 0x10000U };
	static const u32 short_tbl[1] = { 0x10000U };
	const u32 opp01 = aurora_clpc_kunit_t6041_efforts[0];
	const u32 opp02 = aurora_clpc_kunit_t6041_efforts[1];
	const u32 opp05 = aurora_clpc_kunit_t6041_efforts[4];
	const u32 opp06 = aurora_clpc_kunit_t6041_efforts[5];
	const u32 opp08 = aurora_clpc_kunit_t6041_efforts[7];
	int calls_before;
	u64 seq_before;
	int w;

	aurora_shim_clpc_set_effort_table(ctx, aurora_clpc_kunit_t6041_efforts,
					  ARRAY_SIZE(aurora_clpc_kunit_t6041_efforts));
	aurora_shim_clpc_set_effort(ctx, effort, false, true);

	/* Cold start with no valid busy share must poke full 0x10000. */
	aurora_clpc_kunit_poke(ctx);
	aurora_clpc_kunit_detach_timers(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/*
	 * Fast desktop descent: cold-start FULL (idx 9) on light video
	 * (10 permille @ 1578 MHz, 300 us) drops FULL -> opp02 in 1 window
	 * (200 ms) and opp02 -> opp01 on window 2 (400 ms total).
	 */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 10, 300, 100),
			opp02);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 10U);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 10, 300, 100),
			opp01);
	KUNIT_EXPECT_TRUE(test, aurora_shim_clpc_is_ultra_light(ctx));
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 10U);

	/* 2 ms drain clears to 0 at opp01; poke and repoke restore 0x36d5. */
	aurora_clpc_kunit_poke(ctx);
	cancel_delayed_work_sync(&ctx->idle_work);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	calls_before = atomic_read(&ctx->kunit_active_calls);
	seq_before = aurora_shim_clpc_poke_seq(ctx);
	aurora_clpc_kunit_poke(ctx);
	cancel_delayed_work_sync(&ctx->idle_work);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp01);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	aurora_shim_clpc_repoke_effort(ctx);
	aurora_clpc_kunit_detach_timers(ctx);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->kunit_active_calls),
			calls_before + 1);
	KUNIT_EXPECT_EQ(test, aurora_shim_clpc_poke_seq(ctx), seq_before + 2);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp01);

	/* Instant UP across intermediate OPPs on rising load (zero lag). */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 400, 1000, 100),
			AURORA_CLPC_EFFORT_FULL); /* saturated >= 850pm at 338 MHz */
	KUNIT_EXPECT_FALSE(test, aurora_shim_clpc_is_ultra_light(ctx));

	/* Drop to opp01 via ultra-light 15 permille, then instant UP to opp02/FULL/opp06/opp08. */
	for (w = 0; w < 2; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp01);
	/* 166 permille @ 1578 = 775 permille @ 338 MHz (< 850 sat): jumps straight to opp02. */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 166, 1500, 100),
			opp02);
	/* 420 permille @ 1578 = 1000 @ 618 MHz (sat): jumps straight to FULL. */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 420, 1000, 100),
			AURORA_CLPC_EFFORT_FULL);
	/* Damped midpoint decay on moderate 307 permille (9 -> 6 -> 5 -> 4), then instant UP. */
	for (w = 0; w < 5; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 307, 2560, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp05);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 440, 1000, 100),
			opp06);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 530, 1000, 100),
			opp08);

	/*
	 * 1-window dip protection: steady opp05 (307 permille) holds opp05
	 * through a single moderate 200 ms dip (180 permille >= LIGHT_ENTER)
	 * without dropping clock.
	 */
	for (w = 0; w < 5; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 307, 2560, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp05);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 180, 1500, 100),
			opp05);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 307, 2560, 100),
			opp05);

	/* Deadband anti-churn: +/-3% jitter around opp04/opp05 edge never thrashes. */
	for (w = 0; w < 10; w++) {
		u32 u = (w & 1) ? 355U : 375U;

		aurora_clpc_kunit_model_step(ctx, effort, u, 1000, 100);
	}
	{
		u32 settled = aurora_clpc_read_effort(effort);

		for (w = 0; w < 10; w++) {
			u32 u = (w & 1) ? 355U : 375U;

			KUNIT_EXPECT_EQ(test,
					aurora_clpc_kunit_model_step(ctx, effort, u,
								     1000, 100),
					settled);
		}
	}

	/*
	 * Performance profile forces FULL and unscaled CLPC busy immediately
	 * on poke; switching back to Balanced mid-window keeps window_effort=FULL
	 * so a full-clock light sample cannot under-normalize straight to opp01.
	 */
	for (w = 0; w < 6; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 10, 300, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp01);
	WRITE_ONCE(ctx->kunit_profile_override, AURORA_CLPC_PROFILE_PERFORMANCE);
	WRITE_ONCE(ctx->kunit_has_profile_override, true);
	aurora_clpc_kunit_poke(ctx);
	aurora_clpc_kunit_detach_timers(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, ctx->window_effort, AURORA_CLPC_EFFORT_FULL);
	aurora_shim_clpc_set_busy_exec(ctx, 20, 20, 300);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 20U);

	WRITE_ONCE(ctx->kunit_profile_override, AURORA_CLPC_PROFILE_BALANCED);
	/* First moderate Balanced window after Performance holds 1 window at FULL. */
	aurora_shim_clpc_set_busy_exec(ctx, 307, 307, 2560);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	/* Light Balanced windows drop fast: FULL -> opp02 -> opp01 (400 ms). */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 20, 300, 100),
			opp02);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 20, 300, 100),
			opp01);

	/*
	 * FeedDetector boost (boost_busy=true) from a sub-full rung snaps
	 * effort_idx to top (FULL) and sets a 10-window (~2 s) hold so
	 * releasing force_full never drops back into the low rung that
	 * triggered FeedDetector.
	 */
	aurora_shim_clpc_set_force_full(ctx, true, true);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, ctx->effort_table_len - 1);
	KUNIT_EXPECT_EQ(test, ctx->down_hold,
			(u8)AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS);
	KUNIT_EXPECT_TRUE(test, ctx->force_full_hold);
	KUNIT_EXPECT_EQ(test, ctx->window_effort, AURORA_CLPC_EFFORT_FULL);
	aurora_shim_clpc_set_force_full(ctx, false, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	for (w = 0; w < AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS; w++) {
		KUNIT_EXPECT_EQ(test,
				aurora_clpc_kunit_model_step(ctx, effort, 15,
							     300, 100),
				AURORA_CLPC_EFFORT_FULL);
	}
	/* After the 10-window hold expires, light descent resumes: opp02 -> opp01. */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100),
			opp02);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100),
			opp01);

	/*
	 * Standalone compute-only linger (force_full=true, boost_busy=false)
	 * from opp02 raises effective effort to FULL without arming the
	 * 10-window hold; releasing it returns immediately to opp02 and the
	 * next light window drops straight to opp01.
	 */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 166, 1500, 100),
			opp02);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, 1U);
	aurora_shim_clpc_set_force_full(ctx, true, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, 1U);
	KUNIT_EXPECT_EQ(test, ctx->down_hold,
			(u8)AURORA_CLPC_DOWN_HOLD_WINDOWS);
	KUNIT_EXPECT_FALSE(test, ctx->force_full_hold);
	aurora_shim_clpc_set_force_full(ctx, false, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp02);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, 1U);
	KUNIT_EXPECT_EQ(test, ctx->down_hold,
			(u8)AURORA_CLPC_DOWN_HOLD_WINDOWS);
	KUNIT_EXPECT_FALSE(test, ctx->force_full_hold);
	/*
	 * Mixed window still has window_effort=FULL (keeps opp02), then the
	 * following light window drops straight to opp01 (no 10-window hold).
	 */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100),
			opp02);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100),
			opp01);

	/*
	 * A FeedDetector boost starting while a compute-only linger is already
	 * active (force_full already true, boost_busy rising false -> true)
	 * still snaps effort_idx to top and arms the 10-window hold.
	 */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 166, 1500, 100),
			opp02);
	aurora_shim_clpc_set_force_full(ctx, true, false);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->force_full_hold);
	aurora_shim_clpc_set_force_full(ctx, true, true);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, ctx->effort_table_len - 1);
	KUNIT_EXPECT_EQ(test, ctx->down_hold,
			(u8)AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS);
	KUNIT_EXPECT_TRUE(test, ctx->force_full_hold);
	aurora_shim_clpc_set_force_full(ctx, false, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	for (w = 0; w < AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS; w++) {
		KUNIT_EXPECT_EQ(test,
				aurora_clpc_kunit_model_step(ctx, effort, 15,
							     300, 100),
				AURORA_CLPC_EFFORT_FULL);
	}
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100),
			opp02);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100),
			opp01);

	/* Low-Power profile preserves continuous scaling. */
	WRITE_ONCE(ctx->kunit_profile_override, AURORA_CLPC_PROFILE_LOW_POWER);
	for (w = 0; w < 2; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 10, 300, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp01);
	WRITE_ONCE(ctx->kunit_has_profile_override, false);

	/* Invalid tables and count=0 disable continuous mode (non-T6041 bypass). */
	aurora_shim_clpc_set_effort(plain, plain_effort, false, true);
	aurora_clpc_kunit_poke(plain);
	aurora_clpc_kunit_detach_timers(plain);
	aurora_shim_clpc_set_effort_table(plain, bad_nonmono, ARRAY_SIZE(bad_nonmono));
	KUNIT_EXPECT_EQ(test, plain->effort_table_len, 0U);
	aurora_shim_clpc_set_effort_table(plain, bad_top, ARRAY_SIZE(bad_top));
	KUNIT_EXPECT_EQ(test, plain->effort_table_len, 0U);
	aurora_shim_clpc_set_effort_table(plain, bad_zero, ARRAY_SIZE(bad_zero));
	KUNIT_EXPECT_EQ(test, plain->effort_table_len, 0U);
	aurora_shim_clpc_set_effort_table(plain, short_tbl, ARRAY_SIZE(short_tbl));
	KUNIT_EXPECT_EQ(test, plain->effort_table_len, 0U);
	aurora_shim_clpc_set_busy_exec(plain, 10, 10, 300);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(plain_effort),
			AURORA_CLPC_EFFORT_FULL);
}

static void aurora_clpc_effort_closed_loop_stability_test(struct kunit *test)
{
	u32 *effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	static const u32 sweep_loads[] = {
		10, 68, 120, 166, 240, 307, 400, 480, 550, 650, 850,
	};
	static const u32 alphas[] = { 100, 50 };
	const u32 opp01 = aurora_clpc_kunit_t6041_efforts[0];
	const u32 opp02 = aurora_clpc_kunit_t6041_efforts[1];
	const u32 opp03 = aurora_clpc_kunit_t6041_efforts[2];
	const u32 opp05 = aurora_clpc_kunit_t6041_efforts[4];
	u32 ai, li;
	int w;

	aurora_shim_clpc_set_effort_table(ctx, aurora_clpc_kunit_t6041_efforts,
					  ARRAY_SIZE(aurora_clpc_kunit_t6041_efforts));
	aurora_shim_clpc_set_effort(ctx, effort, false, true);
	aurora_clpc_kunit_poke(ctx);
	aurora_clpc_kunit_detach_timers(ctx);

	/*
	 * Closed-loop non-oscillation across BOTH compute-bound (alpha=100%)
	 * and memory-bound (alpha=50%) scaling over the full 0..1000pm range.
	 */
	for (ai = 0; ai < ARRAY_SIZE(alphas); ai++) {
		u32 alpha = alphas[ai];

		for (li = 0; li < ARRAY_SIZE(sweep_loads); li++) {
			u32 u1 = sweep_loads[li];
			u32 f1 = DIV_ROUND_CLOSEST(u1 * 8333U, 1000U);
			u32 settled;

			aurora_shim_clpc_idle_reset(ctx);
			for (w = 0; w < 10; w++)
				aurora_clpc_kunit_model_step(ctx, effort, u1, f1, alpha);
			settled = aurora_clpc_read_effort(effort);
			for (w = 0; w < 10; w++) {
				KUNIT_EXPECT_EQ(test,
						aurora_clpc_kunit_model_step(ctx, effort, u1,
									     f1, alpha),
						settled);
			}
		}
	}

	/*
	 * Representative workloads:
	 * 0) Ultra-light video (20pm @ 1578, 300 us) -> opp01 (338 MHz),
	 *    with stay/exit hysteresis at <120 permille / <4000 us.
	 */
	aurora_shim_clpc_idle_reset(ctx);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 20, 300, 100),
			opp02);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 20, 300, 100),
			opp01);
	KUNIT_EXPECT_TRUE(test, aurora_shim_clpc_is_ultra_light(ctx));
	/* Stay at opp01 up to 115 permille / 3900 us, exit immediately at 120 permille. */
	aurora_shim_clpc_set_busy_exec(ctx, 115, 115, 3900);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp01);
	aurora_shim_clpc_set_busy_exec(ctx, 120, 120, 1000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp02);
	KUNIT_EXPECT_FALSE(test, aurora_shim_clpc_is_ultra_light(ctx));

	/*
	 * 1) 120 fps light scroll (68pm @ 1578, 570 us): predicted duty at
	 *    opp01 is 318pm (>= 110pm enter cap and >= 200pm FeedDetector gate),
	 *    so it settles at opp02 (618 MHz) with 2 ms drain ON.
	 */
	aurora_shim_clpc_idle_reset(ctx);
	for (w = 0; w < 6; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 68, 570, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp02);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 68U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->effort_light));
	KUNIT_EXPECT_FALSE(test, aurora_shim_clpc_is_ultra_light(ctx));

	/*
	 * 1b) 240 fps light load (0.5 ms @ 1578 MHz = 120pm): stays at opp02
	 *     (618 MHz, 1.28 ms run, 2.89 ms gap > 2 ms) for both compute-bound
	 *     and memory-bound scaling, never dropping to opp01 (gap < 2 ms).
	 */
	for (ai = 0; ai < ARRAY_SIZE(alphas); ai++) {
		aurora_shim_clpc_idle_reset(ctx);
		for (w = 0; w < 8; w++) {
			u32 got = aurora_clpc_kunit_model_step(ctx, effort,
							       120, 500,
							       alphas[ai]);

			KUNIT_EXPECT_GE(test, got, opp02);
		}
		KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp02);
		KUNIT_EXPECT_FALSE(test, aurora_shim_clpc_is_ultra_light(ctx));
	}

	/* 2) Bursty 120 fps scroll (68pm @ 1578, 1100 us peak) -> opp02 (618 MHz). */
	aurora_shim_clpc_idle_reset(ctx);
	for (w = 0; w < 6; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 68, 1100, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp02);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 68U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->effort_light));

	/* 3) Alternating calm/spike scroll (37pm / 166pm peak 1500 us) stays <= opp02. */
	for (w = 0; w < 12; w++) {
		u32 u = (w % 4 == 2) ? 166U : 37U;
		u32 f = (w % 4 == 2) ? 1500U : 500U;
		u32 got = aurora_clpc_kunit_model_step(ctx, effort, u, f, 100);

		KUNIT_EXPECT_LE(test, got, opp02);
	}

	/*
	 * 4) 120 fps paced workload (307pm @ 1578, 2560 us):
	 *    - Compute-bound (alpha=100%): settles at opp05 (1056 MHz, 3.83 ms frame),
	 *      2 ms drain clear OFF (preserves inter-frame wake latency), CLPC 307pm.
	 *    - Memory-bound (alpha=50%): converges lower to opp03 (796 MHz, 3.82 ms frame).
	 */
	aurora_shim_clpc_idle_reset(ctx);
	for (w = 0; w < 8; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 307, 2560, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp05);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 307U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->effort_light));

	aurora_shim_clpc_idle_reset(ctx);
	for (w = 0; w < 10; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 307, 2560, 50);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp03);

	/* 5) Heavy 3D (850pm @ 1578, 7080 us): stays locked at FULL (1578 MHz). */
	aurora_shim_clpc_idle_reset(ctx);
	for (w = 0; w < 6; w++) {
		KUNIT_EXPECT_EQ(test,
				aurora_clpc_kunit_model_step(ctx, effort, 850, 7080, 100),
				AURORA_CLPC_EFFORT_FULL);
	}
}

static void aurora_clpc_effort_120hz_frame_and_lift_test(struct kunit *test)
{
	u32 *effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	const u32 opp01 = aurora_clpc_kunit_t6041_efforts[0];
	const u32 opp02 = aurora_clpc_kunit_t6041_efforts[1];
	const u32 opp05 = aurora_clpc_kunit_t6041_efforts[4];
	u32 worst_opp01_us, worst_opp02_us;
	unsigned long flags;
	bool lifted;
	int w;

	KUNIT_EXPECT_EQ(test, AURORA_CLPC_LIFT_OPP01_US, 5000U);
	KUNIT_EXPECT_EQ(test, AURORA_CLPC_LIFT_SUBFULL_US, 6500U);

	/*
	 * Worst-case 120 Hz frame (8333 us at 618 MHz) runs LIFT_OPP01_US
	 * (5.0 ms) at 338 MHz or LIFT_SUBFULL_US (6.5 ms) at 618 MHz and
	 * finishes at 1578 MHz: both must remain strictly under 8333 us.
	 */
	worst_opp01_us = AURORA_CLPC_LIFT_OPP01_US +
			 DIV_ROUND_UP(8333U * 618U -
				      AURORA_CLPC_LIFT_OPP01_US * 338U,
				      1578U);
	worst_opp02_us = AURORA_CLPC_LIFT_SUBFULL_US +
			 DIV_ROUND_UP(8333U * 618U -
				      AURORA_CLPC_LIFT_SUBFULL_US * 618U,
				      1578U);
	KUNIT_EXPECT_LT(test, worst_opp01_us, 8333U);
	KUNIT_EXPECT_LT(test, worst_opp02_us, 8333U);

	aurora_shim_clpc_set_effort_table(ctx, aurora_clpc_kunit_t6041_efforts,
					  ARRAY_SIZE(aurora_clpc_kunit_t6041_efforts));
	aurora_shim_clpc_set_effort(ctx, effort, false, true);
	aurora_clpc_kunit_poke(ctx);
	aurora_clpc_kunit_detach_timers(ctx);

	/*
	 * Single-frame max_run_us guard (<= 4500 us): a low-average (50pm)
	 * bursty stream with one 2740 us @ 1578 MHz frame (7000 us @ 618 MHz)
	 * stays at opp05 (4.09 ms <= 4.5 ms), never dropping to opp01.
	 */
	for (w = 0; w < 8; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 50, 2740, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp05);
	KUNIT_EXPECT_FALSE(test, aurora_shim_clpc_is_ultra_light(ctx));

	/* >= 8000 us single frame jumps straight to FULL from any OPP. */
	aurora_shim_clpc_set_busy_exec(ctx, 40, 40, AURORA_CLPC_FRAME_FULL_US);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/*
	 * Two-tier in-flight lift guard:
	 * At opp05 (1056 MHz, idx >= 1), 4.1 ms execution + 0.9 ms submission
	 * overhead (5.0 ms wall) must NOT trip the 6.5 ms lift timer; a 6.5 ms
	 * wall spike DOES lift to FULL.
	 */
	for (w = 0; w < 6; w++)
		aurora_clpc_kunit_model_step(ctx, effort, 307, 2560, 100);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp05);
	aurora_clpc_kunit_poke(ctx);
	cancel_delayed_work_sync(&ctx->idle_work);
	KUNIT_EXPECT_TRUE(test, hrtimer_active(&ctx->lift_timer));
	spin_lock_irqsave(&ctx->state_lock, flags);
	ctx->busy_start_ns = ktime_get_ns() - 5000U * NSEC_PER_USEC;
	lifted = aurora_clpc_lift_try_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	KUNIT_EXPECT_FALSE(test, lifted);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp05);

	spin_lock_irqsave(&ctx->state_lock, flags);
	ctx->busy_start_ns = ktime_get_ns() - AURORA_CLPC_LIFT_SUBFULL_NS;
	lifted = aurora_clpc_lift_try_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	KUNIT_EXPECT_TRUE(test, lifted);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, ctx->window_effort, AURORA_CLPC_EFFORT_FULL);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	hrtimer_cancel(&ctx->effort_timer);
	hrtimer_cancel(&ctx->lift_timer);

	/*
	 * After a lift, fast desktop descent drops straight to opp02 on
	 * window 1 and opp01 on window 2 (400 ms, no hold), and opp01 uses
	 * the 5.0 ms lift threshold (4.0 ms stays, real >5 ms timer lifts).
	 */
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100),
			opp02);
	KUNIT_EXPECT_EQ(test,
			aurora_clpc_kunit_model_step(ctx, effort, 15, 300, 100),
			opp01);
	KUNIT_EXPECT_TRUE(test, aurora_shim_clpc_is_ultra_light(ctx));
	aurora_clpc_kunit_poke(ctx);
	cancel_delayed_work_sync(&ctx->idle_work);
	KUNIT_EXPECT_TRUE(test, hrtimer_active(&ctx->lift_timer));
	spin_lock_irqsave(&ctx->state_lock, flags);
	ctx->busy_start_ns = ktime_get_ns() - 4000U * NSEC_PER_USEC;
	lifted = aurora_clpc_lift_try_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	KUNIT_EXPECT_FALSE(test, lifted);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	hrtimer_cancel(&ctx->effort_timer);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->lift_timer));

	aurora_clpc_kunit_poke(ctx);
	cancel_delayed_work_sync(&ctx->idle_work);
	msleep(AURORA_CLPC_LIFT_OPP01_US / 1000U + 10);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_FALSE(test, aurora_shim_clpc_is_ultra_light(ctx));
}

static void aurora_clpc_effort_poke_race_and_teardown_test(struct kunit *test)
{
	u32 *effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	unsigned long flags;
	bool cleared;
	u64 seq_n, seq_m;

	aurora_shim_clpc_set_effort(ctx, effort, false, true);
	aurora_shim_clpc_set_busy(ctx, 20);

	/*
	 * Overlapping job race: poke(N) -> snapshot seq_N -> poke(N+1) ->
	 * drained(N, seq_N) must leave gpu_busy set, must not arm the timer,
	 * and must keep effort at 0x10000 while job N+1 is in flight.
	 */
	aurora_clpc_kunit_poke(ctx);
	seq_n = aurora_shim_clpc_poke_seq(ctx);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, seq_n);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->gpu_busy));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);

	/*
	 * Out-of-order stale drained(seq1) after drained(seq2) must not flip
	 * gpu_busy back to true or defeat the 2 ms clear timer.
	 */
	aurora_clpc_kunit_poke(ctx);
	seq_n = aurora_shim_clpc_poke_seq(ctx);
	aurora_clpc_kunit_poke(ctx);
	seq_m = aurora_shim_clpc_poke_seq(ctx);
	aurora_shim_clpc_drained(ctx, seq_m);
	aurora_shim_clpc_drained(ctx, seq_n);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->gpu_busy));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_held), 0);

	/* A new submit arriving during the 2 ms clear window keeps effort at full. */
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	aurora_clpc_kunit_poke(ctx);
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);

	/* A stale timer callback racing with a newer poke_seq must not clear effort. */
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	hrtimer_cancel(&ctx->effort_timer);
	atomic64_inc(&ctx->poke_seq);
	spin_lock_irqsave(&ctx->state_lock, flags);
	cleared = aurora_clpc_effort_try_clear_locked(ctx);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	KUNIT_EXPECT_FALSE(test, cleared);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/*
	 * A submission's poke() + post-publish repoke_effort() must notify
	 * CLPC active state exactly once (avoiding double-counting submissions),
	 * advance poke_seq by 2, and still recover from a concurrent drain.
	 */
	{
		int calls_before = atomic_read(&ctx->kunit_active_calls);
		u64 seq_before = aurora_shim_clpc_poke_seq(ctx);

		aurora_clpc_kunit_poke(ctx);
		aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
		aurora_shim_clpc_repoke_effort(ctx);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->kunit_active_calls),
				calls_before + 1);
		KUNIT_EXPECT_EQ(test, aurora_shim_clpc_poke_seq(ctx),
				seq_before + 2);
		KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->gpu_busy));
		usleep_range(6000, 8000);
		KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
				AURORA_CLPC_EFFORT_FULL);
		KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
				AURORA_CLPC_EFFORT_FULL);
	}

	/*
	 * set_effort() lifting via sync_lift must immediately restore
	 * unscaled CLPC busy just like poke/lift_timer; drain racing a newer
	 * poke must reset busy_start_ns and re-arm lift_timer so the new run
	 * does not inherit an old start timestamp.
	 */
	aurora_clpc_kunit_detach_timers(ctx);
	aurora_shim_clpc_set_effort_table(ctx, aurora_clpc_kunit_t6041_efforts,
					  ARRAY_SIZE(aurora_clpc_kunit_t6041_efforts));
	aurora_shim_clpc_set_effort(ctx, effort, false, true);
	aurora_shim_clpc_set_busy_exec(ctx, 100, 100, 500);
	aurora_shim_clpc_set_busy_exec(ctx, 300, 250, 1000);
	aurora_clpc_kunit_poke(ctx);
	cancel_delayed_work_sync(&ctx->idle_work);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->clpc_busy_scaled));
	KUNIT_EXPECT_LT(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	spin_lock_irqsave(&ctx->state_lock, flags);
	ctx->busy_start_ns = ktime_get_ns() - AURORA_CLPC_LIFT_SUBFULL_NS -
			     NSEC_PER_MSEC;
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	aurora_shim_clpc_set_effort(ctx, effort, false, true);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->clpc_busy_scaled));
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 300U);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	hrtimer_cancel(&ctx->effort_timer);
	hrtimer_cancel(&ctx->lift_timer);

	/* Drain-vs-poke race resets busy_start_ns and re-arms lift_timer. */
	aurora_shim_clpc_set_busy_exec(ctx, 100, 100, 500);
	aurora_clpc_kunit_poke(ctx);
	cancel_delayed_work_sync(&ctx->idle_work);
	KUNIT_EXPECT_LT(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	seq_n = aurora_shim_clpc_poke_seq(ctx);
	spin_lock_irqsave(&ctx->state_lock, flags);
	ctx->busy_start_ns = ktime_get_ns() - 6000U * NSEC_PER_USEC;
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, seq_n);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->gpu_busy));
	KUNIT_EXPECT_TRUE(test, hrtimer_active(&ctx->lift_timer));
	spin_lock_irqsave(&ctx->state_lock, flags);
	KUNIT_EXPECT_LT(test, ktime_get_ns() - ctx->busy_start_ns,
			2000U * NSEC_PER_USEC);
	KUNIT_EXPECT_FALSE(test, aurora_clpc_lift_try_locked(ctx));
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	aurora_clpc_kunit_detach_timers(ctx);
	aurora_shim_clpc_set_effort_table(ctx, NULL, 0);

	/* Detaching effort_ptr and quiesce cancel the timer and clear effort. */
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	aurora_shim_clpc_set_effort(ctx, NULL, false, false);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_value), 0);

	aurora_shim_clpc_set_effort(ctx, effort, false, true);
	aurora_clpc_kunit_poke(ctx);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	aurora_shim_clpc_quiesce(ctx);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_value), 0);
}

struct aurora_clpc_kunit_flight {
	atomic_t busy;
	atomic_t calls;
};

static bool aurora_clpc_kunit_in_flight(void *arg)
{
	struct aurora_clpc_kunit_flight *f = arg;

	atomic_inc(&f->calls);
	return atomic_read(&f->busy) != 0;
}

static void aurora_clpc_effort_long_run_and_repoke_idle_test(struct kunit *test)
{
	u32 *effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	struct aurora_clpc_kunit_flight flight = {
		.busy = ATOMIC_INIT(1),
		.calls = ATOMIC_INIT(0),
	};

	aurora_shim_clpc_set_in_flight_cb(ctx, aurora_clpc_kunit_in_flight, &flight);
	aurora_shim_clpc_set_effort(ctx, effort, false, true);

	/*
	 * A lone job running past AURORA_CLPC_IDLE_MS (50 ms) with no new
	 * submissions must NOT be cleared to effort 0 mid-execution: idle_fn
	 * must observe in-flight work and re-arm idle_work instead.
	 */
	aurora_clpc_kunit_poke(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	msleep(AURORA_CLPC_IDLE_MS + 40);
	KUNIT_EXPECT_GT(test, atomic_read(&flight.calls), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 1);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&ctx->idle_work));

	/* Once in-flight work completes, idle_fn clears active and effort cleanly. */
	atomic_set(&flight.busy, 0);
	msleep(AURORA_CLPC_IDLE_MS + 40);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_value), 0);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);

	/* Sub-full continuous job running >50 ms lifts to FULL at 5/6.5 ms and stays non-zero. */
	aurora_shim_clpc_set_effort_table(ctx, aurora_clpc_kunit_t6041_efforts,
					  ARRAY_SIZE(aurora_clpc_kunit_t6041_efforts));
	aurora_shim_clpc_set_busy(ctx, 80);
	atomic_set(&flight.busy, 1);
	atomic_set(&flight.calls, 0);
	aurora_clpc_kunit_poke(ctx);
	KUNIT_EXPECT_LT(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	msleep(AURORA_CLPC_IDLE_MS + 40);
	KUNIT_EXPECT_GT(test, atomic_read(&flight.calls), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 1);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	atomic_set(&flight.busy, 0);
	msleep(AURORA_CLPC_IDLE_MS + 40);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 0);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);

	/*
	 * If idle_fn clears active during a >50 ms gap between poke and commit,
	 * repoke_effort must restore active and re-arm idle_work so effort
	 * does not stay stuck non-zero when idle.
	 */
	aurora_shim_clpc_set_effort_table(ctx, NULL, 0);
	aurora_shim_clpc_repoke_effort(ctx);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 1);
	KUNIT_EXPECT_EQ(test, (u32)atomic_read(&ctx->effort_value),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&ctx->idle_work));

	msleep(AURORA_CLPC_IDLE_MS + 40);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_value), 0);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
}

static void aurora_clpc_idle_reset_and_boost_separation_test(struct kunit *test)
{
	u32 *effort, *plain_effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	struct aurora_clpc_ctx *plain = aurora_clpc_kunit_new_ctx(test, &plain_effort);
	const u32 opp02 = aurora_clpc_kunit_t6041_efforts[1];
	int clears_before, inactive_before;

	aurora_shim_clpc_set_effort_table(ctx, aurora_clpc_kunit_t6041_efforts,
					  ARRAY_SIZE(aurora_clpc_kunit_t6041_efforts));
	aurora_shim_clpc_set_effort(ctx, effort, false, true);
	aurora_shim_clpc_set_effort(plain, plain_effort, false, true);

	/*
	 * 2 ms light drain clears effort only and must NOT release CLPC active
	 * (active stays held until the 50 ms idle_fn to avoid per-frame CLPC
	 * wake-edge sampling and T8140 dense-sequence double-counting).
	 */
	aurora_shim_clpc_set_busy(ctx, 40);
	aurora_clpc_kunit_poke(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp02);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	usleep_range(6000, 8000);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->kunit_inactive_calls), 0);

	/*
	 * 50 ms idle_fn releases CLPC active once, preserves busy_valid=true
	 * at 0 permille (no 400 ms DCS 5 slam on the next desktop frame), and
	 * resets effort_idx to top (FULL) so a cold burst starts at 0x10000.
	 */
	clears_before = atomic_read(&ctx->kunit_clear_busy_calls);
	inactive_before = atomic_read(&ctx->kunit_inactive_calls);
	WRITE_ONCE(ctx->last_poke_jiffies,
		   jiffies - msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10));
	aurora_clpc_idle_fn(&ctx->idle_work.work);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->kunit_inactive_calls),
			inactive_before + 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->kunit_clear_busy_calls),
			clears_before);
	KUNIT_EXPECT_TRUE(test, ctx->busy_valid);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 0U);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, ctx->effort_table_len - 1);

	/* Cold burst after 50 ms idle wakes at full 0x10000 + DCS 0 (0 permille). */
	aurora_clpc_kunit_poke(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 0U);
	aurora_shim_clpc_drained(ctx, aurora_shim_clpc_poke_seq(ctx));
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&ctx->effort_timer));

	/*
	 * ClpcBusyAction::IdleReset (100 ms idle or stale on_publish) also
	 * keeps busy_valid=true at 0 permille while resetting effort_idx to
	 * top (FULL) and lifting active effort back to full 0x10000.
	 */
	aurora_shim_clpc_set_busy(ctx, 80);
	aurora_clpc_kunit_poke(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp02);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 80U);
	clears_before = atomic_read(&ctx->kunit_clear_busy_calls);
	aurora_shim_clpc_idle_reset(ctx);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->kunit_clear_busy_calls),
			clears_before);
	KUNIT_EXPECT_TRUE(test, ctx->busy_valid);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 0U);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, ctx->effort_table_len - 1);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);

	/* FeedDetector boost on top of IdleReset lifts CLPC busy to 1000 and restores 0. */
	aurora_shim_clpc_set_force_full(ctx, true, true);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 1000U);
	aurora_shim_clpc_set_force_full(ctx, false, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 0U);

	/*
	 * Small periodic compute-only VM (20 permille) gets full 0x10000 effort
	 * with its measured unscaled share (never 1000), whereas FeedDetector
	 * sustained/wanted/bound lifts to 1000 permille; firing force_full from
	 * a sub-full rung snaps effort_idx to top with a 10-window hold.
	 */
	aurora_shim_clpc_set_busy(ctx, 20);
	aurora_shim_clpc_set_busy(ctx, 51); /* at opp02 -> work_norm = 20 */
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 20U);
	aurora_shim_clpc_set_force_full(ctx, true, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 51U);
	aurora_shim_clpc_set_force_full(ctx, true, true);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 1000U);
	aurora_shim_clpc_set_force_full(ctx, true, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 51U);
	aurora_shim_clpc_set_force_full(ctx, false, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 51U);

	/* FeedDetector boost from sub-full snaps to FULL; release drops 1000 -> unscaled busy. */
	aurora_shim_clpc_idle_reset(ctx);
	aurora_shim_clpc_set_busy_exec(ctx, 120, 120, 0);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), opp02);
	aurora_shim_clpc_set_busy_exec(ctx, 575, 306, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 120U);
	aurora_shim_clpc_set_force_full(ctx, true, true);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 1000U);
	KUNIT_EXPECT_EQ(test, ctx->effort_idx, ctx->effort_table_len - 1);
	KUNIT_EXPECT_EQ(test, ctx->down_hold,
			(u8)AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS);
	aurora_shim_clpc_set_force_full(ctx, false, false);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 575U);

	/*
	 * Performance profile clears CLPC busy on 100 ms IdleReset while
	 * leaving the CLPC busy share intact across 50 ms idle_fn gaps.
	 */
	WRITE_ONCE(ctx->kunit_profile_override, AURORA_CLPC_PROFILE_PERFORMANCE);
	WRITE_ONCE(ctx->kunit_has_profile_override, true);
	clears_before = atomic_read(&ctx->kunit_clear_busy_calls);
	aurora_shim_clpc_idle_reset(ctx);
	KUNIT_EXPECT_FALSE(test, ctx->busy_valid);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->kunit_clear_busy_calls),
			clears_before + 1);
	aurora_shim_clpc_set_busy(ctx, 80);
	clears_before = atomic_read(&ctx->kunit_clear_busy_calls);
	WRITE_ONCE(ctx->last_poke_jiffies,
		   jiffies - msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10));
	aurora_clpc_idle_fn(&ctx->idle_work.work);
	KUNIT_EXPECT_FALSE(test, ctx->busy_valid);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ctx->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->kunit_clear_busy_calls),
			clears_before);

	/*
	 * Non-table chips (effort_table_len == 0: M4, M4 Pro, M5) stay untouched:
	 * 100 ms IdleReset calls clear_busy() (even after a valid window),
	 * 50 ms idle_fn leaves CLPC's busy share intact for ClpcBusyShare,
	 * and boost_busy does not override CLPC busy to 1000 permille.
	 */
	aurora_shim_clpc_idle_reset(plain);
	KUNIT_EXPECT_FALSE(test, plain->busy_valid);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(plain->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, atomic_read(&plain->kunit_clear_busy_calls), 1);

	aurora_shim_clpc_set_busy(plain, 80);
	aurora_clpc_kunit_poke(plain);
	aurora_shim_clpc_set_force_full(plain, true, true);
	KUNIT_EXPECT_EQ(test, READ_ONCE(plain->kunit_last_clpc_busy), 80U);
	aurora_shim_clpc_set_force_full(plain, false, false);
	KUNIT_EXPECT_EQ(test, READ_ONCE(plain->kunit_last_clpc_busy), 80U);

	aurora_shim_clpc_idle_reset(plain);
	KUNIT_EXPECT_FALSE(test, plain->busy_valid);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(plain->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, atomic_read(&plain->kunit_clear_busy_calls), 2);

	aurora_shim_clpc_set_busy(plain, 80);
	WRITE_ONCE(plain->last_poke_jiffies,
		   jiffies - msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10));
	aurora_clpc_idle_fn(&plain->idle_work.work);
	KUNIT_EXPECT_FALSE(test, plain->busy_valid);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(plain->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, atomic_read(&plain->kunit_clear_busy_calls), 2);

	/* Continuous-table chip on Balanced enters DCS 0 on IdleReset while keeping full effort. */
	aurora_shim_clpc_set_effort_table(plain, aurora_clpc_kunit_t6041_efforts,
					  ARRAY_SIZE(aurora_clpc_kunit_t6041_efforts));
	aurora_shim_clpc_idle_reset(plain);
	KUNIT_EXPECT_TRUE(test, plain->busy_valid);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(plain->kunit_clpc_busy_valid));
	KUNIT_EXPECT_EQ(test, READ_ONCE(plain->kunit_last_clpc_busy), 0U);
	KUNIT_EXPECT_EQ(test, plain->effort_idx, plain->effort_table_len - 1);
}

static void aurora_clpc_effort_m5_demand_effort_test(struct kunit *test)
{
	u32 *effort;
	struct aurora_clpc_ctx *ctx = aurora_clpc_kunit_new_ctx(test, &effort);
	u64 waits = (u64)atomic64_read(&aurora_out_waits);

	KUNIT_ASSERT_EQ(test, atomic_read(&aurora_out_waiters), 0);

	/*
	 * M5 family (demand_effort == true, effort_table_len == 0): poking with
	 * effort 0 and no waiters must keep Region C effort at 0 (never forced
	 * to 0x10000) and arm aurora_m5_below_full for immediate waiter lift.
	 */
	aurora_shim_clpc_set_effort(ctx, effort, true, true);
	aurora_shim_clpc_poke_effort(ctx, 0U, waits);
	cancel_delayed_work_sync(&ctx->idle_work);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_held), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->effort_value), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&aurora_m5_below_full), 1);
	KUNIT_EXPECT_FALSE(test, aurora_shim_clpc_is_ultra_light(ctx));

	/* Second poke at 0, repoke, busy updates, idle_reset, and clear_busy keep 0. */
	aurora_shim_clpc_poke_effort(ctx, 0U, waits);
	aurora_shim_clpc_repoke_effort(ctx);
	aurora_shim_clpc_set_busy(ctx, 40);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 40U);
	aurora_shim_clpc_set_force_full(ctx, true, true);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->kunit_last_clpc_busy), 40U);
	aurora_shim_clpc_set_force_full(ctx, false, false);
	aurora_shim_clpc_set_busy(ctx, 500);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&aurora_m5_below_full), 1);

	aurora_shim_clpc_idle_reset(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->kunit_clpc_busy_valid));
	aurora_shim_clpc_clear_busy(ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	aurora_shim_clpc_set_effort(ctx, effort, true, true);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);

	/* Host waiter lift raises effort to 0x10000 immediately and clears below_full. */
	aurora_clpc_boost_for_waiter();
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&aurora_m5_below_full), 0);

	/*
	 * Attempting to drop from 0x10000 to 0 with stale seen_waits stays at
	 * 0x10000 via the Dekker waiter check; matching waits drops cleanly to 0.
	 */
	aurora_shim_clpc_poke_effort(ctx, 0U, waits - 1);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort),
			AURORA_CLPC_EFFORT_FULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&aurora_m5_below_full), 0);
	aurora_shim_clpc_poke_effort(ctx, 0U, waits);
	KUNIT_EXPECT_EQ(test, aurora_clpc_read_effort(effort), 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&aurora_m5_below_full), 1);

	/* Detaching M5 effort_ptr clears global waiter-boost hook cleanly. */
	aurora_shim_clpc_set_effort(ctx, NULL, false, false);
	KUNIT_EXPECT_EQ(test, atomic_read(&aurora_m5_below_full), 0);
}

static struct kunit_case aurora_clpc_effort_cases[] = {
	KUNIT_CASE(aurora_clpc_effort_light_drain_test),
	KUNIT_CASE(aurora_clpc_effort_heavy_and_unknown_hold_test),
	KUNIT_CASE(aurora_clpc_effort_hysteresis_and_restore_test),
	KUNIT_CASE(aurora_clpc_effort_continuous_ramp_and_decay_test),
	KUNIT_CASE(aurora_clpc_effort_closed_loop_stability_test),
	KUNIT_CASE(aurora_clpc_effort_120hz_frame_and_lift_test),
	KUNIT_CASE(aurora_clpc_effort_m5_demand_effort_test),
	KUNIT_CASE(aurora_clpc_effort_poke_race_and_teardown_test),
	KUNIT_CASE(aurora_clpc_effort_long_run_and_repoke_idle_test),
	KUNIT_CASE(aurora_clpc_idle_reset_and_boost_separation_test),
	{}
};

static struct kunit_suite aurora_clpc_effort_suite = {
	.name = "aurora_clpc_effort",
	.test_cases = aurora_clpc_effort_cases,
};

kunit_test_suite(aurora_clpc_effort_suite);
#endif

#if IS_ENABLED(CONFIG_CPU_FREQ)
#define AURORA_FEED_MAX_POLICIES 8

struct aurora_feed_qos {
	struct mutex lock;
	struct notifier_block nb;
	struct cpufreq_policy *policies[AURORA_FEED_MAX_POLICIES];
	struct freq_qos_request reqs[AURORA_FEED_MAX_POLICIES];
	u32 maxima[AURORA_FEED_MAX_POLICIES];
	u32 applied[AURORA_FEED_MAX_POLICIES];
	unsigned int floor_pct;
	bool registered;
	bool wanted;
	atomic_t stopping;
};

static u32 aurora_feed_target_floor(u32 maximum, unsigned int floor_pct, bool enabled)
{
	if (enabled)
		return (u32)(((u64)maximum * floor_pct) / 100ULL);
	return FREQ_QOS_MIN_DEFAULT_VALUE;
}

static bool aurora_feed_apply_locked(struct aurora_feed_qos *q, bool enabled)
{
	bool active = enabled && !atomic_read(&q->stopping);
	bool applied_any = false;
	int i;

	for (i = 0; i < AURORA_FEED_MAX_POLICIES; i++) {
		u32 value;

		if (!q->policies[i])
			continue;
		value = aurora_feed_target_floor(q->maxima[i], q->floor_pct, active);
		if (q->applied[i] != value) {
			if (freq_qos_update_request(&q->reqs[i], (s32)value) >= 0)
				q->applied[i] = value;
		}
		if (q->applied[i] != FREQ_QOS_MIN_DEFAULT_VALUE)
			applied_any = true;
	}
	return applied_any;
}

static void aurora_feed_add_locked(struct aurora_feed_qos *q,
				   struct cpufreq_policy *policy)
{
	int i, slot = -1;

	for (i = 0; i < AURORA_FEED_MAX_POLICIES; i++) {
		if (q->policies[i] == policy)
			return;
		if (slot < 0 && !q->policies[i])
			slot = i;
	}
	if (slot < 0)
		return;
	if (freq_qos_add_request(&policy->constraints, &q->reqs[slot],
				 FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE) < 0)
		return;
	kobject_get(&policy->kobj);
	q->policies[slot] = policy;
	q->maxima[slot] = policy->cpuinfo.max_freq;
	q->applied[slot] = FREQ_QOS_MIN_DEFAULT_VALUE;
}

static void aurora_feed_remove_locked(struct aurora_feed_qos *q,
				      struct cpufreq_policy *policy)
{
	int i;

	for (i = 0; i < AURORA_FEED_MAX_POLICIES; i++) {
		if (q->policies[i] != policy)
			continue;
		freq_qos_remove_request(&q->reqs[i]);
		cpufreq_cpu_put(policy);
		q->policies[i] = NULL;
		q->maxima[i] = 0;
		q->applied[i] = FREQ_QOS_MIN_DEFAULT_VALUE;
		return;
	}
}

static int aurora_feed_policy_cb(struct notifier_block *nb,
				 unsigned long event, void *data)
{
	struct aurora_feed_qos *q = container_of(nb, struct aurora_feed_qos, nb);
	struct cpufreq_policy *policy = data;

	mutex_lock(&q->lock);
	if (event == CPUFREQ_REMOVE_POLICY) {
		aurora_feed_remove_locked(q, policy);
	} else if (event == CPUFREQ_CREATE_POLICY && !atomic_read(&q->stopping)) {
		aurora_feed_add_locked(q, policy);
	} else {
		mutex_unlock(&q->lock);
		return NOTIFY_DONE;
	}
	aurora_feed_apply_locked(q, q->wanted);
	mutex_unlock(&q->lock);
	return NOTIFY_OK;
}

void *aurora_shim_feed_qos_alloc(unsigned int floor_pct)
{
	struct aurora_feed_qos *q;
	unsigned int cpu;

	if (!floor_pct || floor_pct > 100)
		return NULL;
	q = kzalloc(sizeof(*q), GFP_KERNEL);
	if (!q)
		return NULL;
	mutex_init(&q->lock);
	q->floor_pct = floor_pct;
	q->nb.notifier_call = aurora_feed_policy_cb;

	if (cpufreq_register_notifier(&q->nb, CPUFREQ_POLICY_NOTIFIER) < 0) {
		kfree(q);
		return NULL;
	}
	q->registered = true;

	for (cpu = 0; cpu < nr_cpu_ids; cpu++) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
		struct cpufreq_policy *current_pol;

		if (!policy)
			continue;
		down_read(&policy->rwsem);
		mutex_lock(&q->lock);
		current_pol = cpufreq_cpu_get(cpu);
		if (current_pol == policy && policy->max_freq_req.qos)
			aurora_feed_add_locked(q, policy);
		if (current_pol)
			cpufreq_cpu_put(current_pol);
		mutex_unlock(&q->lock);
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);
	}
	return q;
}

bool aurora_shim_feed_qos_apply(void *ctx, bool enabled)
{
	struct aurora_feed_qos *q = ctx;
	bool applied;

	if (!q)
		return false;
	mutex_lock(&q->lock);
	q->wanted = enabled;
	applied = aurora_feed_apply_locked(q, enabled);
	mutex_unlock(&q->lock);
	return applied;
}

void aurora_shim_feed_qos_begin_stop(void *ctx)
{
	struct aurora_feed_qos *q = ctx;

	if (q)
		atomic_set(&q->stopping, 1);
}

void aurora_shim_feed_qos_destroy(void *ctx)
{
	struct aurora_feed_qos *q = ctx;
	int i;

	if (!q)
		return;
	atomic_set(&q->stopping, 1);
	if (q->registered) {
		cpufreq_unregister_notifier(&q->nb, CPUFREQ_POLICY_NOTIFIER);
		q->registered = false;
	}
	mutex_lock(&q->lock);
	for (i = 0; i < AURORA_FEED_MAX_POLICIES; i++) {
		if (q->policies[i])
			aurora_feed_remove_locked(q, q->policies[i]);
	}
	mutex_unlock(&q->lock);
	kfree(q);
}
#else
void *aurora_shim_feed_qos_alloc(unsigned int floor_pct)
{
	return NULL;
}

bool aurora_shim_feed_qos_apply(void *ctx, bool enabled)
{
	return false;
}

void aurora_shim_feed_qos_begin_stop(void *ctx)
{
}

void aurora_shim_feed_qos_destroy(void *ctx)
{
}
#endif

int aurora_shim_rtkit_set_rx_util_min(struct apple_rtkit *rtk, int util_min)
{
	if (!rtk)
		return -ENODEV;
	return apple_rtkit_set_rx_util_min(rtk, util_min);
}

/*
 * Publish a firmware crash log as a device coredump. RTKit frees its copy of
 * the log when the crashed callback returns, so the coredump gets its own.
 * devcoredump holds one coredump per device: while the first is held, the log
 * of a second coprocessor is dropped.
 */
void aurora_shim_save_crash_log(struct device *dev, const void *log,
				size_t size)
{
	void *copy;

	if (!dev || !log || !size)
		return;
	copy = vmalloc(size);
	if (!copy)
		return;
	memcpy(copy, log, size);
	dev_coredumpv(dev, copy, size, GFP_KERNEL);
}

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
static void aurora_crash_log_save_test(struct kunit *test)
{
	static const u8 log[] = { 'E', 'H', 'L', 'C', 0, 0xa5, 0x5a, 0xff };
	const struct bin_attribute *data;
	struct kernfs_node *link;
	struct device *dev, *dump;
	u8 src[sizeof(log)], out[sizeof(log)] = {};

	if (!IS_ENABLED(CONFIG_DEV_COREDUMP))
		kunit_skip(test, "needs CONFIG_DEV_COREDUMP");
	dev = kunit_device_register(test, "aurora-crash-log");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	/* RTKit passes no log when it could not map or read the buffer. */
	aurora_shim_save_crash_log(dev, NULL, 0);
	aurora_shim_save_crash_log(dev, log, 0);
	aurora_shim_save_crash_log(NULL, log, sizeof(log));
	KUNIT_ASSERT_NULL(test, sysfs_get_dirent(dev->kobj.sd, "devcoredump"));

	/* The coredump outlives the caller's buffer. */
	memcpy(src, log, sizeof(log));
	aurora_shim_save_crash_log(dev, src, sizeof(src));
	memset(src, 0, sizeof(src));

	link = sysfs_get_dirent(dev->kobj.sd, "devcoredump");
	KUNIT_ASSERT_NOT_NULL(test, link);
	dump = kobj_to_dev(link->symlink.target_kn->priv);
	data = dump->class->dev_groups[0]->bin_attrs[0];
	KUNIT_EXPECT_EQ(test, data->read(NULL, &dump->kobj, data, out, 0,
					 sizeof(out)), sizeof(log));
	KUNIT_EXPECT_MEMEQ(test, out, log, sizeof(log));
	sysfs_put(link);
	dev_coredump_put(dev);
}

static struct kunit_case aurora_crash_log_cases[] = {
	KUNIT_CASE(aurora_crash_log_save_test),
	{}
};

static struct kunit_suite aurora_crash_log_suite = {
	.name = "aurora_crash_log",
	.test_cases = aurora_crash_log_cases,
};

kunit_test_suite(aurora_crash_log_suite);
#endif

void aurora_shim_cpu_capacity_bounds(u32 *max_non_top_out, u32 *top_out)
{
	unsigned long top = 0;
	unsigned long non_top = 0;
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		top = max(top, arch_scale_cpu_capacity(cpu));
	for_each_possible_cpu(cpu) {
		unsigned long cap = arch_scale_cpu_capacity(cpu);

		if (cap < top)
			non_top = max(non_top, cap);
	}
	if (max_non_top_out)
		*max_non_top_out = (u32)min_t(unsigned long, non_top,
					      SCHED_CAPACITY_SCALE);
	if (top_out)
		*top_out = (u32)min_t(unsigned long, top, SCHED_CAPACITY_SCALE);
}

/*
 * GEM_USERPTR headroom, as in drm/asahi: an import may not push available
 * memory (MemAvailable) below 1/8 of RAM, capped at 2 GiB (about 1.9 GiB on a
 * 16 GiB Mac). Pinned pages cannot be reclaimed, so an import past that point
 * would drive reclaim into a livelock and the OOM killer onto whatever else
 * runs, the compositor first; it fails with -ENOMEM instead.
 */
#define AURORA_USERPTR_RESERVE_MAX		SZ_2G
/*
 * Imports smaller than this skip the reserve, so small buffers keep working
 * while MemAvailable is under it, which is normal with a browser or game open.
 */
#define AURORA_USERPTR_HEADROOM_MIN_BYTES	SZ_16M
/* Pages pinned per pin_user_pages_fast() call: 64 MiB at 16 KiB pages. */
#define AURORA_USERPTR_PIN_CHUNK		4096UL

static u64 aurora_userptr_reserve_bytes(u64 total_ram)
{
	return min_t(u64, total_ram / 8, AURORA_USERPTR_RESERVE_MAX);
}

static bool aurora_userptr_headroom_enforced(u64 size)
{
	return size >= AURORA_USERPTR_HEADROOM_MIN_BYTES;
}

/*
 * Whether an import of @size bytes, @file_bytes of them in file-backed
 * mappings, is refused before pinning: pinning those can take all of them off
 * MemAvailable, and @avail cannot spare that and keep @reserve.
 */
static bool aurora_userptr_precheck_refused(u64 size, u64 file_bytes,
					    u64 avail, u64 reserve)
{
	if (!aurora_userptr_headroom_enforced(size) ||
	    file_bytes < AURORA_USERPTR_HEADROOM_MIN_BYTES)
		return false;
	return avail < reserve || file_bytes > avail - reserve;
}

/*
 * Whether pinning a chunk of @chunk_bytes left available memory below
 * @reserve by using up memory: pinning evictable file-LRU pages
 * (@file_pages), or faulting or swapping in at least half the chunk.
 * Pinning anonymous memory that is already resident takes nothing off
 * MemAvailable, so it is allowed below the reserve; comparing the drop with
 * half the chunk keeps unrelated page faults elsewhere from refusing it.
 */
static bool aurora_userptr_chunk_exceeded_reserve(u64 avail_before,
						  u64 avail_after,
						  u64 chunk_bytes,
						  unsigned long file_pages,
						  u64 reserve)
{
	if (avail_after >= reserve)
		return false;
	if (file_pages)
		return true;
	return avail_before > avail_after &&
	       avail_before - avail_after >= max_t(u64, chunk_bytes / 2, 1);
}

static u64 aurora_userptr_mem_available(void)
{
	/* Already excludes file pages counted as pinned below. */
	return (u64)si_mem_available() << PAGE_SHIFT;
}

/*
 * Bytes of [@addr, @addr + @size) in @mm mapped by regular file-backed VMAs
 * that are not shmem and not mlocked. A long-term pin keeps their page cache
 * from being evicted (MAP_SHARED) or copies it into new anonymous pages
 * (MAP_PRIVATE), either way taking up to this much off MemAvailable.
 */
static int aurora_userptr_range_file_bytes(struct mm_struct *mm,
					   unsigned long addr,
					   unsigned long size, u64 *out)
{
	unsigned long end = addr + size;
	unsigned long cur = addr;
	u64 total = 0;

	*out = 0;
	if (!size || end < addr)
		return 0;
	if (mmap_read_lock_killable(mm))
		return -EINTR;
	while (cur < end) {
		struct vm_area_struct *vma = find_vma(mm, cur);
		unsigned long seg_start, seg_end;

		if (!vma || vma->vm_start >= end)
			break;
		seg_start = max(cur, vma->vm_start);
		seg_end = min(end, vma->vm_end);
		if (vma->vm_file && !(vma->vm_flags & VM_LOCKED) &&
		    !shmem_mapping(vma->vm_file->f_mapping))
			total += seg_end - seg_start;
		cur = seg_end;
	}
	mmap_read_unlock(mm);
	*out = total;
	return 0;
}

/*
 * Pages of @pages[0..@count) on the evictable file LRU: not anonymous, not
 * swap-backed (shmem), not unevictable or mlocked. si_mem_available() counts
 * these as reclaimable until si_mem_account_pinned_file_pages() says they are
 * pinned.
 */
static unsigned long aurora_userptr_count_file_lru(struct page **pages,
						   unsigned long count)
{
	unsigned long i, file_pages = 0;

	for (i = 0; i < count; i++) {
		struct folio *folio = page_folio(pages[i]);

		if (!folio_test_anon(folio) && !folio_test_swapbacked(folio) &&
		    !folio_test_unevictable(folio) && !folio_test_mlocked(folio))
			file_pages++;
	}
	return file_pages;
}

#ifdef CONFIG_MM_SUBPAGE
struct aurora_user_fragments {
	unsigned long count;
	unsigned long max_records;
	unsigned long granule;
	unsigned long per_page;
	struct user_page_fragment records[];
};

static struct page *aurora_whole_native_page(const struct user_page_fragment *rec,
					     unsigned long n,
					     unsigned long granule)
{
	unsigned long i;

	if (!IS_ALIGNED(rec->offset, PAGE_SIZE))
		return NULL;
	for (i = 0; i < n; i++) {
		if (rec[i].folio != rec->folio || rec[i].length != granule ||
		    rec[i].offset != rec->offset + i * granule)
			return NULL;
	}
	return folio_page(rec->folio, rec->offset >> PAGE_SHIFT);
}

static int aurora_userptr_alloc_fragments(struct mm_struct *mm,
					  unsigned long nr_pages,
					  void **frags_out)
{
	unsigned long granule = mm_page_size(mm);
	unsigned long per_page;
	struct aurora_user_fragments *frags;

	*frags_out = NULL;
	if (granule >= PAGE_SIZE)
		return 0;

	per_page = PAGE_SIZE / granule;
	if (nr_pages > (ULONG_MAX >> PAGE_SHIFT) / per_page)
		return -ENOMEM;

	frags = kvzalloc(struct_size(frags, records, nr_pages * per_page),
			 GFP_KERNEL_ACCOUNT);
	if (!frags)
		return -ENOMEM;

	frags->max_records = nr_pages * per_page;
	frags->granule = granule;
	frags->per_page = per_page;
	*frags_out = frags;
	return 0;
}

static long aurora_pin_user_fragments_chunk(struct mm_struct *mm,
					    unsigned long start,
					    unsigned long chunk_pages,
					    unsigned int gup_flags,
					    struct page **pages,
					    void *frags_opaque)
{
	struct aurora_user_fragments *frags = frags_opaque;
	unsigned long start_rec = frags->count;
	unsigned long length = chunk_pages << PAGE_SHIFT;
	unsigned long done = 0;
	unsigned long i;

	while (done < length) {
		long n;

		if (fatal_signal_pending(current))
			return -EINTR;
		if (frags->count >= frags->max_records)
			return -EFAULT;

		n = pin_user_fragments_remote(mm, start + done, length - done,
					      gup_flags,
					      frags->records + frags->count,
					      frags->max_records - frags->count);
		if (n <= 0)
			return n ? n : -EFAULT;
		for (i = frags->count; i < frags->count + n; i++)
			done += frags->records[i].length;
		frags->count += n;
	}

	if (frags->count - start_rec != chunk_pages * frags->per_page)
		return -EFAULT;

	for (i = 0; i < chunk_pages; i++) {
		const struct user_page_fragment *rec =
			&frags->records[start_rec + i * frags->per_page];

		pages[i] = aurora_whole_native_page(rec, frags->per_page,
						    frags->granule);
		if (!pages[i])
			return -EFAULT;
	}
	return (long)chunk_pages;
}

static void aurora_release_pinned_pages(struct page **pages,
					unsigned long nr_pages, void *frags,
					bool dirty, bool dirty_lock)
{
	if (frags) {
		struct aurora_user_fragments *sub = frags;

		if (sub->count)
			release_user_fragments(sub->records, sub->count, dirty);
		kvfree(sub);
	} else if (nr_pages) {
		if (dirty_lock)
			unpin_user_pages_dirty_lock(pages, nr_pages, dirty);
		else
			unpin_user_pages(pages, nr_pages);
	}
}
#else
static int aurora_userptr_alloc_fragments(struct mm_struct *mm,
					  unsigned long nr_pages,
					  void **frags_out)
{
	*frags_out = NULL;
	return 0;
}

static long aurora_pin_user_fragments_chunk(struct mm_struct *mm,
					    unsigned long start,
					    unsigned long chunk_pages,
					    unsigned int gup_flags,
					    struct page **pages,
					    void *frags_opaque)
{
	return -EOPNOTSUPP;
}

static void aurora_release_pinned_pages(struct page **pages,
					unsigned long nr_pages, void *frags,
					bool dirty, bool dirty_lock)
{
	if (nr_pages) {
		if (dirty_lock)
			unpin_user_pages_dirty_lock(pages, nr_pages, dirty);
		else
			unpin_user_pages(pages, nr_pages);
	}
}
#endif

/*
 * Pins @size bytes at @userptr in the current process, long-term, and maps
 * them for @dev. All of the range is pinned or none of it. Fails with -ENOMEM
 * where the import would push available memory below the reserve, -EINTR on a
 * fatal signal, and -EFAULT where a page cannot be pinned. On success
 * *@file_pages_out pages are accounted with si_mem_account_pinned_file_pages(),
 * which aurora_shim_userptr_unpin() reverses.
 */
int aurora_shim_userptr_pin(struct device *dev, u64 userptr, u64 size,
			    bool readonly, struct page ***pages_out,
			    unsigned long *nr_pages_out,
			    unsigned long *file_pages_out,
			    struct sg_table **sgt_out,
			    struct mm_struct **mm_out,
			    void **frags_out)
{
	unsigned long nr_pages = size >> PAGE_SHIFT;
	unsigned int gup_flags = FOLL_LONGTERM | (readonly ? 0 : FOLL_WRITE);
	bool enforce = aurora_userptr_headroom_enforced(size);
	struct mm_struct *mm = current->mm;
	unsigned long file_pages = 0;
	unsigned long done = 0;
	struct page **pages;
	struct sg_table *sgt;
	void *frags = NULL;
	u64 reserve = 0;
	int ret;

	if (!nr_pages || !dev || (size & ~PAGE_MASK) ||
	    (userptr & ~PAGE_MASK) || nr_pages > INT_MAX)
		return -EINVAL;
	if (!mm)
		return -EFAULT;

	if (enforce) {
		u64 file_bytes;

		reserve = aurora_userptr_reserve_bytes((u64)totalram_pages()
						       << PAGE_SHIFT);
		ret = aurora_userptr_range_file_bytes(mm, userptr, size,
						      &file_bytes);
		if (ret)
			return ret;
		if (aurora_userptr_precheck_refused(size, file_bytes,
						    aurora_userptr_mem_available(),
						    reserve))
			return -ENOMEM;
	}

	pages = kvmalloc_array(nr_pages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;

	ret = aurora_userptr_alloc_fragments(mm, nr_pages, &frags);
	if (ret) {
		kvfree(pages);
		return ret;
	}

	while (done < nr_pages) {
		unsigned long chunk = min(nr_pages - done,
					  AURORA_USERPTR_PIN_CHUNK);
		u64 avail_before = 0;
		unsigned long file;
		long pinned;

		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto unpin;
		}
		if (enforce)
			avail_before = aurora_userptr_mem_available();
		if (frags)
			pinned = aurora_pin_user_fragments_chunk(mm,
								 userptr + (done << PAGE_SHIFT),
								 chunk,
								 gup_flags,
								 pages + done,
								 frags);
		else
			pinned = pin_user_pages_fast(userptr + (done << PAGE_SHIFT),
						     chunk, gup_flags,
						     pages + done);
		if (pinned <= 0) {
			ret = pinned ? (int)pinned : -EFAULT;
			goto unpin;
		}
		pinned = min_t(unsigned long, pinned, chunk);
		file = aurora_userptr_count_file_lru(pages + done, pinned);
		done += pinned;
		if (file) {
			si_mem_account_pinned_file_pages(file);
			file_pages += file;
		}
		if (enforce &&
		    aurora_userptr_chunk_exceeded_reserve(avail_before,
							  aurora_userptr_mem_available(),
							  (u64)pinned << PAGE_SHIFT,
							  file, reserve)) {
			ret = -ENOMEM;
			goto unpin;
		}
	}

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt) {
		ret = -ENOMEM;
		goto unpin;
	}

	ret = sg_alloc_table_from_pages(sgt, pages, nr_pages, 0, size,
					GFP_KERNEL);
	if (ret)
		goto free_sgt;

	ret = dma_map_sgtable(dev, sgt,
			      readonly ? DMA_TO_DEVICE : DMA_BIDIRECTIONAL,
			      DMA_ATTR_SKIP_CPU_SYNC);
	if (ret)
		goto free_table;

	mmgrab(mm);
	atomic64_add(nr_pages, &mm->pinned_vm);

	*pages_out = pages;
	*nr_pages_out = nr_pages;
	*file_pages_out = file_pages;
	*sgt_out = sgt;
	*mm_out = mm;
	*frags_out = frags;
	return 0;

free_table:
	sg_free_table(sgt);
free_sgt:
	kfree(sgt);
unpin:
	aurora_release_pinned_pages(pages, done, frags, false, false);
	if (file_pages)
		si_mem_account_pinned_file_pages(-(long)file_pages);
	kvfree(pages);
	return ret;
}

void aurora_shim_userptr_unpin(struct device *dev, struct page **pages,
			       unsigned long nr_pages,
			       unsigned long file_pages, struct sg_table *sgt,
			       bool readonly, struct mm_struct *mm,
			       void *frags)
{
	if (sgt) {
		if (dev)
			dma_unmap_sgtable(dev, sgt,
					  readonly ? DMA_TO_DEVICE
						   : DMA_BIDIRECTIONAL,
					  DMA_ATTR_SKIP_CPU_SYNC);
		sg_free_table(sgt);
		kfree(sgt);
	}
	if (pages) {
		aurora_release_pinned_pages(pages, nr_pages, frags, !readonly,
					    true);
		kvfree(pages);
	}
	if (file_pages)
		si_mem_account_pinned_file_pages(-(long)file_pages);
	if (mm) {
		atomic64_sub(nr_pages, &mm->pinned_vm);
		mmdrop(mm);
	}
}

/* Returns 0, or the number of the first userptr headroom case that fails. */
int aurora_shim_userptr_headroom_selftest(void)
{
	static const struct {
		u64 before, after, chunk;
		unsigned long file;
		bool exceeded;
	} chunks[] = {
		/* Above the reserve: always allowed. */
		{ 4ULL * SZ_1G, 3ULL * SZ_1G, SZ_64M, 1024, false },
		{ 3ULL * SZ_1G, SZ_2G, SZ_64M, 1024, false },
		/* Resident anonymous memory below it, small drops: allowed. */
		{ SZ_1G, SZ_1G, SZ_64M, 0, false },
		{ SZ_1G, 1100ULL * SZ_1M, SZ_64M, 0, false },
		{ 1900ULL * SZ_1M, 1899ULL * SZ_1M, SZ_64M, 0, false },
		{ 1900ULL * SZ_1M, 1900ULL * SZ_1M - SZ_32M + 1, SZ_64M, 0,
		  false },
		/* Faulting or swapping in half the chunk or more: refused. */
		{ 1900ULL * SZ_1M, 1900ULL * SZ_1M - SZ_32M, SZ_64M, 0, true },
		{ 2100ULL * SZ_1M, 2000ULL * SZ_1M, SZ_64M, 0, true },
		{ SZ_1G, 960ULL * SZ_1M, SZ_64M, 0, true },
		/* Pinning file-LRU pages below it: always refused. */
		{ SZ_1G, SZ_1G, SZ_64M, 64, true },
	};
	static const struct {
		u64 size, file, avail;
		bool refused;
	} prechecks[] = {
		/* Under 16 MiB, or under 16 MiB of file pages: no check. */
		{ SZ_16M - PAGE_SIZE, SZ_16M - PAGE_SIZE, 0, false },
		{ SZ_1G, SZ_16M - PAGE_SIZE, 0, false },
		{ SZ_1G, 0, SZ_1G, false },
		/* File pages must fit above the reserve. */
		{ SZ_16M, SZ_16M, SZ_2G + SZ_16M, false },
		{ SZ_16M, SZ_16M, SZ_2G + SZ_16M - 1, true },
		{ 10ULL * SZ_1G, 10ULL * SZ_1G, 12ULL * SZ_1G, false },
		{ 10ULL * SZ_1G, 10ULL * SZ_1G, 11ULL * SZ_1G, true },
		{ SZ_1G, SZ_16M, SZ_1G, true },
	};
	u64 reserve = aurora_userptr_reserve_bytes(16ULL * SZ_1G);
	unsigned int i, n = 1;

	if (aurora_userptr_reserve_bytes(SZ_512M) != SZ_64M)
		return n;
	n++;
	if (aurora_userptr_reserve_bytes(SZ_1G) != SZ_128M)
		return n;
	n++;
	if (reserve != SZ_2G)
		return n;
	n++;
	if (aurora_userptr_reserve_bytes(128ULL * SZ_1G) != SZ_2G)
		return n;
	n++;
	if (aurora_userptr_headroom_enforced(SZ_16M - 1) ||
	    !aurora_userptr_headroom_enforced(SZ_16M))
		return n;
	for (i = 0; i < ARRAY_SIZE(chunks); i++) {
		n++;
		if (aurora_userptr_chunk_exceeded_reserve(chunks[i].before,
							  chunks[i].after,
							  chunks[i].chunk,
							  chunks[i].file,
							  reserve) !=
		    chunks[i].exceeded)
			return n;
	}
	for (i = 0; i < ARRAY_SIZE(prechecks); i++) {
		n++;
		if (aurora_userptr_precheck_refused(prechecks[i].size,
						    prechecks[i].file,
						    prechecks[i].avail,
						    reserve) !=
		    prechecks[i].refused)
			return n;
	}
	return 0;
}

struct aurora_sg_cursor {
	struct scatterlist *sg;
	unsigned int left;
	u64 off;
};

int aurora_shim_sg_cursor_init(struct aurora_sg_cursor *c, struct sg_table *sgt,
			       size_t start, size_t count)
{
	u64 skip = (u64)start * PAGE_SIZE, need = ((u64)start + count) * PAGE_SIZE, seen = 0;
	struct scatterlist *sg;
	unsigned int i;

	if (!sgt || !count)
		return -EINVAL;
	c->sg = NULL;
	for_each_sgtable_dma_sg(sgt, sg, i) {
		u64 len = sg_dma_len(sg);

		if (!c->sg && skip < seen + len) {
			c->sg = sg;
			c->left = sgt->nents - i;
			c->off = skip - seen;
		}
		seen += len;
		if (seen >= need)
			return 0;
	}
	return -EINVAL;
}

/* The DMA addresses of the next @n pages from @c, which init counted, into @out. */
void aurora_shim_sg_cursor_fill(struct aurora_sg_cursor *c, u64 *out, size_t n)
{
	while (n--) {
		*out++ = sg_dma_address(c->sg) + c->off;
		c->off += PAGE_SIZE;
		if (c->off >= sg_dma_len(c->sg) && c->left > 1) {
			c->sg = sg_next(c->sg);
			c->left--;
			c->off = 0;
		}
	}
}

int aurora_shim_sg_cursor_selftest(void)
{
	static const u64 base[3] = { SZ_1G, 2ULL * SZ_1G, 3ULL * SZ_1G };
	static const unsigned int pages[3] = { 2, 1, 3 };
	static const u64 want[4] = { SZ_1G + PAGE_SIZE, 2ULL * SZ_1G, 3ULL * SZ_1G,
				     3ULL * SZ_1G + PAGE_SIZE };
	struct aurora_sg_cursor c;
	struct scatterlist *sg;
	struct sg_table sgt;
	unsigned int i;
	u64 out[4];
	int ret = 0;

	if (sg_alloc_table(&sgt, 3, GFP_KERNEL))
		return -ENOMEM;
	for_each_sg(sgt.sgl, sg, 3, i) {
		sg_dma_address(sg) = base[i];
		sg_dma_len(sg) = pages[i] * PAGE_SIZE;
	}
	if (aurora_shim_sg_cursor_init(&c, &sgt, 1, 4)) {
		ret = 1;
	} else {
		aurora_shim_sg_cursor_fill(&c, out, 1);
		aurora_shim_sg_cursor_fill(&c, out + 1, 3);
		for (i = 0; i < 4 && !ret; i++)
			if (out[i] != want[i])
				ret = 2 + i;
	}
	if (!ret && aurora_shim_sg_cursor_init(&c, &sgt, 5, 1))
		ret = 6;
	if (!ret) {
		aurora_shim_sg_cursor_fill(&c, out, 1);
		if (out[0] != 3ULL * SZ_1G + 2 * PAGE_SIZE)
			ret = 7;
	}
	if (!ret && aurora_shim_sg_cursor_init(&c, &sgt, 0, 7) != -EINVAL)
		ret = 8;
	sg_free_table(&sgt);
	return ret;
}

/*
 * Lazy O(log n) cumulative segment-end index for repeated nonzero seeks into a
 * multi-segment sg_table (linux#5438). Mirrored by shim.rs SgSeekCache.
 */
struct aurora_sg_seek_cache {
	struct sg_table *sgt;
	struct scatterlist **sgs;
	u64 *ends;
	unsigned int nents;
	unsigned int indexed;
	u64 prefix_bytes;
	u64 total_bytes;
	u8 nonzero_seeks;
	u64 backing_gen;
};

void aurora_shim_sg_seek_cache_free(struct aurora_sg_seek_cache *cache)
{
	if (!cache)
		return;
	kvfree(cache->sgs);
	kvfree(cache->ends);
	memset(cache, 0, sizeof(*cache));
}

static void aurora_sg_seek_build(struct aurora_sg_seek_cache *cache,
				 struct sg_table *sgt)
{
	struct scatterlist **sgs;
	u64 *ends;
	struct scatterlist *sg;
	unsigned int i, indexed = 0;
	u64 seen = 0, prefix = 0;
	bool valid_prefix = true;

	if (!sgt || sgt->nents <= 1)
		return;

	sgs = kvcalloc(sgt->nents, sizeof(*sgs), GFP_KERNEL_ACCOUNT);
	if (!sgs)
		return;
	ends = kvcalloc(sgt->nents, sizeof(*ends), GFP_KERNEL_ACCOUNT);
	if (!ends) {
		kvfree(sgs);
		return;
	}

	for_each_sgtable_dma_sg(sgt, sg, i) {
		u64 len = sg_dma_len(sg);

		if (valid_prefix &&
		    (len == 0 || !IS_ALIGNED(len, PAGE_SIZE) ||
		     len > U64_MAX - seen)) {
			valid_prefix = false;
		}
		if (len > U64_MAX - seen) {
			seen = U64_MAX;
		} else {
			seen += len;
		}
		if (valid_prefix) {
			sgs[indexed] = sg;
			ends[indexed] = seen;
			indexed++;
			prefix = seen;
		}
	}

	cache->sgt = sgt;
	cache->sgs = sgs;
	cache->ends = ends;
	cache->nents = sgt->nents;
	cache->indexed = indexed;
	cache->prefix_bytes = prefix;
	cache->total_bytes = seen;
}

int aurora_shim_sg_cursor_init_indexed(struct aurora_sg_cursor *c,
				       struct aurora_sg_seek_cache *cache,
				       struct sg_table *sgt, u64 backing_gen,
				       size_t start, size_t count)
{
	u64 skip, need;
	unsigned int lo, hi;

	if (!sgt || !count)
		return -EINVAL;

	/* Fast paths: zero-offset, single-segment, or no cache stay allocation-free. */
	if (!cache || start == 0 || sgt->nents <= 1)
		return aurora_shim_sg_cursor_init(c, sgt, start, count);

	/*
	 * A released shmem table is kfree()d and a later rebuild may reuse its
	 * address and entry count, so the table pointer alone cannot tell a
	 * stale index apart: the owner bumps @backing_gen before each release.
	 */
	if (cache->sgt != sgt || cache->nents != sgt->nents ||
	    cache->backing_gen != backing_gen) {
		aurora_shim_sg_seek_cache_free(cache);
		cache->sgt = sgt;
		cache->nents = sgt->nents;
		cache->backing_gen = backing_gen;
	}

	/* Keep the first nonzero seek linear without index allocation. */
	if (!cache->ends) {
		if (!cache->nonzero_seeks) {
			cache->nonzero_seeks = 1;
			return aurora_shim_sg_cursor_init(c, sgt, start, count);
		}
		aurora_sg_seek_build(cache, sgt);
		if (!cache->ends)
			return aurora_shim_sg_cursor_init(c, sgt, start, count);
	}

	if (start > (size_t)(U64_MAX >> PAGE_SHIFT) ||
	    count > (size_t)(U64_MAX >> PAGE_SHIFT) - start)
		return -EINVAL;
	skip = (u64)start * PAGE_SIZE;
	need = ((u64)start + count) * PAGE_SIZE;

	if (need > cache->total_bytes)
		return -EINVAL;

	if (cache->indexed > 0 && skip < cache->prefix_bytes) {
		lo = 0;
		hi = cache->indexed;
		while (lo < hi) {
			unsigned int mid = lo + (hi - lo) / 2;

			if (cache->ends[mid] <= skip)
				lo = mid + 1;
			else
				hi = mid;
		}
		c->sg = cache->sgs[lo];
		c->left = cache->nents - lo;
		c->off = skip - (lo ? cache->ends[lo - 1] : 0);
		return 0;
	}

	/* Past the valid prefix: fall back to linear scan for identical error semantics. */
	return aurora_shim_sg_cursor_init(c, sgt, start, count);
}

int aurora_shim_sg_seek_index_selftest(void)
{
	struct sg_table sgt;
	struct aurora_sg_seek_cache cache = {};
	struct aurora_sg_cursor c_idx, c_lin;
	struct scatterlist *sg;
	const unsigned int segs = 32;
	unsigned int i, total_pages = 0;
	u64 addr_idx, addr_lin;
	int ret = 0;

	if (sg_alloc_table(&sgt, segs, GFP_KERNEL))
		return -ENOMEM;

	for_each_sg(sgt.sgl, sg, segs, i) {
		unsigned int np = (i % 4) + 1;

		sg_dma_address(sg) = (u64)(i + 1) * SZ_1G;
		sg_dma_len(sg) = np * PAGE_SIZE;
		total_pages += np;
	}
	sgt.nents = segs;

	/* Zero-offset seek must NOT allocate index. */
	if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0, 0, 1) || cache.ends) {
		ret = 1;
		goto out;
	}
	/* First nonzero seek must stay linear (no index yet). */
	if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0, 1, 1) || cache.ends) {
		ret = 2;
		goto out;
	}
	/* Second nonzero seek lazily builds the index covering all 32 segments. */
	if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0, 2, 1) ||
	    !cache.ends || cache.indexed != segs) {
		ret = 3;
		goto out;
	}
	/* Verify exact equivalence with linear cursor across every single page offset. */
	for (i = 0; i < total_pages; i++) {
		if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0, i, 1) ||
		    aurora_shim_sg_cursor_init(&c_lin, &sgt, i, 1)) {
			ret = 10 + (int)i;
			goto out;
		}
		aurora_shim_sg_cursor_fill(&c_idx, &addr_idx, 1);
		aurora_shim_sg_cursor_fill(&c_lin, &addr_lin, 1);
		if (addr_idx != addr_lin) {
			ret = 1000 + (int)i;
			goto out;
		}
	}
	/* Out-of-range request must return -EINVAL. */
	if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 0,
					       total_pages, 1) != -EINVAL) {
		ret = 4;
		goto out;
	}

	/*
	 * Release and rebuild the table at the same address with the same
	 * number of entries but different segment lengths, as a shmem BO's
	 * idle release and restore can. The index built over the old table
	 * must not be used once the backing generation moves on.
	 */
	sg_free_table(&sgt);
	if (sg_alloc_table(&sgt, segs, GFP_KERNEL)) {
		aurora_shim_sg_seek_cache_free(&cache);
		return -ENOMEM;
	}
	for_each_sg(sgt.sgl, sg, segs, i) {
		unsigned int np = 4 - (i % 4);

		sg_dma_address(sg) = (u64)(i + 101) * SZ_1G;
		sg_dma_len(sg) = np * PAGE_SIZE;
	}
	sgt.nents = segs;
	for (i = 1; i < total_pages; i++) {
		if (aurora_shim_sg_cursor_init_indexed(&c_idx, &cache, &sgt, 1, i, 1) ||
		    aurora_shim_sg_cursor_init(&c_lin, &sgt, i, 1)) {
			ret = 5000 + (int)i;
			goto out;
		}
		aurora_shim_sg_cursor_fill(&c_idx, &addr_idx, 1);
		aurora_shim_sg_cursor_fill(&c_lin, &addr_lin, 1);
		if (addr_idx != addr_lin) {
			ret = 6000 + (int)i;
			goto out;
		}
	}

out:
	aurora_shim_sg_seek_cache_free(&cache);
	sg_free_table(&sgt);
	return ret;
}

void aurora_shim_warn_render_target(struct device *dev, int err, u32 width,
				    u32 height, u32 layers, u32 samples,
				    u32 utile_w, u32 utile_h, u64 tilemap,
				    u64 record, u64 tpc, u64 need, u64 avail)
{
	dev_warn_ratelimited(dev,
			     "KICK %pe: render target %ux%u layers=%u samples=%u utile=%ux%u tilemap=%#llx record=%#llx tpc=%#llx need=%#llx avail=%#llx [%s:%d]\n",
			     ERR_PTR(err), width, height, layers, samples,
			     utile_w, utile_h, tilemap, record, tpc, need, avail,
			     current->comm, task_pid_nr(current));
}

void *aurora_shim_memcg_get(void)
{
	return get_mem_cgroup_from_mm(current->mm);
}

void aurora_shim_memcg_put(void *memcg)
{
	mem_cgroup_put(memcg);
}

/* Makes @memcg the one new pages are charged to; returns the previous one. */
void *aurora_shim_memcg_enter(void *memcg)
{
	return set_active_memcg(memcg);
}

void aurora_shim_memcg_leave(void *old)
{
	set_active_memcg(old);
}

/* The memory cgroup the current task charges to instead of its own, if any. */
void *aurora_shim_memcg_active(void)
{
#ifdef CONFIG_MEMCG
	return in_task() ? current->active_memcg : this_cpu_read(int_active_memcg);
#else
	return NULL;
#endif
}

/* Stage A deep-sleep-assisted controlled warm restart (J773g and J700). */

#define AURORA_PS_POLL_US	100
#define AURORA_PS_BUSY_SETTLE_US 1000
#define AURORA_PS_TIMEOUT_US	50000
#define AURORA_ASC_CPU_CONTROL	0x44
#define AURORA_ASC_CPU_STATUS	0x4
#define AURORA_ASC_CPU_RUN	BIT(4)

struct aurora_sleep_pd {
	struct notifier_block nb;
	bool active;
};

static int aurora_sleep_pd_notify(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	if (action != GENPD_NOTIFY_PRE_OFF)
		return NOTIFY_OK;
	return notifier_from_errno(-EBUSY);
}

static void aurora_sleep_pd_release(struct device *dev, void *res)
{
	struct aurora_sleep_pd *hold = res;

	if (hold->active) {
		dev_pm_genpd_remove_notifier(dev);
		hold->active = false;
	}
}

/* Until the driver unbinds: @vetoes says whether a deep sleep has to be a light one. */
int aurora_shim_sleep_deep_veto(struct device *dev, bool (*vetoes)(struct device *dev))
{
	return devm_apple_sleep_deep_veto(dev, vetoes);
}

int aurora_shim_sleep_pd_init(struct device *dev)
{
	struct aurora_sleep_pd *hold;

	if (!dev)
		return 0;
	hold = devres_alloc(aurora_sleep_pd_release, sizeof(*hold), GFP_KERNEL);
	if (!hold)
		return -ENOMEM;
	hold->nb.notifier_call = aurora_sleep_pd_notify;
	devres_add(dev, hold);
	return 0;
}

int aurora_shim_sleep_pd_suspend_noirq_hold(struct device *dev, bool hold_firmware)
{
	struct aurora_sleep_pd *hold;
	int ret;

	if (!dev)
		return 0;
	if (pm_suspend_via_firmware() && !hold_firmware)
		return 0;
	if (!dev->pm_domain) {
		if (of_count_phandle_with_args(dev->of_node, "power-domains",
					       "#power-domain-cells") > 1)
			return -EBUSY;
		return 0;
	}
	if (!dev_pm_genpd_is_on(dev))
		return 0;
	hold = devres_find(dev, aurora_sleep_pd_release, NULL, NULL);
	if (!hold)
		return -ENODEV;
	if (hold->active)
		return 0;
	ret = dev_pm_genpd_add_notifier(dev, &hold->nb);
	if (ret)
		return ret;
	hold->active = true;
	return 0;
}

int aurora_shim_sleep_pd_resume_noirq_release(struct device *dev)
{
	struct aurora_sleep_pd *hold;

	if (!dev)
		return 0;
	hold = devres_find(dev, aurora_sleep_pd_release, NULL, NULL);
	if (hold && hold->active) {
		dev_pm_genpd_remove_notifier(dev);
		hold->active = false;
	}
	return 0;
}

bool aurora_shim_pm_suspend_via_firmware(void)
{
	return pm_suspend_via_firmware();
}

bool aurora_shim_pm_resume_via_firmware(void)
{
	return pm_resume_via_firmware();
}

struct aurora_pm_post {
	struct notifier_block nb;
	void (*post_suspend)(void *data);
	void *data;
};

/*
 * PM_POST_SUSPEND, once per system suspend and after user space is thawed. A dark wake leaves the
 * GPU stopped for the sleep that follows it. When that sleep fails before the PM core reaches the
 * GPU's .prepare, its .complete does not run either, and only this tells the driver that no
 * further resume is coming.
 */
static int aurora_pm_post_cb(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct aurora_pm_post *post = container_of(nb, struct aurora_pm_post, nb);

	if (action == PM_POST_SUSPEND)
		post->post_suspend(post->data);
	return NOTIFY_DONE;
}

void *aurora_shim_pm_post_register(void (*post_suspend)(void *data), void *data);
void *aurora_shim_pm_post_register(void (*post_suspend)(void *data), void *data)
{
	struct aurora_pm_post *post = kzalloc(sizeof(*post), GFP_KERNEL);
	int ret;

	if (!post)
		return ERR_PTR(-ENOMEM);
	post->nb.notifier_call = aurora_pm_post_cb;
	post->post_suspend = post_suspend;
	post->data = data;
	ret = register_pm_notifier(&post->nb);
	if (ret) {
		kfree(post);
		return ERR_PTR(ret);
	}
	return post;
}

/* Returns once no callback runs any more. */
void aurora_shim_pm_post_unregister(void *ptr);
void aurora_shim_pm_post_unregister(void *ptr)
{
	struct aurora_pm_post *post = ptr;

	unregister_pm_notifier(&post->nb);
	kfree(post);
}

bool aurora_shim_pm_dark_wake(void)
{
	return pm_dark_wake();
}

u64 aurora_shim_sleep_resume_count(void)
{
	return apple_sleep_resume_count();
}

/*
 * Walk the GPU's single power-domain link to the PMGR power-state node (under
 * a syscon PMGR controller) and any associated PMP report entry (either
 * wrapping the PMGR node in power-domains or named by apple,pmp-report-entry).
 */
static int aurora_sleep_resolve_domains(struct device_node *gpu,
					struct device_node **ps_out,
					struct device_node **req_out)
{
	struct device_node *dom, *ps, *req = NULL;

	if (!gpu)
		return -EINVAL;
	dom = of_parse_phandle(gpu, "power-domains", 0);
	if (!dom)
		return -ENODEV;

	if (dom->parent && !IS_ERR(syscon_node_to_regmap(dom->parent))) {
		ps = dom;
		req = of_parse_phandle(gpu, "apple,pmp-report-entry", 0);
	} else {
		struct device_node *explicit;

		if (of_count_phandle_with_args(dom, "power-domains",
					       "#power-domain-cells") != 1) {
			of_node_put(dom);
			return -ENODEV;
		}
		ps = of_parse_phandle(dom, "power-domains", 0);
		if (!ps || !ps->parent ||
		    IS_ERR(syscon_node_to_regmap(ps->parent))) {
			of_node_put(ps);
			of_node_put(dom);
			return -ENODEV;
		}
		explicit = of_parse_phandle(gpu, "apple,pmp-report-entry", 0);
		if (explicit && explicit != dom) {
			of_node_put(explicit);
			of_node_put(ps);
			of_node_put(dom);
			return -EINVAL;
		}
		of_node_put(explicit);
		req = dom;
	}

	if (ps_out)
		*ps_out = ps;
	else
		of_node_put(ps);
	if (req_out)
		*req_out = req;
	else
		of_node_put(req);
	return 0;
}

static struct device_node *aurora_sleep_ps_node(struct device *dev)
{
	struct device_node *ps = NULL;

	if (!dev || aurora_sleep_resolve_domains(dev->of_node, &ps, NULL))
		return NULL;
	return ps;
}

static int aurora_sleep_ps_regmap(struct device *dev, struct regmap **regmap, u32 *offset)
{
	struct device_node *np = aurora_sleep_ps_node(dev);
	int ret;

	if (!np)
		return -EINVAL;
	ret = of_property_read_u32(np, "reg", offset);
	if (!ret) {
		*regmap = np->parent ? syscon_node_to_regmap(np->parent) : ERR_PTR(-EINVAL);
		ret = PTR_ERR_OR_ZERO(*regmap);
	}
	of_node_put(np);
	return ret;
}

static u32 aurora_sleep_ps_on(struct device *dev, u32 val, u32 saved)
{
	u32 ps_auto, ps_min;

	val &= ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_AUTO | AURORA_PS_BUSY |
		 AURORA_PS_FLAGS | AURORA_PS_ACTUAL | AURORA_PS_TARGET);
	if (!of_property_read_u32(dev->of_node, "apple,sleep-ps-min", &ps_min))
		val = (val & ~AURORA_PS_MIN) | FIELD_PREP(AURORA_PS_MIN, ps_min & 0xf);
	else
		val = (val & ~AURORA_PS_MIN) | (saved & AURORA_PS_MIN);
	if (!of_property_read_u32(dev->of_node, "apple,sleep-ps-auto", &ps_auto))
		return val | FIELD_PREP(AURORA_PS_AUTO, ps_auto) |
		       FIELD_PREP(AURORA_PS_TARGET, AURORA_PS_ACTIVE);
	return val | (saved & AURORA_PS_AUTO) | FIELD_PREP(AURORA_PS_TARGET, AURORA_PS_ACTIVE);
}

int aurora_shim_g16_tvm_enable(struct device *dev)
{
	struct device_node *gfx, *tvm;
	void __iomem *reg;
	u32 val;
	int ret = 0;

	if (!dev || !dev->of_node)
		return -EINVAL;
	gfx = aurora_sleep_ps_node(dev);
	if (!gfx)
		return -EINVAL;
	tvm = of_parse_phandle(gfx, "power-domains", 0);
	of_node_put(gfx);
	if (!tvm)
		return 0;
	if (!of_device_is_compatible(tvm, "apple,t8132-gfx-tvm") &&
	    !of_device_is_compatible(tvm, "apple,t8122-gfx-tvm")) {
		of_node_put(tvm);
		return 0;
	}
	reg = of_iomap(tvm, 0);
	of_node_put(tvm);
	if (!reg)
		return -ENOMEM;
	val = readl(reg);
	if (!(val & BIT(0))) {
		writel(val | BIT(0), reg);
		ret = readl_poll_timeout(reg, val, val & BIT(0), 1, 1000);
	}
	iounmap(reg);
	return ret;
}

int aurora_shim_g16_hold_for_snapshot(struct device *dev)
{
	/* Unlike normal probe, a snapshot requires confirmation that GFX is active. */
	return apple_pmgr_ps_set_auto_pm(dev, false);
}

int aurora_shim_sleep_power_lower(struct device *dev, u32 flags)
{
	struct regmap *regmap;
	u32 offset, val, cur;
	int ret;

	ret = aurora_sleep_ps_regmap(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;
	val &= ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS | AURORA_PS_TARGET);
	ret = regmap_write(regmap, offset, val | AURORA_PS_FLAGS);
	if (ret)
		return ret;
	if (flags & AURORA_SLEEP_F_BUSY_TOLERANT_LOWER) {
		ret = regmap_read_poll_timeout(regmap, offset, cur,
					       !FIELD_GET(AURORA_PS_ACTUAL, cur) &&
					       !FIELD_GET(AURORA_PS_TARGET, cur) &&
					       !(cur & AURORA_PS_AUTO_ENABLE),
					       AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
		if (!ret && (cur & AURORA_PS_BUSY)) {
			/* Busy-tolerant domains may reach off (ACTUAL=0) with BUSY latched. */
			regmap_read_poll_timeout(regmap, offset, cur,
						 !(cur & AURORA_PS_BUSY),
						 AURORA_PS_POLL_US, AURORA_PS_BUSY_SETTLE_US);
		}
		return ret;
	}
	return regmap_read_poll_timeout(regmap, offset, cur,
					!FIELD_GET(AURORA_PS_ACTUAL, cur) &&
					!(cur & AURORA_PS_BUSY),
					AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
}

int aurora_shim_sleep_power_raise(struct device *dev, u32 saved, u32 flags)
{
	struct regmap *regmap;
	u32 offset, val, cur;
	int ret;

	ret = aurora_sleep_ps_regmap(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;
	ret = regmap_write(regmap, offset, aurora_sleep_ps_on(dev, val, saved));
	if (ret)
		return ret;
	if (flags & AURORA_SLEEP_F_STRICT_RAISE_POLL)
		return regmap_read_poll_timeout(regmap, offset, cur,
						FIELD_GET(AURORA_PS_ACTUAL, cur) ==
						AURORA_PS_ACTIVE &&
						!(cur & (AURORA_PS_BUSY | AURORA_PS_AUTO_ENABLE)),
						AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
	return regmap_read_poll_timeout(regmap, offset, cur,
					FIELD_GET(AURORA_PS_ACTUAL, cur) == AURORA_PS_ACTIVE,
					AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
}

int aurora_shim_sleep_power_auto_on(struct device *dev, u32 saved)
{
	struct regmap *regmap;
	u32 offset, val;
	int ret;

	ret = aurora_sleep_ps_regmap(dev, &regmap, &offset);
	if (ret)
		return ret;
	ret = regmap_read(regmap, offset, &val);
	if (ret)
		return ret;
	return regmap_write(regmap, offset,
			    aurora_sleep_ps_on(dev, val, saved) |
			    (saved & AURORA_PS_AUTO_ENABLE));
}

int aurora_shim_rtkit_sleep_return(struct apple_rtkit *rtk, void __iomem *cpu)
{
	/*
	 * Only reached with the wake proven by the resume counter. pm_resume_via_firmware() may
	 * be clear by now: a failed sleep after a dark wake resets it.
	 */
	return apple_rtkit_slept_return(rtk, cpu);
}

int aurora_shim_rtkit_prepare_restart(struct apple_rtkit *rtk, void __iomem *cpu)
{
	int ret;

	if (!rtk || !cpu)
		return -EINVAL;
	ret = apple_rtkit_warm_restart(rtk);
	apple_rtkit_resume_rx(rtk);
	if (ret)
		return ret;
	ret = apple_rtkit_mbox_restore(rtk);
	if (ret)
		return ret;
	writel(readl(cpu) | AURORA_ASC_CPU_RUN, cpu);
	/* Order ASC RUN release before RTKit boot handshake. */
	mb();
	return apple_rtkit_boot(rtk);
}

int aurora_shim_sleep_pmp_restore(struct device *dev, bool required)
{
	struct device_node *req = NULL;
	int ret;

	if (!dev || !dev->of_node)
		return required ? -ENODEV : 0;
	ret = aurora_sleep_resolve_domains(dev->of_node, NULL, &req);
	if (ret || !req)
		return required ? -ENODEV : 0;
	ret = apple_pmp_report_entry_request(req, true);
	of_node_put(req);
	return ret;
}

u64 aurora_shim_readq(const void __iomem *ptr)
{
	return readq(ptr);
}

void aurora_shim_writeq(u64 val, void __iomem *ptr)
{
	writeq(val, ptr);
}

static bool aurora_sleep_is_pmgr_pwrstate(const struct device_node *np)
{
	return of_device_is_compatible(np, "apple,pmgr-pwrstate") ||
	       of_device_is_compatible(np, "apple,t8103-pmgr-pwrstate");
}

static bool aurora_sleep_topology_supported(bool classic, bool dual, int domains, int mailboxes)
{
	if (classic && dual)
		return false;
	return domains == 1 && mailboxes == (dual ? 2 : 1);
}

static bool aurora_sleep_g16_resources(struct device_node *gpu, struct device_node *ps)
{
	struct device_node *tvm __free(device_node) = of_parse_phandle(ps, "power-domains", 0);
	struct resource res;
	int idx;

	idx = of_property_match_string(gpu, "reg-names", "asc");
	if (idx < 0 || of_address_to_resource(gpu, idx, &res) ||
	    resource_size(&res) < AURORA_ASC_CPU_CONTROL + 8)
		return false;

	/*
	 * GFX may have no outer gate, or regular PMGR parents (e.g. T6030
	 * ps_gpx/ps_afr). If a TVM gate is present, it must be restorable.
	 */
	if (!tvm)
		return !of_property_present(ps, "power-domains");
	if (aurora_sleep_is_pmgr_pwrstate(tvm))
		return true;
	return of_device_is_available(tvm) &&
	       (of_device_is_compatible(tvm, "apple,t8132-gfx-tvm") ||
		of_device_is_compatible(tvm, "apple,t8122-gfx-tvm")) &&
	       !of_address_to_resource(tvm, 0, &res) && resource_size(&res) >= sizeof(u32);
}

static bool aurora_sleep_g17_resources(struct device_node *ps, struct device_node *req,
				       u32 flags, const struct aurora_sleep_peer *peers)
{
	struct device_node *power __free(device_node) = NULL;
	u32 id;

	if (req) {
		if (!IS_REACHABLE(CONFIG_APPLE_PMP_REPORT) || !of_device_is_available(req) ||
		    !req->parent || !of_device_is_available(req->parent) ||
		    of_property_read_u32(req, "reg", &id))
			return false;
		power = of_parse_phandle(req, "power-domains", 0);
		if (power != ps)
			return false;
	} else if (flags & AURORA_SLEEP_F_FABRIC_BRIDGE) {
		return false;
	}

	if (!peers[0].mbox || !apple_mbox_ascwrap_v6_cpu_control(peers[0].mbox))
		return false;
	if (flags & AURORA_SLEEP_F_DUAL_ASC)
		return peers[1].rtk && peers[0].rtk != peers[1].rtk &&
		       peers[1].mbox && peers[0].mbox != peers[1].mbox &&
		       apple_mbox_ascwrap_v6_cpu_control(peers[1].mbox);
	return !peers[1].rtk && !peers[1].mbox;
}

bool aurora_shim_stage_a_supported(struct device *dev, u32 flags,
				   const struct aurora_sleep_peer *peers)
{
	struct device_node *ps __free(device_node) = NULL;
	struct device_node *req __free(device_node) = NULL;
	bool classic = flags & AURORA_SLEEP_F_CLASSIC;
	bool dual = flags & AURORA_SLEEP_F_DUAL_ASC;
	struct device_node *gpu;
	struct resource res;
	u32 offset;
	int domains, mailboxes;

	if (!IS_ENABLED(CONFIG_APPLE_SOC_SLEEP) || !dev || !dev->of_node ||
	    !dev->pm_domain || !peers[0].rtk || !apple_sleep_resume_count_available())
		return false;

	gpu = dev->of_node;
	domains = of_count_phandle_with_args(gpu, "power-domains", "#power-domain-cells");
	mailboxes = of_count_phandle_with_args(gpu, "mboxes", "#mbox-cells");
	if (!aurora_sleep_topology_supported(classic, dual, domains, mailboxes))
		return false;

	/* The atomic stop maps the PMGR word directly. Wake uses its syscon. */
	if (aurora_sleep_resolve_domains(gpu, &ps, &req))
		return false;
	if (!ps || !of_device_is_available(ps) ||
	    !aurora_sleep_is_pmgr_pwrstate(ps) ||
	    of_property_read_u32(ps, "reg", &offset) || !IS_ALIGNED(offset, sizeof(u32)) ||
	    !ps->parent || of_address_to_resource(ps->parent, 0, &res) ||
	    (u64)offset + sizeof(u32) > resource_size(&res) ||
	    IS_ERR(syscon_node_to_regmap(ps->parent)))
		return false;

	if (classic)
		return !peers[0].mbox && !peers[1].rtk && aurora_sleep_g16_resources(gpu, ps);
	return aurora_sleep_g17_resources(ps, req, flags, peers);
}

struct aurora_sleep_commit {
	struct device *dev;
	u32 flags;
	struct aurora_sleep_peer peer[2];
	void __iomem *cpu[2];
	void __iomem *ps;
	void __iomem *bridge;
	void __iomem *gating;
	struct device_node *request;
	unsigned int count;
	bool ran;
	int idle_ret[2];
	unsigned int idle_us[2];
	u32 status[2];
	u32 saved;
	u32 lowered;
	int request_ret;
	int lower_ret;
	bool lower_busy_latched;
	bool auto_disabled;
};

static void aurora_sleep_commit_free(struct aurora_sleep_commit *c)
{
	if (c->auto_disabled && !c->ran && c->ps) {
		u32 val = readl(c->ps);

		if (val != U32_MAX)
			writel(aurora_sleep_ps_on(c->dev, val, c->saved) |
			       (c->saved & AURORA_PS_AUTO_ENABLE), c->ps);
	}
	if (c->request) {
		apple_pmp_report_entry_commit_owned(c->request, false);
		of_node_put(c->request);
	}
	/* G17P borrows both CPU mappings from the mailbox providers. */
	if (!c->peer[0].mbox && c->cpu[0])
		iounmap(c->cpu[0]);
	if (c->ps)
		iounmap(c->ps);
	kfree(c);
}

#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
static void __iomem *aurora_sleep_map_res(struct device_node *np, const char *name,
					u64 offset, size_t len)
{
	struct resource res;
	int idx = name ? of_property_match_string(np, "reg-names", name) : 0;

	if (idx < 0)
		return NULL;
	if (of_address_to_resource(np, idx, &res))
		return NULL;
	if (offset + len > resource_size(&res))
		return NULL;
	if (res.flags & IORESOURCE_MEM_NONPOSTED)
		return ioremap_np(res.start + offset, len);
	return ioremap(res.start + offset, len);
}

static int aurora_sleep_commit_error(const struct aurora_sleep_commit *c)
{
	return c->idle_ret[0] ?: c->idle_ret[1] ?: c->request_ret ?: c->lower_ret;
}

static bool aurora_sleep_mmio_valid(u32 val)
{
	return val != U32_MAX;
}

static bool aurora_sleep_ps_lowered(u32 val, bool allow_busy)
{
	if (!aurora_sleep_mmio_valid(val))
		return false;
	if (FIELD_GET(AURORA_PS_ACTUAL, val) || FIELD_GET(AURORA_PS_TARGET, val) ||
	    (val & AURORA_PS_AUTO_ENABLE))
		return false;
	return allow_busy || !(val & AURORA_PS_BUSY);
}

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
static void aurora_sleep_commit_error_test(struct kunit *test)
{
	struct aurora_sleep_commit c = {};

	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), 0);
	c.lower_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), -ETIMEDOUT);
	c.request_ret = -ENODEV;
	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), -ENODEV);
	c.idle_ret[1] = -EIO;
	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), -EIO);
	c.idle_ret[0] = -EBUSY;
	KUNIT_EXPECT_EQ(test, aurora_sleep_commit_error(&c), -EBUSY);
}

static void aurora_sleep_topology_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, aurora_sleep_topology_supported(true, false, 1, 1));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_topology_supported(false, false, 1, 1));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(false, false, 1, 2));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_topology_supported(false, true, 1, 2));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(true, true, 1, 2));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(true, false, 1, 2));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(false, true, 1, 1));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(true, false, -EINVAL, 1));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(true, false, 0, 1));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(false, true, 2, 2));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_topology_supported(false, true, 1, -ENOENT));
}

static void aurora_sleep_readback_guard_test(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, aurora_sleep_mmio_valid(U32_MAX));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_mmio_valid(0));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_mmio_valid(AURORA_ASC_CPU_RUN));

	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(U32_MAX, true));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(U32_MAX, false));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(AURORA_PS_AUTO_ENABLE, true));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(AURORA_PS_ACTUAL, true));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(AURORA_PS_TARGET, true));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_ps_lowered(AURORA_PS_BUSY, true));
	KUNIT_EXPECT_FALSE(test, aurora_sleep_ps_lowered(AURORA_PS_BUSY, false));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_ps_lowered(0x0f002100, true));
	KUNIT_EXPECT_TRUE(test, aurora_sleep_ps_lowered(0x0f002100, false));
}

static void aurora_pm_probe_live_test(struct kunit *test)
{
	/* Active domain (target=0xf, actual=0xf) and auto-idled domain (target=0xf, auto=1). */
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_live(0x000000ff));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_unexpected_off(0x000000ff));
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_live(AURORA_PS_AUTO_ENABLE | 0x0004004f));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_unexpected_off(AURORA_PS_AUTO_ENABLE | 0x0004004f));

	/* Cleanly lowered domain (all four state fields zero) may be raised by probe. */
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(0));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_unexpected_off(0));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(0x00040000));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_unexpected_off(0x00040000));

	/* Unexpected non-live states (busy, target!=0xf with auto, or actual!=0xf without auto). */
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(AURORA_PS_BUSY | 0xff));
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_unexpected_off(AURORA_PS_BUSY | 0xff));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(0x0000004f));
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_unexpected_off(0x0000004f));
	KUNIT_EXPECT_FALSE(test, aurora_pm_ps_live(AURORA_PS_AUTO_ENABLE | 0x44));
	KUNIT_EXPECT_TRUE(test, aurora_pm_ps_unexpected_off(AURORA_PS_AUTO_ENABLE | 0x44));
}

static struct kunit_case aurora_sleep_cases[] = {
	KUNIT_CASE(aurora_sleep_topology_test),
	KUNIT_CASE(aurora_sleep_commit_error_test),
	KUNIT_CASE(aurora_sleep_readback_guard_test),
	KUNIT_CASE(aurora_pm_probe_live_test),
	{}
};

static struct kunit_suite aurora_sleep_suite = {
	.name = "aurora_sleep",
	.test_cases = aurora_sleep_cases,
};

kunit_test_suite(aurora_sleep_suite);
#endif

static void aurora_sleep_stop_peer(struct aurora_sleep_commit *c, unsigned int i)
{
	u32 val, ctrl;

	c->status[i] = readl(c->cpu[i] + AURORA_ASC_CPU_STATUS);
	apple_rtkit_mailbox_recv_off(c->peer[i].rtk);
	if (c->peer[i].mbox) {
		apple_mbox_ascwrap_v6_stop_cpu_atomic(c->peer[i].mbox);
	} else {
		ctrl = readl(c->cpu[i]);
		if (!aurora_sleep_mmio_valid(c->status[i]) ||
		    !aurora_sleep_mmio_valid(ctrl)) {
			if (!c->idle_ret[i])
				c->idle_ret[i] = -EIO;
			return;
		}
		writel(ctrl & ~AURORA_ASC_CPU_RUN, c->cpu[i]);
	}
	ctrl = readl(c->cpu[i]);
	if ((!aurora_sleep_mmio_valid(ctrl) || (ctrl & AURORA_ASC_CPU_RUN)) &&
	    !c->idle_ret[i])
		c->idle_ret[i] = -EIO;
	if (!i && c->gating) {
		val = readl(c->gating);
		if (!aurora_sleep_mmio_valid(val)) {
			if (!c->idle_ret[i])
				c->idle_ret[i] = -EIO;
		} else {
			writel(val | BIT(2), c->gating);
		}
	}
}

static int aurora_sleep_commit_stop(void *data)
{
	struct aurora_sleep_commit *c = data;
	bool raise = c->flags & AURORA_SLEEP_F_COMMIT_RAISES;
	u32 val, auto_en = 0;
	unsigned int i;

	c->ran = true;
	/* The GPU is already idle-off. Leave the power domain to platform sleep. */
	if (c->flags & AURORA_SLEEP_F_IDLE_OFF) {
		c->idle_ret[0] = apple_rtkit_sleep_idle_polled(c->peer[0].rtk, c->cpu[0],
							       &c->idle_us[0]);
		if (!c->idle_ret[0])
			aurora_sleep_stop_peer(c, 0);
		return aurora_sleep_commit_error(c);
	}
	if (raise) {
		val = readl(c->ps);
		c->saved = val;
		if (!aurora_sleep_mmio_valid(val)) {
			c->lower_ret = -EIO;
			return aurora_sleep_commit_error(c);
		}
		auto_en = val & AURORA_PS_AUTO_ENABLE;
		if (FIELD_GET(AURORA_PS_ACTUAL, val) != AURORA_PS_ACTIVE &&
		    FIELD_GET(AURORA_PS_TARGET, val) &&
		    (FIELD_GET(AURORA_PS_ACTUAL, val) || auto_en)) {
			u32 on = (val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_AUTO |
					  AURORA_PS_BUSY | AURORA_PS_FLAGS |
					  AURORA_PS_ACTUAL | AURORA_PS_TARGET)) |
				 FIELD_PREP(AURORA_PS_AUTO, AURORA_PS_ACTIVE) |
				 FIELD_PREP(AURORA_PS_TARGET, AURORA_PS_ACTIVE);

			writel(on, c->ps);
			readl_poll_timeout_atomic(c->ps, val,
						  !aurora_sleep_mmio_valid(val) ||
						  FIELD_GET(AURORA_PS_ACTUAL, val) ==
						  AURORA_PS_ACTIVE,
						  10, AURORA_PS_TIMEOUT_US);
			c->saved = val;
			if (!aurora_sleep_mmio_valid(val)) {
				c->lower_ret = -EIO;
				return aurora_sleep_commit_error(c);
			}
		}
		if (FIELD_GET(AURORA_PS_ACTUAL, val) != AURORA_PS_ACTIVE) {
			c->idle_ret[0] = -ENODEV;
			c->idle_ret[1] = -ENODEV;
		} else {
			for (i = 0; i < c->count; i++) {
				c->idle_ret[i] =
					apple_rtkit_sleep_idle_polled(c->peer[i].rtk,
								      c->cpu[i],
								      &c->idle_us[i]);
				aurora_sleep_stop_peer(c, i);
			}
			val = readl(c->ps);
			if (!aurora_sleep_mmio_valid(val)) {
				c->lower_ret = -EIO;
				return aurora_sleep_commit_error(c);
			}
		}
		c->saved = (val & ~AURORA_PS_AUTO_ENABLE) | auto_en;
	} else {
		for (i = 0; i < c->count; i++)
			c->idle_ret[i] =
				apple_rtkit_sleep_idle_polled(c->peer[i].rtk,
							      c->cpu[i],
							      &c->idle_us[i]);
		for (i = 0; i < c->count; i++)
			aurora_sleep_stop_peer(c, i);
	}
	if (c->request)
		c->request_ret = apple_pmp_report_entry_withdraw_polled(c->request);

	if (raise) {
		val = c->saved;
	} else {
		val = readl(c->ps);
		if (!c->auto_disabled)
			c->saved = val;
	}
	if (!aurora_sleep_mmio_valid(val)) {
		c->lower_ret = -EIO;
		return aurora_sleep_commit_error(c);
	}
	writel(val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS), c->ps);
	if (c->bridge) {
		u32 b0 = readl(c->bridge);
		u32 b1 = readl(c->bridge + 4);

		if (!aurora_sleep_mmio_valid(b0) || !aurora_sleep_mmio_valid(b1)) {
			c->lower_ret = -EIO;
			return aurora_sleep_commit_error(c);
		}
		writel(b0 & ~BIT(0), c->bridge);
		writel(b1 & ~BIT(0), c->bridge + 4);
	}
	val = readl(c->ps);
	if (!aurora_sleep_mmio_valid(val)) {
		c->lower_ret = -EIO;
		return aurora_sleep_commit_error(c);
	}
	writel((val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY |
			AURORA_PS_FLAGS | AURORA_PS_TARGET)) |
	       AURORA_PS_FLAGS, c->ps);
	if (c->flags & AURORA_SLEEP_F_BUSY_TOLERANT_LOWER) {
		c->lower_ret = readl_poll_timeout_atomic(c->ps, c->lowered,
							 aurora_sleep_ps_lowered(c->lowered, true),
							 10, AURORA_PS_TIMEOUT_US);
		if (!c->lower_ret && (c->lowered & AURORA_PS_BUSY)) {
			/* Busy-tolerant domains may reach off (ACTUAL=0) with BUSY latched. */
			if (readl_poll_timeout_atomic(c->ps, c->lowered,
						      aurora_sleep_ps_lowered(c->lowered, false),
						      10, AURORA_PS_BUSY_SETTLE_US))
				c->lower_busy_latched = true;
		}
	} else {
		c->lower_ret = readl_poll_timeout_atomic(c->ps, c->lowered,
							 aurora_sleep_ps_lowered(c->lowered, false),
							 10, AURORA_PS_TIMEOUT_US);
	}
	return aurora_sleep_commit_error(c);
}
#endif

void *aurora_shim_sleep_commit_prepare(struct device *dev, u32 flags,
				       const struct aurora_sleep_peer *peers,
				       void __iomem *bridge, void __iomem *gating)
{
#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
	struct aurora_sleep_commit *c;
	struct device_node *ps = NULL, *req = NULL;
	unsigned int i;
	u32 offset;
	int ret = -ENODEV;

	if (!apple_sleep_commit_stops_coprocs() ||
	    !aurora_shim_stage_a_supported(dev, flags, peers))
		return ERR_PTR(-EOPNOTSUPP);
	c = kzalloc_obj(*c);
	if (!c)
		return ERR_PTR(-ENOMEM);
	c->dev = dev;
	c->flags = flags;
	memcpy(c->peer, peers, sizeof(c->peer));
	if (aurora_sleep_resolve_domains(dev->of_node, &ps, &req))
		goto err;
	if (!of_property_read_u32(ps, "reg", &offset) && ps->parent)
		c->ps = aurora_sleep_map_res(ps->parent, NULL, offset, 4);
	of_node_put(ps);
	if (!c->ps)
		goto err;
	if (!(flags & AURORA_SLEEP_F_CLASSIC)) {
		c->count = (flags & AURORA_SLEEP_F_DUAL_ASC) ? 2 : 1;
		if (flags & AURORA_SLEEP_F_FABRIC_BRIDGE) {
			if (!bridge || !gating || !req)
				goto err;
			c->bridge = bridge;
			c->gating = gating;
		}
		if (c->count > 1 && !peers[1].rtk)
			goto err;
		for (i = 0; i < c->count; i++) {
			c->cpu[i] = apple_mbox_ascwrap_v6_cpu_control(peers[i].mbox);
			if (!c->cpu[i])
				goto err;
		}
		if (flags & AURORA_SLEEP_F_PREPARE_DISABLE_AUTO) {
			u32 val = readl(c->ps), cur;

			if (!aurora_sleep_mmio_valid(val)) {
				ret = -EIO;
				goto err;
			}
			c->saved = val;
			if ((val & AURORA_PS_AUTO_ENABLE) ||
			    FIELD_GET(AURORA_PS_ACTUAL, val) != AURORA_PS_ACTIVE) {
				writel(aurora_sleep_ps_on(dev, val, val), c->ps);
				ret = readl_poll_timeout(c->ps, cur,
							 !aurora_sleep_mmio_valid(cur) ||
							 (FIELD_GET(AURORA_PS_ACTUAL, cur) ==
							  AURORA_PS_ACTIVE &&
							  !(cur & AURORA_PS_BUSY)),
							 AURORA_PS_POLL_US,
							 AURORA_PS_TIMEOUT_US);
				if (ret || !aurora_sleep_mmio_valid(cur)) {
					if (aurora_sleep_mmio_valid(cur) &&
					    (val & AURORA_PS_AUTO_ENABLE))
						writel(aurora_sleep_ps_on(dev, cur, val) |
						       AURORA_PS_AUTO_ENABLE, c->ps);
					ret = ret ?: -EIO;
					goto err;
				}
				c->auto_disabled = true;
			}
		}
		if (req) {
			ret = apple_pmp_report_entry_commit_owned(req, true);
			if (ret)
				goto err;
			c->request = req;
			req = NULL;
		}
	} else {
		of_node_put(req);
		req = NULL;
		c->count = 1;
		c->cpu[0] = aurora_sleep_map_res(dev->of_node, "asc", AURORA_ASC_CPU_CONTROL, 8);
		if (!c->cpu[0])
			goto err;
	}
	ret = apple_sleep_coproc_register_first(dev, aurora_sleep_commit_stop, c);
	if (ret)
		goto err;
	apple_sleep_coproc_set_ready(dev, true);
	return c;
err:
	of_node_put(req);
	aurora_sleep_commit_free(c);
	return ERR_PTR(ret);
#else
	return ERR_PTR(-EOPNOTSUPP);
#endif
}

void *aurora_shim_sleep_stop_now(struct device *dev, u32 flags,
				 const struct aurora_sleep_peer *peers)
{
#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
	struct aurora_sleep_commit *c;
	struct device_node *np;
	unsigned int i;
	u32 offset, val, mbox = 0;

	if (!aurora_shim_stage_a_supported(dev, flags, peers))
		return ERR_PTR(-EOPNOTSUPP);
	c = kzalloc_obj(*c);
	if (!c)
		return ERR_PTR(-ENOMEM);
	c->dev = dev;
	memcpy(c->peer, peers, sizeof(c->peer));
	c->count = 1;
	c->ran = true;

	np = aurora_sleep_ps_node(dev);
	if (np && !of_property_read_u32(np, "reg", &offset) && np->parent)
		c->ps = aurora_sleep_map_res(np->parent, NULL, offset, 4);
	of_node_put(np);
	if (!c->ps) {
		aurora_sleep_commit_free(c);
		return ERR_PTR(-ENODEV);
	}
	c->cpu[0] = aurora_sleep_map_res(dev->of_node, "asc", AURORA_ASC_CPU_CONTROL, 8);
	if (!c->cpu[0]) {
		aurora_sleep_commit_free(c);
		return ERR_PTR(-ENODEV);
	}

	c->saved = readl(c->ps);
	c->idle_ret[0] = apple_rtkit_sleep_idle_polled(c->peer[0].rtk, NULL, &c->idle_us[0]);

	apple_rtkit_mailbox_recv_off(c->peer[0].rtk);
	for (i = 0; i < 1000; i++) {
		mbox = apple_rtkit_mailbox_status(c->peer[0].rtk);
		if (mbox & BIT(1))
			break;
		usleep_range(10, 20);
	}
	apple_rtkit_hold_rx(c->peer[0].rtk);

	c->status[0] = readl(c->cpu[0]);
	writel(0, c->cpu[0]);
	readl(c->cpu[0]);
	writel(0, c->cpu[0]);

#if IS_REACHABLE(CONFIG_APPLE_PMP_REPORT)
	np = of_parse_phandle(dev->of_node, "apple,pmp-report-entry", 0);
	if (np) {
		c->request_ret = apple_pmp_report_entry_request(np, false);
		of_node_put(np);
	}
#endif

	val = readl(c->ps);
	writel(val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS), c->ps);
	val = readl(c->ps);
	writel((val & ~(AURORA_PS_AUTO_ENABLE | AURORA_PS_BUSY | AURORA_PS_FLAGS |
			AURORA_PS_TARGET)) | AURORA_PS_FLAGS, c->ps);
	c->lower_ret = readl_poll_timeout(c->ps, c->lowered,
					  !FIELD_GET(AURORA_PS_ACTUAL, c->lowered) &&
					  !(c->lowered & AURORA_PS_BUSY),
					  AURORA_PS_POLL_US, AURORA_PS_TIMEOUT_US);
	dev_info(dev,
		 "Stage C prepare stop: idle=%d in %u us mbox=%#x ctl=%#x pmp=%d ps=%#x->%#x (%d)\n",
		 c->idle_ret[0], c->idle_us[0], mbox, c->status[0],
		 c->request_ret, c->saved, c->lowered, c->lower_ret);
	return c;
#else
	return ERR_PTR(-EOPNOTSUPP);
#endif
}

bool aurora_shim_sleep_commit_finish(void *ptr, u32 *saved, bool *ok_out)
{
	struct aurora_sleep_commit *c = ptr;
	bool stopped = false;

	*ok_out = false;
	if (!c)
		return false;
#if IS_REACHABLE(CONFIG_APPLE_SOC_SLEEP)
	stopped = apple_sleep_coproc_stopped(c->dev) || c->ran;
	if (c->ran && (c->flags & AURORA_SLEEP_F_IDLE_OFF))
		c->lower_ret = apple_sleep_coproc_wake_error(c->dev);
	apple_sleep_coproc_unregister(c->dev);
	if (c->ran) {
		*saved = c->saved;
		*ok_out = !aurora_sleep_commit_error(c);
		if (!*ok_out)
			dev_warn(c->dev,
				 "Stage A stop: idle=%d/%d PMP=%d lower=%d status=%#x/%#x ps=%#x->%#x\n",
				 c->idle_ret[0], c->idle_ret[1], c->request_ret, c->lower_ret,
				 c->status[0], c->status[1], c->saved, c->lowered);
		else
			dev_info(c->dev, "Stage A stopped: idle_us=%u/%u ps=%#x->%#x%s\n",
				 c->idle_us[0], c->idle_us[1], c->saved, c->lowered,
				 c->lower_busy_latched ? " (busy_latched)" : "");
	}
#endif
	aurora_sleep_commit_free(c);
	return stopped;
}

struct aurora_stage_a_sysfs {
	struct device_attribute attr;
	void *ctx;
	aurora_stage_a_show_fn show;
	aurora_stage_a_store_fn store;
};

static ssize_t aurora_stage_a_attr_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct aurora_stage_a_sysfs *s =
		container_of(attr, struct aurora_stage_a_sysfs, attr);

	return s->show(s->ctx, buf, PAGE_SIZE);
}

static ssize_t aurora_stage_a_attr_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct aurora_stage_a_sysfs *s =
		container_of(attr, struct aurora_stage_a_sysfs, attr);
	int ret = s->store(s->ctx, buf, count);

	return ret < 0 ? ret : count;
}

static void aurora_stage_a_sysfs_remove(struct device *dev, void *data)
{
	struct aurora_stage_a_sysfs *s = data;

	device_remove_file(dev, &s->attr);
}

void aurora_shim_stage_a_sysfs_unregister(struct device *dev)
{
	/* Optional sysfs files borrow firmware-owned state. Drain readers before shutdown. */
	while (!devres_release(dev, aurora_stage_a_sysfs_remove, NULL, NULL))
		;
}

int aurora_shim_classic_vertex_clustering(void);

static int classic_vertex_clustering = -1;

static int classic_vertex_clustering_set(const char *val,
					 const struct kernel_param *kp)
{
	int v;
	int ret = kstrtoint(val, 0, &v);

	if (ret)
		return ret;
	if (v < -1 || v > 3)
		return -EINVAL;
	WRITE_ONCE(classic_vertex_clustering, v);
	return 0;
}

static const struct kernel_param_ops classic_vertex_clustering_ops = {
	.set = classic_vertex_clustering_set,
	.get = param_get_int,
};

module_param_cb(classic_vertex_clustering, &classic_vertex_clustering_ops,
		&classic_vertex_clustering, 0644);
MODULE_PARM_DESC(classic_vertex_clustering,
		 "Classic G15S/G15C multi-cluster vertex tiling (-1=per-GPU default, 0=off, 1=32x32 1x, 2=all 1x utiles [experimental], 3=all single-layer [experimental])");

int aurora_shim_classic_vertex_clustering(void)
{
	return READ_ONCE(classic_vertex_clustering);
}

static unsigned int uat_cont_pte;
module_param(uat_cont_pte, uint, 0644);
MODULE_PARM_DESC(uat_cont_pte,
		 "Enable 2 MiB ARM64 contiguous L3 PTE (PTE_CONT) user UAT mappings (0=off, 1=on)");

static unsigned int uat_huge_shmem;
module_param(uat_huge_shmem, uint, 0444);
MODULE_PARM_DESC(uat_huge_shmem,
		 "Enable huge=within_size shmem tmpfs mount for GEM BOs at probe (0=off, 1=on; also enabled when uat_cont_pte=1 at probe)");

static atomic64_t uat_stats[6];

static int uat_stat_get(char *buf, const struct kernel_param *kp)
{
	size_t idx = (size_t)(uintptr_t)kp->arg;

	return sysfs_emit(buf, "%lld\n", (long long)atomic64_read(&uat_stats[idx]));
}

static const struct kernel_param_ops uat_stat_ops = {
	.get = uat_stat_get,
};

#define UAT_STAT_PARAM(name, idx, desc)				\
	module_param_cb(name, &uat_stat_ops, (void *)(uintptr_t)(idx), 0444); \
	MODULE_PARM_DESC(name, desc)

UAT_STAT_PARAM(uat_cont_blocks, 0, "Live 2 MiB PTE_CONT groups mapped");
UAT_STAT_PARAM(uat_cont_splits, 1, "Total 2 MiB PTE_CONT BBM splits");
UAT_STAT_PARAM(uat_bbm_tlbi, 2, "Total BBM ASID TLBIs issued for large mappings");
UAT_STAT_PARAM(uat_large_miss_align, 3, "Large user writes skipped for VA misalignment");
UAT_STAT_PARAM(uat_large_miss_pa_align, 4, "Aligned VA groups skipped for PA misalignment");
UAT_STAT_PARAM(uat_large_miss_contig, 5, "Aligned VA+PA groups skipped for non-contiguity");

bool aurora_shim_uat_cont_enabled(void);
bool aurora_shim_uat_cont_enabled(void)
{
	return READ_ONCE(uat_cont_pte) != 0;
}

void aurora_shim_uat_stat_add(u32 id, s64 delta);
void aurora_shim_uat_stat_add(u32 id, s64 delta)
{
	if (id < ARRAY_SIZE(uat_stats))
		atomic64_add(delta, &uat_stats[id]);
}

#ifdef CONFIG_KUNIT
s64 aurora_shim_uat_stat_get(u32 id);
s64 aurora_shim_uat_stat_get(u32 id)
{
	if (id < ARRAY_SIZE(uat_stats))
		return atomic64_read(&uat_stats[id]);
	return 0;
}
#endif

/*
 * Must be called single-threaded during device probe before drm_dev_register().
 * Creates a huge=within_size shmem tmpfs mount only when opted in via either
 * uat_huge_shmem=1 or uat_cont_pte=1 at probe time.
 */
void aurora_shim_huge_mnt_create(struct drm_device *ddev);
void aurora_shim_huge_mnt_create(struct drm_device *ddev)
{
	struct vfsmount *mnt;
	int ret;

	if (!ddev || (!READ_ONCE(uat_huge_shmem) && !READ_ONCE(uat_cont_pte)))
		return;
	if (drm_gem_get_huge_mnt(ddev))
		return;
	ret = drm_gem_huge_mnt_create(ddev, "within_size");
	mnt = drm_gem_get_huge_mnt(ddev);
	if (ret || IS_ERR(mnt)) {
		if (IS_ERR(mnt))
			ret = PTR_ERR(mnt);
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
		ddev->huge_mnt = NULL;
#endif
		mnt = NULL;
	}
	if (ret)
		dev_warn(ddev->dev,
			 "drm_aurora: huge shmem mount failed (%d)\n", ret);
	else if (mnt) {
		drm_gem_huge_mnt_set_compact_order(ddev, get_order(SZ_2M));
		dev_info(ddev->dev,
			 "drm_aurora: huge shmem mount active (within_size, compact_order=%u)\n",
			 drm_gem_get_huge_compact_order(ddev));
	}
}

static int aurora_sysfs_register(struct device *dev, const char *name,
				 void *ctx, aurora_stage_a_show_fn show,
				 aurora_stage_a_store_fn store)
{
	struct aurora_stage_a_sysfs *s;
	int ret;

	if (!dev || !name || !ctx || !show)
		return -EINVAL;
	s = devres_alloc(aurora_stage_a_sysfs_remove, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->ctx = ctx;
	s->show = show;
	s->store = store;
	sysfs_attr_init(&s->attr.attr);
	s->attr.attr.name = name;
	s->attr.attr.mode = store ? 0600 : 0444;
	s->attr.show = aurora_stage_a_attr_show;
	s->attr.store = store ? aurora_stage_a_attr_store : NULL;
	ret = device_create_file(dev, &s->attr);
	if (ret) {
		devres_free(s);
		return ret;
	}
	devres_add(dev, s);
	return 0;
}

int aurora_shim_stage_a_sysfs_register(struct device *dev, void *ctx,
				       aurora_stage_a_show_fn show,
				       aurora_stage_a_store_fn store)
{
	return store ? aurora_sysfs_register(dev, "stage_a_restart", ctx, show,
					     store) : -EINVAL;
}

int aurora_shim_memory_sysfs_register(struct device *dev, void *ctx,
				      aurora_stage_a_show_fn show)
{
	return aurora_sysfs_register(dev, "gpu_memory", ctx, show, NULL);
}

int aurora_shim_stats_sysfs_register(struct device *dev, void *ctx,
				     aurora_stage_a_show_fn show)
{
	return aurora_sysfs_register(dev, "agx_stats", ctx, show, NULL);
}

bool aurora_shim_dma_resv_trylock(struct dma_resv *resv)
{
	return dma_resv_trylock(resv);
}
