#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run a USB-C display processor on firmware 27 through a hibernation.

The hibernation callbacks of drivers/gpu/drm/apple/dcp.c and the PMP request of
dcp-fabric-pm.c are compiled with a model of what they stop and hold: the mailbox
interrupt, the link work, the HDMI HPD interrupt and the idle power-down. The image
is a copy of the processor's state at .freeze.

- From .freeze on, the mailbox interrupt is off and nothing that would wait for an
  answer of the firmware can run, with the processor on or idle off.
- A processor that is idle off stays off through the image write, whichever path
  powered it down: the firmware-27 idle transport (ext_idle_v27) or the RTKit sleep
  stop of T8142's dcpext, which leaves that flag clear. In a loading kernel, one that
  dcp_hib_load_ext_idle_off() has just powered down stays down as well.
- .restore of an external processor that never started its firmware runs the DART
  restore that .freeze deferred, as .thaw does, before its resume.
- .thaw, a failed power-off and an in-place test_resume give all of it back.
- In the restored kernel, the old session is dropped at restore_early, before a Type-C
  port controller's .restore, without reading a register: the loading kernel may have
  powered the processor down.
- The PMP request asserted at .freeze may idle again once the link work runs.

Each mutation removes one of these and must fail.
"""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
APPLE = ROOT / 'drivers/gpu/drm/apple'

EDR_STOP = '\tdcp_edr_tick_stop(dcp);\n'
HOLD_IDLE = ('\tscoped_guard(mutex, &dcp->ext_idle_lock)\n\t\tdcp->ext_idle_armed = false;\n'
             '\tcancel_delayed_work_sync(&dcp->ext_idle_wq);\n' + EDR_STOP)
MUTATIONS = {
    'no-hold': ('\t} else if (dcp_hib_can_restart_ext27(dcp)) {\n\t\tdcp_hib_hold_ext27(dcp);\n', ''),
    'link-work-left': ('\tdcp_hib_stop_ext_link_work(dcp);\n' + HOLD_IDLE, HOLD_IDLE),
    'idle-timer-left': (HOLD_IDLE, EDR_STOP),
    'idle-still-armed': (HOLD_IDLE, '\tcancel_delayed_work_sync(&dcp->ext_idle_wq);\n' + EDR_STOP),
    'wake-for-image': (HOLD_IDLE, '\tdcp_ext_idle_suspend_v27(dcp, true);\n' + EDR_STOP),
    'wake-while-held': ('\t\tif (READ_ONCE(dcp->hib_rx_held))\n\t\t\treturn -EBUSY;\n', ''),
    'no-early': ('(!ext27 && (!dcp_hib_is_ext(dcp) || !dcp_hib_can_restart(dcp)))',
                 '!dcp_hib_is_ext(dcp) || !dcp_hib_can_restart(dcp)'),
    'read-early': ('\tif (ext27)\n\t\tdcp_hib_ext27_close(dcp);\n\telse\n\t\tdcp_hib_log_coproc(dcp, "entry");\n',
                   '\tif (ext27)\n\t\tdcp_hib_ext27_close(dcp);\n\tdcp_hib_log_coproc(dcp, "entry");\n'),
    'no-pmp-resume': ('\t\tdcp_hib_release_dma(dcp);\n\t\tdcp_fabric_pmp_resume(dcp);\n',
                      '\t\tdcp_hib_release_dma(dcp);\n'),
    'external-dart-deferred': ('\t\tdcp_hib_darts(dcp, false);\n\t\treturn dcp_platform_resume(dev);\n',
                               '\t\treturn dcp_platform_resume(dev);\n'),
    'no-thaw': ('\tif (dcp_hib_can_restart_ext27(dcp))\n\t\tdcp_hib_thaw_ext27(dcp);\n', ''),
}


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
#include <string.h>
typedef uint32_t u32;
#define __iomem
#define dev_info(dev, ...) ((void)(dev))
#define dev_dbg(dev, ...) ((void)(dev))
#define dev_warn(dev, ...) (warnings++, (void)(dev))
#define dev_err(dev, ...) (errors++, (void)(dev))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define scoped_guard(kind, lock) for (bool once = true; once; once = false)
#define guard(kind) (void)
#define lockdep_assert_held(lock) ((void)(lock))
#define IS_ERR_OR_NULL(p) (!(p))
#define IS_ENABLED(x) 1
#define msecs_to_jiffies(x) (x)
#define jiffies 0
#define WARN_ON(x) assert(!(x))
#define atomic_inc(p) (++*(p))
enum { DCP_FIRMWARE_V_13_5 = 1, DCP_FIRMWARE_V_26_6_DESKTOP, DCP_FIRMWARE_V_27_0 };
enum { DCP_EXT_POWER_ON, DCP_EXT_POWER_OFF };
enum { DCP_EXT_IDLE_CLOSED, DCP_EXT_IDLE_ON, DCP_EXT_IDLE_STOPPING, DCP_EXT_IDLE_OFF, DCP_EXT_IDLE_FAILED };
enum { DCP_HIB_NONE, DCP_HIB_QUIESCED, DCP_HIB_RESTARTING, DCP_HIB_FAILED };
enum { DCP_PMP_UNKNOWN, DCP_PMP_ASSERTED, DCP_PMP_WITHDRAWN };
#define DCP_PMP_IDLE_MS 5000
#define DCP_EXT_IDLE_OFF_DELAY_MS 5000
struct work { int disabled; bool pending; };
struct device { void *drvdata; };
struct apple_dcp {
    struct device *dev;
    struct { bool adopt_live_session, external_processor, s2r_disp_dart_with_dcp, hib_restart_13_5; } hw;
    int fw_compat, hib_phase, ext_idle_state, ext_idle_power, ext_idle_err, ext_idle_audio_users;
    void *desktop, *rtk, *coproc_reg, *shmem, *secure_rtk, *pmp_req_entry;
    bool dcpext, external, rtkit_adopted, v27_methods, retain_dma, crashed, ext_dead, ext_relinking;
    bool ext_idle_initialized, ext_idle_armed, ext_idle_domains_off, ext_idle_v27, t6041_ext_idle;
    bool ext_idle_unsupported, s2r_fw_down, rx_held, secure_answered;
    bool hib_rx_held, hib_poweroff_entered, hib_typec_disabled, hib_irq_disabled;
    bool hib_ext_start_pending, hib_ext_idle_pending;
    int ext_idle_lock, hpd_mutex, pmp_req_lock, pmp_req_state, pmp_req_asserted, hdmi_hpd_irq;
    struct work ext_idle_wq, swap_watchdog_wq, pmp_req_wq, typec_wq;
    /* The model: interrupts as disable depths, and what was done. */
    int rx_depth, hpd_depth, quiesced, dma_released;
    bool darts_deferred;
};
static int warnings, errors, cold, register_ret, firmware_calls, register_reads, awake_path;
static int loading, external_resumed;
static int dcp_hib_ext_starting, dcp_hib_ext_idle, system_dfl_wq, system_freezable_wq, dcp_t6041_down;
static void *dev_get_drvdata(struct device *dev) { return dev->drvdata; }
static void device_set_wakeup_path(struct device *dev) { awake_path++; }
static bool pm_hibernate_restored_cold(void) { return cold; }
static void cancel_delayed_work_sync(struct work *w) { w->pending = false; }
static void cancel_delayed_work(struct work *w) { w->pending = false; }
static void mod_delayed_work(int wq, struct work *w, int delay) { if (!w->disabled) w->pending = true; }
static void disable_delayed_work_sync(struct work *w) { w->disabled++; w->pending = false; }
static void enable_delayed_work(struct work *w) { assert(w->disabled > 0); w->disabled--; }
/* The mailbox: a hold is a disable depth of its interrupt, no register is touched. */
static struct apple_dcp *live;
static void apple_rtkit_hold_rx(void *rtk) { live->rx_depth++; }
static void apple_rtkit_flush_rx(void *rtk) { assert(live->rx_depth > 0); }
static void apple_rtkit_resume_rx(void *rtk) { assert(live->rx_depth > 0); live->rx_depth--; }
static void disable_irq(int irq) { live->hpd_depth++; }
static void enable_irq(int irq) { assert(live->hpd_depth > 0); live->hpd_depth--; }
static const int dcp_resume_ops;
static void dcp_fabric_run_resume(const int *ops, struct apple_dcp *dcp) { enable_irq(dcp->hdmi_hpd_irq); }
static void dcp_fabric_hdmi_converter_idle(struct apple_dcp *dcp) {}
/* An idle wake boots the firmware and waits for it: it needs the mailbox. */
static int dcp_ext_idle_wake_locked(struct apple_dcp *dcp)
{
    firmware_calls++;
    dcp->ext_idle_state = dcp->rx_depth ? DCP_EXT_IDLE_FAILED : DCP_EXT_IDLE_ON;
    return dcp->rx_depth ? -ETIMEDOUT : 0;
}
static bool dcp_ext_idle_failed_dark_locked(struct apple_dcp *dcp) { return false; }
static bool dcp_ext_idle_capable(struct apple_dcp *dcp) { return dcp->ext_idle_initialized; }
static bool dcp_has_panel(struct apple_dcp *dcp) { return !dcp->dcpext; }
static bool dcp_desktop_external(struct apple_dcp *dcp) { return dcp->desktop && dcp->dcpext; }
static bool dcp_s2r_13_5_is_ext(const struct apple_dcp *dcp) { return dcp->dcpext; }
static bool dcp_takeover_was_aborted(struct apple_dcp *dcp) { return false; }
static bool dcp_t6041_hib_capable(void) { return false; }
static bool dcp_13_5_dpms_capable(struct apple_dcp *dcp) { return false; }
static bool iomfb_is_m4(struct apple_dcp *dcp) { return false; }
static bool dcp_hib_busy(struct apple_dcp *dcp)
{ return dcp->hib_phase == DCP_HIB_QUIESCED || dcp->hib_phase == DCP_HIB_RESTARTING; }
static void dcp_drain_for_sleep(struct apple_dcp *dcp) {}
static void dcp_edr_tick_stop(struct apple_dcp *dcp) { assert(!dcp->hib_rx_held); }
static void dcp_secure_poll_stop(struct apple_dcp *dcp) {}
static void dcp_secure_poll_start(struct apple_dcp *dcp) {}
/* The loading kernel's power-down: T8142's idle path, by RTKit's sleep stop. */
static void dcp_hib_load_ext_idle_off(struct apple_dcp *dcp)
{
    if (!loading || dcp->ext_idle_state != DCP_EXT_IDLE_ON)
        return;
    dcp->ext_idle_armed = dcp->ext_idle_wq.pending = false;
    dcp->ext_idle_state = DCP_EXT_IDLE_OFF;
    dcp->ext_idle_power = DCP_EXT_POWER_OFF;
    dcp->ext_idle_domains_off = dcp->s2r_fw_down = true;
}
static void dcp_hib_darts(struct apple_dcp *dcp, bool defer) { dcp->darts_deferred = defer; }
static void dcp_hold_for_sleep(struct apple_dcp *dcp) { /* no panel: returns at once */ }
static void dcp_release_after_sleep(struct apple_dcp *dcp) { assert(!dcp->rx_held); }
/* Only the external processors' own callbacks run these. */
static int dcp_platform_suspend(struct device *dev)
{ return ((struct apple_dcp *)dev->drvdata)->external ? 0 : -EINVAL; }
static int dcp_platform_resume(struct device *dev)
{
    struct apple_dcp *dcp = dev->drvdata;

    if (!dcp->external)
        return -EINVAL;
    assert(!dcp->darts_deferred);
    external_resumed++;
    return 0;
}
static int dcp_hib_register(struct apple_dcp *dcp) { return register_ret; }
static void dcp_hib_quiesce(struct apple_dcp *dcp) { dcp->hib_phase = DCP_HIB_QUIESCED; dcp->quiesced++; }
static void dcp_hib_quiesce_ext(struct apple_dcp *dcp) { assert(0); }
static void dcp_hib_quiesce_ext27(struct apple_dcp *dcp) { dcp->quiesced++; }
static void dcp_hib_release_dma(struct apple_dcp *dcp) { dcp->dma_released++; }
static void dcp_hib_log_coproc(struct apple_dcp *dcp, const char *when) { register_reads++; }
static int dcp_pmp_write_locked(struct apple_dcp *dcp, bool on, const char *why)
{ dcp->pmp_req_state = on ? DCP_PMP_ASSERTED : DCP_PMP_WITHDRAWN; return 0; }
void dcp_ext_idle_kick(struct apple_dcp *dcp);
int dcp_ext_idle_suspend_v27(struct apple_dcp *dcp, bool keep_v27_dark);
int dcp_fabric_pmp_assert(struct apple_dcp *dcp, const char *why);
void dcp_fabric_pmp_stop(struct apple_dcp *dcp, const char *why);
void dcp_fabric_pmp_start(struct apple_dcp *dcp);
void dcp_fabric_pmp_resume(struct apple_dcp *dcp);
void dcp_fabric_pmp_idle(struct apple_dcp *dcp);
static void dcp_disable_typec_work(struct apple_dcp *dcp, bool release)
{ assert(!release); disable_delayed_work_sync(&dcp->typec_wq); dcp_fabric_pmp_stop(dcp, "work disabled"); }
static void dcp_enable_typec_work(struct apple_dcp *dcp)
{ enable_delayed_work(&dcp->typec_wq); dcp_fabric_pmp_start(dcp); }
'''

MAIN = r'''
static struct device device;
static int dummy;

/* Idle off by the firmware-27 idle transport, or by the RTKit sleep stop (T8142). */
enum kind { ON, OFF_V27, OFF_RTKIT };

static struct apple_dcp processor(enum kind kind)
{
    bool on = kind == ON;

    return (struct apple_dcp){
        .dev = &device,
        .hw = { .adopt_live_session = true, .external_processor = true },
        .fw_compat = DCP_FIRMWARE_V_27_0, .dcpext = true, .v27_methods = true,
        .rtk = &dummy, .coproc_reg = &dummy, .shmem = &dummy, .pmp_req_entry = &dummy,
        .retain_dma = true, .hdmi_hpd_irq = 7,
        .pmp_req_state = on ? DCP_PMP_ASSERTED : DCP_PMP_WITHDRAWN,
        .ext_idle_initialized = true,
        .ext_idle_state = on ? DCP_EXT_IDLE_ON : DCP_EXT_IDLE_OFF,
        .ext_idle_armed = on, .ext_idle_wq.pending = on,
        .ext_idle_domains_off = !on, .ext_idle_v27 = kind == OFF_V27, .s2r_fw_down = !on,
        .ext_idle_power = on ? DCP_EXT_POWER_ON : DCP_EXT_POWER_OFF,
    };
}

static void held(struct apple_dcp *dcp, bool on)
{
    int state = dcp->ext_idle_state;

    assert(dcp->hib_rx_held && dcp->rx_depth == 1);
    assert(dcp->typec_wq.disabled == 1 && dcp->hpd_depth == 1);
    assert(!dcp->ext_idle_wq.pending && !dcp->ext_idle_armed);
    assert(dcp->pmp_req_state == DCP_PMP_ASSERTED && !dcp->pmp_req_wq.pending);
    /* Neither woken for the image, nor by a plug that is reported meanwhile. */
    assert(state == (on ? DCP_EXT_IDLE_ON : DCP_EXT_IDLE_OFF));
    assert(dcp_ext_idle_wake(dcp) == (on ? 0 : -EBUSY));
    assert(dcp->ext_idle_state == state && firmware_calls == 0);
}

static void running(struct apple_dcp *dcp, bool on)
{
    assert(!dcp->hib_rx_held && dcp->rx_depth == 0 && dcp->hib_phase == DCP_HIB_NONE);
    assert(dcp->typec_wq.disabled == 0 && dcp->hpd_depth == 0);
    assert(!dcp->hib_typec_disabled && !dcp->hib_irq_disabled);
    assert(dcp->ext_idle_wq.pending == on && dcp->ext_idle_armed == on);
    assert(dcp->pmp_req_wq.disabled == 0 && dcp->pmp_req_wq.pending);
    assert(!dcp->crashed && !dcp->ext_dead && !dcp->quiesced);
}

static void boot(struct apple_dcp *dcp, bool restored_cold)
{
    live = dcp;
    device.drvdata = dcp;
    cold = restored_cold;
    loading = external_resumed = 0;
    warnings = errors = firmware_calls = register_reads = register_ret = 0;
}

static void hibernate(enum kind kind)
{
    struct apple_dcp dcp = processor(kind), image, off;
    bool on = kind == ON;

    boot(&dcp, false);
    assert(dcp_platform_freeze(&device) == 0);
    held(&dcp, on);
    image = dcp;
    assert(dcp_platform_thaw(&device) == 0);
    running(&dcp, on);
    assert(dcp_platform_poweroff(&device) == 0);
    held(&dcp, on);
    off = dcp;

    /* The power-off failed. */
    boot(&off, false);
    assert(dcp_platform_restore_early(&device) == 0 && dcp_platform_restore(&device) == 0);
    running(&off, on);

    /* test_resume: this kernel loaded its own image. */
    off = image;
    boot(&off, false);
    assert(dcp_platform_restore_early(&device) == 0 && dcp_platform_restore(&device) == 0);
    running(&off, on);

    /* Another boot loaded it. */
    off = image;
    boot(&off, true);
    assert(dcp_platform_restore_early(&device) == 0);
    assert(off.hib_phase == DCP_HIB_QUIESCED && off.quiesced == 2 && off.dma_released == 0);
    assert(off.ext_idle_state == DCP_EXT_IDLE_CLOSED && register_reads == 0 && warnings == 0);
    /* A port controller restored before it reports its mode. */
    assert(dcp_ext_idle_wake(&off) == -ENODEV && firmware_calls == 0);
    assert(dcp_platform_restore(&device) == 0);
    assert(off.quiesced == 2 && off.dma_released == 1 && errors == 0 && !off.ext_dead);
    /* Held until the restart, and the request kept until the link work runs. */
    assert(off.rx_depth == 1 && off.hib_rx_held && off.typec_wq.disabled == 1);
    assert(off.pmp_req_state == DCP_PMP_UNKNOWN && !off.pmp_req_wq.pending);
    dcp_hib_ext27_link_work(&off);
    assert(off.typec_wq.disabled == 0 && off.pmp_req_wq.disabled == 0 && off.pmp_req_wq.pending);
    /* dcp_wait_ready() */
    dcp_fabric_run_resume(&dcp_resume_ops, &off);
    assert(off.hpd_depth == 0 && !off.hib_irq_disabled);

    /* Without a notifier for the restart, the processor is given up, once. */
    off = image;
    boot(&off, true);
    register_ret = -ENOMEM;
    assert(dcp_platform_restore_early(&device) == 0 && off.hib_phase == DCP_HIB_NONE);
    assert(dcp_platform_restore(&device) == 0 && off.ext_dead && off.crashed);
}

static void crashed_processor(void)
{
    struct apple_dcp dcp = processor(ON);

    /* Its mailbox is off: nothing to hold, the rest stops and goes on. */
    dcp.crashed = true;
    dcp.ext_idle_state = DCP_EXT_IDLE_FAILED;
    dcp.ext_idle_armed = dcp.ext_idle_wq.pending = false;
    boot(&dcp, false);
    assert(dcp_platform_freeze(&device) == 0);
    assert(!dcp.hib_rx_held && dcp.rx_depth == 0 && dcp.typec_wq.disabled == 1);
    assert(dcp_platform_thaw(&device) == 0);
    assert(dcp.rx_depth == 0 && dcp.typec_wq.disabled == 0 && dcp.hpd_depth == 0);
    assert(!dcp.ext_idle_wq.pending);
}

/* The kernel that loads the image: the processor it powers down here stays down. */
static void loading_kernel(void)
{
    struct apple_dcp dcp = processor(ON);

    boot(&dcp, false);
    loading = 1;
    assert(dcp_platform_freeze(&device) == 0);
    assert(dcp.ext_idle_state == DCP_EXT_IDLE_OFF && firmware_calls == 0);
    held(&dcp, false);
    /* The load failed: this kernel goes on, and a plug may wake it. */
    assert(dcp_platform_thaw(&device) == 0);
    running(&dcp, false);
    assert(dcp_ext_idle_wake(&dcp) == 0 && dcp.ext_idle_state == DCP_EXT_IDLE_ON);
}

/* An external processor that never started its firmware. */
static void external_processor(void)
{
    struct apple_dcp dcp = processor(ON);

    dcp.external = true;
    boot(&dcp, false);
    assert(dcp_platform_freeze(&device) == 0 && dcp.darts_deferred);
    assert(dcp_platform_thaw(&device) == 0 && external_resumed == 1 && !dcp.darts_deferred);
    assert(dcp_platform_freeze(&device) == 0 && dcp.darts_deferred);
    boot(&dcp, true);
    assert(dcp_platform_restore_early(&device) == 0 && dcp_platform_restore(&device) == 0);
    assert(external_resumed == 1 && !dcp.darts_deferred && !dcp.ext_dead);
}

int main(void)
{
    hibernate(ON);
    puts("PASS processor on");
    hibernate(OFF_V27);
    puts("PASS processor idle off, firmware-27 idle transport");
    hibernate(OFF_RTKIT);
    puts("PASS processor idle off, RTKit sleep stop");
    crashed_processor();
    puts("PASS crashed processor");
    loading_kernel();
    puts("PASS powered down by the loading kernel");
    external_processor();
    puts("PASS external processor");
    return 0;
}
'''

DCP_FUNCTIONS = (
    'dcp_v27_ext_idle_dark_locked', 'dcp_ext_idle_suspend_v27', 'dcp_ext_idle_kick',
    'dcp_ext_idle_wake_internal', 'dcp_ext_idle_wake',
    'dcp_hib_can_restart_v27', 'dcp_hib_can_restart_ext27', 'dcp_hib_is_13_5', 'dcp_hib_is_ext',
    'dcp_hib_can_restart', 'dcp_hib_stop_ext_link_work', 'dcp_hib_ext27_close', 'dcp_hib_hold_ext27',
    'dcp_hib_thaw_ext27', 'dcp_hib_ext27_link_work', 'dcp_hib_drop_session',
    'dcp_platform_freeze_common', 'dcp_platform_freeze', 'dcp_platform_poweroff',
    'dcp_platform_thaw', 'dcp_platform_restore_early', 'dcp_platform_restore')
PMP_FUNCTIONS = ('dcp_fabric_pmp_assert', 'dcp_fabric_pmp_idle', 'dcp_fabric_pmp_stop',
                 'dcp_fabric_pmp_resume', 'dcp_fabric_pmp_start')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--cc', default='cc')
    ap.add_argument('--mutation', choices=MUTATIONS)
    args = ap.parse_args()

    dcp = (APPLE / 'dcp.c').read_text()
    pmp = (APPLE / 'dcp-fabric-pm.c').read_text()
    code = '\n'.join([function(pmp, n) for n in PMP_FUNCTIONS] + [function(dcp, n) for n in DCP_FUNCTIONS])
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        assert code.count(old) == 1, f'{args.mutation}: {code.count(old)} matches'
        code = code.replace(old, new)

    with tempfile.TemporaryDirectory(prefix='dcp-ext27-hold-') as d:
        c, exe = Path(d) / 't.c', Path(d) / 't'
        c.write_text('\n'.join((PRELUDE, code, MAIN)))
        subprocess.run([args.cc, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-variable',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(c), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        print(res.stdout + res.stderr, end='')
        return res.returncode


if __name__ == '__main__':
    sys.exit(main())
