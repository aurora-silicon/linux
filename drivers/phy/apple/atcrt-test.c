// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the Apple Type-C retimer (atcrt) read-only I2C protocol.
 */

#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/minmax.h>
#include <linux/rtmutex.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "atcrt.h"

struct atcrt_fake_reg {
	bool present;
	u8 reported_len;
	u8 data[ATCRT_MAX_REG_LEN];
};

struct atcrt_fake_bus {
	struct i2c_adapter adapter;
	struct i2c_client client;
	int force_err;
	struct atcrt_fake_reg regs[0x20];
};

static int atcrt_fake_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
			   int num)
{
	struct atcrt_fake_bus *bus = i2c_get_adapdata(adap);
	struct atcrt_fake_reg *r;
	u8 reg;

	if (bus->force_err)
		return bus->force_err;
	if (num != 2 || (msgs[0].flags & I2C_M_RD) || msgs[0].len != 1 ||
	    !(msgs[1].flags & I2C_M_RD) || !msgs[1].len)
		return -EOPNOTSUPP;

	reg = msgs[0].buf[0];
	if (reg >= ARRAY_SIZE(bus->regs) || !bus->regs[reg].present)
		return -ENXIO;

	r = &bus->regs[reg];
	msgs[1].buf[0] = r->reported_len;
	if (msgs[1].len > 1)
		memcpy(msgs[1].buf + 1, r->data,
		       min_t(size_t, msgs[1].len - 1, sizeof(r->data)));

	return num;
}

static u32 atcrt_fake_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm atcrt_fake_algo = {
	.xfer = atcrt_fake_xfer,
	.functionality = atcrt_fake_func,
};

static void atcrt_fake_lock_bus(struct i2c_adapter *adap, unsigned int flags)
{
}

static int atcrt_fake_trylock_bus(struct i2c_adapter *adap, unsigned int flags)
{
	return 1;
}

static void atcrt_fake_unlock_bus(struct i2c_adapter *adap, unsigned int flags)
{
}

static const struct i2c_lock_operations atcrt_fake_lock_ops = {
	.lock_bus = atcrt_fake_lock_bus,
	.trylock_bus = atcrt_fake_trylock_bus,
	.unlock_bus = atcrt_fake_unlock_bus,
};

static void atcrt_fake_set_reg(struct atcrt_fake_bus *bus, u8 reg,
			       u8 reported_len, const void *data, size_t n)
{
	struct atcrt_fake_reg *r = &bus->regs[reg];

	r->present = true;
	r->reported_len = reported_len;
	memset(r->data, 0, sizeof(r->data));
	if (data && n)
		memcpy(r->data, data, min_t(size_t, n, sizeof(r->data)));
}

static void atcrt_init_fake(struct apple_atcrt *atcrt,
			    struct atcrt_fake_bus *bus)
{
	memset(bus, 0, sizeof(*bus));
	memset(atcrt, 0, sizeof(*atcrt));

	bus->adapter.algo = &atcrt_fake_algo;
	bus->adapter.lock_ops = &atcrt_fake_lock_ops;
	rt_mutex_init(&bus->adapter.bus_lock);
	rt_mutex_init(&bus->adapter.mux_lock);
	i2c_set_adapdata(&bus->adapter, bus);

	bus->client.adapter = &bus->adapter;
	bus->client.addr = 0x18;

	atcrt->client = &bus->client;
	mutex_init(&atcrt->lock);
}

static void atcrt_test_ids_and_digest(struct kunit *test)
{
	struct atcrt_fake_bus *bus;
	struct apple_atcrt *atcrt;
	u8 vid_le[4], did_le[4];
	static const u8 digest_in[ATCRT_LEN_FW_DIGEST] = {
		0x83, 0xb9, 0xfe, 0xf7, 0xcd, 0x8f, 0x36, 0x9f,
		0xa9, 0x21, 0x57, 0x38, 0x10, 0x2d, 0x83, 0x14,
	};
	u8 digest_out[ATCRT_LEN_FW_DIGEST];
	u32 vid = 0, did = 0;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	atcrt = kunit_kzalloc(test, sizeof(*atcrt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, atcrt);
	atcrt_init_fake(atcrt, bus);

	put_unaligned_le32(0x05ac, vid_le);
	put_unaligned_le32(0x2200, did_le);
	atcrt_fake_set_reg(bus, ATCRT_REG_VENDOR_ID, 4, vid_le, 4);
	atcrt_fake_set_reg(bus, ATCRT_REG_DEVICE_ID, 4, did_le, 4);
	atcrt_fake_set_reg(bus, ATCRT_REG_FW_DIGEST, sizeof(digest_in),
			   digest_in, sizeof(digest_in));

	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_u32(atcrt, ATCRT_REG_VENDOR_ID, &vid),
			0);
	KUNIT_EXPECT_EQ(test, vid, 0x05acU);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_u32(atcrt, ATCRT_REG_DEVICE_ID, &did),
			0);
	KUNIT_EXPECT_EQ(test, did, 0x2200U);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_reg(atcrt, ATCRT_REG_FW_DIGEST,
					     digest_out, sizeof(digest_out)),
			0);
	KUNIT_EXPECT_MEMEQ(test, digest_out, digest_in, sizeof(digest_in));
}

static void atcrt_test_length_mismatch_rejected(struct kunit *test)
{
	struct atcrt_fake_bus *bus;
	struct apple_atcrt *atcrt;
	u8 payload[4] = { 0xac, 0x05, 0x00, 0x00 };
	u32 val = 0;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	atcrt = kunit_kzalloc(test, sizeof(*atcrt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, atcrt);
	atcrt_init_fake(atcrt, bus);

	atcrt_fake_set_reg(bus, ATCRT_REG_VENDOR_ID, 2, payload, 4);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_u32(atcrt, ATCRT_REG_VENDOR_ID, &val),
			-EPROTO);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_reg(atcrt, ATCRT_REG_VENDOR_ID,
					     payload, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_reg(atcrt, ATCRT_REG_VENDOR_ID,
					     payload, ATCRT_MAX_REG_LEN + 1),
			-EINVAL);
}

static void atcrt_test_version_strings(struct kunit *test)
{
	struct atcrt_fake_bus *bus;
	struct apple_atcrt *atcrt;
	char out[ATCRT_LEN_FW_VERSION + 1];
	u8 lo[ATCRT_LEN_FW_VERSION_PART];
	u8 hi[ATCRT_LEN_FW_VERSION_PART];

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	atcrt = kunit_kzalloc(test, sizeof(*atcrt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, atcrt);
	atcrt_init_fake(atcrt, bus);

	/* Single-half NUL-terminated firmware version. */
	memset(lo, 0, sizeof(lo));
	memset(hi, 0, sizeof(hi));
	strscpy(lo, "AppleRetimerTypeCFirmware-326~12843", sizeof(lo));
	atcrt_fake_set_reg(bus, ATCRT_REG_FW_VERSION_LO, 64, lo, sizeof(lo));
	atcrt_fake_set_reg(bus, ATCRT_REG_FW_VERSION_HI, 64, hi, sizeof(hi));

	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_string(atcrt, ATCRT_REG_FW_VERSION_LO,
						ATCRT_REG_FW_VERSION_HI, out,
						sizeof(out)),
			0);
	KUNIT_EXPECT_STREQ(test, out, "AppleRetimerTypeCFirmware-326~12843");

	/* Multi-half string spanning 0x0f and 0x10. */
	memset(lo, 'A', sizeof(lo));
	memset(hi, 0, sizeof(hi));
	memcpy(hi, "b1", 2);
	atcrt_fake_set_reg(bus, ATCRT_REG_PHY_VERSION_LO, 64, lo, sizeof(lo));
	atcrt_fake_set_reg(bus, ATCRT_REG_PHY_VERSION_HI, 64, hi, sizeof(hi));

	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_string(atcrt, ATCRT_REG_PHY_VERSION_LO,
						ATCRT_REG_PHY_VERSION_HI, out,
						sizeof(out)),
			0);
	KUNIT_EXPECT_EQ(test, strlen(out), (size_t)66);
	KUNIT_EXPECT_EQ(test, out[64], 'b');
	KUNIT_EXPECT_EQ(test, out[65], '1');

	/* Non-printable control bytes and non-ASCII bytes must be rejected. */
	lo[3] = '\x07';
	atcrt_fake_set_reg(bus, ATCRT_REG_PHY_VERSION_LO, 64, lo, sizeof(lo));
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_string(atcrt, ATCRT_REG_PHY_VERSION_LO,
						ATCRT_REG_PHY_VERSION_HI, out,
						sizeof(out)),
			-EPROTO);

	lo[3] = 0xa0;
	atcrt_fake_set_reg(bus, ATCRT_REG_PHY_VERSION_LO, 64, lo, sizeof(lo));
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_string(atcrt, ATCRT_REG_PHY_VERSION_LO,
						ATCRT_REG_PHY_VERSION_HI, out,
						sizeof(out)),
			-EPROTO);
}

static void atcrt_test_online_and_panic(struct kunit *test)
{
	struct atcrt_fake_bus *bus;
	struct apple_atcrt *atcrt;
	u8 status_le[8];
	bool online = true;
	u64 status = 0;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	atcrt = kunit_kzalloc(test, sizeof(*atcrt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, atcrt);
	atcrt_init_fake(atcrt, bus);

	/* Unplugged retimer NACKs with -ENXIO -> online=false without error. */
	bus->force_err = -ENXIO;
	KUNIT_EXPECT_EQ(test, apple_atcrt_is_online(atcrt, &online), 0);
	KUNIT_EXPECT_FALSE(test, online);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_u64(atcrt, ATCRT_REG_PANIC_STATUS,
					     &status),
			-ENXIO);

	/* i2c-pasemi timeout (-ETIME) maps to offline / -ENXIO. */
	bus->force_err = -ETIME;
	online = true;
	KUNIT_EXPECT_EQ(test, apple_atcrt_is_online(atcrt, &online), 0);
	KUNIT_EXPECT_FALSE(test, online);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_u64(atcrt, ATCRT_REG_PANIC_STATUS,
					     &status),
			-ENXIO);

	/* Transient bus contention (-EAGAIN) and bus errors propagate. */
	bus->force_err = -EAGAIN;
	KUNIT_EXPECT_EQ(test, apple_atcrt_is_online(atcrt, &online), -EAGAIN);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_u64(atcrt, ATCRT_REG_PANIC_STATUS,
					     &status),
			-EAGAIN);
	bus->force_err = -EIO;
	KUNIT_EXPECT_EQ(test, apple_atcrt_is_online(atcrt, &online), -EIO);

	/* Online retimer with panic clear (0x28). */
	bus->force_err = 0;
	put_unaligned_le64(0x28, status_le);
	atcrt_fake_set_reg(bus, ATCRT_REG_PANIC_STATUS, 8, status_le, 8);
	KUNIT_EXPECT_EQ(test, apple_atcrt_is_online(atcrt, &online), 0);
	KUNIT_EXPECT_TRUE(test, online);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_u64(atcrt, ATCRT_REG_PANIC_STATUS,
					     &status),
			0);
	KUNIT_EXPECT_EQ(test, status, 0x28ULL);
	KUNIT_EXPECT_EQ(test, status & ATCRT_PANIC_FLAG, 0ULL);

	/* Online retimer with panic bit asserted. */
	put_unaligned_le64(0x0000004200000029ULL, status_le);
	atcrt_fake_set_reg(bus, ATCRT_REG_PANIC_STATUS, 8, status_le, 8);
	KUNIT_EXPECT_EQ(test,
			apple_atcrt_read_u64(atcrt, ATCRT_REG_PANIC_STATUS,
					     &status),
			0);
	KUNIT_EXPECT_NE(test, status & ATCRT_PANIC_FLAG, 0ULL);

	/* Wrong length byte reported for 0x11 -> online=false. */
	atcrt_fake_set_reg(bus, ATCRT_REG_PANIC_STATUS, 0, status_le, 8);
	KUNIT_EXPECT_EQ(test, apple_atcrt_is_online(atcrt, &online), 0);
	KUNIT_EXPECT_FALSE(test, online);
}

static struct kunit_case apple_atcrt_test_cases[] = {
	KUNIT_CASE(atcrt_test_ids_and_digest),
	KUNIT_CASE(atcrt_test_length_mismatch_rejected),
	KUNIT_CASE(atcrt_test_version_strings),
	KUNIT_CASE(atcrt_test_online_and_panic),
	{ }
};

static struct kunit_suite apple_atcrt_test_suite = {
	.name = "apple-atcrt",
	.test_cases = apple_atcrt_test_cases,
};

kunit_test_suite(apple_atcrt_test_suite);
