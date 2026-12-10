#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Check the USB-C display processor's power gate before its restart after a restore.

dcp_hib_ext27_powered() is compiled from drivers/gpu/drm/apple/dcp.c with mocks and
run on CPU power words: on (actual 0xf), auto-enabled with a target of on (the boot
loader's hand-off, actual 4 or 0 while the CPU waits in WFI), and the ones a
powered-down processor shows (target 0, manual clock gate, parent off). It must
read only the power word. The restart work must run the gate before it reads any
register of the processor (dcp_hib_log_coproc(), the RUN check) or its DARTs.

--mutation always-on makes the gate pass everything and must fail.
"""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DCP = ROOT / 'drivers/gpu/drm/apple/dcp.c'


def function(src, name):
    m = re.search(r'^static [^\n;]*\b' + re.escape(name) + r'\([^;{]*\)\n\{', src, re.M)
    if not m:
        raise SystemExit(f'{name} not found')
    i, depth = src.index('{', m.start()), 0
    for j in range(i, len(src)):
        depth += {'{': 1, '}': -1}.get(src[j], 0)
        if depth == 0:
            return src[m.start():j + 1]
    raise SystemExit(f'{name}: unbalanced braces')


PRELUDE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t u32;
#define __iomem
#define BIT(n) (1u << (n))
#define GENMASK(h, l) (((~0u) << (l)) & (~0u >> (31 - (h))))
#define FIELD_GET(m, v) (((v) & (m)) / ((m) & ~((m) << 1)))
#define dev_info(dev, ...) ((void)0)
struct dcp_s2r_layout { unsigned int disp_cpu; };
struct apple_dcp { void *dev; };
static const struct dcp_s2r_layout layout = { .disp_cpu = 0x10 };
static u32 word, reads, map_ret;
static unsigned char block[0x20];
static const struct dcp_s2r_layout *dcp_s2r_layout(struct apple_dcp *dcp) { return &layout; }
static int dcp_s2r_map_power(struct apple_dcp *dcp, void __iomem **ps, void __iomem **pwrgate,
                             void __iomem **pmc)
{
    *ps = map_ret ? NULL : block;
    *pwrgate = *pmc = NULL;
    return map_ret;
}
static void dcp_s2r_unmap_power(struct apple_dcp *dcp, void __iomem *ps, void __iomem *pwrgate,
                                void __iomem *pmc) {}
static u32 readl(void __iomem *addr)
{
    assert((unsigned char *)addr == block + layout.disp_cpu);
    reads++;
    return word;
}
'''

MAIN = r'''
static int gate(u32 w)
{
    struct apple_dcp dcp = { 0 };

    word = w;
    reads = 0;
    map_ret = 0;
    return dcp_hib_ext27_powered(&dcp);
}

int main(void)
{
    struct apple_dcp dcp = { 0 };

    assert(gate(0x1404024f) == 0 && reads == 1); /* J815 hand-off: auto-enable, target on, actual 4 */
    assert(gate(0x1000000f) == 0);               /* auto-enable, CPU in WFI: actual 0 */
    assert(gate(0x000000ff) == 0);               /* manual, on */
    assert(gate(0x00000300) == -ENXIO);          /* idle power-down: target 0, actual 0 */
    assert(gate(0x10000000) == -ENXIO);          /* auto-enable with a target of off */
    assert(gate(0x00000044) == -ENXIO);          /* manual clock gate */
    assert(gate(0x100008ff) == -ENXIO);          /* parent off */
    map_ret = -ENODEV;
    reads = 0;
    assert(dcp_hib_ext27_powered(&dcp) == -ENODEV && reads == 0);
    puts("PASS dcp_hib_ext27_powered");
    return 0;
}
'''


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cc', default='cc')
    ap.add_argument('--mutation', choices=['always-on'])
    args = ap.parse_args()

    src = DCP.read_text()
    body = function(src, 'dcp_hib_ext27_powered')
    if args.mutation == 'always-on':
        body = body.replace('\tif (ret)\n\t\treturn ret;\n\tif (', '\tif (ret)\n\t\treturn ret;\n\tif (1 || (', 1).replace('DCP_PS_ACTIVE)))\n\t\treturn 0;', 'DCP_PS_ACTIVE))))\n\t\treturn 0;', 1)
    # The power-word field names the function uses, as dcp.c defines them.
    fields = ''.join(m.group(0) + '\n' for m in re.finditer(
        r'^#define DCP_PS_(AUTO_ENABLE|BUSY|ACTUAL|TARGET|ACTIVE)\b.*$', src, re.M))

    work = function(src, 'dcp_hib_restore_work')
    gate_at = work.find('dcp_hib_ext27_powered(dcp)')
    for later in ('dcp_hib_log_coproc(', 'dcp_hib_darts(dcp, false)', 'dcp_hib_ext27_open_darts(',
                  'APPLE_DCP_COPROC_CPU_CONTROL'):
        at = work.find(later)
        assert gate_at >= 0 and 0 <= gate_at < at, f'restart reads {later} before the power gate'

    with tempfile.TemporaryDirectory(prefix='dcp-ext27-pwr-') as d:
        c, exe = Path(d) / 't.c', Path(d) / 't'
        c.write_text(PRELUDE + fields + body + MAIN)
        subprocess.run([args.cc, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', str(c), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        print(res.stdout + res.stderr, end='')
        return res.returncode


if __name__ == '__main__':
    sys.exit(main())
