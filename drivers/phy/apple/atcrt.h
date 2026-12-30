/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Internal definitions for the Apple Type-C retimer (atcrt) control interface.
 */

#ifndef _PHY_APPLE_ATCRT_H
#define _PHY_APPLE_ATCRT_H

#include <linux/bits.h>
#include <linux/mutex.h>
#include <linux/types.h>

struct i2c_client;

#define ATCRT_REG_VENDOR_ID		0x00
#define ATCRT_REG_DEVICE_ID		0x01
#define ATCRT_REG_FW_VERSION_LO		0x0a
#define ATCRT_REG_FW_VERSION_HI		0x0b
#define ATCRT_REG_PHY_VERSION_LO	0x0f
#define ATCRT_REG_PHY_VERSION_HI	0x10
#define ATCRT_REG_PANIC_STATUS		0x11
#define ATCRT_REG_FW_DIGEST		0x14

#define ATCRT_LEN_FW_VERSION_PART	64
#define ATCRT_LEN_FW_VERSION		(ATCRT_LEN_FW_VERSION_PART * 2)
#define ATCRT_LEN_PANIC_STATUS		8
#define ATCRT_LEN_FW_DIGEST		16
#define ATCRT_MAX_REG_LEN		64

#define ATCRT_PANIC_FLAG		BIT_ULL(0)

struct apple_atcrt {
	struct i2c_client *client;
	struct mutex lock; /* serializes bus reads */
};

#if IS_ENABLED(CONFIG_KUNIT)
int apple_atcrt_read_reg(struct apple_atcrt *atcrt, u8 reg, u8 *buf,
			 size_t len);
int apple_atcrt_read_u32(struct apple_atcrt *atcrt, u8 reg, u32 *val);
int apple_atcrt_read_u64(struct apple_atcrt *atcrt, u8 reg, u64 *val);
int apple_atcrt_read_string(struct apple_atcrt *atcrt, u8 reg_lo, u8 reg_hi,
			    char *out, size_t out_size);
int apple_atcrt_is_online(struct apple_atcrt *atcrt, bool *online);
#endif

#endif /* _PHY_APPLE_ATCRT_H */
