// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2016 Broadcom
 */
#include <linux/netdevice.h>
#include <linux/gcd.h>
#include <net/cfg80211.h>

#include "core.h"
#include "debug.h"
#include "fwil.h"
#include "fwil_types.h"
#include "cfg80211.h"
#include "pno.h"
#include "feature.h"

#define BRCMF_PNO_VERSION_2		2
#define BRCMF_PNO_VERSION_3		3
#define BRCMF_PNO_RESULT_VERSION_5	5
#define BRCMF_PNO_REPEAT		4
#define BRCMF_PNO_FREQ_EXPO_MAX		3
#define BRCMF_PNO_IMMEDIATE_SCAN_BIT	3
#define BRCMF_PNO_ENABLE_BD_SCAN_BIT	5
#define BRCMF_PNO_ENABLE_ADAPTSCAN_BIT	6
#define BRCMF_PNO_REPORT_SEPARATELY_BIT	11
#define BRCMF_PNO_SCAN_INCOMPLETE	0
#define BRCMF_PNO_WPA_AUTH_ANY		0xFFFFFFFF
#define BRCMF_PNO_HIDDEN_BIT		2
#define BRCMF_PNO_SCHED_SCAN_PERIOD	30

#define BRCMF_PNO_MAX_BUCKETS		16
#define GSCAN_BATCH_NO_THR_SET			101
#define GSCAN_RETRY_THRESHOLD			3

struct brcmf_pno_info {
	int n_reqs;
	struct cfg80211_sched_scan_request *reqs[BRCMF_PNO_MAX_BUCKETS];
	struct mutex req_lock;
};

struct brcmf_pno_reqs {
	int n_reqs;
	struct cfg80211_sched_scan_request *reqs[BRCMF_PNO_MAX_BUCKETS];
};

#define ifp_to_pno(_ifp)	((_ifp)->drvr->config->pno)

static bool brcmf_pno_has_requests(struct brcmf_pno_info *pi)
{
	bool has_reqs;

	mutex_lock(&pi->req_lock);
	has_reqs = pi->n_reqs > 0;
	mutex_unlock(&pi->req_lock);
	return has_reqs;
}

static int brcmf_pno_snapshot_reqs(struct brcmf_pno_info *pi,
				   struct brcmf_pno_reqs *snap,
				   struct cfg80211_sched_scan_request *pending)
{
	int i;

	mutex_lock(&pi->req_lock);
	if (pending && WARN(pi->n_reqs >= BRCMF_PNO_MAX_BUCKETS,
			    "pno request storage full\n")) {
		mutex_unlock(&pi->req_lock);
		return -ENOSPC;
	}
	snap->n_reqs = pi->n_reqs;
	for (i = 0; i < snap->n_reqs; i++)
		snap->reqs[i] = pi->reqs[i];
	if (pending)
		snap->reqs[snap->n_reqs++] = pending;
	mutex_unlock(&pi->req_lock);
	return 0;
}

static int brcmf_pno_store_request(struct brcmf_pno_info *pi,
				   struct cfg80211_sched_scan_request *req)
{
	mutex_lock(&pi->req_lock);
	if (WARN(pi->n_reqs >= BRCMF_PNO_MAX_BUCKETS,
		 "pno request storage full\n")) {
		mutex_unlock(&pi->req_lock);
		return -ENOSPC;
	}

	brcmf_dbg(SCAN, "reqid=%llu\n", req->reqid);
	pi->reqs[pi->n_reqs++] = req;
	mutex_unlock(&pi->req_lock);
	return 0;
}

static int brcmf_pno_remove_request(struct brcmf_pno_info *pi, u64 reqid)
{
	int i, err = 0;

	mutex_lock(&pi->req_lock);

	/* Nothing to do if we have no requests */
	if (pi->n_reqs == 0)
		goto done;

	/* find request */
	for (i = 0; i < pi->n_reqs; i++) {
		if (pi->reqs[i]->reqid == reqid)
			break;
	}
	/* request not found */
	if (WARN(i == pi->n_reqs, "reqid not found\n")) {
		err = -ENOENT;
		goto done;
	}

	brcmf_dbg(SCAN, "reqid=%llu\n", reqid);
	pi->n_reqs--;

	/* fill the gap with remaining requests */
	while (i < pi->n_reqs) {
		pi->reqs[i] = pi->reqs[i + 1];
		i++;
	}
	pi->reqs[pi->n_reqs] = NULL;

done:
	mutex_unlock(&pi->req_lock);
	return err;
}

static int brcmf_pno_channel_config(struct brcmf_if *ifp,
				    struct brcmf_pno_config_le *cfg)
{
	cfg->reporttype = 0;
	cfg->flags = 0;

	return brcmf_fil_iovar_data_set(ifp, "pfn_cfg", cfg, sizeof(*cfg));
}

static int brcmf_pno_config_v3(struct brcmf_if *ifp, u32 scan_freq, u32 mscan,
			       u32 bestn)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_param_v3_le pfn_param;
	u16 flags;
	u32 pfnmem;
	s32 err;

	memset(&pfn_param, 0, sizeof(pfn_param));
	pfn_param.version = cpu_to_le16(BRCMF_PNO_VERSION_3);
	pfn_param.length = cpu_to_le16(sizeof(struct brcmf_pno_param_v3_le));

	/* set extra pno params */
	flags = BIT(BRCMF_PNO_IMMEDIATE_SCAN_BIT) |
		BIT(BRCMF_PNO_ENABLE_ADAPTSCAN_BIT);
	pfn_param.repeat = BRCMF_PNO_REPEAT;
	pfn_param.exp = BRCMF_PNO_FREQ_EXPO_MAX;

	/* set up pno scan fr */
	pfn_param.scan_freq = cpu_to_le32(scan_freq);

	if (mscan) {
		pfnmem = bestn;

		/* set bestn in firmware */
		err = brcmf_fil_iovar_int_set(ifp, "pfnmem", pfnmem);
		if (err < 0) {
			bphy_err(drvr, "failed to set pfnmem\n");
			goto exit;
		}
		/* get max mscan which the firmware supports */
		err = brcmf_fil_iovar_int_get(ifp, "pfnmem", &pfnmem);
		if (err < 0) {
			bphy_err(drvr, "failed to get pfnmem\n");
			goto exit;
		}
		mscan = min_t(u32, mscan, pfnmem);
		pfn_param.mscan = mscan;
		pfn_param.bestn = bestn;
		flags |= BIT(BRCMF_PNO_ENABLE_BD_SCAN_BIT);
		brcmf_dbg(INFO, "mscan=%d, bestn=%d\n", mscan, bestn);
	}

	pfn_param.flags = cpu_to_le16(flags);
	err = brcmf_fil_iovar_data_set(ifp, "pfn_set", &pfn_param,
				       sizeof(pfn_param));

exit:
	return err;
}

static int brcmf_pno_config_v2(struct brcmf_if *ifp, u32 scan_freq, u32 mscan,
			       u32 bestn)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_param_le pfn_param;
	u16 flags;
	u32 pfnmem;
	s32 err;

	memset(&pfn_param, 0, sizeof(pfn_param));
	pfn_param.version = cpu_to_le32(BRCMF_PNO_VERSION_2);

	/* set extra pno params */
	flags = BIT(BRCMF_PNO_IMMEDIATE_SCAN_BIT) |
		BIT(BRCMF_PNO_ENABLE_ADAPTSCAN_BIT);
	pfn_param.repeat = BRCMF_PNO_REPEAT;
	pfn_param.exp = BRCMF_PNO_FREQ_EXPO_MAX;

	/* set up pno scan fr */
	pfn_param.scan_freq = cpu_to_le32(scan_freq);

	if (mscan) {
		pfnmem = bestn;

		/* set bestn in firmware */
		err = brcmf_fil_iovar_int_set(ifp, "pfnmem", pfnmem);
		if (err < 0) {
			bphy_err(drvr, "failed to set pfnmem\n");
			goto exit;
		}
		/* get max mscan which the firmware supports */
		err = brcmf_fil_iovar_int_get(ifp, "pfnmem", &pfnmem);
		if (err < 0) {
			bphy_err(drvr, "failed to get pfnmem\n");
			goto exit;
		}
		mscan = min_t(u32, mscan, pfnmem);
		pfn_param.mscan = mscan;
		pfn_param.bestn = bestn;
		flags |= BIT(BRCMF_PNO_ENABLE_BD_SCAN_BIT);
		brcmf_dbg(INFO, "mscan=%d, bestn=%d\n", mscan, bestn);
	}

	pfn_param.flags = cpu_to_le16(flags);
	err = brcmf_fil_iovar_data_set(ifp, "pfn_set", &pfn_param,
				       sizeof(pfn_param));

exit:
	return err;
}

static int brcmf_pno_config(struct brcmf_if *ifp, u32 scan_freq, u32 mscan,
			    u32 bestn)
{
	struct brcmf_pub *drvr = ifp->drvr;
	int (*pno_config)(struct brcmf_if *ifp, u32 scan_freq,
			  u32 mscan, u32 bestn);
	int err;

	pno_config = READ_ONCE(drvr->pno_handler.pno_config);
	err = pno_config(ifp, scan_freq, mscan, bestn);
	if (err == -EBADE &&
	    READ_ONCE(drvr->pno_handler.version) == BRCMF_PNO_VERSION_2) {
		/* Newer firmware takes only version 3 */
		err = brcmf_pno_config_v3(ifp, scan_freq, mscan, bestn);
		if (!err) {
			WRITE_ONCE(drvr->pno_handler.pno_config,
				   brcmf_pno_config_v3);
			WRITE_ONCE(drvr->pno_handler.version,
				   BRCMF_PNO_VERSION_3);
		}
	}
	if (err)
		bphy_err(drvr, "pno config failed, err=%d\n", err);
	return err;
}

static int brcmf_pno_set_random_reqs(struct brcmf_if *ifp,
				     const struct brcmf_pno_reqs *reqs)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_macaddr_le pfn_mac;
	u8 *mac_addr = NULL;
	u8 *mac_mask = NULL;
	int err, i, ri;

	for (ri = 0; ri < reqs->n_reqs; ri++)
		if (reqs->reqs[ri]->flags & NL80211_SCAN_FLAG_RANDOM_ADDR) {
			mac_addr = reqs->reqs[ri]->mac_addr;
			mac_mask = reqs->reqs[ri]->mac_addr_mask;
			break;
		}

	/* no random mac requested */
	if (!mac_addr)
		return 0;

	pfn_mac.version = BRCMF_PFN_MACADDR_CFG_VER;
	pfn_mac.flags = BRCMF_PFN_MAC_OUI_ONLY | BRCMF_PFN_SET_MAC_UNASSOC;

	memcpy(pfn_mac.mac, mac_addr, ETH_ALEN);
	for (i = 0; i < ETH_ALEN; i++) {
		pfn_mac.mac[i] &= mac_mask[i];
		pfn_mac.mac[i] |= get_random_u8() & ~(mac_mask[i]);
	}
	/* Clear multi bit */
	pfn_mac.mac[0] &= 0xFE;
	/* Set locally administered */
	pfn_mac.mac[0] |= 0x02;

	brcmf_dbg(SCAN, "enabling random mac: reqid=%llu mac=%pM\n",
		  reqs->reqs[ri]->reqid, pfn_mac.mac);
	err = brcmf_fil_iovar_data_set(ifp, "pfn_macaddr", &pfn_mac,
				       sizeof(pfn_mac));
	if (err)
		bphy_err(drvr, "pfn_macaddr failed, err=%d\n", err);

	return err;
}

static int brcmf_pno_add_ssid(struct brcmf_if *ifp, struct cfg80211_ssid *ssid,
			      bool active)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_net_param_le pfn;
	int err;

	if (ssid->ssid_len > IEEE80211_MAX_SSID_LEN)
		return -EINVAL;

	memset(&pfn, 0, sizeof(pfn));
	pfn.auth = cpu_to_le32(WLAN_AUTH_OPEN);
	pfn.wpa_auth = cpu_to_le32(BRCMF_PNO_WPA_AUTH_ANY);
	pfn.wsec = cpu_to_le32(0);
	pfn.infra = cpu_to_le32(1);
	pfn.flags = 0;
	if (active)
		pfn.flags = cpu_to_le32(1 << BRCMF_PNO_HIDDEN_BIT);
	pfn.ssid.SSID_len = cpu_to_le32(ssid->ssid_len);
	memcpy(pfn.ssid.SSID, ssid->ssid, ssid->ssid_len);

	brcmf_dbg(SCAN, "adding ssid=%.32s (active=%d)\n", ssid->ssid, active);
	err = brcmf_fil_iovar_data_set(ifp, "pfn_add", &pfn, sizeof(pfn));
	if (err < 0)
		bphy_err(drvr, "adding failed: err=%d\n", err);
	return err;
}

static int brcmf_pno_add_bssid(struct brcmf_if *ifp, const u8 *bssid)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_bssid_le bssid_cfg;
	int err;

	memcpy(bssid_cfg.bssid, bssid, ETH_ALEN);
	bssid_cfg.flags = 0;

	brcmf_dbg(SCAN, "adding bssid=%pM\n", bssid);
	err = brcmf_fil_iovar_data_set(ifp, "pfn_add_bssid", &bssid_cfg,
				       sizeof(bssid_cfg));
	if (err < 0)
		bphy_err(drvr, "adding failed: err=%d\n", err);
	return err;
}

static bool brcmf_is_ssid_active(struct cfg80211_ssid *ssid,
				 struct cfg80211_sched_scan_request *req)
{
	int i;

	if (!ssid || !req || !req->ssids || !req->n_ssids ||
	    ssid->ssid_len > IEEE80211_MAX_SSID_LEN)
		return false;

	for (i = 0; i < req->n_ssids; i++) {
		if (ssid->ssid_len == req->ssids[i].ssid_len &&
		    !memcmp(ssid->ssid, req->ssids[i].ssid, ssid->ssid_len))
			return true;
	}
	return false;
}

static int brcmf_pno_clean(struct brcmf_if *ifp)
{
	struct brcmf_pub *drvr = ifp->drvr;
	int ret;

	/* Disable pfn */
	ret = brcmf_fil_iovar_int_set(ifp, "pfn", 0);
	if (ret == 0) {
		/* clear pfn */
		ret = brcmf_fil_iovar_data_set(ifp, "pfnclear", NULL, 0);
	}
	if (ret < 0)
		bphy_err(drvr, "failed code %d\n", ret);

	return ret;
}

/* Version 3 firmware may lack pfn_gscan_cfg, and BRCMF_FEAT_GSCAN can be set
 * even then. A single request doesn't need the buckets.
 */
static bool brcmf_pno_use_buckets_n(struct brcmf_pub *drvr, int n_reqs)
{
	return READ_ONCE(drvr->pno_handler.version) != BRCMF_PNO_VERSION_3 ||
	       n_reqs > 1;
}

static int brcmf_pno_get_bucket_channels(struct brcmf_if *ifp,
					 struct cfg80211_sched_scan_request *r,
					 struct brcmf_pno_config_le *pno_cfg,
					 int n_reqs)
{
	struct brcmf_pub *drvr = ifp->drvr;
	u32 n_chan = le32_to_cpu(pno_cfg->channel_num);
	u8 pno_vers = READ_ONCE(drvr->pno_handler.version);
	u16 chan;
	int i, err;

	/* Too many to list: an empty list makes the firmware scan them all */
	if (r->n_channels > BRCMF_NUMCHANNELS &&
	    !brcmf_pno_use_buckets_n(drvr, n_reqs))
		return r->n_channels;

	for (i = 0; i < r->n_channels; i++) {
		if (n_chan >= BRCMF_NUMCHANNELS) {
			err = -ENOSPC;
			goto done;
		}
		if (pno_vers == BRCMF_PNO_VERSION_3)
			chan = channel_to_chanspec(&drvr->config->d11inf,
						   r->channels[i]);
		else
			chan = r->channels[i]->hw_value;
		brcmf_dbg(SCAN, "[%d] Chan : %u\n", n_chan, chan);
		pno_cfg->channel_list[n_chan++] = cpu_to_le16(chan);
	}
	/* return number of channels */
	err = n_chan;
done:
	pno_cfg->channel_num = cpu_to_le32(n_chan);
	return err;
}

static u32 brcmf_pno_scan_period_reqs(const struct brcmf_pno_reqs *reqs)
{
	u32 scan_freq;
	int i;

	/*
	 * actual scan period is determined using gcd() for each
	 * scheduled scan period.
	 */
	scan_freq = reqs->reqs[0]->scan_plans[0].interval;
	for (i = 1; i < reqs->n_reqs; i++)
		scan_freq = gcd(reqs->reqs[i]->scan_plans[0].interval,
				scan_freq);
	if (scan_freq < BRCMF_PNO_SCHED_SCAN_MIN_PERIOD) {
		brcmf_dbg(SCAN, "scan period too small, using minimum\n");
		scan_freq = BRCMF_PNO_SCHED_SCAN_MIN_PERIOD;
	}
	return scan_freq;
}

static int brcmf_pno_prep_fwconfig_reqs(struct brcmf_if *ifp,
					const struct brcmf_pno_reqs *reqs,
					struct brcmf_pno_config_le *pno_cfg,
					struct brcmf_gscan_bucket_config **buckets,
					u32 scan_freq)
{
	struct cfg80211_sched_scan_request *sr;
	struct brcmf_gscan_bucket_config *fw_buckets;
	int i, err, chidx;

	*buckets = NULL;
	if (!scan_freq)
		return -EINVAL;

	fw_buckets = kzalloc_objs(*fw_buckets, reqs->n_reqs);
	if (!fw_buckets)
		return -ENOMEM;

	memset(pno_cfg, 0, sizeof(*pno_cfg));
	for (i = 0; i < reqs->n_reqs; i++) {
		sr = reqs->reqs[i];
		chidx = brcmf_pno_get_bucket_channels(ifp, sr, pno_cfg,
						      reqs->n_reqs);
		if (chidx <= 0) {
			err = chidx < 0 ? chidx : -EINVAL;
			goto fail;
		}
		fw_buckets[i].bucket_end_index = chidx - 1;
		fw_buckets[i].bucket_freq_multiple =
			clamp_t(u32, sr->scan_plans[0].interval / scan_freq,
				1, U8_MAX);
		fw_buckets[i].flag = BRCMF_PNO_REPORT_NO_BATCH;
	}

	if (BRCMF_SCAN_ON()) {
		brcmf_err("base period=%u\n", scan_freq);
		for (i = 0; i < reqs->n_reqs; i++) {
			brcmf_err("[%d] period %u max %u repeat %u flag %x idx %u\n",
				  i, fw_buckets[i].bucket_freq_multiple,
				  le16_to_cpu(fw_buckets[i].max_freq_multiple),
				  fw_buckets[i].repeat, fw_buckets[i].flag,
				  fw_buckets[i].bucket_end_index);
		}
	}
	*buckets = fw_buckets;
	return reqs->n_reqs;

fail:
	kfree(fw_buckets);
	return err;
}

static int brcmf_pno_config_networks_reqs(struct brcmf_if *ifp,
					  const struct brcmf_pno_reqs *reqs)
{
	struct cfg80211_sched_scan_request *r;
	struct cfg80211_match_set *ms;
	bool active;
	int i, j, err = 0;

	for (i = 0; i < reqs->n_reqs; i++) {
		r = reqs->reqs[i];

		for (j = 0; j < r->n_match_sets; j++) {
			ms = &r->match_sets[j];
			if (ms->ssid.ssid_len) {
				active = brcmf_is_ssid_active(&ms->ssid, r);
				err = brcmf_pno_add_ssid(ifp, &ms->ssid,
							 active);
			}
			if (!err && is_valid_ether_addr(ms->bssid))
				err = brcmf_pno_add_bssid(ifp, ms->bssid);

			if (err < 0)
				return err;
		}
	}
	return 0;
}

static int brcmf_pno_gscan_config(struct brcmf_if *ifp,
				  struct brcmf_gscan_bucket_config *buckets,
				  int n_buckets)
{
	struct brcmf_gscan_config *gscan_cfg;
	size_t gsz = struct_size(gscan_cfg, bucket, n_buckets);
	int err;

	gscan_cfg = kzalloc(gsz, GFP_KERNEL);
	if (!gscan_cfg)
		return -ENOMEM;

	gscan_cfg->version = cpu_to_le16(BRCMF_GSCAN_CFG_VERSION);
	gscan_cfg->retry_threshold = GSCAN_RETRY_THRESHOLD;
	gscan_cfg->buffer_threshold = GSCAN_BATCH_NO_THR_SET;
	gscan_cfg->flags = BRCMF_GSCAN_CFG_ALL_BUCKETS_IN_1ST_SCAN;

	gscan_cfg->count_of_channel_buckets = n_buckets;
	memcpy(gscan_cfg->bucket, buckets,
	       array_size(n_buckets, sizeof(*buckets)));

	err = brcmf_fil_iovar_data_set(ifp, "pfn_gscan_cfg", gscan_cfg, gsz);
	kfree(gscan_cfg);
	return err;
}

static int brcmf_pno_config_sched_scans(struct brcmf_if *ifp,
					struct cfg80211_sched_scan_request *pending)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_info *pi;
	struct brcmf_pno_reqs snap;
	struct brcmf_gscan_bucket_config *buckets = NULL;
	struct brcmf_pno_config_le pno_cfg;
	bool stored = false;
	u32 scan_freq;
	int err, n_buckets;

	pi = ifp_to_pno(ifp);
	err = brcmf_pno_snapshot_reqs(pi, &snap, pending);
	if (err < 0)
		return err;

	brcmf_dbg(SCAN, "n_reqs=%d\n", snap.n_reqs);
	if (WARN_ON(!snap.n_reqs))
		return -ENODATA;

	/* clean up everything */
	err = brcmf_pno_clean(ifp);
	if (err < 0) {
		bphy_err(drvr, "failed error=%d\n", err);
		return err;
	}

	/* configure pno; this settles the version the rest depends on */
	scan_freq = brcmf_pno_scan_period_reqs(&snap);
	err = brcmf_pno_config(ifp, scan_freq, 0, 0);
	if (err < 0)
		return err;

	n_buckets = brcmf_pno_prep_fwconfig_reqs(ifp, &snap, &pno_cfg,
						 &buckets, scan_freq);
	if (n_buckets < 0) {
		err = n_buckets;
		goto clean;
	}

	err = brcmf_pno_channel_config(ifp, &pno_cfg);
	if (err < 0)
		goto clean;

	if (brcmf_pno_use_buckets_n(drvr, snap.n_reqs)) {
		err = brcmf_pno_gscan_config(ifp, buckets, n_buckets);
		if (err < 0)
			goto clean;
	}

	/* configure random mac */
	err = brcmf_pno_set_random_reqs(ifp, &snap);
	if (err < 0)
		goto clean;

	err = brcmf_pno_config_networks_reqs(ifp, &snap);
	if (err < 0)
		goto clean;

	if (pending) {
		err = brcmf_pno_store_request(pi, pending);
		if (err < 0)
			goto clean;
		stored = true;
	}

	/* Enable the PNO */
	err = brcmf_fil_iovar_int_set(ifp, "pfn", 1);

clean:
	if (err < 0) {
		if (stored)
			brcmf_pno_remove_request(pi, pending->reqid);
		brcmf_pno_clean(ifp);
	}
	kfree(buckets);
	return err;
}

int brcmf_pno_start_sched_scan(struct brcmf_if *ifp,
			       struct cfg80211_sched_scan_request *req)
{
	struct brcmf_pno_info *pi;
	int ret;

	brcmf_dbg(TRACE, "reqid=%llu\n", req->reqid);

	pi = ifp_to_pno(ifp);
	ret = brcmf_pno_config_sched_scans(ifp, req);
	if (ret < 0) {
		if (brcmf_pno_has_requests(pi))
			(void)brcmf_pno_config_sched_scans(ifp, NULL);
		return ret;
	}
	return 0;
}

int brcmf_pno_stop_sched_scan(struct brcmf_if *ifp, u64 reqid)
{
	struct brcmf_pno_info *pi;
	int err;

	brcmf_dbg(TRACE, "reqid=%llu\n", reqid);

	pi = ifp_to_pno(ifp);

	/* No PNO request */
	if (!brcmf_pno_has_requests(pi))
		return 0;

	err = brcmf_pno_remove_request(pi, reqid);
	if (err)
		return err;

	brcmf_pno_clean(ifp);

	if (brcmf_pno_has_requests(pi))
		(void)brcmf_pno_config_sched_scans(ifp, NULL);

	return 0;
}

int brcmf_pno_attach(struct brcmf_cfg80211_info *cfg)
{
	struct brcmf_pno_info *pi;

	brcmf_dbg(TRACE, "enter\n");
	pi = kzalloc_obj(*pi);
	if (!pi)
		return -ENOMEM;

	cfg->pno = pi;
	mutex_init(&pi->req_lock);
	return 0;
}

void brcmf_pno_detach(struct brcmf_cfg80211_info *cfg)
{
	struct brcmf_pno_info *pi;

	brcmf_dbg(TRACE, "enter\n");
	pi = cfg->pno;
	if (!pi)
		return;
	cfg->pno = NULL;

	WARN_ON(pi->n_reqs);
	mutex_destroy(&pi->req_lock);
	kfree(pi);
}

void brcmf_pno_wiphy_params(struct wiphy *wiphy, bool gscan)
{
	/* scheduled scan settings */
	wiphy->max_sched_scan_reqs = gscan ? BRCMF_PNO_MAX_BUCKETS : 1;
	wiphy->max_sched_scan_ssids = BRCMF_PNO_MAX_PFN_COUNT;
	wiphy->max_match_sets = BRCMF_PNO_MAX_PFN_COUNT;
	wiphy->max_sched_scan_ie_len = BRCMF_SCAN_IE_LEN_MAX;
	wiphy->max_sched_scan_plan_interval = BRCMF_PNO_SCHED_SCAN_MAX_PERIOD;
}

u64 brcmf_pno_find_reqid_by_bucket(struct brcmf_pno_info *pi, u32 bucket)
{
	u64 reqid = 0;

	mutex_lock(&pi->req_lock);

	if (bucket < pi->n_reqs)
		reqid = pi->reqs[bucket]->reqid;

	mutex_unlock(&pi->req_lock);
	return reqid;
}


static struct brcmf_pno_net_info_le *
brcmf_get_netinfo_array(void *pfn_v1_data)
{
	struct brcmf_pno_scanresults_le *pfn_v1 =
		(struct brcmf_pno_scanresults_le *)pfn_v1_data;
	struct brcmf_pno_scanresults_v2_le *pfn_v2;
	struct brcmf_pno_net_info_le *netinfo = NULL;

	switch (pfn_v1->version) {
	case cpu_to_le32(1):
		netinfo = (struct brcmf_pno_net_info_le *)(pfn_v1 + 1);
		break;
	case cpu_to_le32(2):
		pfn_v2 = (struct brcmf_pno_scanresults_v2_le *)pfn_v1;
		netinfo = (struct brcmf_pno_net_info_le *)(pfn_v2 + 1);
		break;
	case cpu_to_le32(3):
		brcmf_err("Need to use brcmf_get_netinfo_v3_array\n");
		break;
	default:
		brcmf_err("unsupported pno scanresults version %u\n",
			  le32_to_cpu(pfn_v1->version));
		break;
	}

	return netinfo;
}

static bool brcmf_pno_result_is_v5(const void *data)
{
	const struct brcmf_pno_scanresults_v5_le *res = data;

	return res->version == cpu_to_le16(BRCMF_PNO_RESULT_VERSION_5);
}

static bool brcmf_pno_has_v3_netinfo(const void *data)
{
	const struct brcmf_pno_scanresults_le *res = data;

	return res->version == cpu_to_le32(BRCMF_PNO_VERSION_3) ||
	       brcmf_pno_result_is_v5(data);
}

static struct brcmf_pno_net_info_v3_le *
brcmf_get_netinfo_v3_array(void *data)
{
	struct brcmf_pno_scanresults_v5_le *res = data;

	static_assert(offsetof(struct brcmf_pno_scanresults_v5_le, netinfo) ==
		      sizeof(struct brcmf_pno_scanresults_v3_le));
	return res->netinfo;
}

static u32 brcmf_pno_get_bucket_map(void *data, int idx, struct brcmf_pno_info *pi)
{
	struct brcmf_pno_net_info_le *netinfo_start;
	struct brcmf_pno_net_info_le *ni;
	struct cfg80211_sched_scan_request *req;
	struct cfg80211_match_set *ms;
	u32 bucket_map = 0;
	int i, j;

	if (!data || !pi)
		return 0;

	netinfo_start = brcmf_get_netinfo_array(data);
	if (!netinfo_start)
		return 0;

	ni = &netinfo_start[idx];

	mutex_lock(&pi->req_lock);
	for (i = 0; i < pi->n_reqs; i++) {
		req = pi->reqs[i];

		if (!req->n_match_sets)
			continue;
		for (j = 0; j < req->n_match_sets; j++) {
			ms = &req->match_sets[j];
			if (ms->ssid.ssid_len &&
			    ms->ssid.ssid_len <= IEEE80211_MAX_SSID_LEN &&
			    ms->ssid.ssid_len == ni->SSID_len &&
			    !memcmp(ms->ssid.ssid, ni->SSID, ni->SSID_len)) {
				bucket_map |= BIT(i);
				break;
			}
			if (is_valid_ether_addr(ms->bssid) &&
			    !memcmp(ms->bssid, ni->bssid, ETH_ALEN)) {
				bucket_map |= BIT(i);
				break;
			}
		}
	}
	mutex_unlock(&pi->req_lock);
	return bucket_map;
}

static u32 brcmf_pno_get_bucket_map_v3(void *data, int idx, struct brcmf_pno_info *pi)
{
	struct brcmf_pno_net_info_v3_le *netinfo_v3_start;
	struct brcmf_pno_net_info_v3_le *ni;
	struct cfg80211_sched_scan_request *req;
	struct cfg80211_match_set *ms;
	u32 bucket_map = 0;
	int i, j;

	if (!data || !pi)
		return 0;

	netinfo_v3_start = brcmf_get_netinfo_v3_array(data);
	ni = &netinfo_v3_start[idx];

	mutex_lock(&pi->req_lock);
	for (i = 0; i < pi->n_reqs; i++) {
		req = pi->reqs[i];

		if (!req->n_match_sets)
			continue;
		for (j = 0; j < req->n_match_sets; j++) {
			ms = &req->match_sets[j];
			if (ms->ssid.ssid_len &&
			    ms->ssid.ssid_len <= IEEE80211_MAX_SSID_LEN &&
			    ms->ssid.ssid_len == ni->SSID_len &&
			    !memcmp(ms->ssid.ssid, ni->SSID, ni->SSID_len)) {
				bucket_map |= BIT(i);
				break;
			}
			if (is_valid_ether_addr(ms->bssid) &&
			    !memcmp(ms->bssid, ni->bssid, ETH_ALEN)) {
				bucket_map |= BIT(i);
				break;
			}
		}
	}
	mutex_unlock(&pi->req_lock);
	return bucket_map;
}

static u32 brcmf_pno_min_data_len(void)
{
	return sizeof(struct brcmf_pno_scanresults_le) +
	       sizeof(struct brcmf_pno_net_info_le);
}
static u32 brcmf_pno_min_data_len_v3(void)
{
	return sizeof(struct brcmf_pno_scanresults_v3_le) +
	       sizeof(struct brcmf_pno_net_info_v3_le);
}

static int brcmf_pno_validate_pfn_results_v3(void *data, u32 eventlen)
{
	struct brcmf_pno_scanresults_v3_le *scanresult =
		(struct brcmf_pno_scanresults_v3_le *)data;
	size_t hdrlen = sizeof(*scanresult);
	u32 datalen;

	if (!data || eventlen < hdrlen) {
		brcmf_err("insufficient event data\n");
		return -EINVAL;
	}
	if (le32_to_cpu(scanresult->version) != BRCMF_PNO_VERSION_3) {
		brcmf_err("unexpected PNO v3 result version %u\n",
			  le32_to_cpu(scanresult->version));
		return -EINVAL;
	}
	datalen = eventlen - hdrlen;
	if (datalen / sizeof(struct brcmf_pno_net_info_v3_le) <
	    le32_to_cpu(scanresult->count)) {
		brcmf_err("insufficient event data\n");
		return -EINVAL;
	}
	return 0;
}

static int brcmf_pno_validate_pfn_results(void *data, u32 eventlen)
{
	struct brcmf_pno_scanresults_le *scanresult =
		(struct brcmf_pno_scanresults_le *)data;
	struct brcmf_pno_net_info_le *netinfo_start;
	size_t hdrlen;
	u32 datalen;

	if (!data || eventlen < sizeof(*scanresult)) {
		brcmf_err("insufficient event data\n");
		return -EINVAL;
	}
	netinfo_start = brcmf_get_netinfo_array(scanresult);
	if (!netinfo_start) {
		brcmf_err("did not get netinfo data\n");
		return -EINVAL;
	}
	hdrlen = (const u8 *)netinfo_start - (const u8 *)data;
	if (eventlen < hdrlen) {
		brcmf_err("insufficient event data\n");
		return -EINVAL;
	}
	datalen = eventlen - hdrlen;
	if (datalen / sizeof(struct brcmf_pno_net_info_le) <
	    le32_to_cpu(scanresult->count)) {
		brcmf_err("insufficient event data\n");
		return -EINVAL;
	}
	return 0;
}

static int brcmf_pno_get_result_info(void *data, int result_idx,
				     u8 (*ssid)[IEEE80211_MAX_SSID_LEN],
				     u8 *ssid_len, u8 *channel,
				     enum nl80211_band *band)
{
	struct brcmf_pno_scanresults_le *scanresult =
		(struct brcmf_pno_scanresults_le *)data;
	struct brcmf_pno_net_info_le *netinfo_start =
		brcmf_get_netinfo_array(scanresult);
	struct brcmf_pno_net_info_le *netinfo;

	if (!netinfo_start)
		return -EINVAL;

	netinfo = &netinfo_start[result_idx];

	*channel = netinfo->channel;
	*band = netinfo->channel <= CH_MAX_2G_CHANNEL ? NL80211_BAND_2GHZ :
							NL80211_BAND_5GHZ;
	*ssid_len = netinfo->SSID_len;
	if (netinfo->SSID_len > IEEE80211_MAX_SSID_LEN)
		*ssid_len = IEEE80211_MAX_SSID_LEN;
	memcpy(ssid, netinfo->SSID, *ssid_len);

	return 0;
}

static int brcmf_pno_get_result_info_v3(void *data, int result_idx,
					u8 (*ssid)[IEEE80211_MAX_SSID_LEN],
					u8 *ssid_len, u8 *channel,
					enum nl80211_band *band)
{
	struct brcmf_pno_scanresults_v3_le *scanresult =
		(struct brcmf_pno_scanresults_v3_le *)data;
	struct brcmf_pno_net_info_v3_le *netinfo_v3_start =
		brcmf_get_netinfo_v3_array(scanresult);
	struct brcmf_pno_net_info_v3_le *netinfo_v3 =
		&netinfo_v3_start[result_idx];
	u16 chanspec = le16_to_cpu(netinfo_v3->chanspec);

	*channel = CHSPEC_CHANNEL(chanspec);
	*band = chspec_band_to_nl80211(CHSPEC_BAND(chanspec));
	*ssid_len = netinfo_v3->SSID_len;
	if (netinfo_v3->SSID_len > IEEE80211_MAX_SSID_LEN)
		*ssid_len = IEEE80211_MAX_SSID_LEN;
	memcpy(ssid, netinfo_v3->SSID, *ssid_len);

	return 0;
}

/* The count stays at the same offset in all supported result versions. */
static u32 brcmf_pno_get_result_count(void *data)
{
	const struct brcmf_pno_scanresults_le *res = data;

	static_assert(offsetof(struct brcmf_pno_scanresults_v5_le, count) ==
		      offsetof(struct brcmf_pno_scanresults_le, count));
	return le32_to_cpu(res->count);
}

static u32 brcmf_pno_get_result_status(void *data)
{
	const struct brcmf_pno_scanresults_v5_le *v5 = data;
	const struct brcmf_pno_scanresults_le *res = data;

	if (brcmf_pno_result_is_v5(data))
		return le16_to_cpu(v5->status);
	return le32_to_cpu(res->status);
}

static u32 brcmf_pno_min_data_len_any(void)
{
	return min(brcmf_pno_min_data_len(), brcmf_pno_min_data_len_v3());
}

static int brcmf_pno_validate_pfn_results_any(void *data, u32 eventlen)
{
	const struct brcmf_pno_scanresults_le *scanresult = data;

	if (!data || eventlen < sizeof(*scanresult)) {
		brcmf_err("insufficient event data\n");
		return -EINVAL;
	}
	if (brcmf_pno_result_is_v5(data)) {
		const struct brcmf_pno_scanresults_v5_le *v5 = data;
		u16 len = le16_to_cpu(v5->length);
		u32 count = le32_to_cpu(v5->count);

		/* The firmware length includes the header, unlike a count. */
		if (!count || len > eventlen ||
		    len != struct_size(v5, netinfo, count))
			return -EINVAL;
		return 0;
	}
	if (le32_to_cpu(scanresult->version) == BRCMF_PNO_VERSION_3)
		return brcmf_pno_validate_pfn_results_v3(data, eventlen);
	return brcmf_pno_validate_pfn_results(data, eventlen);
}

static int brcmf_pno_get_result_info_any(void *data, int result_idx,
					 u8 (*ssid)[IEEE80211_MAX_SSID_LEN],
					 u8 *ssid_len, u8 *channel,
					 enum nl80211_band *band)
{
	if (!data)
		return -EINVAL;
	if (brcmf_pno_has_v3_netinfo(data))
		return brcmf_pno_get_result_info_v3(data, result_idx, ssid,
						    ssid_len, channel, band);
	return brcmf_pno_get_result_info(data, result_idx, ssid, ssid_len,
					 channel, band);
}

static u32 brcmf_pno_get_bucket_map_any(void *data, int idx,
					struct brcmf_pno_info *pi)
{
	if (!data || !pi)
		return 0;
	if (brcmf_pno_has_v3_netinfo(data))
		return brcmf_pno_get_bucket_map_v3(data, idx, pi);
	return brcmf_pno_get_bucket_map(data, idx, pi);
}

int brcmf_pno_setup_for_version(struct brcmf_pub *drvr, u8 vers)
{
	/*
	 * Event callbacks are immutable and self-dispatch on the packet header
	 * version so a v2 -> v3 config upgrade under wiphy_lock cannot tear
	 * against concurrent lockless event_work readers.
	 */
	switch (vers) {
	case BRCMF_PNO_VERSION_2:
		WRITE_ONCE(drvr->pno_handler.pno_config, brcmf_pno_config_v2);
		WRITE_ONCE(drvr->pno_handler.version, BRCMF_PNO_VERSION_2);
		break;
	case BRCMF_PNO_VERSION_3:
		WRITE_ONCE(drvr->pno_handler.pno_config, brcmf_pno_config_v3);
		WRITE_ONCE(drvr->pno_handler.version, BRCMF_PNO_VERSION_3);
		break;
	default:
		return -EINVAL;
	}
	drvr->pno_handler.get_result_count = brcmf_pno_get_result_count;
	drvr->pno_handler.get_result_status = brcmf_pno_get_result_status;
	drvr->pno_handler.get_bucket_map = brcmf_pno_get_bucket_map_any;
	drvr->pno_handler.get_min_data_len = brcmf_pno_min_data_len_any;
	drvr->pno_handler.get_result_info = brcmf_pno_get_result_info_any;
	drvr->pno_handler.validate_pfn_results =
		brcmf_pno_validate_pfn_results_any;
	return 0;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>
#include <linux/unaligned.h>
#include "bus.h"
#include "proto.h"

static int brcmf_pno_prep_fwconfig(struct brcmf_if *ifp,
				   struct brcmf_pno_info *pi,
				   struct brcmf_pno_config_le *pno_cfg,
				   struct brcmf_gscan_bucket_config **buckets,
				   u32 scan_freq)
{
	struct brcmf_pno_reqs snap;
	int err;

	err = brcmf_pno_snapshot_reqs(pi, &snap, NULL);
	if (err < 0)
		return err;
	return brcmf_pno_prep_fwconfig_reqs(ifp, &snap, pno_cfg, buckets,
					    scan_freq);
}

struct brcmf_pno_test_capture {
	u8 buf[256];
	u32 len;
	unsigned int calls;
};

static int brcmf_pno_test_set_dcmd(struct brcmf_pub *drvr, int ifidx, uint cmd,
				   void *buf, uint len, int *fwerr)
{
	struct brcmf_pno_test_capture *cap = drvr->proto->pd;

	cap->calls++;
	cap->len = min_t(u32, len, sizeof(cap->buf));
	memcpy(cap->buf, buf, cap->len);
	*fwerr = 0;
	return 0;
}

static noinline void brcmf_pno_test_poison_stack(void)
{
	u8 poison[256];

	memset(poison, 0x5a, sizeof(poison));
	barrier_data(poison);
}

static noinline int brcmf_pno_test_call_add_ssid(struct brcmf_if *ifp,
						 struct cfg80211_ssid *ssid)
{
	return brcmf_pno_add_ssid(ifp, ssid, false);
}

static void brcmf_pno_test_validate_truncated_underflow(struct kunit *test)
{
	struct brcmf_pno_scanresults_v2_le v2 = {
		.version = cpu_to_le32(2),
		.count = cpu_to_le32(100),
	};
	struct brcmf_pno_scanresults_v3_le v3 = {
		.version = cpu_to_le32(3),
		.count = cpu_to_le32(100),
	};
	struct brcmf_pno_scanresults_le bad_ver = {
		.version = cpu_to_le32(99),
		.count = cpu_to_le32(0),
	};

	/* Truncated v2/v3 events must not underflow u32 datalen. */
	KUNIT_EXPECT_EQ(test, brcmf_pno_validate_pfn_results(&v2, 12), -EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_pno_validate_pfn_results(&v2, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_pno_validate_pfn_results_v3(&v3, 12),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_pno_validate_pfn_results_v3(&v3, 0),
			-EINVAL);

	/* Unknown scanresults version must be rejected instead of using v1. */
	KUNIT_EXPECT_EQ(test,
			brcmf_pno_validate_pfn_results(&bad_ver,
						       sizeof(bad_ver)),
			-EINVAL);
}

static void brcmf_pno_test_add_ssid_zeroes_padding(struct kunit *test)
{
	struct brcmf_pno_test_capture cap = {};
	struct brcmf_proto proto = {
		.set_dcmd = brcmf_pno_test_set_dcmd,
		.pd = &cap,
	};
	struct brcmf_bus bus_if = { .state = BRCMF_BUS_UP };
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = {};
	struct cfg80211_ssid ssid = { .ssid = "abc", .ssid_len = 3 };
	const struct brcmf_pno_net_param_le *sent;
	size_t hdr = strlen("pfn_add") + 1;
	unsigned int i;
	bool leaked = false;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	mutex_init(&drvr->proto_block);
	drvr->bus_if = &bus_if;
	drvr->proto = &proto;
	ifp.drvr = drvr;

	brcmf_pno_test_poison_stack();
	KUNIT_EXPECT_EQ(test, brcmf_pno_test_call_add_ssid(&ifp, &ssid), 0);
	KUNIT_ASSERT_EQ(test, cap.calls, 1U);
	KUNIT_ASSERT_GE(test, cap.len, hdr + sizeof(*sent));

	sent = (const struct brcmf_pno_net_param_le *)(cap.buf + hdr);
	for (i = ssid.ssid_len; i < sizeof(sent->ssid.SSID); i++) {
		if (sent->ssid.SSID[i] != 0)
			leaked = true;
	}
	KUNIT_EXPECT_FALSE(test, leaked);
}

static void brcmf_pno_test_prep_fwconfig_zero_channels(struct kunit *test)
{
	struct cfg80211_sched_scan_plan plan = { .interval = 30 };
	struct cfg80211_sched_scan_request req = {
		.n_channels = 0,
		.scan_plans = &plan,
		.n_scan_plans = 1,
	};
	struct brcmf_pno_info pi = {
		.n_reqs = 1,
		.reqs = { &req },
	};
	struct brcmf_pno_config_le pno_cfg;
	struct brcmf_gscan_bucket_config *buckets = NULL;
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = {};
	int ret;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	ifp.drvr = drvr;
	mutex_init(&pi.req_lock);
	ret = brcmf_pno_prep_fwconfig(&ifp, &pi, &pno_cfg, &buckets, 30);
	kfree(buckets);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
}

static void brcmf_pno_test_defensive_guards(struct kunit *test)
{
	struct brcmf_pno_scanresults_le v3_hdr = {
		.version = cpu_to_le32(3),
	};
	struct brcmf_cfg80211_info *cfg;
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = {};
	struct cfg80211_ssid bad_ssid = {
		.ssid_len = IEEE80211_MAX_SSID_LEN + 1,
	};
	struct brcmf_pno_info pi = {};
	u8 ssid_out[IEEE80211_MAX_SSID_LEN];
	enum nl80211_band band = NL80211_BAND_2GHZ;
	u8 ssid_len = 0, chan = 0;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	ifp.drvr = drvr;
	mutex_init(&pi.req_lock);

	/* Oversized SSID must be rejected before copying into pfn.ssid.SSID. */
	KUNIT_EXPECT_EQ(test, brcmf_pno_add_ssid(&ifp, &bad_ssid, false),
			-EINVAL);

	/* NULL netinfo_start (v3 passed to v1/v2 helper) must not oops. */
	KUNIT_EXPECT_EQ(test, brcmf_pno_get_bucket_map(&v3_hdr, 0, &pi), 0U);
	KUNIT_EXPECT_EQ(test,
			brcmf_pno_get_result_info(&v3_hdr, 0, &ssid_out,
						  &ssid_len, &chan, &band),
			-EINVAL);

	/* Detach with NULL cfg->pno must be a clean no-op. */
	cfg->pno = NULL;
	brcmf_pno_detach(cfg);

	/* Valid v2 result with 1 entry still passes validation. */
	{
		struct {
			struct brcmf_pno_scanresults_v2_le hdr;
			struct brcmf_pno_net_info_le entry;
		} valid_v2 = {
			.hdr = {
				.version = cpu_to_le32(2),
				.count = cpu_to_le32(1),
			},
		};

		KUNIT_EXPECT_EQ(test,
				brcmf_pno_validate_pfn_results(&valid_v2,
							       sizeof(valid_v2)),
				0);
		KUNIT_EXPECT_EQ(test,
				brcmf_pno_validate_pfn_results(&valid_v2,
							       sizeof(valid_v2) - 1),
				-EINVAL);
	}
}

/* Firmware that takes one pfn_set version and has no pfn_gscan_cfg */
struct brcmf_pno_test_fw {
	u16 version;
	bool gscan;
	bool fail_pfn_enable;
	unsigned int refused, gscan_calls, enabled;
	int n_reqs_at_cfg, n_reqs_at_enable;
	struct brcmf_pno_config_le cfg;
};

static int brcmf_pno_test_fw_set_dcmd(struct brcmf_pub *drvr, int ifidx,
				      uint cmd, void *buf, uint len, int *fwerr)
{
	struct brcmf_pno_test_fw *fw = drvr->proto->pd;
	const char *name = buf;
	void *data = buf + strlen(name) + 1;

	*fwerr = 0;
	if (!strcmp(name, "pfn_set") && get_unaligned_le16(data) != fw->version) {
		fw->refused++;
		*fwerr = -14;	/* BCME_BUFTOOSHORT */
	} else if (!strcmp(name, "pfn_cfg")) {
		if (drvr->config && drvr->config->pno)
			fw->n_reqs_at_cfg = drvr->config->pno->n_reqs;
		memcpy(&fw->cfg, data, sizeof(fw->cfg));
	} else if (!strcmp(name, "pfn_gscan_cfg")) {
		fw->gscan_calls++;
		if (!fw->gscan)
			*fwerr = -23;	/* BCME_UNSUPPORTED */
	} else if (!strcmp(name, "pfn")) {
		u32 en = get_unaligned_le32(data);

		if (en && drvr->config && drvr->config->pno)
			fw->n_reqs_at_enable = drvr->config->pno->n_reqs;
		if (en && fw->fail_pfn_enable)
			*fwerr = -1;
		else
			fw->enabled = en;
	}
	return 0;
}

static struct brcmf_if *brcmf_pno_test_fw_init(struct kunit *test,
					       struct brcmf_pno_test_fw *fw)
{
	struct brcmf_cfg80211_info *cfg;
	struct brcmf_proto *proto;
	struct brcmf_pno_info *pi;
	struct brcmf_bus *bus_if;
	struct brcmf_pub *drvr;
	struct brcmf_if *ifp;
	struct wiphy *wiphy;

	ifp = kunit_kzalloc(test, sizeof(*ifp), GFP_KERNEL);
	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	bus_if = kunit_kzalloc(test, sizeof(*bus_if), GFP_KERNEL);
	wiphy = kunit_kzalloc(test, sizeof(*wiphy), GFP_KERNEL);
	pi = kunit_kzalloc(test, sizeof(*pi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ifp);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	KUNIT_ASSERT_NOT_NULL(test, proto);
	KUNIT_ASSERT_NOT_NULL(test, bus_if);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	KUNIT_ASSERT_NOT_NULL(test, pi);

	mutex_init(&pi->req_lock);
	mutex_init(&drvr->proto_block);
	cfg->pno = pi;
	cfg->d11inf.io_type = BRCMU_D11AC_IOTYPE;
	brcmu_d11_attach(&cfg->d11inf);
	proto->set_dcmd = brcmf_pno_test_fw_set_dcmd;
	proto->pd = fw;
	bus_if->state = BRCMF_BUS_UP;
	drvr->bus_if = bus_if;
	drvr->wiphy = wiphy;	/* bphy_err() uses it */
	drvr->proto = proto;
	drvr->config = cfg;
	drvr->feat_flags = BIT(BRCMF_FEAT_GSCAN);
	ifp->drvr = drvr;
	KUNIT_ASSERT_EQ(test, brcmf_pno_setup_for_version(drvr, 2), 0);
	return ifp;
}

static struct cfg80211_sched_scan_request *
brcmf_pno_test_request(struct kunit *test, int n_channels)
{
	static struct ieee80211_channel chan2 = {
		.band = NL80211_BAND_2GHZ, .center_freq = 2462, .hw_value = 11,
	};
	static struct ieee80211_channel chan5 = {
		.band = NL80211_BAND_5GHZ, .center_freq = 5785, .hw_value = 157,
	};
	static struct cfg80211_sched_scan_plan plan = { .interval = 30 };
	struct cfg80211_sched_scan_request *req;
	int i;

	req = kunit_kzalloc(test, struct_size(req, channels, n_channels),
			    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->n_channels = n_channels;
	req->scan_plans = &plan;
	req->n_scan_plans = 1;
	for (i = 0; i < n_channels; i++)
		req->channels[i] = i & 1 ? &chan5 : &chan2;
	return req;
}

static void brcmf_pno_test_v3_firmware(struct kunit *test)
{
	struct brcmf_pno_test_fw fw = { .version = 3 };
	struct brcmf_if *ifp = brcmf_pno_test_fw_init(test, &fw);
	struct cfg80211_sched_scan_request *req;

	/* Refuses version 2, wants chanspecs and has no buckets */
	req = brcmf_pno_test_request(test, 2);
	KUNIT_ASSERT_EQ(test, brcmf_pno_start_sched_scan(ifp, req), 0);
	KUNIT_EXPECT_EQ(test, fw.refused, 1U);
	KUNIT_EXPECT_EQ(test, fw.gscan_calls, 0U);
	KUNIT_EXPECT_EQ(test, fw.enabled, 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(fw.cfg.channel_num), 2U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(fw.cfg.channel_list[0]), 0x100b);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(fw.cfg.channel_list[1]), 0xd09d);
	KUNIT_EXPECT_EQ(test, brcmf_pno_stop_sched_scan(ifp, 0), 0);
	KUNIT_EXPECT_EQ(test, fw.enabled, 0U);

	/* Too many channels to list; version 2 is not tried again */
	req = brcmf_pno_test_request(test, BRCMF_NUMCHANNELS + 1);
	KUNIT_ASSERT_EQ(test, brcmf_pno_start_sched_scan(ifp, req), 0);
	KUNIT_EXPECT_EQ(test, fw.refused, 1U);
	KUNIT_EXPECT_EQ(test, fw.enabled, 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(fw.cfg.channel_num), 0U);

	KUNIT_EXPECT_EQ(test, brcmf_pno_stop_sched_scan(ifp, 0), 0);

	/* A second request needs buckets: refused, the first one goes on */
	req = brcmf_pno_test_request(test, 2);
	KUNIT_ASSERT_EQ(test, brcmf_pno_start_sched_scan(ifp, req), 0);
	fw.enabled = 0;
	req = brcmf_pno_test_request(test, 2);
	req->reqid = 1;
	KUNIT_EXPECT_EQ(test, brcmf_pno_start_sched_scan(ifp, req), -EBADE);
	KUNIT_EXPECT_EQ(test, fw.gscan_calls, 1U);
	KUNIT_EXPECT_EQ(test, fw.enabled, 1U);
}

static void brcmf_pno_test_v2_firmware(struct kunit *test)
{
	struct brcmf_pno_test_fw fw = { .version = 2, .gscan = true };
	struct brcmf_if *ifp = brcmf_pno_test_fw_init(test, &fw);
	struct cfg80211_sched_scan_request *req;

	req = brcmf_pno_test_request(test, 2);
	KUNIT_ASSERT_EQ(test, brcmf_pno_start_sched_scan(ifp, req), 0);
	KUNIT_EXPECT_EQ(test, fw.refused, 0U);
	KUNIT_EXPECT_EQ(test, fw.gscan_calls, 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(fw.cfg.channel_list[0]), 11);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(fw.cfg.channel_list[1]), 157);
	KUNIT_EXPECT_EQ(test, brcmf_pno_stop_sched_scan(ifp, 0), 0);

	req = brcmf_pno_test_request(test, BRCMF_NUMCHANNELS + 1);
	KUNIT_EXPECT_EQ(test, brcmf_pno_start_sched_scan(ifp, req), -ENOSPC);
	KUNIT_EXPECT_EQ(test, fw.enabled, 0U);

	/* Refusing both versions leaves version 2 selected */
	fw.version = 9;
	req = brcmf_pno_test_request(test, 2);
	KUNIT_EXPECT_LT(test, brcmf_pno_start_sched_scan(ifp, req), 0);
	KUNIT_EXPECT_EQ(test, fw.refused, 2U);
	KUNIT_EXPECT_EQ(test, ifp->drvr->pno_handler.version, 2);
}

static void brcmf_pno_test_v3_result_band(struct kunit *test)
{
	static const struct {
		u16 chanspec;
		u8 channel;
		enum nl80211_band band;
	} t[] = {
		{ 0x100b, 11, NL80211_BAND_2GHZ },
		{ 0xd09d, 157, NL80211_BAND_5GHZ },
		{ 0x5025, 37, NL80211_BAND_6GHZ },
	};
	struct {
		struct brcmf_pno_scanresults_v3_le hdr;
		struct brcmf_pno_net_info_v3_le entry;
	} res = {};
	u8 ssid[IEEE80211_MAX_SSID_LEN];
	enum nl80211_band band;
	u8 ssid_len, channel;
	int i;

	for (i = 0; i < ARRAY_SIZE(t); i++) {
		res.entry.chanspec = cpu_to_le16(t[i].chanspec);
		KUNIT_EXPECT_EQ(test,
				brcmf_pno_get_result_info_v3(&res, 0, &ssid,
							     &ssid_len,
							     &channel, &band),
				0);
		KUNIT_EXPECT_EQ(test, channel, t[i].channel);
		KUNIT_EXPECT_EQ(test, band, t[i].band);
	}
}

static void brcmf_pno_test_v3_version_check(struct kunit *test)
{
	struct {
		struct brcmf_pno_scanresults_v3_le hdr;
		struct brcmf_pno_net_info_v3_le entry;
	} res = {
		.hdr = {
			.version = cpu_to_le32(BRCMF_PNO_VERSION_3),
			.count = cpu_to_le32(1),
		},
	};

	KUNIT_EXPECT_EQ(test,
			brcmf_pno_validate_pfn_results_v3(&res, sizeof(res)),
			0);
	KUNIT_EXPECT_EQ(test,
			brcmf_pno_validate_pfn_results_v3(&res,
							  sizeof(res) - 1),
			-EINVAL);

	/* v1, v2, and unknown versions must be rejected by the v3 validator. */
	res.hdr.version = cpu_to_le32(1);
	KUNIT_EXPECT_EQ(test,
			brcmf_pno_validate_pfn_results_v3(&res, sizeof(res)),
			-EINVAL);
	res.hdr.version = cpu_to_le32(BRCMF_PNO_VERSION_2);
	KUNIT_EXPECT_EQ(test,
			brcmf_pno_validate_pfn_results_v3(&res, sizeof(res)),
			-EINVAL);
	res.hdr.version = cpu_to_le32(99);
	KUNIT_EXPECT_EQ(test,
			brcmf_pno_validate_pfn_results_v3(&res, sizeof(res)),
			-EINVAL);
}

static void brcmf_pno_test_bucket_map_zero_len_ssid(struct kunit *test)
{
	static const u8 target_bssid[ETH_ALEN] = {
		0x02, 0x11, 0x22, 0x33, 0x44, 0x55
	};
	static const u8 other_bssid[ETH_ALEN] = {
		0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee
	};
	struct cfg80211_match_set ms = {};
	struct cfg80211_sched_scan_request req = {
		.match_sets = &ms,
		.n_match_sets = 1,
	};
	struct brcmf_pno_info pi = {
		.n_reqs = 1,
		.reqs = { &req },
	};
	struct {
		struct brcmf_pno_scanresults_v2_le hdr;
		struct brcmf_pno_net_info_le entry;
	} res_v2 = {
		.hdr = {
			.version = cpu_to_le32(BRCMF_PNO_VERSION_2),
			.count = cpu_to_le32(1),
		},
	};
	struct {
		struct brcmf_pno_scanresults_v3_le hdr;
		struct brcmf_pno_net_info_v3_le entry;
	} res_v3 = {
		.hdr = {
			.version = cpu_to_le32(BRCMF_PNO_VERSION_3),
			.count = cpu_to_le32(1),
		},
	};

	mutex_init(&pi.req_lock);
	memcpy(ms.bssid, target_bssid, ETH_ALEN);
	ms.ssid.ssid_len = 0;

	/* Hidden-SSID AP with a different BSSID must not match BSSID-only set. */
	res_v2.entry.SSID_len = 0;
	memcpy(res_v2.entry.bssid, other_bssid, ETH_ALEN);
	KUNIT_EXPECT_EQ(test, brcmf_pno_get_bucket_map(&res_v2, 0, &pi), 0U);

	res_v3.entry.SSID_len = 0;
	memcpy(res_v3.entry.bssid, other_bssid, ETH_ALEN);
	KUNIT_EXPECT_EQ(test, brcmf_pno_get_bucket_map_v3(&res_v3, 0, &pi), 0U);

	/* Hidden-SSID AP with the matching BSSID still matches both v2 and v3. */
	memcpy(res_v2.entry.bssid, target_bssid, ETH_ALEN);
	KUNIT_EXPECT_EQ(test, brcmf_pno_get_bucket_map(&res_v2, 0, &pi), 1U);

	memcpy(res_v3.entry.bssid, target_bssid, ETH_ALEN);
	KUNIT_EXPECT_EQ(test, brcmf_pno_get_bucket_map_v3(&res_v3, 0, &pi), 1U);

	/* NULL pointers return 0 cleanly. */
	KUNIT_EXPECT_EQ(test, brcmf_pno_get_bucket_map(NULL, 0, &pi), 0U);
	KUNIT_EXPECT_EQ(test, brcmf_pno_get_bucket_map_v3(NULL, 0, &pi), 0U);
	KUNIT_EXPECT_EQ(test, brcmf_pno_get_bucket_map_v3(&res_v3, 0, NULL), 0U);
}

static void brcmf_pno_test_active_ssid_binary(struct kunit *test)
{
	struct cfg80211_ssid active_list[1] = {
		{ .ssid = { 'a', 'b', '\0', 'c' }, .ssid_len = 4 },
	};
	struct cfg80211_ssid same = {
		.ssid = { 'a', 'b', '\0', 'c' }, .ssid_len = 4,
	};
	struct cfg80211_ssid diff_after_nul = {
		.ssid = { 'a', 'b', '\0', 'd' }, .ssid_len = 4,
	};
	struct cfg80211_ssid oversized = {
		.ssid_len = IEEE80211_MAX_SSID_LEN + 1,
	};
	struct cfg80211_sched_scan_request req = {
		.ssids = active_list,
		.n_ssids = ARRAY_SIZE(active_list),
	};

	KUNIT_EXPECT_TRUE(test, brcmf_is_ssid_active(&same, &req));
	KUNIT_EXPECT_FALSE(test, brcmf_is_ssid_active(&diff_after_nul, &req));
	KUNIT_EXPECT_FALSE(test, brcmf_is_ssid_active(&oversized, &req));
	KUNIT_EXPECT_FALSE(test, brcmf_is_ssid_active(&same, NULL));
}

static void brcmf_pno_test_prep_fwconfig_freq_clamp(struct kunit *test)
{
	struct ieee80211_channel ch = {
		.band = NL80211_BAND_2GHZ,
		.hw_value = 11,
	};
	struct cfg80211_sched_scan_plan plan_wrap = { .interval = 2560 };
	struct cfg80211_sched_scan_plan plan_small = { .interval = 5 };
	struct cfg80211_sched_scan_plan plan_mid = { .interval = 30 };
	struct cfg80211_sched_scan_request *r0, *r1, *r2;
	struct brcmf_pno_info pi = {};
	struct brcmf_pno_config_le pno_cfg;
	struct brcmf_gscan_bucket_config *buckets = NULL;
	struct brcmf_pub *drvr;
	struct brcmf_if ifp = {};
	int ret;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_EQ(test, brcmf_pno_setup_for_version(drvr, 2), 0);
	ifp.drvr = drvr;

	r0 = kunit_kzalloc(test, struct_size(r0, channels, 1), GFP_KERNEL);
	r1 = kunit_kzalloc(test, struct_size(r1, channels, 1), GFP_KERNEL);
	r2 = kunit_kzalloc(test, struct_size(r2, channels, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r0);
	KUNIT_ASSERT_NOT_NULL(test, r1);
	KUNIT_ASSERT_NOT_NULL(test, r2);

	r0->n_channels = 1;
	r0->channels[0] = &ch;
	r0->scan_plans = &plan_wrap;
	r0->n_scan_plans = 1;

	r1->n_channels = 1;
	r1->channels[0] = &ch;
	r1->scan_plans = &plan_small;
	r1->n_scan_plans = 1;

	r2->n_channels = 1;
	r2->channels[0] = &ch;
	r2->scan_plans = &plan_mid;
	r2->n_scan_plans = 1;

	pi.n_reqs = 3;
	pi.reqs[0] = r0;
	pi.reqs[1] = r1;
	pi.reqs[2] = r2;
	mutex_init(&pi.req_lock);

	/* Zero scan_freq must be rejected before division. */
	KUNIT_EXPECT_EQ(test,
			brcmf_pno_prep_fwconfig(&ifp, &pi, &pno_cfg, &buckets,
						0),
			-EINVAL);
	KUNIT_EXPECT_NULL(test, buckets);

	/* 2560 / 10 == 256 must saturate at U8_MAX (255), not wrap to 0 -> 1. */
	ret = brcmf_pno_prep_fwconfig(&ifp, &pi, &pno_cfg, &buckets, 10);
	KUNIT_ASSERT_EQ(test, ret, 3);
	KUNIT_ASSERT_NOT_NULL(test, buckets);
	KUNIT_EXPECT_EQ(test, buckets[0].bucket_freq_multiple, U8_MAX);
	KUNIT_EXPECT_EQ(test, buckets[1].bucket_freq_multiple, 1U);
	KUNIT_EXPECT_EQ(test, buckets[2].bucket_freq_multiple, 3U);
	kfree(buckets);
}

static void brcmf_pno_test_immutable_event_callbacks_across_v2_v3(struct kunit *test)
{
	struct brcmf_pno_test_fw fw = { .version = 3 };
	struct brcmf_if *ifp = brcmf_pno_test_fw_init(test, &fw);
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_info *pi = ifp_to_pno(ifp);
	struct cfg80211_match_set ms = {
		.ssid = { .ssid = "aurora-pno", .ssid_len = 10 },
	};
	struct cfg80211_sched_scan_request *req;
	typeof(drvr->pno_handler) before = drvr->pno_handler;
	struct {
		struct brcmf_pno_scanresults_v2_le hdr;
		struct brcmf_pno_net_info_le entries[2];
	} *res_v2;
	struct {
		struct brcmf_pno_scanresults_v3_le hdr;
		struct brcmf_pno_net_info_v3_le entries[2];
	} *res_v3;
	u8 ssid[IEEE80211_MAX_SSID_LEN];
	enum nl80211_band band;
	u8 ssid_len, channel;

	req = brcmf_pno_test_request(test, 2);
	req->reqid = 7;
	req->match_sets = &ms;
	req->n_match_sets = 1;

	/* Upgrading v2 -> v3 must keep all 6 event-parsing callbacks immutable. */
	KUNIT_ASSERT_EQ(test, brcmf_pno_start_sched_scan(ifp, req), 0);
	KUNIT_EXPECT_EQ(test, drvr->pno_handler.version, BRCMF_PNO_VERSION_3);
	KUNIT_EXPECT_PTR_EQ(test, drvr->pno_handler.pno_config,
			    &brcmf_pno_config_v3);
	KUNIT_EXPECT_PTR_EQ(test, drvr->pno_handler.get_min_data_len,
			    before.get_min_data_len);
	KUNIT_EXPECT_PTR_EQ(test, drvr->pno_handler.get_result_count,
			    before.get_result_count);
	KUNIT_EXPECT_PTR_EQ(test, drvr->pno_handler.get_result_status,
			    before.get_result_status);
	KUNIT_EXPECT_PTR_EQ(test, drvr->pno_handler.validate_pfn_results,
			    before.validate_pfn_results);
	KUNIT_EXPECT_PTR_EQ(test, drvr->pno_handler.get_result_info,
			    before.get_result_info);
	KUNIT_EXPECT_PTR_EQ(test, drvr->pno_handler.get_bucket_map,
			    before.get_bucket_map);

	/*
	 * Allocate exact-size v2 buffer (16 + 2 * 44 = 104 B) on heap so KASAN
	 * would immediately flag a torn v3 48-byte stride OOB read.
	 */
	res_v2 = kunit_kzalloc(test, sizeof(*res_v2), GFP_KERNEL);
	res_v3 = kunit_kzalloc(test, sizeof(*res_v3), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, res_v2);
	KUNIT_ASSERT_NOT_NULL(test, res_v3);

	res_v2->hdr.version = cpu_to_le32(BRCMF_PNO_VERSION_2);
	res_v2->hdr.count = cpu_to_le32(2);
	res_v2->entries[1].channel = 36;
	res_v2->entries[1].SSID_len = 10;
	memcpy(res_v2->entries[1].SSID, "aurora-pno", 10);

	res_v3->hdr.version = cpu_to_le32(BRCMF_PNO_VERSION_3);
	res_v3->hdr.count = cpu_to_le32(2);
	res_v3->entries[1].chanspec = cpu_to_le16(0xd09d);
	res_v3->entries[1].SSID_len = 10;
	memcpy(res_v3->entries[1].SSID, "aurora-pno", 10);

	/* Both v2 and v3 events self-dispatch cleanly after upgrade to v3. */
	KUNIT_EXPECT_EQ(test,
			drvr->pno_handler.validate_pfn_results(res_v2,
							       sizeof(*res_v2)),
			0);
	KUNIT_EXPECT_EQ(test,
			drvr->pno_handler.get_result_info(res_v2, 1, &ssid,
							  &ssid_len, &channel,
							  &band),
			0);
	KUNIT_EXPECT_EQ(test, channel, 36U);
	KUNIT_EXPECT_EQ(test, band, NL80211_BAND_5GHZ);
	KUNIT_EXPECT_EQ(test, ssid_len, 10U);
	KUNIT_EXPECT_EQ(test, drvr->pno_handler.get_bucket_map(res_v2, 1, pi),
			1U);

	KUNIT_EXPECT_EQ(test,
			drvr->pno_handler.validate_pfn_results(res_v3,
							       sizeof(*res_v3)),
			0);
	KUNIT_EXPECT_EQ(test,
			drvr->pno_handler.validate_pfn_results(res_v3,
							       sizeof(*res_v2)),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			drvr->pno_handler.get_result_info(res_v3, 1, &ssid,
							  &ssid_len, &channel,
							  &band),
			0);
	KUNIT_EXPECT_EQ(test, channel, 157U);
	KUNIT_EXPECT_EQ(test, band, NL80211_BAND_5GHZ);
	KUNIT_EXPECT_EQ(test, drvr->pno_handler.get_bucket_map(res_v3, 1, pi),
			1U);
}

static void brcmf_pno_test_staged_publish_and_clear_slot(struct kunit *test)
{
	struct brcmf_pno_test_fw fw = { .version = 2, .gscan = false };
	struct brcmf_if *ifp = brcmf_pno_test_fw_init(test, &fw);
	struct brcmf_pno_info *pi = ifp_to_pno(ifp);
	struct cfg80211_sched_scan_request *r1, *r2;

	r1 = brcmf_pno_test_request(test, 2);
	r1->reqid = 10;
	r2 = brcmf_pno_test_request(test, 2);
	r2->reqid = 20;

	/* Failing gscan config must never publish r1 into pi->reqs[]. */
	fw.n_reqs_at_cfg = -1;
	KUNIT_EXPECT_EQ(test, brcmf_pno_start_sched_scan(ifp, r1), -EBADE);
	KUNIT_EXPECT_EQ(test, fw.n_reqs_at_cfg, 0);
	KUNIT_EXPECT_EQ(test, pi->n_reqs, 0);
	KUNIT_EXPECT_NULL(test, pi->reqs[0]);

	/* Succeeding start publishes r1 only right before enabling pfn=1. */
	fw.gscan = true;
	fw.n_reqs_at_cfg = -1;
	fw.n_reqs_at_enable = -1;
	KUNIT_ASSERT_EQ(test, brcmf_pno_start_sched_scan(ifp, r1), 0);
	KUNIT_EXPECT_EQ(test, fw.n_reqs_at_cfg, 0);
	KUNIT_EXPECT_EQ(test, fw.n_reqs_at_enable, 1);
	KUNIT_EXPECT_EQ(test, pi->n_reqs, 1);
	KUNIT_EXPECT_PTR_EQ(test, pi->reqs[0], r1);

	/* Failing pfn=1 rolls back published r2 and NULLs its vacated slot. */
	fw.fail_pfn_enable = true;
	fw.n_reqs_at_cfg = -1;
	fw.n_reqs_at_enable = -1;
	KUNIT_EXPECT_LT(test, brcmf_pno_start_sched_scan(ifp, r2), 0);
	KUNIT_EXPECT_EQ(test, pi->n_reqs, 1);
	KUNIT_EXPECT_PTR_EQ(test, pi->reqs[0], r1);
	KUNIT_EXPECT_NULL(test, pi->reqs[1]);

	/* Store r2 and verify remove_request clears vacated tail slots. */
	fw.fail_pfn_enable = false;
	KUNIT_ASSERT_EQ(test, brcmf_pno_start_sched_scan(ifp, r2), 0);
	KUNIT_EXPECT_EQ(test, pi->n_reqs, 2);
	KUNIT_EXPECT_PTR_EQ(test, pi->reqs[1], r2);

	KUNIT_EXPECT_EQ(test, brcmf_pno_stop_sched_scan(ifp, 10), 0);
	KUNIT_EXPECT_EQ(test, pi->n_reqs, 1);
	KUNIT_EXPECT_PTR_EQ(test, pi->reqs[0], r2);
	KUNIT_EXPECT_NULL(test, pi->reqs[1]);

	KUNIT_EXPECT_EQ(test, brcmf_pno_stop_sched_scan(ifp, 20), 0);
	KUNIT_EXPECT_EQ(test, pi->n_reqs, 0);
	KUNIT_EXPECT_NULL(test, pi->reqs[0]);
}

static void brcmf_pno_test_v5_results(struct kunit *test)
{
	/* Wire bytes, independent of the C layout. One match, flags set. */
	u8 event[112] __aligned(4) = {
		5, 0, 64, 0, 1, 0, 1, 0, 1,
		[22] = 0x25, 0x50, 3, 0, 0, 0, 'a', 0, 'b',
		[70] = 0x9d, 0xd0, 2, 0, 0, 0, 'a', 'b',
	};
	struct cfg80211_match_set ms = {
		.ssid = { .ssid = { 'a', 0, 'b' }, .ssid_len = 3 },
	};
	struct cfg80211_sched_scan_request req = {
		.match_sets = &ms,
		.n_match_sets = 1,
	};
	struct brcmf_pno_info pi = { .reqs = { &req }, .n_reqs = 1 };
	struct pno_struct_handler *h;
	struct brcmf_pub *drvr;
	u8 ssid[IEEE80211_MAX_SSID_LEN], len, chan;
	enum nl80211_band band;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_EQ(test, brcmf_pno_setup_for_version(drvr, 2), 0);
	h = &drvr->pno_handler;
	mutex_init(&pi.req_lock);
	KUNIT_EXPECT_EQ(test, h->get_result_status(event), 1U);
	KUNIT_EXPECT_EQ(test, h->get_result_count(event), 1U);
	KUNIT_ASSERT_EQ(test, h->validate_pfn_results(event, 64), 0);
	KUNIT_ASSERT_EQ(test, h->get_result_info(event, 0, &ssid, &len,
						 &chan, &band), 0);
	KUNIT_EXPECT_EQ(test, chan, 37);
	KUNIT_EXPECT_EQ(test, band, NL80211_BAND_6GHZ);
	KUNIT_EXPECT_EQ(test, len, 3);
	KUNIT_EXPECT_MEMEQ(test, ssid, ms.ssid.ssid, 3);
	KUNIT_EXPECT_EQ(test, h->get_bucket_map(event, 0, &pi), 1U);

	/* A second record changes the length in the high half of word 0. */
	event[2] = sizeof(event);
	event[8] = 2;
	KUNIT_ASSERT_EQ(test, brcmf_pno_setup_for_version(drvr, 3), 0);
	KUNIT_ASSERT_EQ(test, h->validate_pfn_results(event, sizeof(event)), 0);
	KUNIT_ASSERT_EQ(test, h->get_result_info(event, 1, &ssid, &len,
						 &chan, &band), 0);
	KUNIT_EXPECT_EQ(test, chan, 157);
	KUNIT_EXPECT_EQ(test, band, NL80211_BAND_5GHZ);
	KUNIT_EXPECT_EQ(test, len, 2);
	KUNIT_EXPECT_MEMEQ(test, ssid, "ab", 2);
	KUNIT_EXPECT_EQ(test, h->get_bucket_map(event, 1, &pi), 0U);
}

static void brcmf_pno_test_v5_bounds(struct kunit *test)
{
	u8 event[64] __aligned(4) = { 5, 0, 64, 0, 1, 0, 0, 0, 1 };
	struct pno_struct_handler *h;
	struct brcmf_pub *drvr;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	KUNIT_ASSERT_EQ(test, brcmf_pno_setup_for_version(drvr, 3), 0);
	h = &drvr->pno_handler;
	KUNIT_EXPECT_EQ(test, h->validate_pfn_results(event, 12), -EINVAL);
	KUNIT_EXPECT_EQ(test, h->validate_pfn_results(event, 63), -EINVAL);
	event[2] = 15;
	KUNIT_EXPECT_EQ(test, h->validate_pfn_results(event, 64), -EINVAL);
	event[2] = 63;
	KUNIT_EXPECT_EQ(test, h->validate_pfn_results(event, 64), -EINVAL);
	event[2] = 64;
	event[8] = 2;
	KUNIT_EXPECT_EQ(test, h->validate_pfn_results(event, 64), -EINVAL);
	event[8] = 1;
	event[0] = 6;
	KUNIT_EXPECT_EQ(test, h->validate_pfn_results(event, 64), -EINVAL);
	event[0] = 3;
	KUNIT_EXPECT_EQ(test, h->validate_pfn_results(event, 64), -EINVAL);
}

static struct kunit_case brcmf_pno_test_cases[] = {
	KUNIT_CASE(brcmf_pno_test_v5_results),
	KUNIT_CASE(brcmf_pno_test_v5_bounds),
	KUNIT_CASE(brcmf_pno_test_v3_firmware),
	KUNIT_CASE(brcmf_pno_test_v2_firmware),
	KUNIT_CASE(brcmf_pno_test_v3_result_band),
	KUNIT_CASE(brcmf_pno_test_validate_truncated_underflow),
	KUNIT_CASE(brcmf_pno_test_add_ssid_zeroes_padding),
	KUNIT_CASE(brcmf_pno_test_prep_fwconfig_zero_channels),
	KUNIT_CASE(brcmf_pno_test_defensive_guards),
	KUNIT_CASE(brcmf_pno_test_v3_version_check),
	KUNIT_CASE(brcmf_pno_test_bucket_map_zero_len_ssid),
	KUNIT_CASE(brcmf_pno_test_active_ssid_binary),
	KUNIT_CASE(brcmf_pno_test_prep_fwconfig_freq_clamp),
	KUNIT_CASE(brcmf_pno_test_immutable_event_callbacks_across_v2_v3),
	KUNIT_CASE(brcmf_pno_test_staged_publish_and_clear_slot),
	{}
};

static struct kunit_suite brcmf_pno_test_suite = {
	.name = "brcmfmac-pno",
	.test_cases = brcmf_pno_test_cases,
};

kunit_test_suite(brcmf_pno_test_suite);
#endif
