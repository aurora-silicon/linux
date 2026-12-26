// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2023 Daniel Berlin
 */
#include <linux/gcd.h>
#include <linux/limits.h>
#include <linux/overflow.h>
#include <net/cfg80211.h>

#include "core.h"
#include "debug.h"
#include "fwil_types.h"
#include "cfg80211.h"
#include "join_param.h"

/* These defaults are the same as found in the DHD drivers, and represent
 * reasonable defaults for various scan dwell and probe times.   */
#define BRCMF_SCAN_JOIN_ACTIVE_DWELL_TIME_MS 320
#define BRCMF_SCAN_JOIN_PASSIVE_DWELL_TIME_MS 400
#define BRCMF_SCAN_JOIN_PROBE_INTERVAL_MS 20

/* Most of the actual structure fields we fill in are the same for various versions
 * However, due to various incompatible changes and variants, the fields are not always
 * in the same place.
 * This makes for code duplication, so we try to commonize setting fields where it makes sense.
 */

static void brcmf_joinscan_set_ssid(struct brcmf_ssid_le *ssid_le,
				    const u8 *ssid, size_t ssid_len)
{
	if (!ssid)
		ssid_len = 0;
	ssid_len = min_t(size_t, ssid_len, IEEE80211_MAX_SSID_LEN);
	ssid_le->SSID_len = cpu_to_le32(ssid_len);
	if (ssid_len)
		memcpy(ssid_le->SSID, ssid, ssid_len);
}

static void brcmf_joinscan_set_bssid(u8 out_bssid[6], const u8 *in_bssid)
{
	if (in_bssid) {
		memcpy(out_bssid, in_bssid, ETH_ALEN);
	} else {
		eth_broadcast_addr(out_bssid);
	}
}

/* Create a single channel chanspec list from a wireless stack channel */
static void brcmf_joinscan_set_single_chanspec_from_channel(
	struct brcmf_cfg80211_info *cfg, struct ieee80211_channel *chan,
	__le32 *chanspec_count, __le16 (*chanspec_list)[])
{
	u16 chanspec = channel_to_chanspec(&cfg->d11inf, chan);
	*chanspec_count = cpu_to_le32(1);
	(*chanspec_list)[0] = cpu_to_le16(chanspec);
}

/* Create a single channel chanspec list from a wireless stack chandef */
static void brcmf_joinscan_set_single_chanspec_from_chandef(
	struct brcmf_cfg80211_info *cfg, struct cfg80211_chan_def *chandef,
	__le32 *chanspec_count, __le16 (*chanspec_list)[])
{
	u16 chanspec = chandef_to_chanspec(&cfg->d11inf, chandef);
	*chanspec_count = cpu_to_le32(1);
	(*chanspec_list)[0] = cpu_to_le16(chanspec);
}

static void *brcmf_get_struct_for_ibss_v0(struct brcmf_cfg80211_info *cfg,
					  u32 *struct_size,
					  struct cfg80211_ibss_params *params)
{
	struct brcmf_join_params *join_params;
	bool has_chan = cfg->channel && params->chandef.chan;
	size_t join_params_size = struct_size(join_params,
					      params_le.chanspec_list,
					      has_chan);

	*struct_size = 0;
	join_params = kzalloc(join_params_size, GFP_KERNEL);
	if (!join_params) {
		bphy_err(cfg, "Unable to allocate memory for join params\n");
		return NULL;
	}
	*struct_size = join_params_size;
	brcmf_joinscan_set_ssid(&join_params->ssid_le, params->ssid,
				params->ssid_len);
	brcmf_joinscan_set_bssid(join_params->params_le.bssid, params->bssid);
	/* Channel */
	if (has_chan) {
		brcmf_joinscan_set_single_chanspec_from_chandef(
			cfg, &params->chandef,
			&join_params->params_le.chanspec_num,
			&join_params->params_le.chanspec_list);
	}
	return join_params;
}

static void *
brcmf_get_prepped_struct_for_ibss_v1(struct brcmf_cfg80211_info *cfg,
				     u32 *struct_size,
				     struct cfg80211_ibss_params *params)
{
	struct brcmf_join_params_v1 *join_params;
	bool has_chan = cfg->channel && params->chandef.chan;
	size_t join_params_size = struct_size(join_params,
					      params_le.chanspec_list,
					      has_chan);

	*struct_size = 0;
	join_params = kzalloc(join_params_size, GFP_KERNEL);
	if (!join_params) {
		bphy_err(cfg, "Unable to allocate memory for join params\n");
		return NULL;
	}
	*struct_size = join_params_size;
	join_params->params_le.version = cpu_to_le16(1);
	brcmf_joinscan_set_ssid(&join_params->ssid_le, params->ssid,
				params->ssid_len);
	brcmf_joinscan_set_bssid(join_params->params_le.bssid, params->bssid);
	/* Channel */
	if (has_chan) {
		brcmf_joinscan_set_single_chanspec_from_chandef(
			cfg, &params->chandef,
			&join_params->params_le.chanspec_num,
			&join_params->params_le.chanspec_list);
	}
	return join_params;
}

static void
brcmf_joinscan_set_common_v0v1_params(struct brcmf_cfg80211_info *cfg,
				      struct brcmf_join_scan_params_le *scan_le,
				      bool has_chan)
{
	/* Set up join scan parameters */
	scan_le->scan_type = 0;
	scan_le->home_time = cpu_to_le32(-1);

	/* Let firmware budget the scan around AWDL availability windows. */
	if (has_chan && !brcmf_has_awdl_interface(cfg->pub)) {
		/* Increase dwell time to receive probe response or detect
		 * beacon from target AP at a noisy air only during connect
		 * command.
		 */
		scan_le->active_time =
			cpu_to_le32(BRCMF_SCAN_JOIN_ACTIVE_DWELL_TIME_MS);
		scan_le->passive_time =
			cpu_to_le32(BRCMF_SCAN_JOIN_PASSIVE_DWELL_TIME_MS);
		/* To sync with presence period of VSDB GO send probe request
		 * more frequently. Probe request will be stopped when it gets
		 * probe response from target AP/GO.
		 */
		scan_le->nprobes =
			cpu_to_le32(BRCMF_SCAN_JOIN_ACTIVE_DWELL_TIME_MS /
				    BRCMF_SCAN_JOIN_PROBE_INTERVAL_MS);
	} else {
		scan_le->active_time = cpu_to_le32(-1);
		scan_le->passive_time = cpu_to_le32(-1);
		scan_le->nprobes = cpu_to_le32(-1);
	}
}

static void *
brcmf_get_struct_for_connect_v0(struct brcmf_cfg80211_info *cfg,
				u32 *struct_size,
				struct cfg80211_connect_params *params)
{
	struct brcmf_ext_join_params_le *ext_v0;
	struct ieee80211_channel *chan = params->channel_hint ?
						 params->channel_hint :
						 params->channel;
	bool has_chan = cfg->channel && chan;
	size_t join_params_size =
		struct_size(ext_v0, assoc_le.chanspec_list, has_chan);

	*struct_size = 0;
	ext_v0 = kzalloc(join_params_size, GFP_KERNEL);
	if (!ext_v0) {
		bphy_err(cfg,
			 "Could not allocate memory for extended join parameters\n");
		return NULL;
	}
	*struct_size = join_params_size;
	brcmf_joinscan_set_ssid(&ext_v0->ssid_le, params->ssid,
				params->ssid_len);
	brcmf_joinscan_set_common_v0v1_params(cfg, &ext_v0->scan_le, has_chan);
	brcmf_joinscan_set_bssid(ext_v0->assoc_le.bssid, params->bssid);
	if (has_chan) {
		brcmf_joinscan_set_single_chanspec_from_channel(
			cfg, chan, &ext_v0->assoc_le.chanspec_num,
			&ext_v0->assoc_le.chanspec_list);
	}
	return ext_v0;
}

static void *
brcmf_get_struct_for_connect_v1(struct brcmf_cfg80211_info *cfg,
				u32 *struct_size,
				struct cfg80211_connect_params *params)
{
	struct brcmf_ext_join_params_v1_le *ext_v1;
	struct ieee80211_channel *chan = params->channel_hint ?
						 params->channel_hint :
						 params->channel;
	bool has_chan = cfg->channel && chan;
	size_t join_params_size =
		struct_size(ext_v1, assoc_le.chanspec_list, has_chan);

	*struct_size = 0;
	ext_v1 = kzalloc(join_params_size, GFP_KERNEL);
	if (!ext_v1) {
		bphy_err(cfg,
			 "Could not allocate memory for extended join parameters\n");
		return NULL;
	}
	*struct_size = join_params_size;
	ext_v1->version = cpu_to_le16(1);
	ext_v1->assoc_le.version = cpu_to_le16(1);
	brcmf_joinscan_set_ssid(&ext_v1->ssid_le, params->ssid,
				params->ssid_len);
	brcmf_joinscan_set_common_v0v1_params(cfg, &ext_v1->scan_le, has_chan);
	brcmf_joinscan_set_bssid(ext_v1->assoc_le.bssid, params->bssid);
	if (has_chan) {
		brcmf_joinscan_set_single_chanspec_from_channel(
			cfg, chan, &ext_v1->assoc_le.chanspec_num,
			&ext_v1->assoc_le.chanspec_list);
	}
	return ext_v1;
}

static void *brcmf_get_join_from_ext_join_v0(void *ext_join, u32 *struct_size)
{
	struct brcmf_ext_join_params_le *ext_join_v0 = ext_join;
	struct brcmf_join_params *join_params;
	size_t join_params_size;
	size_t assoc_size;
	u32 chanspec_num;

	*struct_size = 0;
	if (!ext_join_v0)
		return NULL;

	chanspec_num = le32_to_cpu(ext_join_v0->assoc_le.chanspec_num);
	join_params_size = struct_size(join_params, params_le.chanspec_list,
				       chanspec_num);
	assoc_size = struct_size_t(struct brcmf_assoc_params_le,
				   chanspec_list, chanspec_num);
	if (join_params_size == SIZE_MAX || assoc_size == SIZE_MAX ||
	    join_params_size > U32_MAX ||
	    assoc_size > join_params_size -
	    offsetof(struct brcmf_join_params, params_le))
		return NULL;

	join_params = kzalloc(join_params_size, GFP_KERNEL);
	if (!join_params)
		return NULL;

	*struct_size = join_params_size;
	memcpy(&join_params->ssid_le, &ext_join_v0->ssid_le,
	       sizeof(ext_join_v0->ssid_le));
	memcpy(&join_params->params_le, &ext_join_v0->assoc_le, assoc_size);

	return join_params;
}

static void *brcmf_get_join_from_ext_join_v1(void *ext_join, u32 *struct_size)
{
	struct brcmf_ext_join_params_v1_le *ext_join_v1 = ext_join;
	struct brcmf_join_params_v1 *join_params;
	size_t join_params_size;
	size_t assoc_size;
	u32 chanspec_num;

	*struct_size = 0;
	if (!ext_join_v1)
		return NULL;

	chanspec_num = le32_to_cpu(ext_join_v1->assoc_le.chanspec_num);
	join_params_size = struct_size(join_params, params_le.chanspec_list,
				       chanspec_num);
	assoc_size = struct_size_t(struct brcmf_assoc_params_v1_le,
				   chanspec_list, chanspec_num);
	if (join_params_size == SIZE_MAX || assoc_size == SIZE_MAX ||
	    join_params_size > U32_MAX ||
	    assoc_size > join_params_size -
	    offsetof(struct brcmf_join_params_v1, params_le))
		return NULL;

	join_params = kzalloc(join_params_size, GFP_KERNEL);
	if (!join_params)
		return NULL;

	*struct_size = join_params_size;
	memcpy(&join_params->ssid_le, &ext_join_v1->ssid_le,
	       sizeof(ext_join_v1->ssid_le));
	memcpy(&join_params->params_le, &ext_join_v1->assoc_le, assoc_size);

	return join_params;
}

int brcmf_join_param_setup_for_version(struct brcmf_pub *drvr, u8 version)
{
	switch (version) {
	case 0:
		drvr->join_param_handler.get_struct_for_ibss =
			brcmf_get_struct_for_ibss_v0;
		drvr->join_param_handler.get_struct_for_connect =
			brcmf_get_struct_for_connect_v0;
		drvr->join_param_handler.get_join_from_ext_join =
			brcmf_get_join_from_ext_join_v0;
		break;
	case 1:
		drvr->join_param_handler.get_struct_for_ibss =
			brcmf_get_prepped_struct_for_ibss_v1;
		drvr->join_param_handler.get_struct_for_connect =
			brcmf_get_struct_for_connect_v1;
		drvr->join_param_handler.get_join_from_ext_join =
			brcmf_get_join_from_ext_join_v1;
		break;
	default:
		return -EINVAL;
	}
	drvr->join_param_handler.version = version;
	return 0;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && !defined(MODULE)
#include <kunit/test.h>
#include <net/net_namespace.h>

struct brcmf_join_param_kunit_env {
	struct wiphy wiphy;
	struct brcmf_pub pub;
	struct brcmf_cfg80211_info cfg;
};

static void brcmf_join_param_kunit_encchspec(struct brcmu_chan *ch)
{
	ch->chspec = 0xd000 | (ch->chnum & 0xff);
}

static struct brcmf_join_param_kunit_env *
brcmf_join_param_kunit_setup(struct kunit *test)
{
	struct brcmf_join_param_kunit_env *env;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);
	wiphy_net_set(&env->wiphy, &init_net);
	env->pub.wiphy = &env->wiphy;
	env->cfg.pub = &env->pub;
	env->cfg.d11inf.encchspec = brcmf_join_param_kunit_encchspec;
	return env;
}

static void brcmf_join_param_ext_join_null_rejected_test(struct kunit *test)
{
	u32 size = 0xdeadbeef;

	KUNIT_EXPECT_NULL(test, brcmf_get_join_from_ext_join_v0(NULL, &size));
	KUNIT_EXPECT_EQ(test, size, 0U);

	size = 0xdeadbeef;
	KUNIT_EXPECT_NULL(test, brcmf_get_join_from_ext_join_v1(NULL, &size));
	KUNIT_EXPECT_EQ(test, size, 0U);
}

static void brcmf_join_param_ext_join_v1_preserves_chanspecs_test(struct kunit *test)
{
	static const u8 bssid[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	struct brcmf_ext_join_params_le *ext_v0;
	struct brcmf_ext_join_params_v1_le *ext_v1;
	struct brcmf_join_params *join_v0;
	struct brcmf_join_params_v1 *join_v1;
	u32 size;

	/* v1 with 2 chanspecs: must copy full v1 assoc_le without 4-byte truncation. */
	ext_v1 = kunit_kzalloc(test,
			       struct_size(ext_v1, assoc_le.chanspec_list, 2),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ext_v1);
	ext_v1->version = cpu_to_le16(1);
	ext_v1->ssid_le.SSID_len = cpu_to_le32(4);
	memcpy(ext_v1->ssid_le.SSID, "test", 4);
	ext_v1->assoc_le.version = cpu_to_le16(1);
	ext_v1->assoc_le.flags = cpu_to_le16(0x0003);
	memcpy(ext_v1->assoc_le.bssid, bssid, ETH_ALEN);
	ext_v1->assoc_le.bssid_cnt = cpu_to_le16(0);
	ext_v1->assoc_le.chanspec_num = cpu_to_le32(2);
	ext_v1->assoc_le.chanspec_list[0] = cpu_to_le16(0xd034);
	ext_v1->assoc_le.chanspec_list[1] = cpu_to_le16(0xd095);

	join_v1 = brcmf_get_join_from_ext_join_v1(ext_v1, &size);
	KUNIT_ASSERT_NOT_NULL(test, join_v1);
	KUNIT_EXPECT_EQ(test, size,
			(u32)struct_size(join_v1, params_le.chanspec_list, 2));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(join_v1->ssid_le.SSID_len), 4U);
	KUNIT_EXPECT_EQ(test, memcmp(join_v1->ssid_le.SSID, "test", 4), 0);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(join_v1->params_le.version), 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(join_v1->params_le.flags), 0x0003U);
	KUNIT_EXPECT_EQ(test, memcmp(join_v1->params_le.bssid, bssid, ETH_ALEN),
			0);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(join_v1->params_le.chanspec_num), 2U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(join_v1->params_le.chanspec_list[0]),
			0xd034U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(join_v1->params_le.chanspec_list[1]),
			0xd095U);
	kfree(join_v1);

	/* v1 with 1 chanspec (the live connect fallback case). */
	ext_v1->assoc_le.chanspec_num = cpu_to_le32(1);
	join_v1 = brcmf_get_join_from_ext_join_v1(ext_v1, &size);
	KUNIT_ASSERT_NOT_NULL(test, join_v1);
	KUNIT_EXPECT_EQ(test, size,
			(u32)struct_size(join_v1, params_le.chanspec_list, 1));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(join_v1->params_le.chanspec_num), 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(join_v1->params_le.chanspec_list[0]),
			0xd034U);
	kfree(join_v1);

	/* v1 with 0 chanspecs. */
	ext_v1->assoc_le.chanspec_num = cpu_to_le32(0);
	join_v1 = brcmf_get_join_from_ext_join_v1(ext_v1, &size);
	KUNIT_ASSERT_NOT_NULL(test, join_v1);
	KUNIT_EXPECT_EQ(test, size, (u32)sizeof(*join_v1));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(join_v1->params_le.chanspec_num), 0U);
	kfree(join_v1);

	/* v0 with 2 chanspecs and 0 chanspecs. */
	ext_v0 = kunit_kzalloc(test,
			       struct_size(ext_v0, assoc_le.chanspec_list, 2),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ext_v0);
	ext_v0->ssid_le.SSID_len = cpu_to_le32(3);
	memcpy(ext_v0->ssid_le.SSID, "abc", 3);
	memcpy(ext_v0->assoc_le.bssid, bssid, ETH_ALEN);
	ext_v0->assoc_le.chanspec_num = cpu_to_le32(2);
	ext_v0->assoc_le.chanspec_list[0] = cpu_to_le16(0xd024);
	ext_v0->assoc_le.chanspec_list[1] = cpu_to_le16(0xd028);

	join_v0 = brcmf_get_join_from_ext_join_v0(ext_v0, &size);
	KUNIT_ASSERT_NOT_NULL(test, join_v0);
	KUNIT_EXPECT_EQ(test, size,
			(u32)struct_size(join_v0, params_le.chanspec_list, 2));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(join_v0->ssid_le.SSID_len), 3U);
	KUNIT_EXPECT_EQ(test, memcmp(join_v0->ssid_le.SSID, "abc", 3), 0);
	KUNIT_EXPECT_EQ(test, memcmp(join_v0->params_le.bssid, bssid, ETH_ALEN),
			0);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(join_v0->params_le.chanspec_num), 2U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(join_v0->params_le.chanspec_list[0]),
			0xd024U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(join_v0->params_le.chanspec_list[1]),
			0xd028U);
	kfree(join_v0);

	ext_v0->assoc_le.chanspec_num = cpu_to_le32(0);
	join_v0 = brcmf_get_join_from_ext_join_v0(ext_v0, &size);
	KUNIT_ASSERT_NOT_NULL(test, join_v0);
	KUNIT_EXPECT_EQ(test, size, (u32)sizeof(*join_v0));
	kfree(join_v0);
}

static void brcmf_join_param_ext_join_size_overflow_test(struct kunit *test)
{
	static const u32 bad_counts[] = {
		0x7fffffe6U, /* v1 struct_size wraps u32 to 0 on 64-bit */
		0x7fffffe7U, /* v1 struct_size wraps u32 to 2 on 64-bit */
		0x7fffffe8U, /* v0 struct_size wraps u32 to 0 on 64-bit */
		0x7fffffe9U, /* v0 struct_size wraps u32 to 2 on 64-bit */
		0x80000000U,
		U32_MAX,
	};
	struct brcmf_ext_join_params_le ext_v0 = {};
	struct brcmf_ext_join_params_v1_le ext_v1 = {};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(bad_counts); i++) {
		u32 size = 0x12345678;

		ext_v0.assoc_le.chanspec_num = cpu_to_le32(bad_counts[i]);
		if (bad_counts[i] >= 0x7fffffe8U) {
			KUNIT_EXPECT_NULL(test,
					  brcmf_get_join_from_ext_join_v0(&ext_v0,
									  &size));
			KUNIT_EXPECT_EQ(test, size, 0U);
		}

		size = 0x12345678;
		ext_v1.assoc_le.chanspec_num = cpu_to_le32(bad_counts[i]);
		KUNIT_EXPECT_NULL(test,
				  brcmf_get_join_from_ext_join_v1(&ext_v1,
								  &size));
		KUNIT_EXPECT_EQ(test, size, 0U);
	}
}

static void brcmf_join_param_ibss_has_chan_consistency_test(struct kunit *test)
{
	static const u8 ssid[] = "ibss-net";
	static const u8 bssid[ETH_ALEN] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	struct brcmf_join_param_kunit_env *env = brcmf_join_param_kunit_setup(test);
	struct ieee80211_channel chan = {
		.band = NL80211_BAND_5GHZ,
		.center_freq = 5260,
	};
	struct cfg80211_ibss_params params = {};
	struct brcmf_join_params *v0;
	struct brcmf_join_params_v1 *v1;
	u32 size;

	params.ssid = ssid;
	params.ssid_len = sizeof(ssid) - 1;
	params.bssid = NULL;

	/* Stale cfg->channel with NULL chandef.chan must not NULL-deref or OOB. */
	env->cfg.channel = 52;
	params.chandef.chan = NULL;
	v0 = brcmf_get_struct_for_ibss_v0(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v0);
	KUNIT_EXPECT_EQ(test, size, (u32)sizeof(*v0));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v0->params_le.chanspec_num), 0U);
	KUNIT_EXPECT_EQ(test, memcmp(v0->params_le.bssid, bcast, ETH_ALEN), 0);
	kfree(v0);

	v1 = brcmf_get_prepped_struct_for_ibss_v1(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v1);
	KUNIT_EXPECT_EQ(test, size, (u32)sizeof(*v1));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v1->params_le.version), 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v1->params_le.chanspec_num), 0U);
	kfree(v1);

	/* Non-NULL chandef.chan with cfg->channel == 0 must not over-allocate. */
	env->cfg.channel = 0;
	params.chandef.chan = &chan;
	params.chandef.center_freq1 = 5260;
	params.chandef.width = NL80211_CHAN_WIDTH_20;
	v0 = brcmf_get_struct_for_ibss_v0(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v0);
	KUNIT_EXPECT_EQ(test, size, (u32)sizeof(*v0));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v0->params_le.chanspec_num), 0U);
	kfree(v0);

	v1 = brcmf_get_prepped_struct_for_ibss_v1(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v1);
	KUNIT_EXPECT_EQ(test, size, (u32)sizeof(*v1));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v1->params_le.chanspec_num), 0U);
	kfree(v1);

	/* Valid cfg->channel + chandef.chan allocates and populates 1 chanspec. */
	env->cfg.channel = 52;
	params.bssid = bssid;
	v0 = brcmf_get_struct_for_ibss_v0(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v0);
	KUNIT_EXPECT_EQ(test, size,
			(u32)struct_size(v0, params_le.chanspec_list, 1));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v0->params_le.chanspec_num), 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v0->params_le.chanspec_list[0]),
			(u16)(0xd000 | 52));
	KUNIT_EXPECT_EQ(test, memcmp(v0->params_le.bssid, bssid, ETH_ALEN), 0);
	kfree(v0);

	v1 = brcmf_get_prepped_struct_for_ibss_v1(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v1);
	KUNIT_EXPECT_EQ(test, size,
			(u32)struct_size(v1, params_le.chanspec_list, 1));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v1->params_le.version), 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v1->params_le.chanspec_num), 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v1->params_le.chanspec_list[0]),
			(u16)(0xd000 | 52));
	kfree(v1);
}

static void brcmf_join_param_connect_has_chan_consistency_test(struct kunit *test)
{
	static const u8 ssid[] = "corp-5g";
	static const u8 bssid[ETH_ALEN] = { 0x02, 0x01, 0x02, 0x03, 0x04, 0x05 };
	struct brcmf_join_param_kunit_env *env = brcmf_join_param_kunit_setup(test);
	struct ieee80211_channel chan = {
		.band = NL80211_BAND_5GHZ,
		.center_freq = 5180, /* channel 36 */
	};
	struct ieee80211_channel hint = {
		.band = NL80211_BAND_5GHZ,
		.center_freq = 5260, /* channel 52 */
	};
	struct cfg80211_connect_params params = {};
	struct brcmf_ext_join_params_le *v0;
	struct brcmf_ext_join_params_v1_le *v1;
	u32 size;

	/* Stale cfg->channel with NULL channel/channel_hint must not NULL-deref. */
	env->cfg.channel = 52;
	params.ssid = NULL;
	params.ssid_len = 0;
	v0 = brcmf_get_struct_for_connect_v0(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v0);
	KUNIT_EXPECT_EQ(test, size, (u32)sizeof(*v0));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v0->ssid_le.SSID_len), 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v0->assoc_le.chanspec_num), 0U);
	KUNIT_EXPECT_EQ(test, v0->scan_le.active_time, cpu_to_le32(-1));
	kfree(v0);

	v1 = brcmf_get_struct_for_connect_v1(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v1);
	KUNIT_EXPECT_EQ(test, size, (u32)sizeof(*v1));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v1->version), 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v1->assoc_le.version), 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v1->assoc_le.chanspec_num), 0U);
	KUNIT_EXPECT_EQ(test, v1->scan_le.active_time, cpu_to_le32(-1));
	kfree(v1);

	/* channel_hint takes precedence over channel when cfg->channel != 0. */
	params.ssid = ssid;
	params.ssid_len = sizeof(ssid) - 1;
	params.bssid = bssid;
	params.channel = &chan;
	params.channel_hint = &hint;
	v0 = brcmf_get_struct_for_connect_v0(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v0);
	KUNIT_EXPECT_EQ(test, size,
			(u32)struct_size(v0, assoc_le.chanspec_list, 1));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v0->assoc_le.chanspec_num), 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v0->assoc_le.chanspec_list[0]),
			(u16)(0xd000 | 52));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v0->scan_le.active_time),
			(u32)BRCMF_SCAN_JOIN_ACTIVE_DWELL_TIME_MS);
	kfree(v0);

	/* Fallback to params->channel when channel_hint is NULL. */
	params.channel_hint = NULL;
	v1 = brcmf_get_struct_for_connect_v1(&env->cfg, &size, &params);
	KUNIT_ASSERT_NOT_NULL(test, v1);
	KUNIT_EXPECT_EQ(test, size,
			(u32)struct_size(v1, assoc_le.chanspec_list, 1));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v1->assoc_le.chanspec_num), 1U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(v1->assoc_le.chanspec_list[0]),
			(u16)(0xd000 | 36));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(v1->scan_le.active_time),
			(u32)BRCMF_SCAN_JOIN_ACTIVE_DWELL_TIME_MS);
	kfree(v1);
}

static void brcmf_join_param_setup_version_test(struct kunit *test)
{
	struct brcmf_pub drvr = {};

	KUNIT_EXPECT_EQ(test, brcmf_join_param_setup_for_version(&drvr, 0), 0);
	KUNIT_EXPECT_EQ(test, drvr.join_param_handler.version, (u8)0);
	KUNIT_EXPECT_PTR_EQ(test, drvr.join_param_handler.get_struct_for_ibss,
			    &brcmf_get_struct_for_ibss_v0);
	KUNIT_EXPECT_PTR_EQ(test, drvr.join_param_handler.get_struct_for_connect,
			    &brcmf_get_struct_for_connect_v0);
	KUNIT_EXPECT_PTR_EQ(test, drvr.join_param_handler.get_join_from_ext_join,
			    &brcmf_get_join_from_ext_join_v0);

	KUNIT_EXPECT_EQ(test, brcmf_join_param_setup_for_version(&drvr, 1), 0);
	KUNIT_EXPECT_EQ(test, drvr.join_param_handler.version, (u8)1);
	KUNIT_EXPECT_PTR_EQ(test, drvr.join_param_handler.get_struct_for_ibss,
			    &brcmf_get_prepped_struct_for_ibss_v1);
	KUNIT_EXPECT_PTR_EQ(test, drvr.join_param_handler.get_struct_for_connect,
			    &brcmf_get_struct_for_connect_v1);
	KUNIT_EXPECT_PTR_EQ(test, drvr.join_param_handler.get_join_from_ext_join,
			    &brcmf_get_join_from_ext_join_v1);

	/* Unsupported version must return -EINVAL without overwriting version. */
	KUNIT_EXPECT_EQ(test, brcmf_join_param_setup_for_version(&drvr, 2),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, drvr.join_param_handler.version, (u8)1);
}

static struct kunit_case brcmf_join_param_cases[] = {
	KUNIT_CASE(brcmf_join_param_ext_join_null_rejected_test),
	KUNIT_CASE(brcmf_join_param_ext_join_v1_preserves_chanspecs_test),
	KUNIT_CASE(brcmf_join_param_ext_join_size_overflow_test),
	KUNIT_CASE(brcmf_join_param_ibss_has_chan_consistency_test),
	KUNIT_CASE(brcmf_join_param_connect_has_chan_consistency_test),
	KUNIT_CASE(brcmf_join_param_setup_version_test),
	{}
};

static struct kunit_suite brcmf_join_param_suite = {
	.name = "brcmfmac-join-param",
	.test_cases = brcmf_join_param_cases,
};

kunit_test_suite(brcmf_join_param_suite);
#endif
