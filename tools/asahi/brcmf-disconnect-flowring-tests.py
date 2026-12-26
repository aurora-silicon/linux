#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run production brcmfmac disconnect/carrier/flowring-create code against observing stubs."""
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
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t dma_addr_t;
typedef unsigned long ulong;

#define BIT(n) (1UL << (n))
#define ETH_ALEN 6
#define GFP_KERNEL 0
#define cpu_to_le16(x) (x)
#define cpu_to_le32(x) (x)
#define brcmf_dbg(...) ((void)0)
#define bphy_err(drvr, ...) ((void)(drvr))
#define spin_lock_irqsave(l, f) ((void)(l), (f) = 0)
#define spin_unlock_irqrestore(l, f) ((void)(l), (void)(f))
#define atomic_set(p, v) (*(p) = (v))

#define BRCMF_MAX_IFS 4
#define BRCMF_FLOWRING_INVALID_ID 0xffffffffU
#define BRCMF_FLOWRING_INVALID_TID 0xff
#define BRCMF_H2D_TXFLOWRING_MAX_ITEM 512
#define BRCMF_H2D_TXFLOWRING_ITEMSIZE 48
#define BRCMF_H2D_MSGRING_CONTROL_SUBMIT 0
#define BRCMF_H2D_MSGRING_FLOWRING_IDSTART 2
#define MSGBUF_TYPE_FLOW_RING_CREATE 0x11
#define BRCMF_C_DISASSOC 52
#define BRCMF_BTCOEX_ENABLED 1
#define BRCMF_PROFILE_FWSUP_NONE 0

enum brcmf_bus_state { BRCMF_BUS_DOWN, BRCMF_BUS_UP };
enum nl80211_iftype {
	NL80211_IFTYPE_STATION = 2,
	NL80211_IFTYPE_AP = 3,
	NL80211_IFTYPE_P2P_CLIENT = 8,
	NL80211_IFTYPE_P2P_DEVICE = 10,
};
#define BRCMF_E_LINK 1
#define BRCMF_E_SET_SSID 2
#define BRCMF_E_DEAUTH 3
#define BRCMF_E_DEAUTH_IND 4
#define BRCMF_E_DISASSOC_IND 5
#define BRCMF_E_ROAM 6
#define BRCMF_E_PSK_SUP 7
#define BRCMF_EVENT_MSG_LINK 0x01
#define BRCMF_E_STATUS_SUCCESS 0
#define BRCMF_E_STATUS_FWSUP_COMPLETED 6
enum {
	BRCMF_VIF_STATUS_READY = 0,
	BRCMF_VIF_STATUS_CONNECTING = 1,
	BRCMF_VIF_STATUS_CONNECTED = 2,
	BRCMF_VIF_STATUS_EAP_SUCCESS = 4,
	BRCMF_VIF_STATUS_ASSOC_SUCCESS = 5,
	BRCMF_SCAN_STATUS_SUPPRESS = 1,
};
/* STOP_REASONS */

struct net_device {
	bool carrier;
	bool stopped;
	void *priv;
};
struct wiphy { struct brcmf_cfg80211_info *cfg; };
struct wireless_dev {
	struct wiphy *wiphy;
	struct net_device *netdev;
	int iftype;
};
struct brcmf_cfg80211_profile {
	u8 bssid[ETH_ALEN];
	int use_fwsup;
};
struct brcmf_if;
struct completion { bool done; };
struct brcmf_cfg80211_vif {
	struct brcmf_if *ifp;
	struct wireless_dev wdev;
	struct brcmf_cfg80211_profile profile;
	unsigned long sme_state;
	struct completion link_down;
	struct completion join_cancel_done;
};
struct brcmf_bus {
	enum brcmf_bus_state state;
	struct brcmf_pub *drvr;
	void *dev;
};
struct brcmf_pub {
	struct brcmf_bus *bus_if;
	struct brcmf_if *iflist[BRCMF_MAX_IFS];
	struct brcmf_cfg80211_info *config;
};
struct brcmf_if {
	struct brcmf_pub *drvr;
	struct brcmf_cfg80211_vif *vif;
	struct net_device *ndev;
	int bsscfgidx;
	int ifidx;
	bool is_awdl;
	unsigned int netif_stop;
	int netif_stop_lock;
};
struct brcmf_cfg80211_info {
	struct brcmf_pub *pub;
	struct wiphy *wiphy;
	unsigned long scan_status;
	int channel;
	struct completion vif_disabled;
};
struct brcmf_event_msg {
	u16 event_code;
	u16 status;
	u16 reason;
	u16 flags;
	u8 addr[ETH_ALEN];
};
struct ieee80211_channel { int _unused; };
struct brcmf_scb_val_le {
	__le32 val;
	u8 ea[ETH_ALEN];
};
struct brcmf_commonring {
	int outstanding_tx;
	bool locked;
	void *buf_addr;
};
struct msgbuf_common_hdr {
	u8 msgtype;
	u8 ifidx;
	u8 flags;
	u8 rsvd0;
	__le32 request_id;
};
struct msgbuf_buf_addr {
	__le32 low_addr;
	__le32 high_addr;
};
struct msgbuf_tx_flowring_create_req {
	struct msgbuf_common_hdr msg;
	u8 da[ETH_ALEN];
	u8 sa[ETH_ALEN];
	u8 tid;
	u8 if_flags;
	__le16 flow_ring_id;
	u8 tc;
	u8 priority;
	__le16 int_vector;
	__le16 max_items;
	__le16 len_item;
	struct msgbuf_buf_addr flow_ring_addr;
};
struct brcmf_msgbuf_work_item {
	u32 flowid;
	int ifidx;
	u8 sa[ETH_ALEN];
	u8 da[ETH_ALEN];
};
struct brcmf_msgbuf {
	struct brcmf_pub *drvr;
	struct brcmf_commonring *commonrings[1];
	struct brcmf_commonring *flowrings[4];
	dma_addr_t flowring_dma_handle[4];
	u16 max_flowrings;
	void *flow;
};

static struct brcmf_bus bus;
static struct brcmf_pub pub;
static struct brcmf_cfg80211_info cfg;
static struct wiphy wiphy;
static struct net_device ndev[2];
static struct brcmf_if ifp[2];
static struct brcmf_cfg80211_vif vif[2];
static struct brcmf_commonring ctrl_ring;
static struct brcmf_commonring flow_rings[4];
static struct brcmf_msgbuf msgbuf;
static struct msgbuf_tx_flowring_create_req last_req;

static unsigned int disassoc_calls, disconnected_calls, dma_allocs, flowring_deletes;
static unsigned int ring_writes, carrier_off_before_disassoc;
static bool vif_up = true;

static inline bool test_and_clear_bit(int bit, unsigned long *p)
{
	bool was = (*p & BIT(bit)) != 0;
	*p &= ~BIT(bit);
	return was;
}
static inline void set_bit(int bit, unsigned long *p) { *p |= BIT(bit); }
static inline void clear_bit(int bit, unsigned long *p) { *p &= ~BIT(bit); }
static inline struct brcmf_cfg80211_info *wiphy_to_cfg(struct wiphy *w) { return w->cfg; }
static inline void *netdev_priv(struct net_device *d) { return d->priv; }
static inline bool check_vif_up(struct brcmf_cfg80211_vif *v) { (void)v; return vif_up; }
static inline bool netif_carrier_ok(const struct net_device *d) { return d->carrier; }
static inline void brcmf_bus_update_link_active(struct brcmf_pub *drvr) { (void)drvr; }
static inline void netif_carrier_on(struct net_device *d) { d->carrier = true; }
static inline void netif_carrier_off(struct net_device *d) { d->carrier = false; }
static inline void netif_stop_queue(struct net_device *d) { d->stopped = true; }
static inline void netif_wake_queue(struct net_device *d) { d->stopped = false; }

static struct brcmf_if *brcmf_get_ifp(struct brcmf_pub *d, int ifidx)
{
	if (ifidx < 0 || ifidx >= BRCMF_MAX_IFS)
		return NULL;
	return d->iflist[ifidx];
}
static s32 brcmf_fil_cmd_data_set(struct brcmf_if *i, u32 cmd, void *data, u32 len)
{
	(void)data; (void)len;
	assert(cmd == BRCMF_C_DISASSOC);
	disassoc_calls++;
	if (i->ndev && !i->ndev->carrier && (i->netif_stop & BRCMF_NETIF_STOP_REASON_DISCONNECTED))
		carrier_off_before_disassoc++;
	return 0;
}
static void cfg80211_disconnected(struct net_device *d, u16 reason, const u8 *ie,
				  size_t ie_len, bool locally_generated, int gfp)
{
	(void)d; (void)reason; (void)ie; (void)ie_len; (void)locally_generated; (void)gfp;
	disconnected_calls++;
}
static void brcmf_btcoex_set_mode(struct brcmf_cfg80211_vif *v, int m, u16 d)
{
	(void)v; (void)m; (void)d;
}
static void brcmf_set_pmk(struct brcmf_if *i, u8 *p, u16 l) { (void)i; (void)p; (void)l; }
static inline bool test_bit(int bit, const unsigned long *p) { return (*p >> bit) & 1UL; }
static inline void complete(struct completion *c) { c->done = true; }
static inline struct brcmf_cfg80211_info *cfg_to_cfg(struct wiphy *w) { return w->cfg; }
static struct net_device *brcmf_cfg_to_ndev = NULL;
static struct net_device *cfg_to_ndev(struct brcmf_cfg80211_info *c)
{
	(void)c;
	return brcmf_cfg_to_ndev;
}
#define ndev_to_prof(ndev) (&((struct brcmf_if *)netdev_priv(ndev))->vif->profile)
static void brcmf_init_prof(struct brcmf_cfg80211_profile *p) { memset(p, 0, sizeof(*p)); }
static void brcmf_proto_delete_peer(struct brcmf_pub *d, int i, u8 *a)
{
	(void)d; (void)i; (void)a;
}
static bool notify_linkup, notify_linkdown, notify_ibss, notify_ap, notify_nonetwork;
static bool brcmf_is_linkup(struct brcmf_cfg80211_vif *v, const struct brcmf_event_msg *e)
{
	(void)v; (void)e;
	return notify_linkup;
}
static bool brcmf_is_linkdown(struct brcmf_cfg80211_vif *v, const struct brcmf_event_msg *e)
{
	(void)v; (void)e;
	return notify_linkdown;
}
static bool brcmf_is_nonetwork(struct brcmf_cfg80211_info *c, const struct brcmf_event_msg *e)
{
	(void)c; (void)e;
	return notify_nonetwork;
}
static bool brcmf_is_apmode(struct brcmf_cfg80211_vif *v) { (void)v; return notify_ap; }
/* brcmf-old-link-tests.py covers the link an earlier join left. */
static bool brcmf_is_old_link_event(struct brcmf_cfg80211_vif *v, const struct brcmf_event_msg *e)
{
	(void)v; (void)e;
	return false;
}
/* No case here has the firmware run the PSK handshake. */
static bool brcmf_fwsup_runs_psk(const struct brcmf_cfg80211_profile *p) { (void)p; return false; }
static bool brcmf_fwsup_roam_keyed(struct brcmf_cfg80211_profile *p) { (void)p; return false; }
static void brcmf_fwsup_link_up(struct brcmf_cfg80211_profile *p, const u8 *bssid) { (void)p; (void)bssid; }
#define cfg80211_port_authorized(ndev, addr, td, td_len, gfp) do { (void)(ndev); } while (0)
static bool brcmf_is_ibssmode(struct brcmf_cfg80211_vif *v) { (void)v; return notify_ibss; }
static bool brcmf_join_canceling(struct brcmf_cfg80211_vif *v) { (void)v; return false; }
static s32 brcmf_notify_connect_status_ap(struct brcmf_cfg80211_info *c, struct net_device *d,
					  const struct brcmf_event_msg *e, void *data)
{
	(void)c; (void)d; (void)e; (void)data;
	return 0;
}
static void brcmf_log_reassoc_event(struct brcmf_cfg80211_info *c, struct brcmf_if *i,
				    const struct brcmf_event_msg *e)
{
	(void)c; (void)i; (void)e;
}
static void brcmf_inform_ibss(struct brcmf_cfg80211_info *c, struct net_device *d, const u8 *a)
{
	(void)c; (void)d; (void)a;
}
static void cfg80211_ibss_joined(struct net_device *d, const u8 *a,
				 struct ieee80211_channel *ch, int gfp)
{
	(void)d; (void)a; (void)ch; (void)gfp;
}
static struct ieee80211_channel channel;
static struct ieee80211_channel *ieee80211_get_channel(struct wiphy *w, int freq)
{
	(void)w; (void)freq;
	return &channel;
}
static u16 brcmf_map_fw_linkdown_reason(const struct brcmf_event_msg *e) { (void)e; return 0; }
/* The join result reporter, settable: -EALREADY when the watchdog had it. */
static s32 connect_done_ret;
static unsigned int connect_done_calls, roaming_done_calls;
static s32 brcmf_bss_connect_done(struct brcmf_cfg80211_info *c, struct net_device *d,
				  const struct brcmf_event_msg *e, bool completed)
{
	(void)c; (void)d; (void)e; (void)completed;
	connect_done_calls++;
	return connect_done_ret;
}
static s32 brcmf_bss_roaming_done(struct brcmf_cfg80211_info *c, struct net_device *d,
				  const struct brcmf_event_msg *e)
{
	(void)c; (void)d; (void)e;
	roaming_done_calls++;
	return 0;
}
/* A join still waiting for its answer, counted: the watchdog must lose it. */
static unsigned int wedge_not_taken;
static bool brcmf_wedge_join_not_taken(struct brcmf_cfg80211_info *c,
				       struct brcmf_cfg80211_vif *v)
{
	(void)c; (void)v;
	wedge_not_taken++;
	return true;
}
static void *dma_alloc_coherent(void *dev, size_t sz, dma_addr_t *h, int gfp)
{
	(void)dev; (void)sz; (void)gfp;
	dma_allocs++;
	*h = 0xbf688000ULL;
	return (void *)0x1000;
}
static void dma_free_coherent(void *dev, size_t sz, void *buf, dma_addr_t h)
{
	(void)dev; (void)sz; (void)buf; (void)h;
}
static void brcmf_commonring_config(struct brcmf_commonring *r, u16 max, u16 sz, void *buf)
{
	(void)max; (void)sz;
	r->buf_addr = buf;
}
static void brcmf_commonring_lock(struct brcmf_commonring *r) { r->locked = true; }
static void brcmf_commonring_unlock(struct brcmf_commonring *r) { r->locked = false; }
static void *brcmf_commonring_reserve_for_write(struct brcmf_commonring *r)
{
	assert(r->locked);
	return &last_req;
}
static int brcmf_commonring_write_complete(struct brcmf_commonring *r)
{
	assert(r->locked);
	ring_writes++;
	return 0;
}
static u8 brcmf_flowring_tid(void *f, u16 flowid) { (void)f; (void)flowid; return 0; }
static void brcmf_msgbuf_flowring_delete(struct brcmf_msgbuf *m, u16 flowid)
{
	(void)m; (void)flowid;
	flowring_deletes++;
}
static void brcmf_msgbuf_remove_flowring(struct brcmf_msgbuf *m, u16 flowid)
{
	brcmf_msgbuf_flowring_delete(m, flowid);
}
"""

MAIN = r"""
static void reset_state(void)
{
	memset(&bus, 0, sizeof(bus));
	memset(&pub, 0, sizeof(pub));
	memset(&cfg, 0, sizeof(cfg));
	memset(&wiphy, 0, sizeof(wiphy));
	memset(ndev, 0, sizeof(ndev));
	memset(ifp, 0, sizeof(ifp));
	memset(vif, 0, sizeof(vif));
	memset(&ctrl_ring, 0, sizeof(ctrl_ring));
	memset(flow_rings, 0, sizeof(flow_rings));
	memset(&msgbuf, 0, sizeof(msgbuf));
	memset(&last_req, 0, sizeof(last_req));

	bus.state = BRCMF_BUS_UP;
	bus.drvr = &pub;
	pub.bus_if = &bus;
	cfg.pub = &pub;
	cfg.wiphy = &wiphy;
	pub.config = &cfg;
	wiphy.cfg = &cfg;
	brcmf_cfg_to_ndev = &ndev[0];
	msgbuf.drvr = &pub;
	msgbuf.max_flowrings = 4;
	msgbuf.commonrings[0] = &ctrl_ring;
	for (int i = 0; i < 4; i++)
		msgbuf.flowrings[i] = &flow_rings[i];

	for (int i = 0; i < 2; i++) {
		ndev[i].priv = &ifp[i];
		ndev[i].carrier = true;
		ifp[i].drvr = &pub;
		ifp[i].ndev = &ndev[i];
		ifp[i].vif = &vif[i];
		vif[i].ifp = &ifp[i];
		vif[i].wdev.wiphy = &wiphy;
		vif[i].wdev.netdev = &ndev[i];
		vif[i].wdev.iftype = NL80211_IFTYPE_STATION;
		vif[i].sme_state = BIT(BRCMF_VIF_STATUS_READY) | BIT(BRCMF_VIF_STATUS_CONNECTED);
		pub.iflist[i] = &ifp[i];
	}
	disassoc_calls = disconnected_calls = dma_allocs = flowring_deletes = 0;
	ring_writes = carrier_off_before_disassoc = 0;
	wedge_not_taken = 0;
	connect_done_calls = roaming_done_calls = 0;
	connect_done_ret = 0;
	notify_linkup = notify_linkdown = notify_ibss = notify_ap = false;
	notify_nonetwork = false;
	vif_up = true;
}

int main(void)
{
	unsigned int cases = 0;

	/* 1. Host disconnect drops carrier and stops TX before DISASSOC; wake keeps queue stopped. */
	reset_state();
	assert(brcmf_cfg80211_disconnect(&wiphy, &ndev[0], 3) == 0);
	assert(!ndev[0].carrier && ndev[0].stopped);
	assert(ifp[0].netif_stop == BRCMF_NETIF_STOP_REASON_DISCONNECTED);
	assert(disassoc_calls == 1 && carrier_off_before_disassoc == 1 && disconnected_calls == 1);
	brcmf_bus_change_state(&bus, BRCMF_BUS_DOWN);
	assert(ifp[0].netif_stop == (BRCMF_NETIF_STOP_REASON_DISCONNECTED | BRCMF_NETIF_STOP_REASON_BUS));
	brcmf_bus_change_state(&bus, BRCMF_BUS_UP);
	assert(ifp[0].netif_stop == BRCMF_NETIF_STOP_REASON_DISCONNECTED && ndev[0].stopped);
	cases++;

	/* 2. Suspend wowl==NULL link_down drops carrier before DISASSOC for STA and P2P_CLIENT. */
	for (int t = 0; t < 2; t++) {
		reset_state();
		vif[0].wdev.iftype = t ? NL80211_IFTYPE_P2P_CLIENT : NL80211_IFTYPE_STATION;
		assert(brcmf_link_down(&vif[0], 1, true));
		assert(!ndev[0].carrier && ndev[0].stopped);
		assert(ifp[0].netif_stop == BRCMF_NETIF_STOP_REASON_DISCONNECTED);
		assert(disassoc_calls == 1 && carrier_off_before_disassoc == 1);
		brcmf_bus_change_state(&bus, BRCMF_BUS_DOWN);
		brcmf_bus_change_state(&bus, BRCMF_BUS_UP);
		assert(ndev[0].stopped);
		cases++;
	}

	/* 3. Non-STA/P2P_CLIENT link_down does not touch a missing netdev (e.g. P2P_DEVICE). */
	reset_state();
	vif[1].wdev.iftype = NL80211_IFTYPE_P2P_DEVICE;
	vif[1].wdev.netdev = NULL;
	ifp[1].ndev = NULL;
	assert(brcmf_link_down(&vif[1], 1, true));
	assert(disassoc_calls == 1 && disconnected_calls == 0);
	cases++;

	/* 4. Stale flowring create queued before carrier drop is discarded without DMA or FW req. */
	reset_state();
	assert(brcmf_cfg80211_disconnect(&wiphy, &ndev[0], 3) == 0);
	struct brcmf_msgbuf_work_item work = { .flowid = 1, .ifidx = 0 };
	assert(brcmf_msgbuf_flowring_create_worker(&msgbuf, &work) == BRCMF_FLOWRING_INVALID_ID);
	assert(dma_allocs == 0 && ring_writes == 0 && flowring_deletes == 1);
	cases++;

	/* 5. Missing interface or netdev also drops stale flowring create cleanly. */
	reset_state();
	pub.iflist[1] = NULL;
	struct brcmf_msgbuf_work_item missing = { .flowid = 2, .ifidx = 1 };
	assert(brcmf_msgbuf_flowring_create_worker(&msgbuf, &missing) == BRCMF_FLOWRING_INVALID_ID);
	assert(dma_allocs == 0 && ring_writes == 0 && flowring_deletes == 1);
	cases++;

	/* 6. Connected interface creates its flowring normally. */
	reset_state();
	struct brcmf_msgbuf_work_item live = { .flowid = 1, .ifidx = 0 };
	assert(brcmf_msgbuf_flowring_create_worker(&msgbuf, &live) == 1);
	assert(dma_allocs == 1 && ring_writes == 1 && flowring_deletes == 0);
	assert(last_req.msg.msgtype == MSGBUF_TYPE_FLOW_RING_CREATE);
	cases++;

	/* 7. A join still waiting for its answer ends with the disconnect. */
	reset_state();
	set_bit(BRCMF_VIF_STATUS_CONNECTING, &vif[0].sme_state);
	assert(brcmf_cfg80211_disconnect(&wiphy, &ndev[0], 3) == 0);
	assert(wedge_not_taken == 1);
	cases++;

	/* 8. And with the link, so the watchdog cannot report it afterwards. */
	reset_state();
	set_bit(BRCMF_VIF_STATUS_CONNECTING, &vif[0].sme_state);
	assert(brcmf_link_down(&vif[0], 1, true));
	assert(wedge_not_taken == 1);
	cases++;

	/* 9. A link-up after the watchdog gave the join up does not claim the link. */
	reset_state();
	clear_bit(BRCMF_VIF_STATUS_CONNECTED, &vif[0].sme_state);
	ndev[0].carrier = false;
	notify_linkup = true;
	connect_done_ret = -EALREADY;
	struct brcmf_event_msg linkup = { .event_code = BRCMF_E_LINK,
					  .flags = BRCMF_EVENT_MSG_LINK };
	assert(brcmf_notify_connect_status(&ifp[0], &linkup, NULL) == 0);
	assert(connect_done_calls == 1 && !ndev[0].carrier);
	cases++;

	/* 10. A link-up that reports the join does bring the carrier up. */
	reset_state();
	clear_bit(BRCMF_VIF_STATUS_CONNECTED, &vif[0].sme_state);
	ndev[0].carrier = false;
	notify_linkup = true;
	assert(brcmf_notify_connect_status(&ifp[0], &linkup, NULL) == 0);
	assert(connect_done_calls == 1 && ndev[0].carrier);
	cases++;

	/* 11. Same gate for a roam that answers an initial join. */
	reset_state();
	clear_bit(BRCMF_VIF_STATUS_CONNECTED, &vif[0].sme_state);
	ndev[0].carrier = false;
	connect_done_ret = -EALREADY;
	struct brcmf_event_msg roam = { .event_code = BRCMF_E_ROAM,
					.status = BRCMF_E_STATUS_SUCCESS };
	assert(brcmf_notify_roaming_status(&ifp[0], &roam, NULL) == 0);
	assert(connect_done_calls == 1 && !ndev[0].carrier);
	cases++;

	/* 12. An ADHOC link-up has no connect result to wait for: carrier up. */
	reset_state();
	ndev[0].carrier = false;
	notify_linkup = true;
	notify_ibss = true;
	assert(brcmf_notify_connect_status(&ifp[0], &linkup, NULL) == 0);
	assert(connect_done_calls == 0 && ndev[0].carrier);
	cases++;

	/* 13. The firmware starts AWDL without a join: its link-up brings the carrier up. */
	reset_state();
	ifp[1].is_awdl = true;
	clear_bit(BRCMF_VIF_STATUS_CONNECTED, &vif[1].sme_state);
	ndev[1].carrier = false;
	notify_linkup = true;
	connect_done_ret = -EALREADY;
	assert(brcmf_notify_connect_status(&ifp[1], &linkup, NULL) == 0);
	assert(connect_done_calls == 0 && ndev[1].carrier);
	cases++;

	/* 14. And so does a roam. */
	reset_state();
	ifp[1].is_awdl = true;
	clear_bit(BRCMF_VIF_STATUS_CONNECTED, &vif[1].sme_state);
	ndev[1].carrier = false;
	connect_done_ret = -EALREADY;
	assert(brcmf_notify_roaming_status(&ifp[1], &roam, NULL) == 0);
	assert(connect_done_calls == 0 && ndev[1].carrier);
	cases++;

	printf("%u disconnect carrier and flowring create controls passed\n", cases);
	return 0;
}
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=[
        'drop-disconnect-carrier',
        'drop-link-down-carrier',
        'drop-worker-carrier-guard',
        'drop-disconnect-wedge',
        'drop-link-down-wedge',
        'carrier-on-given-up', 'carrier-on-given-up-roam', 'drop-ibss-carrier',
        'drop-awdl-carrier', 'drop-awdl-carrier-roam',
    ])
    args = parser.parse_args()

    core_h = (DRIVER / 'core.h').read_text()
    reasons = re.search(r'enum brcmf_netif_stop_reason\s*\{[^}]+\};', core_h).group(0)
    sources = {name: (DRIVER / name).read_text()
               for name in ('core.c', 'cfg80211.c', 'msgbuf.c')}
    groups = {
        'core.c': ['brcmf_txflowblock_if', 'brcmf_net_setcarrier', 'brcmf_bus_change_state'],
        'cfg80211.c': ['brcmf_link_down', 'brcmf_cfg80211_disconnect',
                       'brcmf_notify_connect_status', 'brcmf_notify_roaming_status'],
        'msgbuf.c': ['brcmf_msgbuf_flowring_create_worker'],
    }
    body = ''.join(function(sources[g], fn) for g, fns in groups.items() for fn in fns)
    original = body
    if args.mutation == 'drop-disconnect-carrier':
        body = body.replace('\tbrcmf_net_setcarrier(ifp, false);\n\tcfg80211_disconnected(',
                            '\tcfg80211_disconnected(', 1)
    elif args.mutation == 'drop-link-down-carrier':
        body = body.replace('\t\t\tbrcmf_net_setcarrier(vif->ifp, false);\n', '', 1)
    elif args.mutation == 'carrier-on-given-up':
        # The pre-fix link-up: report the join and raise the carrier anyway.
        body = body.replace('} else if (!brcmf_bss_connect_done(cfg, ndev, e, true)) {',
                            '} else if (true) { brcmf_bss_connect_done(cfg, ndev, e, true);', 1)
    elif args.mutation == 'carrier-on-given-up-roam':
        body = body.replace('} else if (!brcmf_bss_connect_done(cfg, ifp->ndev, e, true)) {',
                            '} else if (true) { brcmf_bss_connect_done(cfg, ifp->ndev, e, true);', 1)
    elif args.mutation == 'drop-ibss-carrier':
        body = body.replace('\t\t\tbrcmf_net_setcarrier(ifp, true);\n\t\t} else if (ifp->is_awdl)',
                            '\t\t} else if (ifp->is_awdl)', 1)
    elif args.mutation == 'drop-awdl-carrier':
        # AWDL has no join to report, so its link-up never raises the carrier.
        body = body.replace('} else if (ifp->is_awdl) {\n\t\t\t/*\n', '} else if (false) {\n\t\t\t/*\n', 1)
    elif args.mutation == 'drop-awdl-carrier-roam':
        body = body.replace('} else if (ifp->is_awdl) {\n\t\t\t/* No join',
                            '} else if (false) {\n\t\t\t/* No join', 1)
    elif args.mutation == 'drop-disconnect-wedge':
        # A host disconnect leaves the join to the watchdog.
        body = body.replace('\tbrcmf_wedge_join_not_taken(cfg, ifp->vif);\n', '', 1)
    elif args.mutation == 'drop-link-down-wedge':
        # A link that went down still has a join the watchdog may report.
        body = body.replace('\tbrcmf_wedge_join_not_taken(cfg, vif);\n', '', 1)
    elif args.mutation == 'drop-worker-carrier-guard':
        body = body.replace('if (!ifp || !ifp->ndev || !netif_carrier_ok(ifp->ndev))',
                            'if (false)', 1)

    if args.mutation and body == original:
        raise SystemExit(f'mutation {args.mutation} no longer matches the driver')

    code = PREFIX.replace('/* STOP_REASONS */', reasons) + body + MAIN

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        src = out / 'controls.c'
        src.write_text(code)
        exe = out / 'controls'
        subprocess.run(['clang', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', str(src), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        receipt = {'exit': res.returncode, 'stdout': res.stdout, 'stderr': res.stderr,
                   'limits': 'Observing host stubs; no firmware, kernel TX locking or hardware timing proof.'}
        (out / 'results.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print(json.dumps(receipt))
        return res.returncode

    if args.out:
        raise SystemExit(run(args.out))
    with tempfile.TemporaryDirectory(prefix='brcmf-disconnect-') as tmp:
        raise SystemExit(run(Path(tmp)))


if __name__ == '__main__':
    main()
