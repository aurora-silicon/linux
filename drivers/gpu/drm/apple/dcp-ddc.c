// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * The DDC bus of an external display, as an I2C adapter of its connector.
 *
 * The DCP owns the DisplayPort AUX channel and the HDMI DDC lines; the host
 * reaches the sink's DDC through the DCPAV service, one transfer at a time
 * (epic/dpavserv-ddc.h).  That service addresses a transfer as chip, offset
 * and data, so the adapter takes the transfers the DDC users make:
 *
 *  - a write to a chip: its first byte is the offset (0x51, the DDC/CI host
 *    address, for a DDC/CI message), the rest the data;
 *  - a read from 0x37 (DDC/CI reply), with the DDC/CI offset 0x51;
 *  - a one-byte write then a read of the same chip (the EDID at 0x50): a read
 *    at that offset;
 *  - the same as two separate transfers, as i2c-dev read() and write() make
 *    them (ddcutil reads the EDID that way): a one-byte write to 0x50 only
 *    sets the offset, and a read from 0x50 reads there and moves it on, like
 *    the EDID EEPROM's address counter.
 *
 * The connector's pipeline is looked up per transfer: a Type-C port changes
 * pipelines, and an unrouted connector has no DDC.
 */
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include <drm/drm_connector.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>

#include "connector.h"
#include "dcp-ddc.h"
#include "dcp-internal.h"
#include "epic/dpavservep.h"
#include "epic/dpavserv-ddc.h"

#define DDC_CI_HOST_OFFSET	0x51

struct apple_ddc {
	struct i2c_adapter adapter;
	struct drm_device *drm;
	struct apple_connector *connector;
	/* One transfer at a time: the service answers them in order. */
	struct mutex lock;
	/* The EDID EEPROM's address counter (0x50), under @lock. */
	u8 edid_offset;
};

/*
 * The transfer for @msgs, or -EOPNOTSUPP for a combination the service
 * cannot carry (an address-only probe, a repeated start to another chip,
 * more than two messages, a write into the EDID EEPROM, the E-DDC segment
 * pointer: EDID data above 256 bytes is not read over I2C, DRM takes the
 * EDID from the firmware anyway).
 */
int apple_ddc_plan(const struct i2c_msg *msgs, int num, u8 edid_offset,
		   struct apple_ddc_xfer *xfer)
{
	const struct i2c_msg *m;

	/* i2c-dev marks its buffers DMA-safe; no other flag is carried. */
	if (!msgs || num < 1 || num > 2)
		return -EOPNOTSUPP;
	m = &msgs[0];
	if (m->flags & ~(I2C_M_RD | I2C_M_DMA_SAFE))
		return -EOPNOTSUPP;
	if (m->addr != DCPAV_I2C_DDC_CI_ADDR && m->addr != DCPAV_I2C_EDID_ADDR)
		return -EOPNOTSUPP;
	if (num == 2) {
		const struct i2c_msg *r = &msgs[1];

		if ((m->flags & I2C_M_RD) || m->len != 1 || !m->buf ||
		    r->addr != m->addr ||
		    (r->flags & ~I2C_M_DMA_SAFE) != I2C_M_RD || !r->len ||
		    !r->buf || r->len > DCPAV_I2C_MAX_DATA)
			return -EOPNOTSUPP;
		*xfer = (struct apple_ddc_xfer) {
			.read = true, .chip = m->addr, .offset = m->buf[0],
			.buf = r->buf, .len = r->len,
		};
		return 0;
	}
	if (m->flags & I2C_M_RD) {
		/* A DDC/CI reply's offset is the host address, the EDID's the counter. */
		if (!m->len || !m->buf || m->len > DCPAV_I2C_MAX_DATA)
			return -EOPNOTSUPP;
		*xfer = (struct apple_ddc_xfer) {
			.read = true, .chip = m->addr,
			.offset = m->addr == DCPAV_I2C_DDC_CI_ADDR ?
				  DDC_CI_HOST_OFFSET : edid_offset,
			.buf = m->buf, .len = m->len,
		};
		return 0;
	}
	if (!m->len || !m->buf || m->len - 1 > DCPAV_I2C_MAX_DATA)
		return -EOPNOTSUPP;
	if (m->addr == DCPAV_I2C_EDID_ADDR) {
		/*
		 * Only the address counter is written.  Many monitors do not
		 * write-protect the EDID EEPROM; no DDC user writes it.
		 */
		if (m->len != 1)
			return -EOPNOTSUPP;
		*xfer = (struct apple_ddc_xfer) { .none = true, .chip = m->addr,
						  .offset = m->buf[0] };
		return 0;
	}
	*xfer = (struct apple_ddc_xfer) {
		.read = false, .chip = m->addr, .offset = m->buf[0],
		.buf = m->buf + 1, .len = m->len - 1,
	};
	return 0;
}

static int apple_ddc_xfer_locked(struct i2c_adapter *adapter,
				 struct apple_ddc *ddc,
				 struct i2c_msg *msgs, int num)
{
	struct platform_device *pdev;
	struct apple_dcp *dcp;
	struct apple_ddc_xfer xfer;
	int ret;

	ret = apple_ddc_plan(msgs, num, ddc->edid_offset, &xfer);
	if (ret) {
		if (num > 0 && msgs)
			dev_dbg(&adapter->dev, "%d message(s) to %#x not supported\n",
				num, msgs[0].addr);
		else
			dev_dbg(&adapter->dev, "%d message(s) not supported\n", num);
		return ret;
	}
	if (xfer.none) {
		ddc->edid_offset = xfer.offset;
		return num;
	}
	pdev = READ_ONCE(ddc->connector->dcp);
	if (!pdev)
		return -ENODEV;
	get_device(&pdev->dev);
	dcp = platform_get_drvdata(pdev);
	if (!dcp || READ_ONCE(dcp->quiescing) || READ_ONCE(dcp->crashed)) {
		put_device(&pdev->dev);
		return -ENODEV;
	}
	ret = dcpavserv_i2c(dcp, xfer.read, xfer.chip, xfer.offset,
			    xfer.buf, xfer.len);
	put_device(&pdev->dev);
	dev_dbg(&adapter->dev, "%s chip %#x offset %#x len %zu: %d\n",
		xfer.read ? "read" : "write", xfer.chip, xfer.offset, xfer.len, ret);
	if (ret)
		return ret;
	/* The EEPROM's counter moves past what was read. */
	if (xfer.chip == DCPAV_I2C_EDID_ADDR && xfer.read)
		ddc->edid_offset = xfer.offset + xfer.len;
	return num;
}

static int apple_ddc_xfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int num)
{
	struct apple_ddc *ddc = i2c_get_adapdata(adapter);
	int idx, ret;

	if (!drm_dev_enter(ddc->drm, &idx))
		return -ENODEV;

	scoped_guard(mutex, &ddc->lock)
		ret = apple_ddc_xfer_locked(adapter, ddc, msgs, num);

	drm_dev_exit(idx);
	return ret;
}

static u32 apple_ddc_functionality(struct i2c_adapter *adapter)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm apple_ddc_algorithm = {
	.xfer = apple_ddc_xfer,
	.functionality = apple_ddc_functionality,
};

/* Before drm_connector_init_with_ddc(): DRM links the adapter from sysfs. */
struct i2c_adapter *apple_ddc_create(struct drm_device *drm,
				     struct apple_connector *connector,
				     const char *port)
{
	struct apple_ddc *ddc = kzalloc_obj(*ddc);
	int ret;

	if (!ddc)
		return ERR_PTR(-ENOMEM);
	ddc->drm = drm;
	ddc->connector = connector;
	mutex_init(&ddc->lock);
	ddc->adapter.owner = THIS_MODULE;
	ddc->adapter.algo = &apple_ddc_algorithm;
	ddc->adapter.dev.parent = drm->dev;
	/*
	 * Informational for i2c-dev users: the DCPAV call has its own timeout
	 * covering firmware's ~6 s I2C-over-AUX retry window.
	 */
	ddc->adapter.timeout = msecs_to_jiffies(DCPAV_I2C_TIMEOUT_MS);
	ddc->adapter.retries = 0;
	snprintf(ddc->adapter.name, sizeof(ddc->adapter.name), "apple-dcp DDC %s", port);
	i2c_set_adapdata(&ddc->adapter, ddc);
	ret = i2c_add_adapter(&ddc->adapter);
	if (ret) {
		mutex_destroy(&ddc->lock);
		kfree(ddc);
		return ERR_PTR(ret);
	}
	return &ddc->adapter;
}

/* After drm_connector_cleanup(): i2c_del_adapter() waits for its users. */
void apple_ddc_destroy(struct i2c_adapter *adapter)
{
	struct apple_ddc *ddc;

	if (!adapter)
		return;
	ddc = container_of(adapter, struct apple_ddc, adapter);
	i2c_del_adapter(adapter);
	mutex_destroy(&ddc->lock);
	kfree(ddc);
}
