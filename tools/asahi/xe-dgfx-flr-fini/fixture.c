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

typedef uint32_t u32;

struct device {
	int dummy;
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

struct xe_device {
	struct drm_device drm;
	struct xe_mmio root_mmio;
	bool is_dgfx;
	bool is_vf;
	bool needs_flr_on_fini;
	int flr_count;
	int info_logs;
};

#define GU_CNTL_PROTECTED	0x10100cU
#define DRIVERINT_FLR_DIS	(1U << 31)

#define IS_DGFX(xe)		((xe)->is_dgfx)
#define IS_SRIOV_VF(xe)		((xe)->is_vf)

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

	printf("PASS: xe-dgfx-flr-fini (6/6 assertions)\n");
	return 0;
}
