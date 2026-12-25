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

	hash_idx = sta ? BRCMF_FLOWRING_HASH_STA(fifo, ifidx) :
			 BRCMF_FLOWRING_HASH_AP(mac, fifo, ifidx);
	hash_idx &= BRCMF_FLOWRING_HASHSIZE - 1;
	hash = flow->hash;
	for (i = 0; i < BRCMF_FLOWRING_HASHSIZE; i++) {
		if ((sta || memcmp(hash[hash_idx].mac, mac, ETH_ALEN) == 0) &&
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

	hash_idx = sta ? BRCMF_FLOWRING_HASH_STA(fifo, ifidx) :
			 BRCMF_FLOWRING_HASH_AP(mac, fifo, ifidx);
	hash_idx &= BRCMF_FLOWRING_HASHSIZE - 1;
	hash = flow->hash;
	for (i = 0; i < BRCMF_FLOWRING_HASHSIZE; i++) {
		if ((sta || memcmp(hash[hash_idx].mac, mac, ETH_ALEN) == 0) &&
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
			if (ring->status == RING_OPEN &&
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
	struct brcmf_flowring_ring *ring;
	unsigned long flags;
	bool reinserted = false;

	spin_lock_irqsave(&flow->block_lock, flags);
	if (flowid < flow->nrofrings) {
		ring = flow->rings[flowid];
		if (ring) {
			skb_queue_head(&ring->skblist, skb);
			reinserted = true;
		}
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);

	if (!reinserted)
		brcmf_txfinalize(NULL, skb, false);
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
 * Delete the open rings of an interface, or only those to @peer. Deleting a
 * ring sleeps, and meanwhile another caller can delete the next one or its id
 * can be reused. So look at each hash entry only when its turn comes.
 */
static void brcmf_flowring_delete_open(struct brcmf_flowring *flow, int ifidx,
				       const u8 *peer)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(flow->dev);
	struct brcmf_flowring_hash *hash;
	unsigned long flags;
	u16 flowid;
	bool open;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(flow->hash); i++) {
		hash = &flow->hash[i];
		spin_lock_irqsave(&flow->block_lock, flags);
		flowid = hash->flowid;
		open = hash->ifidx == ifidx &&
		       (!peer || !memcmp(hash->mac, peer, ETH_ALEN)) &&
		       flowid < flow->nrofrings && flow->rings[flowid] &&
		       flow->rings[flowid]->status == RING_OPEN;
		spin_unlock_irqrestore(&flow->block_lock, flags);
		if (open)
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
	spin_unlock_irqrestore(&flow->block_lock, flags);

	brcmf_flowring_delete_open(flow, ifidx, NULL);

	spin_lock_irqsave(&flow->block_lock, flags);
	flow->addr_mode[ifidx] = addr_mode;
	spin_unlock_irqrestore(&flow->block_lock, flags);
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

	brcmf_flowring_delete_open(flow, ifidx, sta ? NULL : peer);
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
