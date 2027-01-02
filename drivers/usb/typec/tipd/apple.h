/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What core.c and apple.c, the Apple CD321x and SN201202x variants, use of
 * each other. Both are linked into tps6598x-core and nothing here is exported:
 * other modules include tps6598x.h only.
 */
#ifndef __TIPD_APPLE_H__
#define __TIPD_APPLE_H__

#include <linux/types.h>
#include <linux/units.h>

#include "tps6598x.h"

/* Register offsets */
#define TPS_REG_VID			0x00
#define TPS_REG_CMD1			0x08
#define TPS_REG_DATA1			0x09
#define TPS_REG_VERSION			0x0F
#define TPS_REG_INT_EVENT1		0x14
#define TPS_REG_INT_EVENT2		0x15
#define TPS_REG_INT_MASK1		0x16
#define TPS_REG_INT_MASK2		0x17
#define TPS_REG_INT_CLEAR1		0x18
#define TPS_REG_INT_CLEAR2		0x19
#define TPS_REG_STATUS			0x1a
#define TPS_REG_SYSTEM_POWER_STATE	0x20
#define TPS_REG_USB4_STATUS		0x24
#define TPS_REG_SYSTEM_CONF		0x28
#define TPS_REG_CTRL_CONF		0x29
#define TPS_REG_BOOT_STATUS		0x2D
#define TPS_REG_RX_SOURCE_CAPS		0x30
#define TPS_REG_ACTIVE_CONTRACT_RDO	0x35
#define TPS_REG_POWER_STATUS		0x3f
#define TPS_REG_PD_STATUS		0x40
#define TPS_REG_RX_IDENTITY_SOP		0x48
#define TPS_REG_CF_VID_STATUS		0x5e
#define TPS_REG_DP_SID_STATUS		0x58
#define TPS_REG_INTEL_VID_STATUS	0x59
#define TPS_REG_DATA_STATUS		0x5f
#define TPS_REG_SLEEP_CONF		0x70

/* What TPS_REG_MODE can read, as indices into tps6598x_modes */
enum {
	TPS_MODE_APP,
	TPS_MODE_BOOT,
	TPS_MODE_BIST,
	TPS_MODE_DISC,
	TPS_MODE_PTCH,
	TPS_MODE_APP1,
	TPS_MODE_DBMA,
	TPS_MODE_COUNT,
};

extern const char *const tps6598x_modes[TPS_MODE_COUNT];

/* Unrecognized commands will be replaced with "!CMD" */
#define INVALID_CMD(_cmd_)		(_cmd_ == 0x444d4321)

/*
 * After a PR_Swap is accepted, the initial sink waits up to tPSSourceOff
 * (920 ms) for the initial source's PS_RDY, and the initial source then
 * waits up to tPSSourceOn (480 ms) for the new source's PS_RDY (USB Power
 * Delivery, PR_Swap timers). Give the swap command enough time to cover the
 * full transition, and if it still times out, keep polling STATUS for the
 * requested role before reporting -ETIMEDOUT.
 */
#define TPS_PR_SWAP_CMD_TIMEOUT_MS	2000
#define TPS_PR_SWAP_TIMEOUT_US		(1400 * USEC_PER_MSEC)
#define TPS_PR_SWAP_POLL_US		(10 * USEC_PER_MSEC)

/* core.c: register access and commands */
int tps6598x_block_write(struct tps6598x *tps, u8 reg, const void *val, size_t len);
int tps6598x_exec_cmd(struct tps6598x *tps, const char *cmd,
		      size_t in_len, const u8 *in_data,
		      size_t out_len, u8 *out_data);
int tps6598x_exec_cmd_gap(struct tps6598x *tps, const char *cmd,
			  size_t in_len, const u8 *in_data,
			  size_t out_len, u8 *out_data,
			  u32 cmd_timeout_ms, u32 res_delay_ms,
			  u32 read_gap_us);

static inline int tps6598x_read8(struct tps6598x *tps, u8 reg, u8 *val)
{
	return tps6598x_block_read(tps, reg, val, sizeof(u8));
}

static inline int tps6598x_read16(struct tps6598x *tps, u8 reg, u16 *val)
{
	return tps6598x_block_read(tps, reg, val, sizeof(u16));
}

static inline int tps6598x_read32(struct tps6598x *tps, u8 reg, u32 *val)
{
	return tps6598x_block_read(tps, reg, val, sizeof(u32));
}

static inline int tps6598x_read64(struct tps6598x *tps, u8 reg, u64 *val)
{
	return tps6598x_block_read(tps, reg, val, sizeof(u64));
}

static inline int tps6598x_write8(struct tps6598x *tps, u8 reg, u8 val)
{
	return tps6598x_block_write(tps, reg, &val, sizeof(u8));
}

static inline int tps6598x_write64(struct tps6598x *tps, u8 reg, u64 val)
{
	return tps6598x_block_write(tps, reg, &val, sizeof(u64));
}

static inline int
tps6598x_write_4cc(struct tps6598x *tps, u8 reg, const char *val)
{
	return tps6598x_block_write(tps, reg, val, 4);
}

/* core.c: what the variants share */
int tps6598x_check_mode(struct tps6598x *tps);
bool tps6598x_read_status(struct tps6598x *tps, u32 *status);
bool tps6598x_read_data_status(struct tps6598x *tps);
bool tps6598x_read_power_status(struct tps6598x *tps);
int tps6598x_read_partner_identity(struct tps6598x *tps);
bool tps6598x_safe_after_role(struct tps6598x *tps);
int tps6598x_register_port(struct tps6598x *tps, struct fwnode_handle *fwnode);
int tps6598x_dr_swap_cmd_locked(struct tps6598x *tps, enum typec_data_role role);
int tps6598x_pr_swap_locked(struct tps6598x *tps, enum typec_role role,
			    u32 cmd_timeout_ms, u32 settle_timeout_us,
			    u32 poll_us);

/*
 * apple.c: called for every variant. Each goes by the controller's compatible,
 * its DT properties or its struct tipd_data, and leaves the TI ones as they are.
 */
bool tipd_apple_display_gate_pending(struct tps6598x *tps);
bool tipd_apple_sleep_ssps_rules(struct tps6598x *tps);
u64 tipd_apple_irq_mask(const struct tps6598x *tps);
bool tipd_apple_boot_power_kept(struct tps6598x *tps);
int tipd_apple_boot_power_on(struct tps6598x *tps, u32 *status);
int tipd_apple_reset_inherited_connection(struct tps6598x *tps, u32 *status);
void tipd_apple_port_add(struct tps6598x *tps);
void tipd_apple_port_del(struct tps6598x *tps);
void tipd_apple_shutdown(struct tps6598x *tps);

extern const struct tipd_data tipd_apple_cd321x_data;
extern const struct tipd_data tipd_apple_sn201202x_data;

#endif /* __TIPD_APPLE_H__ */
