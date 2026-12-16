#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the brcmfmac join watchdog and the roam guard against a roam that lands while a join is given up."""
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
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;

#define BIT(n) (1UL << (n))
#define ETH_ALEN 6
#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define brcmf_dbg(...) ((void)0)
#define wiphy_err(w, ...) ((void)(w))
#define BRCMF_WEDGE_JOIN_ANSWER_MS 10000
#define BRCMF_E_SET_SSID 0
#define BRCMF_E_STATUS_TIMEOUT 2
#define BRCMF_C_DISASSOC 52
#define WLAN_REASON_UNSPECIFIED 1

enum brcmf_bus_state { BRCMF_BUS_DOWN, BRCMF_BUS_UP };
enum nl80211_iftype {
	NL80211_IFTYPE_STATION = 2,
	NL80211_IFTYPE_P2P_CLIENT = 8,
};
enum {
	BRCMF_VIF_STATUS_CONNECTING = 1,
	BRCMF_VIF_STATUS_CONNECTED = 2,
};

static unsigned long jiffies = 1000;

struct net_device { bool carrier; };
struct wiphy { int unused; };
struct wiphy_work { int unused; };
struct wiphy_delayed_work { struct wiphy_work work; };
struct wireless_dev { int iftype; bool connected; };
struct brcmf_cfg80211_profile { u8 bssid[ETH_ALEN]; };
struct brcmf_cfg80211_vif {
	struct wireless_dev wdev;
	struct brcmf_cfg80211_profile profile;
	unsigned long sme_state;
};
struct brcmf_bus { enum brcmf_bus_state state; };
struct brcmf_if {
	struct net_device *ndev;
	struct brcmf_cfg80211_vif *vif;
};
struct brcmf_pub {
	struct brcmf_bus *bus_if;
	struct brcmf_if *iflist[2];
};
struct brcmf_join_wedge { bool join_pending; };
struct brcmf_cfg80211_info {
	struct brcmf_pub *pub;
	struct wiphy *wiphy;
	struct brcmf_join_wedge wedge;
	int wedge_lock;
	bool join_giving_up;
	struct wiphy_delayed_work join_watchdog;
};
struct brcmf_event_msg {
	u32 event_code;
	u32 status;
	u8 addr[ETH_ALEN];
};

static struct brcmf_bus bus;
static struct brcmf_pub pub;
static struct brcmf_cfg80211_info cfg;
static struct wiphy wiphy;
static struct net_device ndev[2];
static struct brcmf_if ifp[2];
static struct brcmf_cfg80211_vif vif[2];

static int lock_depth;
static void spin_lock_bh(int *l) { assert(!*l); *l = 1; lock_depth++; }
static void spin_unlock_bh(int *l) { assert(*l); *l = 0; lock_depth--; }

static inline bool test_bit(int bit, const unsigned long *p) { return (*p >> bit) & 1UL; }
static inline bool test_and_clear_bit(int bit, unsigned long *p)
{
	bool was = test_bit(bit, p);
	*p &= ~BIT(bit);
	return was;
}
static inline void set_bit(int bit, unsigned long *p) { *p |= BIT(bit); }
static inline void clear_bit(int bit, unsigned long *p) { *p &= ~BIT(bit); }

static struct brcmf_if *brcmf_get_ifp(struct brcmf_pub *d, int i) { return d->iflist[i]; }
static bool brcmf_join_canceling(struct brcmf_cfg80211_vif *v) { (void)v; return false; }
static bool brcmf_wedge_timed_vif(struct brcmf_cfg80211_info *c, struct brcmf_cfg80211_vif *v)
{
	(void)c;
	return v == &vif[0];
}
static bool brcmf_wedge_join_unanswered(const struct brcmf_join_wedge *w, unsigned long now,
					unsigned long *left)
{
	(void)now;
	*left = 0;
	return w->join_pending;
}
static bool brcmf_wedge_join_not_taken(struct brcmf_cfg80211_info *c, struct brcmf_cfg80211_vif *v)
{
	bool pending;

	if (!brcmf_wedge_timed_vif(c, v))
		return false;
	pending = c->wedge.join_pending;
	c->wedge.join_pending = false;
	return pending;
}
static unsigned int requeues;
static void wiphy_delayed_work_queue(struct wiphy *w, struct wiphy_delayed_work *d, unsigned long t)
{
	(void)w; (void)d; (void)t;
	requeues++;
}

/*
 * The event thread's roam, split where it can be preempted: the
 * BRCMF_VIF_STATUS_CONNECTED test in brcmf_notify_roaming_status(), then
 * brcmf_bss_roaming_done(), which reports the roam and sets CONNECTED unless
 * brcmf_roam_given_up() says otherwise.
 */
enum hook { H_NONE, H_REPORTED, H_LINK_PRE, H_LINK_POST, H_AFTER };
static enum hook roam_notify_at, roam_done_at;
static struct brcmf_cfg80211_vif *roam_vif;
static bool roam_seen_connected;
static unsigned int roamed, roam_ignored, roam_not_connected, roamed_unconnected;
static bool brcmf_roam_given_up(struct brcmf_cfg80211_info *cfg, struct brcmf_cfg80211_vif *vif);

static void roam_done(void)
{
	if (brcmf_roam_given_up(&cfg, roam_vif)) {
		roam_ignored++;
		return;
	}
	roamed++;
	if (!roam_vif->wdev.connected)
		roamed_unconnected++;	/* WARN_ON(!wdev->connected) */
	set_bit(BRCMF_VIF_STATUS_CONNECTED, &roam_vif->sme_state);
}

static void hook(enum hook at)
{
	if (roam_notify_at == at) {
		roam_seen_connected = test_bit(BRCMF_VIF_STATUS_CONNECTED, &roam_vif->sme_state);
		if (!roam_seen_connected)
			roam_not_connected++;
	}
	if (roam_done_at == at && roam_seen_connected)
		roam_done();
}

static bool lose_claim;
static unsigned int join_failed, disconnected, disassocs;
static s32 brcmf_bss_connect_done(struct brcmf_cfg80211_info *c, struct net_device *d,
				  const struct brcmf_event_msg *e, bool completed)
{
	struct brcmf_cfg80211_vif *v = &vif[0];

	(void)d; (void)e;
	assert(!completed);
	if (lose_claim) {
		/* The firmware's answer took the join on the event thread. */
		clear_bit(BRCMF_VIF_STATUS_CONNECTING, &v->sme_state);
		c->wedge.join_pending = false;
	}
	if (!test_and_clear_bit(BRCMF_VIF_STATUS_CONNECTING, &v->sme_state))
		return -EALREADY;
	/* brcmf_wedge_join_result(): the join is over for cfg->wedge. */
	spin_lock_bh(&c->wedge_lock);
	c->wedge.join_pending = false;
	spin_unlock_bh(&c->wedge_lock);
	join_failed++;
	hook(H_REPORTED);
	return 0;
}
static bool brcmf_link_down(struct brcmf_cfg80211_vif *v, u16 reason, bool local)
{
	(void)reason; (void)local;
	hook(H_LINK_PRE);
	if (test_and_clear_bit(BRCMF_VIF_STATUS_CONNECTED, &v->sme_state)) {
		disassocs++;
		disconnected++;
		v->wdev.connected = false;
	}
	hook(H_LINK_POST);
	clear_bit(BRCMF_VIF_STATUS_CONNECTING, &v->sme_state);
	brcmf_wedge_join_not_taken(&cfg, v);
	return true;
}
static s32 brcmf_fil_cmd_data_set(struct brcmf_if *i, u32 cmd, void *data, u32 len)
{
	(void)i; (void)data; (void)len;
	assert(cmd == BRCMF_C_DISASSOC);
	disassocs++;
	return 0;
}
static void brcmf_init_prof(struct brcmf_cfg80211_profile *p) { memset(p, 0, sizeof(*p)); }
static void brcmf_net_setcarrier(struct brcmf_if *i, bool on) { i->ndev->carrier = on; }
"""

MAIN = r"""
static void reset_state(void)
{
	memset(&bus, 0, sizeof(bus));
	memset(&pub, 0, sizeof(pub));
	memset(&cfg, 0, sizeof(cfg));
	memset(ndev, 0, sizeof(ndev));
	memset(ifp, 0, sizeof(ifp));
	memset(vif, 0, sizeof(vif));
	bus.state = BRCMF_BUS_UP;
	pub.bus_if = &bus;
	cfg.pub = &pub;
	cfg.wiphy = &wiphy;
	for (int i = 0; i < 2; i++) {
		ifp[i].ndev = &ndev[i];
		ifp[i].vif = &vif[i];
		ndev[i].carrier = true;
		vif[i].wdev.iftype = i ? NL80211_IFTYPE_P2P_CLIENT : NL80211_IFTYPE_STATION;
		vif[i].wdev.connected = true;
		vif[i].sme_state = BIT(BRCMF_VIF_STATUS_CONNECTED);
		pub.iflist[i] = &ifp[i];
	}
	roam_notify_at = roam_done_at = H_NONE;
	roam_vif = &vif[0];
	roam_seen_connected = false;
	roamed = roam_ignored = roam_not_connected = roamed_unconnected = 0;
	lose_claim = false;
	join_failed = disconnected = disassocs = requeues = 0;
	lock_depth = 0;
}

/* A reassociation the firmware took and never answered: CONNECTED and CONNECTING. */
static void unanswered_reassoc(void)
{
	set_bit(BRCMF_VIF_STATUS_CONNECTING, &vif[0].sme_state);
	cfg.wedge.join_pending = true;
}

static void give_up(void)
{
	brcmf_join_watchdog_worker(&wiphy, &cfg.join_watchdog.work);
	hook(H_AFTER);
	assert(!lock_depth && !cfg.join_giving_up);
}

int main(void)
{
	unsigned int cases = 0;

	/* 1. A roam inside the failure report, after the join ended for cfg->wedge. */
	reset_state();
	unanswered_reassoc();
	roam_notify_at = roam_done_at = H_REPORTED;
	give_up();
	assert(join_failed == 1 && disconnected == 1);
	assert(roam_ignored == 1 && roamed == 0 && roamed_unconnected == 0);
	assert(!test_bit(BRCMF_VIF_STATUS_CONNECTED, &vif[0].sme_state));
	cases++;

	/* 2. Seen CONNECTED just before brcmf_link_down(), handled just after it cleared it. */
	reset_state();
	unanswered_reassoc();
	roam_notify_at = H_LINK_PRE;
	roam_done_at = H_LINK_POST;
	give_up();
	assert(roam_ignored == 1 && roamed == 0 && roamed_unconnected == 0);
	assert(!test_bit(BRCMF_VIF_STATUS_CONNECTED, &vif[0].sme_state));
	cases++;

	/* 3. Same, but handled once the watchdog is done: CONNECTED is what stops it. */
	reset_state();
	unanswered_reassoc();
	roam_notify_at = H_LINK_PRE;
	roam_done_at = H_AFTER;
	give_up();
	assert(roam_ignored == 1 && roamed == 0 && roamed_unconnected == 0);
	assert(!test_bit(BRCMF_VIF_STATUS_CONNECTED, &vif[0].sme_state));
	cases++;

	/* 4. A roam the firmware made on its own, nothing pending, is reported. */
	reset_state();
	roam_notify_at = roam_done_at = H_AFTER;
	hook(H_AFTER);
	assert(roamed == 1 && roam_ignored == 0);
	cases++;

	/* 5. The event thread claimed the join first: the watchdog backs off and leaves no flag. */
	reset_state();
	unanswered_reassoc();
	lose_claim = true;
	give_up();
	assert(join_failed == 0 && disconnected == 0 && disassocs == 0);
	roam_notify_at = roam_done_at = H_AFTER;
	hook(H_AFTER);
	assert(roamed == 1 && roam_ignored == 0);
	cases++;

	/* 6. A roam on another interface while the primary's join is given up is reported. */
	reset_state();
	unanswered_reassoc();
	roam_vif = &vif[1];
	roam_notify_at = roam_done_at = H_REPORTED;
	give_up();
	assert(roamed == 1 && roam_ignored == 0 && roamed_unconnected == 0);
	cases++;

	/* 7. A roam that answers a pending reassociation claims it from the watchdog. */
	reset_state();
	unanswered_reassoc();
	roam_notify_at = roam_done_at = H_AFTER;
	hook(H_AFTER);
	assert(roamed == 1 && roam_ignored == 0);
	assert(!cfg.wedge.join_pending &&
	       !test_bit(BRCMF_VIF_STATUS_CONNECTING, &vif[0].sme_state));
	give_up();
	assert(join_failed == 0 && disconnected == 0);
	cases++;

	/* 8. A roam for a pending join somebody else already claimed is ignored. */
	reset_state();
	cfg.wedge.join_pending = true;
	roam_notify_at = roam_done_at = H_AFTER;
	hook(H_AFTER);
	assert(roam_ignored == 1 && roamed == 0);
	cases++;

	printf("%u join watchdog roam controls passed\n", cases);
	return 0;
}
"""

MUTATIONS = {
    # The watchdog never says it is giving the join up.
    'no-giving-up': ('cfg->join_giving_up = true;', 'cfg->join_giving_up = false;'),
    # A roam on a link that is already down is reported.
    'no-connected-check': (re.compile(r'\|\|\s*!test_bit\(BRCMF_VIF_STATUS_CONNECTED, &vif->sme_state\);'), ';'),
    # Giving the primary's join up also swallows other interfaces' roams.
    'giving-up-any-vif': ('cfg->join_giving_up && brcmf_wedge_timed_vif(cfg, vif)',
                          'cfg->join_giving_up'),
    # The watchdog that lost the claim leaves the flag set.
    'leak-giving-up': ('goto out;', 'return;'),
    # brcmf_cfg80211_detach() stops the watchdog before wiphy_unregister() again.
    'stop-before-unregister': None,
}


def detach_order(source):
    """None when brcmf_cfg80211_detach() stops the watchdog between
    wiphy_unregister() and brcmf_free_wiphy(), else a failure naming the line."""
    detach = function(source, 'brcmf_cfg80211_detach')
    start = source.index(detach)
    stop = detach.find('brcmf_cfg80211_join_watchdog_stop(cfg);')
    unregister = detach.find('wiphy_unregister(cfg->wiphy);')
    free = detach.find('brcmf_free_wiphy(cfg->wiphy);')
    if 0 <= unregister < stop < free:
        return None
    line = source.count('\n', 0, start + max(stop, 0)) + 1
    return ('FAIL line %d of cfg80211.c: brcmf_cfg80211_detach() does not stop the join '
            'watchdog between wiphy_unregister() and brcmf_free_wiphy()\n' % line)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = parser.parse_args()

    source = (DRIVER / 'cfg80211.c').read_text()
    if args.mutation == 'stop-before-unregister':
        source = source.replace(
            '\tbrcmf_pno_detach(cfg);\n\tbrcmf_btcoex_detach(cfg);\n\twiphy_unregister(cfg->wiphy);',
            '\tbrcmf_cfg80211_join_watchdog_stop(cfg);\n\tbrcmf_pno_detach(cfg);\n'
            '\tbrcmf_btcoex_detach(cfg);\n\twiphy_unregister(cfg->wiphy);', 1)
        detach = function(source, 'brcmf_cfg80211_detach')
        # Keep only the first stop, before the unregister.
        last = detach.rfind('\tbrcmf_cfg80211_join_watchdog_stop(cfg);\n')
        source = source.replace(detach, detach[:last] + detach[last:].replace(
            '\tbrcmf_cfg80211_join_watchdog_stop(cfg);\n', '', 1), 1)
    body = ''.join(function(source, fn) for fn in
                   ('brcmf_roam_given_up', 'brcmf_join_watchdog_worker'))
    mutation = MUTATIONS.get(args.mutation) if args.mutation else None
    if mutation:
        old, new = mutation
        mutated = old.sub(new, body, 1) if isinstance(old, re.Pattern) else body.replace(old, new, 1)
        if mutated == body:
            raise SystemExit('mutation %s did not apply' % args.mutation)
        body = mutated

    code = PREFIX + body + MAIN

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        src = out / 'controls.c'
        src.write_text(code)
        exe = out / 'controls'
        subprocess.run(['clang', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', str(src), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        rc = res.returncode
        stderr = res.stderr
        order = detach_order(source)
        if order:
            rc = rc or 1
            stderr += order
        receipt = {'exit': rc, 'stdout': res.stdout, 'stderr': stderr,
                   'limits': 'Interleavings placed by hand at the points the event thread can '
                             'run; no real concurrency, firmware or cfg80211.'}
        (out / 'results.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print(json.dumps(receipt))
        return rc

    if args.out:
        raise SystemExit(run(args.out))
    with tempfile.TemporaryDirectory(prefix='brcmf-join-watchdog-roam-') as tmp:
        raise SystemExit(run(Path(tmp)))


if __name__ == '__main__':
    main()
