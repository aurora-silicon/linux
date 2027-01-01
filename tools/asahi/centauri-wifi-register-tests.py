#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Execute the N1 driver's Wi-Fi registration against a mock cfg80211 and firmware.

The mock userspace does what iwd does: it lists the interfaces of a new wiphy
as soon as cfg80211 lets it, and it does not look again. No kernel build or
hardware is needed.
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

SRC = "drivers/net/wireless/apple/centauri/centauri_wifi.c"
TOGETHER = "wiphy_register_netdev(wifi->wiphy, wifi->netdev)"


def block(source, head):
    """The production function that starts with `head`, braces balanced."""
    match = re.search(r"^" + re.escape(head) + r"\([^;]*?\)\n\{", source, re.M)
    if not match:
        raise RuntimeError(f"production function missing: {head}")
    depth, end = 1, match.end()
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


PRELUDE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1u << (n))
#define GFP_KERNEL 0
#define IFNAMSIZ 16
#define ETH_DATA_LEN 1500
#define CEN_SCAN_SSIDS_MAX 4
#define CFG80211_MAX_NUM_AKM_SUITES 10
#define NL80211_IFTYPE_STATION 2
#define WIPHY_FLAG_SPLIT_SCAN_6GHZ 1
#define CFG80211_SIGNAL_TYPE_MBM 1
#define NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK 1
#define NL80211_EXT_FEATURE_SAE_OFFLOAD 2
#define NETIF_F_SG 1
#define dev_info(...) ((void)0)
#define dev_warn(...) ((void)0)
#define dev_err(...) ((void)0)
#define mutex_init(l) ((void)0)
#define mutex_lock(l) do { assert(!wifi_locked); wifi_locked = true; } while (0)
#define mutex_unlock(l) do { assert(wifi_locked); wifi_locked = false; } while (0)
#define spin_lock_init(l) ((void)0)
#define skb_queue_head_init(q) ((void)0)
#define INIT_WORK(w, f) ((void)0)
#define INIT_DELAYED_WORK(w, f) ((void)0)
#define smp_store_release(p, v) (*(p) = (v))
#define strscpy(d, s, n) snprintf(d, n, "%s", s)
#define netif_napi_add(d, n, f) ((void)0)
#define set_wiphy_dev(w, d) ((void)0)
#define SET_NETDEV_DEV(n, d) ((void)0)
#define wiphy_ext_feature_set(w, f) ((void)0)
#define device_property_read_bool(d, n) true
#define device_wakeup_enable(d) ((void)0)
#define debugfs_create_file(...) NULL
#define debugfs_create_blob(...) ((void)0)

struct device { int unused; };
struct pci_dev { struct device dev; };
struct wiphy {
	void *priv;
	bool registered;
	u32 interface_modes, max_scan_ssids, max_scan_ie_len, flags;
	u32 signal_type, n_cipher_suites, n_akm_suites, max_num_akm_suites;
	bool support_mbssid;
	const void *reg_notifier, *wowlan;
	const u32 *cipher_suites, *akm_suites;
	void *debugfsdir;
};
struct wireless_dev { struct wiphy *wiphy; int iftype; struct net_device *netdev; };
struct net_device {
	void *priv;
	bool registered;
	struct wireless_dev *ieee80211_ptr;
	const void *netdev_ops, *ethtool_ops;
	char name[IFNAMSIZ];
	int max_mtu;
	u32 hw_features, features;
};
struct centauri_wifi;
struct centauri { struct pci_dev *pdev; struct centauri_wifi *wifi; void *debug; };
struct centauri_proto_caps { int link_tlv; };
struct centauri_wifi {
	struct centauri *control;
	struct centauri_proto_caps proto;
	struct wiphy *wiphy;
	struct net_device *netdev;
	struct wireless_dev wdev;
	bool configured, country_valid;
	u8 country[2];
	int a;
	void *awdl;
	void *data_probe_file, *data_status_file, *data_rx_snapshot_file, *station_stats_file;
	void *rx_crypto_stats_file, *dot11_mib_stats_file, *tx_power_report_file, *country_file;
	void *link_status_file, *tx_config_file, *host_wakeup_file, *fwlog_start_file;
	void *fwlog_status_file, *fwlog_buffer_file, *fwlog_ack_file;
};
static const u32 cipher_suites[1], akm_suites[1];
static const int wifi_ops, net_ops, centauri_ethtool_ops, centauri_wowlan_support;
static void wifi_regulatory(void) { }

static struct wiphy the_wiphy;
static struct net_device the_netdev;
static int netdev_error, commands, hints, unregisters, applied;
static bool looked, found, wiphy_locked, wifi_locked;

/* Called wherever another task can run with the cfg80211 locks free. */
static void userspace(void)
{
	if (!the_wiphy.registered || looked)
		return;
	looked = true;
	found = the_netdev.registered;
}

static void *kzalloc(size_t size, int gfp) { return calloc(1, size); }
static struct wiphy *wiphy_new(const void *ops, size_t size)
{ the_wiphy.priv = calloc(1, size); return &the_wiphy; }
static struct net_device *alloc_etherdev(size_t size)
{ the_netdev.priv = calloc(1, size); return &the_netdev; }
static void *wiphy_priv(struct wiphy *w) { return w->priv; }
static void *netdev_priv(struct net_device *n) { return n->priv; }
/* cfg80211 calls the driver with the wiphy lock held, so it is always the outer one. */
static void wiphy_lock(struct wiphy *w)
{ userspace(); assert(!wiphy_locked && !wifi_locked); wiphy_locked = true; }
static void wiphy_unlock(struct wiphy *w)
{ assert(wiphy_locked && !wifi_locked); wiphy_locked = false; userspace(); }

__attribute__((unused)) static int wiphy_register(struct wiphy *w)
{
	w->registered = true;
	userspace();
	return 0;
}

static int netdev_add(struct net_device *n)
{
	assert(n->ieee80211_ptr && n->ieee80211_ptr->wiphy == &the_wiphy);
	assert(n->ieee80211_ptr->netdev == n && n->netdev_ops && n->ethtool_ops);
	assert(!strcmp(n->name, "wlan%d") && n->max_mtu == ETH_DATA_LEN);
	if (!netdev_error)
		n->registered = true;
	return netdev_error;
}

__attribute__((unused)) static int register_netdev(struct net_device *n)
{
	int ret;

	userspace();
	ret = netdev_add(n);
	userspace();
	return ret;
}

__attribute__((unused)) static int wiphy_register_netdev(struct wiphy *w, struct net_device *n)
{
	int ret = netdev_add(n);

	w->registered = !ret;
	userspace();
	return ret;
}

static int centauri_alpha_resources(struct centauri *c, int *a) { return 0; }
static void centauri_wifi_set_address(struct centauri_wifi *wifi) { }
static int radio_start(struct centauri_wifi *wifi) { wifi->configured = true; return 0; }
static void bands_init(struct centauri_wifi *wifi) { }
/* A scan reads the channel flags under wifi->lock, cfg80211 under the wiphy lock. */
static void channels_apply(struct centauri_wifi *wifi)
{ assert(wiphy_locked && wifi_locked); applied++; }
static int centauri_awdl_register(struct centauri_wifi *wifi, void **awdl) { return 0; }
static struct centauri_proto_caps centauri_proto_or_default(const struct centauri_proto_caps *p)
{ return *p; }
static bool country_code_valid(const u8 *country, size_t size) { return true; }

/* A firmware command sleeps until its reply is there. */
static int command(struct centauri_wifi *wifi, u32 opcode, const void *payload, size_t size)
{
	assert(opcode == 10);
	userspace();
	commands++;
	memcpy(wifi->country, "DE", 2);
	wifi->country_valid = true;
	return 0;
}

static int regulatory_hint(struct wiphy *w, const char *alpha2)
{
	assert(w->registered && !strcmp(alpha2, "DE"));
	hints++;
	return 0;
}

static void centauri_wifi_unregister(struct centauri *c)
{
	unregisters++;
	assert(!the_netdev.registered);
	free(c->wifi);
	c->wifi = NULL;
}
'''

TESTS = r'''
int main(void)
{
	static const struct centauri_proto_caps proto = { .link_tlv = 385 };
	struct pci_dev pdev = {};
	struct centauri c = { .pdev = &pdev };

	assert(!centauri_wifi_register(&c, &proto));
	assert(the_wiphy.registered && the_netdev.registered);
	/* The country still reaches cfg80211. */
	assert(commands == 1 && hints == 1 && !unregisters);
	assert(applied == 1 && !wiphy_locked && !wifi_locked);
	/* A new wiphy has its interface when userspace first looks. */
	assert(looked && found);

	/* A netdev that cannot be registered fails the whole registration. */
	memset(&the_wiphy, 0, sizeof(the_wiphy));
	memset(&the_netdev, 0, sizeof(the_netdev));
	netdev_error = -ENFILE;
	assert(centauri_wifi_register(&c, &proto) == -ENFILE);
	assert(unregisters == 1 && !c.wifi);
	puts("N1 Wi-Fi registration: PASS");
	return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--negative-control", action="store_true",
                        help="register the wiphy and the netdev in two steps; the test must fail")
    args = parser.parse_args()
    source = (Path(__file__).resolve().parents[2] / SRC).read_text()
    register = block(source, "int centauri_wifi_register")
    if args.negative_control:
        if register.count(TOGETHER) != 1:
            raise RuntimeError("the joint registration is missing")
        register = register.replace(TOGETHER, "wiphy_register(wifi->wiphy) ?: register_netdev(wifi->netdev)")
    code = "\n".join((PRELUDE, "#define CONFIG_PM 1",
                      block(source, "static void wifi_hint_country"), register, TESTS))
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "register.c"
        path.write_text(code)
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-variable", "-g",
                        "-o", path.with_suffix(""), path], check=True)
        return subprocess.run([path.with_suffix("")]).returncode


if __name__ == "__main__":
    sys.exit(1 if main() else 0)
