// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt driver - capabilities lookup
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2018, Intel Corporation
 */

#include <linux/bitmap.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <kunit/static_stub.h>

#include "tb.h"

#define CAP_OFFSET_MAX		0xff
#define VSE_CAP_OFFSET_MAX	0xffff
#define TMU_ACCESS_EN		BIT(20)

static int tb_cap_sw_read(struct tb_switch *sw, void *buffer,
			  enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_cap_sw_read, sw, buffer, space,
				   offset, length);
	return tb_sw_read(sw, buffer, space, offset, length);
}

static int tb_cap_sw_write(struct tb_switch *sw, const void *buffer,
			   enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_cap_sw_write, sw, buffer, space,
				   offset, length);
	return tb_sw_write(sw, buffer, space, offset, length);
}

static int tb_cap_port_read(struct tb_port *port, void *buffer,
			    enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_cap_port_read, port, buffer, space,
				   offset, length);
	return tb_port_read(port, buffer, space, offset, length);
}

static int tb_port_enable_tmu(struct tb_port *port, bool enable)
{
	struct tb_switch *sw = port->sw;
	u32 value, offset;
	int ret;

	/*
	 * Legacy devices need to have TMU access enabled before port
	 * space can be fully accessed.
	 */
	if (tb_switch_is_light_ridge(sw))
		offset = 0x26;
	else if (tb_switch_is_eagle_ridge(sw))
		offset = 0x2a;
	else
		return 0;

	ret = tb_cap_sw_read(sw, &value, TB_CFG_SWITCH, offset, 1);
	if (ret)
		return ret;

	if (enable)
		value |= TMU_ACCESS_EN;
	else
		value &= ~TMU_ACCESS_EN;

	return tb_cap_sw_write(sw, &value, TB_CFG_SWITCH, offset, 1);
}

static void tb_port_dummy_read(struct tb_port *port)
{
	/*
	 * When reading from next capability pointer location in port
	 * config space the read data is not cleared on LR. To avoid
	 * reading stale data on next read perform one dummy read after
	 * port capabilities are walked.
	 */
	if (tb_switch_is_light_ridge(port->sw)) {
		u32 dummy;

		tb_cap_port_read(port, &dummy, TB_CFG_PORT, 0, 1);
	}
}

/**
 * tb_port_next_cap() - Return next capability in the linked list
 * @port: Port to find the capability for
 * @offset: Previous capability offset (%0 for start)
 *
 * Finds dword offset of the next capability in port config space
 * capability list. When passed %0 in @offset parameter, first entry
 * will be returned, if it exists.
 *
 * Return:
 * * Double word offset of the first or next capability - On success.
 * * %0 - If no next capability is found.
 * * Negative errno - Another error occurred.
 */
int tb_port_next_cap(struct tb_port *port, unsigned int offset)
{
	struct tb_cap_any header;
	int ret;

	if (!offset) {
		ret = port->config.first_cap_offset;
		return ret >= CAP_OFFSET_MAX ? 0 : ret;
	}

	if (offset >= CAP_OFFSET_MAX)
		return -EINVAL;

	ret = tb_cap_port_read(port, &header, TB_CFG_PORT, offset, 1);
	if (ret)
		return ret;

	ret = header.basic.next;
	if (ret >= CAP_OFFSET_MAX)
		return 0;
	if ((unsigned int)ret == offset)
		return -EIO;

	return ret;
}

static int __tb_port_find_cap(struct tb_port *port, enum tb_port_cap cap)
{
	DECLARE_BITMAP(visited, CAP_OFFSET_MAX);
	int offset = 0;

	bitmap_zero(visited, CAP_OFFSET_MAX);

	while (true) {
		struct tb_cap_any header;
		int ret;

		offset = tb_port_next_cap(port, offset);
		if (offset < 0)
			return offset;
		if (!offset)
			return -ENOENT;
		if (offset >= CAP_OFFSET_MAX ||
		    test_and_set_bit(offset, visited)) {
			tb_port_warn(port,
				     "capability list cycle or invalid offset %#x\n",
				     offset);
			return -EIO;
		}

		ret = tb_cap_port_read(port, &header, TB_CFG_PORT, offset, 1);
		if (ret)
			return ret;

		if (header.basic.cap == cap)
			return offset;
	}
}

/**
 * tb_port_find_cap() - Find port capability
 * @port: Port to find the capability for
 * @cap: Capability to look
 *
 * Return:
 * * Offset to the start of capability - On success.
 * * %-ENOENT - If no such capability was found.
 * * Negative errno - Another error occurred.
 */
int tb_port_find_cap(struct tb_port *port, enum tb_port_cap cap)
{
	int ret;

	ret = tb_port_enable_tmu(port, true);
	if (ret)
		return ret;

	ret = __tb_port_find_cap(port, cap);

	tb_port_dummy_read(port);
	tb_port_enable_tmu(port, false);

	return ret;
}

/**
 * tb_switch_next_cap() - Return next capability in the linked list
 * @sw: Switch to find the capability for
 * @offset: Previous capability offset (%0 for start)
 *
 * Finds dword offset of the next capability in switch config space
 * capability list. When passed %0 in @offset parameter, first entry
 * will be returned, if it exists.
 *
 * Return:
 * * Double word offset of the first or next capability - On success.
 * * %0 - If no next capability is found.
 * * Negative errno - Another error occurred.
 */
int tb_switch_next_cap(struct tb_switch *sw, unsigned int offset)
{
	struct tb_cap_any header;
	int ret;

	if (!offset) {
		ret = sw->config.first_cap_offset;
		return ret >= CAP_OFFSET_MAX ? 0 : ret;
	}

	if (offset >= VSE_CAP_OFFSET_MAX)
		return -EINVAL;

	ret = tb_cap_sw_read(sw, &header, TB_CFG_SWITCH, offset, 2);
	if (ret)
		return ret;

	switch (header.basic.cap) {
	case TB_SWITCH_CAP_TMU:
		ret = header.basic.next;
		break;

	case TB_SWITCH_CAP_VSE:
		if (!header.extended_short.length)
			ret = header.extended_long.next;
		else
			ret = header.extended_short.next;
		break;

	default:
		tb_sw_dbg(sw, "unknown capability %#x at %#x\n",
			  header.basic.cap, offset);
		return -EINVAL;
	}

	if (ret >= VSE_CAP_OFFSET_MAX)
		return 0;
	if ((unsigned int)ret == offset)
		return -EIO;

	return ret;
}

/**
 * tb_switch_find_cap() - Find switch capability
 * @sw: Switch to find the capability for
 * @cap: Capability to look
 *
 * Return:
 * * Offset to the start of capability - On success.
 * * %-ENOENT - If no such capability was found.
 * * Negative errno - Another error occurred.
 */
int tb_switch_find_cap(struct tb_switch *sw, enum tb_switch_cap cap)
{
	unsigned int steps = 0, power = 1, iter;
	int offset = 0, slow = 0;

	for (iter = 0; iter < CAP_OFFSET_MAX; iter++) {
		struct tb_cap_any header;
		int ret;

		offset = tb_switch_next_cap(sw, offset);
		if (offset < 0)
			return offset;
		if (!offset)
			return -ENOENT;
		if (offset == slow) {
			tb_sw_warn(sw, "capability list cycle at %#x\n",
				   offset);
			return -EIO;
		}
		if (steps == power) {
			slow = offset;
			power *= 2;
			steps = 0;
		}
		steps++;

		ret = tb_cap_sw_read(sw, &header, TB_CFG_SWITCH, offset, 1);
		if (ret)
			return ret;

		if (header.basic.cap == cap)
			return offset;
	}

	tb_sw_warn(sw, "capability list exceeded %u entries\n", CAP_OFFSET_MAX);
	return -EIO;
}

/**
 * tb_switch_find_vse_cap() - Find switch vendor specific capability
 * @sw: Switch to find the capability for
 * @vsec: Vendor specific capability to look
 *
 * This function enumerates vendor specific capabilities (VSEC) of a
 * switch and returns offset when capability matching @vsec is found.
 *
 * Return:
 * * Offset of capability - On success.
 * * %-ENOENT - If capability was not found.
 * * Negative errno - Another error occurred.
 */
int tb_switch_find_vse_cap(struct tb_switch *sw, enum tb_switch_vse_cap vsec)
{
	unsigned int steps = 0, power = 1, iter;
	int offset = 0, slow = 0;

	for (iter = 0; iter < CAP_OFFSET_MAX; iter++) {
		struct tb_cap_any header;
		int ret;

		offset = tb_switch_next_cap(sw, offset);
		if (offset < 0)
			return offset;
		if (!offset)
			return -ENOENT;
		if (offset == slow) {
			tb_sw_warn(sw, "capability list cycle at %#x\n",
				   offset);
			return -EIO;
		}
		if (steps == power) {
			slow = offset;
			power *= 2;
			steps = 0;
		}
		steps++;

		ret = tb_cap_sw_read(sw, &header, TB_CFG_SWITCH, offset, 1);
		if (ret)
			return ret;

		if (header.extended_short.cap == TB_SWITCH_CAP_VSE &&
		    header.extended_short.vsec_id == vsec)
			return offset;
	}

	tb_sw_warn(sw, "capability list exceeded %u entries\n", CAP_OFFSET_MAX);
	return -EIO;
}
EXPORT_SYMBOL_FOR_MODULES(tb_switch_find_vse_cap, "thunderbolt_apple");

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>

struct tb_cap_test_reg {
	u32 offset;
	u32 dwords[2];
};

struct tb_cap_test_state {
	const struct tb_cap_test_reg *regs;
	size_t nregs;
	unsigned int read_calls;
	bool saw_zero_read;
	bool synthetic_long_chain;
};

static struct tb_cap_test_state *tb_cap_test_ctx;

static int tb_cap_test_lookup(struct tb_cap_test_state *st, u32 offset,
			      u32 length, void *buffer)
{
	size_t i;

	st->read_calls++;
	if (!offset)
		st->saw_zero_read = true;

	if (st->synthetic_long_chain && offset >= 0x10 && length <= 2) {
		struct tb_cap_any hdr = {};

		hdr.extended_long.cap = TB_SWITCH_CAP_VSE;
		hdr.extended_long.vsec_id = 0x7f;
		hdr.extended_long.next = offset + 2;
		hdr.extended_long.length = 2;
		memcpy(buffer, &hdr, length * sizeof(u32));
		return 0;
	}

	for (i = 0; i < st->nregs; i++) {
		if (st->regs[i].offset == offset) {
			if (length > ARRAY_SIZE(st->regs[i].dwords))
				return -EINVAL;
			memcpy(buffer, st->regs[i].dwords,
			       length * sizeof(u32));
			return 0;
		}
	}

	return -EINVAL;
}

static int tb_cap_test_port_read_stub(struct tb_port *port, void *buffer,
				      enum tb_cfg_space space, u32 offset,
				      u32 length)
{
	if (space != TB_CFG_PORT)
		return -EINVAL;
	return tb_cap_test_lookup(tb_cap_test_ctx, offset, length, buffer);
}

static int tb_cap_test_sw_read_stub(struct tb_switch *sw, void *buffer,
				    enum tb_cfg_space space, u32 offset,
				    u32 length)
{
	if (space != TB_CFG_SWITCH)
		return -EINVAL;
	return tb_cap_test_lookup(tb_cap_test_ctx, offset, length, buffer);
}

static struct tb_switch *tb_cap_test_alloc_switch(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "tb_cap_test");
	struct tb_switch *sw;
	struct tb_nhi *nhi;
	struct tb *tb;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	nhi = kunit_kzalloc(test, sizeof(*nhi), GFP_KERNEL);
	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nhi);
	KUNIT_ASSERT_NOT_NULL(test, tb);
	KUNIT_ASSERT_NOT_NULL(test, sw);

	nhi->dev = dev;
	tb->nhi = nhi;
	sw->tb = tb;
	sw->ports = kunit_kcalloc(test, 2, sizeof(*sw->ports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sw->ports);
	sw->ports[1].sw = sw;
	sw->ports[1].port = 1;

	return sw;
}

static void tb_cap_test_port_zero_offset_and_lookup(struct kunit *test)
{
	/*
	 * CS_0 intentionally has byte 1 == TB_PORT_CAP_ADAP (0x04) to verify
	 * zero-offset termination never inspects CS_0 as a capability header.
	 */
	static const struct tb_cap_test_reg regs[] = {
		{ .offset = 0x00, .dwords = { 0x123404ac, 0 } },
		{ .offset = 0x40, .dwords = { (TB_PORT_CAP_PHY << 8) | 0x50, 0 } },
		{ .offset = 0x50, .dwords = { (TB_PORT_CAP_USB4 << 8) | 0x00, 0 } },
	};
	struct tb_switch *sw = tb_cap_test_alloc_switch(test);
	struct tb_port *port = &sw->ports[1];
	struct tb_cap_test_state st = {
		.regs = regs,
		.nregs = ARRAY_SIZE(regs),
	};

	tb_cap_test_ctx = &st;
	kunit_activate_static_stub(test, tb_cap_port_read,
				   tb_cap_test_port_read_stub);

	/* Empty capability list must not read offset 0. */
	port->config.first_cap_offset = 0;
	KUNIT_EXPECT_EQ(test, tb_port_find_cap(port, TB_PORT_CAP_ADAP), -ENOENT);
	KUNIT_EXPECT_FALSE(test, st.saw_zero_read);
	KUNIT_EXPECT_EQ(test, st.read_calls, 0U);

	/* Normal list lookup and miss must stop before reading offset 0. */
	port->config.first_cap_offset = 0x40;
	KUNIT_EXPECT_EQ(test, tb_port_find_cap(port, TB_PORT_CAP_PHY), 0x40);
	KUNIT_EXPECT_EQ(test, tb_port_find_cap(port, TB_PORT_CAP_USB4), 0x50);
	KUNIT_EXPECT_EQ(test, tb_port_find_cap(port, TB_PORT_CAP_ADAP), -ENOENT);
	KUNIT_EXPECT_FALSE(test, st.saw_zero_read);

	/* Sentinel 0xff first_cap_offset terminates cleanly. */
	port->config.first_cap_offset = CAP_OFFSET_MAX;
	KUNIT_EXPECT_EQ(test, tb_port_next_cap(port, 0), 0);
	KUNIT_EXPECT_EQ(test, tb_port_find_cap(port, TB_PORT_CAP_PHY), -ENOENT);
	KUNIT_EXPECT_EQ(test, tb_port_next_cap(port, CAP_OFFSET_MAX), -EINVAL);

	tb_cap_test_ctx = NULL;
}

static void tb_cap_test_port_cycles(struct kunit *test)
{
	static const struct tb_cap_test_reg self_loop[] = {
		{ .offset = 0x40, .dwords = { (TB_PORT_CAP_PHY << 8) | 0x40, 0 } },
	};
	static const struct tb_cap_test_reg two_cycle[] = {
		{ .offset = 0x40, .dwords = { (TB_PORT_CAP_PHY << 8) | 0x50, 0 } },
		{ .offset = 0x50, .dwords = { (TB_PORT_CAP_TIME1 << 8) | 0x40, 0 } },
	};
	struct tb_switch *sw = tb_cap_test_alloc_switch(test);
	struct tb_port *port = &sw->ports[1];
	struct tb_cap_test_state st = {};

	port->config.first_cap_offset = 0x40;
	tb_cap_test_ctx = &st;
	kunit_activate_static_stub(test, tb_cap_port_read,
				   tb_cap_test_port_read_stub);

	/* Self-loop at 0x40 -> 0x40 fails immediately with -EIO. */
	st.regs = self_loop;
	st.nregs = ARRAY_SIZE(self_loop);
	KUNIT_EXPECT_EQ(test, tb_port_find_cap(port, TB_PORT_CAP_USB4), -EIO);
	KUNIT_EXPECT_LE(test, st.read_calls, 2U);

	/* 2-node cycle 0x40 -> 0x50 -> 0x40 terminates on first revisit. */
	st.regs = two_cycle;
	st.nregs = ARRAY_SIZE(two_cycle);
	st.read_calls = 0;
	KUNIT_EXPECT_EQ(test, tb_port_find_cap(port, TB_PORT_CAP_USB4), -EIO);
	KUNIT_EXPECT_LE(test, st.read_calls, 5U);

	tb_cap_test_ctx = NULL;
}

static void tb_cap_test_switch_zero_offset_apple_vid(struct kunit *test)
{
	/*
	 * Apple router CS_0 has vendor_id 0x05ac: byte 1 is 0x05
	 * (TB_SWITCH_CAP_VSE) and byte 2 is 0x01 (TB_VSE_CAP_PLUG_EVENTS).
	 * Zero-offset termination must prevent matching CS_0.
	 */
	static const struct tb_cap_test_reg regs[] = {
		{ .offset = 0x00, .dwords = { 0x010105ac, 0 } },
		/* TMU at 0x05 -> short VSE (vsec=1, len=4) at 0x40 */
		{ .offset = 0x05, .dwords = { (TB_SWITCH_CAP_TMU << 8) | 0x40, 0 } },
		/* Short VSE at 0x40 -> long VSE (vsec=3, len=0) at 0x80 */
		{ .offset = 0x40, .dwords = { (4U << 24) | (TB_VSE_CAP_PLUG_EVENTS << 16) |
					      (TB_SWITCH_CAP_VSE << 8) | 0x80, 0 } },
		/* Long VSE at 0x80 -> long VSE (vsec=6) at 0x120 */
		{ .offset = 0x80, .dwords = { (TB_VSE_CAP_TIME2 << 16) |
					      (TB_SWITCH_CAP_VSE << 8),
					      (4U << 16) | 0x0120 } },
		/* Long VSE at 0x120 -> end (0xffff) */
		{ .offset = 0x120, .dwords = { (TB_VSE_CAP_LINK_CONTROLLER << 16) |
					       (TB_SWITCH_CAP_VSE << 8),
					       (4U << 16) | VSE_CAP_OFFSET_MAX } },
	};
	static const struct tb_cap_test_reg tmu_only[] = {
		{ .offset = 0x00, .dwords = { 0x010105ac, 0 } },
		{ .offset = 0x05, .dwords = { (TB_SWITCH_CAP_TMU << 8) | 0x00, 0 } },
	};
	struct tb_switch *sw = tb_cap_test_alloc_switch(test);
	struct tb_cap_test_state st = {
		.regs = regs,
		.nregs = ARRAY_SIZE(regs),
	};

	tb_cap_test_ctx = &st;
	kunit_activate_static_stub(test, tb_cap_sw_read,
				   tb_cap_test_sw_read_stub);

	/* first_cap_offset == 0 must not match Apple VID in CS_0. */
	sw->config.first_cap_offset = 0;
	KUNIT_EXPECT_EQ(test, tb_switch_find_cap(sw, TB_SWITCH_CAP_VSE), -ENOENT);
	KUNIT_EXPECT_EQ(test, tb_switch_find_vse_cap(sw, TB_VSE_CAP_PLUG_EVENTS),
			-ENOENT);
	KUNIT_EXPECT_FALSE(test, st.saw_zero_read);
	KUNIT_EXPECT_EQ(test, st.read_calls, 0U);

	/* End-of-list next == 0 must not read CS_0. */
	st.regs = tmu_only;
	st.nregs = ARRAY_SIZE(tmu_only);
	sw->config.first_cap_offset = 0x05;
	KUNIT_EXPECT_EQ(test, tb_switch_find_cap(sw, TB_SWITCH_CAP_VSE), -ENOENT);
	KUNIT_EXPECT_EQ(test, tb_switch_find_vse_cap(sw, TB_VSE_CAP_PLUG_EVENTS),
			-ENOENT);
	KUNIT_EXPECT_FALSE(test, st.saw_zero_read);

	/* Full walk across basic, short VSE, and >0xff long VSE entries. */
	st.regs = regs;
	st.nregs = ARRAY_SIZE(regs);
	KUNIT_EXPECT_EQ(test, tb_switch_find_cap(sw, TB_SWITCH_CAP_TMU), 0x05);
	KUNIT_EXPECT_EQ(test, tb_switch_find_cap(sw, TB_SWITCH_CAP_VSE), 0x40);
	KUNIT_EXPECT_EQ(test, tb_switch_find_vse_cap(sw, TB_VSE_CAP_PLUG_EVENTS),
			0x40);
	KUNIT_EXPECT_EQ(test, tb_switch_find_vse_cap(sw, TB_VSE_CAP_TIME2), 0x80);
	KUNIT_EXPECT_EQ(test,
			tb_switch_find_vse_cap(sw, TB_VSE_CAP_LINK_CONTROLLER),
			0x120);
	KUNIT_EXPECT_EQ(test, tb_switch_find_vse_cap(sw, TB_VSE_CAP_CP_LP),
			-ENOENT);
	KUNIT_EXPECT_FALSE(test, st.saw_zero_read);
	KUNIT_EXPECT_EQ(test, tb_switch_next_cap(sw, VSE_CAP_OFFSET_MAX), -EINVAL);

	tb_cap_test_ctx = NULL;
}

static void tb_cap_test_switch_cycles_and_bound(struct kunit *test)
{
	static const struct tb_cap_test_reg self_loop[] = {
		{ .offset = 0x40, .dwords = { (4U << 24) | (TB_VSE_CAP_PLUG_EVENTS << 16) |
					      (TB_SWITCH_CAP_VSE << 8) | 0x40, 0 } },
	};
	static const struct tb_cap_test_reg two_cycle[] = {
		{ .offset = 0x05, .dwords = { (TB_SWITCH_CAP_TMU << 8) | 0x40, 0 } },
		{ .offset = 0x40, .dwords = { (4U << 24) | (TB_VSE_CAP_PLUG_EVENTS << 16) |
					      (TB_SWITCH_CAP_VSE << 8) | 0x05, 0 } },
	};
	struct tb_switch *sw = tb_cap_test_alloc_switch(test);
	struct tb_cap_test_state st = {};

	tb_cap_test_ctx = &st;
	kunit_activate_static_stub(test, tb_cap_sw_read,
				   tb_cap_test_sw_read_stub);

	/* Self-loop at 0x40 -> 0x40 terminates immediately. */
	sw->config.first_cap_offset = 0x40;
	st.regs = self_loop;
	st.nregs = ARRAY_SIZE(self_loop);
	KUNIT_EXPECT_EQ(test, tb_switch_find_cap(sw, TB_SWITCH_CAP_TMU), -EIO);
	KUNIT_EXPECT_LE(test, st.read_calls, 2U);

	/* 2-node cycle 0x05 -> 0x40 -> 0x05 caught by cycle detector. */
	sw->config.first_cap_offset = 0x05;
	st.regs = two_cycle;
	st.nregs = ARRAY_SIZE(two_cycle);
	st.read_calls = 0;
	KUNIT_EXPECT_EQ(test, tb_switch_find_vse_cap(sw, TB_VSE_CAP_CP_LP), -EIO);
	KUNIT_EXPECT_LE(test, st.read_calls, 8U);

	/* Unbounded non-repeating chain stops at CAP_OFFSET_MAX iterations. */
	sw->config.first_cap_offset = 0x10;
	st.regs = NULL;
	st.nregs = 0;
	st.read_calls = 0;
	st.synthetic_long_chain = true;
	KUNIT_EXPECT_EQ(test, tb_switch_find_vse_cap(sw, TB_VSE_CAP_CP_LP), -EIO);
	KUNIT_EXPECT_EQ(test, st.read_calls, (unsigned int)(CAP_OFFSET_MAX * 2 - 1));

	tb_cap_test_ctx = NULL;
}

static struct kunit_case tb_cap_test_cases[] = {
	KUNIT_CASE(tb_cap_test_port_zero_offset_and_lookup),
	KUNIT_CASE(tb_cap_test_port_cycles),
	KUNIT_CASE(tb_cap_test_switch_zero_offset_apple_vid),
	KUNIT_CASE(tb_cap_test_switch_cycles_and_bound),
	{ }
};

static struct kunit_suite tb_cap_test_suite = {
	.name = "thunderbolt_cap",
	.test_cases = tb_cap_test_cases,
};

kunit_test_suite(tb_cap_test_suite);
#endif
