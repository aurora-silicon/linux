// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt link controller support
 *
 * Copyright (C) 2019, Intel Corporation
 * Author: Mika Westerberg <mika.westerberg@linux.intel.com>
 */

#include <linux/delay.h>
#include <kunit/static_stub.h>

#include "tb.h"

static int tb_lc_sw_read(struct tb_switch *sw, void *buffer,
			 enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_lc_sw_read, sw, buffer, space,
				   offset, length);
	return tb_sw_read(sw, buffer, space, offset, length);
}

static int tb_lc_sw_write(struct tb_switch *sw, const void *buffer,
			  enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_lc_sw_write, sw, buffer, space,
				   offset, length);
	return tb_sw_write(sw, buffer, space, offset, length);
}

/**
 * tb_lc_read_uuid() - Read switch UUID from link controller common register
 * @sw: Switch whose UUID is read
 * @uuid: UUID is placed here
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_read_uuid(struct tb_switch *sw, u32 *uuid)
{
	if (!sw->cap_lc)
		return -EINVAL;
	return tb_lc_sw_read(sw, uuid, TB_CFG_SWITCH, sw->cap_lc + TB_LC_FUSE,
			     4);
}

static int read_lc_desc(struct tb_switch *sw, u32 *desc)
{
	if (!sw->cap_lc)
		return -EINVAL;
	return tb_lc_sw_read(sw, desc, TB_CFG_SWITCH, sw->cap_lc + TB_LC_DESC,
			     1);
}

static int find_port_lc_cap(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;
	unsigned int nlc, phys;
	int start, ret, size;
	u32 desc;

	if (!port->port)
		return -EINVAL;

	ret = read_lc_desc(sw, &desc);
	if (ret)
		return ret;

	/* Start of port LC registers */
	nlc = desc & TB_LC_DESC_NLC_MASK;
	start = (desc & TB_LC_DESC_SIZE_MASK) >> TB_LC_DESC_SIZE_SHIFT;
	size = (desc & TB_LC_DESC_PORT_SIZE_MASK) >> TB_LC_DESC_PORT_SIZE_SHIFT;
	phys = tb_phy_port_from_link(port->port);
	if (phys >= nlc)
		return -EINVAL;

	return sw->cap_lc + start + phys * size;
}

/**
 * tb_lc_reset_port() - Trigger downstream port reset through LC
 * @port: Port that is reset
 *
 * Triggers downstream port reset through link controller registers.
 * Only supports non-USB4 routers with link controller (that's
 * Thunderbolt 2 and Thunderbolt 3).
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_reset_port(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;
	int cap, ret;
	u32 mode;

	if (sw->generation < 2)
		return -EINVAL;

	cap = find_port_lc_cap(port);
	if (cap < 0)
		return cap;

	ret = tb_lc_sw_read(sw, &mode, TB_CFG_SWITCH, cap + TB_LC_PORT_MODE, 1);
	if (ret)
		return ret;

	mode |= TB_LC_PORT_MODE_DPR;

	ret = tb_lc_sw_write(sw, &mode, TB_CFG_SWITCH, cap + TB_LC_PORT_MODE, 1);
	if (ret)
		return ret;

	fsleep(10000);

	ret = tb_lc_sw_read(sw, &mode, TB_CFG_SWITCH, cap + TB_LC_PORT_MODE, 1);
	if (ret)
		return ret;

	mode &= ~TB_LC_PORT_MODE_DPR;

	return tb_lc_sw_write(sw, &mode, TB_CFG_SWITCH, cap + TB_LC_PORT_MODE,
			      1);
}

static int tb_lc_set_port_configured(struct tb_port *port, bool configured)
{
	bool upstream = tb_is_upstream_port(port);
	struct tb_switch *sw = port->sw;
	u32 ctrl, lane;
	int cap, ret;

	if (sw->generation < 2)
		return 0;

	cap = find_port_lc_cap(port);
	if (cap < 0)
		return cap;

	ret = tb_lc_sw_read(sw, &ctrl, TB_CFG_SWITCH, cap + TB_LC_SX_CTRL, 1);
	if (ret)
		return ret;

	/* Resolve correct lane */
	if (port->port % 2)
		lane = TB_LC_SX_CTRL_L1C;
	else
		lane = TB_LC_SX_CTRL_L2C;

	if (configured) {
		ctrl |= lane;
		if (upstream)
			ctrl |= TB_LC_SX_CTRL_UPSTREAM;
	} else {
		ctrl &= ~lane;
		if (upstream)
			ctrl &= ~TB_LC_SX_CTRL_UPSTREAM;
	}

	return tb_lc_sw_write(sw, &ctrl, TB_CFG_SWITCH, cap + TB_LC_SX_CTRL, 1);
}

/**
 * tb_lc_configure_port() - Let LC know about configured port
 * @port: Port that is set as configured
 *
 * Sets the port configured for power management purposes.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_configure_port(struct tb_port *port)
{
	return tb_lc_set_port_configured(port, true);
}

/**
 * tb_lc_unconfigure_port() - Let LC know about unconfigured port
 * @port: Port that is set as configured
 *
 * Sets the port unconfigured for power management purposes.
 *
 * Return: %0 on success, negative errno otherwise.
 */
void tb_lc_unconfigure_port(struct tb_port *port)
{
	tb_lc_set_port_configured(port, false);
}

static int tb_lc_set_xdomain_configured(struct tb_port *port, bool configure)
{
	struct tb_switch *sw = port->sw;
	u32 ctrl, lane;
	int cap, ret;

	if (sw->generation < 2)
		return 0;

	cap = find_port_lc_cap(port);
	if (cap < 0)
		return cap;

	ret = tb_lc_sw_read(sw, &ctrl, TB_CFG_SWITCH, cap + TB_LC_SX_CTRL, 1);
	if (ret)
		return ret;

	/* Resolve correct lane */
	if (port->port % 2)
		lane = TB_LC_SX_CTRL_L1D;
	else
		lane = TB_LC_SX_CTRL_L2D;

	if (configure)
		ctrl |= lane;
	else
		ctrl &= ~lane;

	return tb_lc_sw_write(sw, &ctrl, TB_CFG_SWITCH, cap + TB_LC_SX_CTRL, 1);
}

/**
 * tb_lc_configure_xdomain() - Inform LC that the link is XDomain
 * @port: Switch downstream port connected to another host
 *
 * Sets the lane configured for XDomain accordingly so that LC knows
 * about this.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_configure_xdomain(struct tb_port *port)
{
	return tb_lc_set_xdomain_configured(port, true);
}

/**
 * tb_lc_unconfigure_xdomain() - Unconfigure XDomain from port
 * @port: Switch downstream port that was connected to another host
 *
 * Unsets the lane XDomain configuration.
 */
void tb_lc_unconfigure_xdomain(struct tb_port *port)
{
	tb_lc_set_xdomain_configured(port, false);
}

/**
 * tb_lc_start_lane_initialization() - Start lane initialization
 * @port: Device router lane 0 adapter
 *
 * Starts lane initialization for @port after the router resumed from
 * sleep. Should be called for those downstream lane adapters that were
 * not connected (tb_lc_configure_port() was not called) before sleep.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_start_lane_initialization(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;
	int ret, cap;
	u32 ctrl;

	if (!tb_route(sw))
		return 0;

	if (sw->generation < 2)
		return 0;

	cap = find_port_lc_cap(port);
	if (cap < 0)
		return cap;

	ret = tb_lc_sw_read(sw, &ctrl, TB_CFG_SWITCH, cap + TB_LC_SX_CTRL, 1);
	if (ret)
		return ret;

	ctrl |= TB_LC_SX_CTRL_SLI;

	return tb_lc_sw_write(sw, &ctrl, TB_CFG_SWITCH, cap + TB_LC_SX_CTRL, 1);
}

/**
 * tb_lc_is_clx_supported() - Check whether CLx is supported by the lane adapter
 * @port: Lane adapter
 *
 * TB_LC_LINK_ATTR_CPS bit reflects if the link supports CLx including
 * active cables (if connected on the link).
 *
 * Return: %true if CLx is supported, %false otherwise.
 */
bool tb_lc_is_clx_supported(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;
	int cap, ret;
	u32 val;

	cap = find_port_lc_cap(port);
	if (cap < 0)
		return false;

	ret = tb_lc_sw_read(sw, &val, TB_CFG_SWITCH, cap + TB_LC_LINK_ATTR, 1);
	if (ret)
		return false;

	return !!(val & TB_LC_LINK_ATTR_CPS);
}

/**
 * tb_lc_is_usb_plugged() - Is there USB device connected to port
 * @port: Device router lane 0 adapter
 *
 * Return: %true if the @port has USB Type-C device connected, %false
 * otherwise.
 */
bool tb_lc_is_usb_plugged(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;
	int cap, ret;
	u32 val;

	if (sw->generation != 3)
		return false;

	cap = find_port_lc_cap(port);
	if (cap < 0)
		return false;

	ret = tb_lc_sw_read(sw, &val, TB_CFG_SWITCH, cap + TB_LC_CS_42, 1);
	if (ret)
		return false;

	return !!(val & TB_LC_CS_42_USB_PLUGGED);
}

/**
 * tb_lc_is_xhci_connected() - Is the internal xHCI connected
 * @port: Device router lane 0 adapter
 *
 * Return: %true if the internal xHCI has been connected to
 * @port, %false otherwise.
 */
bool tb_lc_is_xhci_connected(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;
	int cap, ret;
	u32 val;

	if (sw->generation != 3)
		return false;

	cap = find_port_lc_cap(port);
	if (cap < 0)
		return false;

	ret = tb_lc_sw_read(sw, &val, TB_CFG_SWITCH, cap + TB_LC_LINK_REQ, 1);
	if (ret)
		return false;

	return !!(val & TB_LC_LINK_REQ_XHCI_CONNECT);
}

static int __tb_lc_xhci_connect(struct tb_port *port, bool connect)
{
	struct tb_switch *sw = port->sw;
	int cap, ret;
	u32 val;

	if (sw->generation != 3)
		return -EINVAL;

	cap = find_port_lc_cap(port);
	if (cap < 0)
		return cap;

	ret = tb_lc_sw_read(sw, &val, TB_CFG_SWITCH, cap + TB_LC_LINK_REQ, 1);
	if (ret)
		return ret;

	if (connect)
		val |= TB_LC_LINK_REQ_XHCI_CONNECT;
	else
		val &= ~TB_LC_LINK_REQ_XHCI_CONNECT;

	return tb_lc_sw_write(sw, &val, TB_CFG_SWITCH, cap + TB_LC_LINK_REQ, 1);
}

/**
 * tb_lc_xhci_connect() - Connect internal xHCI
 * @port: Device router lane 0 adapter
 *
 * Tells LC to connect the internal xHCI to @port. Can be called for
 * Thunderbolt 3 routers only.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_xhci_connect(struct tb_port *port)
{
	int ret;

	ret = __tb_lc_xhci_connect(port, true);
	if (ret)
		return ret;

	tb_port_dbg(port, "xHCI connected\n");
	return 0;
}

/**
 * tb_lc_xhci_disconnect() - Disconnect internal xHCI
 * @port: Device router lane 0 adapter
 *
 * Tells LC to disconnect the internal xHCI from @port. Can be called
 * for Thunderbolt 3 routers only.
 */
void tb_lc_xhci_disconnect(struct tb_port *port)
{
	__tb_lc_xhci_connect(port, false);
	tb_port_dbg(port, "xHCI disconnected\n");
}

static int tb_lc_set_wake_one(struct tb_switch *sw, unsigned int offset,
			      unsigned int flags)
{
	u32 ctrl;
	int ret;

	/*
	 * Enable wake on PCIe and USB4 (wake coming from another
	 * router).
	 */
	ret = tb_lc_sw_read(sw, &ctrl, TB_CFG_SWITCH,
			    offset + TB_LC_SX_CTRL, 1);
	if (ret)
		return ret;

	ctrl &= ~(TB_LC_SX_CTRL_WOC | TB_LC_SX_CTRL_WOD | TB_LC_SX_CTRL_WODPC |
		  TB_LC_SX_CTRL_WODPD | TB_LC_SX_CTRL_WOP | TB_LC_SX_CTRL_WOU4);

	if (flags & TB_WAKE_ON_CONNECT)
		ctrl |= TB_LC_SX_CTRL_WOC;
	if (flags & TB_WAKE_ON_DISCONNECT)
		ctrl |= TB_LC_SX_CTRL_WOD;
	if (flags & TB_WAKE_ON_USB4)
		ctrl |= TB_LC_SX_CTRL_WOU4;
	if (flags & TB_WAKE_ON_PCIE)
		ctrl |= TB_LC_SX_CTRL_WOP;
	if (flags & TB_WAKE_ON_DP)
		ctrl |= TB_LC_SX_CTRL_WODPC | TB_LC_SX_CTRL_WODPD;

	return tb_lc_sw_write(sw, &ctrl, TB_CFG_SWITCH, offset + TB_LC_SX_CTRL,
			      1);
}

/**
 * tb_lc_set_wake() - Enable/disable wake
 * @sw: Switch whose wakes to configure
 * @flags: Wakeup flags (%0 to disable)
 *
 * For each LC sets wake bits accordingly.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_set_wake(struct tb_switch *sw, unsigned int flags)
{
	int start, size, nlc, ret, i;
	u32 desc;

	if (sw->generation < 2)
		return 0;

	if (!tb_route(sw))
		return 0;

	ret = read_lc_desc(sw, &desc);
	if (ret)
		return ret;

	/* Figure out number of link controllers */
	nlc = desc & TB_LC_DESC_NLC_MASK;
	start = (desc & TB_LC_DESC_SIZE_MASK) >> TB_LC_DESC_SIZE_SHIFT;
	size = (desc & TB_LC_DESC_PORT_SIZE_MASK) >> TB_LC_DESC_PORT_SIZE_SHIFT;

	/* For each link controller set sleep bit */
	for (i = 0; i < nlc; i++) {
		unsigned int offset = sw->cap_lc + start + i * size;

		ret = tb_lc_set_wake_one(sw, offset, flags);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * tb_lc_set_sleep() - Inform LC that the switch is going to sleep
 * @sw: Switch to set sleep
 *
 * Let the switch link controllers know that the switch is going to
 * sleep.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_set_sleep(struct tb_switch *sw)
{
	int start, size, nlc, ret, i;
	u32 desc;

	if (sw->generation < 2)
		return 0;

	ret = read_lc_desc(sw, &desc);
	if (ret)
		return ret;

	/* Figure out number of link controllers */
	nlc = desc & TB_LC_DESC_NLC_MASK;
	start = (desc & TB_LC_DESC_SIZE_MASK) >> TB_LC_DESC_SIZE_SHIFT;
	size = (desc & TB_LC_DESC_PORT_SIZE_MASK) >> TB_LC_DESC_PORT_SIZE_SHIFT;

	/* For each link controller set sleep bit */
	for (i = 0; i < nlc; i++) {
		unsigned int offset = sw->cap_lc + start + i * size;
		u32 ctrl;

		ret = tb_lc_sw_read(sw, &ctrl, TB_CFG_SWITCH,
				    offset + TB_LC_SX_CTRL, 1);
		if (ret)
			return ret;

		ctrl |= TB_LC_SX_CTRL_SLP;
		ret = tb_lc_sw_write(sw, &ctrl, TB_CFG_SWITCH,
				     offset + TB_LC_SX_CTRL, 1);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * tb_lc_lane_bonding_possible() - Is lane bonding possible towards switch
 * @sw: Switch to check
 *
 * Checks whether conditions for lane bonding from parent to @sw are
 * possible.
 *
 * Return: %true if lane bonding is possible, %false otherwise.
 */
bool tb_lc_lane_bonding_possible(struct tb_switch *sw)
{
	struct tb_port *up;
	int cap, ret;
	u32 val;

	if (sw->generation < 2)
		return false;

	up = tb_upstream_port(sw);
	cap = find_port_lc_cap(up);
	if (cap < 0)
		return false;

	ret = tb_lc_sw_read(sw, &val, TB_CFG_SWITCH, cap + TB_LC_PORT_ATTR, 1);
	if (ret)
		return false;

	return !!(val & TB_LC_PORT_ATTR_BE);
}

static int tb_lc_dp_sink_from_port(const struct tb_switch *sw,
				   struct tb_port *in)
{
	struct tb_port *port;
	int sink = 0;

	if (!sw->ports || !in || !tb_port_is_dpin(in))
		return -EINVAL;

	/* The first DP IN port is sink 0 and second is sink 1 */
	tb_switch_for_each_port(sw, port) {
		if (tb_port_is_dpin(port)) {
			if (port == in)
				return sink;
			if (++sink > 1)
				return -EINVAL;
		}
	}

	return -EINVAL;
}

static int tb_lc_dp_sink_available(struct tb_switch *sw, int sink)
{
	u32 val, alloc;
	int ret;

	if (!sw->cap_lc)
		return -EINVAL;

	ret = tb_lc_sw_read(sw, &val, TB_CFG_SWITCH,
			    sw->cap_lc + TB_LC_SNK_ALLOCATION, 1);
	if (ret)
		return ret;

	/*
	 * Sink is available for CM/SW to use if the allocation value is
	 * either 0 or 1.
	 */
	if (!sink) {
		alloc = val & TB_LC_SNK_ALLOCATION_SNK0_MASK;
		if (!alloc || alloc == TB_LC_SNK_ALLOCATION_SNK0_CM)
			return 0;
	} else {
		alloc = (val & TB_LC_SNK_ALLOCATION_SNK1_MASK) >>
			TB_LC_SNK_ALLOCATION_SNK1_SHIFT;
		if (!alloc || alloc == TB_LC_SNK_ALLOCATION_SNK1_CM)
			return 0;
	}

	return -EBUSY;
}

/**
 * tb_lc_dp_sink_query() - Is DP sink available for DP IN port
 * @sw: Switch whose DP sink is queried
 * @in: DP IN port to check
 *
 * Queries through LC SNK_ALLOCATION registers whether DP sink is available
 * for the given DP IN port or not.
 *
 * Return: %true if DP sink is available, %false otherwise.
 */
bool tb_lc_dp_sink_query(struct tb_switch *sw, struct tb_port *in)
{
	int sink;

	/*
	 * For older generations sink is always available as there is no
	 * allocation mechanism.
	 */
	if (sw->generation < 3)
		return true;

	if (!sw->cap_lc)
		return false;

	sink = tb_lc_dp_sink_from_port(sw, in);
	if (sink < 0)
		return false;

	return !tb_lc_dp_sink_available(sw, sink);
}

/**
 * tb_lc_dp_sink_alloc() - Allocate DP sink
 * @sw: Switch whose DP sink is allocated
 * @in: DP IN port the DP sink is allocated for
 *
 * Allocate DP sink for @in via LC SNK_ALLOCATION registers.
 *
 * Return:
 * * %0 - If the resource is available and allocation is successful.
 * * %-EBUSY - If resource is not available.
 * * Negative errno - Another error occurred.
 */
int tb_lc_dp_sink_alloc(struct tb_switch *sw, struct tb_port *in)
{
	int ret, sink;
	u32 val;

	if (sw->generation < 3)
		return 0;

	if (!sw->cap_lc)
		return -EINVAL;

	sink = tb_lc_dp_sink_from_port(sw, in);
	if (sink < 0)
		return sink;

	ret = tb_lc_dp_sink_available(sw, sink);
	if (ret)
		return ret;

	ret = tb_lc_sw_read(sw, &val, TB_CFG_SWITCH,
			    sw->cap_lc + TB_LC_SNK_ALLOCATION, 1);
	if (ret)
		return ret;

	if (!sink) {
		val &= ~TB_LC_SNK_ALLOCATION_SNK0_MASK;
		val |= TB_LC_SNK_ALLOCATION_SNK0_CM;
	} else {
		val &= ~TB_LC_SNK_ALLOCATION_SNK1_MASK;
		val |= TB_LC_SNK_ALLOCATION_SNK1_CM <<
			TB_LC_SNK_ALLOCATION_SNK1_SHIFT;
	}

	ret = tb_lc_sw_write(sw, &val, TB_CFG_SWITCH,
			     sw->cap_lc + TB_LC_SNK_ALLOCATION, 1);

	if (ret)
		return ret;

	tb_port_dbg(in, "sink %d allocated\n", sink);
	return 0;
}

/**
 * tb_lc_dp_sink_dealloc() - De-allocate DP sink
 * @sw: Switch whose DP sink is de-allocated
 * @in: DP IN port whose DP sink is de-allocated
 *
 * De-allocate DP sink from @in using LC SNK_ALLOCATION registers.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_dp_sink_dealloc(struct tb_switch *sw, struct tb_port *in)
{
	int ret, sink;
	u32 val;

	if (sw->generation < 3)
		return 0;

	if (!sw->cap_lc)
		return -EINVAL;

	sink = tb_lc_dp_sink_from_port(sw, in);
	if (sink < 0)
		return sink;

	/* Needs to be owned by CM/SW */
	ret = tb_lc_dp_sink_available(sw, sink);
	if (ret)
		return ret;

	ret = tb_lc_sw_read(sw, &val, TB_CFG_SWITCH,
			    sw->cap_lc + TB_LC_SNK_ALLOCATION, 1);
	if (ret)
		return ret;

	if (!sink)
		val &= ~TB_LC_SNK_ALLOCATION_SNK0_MASK;
	else
		val &= ~TB_LC_SNK_ALLOCATION_SNK1_MASK;

	ret = tb_lc_sw_write(sw, &val, TB_CFG_SWITCH,
			     sw->cap_lc + TB_LC_SNK_ALLOCATION, 1);
	if (ret)
		return ret;

	tb_port_dbg(in, "sink %d de-allocated\n", sink);
	return 0;
}

/**
 * tb_lc_force_power() - Forces LC to be powered on
 * @sw: Thunderbolt switch
 *
 * This is useful to let authentication cycle pass even without
 * a Thunderbolt link present.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_lc_force_power(struct tb_switch *sw)
{
	u32 in = 0xffff;

	return tb_lc_sw_write(sw, &in, TB_CFG_SWITCH, TB_LC_POWER, 1);
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/test.h>

#define TB_LC_TEST_REGS_LEN 0x400

struct tb_lc_test_state {
	u32 regs[TB_LC_TEST_REGS_LEN];
	unsigned int reads;
	unsigned int writes;
	u32 last_write_off;
	u32 last_write_val;
};

static struct tb_lc_test_state *tb_lc_test_ctx;

static int tb_lc_test_sw_read_stub(struct tb_switch *sw, void *buffer,
				   enum tb_cfg_space space, u32 offset,
				   u32 length)
{
	struct tb_lc_test_state *st = tb_lc_test_ctx;

	if (!st || space != TB_CFG_SWITCH ||
	    offset + length > ARRAY_SIZE(st->regs))
		return -EINVAL;

	st->reads++;
	memcpy(buffer, &st->regs[offset], length * sizeof(u32));
	return 0;
}

static int tb_lc_test_sw_write_stub(struct tb_switch *sw, const void *buffer,
				    enum tb_cfg_space space, u32 offset,
				    u32 length)
{
	struct tb_lc_test_state *st = tb_lc_test_ctx;

	if (!st || space != TB_CFG_SWITCH ||
	    offset + length > ARRAY_SIZE(st->regs))
		return -EINVAL;

	st->writes++;
	memcpy(&st->regs[offset], buffer, length * sizeof(u32));
	st->last_write_off = offset;
	st->last_write_val = st->regs[offset];
	return 0;
}

static void tb_lc_test_wake_connect_disconnect(struct kunit *test)
{
	struct tb_lc_test_state *st;
	struct tb_switch *sw;
	u32 sx_off;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	KUNIT_ASSERT_NOT_NULL(test, sw);

	sw->generation = 3;
	sw->config.route_lo = 1;
	sw->cap_lc = 0x100;
	/* nlc = 1, start = 0x20, port_size = 0x100 */
	st->regs[sw->cap_lc + TB_LC_DESC] = 1 | (0x20 << TB_LC_DESC_SIZE_SHIFT) |
					    (0x100 << TB_LC_DESC_PORT_SIZE_SHIFT);
	sx_off = sw->cap_lc + 0x20 + TB_LC_SX_CTRL;
	st->regs[sx_off] = TB_LC_SX_CTRL_L1C;

	tb_lc_test_ctx = st;
	kunit_activate_static_stub(test, tb_lc_sw_read,
				   tb_lc_test_sw_read_stub);
	kunit_activate_static_stub(test, tb_lc_sw_write,
				   tb_lc_test_sw_write_stub);

	/* Connect-only wake must set WOC without spuriously setting WOD. */
	KUNIT_EXPECT_EQ(test, tb_lc_set_wake(sw, TB_WAKE_ON_CONNECT), 0);
	KUNIT_EXPECT_EQ(test, st->regs[sx_off],
			(u32)(TB_LC_SX_CTRL_L1C | TB_LC_SX_CTRL_WOC));

	/* Disconnect-only wake must set WOD without setting WOC. */
	KUNIT_EXPECT_EQ(test, tb_lc_set_wake(sw, TB_WAKE_ON_DISCONNECT), 0);
	KUNIT_EXPECT_EQ(test, st->regs[sx_off],
			(u32)(TB_LC_SX_CTRL_L1C | TB_LC_SX_CTRL_WOD));

	/* Both flags set both WOC and WOD. */
	KUNIT_EXPECT_EQ(test,
			tb_lc_set_wake(sw, TB_WAKE_ON_CONNECT |
					   TB_WAKE_ON_DISCONNECT),
			0);
	KUNIT_EXPECT_EQ(test, st->regs[sx_off],
			(u32)(TB_LC_SX_CTRL_L1C | TB_LC_SX_CTRL_WOC |
			      TB_LC_SX_CTRL_WOD));

	/* Disabling wakes clears WOC and WOD while preserving unrelated bits. */
	KUNIT_EXPECT_EQ(test, tb_lc_set_wake(sw, 0), 0);
	KUNIT_EXPECT_EQ(test, st->regs[sx_off], (u32)TB_LC_SX_CTRL_L1C);

	tb_lc_test_ctx = NULL;
}

static void tb_lc_test_dp_sink_missing_lc_cap(struct kunit *test)
{
	struct tb_lc_test_state *st;
	struct tb *tb;
	struct tb_nhi *nhi;
	struct tb_switch *sw;
	struct tb_port *ports;
	struct device *dev;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	nhi = kunit_kzalloc(test, sizeof(*nhi), GFP_KERNEL);
	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	ports = kunit_kcalloc(test, 7, sizeof(*ports), GFP_KERNEL);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	KUNIT_ASSERT_NOT_NULL(test, tb);
	KUNIT_ASSERT_NOT_NULL(test, nhi);
	KUNIT_ASSERT_NOT_NULL(test, sw);
	KUNIT_ASSERT_NOT_NULL(test, ports);
	KUNIT_ASSERT_NOT_NULL(test, dev);

	nhi->dev = dev;
	tb->nhi = nhi;
	sw->tb = tb;
	sw->generation = 3;
	sw->config.max_port_number = 6;
	sw->ports = ports;
	for (int i = 0; i <= 6; i++) {
		ports[i].sw = sw;
		ports[i].port = i;
	}
	ports[5].config.type = TB_TYPE_DP_HDMI_IN;
	ports[6].config.type = TB_TYPE_DP_HDMI_IN;

	/* Sentinel value in ROUTER_CS_16 (0x10) must never be touched. */
	st->regs[TB_LC_SNK_ALLOCATION] = 0xa5a5a5a5;

	tb_lc_test_ctx = st;
	kunit_activate_static_stub(test, tb_lc_sw_read,
				   tb_lc_test_sw_read_stub);
	kunit_activate_static_stub(test, tb_lc_sw_write,
				   tb_lc_test_sw_write_stub);

	sw->cap_lc = 0;
	KUNIT_EXPECT_FALSE(test, tb_lc_dp_sink_query(sw, &ports[5]));
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_available(sw, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_alloc(sw, &ports[5]), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_dealloc(sw, &ports[5]), -EINVAL);
	KUNIT_EXPECT_EQ(test, st->reads, 0U);
	KUNIT_EXPECT_EQ(test, st->writes, 0U);
	KUNIT_EXPECT_EQ(test, st->regs[TB_LC_SNK_ALLOCATION], 0xa5a5a5a5U);

	/* With valid cap_lc, alloc/query/dealloc touch cap_lc + SNK_ALLOCATION. */
	sw->cap_lc = 0x100;
	KUNIT_EXPECT_TRUE(test, tb_lc_dp_sink_query(sw, &ports[5]));
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_alloc(sw, &ports[5]), 0);
	KUNIT_EXPECT_EQ(test, st->regs[sw->cap_lc + TB_LC_SNK_ALLOCATION],
			(u32)TB_LC_SNK_ALLOCATION_SNK0_CM);
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_dealloc(sw, &ports[5]), 0);
	KUNIT_EXPECT_EQ(test, st->regs[sw->cap_lc + TB_LC_SNK_ALLOCATION], 0U);

	tb_lc_test_ctx = NULL;
}

static void tb_lc_test_dp_sink_from_port_bounds(struct kunit *test)
{
	struct tb_switch *sw;
	struct tb_port *ports, *foreign;

	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	ports = kunit_kcalloc(test, 8, sizeof(*ports), GFP_KERNEL);
	foreign = kunit_kzalloc(test, sizeof(*foreign), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sw);
	KUNIT_ASSERT_NOT_NULL(test, ports);
	KUNIT_ASSERT_NOT_NULL(test, foreign);

	sw->config.max_port_number = 7;
	sw->ports = ports;
	for (int i = 0; i <= 7; i++) {
		ports[i].sw = sw;
		ports[i].port = i;
	}
	ports[1].config.type = TB_TYPE_PORT;
	ports[5].config.type = TB_TYPE_DP_HDMI_IN;
	ports[6].config.type = TB_TYPE_DP_HDMI_IN;
	ports[7].config.type = TB_TYPE_DP_HDMI_IN;
	foreign->sw = sw;
	foreign->port = 9;
	foreign->config.type = TB_TYPE_DP_HDMI_IN;

	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_from_port(sw, &ports[5]), 0);
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_from_port(sw, &ports[6]), 1);
	/* Third DP IN, non-DP-IN, foreign, and NULL must return -EINVAL. */
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_from_port(sw, &ports[7]), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_from_port(sw, &ports[1]), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_from_port(sw, foreign), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_from_port(sw, NULL), -EINVAL);

	/* Single-DP-IN switch must also reject unknown ports with -EINVAL. */
	sw->config.max_port_number = 5;
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_from_port(sw, &ports[5]), 0);
	KUNIT_EXPECT_EQ(test, tb_lc_dp_sink_from_port(sw, foreign), -EINVAL);
}

static void tb_lc_test_find_port_lc_cap_bounds(struct kunit *test)
{
	struct tb_lc_test_state *st;
	struct tb_switch *sw;
	struct tb_port *ports;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	ports = kunit_kcalloc(test, 6, sizeof(*ports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	KUNIT_ASSERT_NOT_NULL(test, sw);
	KUNIT_ASSERT_NOT_NULL(test, ports);

	sw->cap_lc = 0x100;
	sw->ports = ports;
	for (int i = 0; i <= 5; i++) {
		ports[i].sw = sw;
		ports[i].port = i;
	}
	/* nlc = 2, start = 0x20, port_size = 0x100 */
	st->regs[sw->cap_lc + TB_LC_DESC] = 2 | (0x20 << TB_LC_DESC_SIZE_SHIFT) |
					    (0x100 << TB_LC_DESC_PORT_SIZE_SHIFT);

	tb_lc_test_ctx = st;
	kunit_activate_static_stub(test, tb_lc_sw_read,
				   tb_lc_test_sw_read_stub);

	/* Port 0 must be rejected before underflowing tb_phy_port_from_link. */
	KUNIT_EXPECT_EQ(test, find_port_lc_cap(&ports[0]), -EINVAL);
	KUNIT_EXPECT_EQ(test, st->reads, 0U);

	/* Valid physical ports 0 (links 1,2) and 1 (links 3,4). */
	KUNIT_EXPECT_EQ(test, find_port_lc_cap(&ports[1]), 0x120);
	KUNIT_EXPECT_EQ(test, find_port_lc_cap(&ports[2]), 0x120);
	KUNIT_EXPECT_EQ(test, find_port_lc_cap(&ports[3]), 0x220);
	KUNIT_EXPECT_EQ(test, find_port_lc_cap(&ports[4]), 0x220);

	/* Link 5 maps to phys 2 >= nlc (2) and must return -EINVAL. */
	KUNIT_EXPECT_EQ(test, find_port_lc_cap(&ports[5]), -EINVAL);

	/* Zero link controllers rejects all ports. */
	st->regs[sw->cap_lc + TB_LC_DESC] = (0x20 << TB_LC_DESC_SIZE_SHIFT) |
					    (0x100 << TB_LC_DESC_PORT_SIZE_SHIFT);
	KUNIT_EXPECT_EQ(test, find_port_lc_cap(&ports[1]), -EINVAL);

	tb_lc_test_ctx = NULL;
}

static struct kunit_case tb_lc_test_cases[] = {
	KUNIT_CASE(tb_lc_test_wake_connect_disconnect),
	KUNIT_CASE(tb_lc_test_dp_sink_missing_lc_cap),
	KUNIT_CASE(tb_lc_test_dp_sink_from_port_bounds),
	KUNIT_CASE(tb_lc_test_find_port_lc_cap_bounds),
	{}
};

static struct kunit_suite tb_lc_test_suite = {
	.name = "thunderbolt_lc",
	.test_cases = tb_lc_test_cases,
};

kunit_test_suite(tb_lc_test_suite);
#endif /* IS_ENABLED(CONFIG_USB4_KUNIT_TEST) */
