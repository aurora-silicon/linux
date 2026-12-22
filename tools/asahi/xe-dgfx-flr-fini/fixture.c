// SPDX-License-Identifier: GPL-2.0-only
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); \
		return 1; \
	} \
} while (0)

typedef uint8_t u8;
typedef uint32_t u32;

struct devm_action {
	void (*fn)(void *arg);
	void *arg;
};

struct device {
	struct devm_action actions[8];
	int n_actions;
};

struct pci_dev {
	struct device dev;
	bool present;
};

struct drm_device {
	struct device *dev;
};

struct xe_mmio {
	u32 gu_cntl_protected;
	int reads;
};

struct xe_ggtt {
	bool online;
	bool wq_drained;
	int fail_init;
	struct xe_device *xe;
};

struct xe_tile {
	struct {
		struct xe_ggtt *ggtt;
	} mem;
};

struct xe_device {
	struct drm_device drm;
	struct xe_mmio root_mmio;
	struct xe_tile tile;
	struct xe_ggtt ggtt;
	bool is_dgfx;
	bool is_vf;
	bool needs_flr_on_fini;
	bool flr_saw_ggtt_online;
	int flr_count;
	int info_logs;
};

#define GU_CNTL_PROTECTED	0x10100cU
#define DRIVERINT_FLR_DIS	(1U << 31)

#define IS_DGFX(xe)		((xe)->is_dgfx)
#define IS_SRIOV_VF(xe)		((xe)->is_vf)

#define for_each_tile(tile__, xe__, id__) \
	for (u8 __i = ((id__) = 0); __i < 1 && ((tile__) = &(xe__)->tile); __i++)

static int devm_add_action_or_reset(struct device *dev, void (*fn)(void *arg),
				    void *arg)
{
	if (dev->n_actions >= 8)
		abort();
	dev->actions[dev->n_actions++] = (struct devm_action){ fn, arg };
	return 0;
}

static void devm_release_all(struct device *dev)
{
	while (dev->n_actions > 0) {
		struct devm_action a = dev->actions[--dev->n_actions];

		a.fn(a.arg);
	}
}

static void dev_fini_ggtt(void *arg)
{
	struct xe_ggtt *ggtt = arg;

	ggtt->online = false;
	ggtt->wq_drained = true;
}

static int xe_ggtt_init_early(struct xe_ggtt *ggtt)
{
	if (ggtt->fail_init)
		return ggtt->fail_init;
	ggtt->online = true;
	ggtt->wq_drained = false;
	return devm_add_action_or_reset(ggtt->xe->drm.dev, dev_fini_ggtt, ggtt);
}

static inline struct pci_dev *to_pci_dev(struct device *dev)
{
	return (struct pci_dev *)dev;
}

static inline bool pci_device_is_present(struct pci_dev *pdev)
{
	return pdev->present;
}

static struct xe_mmio *xe_root_tile_mmio(struct xe_device *xe)
{
	return &xe->root_mmio;
}

static u32 xe_mmio_read32(struct xe_mmio *mmio, u32 reg)
{
	if (reg != GU_CNTL_PROTECTED)
		abort();
	mmio->reads++;
	return mmio->gu_cntl_protected;
}

#define drm_info(drm_ptr, fmt, ...) do { \
	struct xe_device *__xe = (struct xe_device *)(drm_ptr); \
	(void)(fmt); \
	__xe->info_logs++; \
} while (0)

static void __xe_driver_flr(struct xe_device *xe)
{
	if (xe->ggtt.online)
		xe->flr_saw_ggtt_online = true;
	xe->flr_count++;
}

#include "extracted.h"

static void init_dev(struct xe_device *xe, struct pci_dev *pdev,
		     bool is_dgfx, bool is_vf, bool present, u32 reg)
{
	*pdev = (struct pci_dev){ .present = present };
	*xe = (struct xe_device){
		.drm = { .dev = &pdev->dev },
		.root_mmio = { .gu_cntl_protected = reg },
		.is_dgfx = is_dgfx,
		.is_vf = is_vf,
	};
	xe->ggtt.xe = xe;
	xe->tile.mem.ggtt = &xe->ggtt;
	if (xe_device_needs_flr_on_fini(xe))
		xe->needs_flr_on_fini = true;
}

int main(void)
{
	struct xe_device xe;
	struct pci_dev pdev;

	/* 1. DGFX PF physically present on software remove: FLR runs cleanly. */
	init_dev(&xe, &pdev, true, false, true, 0);
	CHECK(xe.needs_flr_on_fini);
	xe_driver_flr_fini(&xe);
	CHECK(xe.flr_count == 1);
	CHECK(xe.root_mmio.reads == 1);
	CHECK(xe.info_logs == 0);

	/* 2. DGFX PF physically hot-unplugged: skip MMIO and FLR immediately. */
	init_dev(&xe, &pdev, true, false, false, ~0U);
	CHECK(xe.needs_flr_on_fini);
	xe_driver_flr_fini(&xe);
	CHECK(xe.flr_count == 0);
	CHECK(xe.root_mmio.reads == 0);
	CHECK(xe.info_logs == 0);

	/* 3. DGFX PF with BIOS FLR disabled: log once and skip FLR. */
	init_dev(&xe, &pdev, true, false, true, DRIVERINT_FLR_DIS);
	CHECK(xe.needs_flr_on_fini);
	xe_driver_flr_fini(&xe);
	CHECK(xe.flr_count == 0);
	CHECK(xe.root_mmio.reads == 1);
	CHECK(xe.info_logs == 1);

	/* 4. iGPU default policy: does not request FLR on fini. */
	init_dev(&xe, &pdev, false, false, true, 0);
	CHECK(!xe.needs_flr_on_fini);
	xe_driver_flr_fini(&xe);
	CHECK(xe.flr_count == 0);
	CHECK(xe.root_mmio.reads == 0);

	/* 5. iGPU with explicit GSC/wedge FLR request still honors it. */
	init_dev(&xe, &pdev, false, false, true, 0);
	xe.needs_flr_on_fini = true;
	xe_driver_flr_fini(&xe);
	CHECK(xe.flr_count == 1);

	/* 6. SR-IOV VF on DGFX: never requests or executes FLR. */
	init_dev(&xe, &pdev, true, true, true, 0);
	CHECK(!xe.needs_flr_on_fini);
	xe_driver_flr_fini(&xe);
	CHECK(xe.flr_count == 0);
	CHECK(xe.root_mmio.reads == 0);

	/* 7. LIFO devres teardown: dev_fini_ggtt drains GGTT before FLR. */
	init_dev(&xe, &pdev, true, false, true, 0);
	xe.needs_flr_on_fini = false;
	CHECK(probe_flr_and_ggtt(&xe) == 0);
	CHECK(xe.ggtt.online);
	CHECK(xe.needs_flr_on_fini);
	devm_release_all(&pdev.dev);
	CHECK(!xe.ggtt.online);
	CHECK(xe.ggtt.wq_drained);
	CHECK(!xe.flr_saw_ggtt_online);
	CHECK(xe.flr_count == 1);

	/* 8. Probe failure inside xe_ggtt_init_early: FLR is not armed yet. */
	init_dev(&xe, &pdev, true, false, true, 0);
	xe.needs_flr_on_fini = false;
	xe.ggtt.fail_init = -12;
	CHECK(probe_flr_and_ggtt(&xe) == -12);
	CHECK(!xe.needs_flr_on_fini);
	devm_release_all(&pdev.dev);
	CHECK(xe.flr_count == 0);

	printf("PASS: xe-dgfx-flr-fini (8/8 assertions)\n");
	return 0;
}
