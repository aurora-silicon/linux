// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(n) (1U << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define USEC_PER_SEC 1000000U

#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))

#define XE_BO_FLAG_SYSTEM BIT(0)
#define XE_BO_FLAG_VRAM0 BIT(1)
#define XE_BO_FLAG_GGTT BIT(2)
#define XE_BO_FLAG_GGTT_INVALIDATE BIT(3)
#define XE_BO_FLAG_PINNED_NORESTORE BIT(4)
#define XE_BO_FLAG_NEEDS_UC BIT(5)
#define XE_BO_FLAG_VRAM_IF_DGFX(tile) \
	((tile)->xe->info.is_dgfx ? XE_BO_FLAG_VRAM0 : XE_BO_FLAG_SYSTEM)

#define XE_PLATFORM_PVC 1
#define XE_PLATFORM_DG2 2
#define XE_PLATFORM_ALDERLAKE_P 3
#define XE_PVC XE_PLATFORM_PVC
#define XE_ALDERLAKE_P XE_PLATFORM_ALDERLAKE_P
#define PAGE_SIZE 4096U
#define PAGE_ALIGN(x) (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define GUC_LOG_SIZE (64 * 1024)
#define MAX_GOLDEN_LRC_SIZE (64 * 4096)
#define GUC_UM_QUEUE_SIZE 4096
#define GUC_UM_HW_QUEUE_MAX 3
#define UOS_MOVE BIT(4)
#define XE_UC_FIRMWARE_RUNNING 3
#define XE_UC_FIRMWARE_LOAD_FAIL 4
#define unlikely(x) (x)
#define roundup_pow_of_two(x) (x)

#define XE_FW_GT BIT(0)
#define XE_UC_FW_TYPE_GUC 0
#define XE_UC_FW_TYPE_HUC 1
#define XE_UC_FW_TYPE_GSC 2
#define XE_UC_FIRMWARE_AVAILABLE 1
#define XE_UC_FIRMWARE_ERROR 2

#define GU_CNTL 0x101010
#define LMEM_INIT BIT(7)
#define GUC_TLB_INV_CR 0xcee8
#define GUC_TLB_INV_CR_INVALIDATE BIT(0)
#define PVC_GUC_TLB_INV_DESC0 0xcf7c
#define PVC_GUC_TLB_INV_DESC0_VALID BIT(0)
#define PVC_GUC_TLB_INV_DESC1 0xcf80
#define PVC_GUC_TLB_INV_DESC1_INVALIDATE BIT(6)

#define XE_GUC_ACTION_TLB_INVALIDATION 0x7000
#define XE_GUC_TLB_INVAL_GUC 0x3
#define MAKE_INVAL_OP(x) (x)

struct firmware {
	const u8 *data;
	size_t size;
};

struct iosys_map {
	void *vaddr;
	bool is_iomem;
};

struct xe_bo {
	u32 flags;
	size_t size;
	bool is_vram;
	struct iosys_map vmap;
};

struct xe_mmio {
	int dummy;
};

struct xe_tlb_inval {
	void *private;
};

struct xe_uc_fw {
	int type;
	const char *path;
	struct xe_bo *bo;
	size_t size;
	int status;
	struct xe_gt *gt;
};

struct xe_guc_ctb {
	struct xe_bo *bo;
};

struct xe_guc_ct {
	bool enabled;
	struct {
		struct xe_guc_ctb h2g;
		struct xe_guc_ctb g2h;
	} ctbs;
	struct xe_gt *gt;
};

struct xe_guc_log {
	struct xe_bo *bo;
	u32 level;
	struct xe_gt *gt;
};

struct xe_guc_ads {
	struct xe_bo *bo;
	struct xe_bo *um_queue_bo;
	size_t golden_lrc_size;
	size_t capture_size;
	size_t regset_size;
	size_t ads_waklv_size;
	struct xe_gt *gt;
	struct xe_guc *guc;
};

struct xe_guc_pc {
	int dummy;
};

struct xe_guc {
	struct xe_uc_fw fw;
	struct xe_guc_ct ct;
	struct xe_guc_log log;
	struct xe_guc_ads ads;
	struct xe_guc_pc pc;
	struct {
		struct xe_bo *bo;
		u32 size;
	} hwconfig;
	struct {
		bool enabled;
	} submission_state;
	struct xe_gt *gt;
};

struct xe_huc {
	struct xe_uc_fw fw;
};

struct xe_gsc {
	struct xe_uc_fw fw;
};

struct xe_wopcm {
	int dummy;
};

struct xe_uc {
	struct xe_guc guc;
	struct xe_huc huc;
	struct xe_gsc gsc;
	struct xe_wopcm wopcm;
	struct xe_gt *gt;
};

struct work_struct {
	void (*func)(struct work_struct *w);
};

struct xe_gt {
	struct xe_tile *tile;
	struct xe_mmio mmio;
	struct xe_uc uc;
	struct xe_tlb_inval tlb_inval;
	int global_invl_lock;
	struct {
		struct work_struct worker;
	} reset, wedge;
	bool wa_guc_bo_uc;
};

struct xe_tile {
	struct xe_device *xe;
};

struct xe_device {
	struct {
		bool is_dgfx;
		bool is_vf;
		bool is_pf;
		bool has_usm;
		int platform;
		int graphics_ver;
		int graphics_verx100;
	} info;
	struct {
		void *dev;
	} drm;
	struct xe_mmio root_mmio;
	struct xe_gt *root_gt;
	bool uc_enabled;
	bool wedged;
};

#define IS_DGFX(xe) ((xe)->info.is_dgfx)
#define IS_SRIOV_VF(xe) ((xe)->info.is_vf)
#define IS_SRIOV_PF(xe) ((xe)->info.is_pf)
#define GRAPHICS_VER(xe) ((xe)->info.graphics_ver)
#define GRAPHICS_VERx100(xe) ((xe)->info.graphics_verx100)
#define ALLOW_ERROR_INJECTION(fn, type)

static inline struct xe_gt *uc_fw_to_gt(struct xe_uc_fw *fw) { return fw->gt; }
static inline struct xe_device *uc_fw_to_xe(struct xe_uc_fw *fw) { return fw->gt->tile->xe; }
static inline struct xe_gt *guc_to_gt(struct xe_guc *guc) { return guc->gt; }
static inline struct xe_device *guc_to_xe(struct xe_guc *guc) { return guc->gt->tile->xe; }
static inline struct xe_gt *log_to_gt(struct xe_guc_log *log) { return log->gt; }
static inline struct xe_device *log_to_xe(struct xe_guc_log *log) { return log->gt->tile->xe; }
static inline struct xe_gt *ads_to_gt(struct xe_guc_ads *ads) { return ads->gt; }
static inline struct xe_device *ads_to_xe(struct xe_guc_ads *ads) { return ads->gt->tile->xe; }
static inline struct xe_guc *ads_to_guc(struct xe_guc_ads *ads) { return ads->guc; }
static inline struct xe_gt *ct_to_gt(struct xe_guc_ct *ct) { return ct->gt; }
static inline struct xe_device *ct_to_xe(struct xe_guc_ct *ct) { return ct->gt->tile->xe; }
static inline struct xe_gt *uc_to_gt(struct xe_uc *uc) { return uc->gt; }
static inline struct xe_device *uc_to_xe(struct xe_uc *uc) { return uc->gt->tile->xe; }
static inline struct xe_tile *gt_to_tile(struct xe_gt *gt) { return gt->tile; }
static inline struct xe_device *gt_to_xe(struct xe_gt *gt) { return gt->tile->xe; }
static inline struct xe_mmio *xe_root_tile_mmio(struct xe_device *xe) { return &xe->root_mmio; }
static inline struct xe_gt *xe_root_mmio_gt(struct xe_device *xe) { return xe->root_gt; }
static inline u32 xe_guc_bo_wa_flags(struct xe_gt *gt)
{
	return gt->wa_guc_bo_uc ? XE_BO_FLAG_NEEDS_UC : 0;
}

static inline bool xe_bo_is_vram(const struct xe_bo *bo) { return bo->is_vram; }
static inline size_t xe_bo_size(const struct xe_bo *bo) { return bo->size; }
static inline bool xe_device_uc_enabled(struct xe_device *xe) { return xe->uc_enabled; }
static inline bool xe_device_wedged(struct xe_device *xe) { return xe->wedged; }
static inline void *gt_to_fw(struct xe_gt *gt) { return gt; }

#define xe_assert(xe, cond) assert(cond)
#define drm_err(drm, fmt, ...) ((void)0)
#define drm_notice(drm, fmt, ...) ((void)0)
#define xe_gt_err(gt, fmt, ...) ((void)0)
#define xe_gt_WARN_ONCE(gt, cond, fmt, ...) \
	do { \
		(void)(gt); \
		if (cond) \
			record(EV_GT_WARN_ONCE, (u32)(cond), 0); \
	} while (0)

enum event_kind {
	EV_CREATE_FROM_DATA = 1,
	EV_DEVICE_WMB,
	EV_TLB_INVAL_GGTT,
	EV_REINIT_RELEASE,
	EV_MMIO_WRITE,
	EV_MMIO_WAIT,
	EV_MCR_INIT_EARLY,
	EV_MCR_SET_DEFAULTS,
	EV_PAT_INIT,
	EV_WOPCM_INIT,
	EV_GUC_RESET,
	EV_GUC_MIN_LOAD,
	EV_CREATE_PIN_MAP,
	EV_GUC_WRITE_PARAMS,
	EV_GUC_PREPARE_XFER,
	EV_UC_FW_UPLOAD,
	EV_GT_WARN_ONCE,
};

struct event {
	enum event_kind kind;
	u32 a;
	u32 b;
};

static struct event events[64];
static int n_events;

static void record(enum event_kind kind, u32 a, u32 b)
{
	assert(n_events < (int)ARRAY_SIZE(events));
	events[n_events].kind = kind;
	events[n_events].a = a;
	events[n_events].b = b;
	n_events++;
}

static void reset_events(void)
{
	n_events = 0;
}

static u32 g_fw_domains = XE_FW_GT;
static int g_wait_ret;
static int g_guc_reset_ret;
static u32 g_last_bo_flags;
static struct xe_bo g_bo_pool[8];
static int g_bo_idx;
static u8 g_fake_fw_bytes[16] = { 1, 2, 3, 4 };
static struct firmware g_fake_fw = { .data = g_fake_fw_bytes, .size = sizeof(g_fake_fw_bytes) };
static struct { u32 guc_log_level; } xe_modparam = { .guc_log_level = 1 };

struct fw_ref_s {
	u32 domains;
};

#define CLASS(xe_force_wake, var) struct fw_ref_s var = { .domains = g_fw_domains }; (void)
#define xe_force_wake_stub(x, y) ((void)(x), (void)(y))

static int uc_fw_request(struct xe_uc_fw *uc_fw, const struct firmware **fw)
{
	(void)uc_fw;
	*fw = &g_fake_fw;
	return 0;
}

static inline void uc_fw_release(const struct firmware *fw) { (void)fw; }
static inline const char *xe_uc_fw_type_repr(int type) { (void)type; return "GuC"; }
static inline void xe_uc_fw_change_status(struct xe_uc_fw *fw, int st) { fw->status = st; }
static inline void uc_fw_fini(void *drm, void *arg) { (void)drm; (void)arg; }
static inline int drmm_add_action_or_reset(void *drm, void (*fn)(void *, void *), void *arg)
{
	(void)drm; (void)fn; (void)arg;
	return 0;
}
static inline void __xe_bo_unpin_map_no_vm(void *arg) { (void)arg; }
static inline void devm_release_action(void *dev, void (*fn)(void *), void *arg)
{
	(void)dev; (void)fn; (void)arg;
	record(EV_REINIT_RELEASE, 0, 0);
}

static struct xe_bo *xe_managed_bo_create_from_data(struct xe_device *xe,
						    struct xe_tile *tile,
						    const void *data, size_t size,
						    u32 flags)
{
	struct xe_bo *bo = &g_bo_pool[g_bo_idx++ & 7];
	(void)xe; (void)tile; (void)data;
	bo->flags = flags;
	bo->size = size;
	bo->is_vram = !!(flags & XE_BO_FLAG_VRAM0);
	bo->vmap.is_iomem = bo->is_vram;
	bo->vmap.vaddr = g_fake_fw_bytes;
	g_last_bo_flags = flags;
	record(EV_CREATE_FROM_DATA, flags, (u32)size);
	return bo;
}

static struct xe_bo *xe_managed_bo_create_pin_map(struct xe_device *xe,
						  struct xe_tile *tile,
						  size_t size, u32 flags)
{
	struct xe_bo *bo = &g_bo_pool[g_bo_idx++ & 7];
	(void)xe; (void)tile;
	bo->flags = flags;
	bo->size = size;
	bo->is_vram = !!(flags & XE_BO_FLAG_VRAM0);
	bo->vmap.is_iomem = bo->is_vram;
	bo->vmap.vaddr = g_fake_fw_bytes;
	g_last_bo_flags = flags;
	record(EV_CREATE_PIN_MAP, flags, (u32)size);
	return bo;
}

static inline void xe_map_memset(struct xe_device *xe, struct iosys_map *map,
				 size_t offset, int val, size_t len)
{
	(void)xe; (void)map; (void)offset; (void)val; (void)len;
}

static inline size_t calculate_golden_lrc_size(struct xe_guc_ads *ads) { (void)ads; return 4096; }
static inline size_t xe_guc_capture_ads_input_worst_size(struct xe_guc *guc) { (void)guc; return 4096; }
static inline size_t calculate_regset_size(struct xe_gt *gt) { (void)gt; return 4096; }
static inline size_t calculate_waklv_size(struct xe_guc_ads *ads) { (void)ads; return 4096; }
static inline size_t guc_ads_size(struct xe_guc_ads *ads) { (void)ads; return 16384; }
static inline bool xe_guc_using_main_gamctrl_queues(struct xe_guc *guc) { (void)guc; return false; }
static inline bool xe_bo_sg_is_contiguous(struct xe_bo *bo, size_t sz) { (void)bo; (void)sz; return true; }
static inline size_t guc_h2g_size(void) { return 8192; }
static inline size_t guc_g2h_size(void) { return 16384; }
static inline void guc_action_disable_ct(void *arg) { (void)arg; }
static inline int devm_add_action_or_reset(void *dev, void (*fn)(void *), void *arg)
{
	(void)dev; (void)fn; (void)arg;
	return 0;
}
static inline int guc_hwconfig_size(struct xe_guc *guc, u32 *size) { (void)guc; *size = 4096; return 0; }
static inline int guc_hwconfig_copy(struct xe_guc *guc) { (void)guc; return 0; }
static inline void xe_guc_pc_raise_unslice(struct xe_guc_pc *pc) { (void)pc; }
static inline void guc_write_params(struct xe_guc *guc) { (void)guc; record(EV_GUC_WRITE_PARAMS, 0, 0); }
static inline void guc_prepare_xfer(struct xe_guc *guc) { (void)guc; record(EV_GUC_PREPARE_XFER, 0, 0); }
static inline int guc_xfer_rsa(struct xe_guc *guc) { (void)guc; return 0; }
static inline int xe_uc_fw_upload(struct xe_uc_fw *fw, u32 off, u32 dma_flags)
{
	(void)fw; (void)off; (void)dma_flags;
	record(EV_UC_FW_UPLOAD, off, dma_flags);
	return 0;
}
static inline int guc_wait_ucode(struct xe_guc *guc) { (void)guc; return 0; }

static void xe_device_wmb(struct xe_device *xe)
{
	(void)xe;
	record(EV_DEVICE_WMB, 0, 0);
}

static inline int xe_tlb_inval_ggtt(struct xe_tlb_inval *tlb)
{
	(void)tlb;
	record(EV_TLB_INVAL_GGTT, 0, 0);
	return 0;
}

static inline void xe_mmio_write32(struct xe_mmio *mmio, u32 reg, u32 val)
{
	(void)mmio;
	record(EV_MMIO_WRITE, reg, val);
}

static inline int xe_mmio_wait32(struct xe_mmio *mmio, u32 reg, u32 mask, u32 val,
				 u32 timeout, u32 *out, bool atomic)
{
	(void)mmio; (void)timeout; (void)atomic;
	record(EV_MMIO_WAIT, reg, mask);
	if (out)
		*out = g_wait_ret ? 0 : val;
	return g_wait_ret;
}

static int send_tlb_inval(struct xe_guc *guc, const u32 *action, size_t len)
{
	(void)guc; (void)action; (void)len;
	return 0;
}

static bool xe_guc_ct_enabled(struct xe_guc_ct *ct) { return ct->enabled; }

static int xe_gt_sriov_pf_init_early(struct xe_gt *gt) { (void)gt; return 0; }
static int xe_gt_sriov_vf_init_early(struct xe_gt *gt) { (void)gt; return 0; }
static void xe_reg_sr_init(void *sr, const char *n, struct xe_device *xe) { (void)sr; (void)n; (void)xe; }
static int xe_wa_gt_init(struct xe_gt *gt) { (void)gt; return 0; }
static int xe_tuning_init(struct xe_gt *gt) { (void)gt; return 0; }
static void xe_wa_process_gt_oob(struct xe_gt *gt) { (void)gt; }
static void xe_force_wake_init_gt(struct xe_gt *gt, void *fw) { (void)gt; (void)fw; }
static void spin_lock_init(int *l) { *l = 0; }
static int xe_gt_tlb_inval_init_early(struct xe_gt *gt) { (void)gt; return 0; }
static void xe_mocs_init_early(struct xe_gt *gt) { (void)gt; }
static void xe_gt_mmio_init(struct xe_gt *gt) { (void)gt; }
static int xe_uc_init_noalloc(struct xe_uc *uc) { (void)uc; return 0; }
#define INIT_WORK(w, f) ((w)->func = (f))
static void gt_reset_worker(struct work_struct *w) { (void)w; }
static void gt_wedge_worker(struct work_struct *w) { (void)w; }
static int xe_gt_stats_init(struct xe_gt *gt) { (void)gt; return 0; }

static void xe_gt_mcr_init_early(struct xe_gt *gt)
{
	(void)gt;
	record(EV_MCR_INIT_EARLY, 0, 0);
}

static inline void xe_gt_mcr_set_implicit_defaults(struct xe_gt *gt)
{
	(void)gt;
	record(EV_MCR_SET_DEFAULTS, 0, 0);
}

static inline void xe_pat_init(struct xe_gt *gt)
{
	(void)gt;
	record(EV_PAT_INIT, 0, 0);
}

static inline int xe_guc_init(struct xe_guc *guc) { (void)guc; return 0; }
static inline int xe_huc_init(struct xe_huc *huc) { (void)huc; return 0; }
static inline int xe_gsc_init(struct xe_gsc *gsc) { (void)gsc; return 0; }

static inline int xe_wopcm_init(struct xe_wopcm *wopcm)
{
	(void)wopcm;
	record(EV_WOPCM_INIT, 0, 0);
	return 0;
}

static inline int xe_guc_reset(struct xe_guc *guc)
{
	(void)guc;
	record(EV_GUC_RESET, 0, 0);
	return g_guc_reset_ret;
}

static int xe_guc_min_load_for_hwconfig(struct xe_guc *guc)
{
	(void)guc;
	record(EV_GUC_MIN_LOAD, 0, 0);
	return 0;
}

#define reg_sr global_invl_lock

#include "extracted.c"

static void test_uc_fw_init_dgfx_and_igpu(void)
{
	struct xe_device xe = { .info.is_dgfx = true };
	struct xe_tile tile = { .xe = &xe };
	struct xe_gt gt = { .tile = &tile };
	struct xe_uc_fw fw = { .type = XE_UC_FW_TYPE_GUC, .gt = &gt, .path = "i915/dg2_guc_70.bin" };

	reset_events();
	assert(xe_uc_fw_init(&fw) == 0);
	assert(fw.bo && fw.bo->is_vram);
	assert((g_last_bo_flags & XE_BO_FLAG_VRAM0) != 0);
	assert((g_last_bo_flags & XE_BO_FLAG_SYSTEM) == 0);
	assert(n_events == 3);
	assert(events[0].kind == EV_CREATE_FROM_DATA);
	assert(events[1].kind == EV_DEVICE_WMB);
	assert(events[2].kind == EV_TLB_INVAL_GGTT);

	/* HuC firmware matches post-hwconfig VRAM placement on DGFX */
	fw.type = XE_UC_FW_TYPE_HUC;
	fw.bo = NULL;
	reset_events();
	assert(xe_uc_fw_init(&fw) == 0);
	assert(fw.bo && fw.bo->is_vram);
	assert((g_last_bo_flags & XE_BO_FLAG_VRAM0) != 0);

	/* GSC firmware stays in system memory on DGFX */
	fw.type = XE_UC_FW_TYPE_GSC;
	fw.bo = NULL;
	reset_events();
	assert(xe_uc_fw_init(&fw) == 0);
	assert(fw.bo && !fw.bo->is_vram);
	assert((g_last_bo_flags & XE_BO_FLAG_SYSTEM) != 0);
	assert((g_last_bo_flags & XE_BO_FLAG_VRAM0) == 0);

	/* SR-IOV VF keeps system memory placement */
	xe.info.is_vf = true;
	fw.type = XE_UC_FW_TYPE_GUC;
	fw.bo = NULL;
	reset_events();
	assert(xe_uc_fw_init(&fw) == 0);
	assert(fw.bo && !fw.bo->is_vram);
	assert((g_last_bo_flags & XE_BO_FLAG_SYSTEM) != 0);
	xe.info.is_vf = false;

	/* iGPU keeps system memory placement */
	xe.info.is_dgfx = false;
	fw.type = XE_UC_FW_TYPE_GUC;
	fw.bo = NULL;
	reset_events();
	assert(xe_uc_fw_init(&fw) == 0);
	assert(fw.bo && !fw.bo->is_vram);
	assert((g_last_bo_flags & XE_BO_FLAG_SYSTEM) != 0);
	assert(n_events == 3);
	assert(events[1].kind == EV_DEVICE_WMB);
	assert(events[2].kind == EV_TLB_INVAL_GGTT);
}

static void test_reinit_in_vram_skips_vram_bo(void)
{
	struct xe_device xe = { .info.is_dgfx = true };
	struct xe_tile tile = { .xe = &xe };
	struct xe_bo vram_bo = { .is_vram = true, .vmap.is_iomem = true, .size = 4096 };
	struct xe_bo smem_bo = { .is_vram = false, .vmap.is_iomem = false, .vmap.vaddr = g_fake_fw_bytes, .size = 4096 };
	struct xe_bo *p;

	p = &vram_bo;
	reset_events();
	assert(xe_managed_bo_reinit_in_vram(&xe, &tile, &p) == 0);
	assert(p == &vram_bo);
	assert(n_events == 0);

	p = &smem_bo;
	reset_events();
	assert(xe_managed_bo_reinit_in_vram(&xe, &tile, &p) == 0);
	assert(p != &smem_bo && p->is_vram);
	assert(n_events == 2);
	assert(events[0].kind == EV_CREATE_FROM_DATA);
	assert(events[1].kind == EV_REINIT_RELEASE);
}

static void test_wait_for_lmem_ready(void)
{
	struct xe_device xe = { .info.is_dgfx = true };

	g_wait_ret = 0;
	reset_events();
	assert(xe_device_wait_for_lmem_ready(&xe) == 0);
	assert(n_events == 1);
	assert(events[0].kind == EV_MMIO_WAIT && events[0].a == GU_CNTL && events[0].b == LMEM_INIT);

	g_wait_ret = -ETIMEDOUT;
	reset_events();
	assert(xe_device_wait_for_lmem_ready(&xe) == -ETIMEDOUT);
	assert(n_events == 1);

	/* iGPU and VF skip LMEM wait */
	g_wait_ret = -ETIMEDOUT;
	xe.info.is_dgfx = false;
	reset_events();
	assert(xe_device_wait_for_lmem_ready(&xe) == 0);
	assert(n_events == 0);

	xe.info.is_dgfx = true;
	xe.info.is_vf = true;
	reset_events();
	assert(xe_device_wait_for_lmem_ready(&xe) == 0);
	assert(n_events == 0);
	g_wait_ret = 0;
}

static void test_gt_init_early_mcr_before_pat(void)
{
	struct xe_device xe = { .info.is_dgfx = true };
	struct xe_tile tile = { .xe = &xe };
	struct xe_gt gt = { .tile = &tile };

	g_fw_domains = XE_FW_GT;
	reset_events();
	assert(xe_gt_init_early(&gt) == 0);
	assert(n_events == 3);
	assert(events[0].kind == EV_MCR_INIT_EARLY);
	assert(events[1].kind == EV_MCR_SET_DEFAULTS);
	assert(events[2].kind == EV_PAT_INIT);
	assert(gt.reset.worker.func == gt_reset_worker);
	assert(gt.wedge.worker.func == gt_wedge_worker);
}

static void test_send_tlb_inval_ggtt_polls_and_guards_fw(void)
{
	struct xe_device xe = { .info.is_dgfx = true, .info.platform = XE_PLATFORM_DG2, .info.graphics_ver = 12, .uc_enabled = true };
	struct xe_tile tile = { .xe = &xe };
	struct xe_gt gt = { .tile = &tile };
	struct xe_guc guc = { .gt = &gt };
	struct xe_tlb_inval tlb = { .private = &guc };

	/* DG2: writes GUC_TLB_INV_CR and polls for completion */
	g_fw_domains = XE_FW_GT;
	g_wait_ret = 0;
	reset_events();
	assert(send_tlb_inval_ggtt(&tlb, 1) == -ECANCELED);
	assert(n_events == 2);
	assert(events[0].kind == EV_MMIO_WRITE && events[0].a == GUC_TLB_INV_CR && events[0].b == GUC_TLB_INV_CR_INVALIDATE);
	assert(events[1].kind == EV_MMIO_WAIT && events[1].a == GUC_TLB_INV_CR && events[1].b == GUC_TLB_INV_CR_INVALIDATE);

	/* Timeout warns once */
	g_wait_ret = -ETIMEDOUT;
	reset_events();
	assert(send_tlb_inval_ggtt(&tlb, 1) == -ECANCELED);
	assert(n_events == 3);
	assert(events[1].kind == EV_MMIO_WAIT);
	assert(events[2].kind == EV_GT_WARN_ONCE && events[2].a == (u32)-ETIMEDOUT);
	g_wait_ret = 0;

	/* Xe2/PVC: writes DESC1 + DESC0 and polls DESC0_VALID */
	xe.info.graphics_ver = 20;
	reset_events();
	assert(send_tlb_inval_ggtt(&tlb, 1) == -ECANCELED);
	assert(n_events == 3);
	assert(events[0].kind == EV_MMIO_WRITE && events[0].a == PVC_GUC_TLB_INV_DESC1);
	assert(events[1].kind == EV_MMIO_WRITE && events[1].a == PVC_GUC_TLB_INV_DESC0);
	assert(events[2].kind == EV_MMIO_WAIT && events[2].a == PVC_GUC_TLB_INV_DESC0 && events[2].b == PVC_GUC_TLB_INV_DESC0_VALID);

	/* Forcewake timeout skips MMIO */
	g_fw_domains = 0;
	reset_events();
	assert(send_tlb_inval_ggtt(&tlb, 1) == -ECANCELED);
	assert(n_events == 0);
	g_fw_domains = XE_FW_GT;
}

static void test_uc_init_resets_guc_before_min_load(void)
{
	struct xe_device xe = { .info.is_dgfx = true, .uc_enabled = true };
	struct xe_tile tile = { .xe = &xe };
	struct xe_gt gt = { .tile = &tile };
	struct xe_uc uc = { .gt = &gt };

	g_guc_reset_ret = 0;
	reset_events();
	assert(xe_uc_init(&uc) == 0);
	assert(n_events == 3);
	assert(events[0].kind == EV_WOPCM_INIT);
	assert(events[1].kind == EV_GUC_RESET);
	assert(events[2].kind == EV_GUC_MIN_LOAD);

	/* GuC reset failure aborts before min_load */
	g_guc_reset_ret = -EIO;
	reset_events();
	assert(xe_uc_init(&uc) == -EIO);
	assert(n_events == 2);
	assert(events[0].kind == EV_WOPCM_INIT);
	assert(events[1].kind == EV_GUC_RESET);

	/* VF skips both wopcm_init and guc_reset */
	g_guc_reset_ret = -EIO;
	xe.info.is_vf = true;
	reset_events();
	assert(xe_uc_init(&uc) == 0);
	assert(n_events == 1);
	assert(events[0].kind == EV_GUC_MIN_LOAD);
	g_guc_reset_ret = 0;
}

static void test_guc_early_bos_vram_on_dgfx(void)
{
	struct xe_device xe = { .info.is_dgfx = true, .info.graphics_verx100 = 1255 };
	struct xe_tile tile = { .xe = &xe };
	struct xe_gt gt = { .tile = &tile };
	struct xe_gt media_gt = { .tile = &tile };
	struct xe_guc guc = { .gt = &gt };

	xe.root_gt = &gt;
	guc.log.gt = &gt;
	guc.ads.gt = &gt;
	guc.ads.guc = &guc;
	guc.ct.gt = &gt;

	/* GuC log BO uses VRAM on DGFX */
	reset_events();
	assert(xe_guc_log_init(&guc.log) == 0);
	assert(guc.log.bo && guc.log.bo->is_vram);
	assert((guc.log.bo->flags & XE_BO_FLAG_VRAM0) != 0);
	assert((guc.log.bo->flags & XE_BO_FLAG_SYSTEM) == 0);

	assert((guc.log.bo->flags & XE_BO_FLAG_NEEDS_UC) == 0);

	/* The workaround for GuC-shared memory adds the uncached flag */
	gt.wa_guc_bo_uc = true;
	assert(xe_guc_log_init(&guc.log) == 0);
	assert((guc.log.bo->flags & XE_BO_FLAG_NEEDS_UC) != 0);
	gt.wa_guc_bo_uc = false;

	/* GuC ADS BO uses VRAM on DGFX */
	reset_events();
	assert(xe_guc_ads_init(&guc.ads) == 0);
	assert(guc.ads.bo && guc.ads.bo->is_vram);
	assert((guc.ads.bo->flags & XE_BO_FLAG_VRAM0) != 0);
	assert((guc.ads.bo->flags & XE_BO_FLAG_SYSTEM) == 0);

	/* GuC CT H2G uses VRAM on DGFX while G2H stays in system memory */
	reset_events();
	assert(xe_guc_ct_init(&guc.ct) == 0);
	assert(guc.ct.ctbs.h2g.bo && guc.ct.ctbs.h2g.bo->is_vram);
	assert((guc.ct.ctbs.h2g.bo->flags & XE_BO_FLAG_VRAM0) != 0);
	assert((guc.ct.ctbs.h2g.bo->flags & XE_BO_FLAG_SYSTEM) == 0);
	assert(guc.ct.ctbs.g2h.bo && !guc.ct.ctbs.g2h.bo->is_vram);
	assert((guc.ct.ctbs.g2h.bo->flags & XE_BO_FLAG_SYSTEM) != 0);
	assert((guc.ct.ctbs.g2h.bo->flags & XE_BO_FLAG_VRAM0) == 0);

	/* GuC hwconfig BO uses VRAM on DGFX */
	reset_events();
	assert(xe_guc_hwconfig_init(&guc) == 0);
	assert(guc.hwconfig.bo && guc.hwconfig.bo->is_vram);
	assert((guc.hwconfig.bo->flags & XE_BO_FLAG_VRAM0) != 0);
	assert((guc.hwconfig.bo->flags & XE_BO_FLAG_SYSTEM) == 0);

	/* Only the root GT reads the hwconfig table */
	guc.hwconfig.bo = NULL;
	xe.root_gt = &media_gt;
	assert(xe_guc_hwconfig_init(&guc) == 0 && !guc.hwconfig.bo);
	xe.root_gt = &gt;

	/* SR-IOV VF keeps CT and hwconfig BOs in system memory on DGFX */
	xe.info.is_vf = true;
	guc.ct.ctbs.h2g.bo = NULL;
	guc.ct.ctbs.g2h.bo = NULL;
	guc.hwconfig.bo = NULL;
	assert(xe_guc_ct_init(&guc.ct) == 0 && !guc.ct.ctbs.h2g.bo->is_vram && !guc.ct.ctbs.g2h.bo->is_vram);
	assert(xe_guc_hwconfig_init(&guc) == 0 && !guc.hwconfig.bo->is_vram);
	xe.info.is_vf = false;

	/* iGPU keeps system memory for all early GuC BOs */
	xe.info.is_dgfx = false;
	guc.log.bo = NULL;
	guc.ads.bo = NULL;
	guc.ct.ctbs.h2g.bo = NULL;
	guc.ct.ctbs.g2h.bo = NULL;
	guc.hwconfig.bo = NULL;
	assert(xe_guc_log_init(&guc.log) == 0 && !guc.log.bo->is_vram);
	assert(xe_guc_ads_init(&guc.ads) == 0 && !guc.ads.bo->is_vram);
	assert(xe_guc_ct_init(&guc.ct) == 0 && !guc.ct.ctbs.h2g.bo->is_vram && !guc.ct.ctbs.g2h.bo->is_vram);
	assert(xe_guc_hwconfig_init(&guc) == 0 && !guc.hwconfig.bo->is_vram);
}

static void test_guc_upload_wmb_before_params(void)
{
	struct xe_device xe = { .info.is_dgfx = true };
	struct xe_tile tile = { .xe = &xe };
	struct xe_gt gt = { .tile = &tile };
	struct xe_guc guc = { .gt = &gt };

	reset_events();
	assert(__xe_guc_upload(&guc) == 0);
	assert(n_events == 4);
	assert(events[0].kind == EV_DEVICE_WMB);
	assert(events[1].kind == EV_GUC_WRITE_PARAMS);
	assert(events[2].kind == EV_GUC_PREPARE_XFER);
	assert(events[3].kind == EV_UC_FW_UPLOAD);
}

int main(void)
{
	test_uc_fw_init_dgfx_and_igpu();
	test_reinit_in_vram_skips_vram_bo();
	test_wait_for_lmem_ready();
	test_gt_init_early_mcr_before_pat();
	test_send_tlb_inval_ggtt_polls_and_guards_fw();
	test_uc_init_resets_guc_before_min_load();
	test_guc_early_bos_vram_on_dgfx();
	test_guc_upload_wmb_before_params();
	printf("xe-early-guc-tlb: all 8 tests passed\n");
	return 0;
}
