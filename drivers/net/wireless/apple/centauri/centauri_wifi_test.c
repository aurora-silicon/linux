// SPDX-License-Identifier: GPL-2.0-only
/* Included by centauri_wifi.c to exercise the statistics reply handler. */
#include <kunit/test.h>

/* A reply to command 0xb0001 carrying one TLV of @length bytes. */
static void centauri_stats_reply(struct centauri_wifi *wifi, u8 *packet,
				 u16 size, u16 tag, u16 length)
{
	memset(packet, 0, size);
	put_unaligned_le16(tag, packet + 24);
	put_unaligned_le16(length, packet + 26);
	record_stats_reply(wifi, packet, size, 0);
}

static void centauri_station_stats_len_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	u8 *packet = kunit_kzalloc(test, BUFFER_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	KUNIT_ASSERT_NOT_NULL(test, packet);

	centauri_stats_reply(wifi, packet, 28 + 752, 0xf928, 752);
	KUNIT_ASSERT_TRUE(test, wifi->station_stats_valid);
	KUNIT_EXPECT_EQ(test, wifi->station_stats_len, 752);

	/* A later reply with another record leaves the counters as they were. */
	centauri_stats_reply(wifi, packet, 28, 0xf921, U16_MAX);
	KUNIT_EXPECT_EQ(test, wifi->stats_length, U16_MAX);
	KUNIT_EXPECT_TRUE(test, wifi->station_stats_valid);
	KUNIT_EXPECT_EQ(test, wifi->station_stats_len, 752);
	KUNIT_EXPECT_LE(test, wifi->station_stats_len, sizeof(wifi->station_stats));

	centauri_stats_reply(wifi, packet, 28 + 888, 0xf928, 888);
	KUNIT_EXPECT_EQ(test, wifi->station_stats_len, 888);

	/* An unsupported counter record length is not recorded. */
	centauri_stats_reply(wifi, packet, 28 + 900, 0xf928, 900);
	KUNIT_EXPECT_EQ(test, wifi->station_stats_len, 888);
}

static void centauri_connect_state_guards_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	struct wiphy *wiphy = kunit_kzalloc(test, sizeof(*wiphy) + sizeof(wifi), GFP_KERNEL);
	struct cfg80211_connect_params params = {
		.ssid = "test",
		.ssid_len = 4,
		.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM,
	};

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	mutex_init(&wifi->lock);
	*(struct centauri_wifi **)wiphy_priv(wiphy) = wifi;

	wifi->configured = true;
	wifi->connected = true;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EALREADY);

	wifi->connected = false;
	wifi->disconnect_pending = true;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);
	KUNIT_EXPECT_EQ(test, wifi_scan(wiphy, NULL), -EBUSY);

	wifi->disconnect_pending = false;
	wifi->connecting = true;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);

	wifi->connecting = false;
	wifi->configured = false;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);

	wifi->stopping = true;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -ENODEV);
}

static void centauri_connect_roam_state_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	struct wiphy *wiphy = kunit_kzalloc(test, sizeof(*wiphy) + sizeof(wifi), GFP_KERNEL);
	static const u8 prev_bssid[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	struct cfg80211_connect_params params = {
		.ssid = "test",
		.ssid_len = 4,
		.prev_bssid = prev_bssid,
		.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM,
	};
	bool leave = false;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	mutex_init(&wifi->lock);
	*(struct centauri_wifi **)wiphy_priv(wiphy) = wifi;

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

	/* Roam after an async disconnect cleared connected returns -EBUSY. */
	wifi->configured = true;
	wifi->connected = false;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);

	/* Failed roam must report cfg80211_disconnected so wdev->connected clears. */
	KUNIT_EXPECT_TRUE(test, connect_needs_disconnect(true,
							 WLAN_STATUS_UNSPECIFIED_FAILURE));
	KUNIT_EXPECT_FALSE(test, connect_needs_disconnect(true,
							  WLAN_STATUS_SUCCESS));
	KUNIT_EXPECT_FALSE(test, connect_needs_disconnect(false,
							  WLAN_STATUS_UNSPECIFIED_FAILURE));
}

static struct kunit_case centauri_wifi_cases[] = {
	KUNIT_CASE(centauri_station_stats_len_test),
	KUNIT_CASE(centauri_connect_state_guards_test),
	KUNIT_CASE(centauri_connect_roam_state_test),
	{}
};

static struct kunit_suite centauri_wifi_suite = {
	.name = "apple-centauri-wifi",
	.test_cases = centauri_wifi_cases,
};

kunit_test_suite(centauri_wifi_suite);
