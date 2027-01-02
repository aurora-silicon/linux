#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the production WoWLAN sleep setup and check which firmware events it leaves on for the sleep."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / 'drivers/net/wireless/broadcom/brcm80211/brcmfmac'


def function(source, name):
    match = re.search(r'^static (?:int|bool) ' + name + r'\([^;]*?\)\s*\{', source, re.M)
    if not match:
        raise ValueError('Missing function ' + name)
    end = source.index('{', match.start()) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end] + '\n'


def block(source, pattern):
    match = re.search(pattern, source, re.S | re.M)
    if not match:
        raise ValueError('Missing ' + pattern)
    return match[0] + '\n'


PREFIX = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8; typedef uint32_t u32; typedef uint32_t __be32;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define GFP_KERNEL 0
#define kzalloc(n, f) calloc(1, (n))
#define kfree free
#define setbit(a, i) (((u8 *)(a))[(i) / 8] |= 1 << ((i) % 8))
#define test_bit(n, p) ((*(p) >> (n)) & 1)
#define bphy_err(d, ...) ((void)(d))
#define ETH_ALEN 6
struct list_head { struct list_head *next; };
#define list_for_each_entry(pos, head, member) \
	for (struct list_head *at = (head)->next; \
	     at != (head) && (pos = (void *)((char *)at - offsetof(__typeof__(*pos), member)), 1); at = at->next)
static bool is_zero_ether_addr(const u8 *a) { return !memcmp(a, (u8[ETH_ALEN]){ 0 }, ETH_ALEN); }
static bool ether_addr_equal(const u8 *a, const u8 *b) { return !memcmp(a, b, ETH_ALEN); }
enum { BRCMF_VIF_STATUS_CONNECTING, BRCMF_VIF_STATUS_CONNECTED };
enum { BRCMF_C_GET_PM, BRCMF_C_SET_PM };
enum { PM_FAST = 2 };
enum brcmf_feat_id { BRCMF_FEAT_EVENT_MSGS_EXT };
'''

STUBS = r'''
#define MASK_LEN 24
struct wiphy { int dummy; };
struct cfg80211_wowlan { bool magic_pkt; };
struct brcmf_bus { int dummy; };
struct brcmf_fweh_info { size_t event_mask_len; };
struct brcmf_pub { struct brcmf_fweh_info *fweh; struct brcmf_bus *bus_if; };
struct brcmf_cfg80211_profile { u8 bssid[ETH_ALEN], link_bssid[ETH_ALEN]; bool link_keyed, roam_unkeyed; };
struct brcmf_cfg80211_vif { struct brcmf_cfg80211_profile profile; unsigned long sme_state; struct list_head list; };
struct brcmf_if { struct brcmf_cfg80211_vif *vif; void *ndev; };
struct brcmf_cfg80211_wowl {
	bool active, lpas;
	u32 pre_pmmode, pre_arp_ol, pre_arpoe, pre_ndoe, pre_nolinkup, pre_pkt_filter_mode;
	u8 *lpas_event_mask; size_t lpas_event_mask_len;
};
struct brcmf_cfg80211_info {
	struct wiphy *wiphy; struct brcmf_pub *pub; struct brcmf_cfg80211_wowl wowl; struct list_head vif_list;
};

/* The firmware's side: its event mask, and whether it has the event_msgs_ext request. */
static u8 fw_mask[MASK_LEN]; static bool fw_ext;
/* Events the driver has not handled yet. With late_event one comes in while the firmware takes a new mask. */
static bool event_queued, late_event;
static bool brcmf_fweh_idle(struct brcmf_pub *p) { (void)p; return !event_queued; }

static bool brcmf_feat_is_enabled(struct brcmf_if *i, enum brcmf_feat_id f) { (void)i; (void)f; return fw_ext; }
static int brcmf_fil_iovar_data_get(struct brcmf_if *i, const char *name, void *data, u32 len)
{
	struct brcmf_eventmsgs_ext_le *m = data;

	(void)i; assert(!strcmp(name, fw_ext ? "event_msgs_ext" : "event_msgs"));
	if (!fw_ext) { assert(len == MASK_LEN); memcpy(data, fw_mask, len); return 0; }
	assert(len == sizeof(*m) + MASK_LEN && m->command == EVENTMSGS_NONE && m->maxgetsize == MASK_LEN);
	m->len = MASK_LEN; memcpy(m->mask, fw_mask, MASK_LEN); return 0;
}
static int brcmf_fil_iovar_data_set(struct brcmf_if *i, const char *name, const void *data, u32 len)
{
	const struct brcmf_eventmsgs_ext_le *m = data;

	(void)i; assert(!strcmp(name, fw_ext ? "event_msgs_ext" : "event_msgs"));
	event_queued |= late_event;
	if (!fw_ext) { assert(len == MASK_LEN); memcpy(fw_mask, data, len); return 0; }
	assert(len == sizeof(*m) + MASK_LEN && m->command == EVENTMSGS_SET_MASK && m->len == MASK_LEN);
	memcpy(fw_mask, m->mask, MASK_LEN); return 0;
}

/* The rest of the sleep setup is not under test: every request works. */
static int brcmf_fil_iovar_int_get(struct brcmf_if *i, const char *n, u32 *v) { (void)i; (void)n; *v = 0; return 0; }
static int brcmf_fil_iovar_int_set(struct brcmf_if *i, const char *n, u32 v) { (void)i; (void)n; (void)v; return 0; }
static int brcmf_fil_cmd_int_get(struct brcmf_if *i, u32 c, u32 *v) { (void)i; (void)c; *v = 0; return 0; }
static int brcmf_fil_cmd_int_set(struct brcmf_if *i, u32 c, u32 v) { (void)i; (void)c; (void)v; return 0; }
static bool brcmf_is_apmode_operating(struct wiphy *w) { (void)w; return false; }
static struct brcmf_cfg80211_vif vif, other;
static int brcmf_configure_arp_nd_offload(struct brcmf_if *i, bool on) { (void)i; (void)on; return 0; }
static void brcmf_bus_wowl_config(struct brcmf_bus *b, bool on) { (void)b; (void)on; }
static int brcmf_lpas_own_ip4(void *n, __be32 *a, int max) { (void)n; (void)a; (void)max; return 0; }
static void brcmf_lpas_icmp_offload(struct brcmf_if *i, struct brcmf_cfg80211_wowl *w, __be32 *a, int n)
{ (void)i; (void)w; (void)a; (void)n; }
static int brcmf_lpas_filters_install(struct brcmf_if *i, struct cfg80211_wowlan *t, struct brcmf_cfg80211_wowl *w,
				      __be32 *a, int n)
{ (void)i; (void)t; (void)w; (void)a; (void)n; return 0; }
static void brcmf_lpas_sleep_params_set(struct brcmf_if *i, struct brcmf_cfg80211_wowl *w) { (void)i; (void)w; }
static void brcmf_lpas_restore_offloads(struct brcmf_if *i, struct brcmf_cfg80211_wowl *w) { (void)i; (void)w; }
#define RESTORE_STUB(name) \
static int name(struct brcmf_if *i, struct brcmf_cfg80211_wowl *w) { (void)i; (void)w; return 0; }
RESTORE_STUB(brcmf_lpas_icmp_restore)
RESTORE_STUB(brcmf_lpas_filters_remove)
RESTORE_STUB(brcmf_lpas_sleep_params_restore)
'''

MAIN = r'''
static void print_events(const char *when)
{
	printf("%s", when);
	for (int e = 0; e < MASK_LEN * 8; e++)
		if (fw_mask[e / 8] & (1 << (e % 8)))
			printf(" %d", e);
	printf("\n");
}

/* argv: <has event_msgs_ext> <what the sleep starts in> <events that are on while awake> */
int main(int argc, char **argv)
{
	struct brcmf_fweh_info fweh = { .event_mask_len = MASK_LEN };
	struct brcmf_bus bus = { 0 };
	struct brcmf_pub pub = { .fweh = &fweh, .bus_if = &bus };
	struct wiphy wiphy = { 0 };
	struct brcmf_if ifp = { .vif = &vif };
	struct brcmf_cfg80211_info cfg = { .wiphy = &wiphy, .pub = &pub };
	struct cfg80211_wowlan trig = { .magic_pkt = true };
	const u8 here[ETH_ALEN] = { 2, 1 }, there[ETH_ALEN] = { 2, 2 };
	const char *in = argv[2];

	fw_ext = atoi(argv[1]);
	cfg.vif_list.next = &vif.list; vif.list.next = &other.list; other.list.next = &cfg.vif_list;
	/* Joined, as the link event and the join leave it: no key renewal yet. */
	vif.sme_state = 1 << BRCMF_VIF_STATUS_CONNECTED;
	memcpy(vif.profile.bssid, here, ETH_ALEN);
	memcpy(vif.profile.link_bssid, here, ETH_ALEN);
	vif.profile.link_keyed = !strcmp(in, "renewed");
	if (!strcmp(in, "join"))
		vif.sme_state |= 1 << BRCMF_VIF_STATUS_CONNECTING;
	if (!strcmp(in, "other-join"))
		other.sme_state = 1 << BRCMF_VIF_STATUS_CONNECTING;
	if (!strcmp(in, "roam-linked"))
		memcpy(vif.profile.link_bssid, there, ETH_ALEN);
	vif.profile.roam_unkeyed = !strcmp(in, "roam");
	other.profile.roam_unkeyed = !strcmp(in, "other-roam");
	event_queued = !strcmp(in, "event-queued");
	late_event = !strcmp(in, "event-late");
	for (int i = 3; i < argc; i++)
		setbit(fw_mask, atoi(argv[i]));
	assert(!brcmf_configure_lpas(&cfg, &ifp, &trig) && cfg.wowl.lpas);
	late_event = false;
	print_events("asleep");
	assert(!brcmf_restore_lpas(&cfg, &ifp) && !cfg.wowl.lpas);
	print_events("awake");
	return 0;
}
'''

MUTATIONS = {
    'renewal-wakes': ('!is_zero_ether_addr(profile->link_bssid)', 'true || !is_zero_ether_addr(profile->link_bssid)'),
    'unkeyed-link-wakes': ('profile->roam_unkeyed)', 'profile->roam_unkeyed || !profile->link_keyed)'),
    'roam-forgotten': ('profile->roam_unkeyed)', 'false)'),
    'join-forgotten': ('test_bit(BRCMF_VIF_STATUS_CONNECTING, &vif->sme_state)', 'false'),
    'linked-roam-forgotten': ('!ether_addr_equal(profile->link_bssid, profile->bssid)', 'false'),
    'queue-ignored': ('!brcmf_fweh_idle(cfg->pub)', 'false'),
    'late-event-ignored': ('!handshake && brcmf_lpas_handshake_pending(cfg)', 'false'),
    'link-loss-forgotten': ('BRCMF_E_DEAUTH_IND)', 'BRCMF_E_DEAUTH)'),
}
# What the sleep starts in, and whether it still needs the supplicant event.
STATES = {'joined': False, 'renewed': False, 'join': True, 'roam': True, 'roam-linked': True,
          'other-join': True, 'other-roam': True, 'event-queued': True, 'event-late': True}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=MUTATIONS)
    args = parser.parse_args()
    cfg = (DRIVER / 'cfg80211.c').read_text()
    hdr = (DRIVER / 'cfg80211.h').read_text()
    types = (DRIVER / 'fwil_types.h').read_text()
    event = {name: int(val) for name, val in
             re.findall(r'\bBRCMF_ENUM_DEF\((\w+), (\d+)\)', (DRIVER / 'fweh.h').read_text())}
    configure = function(cfg, 'brcmf_configure_lpas')
    if 'brcmf_lpas_handshake_pending(' in configure:
        configure = function(cfg, 'brcmf_lpas_handshake_pending') + configure
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        if configure.count(old) != 1:
            raise ValueError('Mutation does not apply: ' + args.mutation)
        configure = configure.replace(old, new)
    code = (PREFIX
            + 'enum brcmf_fweh_event_code { %s };\n' % ', '.join('BRCMF_E_%s = %d' % e for e in event.items())
            + block(hdr, r'^#define BRCMF_LPAS_MAX_IP4\b[^\n]*')
            + block(cfg, r'^#define BRCMF_LPAS_PKT_FILTER_MODE\b[^\n]*')
            + block(types, r'^enum event_msgs_ext_command \{.*?\n\};')
            + block(types, r'^#define EVENTMSGS_VER\b[^\n]*')
            + block(types, r'^struct brcmf_eventmsgs_ext_le \{.*?\n\};')
            + STUBS
            + function(cfg, 'brcmf_lpas_eventmask_get')
            + function(cfg, 'brcmf_lpas_eventmask_set')
            + function(cfg, 'brcmf_lpas_eventmask_enable')
            + configure
            + function(cfg, 'brcmf_restore_lpas')
            + MAIN)
    link_loss = {event[name] for name in ('LINK', 'DEAUTH', 'DEAUTH_IND', 'DISASSOC_IND')}
    psk_sup = event['PSK_SUP']
    awake = link_loss | {psk_sup, event['SET_SSID'], event['ROAM'], event['ESCAN_RESULT']}

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        source = out / 'events.c'
        source.write_text(code)
        exe = out / 'events'
        subprocess.run(['clang', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', str(source), '-o', str(exe)], check=True)
        fails = []
        for request in ('event_msgs', 'event_msgs_ext'):
            for state, needed in STATES.items():
                name = '%s, %s' % (request, state)
                done = subprocess.run([str(exe), str(int(request == 'event_msgs_ext')), state]
                                      + [str(e) for e in sorted(awake)], capture_output=True, text=True)
                if done.returncode:
                    fails.append('%s: exit %d, %s' % (name, done.returncode, done.stderr[:200]))
                    continue
                got = {line.split()[0]: {int(e) for e in line.split()[1:]} for line in done.stdout.splitlines()}
                want = {'asleep': link_loss | ({psk_sup} if needed else set()), 'awake': awake}
                for when in want:
                    if got[when] != want[when]:
                        fails.append('%s, %s: events %s, want %s' % (name, when, sorted(got[when]), sorted(want[when])))
        for n, fail in enumerate(fails, 1):
            print('FAIL line %d: %s' % (n, fail))
        receipt = {'exit': 1 if fails else 0, 'fails': fails,
                   'limits': 'Host stubs; checks the event mask only, not which events the firmware sends.'}
        (out / 'results.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print(json.dumps(receipt))
        return 1 if fails else 0

    if args.out:
        raise SystemExit(run(args.out))
    with tempfile.TemporaryDirectory(prefix='brcmf-wowl-events-') as temp:
        raise SystemExit(run(Path(temp)))


if __name__ == '__main__':
    main()
