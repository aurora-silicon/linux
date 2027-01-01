// SPDX-License-Identifier: GPL-2.0-only
/* Native peer-to-peer AWDL virtual interface for the Apple N1 Centauri Alpha
 * Wi-Fi firmware.
 *
 * The firmware implements synchronization, master election, periodic/master
 * indication frames, channel-sequence hopping, peer cache tracking, and
 * optional LLC/SNAP encapsulation on hardware interface ID 1. This file binds
 * an awdl0 Ethernet netdev onto those control commands and ACIPC data rings.
 */

#include <linux/ctype.h>
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/hex.h>
#include <linux/ieee80211.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/ieee80211_radiotap.h>
#include <net/sock.h>
#include "centauri.h"
#include "centauri_awdl.h"

/*
 * Off by default: awdl0 is a plain Ethernet device, so a network manager
 * brings it up on its own, and a running AWDL interface beacons and takes
 * part in the election, which announces the Mac to nearby Apple devices.
 * A peer-to-peer client turns it on with apple_centauri.awdl_enable=1.
 */
static bool awdl_enable;
module_param(awdl_enable, bool, 0444);
MODULE_PARM_DESC(awdl_enable,
		 "Register the awdl0 peer-to-peer interface on Alpha (default: 0)");

/* Fall back to our own synchronization after this much parent silence. */
#define CEN_AWDL_PARENT_TIMEOUT		(5 * HZ)
/* Management frames carry this much radiotap when the header is unusable. */
#define CEN_AWDL_RX_HDR_LEN		0x60U
#define CEN_AWDL_RTAP_MAX		0x200U

static const u8 cen_awdl_default_bssid[ETH_ALEN] = {
	0x00, 0x25, 0x00, 0xff, 0x94, 0x73,
};

static const u8 cen_awdl_llc_snap[8] = {
	0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00,
};

static const u8 cen_awdl_rfc1042_llc[6] = {
	0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00,
};

#define CEN_AWDL_PEER_SEQS	16

/* What a peer last advertised about itself, for its PEER_ADD. */
struct cen_awdl_peer_seq {
	u8 mac[ETH_ALEN];
	bool has_seq;
	struct cen_awdl_chanseq seq;
	bool has_ht;
	u8 ht[CEN_AWDL_PEER_HT_LEN];
	bool has_vht;
	u8 vht[CEN_AWDL_PEER_VHT_LEN];
	unsigned long seen;
};

/* The peer whose slots the channel sequence shares; all zero without one */
struct cen_awdl_meeting {
	u8 mac[ETH_ALEN];
	u8 moves;		/* changes of its slots shortly after each other */
	unsigned long moved_at;
};

struct cen_awdl_tx_ring {
	u16 tr_id;
	u32 ring_offset;
	u32 buf_offset;
	bool opened;
	bool in_use;
	u8 peer_mac[ETH_ALEN];
	u16 tx_length[CEN_AWDL_TX_SLOTS];
	bool tx_busy[CEN_AWDL_TX_SLOTS];
	u32 submitted;
	u32 completed;
	u32 inflight;
	u32 failed;
	u32 bad;
	unsigned long completed_at;
	unsigned long last_used;
};

struct cen_awdl_pending_peer {
	u8 mac[ETH_ALEN];
	bool want_ring;		/* unicast TX waits for it */
};

struct centauri_awdl {
	struct centauri_wifi *wifi;
	struct net_device *netdev;
	struct sk_buff_head tx_queue;
	struct napi_struct rx_napi;
	struct sk_buff_head rx_queue;
	struct cen_awdl_tx_ring rings[CEN_AWDL_TOTAL_TX_RINGS];
	struct work_struct peer_work;
	/*
	 * protects pending_peers, pending_election, active_ring_macs,
	 * peer_seqs, data_peers
	 */
	spinlock_t peer_lock;
	struct cen_awdl_peer_seq peer_seqs[CEN_AWDL_PEER_SEQS];
	struct cen_awdl_data_peer data_peers[CEN_AWDL_DATA_PEERS];
	struct delayed_work idle_work;
	u32 idle_resets;	/* idle peers given to the firmware afresh */
	u32 idle_parent_resets;	/* ... of them, the peer we synchronize to */
	int idle_del_rc;
	int idle_add_rc;
	u32 peer_seq_adds;	/* PEER_ADDs that carried the peer's own sequence */
	u32 peer_seq_differs;	/* ... of them, a sequence other than ours */
	u32 peer_ht_adds;	/* PEER_ADDs with the peer's HT capabilities */
	u32 peer_vht_adds;	/* ... and with its VHT capabilities */
	u32 peer_plain_adds;	/* PEER_ADDs without either */
	struct cen_awdl_pending_peer pending_peers[CEN_AWDL_PENDING_PEERS_MAX];
	u8 pending_peer_count;
	bool pending_election;
	struct cen_awdl_parent pending_parent;
	struct delayed_work follow_work;
	struct delayed_work refresh_work;
	u32 refreshes;
	int refresh_rc;
	u32 resumes;
	int resume_rc;
	u32 scan_pauses;
	int scan_restart_rc;
	u32 station_follows;
	u32 starts;		/* sessions begun, for whatever reason */
	bool following;
	unsigned long parent_seen;
	unsigned long follow_retry_at;
	unsigned long parent_moved_at;
	u32 parent_moves;	/* the parent we follow has another master now */
	u8 active_ring_macs[CEN_AWDL_MAX_PEER_RINGS][ETH_ALEN];
	bool active_ring_valid[CEN_AWDL_MAX_PEER_RINGS];
	struct cen_awdl_recent_peer recent_peers[CEN_AWDL_RECENT_PEERS];
	struct dentry *status_file;
	struct dentry *peers_file;
	struct dentry *chanseq_file;
	struct dentry *arpa_file;
	struct dentry *svc_file;

	bool active;
	bool defaults_loaded;
	u8 max_peers;
	u8 master_channel;
	u8 sync_state;
	u8 country[3];
	u16 tx_seq;
	u16 extra_tlvs_len;
	u16 mif_tlvs_len;
	u8 vht_ie[CEN_AWDL_VHT_IE_MAX];
	u8 vht_ie_len;
	u8 svc_tlvs[CEN_AWDL_SVC_TLVS_MAX];
	u16 svc_tlvs_len;
	u16 svc_sui;
	unsigned long tlvs_pushed_at;
	u32 tlvs_pushes;
	u8 last_peer_mac[ETH_ALEN];
	u8 last_peer_state;
	u8 last_rx_peer_mac[ETH_ALEN];
	u32 last_rx_peer_metric;
	u8 last_rx_peer_chan;
	char arpa[CEN_AWDL_ARPA_MAX + 1];

	/* Cached firmware defaults retrieved via command 8 on interface 1. */
	struct cen_awdl_general_cfg general_cfg;
	struct cen_awdl_election_params election;
	u8 extra_election[CEN_AWDL_EXTRA_ELECTION_LEN];
	bool extra_election_valid;
	u8 sync_addr[ETH_ALEN];
	__le32 default_self_metric;
	struct cen_awdl_mif_sync_params default_mif_sync;
	u8 default_xel_head[4];	/* extra_election bytes 0-3 as the firmware gave them */
	struct cen_awdl_mif_sync_params mif_sync;
	u8 sync_params[CEN_AWDL_SYNC_PARAMS_MAX];
	u8 sync_out[CEN_AWDL_SYNC_PARAMS_MAX];	/* 0xff04 as sent */
	u16 sync_params_len;
	struct cen_awdl_chanseq chanseq;
	bool chanseq_written;	/* set through debugfs: kept over the station's */
	struct cen_awdl_meeting meet;
	u32 meets;		/* sequences sent for a peer, or for its end */
	int meet_rc;		/* of the last one, 0 once it is not wanted any more */
	unsigned long meet_retry_at;
	bool scan_paused;	/* stopped for a station scan, starts again after it */

	/* Telemetry & event counters. */
	u32 rx_frames;
	u32 rx_decap;
	u32 rx_dropped;
	u32 rx_action_frames;
	u32 rx_psf;
	u32 rx_mif;
	u32 tx_mcbc;
	u32 tx_unicast;
	u32 tx_encap;
	u32 auto_peers;
	u32 peer_ring_reuses;
	u32 peer_holds;
	u32 events_seen;
	u32 sync_events;
	u32 election_events;
	u32 peer_events;
	u32 last_event_id;
	u16 last_event_status;
	u32 adoptions;
	u32 reverts;
	u32 follow_fails;
	int follow_rc;
	u32 adopt_bad_sync;
	u32 adopt_no_time;
	u32 rx_root_us;
	u32 rx_timed;
	u16 rtap_len;
	u32 rtap_present;
	u32 rtap_fallbacks;

	/* Scratch buffers serialized by wifi->lock (kept off kernel stack). */
	u8 reply_buf[1536];
	u8 start_buf[1024];
	u8 extra_tlv_buf[CEN_AWDL_EXTRA_TLVS_MAX];
	u8 mif_tlv_buf[CEN_AWDL_EXTRA_TLVS_MAX];
	u8 tx_stage[CEN_AWDL_TX_BUF_SIZE];
};

static u16 cen_awdl_encode_channel(u8 channel)
{
	u8 opclass;

	if (!channel)
		return 0;
	if (channel >= 36 && channel <= 161)	/* 80 MHz class, as traced */
		return (128U << 8) | channel;
	if (channel <= 14)
		opclass = 81;
	else if (channel <= 48)
		opclass = 115;
	else if (channel <= 64)
		opclass = 118;
	else if (channel <= 144)
		opclass = 121;
	else
		opclass = 125;
	return ((u16)opclass << 8) | channel;
}

/* The election, 0xfe00 and channel sequence TLVs go out at the traced host's lengths. */
#define CEN_AWDL_EL_TX_LEN		19U
#define CEN_AWDL_XEL_TX_LEN		(CEN_AWDL_EXTRA_ELECTION_LEN - 1)
#define CEN_AWDL_CS_TX_LEN		(sizeof(struct cen_awdl_chanseq) - 2)

/*
 * Build a 16-slot channel sequence whose 4-slot dwell blocks match step_count=3
 * (slots 0..3, 4..7, 8..11, 12..15). A channel value of 0 leaves that 4-slot
 * window unscheduled so the station link retains airtime.
 */
static void cen_awdl_build_default_chanseq(struct cen_awdl_chanseq *seq,
					   u8 ch_2g, u8 ch_5g_lo, u8 ch_5g_hi)
{
	__le16 s2 = cpu_to_le16(cen_awdl_encode_channel(ch_2g));
	__le16 s5a = cpu_to_le16(cen_awdl_encode_channel(ch_5g_lo));
	__le16 s5b = cpu_to_le16(cen_awdl_encode_channel(ch_5g_hi));
	unsigned int i;

	memset(seq, 0, sizeof(*seq));
	seq->count_minus_1 = CEN_AWDL_CHANSEQ_SLOTS - 1;
	seq->encoding = 3;
	seq->dup_count = 0;
	seq->step_count = 3;
	seq->fill_channel = cpu_to_le16(0xffff);

	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++) {
		switch (i >> 2) {
		case 0:
		case 2:
			seq->channels[i] = s2;
			break;
		case 1:
			seq->channels[i] = s5a;
			break;
		default:
			seq->channels[i] = s5b;
			break;
		}
	}
}

/*
 * 0xff04 as the traced host sends it: the firmware's 33-byte header with the
 * extension counts at 3 and the master to synchronize to (none until a parent
 * is followed), then the channel sequence in encoding 1, a (flags, channel)
 * pair per slot: 0x2b for a 2.4 GHz channel, 0x1d with the 40 MHz centre for
 * the lower channel of a 5 GHz pair; other slots are left off. A firmware
 * default shorter than the header is sent as reported. Built into @o, returns
 * the length.
 */
#define CEN_AWDL_SYNC_HDR_LEN		33U
#define CEN_AWDL_SYNC_REF_LEN		(CEN_AWDL_SYNC_HDR_LEN + 6U + 2U * CEN_AWDL_CHANSEQ_SLOTS)

/* The lower channel of a 5 GHz 40 MHz pair: the sync parameters name the pair. */
static bool cen_awdl_lower_of_pair(unsigned int ch)
{
	return (ch >= 36 && ch <= 140 && !((ch - 36) % 8)) || ch == 149 ||
	       ch == 157;
}

static size_t cen_awdl_sync_build(const struct centauri_awdl *awdl, u8 *o)
{
	unsigned int i;

	static_assert(CEN_AWDL_SYNC_REF_LEN <= CEN_AWDL_SYNC_PARAMS_MAX);
	if (awdl->sync_params_len < CEN_AWDL_SYNC_HDR_LEN + 6) {
		memcpy(o, awdl->sync_params, awdl->sync_params_len);
		return awdl->sync_params_len;
	}
	memset(o, 0, CEN_AWDL_SYNC_REF_LEN);
	memcpy(o, awdl->sync_params, CEN_AWDL_SYNC_HDR_LEN + 6);
	memset(o + 17, 3, 4);
	if (READ_ONCE(awdl->following)) {
		if (!is_zero_ether_addr(awdl->sync_addr))
			ether_addr_copy(o + 21, awdl->sync_addr);
		else if (awdl->netdev)
			ether_addr_copy(o + 21, awdl->netdev->dev_addr);
	}
	o[CEN_AWDL_SYNC_HDR_LEN + 1] = 1;
	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++) {
		u8 ch = le16_to_cpu(awdl->chanseq.channels[i]) & 0xff;
		u8 *e = o + CEN_AWDL_SYNC_HDR_LEN + 6 + 2 * i;

		if (ch && ch <= 14) {
			e[0] = 0x2b;
			e[1] = ch;
		} else if (cen_awdl_lower_of_pair(ch)) {
			e[0] = 0x1d;
			e[1] = ch + 2;
		}
	}
	return CEN_AWDL_SYNC_REF_LEN;
}

static int cen_awdl_cmd(struct centauri_awdl *awdl, u32 id, const void *payload,
			size_t size, void *reply, size_t *reply_size)
{
	return centauri_wifi_cmd_iface(awdl->wifi, CEN_IF_AWDL, id, payload,
				       size, reply, reply_size);
}

/* Encapsulate an Ethernet II frame into 802.3 + LLC/SNAP + AWDL data header. */
static size_t cen_awdl_encap_frame(u8 *dst, size_t capacity,
				   const u8 *eth, size_t eth_len, u16 seq)
{
	size_t out_len;

	if (eth_len < ETH_HLEN || eth_len > capacity ||
	    capacity - eth_len < CEN_AWDL_DATA_HDR_LEN)
		return 0;
	out_len = eth_len + CEN_AWDL_DATA_HDR_LEN;
	memcpy(dst, eth, ETH_ALEN * 2);
	put_unaligned_be16(eth_len + 2, dst + 12);
	memcpy(dst + 14, cen_awdl_llc_snap, sizeof(cen_awdl_llc_snap));
	put_unaligned_le16(CEN_AWDL_DATA_HDR_MAGIC, dst + 22);
	put_unaligned_le16(seq & 0x0fffU, dst + 24);
	put_unaligned_le16(0, dst + 26);
	memcpy(dst + 28, eth + 12, eth_len - 12);
	return out_len;
}

/* Decapsulate 802.3 + LLC/SNAP (+ AWDL data) frames back into Ethernet II. */
static size_t cen_awdl_decap_frame(u8 *dst, size_t capacity,
				   const u8 *frame, size_t frame_len,
				   bool *was_encap)
{
	size_t out_len;

	if (was_encap)
		*was_encap = false;
	if (frame_len >= ETH_HLEN + CEN_AWDL_DATA_HDR_LEN &&
	    !memcmp(frame + 14, cen_awdl_llc_snap, sizeof(cen_awdl_llc_snap))) {
		out_len = frame_len - CEN_AWDL_DATA_HDR_LEN;
		if (out_len > capacity)
			return 0;
		memcpy(dst, frame, ETH_ALEN * 2);
		memcpy(dst + 12, frame + 28, out_len - 12);
		if (was_encap)
			*was_encap = true;
		return out_len;
	}
	if (frame_len >= ETH_HLEN + CEN_AWDL_RFC1042_HDR_LEN &&
	    !memcmp(frame + 14, cen_awdl_rfc1042_llc,
		    sizeof(cen_awdl_rfc1042_llc))) {
		out_len = frame_len - CEN_AWDL_RFC1042_HDR_LEN;
		if (out_len > capacity)
			return 0;
		memcpy(dst, frame, ETH_ALEN * 2);
		memcpy(dst + 12, frame + 20, out_len - 12);
		if (was_encap)
			*was_encap = true;
		return out_len;
	}
	if (frame_len < ETH_HLEN || frame_len > capacity)
		return 0;
	memcpy(dst, frame, frame_len);
	return frame_len;
}

static u16 cen_awdl_social_channel_map(const struct cen_awdl_chanseq *seq)
{
	unsigned int i;
	u16 map = 0;

	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++) {
		u8 ch = le16_to_cpu(seq->channels[i]) & 0xff;

		if (ch == 6)
			map |= 0x0001U;
		else if (ch == 44)
			map |= 0x0002U;
		else if (ch == 149)
			map |= 0x0004U;
	}
	return map ?: 0x0001U;
}

static size_t cen_awdl_append_ota_tlv(u8 *buf, size_t capacity, size_t offset,
				      u8 type, const void *val, u16 length)
{
	if (offset + 3 + length > capacity)
		return offset;
	buf[offset] = type;
	put_unaligned_le16(length, buf + offset + 1);
	if (length)
		memcpy(buf + offset + 3, val, length);
	return offset + 3 + length;
}

/*
 * 47-byte Data Path State payload (50 bytes including 3-byte TLV header):
 *   +0..1  le16 flags
 *   +2..4  u8   country[3]
 *   +5..6  le16 social_channel_map (bit0=6, bit1=44, bit2=149)
 *   +7..12 u8   infra_bssid[6]
 *   +13..14 le16 infra_channel
 *   +15..20 u8  awdl_mac[6]
 *   +21..22 le16 log_trigger_id (4)
 *   +27..28 le16 ext_flags
 */
static size_t cen_awdl_append_dp_state(const struct centauri_awdl *awdl,
				       u8 *buf, size_t capacity, size_t off)
{
	u8 dp_state[CEN_AWDL_OTA_DP_STATE_LEN];

	memset(dp_state, 0, sizeof(dp_state));
	put_unaligned_le16(0xab23U, dp_state);
	if (awdl->country[0] && awdl->country[1]) {
		dp_state[2] = awdl->country[0];
		dp_state[3] = awdl->country[1];
		dp_state[4] = awdl->country[2];
	} else {
		dp_state[2] = 'U';
		dp_state[3] = 'S';
	}
	put_unaligned_le16(cen_awdl_social_channel_map(&awdl->chanseq),
			   dp_state + 5);
	if (awdl->netdev)
		ether_addr_copy(dp_state + 15, awdl->netdev->dev_addr);
	put_unaligned_le16(0x0004U, dp_state + 21);
	put_unaligned_le16(0x0021U, dp_state + 27);
	return cen_awdl_append_ota_tlv(buf, capacity, off,
				       CEN_AWDL_OTA_TLV_DATA_PATH_STATE,
				       dp_state, sizeof(dp_state));
}

/*
 * ARPA hostname: flags 0x03, label length, label, then, as peers send it, a
 * compression pointer to ".local".
 */
static size_t cen_awdl_append_arpa(const struct centauri_awdl *awdl,
				   u8 *buf, size_t capacity, size_t off)
{
	u8 arpa_val[CEN_AWDL_ARPA_MAX + 4];
	size_t label_len = strnlen(awdl->arpa, CEN_AWDL_ARPA_MAX);
	size_t len;

	if (!label_len)
		return off;
	arpa_val[0] = 0x03;
	arpa_val[1] = (u8)label_len;
	memcpy(arpa_val + 2, awdl->arpa, label_len);
	len = label_len + 2;
	arpa_val[len++] = 0xc0;
	arpa_val[len++] = 0x0c;
	return cen_awdl_append_ota_tlv(buf, capacity, off,
				       CEN_AWDL_OTA_TLV_ARPA, arpa_val, len);
}

/*
 * HT capabilities as two-stream peers send them: reserved le16, HT
 * capability info 0x886f, A-MPDU parameters 0x1b, the 16-byte supported
 * MCS set (MCS 0-15, highest rate 150, TX set defined).
 */
static const u8 cen_awdl_ht_caps[20] = {
	0x00, 0x00, 0x6f, 0x88, 0x1b, 0xff, 0xff, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x96,
	0x00, 0x01, 0x00, 0x00,
};

/*
 * Election tree: master, sender, le32 master counter, distance, master
 * metric, self metric, two reserved words and the sender's counter.
 */
static size_t cen_awdl_append_election_tree(const struct centauri_awdl *awdl,
					    u8 *buf, size_t capacity,
					    size_t off)
{
	const u8 *self = awdl->netdev ? awdl->netdev->dev_addr : NULL;
	u8 tree[40];

	memset(tree, 0, sizeof(tree));
	if (!is_zero_ether_addr(awdl->election.top_master))
		ether_addr_copy(tree, awdl->election.top_master);
	else if (self)
		ether_addr_copy(tree, self);
	/* The second address is the parent in the tree; self as its root. */
	if (READ_ONCE(awdl->following) && !is_zero_ether_addr(awdl->sync_addr))
		ether_addr_copy(tree + 6, awdl->sync_addr);
	else if (self)
		ether_addr_copy(tree + 6, self);
	put_unaligned_le32(awdl->election.distance_from_top, tree + 16);
	put_unaligned_le32(le32_to_cpu(awdl->election.top_master_metric),
			   tree + 20);
	put_unaligned_le32(le32_to_cpu(awdl->election.self_metric), tree + 24);
	return cen_awdl_append_ota_tlv(buf, capacity, off,
				       CEN_AWDL_OTA_TLV_ELECTION_V2,
				       tree, sizeof(tree));
}

/*
 * The frame templates: the TLVs nearby peers append after the sync,
 * channel-sequence and election TLVs the firmware writes itself, in the
 * order they send them (as captured). Sync frames carry service parameters,
 * election tree, data-path state, HT and VHT capabilities and version;
 * master-indication frames carry election tree, data-path state, HT and VHT
 * capabilities, hostname, version, service parameters and service responses.
 */
static size_t cen_awdl_build_template(const struct centauri_awdl *awdl,
				      u8 *buf, size_t capacity, bool mif)
{
	const u8 version[2] = { CEN_AWDL_OTA_VERSION_BYTE, 0x01 };
	u8 svc_params[9] = { 0 };
	size_t off = 0;

	put_unaligned_le16(awdl->svc_sui, svc_params + 3);
	if (!mif)
		off = cen_awdl_append_ota_tlv(buf, capacity, off,
					      CEN_AWDL_OTA_TLV_SERVICE_PARAMS,
					      svc_params, sizeof(svc_params));
	off = cen_awdl_append_election_tree(awdl, buf, capacity, off);
	off = cen_awdl_append_dp_state(awdl, buf, capacity, off);
	off = cen_awdl_append_ota_tlv(buf, capacity, off,
				      CEN_AWDL_OTA_TLV_HT_CAPS,
				      cen_awdl_ht_caps, sizeof(cen_awdl_ht_caps));
	if (awdl->vht_ie_len)
		off = cen_awdl_append_ota_tlv(buf, capacity, off,
					      CEN_AWDL_OTA_TLV_IE_CONTAINER,
					      awdl->vht_ie, awdl->vht_ie_len);
	if (mif)
		off = cen_awdl_append_arpa(awdl, buf, capacity, off);
	off = cen_awdl_append_ota_tlv(buf, capacity, off,
				      CEN_AWDL_OTA_TLV_VERSION,
				      version, sizeof(version));
	if (mif) {
		off = cen_awdl_append_ota_tlv(buf, capacity, off,
					      CEN_AWDL_OTA_TLV_SERVICE_PARAMS,
					      svc_params, sizeof(svc_params));
		if (awdl->svc_tlvs_len && off + awdl->svc_tlvs_len <= capacity) {
			memcpy(buf + off, awdl->svc_tlvs, awdl->svc_tlvs_len);
			off += awdl->svc_tlvs_len;
		}
	}
	return off;
}

static void cen_awdl_build_tx_clientdata(struct cen_awdl_tx_clientdata *cd,
					 bool mcbc, const u8 *dst_mac)
{
	memset(cd, 0, sizeof(*cd));
	cd->version = 0;
	cd->if_id = CEN_IF_AWDL;
	if (mcbc) {
		cd->tid = 6;
		cd->ac = 3;
		eth_broadcast_addr(cd->dst_addr);
	} else {
		cd->tid = 0;
		cd->ac = 0;
		ether_addr_copy(cd->dst_addr, dst_mac);
	}
}

static bool cen_awdl_chanseq_entry_valid(u16 ent)
{
	u8 ch = ent & 0xff, opclass = ent >> 8;

	if (!ent)
		return true;	/* an idle slot */
	return opclass && ((ch >= 1 && ch <= 14) || (ch >= 32 && ch <= 177));
}

/*
 * TLV 0x12: count - 1, encoding, duplicate count, step count, le16 fill
 * channel, then one entry per slot. Only encoding 3 (channel, opclass
 * pairs), the form the PEER_ADD sequence takes, is kept; a shorter
 * sequence repeats to fill the 16 slots.
 */
static void cen_awdl_parse_peer_chanseq(const u8 *val, u16 tlen,
					struct cen_awdl_rx_peer_info *info)
{
	unsigned int slots, i;

	if (tlen < 6 || val[1] != 3)
		return;
	slots = val[0] + 1U;
	if (slots > CEN_AWDL_CHANSEQ_SLOTS || tlen < 6 + slots * 2U)
		return;
	for (i = 0; i < slots; i++) {
		if (!cen_awdl_chanseq_entry_valid(get_unaligned_le16(val + 6 + i * 2U)))
			return;
	}
	memset(&info->chanseq, 0, sizeof(info->chanseq));
	info->chanseq.count_minus_1 = CEN_AWDL_CHANSEQ_SLOTS - 1;
	info->chanseq.encoding = 3;
	info->chanseq.dup_count = val[2];
	info->chanseq.step_count = val[3];
	info->chanseq.fill_channel = cpu_to_le16(get_unaligned_le16(val + 4));
	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++)
		info->chanseq.channels[i] =
			cpu_to_le16(get_unaligned_le16(val + 6 + (i % slots) * 2U));
	info->has_chanseq = true;
}

/*
 * TLV 0x07: two reserved bytes, then the HT capability fields, cut after the
 * last MCS byte in use. At least the capability word, the A-MPDU parameters
 * and one MCS byte have to be there. The firmware is given these fields, so a
 * peer without a rate for one spatial stream counts as one without HT.
 */
static void cen_awdl_parse_peer_ht(const u8 *val, u16 tlen,
				   struct cen_awdl_rx_peer_info *info)
{
	if (tlen < 6 || !val[5])
		return;
	memset(info->ht, 0, sizeof(info->ht));
	memcpy(info->ht, val + 2,
	       min_t(size_t, tlen - 2U, sizeof(info->ht)));
	info->has_ht = true;
}

/*
 * The channel width is not the reserved value, and there are rates for one
 * spatial stream in both directions.
 */
static bool cen_awdl_vht_valid(const u8 *vht)
{
	return (get_unaligned_le32(vht + 2) &
		IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK) !=
			IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK &&
	       (get_unaligned_le16(vht + 6) & 3) !=
			IEEE80211_VHT_MCS_NOT_SUPPORTED &&
	       (get_unaligned_le16(vht + 10) & 3) !=
			IEEE80211_VHT_MCS_NOT_SUPPORTED;
}

/* TLV 0x11: 802.11 elements; only the VHT capabilities are kept. */
static void cen_awdl_parse_peer_vht(const u8 *val, u16 tlen,
				    struct cen_awdl_rx_peer_info *info)
{
	size_t pos = 0;

	while (pos + 2 <= tlen && val[pos + 1] <= tlen - pos - 2) {
		if (val[pos] == WLAN_EID_VHT_CAPABILITY &&
		    val[pos + 1] == sizeof(info->vht) - 2) {
			info->has_vht = cen_awdl_vht_valid(val + pos);
			if (info->has_vht)
				memcpy(info->vht, val + pos, sizeof(info->vht));
			return;
		}
		pos += 2 + val[pos + 1];
	}
}

static bool cen_awdl_parse_action_frame(const u8 *frame, size_t frame_len,
					struct cen_awdl_rx_peer_info *info)
{
	size_t pos;

	if (!frame || !info || frame_len < 40)
		return false;
	if ((frame[0] & 0xfcU) != 0xd0U)
		return false;
	if (frame[24] != 0x7fU || frame[25] != 0x00U ||
	    frame[26] != 0x17U || frame[27] != 0xf2U ||
	    frame[28] != 0x08U)
		return false;

	memset(info, 0, sizeof(*info));
	ether_addr_copy(info->mac, frame + 10);
	info->subtype = frame[30];
	{
		/* Delay between the planned and the actual transmission. */
		u32 phy_tx = get_unaligned_le32(frame + 32);
		u32 target_tx = get_unaligned_le32(frame + 36);

		if (phy_tx && target_tx && phy_tx > target_tx)
			info->tx_delay = phy_tx - target_tx;
	}

	pos = 40;
	while (pos + 3 <= frame_len) {
		u8 type = frame[pos];
		u16 tlen = get_unaligned_le16(frame + pos + 1);
		const u8 *val = frame + pos + 3;

		if (tlen > frame_len - pos - 3)
			break;
		switch (type) {
		case CEN_AWDL_OTA_TLV_SYNC_PARAMS:
			if (tlen >= 4 && val[3])
				info->master_channel = val[3];
			/*
			 * TX channel, le16 down counter, master channel,
			 * guard time, le16 AW period, le16 AF period, le16
			 * flags, le16 AW extension length, le16 AW length,
			 * le16 remaining, four extension counts, master
			 * address, presence mode, reserved, le16 AW sequence.
			 */
			if (tlen >= 31) {
				info->down_counter = get_unaligned_le16(val + 1);
				info->aw_period = get_unaligned_le16(val + 5);
				info->aw_ext_length = get_unaligned_le16(val + 11);
				info->aw_length = get_unaligned_le16(val + 13);
				info->presence = val[27];
				info->aw_seq = get_unaligned_le16(val + 29);
				info->has_sync = true;
			}
			break;
		case CEN_AWDL_OTA_TLV_ELECTION:
			if (tlen >= 19) {
				info->distance_from_top = val[3];
				ether_addr_copy(info->top_master, val + 5);
				info->top_master_metric =
					get_unaligned_le32(val + 11);
				info->self_metric =
					get_unaligned_le32(val + 15);
				info->has_election = true;
			}
			break;
		case CEN_AWDL_OTA_TLV_ELECTION_V2:
			/*
			 * master[6], parent[6], le32 master counter,
			 * distance, master metric, self metric, two
			 * reserved words and the sender's counter. The
			 * first election TLV does not have the parent.
			 */
			if (tlen >= 12)
				ether_addr_copy(info->parent, val + 6);
			if (tlen >= 28 && !info->has_election) {
				u32 dist = get_unaligned_le32(val + 16);

				ether_addr_copy(info->top_master, val);
				info->distance_from_top =
					dist > 254U ? 254U : (u8)dist;
				info->top_master_metric =
					get_unaligned_le32(val + 20);
				info->self_metric =
					get_unaligned_le32(val + 24);
				info->has_election = true;
			}
			break;
		case CEN_AWDL_OTA_TLV_CHANSEQ:
			cen_awdl_parse_peer_chanseq(val, tlen, info);
			break;
		case CEN_AWDL_OTA_TLV_HT_CAPS:
			cen_awdl_parse_peer_ht(val, tlen, info);
			break;
		case CEN_AWDL_OTA_TLV_IE_CONTAINER:
			cen_awdl_parse_peer_vht(val, tlen, info);
			break;
		case CEN_AWDL_OTA_TLV_ARPA:
			if (tlen >= 3) {
				size_t llen = min_t(size_t, val[1],
						    min_t(size_t, tlen - 2U,
							  CEN_AWDL_ARPA_MAX));

				memcpy(info->arpa, val + 2, llen);
				info->arpa[llen] = '\0';
			}
			break;
		default:
			break;
		}
		pos += 3 + tlen;
	}
	return true;
}

static bool cen_awdl_peer_wins_election(u32 cur_metric,
					const u8 cur_master[ETH_ALEN],
					u32 peer_metric,
					const u8 peer_master[ETH_ALEN])
{
	if (peer_metric != cur_metric)
		return peer_metric > cur_metric;
	return memcmp(peer_master, cur_master, ETH_ALEN) > 0;
}

/* Alignment and size of the radiotap fields up to the timestamp field. */
static const u8 cen_awdl_rtap_fields[][2] = {
	{ 8, 8 }, { 1, 1 }, { 1, 1 }, { 2, 4 }, { 2, 2 }, { 1, 1 }, { 1, 1 },
	{ 2, 2 }, { 2, 2 }, { 2, 2 }, { 1, 1 }, { 1, 1 }, { 1, 1 }, { 1, 1 },
	{ 2, 2 }, { 2, 2 }, { 1, 1 }, { 1, 1 }, { 4, 8 }, { 1, 3 }, { 4, 8 },
	{ 2, 12 }, { 8, 12 },
};

/*
 * Walk the radiotap header in front of a received management frame for
 * its length and the low 32 bits of TSFT and of the timestamp field. Only
 * the first presence word is walked: its fields come first.
 */
static bool cen_awdl_parse_radiotap(const u8 *buf, size_t len,
				    struct cen_awdl_rtap_info *rt)
{
	size_t pos = 4, hdr_len;
	unsigned int bit;
	u32 word;

	memset(rt, 0, sizeof(*rt));
	if (len < 8 || buf[0])
		return false;
	hdr_len = get_unaligned_le16(buf + 2);
	if (hdr_len < 8 || hdr_len > len || hdr_len > CEN_AWDL_RTAP_MAX)
		return false;
	rt->present = get_unaligned_le32(buf + 4);
	for (word = rt->present; word & BIT(31);
	     word = get_unaligned_le32(buf + pos)) {
		pos += 4;
		if (pos + 4 > hdr_len)
			return false;
	}
	pos += 4;
	for (bit = 0; bit < ARRAY_SIZE(cen_awdl_rtap_fields); bit++) {
		if (!(rt->present & BIT(bit)))
			continue;
		pos = ALIGN(pos, cen_awdl_rtap_fields[bit][0]);
		if (pos + cen_awdl_rtap_fields[bit][1] > hdr_len)
			break;
		if (bit == IEEE80211_RADIOTAP_TSFT) {
			rt->tsft = get_unaligned_le32(buf + pos);
			rt->has_tsft = true;
		} else if (bit == IEEE80211_RADIOTAP_TIMESTAMP) {
			rt->timestamp = get_unaligned_le32(buf + pos);
			rt->has_timestamp = true;
		}
		pos += cen_awdl_rtap_fields[bit][1];
	}
	rt->len = hdr_len;
	return true;
}

/* A parent frame's receive time: the radiotap timestamp field, else TSFT. */
static bool cen_awdl_rx_time(const struct cen_awdl_rtap_info *rt, u32 *time)
{
	if (rt->has_timestamp) {
		*time = rt->timestamp;
		return true;
	}
	if (rt->has_tsft) {
		*time = rt->tsft;
		return true;
	}
	return false;
}

/* What the parent says of its master is not what we took over from it. */
static bool cen_awdl_parent_moved(const struct centauri_awdl *awdl,
				  const u8 *top_master, u32 top_metric,
				  unsigned int distance)
{
	return !ether_addr_equal(awdl->election.top_master, top_master) ||
	       le32_to_cpu(awdl->election.top_master_metric) != top_metric ||
	       awdl->election.distance_from_top != distance;
}

/*
 * A frame of the parent we follow says something else of its master than what
 * we took over, or that its own parent is us, so that it has no master for us.
 */
static bool cen_awdl_parent_frame_moved(const struct centauri_awdl *awdl,
					const struct cen_awdl_rx_peer_info *info)
{
	return info->has_election &&
	       (ether_addr_equal(info->parent, awdl->netdev->dev_addr) ||
		cen_awdl_parent_moved(awdl, info->top_master,
				      info->top_master_metric,
				      info->distance_from_top + 1));
}

/*
 * Check whether a received frame offers a better top master than ours
 * and snapshot the sender's timing from that same frame. With moved set
 * the sender is the parent we follow already: what we took over from it
 * before is void, so its master only has to win against ourselves.
 * Nobody that follows us is followed: two that do would keep a master
 * alive that is gone, and count up their distance to it.
 * Returns 0 to follow the sender, -EAGAIN when it does not win, -EINVAL
 * when its sync parameters are unusable and -ENODATA without a receive
 * time.
 */
static int cen_awdl_parent_from_frame(const struct centauri_awdl *awdl,
				      const struct cen_awdl_rx_peer_info *info,
				      const struct cen_awdl_rtap_info *rt,
				      bool moved, struct cen_awdl_parent *p)
{
	const u8 *master = moved ? awdl->netdev->dev_addr :
				   awdl->election.top_master;
	__le32 metric = moved ? awdl->election.self_metric :
				awdl->election.top_master_metric;

	if (!info->has_election ||
	    info->distance_from_top >= CEN_AWDL_DISTANCE_MAX ||
	    !is_valid_ether_addr(info->top_master) ||
	    ether_addr_equal(info->parent, awdl->netdev->dev_addr) ||
	    ether_addr_equal(info->top_master, awdl->netdev->dev_addr))
		return -EAGAIN;
	if (!cen_awdl_peer_wins_election(le32_to_cpu(metric), master,
					 info->top_master_metric,
					 info->top_master))
		return -EAGAIN;
	if (!info->has_sync || info->aw_ext_length != CEN_AWDL_AW_EXT_LENGTH ||
	    !info->presence)
		return -EINVAL;
	memset(p, 0, sizeof(*p));
	if (!cen_awdl_rx_time(rt, &p->rx_time))
		return -ENODATA;
	ether_addr_copy(p->addr, info->mac);
	ether_addr_copy(p->top_master, info->top_master);
	p->top_metric = info->top_master_metric;
	p->distance = info->distance_from_top + 1;
	p->channel = info->master_channel;
	p->tx_delay = info->tx_delay;
	p->down_counter = info->down_counter;
	p->aw_period = info->aw_period;
	p->aw_length = info->aw_length;
	p->presence = info->presence;
	p->aw_seq = info->aw_seq;
	return 0;
}

static size_t cen_awdl_append_tlv(u8 *buf, size_t capacity, size_t offset,
				  u16 tag, const void *val, u16 length)
{
	struct cen_awdl_tlv_hdr hdr;

	if (offset + sizeof(hdr) + length > capacity)
		return offset;
	hdr.tag = cpu_to_le16(tag);
	hdr.length = cpu_to_le16(length);
	memcpy(buf + offset, &hdr, sizeof(hdr));
	if (length)
		memcpy(buf + offset + sizeof(hdr), val, length);
	return offset + sizeof(hdr) + length;
}

static void cen_awdl_parse_defaults(struct centauri_awdl *awdl,
				    const u8 *reply, size_t size)
{
	size_t pos = 0;

	while (pos + sizeof(struct cen_awdl_tlv_hdr) <= size) {
		const struct cen_awdl_tlv_hdr *hdr = (const void *)(reply + pos);
		u16 tag = le16_to_cpu(hdr->tag);
		u16 len = le16_to_cpu(hdr->length);
		const u8 *val = reply + pos + sizeof(*hdr);

		if (len > size - pos - sizeof(*hdr))
			break;
		switch (tag) {
		case CEN_AWDL_TLV_CAPS:
			if (len >= 1)
				awdl->max_peers = val[0];
			break;
		case CEN_AWDL_TLV_GENERAL_CFG:
			if (len >= sizeof(awdl->general_cfg))
				memcpy(&awdl->general_cfg, val,
				       sizeof(awdl->general_cfg));
			break;
		case CEN_AWDL_TLV_ELECTION:
			if (len >= sizeof(awdl->election))
				memcpy(&awdl->election, val,
				       sizeof(awdl->election));
			break;
		case CEN_AWDL_TLV_EXTRA_ELECTION:
			if (len >= sizeof(awdl->extra_election)) {
				memcpy(awdl->extra_election, val,
				       sizeof(awdl->extra_election));
				awdl->extra_election_valid = true;
			}
			break;
		case CEN_AWDL_TLV_MIF_SYNC:
			if (len >= sizeof(awdl->mif_sync))
				memcpy(&awdl->mif_sync, val,
				       sizeof(awdl->mif_sync));
			break;
		case CEN_AWDL_TLV_SYNC_PARAMS:
			if (len >= 4 && len <= sizeof(awdl->sync_params)) {
				memcpy(awdl->sync_params, val, len);
				awdl->sync_params_len = len;
				if (awdl->sync_params[3])
					awdl->master_channel =
						awdl->sync_params[3];
			}
			break;
		case CEN_AWDL_TLV_VHT_IE:
			if (len >= 2 && len <= sizeof(awdl->vht_ie) &&
			    val[0] == WLAN_EID_VHT_CAPABILITY) {
				memcpy(awdl->vht_ie, val, len);
				awdl->vht_ie_len = len;
			}
			break;
		case CEN_AWDL_TLV_CHANSEQ:
			/*
			 * The firmware reports a channel-6-only sequence. Keep
			 * the host sequence, which also covers channel 149.
			 */
			break;
		default:
			break;
		}
		pos += sizeof(*hdr) + len;
	}
}

/*
 * Fill the synchronization fields of a 0xfe00 copy: synchronize, the
 * election role and the master to synchronize to (our own address while we
 * are the top master).
 */
static void cen_awdl_fill_sync_state(const struct centauri_awdl *awdl, u8 *xel)
{
	xel[CEN_AWDL_XEL_SYNC_ON] = 1;
	xel[CEN_AWDL_XEL_ROLE] = CEN_AWDL_SYNC_ROLE_ELECTION;
	xel[CEN_AWDL_XEL_ADV_VALID] = 0;
	if (!is_zero_ether_addr(awdl->sync_addr))
		ether_addr_copy(xel + CEN_AWDL_XEL_SYNC_ADDR, awdl->sync_addr);
	else if (awdl->netdev)
		ether_addr_copy(xel + CEN_AWDL_XEL_SYNC_ADDR,
				awdl->netdev->dev_addr);
}

/*
 * 0xfe00 that hands the firmware a parent's timing: the master to
 * synchronize to, the valid flag and the parent frame's receive time, TX
 * delay, down counter, AW period, AW length, presence mode and AW
 * sequence. The valid flag is never cached; later 0xfe00 pushes clear it.
 */
static void cen_awdl_build_advert(const struct centauri_awdl *awdl,
				  const struct cen_awdl_parent *p, u8 *xel)
{
	memcpy(xel, awdl->extra_election, CEN_AWDL_EXTRA_ELECTION_LEN);
	cen_awdl_fill_sync_state(awdl, xel);
	ether_addr_copy(xel + CEN_AWDL_XEL_SYNC_ADDR, p->addr);
	xel[CEN_AWDL_XEL_ADV_VALID] = 1;
	put_unaligned_le32(p->rx_time, xel + CEN_AWDL_XEL_ADV_RX_TIME);
	put_unaligned_le32(p->tx_delay, xel + CEN_AWDL_XEL_ADV_TX_DELAY);
	put_unaligned_le16(p->down_counter, xel + CEN_AWDL_XEL_ADV_DOWN_COUNTER);
	put_unaligned_le16(p->aw_period, xel + CEN_AWDL_XEL_ADV_AW_PERIOD);
	put_unaligned_le16(p->aw_length, xel + CEN_AWDL_XEL_ADV_AW_LENGTH);
	xel[CEN_AWDL_XEL_ADV_PRESENCE] = p->presence;
	put_unaligned_le16(p->aw_seq, xel + CEN_AWDL_XEL_ADV_AW_SEQ);
}

static size_t cen_awdl_build_start_payload(const struct centauri_awdl *awdl,
					   u8 *payload, size_t capacity)
{
	struct cen_awdl_election_params el = awdl->election;
	struct cen_awdl_mif_sync_params mif = awdl->mif_sync;
	u8 extra_el[CEN_AWDL_EXTRA_ELECTION_LEN];
	u8 sync[CEN_AWDL_SYNC_PARAMS_MAX];
	size_t off = 5;

	if (capacity < 5)
		return 0;
	memset(payload, 0, 5);
	put_unaligned_le16(0x0602, payload);
	{
		static const u8 gcfg[3];

		off = cen_awdl_append_tlv(payload, capacity, off,
					  CEN_AWDL_TLV_GENERAL_CFG, gcfg,
					  sizeof(gcfg));
	}

	if (awdl->netdev && is_zero_ether_addr(el.top_master))
		ether_addr_copy(el.top_master, awdl->netdev->dev_addr);
	off = cen_awdl_append_tlv(payload, capacity, off,
				  CEN_AWDL_TLV_ELECTION, &el, CEN_AWDL_EL_TX_LEN);

	if (awdl->extra_election_valid) {
		memcpy(extra_el, awdl->extra_election, sizeof(extra_el));
		cen_awdl_fill_sync_state(awdl, extra_el);
		off = cen_awdl_append_tlv(payload, capacity, off,
					  CEN_AWDL_TLV_EXTRA_ELECTION,
					  extra_el, CEN_AWDL_XEL_TX_LEN);
	}

	mif.enable_mif = 1;
	mif.enable_psf = 1;
	if (is_zero_ether_addr(mif.bssid))
		ether_addr_copy(mif.bssid, cen_awdl_default_bssid);
	off = cen_awdl_append_tlv(payload, capacity, off,
				  CEN_AWDL_TLV_MIF_SYNC, &mif, sizeof(mif));

	if (awdl->sync_params_len)
		off = cen_awdl_append_tlv(payload, capacity, off,
					  CEN_AWDL_TLV_SYNC_PARAMS,
					  sync, cen_awdl_sync_build(awdl, sync));

	return off;
}

/*
 * The firmware picks the rates and the aggregation it uses towards a peer, so
 * it is told what the peer can receive: @ht and @vht are the peer's own
 * capabilities, NULL when it has not advertised any. Returns the length to
 * send.
 */
static size_t cen_awdl_build_peer_add(struct cen_awdl_peer_add_req *req,
				      const u8 *mac,
				      const struct cen_awdl_chanseq *chanseq,
				      const u8 *ht, const u8 *vht)
{
	memset(req, 0, sizeof(*req));
	ether_addr_copy(req->mac, mac);
	memcpy(req->chanseq, chanseq, sizeof(req->chanseq));
	if (!ht)
		return CEN_AWDL_PEER_ADD_BASE_LEN;
	req->ht_eid = WLAN_EID_HT_CAPABILITY;
	req->ht_len = sizeof(req->ht);
	memcpy(req->ht, ht, sizeof(req->ht));
	if (!vht)
		return CEN_AWDL_PEER_ADD_BASE_LEN;
	req->vht_hdr.tag = cpu_to_le16(CEN_AWDL_TLV_PEER_VHT);
	req->vht_hdr.length = cpu_to_le16(sizeof(req->vht));
	memcpy(req->vht, vht, sizeof(req->vht));
	return sizeof(*req);
}

/* 0xfe0a as the traced host sends it after START and every ~5 s; meaning unknown. */
static void cen_awdl_push_fe0a_locked(struct centauri_awdl *awdl)
{
	static const u8 val[2] = { 0x6e, 0x01 };
	u8 buf[8];
	size_t len;

	len = cen_awdl_append_tlv(buf, sizeof(buf), 0, CEN_AWDL_TLV_FE0A,
				  val, sizeof(val));
	cen_awdl_cmd(awdl, CEN_AWDL_CMD_SET_PARAMS, buf, len, NULL, NULL);
}

static void cen_awdl_init_defaults(struct centauri_awdl *awdl)
{
	awdl->max_peers = 0;
	awdl->master_channel = 6;
	awdl->country[0] = 'U';
	awdl->country[1] = 'S';
	awdl->country[2] = 0;
	awdl->general_cfg.fw_llc_encap = 0;
	awdl->general_cfg.virtual_if_disable = 0;

	memset(&awdl->election, 0, sizeof(awdl->election));
	awdl->election.self_metric = cpu_to_le32(60);
	awdl->election.top_master_metric = cpu_to_le32(60);

	memset(awdl->extra_election, 0, sizeof(awdl->extra_election));
	awdl->extra_election[CEN_AWDL_XEL_SYNC_ON] = 1;
	awdl->extra_election[CEN_AWDL_XEL_ROLE] = CEN_AWDL_SYNC_ROLE_ELECTION;
	awdl->extra_election_valid = true;

	memset(&awdl->mif_sync, 0, sizeof(awdl->mif_sync));
	awdl->mif_sync.enable_mif = 1;
	awdl->mif_sync.enable_psf = 1;
	awdl->mif_sync.base_mif_offset = cpu_to_le16(16);
	awdl->mif_sync.mif_multiplier = 4;
	awdl->mif_sync.max_psf_lifetime = 3;
	ether_addr_copy(awdl->mif_sync.bssid, cen_awdl_default_bssid);
	awdl->mif_sync.psf_period_master = cpu_to_le16(110);
	awdl->mif_sync.psf_period_non_master = cpu_to_le16(440);
	strscpy(awdl->arpa, "aurora", sizeof(awdl->arpa));

	cen_awdl_build_default_chanseq(&awdl->chanseq, 6, 0, 149);
}

/*
 * The station's channel in every slot but three: channel 6 in slot 8, 44 in
 * slot 9 and 149 in slot 10. Apple peers are heard on these in these slots
 * whatever channel their own station is on, an idle one on 6 and 149 at least.
 * A peer whose access point is on another channel than ours may share nothing
 * else with us. One that this country does not allow is left out.
 */
static void cen_awdl_build_station_chanseq(struct centauri_awdl *awdl, u8 ch)
{
	struct cen_awdl_chanseq *seq = &awdl->chanseq;
	static const u8 common[] = { 6, 44, 149 };
	unsigned int i;

	cen_awdl_build_default_chanseq(seq, 6, ch, ch);
	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++)
		seq->channels[i] = cpu_to_le16(cen_awdl_encode_channel(ch));
	for (i = 0; i < ARRAY_SIZE(common); i++) {
		if (centauri_wifi_channel_closed(awdl->wifi, common[i]))
			continue;
		seq->channels[8 + i] =
			cpu_to_le16(cen_awdl_encode_channel(common[i]));
	}
}

/*
 * A channel we may join a peer on: no radar detection, not 6 GHz, and one that
 * cen_awdl_sync_build() can name, or the firmware would get two sequences that
 * differ.
 */
static bool cen_awdl_can_meet_on(const struct centauri_awdl *awdl, u8 ch)
{
	return ((ch >= 1 && ch <= 13) ||
		((ch <= 48 || ch >= 149) && cen_awdl_lower_of_pair(ch))) &&
	       !centauri_wifi_channel_closed(awdl->wifi, ch);
}

/* Frames between two looks that make a peer worth a meeting */
#define CEN_AWDL_MEET_FRAMES	64
/* Changes of a peer's slots after which one of two that follow each other stops */
#define CEN_AWDL_MEET_MOVES	8
/* Two that follow each other change at nearly every look; later ones are the peer's */
#define CEN_AWDL_MEET_SWAP	(2 * HZ)
/* After a sequence that the firmware did not take */
#define CEN_AWDL_MEET_RETRY	(5 * HZ)
/* Slots of 16 that stay with the station, whatever a peer's sequence has */
#define CEN_AWDL_STATION_SLOTS	4

/*
 * Note at each look which peers move so much data that it is worth being on
 * their channels: many frames since the last look, until there was no such
 * look for CEN_AWDL_PEER_IDLE. A peer with a few frames now and then must not
 * take the station's slots, nor those for a transfer with another peer.
 */
static void cen_awdl_weigh_data_peers(struct cen_awdl_data_peer *peers,
				      unsigned long now)
{
	unsigned int i;

	for (i = 0; i < CEN_AWDL_DATA_PEERS; i++) {
		struct cen_awdl_data_peer *p = &peers[i];

		if (p->active && p->frames >= CEN_AWDL_MEET_FRAMES) {
			p->bulk = true;
			p->bulk_at = now;
		} else if (!p->active ||
			   !time_before(now, p->bulk_at + CEN_AWDL_PEER_IDLE)) {
			p->bulk = false;
		}
		p->frames = 0;
	}
}

/*
 * Be where the peer is that much data goes to or comes from: in each slot in
 * which it is on a channel, take that one. Two devices with stations on
 * different channels share one to three slots of 16 otherwise. The sequence is
 * that of the station again when the peer is done. Another host may do the
 * same with our slots, so the two would change places for ever; after some
 * changes shortly after each other the one with the higher address stays on
 * its station's channel. Slots 4-7 stay as they are when the peer would leave
 * the station fewer than four: for its own traffic, because the firmware
 * rejects a 2.4 GHz join outside the sequence, and without a station because a
 * scan is not finished when AWDL has all 16 slots.
 */
static void cen_awdl_meet_data_peer(struct centauri_awdl *awdl)
{
	const __le16 home = awdl->chanseq.channels[4];
	const struct cen_awdl_data_peer *peer = NULL;
	unsigned int kept = 0;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&awdl->peer_lock, flags);
	for (i = 0; i < CEN_AWDL_DATA_PEERS; i++) {
		const struct cen_awdl_data_peer *p = &awdl->data_peers[i];

		if (!p->active || !p->bulk)
			continue;
		/* One peer at a time: the one we are with already, else the last. */
		if (ether_addr_equal(p->mac, awdl->meet.mac)) {
			peer = p;
			break;
		}
		if (!peer || time_after(p->last, peer->last))
			peer = p;
	}
	if (!peer) {
		memset(&awdl->meet, 0, sizeof(awdl->meet));
		goto out;
	}
	if (!ether_addr_equal(peer->mac, awdl->meet.mac)) {
		memset(&awdl->meet, 0, sizeof(awdl->meet));
		ether_addr_copy(awdl->meet.mac, peer->mac);
	}
	if (awdl->meet.moves >= CEN_AWDL_MEET_MOVES && awdl->netdev &&
	    memcmp(awdl->netdev->dev_addr, peer->mac, ETH_ALEN) > 0)
		goto out;
	for (i = 0; i < CEN_AWDL_PEER_SEQS; i++) {
		const struct cen_awdl_peer_seq *p = &awdl->peer_seqs[i];
		unsigned int slot;

		if (!ether_addr_equal(p->mac, peer->mac))
			continue;
		for (slot = 0; slot < CEN_AWDL_CHANSEQ_SLOTS; slot++) {
			u8 ch = le16_to_cpu(p->seq.channels[slot]) & 0xff;

			if (cen_awdl_can_meet_on(awdl, ch))
				awdl->chanseq.channels[slot] =
					cpu_to_le16(cen_awdl_encode_channel(ch));
		}
		break;
	}
	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++)
		kept += awdl->chanseq.channels[i] == home;
	if (kept < CEN_AWDL_STATION_SLOTS)
		for (i = 4; i < 4 + CEN_AWDL_STATION_SLOTS; i++)
			awdl->chanseq.channels[i] = home;
out:
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
}

/*
 * The channel sequence for a station on channel @c (0: none), unless one was
 * written to debugfs: with the station on 2.4 GHz or on the lower channel of a
 * 5 GHz 40 MHz pair, that channel but for the three slots all peers share; else
 * 6 and 149. The slots of a peer in a transfer come before these.
 */
static void cen_awdl_follow_station_chanseq(struct centauri_awdl *awdl,
					    unsigned int c)
{
	if (awdl->chanseq_written)
		return;
	if (c && c <= 14) {
		cen_awdl_build_station_chanseq(awdl, c);
		awdl->master_channel = c;
	} else if (cen_awdl_lower_of_pair(c)) {
		cen_awdl_build_station_chanseq(awdl, c);
		awdl->master_channel = 6;
	} else {
		cen_awdl_build_default_chanseq(&awdl->chanseq, 6, 0, 149);
		awdl->master_channel = 6;
	}
	cen_awdl_meet_data_peer(awdl);
}

/* Follow the station again; true when the sequence or the master channel changed. */
static bool cen_awdl_refollow_station(struct centauri_awdl *awdl,
				      unsigned int c)
{
	struct cen_awdl_chanseq old = awdl->chanseq;
	u8 old_master = awdl->master_channel;

	cen_awdl_follow_station_chanseq(awdl, c);
	return memcmp(&old, &awdl->chanseq, sizeof(old)) ||
	       old_master != awdl->master_channel;
}

static int cen_awdl_push_chanseq_locked(struct centauri_awdl *awdl)
{
	size_t cmd_len = 0;
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	if (awdl->sync_params_len >= 4)
		awdl->sync_params[3] = awdl->master_channel;
	cmd_len = cen_awdl_append_tlv(awdl->start_buf, sizeof(awdl->start_buf),
				      cmd_len, CEN_AWDL_TLV_CHANSEQ,
				      &awdl->chanseq, CEN_AWDL_CS_TX_LEN);
	if (awdl->sync_params_len)
		cmd_len = cen_awdl_append_tlv(awdl->start_buf,
					      sizeof(awdl->start_buf), cmd_len,
					      CEN_AWDL_TLV_SYNC_PARAMS,
					      awdl->sync_out,
					      cen_awdl_sync_build(awdl, awdl->sync_out));
	ret = cen_awdl_cmd(awdl,
			   CEN_AWDL_CMD_SET_PARAMS,
			   awdl->start_buf, cmd_len, NULL, NULL);
	if (ret)
		dev_dbg(centauri_wifi_dev(awdl->wifi),
			"AWDL channel-sequence update returned %d\n", ret);
	return ret;
}

static int cen_awdl_push_extra_tlvs_locked(struct centauri_awdl *awdl);

static int cen_awdl_push_election_locked(struct centauri_awdl *awdl)
{
	u8 extra_el[CEN_AWDL_EXTRA_ELECTION_LEN];
	size_t cmd_len = 0;
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	cmd_len = cen_awdl_append_tlv(awdl->start_buf, sizeof(awdl->start_buf),
				      cmd_len, CEN_AWDL_TLV_ELECTION,
				      &awdl->election, CEN_AWDL_EL_TX_LEN);
	if (awdl->extra_election_valid) {
		memcpy(extra_el, awdl->extra_election, sizeof(extra_el));
		cen_awdl_fill_sync_state(awdl, extra_el);
		cmd_len = cen_awdl_append_tlv(awdl->start_buf,
					      sizeof(awdl->start_buf), cmd_len,
					      CEN_AWDL_TLV_EXTRA_ELECTION,
					      extra_el, CEN_AWDL_XEL_TX_LEN);
	}
	if (awdl->sync_params_len >= 4) {
		awdl->sync_params[3] = awdl->master_channel;
		cmd_len = cen_awdl_append_tlv(awdl->start_buf,
					      sizeof(awdl->start_buf), cmd_len,
					      CEN_AWDL_TLV_SYNC_PARAMS,
					      awdl->sync_out,
					      cen_awdl_sync_build(awdl, awdl->sync_out));
	}
	ret = cen_awdl_cmd(awdl,
			   CEN_AWDL_CMD_SET_PARAMS,
			   awdl->start_buf, cmd_len, NULL, NULL);
	if (ret)
		dev_dbg(centauri_wifi_dev(awdl->wifi),
			"AWDL election update returned %d\n", ret);
	else if (time_after(jiffies, awdl->tlvs_pushed_at + HZ))
		/* The election tree changed; at most one rebuild a second. */
		cen_awdl_push_extra_tlvs_locked(awdl);
	return ret;
}

static int cen_awdl_push_extra_tlvs_locked(struct centauri_awdl *awdl)
{
	size_t extra_len, mif_len, cmd_len = 0;
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	extra_len = cen_awdl_build_template(awdl, awdl->extra_tlv_buf,
					    sizeof(awdl->extra_tlv_buf), false);
	mif_len = cen_awdl_build_template(awdl, awdl->mif_tlv_buf,
					  sizeof(awdl->mif_tlv_buf), true);
	if (!extra_len)
		return 0;

	cmd_len = cen_awdl_append_tlv(awdl->start_buf, sizeof(awdl->start_buf),
				      cmd_len, CEN_AWDL_TLV_PSF_EXTRA,
				      awdl->extra_tlv_buf, extra_len);
	cmd_len = cen_awdl_append_tlv(awdl->start_buf, sizeof(awdl->start_buf),
				      cmd_len, CEN_AWDL_TLV_MIF_EXTRA,
				      awdl->mif_tlv_buf, mif_len);
	ret = cen_awdl_cmd(awdl,
			   CEN_AWDL_CMD_SET_PARAMS,
			   awdl->start_buf, cmd_len, NULL, NULL);
	if (ret) {
		awdl->extra_tlvs_len = 0;
		awdl->mif_tlvs_len = 0;
		dev_dbg(centauri_wifi_dev(awdl->wifi),
			"AWDL frame template update (%zu/%zu B) returned %d\n",
			extra_len, mif_len, ret);
		return ret;
	}
	awdl->extra_tlvs_len = extra_len;
	awdl->mif_tlvs_len = mif_len;
	awdl->tlvs_pushed_at = jiffies;
	awdl->tlvs_pushes++;
	return 0;
}

/*
 * Follow a parent: hand the firmware its timing on its own first, then
 * the new election state and the parent as the master to synchronize to.
 * Returns 0 when we follow it, else what the firmware said to its timing.
 */
static int cen_awdl_follow_parent_locked(struct centauri_awdl *awdl,
					 const struct cen_awdl_parent *p)
{
	u8 xel[CEN_AWDL_EXTRA_ELECTION_LEN];
	size_t cmd_len;
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	cen_awdl_build_advert(awdl, p, xel);
	cmd_len = cen_awdl_append_tlv(awdl->start_buf, sizeof(awdl->start_buf),
				      0, CEN_AWDL_TLV_EXTRA_ELECTION,
				      xel, CEN_AWDL_XEL_TX_LEN);
	ret = cen_awdl_cmd(awdl,
			   CEN_AWDL_CMD_SET_PARAMS,
			   awdl->start_buf, cmd_len, NULL, NULL);
	if (ret) {
		/* Do not retry on every frame of the same parent. */
		awdl->follow_fails++;
		awdl->follow_rc = ret;
		WRITE_ONCE(awdl->follow_retry_at, jiffies + HZ);
		dev_info_ratelimited(centauri_wifi_dev(awdl->wifi),
				     "AWDL parent timing for %pM rejected: %d\n",
				     p->addr, ret);
		return ret;
	}
	ether_addr_copy(awdl->election.top_master, p->top_master);
	awdl->election.top_master_metric = cpu_to_le32(p->top_metric);
	awdl->election.distance_from_top = p->distance;
	ether_addr_copy(awdl->sync_addr, p->addr);
	if (p->channel)
		awdl->master_channel = p->channel;
	WRITE_ONCE(awdl->parent_seen, jiffies);
	WRITE_ONCE(awdl->following, true);
	awdl->adoptions++;
	ret = cen_awdl_push_election_locked(awdl);
	/* The traced host rebuilds its frame templates for the new tree. */
	if (!ret)
		ret = cen_awdl_push_extra_tlvs_locked(awdl);
	if (ret) {
		awdl->follow_fails++;
		awdl->follow_rc = ret;
	}
	dev_info_ratelimited(centauri_wifi_dev(awdl->wifi),
			     "AWDL following %pM: top master %pM metric %u distance %u, rx time %u tx delay %u down counter %u, election push %d\n",
			     p->addr, p->top_master, p->top_metric, p->distance,
			     p->rx_time, p->tx_delay, p->down_counter, ret);
	mod_delayed_work(system_percpu_wq, &awdl->follow_work, HZ);
	return 0;
}

static void cen_awdl_become_root_locked(struct centauri_awdl *awdl)
{
	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	WRITE_ONCE(awdl->following, false);
	awdl->election.distance_from_top = 0;
	ether_addr_copy(awdl->election.top_master, awdl->netdev->dev_addr);
	awdl->election.top_master_metric = awdl->election.self_metric;
	ether_addr_copy(awdl->sync_addr, awdl->netdev->dev_addr);
	awdl->reverts++;
	cen_awdl_push_election_locked(awdl);
}

static void cen_awdl_follow_work(struct work_struct *work)
{
	struct centauri_awdl *awdl = container_of(to_delayed_work(work),
						  struct centauri_awdl,
						  follow_work);

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	if (!awdl->active || !READ_ONCE(awdl->following) ||
	    centauri_wifi_is_stopping(awdl->wifi) ||
	    centauri_wifi_is_paused(awdl->wifi))
		goto out;
	if (time_after(jiffies, READ_ONCE(awdl->parent_seen) +
				CEN_AWDL_PARENT_TIMEOUT)) {
		dev_info(centauri_wifi_dev(awdl->wifi),
			 "AWDL parent %pM went quiet or has no master for us; top master again\n",
			 awdl->sync_addr);
		cen_awdl_become_root_locked(awdl);
	} else {
		schedule_delayed_work(&awdl->follow_work, HZ);
	}
out:
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
}

/* The traced host re-sends its election and sync state every ~3.15 s. */
#define CEN_AWDL_REFRESH_MS		3150U

static void cen_awdl_schedule_refresh(struct centauri_awdl *awdl)
{
	mod_delayed_work(system_percpu_wq, &awdl->refresh_work,
			 msecs_to_jiffies(CEN_AWDL_REFRESH_MS));
}

/*
 * The periodic election refresh: the election, 0xfe00 and sync parameters
 * as one SET_PARAMS, then the MIF/PSF sync parameters with the sync
 * parameters again, as the traced host sends them on every refresh.
 */
static void cen_awdl_refresh_work(struct work_struct *work)
{
	struct centauri_awdl *awdl = container_of(to_delayed_work(work),
						  struct centauri_awdl,
						  refresh_work);
	struct cen_awdl_mif_sync_params mif;
	size_t cmd_len = 0;
	int ret;

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	if (!awdl->active || centauri_wifi_is_stopping(awdl->wifi) ||
	    centauri_wifi_is_paused(awdl->wifi))
		goto out;
	if (is_zero_ether_addr(awdl->election.top_master)) {
		ether_addr_copy(awdl->election.top_master,
				awdl->netdev->dev_addr);
		awdl->election.top_master_metric = awdl->election.self_metric;
	}
	ret = cen_awdl_push_election_locked(awdl);
	if (!ret) {
		mif = awdl->mif_sync;
		mif.enable_mif = 1;
		mif.enable_psf = 1;
		if (is_zero_ether_addr(mif.bssid))
			ether_addr_copy(mif.bssid, cen_awdl_default_bssid);
		cmd_len = cen_awdl_append_tlv(awdl->start_buf,
					      sizeof(awdl->start_buf), cmd_len,
					      CEN_AWDL_TLV_MIF_SYNC,
					      &mif, sizeof(mif));
		if (awdl->sync_params_len >= 4)
			cmd_len = cen_awdl_append_tlv(awdl->start_buf,
						      sizeof(awdl->start_buf),
						      cmd_len,
						      CEN_AWDL_TLV_SYNC_PARAMS,
						      awdl->sync_out,
						      cen_awdl_sync_build(awdl, awdl->sync_out));
		ret = cen_awdl_cmd(awdl,
				   CEN_AWDL_CMD_SET_PARAMS,
				   awdl->start_buf, cmd_len,
				   NULL, NULL);
	}
	/* The traced host re-sends its frame templates in the same bursts. */
	if (!ret)
		ret = cen_awdl_push_extra_tlvs_locked(awdl);
	if (!ret)
		cen_awdl_push_fe0a_locked(awdl);
	awdl->refreshes++;
	awdl->refresh_rc = ret;
	cen_awdl_schedule_refresh(awdl);
out:
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
}

static void cen_awdl_sync_active_rings(struct centauri_awdl *awdl)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&awdl->peer_lock, flags);
	for (i = 0; i < CEN_AWDL_MAX_PEER_RINGS; i++) {
		const struct cen_awdl_tx_ring *r = &awdl->rings[i + 1];

		awdl->active_ring_valid[i] = r->opened && r->in_use;
		if (awdl->active_ring_valid[i])
			ether_addr_copy(awdl->active_ring_macs[i], r->peer_mac);
	}
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
}

/*
 * Queue @mac for the firmware's peer cache. Only unicast TX sets @want_ring:
 * a peer only heard needs no TX ring.
 */
static void cen_awdl_queue_peer(struct centauri_awdl *awdl, const u8 *mac,
				bool want_ring)
{
	unsigned long flags;
	unsigned int i;

	if (!awdl || !READ_ONCE(awdl->active) || !mac ||
	    !is_valid_ether_addr(mac))
		return;
	if (awdl->netdev && ether_addr_equal(mac, awdl->netdev->dev_addr))
		return;

	spin_lock_irqsave(&awdl->peer_lock, flags);
	if (!READ_ONCE(awdl->active))
		goto out_unlock;
	for (i = 0; i < CEN_AWDL_MAX_PEER_RINGS; i++) {
		if (awdl->active_ring_valid[i] &&
		    ether_addr_equal(awdl->active_ring_macs[i], mac))
			goto out_unlock;
	}
	for (i = 0; i < awdl->pending_peer_count; i++) {
		if (ether_addr_equal(awdl->pending_peers[i].mac, mac)) {
			awdl->pending_peers[i].want_ring |= want_ring;
			goto out_unlock;
		}
	}
	if (awdl->pending_peer_count < CEN_AWDL_PENDING_PEERS_MAX) {
		struct cen_awdl_pending_peer *slot =
			&awdl->pending_peers[awdl->pending_peer_count++];

		ether_addr_copy(slot->mac, mac);
		slot->want_ring = want_ring;
		schedule_work(&awdl->peer_work);
	}
out_unlock:
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
}

static void cen_awdl_close_ring_locked(struct centauri_awdl *awdl,
				       struct cen_awdl_tx_ring *ring)
{
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	if (!ring->opened)
		return;
	ret = centauri_wifi_close_awdl_tx_ring(awdl->wifi, ring->tr_id);
	if (ret)
		dev_dbg(centauri_wifi_dev(awdl->wifi),
			"AWDL TX ring %u close returned %d\n",
			ring->tr_id, ret);
	ring->opened = false;
	ring->in_use = false;
	WRITE_ONCE(ring->inflight, 0);
	memset(ring->tx_busy, 0, sizeof(ring->tx_busy));
	eth_zero_addr(ring->peer_mac);
}

static bool cen_awdl_ring_idle(const struct cen_awdl_tx_ring *ring)
{
	unsigned int i;

	for (i = 0; i < CEN_AWDL_TX_SLOTS; i++) {
		if (ring->tx_busy[i])
			return false;
	}
	return true;
}

static int cen_awdl_open_ring_locked(struct centauri_awdl *awdl,
				     struct cen_awdl_tx_ring *ring,
				     bool mcbc, const u8 *dst_mac)
{
	struct cen_awdl_tx_clientdata cd;
	int ret;

	cen_awdl_build_tx_clientdata(&cd, mcbc, dst_mac);
	ret = centauri_wifi_open_awdl_tx_ring(awdl->wifi, ring->tr_id,
					      ring->ring_offset,
					      CEN_AWDL_TX_SLOTS, &cd);
	if (ret)
		return ret;
	ring->opened = true;
	ring->in_use = true;
	WRITE_ONCE(ring->inflight, 0);
	WRITE_ONCE(ring->completed_at, jiffies);
	memset(ring->tx_busy, 0, sizeof(ring->tx_busy));
	if (mcbc)
		eth_broadcast_addr(ring->peer_mac);
	else
		ether_addr_copy(ring->peer_mac, dst_mac);
	ring->last_used = jiffies;
	return 0;
}

static int cen_awdl_apply_defaults(struct centauri_awdl *awdl, int query_ret,
				   const u8 *reply, size_t reply_size)
{
	if (query_ret)
		return query_ret;
	if (!reply || !reply_size)
		return -EOPNOTSUPP;
	awdl->max_peers = 0;
	cen_awdl_parse_defaults(awdl, reply, reply_size);
	if (!awdl->max_peers)
		return -EOPNOTSUPP;
	awdl->defaults_loaded = true;
	awdl->default_self_metric = awdl->election.self_metric;
	awdl->default_mif_sync = awdl->mif_sync;
	memcpy(awdl->default_xel_head, awdl->extra_election,
	       sizeof(awdl->default_xel_head));
	return 0;
}

static int cen_awdl_query_defaults_locked(struct centauri_awdl *awdl)
{
	size_t reply_size = sizeof(awdl->reply_buf);
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	ret = cen_awdl_cmd(awdl, CEN_AWDL_CMD_GET_DEFAULTS,
			   NULL, 0, awdl->reply_buf, &reply_size);
	ret = cen_awdl_apply_defaults(awdl, ret, awdl->reply_buf,
				      min(reply_size, sizeof(awdl->reply_buf)));
	if (!ret)
		dev_dbg(centauri_wifi_dev(awdl->wifi),
			"AWDL firmware sync defaults: %*ph\n",
			(int)sizeof(awdl->extra_election),
			awdl->extra_election);
	else
		dev_dbg(centauri_wifi_dev(awdl->wifi),
			"AWDL default query unavailable: %d\n", ret);
	return ret;
}

static int cen_awdl_start_locked(struct centauri_awdl *awdl)
{
	unsigned long flags;
	size_t start_size;
	bool restart;
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	if (awdl->active)
		return 0;
	if (centauri_wifi_is_stopping(awdl->wifi) ||
	    centauri_wifi_is_paused(awdl->wifi))
		return -ENODEV;

	ret = centauri_wifi_ensure_shared_data_rings(awdl->wifi);
	if (ret)
		return ret;

	if (!awdl->defaults_loaded) {
		ret = cen_awdl_query_defaults_locked(awdl);
		if (ret)
			return ret;
	}
	/*
	 * Start values as traced: self metric 65, PSF periods 110/0 and 0xfe00
	 * bytes 1-3 as ba 00 00 (the firmware's defaults say 100/429 and c9 ba ce).
	 */
	awdl->election.self_metric = cpu_to_le32(65);
	awdl->mif_sync = awdl->default_mif_sync;
	memcpy(awdl->extra_election, awdl->default_xel_head,
	       sizeof(awdl->default_xel_head));
	awdl->mif_sync.psf_period_master = cpu_to_le16(110);
	awdl->mif_sync.psf_period_non_master = 0;
	awdl->extra_election[1] = 0xba;
	awdl->extra_election[2] = 0;
	awdl->extra_election[3] = 0;
	WRITE_ONCE(awdl->following, false);
	awdl->parent_moved_at = jiffies - HZ;

	centauri_wifi_get_country(awdl->wifi, awdl->country);
	awdl->election.distance_from_top = 0;
	ether_addr_copy(awdl->election.top_master, awdl->netdev->dev_addr);
	awdl->election.top_master_metric = awdl->election.self_metric;
	ether_addr_copy(awdl->sync_addr, awdl->netdev->dev_addr);

	ret = cen_awdl_cmd(awdl,
			   CEN_AWDL_CMD_CONFIG_MAC,
			   awdl->netdev->dev_addr, ETH_ALEN,
			   NULL, NULL);
	if (ret) {
		dev_err(centauri_wifi_dev(awdl->wifi),
			"AWDL MAC configuration failed: %d\n", ret);
		return ret;
	}

	cen_awdl_follow_station_chanseq(awdl,
					centauri_wifi_station_channel(awdl->wifi));
	if (awdl->sync_params_len >= 4)
		awdl->sync_params[3] = awdl->master_channel;
	start_size = cen_awdl_build_start_payload(awdl, awdl->start_buf,
						  sizeof(awdl->start_buf));
	ret = cen_awdl_cmd(awdl,
			   CEN_AWDL_CMD_START,
			   awdl->start_buf, start_size, NULL, NULL);
	if (ret) {
		dev_err(centauri_wifi_dev(awdl->wifi),
			"AWDL interface start failed: %d\n", ret);
		return ret;
	}

	if (!awdl->rings[0].opened) {
		ret = cen_awdl_open_ring_locked(awdl, &awdl->rings[0],
						true, NULL);
		if (ret) {
			u8 stop[5] = {};

			dev_err(centauri_wifi_dev(awdl->wifi),
				"AWDL MCBC TX ring %u open failed: %d\n",
				awdl->rings[0].tr_id, ret);
			cen_awdl_cmd(awdl,
				     CEN_AWDL_CMD_STOP,
				     stop, sizeof(stop), NULL, NULL);
			return ret;
		}
	}

	spin_lock_irqsave(&awdl->peer_lock, flags);
	WRITE_ONCE(awdl->active, true);
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
	awdl->starts++;
	restart = awdl->scan_paused;
	awdl->scan_paused = false;
	cen_awdl_push_chanseq_locked(awdl);
	cen_awdl_push_fe0a_locked(awdl);
	cen_awdl_push_extra_tlvs_locked(awdl);
	cen_awdl_schedule_refresh(awdl);
	if (!restart)
		dev_info(centauri_wifi_dev(awdl->wifi),
			 "AWDL interface %s active (%pM, master ch %u)\n",
			 awdl->netdev->name, awdl->netdev->dev_addr,
			 awdl->master_channel);
	centauri_wifi_schedule_poll(awdl->wifi);
	return 0;
}

/* No meeting, and none that failed: the next one starts as the first did. */
static void cen_awdl_forget_meeting(struct centauri_awdl *awdl)
{
	memset(&awdl->meet, 0, sizeof(awdl->meet));
	awdl->meet_rc = 0;
	awdl->meet_retry_at = 0;
}

static void cen_awdl_stop_locked(struct centauri_awdl *awdl)
{
	unsigned long flags;
	unsigned int i;
	u8 stop[5] = {};
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	/* Also in the middle of a scan: the end of the scan must not start it. */
	awdl->scan_paused = false;
	if (!awdl->active)
		return;
	spin_lock_irqsave(&awdl->peer_lock, flags);
	WRITE_ONCE(awdl->active, false);
	WRITE_ONCE(awdl->following, false);
	awdl->pending_peer_count = 0;
	awdl->pending_election = false;
	memset(awdl->active_ring_valid, 0, sizeof(awdl->active_ring_valid));
	memset(awdl->data_peers, 0, sizeof(awdl->data_peers));
	cen_awdl_forget_meeting(awdl);
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
	for (i = 0; i < CEN_AWDL_TOTAL_TX_RINGS; i++)
		cen_awdl_close_ring_locked(awdl, &awdl->rings[i]);
	/* The firmware forgets its peers with AWDL */
	memset(awdl->recent_peers, 0, sizeof(awdl->recent_peers));
	if (!centauri_wifi_is_paused(awdl->wifi)) {
		ret = cen_awdl_cmd(awdl,
				   CEN_AWDL_CMD_STOP,
				   stop, sizeof(stop), NULL, NULL);
		if (ret)
			dev_dbg(centauri_wifi_dev(awdl->wifi),
				"AWDL interface stop returned %d\n", ret);
	}
	skb_queue_purge(&awdl->tx_queue);
}

static struct cen_awdl_tx_ring *
cen_awdl_find_peer_ring(struct centauri_awdl *awdl, const u8 *mac)
{
	unsigned int i;

	for (i = 1; i < CEN_AWDL_TOTAL_TX_RINGS; i++) {
		if (awdl->rings[i].opened && awdl->rings[i].in_use &&
		    ether_addr_equal(awdl->rings[i].peer_mac, mac))
			return &awdl->rings[i];
	}
	return NULL;
}

static bool cen_awdl_seq_channels_differ(const struct cen_awdl_chanseq *a,
					 const struct cen_awdl_chanseq *b)
{
	return memcmp(a->channels, b->channels, sizeof(a->channels));
}

/*
 * Remember the sequence and the capabilities @info's sender advertises; a
 * free slot, else the oldest.
 */
static void cen_awdl_note_peer(struct centauri_awdl *awdl,
			       const struct cen_awdl_rx_peer_info *info)
{
	struct cen_awdl_peer_seq *slot = &awdl->peer_seqs[0];
	unsigned long flags;
	unsigned int i;

	if (!info->has_chanseq && !info->has_ht && !info->has_vht)
		return;
	spin_lock_irqsave(&awdl->peer_lock, flags);
	for (i = 0; i < CEN_AWDL_PEER_SEQS; i++) {
		struct cen_awdl_peer_seq *p = &awdl->peer_seqs[i];

		if (ether_addr_equal(p->mac, info->mac)) {
			slot = p;
			break;
		}
		if (is_zero_ether_addr(p->mac)) {
			slot = p;
			break;
		}
		if (time_before(p->seen, slot->seen))
			slot = p;
	}
	if (!ether_addr_equal(slot->mac, info->mac)) {
		memset(slot, 0, sizeof(*slot));
		ether_addr_copy(slot->mac, info->mac);
	}
	if (info->has_chanseq) {
		slot->seq = info->chanseq;
		slot->has_seq = true;
	}
	if (info->has_ht) {
		memcpy(slot->ht, info->ht, sizeof(slot->ht));
		slot->has_ht = true;
	}
	if (info->has_vht) {
		memcpy(slot->vht, info->vht, sizeof(slot->vht));
		slot->has_vht = true;
	}
	slot->seen = jiffies;
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
}

/* What @mac advertised about itself; false when it was not heard yet. */
static bool cen_awdl_peer_note_of(struct centauri_awdl *awdl, const u8 *mac,
				  struct cen_awdl_peer_seq *note)
{
	unsigned long flags;
	bool found = false;
	unsigned int i;

	spin_lock_irqsave(&awdl->peer_lock, flags);
	for (i = 0; i < CEN_AWDL_PEER_SEQS; i++) {
		if (ether_addr_equal(awdl->peer_seqs[i].mac, mac)) {
			*note = awdl->peer_seqs[i];
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
	return found;
}

static struct cen_awdl_tx_ring *
cen_awdl_pick_peer_ring_locked(struct centauri_awdl *awdl, bool *reused)
{
	const unsigned int end = 1 + CEN_AWDL_MAX_PEER_RINGS;
	struct cen_awdl_tx_ring *lru = NULL;
	unsigned int i;

	*reused = false;
	for (i = 1; i < end; i++) {
		if (!awdl->rings[i].opened)
			return &awdl->rings[i];
	}
	for (i = 1; i < end; i++) {
		if (!awdl->rings[i].in_use &&
		    cen_awdl_ring_idle(&awdl->rings[i])) {
			*reused = true;
			return &awdl->rings[i];
		}
	}
	for (i = 1; i < end; i++) {
		struct cen_awdl_tx_ring *r = &awdl->rings[i];

		if (!cen_awdl_ring_idle(r) ||
		    time_before(jiffies, r->last_used + CEN_AWDL_RING_HOLD))
			continue;
		if (!lru || time_before(r->last_used, lru->last_used))
			lru = r;
	}
	if (lru)
		*reused = true;
	return lru;
}

/*
 * Give @mac to the firmware's peer cache unless @known, and with @want_ring
 * a unicast TX ring. A ring is taken from another peer only when that peer
 * has not used it for CEN_AWDL_RING_HOLD; that peer stays in the cache.
 */
static int cen_awdl_add_peer_locked(struct centauri_awdl *awdl, const u8 *mac,
				    bool known, bool want_ring)
{
	struct cen_awdl_peer_add_req req;
	struct cen_awdl_tx_ring *ring;
	bool reused = false;
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	if (!awdl->active)
		return -ENETDOWN;
	if (!is_valid_ether_addr(mac))
		return -EINVAL;

	/* Never re-add a peer whose TX ring is already active in firmware. */
	ring = cen_awdl_find_peer_ring(awdl, mac);
	if (ring) {
		ring->last_used = jiffies;
		return 0;
	}

	if (!known) {
		struct cen_awdl_peer_seq note = {};
		size_t len;

		cen_awdl_peer_note_of(awdl, mac, &note);
		/* The peer's own sequence, else ours stands in for it. */
		if (note.has_seq) {
			awdl->peer_seq_adds++;
			if (cen_awdl_seq_channels_differ(&note.seq,
							 &awdl->chanseq))
				awdl->peer_seq_differs++;
		} else {
			note.seq = awdl->chanseq;
		}
		len = cen_awdl_build_peer_add(&req, mac, &note.seq,
					      note.has_ht ? note.ht : NULL,
					      note.has_vht ? note.vht : NULL);
		ret = cen_awdl_cmd(awdl,
				   CEN_AWDL_CMD_PEER_ADD,
				   &req, len, NULL, NULL);
		if (ret)
			return ret;
		if (len > CEN_AWDL_PEER_ADD_BASE_LEN)
			awdl->peer_vht_adds++;
		if (note.has_ht)
			awdl->peer_ht_adds++;
		else
			awdl->peer_plain_adds++;
	}
	if (!want_ring)
		return 0;

	ring = cen_awdl_pick_peer_ring_locked(awdl, &reused);
	if (!ring)
		return 0;
	if (reused && ring->opened)
		cen_awdl_close_ring_locked(awdl, ring);
	ret = cen_awdl_open_ring_locked(awdl, ring, false, mac);
	if (ret) {
		dev_dbg(centauri_wifi_dev(awdl->wifi),
			"AWDL peer TX ring %u open failed (%d); using MCBC fallback\n",
			ring->tr_id, ret);
		cen_awdl_sync_active_rings(awdl);
		return 0;
	}
	if (reused)
		awdl->peer_ring_reuses++;
	cen_awdl_sync_active_rings(awdl);
	return 0;
}

static int cen_awdl_del_peer_locked(struct centauri_awdl *awdl, const u8 *mac)
{
	struct cen_awdl_tx_ring *ring;
	unsigned int i;
	int ret;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	if (!awdl->active)
		return -ENETDOWN;
	if (!is_valid_ether_addr(mac))
		return -EINVAL;

	ring = cen_awdl_find_peer_ring(awdl, mac);
	if (ring) {
		cen_awdl_close_ring_locked(awdl, ring);
		cen_awdl_sync_active_rings(awdl);
	}
	ret = cen_awdl_cmd(awdl,
			   CEN_AWDL_CMD_PEER_DEL,
			   mac, ETH_ALEN, NULL, NULL);
	for (i = 0; i < CEN_AWDL_RECENT_PEERS; i++) {
		if (ether_addr_equal(awdl->recent_peers[i].mac, mac))
			eth_zero_addr(awdl->recent_peers[i].mac);
	}
	return ret;
}

/*
 * Whether the firmware was given @mac within CEN_AWDL_PEER_RETRY before
 * @now, with @caps capability elements or more. When it was not, @mac is
 * recorded as given at @now in place of the oldest entry of @recent.
 */
static bool cen_awdl_peer_added_lately(struct cen_awdl_recent_peer *recent,
				       const u8 *mac, u8 caps,
				       unsigned long now)
{
	struct cen_awdl_recent_peer *slot = &recent[0];
	unsigned int i;

	for (i = 0; i < CEN_AWDL_RECENT_PEERS; i++) {
		struct cen_awdl_recent_peer *r = &recent[i];

		if (ether_addr_equal(r->mac, mac)) {
			if (caps <= r->caps &&
			    time_before(now, r->added + CEN_AWDL_PEER_RETRY))
				return true;
			slot = r;
			break;
		}
		if (is_zero_ether_addr(r->mac)) {
			slot = r;
			break;
		}
		if (time_before(r->added, slot->added))
			slot = r;
	}
	ether_addr_copy(slot->mac, mac);
	slot->caps = caps;
	slot->added = now;
	return false;
}

/*
 * Whether the firmware knows @mac with all the peer advertises about itself.
 * A peer can be added for a data frame, before its first action frame.
 */
static bool cen_awdl_peer_known_locked(struct centauri_awdl *awdl,
				       const u8 *mac)
{
	struct cen_awdl_peer_seq note = {};

	cen_awdl_peer_note_of(awdl, mac, &note);
	return cen_awdl_peer_added_lately(awdl->recent_peers, mac,
					  note.has_ht + note.has_vht, jiffies);
}

/*
 * Note unicast data to or from @mac at @now in @peers: the peer's own entry,
 * else a free one, else the one idle longest. True when @mac was not active,
 * so the idle check has to run.
 */
static bool cen_awdl_note_data_peer(struct cen_awdl_data_peer *peers,
				    const u8 *mac, unsigned long now)
{
	struct cen_awdl_data_peer *slot = NULL;
	unsigned int i;
	bool was_active;

	for (i = 0; i < CEN_AWDL_DATA_PEERS; i++) {
		struct cen_awdl_data_peer *p = &peers[i];

		if (ether_addr_equal(p->mac, mac)) {
			slot = p;
			break;
		}
		if (!slot || (slot->active &&
			      (!p->active || time_before(p->last, slot->last))))
			slot = p;
	}
	if (!ether_addr_equal(slot->mac, mac)) {
		ether_addr_copy(slot->mac, mac);
		slot->active = false;
	}
	was_active = slot->active;
	if (!was_active) {
		slot->bulk = false;
		slot->frames = 0;
	}
	if (slot->frames < U16_MAX)
		slot->frames++;
	slot->active = true;
	slot->last = now;
	return !was_active;
}

/*
 * Copy each active peer of @peers that has had no unicast data for
 * CEN_AWDL_PEER_IDLE before @now to @due and mark it inactive, once per
 * pause. Returns how many were copied; *@busy says whether a peer is still
 * active.
 */
static u8 cen_awdl_idle_data_peers(struct cen_awdl_data_peer *peers,
				   unsigned long now, u8 due[][ETH_ALEN],
				   bool *busy)
{
	unsigned int i;
	u8 n = 0;

	*busy = false;
	for (i = 0; i < CEN_AWDL_DATA_PEERS; i++) {
		struct cen_awdl_data_peer *p = &peers[i];

		if (!p->active)
			continue;
		if (time_before(now, p->last + CEN_AWDL_PEER_IDLE)) {
			*busy = true;
			continue;
		}
		p->active = false;
		ether_addr_copy(due[n++], p->mac);
	}
	return n;
}

static void cen_awdl_data_seen(struct centauri_awdl *awdl, const u8 *mac)
{
	unsigned long flags;

	if (!awdl || !is_valid_ether_addr(mac))
		return;
	spin_lock_irqsave(&awdl->peer_lock, flags);
	if (READ_ONCE(awdl->active) &&
	    cen_awdl_note_data_peer(awdl->data_peers, mac, jiffies))
		queue_delayed_work(system_percpu_wq, &awdl->idle_work,
				   CEN_AWDL_IDLE_POLL);
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
}

/*
 * The sequence for the peers as they are at @now, with the station on channel
 * @c; true when it changed. The master channel stays: it is that of the master
 * we follow, if there is one.
 */
static bool cen_awdl_meet(struct centauri_awdl *awdl, unsigned int c,
			  unsigned long now)
{
	struct cen_awdl_chanseq old = awdl->chanseq;
	u8 master = awdl->master_channel;

	cen_awdl_follow_station_chanseq(awdl, c);
	awdl->master_channel = master;
	if (!memcmp(&old, &awdl->chanseq, sizeof(old)))
		return false;
	/* The end of a meeting is not a move of the peer. */
	if (!is_zero_ether_addr(awdl->meet.mac) &&
	    awdl->meet.moves < CEN_AWDL_MEET_MOVES) {
		if (time_after(now, awdl->meet.moved_at + CEN_AWDL_MEET_SWAP))
			awdl->meet.moves = 0;
		awdl->meet.moves++;
		awdl->meet.moved_at = now;
	}
	return true;
}

/*
 * The firmware answered @rc to the sequence of a cen_awdl_meet() at @now. When
 * it did not take it, all is as it was before: the sequence @seq and @meet.
 */
static void cen_awdl_meet_sent(struct centauri_awdl *awdl, int rc,
			       const struct cen_awdl_chanseq *seq,
			       const struct cen_awdl_meeting *meet,
			       unsigned long now)
{
	awdl->meets++;
	awdl->meet_rc = rc;
	if (!rc)
		return;
	awdl->chanseq = *seq;
	awdl->meet = *meet;
	awdl->meet_retry_at = now + CEN_AWDL_MEET_RETRY;
}

/* Send the sequence for the peers as they are now; true to look once more. */
static bool cen_awdl_meet_locked(struct centauri_awdl *awdl)
{
	struct cen_awdl_chanseq old = awdl->chanseq;
	struct cen_awdl_meeting old_meet = awdl->meet;
	unsigned long now = jiffies;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	if (awdl->meet_rc && time_before(now, awdl->meet_retry_at))
		return true;
	if (!cen_awdl_meet(awdl, centauri_wifi_station_channel(awdl->wifi),
			   now)) {
		/* What the firmware refused is not wanted any more. */
		awdl->meet_rc = 0;
		return false;
	}
	cen_awdl_meet_sent(awdl, cen_awdl_push_chanseq_locked(awdl), &old,
			   &old_meet, now);
	if (awdl->meet_rc)
		return true;
	/* Our own frames say where we are. */
	cen_awdl_push_extra_tlvs_locked(awdl);
	return false;
}

/*
 * The firmware keeps a peer's receive state for as long as the peer stays in
 * its cache. After a pause in a peer's unicast traffic, the frames it sent
 * next were acknowledged but counted as duplicates and not delivered, up to
 * a dozen SYNs in a row from a Mac. macOS deletes an idle peer from its cache
 * and adds it again for the next flow; here the peer leaves the cache after
 * CEN_AWDL_PEER_IDLE and comes back at once, with its own sequence and a fresh
 * entry. Its TX ring closes with it and opens again on the next unicast TX.
 */
static void cen_awdl_reset_peer_locked(struct centauri_awdl *awdl,
				       const u8 *mac)
{
	struct cen_awdl_tx_ring *ring;

	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	ring = cen_awdl_find_peer_ring(awdl, mac);
	if (ring && !cen_awdl_ring_idle(ring))
		return;
	awdl->idle_del_rc = cen_awdl_del_peer_locked(awdl, mac);
	/* also when the firmware had dropped the peer by itself */
	awdl->idle_add_rc = cen_awdl_add_peer_locked(awdl, mac, false, false);
	awdl->idle_resets++;
	if (awdl->following && ether_addr_equal(mac, awdl->sync_addr))
		awdl->idle_parent_resets++;
	dev_dbg(centauri_wifi_dev(awdl->wifi),
		"AWDL idle peer %pM given to the firmware afresh: del %d, add %d\n",
		mac, awdl->idle_del_rc, awdl->idle_add_rc);
}

static void cen_awdl_idle_work(struct work_struct *work)
{
	struct centauri_awdl *awdl = container_of(to_delayed_work(work),
						  struct centauri_awdl,
						  idle_work);
	u8 due[CEN_AWDL_DATA_PEERS][ETH_ALEN];
	unsigned long flags, now;
	bool busy;
	u8 n, i;

	spin_lock_irqsave(&awdl->peer_lock, flags);
	if (!READ_ONCE(awdl->active)) {
		spin_unlock_irqrestore(&awdl->peer_lock, flags);
		return;
	}
	now = jiffies;
	n = cen_awdl_idle_data_peers(awdl->data_peers, now, due, &busy);
	cen_awdl_weigh_data_peers(awdl->data_peers, now);
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	if (awdl->active && !centauri_wifi_is_stopping(awdl->wifi) &&
	    !centauri_wifi_is_paused(awdl->wifi)) {
		busy |= cen_awdl_meet_locked(awdl);
		for (i = 0; i < n; i++)
			cen_awdl_reset_peer_locked(awdl, due[i]);
	}
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	if (busy) {
		spin_lock_irqsave(&awdl->peer_lock, flags);
		if (READ_ONCE(awdl->active))
			queue_delayed_work(system_percpu_wq, &awdl->idle_work,
					   CEN_AWDL_IDLE_POLL);
		spin_unlock_irqrestore(&awdl->peer_lock, flags);
	}
}

static void cen_awdl_peer_work(struct work_struct *work)
{
	struct centauri_awdl *awdl = container_of(work, struct centauri_awdl,
						  peer_work);
	struct cen_awdl_pending_peer peers[CEN_AWDL_PENDING_PEERS_MAX];
	struct cen_awdl_parent parent;
	bool do_election = false;
	unsigned long flags;
	u8 count, i;

	spin_lock_irqsave(&awdl->peer_lock, flags);
	count = awdl->pending_peer_count;
	if (count) {
		memcpy(peers, awdl->pending_peers, count * sizeof(peers[0]));
		awdl->pending_peer_count = 0;
	}
	if (awdl->pending_election) {
		do_election = true;
		parent = awdl->pending_parent;
		awdl->pending_election = false;
	}
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
	if (!count && !do_election)
		return;

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	if (!awdl->active || centauri_wifi_is_stopping(awdl->wifi) ||
	    centauri_wifi_is_paused(awdl->wifi))
		goto out;
	/* Register peers first, the parent among them when it was queued. */
	for (i = 0; i < count; i++) {
		bool known;

		if (cen_awdl_find_peer_ring(awdl, peers[i].mac))
			continue;
		known = cen_awdl_peer_known_locked(awdl, peers[i].mac);
		if (known && !peers[i].want_ring) {
			awdl->peer_holds++;
			continue;
		}
		if (!cen_awdl_add_peer_locked(awdl, peers[i].mac, known,
					      peers[i].want_ring) &&
		    !known)
			awdl->auto_peers++;
	}
	if (do_election) {
		bool again = READ_ONCE(awdl->following) &&
			     ether_addr_equal(parent.addr, awdl->sync_addr) &&
			     cen_awdl_parent_moved(awdl, parent.top_master,
						   parent.top_metric,
						   parent.distance);

		/* The parent itself was checked against us on reception. */
		if ((again ||
		     cen_awdl_peer_wins_election(le32_to_cpu(awdl->election.top_master_metric),
						 awdl->election.top_master,
						 parent.top_metric,
						 parent.top_master)) &&
		    !cen_awdl_follow_parent_locked(awdl, &parent) && again)
			awdl->parent_moves++;
	}
out:
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
}

static int cen_awdl_net_open(struct net_device *netdev)
{
	struct centauri_awdl *awdl = *(struct centauri_awdl **)netdev_priv(netdev);
	int ret;

	/* A frame can arrive as soon as AWDL is started. */
	napi_enable(&awdl->rx_napi);
	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	ret = cen_awdl_start_locked(awdl);
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	if (ret) {
		napi_disable(&awdl->rx_napi);
		skb_queue_purge(&awdl->rx_queue);
		return ret;
	}
	netif_carrier_on(netdev);
	netif_start_queue(netdev);
	return 0;
}

static int cen_awdl_net_stop(struct net_device *netdev)
{
	struct centauri_awdl *awdl = *(struct centauri_awdl **)netdev_priv(netdev);

	netif_tx_disable(netdev);
	netif_carrier_off(netdev);
	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	cen_awdl_stop_locked(awdl);
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	/* Stopped: centauri_awdl_rx_frame() queues nothing more. */
	napi_disable(&awdl->rx_napi);
	skb_queue_purge(&awdl->rx_queue);
	cancel_work_sync(&awdl->peer_work);
	cancel_delayed_work_sync(&awdl->follow_work);
	cancel_delayed_work_sync(&awdl->refresh_work);
	cancel_delayed_work_sync(&awdl->idle_work);
	return 0;
}

static netdev_tx_t cen_awdl_net_xmit(struct sk_buff *skb,
				     struct net_device *netdev)
{
	struct centauri_awdl *awdl = *(struct centauri_awdl **)netdev_priv(netdev);
	unsigned int overhead = READ_ONCE(awdl->general_cfg.fw_llc_encap) ?
				0U : CEN_AWDL_DATA_HDR_LEN;

	if (centauri_wifi_is_paused(awdl->wifi)) {
		netif_stop_queue(netdev);
		return NETDEV_TX_BUSY;
	}
	if (centauri_wifi_is_stopping(awdl->wifi) || !READ_ONCE(awdl->active) ||
	    skb->len < ETH_HLEN ||
	    skb->len > CEN_AWDL_TX_BUF_SIZE - overhead) {
		netdev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (skb_queue_len(&awdl->tx_queue) >= CEN_AWDL_TX_QUEUE_LIMIT) {
		netif_stop_queue(netdev);
		return NETDEV_TX_BUSY;
	}
	sk_pacing_shift_update(skb->sk, CEN_AWDL_TX_PACING_SHIFT);
	skb_queue_tail(&awdl->tx_queue, skb);
	if (skb_queue_len(&awdl->tx_queue) >= CEN_AWDL_TX_QUEUE_LIMIT)
		netif_stop_queue(netdev);
	centauri_wifi_schedule_poll(awdl->wifi);
	return NETDEV_TX_OK;
}

static int cen_awdl_net_set_mac(struct net_device *netdev, void *data)
{
	struct centauri_awdl *awdl = *(struct centauri_awdl **)netdev_priv(netdev);
	struct sockaddr *addr = data;
	int ret;

	ret = eth_prepare_mac_addr_change(netdev, data);
	if (ret)
		return ret;
	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	if (awdl->active) {
		ret = -EBUSY;
		goto out;
	}
	eth_commit_mac_addr_change(netdev, data);
	dev_dbg(centauri_wifi_dev(awdl->wifi),
		"AWDL MAC updated to %pM\n", addr->sa_data);
out:
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return ret;
}

static void cen_awdl_get_drvinfo(struct net_device *netdev,
				 struct ethtool_drvinfo *info)
{
	strscpy(info->driver, "apple_centauri", sizeof(info->driver));
	strscpy(info->bus_info, dev_name(netdev->dev.parent),
		sizeof(info->bus_info));
}

static const struct ethtool_ops cen_awdl_ethtool_ops = {
	.get_drvinfo = cen_awdl_get_drvinfo,
};

static const struct net_device_ops cen_awdl_net_ops = {
	.ndo_open = cen_awdl_net_open,
	.ndo_stop = cen_awdl_net_stop,
	.ndo_start_xmit = cen_awdl_net_xmit,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_set_mac_address = cen_awdl_net_set_mac,
};

bool centauri_awdl_is_active(const struct centauri_awdl *awdl)
{
	return awdl && READ_ONCE(awdl->active);
}

bool centauri_awdl_data_busy(struct centauri_awdl *awdl)
{
	unsigned long flags, now;
	unsigned int i;
	bool busy = false;

	if (!awdl || !READ_ONCE(awdl->active))
		return false;
	now = jiffies;
	for (i = 0; i < CEN_AWDL_TOTAL_TX_RINGS; i++) {
		const struct cen_awdl_tx_ring *r = &awdl->rings[i];

		if (READ_ONCE(r->inflight) &&
		    time_before(now, READ_ONCE(r->completed_at) + CEN_AWDL_PEER_IDLE))
			return true;
	}
	spin_lock_irqsave(&awdl->peer_lock, flags);
	for (i = 0; i < CEN_AWDL_DATA_PEERS; i++) {
		const struct cen_awdl_data_peer *p = &awdl->data_peers[i];

		if (p->active && time_before(now, p->last + CEN_AWDL_PEER_IDLE)) {
			busy = true;
			break;
		}
	}
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
	return busy;
}

static int cen_awdl_rx_poll(struct napi_struct *napi, int budget)
{
	struct centauri_awdl *awdl =
		container_of(napi, struct centauri_awdl, rx_napi);
	struct sk_buff *skb;
	int done = 0;

	while (done < budget && (skb = skb_dequeue(&awdl->rx_queue))) {
		napi_gro_receive(napi, skb);
		done++;
	}
	/* The producer's flush uses napi_schedule(), which records MISSED
	 * if it races this completion. Do not access the queue after
	 * napi_complete_done() releases ownership.
	 */
	if (done < budget)
		napi_complete_done(napi, done);
	return done;
}

/*
 * Hand the frames taken from the receive rings to the stack, called once per
 * pass over them so that GRO sees a burst at once: TCP then acknowledges the
 * burst and not every second frame of it, which leaves the air to the peer.
 */
void centauri_awdl_rx_flush(struct centauri_awdl *awdl)
{
	if (!awdl || skb_queue_empty(&awdl->rx_queue))
		return;
	local_bh_disable();
	napi_schedule(&awdl->rx_napi);
	local_bh_enable();
}

void centauri_awdl_rx_frame(struct centauri_awdl *awdl, const u8 *frame,
			    unsigned int length)
{
	struct sk_buff *skb;
	size_t eth_len;
	bool was_encap = false;

	if (!awdl || !READ_ONCE(awdl->active) || !netif_running(awdl->netdev)) {
		if (awdl)
			awdl->rx_dropped++;
		return;
	}
	if (!frame || length < ETH_HLEN || length > CEN_AWDL_TX_BUF_SIZE ||
	    skb_queue_len_lockless(&awdl->rx_queue) >= CEN_AWDL_RX_QUEUE_LIMIT) {
		awdl->rx_dropped++;
		awdl->netdev->stats.rx_dropped++;
		return;
	}
	skb = netdev_alloc_skb_ip_align(awdl->netdev, length);
	if (!skb) {
		awdl->rx_dropped++;
		awdl->netdev->stats.rx_dropped++;
		return;
	}
	eth_len = cen_awdl_decap_frame(skb_put(skb, 0), length, frame, length,
				       &was_encap);
	if (!eth_len) {
		dev_kfree_skb_any(skb);
		awdl->rx_dropped++;
		awdl->netdev->stats.rx_dropped++;
		return;
	}
	skb_put(skb, eth_len);
	cen_awdl_queue_peer(awdl, frame + ETH_ALEN, false);
	if (!is_multicast_ether_addr(frame))
		cen_awdl_data_seen(awdl, frame + ETH_ALEN);
	skb->protocol = eth_type_trans(skb, awdl->netdev);
	skb->ip_summed = CHECKSUM_NONE;
	awdl->rx_frames++;
	if (was_encap)
		awdl->rx_decap++;
	awdl->netdev->stats.rx_packets++;
	awdl->netdev->stats.rx_bytes += eth_len;
	skb_queue_tail(&awdl->rx_queue, skb);
}

void centauri_awdl_rx_mgmt(struct centauri_awdl *awdl, const u8 *payload,
			   size_t size)
{
	struct cen_awdl_rx_peer_info info;
	struct cen_awdl_rtap_info rt;
	struct cen_awdl_parent parent;
	size_t hdr = CEN_AWDL_RX_HDR_LEN;
	unsigned long flags;
	bool moved = false;
	int ret;

	if (!awdl || !READ_ONCE(awdl->active) || !payload)
		return;
	if (cen_awdl_parse_radiotap(payload, size, &rt))
		hdr = rt.len;
	if (size < hdr + 40 ||
	    !cen_awdl_parse_action_frame(payload + hdr, size - hdr, &info)) {
		/* Not where radiotap says: try the usual header length. */
		if (hdr == CEN_AWDL_RX_HDR_LEN ||
		    size < CEN_AWDL_RX_HDR_LEN + 40 ||
		    !cen_awdl_parse_action_frame(payload + CEN_AWDL_RX_HDR_LEN,
						 size - CEN_AWDL_RX_HDR_LEN,
						 &info))
			return;
		hdr = CEN_AWDL_RX_HDR_LEN;
		awdl->rtap_fallbacks++;
		/* The header did not describe this frame; trust none of it. */
		rt.has_tsft = false;
		rt.has_timestamp = false;
	}
	if (!is_valid_ether_addr(info.mac) ||
	    ether_addr_equal(info.mac, awdl->netdev->dev_addr))
		return;

	awdl->rtap_len = rt.len;
	awdl->rtap_present = rt.present;
	if (rt.has_tsft || rt.has_timestamp)
		awdl->rx_timed++;
	awdl->rx_action_frames++;
	if (info.subtype == 0)
		awdl->rx_psf++;
	else if (info.subtype == 3)
		awdl->rx_mif++;
	ether_addr_copy(awdl->last_rx_peer_mac, info.mac);
	if (info.has_election) {
		awdl->last_rx_peer_metric = info.top_master_metric;
		if (ether_addr_equal(info.top_master, awdl->netdev->dev_addr))
			awdl->rx_root_us++;
	}
	if (info.master_channel)
		awdl->last_rx_peer_chan = info.master_channel;
	if (READ_ONCE(awdl->following) &&
	    ether_addr_equal(info.mac, awdl->sync_addr)) {
		/*
		 * A parent that has another master, metric or distance by now
		 * is followed afresh below. If it cannot be, it counts as gone
		 * and the parent timeout makes us top master again.
		 */
		moved = cen_awdl_parent_frame_moved(awdl, &info);
		if (!moved)
			WRITE_ONCE(awdl->parent_seen, jiffies);
	}

	cen_awdl_note_peer(awdl, &info);
	/* Every peer heard in a sync or master indication frame is registered. */
	cen_awdl_queue_peer(awdl, info.mac, false);

	/* Follow a better master, as the traced host does within ~50 ms. */
	if (time_before(jiffies, READ_ONCE(awdl->follow_retry_at)))
		return;
	/* Not more than once a second, should its metric change all the time. */
	if (moved && time_before(jiffies, awdl->parent_moved_at + HZ))
		moved = false;
	ret = cen_awdl_parent_from_frame(awdl, &info, &rt, moved, &parent);
	if (ret == -EINVAL)
		awdl->adopt_bad_sync++;
	else if (ret == -ENODATA)
		awdl->adopt_no_time++;
	if (ret)
		return;
	spin_lock_irqsave(&awdl->peer_lock, flags);
	if (READ_ONCE(awdl->active) &&
	    (!awdl->pending_election ||
	     cen_awdl_peer_wins_election(awdl->pending_parent.top_metric,
					 awdl->pending_parent.top_master,
					 parent.top_metric, parent.top_master))) {
		awdl->pending_parent = parent;
		awdl->pending_election = true;
		if (moved)
			awdl->parent_moved_at = jiffies;
		schedule_work(&awdl->peer_work);
	}
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
}

bool centauri_awdl_tx_complete(struct centauri_awdl *awdl, u16 ring_id,
			       u16 cookie, u16 wire_count, u8 flags, u8 status)
{
	struct cen_awdl_tx_ring *ring;
	unsigned int idx, first, i;
	u16 count;

	if (!awdl || ring_id < CEN_AWDL_MCBC_TR_ID ||
	    ring_id >= CEN_AWDL_MCBC_TR_ID + CEN_AWDL_TOTAL_TX_RINGS)
		return false;
	idx = ring_id - CEN_AWDL_MCBC_TR_ID;
	ring = &awdl->rings[idx];
	if (!ring->opened)
		return true;

	if (!centauri_wifi_tx_completion_span(cookie, wire_count, flags,
					      CEN_AWDL_TX_SLOTS, &first,
					      &count)) {
		ring->bad++;
		return true;
	}
	for (i = 0; i < count; i++) {
		unsigned int slot = (first + i) % CEN_AWDL_TX_SLOTS;

		if (!ring->tx_busy[slot])
			continue;
		ring->tx_busy[slot] = false;
		if (ring->inflight)
			WRITE_ONCE(ring->inflight, ring->inflight - 1);
		WRITE_ONCE(ring->completed_at, jiffies);
		ring->completed++;
		if (status == 0 || status == 0x83) {
			awdl->netdev->stats.tx_packets++;
			awdl->netdev->stats.tx_bytes += ring->tx_length[slot];
		} else {
			ring->failed++;
			awdl->netdev->stats.tx_errors++;
		}
	}
	return true;
}

void centauri_awdl_drain_tx(struct centauri_awdl *awdl)
{
	struct cen_alpha_resources *a;
	bool posted_any = false;
	unsigned int budget = 128;
	unsigned int full_mask = 0;

	if (!awdl || !awdl->active || !netif_running(awdl->netdev))
		return;
	a = centauri_wifi_alpha(awdl->wifi);

	while (budget--) {
		struct sk_buff *skb = NULL, *cand, *tmp;
		struct cen_awdl_tx_ring *ring = NULL;
		u8 dst[ETH_ALEN] = { 0 };
		bool unicast = false;
		bool need_peer = false;
		unsigned long qflags;
		u16 post = 0, next = 0;
		u32 buffer;
		u8 *descriptor;
		size_t wire_len;
		u64 metadata = (6ULL << 27) | (CEN_AWDL_TX_PROTO_CLASS << 15);

		/*
		 * Pick the first queued frame whose target ring has room,
		 * preserving strict per-ring FIFO order while avoiding
		 * head-of-line blocking across concurrent peers and MCBC.
		 */
		spin_lock_irqsave(&awdl->tx_queue.lock, qflags);
		skb_queue_walk_safe(&awdl->tx_queue, cand, tmp) {
			struct cen_awdl_tx_ring *r = &awdl->rings[0];
			u8 cdst[ETH_ALEN];
			bool is_uc = false;
			bool miss_ring = false;
			unsigned int ridx;
			u16 rpost, rnext;

			if (!skb_copy_bits(cand, 0, cdst, ETH_ALEN) &&
			    !is_multicast_ether_addr(cdst)) {
				struct cen_awdl_tx_ring *peer =
					cen_awdl_find_peer_ring(awdl, cdst);

				is_uc = true;
				if (peer)
					r = peer;
				else
					miss_ring = true;
			}
			ridx = (unsigned int)(r - awdl->rings);
			if (full_mask & BIT(ridx))
				continue;
			if (!r->opened) {
				full_mask |= BIT(ridx);
				continue;
			}
			if (r->inflight >= CEN_AWDL_TX_STALLED_MAX ||
			    (r->inflight >= CEN_AWDL_TX_INFLIGHT_MAX &&
			     time_before(jiffies, r->completed_at + HZ / 2))) {
				full_mask |= BIT(ridx);
				continue;
			}
			rpost = centauri_wifi_index_read(awdl->wifi, 3, r->tr_id);
			if (rpost >= CEN_AWDL_TX_SLOTS) {
				r->bad++;
				full_mask |= BIT(ridx);
				continue;
			}
			rnext = (rpost + 1) % CEN_AWDL_TX_SLOTS;
			if (r->tx_busy[rpost] ||
			    rnext == centauri_wifi_index_read(awdl->wifi, 1, r->tr_id)) {
				full_mask |= BIT(ridx);
				continue;
			}
			__skb_unlink(cand, &awdl->tx_queue);
			skb = cand;
			ring = r;
			post = rpost;
			next = rnext;
			unicast = is_uc;
			need_peer = miss_ring;
			if (is_uc)
				ether_addr_copy(dst, cdst);
			break;
		}
		spin_unlock_irqrestore(&awdl->tx_queue.lock, qflags);

		if (!skb)
			break;
		if (unicast) {
			cen_awdl_data_seen(awdl, dst);
			if (need_peer)
				cen_awdl_queue_peer(awdl, dst, true);
		}

		buffer = ring->buf_offset + post * CEN_AWDL_TX_BUF_SIZE;
		if (!awdl->general_cfg.fw_llc_encap) {
			if (skb->len > sizeof(awdl->tx_stage) ||
			    skb_copy_bits(skb, 0, awdl->tx_stage, skb->len)) {
				awdl->netdev->stats.tx_dropped++;
				dev_kfree_skb_any(skb);
				continue;
			}
			wire_len = cen_awdl_encap_frame(a->window + buffer,
							CEN_AWDL_TX_BUF_SIZE,
							awdl->tx_stage,
							skb->len,
							awdl->tx_seq);
			if (!wire_len) {
				awdl->netdev->stats.tx_dropped++;
				dev_kfree_skb_any(skb);
				continue;
			}
			awdl->tx_seq = (awdl->tx_seq + 1) & 0x0fffU;
			awdl->tx_encap++;
		} else {
			if (skb->len > CEN_AWDL_TX_BUF_SIZE ||
			    skb_copy_bits(skb, 0, a->window + buffer, skb->len)) {
				awdl->netdev->stats.tx_dropped++;
				dev_kfree_skb_any(skb);
				continue;
			}
			wire_len = skb->len;
		}
		descriptor = a->window + ring->ring_offset + post * 32;
		memset(descriptor, 0, 32);
		put_unaligned_le32(3 | ((u32)wire_len << 8), descriptor);
		put_unaligned_le64(a->window_dma + buffer, descriptor + 4);
		put_unaligned_le16(post + 1, descriptor + 12);
		put_unaligned_le64(metadata, descriptor + 16);
		put_unaligned_le64(2000000, descriptor + 24);

		if (!ring->inflight)
			WRITE_ONCE(ring->completed_at, jiffies);
		ring->tx_length[post] = wire_len;
		ring->tx_busy[post] = true;
		WRITE_ONCE(ring->inflight, ring->inflight + 1);
		ring->submitted++;
		ring->last_used = jiffies;
		if (ring == &awdl->rings[0])
			awdl->tx_mcbc++;
		else
			awdl->tx_unicast++;

		dma_wmb();
		centauri_wifi_index_write(awdl->wifi, 3, ring->tr_id, next);
		dev_consume_skb_any(skb);
		posted_any = true;
	}

	if (posted_any) {
		dma_wmb();
		writel(1, a->bar + 0x1030);
	}
	if (awdl->active && !centauri_wifi_is_stopping(awdl->wifi) &&
	    !centauri_wifi_is_paused(awdl->wifi) &&
	    netif_running(awdl->netdev) &&
	    skb_queue_len(&awdl->tx_queue) < CEN_AWDL_TX_QUEUE_LIMIT)
		netif_wake_queue(awdl->netdev);
}

void centauri_awdl_handle_event(struct centauri_awdl *awdl, u32 event_id,
				u16 status, const u8 *packet, u16 size)
{
	u32 code = event_id & 0xffffffU;

	if (!awdl)
		return;
	awdl->events_seen++;
	awdl->last_event_id = code;
	awdl->last_event_status = status;

	switch (code) {
	case CEN_AWDL_EV_SYNC_STATE:
		awdl->sync_events++;
		if (packet && size > 28)
			awdl->sync_state = packet[28];
		break;
	case CEN_AWDL_EV_ELECTION_STATE:
		awdl->election_events++;
		break;
	case CEN_AWDL_EV_PEER_OP_DONE:
	case CEN_AWDL_EV_PEER_STATE:
		awdl->peer_events++;
		/*
		 * PEER_OP_DONE completes our own add or delete: queueing its
		 * peer again would undo a ring handover.
		 */
		if (packet && size >= 30) {
			ether_addr_copy(awdl->last_peer_mac, packet + 24);
			if (code == CEN_AWDL_EV_PEER_STATE && size >= 35) {
				awdl->last_peer_state = packet[34];
				if (packet[34])
					cen_awdl_queue_peer(awdl, packet + 24,
							    false);
			}
		}
		break;
	default:
		break;
	}
	dev_dbg(centauri_wifi_dev(awdl->wifi),
		"AWDL event=%#x status=%u size=%u\n", code, status, size);
}

static int cen_awdl_status_show(struct seq_file *s, void *unused)
{
	struct centauri_awdl *awdl = s->private;
	unsigned int i;

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	seq_printf(s, "interface=%s active=%u defaults_loaded=%u mac=%pM bssid=%pM\n",
		   awdl->netdev->name, awdl->active, awdl->defaults_loaded,
		   awdl->netdev->dev_addr, awdl->mif_sync.bssid);
	seq_printf(s, "sync_addr=%pM distance=%u top_master=%pM top_metric=%u self_metric=%u\n",
		   awdl->sync_addr,
		   awdl->election.distance_from_top, awdl->election.top_master,
		   le32_to_cpu(awdl->election.top_master_metric),
		   le32_to_cpu(awdl->election.self_metric));
	seq_printf(s, "following=%u adoptions=%u reverts=%u follow_fails=%u follow_rc=%d bad_sync=%u no_time=%u rx_root_us=%u rx_timed=%u rtap_len=%u rtap_present=%08x rtap_fallbacks=%u\n",
		   awdl->following,
		   awdl->adoptions, awdl->reverts, awdl->follow_fails,
		   awdl->follow_rc, awdl->adopt_bad_sync,
		   awdl->adopt_no_time, awdl->rx_root_us, awdl->rx_timed,
		   awdl->rtap_len, awdl->rtap_present, awdl->rtap_fallbacks);
	seq_printf(s, "refreshes=%u refresh_rc=%d resumes=%u resume_rc=%d station_follows=%u scan_pauses=%u scan_restart_rc=%d starts=%u parent_moves=%u meets=%u meet_rc=%d meet=%pM\n",
		   awdl->refreshes, awdl->refresh_rc, awdl->resumes,
		   awdl->resume_rc, awdl->station_follows,
		   awdl->scan_pauses, awdl->scan_restart_rc,
		   awdl->starts, awdl->parent_moves,
		   awdl->meets, awdl->meet_rc, awdl->meet.mac);
	seq_printf(s, "peer_seq_adds=%u peer_seq_differs=%u\n",
		   awdl->peer_seq_adds, awdl->peer_seq_differs);
	seq_printf(s, "peer_ht_adds=%u peer_vht_adds=%u peer_plain_adds=%u\n",
		   awdl->peer_ht_adds, awdl->peer_vht_adds,
		   awdl->peer_plain_adds);
	seq_printf(s, "idle_resets=%u idle_parent_resets=%u idle_del_rc=%d idle_add_rc=%d\n",
		   awdl->idle_resets, awdl->idle_parent_resets,
		   awdl->idle_del_rc, awdl->idle_add_rc);
	seq_printf(s, "master_channel=%u sync_state=%u max_peers=%u fw_llc_encap=%u extra_tlvs=%u arpa=%s mif_tlvs=%u svc_tlvs=%u vht_ie=%u tlv_pushes=%u\n",
		   awdl->master_channel, awdl->sync_state, awdl->max_peers,
		   awdl->general_cfg.fw_llc_encap, awdl->extra_tlvs_len,
		   awdl->arpa, awdl->mif_tlvs_len,
		   awdl->svc_tlvs_len, awdl->vht_ie_len, awdl->tlvs_pushes);
	seq_printf(s, "rx_frames=%u rx_decap=%u rx_dropped=%u rx_action=%u rx_psf=%u rx_mif=%u tx_mcbc=%u tx_unicast=%u tx_encap=%u tx_queued=%u auto_peers=%u ring_reuses=%u peer_holds=%u\n",
		   awdl->rx_frames, awdl->rx_decap, awdl->rx_dropped,
		   awdl->rx_action_frames, awdl->rx_psf, awdl->rx_mif,
		   awdl->tx_mcbc, awdl->tx_unicast, awdl->tx_encap,
		   skb_queue_len(&awdl->tx_queue), awdl->auto_peers,
		   awdl->peer_ring_reuses, awdl->peer_holds);
	seq_printf(s, "events=%u sync=%u election=%u peer=%u last_event=%#x last_status=%u last_peer=%pM last_peer_state=%u rx_peer=%pM rx_metric=%u rx_chan=%u\n",
		   awdl->events_seen, awdl->sync_events, awdl->election_events,
		   awdl->peer_events, awdl->last_event_id,
		   awdl->last_event_status, awdl->last_peer_mac,
		   awdl->last_peer_state, awdl->last_rx_peer_mac,
		   awdl->last_rx_peer_metric, awdl->last_rx_peer_chan);
	for (i = 0; i < CEN_AWDL_TOTAL_TX_RINGS; i++) {
		const struct cen_awdl_tx_ring *r = &awdl->rings[i];

		if (!r->opened)
			continue;
		seq_printf(s, "ring=%u role=%s peer=%pM sub=%u comp=%u fail=%u bad=%u\n",
			   r->tr_id, i == 0 ? "mcbc" : "peer", r->peer_mac,
			   r->submitted, r->completed, r->failed, r->bad);
	}
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(cen_awdl_status);

static int cen_awdl_peers_show(struct seq_file *s, void *unused)
{
	struct centauri_awdl *awdl = s->private;
	unsigned int i;

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	for (i = 1; i < CEN_AWDL_TOTAL_TX_RINGS; i++) {
		const struct cen_awdl_tx_ring *r = &awdl->rings[i];

		if (r->opened && r->in_use)
			seq_printf(s, "%pM ring=%u sub=%u comp=%u\n",
				   r->peer_mac, r->tr_id, r->submitted,
				   r->completed);
	}
	/* What each peer advertises, against ours ("seq" rows: not peers with a ring). */
	for (i = 0; i < CEN_AWDL_PEER_SEQS; i++) {
		struct cen_awdl_peer_seq p;
		unsigned long flags;
		unsigned int j;

		spin_lock_irqsave(&awdl->peer_lock, flags);
		p = awdl->peer_seqs[i];
		spin_unlock_irqrestore(&awdl->peer_lock, flags);
		if (is_zero_ether_addr(p.mac) || !p.has_seq)
			continue;
		seq_printf(s, "seq %pM age_ms=%u %s", p.mac,
			   jiffies_to_msecs(jiffies - p.seen),
			   cen_awdl_seq_channels_differ(&p.seq, &awdl->chanseq) ?
			   "differs" : "same");
		for (j = 0; j < CEN_AWDL_CHANSEQ_SLOTS; j++) {
			u16 e = le16_to_cpu(p.seq.channels[j]);

			seq_printf(s, "%c%u/%u", j ? ',' : ' ', e & 0xff, e >> 8);
		}
		seq_putc(s, '\n');
	}
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return 0;
}

static ssize_t cen_awdl_peers_write(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *pos)
{
	struct centauri_awdl *awdl = file_inode(file)->i_private;
	char buf[64];
	u8 mac[ETH_ALEN];
	bool add;
	int ret;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (!strncmp(buf, "add ", 4))
		add = true;
	else if (!strncmp(buf, "del ", 4))
		add = false;
	else
		return -EINVAL;

	if (!mac_pton(buf + 4, mac))
		return -EINVAL;

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	if (add) {
		/* Remember only an address the add below does not refuse. */
		bool known = awdl->active && is_valid_ether_addr(mac) &&
			     cen_awdl_peer_known_locked(awdl, mac);

		ret = cen_awdl_add_peer_locked(awdl, mac, known, true);
	} else {
		ret = cen_awdl_del_peer_locked(awdl, mac);
	}
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return ret ?: count;
}

static int cen_awdl_peers_open(struct inode *inode, struct file *file)
{
	return single_open(file, cen_awdl_peers_show, inode->i_private);
}

static const struct file_operations cen_awdl_peers_fops = {
	.owner = THIS_MODULE,
	.open = cen_awdl_peers_open,
	.read = seq_read,
	.write = cen_awdl_peers_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static int cen_awdl_chanseq_show(struct seq_file *s, void *unused)
{
	struct centauri_awdl *awdl = s->private;
	unsigned int i;

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++) {
		u16 entry = le16_to_cpu(awdl->chanseq.channels[i]);

		seq_printf(s, "%s%u", i ? "," : "", entry & 0xff);
	}
	seq_puts(s, "\nopclass ");
	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++)
		seq_printf(s, "%s%u", i ? "," : "",
			   le16_to_cpu(awdl->chanseq.channels[i]) >> 8);
	seq_putc(s, '\n');
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return 0;
}

static ssize_t cen_awdl_chanseq_write(struct file *file,
				      const char __user *ubuf,
				      size_t count, loff_t *pos)
{
	struct centauri_awdl *awdl = file_inode(file)->i_private;
	char buf[64];
	unsigned int ch0 = 6, ch1 = 0, ch2 = 0;
	u8 tlv_buf[sizeof(struct cen_awdl_tlv_hdr) * 2 +
		   sizeof(struct cen_awdl_chanseq) + CEN_AWDL_SYNC_PARAMS_MAX];
	size_t tlv_len = 0;
	int parsed, ret = 0;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	/* "station": back to the sequence that follows the station */
	if (sysfs_streq(buf, "station")) {
		parsed = 0;
	} else {
		parsed = sscanf(buf, "%u,%u,%u", &ch0, &ch1, &ch2);
		if (parsed < 1 || ch0 > 196 || ch1 > 196 || ch2 > 196)
			return -EINVAL;
	}
	if (parsed == 1) {
		ch1 = 0;
		ch2 = 0;
	} else if (parsed == 2) {
		ch2 = ch1;
	}

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	if (parsed) {
		cen_awdl_build_default_chanseq(&awdl->chanseq, ch0, ch1, ch2);
		awdl->chanseq_written = true;
		awdl->master_channel = ch0 ?: 6;
		cen_awdl_forget_meeting(awdl);
	} else {
		awdl->chanseq_written = false;
		cen_awdl_follow_station_chanseq(awdl,
						centauri_wifi_station_channel(awdl->wifi));
	}
	if (awdl->sync_params_len >= 4)
		awdl->sync_params[3] = awdl->master_channel;
	if (awdl->active) {
		tlv_len = cen_awdl_append_tlv(tlv_buf, sizeof(tlv_buf), tlv_len,
					      CEN_AWDL_TLV_CHANSEQ,
					      &awdl->chanseq,
					      CEN_AWDL_CS_TX_LEN);
		if (awdl->sync_params_len)
			tlv_len = cen_awdl_append_tlv(tlv_buf, sizeof(tlv_buf),
						      tlv_len,
						      CEN_AWDL_TLV_SYNC_PARAMS,
						      awdl->sync_out,
						      cen_awdl_sync_build(awdl, awdl->sync_out));
		ret = cen_awdl_cmd(awdl,
				   CEN_AWDL_CMD_SET_PARAMS,
				   tlv_buf, tlv_len, NULL, NULL);
		if (!ret)
			cen_awdl_push_extra_tlvs_locked(awdl);
	}
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return ret ?: count;
}

static int cen_awdl_chanseq_open(struct inode *inode, struct file *file)
{
	return single_open(file, cen_awdl_chanseq_show, inode->i_private);
}

static const struct file_operations cen_awdl_chanseq_fops = {
	.owner = THIS_MODULE,
	.open = cen_awdl_chanseq_open,
	.read = seq_read,
	.write = cen_awdl_chanseq_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static int cen_awdl_arpa_show(struct seq_file *s, void *unused)
{
	struct centauri_awdl *awdl = s->private;

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	seq_printf(s, "%s\n", awdl->arpa);
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return 0;
}

static ssize_t cen_awdl_arpa_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *pos)
{
	struct centauri_awdl *awdl = file_inode(file)->i_private;
	char buf[CEN_AWDL_ARPA_MAX + 16];
	size_t len, i;
	int ret = 0;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	len = strlen(buf);
	while (len && isspace((unsigned char)buf[len - 1]))
		buf[--len] = '\0';
	if (len > 7 && !strcmp(buf + len - 7, ".local.")) {
		len -= 7;
		buf[len] = '\0';
	} else if (len > 6 && !strcmp(buf + len - 6, ".local")) {
		len -= 6;
		buf[len] = '\0';
	}
	if (!len || len > CEN_AWDL_ARPA_MAX)
		return -EINVAL;
	for (i = 0; i < len; i++) {
		unsigned char c = buf[i];

		if (!isalnum(c) && c != '-')
			return -EINVAL;
	}

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	strscpy(awdl->arpa, buf, sizeof(awdl->arpa));
	if (awdl->active)
		ret = cen_awdl_push_extra_tlvs_locked(awdl);
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return ret ?: count;
}

static int cen_awdl_arpa_open(struct inode *inode, struct file *file)
{
	return single_open(file, cen_awdl_arpa_show, inode->i_private);
}

/*
 * Raw over-the-air TLVs (u8 type, le16 length, value) appended to
 * master-indication frames by templates 1 and 2, e.g. service responses
 * for the services userspace advertises. An empty write clears them.
 */
static ssize_t cen_awdl_svc_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct centauri_awdl *awdl = file_inode(file)->i_private;
	u8 buf[CEN_AWDL_SVC_TLVS_MAX];
	size_t pos = 0;
	int ret = 0;

	if (count > sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	while (pos < count) {
		if (count - pos < 3)
			return -EINVAL;
		pos += 3 + get_unaligned_le16(buf + pos + 1);
	}
	if (pos != count)
		return -EINVAL;

	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	memcpy(awdl->svc_tlvs, buf, count);
	awdl->svc_tlvs_len = count;
	awdl->svc_sui++;
	if (awdl->active)
		ret = cen_awdl_push_extra_tlvs_locked(awdl);
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	return ret ?: count;
}

static const struct file_operations cen_awdl_svc_fops = {
	.owner = THIS_MODULE,
	.write = cen_awdl_svc_write,
	.llseek = noop_llseek,
};

static const struct file_operations cen_awdl_arpa_fops = {
	.owner = THIS_MODULE,
	.open = cen_awdl_arpa_open,
	.read = seq_read,
	.write = cen_awdl_arpa_write,
	.llseek = seq_lseek,
	.release = single_release,
};

int centauri_awdl_register(struct centauri_wifi *wifi,
			   struct centauri_awdl **out)
{
	struct centauri_awdl *awdl;
	struct net_device *netdev;
	struct dentry *debug;
	unsigned int i;
	int ret;

	*out = NULL;
	if (!awdl_enable)
		return 0;

	awdl = kzalloc_obj(*awdl);
	if (!awdl)
		return -ENOMEM;

	netdev = alloc_etherdev(sizeof(struct centauri_awdl *));
	if (!netdev) {
		kfree(awdl);
		return -ENOMEM;
	}

	awdl->wifi = wifi;
	awdl->netdev = netdev;
	skb_queue_head_init(&awdl->tx_queue);
	skb_queue_head_init(&awdl->rx_queue);
	netif_napi_add(netdev, &awdl->rx_napi, cen_awdl_rx_poll);
	spin_lock_init(&awdl->peer_lock);
	INIT_WORK(&awdl->peer_work, cen_awdl_peer_work);
	INIT_DELAYED_WORK(&awdl->follow_work, cen_awdl_follow_work);
	INIT_DELAYED_WORK(&awdl->refresh_work, cen_awdl_refresh_work);
	INIT_DELAYED_WORK(&awdl->idle_work, cen_awdl_idle_work);
	cen_awdl_init_defaults(awdl);

	for (i = 0; i < CEN_AWDL_TOTAL_TX_RINGS; i++) {
		awdl->rings[i].tr_id = CEN_AWDL_MCBC_TR_ID + i;
		awdl->rings[i].ring_offset = CEN_AWDL_TR_BASE +
					     i * CEN_AWDL_TR_STRIDE;
		awdl->rings[i].buf_offset = CEN_AWDL_TX_BUF_BASE +
					    i * CEN_AWDL_TX_RING_BUF_SPAN;
	}

	*(struct centauri_awdl **)netdev_priv(netdev) = awdl;
	netdev->netdev_ops = &cen_awdl_net_ops;
	netdev->ethtool_ops = &cen_awdl_ethtool_ops;
	netdev->flags |= IFF_MULTICAST;
	netdev->max_mtu = ETH_DATA_LEN;
	eth_hw_addr_random(netdev);
	SET_NETDEV_DEV(netdev, centauri_wifi_dev(wifi));
	strscpy(netdev->name, "awdl%d", IFNAMSIZ);

	mutex_lock(centauri_wifi_lock_ptr(wifi));
	ret = cen_awdl_query_defaults_locked(awdl);
	mutex_unlock(centauri_wifi_lock_ptr(wifi));
	if (ret) {
		dev_info(centauri_wifi_dev(wifi),
			 "AWDL firmware defaults unavailable (%d); skipping awdl0\n",
			 ret);
		free_netdev(netdev);
		kfree(awdl);
		return 0;
	}

	/*
	 * Userspace can bring the interface up as soon as it is registered, and
	 * the ring poll and the MSI kick find the AWDL state through *out.
	 */
	mutex_lock(centauri_wifi_lock_ptr(wifi));
	WRITE_ONCE(*out, awdl);
	mutex_unlock(centauri_wifi_lock_ptr(wifi));

	ret = register_netdev(netdev);
	if (ret) {
		mutex_lock(centauri_wifi_lock_ptr(wifi));
		WRITE_ONCE(*out, NULL);
		mutex_unlock(centauri_wifi_lock_ptr(wifi));
		/* The kick reads *out in hard IRQ context. */
		synchronize_rcu();
		free_netdev(netdev);
		kfree(awdl);
		return ret;
	}

	debug = centauri_wifi_debugfs(wifi);
	if (debug) {
		awdl->status_file = debugfs_create_file("awdl_status", 0400,
							debug, awdl,
							&cen_awdl_status_fops);
		awdl->peers_file = debugfs_create_file("awdl_peers", 0600,
						       debug, awdl,
						       &cen_awdl_peers_fops);
		awdl->chanseq_file = debugfs_create_file("awdl_chanseq", 0600,
							 debug, awdl,
							 &cen_awdl_chanseq_fops);
		awdl->arpa_file = debugfs_create_file("awdl_arpa", 0600,
						      debug, awdl,
						      &cen_awdl_arpa_fops);
		awdl->svc_file = debugfs_create_file("awdl_service_tlvs", 0200,
						     debug, awdl,
						     &cen_awdl_svc_fops);
	}

	dev_info(centauri_wifi_dev(wifi),
		 "AWDL interface %s registered (%pM)\n",
		 netdev->name, netdev->dev_addr);
	return 0;
}

void centauri_awdl_suspend(struct centauri_awdl *awdl)
{
	if (!awdl)
		return;
	if (awdl->netdev && awdl->netdev->reg_state == NETREG_REGISTERED)
		netif_tx_disable(awdl->netdev);
	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	cen_awdl_stop_locked(awdl);
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	cancel_work_sync(&awdl->peer_work);
	cancel_delayed_work_sync(&awdl->follow_work);
	cancel_delayed_work_sync(&awdl->refresh_work);
	cancel_delayed_work_sync(&awdl->idle_work);
}

/*
 * Undo centauri_awdl_suspend() for an interface that is still up: after the
 * wake, or when the suspend was refused (no resume callback follows then).
 * The stored hostname, service TLVs and a debugfs channel sequence are pushed
 * again by the start.
 */
void centauri_awdl_resume(struct centauri_awdl *awdl)
{
	struct net_device *netdev;
	int ret;

	if (!awdl || !awdl->netdev)
		return;
	netdev = awdl->netdev;
	rtnl_lock();
	if (netdev->reg_state != NETREG_REGISTERED || !netif_running(netdev)) {
		rtnl_unlock();
		return;
	}
	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	if (awdl->active) {
		mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
		rtnl_unlock();
		return;
	}
	ret = cen_awdl_start_locked(awdl);
	awdl->resumes++;
	awdl->resume_rc = ret;
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	if (ret) {
		netif_carrier_off(netdev);
		dev_warn(centauri_wifi_dev(awdl->wifi),
			 "AWDL interface %s did not restart after the sleep: %d\n",
			 netdev->name, ret);
	} else {
		netif_carrier_on(netdev);
		netif_tx_wake_all_queues(netdev);
	}
	rtnl_unlock();
}

static bool cen_awdl_yields_to_scan(struct centauri_awdl *awdl)
{
	return READ_ONCE(awdl->active) && !centauri_awdl_data_busy(awdl);
}

/*
 * Stop AWDL for a station scan. While AWDL runs, the firmware's scan misses
 * most 2.4 GHz channels, and with a sequence that fills all 16 slots it also
 * ends without a completion event. A sequence with fewer slots only brings the
 * completion event back, and the firmware refuses an empty one. The interface
 * stays up with its queue stopped; a running transfer keeps the radio. Called
 * with the Wi-Fi lock held, which the scan drops while it waits.
 */
void centauri_awdl_scan_begin(struct centauri_awdl *awdl)
{
	if (!awdl)
		return;
	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	if (!cen_awdl_yields_to_scan(awdl))
		return;
	netif_tx_disable(awdl->netdev);
	cen_awdl_stop_locked(awdl);
	awdl->scan_paused = true;
}

/*
 * The scan is over: start AWDL again, unless the interface went down or the
 * system suspended meanwhile. When the start fails, the carrier goes off as
 * after a failed resume, and the end of the next scan starts it again.
 */
void centauri_awdl_scan_end(struct centauri_awdl *awdl)
{
	int ret;

	if (!awdl)
		return;
	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	if (!awdl->scan_paused || centauri_wifi_is_stopping(awdl->wifi) ||
	    centauri_wifi_is_paused(awdl->wifi))
		return;
	ret = cen_awdl_start_locked(awdl);
	awdl->scan_pauses++;
	awdl->scan_restart_rc = ret;
	if (ret) {
		netif_carrier_off(awdl->netdev);
		dev_warn(centauri_wifi_dev(awdl->wifi),
			 "AWDL interface %s did not restart after a scan: %d\n",
			 awdl->netdev->name, ret);
		return;
	}
	netif_carrier_on(awdl->netdev);
	netif_tx_wake_all_queues(awdl->netdev);
}

/*
 * Move the channel sequence to station channel @c, 0 for none, so the radio
 * does not split its time over a third one. For a 2.4 GHz channel this has to
 * come before the join too: the firmware rejects a join on one that is not in
 * the sequence. Called with the Wi-Fi lock held.
 */
void centauri_awdl_follow_station(struct centauri_awdl *awdl, unsigned int c)
{
	struct cen_awdl_meeting old_meet;
	struct cen_awdl_chanseq old;
	u8 old_master;
	int ret;

	if (!awdl)
		return;
	lockdep_assert_held(centauri_wifi_lock_ptr(awdl->wifi));
	old = awdl->chanseq;
	old_meet = awdl->meet;
	old_master = awdl->master_channel;
	if (!awdl->active || !cen_awdl_refollow_station(awdl, c))
		return;
	ret = cen_awdl_push_chanseq_locked(awdl);
	awdl->station_follows++;
	if (c)
		dev_info(centauri_wifi_dev(awdl->wifi),
			 "AWDL channel sequence follows the station to channel %u: %d\n",
			 c, ret);
	else
		dev_info(centauri_wifi_dev(awdl->wifi),
			 "AWDL channel sequence without a station channel: %d\n",
			 ret);
	/* Not taken: the next call has to see a change and send it again. */
	if (ret) {
		awdl->chanseq = old;
		awdl->meet = old_meet;
		awdl->master_channel = old_master;
		if (awdl->sync_params_len >= 4)
			awdl->sync_params[3] = old_master;
	}
}

/*
 * The country's channel list is another one: look at once whether a slot is on
 * a channel that is closed now, or can be on one that is open now.
 */
void centauri_awdl_channels_changed(struct centauri_awdl *awdl)
{
	unsigned long flags;

	if (!awdl)
		return;
	spin_lock_irqsave(&awdl->peer_lock, flags);
	if (READ_ONCE(awdl->active))
		mod_delayed_work(system_percpu_wq, &awdl->idle_work, 0);
	spin_unlock_irqrestore(&awdl->peer_lock, flags);
}

void centauri_awdl_unregister(struct centauri_awdl *awdl)
{
	if (!awdl)
		return;
	debugfs_remove(awdl->status_file);
	debugfs_remove(awdl->peers_file);
	debugfs_remove(awdl->chanseq_file);
	debugfs_remove(awdl->arpa_file);
	debugfs_remove(awdl->svc_file);
	if (awdl->netdev && awdl->netdev->reg_state == NETREG_REGISTERED)
		unregister_netdev(awdl->netdev);
	mutex_lock(centauri_wifi_lock_ptr(awdl->wifi));
	cen_awdl_stop_locked(awdl);
	mutex_unlock(centauri_wifi_lock_ptr(awdl->wifi));
	cancel_work_sync(&awdl->peer_work);
	cancel_delayed_work_sync(&awdl->follow_work);
	cancel_delayed_work_sync(&awdl->refresh_work);
	cancel_delayed_work_sync(&awdl->idle_work);
	skb_queue_purge(&awdl->tx_queue);
	if (awdl->netdev)
		free_netdev(awdl->netdev);
	kfree(awdl);
}

#if IS_ENABLED(CONFIG_APPLE_CENTAURI_KUNIT_TEST)
#include <kunit/test.h>

static void cen_awdl_test_noop_work(struct work_struct *work)
{
}

static struct centauri_awdl *cen_awdl_test_alloc(struct kunit *test)
{
	struct centauri_awdl *awdl;

	awdl = kunit_kzalloc(test, sizeof(*awdl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, awdl);
	spin_lock_init(&awdl->peer_lock);
	INIT_WORK(&awdl->peer_work, cen_awdl_test_noop_work);
	INIT_DELAYED_WORK(&awdl->idle_work, cen_awdl_test_noop_work);
	return awdl;
}

/*
 * Data frames observed after AWDL stopped must not repopulate data_peers
 * or arm idle_work after cancel_delayed_work_sync().
 */
static void centauri_awdl_data_seen_ignores_inactive_test(struct kunit *test)
{
	static const u8 peer[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	struct centauri_awdl *awdl = cen_awdl_test_alloc(test);

	WRITE_ONCE(awdl->active, false);
	cen_awdl_data_seen(awdl, peer);

	KUNIT_EXPECT_FALSE(test, awdl->data_peers[0].active);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&awdl->idle_work));

	cancel_delayed_work_sync(&awdl->idle_work);
}

/*
 * While AWDL is active, observing a unicast peer arms idle_work and records
 * the peer in data_peers.
 */
static void centauri_awdl_data_seen_arms_when_active_test(struct kunit *test)
{
	static const u8 peer[ETH_ALEN] = { 0x02, 0x22, 0x33, 0x44, 0x55, 0x66 };
	struct centauri_awdl *awdl = cen_awdl_test_alloc(test);

	WRITE_ONCE(awdl->active, true);
	cen_awdl_data_seen(awdl, peer);

	KUNIT_EXPECT_TRUE(test, awdl->data_peers[0].active);
	KUNIT_EXPECT_TRUE(test, ether_addr_equal(awdl->data_peers[0].mac, peer));
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&awdl->idle_work));

	cancel_delayed_work_sync(&awdl->idle_work);
}

/*
 * An in-flight idle_work run that observes active == false must not re-arm
 * itself on the system workqueue while AWDL is stopped or suspended.
 */
static void centauri_awdl_idle_work_stops_when_inactive_test(struct kunit *test)
{
	static const u8 peer[ETH_ALEN] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	struct centauri_awdl *awdl = cen_awdl_test_alloc(test);

	WRITE_ONCE(awdl->active, false);
	ether_addr_copy(awdl->data_peers[0].mac, peer);
	awdl->data_peers[0].last = jiffies;
	awdl->data_peers[0].active = true;

	cen_awdl_idle_work(&awdl->idle_work.work);

	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&awdl->idle_work));

	cancel_delayed_work_sync(&awdl->idle_work);
}

/*
 * Queueing a peer while inactive must neither populate pending_peers nor
 * schedule peer_work; queueing while active records it and schedules work.
 */
static void centauri_awdl_queue_peer_respects_active_test(struct kunit *test)
{
	static const u8 peer[ETH_ALEN] = { 0x02, 0x10, 0x20, 0x30, 0x40, 0x50 };
	struct centauri_awdl *awdl = cen_awdl_test_alloc(test);

	WRITE_ONCE(awdl->active, false);
	cen_awdl_queue_peer(awdl, peer, true);
	KUNIT_EXPECT_EQ(test, awdl->pending_peer_count, 0);
	KUNIT_EXPECT_FALSE(test, cancel_work_sync(&awdl->peer_work));

	WRITE_ONCE(awdl->active, true);
	cen_awdl_queue_peer(awdl, peer, true);
	KUNIT_EXPECT_EQ(test, awdl->pending_peer_count, 1);
	KUNIT_EXPECT_TRUE(test,
			  ether_addr_equal(awdl->pending_peers[0].mac, peer));
	KUNIT_EXPECT_TRUE(test, awdl->pending_peers[0].want_ring);
	cancel_work_sync(&awdl->peer_work);
}

/* A station scan stops an idle AWDL interface, but never a running transfer. */
static void centauri_awdl_scan_spares_transfer_test(struct kunit *test)
{
	static const u8 peer[ETH_ALEN] = { 0x02, 0x33, 0x44, 0x55, 0x66, 0x77 };
	struct centauri_awdl *awdl = cen_awdl_test_alloc(test);

	WRITE_ONCE(awdl->active, false);
	KUNIT_EXPECT_FALSE(test, cen_awdl_yields_to_scan(awdl));
	WRITE_ONCE(awdl->active, true);
	KUNIT_EXPECT_TRUE(test, cen_awdl_yields_to_scan(awdl));

	cen_awdl_data_seen(awdl, peer);
	KUNIT_EXPECT_FALSE(test, cen_awdl_yields_to_scan(awdl));
	awdl->data_peers[0].last = jiffies - CEN_AWDL_PEER_IDLE - 1;
	KUNIT_EXPECT_TRUE(test, cen_awdl_yields_to_scan(awdl));

	cancel_delayed_work_sync(&awdl->idle_work);
}

/*
 * The sequence has the channel of a join, for a 2.4 GHz one as the master
 * channel, and goes back to 6 and 149 without a station. One that was written
 * to debugfs stays.
 */
static void centauri_awdl_follow_station_test(struct kunit *test)
{
	struct centauri_awdl *awdl = cen_awdl_test_alloc(test);

	KUNIT_EXPECT_TRUE(test, cen_awdl_refollow_station(awdl, 44));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[0]) & 0xff, 44);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[8]) & 0xff, 6);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[9]) & 0xff, 44);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[10]) & 0xff, 149);
	KUNIT_EXPECT_EQ(test, awdl->master_channel, 6);

	KUNIT_EXPECT_TRUE(test, cen_awdl_refollow_station(awdl, 1));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[0]) & 0xff, 1);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[4]) & 0xff, 1);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[8]) & 0xff, 6);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[9]) & 0xff, 44);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[10]) & 0xff, 149);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[11]) & 0xff, 1);
	KUNIT_EXPECT_EQ(test, awdl->master_channel, 1);
	KUNIT_EXPECT_FALSE(test, cen_awdl_refollow_station(awdl, 1));

	KUNIT_EXPECT_TRUE(test, cen_awdl_refollow_station(awdl, 0));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(awdl->chanseq.channels[0]) & 0xff, 6);
	KUNIT_EXPECT_EQ(test, awdl->master_channel, 6);

	awdl->chanseq_written = true;
	KUNIT_EXPECT_FALSE(test, cen_awdl_refollow_station(awdl, 1));
}

static unsigned int cen_awdl_test_slot(const struct centauri_awdl *awdl,
				       unsigned int slot)
{
	return le16_to_cpu(awdl->chanseq.channels[slot]) & 0xff;
}

static struct centauri_awdl *cen_awdl_test_meet_alloc(struct kunit *test,
						      const u8 *own,
						      const u8 *peer,
						      const u8 *peer_ch)
{
	struct centauri_awdl *awdl = cen_awdl_test_alloc(test);
	unsigned int i;

	awdl->netdev = kunit_kzalloc(test, sizeof(*awdl->netdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, awdl->netdev);
	awdl->netdev->dev_addr = own;
	ether_addr_copy(awdl->peer_seqs[0].mac, peer);
	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++)
		awdl->peer_seqs[0].seq.channels[i] =
			cpu_to_le16(cen_awdl_encode_channel(peer_ch[i]));
	ether_addr_copy(awdl->data_peers[0].mac, peer);
	return awdl;
}

static const u8 cen_awdl_test_low[ETH_ALEN] = { 0x02, 0x01 };
static const u8 cen_awdl_test_peer[ETH_ALEN] = { 0x02, 0x11 };
static const u8 cen_awdl_test_high[ETH_ALEN] = { 0x02, 0x33 };
static const u8 cen_awdl_test_peer_ch[CEN_AWDL_CHANSEQ_SLOTS] = {
	149, 149, 149, 149, 149, 149, 149, 149,
	6, 44, 149, 44, 0, 100, 149, 149,
};

/*
 * In a transfer with a peer the sequence has the peer's channels, but not one
 * with radar detection, and four slots stay as they were. The master channel
 * is not part of it.
 */
static void centauri_awdl_meet_peer_test(struct kunit *test)
{
	struct centauri_awdl *awdl;
	unsigned int i;

	awdl = cen_awdl_test_meet_alloc(test, cen_awdl_test_low,
					cen_awdl_test_peer,
					cen_awdl_test_peer_ch);

	/* A few frames: the station's sequence */
	awdl->data_peers[0].active = true;
	cen_awdl_refollow_station(awdl, 44);
	KUNIT_EXPECT_FALSE(test, cen_awdl_meet(awdl, 44, 0));
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 0), 44);

	/* The peer has the station's channel in slots 9 and 11, 12 and 13 stay */
	awdl->data_peers[0].bulk = true;
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, 0));
	KUNIT_EXPECT_TRUE(test, ether_addr_equal(awdl->meet.mac, cen_awdl_test_peer));
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 0), 149);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 4), 149);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 8), 6);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 12), 44);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 13), 44);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 15), 149);
	KUNIT_EXPECT_FALSE(test, cen_awdl_meet(awdl, 44, 0));

	/* Two slots left for the station on channel 1: it gets 4-7 */
	awdl->master_channel = 6;
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 1, 0));
	KUNIT_EXPECT_EQ(test, awdl->master_channel, 6);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 3), 149);
	for (i = 4; i < 8; i++)
		KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, i), 1);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 13), 1);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 14), 149);

	/* No station: 4-7 stay idle */
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 0, 0));
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 3), 149);
	for (i = 4; i < 8; i++)
		KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, i), 0);

	/* The peer is done: the station's sequence */
	awdl->data_peers[0].bulk = false;
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 1, 0));
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 0), 1);
	KUNIT_EXPECT_TRUE(test, is_zero_ether_addr(awdl->meet.mac));
	KUNIT_EXPECT_EQ(test, awdl->meet.moves, 0);
}

/*
 * Every channel we meet a peer on has an entry in the sync parameters too: the
 * upper channel of a 40 MHz pair has none, so the station's stays.
 */
static void centauri_awdl_meet_sync_params_test(struct kunit *test)
{
	static const u8 peer_ch[CEN_AWDL_CHANSEQ_SLOTS] = {
		40, 48, 153, 161, 36, 44, 149, 157,
		1, 6, 11, 13, 52, 100, 165, 0,
	};
	static const u8 want[CEN_AWDL_CHANSEQ_SLOTS] = {
		44, 44, 44, 44, 36, 44, 149, 157,
		1, 6, 11, 13, 44, 44, 44, 44,
	};
	struct centauri_awdl *awdl;
	const u8 *entry;
	unsigned int i;
	u8 *sync;

	awdl = cen_awdl_test_meet_alloc(test, cen_awdl_test_low,
					cen_awdl_test_peer, peer_ch);
	sync = kunit_kzalloc(test, CEN_AWDL_SYNC_PARAMS_MAX, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sync);
	awdl->sync_params_len = CEN_AWDL_SYNC_REF_LEN;
	awdl->data_peers[0].active = true;
	awdl->data_peers[0].bulk = true;
	cen_awdl_meet(awdl, 44, 0);
	KUNIT_ASSERT_EQ(test, cen_awdl_sync_build(awdl, sync),
			CEN_AWDL_SYNC_REF_LEN);
	entry = sync + CEN_AWDL_SYNC_HDR_LEN + 6;
	for (i = 0; i < CEN_AWDL_CHANSEQ_SLOTS; i++) {
		KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, i), want[i]);
		KUNIT_EXPECT_EQ(test, entry[2 * i + 1],
				want[i] <= 14 ? want[i] : want[i] + 2);
	}
}

/*
 * A sequence that the firmware refuses leaves nothing behind: not when the
 * meeting began, not when it moved or ended, and not after a stop.
 */
static void centauri_awdl_meet_refused_test(struct kunit *test)
{
	struct cen_awdl_meeting meet;
	struct cen_awdl_chanseq seq;
	struct centauri_awdl *awdl;

	awdl = cen_awdl_test_meet_alloc(test, cen_awdl_test_low,
					cen_awdl_test_peer,
					cen_awdl_test_peer_ch);
	awdl->data_peers[0].active = true;
	awdl->data_peers[0].bulk = true;
	awdl->data_peers[0].last = jiffies;
	awdl->master_channel = 6;
	cen_awdl_build_station_chanseq(awdl, 44);

	/* The start */
	seq = awdl->chanseq;
	meet = awdl->meet;
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, 1000));
	cen_awdl_meet_sent(awdl, -EIO, &seq, &meet, 1000);
	KUNIT_EXPECT_EQ(test, awdl->meet_rc, -EIO);
	KUNIT_EXPECT_EQ(test, awdl->meet_retry_at, 1000 + CEN_AWDL_MEET_RETRY);
	KUNIT_EXPECT_MEMEQ(test, &awdl->chanseq, &seq, sizeof(seq));
	KUNIT_EXPECT_TRUE(test, is_zero_ether_addr(awdl->meet.mac));
	KUNIT_EXPECT_EQ(test, awdl->meet.moves, 0);

	/* A move of the peer, after a start that was taken */
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, 2000));
	cen_awdl_meet_sent(awdl, 0, &seq, &meet, 2000);
	KUNIT_EXPECT_EQ(test, awdl->meet_rc, 0);
	seq = awdl->chanseq;
	meet = awdl->meet;
	KUNIT_EXPECT_EQ(test, meet.moves, 1);
	awdl->peer_seqs[0].seq.channels[0] =
		cpu_to_le16(cen_awdl_encode_channel(6));
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, 2001));
	KUNIT_EXPECT_EQ(test, awdl->meet.moves, 2);
	cen_awdl_meet_sent(awdl, -EIO, &seq, &meet, 2001);
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 0), 149);
	KUNIT_EXPECT_EQ(test, awdl->meet.moves, 1);
	KUNIT_EXPECT_EQ(test, awdl->meet.moved_at, 2000);

	/* The end: the firmware still has the peer's slots, so it is not over */
	awdl->data_peers[0].bulk = false;
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, 3000));
	KUNIT_EXPECT_TRUE(test, is_zero_ether_addr(awdl->meet.mac));
	cen_awdl_meet_sent(awdl, -EIO, &seq, &meet, 3000);
	KUNIT_EXPECT_TRUE(test, ether_addr_equal(awdl->meet.mac, cen_awdl_test_peer));
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, 4000));

	/* What a stop does */
	awdl->meet = meet;
	cen_awdl_forget_meeting(awdl);
	KUNIT_EXPECT_TRUE(test, is_zero_ether_addr(awdl->meet.mac));
	KUNIT_EXPECT_EQ(test, awdl->meet.moves, 0);
	KUNIT_EXPECT_EQ(test, awdl->meet_rc, 0);
}

/*
 * Of two hosts that follow each other, the one with the higher address stops
 * after some quick changes. Changes that the peer makes now and then do not
 * end the meeting.
 */
static void centauri_awdl_meet_swap_test(struct kunit *test)
{
	struct centauri_awdl *awdl;
	__le16 *slot;
	unsigned long now = 0;
	unsigned int i;

	awdl = cen_awdl_test_meet_alloc(test, cen_awdl_test_high,
					cen_awdl_test_peer,
					cen_awdl_test_peer_ch);
	slot = &awdl->peer_seqs[0].seq.channels[0];
	awdl->data_peers[0].active = true;
	awdl->data_peers[0].bulk = true;
	cen_awdl_follow_station_chanseq(awdl, 44);

	for (i = 0; i < 3 * CEN_AWDL_MEET_MOVES; i++) {
		*slot = cpu_to_le16(cen_awdl_encode_channel(i & 1 ? 149 : 6));
		now += CEN_AWDL_MEET_SWAP + 1;
		KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, now));
		KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 0), i & 1 ? 149 : 6);
	}
	for (i = 1; i < CEN_AWDL_MEET_MOVES; i++) {
		*slot = cpu_to_le16(cen_awdl_encode_channel(i & 1 ? 6 : 149));
		now += CEN_AWDL_IDLE_POLL;
		KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, now));
		KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 0), i & 1 ? 6 : 149);
	}
	/* Back to the station, and there for the rest of the transfer */
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, now));
	KUNIT_EXPECT_EQ(test, cen_awdl_test_slot(awdl, 0), 44);
	now += 10 * CEN_AWDL_MEET_SWAP;
	KUNIT_EXPECT_FALSE(test, cen_awdl_meet(awdl, 44, now));

	/* The one with the lower address goes on */
	awdl->netdev->dev_addr = cen_awdl_test_low;
	KUNIT_EXPECT_TRUE(test, cen_awdl_meet(awdl, 44, now));
}

/* Only many frames between two looks make a meeting, and soon end one. */
static void centauri_awdl_weigh_data_peers_test(struct kunit *test)
{
	struct cen_awdl_data_peer peers[CEN_AWDL_DATA_PEERS] = {};
	unsigned long now = 1000;
	unsigned int i;

	for (i = 0; i < CEN_AWDL_MEET_FRAMES; i++)
		cen_awdl_note_data_peer(peers, cen_awdl_test_peer, now);
	for (i = 0; i < CEN_AWDL_MEET_FRAMES - 1; i++)
		cen_awdl_note_data_peer(peers, cen_awdl_test_high, now);
	cen_awdl_weigh_data_peers(peers, now);
	KUNIT_EXPECT_TRUE(test, peers[0].bulk);
	KUNIT_EXPECT_FALSE(test, peers[1].bulk);

	/* A trickle does not add up over the looks, nor keep a meeting */
	for (i = 0; i < CEN_AWDL_PEER_IDLE / CEN_AWDL_IDLE_POLL; i++) {
		KUNIT_EXPECT_TRUE(test, peers[0].bulk);
		now += CEN_AWDL_IDLE_POLL;
		cen_awdl_note_data_peer(peers, cen_awdl_test_peer, now);
		cen_awdl_note_data_peer(peers, cen_awdl_test_high, now);
		cen_awdl_weigh_data_peers(peers, now);
		KUNIT_EXPECT_FALSE(test, peers[1].bulk);
	}
	KUNIT_EXPECT_FALSE(test, peers[0].bulk);
	KUNIT_EXPECT_TRUE(test, peers[0].active);
}

/*
 * A parent that goes over to a worse master is followed afresh when that one
 * still beats us, and is no use when it does not. Any other sender has to beat
 * the master we have.
 */
static void centauri_awdl_parent_moved_test(struct kunit *test)
{
	static const u8 own[ETH_ALEN] = { 0x02, 0x01 };
	static const u8 old_master[ETH_ALEN] = { 0x02, 0x55 };
	struct cen_awdl_rx_peer_info info = {
		.mac = { 0x02, 0x11 },
		.top_master = { 0x02, 0x22 },
		.top_master_metric = 510,
		.has_election = true,
	};
	struct cen_awdl_rx_peer_info frame = {
		.top_master_metric = 1280,
		.has_election = true,
	};
	struct centauri_awdl *awdl = cen_awdl_test_alloc(test);
	struct cen_awdl_rtap_info rt = {};
	struct cen_awdl_parent parent;

	awdl->netdev = kunit_kzalloc(test, sizeof(*awdl->netdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, awdl->netdev);
	awdl->netdev->dev_addr = own;
	awdl->election.self_metric = cpu_to_le32(65);
	awdl->election.top_master_metric = cpu_to_le32(1280);
	awdl->election.distance_from_top = 1;
	ether_addr_copy(awdl->election.top_master, old_master);

	KUNIT_EXPECT_FALSE(test, cen_awdl_parent_moved(awdl, old_master, 1280, 1));
	KUNIT_EXPECT_TRUE(test, cen_awdl_parent_moved(awdl, old_master, 510, 1));
	KUNIT_EXPECT_TRUE(test, cen_awdl_parent_moved(awdl, old_master, 1280, 2));
	KUNIT_EXPECT_TRUE(test, cen_awdl_parent_moved(awdl, info.top_master, 1280, 1));

	/* The parent's frame: as before, no election in it, following us */
	ether_addr_copy(frame.top_master, old_master);
	KUNIT_EXPECT_FALSE(test, cen_awdl_parent_frame_moved(awdl, &frame));
	ether_addr_copy(frame.parent, own);
	KUNIT_EXPECT_TRUE(test, cen_awdl_parent_frame_moved(awdl, &frame));
	frame.has_election = false;
	KUNIT_EXPECT_FALSE(test, cen_awdl_parent_frame_moved(awdl, &frame));

	/* -EINVAL: past the election, stopped by the empty sync parameters */
	KUNIT_EXPECT_EQ(test, cen_awdl_parent_from_frame(awdl, &info, &rt, false,
							 &parent), -EAGAIN);
	KUNIT_EXPECT_EQ(test, cen_awdl_parent_from_frame(awdl, &info, &rt, true,
							 &parent), -EINVAL);
	/* Not when it follows us, nor through ever more others */
	ether_addr_copy(info.parent, own);
	KUNIT_EXPECT_EQ(test, cen_awdl_parent_from_frame(awdl, &info, &rt, true,
							 &parent), -EAGAIN);
	ether_addr_copy(info.parent, info.top_master);
	info.distance_from_top = CEN_AWDL_DISTANCE_MAX;
	KUNIT_EXPECT_EQ(test, cen_awdl_parent_from_frame(awdl, &info, &rt, true,
							 &parent), -EAGAIN);
	info.distance_from_top = 0;
	info.top_master_metric = 64;
	KUNIT_EXPECT_EQ(test, cen_awdl_parent_from_frame(awdl, &info, &rt, true,
							 &parent), -EAGAIN);
}

static struct kunit_case centauri_awdl_test_cases[] = {
	KUNIT_CASE(centauri_awdl_data_seen_ignores_inactive_test),
	KUNIT_CASE(centauri_awdl_data_seen_arms_when_active_test),
	KUNIT_CASE(centauri_awdl_idle_work_stops_when_inactive_test),
	KUNIT_CASE(centauri_awdl_queue_peer_respects_active_test),
	KUNIT_CASE(centauri_awdl_scan_spares_transfer_test),
	KUNIT_CASE(centauri_awdl_follow_station_test),
	KUNIT_CASE(centauri_awdl_meet_peer_test),
	KUNIT_CASE(centauri_awdl_meet_sync_params_test),
	KUNIT_CASE(centauri_awdl_meet_refused_test),
	KUNIT_CASE(centauri_awdl_meet_swap_test),
	KUNIT_CASE(centauri_awdl_weigh_data_peers_test),
	KUNIT_CASE(centauri_awdl_parent_moved_test),
	{}
};

static struct kunit_suite centauri_awdl_test_suite = {
	.name = "centauri_awdl",
	.test_cases = centauri_awdl_test_cases,
};

kunit_test_suite(centauri_awdl_test_suite);
#endif
