// SPDX-License-Identifier: GPL-2.0
/*
 * Driver for TI TPS6598x USB Power Delivery controller family
 *
 * Copyright (C) 2017, Intel Corporation
 * Author: Heikki Krogerus <heikki.krogerus@linux.intel.com>
 */

#include <kunit/visibility.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/acpi.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/interrupt.h>
#include <linux/usb/pd.h>
#include <linux/usb/typec.h>
#include <linux/usb/typec_altmode.h>
#include <linux/usb/typec_mux.h>
#include <linux/usb/typec_retimer.h>
#include <linux/usb/role.h>
#include <linux/workqueue.h>
#include <linux/firmware.h>

#include "apple.h"
#include "tps6598x.h"
#include "trace.h"

/* TPS_REG_SYSTEM_CONF bits */
#define TPS_SYSCONF_PORTINFO(c)		((c) & 7)

/*
 * BPMs task timeout, recommended 5 seconds
 * pg.48 TPS2575 Host Interface Technical Reference
 * Manual (Rev. A)
 * https://www.ti.com/lit/ug/slvuc05a/slvuc05a.pdf
 */
#define TPS_BUNDLE_TIMEOUT	0x32

/* BPMs return code */
#define TPS_TASK_BPMS_INVALID_BUNDLE_SIZE	0x4
#define TPS_TASK_BPMS_INVALID_SLAVE_ADDR	0x5
#define TPS_TASK_BPMS_INVALID_TIMEOUT		0x6

/* PBMc data out */
#define TPS_PBMC_RC	0 /* Return code */
#define TPS_PBMC_DPCS	2 /* device patch complete status */

/* reset de-assertion to ready for operation */
#define TPS_SETUP_MS			1000

enum {
	TPS_PORTINFO_SINK,
	TPS_PORTINFO_SINK_ACCESSORY,
	TPS_PORTINFO_DRP_UFP,
	TPS_PORTINFO_DRP_UFP_DRD,
	TPS_PORTINFO_DRP_DFP,
	TPS_PORTINFO_DRP_DFP_DRD,
	TPS_PORTINFO_SOURCE,
};

/* TPS_REG_RX_IDENTITY_SOP */
struct tps6598x_rx_identity_reg {
	u8 status;
	struct usb_pd_identity identity;
} __packed;

const char *const tps6598x_modes[TPS_MODE_COUNT] = {
	[TPS_MODE_APP]	= "APP ",
	[TPS_MODE_BOOT]	= "BOOT",
	[TPS_MODE_BIST]	= "BIST",
	[TPS_MODE_DISC]	= "DISC",
	[TPS_MODE_PTCH] = "PTCH",
	[TPS_MODE_APP1]	= "APP1",
	[TPS_MODE_DBMA] = "DBMa",
};

#define TPS_CMD_IDLE_POLL_US		10000

static enum power_supply_property tps6598x_psy_props[] = {
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_ONLINE,
};

static enum power_supply_property cd321x_psy_props[] = {
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static const char *tps6598x_psy_name_prefix = "tps6598x-source-psy-";

int tps6598x_block_read(struct tps6598x *tps, u8 reg, void *val, size_t len)
{
	u8 data[TPS_MAX_LEN + 1];
	int ret;

	if (len + 1 > sizeof(data))
		return -EINVAL;

	if (!tps->i2c_protocol)
		return regmap_raw_read(tps->regmap, reg, val, len);

	ret = regmap_raw_read(tps->regmap, reg, data, len + 1);
	if (ret)
		return ret;

	if (data[0] < len)
		return -EIO;

	memcpy(val, &data[1], len);
	return 0;
}
EXPORT_SYMBOL_GPL(tps6598x_block_read);

int tps6598x_block_write(struct tps6598x *tps, u8 reg,
			 const void *val, size_t len)
{
	u8 data[TPS_MAX_LEN + 1];

	if (len + 1 > sizeof(data))
		return -EINVAL;

	if (!tps->i2c_protocol)
		return regmap_raw_write(tps->regmap, reg, val, len);

	data[0] = len;
	memcpy(&data[1], val, len);

	return regmap_raw_write(tps->regmap, reg, data, len + 1);
}

int tps6598x_read_partner_identity(struct tps6598x *tps)
{
	struct tps6598x_rx_identity_reg id;
	int ret;

	ret = tps6598x_block_read(tps, TPS_REG_RX_IDENTITY_SOP,
				  &id, sizeof(id));
	if (ret)
		return ret;

	tps->partner_identity = id.identity;

	return 0;
}

static int tps6598x_set_data_role(struct tps6598x *tps,
				  enum typec_data_role role, bool connected)
{
	enum usb_role role_val;
	int ret;

	if (role == TYPEC_HOST)
		role_val = USB_ROLE_HOST;
	else
		role_val = USB_ROLE_DEVICE;

	if (!connected)
		role_val = USB_ROLE_NONE;

	ret = usb_role_switch_set_role(tps->role_sw, role_val);
	/* An unregistered role switch has already stopped its controller. */
	if (ret && (connected || ret != -EOPNOTSUPP ||
		    usb_role_switch_get_role(tps->role_sw) != USB_ROLE_NONE))
		return ret;
	typec_set_data_role(tps->port, role);
	return 0;
}

static int tps6598x_connect(struct tps6598x *tps, u32 status)
{
	struct typec_partner_desc desc = { };
	enum typec_pwr_opmode mode;
	int ret;

	if (tps->partner)
		return 0;

	mode = TPS_POWER_STATUS_PWROPMODE(tps->pwr_status);

	desc.usb_pd = mode == TYPEC_PWR_MODE_PD;
	desc.accessory = TYPEC_ACCESSORY_NONE; /* XXX: handle accessories */

	if (desc.usb_pd) {
		ret = tps6598x_read_partner_identity(tps);
		if (ret)
			return ret;
		desc.identity = &tps->partner_identity;
	}

	typec_set_pwr_opmode(tps->port, mode);
	typec_set_pwr_role(tps->port, TPS_STATUS_TO_TYPEC_PORTROLE(status));
	typec_set_vconn_role(tps->port, TPS_STATUS_TO_TYPEC_VCONN(status));
	if (TPS_STATUS_TO_UPSIDE_DOWN(status))
		typec_set_orientation(tps->port, TYPEC_ORIENTATION_REVERSE);
	else
		typec_set_orientation(tps->port, TYPEC_ORIENTATION_NORMAL);
	typec_set_mode(tps->port, TYPEC_STATE_USB);
	ret = tps6598x_set_data_role(tps, TPS_STATUS_TO_TYPEC_DATAROLE(status), true);
	if (ret)
		return ret;

	tps->partner = typec_register_partner(tps->port, &desc);
	if (IS_ERR(tps->partner)) {
		ret = PTR_ERR(tps->partner);
		tps->partner = NULL;
		return ret;
	}

	if (desc.identity)
		typec_partner_set_identity(tps->partner);

	power_supply_changed(tps->psy);

	return 0;
}

void tps6598x_unregister_partner_pd(struct tps6598x *tps)
{
	if (tps->partner)
		typec_partner_set_usb_power_delivery(tps->partner, NULL);
	usb_power_delivery_unregister_capabilities(tps->partner_source_caps);
	tps->partner_source_caps = NULL;
	usb_power_delivery_unregister(tps->partner_pd);
	tps->partner_pd = NULL;
}
EXPORT_SYMBOL_IF_KUNIT(tps6598x_unregister_partner_pd);

static void tps6598x_drop_partner(struct tps6598x *tps, u32 status)
{
	if (tps->partner_altmode_dp) {
		typec_altmode_update_active(tps->partner_altmode_dp, false);
		typec_unregister_altmode(tps->partner_altmode_dp);
		tps->partner_altmode_dp = NULL;
	}
	tps6598x_unregister_partner_pd(tps);
	if (!IS_ERR(tps->partner))
		typec_unregister_partner(tps->partner);
	tps->partner = NULL;
	typec_set_pwr_opmode(tps->port, TYPEC_PWR_MODE_USB);
	typec_set_pwr_role(tps->port, TPS_STATUS_TO_TYPEC_PORTROLE(status));
	typec_set_vconn_role(tps->port, TPS_STATUS_TO_TYPEC_VCONN(status));
}

/* The mux provider knows whether this is a fixed host or a switched PHY. */
bool tps6598x_safe_after_role(struct tps6598x *tps)
{
	return tps->role_sw && typec_mux_safe_after_role(tps->mux);
}

static int tps6598x_disconnect(struct tps6598x *tps, u32 status)
{
	struct typec_mux_state safe = { .mode = TYPEC_STATE_SAFE };
	bool prepared = tps->remove_safe_prepared;
	int ret;

	tps->remove_safe_prepared = false;
	tps6598x_drop_partner(tps, status);
	if (!prepared) {
		typec_set_orientation(tps->port, TYPEC_ORIENTATION_NONE);
		ret = typec_mux_begin(tps->mux, &safe);
		if (ret)
			return ret;
		/* Leave shared PHY shutdown to its USB role consumer. */
		if (!tps6598x_safe_after_role(tps)) {
			ret = typec_mux_apply(tps->mux);
			if (ret)
				return ret;
		}
	}
	ret = tps6598x_set_data_role(tps, TPS_STATUS_TO_TYPEC_DATAROLE(status), false);
	if (ret) {
		/* Keep recovery ownership; a live PHY must not receive SAFE. */
		typec_mux_abort(tps->mux);
		return ret;
	}
	ret = typec_mux_end(tps->mux);
	if (ret)
		return ret;

	power_supply_changed(tps->psy);
	return 0;
}

/*
 * With a gap, the command register is read once per gap until the command has ended, the first
 * time a quarter of a gap after the command was written, and the caller may sleep. Without one
 * it is read back to back, as before.
 */
static int __tps6598x_exec_cmd_gap(struct tps6598x *tps, const char *cmd,
				   size_t in_len, const u8 *in_data,
				   size_t out_len, u8 *out_data,
				   u32 cmd_timeout_ms, u32 res_delay_ms,
				   u32 read_gap_us, bool *cmd_timed_out)
{
	unsigned long timeout, note;
	bool first = true;
	u32 val;
	int ret;

	if (cmd_timed_out)
		*cmd_timed_out = false;

	ret = tps6598x_read32(tps, TPS_REG_CMD1, &val);
	if (ret)
		return ret;
	if (val && !INVALID_CMD(val))
		return -EBUSY;

	if (in_len) {
		ret = tps6598x_block_write(tps, TPS_REG_DATA1,
					   in_data, in_len);
		if (ret)
			return ret;
	}

	ret = tps6598x_write_4cc(tps, TPS_REG_CMD1, cmd);
	if (ret < 0)
		return ret;

	timeout = jiffies + msecs_to_jiffies(cmd_timeout_ms);
	note = jiffies + HZ;

	do {
		if (read_gap_us) {
			u32 gap = first ? read_gap_us / 4 : read_gap_us;

			usleep_range(gap, gap + gap / 4);
			first = false;
		}
		ret = tps6598x_read32(tps, TPS_REG_CMD1, &val);
		if (ret)
			return ret;
		if (INVALID_CMD(val))
			return -EINVAL;

		/*
		 * A command that has already cleared CMD1 has completed, even
		 * if the read landed past the deadline; continue to check
		 * DATA1 instead of reporting a false timeout.
		 */
		if (val && time_is_before_jiffies(timeout)) {
			if (cmd_timed_out)
				*cmd_timed_out = true;
			return -ETIMEDOUT;
		}
		/* A command with a long limit is not waited for in silence: a line each second */
		if (val && cmd_timeout_ms > 1000 && time_is_before_jiffies(note) &&
		    tipd_apple_sleep_ssps_rules(tps)) {
			dev_info(tps->dev, "command %.4s not done after %u ms (limit %u ms)\n", cmd,
				 jiffies_to_msecs(jiffies - (timeout - msecs_to_jiffies(cmd_timeout_ms))),
				 cmd_timeout_ms);
			note += HZ;
		}
	} while (val);

	/* some commands require delay for the result to be available */
	mdelay(res_delay_ms);

	if (out_len) {
		ret = tps6598x_block_read(tps, TPS_REG_DATA1,
					  out_data, out_len);
		if (ret)
			return ret;
		val = out_data[0];
	} else {
		ret = tps6598x_block_read(tps, TPS_REG_DATA1, &val, sizeof(u8));
		if (ret)
			return ret;
	}

	switch (val) {
	case TPS_TASK_TIMEOUT:
		if (cmd_timed_out)
			*cmd_timed_out = true;
		return -ETIMEDOUT;
	case TPS_TASK_REJECTED:
		return -EPERM;
	default:
		break;
	}

	return 0;
}

int tps6598x_exec_cmd_gap(struct tps6598x *tps, const char *cmd,
			  size_t in_len, const u8 *in_data,
			  size_t out_len, u8 *out_data,
			  u32 cmd_timeout_ms, u32 res_delay_ms,
			  u32 read_gap_us)
{
	return __tps6598x_exec_cmd_gap(tps, cmd, in_len, in_data, out_len,
				       out_data, cmd_timeout_ms, res_delay_ms,
				       read_gap_us, NULL);
}

int tps6598x_exec_cmd_tmo(struct tps6598x *tps, const char *cmd,
			  size_t in_len, const u8 *in_data,
			  size_t out_len, u8 *out_data,
			  u32 cmd_timeout_ms, u32 res_delay_ms)
{
	return tps6598x_exec_cmd_gap(tps, cmd, in_len, in_data, out_len, out_data,
				     cmd_timeout_ms, res_delay_ms, 0);
}
EXPORT_SYMBOL_GPL(tps6598x_exec_cmd_tmo);

int tps6598x_exec_cmd(struct tps6598x *tps, const char *cmd,
		      size_t in_len, const u8 *in_data,
		      size_t out_len, u8 *out_data)
{
	return tps6598x_exec_cmd_tmo(tps, cmd, in_len, in_data,
				     out_len, out_data, 1000, 0);
}

/**
 * tipd_cmd_wait_idle - wait for the controller to end the command it is running
 * @tps: the controller
 * @timeout_ms: how long to wait
 * @busy: if not NULL, set to the command still running at the end, or 0
 *
 * The command register holds a command's 4CC until the controller has ended it, and then
 * reads 0, or "!CMD" for a command it did not know. That is the controller's only report of a
 * command's end. A command that this driver gave up waiting for, or that a reboot cut short,
 * keeps running, and the next command written meanwhile is refused (-EBUSY). A read that
 * fails is taken as the controller still being busy, as a bus with a busy controller on it can
 * fail reads.
 *
 * Return: 0 once the controller is idle, -ETIMEDOUT if a command is still running at the end,
 * or the error of the last read if the register could not be read until then.
 */
int tipd_cmd_wait_idle(struct tps6598x *tps, unsigned int timeout_ms, u32 *busy)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(timeout_ms);
	u32 val = 0;
	int ret;

	if (busy)
		*busy = 0;
	for (;;) {
		ret = tps6598x_read32(tps, TPS_REG_CMD1, &val);
		if (!ret && (!val || INVALID_CMD(val)))
			return 0;
		if (time_is_before_jiffies(timeout))
			break;
		usleep_range(TPS_CMD_IDLE_POLL_US, TPS_CMD_IDLE_POLL_US + TPS_CMD_IDLE_POLL_US / 4);
	}
	if (ret)
		return ret;
	if (busy)
		*busy = val;
	return -ETIMEDOUT;
}
EXPORT_SYMBOL_GPL(tipd_cmd_wait_idle);

/*
 * Write a command without the check that the controller has ended the last one. Only for a
 * reset of a controller whose last command does not end (see tipd_cmd_wait_idle()).
 */
int tipd_cmd_write_busy(struct tps6598x *tps, const char *cmd)
{
	return tps6598x_write_4cc(tps, TPS_REG_CMD1, cmd);
}
EXPORT_SYMBOL_GPL(tipd_cmd_write_busy);

VISIBLE_IF_KUNIT int tps6598x_dr_set(struct typec_port *port, enum typec_data_role role)
{
	const char *cmd = (role == TYPEC_DEVICE) ? "SWUF" : "SWDF";
	struct tps6598x *tps = typec_get_drvdata(port);
	u32 status;
	int ret;

	/*
	 * On some controllers (the J613's) SWDF/SWUF can stay busy forever.
	 * Keep the negotiated data role rather than wedge the command mailbox.
	 */
	if (device_property_read_bool(tps->dev, "apple,no-data-role-swap"))
		return -EOPNOTSUPP;

	mutex_lock(&tps->lock);

	ret = tps6598x_exec_cmd(tps, cmd, 0, NULL, 0, NULL);
	if (ret)
		goto out_unlock;

	ret = tps6598x_read32(tps, TPS_REG_STATUS, &status);
	if (ret)
		goto out_unlock;

	if (!(status & TPS_STATUS_PLUG_PRESENT) || role != TPS_STATUS_TO_TYPEC_DATAROLE(status)) {
		ret = -EPROTO;
		goto out_unlock;
	}

	ret = tps6598x_set_data_role(tps, role, true);

out_unlock:
	mutex_unlock(&tps->lock);

	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tps6598x_dr_set);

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

VISIBLE_IF_KUNIT int tps6598x_pr_swap(struct tps6598x *tps, enum typec_role role,
				      u32 cmd_timeout_ms, u32 settle_timeout_us,
				      u32 poll_us)
{
	const char *cmd = (role == TYPEC_SINK) ? "SWSk" : "SWSr";
	bool cmd_timed_out = false;
	u32 status;
	int cmd_ret, ret, err;

	mutex_lock(&tps->lock);

	cmd_ret = __tps6598x_exec_cmd_gap(tps, cmd, 0, NULL, 0, NULL,
					  cmd_timeout_ms, 0, 0, &cmd_timed_out);
	if (cmd_ret && !cmd_timed_out) {
		ret = cmd_ret;
		goto out_unlock;
	}

	/*
	 * The task completes once the swap has been accepted (or may time out
	 * while the swap is still finishing on the wire), but the port role in
	 * STATUS changes only after the power supply transition that follows,
	 * so wait for an attached port in the requested role before calling the
	 * swap a failure.
	 */
	err = read_poll_timeout(tps6598x_read32, ret,
				ret || ((status & TPS_STATUS_PLUG_PRESENT) &&
					TPS_STATUS_TO_TYPEC_PORTROLE(status) == role),
				poll_us, settle_timeout_us, false,
				tps, TPS_REG_STATUS, &status);
	if (ret)
		goto out_unlock;
	if (err) {
		ret = cmd_ret ? cmd_ret : -EPROTO;
		goto out_unlock;
	}

	if (tps->port)
		typec_set_pwr_role(tps->port, role);

out_unlock:
	mutex_unlock(&tps->lock);

	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tps6598x_pr_swap);

VISIBLE_IF_KUNIT int tps6598x_pr_set(struct typec_port *port, enum typec_role role)
{
	struct tps6598x *tps = typec_get_drvdata(port);

	return tps6598x_pr_swap(tps, role, TPS_PR_SWAP_CMD_TIMEOUT_MS,
				TPS_PR_SWAP_TIMEOUT_US, TPS_PR_SWAP_POLL_US);
}
EXPORT_SYMBOL_IF_KUNIT(tps6598x_pr_set);

static const struct typec_operations tps6598x_ops = {
	.dr_set = tps6598x_dr_set,
	.pr_set = tps6598x_pr_set,
};

bool tps6598x_read_status(struct tps6598x *tps, u32 *status)
{
	int ret;

	ret = tps6598x_read32(tps, TPS_REG_STATUS, status);
	if (ret) {
		dev_err(tps->dev, "%s: failed to read status\n", __func__);
		return false;
	}

	if (tps->data->trace_status)
		tps->data->trace_status(*status);

	return true;
}

bool tps6598x_read_data_status(struct tps6598x *tps)
{
	u32 data_status;
	int ret;

	ret = tps6598x_read32(tps, TPS_REG_DATA_STATUS, &data_status);
	if (ret < 0) {
		dev_err(tps->dev, "failed to read data status: %d\n", ret);
		return false;
	}
	tps->data_status = data_status;

	if (tps->data->trace_data_status)
		tps->data->trace_data_status(data_status);

	return true;
}

bool tps6598x_read_power_status(struct tps6598x *tps)
{
	u16 pwr_status;
	int ret;

	ret = tps6598x_read16(tps, TPS_REG_POWER_STATUS, &pwr_status);
	if (ret < 0) {
		dev_err(tps->dev, "failed to read power status: %d\n", ret);
		return false;
	}
	WRITE_ONCE(tps->pwr_status, pwr_status);

	if (tps->data->trace_power_status)
		tps->data->trace_power_status(pwr_status);

	return true;
}

/*
 * TPS66993 deprecated Power_Status register (0x3F). BC1.2 is not supported
 * and the remaining bits are redundant with STATUS register (0x1A).
 * Synthesize pwr_status from the already-read STATUS register.
 */
static bool tps66993_read_power_status(struct tps6598x *tps)
{
	u16 pwr_status = 0;

	/* Same masks as TPS_POWER_STATUS_CONNECTION() / SOURCESINK() / PWROPMODE() in tps6598x.h */
	if (tps->status & TPS_STATUS_PLUG_PRESENT)
		pwr_status |= FIELD_PREP(TPS_POWER_STATUS_CONNECTION_MASK, 1);

	/* SOURCESINK: 1=sink; STATUS.PortRole 1=source, opposite convention */
	if (!TPS_STATUS_TO_TYPEC_PORTROLE(tps->status))
		pwr_status |= FIELD_PREP(TPS_POWER_STATUS_SOURCESINK_MASK, 1);

	if (TPS_STATUS_VBUS_STATUS(tps->status) == TPS_STATUS_VBUS_STATUS_PD)
		pwr_status |= FIELD_PREP(TPS_POWER_STATUS_TYPEC_CURRENT_MASK,
					 TPS_POWER_STATUS_TYPEC_CURRENT_PD);

	tps->pwr_status = pwr_status;

	tps->data->trace_power_status(pwr_status);

	return true;
}

static void tps6598x_handle_plug_event(struct tps6598x *tps, u32 status)
{
	int ret;

	if (status & TPS_STATUS_PLUG_PRESENT) {
		ret = tps6598x_connect(tps, status);
		if (ret)
			dev_err(tps->dev, "failed to register partner\n");
	} else {
		ret = tps6598x_disconnect(tps, status);
		if (ret)
			dev_err(tps->dev, "hardware disconnect failed: %d\n", ret);
	}
}

static bool tps6598x_has_role_changed(struct tps6598x *tps, u32 status)
{
	status ^= tps->status;

	return status & (TPS_STATUS_PORTROLE | TPS_STATUS_DATAROLE);
}

static irqreturn_t tps25750_interrupt(int irq, void *data)
{
	struct tps6598x *tps = data;
	u64 event[2] = { };
	u32 status;
	int ret;

	mutex_lock(&tps->lock);

	ret = tps6598x_block_read(tps, TPS_REG_INT_EVENT1, event, 11);
	if (ret) {
		dev_err(tps->dev, "%s: failed to read events\n", __func__);
		goto err_unlock;
	}
	trace_tps25750_irq(event[0]);

	if (!(event[0] | event[1]))
		goto err_unlock;

	if (!tps6598x_read_status(tps, &status))
		goto err_clear_ints;

	if (event[0] & TPS_REG_INT_POWER_STATUS_UPDATE)
		if (!tps->data->read_power_status(tps))
			goto err_clear_ints;

	if (event[0] & TPS_REG_INT_DATA_STATUS_UPDATE)
		if (!tps->data->read_data_status(tps))
			goto err_clear_ints;

	/*
	 * data/port roles could be updated independently after
	 * a plug event. Therefore, we need to check
	 * for pr/dr status change to set TypeC dr/pr accordingly.
	 */
	if (event[0] & TPS_REG_INT_PLUG_EVENT ||
	    tps6598x_has_role_changed(tps, status))
		tps6598x_handle_plug_event(tps, status);

	tps->status = status;

err_clear_ints:
	tps6598x_block_write(tps, TPS_REG_INT_CLEAR1, event, 11);

err_unlock:
	mutex_unlock(&tps->lock);

	if (event[0] | event[1])
		return IRQ_HANDLED;
	return IRQ_NONE;
}

static irqreturn_t tps6598x_interrupt(int irq, void *data)
{
	int intev_len = TPS_65981_2_6_INTEVENT_LEN;
	struct tps6598x *tps = data;
	u64 event1[2] = { };
	u64 event2[2] = { };
	u32 version;
	u32 status;
	int ret;

	mutex_lock(&tps->lock);

	ret = tps6598x_read32(tps, TPS_REG_VERSION, &version);
	if (ret)
		dev_warn(tps->dev, "%s: failed to read version (%d)\n",
			 __func__, ret);

	if (TPS_VERSION_HW_VERSION(version) == TPS_VERSION_HW_65987_8_DH ||
	    TPS_VERSION_HW_VERSION(version) == TPS_VERSION_HW_65987_8_DK)
		intev_len = TPS_65987_8_INTEVENT_LEN;

	ret = tps6598x_block_read(tps, TPS_REG_INT_EVENT1, event1, intev_len);

	ret = tps6598x_block_read(tps, TPS_REG_INT_EVENT1, event1, intev_len);
	if (ret) {
		dev_err(tps->dev, "%s: failed to read event1\n", __func__);
		goto err_unlock;
	}
	ret = tps6598x_block_read(tps, TPS_REG_INT_EVENT2, event2, intev_len);
	if (ret) {
		dev_err(tps->dev, "%s: failed to read event2\n", __func__);
		goto err_unlock;
	}
	trace_tps6598x_irq(event1[0], event2[0]);

	if (!(event1[0] | event1[1] | event2[0] | event2[1]))
		goto err_unlock;

	tps6598x_block_write(tps, TPS_REG_INT_CLEAR1, event1, intev_len);
	tps6598x_block_write(tps, TPS_REG_INT_CLEAR2, event2, intev_len);

	if (!tps6598x_read_status(tps, &status))
		goto err_unlock;

	tps->status = status;

	if ((event1[0] | event2[0]) & TPS_REG_INT_POWER_STATUS_UPDATE)
		if (!tps->data->read_power_status(tps))
			goto err_unlock;

	if ((event1[0] | event2[0]) & TPS_REG_INT_DATA_STATUS_UPDATE)
		if (!tps->data->read_data_status(tps))
			goto err_unlock;

	/*
	 * Refresh power status before connect - needed for TPS66993 which
	 * synthesizes pwr_status from STATUS and never gets POWER_STATUS_UPDATE.
	 */
	if ((event1[0] | event2[0]) & TPS_REG_INT_PLUG_EVENT) {
		if (!tps->data->read_power_status(tps))
			goto err_unlock;
		tps6598x_handle_plug_event(tps, status);
	}

err_unlock:
	mutex_unlock(&tps->lock);

	if (event1[0] | event1[1] | event2[0] | event2[1])
		return IRQ_HANDLED;

	return IRQ_NONE;
}

/* Time interval for Polling */
#define POLL_INTERVAL	500 /* msecs */
static void tps6598x_poll_work(struct work_struct *work)
{
	struct tps6598x *tps = container_of(to_delayed_work(work),
					    struct tps6598x, wq_poll);

	tps->data->irq_handler(0, tps);
	queue_delayed_work(system_power_efficient_wq,
			   &tps->wq_poll, msecs_to_jiffies(POLL_INTERVAL));
}

int tps6598x_check_mode(struct tps6598x *tps)
{
	char mode[5] = { };
	int ret;

	ret = tps6598x_read32(tps, TPS_REG_MODE, (void *)mode);
	if (ret)
		return ret;

	ret = match_string(tps6598x_modes, ARRAY_SIZE(tps6598x_modes), mode);

	switch (ret) {
	case TPS_MODE_APP:
	case TPS_MODE_APP1:
	case TPS_MODE_PTCH:
		return ret;
	case TPS_MODE_BOOT:
		dev_warn(tps->dev, "dead-battery condition\n");
		return ret;
	case TPS_MODE_DBMA:
		/*
		 * Apple firmware only: the application firmware runs in its
		 * debug mode (entered with LOCK + "DBMa"), in which it still
		 * handles the port and additionally accepts VDMs/DVEn. A boot
		 * loader arming Apple Debug USB on this port leaves it here.
		 */
		return ret;
	case TPS_MODE_BIST:
	case TPS_MODE_DISC:
	default:
		dev_err(tps->dev, "controller in unsupported mode \"%s\"\n",
			mode);
		break;
	}

	return -ENODEV;
}

const struct regmap_config tps6598x_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x7F,
};
EXPORT_SYMBOL_GPL(tps6598x_regmap_config);

static int tps6598x_psy_get_online(struct tps6598x *tps,
				   union power_supply_propval *val)
{
	u16 pwr_status = READ_ONCE(tps->pwr_status);

	if (TPS_POWER_STATUS_CONNECTION(pwr_status) &&
	    TPS_POWER_STATUS_SOURCESINK(pwr_status)) {
		val->intval = 1;
	} else {
		val->intval = 0;
	}
	return 0;
}

static int tps6598x_psy_get_prop(struct power_supply *psy,
				 enum power_supply_property psp,
				 union power_supply_propval *val)
{
	struct tps6598x *tps = power_supply_get_drvdata(psy);
	int ret = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_USB_TYPE:
		if (TPS_POWER_STATUS_PWROPMODE(READ_ONCE(tps->pwr_status)) == TYPEC_PWR_MODE_PD)
			val->intval = POWER_SUPPLY_USB_TYPE_PD;
		else
			val->intval = POWER_SUPPLY_USB_TYPE_C;
		break;
	case POWER_SUPPLY_PROP_ONLINE:
		ret = tps6598x_psy_get_online(tps, val);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = READ_ONCE(tps->contract_voltage_uv);
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = READ_ONCE(tps->contract_current_now_ua);
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = READ_ONCE(tps->contract_current_max_ua);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

VISIBLE_IF_KUNIT int devm_tps6598_psy_register(struct tps6598x *tps)
{
	struct power_supply_config psy_cfg = {};
	const char *port_dev_name = dev_name(tps->dev);
	char *psy_name;

	psy_cfg.drv_data = tps;
	psy_cfg.fwnode = dev_fwnode(tps->dev);

	psy_name = devm_kasprintf(tps->dev, GFP_KERNEL, "%s%s", tps6598x_psy_name_prefix,
				  port_dev_name);
	if (!psy_name)
		return -ENOMEM;

	tps->psy_desc.name = psy_name;
	tps->psy_desc.type = POWER_SUPPLY_TYPE_USB;
	tps->psy_desc.usb_types = BIT(POWER_SUPPLY_USB_TYPE_C) |
				  BIT(POWER_SUPPLY_USB_TYPE_PD);
	if (tps->data && tps->data->apple_pd_contract) {
		tps->psy_desc.properties = cd321x_psy_props;
		tps->psy_desc.num_properties = ARRAY_SIZE(cd321x_psy_props);
	} else {
		tps->psy_desc.properties = tps6598x_psy_props;
		tps->psy_desc.num_properties = ARRAY_SIZE(tps6598x_psy_props);
	}
	tps->psy_desc.get_property = tps6598x_psy_get_prop;

	tps->usb_type = POWER_SUPPLY_USB_TYPE_C;

	tps->psy = devm_power_supply_register(tps->dev, &tps->psy_desc,
					       &psy_cfg);
	return PTR_ERR_OR_ZERO(tps->psy);
}
EXPORT_SYMBOL_IF_KUNIT(devm_tps6598_psy_register);

int
tps6598x_register_port(struct tps6598x *tps, struct fwnode_handle *fwnode)
{
	int ret;
	u32 conf;
	struct typec_capability typec_cap = { };

	ret = tps6598x_read32(tps, TPS_REG_SYSTEM_CONF, &conf);
	if (ret)
		return ret;

	typec_cap.revision = USB_TYPEC_REV_1_2;
	typec_cap.pd_revision = 0x200;
	typec_cap.prefer_role = TYPEC_NO_PREFERRED_ROLE;
	typec_cap.driver_data = tps;
	typec_cap.ops = &tps6598x_ops;
	typec_cap.fwnode = fwnode;
	typec_cap.contaminant_detection = !!tps->contaminant_ops;
	typec_cap.no_mode_control = tps->data->no_mode_control;

	switch (TPS_SYSCONF_PORTINFO(conf)) {
	case TPS_PORTINFO_SINK_ACCESSORY:
	case TPS_PORTINFO_SINK:
		typec_cap.type = TYPEC_PORT_SNK;
		typec_cap.data = TYPEC_PORT_UFP;
		break;
	case TPS_PORTINFO_DRP_UFP_DRD:
	case TPS_PORTINFO_DRP_DFP_DRD:
		typec_cap.type = TYPEC_PORT_DRP;
		typec_cap.data = TYPEC_PORT_DRD;
		break;
	case TPS_PORTINFO_DRP_UFP:
		typec_cap.type = TYPEC_PORT_DRP;
		typec_cap.data = TYPEC_PORT_UFP;
		break;
	case TPS_PORTINFO_DRP_DFP:
		typec_cap.type = TYPEC_PORT_DRP;
		typec_cap.data = TYPEC_PORT_DFP;
		break;
	case TPS_PORTINFO_SOURCE:
		typec_cap.type = TYPEC_PORT_SRC;
		typec_cap.data = TYPEC_PORT_DFP;
		break;
	default:
		return -ENODEV;
	}

	tps->port = typec_register_port(tps->dev, &typec_cap);
	if (IS_ERR(tps->port))
		return PTR_ERR(tps->port);

	return 0;
}

static void
tps6598x_unregister_port(struct tps6598x *tps)
{
	typec_unregister_port(tps->port);
}

static int tps_request_firmware(struct tps6598x *tps, const struct firmware **fw,
				const char **firmware_name)
{
	int ret;

	ret = device_property_read_string(tps->dev, "firmware-name",
					  firmware_name);
	if (ret)
		return ret;

	ret = request_firmware(fw, *firmware_name, tps->dev);
	if (ret) {
		dev_err(tps->dev, "failed to retrieve \"%s\"\n", *firmware_name);
		return ret;
	}

	if ((*fw)->size == 0) {
		release_firmware(*fw);
		ret = -EINVAL;
	}

	return ret;
}

static int
tps25750_write_firmware(struct tps6598x *tps,
			u8 bpms_addr, const u8 *data, size_t len)
{
	struct i2c_client *client = to_i2c_client(tps->dev);
	int ret;
	u8 slave_addr;
	int timeout;

	slave_addr = client->addr;
	timeout = client->adapter->timeout;

	/*
	 * binary configuration size is around ~16Kbytes
	 * which might take some time to finish writing it
	 */
	client->adapter->timeout = msecs_to_jiffies(5000);
	client->addr = bpms_addr;

	ret = regmap_raw_write(tps->regmap, data[0], &data[1], len - 1);

	client->addr = slave_addr;
	client->adapter->timeout = timeout;

	return ret;
}

static int
tps25750_exec_pbms(struct tps6598x *tps, u8 *in_data, size_t in_len)
{
	int ret;
	u8 rc;

	ret = tps6598x_exec_cmd_tmo(tps, "PBMs", in_len, in_data,
				    sizeof(rc), &rc, 4000, 0);
	if (ret)
		return ret;

	switch (rc) {
	case TPS_TASK_BPMS_INVALID_BUNDLE_SIZE:
		dev_err(tps->dev, "%s: invalid fw size\n", __func__);
		return -EINVAL;
	case TPS_TASK_BPMS_INVALID_SLAVE_ADDR:
		dev_err(tps->dev, "%s: invalid slave address\n", __func__);
		return -EINVAL;
	case TPS_TASK_BPMS_INVALID_TIMEOUT:
		dev_err(tps->dev, "%s: timed out\n", __func__);
		return -ETIMEDOUT;
	default:
		break;
	}

	return 0;
}

static int tps25750_abort_patch_process(struct tps6598x *tps)
{
	int ret;

	ret = tps6598x_exec_cmd(tps, "PBMe", 0, NULL, 0, NULL);
	if (ret)
		return ret;

	ret = tps6598x_check_mode(tps);
	if (ret != TPS_MODE_PTCH)
		dev_err(tps->dev, "failed to switch to \"PTCH\" mode\n");

	return ret;
}

static int tps25750_start_patch_burst_mode(struct tps6598x *tps)
{
	int ret;
	const struct firmware *fw;
	const char *firmware_name;
	struct {
		u32 fw_size;
		u8 addr;
		u8 timeout;
	} __packed bpms_data;
	u32 addr;
	struct device_node *np = tps->dev->of_node;

	ret = tps_request_firmware(tps, &fw, &firmware_name);
	if (ret)
		return ret;

	ret = of_property_match_string(np, "reg-names", "patch-address");
	if (ret < 0) {
		dev_err(tps->dev, "failed to get patch-address %d\n", ret);
		goto release_fw;
	}

	ret = of_property_read_u32_index(np, "reg", ret, &addr);
	if (ret)
		goto release_fw;

	if (addr == 0 || (addr >= 0x20 && addr <= 0x23)) {
		dev_err(tps->dev, "wrong patch address %u\n", addr);
		ret = -EINVAL;
		goto release_fw;
	}

	bpms_data.addr = (u8)addr;
	bpms_data.fw_size = fw->size;
	bpms_data.timeout = TPS_BUNDLE_TIMEOUT;

	ret = tps25750_exec_pbms(tps, (u8 *)&bpms_data, sizeof(bpms_data));
	if (ret)
		goto release_fw;

	ret = tps25750_write_firmware(tps, bpms_data.addr, fw->data, fw->size);
	if (ret) {
		dev_err(tps->dev, "Failed to write patch %s of %zu bytes\n",
			firmware_name, fw->size);
		goto release_fw;
	}

	/*
	 * A delay of 500us is required after the firmware is written
	 * based on pg.62 in tps6598x Host Interface Technical
	 * Reference Manual
	 * https://www.ti.com/lit/ug/slvuc05a/slvuc05a.pdf
	 */
	udelay(500);

release_fw:
	release_firmware(fw);

	return ret;
}

static int tps25750_complete_patch_process(struct tps6598x *tps)
{
	int ret;
	u8 out_data[40];
	u8 dummy[2] = { };

	/*
	 * Without writing something to DATA_IN, this command would
	 * return an error
	 */
	ret = tps6598x_exec_cmd_tmo(tps, "PBMc", sizeof(dummy), dummy,
				    sizeof(out_data), out_data, 2000, 20);
	if (ret)
		return ret;

	if (out_data[TPS_PBMC_RC]) {
		dev_err(tps->dev,
			"%s: pbmc failed: %u\n", __func__,
			out_data[TPS_PBMC_RC]);
		return -EIO;
	}

	if (out_data[TPS_PBMC_DPCS]) {
		dev_err(tps->dev,
			"%s: failed device patch complete status: %u\n",
			__func__, out_data[TPS_PBMC_DPCS]);
		return -EIO;
	}

	return 0;
}

static int tps25750_apply_patch(struct tps6598x *tps)
{
	int ret;
	unsigned long timeout;
	u64 status = 0;

	ret = tps6598x_block_read(tps, TPS_REG_BOOT_STATUS, &status, 5);
	if (ret)
		return ret;
	/*
	 * Nothing to be done if the configuration
	 * is being loaded from EERPOM
	 */
	if (status & TPS_BOOT_STATUS_I2C_EEPROM_PRESENT)
		goto wait_for_app;

	ret = tps25750_start_patch_burst_mode(tps);
	if (ret) {
		tps25750_abort_patch_process(tps);
		return ret;
	}

	ret = tps25750_complete_patch_process(tps);
	if (ret)
		return ret;

wait_for_app:
	timeout = jiffies + msecs_to_jiffies(1000);

	do {
		ret = tps6598x_check_mode(tps);
		if (ret < 0)
			return ret;

		if (time_is_before_jiffies(timeout))
			return -ETIMEDOUT;

	} while (ret != TPS_MODE_APP);

	/*
	 * The dead battery flag may be triggered when the controller
	 * port is connected to a device that can source power and
	 * attempts to power up both the controller and the board it is on.
	 * To restore controller functionality, it is necessary to clear
	 * this flag
	 */
	if (status & TPS_BOOT_STATUS_DEAD_BATTERY_FLAG) {
		ret = tps6598x_exec_cmd(tps, "DBfg", 0, NULL, 0, NULL);
		if (ret) {
			dev_err(tps->dev, "failed to clear dead battery %d\n", ret);
			return ret;
		}
	}

	dev_info(tps->dev, "controller switched to \"APP\" mode\n");

	return 0;
};

static int tps6598x_apply_patch(struct tps6598x *tps)
{
	u8 in = TPS_PTCS_CONTENT_DEV | TPS_PTCS_CONTENT_APP;
	u8 out[TPS_MAX_LEN] = {0};
	size_t in_len = sizeof(in);
	size_t copied_bytes = 0;
	size_t bytes_left;
	const struct firmware *fw;
	const char *firmware_name;
	int ret;

	ret = tps_request_firmware(tps, &fw, &firmware_name);
	if (ret)
		return ret;

	ret = tps6598x_exec_cmd(tps, "PTCs", in_len, &in,
				TPS_PTCS_OUT_BYTES, out);
	if (ret || out[TPS_PTCS_STATUS] == TPS_PTCS_STATUS_FAIL) {
		if (!ret)
			ret = -EBUSY;
		dev_err(tps->dev, "Update start failed (%d)\n", ret);
		goto release_fw;
	}

	bytes_left = fw->size;
	while (bytes_left) {
		in_len = min(bytes_left, TPS_MAX_LEN);
		ret = tps6598x_exec_cmd(tps, "PTCd", in_len,
					fw->data + copied_bytes,
					TPS_PTCD_OUT_BYTES, out);
		if (ret || out[TPS_PTCD_TRANSFER_STATUS] ||
		    out[TPS_PTCD_LOADING_STATE] == TPS_PTCD_LOAD_ERR) {
			if (!ret)
				ret = -EBUSY;
			dev_err(tps->dev, "Patch download failed (%d)\n", ret);
			goto release_fw;
		}
		copied_bytes += in_len;
		bytes_left -= in_len;
	}

	ret = tps6598x_exec_cmd(tps, "PTCc", 0, NULL, TPS_PTCC_OUT_BYTES, out);
	if (ret || out[TPS_PTCC_DEV] || out[TPS_PTCC_APP]) {
		if (!ret)
			ret = -EBUSY;
		dev_err(tps->dev, "Update completion failed (%d)\n", ret);
		goto release_fw;
	}
	msleep(TPS_SETUP_MS);
	dev_info(tps->dev, "Firmware update succeeded\n");

release_fw:
	if (ret) {
		dev_err(tps->dev, "Failed to write patch %s of %zu bytes\n",
			firmware_name, fw->size);
	}
	release_firmware(fw);

	return ret;
}

static int tps25750_init(struct tps6598x *tps)
{
	int ret;

	ret = tps->data->apply_patch(tps);
	if (ret)
		return ret;

	ret = tps6598x_write8(tps, TPS_REG_SLEEP_CONF,
			      TPS_SLEEP_CONF_SLEEP_MODE_ALLOWED);
	if (ret)
		dev_warn(tps->dev,
			 "%s: failed to enable sleep mode: %d\n",
			 __func__, ret);

	return 0;
}

static int tps6598x_init(struct tps6598x *tps)
{
	return tps->data->apply_patch(tps);
}

static int tps25750_reset(struct tps6598x *tps)
{
	return tps6598x_exec_cmd_tmo(tps, "GAID", 0, NULL, 0, NULL, 2000, 0);
}

static int tps6598x_reset(struct tps6598x *tps)
{
	return 0;
}

static int
tps25750_register_port(struct tps6598x *tps, struct fwnode_handle *fwnode)
{
	struct typec_capability typec_cap = { };
	const char *data_role;
	u8 pd_status;
	int ret;

	ret = tps6598x_read8(tps, TPS_REG_PD_STATUS, &pd_status);
	if (ret)
		return ret;

	ret = fwnode_property_read_string(fwnode, "data-role", &data_role);
	if (ret) {
		dev_err(tps->dev, "data-role not found: %d\n", ret);
		return ret;
	}

	ret = typec_find_port_data_role(data_role);
	if (ret < 0) {
		dev_err(tps->dev, "unknown data-role: %s\n", data_role);
		return ret;
	}

	typec_cap.data = ret;
	typec_cap.revision = USB_TYPEC_REV_1_3;
	typec_cap.pd_revision = 0x300;
	typec_cap.orientation_aware = true;
	typec_cap.driver_data = tps;
	typec_cap.ops = &tps6598x_ops;
	typec_cap.fwnode = fwnode;
	typec_cap.prefer_role = TYPEC_NO_PREFERRED_ROLE;

	switch (TPS_PD_STATUS_PORT_TYPE(pd_status)) {
	case TPS_PD_STATUS_PORT_TYPE_SINK_SOURCE:
	case TPS_PD_STATUS_PORT_TYPE_SOURCE_SINK:
		typec_cap.type = TYPEC_PORT_DRP;
		break;
	case TPS_PD_STATUS_PORT_TYPE_SINK:
		typec_cap.type = TYPEC_PORT_SNK;
		break;
	case TPS_PD_STATUS_PORT_TYPE_SOURCE:
		typec_cap.type = TYPEC_PORT_SRC;
		break;
	default:
		return -ENODEV;
	}

	tps->port = typec_register_port(tps->dev, &typec_cap);
	if (IS_ERR(tps->port))
		return PTR_ERR(tps->port);

	return 0;
}

/*
 * The power and data status of a plug present at probe. A transient bus error
 * (on SPMI, a frame that fails its parity check) is retried a few times.
 */
#define TIPD_PROBE_READ_TRIES		3
#define TIPD_PROBE_READ_RETRY_MS	20

static int tipd_read_plug_state(struct tps6598x *tps)
{
	unsigned int tries = TIPD_PROBE_READ_TRIES;

	while (!tps->data->read_power_status(tps) ||
	       !tps->data->read_data_status(tps)) {
		if (!--tries)
			return -EIO;
		msleep(TIPD_PROBE_READ_RETRY_MS);
	}
	return 0;
}

/*
 * Check that all connector suppliers are available before touching the
 * controller or registering anything, returning 0 when ready or the first
 * negative lookup error (-EPROBE_DEFER or a hard error). With asynchronous
 * probing both controllers of a Mac can wait here at the same time for the
 * DCP Type-C routes, and a deferral that had already registered the power
 * supply and the port sent a burst of uevents each time and kept the async
 * domain busy.
 */
int tipd_suppliers_ready(struct device *dev)
{
	struct fwnode_handle *fwnode;
	struct usb_role_switch *role_sw;
	struct typec_switch *sw;
	struct typec_mux *mux;
	struct typec_retimer *retimer;
	int ret = 0;

	fwnode = device_get_named_child_node(dev, "connector");
	if (!fwnode)
		return 0;

	role_sw = fwnode_usb_role_switch_get(fwnode);
	if (IS_ERR(role_sw)) {
		ret = PTR_ERR(role_sw);
		goto out;
	}
	usb_role_switch_put(role_sw);

	sw = fwnode_typec_switch_get(fwnode);
	if (IS_ERR(sw)) {
		ret = PTR_ERR(sw);
		goto out;
	}
	typec_switch_put(sw);

	mux = fwnode_typec_mux_get(fwnode);
	if (IS_ERR(mux)) {
		ret = PTR_ERR(mux);
		goto out;
	}
	typec_mux_put(mux);

	retimer = fwnode_typec_retimer_get(fwnode);
	if (IS_ERR(retimer)) {
		ret = PTR_ERR(retimer);
		goto out;
	}
	typec_retimer_put(retimer);
out:
	fwnode_handle_put(fwnode);
	return ret;
}
EXPORT_SYMBOL_GPL(tipd_suppliers_ready);

int tipd_init(struct tps6598x *tps)
{
	struct fwnode_handle *fwnode;
	bool patch_loaded = false;
	u32 status;
	u32 vid = 0;
	int ret, cleanup_ret;
	bool reset_allowed = true;

	/* Do not retain a PHY-only mux handle before the route changeset runs. */
	if (tipd_apple_display_gate_pending(tps))
		return -EPROBE_DEFER;

	dev_dbg(tps->dev, "Type-C probe start\n");

	ret = tipd_suppliers_ready(tps->dev);
	if (ret)
		return ret;

	tps->no_hpd_synthesis = device_property_read_bool(tps->dev, "apple,no-hpd-synthesis");
	tps->reset = devm_gpiod_get_optional(tps->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(tps->reset))
		return dev_err_probe(tps->dev, PTR_ERR(tps->reset),
				     "failed to get reset GPIO\n");
	if (tps->reset)
		msleep(TPS_SETUP_MS);

	if (!device_is_compatible(tps->dev, "ti,tps25750")) {
		ret = tps6598x_read32(tps, TPS_REG_VID, &vid);
		if (ret < 0 || !vid) {
			dev_err(tps->dev, "failed to read vendor ID: %d, vid: %#x\n",
				ret, vid);
			return -ENODEV;
		}
	}

	/* An SN201202x in its boot power state leaves it at the end: tipd_apple_boot_power_on(). */
	if (tps->data->switch_power_state && !tipd_apple_boot_power_kept(tps)) {
		ret = tps->data->switch_power_state(tps, TPS_SYSTEM_POWER_STATE_S0);
		if (ret)
			return ret;
	}

	/* Make sure the controller has application firmware running */
	ret = tps6598x_check_mode(tps);
	if (ret < 0)
		return ret;

	if (ret == TPS_MODE_PTCH) {
		patch_loaded = true;
		ret = tps->data->init(tps);
		if (ret)
			return ret;
	}

	/*
	 * A controller found in "DBMa" is used as it is. Nothing below issues a
	 * mode-changing 4CC command (the S0 power state switch, above or at the end
	 * of the probe for an SN201202x in its boot power state, only does if the
	 * controller is not in S0 already, and HChk is skipped), so probing neither
	 * leaves the debug mode nor disturbs a Debug USB or serial route set up before
	 * Linux. The LDCM safety command below does not change controller mode.
	 * Remember it, so that the debugfs interface never tears that mode down.
	 */
	tps->dbma_at_probe = ret == TPS_MODE_DBMA;
	if (tps->dbma_at_probe)
		dev_info(tps->dev, "controller in debug mode \"DBMa\", leaving it there\n");

	ret = tps6598x_write64(tps, TPS_REG_INT_MASK1, tipd_apple_irq_mask(tps));
	if (ret)
		goto err_reset_controller;

	if (!tps6598x_read_status(tps, &status)) {
		ret = -ENODEV;
		goto err_clear_mask;
	}

	tps->status = status;

	/*
	 * This fwnode has a "compatible" property, but is never populated as a
	 * struct device. Instead we simply parse it to read the properties.
	 * This breaks fw_devlink=on. To maintain backward compatibility
	 * with existing DT files, we work around this by deleting any
	 * fwnode_links to/from this fwnode.
	 */
	fwnode = device_get_named_child_node(tps->dev, "connector");
	if (fwnode)
		fw_devlink_purge_absent_suppliers(fwnode);

	tps->role_sw = fwnode_usb_role_switch_get(fwnode);
	if (IS_ERR(tps->role_sw)) {
		ret = PTR_ERR(tps->role_sw);
		goto err_fwnode_put;
	}

	ret = devm_tps6598_psy_register(tps);
	if (ret)
		goto err_role_put;

	tps->mux = fwnode_typec_mux_get(fwnode);
	if (IS_ERR(tps->mux)) {
		ret = PTR_ERR(tps->mux);
		/* No provider reference means rollback cannot prove SAFE. */
		reset_allowed = false;
		goto err_role_put;
	}

	ret = tps->data->register_port(tps, fwnode);
	if (ret) {
		/* No live port remains to prove SAFE on failed registration. */
		reset_allowed = false;
		goto err_mux_put;
	}

	if (tps->contaminant_ops) {
		ret = tps->contaminant_ops->update(tps);
		if (ret) {
			if (ret != -EINPROGRESS)
				dev_warn(tps->dev,
					 "connector contaminant state unavailable: %d\n", ret);
			ret = 0;
		}
	}

	/* Before the inherited connection's renegotiation, which runs in S0. */
	ret = tipd_apple_boot_power_on(tps, &status);
	if (ret)
		goto err_disconnect;

	ret = tipd_apple_reset_inherited_connection(tps, &status);
	if (ret)
		goto err_disconnect;

	if (status & TPS_STATUS_PLUG_PRESENT) {
		ret = tipd_read_plug_state(tps);
		if (ret && tps->data->ready) {
			/*
			 * ->ready() reads the whole cable state again and applies
			 * it, with its own retries, so this read only delays the
			 * partner. Failing the probe for it left the port without
			 * a driver until the next boot: on a J716s, one SPMI parity
			 * error with a hub plugged in at boot.
			 */
			dev_warn(tps->dev,
				 "port state unreadable at probe: %d, reading it again once ready\n",
				 ret);
			/*
			 * Not applied: if that revalidation gives up too, a
			 * later read still finds the plug new.
			 */
			tps->status &= ~TPS_STATUS_PLUG_PRESENT;
			/* Not a probe error: the polled path below keeps ret */
			ret = 0;
		} else if (ret) {
			ret = -EINVAL;
			goto err_disconnect;
		} else {
			ret = tps->data->connect(tps, status);
			if (ret) {
				dev_err(tps->dev, "failed to register partner\n");
				goto err_disconnect;
			}
		}
	}

	tps->wakeup = device_property_read_bool(tps->dev, "wakeup-source");
	if (tps->irq) {
		/*
		 * A variant that filters its events in system sleep keeps the
		 * interrupt live and decides itself whether to wake the system.
		 */
		ret = devm_request_threaded_irq(tps->dev, tps->irq, NULL,
						tps->data->irq_handler,
						IRQF_SHARED | IRQF_ONESHOT |
						(tps->wakeup && tps->sleep_event ?
						 IRQF_NO_SUSPEND : 0),
						dev_name(tps->dev), tps);
	} else {
		dev_dbg(tps->dev, "no IRQ specified, using polling mode\n");
		INIT_DELAYED_WORK(&tps->wq_poll, tps6598x_poll_work);
		queue_delayed_work(system_power_efficient_wq, &tps->wq_poll,
				   msecs_to_jiffies(POLL_INTERVAL));
	}

	if (ret)
		goto err_disconnect;

	fwnode_handle_put(fwnode);

	if (tps->wakeup && tps->irq)
		devm_device_init_wakeup(tps->dev);

	tipd_apple_port_add(tps);
	tipd_debugfs_register(tps);
	if (tps->data->ready)
		tps->data->ready(tps);

	return 0;

err_disconnect:
	cleanup_ret = tps6598x_disconnect(tps, 0);
	if (cleanup_ret) {
		dev_err(tps->dev, "probe hardware rollback failed: %d\n", cleanup_ret);
		reset_allowed = false;
	}
	tps->data->unregister_port(tps);
err_mux_put:
	typec_mux_put(tps->mux);
err_role_put:
	usb_role_switch_put(tps->role_sw);
err_fwnode_put:
	fwnode_handle_put(fwnode);
err_clear_mask:
	tps6598x_write64(tps, TPS_REG_INT_MASK1, 0);
err_reset_controller:
	/* Reset PD controller to remove any applied patch */
	if (patch_loaded && reset_allowed)
		tps->data->reset(tps);

	return ret;
}
EXPORT_SYMBOL_GPL(tipd_init);

void tipd_remove(struct tps6598x *tps)
{
	int ret = 0;

	tipd_apple_port_del(tps);
	tipd_debugfs_unregister(tps);

	if (!tps->irq)
		cancel_delayed_work_sync(&tps->wq_poll);
	else
		devm_free_irq(tps->dev, tps->irq, tps);
	if (tps->contaminant_ops)
		tps->contaminant_ops->stop(tps);

	if (tps->data->remove)
		ret = tps->data->remove(tps);

	if (!ret)
		ret = tps6598x_disconnect(tps, 0);
	else
		tps6598x_drop_partner(tps, 0);
	if (ret)
		dev_err(tps->dev, "hardware teardown failed on remove: %d\n", ret);
	tps->data->unregister_port(tps);
	typec_mux_put(tps->mux);
	usb_role_switch_put(tps->role_sw);

	/* Reset PD controller to remove any applied patch */
	if (!ret)
		tps->data->reset(tps);

	if (!ret && tps->reset)
		gpiod_set_value_cansleep(tps->reset, 1);
}
EXPORT_SYMBOL_GPL(tipd_remove);

/*
 * Leave the controller idle for the next boot. A command the controller is still running when
 * the system restarts is still running when the next kernel probes it: on a J714s an LDCM ran
 * for more than three seconds after a soft reboot, the bus reported frames that failed their
 * parity check meanwhile, and the probe failed. Stop the interrupt and the workers, the only
 * senders of commands once user space is gone, and wait under the device lock, so that no
 * command of this driver is in flight, for the controller to end the one it runs. The port, its
 * mux and its USB role are left as they are.
 */
void tipd_shutdown(struct tps6598x *tps)
{
	u32 busy;
	int ret;

	/* While the interrupt and the workers still run: this sends commands. */
	tipd_apple_shutdown(tps);
	if (tps->irq)
		disable_irq(tps->irq);
	else
		disable_delayed_work_sync(&tps->wq_poll);
	if (tps->contaminant_ops)
		tps->contaminant_ops->stop(tps);
	if (tps->data->shutdown)
		tps->data->shutdown(tps);

	scoped_guard(mutex, &tps->lock)
		ret = tipd_cmd_wait_idle(tps, TPS_CMD_MAX_MS, &busy);
	if (ret == -ETIMEDOUT)
		dev_warn(tps->dev, "command %.4s still running at shutdown\n", (char *)&busy);
	else if (ret)
		dev_warn(tps->dev, "command register unreadable at shutdown: %d\n", ret);
}
EXPORT_SYMBOL_GPL(tipd_shutdown);

int tipd_suspend(struct tps6598x *tps)
{
	if (tps->wakeup) {
		if (tps->irq && !tps->sleep_event && device_may_wakeup(tps->dev)) {
			disable_irq(tps->irq);
			if (!enable_irq_wake(tps->irq))
				tps->irq_wake_armed = true;
			else
				enable_irq(tps->irq);
		}
	} else if (tps->reset) {
		gpiod_set_value_cansleep(tps->reset, 1);
	}

	if (!tps->irq)
		cancel_delayed_work_sync(&tps->wq_poll);

	return 0;
}
EXPORT_SYMBOL_GPL(tipd_suspend);

/**
 * tipd_resume_events - undo what tipd_suspend() did to the event interrupt and the poll
 * @tps: the controller
 *
 * Also after a resume that failed: the transport enables the interrupt once, so a wake arm
 * left in place keeps it disabled, and a poll not started again leaves a polled port without
 * events, until the next boot.
 */
void tipd_resume_events(struct tps6598x *tps)
{
	if (tps->irq_wake_armed) {
		disable_irq_wake(tps->irq);
		tps->irq_wake_armed = false;
		enable_irq(tps->irq);
	}

	if (!tps->irq)
		queue_delayed_work(system_power_efficient_wq, &tps->wq_poll,
				   msecs_to_jiffies(POLL_INTERVAL));
}
EXPORT_SYMBOL_GPL(tipd_resume_events);

int tipd_resume(struct tps6598x *tps)
{
	int ret;

	if (tps->data->resumed)
		tps->data->resumed(tps);

	ret = tps6598x_check_mode(tps);
	if (ret == TPS_MODE_PTCH)
		ret = tps->data->init(tps);
	else if (ret > 0)
		ret = 0;

	if (!ret && !tps->wakeup && tps->reset) {
		gpiod_set_value_cansleep(tps->reset, 0);
		msleep(TPS_SETUP_MS);
	}

	tipd_resume_events(tps);

	return ret;
}
EXPORT_SYMBOL_GPL(tipd_resume);

/* The poll of a controller without an interrupt, stopped for the sleep's entry (J714s) */
void tipd_poll_stop(struct tps6598x *tps)
{
	if (!tps->irq)
		cancel_delayed_work_sync(&tps->wq_poll);
}
EXPORT_SYMBOL_GPL(tipd_poll_stop);

/* ... and started again: a poll already queued, by tipd_resume() for one, stays as it is */
void tipd_poll_start(struct tps6598x *tps)
{
	if (!tps->irq)
		queue_delayed_work(system_power_efficient_wq, &tps->wq_poll,
				   msecs_to_jiffies(POLL_INTERVAL));
}
EXPORT_SYMBOL_GPL(tipd_poll_start);

/* Freezable cable work has drained before device PM calls prepare. */
int tipd_prepare(struct device *dev)
{
	struct tps6598x *tps = dev_get_drvdata(dev);
	int ret = 0;

	if (tps->data->prepare)
		ret = tps->data->prepare(tps);
	/* A device whose prepare fails gets no .complete: what was prepared is undone here. */
	if (ret && tps->data->complete)
		tps->data->complete(tps);

	return ret;
}
EXPORT_SYMBOL_GPL(tipd_prepare);

/* Completion also runs after an aborted suspend; work starts after thaw. */
void tipd_complete(struct device *dev)
{
	struct tps6598x *tps = dev_get_drvdata(dev);

	if (tps->data->complete)
		tps->data->complete(tps);
}
EXPORT_SYMBOL_GPL(tipd_complete);

static const struct tipd_data tipd_tps6598x_data = {
	.irq_handler = tps6598x_interrupt,
	.irq_mask1 = TPS_REG_INT_POWER_STATUS_UPDATE |
		     TPS_REG_INT_DATA_STATUS_UPDATE |
		     TPS_REG_INT_PLUG_EVENT,
	.tps_struct_size = sizeof(struct tps6598x),
	.register_port = tps6598x_register_port,
	.unregister_port = tps6598x_unregister_port,
	.trace_data_status = trace_tps6598x_data_status,
	.trace_power_status = trace_tps6598x_power_status,
	.trace_status = trace_tps6598x_status,
	.apply_patch = tps6598x_apply_patch,
	.init = tps6598x_init,
	.read_data_status = tps6598x_read_data_status,
	.read_power_status = tps6598x_read_power_status,
	.reset = tps6598x_reset,
	.connect = tps6598x_connect,
};

static const struct tipd_data tipd_tps66993_data = {
	.irq_handler = tps6598x_interrupt,
	.irq_mask1 = TPS_REG_INT_DATA_STATUS_UPDATE |
		     TPS_REG_INT_PLUG_EVENT,
	.tps_struct_size = sizeof(struct tps6598x),
	.register_port = tps6598x_register_port,
	.unregister_port = tps6598x_unregister_port,
	.trace_data_status = trace_tps6598x_data_status,
	.trace_power_status = trace_tps6598x_power_status,
	.trace_status = trace_tps6598x_status,
	.apply_patch = tps6598x_apply_patch,
	.init = tps6598x_init,
	.read_data_status = tps6598x_read_data_status,
	.read_power_status = tps66993_read_power_status,
	.reset = tps6598x_reset,
	.connect = tps6598x_connect,
};

static const struct tipd_data tipd_tps25750_data = {
	.irq_handler = tps25750_interrupt,
	.irq_mask1 = TPS_REG_INT_POWER_STATUS_UPDATE |
		     TPS_REG_INT_DATA_STATUS_UPDATE |
		     TPS_REG_INT_PLUG_EVENT,
	.tps_struct_size = sizeof(struct tps6598x),
	.register_port = tps25750_register_port,
	.unregister_port = tps6598x_unregister_port,
	.trace_data_status = trace_tps6598x_data_status,
	.trace_power_status = trace_tps25750_power_status,
	.trace_status = trace_tps25750_status,
	.apply_patch = tps25750_apply_patch,
	.init = tps25750_init,
	.read_data_status = tps6598x_read_data_status,
	.read_power_status = tps6598x_read_power_status,
	.reset = tps25750_reset,
	.connect = tps6598x_connect,
};

const struct tipd_data *tipd_hw_variants[] = {
	[TIPD_VARIANT_CD321X] = &tipd_apple_cd321x_data,
	[TIPD_VARIANT_TPS6598X] = &tipd_tps6598x_data,
	[TIPD_VARIANT_TPS25750] = &tipd_tps25750_data,
	[TIPD_VARIANT_SN201202X] = &tipd_apple_sn201202x_data,
	[TIPD_VARIANT_TPS66993] = &tipd_tps66993_data,
};
EXPORT_SYMBOL_GPL(tipd_hw_variants);

static void __exit tipd_core_exit(void)
{
	tipd_debugfs_exit();
}
module_exit(tipd_core_exit);

MODULE_AUTHOR("Heikki Krogerus <heikki.krogerus@linux.intel.com>");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TI TPS6598x USB Power Delivery Controller Core Functions");
