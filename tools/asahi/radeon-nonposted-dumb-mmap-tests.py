#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test radeon non-posted BAR dumb-buffer mmap refusal and GEM mmap preservation."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]


def extract_func(path, declaration):
    lines = path.read_text().splitlines(keepends=True)
    s, = (i for i, l in enumerate(lines) if l.startswith(declaration))
    e = next(i for i in range(s + 1, len(lines)) if lines[i] == "}\n")
    return "".join(lines[s:e + 1])


def mutate(code, name):
    if name == "drop-nonposted-dumb-refusal":
        old = (
            "\tif (dumb &&\n"
            "\t    (pci_resource_flags(rdev->pdev, 0) & IORESOURCE_MEM_NONPOSTED)) {\n"
            "\t\tdrm_gem_object_put(gobj);\n"
            "\t\treturn -EPERM;\n"
            "\t}\n"
        )
        assert old in code, "nonposted dumb refusal target missing"
        return code.replace(old, "", 1)
    if name == "refuse-all-gem-mmaps":
        old = (
            "\tif (dumb &&\n"
            "\t    (pci_resource_flags(rdev->pdev, 0) & IORESOURCE_MEM_NONPOSTED)) {"
        )
        new = "\tif (pci_resource_flags(rdev->pdev, 0) & IORESOURCE_MEM_NONPOSTED) {"
        assert old in code, "dumb gate target missing"
        return code.replace(old, new, 1)
    if name == "leak-gobj-ref":
        old = (
            "\tif (dumb &&\n"
            "\t    (pci_resource_flags(rdev->pdev, 0) & IORESOURCE_MEM_NONPOSTED)) {\n"
            "\t\tdrm_gem_object_put(gobj);\n"
            "\t\treturn -EPERM;\n"
            "\t}\n"
        )
        new = (
            "\tif (dumb &&\n"
            "\t    (pci_resource_flags(rdev->pdev, 0) & IORESOURCE_MEM_NONPOSTED)) {\n"
            "\t\treturn -EPERM;\n"
            "\t}\n"
        )
        assert old in code, "gobj put target missing"
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation: {name}")


HARNESS = r"""
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint64_t u64;

#define IORESOURCE_MEM_NONPOSTED (1UL << 24)

struct pci_dev {
	unsigned long bar_flags[6];
};

struct radeon_device {
	struct pci_dev *pdev;
};

struct drm_device {
	void *dev_private;
};

struct drm_file {
	int dummy;
};

struct drm_gem_object {
	int refcount;
};

struct ttm_tt {
	bool userptr;
};

struct ttm_buffer_object {
	struct ttm_tt *ttm;
};

struct radeon_bo {
	struct drm_gem_object gem_base;
	struct radeon_device *rdev;
	struct ttm_buffer_object tbo;
	uint64_t mmap_off;
};

struct drm_radeon_gem_mmap {
	uint32_t handle;
	uint32_t pad;
	uint64_t offset;
	uint64_t size;
	uint64_t addr_ptr;
};

static struct radeon_bo g_bo;
static bool g_lookup_fail;

static struct drm_gem_object *drm_gem_object_lookup(struct drm_file *filp,
						    uint32_t handle)
{
	(void)filp;
	(void)handle;
	if (g_lookup_fail)
		return NULL;
	g_bo.gem_base.refcount++;
	return &g_bo.gem_base;
}

static void drm_gem_object_put(struct drm_gem_object *gobj)
{
	if (gobj == &g_bo.gem_base && gobj->refcount > 0)
		gobj->refcount--;
}

static struct radeon_bo *gem_to_radeon_bo(struct drm_gem_object *gobj)
{
	return (struct radeon_bo *)gobj;
}

static bool radeon_ttm_tt_has_userptr(struct radeon_device *rdev,
				      struct ttm_tt *ttm)
{
	(void)rdev;
	return ttm && ttm->userptr;
}

static unsigned long pci_resource_flags(struct pci_dev *pdev, int bar)
{
	return bar >= 0 && bar < 6 ? pdev->bar_flags[bar] : 0;
}

static uint64_t radeon_bo_mmap_offset(struct radeon_bo *bo)
{
	return bo->mmap_off;
}

/* Extracted kernel functions under test */
__CODE__

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL line %d: %s\n", __LINE__, (msg)); \
		return 1; \
	} \
} while (0)

int main(void)
{
	struct pci_dev pdev = { 0 };
	struct radeon_device rdev = { .pdev = &pdev };
	struct drm_device dev = { .dev_private = &rdev };
	struct drm_file filp = { 0 };
	struct ttm_tt tt = { .userptr = false };
	struct drm_radeon_gem_mmap gem_args;
	uint64_t off;
	int r;

	g_bo.rdev = &rdev;
	g_bo.tbo.ttm = &tt;
	g_bo.mmap_off = 0x10004000ULL;
	g_bo.gem_base.refcount = 1;
	g_lookup_fail = false;

	/* 1. Posted BAR0: both dumb mmap and GEM mmap succeed */
	pdev.bar_flags[0] = 0;
	off = 0xdeadbeefULL;
	r = radeon_mode_dumb_mmap(&filp, &dev, 1, &off);
	CHECK(r == 0, "posted BAR0 dumb mmap must succeed");
	CHECK(off == g_bo.mmap_off, "posted BAR0 dumb mmap offset");
	CHECK(g_bo.gem_base.refcount == 1, "posted BAR0 dumb mmap refcount");

	gem_args = (struct drm_radeon_gem_mmap){ .handle = 1, .addr_ptr = 0xdeadbeefULL };
	r = radeon_gem_mmap_ioctl(&dev, &gem_args, &filp);
	CHECK(r == 0, "posted BAR0 GEM mmap must succeed");
	CHECK(gem_args.addr_ptr == g_bo.mmap_off, "posted BAR0 GEM mmap offset");
	CHECK(g_bo.gem_base.refcount == 1, "posted BAR0 GEM mmap refcount");

	/* 2. Non-posted BAR0: dumb mmap returns -EPERM without leaking ref or writing offset */
	pdev.bar_flags[0] = IORESOURCE_MEM_NONPOSTED;
	off = 0xdeadbeefULL;
	r = radeon_mode_dumb_mmap(&filp, &dev, 1, &off);
	CHECK(r == -EPERM, "non-posted BAR0 dumb mmap must return -EPERM");
	CHECK(off == 0xdeadbeefULL, "non-posted BAR0 dumb mmap must not write offset");
	CHECK(g_bo.gem_base.refcount == 1, "non-posted BAR0 dumb mmap must put gobj");

	/* 3. Non-posted BAR0: normal GEM mmap (Mesa/radeonsi) still succeeds */
	gem_args = (struct drm_radeon_gem_mmap){ .handle = 1, .addr_ptr = 0xdeadbeefULL };
	r = radeon_gem_mmap_ioctl(&dev, &gem_args, &filp);
	CHECK(r == 0, "non-posted BAR0 GEM mmap must remain allowed");
	CHECK(gem_args.addr_ptr == g_bo.mmap_off, "non-posted BAR0 GEM mmap offset");
	CHECK(g_bo.gem_base.refcount == 1, "non-posted BAR0 GEM mmap refcount");

	/* 4. Userptr BO still rejected on both paths */
	tt.userptr = true;
	pdev.bar_flags[0] = 0;
	r = radeon_mode_dumb_mmap(&filp, &dev, 1, &off);
	CHECK(r == -EPERM, "userptr dumb mmap must return -EPERM");
	CHECK(g_bo.gem_base.refcount == 1, "userptr dumb mmap refcount");
	r = radeon_gem_mmap_ioctl(&dev, &gem_args, &filp);
	CHECK(r == -EPERM, "userptr GEM mmap must return -EPERM");
	CHECK(g_bo.gem_base.refcount == 1, "userptr GEM mmap refcount");
	tt.userptr = false;

	/* 5. Missing handle returns -ENOENT */
	g_lookup_fail = true;
	r = radeon_mode_dumb_mmap(&filp, &dev, 99, &off);
	CHECK(r == -ENOENT, "missing handle must return -ENOENT");
	CHECK(g_bo.gem_base.refcount == 1, "missing handle refcount");

	printf("PASS: radeon-nonposted-dumb-mmap-tests (5/5)\n");
	return 0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=("drop-nonposted-dumb-refusal",
                                               "refuse-all-gem-mmaps",
                                               "leak-gobj-ref"))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    gem_path = ROOT / "drivers/gpu/drm/radeon/radeon_gem.c"
    code = (
        extract_func(gem_path, "static int radeon_gem_mmap_offset(")
        + "\n"
        + extract_func(gem_path, "int radeon_mode_dumb_mmap(")
        + "\n"
        + extract_func(gem_path, "int radeon_gem_mmap_ioctl(")
    )
    if args.mutation:
        code = mutate(code, args.mutation)

    src = args.out / "test_radeon_dumb_mmap.c"
    exe = args.out / "test_radeon_dumb_mmap"
    src.write_text(HARNESS.replace("__CODE__", code))
    cc_cmd = ["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror"]
    if args.mutation:
        cc_cmd.append("-Wno-unused")
    cc_cmd.extend([str(src), "-o", str(exe)])
    subprocess.run(cc_cmd, check=True)
    res = subprocess.run([str(exe)], check=False)
    sys.exit(res.returncode)


if __name__ == "__main__":
    main()
