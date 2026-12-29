#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Check the USB-C display processor's power gate before its restart after a restore.

dcp_hib_ext27_powered() is compiled from drivers/gpu/drm/apple/dcp.c with mocks and
run on CPU power words: on (actual 0xf), auto-enabled with a target of on (the boot
loader's hand-off, actual 4 or 0 while the CPU waits in WFI), and the ones a
powered-down processor shows (target 0, manual clock gate, parent off). It must
read only the power word. The restart work must run the gate before it reads any
register of the processor (dcp_hib_log_coproc(), the RUN check) or its DARTs.
The image may have the processor idle off, with the display domains powered off,
the firmware stopped and the link work paused. dcp_hib_ext27_power_reset() takes all
of that back before the new firmware's first message, so that its endpoints and link
work are not refused, and leaves the idle state closed until the session is up. After
a successful restart, suspend must work even before the first idle timer fires.

--mutation always-on makes the gate pass everything and must fail.
--mutation stale-idle-power, stale-fw-down and stale-paused each keep one part of the
image's old power state, and late-reset takes it back after the start: all must fail.
"""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

STALE = {
    'stale-idle-power': '\tdcp->ext_idle_power = DCP_EXT_POWER_ON;\n',
    'stale-fw-down': '\tWRITE_ONCE(dcp->s2r_fw_down, false);\n',
    'stale-paused': '\tscoped_guard(mutex, &dcp->hpd_mutex)\n\t\tWRITE_ONCE(dcp->ext_idle_paused, false);\n',
}

ROOT = Path(__file__).resolve().parents[2]
DCP = ROOT / 'drivers/gpu/drm/apple/dcp.c'


def function(src, name):
    m = re.search(r'^(?:static )?[a-z][^\n;]*\b' + re.escape(name) + r'\([^;{]*\)\n\{', src, re.M)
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
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define scoped_guard(kind, lock) for (bool once = true; once; once = false)
#define guard(kind) (void)
#define lockdep_assert_held(lock) ((void)(lock))
struct dcp_s2r_layout { unsigned int disp_cpu; };
enum power { DCP_EXT_POWER_ON, DCP_EXT_POWER_OFF, DCP_EXT_POWER_UNCERTAIN };
struct apple_dcp {
    void *dev;
    struct { bool external_processor; } hw;
    enum power ext_idle_power;
    enum idle { DCP_EXT_IDLE_ON, DCP_EXT_IDLE_OFF, DCP_EXT_IDLE_FAILED, DCP_EXT_IDLE_CLOSED } ext_idle_state;
    enum { DCP_HIB_NONE, DCP_HIB_RESTARTING } hib_phase;
    int ext_idle_lock, hpd_mutex, ext_idle_wq, ext_idle_err;
    bool ext_idle_initialized, ext_idle_domains_off, ext_idle_paused, ext_idle_armed;
    bool t6041_ext_idle, ext_idle_v27, ext_idle_disp_saved;
    bool s2r_domains_up, s2r_pmc_off, s2r_pmc_restore, s2r_fw_down;
};
static void dcp_pmc_forget(struct apple_dcp *dcp) {}
static void iomfb_pause_presentation(struct apple_dcp *dcp, bool pause) {}
static void dcp_ext_idle_kick(struct apple_dcp *dcp) { dcp->ext_idle_armed = true; }
static void cancel_delayed_work_sync(int *work) {}
static int dcp_ext_idle_wake_locked(struct apple_dcp *dcp) { return -EINVAL; }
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

static void restart_then_suspend(enum power saved)
{
    struct apple_dcp dcp = {
        .ext_idle_initialized = true,
        .ext_idle_state = DCP_EXT_IDLE_CLOSED,
        .ext_idle_power = saved,
        .ext_idle_domains_off = true,
        .ext_idle_v27 = true,
        .ext_idle_paused = true,
        .s2r_fw_down = true,
        .hib_phase = DCP_HIB_RESTARTING,
    };

    dcp_hib_ext27_power_reset(&dcp);
    /* What the new session's endpoints and link work check. */
    assert(!dcp.s2r_fw_down && !dcp.ext_idle_paused && !dcp.ext_idle_v27);
    assert(!dcp.ext_idle_domains_off && dcp.ext_idle_power == DCP_EXT_POWER_ON);
    /* No idle wake or power-down before the session is up. */
    assert(dcp.ext_idle_state == DCP_EXT_IDLE_CLOSED && !dcp.ext_idle_armed);
    assert(dcp.hib_phase == DCP_HIB_RESTARTING);

    dcp_hib_ext27_idle_open(&dcp);
    assert(dcp.ext_idle_state == DCP_EXT_IDLE_ON && dcp.ext_idle_armed);
    assert(!dcp.ext_idle_paused && !dcp.s2r_fw_down && dcp.hib_phase == DCP_HIB_NONE);
    assert(dcp_ext_idle_suspend(&dcp) == 0);
    assert(!dcp.ext_idle_armed && !dcp.ext_idle_domains_off && dcp.ext_idle_power == DCP_EXT_POWER_ON);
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
    restart_then_suspend(DCP_EXT_POWER_OFF);
    restart_then_suspend(DCP_EXT_POWER_UNCERTAIN);
    puts("PASS dcp_hib_ext27_idle_open followed by suspend");
    return 0;
}
'''


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cc', default='cc')
    ap.add_argument('--mutation', choices=['always-on', 'late-reset', *STALE])
    args = ap.parse_args()

    src = DCP.read_text()
    body = function(src, 'dcp_hib_ext27_powered')
    reset = function(src, 'dcp_hib_ext27_power_reset')
    if args.mutation in STALE:
        assert reset.count(STALE[args.mutation]) == 1
        reset = reset.replace(STALE[args.mutation], '')
    reopen = reset + '\n' + function(src, 'dcp_hib_ext27_idle_open')
    suspend = '\n'.join(function(src, name) for name in (
        'dcp_ext_idle_failed_dark_locked', 'dcp_v27_ext_idle_dark_locked',
        'dcp_ext_idle_suspend_v27', 'dcp_ext_idle_suspend'))
    if args.mutation == 'always-on':
        body = body.replace('\tif (ret)\n\t\treturn ret;\n\tif (',
                            '\tif (ret)\n\t\treturn ret;\n\tif (1 || (', 1)
        body = body.replace('DCP_PS_ACTIVE)))\n\t\treturn 0;', 'DCP_PS_ACTIVE))))\n\t\treturn 0;', 1)
    # The power-word field names the function uses, as dcp.c defines them.
    fields = ''.join(m.group(0) + '\n' for m in re.finditer(
        r'^#define DCP_PS_(AUTO_ENABLE|BUSY|ACTUAL|TARGET|ACTIVE)\b.*$', src, re.M))

    work = function(src, 'dcp_hib_restore_work')
    gate_at = work.find('dcp_hib_ext27_powered(dcp)')
    for later in ('dcp_hib_log_coproc(', 'dcp_hib_darts(dcp, false)', 'dcp_hib_ext27_open_darts(',
                  'APPLE_DCP_COPROC_CPU_CONTROL'):
        at = work.find(later)
        assert gate_at >= 0 and 0 <= gate_at < at, f'restart reads {later} before the power gate'

    # Once the DARTs are open, before the firmware can be heard.
    call = '\t\tdcp_hib_ext27_power_reset(dcp);\n'
    assert work.count(call) == 1
    if args.mutation == 'late-reset':
        work = work.replace(call, '') + call
    order = [work.find(step) for step in ('dcp_hib_ext27_open_darts(', call, 'apple_rtkit_reinit(',
                                          'apple_rtkit_resume_rx(', 'dcp_start(',
                                          'dcp_hib_ext27_link_work(', 'dcp_hib_ext27_idle_open(')]
    if -1 in order or order != sorted(order):
        sys.exit(f'AssertionError: the power state is reset before the restart: {order}')

    with tempfile.TemporaryDirectory(prefix='dcp-ext27-pwr-') as d:
        c, exe = Path(d) / 't.c', Path(d) / 't'
        c.write_text('\n'.join((PRELUDE, fields, body, reopen, suspend, MAIN)))
        subprocess.run([args.cc, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', str(c), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        print(res.stdout + res.stderr, end='')
        return res.returncode


if __name__ == '__main__':
    sys.exit(main())
