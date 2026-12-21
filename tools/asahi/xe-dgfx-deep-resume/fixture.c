// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define GUC_LOG_BUFFER_TYPE_MAX 3
#define PCI_D0 0
#define XE_FORCEWAKE_ALL 1
#define ETIMEDOUT 110

enum xe_hw_engine_id {
	XE_HW_ENGINE_RCS0 = 0,
};

enum toggle_d3cold {
	D3COLD_DISABLE,
	D3COLD_ENABLE,
};

struct device {
	int dummy;
};

struct pci_dev {
	bool state_saved;
	struct device dev;
};

struct iosys_map {
	void *vaddr;
};

struct xe_bo {
	struct iosys_map vmap;
	size_t size;
};

struct xe_guc_log {
	struct xe_bo *bo;
	struct {
		u32 sampled_overflow;
		u32 overflow;
		u32 flush;
	} stats[GUC_LOG_BUFFER_TYPE_MAX];
};

struct xe_guc {
	struct xe_guc_log log;
	struct {
		int dummy;
	} pc;
};

struct xe_uc {
	struct xe_guc guc;
	int wopcm;
};

struct xe_hw_engine {
	int reg_sr;
};

struct xe_ggtt {
	int id;
};

struct xe_tile {
	struct {
		struct xe_ggtt *ggtt;
	} mem;
	struct {
		struct {
			int lmtt;
		} pf;
	} sriov;
};

struct xe_gt {
	struct xe_device *xe;
	struct xe_tile *tile;
	struct xe_uc uc;
	int reg_sr;
};

struct xe_device {
	struct {
		int dummy;
	} drm;
	struct {
		bool allowed;
	} d3cold;
	struct xe_tile tile;
	struct xe_gt gt;
	void *pxp;
	int late_bind;
	bool is_vf;
};

enum {
	EV_MCR_DEFAULTS = 1,
	EV_PAT_INIT,
	EV_MOCS_INIT,
	EV_HWE_REG_SR,
	EV_CCS_MODE,
	EV_UC_LOAD_HW,
	EV_GT_RESTART,
	EV_LMEM_READY,
	EV_BO_RESTORE_EARLY,
	EV_GGTT_CLEAR_HOLES,
	EV_DEVICE_WMB,
	EV_GGTT_INVALIDATE_TLB,
	EV_BO_RESTORE_LATE,
};

static int g_events[32];
static int g_event_count;
static int g_pci_restore_calls;
static int g_log_memset_calls;
static u8 g_log_buf[64];

static void record_event(int ev)
{
	assert(g_event_count < (int)(sizeof(g_events) / sizeof(g_events[0])));
	g_events[g_event_count++] = ev;
}

static void reset_trace(void)
{
	g_event_count = 0;
	g_pci_restore_calls = 0;
	g_log_memset_calls = 0;
	memset(g_events, 0, sizeof(g_events));
}

static struct xe_device *g_current_xe;

static struct pci_dev *to_pci_dev(struct device *dev)
{
	return (struct pci_dev *)((char *)dev - offsetof(struct pci_dev, dev));
}

static struct xe_device *pdev_to_xe_device(struct pci_dev *pdev)
{
	(void)pdev;
	return g_current_xe;
}

static struct xe_device *gt_to_xe(struct xe_gt *gt)
{
	return gt->xe;
}

static struct xe_device *log_to_xe(struct xe_guc_log *log)
{
	(void)log;
	return g_current_xe;
}

static bool IS_SRIOV_VF(struct xe_device *xe)
{
	return xe->is_vf;
}

static bool IS_SRIOV_PF(struct xe_device *xe)
{
	(void)xe;
	return false;
}

static bool IS_VF_CCS_READY(struct xe_device *xe)
{
	(void)xe;
	return false;
}

static bool iosys_map_is_null(const struct iosys_map *map)
{
	return !map->vaddr;
}

static inline size_t xe_bo_size(const struct xe_bo *bo)
{
	return bo->size;
}

static inline void xe_map_memset(struct xe_device *xe, struct iosys_map *map,
				 size_t offset, int val, size_t len)
{
	(void)xe;
	memset((u8 *)map->vaddr + offset, val, len);
	g_log_memset_calls++;
}

static void d3cold_toggle(struct pci_dev *pdev, enum toggle_d3cold toggle)
{
	(void)pdev;
	(void)toggle;
}

static int pci_set_power_state(struct pci_dev *pdev, int state)
{
	(void)pdev;
	(void)state;
	return 0;
}

static void pci_restore_state(struct pci_dev *pdev)
{
	g_pci_restore_calls++;
	pdev->state_saved = false;
}

static int pci_enable_device(struct pci_dev *pdev)
{
	(void)pdev;
	return 0;
}

static void pci_set_master(struct pci_dev *pdev)
{
	(void)pdev;
}

static int vf_gt_restart(struct xe_gt *gt)
{
	(void)gt;
	return 0;
}

static void xe_gt_mcr_set_implicit_defaults(struct xe_gt *gt)
{
	(void)gt;
	record_event(EV_MCR_DEFAULTS);
}

static void xe_pat_init(struct xe_gt *gt)
{
	(void)gt;
	record_event(EV_PAT_INIT);
}

static void xe_gt_enable_host_l2_vram(struct xe_gt *gt)
{
	(void)gt;
}

static void xe_gt_enable_comp_1wcoh(struct xe_gt *gt)
{
	(void)gt;
}

static void xe_reg_sr_apply_mmio(int *sr, struct xe_gt *gt)
{
	if (sr != &gt->reg_sr)
		record_event(EV_HWE_REG_SR);
}

static int xe_wopcm_init(int *wopcm)
{
	(void)wopcm;
	return 0;
}

static struct xe_hw_engine g_dummy_hwe;

#define for_each_hw_engine(hwe, gt, id) \
	for ((id) = 0, (hwe) = &g_dummy_hwe; (int)(id) < 1; (id)++)

static void xe_hw_engine_enable_ring(struct xe_hw_engine *hwe)
{
	(void)hwe;
}

static int xe_uc_sanitize_reset(struct xe_uc *uc)
{
	(void)uc;
	return 0;
}

static int xe_uc_load_hw(struct xe_uc *uc)
{
	(void)uc;
	record_event(EV_UC_LOAD_HW);
	return 0;
}

static void xe_lmtt_init_hw(struct xe_gt *gt)
{
	(void)gt;
}

static void xe_gt_sriov_pf_init_hw(struct xe_gt *gt)
{
	(void)gt;
}

static void xe_mocs_init(struct xe_gt *gt)
{
	(void)gt;
	record_event(EV_MOCS_INIT);
}

static void xe_gt_apply_ccs_mode(struct xe_gt *gt)
{
	(void)gt;
	record_event(EV_CCS_MODE);
}

static int xe_uc_start(struct xe_uc *uc)
{
	(void)uc;
	record_event(EV_GT_RESTART);
	return 0;
}

static void xe_gt_sanitize_freq(struct xe_gt *gt)
{
	(void)gt;
}

static void xe_gt_sriov_pf_restart(struct xe_gt *gt)
{
	(void)gt;
}

#define xe_gt_dbg(gt, fmt, ...) ((void)(gt))
#define xe_gt_err(gt, fmt, ...) ((void)(gt))
#define drm_dbg(drm, fmt, ...) ((void)(drm))
#define ERR_PTR(x) ((void *)(intptr_t)(x))

struct xe_fw_ref {
	unsigned int domains;
};

#define CLASS(name, var) struct xe_fw_ref var = { .domains = XE_FORCEWAKE_ALL }; (void)
static inline void *gt_to_fw(struct xe_gt *gt)
{
	return gt;
}
#define xe_force_wake_ref_has_domain(d, req) (((d) & (req)) == (req))
#define xe_gt_idle_enable_pg(gt) ((void)(gt))

#define for_each_gt(gt, xe, id) \
	for ((id) = 0, (gt) = &(xe)->gt; (id) < 1; (id)++)

#define for_each_tile(tile, xe, id) \
	for ((id) = 0, (tile) = &(xe)->tile; (id) < 1; (id)++)

static void xe_pm_block_begin_signalling(void) {}
static void xe_pm_block_end_signalling(void) {}
static void trace_xe_pm_resume(struct xe_device *xe, void *ip) { (void)xe; (void)ip; }
static void trace_xe_pm_runtime_resume(struct xe_device *xe, void *ip) { (void)xe; (void)ip; }
static void xe_gt_idle_disable_c6(struct xe_gt *gt) { (void)gt; }
static void xe_wa_apply_tile_workarounds(struct xe_tile *tile) { (void)tile; }
static int xe_pcode_ready(struct xe_device *xe, bool locked) { (void)xe; (void)locked; return 0; }
static int xe_device_wait_for_lmem_ready(struct xe_device *xe)
{
	(void)xe;
	record_event(EV_LMEM_READY);
	return 0;
}
static void xe_device_wmb(struct xe_device *xe)
{
	(void)xe;
	record_event(EV_DEVICE_WMB);
}
static void xe_display_pm_resume_early(struct xe_device *xe) { (void)xe; }
static int xe_bo_restore_early(struct xe_device *xe)
{
	(void)xe;
	record_event(EV_BO_RESTORE_EARLY);
	return 0;
}
static void xe_i2c_pm_resume(struct xe_device *xe, bool d3cold) { (void)xe; (void)d3cold; }
static void xe_sysctrl_pm_resume(struct xe_device *xe) { (void)xe; }
static void xe_irq_resume(struct xe_device *xe) { (void)xe; }
static void xe_display_pm_resume(struct xe_device *xe) { (void)xe; }
static void xe_display_pm_runtime_resume_early(struct xe_device *xe) { (void)xe; }
static void xe_display_pm_runtime_resume(struct xe_device *xe) { (void)xe; }
static void xe_pxp_pm_resume(void *pxp) { (void)pxp; }
static void xe_sriov_vf_ccs_register_context(struct xe_device *xe) { (void)xe; }
static void xe_late_bind_fw_load(int *lb) { (void)lb; }
static void xe_pm_write_callback_task(struct xe_device *xe, void *t) { (void)xe; (void)t; }
static void xe_pm_update_pme_enabled(struct xe_device *xe, bool enabled)
{
	(void)xe;
	(void)enabled;
}
static void xe_rpm_lockmap_acquire(struct xe_device *xe) { (void)xe; }
static void xe_rpm_lockmap_release(struct xe_device *xe) { (void)xe; }
static int xe_gt_runtime_resume(struct xe_gt *gt) { (void)gt; return 0; }
static void xe_wa_apply_tile_workarounds_dummy(void) {}
static int xe_bo_restore_late(struct xe_device *xe)
{
	(void)xe;
	record_event(EV_BO_RESTORE_LATE);
	return 0;
}
static void xe_ggtt_clear_holes(struct xe_ggtt *ggtt)
{
	(void)ggtt;
	record_event(EV_GGTT_CLEAR_HOLES);
}

static void xe_ggtt_invalidate_tlb(struct xe_ggtt *ggtt)
{
	(void)ggtt;
	record_event(EV_GGTT_INVALIDATE_TLB);
}

#define current NULL

static int g_xe_pm_resume_override;
static int xe_pm_resume(struct xe_device *xe);
static int xe_pm_runtime_resume(struct xe_device *xe);

#include "extracted_guc_log.h"
#include "extracted_gt.h"

static int xe_pm_resume_real(struct xe_device *xe);
static int xe_pm_resume(struct xe_device *xe)
{
	if (g_xe_pm_resume_override)
		return 0;
	return xe_pm_resume_real(xe);
}

static int xe_pm_runtime_resume_real(struct xe_device *xe);
static int xe_pm_runtime_resume(struct xe_device *xe)
{
	if (g_xe_pm_resume_override)
		return 0;
	return xe_pm_runtime_resume_real(xe);
}

#include "extracted_pci.h"
#include "extracted_pm.h"

static int find_event_from(int ev, int start)
{
	for (int i = start; i < g_event_count; i++)
		if (g_events[i] == ev)
			return i;
	return -1;
}

static int find_event(int ev)
{
	return find_event_from(ev, 0);
}

int main(void)
{
	struct xe_ggtt ggtt = { .id = 0 };
	struct xe_bo log_bo = { .vmap = { .vaddr = g_log_buf }, .size = sizeof(g_log_buf) };
	struct xe_device xe = {
		.tile = { .mem = { .ggtt = &ggtt } },
		.d3cold = { .allowed = true },
	};
	xe.gt.xe = &xe;
	xe.gt.tile = &xe.tile;
	xe.gt.uc.guc.log.bo = &log_bo;
	g_current_xe = &xe;

	/* 1. xe_pci_resume skips redundant pci_restore_state when state_saved == false */
	g_xe_pm_resume_override = 1;
	struct pci_dev pdev = { .state_saved = false };
	reset_trace();
	assert(xe_pci_resume(&pdev.dev) == 0);
	assert(g_pci_restore_calls == 0);

	/* 2. xe_pci_resume still restores when state_saved == true */
	pdev.state_saved = true;
	reset_trace();
	assert(xe_pci_resume(&pdev.dev) == 0);
	assert(g_pci_restore_calls == 1);
	assert(!pdev.state_saved);

	/* 2b. xe_pci_runtime_resume skips redundant pci_restore_state when state_saved == false */
	pdev.state_saved = false;
	reset_trace();
	assert(xe_pci_runtime_resume(&pdev.dev) == 0);
	assert(g_pci_restore_calls == 0);

	/* 2c. xe_pci_runtime_resume still restores when state_saved == true */
	pdev.state_saved = true;
	reset_trace();
	assert(xe_pci_runtime_resume(&pdev.dev) == 0);
	assert(g_pci_restore_calls == 1);
	assert(!pdev.state_saved);
	g_xe_pm_resume_override = 0;

	/* 3. xe_guc_log_reset zeroes VRAM log BO and overflow stats, safe on NULL */
	memset(g_log_buf, 0xA5, sizeof(g_log_buf));
	for (int i = 0; i < GUC_LOG_BUFFER_TYPE_MAX; i++) {
		xe.gt.uc.guc.log.stats[i].overflow = 7;
		xe.gt.uc.guc.log.stats[i].sampled_overflow = 11;
	}
	reset_trace();
	xe_guc_log_reset(&xe.gt.uc.guc.log);
	assert(g_log_memset_calls == 1);
	for (size_t i = 0; i < sizeof(g_log_buf); i++)
		assert(g_log_buf[i] == 0);
	for (int i = 0; i < GUC_LOG_BUFFER_TYPE_MAX; i++) {
		assert(xe.gt.uc.guc.log.stats[i].overflow == 0);
		assert(xe.gt.uc.guc.log.stats[i].sampled_overflow == 0);
	}
	struct xe_guc_log null_log = { .bo = NULL };
	xe_guc_log_reset(&null_log);

	/* 4. xe_pm_resume runs log reset, MCR before PAT, MOCS/hwe/CCS before GuC load, GGTT clear/inval */
	memset(g_log_buf, 0x5A, sizeof(g_log_buf));
	xe.gt.uc.guc.log.stats[2].sampled_overflow = 3;
	reset_trace();
	assert(xe_pm_resume(&xe) == 0);
	assert(g_log_memset_calls == 1);
	assert(g_log_buf[0] == 0);
	assert(xe.gt.uc.guc.log.stats[2].sampled_overflow == 0);
	int idx_lmem = find_event(EV_LMEM_READY);
	int idx_early = find_event(EV_BO_RESTORE_EARLY);
	int idx_clear = find_event(EV_GGTT_CLEAR_HOLES);
	int idx_wmb = find_event(EV_DEVICE_WMB);
	int idx_pre_inval = find_event(EV_GGTT_INVALIDATE_TLB);
	int idx_mcr = find_event(EV_MCR_DEFAULTS);
	int idx_pat = find_event(EV_PAT_INIT);
	int idx_mocs = find_event(EV_MOCS_INIT);
	int idx_hwe = find_event(EV_HWE_REG_SR);
	int idx_ccs = find_event(EV_CCS_MODE);
	int idx_uc_load = find_event(EV_UC_LOAD_HW);
	int idx_gt = find_event(EV_GT_RESTART);
	int idx_inval = idx_gt >= 0 ? find_event_from(EV_GGTT_INVALIDATE_TLB, idx_gt + 1) : -1;
	int idx_late = find_event(EV_BO_RESTORE_LATE);
	assert(idx_lmem >= 0 && idx_early >= 0 && idx_lmem < idx_early);
	assert(idx_clear >= 0 && idx_wmb >= 0 && idx_pre_inval >= 0);
	assert(idx_early < idx_clear && idx_clear < idx_wmb && idx_wmb < idx_pre_inval);
	assert(idx_pre_inval < idx_mcr);
	assert(idx_mcr >= 0 && idx_pat >= 0 && idx_mcr < idx_pat);
	assert(idx_mocs >= 0 && idx_hwe >= 0 && idx_ccs >= 0 && idx_uc_load >= 0);
	assert(idx_mocs < idx_uc_load && idx_hwe < idx_uc_load && idx_ccs < idx_uc_load);
	assert(idx_gt >= 0 && idx_inval >= 0 && idx_late >= 0);
	assert(idx_gt < idx_inval && idx_inval < idx_late);

	/* 5. xe_pm_runtime_resume (d3cold.allowed) waits for LMEM, clears+flushes GGTT before GT, invalidates after */
	reset_trace();
	assert(xe_pm_runtime_resume(&xe) == 0);
	idx_lmem = find_event(EV_LMEM_READY);
	idx_early = find_event(EV_BO_RESTORE_EARLY);
	idx_clear = find_event(EV_GGTT_CLEAR_HOLES);
	idx_wmb = find_event(EV_DEVICE_WMB);
	idx_pre_inval = find_event(EV_GGTT_INVALIDATE_TLB);
	idx_gt = find_event(EV_GT_RESTART);
	idx_inval = idx_gt >= 0 ? find_event_from(EV_GGTT_INVALIDATE_TLB, idx_gt + 1) : -1;
	idx_late = find_event(EV_BO_RESTORE_LATE);
	assert(idx_lmem >= 0 && idx_early >= 0 && idx_lmem < idx_early);
	assert(idx_clear >= 0 && idx_wmb >= 0 && idx_pre_inval >= 0);
	assert(idx_early < idx_clear && idx_clear < idx_wmb && idx_wmb < idx_pre_inval && idx_pre_inval < idx_gt);
	assert(idx_gt >= 0 && idx_inval >= 0 && idx_late >= 0);
	assert(idx_gt < idx_inval && idx_inval < idx_late);

	(void)xe_wa_apply_tile_workarounds_dummy;
	printf("xe-dgfx-deep-resume: PASS (all assertions)\n");
	return 0;
}
