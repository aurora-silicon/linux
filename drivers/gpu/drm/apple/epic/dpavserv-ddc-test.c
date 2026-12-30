// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by dpavservep.c: the DCPAV I2C (DDC) message layout and how the
 * DDC adapter maps I2C transfers onto it.
 */
#include <drm/drm_drv.h>
#include <drm/drm_kunit_helpers.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/kthread.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/sched/task.h>

#include "../connector.h"
#include "../dcp-ddc.h"

/* A DDC/CI "get VCP 0x10" request: 51 82 01 10 ac, as ddcutil writes it. */
static void dpavddc_write_layout(struct kunit *test)
{
	static const u8 data[] = { 0x82, 0x01, 0x10, 0xac };
	u8 *msg = kunit_kzalloc(test, DCPAV_I2C_MSG_MAX, GFP_KERNEL);
	u8 expect[0x84] = {};
	int size;

	KUNIT_ASSERT_NOT_NULL(test, msg);
	memset(msg, 0xa5, DCPAV_I2C_MSG_MAX);
	size = dcpav_i2c_message(msg, false, 0x37, 0x51, data, sizeof(data));
	KUNIT_ASSERT_EQ(test, size, 0x84);
	expect[0x02] = 1;
	expect[0x04] = 0x0a;
	expect[0x08] = 0x44;
	memcpy(expect + 0x0c, "xcpi", 4);
	expect[0x50] = 0x37;
	expect[0x60] = 0x51;
	expect[0x70] = 4;
	memcpy(expect + 0x80, data, sizeof(data));
	KUNIT_EXPECT_MEMEQ(test, msg, expect, sizeof(expect));
}

/* The 12-byte DDC/CI reply read: chip, offset and length slots, no data. */
static void dpavddc_read_layout(struct kunit *test)
{
	u8 *msg = kunit_kzalloc(test, DCPAV_I2C_MSG_MAX, GFP_KERNEL);
	u8 buf[12];
	u8 expect[0x8c] = {};

	KUNIT_ASSERT_NOT_NULL(test, msg);
	memset(msg, 0xa5, DCPAV_I2C_MSG_MAX);
	KUNIT_ASSERT_EQ(test, dcpav_i2c_message(msg, true, 0x37, 0x51, buf, sizeof(buf)),
			0x8c);
	expect[0x02] = 1;
	expect[0x04] = 0x09;
	expect[0x08] = 0x4c;
	memcpy(expect + 0x0c, "xcpi", 4);
	expect[0x40] = 0x37;
	expect[0x50] = 0x51;
	expect[0x60] = 12;
	KUNIT_EXPECT_MEMEQ(test, msg, expect, sizeof(expect));

	/* Bounds: a read needs a length, nothing above 128 bytes, 7-bit chips. */
	KUNIT_EXPECT_EQ(test, dcpav_i2c_message(msg, true, 0x37, 0x51, buf, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_message(msg, false, 0x37, 0x51, buf, 129), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_message(msg, false, 0x80, 0x51, buf, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_message(msg, false, 0x50, 0x00, NULL, 0), 0x80);
}

static void dpavddc_result(struct kunit *test)
{
	static const u8 reply_data[12] = {
		0x6e, 0x88, 0x02, 0x00, 0x10, 0x00, 0x00, 0x64, 0x00, 0x5a, 0x9a, 0x00,
	};
	u8 *reply = kunit_kzalloc(test, DCPAV_I2C_MSG_MAX, GFP_KERNEL);
	u8 out[12] = {};
	int size;

	KUNIT_ASSERT_NOT_NULL(test, reply);
	size = dcpav_i2c_message(reply, true, 0x37, 0x51, out, sizeof(out));
	memcpy(reply + DCPAV_I2C_DATA, reply_data, sizeof(reply_data));
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(0, 0, reply, size, true, out, sizeof(out)), 0);
	KUNIT_EXPECT_MEMEQ(test, out, reply_data, sizeof(out));

	/* Transport errors pass through; a short or foreign reply is -EPROTO. */
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(-ETIMEDOUT, 0, reply, size, true, out, 12),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(0, 0, reply, size - 1, true, out, 12), -EPROTO);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(0, 0, reply, size, false, out, 0), -EPROTO);

	/* The firmware's status: the sink did not answer (0xe0114000 / 0xe0114103). */
	put_unaligned_le32(0xe0114000, reply + DCPAV_I2C_R_STATUS);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(0, 0, reply, size, true, out, 12), -EREMOTEIO);
	put_unaligned_le32(0xe0114103, reply + DCPAV_I2C_R_STATUS);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(0, 0, reply, size, true, out, 12), -EREMOTEIO);
	put_unaligned_le32(0, reply + DCPAV_I2C_R_STATUS);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(0, 1, reply, size, true, out, 12), -EIO);

	/* A write's status sits in the first argument slot. */
	size = dcpav_i2c_message(reply, false, 0x37, 0x51, reply_data, 4);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(0, 0, reply, size, false, NULL, 0), 0);
	put_unaligned_le32(0xe0114000, reply + DCPAV_I2C_W_STATUS);
	KUNIT_EXPECT_EQ(test, dcpav_i2c_result(0, 0, reply, size, false, NULL, 0),
			-EREMOTEIO);
}

static void dpavddc_plan(struct kunit *test)
{
	u8 wbuf[5] = { 0x51, 0x82, 0x01, 0x10, 0xac }, off = 0x80, rbuf[128];
	struct i2c_msg ddcci_w = { .addr = 0x37, .len = 5, .buf = wbuf };
	struct i2c_msg ddcci_r = { .addr = 0x37, .flags = I2C_M_RD, .len = 12, .buf = rbuf };
	struct i2c_msg edid[2] = {
		{ .addr = 0x50, .len = 1, .buf = &off },
		{ .addr = 0x50, .flags = I2C_M_RD, .len = 128, .buf = rbuf },
	};
	struct apple_ddc_xfer x;

	KUNIT_ASSERT_EQ(test, apple_ddc_plan(&ddcci_w, 1, 0, &x), 0);
	KUNIT_EXPECT_FALSE(test, x.read);
	KUNIT_EXPECT_EQ(test, x.chip, 0x37);
	KUNIT_EXPECT_EQ(test, x.offset, 0x51);
	KUNIT_EXPECT_PTR_EQ(test, x.buf, &wbuf[1]);
	KUNIT_EXPECT_EQ(test, x.len, 4);

	KUNIT_ASSERT_EQ(test, apple_ddc_plan(&ddcci_r, 1, 0, &x), 0);
	KUNIT_EXPECT_TRUE(test, x.read);
	KUNIT_EXPECT_EQ(test, x.offset, 0x51);
	KUNIT_EXPECT_EQ(test, x.len, 12);

	KUNIT_ASSERT_EQ(test, apple_ddc_plan(edid, 2, 0, &x), 0);
	KUNIT_EXPECT_TRUE(test, x.read);
	KUNIT_EXPECT_EQ(test, x.chip, 0x50);
	KUNIT_EXPECT_EQ(test, x.offset, 0x80);
	KUNIT_EXPECT_EQ(test, x.len, 128);

	/* i2c-dev's I2C_RDWR marks every buffer DMA-safe: still the same transfers. */
	ddcci_w.flags = I2C_M_DMA_SAFE;
	KUNIT_ASSERT_EQ(test, apple_ddc_plan(&ddcci_w, 1, 0, &x), 0);
	KUNIT_EXPECT_EQ(test, x.len, 4);
	ddcci_w.flags = 0;
	edid[0].flags = I2C_M_DMA_SAFE;
	edid[1].flags = I2C_M_RD | I2C_M_DMA_SAFE;
	KUNIT_ASSERT_EQ(test, apple_ddc_plan(edid, 2, 0, &x), 0);
	KUNIT_EXPECT_TRUE(test, x.read);
	KUNIT_EXPECT_EQ(test, x.offset, 0x80);
	edid[0].flags = 0;
	edid[1].flags = I2C_M_RD;

	/* Never a write into the EDID EEPROM, only its address counter. */
	{
		u8 evil[3] = { 0x00, 0xde, 0xad };
		struct i2c_msg w = { .addr = 0x50, .len = 3, .buf = evil };

		KUNIT_EXPECT_EQ(test, apple_ddc_plan(&w, 1, 0, &x), -EOPNOTSUPP);
		w.flags = I2C_M_DMA_SAFE;
		KUNIT_EXPECT_EQ(test, apple_ddc_plan(&w, 1, 0, &x), -EOPNOTSUPP);
	}

	/* What the service cannot carry. */
	edid[0].addr = 0x30;		/* E-DDC segment pointer */
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(edid, 2, 0, &x), -EOPNOTSUPP);
	edid[0].addr = 0x50;
	edid[1].addr = 0x37;		/* repeated start to another chip */
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(edid, 2, 0, &x), -EOPNOTSUPP);
	edid[1].addr = 0x50;
	edid[1].len = 129;
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(edid, 2, 0, &x), -EOPNOTSUPP);
	/* i2c-dev's separate EDID offset write, then a bare read at the counter. */
	edid[0].addr = 0x50;
	KUNIT_ASSERT_EQ(test, apple_ddc_plan(&edid[0], 1, 0, &x), 0);
	KUNIT_EXPECT_TRUE(test, x.none);
	KUNIT_EXPECT_EQ(test, x.offset, 0x80);
	edid[1].len = 128;
	KUNIT_ASSERT_EQ(test, apple_ddc_plan(&edid[1], 1, 0x80, &x), 0);
	KUNIT_EXPECT_FALSE(test, x.none);
	KUNIT_EXPECT_TRUE(test, x.read);
	KUNIT_EXPECT_EQ(test, x.chip, 0x50);
	KUNIT_EXPECT_EQ(test, x.offset, 0x80);
	KUNIT_EXPECT_EQ(test, x.len, 128);
	/* A DDC/CI write is sent, never taken as an offset. */
	KUNIT_ASSERT_EQ(test, apple_ddc_plan(&ddcci_w, 1, 0x80, &x), 0);
	KUNIT_EXPECT_FALSE(test, x.none);
	/* A bare DDC/CI reply read keeps the host-address offset. */
	KUNIT_ASSERT_EQ(test, apple_ddc_plan(&ddcci_r, 1, 0x80, &x), 0);
	KUNIT_EXPECT_EQ(test, x.offset, 0x51);
	ddcci_r.addr = 0x30;		/* E-DDC segment pointer */
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(&ddcci_r, 1, 0, &x), -EOPNOTSUPP);
	ddcci_w.len = 0;		/* address-only probe */
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(&ddcci_w, 1, 0, &x), -EOPNOTSUPP);
	ddcci_w.len = 5;
	ddcci_w.flags = I2C_M_TEN;
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(&ddcci_w, 1, 0, &x), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(&ddcci_w, 3, 0, &x), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(NULL, 0, 0, &x), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(NULL, 1, 0, &x), -EOPNOTSUPP);
}

struct dpavddc_xfer_stub_state {
	unsigned int calls;
	struct apple_dcp *last_dcp;
	struct platform_device *check_pdev;
	unsigned int refcount_in_call;
};

static struct dpavddc_xfer_stub_state *dpavddc_stub_state;

static int dpavddc_stub_i2c(struct apple_dcp *dcp, bool read, u8 chip, u8 offset,
			    u8 *data, size_t len)
{
	dpavddc_stub_state->calls++;
	dpavddc_stub_state->last_dcp = dcp;
	if (dpavddc_stub_state->check_pdev)
		dpavddc_stub_state->refcount_in_call =
			kref_read(&dpavddc_stub_state->check_pdev->dev.kobj.kref);
	return 0;
}

static void dpavddc_destroy_action(void *data)
{
	apple_ddc_destroy(data);
}

static struct i2c_adapter *dpavddc_setup_adapter(struct kunit *test,
						 struct drm_device **drm_out,
						 struct apple_connector **con_out)
{
	struct device *dev = drm_kunit_helper_alloc_device(test);
	struct drm_device *drm;
	struct apple_connector *con;
	struct i2c_adapter *adap;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	drm = __drm_kunit_helper_alloc_drm_device(test, dev, sizeof(*drm), 0,
						  DRIVER_MODESET);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drm);
	con = kunit_kzalloc(test, sizeof(*con), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, con);

	adap = apple_ddc_create(drm, con, "kunit-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, adap);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dpavddc_destroy_action, adap), 0);

	*drm_out = drm;
	*con_out = con;
	return adap;
}

static void dpavddc_xfer_zero_msgs(struct kunit *test)
{
	struct dpavddc_xfer_stub_state state = {};
	struct drm_device *drm;
	struct apple_connector *con;
	struct i2c_adapter *adap = dpavddc_setup_adapter(test, &drm, &con);

	dpavddc_stub_state = &state;
	kunit_activate_static_stub(test, dcpavserv_i2c, dpavddc_stub_i2c);

	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, NULL, 0), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, NULL, -1), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, state.calls, 0U);
}

static void dpavddc_xfer_null_dcp(struct kunit *test)
{
	struct dpavddc_xfer_stub_state state = {};
	struct drm_device *drm;
	struct apple_connector *con;
	struct i2c_adapter *adap = dpavddc_setup_adapter(test, &drm, &con);
	struct platform_device *pdev;
	u8 rbuf[12] = {};
	struct i2c_msg ddcci_r = { .addr = 0x37, .flags = I2C_M_RD, .len = 12, .buf = rbuf };

	dpavddc_stub_state = &state;
	kunit_activate_static_stub(test, dcpavserv_i2c, dpavddc_stub_i2c);

	/* No routed DCP platform_device. */
	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, &ddcci_r, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, state.calls, 0U);

	/* Routed platform_device whose drvdata has been cleared on teardown. */
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	device_initialize(&pdev->dev);
	platform_set_drvdata(pdev, NULL);
	con->dcp = pdev;

	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, &ddcci_r, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, state.calls, 0U);
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), 1U);
}

static void dpavddc_xfer_drm_unplug(struct kunit *test)
{
	struct dpavddc_xfer_stub_state state = {};
	struct drm_device *drm;
	struct apple_connector *con;
	struct i2c_adapter *adap = dpavddc_setup_adapter(test, &drm, &con);
	struct platform_device *pdev;
	struct apple_dcp *fake_dcp;
	u8 rbuf[12] = {}, off = 0x40;
	struct i2c_msg ddcci_r = { .addr = 0x37, .flags = I2C_M_RD, .len = 12, .buf = rbuf };
	struct i2c_msg edid_off = { .addr = 0x50, .len = 1, .buf = &off };

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	device_initialize(&pdev->dev);
	fake_dcp = kunit_kzalloc(test, sizeof(*fake_dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_dcp);
	platform_set_drvdata(pdev, fake_dcp);
	con->dcp = pdev;

	dpavddc_stub_state = &state;
	kunit_activate_static_stub(test, dcpavserv_i2c, dpavddc_stub_i2c);

	/* While the DRM device is live, transfers reach dcpavserv_i2c(). */
	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, &ddcci_r, 1), 1);
	KUNIT_EXPECT_EQ(test, state.calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, state.last_dcp, fake_dcp);
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), 1U);

	/* Once unplugged, transfers bail with -ENODEV before touching DCP or EDID state. */
	drm_dev_unplug(drm);
	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, &ddcci_r, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, &edid_off, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, state.calls, 1U);
}

static void dpavddc_plan_null_buf(struct kunit *test)
{
	u8 byte = 0x51;
	struct apple_ddc_xfer xfer;
	struct i2c_msg rd_null = { .addr = 0x37, .flags = I2C_M_RD, .len = 12, .buf = NULL };
	struct i2c_msg wr_null = { .addr = 0x37, .len = 4, .buf = NULL };
	struct i2c_msg edid_off_null = { .addr = 0x50, .len = 1, .buf = NULL };
	struct i2c_msg pair_m0_null[2] = {
		{ .addr = 0x50, .len = 1, .buf = NULL },
		{ .addr = 0x50, .flags = I2C_M_RD, .len = 1, .buf = &byte },
	};
	struct i2c_msg pair_m1_null[2] = {
		{ .addr = 0x50, .len = 1, .buf = &byte },
		{ .addr = 0x50, .flags = I2C_M_RD, .len = 8, .buf = NULL },
	};

	KUNIT_EXPECT_EQ(test, apple_ddc_plan(&rd_null, 1, 0, &xfer), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(&wr_null, 1, 0, &xfer), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(&edid_off_null, 1, 0, &xfer), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(pair_m0_null, 2, 0, &xfer), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apple_ddc_plan(pair_m1_null, 2, 0, &xfer), -EOPNOTSUPP);
}

static void dpavddc_clear_stub_state(void *data)
{
	dpavddc_stub_state = NULL;
}

static void dpavddc_xfer_quiescing_and_refcount(struct kunit *test)
{
	struct dpavddc_xfer_stub_state *state;
	struct drm_device *drm;
	struct apple_connector *con;
	struct i2c_adapter *adap = dpavddc_setup_adapter(test, &drm, &con);
	struct platform_device *pdev;
	struct apple_dcp *fake_dcp;
	u8 rbuf[12] = {};
	struct i2c_msg ddcci_r = { .addr = 0x37, .flags = I2C_M_RD, .len = 12, .buf = rbuf };

	state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, state);
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	device_initialize(&pdev->dev);
	fake_dcp = kunit_kzalloc(test, sizeof(*fake_dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_dcp);
	platform_set_drvdata(pdev, fake_dcp);
	con->dcp = pdev;

	state->check_pdev = pdev;
	dpavddc_stub_state = state;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dpavddc_clear_stub_state, NULL),
			0);
	kunit_activate_static_stub(test, dcpavserv_i2c, dpavddc_stub_i2c);

	/* Live DCP: device refcount is held across dcpavserv_i2c() and dropped after. */
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), 1U);
	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, &ddcci_r, 1), 1);
	KUNIT_EXPECT_EQ(test, state->calls, 1U);
	KUNIT_EXPECT_EQ(test, state->refcount_in_call, 2U);
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), 1U);

	/* Quiescing DCP: rejected with -ENODEV without calling dcpavserv_i2c() or leaking ref. */
	WRITE_ONCE(fake_dcp->quiescing, true);
	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, &ddcci_r, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, state->calls, 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), 1U);

	/* Crashed DCP: rejected with -ENODEV without calling dcpavserv_i2c() or leaking ref. */
	WRITE_ONCE(fake_dcp->quiescing, false);
	WRITE_ONCE(fake_dcp->crashed, true);
	KUNIT_EXPECT_EQ(test, adap->algo->xfer(adap, &ddcci_r, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, state->calls, 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&pdev->dev.kobj.kref), 1U);
}

struct dpavddc_afk_stub_state {
	atomic_t v2_calls;
	atomic_t legacy_calls;
	unsigned int last_timeout_ms;
	u32 fw_status;
	struct completion *block_entered;
	struct completion *block_release;
};

static struct dpavddc_afk_stub_state *dpavddc_afk_state;

static void dpavddc_clear_afk_state(void *data)
{
	dpavddc_afk_state = NULL;
}

static int dpavddc_stub_afk_common(bool wire_v2, const void *payload,
				   size_t payload_len, void *output,
				   size_t output_len, u32 *retcode,
				   unsigned int timeout_ms, size_t *out_len)
{
	struct dpavddc_afk_stub_state *state = dpavddc_afk_state;
	struct completion *release;
	size_t copy = min(payload_len, output_len);

	if (wire_v2)
		atomic_inc(&state->v2_calls);
	else
		atomic_inc(&state->legacy_calls);
	WRITE_ONCE(state->last_timeout_ms, timeout_ms);

	/* Block only the first call that asked to pause in firmware. */
	release = xchg(&state->block_release, NULL);
	if (release && state->block_entered) {
		complete(state->block_entered);
		wait_for_completion_timeout(release, msecs_to_jiffies(2000));
	}

	memcpy(output, payload, copy);
	if (state->fw_status && copy >= DCPAV_I2C_HEADER)
		put_unaligned_le32(state->fw_status, output + DCPAV_I2C_R_STATUS);
	if (retcode)
		*retcode = 0;
	if (out_len)
		*out_len = copy;
	return 0;
}

static int dpavddc_stub_afk_v2(struct apple_epic_service *service, u8 type,
			       const void *payload, size_t payload_len,
			       void *output, size_t output_len, u32 *retcode,
			       unsigned int timeout_ms, size_t *received)
{
	return dpavddc_stub_afk_common(true, payload, payload_len, output,
				       output_len, retcode, timeout_ms,
				       received);
}

static int dpavddc_stub_afk_legacy(struct apple_epic_service *service, u8 type,
				   const void *payload, size_t payload_len,
				   void *output, size_t output_len,
				   u32 *retcode, unsigned int timeout_ms,
				   size_t *reply_len)
{
	return dpavddc_stub_afk_common(false, payload, payload_len, output,
				       output_len, retcode, timeout_ms,
				       reply_len);
}

static void dpavddc_i2c_timeout_and_adapter(struct kunit *test)
{
	struct drm_device *drm;
	struct apple_connector *con;
	struct i2c_adapter *adap = dpavddc_setup_adapter(test, &drm, &con);
	struct apple_dcp *dcp;
	struct apple_dcp_afkep *ep;
	struct apple_epic_service *svc;
	struct dpavddc_afk_stub_state *state;
	u8 buf[12] = {};

	KUNIT_EXPECT_EQ(test, adap->timeout, msecs_to_jiffies(DCPAV_I2C_TIMEOUT_MS));

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);
	svc = kunit_kzalloc(test, sizeof(*svc), GFP_KERNEL);
	state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	KUNIT_ASSERT_NOT_NULL(test, svc);
	KUNIT_ASSERT_NOT_NULL(test, state);

	mutex_init(&dcp->dcpavserv.lock);
	init_rwsem(&dcp->dcpavserv.i2c_rwsem);
	spin_lock_init(&svc->lock);
	ep->dcp = dcp;
	svc->ep = ep;
	svc->enabled = true;
	dcp->dcpavserv.service = svc;
	dcp->dcpavserv.enabled = true;
	dcp->dcpavserv.epoch = 1;
	dcp->mode_state.valid = true;

	dpavddc_afk_state = state;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dpavddc_clear_afk_state, NULL),
			0);
	kunit_activate_static_stub(test, afk_send_command_timeout_len,
				   dpavddc_stub_afk_v2);
	kunit_activate_static_stub(test, afk_send_command_with_reply_len_timeout,
				   dpavddc_stub_afk_legacy);

	/* AFKv2: default and smaller hw.afk_timeout_ms use DCPAV_I2C_TIMEOUT_MS. */
	ep->wire_v2 = true;
	dcp->hw.afk_timeout_ms = 0;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, 0x37, 0x51, buf, sizeof(buf)), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->legacy_calls), 0);
	KUNIT_EXPECT_EQ(test, state->last_timeout_ms, DCPAV_I2C_TIMEOUT_MS);

	dcp->hw.afk_timeout_ms = 3000;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, 0x37, 0x51, buf, sizeof(buf)), 0);
	KUNIT_EXPECT_EQ(test, state->last_timeout_ms, DCPAV_I2C_TIMEOUT_MS);

	/* A larger processor timeout is preserved, not shortened. */
	dcp->hw.afk_timeout_ms = 15000;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, 0x37, 0x51, buf, sizeof(buf)), 0);
	KUNIT_EXPECT_EQ(test, state->last_timeout_ms, 15000U);

	/* Unanswered DDC/CI probe status propagates as -EREMOTEIO. */
	dcp->hw.afk_timeout_ms = 0;
	state->fw_status = 0xe0114103;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, 0x37, 0x51, buf, sizeof(buf)),
			-EREMOTEIO);
	KUNIT_EXPECT_EQ(test, state->last_timeout_ms, DCPAV_I2C_TIMEOUT_MS);

	/* Legacy AFK: same timeout floor and status mapping. */
	ep->wire_v2 = false;
	state->fw_status = 0;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, 0x37, 0x51, buf, sizeof(buf)), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->legacy_calls), 1);
	KUNIT_EXPECT_EQ(test, state->last_timeout_ms, DCPAV_I2C_TIMEOUT_MS);

	dcp->hw.afk_timeout_ms = 15000;
	state->fw_status = 0xe0114103;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, 0x37, 0x51, buf, sizeof(buf)),
			-EREMOTEIO);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->legacy_calls), 2);
	KUNIT_EXPECT_EQ(test, state->last_timeout_ms, 15000U);
}

static void dpavddc_setup_dcp_service(struct kunit *test,
				      struct apple_dcp **dcp_out,
				      struct dpavddc_afk_stub_state **state_out)
{
	struct apple_dcp *dcp;
	struct apple_dcp_afkep *ep;
	struct apple_epic_service *svc;
	struct dpavddc_afk_stub_state *state;

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);
	svc = kunit_kzalloc(test, sizeof(*svc), GFP_KERNEL);
	state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	KUNIT_ASSERT_NOT_NULL(test, svc);
	KUNIT_ASSERT_NOT_NULL(test, state);

	mutex_init(&dcp->dcpavserv.lock);
	init_rwsem(&dcp->dcpavserv.i2c_rwsem);
	spin_lock_init(&dcp->mode_state.lock);
	spin_lock_init(&svc->lock);
	ep->dcp = dcp;
	ep->wire_v2 = true;
	svc->ep = ep;
	svc->enabled = true;
	dcp->dcpavserv.service = svc;
	dcp->dcpavserv.enabled = true;
	dcp->dcpavserv.epoch = 1;

	dpavddc_afk_state = state;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dpavddc_clear_afk_state, NULL),
			0);
	kunit_activate_static_stub(test, afk_send_command_timeout_len,
				   dpavddc_stub_afk_v2);

	*dcp_out = dcp;
	*state_out = state;
}

static void dpavddc_i2c_mode_gate(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dpavddc_afk_stub_state *state;
	u8 wdata[4] = { 0x82, 0x01, 0x10, 0xac };
	u8 rbuf[12] = {};

	dpavddc_setup_dcp_service(test, &dcp, &state);

	/* Before the initial mode set completes, DDC/CI returns -EAGAIN without calling AFK. */
	dcp->mode_state.valid = false;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, DCPAV_I2C_DDC_CI_ADDR, 0x51,
					    rbuf, sizeof(rbuf)), -EAGAIN);
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, false, DCPAV_I2C_DDC_CI_ADDR, 0x51,
					    wdata, sizeof(wdata)), -EAGAIN);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 0);

	/* EDID reads (0x50) remain available before a mode is set. */
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, DCPAV_I2C_EDID_ADDR, 0x00,
					    rbuf, sizeof(rbuf)), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 1);

	/* Unplugged port (service disabled) still returns -ENODEV, not -EAGAIN. */
	dcp->dcpavserv.enabled = false;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, DCPAV_I2C_DDC_CI_ADDR, 0x51,
					    rbuf, sizeof(rbuf)), -ENODEV);
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, DCPAV_I2C_EDID_ADDR, 0x00,
					    rbuf, sizeof(rbuf)), -ENODEV);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 1);
	dcp->dcpavserv.enabled = true;

	/* Once the mode is active, DDC/CI proceeds normally. */
	dcp->mode_state.valid = true;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, DCPAV_I2C_DDC_CI_ADDR, 0x51,
					    rbuf, sizeof(rbuf)), 0);
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, false, DCPAV_I2C_DDC_CI_ADDR, 0x51,
					    wdata, sizeof(wdata)), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 3);

	/* Quiescing or crashed DCP rejects both DDC/CI and EDID with -ENODEV. */
	WRITE_ONCE(dcp->quiescing, true);
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, DCPAV_I2C_DDC_CI_ADDR, 0x51,
					    rbuf, sizeof(rbuf)), -ENODEV);
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, DCPAV_I2C_EDID_ADDR, 0x00,
					    rbuf, sizeof(rbuf)), -ENODEV);
	WRITE_ONCE(dcp->quiescing, false);
	WRITE_ONCE(dcp->crashed, true);
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, DCPAV_I2C_DDC_CI_ADDR, 0x51,
					    rbuf, sizeof(rbuf)), -ENODEV);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 3);
}

static struct task_struct *dpavddc_start_kthread(int (*fn)(void *), void *data,
						 const char *name)
{
	struct task_struct *task = kthread_create(fn, data, "%s", name);

	if (IS_ERR(task))
		return task;
	get_task_struct(task);
	wake_up_process(task);
	return task;
}

static void dpavddc_stop_kthread(struct task_struct **taskp)
{
	struct task_struct *task = xchg(taskp, NULL);

	if (task) {
		kthread_stop(task);
		put_task_struct(task);
	}
}

static bool dpavddc_wait_task_blocked(struct task_struct *task)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(2000);

	while (time_before(jiffies, deadline)) {
		if (!task_is_running(task))
			return true;
		usleep_range(1000, 2000);
	}
	return !task_is_running(task);
}

struct dpavddc_i2c_worker {
	struct kunit *test;
	struct apple_dcp *dcp;
	u8 chip;
	struct completion started;
	struct completion done;
	int ret;
};

static int dpavddc_i2c_worker_fn(void *data)
{
	struct dpavddc_i2c_worker *w = data;
	u8 rbuf[12] = {};

	current->kunit_test = w->test;
	complete(&w->started);
	w->ret = dcpavserv_i2c(w->dcp, true, w->chip, 0x51, rbuf, sizeof(rbuf));
	current->kunit_test = NULL;
	complete(&w->done);
	return 0;
}

struct dpavddc_wait_ctx {
	struct apple_dcp *dcp;
	bool write_held;
	struct dpavddc_i2c_worker w_ok;
	struct dpavddc_i2c_worker w_fail;
	struct task_struct *task;
};

static void dpavddc_wait_cleanup(void *data)
{
	struct dpavddc_wait_ctx *ctx = data;

	if (ctx->write_held) {
		dcp_mode_finish(&ctx->dcp->mode_state, false, NULL);
		up_write(&ctx->dcp->dcpavserv.i2c_rwsem);
		ctx->write_held = false;
	}
	dpavddc_stop_kthread(&ctx->task);
}

static void dpavddc_i2c_waits_for_modeset(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dpavddc_afk_stub_state *state;
	struct dpavddc_wait_ctx *ctx;
	struct task_struct *task;

	dpavddc_setup_dcp_service(test, &dcp, &state);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dcp = dcp;
	/* Registered after dpavddc_setup_dcp_service() so LIFO runs before clear_afk_state. */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dpavddc_wait_cleanup, ctx),
			0);

	/*
	 * Simulate an active mode set holding i2c_rwsem for writing: a DDC/CI
	 * probe blocks until the mode set completes, then succeeds once valid.
	 */
	down_write(&dcp->dcpavserv.i2c_rwsem);
	dcp_mode_begin(&dcp->mode_state);
	ctx->write_held = true;

	ctx->w_ok.test = test;
	ctx->w_ok.dcp = dcp;
	ctx->w_ok.chip = DCPAV_I2C_DDC_CI_ADDR;
	init_completion(&ctx->w_ok.started);
	init_completion(&ctx->w_ok.done);
	task = dpavddc_start_kthread(dpavddc_i2c_worker_fn, &ctx->w_ok, "dpavddc-wait-ok");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	ctx->task = task;

	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->w_ok.started,
							  msecs_to_jiffies(2000)), 0UL);
	KUNIT_ASSERT_TRUE(test, dpavddc_wait_task_blocked(ctx->task));
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->w_ok.done));
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 0);

	dcp_mode_finish(&dcp->mode_state, true, NULL);
	up_write(&dcp->dcpavserv.i2c_rwsem);
	ctx->write_held = false;

	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->w_ok.done,
							  msecs_to_jiffies(2000)), 0UL);
	dpavddc_stop_kthread(&ctx->task);
	KUNIT_EXPECT_EQ(test, ctx->w_ok.ret, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 1);

	/* If the mode set fails, a waiting DDC/CI probe wakes and gets -EAGAIN. */
	down_write(&dcp->dcpavserv.i2c_rwsem);
	dcp_mode_begin(&dcp->mode_state);
	ctx->write_held = true;

	ctx->w_fail.test = test;
	ctx->w_fail.dcp = dcp;
	ctx->w_fail.chip = DCPAV_I2C_DDC_CI_ADDR;
	init_completion(&ctx->w_fail.started);
	init_completion(&ctx->w_fail.done);
	task = dpavddc_start_kthread(dpavddc_i2c_worker_fn, &ctx->w_fail, "dpavddc-wait-fail");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	ctx->task = task;

	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->w_fail.started,
							  msecs_to_jiffies(2000)), 0UL);
	KUNIT_ASSERT_TRUE(test, dpavddc_wait_task_blocked(ctx->task));
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->w_fail.done));

	dcp_mode_finish(&dcp->mode_state, false, NULL);
	up_write(&dcp->dcpavserv.i2c_rwsem);
	ctx->write_held = false;

	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->w_fail.done,
							  msecs_to_jiffies(2000)), 0UL);
	dpavddc_stop_kthread(&ctx->task);
	KUNIT_EXPECT_EQ(test, ctx->w_fail.ret, -EAGAIN);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 1);
}

struct dpavddc_modeset_worker {
	struct apple_dcp *dcp;
	struct completion started;
	struct completion acquired;
	struct completion release;
	struct completion done;
};

static int dpavddc_modeset_worker_fn(void *data)
{
	struct dpavddc_modeset_worker *m = data;

	complete(&m->started);
	down_write(&m->dcp->dcpavserv.i2c_rwsem);
	dcp_mode_begin(&m->dcp->mode_state);
	complete(&m->acquired);
	wait_for_completion_timeout(&m->release, msecs_to_jiffies(2000));
	dcp_mode_finish(&m->dcp->mode_state, true, NULL);
	up_write(&m->dcp->dcpavserv.i2c_rwsem);
	complete(&m->done);
	return 0;
}

struct dpavddc_drain_ctx {
	struct dpavddc_i2c_worker first;
	struct dpavddc_i2c_worker second;
	struct dpavddc_modeset_worker ms;
	struct completion afk_entered;
	struct completion afk_release;
	struct task_struct *t1;
	struct task_struct *tm;
	struct task_struct *t2;
};

static void dpavddc_drain_cleanup(void *data)
{
	struct dpavddc_drain_ctx *ctx = data;

	complete_all(&ctx->afk_release);
	complete_all(&ctx->ms.release);
	dpavddc_stop_kthread(&ctx->t1);
	dpavddc_stop_kthread(&ctx->tm);
	dpavddc_stop_kthread(&ctx->t2);
}

static void dpavddc_modeset_drains_inflight_i2c(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dpavddc_afk_stub_state *state;
	struct dpavddc_drain_ctx *ctx;
	struct task_struct *task;

	dpavddc_setup_dcp_service(test, &dcp, &state);
	dcp->mode_state.valid = true;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_completion(&ctx->afk_entered);
	init_completion(&ctx->afk_release);
	init_completion(&ctx->first.started);
	init_completion(&ctx->first.done);
	init_completion(&ctx->second.started);
	init_completion(&ctx->second.done);
	init_completion(&ctx->ms.started);
	init_completion(&ctx->ms.acquired);
	init_completion(&ctx->ms.release);
	init_completion(&ctx->ms.done);
	/* Registered after dpavddc_setup_dcp_service() so LIFO runs before clear_afk_state. */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dpavddc_drain_cleanup, ctx),
			0);

	state->block_entered = &ctx->afk_entered;
	state->block_release = &ctx->afk_release;

	/* Start a first DDC/CI transfer that blocks inside AFK firmware. */
	ctx->first.test = test;
	ctx->first.dcp = dcp;
	ctx->first.chip = DCPAV_I2C_DDC_CI_ADDR;
	task = dpavddc_start_kthread(dpavddc_i2c_worker_fn, &ctx->first, "dpavddc-first");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	ctx->t1 = task;
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->afk_entered,
							  msecs_to_jiffies(2000)), 0UL);

	/* Start a mode set: it must wait for the in-flight transfer to drain. */
	ctx->ms.dcp = dcp;
	task = dpavddc_start_kthread(dpavddc_modeset_worker_fn, &ctx->ms, "dpavddc-modeset");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	ctx->tm = task;
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->ms.started,
							  msecs_to_jiffies(2000)), 0UL);
	KUNIT_ASSERT_TRUE(test, dpavddc_wait_task_blocked(ctx->tm));
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->ms.acquired));

	/* Queue a second DDC/CI transfer behind the waiting mode set. */
	ctx->second.test = test;
	ctx->second.dcp = dcp;
	ctx->second.chip = DCPAV_I2C_DDC_CI_ADDR;
	task = dpavddc_start_kthread(dpavddc_i2c_worker_fn, &ctx->second, "dpavddc-second");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	ctx->t2 = task;
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->second.started,
							  msecs_to_jiffies(2000)), 0UL);
	KUNIT_ASSERT_TRUE(test, dpavddc_wait_task_blocked(ctx->t2));
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->second.done));

	/* Complete the first transfer: the mode set must run before the second transfer. */
	complete(&ctx->afk_release);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->first.done,
							  msecs_to_jiffies(2000)), 0UL);
	dpavddc_stop_kthread(&ctx->t1);
	KUNIT_EXPECT_EQ(test, ctx->first.ret, 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->ms.acquired,
							  msecs_to_jiffies(2000)), 0UL);
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->second.done));
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 1);

	/* Finish the mode set: now the second DDC/CI transfer runs and succeeds. */
	complete(&ctx->ms.release);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->ms.done,
							  msecs_to_jiffies(2000)), 0UL);
	dpavddc_stop_kthread(&ctx->tm);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&ctx->second.done,
							  msecs_to_jiffies(2000)), 0UL);
	dpavddc_stop_kthread(&ctx->t2);
	KUNIT_EXPECT_EQ(test, ctx->second.ret, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&state->v2_calls), 2);
}

static struct kunit_case dpavddc_test_cases[] = {
	KUNIT_CASE(dpavddc_write_layout),
	KUNIT_CASE(dpavddc_read_layout),
	KUNIT_CASE(dpavddc_result),
	KUNIT_CASE(dpavddc_plan),
	KUNIT_CASE(dpavddc_plan_null_buf),
	KUNIT_CASE(dpavddc_xfer_zero_msgs),
	KUNIT_CASE(dpavddc_xfer_null_dcp),
	KUNIT_CASE(dpavddc_xfer_drm_unplug),
	KUNIT_CASE(dpavddc_xfer_quiescing_and_refcount),
	KUNIT_CASE(dpavddc_i2c_timeout_and_adapter),
	KUNIT_CASE(dpavddc_i2c_mode_gate),
	KUNIT_CASE(dpavddc_i2c_waits_for_modeset),
	KUNIT_CASE(dpavddc_modeset_drains_inflight_i2c),
	{}
};

static struct kunit_suite dpavddc_suite = {
	.name = "apple-dcpav-ddc",
	.test_cases = dpavddc_test_cases,
};

kunit_test_suite(dpavddc_suite);
