#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise Xe's real MMIO fault loop on native and subpage user VMAs.

The host fixture records PFN insertions, not accesses to MMIO or PCI hardware.
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'drivers/gpu/drm/xe/xe_mmio_gem.c'


def extract(source):
    start = source.index('static vm_fault_t xe_mmio_gem_vm_fault_locked(struct vm_fault *vmf)\n{')
    end = source.index('\nstatic vm_fault_t xe_mmio_gem_vm_fault(', start)
    return source[start:end]


HARNESS = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define PHYS_PFN(x) ((x) >> PAGE_SHIFT)
#define offset_in_page(x) ((x) & (PAGE_SIZE - 1))
#define IS_ENABLED(x) (x)
#define VM_FAULT_NOPAGE 0u
#define VM_FAULT_SIGBUS 1u
#define VM_FAULT_OOM 2u
#define VM_FAULT_ERROR (VM_FAULT_SIGBUS | VM_FAULT_OOM)
typedef unsigned int vm_fault_t;
typedef unsigned long pgprot_t;
struct mm_struct { unsigned long page_size; };
struct drm_device { bool present; };
struct drm_gem_object { struct drm_device *dev; void *resv; };
struct xe_mmio_gem { struct drm_gem_object base; unsigned long phys_addr; bool destroyed; };
struct vm_area_struct {
    struct mm_struct *vm_mm;
    struct drm_gem_object *vm_private_data;
    unsigned long vm_start, vm_end;
    pgprot_t vm_page_prot;
};
struct vm_fault { struct vm_area_struct *vma; unsigned long address; };
struct entry { unsigned long addr, pfn, offset; pgprot_t prot; };
static struct entry map[16];
static unsigned int nr, enters, exits, dummy_calls, fail_at;
static unsigned long dummy_addr;
static inline struct xe_mmio_gem *to_xe_mmio_gem(struct drm_gem_object *base)
{
    return (struct xe_mmio_gem *)base;
}
#define dma_resv_assert_held(...) ((void)0)
static inline unsigned long mm_page_size(struct mm_struct *mm) { return mm->page_size; }
static bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    if (!dev->present)
        return false;
    *idx = 42;
    enters++;
    return true;
}
static void drm_dev_exit(int idx) { if (idx != 42) abort(); exits++; }
static vm_fault_t xe_mmio_gem_vm_fault_dummy_page(struct vm_fault *vmf)
{
    dummy_calls++;
    dummy_addr = vmf->address;
    return VM_FAULT_NOPAGE;
}
static inline vm_fault_t vmf_insert_pfn_prot_mkwrite_offset(struct vm_area_struct *vma,
            unsigned long addr, unsigned long pfn, unsigned int offset,
            pgprot_t prot, bool mkwrite)
{
    unsigned long size = mm_page_size(vma->vm_mm);
    if (nr == fail_at) return VM_FAULT_OOM;
    if (nr >= sizeof(map) / sizeof(map[0]) || mkwrite ||
        addr < vma->vm_start || vma->vm_end - addr < size ||
        offset > PAGE_SIZE - size || (addr | offset) % size)
        return VM_FAULT_SIGBUS;
    map[nr++] = (struct entry){addr, pfn, offset, prot};
    return VM_FAULT_NOPAGE;
}
static inline vm_fault_t vmf_insert_pfn(struct vm_area_struct *vma,
                    unsigned long addr, unsigned long pfn)
{
    return vmf_insert_pfn_prot_mkwrite_offset(vma, addr, pfn, 0, vma->vm_page_prot, false);
}
'''

CHECKS = r'''
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
static void reset(void) { nr = enters = exits = dummy_calls = 0; fail_at = 99; dummy_addr = 0; }
static int check_geometry(unsigned long user, unsigned long start)
{
    struct mm_struct mm = {user};
    struct drm_device dev = {true};
    struct xe_mmio_gem obj = {{&dev, NULL}, 0x200000, false};
    struct vm_area_struct vma = {&mm, &obj.base, start, start + 2 * PAGE_SIZE, 0x123};
    struct vm_fault f = {&vma, start + user};
    unsigned int expected = (2 * PAGE_SIZE) / user;
    reset();
    CHECK(xe_mmio_gem_vm_fault_locked(&f) == VM_FAULT_NOPAGE);
    CHECK(nr == expected && enters == 1 && exits == 1 && !dummy_calls);
    for (unsigned int i = 0; i < nr; i++) {
        CHECK(map[i].addr == start + i * user);
        CHECK(map[i].pfn * PAGE_SIZE + map[i].offset == obj.phys_addr + i * user);
        CHECK(map[i].prot == vma.vm_page_prot);
    }
    reset();
    fail_at = 1;
    CHECK(xe_mmio_gem_vm_fault_locked(&f) == VM_FAULT_OOM);
    CHECK(nr == 1 && enters == 1 && exits == 1 && !dummy_calls);
    reset();
    dev.present = false;
    CHECK(xe_mmio_gem_vm_fault_locked(&f) == VM_FAULT_NOPAGE);
    CHECK(!nr && !enters && !exits && dummy_calls == 1 && dummy_addr == f.address);
    reset();
    obj.destroyed = true;
    CHECK(xe_mmio_gem_vm_fault_locked(&f) == VM_FAULT_SIGBUS);
    CHECK(!nr && !enters && !exits && !dummy_calls);
    return 0;
}
int main(void)
{
    CHECK(check_geometry(PAGE_SIZE, 0x100000) == 0);
#if CONFIG_MM_SUBPAGE && PAGE_SHIFT == 14
    /* The user VMA need not be native-page aligned. */
    CHECK(check_geometry(4096, 0x101000) == 0);
#endif
    puts("PASS Xe MMIO native/subpage PFNs, protection, insert failure, unplug, destroy");
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation', choices=('native-stride', 'drop-offset'))
    args = parser.parse_args()
    code = extract(SOURCE.read_text())
    mutations = {
        'native-stride': ('addr += mm_page_size(vma->vm_mm)', 'addr += PAGE_SIZE'),
        'drop-offset': ('IS_ENABLED(CONFIG_MM_SUBPAGE) && subpage', 'IS_ENABLED(CONFIG_MM_SUBPAGE) && subpage && 0'),
    }
    if args.mutation:
        old, new = mutations[args.mutation]
        assert code.count(old) == 1, args.mutation
        code = code.replace(old, new)
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 'test.c'
        c.write_text(HARNESS + code + CHECKS)
        for shift, enabled in [(12, 0), (14, 0), (14, 1)]:
            out = Path(tmp) / 'test'
            subprocess.run([os.getenv('HOSTCC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            f'-DPAGE_SHIFT={shift}', f'-DCONFIG_MM_SUBPAGE={enabled}',
                            str(c), '-o', str(out)], check=True)
            rc = subprocess.run([str(out)]).returncode
            if rc:
                return rc
    return 0


if __name__ == '__main__':
    sys.exit(main())
