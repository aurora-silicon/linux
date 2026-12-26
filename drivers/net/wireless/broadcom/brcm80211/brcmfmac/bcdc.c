// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2010 Broadcom Corporation
 */

/*******************************************************************************
 * Communicates with the dongle by using dcmd codes.
 * For certain dcmd codes, the dongle interprets string data from the host.
 ******************************************************************************/

#include <linux/types.h>
#include <linux/netdevice.h>

#include <brcmu_utils.h>
#include <brcmu_wifi.h>

#include "core.h"
#include "bus.h"
#include "fwsignal.h"
#include "debug.h"
#include "tracepoint.h"
#include "proto.h"
#include "bcdc.h"

struct brcmf_proto_bcdc_dcmd {
	__le32 cmd;	/* dongle command value */
	__le32 len;	/* lower 16: output buflen;
			 * upper 16: input buflen (excludes header) */
	__le32 flags;	/* flag defns given below */
	__le32 status;	/* status code returned from the device */
};

/* BCDC flag definitions */
#define BCDC_DCMD_ERROR		0x01		/* 1=cmd failed */
#define BCDC_DCMD_SET		0x02		/* 0=get, 1=set cmd */
#define BCDC_DCMD_IF_MASK	0xF000		/* I/F index */
#define BCDC_DCMD_IF_SHIFT	12
#define BCDC_DCMD_ID_MASK	0xFFFF0000	/* id an cmd pairing */
#define BCDC_DCMD_ID_SHIFT	16		/* ID Mask shift bits */
#define BCDC_DCMD_ID(flags)	\
	(((flags) & BCDC_DCMD_ID_MASK) >> BCDC_DCMD_ID_SHIFT)

/*
 * BCDC header - Broadcom specific extension of CDC.
 * Used on data packets to convey priority across USB.
 */
#define	BCDC_HEADER_LEN		4
#define BCDC_PROTO_VER		2	/* Protocol version */
#define BCDC_FLAG_VER_MASK	0xf0	/* Protocol version mask */
#define BCDC_FLAG_VER_SHIFT	4	/* Protocol version shift */
#define BCDC_FLAG_SUM_GOOD	0x04	/* Good RX checksums */
#define BCDC_FLAG_SUM_NEEDED	0x08	/* Dongle needs to do TX checksums */
#define BCDC_PRIORITY_MASK	0x7
#define BCDC_FLAG2_IF_MASK	0x0f	/* packet rx interface in APSTA */
#define BCDC_FLAG2_IF_SHIFT	0

#define BCDC_GET_IF_IDX(hdr) \
	((int)((((hdr)->flags2) & BCDC_FLAG2_IF_MASK) >> BCDC_FLAG2_IF_SHIFT))
#define BCDC_SET_IF_IDX(hdr, idx) \
	((hdr)->flags2 = (((hdr)->flags2 & ~BCDC_FLAG2_IF_MASK) | \
	((idx) << BCDC_FLAG2_IF_SHIFT)))

/**
 * struct brcmf_proto_bcdc_header - BCDC header format
 *
 * @flags: flags contain protocol and checksum info.
 * @priority: 802.1d priority and USB flow control info (bit 4:7).
 * @flags2: additional flags containing dongle interface index.
 * @data_offset: start of packet data. header is following by firmware signals.
 */
struct brcmf_proto_bcdc_header {
	u8 flags;
	u8 priority;
	u8 flags2;
	u8 data_offset;
};

/*
 * maximum length of firmware signal data between
 * the BCDC header and packet data in the tx path.
 */
#define BRCMF_PROT_FW_SIGNAL_MAX_TXBYTES	12

#define RETRIES 2 /* # of retries to retrieve matching dcmd response */
#define BUS_HEADER_LEN	(16+64)		/* Must be atleast SDPCM_RESERVE
					 * (amount of header tha might be added)
					 * plus any space that might be needed
					 * for bus alignment padding.
					 */
#define ROUND_UP_MARGIN 2048

struct brcmf_bcdc {
	u16 reqid;
	u8 bus_header[BUS_HEADER_LEN];
	struct brcmf_proto_bcdc_dcmd msg;
	unsigned char buf[BRCMF_DCMD_MAXLEN];
	struct brcmf_fws_info *fws;
};


struct brcmf_fws_info *drvr_to_fws(struct brcmf_pub *drvr)
{
	struct brcmf_bcdc *bcdc = drvr->proto->pd;

	return bcdc->fws;
}

static int
brcmf_proto_bcdc_msg(struct brcmf_pub *drvr, int ifidx, uint cmd, void *buf,
		     uint len, bool set)
{
	struct brcmf_bcdc *bcdc = (struct brcmf_bcdc *)drvr->proto->pd;
	struct brcmf_proto_bcdc_dcmd *msg = &bcdc->msg;
	u32 flags;

	brcmf_dbg(BCDC, "Enter\n");

	if (len > sizeof(bcdc->buf))
		return -EMSGSIZE;

	memset(msg, 0, sizeof(struct brcmf_proto_bcdc_dcmd));

	msg->cmd = cpu_to_le32(cmd);
	msg->len = cpu_to_le32(len);
	flags = (++bcdc->reqid << BCDC_DCMD_ID_SHIFT);
	if (set)
		flags |= BCDC_DCMD_SET;
	flags = (flags & ~BCDC_DCMD_IF_MASK) |
		(ifidx << BCDC_DCMD_IF_SHIFT);
	msg->flags = cpu_to_le32(flags);

	if (buf)
		memcpy(bcdc->buf, buf, len);

	len += sizeof(*msg);
	if (len > BRCMF_TX_IOCTL_MAX_MSG_SIZE)
		len = BRCMF_TX_IOCTL_MAX_MSG_SIZE;

	/* Send request */
	return brcmf_bus_txctl(drvr->bus_if, (unsigned char *)&bcdc->msg, len);
}

static int brcmf_proto_bcdc_cmplt(struct brcmf_pub *drvr, u32 id, u32 len)
{
	int ret;
	unsigned int retries = 0;
	struct brcmf_bcdc *bcdc = (struct brcmf_bcdc *)drvr->proto->pd;

	brcmf_dbg(BCDC, "Enter\n");
	if (len > sizeof(bcdc->buf))
		return -EMSGSIZE;
	len += sizeof(struct brcmf_proto_bcdc_dcmd);
	do {
		ret = brcmf_bus_rxctl(drvr->bus_if, (unsigned char *)&bcdc->msg,
				      len);
		if (ret < 0)
			break;
		if (ret < sizeof(bcdc->msg))
			return -EBADMSG;
	} while (BCDC_DCMD_ID(le32_to_cpu(bcdc->msg.flags)) != id &&
		 ++retries <= RETRIES);

	return ret;
}

static int
brcmf_proto_bcdc_query_dcmd_len(struct brcmf_pub *drvr, int ifidx, uint cmd,
			    void *buf, uint len, int *fwerr,
			    u32 *ret_len)
{
	struct brcmf_bcdc *bcdc = (struct brcmf_bcdc *)drvr->proto->pd;
	struct brcmf_proto_bcdc_dcmd *msg = &bcdc->msg;
	void *info;
	int ret = 0, retries = 0;
	u32 id, flags, payload_len;

	brcmf_dbg(BCDC, "Enter, cmd %d len %d\n", cmd, len);

	*fwerr = 0;
	if (ret_len)
		*ret_len = 0;
	if (len > sizeof(bcdc->buf))
		return -EMSGSIZE;
	ret = brcmf_proto_bcdc_msg(drvr, ifidx, cmd, buf, len, false);
	if (ret < 0) {
		bphy_err(drvr, "brcmf_proto_bcdc_msg failed w/status %d\n",
			 ret);
		goto done;
	}

retry:
	/* wait for interrupt and get first fragment */
	ret = brcmf_proto_bcdc_cmplt(drvr, bcdc->reqid, len);
	if (ret < 0)
		goto done;

	if (ret < sizeof(*msg)) {
		ret = -EBADMSG;
		goto done;
	}
	flags = le32_to_cpu(msg->flags);
	id = (flags & BCDC_DCMD_ID_MASK) >> BCDC_DCMD_ID_SHIFT;

	if ((id < bcdc->reqid) && (++retries < RETRIES))
		goto retry;
	if (id != bcdc->reqid) {
		bphy_err(drvr, "%s: unexpected request id %d (expected %d)\n",
			 brcmf_ifname(brcmf_get_ifp(drvr, ifidx)), id,
			 bcdc->reqid);
		ret = -EINVAL;
		goto done;
	}

	/* rxctl includes the DCMD header; only its payload is data. */
	payload_len = min_t(u32, len, ret - sizeof(*msg));
	if (ret_len)
		*ret_len = payload_len;

	/* Check info buffer */
	info = (void *)&bcdc->buf[0];

	/* Copy info buffer */
	if (buf)
		memcpy(buf, info, payload_len);

	ret = 0;

	/* Check the ERROR flag */
	if (flags & BCDC_DCMD_ERROR)
		*fwerr = le32_to_cpu(msg->status);
done:
	return ret;
}

static int
brcmf_proto_bcdc_query_dcmd(struct brcmf_pub *drvr, int ifidx, uint cmd,
			  void *buf, uint len, int *fwerr)
{
	return brcmf_proto_bcdc_query_dcmd_len(drvr, ifidx, cmd, buf, len,
					     fwerr, NULL);
}

static int
brcmf_proto_bcdc_set_dcmd(struct brcmf_pub *drvr, int ifidx, uint cmd,
			  void *buf, uint len, int *fwerr)
{
	struct brcmf_bcdc *bcdc = (struct brcmf_bcdc *)drvr->proto->pd;
	struct brcmf_proto_bcdc_dcmd *msg = &bcdc->msg;
	int ret;
	u32 flags, id;

	brcmf_dbg(BCDC, "Enter, cmd %d len %d\n", cmd, len);

	*fwerr = 0;
	if (len > sizeof(bcdc->buf))
		return -EMSGSIZE;
	ret = brcmf_proto_bcdc_msg(drvr, ifidx, cmd, buf, len, true);
	if (ret < 0)
		goto done;

	ret = brcmf_proto_bcdc_cmplt(drvr, bcdc->reqid, len);
	if (ret < 0)
		goto done;

	flags = le32_to_cpu(msg->flags);
	id = (flags & BCDC_DCMD_ID_MASK) >> BCDC_DCMD_ID_SHIFT;

	if (id != bcdc->reqid) {
		bphy_err(drvr, "%s: unexpected request id %d (expected %d)\n",
			 brcmf_ifname(brcmf_get_ifp(drvr, ifidx)), id,
			 bcdc->reqid);
		ret = -EINVAL;
		goto done;
	}

	ret = 0;

	/* Check the ERROR flag */
	if (flags & BCDC_DCMD_ERROR)
		*fwerr = le32_to_cpu(msg->status);

done:
	return ret;
}

static void
brcmf_proto_bcdc_hdrpush(struct brcmf_pub *drvr, int ifidx, u8 offset,
			 struct sk_buff *pktbuf)
{
	struct brcmf_proto_bcdc_header *h;

	brcmf_dbg(BCDC, "Enter\n");

	/* Push BDC header used to convey priority for buses that don't */
	skb_push(pktbuf, BCDC_HEADER_LEN);

	h = (struct brcmf_proto_bcdc_header *)(pktbuf->data);

	h->flags = (BCDC_PROTO_VER << BCDC_FLAG_VER_SHIFT);
	if (pktbuf->ip_summed == CHECKSUM_PARTIAL)
		h->flags |= BCDC_FLAG_SUM_NEEDED;

	h->priority = (pktbuf->priority & BCDC_PRIORITY_MASK);
	h->flags2 = 0;
	h->data_offset = offset;
	BCDC_SET_IF_IDX(h, ifidx);
	trace_brcmf_bcdchdr(pktbuf->data);
}

static int
brcmf_proto_bcdc_hdrpull(struct brcmf_pub *drvr, bool do_fws,
			 struct sk_buff *pktbuf, struct brcmf_if **ifp)
{
	struct brcmf_proto_bcdc_header *h;
	struct brcmf_if *tmp_if;
	unsigned int data_offset;

	brcmf_dbg(BCDC, "Enter\n");

	/* Pop BCDC header used to convey priority for buses that don't */
	if (pktbuf->len <= BCDC_HEADER_LEN) {
		brcmf_dbg(INFO, "rx data too short (%d <= %d)\n",
			  pktbuf->len, BCDC_HEADER_LEN);
		return -EBADE;
	}

	trace_brcmf_bcdchdr(pktbuf->data);
	h = (struct brcmf_proto_bcdc_header *)(pktbuf->data);

	tmp_if = brcmf_get_ifp(drvr, BCDC_GET_IF_IDX(h));
	if (!tmp_if) {
		brcmf_dbg(INFO, "no matching ifp found\n");
		return -EBADE;
	}
	if (((h->flags & BCDC_FLAG_VER_MASK) >> BCDC_FLAG_VER_SHIFT) !=
	    BCDC_PROTO_VER) {
		bphy_err(drvr, "%s: non-BCDC packet received, flags 0x%x\n",
			 brcmf_ifname(tmp_if), h->flags);
		return -EBADE;
	}

	if (h->flags & BCDC_FLAG_SUM_GOOD) {
		brcmf_dbg(BCDC, "%s: BDC rcv, good checksum, flags 0x%x\n",
			  brcmf_ifname(tmp_if), h->flags);
		pktbuf->ip_summed = CHECKSUM_UNNECESSARY;
	}

	pktbuf->priority = h->priority & BCDC_PRIORITY_MASK;

	data_offset = (unsigned int)h->data_offset << 2;
	skb_pull(pktbuf, BCDC_HEADER_LEN);
	if (data_offset > pktbuf->len) {
		brcmf_dbg(INFO, "rx data_offset exceeds skb len (%u > %u)\n",
			  data_offset, pktbuf->len);
		return -EBADE;
	}
	if (do_fws)
		brcmf_fws_hdrpull(tmp_if, data_offset, pktbuf);
	else
		skb_pull(pktbuf, data_offset);

	if (pktbuf->len == 0)
		return -ENODATA;

	if (ifp != NULL)
		*ifp = tmp_if;
	return 0;
}

static int brcmf_proto_bcdc_tx_queue_data(struct brcmf_pub *drvr, int ifidx,
					  struct sk_buff *skb)
{
	struct brcmf_if *ifp = brcmf_get_ifp(drvr, ifidx);
	struct brcmf_bcdc *bcdc = drvr->proto->pd;

	if (!brcmf_fws_queue_skbs(bcdc->fws))
		return brcmf_proto_txdata(drvr, ifidx, 0, skb);

	return brcmf_fws_process_skb(ifp, skb);
}

static int
brcmf_proto_bcdc_txdata(struct brcmf_pub *drvr, int ifidx, u8 offset,
			struct sk_buff *pktbuf)
{
	brcmf_proto_bcdc_hdrpush(drvr, ifidx, offset, pktbuf);
	return brcmf_bus_txdata(drvr->bus_if, pktbuf);
}

void brcmf_proto_bcdc_txflowblock(struct device *dev, bool state)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;

	brcmf_dbg(TRACE, "Enter\n");

	brcmf_fws_bus_blocked(drvr, state);
}

void
brcmf_proto_bcdc_txcomplete(struct device *dev, struct sk_buff *txp,
			    bool success)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_bcdc *bcdc = bus_if->drvr->proto->pd;
	struct brcmf_if *ifp;

	/* await txstatus signal for firmware if active */
	if (brcmf_fws_fc_active(bcdc->fws)) {
		brcmf_fws_bustxcomplete(bcdc->fws, txp, success);
	} else {
		if (brcmf_proto_bcdc_hdrpull(bus_if->drvr, false, txp, &ifp))
			brcmu_pkt_buf_free_skb(txp);
		else
			brcmf_txfinalize(ifp, txp, success);
	}
}

static void
brcmf_proto_bcdc_configure_addr_mode(struct brcmf_pub *drvr, int ifidx,
				     enum proto_addr_mode addr_mode)
{
}

static void
brcmf_proto_bcdc_delete_peer(struct brcmf_pub *drvr, int ifidx,
			     u8 peer[ETH_ALEN])
{
}

static void
brcmf_proto_bcdc_add_tdls_peer(struct brcmf_pub *drvr, int ifidx,
			       u8 peer[ETH_ALEN])
{
}

static void brcmf_proto_bcdc_rxreorder(struct brcmf_if *ifp,
				       struct sk_buff *skb)
{
	brcmf_fws_rxreorder(ifp, skb);
}

static void
brcmf_proto_bcdc_add_if(struct brcmf_if *ifp)
{
	brcmf_fws_add_interface(ifp);
}

static void
brcmf_proto_bcdc_del_if(struct brcmf_if *ifp)
{
	brcmf_fws_del_interface(ifp);
}

static void
brcmf_proto_bcdc_reset_if(struct brcmf_if *ifp)
{
	brcmf_fws_reset_interface(ifp);
}

static int
brcmf_proto_bcdc_init_done(struct brcmf_pub *drvr)
{
	struct brcmf_bcdc *bcdc = drvr->proto->pd;
	struct brcmf_fws_info *fws;

	fws = brcmf_fws_attach(drvr);
	if (IS_ERR(fws))
		return PTR_ERR(fws);

	bcdc->fws = fws;
	return 0;
}

static void brcmf_proto_bcdc_debugfs_create(struct brcmf_pub *drvr)
{
	brcmf_fws_debugfs_create(drvr);
}

int brcmf_proto_bcdc_attach(struct brcmf_pub *drvr)
{
	struct brcmf_bcdc *bcdc;

	bcdc = kzalloc_obj(*bcdc, GFP_ATOMIC);
	if (!bcdc)
		goto fail;

	/* ensure that the msg buf directly follows the cdc msg struct */
	if ((unsigned long)(&bcdc->msg + 1) != (unsigned long)bcdc->buf) {
		bphy_err(drvr, "struct brcmf_proto_bcdc is not correctly defined\n");
		goto fail;
	}

	drvr->proto->hdrpull = brcmf_proto_bcdc_hdrpull;
	drvr->proto->query_dcmd = brcmf_proto_bcdc_query_dcmd;
	drvr->proto->query_dcmd_len = brcmf_proto_bcdc_query_dcmd_len;
	drvr->proto->set_dcmd = brcmf_proto_bcdc_set_dcmd;
	drvr->proto->tx_queue_data = brcmf_proto_bcdc_tx_queue_data;
	drvr->proto->txdata = brcmf_proto_bcdc_txdata;
	drvr->proto->configure_addr_mode = brcmf_proto_bcdc_configure_addr_mode;
	drvr->proto->delete_peer = brcmf_proto_bcdc_delete_peer;
	drvr->proto->add_tdls_peer = brcmf_proto_bcdc_add_tdls_peer;
	drvr->proto->rxreorder = brcmf_proto_bcdc_rxreorder;
	drvr->proto->add_if = brcmf_proto_bcdc_add_if;
	drvr->proto->del_if = brcmf_proto_bcdc_del_if;
	drvr->proto->reset_if = brcmf_proto_bcdc_reset_if;
	drvr->proto->init_done = brcmf_proto_bcdc_init_done;
	drvr->proto->debugfs_create = brcmf_proto_bcdc_debugfs_create;
	drvr->proto->pd = bcdc;

	drvr->hdrlen += BCDC_HEADER_LEN + BRCMF_PROT_FW_SIGNAL_MAX_TXBYTES;
	drvr->bus_if->maxctl = BRCMF_DCMD_MAXLEN +
			sizeof(struct brcmf_proto_bcdc_dcmd) + ROUND_UP_MARGIN;
	return 0;

fail:
	kfree(bcdc);
	return -ENOMEM;
}

void brcmf_proto_bcdc_detach(struct brcmf_pub *drvr)
{
	struct brcmf_bcdc *bcdc = drvr->proto->pd;

	drvr->proto->pd = NULL;
	brcmf_fws_detach(bcdc->fws);
	kfree(bcdc);
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>
#include <linux/limits.h>
#include <linux/skbuff.h>
#include <net/cfg80211.h>

struct brcmf_bcdc_test_ctx {
	struct brcmf_pub drvr;
	struct wiphy wiphy;
	struct brcmf_bus bus_if;
	struct brcmf_proto proto;
	struct brcmf_if ifp;
	struct brcmf_bcdc bcdc;
	unsigned int txctl_calls;
	unsigned int rxctl_calls;
	unsigned int mismatch_replies;
	unsigned int rxctl_abort_after;
	u8 reply_payload[64];
	unsigned int reply_payload_len;
	bool rxctl_short_hdr;
};

static struct brcmf_bcdc_test_ctx *brcmf_bcdc_test_cur;

static int brcmf_bcdc_test_txctl(struct device *dev, unsigned char *msg,
				 uint len)
{
	struct brcmf_bcdc_test_ctx *ctx = brcmf_bcdc_test_cur;

	if (!ctx)
		return -ENODEV;
	ctx->txctl_calls++;
	return 0;
}

static int brcmf_bcdc_test_rxctl(struct device *dev, unsigned char *msg,
				 uint len)
{
	struct brcmf_bcdc_test_ctx *ctx = brcmf_bcdc_test_cur;
	struct brcmf_proto_bcdc_dcmd *dcmd = (struct brcmf_proto_bcdc_dcmd *)msg;
	u32 reply_id;
	unsigned int copy_len;

	if (!ctx)
		return -ENODEV;
	ctx->rxctl_calls++;
	if (ctx->rxctl_abort_after && ctx->rxctl_calls > ctx->rxctl_abort_after)
		return -EIO;
	if (ctx->rxctl_short_hdr)
		return sizeof(*dcmd) - 1;

	reply_id = ctx->bcdc.reqid;
	if (ctx->mismatch_replies) {
		ctx->mismatch_replies--;
		reply_id = (u16)(ctx->bcdc.reqid - 1);
	}

	memset(dcmd, 0, sizeof(*dcmd));
	dcmd->flags = cpu_to_le32(reply_id << BCDC_DCMD_ID_SHIFT);
	if (reply_id != ctx->bcdc.reqid) {
		copy_len = min_t(unsigned int, sizeof(ctx->reply_payload),
				 len > sizeof(*dcmd) ? len - sizeof(*dcmd) : 0);
		if (copy_len)
			memset(msg + sizeof(*dcmd), 0xaa, copy_len);
		return sizeof(*dcmd) + copy_len;
	}
	copy_len = min_t(unsigned int, ctx->reply_payload_len,
			 len > sizeof(*dcmd) ? len - sizeof(*dcmd) : 0);
	if (copy_len)
		memcpy(msg + sizeof(*dcmd), ctx->reply_payload, copy_len);

	return sizeof(*dcmd) + copy_len;
}

static const struct brcmf_bus_ops brcmf_bcdc_test_bus_ops = {
	.txctl = brcmf_bcdc_test_txctl,
	.rxctl = brcmf_bcdc_test_rxctl,
};

static void brcmf_bcdc_test_teardown(void *data)
{
	struct brcmf_bcdc_test_ctx *ctx = data;

	if (brcmf_bcdc_test_cur == ctx)
		brcmf_bcdc_test_cur = NULL;
}

static struct brcmf_bcdc_test_ctx *brcmf_bcdc_test_setup(struct kunit *test)
{
	struct brcmf_bcdc_test_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  brcmf_bcdc_test_teardown,
						  ctx),
			0);

	ctx->bus_if.ops = &brcmf_bcdc_test_bus_ops;
	ctx->bus_if.drvr = &ctx->drvr;
	ctx->proto.pd = &ctx->bcdc;
	ctx->drvr.bus_if = &ctx->bus_if;
	ctx->drvr.proto = &ctx->proto;
	ctx->drvr.wiphy = &ctx->wiphy;
	memset(ctx->drvr.if2bss, -1, sizeof(ctx->drvr.if2bss));
	ctx->drvr.if2bss[0] = 0;
	ctx->drvr.iflist[0] = &ctx->ifp;
	ctx->ifp.drvr = &ctx->drvr;
	ctx->ifp.ifidx = 0;
	ctx->bcdc.reqid = 10;

	brcmf_bcdc_test_cur = ctx;
	return ctx;
}

static void brcmf_bcdc_test_dcmd_oversize_rejected(struct kunit *test)
{
	struct brcmf_bcdc_test_ctx *ctx = brcmf_bcdc_test_setup(test);
	struct brcmf_fws_info *const sentinel =
		(struct brcmf_fws_info *)(uintptr_t)0x12345678UL;
	const uint oversize = sizeof(ctx->bcdc.buf) + sizeof(ctx->bcdc.fws);
	u8 *src;
	u32 ret_len = 99;
	int fwerr = -1;

	src = kunit_kzalloc(test, oversize, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	memset(src, 0x5a, oversize);

	ctx->bcdc.fws = sentinel;

	/* query_dcmd (ret_len == NULL) must reject len > sizeof(bcdc->buf). */
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_query_dcmd(&ctx->drvr, 0, 1, src,
						    oversize, &fwerr),
			-EMSGSIZE);
	KUNIT_EXPECT_PTR_EQ(test, ctx->bcdc.fws, sentinel);
	KUNIT_EXPECT_EQ(test, ctx->txctl_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rxctl_calls, 0U);

	/* Restore sentinel before checking set_dcmd independently. */
	ctx->bcdc.fws = sentinel;
	ctx->txctl_calls = 0;
	ctx->rxctl_calls = 0;

	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_set_dcmd(&ctx->drvr, 0, 1, src,
						  oversize, &fwerr),
			-EMSGSIZE);
	KUNIT_EXPECT_PTR_EQ(test, ctx->bcdc.fws, sentinel);
	KUNIT_EXPECT_EQ(test, ctx->txctl_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rxctl_calls, 0U);

	/* query_dcmd_len and wrapping UINT_MAX lengths must also fail safely. */
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_query_dcmd_len(&ctx->drvr, 0, 1, src,
							oversize, &fwerr,
							&ret_len),
			-EMSGSIZE);
	KUNIT_EXPECT_EQ(test, ret_len, 0U);
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_set_dcmd(&ctx->drvr, 0, 1, NULL,
						  UINT_MAX - 4, &fwerr),
			-EMSGSIZE);
	KUNIT_EXPECT_EQ(test, ctx->txctl_calls, 0U);
}

static void brcmf_bcdc_test_query_short_reply_no_overcopy(struct kunit *test)
{
	struct brcmf_bcdc_test_ctx *ctx = brcmf_bcdc_test_setup(test);
	static const u8 expected[4] = { 0x11, 0x22, 0x33, 0x44 };
	u8 out[64];
	int fwerr = -1;
	unsigned int i;

	/*
	 * A stale prior reply (reqid - 1) leaves 0xaa bytes in bcdc->buf,
	 * followed by the real 4-byte reply (rxctl == sizeof(dcmd) + 4 == 20).
	 * query_dcmd must copy only the 4 payload bytes, not 16 stale bytes
	 * from bcdc->buf[4..19].
	 */
	ctx->mismatch_replies = 1;
	memcpy(ctx->reply_payload, expected, sizeof(expected));
	ctx->reply_payload_len = sizeof(expected);
	memset(out, 0xcc, sizeof(out));
	KUNIT_ASSERT_EQ(test,
			brcmf_proto_bcdc_query_dcmd(&ctx->drvr, 0, 1, out,
						    sizeof(out), &fwerr),
			0);
	KUNIT_EXPECT_MEMEQ(test, out, expected, sizeof(expected));
	for (i = sizeof(expected); i < sizeof(out); i++)
		KUNIT_EXPECT_EQ(test, out[i], (u8)0xcc);

	/* A header-only reply (0 payload bytes) must copy 0 bytes. */
	ctx->mismatch_replies = 1;
	ctx->reply_payload_len = 0;
	memset(out, 0xdd, sizeof(out));
	KUNIT_ASSERT_EQ(test,
			brcmf_proto_bcdc_query_dcmd(&ctx->drvr, 0, 1, out, 16,
						    &fwerr),
			0);
	for (i = 0; i < 16; i++)
		KUNIT_EXPECT_EQ(test, out[i], (u8)0xdd);
}

static void brcmf_bcdc_test_hdrpull_data_offset_bounds(struct kunit *test)
{
	struct brcmf_bcdc_test_ctx *ctx = brcmf_bcdc_test_setup(test);
	struct brcmf_proto_bcdc_header *hdr;
	struct brcmf_if *out_ifp;
	struct sk_buff *skb;

	/* data_offset << 2 (40) > remaining skb len (12) must fail with -EBADE. */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hdr = skb_put_zero(skb, BCDC_HEADER_LEN + 12);
	hdr->flags = BCDC_PROTO_VER << BCDC_FLAG_VER_SHIFT;
	hdr->data_offset = 10;
	out_ifp = NULL;
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_hdrpull(&ctx->drvr, false, skb,
						 &out_ifp),
			-EBADE);
	KUNIT_EXPECT_NULL(test, out_ifp);
	kfree_skb(skb);

	/* Same invalid offset with do_fws == true must also return -EBADE. */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hdr = skb_put_zero(skb, BCDC_HEADER_LEN + 12);
	hdr->flags = BCDC_PROTO_VER << BCDC_FLAG_VER_SHIFT;
	hdr->data_offset = 10;
	out_ifp = NULL;
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_hdrpull(&ctx->drvr, true, skb,
						 &out_ifp),
			-EBADE);
	KUNIT_EXPECT_NULL(test, out_ifp);
	kfree_skb(skb);

	/* Exact signal-only packet (data_offset << 2 == remaining) -> -ENODATA. */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hdr = skb_put_zero(skb, BCDC_HEADER_LEN + 12);
	hdr->flags = BCDC_PROTO_VER << BCDC_FLAG_VER_SHIFT;
	hdr->data_offset = 3;
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_hdrpull(&ctx->drvr, false, skb,
						 &out_ifp),
			-ENODATA);
	kfree_skb(skb);

	/* Valid packet with 8 bytes of offset and 4 bytes of payload succeeds. */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	hdr = skb_put_zero(skb, BCDC_HEADER_LEN + 12);
	hdr->flags = BCDC_PROTO_VER << BCDC_FLAG_VER_SHIFT;
	hdr->data_offset = 2;
	out_ifp = NULL;
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_hdrpull(&ctx->drvr, false, skb,
						 &out_ifp),
			0);
	KUNIT_EXPECT_PTR_EQ(test, out_ifp, &ctx->ifp);
	KUNIT_EXPECT_EQ(test, skb->len, 4U);
	kfree_skb(skb);
}

static void brcmf_bcdc_test_cmplt_bounded_id_mismatch(struct kunit *test)
{
	struct brcmf_bcdc_test_ctx *ctx = brcmf_bcdc_test_setup(test);
	u8 buf[8] = {};
	u32 ret_len = 77;
	int fwerr = -1;

	/* Persistent mismatched request IDs must terminate with -EINVAL. */
	ctx->mismatch_replies = 100;
	ctx->rxctl_abort_after = 16;
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_set_dcmd(&ctx->drvr, 0, 1, buf,
						  sizeof(buf), &fwerr),
			-EINVAL);
	KUNIT_EXPECT_LE(test, ctx->rxctl_calls, (unsigned int)(RETRIES + 1));

	/* query_dcmd_len must leave *ret_len == 0 on persistent ID mismatch. */
	ctx->rxctl_calls = 0;
	ctx->mismatch_replies = 100;
	ctx->reply_payload_len = 4;
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_query_dcmd_len(&ctx->drvr, 0, 1, buf,
							sizeof(buf), &fwerr,
							&ret_len),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, ret_len, 0U);
	KUNIT_EXPECT_LE(test, ctx->rxctl_calls,
			(unsigned int)(RETRIES * (RETRIES + 1)));

	/* A single stale reply followed by the matching ID still succeeds. */
	ctx->rxctl_calls = 0;
	ctx->mismatch_replies = 1;
	ctx->reply_payload_len = 4;
	KUNIT_EXPECT_EQ(test,
			brcmf_proto_bcdc_query_dcmd_len(&ctx->drvr, 0, 1, buf,
							sizeof(buf), &fwerr,
							&ret_len),
			0);
	KUNIT_EXPECT_EQ(test, ret_len, 4U);
	KUNIT_EXPECT_EQ(test, ctx->rxctl_calls, 2U);
}

static struct kunit_case brcmf_bcdc_test_cases[] = {
	KUNIT_CASE(brcmf_bcdc_test_dcmd_oversize_rejected),
	KUNIT_CASE(brcmf_bcdc_test_query_short_reply_no_overcopy),
	KUNIT_CASE(brcmf_bcdc_test_hdrpull_data_offset_bounds),
	KUNIT_CASE(brcmf_bcdc_test_cmplt_bounded_id_mismatch),
	{}
};

static struct kunit_suite brcmf_bcdc_test_suite = {
	.name = "brcmfmac-bcdc",
	.test_cases = brcmf_bcdc_test_cases,
};

kunit_test_suite(brcmf_bcdc_test_suite);
#endif
