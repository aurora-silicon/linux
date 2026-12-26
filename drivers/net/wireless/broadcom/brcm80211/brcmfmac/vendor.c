// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */

#include <linux/vmalloc.h>
#include <net/cfg80211.h>
#include <net/netlink.h>

#include <brcmu_wifi.h>
#include "fwil_types.h"
#include "core.h"
#include "common.h"
#include "p2p.h"
#include "debug.h"
#include "cfg80211.h"
#include "vendor.h"
#include "fwil.h"

static int brcmf_cfg80211_vndr_cmds_dcmd_handler(struct wiphy *wiphy,
						 struct wireless_dev *wdev,
						 const void *data, int len)
{
	struct brcmf_cfg80211_vif *vif;
	struct brcmf_if *ifp;
	struct brcmf_vndr_dcmd_hdr cmdhdr;
	struct sk_buff *reply;
	unsigned int payload, ret_len;
	void *dcmd_buf = NULL, *wr_pointer;
	u16 msglen, maxmsglen = PAGE_SIZE - 0x100;
	int ret;

	if (!data || len < 0 || (size_t)len < sizeof(cmdhdr)) {
		brcmf_err("vendor command too short: %d\n", len);
		return -EINVAL;
	}

	if (!wdev) {
		brcmf_err("missing wireless_dev for vendor command\n");
		return -ENODEV;
	}

	vif = container_of(wdev, struct brcmf_cfg80211_vif, wdev);
	ifp = vif->ifp;
	if (!ifp) {
		brcmf_err("missing interface for vendor command\n");
		return -ENODEV;
	}

	memcpy(&cmdhdr, data, sizeof(cmdhdr));
	brcmf_dbg(TRACE, "ifidx=%d, cmd=%u\n", ifp->ifidx, cmdhdr.cmd);

	if (cmdhdr.offset < sizeof(cmdhdr) ||
	    cmdhdr.offset > (unsigned int)len) {
		brcmf_err("bad buffer offset %u (len %d)\n",
			  cmdhdr.offset, len);
		return -EINVAL;
	}

	if (cmdhdr.len < 0) {
		brcmf_err("bad return buffer length %d\n", cmdhdr.len);
		return -EINVAL;
	}

	len -= cmdhdr.offset;
	ret_len = cmdhdr.len;
	if (ret_len > 0 || len > 0) {
		if (len > BRCMF_DCMD_MAXLEN) {
			brcmf_err("oversize input buffer %d\n", len);
			len = BRCMF_DCMD_MAXLEN;
		}
		if (ret_len > BRCMF_DCMD_MAXLEN) {
			brcmf_err("oversize return buffer %u\n", ret_len);
			ret_len = BRCMF_DCMD_MAXLEN;
		}
		payload = max_t(unsigned int, ret_len, len) + 1;
		dcmd_buf = vzalloc(payload);
		if (!dcmd_buf)
			return -ENOMEM;

		if (len > 0)
			memcpy(dcmd_buf, (const u8 *)data + cmdhdr.offset, len);
		*((char *)dcmd_buf + len) = '\0';
	}

	if (cmdhdr.set)
		ret = brcmf_fil_cmd_data_set(ifp, cmdhdr.cmd, dcmd_buf,
					     ret_len);
	else
		ret = brcmf_fil_cmd_data_get(ifp, cmdhdr.cmd, dcmd_buf,
					     ret_len);
	if (ret != 0)
		goto exit;

	wr_pointer = dcmd_buf;
	while (ret_len > 0) {
		msglen = ret_len > maxmsglen ? maxmsglen : ret_len;
		ret_len -= msglen;
		payload = msglen + sizeof(msglen);
		reply = cfg80211_vendor_cmd_alloc_reply_skb(wiphy, payload);
		if (NULL == reply) {
			ret = -ENOMEM;
			break;
		}

		if (nla_put(reply, BRCMF_NLATTR_DATA, msglen, wr_pointer) ||
		    nla_put_u16(reply, BRCMF_NLATTR_LEN, msglen)) {
			kfree_skb(reply);
			ret = -ENOBUFS;
			break;
		}

		ret = cfg80211_vendor_cmd_reply(reply);
		if (ret)
			break;

		wr_pointer += msglen;
	}

exit:
	vfree(dcmd_buf);

	return ret;
}

#define BRCMF_AWDL_IFNAME	"awdl0"

static int brcmf_cfg80211_vndr_cmds_awdl_handler(struct wiphy *wiphy,
						 struct wireless_dev *wdev,
						 const void *data, int len)
{
	struct net_device *ndev;
	struct wireless_dev *awdl_wdev;
	u32 op;
	int err;

	if (!data || len != (int)sizeof(op))
		return -EINVAL;
	memcpy(&op, data, sizeof(op));

	switch (op) {
	case BRCMF_VNDR_AWDL_OP_CREATE:
		if (!READ_ONCE(brcmf_awdl_enable))
			return -EOPNOTSUPP;
		ndev = dev_get_by_name(wiphy_net(wiphy), BRCMF_AWDL_IFNAME);
		if (ndev) {
			dev_put(ndev);
			return -EEXIST;
		}
		/* Asynchronous: returns as soon as firmware has been asked.
		 * The netdev appears once the fweh worker registers it, so
		 * userspace must wait for awdl0 rather than assume it exists.
		 */
		return brcmf_awdl_add_vif(wiphy, BRCMF_AWDL_IFNAME);
	case BRCMF_VNDR_AWDL_OP_DESTROY:
		ndev = dev_get_by_name(wiphy_net(wiphy), BRCMF_AWDL_IFNAME);
		if (!ndev)
			return -ENODEV;
		awdl_wdev = ndev->ieee80211_ptr;
		if (!awdl_wdev || awdl_wdev->wiphy != wiphy) {
			dev_put(ndev);
			return -ENODEV;
		}
		err = brcmf_awdl_del_vif(wiphy, awdl_wdev);
		dev_put(ndev);
		return err;
	default:
		return -EINVAL;
	}
}

const struct wiphy_vendor_command brcmf_vendor_cmds[] = {
	{
		{
			.vendor_id = BROADCOM_OUI,
			.subcmd = BRCMF_VNDR_CMDS_DCMD
		},
		.flags = WIPHY_VENDOR_CMD_NEED_WDEV |
			 WIPHY_VENDOR_CMD_NEED_NETDEV,
		.policy = VENDOR_CMD_RAW_DATA,
		.doit = brcmf_cfg80211_vndr_cmds_dcmd_handler
	},
	{
		{
			.vendor_id = BROADCOM_OUI,
			.subcmd = BRCMF_VNDR_CMDS_AWDL
		},
		.flags = WIPHY_VENDOR_CMD_NEED_WDEV |
			 WIPHY_VENDOR_CMD_NEED_NETDEV,
		.policy = VENDOR_CMD_RAW_DATA,
		.doit = brcmf_cfg80211_vndr_cmds_awdl_handler
	},
};

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>
#include "bus.h"
#include "proto.h"

struct brcmf_vendor_test_state {
	unsigned int set_calls;
	unsigned int query_calls;
	uint last_cmd;
	uint last_len;
	u8 last_buf[64];
	int ret;
};

static int brcmf_vendor_test_set_dcmd(struct brcmf_pub *drvr, int ifidx,
				      uint cmd, void *buf, uint len,
				      int *fwerr)
{
	struct brcmf_vendor_test_state *st = drvr->proto->pd;

	st->set_calls++;
	st->last_cmd = cmd;
	st->last_len = len;
	if (buf && len)
		memcpy(st->last_buf, buf,
		       min_t(size_t, len, sizeof(st->last_buf)));
	*fwerr = 0;
	return st->ret;
}

static int brcmf_vendor_test_query_dcmd(struct brcmf_pub *drvr, int ifidx,
					uint cmd, void *buf, uint len,
					int *fwerr)
{
	struct brcmf_vendor_test_state *st = drvr->proto->pd;

	st->query_calls++;
	st->last_cmd = cmd;
	st->last_len = len;
	if (buf && len)
		memcpy(st->last_buf, buf,
		       min_t(size_t, len, sizeof(st->last_buf)));
	*fwerr = 0;
	return st->ret;
}

static void brcmf_vendor_test_restore_awdl(void *data)
{
	int *saved = data;

	WRITE_ONCE(brcmf_awdl_enable, *saved);
}

static void brcmf_vendor_dcmd_rejects_invalid_args_test(struct kunit *test)
{
	struct brcmf_vendor_test_state st = { .ret = -EPERM };
	struct brcmf_proto proto = {
		.set_dcmd = brcmf_vendor_test_set_dcmd,
		.query_dcmd = brcmf_vendor_test_query_dcmd,
		.pd = &st,
	};
	struct brcmf_bus bus_if = { .state = BRCMF_BUS_UP };
	struct brcmf_cfg80211_vif *vif;
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = { };
	struct brcmf_vndr_dcmd_hdr hdr = {
		.cmd = 42,
		.len = 4,
		.offset = sizeof(hdr),
		.set = 1,
	};
	int ret;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	mutex_init(&drvr->proto_block);
	drvr->bus_if = &bus_if;
	drvr->proto = &proto;
	ifp.drvr = drvr;

	vif = kunit_kzalloc(test, sizeof(*vif), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, vif);

	/* NULL data, negative length (previously bypassed size_t cmp), short len. */
	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, NULL,
						    sizeof(hdr));
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, &hdr, -1);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, &hdr,
						    sizeof(hdr) - 1);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	/* NULL wdev or NULL vif->ifp must return -ENODEV without dereference. */
	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, NULL, &hdr,
						    sizeof(hdr));
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);

	vif->ifp = NULL;
	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, &hdr,
						    sizeof(hdr));
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);

	vif->ifp = &ifp;

	/* Header-overlapping offset (< sizeof(hdr)) and out-of-range offset. */
	hdr.offset = 0;
	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, &hdr,
						    sizeof(hdr));
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	hdr.offset = sizeof(hdr) - 1;
	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, &hdr,
						    sizeof(hdr));
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	hdr.offset = sizeof(hdr) + 1;
	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, &hdr,
						    sizeof(hdr));
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	/* Negative cmdhdr.len must fail with -EINVAL rather than clamping to 8192. */
	hdr.offset = sizeof(hdr);
	hdr.len = -1;
	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, &hdr,
						    sizeof(hdr));
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	hdr.len = INT_MIN;
	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, &hdr,
						    sizeof(hdr));
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	KUNIT_EXPECT_EQ(test, st.set_calls, 0U);
	KUNIT_EXPECT_EQ(test, st.query_calls, 0U);
}

static void brcmf_vendor_dcmd_valid_payload_offset_test(struct kunit *test)
{
	struct brcmf_vendor_test_state st = { .ret = -EPERM };
	struct brcmf_proto proto = {
		.set_dcmd = brcmf_vendor_test_set_dcmd,
		.query_dcmd = brcmf_vendor_test_query_dcmd,
		.pd = &st,
	};
	struct brcmf_bus bus_if = { .state = BRCMF_BUS_UP };
	struct brcmf_cfg80211_vif *vif;
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = { };
	struct brcmf_vndr_dcmd_hdr hdr = {
		.cmd = 0x55,
		.len = 4,
		.offset = sizeof(hdr) + 4,
		.set = 1,
		.magic = 0x12345678,
	};
	u8 raw[1 + sizeof(hdr) + 8] = { };
	int ret;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	mutex_init(&drvr->proto_block);
	drvr->bus_if = &bus_if;
	drvr->proto = &proto;
	ifp.drvr = drvr;

	vif = kunit_kzalloc(test, sizeof(*vif), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, vif);
	vif->ifp = &ifp;

	/* Stage at raw + 1 to verify unaligned input handling as well. */
	memcpy(raw + 1, &hdr, sizeof(hdr));
	memcpy(raw + 1 + sizeof(hdr) + 4, "PING", 4);

	ret = brcmf_cfg80211_vndr_cmds_dcmd_handler(NULL, &vif->wdev, raw + 1,
						    sizeof(hdr) + 8);
	KUNIT_EXPECT_EQ(test, ret, -EPERM);
	KUNIT_EXPECT_EQ(test, st.set_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.last_cmd, 0x55U);
	KUNIT_EXPECT_EQ(test, st.last_len, 4U);
	KUNIT_EXPECT_MEMEQ(test, st.last_buf, "PING", 4);
}

static void brcmf_vendor_awdl_validation_and_unaligned_test(struct kunit *test)
{
	int *saved_awdl;
	u8 raw[8] = { };
	u32 op;

	saved_awdl = kunit_kzalloc(test, sizeof(*saved_awdl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved_awdl);
	*saved_awdl = READ_ONCE(brcmf_awdl_enable);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  brcmf_vendor_test_restore_awdl,
						  saved_awdl),
			0);
	WRITE_ONCE(brcmf_awdl_enable, 0);

	/* NULL data, negative, short, and trailing-byte lengths must fail. */
	KUNIT_EXPECT_EQ(test,
			brcmf_cfg80211_vndr_cmds_awdl_handler(NULL, NULL, NULL,
							      sizeof(op)),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			brcmf_cfg80211_vndr_cmds_awdl_handler(NULL, NULL, raw,
							      -1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			brcmf_cfg80211_vndr_cmds_awdl_handler(NULL, NULL, raw,
							      sizeof(op) - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			brcmf_cfg80211_vndr_cmds_awdl_handler(NULL, NULL, raw,
							      sizeof(op) + 1),
			-EINVAL);

	/* Unaligned valid op must decode cleanly without UB. */
	op = BRCMF_VNDR_AWDL_OP_CREATE;
	memcpy(raw + 1, &op, sizeof(op));
	KUNIT_EXPECT_EQ(test,
			brcmf_cfg80211_vndr_cmds_awdl_handler(NULL, NULL,
							      raw + 1,
							      sizeof(op)),
			-EOPNOTSUPP);

	op = 99;
	memcpy(raw + 1, &op, sizeof(op));
	KUNIT_EXPECT_EQ(test,
			brcmf_cfg80211_vndr_cmds_awdl_handler(NULL, NULL,
							      raw + 1,
							      sizeof(op)),
			-EINVAL);
}

static struct kunit_case brcmf_vendor_test_cases[] = {
	KUNIT_CASE(brcmf_vendor_dcmd_rejects_invalid_args_test),
	KUNIT_CASE(brcmf_vendor_dcmd_valid_payload_offset_test),
	KUNIT_CASE(brcmf_vendor_awdl_validation_and_unaligned_test),
	{}
};

static struct kunit_suite brcmf_vendor_test_suite = {
	.name = "brcmfmac-vendor",
	.test_cases = brcmf_vendor_test_cases,
};

kunit_test_suite(brcmf_vendor_test_suite);
#endif
