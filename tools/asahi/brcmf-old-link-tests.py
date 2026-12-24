#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run brcmfmac's join events when a join starts with an earlier join's link still up in the firmware."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / 'drivers/net/wireless/broadcom/brcm80211/brcmfmac'


def function(source, name):
    match = re.search(
        r'^(?:static\s+)?(?:void|bool|int|s32|u32)\s+' + name + r'\([^;]*?\)\s*\{',
        source, re.M)
    if not match:
        raise ValueError('Missing function ' + name)
    end = source.index('{', match.start()) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end] + '\n'


PREFIX = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;

#define BIT(n) (1UL << (n))
#define ETH_ALEN 6
#define GFP_KERNEL 0
#define brcmf_dbg(...) ((void)0)
#define smp_mb__after_atomic() __sync_synchronize()

/* EVENT_DEFS */
enum { BRCMF_E_SET_SSID = 0, BRCMF_E_DEAUTH = 5, BRCMF_E_DEAUTH_IND = 6,
       BRCMF_E_DISASSOC_IND = 12, BRCMF_E_LINK = 16, BRCMF_E_PSK_SUP = 46 };
/* STATUS_ENUM */
enum { BRCMF_PROFILE_FWSUP_NONE, BRCMF_PROFILE_FWSUP_PSK, BRCMF_PROFILE_FWSUP_SAE };

struct completion { bool done; };
struct ieee80211_channel { int unused; };
struct wiphy { int unused; };
struct net_device { bool carrier; };
struct brcmf_cfg80211_profile { u8 bssid[ETH_ALEN]; int use_fwsup; };
struct brcmf_cfg80211_vif {
	struct brcmf_cfg80211_profile profile;
	unsigned long sme_state;
	struct completion link_down, join_cancel_done;
	bool canceling, ap;
};
struct brcmf_cfg80211_info { struct wiphy *wiphy; int channel; struct completion vif_disabled; };
struct brcmf_pub { struct brcmf_cfg80211_info *config; };
struct brcmf_if {
	struct brcmf_pub *drvr;
	struct brcmf_cfg80211_vif *vif;
	struct net_device *ndev;
	int ifidx;
	bool is_awdl;
};
struct brcmf_event_msg {
	u16 flags;
	u32 event_code, status, reason;
	u8 addr[ETH_ALEN];
};

static struct brcmf_cfg80211_info cfg;
static struct brcmf_pub pub = { &cfg };
static struct net_device nd;
static struct brcmf_cfg80211_vif vif;
static struct brcmf_if ifp = { &pub, &vif, &nd, 0 };

static void deliver_link_down(void);
/* Deliver the old link's link down when the connect path first reads FW_LINK. */
static bool race;

static bool peek_bit(int b, const unsigned long *p) { return (*p >> b) & 1UL; }
static bool test_bit(int b, const unsigned long *p)
{
	if (race && b == BRCMF_VIF_STATUS_FW_LINK) {
		race = false;
		deliver_link_down();
	}
	return peek_bit(b, p);
}
static void set_bit(int b, unsigned long *p) { *p |= BIT(b); }
static void clear_bit(int b, unsigned long *p) { *p &= ~BIT(b); }
static bool test_and_clear_bit(int b, unsigned long *p)
{
	bool was = peek_bit(b, p);

	clear_bit(b, p);
	return was;
}
static void complete(struct completion *c) { c->done = true; }

static unsigned int joined, failed, lost;
static s32 brcmf_bss_connect_done(struct brcmf_cfg80211_info *c, struct net_device *d,
				  const struct brcmf_event_msg *e, bool completed)
{
	(void)c; (void)d; (void)e;
	if (!test_and_clear_bit(BRCMF_VIF_STATUS_CONNECTING, &vif.sme_state))
		return -EALREADY;
	if (completed) {
		joined++;
		set_bit(BRCMF_VIF_STATUS_CONNECTED, &vif.sme_state);
	} else {
		failed++;
	}
	return 0;
}
static bool brcmf_link_down(struct brcmf_cfg80211_vif *v, u16 reason, bool local)
{
	(void)reason; (void)local;
	if (test_and_clear_bit(BRCMF_VIF_STATUS_CONNECTED, &v->sme_state))
		lost++;
	clear_bit(BRCMF_VIF_STATUS_CONNECTING, &v->sme_state);
	return true;
}
static void brcmf_net_setcarrier(struct brcmf_if *i, bool on) { i->ndev->carrier = on; }
static void brcmf_init_prof(struct brcmf_cfg80211_profile *p) { memset(p, 0, sizeof(*p)); }
static struct brcmf_cfg80211_profile *ndev_to_prof(struct net_device *d) { (void)d; return &vif.profile; }
static struct net_device *cfg_to_ndev(struct brcmf_cfg80211_info *c) { (void)c; return &nd; }
static u16 brcmf_map_fw_linkdown_reason(const struct brcmf_event_msg *e) { (void)e; return 0; }
static const char *brcmf_fweh_event_name(u32 code) { (void)code; return ""; }
static bool brcmf_join_canceling(struct brcmf_cfg80211_vif *v) { return v->canceling; }
static bool brcmf_is_apmode(struct brcmf_cfg80211_vif *v) { return v->ap; }
static bool brcmf_is_ibssmode(struct brcmf_cfg80211_vif *v) { (void)v; return false; }
static bool brcmf_fwsup_runs_psk(const struct brcmf_cfg80211_profile *p) { return p->use_fwsup; }
static bool brcmf_fwsup_roam_keyed(struct brcmf_cfg80211_profile *p) { (void)p; return false; }
static void brcmf_fwsup_link_up(struct brcmf_cfg80211_profile *p, const u8 *a) { (void)p; (void)a; }
static void brcmf_proto_delete_peer(struct brcmf_pub *d, int i, u8 *a) { (void)d; (void)i; (void)a; }
static void brcmf_log_reassoc_event(struct brcmf_cfg80211_info *c, struct brcmf_if *i,
				    const struct brcmf_event_msg *e) { (void)c; (void)i; (void)e; }
static s32 brcmf_notify_connect_status_ap(struct brcmf_cfg80211_info *c, struct net_device *d,
					  const struct brcmf_event_msg *e, void *data)
{ (void)c; (void)d; (void)e; (void)data; return 0; }
#define cfg80211_port_authorized(d, a, t, l, g) ((void)(d))
#define brcmf_inform_ibss(c, d, a) ((void)0)
#define ieee80211_get_channel(w, f) ((struct ieee80211_channel *)0)
#define cfg80211_ibss_joined(d, a, c, g) ((void)(c))
"""

MAIN = r"""
static const u8 bss_a[ETH_ALEN] = { 2, 0, 0, 0, 0, 0xa }, bss_b[ETH_ALEN] = { 2, 0, 0, 0, 0, 0xb };
static const u8 none[ETH_ALEN];

static void event(u32 code, u32 status, u32 reason, u16 flags, const u8 *addr)
{
	struct brcmf_event_msg e = { .event_code = code, .status = status,
				     .reason = reason, .flags = flags };

	memcpy(e.addr, addr, ETH_ALEN);
	assert(brcmf_notify_connect_status(&ifp, &e, NULL) == 0);
}
/* The firmware names no BSS in this link down. */
static void deliver_link_down(void) { event(BRCMF_E_LINK, 0, 2, 0, none); }
static void associated(const u8 *a)
{
	event(BRCMF_E_LINK, 0, 0, BRCMF_EVENT_MSG_LINK, a);
	event(BRCMF_E_SET_SSID, 0, 0, 0, a);
}
static void keyed(void) { event(BRCMF_E_PSK_SUP, BRCMF_E_STATUS_FWSUP_COMPLETED, 0, 0, none); }
/* What brcmf_cfg80211_connect() does to the join state. */
static void connect_to(const u8 *a)
{
	memcpy(vif.profile.bssid, a, ETH_ALEN);
	vif.profile.use_fwsup = BRCMF_PROFILE_FWSUP_PSK;
	brcmf_mark_old_link(&vif);
	set_bit(BRCMF_VIF_STATUS_CONNECTING, &vif.sme_state);
}
/* A join whose handshake the AP times out, as BCM4388 reports it. */
static void handshake_fails(const u8 *a)
{
	connect_to(a);
	associated(a);
	event(BRCMF_E_PSK_SUP, 4, 14, 0, none);
	event(BRCMF_E_DEAUTH_IND, 0, 15, 0, a);
}
static void reset_state(void)
{
	memset(&vif, 0, sizeof(vif));
	joined = failed = lost = 0;
	nd.carrier = race = false;
}

int main(void)
{
	unsigned int cases = 0;

	/* 1. The old link goes down under the next join, which then succeeds. */
	reset_state();
	handshake_fails(bss_a);
	assert(failed == 1);
	connect_to(bss_b);
	deliver_link_down();
	assert(failed == 1 && peek_bit(BRCMF_VIF_STATUS_CONNECTING, &vif.sme_state));
	associated(bss_b);
	keyed();
	assert(joined == 1 && failed == 1 && nd.carrier);
	cases++;

	/* 2. Only one link down is owed: the next one fails the join. */
	reset_state();
	handshake_fails(bss_a);
	connect_to(bss_b);
	deliver_link_down();
	deliver_link_down();
	assert(failed == 2);
	cases++;

	/* 3. The old link's late deauth and handshake failure are not the new join's either. */
	reset_state();
	connect_to(bss_a);
	associated(bss_a);
	event(BRCMF_E_DEAUTH_IND, 0, 15, 0, bss_a);
	assert(failed == 1);
	connect_to(bss_b);
	event(BRCMF_E_PSK_SUP, 4, 14, 0, none);
	event(BRCMF_E_DEAUTH_IND, 0, 15, 0, bss_a);
	assert(failed == 1);
	cases++;

	/* 4. The new link came up without a link down for the old one: its failures count. */
	reset_state();
	handshake_fails(bss_a);
	handshake_fails(bss_b);
	assert(failed == 2);
	cases++;

	/* 5. The link went down before the join: a failure of the join counts. */
	reset_state();
	handshake_fails(bss_a);
	deliver_link_down();
	connect_to(bss_b);
	deliver_link_down();
	assert(failed == 2);
	cases++;

	/* 6. It goes down while the join is being started: no mark is left behind. */
	reset_state();
	handshake_fails(bss_a);
	race = true;
	connect_to(bss_b);
	assert(!race && failed == 1);
	deliver_link_down();
	assert(failed == 2);
	cases++;

	/* 7. A join refused by the AP is reported while the old link is still up. */
	reset_state();
	handshake_fails(bss_a);
	connect_to(bss_b);
	event(BRCMF_E_SET_SSID, 1, 0, 0, bss_b);
	assert(failed == 2);
	cases++;

	/* 8. A lost link is reported, also while a reassociation replaces it. */
	for (int reassoc = 0; reassoc < 2; reassoc++) {
		reset_state();
		connect_to(bss_a);
		associated(bss_a);
		keyed();
		assert(joined == 1);
		if (reassoc)
			connect_to(bss_a);
		event(BRCMF_E_DEAUTH_IND, 0, 2, 0, bss_a);
		assert(lost == 1 && !nd.carrier);
		cases++;
	}

	/* 9. A link down that ends a cancelled join is not owed to the next one. */
	reset_state();
	connect_to(bss_a);
	associated(bss_a);
	vif.canceling = true;
	deliver_link_down();
	assert(vif.join_cancel_done.done);
	vif.canceling = false;
	connect_to(bss_b);
	deliver_link_down();
	assert(failed == 1);
	cases++;

	printf("%u old link controls passed\n", cases);
	return 0;
}
"""

MUTATIONS = {
    # The old link's events reach the join, as they did before the link was tracked.
    'keep-old-link': ('if (old_link) {', 'if (false) {'),
    'no-mark': ('set_bit(BRCMF_VIF_STATUS_OLD_LINK, &vif->sme_state);', ';'),
    # The mark outlives the link down it was for.
    'sticky-mark': ('return test_and_clear_bit(BRCMF_VIF_STATUS_OLD_LINK,',
                    'return test_bit(BRCMF_VIF_STATUS_OLD_LINK,'),
    'mark-connected': ('if (test_bit(BRCMF_VIF_STATUS_CONNECTED, &vif->sme_state)) {', 'if (false) {'),
    'mark-unchecked': ('if (!test_bit(BRCMF_VIF_STATUS_FW_LINK, &vif->sme_state))', 'if (false)'),
    'untracked-cancel': ('if (!brcmf_is_apmode(ifp->vif))\n\t\told_link',
                         'if (!brcmf_join_canceling(ifp->vif))\n\t\told_link'),
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = parser.parse_args()

    source = (DRIVER / 'cfg80211.c').read_text()
    fweh = (DRIVER / 'fweh.h').read_text()
    status = re.search(r'enum brcmf_vif_status\s*\{[^}]+\};', (DRIVER / 'cfg80211.h').read_text()).group(0)
    defs = '\n'.join(re.findall(
        r'^#define BRCMF_E(?:VENT_MSG_LINK|_STATUS_\w+)\s+\w+$', fweh, re.M))
    body = ''.join(function(source, fn) for fn in
                   ('brcmf_mark_old_link', 'brcmf_is_old_link_event', 'brcmf_is_linkup',
                    'brcmf_is_linkdown', 'brcmf_is_nonetwork', 'brcmf_notify_connect_status'))
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        if old not in body:
            raise SystemExit('mutation %s did not apply' % args.mutation)
        body = body.replace(old, new, 1)
    connect = function(source, 'brcmf_cfg80211_connect')
    if not (0 <= connect.find('brcmf_mark_old_link(ifp->vif);')
            < connect.find('set_bit(BRCMF_VIF_STATUS_CONNECTING')):
        raise SystemExit('brcmf_cfg80211_connect() does not mark the old link before the join')
    code = PREFIX.replace('/* EVENT_DEFS */', defs).replace('/* STATUS_ENUM */', status) + body + MAIN

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        src = out / 'controls.c'
        src.write_text(code)
        exe = out / 'controls'
        subprocess.run(['clang', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', str(src), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        receipt = {'exit': res.returncode, 'stdout': res.stdout, 'stderr': res.stderr,
                   'limits': 'Event order replayed from a BCM4388 trace into the driver\'s own '
                             'handlers; no firmware, cfg80211 or real concurrency.'}
        (out / 'results.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print(json.dumps(receipt))
        return res.returncode

    if args.out:
        raise SystemExit(run(args.out))
    with tempfile.TemporaryDirectory(prefix='brcmf-old-link-') as tmp:
        raise SystemExit(run(Path(tmp)))


if __name__ == '__main__':
    main()
