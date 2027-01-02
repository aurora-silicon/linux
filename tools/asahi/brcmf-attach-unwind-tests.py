#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Fail each step of brcmf_cfg80211_attach() and check what it undoes."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / 'drivers/net/wireless/broadcom/brcm80211/brcmfmac'


def attach_function(source):
    match = re.search(r'^struct brcmf_cfg80211_info \*brcmf_cfg80211_attach\([^;]*?\)\s*\{.*?^\}\n',
                      source, re.M | re.S)
    if not match:
        raise ValueError('Missing function brcmf_cfg80211_attach')
    return match.group(0)


PREFIX = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;

#define CONFIG_PM 1
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define kzalloc_obj(o) calloc(1, sizeof(o))
#define kfree free
#define bphy_err(d, ...) ((void)(d))
#define brcmf_dbg(...) ((void)0)
#define wiphy_delayed_work_init(w, f) ((void)(w))
#define wiphy_work_init(w, f) ((void)(w))
#define INIT_DEFERRABLE_WORK(w, f) ((void)(w))
#define mutex_init(l) ((void)(l))
#define spin_lock_init(l) ((void)(l))
#define INIT_LIST_HEAD(l) ((void)(l))
#define init_vif_event(e) ((void)(e))
#define SET_NETDEV_DEV(n, d) ((void)(d))
#define wiphy_dev(w) (w)
#define netdev_priv(n) ((n)->priv)
#define wiphy_apply_custom_regulatory(w, r) ((void)(w))
#define brcmu_d11_attach(d) ((void)(d))
#define brcmf_fweh_register(d, e, h) ((void)(d))

enum { NL80211_IFTYPE_STATION = 2 };
enum { NL80211_BAND_2GHZ, NL80211_BAND_5GHZ, NL80211_BAND_6GHZ, NUM_NL80211_BANDS };
enum {
	BRCMF_FEAT_WOWL_GTK, BRCMF_FEAT_DUMP_OBSS, BRCMF_FEAT_TDLS, BRCMF_FEAT_SCAN_RANDOM_MAC,
};
#define BRCMF_C_GET_VERSION 1
#define BRCMF_OBSS_COEX_AUTO (-1)
#define REGULATORY_CUSTOM_REG 1
#define IEEE80211_HT_CAP_SUP_WIDTH_20_40 2
#define WIPHY_FLAG_SUPPORTS_TDLS 1
#define WIPHY_WOWLAN_NET_DETECT 1
#define NL80211_FEATURE_SCHED_SCAN_RANDOM_MAC_ADDR 1
#define NL80211_FEATURE_ND_RANDOM_MAC_ADDR 2

struct wiphy_wowlan_support { u32 flags; };
struct ieee80211_supported_band { struct { u16 cap; } ht_cap; };
struct wiphy {
	void *reg_notifier;
	u32 regulatory_flags, flags, features;
	struct ieee80211_supported_band *bands[NUM_NL80211_BANDS];
	const struct wiphy_wowlan_support *wowlan;
};
struct net_device { void *priv; void *ieee80211_ptr; };
struct cfg80211_ops { void *set_rekey_data, *dump_survey; };
struct wireless_dev { struct net_device *netdev; };
struct brcmf_cfg80211_vif { struct brcmf_if *ifp; struct wireless_dev wdev; };
struct brcmf_if { struct net_device *ndev; struct brcmf_cfg80211_vif *vif; };
struct brcmf_pub { struct wiphy *wiphy; struct brcmf_cfg80211_info *config; };
struct brcmf_cfg80211_info {
	struct wiphy *wiphy;
	struct brcmf_pub *pub;
	int vif_event, awdl_timeout, awdl_cleanup, vif_list, p2p;
	struct { int work, lock, kick_lock; } ps_nap;
	bool force_band_setup;
	struct { u8 io_type; } d11inf;
};

enum step {
	S_NONE, S_VIF, S_PRIV, S_VERSION, S_WIPHY, S_BANDS, S_REGISTER, S_EVENTS, S_P2P,
	S_BTCOEX, S_PNO, S_EVENTS_AGAIN,
};

static enum step fail;
static bool registered;
static unsigned int activations;
static char undone[128];

static struct wiphy wiphy;
static struct brcmf_if ifp;
static struct net_device ndev;
static struct brcmf_pub pub;

static int step(enum step s) { return s == fail ? -EIO : 0; }
static void undo(const char *what)
{
	strcat(undone, what);
	strcat(undone, " ");
}

static struct brcmf_if *brcmf_get_ifp(struct brcmf_pub *d, int i) { (void)d; (void)i; return &ifp; }
static struct brcmf_cfg80211_vif *brcmf_alloc_vif(struct brcmf_cfg80211_info *c, int type)
{
	(void)c; (void)type;
	return step(S_VIF) ? ERR_PTR(-ENOMEM) : calloc(1, sizeof(struct brcmf_cfg80211_vif));
}
static s32 wl_init_priv(struct brcmf_cfg80211_info *c) { (void)c; return step(S_PRIV); }
static s32 brcmf_fil_cmd_int_get(struct brcmf_if *i, u32 cmd, s32 *v)
{
	(void)i; (void)cmd;
	*v = 2;
	return step(S_VERSION);
}
static int brcmf_setup_wiphy(struct wiphy *w, struct brcmf_if *i)
{
	(void)w; (void)i;
	return step(S_WIPHY);
}
static int brcmf_setup_wiphybands(struct brcmf_cfg80211_info *c) { (void)c; return step(S_BANDS); }
static int wiphy_register(struct wiphy *w)
{
	(void)w;
	registered = !step(S_REGISTER);
	return step(S_REGISTER);
}
static int brcmf_fweh_activate_events(struct brcmf_if *i)
{
	(void)i;
	return step(activations++ ? S_EVENTS_AGAIN : S_EVENTS);
}
static s32 brcmf_p2p_attach(struct brcmf_cfg80211_info *c, bool f) { (void)c; (void)f; return step(S_P2P); }
static int brcmf_btcoex_attach(struct brcmf_cfg80211_info *c) { (void)c; return step(S_BTCOEX); }
static int brcmf_pno_attach(struct brcmf_cfg80211_info *c) { (void)c; return step(S_PNO); }
static s32 brcmf_enable_bw40_2g(struct brcmf_cfg80211_info *c) { (void)c; return 0; }
static s32 brcmf_fil_iovar_int_set(struct brcmf_if *i, const char *n, u32 v)
{
	(void)i; (void)n; (void)v;
	return 0;
}
static bool brcmf_feat_is_enabled(struct brcmf_if *i, int f) { (void)i; (void)f; return true; }

static void wiphy_unregister(struct wiphy *w)
{
	(void)w;
	/* The real one deletes devices that only wiphy_register() adds. */
	assert(registered && "wiphy_unregister() without wiphy_register()");
	registered = false;
	undo("unregister");
}
static void brcmf_pno_detach(struct brcmf_cfg80211_info *c) { (void)c; undo("pno"); }
static void brcmf_btcoex_detach(struct brcmf_cfg80211_info *c) { (void)c; undo("btcoex"); }
static void brcmf_p2p_detach(int *p) { (void)p; undo("p2p"); }
static void wl_deinit_priv(struct brcmf_cfg80211_info *c) { (void)c; undo("priv"); }
static void brcmf_free_vif(struct brcmf_cfg80211_vif *v) { free(v); undo("vif"); }
static void brcmf_free_wiphy(struct wiphy *w) { (void)w; undo("wiphy"); }

static int brcmf_cfg80211_reg_notifier, brcmf_cfg80211_set_rekey_data, brcmf_cfg80211_dump_survey;
#define brcmf_cfg80211_reg_notifier ((void *)&brcmf_cfg80211_reg_notifier)
#define brcmf_cfg80211_set_rekey_data ((void *)&brcmf_cfg80211_set_rekey_data)
#define brcmf_cfg80211_dump_survey ((void *)&brcmf_cfg80211_dump_survey)
"""

MAIN = r"""
static const struct {
	enum step fail;
	const char *undone;
} cases[] = {
	{ S_NONE, "" },
	{ S_VIF, "wiphy " },
	{ S_PRIV, "vif wiphy " },
	{ S_VERSION, "priv vif wiphy " },
	{ S_WIPHY, "priv vif wiphy " },
	{ S_BANDS, "priv vif wiphy " },
	{ S_REGISTER, "priv vif wiphy " },
	{ S_EVENTS, "unregister priv vif wiphy " },
	{ S_P2P, "unregister priv vif wiphy " },
	{ S_BTCOEX, "p2p unregister priv vif wiphy " },
	{ S_PNO, "btcoex p2p unregister priv vif wiphy " },
	{ S_EVENTS_AGAIN, "pno btcoex p2p unregister priv vif wiphy " },
};

int main(void)
{
	static struct ieee80211_supported_band band;
	static const struct wiphy_wowlan_support wowlan = { WIPHY_WOWLAN_NET_DETECT };
	unsigned int i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct brcmf_cfg80211_info *cfg;
		struct cfg80211_ops ops = {};

		fail = cases[i].fail;
		registered = false;
		activations = 0;
		undone[0] = '\0';
		memset(&wiphy, 0, sizeof(wiphy));
		wiphy.bands[NL80211_BAND_2GHZ] = &band;
		wiphy.wowlan = &wowlan;
		ndev = (struct net_device){ .priv = &ifp };
		ifp = (struct brcmf_if){ .ndev = &ndev };
		pub = (struct brcmf_pub){ .wiphy = &wiphy };

		cfg = brcmf_cfg80211_attach(&pub, &ops, false);
		if (strcmp(undone, cases[i].undone))
			fprintf(stderr, "step %d undid '%s', not '%s'\n", fail, undone, cases[i].undone);
		assert(!strcmp(undone, cases[i].undone));
		if (fail == S_NONE) {
			assert(cfg && registered && ifp.vif);
			free(ifp.vif);
			free(cfg);
		} else {
			assert(!cfg && !registered && !ifp.vif);
		}
	}

	printf("%u attach unwind controls passed\n", i);
	return 0;
}
"""

MUTATIONS = {
    # A failed band setup unregisters a wiphy that is not registered yet.
    'bands-unregister': (r'(Setting wiphy bands failed[^}]*goto )priv_out;', r'\1wiphy_unreg_out;'),
    # A failure after registration leaves the wiphy registered.
    'events-keep-wiphy': (r'(FWEH activation failed[^}]*goto )wiphy_unreg_out;', r'\1priv_out;'),
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = parser.parse_args()

    body = attach_function((DRIVER / 'cfg80211.c').read_text())
    if args.mutation:
        body, applied = re.subn(*MUTATIONS[args.mutation], body, count=1)
        if not applied:
            raise SystemExit('mutation %s did not apply' % args.mutation)

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        src = out / 'controls.c'
        src.write_text(PREFIX + body + MAIN)
        exe = out / 'controls'
        subprocess.run(['clang', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', str(src), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        receipt = {'exit': res.returncode, 'stdout': res.stdout, 'stderr': res.stderr,
                   'limits': 'Only the order of calls in brcmf_cfg80211_attach(); no real '
                             'firmware or cfg80211.'}
        (out / 'results.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print(json.dumps(receipt))
        return res.returncode

    if args.out:
        raise SystemExit(run(args.out))
    with tempfile.TemporaryDirectory(prefix='brcmf-attach-unwind-') as tmp:
        raise SystemExit(run(Path(tmp)))


if __name__ == '__main__':
    main()
