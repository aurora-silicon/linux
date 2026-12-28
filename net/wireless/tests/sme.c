// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for connection handling
 */
#include <linux/etherdevice.h>
#include <net/cfg80211.h>
#include <kunit/test.h>
#include "../core.h"
#include "util.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

static const u8 t_bssid[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };

struct t_sme {
	struct wiphy *wiphy;
	struct net_device *dev;
	struct wireless_dev wdev;
	int connects;
};

static int t_connect_busy(struct wiphy *wiphy, struct net_device *dev,
			  struct cfg80211_connect_params *sme)
{
	struct t_sme *t = t_wiphy_ctx(wiphy);

	t->connects++;
	return -EBUSY;
}

static void t_free_netdev(void *dev)
{
	free_netdev(dev);
}

static void t_cancel_event_work(void *work)
{
	cancel_work_sync(work);
}

/* A station that is connected to, or is joining, the network "a". */
static struct t_sme *t_sme_init(struct kunit *test, bool connected)
{
	struct t_wiphy_priv *priv;
	struct t_sme *t;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);

	t->wiphy = T_WIPHY(test, *t);
	priv = wiphy_priv(t->wiphy);
	priv->ops->connect = t_connect_busy;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, t_cancel_event_work,
						  &wiphy_to_rdev(t->wiphy)->event_work));

	t->dev = alloc_etherdev(0);
	KUNIT_ASSERT_NOT_NULL(test, t->dev);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, t_free_netdev, t->dev));

	t->dev->ieee80211_ptr = &t->wdev;
	t->wdev.wiphy = t->wiphy;
	t->wdev.netdev = t->dev;
	t->wdev.iftype = NL80211_IFTYPE_STATION;
	INIT_LIST_HEAD(&t->wdev.event_list);
	spin_lock_init(&t->wdev.event_lock);
	list_add(&t->wdev.list, &t->wiphy->wdev_list);

	t->wdev.connected = connected;
	t->wdev.u.client.ssid[0] = 'a';
	t->wdev.u.client.ssid_len = 1;
	ether_addr_copy(t->wdev.u.client.connected_addr, t_bssid);
	return t;
}

static int t_connect(struct t_sme *t, const char *ssid, const u8 *prev_bssid)
{
	struct cfg80211_connect_params params = {
		.ssid = ssid,
		.ssid_len = strlen(ssid),
	};

	return cfg80211_connect(wiphy_to_rdev(t->wiphy), t->dev, &params, NULL,
				prev_bssid);
}

/*
 * The link is lost, and a roam request arrives before that event is handled.
 * If the driver refuses it, the old network must not block the next one.
 */
static void connect_busy_after_link_loss(struct kunit *test)
{
	struct t_sme *t = t_sme_init(test, true);

	wiphy_lock(t->wiphy);
	cfg80211_disconnected(t->dev, 0, NULL, 0, false, GFP_KERNEL);

	KUNIT_EXPECT_EQ(test, t_connect(t, "a", t_bssid), -EBUSY);
	KUNIT_EXPECT_FALSE(test, t->wdev.connected);
	KUNIT_EXPECT_EQ(test, t->wdev.u.client.ssid_len, 0);

	/* The driver sees this request, cfg80211 doesn't reject it. */
	KUNIT_EXPECT_EQ(test, t_connect(t, "b", NULL), -EBUSY);
	KUNIT_EXPECT_EQ(test, t->connects, 2);
	wiphy_unlock(t->wiphy);
}

/* A join that is still running keeps its SSID when a repeat is refused. */
static void connect_busy_during_join(struct kunit *test)
{
	struct t_sme *t = t_sme_init(test, false);

	wiphy_lock(t->wiphy);
	KUNIT_EXPECT_EQ(test, t_connect(t, "a", NULL), -EBUSY);
	KUNIT_EXPECT_EQ(test, t->wdev.u.client.ssid_len, 1);
	KUNIT_EXPECT_EQ(test, t_connect(t, "b", NULL), -EALREADY);
	KUNIT_EXPECT_EQ(test, t->connects, 1);
	wiphy_unlock(t->wiphy);
}

static struct kunit_case sme_test_cases[] = {
	KUNIT_CASE(connect_busy_after_link_loss),
	KUNIT_CASE(connect_busy_during_join),
	{}
};

static struct kunit_suite sme = {
	.name = "cfg80211-sme",
	.test_cases = sme_test_cases,
};

kunit_test_suite(sme);
