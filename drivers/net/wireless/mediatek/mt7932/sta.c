// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT7932 station with mac80211 in charge of the connection: authentication,
 * association, keys and encryption run on the host. One interface, one
 * configured AP, one configured channel. The PCI, firmware, policy and
 * calibration code stays in the shared transport.
 */
#include <linux/hex.h>
#include <linux/slab.h>
#include <linux/soc/apple/pci-apple-piodma.h>
#include <net/mac80211.h>

#include "mt7932.h"
#include "wow.h"
#include "../mt76/mt76.h"
#include "sta-command.h"
#include "sta-wire.h"
#include "sta-rate.h"
#include "sta-pace.h"
#include "sta-hole.h"
#include "sta-amsdu.h"
#include "sta-peer.h"

/* What is left can only make the connection slower. */
static uint sta_phy = MT7932_STA_HE;
module_param(sta_phy, uint, 0400);
MODULE_PARM_DESC(sta_phy, "at most: 0 legacy rates without WMM, 1 WMM, 2 HT, 3 VHT, 4 HE");
static uint sta_width;
module_param(sta_width, uint, 0400);
MODULE_PARM_DESC(sta_width, "20, 40 (sta_phy=2 and up) or 80 MHz (3 and up), 0 as wide as sta_phy allows. Never wider than the country and the AP");
static bool sta_ampdu = true;
module_param(sta_ampdu, bool, 0400);
MODULE_PARM_DESC(sta_ampdu, "let the firmware aggregate frames, with sta_phy=2 or more");

/* For people who work on the driver. None of these reaches past a limit: the country, the
 * power tables with their cap and the list of commands ask nobody. Fixed in a normal build.
 */
#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
#define STA_TUNE(type, name, value, mode, text)	\
	static type name = value;		\
	module_param(name, type, mode);		\
	MODULE_PARM_DESC(name, text)
#else
#define STA_TUNE(type, name, value, mode, text)	static const type name = value
#endif
STA_TUNE(uint, sta_quieter, 0, 0400,
	 "0..9, for tests: half dB below the power cap, never above it");
STA_TUNE(bool, sta_auto_rate, true, 0600,
	 "let the firmware choose data rates instead of 6 Mbit/s");
STA_TUNE(bool, sta_listen, true, 0600,
	 "receive copies of all frames on the channel while connecting and connected");
STA_TUNE(bool, sta_listen_gap, true, 0600,
	 "listen again for 4 s when a frame from the AP is missing");
STA_TUNE(bool, sta_listen_join, true, 0600,
	 "with sta_listen, stop listening once the connection is authorized");
STA_TUNE(bool, sta_listen_idle, true, 0600,
	 "with sta_listen_gap, listen while the connection is idle, or a new group key of the AP is missed");
STA_TUNE(bool, sta_listen_busy, true, 0600,
	 "with sta_listen_idle, listen during traffic too, once the firmware has had time to agree on block ack");
STA_TUNE(uint, sta_depth, 511, 0600,
	 "1..511, buffers that the chip may have at a time, the rest waits in mac80211");
STA_TUNE(uint, sta_queue_ms, 10, 0600,
	 "1..100, how much the chip may have waiting, by the speed it sends at. 0 as much as it takes");
STA_TUNE(bool, sta_keep, true, 0600,
	 "a data frame counts as sent when the chip returns its buffer, not when it is copied");
STA_TUNE(uint, sta_tries, MT7932_STA_TRIES, 0600,
	 "1..30, how often the chip may send a data frame");
STA_TUNE(bool, sta_bar, false, 0600,
	 "tell the AP not to wait for a frame that was given up, off until it is proven");
STA_TUNE(uint, sta_leave_ms, 1000, 0600,
	 "0..1000, how long the last data has to be ago before the goodbye");

#define STA_GRANT_MS	4000
#define STA_COUNTRY_MS	8000	/* for the last connection to end */
#define STA_SCAN_SOME	4	/* channels per command, about a second */
#define STA_LINE	128
#define STA_LINES	8192
#define STA_LOG_LINES	6144	/* at most, for the firmware's own log */
/* Without a grant message the channel is ours only while its beacons arrive. */
#define STA_WITNESS_NS	(500 * NSEC_PER_MSEC)
#define STA_SETTLE_NS	(20 * NSEC_PER_MSEC)
#define STA_QUEUE	256
/* Allow two observations within two seconds, including a final retirement. */
#define STA_STALL_NS	(750ULL * NSEC_PER_MSEC)
/* Data that stands while the firmware still sends events. sta_health_work()
 * makes sure that a firmware that is alive does.
 */
#define STA_STAND_NS	(4ULL * NSEC_PER_SEC)
#define STA_PID_MGMT	32	/* 32..95 */
#define STA_PID_DATA	96	/* 96..126 */
#define STA_TX_BATCH	64	/* frames per doorbell, at most */
#define STA_PEER_MS	100	/* for the firmware to set the associated AP up, 6 as a rule */
#define STA_BYE_MS	100	/* for the goodbye to leave, before the AP is forgotten */
#define STA_ASK_MS	500	/* for the ACK of our own question, as mac80211's probe_wait_ms */
#define STA_DRAIN_MS	500	/* for the last frames with the old key, the AP asks again after 1 s */
/* For the chip to finish with an AP that is being forgotten. It gives up the last frame
 * after MT7932_STA_LIFE.
 */
#define STA_LAST_MS	3000
#define STA_KEY_MS	100	/* for a key to come or go in the chip, 6 at most so far */
/* hostapd sends group key message 1 at 0, 0.5, 1.5 and 2.5 s and gives up at 3.5
 * (eapol_key_timeout_first_group, eapol_key_timeout_subseq, four tries).
 */
#define STA_LISTEN_GAP_MS	4000
/* An AP that has thrown us out says so right after a frame of ours. */
#define STA_LISTEN_ASK_MS	250
#define STA_LISTEN_RETRY_MS	200
#define STA_PROOF_MS	1000	/* for the first frame of the AP under the new key */
#define STA_RX_QUEUE	4096	/* frames waiting for the stack, at most */
#define STA_RATE_SAMPLE	32	/* one data frame in this many reports its rate */

#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
struct sta_line {
	u64 ns;
	u16 id, length;
	u8 kind, n, data[40];
};
#endif

struct mt7932_sta {
	struct mt7932 *m;
	struct ieee80211_hw *hw;
	struct ieee80211_vif *vif;
	struct ieee80211_vif *mon;	/* instead of vif: an interface that only listens */
	u8 bssid[ETH_ALEN], ssid[IEEE80211_MAX_SSID_LEN], ssid_len;
	/* The AP that mac80211 wants, and its channel. They change together and only
	 * without a connection, under command_mutex and response_lock.
	 */
	struct mt7932_sta_chan chan;
	u8 width;	/* MHz, response_lock */
	struct ieee80211_supported_band *sband;

	/* response_lock */
	bool up, closed, peer, connected, authorized, fault;
	bool scanning, scan_aborted, absent;
	bool asked, witness;
	u8 token, quota, scan_seq;
	struct mt7932_sta_slot slot;	/* command_mutex, fixed while there is a peer */
	bool other;			/* this connection has the second pair */
	bool key_kept;			/* command_mutex: the chip has a key that mac80211 took away */
	u8 chip_key[8];			/* command_mutex: the cipher each entry of the chip got last */
	u64 rx_in, rx_out, rx_old;	/* frames into and out of rx_q, dropped up to this one */
	u8 hw_keys[5];	/* command_mutex: ciphers of group keys 0..3, then pairwise */
	bool pm_linked;	/* command_mutex */
	u64 beacon_lost, beacon_events;
	unsigned int attempt;
	u64 asked_ns, grant_end;
	u32 generation;
	u16 basic, aid;
	struct mt7932_sta_edca edca[IEEE80211_NUM_ACS];
	struct sk_buff *track[128];
	bool sampled[128];	/* reported for its rate, nobody waits for the frame */
	unsigned long sampled_at[128];
	u64 reports_lost;
	u8 next_mgmt, next_data;
	bool listening;
	u64 stuck_ns, stall_released, stall_sent;
	u64 stand_ns, stand_events;
	u16 stall_tail, stall_queued;
	const char *why;	/* what mt_sta_broken_locked() was told */
	struct delayed_work stall_work, health_work;
	u64 last_events;
	struct mt7932_sta_seen seen;
	u64 monitored, twice, foreign, stuck, standstills;
	unsigned int next_token;	/* data_lock */
	struct sk_buff *out[512];	/* data_lock: frames in buffers that the chip has */
	u16 out_len[512];		/* data_lock */
	struct mt7932_sta_tried tried;	/* data_lock */
	bool never;			/* data_lock: the chip gives frames back unsent */
	struct rate_info data_rate;	/* response_lock: of the last sampled data frame */
	struct mt7932_sta_pace pace;	/* data_lock */
	struct mt7932_sta_out late;	/* data_lock */
	unsigned int fresh;		/* response_lock: data frames of this connection */
	bool relisten, scan_cancel;
	u8 scan_list[MT7932_SCAN_CHANNELS], scan_count, scan_at;	/* command_mutex */
	enum nl80211_band scan_band;
	struct mt7932_sta_pn pn;	/* interrupt thread and gap_work, response_lock */
	struct delayed_work gap_work, watch_work, late_work, bar_work;
	struct mt7932_sta_hole hole;	/* data_lock */
	unsigned long bar_next;		/* bar_work */
	u64 bars, bar_errors;		/* bar_work */
	u64 last_heard, questions;	/* any frame of the AP, or its ACK */
	u64 probe_ns, unanswered;	/* response_lock: when, 0 if nothing is open */
	struct mt7932_sta_order order;	/* interrupt thread */
	struct mt7932_sta_quiet quiet;	/* response_lock */
	bool listen_due, listen_ask;	/* gap_work, set under response_lock */
	u64 listen_until;		/* gap_work */
	u64 proof_by, unproved;		/* response_lock: when to look, 0 if not at all */
	bool proved;			/* the AP has used the pairwise key */
	bool proof_listen;		/* listening only until it does */
	u64 gaps, silences;
	u64 known, active;		/* the AP's last data for us, the last data either way */
	struct mt7932_sta_run run;	/* what kind of traffic there is, response_lock */
	u64 back;			/* the last stray block ack frame */
	u8 back_action;			/* its kind, response_lock like the next two */
	u64 key_until;			/* a new key is being agreed on until then */
	bool bye_secret, bye_left;	/* the goodbye is encrypted, and may still be in the chip */
	bool listen_idle;		/* listening until there is traffic again */
	u64 checks, idles, knocks, waits, left_behind;
	struct sk_buff *knock;		/* our own question on its way, never dereferenced */
	struct ieee80211_sband_iftype_data he[2];	/* 2.4 and 5 GHz */

	struct mt7932_sta_byes byes;		/* response_lock */
	u8 bye_pid;				/* response_lock, 0: none on its way */
	u64 bye_refused, bye_late, peer_late;
	struct completion drained;	/* the chip has given back every frame */
	u64 drain_late, leave_late;
	u8 loud_txs[32], loud_status[2];	/* response_lock: the report that ended it */
	struct completion grant, scan_done, bye_done, peer_done;
	struct delayed_work scan_work;
	struct work_struct mgmt_work, data_work;
	struct wiphy_work unhold_work;
	bool hold;			/* leave mac80211's queues alone */
	struct sk_buff_head mgmt_q, data_q, rx_q;
	struct net_device *napi_dev;
	struct napi_struct napi;
	u8 scan[0x4d4];

#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
	spinlock_t trace_lock;
	unsigned int lines, lost;
	struct mt7932_sta_tally tally;
	struct sta_line *trace;
#endif

	u64 grants, witnessed, refusals, asserts, beacons, ap_beacons, last_beacon;
	u64 rx_mgmt[16], rx_hw, rx_no_pn, rx_data, rx_other, rx_bad[4], rx_translated, rx_channel;
	u64 rx_parts, rx_united, rx_parts_lost;
	struct mt7932_sta_unite unite;		/* receive thread */
	struct mt7932_sta_join join[9];		/* interrupt thread */
	u8 *join_data;
	u64 rx_pieces, rx_joined, rx_join_lost, rx_polls, rx_full;
	u64 tx_mgmt[16], tx_data, tx_filtered, tx_closed, tx_error, tx_soft, tx_no_key;
	u64 frees, odd, ack, noack, txs, unmatched, scans;
	u64 rx_ampdu, tx_events, samples;
	struct mt7932_sta_tx_seen seen_tx;	/* response_lock */
	u64 ba[4];	/* events 0a, 0b and 2e, action frames */
	u64 ba_refused;
	struct mt7932_sta_ba rx_ba;		/* response_lock */
	u8 last_status;
	bool loud;
	bool gone;	/* lost in a sleep, nothing goes out until the device is removed */
	struct work_struct off_work;
	bool file;
};

#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
/* Address-free record of commands, events and frames. It stops when full. */
static void sta_trace(struct mt7932_sta *s, u8 kind, u16 id, size_t length,
		      const u8 *data, size_t n)
{
	unsigned long flags;
	struct sta_line *l;

	spin_lock_irqsave(&s->trace_lock, flags);
	/* Commands, events, states, management and key frames, refused frames and
	 * the end. The other kinds are only traced for a while and counted elsewhere.
	 */
	if (strchr("CESTRFX", kind))
		mt7932_sta_count(&s->tally, kind, id, ktime_get_ns());
	if (s->lines < STA_LINES) {
		l = &s->trace[s->lines];
		l->ns = ktime_get_ns();
		l->kind = kind;
		l->id = id;
		l->length = min_t(size_t, length, 9999);
		l->n = min(n, sizeof(l->data));
		if (l->n)
			memcpy(l->data, data, l->n);
		smp_store_release(&s->lines, s->lines + 1);
	} else {
		s->lost++;
	}
	spin_unlock_irqrestore(&s->trace_lock, flags);
}

/* A whole event, with the two known addresses replaced: a1.. is the AP, a2..
 * the station.
 */
static void sta_trace_event(struct mt7932_sta *s, u8 kind, u16 id, const u8 *body, size_t n)
{
	u8 copy[520];
	size_t at;

	n = min(n, sizeof(copy));
	memcpy(copy, body, n);
	for (at = 0; at + ETH_ALEN <= n; at++) {
		if (!memcmp(copy + at, s->bssid, ETH_ALEN))
			memset(copy + at, 0xa1, ETH_ALEN);
		else if (!memcmp(copy + at, s->m->mac, ETH_ALEN))
			memset(copy + at, 0xa2, ETH_ALEN);
	}
	for (at = 0; at < n || !at; at += 40)
		sta_trace(s, at ? 'e' : kind, at ? at : id, n, copy + at,
			  min_t(size_t, n - at, 40));
}

static inline bool sta_log_room(const struct mt7932_sta *s)
{
	return s->lines < STA_LOG_LINES;
}
#else
static inline bool sta_log_room(const struct mt7932_sta *s) { return false; }
static inline void sta_trace(struct mt7932_sta *s, u8 kind, u16 id, size_t length,
			     const u8 *data, size_t n) {}
static inline void sta_trace_event(struct mt7932_sta *s, u8 kind, u16 id, const u8 *body,
				   size_t n) {}
#endif

static int sta_request(struct mt7932_sta *s, u8 cid, const void *body, size_t length)
{
	int ret = mt_request(s->m, cid, true, true, false, body, length);
	u8 note[1] = { ret ? 1 : 0 };

	sta_trace(s, 'C', cid, length, note, 1);
	return ret;
}

static u32 sta_flags(const struct mt7932 *m, const struct mt7932_sta_chan *c)
{
	const struct ieee80211_channel *ch = c->band == 1 ? &m->channels[c->primary - 1] :
				&m->channels5[mt7932_channel_5g_index(c->primary)];

	return READ_ONCE(ch->flags);
}

static bool sta_listed(const struct mt7932_sta_chan *c, const struct mt7932_policy_choice *choice)
{
	if (c->band == 1)
		return choice->listen_mask & BIT(c->primary - 1);
	return choice->listen_mask5 & BIT(mt7932_channel_5g_index(c->primary));
}

/* response_lock held. The channel in use and all that 40 or 80 MHz cover there: allowed
 * by the country, as cfg80211 has it now, and named by the signed power tables that the
 * firmware has. To transmit it has to be a channel where a station is free to start.
 */
static bool sta_here_ok(struct mt7932 *m, bool (*may)(u32 flags))
{
	const struct mt7932_policy_choice *choice = &m->policy_choice;
	const struct mt7932_sta *s = m->sta;
	struct mt7932_sta_chan c;
	unsigned int i;

	if (!s->chan.primary || !sta_listed(&s->chan, choice) ||
	    !may(sta_flags(m, &s->chan)))
		return false;
	for (i = 0; s->chan.band == 2 && i < ARRAY_SIZE(m->channels5); i++) {
		if (!mt7932_sta_in_block(s->width, 2, s->chan.primary, mt7932_channel_5g(i)))
			continue;
		if (!mt7932_sta_chan(mt7932_channel_5g(i), &c) || !sta_listed(&c, choice) ||
		    !may(sta_flags(m, &c)))
			return false;
	}
	return true;
}

u8 mt_sta_5g_bw(const struct mt7932 *m)
{
	return mt_sta_enabled(m) ? mt7932_sta_domain_bw(sta_width) : 1;
}

u32 mt_sta_quieter(void)
{
	return sta_quieter;
}

/* The country that cfg80211 wants is the one in the firmware, from its own signed
 * tables and complete, with every rate page capped.
 */
static bool sta_country_ok(struct mt7932 *m)
{
	const struct mt7932_policy_choice *c = &m->policy_choice;

	lockdep_assert_held(&m->response_lock);
	return m->sta && mt_rf_allowed(m) && m->runtime_epoch && m->startup_started &&
	       !m->reg_deferral && m->reg_generation &&
	       m->reg_attempted == m->reg_generation &&
	       c->generation == m->reg_generation && !c->error && !c->fallback &&
	       !memcmp(c->alpha2, m->reg_desired.alpha2, 2) &&
	       (c->listen_mask || c->listen_mask5) &&
	       m->sta_pages == MT7932_STA_PAGES && !m->cal_state.error;
}

/* May it transmit where it is now? */
bool mt_sta_policy_ok_locked(struct mt7932 *m)
{
	return sta_country_ok(m) && sta_here_ok(m, mt7932_sta_may_start);
}

/* A channel for use indoors only. The AP decides whether that is so, a station just
 * follows it: nothing goes out before one of its beacons was heard there.
 */
static bool sta_must_hear(const struct mt7932_sta *s)
{
	return s->chan.primary && (sta_flags(s->m, &s->chan) & IEEE80211_CHAN_INDOOR_ONLY);
}

/* A grant message holds for its time. Our own evidence, a beacon of the
 * chosen AP on the channel after the request, has to stay fresh as well.
 */
static bool sta_on_channel_locked(struct mt7932_sta *s)
{
	u64 now = ktime_get_ns();

	return s->asked && now < s->grant_end &&
	       ((!s->witness && !sta_must_hear(s)) || mt7932_sta_fresh(READ_ONCE(s->last_beacon),
			s->asked_ns, now, STA_WITNESS_NS));
}

/* Last check before a doorbell, with response_lock held through it. */
bool mt_sta_tx_ok_locked(struct mt7932 *m)
{
	struct mt7932_sta *s = m->sta;

	lockdep_assert_held(&m->response_lock);
	return s && s->up && !s->closed && !s->fault && s->peer &&
	       s->generation == m->reg_generation &&
	       (s->connected || sta_on_channel_locked(s)) &&
	       mt_sta_policy_ok_locked(m);
}

/* Every command of the station's module, before the interface is up and after. The firmware
 * that loads the real one takes other commands, until that one runs.
 */
bool mt_sta_command_ok(struct mt7932 *m, u8 cid, u8 ext, bool runtime, bool set)
{
	if (runtime ? mt7932_sta_command(cid, ext, set, READ_ONCE(m->bss_active)) :
		      !m->runtime_epoch)
		return true;
	atomic64_inc(&m->sta_refused);
	dev_warn_ratelimited(&m->pdev->dev, "command %02x/%02x refused\n", cid, ext);
	return false;
}

/* Last check of a command, at the doorbell, after both ring waits. Without a valid country
 * nothing starts, but everything can still be ended: a connection has to be gone before
 * the next one's tables are loaded.
 */
bool mt_sta_admit(struct mt7932 *m, u8 cid, const u8 *wire, size_t length)
{
	lockdep_assert_held(&m->response_lock);
	if (m->stopping || m->link_failed)
		return false;
	/* The host interface stops for a sleep and starts after it, and what is there ends,
	 * whatever the country does. Otherwise the chip would keep a connection that
	 * mac80211 has given up.
	 */
	if (cid == 0xf6)
		return true;
	if (m->sta && (!m->sta->closed || cid == 0x11) && length > MT7932_ENVELOPE &&
	    mt7932_sta_ends(cid, wire + MT7932_ENVELOPE, length - MT7932_ENVELOPE))
		return true;
	if (m->policy_failed || m->cal_state.error ||
	    (m->reg_attempted && m->reg_attempted != m->reg_generation))
		return false;
	switch (cid) {
	case 0x11:
		return sta_country_ok(m);
	case 0x03:
	case 0x12:
	case 0x13:
	case 0x16:
	case 0x1c:
	case 0xfc:
		if (!m->sta || m->sta->closed)
			return false;
		if (cid == 0x03)
			return sta_country_ok(m);
		/* A monitor interface sends nothing. */
		if (cid == 0xfc && m->sta->mon)
			return sta_country_ok(m) && sta_here_ok(m, mt7932_sta_may_listen);
		return mt_sta_policy_ok_locked(m);
	case 0x8a:
		if (m->bss_active)
			return m->boot.ec == 2 && m->interface_up && m->sta &&
			       !m->sta->closed && sta_country_ok(m);
		return mt7932_soft_ec_new(&m->boot, m->seq, m->runtime_epoch);
	case 0x70:
		return length > MT7932_ENVELOPE &&
		       mt7932_sta_config_ok(wire + MT7932_ENVELOPE, length - MT7932_ENVELOPE,
					    m->sta_config, m->sta_config_count);
	case 0xca:
		return length > MT7932_ENVELOPE && m->sta_policy &&
		       mt7932_sta_mode_ok(wire + MT7932_ENVELOPE, length - MT7932_ENVELOPE,
					  m->sta_policy->mode, m->sta_policy->modes);
	case 0xd6:
		return time_before(jiffies, m->cal_state.deadline) &&
		       mt7932_cal_publish(&m->cal_state, wire, length, m->seq);
	}
	return true;
}

/* The off switch calls this first. Nothing is queued to the chip after it. */
void mt_sta_close(struct mt7932 *m)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);
	unsigned long flags;

	if (!s)
		return;
	spin_lock_irqsave(&m->response_lock, flags);
	s->closed = true;
	complete_all(&s->grant);
	spin_unlock_irqrestore(&m->response_lock, flags);
	sta_trace(s, 'X', 0, 0, NULL, 0);
}

/* The radio didn't come back whole from a sleep. mac80211 brings the device up again
 * right after this and can't deal with a refusal there.
 */
void mt_sta_lost(struct mt7932 *m)
{
	struct mt7932_sta *s = m->sta;

	if (!s)
		return;
	WRITE_ONCE(s->gone, true);
	mt_sta_close(m);
}

/* The chip or its firmware has failed: no command and no frame goes out any more.
 * mac80211 can't see that, so end what it waits for and the connection, and then
 * take the radio off the air.
 */
void mt_sta_fault_locked(struct mt7932 *m)
{
	struct mt7932_sta *s = m->sta;

	lockdep_assert_held(&m->response_lock);
	if (!s)
		return;
	s->fault = true;
	complete_all(&m->response);
	complete_all(&s->grant);
	complete_all(&s->peer_done);
	complete_all(&s->bye_done);
	if (s->scanning) {
		s->scan_aborted = true;
		complete_all(&s->scan_done);
		mod_delayed_work(system_percpu_wq, &s->scan_work, 0);
	}
	/* Without a connection mac80211 ignores this. An association that is just
	 * being set up counts as one by the time the work runs.
	 */
	if (s->vif)
		ieee80211_connection_loss(s->vif);
	queue_work(system_highpri_wq, &s->off_work);
}

/* The chip no longer does what it should. The first reason is the one to tell. */
void mt_sta_broken_locked(struct mt7932 *m, const char *reason, int error)
{
	lockdep_assert_held(&m->response_lock);
	if (m->link_failed || m->stopping)
		return;
	if (m->sta)
		m->sta->why = reason;
	mt_rf_fail_locked(m, error);
}

/* Transmit status. A frame waits in its PID slot for the chip's report. */
/* Find a report number that no other frame waits for. The next report under it would
 * be taken for the wrong frame. One that hasn't come after a second is lost, and its
 * number is free again: the check of the transmit power lives on these reports.
 */
static bool sta_free_pid_locked(struct mt7932_sta *s)
{
	unsigned int i, pid;

	for (i = 0; i < 31; i++) {
		pid = STA_PID_DATA + s->next_data;
		if (!s->track[pid] && !s->sampled[pid])
			return true;
		if (time_after(jiffies, s->sampled_at[pid] + HZ)) {
			s->sampled[pid] = false;	/* a frame in track is freed by the caller */
			s->reports_lost++;
			return true;
		}
		s->next_data = (s->next_data + 1) % 31;
	}
	return false;
}

static u8 sta_track_locked(struct mt7932_sta *s, struct sk_buff *skb, bool data,
			   struct sk_buff **old)
{
	u8 pid;

	if (data) {
		pid = STA_PID_DATA + s->next_data;
		s->next_data = (s->next_data + 1) % 31;
	} else {
		pid = STA_PID_MGMT + s->next_mgmt;
		s->next_mgmt = (s->next_mgmt + 1) % 64;
	}
	*old = s->track[pid];
	s->track[pid] = skb;
	return pid;
}

static void sta_status(struct mt7932_sta *s, u8 pid, bool ok, bool data)
{
	struct ieee80211_tx_info *info;
	struct sk_buff *skb = NULL;
	unsigned long flags;
	bool charged;

	spin_lock_irqsave(&s->m->response_lock, flags);
	if (pid < ARRAY_SIZE(s->track) && (pid >= STA_PID_DATA) == data) {
		skb = s->track[pid];
		s->track[pid] = NULL;
	}
	if (!skb && pid < ARRAY_SIZE(s->sampled) && s->sampled[pid]) {
		s->sampled[pid] = false;
		s->samples++;
	} else if (!skb) {
		s->unmatched++;
		goto unlock;
	}
	if (ok) {
		s->ack++;
		WRITE_ONCE(s->last_heard, ktime_get_ns());
	} else {
		s->noack++;
	}
	if (!data && pid && pid == s->bye_pid) {
		s->bye_pid = 0;
		s->bye_left = false;
		complete(&s->bye_done);
	}
unlock:
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	if (!skb)
		return;
	info = IEEE80211_SKB_CB(skb);
	ieee80211_tx_info_clear_status(info);
	info->status.rates[0].idx = 0;
	info->status.rates[0].count = 1;
	if (ok)
		info->flags |= IEEE80211_TX_STAT_ACK;
	charged = ieee80211_info_get_tx_time_est(info);
	ieee80211_tx_status_ni(s->hw, skb);
	/* The buffer may have come back before this, when the airtime was still taken. */
	if (charged)
		queue_work(system_dfl_wq, &s->data_work);
}

static void sta_mgmt_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(work, struct mt7932_sta, mgmt_work);
	struct mt7932 *m = s->m;
	struct sk_buff *skb, *old;
	unsigned long flags;
	u8 *frame;
	bool bye;
	int ret;

	frame = kmalloc(32 + 2400, GFP_KERNEL);
	while ((skb = skb_dequeue(&s->mgmt_q))) {
		bool encrypt = IEEE80211_SKB_CB(skb)->control.hw_key;
		size_t length = skb->len;
		u8 pid, note[8];

		if (!frame || skb_copy_bits(skb, 0, frame + 32, length)) {
			ieee80211_free_txskb(s->hw, skb);
			continue;
		}
		memcpy(note, frame + 32, 2);
		memcpy(note + 2, frame + 54, 2);
		bye = note[0] == 0xc0 || note[0] == 0xa0;
		spin_lock_irqsave(&m->response_lock, flags);
		pid = sta_track_locked(s, skb, false, &old);
		if (bye) {
			reinit_completion(&s->bye_done);
			s->bye_pid = pid;
			s->bye_secret = encrypt;
		}
		spin_unlock_irqrestore(&m->response_lock, flags);
		if (old)
			ieee80211_free_txskb(s->hw, old);
		mutex_lock(&m->command_mutex);
		mt7932_sta_build_txd(frame, frame + 32, length, pid, true, 0, 0,
				     s->slot.wtbl, encrypt);
		/* It may have waited for the AP before this one. */
		if (memcmp(frame + 32 + 4, s->bssid, ETH_ALEN)) {
			ret = -EPERM;
		} else if (encrypt && s->hw_keys[4] == MT_CIPHER_NONE) {
			s->tx_no_key++;
			ret = -EPERM;
		} else if (!encrypt && note[1] & 0x40 && s->hw_keys[4] != MT_CIPHER_NONE) {
			s->tx_soft++;	/* as in sta_send_data() */
			ret = -EPERM;
		} else {
			ret = mt_submit_frame(m, frame, 32 + length);
		}
		mutex_unlock(&m->command_mutex);
		note[4] = pid;
		note[5] = -ret;
		sta_trace(s, 'T', get_unaligned_le16(note) & 0xfc, length, note, 6);
		if (!ret) {
			s->tx_mgmt[(note[0] >> 4) & 15]++;
			continue;
		}
		s->tx_error++;
		spin_lock_irqsave(&m->response_lock, flags);
		old = s->track[pid];
		s->track[pid] = NULL;
		if (bye)
			s->bye_pid = 0;
		spin_unlock_irqrestore(&m->response_lock, flags);
		if (old)
			ieee80211_free_txskb(s->hw, old);
	}
	kfree(frame);
}

/* Data for or from the AP. Listening makes room for the agreements of the firmware. */
static void sta_traffic(struct mt7932_sta *s, u64 now, unsigned int class)
{
	bool room;
	u64 back;

	lockdep_assert_held(&s->m->response_lock);
	room = mt7932_sta_run_data(&s->run, READ_ONCE(s->active), now, class);
	back = class < 16 ? mt7932_sta_run_sent(&s->run, class, now) : 0;
	if (back) {
		WRITE_ONCE(s->back, back);
		s->back_action = 1;	/* the firmware's next try */
		room = true;
	}
	WRITE_ONCE(s->active, now);
	if (READ_ONCE(s->listen_idle) && (room || !READ_ONCE(sta_listen_busy)))
		mod_delayed_work(system_percpu_wq, &s->gap_work, 0);
}

/* 1 sent, 0 no room yet, negative refused. */
static int sta_send_data(struct mt7932_sta *s, struct sk_buff *skb)
{
	bool eapol = IEEE80211_SKB_CB(skb)->control.flags & IEEE80211_TX_CTRL_PORT_CTRL_PROTO;
	struct mt7932 *m = s->m;
	struct mt7932_ring *q = &m->tx[0];
	struct sk_buff *old = NULL;
	struct mt7932_desc *desc;
	size_t length = skb->len;
	unsigned long flags;
	unsigned int slot, token, i;
	u8 *payload, *header, pid = 0, note[4];
	bool track, hold, keep = false, knock = skb == READ_ONCE(s->knock);
	u16 fc;
	int ret;

	spin_lock_irqsave(&m->response_lock, flags);
	if (!mt_sta_tx_ok_locked(m) || !s->connected || !m->data_ready) {
		ret = -EPERM;
		goto out;
	}
	ret = 0;
	if (s->absent && !s->quota)
		goto out;
	spin_lock(&m->data_lock);
	mt_data_clean_locked(m);
	slot = q->head;
	/* The buffer is not tied to the ring slot: one that the chip never gives
	 * back is passed over, and only costs its own place.
	 */
	token = s->next_token % q->count;
	for (i = 0; i < q->count && m->data_live[token]; i++)
		token = (token + 1) % q->count;
	if (i == q->count || q->queued >= q->count - 1)
		goto unlock;
	payload = m->data_payloads + 4096 * token;
	header = m->data_headers + 64 * token;
	ret = skb_copy_bits(skb, 0, payload, length);
	if (ret)
		goto unlock;
	/* The copy is what the chip reads, so check that one. */
	if (!mt7932_sta_may_send(payload, length, m->mac, s->bssid, false)) {
		ret = -EPERM;
		goto unlock;
	}
	fc = get_unaligned_le16(payload);
	/* The chip counts the packet numbers of its key. A frame that mac80211 has
	 * encrypted itself, while it takes the key away, has one that was used before.
	 */
	if (fc & IEEE80211_FCTL_PROTECTED && !IEEE80211_SKB_CB(skb)->control.hw_key &&
	    READ_ONCE(s->hw_keys[4]) != MT_CIPHER_NONE) {
		s->tx_soft++;
		ret = -EPERM;
		goto unlock;
	}
	/* And one that the chip is to encrypt doesn't go to a chip without the key. */
	if (IEEE80211_SKB_CB(skb)->control.hw_key &&
	    READ_ONCE(s->hw_keys[4]) == MT_CIPHER_NONE) {
		s->tx_no_key++;
		ret = -EPERM;
		goto unlock;
	}
	/* A frame that waits for its status keeps its sender's buffer space. Hold
	 * only those whose status mac80211 needs, the others are just samples.
	 */
	hold = eapol || (fc & 0x7c) == 0x48 ||
	       (IEEE80211_SKB_CB(skb)->flags & IEEE80211_TX_CTL_REQ_TX_STATUS);
	track = hold || s->fresh < 64 ||
		(sta_phy >= MT7932_STA_HT && s->seen_tx.other_rates < 64) ||
		!(s->tx_data % STA_RATE_SAMPLE);
	if (track)
		track = sta_free_pid_locked(s) || hold;
	if (track)
		pid = sta_track_locked(s, hold ? skb : NULL, true, &old);
	if (track) {
		s->sampled[pid] = !hold;
		s->sampled_at[pid] = jiffies;
	}
	mt7932_sta_build_txd(header, payload, length, pid,
			     eapol || !READ_ONCE(sta_auto_rate), token,
			     m->data_payloads_dma + 4096 * token, s->slot.wtbl,
			     IEEE80211_SKB_CB(skb)->control.hw_key);
	mt7932_sta_set_tries(header, READ_ONCE(sta_tries));
	mt7932_sta_set_queue(header, (fc & 0xfc) == 0x88 ? payload[24] & 7 : 0);
	desc = &q->desc[slot];
	desc->address = cpu_to_le32(lower_32_bits(m->data_headers_dma + 64 * token));
	desc->second = 0;
	desc->info = 0;
	mt_data_charge_locked(m, token);
	m->data_slot[slot] = token;
	s->next_token = (token + 1) % q->count;
	mt7932_sta_out_sent(&s->late, token, jiffies);
	s->out_len[token] = length;
	if ((fc & 0xfc) == 0x88)
		mt7932_sta_hole_sent(&s->hole, token, payload[24] & 7, pid);
	else if (pid)
		mt7932_sta_hole_skip(&s->hole, pid);
	/* Its sender's socket and mac80211's airtime limit count it until then. */
	keep = !hold && READ_ONCE(sta_keep);
	if (keep)
		s->out[token] = skb;
	dma_wmb();
	desc->control = cpu_to_le32((64 << 16) | BIT(30));
	q->head = (slot + 1) % q->count;
	q->queued++;
	dma_wmb();
	/* The checks above still hold, both locks are taken. */
	if (++m->data_unkicked >= STA_TX_BATCH)
		mt_data_kick_locked(m);
	if (s->absent)
		s->quota--;
	s->tx_data++;
	s->fresh++;
	/* The AP will want to agree on block ack with the firmware, not with us. */
	if (knock) {
		WRITE_ONCE(s->knock, NULL);
	} else if (!eapol && mt7932_sta_wants_answer(fc) &&
		   !is_multicast_ether_addr(payload + 16)) {
		sta_traffic(s, ktime_get_ns(), (fc & 0xfc) == 0x88 ? payload[24] & 7 : 0);
	}
	mt7932_sta_pace_sent(&s->pace, ktime_get_ns());
	/* Nobody has to answer what goes to a group, apart from ARP and DHCP. */
	if (READ_ONCE(sta_listen_gap) && s->authorized && !knock &&
	    (!is_multicast_ether_addr(payload + 16) || is_broadcast_ether_addr(payload + 16)) &&
	    mt7932_sta_quiet_sent(&s->quiet, ktime_get_ns(),
				  !mt7932_sta_wants_answer(fc))) {
		s->silences++;
		s->listen_due = true;
		s->listen_ask = true;
		mod_delayed_work(system_percpu_wq, &s->gap_work, 0);
	}
	ret = 1;
	if (track) {
		put_unaligned_le16(fc, note);
		note[2] = pid;
		note[3] = eapol;
	}
unlock:
	spin_unlock(&m->data_lock);
out:
	spin_unlock_irqrestore(&m->response_lock, flags);
	if (ret == 1 && pid)
		sta_trace(s, 'D', fc & 0xfc, length, note, 4);
	if (old)
		ieee80211_free_txskb(s->hw, old);
	if (ret == 1 && !hold && !keep)
		ieee80211_free_txskb(s->hw, skb);
	return ret;
}

/* data_lock held: the chip has returned a buffer. */
void mt_sta_tx_token(struct mt7932 *m, unsigned int token, u16 tries,
		     struct sk_buff_head *done)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);

	if (!s || token >= ARRAY_SIZE(s->out))
		return;
	mt7932_sta_tried(&s->tried, tries, s->out_len[token]);
	if (mt7932_sta_never_tried(&s->tried, tries, jiffies)) {
		s->never = true;
		mod_delayed_work(system_percpu_wq, &s->late_work, 0);
	}
	mt7932_sta_hole_back(&s->hole, token, tries & BIT(15));
	mt7932_sta_out_back(&s->late, token);
	if (!s->out[token])
		return;
	__skb_queue_tail(done, s->out[token]);
	s->out[token] = NULL;
}

/* data_lock held: what a list of returned buffers has changed. */
void mt_sta_tx_back(struct mt7932 *m, unsigned int returned)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);

	if (s && returned)
		mt7932_sta_pace_back(&s->pace, returned,
				     s->tx_data - m->tx_released - s->late.lost,
				     min(READ_ONCE(sta_queue_ms), 100U), m->tx[0].count - 1,
				     ktime_get_ns());
}

/* Without a lock. mac80211 takes the frames off its airtime account, and learns the
 * rate from which it estimates the airtime of the next ones.
 */
void mt_sta_tx_sent(struct mt7932 *m, struct sk_buff_head *done)
{
	struct ieee80211_rate_status rate = { .try_count = 1 };
	struct mt7932_sta *s = smp_load_acquire(&m->sta);
	struct ieee80211_sta *sta;
	unsigned long flags;
	struct sk_buff *skb;

	if (skb_queue_empty(done))
		return;
	spin_lock_irqsave(&m->response_lock, flags);
	rate.rate_idx = s->data_rate;
	spin_unlock_irqrestore(&m->response_lock, flags);
	local_bh_disable();
	rcu_read_lock();
	sta = ieee80211_find_sta_by_ifaddr(s->hw, s->bssid, m->mac);
	while ((skb = __skb_dequeue(done))) {
		struct ieee80211_tx_status status = {
			.sta = sta,
			.skb = skb,
			.rates = &rate,
			.n_rates = rate.rate_idx.flags || rate.rate_idx.legacy,
		};

		ieee80211_tx_status_ext(s->hw, &status);
	}
	rcu_read_unlock();
	local_bh_enable();
}

/* The connection is over, nobody waits for the chip any more. Its buffers stay taken
 * until it returns them.
 */
static void sta_forget_out(struct mt7932_sta *s)
{
	struct sk_buff_head done;
	unsigned long flags;
	struct sk_buff *skb;
	unsigned int i;

	__skb_queue_head_init(&done);
	spin_lock_irqsave(&s->m->data_lock, flags);
	for (i = 0; i < ARRAY_SIZE(s->out); i++)
		if (s->out[i]) {
			__skb_queue_tail(&done, s->out[i]);
			s->out[i] = NULL;
		}
	/* Those taken back out of the ring never went to the chip. */
	for (i = 0; i < ARRAY_SIZE(s->out); i++)
		if (!s->m->data_token[i])
			mt7932_sta_out_back(&s->late, i);
	spin_unlock_irqrestore(&s->m->data_lock, flags);
	while ((skb = __skb_dequeue(&done)))
		ieee80211_free_txskb(s->hw, skb);
}

/* A queue can be waiting in mac80211 before the first dequeue. Check
 * actual demand in the data worker, never retain a TXQ pointer.
 */
static bool sta_txq_waiting(struct ieee80211_txq *txq)
{
	unsigned long frames;

	if (!txq)
		return false;
	ieee80211_txq_get_depth(txq, &frames, NULL);
	return frames != 0;
}

static bool sta_waiting(struct mt7932_sta *s)
{
	struct ieee80211_sta *sta;
	unsigned int tid;
	bool waiting;

	lockdep_assert_held(&s->m->response_lock);
	if (!skb_queue_empty(&s->data_q))
		return true;
	if (!s->vif)
		return false;
	rcu_read_lock();
	waiting = sta_txq_waiting(s->vif->txq);
	sta = ieee80211_find_sta(s->vif, s->bssid);
	if (sta)
		for (tid = 0; !waiting && tid < IEEE80211_NUM_TIDS; tid++)
			waiting = sta_txq_waiting(sta->txq[tid]);
	rcu_read_unlock();
	return waiting;
}

/* The timer only reschedules the dequeue worker. */
static void sta_stall_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(to_delayed_work(work), struct mt7932_sta, stall_work);
	struct mt7932 *m = s->m;
	unsigned long flags;

	spin_lock_irqsave(&m->response_lock, flags);
	if (s->stuck_ns && s->connected && mt_sta_tx_ok_locked(m))
		queue_work(system_dfl_wq, &s->data_work);
	else
		s->stuck_ns = 0;
	spin_unlock_irqrestore(&m->response_lock, flags);
}

/* Both locks held. No token is ever reclaimed on a timeout. */
static bool sta_stalled(struct mt7932_sta *s)
{
	struct mt7932 *m = s->m;
	struct mt7932_ring *q = &m->tx[0];
	u64 now;

	if (s->scanning || READ_ONCE(s->hold) || (s->absent && !s->quota) ||
	    (!q->queued && s->tx_data == m->tx_released)) {
		s->stuck_ns = 0;
		return false;
	}
	if (s->stuck_ns && delayed_work_pending(&s->stall_work))
		return false;

	now = ktime_get_ns();
	if (!s->stuck_ns) {
		s->stand_ns = now;
		s->stand_events = m->boot.events;
	} else {
		u16 tail = q->tail;

		mt_data_clean_locked(m);
		if (q->tail != tail)
			queue_work(system_dfl_wq, &s->data_work);
		if (s->stall_tail != q->tail || s->stall_released != m->tx_released) {
			s->stand_ns = now;
			s->stand_events = m->boot.events;
		} else if (now - s->stuck_ns >= STA_STALL_NS &&
			   (s->stand_events == m->boot.events ||
			    now - s->stand_ns >= STA_STAND_NS)) {
			/* AQL can keep a dead ring well below capacity. A new send
			 * behind it proves demand even if the TXQ is empty now.
			 */
			if (s->stall_queued && q->queued) {
				s->stuck_ns = 0;
				return s->tx_data != s->stall_sent || sta_waiting(s);
			}
			/* A retired descriptor with a late token is different.
			 * Leave it to late_work unless all credit is gone.
			 */
			if (s->stall_sent == s->tx_data) {
				s->stuck_ns = 0;
				if (s->tx_data - m->tx_released < q->count - 1 &&
				    memchr(m->data_live, 0, q->count))
					return false;
				return sta_waiting(s);
			}
		}
	}
	s->stall_queued = q->queued;
	s->stuck_ns = now;
	s->stall_released = m->tx_released;
	s->stall_tail = q->tail;
	s->stall_sent = s->tx_data;
	mod_delayed_work(system_dfl_wq, &s->stall_work, nsecs_to_jiffies(STA_STALL_NS) + 1);
	return false;
}

/* The end of a burst, or of the connection. A frame that isn't allowed any more
 * stays in the ring without a doorbell, the chip never sees it.
 */
static void sta_kick_locked(struct mt7932_sta *s, bool watch)
{
	struct mt7932 *m = s->m;
	bool stalled;

	lockdep_assert_held(&m->response_lock);
	if (!mt_sta_tx_ok_locked(m) || !s->connected || !m->data_ready)
		return;
	spin_lock(&m->data_lock);
	mt_data_kick_locked(m);
	stalled = watch && sta_stalled(s);
	spin_unlock(&m->data_lock);
	if (stalled) {
		s->stuck++;
		mt_sta_broken_locked(m, "TX0 stalled", -ETIMEDOUT);
	}
}

static void sta_kick(struct mt7932_sta *s)
{
	unsigned long flags;

	spin_lock_irqsave(&s->m->response_lock, flags);
	sta_kick_locked(s, true);
	spin_unlock_irqrestore(&s->m->response_lock, flags);
}

/* Nothing waits here and nothing is with the chip, apart from what it has lost. */
static bool sta_is_drained(struct mt7932_sta *s)
{
	unsigned long flags;
	bool none;

	spin_lock_irqsave(&s->m->response_lock, flags);
	spin_lock(&s->m->data_lock);
	none = skb_queue_empty(&s->data_q) && s->tx_data - s->m->tx_released == s->late.lost;
	spin_unlock(&s->m->data_lock);
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	return none;
}

/* mac80211 takes its leave of our AP. Everything else of this kind stays here. */
static bool sta_may_leave(struct mt7932_sta *s, struct ieee80211_tx_control *ctl,
			  const struct sk_buff *skb, bool injected)
{
	unsigned long flags;
	bool ok;

	ok = mt7932_sta_is_goodbye(skb->data, skb->len, s->m->mac, s->bssid, injected,
				   ctl->sta && ctl->sta->mfp);
	spin_lock_irqsave(&s->m->response_lock, flags);
	ok = ok && !s->closed && mt7932_sta_bye(&s->byes, s->peer && s->connected);
	if (!ok)
		s->bye_refused++;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	return ok;
}

static bool sta_tx_ok(struct mt7932_sta *s, struct ieee80211_tx_control *ctl,
		      struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	const struct ieee80211_hdr *hdr;
	u8 note[2] = {};

	if (skb_linearize(skb) || skb->len < 24)
		return false;
	hdr = (void *)skb->data;
	memcpy(note, skb->data, 2);
	if (ieee80211_is_deauth(hdr->frame_control) || ieee80211_is_disassoc(hdr->frame_control) ?
	    !sta_may_leave(s, ctl, skb, info->flags & IEEE80211_TX_CTL_INJECTED) :
	    !mt7932_sta_may_send(skb->data, skb->len, s->m->mac, s->bssid,
				 info->flags & IEEE80211_TX_CTL_INJECTED) ||
	    ((ieee80211_is_assoc_req(hdr->frame_control) ||
	      ieee80211_is_reassoc_req(hdr->frame_control)) &&
	     !mt7932_sta_ssid_ok(skb->data, skb->len, s->ssid, s->ssid_len))) {
		s->tx_filtered++;
		sta_trace(s, 'F', get_unaligned_le16(note) & 0xfc, skb->len, note, 2);
		return false;
	}
	if (READ_ONCE(s->closed)) {
		s->tx_closed++;
		return false;
	}
	return true;
}

/* Whether another frame would find a place. Asked before taking it from mac80211,
 * which sorts what still waits there.
 */
static bool sta_room(struct mt7932_sta *s)
{
	struct mt7932 *m = s->m;
	struct mt7932_ring *q = &m->tx[0];
	unsigned int most, out;
	unsigned long flags;
	bool room;

	spin_lock_irqsave(&m->response_lock, flags);
	spin_lock(&m->data_lock);
	most = clamp_t(u32, READ_ONCE(sta_depth), 1, q->count - 1);
	out = s->tx_data - m->tx_released;
	room = !READ_ONCE(s->hold) && (!s->absent || s->quota) && q->queued < q->count - 1 && out < q->count - 1;
	out -= s->late.lost;
	room = room && (READ_ONCE(sta_queue_ms) ? mt7932_sta_pace_room(&s->pace, out, most) :
						  out < most);
	spin_unlock(&m->data_lock);
	spin_unlock_irqrestore(&m->response_lock, flags);
	return room;
}

/* Runs once a second while the chip has buffers. mac80211 stops at a certain amount of
 * airtime on its way. A frame that the chip has lost would count there for good, so let
 * go of it. The buffer itself stays taken, the chip may still read it.
 */
static void sta_late_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(to_delayed_work(work), struct mt7932_sta, late_work);
	struct mt7932 *m = s->m;
	struct sk_buff_head done;
	unsigned int late, i;
	unsigned long flags;
	struct sk_buff *skb;
	bool more, stands, full;

	__skb_queue_head_init(&done);
	spin_lock_irqsave(&m->response_lock, flags);
	spin_lock(&m->data_lock);
	late = mt7932_sta_out_look(&s->late, m->data_token, jiffies);
	full = s->tx_data - m->tx_released >= m->tx[0].count - 1;
	stands = mt7932_sta_out_stands(&s->late, late, m->tx_released, full, jiffies);
	stands |= s->never;
	s->never = false;
	for (i = 0; late && i < ARRAY_SIZE(s->out); i++)
		if (s->out[i] && test_bit(i, s->late.late)) {
			__skb_queue_tail(&done, s->out[i]);
			s->out[i] = NULL;
		}
	more = s->up && !s->closed && (s->tx_data - m->tx_released != s->late.lost ||
			      (full && s->late.still));
	spin_unlock(&m->data_lock);
	if (late && !s->stuck++)
		dev_warn(&m->pdev->dev, "%u transmit buffers not returned for 3 s\n", late);
	/* During a scan the chip may keep them, it isn't on the channel. */
	if (stands && s->vif && s->authorized && !s->closed && !s->scanning) {
		s->standstills++;
		dev_warn(&m->pdev->dev, "the chip sends nothing any more, joining again\n");
		ieee80211_connection_loss(s->vif);
	}
	spin_unlock_irqrestore(&m->response_lock, flags);
	while ((skb = __skb_dequeue(&done)))
		ieee80211_free_txskb(s->hw, skb);
	if (late)
		queue_work(system_dfl_wq, &s->data_work);
	if (more)
		queue_delayed_work(system_percpu_wq, &s->late_work, HZ);
}

/* False when the ring took no more after all. */
static bool sta_take(struct mt7932_sta *s, struct ieee80211_txq *txq)
{
	struct ieee80211_tx_control ctl = { .sta = txq->sta };
	struct sk_buff *skb;
	int ret;

	while (sta_room(s) && (skb = ieee80211_tx_dequeue(s->hw, txq))) {
		if (!sta_tx_ok(s, &ctl, skb)) {
			ieee80211_free_txskb(s->hw, skb);
			continue;
		}
		ret = sta_send_data(s, skb);
		if (!ret) {
			/* Something else took the place. It goes first next time. */
			skb_queue_head(&s->data_q, skb);
			return false;
		}
		if (ret < 0) {
			s->tx_closed++;
			ieee80211_free_txskb(s->hw, skb);
		}
	}
	return true;
}

/* Voice doesn't wait for room here, and the frames of a handshake go with it: the last
 * one has to be out of mac80211's queue before the key that it needs is taken away.
 */
static void sta_take_voice(struct mt7932_sta *s)
{
	struct ieee80211_sta *sta;

	local_bh_disable();
	rcu_read_lock();
	sta = ieee80211_find_sta_by_ifaddr(s->hw, s->bssid, s->m->mac);
	if (sta)
		ieee80211_handle_wake_tx_queue(s->hw, sta->txq[7]);
	rcu_read_unlock();
	local_bh_enable();
}

/* Video before best effort and background, as long as mac80211's limits and the
 * chip have room. A returned buffer or a new frame starts this again.
 */
static void sta_take_all(struct mt7932_sta *s)
{
	struct ieee80211_txq *txq;
	bool more = true;
	unsigned int ac;

	for (ac = IEEE80211_AC_VI; more && ac < IEEE80211_NUM_ACS; ac++) {
		local_bh_disable();
		rcu_read_lock();
		ieee80211_txq_schedule_start(s->hw, ac);
		while (more && sta_room(s) && (txq = ieee80211_next_txq(s->hw, ac))) {
			more = sta_take(s, txq);
			ieee80211_return_txq(s->hw, txq, false);
		}
		ieee80211_txq_schedule_end(s->hw, ac);
		rcu_read_unlock();
		local_bh_enable();
	}
}

static void sta_wake_tx_queue(struct ieee80211_hw *hw, struct ieee80211_txq *txq)
{
	struct mt7932_sta *s = hw->priv;

	if (txq->ac == IEEE80211_AC_VO)
		ieee80211_handle_wake_tx_queue(hw, txq);
	else
		queue_work(system_dfl_wq, &s->data_work);
}

/* With the wiphy lock, so after mac80211 has put the new key in its place. */
static void sta_unhold(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct mt7932_sta *s = container_of(work, struct mt7932_sta, unhold_work);
	bool held = READ_ONCE(s->hold);

	WRITE_ONCE(s->hold, false);
	queue_work(system_dfl_wq, &s->data_work);
	if (held) {
		mod_delayed_work(system_percpu_wq, &s->watch_work, 0);
		mod_delayed_work(system_percpu_wq, &s->gap_work, 0);
	}
}

static void sta_data_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(work, struct mt7932_sta, data_work);
	struct sk_buff *skb;
	int ret;

	if (!READ_ONCE(s->hold))
		sta_take_voice(s);
	while ((skb = skb_dequeue(&s->data_q))) {
		ret = sta_send_data(s, skb);
		if (!ret) {
			/* A free or presence event schedules this work again. */
			skb_queue_head(&s->data_q, skb);
			break;
		}
		if (ret < 0) {
			s->tx_closed++;
			ieee80211_free_txskb(s->hw, skb);
		}
	}
	if (!skb)
		sta_take_all(s);
	sta_kick(s);
	if (sta_is_drained(s))
		complete(&s->drained);
	else if (READ_ONCE(s->up))
		queue_delayed_work(system_percpu_wq, &s->late_work, HZ);
	if (skb_queue_len(&s->data_q) < STA_QUEUE / 2)
		ieee80211_wake_queues(s->hw);
}

/* The chip encrypts when it sends. A frame that still waits when its key goes, first
 * of all the last one of the handshake for the new key, never reaches the AP. The AP
 * then repeats its own with the old key, which the chip can't read any more.
 * mac80211 sends nothing with the old key from here on, it drops what is taken from its
 * queues. So leave that there until the new key is in, or the next connection begins.
 */
static bool sta_drain(struct mt7932_sta *s, unsigned int ms)
{
	unsigned long left = msecs_to_jiffies(ms);

	/* The two timers queue their own frames under command_mutex.
	 * Wait for earlier probes before starting the drain.
	 */
	mutex_lock(&s->m->command_mutex);
	WRITE_ONCE(s->hold, true);
	mutex_unlock(&s->m->command_mutex);
	flush_work(&s->data_work);
	while (left && !READ_ONCE(s->closed)) {
		reinit_completion(&s->drained);
		queue_work(system_dfl_wq, &s->data_work);
		/* A presence event can start the worker again after a flush.
		 * Only the worker knows when it holds no dequeued frame.
		 */
		left = wait_for_completion_timeout(&s->drained, left);
		if (left && sta_is_drained(s))
			return true;
	}
	return READ_ONCE(s->closed);
}

/* Allow for the partial tick at submission. Keep at least 50 ms between requests. */
#define STA_BAR_GAP	(msecs_to_jiffies(50) + 1)

/* One request at a time, and only to the AP of this connection. */
static void sta_bar_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(to_delayed_work(work), struct mt7932_sta, bar_work);
	struct mt7932 *m = s->m;
	u8 frame[MT7932_STA_BAR_LEN], note[4] = {};
	unsigned long flags, now = jiffies;
	int tid = -1, ret;
	u16 start = 0;
	bool more;

	/* A buffer can come back while the preceding invocation waits in
	 * mt_submit_frame(). The interrupt then queues us with the old
	 * deadline. Recheck before consuming a hole.
	 */
	if (time_before(now, s->bar_next)) {
		schedule_delayed_work(&s->bar_work, s->bar_next - now);
		return;
	}

	mutex_lock(&m->command_mutex);
	spin_lock_irqsave(&m->response_lock, flags);
	spin_lock(&m->data_lock);
	/* Not during a scan, the radio may be on another channel. */
	if (READ_ONCE(sta_bar) && s->peer && s->connected && s->authorized && !s->closed &&
	    !s->scanning)
		tid = mt7932_sta_hole_due(&s->hole, &start);
	more = s->hole.open;
	spin_unlock(&m->data_lock);
	spin_unlock_irqrestore(&m->response_lock, flags);
	if (tid >= 0) {
		mt7932_sta_build_bar(frame, m->mac, s->bssid, tid, start, s->slot.wtbl);
		ret = mt_submit_frame(m, frame, sizeof(frame));
		if (ret)
			s->bar_errors++;
		else
			s->bars++;
		WRITE_ONCE(s->bar_next, jiffies + STA_BAR_GAP);
		put_unaligned_le16(start, note);
		note[2] = tid;
		note[3] = -ret;
		sta_trace(s, 'B', 0x84, sizeof(frame), note, 4);
	}
	mutex_unlock(&m->command_mutex);
	if (tid >= 0 && more)
		schedule_delayed_work(&s->bar_work, STA_BAR_GAP);
}

/* When a connection is left right after an upload, the chip can fail to widen any later
 * one, and sends 20 MHz wide at 80 MHz APs until the driver is loaded again. It didn't
 * after a second without data. mac80211 has stopped its queues by now.
 */
static void sta_quiet_before_leaving(struct mt7932_sta *s)
{
	u64 span = (u64)min(READ_ONCE(sta_leave_ms), 1000U) * NSEC_PER_MSEC, left;

	left = span ? mt7932_sta_left(READ_ONCE(s->active), span, ktime_get_ns()) : 0;
	if (!left || READ_ONCE(s->closed))
		return;
	s->waits++;
	msleep(div_u64(left, NSEC_PER_MSEC) + 1);
}

/* mac80211 forgets the AP and its keys right after the goodbye. Let it go out first,
 * for a short while, the AP may be gone.
 */
static void sta_flush(struct ieee80211_hw *hw, struct ieee80211_vif *vif, u32 queues, bool drop)
{
	struct mt7932_sta *s = hw->priv;
	unsigned long flags;
	bool wait;

	if (drop) {
		/* Finish what the chip has while the peer and keys exist. An AP
		 * that is gone doesn't answer, so not for long.
		 */
		ieee80211_purge_tx_queue(hw, &s->data_q);
		flush_work(&s->data_work);
		if (READ_ONCE(s->authorized)) {
			if (!sta_drain(s, STA_BYE_MS))
				s->leave_late++;
			sta_quiet_before_leaving(s);
		}
		ieee80211_wake_queues(hw);	/* what had filled ours is gone */
		return;
	}
	flush_work(&s->mgmt_work);
	spin_lock_irqsave(&s->m->response_lock, flags);
	wait = s->bye_pid && !s->closed;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	wait = wait && !wait_for_completion_timeout(&s->bye_done, msecs_to_jiffies(STA_BYE_MS));
	s->bye_late += wait;
	spin_lock_irqsave(&s->m->response_lock, flags);
	/* The report still counts until the AP is forgotten. */
	s->bye_left = s->bye_pid && s->bye_secret;
	if (!s->bye_left)
		s->bye_pid = 0;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
}

/* What doesn't wait in one of mac80211's queues: management and null frames. */
static void sta_tx(struct ieee80211_hw *hw, struct ieee80211_tx_control *ctl,
		   struct sk_buff *skb)
{
	const struct ieee80211_hdr *hdr;
	struct mt7932_sta *s = hw->priv;

	if (!sta_tx_ok(s, ctl, skb)) {
		ieee80211_free_txskb(hw, skb);
		return;
	}
	hdr = (void *)skb->data;
	if (ieee80211_is_data(hdr->frame_control)) {
		skb_queue_tail(&s->data_q, skb);
		if (skb_queue_len(&s->data_q) >= STA_QUEUE)
			ieee80211_stop_queues(hw);
		queue_work(system_dfl_wq, &s->data_work);
	} else {
		skb_queue_tail(&s->mgmt_q, skb);
		queue_work(system_highpri_wq, &s->mgmt_work);
	}
}

static int sta_start(struct ieee80211_hw *hw)
{
	struct mt7932_sta *s = hw->priv;

	struct mt7932 *m = s->m;
	bool ok;

	/* Right after the driver was loaded the country is often still on its way. The
	 * interface comes up all the same, see mt_sta_settled().
	 */
	ok = mt_rf_allowed(m) || (READ_ONCE(m->reg_pending) && !READ_ONCE(m->stopping) &&
				  !READ_ONCE(m->policy_failed) && !READ_ONCE(m->link_failed) &&
				  !READ_ONCE(m->hif_suspended));
	ok = READ_ONCE(s->gone) || (ok && !READ_ONCE(s->closed));
	if (!ok)
		return -EAGAIN;
	napi_enable(&s->napi);
	return 0;
}

static void sta_stop(struct ieee80211_hw *hw, bool suspend)
{
	struct mt7932_sta *s = hw->priv;
	struct sk_buff *skb;
	unsigned long flags;
	unsigned int i;

	napi_disable(&s->napi);
	while ((skb = skb_dequeue(&s->rx_q))) {
		s->rx_out++;
		dev_kfree_skb(skb);
	}
	cancel_work_sync(&s->mgmt_work);
	spin_lock_irqsave(&s->m->response_lock, flags);
	s->stuck_ns = 0;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	/* The interface is down, sta_remove() has seen to that. Nothing starts them again. */
	cancel_delayed_work_sync(&s->scan_work);
	cancel_delayed_work_sync(&s->gap_work);
	cancel_delayed_work_sync(&s->watch_work);
	cancel_delayed_work_sync(&s->bar_work);
	cancel_delayed_work_sync(&s->stall_work);
	cancel_work_sync(&s->data_work);
	/* These two queue each other. */
	cancel_delayed_work_sync(&s->late_work);
	cancel_work_sync(&s->data_work);
	WRITE_ONCE(s->hold, false);
	ieee80211_purge_tx_queue(hw, &s->mgmt_q);
	ieee80211_purge_tx_queue(hw, &s->data_q);
	ieee80211_wake_queues(hw);
	sta_forget_out(s);
	for (i = 0; i < ARRAY_SIZE(s->track); i++) {
		spin_lock_irqsave(&s->m->response_lock, flags);
		skb = s->track[i];
		s->track[i] = NULL;
		spin_unlock_irqrestore(&s->m->response_lock, flags);
		if (skb)
			ieee80211_free_txskb(hw, skb);
	}
}

/* Silence on the air says nothing about the MCU. Only check it when
 * firmware events have stopped. Keep the boot sequence history intact.
 */
static void sta_health_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(to_delayed_work(work), struct mt7932_sta, health_work);
	struct mt7932 *m = s->m;
	unsigned long flags;
	bool live, ask;

	mutex_lock(&m->command_mutex);
	spin_lock_irqsave(&m->response_lock, flags);
	live = s->up && !s->closed && !s->fault;
	ask = live && s->last_events == m->boot.events && m->boot.ec == 2 &&
	      !m->cal_state.active && sta_country_ok(m);
	s->last_events = m->boot.events;
	spin_unlock_irqrestore(&m->response_lock, flags);

	/* A timeout is handled by the same path as any other command.
	 * An RX record awaiting service is not evidence of a dead chip.
	 */
	if (ask)
		mt_request(m, 0x8a, true, false, true, NULL, 0);
	if (live)
		mod_delayed_work(system_freezable_wq, &s->health_work,
				 msecs_to_jiffies(MT7932_STA_WAIT_MS));
	mutex_unlock(&m->command_mutex);
}

static void sta_set_listen(struct mt7932_sta *s, bool on);

/* command_mutex held. The channel that user space chose for the monitor interface. */
static int sta_mon_tune(struct mt7932_sta *s)
{
	const struct cfg80211_chan_def *def = &s->hw->conf.chandef;
	struct mt7932 *m = s->m;
	struct mt7932_sta_chan c;
	unsigned long flags;

	sta_set_listen(s, false);
	if (!def->chan)
		return 0;
	if (!mt7932_sta_chan_of(def->chan, &c) || cfg80211_chandef_get_width(def) > sta_width)
		return -EINVAL;
	spin_lock_irqsave(&m->response_lock, flags);
	s->chan = c;
	s->sband = c.band == 1 ? &m->band2 : &m->band5;
	s->width = max(cfg80211_chandef_get_width(def), 20);
	spin_unlock_irqrestore(&m->response_lock, flags);
	/* While a country is being loaded mt_sta_settled() does the rest. */
	if (!m->bss_active || !mt_rf_allowed(m))
		return 0;
	sta_set_listen(s, true);
	return s->listening ? 0 : -EIO;
}

/* command_mutex held, and the country is loaded. */
static int sta_activate(struct mt7932_sta *s)
{
	struct mt7932 *m = s->m;
	unsigned long flags;
	u8 body[12];
	int ret;

	mt7932_sta_build_active(body, m->mac, true);
	ret = sta_request(s, 0x11, body, sizeof(body));
	if (ret)
		return ret;
	spin_lock_irqsave(&m->response_lock, flags);
	m->bss_active = true;
	s->generation = m->reg_generation;
	s->up = true;
	spin_unlock_irqrestore(&m->response_lock, flags);
	return 0;
}

/* command_mutex held. A country has been loaded, maybe the first one, and the interface
 * was up before it.
 */
void mt_sta_settled(struct mt7932 *m)
{
	struct mt7932_sta *s = m->sta;

	if (!s || s->gone || !mt_rf_allowed(m) || (!s->vif && !s->mon))
		return;
	if (!m->bss_active && sta_activate(s))
		dev_warn(&m->pdev->dev, "interface not started\n");
	if (s->mon)
		sta_mon_tune(s);
}

static int sta_add(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	bool mon = vif->type == NL80211_IFTYPE_MONITOR;
	struct mt7932_sta *s = hw->priv;
	struct mt7932 *m = s->m;
	unsigned long flags;
	int ret = 0;

	if (!mon && (vif->type != NL80211_IFTYPE_STATION || !is_valid_ether_addr(vif->addr)))
		return -EOPNOTSUPP;
	/* No command and no second off switch for a radio that is gone. */
	if (READ_ONCE(s->gone))
		return 0;
	mutex_lock(&m->command_mutex);
	/* Either it connects or it listens: there is one radio, on one channel. */
	if (s->vif || s->mon) {
		ret = -EBUSY;
		goto out;
	}
	/* NetworkManager and others choose an address of their own, for a scan or a network.
	 * It holds from here on, for the interface in the chip and for what may be sent.
	 */
	if (!mon && !ether_addr_equal(vif->addr, m->mac)) {
		if (m->bss_active) {
			ret = -EBUSY;
			goto out;
		}
		spin_lock_irqsave(&m->response_lock, flags);
		ether_addr_copy(m->mac, vif->addr);
		spin_unlock_irqrestore(&m->response_lock, flags);
	}
	if (mt_rf_allowed(m)) {
		ret = sta_activate(s);
		if (ret)
			goto out;
	}
	spin_lock_irqsave(&m->response_lock, flags);
	if (mon)
		s->mon = vif;
	else
		s->vif = vif;
	WRITE_ONCE(m->interface_up, true);
	s->last_events = m->boot.events;
	mod_delayed_work(system_freezable_wq, &s->health_work,
			 msecs_to_jiffies(MT7932_STA_WAIT_MS));
	spin_unlock_irqrestore(&m->response_lock, flags);
out:
	mutex_unlock(&m->command_mutex);
	return ret;
}

static void sta_release_channel(struct mt7932_sta *s);

static void sta_remove(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	struct mt7932_sta *s = hw->priv;
	struct mt7932 *m = s->m;
	unsigned long flags;
	u8 body[12];

	cancel_delayed_work_sync(&s->health_work);
	wiphy_work_cancel(hw->wiphy, &s->unhold_work);
	mutex_lock(&m->command_mutex);
	if (s->mon)
		sta_set_listen(s, false);
	spin_lock_irqsave(&m->response_lock, flags);
	s->up = false;
	s->vif = NULL;
	s->mon = NULL;
	s->connected = false;
	WRITE_ONCE(m->interface_up, false);
	spin_unlock_irqrestore(&m->response_lock, flags);
	sta_release_channel(s);
	mt7932_sta_build_active(body, m->mac, false);
	if (m->bss_active && !sta_request(s, 0x11, body, sizeof(body)))
		m->bss_active = false;
	mutex_unlock(&m->command_mutex);
}

static int sta_config(struct ieee80211_hw *hw, int radio_idx, u32 changed)
{
	struct mt7932_sta *s = hw->priv;
	int ret = 0;

	/* For a connection the channel is requested by name when mac80211 is about to send. */
	if (!(changed & IEEE80211_CONF_CHANGE_CHANNEL))
		return 0;
	mutex_lock(&s->m->command_mutex);
	if (s->mon && !s->gone)
		ret = sta_mon_tune(s);
	mutex_unlock(&s->m->command_mutex);
	return ret;
}

static void sta_filter(struct ieee80211_hw *hw, unsigned int changed,
		       unsigned int *total, u64 multicast)
{
	*total &= FIF_ALLMULTI | FIF_BCN_PRBRESP_PROMISC;
}

/* command_mutex held */
static void sta_release_channel(struct mt7932_sta *s)
{
	unsigned long flags;
	u8 body[24];
	bool held;

	spin_lock_irqsave(&s->m->response_lock, flags);
	held = s->asked;
	s->asked = false;
	s->witness = false;
	s->grant_end = 0;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	if (!held)
		return;
	mt7932_sta_build_channel(body, &s->chan, s->token, true, 0);
	sta_request(s, 0x1c, body, sizeof(body));
}

/* command_mutex held, so the interface stays. Is the AP still there? A null frame like
 * mac80211's own. ieee80211_beacon_loss() would send one too, but first tells user space
 * of a loss, and with power save that would be every few seconds of a quiet connection.
 * It follows when nothing acknowledges this one.
 */
static void sta_ask(struct mt7932_sta *s)
{
	struct sk_buff *skb = NULL;
	unsigned long flags;

	lockdep_assert_held(&s->m->command_mutex);
	spin_lock_irqsave(&s->m->response_lock, flags);
	s->probe_ns = ktime_get_ns();
	s->questions++;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	if (s->vif)
		skb = ieee80211_nullfunc_get(s->hw, s->vif, -1, true);
	if (skb) {
		skb->priority = 7;
		skb_set_queue_mapping(skb, IEEE80211_AC_VO);
		local_bh_disable();
		rcu_read_lock();
		if (ieee80211_tx_prepare_skb(s->hw, s->vif, skb, s->sband->band, NULL)) {
			skb_queue_tail(&s->data_q, skb);
			queue_work(system_dfl_wq, &s->data_work);
		}
		rcu_read_unlock();
		local_bh_enable();
	}
	mod_delayed_work(system_percpu_wq, &s->watch_work, msecs_to_jiffies(STA_ASK_MS));
}

/* command_mutex held, and we listen. Does the AP still know us? Its chip may keep null
 * frames to itself and acknowledges anybody. Data from a station that isn't associated
 * has to be answered with a goodbye. So a data frame that nobody has a use for: an
 * 802.2 test to the AP itself. One that knows us has no need to answer, and silence
 * means that all is well.
 */
static void sta_knock(struct mt7932_sta *s)
{
	static const u8 test[] = { 0x00, 0x00, 0xf3 };	/* to and from no SAP, TEST, poll */
	struct ieee80211_vif *vif = s->vif;
	struct ieee80211_qos_hdr *hdr;
	unsigned int length;
	struct sk_buff *skb;

	lockdep_assert_held(&s->m->command_mutex);
	if (!vif)
		return;
	length = vif->bss_conf.qos ? sizeof(*hdr) : sizeof(struct ieee80211_hdr_3addr);
	/* With room for the header and the sum of a cipher. */
	skb = dev_alloc_skb(s->hw->extra_tx_headroom + 16 + length + sizeof(test) + 32);
	if (!skb)
		return;
	skb_reserve(skb, s->hw->extra_tx_headroom + 16);
	hdr = skb_put_zero(skb, length);
	hdr->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_FCTL_TODS |
					 (vif->bss_conf.qos ? IEEE80211_STYPE_QOS_DATA : 0));
	ether_addr_copy(hdr->addr1, s->bssid);
	ether_addr_copy(hdr->addr2, vif->addr);
	ether_addr_copy(hdr->addr3, s->bssid);
	if (vif->bss_conf.qos)
		hdr->qos_ctrl = cpu_to_le16(7);
	skb_put_data(skb, test, sizeof(test));
	skb->protocol = htons(ETH_P_802_2);
	skb->priority = 7;
	skb_set_queue_mapping(skb, IEEE80211_AC_VO);
	local_bh_disable();
	rcu_read_lock();
	if (ieee80211_tx_prepare_skb(s->hw, vif, skb, s->sband->band, NULL)) {
		WRITE_ONCE(s->knock, skb);
		s->knocks++;
		skb_queue_tail(&s->data_q, skb);
		queue_work(system_dfl_wq, &s->data_work);
	}
	rcu_read_unlock();
	local_bh_enable();
}

/* Runs while the firmware watches the beacons or a question is open, and ends by itself.
 * mac80211 asks once more, and gives the connection up when that isn't acknowledged.
 */
static void sta_watch_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(to_delayed_work(work), struct mt7932_sta, watch_work);
	struct mt7932 *m = s->m;
	bool live, ask = false;
	unsigned long flags;
	u64 left = 0, now;

	mutex_lock(&m->command_mutex);
	if (READ_ONCE(s->hold)) {
		mutex_unlock(&m->command_mutex);
		return;
	}
	spin_lock_irqsave(&m->response_lock, flags);
	now = ktime_get_ns();
	if (READ_ONCE(s->last_heard) >= s->probe_ns)
		s->probe_ns = 0;
	live = s->connected && !s->closed && s->vif && (READ_ONCE(s->pm_linked) || s->probe_ns);
	if (live && s->probe_ns) {
		left = (u64)STA_ASK_MS * NSEC_PER_MSEC;
		if (now - s->probe_ns >= left) {
			s->probe_ns = 0;
			s->unanswered++;
			ieee80211_beacon_loss(s->vif);
			left = MT7932_STA_WATCH_NS;
		} else {
			left -= now - s->probe_ns;
		}
	} else if (live) {
		left = mt7932_sta_watch_left(READ_ONCE(s->last_heard), now);
		if (!left) {
			/* Not from another channel. */
			ask = !s->scanning;
			left = NSEC_PER_SEC;
		}
	}
	spin_unlock_irqrestore(&m->response_lock, flags);
	if (ask)
		sta_ask(s);
	else if (live)
		schedule_delayed_work(&s->watch_work, nsecs_to_jiffies(left) + 1);
	mutex_unlock(&m->command_mutex);
}

/* command_mutex held. Have the firmware watch the beacons and keep them, as
 * mt7615_mac_set_beacon_filter() does. It needs to know how often the AP announces
 * what it holds, which a beacon may say only after the association. Not before the
 * handshake is over, and not while the driver listens.
 *
 * The radio doesn't sleep between the beacons. The firmware does that for connections
 * that it made itself, so there is no power save to offer to mac80211.
 */
static void sta_filter_beacons(struct mt7932_sta *s)
{
	const struct ieee80211_bss_conf *conf;
	u8 body[12];

	if (s->pm_linked || s->listening || !s->connected || !s->authorized || !s->vif)
		return;
	conf = &s->vif->bss_conf;
	if (!conf->dtim_period)
		return;
	mt7932_sta_build_pm(body, s->aid & 0x3fff, conf->beacon_int, conf->dtim_period);
	if (sta_request(s, 0x16, body, sizeof(body))) {
		dev_warn(&s->m->pdev->dev, "beacon filter refused\n");
		return;
	}
	s->pm_linked = true;
	/* Without this mac80211 would miss the beacons every second and wake the
	 * radio with its questions.
	 */
	s->vif->driver_flags |= IEEE80211_VIF_BEACON_FILTER;
	mod_delayed_work(system_percpu_wq, &s->watch_work, nsecs_to_jiffies(MT7932_STA_WATCH_NS));
	sta_trace(s, 'Z', conf->dtim_period, 0, NULL, 0);
}

/* command_mutex held. The firmware refuses scans while it listens. */
static void sta_set_listen(struct mt7932_sta *s, bool on)
{
	const struct cfg80211_chan_def *def = s->vif ? &s->vif->bss_conf.chanreq.oper :
					      s->mon ? &s->hw->conf.chandef : NULL;
	struct mt7932_sta_wide wide;
	u8 body[16];

	if (on == s->listening)
		return;
	mt7932_sta_build_listen(body, &s->chan, on);
	/* It tunes, so it has to name the width of the connection. */
	if (def) {
		wide = mt7932_sta_wide(def, sta_width, s->chan.primary);
		mt7932_sta_listen_wide(body, &wide);
	}
	if (!sta_request(s, 0xfc, body, sizeof(body)))
		WRITE_ONCE(s->listening, on);
	sta_filter_beacons(s);
}

static void sta_pn_restart(struct mt7932_sta *s)
{
	unsigned long flags;

	spin_lock_irqsave(&s->m->response_lock, flags);
	mt7932_sta_pn_restart(&s->pn);
	mt7932_sta_quiet_heard(&s->quiet);
	spin_unlock_irqrestore(&s->m->response_lock, flags);
}

/* Listen for a while when the firmware seems to have kept a frame of the AP, or
 * the AP doesn't answer any more. One work item for both ends of that time, it
 * always finds out by itself what is due and when to come back.
 */
static void sta_gap_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(to_delayed_work(work), struct mt7932_sta, gap_work);
	struct mt7932 *m = s->m;
	unsigned long flags;
	u64 now, wait, proof, idle = ~0ULL, check = ~0ULL, again = 0;
	bool live, ask, ask_now = false;

	mutex_lock(&m->command_mutex);
	if (READ_ONCE(s->hold)) {
		mutex_unlock(&m->command_mutex);
		return;
	}
	spin_lock_irqsave(&m->response_lock, flags);
	now = ktime_get_ns();
	live = s->connected && s->authorized && !s->closed;
	/* Nothing on an idle connection tells of a key frame that the firmware kept. */
	if (live && READ_ONCE(sta_listen_gap) && READ_ONCE(sta_listen_idle)) {
		idle = mt7932_sta_listen_left(READ_ONCE(s->active), &s->run,
					      READ_ONCE(s->back), s->back_action, s->key_until,
					      READ_ONCE(sta_listen_busy), now, &again);
		if (!idle && !s->listen_idle && (!s->listen_until || now >= s->listen_until)) {
			WRITE_ONCE(s->listen_idle, true);
			s->idles++;
			/* A time to listen that ends now simply goes on. */
			s->listen_until = s->listen_until && s->listening ? ~0ULL : 0;
			s->listen_due = !s->listen_until;
			s->listen_ask = false;
		}
	}
	if (s->listen_idle && idle) {	/* traffic, or switched off */
		WRITE_ONCE(s->listen_idle, false);
		s->listen_due = false;
		if (s->listen_until)
			s->listen_until = now;
	}
	wait = mt7932_sta_pn_wait(&s->pn, now);
	if (!wait) {
		s->gaps++;
		s->listen_due = true;
		s->listen_ask = false;
		WRITE_ONCE(s->proof_listen, false);
		/* A key frame needs the long time, even if we listen already. */
		if (s->listen_until && !s->listen_idle)
			s->listen_until = now + (u64)STA_LISTEN_GAP_MS * NSEC_PER_MSEC;
	}
	/* mac80211 repeats an association request after 100 ms. An AP that was only
	 * slow takes the second one for a new start, after we are done with the first:
	 * it forgets the keys, asks for a new handshake and gives us up after 4 s. The
	 * firmware keeps all of that unless we listen.
	 */
	if (s->proof_by && now >= s->proof_by) {
		s->proof_by = 0;
		if (!READ_ONCE(s->proved)) {
			s->unproved++;
			s->listen_due = true;
			s->listen_ask = false;
			WRITE_ONCE(s->proof_listen, true);
			if (s->listen_until && !s->listen_idle)
				s->listen_until = now + (u64)STA_LISTEN_GAP_MS * NSEC_PER_MSEC;
		}
	}
	/* It was only quiet. Listening takes the block ack frames away from the firmware,
	 * and a load that starts now would suffer.
	 */
	if (s->proof_listen && (READ_ONCE(s->proved) || !live)) {
		WRITE_ONCE(s->proof_listen, false);
		if (!s->listen_idle) {
			s->listen_due = false;
			if (s->listen_until)
				s->listen_until = now;
		}
	}
	if (live && READ_ONCE(sta_listen_gap)) {
		check = mt7932_sta_left(READ_ONCE(s->known), MT7932_STA_KNOWN_NS, now);
		if (!check && !s->listen_due && (!s->listen_until || s->listen_idle)) {
			s->checks++;
			WRITE_ONCE(s->known, now);
			check = MT7932_STA_KNOWN_NS;
			ask_now = s->listening;
			s->listen_due = !ask_now;
			s->listen_ask = !ask_now;
		}
	}
	proof = s->proof_by;
	ask = s->listen_ask;
	spin_unlock_irqrestore(&m->response_lock, flags);
	if (!live) {
		s->listen_due = false;
		s->listen_ask = false;
		s->listen_until = 0;
		WRITE_ONCE(s->listen_idle, false);
		goto out;
	}
	if (s->listen_until && now >= s->listen_until) {
		s->listen_until = 0;
		WRITE_ONCE(s->proof_listen, false);
		s->relisten = false;	/* a scan may have noted it */
		sta_set_listen(s, false);
		sta_pn_restart(s);
	} else if (s->listen_due && !s->listen_until) {
		if (!s->scanning)
			sta_set_listen(s, true);
		if (s->listening) {
			s->listen_due = false;
			s->listen_ask = false;
			s->listen_until = s->listen_idle ? ~0ULL :
				now + (u64)(ask ? STA_LISTEN_ASK_MS :
						  STA_LISTEN_GAP_MS) * NSEC_PER_MSEC;
			sta_pn_restart(s);
			/* First let the chip begin to listen, and an earlier null
			 * frame get its answer.
			 */
			if (ask) {
				msleep(30);
				sta_ask(s);
				sta_knock(s);
			}
		}
	} else {
		s->listen_due = false;
		if (ask_now)
			sta_knock(s);
	}
	if (s->listen_until)
		wait = s->listen_until == ~0ULL ? ~0ULL : s->listen_until - now;
	else if (s->listen_due)		/* refused or a scan, soon again */
		wait = STA_LISTEN_RETRY_MS * NSEC_PER_MSEC;
	if (proof && (!wait || proof - now < wait))
		wait = proof - now;
	/* Never leave an idle connection alone without either listening or coming back soon. */
	if (!s->listen_idle && idle != ~0ULL)
		wait = min(wait ?: ~0ULL, max(idle, (u64)STA_LISTEN_RETRY_MS * NSEC_PER_MSEC));
	wait = min(wait ?: ~0ULL, max(check, (u64)STA_LISTEN_RETRY_MS * NSEC_PER_MSEC));
	if (again)
		wait = min(wait, again);
	if (wait && wait != ~0ULL)
		schedule_delayed_work(&s->gap_work, nsecs_to_jiffies(wait) + 1);
out:
	mutex_unlock(&m->command_mutex);
}

/* command_mutex held. The firmware keeps the AP's answers to a login, only
 * listening brings them.
 */
static void sta_listen_for_join(struct mt7932_sta *s)
{
	if (!READ_ONCE(sta_listen) || s->connected || s->listening)
		return;
	sta_set_listen(s, true);
	/* Let the first copies arrive before the first frame goes out. */
	msleep(30);
}

/* The name that the AP goes by. mac80211 tells it only after the association. */
static void sta_name(struct mt7932_sta *s, struct ieee80211_channel *channel, const u8 *bssid)
{
	const struct element *name;
	struct cfg80211_bss *bss;

	s->ssid_len = 0;
	bss = cfg80211_get_bss(s->m->wiphy, channel, bssid, NULL, 0, IEEE80211_BSS_TYPE_ESS,
			       IEEE80211_PRIVACY_ANY);
	if (!bss)
		return;
	rcu_read_lock();
	name = ieee80211_bss_get_elem(bss, WLAN_EID_SSID);
	if (name && name->datalen <= sizeof(s->ssid)) {
		memcpy(s->ssid, name->data, name->datalen);
		s->ssid_len = name->datalen;
	}
	rcu_read_unlock();
	cfg80211_put_bss(s->m->wiphy, bss);
}

/* command_mutex held. Go to the AP that mac80211 wants, on the channel where it was
 * found, if the country lets us start there and there is no connection. The next
 * transmission needs a grant for it first, or a beacon of this AP heard there.
 */
static bool sta_use_ap(struct mt7932_sta *s, const u8 *bssid,
		       const struct cfg80211_chan_def *def)
{
	struct mt7932 *m = s->m;
	struct mt7932_sta_chan c;
	unsigned long flags;
	bool same, ok;

	if (!def->chan || !mt7932_sta_chan_of(def->chan, &c) || !is_valid_ether_addr(bssid))
		return false;
	same = c.freq == s->chan.freq && ether_addr_equal(bssid, s->bssid);
	if (s->connected)
		return same;
	if (!same) {
		sta_set_listen(s, false);
		sta_release_channel(s);
	}
	sta_name(s, def->chan, bssid);
	spin_lock_irqsave(&m->response_lock, flags);
	s->chan = c;
	s->sband = c.band == 1 ? &m->band2 : &m->band5;
	s->width = min_t(unsigned int, cfg80211_chandef_get_width(def), sta_width);
	ether_addr_copy(s->bssid, bssid);
	if (!same) {
		WRITE_ONCE(s->last_beacon, 0);
		WRITE_ONCE(s->last_heard, 0);
	}
	/* The country can have changed since the interface came up. */
	s->generation = m->reg_generation;
	ok = mt_sta_policy_ok_locked(m);
	spin_unlock_irqrestore(&m->response_lock, flags);
	if (!same)
		sta_trace(s, 'N', c.primary, ok, NULL, 0);
	return ok;
}

static void sta_prepare_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			   struct ieee80211_prep_tx_info *info)
{
	const struct cfg80211_chan_def *def = &vif->bss_conf.chanreq.oper;
	struct mt7932_sta *s = hw->priv;
	struct mt7932 *m = s->m;
	unsigned long flags;
	struct mt7932_sta_wide wide;
	u8 body[24];
	int i, ret;

	if (cfg80211_chandef_get_width(def) > sta_width)
		return;
	/* A goodbye to an AP that we never joined isn't sent, see sta_may_leave(). */
	if (info->subtype == IEEE80211_STYPE_DEAUTH && !READ_ONCE(s->connected))
		return;
	mutex_lock(&m->command_mutex);
	if (!sta_use_ap(s, s->bssid, def)) {
		mutex_unlock(&m->command_mutex);
		return;
	}
	wide = mt7932_sta_wide(def, sta_width, s->chan.primary);
	spin_lock_irqsave(&m->response_lock, flags);
	ret = s->connected || (sta_on_channel_locked(s) &&
			       s->grant_end > ktime_get_ns() + NSEC_PER_SEC);
	spin_unlock_irqrestore(&m->response_lock, flags);
	if (ret) {
		/* The channel can have come too late for the attempt before. */
		sta_listen_for_join(s);
		mutex_unlock(&m->command_mutex);
		return;
	}
	sta_release_channel(s);
	spin_lock_irqsave(&m->response_lock, flags);
	if (!++s->token)
		s->token = 1;
	if (!s->closed)
		reinit_completion(&s->grant);
	s->asked = true;
	s->asked_ns = ktime_get_ns();
	spin_unlock_irqrestore(&m->response_lock, flags);
	mt7932_sta_build_channel(body, &s->chan, s->token, false, STA_GRANT_MS);
	mt7932_sta_channel_wide(body, &wide);
	ret = sta_request(s, 0x1c, body, sizeof(body));
	/* The firmware can ask for calibration first, which needs this lock. */
	mutex_unlock(&m->command_mutex);
	if (ret || !wait_for_completion_timeout(&s->grant, msecs_to_jiffies(1500)))
		return;
	mutex_lock(&m->command_mutex);
	sta_listen_for_join(s);
	mutex_unlock(&m->command_mutex);
	/* A few beacons' time. Without one mac80211's frame is refused. */
	for (i = 0; i < 40 && sta_must_hear(s) && READ_ONCE(s->last_beacon) <= s->asked_ns; i++)
		msleep(10);
}

static void sta_complete_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			    struct ieee80211_prep_tx_info *info)
{
	struct mt7932_sta *s = hw->priv;

	/* Stay on the channel between authentication and association. */
	if (info->success)
		return;
	mutex_lock(&s->m->command_mutex);
	sta_release_channel(s);
	mutex_unlock(&s->m->command_mutex);
}

/* The AP as mac80211 knows it after association, with its capabilities. */
static u8 sta_peer_caps(struct mt7932_sta *s, u8 *record)
{
	u8 nss = clamp_t(u8, s->m->phy_cap[4], 1, 2), set = 0;
	struct ieee80211_sta *sta;

	rcu_read_lock();
	sta = s->vif ? ieee80211_find_sta(s->vif, s->bssid) : NULL;
	if (sta) {
		set = mt7932_sta_phy_set(&sta->deflink);
		if (record)
			mt7932_sta_peer_caps(record, &sta->deflink, nss);
	}
	rcu_read_unlock();
	return set;
}

static int sta_push_bss(struct mt7932_sta *s, bool peer, bool connected)
{
	struct mt7932_sta_wide wide;
	u8 body[116];

	mt7932_sta_build_bss(body, &s->chan, s->bssid, s->ssid, s->ssid_len, s->basic,
			     peer, connected);
	if (sta_phy && connected && s->vif)
		mt7932_sta_bss_caps(body, &s->vif->bss_conf, sta_peer_caps(s, NULL),
				    clamp_t(u8, s->m->phy_cap[4], 1, 2));
	if (peer && s->vif) {
		wide = mt7932_sta_wide(&s->vif->bss_conf.chanreq.oper, sta_width, s->chan.primary);
		mt7932_sta_bss_wide(body, &wide);
	}
	mt7932_sta_slot_bss(body, &s->slot);
	return sta_request(s, 0x12, body, sizeof(body));
}

/* command_mutex held. Wait until the chip's table has a key of the AP with this cipher, or none. */
static int sta_wait_key(struct mt7932_sta *s, u8 cipher)
{
	unsigned long end = jiffies + msecs_to_jiffies(STA_KEY_MS) + 1;
	u8 entry = s->slot.wtbl;
	u32 word0, word2;
	bool last;

	do {
		last = time_after(jiffies, end);
		word0 = mt_read(s->m, MT7932_STA_WTBL_WORD(entry, 0));
		word2 = mt_read(s->m, MT7932_STA_WTBL_WORD(entry, 2));
		if (cipher ? mt7932_sta_key_shown(word0, word2, cipher) :
			     mt7932_sta_key_gone(word0, word2))
			return 0;
		if (READ_ONCE(s->closed) || READ_ONCE(s->m->link_failed))
			return -EIO;
		usleep_range(100, 200);
	} while (!last);
	dev_warn_ratelimited(&s->m->pdev->dev, "the chip %s, not connecting\n",
			     cipher ? "doesn't show the new key" : "still has an old key");
	return -ETIMEDOUT;
}

/* command_mutex held, and nothing that needs the key is given to the chip. Wait until it has
 * sent what it has. Frames that count as lost may still be there.
 */
static bool sta_all_back(struct mt7932_sta *s, unsigned int ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(ms) + 1;

	while (READ_ONCE(s->m->tx_released) != READ_ONCE(s->tx_data)) {
		if (time_after(jiffies, end) || READ_ONCE(s->closed))
			return false;
		usleep_range(1000, 2000);
	}
	return true;
}

/* The same. Take the key out of the AP's entry, but never while a frame may need it. */
static int sta_clear_key(struct mt7932_sta *s)
{
	u8 body[64], entry = s->slot.wtbl;

	if (mt7932_sta_key_gone(mt_read(s->m, MT7932_STA_WTBL_WORD(entry, 0)),
				mt_read(s->m, MT7932_STA_WTBL_WORD(entry, 2))))
		return 0;
	if (!sta_all_back(s, STA_KEY_MS))
		return -EBUSY;
	mt7932_sta_build_key(body, 0, s->bssid, false, true, 0,
			     s->chip_key[entry & 7] ?: MT_CIPHER_AES_CCMP, body, 16);
	mt7932_sta_slot_key(body, &s->slot);
	return sta_request(s, 0x07, body, sizeof(body)) ?: sta_wait_key(s, MT_CIPHER_NONE);
}

/* The pairwise key that waited for its successor in the chip has none. It stays there until
 * the AP is forgotten, but sta_send_data() lets nothing pass that needs it.
 */
static void sta_drop_kept_key(struct mt7932_sta *s)
{
	unsigned long flags;

	mutex_lock(&s->m->command_mutex);
	if (s->key_kept) {
		s->key_kept = false;
		spin_lock_irqsave(&s->m->response_lock, flags);
		WRITE_ONCE(s->hw_keys[4], MT_CIPHER_NONE);
		spin_unlock_irqrestore(&s->m->response_lock, flags);
	}
	mutex_unlock(&s->m->command_mutex);
}

/* command_mutex held, and nothing more is given to the chip. Frames that it still has are
 * marked as encrypted, and without their key it sends them in the clear. So the key goes
 * last, and only when the chip has given every frame back. Those that count as lost may
 * be with it all the same. If one stays, a reset is all that surely stops it, and before
 * the firmware hears that the AP is gone: that may take the key away.
 */
static void sta_forget_ap(struct mt7932_sta *s)
{
	struct mt7932 *m = s->m;
	unsigned long flags;
	bool secret, left;
	u8 body[32];
	int ret;

	secret = !mt7932_sta_key_gone(mt_read(m, MT7932_STA_WTBL_WORD(s->slot.wtbl, 0)),
				      mt_read(m, MT7932_STA_WTBL_WORD(s->slot.wtbl, 2)));
	/* On the AP's channel, which is given back after this. */
	left = secret && !sta_all_back(s, STA_LAST_MS);
	if (secret && !left && READ_ONCE(s->bye_left))
		wait_for_completion_timeout(&s->bye_done, msecs_to_jiffies(STA_LAST_MS));
	left = left || (secret && READ_ONCE(s->bye_left));
	if (left) {
		s->left_behind++;
		dev_warn(&m->pdev->dev, "%llu frames%s left in the chip\n",
			 s->tx_data - READ_ONCE(m->tx_released),
			 s->bye_left ? " and the goodbye" : "");
		ret = -ETIMEDOUT;
	} else {
		sta_set_listen(s, false);
		sta_release_channel(s);
		mt7932_peer_queue(body, s->slot.station, false);
		ret = sta_request(s, 0x6b, body, sizeof(body));
		mt7932_sta_build_remove(body);
		mt7932_sta_slot_remove(body, &s->slot);
		ret = sta_request(s, 0x14, body, MT7932_STA_REMOVE) ?: ret;
		if (secret && !ret)
			ret = sta_clear_key(s);
	}
	if (secret && ret) {
		spin_lock_irqsave(&m->response_lock, flags);
		mt_sta_broken_locked(m, "frames or a key of an AP that is gone stay in the chip",
				     ret);
		spin_unlock_irqrestore(&m->response_lock, flags);
	}
}

static int sta_state(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		     struct ieee80211_sta *sta, enum ieee80211_sta_state old,
		     enum ieee80211_sta_state new)
{
	struct mt7932_sta *s = hw->priv;
	struct mt7932 *m = s->m;
	unsigned long flags;
	u64 jumps;
	u8 body[200];
	int ret = 0;

	sta_trace(s, 'S', new, old, NULL, 0);
	/* A new AP is looked up below, by address and channel. */
	if (!ether_addr_equal(sta->addr, s->bssid) &&
	    !(old == IEEE80211_STA_NOTEXIST && new == IEEE80211_STA_NONE))
		return new > old ? -EPERM : 0;
	if (new == IEEE80211_STA_ASSOC && old < new && sta->wme && !sta_phy)
		return -EOPNOTSUPP;
	if (new == IEEE80211_STA_NOTEXIST)
		sta_drop_kept_key(s);
	mutex_lock(&m->command_mutex);
	if (old == IEEE80211_STA_NOTEXIST && new == IEEE80211_STA_NONE) {
		s->attempt++;
		WRITE_ONCE(s->hold, false);
		/* The chip may still be at work for the last connection. When the next
		 * one gets the same numbers, it can end up sending 20 MHz wide for good.
		 */
		s->other = !s->other;
		s->slot = mt7932_sta_slot(s->other);
		ret = sta_use_ap(s, sta->addr, &vif->bss_conf.chanreq.oper) ?
		      sta_push_bss(s, true, false) : -EINVAL;
		if (!ret) {
			mt7932_sta_build_peer(body, &s->chan, s->bssid, 0, s->basic, false,
					      MT7932_STA_PEER_AP);
			mt7932_sta_slot_peer(body, &s->slot);
			ret = sta_request(s, 0x13, body, sizeof(body));
		}
		spin_lock_irqsave(&m->response_lock, flags);
		s->peer = !ret;
		s->absent = false;
		s->quota = 0;
		/* A time to listen belongs to the connection it began in. */
		memset(&s->quiet, 0, sizeof(s->quiet));
		s->probe_ns = 0;
		WRITE_ONCE(s->back, 0);
		s->key_until = 0;
		s->bye_left = false;
		memset(&s->pn, 0, sizeof(s->pn));
		memset(&s->rx_ba, 0, sizeof(s->rx_ba));
		memset(&s->data_rate, 0, sizeof(s->data_rate));
		spin_lock(&m->data_lock);
		memset(&s->pace, 0, sizeof(s->pace));
		jumps = s->hole.jumps;
		memset(&s->hole, 0, sizeof(s->hole));
		s->hole.jumps = jumps;
		s->tried.counts = false;
		s->tried.row = 0;
		s->never = false;
		spin_unlock(&m->data_lock);
		s->fresh = 0;
		s->key_kept = false;
		memset(s->sampled, 0, sizeof(s->sampled));
		s->byes.now = 0;
		s->bye_pid = 0;
		WRITE_ONCE(s->order.known, 0);	/* the numbers start again */
		s->listen_due = false;
		s->listen_ask = false;
		s->listen_until = 0;
		s->proof_by = 0;
		s->proof_listen = false;
		WRITE_ONCE(s->listen_idle, false);
		cancel_delayed_work(&s->gap_work);
		spin_unlock_irqrestore(&m->response_lock, flags);
	} else if (old == IEEE80211_STA_NONE && new == IEEE80211_STA_NOTEXIST) {
		spin_lock_irqsave(&m->response_lock, flags);
		s->peer = false;
		/* A burst can still end here without its doorbell. The next connection's
		 * first one would send it, to this AP and with whatever key there is.
		 */
		spin_lock(&m->data_lock);
		mt_data_unsend_locked(m);
		spin_unlock(&m->data_lock);
		spin_unlock_irqrestore(&m->response_lock, flags);
		sta_forget_out(s);
		sta_forget_ap(s);
	}
	spin_lock_irqsave(&m->response_lock, flags);
	s->authorized = new == IEEE80211_STA_AUTHORIZED;
	s->proof_by = s->authorized && s->hw_keys[4] && READ_ONCE(sta_listen_join) ?
		      ktime_get_ns() + (u64)STA_PROOF_MS * NSEC_PER_MSEC : 0;
	if (s->authorized) {	/* and when it ends, the last data still counts */
		s->known = ktime_get_ns();
		s->active = s->known;
		s->run = (struct mt7932_sta_run){ .burst = s->known, .open = true };
	}
	if (s->proof_by || (s->authorized && READ_ONCE(sta_listen_gap)))
		mod_delayed_work(system_percpu_wq, &s->gap_work,
				 msecs_to_jiffies(STA_PROOF_MS) + 1);
	spin_unlock_irqrestore(&m->response_lock, flags);
	/* The keys are in place and the last frame of the handshake is queued. From
	 * here on the firmware can have its block ack frames for itself again. It
	 * also keeps later key frames, so a new group key would be missed. The next
	 * connection starts listening by itself.
	 */
	if (new == IEEE80211_STA_AUTHORIZED && READ_ONCE(sta_listen_join))
		sta_set_listen(s, false);
	if (new == IEEE80211_STA_AUTHORIZED)
		sta_filter_beacons(s);
	mutex_unlock(&m->command_mutex);
	return ret;
}

static void sta_bss_changed(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			    struct ieee80211_bss_conf *conf, u64 changed)
{
	struct mt7932_sta *s = hw->priv;
	struct mt7932 *m = s->m;
	unsigned long flags;
	u8 body[200], queue[32], edca[44];
	int ret;

	if (changed & BSS_CHANGED_BASIC_RATES)
		s->basic = mt7932_sta_basic_set(&s->chan, conf->basic_rates);
	if (sta_phy && (changed & (BSS_CHANGED_QOS | BSS_CHANGED_ASSOC)) && vif->cfg.assoc) {
		mt7932_sta_build_edca(edca, s->edca, 0, conf->qos);
		mutex_lock(&m->command_mutex);
		if (sta_request(s, 0x1d, edca, sizeof(edca)))
			dev_warn(&m->pdev->dev, "contention parameters refused\n");
		mutex_unlock(&m->command_mutex);
	}
	if (sta_width > 20 && (changed & BSS_CHANGED_BANDWIDTH) &&
	    !(changed & BSS_CHANGED_ASSOC) && s->connected) {
		mutex_lock(&m->command_mutex);
		spin_lock_irqsave(&m->response_lock, flags);
		s->width = min_t(unsigned int, sta_width,
				 cfg80211_chandef_get_width(&conf->chanreq.oper));
		spin_unlock_irqrestore(&m->response_lock, flags);
		sta_push_bss(s, true, true);
		if (s->listening) {
			sta_set_listen(s, false);
			sta_set_listen(s, true);
		}
		mutex_unlock(&m->command_mutex);
	}
	if (changed & BSS_CHANGED_BEACON_INFO) {
		mutex_lock(&m->command_mutex);
		sta_filter_beacons(s);
		mutex_unlock(&m->command_mutex);
	}
	if (!(changed & BSS_CHANGED_ASSOC))
		return;
	mutex_lock(&m->command_mutex);
	if (vif->cfg.assoc) {
		s->aid = vif->cfg.aid;
		ret = sta_push_bss(s, true, true);
		/* From here on the channel belongs to the BSS. Giving the permission
		 * back throws away what is queued, so have that done before the AP
		 * is set up. The firmware takes its commands in order.
		 */
		sta_release_channel(s);
		if (!ret) {
			mt7932_peer_queue(queue, s->slot.station, true);
			ret = sta_request(s, 0x6b, queue, sizeof(queue));
		}
		if (!ret) {
			mt7932_sta_build_peer(body, &s->chan, s->bssid, s->aid, s->basic, true,
					      MT7932_STA_PEER_AP);
			mt7932_sta_slot_peer(body, &s->slot);
			if (sta_phy) {
				body[18] = conf->qos;
				sta_peer_caps(s, body);
				if (sta_ampdu)
					mt7932_sta_peer_ampdu(body, IEEE80211_MAX_AMPDU_BUF_HE);
				sta_trace(s, 'P', 13, sizeof(body), body + 12, 40);
				sta_trace(s, 'P', 52, sizeof(body), body + 52, 40);
				sta_trace(s, 'P', 136, sizeof(body), body + 136, 34);
			}
			reinit_completion(&s->peer_done);
			ret = sta_request(s, 0x13, body, sizeof(body));
		}
		if (!ret)
			ret = mt_power_submit(m, 0);
		/* Until the firmware has set the AP up it throws away what is queued
		 * for it. That would be our first key frame, and the AP repeats its
		 * own only after a second.
		 */
		if (!ret && !wait_for_completion_timeout(&s->peer_done,
							 msecs_to_jiffies(STA_PEER_MS)))
			s->peer_late++;
		spin_lock_irqsave(&m->response_lock, flags);
		s->connected = !ret;
		spin_unlock_irqrestore(&m->response_lock, flags);
		/* An open network has no handshake to wait for. */
		sta_filter_beacons(s);
	} else {
		spin_lock_irqsave(&m->response_lock, flags);
		/* Or the first doorbell of the next connection would send them. */
		sta_kick_locked(s, false);
		s->connected = false;
		s->stuck_ns = 0;
		s->absent = false;
		spin_unlock_irqrestore(&m->response_lock, flags);
		/* What still waits belongs to this connection. It is dropped
		 * now, and the queue opens again for the next one.
		 */
		queue_work(system_dfl_wq, &s->data_work);
		flush_work(&s->data_work);
		if (s->pm_linked)
			sta_request(s, 0x17, (u8[4]){}, 4);
		s->pm_linked = false;
		vif->driver_flags &= ~IEEE80211_VIF_BEACON_FILTER;
		sta_push_bss(s, false, false);
	}
	mutex_unlock(&m->command_mutex);
}

static int sta_conf_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		       unsigned int link_id, u16 ac,
		       const struct ieee80211_tx_queue_params *params)
{
	struct mt7932_sta *s = hw->priv;

	/* All four go out together, with BSS_CHANGED_QOS. */
	if (ac >= IEEE80211_NUM_ACS)
		return -EINVAL;
	s->edca[ac] = (struct mt7932_sta_edca) {
		.cw_min = params->cw_min, .cw_max = params->cw_max,
		.txop = params->txop, .aifs = params->aifs,
	};
	return 0;
}

/* Firmware may keep the queue when off channel. Start a new observation
 * after either scan completion or a failed submission, even without an IRQ.
 */
static void sta_end_scan_locked(struct mt7932_sta *s)
{
	lockdep_assert_held(&s->m->response_lock);
	if (s->scanning && s->connected && mt_sta_tx_ok_locked(s->m)) {
		s->stuck_ns = 0;
		queue_work(system_dfl_wq, &s->data_work);
	}
	s->scanning = false;
}

/* command_mutex held. The next few channels. Few, so that a scan can be given up soon:
 * the firmware always ends what it was told.
 */
static int sta_scan_some(struct mt7932_sta *s)
{
	unsigned int count = min_t(unsigned int, s->scan_count - s->scan_at, STA_SCAN_SOME);
	struct mt7932 *m = s->m;
	unsigned long flags;
	int ret;

	s->scan_seq = s->scan_seq % 127 + 1;
	ret = mt7932_scan_body(s->scan, sizeof(s->scan), s->scan_seq, s->scan_band,
			       s->scan_list + s->scan_at, count);
	if (ret < 0)
		return ret;
	s->scan_at += count;
	if (s->connected) {
		mt7932_scan_passive(s->scan);
		mt7932_scan_home(s->scan, s->sband->band, s->chan.primary);
	} else {
		mt7932_scan_disconnected_passive(s->scan);
	}
	spin_lock_irqsave(&m->response_lock, flags);
	s->scanning = true;
	s->scan_aborted = true;	/* until the firmware reports the end */
	reinit_completion(&s->scan_done);
	spin_unlock_irqrestore(&m->response_lock, flags);
	/* Before the command: its end can be reported at once. */
	mod_delayed_work(system_percpu_wq, &s->scan_work, msecs_to_jiffies(3000));
	ret = sta_request(s, 3, s->scan, sizeof(s->scan));
	if (ret) {
		spin_lock_irqsave(&m->response_lock, flags);
		sta_end_scan_locked(s);
		spin_unlock_irqrestore(&m->response_lock, flags);
		cancel_delayed_work(&s->scan_work);
	}
	return ret;
}

static void sta_scan_finish(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(to_delayed_work(work), struct mt7932_sta, scan_work);
	struct cfg80211_scan_info info = {};
	unsigned long flags;
	bool report;

	mutex_lock(&s->m->command_mutex);
	spin_lock_irqsave(&s->m->response_lock, flags);
	report = s->scanning;
	s->scanning = false;
	info.aborted = s->scan_aborted;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	if (report && !info.aborted && s->scan_at < s->scan_count) {
		if (!READ_ONCE(s->scan_cancel) && !sta_scan_some(s)) {
			mutex_unlock(&s->m->command_mutex);
			return;
		}
		info.aborted = true;
	}
	/* The time to listen can have run out. Then sta_gap_work() has taken the note
	 * back, and nothing would end what starts here.
	 */
	if (report && s->relisten) {
		if (s->connected)
			sta_set_listen(s, true);
		s->relisten = false;
	}
	mutex_unlock(&s->m->command_mutex);
	if (report)
		ieee80211_scan_completed(s->hw, &info);
}

/* Always passive, and only on channels that the country names, whatever was asked for.
 * mac80211 asks band by band.
 */
static int sta_scan(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		    struct ieee80211_scan_request *request)
{
	struct cfg80211_scan_info nothing = {};
	struct mt7932_sta *s = hw->priv;
	struct mt7932 *m = s->m;
	struct mt7932_sta_chan c;
	unsigned long flags;
	int i, ret = -EBUSY;

	mutex_lock(&m->command_mutex);
	/* Without a country, or while it changes, user space asks again. */
	if (s->scanning || !m->bss_active || !mt_rf_allowed(m))
		goto out;
	s->scan_count = 0;
	s->scan_at = 0;
	WRITE_ONCE(s->scan_cancel, false);
	spin_lock_irqsave(&m->response_lock, flags);
	for (i = 0; i < request->req.n_channels && s->scan_count < ARRAY_SIZE(s->scan_list); i++) {
		if (!mt7932_sta_chan_of(request->req.channels[i], &c) ||
		    !sta_listed(&c, &m->policy_choice) ||
		    !mt7932_sta_may_listen(sta_flags(m, &c)))
			continue;
		s->scan_band = request->req.channels[i]->band;
		s->scan_list[s->scan_count++] = c.primary;
	}
	spin_unlock_irqrestore(&m->response_lock, flags);
	if (!s->scan_count) {
		/* Nothing to hear here, but maybe on the next band. */
		ieee80211_scan_completed(hw, &nothing);
		ret = 0;
		goto out;
	}
	s->relisten = s->listening;
	sta_set_listen(s, false);
	ret = sta_scan_some(s);
	if (ret) {
		if (s->relisten)
			sta_set_listen(s, true);
		s->relisten = false;
	} else {
		s->scans++;
	}
out:
	mutex_unlock(&m->command_mutex);
	return ret;
}

static void sta_cancel_scan(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	struct mt7932_sta *s = hw->priv;

	/* At most a second. Let it end by itself, and nothing follow. */
	mutex_lock(&s->m->command_mutex);
	WRITE_ONCE(s->scan_cancel, true);
	mutex_unlock(&s->m->command_mutex);
	wait_for_completion_timeout(&s->scan_done, msecs_to_jiffies(2000));
	mod_delayed_work(system_percpu_wq, &s->scan_work, 0);
	flush_delayed_work(&s->scan_work);
}

/* The interrupt thread only takes the frames from the rings. The stack gets them
 * here, with GRO. The poll runs in a thread of normal priority, as mt76 does it,
 * so that the scheduler chooses the core by load. The interrupt thread is a
 * realtime one and goes to the fastest cores.
 */
static int sta_poll(struct napi_struct *napi, int budget)
{
	struct mt7932_sta *s = container_of(napi, struct mt7932_sta, napi);
	struct sk_buff *skb;
	int done = 0;

	s->rx_polls++;
	while (done < budget && (skb = skb_dequeue(&s->rx_q))) {
		done++;
		/* Under the last key, and the new one would take its number for its own. */
		if (s->rx_out++ < READ_ONCE(s->rx_old)) {
			dev_kfree_skb(skb);
			continue;
		}
		ieee80211_rx_napi(s->hw, NULL, skb, napi);
	}
	if (done < budget)
		napi_complete_done(napi, done);
	return done;
}

static void sta_deliver(struct mt7932_sta *s, struct sk_buff *skb)
{
	if (READ_ONCE(s->up) && skb_queue_len_lockless(&s->rx_q) < STA_RX_QUEUE) {
		skb_queue_tail(&s->rx_q, skb);
		WRITE_ONCE(s->rx_in, s->rx_in + 1);
		return;
	}
	s->rx_full += READ_ONCE(s->up);
	dev_kfree_skb(skb);
}

/* The interrupt thread, after all rings and without a lock. */
void mt_sta_rx_end(struct mt7932 *m)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);

	if (s && !skb_queue_empty_lockless(&s->rx_q)) {
		local_bh_disable();
		napi_schedule(&s->napi);
		local_bh_enable();
	}
}

/* response_lock held */
static void sta_tell_ba(struct mt7932_sta *s, u8 tid, enum mt7932_sta_ba_do what)
{
	if (what == MT7932_BA_BEGIN)
		ieee80211_start_rx_ba_session_offl(s->vif, s->bssid, tid);
	else if (what == MT7932_BA_END)
		ieee80211_stop_rx_ba_session_offl(s->vif, s->bssid, tid);
}

/* response_lock held. True when the shared code has nothing left to do. */
bool mt_sta_event(struct mt7932 *m, const struct mt7932_event *event)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);
	const u8 *body = event->packet + 36;
	size_t n = event->length > 36 ? event->length - 36 : 0;
	u32 ms;
	int ret;

	lockdep_assert_held(&m->response_lock);
	m->boot.events++;
	if (s && event->eid == 0x27) {
		size_t at;

		for (at = 0; at < n && sta_log_room(s); at += 40)
			sta_trace(s, 'L', at, n, body + at, min_t(size_t, n - at, 40));
		return true;
	}
	if (s)
		sta_trace_event(s, 'E', event->eid | event->seq << 8, body, n);
	switch (event->eid) {
	case 0xd6:
		return !(time_before(jiffies, m->cal_state.deadline) &&
			 m->cal_state.received < m->cal_state.published);
	case 0xd7:
		return event->length != 36 + 16;
	case 0xec:
		if (m->bss_active) {
			/* Validate against the boot PHY without consuming a boot
			 * slot. Runtime sequences wrap. Only the current wait
			 * may receive this reply.
			 */
			return !(m->waiting_eid == 0xec && !m->reply_length &&
				 mt7932_event_matches(event, m->waiting, m->waiting_eid) &&
				 mt7932_sta_ec(&m->boot, event));
		}
		return !(m->waiting_eid == 0xec && !m->reply_length &&
			 mt7932_event_matches(event, m->waiting, m->waiting_eid) &&
			 mt7932_soft_ec(&m->boot, event, m->runtime_epoch));
	case 0xf0:
		m->boot.asserts++;
		if (s) {
			size_t at;

			/* The firmware's own words on why it stopped. */
			for (at = 520; at < min_t(size_t, n, 1024); at += 40)
				sta_trace(s, 'P', at, n, body + at, min_t(size_t, n - at, 40));
			s->asserts++;
		}
		mt_sta_broken_locked(m, "firmware assert", -EIO);
		complete(&m->response);
		return true;
	case 0x10:
	case 0x18:
		if (!s)
			return true;
		ret = mt7932_sta_grant(body, n, 0, s->chan.primary, s->token, &ms);
		/* The same number on another band isn't our channel. */
		if (ret == 1 && body[5] != s->chan.band)
			ret = 0;
		if (ret == 1 && s->asked) {
			s->grants++;
			s->witness = false;
			s->grant_end = ktime_get_ns() +
				       (u64)min_t(u32, ms, STA_GRANT_MS) * NSEC_PER_MSEC;
			complete(&s->grant);
		} else if (!ret) {
			/* No beacon may stand in for a refused channel. */
			s->refusals++;
			s->asked = false;
			s->grant_end = 0;
			complete(&s->grant);
		}
		return true;
	case 0x0d:
		if (s && s->scanning && n > 5 && body[0] == s->scan_seq) {
			s->scan_aborted = false;
			complete(&s->scan_done);
			mod_delayed_work(system_percpu_wq, &s->scan_work, 0);
		}
		return true;
	case 0x11:
		if (s && n >= 4 && !body[0]) {
			s->absent = body[1];
			s->quota = body[2];
			if (s->absent && !s->quota)
				s->stuck_ns = 0;
			queue_work(system_dfl_wq, &s->data_work);
		}
		return true;
	case 0x0a:
	case 0x0b:
		ret = s ? mt7932_sta_rx_ba_tid(event->eid, body, n, s->slot.station) : -1;
		if (ret < 0)
			return true;
		s->ba[event->eid - 0x0a]++;
		mt7932_sta_pn_told(&s->pn);
		if (!sta_ampdu || !s->vif || !s->peer)
			return true;
		sta_tell_ba(s, ret, mt7932_sta_ba_event(&s->rx_ba, ret, event->eid == 0x0a));
		return true;
	case 0x2e:
		if (s) {
			s->ba[2]++;
			mt7932_sta_pn_told(&s->pn);
		}
		return true;
	case MT7932_EID_BEACON_TIMEOUT:
		/* mac80211 then asks the AP with a null frame and ends the
		 * connection only when no answer comes.
		 */
		if (s)
			s->beacon_events++;
		if (s && s->vif && s->connected && mt7932_sta_beacon_lost(body, n)) {
			s->beacon_lost++;
			ieee80211_beacon_loss(s->vif);
		}
		return true;
	case 0x0c:	/* the record of a peer, named by its address, is in effect */
		if (s && n >= ETH_ALEN && !memcmp(body, s->bssid, ETH_ALEN))
			complete(&s->peer_done);
		return true;
	case 0x0f:
	case 0x24:	/* a pairwise key is in place */
	case 0x3e:
	case 0x5d:
	case 0xee:
	case MT7932_EID_WOW_REASON:
		return true;
	}
	return false;
}

void mt_sta_tx_free(struct mt7932 *m, const u8 *packet, size_t length)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);

	if (s && s->frees++ < 48)
		sta_trace(s, 'f', 0, length, packet, min_t(size_t, length, 40));
	if (!s)
		return;
	if (!READ_ONCE(s->up))
		return;
	queue_work(system_dfl_wq, &s->data_work);
	if (READ_ONCE(s->hole.open) && READ_ONCE(sta_bar)) {
		unsigned long now = jiffies, next = READ_ONCE(s->bar_next);

		schedule_delayed_work(&s->bar_work, time_before(now, next) ? next - now : 0);
	}
}

/* Read by whoever chooses the driver for the next start: not this one again. */
static bool sta_failed;
module_param_named(failed, sta_failed, bool, 0444);
MODULE_PARM_DESC(failed, "set by the driver: the chip failed under it since the module was loaded");

static void sta_off_work(struct work_struct *work)
{
	struct mt7932_sta *s = container_of(work, struct mt7932_sta, off_work);

	WRITE_ONCE(sta_failed, true);
	if (s->loud) {
		dev_err(&s->m->pdev->dev,
			"transmit power %d above the cap, radio off, the normal driver takes over\n",
			max(s->seen_tx.power[0], s->seen_tx.power[1]));
	} else {
		dev_err(&s->m->pdev->dev, "the chip failed: %s, the normal driver takes over\n",
			s->why ?: "see above");
	}
	/* Resets both functions of the radio, takes them out and finds them again.
	 * Nothing names this driver on the new device, so the normal one binds.
	 */
	schedule_work(&s->m->recover_work);
}

/* The probe is about to fail and has let go of everything. The device still names this
 * driver, so no other one would bind to it: have the host find it anew here as well.
 */
void mt_sta_start_failed(struct mt7932 *m)
{
	WRITE_ONCE(sta_failed, true);
	dev_err(&m->pdev->dev, "the chip failed: it didn't start, the normal driver takes over\n");
	apple_piodma_radio_recover();
}

/* One transmit status of a data frame: its rate, power and PID. */
static void sta_txs_one(struct mt7932_sta *s, const u8 *txs, bool ok, u8 from)
{
	bool ghz2 = READ_ONCE(s->chan.band) == 1;
	unsigned long flags;

	spin_lock_irqsave(&s->m->response_lock, flags);
	if (mt7932_sta_tx_count(&s->seen_tx, txs, s->m->phy_cap[4], ghz2) && !s->loud) {
		/* Nothing more is queued, then the link goes down. */
		s->loud = true;
		s->closed = true;
		memcpy(s->loud_txs, txs, sizeof(s->loud_txs));
		s->loud_status[0] = from;
		s->loud_status[1] = s->last_status;
		queue_work(system_highpri_wq, &s->off_work);
	}
	if (txs[15] >= STA_PID_DATA && txs[15] < ARRAY_SIZE(s->track) &&
	    (s->sampled[txs[15]] || s->track[txs[15]]) && !mt7932_sta_tx_unsent(txs, ghz2)) {
		u32 w0 = get_unaligned_le32(txs), w1 = get_unaligned_le32(txs + 4);

		spin_lock(&s->m->data_lock);
		mt7932_sta_hole_seen(&s->hole, txs[15], FIELD_GET(MT_TXS0_TID, w0),
				     FIELD_GET(MT_TXS1_SEQNO, w1), w0 & MT_TXS0_AMPDU);
		spin_unlock(&s->m->data_lock);
	}
	/* Key and null frames go out at the lowest rate, they say nothing here. */
	if (txs[15] < ARRAY_SIZE(s->sampled) && s->sampled[txs[15]])
		s->data_rate = s->seen_tx.rate;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	sta_status(s, txs[15], ok, true);
}

static void sta_txs(struct mt7932_sta *s, const u8 *packet, size_t length)
{
	size_t at;

	for (at = 8; at + 32 <= length; at += 32) {
		u8 pid = packet[at + 15];

		s->txs++;
		if (s->txs <= 64)
			sta_trace(s, 'A', pid, length, packet + at, 16);
		if (pid >= STA_PID_DATA)
			sta_txs_one(s, packet + at,
				    !(get_unaligned_le32(packet + at) & GENMASK(20, 16)), 1);
	}
}

/* EID 0f, EVENT_TX_DONE of the public gen4-mt79xx driver. Management frames are
 * reported here, and with WMM also data frames, which otherwise come as a packet.
 * The same transmit status is inside, from byte 28 on. Runs without response_lock.
 */
void mt_sta_tx_done(struct mt7932 *m, const u8 *packet, size_t length)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);
	const u8 *body = packet + 36, *txs;

	if (!s || length < 36 + 16)
		return;
	s->last_status = body[1];
	if (body[0] < STA_PID_DATA) {
		sta_status(s, body[0], !body[1], false);
		return;
	}
	s->tx_events++;
	txs = mt7932_sta_event_txs(body, length - 36);
	if (txs)
		sta_txs_one(s, txs, !body[1], 0x0f);
	else
		sta_status(s, body[0], !body[1], true);
}

/* A beacon of the configured AP, received by the chip on our channel. */
static void sta_heard(struct mt7932_sta *s, u8 channel, const u8 *from)
{
	unsigned long flags;
	bool first = false;
	u64 now;

	spin_lock_irqsave(&s->m->response_lock, flags);
	/* Under the lock: the station may just have gone to its other AP or channel. */
	if (!mt7932_sta_ap_is(s->bssid, &s->chan, from, channel))
		goto unlock;
	now = ktime_get_ns();
	WRITE_ONCE(s->last_beacon, now);
	first = s->asked && !s->grant_end && !s->scanning && !s->closed &&
		now - s->asked_ns > STA_SETTLE_NS;
	if (first) {
		s->witness = true;
		s->witnessed++;
		s->grant_end = s->asked_ns + (u64)STA_GRANT_MS * NSEC_PER_MSEC;
		complete(&s->grant);
	}
unlock:
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	if (first)
		sta_trace(s, 'G', s->token, 0, NULL, 0);
}

static bool sta_hears(struct mt7932 *m, enum nl80211_band band, u8 channel,
		      struct mt7932_sta_chan *c)
{
	return mt7932_sta_chan(channel, c) &&
	       band == (c->band == 1 ? NL80211_BAND_2GHZ : NL80211_BAND_5GHZ) &&
	       sta_listed(c, &m->policy_choice);
}

/* Everything as it was on the air, for user space only. Frames that the chip has taken out
 * of an A-MSDU have lost their form and are left out.
 */
static void sta_rx_monitor(struct mt7932_sta *s, const struct mt7932_rx_frame *f)
{
	struct ieee80211_rx_status *status;
	struct mt7932 *m = s->m;
	struct mt7932_sta_chan c;
	struct sk_buff *skb;

	if (!READ_ONCE(s->listening) || !sta_hears(m, f->band, f->channel, &c)) {
		s->rx_channel++;
		return;
	}
	if (f->amsdu) {
		s->rx_parts++;
		return;
	}
	skb = dev_alloc_skb(f->length);
	if (!skb)
		return;
	skb_put_data(skb, f->data, f->length);
	status = IEEE80211_SKB_RXCB(skb);
	memset(status, 0, sizeof(*status));
	status->flag = RX_FLAG_ONLY_MONITOR;
	status->band = f->band;
	status->freq = c.freq;
	status->signal = mt7932_rx_signal(f, m->antenna_mask);
	status->chains = m->antenna_mask;
	if (f->rate_valid)
		mt7932_sta_rx_rate(f->rxv, m->phy_cap[4],
				   f->band == NL80211_BAND_2GHZ ? &m->band2 : &m->band5, status);
	s->monitored++;
	sta_deliver(s, skb);
}

/* A key message of the AP on a connection that stands. Go on listening until the new key is
 * in, or for a second, whatever else would need room.
 */
static void sta_key_begins(struct mt7932_sta *s)
{
	unsigned long flags;

	spin_lock_irqsave(&s->m->response_lock, flags);
	s->key_until = ktime_get_ns() + MT7932_STA_KEY_NS;
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	mod_delayed_work(system_percpu_wq, &s->gap_work, 0);
}

void mt_sta_rx(struct mt7932 *m, const u8 *packet, size_t length)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);
	struct ieee80211_rx_status *status;
	struct mt7932_sta_chan here;
	bool elsewhere;
	struct mt7932_rx_frame f;
	struct sk_buff *skb;
	bool from_ap, eapol = false, hw;
	unsigned int i, stype;
	int skipped = 0;
	unsigned long irq;
	u8 note[16];
	u32 word;
	int ret;

	if (!s || length < 8)
		return;
	word = get_unaligned_le32(packet);
	if (!(word >> 27)) {
		sta_txs(s, packet, min_t(size_t, length, word & 0xffff));
		return;
	}
	if (word >> 27 != 2 && word >> 27 != 8 &&
	    !(word >> 27 == 7 && ((word >> 16) & 15) == 1)) {
		if (s->odd++ < 32)
			sta_trace(s, 'O', word >> 27, length, packet, min_t(size_t, length, 24));
		return;
	}
	ret = mt7932_rx_frame_parts(packet, length, &f, true);
	if (ret) {
		i = ret == -EBADMSG ? 0 : ret == -EOPNOTSUPP ? 1 : ret == -EMSGSIZE ? 2 : 3;
		if (s->rx_bad[i]++ < 16)
			sta_trace(s, 'B', -ret, length, packet, min_t(size_t, length, 24));
		return;
	}
	if (f.translated) {
		if (s->rx_translated++ < 16)
			sta_trace(s, 'H', 0, length, packet, min_t(size_t, length, 24));
		return;
	}
	if (READ_ONCE(s->mon)) {
		sta_rx_monitor(s, &f);
		return;
	}
	/* While it looks for an AP, the station hears every channel of the country. */
	elsewhere = (!READ_ONCE(s->connected) || READ_ONCE(s->scanning)) &&
		    sta_hears(m, f.band, f.channel, &here);
	if (!elsewhere && (f.band != s->sband->band ||
			   (f.channel != s->chan.primary &&
			    !mt7932_sta_in_block(sta_width, s->chan.band, s->chan.primary,
						 f.channel)))) {
		s->rx_channel++;
		return;
	}
	if (f.amsdu) {
		ret = mt7932_sta_unite(&s->unite, f.data, f.length, f.amsdu,
				       f.sec_mode | f.key_id << 8 | !!f.cipher_mismatch << 16, f.pn);
		s->rx_parts++;
		if (ret < 0)
			s->rx_parts_lost++;
		if (ret <= 0)
			return;
		s->rx_united++;
		f.data = s->unite.data;
		f.length = ret;
		f.amsdu = 0;
	}
	from_ap = ether_addr_equal(f.data + 10, s->bssid);
	if (from_ap)
		WRITE_ONCE(s->last_heard, ktime_get_ns());
	if (READ_ONCE(s->listening)) {
		/* Others' frames, our own ones and second copies stop here. */
		if (!from_ap || !(ether_addr_equal(f.data + 4, m->mac) || (f.data[4] & 1))) {
			s->foreign++;
			return;
		}
		if (mt7932_sta_twice(&s->seen, f.data, f.length, ktime_get_ns())) {
			s->twice++;
			return;
		}
	}
	stype = (f.frame_control >> 4) & 15;
	if (!(f.frame_control & IEEE80211_FCTL_FTYPE)) {
		s->rx_mgmt[stype]++;
		if (stype == 8) {
			s->beacons++;
			if (from_ap) {
				s->ap_beacons++;
				sta_heard(s, f.channel, f.data + 10);
			}
		}
	} else if ((f.frame_control & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_DATA) {
		if (s->rx_data++ < 96) {
			put_unaligned_le16(f.frame_control, note);
			put_unaligned_le16(f.sequence_control, note + 2);
			note[4] = f.wtbl;
			note[5] = f.unicast | from_ap << 1 |
				  ether_addr_equal(f.data + 4, m->mac) << 2;
			note[6] = f.sec_mode;
			note[7] = f.bss;
			i = 24 + (stype & 8 ? 2 : 0);
			memset(note + 8, 0, 8);
			if (f.length >= i + 8)
				memcpy(note + 8, f.data + i, 8);
			sta_trace(s, 'r', f.frame_control & 0xfc, f.length, note, 16);
		}
		eapol = from_ap && f.length >= 32 + (stype & 8 ? 2 : 0) && !(f.frame_control & 0x4000) &&
			!memcmp(f.data + 24 + (stype & 8 ? 2 : 0) + 6, "\x88\x8e", 2);
	} else {
		s->rx_other++;
		return;
	}
	if (from_ap && (eapol || (stype != 8 && stype != 5 &&
				  !(f.frame_control & IEEE80211_FCTL_FTYPE)))) {
		put_unaligned_le16(f.frame_control, note);
		put_unaligned_le16(f.sequence_control, note + 2);
		note[4] = f.wtbl;
		note[5] = f.unicast;
		note[6] = f.sec_mode;
		note[7] = mt7932_rx_signal(&f, m->antenna_mask);
		i = min_t(size_t, 8, f.length - 24);
		memcpy(note + 8, f.data + 24, i);
		sta_trace(s, 'R', f.frame_control & 0xfc, f.length, note, 8 + i);
	}
	/* The next message follows in a few ms, and a block ack frame may come in between. */
	if (eapol && READ_ONCE(s->authorized))
		sta_key_begins(s);
	/* Decrypted by the chip, with a key that it got from us. Without a packet
	 * number replays can't be told.
	 */
	hw = from_ap && (f.frame_control & IEEE80211_FCTL_PROTECTED) && !f.cipher_mismatch &&
	     f.sec_mode != MT_CIPHER_NONE &&
	     f.sec_mode == READ_ONCE(s->hw_keys[f.data[4] & 1 ? f.key_id & 3 : 4]);
	i = ieee80211_hdrlen(cpu_to_le16(f.frame_control));
	if (hw && (!f.pn || f.length < i)) {
		s->rx_no_pn++;
		return;
	}
	if (from_ap && !(f.data[4] & 1) && !hw)
		mt7932_sta_order_seen(&s->order, f.data, f.length);
	else if (from_ap && !(f.data[4] & 1))
		skipped = mt7932_sta_order_chip(&s->order, f.data, f.length,
						mt7932_sta_pn(f.pn));
	if (READ_ONCE(sta_listen_gap) && from_ap && !(f.data[4] & 1)) {
		unsigned long flags;
		bool opens = false;

		spin_lock_irqsave(&m->response_lock, flags);
		if (f.frame_control & IEEE80211_FTYPE_DATA)
			mt7932_sta_quiet_heard(&s->quiet);
		if (hw && !s->listening)
			opens = mt7932_sta_pn_seen(&s->pn, mt7932_sta_pn(f.pn), skipped,
						   ktime_get_ns());
		spin_unlock_irqrestore(&m->response_lock, flags);
		if (opens)
			/* Sooner than what may be pending. The work finds the
			 * next time by itself.
			 */
			mod_delayed_work(system_percpu_wq, &s->gap_work,
					 nsecs_to_jiffies(MT7932_STA_PN_SETTLE_NS) + 1);
	}
	/* The firmware answers these, mac80211 would be a second owner.
	 * Their packet numbers count, or they would look like lost frames above.
	 */
	if (mt7932_sta_is_back(f.data, f.length, hw)) {
		s->ba[3]++;
		/* It was for the firmware. It will come again, so note it whatever
		 * we listen for, and don't be in the way then.
		 */
		spin_lock_irqsave(&m->response_lock, irq);
		if (mt7932_sta_run_back(&s->run, f.data + i, f.length - i,
					ktime_get_ns())) {
			WRITE_ONCE(s->back, ktime_get_ns());
			s->back_action = f.length > i + 1 ? f.data[i + 1] : 0xff;
		}
		spin_unlock_irqrestore(&m->response_lock, irq);
		if (READ_ONCE(sta_listen_busy) && READ_ONCE(s->listen_idle))
			mod_delayed_work(system_percpu_wq, &s->gap_work, 0);
		return;
	}
	skb = dev_alloc_skb(f.length + 8);	/* with room for the CCMP header */
	if (!skb)
		return;
	if (hw) {
		skb_put_data(skb, f.data, i);
		mt7932_sta_ccmp_header(skb_put(skb, 8), f.pn, f.key_id);
		skb_put_data(skb, f.data + i, f.length - i);
	} else {
		skb_put_data(skb, f.data, f.length);
	}
	status = IEEE80211_SKB_RXCB(skb);
	memset(status, 0, sizeof(*status));
	if (hw) {
		status->flag |= RX_FLAG_DECRYPTED | RX_FLAG_MIC_STRIPPED | RX_FLAG_MMIC_STRIPPED;
		s->rx_hw++;
		/* Its broadcasts prove nothing, their key stays the same. */
		if (from_ap && f.unicast) {
			WRITE_ONCE(s->proved, true);
			if (READ_ONCE(s->proof_listen))
				mod_delayed_work(system_percpu_wq, &s->gap_work, 0);
		}
	}
	if (from_ap && f.unicast && mt7932_sta_wants_answer(f.frame_control)) {
		u64 now = ktime_get_ns();
		unsigned long flags;

		WRITE_ONCE(s->known, now);
		/* A key frame on an idle connection: it may be repeated. One that comes
		 * still encrypted although the chip has the key may be just that.
		 */
		if (hw && f.length >= i + 8 && !memcmp(f.data + i + 6, "\x88\x8e", 2) &&
		    READ_ONCE(s->authorized))
			sta_key_begins(s);
		if (!eapol &&
		    (hw ? f.length < i + 8 || memcmp(f.data + i + 6, "\x88\x8e", 2) :
		     !(f.frame_control & IEEE80211_FCTL_PROTECTED) || !READ_ONCE(s->hw_keys[4]))) {
			spin_lock_irqsave(&m->response_lock, flags);
			sta_traffic(s, now, 16 | (stype & 8 && f.length >= 26 ?
						  f.data[24] & 7 : 0));
			spin_unlock_irqrestore(&m->response_lock, flags);
		}
	}
	status->band = f.band;
	/* Another channel by its own name, or the AP would be looked for here. */
	status->freq = elsewhere ? here.freq : s->chan.freq;
	status->signal = mt7932_rx_signal(&f, m->antenna_mask);
	status->chains = m->antenna_mask;
	if (f.rate_valid)
		mt7932_sta_rx_rate(f.rxv, m->phy_cap[4],
				   f.band == NL80211_BAND_2GHZ ? &m->band2 : &m->band5, status);
	if (from_ap && f.unicast &&
	    !(get_unaligned_le32(packet + 8) & MT_RXD2_NORMAL_NON_AMPDU))
		s->rx_ampdu++;
	sta_deliver(s, skb);
}

/* True when the buffer belongs to a frame of several and is dealt with. False for
 * all the rest, which includes an event or an unknown packet that is split.
 *
 * Whoever sent a long frame chose what stands at the start of its later pieces.
 * So nothing of a broken chain is ever read as a packet of its own, not even
 * when that costs a real one behind a lost end.
 */
bool mt_sta_rx_piece(struct mt7932 *m, unsigned int ring, const u8 *packet, size_t length,
		     bool last)
{
	struct mt7932_sta *s = smp_load_acquire(&m->sta);
	struct mt7932_sta_join *j;
	int ret;

	if (!s || ring >= ARRAY_SIZE(s->join))
		return false;
	j = &s->join[ring];
	if (!j->open && !j->skip && (last || !mt7932_sta_joinable(packet, length)))
		return false;
	s->rx_pieces++;
	if (j->skip) {
		j->skip = !last;
		return true;
	}
	ret = mt7932_sta_join(j, packet, length, last);
	if (ret > 0) {
		s->rx_joined++;
		mt_sta_rx(m, j->data, ret);
	} else if (ret < 0) {
		s->rx_join_lost++;
		j->skip = !last;
	}
	return true;
}

static ssize_t softmac_sta_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct mt7932 *m = dev_get_drvdata(dev);
	struct mt7932_sta *s = m->sta;
	unsigned long flags;
	u64 now = ktime_get_ns();
	ssize_t n;
	unsigned int out = 0;
	int i;

	spin_lock_irqsave(&m->response_lock, flags);
	n = sysfs_emit(buf,
		"channel=%u band=%u up=%u closed=%u fault=%u ready=%u policy=%u country=%.2s pages=%u lowered=%u cap_half_dbm=%d\n",
		s->chan.primary, s->chan.band, s->up, s->closed, s->fault, mt_rf_allowed(m), mt_sta_policy_ok_locked(m),
		m->policy_choice.alpha2, m->sta_pages, m->sta_lowered, mt7932_sta_quieter_cap(sta_quieter));
	n += sysfs_emit_at(buf, n, "events=%llu asserts=%llu cal_error=%d\n",
			   m->boot.events, s->asserts,
			   m->cal_state.error);
	n += sysfs_emit_at(buf, n, "grants=%llu witnessed=%llu refusals=%llu asked=%u on_channel=%u token=%u\n",
			   s->grants, s->witnessed, s->refusals, s->asked,
			   sta_on_channel_locked(s), s->token);
	n += sysfs_emit_at(buf, n, "peer=%u connected=%u authorized=%u aid=%u absent=%u quota=%u\n",
			   s->peer, s->connected, s->authorized, s->aid & 0x3fff, s->absent,
			   s->quota);
	n += sysfs_emit_at(buf, n, "beacons=%llu ap_beacons=%llu ap_beacon_age_ms=%lld scans=%llu\n",
			   s->beacons, s->ap_beacons,
			   s->last_beacon ? (now - s->last_beacon) / NSEC_PER_MSEC : -1LL,
			   s->scans);
	n += sysfs_emit_at(buf, n, "rx_data=%llu rx_other=%llu rx_translated=%llu rx_channel=%llu\n",
			   s->rx_data, s->rx_other, s->rx_translated, s->rx_channel);
	n += sysfs_emit_at(buf, n, "rx_integrity=%llu rx_unsupported=%llu rx_short=%llu rx_proto=%llu\n",
			   s->rx_bad[0], s->rx_bad[1], s->rx_bad[2], s->rx_bad[3]);
	n += sysfs_emit_at(buf, n, "rx_parts=%llu rx_united=%llu rx_parts_lost=%llu\n",
			   s->rx_parts, s->rx_united, s->rx_parts_lost);
	n += sysfs_emit_at(buf, n, "tx_data=%llu tx_freed=%llu tx_filtered=%llu ",
			   s->tx_data, m->tx_released, s->tx_filtered);
	n += sysfs_emit_at(buf, n, "tx_closed=%llu tx_error=%llu tx_soft=%llu tx_no_key=%llu\n",
			   s->tx_closed, s->tx_error, s->tx_soft, s->tx_no_key);
	n += sysfs_emit_at(buf, n,
			   "tx_kbit=%u tx_rates=%llu tx_events=%llu samples=%llu tx_ampdu=%llu rx_ampdu=%llu\n",
			   cfg80211_calculate_bitrate(&s->seen_tx.rate) * 100, s->seen_tx.rates,
			   s->tx_events, s->samples, s->seen_tx.ampdu, s->rx_ampdu);
	n += sysfs_emit_at(buf, n,
			   "left_behind=%llu ba_rx_start=%llu ba_rx_stop=%llu ba_tx_event=%llu ba_frames=%llu ba_refused=%llu\n",
			   s->left_behind, s->ba[0], s->ba[1], s->ba[2], s->ba[3], s->ba_refused);
	n += sysfs_emit_at(buf, n, "unsent=%llu ", s->seen_tx.unsent);
	n += sysfs_emit_at(buf, n, "expired=%llu last_expired=%*phN\n", s->seen_tx.expired,
			   (int)sizeof(s->seen_tx.last_expired), s->seen_tx.last_expired);
	n += sysfs_emit_at(buf, n, "raw_power_legacy=%d raw_power_other=%d other_rates=%llu loud=%u\n",
			   mt7932_sta_tx_power(&s->seen_tx, 0), mt7932_sta_tx_power(&s->seen_tx, 1),
			   s->seen_tx.other_rates, s->loud);
	/* Words of their own, so that nobody takes them for an address. No frame data. */
	if (s->loud)
		n += sysfs_emit_at(buf, n, "loud_from=%u loud_status=%u loud_txs=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
				   s->loud_status[0], s->loud_status[1],
				   get_unaligned_le32(s->loud_txs), get_unaligned_le32(s->loud_txs + 4),
				   get_unaligned_le32(s->loud_txs + 8), get_unaligned_le32(s->loud_txs + 12),
				   get_unaligned_le32(s->loud_txs + 16), get_unaligned_le32(s->loud_txs + 20),
				   get_unaligned_le32(s->loud_txs + 24), get_unaligned_le32(s->loud_txs + 28));
	n += sysfs_emit_at(buf, n, "ack=%llu noack=%llu last_status=%u txs=%llu unmatched=%llu\n",
			   s->ack, s->noack, s->last_status, s->txs, s->unmatched);
	for (i = 0; i < 16; i++)
		if (s->rx_mgmt[i] || s->tx_mgmt[i])
			n += sysfs_emit_at(buf, n, "mgmt%d rx=%llu tx=%llu\n", i, s->rx_mgmt[i],
					   s->tx_mgmt[i]);
	n += sysfs_emit_at(buf, n, "rx_pieces=%llu rx_joined=%llu rx_join_lost=%llu rx_polls=%llu rx_full=%llu\n",
			   s->rx_pieces, s->rx_joined, s->rx_join_lost, s->rx_polls, s->rx_full);
	n += sysfs_emit_at(buf, n, "ring_records=");
	for (i = 0; i < ARRAY_SIZE(m->rx_ring_records); i++)
		n += sysfs_emit_at(buf, n, "%llu%c", m->rx_ring_records[i],
				   i == ARRAY_SIZE(m->rx_ring_records) - 1 ? '\n' : ',');
	for (i = 0; i < ARRAY_SIZE(m->data_token); i++)
		out += READ_ONCE(m->data_token[i]);
	n += sysfs_emit_at(buf, n,
			   "tx_free_events=%llu odd_packets=%llu tx0_queued=%u waiting=%u tokens_out=%u tx_limit=%u\n",
			   s->frees, s->odd, m->tx[0].queued, skb_queue_len(&s->data_q), out,
			   s->pace.limit);
	n += sysfs_emit_at(buf, n, "tx_once=%llu tx_few=%llu tx_many=%llu tx_most=%llu ",
			   s->tried.once, s->tried.few, s->tried.many, s->tried.most);
	n += sysfs_emit_at(buf, n, "lost_short=%llu lost_long=%llu holes_open=%u bar_sent=%llu bar_errors=%llu number_jumps=%llu\n",
			   s->tried.lost_short, s->tried.lost_long, hweight8(s->hole.open),
			   s->bars, s->bar_errors, s->hole.jumps);
	n += sysfs_emit_at(buf, n, "order_same=%llu order_late=%llu order_skipped=%llu order_old_pn=%llu ",
			   s->order.same, s->order.late, s->order.skipped, s->order.old_pn);
	n += sysfs_emit_at(buf, n, "order_found=%llu order_lost=%llu order_again=%llu\n",
			   s->order.found, s->order.lost, s->order.again);
	n += sysfs_emit_at(buf, n, "rx_hw_decrypted=%llu rx_no_pn=%llu\n",
			   s->rx_hw, s->rx_no_pn);
	n += sysfs_emit_at(buf, n, "gaps=%llu silences=%llu stuck_buffers=%llu listening=%u twice=%llu foreign=%llu attempts=%u\n",
			   s->gaps, s->silences, s->stuck, s->listening, s->twice, s->foreign,
			   s->attempt);
	n += sysfs_emit_at(buf, n, "pm_linked=%u beacon_lost=%llu ",
			   s->pm_linked, s->beacon_lost);
	n += sysfs_emit_at(buf, n, "beacon_events=%llu questions=%llu unanswered=%llu ",
			   s->beacon_events, s->questions, s->unanswered);
	n += sysfs_emit_at(buf, n, "unproved=%llu standstills=%llu reports_lost=%llu ",
			   s->unproved, s->standstills, s->reports_lost);
	n += sysfs_emit_at(buf, n, "tx_never=%llu leave_waits=%llu ", s->tried.never, s->waits);
	n += sysfs_emit_at(buf, n, "known_checks=%llu knocks=%llu idle_listens=%llu\n",
			   s->checks, s->knocks, s->idles);
	n += sysfs_emit_at(buf, n, "station=%u wtbl=%u\n", s->slot.station,
			   s->slot.wtbl);
	n += sysfs_emit_at(buf, n, "refused=%lld monitored=%llu goodbyes=%llu bye_refused=%llu bye_late=%llu peer_late=%llu drain_late=%llu leave_late=%llu\n",
			   atomic64_read(&m->sta_refused), s->monitored,
			   s->tx_mgmt[10] + s->tx_mgmt[12], s->bye_refused, s->bye_late, s->peer_late, s->drain_late,
			   s->leave_late);
	spin_unlock_irqrestore(&m->response_lock, flags);
	return n;
}
static DEVICE_ATTR_ADMIN_RO(softmac_sta);

#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
/* For runs longer than the trace: kind, number, count, first and last time in ms. */
static ssize_t softmac_counts_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct mt7932 *m = dev_get_drvdata(dev);
	struct mt7932_sta *s = m->sta;
	unsigned long flags;
	unsigned int i;
	ssize_t n;

	spin_lock_irqsave(&s->trace_lock, flags);
	n = sysfs_emit(buf, "trace=%u lost=%u other=%llu\n", s->lines, s->lost, s->tally.other);
	for (i = 0; i < ARRAY_SIZE(s->tally.row) && s->tally.row[i].count; i++)
		n += sysfs_emit_at(buf, n, "%c %02x %llu %llu %llu\n", s->tally.row[i].kind,
				   s->tally.row[i].id, s->tally.row[i].count,
				   div_u64(s->tally.row[i].first, NSEC_PER_MSEC),
				   div_u64(s->tally.row[i].last, NSEC_PER_MSEC));
	spin_unlock_irqrestore(&s->trace_lock, flags);
	return n;
}
static DEVICE_ATTR_ADMIN_RO(softmac_counts);

/* Lines of a fixed length, so that a read can continue at its offset. */
static ssize_t softmac_trace_read(struct file *file, struct kobject *kobj,
				  const struct bin_attribute *attr, char *buf,
				  loff_t off, size_t count)
{
	struct mt7932 *m = dev_get_drvdata(kobj_to_dev(kobj));
	struct mt7932_sta *s = m->sta;
	size_t total = (size_t)smp_load_acquire(&s->lines) * STA_LINE, done = 0;
	char line[STA_LINE + 1];

	while (done < count && off + done < total) {
		size_t at = off + done, skip = at % STA_LINE, part;
		const struct sta_line *l = &s->trace[at / STA_LINE];
		int n;

		n = scnprintf(line, sizeof(line), "%12llu %c %04x %4u %*phN",
			      div_u64(l->ns, 1000), l->kind, l->id, l->length, l->n, l->data);
		memset(line + n, ' ', STA_LINE - n);
		line[STA_LINE - 1] = '\n';
		part = min(count - done, STA_LINE - skip);
		memcpy(buf + done, line + skip, part);
		done += part;
	}
	return done;
}
static const BIN_ATTR(softmac_trace, 0400, softmac_trace_read, NULL, STA_LINE * STA_LINES);
#endif

static void sta_reg_notify(struct wiphy *wiphy, struct regulatory_request *request)
{
	struct mt7932_sta *s = wiphy_to_ieee80211_hw(wiphy)->priv;

	mt_regulatory_update(s->m, request);
}

/* The next country's tables are about to be loaded, and nothing goes out any more. The
 * connection of the last one has to end first, and a scan as well. No lock held.
 */
bool mt_sta_leave_for_country(struct mt7932 *m)
{
	struct mt7932_sta *s = m->sta;
	bool told = false;
	unsigned int i;

	for (i = 0; s && i < STA_COUNTRY_MS / 10; i++) {
		if (!READ_ONCE(s->peer) && !READ_ONCE(s->scanning) && !(s->mon && s->listening))
			return true;
		WRITE_ONCE(s->scan_cancel, true);
		mutex_lock(&m->command_mutex);
		if (s->mon)	/* mt_sta_settled() turns it on again */
			sta_set_listen(s, false);
		if (!told && s->connected && s->vif) {
			ieee80211_connection_loss(s->vif);
			told = true;
		}
		mutex_unlock(&m->command_mutex);
		msleep(10);
	}
	return !s;
}

static int sta_rts(struct ieee80211_hw *hw, int radio_idx, u32 value)
{
	return value == (u32)-1 ? 0 : -EOPNOTSUPP;
}

/* For data, and the last one for the group's management frames. */
static const u32 sta_ciphers[] = {
	WLAN_CIPHER_SUITE_CCMP,
	WLAN_CIPHER_SUITE_GCMP,
	WLAN_CIPHER_SUITE_GCMP_256,
	WLAN_CIPHER_SUITE_AES_CMAC,
};

static u8 sta_cipher(u32 cipher)
{
	switch (cipher) {
	case WLAN_CIPHER_SUITE_CCMP:
		return MT_CIPHER_AES_CCMP;
	case WLAN_CIPHER_SUITE_GCMP:
		return MT_CIPHER_GCMP;
	case WLAN_CIPHER_SUITE_GCMP_256:
		return MT_CIPHER_GCMP_256;
	}
	return MT_CIPHER_NONE;
}

/* command_mutex held. The key of a new connection is in use once the chip shows it. To be
 * sure that it's this one, there must be none before. A key that takes the place of another
 * can't be told apart that way: until the chip has it, it uses the old one and goes on
 * counting, so nothing is sent in the clear and no number twice.
 */
static int sta_new_key(struct mt7932_sta *s, const u8 *body, size_t length, u8 cipher)
{
	unsigned long flags;
	int ret;

	if (s->key_kept) {
		/* Not over a key that a frame in the chip may still need. */
		if (!sta_all_back(s, 0))
			return -EBUSY;
		ret = sta_request(s, 0x07, body, length);
		if (!ret)
			msleep(20);	/* or the AP couldn't read the first frames */
		return ret;
	}
	spin_lock_irqsave(&s->m->response_lock, flags);
	WRITE_ONCE(s->hw_keys[4], MT_CIPHER_NONE);
	spin_unlock_irqrestore(&s->m->response_lock, flags);
	ret = sta_clear_key(s);
	if (ret)
		return ret;
	s->chip_key[s->slot.wtbl & 7] = cipher;
	return sta_request(s, 0x07, body, length) ?: sta_wait_key(s, cipher);
}

/* Whatever is sent under a pairwise key gets its packet number from the chip, and from
 * nowhere else: two that count would use a number twice. So a key that the chip doesn't
 * take is refused, and the connection with it. The keys for groups are for receiving
 * only, mac80211 has them (returning 1 says so, see SW_CRYPTO_CONTROL).
 */
static int sta_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
		       struct ieee80211_vif *vif, struct ieee80211_sta *sta,
		       struct ieee80211_key_conf *key)
{
	bool add = cmd == SET_KEY;
	struct mt7932_sta *s = hw->priv;
	u8 body[64], cipher = sta_cipher(key->cipher);
	u8 *slot = &s->hw_keys[4];
	unsigned long flags;
	int ret;

	/* The chip has one entry here for all group keys. After the AP's keys have
	 * changed between two numbers, frames with a new key fail the check, also
	 * on later connections. These frames are few, mac80211 decrypts them.
	 */
	if (!(key->flags & IEEE80211_KEY_FLAG_PAIRWISE))
		return add ? 1 : 0;
	if (add)
		wiphy_work_queue(hw->wiphy, &s->unhold_work);
	if (!cipher || key->keyidx > 3 || key->keylen > 32 || (!add && !*slot)) {
		if (add)
			sta_drop_kept_key(s);
		return -EOPNOTSUPP;
	}
	mt7932_sta_build_key(body, 0, s->bssid, add, true, key->keyidx, cipher,
			     key->key, key->keylen);
	mt7932_sta_slot_key(body, &s->slot);
	/* When it takes too long, the keys no longer fit together. The same when the chip
	 * has kept a buffer for good: nobody knows what was in it. Better join again.
	 */
	if (!add && READ_ONCE(s->authorized) &&
	    (!sta_drain(s, STA_DRAIN_MS) || READ_ONCE(s->late.lost))) {
		s->drain_late++;
		ieee80211_connection_loss(vif);
	}
	mutex_lock(&s->m->command_mutex);
	/* Authorized, so this is a change of the key and the next one follows at once. It
	 * goes over the old one. With that removed first the chip sends nothing any more.
	 */
	if (!add && READ_ONCE(s->authorized)) {
		s->key_kept = true;
		ret = 0;
	} else {
		/* From here on nothing is given to the chip that needs the key. It stays there
		 * for what the chip still has, sta_forget_ap() takes it away.
		 */
		if (!add) {
			spin_lock_irqsave(&s->m->response_lock, flags);
			WRITE_ONCE(*slot, MT_CIPHER_NONE);
			spin_unlock_irqrestore(&s->m->response_lock, flags);
		}
		ret = add ? sta_new_key(s, body, sizeof(body), cipher) : 0;
		if (add && !ret)
			WRITE_ONCE(*slot, cipher);
		if (!add || !ret)
			s->key_kept = false;
	}
	sta_pn_restart(s);	/* the numbers start again */
	WRITE_ONCE(s->proved, false);
	mutex_unlock(&s->m->command_mutex);
	memzero_explicit(body, sizeof(body));
	/* The chip has used the new key for a while. What it decrypted before that can still
	 * wait for mac80211, which gets the new key when this returns.
	 */
	if (add && !ret) {
		/* The agreements ended with the old key. */
		spin_lock_irqsave(&s->m->response_lock, flags);
		s->key_until = 0;
		mt7932_sta_run_anew(&s->run);
		s->run.single = 0;
		spin_unlock_irqrestore(&s->m->response_lock, flags);
		synchronize_irq(pci_irq_vector(s->m->pdev, 0));
		WRITE_ONCE(s->rx_old, READ_ONCE(s->rx_in));
	}
	if (add && ret) {
		sta_drop_kept_key(s);
		if (s->vif && READ_ONCE(s->authorized))
			ieee80211_connection_loss(s->vif);
	}
	return ret;
}

static void sta_statistics(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			   struct ieee80211_sta *sta, struct station_info *sinfo)
{
	struct mt7932_sta *s = hw->priv;
	unsigned long flags;

	spin_lock_irqsave(&s->m->response_lock, flags);
	if (s->seen_tx.rates && ether_addr_equal(sta->addr, s->bssid)) {
		sinfo->txrate = s->seen_tx.rate;
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
	}
	spin_unlock_irqrestore(&s->m->response_lock, flags);
}

/* Nothing to tell the firmware: either it has made the agreement already, or there
 * is none.
 */
static int sta_ampdu_action(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			    struct ieee80211_ampdu_params *params)
{
	struct mt7932_sta *s = hw->priv;
	unsigned long flags;
	int ret = 0;

	switch (params->action) {
	case IEEE80211_AMPDU_RX_START:
		spin_lock_irqsave(&s->m->response_lock, flags);
		if (!s->vif || !s->peer || !mt7932_sta_ba_start(&s->rx_ba, params->tid)) {
			s->ba_refused++;
			ret = -EOPNOTSUPP;
		}
		spin_unlock_irqrestore(&s->m->response_lock, flags);
		return ret;
	case IEEE80211_AMPDU_RX_STOP:
		spin_lock_irqsave(&s->m->response_lock, flags);
		if (s->vif && s->peer)
			sta_tell_ba(s, params->tid, mt7932_sta_ba_stop(&s->rx_ba, params->tid));
		spin_unlock_irqrestore(&s->m->response_lock, flags);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* The channel is part of what this station may address. mac80211 then leaves the AP. */
static int sta_pre_channel_switch(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
				  struct ieee80211_channel_switch *ch_switch)
{
	return -EOPNOTSUPP;
}

static const struct ieee80211_ops sta_ops = {
	.start = sta_start,
	.stop = sta_stop,
	.add_interface = sta_add,
	.remove_interface = sta_remove,
	.config = sta_config,
	.configure_filter = sta_filter,
	.bss_info_changed = sta_bss_changed,
	.sta_state = sta_state,
	.set_key = sta_set_key,
	.sta_statistics = sta_statistics,
	.conf_tx = sta_conf_tx,
	.ampdu_action = sta_ampdu_action,
	.mgd_prepare_tx = sta_prepare_tx,
	.mgd_complete_tx = sta_complete_tx,
	.set_rts_threshold = sta_rts,
	.tx = sta_tx,
	.flush = sta_flush,
	.wake_tx_queue = sta_wake_tx_queue,
	.pre_channel_switch = sta_pre_channel_switch,
	.add_chanctx = ieee80211_emulate_add_chanctx,
	.change_chanctx = ieee80211_emulate_change_chanctx,
	.remove_chanctx = ieee80211_emulate_remove_chanctx,
	.switch_vif_chanctx = ieee80211_emulate_switch_vif_chanctx,
	.hw_scan = sta_scan,
	.cancel_hw_scan = sta_cancel_scan,
};

/* As mac80211's own list for a station, without the frames that end a connection:
 * userspace can ask mac80211 to leave, but not write such a frame itself.
 */
static const struct ieee80211_txrx_stypes sta_mgmt_stypes[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_STATION] = {
		.tx = 0xffff & ~(BIT(IEEE80211_STYPE_DEAUTH >> 4) |
				 BIT(IEEE80211_STYPE_DISASSOC >> 4)),
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) | BIT(IEEE80211_STYPE_AUTH >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
};

int mt_sta_register(struct mt7932 *m)
{
	static const int rates[] = { 10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540 };
	struct ieee80211_hw *hw;
	unsigned int i, width;
	struct mt7932_sta *s;
	int ret;

	hw = ieee80211_alloc_hw(sizeof(*s), &sta_ops);
	if (!hw)
		return -ENOMEM;
	s = hw->priv;
	s->hw = hw;
	s->m = m;
	width = mt7932_sta_width(sta_width, sta_phy, 2, 36);
	if (sta_phy > MT7932_STA_HE ||
	    (width != 20 && width != 40 && width != 80) ||
	    sta_phy < (width == 80 ? MT7932_STA_VHT :
		       width == 40 ? MT7932_STA_HT : MT7932_STA_LEGACY)) {
		ieee80211_free_hw(hw);
		return -EINVAL;
	}
	/* What it came to can be read back. */
	sta_width = width;
	sta_ampdu &= sta_phy >= MT7932_STA_HT;
	s->sband = &m->band5;
	s->basic = BIT(6);
	s->join_data = kvmalloc_array(ARRAY_SIZE(s->join), MT7932_STA_JOIN_MAX, GFP_KERNEL);
	s->napi_dev = alloc_netdev_dummy(0);
	if (!s->join_data || !s->napi_dev) {
		if (s->napi_dev)
			free_netdev(s->napi_dev);
		kvfree(s->join_data);
		ieee80211_free_hw(hw);
		return -ENOMEM;
	}
#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
	s->trace = kvcalloc(STA_LINES, sizeof(*s->trace), GFP_KERNEL);
	if (!s->trace) {
		free_netdev(s->napi_dev);
		kvfree(s->join_data);
		ieee80211_free_hw(hw);
		return -ENOMEM;
	}
	spin_lock_init(&s->trace_lock);
#endif
	for (i = 0; i < ARRAY_SIZE(s->join); i++)
		s->join[i].data = s->join_data + i * MT7932_STA_JOIN_MAX;
	init_completion(&s->grant);
	init_completion(&s->scan_done);
	init_completion(&s->bye_done);
	init_completion(&s->drained);
	init_completion(&s->peer_done);
	s->late.looked = jiffies;
	skb_queue_head_init(&s->mgmt_q);
	skb_queue_head_init(&s->data_q);
	skb_queue_head_init(&s->rx_q);
	strscpy(s->napi_dev->name, "mt7932", sizeof(s->napi_dev->name));
	s->napi_dev->threaded = 1;
	netif_napi_add(s->napi_dev, &s->napi, sta_poll);
	s->other = true;		/* so the first connection has the first pair */
	s->slot = mt7932_sta_slot(false);
	INIT_WORK(&s->mgmt_work, sta_mgmt_work);
	INIT_WORK(&s->data_work, sta_data_work);
	wiphy_work_init(&s->unhold_work, sta_unhold);
	INIT_WORK(&s->off_work, sta_off_work);
	INIT_DELAYED_WORK(&s->scan_work, sta_scan_finish);
	INIT_DELAYED_WORK(&s->gap_work, sta_gap_work);
	INIT_DELAYED_WORK(&s->bar_work, sta_bar_work);
	s->bar_next = jiffies;
	INIT_DELAYED_WORK(&s->watch_work, sta_watch_work);
	INIT_DELAYED_WORK(&s->late_work, sta_late_work);
	INIT_DELAYED_WORK(&s->stall_work, sta_stall_work);
	INIT_DELAYED_WORK(&s->health_work, sta_health_work);
	INIT_WORK(&m->cal_work, mt_cal_work);

	m->wiphy = hw->wiphy;
	SET_IEEE80211_DEV(hw, &m->pdev->dev);
	SET_IEEE80211_PERM_ADDR(hw, m->mac);
	/* With one queue there is no WMM and data frames have no QoS header. With
	 * four the firmware still sorts one ring by TID.
	 */
	hw->queues = sta_phy ? IEEE80211_NUM_ACS : 1;
	hw->max_rates = 1;
	ieee80211_hw_set(hw, SIGNAL_DBM);
	ieee80211_hw_set(hw, HAS_RATE_CONTROL);
	ieee80211_hw_set(hw, MFP_CAPABLE);
	/* Only what was counted on the air, see sta_set_key(). */
	ieee80211_hw_set(hw, SW_CRYPTO_CONTROL);
	m->wiphy->cipher_suites = sta_ciphers;
	m->wiphy->n_cipher_suites = ARRAY_SIZE(sta_ciphers);
	/* mac80211 then checks a silent AP with null frames, and every one of them
	 * is tracked. Its other way, probe requests, doesn't pass the filter.
	 */
	ieee80211_hw_set(hw, REPORTS_TX_ACK_STATUS);
	ieee80211_hw_set(hw, NO_VIRTUAL_MONITOR);
	/* Works because frames are held until the chip returns their buffers. */
	wiphy_ext_feature_set(m->wiphy, NL80211_EXT_FEATURE_AQL);
	if (sta_ampdu) {
		ieee80211_hw_set(hw, AMPDU_AGGREGATION);
		ieee80211_hw_set(hw, TX_AMPDU_SETUP_IN_HW);
		hw->max_rx_aggregation_subframes = IEEE80211_MAX_AMPDU_BUF_HT;
		hw->max_tx_aggregation_subframes = sta_phy >= MT7932_STA_HE ?
			IEEE80211_MAX_AMPDU_BUF_HE : IEEE80211_MAX_AMPDU_BUF_HT;
	}
	m->wiphy->flags &= ~(WIPHY_FLAG_IBSS_RSN | WIPHY_FLAG_OFFCHAN_TX |
			     WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL | WIPHY_FLAG_PS_ON_BY_DEFAULT);
	m->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_MONITOR);
	m->wiphy->mgmt_stypes = sta_mgmt_stypes;
	m->wiphy->reg_notifier = sta_reg_notify;
	m->wiphy->regulatory_flags |= REGULATORY_COUNTRY_IE_IGNORE |
				      REGULATORY_DISABLE_BEACON_HINTS;
	/* Accepted from userspace, but every scan is passive. */
	m->wiphy->max_scan_ssids = 4;
	m->wiphy->max_scan_ie_len = 600;
	for (i = 0; i < ARRAY_SIZE(m->channels); i++) {
		struct ieee80211_channel *ch = &m->channels[i];

		ch->band = NL80211_BAND_2GHZ;
		ch->center_freq = 2412 + 5 * i;
		ch->hw_value = i + 1;
		ch->max_power = 20;
		ch->flags = IEEE80211_CHAN_NO_HT40 | IEEE80211_CHAN_NO_80MHZ |
			    IEEE80211_CHAN_NO_160MHZ;
		/* 12 and 13 have never been tried, so nobody is told that they work. */
		if (!mt7932_sta_chan(i + 1, &s->chan))
			ch->flags |= IEEE80211_CHAN_DISABLED;
	}
	memset(&s->chan, 0, sizeof(s->chan));	/* none yet */
	for (i = 0; i < ARRAY_SIZE(m->channels5); i++) {
		struct ieee80211_channel *ch = &m->channels5[i];
		unsigned int primary = mt7932_channel_5g(i);

		ch->band = NL80211_BAND_5GHZ;
		ch->center_freq = 5000 + 5 * primary;
		ch->hw_value = primary;
		ch->max_power = 20;
		/* What the country adds comes from cfg80211. */
		ch->flags = mt7932_sta_own_flags(primary, sta_width);
	}
	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		m->rates[i].bitrate = rates[i];
		m->rates[i].hw_value = i;
	}
	m->band2.band = NL80211_BAND_2GHZ;
	m->band2.channels = m->channels;
	m->band2.n_channels = ARRAY_SIZE(m->channels);
	m->band2.bitrates = m->rates;
	m->band2.n_bitrates = ARRAY_SIZE(m->rates);
	m->wiphy->bands[NL80211_BAND_2GHZ] = &m->band2;
	m->band5.band = NL80211_BAND_5GHZ;
	m->band5.channels = m->channels5;
	m->band5.n_channels = ARRAY_SIZE(m->channels5);
	m->band5.bitrates = m->rates + 4;
	m->band5.n_bitrates = ARRAY_SIZE(m->rates) - 4;
	if (sta_phy) {
		mt7932_sta_band_caps(&m->band2, &s->he[0], sta_phy);
		mt7932_sta_band_caps(&m->band5, &s->he[1], sta_phy);
	}
	m->wiphy->bands[NL80211_BAND_5GHZ] = &m->band5;
	/* The interrupt thread reads it from here on. */
	smp_store_release(&m->sta, s);
	ret = ieee80211_register_hw(hw);
	if (ret)
		return ret;
	WRITE_ONCE(m->wiphy_registered, true);
	ret = device_create_file(&m->pdev->dev, &dev_attr_softmac_sta);
#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
	if (!ret)
		ret = device_create_file(&m->pdev->dev, &dev_attr_softmac_counts);
	if (!ret)
		ret = device_create_bin_file(&m->pdev->dev, &bin_attr_softmac_trace);
#endif
	if (ret)
		return ret;
	schedule_work(&m->startup_work);
	return 0;
}

void mt_sta_stop_host(struct mt7932 *m)
{
	struct mt7932_sta *s = m->sta;

	/* The start failed before there was a station, or any work of it. */
	if (!s)
		return;
	mt_sta_close(m);
	cancel_work_sync(&m->startup_work);
	cancel_work_sync(&m->cal_work);
	if (m->wiphy_registered) {
		ieee80211_unregister_hw(s->hw);
		WRITE_ONCE(m->wiphy_registered, false);
	}
	cancel_delayed_work_sync(&s->scan_work);
	cancel_delayed_work_sync(&s->gap_work);
	cancel_delayed_work_sync(&s->bar_work);
	cancel_delayed_work_sync(&s->health_work);
	cancel_delayed_work_sync(&s->watch_work);
	/* It and data_work start each other. */
	disable_delayed_work_sync(&s->late_work);
	cancel_delayed_work_sync(&s->stall_work);
	cancel_work_sync(&s->mgmt_work);
	cancel_work_sync(&s->data_work);
	cancel_work_sync(&s->off_work);
}

void mt_sta_free(struct mt7932 *m)
{
	struct mt7932_sta *s = m->sta;

	if (!s)
		return;
#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
	device_remove_bin_file(&m->pdev->dev, &bin_attr_softmac_trace);
	device_remove_file(&m->pdev->dev, &dev_attr_softmac_counts);
#endif
	device_remove_file(&m->pdev->dev, &dev_attr_softmac_sta);
	m->sta = NULL;
	m->wiphy = NULL;
	netif_napi_del(&s->napi);
	free_netdev(s->napi_dev);
	skb_queue_purge(&s->rx_q);
	kvfree(s->join_data);
#ifdef CONFIG_MT7932_SOFTMAC_DEBUG
	kvfree(s->trace);
#endif
	ieee80211_free_hw(s->hw);
}
