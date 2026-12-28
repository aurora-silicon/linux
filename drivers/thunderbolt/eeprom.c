// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt driver - eeprom access
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2018, Intel Corporation
 */

#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <kunit/static_stub.h>
#include "tb.h"

#define TB_DROM_DATA_LEN_MASK		GENMASK(11, 0)

static int tb_eeprom_sw_read(struct tb_switch *sw, void *buffer,
			     enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_eeprom_sw_read, sw, buffer, space,
				   offset, length);
	return tb_sw_read(sw, buffer, space, offset, length);
}

static int tb_eeprom_sw_write(struct tb_switch *sw, const void *buffer,
			      enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_eeprom_sw_write, sw, buffer, space,
				   offset, length);
	return tb_sw_write(sw, buffer, space, offset, length);
}

static int tb_eeprom_port_read(struct tb_port *port, void *buffer,
			       enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_eeprom_port_read, port, buffer, space,
				   offset, length);
	return tb_port_read(port, buffer, space, offset, length);
}

static int tb_eeprom_usb4_drom_read(struct tb_switch *sw, unsigned int address,
				    void *buf, size_t size)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_eeprom_usb4_drom_read, sw, address, buf,
				   size);
	return usb4_switch_drom_read(sw, address, buf, size);
}

static int tb_eeprom_dma_flash_read(struct tb_dma_port *dma,
				    unsigned int address, void *buf,
				    size_t size)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_eeprom_dma_flash_read, dma, address, buf,
				   size);
	return dma_port_flash_read(dma, address, buf, size);
}

/*
 * tb_eeprom_ctl_write() - write control word
 */
static int tb_eeprom_ctl_write(struct tb_switch *sw, struct tb_eeprom_ctl *ctl)
{
	return tb_eeprom_sw_write(sw, ctl, TB_CFG_SWITCH,
				  sw->cap_plug_events + ROUTER_CS_4, 1);
}

/*
 * tb_eeprom_ctl_read() - read control word
 */
static int tb_eeprom_ctl_read(struct tb_switch *sw, struct tb_eeprom_ctl *ctl)
{
	return tb_eeprom_sw_read(sw, ctl, TB_CFG_SWITCH,
				 sw->cap_plug_events + ROUTER_CS_4, 1);
}

enum tb_eeprom_transfer {
	TB_EEPROM_IN,
	TB_EEPROM_OUT,
};

/*
 * tb_eeprom_active - enable rom access
 *
 * WARNING: Always disable access after usage. Otherwise the controller will
 * fail to reprobe.
 */
static int tb_eeprom_active(struct tb_switch *sw, bool enable)
{
	struct tb_eeprom_ctl ctl;
	int res = tb_eeprom_ctl_read(sw, &ctl);
	if (res)
		return res;
	if (enable) {
		ctl.bit_banging_enable = 1;
		res = tb_eeprom_ctl_write(sw, &ctl);
		if (res)
			return res;
		ctl.fl_cs = 0;
		return tb_eeprom_ctl_write(sw, &ctl);
	} else {
		ctl.fl_cs = 1;
		res = tb_eeprom_ctl_write(sw, &ctl);
		if (res)
			return res;
		ctl.bit_banging_enable = 0;
		return tb_eeprom_ctl_write(sw, &ctl);
	}
}

/*
 * tb_eeprom_transfer - transfer one bit
 *
 * If TB_EEPROM_IN is passed, then the bit can be retrieved from ctl->fl_do.
 * If TB_EEPROM_OUT is passed, then ctl->fl_di will be written.
 */
static int tb_eeprom_transfer(struct tb_switch *sw, struct tb_eeprom_ctl *ctl,
			      enum tb_eeprom_transfer direction)
{
	int res;
	if (direction == TB_EEPROM_OUT) {
		res = tb_eeprom_ctl_write(sw, ctl);
		if (res)
			return res;
	}
	ctl->fl_sk = 1;
	res = tb_eeprom_ctl_write(sw, ctl);
	if (res)
		return res;
	if (direction == TB_EEPROM_IN) {
		res = tb_eeprom_ctl_read(sw, ctl);
		if (res)
			return res;
	}
	ctl->fl_sk = 0;
	return tb_eeprom_ctl_write(sw, ctl);
}

/*
 * tb_eeprom_out - write one byte to the bus
 */
static int tb_eeprom_out(struct tb_switch *sw, u8 val)
{
	struct tb_eeprom_ctl ctl;
	int i;
	int res = tb_eeprom_ctl_read(sw, &ctl);
	if (res)
		return res;
	for (i = 0; i < 8; i++) {
		ctl.fl_di = val & 0x80;
		res = tb_eeprom_transfer(sw, &ctl, TB_EEPROM_OUT);
		if (res)
			return res;
		val <<= 1;
	}
	return 0;
}

/*
 * tb_eeprom_in - read one byte from the bus
 */
static int tb_eeprom_in(struct tb_switch *sw, u8 *val)
{
	struct tb_eeprom_ctl ctl;
	int i;
	int res = tb_eeprom_ctl_read(sw, &ctl);
	if (res)
		return res;
	*val = 0;
	for (i = 0; i < 8; i++) {
		*val <<= 1;
		res = tb_eeprom_transfer(sw, &ctl, TB_EEPROM_IN);
		if (res)
			return res;
		*val |= ctl.fl_do;
	}
	return 0;
}

/*
 * tb_eeprom_get_drom_offset - get drom offset within eeprom
 */
static int tb_eeprom_get_drom_offset(struct tb_switch *sw, u16 *offset)
{
	struct tb_cap_plug_events cap;
	int res;

	if (!sw->cap_plug_events) {
		tb_sw_warn(sw, "no TB_CAP_PLUG_EVENTS, cannot read eeprom\n");
		return -ENODEV;
	}
	res = tb_eeprom_sw_read(sw, &cap, TB_CFG_SWITCH, sw->cap_plug_events,
				sizeof(cap) / 4);
	if (res)
		return res;

	if (!cap.eeprom_ctl.present || cap.eeprom_ctl.not_present) {
		tb_sw_warn(sw, "no NVM\n");
		return -ENODEV;
	}

	if (cap.drom_offset > 0xffff) {
		tb_sw_warn(sw, "drom offset is larger than 0xffff: %#x\n",
				cap.drom_offset);
		return -ENXIO;
	}
	*offset = cap.drom_offset;
	return 0;
}

/*
 * tb_eeprom_read_n - read count bytes from offset into val
 */
static int tb_eeprom_read_n(struct tb_switch *sw, u16 offset, u8 *val,
		size_t count)
{
	int res, deactivate_res;
	u16 drom_offset;
	u32 start;
	size_t i;

	res = tb_eeprom_get_drom_offset(sw, &drom_offset);
	if (res)
		return res;

	start = (u32)offset + drom_offset;
	if (start > U16_MAX || count > (size_t)(U16_MAX + 1) - start)
		return -EINVAL;
	if (!count)
		return 0;

	offset = start;

	res = tb_eeprom_active(sw, true);
	if (res)
		return res;
	res = tb_eeprom_out(sw, 3);
	if (res)
		goto out;
	res = tb_eeprom_out(sw, offset >> 8);
	if (res)
		goto out;
	res = tb_eeprom_out(sw, offset);
	if (res)
		goto out;
	for (i = 0; i < count; i++) {
		res = tb_eeprom_in(sw, val + i);
		if (res)
			goto out;
	}

out:
	deactivate_res = tb_eeprom_active(sw, false);
	return res ?: deactivate_res;
}

static u8 tb_crc8(u8 *data, int len)
{
	int i, j;
	u8 val = 0xff;
	for (i = 0; i < len; i++) {
		val ^= data[i];
		for (j = 0; j < 8; j++)
			val = (val << 1) ^ ((val & 0x80) ? 7 : 0);
	}
	return val;
}

static u32 tb_crc32(void *data, size_t len)
{
	return ~crc32c(~0, data, len);
}

#define TB_DROM_DATA_START		13
#define TB_DROM_HEADER_SIZE		22
#define USB4_DROM_HEADER_SIZE		16

struct tb_drom_header {
	/* BYTE 0 */
	u8 uid_crc8; /* checksum for uid */
	/* BYTES 1-8 */
	u64 uid;
	/* BYTES 9-12 */
	u32 data_crc32; /* checksum for data_len bytes starting at byte 13 */
	/* BYTE 13 */
	u8 device_rom_revision; /* should be <= 1 */
	u16 data_len:12;
	u8 reserved:4;
	/* BYTES 16-21 - Only for TBT DROM, nonexistent in USB4 DROM */
	u16 vendor_id;
	u16 model_id;
	u8 model_rev;
	u8 eeprom_rev;
} __packed;

enum tb_drom_entry_type {
	/* force unsigned to prevent "one-bit signed bitfield" warning */
	TB_DROM_ENTRY_GENERIC = 0U,
	TB_DROM_ENTRY_PORT,
};

struct tb_drom_entry_header {
	u8 len;
	u8 index:6;
	bool port_disabled:1; /* only valid if type is TB_DROM_ENTRY_PORT */
	enum tb_drom_entry_type type:1;
} __packed;

struct tb_drom_entry_generic {
	struct tb_drom_entry_header header;
	u8 data[];
} __packed;

struct tb_drom_entry_port {
	/* BYTES 0-1 */
	struct tb_drom_entry_header header;
	/* BYTE 2 */
	u8 dual_link_port_rid:4;
	u8 link_nr:1;
	u8 unknown1:2;
	bool has_dual_link_port:1;

	/* BYTE 3 */
	u8 dual_link_port_nr:6;
	u8 unknown2:2;

	/* BYTES 4 - 5 TODO decode */
	u8 micro2:4;
	u8 micro1:4;
	u8 micro3;

	/* BYTES 6-7, TODO: verify (find hardware that has these set) */
	u8 peer_port_rid:4;
	u8 unknown3:3;
	bool has_peer_port:1;
	u8 peer_port_nr:6;
	u8 unknown4:2;
} __packed;

/*
 * USB4 product descriptor. Packed: it follows variable-length DROM entries, so
 * it can start at any offset, and TID sits at an odd 16-bit boundary on the wire.
 */
struct tb_drom_entry_desc {
	struct tb_drom_entry_header header;
	u16 bcdUSBSpec;
	u16 idVendor;
	u16 idProduct;
	u16 bcdProductFWRevision;
	u32 TID;
	u8 productHWRevision;
} __packed;

/**
 * tb_drom_read_uid_only() - Read UID directly from DROM
 * @sw: Router whose UID to read
 * @uid: UID is placed here
 *
 * Does not use the cached copy in sw->drom. Used during resume to check switch
 * identity.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_drom_read_uid_only(struct tb_switch *sw, u64 *uid)
{
	u8 data[9];
	u8 crc;
	int res;

	/* read uid */
	res = tb_eeprom_read_n(sw, 0, data, 9);
	if (res)
		return res;

	crc = tb_crc8(data + 1, 8);
	if (crc != data[0]) {
		tb_sw_warn(sw, "uid crc8 mismatch (expected: %#x, got: %#x)\n",
				data[0], crc);
		return -EIO;
	}

	*uid = get_unaligned_le64(data + 1);
	return 0;
}

static int tb_drom_parse_entry_generic(struct tb_switch *sw,
		const struct tb_drom_entry_header *header)
{
	const struct tb_drom_entry_generic *entry =
		(const struct tb_drom_entry_generic *)header;
	char *name;

	switch (header->index) {
	case 1:
		/* Length includes 2 bytes header so remove it before copy */
		name = kstrndup(entry->data, header->len - sizeof(*header),
				GFP_KERNEL);
		if (!name)
			return -ENOMEM;
		kfree(sw->vendor_name);
		sw->vendor_name = name;
		break;

	case 2:
		name = kstrndup(entry->data, header->len - sizeof(*header),
				GFP_KERNEL);
		if (!name)
			return -ENOMEM;
		kfree(sw->device_name);
		sw->device_name = name;
		break;
	case 9: {
		const struct tb_drom_entry_desc *desc =
			(const struct tb_drom_entry_desc *)entry;

		/* Only the IDs are read; sizeof() would count the padding */
		if (header->len < offsetofend(struct tb_drom_entry_desc, idProduct)) {
			tb_sw_warn(sw, "product descriptor entry too short (%u bytes), ignoring\n",
				   header->len);
			break;
		}

		if (!sw->vendor && !sw->device) {
			sw->vendor = desc->idVendor;
			sw->device = desc->idProduct;
		}
		break;
	}
	}

	return 0;
}

static int tb_drom_parse_entry_port(struct tb_switch *sw,
				    const struct tb_drom_entry_header *header)
{
	struct tb_port *port;
	int res;
	enum tb_port_type type;

	if (!header->index) {
		tb_sw_warn(sw, "port entry has invalid port number 0\n");
		return -EIO;
	}

	/*
	 * Some DROMs list more ports than the controller actually has
	 * so we skip those but allow the parser to continue.
	 */
	if (header->index > sw->config.max_port_number) {
		dev_info_once(&sw->dev, "ignoring unnecessary extra entries in DROM\n");
		return 0;
	}

	port = &sw->ports[header->index];
	port->disabled = header->port_disabled;
	if (port->disabled)
		return 0;

	res = tb_eeprom_port_read(port, &type, TB_CFG_PORT, 2, 1);
	/* Listed, but not implemented by this router: skip it as well */
	if (res == -ENODEV) {
		tb_sw_dbg(sw, "DROM entry for unimplemented port %u ignored\n",
			  header->index);
		return 0;
	}
	if (res)
		return res;
	type &= 0xffffff;

	if (type == TB_TYPE_PORT) {
		const struct tb_drom_entry_port *entry =
			(const struct tb_drom_entry_port *)header;

		if (header->len != sizeof(*entry)) {
			tb_sw_warn(sw,
				"port entry has size %#x (expected %#zx)\n",
				header->len, sizeof(*entry));
			return -EIO;
		}
		port->link_nr = entry->link_nr;
		if (entry->has_dual_link_port) {
			if (!entry->dual_link_port_nr ||
			    entry->dual_link_port_nr == port->port ||
			    entry->dual_link_port_nr > sw->config.max_port_number) {
				tb_sw_warn(sw,
					"port entry has invalid dual link port number %u\n",
					entry->dual_link_port_nr);
				return -EIO;
			}
			port->dual_link_port =
				&port->sw->ports[entry->dual_link_port_nr];
		}
	}
	return 0;
}

/*
 * tb_drom_parse_entries - parse the linked list of drom entries
 *
 * Drom must have been copied to sw->drom.
 */
static int tb_drom_parse_entries(struct tb_switch *sw, size_t header_size)
{
	struct tb_drom_header *header = (void *) sw->drom;
	u16 pos = header_size;
	u16 drom_size = header->data_len + TB_DROM_DATA_START;
	int res;

	while (pos < drom_size) {
		const struct tb_drom_entry_header *entry;

		if (drom_size - pos < sizeof(*entry)) {
			tb_sw_warn(sw, "DROM buffer overrun\n");
			return -EIO;
		}

		entry = (const struct tb_drom_entry_header *)(sw->drom + pos);
		if (entry->len < sizeof(*entry) ||
		    entry->len > drom_size - pos) {
			tb_sw_warn(sw, "DROM buffer overrun\n");
			return -EIO;
		}

		switch (entry->type) {
		case TB_DROM_ENTRY_GENERIC:
			res = tb_drom_parse_entry_generic(sw, entry);
			break;
		case TB_DROM_ENTRY_PORT:
			res = tb_drom_parse_entry_port(sw, entry);
			break;
		}
		if (res)
			return res;

		pos += entry->len;
	}
	return 0;
}

static int tb_switch_drom_alloc(struct tb_switch *sw, size_t size)
{
	sw->drom = kzalloc(size, GFP_KERNEL);
	if (!sw->drom)
		return -ENOMEM;

#ifdef CONFIG_DEBUG_FS
	sw->drom_blob.data = sw->drom;
	sw->drom_blob.size = size;
#endif
	return 0;
}

static void tb_switch_drom_free(struct tb_switch *sw)
{
#ifdef CONFIG_DEBUG_FS
	sw->drom_blob.data = NULL;
	sw->drom_blob.size = 0;
#endif
	kfree(sw->drom);
	sw->drom = NULL;
}

/*
 * tb_drom_copy_property - copy drom from a device property if present
 */
static int tb_drom_copy_property(struct tb_switch *sw, const char *name, u16 *size)
{
	struct device *dev = sw->tb->nhi->dev;
	int len, res;

	len = device_property_count_u8(dev, name);
	if (len < USB4_DROM_HEADER_SIZE)
		return -EINVAL;

	res = tb_switch_drom_alloc(sw, len);
	if (res)
		return res;

	res = device_property_read_u8_array(dev, name, sw->drom, len);
	if (res)
		goto err;

	*size = ((struct tb_drom_header *)sw->drom)->data_len +
							  TB_DROM_DATA_START;
	if (*size > len)
		goto err;

	return 0;

err:
	tb_switch_drom_free(sw);
	return -EINVAL;
}

/*
 * tb_drom_copy_of_apple - copy drom supplied by the device tree for Apple Silicon to sw->drom.
 */
static int tb_drom_copy_of_apple(struct tb_switch *sw, u16 *size)
{
	return tb_drom_copy_property(sw, "apple,thunderbolt-drom", size);
}

/*
 * tb_drom_copy_efi - copy drom supplied by EFI to sw->drom if present
 */
static int tb_drom_copy_efi(struct tb_switch *sw, u16 *size)
{
	return tb_drom_copy_property(sw, "ThunderboltDROM", size);
}

static int tb_drom_copy_nvm(struct tb_switch *sw, u16 *size)
{
	u16 drom_offset, drom_size;
	__le16 raw_size;
	int ret;

	if (!sw->dma_port)
		return -ENODEV;

	ret = tb_eeprom_get_drom_offset(sw, &drom_offset);
	if (ret)
		return ret;

	if (!drom_offset)
		return -ENODEV;

	ret = tb_eeprom_dma_flash_read(sw->dma_port, drom_offset + 14,
				       &raw_size, sizeof(raw_size));
	if (ret)
		return ret;

	/* Size includes CRC8 + UID + CRC32 */
	drom_size = (le16_to_cpu(raw_size) & TB_DROM_DATA_LEN_MASK) +
		    TB_DROM_DATA_START;
	if (drom_size < USB4_DROM_HEADER_SIZE)
		return -EIO;

	*size = drom_size;
	ret = tb_switch_drom_alloc(sw, *size);
	if (ret)
		return ret;

	ret = tb_eeprom_dma_flash_read(sw->dma_port, drom_offset, sw->drom,
				       *size);
	if (ret) {
		tb_switch_drom_free(sw);
		return ret;
	}

	/*
	 * Read UID from the minimal DROM because the one in NVM is just
	 * a placeholder.
	 */
	tb_drom_read_uid_only(sw, &sw->uid);
	return 0;
}

static int usb4_copy_drom(struct tb_switch *sw, u16 *size)
{
	__le16 raw_size;
	u16 drom_size;
	int ret;

	ret = tb_eeprom_usb4_drom_read(sw, 14, &raw_size, sizeof(raw_size));
	if (ret)
		return ret;

	/* Size includes CRC8 + UID + CRC32 */
	drom_size = (le16_to_cpu(raw_size) & TB_DROM_DATA_LEN_MASK) +
		    TB_DROM_DATA_START;
	if (drom_size < USB4_DROM_HEADER_SIZE)
		return -EIO;

	*size = drom_size;
	ret = tb_switch_drom_alloc(sw, *size);
	if (ret)
		return ret;

	ret = tb_eeprom_usb4_drom_read(sw, 0, sw->drom, *size);
	if (ret)
		tb_switch_drom_free(sw);

	return ret;
}

static int tb_drom_bit_bang(struct tb_switch *sw, u16 *size)
{
	int ret;

	ret = tb_eeprom_read_n(sw, 14, (u8 *)size, 2);
	if (ret)
		return ret;

	*size &= 0x3ff;
	*size += TB_DROM_DATA_START;

	tb_sw_dbg(sw, "reading DROM (length: %#x)\n", *size);
	if (*size < sizeof(struct tb_drom_header)) {
		tb_sw_warn(sw, "DROM too small, aborting\n");
		return -EIO;
	}

	ret = tb_switch_drom_alloc(sw, *size);
	if (ret)
		return ret;

	ret = tb_eeprom_read_n(sw, 0, sw->drom, *size);
	if (ret)
		tb_switch_drom_free(sw);

	return ret;
}

static int tb_drom_parse_v1(struct tb_switch *sw)
{
	const struct tb_drom_header *header =
		(const struct tb_drom_header *)sw->drom;
	u32 crc;

	crc = tb_crc8((u8 *) &header->uid, 8);
	if (crc != header->uid_crc8) {
		tb_sw_warn(sw,
			"DROM UID CRC8 mismatch (expected: %#x, got: %#x)\n",
			header->uid_crc8, crc);
		return -EIO;
	}
	if (!sw->uid)
		sw->uid = header->uid;
	sw->vendor = header->vendor_id;
	sw->device = header->model_id;

	crc = tb_crc32(sw->drom + TB_DROM_DATA_START, header->data_len);
	if (crc != header->data_crc32) {
		tb_sw_warn(sw,
			"DROM data CRC32 mismatch (expected: %#x, got: %#x), continuing\n",
			header->data_crc32, crc);
	}

	return tb_drom_parse_entries(sw, TB_DROM_HEADER_SIZE);
}

static int usb4_drom_parse(struct tb_switch *sw)
{
	const struct tb_drom_header *header =
		(const struct tb_drom_header *)sw->drom;
	u32 crc;

	crc = tb_crc32(sw->drom + TB_DROM_DATA_START, header->data_len);
	if (crc != header->data_crc32) {
		tb_sw_warn(sw,
			   "DROM data CRC32 mismatch (expected: %#x, got: %#x), continuing\n",
			   header->data_crc32, crc);
	}

	return tb_drom_parse_entries(sw, USB4_DROM_HEADER_SIZE);
}

static int tb_drom_parse(struct tb_switch *sw, u16 size)
{
	const struct tb_drom_header *header = (const void *)sw->drom;
	int ret;

	/* The USB4 header is the shorter one, and holds the revision and length */
	if (size < USB4_DROM_HEADER_SIZE) {
		tb_sw_warn(sw, "DROM too small (%u bytes)\n", size);
		ret = -EIO;
		goto err;
	}

	if (header->data_len + TB_DROM_DATA_START != size) {
		tb_sw_warn(sw, "DROM size mismatch\n");
		ret = -EIO;
		goto err;
	}

	tb_sw_dbg(sw, "DROM version: %d\n", header->device_rom_revision);

	switch (header->device_rom_revision) {
	case 3:
		ret = usb4_drom_parse(sw);
		break;
	default:
		tb_sw_warn(sw, "DROM device_rom_revision %#x unknown\n",
			   header->device_rom_revision);
		fallthrough;
	case 1:
		if (size < TB_DROM_HEADER_SIZE) {
			tb_sw_warn(sw, "DROM too small for its header (%u bytes)\n", size);
			ret = -EIO;
			break;
		}
		ret = tb_drom_parse_v1(sw);
		break;
	}

	if (ret) {
		tb_sw_warn(sw, "parsing DROM failed\n");
		goto err;
	}

	return 0;

err:
	kfree(sw->vendor_name);
	sw->vendor_name = NULL;
	kfree(sw->device_name);
	sw->device_name = NULL;
	tb_switch_drom_free(sw);
	return ret;
}

static int tb_drom_host_read(struct tb_switch *sw)
{
	u16 size;

	/*
	 * Apple Silicon machines always get their host DROM from the Device Tree,
	 * so make sure to try reading it first before any other method.
	 */
	if (!tb_drom_copy_of_apple(sw, &size))
		return tb_drom_parse(sw, size);

	if (tb_switch_is_usb4(sw)) {
		usb4_switch_read_uid(sw, &sw->uid);
		if (!usb4_copy_drom(sw, &size))
			return tb_drom_parse(sw, size);
	} else {
		if (!tb_drom_copy_efi(sw, &size))
			return tb_drom_parse(sw, size);

		if (!tb_drom_copy_nvm(sw, &size))
			return tb_drom_parse(sw, size);

		tb_drom_read_uid_only(sw, &sw->uid);
	}

	return 0;
}

static int tb_drom_device_read(struct tb_switch *sw)
{
	u16 size;
	int ret;

	if (tb_switch_is_usb4(sw)) {
		usb4_switch_read_uid(sw, &sw->uid);
		ret = usb4_copy_drom(sw, &size);
	} else {
		ret = tb_drom_bit_bang(sw, &size);
	}

	if (ret)
		return ret;

	return tb_drom_parse(sw, size);
}

/**
 * tb_drom_read() - Copy DROM to sw->drom and parse it
 * @sw: Router whose DROM to read and parse
 *
 * This function reads router DROM and if successful parses the entries and
 * populates the fields in @sw accordingly. Can be called for any router
 * generation.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_drom_read(struct tb_switch *sw)
{
	if (sw->drom)
		return 0;

	if (!tb_route(sw))
		return tb_drom_host_read(sw);
	return tb_drom_device_read(sw);
}

static void tb_drom_copy_string(const u8 *src, size_t dlen, char *dst,
				size_t dst_len, const char **out)
{
	size_t slen;

	if (!dst || dst_len <= 1 || !dlen)
		return;
	slen = min(strnlen((const char *)src, dlen), dst_len - 1);
	memcpy(dst, src, slen);
	dst[slen] = '\0';
	if (slen)
		*out = dst;
}

int tb_drom_parse_host_info(const u8 *drom, size_t size, u64 *uid_out,
			    struct tb_standby_host_info *info,
			    char *vendor_buf, size_t vendor_len,
			    char *device_buf, size_t device_len)
{
	const struct tb_drom_header *header = (const void *)drom;
	size_t drom_size, pos;

	if (!drom || !info || size < USB4_DROM_HEADER_SIZE)
		return -EINVAL;

	drom_size = header->data_len + TB_DROM_DATA_START;
	if (drom_size < USB4_DROM_HEADER_SIZE || drom_size > size)
		return -EINVAL;

	if (header->device_rom_revision == 3) {
		pos = USB4_DROM_HEADER_SIZE;
	} else {
		if (drom_size < TB_DROM_HEADER_SIZE)
			return -EINVAL;
		if (tb_crc8((u8 *)&header->uid, 8) == header->uid_crc8) {
			if (uid_out)
				*uid_out = header->uid;
			info->vendor = header->vendor_id;
			info->device = header->model_id;
		}
		pos = TB_DROM_HEADER_SIZE;
	}

	while (pos + sizeof(struct tb_drom_entry_header) <= drom_size) {
		const struct tb_drom_entry_header *eh = (const void *)(drom + pos);
		const struct tb_drom_entry_generic *entry = (const void *)eh;

		if (eh->len < sizeof(*eh) || eh->len > drom_size - pos)
			break;
		if (eh->type == TB_DROM_ENTRY_GENERIC) {
			size_t dlen = eh->len - sizeof(*eh);

			if (eh->index == 1)
				tb_drom_copy_string(entry->data, dlen, vendor_buf,
						    vendor_len, &info->vendor_name);
			else if (eh->index == 2)
				tb_drom_copy_string(entry->data, dlen, device_buf,
						    device_len, &info->device_name);
			else if (eh->index == 9 &&
				 eh->len >= offsetofend(struct tb_drom_entry_desc, idProduct) &&
				 !info->vendor && !info->device) {
				const struct tb_drom_entry_desc *desc = (const void *)entry;

				info->vendor = desc->idVendor;
				info->device = desc->idProduct;
			}
		}
		pos += eh->len;
	}

	return 0;
}
EXPORT_SYMBOL_FOR_MODULES(tb_drom_parse_host_info, "thunderbolt_apple");

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>

#define TB_EEPROM_TEST_PLUG_CAP	0x40

struct tb_eeprom_test_state {
	struct tb_cap_plug_events plug;
	struct tb_eeprom_ctl ctl;
	unsigned int ctl_writes;
	unsigned int fail_ctl_write_on;
	int fail_ctl_write_err;
	const u8 *bitbang_bytes;
	size_t bitbang_len;
	unsigned int bit_idx;
	unsigned int out_bits;
	bool reading_data;
	u8 cur_byte;
	enum tb_port_type port_type;
	__le16 raw_drom_size;
	size_t last_drom_read_size;
	unsigned int drom_reads;
};

static struct tb_eeprom_test_state *tb_eeprom_test_ctx;

static int tb_eeprom_test_sw_read_stub(struct tb_switch *sw, void *buffer,
				       enum tb_cfg_space space, u32 offset,
				       u32 length)
{
	struct tb_eeprom_test_state *st = tb_eeprom_test_ctx;

	if (space != TB_CFG_SWITCH)
		return -EINVAL;

	if (offset == TB_EEPROM_TEST_PLUG_CAP &&
	    length == sizeof(st->plug) / 4) {
		memcpy(buffer, &st->plug, sizeof(st->plug));
		return 0;
	}

	if (offset == TB_EEPROM_TEST_PLUG_CAP + ROUTER_CS_4 && length == 1) {
		if (st->reading_data && st->ctl.fl_sk && st->bitbang_bytes) {
			size_t byte_pos = st->bit_idx / 8;
			unsigned int bit_pos = 7 - (st->bit_idx % 8);

			if (byte_pos < st->bitbang_len)
				st->ctl.fl_do =
					!!(st->bitbang_bytes[byte_pos] &
					   BIT(bit_pos));
			else
				st->ctl.fl_do = 0;
			st->bit_idx++;
		}
		memcpy(buffer, &st->ctl, sizeof(st->ctl));
		return 0;
	}

	return -EINVAL;
}

static int tb_eeprom_test_sw_write_stub(struct tb_switch *sw,
					const void *buffer,
					enum tb_cfg_space space, u32 offset,
					u32 length)
{
	struct tb_eeprom_test_state *st = tb_eeprom_test_ctx;
	struct tb_eeprom_ctl next;

	if (space != TB_CFG_SWITCH ||
	    offset != TB_EEPROM_TEST_PLUG_CAP + ROUTER_CS_4 || length != 1)
		return -EINVAL;

	st->ctl_writes++;
	if (st->fail_ctl_write_err &&
	    st->ctl_writes == st->fail_ctl_write_on)
		return st->fail_ctl_write_err;

	memcpy(&next, buffer, sizeof(next));
	/* Count rising edges of fl_sk during the 24-bit READ command+addr. */
	if (!st->ctl.fl_sk && next.fl_sk && !st->reading_data) {
		st->out_bits++;
		if (st->out_bits == 24)
			st->reading_data = true;
	}
	st->ctl = next;
	return 0;
}

static int tb_eeprom_test_port_read_stub(struct tb_port *port, void *buffer,
					 enum tb_cfg_space space, u32 offset,
					 u32 length)
{
	u32 val = tb_eeprom_test_ctx->port_type;

	if (space != TB_CFG_PORT || offset != 2 || length != 1)
		return -EINVAL;

	memcpy(buffer, &val, sizeof(val));
	return 0;
}

static int tb_eeprom_test_drom_read_common(unsigned int address, void *buf,
					   size_t size)
{
	struct tb_eeprom_test_state *st = tb_eeprom_test_ctx;

	st->drom_reads++;
	if (st->drom_reads == 1 && size == sizeof(__le16)) {
		memcpy(buf, &st->raw_drom_size, sizeof(__le16));
		return 0;
	}
	st->last_drom_read_size = size;
	memset(buf, 0, size);
	return 0;
}

static int tb_eeprom_test_usb4_drom_read_stub(struct tb_switch *sw,
					      unsigned int address, void *buf,
					      size_t size)
{
	return tb_eeprom_test_drom_read_common(address, buf, size);
}

static int tb_eeprom_test_dma_flash_read_stub(struct tb_dma_port *dma,
					      unsigned int address, void *buf,
					      size_t size)
{
	return tb_eeprom_test_drom_read_common(address, buf, size);
}

static struct tb_switch *tb_eeprom_test_alloc_switch(struct kunit *test,
						     const char *name)
{
	struct device *dev = kunit_device_register(test, name);
	struct tb_switch *sw;
	struct tb_nhi *nhi;
	struct tb *tb;
	int i;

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
	sw->cap_plug_events = TB_EEPROM_TEST_PLUG_CAP;
	sw->config.max_port_number = 4;
	sw->ports = kunit_kcalloc(test, 5, sizeof(*sw->ports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sw->ports);
	for (i = 0; i <= 4; i++) {
		sw->ports[i].sw = sw;
		sw->ports[i].port = i;
		if (i)
			sw->ports[i].config.type = TB_TYPE_PORT;
	}

	return sw;
}

static void tb_eeprom_test_read_n_active_and_overflow(struct kunit *test)
{
	struct tb_switch *sw = tb_eeprom_test_alloc_switch(test, "tb_ee_rdn");
	struct tb_eeprom_test_state st = {};
	u8 buf[8];

	st.plug.eeprom_ctl.present = 1;
	st.plug.drom_offset = 0xfff8;
	tb_eeprom_test_ctx = &st;

	kunit_activate_static_stub(test, tb_eeprom_sw_read,
				   tb_eeprom_test_sw_read_stub);
	kunit_activate_static_stub(test, tb_eeprom_sw_write,
				   tb_eeprom_test_sw_write_stub);

	/* offset + drom_offset overflow beyond 16-bit space must fail cleanly. */
	KUNIT_EXPECT_EQ(test, tb_eeprom_read_n(sw, 14, buf, 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, st.ctl_writes, 0U);

	/* offset + count overflow past 0x10000 must fail cleanly. */
	st.plug.drom_offset = 0;
	KUNIT_EXPECT_EQ(test, tb_eeprom_read_n(sw, 0xffff, buf, 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, st.ctl_writes, 0U);

	/*
	 * Mid-transfer write error after tb_eeprom_active(sw, true) (writes 1-2)
	 * must still deactivate EEPROM access (fl_cs=1, bit_banging_enable=0).
	 */
	st.plug.drom_offset = 0x10;
	st.fail_ctl_write_on = 5;
	st.fail_ctl_write_err = -EIO;
	KUNIT_EXPECT_EQ(test, tb_eeprom_read_n(sw, 0, buf, 4), -EIO);
	KUNIT_EXPECT_TRUE(test, st.ctl.fl_cs);
	KUNIT_EXPECT_FALSE(test, st.ctl.bit_banging_enable);

	tb_eeprom_test_ctx = NULL;
}

static void tb_eeprom_test_copy_drom_12bit_mask(struct kunit *test)
{
	struct tb_switch *sw = tb_eeprom_test_alloc_switch(test, "tb_ee_mask");
	struct tb_eeprom_test_state st = {};
	u16 size = 0;

	st.plug.eeprom_ctl.present = 1;
	st.plug.drom_offset = 0x100;
	sw->dma_port = (struct tb_dma_port *)&st;
	tb_eeprom_test_ctx = &st;

	kunit_activate_static_stub(test, tb_eeprom_sw_read,
				   tb_eeprom_test_sw_read_stub);
	kunit_activate_static_stub(test, tb_eeprom_usb4_drom_read,
				   tb_eeprom_test_usb4_drom_read_stub);
	kunit_activate_static_stub(test, tb_eeprom_dma_flash_read,
				   tb_eeprom_test_dma_flash_read_stub);

	/* Reserved high 4 bits set: 0xf003 masks to 3 -> 3 + 13 = 16 bytes. */
	st.raw_drom_size = cpu_to_le16(0xf003);
	KUNIT_EXPECT_EQ(test, usb4_copy_drom(sw, &size), 0);
	KUNIT_EXPECT_EQ(test, size, (u16)16);
	KUNIT_EXPECT_EQ(test, st.last_drom_read_size, (size_t)16);
	tb_switch_drom_free(sw);

	/* 0xfff5 would wrap u16 (+13 -> 2) without masking; masked -> 4098. */
	st.drom_reads = 0;
	st.raw_drom_size = cpu_to_le16(0xfff5);
	KUNIT_EXPECT_EQ(test, usb4_copy_drom(sw, &size), 0);
	KUNIT_EXPECT_EQ(test, size, (u16)(0xff5 + TB_DROM_DATA_START));
	KUNIT_EXPECT_EQ(test, st.last_drom_read_size,
			(size_t)(0xff5 + TB_DROM_DATA_START));
	tb_switch_drom_free(sw);

	/* Masked length below USB4_DROM_HEADER_SIZE must fail without alloc. */
	st.drom_reads = 0;
	st.raw_drom_size = cpu_to_le16(0xf001);
	KUNIT_EXPECT_EQ(test, usb4_copy_drom(sw, &size), -EIO);
	KUNIT_EXPECT_NULL(test, sw->drom);

	/* Same 12-bit mask enforcement in tb_drom_copy_nvm(). */
	st.drom_reads = 0;
	st.raw_drom_size = cpu_to_le16(0xf001);
	KUNIT_EXPECT_EQ(test, tb_drom_copy_nvm(sw, &size), -EIO);
	KUNIT_EXPECT_NULL(test, sw->drom);

	tb_eeprom_test_ctx = NULL;
}

static void tb_eeprom_test_strings_and_port_validation(struct kunit *test)
{
	static const u8 dup_names[] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 27, 0,
		6, 1, 'O', 'l', 'd', 0,
		6, 1, 'N', 'e', 'w', 0,
		6, 2, 'D', '1', 0, 0,
		6, 2, 'D', '2', 0, 0,
	};
	static const u8 bad_tail[] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 10, 0,
		6, 1, 'V', 'e', 'n', 0,
		1,
	};
	/* Port entry for port 0 (type=1 -> bit 7 set in byte 1 -> 0x80). */
	static const u8 port_zero[] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 11, 0,
		8, 0x80, 0, 0, 0, 0, 0, 0,
	};
	/* Port 1 dual-linked to itself (has_dual_link_port=1, nr=1). */
	static const u8 port_self_dual[] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 11, 0,
		8, 0x81, 0x80, 1, 0, 0, 0, 0,
	};
	/* Port 1 dual-linked to port 2 (valid). */
	static const u8 port_valid_dual[] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 11, 0,
		8, 0x81, 0x80, 2, 0, 0, 0, 0,
	};
	struct tb_switch *sw = tb_eeprom_test_alloc_switch(test, "tb_ee_parse");
	struct tb_eeprom_test_state st = { .port_type = TB_TYPE_PORT };

	tb_eeprom_test_ctx = &st;
	kunit_activate_static_stub(test, tb_eeprom_port_read,
				   tb_eeprom_test_port_read_stub);

	/* Duplicate vendor/device entries replace and free prior strings. */
	KUNIT_ASSERT_EQ(test, tb_switch_drom_alloc(sw, sizeof(dup_names)), 0);
	memcpy(sw->drom, dup_names, sizeof(dup_names));
	KUNIT_EXPECT_EQ(test, tb_drom_parse(sw, sizeof(dup_names)), 0);
	KUNIT_EXPECT_STREQ(test, sw->vendor_name, "New");
	KUNIT_EXPECT_STREQ(test, sw->device_name, "D2");
	kfree(sw->vendor_name);
	sw->vendor_name = NULL;
	kfree(sw->device_name);
	sw->device_name = NULL;
	tb_switch_drom_free(sw);

	/* Parse error frees and clears already-parsed strings. */
	KUNIT_ASSERT_EQ(test, tb_switch_drom_alloc(sw, sizeof(bad_tail)), 0);
	memcpy(sw->drom, bad_tail, sizeof(bad_tail));
	KUNIT_EXPECT_EQ(test, tb_drom_parse(sw, sizeof(bad_tail)), -EIO);
	KUNIT_EXPECT_NULL(test, sw->vendor_name);
	KUNIT_EXPECT_NULL(test, sw->device_name);
	KUNIT_EXPECT_NULL(test, sw->drom);

	/* Port 0 and self-linked dual-link port must be rejected. */
	KUNIT_ASSERT_EQ(test, tb_switch_drom_alloc(sw, sizeof(port_zero)), 0);
	memcpy(sw->drom, port_zero, sizeof(port_zero));
	KUNIT_EXPECT_EQ(test, tb_drom_parse(sw, sizeof(port_zero)), -EIO);

	KUNIT_ASSERT_EQ(test, tb_switch_drom_alloc(sw, sizeof(port_self_dual)), 0);
	memcpy(sw->drom, port_self_dual, sizeof(port_self_dual));
	KUNIT_EXPECT_EQ(test, tb_drom_parse(sw, sizeof(port_self_dual)), -EIO);
	KUNIT_EXPECT_NULL(test, sw->ports[1].dual_link_port);

	/* Valid port 1 -> port 2 dual link succeeds. */
	KUNIT_ASSERT_EQ(test, tb_switch_drom_alloc(sw, sizeof(port_valid_dual)), 0);
	memcpy(sw->drom, port_valid_dual, sizeof(port_valid_dual));
	KUNIT_EXPECT_EQ(test, tb_drom_parse(sw, sizeof(port_valid_dual)), 0);
	KUNIT_EXPECT_PTR_EQ(test, sw->ports[1].dual_link_port, &sw->ports[2]);
	tb_switch_drom_free(sw);

	tb_eeprom_test_ctx = NULL;
}

/* USB4 DROM header: @len is the size of the entries that follow it */
#define TB_EEPROM_TEST_V3(len) \
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, (len) + 3, 0
/* Enabled lane adapter @port, linked to @peer as lane @nr */
#define TB_EEPROM_TEST_LANE(port, peer, nr) \
	8, 0x80 | (port), 0x80 | (nr) << 4, (peer), 0, 0, 0, 0
#define TB_EEPROM_TEST_DISABLED(port)	2, 0xc0 | (port)

/* Parse @drom on a new router, then link its lanes as tb_switch_add() does. */
static struct tb_switch *tb_eeprom_test_link(struct kunit *test, const char *name,
					     const u8 *drom, size_t size,
					     int missing, int expected)
{
	struct tb_switch *sw = tb_eeprom_test_alloc_switch(test, name);

	KUNIT_ASSERT_EQ(test, tb_switch_drom_alloc(sw, size), 0);
	memcpy(sw->drom, drom, size);
	KUNIT_EXPECT_EQ(test, tb_drom_parse(sw, size), expected);
	KUNIT_EXPECT_EQ(test, !sw->drom, !!expected);
	tb_switch_drom_free(sw);

	/* tb_init_port() disables an adapter that is not implemented */
	if (missing)
		sw->ports[missing].disabled = true;
	tb_switch_default_link_ports(sw);
	return sw;
}

static void tb_eeprom_test_expect_pair(struct kunit *test, struct tb_switch *sw,
				       int primary, int secondary)
{
	struct tb_port *a = &sw->ports[primary], *b = &sw->ports[secondary];

	KUNIT_EXPECT_PTR_EQ(test, a->dual_link_port, b);
	KUNIT_EXPECT_PTR_EQ(test, b->dual_link_port, a);
	KUNIT_EXPECT_EQ(test, (u8)a->link_nr, 0);
	KUNIT_EXPECT_EQ(test, (u8)b->link_nr, 1);
}

static void tb_eeprom_test_expect_single(struct kunit *test, struct tb_switch *sw,
					 int port)
{
	KUNIT_EXPECT_NULL(test, sw->ports[port].dual_link_port);
	KUNIT_EXPECT_EQ(test, (u8)sw->ports[port].link_nr, 0);
}

/*
 * A lane pair that makes no sense costs only that pair: the DROM is accepted,
 * no one-sided link is left, and ports it disables stay disabled.
 */
static void tb_eeprom_test_lane_pairs(struct kunit *test)
{
	static const u8 one_sided[] = {
		TB_EEPROM_TEST_V3(8), TB_EEPROM_TEST_LANE(1, 2, 0),
	};
	/* Lane 1 is the secondary one here, unlike in the default pairing */
	static const u8 same_nr0[] = {
		TB_EEPROM_TEST_V3(32),
		TB_EEPROM_TEST_LANE(1, 2, 1), TB_EEPROM_TEST_LANE(2, 1, 0),
		TB_EEPROM_TEST_LANE(3, 4, 0), TB_EEPROM_TEST_LANE(4, 3, 0),
	};
	static const u8 same_nr1[] = {
		TB_EEPROM_TEST_V3(32),
		TB_EEPROM_TEST_LANE(1, 2, 1), TB_EEPROM_TEST_LANE(2, 1, 0),
		TB_EEPROM_TEST_LANE(3, 4, 1), TB_EEPROM_TEST_LANE(4, 3, 1),
	};
	static const u8 disabled_peer[] = {
		TB_EEPROM_TEST_V3(10),
		TB_EEPROM_TEST_LANE(1, 2, 1), TB_EEPROM_TEST_DISABLED(2),
	};
	static const u8 missing_peer[] = {
		TB_EEPROM_TEST_V3(8), TB_EEPROM_TEST_LANE(1, 2, 1),
	};
	/* The last entry is cut off, after a pair and a disabled port */
	static const u8 truncated[] = {
		TB_EEPROM_TEST_V3(19),
		TB_EEPROM_TEST_LANE(1, 2, 0), TB_EEPROM_TEST_LANE(2, 1, 1),
		TB_EEPROM_TEST_DISABLED(4), 1,
	};
	struct tb_eeprom_test_state st = { .port_type = TB_TYPE_PORT };
	struct tb_switch *sw;

	tb_eeprom_test_ctx = &st;
	kunit_activate_static_stub(test, tb_eeprom_port_read,
				   tb_eeprom_test_port_read_stub);

	sw = tb_eeprom_test_link(test, "tb_ee_one_sided", one_sided,
				 sizeof(one_sided), 0, 0);
	tb_eeprom_test_expect_pair(test, sw, 1, 2);
	tb_eeprom_test_expect_pair(test, sw, 3, 4);

	sw = tb_eeprom_test_link(test, "tb_ee_same_nr0", same_nr0,
				 sizeof(same_nr0), 0, 0);
	tb_eeprom_test_expect_pair(test, sw, 2, 1);
	tb_eeprom_test_expect_pair(test, sw, 3, 4);

	sw = tb_eeprom_test_link(test, "tb_ee_same_nr1", same_nr1,
				 sizeof(same_nr1), 0, 0);
	tb_eeprom_test_expect_pair(test, sw, 2, 1);
	tb_eeprom_test_expect_pair(test, sw, 3, 4);

	sw = tb_eeprom_test_link(test, "tb_ee_disabled", disabled_peer,
				 sizeof(disabled_peer), 0, 0);
	KUNIT_EXPECT_FALSE(test, sw->ports[1].disabled);
	KUNIT_EXPECT_TRUE(test, sw->ports[2].disabled);
	tb_eeprom_test_expect_single(test, sw, 1);
	tb_eeprom_test_expect_single(test, sw, 2);
	tb_eeprom_test_expect_pair(test, sw, 3, 4);

	sw = tb_eeprom_test_link(test, "tb_ee_missing", missing_peer,
				 sizeof(missing_peer), 2, 0);
	tb_eeprom_test_expect_single(test, sw, 1);
	tb_eeprom_test_expect_single(test, sw, 2);
	tb_eeprom_test_expect_pair(test, sw, 3, 4);

	sw = tb_eeprom_test_link(test, "tb_ee_truncated", truncated,
				 sizeof(truncated), 0, -EIO);
	tb_eeprom_test_expect_pair(test, sw, 1, 2);
	KUNIT_EXPECT_TRUE(test, sw->ports[4].disabled);
	tb_eeprom_test_expect_single(test, sw, 3);
	tb_eeprom_test_expect_single(test, sw, 4);

	tb_eeprom_test_ctx = NULL;
}

static void tb_eeprom_test_short_rev3_property_and_uid(struct kunit *test)
{
	struct tb_switch *sw = tb_eeprom_test_alloc_switch(test, "tb_ee_prop");
	struct property_entry props[2] = {};
	struct tb_eeprom_test_state st = {};
	u8 rev3_min[USB4_DROM_HEADER_SIZE] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 3, 0,
	};
	u8 uid_raw[9];
	u64 uid = 0;
	u16 size = 0;

	/* Minimal 16-byte rev-3 USB4 DROM in DT property must be accepted. */
	put_unaligned_le32(tb_crc32(rev3_min + TB_DROM_DATA_START, 3),
			   rev3_min + 9);
	props[0] = PROPERTY_ENTRY_U8_ARRAY_LEN("apple,thunderbolt-drom",
					       rev3_min, sizeof(rev3_min));
	KUNIT_ASSERT_EQ(test,
			device_create_managed_software_node(sw->tb->nhi->dev,
							    props, NULL), 0);
	KUNIT_EXPECT_EQ(test, tb_drom_copy_of_apple(sw, &size), 0);
	KUNIT_EXPECT_EQ(test, size, (u16)USB4_DROM_HEADER_SIZE);
	KUNIT_EXPECT_EQ(test, tb_drom_parse(sw, size), 0);
	tb_switch_drom_free(sw);

	/* tb_drom_read_uid_only() reads unaligned UID cleanly. */
	put_unaligned_le64(0x1122334455667788ULL, uid_raw + 1);
	uid_raw[0] = tb_crc8(uid_raw + 1, 8);
	st.plug.eeprom_ctl.present = 1;
	st.plug.drom_offset = 0x20;
	st.bitbang_bytes = uid_raw;
	st.bitbang_len = sizeof(uid_raw);
	tb_eeprom_test_ctx = &st;

	kunit_activate_static_stub(test, tb_eeprom_sw_read,
				   tb_eeprom_test_sw_read_stub);
	kunit_activate_static_stub(test, tb_eeprom_sw_write,
				   tb_eeprom_test_sw_write_stub);

	KUNIT_EXPECT_EQ(test, tb_drom_read_uid_only(sw, &uid), 0);
	KUNIT_EXPECT_EQ(test, uid, 0x1122334455667788ULL);
	KUNIT_EXPECT_TRUE(test, st.ctl.fl_cs);
	KUNIT_EXPECT_FALSE(test, st.ctl.bit_banging_enable);

	tb_eeprom_test_ctx = NULL;
}

static struct kunit_case tb_eeprom_test_cases[] = {
	KUNIT_CASE(tb_eeprom_test_read_n_active_and_overflow),
	KUNIT_CASE(tb_eeprom_test_copy_drom_12bit_mask),
	KUNIT_CASE(tb_eeprom_test_strings_and_port_validation),
	KUNIT_CASE(tb_eeprom_test_lane_pairs),
	KUNIT_CASE(tb_eeprom_test_short_rev3_property_and_uid),
	{ }
};

static struct kunit_suite tb_eeprom_test_suite = {
	.name = "thunderbolt_eeprom",
	.test_cases = tb_eeprom_test_cases,
};

kunit_test_suite(tb_eeprom_test_suite);
#endif
