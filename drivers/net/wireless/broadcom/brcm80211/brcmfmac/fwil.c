// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2012 Broadcom Corporation
 */

/* FWIL is the Firmware Interface Layer. In this module the support functions
 * are located to set and get variables to and from the firmware.
 */

#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <brcmu_utils.h>
#include <brcmu_wifi.h>
#include "core.h"
#include "bus.h"
#include "debug.h"
#include "tracepoint.h"
#include "xtlv.h"
#include "fwil.h"
#include "proto.h"


#define MAX_HEX_DUMP_LEN	64

#ifdef DEBUG
static const char * const brcmf_fil_errstr[] = {
	"BCME_OK",
	"BCME_ERROR",
	"BCME_BADARG",
	"BCME_BADOPTION",
	"BCME_NOTUP",
	"BCME_NOTDOWN",
	"BCME_NOTAP",
	"BCME_NOTSTA",
	"BCME_BADKEYIDX",
	"BCME_RADIOOFF",
	"BCME_NOTBANDLOCKED",
	"BCME_NOCLK",
	"BCME_BADRATESET",
	"BCME_BADBAND",
	"BCME_BUFTOOSHORT",
	"BCME_BUFTOOLONG",
	"BCME_BUSY",
	"BCME_NOTASSOCIATED",
	"BCME_BADSSIDLEN",
	"BCME_OUTOFRANGECHAN",
	"BCME_BADCHAN",
	"BCME_BADADDR",
	"BCME_NORESOURCE",
	"BCME_UNSUPPORTED",
	"BCME_BADLEN",
	"BCME_NOTREADY",
	"BCME_EPERM",
	"BCME_NOMEM",
	"BCME_ASSOCIATED",
	"BCME_RANGE",
	"BCME_NOTFOUND",
	"BCME_WME_NOT_ENABLED",
	"BCME_TSPEC_NOTFOUND",
	"BCME_ACM_NOTSUPPORTED",
	"BCME_NOT_WME_ASSOCIATION",
	"BCME_SDIO_ERROR",
	"BCME_DONGLE_DOWN",
	"BCME_VERSION",
	"BCME_TXFAIL",
	"BCME_RXFAIL",
	"BCME_NODEVICE",
	"BCME_NMODE_DISABLED",
	"BCME_NONRESIDENT",
	"BCME_SCANREJECT",
	"BCME_USAGE_ERROR",
	"BCME_IOCTL_ERROR",
	"BCME_SERIAL_PORT_ERR",
	"BCME_DISABLED",
	"BCME_DECERR",
	"BCME_ENCERR",
	"BCME_MICERR",
	"BCME_REPLAY",
	"BCME_IE_NOTFOUND",
};

static const char *brcmf_fil_get_errstr(u32 err)
{
	if (err >= ARRAY_SIZE(brcmf_fil_errstr))
		return "(unknown)";

	return brcmf_fil_errstr[err];
}
#else
static const char *brcmf_fil_get_errstr(u32 err)
{
	return "";
}
#endif /* DEBUG */

static s32
brcmf_fil_cmd_data(struct brcmf_if *ifp, u32 cmd, void *data, u32 len, bool set,
		   s32 *fwerr_out)
{
	struct brcmf_pub *drvr = ifp->drvr;
	s32 err, fwerr = 0;

	if (fwerr_out)
		*fwerr_out = 0;

	if (len && !data)
		return -EINVAL;

	if (drvr->bus_if->state != BRCMF_BUS_UP) {
		bphy_err(drvr, "bus is down. we have nothing to do.\n");
		return -EIO;
	}

	if (data != NULL)
		len = min_t(uint, len, BRCMF_DCMD_MAXLEN);
	if (set)
		err = brcmf_proto_set_dcmd(drvr, ifp->ifidx, cmd,
					   data, len, &fwerr);
	else
		err = brcmf_proto_query_dcmd(drvr, ifp->ifidx, cmd,
					     data, len, &fwerr);

	if (err) {
		brcmf_dbg(FIL, "Failed: error=%d\n", err);
		return err;
	}

	if (fwerr_out)
		*fwerr_out = fwerr;

	if (fwerr < 0) {
		brcmf_dbg(FIL, "Firmware error: %s (%d)\n",
			  brcmf_fil_get_errstr(-(u32)fwerr), fwerr);
		err = -EBADE;
	}
	if (ifp->fwil_fwerr)
		return fwerr;

	return err;
}

s32
brcmf_fil_cmd_data_set(struct brcmf_if *ifp, u32 cmd, void *data, u32 len)
{
	s32 err;

	mutex_lock(&ifp->drvr->proto_block);

	brcmf_dbg(FIL, "ifidx=%d, cmd=%d, len=%d\n", ifp->ifidx, cmd, len);
	brcmf_dbg_hex_dump(BRCMF_FIL_ON(), data,
			   min_t(uint, len, MAX_HEX_DUMP_LEN), "data\n");

	err = brcmf_fil_cmd_data(ifp, cmd, data, len, true, NULL);
	mutex_unlock(&ifp->drvr->proto_block);

	return err;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fil_cmd_data_set);

s32
brcmf_fil_cmd_data_get(struct brcmf_if *ifp, u32 cmd, void *data, u32 len)
{
	s32 err;

	mutex_lock(&ifp->drvr->proto_block);
	err = brcmf_fil_cmd_data(ifp, cmd, data, len, false, NULL);

	brcmf_dbg(FIL, "ifidx=%d, cmd=%d, len=%d, err=%d\n", ifp->ifidx, cmd,
		  len, err);
	brcmf_dbg_hex_dump(BRCMF_FIL_ON(), data,
			   min_t(uint, len, MAX_HEX_DUMP_LEN), "data\n");

	mutex_unlock(&ifp->drvr->proto_block);

	return err;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fil_cmd_data_get);

static u32
brcmf_create_iovar(const char *name, const char *data, u32 datalen,
		   char *buf, u32 buflen)
{
	size_t len;

	if (datalen && !data)
		return 0;

	len = strlen(name) + 1;

	if (len > buflen || datalen > buflen - len)
		return 0;

	memcpy(buf, name, len);

	/* append data onto the end of the name string */
	if (datalen)
		memcpy(&buf[len], data, datalen);

	return len + datalen;
}


s32
brcmf_fil_iovar_data_set_fwerr(struct brcmf_if *ifp, const char *name,
			       const void *data, u32 len, s32 *fwerr)
{
	struct brcmf_pub *drvr = ifp->drvr;
	s32 err;
	u32 buflen;

	if (fwerr)
		*fwerr = 0;

	mutex_lock(&drvr->proto_block);

	brcmf_dbg(FIL, "ifidx=%d, name=%s, len=%d\n", ifp->ifidx, name, len);
	brcmf_dbg_hex_dump(BRCMF_FIL_ON(), data,
			   min_t(uint, len, MAX_HEX_DUMP_LEN), "data\n");

	buflen = brcmf_create_iovar(name, data, len, drvr->proto_buf,
				    sizeof(drvr->proto_buf));
	if (buflen) {
		err = brcmf_fil_cmd_data(ifp, BRCMF_C_SET_VAR, drvr->proto_buf,
					 buflen, true, fwerr);
	} else {
		err = -EPERM;
		bphy_err(drvr, "Creating iovar failed\n");
	}

	mutex_unlock(&drvr->proto_block);
	return err;
}

s32
brcmf_fil_iovar_data_set(struct brcmf_if *ifp, const char *name, const void *data,
			 u32 len)
{
	return brcmf_fil_iovar_data_set_fwerr(ifp, name, data, len, NULL);
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fil_iovar_data_set);

s32
brcmf_fil_iovar_data_get(struct brcmf_if *ifp, const char *name, void *data,
			 u32 len)
{
	struct brcmf_pub *drvr = ifp->drvr;
	s32 err;
	u32 buflen;

	mutex_lock(&drvr->proto_block);

	buflen = brcmf_create_iovar(name, data, len, drvr->proto_buf,
				    sizeof(drvr->proto_buf));
	if (buflen) {
		err = brcmf_fil_cmd_data(ifp, BRCMF_C_GET_VAR, drvr->proto_buf,
					 buflen, false, NULL);
		if (err == 0 && len)
			memcpy(data, drvr->proto_buf, len);
	} else {
		err = -EPERM;
		bphy_err(drvr, "Creating iovar failed\n");
	}

	brcmf_dbg(FIL, "ifidx=%d, name=%s, len=%d, err=%d\n", ifp->ifidx, name,
		  len, err);
	brcmf_dbg_hex_dump(BRCMF_FIL_ON(), data,
			   min_t(uint, len, MAX_HEX_DUMP_LEN), "data\n");

	mutex_unlock(&drvr->proto_block);
	return err;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fil_iovar_data_get);

s32 brcmf_fil_iovar_data_get_len(struct brcmf_if *ifp, const char *name,
			       void *data, u32 len, u32 *ret_len)
{
	struct brcmf_pub *drvr = ifp->drvr;
	u32 buflen, received = 0;
	s32 err, fwerr = 0;

	if (!ret_len)
		return -EINVAL;

	*ret_len = 0;
	if (len && !data)
		return -EINVAL;

	mutex_lock(&drvr->proto_block);
	if (drvr->bus_if->state != BRCMF_BUS_UP) {
		err = -EIO;
		goto done;
	}
	if (len > BRCMF_DCMD_MAXLEN) {
		err = -EINVAL;
		goto done;
	}
	memset(drvr->proto_buf, 0, sizeof(drvr->proto_buf));
	buflen = brcmf_create_iovar(name, data, len, drvr->proto_buf,
				  sizeof(drvr->proto_buf));
	if (!buflen || buflen > BRCMF_DCMD_MAXLEN) {
		err = -EINVAL;
		goto done;
	}
	err = brcmf_proto_query_dcmd_len(drvr, ifp->ifidx, BRCMF_C_GET_VAR,
				       drvr->proto_buf, buflen, &fwerr,
				       &received);
	if (!err && fwerr < 0)
		err = -EBADE;
	if (!err) {
		*ret_len = min_t(u32, len, received);
		if (*ret_len)
			memcpy(data, drvr->proto_buf, *ret_len);
	}
done:
	mutex_unlock(&drvr->proto_block);
	return err;
}

static u32
brcmf_create_bsscfg(s32 bsscfgidx, const char *name, char *data, u32 datalen,
		    char *buf, u32 buflen)
{
	const s8 *prefix = "bsscfg:";
	s8 *p;
	size_t prefixlen;
	size_t namelen;
	size_t hdrlen;
	__le32 bsscfgidx_le;

	if (bsscfgidx == 0)
		return brcmf_create_iovar(name, data, datalen, buf, buflen);

	if (datalen && !data)
		return 0;

	prefixlen = strlen(prefix);
	namelen = strlen(name) + 1; /* length of iovar name + null */
	if (namelen > buflen ||
	    prefixlen + sizeof(bsscfgidx_le) > buflen - namelen) {
		brcmf_err("buffer is too short\n");
		return 0;
	}
	hdrlen = prefixlen + namelen + sizeof(bsscfgidx_le);
	if (datalen > buflen - hdrlen) {
		brcmf_err("buffer is too short\n");
		return 0;
	}

	p = buf;

	/* copy prefix, no null */
	memcpy(p, prefix, prefixlen);
	p += prefixlen;

	/* copy iovar name including null */
	memcpy(p, name, namelen);
	p += namelen;

	/* bss config index as first data */
	bsscfgidx_le = cpu_to_le32(bsscfgidx);
	memcpy(p, &bsscfgidx_le, sizeof(bsscfgidx_le));
	p += sizeof(bsscfgidx_le);

	/* parameter buffer follows */
	if (datalen)
		memcpy(p, data, datalen);

	return hdrlen + datalen;
}

s32
brcmf_fil_bsscfg_data_set(struct brcmf_if *ifp, const char *name,
			  void *data, u32 len)
{
	struct brcmf_pub *drvr = ifp->drvr;
	s32 err;
	u32 buflen;

	mutex_lock(&drvr->proto_block);

	brcmf_dbg(FIL, "ifidx=%d, bsscfgidx=%d, name=%s, len=%d\n", ifp->ifidx,
		  ifp->bsscfgidx, name, len);
	brcmf_dbg_hex_dump(BRCMF_FIL_ON(), data,
			   min_t(uint, len, MAX_HEX_DUMP_LEN), "data\n");

	buflen = brcmf_create_bsscfg(ifp->bsscfgidx, name, data, len,
				     drvr->proto_buf, sizeof(drvr->proto_buf));
	if (buflen) {
		err = brcmf_fil_cmd_data(ifp, BRCMF_C_SET_VAR, drvr->proto_buf,
					 buflen, true, NULL);
	} else {
		err = -EPERM;
		bphy_err(drvr, "Creating bsscfg failed\n");
	}

	mutex_unlock(&drvr->proto_block);
	return err;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fil_bsscfg_data_set);

s32
brcmf_fil_bsscfg_data_get(struct brcmf_if *ifp, const char *name,
			  void *data, u32 len)
{
	struct brcmf_pub *drvr = ifp->drvr;
	s32 err;
	u32 buflen;

	mutex_lock(&drvr->proto_block);

	buflen = brcmf_create_bsscfg(ifp->bsscfgidx, name, data, len,
				     drvr->proto_buf, sizeof(drvr->proto_buf));
	if (buflen) {
		err = brcmf_fil_cmd_data(ifp, BRCMF_C_GET_VAR, drvr->proto_buf,
					 buflen, false, NULL);
		if (err == 0 && len)
			memcpy(data, drvr->proto_buf, len);
	} else {
		err = -EPERM;
		bphy_err(drvr, "Creating bsscfg failed\n");
	}
	brcmf_dbg(FIL, "ifidx=%d, bsscfgidx=%d, name=%s, len=%d, err=%d\n",
		  ifp->ifidx, ifp->bsscfgidx, name, len, err);
	brcmf_dbg_hex_dump(BRCMF_FIL_ON(), data,
			   min_t(uint, len, MAX_HEX_DUMP_LEN), "data\n");

	mutex_unlock(&drvr->proto_block);
	return err;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fil_bsscfg_data_get);

static u32 brcmf_create_xtlv(const char *name, u16 id, char *data, u32 len,
			     char *buf, u32 buflen)
{
	size_t nmlen;
	size_t xtlvlen;

	if (len > U16_MAX || (len && !data))
		return 0;

	nmlen = strlen(name) + 1;
	xtlvlen = brcmf_xtlv_data_size(len, BRCMF_XTLV_OPTION_ALIGN32);
	if (nmlen > buflen || xtlvlen > buflen - nmlen) {
		brcmf_err("buffer is too short\n");
		return 0;
	}

	memcpy(buf, name, nmlen);
	memset(buf + nmlen, 0, xtlvlen);
	brcmf_xtlv_pack_header((void *)(buf + nmlen), id, len, data,
			       BRCMF_XTLV_OPTION_ALIGN32);

	return nmlen + xtlvlen;
}

s32 brcmf_fil_xtlv_data_set(struct brcmf_if *ifp, const char *name, u16 id,
			    void *data, u32 len)
{
	struct brcmf_pub *drvr = ifp->drvr;
	s32 err;
	u32 buflen;

	mutex_lock(&drvr->proto_block);

	brcmf_dbg(FIL, "ifidx=%d, name=%s, id=%u, len=%u\n", ifp->ifidx, name,
		  id, len);
	brcmf_dbg_hex_dump(BRCMF_FIL_ON(), data,
			   min_t(uint, len, MAX_HEX_DUMP_LEN), "data\n");

	buflen = brcmf_create_xtlv(name, id, data, len,
				   drvr->proto_buf, sizeof(drvr->proto_buf));
	if (buflen) {
		err = brcmf_fil_cmd_data(ifp, BRCMF_C_SET_VAR, drvr->proto_buf,
					 buflen, true, NULL);
	} else {
		err = -EPERM;
		bphy_err(drvr, "Creating xtlv failed\n");
	}

	mutex_unlock(&drvr->proto_block);
	return err;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fil_xtlv_data_set);

s32 brcmf_fil_xtlv_data_get(struct brcmf_if *ifp, const char *name, u16 id,
			    void *data, u32 len)
{
	struct brcmf_pub *drvr = ifp->drvr;
	s32 err;
	u32 buflen;

	mutex_lock(&drvr->proto_block);

	buflen = brcmf_create_xtlv(name, id, data, len,
				   drvr->proto_buf, sizeof(drvr->proto_buf));
	if (buflen) {
		err = brcmf_fil_cmd_data(ifp, BRCMF_C_GET_VAR, drvr->proto_buf,
					 buflen, false, NULL);
		if (err == 0 && len)
			memcpy(data, drvr->proto_buf, len);
	} else {
		err = -EPERM;
		bphy_err(drvr, "Creating bsscfg failed\n");
	}
	brcmf_dbg(FIL, "ifidx=%d, name=%s, id=%u, len=%u, err=%d\n",
		  ifp->ifidx, name, id, len, err);
	brcmf_dbg_hex_dump(BRCMF_FIL_ON(), data,
			   min_t(uint, len, MAX_HEX_DUMP_LEN), "data\n");

	mutex_unlock(&drvr->proto_block);
	return err;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fil_xtlv_data_get);

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>

struct brcmf_fwil_test_state {
	int ret;
	int fwerr;
	bool write_fwerr;
	u32 received;
	unsigned int calls;
};

static int brcmf_fwil_test_query_dcmd(struct brcmf_pub *drvr, int ifidx,
				      uint cmd, void *buf, uint len,
				      int *fwerr)
{
	struct brcmf_fwil_test_state *st = drvr->proto->pd;

	st->calls++;
	if (st->write_fwerr)
		*fwerr = st->fwerr;
	return st->ret;
}

static int brcmf_fwil_test_query_dcmd_len(struct brcmf_pub *drvr, int ifidx,
					  uint cmd, void *buf, uint len,
					  int *fwerr, u32 *ret_len)
{
	struct brcmf_fwil_test_state *st = drvr->proto->pd;

	st->calls++;
	if (st->write_fwerr)
		*fwerr = st->fwerr;
	*ret_len = st->received;
	return st->ret;
}

static void brcmf_fwil_test_transport_error_with_fwerr(struct kunit *test)
{
	struct brcmf_fwil_test_state st = {
		.ret = -ETIMEDOUT,
		.fwerr = 0,
		.write_fwerr = true,
	};
	struct brcmf_proto proto = {
		.query_dcmd = brcmf_fwil_test_query_dcmd,
	};
	struct brcmf_bus bus_if = { .state = BRCMF_BUS_UP };
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = {};
	u8 out[8];
	s32 err;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	mutex_init(&drvr->proto_block);
	drvr->bus_if = &bus_if;
	drvr->proto = &proto;
	proto.pd = &st;
	memset(drvr->proto_buf, 0x5a, sizeof(drvr->proto_buf));

	ifp.drvr = drvr;
	ifp.fwil_fwerr = true;
	memset(out, 0xa5, sizeof(out));

	/* Transport error must not be masked by fwerr == 0 or copy stale buf. */
	err = brcmf_fil_iovar_data_get(&ifp, "ver", out, sizeof(out));
	KUNIT_EXPECT_EQ(test, err, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, out[0], 0xa5);

	/* Transport error that leaves *fwerr untouched must also return err. */
	st.write_fwerr = false;
	err = brcmf_fil_cmd_data_get(&ifp, BRCMF_C_GET_VAR, out, sizeof(out));
	KUNIT_EXPECT_EQ(test, err, -ETIMEDOUT);
}

static void brcmf_fwil_test_iovar_overflow_and_null(struct kunit *test)
{
	char buf[64];
	u32 len;

	/* u32 wraparound: strlen("ver") + 1 + (U32_MAX - 2) == 1 <= 64. */
	len = brcmf_create_iovar("ver", NULL, U32_MAX - 2, buf, sizeof(buf));
	KUNIT_EXPECT_EQ(test, len, 0U);

	/* Non-zero datalen with NULL data must be rejected. */
	len = brcmf_create_iovar("ver", NULL, 16, buf, sizeof(buf));
	KUNIT_EXPECT_EQ(test, len, 0U);
}

static void brcmf_fwil_test_xtlv_overflow_and_padding(struct kunit *test)
{
	char buf[64];
	char payload[1] = { 0x42 };
	u32 len;

	/*
	 * 0xfffffffc wraps brcmf_xtlv_data_size(int, ALIGN32) to 0 while
	 * truncating u16 wire length to 0xfffc.
	 */
	len = brcmf_create_xtlv("x", 1, NULL, 0xfffffffcU, buf, sizeof(buf));
	KUNIT_EXPECT_EQ(test, len, 0U);

	/* Trailing 32-bit alignment padding bytes must be zeroed. */
	memset(buf, 0xaa, sizeof(buf));
	len = brcmf_create_xtlv("x", 1, payload, sizeof(payload), buf,
				sizeof(buf));
	KUNIT_EXPECT_EQ(test, len, 10U);
	KUNIT_EXPECT_EQ(test, (u8)buf[6], 0x42);
	KUNIT_EXPECT_EQ(test, (u8)buf[7], 0x00);
	KUNIT_EXPECT_EQ(test, (u8)buf[8], 0x00);
	KUNIT_EXPECT_EQ(test, (u8)buf[9], 0x00);
}

static void brcmf_fwil_test_get_len_null_data(struct kunit *test)
{
	struct brcmf_fwil_test_state st = {
		.ret = -ETIMEDOUT,
		.fwerr = 0,
		.write_fwerr = true,
	};
	struct brcmf_proto proto = {
		.query_dcmd_len = brcmf_fwil_test_query_dcmd_len,
	};
	struct brcmf_bus bus_if = { .state = BRCMF_BUS_UP };
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = {};
	u32 ret_len = 99;
	s32 err;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	mutex_init(&drvr->proto_block);
	drvr->bus_if = &bus_if;
	drvr->proto = &proto;
	proto.pd = &st;
	ifp.drvr = drvr;

	err = brcmf_fil_iovar_data_get_len(&ifp, "ver", NULL, 16, &ret_len);
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_EQ(test, ret_len, 0U);
	KUNIT_EXPECT_EQ(test, st.calls, 0U);
}

static void brcmf_fwil_test_bsscfg_and_nonnull_overflows(struct kunit *test)
{
	struct brcmf_fwil_test_state st = {
		.ret = 0,
		.fwerr = -BRCMF_FW_UNSUPPORTED,
		.write_fwerr = true,
	};
	struct brcmf_proto proto = {
		.query_dcmd = brcmf_fwil_test_query_dcmd,
	};
	struct brcmf_bus bus_if = { .state = BRCMF_BUS_UP };
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = {};
	char payload[8] = "abcdefg";
	char buf[64];

	/* Non-NULL wraparound payloads must be rejected cleanly. */
	KUNIT_EXPECT_EQ(test,
			brcmf_create_iovar("ver", payload, U32_MAX - 2,
					   buf, sizeof(buf)),
			0U);
	KUNIT_EXPECT_EQ(test,
			brcmf_create_bsscfg(1, "ver", NULL, 8, buf,
					    sizeof(buf)),
			0U);
	KUNIT_EXPECT_EQ(test,
			brcmf_create_bsscfg(1, "ver", payload, U32_MAX - 10,
					    buf, sizeof(buf)),
			0U);
	KUNIT_EXPECT_EQ(test,
			brcmf_create_xtlv("x", 1, payload, 0xfffffffcU, buf,
					  sizeof(buf)),
			0U);
	KUNIT_EXPECT_EQ(test,
			brcmf_create_xtlv("x", 1, payload, U16_MAX + 1, buf,
					  sizeof(buf)),
			0U);

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	mutex_init(&drvr->proto_block);
	drvr->bus_if = &bus_if;
	drvr->proto = &proto;
	proto.pd = &st;
	ifp.drvr = drvr;

	/* Firmware error propagation when transport succeeds. */
	ifp.fwil_fwerr = true;
	KUNIT_EXPECT_EQ(test,
			brcmf_fil_cmd_data_get(&ifp, BRCMF_C_GET_VAR, payload,
					       sizeof(payload)),
			-BRCMF_FW_UNSUPPORTED);
	ifp.fwil_fwerr = false;
	st.fwerr = S32_MIN;
	KUNIT_EXPECT_EQ(test,
			brcmf_fil_cmd_data_get(&ifp, BRCMF_C_GET_VAR, payload,
					       sizeof(payload)),
			-EBADE);
	KUNIT_EXPECT_EQ(test,
			brcmf_fil_iovar_data_get_len(&ifp, "ver", payload,
						     sizeof(payload), NULL),
			-EINVAL);
}

static struct kunit_case brcmf_fwil_test_cases[] = {
	KUNIT_CASE(brcmf_fwil_test_transport_error_with_fwerr),
	KUNIT_CASE(brcmf_fwil_test_iovar_overflow_and_null),
	KUNIT_CASE(brcmf_fwil_test_xtlv_overflow_and_padding),
	KUNIT_CASE(brcmf_fwil_test_get_len_null_data),
	KUNIT_CASE(brcmf_fwil_test_bsscfg_and_nonnull_overflows),
	{}
};

static struct kunit_suite brcmf_fwil_test_suite = {
	.name = "brcmfmac-fwil",
	.test_cases = brcmf_fwil_test_cases,
};

kunit_test_suite(brcmf_fwil_test_suite);
#endif
