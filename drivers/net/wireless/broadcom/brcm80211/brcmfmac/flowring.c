// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */


#include <linux/bitmap.h>
#include <linux/types.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <brcmu_utils.h>

#include "core.h"
#include "debug.h"
#include "bus.h"
#include "proto.h"
#include "flowring.h"
#include "msgbuf.h"
#include "common.h"


#define BRCMF_FLOWRING_HIGH		1024
#define BRCMF_FLOWRING_LOW		(BRCMF_FLOWRING_HIGH - 256)

#define BRCMF_FLOWRING_HASH_AP(da, fifo, ifidx) (da[5] * 2 + fifo + ifidx * 16)
#define BRCMF_FLOWRING_HASH_STA(fifo, ifidx) (fifo + ifidx * 16)

static const u8 brcmf_flowring_prio2fifo[] = {
	0,
	1,
	1,
	0,
	2,
	2,
	3,
	3
};

static const u8 ALLFFMAC[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };


static bool
brcmf_flowring_is_tdls_mac(struct brcmf_flowring *flow, u8 mac[ETH_ALEN])
{
	struct brcmf_flowring_tdls_entry *search;

	lockdep_assert_held(&flow->block_lock);
	search = flow->tdls_entry;

	while (search) {
		if (memcmp(search->mac, mac, ETH_ALEN) == 0)
			return true;
		search = search->next;
	}

	return false;
}

static u8 brcmf_flowring_ifidx_get_locked(struct brcmf_flowring *flow,
					  u16 flowid)
{
	struct brcmf_flowring_ring *ring;

	lockdep_assert_held(&flow->block_lock);
	if (flowid >= flow->nrofrings)
		return BRCMF_FLOWRING_INVALID_IFIDX;

	ring = flow->rings[flowid];
	if (!ring)
		return BRCMF_FLOWRING_INVALID_IFIDX;

	return flow->hash[ring->hash_id].ifidx;
}

u32 brcmf_flowring_lookup(struct brcmf_flowring *flow, u8 da[ETH_ALEN],
			  u8 prio, u8 ifidx)
{
	struct brcmf_flowring_hash *hash;
	unsigned long flags;
	u16 hash_idx;
	u32 flowid = BRCMF_FLOWRING_INVALID_ID;
	u32 i;
	bool sta;
	u8 fifo;
	u8 *mac;

	if (ifidx >= BRCMF_MAX_IFS || prio >= ARRAY_SIZE(brcmf_flowring_prio2fifo))
		return BRCMF_FLOWRING_INVALID_ID;

	fifo = brcmf_flowring_prio2fifo[prio];
	spin_lock_irqsave(&flow->block_lock, flags);
	sta = flow->addr_mode[ifidx] == ADDR_INDIRECT;
	mac = da;
	if (!sta && is_multicast_ether_addr(da)) {
		mac = (u8 *)ALLFFMAC;
		fifo = 0;
	}
	if (sta && flow->tdls_active && brcmf_flowring_is_tdls_mac(flow, da))
		sta = false;
	if (sta)
		mac = (u8 *)ALLFFMAC;

	hash_idx = sta ? BRCMF_FLOWRING_HASH_STA(fifo, ifidx) :
			 BRCMF_FLOWRING_HASH_AP(mac, fifo, ifidx);
	hash_idx &= BRCMF_FLOWRING_HASHSIZE - 1;
	hash = flow->hash;
	for (i = 0; i < BRCMF_FLOWRING_HASHSIZE; i++) {
		if (memcmp(hash[hash_idx].mac, mac, ETH_ALEN) == 0 &&
		    hash[hash_idx].fifo == fifo &&
		    hash[hash_idx].ifidx == ifidx) {
			if (hash[hash_idx].flowid < flow->nrofrings &&
			    flow->rings[hash[hash_idx].flowid])
				flowid = hash[hash_idx].flowid;
			break;
		}
		hash_idx++;
		hash_idx &= BRCMF_FLOWRING_HASHSIZE - 1;
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	return flowid;
}

u32 brcmf_flowring_create(struct brcmf_flowring *flow, u8 da[ETH_ALEN],
			  u8 prio, u8 ifidx)
{
	struct brcmf_flowring_ring *ring;
	struct brcmf_flowring_hash *hash;
	unsigned long flags;
	u16 hash_idx;
	u16 free_idx = 0;
	u32 i;
	bool found = false;
	u8 fifo;
	bool sta;
	u8 *mac;

	if (ifidx >= BRCMF_MAX_IFS || prio >= ARRAY_SIZE(brcmf_flowring_prio2fifo))
		return BRCMF_FLOWRING_INVALID_ID;

	ring = kzalloc_obj(*ring, GFP_ATOMIC);
	if (!ring)
		return BRCMF_FLOWRING_INVALID_ID;

	fifo = brcmf_flowring_prio2fifo[prio];
	spin_lock_irqsave(&flow->block_lock, flags);
	sta = flow->addr_mode[ifidx] == ADDR_INDIRECT;
	mac = da;
	if (!sta && is_multicast_ether_addr(da)) {
		mac = (u8 *)ALLFFMAC;
		fifo = 0;
	}
	if (sta && flow->tdls_active && brcmf_flowring_is_tdls_mac(flow, da))
		sta = false;
	if (sta)
		mac = (u8 *)ALLFFMAC;

	hash_idx = sta ? BRCMF_FLOWRING_HASH_STA(fifo, ifidx) :
			 BRCMF_FLOWRING_HASH_AP(mac, fifo, ifidx);
	hash_idx &= BRCMF_FLOWRING_HASHSIZE - 1;
	hash = flow->hash;
	for (i = 0; i < BRCMF_FLOWRING_HASHSIZE; i++) {
		if (memcmp(hash[hash_idx].mac, mac, ETH_ALEN) == 0 &&
		    hash[hash_idx].fifo == fifo &&
		    hash[hash_idx].ifidx == ifidx) {
			spin_unlock_irqrestore(&flow->block_lock, flags);
			kfree(ring);
			return BRCMF_FLOWRING_INVALID_ID;
		}
		if (!found &&
		    hash[hash_idx].ifidx == BRCMF_FLOWRING_INVALID_IFIDX &&
		    is_zero_ether_addr(hash[hash_idx].mac)) {
			free_idx = hash_idx;
			found = true;
		}
		hash_idx++;
		hash_idx &= BRCMF_FLOWRING_HASHSIZE - 1;
	}
	if (found) {
		for (i = 0; i < flow->nrofrings; i++) {
			if (!flow->rings[i] &&
			    !test_bit(i, flow->quarantined))
				break;
		}
		if (i < flow->nrofrings) {
			ring->hash_id = free_idx;
			ring->status = RING_CLOSED;
			skb_queue_head_init(&ring->skblist);
			flow->rings[i] = ring;

			memcpy(hash[free_idx].mac, mac, ETH_ALEN);
			hash[free_idx].fifo = fifo;
			hash[free_idx].ifidx = ifidx;
			hash[free_idx].flowid = i;

			spin_unlock_irqrestore(&flow->block_lock, flags);
			return i;
		}
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);
	kfree(ring);

	return BRCMF_FLOWRING_INVALID_ID;
}

u8 brcmf_flowring_tid(struct brcmf_flowring *flow, u16 flowid)
{
	struct brcmf_flowring_ring *ring;
	unsigned long flags;
	u8 tid = BRCMF_FLOWRING_INVALID_TID;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid < flow->nrofrings) {
		ring = flow->rings[flowid];
		if (ring && ring->status != RING_CLOSING)
			tid = flow->hash[ring->hash_id].fifo;
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	return tid;
}

static void brcmf_flowring_block_locked(struct brcmf_flowring *flow, u16 flowid,
					bool blocked)
{
	struct brcmf_flowring_ring *ring;
	struct brcmf_bus *bus_if;
	struct brcmf_pub *drvr;
	struct brcmf_if *ifp;
	bool currently_blocked;
	int i;
	u8 ifidx;

	lockdep_assert_held(&flow->block_lock);
	if (flowid >= flow->nrofrings)
		return;

	ring = flow->rings[flowid];
	if (!ring || ring->blocked == blocked)
		return;

	ifidx = brcmf_flowring_ifidx_get_locked(flow, flowid);

	currently_blocked = false;
	for (i = 0; i < flow->nrofrings; i++) {
		if (flow->rings[i] && i != flowid) {
			ring = flow->rings[i];
			if (ring->status != RING_CLOSING &&
			    brcmf_flowring_ifidx_get_locked(flow, i) == ifidx) {
				if (ring->blocked) {
					currently_blocked = true;
					break;
				}
			}
		}
	}
	flow->rings[flowid]->blocked = blocked;
	if (currently_blocked)
		return;

	bus_if = dev_get_drvdata(flow->dev);
	drvr = bus_if->drvr;
	ifp = brcmf_get_ifp(drvr, ifidx);
	brcmf_txflowblock_if(ifp, BRCMF_NETIF_STOP_REASON_FLOW, blocked);
}

static void brcmf_flowring_delete_common(struct brcmf_flowring *flow,
					 u16 flowid, bool quarantine)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(flow->dev);
	struct brcmf_flowring_ring *ring;
	struct brcmf_if *ifp;
	struct sk_buff_head skblist;
	struct sk_buff *skb;
	unsigned long flags;
	u16 hash_idx;
	u8 ifidx;

	__skb_queue_head_init(&skblist);

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid >= flow->nrofrings) {
		spin_unlock_irqrestore(&flow->block_lock, flags);
		return;
	}

	if (quarantine)
		__set_bit(flowid, flow->quarantined);

	ring = flow->rings[flowid];
	if (!ring) {
		spin_unlock_irqrestore(&flow->block_lock, flags);
		return;
	}

	ifidx = brcmf_flowring_ifidx_get_locked(flow, flowid);
	brcmf_flowring_block_locked(flow, flowid, false);
	hash_idx = ring->hash_id;
	flow->hash[hash_idx].ifidx = BRCMF_FLOWRING_INVALID_IFIDX;
	eth_zero_addr(flow->hash[hash_idx].mac);
	flow->rings[flowid] = NULL;
	spin_lock(&ring->skblist.lock);
	skb_queue_splice_init(&ring->skblist, &skblist);
	spin_unlock(&ring->skblist.lock);
	spin_unlock_irqrestore(&flow->block_lock, flags);

	ifp = brcmf_get_ifp(bus_if->drvr, ifidx);
	while ((skb = __skb_dequeue(&skblist)))
		brcmf_txfinalize(ifp, skb, false);

	kfree(ring);
}

void brcmf_flowring_delete(struct brcmf_flowring *flow, u16 flowid)
{
	brcmf_flowring_delete_common(flow, flowid, false);
}

void brcmf_flowring_quarantine(struct brcmf_flowring *flow, u16 flowid)
{
	brcmf_flowring_delete_common(flow, flowid, true);
}

void brcmf_flowring_unquarantine(struct brcmf_flowring *flow, u16 flowid)
{
	unsigned long flags;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid < flow->nrofrings)
		__clear_bit(flowid, flow->quarantined);
	spin_unlock_irqrestore(&flow->block_lock, flags);
}

u32 brcmf_flowring_enqueue(struct brcmf_flowring *flow, u16 flowid,
			   struct sk_buff *skb)
{
	struct brcmf_flowring_ring *ring;
	unsigned long flags;
	u32 qlen;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid >= flow->nrofrings) {
		spin_unlock_irqrestore(&flow->block_lock, flags);
		return 0;
	}

	ring = flow->rings[flowid];
	if (!ring || ring->status == RING_CLOSING) {
		spin_unlock_irqrestore(&flow->block_lock, flags);
		return 0;
	}

	skb_queue_tail(&ring->skblist, skb);
	qlen = skb_queue_len(&ring->skblist);

	if (!ring->blocked && qlen > BRCMF_FLOWRING_HIGH) {
		brcmf_flowring_block_locked(flow, flowid, true);
		brcmf_dbg(MSGBUF, "Flowcontrol: BLOCK for ring %d\n", flowid);
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	return qlen;
}

struct sk_buff *brcmf_flowring_dequeue(struct brcmf_flowring *flow, u16 flowid)
{
	struct brcmf_flowring_ring *ring;
	struct sk_buff *skb = NULL;
	unsigned long flags;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid >= flow->nrofrings)
		goto unlock;

	ring = flow->rings[flowid];
	if (!ring || ring->status != RING_OPEN)
		goto unlock;

	skb = skb_dequeue(&ring->skblist);

	if (ring->blocked && skb_queue_len(&ring->skblist) < BRCMF_FLOWRING_LOW) {
		brcmf_flowring_block_locked(flow, flowid, false);
		brcmf_dbg(MSGBUF, "Flowcontrol: OPEN for ring %d\n", flowid);
	}

unlock:
	spin_unlock_irqrestore(&flow->block_lock, flags);
	return skb;
}

void brcmf_flowring_reinsert(struct brcmf_flowring *flow, u16 flowid,
			     struct sk_buff *skb)
{
	struct brcmf_bus *bus_if;
	struct brcmf_flowring_ring *ring;
	struct brcmf_if *ifp = NULL;
	unsigned long flags;
	bool reinserted = false;
	u8 ifidx = BRCMF_FLOWRING_INVALID_IFIDX;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid < flow->nrofrings) {
		ring = flow->rings[flowid];
		if (ring && ring->status != RING_CLOSING) {
			skb_queue_head(&ring->skblist, skb);
			reinserted = true;
		} else if (ring) {
			ifidx = brcmf_flowring_ifidx_get_locked(flow, flowid);
		}
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	if (!reinserted) {
		if (ifidx != BRCMF_FLOWRING_INVALID_IFIDX && flow->dev) {
			bus_if = dev_get_drvdata(flow->dev);
			if (bus_if && bus_if->drvr)
				ifp = brcmf_get_ifp(bus_if->drvr, ifidx);
		}
		brcmf_txfinalize(ifp, skb, false);
	}
}

u32 brcmf_flowring_qlen(struct brcmf_flowring *flow, u16 flowid)
{
	struct brcmf_flowring_ring *ring;
	unsigned long flags;
	u32 qlen = 0;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid < flow->nrofrings) {
		ring = flow->rings[flowid];
		if (ring && ring->status == RING_OPEN)
			qlen = skb_queue_len(&ring->skblist);
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	return qlen;
}

void brcmf_flowring_open(struct brcmf_flowring *flow, u16 flowid)
{
	struct brcmf_flowring_ring *ring;
	unsigned long flags;
	bool found = false;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid < flow->nrofrings) {
		ring = flow->rings[flowid];
		if (ring) {
			found = true;
			if (ring->status == RING_CLOSED)
				ring->status = RING_OPEN;
		}
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	if (!found)
		brcmf_err("Ring NULL, for flowid %d\n", flowid);
}

bool brcmf_flowring_set_closing(struct brcmf_flowring *flow, u16 flowid)
{
	struct brcmf_flowring_ring *ring;
	unsigned long flags;
	bool present = false;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid < flow->nrofrings) {
		ring = flow->rings[flowid];
		if (ring) {
			ring->status = RING_CLOSING;
			present = true;
		}
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	return present;
}

u8 brcmf_flowring_ifidx_get(struct brcmf_flowring *flow, u16 flowid)
{
	unsigned long flags;
	u8 ifidx;

	spin_lock_irqsave(&flow->block_lock, flags);
	ifidx = brcmf_flowring_ifidx_get_locked(flow, flowid);
	spin_unlock_irqrestore(&flow->block_lock, flags);

	return ifidx;
}


struct brcmf_flowring *brcmf_flowring_attach(struct device *dev, u16 nrofrings)
{
	struct brcmf_flowring *flow;
	u32 i;

	flow = kzalloc_flex(*flow, rings, nrofrings);
	if (!flow)
		return NULL;

	flow->quarantined = bitmap_zalloc(nrofrings, GFP_KERNEL);
	if (!flow->quarantined) {
		kfree(flow);
		return NULL;
	}

	flow->nrofrings = nrofrings;
	flow->dev = dev;
	spin_lock_init(&flow->block_lock);
	for (i = 0; i < ARRAY_SIZE(flow->addr_mode); i++)
		flow->addr_mode[i] = ADDR_INDIRECT;
	for (i = 0; i < ARRAY_SIZE(flow->hash); i++)
		flow->hash[i].ifidx = BRCMF_FLOWRING_INVALID_IFIDX;

	return flow;
}


void brcmf_flowring_detach(struct brcmf_flowring *flow)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(flow->dev);
	struct brcmf_pub *drvr = bus_if->drvr;
	struct brcmf_flowring_tdls_entry *search;
	struct brcmf_flowring_tdls_entry *remove;
	unsigned long flags;
	bool present;
	u16 flowid;

	for (flowid = 0; flowid < flow->nrofrings; flowid++) {
		spin_lock_irqsave(&flow->block_lock, flags);
		present = flow->rings[flowid];
		spin_unlock_irqrestore(&flow->block_lock, flags);
		if (present)
			brcmf_msgbuf_delete_flowring(drvr, flowid);
	}

	spin_lock_irqsave(&flow->block_lock, flags);
	search = flow->tdls_entry;
	flow->tdls_entry = NULL;
	flow->tdls_active = false;
	spin_unlock_irqrestore(&flow->block_lock, flags);
	while (search) {
		remove = search;
		search = search->next;
		kfree(remove);
	}
	bitmap_free(flow->quarantined);
	kfree(flow);
}

/*
 * Delete rings of an interface, or only those to @peer. When @include_closed
 * is set, also delete RING_CLOSED rings so mode changes and peer disconnects
 * do not leave pending rings awaiting CREATE_CMPLT. Deleting a ring sleeps,
 * and meanwhile another caller can delete the next one or its id can be
 * reused. So look at each hash entry only when its turn comes.
 */
static void brcmf_flowring_delete_rings(struct brcmf_flowring *flow, int ifidx,
					const u8 *peer, bool include_closed)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(flow->dev);
	struct brcmf_flowring_hash *hash;
	struct brcmf_flowring_ring *ring;
	unsigned long flags;
	u16 flowid;
	bool match;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(flow->hash); i++) {
		hash = &flow->hash[i];
		spin_lock_irqsave(&flow->block_lock, flags);
		flowid = hash->flowid;
		ring = flowid < flow->nrofrings ? flow->rings[flowid] : NULL;
		match = hash->ifidx == ifidx &&
			(!peer || !memcmp(hash->mac, peer, ETH_ALEN)) &&
			ring &&
			(include_closed ? ring->status != RING_CLOSING :
					  ring->status == RING_OPEN);
		spin_unlock_irqrestore(&flow->block_lock, flags);
		if (match)
			brcmf_msgbuf_delete_flowring(bus_if->drvr, flowid);
	}
}

void brcmf_flowring_configure_addr_mode(struct brcmf_flowring *flow, int ifidx,
					enum proto_addr_mode addr_mode)
{
	unsigned long flags;

	if (ifidx < 0 || ifidx >= BRCMF_MAX_IFS)
		return;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flow->addr_mode[ifidx] == addr_mode) {
		spin_unlock_irqrestore(&flow->block_lock, flags);
		return;
	}
	flow->addr_mode[ifidx] = addr_mode;
	spin_unlock_irqrestore(&flow->block_lock, flags);

	brcmf_flowring_delete_rings(flow, ifidx, NULL, true);
}

void brcmf_flowring_delete_peer(struct brcmf_flowring *flow, int ifidx,
				u8 peer[ETH_ALEN])
{
	struct brcmf_flowring_tdls_entry *prev;
	struct brcmf_flowring_tdls_entry *search;
	unsigned long flags;
	bool sta;

	if (ifidx < 0 || ifidx >= BRCMF_MAX_IFS)
		return;

	spin_lock_irqsave(&flow->block_lock, flags);
	sta = flow->addr_mode[ifidx] == ADDR_INDIRECT;

	search = flow->tdls_entry;
	prev = NULL;
	while (search) {
		if (memcmp(search->mac, peer, ETH_ALEN) == 0) {
			sta = false;
			break;
		}
		prev = search;
		search = search->next;
	}

	if (search) {
		if (prev)
			prev->next = search->next;
		else
			flow->tdls_entry = search->next;
		if (!flow->tdls_entry)
			flow->tdls_active = false;
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	kfree(search);

	brcmf_flowring_delete_rings(flow, ifidx, sta ? NULL : peer, true);
}

void brcmf_flowring_add_tdls_peer(struct brcmf_flowring *flow, int ifidx,
				  u8 peer[ETH_ALEN])
{
	struct brcmf_flowring_tdls_entry *tdls_entry;
	struct brcmf_flowring_tdls_entry *search;
	unsigned long flags;

	tdls_entry = kzalloc_obj(*tdls_entry, GFP_ATOMIC);
	if (!tdls_entry)
		return;

	memcpy(tdls_entry->mac, peer, ETH_ALEN);
	tdls_entry->next = NULL;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (!flow->tdls_entry) {
		flow->tdls_entry = tdls_entry;
	} else {
		search = flow->tdls_entry;
		if (memcmp(search->mac, peer, ETH_ALEN) == 0)
			goto free_entry;
		while (search->next) {
			search = search->next;
			if (memcmp(search->mac, peer, ETH_ALEN) == 0)
				goto free_entry;
		}
		search->next = tdls_entry;
	}

	flow->tdls_active = true;
	spin_unlock_irqrestore(&flow->block_lock, flags);
	return;

free_entry:
	spin_unlock_irqrestore(&flow->block_lock, flags);
	kfree(tdls_entry);
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && !defined(MODULE)
#include <kunit/platform_device.h>
#include <kunit/test.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <net/cfg80211.h>
#include "commonring.h"

struct brcmf_flowring_kunit_env {
	struct platform_device *pdev;
	struct brcmf_bus bus_if;
	struct brcmf_bus_msgbuf if_msgbuf;
	struct brcmf_proto proto;
	struct brcmf_pub drvr;
	struct brcmf_if ifp;
	struct net_device *ndev;
	struct wiphy wiphy;
	struct brcmf_commonring common_rings[BRCMF_NROF_COMMON_MSGRINGS];
	struct brcmf_commonring flow_rings[2];
	struct brcmf_commonring *flowring_ptrs[2];
};

static struct sk_buff *brcmf_flowring_kunit_eth_skb(struct kunit *test,
						    const u8 da[ETH_ALEN],
						    __be16 proto, u32 prio)
{
	struct sk_buff *skb;
	struct ethhdr *eh;

	skb = alloc_skb(ETH_HLEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	eh = skb_put_zero(skb, ETH_HLEN);
	ether_addr_copy(eh->h_dest, da);
	eh->h_proto = proto;
	skb->priority = prio;
	return skb;
}

static struct brcmf_flowring_kunit_env *
brcmf_flowring_kunit_setup(struct kunit *test)
{
	struct brcmf_flowring_kunit_env *env;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);

	env->pdev = kunit_platform_device_alloc(test, "brcmf-flowring-kunit",
						PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, env->pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, env->pdev), 0);
	KUNIT_ASSERT_EQ(test,
			dma_coerce_mask_and_coherent(&env->pdev->dev,
						     DMA_BIT_MASK(64)),
			0);

	env->ndev = alloc_netdev(0, "wlan%d", NET_NAME_ENUM, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, env->ndev);

	env->bus_if.dev = &env->pdev->dev;
	env->bus_if.drvr = &env->drvr;
	env->bus_if.msgbuf = &env->if_msgbuf;
	env->bus_if.state = BRCMF_BUS_DOWN;
	env->drvr.bus_if = &env->bus_if;
	env->drvr.proto = &env->proto;
	env->drvr.wiphy = &env->wiphy;
	env->drvr.iflist[0] = &env->ifp;
	env->drvr.if2bss[0] = 0;
	env->ifp.drvr = &env->drvr;
	env->ifp.ndev = env->ndev;
	env->ifp.ifidx = 0;
	env->ifp.bsscfgidx = 0;
	spin_lock_init(&env->ifp.netif_stop_lock);
	init_waitqueue_head(&env->ifp.pend_8021x_wait);
	dev_set_drvdata(&env->pdev->dev, &env->bus_if);

	return env;
}

static int brcmf_flowring_kunit_bell(void *ctx)
{
	return 0;
}

static netdev_tx_t brcmf_flowring_kunit_xmit(struct sk_buff *skb,
					     struct net_device *ndev)
{
	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops brcmf_flowring_kunit_netdev_ops = {
	.ndo_start_xmit = brcmf_flowring_kunit_xmit,
};

static void brcmf_flowring_block_respects_closed_ring_test(struct kunit *test)
{
	struct brcmf_flowring_kunit_env *env = brcmf_flowring_kunit_setup(test);
	struct brcmf_flowring *flow;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x10 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x11 };
	struct sk_buff *skb;
	unsigned int i;

	env->ndev->netdev_ops = &brcmf_flowring_kunit_netdev_ops;
	eth_hw_addr_random(env->ndev);
	KUNIT_ASSERT_EQ(test, register_netdev(env->ndev), 0);

	flow = brcmf_flowring_attach(&env->pdev->dev, 4);
	KUNIT_ASSERT_NOT_NULL(test, flow);
	flow->addr_mode[0] = ADDR_DIRECT;

	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	brcmf_flowring_open(flow, 0);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac1, 0, 0), 1U);
	KUNIT_ASSERT_EQ(test, flow->rings[1]->status, RING_CLOSED);

	for (i = 0; i <= BRCMF_FLOWRING_HIGH; i++) {
		skb = brcmf_flowring_kunit_eth_skb(test, mac0,
						   htons(ETH_P_IP), 0);
		KUNIT_ASSERT_NE(test, brcmf_flowring_enqueue(flow, 0, skb), 0U);
	}
	KUNIT_EXPECT_TRUE(test, flow->rings[0]->blocked);
	KUNIT_EXPECT_NE(test,
			env->ifp.netif_stop & BRCMF_NETIF_STOP_REASON_FLOW, 0U);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(env->ndev));

	for (i = 0; i <= BRCMF_FLOWRING_HIGH; i++) {
		skb = brcmf_flowring_kunit_eth_skb(test, mac1,
						   htons(ETH_P_IP), 0);
		KUNIT_ASSERT_NE(test, brcmf_flowring_enqueue(flow, 1, skb), 0U);
	}
	KUNIT_EXPECT_TRUE(test, flow->rings[1]->blocked);

	/*
	 * Draining open ring 0 below LOW must clear ring 0's blocked bit but
	 * keep the netdev flow-stopped while RING_CLOSED ring 1 is blocked.
	 */
	while (flow->rings[0]->blocked) {
		skb = brcmf_flowring_dequeue(flow, 0);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		brcmu_pkt_buf_free_skb(skb);
	}
	KUNIT_EXPECT_FALSE(test, flow->rings[0]->blocked);
	KUNIT_EXPECT_NE(test,
			env->ifp.netif_stop & BRCMF_NETIF_STOP_REASON_FLOW, 0U);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(env->ndev));

	/* Deleting the blocked RING_CLOSED ring unblocks the netdev queue. */
	brcmf_flowring_delete(flow, 1);
	KUNIT_EXPECT_EQ(test,
			env->ifp.netif_stop & BRCMF_NETIF_STOP_REASON_FLOW, 0U);
	KUNIT_EXPECT_FALSE(test, netif_queue_stopped(env->ndev));

	brcmf_flowring_delete(flow, 0);
	brcmf_flowring_detach(flow);
	unregister_netdev(env->ndev);
	free_netdev(env->ndev);
}

static void brcmf_flowring_reinsert_rejects_closing_test(struct kunit *test)
{
	struct brcmf_flowring_kunit_env *env = brcmf_flowring_kunit_setup(test);
	struct brcmf_flowring *flow;
	u8 mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x20 };
	struct sk_buff *skb1, *skb2;

	flow = brcmf_flowring_attach(&env->pdev->dev, 2);
	KUNIT_ASSERT_NOT_NULL(test, flow);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac, 0, 0), 0U);
	brcmf_flowring_open(flow, 0);

	skb1 = brcmf_flowring_kunit_eth_skb(test, mac, htons(ETH_P_IP), 0);
	brcmf_flowring_reinsert(flow, 0, skb1);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_qlen(flow, 0), 1U);
	KUNIT_EXPECT_EQ(test, env->ndev->stats.tx_errors, 0UL);

	/* Reinsert on RING_CLOSING must not requeue and must finalize via ifp. */
	KUNIT_ASSERT_TRUE(test, brcmf_flowring_set_closing(flow, 0));
	atomic_set(&env->ifp.pend_8021x_cnt, 1);
	skb2 = brcmf_flowring_kunit_eth_skb(test, mac, htons(ETH_P_PAE), 0);
	brcmf_flowring_reinsert(flow, 0, skb2);
	KUNIT_EXPECT_EQ(test, skb_queue_len(&flow->rings[0]->skblist), 1U);
	KUNIT_EXPECT_EQ(test, env->ndev->stats.tx_errors, 1UL);
	KUNIT_EXPECT_EQ(test, atomic_read(&env->ifp.pend_8021x_cnt), 0);

	brcmf_flowring_delete(flow, 0);
	KUNIT_EXPECT_EQ(test, env->ndev->stats.tx_errors, 2UL);
	brcmf_flowring_detach(flow);
	free_netdev(env->ndev);
}

static void brcmf_flowring_addr_mode_deletes_closed_rings_test(struct kunit *test)
{
	struct brcmf_flowring_kunit_env *env = brcmf_flowring_kunit_setup(test);
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x31 };
	u8 mac2[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x32 };
	u8 mac3[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x33 };
	struct sk_buff *skb1, *skb_full, *skb2, *skb3;
	void *ring_buf;
	unsigned int i;

	for (i = 0; i < BRCMF_NROF_COMMON_MSGRINGS; i++) {
		u16 depth = i == BRCMF_H2D_MSGRING_CONTROL_SUBMIT ? 32 : 4;
		u16 item_len = 48;

		ring_buf = kunit_kzalloc(test, depth * item_len, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, ring_buf);
		brcmf_commonring_config(&env->common_rings[i], depth, item_len,
					ring_buf);
		brcmf_commonring_register_cb(&env->common_rings[i],
					     brcmf_flowring_kunit_bell,
					     NULL, NULL, NULL, NULL, env);
		env->if_msgbuf.commonrings[i] = &env->common_rings[i];
	}
	env->flowring_ptrs[0] = &env->flow_rings[0];
	env->if_msgbuf.flowrings = env->flowring_ptrs;
	env->if_msgbuf.max_flowrings = 1;
	env->if_msgbuf.max_rxbufpost = 1;

	KUNIT_ASSERT_EQ(test, brcmf_proto_msgbuf_attach(&env->drvr), 0);
	/* Keep newly created flowring in RING_CLOSED deterministically. */
	brcmf_msgbuf_suspend(&env->drvr);

	skb1 = brcmf_flowring_kunit_eth_skb(test, mac1, htons(ETH_P_IP), 0);
	KUNIT_ASSERT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb1), 0);

	/* Slot 0 is occupied by the RING_CLOSED STA ring. */
	skb_full = brcmf_flowring_kunit_eth_skb(test, mac1, htons(ETH_P_IP), 6);
	KUNIT_EXPECT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb_full),
			-ENOMEM);
	brcmu_pkt_buf_free_skb(skb_full);

	/* Switching addr_mode must delete the RING_CLOSED ring and free slot 0. */
	env->drvr.proto->configure_addr_mode(&env->drvr, 0, ADDR_DIRECT);
	KUNIT_EXPECT_EQ(test, env->ndev->stats.tx_errors, 1UL);

	/* Slot 0 is free again and now hashes by destination MAC (ADDR_DIRECT). */
	skb2 = brcmf_flowring_kunit_eth_skb(test, mac2, htons(ETH_P_IP), 0);
	KUNIT_EXPECT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb2), 0);
	skb3 = brcmf_flowring_kunit_eth_skb(test, mac3, htons(ETH_P_IP), 0);
	KUNIT_EXPECT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb3),
			-ENOMEM);
	brcmu_pkt_buf_free_skb(skb3);

	brcmf_proto_msgbuf_detach(&env->drvr);
	free_netdev(env->ndev);
}

static void brcmf_flowring_kunit_setup_msgbuf(struct kunit *test,
					      struct brcmf_flowring_kunit_env *env,
					      u16 max_flowrings)
{
	void *ring_buf;
	unsigned int i;

	for (i = 0; i < BRCMF_NROF_COMMON_MSGRINGS; i++) {
		u16 depth = i == BRCMF_H2D_MSGRING_CONTROL_SUBMIT ? 32 : 4;
		u16 item_len = 48;

		ring_buf = kunit_kzalloc(test, depth * item_len, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, ring_buf);
		brcmf_commonring_config(&env->common_rings[i], depth, item_len,
					ring_buf);
		brcmf_commonring_register_cb(&env->common_rings[i],
					     brcmf_flowring_kunit_bell,
					     NULL, NULL, NULL, NULL, env);
		env->if_msgbuf.commonrings[i] = &env->common_rings[i];
	}
	for (i = 0; i < max_flowrings; i++)
		env->flowring_ptrs[i] = &env->flow_rings[i];
	env->if_msgbuf.flowrings = env->flowring_ptrs;
	env->if_msgbuf.max_flowrings = max_flowrings;
	env->if_msgbuf.max_rxbufpost = 1;

	KUNIT_ASSERT_EQ(test, brcmf_proto_msgbuf_attach(&env->drvr), 0);
	/* Keep newly created flowrings in RING_CLOSED deterministically. */
	brcmf_msgbuf_suspend(&env->drvr);
}

static void brcmf_flowring_tdls_sta_hash_isolation_test(struct kunit *test)
{
	struct brcmf_flowring_kunit_env *env = brcmf_flowring_kunit_setup(test);
	struct brcmf_flowring *flow;
	u8 tdls_collide[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x00 };
	u8 gw_mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x41 };
	u8 other_mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x42 };
	u8 promo_mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x43 };
	u32 tdls_id, sta_id, sta2_id, promo_tdls_id;

	flow = brcmf_flowring_attach(&env->pdev->dev, 8);
	KUNIT_ASSERT_NOT_NULL(test, flow);

	/*
	 * TDLS peer with da[5] == 0x00 hashes to the same bucket as STA
	 * indirect traffic on (ifidx=0, fifo=0). Non-TDLS STA lookup/create
	 * must not alias the TDLS ring.
	 */
	brcmf_flowring_add_tdls_peer(flow, 0, tdls_collide);
	tdls_id = brcmf_flowring_create(flow, tdls_collide, 0, 0);
	KUNIT_ASSERT_NE(test, tdls_id, BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_lookup(flow, gw_mac, 0, 0),
			BRCMF_FLOWRING_INVALID_ID);

	sta_id = brcmf_flowring_create(flow, gw_mac, 0, 0);
	KUNIT_ASSERT_NE(test, sta_id, BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_NE(test, sta_id, tdls_id);
	KUNIT_EXPECT_MEMEQ(test, flow->hash[flow->rings[sta_id]->hash_id].mac,
			   ALLFFMAC, ETH_ALEN);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_lookup(flow, tdls_collide, 0, 0),
			tdls_id);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_lookup(flow, gw_mac, 0, 0),
			sta_id);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_lookup(flow, other_mac, 0, 0),
			sta_id);

	/*
	 * Reverse order on ifidx=1: STA ring created from a packet addressed
	 * to promo_mac is keyed by ALLFFMAC, so promoting promo_mac to TDLS
	 * must not reuse the STA ring.
	 */
	sta2_id = brcmf_flowring_create(flow, promo_mac, 0, 1);
	KUNIT_ASSERT_NE(test, sta2_id, BRCMF_FLOWRING_INVALID_ID);
	brcmf_flowring_add_tdls_peer(flow, 1, promo_mac);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_lookup(flow, promo_mac, 0, 1),
			BRCMF_FLOWRING_INVALID_ID);

	promo_tdls_id = brcmf_flowring_create(flow, promo_mac, 0, 1);
	KUNIT_ASSERT_NE(test, promo_tdls_id, BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_NE(test, promo_tdls_id, sta2_id);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_lookup(flow, promo_mac, 0, 1),
			promo_tdls_id);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_lookup(flow, gw_mac, 0, 1),
			sta2_id);

	brcmf_flowring_delete(flow, tdls_id);
	brcmf_flowring_delete(flow, sta_id);
	brcmf_flowring_delete(flow, sta2_id);
	brcmf_flowring_delete(flow, promo_tdls_id);
	brcmf_flowring_detach(flow);
	free_netdev(env->ndev);
}

static void brcmf_flowring_delete_peer_deletes_closed_rings_test(struct kunit *test)
{
	struct brcmf_flowring_kunit_env *env = brcmf_flowring_kunit_setup(test);
	u8 ap_mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x51 };
	u8 tdls_mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x52 };
	u8 gw_mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x53 };
	struct sk_buff *skb1, *skb2, *skb3, *skb4;

	brcmf_flowring_kunit_setup_msgbuf(test, env, 2);

	/* STA disconnect must delete RING_CLOSED rings and finalize queued skbs. */
	skb1 = brcmf_flowring_kunit_eth_skb(test, ap_mac, htons(ETH_P_IP), 0);
	KUNIT_ASSERT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb1), 0);
	env->drvr.proto->delete_peer(&env->drvr, 0, ap_mac);
	KUNIT_EXPECT_EQ(test, env->ndev->stats.tx_errors, 1UL);

	/* TDLS peer delete removes only the RING_CLOSED TDLS ring, keeping STA. */
	env->drvr.proto->add_tdls_peer(&env->drvr, 0, tdls_mac);
	skb2 = brcmf_flowring_kunit_eth_skb(test, gw_mac, htons(ETH_P_IP), 0);
	skb3 = brcmf_flowring_kunit_eth_skb(test, tdls_mac, htons(ETH_P_IP), 0);
	KUNIT_ASSERT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb2), 0);
	KUNIT_ASSERT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb3), 0);

	env->drvr.proto->delete_peer(&env->drvr, 0, tdls_mac);
	KUNIT_EXPECT_EQ(test, env->ndev->stats.tx_errors, 2UL);

	/* One slot was freed by TDLS delete while STA ring still occupies the other. */
	skb4 = brcmf_flowring_kunit_eth_skb(test, gw_mac, htons(ETH_P_IP), 6);
	KUNIT_EXPECT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb4), 0);

	brcmf_proto_msgbuf_detach(&env->drvr);
	free_netdev(env->ndev);
}

struct brcmf_flowring_kunit_addr_mode_ctx {
	struct brcmf_flowring_kunit_env *env;
	struct sk_buff *skb_a;
	struct sk_buff *skb_b;
	bool ran;
	int ret_a;
	int ret_b;
};

static struct brcmf_flowring_kunit_addr_mode_ctx *brcmf_flowring_kunit_am_ctx;

static void brcmf_flowring_kunit_addr_mode_dtor(struct sk_buff *skb)
{
	struct brcmf_flowring_kunit_addr_mode_ctx *ctx =
		brcmf_flowring_kunit_am_ctx;

	if (!ctx || ctx->ran)
		return;
	ctx->ran = true;
	ctx->ret_a = ctx->env->drvr.proto->tx_queue_data(&ctx->env->drvr, 0,
							 ctx->skb_a);
	if (ctx->ret_a)
		brcmu_pkt_buf_free_skb(ctx->skb_a);
	ctx->ret_b = ctx->env->drvr.proto->tx_queue_data(&ctx->env->drvr, 0,
							 ctx->skb_b);
	if (ctx->ret_b)
		brcmu_pkt_buf_free_skb(ctx->skb_b);
}

static void brcmf_flowring_addr_mode_updates_before_delete_test(struct kunit *test)
{
	struct brcmf_flowring_kunit_env *env = brcmf_flowring_kunit_setup(test);
	struct brcmf_flowring_kunit_addr_mode_ctx ctx = { .env = env };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x61 };
	u8 mac_a[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x62 };
	u8 mac_b[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x63 };
	struct sk_buff *skb1;

	brcmf_flowring_kunit_setup_msgbuf(test, env, 1);

	skb1 = brcmf_flowring_kunit_eth_skb(test, mac1, htons(ETH_P_IP), 0);
	ctx.skb_a = brcmf_flowring_kunit_eth_skb(test, mac_a, htons(ETH_P_IP), 0);
	ctx.skb_b = brcmf_flowring_kunit_eth_skb(test, mac_b, htons(ETH_P_IP), 0);
	skb1->destructor = brcmf_flowring_kunit_addr_mode_dtor;
	brcmf_flowring_kunit_am_ctx = &ctx;

	KUNIT_ASSERT_EQ(test,
			env->drvr.proto->tx_queue_data(&env->drvr, 0, skb1), 0);

	/*
	 * Keep commonring uninitialized so brcmf_msgbuf_delete_flowring()
	 * deletes the ring synchronously with IRQs enabled and dev_kfree_skb_any()
	 * invokes skb1->destructor directly inside brcmf_flowring_delete_rings().
	 */
	env->flow_rings[0].inited = false;

	/*
	 * While configure_addr_mode() is deleting slot 0 (finalizing skb1),
	 * addr_mode[0] must already be ADDR_DIRECT so a concurrent TX to mac_a
	 * creates a DIRECT ring and a second TX to mac_b fails with -ENOMEM
	 * instead of aliasing an ADDR_INDIRECT STA ring.
	 */
	env->drvr.proto->configure_addr_mode(&env->drvr, 0, ADDR_DIRECT);
	brcmf_flowring_kunit_am_ctx = NULL;

	KUNIT_EXPECT_TRUE(test, ctx.ran);
	KUNIT_EXPECT_EQ(test, ctx.ret_a, 0);
	KUNIT_EXPECT_EQ(test, ctx.ret_b, -ENOMEM);

	brcmf_proto_msgbuf_detach(&env->drvr);
	free_netdev(env->ndev);
}

static struct kunit_case brcmf_flowring_cases[] = {
	KUNIT_CASE(brcmf_flowring_block_respects_closed_ring_test),
	KUNIT_CASE(brcmf_flowring_reinsert_rejects_closing_test),
	KUNIT_CASE(brcmf_flowring_addr_mode_deletes_closed_rings_test),
	KUNIT_CASE(brcmf_flowring_tdls_sta_hash_isolation_test),
	KUNIT_CASE(brcmf_flowring_delete_peer_deletes_closed_rings_test),
	KUNIT_CASE(brcmf_flowring_addr_mode_updates_before_delete_test),
	{}
};

static struct kunit_suite brcmf_flowring_suite = {
	.name = "brcmfmac-flowring",
	.test_cases = brcmf_flowring_cases,
};

kunit_test_suite(brcmf_flowring_suite);
#endif
