#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the real HPD notice of a 13.5 HDMI output through its orderings.

The firmware is told at once when an HDMI display drops HPD, and that it is
back by the next connect. Every place where the driver lowers that HPD owes
the firmware a high, and none is sent before the HDMI converter has booted. The
fixture compiles the functions that do this in dcp-fabric-hdmi.c, the places
in dcp.c that lower or raise HPD, and those that power the converter, against
mocks, with a clock and a work queue the test drives.

--mutation names a change to the production code that the matrix must kill.
"""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
APPLE = 'drivers/gpu/drm/apple/'
FORGET = 'dcp_fabric_hdmi_forget_hpd_locked(dcp);'
NOTE = 'dcp_fabric_hdmi_note_low_locked(dcp);'
RESTORE = 'dcp_fabric_hdmi_converter_restore(dcp, false);'
RAW_ON = 'gpiod_set_value_cansleep(dcp->dp2hdmi_pwren, 1);'
EARLY = ('if (!port && dp2hdmi_13_5 && dcp->hdmi_fw_hpd_low)\n'
         '\t\t\t\tdcp_fabric_hdmi_raise_hpd_locked(dcp);\n')
LATE = 'if (!port && dp2hdmi_13_5) {'
GUARD = 'scoped_guard(mutex, &dcp->hpd_mutex) {'

FUNCTIONS = ('dcp_hdmi_converter_power_locked', 'dcp_hdmi_converter_set',
             'dcp_fabric_hdmi_converter_restore', 'dcp_hdmi_converter_booting',
             'dcp_fabric_hdmi_note_low_locked', 'dcp_fabric_hdmi_forget_hpd_locked',
             'dcp_fabric_hdmi_raise_hpd_locked', 'dcp_fabric_hdmi_waited_locked',
             'dcp_hdmi_hpd_high_work',
             'dcp_hdmi_hpd_notified', 'dcp_hdmi_lower_hpd_locked',
             'dcp_hdmi_hpd_low_work', 'dcp_fabric_hdmi_converter_sleep_off',
             'dcp_fabric_hdmi_converter_wake', 'dcp_hdmi_observed')
# From dcp.c, after a mock of dcp_fabric_hdmi_reinit() around its own lines.
DCP_FUNCTIONS = ('dcp_release_adopted_dptx', 'dcp_s2r_ext_withdraw_port',
                 'dcp_restarted_hdmi_reconnect')

# name: (part, old, new)
MUTATIONS = {
    # Take a high that was not sent for told: nothing ever sends it again.
    'forget-on-error': ('dcp_fabric_hdmi_raise_hpd_locked',
                        '\telse\n\t\t' + FORGET, '\t' + FORGET),
    # Leave a port that is still connected without its HPD high.
    'no-connected-raise': ('early', EARLY, ';\n'),
    # Ignore a display that drops HPD before its connect is through.
    'drop-needs-connected': ('dcp_hdmi_observed',
                             'if (dcp_hdmi_hpd_notified(dcp))',
                             'if (dcp_hdmi_hpd_notified(dcp) && dcp->dptxport[0].connected)'),
    # Call the firmware from the interrupt, under the fabric lock.
    'notify-in-irq': ('dcp_hdmi_observed',
                      'queue_work(system_freezable_wq, &dcp->hdmi_hpd_low_wq);',
                      'dcp_hdmi_hpd_low_work(&dcp->hdmi_hpd_low_wq);'),
    # Raise HPD while the converter boots, on any connect after the first.
    'ignore-boot': ('dcp_hdmi_converter_booting',
                    'if (!dcp->hdmi_converter_up)', 'if (true)'),
    # Drop a high owed in the boot: a converter that kept its power stays dark.
    'drop-in-boot': ('dcp_fabric_hdmi_raise_hpd_locked',
                     'queue_delayed_work(system_freezable_wq, &dcp->hdmi_hpd_high_wq,\n'
                     '\t\t\t\t   msecs_to_jiffies(boot_ms));', FORGET),
    # Send it over the link that a converter which did boot has brought up.
    'high-on-live-link': ('dcp_hdmi_hpd_high_work',
                          'READ_ONCE(dcp->dptxport[0].link_rate)', 'false'),
    # The same from a connect tried again, whose wait saw the converter end its boot.
    'retry-high-on-live-link': ('late', 'dcp_fabric_hdmi_waited_locked(dcp);',
                                'dcp_fabric_hdmi_raise_hpd_locked(dcp);'),
    # Take a low from after the boot for one that the converter's HPD answered.
    'late-low-forgotten': ('dcp_fabric_hdmi_note_low_locked',
                           'dcp->hdmi_fw_hpd_low_at = ktime_get();', ';'),
    # Send it for a port that was released meanwhile.
    'high-on-released-port': ('dcp_hdmi_hpd_high_work',
                              ' &&\n\t\t    dcp->dptxport[0].connected', ''),
    # Lose the one that a resume left before the work was enabled.
    'no-high-after-resume': ('enable', 'if (READ_ONCE(dcp->hdmi_fw_hpd_low))', 'if (false)'),
    # Raise HPD for a display that is gone again.
    'raise-without-display': ('dcp_fabric_hdmi_raise_hpd_locked',
                              'dcp_hdmi_hpd_value(dcp) <= 0 ||', ''),
    # Tell the firmware low when HPD is back already.
    'low-without-look': ('dcp_hdmi_lower_hpd_locked',
                         ' || dcp_hdmi_hpd_value(dcp) != 0', ''),
    # Lower HPD without owing the firmware a high, at each place that does it.
    'notice-not-noted': ('dcp_hdmi_lower_hpd_locked', NOTE, ''),
    'adopted-not-noted': ('dcp_release_adopted_dptx', NOTE, ';'),
    'unplug-not-noted': ('unplug', NOTE, ';'),
    'sleep-not-noted': ('dcp_s2r_ext_withdraw_port', NOTE, ';'),
    'hibernation-not-noted': ('hib-low', NOTE, ''),
    # Note it ahead of the call: a connect meanwhile raises HPD before the low.
    'note-before-call': ('unplug',
                         'ret = dptxport_set_hpd(service, false);\n\t\t\tif (!port) {\n'
                         '\t\t\t\tscoped_guard(mutex, &dcp->hpd_mutex)\n\t\t\t\t\t' + NOTE + '\n\t\t\t}',
                         'if (!port) {\n\t\t\t\tscoped_guard(mutex, &dcp->hpd_mutex)\n\t\t\t\t\t' + NOTE +
                         '\n\t\t\t}\n\t\t\tret = dptxport_set_hpd(service, false);'),
    # Keep it for the new firmware that a restored hibernation image finds.
    'keep-at-hibernation': ('hib-restored', FORGET, ''),
    # Forget it over a sleep, which the 13.5 firmware's state survives.
    'forget-at-restart': ('dcp_restarted_hdmi_reconnect',
                          'dcp->dptxport[1].connected = false;',
                          'dcp->dptxport[1].connected = false;\n' + FORGET),
    # Power the converter without a look at whether it boots from there.
    'probe-no-boot': ('probe', 'dcp->hdmi_converter_up = ktime_get();', ';'),
    'resume-no-boot': ('resume', RESTORE, RAW_ON),
    'hibernation-no-boot': ('hib-power', RESTORE, RAW_ON),
    'restart-no-boot': ('dcp_restarted_hdmi_reconnect', 'pm_resume_via_firmware()', 'false'),
    # Take a converter that never lost its power for one that boots.
    'always-boots': ('dcp_hdmi_converter_power_locked',
                     '!gpiod_get_value_cansleep(dcp->dp2hdmi_pwren)', 'true'),
    # Take a converter that a resume powered up long ago for a cold one.
    'late-is-cold': ('dcp_fabric_hdmi_converter_wake', ' && dcp_hdmi_converter_booting(dcp)', ''),
}


def block(text, start):
    opening = text.index('{', start)
    depth = 0
    for end in range(opening, len(text)):
        depth += text[end] == '{'
        depth -= text[end] == '}'
        if not depth:
            return text[start:end + 1]
    raise AssertionError('unbalanced production block')


def function(text, name):
    # Not a comment that names the function.
    match = re.search(r'\n((?! \*)(?:static )?[^\n;]*\b' + name + r'\([^;{}]*\)\n)\{', text)
    assert match, name
    return block(text, match.start(1))


def inside(text, name, start):
    """The block that begins with @start in function @name."""
    body = function(text, name)
    return block(body, body.index(start))


def lines(text, name, start, end):
    """What function @name has from @start up to @end."""
    body = function(text, name)
    first = body.index(start)
    return body[first:body.index(end, first)]


HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define smp_store_release(p, v) (*(p) = (v))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define KUNIT_STATIC_STUB_REDIRECT(...) ((void)0)
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define IS_ERR_OR_NULL(p) (!(p) || IS_ERR(p))
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define MSEC_PER_SEC 1000U
#define DCP_V27_EXT_WITHDRAW_MS 15000U
#define dev_info(...) ((void)0)
#define dev_dbg(...) ((void)0)
#define dev_warn(...) ((void)0)
#define msleep(ms) (now += (ms))
typedef int64_t ktime_t;
typedef uint32_t u32;
typedef int64_t s64;
struct mutex { int held; };
struct work_struct { bool pending; };
struct delayed_work { struct work_struct work; bool disabled; ktime_t due; };
struct gpio_desc { int level; };
struct apple_epic_service { int unused; };
struct dptx_port {
	bool enabled, connected, closed, tile_hint, release_owed;
	int enable_completion, linkcfg_completion;
	u32 link_rate;
	struct apple_epic_service *service;
};
enum { DCP_FIRMWARE_V_13_5 = 1, DCP_FIRMWARE_V_27_0 };
enum { GPIOD_ASIS, GPIOD_OUT_HIGH };
struct apple_dcp {
	void *dev, *active_typec_route, *avep, *fixed_phy;
	struct gpio_desc *hdmi_hpd, *hdmi_pwren, *dp2hdmi_pwren;
	struct mutex hpd_mutex, hdmi_converter_lock;
	struct dptx_port dptxport[2];
	struct work_struct hdmi_hpd_low_wq;
	struct delayed_work hdmi_hpd_high_wq;
	ktime_t hdmi_converter_up, hdmi_fw_hpd_low_at;
	int fw_compat;
	bool external_native, rtkit_adopted, hdmi_converter_on, hdmi_fw_hpd_low;
	bool hdmi_link_settled, hdmi_hpd_dropped, typec_poweron_hpd, dp2hdmi_sleep_off;
};
static struct mutex dcp_typec_fabric_lock;
static struct apple_dcp *cur;
static int failures, send_ret;
static bool via_firmware;
static const char *case_name = "";
static char sent[32];
static ktime_t now;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d (%s: %s)\n", __LINE__, case_name, #c); failures++; } } while (0)

static struct mutex *take(struct mutex *m) { CHECK(!m->held); m->held++; return m; }
static void drop(struct mutex **m) { (*m)->held--; }
#define guard(kind) struct mutex *held_##kind __attribute__((cleanup(drop))) = take
#define scoped_guard(kind, m) \
	for (struct mutex *s __attribute__((cleanup(drop))) = take(m), *once = s; once; once = NULL)
#define lockdep_assert_held(m) CHECK((m)->held)

static ktime_t ktime_get(void) { return now; }
static s64 ktime_ms_delta(ktime_t later, ktime_t earlier) { return later - earlier; }
static void gpiod_set_value_cansleep(struct gpio_desc *g, int v) { g->level = v; }
static int gpiod_get_value_cansleep(struct gpio_desc *g) { return g->level; }
static int __attribute__((unused)) gpiod_direction_output(struct gpio_desc *g, int v)
{ g->level = v; return 0; }
static bool pm_resume_via_firmware(void) { return via_firmware; }
static int dcp_hdmi_hpd_value(struct apple_dcp *d) { return d->hdmi_hpd->level; }
static bool dcp_is_typec_output(struct apple_dcp *d) { (void)d; return false; }
static bool dptx_service_available(struct dptx_port *p) { return p->enabled; }
static int dcp_fabric_pmp_assert(struct apple_dcp *d, const char *why)
{ (void)d; (void)why; return 0; }
static void dcp_fabric_pmp_idle(struct apple_dcp *d) { (void)d; }
static void dcp_hdmi_hpd_observed(struct apple_dcp *d, bool high, bool debounced)
{ (void)d; (void)high; (void)debounced; }
static void dcp_ext_idle_kick(struct apple_dcp *d) { (void)d; }
static void dcp_hdmi_connect_retry_cancel(struct apple_dcp *d) { (void)d; }
static bool dcp_hdmi_converter_managed(struct apple_dcp *d) { return d->dp2hdmi_pwren; }
static void dcp_fabric_hdmi_converter_idle(struct apple_dcp *d) { (void)d; }
static void av_service_disconnect(struct apple_dcp *d) { (void)d; }
static void reinit_completion(int *c) { *c = 0; }
static bool dcp_t8132_fw27(struct apple_dcp *d) { (void)d; return false; }
static void dcp_t8132_settle_locked(struct apple_dcp *d) { (void)d; }
static bool dcp_t8132_port_held_locked(struct apple_dcp *d) { (void)d; return false; }
static int dcp_dptx_release_locked(struct apple_dcp *d, u32 port) { (void)d; (void)port; return 0; }
static void dcp_fixed_hdmi_reconnect(struct apple_dcp *d, bool wait) { (void)d; (void)wait; }
static int dcp_fixed_output_error(struct apple_dcp *d, int err, const char *what)
{ (void)d; (void)what; return err; }
static int system_freezable_wq __attribute__((unused));
static void queue_work(int wq, struct work_struct *w) { (void)wq; w->pending = true; }
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
#define msecs_to_jiffies(ms) (ms)
static void queue_delayed_work(int wq, struct delayed_work *w, unsigned long delay)
{
	(void)wq;
	if (w->disabled || w->work.pending)
		return;
	w->work.pending = true;
	w->due = now + delay;
}

static int tell(struct apple_epic_service *service, bool hpd)
{
	size_t n = strlen(sent);

	CHECK(service == cur->dptxport[0].service);
	if (send_ret)
		return send_ret;
	assert(n + 1 < sizeof(sent));
	sent[n] = hpd ? 'H' : 'L';
	sent[n + 1] = 0;
	return 0;
}
/* The calls that do not wait for the answer: ordered by hpd_mutex. */
static int dcp_hdmi_send_hpd(struct apple_epic_service *service, bool hpd)
{
	CHECK(cur->hpd_mutex.held);
	CHECK(!dcp_typec_fabric_lock.held);
	CHECK(!cur->hdmi_converter_lock.held);
	return tell(service, hpd);
}
static void (*while_calling)(struct apple_dcp *dcp);
static int dptxport_set_hpd(struct apple_epic_service *service, bool hpd)
{
	/* Not under hpd_mutex, so another thread may connect ahead of it. */
	if (while_calling)
		while_calling(cur);
	return tell(service, hpd);
}
static bool dcp_t8132_tunnel_gone(struct apple_dcp *d, u32 port) { (void)d; (void)port; return false; }
static void dcp_t8132_dptx_teardown_log(struct apple_dcp *d, u32 port, const char *what, int ret)
{ (void)d; (void)port; (void)what; (void)ret; }
static int dptxport_set_hpd_timeout(struct apple_epic_service *service, bool hpd, unsigned int ms)
{ (void)ms; return tell(service, hpd); }
static int dptxport_release_display(struct apple_epic_service *service)
{ (void)service; return 0; }
static int dcp_dptx_disconnect(struct apple_dcp *d, u32 port)
{ d->dptxport[port].connected = false; return 0; }

static struct gpio_desc hpd, pwren;
static struct gpio_desc *devm_gpiod_get_optional(void *dev, const char *name, int flags)
{
	(void)dev;
	assert(!strcmp(name, "dp2hdmi-pwren"));
	if (flags == GPIOD_OUT_HIGH)
		pwren.level = 1;
	return &pwren;
}
'''

CHECKS = r'''
/*
 * What dcp_dptx_connect_raw() does with HPD, around a wait the caller fills. A
 * port that is still connected goes no further: false.
 */
static bool connect_begin(struct apple_dcp *dcp)
{
	bool dp2hdmi_13_5 = dcp->fw_compat == DCP_FIRMWARE_V_13_5;
	int port = 0;

	guard(mutex)(&dcp->hpd_mutex);
	if (dcp->dptxport[port].connected) {
		EARLY_RAISE
		return false;
	}
	(void)dp2hdmi_13_5;
	dcp->dptxport[port].link_rate = 0;
	dcp->dptxport[port].connected = true;
	return true;
}

static void connect_end(struct apple_dcp *dcp)
{
	bool dp2hdmi_13_5 = dcp->fw_compat == DCP_FIRMWARE_V_13_5;
	int port = 0;

	LATE_RAISE
}

/* The whole of it; returns whether the converter was cold. */
static bool connect(struct apple_dcp *dcp)
{
	bool cold = dcp_fabric_hdmi_converter_wake(dcp);
	bool went_on;

	went_on = connect_begin(dcp);
	if (went_on)
		connect_end(dcp);
	return cold;
}

/* DPMS on, in the middle of another thread's call to the firmware. */
static void power_on(struct apple_dcp *dcp)
{
	connect_begin(dcp);
}

/* dcp_dptx_drop_oob() */
static void unplug(struct apple_dcp *dcp)
{
	u32 port = 0;
	int ret;

	UNPLUG
	ret = dcp_dptx_disconnect(dcp, port);
out:
	(void)ret;
}

/* dcp_hib_release_ext_link() */
static void hib_low(struct apple_dcp *dcp)
{
	int ret = 0;

	HIB_LOW
	(void)ret;
	dcp_dptx_disconnect(dcp, 0);
}

/* dcp_hib_quiesce_ext(): a restored image finds firmware that knows nothing. */
static void hib_restored(struct apple_dcp *dcp)
{
	unsigned int i;

	HIB_RESTORED
}

/* dcp_hib_ext_relink() */
static void hib_power(struct apple_dcp *dcp)
{
	HIB_POWER
}

/* dcp_platform_resume() */
static void resume(struct apple_dcp *dcp)
{
	RESUME
}

static int probe(struct apple_dcp *dcp)
{
	void *dev = NULL;
	int ret = 0;

	PROBE
fixed_done:
	return ret;
}

/* The HPD interrupt: it holds the fabric lock and must not wait. */
static void hpd_irq(struct apple_dcp *dcp, bool high)
{
	dcp->hdmi_hpd->level = high;
	guard(mutex)(&dcp_typec_fabric_lock);
	dcp_hdmi_observed(dcp, high, false);
}

static void run_work(struct apple_dcp *dcp)
{
	if (!dcp->hdmi_hpd_low_wq.pending)
		return;
	dcp->hdmi_hpd_low_wq.pending = false;
	dcp_hdmi_hpd_low_work(&dcp->hdmi_hpd_low_wq);
}

/* @ms go by, with the work that comes due in them. */
static void pass(struct apple_dcp *dcp, unsigned int ms)
{
	struct delayed_work *w = &dcp->hdmi_hpd_high_wq;
	ktime_t end = now + ms;

	while (w->work.pending && w->due <= end) {
		if (w->due > now)
			now = w->due;
		w->work.pending = false;
		dcp_hdmi_hpd_high_work(&w->work);
	}
	now = end;
}

/* The converter raised HPD, and the firmware has set up the link. */
static void link_up(struct apple_dcp *dcp)
{
	dcp->dptxport[0].link_rate = 0x14;
}

/* A sleep in which the firmware stops: dcp_disable_typec_work(), then the low. */
static void sleep_on(struct apple_dcp *dcp)
{
	dcp->hdmi_hpd_high_wq.disabled = true;
	dcp->hdmi_hpd_high_wq.work.pending = false;
	dcp_s2r_ext_withdraw_port(dcp, 0);
	dcp->dptxport[0].link_rate = 0;
	via_firmware = true;
	now += 60000;
}

/* Its resume, which connects before dcp_enable_typec_work(). */
static void wake_up(struct apple_dcp *dcp)
{
	dcp_restarted_hdmi_reconnect(dcp);
	CHECK(connect(dcp));
	now += 38;
	dcp->hdmi_hpd_high_wq.disabled = false;
	ENABLE
}

/*
 * The same with a connect that the firmware does not answer for a second, and the
 * retry two seconds later (dcp_hdmi_connect_retry_work()), up to its link wait.
 */
static void wake_up_retry(struct apple_dcp *dcp)
{
	dcp_restarted_hdmi_reconnect(dcp);
	CHECK(dcp_fabric_hdmi_converter_wake(dcp));
	now += 1000;
	dcp->hdmi_hpd_high_wq.disabled = false;
	ENABLE
	pass(dcp, 2000);
	CHECK(!dcp_fabric_hdmi_converter_wake(dcp));
	CHECK(connect_begin(dcp));
}

static struct apple_epic_service service;
static struct apple_dcp dcp;

static void firmware_up(void)
{
	dcp.dptxport[0].enabled = true;
	dcp.dptxport[0].service = &service;
}

/* A display on a converter that has been up for a while. */
static void setup(const char *name)
{
	case_name = name;
	sent[0] = 0;
	send_ret = 0;
	via_firmware = false;
	now = 100000;
	hpd.level = 1;
	dcp = (struct apple_dcp){ .hdmi_hpd = &hpd, .dp2hdmi_pwren = &pwren,
		.fw_compat = DCP_FIRMWARE_V_13_5, .fixed_phy = &dcp,
		.dptxport = { { .connected = true } } };
	firmware_up();
	cur = &dcp;
	dcp_hdmi_converter_set(&dcp, true);
	now += 60000;
}

/* A running session that a boot stage handed over. */
static void setup_adopted(const char *name)
{
	setup(name);
	dcp.rtkit_adopted = true;
	dcp.dptxport[0].connected = false;
}

int main(void)
{
	/* A pulse: low at once, high with the connect for the display's return. */
	setup("pulse");
	hpd_irq(&dcp, false);
	CHECK(!sent[0]);
	run_work(&dcp);
	CHECK(!strcmp(sent, "L") && dcp.hdmi_fw_hpd_low);
	hpd_irq(&dcp, true);
	connect_begin(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);

	/* The port was released in between: the raise comes after the link wait. */
	setup("replug");
	hpd_irq(&dcp, false);
	run_work(&dcp);
	dcp.dptxport[0].connected = false;
	hpd_irq(&dcp, true);
	connect_begin(&dcp);
	connect_end(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);

	/* The high does not get through: the next connect sends it. */
	setup("failed-high");
	hpd_irq(&dcp, false);
	run_work(&dcp);
	hpd_irq(&dcp, true);
	send_ret = -ETIMEDOUT;
	connect_begin(&dcp);
	CHECK(!strcmp(sent, "L") && dcp.hdmi_fw_hpd_low);
	send_ret = 0;
	connect_begin(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);

	/* A low that fails may have reached the firmware: the high is owed. */
	setup("failed-low");
	hpd_irq(&dcp, false);
	send_ret = -ETIMEDOUT;
	run_work(&dcp);
	send_ret = 0;
	hpd_irq(&dcp, true);
	connect(&dcp);
	CHECK(!strcmp(sent, "H") && !dcp.hdmi_fw_hpd_low);

	/* HPD drops before the connect has the port, and again while it waits. */
	setup("drop-during-connect");
	dcp.dptxport[0].connected = false;
	hpd_irq(&dcp, false);
	connect_begin(&dcp);
	run_work(&dcp);
	CHECK(!strcmp(sent, "L") && dcp.hdmi_fw_hpd_low);
	connect_end(&dcp);
	CHECK(!strcmp(sent, "L") && dcp.hdmi_fw_hpd_low);
	hpd_irq(&dcp, true);
	connect_begin(&dcp);
	CHECK(!strcmp(sent, "LH"));

	/* A bounce while the converter boots: it raises HPD itself, and the link comes. */
	setup("bounce-in-boot");
	dcp.dptxport[0].connected = false;
	dcp_hdmi_converter_set(&dcp, false);
	dcp.hdmi_fw_hpd_low = true;
	CHECK(dcp_hdmi_converter_set(&dcp, true));
	connect_begin(&dcp);
	connect_end(&dcp);
	CHECK(!sent[0]);
	pass(&dcp, 1000);
	hpd_irq(&dcp, false);
	run_work(&dcp);
	/* Not told low either. */
	CHECK(!sent[0]);
	hpd_irq(&dcp, true);
	CHECK(!dcp_hdmi_converter_set(&dcp, true));
	connect_begin(&dcp);
	CHECK(!sent[0]);
	link_up(&dcp);
	/* Nothing is owed once it is up, and a drop right after is told as ever. */
	pass(&dcp, DCP_HDMI_CONVERTER_BOOT_MS - 1000);
	CHECK(!sent[0] && !dcp.hdmi_fw_hpd_low);
	hpd_irq(&dcp, false);
	run_work(&dcp);
	CHECK(!strcmp(sent, "L"));

	/* An adopted session raises what its release lowered, once. */
	setup_adopted("adopted");
	CHECK(!dcp_release_adopted_dptx(&dcp));
	connect(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);
	connect(&dcp);
	CHECK(!strcmp(sent, "LH"));
	/* With HPD low at its first connect, when the display is back. */
	setup_adopted("adopted-hpd-low");
	dcp_release_adopted_dptx(&dcp);
	hpd.level = 0;
	connect(&dcp);
	CHECK(!strcmp(sent, "L"));
	hpd_irq(&dcp, true);
	connect(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);
	/* With a high that fails, at the next connect. */
	setup_adopted("adopted-failed-high");
	dcp_release_adopted_dptx(&dcp);
	send_ret = -ETIMEDOUT;
	connect(&dcp);
	send_ret = 0;
	connect(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);
	/* With a release that fails, which may have lowered HPD. */
	setup_adopted("adopted-failed-release");
	send_ret = -ETIMEDOUT;
	CHECK(dcp_release_adopted_dptx(&dcp));
	connect(&dcp);
	send_ret = 0;
	connect(&dcp);
	CHECK(!strcmp(sent, "H") && !dcp.hdmi_fw_hpd_low);
	/* Not in the boot, nor after it, where the converter does it. */
	setup_adopted("adopted-cold");
	dcp_release_adopted_dptx(&dcp);
	dcp_hdmi_converter_set(&dcp, false);
	CHECK(connect(&dcp));
	pass(&dcp, 38);
	connect(&dcp);
	pass(&dcp, 2500);
	CHECK(!strcmp(sent, "L"));
	link_up(&dcp);
	pass(&dcp, 5000);
	CHECK(!strcmp(sent, "L") && !dcp.hdmi_fw_hpd_low);

	/* A sleep that the converter kept its power over: no link comes by itself. */
	setup_adopted("adopted-sleep-kept-power");
	dcp_release_adopted_dptx(&dcp);
	connect(&dcp);
	link_up(&dcp);
	sleep_on(&dcp);
	wake_up(&dcp);
	pass(&dcp, DCP_HDMI_CONVERTER_BOOT_MS - 100);
	CHECK(!strcmp(sent, "LHL") && dcp.hdmi_fw_hpd_low);
	pass(&dcp, 100);
	CHECK(!strcmp(sent, "LHLH") && !dcp.hdmi_fw_hpd_low);
	pass(&dcp, 60000);
	CHECK(!strcmp(sent, "LHLH"));
	/* It lost its power: the link is there by the end of the boot. */
	setup_adopted("adopted-sleep-lost-power");
	dcp_release_adopted_dptx(&dcp);
	connect(&dcp);
	sleep_on(&dcp);
	wake_up(&dcp);
	pass(&dcp, 2500);
	link_up(&dcp);
	pass(&dcp, 60000);
	CHECK(!strcmp(sent, "LHL") && !dcp.hdmi_fw_hpd_low);
	/* The display is away as the boot ends: its return gets the high. */
	setup_adopted("adopted-sleep-display-away");
	dcp_release_adopted_dptx(&dcp);
	connect(&dcp);
	sleep_on(&dcp);
	wake_up(&dcp);
	hpd_irq(&dcp, false);
	pass(&dcp, 10000);
	CHECK(!strcmp(sent, "LHL") && dcp.hdmi_fw_hpd_low);
	hpd_irq(&dcp, true);
	connect(&dcp);
	CHECK(!strcmp(sent, "LHLH") && !dcp.hdmi_fw_hpd_low);
	/* The port is released in the boot: the next connect sends it. */
	setup_adopted("adopted-sleep-released");
	dcp_release_adopted_dptx(&dcp);
	connect(&dcp);
	sleep_on(&dcp);
	wake_up(&dcp);
	dcp_dptx_disconnect(&dcp, 0);
	pass(&dcp, 10000);
	CHECK(!strcmp(sent, "LHL") && dcp.hdmi_fw_hpd_low);
	connect(&dcp);
	CHECK(!strcmp(sent, "LHLH") && !dcp.hdmi_fw_hpd_low);

	/* The retry of a failed connect: the converter that booted has its link up. */
	setup_adopted("retry-lost-power");
	dcp_release_adopted_dptx(&dcp);
	connect(&dcp);
	sleep_on(&dcp);
	wake_up_retry(&dcp);
	pass(&dcp, 300);
	link_up(&dcp);
	pass(&dcp, 1700);
	connect_end(&dcp);
	pass(&dcp, 60000);
	CHECK(!strcmp(sent, "LHL") && !dcp.hdmi_fw_hpd_low);
	/* One that kept its power has none, and gets the high. */
	setup_adopted("retry-kept-power");
	dcp_release_adopted_dptx(&dcp);
	connect(&dcp);
	sleep_on(&dcp);
	wake_up_retry(&dcp);
	pass(&dcp, 2000);
	connect_end(&dcp);
	CHECK(!strcmp(sent, "LHLH") && !dcp.hdmi_fw_hpd_low);
	/* The display goes in the wait: its return gets the high. */
	setup_adopted("retry-display-away");
	dcp_release_adopted_dptx(&dcp);
	connect(&dcp);
	sleep_on(&dcp);
	wake_up_retry(&dcp);
	hpd_irq(&dcp, false);
	run_work(&dcp);
	pass(&dcp, 2000);
	connect_end(&dcp);
	CHECK(!strcmp(sent, "LHL") && dcp.hdmi_fw_hpd_low);
	hpd_irq(&dcp, true);
	connect(&dcp);
	CHECK(!strcmp(sent, "LHLH") && !dcp.hdmi_fw_hpd_low);
	/* A pulse in a connect's wait, long after the boot, is told and raised. */
	setup("pulse-in-wait");
	dcp.dptxport[0].connected = false;
	CHECK(connect_begin(&dcp));
	link_up(&dcp);
	hpd_irq(&dcp, false);
	run_work(&dcp);
	hpd.level = 1;
	connect_end(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);

	/* An unplug and a new display, on a converter still up. */
	setup("unplug");
	unplug(&dcp);
	connect(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);
	/* A power-on connects while that low is on its way: the low is the last. */
	setup("unplug-power-on");
	while_calling = power_on;
	unplug(&dcp);
	while_calling = NULL;
	CHECK(sent[0] && sent[strlen(sent) - 1] == 'L' && dcp.hdmi_fw_hpd_low);
	connect(&dcp);
	CHECK(sent[strlen(sent) - 1] == 'H' && !dcp.hdmi_fw_hpd_low);

	/* An aborted sleep took neither the firmware's state nor the power. */
	setup("sleep-aborted");
	dcp_s2r_ext_withdraw_port(&dcp, 0);
	CHECK(!strcmp(sent, "L"));
	dcp_restarted_hdmi_reconnect(&dcp);
	CHECK(!connect(&dcp));
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);
	/* A sleep took the converter's power, whatever the GPIO reads. */
	setup("sleep");
	dcp_s2r_ext_withdraw_port(&dcp, 0);
	via_firmware = true;
	now += 60000;
	dcp_restarted_hdmi_reconnect(&dcp);
	now += 38;
	CHECK(connect(&dcp));
	CHECK(!strcmp(sent, "L"));
	/* The suspend powered it down itself, and its resume up. */
	setup("sleep-converter-off");
	dcp_s2r_ext_withdraw_port(&dcp, 0);
	dcp_fabric_hdmi_converter_sleep_off(&dcp);
	CHECK(!pwren.level && !dcp.hdmi_converter_up);
	dcp.dp2hdmi_sleep_off = true;
	now += 60000;
	resume(&dcp);
	CHECK(pwren.level == 1 && dcp.hdmi_converter_up == now);
	dcp_restarted_hdmi_reconnect(&dcp);
	/* A display that comes much later finds it booted, and is told high. */
	now += 10000;
	CHECK(!connect(&dcp));
	CHECK(!strcmp(sent, "LH"));

	/* A hibernation image was written, or not, and the machine goes on. */
	setup("hibernation-aborted");
	hib_low(&dcp);
	hib_power(&dcp);
	connect(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);
	/* The image was restored: new firmware, and the converter boots. */
	setup_adopted("hibernation-restored");
	dcp_release_adopted_dptx(&dcp);
	hpd.level = 0;
	pwren.level = 0;
	hib_restored(&dcp);
	CHECK(!dcp.hdmi_fw_hpd_low);
	firmware_up();
	hib_power(&dcp);
	CHECK(pwren.level == 1);
	hpd.level = 1;
	connect(&dcp);
	CHECK(!strcmp(sent, "L"));
	/* A low during that boot is not told either. */
	hpd_irq(&dcp, false);
	run_work(&dcp);
	CHECK(!strcmp(sent, "L"));

	/* Probe powers the converter, unless a boot stage has it up. */
	setup("probe-off");
	dcp.hdmi_converter_up = 0;
	pwren.level = 0;
	CHECK(!probe(&dcp) && pwren.level == 1 && dcp.hdmi_converter_on);
	CHECK(dcp.hdmi_converter_up == now);
	setup("probe-up");
	dcp.hdmi_converter_up = 0;
	CHECK(!probe(&dcp) && pwren.level == 1 && dcp.hdmi_converter_on);
	CHECK(!dcp.hdmi_converter_up);

	/* DPMS on with the display gone: the high waits for the display. */
	setup("power-on-hpd-low");
	hpd_irq(&dcp, false);
	run_work(&dcp);
	connect_begin(&dcp);
	CHECK(!strcmp(sent, "L") && dcp.hdmi_fw_hpd_low);
	hpd_irq(&dcp, true);
	connect_begin(&dcp);
	CHECK(!strcmp(sent, "LH") && !dcp.hdmi_fw_hpd_low);

	/* HPD is back before the work runs, or cannot be read: nothing to tell. */
	setup("back-before-work");
	hpd_irq(&dcp, false);
	hpd.level = 1;
	run_work(&dcp);
	hpd.level = -EIO;
	dcp.hdmi_hpd_low_wq.pending = true;
	run_work(&dcp);
	CHECK(!sent[0] && !dcp.hdmi_fw_hpd_low);

	/* Other firmware and a borrowed pipeline are not told. */
	setup("firmware-27");
	dcp.fw_compat = DCP_FIRMWARE_V_27_0;
	hpd_irq(&dcp, false);
	CHECK(!dcp.hdmi_hpd_low_wq.pending);
	dcp_s2r_ext_withdraw_port(&dcp, 0);
	CHECK(!strcmp(sent, "L") && !dcp.hdmi_fw_hpd_low);
	setup("borrowed");
	dcp.active_typec_route = &dcp;
	hpd_irq(&dcp, false);
	CHECK(!dcp.hdmi_hpd_low_wq.pending);

	if (failures)
		return 1;
	puts("PASS HDMI HPD notice: low at once, high kept until it is sent, none before the converter has booted");
	return 0;
}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = parser.parse_args()

    dcp = (ROOT / APPLE / 'dcp.c').read_text()
    fabric = (ROOT / APPLE / 'dcp-fabric-hdmi.c').read_text()
    raw = function(dcp, 'dcp_dptx_connect_raw')
    assert raw.count(EARLY) == 1 and raw.count(LATE) == 1
    parts = {name: function(fabric, name) for name in FUNCTIONS}
    parts.update({name: function(dcp, name) for name in DCP_FUNCTIONS})
    parts['fixed-hdmi'] = function((ROOT / APPLE / 'dcp-internal.h').read_text(),
                                   'dcp_is_dp2hdmi_13_5')
    parts['early'] = EARLY
    parts['late'] = block(raw, raw.index(LATE))
    parts['unplug'] = inside(dcp, 'dcp_dptx_drop_oob',
                             '{\n\t\tstruct apple_epic_service *service = NULL;')
    parts['hib-low'] = inside(dcp, 'dcp_hib_release_ext_link', GUARD)
    parts['hib-restored'] = inside(dcp, 'dcp_hib_quiesce_ext', GUARD)
    parts['hib-power'] = inside(dcp, 'dcp_hib_ext_relink',
                                'if (dcp->hdmi_pwren || dcp->dp2hdmi_pwren) {')
    parts['enable'] = lines(dcp, 'dcp_enable_typec_work',
                            'if (READ_ONCE(dcp->hdmi_fw_hpd_low))',
                            'scoped_guard(mutex, &dcp->hpd_mutex)')
    parts['resume'] = inside(dcp, 'dcp_platform_resume', 'if (dcp->dp2hdmi_sleep_off) {')
    parts['probe'] = lines(dcp, 'dcp_platform_probe_pipe',
                           'dcp->dp2hdmi_pwren = devm_gpiod_get_optional(',
                           '/* The converter rails must be stable')
    parts['reinit'] = lines(fabric, 'dcp_fixed_hdmi_reinit_locked',
                            'if (dcp->hdmi_pwren)', 'if (dcp->typec_mux')
    if args.mutation:
        part, old, new = MUTATIONS[args.mutation]
        assert parts[part].count(old) == 1, args.mutation
        parts[part] = parts[part].replace(old, new)

    boot = re.search(r'#define DCP_HDMI_CONVERTER_BOOT_MS\s+\d+\n', fabric)
    assert boot, 'DCP_HDMI_CONVERTER_BOOT_MS'
    checks = CHECKS.replace('\tENABLE\n\tpass(', '\t' + parts['enable'] + '\n\tpass(')
    for name in ('early', 'late', 'unplug', 'hib-low', 'hib-restored', 'hib-power',
                 'resume', 'enable', 'probe'):
        mark = name.upper().replace('-', '_') + ('_RAISE' if name in ('early', 'late') else '')
        checks = re.sub(r'^(\t+)' + mark + '$', lambda m, n=name: m.group(1) + parts[n],
                        checks, count=1, flags=re.M)
    code = (HARNESS + boot.group(0) + parts['fixed-hdmi'] + '\n' +
            '\n'.join(parts[n] for n in FUNCTIONS) +
            '\nstatic void dcp_fabric_hdmi_reinit(struct apple_dcp *dcp, const char *why)\n'
            '{\n\t(void)why;\n\t' + parts['reinit'] + '\n}\n' +
            '\n'.join(parts[n] for n in DCP_FUNCTIONS) + checks)

    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / 'check.c'
        path.write_text(code)
        subprocess.run(['clang', '-std=gnu11', '-Wall', '-Werror', '-Wno-unused-function',
                        '-fsanitize=address,undefined', str(path), '-o', str(path.with_suffix(''))],
                       check=True)
        sys.exit(subprocess.run([str(path.with_suffix(''))]).returncode)


if __name__ == '__main__':
    main()
