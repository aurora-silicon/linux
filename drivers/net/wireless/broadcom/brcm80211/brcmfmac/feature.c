// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */

#include <linux/netdevice.h>
#include <linux/module.h>

#include <brcm_hw_ids.h>
#include <brcmu_wifi.h>
#include "core.h"
#include "bus.h"
#include "debug.h"
#include "fwil.h"
#include "fwil_types.h"
#include "fwvid.h"
#include "feature.h"
#include "common.h"
#include "pno.h"
#include "scan_param.h"
#include "join_param.h"

/* MIN branch version supporting join iovar versioning */
#define MIN_JOINEXT_V1_FW_MAJOR 17u
/* Branch/es supporting join iovar versioning prior to
 * MIN_JOINEXT_V1_FW_MAJOR
 */
#define MIN_JOINEXT_V1_BR2_FW_MAJOR      16
#define MIN_JOINEXT_V1_BR2_FW_MINOR      1

#define MIN_JOINEXT_V1_BR1_FW_MAJOR      14
#define MIN_JOINEXT_V1_BR1_FW_MINOR_2    2
#define MIN_JOINEXT_V1_BR1_FW_MINOR_4    4

/*
 * expand feature list to array of feature strings.
 */
#define BRCMF_FEAT_DEF(_f) \
	#_f,
static const char *brcmf_feat_names[] = {
	BRCMF_FEAT_LIST
};
#undef BRCMF_FEAT_DEF

struct brcmf_feat_fwcap {
	enum brcmf_feat_id feature;
	const char * const fwcap_id;
};

static const struct brcmf_feat_fwcap brcmf_fwcap_map[] = {
	{ BRCMF_FEAT_MBSS, "mbss" },
	{ BRCMF_FEAT_MCHAN, "mchan" },
	{ BRCMF_FEAT_P2P, "p2p" },
	{ BRCMF_FEAT_MONITOR, "monitor" },
	{ BRCMF_FEAT_MONITOR_FLAG, "rtap" },
	{ BRCMF_FEAT_MONITOR_FMT_RADIOTAP, "rtap" },
	{ BRCMF_FEAT_DOT11H, "802.11h" },
	{ BRCMF_FEAT_SAE, "sae" },
	{ BRCMF_FEAT_FWAUTH, "idauth" },
	{ BRCMF_FEAT_SAE_EXT, "sae_ext" },
	{ BRCMF_FEAT_GCMP, "gcmp" },
	{ BRCMF_FEAT_LPAS, "lpas" },
	{ BRCMF_FEAT_FBT, "fbt" },
	{ BRCMF_FEAT_OKC, "okc" },
};

#ifdef DEBUG
/*
 * expand quirk list to array of quirk strings.
 */
#define BRCMF_QUIRK_DEF(_q) \
	#_q,
static const char * const brcmf_quirk_names[] = {
	BRCMF_QUIRK_LIST
};
#undef BRCMF_QUIRK_DEF

/**
 * brcmf_feat_debugfs_read() - expose feature info to debugfs.
 *
 * @seq: sequence for debugfs entry.
 * @data: raw data pointer.
 */
static int brcmf_feat_debugfs_read(struct seq_file *seq, void *data)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(seq->private);
	u32 feats;
	u32 quirks;
	int id;

	if (!bus_if || !bus_if->drvr)
		return -ENODEV;

	feats = bus_if->drvr->feat_flags;
	quirks = bus_if->drvr->chip_quirks;

	seq_printf(seq, "Features: %08x\n", feats);
	for (id = 0; id < BRCMF_FEAT_LAST; id++)
		if (feats & BIT(id))
			seq_printf(seq, "\t%s\n", brcmf_feat_names[id]);
	seq_printf(seq, "\nQuirks:   %08x\n", quirks);
	for (id = 0; id < BRCMF_FEAT_QUIRK_LAST; id++)
		if (quirks & BIT(id))
			seq_printf(seq, "\t%s\n", brcmf_quirk_names[id]);
	return 0;
}
#else
static int brcmf_feat_debugfs_read(struct seq_file *seq, void *data)
{
	return 0;
}
#endif /* DEBUG */

struct brcmf_feat_fwfeat {
	const char * const fwid;
	u32 feat_flags;
};

static const struct brcmf_feat_fwfeat brcmf_feat_fwfeat_map[] = {
	/* brcmfmac43602-pcie.ap.bin from linux-firmware.git commit ea1178515b88 */
	{ "01-6cb8e269", BIT(BRCMF_FEAT_MONITOR) },
	/* brcmfmac4366b-pcie.bin from linux-firmware.git commit 52442afee990 */
	{ "01-c47a91a4", BIT(BRCMF_FEAT_MONITOR) },
	/* brcmfmac4366b-pcie.bin from linux-firmware.git commit 211de1679a68 */
	{ "01-801fb449", BIT(BRCMF_FEAT_MONITOR_FMT_HW_RX_HDR) },
	/* brcmfmac4366c-pcie.bin from linux-firmware.git commit 211de1679a68 */
	{ "01-d2cbb8fd", BIT(BRCMF_FEAT_MONITOR_FMT_HW_RX_HDR) },
};

static void brcmf_feat_firmware_overrides(struct brcmf_pub *drv)
{
	const struct brcmf_feat_fwfeat *e;
	u32 feat_flags = 0;
	size_t fwver_len;
	int i;

	if (!drv)
		return;

	fwver_len = strnlen(drv->fwver, sizeof(drv->fwver));

	/* This WCC build advertises idauth but stalls after association. */
	if (drv->bus_if && drv->bus_if->fwvid == BRCMF_FWVENDOR_WCC &&
	    fwver_len == sizeof("01-875a2d8a") - 1 &&
	    !memcmp(drv->fwver, "01-875a2d8a", fwver_len))
		drv->feat_flags &= ~BIT(BRCMF_FEAT_FWAUTH);
	for (i = 0; i < ARRAY_SIZE(brcmf_feat_fwfeat_map); i++) {
		e = &brcmf_feat_fwfeat_map[i];
		if (strlen(e->fwid) == fwver_len &&
		    !memcmp(e->fwid, drv->fwver, fwver_len)) {
			feat_flags = e->feat_flags;
			break;
		}
	}

	if (!feat_flags)
		return;

	for (i = 0; i < BRCMF_FEAT_LAST; i++)
		if (feat_flags & BIT(i))
			brcmf_dbg(INFO, "enabling firmware feature: %s\n",
				  brcmf_feat_names[i]);
	drv->feat_flags |= feat_flags;
}

struct brcmf_feat_wlcfeat {
	u16 min_ver_major;
	u16 min_ver_minor;
	u32 feat_flags;
};

static const struct brcmf_feat_wlcfeat brcmf_feat_wlcfeat_map[] = {
	{ 12, 0, BIT(BRCMF_FEAT_PMKID_V2) },
	{ 13, 0, BIT(BRCMF_FEAT_PMKID_V3) }
};

static void brcmf_feat_wlc_version_overrides(struct brcmf_pub *drv)
{
	struct brcmf_if *ifp = brcmf_get_ifp(drv, 0);
	const struct brcmf_feat_wlcfeat *e;
	struct brcmf_wlc_version_le ver = {};
	u32 feat_flags = 0;
	int i, err, major, minor;

	if (!ifp)
		return;

	err = brcmf_fil_iovar_data_get(ifp, "wlc_ver", &ver, sizeof(ver));
	if (err)
		return;

	major = le16_to_cpu(ver.wlc_ver_major);
	minor = le16_to_cpu(ver.wlc_ver_minor);

	brcmf_dbg(INFO, "WLC version: %d.%d\n", major, minor);

	for (i = 0; i < ARRAY_SIZE(brcmf_feat_wlcfeat_map); i++) {
		e = &brcmf_feat_wlcfeat_map[i];
		if (major > e->min_ver_major ||
		    (major == e->min_ver_major &&
		     minor >= e->min_ver_minor)) {
			feat_flags |= e->feat_flags;
		}
	}

	if (!feat_flags)
		return;

	for (i = 0; i < BRCMF_FEAT_LAST; i++)
		if (feat_flags & BIT(i))
			brcmf_dbg(INFO, "enabling firmware feature: %s\n",
				  brcmf_feat_names[i]);
	drv->feat_flags |= feat_flags;
}

static bool brcmf_feat_iovar_supported(s32 err, s32 fwerr)
{
	if (err == 0 && fwerr == 0)
		return true;

	return err == -EBADE && fwerr < 0 && fwerr != -BRCMF_FW_UNSUPPORTED;
}

/**
 * brcmf_feat_iovar_int_get() - determine feature through iovar query.
 *
 * @ifp: interface to query.
 * @id: feature id.
 * @name: iovar name.
 */
static void brcmf_feat_iovar_int_get(struct brcmf_if *ifp,
				     enum brcmf_feat_id id, char *name)
{
	u32 data = 0;
	s32 fwerr = 0;
	int err;

	if (!ifp || !ifp->drvr || !ifp->drvr->bus_if || !name ||
	    (unsigned int)id >= BRCMF_FEAT_LAST)
		return;

	if (ifp->drvr->bus_if->state != BRCMF_BUS_UP) {
		brcmf_dbg(TRACE, "%s feature check skipped: bus not up\n",
			  brcmf_feat_names[id]);
		return;
	}

	err = brcmf_fil_iovar_int_get_fwerr(ifp, name, &data, &fwerr);
	if (ifp->drvr->bus_if->state == BRCMF_BUS_UP &&
	    brcmf_feat_iovar_supported(err, fwerr)) {
		brcmf_dbg(INFO, "enabling feature: %s\n", brcmf_feat_names[id]);
		ifp->drvr->feat_flags |= BIT(id);
	} else {
		brcmf_dbg(TRACE, "%s feature check failed: err=%d fwerr=%d\n",
			  brcmf_feat_names[id], err, fwerr);
	}
}

static void brcmf_feat_iovar_data_set(struct brcmf_if *ifp,
				      enum brcmf_feat_id id, char *name,
				      const void *data, size_t len)
{
	s32 fwerr = 0;
	int err;

	if (!ifp || !ifp->drvr || !ifp->drvr->bus_if || !name ||
	    len > U32_MAX || (unsigned int)id >= BRCMF_FEAT_LAST)
		return;

	if (ifp->drvr->bus_if->state != BRCMF_BUS_UP) {
		brcmf_dbg(TRACE, "%s feature check skipped: bus not up\n",
			  brcmf_feat_names[id]);
		return;
	}

	err = brcmf_fil_iovar_data_set_fwerr(ifp, name, data, len, &fwerr);
	if (ifp->drvr->bus_if->state == BRCMF_BUS_UP &&
	    brcmf_feat_iovar_supported(err, fwerr)) {
		brcmf_dbg(INFO, "enabling feature: %s\n", brcmf_feat_names[id]);
		ifp->drvr->feat_flags |= BIT(id);
	} else {
		brcmf_dbg(TRACE, "%s feature check failed: err=%d fwerr=%d\n",
			  brcmf_feat_names[id], err, fwerr);
	}
}

#define MAX_CAPS_BUFFER_SIZE	768
static void brcmf_feat_firmware_capabilities(struct brcmf_if *ifp)
{
	struct brcmf_pub *drvr = ifp->drvr;
	char caps[MAX_CAPS_BUFFER_SIZE + 1] = {};
	char *cap, *next = caps;
	enum brcmf_feat_id id;
	int i, err;

	err = brcmf_fil_iovar_data_get(ifp, "cap", caps, sizeof(caps) - 1);
	if (err) {
		bphy_err(drvr, "could not get firmware cap (%d)\n", err);
		return;
	}
	caps[sizeof(caps) - 1] = '\0';

	brcmf_dbg(INFO, "[ %s]\n", caps);

	while ((cap = strsep(&next, " \t\r\n")) != NULL) {
		if (!*cap)
			continue;

		for (i = 0; i < ARRAY_SIZE(brcmf_fwcap_map); i++) {
			if (strcmp(cap, brcmf_fwcap_map[i].fwcap_id))
				continue;
			id = brcmf_fwcap_map[i].feature;
			brcmf_dbg(INFO, "enabling feature: %s\n",
				  brcmf_feat_names[id]);
			drvr->feat_flags |= BIT(id);
		}
	}
}

/**
 * brcmf_feat_fwcap_debugfs_read() - expose firmware capabilities to debugfs.
 *
 * @seq: sequence for debugfs entry.
 * @data: raw data pointer.
 */
static int brcmf_feat_fwcap_debugfs_read(struct seq_file *seq, void *data)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(seq->private);
	struct brcmf_pub *drvr;
	struct brcmf_if *ifp;
	char caps[MAX_CAPS_BUFFER_SIZE + 1] = { };
	char *tmp;
	int err;

	if (!bus_if || !bus_if->drvr)
		return -ENODEV;

	drvr = bus_if->drvr;
	ifp = brcmf_get_ifp(drvr, 0);
	if (!ifp)
		return -ENODEV;

	err = brcmf_fil_iovar_data_get(ifp, "cap", caps, sizeof(caps) - 1);
	if (err) {
		bphy_err(drvr, "could not get firmware cap (%d)\n", err);
		return err;
	}
	caps[sizeof(caps) - 1] = '\0';

	/* Put every capability in a new line */
	for (tmp = caps; *tmp; tmp++) {
		if (*tmp == ' ')
			*tmp = '\n';
	}

	/* Usually there is a space at the end of capabilities string */
	seq_printf(seq, "%s", caps);
	/* So make sure we don't print two line breaks */
	if (tmp > caps && *(tmp - 1) != '\n')
		seq_printf(seq, "\n");

	return 0;
}

int brcmf_feat_attach(struct brcmf_pub *drvr)
{
	struct brcmf_if *ifp;
	struct brcmf_join_version_le join_ver = {};
	struct brcmf_scan_version_le scan_ver = {};
	struct brcmf_pno_macaddr_le pfn_mac = {};
	struct brcmf_gscan_config gscan_cfg;
	u32 wowl_cap = 0;
	s32 err;

	if (!drvr || !drvr->bus_if)
		return -EINVAL;

	ifp = brcmf_get_ifp(drvr, 0);
	if (!ifp)
		return -ENODEV;

	brcmf_feat_firmware_capabilities(ifp);
	memset(&gscan_cfg, 0, sizeof(gscan_cfg));
	if (drvr->bus_if->chip != BRCM_CC_43430_CHIP_ID &&
	    drvr->bus_if->chip != BRCM_CC_4345_CHIP_ID &&
	    drvr->bus_if->chip != BRCM_CC_43454_CHIP_ID &&
	    drvr->bus_if->chip != CY_CC_43439_CHIP_ID)
		brcmf_feat_iovar_data_set(ifp, BRCMF_FEAT_GSCAN,
					  "pfn_gscan_cfg",
					  &gscan_cfg, sizeof(gscan_cfg));
	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_PNO, "pfn");
	if (drvr->bus_if->wowl_transport && drvr->bus_if->wowl_wake) {
		u32 wowl = 0;

		/* A usable WoWLAN path needs both firmware iovars. Keep the
		 * firmware error intact so every failure, not just UNSUPPORTED,
		 * suppresses capability advertisement.
		 */
		ifp->fwil_fwerr = true;
		err = brcmf_fil_iovar_int_get(ifp, "wowl", &wowl);
		if (!err)
			err = brcmf_fil_iovar_int_get(ifp, "wowl_cap", &wowl_cap);
		ifp->fwil_fwerr = false;
		if (!err) {
			drvr->feat_flags |= BIT(BRCMF_FEAT_WOWL) |
					    BIT(BRCMF_FEAT_WOWL_ARP_ND);
			if (wowl_cap & BRCMF_WOWL_PFN_FOUND)
				drvr->feat_flags |= BIT(BRCMF_FEAT_WOWL_ND);
			if (wowl_cap & BRCMF_WOWL_GTK_FAILURE)
				drvr->feat_flags |= BIT(BRCMF_FEAT_WOWL_GTK);
			brcmf_dbg(INFO, "enabling feature: %s\n",
				  brcmf_feat_names[BRCMF_FEAT_WOWL]);
		} else {
			brcmf_dbg(TRACE, "WOWL feature check failed: %d\n", err);
		}
	}
	/* MBSS does not work for all chips */
	switch (drvr->bus_if->chip) {
	case BRCM_CC_4330_CHIP_ID:
	case BRCM_CC_43362_CHIP_ID:
		ifp->drvr->feat_flags &= ~BIT(BRCMF_FEAT_MBSS);
		break;
	default:
		break;
	}
	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_RSDB, "rsdb_mode");
	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_TDLS, "tdls_enable");
	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_MFP, "mfp");
	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_DUMP_OBSS, "dump_obss");
	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_EVENT_MSGS_EXT, "event_msgs_ext");

	pfn_mac.version = BRCMF_PFN_MACADDR_CFG_VER;
	err = brcmf_fil_iovar_data_get(ifp, "pfn_macaddr", &pfn_mac,
				       sizeof(pfn_mac));
	if (!err)
		ifp->drvr->feat_flags |= BIT(BRCMF_FEAT_SCAN_RANDOM_MAC);

	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_FWSUP, "sup_wpa");

	err = brcmf_fil_iovar_data_get(ifp, "join_ver", &join_ver, sizeof(join_ver));
	if (!err) {
		u16 ver = le16_to_cpu(join_ver.join_ver_major);

		if (ver > U8_MAX)
			err = -EINVAL;
		else
			err = brcmf_join_param_setup_for_version(drvr, ver);
	} else {
		/* Default to version 0, unless it is one of the firmware branches
		 * that doesn't have a join_ver iovar but are still version 1 */
		u8 version = 0;
		struct brcmf_wlc_version_le ver = {};
		err = brcmf_fil_iovar_data_get(ifp, "wlc_ver", &ver,
					       sizeof(ver));
		if (!err) {
			u16 major = le16_to_cpu(ver.wlc_ver_major);
			u16 minor = le16_to_cpu(ver.wlc_ver_minor);
			if (((major == MIN_JOINEXT_V1_BR1_FW_MAJOR) &&
			     ((minor == MIN_JOINEXT_V1_BR1_FW_MINOR_2) ||
			      (minor == MIN_JOINEXT_V1_BR1_FW_MINOR_4))) ||
			    ((major == MIN_JOINEXT_V1_BR2_FW_MAJOR) &&
			     (minor >= MIN_JOINEXT_V1_BR2_FW_MINOR)) ||
			    (major >= MIN_JOINEXT_V1_FW_MAJOR)) {
				version = 1;
			}
		}
		err = brcmf_join_param_setup_for_version(drvr, version);
	}
	if (err) {
		bphy_err(drvr, "Error setting up join structure handler: %d\n",
			 err);
		return err;
	}
	err = brcmf_fil_iovar_data_get(ifp, "scan_ver", &scan_ver,
				       sizeof(scan_ver));
	if (!err) {
		u16 ver = le16_to_cpu(scan_ver.scan_ver_major);

		if (ver > U8_MAX)
			err = -EINVAL;
		else
			err = brcmf_scan_param_setup_for_version(drvr, ver);
	} else {
		/* Default to version 1. */
		err = brcmf_scan_param_setup_for_version(drvr, 1);
	}
	if (err) {
		bphy_err(drvr, "Error setting up scan structure handler: %d\n",
			 err);
		return err;
	}
	/* The firmware can't be asked for its PFN version. Start with 2;
	 * brcmf_pno_config() moves to 3 if the firmware refuses it.
	 */
	err = brcmf_pno_setup_for_version(drvr, 2);
	if (err) {
		bphy_err(drvr, "Error setting up escan structure handler: %d\n",
			 err);
		return err;
	}

	brcmf_feat_wlc_version_overrides(drvr);
	brcmf_feat_firmware_overrides(drvr);

	if (drvr->vops)
		brcmf_fwvid_feat_attach(ifp);
	if (drvr->settings && drvr->settings->feature_disable) {
		brcmf_dbg(INFO, "Features: 0x%02x, disable: 0x%02x\n",
			  ifp->drvr->feat_flags,
			  drvr->settings->feature_disable);
		ifp->drvr->feat_flags &= ~drvr->settings->feature_disable;
	}

	/* set chip related quirks */
	switch (drvr->bus_if->chip) {
	case BRCM_CC_43236_CHIP_ID:
		drvr->chip_quirks |= BIT(BRCMF_FEAT_QUIRK_AUTO_AUTH);
		break;
	case BRCM_CC_4329_CHIP_ID:
		drvr->chip_quirks |= BIT(BRCMF_FEAT_QUIRK_NEED_MPC);
		break;
	default:
		/* no quirks */
		break;
	}
	return 0;
}

void brcmf_feat_debugfs_create(struct brcmf_pub *drvr)
{
	brcmf_debugfs_add_entry(drvr, "features", brcmf_feat_debugfs_read);
	brcmf_debugfs_add_entry(drvr, "fwcap", brcmf_feat_fwcap_debugfs_read);
}

bool brcmf_feat_is_enabled(struct brcmf_if *ifp, enum brcmf_feat_id id)
{
	if (!ifp || !ifp->drvr || (unsigned int)id >= BRCMF_FEAT_LAST)
		return false;

	return (ifp->drvr->feat_flags & BIT(id));
}

bool brcmf_feat_is_quirk_enabled(struct brcmf_if *ifp,
				 enum brcmf_feat_quirk quirk)
{
	if (!ifp || !ifp->drvr || (unsigned int)quirk >= BRCMF_FEAT_QUIRK_LAST)
		return false;

	return (ifp->drvr->chip_quirks & BIT(quirk));
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>
#include <linux/seq_file.h>
#include <net/cfg80211.h>
#include "proto.h"

struct brcmf_feat_kunit_ctx {
	u32 cap_payload_len;
	u8 last_wlc_ver_in[sizeof(struct brcmf_wlc_version_le)];
	u32 last_wlc_ver_len;
	u8 last_pfn_in[sizeof(__le32)];
	u32 last_pfn_len;
	bool fill_cap_unterminated;
	bool override_query;
	int query_ret;
	int query_fwerr;
	int set_ret;
	int set_fwerr;
	bool provide_join_ver;
	u16 join_ver_major;
	bool provide_scan_ver;
	u16 scan_ver_major;
};

static struct brcmf_feat_kunit_ctx brcmf_feat_kunit_state;

static int brcmf_feat_kunit_query_dcmd(struct brcmf_pub *drvr, int ifidx,
				       uint cmd, void *buf, uint len,
				       int *fwerr)
{
	char *name = buf;
	size_t namelen;
	u8 *payload;
	u32 payload_len;

	if (fwerr)
		*fwerr = 0;

	if (cmd != BRCMF_C_GET_VAR || !len)
		return -EINVAL;

	if (brcmf_feat_kunit_state.override_query) {
		if (fwerr)
			*fwerr = brcmf_feat_kunit_state.query_fwerr;
		return brcmf_feat_kunit_state.query_ret;
	}

	namelen = strnlen(name, len);
	if (namelen >= len)
		return -EINVAL;

	payload = (u8 *)buf + namelen + 1;
	payload_len = len - namelen - 1;

	if (!strcmp(name, "cap")) {
		brcmf_feat_kunit_state.cap_payload_len = payload_len;
		if (brcmf_feat_kunit_state.fill_cap_unterminated &&
		    payload_len <= MAX_CAPS_BUFFER_SIZE) {
			memset(buf, 'a', payload_len);
		} else if (payload_len) {
			memset(buf, 'a', payload_len - 1);
			((u8 *)buf)[payload_len - 1] = '\0';
		}
		return 0;
	}

	if (!strcmp(name, "wlc_ver")) {
		u32 copy = min_t(u32, payload_len,
				 sizeof(brcmf_feat_kunit_state.last_wlc_ver_in));

		memcpy(brcmf_feat_kunit_state.last_wlc_ver_in, payload, copy);
		brcmf_feat_kunit_state.last_wlc_ver_len = copy;
		memset(buf, 0, len);
		return 0;
	}

	if (!strcmp(name, "pfn")) {
		u32 copy = min_t(u32, payload_len,
				 sizeof(brcmf_feat_kunit_state.last_pfn_in));

		memcpy(brcmf_feat_kunit_state.last_pfn_in, payload, copy);
		brcmf_feat_kunit_state.last_pfn_len = copy;
		memset(buf, 0, len);
		return 0;
	}

	if (!strcmp(name, "join_ver") &&
	    brcmf_feat_kunit_state.provide_join_ver &&
	    len >= sizeof(struct brcmf_join_version_le)) {
		struct brcmf_join_version_le jv = {
			.join_ver_major = cpu_to_le16(brcmf_feat_kunit_state.join_ver_major),
		};

		memcpy(buf, &jv, sizeof(jv));
		return 0;
	}

	if (!strcmp(name, "scan_ver") &&
	    brcmf_feat_kunit_state.provide_scan_ver &&
	    len >= sizeof(struct brcmf_scan_version_le)) {
		struct brcmf_scan_version_le sv = {
			.scan_ver_major = cpu_to_le16(brcmf_feat_kunit_state.scan_ver_major),
		};

		memcpy(buf, &sv, sizeof(sv));
		return 0;
	}

	if (fwerr)
		*fwerr = -BRCMF_FW_UNSUPPORTED;
	return 0;
}

static int brcmf_feat_kunit_query_dcmd_len(struct brcmf_pub *drvr, int ifidx,
					   uint cmd, void *buf, uint len,
					   int *fwerr, u32 *ret_len)
{
	if (ret_len)
		*ret_len = len;

	return brcmf_feat_kunit_query_dcmd(drvr, ifidx, cmd, buf, len, fwerr);
}

static int brcmf_feat_kunit_set_dcmd(struct brcmf_pub *drvr, int ifidx,
				     uint cmd, void *buf, uint len,
				     int *fwerr)
{
	if (fwerr)
		*fwerr = brcmf_feat_kunit_state.set_fwerr;
	return brcmf_feat_kunit_state.set_ret;
}

static noinline void brcmf_feat_kunit_poison_stack(void)
{
	u8 junk[256];

	memset(junk, 0x5a, sizeof(junk));
	barrier_data(junk);
}

static void brcmf_feat_kunit_init_env(struct kunit *test,
				      struct brcmf_pub **drvr_out,
				      struct brcmf_bus **bus_out,
				      struct brcmf_if **ifp_out,
				      struct device **dev_out)
{
	struct brcmf_pub *drvr;
	struct wiphy *wiphy;
	struct brcmf_bus *bus;
	struct brcmf_proto *proto;
	struct brcmf_if *ifp;
	struct device *dev;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	wiphy = kunit_kzalloc(test, sizeof(*wiphy), GFP_KERNEL);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	ifp = kunit_kzalloc(test, sizeof(*ifp), GFP_KERNEL);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, proto);
	KUNIT_ASSERT_NOT_NULL(test, ifp);
	KUNIT_ASSERT_NOT_NULL(test, dev);

	wiphy->dev.init_name = "brcmf-feat-kunit";
	mutex_init(&drvr->proto_block);
	proto->query_dcmd = brcmf_feat_kunit_query_dcmd;
	proto->set_dcmd = brcmf_feat_kunit_set_dcmd;
	drvr->wiphy = wiphy;
	drvr->proto = proto;
	drvr->bus_if = bus;
	bus->drvr = drvr;
	bus->state = BRCMF_BUS_UP;
	bus->dev = dev;
	dev_set_drvdata(dev, bus);

	ifp->drvr = drvr;
	ifp->ifidx = 0;
	drvr->iflist[0] = ifp;

	memset(&brcmf_feat_kunit_state, 0, sizeof(brcmf_feat_kunit_state));

	*drvr_out = drvr;
	*bus_out = bus;
	*ifp_out = ifp;
	*dev_out = dev;
}

static void brcmf_feat_fwcap_debugfs_reserves_nul_test(struct kunit *test)
{
	struct brcmf_pub *drvr;
	struct brcmf_bus *bus;
	struct brcmf_if *ifp;
	struct device *dev;
	struct seq_file seq = {};
	char *out;
	int err;

	brcmf_feat_kunit_init_env(test, &drvr, &bus, &ifp, &dev);
	out = kunit_kzalloc(test, MAX_CAPS_BUFFER_SIZE + 64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, out);

	seq.buf = out;
	seq.size = MAX_CAPS_BUFFER_SIZE + 64;
	seq.private = dev;
	brcmf_feat_kunit_state.fill_cap_unterminated = true;

	err = brcmf_feat_fwcap_debugfs_read(&seq, NULL);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_LE(test, brcmf_feat_kunit_state.cap_payload_len,
			(u32)MAX_CAPS_BUFFER_SIZE);
	KUNIT_EXPECT_EQ(test, seq.count, (size_t)MAX_CAPS_BUFFER_SIZE + 1);
}

static void brcmf_feat_iovar_get_zero_init_test(struct kunit *test)
{
	struct brcmf_pub *drvr;
	struct brcmf_bus *bus;
	struct brcmf_if *ifp;
	struct device *dev;
	u8 zero_ver[sizeof(struct brcmf_wlc_version_le)] = {};
	u8 zero_pfn[sizeof(__le32)] = {};

	brcmf_feat_kunit_init_env(test, &drvr, &bus, &ifp, &dev);

	brcmf_feat_kunit_poison_stack();
	brcmf_feat_wlc_version_overrides(drvr);
	KUNIT_EXPECT_EQ(test, brcmf_feat_kunit_state.last_wlc_ver_len,
			(u32)sizeof(zero_ver));
	KUNIT_EXPECT_MEMEQ(test, brcmf_feat_kunit_state.last_wlc_ver_in,
			   zero_ver, sizeof(zero_ver));

	brcmf_feat_kunit_poison_stack();
	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_PNO, "pfn");
	KUNIT_EXPECT_EQ(test, brcmf_feat_kunit_state.last_pfn_len,
			(u32)sizeof(zero_pfn));
	KUNIT_EXPECT_MEMEQ(test, brcmf_feat_kunit_state.last_pfn_in,
			   zero_pfn, sizeof(zero_pfn));
}

static void brcmf_feat_is_enabled_bounds_test(struct kunit *test)
{
	struct brcmf_pub *drvr;
	struct brcmf_bus *bus;
	struct brcmf_if *ifp;
	struct device *dev;

	brcmf_feat_kunit_init_env(test, &drvr, &bus, &ifp, &dev);
	drvr->feat_flags = ~0U;
	drvr->chip_quirks = ~0U;

	KUNIT_EXPECT_TRUE(test, brcmf_feat_is_enabled(ifp, BRCMF_FEAT_MBSS));
	KUNIT_EXPECT_FALSE(test, brcmf_feat_is_enabled(ifp, BRCMF_FEAT_LAST));
	KUNIT_EXPECT_FALSE(test,
			   brcmf_feat_is_enabled(ifp, (enum brcmf_feat_id)31));
	KUNIT_EXPECT_TRUE(test,
			  brcmf_feat_is_quirk_enabled(ifp,
						      BRCMF_FEAT_QUIRK_AUTO_AUTH));
	KUNIT_EXPECT_FALSE(test,
			   brcmf_feat_is_quirk_enabled(ifp,
						       BRCMF_FEAT_QUIRK_LAST));
}

static void brcmf_feat_wcc_fwauth_test(struct kunit *test)
{
	u32 sta = BIT(BRCMF_FEAT_FWSUP) | BIT(BRCMF_FEAT_SAE);
	u32 both = sta | BIT(BRCMF_FEAT_FWAUTH);
	struct brcmf_pub *drvr;
	struct brcmf_bus *bus;
	struct brcmf_if *ifp;
	struct device *dev;

	brcmf_feat_kunit_init_env(test, &drvr, &bus, &ifp, &dev);
	drvr->feat_flags = both;
	bus->fwvid = BRCMF_FWVENDOR_CYW;
	strscpy(drvr->fwver, "01-875a2d8a");
	brcmf_feat_firmware_overrides(drvr);
	KUNIT_EXPECT_EQ(test, drvr->feat_flags, both);

	bus->fwvid = BRCMF_FWVENDOR_WCC;
	strscpy(drvr->fwver, "01-875a2d8b");
	brcmf_feat_firmware_overrides(drvr);
	KUNIT_EXPECT_EQ(test, drvr->feat_flags, both);

	strscpy(drvr->fwver, "01-875a2d8a");
	brcmf_feat_firmware_overrides(drvr);
	KUNIT_EXPECT_EQ(test, drvr->feat_flags, sta);
}

static void brcmf_feat_transport_err_does_not_enable_test(struct kunit *test)
{
	static const int transport_errs[] = {
		-EPERM, -ENOENT, -EINTR, -EIO, -EBADF, -EAGAIN, -ENOMEM,
		-EBUSY, -ENODEV, -EINVAL, -EPIPE, -EBADE, -ECOMM, -EPROTO,
		-EBADMSG, -EOVERFLOW, -EOPNOTSUPP, -ENOBUFS, -ESHUTDOWN,
		-ETIMEDOUT, 1,
	};
	/* Valid negative BCME_* codes that numerically collide with Linux errnos. */
	static const s32 non_unsupported_fwerrs[] = {
		-5,  /* BCME_NOTDOWN (-EIO) */
		-9,  /* BCME_RADIOOFF (-EBADF) */
		-12, /* BCME_BADRATESET (-ENOMEM) */
		-14, /* BCME_BUFTOOSHORT */
		-19, /* BCME_OUTOFRANGECHAN (-ENODEV) */
		-22, /* BCME_NORESOURCE (-EINVAL) */
		-52, /* BCME_IE_NOTFOUND (-EBADE) */
	};
	struct brcmf_pub *drvr;
	struct brcmf_bus *bus;
	struct brcmf_if *ifp;
	struct device *dev;
	u32 dummy = 0;
	int use_len;
	size_t i;

	brcmf_feat_kunit_init_env(test, &drvr, &bus, &ifp, &dev);
	brcmf_feat_kunit_state.override_query = true;

	for (use_len = 0; use_len < 2; use_len++) {
		drvr->proto->query_dcmd_len = use_len ?
					      brcmf_feat_kunit_query_dcmd_len :
					      NULL;

		/* Every transport/bus/positive error must not enable int_get features. */
		for (i = 0; i < ARRAY_SIZE(transport_errs); i++) {
			drvr->feat_flags = 0;
			brcmf_feat_kunit_state.query_ret = transport_errs[i];
			brcmf_feat_kunit_state.query_fwerr = -14;
			brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_MFP, "mfp");
			KUNIT_EXPECT_FALSE(test,
					   brcmf_feat_is_enabled(ifp,
								 BRCMF_FEAT_MFP));
		}

		/* Bus down must not enable features either. */
		bus->state = BRCMF_BUS_DOWN;
		drvr->feat_flags = 0;
		brcmf_feat_kunit_state.query_ret = 0;
		brcmf_feat_kunit_state.query_fwerr = 0;
		brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_MFP, "mfp");
		KUNIT_EXPECT_FALSE(test,
				   brcmf_feat_is_enabled(ifp, BRCMF_FEAT_MFP));
		bus->state = BRCMF_BUS_UP;

		/* BCME_UNSUPPORTED and positive fwerr must not enable features. */
		drvr->feat_flags = 0;
		brcmf_feat_kunit_state.query_ret = 0;
		brcmf_feat_kunit_state.query_fwerr = -BRCMF_FW_UNSUPPORTED;
		brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_MFP, "mfp");
		KUNIT_EXPECT_FALSE(test,
				   brcmf_feat_is_enabled(ifp, BRCMF_FEAT_MFP));

		drvr->feat_flags = 0;
		brcmf_feat_kunit_state.query_fwerr = 5;
		brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_MFP, "mfp");
		KUNIT_EXPECT_FALSE(test,
				   brcmf_feat_is_enabled(ifp, BRCMF_FEAT_MFP));

		/* Non-unsupported negative BCME_* codes must enable even on errno collisions. */
		for (i = 0; i < ARRAY_SIZE(non_unsupported_fwerrs); i++) {
			drvr->feat_flags = 0;
			brcmf_feat_kunit_state.query_ret = 0;
			brcmf_feat_kunit_state.query_fwerr = non_unsupported_fwerrs[i];
			brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_EVENT_MSGS_EXT,
						 "event_msgs_ext");
			KUNIT_EXPECT_TRUE(test,
					  brcmf_feat_is_enabled(ifp,
								BRCMF_FEAT_EVENT_MSGS_EXT));
		}
	}
	drvr->proto->query_dcmd_len = NULL;

	/* data_set: transport errors, UNSUPPORTED, and positive fwerr must not enable. */
	for (i = 0; i < ARRAY_SIZE(transport_errs); i++) {
		drvr->feat_flags = 0;
		brcmf_feat_kunit_state.set_ret = transport_errs[i];
		brcmf_feat_kunit_state.set_fwerr = -2;
		brcmf_feat_iovar_data_set(ifp, BRCMF_FEAT_GSCAN,
					  "pfn_gscan_cfg", &dummy,
					  sizeof(dummy));
		KUNIT_EXPECT_FALSE(test,
				   brcmf_feat_is_enabled(ifp, BRCMF_FEAT_GSCAN));
	}

	drvr->feat_flags = 0;
	brcmf_feat_kunit_state.set_ret = 0;
	brcmf_feat_kunit_state.set_fwerr = -BRCMF_FW_UNSUPPORTED;
	brcmf_feat_iovar_data_set(ifp, BRCMF_FEAT_GSCAN, "pfn_gscan_cfg",
				  &dummy, sizeof(dummy));
	KUNIT_EXPECT_FALSE(test, brcmf_feat_is_enabled(ifp, BRCMF_FEAT_GSCAN));

	brcmf_feat_kunit_state.set_fwerr = 5;
	brcmf_feat_iovar_data_set(ifp, BRCMF_FEAT_GSCAN, "pfn_gscan_cfg",
				  &dummy, sizeof(dummy));
	KUNIT_EXPECT_FALSE(test, brcmf_feat_is_enabled(ifp, BRCMF_FEAT_GSCAN));

	/* Non-unsupported negative firmware error (BCME_BADARG = -2) enables GSCAN. */
	brcmf_feat_kunit_state.set_fwerr = -2;
	brcmf_feat_iovar_data_set(ifp, BRCMF_FEAT_GSCAN, "pfn_gscan_cfg",
				  &dummy, sizeof(dummy));
	KUNIT_EXPECT_TRUE(test, brcmf_feat_is_enabled(ifp, BRCMF_FEAT_GSCAN));
}

static void brcmf_feat_attach_version_truncation_test(struct kunit *test)
{
	struct brcmf_pub *drvr;
	struct brcmf_bus *bus;
	struct brcmf_if *ifp;
	struct device *dev;

	brcmf_feat_kunit_init_env(test, &drvr, &bus, &ifp, &dev);
	brcmf_feat_kunit_state.set_fwerr = -BRCMF_FW_UNSUPPORTED;

	/* join_ver_major > U8_MAX (0x0101) must fail instead of truncating to 1. */
	brcmf_feat_kunit_state.provide_join_ver = true;
	brcmf_feat_kunit_state.join_ver_major = 0x0101;
	KUNIT_EXPECT_EQ(test, brcmf_feat_attach(drvr), -EINVAL);

	/* scan_ver_major > U8_MAX (0x0101) must fail instead of truncating to 1. */
	brcmf_feat_kunit_state.join_ver_major = 1;
	brcmf_feat_kunit_state.provide_scan_ver = true;
	brcmf_feat_kunit_state.scan_ver_major = 0x0101;
	KUNIT_EXPECT_EQ(test, brcmf_feat_attach(drvr), -EINVAL);

	/* Valid v1 versions with NULL settings/vops succeed cleanly. */
	brcmf_feat_kunit_state.scan_ver_major = 1;
	KUNIT_EXPECT_EQ(test, brcmf_feat_attach(drvr), 0);
}

static void brcmf_feat_null_guards_and_fwver_bounds_test(struct kunit *test)
{
	struct brcmf_pub *drvr;
	struct brcmf_bus *bus;
	struct brcmf_if *ifp;
	struct device *dev;
	u32 dummy = 0;

	brcmf_feat_kunit_init_env(test, &drvr, &bus, &ifp, &dev);

	KUNIT_EXPECT_EQ(test, brcmf_feat_attach(NULL), -EINVAL);
	drvr->bus_if = NULL;
	KUNIT_EXPECT_EQ(test, brcmf_feat_attach(drvr), -EINVAL);
	drvr->bus_if = bus;

	brcmf_feat_iovar_int_get(NULL, BRCMF_FEAT_PNO, "pfn");
	brcmf_feat_iovar_int_get(ifp, BRCMF_FEAT_PNO, NULL);
	brcmf_feat_iovar_data_set(NULL, BRCMF_FEAT_GSCAN, "pfn_gscan_cfg",
				  &dummy, sizeof(dummy));
	brcmf_feat_iovar_data_set(ifp, BRCMF_FEAT_GSCAN, NULL,
				  &dummy, sizeof(dummy));
	brcmf_feat_firmware_overrides(NULL);

	/* Unterminated fwver must not read out-of-bounds or match any override. */
	drvr->feat_flags = 0;
	memset(drvr->fwver, '0', sizeof(drvr->fwver));
	brcmf_feat_firmware_overrides(drvr);
	KUNIT_EXPECT_EQ(test, drvr->feat_flags, 0U);

	/* Prefix-only string must not match, exact fwid must enable override. */
	strscpy(drvr->fwver, "01-6cb8e269-extra", sizeof(drvr->fwver));
	brcmf_feat_firmware_overrides(drvr);
	KUNIT_EXPECT_FALSE(test, brcmf_feat_is_enabled(ifp, BRCMF_FEAT_MONITOR));

	strscpy(drvr->fwver, "01-6cb8e269", sizeof(drvr->fwver));
	brcmf_feat_firmware_overrides(drvr);
	KUNIT_EXPECT_TRUE(test, brcmf_feat_is_enabled(ifp, BRCMF_FEAT_MONITOR));
}

static struct kunit_case brcmf_feature_kunit_cases[] = {
	KUNIT_CASE(brcmf_feat_wcc_fwauth_test),
	KUNIT_CASE(brcmf_feat_fwcap_debugfs_reserves_nul_test),
	KUNIT_CASE(brcmf_feat_iovar_get_zero_init_test),
	KUNIT_CASE(brcmf_feat_is_enabled_bounds_test),
	KUNIT_CASE(brcmf_feat_transport_err_does_not_enable_test),
	KUNIT_CASE(brcmf_feat_attach_version_truncation_test),
	KUNIT_CASE(brcmf_feat_null_guards_and_fwver_bounds_test),
	{}
};

static struct kunit_suite brcmf_feature_kunit_suite = {
	.name = "brcmfmac-feature",
	.test_cases = brcmf_feature_kunit_cases,
};

kunit_test_suite(brcmf_feature_kunit_suite);
#endif
