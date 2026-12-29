#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Boot with a resume= that the kernel cannot find, and look at who still waits.

software_resume_initcall(), software_resume(), hibernate_resume_wait() and the
functions behind pm_hibernate_resume_pending() are taken from
kernel/power/hibernate.c and run against a model of deferred probing and of an
init that works in the initramfs, may write /sys/power/resume, and hands over to
the root file system. Drivers that defer their probe while a resume is pending
must

- wait for as long as init may still resume from there, up to resumetimeout=;
- find no image restored any more once they were let go without an attempt;
- probe once init has left the initramfs without that, or a resume has failed;
- not probe while an attempt runs, also one that begins after the initramfs;
- find nothing that runs on once this is decided.
"""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = 'kernel/power/hibernate.c'
NAMES = ('pm_hibernate_resume_pending', 'hibernate_set_resume_pending',
         'hibernate_clear_resume_pending', 'hibernate_init_in_initramfs',
         'hibernate_resume_wait', 'software_resume', 'software_resume_initcall')

MUTATIONS = {
    # Nobody clears the flag if the initramfs gives up on the device, as before.
    'no-wait': ('\t\t\tschedule_delayed_work(&hibernate_resume_wait_work, HZ);\n\t\t\treturn error;',
                '\t\t\treturn error;'),
    # Give up when the kernel does not find the device: the initramfs still may.
    'clear-at-once': ('\t\t\tschedule_delayed_work(&hibernate_resume_wait_work, HZ);\n\t\t\treturn error;',
                      '\t\t\thibernate_clear_resume_pending();\n\t\t\treturn error;'),
    # Give up after the first look, with a passphrase still to be typed.
    'time-limit': ('} else if (hibernate_init_in_initramfs()) {', '} else if (0) {'),
    'look-once': ('\t\t\tschedule_delayed_work(&hibernate_resume_wait_work, HZ);\n\t\t} else {',
                  '\t\t} else {'),
    # An initramfs that stays, says nothing and has no limit: the devices never start.
    'no-limit': ('if (!resume_timeout || time_before(jiffies, hibernate_resume_deadline)) {', 'if (1) {'),
    'zero-is-a-limit': ('if (!resume_timeout || time_before(', 'if (time_before('),
    # An image is restored over devices that have started, or its device stays open.
    'late-restore': ('if (hibernate_resume_too_late) {', 'if (0) {'),
    'handover-restore': ('the devices that waited for it\\n");\n\t\thibernate_resume_too_late = true;\n',
                         'the devices that waited for it\\n");\n'),
    'late-open': ('\t\tswsusp_close();\n\t\terror = -ETIMEDOUT;', '\t\terror = -ETIMEDOUT;'),
    # The deferred probes are not run again.
    'no-trigger': ('\tdriver_deferred_probe_resume_done();\n', ''),
    # The work decides while an attempt runs, or waits for the attempt that cancels it.
    'no-lock': ('if (!mutex_trylock(&system_transition_mutex)) {', 'if (system_transition_mutex.held < 0) {'),
    'wait-for-lock': ('if (!mutex_trylock(&system_transition_mutex)) {',
                      'mutex_lock(&system_transition_mutex);\n\tif (0) {'),
    'lock-leak': ('\t}\n\tmutex_unlock(&system_transition_mutex);\n}', '\t}\n}'),
    'not-cancelled': ('\tcancel_delayed_work_sync(&hibernate_resume_wait_work);\n', ''),
    # The work has let the devices go just before the attempt began.
    'not-pending': ('\thibernate_set_resume_pending();\n\terror = swsusp_check(true);',
                    '\terror = swsusp_check(true);'),
    # The next attempt has the lock already, and its flag is cleared.
    'late-clear': ('\thibernate_clear_resume_pending();\n\tmutex_unlock(&system_transition_mutex);\n\tpm_pr_dbg(',
                   '\tmutex_unlock(&system_transition_mutex);\n\thibernate_clear_resume_pending();\n\tpm_pr_dbg('),
    'root-ref-leak': ('\tpath_put(&root);\n', ''),
}

PREFIX = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#define __init
#define HZ 100
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define pr_info(...) (messages++)
#define pr_warn(...) (messages++)
#define jiffies ((unsigned long)now)
#define time_before(a, b) ((long)((a) - (b)) < 0)
struct file_system_type { int dummy; };
struct super_block { struct file_system_type *s_type; };
struct vfsmount { struct super_block *mnt_sb; };
struct path { struct vfsmount *mnt; };
struct fs_struct { struct path root; };
struct work_struct { int dummy; };
struct delayed_work { void (*func)(struct work_struct *work); int due; };
#define DECLARE_DELAYED_WORK(name, f) struct delayed_work name = { .func = f, .due = -1 }

static int now, messages, root_refs, backstop_ended, probed, noresume, resumed;
static int find_error;
static bool available;
static unsigned int swsusp_resume_device;
static struct file_system_type rootfs_fs_type, disk_fs_type;
static struct super_block initramfs_sb = { &rootfs_fs_type }, disk_sb = { &disk_fs_type };
static struct vfsmount initramfs = { &initramfs_sb }, disk = { &disk_sb };
static struct fs_struct init_fs, *userspace_init_fs = &init_fs;
static bool hibernate_resume_pending, hibernate_resume_too_late;
static unsigned int resume_timeout;
static unsigned long hibernate_resume_deadline;
static int image_open;
struct mutex { int held; };
static struct mutex system_transition_mutex;
static int attempt_seconds, check_error, cancelled;
static const char *resume_file = "UUID=missing";

static void mutex_lock(struct mutex *lock) { assert(!lock->held); lock->held = 1; }
static bool mutex_trylock(struct mutex *lock) { return !lock->held && (lock->held = 1); }
static void hibernate_set_resume_pending(void);
/* A second write waits for the lock: it has it at once, and its attempt begins. */
static bool second_write;
static void mutex_unlock(struct mutex *lock)
{
    assert(lock->held);
    lock->held = 0;
    if (second_write) {
        second_write = false;
        lock->held = 1;
        hibernate_set_resume_pending();
    }
}

static void get_fs_root(struct fs_struct *fs, struct path *root) { *root = fs->root; root_refs++; }
static void path_put(struct path *path) { root_refs--; }
static bool pm_hibernate_resume_pending(void);
/* A driver of the kind that waits: its probe is retried when it is triggered. */
static void driver_deferred_probe_resume_done(void) { probed += !pm_hibernate_resume_pending(); }
static bool hibernation_available(void) { return available; }
static void hibernation_boot_backstop_end(void) { backstop_ended++; }
static int find_resume_device(void) { return find_error; }
static void schedule_delayed_work(struct delayed_work *work, int delay) { work->due = now + delay; }
/* Worst case: the work has just begun, and is waited for. It cannot queue itself again. */
static void cancel_delayed_work_sync(struct delayed_work *work)
{
    cancelled++;
    if (work->due >= 0)
        work->func(NULL);
    work->due = -1;
}
static void hibernate_resume_wait(struct work_struct *work);
static DECLARE_DELAYED_WORK(hibernate_resume_wait_work, hibernate_resume_wait);
static void run(int seconds);

/* The rest of software_resume(), up to an image that cannot be loaded. */
#define pm_pr_dbg(...) ((void)0)
#define pr_err(...) ((void)0)
#define SF_NOCOMPRESS_MODE 1
#define SF_COMPRESSION_ALG_LZ4 2
#define COMPRESSION_ALGO_LZ4 "lz4"
#define COMPRESSION_ALGO_LZO "lzo"
#define CRYPTO_ALG_ASYNC 0
#define PM_RESTORE_PREPARE 5
#define PM_POST_RESTORE 6
#define strscpy(to, from) snprintf(to, sizeof(to), "%s", from)
static char hib_comp_algo[8];
static int swsusp_header_flags = SF_NOCOMPRESS_MODE, filesystem_freeze_enabled, attempts_open;
static bool crypto_has_acomp(const char *name, int type, int mask) { return true; }
static bool hibernate_acquire(void) { attempts_open++; return true; }
static void hibernate_release(void) { attempts_open--; }
static void swsusp_close(void) { image_open--; }
static void pm_prepare_console(void) { }
static void pm_restore_console(void) { }
static int pm_notifier_call_chain_robust(int up, int down) { return 0; }
static void pm_notifier_call_chain(int val) { }
static void filesystems_freeze(int all) { }
static void filesystems_thaw(void) { }
static int freeze_processes(void) { return 0; }
static int freeze_kernel_threads(void) { return 0; }
static void thaw_processes(void) { }

/* Whatever an attempt takes, no driver may probe in it. */
static void in_attempt(void)
{
    int before = probed;

    assert(system_transition_mutex.held && pm_hibernate_resume_pending());
    run(attempt_seconds);
    assert(probed == before && pm_hibernate_resume_pending());
}
static int loaded;
static int swsusp_check(bool exclusive)
{
    resumed++;
    in_attempt();
    image_open += !check_error;
    return check_error;
}
static int load_image_and_restore(void) { loaded++; in_attempt(); swsusp_close(); return -EINVAL; }
'''

MAIN = r'''
static void tick(void)
{
    now++;
    if (hibernate_resume_wait_work.due == now) {
        hibernate_resume_wait_work.due = -1;
        hibernate_resume_wait_work.func(NULL);
    }
}

static void run(int seconds)
{
    int held = system_transition_mutex.held;

    for (int end = now + seconds * HZ; now < end; )
        tick();
    assert(root_refs == 0 && system_transition_mutex.held == held);
}

static void start(int error)
{
    now = messages = root_refs = backstop_ended = probed = noresume = resumed = 0;
    cancelled = attempts_open = system_transition_mutex.held = 0;
    attempt_seconds = 3;
    check_error = -EINVAL;
    swsusp_resume_device = 0;
    available = true;
    find_error = error;
    init_fs.root.mnt = &initramfs;
    hibernate_resume_wait_work.due = -1;
    hibernate_resume_pending = hibernate_resume_too_late = false;
    hibernate_resume_deadline = image_open = loaded = 0;
    resume_timeout = 600;
    hibernate_set_resume_pending();
}

static void idle(void)
{
    assert(hibernate_resume_wait_work.due == -1);
}

int main(void)
{
    /* The kernel finds the device, without an image on it. */
    start(0);
    software_resume_initcall();
    assert(resumed == 1 && probed == 1 && messages == 0);
    idle();

    /* noresume, or no hibernation in this kernel. */
    start(-ENODEV);
    available = false;
    assert(software_resume_initcall() == 0 && probed == 1 && backstop_ended == 1);
    idle();
    puts("PASS decided by the kernel");

    /* The initramfs looks for the device, gives up and hands over. */
    start(-ENODEV);
    assert(software_resume_initcall() == -ENODEV);
    assert(pm_hibernate_resume_pending() && probed == 0 && backstop_ended == 1);
    run(30);
    assert(pm_hibernate_resume_pending() && probed == 0 && messages == 1);
    init_fs.root.mnt = &disk;
    run(2);
    assert(!pm_hibernate_resume_pending() && probed == 1 && messages == 2);
    idle();
    run(5);
    assert(probed == 1);
    puts("PASS the initramfs gives up");

    /* A passphrase after five minutes, then the write, without an image. */
    start(-ENODEV);
    software_resume_initcall();
    run(300);
    assert(pm_hibernate_resume_pending() && probed == 0);
    software_resume();
    assert(!pm_hibernate_resume_pending() && probed == 1);
    idle();
    init_fs.root.mnt = &disk;
    run(5);
    assert(probed == 1 && messages == 1);
    puts("PASS the initramfs resumes itself");

    /*
     * The write comes at any time after init has left the initramfs: just
     * before the work looks, together with it, or when it has let go already.
     * The image is there, or not.
     */
    for (int ticks = 0; ticks <= 3 * HZ; ticks++) {
        for (int image = 0; image < 2; image++) {
            int before;

            start(-ENODEV);
            software_resume_initcall();
            init_fs.root.mnt = &disk;
            check_error = image ? 0 : -EINVAL;
            for (int end = now + ticks; now < end; )
                tick();
            before = probed;
            assert(before == (ticks >= HZ));
            software_resume();
            assert(cancelled == 1 && resumed == 1 && !attempts_open);
            assert(!pm_hibernate_resume_pending() && probed == before + 1);
            /* Over devices that have started no image is restored. */
            assert(loaded == (image && !before) && !image_open);
            idle();
            run(5);
            assert(probed == before + 1);
        }
    }
    puts("PASS a write after the initramfs");

    /* Two writes at once: the end of the first lets no driver probe in the second. */
    for (int image = 0; image < 2; image++) {
        start(-ENODEV);
        software_resume_initcall();
        check_error = image ? 0 : -EINVAL;
        second_write = true;
        software_resume();
        assert(!second_write && probed == 1);
        in_attempt();
        mutex_unlock(&system_transition_mutex);
        software_resume();
        assert(!pm_hibernate_resume_pending() && probed == 2);
        idle();
    }
    puts("PASS two writes");

    /* The system stays in its initramfs and says so with 0:0. */
    start(-ENODEV);
    software_resume_initcall();
    run(60);
    assert(probed == 0);
    check_error = -ENXIO;
    software_resume();
    assert(probed == 1);
    run(60);
    assert(probed == 1);
    idle();
    puts("PASS the initramfs is the system");

    /* It stays and says nothing: the devices start at the limit, and no image is restored after it. */
    start(-ENODEV);
    software_resume_initcall();
    run(599);
    assert(pm_hibernate_resume_pending() && probed == 0);
    run(2);
    assert(!pm_hibernate_resume_pending() && probed == 1 && messages == 2);
    idle();
    check_error = 0;
    assert(software_resume() == -ETIMEDOUT && resumed == 1);
    assert(loaded == 0 && image_open == 0 && !attempts_open && !system_transition_mutex.held);
    assert(!pm_hibernate_resume_pending());
    idle();

    /* An image that comes in time is loaded. */
    start(-ENODEV);
    software_resume_initcall();
    run(590);
    check_error = 0;
    software_resume();
    assert(loaded == 1 && image_open == 0);

    /* No limit. */
    start(-ENODEV);
    resume_timeout = 0;
    software_resume_initcall();
    run(7200);
    assert(pm_hibernate_resume_pending() && probed == 0);
    check_error = 0;
    software_resume();
    assert(loaded == 1);
    puts("PASS the limit");

    /* No initramfs: the kernel has mounted the root by the first look. */
    start(-ENODEV);
    software_resume_initcall();
    init_fs.root.mnt = &disk;
    run(2);
    assert(!pm_hibernate_resume_pending() && probed == 1);
    idle();
    puts("PASS no initramfs");
    return 0;
}
'''


def function(text, name):
    match = re.search(r'^(?:static )?(?:int|void|bool)(?: __init)? ' + re.escape(name) + r'\([^;{]*\)\n\{', text, re.M)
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
    code = code.replace('bool pm_hibernate_resume_pending', 'static bool pm_hibernate_resume_pending', 1)
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        assert code.count(old) == 1, f'{args.mutation}: {code.count(old)} matches'
        code = code.replace(old, new)

    with tempfile.TemporaryDirectory(prefix='hibernate-resume-wait-') as d:
        c, exe = Path(d) / 't.c', Path(d) / 't'
        c.write_text('\n'.join((PREFIX, code, MAIN)))
        subprocess.run([args.cc, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-variable',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(c), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        print(res.stdout + res.stderr, end='')
        return res.returncode


if __name__ == '__main__':
    raise SystemExit(main())
