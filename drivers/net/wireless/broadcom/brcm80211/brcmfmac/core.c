// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2010 Broadcom Corporation
 */

#include <linux/kernel.h>
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <linux/inetdevice.h>
#include <linux/property.h>
#include <linux/unaligned.h>
#include <net/cfg80211.h>
#include <net/rtnetlink.h>
#include <net/addrconf.h>
#include <net/ieee80211_radiotap.h>
#include <net/ipv6.h>
#include <brcmu_utils.h>
#include <brcmu_wifi.h>

#include "core.h"
#include "bus.h"
#include "fwvid.h"
#include "debug.h"
#include "fwil_types.h"
#include "p2p.h"
#include "pno.h"
#include "cfg80211.h"
#include "btcoex.h"
#include "fwil.h"
#include "feature.h"
#include "proto.h"
#include "pcie.h"
#include "common.h"

#define MAX_WAIT_FOR_8021X_TX			msecs_to_jiffies(950)

#define BRCMF_BSSIDX_INVALID			-1

#define	RXS_PBPRES				BIT(2)

#define	D11_PHY_HDR_LEN				6

/* AWDL data frames on the air are 802.3 + LLC/SNAP (OUI 00:17:f2, protocol
 * 0x0800) + a 4-byte data header, then the real ethertype. The kernel only
 * speaks Ethernet II, so the driver translates at the awdl0 boundary in
 * both directions.
 */
#define BRCMF_AWDL_ENCAP_LEN			16
#define BRCMF_AWDL_DATA_MIN_LEN			(ETH_HLEN + BRCMF_AWDL_ENCAP_LEN)

static const u8 brcmf_awdl_snap[] = { 0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2,
				      0x08, 0x00, 0x03, 0x04 };

struct d11rxhdr_le {
	__le16 RxFrameSize;
	u16 PAD;
	__le16 PhyRxStatus_0;
	__le16 PhyRxStatus_1;
	__le16 PhyRxStatus_2;
	__le16 PhyRxStatus_3;
	__le16 PhyRxStatus_4;
	__le16 PhyRxStatus_5;
	__le16 RxStatus1;
	__le16 RxStatus2;
	__le16 RxTSFTime;
	__le16 RxChan;
	u8 unknown[12];
} __packed;

struct wlc_d11rxhdr {
	struct d11rxhdr_le rxhdr;
	__le32 tsf_l;
	s8 rssi;
	s8 rxpwr0;
	s8 rxpwr1;
	s8 do_rssi_ma;
	s8 rxpwr[4];
} __packed;

char *brcmf_ifname(struct brcmf_if *ifp)
{
	if (!ifp)
		return "<if_null>";

	if (ifp->ndev)
		return ifp->ndev->name;

	return "<if_none>";
}

struct brcmf_if *brcmf_get_ifp(struct brcmf_pub *drvr, int ifidx)
{
	struct brcmf_if *ifp;
	s32 bsscfgidx;

	if (ifidx < 0 || ifidx >= BRCMF_MAX_IFS) {
		bphy_err(drvr, "ifidx %d out of range\n", ifidx);
		return NULL;
	}

	ifp = NULL;
	bsscfgidx = drvr->if2bss[ifidx];
	if (bsscfgidx >= 0)
		ifp = drvr->iflist[bsscfgidx];

	return ifp;
}

int brcmf_configure_arp_nd_offload(struct brcmf_if *ifp, bool enable)
{
	s32 err, ret = 0;
	u32 mode;

	if (enable && brcmf_is_apmode_operating(ifp->drvr->wiphy)) {
		brcmf_dbg(TRACE, "Skip ARP/ND offload enable when soft AP is running\n");
		return 0;
	}

	if (enable)
		mode = BRCMF_ARP_OL_AGENT | BRCMF_ARP_OL_PEER_AUTO_REPLY;
	else
		mode = 0;

	/* Try to set and enable ARP offload feature, this may fail, then it  */
	/* is simply not supported and err 0 will be returned                 */
	err = brcmf_fil_iovar_int_set(ifp, "arp_ol", mode);
	if (err) {
		ret = err;
		brcmf_dbg(TRACE, "failed to set ARP offload mode to 0x%x, err = %d\n",
			  mode, err);
	} else {
		err = brcmf_fil_iovar_int_set(ifp, "arpoe", enable);
		if (err) {
			ret = err;
			brcmf_dbg(TRACE, "failed to configure (%d) ARP offload err = %d\n",
				  enable, err);
		} else {
			brcmf_dbg(TRACE, "successfully configured (%d) ARP offload to 0x%x\n",
				  enable, mode);
		}
	}

	err = brcmf_fil_iovar_int_set(ifp, "ndoe", enable);
	if (err) {
		if (!ret)
			ret = err;
		brcmf_dbg(TRACE, "failed to configure (%d) ND offload err = %d\n",
			  enable, err);
	} else {
		brcmf_dbg(TRACE, "successfully configured (%d) ND offload to 0x%x\n",
			  enable, mode);
	}

	return ret;
}

static char *brcmf_snapshot_multicast_list(struct net_device *ndev,
					   u32 *allmulti, u32 *promisc,
					   u32 *mc_cnt, size_t *buflen_out)
{
	struct netdev_hw_addr *ha;
	char *buf = NULL, *bufp;
	size_t cap = 0, buflen;
	__le32 cnt_le;
	u32 cnt;

	netif_addr_lock_bh(ndev);
	for (;;) {
		cnt = netdev_mc_count(ndev);
		buflen = size_add(sizeof(cnt_le), array_size(cnt, ETH_ALEN));
		if (buflen > U32_MAX) {
			netif_addr_unlock_bh(ndev);
			kfree(buf);
			return NULL;
		}
		if (buf && cap >= buflen)
			break;
		netif_addr_unlock_bh(ndev);
		kfree(buf);
		cap = buflen;
		buf = kmalloc(cap, GFP_KERNEL);
		if (!buf)
			return NULL;
		netif_addr_lock_bh(ndev);
	}

	*allmulti = (ndev->flags & IFF_ALLMULTI) ? true : false;
	*promisc = (ndev->flags & IFF_PROMISC) ? true : false;
	*mc_cnt = cnt;
	*buflen_out = buflen;

	cnt_le = cpu_to_le32(cnt);
	memcpy(buf, &cnt_le, sizeof(cnt_le));
	bufp = buf + sizeof(cnt_le);
	netdev_for_each_mc_addr(ha, ndev) {
		memcpy(bufp, ha->addr, ETH_ALEN);
		bufp += ETH_ALEN;
	}
	netif_addr_unlock_bh(ndev);

	return buf;
}

static void _brcmf_set_multicast_list(struct work_struct *work)
{
	struct brcmf_if *ifp = container_of(work, struct brcmf_if,
					    multicast_work);
	struct brcmf_pub *drvr = ifp->drvr;
	struct net_device *ndev = ifp->ndev;
	u32 cmd_value, promisc, cnt;
	size_t buflen;
	char *buf;
	s32 err;

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d\n", ifp->bsscfgidx);

	buf = brcmf_snapshot_multicast_list(ndev, &cmd_value, &promisc,
					    &cnt, &buflen);
	if (!buf)
		return;

	err = brcmf_fil_iovar_data_set(ifp, "mcast_list", buf, buflen);
	if (err < 0) {
		bphy_err(drvr, "Setting mcast_list failed, %d\n", err);
		cmd_value = cnt ? true : cmd_value;
	}

	kfree(buf);

	/*
	 * Now send the allmulti setting.  This is based on the setting in the
	 * net_device flags, but might be modified above to be turned on if we
	 * were trying to set some addresses and dongle rejected it...
	 */
	err = brcmf_fil_iovar_int_set(ifp, "allmulti", cmd_value);
	if (err < 0)
		bphy_err(drvr, "Setting allmulti failed, %d\n", err);

	/* Finally, pick up the PROMISC flag */
	err = brcmf_fil_cmd_int_set(ifp, BRCMF_C_SET_PROMISC, promisc);
	if (err < 0) {
		/* PROMISC unsupported by firmware of older chips */
		if (err == -EBADE)
			bphy_info_once(drvr, "BRCMF_C_SET_PROMISC unsupported\n");
		else
			bphy_err(drvr, "Setting BRCMF_C_SET_PROMISC failed, err=%d\n",
				 err);
	}
	brcmf_configure_arp_nd_offload(ifp, !promisc);
}

#if IS_ENABLED(CONFIG_IPV6)
static u8 brcmf_ndtable_snapshot(struct brcmf_if *ifp, struct in6_addr *addrs)
{
	unsigned long flags;
	u8 count;

	spin_lock_irqsave(&ifp->ndoffload_lock, flags);
	count = min_t(u8, ifp->ipv6addr_idx, NDOL_MAX_ENTRIES);
	memcpy(addrs, ifp->ipv6_addr_tbl, count * sizeof(*addrs));
	spin_unlock_irqrestore(&ifp->ndoffload_lock, flags);

	return count;
}

static bool brcmf_ndtable_update_addr(struct brcmf_if *ifp,
				      const struct in6_addr *addr,
				      unsigned long action)
{
	struct in6_addr *table = ifp->ipv6_addr_tbl;
	unsigned long flags;
	bool changed = false;
	u8 count, i;

	if (ipv6_addr_any(addr))
		return false;

	spin_lock_irqsave(&ifp->ndoffload_lock, flags);
	count = min_t(u8, ifp->ipv6addr_idx, NDOL_MAX_ENTRIES);
	for (i = 0; i < count; i++)
		if (ipv6_addr_equal(addr, &table[i]))
			break;

	switch (action) {
	case NETDEV_UP:
		if (i == count) {
			if (count < NDOL_MAX_ENTRIES) {
				table[count] = *addr;
				ifp->ipv6addr_idx = count + 1;
			} else {
				memmove(&table[0], &table[1],
					(NDOL_MAX_ENTRIES - 1) * sizeof(*table));
				table[NDOL_MAX_ENTRIES - 1] = *addr;
				ifp->ipv6addr_idx = NDOL_MAX_ENTRIES;
			}
			changed = true;
		}
		break;
	case NETDEV_DOWN:
		if (i < count) {
			if (i < count - 1)
				memmove(&table[i], &table[i + 1],
					(count - 1 - i) * sizeof(*table));
			memset(&table[count - 1], 0, sizeof(table[count - 1]));
			ifp->ipv6addr_idx = count - 1;
			changed = true;
		}
		break;
	default:
		break;
	}
	spin_unlock_irqrestore(&ifp->ndoffload_lock, flags);

	return changed;
}

static void _brcmf_update_ndtable(struct work_struct *work)
{
	struct brcmf_if *ifp = container_of(work, struct brcmf_if,
					    ndoffload_work);
	struct brcmf_pub *drvr = ifp->drvr;
	struct in6_addr addrs[NDOL_MAX_ENTRIES];
	u8 count, i;
	int ret;

	/* clear the table in firmware */
	ret = brcmf_fil_iovar_data_set(ifp, "nd_hostip_clear", NULL, 0);
	if (ret) {
		brcmf_dbg(TRACE, "fail to clear nd ip table err:%d\n", ret);
		return;
	}

	count = brcmf_ndtable_snapshot(ifp, addrs);
	for (i = 0; i < count; i++) {
		ret = brcmf_fil_iovar_data_set(ifp, "nd_hostip",
					       &addrs[i],
					       sizeof(struct in6_addr));
		if (ret)
			bphy_err(drvr, "add nd ip err %d\n", ret);
	}
}
#else
static void _brcmf_update_ndtable(struct work_struct *work)
{
}
#endif

static int brcmf_netdev_set_mac_address(struct net_device *ndev, void *addr)
{
	struct brcmf_if *ifp = netdev_priv(ndev);
	struct sockaddr *sa = (struct sockaddr *)addr;
	int err;

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d\n", ifp->bsscfgidx);

	err = brcmf_c_set_cur_etheraddr(ifp, sa->sa_data);
	if (err >= 0) {
		brcmf_dbg(TRACE, "updated to %pM\n", sa->sa_data);
		memcpy(ifp->mac_addr, sa->sa_data, ETH_ALEN);
		eth_hw_addr_set(ifp->ndev, ifp->mac_addr);
	}
	return err;
}

static void brcmf_netdev_set_multicast_list(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);

	schedule_work(&ifp->multicast_work);
}

/**
 * brcmf_skb_is_iapp - checks if skb is an IAPP packet
 *
 * @skb: skb to check
 */
static bool brcmf_skb_is_iapp(struct sk_buff *skb)
{
	static const u8 iapp_l2_update_packet[6] __aligned(2) = {
		0x00, 0x01, 0xaf, 0x81, 0x01, 0x00,
	};
	unsigned char *eth_data;
#if !defined(CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS)
	const u16 *a, *b;
#endif

	if (skb->len - skb->mac_len != 6 ||
	    !is_multicast_ether_addr(eth_hdr(skb)->h_dest))
		return false;

	eth_data = skb_mac_header(skb) + ETH_HLEN;
#if defined(CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS)
	return !(((*(const u32 *)eth_data) ^ (*(const u32 *)iapp_l2_update_packet)) |
		 ((*(const u16 *)(eth_data + 4)) ^ (*(const u16 *)(iapp_l2_update_packet + 4))));
#else
	a = (const u16 *)eth_data;
	b = (const u16 *)iapp_l2_update_packet;

	return !((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]));
#endif
}

/* Unwrap SNAP + AWDL data header into Ethernet II, in place. skb->data is
 * the 802.3 header. Frames that are not AWDL-encapsulated pass unchanged.
 */
static void brcmf_awdl_decap(struct sk_buff *skb)
{
	const struct ethhdr *eh = (const struct ethhdr *)skb->data;

	if (skb->len < BRCMF_AWDL_DATA_MIN_LEN ||
	    ntohs(eh->h_proto) > ETH_DATA_LEN ||
	    memcmp(skb->data + ETH_HLEN, brcmf_awdl_snap,
		   sizeof(brcmf_awdl_snap)))
		return;

	memmove(skb->data + BRCMF_AWDL_ENCAP_LEN, skb->data, 2 * ETH_ALEN);
	skb_pull(skb, BRCMF_AWDL_ENCAP_LEN);
}

/* Every received data frame passes through here, on the BCDC and the msgbuf
 * (PCIe) paths alike, before the kernel classifies it.
 */
__be16 brcmf_rx_eth_type_trans(struct brcmf_if *ifp, struct sk_buff *skb)
{
	if (ifp->is_awdl)
		brcmf_awdl_decap(skb);
	return eth_type_trans(skb, ifp->ndev);
}

/* Wrap Ethernet II into 802.3 + SNAP + AWDL data header, in place. Frames
 * already carrying a length field (raw AF_PACKET senders that build the
 * encapsulation themselves) pass unchanged. Caller guarantees headroom.
 */
static int brcmf_awdl_encap(struct brcmf_if *ifp, struct sk_buff *skb)
{
	const struct ethhdr *eh = (const struct ethhdr *)skb->data;
	u8 *hdr;

	if (ntohs(eh->h_proto) < ETH_P_802_3_MIN)
		return 0;
	if (skb->len - ETH_HLEN + BRCMF_AWDL_ENCAP_LEN > ETH_DATA_LEN)
		return -EMSGSIZE;

	hdr = skb_push(skb, BRCMF_AWDL_ENCAP_LEN);
	memmove(hdr, hdr + BRCMF_AWDL_ENCAP_LEN, 2 * ETH_ALEN);
	put_unaligned_be16(skb->len - ETH_HLEN, hdr + 2 * ETH_ALEN);
	memcpy(hdr + ETH_HLEN, brcmf_awdl_snap, sizeof(brcmf_awdl_snap));
	put_unaligned_le16(ifp->awdl_tx_seq++,
			   hdr + ETH_HLEN + sizeof(brcmf_awdl_snap));
	hdr[ETH_HLEN + sizeof(brcmf_awdl_snap) + 2] = 0;
	hdr[ETH_HLEN + sizeof(brcmf_awdl_snap) + 3] = 0;
	return 0;
}

static netdev_tx_t brcmf_netdev_start_xmit(struct sk_buff *skb,
					   struct net_device *ndev)
{
	int ret;
	struct brcmf_if *ifp = netdev_priv(ndev);
	struct brcmf_pub *drvr = ifp->drvr;
	struct ethhdr *eh;
	int head_delta;
	unsigned int hdrlen = drvr->hdrlen;
	unsigned int tx_bytes = skb->len;

	brcmf_dbg(DATA, "Enter, bsscfgidx=%d\n", ifp->bsscfgidx);

	/* Can the device send data? */
	if (drvr->bus_if->state != BRCMF_BUS_UP) {
		bphy_err(drvr, "xmit rejected state=%d\n", drvr->bus_if->state);
		netif_stop_queue(ndev);
		dev_kfree_skb(skb);
		ret = -ENODEV;
		goto done;
	}

	/* Some recent Broadcom's firmwares disassociate STA when they receive
	 * an 802.11f ADD frame. This behavior can lead to a local DoS security
	 * issue. Attacker may trigger disassociation of any STA by sending a
	 * proper Ethernet frame to the wireless interface.
	 *
	 * Moreover this feature may break AP interfaces in some specific
	 * setups. This applies e.g. to the bridge with hairpin mode enabled and
	 * IFLA_BRPORT_MCAST_TO_UCAST set. IAPP packet generated by a firmware
	 * will get passed back to the wireless interface and cause immediate
	 * disassociation of a just-connected STA.
	 */
	if (!drvr->settings->iapp && brcmf_skb_is_iapp(skb)) {
		dev_kfree_skb(skb);
		ret = -EINVAL;
		goto done;
	}

	if (ifp->is_awdl)
		hdrlen += BRCMF_AWDL_ENCAP_LEN;

	/* Make sure there's enough writeable headroom */
	if (skb_headroom(skb) < hdrlen || skb_header_cloned(skb)) {
		head_delta = max_t(int, hdrlen - skb_headroom(skb), 0);

		brcmf_dbg(INFO, "%s: %s headroom\n", brcmf_ifname(ifp),
			  head_delta ? "insufficient" : "unmodifiable");
		atomic_inc(&drvr->bus_if->stats.pktcowed);
		ret = pskb_expand_head(skb, ALIGN(head_delta, NET_SKB_PAD), 0,
				       GFP_ATOMIC);
		if (ret < 0) {
			bphy_err(drvr, "%s: failed to expand headroom\n",
				 brcmf_ifname(ifp));
			atomic_inc(&drvr->bus_if->stats.pktcow_failed);
			dev_kfree_skb(skb);
			goto done;
		}
	}

	/* validate length for ether packet and linearize header */
	if (!pskb_may_pull(skb, sizeof(*eh))) {
		ret = -EINVAL;
		dev_kfree_skb(skb);
		goto done;
	}

	eh = (struct ethhdr *)(skb->data);

	if (eh->h_proto == htons(ETH_P_PAE))
		atomic_inc(&ifp->pend_8021x_cnt);

	/* determine the priority */
	if ((skb->priority == 0) || (skb->priority > 7))
		skb->priority = cfg80211_classify8021d(skb, NULL);

	/* set pacing shift for packet aggregation */
	sk_pacing_shift_update(skb->sk, 8);

	if (ifp->is_awdl) {
		ret = brcmf_awdl_encap(ifp, skb);
		if (ret) {
			brcmf_txfinalize(ifp, skb, false);
			goto done;
		}
	}

	if (ifp->bsscfgidx == 0 && !ifp->is_awdl &&
	    !is_multicast_ether_addr(eh->h_dest))
		brcmf_ps_nap_tx_kick(drvr->config);

	ret = brcmf_proto_tx_queue_data(drvr, ifp->ifidx, skb);
	if (ret < 0)
		brcmf_txfinalize(ifp, skb, false);

done:
	if (ret) {
		ndev->stats.tx_dropped++;
	} else {
		ndev->stats.tx_packets++;
		ndev->stats.tx_bytes += tx_bytes;
	}

	/* Return ok: we always eat the packet */
	return NETDEV_TX_OK;
}

void brcmf_txflowblock_if(struct brcmf_if *ifp,
			  enum brcmf_netif_stop_reason reason, bool state)
{
	unsigned long flags;

	if (!ifp || !ifp->ndev)
		return;

	brcmf_dbg(TRACE, "enter: bsscfgidx=%d stop=0x%X reason=%d state=%d\n",
		  ifp->bsscfgidx, ifp->netif_stop, reason, state);

	spin_lock_irqsave(&ifp->netif_stop_lock, flags);
	if (state) {
		if (!ifp->netif_stop)
			netif_stop_queue(ifp->ndev);
		ifp->netif_stop |= reason;
	} else {
		ifp->netif_stop &= ~reason;
		if (!ifp->netif_stop)
			netif_wake_queue(ifp->ndev);
	}
	spin_unlock_irqrestore(&ifp->netif_stop_lock, flags);
}

void brcmf_netif_rx(struct brcmf_if *ifp, struct sk_buff *skb)
{
	/* Most of Broadcom's firmwares send 802.11f ADD frame every time a new
	 * STA connects to the AP interface. This is an obsoleted standard most
	 * users don't use, so don't pass these frames up unless requested.
	 */
	if (!ifp->drvr->settings->iapp && brcmf_skb_is_iapp(skb)) {
		brcmu_pkt_buf_free_skb(skb);
		return;
	}

	if (skb->pkt_type == PACKET_MULTICAST)
		ifp->ndev->stats.multicast++;

	if (!(ifp->ndev->flags & IFF_UP)) {
		brcmu_pkt_buf_free_skb(skb);
		return;
	}

	ifp->ndev->stats.rx_bytes += skb->len;
	ifp->ndev->stats.rx_packets++;

	if (ifp->bsscfgidx == 0 && !ifp->is_awdl &&
	    skb->pkt_type == PACKET_HOST)
		brcmf_ps_nap_note_rx(ifp->drvr->config);

	brcmf_dbg(DATA, "rx proto=0x%X\n", ntohs(skb->protocol));
	netif_rx(skb);
}

void brcmf_netif_mon_rx(struct brcmf_if *ifp, struct sk_buff *skb)
{
	if (brcmf_feat_is_enabled(ifp, BRCMF_FEAT_MONITOR_FMT_RADIOTAP)) {
		/* Do nothing */
	} else if (brcmf_feat_is_enabled(ifp, BRCMF_FEAT_MONITOR_FMT_HW_RX_HDR)) {
		struct wlc_d11rxhdr *wlc_rxhdr;
		struct ieee80211_radiotap_header *radiotap;
		unsigned int offset;
		u16 RxStatus1;

		if (!pskb_may_pull(skb, sizeof(*wlc_rxhdr)))
			goto drop;

		wlc_rxhdr = (struct wlc_d11rxhdr *)skb->data;
		RxStatus1 = le16_to_cpu(wlc_rxhdr->rxhdr.RxStatus1);

		offset = sizeof(struct wlc_d11rxhdr);
		/* MAC inserts 2 pad bytes for a4 headers or QoS or A-MSDU
		 * subframes
		 */
		if (RxStatus1 & RXS_PBPRES)
			offset += 2;
		offset += D11_PHY_HDR_LEN;

		if (skb->len < offset + 4 || !pskb_may_pull(skb, offset))
			goto drop;
		skb_pull(skb, offset);

		/* TODO: 4 bytes with receive status? */
		if (pskb_trim(skb, skb->len - 4))
			goto drop;

		if (skb_cow_head(skb, sizeof(*radiotap)))
			goto drop;

		/* TODO: use RX header to fill some radiotap data */
		radiotap = skb_push(skb, sizeof(*radiotap));
		memset(radiotap, 0, sizeof(*radiotap));
		radiotap->it_len = cpu_to_le16(sizeof(*radiotap));
	} else {
		struct ieee80211_radiotap_header *radiotap;

		/* TODO: 4 bytes with receive status? */
		if (skb->len < 4 || pskb_trim(skb, skb->len - 4))
			goto drop;

		if (skb_cow_head(skb, sizeof(*radiotap)))
			goto drop;

		/* TODO: use RX status to fill some radiotap data */
		radiotap = skb_push(skb, sizeof(*radiotap));
		memset(radiotap, 0, sizeof(*radiotap));
		radiotap->it_len = cpu_to_le16(sizeof(*radiotap));
	}

	skb->dev = ifp->ndev;
	skb_reset_mac_header(skb);
	skb->pkt_type = PACKET_OTHERHOST;
	skb->protocol = htons(ETH_P_802_2);

	brcmf_netif_rx(ifp, skb);
	return;

drop:
	if (ifp->ndev) {
		ifp->ndev->stats.rx_errors++;
		ifp->ndev->stats.rx_dropped++;
	}
	brcmu_pkt_buf_free_skb(skb);
}

static int brcmf_rx_hdrpull(struct brcmf_pub *drvr, struct sk_buff *skb,
			    struct brcmf_if **ifp)
{
	int ret;

	/* process and remove protocol-specific header */
	ret = brcmf_proto_hdrpull(drvr, true, skb, ifp);

	if (ret || !(*ifp) || !(*ifp)->ndev) {
		if (ret != -ENODATA && *ifp && (*ifp)->ndev)
			(*ifp)->ndev->stats.rx_errors++;
		brcmu_pkt_buf_free_skb(skb);
		return -ENODATA;
	}

	skb->protocol = brcmf_rx_eth_type_trans(*ifp, skb);
	return 0;
}

void brcmf_rx_frame(struct device *dev, struct sk_buff *skb, bool handle_event,
		    bool inirq)
{
	struct brcmf_if *ifp;
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;

	brcmf_dbg(DATA, "Enter: %s: rxp=%p\n", dev_name(dev), skb);

	if (brcmf_rx_hdrpull(drvr, skb, &ifp))
		return;

	if (brcmf_proto_is_reorder_skb(skb)) {
		brcmf_proto_rxreorder(ifp, skb);
	} else {
		/* Process special event packets */
		if (handle_event) {
			gfp_t gfp = inirq ? GFP_ATOMIC : GFP_KERNEL;

			brcmf_fweh_process_skb(ifp->drvr, skb,
					       BCMILCP_SUBTYPE_VENDOR_LONG, gfp);
		}
		brcmf_netif_rx(ifp, skb);
	}
}

void brcmf_rx_event(struct device *dev, struct sk_buff *skb)
{
	struct brcmf_if *ifp;
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;

	brcmf_dbg(EVENT, "Enter: %s: rxp=%p\n", dev_name(dev), skb);

	if (brcmf_rx_hdrpull(drvr, skb, &ifp))
		return;

	brcmf_fweh_process_skb(ifp->drvr, skb, 0, GFP_KERNEL);
	brcmu_pkt_buf_free_skb(skb);
}

void brcmf_txfinalize(struct brcmf_if *ifp, struct sk_buff *txp, bool success)
{
	struct ethhdr *eh;
	u16 type = 0;

	if (!ifp) {
		brcmu_pkt_buf_free_skb(txp);
		return;
	}

	if (skb_headlen(txp) >= sizeof(*eh)) {
		eh = (struct ethhdr *)(txp->data);
		type = ntohs(eh->h_proto);
	}

	if (type == ETH_P_PAE) {
		atomic_dec(&ifp->pend_8021x_cnt);
		/* Order the decrement before waitqueue_active() */
		smp_mb__after_atomic();
		if (waitqueue_active(&ifp->pend_8021x_wait))
			wake_up(&ifp->pend_8021x_wait);
	}

	if (!success && ifp->ndev)
		ifp->ndev->stats.tx_errors++;

	brcmu_pkt_buf_free_skb(txp);
}

static void brcmf_ethtool_get_drvinfo(struct net_device *ndev,
				    struct ethtool_drvinfo *info)
{
	struct brcmf_if *ifp = netdev_priv(ndev);
	struct brcmf_pub *drvr = ifp->drvr;
	char drev[BRCMU_DOTREV_LEN] = "n/a";

	if (drvr->revinfo.result == 0)
		brcmu_dotrev_str(drvr->revinfo.driverrev, drev);
	strscpy(info->driver, KBUILD_MODNAME, sizeof(info->driver));
	strscpy(info->version, drev, sizeof(info->version));
	strscpy(info->fw_version, drvr->fwver, sizeof(info->fw_version));
	strscpy(info->bus_info, dev_name(drvr->bus_if->dev),
		sizeof(info->bus_info));
}

static const struct ethtool_ops brcmf_ethtool_ops = {
	.get_drvinfo = brcmf_ethtool_get_drvinfo,
};

static int brcmf_netdev_stop(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d\n", ifp->bsscfgidx);

	brcmf_cfg80211_down(ndev);

	brcmf_net_setcarrier(ifp, false);

	return 0;
}

static int brcmf_netdev_open(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_bus *bus_if = drvr->bus_if;
	u32 toe_ol;

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d\n", ifp->bsscfgidx);

	/* If bus is not ready, can't continue */
	if (bus_if->state != BRCMF_BUS_UP) {
		bphy_err(drvr, "failed bus is not ready\n");
		return -EAGAIN;
	}

	atomic_set(&ifp->pend_8021x_cnt, 0);

	/* Get current TOE mode from dongle */
	if (brcmf_fil_iovar_int_get(ifp, "toe_ol", &toe_ol) >= 0
	    && (toe_ol & TOE_TX_CSUM_OL) != 0)
		ndev->features |= NETIF_F_IP_CSUM;
	else
		ndev->features &= ~NETIF_F_IP_CSUM;

	if (brcmf_cfg80211_up(ndev)) {
		bphy_err(drvr, "failed to bring up cfg80211\n");
		return -EIO;
	}

	/* Clear, carrier, set when connected or AP mode. */
	netif_carrier_off(ndev);
	return 0;
}

/* AWDL interfaces are not STAs. brcmf_netdev_open() runs the standard station
 * bring-up -- a toe_ol query, brcmf_cfg80211_up(), then the multicast and
 * promisc configuration driven by ndo_set_rx_mode -- and issuing those against
 * an AWDL bsscfg stops the firmware answering dcmds at all: every subsequent
 * command times out and only a brcmfmac reload recovers it. Bring the netdev
 * up without touching firmware, and deliberately omit ndo_set_rx_mode so the
 * multicast worker never runs for these interfaces.
 */
static int brcmf_netdev_open_awdl(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_bus *bus_if = drvr->bus_if;

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d (AWDL)\n", ifp->bsscfgidx);

	if (bus_if->state != BRCMF_BUS_UP) {
		bphy_err(drvr, "failed bus is not ready\n");
		return -EAGAIN;
	}

	atomic_set(&ifp->pend_8021x_cnt, 0);

	/* Carrier stays off until AWDL is actually running. */
	netif_carrier_off(ndev);
	return 0;
}

static int brcmf_netdev_stop_awdl(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d (AWDL)\n", ifp->bsscfgidx);

	/* No brcmf_cfg80211_down(): this vif was never brought up through
	 * cfg80211, and tearing down the STA state would hit the same
	 * unresponsive-firmware path as the bring-up.
	 */
	brcmf_net_setcarrier(ifp, false);
	return 0;
}

/*
 * The interface is freed once its netdev is unregistered. The notifiers for the
 * unregistration still look it up by its index, nobody may do so after them.
 */
static void brcmf_netdev_uninit_unlist(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);
	struct brcmf_pub *drvr = ifp->drvr;

	if (drvr->iflist[ifp->bsscfgidx] != ifp)
		return;
	if (drvr->if2bss[ifp->ifidx] == ifp->bsscfgidx)
		drvr->if2bss[ifp->ifidx] = BRCMF_BSSIDX_INVALID;
	drvr->iflist[ifp->bsscfgidx] = NULL;
}

static const struct net_device_ops brcmf_netdev_ops_awdl = {
	.ndo_uninit = brcmf_netdev_uninit_unlist,
	.ndo_open = brcmf_netdev_open_awdl,
	.ndo_stop = brcmf_netdev_stop_awdl,
	.ndo_start_xmit = brcmf_netdev_start_xmit,
	.ndo_set_mac_address = brcmf_netdev_set_mac_address,
};

static void brcmf_netdev_uninit(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);

	cancel_work_sync(&ifp->multicast_work);
	cancel_work_sync(&ifp->ndoffload_work);
	brcmf_netdev_uninit_unlist(ndev);
}

static const struct net_device_ops brcmf_netdev_ops_pri = {
	.ndo_uninit = brcmf_netdev_uninit,
	.ndo_open = brcmf_netdev_open,
	.ndo_stop = brcmf_netdev_stop,
	.ndo_start_xmit = brcmf_netdev_start_xmit,
	.ndo_set_mac_address = brcmf_netdev_set_mac_address,
	.ndo_set_rx_mode = brcmf_netdev_set_multicast_list
};

bool brcmf_has_awdl_interface(struct brcmf_pub *drvr)
{
	struct net_device *ndev;
	struct brcmf_if *ifp;
	bool present = false;

	rcu_read_lock();
	for_each_netdev_rcu(wiphy_net(drvr->wiphy), ndev) {
		if (ndev->netdev_ops != &brcmf_netdev_ops_awdl)
			continue;
		ifp = netdev_priv(ndev);
		if (ifp->drvr == drvr) {
			present = true;
			break;
		}
	}
	rcu_read_unlock();

	return present;
}

int brcmf_net_attach(struct brcmf_if *ifp, bool locked)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct net_device *ndev;
	s32 err;

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d mac=%pM\n", ifp->bsscfgidx,
		  ifp->mac_addr);
	ndev = ifp->ndev;

	/* set appropriate operations */
	ndev->netdev_ops = ifp->is_awdl ? &brcmf_netdev_ops_awdl
					: &brcmf_netdev_ops_pri;

	ndev->needed_headroom += drvr->hdrlen;
	if (ifp->is_awdl) {
		ndev->needed_headroom += BRCMF_AWDL_ENCAP_LEN;
		/* The 802.3 length includes the AWDL envelope. */
		ndev->max_mtu = ETH_DATA_LEN - BRCMF_AWDL_ENCAP_LEN;
		ndev->mtu = ndev->max_mtu;
	}
	ndev->ethtool_ops = &brcmf_ethtool_ops;

	/* set the mac address & netns */
	eth_hw_addr_set(ndev, ifp->mac_addr);
	dev_net_set(ndev, wiphy_net(cfg_to_wiphy(drvr->config)));

	INIT_WORK(&ifp->multicast_work, _brcmf_set_multicast_list);
	INIT_WORK(&ifp->ndoffload_work, _brcmf_update_ndtable);

	if (locked)
		err = cfg80211_register_netdevice(ndev);
	else
		err = register_netdev(ndev);
	if (err != 0) {
		bphy_err(drvr, "couldn't register the net device\n");
		goto fail;
	}

	netif_carrier_off(ndev);

	ndev->priv_destructor = brcmf_cfg80211_free_vif;
	brcmf_dbg(INFO, "%s: Broadcom Dongle Host Driver\n", ndev->name);
	return 0;

fail:
	if (drvr->if2bss[ifp->ifidx] == ifp->bsscfgidx)
		drvr->if2bss[ifp->ifidx] = BRCMF_BSSIDX_INVALID;
	drvr->iflist[ifp->bsscfgidx] = NULL;
	ndev->netdev_ops = NULL;
	return -EBADE;
}

void brcmf_net_detach(struct net_device *ndev, bool locked)
{
	if (ndev->reg_state == NETREG_REGISTERED) {
		if (locked)
			cfg80211_unregister_netdevice(ndev);
		else
			unregister_netdev(ndev);
	} else {
		brcmf_cfg80211_free_vif(ndev);
		free_netdev(ndev);
	}
}

static int brcmf_net_mon_open(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);
	struct brcmf_pub *drvr = ifp->drvr;
	u32 monitor;
	int err;

	brcmf_dbg(TRACE, "Enter\n");

	err = brcmf_fil_cmd_int_get(ifp, BRCMF_C_GET_MONITOR, &monitor);
	if (err) {
		bphy_err(drvr, "BRCMF_C_GET_MONITOR error (%d)\n", err);
		return err;
	} else if (monitor) {
		bphy_err(drvr, "Monitor mode is already enabled\n");
		return -EEXIST;
	}

	monitor = 3;
	err = brcmf_fil_cmd_int_set(ifp, BRCMF_C_SET_MONITOR, monitor);
	if (err)
		bphy_err(drvr, "BRCMF_C_SET_MONITOR error (%d)\n", err);

	return err;
}

static int brcmf_net_mon_stop(struct net_device *ndev)
{
	struct brcmf_if *ifp = netdev_priv(ndev);
	struct brcmf_pub *drvr = ifp->drvr;
	u32 monitor;
	int err;

	brcmf_dbg(TRACE, "Enter\n");

	monitor = 0;
	err = brcmf_fil_cmd_int_set(ifp, BRCMF_C_SET_MONITOR, monitor);
	if (err)
		bphy_err(drvr, "BRCMF_C_SET_MONITOR error (%d)\n", err);

	return err;
}

static netdev_tx_t brcmf_net_mon_start_xmit(struct sk_buff *skb,
					    struct net_device *ndev)
{
	dev_kfree_skb_any(skb);

	return NETDEV_TX_OK;
}

static const struct net_device_ops brcmf_netdev_ops_mon = {
	.ndo_open = brcmf_net_mon_open,
	.ndo_stop = brcmf_net_mon_stop,
	.ndo_start_xmit = brcmf_net_mon_start_xmit,
};

int brcmf_net_mon_attach(struct brcmf_if *ifp)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct net_device *ndev;
	int err;

	brcmf_dbg(TRACE, "Enter\n");

	ndev = ifp->ndev;
	ndev->netdev_ops = &brcmf_netdev_ops_mon;

	err = cfg80211_register_netdevice(ndev);
	if (err)
		bphy_err(drvr, "Failed to register %s device\n", ndev->name);

	return err;
}

/*
 * Best-effort recomputation of whether any interface currently has carrier,
 * published to the bus driver (used by BCM4378 to hold ASPM L1 off while
 * unassociated). Reads iflist unlocked, so concurrent carrier transitions
 * across distinct STA + AP/P2P interfaces can publish out of order.
 */
static void brcmf_bus_update_link_active(struct brcmf_pub *drvr)
{
	bool active = false;
	int i;

	for (i = 0; i < BRCMF_MAX_IFS; i++) {
		struct brcmf_if *ifp = drvr->iflist[i];

		if (ifp && ifp->ndev && netif_carrier_ok(ifp->ndev)) {
			active = true;
			break;
		}
	}

	brcmf_bus_set_link_active(drvr->bus_if, active);
}

void brcmf_net_setcarrier(struct brcmf_if *ifp, bool on)
{
	struct net_device *ndev;

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d carrier=%d\n", ifp->bsscfgidx,
		  on);

	ndev = ifp->ndev;
	brcmf_txflowblock_if(ifp, BRCMF_NETIF_STOP_REASON_DISCONNECTED, !on);
	if (on) {
		if (!netif_carrier_ok(ndev))
			netif_carrier_on(ndev);

	} else {
		if (netif_carrier_ok(ndev))
			netif_carrier_off(ndev);
	}
	brcmf_bus_update_link_active(ifp->drvr);
}

static int brcmf_net_p2p_open(struct net_device *ndev)
{
	brcmf_dbg(TRACE, "Enter\n");

	return brcmf_cfg80211_up(ndev);
}

static int brcmf_net_p2p_stop(struct net_device *ndev)
{
	brcmf_dbg(TRACE, "Enter\n");

	return brcmf_cfg80211_down(ndev);
}

static netdev_tx_t brcmf_net_p2p_start_xmit(struct sk_buff *skb,
					    struct net_device *ndev)
{
	if (skb)
		dev_kfree_skb_any(skb);

	return NETDEV_TX_OK;
}

static const struct net_device_ops brcmf_netdev_ops_p2p = {
	.ndo_uninit = brcmf_netdev_uninit_unlist,
	.ndo_open = brcmf_net_p2p_open,
	.ndo_stop = brcmf_net_p2p_stop,
	.ndo_start_xmit = brcmf_net_p2p_start_xmit
};

static int brcmf_net_p2p_attach(struct brcmf_if *ifp)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct net_device *ndev;

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d mac=%pM\n", ifp->bsscfgidx,
		  ifp->mac_addr);
	ndev = ifp->ndev;

	ndev->netdev_ops = &brcmf_netdev_ops_p2p;

	/* set the mac address */
	eth_hw_addr_set(ndev, ifp->mac_addr);

	if (register_netdev(ndev) != 0) {
		bphy_err(drvr, "couldn't register the p2p net device\n");
		goto fail;
	}

	ndev->priv_destructor = brcmf_cfg80211_free_vif;
	brcmf_dbg(INFO, "%s: Broadcom Dongle Host Driver\n", ndev->name);

	return 0;

fail:
	if (drvr->if2bss[ifp->ifidx] == ifp->bsscfgidx)
		drvr->if2bss[ifp->ifidx] = BRCMF_BSSIDX_INVALID;
	ifp->drvr->iflist[ifp->bsscfgidx] = NULL;
	ndev->netdev_ops = NULL;
	return -EBADE;
}

struct brcmf_if *brcmf_add_if(struct brcmf_pub *drvr, s32 bsscfgidx, s32 ifidx,
			      bool is_p2pdev, const char *name, u8 *mac_addr)
{
	struct brcmf_if *ifp;
	struct net_device *ndev;

	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d, ifidx=%d\n", bsscfgidx, ifidx);

	ifp = drvr->iflist[bsscfgidx];
	/*
	 * Delete the existing interface before overwriting it
	 * in case we missed the BRCMF_E_IF_DEL event.
	 */
	if (ifp) {
		if (ifidx) {
			bphy_err(drvr, "ERROR: netdev:%s already exists\n",
				 ifp->ndev->name);
			netif_stop_queue(ifp->ndev);
			brcmf_net_detach(ifp->ndev, false);
			drvr->iflist[bsscfgidx] = NULL;
		} else {
			brcmf_dbg(INFO, "netdev:%s ignore IF event\n",
				  ifp->ndev->name);
			return ERR_PTR(-EINVAL);
		}
	}

	if (!drvr->settings->p2p_enable && is_p2pdev) {
		/* this is P2P_DEVICE interface */
		brcmf_dbg(INFO, "allocate non-netdev interface\n");
		ifp = kzalloc_obj(*ifp);
		if (!ifp)
			return ERR_PTR(-ENOMEM);
	} else {
		brcmf_dbg(INFO, "allocate netdev interface\n");
		/* Allocate netdev, including space for private structure */
		ndev = alloc_netdev(sizeof(*ifp), is_p2pdev ? "p2p%d" : name,
				    NET_NAME_UNKNOWN, ether_setup);
		if (!ndev)
			return ERR_PTR(-ENOMEM);

		ndev->needs_free_netdev = true;
		ifp = netdev_priv(ndev);
		ifp->ndev = ndev;
		/* store mapping ifidx to bsscfgidx */
		if (drvr->if2bss[ifidx] == BRCMF_BSSIDX_INVALID)
			drvr->if2bss[ifidx] = bsscfgidx;
	}

	ifp->drvr = drvr;
	drvr->iflist[bsscfgidx] = ifp;
	ifp->ifidx = ifidx;
	ifp->bsscfgidx = bsscfgidx;

	init_waitqueue_head(&ifp->pend_8021x_wait);
	spin_lock_init(&ifp->netif_stop_lock);
	spin_lock_init(&ifp->ndoffload_lock);

	if (mac_addr != NULL)
		memcpy(ifp->mac_addr, mac_addr, ETH_ALEN);

	brcmf_dbg(TRACE, " ==== pid:%x, if:%s (%pM) created ===\n",
		  current->pid, name, ifp->mac_addr);

	return ifp;
}

static void brcmf_del_if(struct brcmf_pub *drvr, s32 bsscfgidx,
			 bool locked)
{
	struct brcmf_if *ifp;
	int ifidx;

	ifp = drvr->iflist[bsscfgidx];
	if (!ifp) {
		bphy_err(drvr, "Null interface, bsscfgidx=%d\n", bsscfgidx);
		return;
	}
	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d, ifidx=%d\n", bsscfgidx,
		  ifp->ifidx);
	ifidx = ifp->ifidx;

	if (drvr->config && ifp->vif)
		brcmf_btcoex_vif_removed(drvr->config, ifp->vif);

	if (ifp->ndev) {
		if (bsscfgidx == 0) {
			if (ifp->ndev->netdev_ops == &brcmf_netdev_ops_pri) {
				rtnl_lock();
				brcmf_netdev_stop(ifp->ndev);
				rtnl_unlock();
			}
		} else {
			netif_stop_queue(ifp->ndev);
		}

		if (drvr->config && ifp->vif)
			brcmf_p2p_vif_removed(drvr->config, ifp->vif);

		brcmf_net_detach(ifp->ndev, locked);
	} else {
		/* Only p2p device interfaces which get dynamically created
		 * end up here. In this case the p2p module should be informed
		 * about the removal of the interface within the firmware. If
		 * not then p2p commands towards the firmware will cause some
		 * serious troublesome side effects. The p2p module will clean
		 * up the ifp if needed.
		 */
		brcmf_p2p_ifp_removed(ifp, locked);
		kfree(ifp);
	}

	drvr->iflist[bsscfgidx] = NULL;
	if (drvr->if2bss[ifidx] == bsscfgidx)
		drvr->if2bss[ifidx] = BRCMF_BSSIDX_INVALID;
	brcmf_bus_update_link_active(drvr);
}

void brcmf_remove_interface(struct brcmf_if *ifp, bool locked)
{
	if (!ifp || WARN_ON(ifp->drvr->iflist[ifp->bsscfgidx] != ifp))
		return;
	brcmf_dbg(TRACE, "Enter, bsscfgidx=%d, ifidx=%d\n", ifp->bsscfgidx,
		  ifp->ifidx);
	brcmf_proto_del_if(ifp->drvr, ifp);
	brcmf_del_if(ifp->drvr, ifp->bsscfgidx, locked);
}

static int brcmf_psm_watchdog_notify(struct brcmf_if *ifp,
				     const struct brcmf_event_msg *evtmsg,
				     void *data)
{
	struct brcmf_pub *drvr = ifp->drvr;
	int err;

	brcmf_dbg(TRACE, "enter: bsscfgidx=%d\n", ifp->bsscfgidx);

	bphy_err(drvr, "PSM's watchdog has fired!\n");

	err = brcmf_debug_create_memdump(ifp->drvr->bus_if, data,
					 evtmsg->datalen);
	if (err)
		bphy_err(drvr, "Failed to get memory dump, %d\n", err);

	return err;
}

#ifdef CONFIG_INET
#define ARPOL_MAX_ENTRIES	8
static int brcmf_inetaddr_changed(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct brcmf_pub *drvr = container_of(nb, struct brcmf_pub,
					      inetaddr_notifier);
	struct in_ifaddr *ifa = data;
	struct net_device *ndev = ifa->ifa_dev->dev;
	struct brcmf_if *ifp;
	int idx, i, ret;
	u32 val;
	__be32 addr_table[ARPOL_MAX_ENTRIES] = {0};

	/* Find out if the notification is meant for us */
	for (idx = 0; idx < BRCMF_MAX_IFS; idx++) {
		ifp = drvr->iflist[idx];
		if (ifp && ifp->ndev == ndev)
			break;
		if (idx == BRCMF_MAX_IFS - 1)
			return NOTIFY_DONE;
	}

	/* check if arp offload is supported */
	ret = brcmf_fil_iovar_int_get(ifp, "arpoe", &val);
	if (ret)
		return NOTIFY_OK;

	/* old version only support primary index */
	ret = brcmf_fil_iovar_int_get(ifp, "arp_version", &val);
	if (ret)
		val = 1;
	if (val == 1)
		ifp = drvr->iflist[0];

	/* retrieve the table from firmware */
	ret = brcmf_fil_iovar_data_get(ifp, "arp_hostip", addr_table,
				       sizeof(addr_table));
	if (ret) {
		bphy_err(drvr, "fail to get arp ip table err:%d\n", ret);
		return NOTIFY_OK;
	}

	for (i = 0; i < ARPOL_MAX_ENTRIES; i++)
		if (ifa->ifa_address == addr_table[i])
			break;

	switch (action) {
	case NETDEV_UP:
		if (i == ARPOL_MAX_ENTRIES) {
			brcmf_dbg(TRACE, "add %pI4 to arp table\n",
				  &ifa->ifa_address);
			/* set it directly */
			ret = brcmf_fil_iovar_data_set(ifp, "arp_hostip",
				&ifa->ifa_address, sizeof(ifa->ifa_address));
			if (ret)
				bphy_err(drvr, "add arp ip err %d\n", ret);
		}
		break;
	case NETDEV_DOWN:
		if (i < ARPOL_MAX_ENTRIES) {
			addr_table[i] = 0;
			brcmf_dbg(TRACE, "remove %pI4 from arp table\n",
				  &ifa->ifa_address);
			/* clear the table in firmware */
			ret = brcmf_fil_iovar_data_set(ifp, "arp_hostip_clear",
						       NULL, 0);
			if (ret) {
				bphy_err(drvr, "fail to clear arp ip table err:%d\n",
					 ret);
				return NOTIFY_OK;
			}
			for (i = 0; i < ARPOL_MAX_ENTRIES; i++) {
				if (addr_table[i] == 0)
					continue;
				ret = brcmf_fil_iovar_data_set(ifp, "arp_hostip",
							       &addr_table[i],
							       sizeof(addr_table[i]));
				if (ret)
					bphy_err(drvr, "add arp ip err %d\n",
						 ret);
			}
		}
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}
#endif

#if IS_ENABLED(CONFIG_IPV6)
static int brcmf_inet6addr_changed(struct notifier_block *nb,
				   unsigned long action, void *data)
{
	struct brcmf_pub *drvr = container_of(nb, struct brcmf_pub,
					      inet6addr_notifier);
	struct inet6_ifaddr *ifa = data;
	struct brcmf_if *ifp;

	/* Only handle primary interface */
	ifp = drvr->iflist[0];
	if (!ifp)
		return NOTIFY_DONE;
	if (ifp->ndev != ifa->idev->dev)
		return NOTIFY_DONE;

	if (brcmf_ndtable_update_addr(ifp, &ifa->addr, action))
		schedule_work(&ifp->ndoffload_work);

	return NOTIFY_OK;
}
#endif

static int brcmf_revinfo_read(struct seq_file *s, void *data)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(s->private);
	struct brcmf_rev_info *ri = &bus_if->drvr->revinfo;
	char drev[BRCMU_DOTREV_LEN];
	char brev[BRCMU_BOARDREV_LEN];

	seq_printf(s, "vendorid: 0x%04x\n", ri->vendorid);
	seq_printf(s, "deviceid: 0x%04x\n", ri->deviceid);
	seq_printf(s, "radiorev: %s\n", brcmu_dotrev_str(ri->radiorev, drev));
	seq_printf(s, "chip: %s (%s)\n", ri->chipname,
		   brcmf_fwvid_vendor_name(bus_if->drvr));
	seq_printf(s, "chippkg: %u\n", ri->chippkg);
	seq_printf(s, "corerev: %u\n", ri->corerev);
	seq_printf(s, "boardid: 0x%04x\n", ri->boardid);
	seq_printf(s, "boardvendor: 0x%04x\n", ri->boardvendor);
	seq_printf(s, "boardrev: %s\n", brcmu_boardrev_str(ri->boardrev, brev));
	seq_printf(s, "driverrev: %s\n", brcmu_dotrev_str(ri->driverrev, drev));
	seq_printf(s, "ucoderev: %u\n", ri->ucoderev);
	seq_printf(s, "bus: %u\n", ri->bus);
	seq_printf(s, "phytype: %u\n", ri->phytype);
	seq_printf(s, "phyrev: %u\n", ri->phyrev);
	seq_printf(s, "anarev: %u\n", ri->anarev);
	seq_printf(s, "nvramrev: %08x\n", ri->nvramrev);

	seq_printf(s, "clmver: %s\n", bus_if->drvr->clmver);

	return 0;
}

/*
 * Serialize arming from debugfs reset and brcmf_fw_crashed() against
 * teardown.  The remove path sets ->removing under bus_reset_lock and then
 * drains the work, so a racing armer is either drained or skips it.
 * The reset runs on a freezable workqueue so that it never overlaps a system
 * sleep transition: one armed while devices suspend runs after the resume.
 * A bus whose reset only starts an asynchronous firmware load and setup marks
 * that time with brcmf_bus_setup_begin() and brcmf_bus_setup_end(): a second
 * reset would tear down what the setup is still building.
 */
void brcmf_bus_schedule_reset(struct brcmf_bus *bus_if)
{
	mutex_lock(&bus_if->bus_reset_lock);
	if (bus_if->drvr && bus_if->drvr->bus_reset.func &&
	    !bus_if->removing && !bus_if->setup_running)
		queue_work(system_freezable_wq, &bus_if->drvr->bus_reset);
	mutex_unlock(&bus_if->bus_reset_lock);
}

void brcmf_bus_cancel_reset_work(struct brcmf_bus *bus_if)
{
	struct brcmf_pub *drvr;

	mutex_lock(&bus_if->bus_reset_lock);
	bus_if->removing = true;
	drvr = bus_if->drvr;
	mutex_unlock(&bus_if->bus_reset_lock);

	/*
	 * The work can't be armed any more. Wait for it without the lock: the
	 * reset waits for the interrupt thread, which may want the lock to
	 * report a crash.
	 *
	 * Initialized by brcmf_alloc() before firmware setup begins.
	 */
	if (drvr && drvr->bus_reset.func)
		cancel_work_sync(&drvr->bus_reset);
}

void brcmf_bus_allow_reset_work(struct brcmf_bus *bus_if)
{
	mutex_lock(&bus_if->bus_reset_lock);
	bus_if->removing = false;
	mutex_unlock(&bus_if->bus_reset_lock);
}

void brcmf_bus_setup_begin(struct brcmf_bus *bus_if)
{
	mutex_lock(&bus_if->bus_reset_lock);
	bus_if->setup_running = true;
	/* The reset that is starting also covers one armed since it was queued. */
	if (bus_if->drvr && bus_if->drvr->bus_reset.func)
		cancel_work(&bus_if->drvr->bus_reset);
	mutex_unlock(&bus_if->bus_reset_lock);
}

void brcmf_bus_setup_end(struct brcmf_bus *bus_if)
{
	mutex_lock(&bus_if->bus_reset_lock);
	bus_if->setup_running = false;
	mutex_unlock(&bus_if->bus_reset_lock);
}

/*
 * Atomically end a failed setup and queue a recovery reset. When removal is
 * already underway, keep setup_running set so no reset can race teardown.
 */
bool brcmf_bus_retry_reset(struct brcmf_bus *bus_if)
{
	bool queued = false;

	mutex_lock(&bus_if->bus_reset_lock);
	if (bus_if->drvr && bus_if->drvr->bus_reset.func && !bus_if->removing) {
		bus_if->setup_running = false;
		queue_work(system_freezable_wq, &bus_if->drvr->bus_reset);
		queued = true;
	}
	mutex_unlock(&bus_if->bus_reset_lock);

	return queued;
}

static void brcmf_core_bus_reset(struct work_struct *work)
{
	struct brcmf_pub *drvr = container_of(work, struct brcmf_pub,
					      bus_reset);

	brcmf_bus_reset(drvr->bus_if);
}

static ssize_t bus_reset_write(struct file *file, const char __user *user_buf,
			       size_t count, loff_t *ppos)
{
	struct brcmf_pub *drvr = file->private_data;
	u8 value;

	if (kstrtou8_from_user(user_buf, count, 0, &value))
		return -EINVAL;

	if (value != 1)
		return -EINVAL;

	brcmf_bus_schedule_reset(drvr->bus_if);

	return count;
}

static const struct file_operations bus_reset_fops = {
	.open	= simple_open,
	.write	= bus_reset_write,
};

static void brcmf_remove_iflist_range(struct brcmf_pub *drvr,
				      s32 high, s32 low)
{
	s32 i;

	for (i = high; i >= low; i--) {
		struct brcmf_if *ifp = drvr->iflist[i];

		if (!ifp)
			continue;

		if (ifp->ndev) {
			brcmf_remove_interface(ifp, false);
			continue;
		}

		/* The P2P device interface has no netdev. Its removal can
		 * race with NL80211_CMD_DEL_INTERFACE issued by a user space
		 * process that is exiting (e.g. wpa_supplicant), which ends
		 * in brcmf_p2p_del_vif() under RTNL and the wiphy mutex. If
		 * both paths remove the interface, the wdev is unregistered
		 * twice and the vif is used after being freed. Take the same
		 * locks and re-read iflist, so only one path removes it.
		 */
		rtnl_lock();
		wiphy_lock(drvr->wiphy);
		ifp = drvr->iflist[i];
		if (ifp)
			brcmf_remove_interface(ifp, true);
		wiphy_unlock(drvr->wiphy);
		rtnl_unlock();
	}
}

static void brcmf_detach_unlisted_ifp(struct brcmf_pub *drvr,
				      struct brcmf_cfg80211_info *cfg,
				      struct brcmf_if *ifp, bool proto_added)
{
	s32 ifidx = ifp->ifidx;
	s32 bssidx = ifp->bsscfgidx;

	if (cfg && ifp->vif) {
		brcmf_btcoex_vif_removed(cfg, ifp->vif);
		brcmf_p2p_vif_removed(cfg, ifp->vif);
	}
	if (proto_added && drvr->proto)
		brcmf_proto_del_if(drvr, ifp);
	if (ifp->ndev)
		brcmf_net_detach(ifp->ndev, false);
	else
		kfree(ifp);
	if (drvr->iflist[bssidx] == ifp)
		drvr->iflist[bssidx] = NULL;
	if (drvr->if2bss[ifidx] == bssidx)
		drvr->if2bss[ifidx] = BRCMF_BSSIDX_INVALID;
}

static void brcmf_bus_started_cleanup(struct brcmf_pub *drvr,
				      struct brcmf_if *unlisted_ifp,
				      struct brcmf_if *unlisted_p2p_ifp,
				      bool proto_added)
{
	struct brcmf_cfg80211_info *cfg = drvr->config;

	if (cfg) {
		brcmf_cfg80211_awdl_stop(cfg);
		brcmf_cfg80211_join_watchdog_stop(cfg);
		brcmf_cfg80211_escan_stop(cfg);
		brcmf_btcoex_stop(cfg);

		/*
		 * Tear down all listed non-primary interfaces using the same
		 * locking discipline as brcmf_detach() so dynamic iflist[2..]
		 * interfaces are removed before cfg is freed and any
		 * non-netdev P2P_DEVICE removal takes RTNL + wiphy_lock.
		 */
		brcmf_remove_iflist_range(drvr, BRCMF_MAX_IFS - 1, 1);

		/*
		 * Detach P2P while primary ifp (PRIMARY.vif) and cfg are still
		 * alive. When brcmf_net_p2p_attach() failed, DEVICE.vif still
		 * references unlisted_p2p_ifp->vif so brcmf_p2p_detach() still
		 * runs brcmf_p2p_deinit_discovery() before unlisted_p2p_ifp is
		 * freed below.
		 */
		brcmf_p2p_detach(&cfg->p2p);

		if (unlisted_p2p_ifp)
			brcmf_detach_unlisted_ifp(drvr, cfg, unlisted_p2p_ifp,
						  true);
	} else if (unlisted_p2p_ifp) {
		brcmf_detach_unlisted_ifp(drvr, NULL, unlisted_p2p_ifp, true);
	}

	if (unlisted_ifp) {
		brcmf_detach_unlisted_ifp(drvr, cfg, unlisted_ifp, proto_added);
	} else if (drvr->iflist[0]) {
		if (proto_added)
			brcmf_remove_interface(drvr->iflist[0], false);
		else
			brcmf_del_if(drvr, 0, false);
	}

	if (cfg) {
		brcmf_cfg80211_detach(cfg);
		drvr->config = NULL;
	}
}

static int brcmf_bus_started(struct brcmf_pub *drvr, struct cfg80211_ops *ops)
{
	int ret = -1;
	struct brcmf_bus *bus_if = drvr->bus_if;
	struct brcmf_if *ifp;
	struct brcmf_if *p2p_ifp;
	struct brcmf_if *unlisted_ifp = NULL;
	struct brcmf_if *unlisted_p2p_ifp = NULL;
	bool proto_added = false;

	brcmf_dbg(TRACE, "\n");

	/* add primary networking interface */
	ifp = brcmf_add_if(drvr, 0, 0, false, "wlan%d",
			   is_valid_ether_addr(drvr->settings->mac) ? drvr->settings->mac : NULL);
	if (IS_ERR(ifp))
		return PTR_ERR(ifp);

	/* signal bus ready */
	brcmf_bus_change_state(bus_if, BRCMF_BUS_UP);

	/* do bus specific preinit here */
	ret = brcmf_bus_preinit(bus_if);
	if (ret < 0)
		goto fail;

	/* Bus is ready, do any initialization */
	ret = brcmf_c_preinit_dcmds(ifp);
	if (ret < 0)
		goto fail;

	ret = brcmf_feat_attach(drvr);
	if (ret)
		goto fail;

	/* Setup event_msgs, enable E_IF */
	ret = brcmf_fweh_init_events(ifp);
	if (ret)
		goto fail;

	ret = brcmf_proto_init_done(drvr);
	if (ret < 0)
		goto fail;

	brcmf_proto_add_if(drvr, ifp);
	proto_added = true;

	drvr->config = brcmf_cfg80211_attach(drvr, ops,
					     drvr->settings->p2p_enable);
	if (drvr->config == NULL) {
		ret = -ENOMEM;
		goto fail;
	}

	ret = brcmf_net_attach(ifp, false);
	if (ret) {
		unlisted_ifp = ifp;
		goto fail;
	}

	if (drvr->settings->p2p_enable) {
		p2p_ifp = drvr->iflist[1];
		if (p2p_ifp) {
			ret = brcmf_net_p2p_attach(p2p_ifp);
			if (ret) {
				unlisted_p2p_ifp = p2p_ifp;
				goto fail;
			}
		}
	}

#ifdef CONFIG_INET
	drvr->inetaddr_notifier.notifier_call = brcmf_inetaddr_changed;
	ret = register_inetaddr_notifier(&drvr->inetaddr_notifier);
	if (ret)
		goto fail;

#if IS_ENABLED(CONFIG_IPV6)
	drvr->inet6addr_notifier.notifier_call = brcmf_inet6addr_changed;
	ret = register_inet6addr_notifier(&drvr->inet6addr_notifier);
	if (ret) {
		unregister_inetaddr_notifier(&drvr->inetaddr_notifier);
		goto fail;
	}
#endif
#endif /* CONFIG_INET */

	/* populate debugfs */
	brcmf_debugfs_add_entry(drvr, "revinfo", brcmf_revinfo_read);
	debugfs_create_file("reset", 0600, brcmf_debugfs_get_devdir(drvr), drvr,
			    &bus_reset_fops);
	brcmf_feat_debugfs_create(drvr);
	brcmf_proto_debugfs_create(drvr);
	brcmf_bus_debugfs_create(bus_if);

	return 0;

fail:
	bphy_err(drvr, "failed: %d\n", ret);
	brcmf_bus_started_cleanup(drvr, unlisted_ifp, unlisted_p2p_ifp,
				  proto_added);
	if (drvr->settings->ignore_probe_fail)
		ret = 0;

	return ret;
}

int brcmf_alloc(struct device *dev, struct brcmf_mp_device *settings)
{
	struct wiphy *wiphy;
	struct cfg80211_ops *ops;
	struct brcmf_pub *drvr = NULL;

	brcmf_dbg(TRACE, "Enter\n");

	ops = brcmf_cfg80211_get_ops(settings);
	if (!ops)
		return -ENOMEM;

	wiphy = wiphy_new(ops, sizeof(*drvr));
	if (!wiphy) {
		kfree(ops);
		return -ENOMEM;
	}

	set_wiphy_dev(wiphy, dev);
	drvr = wiphy_priv(wiphy);
	drvr->wiphy = wiphy;
	drvr->ops = ops;
	drvr->bus_if = dev_get_drvdata(dev);
	drvr->bus_if->drvr = drvr;
	drvr->settings = settings;
	mutex_init(&drvr->proto_block);
	INIT_WORK(&drvr->bus_reset, brcmf_core_bus_reset);

	return 0;
}

int brcmf_attach(struct device *dev)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;
	int ret = 0;
	int i;

	brcmf_dbg(TRACE, "Enter\n");

	for (i = 0; i < ARRAY_SIZE(drvr->if2bss); i++)
		drvr->if2bss[i] = BRCMF_BSSIDX_INVALID;

	/* Link to bus module */
	drvr->hdrlen = 0;

	ret = brcmf_fwvid_attach(drvr);
	if (ret != 0) {
		bphy_err(drvr, "brcmf_fwvid_attach failed\n");
		goto fail;
	}

	/* Attach and link in the protocol */
	ret = brcmf_proto_attach(drvr);
	if (ret != 0) {
		bphy_err(drvr, "brcmf_prot_attach failed\n");
		goto fail;
	}

	/* attach firmware event handler */
	ret = brcmf_fweh_attach(drvr);
	if (ret != 0) {
		bphy_err(drvr, "brcmf_fweh_attach failed\n");
		goto fail;
	}

	/* Attach to events important for core code */
	brcmf_fweh_register(drvr, BRCMF_E_PSM_WATCHDOG,
			    brcmf_psm_watchdog_notify);

	brcmf_fwvid_get_cfg80211_ops(drvr);

	ret = brcmf_bus_started(drvr, drvr->ops);
	if (ret != 0) {
		bphy_err(drvr, "dongle is not responding: err=%d\n", ret);
		goto fail;
	}

	return 0;

fail:
	brcmf_detach(dev);

	return ret;
}

void brcmf_bus_add_txhdrlen(struct device *dev, uint len)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;

	if (drvr) {
		drvr->hdrlen += len;
	}
}

void brcmf_dev_reset(struct device *dev)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;

	if (drvr == NULL)
		return;

	if (drvr->iflist[0])
		brcmf_fil_cmd_int_set(drvr->iflist[0], BRCMF_C_TERMINATED, 1);
}

void brcmf_dev_coredump(struct device *dev)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);

	/* The device can stay bound after a failed probe at resume. */
	if (!bus_if)
		return;

	if (brcmf_debug_create_memdump(bus_if, NULL, 0) < 0)
		brcmf_dbg(TRACE, "failed to create coredump\n");
}

void brcmf_fw_crashed(struct device *dev)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr;

	/* May fire before brcmf_attach() wires up drvr, or after removal
	 * has cleared it; guard the derefs below (and the arming gate in
	 * brcmf_bus_schedule_reset() already checks drvr/->removing).
	 */
	if (!bus_if)
		return;
	drvr = bus_if->drvr;
	if (!drvr)
		return;

	bphy_err(drvr, "Firmware has halted or crashed\n");

	brcmf_dev_coredump(dev);

	brcmf_bus_schedule_reset(bus_if);
}

void brcmf_detach(struct device *dev)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;

	brcmf_dbg(TRACE, "Enter\n");

	if (drvr == NULL)
		return;

#ifdef CONFIG_INET
	unregister_inetaddr_notifier(&drvr->inetaddr_notifier);
#endif

#if IS_ENABLED(CONFIG_IPV6)
	unregister_inet6addr_notifier(&drvr->inet6addr_notifier);
#endif

	brcmf_bus_change_state(bus_if, BRCMF_BUS_DOWN);
	/* Stop event producers before draining their worker. */
	brcmf_bus_stop(drvr->bus_if);
	/* Drain IF events before their interfaces and protocol state go away. */
	brcmf_fweh_detach(drvr);
	if (drvr->config) {
		brcmf_cfg80211_awdl_stop(drvr->config);
		/* It reports joins on the primary interface removed below. */
		brcmf_cfg80211_join_watchdog_stop(drvr->config);
		brcmf_cfg80211_escan_stop(drvr->config);
		brcmf_btcoex_stop(drvr->config);
	}
	/* make sure primary interface removed last */
	brcmf_remove_iflist_range(drvr, BRCMF_MAX_IFS - 1, 0);

	brcmf_proto_detach(drvr);

	if (drvr->mon_if) {
		brcmf_net_detach(drvr->mon_if->ndev, false);
		drvr->mon_if = NULL;
	}

	if (drvr->config) {
		brcmf_p2p_detach(&drvr->config->p2p);
		brcmf_cfg80211_detach(drvr->config);
		drvr->config = NULL;
	}

	brcmf_fwvid_detach(drvr);
}

void brcmf_free(struct device *dev)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;

	if (!drvr)
		return;

	bus_if->drvr = NULL;

	kfree(drvr->ops);

	wiphy_free(drvr->wiphy);
}

s32 brcmf_iovar_data_set(struct device *dev, char *name, void *data, u32 len)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_if *ifp = bus_if->drvr->iflist[0];

	return brcmf_fil_iovar_data_set(ifp, name, data, len);
}

static int brcmf_get_pend_8021x_cnt(struct brcmf_if *ifp)
{
	return atomic_read(&ifp->pend_8021x_cnt);
}

int brcmf_netdev_wait_pend8021x(struct brcmf_if *ifp)
{
	struct brcmf_pub *drvr = ifp->drvr;
	int err;

	err = wait_event_timeout(ifp->pend_8021x_wait,
				 !brcmf_get_pend_8021x_cnt(ifp),
				 MAX_WAIT_FOR_8021X_TX);

	if (!err) {
		bphy_err(drvr, "Timed out waiting for no pending 802.1x packets\n");
		atomic_set(&ifp->pend_8021x_cnt, 0);
	}

	return !err;
}

void brcmf_bus_change_state(struct brcmf_bus *bus, enum brcmf_bus_state state)
{
	struct brcmf_pub *drvr = bus->drvr;
	int ifidx;

	brcmf_dbg(TRACE, "%d -> %d\n", bus->state, state);

	if (!drvr) {
		brcmf_dbg(INFO, "ignoring transition, bus not attached yet\n");
		return;
	}

	bus->state = state;

	for (ifidx = 0; ifidx < BRCMF_MAX_IFS; ifidx++)
		brcmf_txflowblock_if(drvr->iflist[ifidx],
				     BRCMF_NETIF_STOP_REASON_BUS,
				     state != BRCMF_BUS_UP);
}

int __init brcmf_core_init(void)
{
	int err;

	err = brcmf_sdio_register();
	if (err)
		return err;

	err = brcmf_usb_register();
	if (err)
		goto error_usb_register;

	err = brcmf_pcie_register();
	if (err)
		goto error_pcie_register;
	return 0;

error_pcie_register:
	brcmf_usb_exit();
error_usb_register:
	brcmf_sdio_exit();
	return err;
}

void __exit brcmf_core_exit(void)
{
	brcmf_sdio_exit();
	brcmf_usb_exit();
	brcmf_pcie_exit();
}

#if defined(CONFIG_KUNIT) && defined(CONFIG_BRCMFMAC_KUNIT_TEST)
#include <kunit/test.h>

static void brcmf_test_noop_work(struct work_struct *work)
{
}

static void brcmf_multicast_snapshot_test(struct kunit *test)
{
	static const u8 addr1[ETH_ALEN] = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
	static const u8 addr2[ETH_ALEN] = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb };
	struct net_device *ndev;
	u32 allmulti = 0, promisc = 0, mc_cnt = 0;
	size_t buflen = 0;
	__le32 cnt_le;
	char *buf;

	ndev = alloc_netdev(sizeof(struct brcmf_if), "brcmf_test%d",
			    NET_NAME_UNKNOWN, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);

	/* Registering the device would do this. */
	spin_lock_init(&ndev->addr_list_lock);
	ndev->flags |= IFF_ALLMULTI | IFF_PROMISC;
	KUNIT_ASSERT_EQ(test, dev_mc_add(ndev, addr1), 0);
	KUNIT_ASSERT_EQ(test, dev_mc_add(ndev, addr2), 0);

	buf = brcmf_snapshot_multicast_list(ndev, &allmulti, &promisc,
					    &mc_cnt, &buflen);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_EXPECT_EQ(test, allmulti, 1U);
	KUNIT_EXPECT_EQ(test, promisc, 1U);
	KUNIT_EXPECT_EQ(test, mc_cnt, 2U);
	KUNIT_EXPECT_EQ(test, buflen, sizeof(__le32) + 2 * ETH_ALEN);
	memcpy(&cnt_le, buf, sizeof(cnt_le));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cnt_le), 2U);
	KUNIT_EXPECT_EQ(test, memcmp(buf + sizeof(__le32), addr1, ETH_ALEN), 0);
	KUNIT_EXPECT_EQ(test,
			memcmp(buf + sizeof(__le32) + ETH_ALEN, addr2, ETH_ALEN), 0);
	kfree(buf);

	dev_mc_flush(ndev);
	free_netdev(ndev);
}

static void brcmf_netdev_uninit_cancels_works_test(struct kunit *test)
{
	struct net_device *ndev;
	struct brcmf_pub *drvr;
	struct brcmf_if *ifp;

	KUNIT_EXPECT_PTR_EQ(test, brcmf_netdev_ops_pri.ndo_uninit,
			    &brcmf_netdev_uninit);

	ndev = alloc_netdev(sizeof(struct brcmf_if), "brcmf_uninit%d",
			    NET_NAME_UNKNOWN, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	ifp = netdev_priv(ndev);
	ifp->drvr = drvr;
	INIT_WORK(&ifp->multicast_work, brcmf_test_noop_work);
	INIT_WORK(&ifp->ndoffload_work, brcmf_test_noop_work);
	schedule_work(&ifp->multicast_work);
	schedule_work(&ifp->ndoffload_work);

	brcmf_netdev_uninit(ndev);
	KUNIT_EXPECT_FALSE(test, work_pending(&ifp->multicast_work));
	KUNIT_EXPECT_FALSE(test, work_pending(&ifp->ndoffload_work));

	free_netdev(ndev);
}

struct brcmf_test_unlist {
	struct notifier_block nb;
	struct brcmf_pub drvr;
	struct net_device *ndev;
	bool listed_in_notifier;
	bool listed_at_free;
};

static struct brcmf_test_unlist *brcmf_test_unlist_cur;

static int brcmf_test_unlist_event(struct notifier_block *nb,
				   unsigned long event, void *ptr)
{
	struct brcmf_test_unlist *ctx =
		container_of(nb, struct brcmf_test_unlist, nb);

	if (event == NETDEV_UNREGISTER &&
	    netdev_notifier_info_to_dev(ptr) == ctx->ndev)
		ctx->listed_in_notifier = brcmf_get_ifp(&ctx->drvr, 1);
	return NOTIFY_DONE;
}

static void brcmf_test_unlist_free(struct net_device *ndev)
{
	struct brcmf_test_unlist *ctx = brcmf_test_unlist_cur;

	ctx->listed_at_free = ctx->drvr.iflist[2] || brcmf_get_ifp(&ctx->drvr, 1);
}

/* An interface can be looked up until its notifiers ran, not when it is freed. */
static void brcmf_netdev_unlisted_before_free_test(struct kunit *test)
{
	static const struct net_device_ops *const ops[] = {
		&brcmf_netdev_ops_pri,
		&brcmf_netdev_ops_awdl,
		&brcmf_netdev_ops_p2p,
	};
	struct brcmf_test_unlist *ctx;
	struct net_device *ndev;
	struct brcmf_if *ifp;
	int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	brcmf_test_unlist_cur = ctx;
	ctx->nb.notifier_call = brcmf_test_unlist_event;

	for (i = 0; i < ARRAY_SIZE(ops); i++) {
		ndev = alloc_netdev(sizeof(*ifp), "brcmf_unl%d", NET_NAME_UNKNOWN,
				    ether_setup);
		KUNIT_ASSERT_NOT_NULL(test, ndev);
		ifp = netdev_priv(ndev);
		ifp->ndev = ndev;
		ifp->drvr = &ctx->drvr;
		ifp->ifidx = 1;
		ifp->bsscfgidx = 2;
		INIT_WORK(&ifp->multicast_work, brcmf_test_noop_work);
		INIT_WORK(&ifp->ndoffload_work, brcmf_test_noop_work);
		ctx->ndev = ndev;
		ctx->drvr.if2bss[1] = 2;
		ctx->drvr.iflist[2] = ifp;
		ctx->listed_in_notifier = false;
		ctx->listed_at_free = true;
		ndev->netdev_ops = ops[i];
		ndev->needs_free_netdev = true;
		ndev->priv_destructor = brcmf_test_unlist_free;
		eth_hw_addr_random(ndev);
		KUNIT_ASSERT_EQ(test, register_netdev(ndev), 0);
		KUNIT_ASSERT_EQ(test, register_netdevice_notifier(&ctx->nb), 0);

		brcmf_net_detach(ndev, false);
		ctx->ndev = NULL;
		unregister_netdevice_notifier(&ctx->nb);
		KUNIT_EXPECT_TRUE_MSG(test, ctx->listed_in_notifier, "ops %d", i);
		KUNIT_EXPECT_FALSE_MSG(test, ctx->listed_at_free, "ops %d", i);
	}
}

#if IS_ENABLED(CONFIG_IPV6)
static struct in6_addr brcmf_test_make_in6(u8 id)
{
	struct in6_addr addr = {};

	addr.s6_addr[0] = 0xfd;
	addr.s6_addr[1] = 0x99;
	addr.s6_addr[15] = id;
	return addr;
}

static void brcmf_ndtable_down_any_no_underflow_test(struct kunit *test)
{
	struct brcmf_if *ifp;
	struct in6_addr addr1 = brcmf_test_make_in6(1);
	struct in6_addr missing = brcmf_test_make_in6(99);

	ifp = kunit_kzalloc(test, sizeof(*ifp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ifp);
	spin_lock_init(&ifp->ndoffload_lock);

	/* NETDEV_DOWN for :: on empty table must not underflow u8 idx to 255. */
	KUNIT_EXPECT_FALSE(test,
			   brcmf_ndtable_update_addr(ifp, &in6addr_any,
						     NETDEV_DOWN));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)0);

	/* NETDEV_UP for :: must be ignored as well. */
	KUNIT_EXPECT_FALSE(test,
			   brcmf_ndtable_update_addr(ifp, &in6addr_any,
						     NETDEV_UP));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)0);

	/* NETDEV_DOWN for :: with idx==1 must not match unused zero slot 1. */
	KUNIT_EXPECT_TRUE(test,
			  brcmf_ndtable_update_addr(ifp, &addr1, NETDEV_UP));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)1);
	KUNIT_EXPECT_FALSE(test,
			   brcmf_ndtable_update_addr(ifp, &in6addr_any,
						     NETDEV_DOWN));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)1);
	KUNIT_EXPECT_TRUE(test, ipv6_addr_equal(&ifp->ipv6_addr_tbl[0], &addr1));

	/* NETDEV_DOWN for an absent address must leave the table intact. */
	KUNIT_EXPECT_FALSE(test,
			   brcmf_ndtable_update_addr(ifp, &missing,
						     NETDEV_DOWN));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)1);
	KUNIT_EXPECT_TRUE(test, ipv6_addr_equal(&ifp->ipv6_addr_tbl[0], &addr1));
}

static void brcmf_ndtable_fifo_and_duplicates_test(struct kunit *test)
{
	struct brcmf_if *ifp;
	struct in6_addr addrs[NDOL_MAX_ENTRIES + 2];
	int i;

	ifp = kunit_kzalloc(test, sizeof(*ifp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ifp);
	spin_lock_init(&ifp->ndoffload_lock);

	for (i = 0; i < ARRAY_SIZE(addrs); i++)
		addrs[i] = brcmf_test_make_in6(i + 1);

	/* Duplicate NETDEV_UP is a no-op. */
	KUNIT_EXPECT_TRUE(test,
			  brcmf_ndtable_update_addr(ifp, &addrs[0], NETDEV_UP));
	KUNIT_EXPECT_FALSE(test,
			   brcmf_ndtable_update_addr(ifp, &addrs[0], NETDEV_UP));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)1);

	/* Insert remaining addresses past NDOL_MAX_ENTRIES to exercise FIFO eviction. */
	for (i = 1; i < ARRAY_SIZE(addrs); i++)
		KUNIT_EXPECT_TRUE(test,
				  brcmf_ndtable_update_addr(ifp, &addrs[i],
							    NETDEV_UP));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)NDOL_MAX_ENTRIES);
	for (i = 0; i < NDOL_MAX_ENTRIES; i++)
		KUNIT_EXPECT_TRUE(test,
				  ipv6_addr_equal(&ifp->ipv6_addr_tbl[i],
						  &addrs[i + 2]));

	/* Unknown event is ignored. */
	KUNIT_EXPECT_FALSE(test,
			   brcmf_ndtable_update_addr(ifp, &addrs[2],
						     NETDEV_CHANGE));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)NDOL_MAX_ENTRIES);

	/* Remove middle entry; trailing slot is zeroed and duplicate DOWN is a no-op. */
	KUNIT_EXPECT_TRUE(test,
			  brcmf_ndtable_update_addr(ifp, &addrs[5],
						    NETDEV_DOWN));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)(NDOL_MAX_ENTRIES - 1));
	KUNIT_EXPECT_TRUE(test, ipv6_addr_any(&ifp->ipv6_addr_tbl[NDOL_MAX_ENTRIES - 1]));
	KUNIT_EXPECT_FALSE(test,
			   brcmf_ndtable_update_addr(ifp, &addrs[5],
						     NETDEV_DOWN));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)(NDOL_MAX_ENTRIES - 1));

	/* Drain remaining entries and confirm no underflow on extra DOWN. */
	for (i = 2; i < ARRAY_SIZE(addrs); i++) {
		if (i == 5)
			continue;
		KUNIT_EXPECT_TRUE(test,
				  brcmf_ndtable_update_addr(ifp, &addrs[i],
							    NETDEV_DOWN));
	}
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)0);
	for (i = 0; i < NDOL_MAX_ENTRIES; i++)
		KUNIT_EXPECT_TRUE(test, ipv6_addr_any(&ifp->ipv6_addr_tbl[i]));
	KUNIT_EXPECT_FALSE(test,
			   brcmf_ndtable_update_addr(ifp, &addrs[2],
						     NETDEV_DOWN));
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)0);
}

static void brcmf_ndtable_snapshot_and_notifier_test(struct kunit *test)
{
	struct net_device *ndev;
	struct brcmf_pub *drvr;
	struct brcmf_if *ifp;
	struct inet6_dev idev = {};
	struct inet6_ifaddr ifa = {};
	struct in6_addr snap[NDOL_MAX_ENTRIES];
	struct in6_addr addr1 = brcmf_test_make_in6(10);
	struct in6_addr addr2 = brcmf_test_make_in6(11);
	struct in6_addr addr3 = brcmf_test_make_in6(12);
	u8 count;

	ndev = alloc_netdev(sizeof(struct brcmf_if), "brcmf_nd%d",
			    NET_NAME_UNKNOWN, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);

	ifp = netdev_priv(ndev);
	ifp->ndev = ndev;
	ifp->drvr = drvr;
	drvr->iflist[0] = ifp;
	spin_lock_init(&ifp->ndoffload_lock);
	INIT_WORK(&ifp->ndoffload_work, brcmf_test_noop_work);

	idev.dev = ndev;
	ifa.idev = &idev;

	/* Notifier with :: DOWN must not underflow or schedule work. */
	ifa.addr = in6addr_any;
	KUNIT_EXPECT_EQ(test,
			brcmf_inet6addr_changed(&drvr->inet6addr_notifier,
						NETDEV_DOWN, &ifa),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, ifp->ipv6addr_idx, (u8)0);
	KUNIT_EXPECT_FALSE(test, work_pending(&ifp->ndoffload_work));

	/* Real address UP populates table and snapshots cleanly. */
	ifa.addr = addr1;
	KUNIT_EXPECT_EQ(test,
			brcmf_inet6addr_changed(&drvr->inet6addr_notifier,
						NETDEV_UP, &ifa),
			NOTIFY_OK);
	cancel_work_sync(&ifp->ndoffload_work);
	KUNIT_EXPECT_TRUE(test,
			  brcmf_ndtable_update_addr(ifp, &addr2, NETDEV_UP));
	KUNIT_EXPECT_TRUE(test,
			  brcmf_ndtable_update_addr(ifp, &addr3, NETDEV_UP));

	memset(snap, 0, sizeof(snap));
	count = brcmf_ndtable_snapshot(ifp, snap);
	KUNIT_EXPECT_EQ(test, count, (u8)3);
	KUNIT_EXPECT_TRUE(test, ipv6_addr_equal(&snap[0], &addr1));
	KUNIT_EXPECT_TRUE(test, ipv6_addr_equal(&snap[1], &addr2));
	KUNIT_EXPECT_TRUE(test, ipv6_addr_equal(&snap[2], &addr3));

	/* Snapshot must clamp out-of-range idx strictly to NDOL_MAX_ENTRIES. */
	ifp->ipv6addr_idx = U8_MAX;
	count = brcmf_ndtable_snapshot(ifp, snap);
	KUNIT_EXPECT_EQ(test, count, (u8)NDOL_MAX_ENTRIES);

	cancel_work_sync(&ifp->ndoffload_work);
	free_netdev(ndev);
}
#endif

struct brcmf_test_reset {
	struct brcmf_pub drvr;
	struct brcmf_bus bus;
	struct completion started;
	bool got_lock;
	int runs;
};

static struct brcmf_test_reset *brcmf_test_reset_init(struct kunit *test,
						      work_func_t reset)
{
	struct brcmf_test_reset *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mutex_init(&ctx->bus.bus_reset_lock);
	init_completion(&ctx->started);
	ctx->bus.drvr = &ctx->drvr;
	ctx->drvr.bus_if = &ctx->bus;
	INIT_WORK(&ctx->drvr.bus_reset, reset);
	return ctx;
}

/* Does what the interrupt thread does that a reset waits for. */
static void brcmf_test_reset_takes_lock(struct work_struct *work)
{
	struct brcmf_test_reset *ctx =
		container_of(work, struct brcmf_test_reset, drvr.bus_reset);
	int i;

	complete(&ctx->started);
	for (i = 0; i < 100 && !READ_ONCE(ctx->bus.removing); i++)
		msleep(20);
	for (i = 0; i < 20 && !ctx->got_lock; i++) {
		msleep(20);
		ctx->got_lock = mutex_trylock(&ctx->bus.bus_reset_lock);
	}
	if (ctx->got_lock)
		mutex_unlock(&ctx->bus.bus_reset_lock);
}

static void brcmf_bus_cancel_reset_drops_lock_test(struct kunit *test)
{
	struct brcmf_test_reset *ctx =
		brcmf_test_reset_init(test, brcmf_test_reset_takes_lock);

	brcmf_bus_schedule_reset(&ctx->bus);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->started, 5 * HZ), 0);
	brcmf_bus_cancel_reset_work(&ctx->bus);
	KUNIT_EXPECT_TRUE(test, ctx->got_lock);

	/* Nothing may arm the work while the device goes away. */
	brcmf_bus_schedule_reset(&ctx->bus);
	KUNIT_EXPECT_FALSE(test, work_pending(&ctx->drvr.bus_reset));
}

/* Runs into a second reset request before it marks the setup as running. */
static void brcmf_test_reset_begins_setup(struct work_struct *work)
{
	struct brcmf_test_reset *ctx =
		container_of(work, struct brcmf_test_reset, drvr.bus_reset);

	/* The limit ends the test when the requests do queue the work. */
	if (++ctx->runs < 5) {
		brcmf_bus_schedule_reset(&ctx->bus);
		brcmf_bus_setup_begin(&ctx->bus);
		brcmf_bus_schedule_reset(&ctx->bus);
	}
	complete(&ctx->started);
}

static void brcmf_bus_reset_waits_for_setup_test(struct kunit *test)
{
	struct brcmf_test_reset *ctx =
		brcmf_test_reset_init(test, brcmf_test_reset_begins_setup);

	/* One reset runs; requests until its setup has ended queue nothing. */
	brcmf_bus_schedule_reset(&ctx->bus);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->started, 5 * HZ), 0);
	msleep(100);
	flush_work(&ctx->drvr.bus_reset);
	KUNIT_EXPECT_EQ(test, ctx->runs, 1);
	brcmf_bus_schedule_reset(&ctx->bus);
	msleep(100);
	KUNIT_EXPECT_EQ(test, ctx->runs, 1);

	/* A crash after the setup resets the bus again. */
	brcmf_bus_setup_end(&ctx->bus);
	reinit_completion(&ctx->started);
	brcmf_bus_schedule_reset(&ctx->bus);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->started, 5 * HZ), 0);
	flush_work(&ctx->drvr.bus_reset);
	KUNIT_EXPECT_EQ(test, ctx->runs, 2);

	brcmf_bus_cancel_reset_work(&ctx->bus);
}

static void brcmf_bus_retry_reset_test(struct kunit *test)
{
	struct brcmf_test_reset *ctx =
		brcmf_test_reset_init(test, brcmf_test_reset_begins_setup);

	/* Ending a failed setup atomically queues a recovery reset. */
	brcmf_bus_setup_begin(&ctx->bus);
	KUNIT_EXPECT_TRUE(test, brcmf_bus_retry_reset(&ctx->bus));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->started, 5 * HZ), 0);
	flush_work(&ctx->drvr.bus_reset);
	KUNIT_EXPECT_EQ(test, ctx->runs, 1);

	/* Once removal starts, retry refuses and leaves setup_running set. */
	brcmf_bus_cancel_reset_work(&ctx->bus);
	brcmf_bus_setup_begin(&ctx->bus);
	KUNIT_EXPECT_FALSE(test, brcmf_bus_retry_reset(&ctx->bus));
	KUNIT_EXPECT_TRUE(test, ctx->bus.setup_running);
	KUNIT_EXPECT_FALSE(test, work_pending(&ctx->drvr.bus_reset));
}

static struct kunit_case brcmf_bus_reset_cases[] = {
	KUNIT_CASE(brcmf_bus_cancel_reset_drops_lock_test),
	KUNIT_CASE(brcmf_bus_reset_waits_for_setup_test),
	KUNIT_CASE(brcmf_bus_retry_reset_test),
	{}
};

static struct kunit_suite brcmf_bus_reset_suite = {
	.name = "brcmfmac-bus-reset",
	.test_cases = brcmf_bus_reset_cases,
};

static struct kunit_case brcmf_multicast_teardown_cases[] = {
	KUNIT_CASE(brcmf_multicast_snapshot_test),
	KUNIT_CASE(brcmf_netdev_uninit_cancels_works_test),
	KUNIT_CASE(brcmf_netdev_unlisted_before_free_test),
#if IS_ENABLED(CONFIG_IPV6)
	KUNIT_CASE(brcmf_ndtable_down_any_no_underflow_test),
	KUNIT_CASE(brcmf_ndtable_fifo_and_duplicates_test),
	KUNIT_CASE(brcmf_ndtable_snapshot_and_notifier_test),
#endif
	{}
};

static struct kunit_suite brcmf_multicast_teardown_suite = {
	.name = "brcmfmac-multicast-teardown",
	.test_cases = brcmf_multicast_teardown_cases,
};

static void brcmf_mon_rx_hw_hdr_bounds_test(struct kunit *test)
{
	struct net_device *ndev;
	struct brcmf_pub *drvr;
	struct brcmf_mp_device *settings;
	struct brcmf_if *ifp;
	struct sk_buff *skb;
	struct wlc_d11rxhdr *hdr;
	const unsigned int base_off = sizeof(struct wlc_d11rxhdr) + D11_PHY_HDR_LEN;

	ndev = alloc_netdev(sizeof(*ifp), "brcmf_mon%d", NET_NAME_UNKNOWN,
			    ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	settings = kunit_kzalloc(test, sizeof(*settings), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_NOT_NULL(test, settings);

	settings->iapp = true;
	drvr->settings = settings;
	drvr->feat_flags = BIT(BRCMF_FEAT_MONITOR_FMT_HW_RX_HDR);
	ifp = netdev_priv(ndev);
	ifp->ndev = ndev;
	ifp->drvr = drvr;

	/* Frame shorter than wlc_d11rxhdr must be dropped cleanly. */
	skb = alloc_skb(sizeof(*hdr) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, sizeof(*hdr) - 1);
	brcmf_netif_mon_rx(ifp, skb);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_errors, 1UL);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_dropped, 1UL);

	/* Frame shorter than offset + 4 trailer bytes must be dropped. */
	skb = alloc_skb(base_off + 3, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, base_off + 3);
	brcmf_netif_mon_rx(ifp, skb);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_errors, 2UL);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_dropped, 2UL);

	/* RXS_PBPRES adds 2 pad bytes; base_off + 4 is now 2 bytes too short. */
	skb = alloc_skb(base_off + 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hdr = skb_put_zero(skb, base_off + 4);
	hdr->rxhdr.RxStatus1 = cpu_to_le16(RXS_PBPRES);
	brcmf_netif_mon_rx(ifp, skb);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_errors, 3UL);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_dropped, 3UL);

	/* Valid HW RX header + PBPRES pad + payload + 4-byte trailer succeeds. */
	skb = alloc_skb(base_off + 2 + 12 + 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hdr = skb_put_zero(skb, base_off + 2 + 12 + 4);
	hdr->rxhdr.RxStatus1 = cpu_to_le16(RXS_PBPRES);
	brcmf_netif_mon_rx(ifp, skb);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_errors, 3UL);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_dropped, 3UL);

	free_netdev(ndev);
}

static void brcmf_mon_rx_default_headroom_and_trim_test(struct kunit *test)
{
	struct net_device *ndev;
	struct brcmf_pub *drvr;
	struct brcmf_mp_device *settings;
	struct brcmf_if *ifp;
	struct sk_buff *skb, *clone;

	ndev = alloc_netdev(sizeof(*ifp), "brcmf_mon%d", NET_NAME_UNKNOWN,
			    ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	settings = kunit_kzalloc(test, sizeof(*settings), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_NOT_NULL(test, settings);

	settings->iapp = true;
	drvr->settings = settings;
	ifp = netdev_priv(ndev);
	ifp->ndev = ndev;
	ifp->drvr = drvr;

	/* Frame shorter than 4-byte trailer must drop without underflow. */
	skb = alloc_skb(3, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, 3);
	brcmf_netif_mon_rx(ifp, skb);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_errors, 1UL);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_dropped, 1UL);

	/* Zero-headroom skb must expand headroom via skb_cow_head without panic. */
	skb = alloc_skb(12, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	KUNIT_ASSERT_EQ(test, skb_headroom(skb), 0U);
	skb_put_zero(skb, 12);
	brcmf_netif_mon_rx(ifp, skb);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_errors, 1UL);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_dropped, 1UL);

	/* Cloned skb with headroom must cow cleanly without altering clone. */
	skb = alloc_skb(32, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_reserve(skb, 16);
	memset(skb_put(skb, 12), 0x5a, 12);
	clone = skb_clone(skb, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone);
	brcmf_netif_mon_rx(ifp, skb);
	KUNIT_EXPECT_EQ(test, ndev->stats.rx_errors, 1UL);
	KUNIT_EXPECT_EQ(test, clone->len, 12U);
	KUNIT_EXPECT_EQ(test, clone->data[0], (u8)0x5a);
	consume_skb(clone);

	free_netdev(ndev);
}

static void brcmf_net_attach_fail_clears_if2bss_test(struct kunit *test)
{
	struct net_device *ndev;
	struct brcmf_pub *drvr;
	struct brcmf_cfg80211_info *cfg;
	struct wiphy *wiphy;
	struct brcmf_if *ifp;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	wiphy = kunit_kzalloc(test, sizeof(*wiphy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);

	wiphy_net_set(wiphy, &init_net);
	cfg->wiphy = wiphy;
	drvr->config = cfg;
	drvr->wiphy = wiphy;

	/* '/' in device name forces register_netdev() to fail deterministically. */
	ndev = alloc_netdev(sizeof(*ifp), "bad/name", NET_NAME_UNKNOWN,
			    ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	ifp = netdev_priv(ndev);
	ifp->ndev = ndev;
	ifp->drvr = drvr;
	ifp->ifidx = 1;
	ifp->bsscfgidx = 2;
	eth_random_addr(ifp->mac_addr);
	drvr->iflist[2] = ifp;
	drvr->if2bss[1] = 2;

	KUNIT_EXPECT_EQ(test, brcmf_net_attach(ifp, false), -EBADE);
	KUNIT_EXPECT_NULL(test, drvr->iflist[2]);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[1], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_NULL(test, ndev->netdev_ops);

	/* Same cleanup invariant for brcmf_net_p2p_attach() failure path. */
	drvr->iflist[2] = ifp;
	drvr->if2bss[1] = 2;
	KUNIT_EXPECT_EQ(test, brcmf_net_p2p_attach(ifp), -EBADE);
	KUNIT_EXPECT_NULL(test, drvr->iflist[2]);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[1], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_NULL(test, ndev->netdev_ops);

	free_netdev(ndev);
}

static const struct cfg80211_ops brcmf_test_bus_started_cfg_ops = {};
static const struct brcmf_bus_ops brcmf_test_bus_started_bus_ops = {};
static struct ieee80211_rate brcmf_test_bus_started_rates[] = {
	{ .bitrate = 10, .hw_value = 0 },
	{ .bitrate = 20, .hw_value = 1 },
	{ .bitrate = 55, .hw_value = 2 },
	{ .bitrate = 110, .hw_value = 3 },
};

static unsigned int brcmf_test_proto_del_if_calls;
static unsigned int brcmf_test_p2p_disc_disable_calls;
static bool brcmf_test_signal_if_del_on_p2p_disc;
static bool brcmf_test_saw_non_netdev_locked;

static void brcmf_test_proto_del_if(struct brcmf_if *ifp)
{
	brcmf_test_proto_del_if_calls++;
	if (!ifp->ndev && ifp->drvr && ifp->drvr->wiphy)
		brcmf_test_saw_non_netdev_locked =
			rtnl_is_locked() &&
			mutex_is_locked(&ifp->drvr->wiphy->mtx);
}

static int brcmf_test_proto_dcmd_noop(struct brcmf_pub *drvr, int ifidx,
				      uint cmd, void *buf, uint len,
				      int *fwerr)
{
	if (fwerr)
		*fwerr = 0;
	if (cmd == BRCMF_C_SET_VAR && buf &&
	    len >= sizeof("p2p_disc") + sizeof(__le32) &&
	    !strcmp(buf, "p2p_disc")) {
		__le32 val;

		memcpy(&val, (const u8 *)buf + sizeof("p2p_disc"), sizeof(val));
		if (val == 0) {
			brcmf_test_p2p_disc_disable_calls++;
			if (brcmf_test_signal_if_del_on_p2p_disc &&
			    drvr->config) {
				struct brcmf_cfg80211_vif_event *ev =
					&drvr->config->vif_event;

				spin_lock(&ev->vif_event_lock);
				ev->action = BRCMF_E_IF_DEL;
				spin_unlock(&ev->vif_event_lock);
				wake_up(&ev->vif_wq);
			}
		}
	}
	return 0;
}

static void brcmf_test_noop_wiphy_work(struct wiphy *wiphy,
				       struct wiphy_work *work)
{
}

static void brcmf_test_noop_timer(struct timer_list *t)
{
}

struct brcmf_test_wiphy_state {
	struct wiphy *wiphy;
	bool cfg_attached;
};

static void brcmf_test_wiphy_cleanup(void *data)
{
	struct brcmf_test_wiphy_state *st = data;
	struct wiphy *wiphy = st->wiphy;
	struct brcmf_pub *drvr = wiphy_priv(wiphy);

	if (st->cfg_attached && drvr->config) {
		brcmf_bus_started_cleanup(drvr, NULL, NULL, true);
	} else if (!st->cfg_attached) {
		if (wiphy->registered)
			wiphy_unregister(wiphy);
		if (wiphy->bands[NL80211_BAND_2GHZ]) {
			kfree(wiphy->bands[NL80211_BAND_2GHZ]->channels);
			kfree(wiphy->bands[NL80211_BAND_2GHZ]);
		}
	}
	wiphy_free(wiphy);
}

static struct brcmf_cfg80211_info *
brcmf_test_init_live_cfg(struct kunit *test, struct brcmf_pub **drvr_out,
			 struct brcmf_bus *bus, struct brcmf_proto *proto)
{
	struct brcmf_test_wiphy_state *st;
	struct wiphy *wiphy;
	struct ieee80211_supported_band *sband;
	struct ieee80211_channel *ch;
	struct brcmf_pub *drvr;
	struct brcmf_cfg80211_info *cfg;
	int i;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	wiphy = wiphy_new_nm(&brcmf_test_bus_started_cfg_ops, sizeof(*drvr),
			     "brcmf-bus-test");
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	st->wiphy = wiphy;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  brcmf_test_wiphy_cleanup, st),
			0);

	sband = kzalloc_obj(*sband);
	ch = kzalloc_obj(*ch);
	KUNIT_ASSERT_NOT_NULL(test, sband);
	KUNIT_ASSERT_NOT_NULL(test, ch);
	ch->band = NL80211_BAND_2GHZ;
	ch->center_freq = 2412;
	ch->hw_value = 1;
	sband->channels = ch;
	sband->n_channels = 1;
	sband->bitrates = brcmf_test_bus_started_rates;
	sband->n_bitrates = ARRAY_SIZE(brcmf_test_bus_started_rates);
	wiphy->bands[NL80211_BAND_2GHZ] = sband;
	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) |
				 BIT(NL80211_IFTYPE_P2P_DEVICE) |
				 BIT(NL80211_IFTYPE_AP);

	/* Real heap cfg so KASAN/SLUB_DEBUG trap any post-detach vif_list UAF. */
	cfg = kzalloc_obj(*cfg);
	KUNIT_ASSERT_NOT_NULL(test, cfg);

	drvr = wiphy_priv(wiphy);
	for (i = 0; i < ARRAY_SIZE(drvr->if2bss); i++)
		drvr->if2bss[i] = BRCMF_BSSIDX_INVALID;
	mutex_init(&drvr->proto_block);
	bus->ops = &brcmf_test_bus_started_bus_ops;
	bus->drvr = drvr;
	bus->state = BRCMF_BUS_UP;
	proto->del_if = brcmf_test_proto_del_if;
	proto->set_dcmd = brcmf_test_proto_dcmd_noop;
	proto->query_dcmd = brcmf_test_proto_dcmd_noop;
	drvr->wiphy = wiphy;
	drvr->bus_if = bus;
	drvr->proto = proto;

	cfg->wiphy = wiphy;
	cfg->pub = drvr;
	INIT_LIST_HEAD(&cfg->vif_list);
	init_waitqueue_head(&cfg->vif_event.vif_wq);
	spin_lock_init(&cfg->vif_event.vif_event_lock);
	mutex_init(&cfg->usr_sync);
	mutex_init(&cfg->ps_nap.lock);
	wiphy_delayed_work_init(&cfg->awdl_timeout, brcmf_test_noop_wiphy_work);
	wiphy_work_init(&cfg->awdl_cleanup, brcmf_test_noop_wiphy_work);
	wiphy_delayed_work_init(&cfg->join_watchdog,
				brcmf_test_noop_wiphy_work);
	INIT_DEFERRABLE_WORK(&cfg->ps_nap.work, brcmf_test_noop_work);
	timer_setup(&cfg->escan_timeout, brcmf_test_noop_timer, 0);
	INIT_WORK(&cfg->escan_timeout_work, brcmf_test_noop_work);
	cfg->p2p.cfg = cfg;
	INIT_WORK(&cfg->p2p.afx_hdl.afx_work, brcmf_test_noop_work);
	init_completion(&cfg->p2p.afx_hdl.act_frm_scan);
	init_completion(&cfg->p2p.wait_next_af);
	init_completion(&cfg->p2p.send_af_done);

	if (wiphy_register(wiphy) != 0) {
		kfree(cfg);
		KUNIT_FAIL_AND_ABORT(test, "wiphy_register failed");
	}

	drvr->config = cfg;
	st->cfg_attached = true;
	*drvr_out = drvr;
	return cfg;
}

static struct brcmf_if *
brcmf_test_alloc_vif_ifp(struct kunit *test, struct brcmf_pub *drvr,
			 struct brcmf_cfg80211_info *cfg, const char *name,
			 s32 bsscfgidx, s32 ifidx, enum nl80211_iftype iftype)
{
	struct net_device *ndev;
	struct brcmf_if *ifp;
	struct brcmf_cfg80211_vif *vif;

	ndev = alloc_netdev(sizeof(*ifp), name, NET_NAME_UNKNOWN, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	ndev->needs_free_netdev = true;

	ifp = netdev_priv(ndev);
	ifp->ndev = ndev;
	ifp->drvr = drvr;
	ifp->bsscfgidx = bsscfgidx;
	ifp->ifidx = ifidx;
	eth_random_addr(ifp->mac_addr);

	if (cfg) {
		vif = kzalloc_obj(*vif);
		KUNIT_ASSERT_NOT_NULL(test, vif);
		vif->ifp = ifp;
		vif->wdev.wiphy = cfg->wiphy;
		vif->wdev.netdev = ndev;
		vif->wdev.iftype = iftype;
		ndev->ieee80211_ptr = &vif->wdev;
		SET_NETDEV_DEV(ndev, wiphy_dev(cfg->wiphy));
		list_add_tail(&vif->list, &cfg->vif_list);
		ifp->vif = vif;
	}

	drvr->iflist[bsscfgidx] = ifp;
	drvr->if2bss[ifidx] = bsscfgidx;
	return ifp;
}

static void brcmf_bus_started_cleanup_order_and_p2p_test(struct kunit *test)
{
	struct brcmf_bus *bus;
	struct brcmf_proto *proto;
	struct brcmf_pub *drvr;
	struct brcmf_cfg80211_info *cfg;
	struct brcmf_if *ifp, *p2p_ifp, *extra_ifp;
	struct brcmf_cfg80211_vif *p2p_vif;
	int i;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, proto);
	brcmf_test_signal_if_del_on_p2p_disc = false;

	/*
	 * Scenario A: brcmf_net_attach(ifp) failed while p2p_enable created
	 * drvr->iflist[1], leaving unlisted_ifp = ifp and ifp->vif on
	 * cfg->vif_list. Cleanup must detach iflist[1], p2p, and ifp before
	 * kfree(cfg).
	 */
	brcmf_test_proto_del_if_calls = 0;
	cfg = brcmf_test_init_live_cfg(test, &drvr, bus, proto);
	ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "bad/pri", 0, 0,
				       NL80211_IFTYPE_STATION);
	p2p_ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "p2p%d", 1, 1,
					   NL80211_IFTYPE_P2P_DEVICE);
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_PRIMARY].vif = ifp->vif;
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif = p2p_ifp->vif;

	KUNIT_ASSERT_EQ(test, brcmf_net_attach(ifp, false), -EBADE);
	KUNIT_ASSERT_NULL(test, drvr->iflist[0]);
	KUNIT_ASSERT_NOT_NULL(test, drvr->iflist[1]);

	brcmf_bus_started_cleanup(drvr, ifp, NULL, true);
	KUNIT_EXPECT_NULL(test, drvr->config);
	KUNIT_EXPECT_NULL(test, drvr->iflist[0]);
	KUNIT_EXPECT_NULL(test, drvr->iflist[1]);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[0], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[1], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_EQ(test, brcmf_test_proto_del_if_calls, 2U);

	/*
	 * Scenario B: brcmf_net_attach(ifp) succeeded (registered netdev),
	 * then brcmf_net_p2p_attach(p2p_ifp) failed and cleared iflist[1]
	 * while leaving p2p_ifp->ndev allocated and DEVICE.vif populated.
	 * Cleanup must still run brcmf_p2p_deinit_discovery() before freeing
	 * unlisted_p2p_ifp without hitting WARN_ON(iflist != ifp).
	 */
	brcmf_test_proto_del_if_calls = 0;
	brcmf_test_p2p_disc_disable_calls = 0;
	cfg = brcmf_test_init_live_cfg(test, &drvr, bus, proto);
	ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "brcmfk%d", 0, 0,
				       NL80211_IFTYPE_STATION);
	p2p_ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "bad/p2p", 1, 1,
					   NL80211_IFTYPE_P2P_DEVICE);
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_PRIMARY].vif = ifp->vif;
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif = p2p_ifp->vif;

	KUNIT_ASSERT_EQ(test, brcmf_net_attach(ifp, false), 0);
	KUNIT_ASSERT_EQ(test, brcmf_net_p2p_attach(p2p_ifp), -EBADE);
	KUNIT_ASSERT_NULL(test, drvr->iflist[1]);

	brcmf_bus_started_cleanup(drvr, NULL, p2p_ifp, true);
	KUNIT_EXPECT_NULL(test, drvr->config);
	KUNIT_EXPECT_NULL(test, drvr->iflist[0]);
	KUNIT_EXPECT_NULL(test, drvr->iflist[1]);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[0], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[1], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_EQ(test, brcmf_test_proto_del_if_calls, 2U);
	KUNIT_EXPECT_EQ(test, brcmf_test_p2p_disc_disable_calls, 1U);

	/*
	 * Scenario C: brcmf_net_attach(ifp) and brcmf_net_p2p_attach(p2p_ifp)
	 * succeeded, then a concurrent removal freed p2p_ifp before notifier
	 * registration failed. Cleanup receives unlisted_p2p_ifp = NULL and
	 * must not touch the freed p2p_ifp.
	 */
	brcmf_test_proto_del_if_calls = 0;
	cfg = brcmf_test_init_live_cfg(test, &drvr, bus, proto);
	ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "brcmfk%d", 0, 0,
				       NL80211_IFTYPE_STATION);
	p2p_ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "p2pk%d", 1, 1,
					   NL80211_IFTYPE_P2P_DEVICE);
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_PRIMARY].vif = ifp->vif;
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif = p2p_ifp->vif;

	KUNIT_ASSERT_EQ(test, brcmf_net_attach(ifp, false), 0);
	KUNIT_ASSERT_EQ(test, brcmf_net_p2p_attach(p2p_ifp), 0);
	brcmf_remove_interface(p2p_ifp, false);
	KUNIT_ASSERT_NULL(test, drvr->iflist[1]);
	KUNIT_ASSERT_NULL(test, cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif);

	brcmf_bus_started_cleanup(drvr, NULL, NULL, true);
	KUNIT_EXPECT_NULL(test, drvr->config);
	KUNIT_EXPECT_NULL(test, drvr->iflist[0]);
	KUNIT_EXPECT_NULL(test, drvr->iflist[1]);
	KUNIT_EXPECT_EQ(test, brcmf_test_proto_del_if_calls, 2U);

	/*
	 * Scenario D: live wiphy with a dynamic non-netdev P2P_DEVICE at
	 * iflist[1] and an extra netdev interface at iflist[2]. Cleanup must
	 * remove iflist[2] and tear down non-netdev iflist[1] under RTNL +
	 * wiphy_lock before kfree(cfg).
	 */
	brcmf_test_proto_del_if_calls = 0;
	brcmf_test_saw_non_netdev_locked = false;
	cfg = brcmf_test_init_live_cfg(test, &drvr, bus, proto);
	ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "brcmfk%d", 0, 0,
				       NL80211_IFTYPE_STATION);
	extra_ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "brcmfap%d", 2, 2,
					     NL80211_IFTYPE_AP);
	KUNIT_ASSERT_EQ(test, brcmf_net_attach(ifp, false), 0);
	KUNIT_ASSERT_EQ(test, brcmf_net_attach(extra_ifp, false), 0);

	p2p_ifp = kzalloc_obj(*p2p_ifp);
	p2p_vif = kzalloc_obj(*p2p_vif);
	KUNIT_ASSERT_NOT_NULL(test, p2p_ifp);
	KUNIT_ASSERT_NOT_NULL(test, p2p_vif);
	p2p_ifp->drvr = drvr;
	p2p_ifp->bsscfgidx = 1;
	p2p_ifp->ifidx = 1;
	p2p_ifp->vif = p2p_vif;
	p2p_vif->ifp = p2p_ifp;
	p2p_vif->wdev.wiphy = cfg->wiphy;
	p2p_vif->wdev.iftype = NL80211_IFTYPE_P2P_DEVICE;
	eth_random_addr(p2p_vif->wdev.address);
	list_add_tail(&p2p_vif->list, &cfg->vif_list);
	drvr->iflist[1] = p2p_ifp;
	drvr->if2bss[1] = 1;
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_PRIMARY].vif = ifp->vif;
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif = p2p_vif;

	brcmf_bus_started_cleanup(drvr, NULL, NULL, true);
	KUNIT_EXPECT_TRUE(test, brcmf_test_saw_non_netdev_locked);
	KUNIT_EXPECT_NULL(test, drvr->config);
	KUNIT_EXPECT_NULL(test, drvr->iflist[0]);
	KUNIT_EXPECT_NULL(test, drvr->iflist[1]);
	KUNIT_EXPECT_NULL(test, drvr->iflist[2]);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[0], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[1], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[2], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_EQ(test, brcmf_test_proto_del_if_calls, 3U);

	/*
	 * Scenario E: failure after brcmf_proto_add_if() before cfg80211
	 * attaches must still call proto del_if and clear iflist/if2bss.
	 */
	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	for (i = 0; i < ARRAY_SIZE(drvr->if2bss); i++)
		drvr->if2bss[i] = BRCMF_BSSIDX_INVALID;
	drvr->bus_if = bus;
	drvr->proto = proto;
	brcmf_test_proto_del_if_calls = 0;

	ifp = brcmf_test_alloc_vif_ifp(test, drvr, NULL, "brcmfk%d", 0, 0,
				       NL80211_IFTYPE_STATION);
	brcmf_bus_started_cleanup(drvr, NULL, NULL, true);
	KUNIT_EXPECT_NULL(test, drvr->iflist[0]);
	KUNIT_EXPECT_EQ(test, drvr->if2bss[0], BRCMF_BSSIDX_INVALID);
	KUNIT_EXPECT_EQ(test, brcmf_test_proto_del_if_calls, 1U);
}

/*
 * Regression test for p2p_enable=1 netdev-backed P2P_DEVICE teardown:
 * unregistering a P2P netdev runs priv_destructor = brcmf_cfg80211_free_vif,
 * so brcmf_del_if() must clear p2p.bss_idx[...].vif before brcmf_net_detach()
 * or both normal brcmf_detach() -> brcmf_p2p_detach() and brcmf_p2p_del_vif()
 * will leave dangling vif pointers and hit slab-use-after-free under KASAN.
 */
static void brcmf_p2p_netdev_detach_no_uaf_test(struct kunit *test)
{
	struct brcmf_bus *bus;
	struct brcmf_proto *proto;
	struct brcmf_pub *drvr;
	struct brcmf_cfg80211_info *cfg;
	struct brcmf_if *ifp, *p2p_ifp;
	int err;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, proto);

	/*
	 * Part 1: Normal brcmf_detach() order with p2p_enable=1 (iflist loop
	 * followed by brcmf_p2p_detach() and brcmf_cfg80211_detach()).
	 */
	brcmf_test_signal_if_del_on_p2p_disc = false;
	brcmf_test_proto_del_if_calls = 0;
	cfg = brcmf_test_init_live_cfg(test, &drvr, bus, proto);
	ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "brcmfk%d", 0, 0,
				       NL80211_IFTYPE_STATION);
	p2p_ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "p2pk%d", 1, 1,
					   NL80211_IFTYPE_P2P_DEVICE);
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_PRIMARY].vif = ifp->vif;
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif = p2p_ifp->vif;

	KUNIT_ASSERT_EQ(test, brcmf_net_attach(ifp, false), 0);
	KUNIT_ASSERT_EQ(test, brcmf_net_p2p_attach(p2p_ifp), 0);

	brcmf_remove_iflist_range(drvr, BRCMF_MAX_IFS - 1, 0);
	KUNIT_EXPECT_NULL(test, cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif);
	KUNIT_EXPECT_NULL(test, cfg->p2p.bss_idx[P2PAPI_BSSCFG_PRIMARY].vif);
	KUNIT_EXPECT_NULL(test, drvr->iflist[0]);
	KUNIT_EXPECT_NULL(test, drvr->iflist[1]);

	brcmf_p2p_detach(&cfg->p2p);
	brcmf_cfg80211_detach(cfg);
	drvr->config = NULL;

	/*
	 * Part 2: NL80211_CMD_DEL_INTERFACE -> brcmf_p2p_del_vif() on a
	 * registered netdev-backed P2P_DEVICE must also clear DEVICE.vif
	 * before priv_destructor frees vif, so a follow-up brcmf_p2p_detach()
	 * does not dereference freed memory.
	 */
	brcmf_test_signal_if_del_on_p2p_disc = true;
	brcmf_test_p2p_disc_disable_calls = 0;
	cfg = brcmf_test_init_live_cfg(test, &drvr, bus, proto);
	ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "brcmfk%d", 0, 0,
				       NL80211_IFTYPE_STATION);
	p2p_ifp = brcmf_test_alloc_vif_ifp(test, drvr, cfg, "p2pk%d", 1, 1,
					   NL80211_IFTYPE_P2P_DEVICE);
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_PRIMARY].vif = ifp->vif;
	cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif = p2p_ifp->vif;

	KUNIT_ASSERT_EQ(test, brcmf_net_attach(ifp, false), 0);
	KUNIT_ASSERT_EQ(test, brcmf_net_p2p_attach(p2p_ifp), 0);

	rtnl_lock();
	wiphy_lock(drvr->wiphy);
	err = brcmf_p2p_del_vif(drvr->wiphy, &p2p_ifp->vif->wdev);
	wiphy_unlock(drvr->wiphy);
	rtnl_unlock();

	brcmf_test_signal_if_del_on_p2p_disc = false;
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, brcmf_test_p2p_disc_disable_calls, 1U);
	KUNIT_EXPECT_NULL(test, cfg->p2p.bss_idx[P2PAPI_BSSCFG_DEVICE].vif);
	KUNIT_EXPECT_NULL(test, drvr->iflist[1]);

	brcmf_remove_iflist_range(drvr, BRCMF_MAX_IFS - 1, 0);
	brcmf_p2p_detach(&cfg->p2p);
	brcmf_cfg80211_detach(cfg);
	drvr->config = NULL;
}

static int brcmf_test_tx_queue_data_drop(struct brcmf_pub *drvr, int ifidx,
					 struct sk_buff *skb)
{
	return -ENOSPC;
}

static void brcmf_tx_nonlinear_and_txfinalize_bounds_test(struct kunit *test)
{
	struct brcmf_bus *bus;
	struct brcmf_proto *proto;
	struct brcmf_pub *drvr;
	struct brcmf_mp_device *settings;
	struct net_device *ndev;
	struct brcmf_if *ifp;
	struct brcmf_if *bare_ifp;
	struct sk_buff *short_skb, *nl_skb;
	struct page *frag_page;
	struct ethhdr eh = {
		.h_dest = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 },
		.h_source = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee },
		.h_proto = htons(ETH_P_PAE),
	};

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	settings = kunit_kzalloc(test, sizeof(*settings), GFP_KERNEL);
	bare_ifp = kunit_kzalloc(test, sizeof(*bare_ifp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, proto);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_NOT_NULL(test, settings);
	KUNIT_ASSERT_NOT_NULL(test, bare_ifp);

	/* Short skb + NULL ifp->ndev in brcmf_txfinalize() must not OOB-read or fault. */
	init_waitqueue_head(&bare_ifp->pend_8021x_wait);
	atomic_set(&bare_ifp->pend_8021x_cnt, 1);
	short_skb = alloc_skb(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, short_skb);
	skb_put_zero(short_skb, 4);
	brcmf_txfinalize(bare_ifp, short_skb, false);
	KUNIT_EXPECT_EQ(test, atomic_read(&bare_ifp->pend_8021x_cnt), 1);

	/*
	 * Non-linear SKB whose Ethernet header sits in a page fragment must be
	 * linearized by pskb_may_pull() in brcmf_netdev_start_xmit() so ETH_P_PAE
	 * accounting pairs cleanly with brcmf_txfinalize().
	 */
	bus->state = BRCMF_BUS_UP;
	settings->iapp = true;
	proto->tx_queue_data = brcmf_test_tx_queue_data_drop;
	drvr->bus_if = bus;
	drvr->proto = proto;
	drvr->settings = settings;

	ndev = alloc_netdev(sizeof(*ifp), "brcmftx%d", NET_NAME_UNKNOWN,
			    ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	ifp = netdev_priv(ndev);
	ifp->drvr = drvr;
	ifp->ndev = ndev;
	ifp->bsscfgidx = 1;
	init_waitqueue_head(&ifp->pend_8021x_wait);

	nl_skb = alloc_skb(32, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nl_skb);
	frag_page = alloc_page(GFP_KERNEL);
	if (!frag_page) {
		kfree_skb(nl_skb);
		free_netdev(ndev);
		KUNIT_FAIL(test, "failed to allocate fragment page");
		return;
	}
	memcpy(page_address(frag_page), &eh, sizeof(eh));
	skb_add_rx_frag(nl_skb, 0, frag_page, 0, sizeof(eh), PAGE_SIZE);
	KUNIT_ASSERT_EQ(test, skb_headlen(nl_skb), 0U);
	KUNIT_ASSERT_EQ(test, nl_skb->len, (unsigned int)sizeof(eh));

	KUNIT_EXPECT_EQ(test, brcmf_netdev_start_xmit(nl_skb, ndev),
			NETDEV_TX_OK);
	/* Queue returned -ENOSPC -> brcmf_txfinalize() decremented pend_8021x_cnt back to 0. */
	KUNIT_EXPECT_EQ(test, atomic_read(&ifp->pend_8021x_cnt), 0);
	KUNIT_EXPECT_EQ(test, ndev->stats.tx_errors, 1UL);
	KUNIT_EXPECT_EQ(test, ndev->stats.tx_dropped, 1UL);

	free_netdev(ndev);
}

static struct kunit_case brcmf_mon_rx_attach_cases[] = {
	KUNIT_CASE(brcmf_tx_nonlinear_and_txfinalize_bounds_test),
	KUNIT_CASE(brcmf_mon_rx_hw_hdr_bounds_test),
	KUNIT_CASE(brcmf_mon_rx_default_headroom_and_trim_test),
	KUNIT_CASE(brcmf_net_attach_fail_clears_if2bss_test),
	KUNIT_CASE(brcmf_bus_started_cleanup_order_and_p2p_test),
	KUNIT_CASE(brcmf_p2p_netdev_detach_no_uaf_test),
	{}
};

static struct kunit_suite brcmf_mon_rx_attach_suite = {
	.name = "brcmfmac-mon-rx-attach",
	.test_cases = brcmf_mon_rx_attach_cases,
};

kunit_test_suites(&brcmf_multicast_teardown_suite, &brcmf_bus_reset_suite,
		  &brcmf_mon_rx_attach_suite);
#endif
