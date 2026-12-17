// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Panel refresh compensation (PRC) calibration container parser.
 *
 * Parses factory display calibration blobs (ADCL containers, optionally
 * wrapped in an IMG4/IM4P DER envelope) and builds the block payloads
 * uploaded to DCP firmware ahead of display power-on.
 */
#include <linux/bitmap.h>
#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "dcp-internal.h"
#include "dcp-prc-cal.h"

#define DCP_ADCL_MAGIC			0x4144434cU	/* "LCDA" */
#define DCP_ADCL_CHUNK_PRC		0x20505243U	/* " PRC" */
#define DCP_ADCL_HDR_BYTES		12U
#define DCP_ADCL_PRC_V1_WORDS		392U
#define DCP_ADCL_PRC_V2_WORDS		393U
#define DCP_ADCL_PRC_CH_STRIDE		((DCP_PRC_LUT_ENTRIES + 1U) * sizeof(u16))

#define DER_TAG_OCTET_STRING		0x04U
#define DER_TAG_IA5_STRING		0x16U
#define DER_TAG_SEQUENCE		0x30U

struct dcp_der_cursor {
	const u8 *p;
	size_t rem;
};

static int dcp_der_next(struct dcp_der_cursor *c, u8 expected_tag,
			const u8 **val, size_t *len)
{
	size_t n = 0;
	u8 lb;

	if (c->rem < 2 || c->p[0] != expected_tag)
		return -EINVAL;
	lb = c->p[1];
	c->p += 2;
	c->rem -= 2;

	if (!(lb & 0x80)) {
		n = lb;
	} else {
		unsigned int cnt = lb & 0x7f;

		if (!cnt || cnt > 4 || c->rem < cnt)
			return -EINVAL;
		/* Reject non-minimal DER length encodings. */
		if (c->p[0] == 0)
			return -EINVAL;
		for (unsigned int i = 0; i < cnt; i++)
			n = (n << 8) | c->p[i];
		if (n < 0x80)
			return -EINVAL;
		c->p += cnt;
		c->rem -= cnt;
	}

	if (n > c->rem)
		return -EINVAL;
	*val = c->p;
	*len = n;
	c->p += n;
	c->rem -= n;
	return 0;
}

static bool dcp_der_is_str(const u8 *val, size_t len, const char *s)
{
	size_t slen = strlen(s);

	return len == slen && !memcmp(val, s, slen);
}

/*
 * Unwrap an IMG4 -> IM4P -> ADCL or bare IM4P -> ADCL envelope into its raw
 * LCDA payload. A buffer already starting with LCDA is returned as-is.
 */
static int dcp_adcl_unwrap(const u8 *data, size_t size,
			   const u8 **payload, size_t *payload_size)
{
	struct dcp_der_cursor outer, im4p;
	const u8 *val;
	size_t len;
	int ret;

	if (!data || size < DCP_ADCL_HDR_BYTES)
		return -EINVAL;

	if (get_unaligned_le32(data) == DCP_ADCL_MAGIC) {
		*payload = data;
		*payload_size = size;
		return 0;
	}

	if (data[0] != DER_TAG_SEQUENCE)
		return -EINVAL;

	outer.p = data;
	outer.rem = size;
	ret = dcp_der_next(&outer, DER_TAG_SEQUENCE, &val, &len);
	if (ret)
		return ret;

	im4p.p = val;
	im4p.rem = len;
	ret = dcp_der_next(&im4p, DER_TAG_IA5_STRING, &val, &len);
	if (ret)
		return ret;

	if (dcp_der_is_str(val, len, "IMG4")) {
		ret = dcp_der_next(&im4p, DER_TAG_SEQUENCE, &val, &len);
		if (ret)
			return ret;
		im4p.p = val;
		im4p.rem = len;
		ret = dcp_der_next(&im4p, DER_TAG_IA5_STRING, &val, &len);
		if (ret)
			return ret;
	}

	if (!dcp_der_is_str(val, len, "IM4P"))
		return -EINVAL;

	ret = dcp_der_next(&im4p, DER_TAG_IA5_STRING, &val, &len);
	if (ret || !dcp_der_is_str(val, len, "ADCL"))
		return -EINVAL;

	/* Description string (e.g. "1.0"). */
	ret = dcp_der_next(&im4p, DER_TAG_IA5_STRING, &val, &len);
	if (ret)
		return ret;

	ret = dcp_der_next(&im4p, DER_TAG_OCTET_STRING, &val, &len);
	if (ret)
		return ret;

	*payload = val;
	*payload_size = len;
	return 0;
}

static int dcp_prc_insert_sorted(u32 *arr, u32 *cnt, u32 max_cnt, u32 val)
{
	u32 i;

	for (i = 0; i < *cnt; i++) {
		if (arr[i] == val)
			return 0;
		if (arr[i] > val)
			break;
	}
	if (*cnt >= max_cnt)
		return -E2BIG;
	memmove(&arr[i + 1], &arr[i], (*cnt - i) * sizeof(*arr));
	arr[i] = val;
	(*cnt)++;
	return 0;
}

static int dcp_prc_find_index(const u32 *arr, u32 cnt, u32 val)
{
	for (u32 i = 0; i < cnt; i++) {
		if (arr[i] == val)
			return i;
	}
	return -ENOENT;
}

struct dcp_prc_chunk_meta {
	u16 temp;
	u16 dur;
	u16 bl;
	u16 pol;
	const u8 *lut_src;
	bool skip;
};

static int dcp_prc_decode_chunk(const u8 *chunk, u32 ver, u32 words,
				struct dcp_prc_chunk_meta *meta)
{
	u32 major = ver >> 16;
	size_t hdr_off;

	meta->skip = false;
	if (major == 1) {
		if (words != DCP_ADCL_PRC_V1_WORDS)
			return -EINVAL;
		hdr_off = DCP_ADCL_HDR_BYTES;
		meta->lut_src = chunk + DCP_ADCL_HDR_BYTES + 8;
	} else if (major == 2) {
		if (words != DCP_ADCL_PRC_V2_WORDS)
			return -EINVAL;
		/* v2 carries a 16-bit lead word before the 4 keys and a 16-bit skip flag after. */
		hdr_off = DCP_ADCL_HDR_BYTES + 2;
		if (get_unaligned_le16(chunk + DCP_ADCL_HDR_BYTES + 10)) {
			meta->skip = true;
			return 0;
		}
		meta->lut_src = chunk + DCP_ADCL_HDR_BYTES + 12;
	} else {
		return -EINVAL;
	}

	meta->temp = get_unaligned_le16(chunk + hdr_off);
	meta->dur = get_unaligned_le16(chunk + hdr_off + 2);
	meta->bl = get_unaligned_le16(chunk + hdr_off + 4);
	meta->pol = get_unaligned_le16(chunk + hdr_off + 6);
	if (meta->pol >= 2)
		return -EINVAL;
	return 0;
}

int dcp_prc_cal_parse(const u8 *data, size_t size, struct dcp_prc_cal **out)
{
	u32 temps[DCP_PRC_MAX_TEMPS] = {};
	u32 bls[DCP_PRC_MAX_BLS] = {};
	u32 durs[DCP_PRC_MAX_DURS] = {};
	u32 temp_cnt = 0, bl_cnt = 0, dur_cnt = 0, pol_mask = 0;
	u32 total_words, nr_luts = 0, pol_cnt, expected_luts;
	size_t container_bytes, payload_size, pos;
	const u8 *payload;
	struct dcp_prc_cal *cal;
	unsigned long *seen = NULL;
	u32 idx = 0;
	int ret;

	if (!out)
		return -EINVAL;
	*out = NULL;

	ret = dcp_adcl_unwrap(data, size, &payload, &payload_size);
	if (ret)
		return ret;

	if (payload_size < DCP_ADCL_HDR_BYTES ||
	    get_unaligned_le32(payload) != DCP_ADCL_MAGIC)
		return -EINVAL;

	total_words = get_unaligned_le32(payload + 8);
	if (total_words < 3 || (size_t)total_words > payload_size / 4)
		return -EINVAL;
	container_bytes = (size_t)total_words * 4;

	/* Pass 1: validate chunk framing and collect sorted unique key axes. */
	pos = DCP_ADCL_HDR_BYTES;
	while (pos < container_bytes) {
		u32 tag, ver, words;
		size_t chunk_bytes;

		if (container_bytes - pos < DCP_ADCL_HDR_BYTES)
			return -EINVAL;
		tag = get_unaligned_le32(payload + pos);
		ver = get_unaligned_le32(payload + pos + 4);
		words = get_unaligned_le32(payload + pos + 8);
		if (words < 3 || (size_t)words > (container_bytes - pos) / 4)
			return -EINVAL;
		chunk_bytes = (size_t)words * 4;

		if (tag == DCP_ADCL_CHUNK_PRC) {
			struct dcp_prc_chunk_meta meta;

			ret = dcp_prc_decode_chunk(payload + pos, ver, words,
						   &meta);
			if (ret)
				return ret;
			if (!meta.skip) {
				ret = dcp_prc_insert_sorted(temps, &temp_cnt,
							    DCP_PRC_MAX_TEMPS,
							    meta.temp);
				if (ret)
					return ret;
				ret = dcp_prc_insert_sorted(durs, &dur_cnt,
							    DCP_PRC_MAX_DURS,
							    meta.dur);
				if (ret)
					return ret;
				ret = dcp_prc_insert_sorted(bls, &bl_cnt,
							    DCP_PRC_MAX_BLS,
							    meta.bl);
				if (ret)
					return ret;
				pol_mask |= BIT(meta.pol);
				nr_luts++;
				if (nr_luts > DCP_PRC_MAX_LUTS)
					return -E2BIG;
			}
		}

		pos += chunk_bytes;
	}

	if (!nr_luts || !temp_cnt || !bl_cnt || !dur_cnt)
		return -ENOENT;

	pol_cnt = pol_mask == 0x3U ? 2U : 1U;
	expected_luts = temp_cnt * bl_cnt * dur_cnt * pol_cnt;
	if (nr_luts != expected_luts)
		return -EINVAL;

	cal = kvzalloc(struct_size(cal, luts, nr_luts), GFP_KERNEL);
	if (!cal)
		return -ENOMEM;

	seen = bitmap_zalloc(nr_luts, GFP_KERNEL);
	if (!seen) {
		kvfree(cal);
		return -ENOMEM;
	}

	cal->config.version = cpu_to_le32(DCP_PRC_CONFIG_VERSION);
	for (u32 i = 0; i < temp_cnt; i++)
		cal->config.temperatures[i] = cpu_to_le32(temps[i]);
	cal->config.temp_cnt = cpu_to_le32(temp_cnt);
	for (u32 i = 0; i < bl_cnt; i++)
		cal->config.backlight_levels[i] = cpu_to_le32(bls[i]);
	cal->config.bl_cnt = cpu_to_le32(bl_cnt);
	for (u32 i = 0; i < dur_cnt; i++)
		cal->config.durations[i] = cpu_to_le32(durs[i]);
	cal->config.dur_cnt = cpu_to_le32(dur_cnt);
	cal->config.polarity_cnt = cpu_to_le32(pol_cnt);
	cal->nr_luts = nr_luts;

	/* Pass 2: pack LUTs and reject duplicate coordinate tuples. */
	pos = DCP_ADCL_HDR_BYTES;
	while (pos < container_bytes) {
		u32 tag = get_unaligned_le32(payload + pos);
		u32 ver = get_unaligned_le32(payload + pos + 4);
		u32 words = get_unaligned_le32(payload + pos + 8);
		size_t chunk_bytes = (size_t)words * 4;

		if (tag == DCP_ADCL_CHUNK_PRC) {
			struct dcp_prc_chunk_meta meta;

			ret = dcp_prc_decode_chunk(payload + pos, ver, words,
						   &meta);
			if (ret)
				goto err_free;
			if (!meta.skip) {
				struct dcp_prc_lut_entry *e = &cal->luts[idx];
				int ti, di, bi;
				u32 pi, slot;

				ti = dcp_prc_find_index(temps, temp_cnt, meta.temp);
				di = dcp_prc_find_index(durs, dur_cnt, meta.dur);
				bi = dcp_prc_find_index(bls, bl_cnt, meta.bl);
				if (ti < 0 || di < 0 || bi < 0) {
					ret = -EINVAL;
					goto err_free;
				}
				pi = pol_cnt == 2 ? meta.pol : 0;
				slot = (((u32)ti * bl_cnt + (u32)bi) * dur_cnt +
					(u32)di) * pol_cnt + pi;
				if (slot >= nr_luts || test_and_set_bit(slot, seen)) {
					ret = -EINVAL;
					goto err_free;
				}

				e->temp_idx = ti;
				e->dur_idx = di;
				e->bl_idx = bi;
				e->polarity = meta.pol;
				e->wire.version = cpu_to_le32(DCP_PRC_LUT_VERSION);
				for (u32 ch = 0; ch < DCP_PRC_LUT_CHANNELS; ch++) {
					memcpy(e->wire.lut[ch],
					       meta.lut_src + ch * DCP_ADCL_PRC_CH_STRIDE,
					       DCP_PRC_LUT_ENTRIES * sizeof(u16));
				}
				idx++;
			}
		}

		pos += chunk_bytes;
	}

	bitmap_free(seen);
	if (idx != nr_luts) {
		kvfree(cal);
		return -EINVAL;
	}

	*out = cal;
	return 0;

err_free:
	bitmap_free(seen);
	kvfree(cal);
	return ret;
}

void dcp_prc_cal_fill_config_req(const struct dcp_prc_cal *cal,
				 struct dcp_iomfb_set_block_req *req)
{
	memset(req, 0, sizeof(*req));
	req->args.block_type = cpu_to_le32(DCP_IOMFB_BLOCK_PRC_CONFIG);
	memcpy(req->data, &cal->config, sizeof(cal->config));
	req->data_size = cpu_to_le64(sizeof(cal->config));
}

void dcp_prc_cal_fill_lut_req(const struct dcp_prc_cal *cal, u32 idx,
			      struct dcp_iomfb_set_block_req *req)
{
	const struct dcp_prc_lut_entry *e = &cal->luts[idx];

	memset(req, 0, sizeof(*req));
	req->args.block_type = cpu_to_le32(DCP_IOMFB_BLOCK_PRC_LUTS);
	req->args.params[0] = 0;
	req->args.params[1] = cpu_to_le64(e->temp_idx);
	req->args.params[2] = cpu_to_le64(e->dur_idx);
	req->args.params[3] = cpu_to_le64(e->bl_idx);
	/* Polarity is passed as a 0/1 flag, not a compacted index. */
	req->args.params[4] = cpu_to_le64(e->polarity);
	req->args.param_count = cpu_to_le32(5);
	memcpy(req->data, &e->wire, sizeof(e->wire));
	req->data_size = cpu_to_le64(sizeof(e->wire));
}
