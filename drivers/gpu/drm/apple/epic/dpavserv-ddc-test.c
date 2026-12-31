// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by dpavservep.c: the DCPAV I2C (DDC) message layout and how the
 * DDC adapter maps I2C transfers onto it.
 */
#include <drm/drm_drv.h>
#include <drm/drm_kunit_helpers.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/i2c.h>
#include <linux/platform_device.h>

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
}

struct dpavddc_afk_stub_state {
	unsigned int v2_calls;
	unsigned int legacy_calls;
	unsigned int last_timeout_ms;
	u32 fw_status;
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
	size_t copy = min(payload_len, output_len);

	if (wire_v2)
		state->v2_calls++;
	else
		state->legacy_calls++;
	state->last_timeout_ms = timeout_ms;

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
	spin_lock_init(&svc->lock);
	ep->dcp = dcp;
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
	kunit_activate_static_stub(test, afk_send_command_with_reply_len_timeout,
				   dpavddc_stub_afk_legacy);

	/* AFKv2: default and smaller hw.afk_timeout_ms use DCPAV_I2C_TIMEOUT_MS. */
	ep->wire_v2 = true;
	dcp->hw.afk_timeout_ms = 0;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, 0x37, 0x51, buf, sizeof(buf)), 0);
	KUNIT_EXPECT_EQ(test, state->v2_calls, 1U);
	KUNIT_EXPECT_EQ(test, state->legacy_calls, 0U);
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
	KUNIT_EXPECT_EQ(test, state->legacy_calls, 1U);
	KUNIT_EXPECT_EQ(test, state->last_timeout_ms, DCPAV_I2C_TIMEOUT_MS);

	dcp->hw.afk_timeout_ms = 15000;
	state->fw_status = 0xe0114103;
	KUNIT_EXPECT_EQ(test, dcpavserv_i2c(dcp, true, 0x37, 0x51, buf, sizeof(buf)),
			-EREMOTEIO);
	KUNIT_EXPECT_EQ(test, state->legacy_calls, 2U);
	KUNIT_EXPECT_EQ(test, state->last_timeout_ms, 15000U);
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
	{}
};

static struct kunit_suite dpavddc_suite = {
	.name = "apple-dcpav-ddc",
	.test_cases = dpavddc_test_cases,
};

kunit_test_suite(dpavddc_suite);
