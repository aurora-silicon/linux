// SPDX-License-Identifier: GPL-2.0-only
/* Included by centauri_wifi.c to exercise the connect request checks. */
#include <kunit/test.h>
#include <linux/if_arp.h>
#include <linux/vmalloc.h>

struct connect_case {
	const char *name;
	enum nl80211_auth_type auth_type;
	bool privacy;
	bool key;
	bool wpa;
	bool akm;
	bool cipher;
	bool group;
	bool sae_pwd;
	bool rsn;
	int expected;
};

static const struct connect_case connect_cases[] = {
	{ "open system", NL80211_AUTHTYPE_OPEN_SYSTEM, .expected = 1 },
	{ "automatic", NL80211_AUTHTYPE_AUTOMATIC, .expected = 1 },
	{ "shared key", NL80211_AUTHTYPE_SHARED_KEY, .expected = -EINVAL },
	{ "shared key with ciphers", NL80211_AUTHTYPE_SHARED_KEY,
	  .cipher = true, .group = true, .expected = -EINVAL },
	{ "sae authentication without security", NL80211_AUTHTYPE_SAE,
	  .expected = -EINVAL },
	{ "fast transition without security", NL80211_AUTHTYPE_FT,
	  .expected = -EINVAL },
	{ "privacy without ciphers", NL80211_AUTHTYPE_OPEN_SYSTEM,
	  .privacy = true, .expected = -EINVAL },
	{ "privacy, automatic", NL80211_AUTHTYPE_AUTOMATIC,
	  .privacy = true, .expected = -EINVAL },
	{ "key", NL80211_AUTHTYPE_OPEN_SYSTEM, .key = true,
	  .expected = -EINVAL },
	{ "key with ciphers", NL80211_AUTHTYPE_OPEN_SYSTEM, .privacy = true,
	  .key = true, .cipher = true, .expected = -EINVAL },
	{ "wpa versions", NL80211_AUTHTYPE_OPEN_SYSTEM, .wpa = true,
	  .expected = 0 },
	{ "akm", NL80211_AUTHTYPE_OPEN_SYSTEM, .akm = true, .expected = 0 },
	{ "pairwise cipher", NL80211_AUTHTYPE_OPEN_SYSTEM, .cipher = true,
	  .expected = 0 },
	{ "group cipher", NL80211_AUTHTYPE_AUTOMATIC, .group = true,
	  .expected = 0 },
	{ "sae password", NL80211_AUTHTYPE_SAE, .sae_pwd = true,
	  .expected = 0 },
	{ "rsn element", NL80211_AUTHTYPE_OPEN_SYSTEM, .rsn = true,
	  .expected = 0 },
	{ "wpa2 request", NL80211_AUTHTYPE_OPEN_SYSTEM, .privacy = true,
	  .wpa = true, .akm = true, .cipher = true, .group = true,
	  .rsn = true, .expected = 0 },
};

static void connect_case_desc(const struct connect_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(connect_case, connect_cases, connect_case_desc);

static void connect_classify_test(struct kunit *test)
{
	const struct connect_case *c = test->param_value;
	static const u8 rsn_ie[] = { WLAN_EID_RSN, 2, 1, 0 };
	static const u8 key_byte;
	struct cfg80211_connect_params params = {
		.auth_type = c->auth_type,
		.privacy = c->privacy,
	};

	if (c->key) {
		params.key = &key_byte;
		params.key_len = 5;
	}
	if (c->wpa)
		params.crypto.wpa_versions = NL80211_WPA_VERSION_2;
	if (c->akm) {
		params.crypto.n_akm_suites = 1;
		params.crypto.akm_suites[0] = WLAN_AKM_SUITE_PSK;
	}
	if (c->cipher) {
		params.crypto.n_ciphers_pairwise = 1;
		params.crypto.ciphers_pairwise[0] = WLAN_CIPHER_SUITE_CCMP;
	}
	if (c->group)
		params.crypto.cipher_group = WLAN_CIPHER_SUITE_CCMP;
	if (c->sae_pwd) {
		params.crypto.sae_pwd = rsn_ie;
		params.crypto.sae_pwd_len = 8;
	}
	if (c->rsn) {
		params.ie = rsn_ie;
		params.ie_len = sizeof(rsn_ie);
	}
	KUNIT_EXPECT_EQ(test, connect_classify(&params), c->expected);
}

static void connect_band_test(struct kunit *test)
{
	/* A network without security has no SAE and no MFPC. */
	KUNIT_EXPECT_FALSE(test, connect_band_allowed(NL80211_BAND_6GHZ,
						      false, false));
	KUNIT_EXPECT_FALSE(test, connect_band_allowed(NL80211_BAND_6GHZ,
						      false, true));
	KUNIT_EXPECT_FALSE(test, connect_band_allowed(NL80211_BAND_6GHZ,
						      true, false));
	KUNIT_EXPECT_TRUE(test, connect_band_allowed(NL80211_BAND_6GHZ,
						     true, true));
	KUNIT_EXPECT_TRUE(test, connect_band_allowed(NL80211_BAND_5GHZ,
						     false, false));
	KUNIT_EXPECT_TRUE(test, connect_band_allowed(NL80211_BAND_2GHZ,
						     false, false));
}

static void connect_roam_state_test(struct kunit *test)
{
	bool leave = false;

	/* Ordinary connect while connected still returns -EALREADY. */
	KUNIT_EXPECT_EQ(test, connect_state_check(false, true, false, true,
						  false, false, false, &leave),
			-EALREADY);
	KUNIT_EXPECT_FALSE(test, leave);

	/* Roam (prev_bssid) while connected leaves the old AP first. */
	KUNIT_EXPECT_EQ(test, connect_state_check(false, true, false, true,
						  false, false, true, &leave),
			0);
	KUNIT_EXPECT_TRUE(test, leave);

	/* Roam while connected with an active scan still enters leave_first so scan is canceled. */
	KUNIT_EXPECT_EQ(test, connect_state_check(false, true, false, true,
						  true, false, true, &leave),
			0);
	KUNIT_EXPECT_TRUE(test, leave);

	/* Roam after async disconnect beat us returns -EBUSY so cfg80211 processes disconnect. */
	KUNIT_EXPECT_EQ(test, connect_state_check(false, true, false, false,
						  false, false, true, &leave),
			-EBUSY);
	KUNIT_EXPECT_FALSE(test, leave);

	/* Stopping or busy states reject roam cleanly. */
	KUNIT_EXPECT_EQ(test, connect_state_check(true, true, false, true,
						  false, false, true, &leave),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, connect_state_check(false, true, true, true,
						  false, false, true, &leave),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, connect_state_check(false, true, false, true,
						  false, true, true, &leave),
			-EBUSY);

	/* Failed roam must report cfg80211_disconnected so wdev->connected clears. */
	KUNIT_EXPECT_TRUE(test, connect_needs_disconnect(true,
							 WLAN_STATUS_UNSPECIFIED_FAILURE));
	KUNIT_EXPECT_FALSE(test, connect_needs_disconnect(true,
							  WLAN_STATUS_SUCCESS));
	KUNIT_EXPECT_FALSE(test, connect_needs_disconnect(false,
							  WLAN_STATUS_UNSPECIFIED_FAILURE));
}

struct centauri_t6050_mac_fake {
	int stop_ret;
	int cfg_rets[2];
	unsigned int stop_calls;
	unsigned int cfg_calls;
	u8 last_addr[ETH_ALEN];
};

static struct centauri_t6050_mac_fake t6050_mac_fake_ctx;

static int t6050_mac_fake_stop(struct centauri_t6050_wifi *wifi)
{
	t6050_mac_fake_ctx.stop_calls++;
	return t6050_mac_fake_ctx.stop_ret;
}

static int t6050_mac_fake_configure(struct centauri_t6050_wifi *wifi,
				    const u8 *address)
{
	unsigned int idx = t6050_mac_fake_ctx.cfg_calls++;

	memcpy(t6050_mac_fake_ctx.last_addr, address, ETH_ALEN);
	return idx < ARRAY_SIZE(t6050_mac_fake_ctx.cfg_rets) ?
		t6050_mac_fake_ctx.cfg_rets[idx] : -EINVAL;
}

static void set_mac_state_test(struct kunit *test)
{
	static const u8 old_mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	static const u8 new_mac[ETH_ALEN] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	struct centauri_t6050_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	struct net_device *netdev;
	struct sockaddr addr = { .sa_family = ARPHRD_ETHER };
	int restore;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	mutex_init(&wifi->lock);
	netdev = alloc_etherdev(sizeof(wifi));
	KUNIT_ASSERT_NOT_NULL(test, netdev);
	*(struct centauri_t6050_wifi **)netdev_priv(netdev) = wifi;
	dev_addr_set(netdev, old_mac);
	memcpy(addr.sa_data, new_mac, ETH_ALEN);

	/* Sleep/pause guards reject MAC change without clearing configured. */
	wifi->configured = true;
	wifi->transport_paused = true;
	KUNIT_EXPECT_EQ(test, net_set_mac_address(netdev, &addr), -EBUSY);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	wifi->transport_paused = false;

	wifi->host_sleep_sent = true;
	KUNIT_EXPECT_EQ(test, net_set_mac_address(netdev, &addr), -EBUSY);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	wifi->host_sleep_sent = false;

	wifi->pm_prepared = true;
	KUNIT_EXPECT_EQ(test, net_set_mac_address(netdev, &addr), -EBUSY);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	wifi->pm_prepared = false;

	wifi->command_failed = true;
	KUNIT_EXPECT_EQ(test, net_set_mac_address(netdev, &addr), -EIO);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	wifi->command_failed = false;

	/* Firmware refusal on stop leaves station configured; no restore issued. */
	t6050_mac_fake_ctx = (struct centauri_t6050_mac_fake) {
		.stop_ret = -EREMOTEIO,
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   t6050_mac_fake_stop,
					   t6050_mac_fake_configure),
			-EREMOTEIO);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.cfg_calls, 0U);

	/* Transport fault on stop clears configured and skips doomed restore. */
	t6050_mac_fake_ctx = (struct centauri_t6050_mac_fake) {
		.stop_ret = -EIO,
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   t6050_mac_fake_stop,
					   t6050_mac_fake_configure),
			-EIO);
	KUNIT_EXPECT_FALSE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.cfg_calls, 0U);

	/* Refusal on configure restores old MAC directly without second stop. */
	wifi->configured = true;
	t6050_mac_fake_ctx = (struct centauri_t6050_mac_fake) {
		.stop_ret = 0,
		.cfg_rets = { -EREMOTEIO, 0 },
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   t6050_mac_fake_stop,
					   t6050_mac_fake_configure),
			-EREMOTEIO);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.cfg_calls, 2U);
	KUNIT_EXPECT_MEMEQ(test, t6050_mac_fake_ctx.last_addr, old_mac, ETH_ALEN);

	/* Transport fault on configure skips restore and leaves configured false. */
	t6050_mac_fake_ctx = (struct centauri_t6050_mac_fake) {
		.stop_ret = 0,
		.cfg_rets = { -ETIMEDOUT, 0 },
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   t6050_mac_fake_stop,
					   t6050_mac_fake_configure),
			-ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.cfg_calls, 1U);

	/* Success stops once, configures new MAC, and keeps configured true. */
	wifi->configured = true;
	t6050_mac_fake_ctx = (struct centauri_t6050_mac_fake) {
		.stop_ret = 0,
		.cfg_rets = { 0, 0 },
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   t6050_mac_fake_stop,
					   t6050_mac_fake_configure),
			0);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, t6050_mac_fake_ctx.cfg_calls, 1U);
	KUNIT_EXPECT_MEMEQ(test, t6050_mac_fake_ctx.last_addr, new_mac, ETH_ALEN);

	free_netdev(netdev);
}

static atomic_t s2idle_test_work_runs;

static void s2idle_test_work(struct work_struct *work)
{
	atomic_inc(&s2idle_test_work_runs);
}

static void rx_poll_recheck_test(struct kunit *test)
{
	/* Clean drain followed by new RX or TX completions must reschedule NAPI. */
	KUNIT_EXPECT_TRUE(test, rx_poll_recheck_needed(false, false, false, false, false,
						       true, true, false, false));
	KUNIT_EXPECT_TRUE(test, rx_poll_recheck_needed(false, false, false, false, false,
						       false, false, true, true));
	KUNIT_EXPECT_TRUE(test, rx_poll_recheck_needed(false, false, false, false, false,
						       true, true, true, true));

	/* Idle rings after clean drain stay complete. */
	KUNIT_EXPECT_FALSE(test, rx_poll_recheck_needed(false, false, false, false, false,
							true, false, true, false));

	/* Early-stopped drains (full post ring) must not spin NAPI. */
	KUNIT_EXPECT_FALSE(test, rx_poll_recheck_needed(false, false, false, false, false,
							false, true, false, false));
	KUNIT_EXPECT_FALSE(test, rx_poll_recheck_needed(false, false, false, false, false,
							false, false, false, true));

	/* Paused, stopping, sleeping, or faulted transport must never reschedule. */
	KUNIT_EXPECT_FALSE(test, rx_poll_recheck_needed(true, false, false, false, false,
							true, true, true, true));
	KUNIT_EXPECT_FALSE(test, rx_poll_recheck_needed(false, true, false, false, false,
							true, true, true, true));
	KUNIT_EXPECT_FALSE(test, rx_poll_recheck_needed(false, false, true, false, false,
							true, true, true, true));
	KUNIT_EXPECT_FALSE(test, rx_poll_recheck_needed(false, false, false, true, false,
							true, true, true, true));
	KUNIT_EXPECT_FALSE(test, rx_poll_recheck_needed(false, false, false, false, true,
							true, true, true, true));
}

static void s2idle_resume_kick_test(struct kunit *test)
{
	struct centauri_t6050 c = {};
	struct centauri_t6050_wifi *wifi;

	KUNIT_EXPECT_TRUE(test, s2idle_resume_can_kick(true, false, false, false, false, false));
	KUNIT_EXPECT_FALSE(test, s2idle_resume_can_kick(false, false, false, false, false, false));
	KUNIT_EXPECT_FALSE(test, s2idle_resume_can_kick(true, true, false, false, false, false));
	KUNIT_EXPECT_FALSE(test, s2idle_resume_can_kick(true, false, true, false, false, false));
	KUNIT_EXPECT_FALSE(test, s2idle_resume_can_kick(true, false, false, true, false, false));
	KUNIT_EXPECT_FALSE(test, s2idle_resume_can_kick(true, false, false, false, true, false));
	KUNIT_EXPECT_FALSE(test, s2idle_resume_can_kick(true, false, false, false, false, true));

	/* NULL c->wifi is a safe no-op. */
	centauri_t6050_wifi_s2idle_resume(&c);

	wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wifi);
	mutex_init(&wifi->lock);
	INIT_WORK(&wifi->link_work, s2idle_test_work);
	c.wifi = wifi;

	/* Live configured Wi-Fi invalidates stale RSSI and schedules link_work. */
	atomic_set(&s2idle_test_work_runs, 0);
	wifi->configured = true;
	wifi->station_signal_valid = true;
	centauri_t6050_wifi_s2idle_resume(&c);
	flush_work(&wifi->link_work);
	KUNIT_EXPECT_FALSE(test, wifi->station_signal_valid);
	KUNIT_EXPECT_EQ(test, atomic_read(&s2idle_test_work_runs), 1);

	/* Paused or faulted state must stay quiesced across s2idle resume. */
	atomic_set(&s2idle_test_work_runs, 0);
	wifi->data_paused = true;
	wifi->station_signal_valid = true;
	centauri_t6050_wifi_s2idle_resume(&c);
	flush_work(&wifi->link_work);
	KUNIT_EXPECT_TRUE(test, wifi->station_signal_valid);
	KUNIT_EXPECT_EQ(test, atomic_read(&s2idle_test_work_runs), 0);

	wifi->data_paused = false;
	wifi->command_failed = true;
	centauri_t6050_wifi_s2idle_resume(&c);
	flush_work(&wifi->link_work);
	KUNIT_EXPECT_TRUE(test, wifi->station_signal_valid);
	KUNIT_EXPECT_EQ(test, atomic_read(&s2idle_test_work_runs), 0);
}

static void deauth_request_check_test(struct kunit *test)
{
	static const u8 ap_bssid[ETH_ALEN] = { 0x74, 0xf9, 0x2c, 0x74, 0xf3, 0xde };
	static const u8 other_bssid[ETH_ALEN] = { 0x68, 0xd7, 0x9a, 0x42, 0x95, 0xac };
	struct cfg80211_deauth_request req = {
		.bssid = ap_bssid,
		.reason_code = WLAN_REASON_DEAUTH_LEAVING,
	};

	/* Matching BSSID cancels an in-flight connect or tears down an active link. */
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, true, false, ap_bssid, &req), 0);
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, false, true, ap_bssid, &req), 0);

	/* Idle station or mismatched BSSID returns -ENOTCONN. */
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, false, false, ap_bssid, &req),
			-ENOTCONN);
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, true, false, other_bssid, &req),
			-ENOTCONN);

	/* Wrong netdev returns -ENODEV. */
	KUNIT_EXPECT_EQ(test, deauth_request_check(false, true, false, ap_bssid, &req),
			-ENODEV);

	/* Unsupported IEs and local_state_change are rejected with -EOPNOTSUPP. */
	req.ie_len = 4;
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, true, false, ap_bssid, &req),
			-EOPNOTSUPP);
	req.ie_len = 0;
	req.local_state_change = true;
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, true, false, ap_bssid, &req),
			-EOPNOTSUPP);
}

static void ps_take_pending(struct work_struct *work)
{
	struct centauri_t6050_wifi *wifi =
		container_of(to_delayed_work(work), struct centauri_t6050_wifi,
			     ps_work);

	atomic_xchg(&wifi->ps_pending, 0);
}

static void ps_restore_activity_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi;

	wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wifi);
	INIT_DELAYED_WORK(&wifi->ps_work, ps_take_pending);
	wifi->ps_user = true;
	wifi->ps_suppressed = true;

	/* A reply during restore leaves the request for the running worker. */
	ps_note(wifi, &wifi->ps_rx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);
	ps_note(wifi, &wifi->ps_tx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), PS_EXCHANGE);
	ps_end_hold(wifi);
	flush_delayed_work(&wifi->ps_work);
	KUNIT_EXPECT_FALSE(test, wifi->ps_suppressed);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);
}

static void ps_suspend_abort_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi;

	wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wifi);
	INIT_DELAYED_WORK(&wifi->ps_work, ps_take_pending);

	/* The first suspend cancellation left a request but no active hold. */
	atomic_set(&wifi->ps_pending, PS_BURST);
	ps_restart(wifi);
	flush_delayed_work(&wifi->ps_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);
}

static void ps_unicast_policy_test(struct kunit *test)
{
	struct centauri_wifi_ps_window tx = {}, rx = {};
	unsigned long now = HZ;
	int i;

	/* One-way keepalives amid incoming group traffic never start a hold. */
	for (i = 0; i < 4; i++, now += HZ) {
		KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 1, now, 4, false, false), 0);
		KUNIT_EXPECT_EQ(test, centauri_ps_activity(&tx, &rx, 1, now, 1, true, true), 0);
	}

	/* Stale TX and a fresh group TX cannot pair with a unicast RX. */
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&tx, &rx, 1, now, 1, false, true), 0);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 1, now, 1, true, false), 0);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&tx, &rx, 1, now + PS_WINDOW + 1, 1, true, true), 0);

	/* Either side can initiate an exchange, even across a window boundary. */
	now += HZ;
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&tx, &rx, 1, now, 1, true, true), 0);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 1, now + PS_WINDOW, 1, true, false), PS_EXCHANGE);
	now += HZ;
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 1, now, 1, true, false), 0);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&tx, &rx, 1, now, 1, true, true), PS_EXCHANGE);

	/* Two back-to-back outbound unicast TX trigger PS_EXCHANGE before a reply arrives. */
	now += HZ;
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&tx, &rx, 1, now, 1, true, true), 0);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&tx, &rx, 1, now + 1, 1, true, true), PS_EXCHANGE);

	/* Unpaired unicast RX alone does not trigger TX-pair wake. */
	now += HZ;
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 1, now, 1, true, false), 0);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 1, now + 1, 1, true, false), 0);
}

static void ps_activity_test(struct kunit *test)
{
	struct centauri_wifi_ps_window rx = {}, tx = {};
	unsigned long now = ULONG_MAX - HZ;
	int i;

	/* Sparse incoming requests with prompt replies across jiffies wrap. */
	for (i = 0; i < 3; i++, now += HZ) {
		KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 1, now, 1, true, false), 0);
		KUNIT_EXPECT_EQ(test, centauri_ps_activity(&tx, &rx, 1, now + 1, 1, true, true), PS_EXCHANGE);
	}

	/* Volume alone still triggers a hold in a single window and generation. */
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 1, now, PS_BUSY_FRAMES - 1, false, false), 0);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 2, now, 1, false, false), 0);
	now += PS_WINDOW + 1;
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 2, now, PS_BUSY_FRAMES - 1, false, false), 0);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 2, now, 1, false, false), PS_BURST);
	KUNIT_EXPECT_EQ(test, centauri_ps_activity(&rx, &tx, 2, now, 1, false, false), 0);
}

static void ps_burst_upgrade_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	wifi->ps_user = true;
	wifi->ps_suppressed = true;
	ps_note(wifi, &wifi->ps_rx, 1, true);
	ps_note(wifi, &wifi->ps_tx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), PS_EXCHANGE);
	ps_note(wifi, &wifi->ps_tx, PS_BUSY_FRAMES - 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), PS_BURST | PS_EXCHANGE);
}

static void ps_delay_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	unsigned long now = ULONG_MAX - PS_EXCHANGE_TIME / 2;
	unsigned long next = now + PS_EXCHANGE_TIME;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	wifi->ps_rx.last_unicast = now - 1;
	wifi->ps_tx.last_unicast = now;
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, now, 0, PS_EXCHANGE), PS_EXCHANGE_TIME);
	wifi->ps_suppressed = true;
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, next, 0, 0), 0UL);

	/* A late worker must not start a hold for a stale pair. */
	wifi->ps_suppressed = false;
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, next, 0, PS_EXCHANGE), 0UL);
	wifi->ps_suppressed = true;

	/* TX-pair with zero RX timestamp still computes age from TX safely across wrap. */
	wifi->ps_rx.last_unicast = 0;
	wifi->ps_tx.last_unicast = next - 1;
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, next, 0, PS_EXCHANGE), PS_EXCHANGE_TIME - 1);

	/* A new exchange near expiry buys only the remaining time. */
	wifi->ps_rx.last_unicast = next - 1;
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, next, 0, PS_EXCHANGE), PS_EXCHANGE_TIME - 1);
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, next, 0, PS_BURST | PS_EXCHANGE), PS_SAMPLE);
	wifi->ps_hold.sampled_at = next;
	wifi->ps_tx.last_unicast = next + PS_SAMPLE;
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, next + PS_SAMPLE, 2, PS_EXCHANGE), PS_SAMPLE);
	KUNIT_EXPECT_EQ(test, wifi->ps_hold.until, next + PS_IDLE_TIME);
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, next + PS_IDLE_TIME, 2, 0), 0UL);
}

static void ps_rate_renewal_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	unsigned long now = HZ;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	KUNIT_ASSERT_EQ(test, ps_delay(wifi, now, 0, PS_BURST), PS_SAMPLE);
	wifi->ps_suppressed = true;
	wifi->ps_hold.sampled_at = now;
	wifi->ps_hold.frames = 10;
	/* A second run in the same tick cannot establish a rate. */
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, now, 11, 0), PS_SAMPLE);
	KUNIT_EXPECT_EQ(test, wifi->ps_hold.until, now + PS_IDLE_TIME);

	/* Background chatter (60 fps < PS_IDLE_FRAMES) does not renew the burst hold. */
	now += HZ;
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, now, 10 + 60, 0), PS_SAMPLE);
	KUNIT_EXPECT_EQ(test, wifi->ps_hold.until, HZ + PS_IDLE_TIME);

	/* Sustained traffic at the threshold renews a volume hold. */
	wifi->ps_hold.sampled_at = now;
	wifi->ps_hold.frames = 70;
	now += HZ;
	KUNIT_EXPECT_EQ(test, ps_delay(wifi, now, 70 + PS_IDLE_FRAMES, 0), PS_SAMPLE);
	KUNIT_EXPECT_EQ(test, wifi->ps_hold.until, now + PS_IDLE_TIME);
}

static void ps_invalidate_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi;

	wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wifi);
	spin_lock_init(&wifi->data_tx_lock);
	spin_lock_init(&wifi->data_rx_lock);
	wifi->ps_user = true;
	wifi->ps_suppressed = true;
	ps_note(wifi, &wifi->ps_tx, 1, true);
	ps_note(wifi, &wifi->ps_rx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), PS_EXCHANGE);

	ps_invalidate(wifi);
	KUNIT_EXPECT_EQ(test, wifi->ps_tx.last_unicast, 0UL);
	KUNIT_EXPECT_EQ(test, wifi->ps_rx.last_unicast, 0UL);
	ps_note(wifi, &wifi->ps_tx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);

	wifi->ps_user = false;
	ps_note(wifi, &wifi->ps_rx, PS_BUSY_FRAMES, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);
}

static void ring_test_vfree(void *data)
{
	vfree(data);
}

static void ring_test_free_netdev(void *data)
{
	free_netdev(data);
}

/* A station whose rings and registers are plain memory, with Alpha running. */
static struct centauri_t6050_wifi *ring_test_alloc(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi;
	struct pci_dev *pdev;
	unsigned int i;
	void *bar;

	wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wifi);
	wifi->control = kunit_kzalloc(test, sizeof(*wifi->control), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wifi->control);
	/* The driver names its device when it reports a bad completion. */
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	pdev->dev.init_name = "centauri-t6050-test";
	wifi->control->pdev = pdev;

	bar = kunit_kzalloc(test, SZ_8K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bar);
	wifi->a.bar = (void __iomem *)bar;
	writel(2, wifi->a.bar + 8);
	wifi->a.context = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wifi->a.context);
	for (i = 0; i < ARRAY_SIZE(wifi->a.index); i++)
		wifi->a.index[i] = i * SZ_1K;
	wifi->a.window = vzalloc(CEN_ALPHA_WINDOW_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, wifi->a.window);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, ring_test_vfree,
						  wifi->a.window), 0);

	wifi->netdev = alloc_etherdev(0);
	KUNIT_ASSERT_NOT_NULL(test, wifi->netdev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, ring_test_free_netdev,
						  wifi->netdev), 0);
	mutex_init(&wifi->lock);
	spin_lock_init(&wifi->data_rx_lock);
	spin_lock_init(&wifi->data_tx_lock);
	skb_queue_head_init(&wifi->data_tx_queue);
	return wifi;
}

/* Consumed slots are posted up to the firmware's tail, never past it. */
static void refill_tail_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = ring_test_alloc(test);
	const unsigned int ring = 3;
	u16 last = ring_size[ring] - 1;

	/* Rings that were never used post nothing. */
	KUNIT_EXPECT_FALSE(test, refill_receive(wifi, ring));

	/* Three slots consumed, none released yet: all wait. */
	wifi->rx_head[ring] = last;
	wifi->rx_next[ring] = 3;
	wifi->rx_seen[ring] = 3;
	KUNIT_EXPECT_FALSE(test, refill_receive(wifi, ring));
	KUNIT_EXPECT_EQ(test, wifi->rx_head[ring], last);

	/* Two released: the head wraps and stops one short of the tail. */
	index_write(wifi, 1, ring, 2);
	KUNIT_EXPECT_TRUE(test, refill_receive(wifi, ring));
	KUNIT_EXPECT_EQ(test, wifi->rx_head[ring], 1);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 3, ring), 1);

	/* A tail ahead of the host: every consumed slot is posted. */
	index_write(wifi, 1, ring, 5);
	KUNIT_EXPECT_TRUE(test, refill_receive(wifi, ring));
	KUNIT_EXPECT_EQ(test, wifi->rx_head[ring], 2);
	KUNIT_EXPECT_FALSE(test, refill_receive(wifi, ring));
}

/*
 * With the tail late, drain() takes each message once, although the slots keep
 * their done flags, and posts the slots when the tail has moved.
 */
static void drain_late_tail_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = ring_test_alloc(test);
	const unsigned int ring = 4;
	u8 *descriptors = wifi->a.window + TR_BASE + (ring - 1) * RING_SPAN;
	u8 *packets = wifi->a.window + rx_buffer[ring];
	u16 last = ring_size[ring] - 1, slot;

	/* Every slot is done, the one never posted by an old flag. */
	for (slot = 0; slot <= last; slot++) {
		descriptors[slot * 16 + 15] = 4;
		put_unaligned_le16(24, packets + slot * BUFFER_SIZE + 0x10);
	}
	wifi->rx_head[ring] = last;
	index_write(wifi, 3, ring, last);
	KUNIT_EXPECT_TRUE(test, control_pending(wifi));

	mutex_lock(&wifi->lock);
	drain(wifi);
	drain(wifi);
	KUNIT_EXPECT_EQ(test, wifi->rx_seen[ring], last);
	KUNIT_EXPECT_EQ(test, wifi->rx_next[ring], last);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 3, ring), last);
	KUNIT_EXPECT_FALSE(test, control_pending(wifi));
	KUNIT_EXPECT_FALSE(test, refill_pending(wifi));

	/* The tail is published: a data interrupt sees it, and a drain posts. */
	index_write(wifi, 1, ring, 5);
	KUNIT_EXPECT_TRUE(test, refill_pending(wifi));
	drain(wifi);
	KUNIT_EXPECT_EQ(test, wifi->rx_seen[ring], last);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 3, ring), 4);
	KUNIT_EXPECT_FALSE(test, control_pending(wifi));
	KUNIT_EXPECT_FALSE(test, refill_pending(wifi));
	mutex_unlock(&wifi->lock);
}

/* Put an entry of 64 bytes for @cookie in @slot of completion ring 15. */
static void rx_test_completion(struct centauri_t6050_wifi *wifi, u16 slot,
			       u16 ring, u16 cookie, u32 status)
{
	u8 *entry = wifi->a.window + 0x240000 + slot * 32;

	put_unaligned_le32(ring << 16, entry);
	put_unaligned_le32(cookie | 64 << 16, entry + 4);
	put_unaligned_le32(status, entry + 8);
	put_unaligned_le32(BIT(7), entry + 12);
}

static u32 rx_test_posted(struct centauri_t6050_wifi *wifi, u16 slot)
{
	return get_unaligned_le32(wifi->a.window + 0x520000 + slot * 16 + 12);
}

static int rx_test_collect(struct centauri_t6050_wifi *wifi, int budget,
			   bool *drained)
{
	struct sk_buff_head frames;
	int done;

	__skb_queue_head_init(&frames);
	spin_lock_bh(&wifi->data_rx_lock);
	done = data_rx_collect(wifi, NULL, budget, &frames, drained);
	spin_unlock_bh(&wifi->data_rx_lock);
	return done;
}

/* A bad entry does not hold up the good one behind it, nor lose its buffer. */
static void data_rx_bad_completion_skipped_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = ring_test_alloc(test);
	const u16 last = DATA_RX_SLOTS - 1;
	bool drained;

	wifi->data_rings_open = BIT(4);
	/* A bad status, no buffer, another ring's entry, then a good one. */
	rx_test_completion(wifi, 0, 12, 1, 1);
	rx_test_completion(wifi, 1, 12, 0, 0);
	rx_test_completion(wifi, 2, 13, 3, 0);
	rx_test_completion(wifi, 3, 12, 2, 0);
	index_write(wifi, 0, 207, 4);
	/* Every buffer but one is posted, as after the ring is opened. */
	index_write(wifi, 3, 12, last);

	/* While the post ring is full, a bad entry waits, not counted yet. */
	KUNIT_EXPECT_EQ(test, rx_test_collect(wifi, 64, &drained), 0);
	KUNIT_EXPECT_FALSE(test, drained);
	KUNIT_EXPECT_EQ(test, wifi->data_rx_bad, 0);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 2, 207), 0);

	/* Bad entries use up the budget like good ones. */
	index_write(wifi, 1, 12, 4);
	KUNIT_EXPECT_EQ(test, rx_test_collect(wifi, 2, &drained), 2);
	KUNIT_EXPECT_FALSE(test, drained);
	KUNIT_EXPECT_EQ(test, rx_test_collect(wifi, 64, &drained), 2);
	KUNIT_EXPECT_TRUE(test, drained);
	KUNIT_EXPECT_EQ(test, rx_test_collect(wifi, 64, &drained), 0);

	KUNIT_EXPECT_EQ(test, index_read(wifi, 2, 207), 4);
	KUNIT_EXPECT_EQ(test, wifi->data_rx_bad, 3);
	KUNIT_EXPECT_EQ(test, wifi->netdev->stats.rx_errors, 3);
	KUNIT_EXPECT_EQ(test, wifi->data_rx_received, 1);

	/* Buffers 1 and 2 are posted once each; the other two name none. */
	KUNIT_EXPECT_EQ(test, wifi->data_rx_reposted, 2);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 3, 12), 1);
	KUNIT_EXPECT_EQ(test, rx_test_posted(wifi, last), 1);
	KUNIT_EXPECT_EQ(test, rx_test_posted(wifi, 0), 2);
	KUNIT_EXPECT_EQ(test, rx_test_posted(wifi, 1), 0);
}

/* Put a completion of ring 25 in @slot of completion ring 76. */
static void tx_test_completion(struct centauri_t6050_wifi *wifi, u16 slot,
			       u16 cookie, u16 count)
{
	u8 *entry = wifi->a.window + 0x200000 + slot * 32;

	put_unaligned_le32(25 << 16, entry);
	entry[1] = count ? BIT(0) : 0;
	put_unaligned_le16(cookie, entry + 4);
	put_unaligned_le16(count, entry + 9);
}

/* A bad completion does not hold up the good one behind it. */
static void data_tx_bad_completion_skipped_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = ring_test_alloc(test);
	bool drained;

	wifi->data_rings_open = BIT(5);
	wifi->data_tx_busy[0] = true;
	wifi->data_tx_busy[2] = true;
	wifi->data_tx_submitted = 2;
	/* No slot, slots 0 and 1 of which only 0 is busy, then slot 2. */
	tx_test_completion(wifi, 0, 0, 0);
	tx_test_completion(wifi, 1, 2, 2);
	tx_test_completion(wifi, 2, 3, 0);
	index_write(wifi, 0, 192, 3);

	spin_lock_bh(&wifi->data_tx_lock);
	data_tx_run(wifi, false, &drained);
	spin_unlock_bh(&wifi->data_tx_lock);

	KUNIT_EXPECT_TRUE(test, drained);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 2, 192), 3);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_bad, 2);
	KUNIT_EXPECT_FALSE(test, wifi->data_tx_busy[0]);
	KUNIT_EXPECT_FALSE(test, wifi->data_tx_busy[2]);
	/* Slot 0 is given up as failed, and nothing stays in flight. */
	KUNIT_EXPECT_EQ(test, wifi->data_tx_completed, 2);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_failed, 1);
	KUNIT_EXPECT_EQ(test, wifi->netdev->stats.tx_errors, 1);
	KUNIT_EXPECT_EQ(test, wifi->netdev->stats.tx_packets, 1);
}

/* An old reply behind the awaited reply must not replace its sequence. */
static void centauri_t6050_late_reply_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = ring_test_alloc(test);
	u8 reply = 0;
	unsigned int i;

	wifi->reply_capture = 41;
	wifi->reply_buffer = &reply;
	wifi->reply_capacity = sizeof(reply);
	wifi->rx_head[2] = ring_size[2] - 1;
	for (i = 0; i < 2; i++) {
		u8 *desc = wifi->a.window + TR_BASE + RING_SPAN + i * 16;
		u8 *packet = wifi->a.window + rx_buffer[2] + i * BUFFER_SIZE;

		put_unaligned_le16(i, packet + 0x0e);
		put_unaligned_le16(25, packet + 0x10);
		put_unaligned_le16(41 - i, packet + 0x12);
		put_unaligned_le32((19 - i) | BIT(30), packet + 0x14);
		packet[24] = 41 - i;
		desc[15] = 4;
	}
	index_write(wifi, 1, 2, 2);
	mutex_lock(&wifi->lock);
	drain(wifi);
	mutex_unlock(&wifi->lock);
	wifi->reply_buffer = NULL;

	KUNIT_EXPECT_EQ(test, wifi->rx_seen[2], 2U);
	KUNIT_EXPECT_TRUE(test, wifi->reply_valid);
	KUNIT_EXPECT_EQ(test, reply, 41);
	KUNIT_EXPECT_EQ(test, wifi->reply_sequence, 41);
	KUNIT_EXPECT_EQ(test, wifi->reply_status, 0);
	KUNIT_EXPECT_EQ(test, wifi->reply_command, 19U | BIT(30));
}

/* Deferred TX skb completion and RX-aware dynamic in-flight cap on t6050. */
static void data_tx_fair_backoff_and_skb_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = ring_test_alloc(test);
	const unsigned int count = DATA_TX_INFLIGHT_MAX + 48;
	unsigned int i;

	wifi->data_rings_open = BIT(5);
	wifi->connected = true;
	wifi->data_tx_completed_at = jiffies;
	set_bit(__LINK_STATE_START, &wifi->netdev->state);
	for (i = 0; i < count; i++) {
		struct sk_buff *skb = alloc_skb(ETH_ZLEN, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_put_zero(skb, ETH_ZLEN);
		skb_queue_tail(&wifi->data_tx_queue, skb);
	}

	/* Active RX lowers the cap to DATA_TX_INFLIGHT_SHARED. */
	centauri_tx_note_rx(&wifi->tx_fair, CENTAURI_TX_RX_BUSY_BYTES, jiffies);
	spin_lock_bh(&wifi->data_tx_lock);
	data_tx_run(wifi, false, NULL);
	spin_unlock_bh(&wifi->data_tx_lock);

	KUNIT_EXPECT_EQ(test, wifi->data_tx_submitted, DATA_TX_INFLIGHT_SHARED);
	KUNIT_EXPECT_NOT_NULL(test, wifi->data_tx_skb[0]);

	/* Complete the first 32 frames, then clear RX hold -> rises to solo cap. */
	tx_test_completion(wifi, 0, 32, 32);
	index_write(wifi, 1, 25, 32);
	index_write(wifi, 0, 192, 1);
	centauri_tx_fair_reset(&wifi->tx_fair);
	spin_lock_bh(&wifi->data_tx_lock);
	data_tx_run(wifi, false, NULL);
	spin_unlock_bh(&wifi->data_tx_lock);

	KUNIT_EXPECT_EQ(test, wifi->data_tx_completed, 32);
	KUNIT_EXPECT_NULL(test, wifi->data_tx_skb[0]);
	KUNIT_EXPECT_NOT_NULL(test, wifi->data_tx_skb[32]);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_submitted, DATA_TX_INFLIGHT_MAX + 32);
	KUNIT_EXPECT_EQ(test, skb_queue_len(&wifi->data_tx_queue), 16);

	clear_bit(__LINK_STATE_START, &wifi->netdev->state);
	data_tx_flush(wifi);
	data_tx_release_skbs(wifi);
	KUNIT_EXPECT_NULL(test, wifi->data_tx_skb[32]);
	KUNIT_EXPECT_TRUE(test, wifi->data_tx_busy[32]);
}

#include "../centauri_stats_test.h"
#include "../centauri_proto_test.h"
#include "../centauri_tx_test.h"

/* The fields of one TX report record, as firmware 92.4.10 sends them. */
static void tx_report_record(u8 *report, unsigned int index, u8 qdbm,
			     u8 preamble, u8 mcs, u8 bw)
{
	size_t stride = get_unaligned_le16(report + 2) / 10;
	struct cen_tx_power_record *rec =
		(void *)(report + sizeof(struct cen_tlv_hdr) + index * stride);

	rec->flags[0] = 0x27;
	rec->flags[1] = 0x23;
	rec->power_qdbm = qdbm;
	rec->preamble = preamble;
	rec->mcs = mcs;
	rec->nss_minus1 = 1;
	rec->bw = bw;
}

static void tx_rate_read_test(struct kunit *test)
{
	size_t size = sizeof(struct cen_tlv_hdr) + 10 * 32;
	struct rate_info rate = {};
	bool valid = true;
	int dbm = 0;
	u8 *report;

	report = kunit_kzalloc(test, size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, report);
	put_unaligned_le16(0xf920, report);
	put_unaligned_le16(10 * 32, report + 2);

	/* No transmission yet. */
	KUNIT_EXPECT_FALSE(test, tx_rate_read(report, size, &rate, &dbm, &valid));
	KUNIT_EXPECT_FALSE(test, valid);

	/* An HE frame at 15 dBm, then EHT-MCS 7 at 160 MHz and 12.25 dBm. */
	tx_report_record(report, 0, 60, 5, 9, 2);
	tx_report_record(report, 1, 49, 11, 7, 3);
	KUNIT_EXPECT_TRUE(test, tx_rate_read(report, size, &rate, &dbm, &valid));
	KUNIT_EXPECT_TRUE(test, valid);
	KUNIT_EXPECT_EQ(test, dbm, 12);
	KUNIT_EXPECT_EQ(test, rate.flags, RATE_INFO_FLAGS_EHT_MCS);
	KUNIT_EXPECT_EQ(test, rate.mcs, 7);
	KUNIT_EXPECT_EQ(test, rate.nss, 2);
	KUNIT_EXPECT_EQ(test, rate.bw, RATE_INFO_BW_160);

	/* The rate without its power: not the power of the other record. */
	tx_report_record(report, 1, 0, 11, 7, 3);
	KUNIT_EXPECT_TRUE(test, tx_rate_read(report, size, &rate, &dbm, &valid));
	KUNIT_EXPECT_FALSE(test, valid);

	/* The highest power there is, and the first value that is none. */
	tx_report_record(report, 1, 127, 11, 7, 3);
	KUNIT_EXPECT_TRUE(test, tx_rate_read(report, size, &rate, &dbm, &valid));
	KUNIT_EXPECT_TRUE(test, valid);
	KUNIT_EXPECT_EQ(test, dbm, 31);
	tx_report_record(report, 1, 128, 11, 7, 3);
	KUNIT_EXPECT_TRUE(test, tx_rate_read(report, size, &rate, &dbm, &valid));
	KUNIT_EXPECT_FALSE(test, valid);

	/* A report of another length is not read. */
	tx_report_record(report, 1, 49, 11, 7, 3);
	put_unaligned_le16(10 * 32 - 4, report + 2);
	valid = true;
	KUNIT_EXPECT_FALSE(test, tx_rate_read(report, size, &rate, &dbm, &valid));
	KUNIT_EXPECT_FALSE(test, valid);

	/* The short records. */
	memset(report + sizeof(struct cen_tlv_hdr), 0, 10 * 32);
	put_unaligned_le16(10 * 28, report + 2);
	tx_report_record(report, 0, 60, 5, 9, 2);
	tx_report_record(report, 1, 35, 11, 4, 3);
	KUNIT_EXPECT_TRUE(test, tx_rate_read(report, size, &rate, &dbm, &valid));
	KUNIT_EXPECT_TRUE(test, valid);
	KUNIT_EXPECT_EQ(test, dbm, 8);
	KUNIT_EXPECT_EQ(test, rate.mcs, 4);
}

struct tx_power_query {
	struct work_struct work;
	struct completion done;
	struct wiphy *wiphy;
	struct wireless_dev *wdev;
	int ret;
};

static void tx_power_query_work(struct work_struct *work)
{
	struct tx_power_query *query =
		container_of(work, struct tx_power_query, work);
	int dbm;

	query->ret = wifi_get_tx_power(query->wiphy, query->wdev, -1, 0, &dbm);
	complete(&query->done);
}

/* While a join holds wifi->lock, a query has to answer without it. */
static void tx_power_during_join_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = ring_test_alloc(test);
	struct tx_power_query query = { .wdev = &wifi->wdev };
	unsigned long left;

	query.wiphy = kunit_kzalloc(test, sizeof(*query.wiphy) + sizeof(wifi),
				    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, query.wiphy);
	*(struct centauri_t6050_wifi **)wiphy_priv(query.wiphy) = wifi;
	init_completion(&query.done);
	INIT_WORK_ONSTACK(&query.work, tx_power_query_work);

	wifi->connecting = true;
	mutex_lock(&wifi->lock);
	schedule_work(&query.work);
	left = wait_for_completion_timeout(&query.done, 5 * HZ);
	mutex_unlock(&wifi->lock);
	flush_work(&query.work);
	destroy_work_on_stack(&query.work);

	KUNIT_EXPECT_GT(test, left, 0UL);
	KUNIT_EXPECT_EQ(test, query.ret, -ENODATA);
}

struct nl80211_join_query {
	struct work_struct work;
	struct completion done;
	struct wiphy *wiphy;
	struct centauri_t6050_wifi *wifi;
	int get_station_ret;
	int dump_station_ret;
	int dump_survey_ret;
};

static void nl80211_join_query_work(struct work_struct *work)
{
	struct nl80211_join_query *q =
		container_of(work, struct nl80211_join_query, work);
	static const u8 mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	struct station_info sinfo = {};
	struct survey_info survey = {};
	u8 dump_mac[ETH_ALEN] = {};

	q->get_station_ret = wifi_get_station(q->wiphy, &q->wifi->wdev, mac, &sinfo);
	q->dump_station_ret = wifi_dump_station(q->wiphy, &q->wifi->wdev, 0, dump_mac, &sinfo);
	q->dump_survey_ret = wifi_dump_survey(q->wiphy, q->wifi->netdev, 0, &survey);
	complete(&q->done);
}

/* While a join holds wifi->lock, station and survey queries answer without it too. */
static void nl80211_queries_during_join_test(struct kunit *test)
{
	struct centauri_t6050_wifi *wifi = ring_test_alloc(test);
	struct nl80211_join_query q = { .wifi = wifi };
	unsigned long left;

	q.wiphy = kunit_kzalloc(test, sizeof(*q.wiphy) + sizeof(wifi),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, q.wiphy);
	*(struct centauri_t6050_wifi **)wiphy_priv(q.wiphy) = wifi;
	init_completion(&q.done);
	INIT_WORK_ONSTACK(&q.work, nl80211_join_query_work);

	wifi->connecting = true;
	mutex_lock(&wifi->lock);
	schedule_work(&q.work);
	left = wait_for_completion_timeout(&q.done, 5 * HZ);
	mutex_unlock(&wifi->lock);
	flush_work(&q.work);
	destroy_work_on_stack(&q.work);

	KUNIT_EXPECT_GT(test, left, 0UL);
	KUNIT_EXPECT_EQ(test, q.get_station_ret, -ENOENT);
	KUNIT_EXPECT_EQ(test, q.dump_station_ret, -ENOENT);
	KUNIT_EXPECT_EQ(test, q.dump_survey_ret, -ENOENT);
}

static struct kunit_case centauri_t6050_wifi_test_cases[] = {
	KUNIT_CASE(centauri_stats_noise_test),
	KUNIT_CASE(centauri_stats_counters_test),
	KUNIT_CASE(centauri_proto_band_test),
	KUNIT_CASE(centauri_proto_channel_test),
	KUNIT_CASE(centauri_proto_rsn_test),
	KUNIT_CASE(centauri_proto_tlv_test),
	KUNIT_CASE(centauri_tx_fair_rx_policy_test),
	KUNIT_CASE(data_tx_fair_backoff_and_skb_test),
	KUNIT_CASE(centauri_t6050_late_reply_test),
	KUNIT_CASE(ps_unicast_policy_test),
	KUNIT_CASE(ps_invalidate_test),
	KUNIT_CASE(ps_activity_test),
	KUNIT_CASE(ps_delay_test),
	KUNIT_CASE(ps_rate_renewal_test),
	KUNIT_CASE(ps_burst_upgrade_test),
	KUNIT_CASE(ps_suspend_abort_test),
	KUNIT_CASE(ps_restore_activity_test),
	KUNIT_CASE_PARAM(connect_classify_test, connect_case_gen_params),
	KUNIT_CASE(connect_band_test),
	KUNIT_CASE(connect_roam_state_test),
	KUNIT_CASE(deauth_request_check_test),
	KUNIT_CASE(rx_poll_recheck_test),
	KUNIT_CASE(refill_tail_test),
	KUNIT_CASE(drain_late_tail_test),
	KUNIT_CASE(data_rx_bad_completion_skipped_test),
	KUNIT_CASE(data_tx_bad_completion_skipped_test),
	KUNIT_CASE(s2idle_resume_kick_test),
	KUNIT_CASE(set_mac_state_test),
	KUNIT_CASE(tx_rate_read_test),
	KUNIT_CASE(tx_power_during_join_test),
	KUNIT_CASE(nl80211_queries_during_join_test),
	{}
};

static struct kunit_suite centauri_t6050_wifi_test_suite = {
	.name = "centauri_t6050_wifi",
	.test_cases = centauri_t6050_wifi_test_cases,
};

kunit_test_suite(centauri_t6050_wifi_test_suite);
