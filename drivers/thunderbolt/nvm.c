// SPDX-License-Identifier: GPL-2.0
/*
 * NVM helpers
 *
 * Copyright (C) 2020, Intel Corporation
 * Author: Mika Westerberg <mika.westerberg@linux.intel.com>
 */

#include <linux/idr.h>
#include <linux/math.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "tb.h"

#define NVM_MIN_SIZE		SZ_32K
#define NVM_MAX_SIZE		SZ_1M
#define NVM_DATA_DWORDS		16

/* Intel specific NVM offsets */
#define INTEL_NVM_DEVID			0x05
#define INTEL_NVM_VERSION		0x08
#define INTEL_NVM_CSS			0x10
#define INTEL_NVM_FLASH_SIZE		0x45

/* ASMedia specific NVM offsets */
#define ASMEDIA_NVM_DATE		0x1c
#define ASMEDIA_NVM_VERSION		0x28

static DEFINE_IDA(nvm_ida);

/**
 * struct tb_nvm_vendor_ops - Vendor specific NVM operations
 * @read_version: Reads out NVM version from the flash
 * @validate: Validates the NVM image before update (optional)
 * @write_headers: Writes headers before the rest of the image (optional)
 */
struct tb_nvm_vendor_ops {
	int (*read_version)(struct tb_nvm *nvm);
	int (*validate)(struct tb_nvm *nvm);
	int (*write_headers)(struct tb_nvm *nvm);
};

/**
 * struct tb_nvm_vendor - Vendor to &struct tb_nvm_vendor_ops mapping
 * @vendor: Vendor ID
 * @vops: Vendor specific NVM operations
 *
 * Maps vendor ID to NVM vendor operations. If there is no mapping then
 * NVM firmware upgrade is disabled for the device.
 */
struct tb_nvm_vendor {
	u16 vendor;
	const struct tb_nvm_vendor_ops *vops;
};

static int intel_switch_nvm_version(struct tb_nvm *nvm)
{
	struct tb_switch *sw = tb_to_switch(nvm->dev);
	u32 val, nvm_size, hdr_size;
	int ret;

	/*
	 * If the switch is in safe-mode the only accessible portion of
	 * the NVM is the non-active one where userspace is expected to
	 * write new functional NVM.
	 */
	if (sw->safe_mode)
		return 0;

	ret = tb_switch_nvm_read(sw, INTEL_NVM_FLASH_SIZE, &val, sizeof(val));
	if (ret)
		return ret;

	hdr_size = sw->generation < 3 ? SZ_8K : SZ_16K;
	nvm_size = (SZ_1M << (val & 7)) / 8;
	nvm_size = (nvm_size - hdr_size) / 2;

	ret = tb_switch_nvm_read(sw, INTEL_NVM_VERSION, &val, sizeof(val));
	if (ret)
		return ret;

	nvm->major = (val >> 16) & 0xff;
	nvm->minor = (val >> 8) & 0xff;
	nvm->active_size = nvm_size;

	return 0;
}

static int intel_switch_nvm_validate(struct tb_nvm *nvm)
{
	struct tb_switch *sw = tb_to_switch(nvm->dev);
	unsigned int image_size, hdr_size;
	u16 ds_size, device_id;
	u8 *buf = nvm->buf;

	image_size = nvm->buf_data_size;

	/*
	 * FARB pointer must point inside the image and must at least
	 * contain parts of the digital section we will be reading here.
	 */
	hdr_size = (*(u32 *)buf) & 0xffffff;
	if (hdr_size + INTEL_NVM_DEVID + 2 >= image_size)
		return -EINVAL;

	/* Digital section start should be aligned to 4k page */
	if (!IS_ALIGNED(hdr_size, SZ_4K))
		return -EINVAL;

	/*
	 * Read digital section size and check that it also fits inside
	 * the image.
	 */
	ds_size = *(u16 *)(buf + hdr_size);
	if (ds_size >= image_size)
		return -EINVAL;

	if (sw->safe_mode)
		return 0;

	/*
	 * Make sure the device ID in the image matches the one
	 * we read from the switch config space.
	 */
	device_id = *(u16 *)(buf + hdr_size + INTEL_NVM_DEVID);
	if (device_id != sw->config.device_id)
		return -EINVAL;

	/* Skip headers in the image */
	nvm->buf_data_start = buf + hdr_size;
	nvm->buf_data_size = image_size - hdr_size;

	return 0;
}

static int intel_switch_nvm_write_headers(struct tb_nvm *nvm)
{
	struct tb_switch *sw = tb_to_switch(nvm->dev);

	if (sw->generation < 3) {
		int ret;

		/* Write CSS headers first */
		ret = dma_port_flash_write(sw->dma_port,
			DMA_PORT_CSS_ADDRESS, nvm->buf + INTEL_NVM_CSS,
			DMA_PORT_CSS_MAX_SIZE);
		if (ret)
			return ret;
	}

	return 0;
}

static const struct tb_nvm_vendor_ops intel_switch_nvm_ops = {
	.read_version = intel_switch_nvm_version,
	.validate = intel_switch_nvm_validate,
	.write_headers = intel_switch_nvm_write_headers,
};

static int asmedia_switch_nvm_version(struct tb_nvm *nvm)
{
	struct tb_switch *sw = tb_to_switch(nvm->dev);
	u32 val;
	int ret;

	ret = tb_switch_nvm_read(sw, ASMEDIA_NVM_VERSION, &val, sizeof(val));
	if (ret)
		return ret;

	nvm->major = (val << 16) & 0xff0000;
	nvm->major |= val & 0x00ff00;
	nvm->major |= (val >> 16) & 0x0000ff;

	ret = tb_switch_nvm_read(sw, ASMEDIA_NVM_DATE, &val, sizeof(val));
	if (ret)
		return ret;

	nvm->minor = (val << 16) & 0xff0000;
	nvm->minor |= val & 0x00ff00;
	nvm->minor |= (val >> 16) & 0x0000ff;

	/* ASMedia NVM size is fixed to 512k */
	nvm->active_size = SZ_512K;

	return 0;
}

static const struct tb_nvm_vendor_ops asmedia_switch_nvm_ops = {
	.read_version = asmedia_switch_nvm_version,
};

/* Router vendor NVM support table */
static const struct tb_nvm_vendor switch_nvm_vendors[] = {
	{ 0x174c, &asmedia_switch_nvm_ops },
	{ PCI_VENDOR_ID_INTEL, &intel_switch_nvm_ops },
	{ 0x8087, &intel_switch_nvm_ops },
};

static int intel_retimer_nvm_version(struct tb_nvm *nvm)
{
	struct tb_retimer *rt = tb_to_retimer(nvm->dev);
	u32 val, nvm_size;
	int ret;

	ret = tb_retimer_nvm_read(rt, INTEL_NVM_VERSION, &val, sizeof(val));
	if (ret)
		return ret;

	nvm->major = (val >> 16) & 0xff;
	nvm->minor = (val >> 8) & 0xff;

	ret = tb_retimer_nvm_read(rt, INTEL_NVM_FLASH_SIZE, &val, sizeof(val));
	if (ret)
		return ret;

	nvm_size = (SZ_1M << (val & 7)) / 8;
	nvm_size = (nvm_size - SZ_16K) / 2;
	nvm->active_size = nvm_size;

	return 0;
}

static int intel_retimer_nvm_validate(struct tb_nvm *nvm)
{
	struct tb_retimer *rt = tb_to_retimer(nvm->dev);
	unsigned int image_size, hdr_size;
	u8 *buf = nvm->buf;
	u16 ds_size, device;

	image_size = nvm->buf_data_size;

	/*
	 * FARB pointer must point inside the image and must at least
	 * contain parts of the digital section we will be reading here.
	 */
	hdr_size = (*(u32 *)buf) & 0xffffff;
	if (hdr_size + INTEL_NVM_DEVID + 2 >= image_size)
		return -EINVAL;

	/* Digital section start should be aligned to 4k page */
	if (!IS_ALIGNED(hdr_size, SZ_4K))
		return -EINVAL;

	/*
	 * Read digital section size and check that it also fits inside
	 * the image.
	 */
	ds_size = *(u16 *)(buf + hdr_size);
	if (ds_size >= image_size)
		return -EINVAL;

	/*
	 * Make sure the device ID in the image matches the retimer
	 * hardware.
	 */
	device = *(u16 *)(buf + hdr_size + INTEL_NVM_DEVID);
	if (device != rt->device)
		return -EINVAL;

	/* Skip headers in the image */
	nvm->buf_data_start = buf + hdr_size;
	nvm->buf_data_size = image_size - hdr_size;

	return 0;
}

static const struct tb_nvm_vendor_ops intel_retimer_nvm_ops = {
	.read_version = intel_retimer_nvm_version,
	.validate = intel_retimer_nvm_validate,
};

/* Retimer vendor NVM support table */
static const struct tb_nvm_vendor retimer_nvm_vendors[] = {
	{ 0x8087, &intel_retimer_nvm_ops },
};

/**
 * tb_nvm_alloc() - Allocate new NVM structure
 * @dev: Device owning the NVM
 *
 * Allocates new NVM structure with unique @id and returns it.
 *
 * Return:
 * * Pointer to &struct tb_nvm - On success.
 * * %-EOPNOTSUPP - If the NVM format of the @dev is not known by the
 *   kernel.
 * * %ERR_PTR - In case of failure.
 */
struct tb_nvm *tb_nvm_alloc(struct device *dev)
{
	const struct tb_nvm_vendor_ops *vops = NULL;
	struct tb_nvm *nvm;
	int ret, i;

	if (tb_is_switch(dev)) {
		const struct tb_switch *sw = tb_to_switch(dev);

		for (i = 0; i < ARRAY_SIZE(switch_nvm_vendors); i++) {
			const struct tb_nvm_vendor *v = &switch_nvm_vendors[i];

			if (v->vendor == sw->config.vendor_id) {
				vops = v->vops;
				break;
			}
		}

		if (!vops) {
			tb_sw_dbg(sw, "router NVM format of vendor %#x unknown\n",
				  sw->config.vendor_id);
			return ERR_PTR(-EOPNOTSUPP);
		}
	} else if (tb_is_retimer(dev)) {
		const struct tb_retimer *rt = tb_to_retimer(dev);

		for (i = 0; i < ARRAY_SIZE(retimer_nvm_vendors); i++) {
			const struct tb_nvm_vendor *v = &retimer_nvm_vendors[i];

			if (v->vendor == rt->vendor) {
				vops = v->vops;
				break;
			}
		}

		if (!vops) {
			dev_dbg(dev, "retimer NVM format of vendor %#x unknown\n",
				rt->vendor);
			return ERR_PTR(-EOPNOTSUPP);
		}
	} else {
		return ERR_PTR(-EOPNOTSUPP);
	}

	nvm = kzalloc_obj(*nvm);
	if (!nvm)
		return ERR_PTR(-ENOMEM);

	ret = ida_alloc(&nvm_ida, GFP_KERNEL);
	if (ret < 0) {
		kfree(nvm);
		return ERR_PTR(ret);
	}

	nvm->id = ret;
	nvm->dev = dev;
	nvm->vops = vops;

	return nvm;
}

/**
 * tb_nvm_read_version() - Read and populate NVM version
 * @nvm: NVM structure
 *
 * Uses vendor specific means to read and fill out the existing
 * active NVM version.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_nvm_read_version(struct tb_nvm *nvm)
{
	const struct tb_nvm_vendor_ops *vops = nvm->vops;

	if (vops && vops->read_version)
		return vops->read_version(nvm);

	return -EOPNOTSUPP;
}

/**
 * tb_nvm_validate() - Validate new NVM image
 * @nvm: NVM structure
 *
 * Runs vendor specific validation over the new NVM image. As a
 * side effect, updates @nvm->buf_data_start and @nvm->buf_data_size
 * fields to match the actual data to be written to the NVM.
 *
 * Return: %0 on successful validation, negative errno otherwise.
 */
int tb_nvm_validate(struct tb_nvm *nvm)
{
	const struct tb_nvm_vendor_ops *vops = nvm->vops;
	unsigned int image_size;
	u8 *buf = nvm->buf;
	int ret;

	if (!buf)
		return -EINVAL;
	if (!vops)
		return -EOPNOTSUPP;

	/*
	 * Restore full image size if validation is retried after a previous
	 * validate() call shifted buf_data_start past image headers.
	 */
	if (nvm->buf_data_start) {
		size_t skipped;

		if (nvm->buf_data_start < nvm->buf)
			return -EINVAL;
		skipped = (u8 *)nvm->buf_data_start - buf;
		if (skipped > NVM_MAX_SIZE ||
		    nvm->buf_data_size > NVM_MAX_SIZE - skipped)
			return -EINVAL;
		nvm->buf_data_size += skipped;
		nvm->buf_data_start = NULL;
	}

	/* Just do basic image size checks */
	image_size = nvm->buf_data_size;
	if (image_size < NVM_MIN_SIZE || image_size > NVM_MAX_SIZE)
		return -EINVAL;

	/*
	 * Set the default data start in the buffer. The validate method
	 * below can change this if needed.
	 */
	nvm->buf_data_start = buf;

	ret = vops->validate ? vops->validate(nvm) : 0;
	if (ret)
		nvm->buf_data_start = NULL;
	return ret;
}

/**
 * tb_nvm_write_headers() - Write headers before the rest of the image
 * @nvm: NVM structure
 *
 * If the vendor NVM format requires writing headers before the rest of
 * the image, this function does that. Can be called even if the device
 * does not need this.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_nvm_write_headers(struct tb_nvm *nvm)
{
	const struct tb_nvm_vendor_ops *vops = nvm->vops;

	return vops->write_headers ? vops->write_headers(nvm) : 0;
}

/**
 * tb_nvm_add_active() - Adds active NVMem device to NVM
 * @nvm: NVM structure
 * @reg_read: Pointer to the function to read the NVM (passed directly to the
 *	      NVMem device)
 *
 * Registers new active NVmem device for @nvm. The @reg_read is called
 * directly from NVMem so it must handle possible concurrent access if
 * needed. The first parameter passed to @reg_read is @nvm structure.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_nvm_add_active(struct tb_nvm *nvm, nvmem_reg_read_t reg_read)
{
	struct nvmem_config config;
	struct nvmem_device *nvmem;

	memset(&config, 0, sizeof(config));

	config.name = "nvm_active";
	config.reg_read = reg_read;
	config.read_only = true;
	config.id = nvm->id;
	config.stride = 4;
	config.word_size = 4;
	config.size = nvm->active_size;
	config.dev = nvm->dev;
	config.owner = THIS_MODULE;
	config.priv = nvm;

	nvmem = nvmem_register(&config);
	if (IS_ERR(nvmem))
		return PTR_ERR(nvmem);

	nvm->active = nvmem;
	return 0;
}

/**
 * tb_nvm_write_buf() - Write data to @nvm buffer
 * @nvm: NVM structure
 * @offset: Offset where to write the data
 * @val: Data buffer to write
 * @bytes: Number of bytes to write
 *
 * Helper function to cache the new NVM image before it is actually
 * written to the flash. Copies @bytes from @val to @nvm->buf starting
 * from @offset.
 *
 * Return:
 * * %0 - On success.
 * * %-ENOMEM - If buffer allocation failed.
 * * Negative errno - Another error occurred.
 */
int tb_nvm_write_buf(struct tb_nvm *nvm, unsigned int offset, void *val,
		     size_t bytes)
{
	if (offset > NVM_MAX_SIZE || bytes > NVM_MAX_SIZE - offset)
		return -EINVAL;
	if (bytes && !val)
		return -EINVAL;

	if (!nvm->buf) {
		nvm->buf = vzalloc(NVM_MAX_SIZE);
		if (!nvm->buf)
			return -ENOMEM;
	}

	nvm->flushed = false;
	nvm->buf_data_start = NULL;
	nvm->buf_data_size = offset + bytes;
	if (bytes)
		memcpy(nvm->buf + offset, val, bytes);
	return 0;
}

/**
 * tb_nvm_add_non_active() - Adds non-active NVMem device to NVM
 * @nvm: NVM structure
 * @reg_write: Pointer to the function to write the NVM (passed directly
 *	       to the NVMem device)
 *
 * Registers new non-active NVmem device for @nvm. The @reg_write is called
 * directly from NVMem so it must handle possible concurrent access if
 * needed. The first parameter passed to @reg_write is @nvm structure.
 * The size of the NVMem device is set to %NVM_MAX_SIZE.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_nvm_add_non_active(struct tb_nvm *nvm, nvmem_reg_write_t reg_write)
{
	struct nvmem_config config;
	struct nvmem_device *nvmem;

	memset(&config, 0, sizeof(config));

	config.name = "nvm_non_active";
	config.reg_write = reg_write;
	config.root_only = true;
	config.id = nvm->id;
	config.stride = 4;
	config.word_size = 4;
	config.size = NVM_MAX_SIZE;
	config.dev = nvm->dev;
	config.owner = THIS_MODULE;
	config.priv = nvm;

	nvmem = nvmem_register(&config);
	if (IS_ERR(nvmem))
		return PTR_ERR(nvmem);

	nvm->non_active = nvmem;
	return 0;
}

/**
 * tb_nvm_free() - Release NVM and its resources
 * @nvm: NVM structure to release
 *
 * Releases NVM and the NVMem devices if they were registered.
 */
void tb_nvm_free(struct tb_nvm *nvm)
{
	if (nvm) {
		nvmem_unregister(nvm->non_active);
		nvmem_unregister(nvm->active);
		vfree(nvm->buf);
		ida_free(&nvm_ida, nvm->id);
	}
	kfree(nvm);
}

/**
 * tb_nvm_read_data() - Read data from NVM
 * @address: Start address on the flash
 * @buf: Buffer where the read data is copied
 * @size: Size of the buffer in bytes
 * @retries: Number of retries if block read fails
 * @read_block: Function that reads block from the flash
 * @read_block_data: Data passsed to @read_block
 *
 * This is a generic function that reads data from NVM or NVM like
 * device.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_nvm_read_data(unsigned int address, void *buf, size_t size,
		     unsigned int retries, read_block_fn read_block,
		     void *read_block_data)
{
	while (size > 0) {
		unsigned int dwaddress, dwords, offset;
		u8 data[NVM_DATA_DWORDS * 4];
		size_t nbytes;
		int ret;

		offset = address & 3;
		nbytes = min_t(size_t, size, sizeof(data) - offset);

		dwaddress = address / 4;
		dwords = DIV_ROUND_UP(offset + nbytes, 4);

		ret = read_block(read_block_data, dwaddress, data, dwords);
		if (ret) {
			if (ret != -ENODEV && retries--)
				continue;
			return ret;
		}

		memcpy(buf, data + offset, nbytes);

		size -= nbytes;
		address += nbytes;
		buf += nbytes;
	}

	return 0;
}

/**
 * tb_nvm_write_data() - Write data to NVM
 * @address: Start address on the flash
 * @buf: Buffer where the data is copied from
 * @size: Size of the buffer in bytes
 * @retries: Number of retries if the block write fails
 * @write_block: Function that writes block to the flash
 * @write_block_data: Data passed to @write_block
 *
 * This is generic function that writes data to NVM or NVM like device.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_nvm_write_data(unsigned int address, const void *buf, size_t size,
		      unsigned int retries, write_block_fn write_block,
		      void *write_block_data)
{
	while (size > 0) {
		unsigned int offset, dwaddress, dwords;
		u8 data[NVM_DATA_DWORDS * 4] = {};
		size_t nbytes;
		int ret;

		offset = address & 3;
		nbytes = min_t(size_t, size, sizeof(data) - offset);

		memcpy(data + offset, buf, nbytes);

		dwaddress = address / 4;
		dwords = DIV_ROUND_UP(offset + nbytes, 4);
		ret = write_block(write_block_data, dwaddress, data, dwords);
		if (ret) {
			if (ret == -ETIMEDOUT) {
				if (retries--)
					continue;
				ret = -EIO;
			}
			return ret;
		}

		size -= nbytes;
		address += nbytes;
		buf += nbytes;
	}

	return 0;
}

void tb_nvm_exit(void)
{
	ida_destroy(&nvm_ida);
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/test.h>

#define TB_NVM_TEST_FLASH_SIZE	512

struct tb_nvm_test_flash {
	unsigned int base_dw;
	unsigned int calls;
	bool saw_zero_dwords;
	bool saw_oversized_dwords;
	u8 storage[TB_NVM_TEST_FLASH_SIZE];
};

static int tb_nvm_test_write_block(void *data, unsigned int dwaddress,
				   const void *buf, size_t dwords)
{
	struct tb_nvm_test_flash *f = data;
	size_t byte_off, byte_len;

	f->calls++;
	if (!dwords) {
		f->saw_zero_dwords = true;
		return -EINVAL;
	}
	if (dwords > NVM_DATA_DWORDS) {
		f->saw_oversized_dwords = true;
		return -EINVAL;
	}
	if (dwaddress < f->base_dw)
		return -EINVAL;

	byte_off = (dwaddress - f->base_dw) * 4;
	byte_len = dwords * 4;
	if (byte_off > sizeof(f->storage) ||
	    byte_len > sizeof(f->storage) - byte_off)
		return -ENOSPC;

	memcpy(f->storage + byte_off, buf, byte_len);
	return 0;
}

static int tb_nvm_test_read_block(void *data, unsigned int dwaddress,
				  void *buf, size_t dwords)
{
	struct tb_nvm_test_flash *f = data;
	size_t byte_off, byte_len;

	f->calls++;
	if (!dwords) {
		f->saw_zero_dwords = true;
		return -EINVAL;
	}
	if (dwords > NVM_DATA_DWORDS) {
		f->saw_oversized_dwords = true;
		return -EINVAL;
	}
	if (dwaddress < f->base_dw)
		return -EINVAL;

	byte_off = (dwaddress - f->base_dw) * 4;
	byte_len = dwords * 4;
	if (byte_off > sizeof(f->storage) ||
	    byte_len > sizeof(f->storage) - byte_off)
		return -ENOSPC;

	memcpy(buf, f->storage + byte_off, byte_len);
	return 0;
}

static void tb_nvm_test_write_data_unaligned_and_tails(struct kunit *test)
{
	static const struct {
		unsigned int address;
		size_t size;
	} cases[] = {
		{ DMA_PORT_CSS_ADDRESS, 128 },
		{ 1, 64 },
		{ 2, 64 },
		{ 3, 64 },
		{ 3, 8 },
		{ 1, 6 },
		{ 2, 3 },
		{ 0, 3 },
		{ 0, 0 },
		{ 3, 0 },
	};
	struct tb_nvm_test_flash *flash;
	u8 *src;
	size_t i, c;

	flash = kunit_kzalloc(test, sizeof(*flash), GFP_KERNEL);
	src = kunit_kzalloc(test, 256, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, flash);
	KUNIT_ASSERT_NOT_NULL(test, src);

	for (i = 0; i < 256; i++)
		src[i] = (u8)(0xa5 ^ (i * 13 + 7));

	for (c = 0; c < ARRAY_SIZE(cases); c++) {
		unsigned int addr = cases[c].address;
		size_t sz = cases[c].size;
		unsigned int offset = addr & 3;
		size_t aligned_end = ALIGN(offset + sz, 4);
		int ret;

		memset(flash, 0, sizeof(*flash));
		memset(flash->storage, 0xcc, sizeof(flash->storage));
		flash->base_dw = addr / 4;

		ret = tb_nvm_write_data(addr, src, sz, 0,
					tb_nvm_test_write_block, flash);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_FALSE(test, flash->saw_zero_dwords);
		KUNIT_EXPECT_FALSE(test, flash->saw_oversized_dwords);

		if (!sz) {
			KUNIT_EXPECT_EQ(test, flash->calls, 0U);
			continue;
		}

		KUNIT_EXPECT_GT(test, flash->calls, 0U);
		/* Leading padding bytes before unaligned offset must be zero. */
		for (i = 0; i < offset; i++)
			KUNIT_EXPECT_EQ(test, flash->storage[i], (u8)0);
		/* Written payload must match byte-for-byte. */
		KUNIT_EXPECT_MEMEQ(test, flash->storage + offset, src, sz);
		/* Trailing padding bytes in the final dword must be zero. */
		for (i = offset + sz; i < aligned_end; i++)
			KUNIT_EXPECT_EQ(test, flash->storage[i], (u8)0);
	}
}

static void tb_nvm_test_read_data_unaligned_and_zero(struct kunit *test)
{
	struct tb_nvm_test_flash *flash;
	u8 *dst;
	size_t i;
	int ret;

	flash = kunit_kzalloc(test, sizeof(*flash), GFP_KERNEL);
	dst = kunit_kzalloc(test, 128, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, flash);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	for (i = 0; i < sizeof(flash->storage); i++)
		flash->storage[i] = (u8)(i * 7 + 3);

	/* Zero-length reads must not invoke read_block at all. */
	ret = tb_nvm_read_data(0, dst, 0, 0, tb_nvm_test_read_block, flash);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, flash->calls, 0U);
	ret = tb_nvm_read_data(3, dst, 0, 0, tb_nvm_test_read_block, flash);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, flash->calls, 0U);

	/* Multi-chunk unaligned read (offset=3, size=67 crosses 64B chunk). */
	ret = tb_nvm_read_data(3, dst, 67, 0, tb_nvm_test_read_block, flash);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, flash->saw_zero_dwords);
	KUNIT_EXPECT_MEMEQ(test, dst, flash->storage + 3, 67);
}

static void tb_nvm_test_write_buf_bounds_and_zero_fill(struct kunit *test)
{
	struct tb_nvm *nvm;
	u8 payload[16];
	size_t i;

	nvm = kunit_kzalloc(test, sizeof(*nvm), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nvm);
	memset(payload, 0x5a, sizeof(payload));

	/* Out-of-bounds and wrapping offset+bytes must fail without alloc. */
	KUNIT_EXPECT_EQ(test, tb_nvm_write_buf(nvm, NVM_MAX_SIZE + 1, payload, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, tb_nvm_write_buf(nvm, NVM_MAX_SIZE - 4, payload, 8),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, tb_nvm_write_buf(nvm, UINT_MAX, payload, 16),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, tb_nvm_write_buf(nvm, 0, NULL, 4), -EINVAL);
	KUNIT_EXPECT_NULL(test, nvm->buf);

	/* Sparse write must allocate zero-initialized buffer and clear start. */
	nvm->buf_data_start = (void *)0x1234;
	KUNIT_ASSERT_EQ(test, tb_nvm_write_buf(nvm, 64, payload, sizeof(payload)),
			0);
	KUNIT_ASSERT_NOT_NULL(test, nvm->buf);
	KUNIT_EXPECT_NULL(test, nvm->buf_data_start);
	KUNIT_EXPECT_EQ(test, nvm->buf_data_size, (size_t)(64 + sizeof(payload)));
	for (i = 0; i < 64; i++)
		KUNIT_EXPECT_EQ(test, ((u8 *)nvm->buf)[i], (u8)0);
	KUNIT_EXPECT_MEMEQ(test, (u8 *)nvm->buf + 64, payload, sizeof(payload));

	vfree(nvm->buf);
}

static bool tb_nvm_test_fail_validate;

static int tb_nvm_test_vendor_validate(struct tb_nvm *nvm)
{
	if (tb_nvm_test_fail_validate)
		return -EINVAL;
	nvm->buf_data_start = (u8 *)nvm->buf + SZ_4K;
	nvm->buf_data_size -= SZ_4K;
	return 0;
}

static const struct tb_nvm_vendor_ops tb_nvm_test_vops = {
	.validate = tb_nvm_test_vendor_validate,
};

static void tb_nvm_test_validate_idempotent(struct kunit *test)
{
	struct tb_nvm *nvm;

	nvm = kunit_kzalloc(test, sizeof(*nvm), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nvm);
	nvm->buf = vzalloc(NVM_MAX_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, nvm->buf);
	nvm->vops = &tb_nvm_test_vops;
	nvm->buf_data_size = SZ_64K;

	/* Repeated validation must not re-subtract the header size. */
	tb_nvm_test_fail_validate = false;
	KUNIT_ASSERT_EQ(test, tb_nvm_validate(nvm), 0);
	KUNIT_EXPECT_PTR_EQ(test, nvm->buf_data_start, (u8 *)nvm->buf + SZ_4K);
	KUNIT_EXPECT_EQ(test, nvm->buf_data_size, (size_t)(SZ_64K - SZ_4K));

	KUNIT_ASSERT_EQ(test, tb_nvm_validate(nvm), 0);
	KUNIT_EXPECT_PTR_EQ(test, nvm->buf_data_start, (u8 *)nvm->buf + SZ_4K);
	KUNIT_EXPECT_EQ(test, nvm->buf_data_size, (size_t)(SZ_64K - SZ_4K));

	/* Failed validation must leave buf_data_start cleared and full size intact. */
	tb_nvm_test_fail_validate = true;
	KUNIT_EXPECT_EQ(test, tb_nvm_validate(nvm), -EINVAL);
	KUNIT_EXPECT_NULL(test, nvm->buf_data_start);
	KUNIT_EXPECT_EQ(test, nvm->buf_data_size, (size_t)SZ_64K);

	vfree(nvm->buf);
}

static struct kunit_case tb_nvm_test_cases[] = {
	KUNIT_CASE(tb_nvm_test_write_data_unaligned_and_tails),
	KUNIT_CASE(tb_nvm_test_read_data_unaligned_and_zero),
	KUNIT_CASE(tb_nvm_test_write_buf_bounds_and_zero_fill),
	KUNIT_CASE(tb_nvm_test_validate_idempotent),
	{ }
};

static struct kunit_suite tb_nvm_test_suite = {
	.name = "thunderbolt_nvm",
	.test_cases = tb_nvm_test_cases,
};

kunit_test_suite(tb_nvm_test_suite);
#endif
