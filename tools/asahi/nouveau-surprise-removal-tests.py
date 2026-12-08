#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host-side unit and mutation tests for nouveau PCI surprise-removal handling."""

import argparse
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[2]
DEVICE_H = REPO / "drivers/gpu/drm/nouveau/include/nvkm/core/device.h"
INTR_C = REPO / "drivers/gpu/drm/nouveau/nvkm/core/intr.c"
TIMER_C = REPO / "drivers/gpu/drm/nouveau/nvkm/subdev/timer/base.c"
SEC2_C = REPO / "drivers/gpu/drm/nouveau/nvkm/engine/sec2/base.c"
GEM_C = REPO / "drivers/gpu/drm/nouveau/nouveau_gem.c"
PRIME_C = REPO / "drivers/gpu/drm/nouveau/nouveau_prime.c"
DRM_C = REPO / "drivers/gpu/drm/nouveau/nouveau_drm.c"


def extract_function(text: str, name: str) -> str:
    m = re.search(rf"^[a-zA-Z0-9_*\t ]*(?:\n| ){name}\s*\([^)]*\)\n\{{", text, re.M)
    if not m:
        raise RuntimeError(f"could not locate {name}()")
    start = m.start()
    depth = 0
    i = text.index("{", start)
    while i < len(text):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
        i += 1
    raise RuntimeError(f"unterminated {name}()")


def build_source(mutation: str | None) -> str:
    dev_h = DEVICE_H.read_text()
    intr_c = INTR_C.read_text()
    timer_c = TIMER_C.read_text()
    sec2_c = SEC2_C.read_text()
    gem_c = GEM_C.read_text()
    prime_c = PRIME_C.read_text()
    drm_c = DRM_C.read_text()

    fn_mark = extract_function(dev_h, "nvkm_device_mark_gone")
    fn_gone = extract_function(dev_h, "nvkm_device_is_gone")
    fn_wait = extract_function(timer_c, "nvkm_timer_wait_test")
    fn_sec2_fini = extract_function(sec2_c, "nvkm_sec2_fini")
    fn_ttm_fault = extract_function(gem_c, "nouveau_ttm_fault")
    fn_gem_del = extract_function(gem_c, "nouveau_gem_object_del")
    fn_gem_close = extract_function(gem_c, "nouveau_gem_object_close")
    fn_prime_pin = extract_function(prime_c, "nouveau_gem_prime_pin")
    fn_prime_unpin = extract_function(prime_c, "nouveau_gem_prime_unpin")

    if "nvkm_device_mark_gone(device);" not in intr_c or "WARN_ON(nvkm_rd32(device, 0x000000)" in intr_c:
        raise RuntimeError("intr.c missing clean gone handling")
    if "unmap_mapping_range(drm->dev->anon_inode->i_mapping, 0, 0, 1);" not in drm_c:
        raise RuntimeError("nouveau_drm.c missing unmap_mapping_range on remove")

    if mutation == "drop-disconnected-cb":
        fn_gone = fn_gone.replace(
            "if (device->func && device->func->disconnected &&\n\t    device->func->disconnected(device)) {",
            "if (0) {",
        )
    elif mutation == "drop-timer-gone-check":
        fn_wait = fn_wait.replace("if (nvkm_device_is_gone(device))\n\t\treturn -ENODEV;", "")
    elif mutation == "drop-timer-all-ones":
        fn_wait = fn_wait.replace(
            "if (time == ~0ULL && nvkm_rd32(device, 0x000000) == 0xffffffff) {",
            "if (0) {",
        )
    elif mutation == "drop-sec2-gone-check":
        fn_sec2_fini = fn_sec2_fini.replace(
            "if (atomic_read(&sec2->initmsg) == 1 &&\n\t    !nvkm_device_is_gone(subdev->device)) {",
            "if (atomic_read(&sec2->initmsg) == 1) {",
        )
    elif mutation == "drop-ttm-fault-unplug-guard":
        fn_ttm_fault = fn_ttm_fault.replace(
            "if (drm_dev_enter(ddev, &idx)) {",
            "if (((void)ddev, idx = 42, 1)) {",
        )
    elif mutation == "drop-gem-close-unplug-guard":
        fn_gem_close = fn_gem_close.replace(
            "if (!drm_dev_enter(gem->dev, &dev_index))\n\t\treturn;",
            "dev_index = 42;",
        )
    elif mutation == "drop-gem-del-unplug-guard":
        fn_gem_del = fn_gem_del.replace(
            "if (!drm_dev_enter(gem->dev, &dev_index)) {",
            "dev_index = 42;\n\tif (0) {",
        )

    return f"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef unsigned long long u64;
typedef long long s64;
typedef unsigned int vm_fault_t;
typedef unsigned long pgprot_t;

#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define nvkm_fatal(s, fmt, ...) do {{ (void)(s); if (0) printf(fmt, ##__VA_ARGS__); }} while (0)
#define msecs_to_jiffies(m) (m)
#define VM_FAULT_RETRY 0x0400U
#define VM_FAULT_NOPAGE 0x0100U
#define FAULT_FLAG_RETRY_NOWAIT 0x10U
#define TTM_BO_VM_NUM_PREFAULT 16

typedef struct {{ int v; }} atomic_t;
static inline int atomic_read(const atomic_t *a) {{ return a->v; }}

struct nvkm_device;
struct nvkm_device_func {{
	bool (*disconnected)(struct nvkm_device *device);
}};

struct nvkm_device {{
	bool gone;
	const struct nvkm_device_func *func;
	u32 boot0;
	u64 ptimer;
	bool pci_disc;
}};

struct nvkm_subdev_use {{
	bool enabled;
}};

struct nvkm_subdev {{
	struct nvkm_device *device;
	struct nvkm_subdev_use use;
	int inth;
}};

struct nvkm_engine {{
	struct nvkm_subdev subdev;
}};

struct nvkm_timer {{
	struct nvkm_subdev subdev;
}};

struct nvkm_timer_wait {{
	struct nvkm_timer *tmr;
	u64 limit;
	u64 time0;
	u64 time1;
	int reads;
}};

enum nvkm_suspend_state {{ NVKM_SUSPEND_NONE = 0 }};

struct nvkm_falcon;
struct nvkm_falcon_func {{
	void (*disable)(struct nvkm_falcon *falcon);
}};

struct nvkm_falcon {{
	const struct nvkm_falcon_func *func;
	int disabled;
	int put_calls;
}};

struct nvkm_falcon_cmdq {{
	int send_calls;
	int fini_calls;
}};

struct nvfw_falcon_cmd {{
	int unit_id;
	int size;
}};

struct nvkm_sec2_func {{
	int unit_unload;
}};

struct nvkm_sec2 {{
	struct nvkm_engine engine;
	const struct nvkm_sec2_func *func;
	struct nvkm_falcon falcon;
	struct nvkm_falcon_cmdq *cmdq;
	atomic_t initmsg;
}};

#define nvkm_sec2(e) ((struct nvkm_sec2 *)(e))

static int g_warn_count;
static int g_sec2_send_ret;
static int g_inth_blocked;

#define WARN_ON(cond) ({{ bool __c = !!(cond); if (__c) g_warn_count++; __c; }})
#define nvkm_msec(dev, ms, cond) do {{ (void)(dev); (void)(ms); cond; }} while (0)

static u32 nvkm_falcon_rd32(struct nvkm_falcon *f, u32 addr)
{{
	(void)f;
	(void)addr;
	return 0x10;
}}

static int nvkm_sec2_finimsg(void *priv, void *hdr)
{{
	(void)priv;
	(void)hdr;
	return 0;
}}

static int nvkm_falcon_cmdq_send(struct nvkm_falcon_cmdq *q,
				 struct nvfw_falcon_cmd *cmd,
				 int (*cb)(void *, void *), void *priv, int to)
{{
	(void)cmd;
	(void)cb;
	(void)priv;
	(void)to;
	q->send_calls++;
	return g_sec2_send_ret;
}}

static void nvkm_inth_block(int *inth)
{{
	(void)inth;
	g_inth_blocked++;
}}

static void nvkm_falcon_cmdq_fini(struct nvkm_falcon_cmdq *q)
{{
	q->fini_calls++;
}}

static void nvkm_falcon_put(struct nvkm_falcon *f, struct nvkm_subdev *s)
{{
	(void)s;
	f->put_calls++;
}}

static void mock_falcon_disable(struct nvkm_falcon *f)
{{
	f->disabled++;
}}

struct drm_device {{
	bool unplugged;
	int enter_depth;
	struct device *dev;
}};

struct device {{
	int dummy;
}};

struct dma_resv {{
	int locked;
}};

struct drm_gem_object {{
	struct drm_device *dev;
	struct dma_resv *resv;
	bool imported;
}};

struct ttm_device {{
	struct nouveau_drm *drm;
}};

struct ttm_buffer_object {{
	struct drm_gem_object base;
	struct ttm_device *bdev;
	void *sg;
}};

struct nouveau_drm {{
	struct drm_device *dev;
	bool freed;
}};

struct nouveau_bo {{
	struct ttm_buffer_object bo;
	bool no_share;
	struct drm_gem_object *r_obj;
}};

struct drm_file {{
	struct nouveau_cli *cli;
}};

struct nvif_vmm_obj {{
	int oclass;
}};

struct nvif_vmm {{
	struct nvif_vmm_obj object;
}};

struct nouveau_vmm {{
	struct nvif_vmm vmm;
}};

struct nouveau_cli {{
	struct nouveau_vmm vmm;
	bool freed;
}};

struct nouveau_vma {{
	int refs;
}};

#define NVIF_CLASS_VMM_NV50 0x50
#define NOUVEAU_GEM_DOMAIN_GART 4
#define nouveau_gem_object(g) ((struct nouveau_bo *)(g))
#define nouveau_bdev(bd) ((bd) ? (bd)->drm : NULL)
#define nouveau_cli(fp) ((fp)->cli)
#define nouveau_cli_vmm(c) (&(c)->vmm)
#define nouveau_cli_uvmm(c) ((void)0, NULL)

static int g_gem_release_calls;
static int g_prime_destroy_calls;
static int g_kfree_calls;
static int g_ttm_bo_fini_calls;
static int g_gem_unmap_calls;
static int g_prime_pin_calls;
static int g_prime_unpin_calls;
static struct nouveau_vma *g_found_vma;

static bool drm_gem_is_imported(struct drm_gem_object *g) {{ return g->imported; }}
static void drm_prime_gem_destroy(struct drm_gem_object *g, void *sg) {{ (void)g; (void)sg; g_prime_destroy_calls++; }}
static void drm_gem_object_put(struct drm_gem_object *g) {{ (void)g; }}
static void drm_gem_object_release(struct drm_gem_object *g) {{ (void)g; g_gem_release_calls++; }}
static void kfree(const void *p) {{ (void)p; g_kfree_calls++; }}
static int pm_runtime_get_sync(struct device *d) {{ assert(d != NULL); return 0; }}
static void pm_runtime_mark_last_busy(struct device *d) {{ assert(d != NULL); }}
static void pm_runtime_put_autosuspend(struct device *d) {{ assert(d != NULL); }}
static void ttm_bo_fini(struct ttm_buffer_object *bo) {{ assert(!bo->base.dev->unplugged); g_ttm_bo_fini_calls++; }}
static int ttm_bo_reserve(struct ttm_buffer_object *bo, bool a, bool b, void *c) {{ (void)a; (void)b; (void)c; assert(!bo->base.dev->unplugged); return 0; }}
static void ttm_bo_unreserve(struct ttm_buffer_object *bo) {{ (void)bo; }}
static struct nouveau_vma *nouveau_vma_find(struct nouveau_bo *nvbo, struct nouveau_vmm *vmm) {{ (void)nvbo; (void)vmm; return g_found_vma; }}
static void nouveau_gem_object_unmap(struct nouveau_bo *nvbo, struct nouveau_vma *vma) {{ (void)nvbo; (void)vma; g_gem_unmap_calls++; }}
static int nouveau_bo_pin_locked(struct nouveau_bo *nvbo, int dom, bool c) {{ (void)dom; (void)c; assert(!nvbo->bo.base.dev->unplugged); g_prime_pin_calls++; return 0; }}
static void nouveau_bo_unpin_locked(struct nouveau_bo *nvbo) {{ assert(!nvbo->bo.base.dev->unplugged); g_prime_unpin_calls++; }}

struct vm_area_struct {{
	void *vm_private_data;
	pgprot_t vm_page_prot;
}};

struct vm_fault {{
	struct vm_area_struct *vma;
	unsigned int flags;
}};

static int g_reserve_notify_calls;
static int g_fault_reserved_calls;
static int g_dummy_page_calls;
static int g_lru_del_calls;
static int g_lru_add_calls;

static vm_fault_t ttm_bo_vm_reserve(struct ttm_buffer_object *bo, struct vm_fault *vmf)
{{
	(void)vmf;
	bo->base.resv->locked++;
	return 0;
}}

static void dma_resv_unlock(struct dma_resv *resv)
{{
	resv->locked--;
}}

static pgprot_t vma_get_page_prot(struct vm_area_struct *vma)
{{
	return vma->vm_page_prot;
}}

static __attribute__((unused)) bool drm_dev_enter(struct drm_device *dev, int *idx)
{{
	if (dev->unplugged)
		return false;
	*idx = 42;
	dev->enter_depth++;
	return true;
}}

static void drm_dev_exit(int idx)
{{
	assert(idx == 42);
}}

static vm_fault_t nouveau_ttm_fault_reserve_notify(struct ttm_buffer_object *bo)
{{
	g_reserve_notify_calls++;
	/* Real kernel crashes if called after ttm_device_fini on an unplugged device. */
	assert(!bo->base.dev->unplugged);
	return 0;
}}

static void nouveau_bo_del_io_reserve_lru(struct ttm_buffer_object *bo)
{{
	assert(!bo->base.dev->unplugged);
	g_lru_del_calls++;
}}

static void nouveau_bo_add_io_reserve_lru(struct ttm_buffer_object *bo)
{{
	assert(!bo->base.dev->unplugged);
	g_lru_add_calls++;
}}

static vm_fault_t ttm_bo_vm_fault_reserved(struct vm_fault *vmf, pgprot_t prot,
					   unsigned long num_prefault)
{{
	struct ttm_buffer_object *bo = vmf->vma->vm_private_data;
	(void)prot;
	(void)num_prefault;
	g_fault_reserved_calls++;
	assert(!bo->base.dev->unplugged);
	return VM_FAULT_NOPAGE;
}}

static vm_fault_t ttm_bo_vm_dummy_page(struct vm_fault *vmf, pgprot_t prot)
{{
	(void)vmf;
	(void)prot;
	g_dummy_page_calls++;
	return VM_FAULT_NOPAGE;
}}

static __attribute__((unused)) u32 nvkm_rd32(struct nvkm_device *dev, u32 addr)
{{
	return addr == 0x000000 ? dev->boot0 : 0;
}}

static u64 nvkm_timer_read(struct nvkm_timer *tmr)
{{
	return tmr->subdev.device->ptimer;
}}

static bool mock_disconnected(struct nvkm_device *dev)
{{
	return dev->pci_disc;
}}

static const struct nvkm_device_func mock_func = {{
	.disconnected = mock_disconnected,
}};

{fn_mark}

{fn_gone}

{fn_wait}

{fn_sec2_fini}

{fn_ttm_fault}

{fn_gem_del}

{fn_gem_close}

{fn_prime_pin}

{fn_prime_unpin}

int main(void)
{{
	struct nvkm_device dev = {{
		.gone = false,
		.func = &mock_func,
		.boot0 = 0x134000a1,
		.ptimer = 1000,
		.pci_disc = false,
	}};
	struct nvkm_timer tmr = {{ .subdev = {{ .device = &dev }} }};
	struct nvkm_timer_wait w = {{ .tmr = &tmr, .limit = 5000 }};

	/* Normal healthy device */
	assert(!nvkm_device_is_gone(&dev));
	assert(nvkm_timer_wait_test(&w) == 0);
	dev.ptimer = 1500;
	assert(nvkm_timer_wait_test(&w) == 500);

	/* PCI disconnect callback latches gone and short-circuits timer wait */
	dev.pci_disc = true;
	assert(nvkm_device_is_gone(&dev));
	assert(dev.gone);
	assert(nvkm_timer_wait_test(&w) == -ENODEV);

	/* All-ones PTIMER + NV_PMC_BOOT_0 == 0xffffffff marks gone with -ENODEV */
	dev.gone = false;
	dev.pci_disc = false;
	dev.ptimer = ~0ULL;
	dev.boot0 = 0xffffffff;
	w.reads = 0;
	assert(nvkm_timer_wait_test(&w) == -ENODEV);
	assert(dev.gone);

	/* Pre-marked gone returns -ENODEV without reading PTIMER */
	dev.ptimer = 2000;
	dev.boot0 = 0x134000a1;
	assert(nvkm_timer_wait_test(&w) == -ENODEV);

	/* SEC2 fini skips cmdq send + WARN when device is gone, sends on live device */
	static const struct nvkm_falcon_func flcn_func = {{ .disable = mock_falcon_disable }};
	static const struct nvkm_sec2_func sec2_func = {{ .unit_unload = 7 }};
	struct nvkm_falcon_cmdq cmdq = {{ 0 }};
	struct nvkm_sec2 sec2 = {{
		.engine = {{ .subdev = {{ .device = &dev, .use = {{ .enabled = true }} }} }},
		.func = &sec2_func,
		.falcon = {{ .func = &flcn_func }},
		.cmdq = &cmdq,
		.initmsg = {{ 1 }},
	}};
	g_warn_count = 0;
	g_sec2_send_ret = -ETIMEDOUT;
	dev.gone = true;
	assert(nvkm_sec2_fini(&sec2.engine, NVKM_SUSPEND_NONE) == 0);
	assert(cmdq.send_calls == 0);
	assert(g_warn_count == 0);
	assert(cmdq.fini_calls == 1);
	assert(sec2.falcon.disabled == 0);
	assert(sec2.falcon.put_calls == 1);

	dev.gone = false;
	g_sec2_send_ret = 0;
	assert(nvkm_sec2_fini(&sec2.engine, NVKM_SUSPEND_NONE) == 0);
	assert(cmdq.send_calls == 1);
	assert(sec2.falcon.disabled == 1);
	assert(g_warn_count == 0);

	/* TTM fault on live device uses normal fault path; unplugged uses dummy page */
	struct drm_device ddev = {{ .unplugged = false }};
	struct dma_resv resv = {{ .locked = 0 }};
	struct ttm_buffer_object bo = {{ .base = {{ .dev = &ddev, .resv = &resv }} }};
	struct vm_area_struct vma = {{ .vm_private_data = &bo, .vm_page_prot = 0x27 }};
	struct vm_fault vmf = {{ .vma = &vma, .flags = 0 }};

	assert(nouveau_ttm_fault(&vmf) == VM_FAULT_NOPAGE);
	assert(g_reserve_notify_calls == 1);
	assert(g_fault_reserved_calls == 1);
	assert(g_dummy_page_calls == 0);
	assert(resv.locked == 0);

	ddev.unplugged = true;
	assert(nouveau_ttm_fault(&vmf) == VM_FAULT_NOPAGE);
	assert(g_reserve_notify_calls == 1);
	assert(g_fault_reserved_calls == 1);
	assert(g_dummy_page_calls == 1);
	assert(resv.locked == 0);

	/* Post-unplug GEM close, GEM del, and PRIME pin/unpin must not touch freed drm/cli */
	struct device pci_dev = {{ 0 }};
	struct drm_device ddev2 = {{ .unplugged = true, .dev = &pci_dev }};
	struct nouveau_drm freed_drm = {{ .dev = &ddev2, .freed = true }};
	struct ttm_device freed_bdev = {{ .drm = &freed_drm }};
	struct nouveau_cli freed_cli = {{ .vmm = {{ .vmm = {{ .object = {{ .oclass = NVIF_CLASS_VMM_NV50 }} }} }}, .freed = true }};
	struct drm_file fpriv = {{ .cli = &freed_cli }};
	struct nouveau_vma vma_entry = {{ .refs = 1 }};
	struct nouveau_bo nvbo = {{
		.bo = {{ .base = {{ .dev = &ddev2, .resv = &resv, .imported = true }}, .bdev = &freed_bdev }},
	}};
	g_found_vma = &vma_entry;

	nouveau_gem_object_close(&nvbo.bo.base, &fpriv);
	assert(g_gem_unmap_calls == 0);

	assert(nouveau_gem_prime_pin(&nvbo.bo.base) == -ENODEV);
	assert(g_prime_pin_calls == 0);
	nouveau_gem_prime_unpin(&nvbo.bo.base);
	assert(g_prime_unpin_calls == 0);

	nouveau_gem_object_del(&nvbo.bo.base);
	assert(g_ttm_bo_fini_calls == 0);
	assert(g_prime_destroy_calls == 1);
	assert(g_gem_release_calls == 1);
	assert(g_kfree_calls == 1);

	/* Live device paths still execute normally */
	ddev2.unplugged = false;
	freed_drm.dev = &ddev2;
	nouveau_gem_object_close(&nvbo.bo.base, &fpriv);
	assert(g_gem_unmap_calls == 1);
	assert(nouveau_gem_prime_pin(&nvbo.bo.base) == 0);
	assert(g_prime_pin_calls == 1);
	nouveau_gem_prime_unpin(&nvbo.bo.base);
	assert(g_prime_unpin_calls == 1);
	nouveau_gem_object_del(&nvbo.bo.base);
	assert(g_ttm_bo_fini_calls == 1);

	printf("nouveau-surprise-removal-tests: ALL PASSED\\n");
	return 0;
}}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", help="optional output scratch directory")
    ap.add_argument(
        "--mutation",
        choices=[
            "drop-disconnected-cb",
            "drop-timer-gone-check",
            "drop-timer-all-ones",
            "drop-sec2-gone-check",
            "drop-ttm-fault-unplug-guard",
            "drop-gem-close-unplug-guard",
            "drop-gem-del-unplug-guard",
        ],
    )
    args = ap.parse_args()

    compilers = [c for c in ("clang", "gcc") if shutil.which(c)]
    if not compilers:
        raise RuntimeError("no clang or gcc found")

    if args.out:
        out_dir = pathlib.Path(args.out)
        out_dir.mkdir(parents=True, exist_ok=True)
        td_ctx = None
        td = str(out_dir)
    else:
        td_ctx = tempfile.TemporaryDirectory()
        td = td_ctx.name

    try:
        src = pathlib.Path(td) / "test.c"
        src.write_text(build_source(args.mutation))
        for cc in compilers:
            bin_path = pathlib.Path(td) / f"test_{cc}"
            subprocess.run(
                [
                    cc, "-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter",
                    "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                    str(src), "-o", str(bin_path),
                ],
                check=True,
            )
            res = subprocess.run([str(bin_path)], capture_output=True, text=True)
            if res.returncode != 0:
                sys.stdout.write(res.stdout)
                sys.stderr.write(res.stderr)
                return res.returncode
            print(f"[{cc}] {res.stdout.strip()}")
    finally:
        if td_ctx is not None:
            td_ctx.cleanup()
    return 0


if __name__ == "__main__":
    sys.exit(main())
