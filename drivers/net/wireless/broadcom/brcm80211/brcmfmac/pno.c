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

#define ifp_to_pno(_ifp)	((_ifp)->drvr->config->pno)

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

	/* if last we are done */
	if (!pi->n_reqs || i == pi->n_reqs)
		goto done;

	/* fill the gap with remaining requests */
	while (i <= pi->n_reqs - 1) {
		pi->reqs[i] = pi->reqs[i + 1];
		i++;
	}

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
	if (err)
		bphy_err(drvr, "pfn_set failed, err=%d\n", err);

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
	if (err)
		bphy_err(drvr, "pfn_set failed, err=%d\n", err);

exit:
	return err;
}

static int brcmf_pno_config(struct brcmf_if *ifp, u32 scan_freq, u32 mscan,
			    u32 bestn)
{
	return ifp->drvr->pno_handler.pno_config(ifp, scan_freq, mscan, bestn);
}

static int brcmf_pno_set_random(struct brcmf_if *ifp, struct brcmf_pno_info *pi)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_macaddr_le pfn_mac;
	u8 *mac_addr = NULL;
	u8 *mac_mask = NULL;
	int err, i, ri;

	for (ri = 0; ri < pi->n_reqs; ri++)
		if (pi->reqs[ri]->flags & NL80211_SCAN_FLAG_RANDOM_ADDR) {
			mac_addr = pi->reqs[ri]->mac_addr;
			mac_mask = pi->reqs[ri]->mac_addr_mask;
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
		  pi->reqs[ri]->reqid, pfn_mac.mac);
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

	if (!ssid || !req->ssids || !req->n_ssids)
		return false;

	for (i = 0; i < req->n_ssids; i++) {
		if (ssid->ssid_len == req->ssids[i].ssid_len) {
			if (!strncmp(ssid->ssid, req->ssids[i].ssid,
				     ssid->ssid_len))
				return true;
		}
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

static int brcmf_pno_get_bucket_channels(struct cfg80211_sched_scan_request *r,
					 struct brcmf_pno_config_le *pno_cfg)
{
	u32 n_chan = le32_to_cpu(pno_cfg->channel_num);
	u16 chan;
	int i, err;

	for (i = 0; i < r->n_channels; i++) {
		if (n_chan >= BRCMF_NUMCHANNELS) {
			err = -ENOSPC;
			goto done;
		}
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

static int brcmf_pno_prep_fwconfig(struct brcmf_pno_info *pi,
				   struct brcmf_pno_config_le *pno_cfg,
				   struct brcmf_gscan_bucket_config **buckets,
				   u32 *scan_freq)
{
	struct cfg80211_sched_scan_request *sr;
	struct brcmf_gscan_bucket_config *fw_buckets;
	int i, err, chidx;

	brcmf_dbg(SCAN, "n_reqs=%d\n", pi->n_reqs);
	if (WARN_ON(!pi->n_reqs))
		return -ENODATA;

	/*
	 * actual scan period is determined using gcd() for each
	 * scheduled scan period.
	 */
	*scan_freq = pi->reqs[0]->scan_plans[0].interval;
	for (i = 1; i < pi->n_reqs; i++) {
		sr = pi->reqs[i];
		*scan_freq = gcd(sr->scan_plans[0].interval, *scan_freq);
	}
	if (*scan_freq < BRCMF_PNO_SCHED_SCAN_MIN_PERIOD) {
		brcmf_dbg(SCAN, "scan period too small, using minimum\n");
		*scan_freq = BRCMF_PNO_SCHED_SCAN_MIN_PERIOD;
	}

	*buckets = NULL;
	fw_buckets = kzalloc_objs(*fw_buckets, pi->n_reqs);
	if (!fw_buckets)
		return -ENOMEM;

	memset(pno_cfg, 0, sizeof(*pno_cfg));
	for (i = 0; i < pi->n_reqs; i++) {
		sr = pi->reqs[i];
		chidx = brcmf_pno_get_bucket_channels(sr, pno_cfg);
		if (chidx <= 0) {
			err = chidx < 0 ? chidx : -EINVAL;
			goto fail;
		}
		fw_buckets[i].bucket_end_index = chidx - 1;
		fw_buckets[i].bucket_freq_multiple =
			sr->scan_plans[0].interval / *scan_freq;
		/* assure period is non-zero */
		if (!fw_buckets[i].bucket_freq_multiple)
			fw_buckets[i].bucket_freq_multiple = 1;
		fw_buckets[i].flag = BRCMF_PNO_REPORT_NO_BATCH;
	}

	if (BRCMF_SCAN_ON()) {
		brcmf_err("base period=%u\n", *scan_freq);
		for (i = 0; i < pi->n_reqs; i++) {
			brcmf_err("[%d] period %u max %u repeat %u flag %x idx %u\n",
				  i, fw_buckets[i].bucket_freq_multiple,
				  le16_to_cpu(fw_buckets[i].max_freq_multiple),
				  fw_buckets[i].repeat, fw_buckets[i].flag,
				  fw_buckets[i].bucket_end_index);
		}
	}
	*buckets = fw_buckets;
	return pi->n_reqs;

fail:
	kfree(fw_buckets);
	return err;
}

static int brcmf_pno_config_networks(struct brcmf_if *ifp,
				     struct brcmf_pno_info *pi)
{
	struct cfg80211_sched_scan_request *r;
	struct cfg80211_match_set *ms;
	bool active;
	int i, j, err = 0;

	for (i = 0; i < pi->n_reqs; i++) {
		r = pi->reqs[i];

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

static int brcmf_pno_config_sched_scans(struct brcmf_if *ifp)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_pno_info *pi;
	struct brcmf_gscan_config *gscan_cfg;
	struct brcmf_gscan_bucket_config *buckets;
	struct brcmf_pno_config_le pno_cfg;
	size_t gsz;
	u32 scan_freq;
	int err, n_buckets;

	pi = ifp_to_pno(ifp);
	n_buckets = brcmf_pno_prep_fwconfig(pi, &pno_cfg, &buckets,
					    &scan_freq);
	if (n_buckets < 0)
		return n_buckets;

	gsz = struct_size(gscan_cfg, bucket, n_buckets);
	gscan_cfg = kzalloc(gsz, GFP_KERNEL);
	if (!gscan_cfg) {
		err = -ENOMEM;
		goto free_buckets;
	}

	/* clean up everything */
	err = brcmf_pno_clean(ifp);
	if  (err < 0) {
		bphy_err(drvr, "failed error=%d\n", err);
		goto free_gscan;
	}

	/* configure pno */
	err = brcmf_pno_config(ifp, scan_freq, 0, 0);
	if (err < 0)
		goto free_gscan;

	err = brcmf_pno_channel_config(ifp, &pno_cfg);
	if (err < 0)
		goto clean;

	gscan_cfg->version = cpu_to_le16(BRCMF_GSCAN_CFG_VERSION);
	gscan_cfg->retry_threshold = GSCAN_RETRY_THRESHOLD;
	gscan_cfg->buffer_threshold = GSCAN_BATCH_NO_THR_SET;
	gscan_cfg->flags = BRCMF_GSCAN_CFG_ALL_BUCKETS_IN_1ST_SCAN;

	gscan_cfg->count_of_channel_buckets = n_buckets;
	memcpy(gscan_cfg->bucket, buckets,
	       array_size(n_buckets, sizeof(*buckets)));

	err = brcmf_fil_iovar_data_set(ifp, "pfn_gscan_cfg", gscan_cfg, gsz);

	if (err < 0)
		goto clean;

	/* configure random mac */
	err = brcmf_pno_set_random(ifp, pi);
	if (err < 0)
		goto clean;

	err = brcmf_pno_config_networks(ifp, pi);
	if (err < 0)
		goto clean;

	/* Enable the PNO */
	err = brcmf_fil_iovar_int_set(ifp, "pfn", 1);

clean:
	if (err < 0)
		brcmf_pno_clean(ifp);
free_gscan:
	kfree(gscan_cfg);
free_buckets:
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
	ret = brcmf_pno_store_request(pi, req);
	if (ret < 0)
		return ret;

	ret = brcmf_pno_config_sched_scans(ifp);
	if (ret < 0) {
		brcmf_pno_remove_request(pi, req->reqid);
		if (pi->n_reqs)
			(void)brcmf_pno_config_sched_scans(ifp);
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
	if (!pi->n_reqs)
		return 0;

	err = brcmf_pno_remove_request(pi, reqid);
	if (err)
		return err;

	brcmf_pno_clean(ifp);

	if (pi->n_reqs)
		(void)brcmf_pno_config_sched_scans(ifp);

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

static struct brcmf_pno_net_info_v3_le *
brcmf_get_netinfo_v3_array(void*pfn_v3_data)
{
	struct brcmf_pno_scanresults_v3_le *pfn_v3 =
		(struct brcmf_pno_scanresults_v3_le *)pfn_v3_data;
	return (struct brcmf_pno_net_info_v3_le *) (pfn_v3 + 1);
}

static u32 brcmf_pno_get_bucket_map(void *data, int idx, struct brcmf_pno_info *pi)
{
	struct brcmf_pno_net_info_le *netinfo_start =
		brcmf_get_netinfo_array(data);
	struct brcmf_pno_net_info_le *ni;
	struct cfg80211_sched_scan_request *req;
	struct cfg80211_match_set *ms;
	u32 bucket_map = 0;
	int i, j;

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
			if (ms->ssid.ssid_len == ni->SSID_len &&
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
	struct brcmf_pno_net_info_v3_le *netinfo_v3_start =
		brcmf_get_netinfo_v3_array(data);
	struct brcmf_pno_net_info_v3_le *ni = &netinfo_v3_start[idx];
	struct cfg80211_sched_scan_request *req;
	struct cfg80211_match_set *ms;
	u32 bucket_map = 0;
	int i, j;

	mutex_lock(&pi->req_lock);
	for (i = 0; i < pi->n_reqs; i++) {
		req = pi->reqs[i];

		if (!req->n_match_sets)
			continue;
		for (j = 0; j < req->n_match_sets; j++) {
			ms = &req->match_sets[j];
			if (ms->ssid.ssid_len == ni->SSID_len &&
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

	*channel = CHSPEC_CHANNEL(netinfo_v3->chanspec);
	*band = fwil_band_to_nl80211(CHSPEC_BAND(netinfo_v3->chanspec));
	*ssid_len = netinfo_v3->SSID_len;
	if (netinfo_v3->SSID_len > IEEE80211_MAX_SSID_LEN)
		*ssid_len = IEEE80211_MAX_SSID_LEN;
	memcpy(ssid, netinfo_v3->SSID, *ssid_len);

	return 0;
}

/* The count and status fields are in the same place for v1/2/3 */
static u32 brcmf_pno_get_result_count_v123(void *data)
{
	struct brcmf_pno_scanresults_le *results =
		(struct brcmf_pno_scanresults_le *)data;
	return le32_to_cpu(results->count);
}
static u32 brcmf_pno_get_result_status_v123(void *data)
{
	struct brcmf_pno_scanresults_le *results =
		(struct brcmf_pno_scanresults_le *)data;
	return le32_to_cpu(results->status);
}

int brcmf_pno_setup_for_version(struct brcmf_pub *drvr, u8 vers)
{
	/* The first supported version by this driver was version 2.
	 * The v2 functions handle version one structures if handed to them,
	 * but the config was always set to interface version 2.  */
	switch (vers) {
	case BRCMF_PNO_VERSION_2: {
		drvr->pno_handler.version = BRCMF_PNO_VERSION_2;
		drvr->pno_handler.pno_config = brcmf_pno_config_v2;
		drvr->pno_handler.get_result_count = brcmf_pno_get_result_count_v123;
		drvr->pno_handler.get_result_status = brcmf_pno_get_result_status_v123;
		drvr->pno_handler.get_bucket_map = brcmf_pno_get_bucket_map;
		drvr->pno_handler.get_min_data_len = brcmf_pno_min_data_len;
		drvr->pno_handler.get_result_info = brcmf_pno_get_result_info;
		drvr->pno_handler.validate_pfn_results =
			brcmf_pno_validate_pfn_results;
		break;
	}
	case BRCMF_PNO_VERSION_3: {
		drvr->pno_handler.version = BRCMF_PNO_VERSION_3;
		drvr->pno_handler.pno_config = brcmf_pno_config_v3;
		drvr->pno_handler.get_result_count = brcmf_pno_get_result_count_v123;
		drvr->pno_handler.get_result_status = brcmf_pno_get_result_status_v123;
		drvr->pno_handler.get_bucket_map = brcmf_pno_get_bucket_map_v3;
		drvr->pno_handler.get_min_data_len = brcmf_pno_min_data_len_v3;
		drvr->pno_handler.get_result_info = brcmf_pno_get_result_info_v3;
		drvr->pno_handler.validate_pfn_results =
			brcmf_pno_validate_pfn_results_v3;
		break;
	}
	default:
		return -EINVAL;
	}
	return 0;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>
#include "bus.h"
#include "proto.h"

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
	u32 scan_freq = 0;
	int ret;

	mutex_init(&pi.req_lock);
	ret = brcmf_pno_prep_fwconfig(&pi, &pno_cfg, &buckets, &scan_freq);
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

static struct kunit_case brcmf_pno_test_cases[] = {
	KUNIT_CASE(brcmf_pno_test_validate_truncated_underflow),
	KUNIT_CASE(brcmf_pno_test_add_ssid_zeroes_padding),
	KUNIT_CASE(brcmf_pno_test_prep_fwconfig_zero_channels),
	KUNIT_CASE(brcmf_pno_test_defensive_guards),
	{}
};

static struct kunit_suite brcmf_pno_test_suite = {
	.name = "brcmfmac-pno",
	.test_cases = brcmf_pno_test_cases,
};

kunit_test_suite(brcmf_pno_test_suite);
#endif
