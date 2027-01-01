#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Give up on missing suppliers while some devices wait for a resume from disk.

The deferred probe timeout of drivers/base/dd.c, and what it adds for drivers
that wait for the decision whether to resume from disk, run against a model of
the deferred probe list. It holds

- an IOMMU whose driver waits for the decision;
- a mailbox that asks for this IOMMU like iommu_fwspec_init(), and probes
  without it if the driver core says that it is missing (the co-processor
  behind the mailbox then crashes on the untranslated address);
- a display whose driver waits too, and then for an optional supplier that
  comes some time later, or never;
- a keyboard with an optional supplier that has no driver at all.

The keyboard must be let go by the same rules as on any other boot, or nobody
could type the passphrase that the initramfs asks for. The mailbox must get its
IOMMU, and the display the usual time for its supplier, however long the
initramfs takes.
"""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = 'drivers/base/dd.c'
NAMES = ('driver_deferred_probe_trigger', 'deferred_probe_resume_work_func',
         'driver_deferred_probe_wait_resume', 'driver_deferred_probe_resume_done',
         'driver_deferred_probe_check_state', 'driver_deferred_probe_check_supplier',
         'deferred_probe_timeout_work_func', 'deferred_probe_extend_timeout',
         'deferred_probe_initcall')

MUTATIONS = {
    # The timeout runs out for the devices that wait, as before.
    'count-through': ('READ_ONCE(dev->p->resume_wait) &&', '0 &&'),
    # Every device waits.
    'hold-all': ('dev->p && READ_ONCE(dev->p->resume_wait) &&\n\t', ''),
    # The mailbox does not wait with its IOMMU.
    'supplier-only': ('\t\t\tWRITE_ONCE(dev->p->resume_wait, true);\n\t\tput_device(sup);',
                      '\t\t\t{ }\n\t\tput_device(sup);'),
    # A mailbox does wait for an IOMMU that does not.
    'any-supplier': ('sup->p && READ_ONCE(sup->p->resume_wait)', 'sup->p'),
    'supplier-leak': ('\t\tput_device(sup);\n', ''),
    'not-registered': ('if (dev->p && sup->p &&', 'if (sup->p &&'),
    # Nothing is ever given up after a resume that did not happen.
    'never-done': ('\t\tWRITE_ONCE(deferred_probe_resume_wait, false);\n', '\t\t{ }\n'),
    'not-retried': ('\tmutex_unlock(&deferred_probe_mutex);\n\tdriver_deferred_probe_trigger();\n}',
                    '\tmutex_unlock(&deferred_probe_mutex);\n}'),
    # What waited is given up at once.
    'no-time': ('secs_to_jiffies(deferred_probe_resume_timeout));\n\tmutex_unlock',
                '0);\n\tmutex_unlock'),
    'expired-time': ('secs_to_jiffies(deferred_probe_resume_timeout));\n\tmutex_unlock',
                     'secs_to_jiffies(driver_deferred_probe_timeout));\n\tmutex_unlock'),
    # Without modules nothing comes late, whatever the command line says.
    'time-without-modules': ('IS_ENABLED(CONFIG_MODULES) ? driver_deferred_probe_timeout : 0',
                             'driver_deferred_probe_timeout'),
    'no-extension': ('\tif (delayed_work_pending(&deferred_probe_resume_work))', '\tif (0)'),
    # No turn for the IOMMU before that.
    'no-turn': ('\twait_for_device_probe();\n', ''),
    # During a system sleep, when nothing can probe.
    'in-sleep': ('\tif (READ_ONCE(defer_all_probes)) {\n\t\t/* As for', '\tif (0) {\n\t\t/* As for'),
    # In the middle of another attempt.
    'in-attempt': ('\tif (!pm_hibernate_resume_pending())\n\t\tWRITE_ONCE', '\tif (1)\n\t\tWRITE_ONCE'),
}

PREFIX = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#define EPROBE_DEFER 517
#define HZ 10
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define IS_ENABLED(option) (option)
#define CONFIG_MODULES modules
#define dev_warn(dev, ...) ((void)(dev))
#define pr_debug(...) ((void)0)
#define list_for_each_entry(p, head, member) for (p = NULL; p; )
#define secs_to_jiffies(s) ((s) * HZ)
#define debugfs_create_file(...) ((void)0)
#define atomic_inc(v) ((*(v))++)
#define list_splice_tail_init(from, to) ((void)(from), (void)(to))
#define to_delayed_work(w) ((struct delayed_work *)(w))

struct device_private { bool resume_wait; struct device *device; const char *deferred_probe_reason; };
struct device { struct device_private *p; int refs; };
struct fwnode_handle { struct device *dev; };
struct work_struct { void (*func)(struct work_struct *work); int due; };
struct delayed_work { struct work_struct work; };
#define DECLARE_WORK(name, f) struct work_struct name = { .func = f, .due = -1 }
#define DECLARE_DELAYED_WORK(name, f) struct delayed_work name = { .work = { .func = f, .due = -1 } }

enum { IOMMU, DISPLAY, MAILBOX, KEYBOARD, DEVICES };
static struct device_private priv[DEVICES];
static struct device devs[DEVICES];
static int bound_at[DEVICES];
static bool untranslated, display_alone;
static int route_at;

static int now, deferred_probe_mutex;
static bool modules, resume_pending, defer_all_probes, initcalls_done;
static bool driver_deferred_probe_enable, deferred_probe_resume_wait;
static int driver_deferred_probe_timeout, deferred_probe_resume_timeout, deferred_probe_pending_list;
static int deferred_probe_active_list, deferred_trigger_count, system_percpu_wq, system_dfl_wq;

static void mutex_lock(int *lock) { assert(!*lock); *lock = 1; }
static void mutex_unlock(int *lock) { assert(*lock); *lock = 0; }
static bool pm_hibernate_resume_pending(void) { return resume_pending; }
static void fw_devlink_drivers_done(void) { }
static void fw_devlink_probing_done(void) { }
static struct device *get_dev_from_fwnode(struct fwnode_handle *fwnode)
{
    if (fwnode->dev)
        fwnode->dev->refs++;
    return fwnode->dev;
}
static void put_device(struct device *dev) { dev->refs--; }

static void driver_deferred_probe_trigger(void);
static bool driver_deferred_probe_wait_resume(struct device *dev);
static int driver_deferred_probe_check_state(struct device *dev);
static int driver_deferred_probe_check_supplier(struct device *dev, struct fwnode_handle *supplier);

static int probe(int i)
{
    struct device *dev = &devs[i];
    struct fwnode_handle iommu = { &devs[IOMMU] };
    int ret = 0;

    switch (i) {
    case IOMMU:
        return driver_deferred_probe_wait_resume(dev) ? -EPROBE_DEFER : 0;
    case MAILBOX:
        if (bound_at[IOMMU] < 0)
            ret = driver_deferred_probe_check_supplier(dev, &iommu);
        untranslated = ret && ret != -EPROBE_DEFER;
        break;
    case DISPLAY:
        if (driver_deferred_probe_wait_resume(dev))
            return -EPROBE_DEFER;
        if (route_at < 0 || now < route_at)
            ret = driver_deferred_probe_check_state(dev);
        display_alone = ret && ret != -EPROBE_DEFER;
        break;
    case KEYBOARD:
        ret = driver_deferred_probe_check_state(dev);
        break;
    }
    return ret == -EPROBE_DEFER ? ret : 0;
}

/* One pass over the list, with those that wait last; a success runs it again. */
static void deferred_probe_work_func(struct work_struct *work)
{
    bool again;

    if (defer_all_probes)
        return;
    do {
        again = false;
        for (int i = DEVICES - 1; i >= 0; i--) {
            if (bound_at[i] < 0 && !probe(i)) {
                bound_at[i] = now;
                again = true;
            }
        }
    } while (again);
}
static DECLARE_WORK(deferred_probe_work, deferred_probe_work_func);

static void run_work(struct work_struct *work)
{
    if (work->due >= 0) {
        work->due = -1;
        work->func(work);
    }
}
static void flush_work(struct work_struct *work) { run_work(work); }
static void wait_for_device_probe(void) { assert(!defer_all_probes); flush_work(&deferred_probe_work); }
static void queue_work(int wq, struct work_struct *work) { if (work->due < 0) work->due = now; }
static void queue_delayed_work(int wq, struct delayed_work *work, int delay)
{
    if (work->work.due < 0)
        work->work.due = now + delay;
}
static bool delayed_work_pending(struct delayed_work *work) { return work->work.due >= 0; }
static bool mod_delayed_work(int wq, struct delayed_work *work, int delay)
{
    bool pending = work->work.due >= 0;

    work->work.due = now + delay;
    return pending;
}
static void schedule_delayed_work(struct delayed_work *work, int delay) { queue_delayed_work(0, work, delay); }
static void deferred_probe_timeout_work_func(struct work_struct *work);
static DECLARE_DELAYED_WORK(deferred_probe_timeout_work, deferred_probe_timeout_work_func);
static void deferred_probe_resume_work_func(struct work_struct *work);
static DECLARE_DELAYED_WORK(deferred_probe_resume_work, deferred_probe_resume_work_func);
'''

MAIN = r'''
static void run_until(int end)
{
    for (; now < end; now++) {
        if (now == route_at)
            driver_deferred_probe_trigger();
        /* Worst case: what may give up runs before the list. */
        if (deferred_probe_resume_work.work.due >= 0 && deferred_probe_resume_work.work.due <= now)
            run_work(&deferred_probe_resume_work.work);
        if (deferred_probe_timeout_work.work.due >= 0 && deferred_probe_timeout_work.work.due <= now)
            run_work(&deferred_probe_timeout_work.work);
        run_work(&deferred_probe_work);
    }
}
static void run(int seconds) { run_until(now + seconds * HZ); }

/* As hibernate_clear_resume_pending(). */
static void decided(void)
{
    resume_pending = false;
    driver_deferred_probe_resume_done();
}

static void boot(bool with_modules, int timeout, bool resume)
{
    now = 0;
    route_at = -1;
    for (int i = 0; i < DEVICES; i++) {
        bound_at[i] = -1;
        priv[i] = (struct device_private) { .device = &devs[i] };
        devs[i] = (struct device) { .p = &priv[i] };
    }
    initcalls_done = untranslated = display_alone = defer_all_probes = false;
    driver_deferred_probe_enable = deferred_probe_resume_wait = false;
    deferred_probe_work.due = deferred_probe_resume_work.work.due = deferred_probe_timeout_work.work.due = -1;
    modules = with_modules;
    driver_deferred_probe_timeout = timeout;
    resume_pending = resume;
    /* device_initcall(): the first probe of each. */
    for (int i = 0; i < DEVICES; i++)
        if (!probe(i))
            bound_at[i] = 0;
    assert(deferred_probe_initcall() == 0);
}

static void check(int wait, int given_up)
{
    assert(bound_at[KEYBOARD] == (given_up < 0 ? -1 : given_up * HZ));
    assert(bound_at[IOMMU] == wait && bound_at[MAILBOX] == wait && !untranslated);
    for (int i = 0; i < DEVICES; i++)
        assert(!devs[i].refs);
}

int main(void)
{
    static const struct { bool modules; int timeout, given_up; } config[] = {
        { true, 10, 10 }, { true, 0, 0 }, { true, -1, -1 }, { false, 0, 0 }, { false, 10, 0 },
        { false, -1, 0 },
    };
    struct fwnode_handle none = { NULL }, waits = { &devs[IOMMU] }, other = { &devs[KEYBOARD] };
    struct device unregistered = { NULL };

    for (size_t i = 0; i < sizeof(config) / sizeof(config[0]); i++) {
        const int given_up = config[i].given_up;

        /* No resume=: as ever. */
        boot(config[i].modules, config[i].timeout, false);
        run(30);
        check(0, given_up);
        assert(bound_at[DISPLAY] == (given_up < 0 ? -1 : given_up * HZ));
        assert(!deferred_probe_resume_wait && deferred_probe_resume_work.work.due == -1);

        /* No image: decided by the next initcall, or by the initramfs, at any time. */
        for (int wait = 0; wait <= 300; wait += wait < 20 ? 1 : 70) {
            for (int route = -1; route < 3; route++) {
                const int decision = wait * HZ;
                int display = given_up < 0 ? -1 : decision + given_up * HZ;

                boot(config[i].modules, config[i].timeout, true);
                driver_deferred_probe_trigger(); /* another driver has bound */
                run(wait);
                assert(bound_at[KEYBOARD] == (!given_up || (given_up > 0 && wait > given_up) ? given_up * HZ : -1));
                assert(bound_at[IOMMU] < 0 && bound_at[MAILBOX] < 0 && bound_at[DISPLAY] < 0);
                assert(initcalls_done);
                if (route >= 0) {
                    route_at = decision + route * 4 * HZ;
                    if (given_up < 0 || route_at < display)
                        display = route_at;
                }
                decided();
                run(30);
                check(decision, given_up);
                assert(bound_at[DISPLAY] == display);
                assert(display_alone == (display >= 0 && display != route_at));
                assert(deferred_probe_resume_wait == (given_up < 0));

                /* A write to /sys/power/resume later on changes nothing. */
                resume_pending = true;
                run(1);
                decided();
                run(30);
                check(decision, given_up);
                assert(bound_at[DISPLAY] == display);
            }
        }

        /* The next attempt begins before the IOMMU had its turn after the first. */
        boot(config[i].modules, config[i].timeout, true);
        run(20);
        decided();
        resume_pending = true;
        run(30);
        assert(bound_at[IOMMU] < 0 && bound_at[MAILBOX] < 0 && deferred_probe_resume_wait);
        decided();
        run(30);
        check(50 * HZ, given_up);

        /* A new driver before the work after the decision had its turn. */
        if (!config[i].modules) {
            boot(false, config[i].timeout, true);
            run(60);
            decided();
            assert(deferred_probe_resume_work.work.due == 60 * HZ);
            deferred_probe_extend_timeout();
            assert(deferred_probe_resume_work.work.due == 60 * HZ);
            run(2);
            check(60 * HZ, 0);
            assert(bound_at[DISPLAY] == 60 * HZ && display_alone && !deferred_probe_resume_wait);
        }

        /* A sleep in that time: nothing can probe in it, and nothing is lost. */
        if (config[i].timeout > 0 && config[i].modules) {
            boot(true, 10, true);
            run(60);
            decided();
            run(5);
            defer_all_probes = true;
            run(60);
            assert(bound_at[DISPLAY] < 0 && deferred_probe_resume_wait);
            defer_all_probes = false;
            driver_deferred_probe_trigger();
            run(2);
            assert(bound_at[DISPLAY] == 125 * HZ && display_alone);

            /* A second attempt before the time is over: it starts again after that. */
            boot(true, 10, true);
            run(60);
            decided();
            run(5);
            resume_pending = true;
            run(20);
            assert(bound_at[DISPLAY] < 0 && deferred_probe_resume_wait);
            decided();
            run(9);
            assert(bound_at[DISPLAY] < 0);
            run(2);
            assert(bound_at[DISPLAY] == 95 * HZ && display_alone);

            /* Each new driver starts the time again. */
            boot(true, 10, true);
            run(60);
            decided();
            run(6);
            deferred_probe_extend_timeout();
            run(9);
            assert(bound_at[DISPLAY] < 0);
            run(2);
            assert(bound_at[DISPLAY] == 76 * HZ);
            deferred_probe_extend_timeout();
            assert(deferred_probe_resume_work.work.due == -1);
        }
        printf("PASS modules %d timeout %d\n", config[i].modules, config[i].timeout);
    }

    /* Suppliers that do not wait, are not there, or devices that are not registered. */
    boot(true, 10, true);
    run(20);
    assert(driver_deferred_probe_check_supplier(&devs[MAILBOX], &waits) == -EPROBE_DEFER);
    assert(driver_deferred_probe_check_supplier(&unregistered, &waits) == -ETIMEDOUT);
    assert(driver_deferred_probe_check_supplier(&devs[KEYBOARD], &other) == -ETIMEDOUT);
    assert(driver_deferred_probe_check_supplier(&devs[KEYBOARD], &none) == -ETIMEDOUT);
    assert(!devs[IOMMU].refs && !devs[KEYBOARD].refs);
    puts("PASS suppliers");
    return 0;
}
'''


def function(text, name):
    match = re.search(r'^(?:static )?(?:int|void|bool) ' + re.escape(name) + r'\([^;{]*\)\n\{', text, re.M)
    if not match:
        raise SystemExit(f'{name} not found')
    return text[match.start():text.index('\n}\n', match.start()) + 3]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--cc', default='cc')
    ap.add_argument('--mutation', choices=MUTATIONS)
    args = ap.parse_args()

    text = (ROOT / SOURCE).read_text()
    code = '\n'.join(function(text, name) for name in NAMES)
    code = re.sub(r'^(?=int |void |bool )', 'static ', code, flags=re.M)
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        assert code.count(old) == 1, f'{args.mutation}: {code.count(old)} matches'
        code = code.replace(old, new)

    with tempfile.TemporaryDirectory(prefix='deferred-probe-resume-') as d:
        c, exe = Path(d) / 't.c', Path(d) / 't'
        c.write_text('\n'.join((PREFIX, code, MAIN)))
        subprocess.run([args.cc, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-variable',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(c), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        print(res.stdout + res.stderr, end='')
        if 'null pointer' in res.stderr:
            print('AssertionError: nothing of a missing struct is used')
        return res.returncode


if __name__ == '__main__':
    raise SystemExit(main())
