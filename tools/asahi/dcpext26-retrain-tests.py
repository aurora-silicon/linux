#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Replay a READY worker waiting behind a native26 layout-changing commit."""
from pathlib import Path
import subprocess
import tempfile
import sys

root = Path(__file__).resolve().parents[2]
s = (root / 'drivers/gpu/drm/apple/iomfb.c').read_text()
a = s.index('static int dcp_release_crtc(')
b = s.index('\nvoid dcp_handle_hotplug_actions', a)
body = s[a:b]
if '--negative-control' in sys.argv:
    a = body.index('\t} else if (dcp_is_ext26(dcp) && crtc && crtc->state &&')
    b = body.index('\t} else if (dcp_ext_relinks(dcp) && crtc && crtc->state &&', a)
    body = body[:a] + body[b:]
if '--arm-on-success' in sys.argv:
    old = '\tif (ret) {\n\t\t/* Not for a display unplugged'
    assert body.count(old) == 1
    body = body.replace(old, '\tif (true) {\n\t\t/* Not for a display unplugged')
if '--arm-unplugged' in sys.argv:
    old = '\t\t\tif (dcp->typec_cable_connected) {'
    assert body.count(old) == 1
    body = body.replace(old, '\t\t\tif (true) {')
if '--clear-before-done' in sys.argv:
    old = '\t\tdcp_link_recovery_done(dcp);\n\t\tWRITE_ONCE(dcp->typec_modeset_failed, false);'
    assert body.count(old) == 1
    body = body.replace(old, '\t\tWRITE_ONCE(dcp->typec_modeset_failed, false);\n\t\tdcp_link_recovery_done(dcp);')
if '--count-hdmi-cycle' in sys.argv:
    old = ' &&\n\t\t\t    dcp_retrain_power_cycles(dcp)) {'
    assert body.count(old) == 1
    body = body.replace(old, ') {')
if '--arm-h17p' in sys.argv:
    old = ' &&\n\t       dcp->fw_compat != DCP_FIRMWARE_H17P && !dcp_is_usb4_output(dcp);'
    assert body.count(old) == 1
    body = body.replace(old, ';')

pre = r'''
#include <assert.h>
#include <stddef.h>
#include <stdbool.h>
#include <errno.h>
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define atomic_inc(v) ((*(v))++)
struct mutex { int unused; };
#define scoped_guard(kind, lock) for (int once_ = ((void)(lock), 1); once_; once_ = 0)
#define DCP_TUNNEL_POWER_CYCLES 2
enum { DCP_FIRMWARE_V_13_5 = 135, DCP_FIRMWARE_H17P = 170 };
struct mode { int id; };
struct device { int unused; };
struct drm_device { int unused; };
struct drm_modeset_acquire_ctx { int unused; };
struct drm_crtc_state { bool active; struct mode mode; };
struct drm_crtc { struct drm_crtc_state *state; };
enum { DRM_LINK_STATUS_GOOD, DRM_LINK_STATUS_BAD };
struct drm_connector_state { struct drm_crtc *crtc; int link_status; };
struct apple_connector { struct { struct drm_device *dev; struct drm_connector_state *state; } base; };
struct apple_dcp { bool native, admitted, external_stopped, main_display, external_native;
		   bool typec_modeset_failed, typec_cable_connected;
		   unsigned int tunnel_power_cycles; struct device *dev;
		   unsigned int fw_compat, link_recovery_tries; int modesets_done;
		   struct mutex hpd_mutex;
		   struct { bool valid; } mode_state; };
struct drm_mode_set { struct drm_crtc *crtc; };
static int resets, toggles, releases, transition;
static bool lost, unlisted, follows, t604x = true, typec = true, retained, t6020, usb4;
static int recoveries;
static bool __attribute__((unused)) dcp_is_usb4_output(struct apple_dcp *d) { return usb4; }
static void dcp_link_recovery_arm(struct apple_dcp *d) { assert(d->typec_modeset_failed); recoveries++; }
static bool done_saw_failed;
static void dcp_link_recovery_done(struct apple_dcp *d)
{
	/* Whether the failed mode set is still the one being ended. */
	done_saw_failed = d->typec_modeset_failed;
	d->link_recovery_tries = 0;
	d->modesets_done++;
}
static int power_cycles_logged;
static struct apple_dcp *current;
static void acquire(void) {
 /* Model the commit that held the modeset locks before the queued worker. */
 if (transition) {
  current->admitted = false;
  current->mode_state.valid = false;
  /* Reconnect has already started; the old patch's guard no longer holds. */
  current->external_stopped = false;
 }
}
#define DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, flags, ret) do { acquire();
#define DRM_MODESET_LOCK_ALL_END(dev, ctx, ret) } while (0)
static bool dcp_is_ext26(struct apple_dcp *d) { return d->native; }
static bool dcp_has_mode(struct apple_dcp *d, const struct mode *m) { return d->admitted && m->id == 1; }
static bool dcp_ext_relinks(struct apple_dcp *d) { return t604x; }
static bool dcp_mode_settable(struct apple_dcp *d, const struct mode *m) { return !unlisted; }
static const struct mode *dcp_crtc_phys_mode(const struct drm_crtc_state *cs) { return &cs->mode; }
static bool dcp_typec_follows_crtc(struct apple_dcp *d) { return follows; }
static bool dcp_is_typec_output(struct apple_dcp *d) { return typec; }
static bool dcp_is_retained_external(struct apple_dcp *d) { return retained; }
static bool dcp_uses_t6020_tunnel_flow(struct apple_dcp *d) { return t6020; }
static void dev_info(struct device *d, const char *fmt, ...) { assert(d); power_cycles_logged++; }
static bool dcp_crtc_lost_route(struct drm_crtc *c, struct apple_connector *p) { return lost; }
static bool dcp_crtc_can_retrain(struct drm_crtc *c, struct apple_connector *p) { return true; }
static int drm_atomic_helper_set_config(struct drm_mode_set *s, void *ctx) { releases++; return 0; }
static int dcp_set_crtc_active(struct apple_connector *p, struct drm_crtc *c,
                               struct drm_modeset_acquire_ctx *ctx, bool on) {
 assert(on ? p && p->base.state->crtc == c : !p);
 if (on)
  p->base.state->link_status = DRM_LINK_STATUS_GOOD;
 toggles++;
 c->state->active = on;
 return 0;
}
static int dcp_external_commit_relink(struct apple_connector *p, struct drm_crtc *c,
                                      struct drm_modeset_acquire_ctx *ctx) {
 resets++;
 if (!current->admitted)
  return -EINVAL;
 p->base.state->link_status = DRM_LINK_STATUS_GOOD;
 return 0;
}
'''
main = r'''
int main(void) {
 (void)dcp_is_ext26; (void)dcp_has_mode;
 struct drm_crtc_state cs = {.active=true,.mode.id=1};
 struct drm_crtc crtc = {.state=&cs};
 struct drm_connector_state state = {.crtc=&crtc,.link_status=DRM_LINK_STATUS_BAD};
 struct apple_connector c = {.base.state=&state};
 struct device dev;
 struct apple_dcp d = {.native=true,.admitted=true,.dev=&dev}; current=&d;
 transition=1;
 assert(dcp_retrain_active_crtc(&c,&d,false)==0);
 assert(!resets && !toggles && !releases);
 assert(state.link_status == DRM_LINK_STATUS_BAD);
 transition=0; d.admitted=true; /* fresh catalogue READY must still retrain */
 assert(!dcp_retrain_active_crtc(&c,&d,false) && resets==1);
 assert(state.link_status == DRM_LINK_STATUS_BAD);
 d.mode_state.valid=true; /* prior commit already completed the work */
 assert(!dcp_retrain_active_crtc(&c,&d,false) && resets==1);
 assert(state.link_status == DRM_LINK_STATUS_GOOD);
 d.native=false; d.mode_state.valid=false;
 assert(!dcp_retrain_active_crtc(&c,&d,false) && resets==2);
 /* A power cycle of an output DCP_TUNNEL_POWER_CYCLES does not bound is not counted. */
 assert(!dcp_retrain_active_crtc(&c,&d,true) && toggles==2 &&
        !d.tunnel_power_cycles && !power_cycles_logged);
 assert(state.link_status == DRM_LINK_STATUS_BAD);
 /* A sink just woken that lists only its base modes: no reset until the full list. */
 unlisted=true;
 assert(dcp_retrain_active_crtc(&c,&d,false)==-ENOENT && resets==2 && toggles==2);
 /* unless the Type-C route follows this CRTC, whose own mode set reads the list */
 follows=true;
 assert(!dcp_retrain_active_crtc(&c,&d,false) && resets==3);
 /* and only on T604x: elsewhere the reset goes ahead as before */
 follows=false; t604x=false;
 assert(!dcp_retrain_active_crtc(&c,&d,false) && resets==4);
 unlisted=follows=false; t604x=true;
 d.native=true; d.admitted=false; lost=true;
 assert(!dcp_retrain_active_crtc(&c,&d,false) && releases==1);
 /* A Type-C output whose last mode set failed power-cycles too, counted once. */
 state.crtc=&crtc; lost=false; d.native=false; d.admitted=true; d.mode_state.valid=false;
 d.main_display=false; d.external_native=false; d.typec_modeset_failed=true;
 assert(dcp_retrain_power_cycles(&d));
 assert(!dcp_retrain_active_crtc(&c,&d,true) && toggles==4 &&
        d.tunnel_power_cycles==1 && power_cycles_logged==1);
 /* A retrain that only relinks leaves the count alone. */
 assert(!dcp_retrain_active_crtc(&c,&d,false) && resets==5 &&
        d.tunnel_power_cycles==1 && power_cycles_logged==1);
 /* Not the main display, nor an external processor with a recovery of its own. */
 d.main_display=true; assert(!dcp_retrain_power_cycles(&d)); d.main_display=false;
 d.external_native=true; assert(!dcp_retrain_power_cycles(&d)); d.external_native=false;
 retained=true; assert(!dcp_retrain_power_cycles(&d)); retained=false;
 typec=false; assert(!dcp_retrain_power_cycles(&d)); typec=true;
 d.typec_modeset_failed=false; assert(!dcp_retrain_power_cycles(&d));
 /* A rebuilt T6020 tunnel power-cycles whatever its mode set did. */
 t6020=true; assert(dcp_retrain_power_cycles(&d)); t6020=false;

 /* The link recovery is armed by a failed mode set only, and a working one ends it. */
 d.fw_compat=DCP_FIRMWARE_V_13_5; d.tunnel_power_cycles=2; d.link_recovery_tries=3;
 d.typec_cable_connected=true;
 dcp_typec_modeset_done(&d,0);
 assert(!recoveries && !d.typec_modeset_failed && d.tunnel_power_cycles==2 &&
        d.link_recovery_tries==3 && !d.modesets_done);
 dcp_typec_modeset_done(&d,-ETIMEDOUT);
 assert(recoveries==1 && d.typec_modeset_failed);
 dcp_typec_modeset_done(&d,-ETIMEDOUT);
 assert(recoveries==2 && d.typec_modeset_failed);
 dcp_typec_modeset_done(&d,0);
 assert(recoveries==2 && !d.typec_modeset_failed && !d.tunnel_power_cycles &&
        !d.link_recovery_tries && d.modesets_done==1);
 /* Not on outputs whose owners connect them again. */
 d.main_display=true; dcp_typec_modeset_done(&d,-ETIMEDOUT); d.main_display=false;
 d.external_native=true; dcp_typec_modeset_done(&d,-ETIMEDOUT); d.external_native=false;
 retained=true; dcp_typec_modeset_done(&d,-ETIMEDOUT); retained=false;
 typec=false; dcp_typec_modeset_done(&d,-ETIMEDOUT); typec=true;
 usb4=true; dcp_typec_modeset_done(&d,-ETIMEDOUT); usb4=false;
 d.fw_compat=DCP_FIRMWARE_H17P; dcp_typec_modeset_done(&d,-ETIMEDOUT);
 assert(recoveries==2 && !d.typec_modeset_failed);
 /* Nor for a display unplugged before its mode set failed. */
 d.fw_compat=DCP_FIRMWARE_V_13_5; d.typec_cable_connected=false;
 dcp_typec_modeset_done(&d,-ETIMEDOUT);
 assert(recoveries==2 && !d.typec_modeset_failed);
 /* The count that drops a pending try goes in before the flag clears. */
 d.typec_cable_connected=true; d.typec_modeset_failed=true;
 d.link_recovery_tries=2; d.modesets_done=0; done_saw_failed=false;
 dcp_typec_modeset_done(&d,0);
 assert(done_saw_failed && !d.typec_modeset_failed && d.modesets_done==1 &&
        !d.link_recovery_tries);
}
'''
with tempfile.TemporaryDirectory() as t:
    p = Path(t) / 'retrain.c'
    p.write_text(pre + body + main)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Werror',
                    '-Wno-unused-variable', '-fsanitize=address,undefined',
                    str(p), '-o', str(p.with_suffix(''))], check=True)
    result = subprocess.run([str(p.with_suffix(''))])
    if result.returncode:
        sys.exit(1)
print('PASS native26 retrain: lock-wait layout restart, fresh READY, completed commit, classic reset/power cycle, unlisted mode on T604x, Type-C failed mode set power cycle, link recovery armed by a failed mode set only')
