// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2023 Daniel Berlin
 */
#include <linux/gcd.h>
#include <linux/overflow.h>
#include <net/cfg80211.h>

#include "core.h"
#include "debug.h"
#include "fwil_types.h"
#include "cfg80211.h"
#include "scan_param.h"

static void brcmf_scan_param_set_defaults(u8 (*bssid)[ETH_ALEN], s8 *bss_type, __le32 *channel_num,
					  __le32 *nprobes, __le32 *active_time,
					  __le32 *passive_time,
					  __le32 *home_time)
{
	eth_broadcast_addr(*bssid);
	*bss_type = DOT11_BSSTYPE_ANY;
	*channel_num = 0;
	*nprobes = cpu_to_le32(-1);
	*active_time = cpu_to_le32(-1);
	*passive_time = cpu_to_le32(-1);
	*home_time = cpu_to_le32(-1);
}

static void brcmf_scan_param_copy_chanspecs(
	struct brcmf_cfg80211_info *cfg, __le16 (*dest_channels)[],
	struct ieee80211_channel **in_channels, u32 n_channels)
{
	int i;
	for (i = 0; i < n_channels; i++) {
		u32 chanspec =
			channel_to_chanspec(&cfg->d11inf, in_channels[i]);
		brcmf_dbg(SCAN, "Chan : %d, Channel spec: %x\n",
			  in_channels[i]->hw_value, chanspec);
		(*dest_channels)[i] = cpu_to_le16(chanspec);
	}
}

static void brcmf_scan_param_copy_ssids(char *dest_ssids,
					struct cfg80211_ssid *in_ssids,
					u32 n_ssids)
{
	u32 i;

	for (i = 0; i < n_ssids; i++) {
		struct brcmf_ssid_le ssid_le;
		u8 ssid_len = min_t(u8, in_ssids[i].ssid_len,
				    IEEE80211_MAX_SSID_LEN);

		memset(&ssid_le, 0, sizeof(ssid_le));
		ssid_le.SSID_len = cpu_to_le32(ssid_len);
		memcpy(ssid_le.SSID, in_ssids[i].ssid, ssid_len);
		if (!ssid_len)
			brcmf_dbg(SCAN, "%u: Broadcast scan\n", i);
		else
			brcmf_dbg(SCAN, "%u: scan for %.32s size=%u\n", i,
				  ssid_le.SSID, ssid_len);
		memcpy(dest_ssids, &ssid_le, sizeof(ssid_le));
		dest_ssids += sizeof(ssid_le);
	}
}

/*
 * Validate scan request dimensions and compute the wire structure size.
 * The scan parameter structures carry a 4-byte-aligned channel list followed
 * by an optional array of SSIDs; v2-v4 encode the total length in a __le16.
 */
static int
brcmf_scan_param_calc_size(const struct cfg80211_scan_request *request,
			   size_t header_size, bool u16_length, u32 *out_size)
{
	size_t max_size = u16_length ? U16_MAX : U32_MAX;
	size_t chan_bytes, ssid_bytes, total;
	u32 c;
	int i;

	if (!request) {
		if (check_add_overflow(header_size, sizeof(u16), &total) ||
		    total > max_size)
			return -EOVERFLOW;
		*out_size = total;
		return 0;
	}

	if (request->n_ssids < 0 ||
	    request->n_channels > BRCMF_SCAN_PARAMS_COUNT_MASK ||
	    request->n_ssids > U16_MAX)
		return -EINVAL;

	if (request->n_ssids && !request->ssids)
		return -EINVAL;

	for (c = 0; c < request->n_channels; c++) {
		if (!request->channels[c])
			return -EINVAL;
	}

	for (i = 0; i < request->n_ssids; i++) {
		if (request->ssids[i].ssid_len > IEEE80211_MAX_SSID_LEN)
			return -EINVAL;
	}

	chan_bytes = roundup((size_t)request->n_channels * sizeof(u16),
			     sizeof(u32));
	if (check_mul_overflow((size_t)request->n_ssids,
			       sizeof(struct brcmf_ssid_le), &ssid_bytes) ||
	    check_add_overflow(header_size, chan_bytes, &total) ||
	    check_add_overflow(total, ssid_bytes, &total) ||
	    total > max_size)
		return -EOVERFLOW;

	*out_size = total;
	return 0;
}

static u32 brcmf_nl80211_scan_flags_to_scan_flags(u32 nl80211_flags)
{
	u32 scan_flags = 0;
	if (nl80211_flags & NL80211_SCAN_FLAG_LOW_SPAN) {
		scan_flags |= BRCMF_SCANFLAGS_LOW_SPAN;
		brcmf_dbg(SCAN, "requested low span scan\n");
	}
	if (nl80211_flags & NL80211_SCAN_FLAG_HIGH_ACCURACY) {
		scan_flags |= BRCMF_SCANFLAGS_HIGH_ACCURACY;
		brcmf_dbg(SCAN, "requested high accuracy scan\n");
	}
	if (nl80211_flags & NL80211_SCAN_FLAG_LOW_POWER) {
		scan_flags |= BRCMF_SCANFLAGS_LOW_POWER;
		brcmf_dbg(SCAN, "requested low power scan\n");
	}
	if (nl80211_flags & NL80211_SCAN_FLAG_LOW_PRIORITY) {
		scan_flags |= BRCMF_SCANFLAGS_LOW_PRIO;
		brcmf_dbg(SCAN, "requested low priority scan\n");
	}
	return scan_flags;
}

static void *
brcmf_scan_param_get_prepped_struct_v1(struct brcmf_cfg80211_info *cfg,
				       u32 *struct_size,
				       struct cfg80211_scan_request *request)
{
	u32 n_ssids;
	u32 n_channels;
	u32 params_size;
	u32 length;
	struct brcmf_scan_params_le *params_le = NULL;
	u8 scan_type = BRCMF_SCANTYPE_ACTIVE;

	if (!struct_size)
		return NULL;

	length = offsetof(struct brcmf_scan_params_le, channel_list);
	if (brcmf_scan_param_calc_size(request, length, false, &params_size))
		return NULL;
	params_le = kzalloc(params_size, GFP_KERNEL);
	if (!params_le) {
		bphy_err(cfg, "Could not allocate scan params\n");
		return NULL;
	}
	brcmf_scan_param_set_defaults(&params_le->bssid,
		&params_le->bss_type, &params_le->channel_num,
		&params_le->nprobes, &params_le->active_time,
		&params_le->passive_time, &params_le->home_time);

	/* Scan abort */
	if (!request) {
		length += sizeof(u16);
		params_le->channel_num = cpu_to_le32(1);
		params_le->channel_list[0] = cpu_to_le16(-1);
		goto done;
	}

	n_ssids = request->n_ssids;
	n_channels = request->n_channels;

	/* Copy channel array if applicable */
	brcmf_dbg(SCAN, "### List of channelspecs to scan ### %d\n",
		  n_channels);
	if (n_channels > 0) {
		length += roundup(sizeof(u16) * n_channels, sizeof(u32));
		brcmf_scan_param_copy_chanspecs(cfg, &params_le->channel_list,
						request->channels, n_channels);
	} else {
		brcmf_dbg(SCAN, "Scanning all channels\n");
	}

	/* Copy ssid array if applicable */
	brcmf_dbg(SCAN, "### List of SSIDs to scan ### %d\n", n_ssids);
	if (n_ssids > 0) {
		u32 offset;
		char *ptr;

		offset =
			offsetof(struct brcmf_scan_params_le, channel_list) +
			n_channels * sizeof(u16);
		offset = roundup(offset, sizeof(u32));
		length += sizeof(struct brcmf_ssid_le) * n_ssids;
		ptr = (char *)params_le + offset;
		brcmf_scan_param_copy_ssids(ptr, request->ssids, n_ssids);
	} else {
		brcmf_dbg(SCAN, "Performing passive scan\n");
		scan_type = BRCMF_SCANTYPE_PASSIVE;
	}
	scan_type |= brcmf_nl80211_scan_flags_to_scan_flags(request->flags);
	params_le->scan_type =scan_type;
	/* Adding mask to channel numbers */
	params_le->channel_num =
		cpu_to_le32((n_ssids << BRCMF_SCAN_PARAMS_NSSID_SHIFT) |
			    (n_channels & BRCMF_SCAN_PARAMS_COUNT_MASK));
done:
	*struct_size = length;
	return params_le;
}

static void *
brcmf_scan_param_get_prepped_struct_v2(struct brcmf_cfg80211_info *cfg,
				       u32 *struct_size,
				       struct cfg80211_scan_request *request)
{
	u32 n_ssids;
	u32 n_channels;
	u32 params_size;
	u32 length;
	struct brcmf_scan_params_v2_le *params_le = NULL;
	u32 scan_type = BRCMF_SCANTYPE_ACTIVE;

	if (!struct_size)
		return NULL;

	length = offsetof(struct brcmf_scan_params_v2_le, channel_list);
	if (brcmf_scan_param_calc_size(request, length, true, &params_size))
		return NULL;
	params_le = kzalloc(params_size, GFP_KERNEL);
	if (!params_le) {
		bphy_err(cfg, "Could not allocate scan params\n");
		return NULL;
	}
	params_le->version = cpu_to_le16(BRCMF_SCAN_PARAMS_VERSION_V2);
	brcmf_scan_param_set_defaults(&params_le->bssid,
		&params_le->bss_type, &params_le->channel_num,
		&params_le->nprobes, &params_le->active_time,
		&params_le->passive_time, &params_le->home_time);

	/* Scan abort */
	if (!request) {
		length += sizeof(u16);
		params_le->channel_num = cpu_to_le32(1);
		params_le->channel_list[0] = cpu_to_le16(-1);
		params_le->length = cpu_to_le16(length);
		goto done;
	}

	n_ssids = request->n_ssids;
	n_channels = request->n_channels;

	/* Copy channel array if applicable */
	brcmf_dbg(SCAN, "### List of channelspecs to scan ### %d\n",
		  n_channels);
	if (n_channels > 0) {
		length += roundup(sizeof(u16) * n_channels, sizeof(u32));
		brcmf_scan_param_copy_chanspecs(cfg, &params_le->channel_list,
						request->channels, n_channels);
	} else {
		brcmf_dbg(SCAN, "Scanning all channels\n");
	}

	/* Copy ssid array if applicable */
	brcmf_dbg(SCAN, "### List of SSIDs to scan ### %d\n", n_ssids);
	if (n_ssids > 0) {
		u32 offset;
		char *ptr;

		offset =
			offsetof(struct brcmf_scan_params_v2_le, channel_list) +
			n_channels * sizeof(u16);
		offset = roundup(offset, sizeof(u32));
		length += sizeof(struct brcmf_ssid_le) * n_ssids;
		ptr = (char *)params_le + offset;
		brcmf_scan_param_copy_ssids(ptr, request->ssids, n_ssids);

	} else {
		brcmf_dbg(SCAN, "Performing passive scan\n");
		scan_type = BRCMF_SCANTYPE_PASSIVE;
	}
	scan_type |= brcmf_nl80211_scan_flags_to_scan_flags(request->flags);
	params_le->scan_type = cpu_to_le32(scan_type);
	params_le->length = cpu_to_le16(length);
	/* Adding mask to channel numbers */
	params_le->channel_num =
		cpu_to_le32((n_ssids << BRCMF_SCAN_PARAMS_NSSID_SHIFT) |
			    (n_channels & BRCMF_SCAN_PARAMS_COUNT_MASK));
done:
	*struct_size = length;
	return params_le;
}

static void *
brcmf_scan_param_get_prepped_struct_v3(struct brcmf_cfg80211_info *cfg,
				       u32 *struct_size,
				       struct cfg80211_scan_request *request)
{
	u32 n_ssids;
	u32 n_channels;
	u32 params_size;
	u32 length;
	struct brcmf_scan_params_v3_le *params_le = NULL;
	u32 scan_type = BRCMF_SCANTYPE_ACTIVE;

	if (!struct_size)
		return NULL;

	length = offsetof(struct brcmf_scan_params_v3_le, channel_list);
	if (brcmf_scan_param_calc_size(request, length, true, &params_size))
		return NULL;
	params_le = kzalloc(params_size, GFP_KERNEL);
	if (!params_le) {
		bphy_err(cfg, "Could not allocate scan params\n");
		return NULL;
	}

	params_le->version = cpu_to_le16(BRCMF_SCAN_PARAMS_VERSION_V3);
	params_le->ssid_type = 0;
	brcmf_scan_param_set_defaults(&params_le->bssid,
		&params_le->bss_type, &params_le->channel_num,
		&params_le->nprobes, &params_le->active_time,
		&params_le->passive_time, &params_le->home_time);

	/* Scan abort */
	if (!request) {
		length += sizeof(u16);
		params_le->channel_num = cpu_to_le32(1);
		params_le->channel_list[0] = cpu_to_le16(-1);
		params_le->length = cpu_to_le16(length);
		goto done;
	}

	n_ssids = request->n_ssids;
	n_channels = request->n_channels;

	/* Copy channel array if applicable */
	brcmf_dbg(SCAN, "### List of channelspecs to scan ### %d\n",
		  n_channels);
	if (n_channels > 0) {
		length += roundup(sizeof(u16) * n_channels, sizeof(u32));
		brcmf_scan_param_copy_chanspecs(cfg, &params_le->channel_list,
						request->channels, n_channels);

	} else {
		brcmf_dbg(SCAN, "Scanning all channels\n");
	}

	/* Copy ssid array if applicable */
	brcmf_dbg(SCAN, "### List of SSIDs to scan ### %d\n", n_ssids);
	if (n_ssids > 0) {
		u32 offset;
		char *ptr;

		offset =
			offsetof(struct brcmf_scan_params_v3_le, channel_list) +
			n_channels * sizeof(u16);
		offset = roundup(offset, sizeof(u32));
		length += sizeof(struct brcmf_ssid_le) * n_ssids;
		ptr = (char *)params_le + offset;
		brcmf_scan_param_copy_ssids(ptr, request->ssids, n_ssids);

	} else {
		brcmf_dbg(SCAN, "Performing passive scan\n");
		scan_type = BRCMF_SCANTYPE_PASSIVE;
	}
	scan_type |= brcmf_nl80211_scan_flags_to_scan_flags(request->flags);
	params_le->scan_type = cpu_to_le32(scan_type);
	params_le->length = cpu_to_le16(length);
	params_le->channel_num =
		cpu_to_le32((n_ssids << BRCMF_SCAN_PARAMS_NSSID_SHIFT) |
			    (n_channels & BRCMF_SCAN_PARAMS_COUNT_MASK));

	/* Include RNR results if requested */
	if (request->flags & NL80211_SCAN_FLAG_COLOCATED_6GHZ) {
		params_le->ssid_type |= BRCMF_SCANSSID_INC_RNR;
	}
	/* Adding mask to channel numbers */
done:
	*struct_size = length;
	return params_le;
}

static void *
brcmf_scan_param_get_prepped_struct_v4(struct brcmf_cfg80211_info *cfg,
				       u32 *struct_size,
				       struct cfg80211_scan_request *request)
{
	u32 n_ssids;
	u32 n_channels;
	u32 params_size;
	u32 length;
	struct brcmf_scan_params_v4_le *params_le = NULL;
	u32 scan_type = BRCMF_SCANTYPE_ACTIVE;

	if (!struct_size)
		return NULL;

	length = offsetof(struct brcmf_scan_params_v4_le, channel_list);
	if (brcmf_scan_param_calc_size(request, length, true, &params_size))
		return NULL;
	params_le = kzalloc(params_size, GFP_KERNEL);
	if (!params_le) {
		bphy_err(cfg, "Could not allocate scan params\n");
		return NULL;
	}
	params_le->version = cpu_to_le16(BRCMF_SCAN_PARAMS_VERSION_V4);
	params_le->ssid_type = 0;
	brcmf_scan_param_set_defaults(&params_le->bssid,
		&params_le->bss_type, &params_le->channel_num,
		&params_le->nprobes, &params_le->active_time,
		&params_le->passive_time, &params_le->home_time);

	/* Scan abort */
	if (!request) {
		length += sizeof(u16);
		params_le->channel_num = cpu_to_le32(1);
		params_le->channel_list[0] = cpu_to_le16(-1);
		params_le->length = cpu_to_le16(length);
		goto done;
	}

	n_ssids = request->n_ssids;
	n_channels = request->n_channels;

	/* Copy channel array if applicable */
	brcmf_dbg(SCAN, "### List of channelspecs to scan ### %d\n",
		  n_channels);
	if (n_channels > 0) {
		length += roundup(sizeof(u16) * n_channels, sizeof(u32));
		brcmf_scan_param_copy_chanspecs(cfg, &params_le->channel_list,
						request->channels, n_channels);
	} else {
		brcmf_dbg(SCAN, "Scanning all channels\n");
	}

	/* Copy ssid array if applicable */
	brcmf_dbg(SCAN, "### List of SSIDs to scan ### %d\n", n_ssids);
	if (n_ssids > 0) {
		u32 offset;
		char *ptr;

		offset =
			offsetof(struct brcmf_scan_params_v4_le, channel_list) +
			n_channels * sizeof(u16);
		offset = roundup(offset, sizeof(u32));
		length += sizeof(struct brcmf_ssid_le) * n_ssids;
		ptr = (char *)params_le + offset;
		brcmf_scan_param_copy_ssids(ptr, request->ssids, n_ssids);
	} else {
		brcmf_dbg(SCAN, "Performing passive scan\n");
		scan_type = BRCMF_SCANTYPE_PASSIVE;
	}
	scan_type |= brcmf_nl80211_scan_flags_to_scan_flags(request->flags);
	params_le->scan_type = cpu_to_le32(scan_type);
	params_le->length = cpu_to_le16(length);
	/* Adding mask to channel numbers */
	params_le->channel_num =
		cpu_to_le32((n_ssids << BRCMF_SCAN_PARAMS_NSSID_SHIFT) |
			    (n_channels & BRCMF_SCAN_PARAMS_COUNT_MASK));
	/* Include RNR results if requested */
	if (request->flags & NL80211_SCAN_FLAG_COLOCATED_6GHZ) {
		params_le->ssid_type |= BRCMF_SCANSSID_INC_RNR;
	}
done:
	*struct_size = length;
	return params_le;
}

int brcmf_scan_param_setup_for_version(struct brcmf_pub *drvr, u8 version)
{
	switch (version) {
	case 1:
		drvr->scan_param_handler.get_struct_for_request =
			brcmf_scan_param_get_prepped_struct_v1;
		break;
	case 2:
		drvr->scan_param_handler.get_struct_for_request =
			brcmf_scan_param_get_prepped_struct_v2;
		break;
	case 3:
		drvr->scan_param_handler.get_struct_for_request =
			brcmf_scan_param_get_prepped_struct_v3;
		break;
	case 4:
		drvr->scan_param_handler.get_struct_for_request =
			brcmf_scan_param_get_prepped_struct_v4;
		break;
	default:
		return -EINVAL;
	}
	drvr->scan_param_handler.version = version;
	return 0;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && !defined(MODULE)
#include <kunit/test.h>

static void brcmf_scan_param_v1_abort_size_test(struct kunit *test)
{
	struct brcmf_cfg80211_info *cfg;
	struct brcmf_scan_params_le *v1;
	struct brcmf_scan_params_v2_le *v2;
	u32 size = 0;

	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cfg);

	v1 = brcmf_scan_param_get_prepped_struct_v1(cfg, &size, NULL);
	KUNIT_ASSERT_NOT_NULL(test, v1);
	KUNIT_EXPECT_EQ(test, size,
			(u32)(offsetof(struct brcmf_scan_params_le, channel_list) +
			      sizeof(u16)));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v1->channel_num), 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v1->channel_list[0]), (u16)-1);
	kfree(v1);

	v2 = brcmf_scan_param_get_prepped_struct_v2(cfg, &size, NULL);
	KUNIT_ASSERT_NOT_NULL(test, v2);
	KUNIT_EXPECT_EQ(test, size,
			(u32)(offsetof(struct brcmf_scan_params_v2_le, channel_list) +
			      sizeof(u16)));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v2->length), (u16)size);
	kfree(v2);
}

static void brcmf_scan_param_setup_invalid_version_test(struct kunit *test)
{
	struct brcmf_pub *drvr;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);

	KUNIT_ASSERT_EQ(test, brcmf_scan_param_setup_for_version(drvr, 3), 0);
	KUNIT_EXPECT_EQ(test, drvr->scan_param_handler.version, (u8)3);
	KUNIT_EXPECT_PTR_EQ(test, drvr->scan_param_handler.get_struct_for_request,
			    &brcmf_scan_param_get_prepped_struct_v3);

	KUNIT_EXPECT_EQ(test, brcmf_scan_param_setup_for_version(drvr, 99),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, drvr->scan_param_handler.version, (u8)3);
	KUNIT_EXPECT_PTR_EQ(test, drvr->scan_param_handler.get_struct_for_request,
			    &brcmf_scan_param_get_prepped_struct_v3);

	KUNIT_EXPECT_EQ(test, brcmf_scan_param_setup_for_version(drvr, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, drvr->scan_param_handler.version, (u8)3);
}

static void brcmf_scan_param_u16_length_overflow_test(struct kunit *test)
{
	struct brcmf_cfg80211_info *cfg;
	struct cfg80211_scan_request *req;
	struct cfg80211_ssid *ssids;
	u32 size = 0;
	void *p;

	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	req = kunit_kzalloc(test, struct_size(req, channels, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	/* 2000 * sizeof(struct brcmf_ssid_le) = 72000 > U16_MAX */
	ssids = kunit_kcalloc(test, 2000, sizeof(*ssids), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ssids);

	req->n_channels = 0;
	req->n_ssids = 2000;
	req->ssids = ssids;

	p = brcmf_scan_param_get_prepped_struct_v2(cfg, &size, req);
	KUNIT_EXPECT_NULL(test, p);
	kfree(p);

	p = brcmf_scan_param_get_prepped_struct_v3(cfg, &size, req);
	KUNIT_EXPECT_NULL(test, p);
	kfree(p);

	p = brcmf_scan_param_get_prepped_struct_v4(cfg, &size, req);
	KUNIT_EXPECT_NULL(test, p);
	kfree(p);
}

static void brcmf_scan_param_invalid_inputs_test(struct kunit *test)
{
	struct brcmf_cfg80211_info *cfg;
	struct cfg80211_scan_request *req;
	struct cfg80211_ssid ssid = {};
	struct brcmf_scan_params_v3_le *v3;
	struct brcmf_ssid_le *out_ssid;
	u32 size = 0;

	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	req = kunit_kzalloc(test, struct_size(req, channels, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);

	/* NULL struct_size must be rejected without dereferencing it. */
	KUNIT_EXPECT_NULL(test,
			  brcmf_scan_param_get_prepped_struct_v1(cfg, NULL, NULL));

	/* Overlong SSID (> IEEE80211_MAX_SSID_LEN) must be rejected. */
	ssid.ssid_len = IEEE80211_MAX_SSID_LEN + 1;
	req->n_ssids = 1;
	req->ssids = &ssid;
	KUNIT_EXPECT_NULL(test,
			  brcmf_scan_param_get_prepped_struct_v1(cfg, &size, req));
	KUNIT_EXPECT_NULL(test,
			  brcmf_scan_param_get_prepped_struct_v3(cfg, &size, req));

	/* Negative n_ssids and counts exceeding 16-bit wire fields must fail. */
	req->n_ssids = -1;
	KUNIT_EXPECT_NULL(test,
			  brcmf_scan_param_get_prepped_struct_v1(cfg, &size, req));

	req->n_ssids = 0;
	req->n_channels = BRCMF_SCAN_PARAMS_COUNT_MASK + 1;
	KUNIT_EXPECT_NULL(test,
			  brcmf_scan_param_get_prepped_struct_v1(cfg, &size, req));

	/* Non-zero count with NULL channel entry or NULL ssids must fail. */
	req->n_channels = 1;
	req->channels[0] = NULL;
	KUNIT_EXPECT_NULL(test,
			  brcmf_scan_param_get_prepped_struct_v2(cfg, &size, req));

	req->n_channels = 0;
	req->n_ssids = 1;
	req->ssids = NULL;
	KUNIT_EXPECT_NULL(test,
			  brcmf_scan_param_get_prepped_struct_v4(cfg, &size, req));

	/* Valid single-SSID v3 request builds exact size and SSID entry. */
	memcpy(ssid.ssid, "aurora", 6);
	ssid.ssid_len = 6;
	req->ssids = &ssid;
	v3 = brcmf_scan_param_get_prepped_struct_v3(cfg, &size, req);
	KUNIT_ASSERT_NOT_NULL(test, v3);
	KUNIT_EXPECT_EQ(test, size,
			(u32)(offsetof(struct brcmf_scan_params_v3_le, channel_list) +
			      sizeof(struct brcmf_ssid_le)));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v3->length), (u16)size);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v3->channel_num),
			1U << BRCMF_SCAN_PARAMS_NSSID_SHIFT);
	out_ssid = (struct brcmf_ssid_le *)((char *)v3 +
		   offsetof(struct brcmf_scan_params_v3_le, channel_list));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(out_ssid->SSID_len), 6U);
	KUNIT_EXPECT_EQ(test, memcmp(out_ssid->SSID, "aurora", 6), 0);
	kfree(v3);
}

static struct kunit_case brcmf_scan_param_test_cases[] = {
	KUNIT_CASE(brcmf_scan_param_v1_abort_size_test),
	KUNIT_CASE(brcmf_scan_param_setup_invalid_version_test),
	KUNIT_CASE(brcmf_scan_param_u16_length_overflow_test),
	KUNIT_CASE(brcmf_scan_param_invalid_inputs_test),
	{}
};

static struct kunit_suite brcmf_scan_param_test_suite = {
	.name = "brcmfmac-scan-param",
	.test_cases = brcmf_scan_param_test_cases,
};

kunit_test_suite(brcmf_scan_param_test_suite);
#endif
