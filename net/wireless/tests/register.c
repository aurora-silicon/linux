// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for registering a wiphy together with its interface
 */
#include <linux/etherdevice.h>
#include <linux/rtnetlink.h>
#include <net/cfg80211.h>
#include <kunit/test.h>
#include "../core.h"
#include "util.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

struct t_register {
	struct wiphy *wiphy;
	struct net_device *dev;
	struct wireless_dev wdev;
	struct notifier_block nb;
	bool seen, wiphy_registered, dumps_blocked;
};

/* The interface is in init_net: don't let a network manager bring it up. */
static int t_open(struct net_device *dev)
{
	return -EOPNOTSUPP;
}

static const struct net_device_ops t_netdev_ops = {
	.ndo_open = t_open,
};

/* cfg80211 wants the mandatory rates of the band */
static struct ieee80211_rate t_rates[] = {
	{ .bitrate = 10 }, { .bitrate = 20 }, { .bitrate = 55 },
	{ .bitrate = 110 }, { .bitrate = 60 }, { .bitrate = 120 },
	{ .bitrate = 240 },
};

/* Records what a dump could have seen when the interface was registered. */
static int t_netdev_event(struct notifier_block *nb, unsigned long event,
			  void *ptr)
{
	struct t_register *t = container_of(nb, struct t_register, nb);

	if (netdev_notifier_info_to_dev(ptr) != t->dev ||
	    event != NETDEV_REGISTER)
		return NOTIFY_DONE;

	t->seen = true;
	t->wiphy_registered = t->wiphy->registered;
	t->dumps_blocked = !mutex_trylock(&cfg80211_mutex);
	if (!t->dumps_blocked)
		mutex_unlock(&cfg80211_mutex);
	return NOTIFY_DONE;
}

static void t_free_netdev(void *dev)
{
	free_netdev(dev);
}

static void t_unregister_notifier(void *nb)
{
	unregister_netdevice_notifier(nb);
}

static struct t_register *t_register_init(struct kunit *test, const char *name)
{
	struct t_register *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	t->wiphy = T_WIPHY(test, *t);
	t->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
	t->wiphy->bands[NL80211_BAND_2GHZ]->bitrates = t_rates;
	t->wiphy->bands[NL80211_BAND_2GHZ]->n_bitrates = ARRAY_SIZE(t_rates);

	t->dev = alloc_etherdev(0);
	KUNIT_ASSERT_NOT_NULL(test, t->dev);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, t_free_netdev, t->dev));
	strscpy(t->dev->name, name);
	t->dev->netdev_ops = &t_netdev_ops;
	eth_hw_addr_random(t->dev);
	t->wdev.wiphy = t->wiphy;
	t->wdev.iftype = NL80211_IFTYPE_STATION;
	t->wdev.netdev = t->dev;
	t->dev->ieee80211_ptr = &t->wdev;

	t->nb.notifier_call = t_netdev_event;
	KUNIT_ASSERT_EQ(test, 0, register_netdevice_notifier(&t->nb));
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, t_unregister_notifier,
						  &t->nb));
	return t;
}

static void test_register_together(struct kunit *test)
{
	struct t_register *t = t_register_init(test, "kunit%d");

	KUNIT_ASSERT_EQ(test, 0, wiphy_register_netdev(t->wiphy, t->dev));

	/* No dump can list the wiphy before its interface is there. */
	KUNIT_EXPECT_TRUE(test, t->seen);
	KUNIT_EXPECT_TRUE(test, t->wiphy_registered);
	KUNIT_EXPECT_TRUE(test, t->dumps_blocked);
	KUNIT_EXPECT_TRUE(test, t->wdev.registered);
	KUNIT_EXPECT_FALSE(test, list_empty(&t->wiphy->wdev_list));

	unregister_netdev(t->dev);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->wiphy->wdev_list));
	wiphy_unregister(t->wiphy);
}

/* The registration fails with @error and leaves nothing behind. */
static void t_expect_refused(struct kunit *test, struct t_register *t,
			     struct net_device *dev, int error)
{
	int ret = wiphy_register_netdev(t->wiphy, dev);

	KUNIT_EXPECT_EQ(test, error, ret);
	KUNIT_EXPECT_FALSE(test, t->wiphy->registered);
	KUNIT_EXPECT_FALSE(test, t->wdev.registered);
	KUNIT_EXPECT_NE(test, t->dev->reg_state, NETREG_REGISTERED);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->wiphy->wdev_list));

	/* The cleanup must not free what is still registered. */
	if (t->dev->reg_state == NETREG_REGISTERED)
		unregister_netdev(t->dev);
	if (t->wiphy->registered)
		wiphy_unregister(t->wiphy);
}

static void test_register_netdev_fails(struct kunit *test)
{
	/* A name that is in use: loopback is always there. */
	struct t_register *t = t_register_init(test, "lo");

	t_expect_refused(test, t, t->dev, -EEXIST);
}

/* A netdev that is not set up for the wiphy is refused before anything else. */
static void test_register_bad_netdev(struct kunit *test)
{
	struct t_register *t = t_register_init(test, "kunit%d");

	kunit_warning_suppress(test) {
		t_expect_refused(test, t, NULL, -EINVAL);

		t->dev->ieee80211_ptr = NULL;
		t_expect_refused(test, t, t->dev, -EINVAL);
		t->dev->ieee80211_ptr = &t->wdev;

		t->wdev.wiphy = NULL;
		t_expect_refused(test, t, t->dev, -EINVAL);
		KUNIT_EXPECT_EQ(test, -EINVAL, wiphy_register_netdev(NULL, t->dev));
		t->wdev.wiphy = t->wiphy;

		t->dev->needs_free_netdev = true;
		t_expect_refused(test, t, t->dev, -EINVAL);
		t->dev->needs_free_netdev = false;

		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 5);
	}
	KUNIT_EXPECT_FALSE(test, t->seen);
}

static struct kunit_case register_test_cases[] = {
	KUNIT_CASE(test_register_together),
	KUNIT_CASE(test_register_netdev_fails),
	KUNIT_CASE(test_register_bad_netdev),
	{}
};

static struct kunit_suite cfg80211_register = {
	.name = "cfg80211-register",
	.test_cases = register_test_cases,
};

kunit_test_suite(cfg80211_register);
