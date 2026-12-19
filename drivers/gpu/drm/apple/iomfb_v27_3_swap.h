/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * 27.3 swap_submit request. The 27.0 request is 0xff4 bytes: a 0x6e0-byte swap, then the
 * surfaces and the tail. The firmware facts give only the 27.3 sizes: the request is
 * 0x1144 bytes and the swap 0x830. Where 27.3 put the new bytes is inferred, not traced:
 * this copy assumes 0x40 of them sit just before swap_id (so the 0x98..0x6e0 block moves
 * by 0x40 and swap_enabled/swap_completed land at 0x18c) and the other 0x110 are reserved
 * and zero. A 27.3 hardware row has to confirm the split.
 */
#ifndef _APPLE_IOMFB_V27_3_SWAP_H
#define _APPLE_IOMFB_V27_3_SWAP_H

#include <linux/string.h>
#include <linux/types.h>

#define DCP_V27_SWAP_SIZE	0x6e0
#define DCP_V27_REQ_SIZE	0xff4
#define DCP_V27_3_SWAP_SIZE	0x830
#define DCP_V27_3_REQ_SIZE	0x1144
#define DCP_V27_3_SWAP_ID_OFF	0x98
#define DCP_V27_3_SWAP_ID_SHIFT	0x40

/* Build the 27.3 request from the 27.0 one. dst is DCP_V27_3_REQ_SIZE bytes. */
static inline void dcp_v27_3_swap_req(u8 *dst, const u8 *src)
{
	memset(dst, 0, DCP_V27_3_REQ_SIZE);
	memcpy(dst, src, DCP_V27_3_SWAP_ID_OFF);
	memcpy(dst + DCP_V27_3_SWAP_ID_OFF + DCP_V27_3_SWAP_ID_SHIFT, src + DCP_V27_3_SWAP_ID_OFF,
	       DCP_V27_SWAP_SIZE - DCP_V27_3_SWAP_ID_OFF);
	memcpy(dst + DCP_V27_3_SWAP_SIZE, src + DCP_V27_SWAP_SIZE,
	       DCP_V27_REQ_SIZE - DCP_V27_SWAP_SIZE);
}

#endif
