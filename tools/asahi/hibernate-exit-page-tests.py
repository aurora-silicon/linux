#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify where the arm64 hibernation exit code is written.

Runs create_safe_exec_page() of arch/arm64/kernel/hibernate.c with the memory
of a loading kernel: the page of the kernel image is mapped twice, and its
linear alias can't be accessed, as after mark_rodata_ro(). Inside an execute
window the exit code has to be written through the image mapping, while the
identity map and the returned physical address come from the linear map address.
"""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = 'arch/arm64/kernel/hibernate.c'

MUTATIONS = {
    'write-through-linear-alias': ('dst = hibernate_exit_page;', 'dst = page;'),
    'image-address-as-physical': (
        'page = lm_alias(hibernate_exit_page);', 'page = hibernate_exit_page;'),
    'safe-page-not-written': ('\t\tdst = page;\n', '\t\tdst = hibernate_exit_page;\n'),
    'window-ignored': ('if (execmem_confine_active()) {', 'if (0) {'),
    'moved-image-accepted': (
        'resume_hdr.ttbr1_el1 != __pa_symbol(swapper_pg_dir)', '0'),
    'oversized-code-accepted': ('length > sizeof(hibernate_exit_page)', '0'),
}

HARNESS = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE_SIZE 65536UL
#define __force
#define GFP_ATOMIC 0
#define pr_err(...) do { } while (0)

typedef uint64_t phys_addr_t;
struct trans_pgd_info {
	void *(*trans_alloc_page)(void *arg);
	void *trans_alloc_arg;
};

/* Three views of the memory: image mapping, linear map, "physical" numbers. */
#define PHYS_IMAGE 0x10000000UL
#define PHYS_SAFE  0x20000000UL
static unsigned char *image, *linear, *safe;
typedef unsigned char exit_page_t[PAGE_SIZE];
#define hibernate_exit_page (*(exit_page_t *)image)
#define lm_alias(x) ((void *)((unsigned char *)(x) - image + linear))

static bool confined;
static int swapper_pg_dir;
static struct { uint64_t ttbr1_el1; } resume_hdr;
static void *cleaned, *idmapped;
static int installed;

static bool execmem_confine_active(void) { return confined; }
static uint64_t __pa_symbol(int sym) { return 0x77000 + sym; }
static void *get_safe_page(int gfp) { return safe; }
static void *hibernate_page_alloc(void *arg) { return safe; }
static void caches_clean_inval_pou(unsigned long start, unsigned long end)
{
	cleaned = (void *)start;
}

/* Only linear map addresses have a physical one, as with CONFIG_DEBUG_VIRTUAL. */
static phys_addr_t virt_to_phys(void *p)
{
	unsigned char *c = p;

	if (c >= linear && c < linear + PAGE_SIZE)
		return PHYS_IMAGE + (c - linear);
	if (c >= safe && c < safe + PAGE_SIZE)
		return PHYS_SAFE + (c - safe);
	return 0;
}

static int trans_pgd_idmap_page(struct trans_pgd_info *info, phys_addr_t *ttbr0,
				unsigned long *t0sz, void *page)
{
	idmapped = page;
	*ttbr0 = 1;
	*t0sz = 16;
	return 0;
}

static void cpu_install_ttbr0(phys_addr_t ttbr0, unsigned long t0sz)
{
	installed++;
}

@FUNCTION@

#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(void)
{
	static unsigned char code[512];
	phys_addr_t phys = 0;
	int fd = memfd_create("page", 0);

	memset(code, 0xa5, sizeof(code));
	CHECK(fd >= 0 && !ftruncate(fd, PAGE_SIZE));
	image = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	linear = mmap(NULL, PAGE_SIZE, PROT_NONE, MAP_SHARED, fd, 0);
	safe = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(image != MAP_FAILED && linear != MAP_FAILED && safe != MAP_FAILED);

	/* No execute window: any safe page will do. */
	CHECK(!create_safe_exec_page(code, sizeof(code), &phys));
	CHECK(phys == PHYS_SAFE && idmapped == safe && cleaned == safe);
	CHECK(!memcmp(safe, code, sizeof(code)) && !image[0] && installed == 1);

	/* Execute window: the page of the image, written where it is mapped. */
	confined = true;
	resume_hdr.ttbr1_el1 = __pa_symbol(swapper_pg_dir);
	memset(safe, 0, PAGE_SIZE);
	CHECK(!create_safe_exec_page(code, sizeof(code), &phys));
	CHECK(phys == PHYS_IMAGE && virt_to_phys(idmapped) == PHYS_IMAGE);
	CHECK(cleaned == image && !memcmp(image, code, sizeof(code)));
	CHECK(!safe[0] && installed == 2);

	/* Code that doesn't fit, or an image from another physical address. */
	CHECK(create_safe_exec_page(code, PAGE_SIZE + 1, &phys) == -EINVAL);
	resume_hdr.ttbr1_el1++;
	CHECK(create_safe_exec_page(code, sizeof(code), &phys) == -EINVAL);
	CHECK(installed == 2);
	return 0;
}
'''


def function(source):
    match = re.search(r'^static int create_safe_exec_page\(.*?^}\n', source, re.S | re.M)
    if not match:
        raise SystemExit(f'{SOURCE}: create_safe_exec_page() not found')
    return match.group(0)


def run(body, cc, directory):
    source = Path(directory) / 'test.c'
    binary = Path(directory) / 'test'
    source.write_text(HARNESS.replace('@FUNCTION@', body))
    subprocess.run([cc, '-std=gnu11', '-Wall', '-Wno-unused-parameter', '-Wno-unused-function',
                    '-O1', '-o', binary, source], check=True)
    return subprocess.run([binary], capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--source', type=Path, default=ROOT / SOURCE)
    args = parser.parse_args()
    body = function(args.source.read_text())

    with tempfile.TemporaryDirectory() as directory:
        result = run(body, args.cc, directory)
        if result.returncode:
            raise SystemExit(f'FAIL: rc {result.returncode} {result.stdout.strip()}')
        for name, (old, new) in MUTATIONS.items():
            if body.count(old) != 1:
                raise SystemExit(f'FAIL: mutation {name}: {body.count(old)} matches')
            if not run(body.replace(old, new), args.cc, directory).returncode:
                raise SystemExit(f'FAIL: mutation {name} not noticed')
    print(f'PASS: exit page, {len(MUTATIONS)} broken variants noticed')


if __name__ == '__main__':
    main()
