#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Replay the held HDMI unplug of a powered-off display in standby.

The held-unplug branch of dcpep_cb_hotplug() (drivers/gpu/drm/apple/
iomfb_template.c) and dcp_hdmi_off_unplug_work() (drivers/gpu/drm/apple/dcp.c)
are extracted unchanged and compiled under ASan and UBSan against a model of
delayed work on a millisecond clock, a scripted HPD line and a recorder for
disconnected_hpd_event(). Each case gives the firmware's hotplug callbacks and
the HPD level over time:

- one unplug, HPD low throughout: reported at the 3 s deadline;
- the same unplug reported again every 2 s with HPD low: still reported at
  3 s (a repeated callback must not move the deadline);
- a standby pulse (HPD low for 1 s, then high again with a replug callback):
  nothing reported;
- low, replug at 1 s, low again at 2.5 s: reported 3 s after the second
  unplug, not at the first one's deadline;
- a masked low, sampled high at 1 ms, then low again at 2500 ms: a sustained
  unplug is reported at 5500 ms and a pulse ending at 3500 ms is ignored;
- a masked low, still low after unmask, then a rise at 1000 ms with no plug
  callback and a fall at 2500 ms: the 3000 ms deadline restarts the hold.
  A sustained unplug is reported at 6000 ms and recovery at 3500 ms is ignored;
- the HPD read fails once at the deadline (-EIO), then reads low: reported at
  the retry 500 ms later;
- the HPD read fails at the deadline, then reads high: nothing reported;
- the hold ends (DPMS wake clears hdmi_crtc_off) before the deadline: nothing
  reported, and no check left pending.

--mutation NAME mutates the source; a failing case (FAIL line N, exit 1) is the kill:
  mod-delayed-work   requeue with mod_delayed_work() (each callback moves the deadline)
  no-replug-cancel   drop the cancel on a replug while held
  error-is-high      treat a failed HPD read as HPD high (the unplug is lost)
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IOMFB = 'drivers/gpu/drm/apple/iomfb_template.c'
DCP = 'drivers/gpu/drm/apple/dcp.c'
HEADER = 'drivers/gpu/drm/apple/dcp.h'
INTERNAL = 'drivers/gpu/drm/apple/dcp-internal.h'
SLEEP = 'drivers/gpu/drm/apple/dcp-v27-sleep.inc'


def define(src, name):
    m = re.search(rf'^#define {name}\s+(\d+)', src, re.M)
    if not m:
        sys.exit(f'{name} not found in {INTERNAL}')
    return m.group(1)


def hotplug_branch(src):
    start = src.index('\tif (dcp_hdmi_off_hotplug(dcp, *connected)) {')
    end_marker = '\n\t}\n'
    end = src.index(end_marker, start) + len(end_marker)
    return src[start:end]


def function(src, name):
    m = re.search(rf'^(?:static )?(?:bool|void|int) {name}\([^;{{}}]+\)\n\{{\n.*?^\}}\n', src, re.M | re.S)
    if not m:
        sys.exit(f'{name}() not found in {DCP}')
    return m.group(0)


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned long long u64;
typedef long long s64;
#define EIO 5
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define atomic64_read(p) (*(p))
#define smp_rmb() ((void)0)
#define guard(t) guard_##t
#define guard_mutex(l) struct mutex *held __attribute__((cleanup(unlock))) = lock(l)
#define scoped_guard(t, l) for (guard(t)(l); held; unlock(&held))
#define lockdep_assert_held(l) assert((l)->held)
#define dev_dbg(...) do { } while (0)
#define dev_info(...) do { } while (0)
#define msecs_to_jiffies(ms) ((long)(ms))
#define system_freezable_wq NULL
#define delayed_work_pending(dw) ((dw)->pending)

@RELEASE_SCOPE@

static int t6050_ext_sleep = 1;

struct work_struct { int unused; };
struct delayed_work { struct work_struct work; bool pending; long due; };
struct mutex { bool held; };
struct apple_connector { bool connected; };
static struct mutex *lock(struct mutex *m)
{
	assert(!m->held);
	m->held = true;
	return m;
}

static void unlock(struct mutex **m)
{
	if (*m) {
		(*m)->held = false;
		*m = NULL;
	}
}
struct gpio_desc { int unused; };

struct apple_dcp {
	void *dev;
	bool hdmi_crtc_off;
	bool hdmi_off_unplug_armed;
	s64 hdmi_off_unplug_edges, hdmi_hpd_edges;
	bool s2r_hdmi_irq_disabled;
	bool v27_sleep_transport;
	void *active_typec_route;
	struct gpio_desc *hdmi_hpd;
	struct apple_connector *fixed_connector;
	struct mutex hdmi_off_lock;
	struct delayed_work hdmi_off_unplug_wq;
	int mode_state, vblank_wq;
};

static long now;
static long reported = -1;
static int reports, retry_marks, releases;
static int (*hpd_at)(long t);

static struct delayed_work *to_delayed_work(struct work_struct *w)
{
	return container_of(w, struct delayed_work, work);
}

static bool queue_delayed_work(void *wq, struct delayed_work *dw, long delay)
{
	(void)wq;
	if (dw->pending)
		return false;
	dw->pending = true;
	dw->due = now + delay;
	return true;
}

static bool mod_delayed_work(void *wq, struct delayed_work *dw, long delay)
{
	(void)wq;
	dw->pending = true;
	dw->due = now + delay;
	return true;
}

static bool cancel_delayed_work(struct delayed_work *dw)
{
	bool was = dw->pending;

	dw->pending = false;
	return was;
}

static int gpiod_get_value_cansleep(struct gpio_desc *d)
{
	(void)d;
	return hpd_at(now);
}

static void disconnected_hpd_event(struct apple_connector *c)
{
	c->connected = false;
	reports++;
	if (reported < 0)
		reported = now;
}

static void dcp_hdmi_mark_release_retry(struct apple_dcp *dcp)
{
	assert(!dcp->hdmi_off_lock.held && !dcp->fixed_connector->connected);
	retry_marks++;
}

static bool dcp_hdmi_qualify_low(struct apple_dcp *dcp, enum dcp_hdmi_release_scope scope, s64 *edges)
{
	assert(scope == DCP_HDMI_RELEASE_STALE);
	*edges = 0;
	return !dcp->s2r_hdmi_irq_disabled;
}

static int dcp_hdmi_release_low(struct apple_dcp *dcp, enum dcp_hdmi_release_scope scope, s64 edges)
{
	(void)dcp; (void)edges;
	assert(scope == DCP_HDMI_RELEASE_STALE);
	assert(retry_marks == reports);
	releases++;
	return 1;
}

static void dcp_hdmi_replay_plug(struct apple_dcp *dcp, bool wake)
{
	(void)dcp;
	(void)wake;
}

static void dcp_mode_invalidate(int *s) { (void)s; }
static void schedule_work(int *w) { (void)w; }

#define DCP_HDMI_OFF_UNPLUG_MS @UNPLUG@
#define DCP_HDMI_OFF_RETRY_MS @RETRY@

@HOLD@

static void hotplug(struct apple_dcp *dcp, u64 *connected)
{
@BRANCH@
}

@WORKER@

@SAMPLE@

/* Scripted HPD levels per case */
static int hpd_low(long t) { (void)t; return 0; }
static int hpd_pulse(long t) { return t >= 1000; }
static int hpd_low_high_low(long t) { return t >= 1000 && t < 2500; }
static int hpd_late_recovery(long t) { return hpd_low_high_low(t) || t >= 3500; }
static int hpd_eio_then_low(long t) { return t >= 3000 && t < 3500 ? -EIO : 0; }
static int hpd_eio_then_high(long t) { return t >= 3000 && t < 3500 ? -EIO : 1; }

static int hpd_resampled(long t) { return t >= 1 && t < 2500; }
static int hpd_resampled_pulse(long t) { return hpd_resampled(t) || t >= 3500; }

enum event_kind { UNPLUG, PLUG, WAKE, MASKED_SAMPLE, UNMASKED_SAMPLE, HPD_EDGE };
struct event { long t; enum event_kind kind; };

static int run(int line, const char *name, int (*hpd)(long), const struct event *ev, int nev,
	       long want, int want_reports)
{
	struct apple_connector hdmi = { 1 };
	struct gpio_desc gpio;
	struct apple_dcp dcp;
	int i = 0;

	memset(&dcp, 0, sizeof(dcp));
	dcp.hdmi_crtc_off = true;
	dcp.v27_sleep_transport = true;
	dcp.hdmi_hpd = &gpio;
	dcp.fixed_connector = &hdmi;
	hpd_at = hpd;
	reported = -1;
	reports = 0;
	retry_marks = 0;
	releases = 0;
	for (now = 0; now <= 20000; now++) {
		for (; i < nev && ev[i].t == now; i++) {
			u64 c = ev[i].kind == PLUG;

			if (ev[i].kind == HPD_EDGE) {
				assert(!dcp.s2r_hdmi_irq_disabled);
				dcp.hdmi_hpd_edges++;
			} else if (ev[i].kind == WAKE) {
				dcp.hdmi_crtc_off = false;
				cancel_delayed_work(&dcp.hdmi_off_unplug_wq);
			} else if (ev[i].kind == MASKED_SAMPLE || ev[i].kind == UNMASKED_SAMPLE) {
				dcp.s2r_hdmi_irq_disabled = ev[i].kind == MASKED_SAMPLE;
				dcp_v27_hdmi_sample(&dcp, NULL);
			} else {
				hotplug(&dcp, &c);
			}
		}
		if (dcp.hdmi_off_unplug_wq.pending && dcp.hdmi_off_unplug_wq.due <= now) {
			dcp.hdmi_off_unplug_wq.pending = false;
			dcp_hdmi_off_unplug_work(&dcp.hdmi_off_unplug_wq.work);
		}
	}
	if (reported != want || reports != want_reports || retry_marks != want_reports ||
	    releases != want_reports ||
	    dcp.hdmi_off_unplug_wq.pending) {
		printf("FAIL line %d: %s: reported at %ld ms (%d times, %d releases), want %ld ms (%d), pending %d\n",
		       line, name, reported, reports, releases, want, want_reports, dcp.hdmi_off_unplug_wq.pending);
		return 1;
	}
	printf("ok %s\n", name);
	return 0;
}

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define RUN(...) run(__LINE__, __VA_ARGS__)

int main(void)
{
	static const struct event once[] = { { 0, 0 } };
	static const struct event repeated[] = { { 0, 0 }, { 2000, 0 }, { 4000, 0 }, { 6000, 0 },
						 { 8000, 0 }, { 10000, 0 } };
	static const struct event pulse[] = { { 0, 0 }, { 1000, 1 } };
	static const struct event twice[] = { { 0, 0 }, { 1000, 1 }, { 2500, 0 } };
	static const struct event wake[] = { { 0, 0 }, { 1500, 2 } };
	static const struct event resample[] = {
		{ 0, MASKED_SAMPLE }, { 1, UNMASKED_SAMPLE }, { 2500, UNPLUG },
	};
	static const struct event masked_low[] = { { 0, MASKED_SAMPLE }, { 1, UNMASKED_SAMPLE } };
	static const struct event late_rise[] = {
		{ 0, MASKED_SAMPLE }, { 1, UNMASKED_SAMPLE }, { 1000, HPD_EDGE },
		{ 2500, HPD_EDGE }, { 2500, UNPLUG }, { 3500, HPD_EDGE },
	};
	int fails = 0;

	fails += RUN("one unplug, HPD low", hpd_low, once, N(once), 3000, 1);
	fails += RUN("unplug repeated every 2 s, HPD low", hpd_low, repeated, N(repeated), 3000, 1);
	fails += RUN("standby pulse", hpd_pulse, pulse, N(pulse), -1, 0);
	fails += RUN("unplug, replug, unplug", hpd_low_high_low, twice, N(twice), 5500, 1);
	fails += RUN("HPD read fails, then low", hpd_eio_then_low, once, N(once), 3500, 1);
	fails += RUN("HPD read fails, then high", hpd_eio_then_high, once, N(once), -1, 0);
	fails += RUN("hold ends before the deadline", hpd_low, wake, N(wake), -1, 0);
	fails += RUN("masked low, sampled high, second unplug", hpd_resampled, resample,
		     N(resample), 5500, 1);
	fails += RUN("masked low, sampled high, second standby pulse", hpd_resampled_pulse,
		     resample, N(resample), -1, 0);
	fails += RUN("rise after unmask sample, second low sustained", hpd_low_high_low,
		     late_rise, N(late_rise) - 1, 6000, 1);
	fails += RUN("rise after unmask sample, recovery at 3500 ms", hpd_late_recovery,
		     late_rise, N(late_rise), -1, 0);
	t6050_ext_sleep = 0;
	fails += RUN("release disabled, standby unplug held through unmask", hpd_low,
		     masked_low, N(masked_low), 3000, 1);
	return fails ? 1 : 0;
}
'''

MUTATIONS = {
    'mod-delayed-work': ('dcp_hdmi_off_set_unplug', 'if (unplug == dcp->hdmi_off_unplug_armed)',
                         'if (false)'),
    'no-replug-cancel': ('dcp_hdmi_off_hotplug', 'dcp_hdmi_off_set_unplug(dcp, !connected);',
                         'if (!connected) dcp_hdmi_off_set_unplug(dcp, true);'),
    'error-is-high': ('dcp_hdmi_off_report_unplug', '\tif (hpd < 0) {', '\tif (hpd < 0 && 0) {'),
}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    ap.add_argument('--cc', default='cc')
    args = ap.parse_args()

    src = {p: (ROOT / p).read_text() for p in (IOMFB, DCP, HEADER, INTERNAL, SLEEP)}
    if args.mutation:
        name, old, new = MUTATIONS[args.mutation]
        original = function(src[DCP], name)
        if original.count(old) != 1:
            sys.exit(f'mutation {args.mutation}: pattern not unique')
        mutated = original.replace(old, new)
        if args.mutation == 'mod-delayed-work':
            mutated = mutated.replace('queue_delayed_work(system_freezable_wq',
                                      'mod_delayed_work(system_freezable_wq')
        src[DCP] = src[DCP].replace(original, mutated)
    branch = hotplug_branch(src[IOMFB])
    hold = (function(src[DCP], 'dcp_hdmi_off_set_unplug') +
            function(src[DCP], 'dcp_hdmi_off_hotplug'))
    worker = (function(src[DCP], 'dcp_hdmi_off_report_unplug') +
              function(src[DCP], 'dcp_hdmi_off_unplug_work'))
    sample = function(src[SLEEP], 'dcp_v27_hdmi_sample')

    scope = re.search(r'^enum dcp_hdmi_release_scope \{[^}]+\};', src[HEADER], re.M).group()
    c = (HARNESS.replace('@RELEASE_SCOPE@', scope)
                .replace('@UNPLUG@', define(src[INTERNAL], 'DCP_HDMI_OFF_UNPLUG_MS'))
                .replace('@RETRY@', define(src[INTERNAL], 'DCP_HDMI_OFF_RETRY_MS'))
                .replace('@BRANCH@', branch).replace('@WORKER@', worker)
                .replace('@HOLD@', hold).replace('@SAMPLE@', sample))
    with tempfile.TemporaryDirectory() as d:
        cfile, exe = Path(d) / 'replay.c', Path(d) / 'replay'
        cfile.write_text(c)
        subprocess.run([args.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g',
                        '-o', str(exe), str(cfile)], check=True)
        r = subprocess.run([str(exe)], capture_output=True, text=True)
    print(r.stdout, end='')
    sys.exit(r.returncode)


if __name__ == '__main__':
    main()
