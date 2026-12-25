// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2023 Daniel Berlin
 */

/* This file handles firmware-side interface creation */

#include <linux/kernel.h>
#include <linux/etherdevice.h>
#include <linux/hex.h>
#include <linux/module.h>
#include <linux/vmalloc.h>
#include <net/cfg80211.h>
#include <net/netlink.h>

#include <brcmu_utils.h>
#include <defs.h>
#include "cfg80211.h"
#include "debug.h"
#include "fwil.h"
#include "proto.h"
#include "bus.h"
#include "common.h"
#include "interface_create.h"

/* Creating a usable AWDL interface requires interface_create flags
 * MAC_USE | IF_INDEX_USE | BSSID_USE together with an explicit BSSID and
 * an interface index (BRCMF_AWDL_CREATE_FLAGS, BRCMF_AWDL_IF_INDEX);
 * brcmfmac otherwise sends MAC_USE alone, which the firmware accepts but
 * leaves the AWDL iovars unusable. The default BSSID is the fixed one that
 * every AWDL node uses, so peers accept the interface's frames; awdl_bssid
 * can override it at module load only.
 */
static char *brcmf_awdl_bssid = "00:25:00:ff:94:73";
module_param_named(awdl_bssid, brcmf_awdl_bssid, charp, 0444);
MODULE_PARM_DESC(awdl_bssid, "interface_create BSSID for AWDL (default: the fixed AWDL BSSID)");

#define BRCMF_INTERFACE_CREATE_VER_1 1
#define BRCMF_INTERFACE_CREATE_VER_2 2
#define BRCMF_INTERFACE_CREATE_VER_3 3
#define BRCMF_INTERFACE_CREATE_VER_MAX BRCMF_INTERFACE_CREATE_VER_3

/* These sets of flags specify whether to use various fields in the interface create structures */

/* This is only used with version 0 or 1 */
#define BRCMF_INTERFACE_CREATE_STA (0 << 0)
#define BRCMF_INTERFACE_CREATE_AP (1 << 0)

#define BRCMF_INTERFACE_MAC_DONT_USE (0 << 1)
#define BRCMF_INTERFACE_MAC_USE (1 << 1)

#define BRCMF_INTERFACE_WLC_INDEX_DONT_USE (0 << 2)
#define BRCMF_INTERFACE_WLC_INDEX_USE (1 << 2)

#define BRCMF_INTERFACE_IF_INDEX_DONT_USE (0 << 3)
#define BRCMF_INTERFACE_IF_INDEX_USE (1 << 3)

#define BRCMF_INTERFACE_BSSID_DONT_USE (0 << 4)
#define BRCMF_INTERFACE_BSSID_USE (1 << 4)

/* interface_create flags and interface index of an AWDL interface */
#define BRCMF_AWDL_CREATE_FLAGS (BRCMF_INTERFACE_MAC_USE | \
				 BRCMF_INTERFACE_IF_INDEX_USE | \
				 BRCMF_INTERFACE_BSSID_USE)
#define BRCMF_AWDL_IF_INDEX 2

/*
 * From revision >= 2 Bit 0 of flags field will not be used  for STA or AP interface creation.
 * "iftype" field shall be used for identifying the interface type.
 */
enum brcmf_interface_type {
	BRCMF_INTERFACE_TYPE_STA = 0,
	BRCMF_INTERFACE_TYPE_AP = 1,
	BRCMF_INTERFACE_TYPE_AWDL = 2,
	BRCMF_INTERFACE_TYPE_NAN = 3,
	BRCMF_INTERFACE_TYPE_P2P_GO = 4,
	BRCMF_INTERFACE_TYPE_P2P_GC = 5,
	BRCMF_INTERFACE_TYPE_P2P_DISC = 6,
	BRCMF_INTERFACE_TYPE_IBSS = 7,
	BRCMF_INTERFACE_TYPE_MESH = 8
};


/* All sources treat these structures as being host endian.
 * However, firmware treats it as little endian, so we do as well */

struct brcmf_interface_create_v1 {
	__le16 ver; /* structure version */
	u8 pad1[2];
	__le32 flags; /* flags for operation */
	u8 mac_addr[ETH_ALEN]; /* MAC address */
	u8 pad2[2];
	__le32 wlc_index; /* optional for wlc index */
};

struct brcmf_interface_create_v2 {
	__le16 ver; /* structure version */
	u8 pad1[2];
	__le32 flags; /* flags for operation */
	u8 mac_addr[ETH_ALEN]; /* MAC address */
	u8 iftype; /* type of interface created */
	u8 pad2;
	u32 wlc_index; /* optional for wlc index */
};

struct brcmf_interface_create_v3 {
	__le16 ver; /* structure version */
	__le16 len; /* length of structure + data */
	__le16 fixed_len; /* length of structure */
	u8 iftype; /* type of interface created */
	u8 wlc_index; /* optional for wlc index */
	__le32 flags; /* flags for operation */
	u8 mac_addr[ETH_ALEN]; /* MAC address */
	u8 bssid[ETH_ALEN]; /* optional for BSSID */
	u8 if_index; /* interface index request */
	u8 pad[3];
	u8 data[]; /* Optional for specific data */
};

static int brcmf_get_first_free_bsscfgidx(struct brcmf_pub *drvr)
{
	int bsscfgidx;

	for (bsscfgidx = 0; bsscfgidx < BRCMF_MAX_IFS; bsscfgidx++) {
		/* bsscfgidx 1 is reserved for legacy P2P */
		if (bsscfgidx == 1)
			continue;
		if (!drvr->iflist[bsscfgidx])
			return bsscfgidx;
	}

	return -ENOMEM;
}

static void brcmf_set_vif_sta_macaddr(struct brcmf_if *ifp, u8 *mac_addr)
{
	u8 mac_idx = ifp->drvr->sta_mac_idx;

	/* set difference MAC address with locally administered bit */
	memcpy(mac_addr, ifp->mac_addr, ETH_ALEN);
	mac_addr[0] |= 0x02;
	mac_addr[3] ^= mac_idx ? 0xC0 : 0xA0;
	mac_idx++;
	mac_idx = mac_idx % 2;
	ifp->drvr->sta_mac_idx = mac_idx;
}

static int brcmf_cfg80211_request_if_internal(struct brcmf_if *ifp, u32 version,
					      enum brcmf_interface_type if_type,
					      u8 *macaddr)
{
	bool awdl = if_type == BRCMF_INTERFACE_TYPE_AWDL;

	switch (version) {
	case BRCMF_INTERFACE_CREATE_VER_1: {
		struct brcmf_interface_create_v1 iface_v1 = {};
		u32 flags;

		switch (if_type) {
		case BRCMF_INTERFACE_TYPE_STA:
			flags = BRCMF_INTERFACE_CREATE_STA;
			break;
		case BRCMF_INTERFACE_TYPE_AP:
			flags = BRCMF_INTERFACE_CREATE_AP;
			break;
		default:
			bphy_err(ifp->drvr,
				 "Unsupported interface type %u for version 1\n",
				 if_type);
			return -EINVAL;
		}

		iface_v1.ver = cpu_to_le16(BRCMF_INTERFACE_CREATE_VER_1);
		if (macaddr) {
			flags |= BRCMF_INTERFACE_MAC_USE;
			if (!is_zero_ether_addr(macaddr))
				memcpy(iface_v1.mac_addr, macaddr, ETH_ALEN);
			else
				brcmf_set_vif_sta_macaddr(ifp,
							  iface_v1.mac_addr);
		}
		iface_v1.flags = cpu_to_le32(flags);
		return brcmf_fil_iovar_data_get(ifp, "interface_create",
						&iface_v1, sizeof(iface_v1));
	}
	case BRCMF_INTERFACE_CREATE_VER_2: {
		struct brcmf_interface_create_v2 iface_v2 = {};
		u32 flags = 0;

		iface_v2.ver = cpu_to_le16(BRCMF_INTERFACE_CREATE_VER_2);
		iface_v2.iftype = if_type;
		if (macaddr) {
			flags = BRCMF_INTERFACE_MAC_USE;
			if (!is_zero_ether_addr(macaddr))
				memcpy(iface_v2.mac_addr, macaddr, ETH_ALEN);
			else
				brcmf_set_vif_sta_macaddr(ifp,
							  iface_v2.mac_addr);
		}
		iface_v2.flags = cpu_to_le32(flags);
		return brcmf_fil_iovar_data_get(ifp, "interface_create",
						&iface_v2, sizeof(iface_v2));
	}
	case BRCMF_INTERFACE_CREATE_VER_3: {
		struct brcmf_interface_create_v3 iface_v3 = {};
		u32 flags = 0;

		iface_v3.ver = cpu_to_le16(BRCMF_INTERFACE_CREATE_VER_3);
		iface_v3.iftype = if_type;
		iface_v3.len = cpu_to_le16(sizeof(iface_v3));
		iface_v3.fixed_len = cpu_to_le16(sizeof(iface_v3));
		if (macaddr) {
			flags = BRCMF_INTERFACE_MAC_USE;
			if (!is_zero_ether_addr(macaddr))
				memcpy(iface_v3.mac_addr, macaddr, ETH_ALEN);
			else
				brcmf_set_vif_sta_macaddr(ifp,
							  iface_v3.mac_addr);
		}
		if (awdl) {
			flags = BRCMF_AWDL_CREATE_FLAGS;
			/* brcmf_awdl_add_vif() passes NULL, so derive a MAC
			 * here rather than send MAC_USE with an all-zero
			 * address.
			 */
			if (is_zero_ether_addr(iface_v3.mac_addr))
				brcmf_set_vif_sta_macaddr(ifp,
							  iface_v3.mac_addr);
			iface_v3.if_index = BRCMF_AWDL_IF_INDEX;
			if (brcmf_awdl_bssid &&
			    mac_pton(brcmf_awdl_bssid, iface_v3.bssid)) {
				brcmf_info("awdl interface_create: flags 0x%x, if_index %u, bssid %pM, mac %pM\n",
					   flags, iface_v3.if_index,
					   iface_v3.bssid, iface_v3.mac_addr);
			} else {
				bphy_err(ifp->drvr, "bad awdl_bssid \"%s\"\n",
					 brcmf_awdl_bssid ? brcmf_awdl_bssid : "(null)");
				return -EINVAL;
			}
		}
		iface_v3.flags = cpu_to_le32(flags);
		return brcmf_fil_iovar_data_get(ifp, "interface_create",
						&iface_v3, sizeof(iface_v3));
	}
	default:
		bphy_err(ifp->drvr, "Unknown interface create version:%d\n",
			 version);
		return -EINVAL;
	}
}
static int brcmf_cfg80211_request_if(struct brcmf_if *ifp,
				     enum brcmf_interface_type if_type,
				     u8 *macaddr)
{
	s32 err;
	u32 iface_create_ver;

	/* Query the creation version, see if the firmware knows */
	iface_create_ver = 0;
	err = brcmf_fil_bsscfg_int_query(ifp, "interface_create",
					 &iface_create_ver);
	/* Only the version 3 request can describe an AWDL interface. Refuse it
	 * on older firmware, including firmware too old to report a version,
	 * rather than send a request that does not say what is asked for.
	 */
	if (if_type == BRCMF_INTERFACE_TYPE_AWDL &&
	    (err || iface_create_ver != BRCMF_INTERFACE_CREATE_VER_3)) {
		bphy_err(ifp->drvr,
			 "AWDL needs interface_create version 3 (firmware: %d)\n",
			 err ? -1 : (int)iface_create_ver);
		return -EOPNOTSUPP;
	}
	if (!err) {
		err = brcmf_cfg80211_request_if_internal(ifp, iface_create_ver,
							 if_type, macaddr);
		if (!err) {
			brcmf_info("interface created (version %d)\n",
				   iface_create_ver);
		} else {
			bphy_err(ifp->drvr,
				 "failed to create interface (version %d):%d\n",
				 iface_create_ver, err);
		}
		return err;
	}
	/* Either version one or version two */
	err = brcmf_cfg80211_request_if_internal(ifp,
						 BRCMF_INTERFACE_CREATE_VER_2,
						 if_type, macaddr);
	if (!err) {
		brcmf_info("interface created (version 2)\n");
		return 0;
	}
	err = brcmf_cfg80211_request_if_internal(ifp,
						 BRCMF_INTERFACE_CREATE_VER_1,
						 if_type, macaddr);
	if (!err) {
		brcmf_info("interface created (version 1)\n");
		return 0;
	}
	bphy_err(ifp->drvr,
		 "interface creation failed, tried query, v2, v1: %d\n", err);
	return -EINVAL;
}

int brcmf_cfg80211_request_sta_if(struct brcmf_if *ifp, u8 *macaddr)
{
	return brcmf_cfg80211_request_if(ifp, BRCMF_INTERFACE_TYPE_STA,
					 macaddr);
}

int brcmf_cfg80211_request_awdl_if(struct brcmf_if *ifp, u8 *macaddr)
{
	return brcmf_cfg80211_request_if(ifp, BRCMF_INTERFACE_TYPE_AWDL,
					 macaddr);
}

int brcmf_cfg80211_request_ap_if(struct brcmf_if *ifp)
{
	int err;

	err = brcmf_cfg80211_request_if(ifp, BRCMF_INTERFACE_TYPE_AP, NULL);
	if (err) {
		struct brcmf_mbss_ssid_le mbss_ssid_le;
		int bsscfgidx;

		brcmf_info("Does not support interface_create (%d)\n", err);
		memset(&mbss_ssid_le, 0, sizeof(mbss_ssid_le));
		bsscfgidx = brcmf_get_first_free_bsscfgidx(ifp->drvr);
		if (bsscfgidx < 0)
			return bsscfgidx;

		mbss_ssid_le.bsscfgidx = cpu_to_le32(bsscfgidx);
		mbss_ssid_le.SSID_len = cpu_to_le32(scnprintf((char *)mbss_ssid_le.SSID,
							      sizeof(mbss_ssid_le.SSID),
							      "ssid%d", bsscfgidx));

		err = brcmf_fil_bsscfg_data_set(ifp, "bsscfg:ssid",
						&mbss_ssid_le,
						sizeof(mbss_ssid_le));

		if (err < 0)
			bphy_err(ifp->drvr, "setting ssid failed %d\n", err);
	}
	return err;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>

struct brcmf_ifcreate_kunit_rec {
	u16 ver;
	u8 iftype;
	u8 if_index;
	u32 flags;
	u8 mac_addr[ETH_ALEN];
	u8 bssid[ETH_ALEN];
};

struct brcmf_ifcreate_kunit_state {
	int ver_query_err;
	u32 ver_query_val;
	int create_err[BRCMF_INTERFACE_CREATE_VER_MAX + 1];
	unsigned int query_calls;
	unsigned int create_calls;
	struct brcmf_ifcreate_kunit_rec recs[4];
	unsigned int set_calls;
	struct brcmf_mbss_ssid_le last_mbss;
};

static const struct brcmf_bus_ops brcmf_ifcreate_kunit_bus_ops = {};

static int brcmf_ifcreate_kunit_query_dcmd(struct brcmf_pub *drvr, int ifidx,
					   uint cmd, void *buf, uint len,
					   int *fwerr)
{
	struct brcmf_ifcreate_kunit_state *st = drvr->proto->pd;
	const char *name = buf;
	size_t namelen;
	const u8 *payload;
	size_t payload_len;

	if (fwerr)
		*fwerr = 0;

	st->query_calls++;
	if (cmd != BRCMF_C_GET_VAR || !len)
		return -EINVAL;

	namelen = strnlen(name, len);
	if (namelen >= len || strcmp(name, "interface_create") != 0)
		return -EINVAL;

	payload = (const u8 *)buf + namelen + 1;
	payload_len = len - namelen - 1;

	if (payload_len == sizeof(__le32)) {
		if (st->ver_query_err)
			return st->ver_query_err;
		*(__le32 *)buf = cpu_to_le32(st->ver_query_val);
		return 0;
	}

	if (payload_len >= sizeof(__le16)) {
		u16 ver = le16_to_cpu(*(__le16 *)payload);
		struct brcmf_ifcreate_kunit_rec *rec = NULL;

		if (st->create_calls < ARRAY_SIZE(st->recs))
			rec = &st->recs[st->create_calls];
		st->create_calls++;

		if (rec) {
			memset(rec, 0, sizeof(*rec));
			rec->ver = ver;
			if (ver == BRCMF_INTERFACE_CREATE_VER_1 &&
			    payload_len == sizeof(struct brcmf_interface_create_v1)) {
				const struct brcmf_interface_create_v1 *v1 =
					(const struct brcmf_interface_create_v1 *)payload;

				rec->flags = le32_to_cpu(v1->flags);
				memcpy(rec->mac_addr, v1->mac_addr, ETH_ALEN);
			} else if (ver == BRCMF_INTERFACE_CREATE_VER_2 &&
				   payload_len == sizeof(struct brcmf_interface_create_v2)) {
				const struct brcmf_interface_create_v2 *v2 =
					(const struct brcmf_interface_create_v2 *)payload;

				rec->iftype = v2->iftype;
				rec->flags = le32_to_cpu(v2->flags);
				memcpy(rec->mac_addr, v2->mac_addr, ETH_ALEN);
			} else if (ver == BRCMF_INTERFACE_CREATE_VER_3 &&
				   payload_len == sizeof(struct brcmf_interface_create_v3)) {
				const struct brcmf_interface_create_v3 *v3 =
					(const struct brcmf_interface_create_v3 *)payload;

				rec->iftype = v3->iftype;
				rec->if_index = v3->if_index;
				rec->flags = le32_to_cpu(v3->flags);
				memcpy(rec->mac_addr, v3->mac_addr, ETH_ALEN);
				memcpy(rec->bssid, v3->bssid, ETH_ALEN);
			}
		}

		if (ver <= BRCMF_INTERFACE_CREATE_VER_MAX)
			return st->create_err[ver];
	}

	return -EINVAL;
}

static int brcmf_ifcreate_kunit_set_dcmd(struct brcmf_pub *drvr, int ifidx,
					 uint cmd, void *buf, uint len,
					 int *fwerr)
{
	struct brcmf_ifcreate_kunit_state *st = drvr->proto->pd;
	const char *name = buf;
	size_t namelen;
	const u8 *payload;
	size_t payload_len;

	if (fwerr)
		*fwerr = 0;

	st->set_calls++;
	if (cmd != BRCMF_C_SET_VAR || !len)
		return -EINVAL;

	namelen = strnlen(name, len);
	if (namelen >= len || strcmp(name, "bsscfg:ssid") != 0)
		return -EINVAL;

	payload = (const u8 *)buf + namelen + 1;
	payload_len = len - namelen - 1;
	if (payload_len != sizeof(st->last_mbss))
		return -EINVAL;

	memcpy(&st->last_mbss, payload, sizeof(st->last_mbss));
	return 0;
}

static struct brcmf_if *
brcmf_ifcreate_kunit_init(struct kunit *test,
			  struct brcmf_ifcreate_kunit_state *st)
{
	struct wiphy *wiphy;
	struct brcmf_pub *drvr;
	struct brcmf_bus *bus;
	struct brcmf_proto *proto;
	struct brcmf_if *ifp;
	static const u8 base_mac[ETH_ALEN] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };

	wiphy = kunit_kzalloc(test, sizeof(*wiphy) + sizeof(*drvr), GFP_KERNEL);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	ifp = kunit_kzalloc(test, sizeof(*ifp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, proto);
	KUNIT_ASSERT_NOT_NULL(test, ifp);

	drvr = wiphy_priv(wiphy);
	mutex_init(&drvr->proto_block);
	proto->pd = st;
	proto->query_dcmd = brcmf_ifcreate_kunit_query_dcmd;
	proto->set_dcmd = brcmf_ifcreate_kunit_set_dcmd;
	drvr->proto = proto;
	drvr->bus_if = bus;
	drvr->wiphy = wiphy;
	drvr->iflist[0] = ifp;
	bus->drvr = drvr;
	bus->ops = &brcmf_ifcreate_kunit_bus_ops;
	bus->state = BRCMF_BUS_UP;

	ifp->drvr = drvr;
	ifp->bsscfgidx = 0;
	ifp->ifidx = 0;
	memcpy(ifp->mac_addr, base_mac, ETH_ALEN);
	return ifp;
}

static void brcmf_ifcreate_fallback_arg_order_test(struct kunit *test)
{
	struct brcmf_ifcreate_kunit_state st = {};
	struct brcmf_if *ifp = brcmf_ifcreate_kunit_init(test, &st);
	u8 req_mac[ETH_ALEN] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };

	/* Query fails; STA fallback must try v2 then v1 with correct argument order. */
	st.ver_query_err = -EOPNOTSUPP;
	st.create_err[BRCMF_INTERFACE_CREATE_VER_2] = -EOPNOTSUPP;
	st.create_err[BRCMF_INTERFACE_CREATE_VER_1] = 0;

	KUNIT_EXPECT_EQ(test, brcmf_cfg80211_request_sta_if(ifp, req_mac), 0);
	KUNIT_ASSERT_EQ(test, st.create_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.recs[0].ver, BRCMF_INTERFACE_CREATE_VER_2);
	KUNIT_EXPECT_EQ(test, st.recs[0].iftype, BRCMF_INTERFACE_TYPE_STA);
	KUNIT_EXPECT_EQ(test, st.recs[0].flags, BRCMF_INTERFACE_MAC_USE);
	KUNIT_EXPECT_MEMEQ(test, st.recs[0].mac_addr, req_mac, ETH_ALEN);
	KUNIT_EXPECT_EQ(test, st.recs[1].ver, BRCMF_INTERFACE_CREATE_VER_1);
	KUNIT_EXPECT_EQ(test, st.recs[1].flags,
			BRCMF_INTERFACE_CREATE_STA | BRCMF_INTERFACE_MAC_USE);
	KUNIT_EXPECT_MEMEQ(test, st.recs[1].mac_addr, req_mac, ETH_ALEN);

	/* AP fallback must pass version=2, iftype=AP, then version=1, flags=AP. */
	memset(&st, 0, sizeof(st));
	st.ver_query_err = -EOPNOTSUPP;
	st.create_err[BRCMF_INTERFACE_CREATE_VER_2] = -EOPNOTSUPP;
	st.create_err[BRCMF_INTERFACE_CREATE_VER_1] = 0;

	KUNIT_EXPECT_EQ(test, brcmf_cfg80211_request_ap_if(ifp), 0);
	KUNIT_ASSERT_EQ(test, st.create_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.recs[0].ver, BRCMF_INTERFACE_CREATE_VER_2);
	KUNIT_EXPECT_EQ(test, st.recs[0].iftype, BRCMF_INTERFACE_TYPE_AP);
	KUNIT_EXPECT_EQ(test, st.recs[0].flags, 0U);
	KUNIT_EXPECT_EQ(test, st.recs[1].ver, BRCMF_INTERFACE_CREATE_VER_1);
	KUNIT_EXPECT_EQ(test, st.recs[1].flags, BRCMF_INTERFACE_CREATE_AP);
}

static void brcmf_ifcreate_v1_iftype_validation_test(struct kunit *test)
{
	struct brcmf_ifcreate_kunit_state st = {};
	struct brcmf_if *ifp = brcmf_ifcreate_kunit_init(test, &st);
	static const enum brcmf_interface_type bad_types[] = {
		BRCMF_INTERFACE_TYPE_AWDL,
		BRCMF_INTERFACE_TYPE_NAN,
		BRCMF_INTERFACE_TYPE_P2P_GO,
		BRCMF_INTERFACE_TYPE_P2P_GC,
		BRCMF_INTERFACE_TYPE_P2P_DISC,
		BRCMF_INTERFACE_TYPE_IBSS,
		BRCMF_INTERFACE_TYPE_MESH,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bad_types); i++) {
		KUNIT_EXPECT_EQ(test,
				brcmf_cfg80211_request_if_internal(ifp,
								   BRCMF_INTERFACE_CREATE_VER_1,
								   bad_types[i],
								   NULL),
				-EINVAL);
	}
	KUNIT_EXPECT_EQ(test, st.query_calls, 0U);

	KUNIT_EXPECT_EQ(test,
			brcmf_cfg80211_request_if_internal(ifp,
							   BRCMF_INTERFACE_CREATE_VER_1,
							   BRCMF_INTERFACE_TYPE_STA,
							   NULL),
			0);
	KUNIT_EXPECT_EQ(test,
			brcmf_cfg80211_request_if_internal(ifp,
							   BRCMF_INTERFACE_CREATE_VER_1,
							   BRCMF_INTERFACE_TYPE_AP,
							   NULL),
			0);
	KUNIT_ASSERT_EQ(test, st.create_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.recs[0].flags, BRCMF_INTERFACE_CREATE_STA);
	KUNIT_EXPECT_EQ(test, st.recs[1].flags, BRCMF_INTERFACE_CREATE_AP);
}

static void brcmf_ifcreate_v3_awdl_bssid_test(struct kunit *test)
{
	struct brcmf_ifcreate_kunit_state st = {};
	struct brcmf_if *ifp = brcmf_ifcreate_kunit_init(test, &st);
	char *saved_bssid = brcmf_awdl_bssid;
	static const u8 want_bssid[ETH_ALEN] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
	int err;

	st.ver_query_val = BRCMF_INTERFACE_CREATE_VER_3;

	/* NULL awdl_bssid must fail cleanly with -EINVAL without crashing. */
	brcmf_awdl_bssid = NULL;
	err = brcmf_cfg80211_request_awdl_if(ifp, NULL);
	brcmf_awdl_bssid = saved_bssid;
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_EQ(test, st.create_calls, 0U);

	/* Malformed awdl_bssid must fail with -EINVAL. */
	brcmf_awdl_bssid = "not-a-bssid";
	err = brcmf_cfg80211_request_awdl_if(ifp, NULL);
	brcmf_awdl_bssid = saved_bssid;
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_EQ(test, st.create_calls, 0U);

	/* Valid awdl_bssid with v3 firmware succeeds with expected flags and BSSID. */
	brcmf_awdl_bssid = "00:25:00:ff:94:73";
	err = brcmf_cfg80211_request_awdl_if(ifp, NULL);
	brcmf_awdl_bssid = saved_bssid;
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, st.create_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.recs[0].ver, BRCMF_INTERFACE_CREATE_VER_3);
	KUNIT_EXPECT_EQ(test, st.recs[0].iftype, BRCMF_INTERFACE_TYPE_AWDL);
	KUNIT_EXPECT_EQ(test, st.recs[0].if_index, BRCMF_AWDL_IF_INDEX);
	KUNIT_EXPECT_EQ(test, st.recs[0].flags, BRCMF_AWDL_CREATE_FLAGS);
	KUNIT_EXPECT_MEMEQ(test, st.recs[0].bssid, want_bssid, ETH_ALEN);
	KUNIT_EXPECT_FALSE(test, is_zero_ether_addr(st.recs[0].mac_addr));
	KUNIT_EXPECT_NE(test, st.recs[0].mac_addr[0] & 0x02, 0);
}

static void brcmf_ifcreate_ap_mbss_ssid_len_test(struct kunit *test)
{
	struct brcmf_ifcreate_kunit_state st = {};
	struct brcmf_if *ifp = brcmf_ifcreate_kunit_init(test, &st);
	struct brcmf_pub *drvr = ifp->drvr;
	static const int targets[] = { 0, 2, 9, 10, 15 };
	unsigned int t;
	int i;

	st.ver_query_err = -EOPNOTSUPP;
	st.create_err[BRCMF_INTERFACE_CREATE_VER_1] = -EOPNOTSUPP;
	st.create_err[BRCMF_INTERFACE_CREATE_VER_2] = -EOPNOTSUPP;

	for (t = 0; t < ARRAY_SIZE(targets); t++) {
		int idx = targets[t];
		char expected[16];
		size_t expected_len;

		for (i = 0; i < BRCMF_MAX_IFS; i++)
			drvr->iflist[i] = (i < idx) ? ifp : NULL;
		drvr->iflist[1] = NULL;

		st.set_calls = 0;
		memset(&st.last_mbss, 0, sizeof(st.last_mbss));

		KUNIT_EXPECT_EQ(test, brcmf_cfg80211_request_ap_if(ifp), 0);
		KUNIT_ASSERT_EQ(test, st.set_calls, 1U);

		expected_len = scnprintf(expected, sizeof(expected), "ssid%d", idx);
		KUNIT_EXPECT_EQ(test, le32_to_cpu(st.last_mbss.bsscfgidx), (u32)idx);
		KUNIT_EXPECT_EQ(test, le32_to_cpu(st.last_mbss.SSID_len),
				(u32)expected_len);
		KUNIT_EXPECT_MEMEQ(test, st.last_mbss.SSID, expected, expected_len + 1);
	}

	/* All non-P2P slots occupied -> -ENOMEM without sending bsscfg:ssid. */
	for (i = 0; i < BRCMF_MAX_IFS; i++)
		drvr->iflist[i] = ifp;
	drvr->iflist[1] = NULL;
	st.set_calls = 0;
	KUNIT_EXPECT_EQ(test, brcmf_cfg80211_request_ap_if(ifp), -ENOMEM);
	KUNIT_EXPECT_EQ(test, st.set_calls, 0U);
}

static struct kunit_case brcmf_ifcreate_kunit_cases[] = {
	KUNIT_CASE(brcmf_ifcreate_fallback_arg_order_test),
	KUNIT_CASE(brcmf_ifcreate_v1_iftype_validation_test),
	KUNIT_CASE(brcmf_ifcreate_v3_awdl_bssid_test),
	KUNIT_CASE(brcmf_ifcreate_ap_mbss_ssid_len_test),
	{}
};

static struct kunit_suite brcmf_ifcreate_kunit_suite = {
	.name = "brcmfmac-interface-create",
	.test_cases = brcmf_ifcreate_kunit_cases,
};

kunit_test_suite(brcmf_ifcreate_kunit_suite);
#endif /* IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && !MODULE */
