// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */

#ifndef _vendor_h_
#define _vendor_h_

#define BROADCOM_OUI	0x001018

enum brcmf_vndr_cmds {
	BRCMF_VNDR_CMDS_UNSPEC,
	BRCMF_VNDR_CMDS_DCMD,
	/* Last in brcmf_vendor_cmds[]; CREATE is gated by brcmf_awdl_enable. */
	BRCMF_VNDR_CMDS_AWDL,
	BRCMF_VNDR_CMDS_LAST
};

/**
 * enum brcmf_vndr_awdl_op - operations for BRCMF_VNDR_CMDS_AWDL
 *
 * @BRCMF_VNDR_AWDL_OP_CREATE: create the AWDL interface
 * @BRCMF_VNDR_AWDL_OP_DESTROY: remove the AWDL interface
 */
enum brcmf_vndr_awdl_op {
	BRCMF_VNDR_AWDL_OP_CREATE,
	BRCMF_VNDR_AWDL_OP_DESTROY,
};

/**
 * enum brcmf_nlattrs - nl80211 message attributes
 *
 * @BRCMF_NLATTR_LEN: message body length
 * @BRCMF_NLATTR_DATA: message body
 */
enum brcmf_nlattrs {
	BRCMF_NLATTR_UNSPEC,

	BRCMF_NLATTR_LEN,
	BRCMF_NLATTR_DATA,

	__BRCMF_NLATTR_AFTER_LAST,
	BRCMF_NLATTR_MAX = __BRCMF_NLATTR_AFTER_LAST - 1
};

/**
 * struct brcmf_vndr_dcmd_hdr - message header for cfg80211 vendor command dcmd
 *				support
 *
 * @cmd: common dongle cmd definition
 * @len: length of expecting return buffer
 * @offset: offset of data buffer
 * @set: get or set request(optional)
 * @magic: magic number for verification
 */
struct brcmf_vndr_dcmd_hdr {
	uint cmd;
	int len;
	uint offset;
	uint set;
	uint magic;
};

extern const struct wiphy_vendor_command brcmf_vendor_cmds[];

#endif /* _vendor_h_ */
