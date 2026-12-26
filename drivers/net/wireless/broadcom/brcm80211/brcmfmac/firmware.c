// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2013 Broadcom Corporation
 */

#include <linux/ctype.h>
#include <linux/efi.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/bcm47xx_nvram.h>

#include "debug.h"
#include "firmware.h"
#include "core.h"
#include "common.h"
#include "chip.h"

#define BRCMF_FW_MAX_NVRAM_SIZE			64000
#define BRCMF_FW_NVRAM_PCIEDEV_LEN		20	/* pcie/1/4/ + \0 */
#define BRCMF_FW_DEFAULT_BOARDREV		"boardrev=0xff"
#define BRCMF_FW_MACADDR_FMT			"macaddr=%pM"
#define BRCMF_FW_MACADDR_LEN			(7 + ETH_ALEN * 3)

enum nvram_parser_state {
	IDLE,
	KEY,
	VALUE,
	COMMENT,
	END
};

/**
 * struct nvram_parser - internal info for parser.
 *
 * @state: current parser state.
 * @data: input buffer being parsed.
 * @data_len: length of input buffer.
 * @nvram: output buffer with parse result.
 * @nvram_len: length of parse result.
 * @line: current line.
 * @column: current column in line.
 * @pos: byte offset in input buffer.
 * @entry: start position of key,value entry.
 * @multi_dev_v1: detect pcie multi device v1 (compressed).
 * @multi_dev_v2: detect pcie multi device v2.
 * @boardrev_found: nvram contains boardrev information.
 * @strip_mac: strip the MAC address.
 */
struct nvram_parser {
	enum nvram_parser_state state;
	const u8 *data;
	size_t data_len;
	u8 *nvram;
	u32 nvram_len;
	u32 line;
	u32 column;
	size_t pos;
	size_t entry;
	bool multi_dev_v1;
	bool multi_dev_v2;
	bool boardrev_found;
	bool strip_mac;
};

/*
 * is_nvram_char() - check if char is a valid one for NVRAM entry
 *
 * It accepts all printable ASCII chars except for '#' which opens a comment.
 * Please note that ' ' (space) while accepted is not a valid key name char.
 */
static bool is_nvram_char(char c)
{
	/* comment marker excluded */
	if (c == '#')
		return false;

	/* key and value may have any other readable character */
	return (c >= 0x20 && c < 0x7f);
}

static bool is_whitespace(char c)
{
	return (c == ' ' || c == '\r' || c == '\n' || c == '\t');
}

static enum nvram_parser_state brcmf_nvram_handle_idle(struct nvram_parser *nvp)
{
	char c;

	c = nvp->data[nvp->pos];
	if (c == '\n')
		return COMMENT;
	if (is_whitespace(c) || c == '\0')
		goto proceed;
	if (c == '#')
		return COMMENT;
	if (is_nvram_char(c)) {
		nvp->entry = nvp->pos;
		return KEY;
	}
	brcmf_dbg(INFO, "warning: ln=%d:col=%d: ignoring invalid character\n",
		  nvp->line, nvp->column);
proceed:
	nvp->column++;
	nvp->pos++;
	return IDLE;
}

static bool brcmf_nvram_key_eq(const u8 *key, size_t key_len, const char *name)
{
	size_t name_len = strlen(name);

	return key_len == name_len && memcmp(key, name, name_len) == 0;
}

static bool brcmf_nvram_key_has_prefix(const u8 *key, size_t key_len,
				       const char *prefix)
{
	size_t prefix_len = strlen(prefix);

	return key_len >= prefix_len && memcmp(key, prefix, prefix_len) == 0;
}

static enum nvram_parser_state brcmf_nvram_handle_key(struct nvram_parser *nvp)
{
	enum nvram_parser_state st = nvp->state;
	char c;

	c = nvp->data[nvp->pos];
	if (c == '=') {
		const u8 *key = &nvp->data[nvp->entry];
		size_t key_len = nvp->pos - nvp->entry;

		/* ignore RAW1 by treating as comment */
		if (brcmf_nvram_key_eq(key, key_len, "RAW1"))
			st = COMMENT;
		else
			st = VALUE;
		if (brcmf_nvram_key_has_prefix(key, key_len, "devpath"))
			nvp->multi_dev_v1 = true;
		if (brcmf_nvram_key_has_prefix(key, key_len, "pcie/"))
			nvp->multi_dev_v2 = true;
		if (brcmf_nvram_key_eq(key, key_len, "boardrev"))
			nvp->boardrev_found = true;
		/* strip macaddr if platform MAC overrides */
		if (nvp->strip_mac &&
		    brcmf_nvram_key_eq(key, key_len, "macaddr"))
			st = COMMENT;
	} else if (!is_nvram_char(c) || c == ' ') {
		brcmf_dbg(INFO, "warning: ln=%d:col=%d: '=' expected, skip invalid key entry\n",
			  nvp->line, nvp->column);
		return COMMENT;
	}

	nvp->column++;
	nvp->pos++;
	return st;
}

static bool brcmf_nvram_commit_value(struct nvram_parser *nvp)
{
	const u8 *skv = &nvp->data[nvp->entry];
	const u8 *ekv = &nvp->data[nvp->pos];
	size_t cplen = ekv - skv;

	if (cplen >= BRCMF_FW_MAX_NVRAM_SIZE ||
	    nvp->nvram_len + cplen + 1 >= BRCMF_FW_MAX_NVRAM_SIZE)
		return false;

	/* copy to output buffer */
	memcpy(&nvp->nvram[nvp->nvram_len], skv, cplen);
	nvp->nvram_len += cplen;
	nvp->nvram[nvp->nvram_len] = '\0';
	nvp->nvram_len++;
	return true;
}

static enum nvram_parser_state
brcmf_nvram_handle_value(struct nvram_parser *nvp)
{
	char c;

	c = nvp->data[nvp->pos];
	if (!is_nvram_char(c))
		return brcmf_nvram_commit_value(nvp) ? IDLE : END;
	nvp->pos++;
	nvp->column++;
	return VALUE;
}

static enum nvram_parser_state
brcmf_nvram_handle_comment(struct nvram_parser *nvp)
{
	enum nvram_parser_state st = END;
	const u8 *sol, *nl, *nul, *eoc;
	size_t rem;

	if (nvp->pos < nvp->data_len) {
		sol = &nvp->data[nvp->pos];
		rem = nvp->data_len - nvp->pos;
		nl = memchr(sol, '\n', rem);
		nul = memchr(sol, '\0', nl ? (size_t)(nl - sol) : rem);
		eoc = nul ?: nl;
		if (eoc) {
			/* eat all moving to next line */
			nvp->line++;
			nvp->column = 1;
			nvp->pos += (size_t)(eoc - sol) + 1;
			st = IDLE;
		}
	}

	return st;
}

static enum nvram_parser_state brcmf_nvram_handle_end(struct nvram_parser *nvp)
{
	/* final state */
	return END;
}

static enum nvram_parser_state
(*nv_parser_states[])(struct nvram_parser *nvp) = {
	brcmf_nvram_handle_idle,
	brcmf_nvram_handle_key,
	brcmf_nvram_handle_value,
	brcmf_nvram_handle_comment,
	brcmf_nvram_handle_end
};

static size_t brcmf_fw_nvram_alloc_size(size_t base_len)
{
	size_t size = base_len;

	/* Space for NUL terminator when final entry ends at EOF */
	size += 1;
	/* Add space for properties we may add */
	size += strlen(BRCMF_FW_DEFAULT_BOARDREV) + 1;
	size += BRCMF_FW_MACADDR_LEN + 1;
	/* Alloc for extra 0 byte + roundup by 4 + length field */
	size += 1 + 3 + sizeof(u32);
	return size;
}

static int brcmf_init_nvram_parser(struct nvram_parser *nvp,
				   const u8 *data, size_t data_len)
{
	size_t size;

	memset(nvp, 0, sizeof(*nvp));
	nvp->data = data;
	nvp->data_len = data_len;
	/* Limit size to MAX_NVRAM_SIZE, some files contain lot of comment */
	if (data_len > BRCMF_FW_MAX_NVRAM_SIZE)
		size = BRCMF_FW_MAX_NVRAM_SIZE;
	else
		size = data_len;
	nvp->nvram = kzalloc(brcmf_fw_nvram_alloc_size(size), GFP_KERNEL);
	if (!nvp->nvram)
		return -ENOMEM;

	nvp->line = 1;
	nvp->column = 1;
	return 0;
}

static bool brcmf_fw_devpath_match(const u8 *entry, size_t entry_len,
				   const char *path, size_t path_len)
{
	if (entry_len < 8 + path_len)
		return false;
	if (strncmp(&entry[8], path, path_len) != 0)
		return false;
	return entry_len == 8 + path_len || entry[8 + path_len] == '/';
}

/* brcmf_fw_strip_multi_v1 :Some nvram files contain settings for multiple
 * devices. Strip it down for one device, use domain_nr/bus_nr to determine
 * which data is to be returned. v1 is the version where nvram is stored
 * compressed and "devpath" maps to index for valid entries.
 */
static void brcmf_fw_strip_multi_v1(struct nvram_parser *nvp, u16 domain_nr,
				    u16 bus_nr)
{
	/* Device path with a leading '=' key-value separator */
	char pci_path[20];
	size_t pci_len;
	char pcie_path[20];
	size_t pcie_len;

	u32 i, j;
	bool found;
	u8 *nvram = NULL;
	u8 id;

	if (!nvp->nvram_len)
		goto fail;

	nvram = kzalloc(brcmf_fw_nvram_alloc_size(nvp->nvram_len), GFP_KERNEL);
	if (!nvram)
		goto fail;

	/* First search for the devpathX and see if it is the configuration
	 * for domain_nr/bus_nr. Search complete nvp
	 */
	snprintf(pci_path, sizeof(pci_path), "=pci/%d/%d", domain_nr,
		 bus_nr);
	pci_len = strlen(pci_path);
	snprintf(pcie_path, sizeof(pcie_path), "=pcie/%d/%d", domain_nr,
		 bus_nr);
	pcie_len = strlen(pcie_path);
	found = false;
	i = 0;
	while (i < nvp->nvram_len) {
		const u8 *entry = &nvp->nvram[i];
		size_t entry_len = strnlen(entry, nvp->nvram_len - i);

		/* Format: devpathX=pcie/Y/Z/
		 * Y = domain_nr, Z = bus_nr, X = virtual ID
		 */
		if (entry_len > 8 && strncmp(entry, "devpath", 7) == 0 &&
		    isdigit(entry[7]) &&
		    (brcmf_fw_devpath_match(entry, entry_len, pci_path,
					    pci_len) ||
		     brcmf_fw_devpath_match(entry, entry_len, pcie_path,
					    pcie_len))) {
			id = entry[7] - '0';
			found = true;
			break;
		}
		if (entry_len >= nvp->nvram_len - i)
			break;
		i += entry_len + 1;
	}
	if (!found)
		goto fail;

	/* Now copy all valid entries, release old nvram and assign new one */
	i = 0;
	j = 0;
	while (i < nvp->nvram_len) {
		if (i + 2 < nvp->nvram_len &&
		    (nvp->nvram[i] - '0' == id) && (nvp->nvram[i + 1] == ':')) {
			i += 2;
			if (nvp->nvram_len - i >= 9 &&
			    memcmp(&nvp->nvram[i], "boardrev=", 9) == 0)
				nvp->boardrev_found = true;
			while (i < nvp->nvram_len && nvp->nvram[i] != 0) {
				nvram[j] = nvp->nvram[i];
				i++;
				j++;
			}
			nvram[j] = 0;
			j++;
		}
		while (i < nvp->nvram_len && nvp->nvram[i] != 0)
			i++;
		i++;
	}
	kfree(nvp->nvram);
	nvp->nvram = nvram;
	nvp->nvram_len = j;
	return;

fail:
	kfree(nvram);
	nvp->nvram_len = 0;
}

/* brcmf_fw_strip_multi_v2 :Some nvram files contain settings for multiple
 * devices. Strip it down for one device, use domain_nr/bus_nr to determine
 * which data is to be returned. v2 is the version where nvram is stored
 * uncompressed, all relevant valid entries are identified by
 * pcie/domain_nr/bus_nr:
 */
static void brcmf_fw_strip_multi_v2(struct nvram_parser *nvp, u16 domain_nr,
				    u16 bus_nr)
{
	char prefix[BRCMF_FW_NVRAM_PCIEDEV_LEN];
	size_t len;
	u32 i, j;
	u8 *nvram;

	/* Copy all valid entries, release old nvram and assign new one.
	 * Valid entries are of type pcie/X/Y/ where X = domain_nr and
	 * Y = bus_nr.
	 */
	snprintf(prefix, sizeof(prefix), "pcie/%d/%d/", domain_nr, bus_nr);
	len = strlen(prefix);
	if (nvp->nvram_len <= len) {
		nvp->nvram_len = 0;
		return;
	}

	nvram = kzalloc(brcmf_fw_nvram_alloc_size(nvp->nvram_len), GFP_KERNEL);
	if (!nvram) {
		nvp->nvram_len = 0;
		return;
	}

	i = 0;
	j = 0;
	while (i + len < nvp->nvram_len) {
		if (strncmp(&nvp->nvram[i], prefix, len) == 0) {
			i += len;
			if (nvp->nvram_len - i >= 9 &&
			    memcmp(&nvp->nvram[i], "boardrev=", 9) == 0)
				nvp->boardrev_found = true;
			while (i < nvp->nvram_len && nvp->nvram[i] != 0) {
				nvram[j] = nvp->nvram[i];
				i++;
				j++;
			}
			nvram[j] = 0;
			j++;
		}
		while (i < nvp->nvram_len && nvp->nvram[i] != 0)
			i++;
		i++;
	}
	kfree(nvp->nvram);
	nvp->nvram = nvram;
	nvp->nvram_len = j;
}

static void brcmf_fw_add_defaults(struct nvram_parser *nvp)
{
	if (nvp->boardrev_found)
		return;

	memcpy(&nvp->nvram[nvp->nvram_len], &BRCMF_FW_DEFAULT_BOARDREV,
	       strlen(BRCMF_FW_DEFAULT_BOARDREV));
	nvp->nvram_len += strlen(BRCMF_FW_DEFAULT_BOARDREV);
	nvp->nvram[nvp->nvram_len] = '\0';
	nvp->nvram_len++;
}

static void brcmf_fw_add_macaddr(struct nvram_parser *nvp, const u8 *mac)
{
	int len;

	len = scnprintf(&nvp->nvram[nvp->nvram_len], BRCMF_FW_MACADDR_LEN + 1,
			BRCMF_FW_MACADDR_FMT, mac);
	WARN_ON(len != BRCMF_FW_MACADDR_LEN);
	nvp->nvram_len += len + 1;
}

static void *brcmf_fw_nvram_strip_mac(const u8 *data, size_t data_len,
				      u32 *new_length, u16 domain_nr,
				      u16 bus_nr, const u8 *mac)
{
	struct nvram_parser nvp;
	u32 pad;
	u32 token;
	__le32 token_le;

	if (brcmf_init_nvram_parser(&nvp, data, data_len) < 0)
		return NULL;

	if (mac)
		nvp.strip_mac = true;

	while (nvp.pos < data_len) {
		nvp.state = nv_parser_states[nvp.state](&nvp);
		if (nvp.state == END)
			break;
	}
	if (nvp.state == VALUE)
		brcmf_nvram_commit_value(&nvp);
	if (nvp.multi_dev_v1) {
		nvp.boardrev_found = false;
		brcmf_fw_strip_multi_v1(&nvp, domain_nr, bus_nr);
	} else if (nvp.multi_dev_v2) {
		nvp.boardrev_found = false;
		brcmf_fw_strip_multi_v2(&nvp, domain_nr, bus_nr);
	}

	if (nvp.nvram_len == 0) {
		kfree(nvp.nvram);
		return NULL;
	}

	brcmf_fw_add_defaults(&nvp);

	if (nvp.strip_mac)
		brcmf_fw_add_macaddr(&nvp, mac);

	pad = nvp.nvram_len;
	*new_length = roundup(nvp.nvram_len + 1, 4);
	while (pad != *new_length) {
		nvp.nvram[pad] = 0;
		pad++;
	}

	token = *new_length / 4;
	token = (~token << 16) | (token & 0x0000FFFF);
	token_le = cpu_to_le32(token);

	memcpy(&nvp.nvram[*new_length], &token_le, sizeof(token_le));
	*new_length += sizeof(token_le);

	return nvp.nvram;
}

/* brcmf_nvram_strip :Takes a buffer of "<var>=<value>\n" lines read from a fil
 * and ending in a NUL. Removes carriage returns, empty lines, comment lines,
 * and converts newlines to NULs. Shortens buffer as needed and pads with NULs.
 * End of buffer is completed with token identifying length of buffer.
 */
static void *brcmf_fw_nvram_strip(const u8 *data, size_t data_len,
				  u32 *new_length, u16 domain_nr, u16 bus_nr,
				  struct device *dev)
{
	u8 mac[ETH_ALEN];
	const u8 *platform_mac = NULL;

	if (eth_platform_get_mac_address(dev, mac) == 0)
		platform_mac = mac;

	return brcmf_fw_nvram_strip_mac(data, data_len, new_length,
					domain_nr, bus_nr, platform_mac);
}

void brcmf_fw_nvram_free(void *nvram)
{
	kfree(nvram);
}

struct brcmf_fw {
	struct device *dev;
	struct brcmf_fw_request *req;
	u32 curpos;
	unsigned int board_index;
	void (*done)(struct device *dev, int err, struct brcmf_fw_request *req);
};

#ifdef CONFIG_EFI
/* In some cases the EFI-var stored nvram contains "ccode=ALL" or "ccode=XV"
 * to specify "worldwide" compatible settings, but these 2 ccode-s do not work
 * properly. "ccode=ALL" causes channels 12 and 13 to not be available,
 * "ccode=XV" causes all 5GHz channels to not be available. So we replace both
 * with "ccode=X2" which allows channels 12+13 and 5Ghz channels in
 * no-Initiate-Radiation mode. This means that we will never send on these
 * channels without first having received valid wifi traffic on the channel.
 */
static void brcmf_fw_fix_efi_nvram_ccode(char *data, unsigned long data_len)
{
	char *ccode;

	ccode = strnstr((char *)data, "ccode=ALL", data_len);
	if (!ccode)
		ccode = strnstr((char *)data, "ccode=XV\r", data_len);
	if (!ccode)
		return;

	ccode[6] = 'X';
	ccode[7] = '2';
	ccode[8] = '\r';
}

static u8 *brcmf_fw_nvram_from_efi(size_t *data_len_ret)
{
	efi_guid_t guid = EFI_GUID(0x74b00bd9, 0x805a, 0x4d61, 0xb5, 0x1f,
				   0x43, 0x26, 0x81, 0x23, 0xd1, 0x13);
	unsigned long data_len = 0;
	efi_status_t status;
	u8 *data = NULL;

	if (!efi_rt_services_supported(EFI_RT_SUPPORTED_GET_VARIABLE))
		return NULL;

	status = efi.get_variable(L"nvram", &guid, NULL, &data_len, NULL);
	if (status != EFI_BUFFER_TOO_SMALL)
		goto fail;

	data = kmalloc(data_len, GFP_KERNEL);
	if (!data)
		goto fail;

	status = efi.get_variable(L"nvram", &guid, NULL, &data_len, data);
	if (status != EFI_SUCCESS)
		goto fail;

	brcmf_fw_fix_efi_nvram_ccode(data, data_len);
	brcmf_info("Using nvram EFI variable\n");

	*data_len_ret = data_len;
	return data;
fail:
	kfree(data);
	return NULL;
}
#else
static inline u8 *brcmf_fw_nvram_from_efi(size_t *data_len) { return NULL; }
#endif

static void brcmf_fw_free_request(struct brcmf_fw_request *req)
{
	struct brcmf_fw_item *item;
	int i;

	for (i = 0, item = &req->items[0]; i < req->n_items; i++, item++) {
		if (item->type == BRCMF_FW_TYPE_BINARY)
			release_firmware(item->binary);
		else if (item->type == BRCMF_FW_TYPE_NVRAM)
			brcmf_fw_nvram_free(item->nv_data.data);
	}
	kfree(req);
}

static int brcmf_fw_request_nvram_done(const struct firmware *fw, void *ctx)
{
	struct brcmf_fw *fwctx = ctx;
	struct brcmf_fw_item *cur;
	bool free_bcm47xx_nvram = false;
	bool kfree_nvram = false;
	u32 nvram_length = 0;
	void *nvram = NULL;
	u8 *data = NULL;
	size_t data_len;

	brcmf_dbg(TRACE, "enter: dev=%s\n", dev_name(fwctx->dev));

	cur = &fwctx->req->items[fwctx->curpos];

	if (fw && fw->data) {
		data = (u8 *)fw->data;
		data_len = fw->size;
	} else {
		data = bcm47xx_nvram_get_contents(&data_len);
		if (data) {
			free_bcm47xx_nvram = true;
		} else {
			data = brcmf_fw_nvram_from_efi(&data_len);
			if (data)
				kfree_nvram = true;
			else if (!(cur->flags & BRCMF_FW_REQF_OPTIONAL))
				goto fail;
		}
	}

	if (data)
		nvram = brcmf_fw_nvram_strip(data, data_len, &nvram_length,
					     fwctx->req->domain_nr,
					     fwctx->req->bus_nr,
					     fwctx->dev);

	if (free_bcm47xx_nvram)
		bcm47xx_nvram_release_contents(data);
	if (kfree_nvram)
		kfree(data);

	release_firmware(fw);
	if (!nvram && !(cur->flags & BRCMF_FW_REQF_OPTIONAL))
		goto fail;

	brcmf_dbg(TRACE, "nvram %p len %d\n", nvram, nvram_length);
	cur->nv_data.data = nvram;
	cur->nv_data.len = nvram_length;
	return 0;

fail:
	return -ENOENT;
}

static int brcmf_fw_complete_request(const struct firmware *fw,
				     struct brcmf_fw *fwctx)
{
	struct brcmf_fw_item *cur = &fwctx->req->items[fwctx->curpos];
	int ret = 0;

	brcmf_dbg(TRACE, "firmware %s %sfound\n", cur->path, fw ? "" : "not ");

	switch (cur->type) {
	case BRCMF_FW_TYPE_NVRAM:
		ret = brcmf_fw_request_nvram_done(fw, fwctx);
		break;
	case BRCMF_FW_TYPE_BINARY:
		if (fw)
			cur->binary = fw;
		else
			ret = -ENOENT;
		break;
	default:
		/* something fishy here so bail out early */
		brcmf_err("unknown fw type: %d\n", cur->type);
		release_firmware(fw);
		ret = -EINVAL;
	}

	return (cur->flags & BRCMF_FW_REQF_OPTIONAL) ? 0 : ret;
}

static char *brcm_alt_fw_path(const char *path, const char *board_type)
{
	const char *suffix;
	size_t base_len;
	char *ret;

	if (!path || !board_type)
		return NULL;

	suffix = strrchr(path, '.');
	if (!suffix || suffix == path)
		return NULL;

	base_len = suffix - path;
	if (base_len > INT_MAX)
		return NULL;

	ret = kasprintf(GFP_KERNEL, "%.*s.%s%s", (int)base_len, path,
			board_type, suffix);
	if (!ret)
		brcmf_err("out of memory allocating firmware path for '%s'\n",
			  path);

	brcmf_dbg(TRACE, "FW alt path: %s\n", ret);

	return ret;
}

static int brcmf_fw_request_firmware(const struct firmware **fw,
				     struct brcmf_fw *fwctx)
{
	struct brcmf_fw_item *cur = &fwctx->req->items[fwctx->curpos];
	unsigned int i;
	int ret;

	/* Files can be board-specific, first try board-specific paths */
	for (i = 0; i < ARRAY_SIZE(fwctx->req->board_types); i++) {
		char *alt_path;

		if (!fwctx->req->board_types[i])
			goto fallback;
		alt_path = brcm_alt_fw_path(cur->path,
					    fwctx->req->board_types[i]);
		if (!alt_path)
			goto fallback;

		ret = firmware_request_nowarn(fw, alt_path, fwctx->dev);
		kfree(alt_path);
		if (ret == 0)
			return ret;
	}

fallback:
	if (cur->flags & BRCMF_FW_REQF_OPTIONAL)
		return firmware_request_nowarn(fw, cur->path, fwctx->dev);

	return request_firmware(fw, cur->path, fwctx->dev);
}

static void brcmf_fw_request_done(const struct firmware *fw, void *ctx)
{
	struct brcmf_fw *fwctx = ctx;
	int ret;

	ret = brcmf_fw_complete_request(fw, fwctx);

	while (ret == 0 && ++fwctx->curpos < fwctx->req->n_items) {
		brcmf_fw_request_firmware(&fw, fwctx);
		ret = brcmf_fw_complete_request(fw, ctx);
	}

	if (ret) {
		brcmf_fw_free_request(fwctx->req);
		fwctx->req = NULL;
	}
	fwctx->done(fwctx->dev, ret, fwctx->req);
	kfree(fwctx);
}

static void brcmf_fw_request_done_alt_path(const struct firmware *fw, void *ctx)
{
	struct brcmf_fw *fwctx = ctx;
	struct brcmf_fw_item *first = &fwctx->req->items[0];
	const char *board_type, *alt_path;
	int ret = 0;

	if (fw) {
		brcmf_fw_request_done(fw, ctx);
		return;
	}

	/* Try next board firmware */
	if (fwctx->board_index < ARRAY_SIZE(fwctx->req->board_types)) {
		board_type = fwctx->req->board_types[fwctx->board_index++];
		if (!board_type)
			goto fallback;
		alt_path = brcm_alt_fw_path(first->path, board_type);
		if (!alt_path)
			goto fallback;

		ret = firmware_request_nowait_nowarn(THIS_MODULE,
						     alt_path, fwctx->dev,
						     GFP_KERNEL, fwctx,
						     brcmf_fw_request_done_alt_path);
		kfree(alt_path);

		if (ret < 0)
			brcmf_fw_request_done(fw, ctx);
		return;
	}

fallback:
	/* Fall back to canonical path if board firmware not found */
	ret = request_firmware_nowait(THIS_MODULE, true, first->path,
				      fwctx->dev, GFP_KERNEL, fwctx,
				      brcmf_fw_request_done);

	if (ret < 0)
		brcmf_fw_request_done(fw, ctx);
}

static bool brcmf_fw_request_is_valid(struct brcmf_fw_request *req)
{
	struct brcmf_fw_item *item;
	int i;

	if (!req->n_items)
		return false;

	for (i = 0, item = &req->items[0]; i < req->n_items; i++, item++) {
		if (!item->path)
			return false;
	}
	return true;
}

static int brcmf_fw_request_nowait(struct brcmf_fw *fwctx,
				   const char *path, bool nowarn,
				   void (*cont)(const struct firmware *fw,
						void *ctx))
{
	if (nowarn)
		return firmware_request_nowait_nowarn(THIS_MODULE, path,
						      fwctx->dev, GFP_KERNEL,
						      fwctx, cont);

	return request_firmware_nowait(THIS_MODULE, true, path, fwctx->dev,
				       GFP_KERNEL, fwctx, cont);
}

static int
brcmf_fw_get_firmwares_submit(struct device *dev, struct brcmf_fw_request *req,
			      void (*fw_cb)(struct device *dev, int err,
					    struct brcmf_fw_request *req),
			      int (*submit)(struct brcmf_fw *fwctx,
					    const char *path, bool nowarn,
					    void (*cont)(const struct firmware *fw,
							 void *ctx)))
{
	struct brcmf_fw_item *first;
	struct brcmf_fw *fwctx;
	char *alt_path = NULL;
	int ret;

	if (!dev || !req || !fw_cb)
		return -EINVAL;

	brcmf_dbg(TRACE, "enter: dev=%s\n", dev_name(dev));

	if (!brcmf_fw_request_is_valid(req))
		return -EINVAL;

	first = &req->items[0];
	fwctx = kzalloc_obj(*fwctx);
	if (!fwctx)
		return -ENOMEM;

	fwctx->dev = dev;
	fwctx->req = req;
	fwctx->done = fw_cb;

	/* First try alternative board-specific path if any */
	if (fwctx->req->board_types[0])
		alt_path = brcm_alt_fw_path(first->path,
					    fwctx->req->board_types[0]);
	if (alt_path) {
		fwctx->board_index++;
		ret = submit(fwctx, alt_path, true,
			     brcmf_fw_request_done_alt_path);
		kfree(alt_path);
	} else {
		ret = submit(fwctx, first->path, false, brcmf_fw_request_done);
	}
	if (ret < 0) {
		kfree(fwctx);
		return ret;
	}

	return 0;
}

int brcmf_fw_get_firmwares(struct device *dev, struct brcmf_fw_request *req,
			   void (*fw_cb)(struct device *dev, int err,
					 struct brcmf_fw_request *req))
{
	return brcmf_fw_get_firmwares_submit(dev, req, fw_cb,
					     brcmf_fw_request_nowait);
}

struct brcmf_fw_request *
brcmf_fw_alloc_request(u32 chip, u32 chiprev,
		       const struct brcmf_firmware_mapping mapping_table[],
		       u32 table_size, struct brcmf_fw_name *fwnames,
		       u32 n_fwnames)
{
	struct brcmf_fw_request *fwreq;
	char chipname[12];
	const char *mp_path;
	size_t mp_path_len;
	u32 i, j;
	char end = '\0';

	if (chiprev >= BITS_PER_TYPE(u32)) {
		brcmf_err("Invalid chip revision %u\n", chiprev);
		return NULL;
	}

	for (i = 0; i < table_size; i++) {
		if (mapping_table[i].chipid == chip &&
		    mapping_table[i].revmask & BIT(chiprev))
			break;
	}

	brcmf_chip_name(chip, chiprev, chipname, sizeof(chipname));

	if (i == table_size) {
		brcmf_err("Unknown chip %s\n", chipname);
		return NULL;
	}

	fwreq = kzalloc_flex(*fwreq, items, n_fwnames);
	if (!fwreq)
		return NULL;

	brcmf_info("using %s for chip %s\n",
		   mapping_table[i].fw_base, chipname);

	mp_path = brcmf_mp_global.firmware_path;
	mp_path_len = strnlen(mp_path, BRCMF_FW_ALTPATH_LEN);
	if (mp_path_len)
		end = mp_path[mp_path_len - 1];

	fwreq->n_items = n_fwnames;

	for (j = 0; j < n_fwnames; j++) {
		fwreq->items[j].path = fwnames[j].path;
		fwnames[j].path[0] = '\0';
		/* check if firmware path is provided by module parameter */
		if (brcmf_mp_global.firmware_path[0] != '\0') {
			strscpy(fwnames[j].path, mp_path,
				BRCMF_FW_NAME_LEN);

			if (end != '/') {
				strlcat(fwnames[j].path, "/",
					BRCMF_FW_NAME_LEN);
			}
		}
		strlcat(fwnames[j].path, mapping_table[i].fw_base,
			BRCMF_FW_NAME_LEN);
		strlcat(fwnames[j].path, fwnames[j].extension,
			BRCMF_FW_NAME_LEN);
		fwreq->items[j].path = fwnames[j].path;
	}

	return fwreq;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && !defined(MODULE)
#include <kunit/test.h>

static bool brcmf_nvram_has_entry(const u8 *nvram, u32 len, const char *entry)
{
	size_t elen = strlen(entry);
	u32 pos = 0;

	if (len <= sizeof(u32))
		return false;
	len -= sizeof(u32);

	while (pos < len && nvram[pos] != '\0') {
		size_t slen = strnlen(&nvram[pos], len - pos);

		if (slen == elen && memcmp(&nvram[pos], entry, elen) == 0)
			return true;
		pos += slen + 1;
	}
	return false;
}

static void brcmf_nvram_check_token(struct kunit *test, const u8 *nvram, u32 len)
{
	u32 words;
	u32 expected;
	__le32 actual;

	KUNIT_ASSERT_GT(test, len, (u32)sizeof(u32));
	KUNIT_EXPECT_EQ(test, len % 4, 0U);
	words = (len - sizeof(u32)) / 4;
	expected = (~words << 16) | (words & 0x0000FFFF);
	memcpy(&actual, nvram + len - sizeof(u32), sizeof(actual));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(actual), expected);
}

static void brcmf_nvram_unterminated_comment_test(struct kunit *test)
{
	static const char comment_eof[] = "foo=1\n#unterminated";
	static const char only_comment[] = "#no_newline_no_nul";
	static const char nul_comment[] = "#comment\0bar=2\n";
	static const char bad_key_eof[] = "badkey";
	u32 nvram_len = 0;
	u8 *in, *out;

	/* Non-NUL-terminated trailing comment in exact-size allocation */
	in = kunit_kmalloc(test, sizeof(comment_eof) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, comment_eof, sizeof(comment_eof) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(comment_eof) - 1, &nvram_len,
				       0, 0, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "foo=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      BRCMF_FW_DEFAULT_BOARDREV));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Comment-only non-NUL-terminated buffer */
	in = kunit_kmalloc(test, sizeof(only_comment) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, only_comment, sizeof(only_comment) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(only_comment) - 1, &nvram_len,
				       0, 0, NULL);
	KUNIT_EXPECT_NULL(test, out);

	/* NUL-delimited comment must stop at NUL before later newline */
	in = kunit_kmalloc(test, sizeof(nul_comment) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, nul_comment, sizeof(nul_comment) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(nul_comment) - 1, &nvram_len,
				       0, 0, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "bar=2"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Unterminated invalid key at EOF */
	in = kunit_kmalloc(test, sizeof(bad_key_eof) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, bad_key_eof, sizeof(bad_key_eof) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(bad_key_eof) - 1, &nvram_len,
				       0, 0, NULL);
	KUNIT_EXPECT_NULL(test, out);
}

static void brcmf_nvram_multi_v1_headroom_test(struct kunit *test)
{
	static const char v1_short[] = "devpath0=pcie/0/1/\n0:a=1\n";
	static const u8 mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	u32 nvram_len = 0;
	u8 *in, *out;

	in = kunit_kmalloc(test, sizeof(v1_short) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v1_short, sizeof(v1_short) - 1);

	/* With strip_mac=true (adds boardrev + macaddr + pad + token) */
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_short) - 1, &nvram_len,
				       0, 1, mac);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      BRCMF_FW_DEFAULT_BOARDREV));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "macaddr=02:11:22:33:44:55"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* With strip_mac=false */
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_short) - 1, &nvram_len,
				       0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      BRCMF_FW_DEFAULT_BOARDREV));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Unmatched bus returns NULL cleanly */
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_short) - 1, &nvram_len,
				       0, 9, mac);
	KUNIT_EXPECT_NULL(test, out);
}

static void brcmf_nvram_multi_v2_bounds_and_headroom_test(struct kunit *test)
{
	static const char v2_underflow[] = "pcie/=1\n";
	static const char v2_equal_len[] = "pcie/0=1\n";
	static const char v2_short[] = "pcie/0/1/a=1\n";
	static const u8 mac[ETH_ALEN] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	u32 nvram_len = 0;
	u8 *in, *out;

	/* nvram_len (8) < strlen("pcie/0/1/") (9): must not underflow size_t */
	in = kunit_kmalloc(test, sizeof(v2_underflow) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v2_underflow, sizeof(v2_underflow) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v2_underflow) - 1, &nvram_len,
				       0, 1, mac);
	KUNIT_EXPECT_NULL(test, out);

	/* nvram_len (9) == strlen("pcie/0/1/") (9) */
	in = kunit_kmalloc(test, sizeof(v2_equal_len) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v2_equal_len, sizeof(v2_equal_len) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v2_equal_len) - 1, &nvram_len,
				       0, 1, mac);
	KUNIT_EXPECT_NULL(test, out);

	/* Short matching v2 entry with strip_mac=true (kmalloc-32 overflow case) */
	in = kunit_kmalloc(test, sizeof(v2_short) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v2_short, sizeof(v2_short) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v2_short) - 1, &nvram_len,
				       0, 1, mac);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      BRCMF_FW_DEFAULT_BOARDREV));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "macaddr=02:aa:bb:cc:dd:ee"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Same with strip_mac=false */
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v2_short) - 1, &nvram_len,
				       0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      BRCMF_FW_DEFAULT_BOARDREV));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);
}

static void brcmf_nvram_multi_v1_bus_prefix_and_bounds_test(struct kunit *test)
{
	static const char v1_prefix_collide[] =
		"devpath0=pcie/0/10/\ndevpath1=pcie/0/1/\n0:a=wrong\n1:a=right\n";
	static const char v1_trailing_devpath[] = "0:a=1\ndevpath0=pcie/0/1/\n";
	static const char v1_short_pci[] = "devpath0=pci/0/1/\n0:a=1\n";
	static const char v1_nondigit_id[] = "devpathX=pcie/0/1/\nX:a=1\n";
	static const char v1_no_trailing_slash[] = "devpath0=pcie/0/1\n0:a=1\n";
	u32 nvram_len = 0;
	u8 *in, *out;

	/* Bus 1 must not match devpath0=pcie/0/10/ before devpath1=pcie/0/1/. */
	in = kunit_kmalloc(test, sizeof(v1_prefix_collide) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v1_prefix_collide, sizeof(v1_prefix_collide) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_prefix_collide) - 1,
				       &nvram_len, 0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=right"));
	KUNIT_EXPECT_FALSE(test, brcmf_nvram_has_entry(out, nvram_len, "a=wrong"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Trailing devpath at the end of NVRAM must still be found. */
	in = kunit_kmalloc(test, sizeof(v1_trailing_devpath) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v1_trailing_devpath, sizeof(v1_trailing_devpath) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_trailing_devpath) - 1,
				       &nvram_len, 0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Short valid pci/ devpath + entry must not be rejected by length floor. */
	in = kunit_kmalloc(test, sizeof(v1_short_pci) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v1_short_pci, sizeof(v1_short_pci) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_short_pci) - 1,
				       &nvram_len, 0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Non-digit virtual IDs in devpathX must be rejected. */
	in = kunit_kmalloc(test, sizeof(v1_nondigit_id) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v1_nondigit_id, sizeof(v1_nondigit_id) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_nondigit_id) - 1,
				       &nvram_len, 0, 1, NULL);
	KUNIT_EXPECT_NULL(test, out);
	brcmf_fw_nvram_free(out);

	/* devpath without trailing slash at NUL boundary remains accepted. */
	in = kunit_kmalloc(test, sizeof(v1_no_trailing_slash) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v1_no_trailing_slash, sizeof(v1_no_trailing_slash) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_no_trailing_slash) - 1,
				       &nvram_len, 0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);
}

static void brcm_alt_fw_path_long_and_null_test(struct kunit *test)
{
	const size_t stem_len = BRCMF_FW_NAME_LEN + 32;
	char *long_path, *expected, *alt;

	KUNIT_EXPECT_NULL(test, brcm_alt_fw_path(NULL, "apple,j616"));
	KUNIT_EXPECT_NULL(test, brcm_alt_fw_path("brcm/foo.bin", NULL));
	KUNIT_EXPECT_NULL(test, brcm_alt_fw_path("brcm/noext", "apple,j616"));
	KUNIT_EXPECT_NULL(test, brcm_alt_fw_path(".hidden", "apple,j616"));

	alt = brcm_alt_fw_path("brcm/foo.bin", "apple,j616");
	KUNIT_ASSERT_NOT_NULL(test, alt);
	KUNIT_EXPECT_STREQ(test, alt, "brcm/foo.apple,j616.bin");
	kfree(alt);

	/* Stem longer than BRCMF_FW_NAME_LEN must not overflow stack or truncate. */
	long_path = kunit_kmalloc(test, stem_len + sizeof(".bin"), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, long_path);
	memset(long_path, 'a', stem_len);
	memcpy(long_path + stem_len, ".bin", sizeof(".bin"));

	expected = kunit_kmalloc(test, stem_len + sizeof(".board.bin"),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, expected);
	memset(expected, 'a', stem_len);
	memcpy(expected + stem_len, ".board.bin", sizeof(".board.bin"));

	alt = brcm_alt_fw_path(long_path, "board");
	KUNIT_ASSERT_NOT_NULL(test, alt);
	KUNIT_EXPECT_STREQ(test, alt, expected);
	kfree(alt);
}

static void brcmf_nvram_eof_value_and_headroom_test(struct kunit *test)
{
	static const char single_eof[] = "a=1";
	static const char boardrev_eof[] = "a=1\nboardrev=0x1102";
	static const char empty_val_eof[] = "a=";
	static const char v1_eof[] = "devpath0=pcie/0/1/\n0:a=1";
	static const char v2_eof[] = "pcie/0/1/a=1";
	static const u8 mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	u8 *in;
	void *out;
	u32 nvram_len = 0;

	/*
	 * Exact-sized EOF-terminated entry with strip_mac=true hits the +1 byte
	 * NUL headroom boundary (roundup + 4-byte token).
	 */
	in = kunit_kmalloc(test, sizeof(single_eof) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, single_eof, sizeof(single_eof) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(single_eof) - 1, &nvram_len,
				       0, 0, mac);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "boardrev=0xff"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "macaddr=02:11:22:33:44:55"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Final boardrev entry at EOF must be kept instead of dropped. */
	in = kunit_kmalloc(test, sizeof(boardrev_eof) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, boardrev_eof, sizeof(boardrev_eof) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(boardrev_eof) - 1, &nvram_len,
				       0, 0, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "boardrev=0x1102"));
	KUNIT_EXPECT_FALSE(test, brcmf_nvram_has_entry(out, nvram_len,
						       "boardrev=0xff"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Empty value at EOF behaves like an empty value before newline. */
	in = kunit_kmalloc(test, sizeof(empty_val_eof) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, empty_val_eof, sizeof(empty_val_eof) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(empty_val_eof) - 1, &nvram_len,
				       0, 0, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a="));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Multi-dev v1 and v2 final entries at EOF must also be preserved. */
	in = kunit_kmalloc(test, sizeof(v1_eof) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v1_eof, sizeof(v1_eof) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_eof) - 1, &nvram_len,
				       0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	in = kunit_kmalloc(test, sizeof(v2_eof) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v2_eof, sizeof(v2_eof) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v2_eof) - 1, &nvram_len,
				       0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "a=1"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);
}

static void brcmf_nvram_key_bounds_and_exact_match_test(struct kunit *test)
{
	static const char prefix_keys[] =
		"RAW1=drop\nRAW10=keep\nboardrev2=foo\n"
		"macaddr=aa:bb:cc:dd:ee:ff\nmacaddr2=11:22:33:44:55:66\n";
	static const char short_buf[] = "bo=1";
	static const char v1_brev2[] = "devpath0=pcie/0/1/\n0:boardrev2=1\n";
	static const char v2_brev2[] = "pcie/0/1/boardrev2=1\n";
	static const u8 mac[ETH_ALEN] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	u8 *in;
	void *out;
	u32 nvram_len = 0;

	/* Exact keys RAW1/boardrev/macaddr must not collide with longer keys. */
	in = kunit_kmalloc(test, sizeof(prefix_keys) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, prefix_keys, sizeof(prefix_keys) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(prefix_keys) - 1, &nvram_len,
				       0, 0, mac);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_FALSE(test, brcmf_nvram_has_entry(out, nvram_len,
						       "RAW1=drop"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "RAW10=keep"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "boardrev2=foo"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "boardrev=0xff"));
	KUNIT_EXPECT_FALSE(test,
			   brcmf_nvram_has_entry(out, nvram_len,
						 "macaddr=aa:bb:cc:dd:ee:ff"));
	KUNIT_EXPECT_TRUE(test,
			  brcmf_nvram_has_entry(out, nvram_len,
						"macaddr2=11:22:33:44:55:66"));
	KUNIT_EXPECT_TRUE(test,
			  brcmf_nvram_has_entry(out, nvram_len,
						"macaddr=02:aa:bb:cc:dd:ee"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Exact-sized short non-NUL buffer must not read past key_len. */
	in = kunit_kmalloc(test, sizeof(short_buf) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, short_buf, sizeof(short_buf) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(short_buf) - 1, &nvram_len,
				       0, 0, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len, "bo=1"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	/* Multi-dev v1/v2 boardrev detection must require exact 'boardrev='. */
	in = kunit_kmalloc(test, sizeof(v1_brev2) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v1_brev2, sizeof(v1_brev2) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v1_brev2) - 1, &nvram_len,
				       0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "boardrev2=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "boardrev=0xff"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);

	in = kunit_kmalloc(test, sizeof(v2_brev2) - 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	memcpy(in, v2_brev2, sizeof(v2_brev2) - 1);
	out = brcmf_fw_nvram_strip_mac(in, sizeof(v2_brev2) - 1, &nvram_len,
				       0, 1, NULL);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "boardrev2=1"));
	KUNIT_EXPECT_TRUE(test, brcmf_nvram_has_entry(out, nvram_len,
						      "boardrev=0xff"));
	brcmf_nvram_check_token(test, out, nvram_len);
	brcmf_fw_nvram_free(out);
}

struct brcmf_fw_submit_test_state {
	int ret;
	unsigned int submit_calls;
	unsigned int cb_calls;
	bool last_nowarn;
	char last_path[64];
	void (*last_cont)(const struct firmware *fw, void *ctx);
	struct brcmf_fw *captured_fwctx;
};

static struct brcmf_fw_submit_test_state *brcmf_fw_submit_state;

static int brcmf_fw_test_submit(struct brcmf_fw *fwctx, const char *path,
				bool nowarn,
				void (*cont)(const struct firmware *fw,
					     void *ctx))
{
	struct brcmf_fw_submit_test_state *st = brcmf_fw_submit_state;

	st->submit_calls++;
	st->last_nowarn = nowarn;
	st->last_cont = cont;
	strscpy(st->last_path, path, sizeof(st->last_path));
	if (st->ret == 0)
		st->captured_fwctx = fwctx;
	return st->ret;
}

static void brcmf_fw_test_done_cb(struct device *dev, int err,
				  struct brcmf_fw_request *req)
{
	brcmf_fw_submit_state->cb_calls++;
}

static void brcmf_fw_get_firmwares_submit_error_test(struct kunit *test)
{
	struct brcmf_fw_submit_test_state st = {};
	struct device dev = { .init_name = "brcmf-fw-test" };
	struct brcmf_fw_request *req;

	brcmf_fw_submit_state = &st;

	req = kunit_kzalloc(test, struct_size(req, items, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->n_items = 1;
	req->items[0].path = "brcm/brcmfmac4378b1-pcie.bin";
	req->items[0].type = BRCMF_FW_TYPE_BINARY;

	/* Invalid arguments must fail before touching dev or req. */
	KUNIT_EXPECT_EQ(test,
			brcmf_fw_get_firmwares_submit(NULL, req,
						      brcmf_fw_test_done_cb,
						      brcmf_fw_test_submit),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			brcmf_fw_get_firmwares_submit(&dev, NULL,
						      brcmf_fw_test_done_cb,
						      brcmf_fw_test_submit),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			brcmf_fw_get_firmwares_submit(&dev, req, NULL,
						      brcmf_fw_test_submit),
			-EINVAL);

	/*
	 * When async submission fails synchronously, return the error without
	 * invoking fw_cb synchronously or freeing caller-owned req.
	 */
	st.ret = -ENOMEM;
	KUNIT_EXPECT_EQ(test,
			brcmf_fw_get_firmwares_submit(&dev, req,
						      brcmf_fw_test_done_cb,
						      brcmf_fw_test_submit),
			-ENOMEM);
	KUNIT_EXPECT_EQ(test, st.submit_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.cb_calls, 0U);
	KUNIT_EXPECT_FALSE(test, st.last_nowarn);
	KUNIT_EXPECT_STREQ(test, st.last_path, "brcm/brcmfmac4378b1-pcie.bin");
	KUNIT_EXPECT_TRUE(test, st.last_cont == brcmf_fw_request_done);
	KUNIT_EXPECT_EQ(test, req->n_items, 1U);

	/* Same behavior on the board-specific alt_path submission error path. */
	req->board_types[0] = "apple,j313";
	st.ret = -EFAULT;
	KUNIT_EXPECT_EQ(test,
			brcmf_fw_get_firmwares_submit(&dev, req,
						      brcmf_fw_test_done_cb,
						      brcmf_fw_test_submit),
			-EFAULT);
	KUNIT_EXPECT_EQ(test, st.submit_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.cb_calls, 0U);
	KUNIT_EXPECT_TRUE(test, st.last_nowarn);
	KUNIT_EXPECT_STREQ(test, st.last_path,
			   "brcm/brcmfmac4378b1-pcie.apple,j313.bin");
	KUNIT_EXPECT_TRUE(test,
			  st.last_cont == brcmf_fw_request_done_alt_path);

	/* Success path transfers fwctx ownership to the async callback. */
	st.ret = 0;
	KUNIT_EXPECT_EQ(test,
			brcmf_fw_get_firmwares_submit(&dev, req,
						      brcmf_fw_test_done_cb,
						      brcmf_fw_test_submit),
			0);
	KUNIT_ASSERT_NOT_NULL(test, st.captured_fwctx);
	KUNIT_EXPECT_EQ(test, st.cb_calls, 0U);
	kfree(st.captured_fwctx);
	brcmf_fw_submit_state = NULL;
}

static struct kunit_case brcmf_nvram_parse_cases[] = {
	KUNIT_CASE(brcmf_nvram_unterminated_comment_test),
	KUNIT_CASE(brcmf_nvram_multi_v1_headroom_test),
	KUNIT_CASE(brcmf_nvram_multi_v2_bounds_and_headroom_test),
	KUNIT_CASE(brcmf_nvram_multi_v1_bus_prefix_and_bounds_test),
	KUNIT_CASE(brcm_alt_fw_path_long_and_null_test),
	KUNIT_CASE(brcmf_nvram_eof_value_and_headroom_test),
	KUNIT_CASE(brcmf_nvram_key_bounds_and_exact_match_test),
	KUNIT_CASE(brcmf_fw_get_firmwares_submit_error_test),
	{}
};

static struct kunit_suite brcmf_nvram_parse_suite = {
	.name = "brcmfmac-nvram-parse",
	.test_cases = brcmf_nvram_parse_cases,
};

kunit_test_suite(brcmf_nvram_parse_suite);
#endif
