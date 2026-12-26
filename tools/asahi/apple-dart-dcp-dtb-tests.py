#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check DCP and PIODMA DMA windows in every Apple board tree, including disabled routes."""
import argparse
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

# python3 -I, as run-host-tests.py runs it, leaves this directory off sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from apple_dart_source import dart_source  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
DTS = ROOT / 'arch/arm64/boot/dts/apple'
DART = runpy.run_path(str(Path(__file__).with_name('apple-dart-tlb-stall-tests.py')))
FUNCTIONS = ('apple_dart_validate_dma_window', 'apple_dart_piodma_window',
             'apple_dart_parse_dma_window', 'apple_dart_iova_to_dva')

# Keep the actual specifiers and provider properties separate. The OF calls
# below operate on the single phandle already resolved by Tree.iommus().
SHIM = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64, dma_addr_t;
#define SZ_64G (1ULL << 36)
#define DMA_BIT_MASK(n) ((1ULL << (n)) - 1)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define IS_ALIGNED(v, n) (!((v) & ((n) - 1)))
#define check_add_overflow __builtin_add_overflow
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define dev_err(dev, ...) ((void)(dev))
#define __free(type)
enum { IOMMU_DOMAIN_DMA = 1, IOMMU_DOMAIN_DMA_FQ };

struct of_phandle_args {
	struct device_node *np;
	unsigned int args_count, args[5];
};
struct device_node {
	const char *name;
	struct device_node *parent;
	struct of_phandle_args stream;
	u64 *range;
};
struct device { struct device_node *of_node; };
struct apple_dart {
	bool locked;
	unsigned int ias, pgsize;
	u64 dma_min, dma_max, dma_offset;
};
struct apple_dart_domain {
	struct { struct apple_dart *dart; } stream_maps[1];
	struct { int type; struct { u64 aperture_start; } geometry; } domain;
	u64 dma_offset, mask;
};

#define of_get_parent(n) ((n)->parent)
#define of_node_put(n) ((void)(n))
#define of_node_name_eq(n, s) ((n) && !strcmp((n)->name, s))
static int of_count_phandle_with_args(struct device_node *np, const char *prop, const char *cells)
{
	assert(!strcmp(prop, "iommus") && !strcmp(cells, "#iommu-cells"));
	return np->stream.np ? 1 : 0;
}

static int of_parse_phandle_with_args(struct device_node *np, const char *prop, const char *cells,
				      int index, struct of_phandle_args *out)
{
	assert(!index && of_count_phandle_with_args(np, prop, cells) == 1);
	*out = np->stream;
	return 0;
}

static bool of_property_present(struct device_node *np, const char *prop)
{
	assert(!strcmp(prop, "apple,dma-range"));
	return np->range != NULL;
}

static int of_property_read_u64_array(struct device_node *np, const char *prop, u64 *out, int n)
{
	assert(n == 2);
	if (!of_property_present(np, prop))
		return -EINVAL;
	memcpy(out, np->range, sizeof(u64) * n);
	return 0;
}
'''

TEST = r'''
struct window {
	u64 start, end;
};

static struct window parse(struct device_node *node)
{
	struct of_phandle_args *args = &node->stream;
	struct device dev = { .of_node = node };
	struct apple_dart dart = {
		.locked = true, .ias = 42, .pgsize = 16384, .dma_max = DMA_BIT_MASK(42),
	};
	struct window w;
	u64 *range = args->np->range;

	if (range) {
		dart.dma_min = range[0];
		assert(!apple_dart_validate_dma_window(&dev, &dart, range[0], range[1],
						       &dart.dma_max));
	}
	assert(!apple_dart_parse_dma_window(&dev, &dart, args, &w.start, &w.end));
	return w;
}

static void translate(struct window w, struct window shared)
{
	/*
	 * Model a locked 36-bit walk on a wider DART for a single slice.
	 * Windows spanning multiple slices need a full-width walk. There
	 * are then no translated prefix bits outside the page table.
	 */
	struct apple_dart dart = { .ias = 42 };
	struct apple_dart_domain dd = {
		.stream_maps[0].dart = &dart,
		.domain.geometry.aperture_start = w.start,
		.mask = (w.start ^ w.end) < SZ_64G ? SZ_64G - 1 : DMA_BIT_MASK(42),
	};
	u64 dva, probes[] = { 0x1ea0000, shared.start, shared.end & ~0x3fffULL };

	for (int type = IOMMU_DOMAIN_DMA; type <= IOMMU_DOMAIN_DMA_FQ; type++) {
		dd.domain.type = type;
		for (unsigned int i = 0; i < ARRAY_SIZE(probes); i++) {
			assert(!apple_dart_iova_to_dva(&dd, probes[i], &dva));
			assert(dva == (probes[i] & dd.mask));
		}
		/* Above IAS the hardware truncates. Within it, only the
		 * selected prefix and table-relative addresses may alias.
		 */
		assert(!apple_dart_iova_to_dva(&dd, shared.start | (1ULL << dart.ias), &dva));
		assert(dva == (shared.start & dd.mask));
		for (u64 prefix = dd.mask + 1; prefix <= DMA_BIT_MASK(dart.ias);
		     prefix += dd.mask + 1) {
			if (prefix != (w.start & ~dd.mask))
				assert(apple_dart_iova_to_dva(&dd, prefix | 0x4000, &dva) == -ERANGE);
		}
	}
}

static void check(struct of_phandle_args src, struct of_phandle_args dst, bool inherit)
{
	struct device_node dcp = { .name = "dcp", .stream = src };
	struct device_node pio = { .name = "piodma", .parent = &dcp, .stream = dst };
	struct window a = parse(&dcp), b = parse(&pio), legacy;

	if (src.np->range) {
		assert(a.start == src.np->range[0] && a.end - a.start + 1 == src.np->range[1]);
		assert(b.start == dst.np->range[0] && b.end - b.start + 1 == dst.np->range[1]);
	}

	/* Some low DCP windows are a subset of the display window. */
	assert(a.start >= b.start && a.end <= b.end);
	if (a.start >= SZ_64G)
		assert(a.start == b.start && a.end == b.end);
	translate(a, a);
	translate(b, a);

	/* Pre-update boot trees can lack just the PIODMA provider range. */
	dst.np->range = NULL;
	legacy = parse(&pio);
	if (inherit)
		assert(legacy.start == a.start && legacy.end == a.end);
	else if (dst.args_count == 5)
		assert(legacy.start == b.start && legacy.end == b.end);
	else
		assert(!legacy.start && legacy.end == DMA_BIT_MASK(42));
	translate(legacy, a);
}

int main(void)
{
/* PAIRS */
	return 0;
}
'''


def stream(tree, node):
    (provider, args), = tree.iommus(node)
    assert len(args) in (1, 5) and any('dart' in c for c in tree.compatible(provider))
    assert 'apple,dma-range' not in tree.props[node], 'unexpected consumer window'
    prop = 'NULL'
    if 'apple,dma-range' in tree.props[provider]:
        a, b, c, d = tree.words(provider, 'apple,dma-range')
        prop = f'(u64[]){{{a << 32 | b}ULL, {c << 32 | d}ULL}}'
    cells = ', '.join(map(str, args))
    spec = f'(struct of_phandle_args){{&(struct device_node){{.range = {prop}}}, {len(args)}, {{{cells}}}}}'
    return provider, spec


def pairs(tree, source):
    for n, path in enumerate(tree.paths):
        name = path.rsplit('/', 1)[-1].split('@')[0]
        if name != 'dcp' and not any(c.endswith((',dcp', ',dcpext', '-dcp', '-dcpext'))
                                     for c in tree.compatible(n)):
            continue
        label = f'{source.name} {path}'
        children = [i for i, parent in enumerate(tree.parents) if parent == n
                    and tree.paths[i].rsplit('/', 1)[-1].split('@')[0] == 'piodma']
        if not children:
            assert tree.props[n].get('status') == b'disabled\0', f'{label}: missing piodma'
            continue
        assert name == 'dcp', f'{label}: legacy lookup requires a dcp parent'
        child, = children
        try:
            src, dcp = stream(tree, n)
            dst, pio = stream(tree, child)
        except (AssertionError, StopIteration, ValueError) as error:
            raise ValueError(f'{label}: invalid DART specifier or range') from error
        assert src != dst, f'{label}: same DART'
        prop = 'apple,dma-range'
        assert (prop in tree.props[src]) == (prop in tree.props[dst]), f'{label}: missing {prop}'
        if prop not in tree.props[src] and tree.words(src, '#iommu-cells') == (1,):
            assert tree.props[n].get('status') == b'disabled\0', f'{label}: no window'
        assert tree.words(src, '#iommu-cells') == tree.words(dst, '#iommu-cells'), label
        # Only a complete, aligned 36-bit high window can be inherited.
        cells = tree.words(src, prop)
        inherit = bool(cells and cells[:2] != (0, 0) and cells[2:] == (16, 0))
        yield label, dcp, pio, inherit


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dtc', required=True, help='kernel scripts/dtc/dtc')
    args = parser.parse_args()
    driver = dart_source()
    functions = '\n'.join(DART['function'](driver, name) for name in FUNCTIONS)
    boards = sorted(DTS.glob('*.dts'))
    rows = []
    inherited = paired = 0
    with tempfile.TemporaryDirectory() as tmp:
        for source in boards:
            tree = DART['build_tree'](args.dtc, tmp, source)
            routes = list(pairs(tree, source))
            paired += bool(routes)
            for label, dcp, pio, inherit in routes:
                rows.append(f'\tfprintf(stderr, "%s\\n", {json.dumps(label)});\n'
                            f'\tcheck({dcp}, {pio}, {int(inherit)});')
                inherited += inherit
        assert inherited, 'no legacy fallback exercised'
        src, binary = Path(tmp) / 'test.c', Path(tmp) / 'test'
        src.write_text(SHIM + functions + TEST.replace('/* PAIRS */', '\n'.join(rows)))
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(src),
                        '-o', str(binary)], check=True)
        run = subprocess.run([binary], stderr=subprocess.PIPE, text=True)
        if run.returncode:
            raise SystemExit('\n'.join(run.stderr.splitlines()[-2:]))
    print(f'PASS {len(boards)} DTBs, {len(rows)} DCP/PIODMA pairs on {paired} boards, '
          f'{inherited} inherited windows')


if __name__ == '__main__':
    main()
