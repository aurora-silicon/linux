#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Replay the unplugs that the driver holds for a display on a built-in HDMI port.

The firmware reports an HDMI display unplugged that is still attached, and plugs it in
again later: in standby, on the way into a sleep, and after the converter's power-up HPD
blink. The driver keeps its connector connected then (drivers/gpu/drm/apple/dcp-hdmi.c).

These are extracted unchanged and compiled under ASan and UBSan: the mode state
(iomfb-state.h), all of the hold (dcp-hdmi.c, dcp-hdmi.h), the firmware's callback
(iomfb_template.c), when a mode set waits (iomfb.c), from dcp.c what dcp_poweron(),
dcp_crtc_poweroff() and a crash do to an HDMI display, its reconnect after a sleep with the
retries, disconnected_hpd_event() and the yield, and from dcp-fabric.c all of the takeover of
the pipeline by a Type-C display, its way back and dcp_unlink(). Around them is a model of the
workqueue on a millisecond clock, an HPD line, a firmware that sets a mode only while it has
the display plugged in, the driver's start, which releases the display that the loader lit,
and the work that sets the link up again after a sleep (dcp_ext_link_work()).

1. Timelines: events at given times, and when the unplug is reported and the mode set.
2. Races: the firmware's callback, the CRTC, the hold's work, the hotplug work and one more
   (the HPD handler, a Type-C display that takes the pipeline or leaves it, the yield, the unbind,
   a sleep, a crash, a lost frame, the converter going off) run as threads. They switch at every lock and every
   READ_ONCE() or WRITE_ONCE() of shared state, in every order with at most --preemptions
   switches away from a thread that could go on. Whatever the order:
   - in standby a display is reported gone only after HPD was low for three seconds, and no
     display within ten seconds of its power-on;
   - no unplug is held of a display that nobody has plugged in since the driver's start;
   - a report never reaches the pipeline once a Type-C display has it;
   - nothing of the hold runs once the unbind has returned;
   and once all is quiet:
   - with the CRTC on, the connector shows what the firmware has, with its mode set;
   - with the CRTC off, a display is gone if its HPD is low;
   - the next unplug is reported at once, and an HDMI display without its pipeline is gone.

--mutation NAME mutates the source; a failing case (FAIL line N, exit 1) is the kill.
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APPLE = 'drivers/gpu/drm/apple/'
FILES = [APPLE + f for f in ('iomfb-state.h', 'dcp-hdmi.h', 'dcp-hdmi.c', 'iomfb.c', 'iomfb_template.c', 'dcp.c',
                            'dcp-fabric.c', 'dcp-fabric.h', 'dcp-fabric-effects.h', 'dcp-fabric-pm.c',
                            'dcp-fabric-session.h', 'dcp-fabric-core.h', 'dcp-fabric-core.c', 'dcp-fabric-hdmi.c')]
STATE, HDMI_H, HDMI_C, IOMFB, TEMPLATE, DCP, FABRIC, FABRIC_H, EFFECTS, PM, SESSION, CORE_H, CORE, FABRIC_HDMI = FILES
# In the order in which they have to be compiled.
FUNCTIONS = ('dcp_hdmi_look', 'dcp_hdmi_powered_on', 'dcp_hdmi_hpd_observed', 'dcp_hdmi_connector',
             'dcp_hdmi_report_unplug', 'dcp_hdmi_unplug_work', 'dcp_hdmi_hold', 'dcp_hdmi_await_plug',
             'dcp_hdmi_hold_unplug', 'dcp_hdmi_link_lost', 'dcp_hdmi_replugged', 'dcp_hdmi_set_crtc',
             'dcp_hdmi_leave_pipeline', 'dcp_hdmi_bind', 'dcp_hdmi_unbind', 'dcp_hdmi_enable', 'dcp_hdmi_disable')
RECONNECT = ('dcp_hdmi_has_link', 'dcp_hdmi_connect_done', 'dcp_hdmi_connect_retry_work',
             'dcp_hdmi_connect_retry_schedule', 'dcp_hdmi_connect_retry_cancel', 'dcp_fixed_hdmi_reconnect')
STATIC_VOTE = ('dcp_pmp_busy_external',)
VOTE = STATIC_VOTE + ('dcp_pmp_work', 'dcp_fabric_pmp_assert', 'dcp_fabric_pmp_idle')
PRESENCE = ('enum dcp_fabric_presence_state {', 'struct dcp_fabric_presence {', 'struct dcp_fabric_pipeline {',
            'struct dcp_fabric_policy {')
CAPACITY = ('dcp_fabric_presence_edge', 'dcp_fabric_presence_sample', 'dcp_fabric_presence_expire',
            'dcp_fabric_fixed_busy', 'dcp_fabric_available')


# Where dcp_poweron() and dcp_crtc_poweroff() leave the rest to who sets the link up after a sleep.
LATER = r'^\tif \(READ_ONCE\(dcp->ext_relinking\) \|\| dcp_hib_gated\(dcp\)\)\n\t\treturn \w+;\n'


def part(src, start, end, what):
    i = src.find(start)
    j = src.find(end, i + len(start)) if i >= 0 else -1
    if j < 0:
        sys.exit(f'{what} not found')
    return src[i:j]


def function(src, name):
    m = re.search(rf'^(?:VISIBLE_IF_KUNIT )?((?:static )?(?:inline )?(?:void|bool|int|u64|unsigned long|(?:struct|enum) \w+ \*?) ?'
                  rf'{name}\([^)]*\)\n\{{\n.*?^\}}\n)', src, re.M | re.S)
    if not m:
        sys.exit(f'{name}() not found')
    return m.group(1)


def define(src, name):
    m = re.search(rf'^#define {name}\s+(\d+)', src, re.M)
    if not m:
        sys.exit(f'{name} not found')
    return m.group(0) + '\n'


HARNESS = r'''
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

typedef unsigned int u32;
typedef unsigned long long u64;
#define EIO 5
#define EAGAIN 11
#define EBUSY 16
#define ENODEV 19
#define EOPNOTSUPP 95
#define ETIMEDOUT 110
#define ESTALE 116
#define BIT(n) (1U << (n))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define dev_dbg(...) do { } while (0)
#define KUNIT_STATIC_STUB_REDIRECT(...) do { } while (0)
#define dev_info(...) do { } while (0)
#define dev_warn(...) do { } while (0)
#define dev_err(...) do { } while (0)
#define msleep(ms) do { } while (0)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* --- Threads: they switch where they touch shared state. --- */
enum { FW, DRM, WORK, HOTPLUG, OTHER, NR_THREADS, NOBODY = -1 };
struct lk { bool held; };
static struct thread {
	ucontext_t ctx;
	void (*run)(void);
	struct lk *waits;
	bool used, started, done;
	char stack[32 << 10] __attribute__((aligned(16)));
} threads[NR_THREADS];
static ucontext_t scheduler;
static int current = NOBODY;
static unsigned int preemptions, max_preemptions = 1;

static const char *failure;
static bool runnable(int nr);
static void gone(int by);

static bool others(int nr)
{
	for (int i = 0; i < NR_THREADS; i++)
		if (i != nr && runnable(i))
			return true;
	return false;
}

/* Before every access to shared state: the other threads may come first. */
static void step(void)
{
	if (current == NOBODY)
		return;
	gone(current);
	if (threads[current].waits || (preemptions < max_preemptions && others(current)))
		swapcontext(&threads[current].ctx, &scheduler);
}

static struct lk *lock(void *p)
{
	struct lk *l = p;

	step();
	while (l->held) {
		if (current == NOBODY)
			abort();
		threads[current].waits = l;
		step();
	}
	if (current != NOBODY)
		threads[current].waits = NULL;
	l->held = true;
	return l;
}

static void unlock(struct lk **l) { (*l)->held = false; }

typedef struct lk spinlock_t;
typedef struct lk raw_spinlock_t;
struct mutex { struct lk l; };
#define NAME2(a, b) a##b
#define NAME(a, b) NAME2(a, b)
#define HELD __attribute__((cleanup(unlock), unused))
#define guard(type) guard_##type
#define guard_mutex(l) struct lk *NAME(held_, __LINE__) HELD = lock(l)
#define scoped_guard(type, l) \
	for (struct lk *scope_ HELD = lock(l), *once_ = scope_; once_; once_ = NULL)
#define mutex_lock(l) ((void)lock(l))
#define mutex_unlock(l) ((void)(((struct lk *)(l))->held = false))
#define lockdep_assert_held(l) do { \
	if (!((struct lk *)(l))->held) { \
		printf("FAIL line %d: " #l " is not held\n", __LINE__); \
		exit(1); \
	} \
} while (0)
#define spin_lock_irqsave(l, f) ((void)((f) = 0), (void)lock(l))
#define spin_unlock_irqrestore(l, f) ((void)(f), (void)((l)->held = false))
#define raw_spin_lock_irqsave spin_lock_irqsave
#define raw_spin_unlock_irqrestore spin_unlock_irqrestore

static bool is_shared(const volatile void *p);
#define READ_ONCE(x) ({ if (is_shared(&(x))) step(); (x); })
#define WRITE_ONCE(x, v) ({ if (is_shared(&(x))) step(); (x) = (v); })
#define xchg(p, v) ({ __typeof__(*(p)) old_; step(); old_ = *(p); *(p) = (v); old_; })
typedef struct { int v; } atomic_t;
#define atomic_read(a) ((a)->v)
#define atomic_inc(a) ((void)(a)->v++)
#define atomic_inc_return(a) (++(a)->v)

/* --- Time and work --- */
static long clock_ms;
enum { JIFFIES_AT_0 = 100000 };
#define jiffies ((unsigned long)clock_ms + JIFFIES_AT_0)
#define msecs_to_jiffies(ms) ((unsigned long)(ms))
#define time_before(a, b) ((long)((a) - (b)) < 0)
#define time_after(a, b) time_before(b, a)
#define system_freezable_wq NULL
#define system_dfl_wq NULL
struct work_struct { bool queued; };
struct delayed_work { struct work_struct work; bool pending, disabled; unsigned long due; };
struct completion { int unused; };

static struct delayed_work *to_delayed_work(struct work_struct *w)
{
	return container_of(w, struct delayed_work, work);
}

static void mod_delayed_work(void *wq, struct delayed_work *dw, unsigned long delay)
{
	(void)wq;
	step();
	dw->pending = !dw->disabled;
	dw->due = jiffies + delay;
}

static void queue_delayed_work(void *wq, struct delayed_work *dw, unsigned long delay)
{
	if (!dw->pending)
		mod_delayed_work(wq, dw, delay);
}

static bool due(const struct delayed_work *dw) { return dw->pending && dw->due <= jiffies; }
static void cancel_delayed_work(struct delayed_work *dw) { step(); dw->pending = false; }
static void enable_delayed_work(struct delayed_work *dw) { dw->disabled = false; }

/* Held by the hold's work while it runs: who cancels it "sync" waits for that. */
static struct lk work_runs;

static void cancel_delayed_work_sync(struct delayed_work *dw)
{
	struct lk *l;

	cancel_delayed_work(dw);
	l = lock(&work_runs);
	unlock(&l);
}

static void disable_delayed_work_sync(struct delayed_work *dw)
{
	dw->disabled = true;
	cancel_delayed_work_sync(dw);
}

static void schedule_work(struct work_struct *w) { w->queued = true; }
static void complete_all(struct completion *c) { (void)c; }

/* --- The driver --- */
@STATE@
@DEFINES@
@BLINK@
@WAITING@
@PRESENCE@

struct gpio_desc { int unused; };
struct platform_device { void *drvdata; };
struct phy;
struct mux_chip { struct mux_control *mux; };
struct mux_control { struct mux_chip *chip; };
struct typec_port { void *connector_np; };
struct apple_dcp_typec_route {
	struct apple_dcp *dcp;
	struct typec_port *port;
	struct phy *phy;
	struct mux_control *xbar, *active_xbar;
	int dptx_phy, mux_index, deactivate_error;
	bool deactivate_xbar_done, sleep_parked, tunnel, xbar_up, selected, dual_stream;
};
struct apple_connector {
	struct platform_device *dcp;
	bool connected, edid_live, edid_invalidation_pending;
	struct work_struct hotplug_wq, bl_sync_wq;
};
struct dcp_hdmi {
	struct apple_dcp *dcp;
	raw_spinlock_t lock;
	struct dcp_hdmi_blink blink;
	struct mutex unplug_lock;
	struct delayed_work work, unplug_work;
	struct dcp_hdmi_wait wait;
	bool bound, known, enabled, thread_woken, late_rising;
	u64 falling_ns, claimed_ns;
	int pulse_timer;
};
enum { DCP_FIRMWARE_V_26_6_DESKTOP = 1, DCP_FIRMWARE_V_27_0, DCP_FIRMWARE_V_14_7 };
enum { DRM_MODE_CONNECTOR_HDMIA = 1, DRM_MODE_CONNECTOR_USB };
struct apple_dcp {
	struct platform_device *dev;
	struct dcp_hdmi *hdmi;
	struct gpio_desc *hdmi_hpd;
	struct apple_connector *connector, *fixed_connector, *typec_connector;
	struct dcp_mode_state mode_state;
	struct apple_dcp_typec_route *active_typec_route;
	struct phy *phy;
	struct mux_control *xbar, *fixed_xbar, *direct_xbar_up;
	struct apple_dcp *peer_owner;
	struct mutex tb_lock, pmp_req_lock, hpd_mutex;
	u64 typec_generation, tb_generation;
	struct delayed_work pmp_req_wq;
	void *pmp_req_entry;
	enum { DCP_PMP_UNKNOWN, DCP_PMP_ASSERTED, DCP_PMP_WITHDRAWN } pmp_req_state;
	unsigned long pmp_req_asserted;
	bool pmp_req_crtc_on, pmp_req_internal;
	void *peer_reserved;
	raw_spinlock_t hdmi_presence_lock;
	struct dcp_fabric_presence hdmi_presence;
	enum dcp_fabric_presence_state hdmi_presence_prev;
	struct delayed_work hdmi_settle_wq, ext_plug_wq;
	struct work_struct ext_link_work;
	void *avep;
	struct completion typec_iomfb_hpd_ready, typec_display_ready;
	struct work_struct vblank_wq;
	struct { bool connected, release_timed_out, tile_hint; } dptxport[1];
	struct delayed_work hdmi_connect_retry_wq;
	atomic_t hdmi_connect_retry_gen;
	unsigned int hdmi_connect_retries;
	bool hdmi_yielded, ext_backlight, main_display, desktop_external, ext272_pipe_off, ext_relinking,
	     ext_plug_wait, typec_crtc_off, typec_cable_connected, typec_poweron_hpd,
	     hdmi_connect_retry_ready, external_native, crashed, quiescing, fixed_route_selected,
	     dptx_tunnel, tb_clock_ok, clamshell, t6041_ext_idle, external_error, external_power_attempted,
	     external_stopped, typec_follow_retiring, fixed_phy_off, clamshell_free, external;
	int fw_compat, nr_modes, swap_watchdog_retrains, dptx_phy, connector_type, fixed_connector_type, hdmi_hpd_irq,
	    hdmi_connect_retry_epoch, fixed_mux_index, dptx_dfp_port;
};

static struct gpio_desc gpio;
static struct platform_device pdev;
static struct mux_chip xbar_chip;
static struct mux_control xbar = { &xbar_chip };
static struct typec_port typec_port;
static struct apple_dcp_typec_route route;
static struct apple_dcp the_dcp, *const dcp = &the_dcp;
static struct dcp_hdmi port;
static struct apple_connector hdmi, typec;
static struct lk modeset_lock;
static struct mutex dcp_typec_fabric_lock;
/* The CRTC is on, or the desktop turned it off as its display went. */
static bool crtc_on, off_as_gone;
static unsigned int connects_time_out;
/* The firmware: has it the display plugged in, is it lit, does it tell if it refuses a mode? */
static bool fw_plugged, fw_lit, fw_silent, fw_busy, fw_told;
static unsigned int fw_calls, hotplugs;
static long unplugged_at;
/* It lost the link of a display that it had plugged in, and has not called back about that yet. */
static bool fw_owes;
/* The HPD line: since when it is low, and what the hold's work last read. */
static int hpd, hpd_errors;
static long hpd_fell;
static int hpd_read;
static long hpd_read_fell;
static long on_since, set_at, reported_at;
static bool shown;
/* A Type-C display is taking the pipeline or has it, and cannot be given it. */
static bool pipe_taken, route_fails;
/* One has no pipeline, and waits for this one. When it got it. */
static bool typec_waits;
static long typec_got_at;
/* dcp_hdmi_unbind() has returned. */
static bool unbound;
/* The firmware has plugged the HDMI display in, or it was lit, since the driver's start. */
static bool seen;
/* The loader's picture stays until a frame is shown. Whether the firmware has a display, by what that was told. */
static bool boot_picture, boot_has;

static void set_hpd(int level)
{
	if (hpd && !level)
		hpd_fell = clock_ms;
	hpd = level;
}

/* Held by the firmware's callback: what it was asked after that is answered after it, too. */
static struct lk fw_runs;

static bool is_shared(const volatile void *p)
{
	const volatile char *c = p;

	return (c >= (char *)&dcp->mode_state && c < (char *)(&dcp->mode_state + 1)) ||
	       (c >= (char *)&port && c < (char *)(&port + 1)) || p == &hdmi.connected ||
	       p == &dcp->active_typec_route || p == &dcp->hdmi_yielded || p == &dcp->connector ||
	       p == &dcp->typec_follow_retiring || p == &dcp->ext_relinking || p == &dcp->ext_plug_wait ||
	       p == &dcp->crashed;
}

static int gpiod_get_value_cansleep(struct gpio_desc *d)
{
	(void)d;
	step();
	if (current == WORK || current == NOBODY) {
		hpd_read = hpd_errors ? -EIO : hpd;
		hpd_read_fell = hpd_fell;
	}
	if (hpd_errors)
		return hpd_errors--, -EIO;
	return hpd;
}

/*
 * The metadata and the audio are the display's that has the pipeline. The hold's work and
 * the CRTC know only the HDMI display here.
 */
static void touches_pipe(void)
{
	if (pipe_taken && (current == WORK || current == DRM || current == HOTPLUG))
		failure = "what becomes of the HDMI display reaches the pipeline of a Type-C display";
}

static void *platform_get_drvdata(struct platform_device *p) { return p->drvdata; }
static struct platform_device *to_platform_device(struct platform_device *p) { return p; }
static bool dcp_is_typec_output(struct apple_dcp *d) { return d->active_typec_route; }
static bool dcp_hib_gated(struct apple_dcp *d) { (void)d; return false; }
static int dcp_fixed_hdmi_hpd_level(struct apple_dcp *d) { return gpiod_get_value_cansleep(d->hdmi_hpd); }
static int dcp_hdmi_hpd_value(struct apple_dcp *d) { return gpiod_get_value_cansleep(d->hdmi_hpd); }
static bool dcp_hdmi_settle_enabled(struct apple_dcp *d) { (void)d; return true; }
static bool dcp_typec_ordered_dual_stream(void) { return false; }
static bool dcp_typec_hybrid_first(void) { return false; }
static bool dcp_typec_safe_held(struct apple_dcp *d) { (void)d; return false; }
static bool dcp_peer_lent_v27(struct apple_dcp *d, bool *active) { (void)d; *active = false; return false; }
static bool iomfb_v14_7_external_failed(struct apple_dcp *d) { (void)d; return false; }
static void dcp_fabric_hybrid_kick(struct apple_dcp *d, unsigned int ms) { (void)d; (void)ms; }
#define dcp_fabric_run_capacity(available, notify, ctx) do { if (available) notify(ctx); } while (0)
static bool dcp_is_retained_external(struct apple_dcp *d) { (void)d; return false; }

static int dcp_pmp_write_locked(struct apple_dcp *d, bool on, const char *why)
{
	(void)why;
	d->pmp_req_state = on ? DCP_PMP_ASSERTED : DCP_PMP_WITHDRAWN;
	return 0;
}

@VOTE@
@CAPACITY@

/* The firmware has no display plugged in without a link, and calls back about that later. */
static void link_goes(void)
{
	dcp->dptxport[0].connected = false;
	if (fw_plugged) {
		unplugged_at = clock_ms;
		fw_owes = true;
	}
	fw_plugged = fw_lit = false;
}

static int dcp_dptx_release_locked(struct apple_dcp *d, u32 p)
{
	lockdep_assert_held(&d->hpd_mutex);
	if (d->dptxport[p].connected) {
		HELD struct lk *runs = lock(&fw_runs);

		link_goes();
	}
	return 0;
}

static void dcp_peer_release_26_6(struct apple_dcp *d) { (void)d; }
static int dcp_external_disconnect(struct apple_dcp *d, bool wait) { (void)d; (void)wait; return 0; }
@RELEASE@
static void av_service_unplug(struct apple_dcp *d) { (void)d; touches_pipe(); }
static void dcp_firmware_metadata_hotplug(struct apple_dcp *d, bool c) { (void)d; (void)c; touches_pipe(); }
static bool dcp_sink_metadata(struct apple_dcp *d) { (void)d; return true; }
static void dcp_desktop_metadata_new_sink(struct apple_dcp *d) { (void)d; touches_pipe(); }
static void dcp_boot_scanout_fw_hotplug(struct apple_dcp *d, bool c) { (void)d; boot_has = c; }
static bool dcp_external_hotplug(struct apple_dcp *d, bool c) { (void)d; (void)c; return false; }
static void dcp_typec_fw_hotplug(struct apple_dcp *d, bool c) { (void)d; (void)c; }
static bool dcp_typec_relink(struct apple_dcp *d) { (void)d; return false; }
static void dcp_modes_begin_attachment(struct apple_dcp *d) { (void)d; }
static void apple_connector_edid_set_live(struct apple_connector *c, bool live) { step(); c->edid_live = live; }
static void apple_connector_set_pipeline(struct apple_connector *c, struct platform_device *p) { c->dcp = p; }
static void dcp_bind_connector(struct apple_dcp *d, struct apple_connector *c) { step(); d->connector = c; }
static void dcp_typec_publish_owner(struct apple_dcp_typec_route *r, struct apple_connector *c, bool t)
{
	(void)r; (void)c; (void)t;
}
static void hrtimer_cancel(int *t) { (void)t; }
static void synchronize_irq(int irq) { (void)irq; }
static void dcp_boot_scanout_clear_unplugged(struct apple_dcp *d) { (void)d; }
static void dcp_boot_scanout_note_unplugged(struct apple_dcp *d) { (void)d; }
static bool _dcp_poweroff(struct apple_dcp *d, bool s) { (void)d; (void)s; return true; }
static void dcp_ext_idle_kick(struct apple_dcp *d) { (void)d; }

/* What a Type-C display needs besides the pipeline. */
static struct apple_connector *dcp_typec_route_connector(struct apple_dcp_typec_route *r, bool t)
{
	(void)r; (void)t;
	return &typec;
}

static void dcp_tb_events_retire(struct apple_dcp *d) { (void)d; }
static bool dcp_typec_route_no_dp_alt(struct apple_dcp_typec_route *r) { (void)r; return false; }
static int dcp_ext_idle_wake(struct apple_dcp *d) { (void)d; return 0; }
static int iomfb_m4_ext_idle_wake(struct apple_dcp *d) { (void)d; return 0; }
static void iomfb_m4_ext_idle_release(struct apple_dcp *d) { (void)d; }
static void dcp_firmware_metadata_connection(struct apple_dcp *d, u64 g, bool c) { (void)d; (void)g; (void)c; }
static int mux_control_deselect(struct mux_control *m) { (void)m; return 0; }
static int mux_control_select(struct mux_control *m, int s) { (void)m; (void)s; return 0; }
static int mux_control_try_select(struct mux_control *m, int s)
{
	(void)m; (void)s;
	step();
	/* From here on, the pipeline leads to the Type-C display. */
	pipe_taken = true;
	return route_fails ? -EIO : 0;
}

static int dcp_dpxbar_tunnel_select_source(struct mux_control *m, int s) { (void)m; (void)s; return 0; }
static int dcp_tunnel_prepare(struct apple_dcp_typec_route *r, struct mux_control *m) { (void)r; (void)m; return 0; }
static bool dcp_peer_claim_v27(struct apple_dcp *d) { (void)d; return true; }
static void dcp_peer_claim_done_v27(struct apple_dcp *d) { (void)d; }
static void dcp_clamshell_attached(struct apple_dcp *d, void *np) { (void)d; (void)np; }

/* After every step: has thread @by reported the display gone, and was it time for that? */
static void gone(int by)
{
	long low_for = hpd_read ? -1 : clock_ms - hpd_read_fell;

	if (hdmi.connected == shown)
		return;
	shown = hdmi.connected;
	if (shown)
		return;
	reported_at = clock_ms;
	if (by != WORK)
		return;
	if (on_since >= 0 && clock_ms < on_since + DCP_HDMI_HOLD_MS)
		failure = "reported within ten seconds of the power-on";
	else if (!dcp->mode_state.crtc_on && low_for < DCP_HDMI_OFF_UNPLUG_MS)
		failure = "reported in standby before HPD was low for three seconds";
	else if (dcp->mode_state.crtc_on && clock_ms < unplugged_at + DCP_HDMI_HOLD_MS &&
		 low_for < DCP_HDMI_HPD_DEBOUNCE_MS)
		failure = "reported with the plug not overdue and before HPD was low for half a second";
}

static void dcp_queue_hotplug(struct apple_connector *c) { c->hotplug_wq.queued = true; }

static void look(void);
static bool look_due(void);

@SESSION@

/* A call to the firmware takes a while, in which the hold's work goes on. */
static void takes(long ms)
{
	for (long end = clock_ms + ms; clock_ms < end; clock_ms++) {
		if (look_due())
			look();
		gone(WORK);
	}
}

/*
 * dcp_dptx_connect_report() and dcp_dptx_connect_raw(). A port that has its link asks for
 * nothing. A connect that times out takes two seconds.
 */
static int dcp_dptx_connect(struct apple_dcp *d, u32 p)
{
	struct dcp_fabric_session session;
	int ret = 0;

	scoped_guard(mutex, &d->hpd_mutex)
		session = dcp_session_locked(d);
	scoped_guard(mutex, &d->hpd_mutex) {
		if (!dcp_session_valid_locked(d, session, false)) {
			ret = -ESTALE;
		} else if (!d->dptxport[p].connected && connects_time_out) {
			connects_time_out--;
			takes(2000);
			ret = -ETIMEDOUT;
		} else {
			d->dptxport[p].connected = true;
		}
	}
	return ret;
}

static int dcp_fabric_hdmi_retry(struct apple_dcp *d) { return hpd > 0 ? dcp_dptx_connect(d, 0) : -ENODEV; }

static void dcp_handle_hotplug_actions(struct apple_dcp *d, unsigned int action)
{
	if (action & DCP_HOTPLUG_NOTIFY)
		dcp_queue_hotplug(d->connector);
}

static void disconnected_hpd_event(struct apple_connector *con);
@PLUG_DONE@
@FUNCTIONS@

@DISCONNECT@
@GONE@
@CALLBACK@
@YIELD@
@RECONNECT@
#define route route_
@TAKE@
#undef route

/* dcp_typec_pipeline_freed(): a Type-C display that waits takes the pipeline, if that is free. */
static void typec_plugged_in(void);
@AVAILABLE@
static void dcp_hdmi_capacity_available(void *ctx)
{
	(void)ctx;
	if (!typec_waits || !dcp_typec_route_available(&route))
		return;
	typec_waits = false;
	typec_got_at = clock_ms;
	typec_plugged_in();
}

@SETTLE@

/* dcp_fabric_hdmi_resume(): the HPD interrupt is on again, and may have missed an edge. */
static void hpd_resumes(void)
{
	HELD struct lk *held = lock(&dcp_typec_fabric_lock);
	u64 generation = dcp_hdmi_edge(dcp);

	dcp_hdmi_sample(dcp, generation, gpiod_get_value_cansleep(dcp->hdmi_hpd));
}

/* The works of the pipeline around a sleep, as far as they are about HDMI */
static void dcp_disable_typec_work(struct apple_dcp *d)
{
	dcp_hdmi_disable(d);
	d->hdmi_settle_wq.disabled = true;
	cancel_delayed_work(&d->hdmi_settle_wq);
}

static void dcp_enable_typec_work(struct apple_dcp *d)
{
	enable_delayed_work(&d->hdmi_settle_wq);
	dcp_hdmi_enable(d);
}

/* On some Macs a work sets the link up again after a sleep. */
static int iomfb_system_power_v26_6_desktop(struct apple_dcp *d, bool on) { (void)d; (void)on; return 0; }
static void dcp_fixed_phy_up(struct apple_dcp *d) { (void)d; }
static bool dcp_fixed_hdmi(struct apple_dcp *d) { (void)d; return true; }
static void av_service_connect(struct apple_dcp *d) { (void)d; }
static int dcp_enable_dp2hdmi_hpd(struct apple_dcp *d)
{
	dcp_fixed_hdmi_reconnect(d, true);
	takes(300);
	hpd_resumes();
	return 0;
}

@LINK_WORK@

/* With fw_runs held: it says one thing at a time. */
static void fw_calls_back(bool plugged)
{
	bool relinking = dcp->ext_relinking;
	u64 connected = plugged;

	/* Without a link there is nothing to plug in. */
	if (plugged && !dcp->dptxport[0].connected)
		return;
	/* That a display left comes before the plug of the next one. */
	if (plugged && fw_owes)
		fw_calls_back(false);
	fw_busy = true;
	fw_calls++;
	if (!plugged)
		fw_owes = false;
	if (fw_plugged && !plugged)
		unplugged_at = clock_ms;
	fw_plugged = plugged;
	fw_told = plugged;
	fw_lit = false;
	dcpep_cb_hotplug(dcp, &connected);
	fw_busy = false;
	if (plugged)
		seen = true;
	else if (!seen && hdmi.connected)
		failure = "a display stays that nobody has plugged in since the driver's start";
	if (boot_picture && !relinking && boot_has != plugged)
		failure = "the loader's picture is not told what the firmware has";
	gone(FW);
}

static void fw_hotplug(bool plugged)
{
	HELD struct lk *runs = lock(&fw_runs);

	fw_calls_back(plugged);
}

/* dcp_crtc_modeset(): the firmware takes the mode only of a display that it has plugged in. */
static int modeset(void)
{
	/* Only the mode of an HDMI display waits for the plug. */
	bool unplugged = !fw_told && !fw_busy && !dcp->active_typec_route;
	unsigned int calls = fw_calls;

@RELINKING@
@WAIT@
	dcp_mode_begin(&dcp->mode_state);
	step();
	fw_lit = fw_plugged;
	if (unplugged && calls == fw_calls && !dcp->active_typec_route)
		failure = "a mode is set that the firmware has to refuse, as it told before";
	if (fw_lit) {
		set_at = clock_ms;
		boot_picture = false;
	}
	step();
	dcp_handle_hotplug_actions(dcp, dcp_mode_finish(&dcp->mode_state, fw_lit || fw_silent,
							&dcp->connector->connected));
	return 0;
}

/* dcp_poweron() and dcp_crtc_poweroff(), as far as they are about HDMI. A Type-C display has its own part there. */
static int poweron(void)
{
@POWERON@
	}
	return 0;
}

static bool poweroff(void)
{
@POWEROFF@
	return false;
}

static void crtc(bool on)
{
	HELD struct lk *held = lock(&modeset_lock);
	bool was_on = crtc_on;
	long now = clock_ms;

	crtc_on = on;
	if (on)
		seen = true;
	if (!on) {
		on_since = -1;
		poweroff();
		return;
	}
	poweron();
	if (!was_on)
		on_since = now;
	modeset();
}

/*
 * dcp_hotplug(): a display that is connected gets its mode again, if its CRTC is on. The desktop
 * hears of it, too: it turns the CRTC of a display off that is gone, and on again as it returns.
 */
static void hotplug_work(void)
{
	bool turn_off = false, turn_on = false;

	scoped_guard(mutex, &modeset_lock) {
		struct apple_connector *connector = dcp->connector;

		connector->hotplug_wq.queued = false;
		if (++hotplugs > 1000) {
			failure = "the mode is set over and over";
			return;
		}
		if (READ_ONCE(connector->connected)) {
			turn_on = off_as_gone;
			if (crtc_on &&
@RELINKED@ &&
@RETRAIN@)
				modeset();
		} else {
			turn_off = crtc_on;
		}
	}
	if (!turn_off && !turn_on)
		return;
	off_as_gone = turn_off;
	crtc(turn_on);
	/* A Type-C display that is taking the pipeline releases that link itself. */
	if (turn_off && !hpd && !dcp->active_typec_route && !dcp->typec_follow_retiring && !hdmi.connected &&
	    dcp->dptxport[0].connected)
		failure = "a display that is gone keeps its link";
}

static void typec_takes_pipe(void)
{
	bool moving = dcp->typec_follow_retiring;

	if (dcp_typec_route_activate(&route, &xbar))
		pipe_taken = false;
	else if (dcp->dptxport[0].connected)
		failure = "the link of the HDMI display is back in the takeover, and the Type-C display stays dark";
	if (dcp->typec_follow_retiring != moving)
		failure = "a takeover says when the move is over that it is a part of";
}

/* As a part of a larger move, such as dcp_typec_follow_crtc() */
static void typec_moves_in(void)
{
	WRITE_ONCE(dcp->typec_follow_retiring, true);
	typec_takes_pipe();
	WRITE_ONCE(dcp->typec_follow_retiring, false);
}

/* As the last resort of a reclaim: dcp_reclaim_lost() */
static void typec_fails(void)
{
	route_fails = true;
	typec_takes_pipe();
	if (hpd)
		dcp_dptx_connect(dcp, 0);
}

/*
 * dcp_dptx_disconnect_oob() and dcp_typec_route_deactivate(). The HDMI display is connected
 * again, if it is there.
 */
static void typec_leaves_pipe(void)
{
	const bool ended_attachment = true;

	disconnected_hpd_event(dcp->connector);
	dcp_dptx_disconnect(dcp, 0);
	pipe_taken = false;
#define route (&route)
@LEAVE@
#undef route
	if (hpd)
		dcp_dptx_connect(dcp, 0);
}

/* The callbacks of a race that are still to come. */
static unsigned int fw_next, fw_last;

/*
 * The Type-C display is plugged in. What the firmware had to tell of the HDMI display comes
 * before that, or never.
 */
static void typec_plugged_in(void)
{
	typec_takes_pipe();
	dcp_dptx_connect(dcp, 0);
	fw_next = fw_last;
	fw_hotplug(true);
}

static bool look_due(void) { return due(&port.unplug_work); }

static void look(void)
{
	HELD struct lk *runs = lock(&work_runs);

	if (!look_due())
		return;		/* cancelled before it began */
	port.unplug_work.pending = false;
	if (!unbound)
		dcp_hdmi_unplug_work(&port.unplug_work.work);
	if (unbound)
		failure = "the look at a held unplug outlives the unbind";
}

static void hpd_edge(int level)
{
	u64 generation;

	step();
	set_hpd(level);
	generation = dcp_hdmi_edge(dcp);
	dcp_hdmi_sample(dcp, generation, level);
	dcp_hdmi_connect_retry_cancel(dcp);
	if (level)
		dcp_hdmi_hpd_observed(dcp, true, false);
	dcp_hdmi_hpd_observed(dcp, level, level);
	if (level)
		dcp_dptx_connect(dcp, 0);
}

/*
 * A sleep that takes the link. The converter is off in it, so HPD is low, and comes back
 * with the display if that is still there.
 */
static void sleep_and_wake(bool there)
{
	dcp_disable_typec_work(dcp);
	link_goes();
	fw_owes = false;	/* it is down */
	set_hpd(0);
	clock_ms += 10;
	set_hpd(there);
	dcp_enable_typec_work(dcp);
	dcp_fixed_hdmi_reconnect(dcp, false);
	hpd_resumes();
}

/* The same where the driver's works go on: dcp_s2r_13_5_resume() */
static void restart(void)
{
	link_goes();
	fw_owes = false;
	dcp_fixed_hdmi_reconnect(dcp, false);
}

/* One that leaves the link alone, and in which the display may be pulled. */
static void light_sleep(bool there)
{
	dcp_disable_typec_work(dcp);
	clock_ms += 1000;
	set_hpd(there);
	dcp_enable_typec_work(dcp);
	hpd_resumes();
}

/* dcp_ext_link_down(), on the way into a sleep after which a work sets the link up again */
static void link_down(void)
{
	WRITE_ONCE(dcp->ext_relinking, true);
	dcp_disable_typec_work(dcp);
	link_goes();
	fw_owes = false;
}

/* dcp_ext_start_one() queues that work. It waits for the plug for a while. */
static void link_work(void)
{
	WRITE_ONCE(dcp->mode_state.valid, false);
	dcp_ext_link_work(&dcp->ext_link_work);
}

static void plug_wait_ends(void)
{
	dcp->ext_plug_wq.pending = false;
	dcp_ext_plug_work(&dcp->ext_plug_wq.work);
}

/* Ten seconds after HPD fell, a Type-C display that waits is offered the pipeline. */
static void offers_pipe(void)
{
	if (!due(&dcp->hdmi_settle_wq))
		return;
	dcp->hdmi_settle_wq.pending = false;
	dcp_hdmi_settle_work(&dcp->hdmi_settle_wq.work);
}

/* The DRM device goes, and its connectors with it. The firmware may still call back. */
static void unbinds(void)
{
	dcp_hdmi_unbind(dcp);
	unbound = true;
}

static void unlink(void)
{
@UNLINK@
}

/* dcp_rtk_crashed() */
static void crashes(void)
{
	WRITE_ONCE(dcp->crashed, true);
	step();
@CRASH@
}

/* dcp_swap_watchdog(), as dcp_retrain_oob(): the mode has to be set again. */
static void loses_frame(void)
{
	dcp_mode_invalidate(&dcp->mode_state);
	dcp_queue_hotplug(dcp->connector);
}

/*
 * The display is there with its HPD high, and plugged in: lit long ago, never lit, or only
 * by the loader, as the driver starts.
 */
enum past { ONCE_LIT, NEVER_LIT, LOADERS };

static void reset(enum past past)
{
	bool lit = past == ONCE_LIT;

	memset(&the_dcp, 0, sizeof(the_dcp));
	memset(&port, 0, sizeof(port));
	memset(&typec, 0, sizeof(typec));
	memset(&route, 0, sizeof(route));
	xbar_chip.mux = &xbar;
	pdev.drvdata = dcp;
	hdmi = (struct apple_connector){ .dcp = &pdev, .connected = true, .edid_live = past != LOADERS };
	dcp->dev = &pdev;
	dcp->hdmi = &port;
	dcp->hdmi_hpd = &gpio;
	dcp->connector = dcp->fixed_connector = &hdmi;
	dcp->mode_state.valid = lit;
	dcp->dptxport[0].connected = true;
	dcp->hdmi_connect_retry_ready = true;
	dcp->pmp_req_entry = &pdev;
	dcp->pmp_req_state = DCP_PMP_ASSERTED;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->hdmi_presence.state = dcp->hdmi_presence_prev = DCP_FABRIC_PRESENT;
	route.dcp = dcp;
	route.port = &typec_port;
	route.xbar = &xbar;
	port.dcp = dcp;
	/* The other locks are in the DCP. */
	modeset_lock.held = work_runs.held = fw_runs.held = dcp_typec_fabric_lock.l.held = false;
	crtc_on = fw_lit = lit;
	fw_plugged = fw_told = true;
	fw_busy = fw_owes = pipe_taken = route_fails = unbound = off_as_gone = typec_waits = false;
	hpd = hpd_read = 1;
	hpd_errors = 0;
	connects_time_out = hotplugs = 0;
	on_since = reported_at = set_at = typec_got_at = unplugged_at = -1;
	shown = true;
	failure = NULL;
	clock_ms = -60000;
	dcp_hdmi_bind(dcp);
	dcp_hdmi_enable(dcp);
	if (lit)
		dcp_hdmi_set_crtc(dcp, true);
	else if (past == NEVER_LIT)
		dcp_hdmi_replugged(dcp);
	seen = past != LOADERS;
	boot_picture = !lit;
	boot_has = true;
	clock_ms = 0;
}

/* dcp_enable_dp2hdmi_hpd(): the loader's display is released, and then connected anew. */
static void driver_starts(void)
{
	link_goes();
	dcp_fixed_hdmi_reconnect(dcp, true);
}

/* When the next thing happens by itself, at @end at the latest */
static long next_time(long end)
{
	const struct delayed_work *works[] = { &port.unplug_work, &dcp->hdmi_connect_retry_wq, &dcp->ext_plug_wq,
					       &dcp->hdmi_settle_wq, &dcp->pmp_req_wq };

	if (fw_owes || (!unbound && dcp->connector->hotplug_wq.queued))
		return clock_ms + 1;
	for (unsigned int i = 0; i < ARRAY_SIZE(works); i++)
		if (works[i]->pending)
			end = min(end, (long)works[i]->due - JIFFIES_AT_0);
	return end > clock_ms ? end : clock_ms + 1;
}

/* Let @ms pass, one thing at a time. The hotplug work runs at once. */
static void pass(long ms)
{
	long end = clock_ms + ms;

	for (;; clock_ms = next_time(end)) {
		if (look_due())
			look();
		gone(WORK);
		if (fw_owes)
			fw_hotplug(false);
		if (due(&dcp->pmp_req_wq)) {
			dcp->pmp_req_wq.pending = false;
			dcp_pmp_work(&dcp->pmp_req_wq.work);
		}
		if (due(&dcp->hdmi_connect_retry_wq)) {
			dcp->hdmi_connect_retry_wq.pending = false;
			dcp_hdmi_connect_retry_work(&dcp->hdmi_connect_retry_wq.work);
		}
		if (due(&dcp->ext_plug_wq))
			plug_wait_ends();
		offers_pipe();
		while (!unbound && dcp->connector->hotplug_wq.queued)
			hotplug_work();
		if (clock_ms >= end)
			break;
	}
}

/* --- 1. Timelines --- */
enum kind { END, UNLIT_, LOADER, START, CRTC_ON, CRTC_OFF, UNPLUG, PLUG, LOW, HIGH, LINE_LOW, LINE_HIGH, HPD_FAILS, SLEEP,
	    SLEEP_GONE, LIGHT_SLEEP, LIGHT_SLEEP_GONE, RESTART, TYPEC, TYPEC_LEAVES, TYPEC_WAITS, UNBIND, LINK_DOWN, LINK_WORK,
	    LINK_FAILS, LINK_FAILS_TWICE, LINK_FAILS_ALWAYS };
struct event { long t; enum kind kind; };

static int timeline(int line, const char *name, const struct event *ev, long want_set, long want_reported,
		    long want_typec)
{
	reset(ev->kind == UNLIT_ ? NEVER_LIT : ev->kind == LOADER ? LOADERS : ONCE_LIT);
	for (; ev->kind != END; ev++) {
		pass(ev->t - clock_ms);
		switch (ev->kind) {
		case START: driver_starts(); break;
		case CRTC_ON: case CRTC_OFF: crtc(ev->kind == CRTC_ON); break;
		case UNPLUG: case PLUG: fw_hotplug(ev->kind == PLUG); break;
		case LOW: case HIGH: hpd_edge(ev->kind == HIGH); break;
		/* The handler comes later, or not at all. */
		case LINE_LOW: case LINE_HIGH: set_hpd(ev->kind == LINE_HIGH); break;
		case HPD_FAILS: hpd_errors = 1; break;
		case SLEEP: case SLEEP_GONE: sleep_and_wake(ev->kind == SLEEP); break;
		case LIGHT_SLEEP: case LIGHT_SLEEP_GONE: light_sleep(ev->kind == LIGHT_SLEEP); break;
		case RESTART: restart(); break;
		case TYPEC: typec_takes_pipe(); break;
		case TYPEC_LEAVES: typec_leaves_pipe(); break;
		case TYPEC_WAITS: typec_waits = true; break;
		case UNBIND: unbinds(); unlink(); break;
		case LINK_DOWN: link_down(); break;
		case LINK_WORK: link_work(); break;
		case LINK_FAILS: case LINK_FAILS_TWICE: case LINK_FAILS_ALWAYS:
			/* The port has no link, and the next connects time out. */
			link_goes();
			fw_owes = false;
			connects_time_out = ev->kind == LINK_FAILS ? 1 : ev->kind == LINK_FAILS_TWICE ? 2 : 1000;
			break;
		case UNLIT_: case LOADER: case END: break;
		}
		gone(NOBODY);
	}
	pass(40000);
	if (!failure && crtc_on && dcp->mode_state.unplug_held)
		failure = "an unplug is held for good";
	if (!failure && dcp->active_typec_route && hdmi.connected)
		failure = "the HDMI display stays connected without its pipeline";
	if (!failure && dcp->active_typec_route && dcp->pmp_req_state != DCP_PMP_ASSERTED)
		failure = "the Type-C display has lost its power vote";
	if (typec_got_at != want_typec) {
		printf("FAIL line %d: %s: a Type-C display that waits gets the pipeline at %ld ms, want %ld\n",
		       line, name, typec_got_at, want_typec);
		return 1;
	}
	if (failure || set_at != want_set || reported_at != want_reported || port.unplug_work.pending) {
		printf("FAIL line %d: %s: mode set at %ld ms, unplug reported at %ld ms, want %ld and %ld%s%s\n",
		       line, name, set_at, reported_at, want_set, want_reported, failure ? ": " : "",
		       failure ? failure : "");
		return 1;
	}
	printf("ok %s\n", name);
	return 0;
}

#define TIMELINE(name, want_set, want_reported, ...) \
	fails += timeline(__LINE__, name, (const struct event[]){ __VA_ARGS__, { 0, END } }, want_set, want_reported, -1)
/* A Type-C display waits for the pipeline. The mode set is its own, if it gets that and the CRTC was on. */
#define WAITING(name, want_set, want_reported, want_typec, ...) \
	fails += timeline(__LINE__, name, (const struct event[]){ { 0, TYPEC_WAITS }, __VA_ARGS__, { 0, END } }, \
			  want_set, want_reported, want_typec)
/* Off, and the firmware reports the unplug. */
#define STANDBY_ { 0, CRTC_OFF }, { 100, UNPLUG }
/* The converter blinks HPD after the power-on, and the firmware reports the unplug 10.7 s after that. */
#define BLINK_EARLY { 0, CRTC_OFF }, { 0, CRTC_ON }, { 590, LOW }, { 2706, HIGH }
#define BLINK BLINK_EARLY, { 10730, UNPLUG }

static int timelines(void)
{
	int fails = 0;

	/* The start releases the loader's display. Until its plug nobody knows it, so this is no standby. */
	TIMELINE("start", 7000, 100, { 0, LOADER }, { 100, START }, { 6900, PLUG }, { 7000, CRTC_ON });
	TIMELINE("start, pulled just before", -1, 100, { 0, LOADER }, { 90, LOW }, { 100, START });
	TIMELINE("start, then a sleep, never lit", 30000, 100, { 0, LOADER }, { 100, START }, { 6900, PLUG }, { 20000, UNPLUG },
		 { 20100, SLEEP }, { 27000, PLUG }, { 30000, CRTC_ON });
	TIMELINE("lit without a plug, then standby", 1000, -1, { 0, LOADER }, { 1000, CRTC_ON }, { 2000, CRTC_OFF },
		 { 2100, UNPLUG });
	/* In standby the display is gone once HPD was low for three seconds without a break. */
	TIMELINE("standby, gone", -1, 3100, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG });
	TIMELINE("standby, gone, unplugs repeated", -1, 3100, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG },
		 { 2000, UNPLUG }, { 3000, UNPLUG });
	TIMELINE("standby pulse", -1, -1, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG }, { 1000, HIGH }, { 1100, PLUG });
	TIMELINE("standby pulse, then gone", -1, 5500, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG }, { 1000, HIGH },
		 { 1100, PLUG }, { 2400, LOW }, { 2500, UNPLUG });
	TIMELINE("standby, two pulses without a plug", -1, 5200, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG },
		 { 2000, HIGH }, { 2200, LOW });
	TIMELINE("standby, low as it is looked at", -1, -1, STANDBY_, { 20000, LINE_LOW }, { 20000, UNPLUG },
		 { 20010, LOW }, { 21000, HIGH });
	TIMELINE("standby, gone, repeated before the handler", -1, 23010, STANDBY_, { 20000, LINE_LOW },
		 { 20000, UNPLUG }, { 20010, LOW });
	TIMELINE("standby, a glitch that only its edge tells", -1, 5500, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG },
		 { 2500, LOW });
	TIMELINE("standby, HPD unknown, then low", -1, 6600, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG },
		 { 200, HPD_FAILS });
	TIMELINE("standby, HPD unknown, then high", -1, -1, { 0, CRTC_OFF }, { 50, HPD_FAILS }, { 100, UNPLUG });
	TIMELINE("standby, gone an hour later", -1, 63000, STANDBY_, { 60000, LOW });
	TIMELINE("light again after standby", 20000, -1, STANDBY_, { 1000, PLUG }, { 20000, CRTC_ON });
	TIMELINE("never lit, pulled", -1, 4010, { 0, UNLIT_ }, { 1000, LOW }, { 1010, UNPLUG });
	/* The CRTC comes on with an unplug held: the mode set waits for the plug, or the display is gone. */
	TIMELINE("TV in standby", 26800, -1, STANDBY_, { 20000, CRTC_ON }, { 26800, PLUG });
	TIMELINE("TV in standby, HPD blinks", 26800, -1, STANDBY_, { 20000, CRTC_ON }, { 20590, LOW }, { 22200, HIGH },
		 { 26800, PLUG });
	TIMELINE("no plug after the power-on", -1, 30000, STANDBY_, { 20000, CRTC_ON });
	TIMELINE("no plug after the power-on, HPD low", -1, 12000, STANDBY_, { 2000, LOW }, { 2000, CRTC_ON });
	TIMELINE("plug after that report", 35000, 30000, STANDBY_, { 20000, CRTC_ON }, { 35000, PLUG });
	TIMELINE("unplug repeated after the power-on", -1, 30000, STANDBY_, { 20000, CRTC_ON }, { 29000, UNPLUG });
	TIMELINE("off again", -1, 60000, STANDBY_, { 20000, CRTC_ON }, { 25000, CRTC_OFF }, { 50000, CRTC_ON });
	TIMELINE("off again, HPD low", -1, 25000, STANDBY_, { 20000, CRTC_ON }, { 24000, LOW }, { 25000, CRTC_OFF });
	TIMELINE("off again, HPD low soon", -1, 30000, STANDBY_, { 20000, CRTC_ON }, { 25000, CRTC_OFF }, { 26000, LOW });
	/* After the converter's power-up blink. */
	TIMELINE("blink", 11236, -1, BLINK, { 11236, PLUG });
	TIMELINE("blink, unplugs repeated", 11236, -1, BLINK, { 11000, UNPLUG }, { 11236, PLUG });
	TIMELINE("blink, no plug", 0, 20730, BLINK);
	TIMELINE("blink, gone", 0, 12500, BLINK, { 12000, LOW });
	TIMELINE("blink, gone, HPD unknown once", 0, 13500, BLINK, { 12000, LOW }, { 12400, HPD_FAILS });
	TIMELINE("blink, no plug, HPD falls at the end", 0, 20730, BLINK, { 20500, LOW });
	TIMELINE("blink, low as it is looked at", 15000, -1, BLINK, { 12000, LINE_LOW }, { 12000, UNPLUG }, { 12010, LOW },
		 { 12300, HIGH }, { 15000, PLUG });
	TIMELINE("blink, then standby", 0, -1, BLINK, { 11000, CRTC_OFF });
	TIMELINE("blink, its unplug after another power-on", 17000, -1, BLINK_EARLY, { 9800, CRTC_OFF }, { 10000, CRTC_ON },
		 { 10200, UNPLUG }, { 10590, LOW }, { 12700, HIGH }, { 17000, PLUG });
	TIMELINE("the same, gone", 10000, 20000, BLINK_EARLY, { 9800, CRTC_OFF }, { 10000, CRTC_ON },
		 { 10200, UNPLUG }, { 10590, LOW });
	TIMELINE("no blink", 0, 10730, { 0, CRTC_ON }, { 10730, UNPLUG });
	TIMELINE("a second unplug", 11236, 11800, BLINK, { 11236, PLUG }, { 11800, UNPLUG });
	/* A sleep with the CRTC off. HPD tells nothing in the ten seconds after it. */
	TIMELINE("sleep", -1, -1, STANDBY_, { 1000, SLEEP });
	TIMELINE("sleep, HPD blinks long", -1, -1, STANDBY_, { 1000, SLEEP }, { 1500, LOW }, { 5000, HIGH });
	TIMELINE("sleep, pulled in it", -1, 1010, STANDBY_, { 1000, SLEEP_GONE });
	TIMELINE("sleep, pulled after it", -1, 11010, STANDBY_, { 1000, SLEEP }, { 2000, LOW });
	TIMELINE("sleep, lit, plugged in", 8000, -1, STANDBY_, { 1000, SLEEP }, { 1700, CRTC_ON }, { 8000, PLUG });
	TIMELINE("sleep, unplug never reported", 8000, -1, { 0, CRTC_OFF }, { 1000, SLEEP }, { 1700, CRTC_ON },
		 { 8000, PLUG });
	TIMELINE("sleep, unplug never reported, no plug", -1, 11700, { 0, CRTC_OFF }, { 1000, SLEEP }, { 1700, CRTC_ON });
	TIMELINE("sleep, never lit", -1, -1, { 0, UNLIT_ }, { 900, UNPLUG }, { 1000, SLEEP }, { 8000, PLUG });
	TIMELINE("firmware restart, HPD blinks long", -1, -1, { 0, CRTC_OFF }, { 1000, RESTART }, { 1500, LOW },
		 { 5000, HIGH }, { 8000, PLUG });
	TIMELINE("light sleep", -1, -1, STANDBY_, { 1000, LIGHT_SLEEP });
	TIMELINE("light sleep, pulled in it", -1, 12000, STANDBY_, { 1000, LIGHT_SLEEP_GONE });
	/* Somebody else gets the pipeline, or nobody. */
	TIMELINE("a Type-C display takes the pipeline", -1, 200, STANDBY_, { 200, TYPEC });
	TIMELINE("a Type-C display takes the pipeline, HPD low", -1, 200, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG },
		 { 200, TYPEC });
	TIMELINE("a Type-C display takes the pipeline and leaves it", 12000, 200, STANDBY_, { 200, TYPEC },
		 { 10000, TYPEC_LEAVES }, { 11000, PLUG }, { 12000, CRTC_ON });
	TIMELINE("a Type-C display had the pipeline, later HPD falls in standby", -1, 15000, { 0, CRTC_OFF }, { 90, LOW },
		 { 100, UNPLUG }, { 200, TYPEC }, { 5000, LINE_HIGH }, { 10000, TYPEC_LEAVES }, { 11000, PLUG },
		 { 12000, LINE_LOW }, { 12000, UNPLUG });
	/* One that waits is offered it ten seconds after HPD fell, and not before the HDMI display has left. */
	WAITING("pulled in standby", -1, 23000, 30000, STANDBY_, { 20000, LOW });
	WAITING("pulled in standby, lit soon after", 40000, 32900, 40000, STANDBY_, { 20000, LOW }, { 22900, CRTC_ON });
	WAITING("pulled in standby, lit, and off before the report", -1, 29950, 39900, STANDBY_, { 19900, LOW },
		{ 20000, CRTC_ON }, { 29950, CRTC_OFF });
	WAITING("pulled in a blink, reported late", 20590, 11000, 20590, { 0, CRTC_OFF }, { 0, CRTC_ON }, { 590, LOW },
		{ 11000, UNPLUG });
	WAITING("pulled in a sleep", -1, 1010, 11010, STANDBY_, { 1000, SLEEP_GONE });
	WAITING("pulled after a sleep", -1, 13000, 20000, STANDBY_, { 1000, SLEEP }, { 10000, LOW });
	WAITING("pulled and plugged in again", -1, 23000, -1, STANDBY_, { 20000, LOW }, { 25000, HIGH }, { 31000, PLUG });
	WAITING("no plug, and HPD is high", -1, 30000, -1, STANDBY_, { 20000, CRTC_ON });
	TIMELINE("the driver is unbound", -1, -1, { 0, CRTC_OFF }, { 90, LOW }, { 100, UNPLUG }, { 200, UNBIND });
	/* A sleep after which a work sets the link up. The CRTC goes on and off before it is done. */
	TIMELINE("link work, no plug", -1, 12000, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 100, UNPLUG }, { 1500, CRTC_ON },
		 { 2000, LINK_WORK });
	TIMELINE("link work, pulled before the plug", -1, 12000, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 100, UNPLUG },
		 { 1500, CRTC_ON }, { 2000, LINK_WORK }, { 6000, LOW });
	TIMELINE("link work, no plug, lit later", -1, 15000, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 100, UNPLUG },
		 { 2000, LINK_WORK }, { 5000, CRTC_ON });
	TIMELINE("link work, plug", 5000, -1, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 100, UNPLUG }, { 1500, CRTC_ON },
		 { 2000, LINK_WORK }, { 5000, PLUG });
	TIMELINE("link work, pulled while lit", 5000, 60100, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 100, UNPLUG },
		 { 1500, CRTC_ON }, { 2000, LINK_WORK }, { 5000, PLUG }, { 60000, LOW }, { 60100, UNPLUG });
	TIMELINE("link work, in standby by then", -1, -1, { 0, LINK_DOWN }, { 1500, CRTC_OFF }, { 2000, LINK_WORK },
		 { 5000, PLUG }, { 20000, UNPLUG });
	TIMELINE("link work, in standby again, no plug", -1, 43000, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 100, UNPLUG },
		 { 1500, CRTC_ON }, { 2000, LINK_WORK }, { 4000, CRTC_OFF }, { 40000, LOW });
	TIMELINE("link work, in standby, lit again", 46800, -1, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 100, UNPLUG },
		 { 1500, CRTC_ON }, { 2000, LINK_WORK }, { 4000, CRTC_OFF }, { 40000, CRTC_ON }, { 46800, PLUG });
	/* The firmware did not get to report the unplug on the way into that sleep. */
	TIMELINE("link work, unplug never reported", 5000, -1, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 1500, CRTC_ON },
		 { 2000, LINK_WORK }, { 5000, PLUG });
	TIMELINE("link work, unplug never reported, no plug", -1, 12000, { 0, CRTC_OFF }, { 90, LINK_DOWN },
		 { 1500, CRTC_ON }, { 2000, LINK_WORK });
	TIMELINE("link work, unplug never reported, late plug", 14000, 12000, { 0, CRTC_OFF }, { 90, LINK_DOWN },
		 { 1500, CRTC_ON }, { 2000, LINK_WORK }, { 14000, PLUG });
	TIMELINE("link work, pulled in the sleep", -1, 12000, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 500, LINE_LOW },
		 { 1500, CRTC_ON }, { 2000, LINK_WORK });
	TIMELINE("link work, pulled in the sleep, not lit", -1, 12000, { 0, CRTC_OFF }, { 90, LINK_DOWN },
		 { 500, LINE_LOW }, { 2000, LINK_WORK });
	WAITING("link work, pulled in the sleep", -1, 12000, 12300, { 0, CRTC_OFF }, { 90, LINK_DOWN }, { 500, LINE_LOW },
		{ 2000, LINK_WORK });
	/* Nothing puts the end off for ever. */
#define FLAP(t) { t, LOW }, { (t) + 600, HIGH }
#define FLAPS(t) FLAP(t), FLAP((t) + 3000), FLAP((t) + 6000), FLAP((t) + 9000), FLAP((t) + 12000), FLAP((t) + 15000)
	TIMELINE("HPD flaps after the power-on", -1, 30000, STANDBY_, { 20000, CRTC_ON }, FLAPS(23000));
	TIMELINE("powered on again and again", -1, 30000, STANDBY_, { 20000, CRTC_ON }, { 23000, CRTC_ON },
		 { 26000, CRTC_ON }, { 29000, CRTC_ON }, { 32000, CRTC_ON });
	TIMELINE("HPD flaps in standby, then gone", -1, 41000, STANDBY_, FLAPS(20000), { 38000, LOW });
	/* The connect of a power-on times out. */
	TIMELINE("connect fails once", 25000, -1, STANDBY_, { 19000, LINK_FAILS }, { 20000, CRTC_ON }, { 25000, PLUG });
	TIMELINE("connect fails twice, plug after the report", 36800, 30000, STANDBY_, { 19000, LINK_FAILS_TWICE },
		 { 20000, CRTC_ON }, { 36800, PLUG });
	TIMELINE("connect fails always", -1, 30000, STANDBY_, { 19000, LINK_FAILS_ALWAYS }, { 20000, CRTC_ON });
	TIMELINE("connect fails always, HPD flaps", -1, 30000, STANDBY_, { 19000, LINK_FAILS_ALWAYS }, { 20000, CRTC_ON },
		 FLAPS(23000));
	return fails;
}

/* --- 2. Races --- */
enum from { LOADER_GOES, LIT, LIT_BLINKED, STANDBY, UNLIT, HELD_STANDBY, SETTLED_STANDBY, HELD_BLINK, HELD_POWERON,
	    HELD_OFFER, HELD_LINK_DOWN, HELD_LINK_WORK, TYPEC_HAS_PIPE };
struct race {
	const char *name;
	enum from from;		/* an unplug HELD is about to be decided, one SETTLED is not looked at */
	int hpd;
	bool fw[2];		/* plugged or not, in turn */
	unsigned int nr_fw;
	bool crtc[2];
	unsigned int nr_crtc;
	void (*other)(void);
	enum { NOTHING, PLUGGED_IN, UNPLUGGED } after;	/* what the firmware says after the race */
};
static const struct race *race;
static const char *const after_race[] = { "nothing more", "then plugged in", "then unplugged at once" };

/* The callbacks of this race, and after them what the firmware has to tell of itself. */
static void fw_thread(void)
{
	for (;;) {
		HELD struct lk *runs = lock(&fw_runs);

		if (fw_next == fw_last && !fw_owes)
			break;
		fw_calls_back(fw_next < fw_last && race->fw[fw_next++]);
	}
}

static void drm_thread(void)
{
	for (unsigned int i = 0; i < race->nr_crtc; i++)
		crtc(race->crtc[i]);
}

static void work_thread(void)
{
	while (look_due())
		look();
}

static void hotplug_thread(void)
{
	while (!unbound && dcp->connector->hotplug_wq.queued)
		hotplug_work();
}

static void yields(void)
{
	WRITE_ONCE(dcp->hdmi_yielded, true);
	dcp_hdmi_yield_link(dcp);
}

static void hpd_falls(void) { hpd_edge(0); }
static void hpd_rises(void) { hpd_edge(1); }
static void sleeps(void) { sleep_and_wake(race->hpd); }

/* The HPD handler of some Macs, or a suspend, finds HPD low: it disconnects the display itself. */
static void disconnects(void)
{
	set_hpd(0);
	disconnected_hpd_event(dcp->connector);
	dcp_dptx_disconnect(dcp, 0);
}

/* dcp_hdmi_converter_off_work(): HPD stayed low for long, and only the link goes. */
static void converter_goes_off(void)
{
	if (hpd)
		hpd_falls();
	dcp_dptx_disconnect(dcp, 0);
}

static void prepare(void)
{
	reset(race->from == UNLIT ? NEVER_LIT : race->from == LOADER_GOES ? LOADERS : ONCE_LIT);
	switch (race->from) {
	case LOADER_GOES:
		driver_starts();
		break;
	case LIT:
	case UNLIT:
		break;
	case TYPEC_HAS_PIPE:
		crtc(false);
		typec_plugged_in();
		break;
	case HELD_OFFER:
		/* A Type-C display waits. The offer and the end of the hold are due. */
		typec_waits = true;
		crtc(false);
		fw_hotplug(false);
		hpd_edge(0);
		clock_ms += 100;
		crtc(true);
		break;
	case LIT_BLINKED:
	case HELD_BLINK:
		dcp_hdmi_powered_on(dcp);
		clock_ms = 590;
		hpd_edge(0);
		clock_ms = 2706;
		hpd_edge(1);
		clock_ms = 10730;
		set_hpd(race->hpd);
		if (race->from == HELD_BLINK)
			fw_hotplug(false);
		break;
	case STANDBY:
	case HELD_STANDBY:
	case SETTLED_STANDBY:
	case HELD_POWERON:
	case HELD_LINK_DOWN:
	case HELD_LINK_WORK:
		crtc(false);
		if (race->from == SETTLED_STANDBY) {
			fw_hotplug(false);
			pass(20000);
			break;
		}
		set_hpd(race->hpd);
		if (race->from != STANDBY)
			fw_hotplug(false);
		if (race->from == HELD_POWERON)
			crtc(true);
		if (race->from == HELD_LINK_DOWN || race->from == HELD_LINK_WORK)
			link_down();
		if (race->from == HELD_LINK_WORK)
			link_work();
		break;
	}
	on_since = race->from == HELD_POWERON || race->from == HELD_OFFER ? clock_ms : -1;
	set_hpd(race->from == SETTLED_STANDBY || race->hpd);
	/* The look that decides. In standby with HPD high, that is the first one. */
	if (look_due() && !(race->from == HELD_STANDBY && hpd))
		look();
	if (port.unplug_work.pending && !look_due())
		clock_ms += port.unplug_work.due - jiffies;
	reported_at = set_at = -1;
}

/* All orders of the threads' steps with a limited number of preemptions, depth first. */
enum { MAX_STEPS = 4000 };
static unsigned char taken[MAX_STEPS], choices[MAX_STEPS];
static unsigned int depth;
static unsigned long orders;

static void thread_main(int nr)
{
	threads[nr].run();
	threads[nr].done = true;
	swapcontext(&threads[nr].ctx, &scheduler);
}

static bool runnable(int nr)
{
	struct thread *t = &threads[nr];

	if (!t->used || (t->waits && t->waits->held))
		return false;
	if (!t->done)
		return true;
	return (nr == FW && fw_owes) ||
	       (nr == WORK && look_due()) ||
	       (nr == HOTPLUG && !unbound && dcp->connector->hotplug_wq.queued);
}

static void start(int nr)
{
	struct thread *t = &threads[nr];

	getcontext(&t->ctx);
	t->ctx.uc_stack.ss_sp = t->stack;
	t->ctx.uc_stack.ss_size = sizeof(t->stack);
	t->ctx.uc_link = NULL;
	t->waits = NULL;
	t->started = true;
	t->done = false;
	makecontext(&t->ctx, (void (*)(void))thread_main, 1, nr);
}

static void one_order(void)
{
	unsigned int d = 0;
	int last = NOBODY;

	preemptions = 0;
	/* These run once there is something for them to do: runnable(). */
	for (int i = 0; i < NR_THREADS; i++) {
		threads[i].started = false;
		threads[i].done = i == WORK || i == HOTPLUG || (i == FW && !race->nr_fw);
	}
	fw_next = 0;
	fw_last = race->nr_fw;
	for (;;) {
		int can[NR_THREADS], n = 0;

		if (last != NOBODY && runnable(last))
			can[n++] = last;
		if (!n || preemptions < max_preemptions)
			for (int i = 0; i < NR_THREADS; i++)
				if (i != last && runnable(i))
					can[n++] = i;
		if (!n)
			break;
		if (n > 1) {
			if (d == MAX_STEPS)
				abort();
			if (d == depth) {
				taken[depth] = 0;
				choices[depth++] = n;
			}
			if (taken[d] && can[0] == last)
				preemptions++;
			last = can[taken[d++]];
		} else {
			last = can[0];
		}
		if (!threads[last].started || threads[last].done)
			start(last);
		current = last;
		swapcontext(&scheduler, &threads[last].ctx);
		current = NOBODY;
		gone(last);
	}
	for (int i = 0; i < NR_THREADS; i++)
		if (threads[i].started && !threads[i].done)
			failure = "deadlock";
}

static bool next_order(void)
{
	while (depth && taken[depth - 1] + 1 == choices[depth - 1])
		depth--;
	if (!depth)
		return false;
	taken[depth - 1]++;
	return true;
}

#define CHECK(c, why) do { if (!failure && !(c)) failure = why; } while (0)

static void settled(void)
{
	struct dcp_mode_state *state = &dcp->mode_state;

	if (unbound) {
		unlink();
		pass(40000);
		return;
	}
	if (race->from == HELD_OFFER) {
		pass(40000);
		CHECK(hpd || typec_got_at >= 0, "a Type-C display waits for a free pipeline");
		CHECK(!hpd || typec_got_at < 0, "a Type-C display gets the pipeline of one that is there");
	}
	if (dcp->active_typec_route || dcp->hdmi_yielded || dcp->crashed) {
		bool typec_lit = race->other == typec_plugged_in || typec_got_at >= 0;

		CHECK(!hdmi.connected, "the HDMI display stays connected without its pipeline");
		CHECK(!typec_lit || dcp->dptxport[0].connected, "the link of the Type-C display is released");
		CHECK(!typec_lit || typec.connected, "the Type-C display is disconnected");
		pass(40000);
		CHECK(dcp->crashed || (!state->unplug_held && !state->awaits_plug),
		      "an unplug is held for a display that left");
		CHECK(!port.unplug_work.pending, "a display that left is looked at");
		CHECK(!dcp->active_typec_route || dcp->pmp_req_state == DCP_PMP_ASSERTED,
		      "the Type-C display has lost its power vote");
		return;
	}
	if (race->after == PLUGGED_IN && !fw_plugged && hpd) {
		pass(6800);
		fw_hotplug(true);
	} else if (race->after == UNPLUGGED && fw_plugged && crtc_on && !port.blink.until) {
		fw_hotplug(false);
		CHECK(!hdmi.connected, "the next unplug is not reported at once");
	}
	pass(40000);
	CHECK(!hpd || dcp->dptxport[0].connected, "a display that is there has no link");
	if (crtc_on) {
		CHECK(!state->unplug_held, "an unplug is held for good");
		CHECK(hdmi.connected == fw_plugged, fw_plugged ? "a display that is there is gone" :
							"a display that is gone stays");
		CHECK(!fw_plugged || hdmi.edid_live, "the report ran into the plug");
		CHECK(!fw_plugged || fw_lit, "the display stays dark");
	} else if (hdmi.connected) {
		CHECK(fw_plugged || hpd, "a display that is gone stays");
		CHECK(!fw_plugged || !state->unplug_held, "an unplug is held for good");
		/* Lit again, it gets its mode, or is gone for good. */
		crtc(true);
		if (!fw_plugged && race->after == PLUGGED_IN)
			fw_hotplug(true);
		pass(40000);
		CHECK(hdmi.connected == fw_plugged || !dcp->dptxport[0].connected, "the display is wrong after standby");
		CHECK(!fw_plugged || fw_lit, "the display stays dark after standby");
	} else {
		CHECK(!fw_plugged || !hpd, "a display that is there is gone");
	}
}

static int run_race(const struct race *r)
{
	unsigned long first = orders;

	race = r;
	depth = 0;
	threads[FW].run = fw_thread;
	threads[DRM].run = drm_thread;
	threads[DRM].used = r->nr_crtc;
	threads[WORK].run = work_thread;
	threads[HOTPLUG].run = hotplug_thread;
	threads[OTHER].run = r->other;
	threads[OTHER].used = r->other;
	threads[FW].used = threads[WORK].used = threads[HOTPLUG].used = true;
	do {
		prepare();
		if (failure) {
			printf("FAIL line %d: %s: before the race: %s\n", __LINE__, r->name, failure);
			return 1;
		}
		one_order();
		orders++;
		if (!failure)
			settled();
		if (failure) {
			printf("FAIL line %d: race: %s, HPD %d, %s: %s (order %lu)\n", __LINE__, r->name, r->hpd,
			       after_race[r->after], failure, orders - first);
			return 1;
		}
	} while (next_order());
	return 0;
}

#define UNPLUG { false }, 1
#define PLUG_ { true }, 1
#define UNPLUG_PLUG { false, true }, 2
#define PLUG_UNPLUG { true, false }, 2
#define QUIET { false }, 0
#define ON { true }, 1
#define OFF { false }, 1
#define OFF_ON { false, true }, 2
#define ON_OFF { true, false }, 2
#define SAME { false }, 0

static const struct { const char *name; enum from from; bool fw[2]; unsigned int nr_fw; bool crtc[2];
		      unsigned int nr_crtc; void (*other)(void); } races[] = {
	{ "unplug of the loader's display as the driver starts", LOADER_GOES, UNPLUG, SAME, hpd_falls },
	{ "unplug and plug of it", LOADER_GOES, UNPLUG_PLUG, SAME, hpd_falls },
	{ "unplug, no blink", LIT, UNPLUG, SAME },
	{ "unplug after a blink", LIT_BLINKED, UNPLUG, SAME },
	{ "unplug and plug after a blink", LIT_BLINKED, UNPLUG_PLUG, SAME },
	{ "unplug after a blink as the CRTC goes off", LIT_BLINKED, UNPLUG, OFF },
	{ "unplug and plug after a blink as the CRTC goes off and on", LIT_BLINKED, UNPLUG_PLUG, OFF_ON },
	{ "unplug after a blink as a mode is set", LIT_BLINKED, UNPLUG, ON },
	{ "unplug and plug after a blink as a mode is set", LIT_BLINKED, UNPLUG_PLUG, ON },
	{ "unplug after a blink as HPD falls", LIT_BLINKED, UNPLUG, SAME, hpd_falls },
	{ "unplug and plug after a blink as a frame is lost", LIT_BLINKED, UNPLUG_PLUG, SAME, loses_frame },
	{ "the same as a mode is set", LIT_BLINKED, UNPLUG, ON, loses_frame },
	{ "standby unplug as the CRTC comes on", STANDBY, UNPLUG, ON },
	{ "standby unplug and plug as the CRTC comes on", STANDBY, UNPLUG_PLUG, ON },
	{ "standby unplug as HPD falls", STANDBY, UNPLUG, SAME, hpd_falls },
	{ "unplug of a display that was never lit", UNLIT, UNPLUG, SAME, hpd_falls },
	{ "unplug and plug of it as the CRTC comes on", UNLIT, UNPLUG_PLUG, ON },
	{ "look in standby as the CRTC comes on", HELD_STANDBY, QUIET, ON },
	{ "look in standby as the plug comes", HELD_STANDBY, PLUG_, SAME },
	{ "look in standby as the plug comes and the CRTC comes on", HELD_STANDBY, PLUG_, ON },
	{ "look in standby as the display is plugged and unplugged", HELD_STANDBY, PLUG_UNPLUG, SAME },
	{ "the same as the CRTC comes on", HELD_STANDBY, PLUG_UNPLUG, ON },
	{ "look in standby as HPD rises", HELD_STANDBY, QUIET, SAME, hpd_rises },
	{ "look in standby as HPD falls", HELD_STANDBY, QUIET, SAME, hpd_falls },
	{ "repeated unplug in standby as HPD falls", SETTLED_STANDBY, UNPLUG, SAME, hpd_falls },
	{ "the same as the CRTC comes on", SETTLED_STANDBY, UNPLUG, ON, hpd_falls },
	{ "look after a blink as the plug comes", HELD_BLINK, PLUG_, SAME },
	{ "look after a blink as the CRTC goes off", HELD_BLINK, QUIET, OFF },
	{ "look after a blink as the CRTC goes off and on", HELD_BLINK, QUIET, OFF_ON },
	{ "the end after a power-on as the plug comes", HELD_POWERON, PLUG_, SAME },
	{ "the end after a power-on as the CRTC goes off", HELD_POWERON, QUIET, OFF },
	{ "the end after a power-on as the CRTC goes off and on", HELD_POWERON, QUIET, OFF_ON },
	{ "the same as the plug comes", HELD_POWERON, PLUG_, OFF_ON },
	{ "the link work starts as the CRTC comes on", HELD_LINK_DOWN, QUIET, ON, link_work },
	{ "the link work starts as the CRTC goes on and off", HELD_LINK_DOWN, QUIET, ON_OFF, link_work },
	{ "the link work gives up as the CRTC comes on", HELD_LINK_WORK, QUIET, ON, plug_wait_ends },
	{ "the link work gives up as the plug comes", HELD_LINK_WORK, PLUG_, SAME, plug_wait_ends },
	{ "the plug after the link work as the CRTC comes on", HELD_LINK_WORK, PLUG_, ON },
	/* The pipeline changes hands. */
	{ "unplug as a Type-C display takes the pipeline", LIT, UNPLUG, SAME, typec_takes_pipe },
	{ "unplug after a blink as a Type-C display takes the pipeline", LIT_BLINKED, UNPLUG, SAME, typec_takes_pipe },
	{ "standby unplug as a Type-C display takes the pipeline", STANDBY, UNPLUG, SAME, typec_takes_pipe },
	{ "look in standby as a Type-C display takes the pipeline", HELD_STANDBY, QUIET, SAME, typec_takes_pipe },
	{ "the same as the unplug is repeated", HELD_STANDBY, UNPLUG, SAME, typec_takes_pipe },
	{ "look after a blink as a Type-C display takes the pipeline", HELD_BLINK, UNPLUG, SAME, typec_takes_pipe },
	{ "the end after a power-on as a Type-C display takes the pipeline", HELD_POWERON, QUIET, SAME, typec_takes_pipe },
	{ "look in standby as a Type-C display fails to take the pipeline", HELD_STANDBY, UNPLUG, SAME, typec_fails },
	{ "the same as the CRTC comes on", HELD_STANDBY, QUIET, ON, typec_fails },
	{ "the plug of a held one as a Type-C display takes the pipeline", HELD_STANDBY, PLUG_, SAME, typec_takes_pipe },
	{ "unplug and plug as a mode is set and a Type-C display takes the pipeline", LIT_BLINKED, UNPLUG_PLUG, ON,
	  typec_takes_pipe },
	{ "the CRTC goes off as a Type-C display takes the pipeline", HELD_BLINK, QUIET, OFF, typec_plugged_in },
	{ "the same as the firmware reports the unplug", LIT_BLINKED, UNPLUG, OFF, typec_plugged_in },
	{ "the same as it fails to", HELD_BLINK, QUIET, OFF, typec_fails },
	{ "look in standby as the pipeline is part of a larger move and the CRTC comes on", HELD_STANDBY, QUIET, ON,
	  typec_moves_in },
	{ "the end after a power-on as a Type-C display is offered the pipeline", HELD_OFFER, QUIET, SAME, offers_pipe },
	{ "the same as the CRTC goes off", HELD_OFFER, QUIET, OFF, offers_pipe },
	{ "the same as the unplug is repeated", HELD_OFFER, UNPLUG, SAME, offers_pipe },
	{ "a Type-C display leaves the pipeline", TYPEC_HAS_PIPE, QUIET, SAME, typec_leaves_pipe },
	{ "the same as the CRTC comes on", TYPEC_HAS_PIPE, QUIET, ON, typec_leaves_pipe },
	{ "unplug after a blink as the display yields", LIT_BLINKED, UNPLUG, SAME, yields },
	{ "look in standby as the display yields", HELD_STANDBY, UNPLUG, SAME, yields },
	{ "look after a blink as the display yields", HELD_BLINK, QUIET, SAME, yields },
	{ "the plug of a held one as the display yields", HELD_STANDBY, PLUG_, SAME, yields },
	/* The display or the driver goes. */
	{ "standby unplug as the driver finds HPD low", STANDBY, UNPLUG, SAME, disconnects },
	{ "look in standby as the driver finds HPD low", HELD_STANDBY, UNPLUG, SAME, disconnects },
	{ "look after a blink as the driver finds HPD low", HELD_BLINK, UNPLUG, SAME, disconnects },
	{ "unplug and plug as a mode is set and the driver finds HPD low", LIT_BLINKED, UNPLUG_PLUG, ON, disconnects },
	{ "standby unplug as the converter goes off and the CRTC comes on", STANDBY, UNPLUG, ON, converter_goes_off },
	{ "look in standby as the converter goes off", HELD_STANDBY, UNPLUG, SAME, converter_goes_off },
	{ "the plug of a held one as the converter goes off", HELD_STANDBY, PLUG_, SAME, converter_goes_off },
	{ "look in standby as the firmware crashes", HELD_STANDBY, QUIET, SAME, crashes },
	{ "look after a blink as the firmware crashes", HELD_BLINK, QUIET, SAME, crashes },
	{ "standby unplug as the driver is unbound", STANDBY, UNPLUG, SAME, unbinds },
	{ "look in standby as the driver is unbound", HELD_STANDBY, UNPLUG, SAME, unbinds },
	{ "look in standby as the driver is unbound and the plug comes", HELD_STANDBY, PLUG_UNPLUG, SAME, unbinds },
	{ "look after a blink as the driver is unbound", HELD_BLINK, UNPLUG, SAME, unbinds },
	/* A sleep of the display processor alone: the other works run on. */
	{ "standby unplug in a sleep", STANDBY, UNPLUG, SAME, sleeps },
	{ "look in standby as a sleep begins", HELD_STANDBY, QUIET, SAME, sleeps },
	{ "the same as the unplug is repeated", HELD_STANDBY, UNPLUG, SAME, sleeps },
};

int main(int argc, char **argv)
{
	if (argc > 1)
		max_preemptions = strtoul(argv[1], NULL, 0);
	if (argc < 3 && timelines())
		return 1;
	for (unsigned int i = 0; i < ARRAY_SIZE(races); i++) {
		if (argc > 2 && strcmp(argv[2], races[i].name))
			continue;
		/* A firmware that does not tell that it refuses a mode: with the plug that should mend it. */
		for (unsigned int v = 0; v < 8; v++) {
			struct race r = { .name = races[i].name, .from = races[i].from, .hpd = v & 1,
					  .nr_fw = races[i].nr_fw, .nr_crtc = races[i].nr_crtc,
					  .other = races[i].other, .after = v < 6 ? v / 2 : PLUGGED_IN };

			memcpy(r.fw, races[i].fw, sizeof(r.fw));
			memcpy(r.crtc, races[i].crtc, sizeof(r.crtc));
			fw_silent = v >= 6;
			if (run_race(&r))
				return 1;
		}
		printf("ok race: %s\n", races[i].name);
	}
	printf("%lu orders with up to %u preemptions\n", orders, max_preemptions);
	return 0;
}
'''


def in_order(src, patterns, what):
    """The parts of a function that match, as they stand there."""
    found = [re.search(p, src, re.M) for p in patterns]
    if None in found:
        sys.exit(f'{what} not found')
    return '\n'.join(m.group(0) for m in sorted(found, key=lambda m: m.start()))


def extract(root):
    """What replaces each @NAME@ in the harness: the driver's own code."""
    src = {p: (root / p).read_text() for p in FILES}

    def functions(path, names):
        return '\n'.join(function(src[path], f) for f in names)

    def static(path, name):
        return 'static ' + function(src[path], name)

    def body(path, start, what):
        return part(src[path], start, '\n}\n', what)

    poweron = body(DCP, '\nint dcp_poweron(struct platform_device *pdev)\n', 'dcp_poweron()')
    poweroff = body(DCP, '\nstatic bool dcp_crtc_poweroff(struct platform_device *pdev)\n{', 'dcp_crtc_poweroff()')
    crash = body(DCP, '\nstatic void dcp_rtk_crashed(', 'dcp_rtk_crashed()')
    unlink = body(FABRIC, '\nvoid dcp_unlink(', 'dcp_unlink()')
    return {
        # The state and its rules
        'state': part(src[STATE], '/* Shared by the atomic commit worker', '/*\n * Whether a mode is beyond',
                      'the mode state'),
        'defines': ''.join(define(src[path], name) for path, name in (
            (HDMI_H, 'DCP_HDMI_HOLD_MS'), (HDMI_C, 'DCP_HDMI_OFF_UNPLUG_MS'), (EFFECTS, 'DCP_HDMI_HPD_DEBOUNCE_MS'),
            (FABRIC_H, 'DCP_PMP_IDLE_MS'), (DCP, 'DCP_S2R_PLUG_MS'), (DCP, 'DCP_HDMI_CONNECT_RETRIES'),
            (DCP, 'DCP_HDMI_CONNECT_RETRY_MS'))),
        'blink': part(src[HDMI_H], 'struct dcp_hdmi_blink {',
                      '/*\n * Service requests of the DP-to-HDMI converter', 'the blink'),
        'waiting': part(src[HDMI_C], 'struct dcp_hdmi_wait {', 'struct dcp_hdmi {', 'the wait for the plug'),
        # The hold, and the firmware's callback
        'functions': functions(HDMI_C, FUNCTIONS),
        'callback': function(src[TEMPLATE], 'dcpep_cb_hotplug'),
        'plug_done': static(DCP, 'dcp_ext_plug_done'),
        'link_work': functions(DCP, ('dcp_ext_link_work', 'dcp_ext_plug_work')),
        # The CRTC, its mode and the link
        'poweron': (in_order(poweron, (LATER, r'^\tdcp_hdmi_set_crtc\(dcp, true\);\n'),
                             "dcp_poweron()'s first HDMI part") +
                    '\n\tif (dcp_is_typec_output(dcp)) {\n' +
                    part(poweron, '\t} else if (dcp->hdmi_hpd) {\n\t\tbool connected = ',
                         '\n\tif (READ_ONCE(dcp->crashed))\n', "dcp_poweron()'s HDMI part").rsplit('\t}', 1)[0]),
        'poweroff': (in_order(poweroff, (LATER, r'^\tdcp_hdmi_set_crtc\(dcp, false\);\n'),
                              "dcp_crtc_poweroff()'s first HDMI part") +
                     '\n\tif (dcp_is_typec_output(dcp)) {\n' +
                     part(poweroff, '\t} else if (dcp->hdmi_hpd) {\n\t\tif (!dcp_fixed_hdmi_hpd_level(dcp)) {\n',
                          '\treturn stop_confirmed;', "dcp_crtc_poweroff()'s HDMI part")),
        'relinking': part(src[IOMFB], '\tif (READ_ONCE(dcp->ext_relinking))\n\t\treturn 0;\n',
                          '\n\t/* Resume from disk', 'the mode set during the link work'),
        'wait': part(src[IOMFB], '\tif (dcp->hdmi_hpd && !dcp_is_typec_output(dcp) && dcp->connector &&\n',
                     '\n\tdcp_crtc_color_request(', 'the wait of the mode set'),
        'relinked': '\t    ' + part(src[IOMFB], '!READ_ONCE(dcp->ext_relinking)', ' &&\n',
                                    'the hotplug work during the link work'),
        'retrain': part(src[IOMFB], '\t\t  !READ_ONCE(dcp->mode_state.valid) && '
                        '!READ_ONCE(dcp->mode_state.changing)', ';\n\tif (retrain)', "the hotplug work's retrain"),
        'session': '\n'.join((part(src[SESSION], 'struct dcp_fabric_session {', '\n/*', 'the session'),
                              function(src[SESSION], 'dcp_fabric_session_valid'),
                              functions(DCP, ('dcp_session_locked', 'dcp_session_valid_locked')))),
        'reconnect': functions(DCP, RECONNECT),
        # Who disconnects the display
        'disconnect': static(DCP, 'disconnected_hpd_event'),
        'release': static(DCP, 'dcp_dptx_disconnect'),
        'gone': static(DCP, 'dcp_fixed_display_gone'),
        'yield': static(DCP, 'dcp_hdmi_yield_link'),
        'crash': part(crash, '\tif (dcp->connector) {\n\t\tdcp->connector->connected = 0;\n',
                      '\tcomplete(&dcp->start_done);', 'what a crash does to the connector'),
        # When the pipeline is free for a Type-C display that waits
        'presence': '\n'.join(part(src[CORE_H], x, '\n};\n', x) + '\n};\n' for x in PRESENCE),
        'capacity': functions(CORE, CAPACITY) + '\n' + functions(FABRIC_HDMI, (
            'dcp_hdmi_presence', 'dcp_hdmi_edge', 'dcp_hdmi_schedule', 'dcp_hdmi_sample')),
        'available': functions(FABRIC, ('dcp_typec_route_fixed_output_busy', 'dcp_typec_route_busy',
                                        'dcp_typec_route_available')),
        'settle': static(FABRIC_HDMI, 'dcp_hdmi_settle_work'),
        # The pipeline goes to a Type-C display and comes back, and the DRM device goes.
        'vote': '\n'.join(function(src[PM], f) if f in STATIC_VOTE else static(PM, f) for f in VOTE),
        'take': functions(FABRIC, ('dcp_typec_route_take', 'dcp_typec_route_activate')),
        'leave': (part(src[FABRIC], '\tif (dcp->active_typec_route == route)\n'
                       '\t\tWRITE_ONCE(dcp->active_typec_route, NULL);\n', '\tdcp_peer_route_left_v27(dcp);',
                       'the end of a route') +
                  part(src[FABRIC], '\tif (ended_attachment && dcp->fixed_connector) {\n',
                       '\tWRITE_ONCE(dcp->ext_backlight, false);\n\tif (dcp->clamshell',
                       'the way back to the fixed connector')),
        'unlink': part(unlink, '\t\tWRITE_ONCE(dcp->connector, NULL);\n', '\t\tWRITE_ONCE(dcp->ext_backlight',
                       'what dcp_unlink() does to the connectors'),
    }


LOCKED = '\tguard(mutex)(&hdmi->unplug_lock);\n'
RETIRING = '\t\tWRITE_ONCE(dcp->typec_follow_retiring, {});\n'
# Where in the source, what, and what instead. With that, the race that finds it, if no timeline does, and
# the preemptions that this takes.
MUTATIONS = {
    # The decision and the change it leads to are one step.
    'hold-outside-lock': ('functions', LOCKED + '\tconnector = dcp_hdmi_connector(dcp);\n\tif (!connector ||',
                          '\tconnector = dcp_hdmi_connector(dcp);\n\tif (!connector ||'),
    'plug-outside-lock': ('functions', LOCKED + '\thdmi->known = true;\n', '\thdmi->known = true;\n',
                         (1, 'look in standby as the plug comes and the CRTC comes on')),
    'crtc-outside-lock': ('functions', LOCKED + '\tif (on)\n\t\thdmi->known', '\tif (on)\n\t\thdmi->known'),
    'look-outside-lock': ('functions', LOCKED + '\t/* A disconnect ends', '\t/* A disconnect ends',
                         (1, 'look in standby as the CRTC comes on')),
    # The driver's start
    'start-is-standby': ('functions', '(!READ_ONCE(dcp->mode_state.crtc_on) && hdmi->known))',
                         '!READ_ONCE(dcp->mode_state.crtc_on))'),
    'plug-leaves-unknown': ('functions', '\thdmi->known = true;\n\tif (!dcp_mode_end_hold', '\tif (!dcp_mode_end_hold'),
    'lit-leaves-unknown': ('functions', '\tif (on)\n\t\thdmi->known = true;\n', ''),
    'loaders-picture-stays': ('functions', '\tdcp_boot_scanout_fw_hotplug(hdmi->dcp, false);\n', ''),
    # How long HPD is low
    'low-needs-no-time': ('waiting', 'gone = w->low_since + (', 'gone = w->low_since + 0 * ('),
    'standby-as-short-as-lit': ('waiting', 'msecs_to_jiffies(DCP_HDMI_OFF_UNPLUG_MS)', 'debounce'),
    'standby-as-lit': ('waiting', '} else if (!crtc_on) {', '} else if (!crtc_on && hpd < 0) {'),
    'edge-ignored': ('waiting', 'static void dcp_hdmi_wait_edge(struct dcp_hdmi_wait *w)\n{\n\tw->low = false;\n',
                     'static void dcp_hdmi_wait_edge(struct dcp_hdmi_wait *w)\n{\n\t(void)w;\n'),
    'low-from-before': ('waiting', '\tw->low = false;\n\tw->end = ', '\tw->end = '),
    'unknown-is-low': ('waiting', '\tw->low = !hpd;\n', '\tw->low = hpd <= 0;\n'),
    'unknown-is-not-looked-at-again': ('waiting', 'return hpd < 0 ? debounce : DCP_HDMI_WAIT_EVENT;',
                                       'return DCP_HDMI_WAIT_EVENT;'),
    'no-look-after-edge': ('functions', '\tdcp_hdmi_wait_edge(&hdmi->wait);\n\tdcp_hdmi_look(hdmi);\n',
                           '\tdcp_hdmi_wait_edge(&hdmi->wait);\n'),
    # When HPD tells nothing, and when the plug is overdue
    'hpd-tells-at-once': ('waiting', '\tw->hpd_tells = w->end;\n', ''),
    'low-outlasts-end': ('waiting', '\t\tif (crtc_on && time_after(gone, w->end))\n\t\t\tgone = w->end;\n', ''),
    'power-on-gives-no-time': ('functions', '\tif (on)\n\t\tdcp_hdmi_await_plug(hdmi);\n',
                               '\tif (on)\n\t\tdcp_hdmi_look(hdmi);\n'),
    'power-on-starts-anew': ('functions', '\tif (!dcp_mode_set_crtc(&dcp->mode_state, on))\n\t\treturn;\n',
                             '\tdcp_mode_set_crtc(&dcp->mode_state, on);\n'),
    'repeated-unplug-starts-anew': ('functions', '\tif (!again)\n', '\tif (!again || 1)\n'),
    'sleep-gives-no-time': ('functions', LOCKED + '\tdcp_hdmi_await_plug(hdmi);\n}\n\nvoid dcp_hdmi_disable',
                            '}\n\nvoid dcp_hdmi_disable'),
    'restart-gives-no-time': ('functions', '\tif (connector && dcp_hdmi_hold(hdmi, connector))\n'
                              '\t\tdcp_hdmi_await_plug(hdmi);\n',
                              '\tif (connector)\n\t\tdcp_hdmi_hold(hdmi, connector);\n'),
    # The CRTC while the link is set up after a sleep
    'on-known-too-late': ('poweron', None, None),
    'off-known-too-late': ('poweroff', None, None),
    'power-on-gives-up': ('poweron', ' == -ETIMEDOUT)', ' > 0)'),
    # What ends a hold
    'plug-keeps-hold': ('functions', '\tif (!dcp_mode_end_hold(&dcp->mode_state))\n\t\treturn;\n', '',
                        (2, 'the end after a power-on as the plug comes')),
    'disconnect-keeps-hold': ('disconnect', 'dcp_mode_disconnect(&dcp->mode_state, &con->connected);',
                              '{ dcp_mode_invalidate(&dcp->mode_state); WRITE_ONCE(con->connected, false); }'),
    'link-work-waits-on': ('functions', '\tdcp_ext_plug_done(dcp, false);\n', ''),
    'lost-link-not-held': ('functions', '\tif (connector && dcp_hdmi_hold(', '\tif (connector && 0 && dcp_hdmi_hold('),
    'link-work-holds-nothing': ('link_work', '\tdcp_hdmi_link_lost(dcp);\n', ''),
    # The pipeline changes hands.
    'leave-after-the-take': ('take', None, None,
                            (1, 'look in standby as a Type-C display takes the pipeline')),
    'leave-before-the-link': ('take', None, None,
                             (1, 'the plug of a held one as a Type-C display takes the pipeline')),
    'leave-without-report': ('functions', '\t\tdisconnected_hpd_event(connector);\n\t}\n}\n',
                             '\t\tdcp_mode_drop_hold(&dcp->mode_state);\n\t}\n}\n'),
    'connects-meanwhile': ('take', '\tscoped_guard(mutex, &dcp->hpd_mutex)\n' + RETIRING.format('true'), '',
                          (1, 'unplug and plug as a mode is set and a Type-C display takes the pipeline')),
    'connects-after-the-release': ('take', None, None,
                                  (1, 'unplug and plug as a mode is set and a Type-C display takes the pipeline')),
    'connects-never-again': ('take', RETIRING.format('retiring'), RETIRING.format('retiring || 1')),
    'ends-a-larger-move': ('take', RETIRING.format('retiring'), RETIRING.format('retiring && 0'),
                          (0, 'look in standby as the pipeline is part of a larger move and the CRTC comes on')),
    'power-off-asks-nothing': ('gone', 'READ_ONCE(dcp->typec_follow_retiring) || READ_ONCE(dcp->active_typec_route)', '0',
                              (1, 'the CRTC goes off as a Type-C display takes the pipeline')),
    'power-off-asks-for-the-move': ('gone', ' || READ_ONCE(dcp->active_typec_route)', '',
                                   (1, 'the CRTC goes off as a Type-C display takes the pipeline')),
    'power-off-asks-for-the-route': ('gone', 'READ_ONCE(dcp->typec_follow_retiring) || ', '',
                                    (1, 'the CRTC goes off as a Type-C display takes the pipeline')),
    'power-off-outside-lock': ('gone', '\tscoped_guard(mutex, &dcp->hpd_mutex) {\n\t\tif (', '\t{\n\t\tif (',
                              (1, 'the CRTC goes off as a Type-C display takes the pipeline')),
    # A Type-C display waits for the pipeline.
    'offered-once': ('settle', '\tif (available && connector && READ_ONCE(connector->connected)) {\n',
                     '\tif (0 && connector) {\n'),
    'plug-outlives-disconnect': ('state', '\tstate->connected_pending = false;\n', '',
                                (1, 'unplug and plug as a mode is set and a Type-C display takes the pipeline')),
    # The DRM device goes.
    'unbind-leaves-work': ('functions', '\tcancel_delayed_work_sync(&hdmi->unplug_work);\n', ''),
    'unbind-does-not-wait': ('functions', '\tcancel_delayed_work_sync(&hdmi->unplug_work);\n',
                             '\tcancel_delayed_work(&hdmi->unplug_work);\n',
                            (1, 'standby unplug as the driver is unbound')),
    'unbind-goes-on-holding': ('functions', '\t\thdmi->bound = false;\n', '',
                              (1, 'standby unplug as the driver is unbound')),
    # Mode sets
    'connector-only': ('state', 'await = state->unplug_held || !*connector_connected;',
                       'await = !*connector_connected;'),
    'hold-only': ('state', 'await = state->unplug_held || !*connector_connected;', 'await = state->unplug_held;'),
    'asks-one-by-one': ('state', '\tbool await;\n\n\tspin_lock_irqsave(&state->lock, flags);\n'
                        '\tawait = state->unplug_held || !*connector_connected;',
                        '\tbool await;\n\n\tif (!READ_ONCE(*connector_connected))\n\t\treturn true;\n'
                        '\tspin_lock_irqsave(&state->lock, flags);\n\tawait = state->unplug_held;',
                        (1, 'the same as the CRTC comes on')),
    'begin-ignores-hold': ('state', '\tstate->invalidated = state->unplug_held;\n'
                           '\tstate->awaits_plug = state->unplug_held;\n',
                           '\tstate->invalidated = false;\n'),
    'plug-stays-silent': ('state', '\tif (connected && state->awaits_plug)\n\t\taction |= DCP_HOTPLUG_NOTIFY;\n', ''),
}


def mutate(text, name):
    where, old, new = MUTATIONS[name][:3]
    src = text[where]
    if name == 'connects-after-the-release':
        flag = '\tscoped_guard(mutex, &dcp->hpd_mutex)\n' + RETIRING.format('true')
        mark = '\t/* Before anything below reaches the Type-C display. */\n'
        text[where] = src.replace(flag, '').replace(mark, flag + mark)
    elif old is None:
        # Moved to another place
        call = '\tdcp_hdmi_leave_pipeline(dcp);\n' if where == 'take' else re.search(LATER, src, re.M).group(0)
        target = {'leave-after-the-take': '\tWRITE_ONCE(dcp->active_typec_route, route);\n',
                  'leave-before-the-link': '\tret = dcp_dptx_disconnect(dcp, 0);\n'}.get(name, '')
        src = src.replace(call, '')
        text[where] = src.replace(target, target + call if name == 'leave-after-the-take' else call + target, 1)
    elif src.count(old) != 1:
        sys.exit(f'mutation {name}: pattern found {src.count(old)} times')
    else:
        text[where] = src.replace(old, new)


def build_and_run(text, cc, preemptions, race=None):
    c = HARNESS
    for name, body in text.items():
        c = c.replace(f'@{name.upper()}@', body)
    with tempfile.TemporaryDirectory() as d:
        cfile, exe = Path(d) / 'replay.c', Path(d) / 'replay'
        cfile.write_text(c)
        subprocess.run([cc, '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-Wno-unused-parameter', '-Wno-missing-field-initializers', '-Wno-maybe-uninitialized',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-o', str(exe), str(cfile)],
                       check=True)
        return subprocess.run([str(exe), str(preemptions)] + ([race] if race else [])).returncode


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    ap.add_argument('--preemptions', type=int, default=1)
    ap.add_argument('--cc', default='cc')
    args = ap.parse_args()
    text = extract(ROOT)
    race = None
    if args.mutation:
        mutate(text, args.mutation)
        if len(MUTATIONS[args.mutation]) > 3:
            args.preemptions, race = MUTATIONS[args.mutation][3]
    sys.exit(build_and_run(text, args.cc, args.preemptions, race))


if __name__ == '__main__':
    main()
