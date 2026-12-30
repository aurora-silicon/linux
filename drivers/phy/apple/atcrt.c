// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Apple Type-C retimer (atcrt) read-only I2C telemetry driver.
 *
 * Binds to the addressed retimer control interface on I2C (apple,atcrt)
 * without taking over PHY, reset, or firmware ownership. Apple Silicon Macs
 * power each retimer dynamically when a cable or partner attaches to its
 * Type-C port, so probe succeeds even when the retimer is powered off and
 * sysfs reads query the device on demand.
 */

#include <kunit/visibility.h>
#include <linux/array_size.h>
#include <linux/ctype.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/lockdep.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>

#include "atcrt.h"

static int apple_atcrt_i2c_read_raw(struct i2c_client *client, u8 reg,
				    u8 *buf, size_t len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	return 0;
}

static bool apple_atcrt_is_offline_err(int err)
{
	return err == -ENXIO || err == -EREMOTEIO || err == -ETIME ||
	       err == -ETIMEDOUT;
}

static int apple_atcrt_read_reg_locked(struct apple_atcrt *atcrt, u8 reg,
				       u8 *buf, size_t len)
{
	u8 raw[1 + ATCRT_MAX_REG_LEN];
	int ret;

	lockdep_assert_held(&atcrt->lock);
	if (!len || len > ATCRT_MAX_REG_LEN)
		return -EINVAL;

	ret = apple_atcrt_i2c_read_raw(atcrt->client, reg, raw, len + 1);
	if (ret)
		return apple_atcrt_is_offline_err(ret) ? -ENXIO : ret;

	if (raw[0] != len)
		return -EPROTO;

	memcpy(buf, raw + 1, len);
	return 0;
}

VISIBLE_IF_KUNIT int apple_atcrt_read_reg(struct apple_atcrt *atcrt, u8 reg,
					  u8 *buf, size_t len)
{
	int ret;

	mutex_lock(&atcrt->lock);
	ret = apple_atcrt_read_reg_locked(atcrt, reg, buf, len);
	mutex_unlock(&atcrt->lock);

	return ret;
}

VISIBLE_IF_KUNIT int apple_atcrt_read_u32(struct apple_atcrt *atcrt, u8 reg,
					  u32 *val)
{
	u8 buf[4];
	int ret;

	ret = apple_atcrt_read_reg(atcrt, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = get_unaligned_le32(buf);
	return 0;
}

VISIBLE_IF_KUNIT int apple_atcrt_read_u64(struct apple_atcrt *atcrt, u8 reg,
					  u64 *val)
{
	u8 buf[8];
	int ret;

	ret = apple_atcrt_read_reg(atcrt, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = get_unaligned_le64(buf);
	return 0;
}

VISIBLE_IF_KUNIT int apple_atcrt_read_string(struct apple_atcrt *atcrt,
					     u8 reg_lo, u8 reg_hi, char *out,
					     size_t out_size)
{
	u8 raw[ATCRT_LEN_FW_VERSION];
	size_t n, i;
	int ret;

	if (out_size < ATCRT_LEN_FW_VERSION + 1)
		return -EINVAL;

	mutex_lock(&atcrt->lock);
	ret = apple_atcrt_read_reg_locked(atcrt, reg_lo, raw,
					  ATCRT_LEN_FW_VERSION_PART);
	if (!ret)
		ret = apple_atcrt_read_reg_locked(atcrt, reg_hi,
						  raw + ATCRT_LEN_FW_VERSION_PART,
						  ATCRT_LEN_FW_VERSION_PART);
	mutex_unlock(&atcrt->lock);
	if (ret)
		return ret;

	n = strnlen(raw, sizeof(raw));
	for (i = 0; i < n; i++) {
		if (!isascii(raw[i]) || !isprint(raw[i]))
			return -EPROTO;
	}

	memcpy(out, raw, n);
	out[n] = '\0';
	return 0;
}

VISIBLE_IF_KUNIT int apple_atcrt_is_online(struct apple_atcrt *atcrt,
					   bool *online)
{
	u64 status;
	int ret;

	ret = apple_atcrt_read_u64(atcrt, ATCRT_REG_PANIC_STATUS, &status);
	if (ret == -ENXIO || ret == -EPROTO) {
		*online = false;
		return 0;
	}
	if (ret)
		return ret;

	*online = true;
	return 0;
}

static ssize_t online_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct apple_atcrt *atcrt = dev_get_drvdata(dev);
	bool online = false;
	int ret;

	ret = apple_atcrt_is_online(atcrt, &online);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", online ? 1 : 0);
}
static DEVICE_ATTR_ADMIN_RO(online);

static ssize_t vendor_id_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct apple_atcrt *atcrt = dev_get_drvdata(dev);
	u32 val;
	int ret;

	ret = apple_atcrt_read_u32(atcrt, ATCRT_REG_VENDOR_ID, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%04x\n", val);
}
static DEVICE_ATTR_ADMIN_RO(vendor_id);

static ssize_t device_id_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct apple_atcrt *atcrt = dev_get_drvdata(dev);
	u32 val;
	int ret;

	ret = apple_atcrt_read_u32(atcrt, ATCRT_REG_DEVICE_ID, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%04x\n", val);
}
static DEVICE_ATTR_ADMIN_RO(device_id);

static ssize_t firmware_version_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct apple_atcrt *atcrt = dev_get_drvdata(dev);
	char ver[ATCRT_LEN_FW_VERSION + 1];
	int ret;

	ret = apple_atcrt_read_string(atcrt, ATCRT_REG_FW_VERSION_LO,
				      ATCRT_REG_FW_VERSION_HI, ver,
				      sizeof(ver));
	if (ret)
		return ret;

	return sysfs_emit(buf, "%s\n", ver);
}
static DEVICE_ATTR_ADMIN_RO(firmware_version);

static ssize_t phy_version_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct apple_atcrt *atcrt = dev_get_drvdata(dev);
	char ver[ATCRT_LEN_FW_VERSION + 1];
	int ret;

	ret = apple_atcrt_read_string(atcrt, ATCRT_REG_PHY_VERSION_LO,
				      ATCRT_REG_PHY_VERSION_HI, ver,
				      sizeof(ver));
	if (ret)
		return ret;

	return sysfs_emit(buf, "%s\n", ver);
}
static DEVICE_ATTR_ADMIN_RO(phy_version);

static ssize_t panic_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct apple_atcrt *atcrt = dev_get_drvdata(dev);
	u64 status;
	int ret;

	ret = apple_atcrt_read_u64(atcrt, ATCRT_REG_PANIC_STATUS, &status);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", (status & ATCRT_PANIC_FLAG) ? 1 : 0);
}
static DEVICE_ATTR_ADMIN_RO(panic);

static ssize_t panic_status_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct apple_atcrt *atcrt = dev_get_drvdata(dev);
	u64 status;
	int ret;

	ret = apple_atcrt_read_u64(atcrt, ATCRT_REG_PANIC_STATUS, &status);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%016llx\n", status);
}
static DEVICE_ATTR_ADMIN_RO(panic_status);

static ssize_t fw_digest_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct apple_atcrt *atcrt = dev_get_drvdata(dev);
	u8 digest[ATCRT_LEN_FW_DIGEST];
	int ret;

	ret = apple_atcrt_read_reg(atcrt, ATCRT_REG_FW_DIGEST, digest,
				   sizeof(digest));
	if (ret)
		return ret;

	return sysfs_emit(buf, "%*phN\n", (int)sizeof(digest), digest);
}
static DEVICE_ATTR_ADMIN_RO(fw_digest);

static struct attribute *apple_atcrt_attrs[] = {
	&dev_attr_online.attr,
	&dev_attr_vendor_id.attr,
	&dev_attr_device_id.attr,
	&dev_attr_firmware_version.attr,
	&dev_attr_phy_version.attr,
	&dev_attr_panic.attr,
	&dev_attr_panic_status.attr,
	&dev_attr_fw_digest.attr,
	NULL,
};
ATTRIBUTE_GROUPS(apple_atcrt);

static int apple_atcrt_probe(struct i2c_client *client)
{
	struct apple_atcrt *atcrt;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	atcrt = devm_kzalloc(&client->dev, sizeof(*atcrt), GFP_KERNEL);
	if (!atcrt)
		return -ENOMEM;

	ret = devm_mutex_init(&client->dev, &atcrt->lock);
	if (ret)
		return ret;

	atcrt->client = client;
	i2c_set_clientdata(client, atcrt);

	/*
	 * Do not issue an I2C transfer at probe time: unplugged Type-C ports
	 * keep their retimer powered off, and i2c-pasemi logs a KERN_ERR NACK
	 * and resets the bus on every NACKed transfer. Telemetry is read on
	 * demand via sysfs instead.
	 */
	return 0;
}

static const struct of_device_id apple_atcrt_of_match[] = {
	{ .compatible = "apple,atcrt" },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_atcrt_of_match);

static const struct i2c_device_id apple_atcrt_id[] = {
	{ "apple-atcrt" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, apple_atcrt_id);

static struct i2c_driver apple_atcrt_driver = {
	.driver = {
		.name = "apple-atcrt",
		.of_match_table = apple_atcrt_of_match,
		.dev_groups = apple_atcrt_groups,
	},
	.probe = apple_atcrt_probe,
	.id_table = apple_atcrt_id,
};
module_i2c_driver(apple_atcrt_driver);

MODULE_AUTHOR("Ben Gubler <git@bgub.dev>");
MODULE_DESCRIPTION("Apple Type-C retimer read-only I2C telemetry driver");
MODULE_LICENSE("Dual MIT/GPL");
