// SPDX-License-Identifier: GPL-2.0
/*
 * CLx support
 *
 * Copyright (C) 2020 - 2023, Intel Corporation
 * Authors: Gil Fine <gil.fine@intel.com>
 *	    Mika Westerberg <mika.westerberg@linux.intel.com>
 */

#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <kunit/static_stub.h>

#include "tb.h"

#define TB_CLX_MASK	(TB_CL0S | TB_CL1 | TB_CL2)

static int tb_clx_port_read(struct tb_port *port, void *buffer,
			    enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_clx_port_read, port, buffer, space,
				   offset, length);
	return tb_port_read(port, buffer, space, offset, length);
}

static int tb_clx_port_write(struct tb_port *port, const void *buffer,
			     enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_clx_port_write, port, buffer, space,
				   offset, length);
	return tb_port_write(port, buffer, space, offset, length);
}

static int tb_clx_sw_read(struct tb_switch *sw, void *buffer,
			  enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_clx_sw_read, sw, buffer, space,
				   offset, length);
	return tb_sw_read(sw, buffer, space, offset, length);
}

static int tb_clx_sw_write(struct tb_switch *sw, const void *buffer,
			   enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_clx_sw_write, sw, buffer, space,
				   offset, length);
	return tb_sw_write(sw, buffer, space, offset, length);
}

static bool tb_clx_usb4_port_supported(struct tb_port *port)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_clx_usb4_port_supported, port);
	return usb4_port_clx_supported(port);
}

static bool tb_clx_lc_supported(struct tb_port *port)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_clx_lc_supported, port);
	return tb_lc_is_clx_supported(port);
}

static bool clx_enabled = true;
module_param_named(clx, clx_enabled, bool, 0444);
MODULE_PARM_DESC(clx, "allow low power states on the high-speed lanes (default: true)");

static const char *clx_name(unsigned int clx)
{
	switch (clx) {
	case TB_CL0S | TB_CL1 | TB_CL2:
		return "CL0s/CL1/CL2";
	case TB_CL1 | TB_CL2:
		return "CL1/CL2";
	case TB_CL0S | TB_CL2:
		return "CL0s/CL2";
	case TB_CL0S | TB_CL1:
		return "CL0s/CL1";
	case TB_CL0S:
		return "CL0s";
	case 0:
		return "disabled";
	default:
		return "unknown";
	}
}

static int tb_port_pm_secondary_set(struct tb_port *port, bool secondary)
{
	u32 phy;
	int ret;

	if (!port->cap_phy)
		return -EOPNOTSUPP;

	ret = tb_clx_port_read(port, &phy, TB_CFG_PORT,
			       port->cap_phy + LANE_ADP_CS_1, 1);
	if (ret)
		return ret;

	if (secondary)
		phy |= LANE_ADP_CS_1_PMS;
	else
		phy &= ~LANE_ADP_CS_1_PMS;

	return tb_clx_port_write(port, &phy, TB_CFG_PORT,
				 port->cap_phy + LANE_ADP_CS_1, 1);
}

static int tb_port_pm_secondary_enable(struct tb_port *port)
{
	return tb_port_pm_secondary_set(port, true);
}

static int tb_port_pm_secondary_disable(struct tb_port *port)
{
	return tb_port_pm_secondary_set(port, false);
}

/*
 * USB4 CM Guide 1.0 section 8.1 allows CLx on a single-lane link and only
 * disallows it when two unbonded single-lane links are active on the same
 * dual-lane port. Fail closed if the partner lane adapter cannot be read.
 */
static bool tb_port_has_second_unbonded_link(struct tb_port *port)
{
	struct tb_port *dual = port->dual_link_port;
	u32 val;
	int state;

	if (port->bonded || !dual)
		return false;

	if (!dual->cap_phy ||
	    tb_clx_port_read(dual, &val, TB_CFG_PORT,
			     dual->cap_phy + LANE_ADP_CS_1, 1))
		return true;

	state = FIELD_GET(LANE_ADP_CS_1_ADAPTER_STATE_MASK, val);
	return state != TB_PORT_DISABLED && state != TB_PORT_UNPLUGGED;
}

/* Called for USB4 or Titan Ridge routers only */
static u32 tb_port_clx_supported_mask(struct tb_port *port)
{
	u32 val;
	int ret;

	/* Don't enable CLx in case of two single-lane links */
	if (tb_port_has_second_unbonded_link(port))
		return 0;

	/* Don't enable CLx in case of inter-domain link */
	if (port->xdomain)
		return 0;

	if (!port->cap_phy)
		return 0;

	if (tb_switch_is_usb4(port->sw)) {
		if (!port->cap_usb4 || !tb_clx_usb4_port_supported(port))
			return 0;
	} else if (!tb_clx_lc_supported(port)) {
		return 0;
	}

	ret = tb_clx_port_read(port, &val, TB_CFG_PORT,
			       port->cap_phy + LANE_ADP_CS_0, 1);
	if (ret)
		return 0;

	return val & (LANE_ADP_CS_0_CL0S_SUPPORT |
		      LANE_ADP_CS_0_CL1_SUPPORT |
		      LANE_ADP_CS_0_CL2_SUPPORT);
}

/* Called for USB4 or Titan Ridge routers only */
static bool tb_port_clx_supported(struct tb_port *port, unsigned int clx)
{
	u32 mask = 0;

	if (!clx || (clx & ~TB_CLX_MASK))
		return false;

	if (clx & TB_CL0S)
		mask |= LANE_ADP_CS_0_CL0S_SUPPORT;
	if (clx & TB_CL1)
		mask |= LANE_ADP_CS_0_CL1_SUPPORT;
	if (clx & TB_CL2)
		mask |= LANE_ADP_CS_0_CL2_SUPPORT;

	return (tb_port_clx_supported_mask(port) & mask) == mask;
}

static int tb_port_clx_set(struct tb_port *port, unsigned int clx, bool enable)
{
	u32 phy, mask = 0;
	int ret;

	if (!port->cap_phy)
		return -EOPNOTSUPP;

	if (clx & ~TB_CLX_MASK)
		return -EINVAL;

	if (clx & TB_CL0S)
		mask |= LANE_ADP_CS_1_CL0S_ENABLE;
	if (clx & TB_CL1)
		mask |= LANE_ADP_CS_1_CL1_ENABLE;
	if (clx & TB_CL2)
		mask |= LANE_ADP_CS_1_CL2_ENABLE;

	if (!mask)
		return -EOPNOTSUPP;

	ret = tb_clx_port_read(port, &phy, TB_CFG_PORT,
			       port->cap_phy + LANE_ADP_CS_1, 1);
	if (ret)
		return ret;

	if (enable)
		phy |= mask;
	else
		phy &= ~mask;

	return tb_clx_port_write(port, &phy, TB_CFG_PORT,
				 port->cap_phy + LANE_ADP_CS_1, 1);
}

static int tb_port_clx_disable(struct tb_port *port, unsigned int clx)
{
	return tb_port_clx_set(port, clx, false);
}

static int tb_port_clx_enable(struct tb_port *port, unsigned int clx)
{
	return tb_port_clx_set(port, clx, true);
}

static int tb_port_clx(struct tb_port *port)
{
	u32 val;
	int ret;

	if (!tb_port_clx_supported_mask(port))
		return 0;

	ret = tb_clx_port_read(port, &val, TB_CFG_PORT,
			       port->cap_phy + LANE_ADP_CS_1, 1);
	if (ret)
		return ret;

	if (val & LANE_ADP_CS_1_CL0S_ENABLE)
		ret |= TB_CL0S;
	if (val & LANE_ADP_CS_1_CL1_ENABLE)
		ret |= TB_CL1;
	if (val & LANE_ADP_CS_1_CL2_ENABLE)
		ret |= TB_CL2;

	return ret;
}

/**
 * tb_port_clx_is_enabled() - Is given CL state enabled
 * @port: USB4 port to check
 * @clx: Mask of CL states to check
 *
 * Return: %true if any of the given CL states is enabled for @port,
 * %false otherwise.
 */
bool tb_port_clx_is_enabled(struct tb_port *port, unsigned int clx)
{
	int ret;

	ret = tb_port_clx(port);
	if (ret < 0)
		return false;

	return !!(ret & clx);
}

/**
 * tb_switch_clx_is_supported() - Is CLx supported on this type of router
 * @sw: The router to check CLx support for
 *
 * Return: %true if CLx is supported, %false otherwise.
 */
static bool tb_switch_clx_is_supported(const struct tb_switch *sw)
{
	if (!clx_enabled)
		return false;

	if (sw->quirks & QUIRK_NO_CLX)
		return false;

	/*
	 * CLx is not enabled and validated on Intel USB4 platforms
	 * before Alder Lake.
	 */
	if (tb_switch_is_tiger_lake(sw))
		return false;

	return tb_switch_is_usb4(sw) || tb_switch_is_titan_ridge(sw);
}

/**
 * tb_switch_clx_init() - Initialize router CL states
 * @sw: Router
 *
 * Can be called for any router. Initializes the current CL state by
 * reading it from the hardware.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_switch_clx_init(struct tb_switch *sw)
{
	struct tb_port *up, *down;
	int clx, tmp;

	if (tb_switch_is_icm(sw))
		return 0;

	if (!tb_route(sw))
		return 0;

	if (!tb_switch_clx_is_supported(sw))
		return 0;

	up = tb_upstream_port(sw);
	down = tb_switch_downstream_port(sw);
	if (!down)
		return -EINVAL;

	clx = tb_port_clx(up);
	if (clx < 0)
		return clx;

	tmp = tb_port_clx(down);
	if (tmp < 0)
		return tmp;

	if (clx != tmp)
		tb_sw_warn(sw, "CLx: inconsistent configuration %#x != %#x\n",
			   clx, tmp);

	tb_sw_dbg(sw, "CLx: current mode: %s\n", clx_name(clx));

	sw->clx = clx;
	return 0;
}

static int tb_switch_pm_secondary_resolve(struct tb_switch *sw)
{
	struct tb_port *up, *down;
	int ret;

	if (!tb_route(sw))
		return 0;

	up = tb_upstream_port(sw);
	down = tb_switch_downstream_port(sw);
	if (!down)
		return -EINVAL;

	ret = tb_port_pm_secondary_enable(up);
	if (ret)
		return ret;

	return tb_port_pm_secondary_disable(down);
}

/**
 * tb_switch_clx_pm_roles() - Give a link its PM roles without its CL states
 * @sw: Device router whose link to its parent router is set
 *
 * TEST (T6050, J714s): the roles tb_switch_clx_enable() gives a link before it enables its
 * CL states: the router's upstream lane adapter PM secondary, the parent's lane adapter PM
 * primary. For a host whose routers stay out of CL states (%QUIRK_NO_CLX) but sleep in
 * place with the roles macOS gives them. The CL states are not touched.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_switch_clx_pm_roles(struct tb_switch *sw)
{
	return tb_switch_pm_secondary_resolve(sw);
}

#define TB_CLX_MACOS_ENABLES	(LANE_ADP_CS_1_CL0S_ENABLE | LANE_ADP_CS_1_CL1_ENABLE | \
				 LANE_ADP_CS_1_CL2_ENABLE)

/*
 * TEST (T6050, J714s): macOS's CL-state writes on the link from the host router to the dock
 * (runs mxt6 and mxt6b: the dock's enumeration after each of four wakes, and four sleep
 * entries), each a read-modify-write of one lane adapter's LANE_ADP_CS_1: the host's end
 * first for a CL state, the dock's first for the roles. Once the link has its PM roles,
 * macOS enables CL0s on both ends, then CL1 and CL2 on both ends, and gives the roles again.
 * Its sleep entry gives the roles, disables CL1 and CL2 on both ends, then CL0s, and gives
 * the roles once more before the display tunnels go. The host router's firmware logs its CL
 * configuration change at each of the host's four writes and at no other. The two halves
 * follow each other here, as at macOS's enumeration after its second wake (on, then off
 * again within 7 ms for a width change): the link ends with its CL states off, as macOS
 * leaves it for the sleep.
 */
static const struct tb_clx_macos_step {
	bool host;	/* the parent's lane adapter, else the router's upstream one */
	bool roles;	/* the PM role: the router's end secondary, the parent's primary */
	bool on;
	u32 bits;
} tb_clx_macos_steps[] = {
	{ .host = true, .on = true, .bits = LANE_ADP_CS_1_CL0S_ENABLE },
	{ .on = true, .bits = LANE_ADP_CS_1_CL0S_ENABLE },
	{ .host = true, .on = true, .bits = LANE_ADP_CS_1_CL1_ENABLE | LANE_ADP_CS_1_CL2_ENABLE },
	{ .on = true, .bits = LANE_ADP_CS_1_CL1_ENABLE | LANE_ADP_CS_1_CL2_ENABLE },
	{ .roles = true },
	{ .host = true, .roles = true },
	{ .host = true, .bits = LANE_ADP_CS_1_CL1_ENABLE | LANE_ADP_CS_1_CL2_ENABLE },
	{ .bits = LANE_ADP_CS_1_CL1_ENABLE | LANE_ADP_CS_1_CL2_ENABLE },
	{ .host = true, .bits = LANE_ADP_CS_1_CL0S_ENABLE },
	{ .bits = LANE_ADP_CS_1_CL0S_ENABLE },
	{ .roles = true },
	{ .host = true, .roles = true },
};

/* What macOS reads before its writes: the USB4 port's CL support, then CL0s, CL1 and CL2. */
static bool tb_port_clx_macos_supported(struct tb_port *port)
{
	const u32 all = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT |
			LANE_ADP_CS_0_CL2_SUPPORT;
	u32 val;

	if (!port->cap_phy || !port->cap_usb4 || !usb4_port_clx_supported(port))
		return false;
	if (tb_port_read(port, &val, TB_CFG_PORT, port->cap_phy + LANE_ADP_CS_0, 1))
		return false;
	return (val & all) == all;
}

/* After a failure: no CL state is left enabled on an end that can still be reached. */
static void tb_port_clx_macos_clear(struct tb_port *port)
{
	u32 val;

	if (tb_port_read(port, &val, TB_CFG_PORT, port->cap_phy + LANE_ADP_CS_1, 1) ||
	    !(val & TB_CLX_MACOS_ENABLES))
		return;
	val &= ~TB_CLX_MACOS_ENABLES;
	tb_port_write(port, &val, TB_CFG_PORT, port->cap_phy + LANE_ADP_CS_1, 1);
}

/*
 * TEST (sv6u4, J714s): the last cycle's writes, each with its lane adapter's word before and
 * after, and the host router firmware's "CLX CFG: clx_en changed" line taken for each of the
 * host's CL writes. apple.c hands each such line over as it is logged (tb_clx_test_fw_log());
 * the firmware logs it while it takes the write (mxt6b: before the write's reply), so it is
 * matched to the earliest host CL write sent whose CL bits changed that way and that has no
 * line yet. One record, for the last cycle; the line counters run from the boot.
 */
static const char * const tb_clx_test_names[] = {
	"host CL0s on", "device CL0s on", "host CL1+CL2 on", "device CL1+CL2 on",
	"device PM secondary", "host PM primary", "host CL1+CL2 off", "device CL1+CL2 off",
	"host CL0s off", "device CL0s off", "device PM secondary", "host PM primary",
};

#define TB_CLX_TEST_STEPS	ARRAY_SIZE(tb_clx_macos_steps)
#define TB_CLX_TEST_FW(word)	FIELD_GET(TB_CLX_MACOS_ENABLES, (word))

struct tb_clx_test_step {
	u32 was, now;
	int ret;		/* -ENODATA: not reached */
	bool read, sent;
	ktime_t at, done;
	unsigned int line;	/* the firmware line taken for it, counted from the boot; 0: none */
};

static DEFINE_SPINLOCK(tb_clx_test_lock);
static struct {
	void *next_caller, *caller;
	unsigned int count;	/* cycles since boot */
	u8 down_port, up_port;
	struct tb_clx_test_step step[TB_CLX_TEST_STEPS];
	unsigned int lines;
} tb_clx_test;

/* TEST (sv6u4): who asks for the next cycle (tb_switch_cio_pm_roles()'s caller). */
void tb_clx_test_set_caller(void *caller)
{
	unsigned long flags;

	spin_lock_irqsave(&tb_clx_test_lock, flags);
	tb_clx_test.next_caller = caller;
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);
}

static void tb_clx_test_begin(struct tb_switch *sw)
{
	unsigned long flags;
	unsigned int i;

	BUILD_BUG_ON(ARRAY_SIZE(tb_clx_test_names) != TB_CLX_TEST_STEPS);
	spin_lock_irqsave(&tb_clx_test_lock, flags);
	tb_clx_test.caller = tb_clx_test.next_caller;
	tb_clx_test.next_caller = NULL;
	tb_clx_test.count++;
	tb_clx_test.down_port = tb_switch_downstream_port(sw)->port;
	tb_clx_test.up_port = tb_upstream_port(sw)->port;
	memset(tb_clx_test.step, 0, sizeof(tb_clx_test.step));
	for (i = 0; i < TB_CLX_TEST_STEPS; i++)
		tb_clx_test.step[i].ret = -ENODATA;
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);
}

static void tb_clx_test_read(unsigned int i, u32 was)
{
	unsigned long flags;

	spin_lock_irqsave(&tb_clx_test_lock, flags);
	tb_clx_test.step[i].was = was;
	tb_clx_test.step[i].now = was;
	tb_clx_test.step[i].read = true;
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);
}

static void tb_clx_test_send(unsigned int i, u32 now)
{
	unsigned long flags;

	spin_lock_irqsave(&tb_clx_test_lock, flags);
	tb_clx_test.step[i].now = now;
	tb_clx_test.step[i].at = ktime_get();
	tb_clx_test.step[i].sent = true;
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);
}

static void tb_clx_test_sent(unsigned int i, int ret)
{
	unsigned long flags;

	spin_lock_irqsave(&tb_clx_test_lock, flags);
	tb_clx_test.step[i].done = ktime_get();
	tb_clx_test.step[i].ret = ret;
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);
}

/**
 * tb_clx_test_fw_log() - TEST (sv6u4): a "CLX CFG: clx_en changed" line of the router firmware
 * @from: Its CL configuration before (bit 0 CL0s, 1 CL1, 2 CL2: the LANE_ADP_CS_1 bits)
 * @to: And after
 *
 * Called by apple.c's RTKit syslog hook for each such line of a T6050 host router.
 */
void tb_clx_test_fw_log(unsigned int from, unsigned int to)
{
	struct tb_clx_test_step st = {};
	unsigned int i, line, count;
	unsigned long flags;
	ktime_t now = ktime_get();
	int match = -1;

	spin_lock_irqsave(&tb_clx_test_lock, flags);
	line = ++tb_clx_test.lines;
	count = tb_clx_test.count;
	for (i = 0; i < TB_CLX_TEST_STEPS; i++) {
		struct tb_clx_test_step *s = &tb_clx_test.step[i];

		if (!tb_clx_macos_steps[i].host || tb_clx_macos_steps[i].roles || !s->sent ||
		    s->line || TB_CLX_TEST_FW(s->was) != from || TB_CLX_TEST_FW(s->now) != to)
			continue;
		s->line = line;
		st = *s;
		match = i;
		break;
	}
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);

	if (match < 0) {
		pr_info("thunderbolt: TEST sv6u4: router firmware \"CLX CFG: clx_en changed %#x --> %#x\" (line %u since boot) matches no host CL write of the last cycle (#%u) (macOS mxt6, mxt6b: one such line for each of the host's CL writes, none else)\n",
			from, to, line, count);
		return;
	}
	pr_info("thunderbolt: TEST sv6u4: router firmware \"CLX CFG: clx_en changed %#x --> %#x\" (line %u since boot) taken for write %d of CL cycle #%u (%s, LANE_ADP_CS_1 %#x -> %#x), %lld us after that write was sent (macOS mxt6, mxt6b: one such line for each of the host's CL writes, 43 to 59 us after it and before its reply)\n",
		from, to, line, match + 1, count, tb_clx_test_names[match], st.was, st.now,
		ktime_us_delta(now, st.at));
}
EXPORT_SYMBOL_FOR_MODULES(tb_clx_test_fw_log, "thunderbolt_apple");

static size_t tb_clx_test_steps(char *buf, size_t size, const struct tb_clx_test_step *step,
				unsigned int first, unsigned int last)
{
	size_t at = 0;
	unsigned int i;

	for (i = first; i <= last; i++) {
		const struct tb_clx_test_step *s = &step[i];

		if (!s->read)
			at += scnprintf(buf + at, size - at, "%s%u %s not reached", i > first ? ", " : "",
					i + 1, tb_clx_test_names[i]);
		else if (!s->sent)
			at += scnprintf(buf + at, size - at, "%s%u %s read %#x, not written",
					i > first ? ", " : "", i + 1, tb_clx_test_names[i], s->was);
		else
			at += scnprintf(buf + at, size - at, "%s%u %s %#x -> %#x (%d)",
					i > first ? ", " : "", i + 1, tb_clx_test_names[i], s->was,
					s->now, s->ret);
	}
	return at;
}

static void tb_clx_test_done(struct tb_switch *sw, int ret, unsigned int stop)
{
	struct tb_clx_test_step step[TB_CLX_TEST_STEPS];
	unsigned int i, lines = 0, count, host = 0, dev = 0;
	char on[384], off[384], end[96] = "";
	unsigned long flags;
	u8 down_port, up_port;
	s64 on_us = -1;
	void *caller;

	spin_lock_irqsave(&tb_clx_test_lock, flags);
	memcpy(step, tb_clx_test.step, sizeof(step));
	caller = tb_clx_test.caller;
	count = tb_clx_test.count;
	down_port = tb_clx_test.down_port;
	up_port = tb_clx_test.up_port;
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);

	for (i = 0; i < TB_CLX_TEST_STEPS; i++)
		lines += !!step[i].line;
	/* Write 10 is the last disable; the last pair's reads are writes 11 and 12's. */
	if (step[0].sent && step[9].sent && !step[9].ret)
		on_us = ktime_us_delta(step[9].done, step[0].at);
	if (step[10].read)
		dev = FIELD_GET(LANE_ADP_CS_1_ADAPTER_STATE_MASK, step[10].was);
	if (step[11].read)
		host = FIELD_GET(LANE_ADP_CS_1_ADAPTER_STATE_MASK, step[11].was);
	tb_clx_test_steps(on, sizeof(on), step, 0, 5);
	tb_clx_test_steps(off, sizeof(off), step, 6, 11);
	if (ret)
		scnprintf(end, sizeof(end), ", stopped at write %u, CL states cleared where set",
			  stop + 1);
	tb_sw_info(sw, "TEST sv6u4: link %llx:%u <-> %llx:%u CL cycle #%u by %pS: writes 1 to 6, LANE_ADP_CS_1 before -> after (write): %s (macOS, the dock's enumeration after each wake, mxt6 W1 +0.6649 to +0.6678, W2 +0.6451 to +0.6479; its symmetric words, W1: host 0x0822001e -> 0x0822041e, dock 0x4822001e -> 0x4822041e, host -> 0x08221c1e, dock -> 0x48221c1e, then the roles written as read, dock 0x4c221c1e, host 0x10221c1e)\n",
		   tb_route(tb_switch_parent(sw)), down_port, tb_route(sw), up_port, count, caller,
		   on);
	tb_sw_info(sw, "TEST sv6u4: CL cycle #%u (%d%s): writes 7 to 12: %s; CL states on %lld us, write 1 sent to write 10 done (macOS: from each enumeration to its sleep entry; on and off again only at W2, 6.9 ms in mxt6, about 12 ms in mxt6b); adapter states at the last pair: host %u, device router %u (2 CL0, 0 disabled, 1 training, 7 unplugged); firmware lines taken so far: %u of the host's 4 CL writes (macOS sleep entry, mxt6 C1 -0.5928 to -0.5877: host 0x08221c1e -> 0x0822041e, dock -> 0x4822041e, host -> 0x0822001e, dock -> 0x4822001e, then the roles)\n",
		   count, ret, end, off, on_us, host, dev, lines);
}

static void tb_clx_test_skip(struct tb_switch *sw, const char *why)
{
	tb_sw_info(sw, "TEST sv6u4: its link's CL states not cycled: %s\n", why);
}

/**
 * tb_switch_clx_macos_cycle() - Enable a link's CL states and disable them again, as macOS
 * @sw: Device router whose link to its parent router is cycled
 *
 * TEST (T6050, J714s): the writes of tb_clx_macos_steps, in that order and with no wait
 * between them, so the CL states are on only for the time the writes take. Every access to
 * the router's end crosses the link, so a link that does not come back from a CL state fails
 * one of them. The last pair reads both ends after the disable and checks that each lane
 * adapter is still up, with its CL states off. On any failure the CL states are cleared
 * again on each end that still answers, the parent's first, and the cycle's error is
 * returned. The router's @clx is not changed: the link ends with its CL states off. Runs
 * under the domain lock.
 *
 * Return: %0 on success, also for a link that does not support all of CL0s, CL1 and CL2 or
 * with the CL states disabled by the module parameter; negative errno otherwise.
 */
int tb_switch_clx_macos_cycle(struct tb_switch *sw)
{
	struct tb_port *up, *down, *port;
	unsigned int i, state;
	u32 val;
	int ret = 0;

	if (!tb_route(sw))
		return 0;
	if (!clx_enabled) {
		tb_clx_test_skip(sw, "the clx module parameter is off");	/* TEST (sv6u4) */
		return 0;
	}
	up = tb_upstream_port(sw);
	down = tb_switch_downstream_port(sw);
	if (!tb_port_clx_macos_supported(down) || !tb_port_clx_macos_supported(up)) {
		/* TEST (sv6u4) */
		tb_clx_test_skip(sw, "a USB4 port without CL support, or a lane adapter without all of CL0s, CL1 and CL2 (macOS reads all supported on both ends)");
		return 0;
	}

	tb_clx_test_begin(sw);	/* TEST (sv6u4) */
	for (i = 0; i < ARRAY_SIZE(tb_clx_macos_steps); i++) {
		const struct tb_clx_macos_step *st = &tb_clx_macos_steps[i];

		port = st->host ? down : up;
		ret = tb_port_read(port, &val, TB_CFG_PORT, port->cap_phy + LANE_ADP_CS_1, 1);
		if (ret)
			break;
		tb_clx_test_read(i, val);	/* TEST (sv6u4) */
		/* The last role pair: both ends must still be up, with their CL states off. */
		if (i + 2 >= ARRAY_SIZE(tb_clx_macos_steps)) {
			state = FIELD_GET(LANE_ADP_CS_1_ADAPTER_STATE_MASK, val);
			if (state < TB_PORT_UP || state > TB_PORT_CL2)
				ret = -ENOTCONN;
			else if (val & TB_CLX_MACOS_ENABLES)
				ret = -EIO;
			if (ret)
				break;
		}
		if (st->roles && st->host)
			val &= ~LANE_ADP_CS_1_PMS;
		else if (st->roles)
			val |= LANE_ADP_CS_1_PMS;
		else if (st->on)
			val |= st->bits;
		else
			val &= ~st->bits;
		tb_clx_test_send(i, val);	/* TEST (sv6u4) */
		ret = tb_port_write(port, &val, TB_CFG_PORT, port->cap_phy + LANE_ADP_CS_1, 1);
		tb_clx_test_sent(i, ret);	/* TEST (sv6u4) */
		if (ret)
			break;
	}
	if (ret) {
		tb_port_clx_macos_clear(down);
		tb_port_clx_macos_clear(up);
	}
	tb_clx_test_done(sw, ret, i);	/* TEST (sv6u4) */
	return ret;
}

static int tb_switch_mask_clx_objections(struct tb_switch *sw)
{
	int up_port = sw->config.upstream_port_number;
	u32 offset, val[2], mask_obj, unmask_obj;
	int ret, i;

	/* Only Titan Ridge of pre-USB4 devices support CLx states */
	if (!tb_switch_is_titan_ridge(sw))
		return 0;

	if (!tb_route(sw))
		return 0;

	if (!sw->cap_lp)
		return -EINVAL;

	/*
	 * In Titan Ridge there are only 2 dual-lane Thunderbolt ports:
	 * Port A consists of lane adapters 1,2 and
	 * Port B consists of lane adapters 3,4
	 * If upstream port is A, (lanes are 1,2), we mask objections from
	 * port B (lanes 3,4) and unmask objections from Port A and vice-versa.
	 */
	if (up_port == 1) {
		mask_obj = TB_LOW_PWR_C0_PORT_B_MASK;
		unmask_obj = TB_LOW_PWR_C1_PORT_A_MASK;
		offset = TB_LOW_PWR_C1_CL1;
	} else {
		mask_obj = TB_LOW_PWR_C1_PORT_A_MASK;
		unmask_obj = TB_LOW_PWR_C0_PORT_B_MASK;
		offset = TB_LOW_PWR_C3_CL1;
	}

	ret = tb_clx_sw_read(sw, &val, TB_CFG_SWITCH,
			     sw->cap_lp + offset, ARRAY_SIZE(val));
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(val); i++) {
		val[i] |= mask_obj;
		val[i] &= ~unmask_obj;
	}

	return tb_clx_sw_write(sw, &val, TB_CFG_SWITCH,
			       sw->cap_lp + offset, ARRAY_SIZE(val));
}

static bool validate_mask(unsigned int clx)
{
	if (clx & ~TB_CLX_MASK)
		return false;

	/* Previous states need to be enabled */
	if (clx & TB_CL2)
		return (clx & (TB_CL0S | TB_CL1)) == (TB_CL0S | TB_CL1);
	if (clx & TB_CL1)
		return (clx & TB_CL0S) == TB_CL0S;
	return true;
}

/**
 * tb_switch_clx_enable() - Enable CLx on upstream port of specified router
 * @sw: Router to enable CLx for
 * @clx: The CLx state to enable
 *
 * CLx is enabled only if both sides of the link support CLx, and if both sides
 * of the link are not configured as two single lane links and only if the link
 * is not inter-domain link. The complete set of conditions is described in CM
 * Guide 1.0 section 8.1.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_switch_clx_enable(struct tb_switch *sw, unsigned int clx)
{
	bool up_clx_support, down_clx_support;
	struct tb_switch *parent_sw;
	struct tb_port *up, *down;
	unsigned int new_clx;
	int ret;

	if (!clx)
		return 0;

	if (!validate_mask(clx))
		return -EINVAL;

	new_clx = clx & ~sw->clx;
	if (!new_clx)
		return 0;

	parent_sw = tb_switch_parent(sw);
	if (!parent_sw)
		return 0;

	if (!tb_switch_clx_is_supported(parent_sw) ||
	    !tb_switch_clx_is_supported(sw))
		return 0;

	/* Only support CL2 for v2 routers */
	if ((clx & TB_CL2) &&
	    (usb4_switch_version(parent_sw) < 2 ||
	     usb4_switch_version(sw) < 2))
		return -EOPNOTSUPP;

	up = tb_upstream_port(sw);
	down = tb_switch_downstream_port(sw);
	if (!down)
		return -EINVAL;

	up_clx_support = tb_port_clx_supported(up, clx);
	down_clx_support = tb_port_clx_supported(down, clx);

	tb_port_dbg(up, "CLx: %s %ssupported\n", clx_name(clx),
		    up_clx_support ? "" : "not ");
	tb_port_dbg(down, "CLx: %s %ssupported\n", clx_name(clx),
		    down_clx_support ? "" : "not ");

	if (!up_clx_support || !down_clx_support)
		return -EOPNOTSUPP;

	ret = tb_switch_pm_secondary_resolve(sw);
	if (ret)
		return ret;

	ret = tb_port_clx_enable(up, new_clx);
	if (ret)
		return ret;

	ret = tb_port_clx_enable(down, new_clx);
	if (ret) {
		tb_port_clx_disable(up, new_clx);
		return ret;
	}

	ret = tb_switch_mask_clx_objections(sw);
	if (ret) {
		tb_port_clx_disable(up, new_clx);
		tb_port_clx_disable(down, new_clx);
		return ret;
	}

	sw->clx |= new_clx;

	tb_sw_dbg(sw, "CLx: %s enabled\n", clx_name(clx));
	return 0;
}

/**
 * tb_switch_clx_disable() - Disable CLx on upstream port of specified router
 * @sw: Router to disable CLx for
 *
 * Disables all CL states of the given router. Can be called on any
 * router and if the states were not enabled already does nothing.
 *
 * Return: CL states that were disabled or negative errno otherwise.
 */
int tb_switch_clx_disable(struct tb_switch *sw)
{
	unsigned int clx = sw->clx;
	struct tb_port *up, *down;
	int ret;

	if (!tb_switch_clx_is_supported(sw))
		return 0;

	if (!clx)
		return 0;

	if (sw->is_unplugged)
		return clx;

	up = tb_upstream_port(sw);
	down = tb_switch_downstream_port(sw);
	if (!down)
		return -EINVAL;

	ret = tb_port_clx_disable(up, clx);
	if (ret)
		return ret;

	ret = tb_port_clx_disable(down, clx);
	if (ret)
		return ret;

	sw->clx = 0;

	tb_sw_dbg(sw, "CLx: %s disabled\n", clx_name(clx));
	return clx;
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>

struct tb_clx_test_port_regs {
	struct tb_port *port;
	u32 cs0;
	u32 cs1;
	int read_cs1_err;
	int write_cs1_err;
	unsigned int fail_write_on_call;
	unsigned int write_calls;
	unsigned int read_calls;
};

struct tb_clx_test_state {
	struct tb_clx_test_port_regs ports[4];
	unsigned int total_writes;
	unsigned int total_reads;
	bool usb4_supported;
};

static struct tb_clx_test_state *tb_clx_test_ctx;

static struct tb_clx_test_port_regs *
tb_clx_test_find_port(struct tb_port *port)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(tb_clx_test_ctx->ports); i++) {
		if (tb_clx_test_ctx->ports[i].port == port)
			return &tb_clx_test_ctx->ports[i];
	}
	return NULL;
}

static bool tb_clx_test_usb4_supported_stub(struct tb_port *port)
{
	return tb_clx_test_ctx->usb4_supported;
}

static int tb_clx_test_port_read_stub(struct tb_port *port, void *buffer,
				      enum tb_cfg_space space, u32 offset,
				      u32 length)
{
	struct tb_clx_test_port_regs *pr = tb_clx_test_find_port(port);
	u32 val;

	tb_clx_test_ctx->total_reads++;
	if (!pr || space != TB_CFG_PORT || length != 1 || !port->cap_phy)
		return -EINVAL;

	pr->read_calls++;
	if (offset == (u32)(port->cap_phy + LANE_ADP_CS_0)) {
		val = pr->cs0;
	} else if (offset == (u32)(port->cap_phy + LANE_ADP_CS_1)) {
		if (pr->read_cs1_err)
			return pr->read_cs1_err;
		val = pr->cs1;
	} else {
		return -EINVAL;
	}

	memcpy(buffer, &val, sizeof(val));
	return 0;
}

static int tb_clx_test_port_write_stub(struct tb_port *port, const void *buffer,
				       enum tb_cfg_space space, u32 offset,
				       u32 length)
{
	struct tb_clx_test_port_regs *pr = tb_clx_test_find_port(port);
	u32 val;

	tb_clx_test_ctx->total_writes++;
	if (!pr || space != TB_CFG_PORT || length != 1 || !port->cap_phy)
		return -EINVAL;

	if (offset != (u32)(port->cap_phy + LANE_ADP_CS_1))
		return -EINVAL;

	pr->write_calls++;
	if (pr->write_cs1_err &&
	    (!pr->fail_write_on_call ||
	     pr->write_calls == pr->fail_write_on_call))
		return pr->write_cs1_err;

	memcpy(&val, buffer, sizeof(val));
	pr->cs1 = val;
	return 0;
}

static void tb_clx_test_sw_release(struct device *dev)
{
	/* Memory is owned by KUnit. */
}

static void tb_clx_test_sw_put(void *data)
{
	struct tb_switch *sw = data;

	put_device(&sw->dev);
}

static struct tb_switch *tb_clx_test_alloc_switch(struct kunit *test,
						  struct tb *tb, u64 route,
						  struct tb_switch *parent,
						  unsigned int usb4_ver)
{
	struct tb_switch *sw;
	int i, ret;

	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sw);
	device_initialize(&sw->dev);
	sw->dev.release = tb_clx_test_sw_release;
	sw->dev.type = &tb_switch_type;
	if (parent)
		sw->dev.parent = &parent->dev;
	ret = kunit_add_action_or_reset(test, tb_clx_test_sw_put, sw);
	KUNIT_ASSERT_EQ(test, ret, 0);

	sw->tb = tb;
	sw->config.enabled = 1;
	sw->config.route_lo = lower_32_bits(route);
	sw->config.route_hi = upper_32_bits(route);
	sw->config.depth = tb_route_length(route);
	sw->config.upstream_port_number = 1;
	sw->config.max_port_number = 2;
	sw->config.thunderbolt_version =
		FIELD_PREP(USB4_VERSION_MAJOR_MASK, usb4_ver);
	sw->ports = kunit_kcalloc(test, 3, sizeof(*sw->ports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sw->ports);

	for (i = 0; i <= 2; i++) {
		sw->ports[i].sw = sw;
		sw->ports[i].port = i;
		sw->ports[i].cap_phy = 0x40;
		sw->ports[i].cap_usb4 = 0x50;
		sw->ports[i].bonded = true;
	}

	return sw;
}

static void tb_clx_test_setup_pair(struct kunit *test, unsigned int usb4_ver,
				   struct tb_switch **host_out,
				   struct tb_switch **dev_out)
{
	struct device *dev = kunit_device_register(test, "tb_clx_test");
	struct tb_nhi *nhi;
	struct tb *tb;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	nhi = kunit_kzalloc(test, sizeof(*nhi), GFP_KERNEL);
	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nhi);
	KUNIT_ASSERT_NOT_NULL(test, tb);
	nhi->dev = dev;
	tb->nhi = nhi;

	*host_out = tb_clx_test_alloc_switch(test, tb, 0, NULL, usb4_ver);
	*dev_out = tb_clx_test_alloc_switch(test, tb, 1, *host_out, usb4_ver);
}

static void tb_clx_test_validate_mask(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, validate_mask(0));
	KUNIT_EXPECT_TRUE(test, validate_mask(TB_CL0S));
	KUNIT_EXPECT_TRUE(test, validate_mask(TB_CL0S | TB_CL1));
	KUNIT_EXPECT_TRUE(test, validate_mask(TB_CL0S | TB_CL1 | TB_CL2));

	KUNIT_EXPECT_FALSE(test, validate_mask(TB_CL1));
	KUNIT_EXPECT_FALSE(test, validate_mask(TB_CL2));
	KUNIT_EXPECT_FALSE(test, validate_mask(TB_CL0S | TB_CL2));
	KUNIT_EXPECT_FALSE(test, validate_mask(TB_CL1 | TB_CL2));
	KUNIT_EXPECT_FALSE(test, validate_mask(TB_CL0S | BIT(3)));
	KUNIT_EXPECT_FALSE(test, validate_mask(BIT(7)));
}

static void tb_clx_test_port_support_all_vs_any(struct kunit *test)
{
	struct tb_switch *host, *dev_sw;
	struct tb_clx_test_state st = { .usb4_supported = true };
	struct tb_port *up;

	tb_clx_test_setup_pair(test, 1, &host, &dev_sw);
	up = tb_upstream_port(dev_sw);

	st.ports[0].port = up;
	st.ports[0].cs0 = LANE_ADP_CS_0_CL0S_SUPPORT;
	st.ports[0].cs1 = LANE_ADP_CS_1_CL0S_ENABLE;
	tb_clx_test_ctx = &st;

	kunit_activate_static_stub(test, tb_clx_usb4_port_supported,
				   tb_clx_test_usb4_supported_stub);
	kunit_activate_static_stub(test, tb_clx_port_read,
				   tb_clx_test_port_read_stub);

	/* All requested bits must be supported. */
	KUNIT_EXPECT_TRUE(test, tb_port_clx_supported(up, TB_CL0S));
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(up, TB_CL0S | TB_CL1));
	KUNIT_EXPECT_FALSE(test,
			   tb_port_clx_supported(up, TB_CL0S | TB_CL1 | TB_CL2));
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(up, 0));
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(up, TB_CL0S | BIT(4)));

	/* tb_port_clx() still queries hardware when any CL state is supported. */
	KUNIT_EXPECT_EQ(test, tb_port_clx(up), TB_CL0S);
	KUNIT_EXPECT_TRUE(test, tb_port_clx_is_enabled(up, TB_CL0S));
	KUNIT_EXPECT_FALSE(test, tb_port_clx_is_enabled(up, TB_CL1));

	/* Missing cap_phy must return unsupported with no config reads. */
	up->cap_phy = 0;
	st.total_reads = 0;
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(up, TB_CL0S));
	KUNIT_EXPECT_EQ(test, tb_port_clx(up), 0);
	KUNIT_EXPECT_EQ(test, st.total_reads, 0U);

	tb_clx_test_ctx = NULL;
}

static void tb_clx_test_negative_errno_handling(struct kunit *test)
{
	struct tb_switch *host, *dev_sw;
	struct tb_clx_test_state st = { .usb4_supported = true };
	struct tb_port *up, *down;

	tb_clx_test_setup_pair(test, 1, &host, &dev_sw);
	up = tb_upstream_port(dev_sw);
	down = tb_switch_downstream_port(dev_sw);

	st.ports[0].port = up;
	st.ports[0].cs0 = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT;
	st.ports[0].read_cs1_err = -EIO;
	st.ports[1].port = down;
	st.ports[1].cs0 = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT;
	tb_clx_test_ctx = &st;

	kunit_activate_static_stub(test, tb_clx_usb4_port_supported,
				   tb_clx_test_usb4_supported_stub);
	kunit_activate_static_stub(test, tb_clx_port_read,
				   tb_clx_test_port_read_stub);

	/* Negative errno from tb_port_clx() must not look like enabled CLx bits. */
	KUNIT_EXPECT_FALSE(test,
			   tb_port_clx_is_enabled(up, TB_CL0S | TB_CL1 | TB_CL2));
	KUNIT_EXPECT_EQ(test, tb_switch_clx_init(dev_sw), -EIO);
	KUNIT_EXPECT_EQ(test, dev_sw->clx, 0U);

	/* Downstream read error must also propagate without poisoning sw->clx. */
	st.ports[0].read_cs1_err = 0;
	st.ports[0].cs1 = LANE_ADP_CS_1_CL0S_ENABLE;
	st.ports[1].read_cs1_err = -ENODEV;
	KUNIT_EXPECT_EQ(test, tb_switch_clx_init(dev_sw), -ENODEV);
	KUNIT_EXPECT_EQ(test, dev_sw->clx, 0U);

	tb_clx_test_ctx = NULL;
}

static void tb_clx_test_enable_order_and_rollback(struct kunit *test)
{
	struct tb_switch *host, *dev_sw;
	struct tb_clx_test_state st = { .usb4_supported = true };
	struct tb_port *up, *down;

	tb_clx_test_setup_pair(test, 2, &host, &dev_sw);
	up = tb_upstream_port(dev_sw);
	down = tb_switch_downstream_port(dev_sw);

	st.ports[0].port = up;
	st.ports[0].cs0 = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT;
	st.ports[1].port = down;
	st.ports[1].cs0 = LANE_ADP_CS_0_CL0S_SUPPORT;
	tb_clx_test_ctx = &st;

	kunit_activate_static_stub(test, tb_clx_usb4_port_supported,
				   tb_clx_test_usb4_supported_stub);
	kunit_activate_static_stub(test, tb_clx_port_read,
				   tb_clx_test_port_read_stub);
	kunit_activate_static_stub(test, tb_clx_port_write,
				   tb_clx_test_port_write_stub);

	/* Invalid mask rejected with no hardware writes. */
	KUNIT_EXPECT_EQ(test, tb_switch_clx_enable(dev_sw, TB_CL2), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_switch_clx_enable(dev_sw, TB_CL0S | TB_CL2),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, tb_switch_clx_enable(dev_sw, BIT(4)), -EINVAL);
	KUNIT_EXPECT_EQ(test, st.total_writes, 0U);

	/* Unsupported CL1 must fail before touching PM secondary roles. */
	KUNIT_EXPECT_EQ(test, tb_switch_clx_enable(dev_sw, TB_CL0S | TB_CL1),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, st.total_writes, 0U);
	KUNIT_EXPECT_EQ(test, st.ports[0].cs1, 0U);
	KUNIT_EXPECT_EQ(test, st.ports[1].cs1, 0U);

	/*
	 * With CL0s already enabled, failing to enable CL1 on down must roll
	 * back only the newly requested TB_CL1 bit on up and keep CL0s active.
	 */
	st.ports[1].cs0 = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT;
	st.ports[0].cs1 = LANE_ADP_CS_1_CL0S_ENABLE;
	st.ports[1].cs1 = LANE_ADP_CS_1_CL0S_ENABLE;
	dev_sw->clx = TB_CL0S;
	/* Write 1 on down is PMS disable; write 2 is CL1 enable -> fail write 2. */
	st.ports[1].write_cs1_err = -EIO;
	st.ports[1].fail_write_on_call = 2;

	KUNIT_EXPECT_EQ(test, tb_switch_clx_enable(dev_sw, TB_CL0S | TB_CL1),
			-EIO);
	KUNIT_EXPECT_EQ(test, dev_sw->clx, (unsigned int)TB_CL0S);
	KUNIT_EXPECT_TRUE(test, !!(st.ports[0].cs1 & LANE_ADP_CS_1_CL0S_ENABLE));
	KUNIT_EXPECT_FALSE(test, !!(st.ports[0].cs1 & LANE_ADP_CS_1_CL1_ENABLE));

	/* Clearing the error lets CL0s|CL1 enable cleanly. */
	st.ports[1].write_cs1_err = 0;
	KUNIT_EXPECT_EQ(test, tb_switch_clx_enable(dev_sw, TB_CL0S | TB_CL1), 0);
	KUNIT_EXPECT_EQ(test, dev_sw->clx, (unsigned int)(TB_CL0S | TB_CL1));
	KUNIT_EXPECT_TRUE(test, !!(st.ports[0].cs1 & LANE_ADP_CS_1_PMS));
	KUNIT_EXPECT_FALSE(test, !!(st.ports[1].cs1 & LANE_ADP_CS_1_PMS));
	KUNIT_EXPECT_TRUE(test, !!(st.ports[0].cs1 & LANE_ADP_CS_1_CL1_ENABLE));
	KUNIT_EXPECT_TRUE(test, !!(st.ports[1].cs1 & LANE_ADP_CS_1_CL1_ENABLE));

	tb_clx_test_ctx = NULL;
}

static void tb_clx_test_set_caller_sync(struct kunit *test)
{
	unsigned long flags;
	void *saved;

	spin_lock_irqsave(&tb_clx_test_lock, flags);
	saved = tb_clx_test.next_caller;
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);

	tb_clx_test_set_caller(test);

	spin_lock_irqsave(&tb_clx_test_lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, tb_clx_test.next_caller, test);
	tb_clx_test.next_caller = saved;
	spin_unlock_irqrestore(&tb_clx_test_lock, flags);
}

static void tb_clx_test_single_lane_on_dual_port(struct kunit *test)
{
	struct tb_switch *host, *dev_sw;
	struct tb_clx_test_state st = { .usb4_supported = true };
	struct tb_port *up, *down, *down_lane1;

	tb_clx_test_setup_pair(test, 1, &host, &dev_sw);
	up = tb_upstream_port(dev_sw);
	down = tb_switch_downstream_port(dev_sw);
	down_lane1 = &host->ports[2];

	/* Dual-lane host port connected to a single-lane peripheral (unbonded). */
	down->bonded = false;
	down->dual_link_port = down_lane1;
	down_lane1->bonded = false;
	down_lane1->dual_link_port = down;
	down_lane1->link_nr = 1;
	up->bonded = false;
	up->dual_link_port = NULL;

	st.ports[0].port = up;
	st.ports[0].cs0 = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT;
	st.ports[1].port = down;
	st.ports[1].cs0 = LANE_ADP_CS_0_CL0S_SUPPORT | LANE_ADP_CS_0_CL1_SUPPORT;
	st.ports[2].port = down_lane1;
	st.ports[2].cs1 = FIELD_PREP(LANE_ADP_CS_1_ADAPTER_STATE_MASK,
				     TB_PORT_UNPLUGGED);
	tb_clx_test_ctx = &st;

	kunit_activate_static_stub(test, tb_clx_usb4_port_supported,
				   tb_clx_test_usb4_supported_stub);
	kunit_activate_static_stub(test, tb_clx_port_read,
				   tb_clx_test_port_read_stub);
	kunit_activate_static_stub(test, tb_clx_port_write,
				   tb_clx_test_port_write_stub);

	/* Unplugged or disabled Lane 1 is a single-lane link: CLx allowed. */
	KUNIT_EXPECT_TRUE(test, tb_port_clx_supported(down, TB_CL0S | TB_CL1));
	KUNIT_EXPECT_EQ(test, tb_switch_clx_enable(dev_sw, TB_CL0S | TB_CL1), 0);
	KUNIT_EXPECT_EQ(test, dev_sw->clx, (unsigned int)(TB_CL0S | TB_CL1));

	st.ports[2].cs1 = FIELD_PREP(LANE_ADP_CS_1_ADAPTER_STATE_MASK,
				     TB_PORT_DISABLED);
	KUNIT_EXPECT_TRUE(test, tb_port_clx_supported(down, TB_CL0S | TB_CL1));

	/* Active or training Lane 1 means two single-lane links: CLx disallowed. */
	st.ports[2].cs1 = FIELD_PREP(LANE_ADP_CS_1_ADAPTER_STATE_MASK, TB_PORT_UP);
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(down, TB_CL0S));

	st.ports[2].cs1 = FIELD_PREP(LANE_ADP_CS_1_ADAPTER_STATE_MASK,
				     TB_PORT_CONNECTING);
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(down, TB_CL0S));

	st.ports[2].cs1 = FIELD_PREP(LANE_ADP_CS_1_ADAPTER_STATE_MASK, TB_PORT_CL1);
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(down, TB_CL0S));

	/* Unreadable Lane 1 fails closed. */
	st.ports[2].cs1 = FIELD_PREP(LANE_ADP_CS_1_ADAPTER_STATE_MASK,
				     TB_PORT_UNPLUGGED);
	st.ports[2].read_cs1_err = -EIO;
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(down, TB_CL0S));
	st.ports[2].read_cs1_err = 0;

	down_lane1->cap_phy = 0;
	KUNIT_EXPECT_FALSE(test, tb_port_clx_supported(down, TB_CL0S));
	down_lane1->cap_phy = 0x40;

	/* Bonded dual-lane port skips Lane 1 state read and allows CLx. */
	down->bonded = true;
	st.ports[2].read_calls = 0;
	KUNIT_EXPECT_TRUE(test, tb_port_clx_supported(down, TB_CL0S | TB_CL1));
	KUNIT_EXPECT_EQ(test, st.ports[2].read_calls, 0U);

	tb_clx_test_ctx = NULL;
}

static struct kunit_case tb_clx_test_cases[] = {
	KUNIT_CASE(tb_clx_test_validate_mask),
	KUNIT_CASE(tb_clx_test_port_support_all_vs_any),
	KUNIT_CASE(tb_clx_test_negative_errno_handling),
	KUNIT_CASE(tb_clx_test_enable_order_and_rollback),
	KUNIT_CASE(tb_clx_test_set_caller_sync),
	KUNIT_CASE(tb_clx_test_single_lane_on_dual_port),
	{ }
};

static struct kunit_suite tb_clx_test_suite = {
	.name = "thunderbolt_clx",
	.test_cases = tb_clx_test_cases,
};

kunit_test_suite(tb_clx_test_suite);
#endif
