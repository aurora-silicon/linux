// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple AVE video encoder: encoding sessions
 *
 * A session owns the encoder's working buffers (sized from the picture
 * size), a ring of up to five Process slots and the coded output of each
 * slot. The firmware answers frames in bitstream order, so the N-th answer
 * is the N-th access unit; with B-frames that is not the input order.
 *
 * Copyright The Aurora Silicon Contributors
 */
#include <linux/crc32.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/dma-mapping.h>
#include <linux/iommu.h>
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/unaligned.h>
#include <kunit/static_stub.h>

#include <media/v4l2-ctrls.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-v4l2.h>

#include "ave.h"
#include "ave-regs.h"
#include "ave-mctf.h"

/* Filler-data NAL unit types */
#define AVE_H264_NAL_FILLER 12
#define AVE_HEVC_NAL_FILLER 38

#define AVE_H264_BASELINE 2
#define AVE_H264_MAIN 4
#define AVE_H264_HIGH 6
#define AVE_HEVC_MAIN 1
#define AVE_HEVC_MAIN_10 2

#define AVE_META_PARAMS 0xb2a4
#define AVE_META_SCAN_FROM 0x200
#define AVE_SHDR_BYTES (256 * 0x400)
#define AVE_SHDR_ENTRY_BYTES 0x400
#define AVE_PARAM_SETS_BYTES 0x1000
#define AVE_CODED_MIN 0x3c000

/* Level limits: max frame size, max rate, max bit rate (kbit/s, Main). */
struct ave_level {
	u32 max_fs;
	u64 max_rate;
	u32 max_kbps;
};

/* H.264 Table A-1, in V4L2 menu order (1, 1b, 1.1 ... 5.2); macroblocks. */
static const struct ave_level ave_h264_levels[] = {
	{ 99, 1485, 64 },	    { 99, 1485, 128 },
	{ 396, 3000, 192 },	    { 396, 6000, 384 },
	{ 396, 11880, 768 },	    { 396, 11880, 2000 },
	{ 792, 19800, 4000 },	    { 1620, 20250, 4000 },
	{ 1620, 40500, 10000 },	    { 3600, 108000, 14000 },
	{ 5120, 216000, 20000 },    { 8192, 245760, 20000 },
	{ 8192, 245760, 50000 },    { 8704, 522240, 50000 },
	{ 22080, 589824, 135000 },  { 36864, 983040, 240000 },
	{ 36864, 2073600, 240000 },
};

/* HEVC Table A-8 (Main tier), in V4L2 menu order (1, 2, 2.1 ... 5.1, 5.2 ... 6.2); samples. */
static const struct ave_level ave_hevc_levels[] = {
	{ 36864, 552960, 128 },		  { 122880, 3686400, 1500 },
	{ 245760, 7372800, 3000 },	  { 552960, 16588800, 6000 },
	{ 983040, 33177600, 10000 },	  { 2228224, 66846720, 12000 },
	{ 2228224, 133693440, 20000 },	  { 8912896, 267386880, 25000 },
	{ 8912896, 534773760, 40000 },
	/* Levels 5.2 to 6.2: only on variants with hevc_8k. */
	{ 8912896, 1069547520, 60000 },	  { 35651584, 1069547520, 60000 },
	{ 35651584, 2139095040, 120000 }, { 35651584, 4278190080ULL, 240000 },
};

#define AVE_HEVC_DEFAULT_LEVELS 9

static const struct ave_level *ave_levels(const struct ave_params *p, bool hevc_8k,
					  unsigned int *n)
{
	if (p->codec != AVE_CODEC_HEVC) {
		*n = ARRAY_SIZE(ave_h264_levels);
		return ave_h264_levels;
	}
	*n = hevc_8k ? ARRAY_SIZE(ave_hevc_levels) : AVE_HEVC_DEFAULT_LEVELS;
	return ave_hevc_levels;
}

/* High profile may use 1.25 times the bit rate of the level (H.264 A.3.3). */
static u32 ave_level_kbps(const struct ave_params *p, const struct ave_level *l)
{
	return p->high ? l->max_kbps + l->max_kbps / 4 : l->max_kbps;
}

/* The highest bit rate any level allows, in bit/s. */
static u32 ave_max_bitrate(const struct ave_params *p, bool hevc_8k)
{
	unsigned int n;
	const struct ave_level *t = ave_levels(p, hevc_8k, &n);

	return ave_level_kbps(p, &t[n - 1]) * 1000;
}

/*
 * The lowest level that fits the picture, rate and bit rate, or the
 * requested one if that is higher. Returned as the firmware's 1-based enum.
 */
static int ave_pick_level(const struct ave_params *p, u32 requested, bool hevc_8k)
{
	bool hevc = p->codec == AVE_CODEC_HEVC;
	unsigned int n;
	const struct ave_level *t = ave_levels(p, hevc_8k, &n);
	u64 size = hevc ? (u64)p->cw * p->ch : p->mbs;
	u64 side = hevc ? max(p->cw, p->ch) : max(p->cw, p->ch) / 16;
	u32 kbps = DIV_ROUND_UP_ULL(p->bitrate, 1000);
	u64 rate;

	if (requested >= n || !p->fps_num || !p->fps_den)
		return -EINVAL;
	rate = DIV_ROUND_UP_ULL(size * p->fps_num, p->fps_den);

	for (unsigned int i = 0; i < n; i++) {
		if (size <= t[i].max_fs && side * side <= 8ULL * t[i].max_fs &&
		    rate <= t[i].max_rate && kbps <= ave_level_kbps(p, &t[i]))
			return max(i, requested) + 1;
	}
	return -EINVAL;
}

/*
 * Constant quality: the QP macOS 27.0 encodes with for VideoToolbox quality
 * q = index / 100 (read from the slice QPs of its own H.264 and HEVC output on
 * the M4 Pro; the J700 captures at 0.30, 0.60 and 0.90 agree). Every frame of
 * a constant-quality session uses this one QP, and the QP never exceeds 48.
 */
static const u8 ave_cq_qp[101] = {
	48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 47, 47, 47, 46, 46, 46, 45, 45, 44,
	44, 44, 43, 43, 43, 42, 42, 42, 41, 41, 40, 40, 40, 39, 39, 39, 38, 38, 37, 37,
	37, 36, 36, 35, 35, 35, 34, 34, 33, 33, 33, 32, 32, 31, 31, 30, 30, 29, 29, 29,
	28, 28, 27, 27, 26, 26, 25, 25, 24, 24, 23, 23, 22, 22, 21, 21, 20, 20, 19, 18,
	18, 17, 17, 16, 15, 15, 14, 13, 12, 11, 10, 9,	8,  7,	6,  5,	4,  3,	2,  1,
	0,
};

#define AVE_CQ_MAX_QP 48

u32 ave_cq_initial_qp(u32 quality)
{
	return ave_cq_qp[min(quality, 100U)];
}

/* Map V4L2 colorimetry to ITU-T H.273 / H.264 / H.265 VUI codes. */
static u8 ave_vui_primaries(enum v4l2_colorspace colorspace)
{
	switch (colorspace) {
	case V4L2_COLORSPACE_REC709:
	case V4L2_COLORSPACE_SRGB:
	case V4L2_COLORSPACE_JPEG:
		return 1;
	case V4L2_COLORSPACE_470_SYSTEM_M:
		return 4;
	case V4L2_COLORSPACE_470_SYSTEM_BG:
		return 5;
	case V4L2_COLORSPACE_SMPTE170M:
		return 6;
	case V4L2_COLORSPACE_SMPTE240M:
		return 7;
	case V4L2_COLORSPACE_BT2020:
		return 9;
	case V4L2_COLORSPACE_DCI_P3:
		return 11;
	default:
		return 2;
	}
}

static u8 ave_vui_transfer(enum v4l2_colorspace colorspace,
			   enum v4l2_xfer_func xfer_func, u32 bit_depth)
{
	if (xfer_func == V4L2_XFER_FUNC_DEFAULT)
		xfer_func = V4L2_MAP_XFER_FUNC_DEFAULT(colorspace);
	switch (xfer_func) {
	case V4L2_XFER_FUNC_709:
		return colorspace == V4L2_COLORSPACE_BT2020 &&
		       bit_depth == 10 ? 14 : 1;
	case V4L2_XFER_FUNC_SMPTE240M:
		return 7;
	case V4L2_XFER_FUNC_NONE:
		return 8;
	case V4L2_XFER_FUNC_SRGB:
		return 13;
	case V4L2_XFER_FUNC_SMPTE2084:
		return 16;
	default:
		return 2;
	}
}

static u8 ave_vui_matrix(enum v4l2_colorspace colorspace,
			 enum v4l2_ycbcr_encoding ycbcr_enc)
{
	if (ycbcr_enc == V4L2_YCBCR_ENC_DEFAULT)
		ycbcr_enc = V4L2_MAP_YCBCR_ENC_DEFAULT(colorspace);
	switch (ycbcr_enc) {
	case V4L2_YCBCR_ENC_709:
	case V4L2_YCBCR_ENC_XV709:
		return 1;
	case V4L2_YCBCR_ENC_601:
	case V4L2_YCBCR_ENC_XV601:
		return colorspace == V4L2_COLORSPACE_470_SYSTEM_BG ? 5 : 6;
	case V4L2_YCBCR_ENC_SMPTE240M:
		return 7;
	case V4L2_YCBCR_ENC_BT2020:
		return 9;
	case V4L2_YCBCR_ENC_BT2020_CONST_LUM:
		return 10;
	default:
		return 2;
	}
}

static u8 ave_vui_full_range(enum v4l2_colorspace colorspace,
			     enum v4l2_ycbcr_encoding ycbcr_enc,
			     enum v4l2_quantization quantization)
{
	if (quantization == V4L2_QUANTIZATION_DEFAULT)
		quantization = V4L2_MAP_QUANTIZATION_DEFAULT(false, colorspace,
							     ycbcr_enc);
	return quantization == V4L2_QUANTIZATION_FULL_RANGE ? 1 : 0;
}

void ave_sess_fill_vui(const struct ave_ctx *ctx, struct ave_params *p)
{
	p->vui_color = false;
	p->vui_primaries = 0;
	p->vui_transfer = 0;
	p->vui_matrix = 0;
	p->vui_full_range = 0;

	if (!ctx->colorimetry_set ||
	    ctx->src_fmt.colorspace == V4L2_COLORSPACE_DEFAULT)
		return;

	p->vui_primaries = ave_vui_primaries(ctx->src_fmt.colorspace);
	p->vui_transfer = ave_vui_transfer(ctx->src_fmt.colorspace,
					   ctx->src_fmt.xfer_func,
					   p->bit_depth);
	p->vui_matrix = ave_vui_matrix(ctx->src_fmt.colorspace,
				       ctx->src_fmt.ycbcr_enc);
	p->vui_full_range = ave_vui_full_range(ctx->src_fmt.colorspace,
					       ctx->src_fmt.ycbcr_enc,
					       ctx->src_fmt.quantization);
	p->vui_color = p->vui_primaries != 2 || p->vui_transfer != 2 ||
		       p->vui_matrix != 2 || p->vui_full_range;
}

/*
 * Coded-data capacity of one frame: 1.5 bytes per (aligned) pixel, in 16 KiB
 * pages. 10-bit sessions get a quarter more, as macOS sizes them. Constant
 * quality can exceed the bit-rate modes' frame size; macOS sizes up to 2x.
 */
u32 ave_coded_cap(enum ave_codec codec, u32 width, u32 height, bool ten_bit, bool cq)
{
	u32 cap = ALIGN(3 * ALIGN(width, codec == AVE_CODEC_HEVC ? 32 : 16) *
			ALIGN(height, 16) / 2, SZ_16K);

	if (ten_bit)
		cap = ALIGN(cap * 5 / 4, SZ_16K);
	if (cq)
		cap = ALIGN(cap * 2, SZ_16K);
	return max_t(u32, cap, AVE_CODED_MIN);
}

static int ave_sess_params(struct ave_ctx *ctx, struct ave_params *p)
{
	const struct ave_fw_layout *layout = ctx->ave->layout;
	bool baseline = false;
	int level;

	p->codec = ave_ctx_codec(ctx);
	p->width = ctx->src_fmt.width;
	p->height = ctx->src_fmt.height;
	p->cw = ALIGN(p->width, 16);
	p->ch = ALIGN(p->height, 16);
	p->stride = ctx->src_fmt.plane_fmt[0].bytesperline;
	p->uv_stride = ctx->src_fmt.num_planes > 1 ?
		       ctx->src_fmt.plane_fmt[1].bytesperline : p->stride;
	p->sample_bytes = (ctx->src_fmt.pixelformat == V4L2_PIX_FMT_P010 ||
			   ctx->src_fmt.pixelformat == V4L2_PIX_FMT_P010M) ? 2 : 1;
	p->mbs = (p->cw / 16) * (p->ch / 16);
	p->fps_num = ctx->timeperframe.denominator;
	p->fps_den = ctx->timeperframe.numerator;
	if (!p->fps_num || !p->fps_den)
		return -EINVAL;
	p->fps_int = max(DIV_ROUND_CLOSEST(p->fps_num, p->fps_den), 1U);
	p->h264_inter = layout->h264_inter;
	p->rate_control = layout->rate_control;
	p->gen19 = ctx->ave->variant->device_type >= 29;

	if (p->codec == AVE_CODEC_H264) {
		switch (ctx->h264_profile) {
		case V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE:
		case V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE:
			p->profile = AVE_H264_BASELINE;
			baseline = true;
			break;
		case V4L2_MPEG_VIDEO_H264_PROFILE_HIGH:
			p->profile = AVE_H264_HIGH;
			p->high = true;
			break;
		default:
			p->profile = AVE_H264_MAIN;
			break;
		}
		p->min_qp = ctx->h264_min_qp;
		p->max_qp = ctx->h264_max_qp;
	} else {
		p->profile = AVE_HEVC_MAIN;
		p->min_qp = ctx->hevc_min_qp;
		p->max_qp = ctx->hevc_max_qp;
	}
	if (p->min_qp > p->max_qp)
		p->min_qp = p->max_qp;

	/*
	 * HEVC Main 10 encodes P010 input; Main encodes NV12. The firmware
	 * takes 16-bit samples for Main 10 (macOS converts 8-bit input to that
	 * first), so other pairings are refused rather than converted. S_FMT
	 * sets the profile from the raw format, so only a profile set after it
	 * gets here.
	 */
	if ((p->codec == AVE_CODEC_HEVC &&
	     ctx->hevc_profile == V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_10) !=
	    (p->sample_bytes == 2)) {
		dev_info_ratelimited(ctx->ave->dev, "%s%s does not take %s input\n",
				     p->codec == AVE_CODEC_HEVC ? "HEVC " : "H.264",
				     p->codec != AVE_CODEC_HEVC ? "" :
				     p->sample_bytes == 2 ? "Main" : "Main 10",
				     p->sample_bytes == 2 ? "10-bit P010" : "8-bit NV12");
		return -EINVAL;
	}
	p->bit_depth = 8;
	if (p->sample_bytes == 2) {
		p->profile = AVE_HEVC_MAIN_10;
		p->bit_depth = 10;
		p->min_qp -= AVE_QP_BD_OFFSET_10;
	}
	ave_sess_fill_vui(ctx, p);

	/*
	 * Reference structures as macOS sets them up: a B-frame pyramid,
	 * P frames only (low delay), or (H.264) intra only.
	 */
	p->intra_only = p->codec == AVE_CODEC_H264 && ctx->gop_size == 1;
	p->bframes = !baseline && !p->intra_only && ctx->b_frames;
	p->reorder_off = !ctx->b_frames;
	p->refs = p->intra_only ? 1 : p->bframes ? 5 : 2;
	p->slots = p->bframes ? 5 : 3;
	/*
	 * Speed over quality changes the firmware's throughput mode from 3 to
	 * 5, as macOS does. It is measured for HEVC (Main and Main 10) above
	 * 720p on the 9003 layout only; H.264 does not get faster from it (on
	 * macOS either).
	 */
	if (ctx->ave->layout->kind == AVE_LAYOUT_6070 && ctx->prioritize_speed)
		return -EOPNOTSUPP;
	p->speed = ctx->prioritize_speed && p->codec == AVE_CODEC_HEVC &&
		   !ctx->ave->layout->counted &&
		   p->width * p->height > 1280 * 720;
	p->gop = ctx->gop_size ?: 120;

	/*
	 * The control's range is the same for both codecs, but HEVC up to
	 * level 5.1 ends at 40 Mbit/s. The bit rate is a target, so go as high
	 * as the level allows instead of refusing to encode.
	 */
	p->bitrate_max = ave_max_bitrate(p, ave_hevc_8k_supported(ctx->ave));
	p->bitrate = min(ctx->bitrate, p->bitrate_max);
	if (ctx->bitrate_mode == V4L2_MPEG_VIDEO_BITRATE_MODE_CQ) {
		/* One QP for every frame, no data-rate limit, as macOS sets it. */
		p->rc_mode = AVE_RC_CQ;
		p->limit_bytes = 0;
		p->initial_qp = ave_cq_initial_qp(ctx->quality);
		p->max_qp = min_t(u32, p->max_qp, AVE_CQ_MAX_QP);
		if (p->min_qp > (s32)p->max_qp)
			p->min_qp = p->max_qp;
	} else if (ctx->bitrate_mode == V4L2_MPEG_VIDEO_BITRATE_MODE_CBR) {
		p->rc_mode = AVE_RC_CBR;
		p->limit_bytes = 0;
	} else {
		/*
		 * The data-rate limit macOS sets is twice the average rate over
		 * one second; a peak equal to the average starved the rate
		 * control on hardware. A peak of 0 means that default.
		 */
		p->rc_mode = AVE_RC_VBR;
		p->bitrate_peak = ctx->bitrate_peak;
		p->limit_bytes = (ctx->bitrate_peak ? max(ctx->bitrate_peak, p->bitrate) :
				  2ULL * p->bitrate) / 8;
	}
	if (ctx->ave->layout->kind == AVE_LAYOUT_6070 && !p->rate_control &&
	    p->rc_mode != AVE_RC_CQ)
		return -EOPNOTSUPP;

	if (p->codec == AVE_CODEC_H264 &&
	    (p->width > AVE_H264_MAX_DIM || p->height > AVE_H264_MAX_DIM))
		return -EINVAL;

	level = ave_pick_level(p, p->codec == AVE_CODEC_H264 ? ctx->h264_level :
							       ctx->hevc_level,
			       ave_hevc_8k_supported(ctx->ave));
	if (level < 0)
		return level;
	p->level = level;

	p->coded_cap = ave_coded_cap(p->codec, p->width, p->height, p->bit_depth == 10,
				     p->rc_mode == AVE_RC_CQ);
	if (ctx->ave->layout->counted && !ctx->ave->layout->any_gop &&
	    (p->fps_num != 30ULL * p->fps_den ||
	     (!p->bframes && (p->codec == AVE_CODEC_HEVC || (!baseline && !p->intra_only))))) {
		dev_info(ctx->ave->dev,
			 "%s layout: only 30 fps with 3 B-frames is qualified (asked %u/%u fps, %s B-frames)\n",
			 ctx->ave->layout->name, p->fps_num, p->fps_den,
			 p->bframes ? "with" : "no");
		return -EOPNOTSUPP;
	}
	if (p->bitrate != ctx->bitrate && ctx->bitrate_mode != V4L2_MPEG_VIDEO_BITRATE_MODE_CQ)
		dev_info_ratelimited(ctx->ave->dev,
				     "bit rate limited to %u from %u bit/s, the most the encoder's highest level allows\n",
				     p->bitrate, ctx->bitrate);
	return 0;
}

/*
 * The bit rate for the next picture. A change during the stream may go up to
 * the encoder's highest level, also when the stream started at a lower one:
 * its level stays as it is, and clients that start low and go up keep working.
 */
u32 ave_sess_frame_bitrate(struct ave_ctx *ctx)
{
	return min_not_zero(READ_ONCE(ctx->bitrate), ctx->sess->p.bitrate_max);
}

/*
 * Two groups hold more than their size fields say, measured on hardware
 * at 1080p and 2408x1506: the +0x390 group is a 4:2:0 picture whose size
 * covers luma only (the firmware writes up to 1.5 times it), and the
 * +0x3a0 group is written up to 1.2 times its size (mapped at 1.25 times,
 * as macOS spaces them). Every other buffer stays within its size; the
 * mapping is only rounded up to whole pages.
 */

/* One buffer to allocate: what the firmware is told and what is mapped. */
struct ave_buf_req {
	struct ave_buf *b;
	size_t size;
	size_t alloc;
	unsigned long attrs;
};

#define AVE_MAX_BUF_REQS \
	(3 + 5 * AVE_MAX_REFS + AVE_6070_LOWRES_RESULTS + 4 + \
	 4 * AVE_NEIGHBOUR_SETS + \
	 2 * AVE_ENTROPY_SETS * AVE_TILE_BUFS + 4 + 4 * AVE_MAX_SLOTS)

static int ave_buf_req_cmp(const void *a, const void *b)
{
	const struct ave_buf_req *x = a, *y = b;

	return x->alloc < y->alloc ? 1 : x->alloc > y->alloc ? -1 : 0;
}

static void ave_req(struct ave_buf_req *r, unsigned int *n, struct ave_buf *b, size_t size,
		    size_t alloc, unsigned long attrs)
{
	r[*n] = (struct ave_buf_req){
		.b = b, .size = size, .alloc = max(size, alloc), .attrs = attrs,
	};
	(*n)++;
}

/*
 * Working buffer sizes, all from the requested picture size. The DMA layer
 * aligns each mapping to a power of two in the encoder's 256 MiB window, so
 * the buffers are mapped largest first: the smaller ones then fill the
 * alignment gaps the large ones leave.
 */
static int ave_sess_alloc(struct ave_dev *ave, struct ave_session *sess)
{
	const struct ave_params *p = &sess->p;
	const struct ave_fw_layout *fw = ave->layout;
	bool hevc = p->codec == AVE_CODEC_HEVC;
	bool fw6070 = fw->kind == AVE_LAYOUT_6070;
	unsigned int entropy_sets = fw6070 ? AVE_ENTROPY_SETS : 1;
	unsigned int entropy_tiles = hevc ? 4 :
		fw6070 ? AVE_6070_AVC_ENTROPY_TILES : AVE_TILE_BUFS;
	unsigned int neighbour_sets = fw6070 ? AVE_NEIGHBOUR_SETS : 1;
	u32 w = p->width, h = p->height;
	u32 w16 = DIV_ROUND_UP(w, 16), w32 = DIV_ROUND_UP(w, 32);
	u32 h32 = DIV_ROUND_UP(h, 32), h64 = DIV_ROUND_UP(h, 64);
	bool gen19 = ave->variant->device_type >= 29;
	const unsigned long nomap = DMA_ATTR_NO_KERNEL_MAPPING;
	size_t ref_a, ref_a_alloc, ref_b, ref_b_alloc, ref_c, ref_c_alloc, ref_d;
	size_t ref_e, ref_f, mb_size, row_a, row_b, tile, mapped = 0;
	struct ave_buf_req *r;
	unsigned int n = 0;
	int ret = 0;

	static_assert(AVE_6070_LOWRES_RESULTS >= AVE_MAX_REFS,
		      "ref_d array must hold AVE_MAX_REFS entries");
	r = kcalloc(AVE_MAX_BUF_REQS, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	sess->codec_state_bytes = fw->codec_state_bytes[p->codec - 1];
	if (sess->codec_state_bytes) {
		sess->codec_state = kzalloc(sess->codec_state_bytes, GFP_KERNEL);
		if (!sess->codec_state) {
			kfree(r);
			return -ENOMEM;
		}
		ret = ave_init_codec_state(sess);
		if (ret) {
			kfree(sess->codec_state);
			sess->codec_state = NULL;
			sess->codec_state_bytes = 0;
			kfree(r);
			return ret;
		}
	}

	if (fw6070) {
		ref_a = ave_6070_recon_layout(w, h, p->bit_depth).bytes;
		ref_a_alloc = 0;
		ref_b = ave_6070_colocated_size(w, h, hevc);
		ref_b_alloc = ref_b * 5 / 4;
		ref_e = 0;
		ref_f = 0;
	} else if (gen19) {
		u32 luma_cols = DIV_ROUND_UP(p->cw + (hevc ? 6 : 4), 32);
		u32 luma_rows = DIV_ROUND_UP(p->ch + 4, 32);
		u32 chroma_pad = hevc ? 2 : 4;
		u32 chroma_cols = DIV_ROUND_UP(p->cw / 2 + chroma_pad, 16);
		u32 chroma_rows = DIV_ROUND_UP(p->ch / 2 + chroma_pad, 16);

		ref_a = 1024 * luma_cols * luma_rows;
		ref_e = 512 * chroma_cols * chroma_rows;
		if (p->bit_depth == 10) {
			ref_a = ref_a * 5 / 4;
			ref_e = ref_e * 5 / 4;
		}
		ref_a_alloc = ref_a + ref_e;
		ref_b = ALIGN(32 * roundup_pow_of_two(luma_cols) *
			      roundup_pow_of_two(luma_rows), 128);
		ref_f = ALIGN(8 * roundup_pow_of_two(chroma_cols) *
			      roundup_pow_of_two(chroma_rows), 128);
		ref_b_alloc = ref_b + ref_f;
	} else {
		ref_a = ALIGN(w, 32) * ALIGN(h + 16, 32);
		if (p->bit_depth == 10)
			ref_a = ref_a * 5 / 4;
		ref_a_alloc = ref_a * 3 / 2;
		ref_b = ave_6070_recon_layout(w, h, p->bit_depth).luma_metadata;
		ref_b_alloc = ref_b * 5 / 4;
		ref_e = ref_a / 2;
		ref_f = ref_b / 4;
	}
	sess->ref_c_meta = 0;
	if (gen19) {
		u32 w_ds = ALIGN(w, 128) >> 2;
		u32 h_ds = ALIGN(h, 128) >> 2;
		u32 lrb_lc = DIV_ROUND_UP(w_ds, 32);
		u32 lrb_lr = DIV_ROUND_UP(h_ds, 32);
		u32 lrb_cc = DIV_ROUND_UP(w_ds / 2, 16);
		u32 lrb_cr = DIV_ROUND_UP(h_ds, 16);
		size_t lrb_ld = 1024 * lrb_lc * lrb_lr;
		size_t lrb_lm = ALIGN(32 * roundup_pow_of_two(lrb_lc) *
				      roundup_pow_of_two(lrb_lr), 128);
		size_t lrb_cd = 512 * lrb_cc * lrb_cr;
		size_t lrb_cm = ALIGN(8 * roundup_pow_of_two(lrb_cc) *
				      roundup_pow_of_two(lrb_cr), 128);

		ref_c = lrb_ld + lrb_cd;
		sess->ref_c_meta = lrb_lm + lrb_cm;
		ref_c_alloc = ref_c + sess->ref_c_meta;
		mb_size = (40 * 64 * DIV_ROUND_UP(w, 128) * DIV_ROUND_UP(h, 128) +
			   ALIGN(w, 64)) * 4;
	} else {
		ref_c = ave_lfs_ref_size(w, h, hevc, ave->variant->lfs_ref_scale);
		ref_c_alloc = 0;
		mb_size = ALIGN(82 * p->mbs, SZ_16K);
	}
	ref_d = fw6070 ? ave_6070_lowres_result_size(w, h) :
			   ALIGN(hevc ? 64 * w32 * h32 : 128 * p->mbs, SZ_16K);
	if (fw6070) {
		tile = ave_6070_entropy_channel_size(w, h, hevc);
		row_a = ave_6070_src_neighbor_info_size(w, h, hevc);
		row_b = ave_6070_src_neighbor_pixel_size(w, h, hevc);
	} else {
		tile = hevc ? 2304 * w32 * (gen19 ? h32 : h64) :
			      ALIGN(w, 16) * ALIGN(h, 64);
		if (hevc)
			row_a = ALIGN(max_t(u32, 0x180 * DIV_ROUND_UP(w, 64), SZ_16K),
				      SZ_16K);
		else
			row_a = ALIGN(256 * w16, SZ_16K);
		row_b = ALIGN(hevc ? 768 * w32 : 1024 * w16, SZ_16K);
	}
	if (p->bit_depth == 10)
		tile *= 2;

	ave_req(r, &n, &sess->hdr, fw->hdr_bytes, 0, nomap);
	if (fw6070) {
		ave_req(r, &n, &sess->client_mem, AVE_6070_CLIENT_MEM_BYTES, 0,
			nomap);
		ave_req(r, &n, &sess->param_sets, AVE_PARAM_SETS_BYTES, 0, 0);
	}
	for (unsigned int i = 0; i < p->refs; i++) {
		ave_req(r, &n, &sess->ref_a[i], ref_a, ref_a_alloc, nomap);
		ave_req(r, &n, &sess->ref_b[i], ref_b, ref_b_alloc, nomap);
		ave_req(r, &n, &sess->ref_c[i], ref_c, ref_c_alloc, nomap);
		if (!fw6070)
			ave_req(r, &n, &sess->ref_d[i], ref_d, 0, nomap);
		if (fw->counted) {
			ave_req(r, &n, &sess->ref_e[i], ref_e, 0, nomap);
			ave_req(r, &n, &sess->ref_f[i], ref_f, 0, nomap);
		}
	}
	if (fw6070)
		for (unsigned int i = 0; i < AVE_6070_LOWRES_RESULTS; i++)
			ave_req(r, &n, &sess->ref_d[i], ref_d, 0, nomap);
	if (!fw6070)
		ave_req(r, &n, &sess->mb, mb_size, 0, nomap);
	if (fw->counted && (p->rc_mode == 3 || gen19))
		for (unsigned int i = 0; i < 2; i++)
			ave_req(r, &n, &sess->mb_extra[i], mb_size, 0, nomap);
	if (gen19)
		ave_req(r, &n, &sess->lrs_neighbor_mv, ALIGN(w, 64), 0, nomap);
	/* The split-bank generation has four independent neighbour sets. */
	for (unsigned int set = 0; set < neighbour_sets; set++) {
		ave_req(r, &n, &sess->row_a[set], row_a, 0, nomap);
		ave_req(r, &n, &sess->row_b[set], row_b, 0, nomap);
		ave_req(r, &n, &sess->fixed[set],
			fw6070 ? ave_6070_src_neighbor_data_size(w, hevc) : SZ_16K,
			0, nomap);
		if (fw6070)
			ave_req(r, &n, &sess->neighbour_fw[set],
				ave_6070_src_neighbor_fw_size(w, hevc), 0, nomap);
	}
	for (unsigned int set = 0; set < entropy_sets; set++)
		for (unsigned int i = 0; i < entropy_tiles; i++) {
			ave_req(r, &n, &sess->tile[set][i], tile, 0, nomap);
			ave_req(r, &n, &sess->tile_aux[set][i],
				fw6070 ? tile : ALIGN(h, 128), 0, nomap);
		}
	if (hevc)
		for (unsigned int i = 0; i < 2; i++)
			ave_req(r, &n, &sess->hevc_extra[i],
				fw6070 ? ave_6070_mb_input_size(w, h) :
				gen19 ? ALIGN(w, 64) * (2 * h64) :
					ALIGN(w * h32, SZ_16K),
				0, nomap);
	if (fw6070 && hevc)
		for (unsigned int i = 0; i < 2; i++)
			ave_req(r, &n, &sess->hevc_transcoded[i],
				ave_6070_transcoded_size(p->coded_cap), 0, nomap);
	for (unsigned int s = 0; s < p->slots; s++) {
		ave_req(r, &n, &sess->slot[s].coded, p->coded_cap, 0, 0);
		ave_req(r, &n, &sess->slot[s].meta, fw->meta_bytes, 0, 0);
		/* J700 has HEVC slice headers; 26A428 has a new small slot buffer. */
		if (fw->counted) {
			ave_req(r, &n, &sess->slot[s].extra, SZ_16K, 0, 0);
			if (!hevc && p->rc_mode != 3)
				ave_req(r, &n, &sess->slot[s].aux,
					gen19 ? ALIGN(512 * w16 * 4 * DIV_ROUND_UP(h, 64), SZ_16K) :
						ALIGN(432 * p->mbs, SZ_16K),
					0, nomap);
		} else if (fw6070) {
			ave_req(r, &n, &sess->slot[s].aux,
				hevc ? AVE_SHDR_BYTES : ALIGN(82 * p->mbs, SZ_16K),
				0, hevc ? 0 : nomap);
		} else {
			ave_req(r, &n, &sess->slot[s].aux,
				hevc ? AVE_SHDR_BYTES : ALIGN(432 * p->mbs, SZ_16K), 0,
				hevc ? 0 : nomap);
		}
	}

	sort(r, n, sizeof(*r), ave_buf_req_cmp, NULL);
	for (unsigned int i = 0; i < n && !ret; i++) {
		ret = ave_alloc_padded(ave, r[i].b, r[i].size, r[i].alloc, r[i].attrs);
		mapped += r[i].b->alloc;
	}
	kfree(r);
	if (ret) {
		dev_err(ave->dev, "out of encoder DMA space after %zu MiB of session buffers\n",
			mapped >> 20);
		return -ENOMEM;
	}
	dev_dbg(ave->dev, "session buffers: %u, %zu KiB mapped\n", n, mapped >> 10);
	return 0;
}

/* CRC of every pool buffer, as the CPU sees it */
static u32 ave_mctf_pool_crc(struct ave_dev *ave)
{
	const struct ave_buf *sets[] = { ave->mctf_pool, ave->mctf_pool_in, ave->mctf_pool_out };
	const unsigned int counts[] = { AVE_MCTF_BUFS, AVE_MCTF_IN_BUFS, AVE_MCTF_OUT_BUFS };
	u32 crc = ~0U;

	for (unsigned int s = 0; s < ARRAY_SIZE(sets); s++)
		for (unsigned int i = 0; i < counts[s]; i++)
			if (sets[s][i].cpu)
				crc = crc32_le(crc, sets[s][i].cpu, sets[s][i].alloc);
	return crc;
}

/*
 * Return the pool if @sess holds it; its memory stays allocated and mapped.
 * Its CRC is kept: nothing may write the pool until the next borrow, so a
 * change by then is a device write after teardown.
 */
/*
 * Compare the pool with the CRC kept when its session stopped; a change
 * there is a device write after teardown. Then keep a fresh CRC.
 */
static void ave_mctf_pool_check(struct ave_dev *ave, const char *when)
{
	u32 crc;

	if (!test_bit(AVE_MCTF_POOL_READY, &ave->mctf_pool_flags))
		return;
	crc = ave_mctf_pool_crc(ave);
	if (ave->mctf_pool_crc_valid && crc != ave->mctf_pool_crc) {
		ave->mctf_pool_changed++;
		dev_err(ave->dev,
			"MCTF memory changed after its session ended, seen %s (CRC %08x, was %08x): the device wrote it after teardown\n",
			when, crc, ave->mctf_pool_crc);
	} else if (ave->mctf_pool_crc_valid) {
		dev_dbg(ave->dev, "MCTF memory unchanged %s (CRC %08x)\n", when, crc);
	}
	ave->mctf_pool_crc = crc;
	ave->mctf_pool_crc_valid = true;
}

static void ave_mctf_pool_return(struct ave_dev *ave, struct ave_session *sess)
{
	if (!sess->mctf_borrowed)
		return;
	ave_mctf_pool_check(ave, "at reap");
	memset(sess->mctf_buf, 0, sizeof(sess->mctf_buf));
	memset(sess->mctf_in, 0, sizeof(sess->mctf_in));
	memset(sess->mctf_out, 0, sizeof(sess->mctf_out));
	sess->mctf_borrowed = false;
	clear_bit(AVE_MCTF_POOL_LENT, &ave->mctf_pool_flags);
}

/*
 * Only for a driver whose firmware never ran: nothing else may unmap MCTF
 * memory (ave_remove() keeps all firmware-visible memory otherwise).
 */
void ave_mctf_pool_free(struct ave_dev *ave)
{
	for (unsigned int i = 0; i < AVE_MCTF_BUFS; i++)
		ave_free(ave, &ave->mctf_pool[i]);
	for (unsigned int i = 0; i < AVE_MCTF_IN_BUFS; i++)
		ave_free(ave, &ave->mctf_pool_in[i]);
	for (unsigned int i = 0; i < AVE_MCTF_OUT_BUFS; i++)
		ave_free(ave, &ave->mctf_pool_out[i]);
	ave->mctf_pool_flags = 0;
}

/*
 * Allocate what is missing of the MCTF pool: the firmware-owned surfaces
 * of the layout largest first, like the encoder's buffers, then the picture
 * surfaces. Kernel-mapped, so a later session can zero them.
 */
static int ave_mctf_pool_fill(struct ave_dev *ave, const struct ave_mctf_layout *l)
{
	struct ave_buf_req *r;
	unsigned int n = 0;
	size_t mapped = 0;
	int ret = 0;

	KUNIT_STATIC_STUB_REDIRECT(ave_mctf_pool_fill, ave, l);

	r = kcalloc(l->n_surfaces, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	for (unsigned int i = 0; i < l->n_surfaces; i++)
		if (l->surfaces[i].alloc)
			ave_req(r, &n, &ave->mctf_pool[i], l->surfaces[i].alloc, 0, 0);
	sort(r, n, sizeof(*r), ave_buf_req_cmp, NULL);
	for (unsigned int i = 0; i < n && !ret; i++) {
		ret = ave_alloc(ave, r[i].b, r[i].size, r[i].attrs);
		mapped += r[i].b->alloc;
	}
	kfree(r);
	for (unsigned int i = 0; i < l->inputs && !ret; i++)
		ret = ave_alloc(ave, &ave->mctf_pool_in[i], l->form.bytes, 0);
	for (unsigned int i = 0; i < l->slots && !ret; i++)
		ret = ave_alloc(ave, &ave->mctf_pool_out[i], l->form.bytes, 0);
	if (ret) {
		dev_err(ave->dev, "out of encoder DMA space for the MCTF pool (%zu MiB)\n",
			mapped >> 20);
		return -ENOMEM;
	}
	set_bit(AVE_MCTF_POOL_READY, &ave->mctf_pool_flags);
	dev_dbg(ave->dev, "MCTF pool: %u surfaces, %zu KiB mapped once\n", n, mapped >> 10);
	return 0;
}

static void ave_mctf_pool_zero(struct ave_buf *b, unsigned int count)
{
	for (unsigned int i = 0; i < count; i++)
		if (b[i].cpu)
			memset(b[i].cpu, 0, b[i].alloc);
}

/*
 * An MCTF session: fixed 1080p NV12 on the selector-2 carriers. Its DMA
 * memory is the device's MCTF pool, lent to one session at a time and
 * zeroed for each: the same buffers at the same addresses for every
 * session and every firmware boot, never unmapped while the driver is
 * bound. A late or stale firmware or engine write after a session (rev 7
 * and 8 on the Neo corrupted kernel memory after one) can then only reach
 * memory this driver still owns.
 */
int ave_sess_mctf_init(struct ave_ctx *ctx, struct ave_session *sess)
{
	struct ave_dev *ave = ctx->ave;
	const struct ave_mctf_layout *l = ave_mctf_qualified(ave->text_crc);
	struct ave_params *p = &sess->p;
	int ret = 0;

	if (!l)
		return -EOPNOTSUPP;
	if (l->n_surfaces > AVE_MCTF_BUFS || l->slots > AVE_MAX_SLOTS ||
	    l->slots > AVE_MCTF_OUT_BUFS || l->inputs > AVE_MCTF_IN_BUFS)
		return -EINVAL;
	*p = (struct ave_params){
		.codec = AVE_CODEC_HEVC,	/* the selector-2 carriers */
		.width = AVE_MCTF_WIDTH,
		.height = AVE_MCTF_HEIGHT,
		.cw = AVE_MCTF_WIDTH,
		.ch = ALIGN(AVE_MCTF_HEIGHT, 16),
		.stride = ctx->src_fmt.plane_fmt[0].bytesperline,
		.fps_num = 30,
		.fps_den = 1,
		.fps_int = 30,
		.slots = l->slots,
	};
	ret = ave_cmp420_geom(&sess->mctf_geom, AVE_MCTF_WIDTH, AVE_MCTF_HEIGHT);
	if (ret || sess->mctf_geom.y_meta != l->form.y_hdr ||
	    sess->mctf_geom.c != l->form.c ||
	    sess->mctf_geom.c_meta != l->form.c_hdr ||
	    sess->mctf_geom.bytes != l->form.bytes) {
		dev_err(ave->dev, "MCTF picture surface is not the compressed 4:2:0 form\n");
		return -EINVAL;
	}
	sess->mctf = l;
	sess->unit = l->unit;
	sess->arg1 = l->arg1;
	sess->frame_arg0 = l->frame_arg0;
	return 0;
}

static void ave_sess_log_map(struct ave_dev *ave, struct ave_session *sess);

/*
 * Lend the pool to @ctx's MCTF session. Called once the firmware runs, so
 * a session quarantined with the pool was already given back by the reap
 * that the restart's power-loss proof allows. Caller holds hw_lock.
 */
int ave_sess_mctf_borrow(struct ave_ctx *ctx)
{
	struct ave_dev *ave = ctx->ave;
	struct ave_session *sess = ctx->sess;
	const struct ave_mctf_layout *l = sess->mctf;
	int ret;

	lockdep_assert_held(&ave->hw_lock);
	if (!l || sess->mctf_borrowed)
		return 0;
	if (test_and_set_bit(AVE_MCTF_POOL_LENT, &ave->mctf_pool_flags)) {
		dev_err(ave->dev,
			"MCTF memory is held by a stopped session until the coprocessor loses power\n");
		return -EBUSY;
	}
	if (test_bit(AVE_MCTF_POOL_READY, &ave->mctf_pool_flags)) {
		ave_mctf_pool_check(ave, "at next start");
		ave->mctf_pool_crc_valid = false;
		ave_mctf_pool_zero(ave->mctf_pool, AVE_MCTF_BUFS);
		ave_mctf_pool_zero(ave->mctf_pool_in, AVE_MCTF_IN_BUFS);
		ave_mctf_pool_zero(ave->mctf_pool_out, AVE_MCTF_OUT_BUFS);
	} else {
		ret = ave_mctf_pool_fill(ave, l);
		if (ret) {
			clear_bit(AVE_MCTF_POOL_LENT, &ave->mctf_pool_flags);
			return ret;
		}
	}
	sess->mctf_borrowed = true;	/* from here ave_sess_free_bufs() returns it */
	memcpy(sess->mctf_buf, ave->mctf_pool, sizeof(sess->mctf_buf));
	memcpy(sess->mctf_in, ave->mctf_pool_in, sizeof(sess->mctf_in));
	memcpy(sess->mctf_out, ave->mctf_pool_out, sizeof(sess->mctf_out));
	for (unsigned int i = 0; i < l->n_surfaces; i++)
		sess->mctf_iova[i] = sess->mctf_buf[i].dma;
	dev_dbg(ave->dev, "MCTF session on the device pool\n");
	ave_sess_log_map(ave, sess);
	return 0;
}

static void ave_sess_free_bufs(struct ave_dev *ave, struct ave_session *sess)
{
	ave_mctf_pool_return(ave, sess);
	ave_free(ave, &sess->hdr);
	ave_free(ave, &sess->client_mem);
	ave_free(ave, &sess->param_sets);
	for (unsigned int i = 0; i < AVE_MAX_REFS; i++) {
		ave_free(ave, &sess->ref_a[i]);
		ave_free(ave, &sess->ref_b[i]);
		ave_free(ave, &sess->ref_c[i]);
		ave_free(ave, &sess->ref_e[i]);
		ave_free(ave, &sess->ref_f[i]);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(sess->ref_d); i++)
		ave_free(ave, &sess->ref_d[i]);
	ave_free(ave, &sess->mb);
	for (unsigned int i = 0; i < 2; i++)
		ave_free(ave, &sess->mb_extra[i]);
	ave_free(ave, &sess->lrs_neighbor_mv);
	for (unsigned int set = 0; set < AVE_NEIGHBOUR_SETS; set++) {
		ave_free(ave, &sess->row_a[set]);
		ave_free(ave, &sess->row_b[set]);
		ave_free(ave, &sess->fixed[set]);
		ave_free(ave, &sess->neighbour_fw[set]);
	}
	for (unsigned int set = 0; set < AVE_ENTROPY_SETS; set++)
		for (unsigned int i = 0; i < AVE_TILE_BUFS; i++) {
			ave_free(ave, &sess->tile[set][i]);
			ave_free(ave, &sess->tile_aux[set][i]);
		}
	for (unsigned int i = 0; i < 2; i++)
		ave_free(ave, &sess->hevc_extra[i]);
	for (unsigned int i = 0; i < 2; i++)
		ave_free(ave, &sess->hevc_transcoded[i]);
	for (unsigned int i = 0; i < AVE_MCTF_BUFS; i++)
		ave_free(ave, &sess->mctf_buf[i]);
	for (unsigned int i = 0; i < AVE_MCTF_IN_BUFS; i++)
		ave_free(ave, &sess->mctf_in[i]);
	for (unsigned int i = 0; i < AVE_MCTF_OUT_BUFS; i++)
		ave_free(ave, &sess->mctf_out[i]);
	for (unsigned int s = 0; s < AVE_MAX_SLOTS; s++) {
		ave_free(ave, &sess->slot[s].coded);
		ave_free(ave, &sess->slot[s].meta);
		ave_free(ave, &sess->slot[s].aux);
		ave_free(ave, &sess->slot[s].extra);
		ave_free(ave, &sess->slot[s].bounce);
		for (unsigned int i = 0; i < ARRAY_SIZE(sess->slot[s].input_mem); i++) {
			ave_vb2_put(sess->slot[s].input_mem[i]);
			sess->slot[s].input_mem[i] = NULL;
		}
		ave_vb2_put(sess->slot[s].output_mem);
		sess->slot[s].output_mem = NULL;
	}
	kfree(sess->codec_state);
	sess->codec_state = NULL;
	sess->codec_state_bytes = 0;
}

static void ave_note_copy(struct ave_ctx *ctx, u32 stride, const char *how)
{
	if (ctx->sess->copy_noted)
		return;
	ctx->sess->copy_noted = true;
	dev_dbg(ctx->ave->dev, "input has a %u byte stride; moving lines to %u %s\n", stride,
		ctx->sess->p.stride, how);
}

/*
 * The input picture for @slot, as a DART address. The encoder reads NV12 (P010)
 * with the 64-byte aligned stride S_FMT reported and chroma right after
 * height luma lines. Some clients (ffmpeg's v4l2m2m encoder) fill the
 * buffer with their own, smaller line size instead, which shows in the
 * payload size; such frames are copied to a per-slot buffer in the
 * encoder's layout.
 *
 * The encoder reads a whole coded frame (p->ch lines, the size S_FMT
 * reports) from the address it is given, so every address handed out here
 * has that much memory behind it.
 */
int ave_sess_input(struct ave_ctx *ctx, unsigned int slot, struct vb2_v4l2_buffer *src,
		   dma_addr_t *y, dma_addr_t *uv)
{
	struct ave_session *sess = ctx->sess;
	const struct ave_params *p = &sess->p;
	struct vb2_buffer *vb = &src->vb2_buf;
	u32 off = vb->planes[0].data_offset;
	u32 used = vb2_get_plane_payload(vb, 0) - min(off, vb2_get_plane_payload(vb, 0));
	u32 crows = DIV_ROUND_UP(p->height, 2), rows = p->height + crows;
	u32 width = ALIGN(p->width, 2) * p->sample_bytes, stride;
	size_t frame = (size_t)p->stride * p->ch * 3 / 2;
	struct ave_buf *b = &sess->slot[slot].bounce;
	const u8 *from;
	u8 *to;
	int ret;

	if (vb->num_planes == 2) {
		u32 off_uv = vb->planes[1].data_offset;
		u32 uv_stride = p->uv_stride ?: p->stride;
		size_t y_bytes = (size_t)p->stride * p->ch;
		size_t uv_bytes = (size_t)uv_stride * (p->ch / 2);

		if ((size_t)off + y_bytes > vb2_plane_size(vb, 0)) {
			dev_err_ratelimited(ctx->ave->dev,
					    "OUTPUT Y plane has no %zu byte frame after offset %u\n",
					    y_bytes, off);
			return -EINVAL;
		}
		if ((size_t)off_uv + uv_bytes > vb2_plane_size(vb, 1)) {
			dev_err_ratelimited(ctx->ave->dev,
					    "OUTPUT UV plane has no %zu byte frame after offset %u\n",
					    uv_bytes, off_uv);
			return -EINVAL;
		}
		*y = vb2_dma_contig_plane_dma_addr(vb, 0) + off;
		*uv = vb2_dma_contig_plane_dma_addr(vb, 1) + off_uv;
		if (!IS_ALIGNED(*y, 64)) {
			dev_err(ctx->ave->dev, "OUTPUT Y plane at %pad is not 64-byte aligned\n",
				y);
			return -EINVAL;
		}
		if (!IS_ALIGNED(*uv, 64)) {
			dev_err(ctx->ave->dev, "OUTPUT UV plane at %pad is not 64-byte aligned\n",
				uv);
			return -EINVAL;
		}
		return 0;
	}

	*y = vb2_dma_contig_plane_dma_addr(vb, 0) + off;
	if (!used || used >= p->stride * rows || used % rows || used / rows < width) {
		if ((size_t)off + frame > vb2_plane_size(vb, 0)) {
			dev_err_ratelimited(ctx->ave->dev,
					    "OUTPUT plane has no %zu byte frame after offset %u\n",
					    frame, off);
			return -EINVAL;
		}
		if (IS_ALIGNED(*y, 64)) {
			*uv = *y + (u64)p->stride * p->height;
			return 0;
		}
		dev_err(ctx->ave->dev, "OUTPUT plane at %pad is not 64-byte aligned\n", y);
		return -EINVAL;
	}
	stride = used / rows;

	from = vb2_plane_vaddr(vb, 0);
	if (!from) {
		dev_err(ctx->ave->dev, "cannot map an OUTPUT buffer to copy its %u byte stride\n",
			stride);
		return -EFAULT;
	}
	from += off;

	/*
	 * Buffers the driver allocated (MMAP) are large enough for the
	 * encoder's layout: spread the lines out in place, last line first,
	 * so no extra DMA space is needed. Imported buffers may be shared
	 * with other users and get a copy instead, and so does a buffer whose
	 * data_offset leaves the picture off the encoder's 64-byte alignment.
	 */
	if (vb->memory == VB2_MEMORY_MMAP && IS_ALIGNED(*y, 64) &&
	    vb2_plane_size(vb, 0) >= (size_t)off + frame) {
		to = (u8 *)from;
		for (u32 row = rows; row-- > 0;)
			memmove(to + row * p->stride, from + row * stride, width);
		ave_note_copy(ctx, stride, "in place");
		*uv = *y + (u64)p->stride * p->height;
		return 0;
	}

	ret = ave_alloc(ctx->ave, b, frame, 0);
	if (ret) {
		dev_err(ctx->ave->dev, "no room to copy %u byte stride input\n", stride);
		return ret;
	}
	to = b->cpu;
	for (u32 row = 0; row < rows; row++)
		memcpy(to + row * p->stride, from + row * stride, width);
	ave_note_copy(ctx, stride, "to a copy");
	*y = b->dma;
	*uv = b->dma + (u64)p->stride * p->height;
	return 0;
}

/* Debug map of the session buffers, to match DART faults to a buffer. */
static void ave_log_buf(struct ave_dev *ave, const char *name, int i, const struct ave_buf *b)
{
	if (b->cpu)
		dev_dbg(ave->dev, "buf %s%d %pad +%#zx (mapped %#zx)\n", name, i, &b->dma,
			b->size, b->alloc);
}

static void ave_sess_log_map(struct ave_dev *ave, struct ave_session *sess)
{
	ave_log_buf(ave, "hdr", 0, &sess->hdr);
	ave_log_buf(ave, "client_mem", 0, &sess->client_mem);
	ave_log_buf(ave, "param_sets", 0, &sess->param_sets);
	ave_log_buf(ave, "mb", 0, &sess->mb);
	for (int set = 0; set < AVE_NEIGHBOUR_SETS; set++) {
		ave_log_buf(ave, "row_a", set, &sess->row_a[set]);
		ave_log_buf(ave, "row_b", set, &sess->row_b[set]);
		ave_log_buf(ave, "fixed", set, &sess->fixed[set]);
		ave_log_buf(ave, "neighbour_fw", set, &sess->neighbour_fw[set]);
	}
	for (int i = 0; i < 2; i++)
		ave_log_buf(ave, "hevc_extra", i, &sess->hevc_extra[i]);
	for (int i = 0; i < AVE_MAX_REFS; i++) {
		ave_log_buf(ave, "ref_a", i, &sess->ref_a[i]);
		ave_log_buf(ave, "ref_b", i, &sess->ref_b[i]);
		ave_log_buf(ave, "ref_c", i, &sess->ref_c[i]);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(sess->ref_d); i++)
		ave_log_buf(ave, "ref_d", i, &sess->ref_d[i]);
	for (int set = 0; set < AVE_ENTROPY_SETS; set++)
		for (int i = 0; i < AVE_TILE_BUFS; i++) {
			ave_log_buf(ave, "tile", set * AVE_TILE_BUFS + i,
				    &sess->tile[set][i]);
			ave_log_buf(ave, "tile_aux", set * AVE_TILE_BUFS + i,
				    &sess->tile_aux[set][i]);
		}
	for (int i = 0; i < AVE_MCTF_BUFS; i++)
		ave_log_buf(ave, "mctf", i, &sess->mctf_buf[i]);
	for (int i = 0; i < AVE_MAX_SLOTS; i++) {
		ave_log_buf(ave, "coded", i, &sess->slot[i].coded);
		ave_log_buf(ave, "meta", i, &sess->slot[i].meta);
		ave_log_buf(ave, "aux", i, &sess->slot[i].aux);
	}
}

/* Work out the parameters and allocate the buffers; no firmware access. */
struct ave_session *ave_sess_create(struct ave_ctx *ctx)
{
	struct ave_session *sess;
	int ret;

	sess = kzalloc_obj(*sess);
	if (!sess)
		return ERR_PTR(-ENOMEM);
	if (ctx->mctf) {
		ret = ave_sess_mctf_init(ctx, sess);
	} else {
		ret = ave_sess_params(ctx, &sess->p);
		if (!ret)
			ret = ave_sess_alloc(ctx->ave, sess);
	}
	if (ret) {
		ave_sess_free_bufs(ctx->ave, sess);
		kfree(sess);
		return ERR_PTR(ret);
	}
	for (unsigned int s = 0; s < sess->p.slots; s++)
		ave_sess_prepare_slot(sess, s);
	ave_sess_log_map(ctx->ave, sess);
	dev_dbg(ctx->ave->dev, "session %ux%u codec %u profile %u level %u, %u slots, %u refs\n",
		sess->p.width, sess->p.height, sess->p.codec, sess->p.profile, sess->p.level,
		sess->p.slots, sess->p.refs);
	dev_dbg(ctx->ave->dev, "rate control mode %u, %u bit/s, limit %u bytes/s, gop %u, %u/%u fps\n",
		sess->p.rc_mode, sess->p.bitrate, sess->p.limit_bytes, sess->p.gop,
		sess->p.fps_num, sess->p.fps_den);
	return sess;
}

/*
 * Nothing the firmware was given is freed or unmapped before the coprocessor
 * is proved to have lost power. A session the firmware saw (Start sent) is
 * quarantined with all its buffers and its pinned vb2 inputs, whether its
 * Close was answered or not: a confirmed Close and a Halt (only a settle
 * delay on 9003) do not prove the engines stopped, and on the Neo freeing
 * after them corrupted memory. ave_sess_reap() frees it once the restart or
 * recovery path has seen the reset witness. A session the firmware never
 * saw is freed now, unless the DMA domain stopped being strict, when even
 * that waits. An MCTF session's DMA memory is the device pool, which is
 * only handed back, never freed.
 */
static bool ave_sess_domain_unsafe(struct ave_dev *ave)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(ave->dev);

	return domain && !ave_domain_type_safe(domain->type);
}

void ave_sess_destroy(struct ave_ctx *ctx)
{
	struct ave_dev *ave = ctx->ave;
	struct ave_session *sess = ctx->sess;

	if (!sess)
		return;
	mutex_lock(&ave->hw_lock);
	if (sess->handed || ave_sess_domain_unsafe(ave)) {
		if (!sess->handed)
			dev_err(ave->dev, "DMA domain is no longer strict; keeping session memory\n");
		/* From here nothing may write the pool; the reap checks it. */
		if (sess->mctf_borrowed && test_bit(AVE_MCTF_POOL_READY, &ave->mctf_pool_flags)) {
			ave->mctf_pool_crc = ave_mctf_pool_crc(ave);
			ave->mctf_pool_crc_valid = true;
		}
		if (!sess->mctf_borrowed)
			ave->failed_count++;
		sess->failed_next = ave->failed_sessions;
		WRITE_ONCE(ave->failed_sessions, sess);
	} else {
		ave_sess_free_bufs(ave, sess);
		kfree(sess);
	}
	ctx->sess = NULL;
	mutex_unlock(&ave->hw_lock);
}

/*
 * Caller holds hw_lock, has verified that the coprocessor lost power, and
 * holds a runtime PM reference (the DART is powered). The pages go back
 * with the device in reset; the DART TLB is then flushed so no stale
 * translation of them survives into the next firmware boot.
 */
void ave_sess_reap(struct ave_dev *ave)
{
	struct iommu_domain *domain;
	struct ave_session *sess;
	bool freed = false;

	lockdep_assert_held(&ave->hw_lock);
	if (ave->failed_sessions && ave->witness_unusable) {
		dev_warn_once(ave->dev, "no reset proof; keeping stopped sessions' memory\n");
		return;
	}
	if (ave->failed_sessions && ave_sess_domain_unsafe(ave)) {
		dev_err(ave->dev, "DMA domain is no longer strict; keeping stopped sessions' memory\n");
		return;
	}
	while ((sess = ave->failed_sessions)) {
		WRITE_ONCE(ave->failed_sessions, sess->failed_next);
		ave_sess_free_bufs(ave, sess);
		kfree(sess);
		freed = true;
	}
	ave->failed_count = 0;
	domain = freed ? iommu_get_domain_for_dev(ave->dev) : NULL;
	if (domain)
		iommu_flush_iotlb_all(domain);
}

int ave_sess_free_slot(struct ave_session *sess)
{
	for (unsigned int s = 0; s < sess->p.slots; s++)
		if (!sess->slot[s].busy && !sess->slot[s].done)
			return s;
	return -EBUSY;
}

/*
 * The buffer an HEVC slot's slice header comes back in. 26A428 slots have no
 * slice-header buffer: that layout's Process command carries only the slot's
 * 16 KiB buffer.
 */
static struct ave_buf *ave_slot_shdr(struct ave_slot *s)
{
	return s->extra.cpu ? &s->extra : &s->aux;
}

/*
 * Clear what the firmware reports through, so a stale value is never taken
 * for a new one: the whole metadata buffer and the first slice header.
 */
void ave_sess_prepare_slot(struct ave_session *sess, unsigned int slot)
{
	struct ave_slot *s = &sess->slot[slot];
	struct ave_buf *shdr = ave_slot_shdr(s);

	if (s->meta.cpu)
		memset(s->meta.cpu, 0, s->meta.size);
	if (sess->p.codec == AVE_CODEC_HEVC && shdr->cpu)
		memset(shdr->cpu, 0, min_t(size_t, shdr->size, AVE_SHDR_ENTRY_BYTES));
}

/* Route one ABI-decoded frame reply to its session and output slot. */
void ave_sess_reply(struct ave_dev *ave, const struct ave_reply *reply)
{
	u64 client = reply->client;
	u32 subtype = reply->subtype;
	u32 slot = subtype - ave->layout->process_subtype;
	struct ave_session *sess = NULL;
	struct ave_ctx *ctx = NULL;
	struct ave_slot *s;

	for (unsigned int i = 0; i < AVE_MAX_SESSIONS; i++)
		if (ave->sessions[i] && ave->sessions[i]->sess &&
		    ave->sessions[i]->sess->client == client)
			ctx = ave->sessions[i];
	if (ctx)
		sess = ctx->sess;
	if (!sess ||
	    reply->bytes <
		    (ave->layout->abi->transport->boot_config ? 0x50 : 0x48) ||
	    slot >= sess->p.slots || slot >= AVE_MAX_SLOTS ||
	    !sess->slot[slot].busy) {
		dev_warn(ave->dev,
			 "stray frame reply (client %llu subtype %#x len %u)\n",
			 client, subtype, reply->bytes);
		return;
	}
	s = &sess->slot[slot];
	if (ave->variant && ave->variant->strict_reply &&
	    (reply->status ||
	     !ave_slot_reply_fresh(s->issue_gen, s->drained_gen))) {
		dev_err(ave->dev,
			"refusing frame reply in slot %u: status %#x gen %llu/%llu\n",
			slot, reply->status,
			(unsigned long long)s->issue_gen,
			(unsigned long long)s->drained_gen);
		return;
	}
	if (sess->done_count >= AVE_MAX_SLOTS) {
		dev_warn(ave->dev,
			 "dropping frame reply in slot %u: done FIFO full (%u)\n",
			 slot, sess->done_count);
		return;
	}
	sess->answer_time = max(sess->answer_time, jiffies - sess->progress);
	sess->progress = jiffies;
	s->status = reply->status;
	if (apple_ave_dma_fault_sync(ave->dma_faults) != s->dma_faults) {
		s->dma_faulted = true;
		dev_dbg(ctx->ave->dev, "frame in slot %u: auxiliary DMA fault\n",
			slot);
	}
	if (s->status)
		dev_dbg(ctx->ave->dev, "frame in slot %u: status %#x\n", slot,
			s->status);
	s->busy = false;
	s->done = true;
	if (sess->busy)
		sess->busy--;
	ave_usage_frame_done(&ave->usage);
	sess->done_fifo[(sess->done_head + sess->done_count) % AVE_MAX_SLOTS] =
		slot;
	sess->done_count++;
	atomic_inc(&ctx->ready);
}

/*
 * Copy Annex B data from @src to @dst until the data ends: NAL units never
 * hold three zero bytes in a row, and the buffer was cleared before the
 * firmware wrote it, so a run of @zero_run zero bytes marks the end.
 * Returns the length or -ENOSPC.
 */
static ssize_t ave_copy_annexb(u8 *dst, size_t room, const u8 *src, size_t cap,
			       unsigned int zero_run)
{
	size_t pos = 0, end = 0;
	unsigned int zeros = 0;

	while (pos < cap) {
		size_t chunk = min3((size_t)SZ_16K, cap - pos, room - pos);

		if (!chunk)
			return -ENOSPC;
		memcpy(dst + pos, src + pos, chunk);
		for (size_t i = pos; i < pos + chunk; i++) {
			if (dst[i]) {
				end = i + 1;
				zeros = 0;
			} else if (end && ++zeros >= zero_run) {
				return end;
			}
		}
		pos += chunk;
	}
	return end;
}

static bool ave_starts_annexb(const u8 *p, size_t len)
{
	return (len >= 3 && !p[0] && !p[1] && p[2] == 1) ||
	       (len >= 4 && !p[0] && !p[1] && !p[2] && p[3] == 1);
}

/*
 * Slice type of the first slice of an access unit, for the CAPTURE buffer's
 * B/P flag: the firmware reorders B-frames itself, so the driver learns a
 * picture's type from its bitstream. Only the first few bytes after the NAL
 * header are read (emulation-prevention bytes removed); anything unexpected
 * gives "not B".
 */
struct ave_rbsp {
	u8 b[24];
	unsigned int n, pos; /* bytes in b; next bit */
};

static void ave_rbsp_init(struct ave_rbsp *r, const u8 *p, size_t len)
{
	unsigned int zeros = 0;

	r->n = 0;
	r->pos = 0;
	for (size_t i = 0; i < len && r->n < sizeof(r->b); i++) {
		if (zeros >= 2 && p[i] == 3) {
			zeros = 0;
			continue;
		}
		zeros = p[i] ? 0 : zeros + 1;
		r->b[r->n++] = p[i];
	}
}

static int ave_rbsp_bit(struct ave_rbsp *r)
{
	int bit;

	if (r->pos >= r->n * 8)
		return -1;
	bit = (r->b[r->pos / 8] >> (7 - r->pos % 8)) & 1;
	r->pos++;
	return bit;
}

/* ue(v), or -1 past the bytes read or above 31 leading zeros. */
static s64 ave_rbsp_ue(struct ave_rbsp *r)
{
	unsigned int zeros = 0;
	u64 v = 0;
	int bit;

	while ((bit = ave_rbsp_bit(r)) == 0)
		if (++zeros > 31)
			return -1;
	if (bit < 0)
		return -1;
	for (unsigned int i = 0; i < zeros; i++) {
		bit = ave_rbsp_bit(r);
		if (bit < 0)
			return -1;
		v = v << 1 | bit;
	}
	return (s64)((1ULL << zeros) - 1 + v);
}

/* HEVC PPS: num_extra_slice_header_bits, needed to reach slice_type. */
static int ave_hevc_pps_extra_bits(const u8 *nal, size_t len)
{
	struct ave_rbsp r;
	int v = 0;

	ave_rbsp_init(&r, nal + 2, len - 2);
	if (ave_rbsp_ue(&r) < 0 || ave_rbsp_ue(&r) < 0) /* pps id, sps id */
		return -1;
	if (ave_rbsp_bit(&r) < 0 || ave_rbsp_bit(&r) < 0) /* dependent slices, output flag */
		return -1;
	for (unsigned int i = 0; i < 3; i++) {
		int bit = ave_rbsp_bit(&r);

		if (bit < 0)
			return -1;
		v = v << 1 | bit;
	}
	return v;
}

static bool ave_slice_is_b(const u8 *nal, size_t len, bool hevc, u8 extra_bits)
{
	u32 nal_type = (nal[0] >> 1) & 0x3f;
	struct ave_rbsp r;
	s64 type;

	if (!hevc) {
		ave_rbsp_init(&r, nal + 1, len - 1);
		if (ave_rbsp_ue(&r) < 0) /* first_mb_in_slice */
			return false;
		type = ave_rbsp_ue(&r);
		return type == 1 || type == 6; /* B, B (all slices) */
	}

	ave_rbsp_init(&r, nal + 2, len - 2);
	if (ave_rbsp_bit(&r) != 1) /* first_slice_segment_in_pic_flag */
		return false;
	if (nal_type >= 16 && nal_type <= 23 && ave_rbsp_bit(&r) < 0)
		return false;
	if (ave_rbsp_ue(&r) < 0) /* slice_pic_parameter_set_id */
		return false;
	for (unsigned int i = 0; i < extra_bits; i++)
		if (ave_rbsp_bit(&r) < 0)
			return false;
	type = ave_rbsp_ue(&r);
	return type == 0; /* HEVC: 0 = B, 1 = P, 2 = I */
}

/* Whether the access unit's first slice is a B slice; learns the PPS bits. */
static bool ave_au_is_b(const u8 *p, size_t len, bool hevc, u8 *extra_bits)
{
	for (size_t i = 0; i + 3 < len; i++) {
		const u8 *nal;
		size_t room;
		u32 type;

		if (p[i] || p[i + 1] || p[i + 2] != 1)
			continue;
		nal = p + i + 3;
		room = len - i - 3;
		if (room < (hevc ? 3 : 2))
			break;
		type = hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
		if (hevc && type == 34) {
			int bits = ave_hevc_pps_extra_bits(nal, room);

			if (bits >= 0)
				*extra_bits = bits;
		} else if (hevc ? type <= 21 : type == 1 || type == 5) {
			return ave_slice_is_b(nal, room, hevc, *extra_bits);
		}
		i += 2;
	}
	return false;
}

/*
 * Whether a coded access unit is a B picture. Key frames are scanned too:
 * they carry the parameter sets, and the PPS's extra slice header bits are
 * needed for every later B/P decision.
 */
bool ave_au_bframe(const u8 *p, size_t len, bool hevc, bool key, u8 *extra_bits)
{
	bool b = ave_au_is_b(p, len, hevc, extra_bits);

	return !key && b;
}

/* NAL unit types in an Annex B buffer: key frame, parameter sets, filler? */
static void ave_scan_nals(const u8 *p, size_t len, bool hevc, bool *key, bool *params,
			  bool *filler)
{
	for (size_t i = 0; i + 3 < len; i++) {
		u32 type;

		if (p[i] || p[i + 1] || p[i + 2] != 1)
			continue;
		type = hevc ? (p[i + 3] >> 1) & 0x3f : p[i + 3] & 0x1f;
		if (hevc) {
			*key |= type >= 16 && type <= 21;
			*params |= type >= 32 && type <= 34;
			*filler |= type == AVE_HEVC_NAL_FILLER;
		} else {
			*key |= type == 5;
			*params |= type == 7;
			*filler |= type == AVE_H264_NAL_FILLER;
		}
		i += 2;
	}
}

static bool ave_h264_high_profile(u8 profile_idc)
{
	switch (profile_idc) {
	case 44:
	case 83:
	case 86:
	case 100:
	case 110:
	case 118:
	case 122:
	case 128:
	case 134:
	case 135:
	case 138:
	case 139:
	case 244:
		return true;
	default:
		return false;
	}
}

/*
 * Check that @nal begins with a syntactically valid H.264 SPS (ITU-T H.264
 * 7.3.1, 7.3.2.1.1, Table A-1). Metadata buffers also hold tables of 32-bit
 * counters where a value like 0x0701 after two zero bytes looks like a start
 * code and NAL type 7.
 */
static bool ave_valid_h264_sps(const u8 *nal, size_t len)
{
	struct ave_rbsp r;
	bool high;
	s64 v;

	if (len < 5)
		return false;
	/* forbidden_zero_bit == 0, nal_ref_idc != 0, nal_unit_type == 7 */
	if ((nal[0] & 0x9f) != 7 || !(nal[0] & 0x60))
		return false;
	high = ave_h264_high_profile(nal[1]);
	if (!high && nal[1] != 66 && nal[1] != 77 && nal[1] != 88)
		return false;
	/* reserved_zero_2bits in constraint_set_flags */
	if (nal[2] & 0x03)
		return false;
	/* level_idc: Table A-1 (1b / 1.0 .. 6.2) */
	if (nal[3] < 9 || nal[3] > 62)
		return false;

	ave_rbsp_init(&r, nal + 4, len - 4);
	v = ave_rbsp_ue(&r); /* seq_parameter_set_id */
	if (v < 0 || v > 31)
		return false;
	if (high) {
		v = ave_rbsp_ue(&r); /* chroma_format_idc */
		if (v < 0 || v > 3)
			return false;
		if (v == 3 && ave_rbsp_bit(&r) < 0) /* separate_colour_plane */
			return false;
		v = ave_rbsp_ue(&r); /* bit_depth_luma_minus8 */
		if (v < 0 || v > 6)
			return false;
		v = ave_rbsp_ue(&r); /* bit_depth_chroma_minus8 */
		if (v < 0 || v > 6)
			return false;
		if (ave_rbsp_bit(&r) < 0) /* qpprime_y_zero_transform_bypass */
			return false;
		v = ave_rbsp_bit(&r); /* seq_scaling_matrix_present_flag */
		if (v < 0)
			return false;
		if (v)
			return true;
	}
	v = ave_rbsp_ue(&r); /* log2_max_frame_num_minus4 */
	if (v < 0 || v > 12)
		return false;
	v = ave_rbsp_ue(&r); /* pic_order_cnt_type */
	if (v < 0 || v > 2)
		return false;
	if (v == 0) {
		v = ave_rbsp_ue(&r); /* log2_max_pic_order_cnt_lsb_minus4 */
		if (v < 0 || v > 12)
			return false;
	}
	return true;
}

/*
 * Check that @nal begins with a syntactically valid HEVC VPS (ITU-T H.265
 * 7.3.1.2, 7.3.2.1, 7.4.2.2, 7.4.3.1).
 */
static bool ave_valid_hevc_vps(const u8 *nal, size_t len)
{
	struct ave_rbsp r;

	/*
	 * 2-byte NAL header (forbidden_zero_bit == 0, type == 32,
	 * nuh_layer_id == 0, nuh_temporal_id_plus1 == 1) plus at least the
	 * 4-byte fixed VPS header and 12-byte general profile_tier_level.
	 */
	if (len < 18 || nal[0] != 0x40 || nal[1] != 0x01)
		return false;
	ave_rbsp_init(&r, nal + 2, len - 2);
	if (r.n < 16)
		return false;
	/* vps_max_sub_layers_minus1 (0..6) */
	if (((r.b[1] >> 1) & 0x7) > 6)
		return false;
	/* vps_reserved_0xffff_16bits */
	if (r.b[2] != 0xff || r.b[3] != 0xff)
		return false;
	/* general_profile_space must be 0, profile_idc or compat flags set */
	if (r.b[4] & 0xc0)
		return false;
	return (r.b[4] & 0x1f) || r.b[5] || r.b[6] || r.b[7] || r.b[8];
}

static bool ave_valid_param_nal(const u8 *nal, size_t len, bool hevc)
{
	return hevc ? ave_valid_hevc_vps(nal, len) : ave_valid_h264_sps(nal, len);
}

/*
 * H.264 SPS VUI zero-reordering rewriter (ITU-T H.264 7.3.2.1.1, Annex E).
 *
 * When B-frames are disabled on T8122 and similar layouts, the firmware emits
 * an H.264 SPS with pic_order_cnt_type == 0 and no VUI bitstream restriction.
 * Hardware decoders following H.264 E.2.1 then infer max_num_reorder_frames up
 * to the DPB size and hold pictures back until flush. Rewrite each H.264 SPS
 * in low-delay (reorder_off && !bframes) sessions to signal
 * bitstream_restriction_flag = 1 with max_num_reorder_frames = 0 while
 * preserving any existing VUI/HRD fields.
 */
#define AVE_SPS_RBSP_MAX	160
#define AVE_SPS_OUT_RBSP_MAX	176
#define AVE_SPS_OUT_NAL_MAX	256
#define AVE_H264_VUI_MV_DEFAULT	15

struct ave_sps_reader {
	u8 b[AVE_SPS_RBSP_MAX];
	size_t n;
	size_t pos;
};

struct ave_sps_writer {
	u8 b[AVE_SPS_OUT_RBSP_MAX];
	size_t bit_len;
};

static bool ave_sps_unescape(struct ave_sps_reader *r, const u8 *p, size_t len)
{
	unsigned int zeros = 0;

	r->n = 0;
	r->pos = 0;
	for (size_t i = 0; i < len; i++) {
		if (zeros >= 2) {
			if (p[i] < 3)
				return false;
			if (p[i] == 3) {
				if (i + 1 >= len || p[i + 1] > 3)
					return false;
				zeros = 0;
				continue;
			}
		}
		if (r->n >= sizeof(r->b))
			return false;
		zeros = p[i] ? 0 : zeros + 1;
		r->b[r->n++] = p[i];
	}
	return r->n >= 4;
}

static int ave_sps_bit(struct ave_sps_reader *r)
{
	int bit;

	if (r->pos >= r->n * 8)
		return -1;
	bit = (r->b[r->pos / 8] >> (7 - r->pos % 8)) & 1;
	r->pos++;
	return bit;
}

static s64 ave_sps_bits(struct ave_sps_reader *r, unsigned int count)
{
	u64 v = 0;

	for (unsigned int i = 0; i < count; i++) {
		int bit = ave_sps_bit(r);

		if (bit < 0)
			return -1;
		v = (v << 1) | bit;
	}
	return (s64)v;
}

static s64 ave_sps_ue(struct ave_sps_reader *r)
{
	unsigned int zeros = 0;
	u64 v = 0;
	int bit;

	while ((bit = ave_sps_bit(r)) == 0)
		if (++zeros > 31)
			return -1;
	if (bit < 0)
		return -1;
	for (unsigned int i = 0; i < zeros; i++) {
		bit = ave_sps_bit(r);
		if (bit < 0)
			return -1;
		v = (v << 1) | bit;
	}
	return (s64)((1ULL << zeros) - 1 + v);
}

static bool ave_sps_se(struct ave_sps_reader *r, s64 *out)
{
	s64 code = ave_sps_ue(r);

	if (code < 0)
		return false;
	if (out)
		*out = (code & 1) ? (code + 1) / 2 : -(code / 2);
	return true;
}

static bool ave_sps_skip_scaling_list(struct ave_sps_reader *r, unsigned int size)
{
	int last = 8, next = 8;

	for (unsigned int j = 0; j < size; j++) {
		if (next != 0) {
			s64 delta;

			if (!ave_sps_se(r, &delta))
				return false;
			next = (last + (int)delta + 256) & 0xff;
		}
		last = next ? next : last;
	}
	return true;
}

static bool ave_sps_skip_hrd(struct ave_sps_reader *r)
{
	s64 cpb_cnt = ave_sps_ue(r);

	if (cpb_cnt < 0 || cpb_cnt > 31)
		return false;
	if (ave_sps_bits(r, 8) < 0) /* bit_rate_scale, cpb_size_scale */
		return false;
	for (s64 i = 0; i <= cpb_cnt; i++) {
		if (ave_sps_ue(r) < 0 || ave_sps_ue(r) < 0 || ave_sps_bit(r) < 0)
			return false;
	}
	return ave_sps_bits(r, 20) >= 0; /* 4 x 5-bit delay/offset lengths */
}

static bool ave_sps_trailing_valid(struct ave_sps_reader *r)
{
	size_t total = r->n * 8;
	int bit;

	if (r->pos >= total || total - r->pos > 8)
		return false;
	bit = ave_sps_bit(r);
	if (bit != 1)
		return false;
	while (r->pos < total)
		if (ave_sps_bit(r) != 0)
			return false;
	return true;
}

static bool ave_sps_w_bit(struct ave_sps_writer *w, unsigned int bit)
{
	if (w->bit_len >= sizeof(w->b) * 8)
		return false;
	if (bit)
		w->b[w->bit_len / 8] |= 1U << (7 - w->bit_len % 8);
	w->bit_len++;
	return true;
}

static bool ave_sps_w_copy_bits(struct ave_sps_writer *w, const u8 *src,
				size_t nbits)
{
	for (size_t i = 0; i < nbits; i++) {
		unsigned int bit = (src[i / 8] >> (7 - i % 8)) & 1;

		if (!ave_sps_w_bit(w, bit))
			return false;
	}
	return true;
}

static bool ave_sps_w_ue(struct ave_sps_writer *w, u32 val)
{
	u32 code = val + 1;
	unsigned int k = fls(code) - 1;

	for (unsigned int i = 0; i < k; i++)
		if (!ave_sps_w_bit(w, 0))
			return false;
	for (int i = (int)k; i >= 0; i--)
		if (!ave_sps_w_bit(w, (code >> i) & 1))
			return false;
	return true;
}

static bool ave_sps_w_bitstream_restriction(struct ave_sps_writer *w,
					    u32 max_ref_frames)
{
	return ave_sps_w_bit(w, 1) && /* bitstream_restriction_flag */
	       ave_sps_w_bit(w, 1) && /* motion_vectors_over_pic_boundaries */
	       ave_sps_w_ue(w, 0) &&  /* max_bytes_per_pic_denom */
	       ave_sps_w_ue(w, 0) &&  /* max_bits_per_mb_denom */
	       ave_sps_w_ue(w, AVE_H264_VUI_MV_DEFAULT) &&
	       ave_sps_w_ue(w, AVE_H264_VUI_MV_DEFAULT) &&
	       ave_sps_w_ue(w, 0) &&  /* max_num_reorder_frames */
	       ave_sps_w_ue(w, max_ref_frames); /* max_dec_frame_buffering */
}

static bool ave_sps_w_trailing(struct ave_sps_writer *w)
{
	if (!ave_sps_w_bit(w, 1))
		return false;
	while (w->bit_len & 7)
		if (!ave_sps_w_bit(w, 0))
			return false;
	return true;
}

static size_t ave_sps_escape_nal(u8 *dst, size_t dst_cap, u8 nal_hdr,
				 const u8 *rbsp, size_t rbsp_len)
{
	unsigned int zeros = 0;
	size_t out = 0;

	if (!dst_cap)
		return 0;
	dst[out++] = nal_hdr;
	for (size_t i = 0; i < rbsp_len; i++) {
		if (zeros >= 2 && rbsp[i] <= 3) {
			if (out >= dst_cap)
				return 0;
			dst[out++] = 3;
			zeros = 0;
		}
		if (out >= dst_cap)
			return 0;
		dst[out++] = rbsp[i];
		zeros = rbsp[i] ? 0 : zeros + 1;
	}
	return out;
}

/*
 * Rewrite one H.264 SPS NAL unit (without start code) so VUI signals
 * max_num_reorder_frames = 0. Returns the rewritten NAL length, or 0 if no
 * rewrite is needed or the SPS could not be parsed safely.
 */
static size_t ave_h264_sps_zero_reorder(const u8 *nal, size_t nal_len,
					u8 *out_nal, size_t out_cap)
{
	struct ave_sps_reader r;
	struct ave_sps_writer w;
	size_t vui_pos, br_pos, reorder_pos;
	s64 profile_idc, v, poc_type, max_ref, orig_dec_buf;
	int bit, nal_hrd, vcl_hrd;

	if (nal_len < 5 || (nal[0] & 0x9f) != 7 || !(nal[0] & 0x60))
		return 0;
	if (!ave_sps_unescape(&r, nal + 1, nal_len - 1))
		return 0;

	profile_idc = ave_sps_bits(&r, 8);
	if (profile_idc < 0 ||
	    !(ave_h264_high_profile(profile_idc) || profile_idc == 66 ||
	      profile_idc == 77 || profile_idc == 88))
		return 0;
	v = ave_sps_bits(&r, 8); /* constraint_set_flags + reserved_zero_2bits */
	if (v < 0 || (v & 0x03))
		return 0;
	v = ave_sps_bits(&r, 8); /* level_idc */
	if (v < 9 || v > 62)
		return 0;

	v = ave_sps_ue(&r); /* seq_parameter_set_id */
	if (v < 0 || v > 31)
		return 0;
	if (ave_h264_high_profile(profile_idc)) {
		s64 chroma = ave_sps_ue(&r);

		if (chroma < 0 || chroma > 3)
			return 0;
		if (chroma == 3 && ave_sps_bit(&r) < 0)
			return 0;
		v = ave_sps_ue(&r); /* bit_depth_luma_minus8 */
		if (v < 0 || v > 6)
			return 0;
		v = ave_sps_ue(&r); /* bit_depth_chroma_minus8 */
		if (v < 0 || v > 6)
			return 0;
		if (ave_sps_bit(&r) < 0) /* qpprime_y_zero_transform_bypass */
			return 0;
		bit = ave_sps_bit(&r); /* seq_scaling_matrix_present_flag */
		if (bit < 0)
			return 0;
		if (bit) {
			unsigned int count = chroma != 3 ? 8 : 12;

			for (unsigned int i = 0; i < count; i++) {
				bit = ave_sps_bit(&r);
				if (bit < 0)
					return 0;
				if (bit && !ave_sps_skip_scaling_list(&r, i < 6 ? 16 : 64))
					return 0;
			}
		}
	}

	v = ave_sps_ue(&r); /* log2_max_frame_num_minus4 */
	if (v < 0 || v > 12)
		return 0;
	poc_type = ave_sps_ue(&r);
	if (poc_type < 0 || poc_type > 2)
		return 0;
	if (poc_type == 2)
		return 0; /* Annex E.2.1 already implies max_num_reorder_frames = 0 */
	if (poc_type == 0) {
		v = ave_sps_ue(&r); /* log2_max_pic_order_cnt_lsb_minus4 */
		if (v < 0 || v > 12)
			return 0;
	} else if (poc_type == 1) {
		s64 num_ref_poc;

		if (ave_sps_bit(&r) < 0 || !ave_sps_se(&r, NULL) || !ave_sps_se(&r, NULL))
			return 0;
		num_ref_poc = ave_sps_ue(&r);
		if (num_ref_poc < 0 || num_ref_poc > 255)
			return 0;
		for (s64 i = 0; i < num_ref_poc; i++)
			if (!ave_sps_se(&r, NULL))
				return 0;
	}

	max_ref = ave_sps_ue(&r); /* max_num_ref_frames */
	if (max_ref < 0 || max_ref > 16)
		return 0;
	if (ave_sps_bit(&r) < 0) /* gaps_in_frame_num_value_allowed_flag */
		return 0;
	if (ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0) /* width/height in MBs */
		return 0;
	bit = ave_sps_bit(&r); /* frame_mbs_only_flag */
	if (bit < 0)
		return 0;
	if (!bit && ave_sps_bit(&r) < 0) /* mb_adaptive_frame_field_flag */
		return 0;
	if (ave_sps_bit(&r) < 0) /* direct_8x8_inference_flag */
		return 0;
	bit = ave_sps_bit(&r); /* frame_cropping_flag */
	if (bit < 0)
		return 0;
	if (bit) {
		for (unsigned int i = 0; i < 4; i++)
			if (ave_sps_ue(&r) < 0)
				return 0;
	}

	vui_pos = r.pos;
	bit = ave_sps_bit(&r); /* vui_parameters_present_flag */
	if (bit < 0)
		return 0;

	memset(&w, 0, sizeof(w));
	if (!bit) {
		if (!ave_sps_trailing_valid(&r))
			return 0;
		if (!ave_sps_w_copy_bits(&w, r.b, vui_pos) ||
		    !ave_sps_w_bit(&w, 1)) /* vui_parameters_present_flag */
			return 0;
		/* 8 preceding VUI optional flags all 0; low_delay_hrd absent. */
		for (unsigned int i = 0; i < 8; i++)
			if (!ave_sps_w_bit(&w, 0))
				return 0;
		if (!ave_sps_w_bitstream_restriction(&w, (u32)max_ref) ||
		    !ave_sps_w_trailing(&w))
			return 0;
		return ave_sps_escape_nal(out_nal, out_cap, nal[0],
					  w.b, w.bit_len / 8);
	}

	/* Existing VUI: walk to bitstream_restriction_flag and keep all prior fields. */
	bit = ave_sps_bit(&r); /* aspect_ratio_info_present_flag */
	if (bit < 0)
		return 0;
	if (bit) {
		v = ave_sps_bits(&r, 8); /* aspect_ratio_idc */
		if (v < 0)
			return 0;
		if (v == 255 && ave_sps_bits(&r, 32) < 0) /* sar_width + sar_height */
			return 0;
	}
	bit = ave_sps_bit(&r); /* overscan_info_present_flag */
	if (bit < 0 || (bit && ave_sps_bit(&r) < 0))
		return 0;
	bit = ave_sps_bit(&r); /* video_signal_type_present_flag */
	if (bit < 0)
		return 0;
	if (bit) {
		if (ave_sps_bits(&r, 4) < 0) /* video_format + video_full_range_flag */
			return 0;
		bit = ave_sps_bit(&r); /* colour_description_present_flag */
		if (bit < 0 || (bit && ave_sps_bits(&r, 24) < 0))
			return 0;
	}
	bit = ave_sps_bit(&r); /* chroma_loc_info_present_flag */
	if (bit < 0 || (bit && (ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0)))
		return 0;
	bit = ave_sps_bit(&r); /* timing_info_present_flag */
	if (bit < 0)
		return 0;
	if (bit && (ave_sps_bits(&r, 32) < 0 || ave_sps_bits(&r, 32) < 0 ||
		    ave_sps_bit(&r) < 0))
		return 0;
	nal_hrd = ave_sps_bit(&r);
	if (nal_hrd < 0 || (nal_hrd && !ave_sps_skip_hrd(&r)))
		return 0;
	vcl_hrd = ave_sps_bit(&r);
	if (vcl_hrd < 0 || (vcl_hrd && !ave_sps_skip_hrd(&r)))
		return 0;
	if ((nal_hrd || vcl_hrd) && ave_sps_bit(&r) < 0) /* low_delay_hrd_flag */
		return 0;
	if (ave_sps_bit(&r) < 0) /* pic_struct_present_flag */
		return 0;

	br_pos = r.pos;
	bit = ave_sps_bit(&r); /* bitstream_restriction_flag */
	if (bit < 0)
		return 0;
	if (!bit) {
		if (!ave_sps_trailing_valid(&r))
			return 0;
		if (!ave_sps_w_copy_bits(&w, r.b, br_pos) ||
		    !ave_sps_w_bitstream_restriction(&w, (u32)max_ref) ||
		    !ave_sps_w_trailing(&w))
			return 0;
		return ave_sps_escape_nal(out_nal, out_cap, nal[0],
					  w.b, w.bit_len / 8);
	}

	/* Existing bitstream_restriction: preserve MV/denom fields, zero reorder. */
	if (ave_sps_bit(&r) < 0 || ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0 ||
	    ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0)
		return 0;
	reorder_pos = r.pos;
	v = ave_sps_ue(&r); /* max_num_reorder_frames */
	if (v < 0)
		return 0;
	orig_dec_buf = ave_sps_ue(&r); /* max_dec_frame_buffering */
	if (orig_dec_buf < 0 || orig_dec_buf > 16)
		return 0;
	if (!ave_sps_trailing_valid(&r))
		return 0;
	if (v == 0)
		return 0; /* already signals zero reordering */

	if (!ave_sps_w_copy_bits(&w, r.b, reorder_pos) ||
	    !ave_sps_w_ue(&w, 0) ||
	    !ave_sps_w_ue(&w, max_t(u32, (u32)orig_dec_buf, (u32)max_ref)) ||
	    !ave_sps_w_trailing(&w))
		return 0;
	return ave_sps_escape_nal(out_nal, out_cap, nal[0],
				  w.b, w.bit_len / 8);
}

/*
 * Patch every H.264 SPS NAL unit in an Annex B buffer in place so VUI signals
 * zero reordering, skipping any SPS whose growth would exceed @room.
 */
static void ave_h264_patch_sps_in_annexb(u8 *buf, size_t *len, size_t room)
{
	u8 new_nal[AVE_SPS_OUT_NAL_MAX];
	size_t i = 0;

	if (*len > room)
		return;

	while (i + 3 < *len) {
		size_t nal_start, next_sc, nal_end, old_len, new_len;

		if (buf[i] || buf[i + 1] || buf[i + 2] != 1) {
			i++;
			continue;
		}
		nal_start = i + 3;
		if (nal_start >= *len)
			break;
		next_sc = nal_start;
		while (next_sc + 2 < *len &&
		       (buf[next_sc] || buf[next_sc + 1] || buf[next_sc + 2] != 1))
			next_sc++;
		if (next_sc + 2 >= *len)
			next_sc = *len;
		nal_end = next_sc;
		while (nal_end > nal_start && !buf[nal_end - 1])
			nal_end--;

		old_len = nal_end - nal_start;
		if (old_len >= 5 && (buf[nal_start] & 0x9f) == 7 &&
		    (buf[nal_start] & 0x60)) {
			new_len = ave_h264_sps_zero_reorder(buf + nal_start,
							    old_len, new_nal,
							    sizeof(new_nal));
			if (new_len &&
			    (new_len <= old_len ||
			     new_len - old_len <= room - *len)) {
				memmove(buf + nal_start + new_len,
					buf + nal_end, *len - nal_end);
				memcpy(buf + nal_start, new_nal, new_len);
				*len = *len - old_len + new_len;
				i = nal_start + new_len;
				continue;
			}
		}
		i = next_sc;
	}
}

/* Where in the metadata buffer do the parameter sets start, if anywhere? */
static int ave_find_params(const u8 *meta, size_t meta_bytes, bool hevc)
{
	if (!meta)
		return -ENOENT;
	if (meta_bytes > AVE_META_PARAMS &&
	    ave_starts_annexb(meta + AVE_META_PARAMS, meta_bytes - AVE_META_PARAMS)) {
		size_t sc = meta[AVE_META_PARAMS + 2] == 1 ? 3 : 4;

		if (ave_valid_param_nal(meta + AVE_META_PARAMS + sc,
					meta_bytes - AVE_META_PARAMS - sc, hevc))
			return AVE_META_PARAMS;
	}
	/* Not at the HEVC offset: look for an SPS (H.264) or VPS (HEVC). */
	for (size_t i = AVE_META_SCAN_FROM; i + 4 < meta_bytes; i++) {
		if (meta[i] || meta[i + 1] || meta[i + 2] != 1)
			continue;
		if (ave_valid_param_nal(meta + i + 3, meta_bytes - (i + 3), hevc))
			return i > AVE_META_SCAN_FROM && !meta[i - 1] ? i - 1 : i;
		i += 2;
	}
	return -ENOENT;
}

static void ave_sess_dump(struct ave_ctx *ctx, struct ave_slot *s, const char *why)
{
	struct ave_session *sess = ctx->sess;
	const u8 *meta = s->meta.cpu;
	size_t meta_bytes = s->meta.size;
	int ps;

	if (sess->warned)
		return;
	sess->warned = true;
	dev_warn(ctx->ave->dev, "frame %u output: %s (enable dynamic debug for a dump)\n",
		 ctx->dst_sequence, why);
	if (s->coded.cpu && s->coded.size)
		print_hex_dump_debug("ave coded: ", DUMP_PREFIX_OFFSET, 16, 1,
				     s->coded.cpu,
				     min_t(size_t, 128, s->coded.size), false);
	if (meta && meta_bytes) {
		print_hex_dump_debug("ave meta: ", DUMP_PREFIX_OFFSET, 16, 4,
				     meta, min_t(size_t, 0x200, meta_bytes),
				     false);
		if (meta_bytes > 0xb200)
			print_hex_dump_debug("ave meta b200: ",
					     DUMP_PREFIX_OFFSET, 16, 1,
					     meta + 0xb200,
					     min_t(size_t, 0x200,
						   meta_bytes - 0xb200),
					     false);
	}
	if (s->extra.cpu && s->extra.size)
		print_hex_dump_debug("ave extra: ", DUMP_PREFIX_OFFSET, 16, 1,
				     s->extra.cpu,
				     min_t(size_t, 0x100, s->extra.size),
				     false);
	if (!meta || !meta_bytes)
		return;
	ps = ave_find_params(meta, meta_bytes, sess->p.codec == AVE_CODEC_HEVC);
	if (ps >= 0) {
		dev_dbg(ctx->ave->dev, "parameter sets at metadata +%#x\n", ps);
		print_hex_dump_debug("ave meta params: ", DUMP_PREFIX_OFFSET,
				     16, 1, meta + ps,
				     min_t(size_t, 128, meta_bytes - ps),
				     false);
	}
	/* Anything else the firmware wrote past the header words. */
	for (size_t i = AVE_META_SCAN_FROM; i + 16 <= meta_bytes; i += 16)
		if (memchr_inv(meta + i, 0, 16))
			dev_dbg(ctx->ave->dev, "metadata +%#zx: %16ph\n", i, meta + i);
}

/*
 * CBR padding. macOS streams in CBR mode follow a buffer model: each frame
 * has a budget of bitrate / (8 x fps) bytes, and once the bytes left unused
 * add up to more than 0.5 s of bit rate (the 0.5 s VBV buffer of Start
 * +0x290), every frame is padded with a filler-data NAL unit so the surplus
 * stays there. Whether the firmware or macOS user space writes that filler
 * is not known; if the firmware's output never carries filler, the driver
 * adds it here. The limit follows the bit rate of the picture: what was left
 * unused at a higher rate is dropped, not sent at the lower one.
 */
#define AVE_FILLER_OVERHEAD 7 /* start code, NAL header, trailing bits */

static size_t ave_sess_cbr_fill(struct ave_ctx *ctx, u32 bitrate, u8 *out,
				size_t len, size_t room, bool fw_filler)
{
	struct ave_session *sess = ctx->sess;
	const struct ave_params *p = &sess->p;
	bool hevc = p->codec == AVE_CODEC_HEVC;
	u32 rate = bitrate ?: p->bitrate;
	u32 fps_num = p->fps_num, fps_den = p->fps_den;
	s64 budget, vbv, excess, pad;
	u8 *f;

	if (p->rc_mode != AVE_RC_CBR)
		return len;
	if (p->rate_control)
		ave_live_fps(ctx, &fps_num, &fps_den);
	budget = mul_u64_u64_div_u64(rate, fps_den, 8ULL * fps_num);
	vbv = rate / 16;	/* 0.5 s of bit rate, in bytes */
	if (sess->cbr_surplus > vbv)
		sess->cbr_surplus = vbv;
	if (fw_filler && !sess->fw_fills) {
		sess->fw_fills = true;
		dev_dbg(ctx->ave->dev, "CBR: the firmware writes filler data\n");
	}
	excess = sess->cbr_surplus + budget - (s64)len - vbv;
	if (!sess->fw_fills && excess > AVE_FILLER_OVERHEAD) {
		pad = min_t(s64, excess, room - len);
		if (pad > AVE_FILLER_OVERHEAD) {
			f = out + len;
			f[0] = 0;
			f[1] = 0;
			f[2] = 0;
			f[3] = 1;
			if (hevc) {
				/* nal_unit_type 38, layer 0, temporal id 0 + 1 */
				f[4] = AVE_HEVC_NAL_FILLER << 1;
				f[5] = 1;
				memset(f + 6, 0xff, pad - AVE_FILLER_OVERHEAD);
			} else {
				f[4] = AVE_H264_NAL_FILLER;
				memset(f + 5, 0xff, pad - AVE_FILLER_OVERHEAD + 1);
			}
			f[pad - 1] = 0x80;	/* rbsp_stop_one_bit */
			len += pad;
			if (!sess->host_fill_noted) {
				sess->host_fill_noted = true;
				dev_dbg(ctx->ave->dev,
					"CBR: no filler from the firmware, the driver adds it\n");
			}
		}
	}
	sess->cbr_surplus += budget - (s64)len;
	return len;
}

int ave_sess_decode_result(const struct ave_fw_layout *fw, enum ave_codec codec,
			   const u8 *meta, size_t meta_bytes,
			   struct ave_frame_result *result)
{
	const struct ave_result_layout *l;
	u32 coded, trim = 0, parameter_bits = 0;

	if (!fw || !meta || !result || codec < AVE_CODEC_H264 || codec > AVE_CODEC_HEVC)
		return -EINVAL;
	l = &fw->result[codec - 1];
	if (meta_bytes < sizeof(u32) || !l->coded_bytes ||
	    l->coded_bytes > meta_bytes - sizeof(u32))
		return -EPROTO;

	memset(result, 0, sizeof(*result));
	coded = get_unaligned_le32(meta + l->coded_bytes);
	if (l->coded_trim_bytes) {
		if (l->coded_trim_bytes >= meta_bytes)
			return -EPROTO;
		trim = meta[l->coded_trim_bytes];
	}
	if (trim > coded)
		return -EPROTO;
	result->coded_bytes = coded - trim;

	if (l->parameter_set_bits) {
		if (l->parameter_set_bits > meta_bytes - sizeof(u32))
			return -EPROTO;
		parameter_bits = get_unaligned_le32(meta + l->parameter_set_bits);
		result->parameter_set_bytes = DIV_ROUND_UP_ULL(parameter_bits, 8);
	}
	if (l->hevc_slice_header_bytes) {
		if (l->hevc_slice_header_bytes > meta_bytes - sizeof(u32))
			return -EPROTO;
		result->slice_header_bytes =
			get_unaligned_le32(meta + l->hevc_slice_header_bytes);
	}
	if (l->ordinal) {
		if (l->ordinal > meta_bytes - sizeof(u32))
			return -EPROTO;
		result->ordinal = get_unaligned_le32(meta + l->ordinal);
	}
	if (l->frame_type) {
		if (l->frame_type > meta_bytes - sizeof(u32))
			return -EPROTO;
		result->frame_type = get_unaligned_le32(meta + l->frame_type);
	}
	return 0;
}

/*
 * Scan the coded picture (and HEVC slice header, when separate) before
 * prepending parameter sets. Returns false when the result sizes or buffers
 * are invalid so the main path reports -EPROTO.
 */
static bool ave_coded_scan_nals(const struct ave_session *sess,
				struct ave_slot *s,
				const struct ave_frame_result *result,
				bool hevc, bool *key, bool *params)
{
	bool filler = false;

	*key = false;
	*params = false;
	if (!result->coded_bytes || !s->coded.cpu ||
	    result->coded_bytes > sess->p.coded_cap ||
	    result->coded_bytes > s->coded.size ||
	    (!hevc && result->slice_header_bytes) ||
	    result->slice_header_bytes > AVE_SHDR_ENTRY_BYTES)
		return false;

	if (hevc && result->slice_header_bytes) {
		const struct ave_buf *shdr = ave_slot_shdr(s);

		if (!shdr->cpu || result->slice_header_bytes > shdr->size)
			return false;
		ave_scan_nals(shdr->cpu, result->slice_header_bytes, true,
			      key, params, &filler);
	}
	ave_scan_nals(s->coded.cpu, result->coded_bytes, hevc,
		      key, params, &filler);
	return true;
}

/*
 * Assemble the access unit of @slot into @dst.  Older layouts place optional
 * parameter sets in the result buffer.  6070 writes them into the dedicated
 * session buffer and reports their bit count in the per-frame result.  HEVC
 * keeps each generated slice header separate from its coded slice payload.
 */
int ave_sess_output(struct ave_ctx *ctx, unsigned int slot, struct vb2_v4l2_buffer *dst,
		    bool *keyframe)
{
	struct ave_session *sess = ctx->sess;
	struct ave_slot *s = &sess->slot[slot];
	const struct ave_fw_layout *fw = ctx->ave->layout;
	bool hevc = sess->p.codec == AVE_CODEC_HEVC;
	u8 *out = vb2_plane_vaddr(&dst->vb2_buf, 0);
	size_t room = vb2_plane_size(&dst->vb2_buf, 0);
	const u8 *meta = s->meta.cpu;
	struct ave_frame_result result;
	u32 data2 = 0;
	bool params = false, filler = false;
	ssize_t copied;
	size_t ps = 0;
	size_t len;
	int at, ret;

	*keyframe = false;
	s->bframe = false;
	if (!out)
		return -EFAULT;
	if (s->status) {
		dev_warn_ratelimited(ctx->ave->dev, "frame %u: firmware status %#x\n",
				     ctx->dst_sequence, s->status);
		return -EIO;
	}
	if (s->dma_faulted ||
	    apple_ave_dma_fault_sync(ctx->ave->dma_faults) != s->dma_faults) {
		s->dma_faulted = true;
		dev_warn_ratelimited(ctx->ave->dev,
				     "frame %u: auxiliary DMA fault\n",
				     ctx->dst_sequence);
		return -EIO;
	}

	ret = ave_sess_decode_result(fw, sess->p.codec, meta, s->meta.size, &result);
	if (ret)
		return ret;
	if (fw->result[sess->p.codec - 1].coded_bytes_copy) {
		u32 copy_off = fw->result[sess->p.codec - 1].coded_bytes_copy;

		if (copy_off > s->meta.size - sizeof(u32))
			return -EPROTO;
		data2 = get_unaligned_le32(meta + copy_off);
		if (result.coded_bytes != data2)
			dev_dbg(ctx->ave->dev, "coded length words differ: %u/%u\n",
				result.coded_bytes, data2);
	}

	if (fw->kind == AVE_LAYOUT_6070 && result.parameter_set_bytes) {
		bool coded_key = false, coded_params = false;

		if (!sess->param_sets.cpu ||
		    result.parameter_set_bytes > sess->param_sets.size ||
		    !ave_starts_annexb(sess->param_sets.cpu,
				       result.parameter_set_bytes))
			return -EPROTO;
		/*
		 * 6070 reports the session parameter-set length on every frame
		 * result, not only keyframes. Emit parameter sets on the first
		 * output frame and on keyframes that do not already carry them
		 * inline, matching the 9003/26A428 contract and avoiding
		 * redundant VPS/SPS/PPS headers on P and B frames.
		 */
		if (ave_coded_scan_nals(sess, s, &result, hevc, &coded_key,
					&coded_params) &&
		    (!ctx->dst_sequence || coded_key) && !coded_params) {
			if (result.parameter_set_bytes > room)
				return -EPROTO;
			memcpy(out, sess->param_sets.cpu,
			       result.parameter_set_bytes);
			ps = result.parameter_set_bytes;
		}
	} else if (fw->kind != AVE_LAYOUT_6070) {
		at = ave_find_params(meta, s->meta.size, hevc);
		if (at >= 0) {
			size_t cap = s->meta.size - at;

			copied = ave_copy_annexb(out, room, meta + at, cap, 16);
			if (copied < 0)
				return copied;
			ps = copied;
		}
	}
	if (ps) {
		if (!hevc && sess->p.reorder_off && !sess->p.bframes) {
			size_t ps_room = result.coded_bytes <= room &&
					 ps <= room - result.coded_bytes ?
					 room - result.coded_bytes : ps;

			ave_h264_patch_sps_in_annexb(out, &ps, ps_room);
		}
		if (ps <= sizeof(sess->param_sets_cache)) {
			memcpy(sess->param_sets_cache, out, ps);
			sess->param_sets_cache_len = ps;
		} else {
			sess->param_sets_cache_len = 0;
		}
	} else if (sess->param_sets_cache_len &&
		   result.coded_bytes && s->coded.cpu &&
		   result.coded_bytes <= sess->p.coded_cap &&
		   result.coded_bytes <= s->coded.size &&
		   (hevc || !result.slice_header_bytes)) {
		bool coded_key = false, coded_params = false;
		bool coded_filler = false;

		if (hevc && result.slice_header_bytes &&
		    result.slice_header_bytes <= AVE_SHDR_ENTRY_BYTES) {
			const struct ave_buf *shdr = ave_slot_shdr(s);

			if (shdr->cpu && result.slice_header_bytes <= shdr->size)
				ave_scan_nals(shdr->cpu,
					      result.slice_header_bytes, hevc,
					      &coded_key, &coded_params,
					      &coded_filler);
		}
		ave_scan_nals(s->coded.cpu, result.coded_bytes, hevc,
			      &coded_key, &coded_params, &coded_filler);
		if (coded_key && !coded_params &&
		    sess->param_sets_cache_len <= room &&
		    result.slice_header_bytes <= AVE_SHDR_ENTRY_BYTES &&
		    (u64)result.slice_header_bytes + result.coded_bytes <=
			    room - sess->param_sets_cache_len) {
			memcpy(out, sess->param_sets_cache,
			       sess->param_sets_cache_len);
			ps = sess->param_sets_cache_len;
		}
	}
	if (!result.coded_bytes || !s->coded.cpu ||
	    result.coded_bytes > sess->p.coded_cap ||
	    result.coded_bytes > s->coded.size ||
	    (!hevc && result.slice_header_bytes) ||
	    result.slice_header_bytes > AVE_SHDR_ENTRY_BYTES ||
	    (u64)ps + result.slice_header_bytes + result.coded_bytes > room) {
		dev_err(ctx->ave->dev, "bad output sizes %u/%u (capacity %u, room %zu)\n",
			result.slice_header_bytes, result.coded_bytes,
			sess->p.coded_cap, room);
		ave_sess_dump(ctx, s, "bad sizes");
		return -EPROTO;
	}
	if (hevc) {
		const struct ave_buf *shdr = ave_slot_shdr(s);

		/* The slice header is a NAL unit of its own. */
		if (!shdr->cpu || result.slice_header_bytes > shdr->size ||
		    (result.slice_header_bytes &&
		     !ave_starts_annexb(shdr->cpu, result.slice_header_bytes))) {
			ave_sess_dump(ctx, s, "no slice header");
			return -EPROTO;
		}
		memcpy(out + ps, shdr->cpu, result.slice_header_bytes);
	}
	memcpy(out + ps + result.slice_header_bytes, s->coded.cpu,
	       result.coded_bytes);
	len = ps + (size_t)result.slice_header_bytes + result.coded_bytes;

	if (!ave_starts_annexb(out, len))
		ave_sess_dump(ctx, s, "not Annex B");
	{
		bool inline_params = false;

		if (ps)
			ave_scan_nals(out, ps, hevc, keyframe, &params, &filler);
		ave_scan_nals(out + ps, len - ps, hevc, keyframe, &inline_params,
			      &filler);
		params |= inline_params;
		if (!hevc && inline_params && sess->p.reorder_off &&
		    !sess->p.bframes) {
			size_t coded_len = len - ps;

			ave_h264_patch_sps_in_annexb(out + ps, &coded_len,
						     room - ps);
			len = ps + coded_len;
		}
	}
	s->bframe = ave_au_bframe(out, len, hevc, *keyframe, &sess->hevc_extra_bits);
	if (!ctx->dst_sequence && !params)
		ave_sess_dump(ctx, s, "first frame has no parameter sets");
	len = ave_sess_cbr_fill(ctx, s->bitrate, out, len, room, filler);
	vb2_set_plane_payload(&dst->vb2_buf, 0, len);
	return 0;
}

/*
 * Frames are outstanding, nothing came back for a while, and the firmware
 * has enough frames that it should have answered: without B-frames every
 * frame is answered on its own; with B-frames, once four are inside (one
 * reference plus three B) one of them must come out.
 */
bool ave_sess_stalled(struct ave_session *sess)
{
	unsigned int need = sess->p.bframes ? 4 : 1;

	return sess->busy && (sess->busy >= need || sess->nudged) &&
	       time_after(jiffies, sess->progress + msecs_to_jiffies(AVE_FRAME_WAIT_MS));
}

/*
 * With B-frames the firmware keeps frames until later ones arrive. A client
 * that waits for each coded frame before sending the next (ffmpeg's
 * v4l2m2m encoder does) would wait forever. When frames are held and nothing
 * was sent or answered for a while, a Complete makes the firmware code what it
 * holds, as macOS does after the first frame.
 *
 * A large frame can take longer than AVE_STARVE_MS to code. Wait for twice the
 * longest answer so far, so that a firmware still coding is left alone.
 */
#define AVE_STARVE_MS		50
#define AVE_STARVE_MAX_MS	250

bool ave_sess_starved(struct ave_session *sess)
{
	unsigned long wait = clamp(2 * sess->answer_time, msecs_to_jiffies(AVE_STARVE_MS),
				   msecs_to_jiffies(AVE_STARVE_MAX_MS));

	return sess->p.bframes && sess->busy && !sess->nudged && sess->handed &&
	       time_after(jiffies, sess->progress + wait);
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_VIDEO_APPLE_AVE_KUNIT_TEST) && !defined(MODULE)
#include <kunit/device.h>
#include <kunit/test.h>

struct ave_sess_test_vb2 {
	struct vb2_v4l2_buffer vbuf;
	struct vb2_queue q;
	u8 payload[256];
};

static void *ave_sess_test_vaddr(struct vb2_buffer *vb, void *buf_priv)
{
	return buf_priv;
}

static const struct vb2_mem_ops ave_sess_test_mem_ops = {
	.vaddr = ave_sess_test_vaddr,
};

static void ave_sess_test_init_dst(struct ave_sess_test_vb2 *m)
{
	memset(m, 0, sizeof(*m));
	m->q.mem_ops = &ave_sess_test_mem_ops;
	m->vbuf.vb2_buf.vb2_queue = &m->q;
	m->vbuf.vb2_buf.num_planes = 1;
	m->vbuf.vb2_buf.planes[0].mem_priv = m->payload;
	m->vbuf.vb2_buf.planes[0].length = sizeof(m->payload);
}

static void ave_sess_dump_bounds_test(struct kunit *test)
{
	struct device *dev;
	struct ave_dev *ave;
	struct ave_ctx *ctx;
	struct ave_session *sess;
	u8 *small_coded, *small_meta, *small_extra, *mid_meta;

	dev = kunit_device_register(test, "ave-sess-dump-test");
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, sess);

	ave->dev = dev;
	ctx->ave = ave;
	ctx->sess = sess;
	sess->p.codec = AVE_CODEC_H264;

	/* NULL buffers and zero sizes must not dereference or read OOB. */
	ave_sess_dump(ctx, &sess->slot[0], "null buffers");
	KUNIT_EXPECT_TRUE(test, sess->warned);

	/* Small exact-sized buffers below 0x200 and 0xb200 must stay in bounds. */
	small_coded = kunit_kzalloc(test, 16, GFP_KERNEL);
	small_meta = kunit_kzalloc(test, 0x220, GFP_KERNEL);
	small_extra = kunit_kzalloc(test, 32, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, small_coded);
	KUNIT_ASSERT_NOT_NULL(test, small_meta);
	KUNIT_ASSERT_NOT_NULL(test, small_extra);
	small_meta[0x210] = 0x5a;

	sess->warned = false;
	sess->slot[0].coded.cpu = small_coded;
	sess->slot[0].coded.size = 16;
	sess->slot[0].meta.cpu = small_meta;
	sess->slot[0].meta.size = 0x220;
	sess->slot[0].extra.cpu = small_extra;
	sess->slot[0].extra.size = 32;
	ave_sess_dump(ctx, &sess->slot[0], "small buffers");
	KUNIT_EXPECT_TRUE(test, sess->warned);

	/* Metadata slightly past 0xb200 must clamp the b200 dump length. */
	mid_meta = kunit_kzalloc(test, 0xb210, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mid_meta);
	sess->warned = false;
	sess->slot[0].meta.cpu = mid_meta;
	sess->slot[0].meta.size = 0xb210;
	ave_sess_dump(ctx, &sess->slot[0], "partial b200");
	KUNIT_EXPECT_TRUE(test, sess->warned);
}

static void ave_sess_output_bounds_test(struct kunit *test)
{
	struct device *dev;
	struct ave_dev *ave;
	struct ave_ctx *ctx;
	struct ave_session *sess;
	struct ave_fw_layout *layout;
	struct ave_sess_test_vb2 *dst;
	u8 *small_meta, *meta, *coded;
	bool key = false;

	dev = kunit_device_register(test, "ave-sess-out-test");
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);
	layout = kunit_kzalloc(test, sizeof(*layout), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	small_meta = kunit_kzalloc(test, 0x40, GFP_KERNEL);
	meta = kunit_kzalloc(test, 0x200, GFP_KERNEL);
	coded = kunit_kzalloc(test, 16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, sess);
	KUNIT_ASSERT_NOT_NULL(test, layout);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, small_meta);
	KUNIT_ASSERT_NOT_NULL(test, meta);
	KUNIT_ASSERT_NOT_NULL(test, coded);

	layout->kind = AVE_LAYOUT_9003;
	layout->result[0].coded_bytes = 0x10;
	layout->result[0].coded_bytes_copy = 0x12c;

	ave->dev = dev;
	ave->layout = layout;
	ctx->ave = ave;
	ctx->sess = sess;
	sess->p.codec = AVE_CODEC_H264;
	sess->p.coded_cap = 128;
	sess->p.rc_mode = AVE_RC_VBR;
	sess->p.fps_num = 30;
	sess->p.fps_den = 1;
	ave_sess_test_init_dst(dst);

	/* 1. coded_bytes_copy offset past meta.size must return -EPROTO. */
	put_unaligned_le32(8, small_meta + 0x10);
	sess->slot[0].meta.cpu = small_meta;
	sess->slot[0].meta.size = 0x40;
	sess->slot[0].coded.cpu = coded;
	sess->slot[0].coded.size = 16;
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key),
			-EPROTO);

	/* 2. coded_bytes > s->coded.size (even <= coded_cap) must fail safely. */
	sess->slot[0].meta.cpu = meta;
	sess->slot[0].meta.size = 0x200;
	put_unaligned_le32(64, meta + 0x10);
	put_unaligned_le32(64, meta + 0x12c);
	sess->param_sets_cache[0] = 0;
	sess->param_sets_cache[1] = 0;
	sess->param_sets_cache[2] = 0;
	sess->param_sets_cache[3] = 1;
	sess->param_sets_cache[4] = 7;
	sess->param_sets_cache_len = 5;
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key),
			-EPROTO);

	/* 3. NULL s->coded.cpu must return -EPROTO without dereference. */
	put_unaligned_le32(8, meta + 0x10);
	put_unaligned_le32(8, meta + 0x12c);
	sess->slot[0].coded.cpu = NULL;
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key),
			-EPROTO);
	sess->slot[0].coded.cpu = coded;

	/* 4. Non-zero slice_header_bytes on H.264 must return -EPROTO. */
	layout->result[0].hevc_slice_header_bytes = 0x128;
	put_unaligned_le32(16, meta + 0x128);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key),
			-EPROTO);

	/* 5. Valid H.264 output within s->coded.size succeeds cleanly. */
	put_unaligned_le32(0, meta + 0x128);
	coded[0] = 0;
	coded[1] = 0;
	coded[2] = 0;
	coded[3] = 1;
	coded[4] = 5; /* IDR slice */
	coded[5] = 0x88;
	coded[6] = 0x84;
	coded[7] = 0x21;
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_TRUE(test, key);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			13U);
}

static void ave_sess_6070_param_sets_test(struct kunit *test)
{
	static const u8 h264_ps[] = {
		0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9,
		0x00, 0x00, 0x00, 0x01, 0x68, 0xee, 0x3c, 0x80,
	};
	static const u8 h264_idr[] = { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 };
	static const u8 h264_p[] = { 0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x24, 0x00 };
	static const u8 h264_b[] = { 0x00, 0x00, 0x00, 0x01, 0x01, 0xa0, 0x00, 0x00 };
	static const u8 hevc_ps[] = {
		0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff,
		0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03,
		0x00, 0x00, 0x03, 0x00, 0x5d, 0xac, 0x09,
		0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60,
		0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc0, 0x73, 0xc0,
	};
	static const u8 hevc_shdr_idr[] = { 0x00, 0x00, 0x00, 0x01, 0x28, 0x01, 0xaf };
	static const u8 hevc_shdr_p[] = { 0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0xd0 };
	static const u8 hevc_shdr_b[] = { 0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0xe0 };
	static const u8 hevc_body[] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
	struct device *dev;
	struct ave_dev *ave;
	struct ave_ctx *ctx;
	struct ave_session *sess;
	struct ave_sess_test_vb2 *dst;
	u8 *meta, *ps_buf, *coded, *shdr;
	bool key = false;

	dev = kunit_device_register(test, "ave-sess-6070-ps-test");
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	meta = kunit_kzalloc(test, 0x400, GFP_KERNEL);
	ps_buf = kunit_kzalloc(test, 128, GFP_KERNEL);
	coded = kunit_kzalloc(test, 64, GFP_KERNEL);
	shdr = kunit_kzalloc(test, 64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, sess);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, meta);
	KUNIT_ASSERT_NOT_NULL(test, ps_buf);
	KUNIT_ASSERT_NOT_NULL(test, coded);
	KUNIT_ASSERT_NOT_NULL(test, shdr);

	ave->dev = dev;
	ave->layout = &ave_layout_6070_11_1;
	ctx->ave = ave;
	ctx->sess = sess;
	sess->p.coded_cap = 64;
	sess->p.rc_mode = AVE_RC_VBR;
	sess->p.fps_num = 30;
	sess->p.fps_den = 1;
	sess->param_sets.cpu = ps_buf;
	sess->param_sets.size = 128;
	sess->slot[0].meta.cpu = meta;
	sess->slot[0].meta.size = 0x400;
	sess->slot[0].coded.cpu = coded;
	sess->slot[0].coded.size = 64;
	sess->slot[0].aux.cpu = shdr;
	sess->slot[0].aux.size = 64;

	/* H.264 on 6070: firmware reports parameter_set_bits on every frame. */
	sess->p.codec = AVE_CODEC_H264;
	memcpy(ps_buf, h264_ps, sizeof(h264_ps));
	put_unaligned_le32(sizeof(h264_ps) * 8, meta + 0x98);
	put_unaligned_le32(sizeof(h264_idr), meta + 0x180);

	/* Frame 0 (IDR): SPS/PPS prepended and cached. */
	ctx->dst_sequence = 0;
	memcpy(coded, h264_idr, sizeof(h264_idr));
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_TRUE(test, key);
	KUNIT_EXPECT_FALSE(test, sess->slot[0].bframe);
	KUNIT_EXPECT_EQ(test, sess->param_sets_cache_len, sizeof(h264_ps));
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(h264_ps) + sizeof(h264_idr));
	KUNIT_EXPECT_MEMEQ(test, dst->payload, h264_ps, sizeof(h264_ps));

	/* Frame 1 (P): parameter_set_bits still non-zero, must not prepend SPS/PPS. */
	ctx->dst_sequence = 1;
	memcpy(coded, h264_p, sizeof(h264_p));
	put_unaligned_le32(sizeof(h264_p), meta + 0x180);
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_FALSE(test, key);
	KUNIT_EXPECT_FALSE(test, sess->slot[0].bframe);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(h264_p));
	KUNIT_EXPECT_MEMEQ(test, dst->payload, h264_p, sizeof(h264_p));

	/* Frame 2 (B): must not prepend SPS/PPS and must still detect B-frame. */
	ctx->dst_sequence = 2;
	memcpy(coded, h264_b, sizeof(h264_b));
	put_unaligned_le32(sizeof(h264_b), meta + 0x180);
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_FALSE(test, key);
	KUNIT_EXPECT_TRUE(test, sess->slot[0].bframe);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(h264_b));

	/* Frame 5 (forced/GOP IDR): SPS/PPS prepended again. */
	ctx->dst_sequence = 5;
	memcpy(coded, h264_idr, sizeof(h264_idr));
	put_unaligned_le32(sizeof(h264_idr), meta + 0x180);
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_TRUE(test, key);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(h264_ps) + sizeof(h264_idr));

	/* Frame 6 (IDR with parameter_set_bits == 0): replayed from cache. */
	ctx->dst_sequence = 6;
	put_unaligned_le32(0, meta + 0x98);
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_TRUE(test, key);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(h264_ps) + sizeof(h264_idr));

	/* Corrupt param_sets header still fails with -EPROTO even on P-frames. */
	ctx->dst_sequence = 7;
	memcpy(coded, h264_p, sizeof(h264_p));
	put_unaligned_le32(sizeof(h264_ps) * 8, meta + 0x98);
	ps_buf[0] = 0xff;
	ave_sess_test_init_dst(dst);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), -EPROTO);

	/* HEVC on 6070: IDR carries VPS/SPS/PPS, P and B omit them, B detected. */
	sess->p.codec = AVE_CODEC_HEVC;
	sess->param_sets_cache_len = 0;
	sess->hevc_extra_bits = 0;
	memcpy(ps_buf, hevc_ps, sizeof(hevc_ps));
	memcpy(coded, hevc_body, sizeof(hevc_body));
	put_unaligned_le32(sizeof(hevc_ps) * 8, meta + 0x98);
	put_unaligned_le32(sizeof(hevc_body), meta + 0x180);

	/* Frame 0 (HEVC IDR): VPS/SPS/PPS + slice header + body. */
	ctx->dst_sequence = 0;
	memcpy(shdr, hevc_shdr_idr, sizeof(hevc_shdr_idr));
	put_unaligned_le32(sizeof(hevc_shdr_idr), meta + 0x398);
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_TRUE(test, key);
	KUNIT_EXPECT_FALSE(test, sess->slot[0].bframe);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(hevc_ps) + sizeof(hevc_shdr_idr) + sizeof(hevc_body));

	/* Frame 1 (HEVC P): no VPS/SPS/PPS, slice header + body only. */
	ctx->dst_sequence = 1;
	memcpy(shdr, hevc_shdr_p, sizeof(hevc_shdr_p));
	put_unaligned_le32(sizeof(hevc_shdr_p), meta + 0x398);
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_FALSE(test, key);
	KUNIT_EXPECT_FALSE(test, sess->slot[0].bframe);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(hevc_shdr_p) + sizeof(hevc_body));

	/* Frame 2 (HEVC B): no VPS/SPS/PPS, B-frame still detected via cached PPS bits. */
	ctx->dst_sequence = 2;
	memcpy(shdr, hevc_shdr_b, sizeof(hevc_shdr_b));
	put_unaligned_le32(sizeof(hevc_shdr_b), meta + 0x398);
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_FALSE(test, key);
	KUNIT_EXPECT_TRUE(test, sess->slot[0].bframe);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(hevc_shdr_b) + sizeof(hevc_body));

	/* Frame 5 (HEVC forced/GOP IDR): VPS/SPS/PPS prepended again. */
	ctx->dst_sequence = 5;
	memcpy(shdr, hevc_shdr_idr, sizeof(hevc_shdr_idr));
	put_unaligned_le32(sizeof(hevc_shdr_idr), meta + 0x398);
	ave_sess_test_init_dst(dst);
	KUNIT_ASSERT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_TRUE(test, key);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(hevc_ps) + sizeof(hevc_shdr_idr) + sizeof(hevc_body));
}

struct ave_sess_mctf_stub_state {
	unsigned int calls;
	int fail_first;
};

static struct ave_sess_mctf_stub_state *ave_sess_mctf_stub_ctx;

static int ave_sess_mctf_pool_fill_stub(struct ave_dev *ave,
					const struct ave_mctf_layout *l)
{
	struct ave_sess_mctf_stub_state *st = ave_sess_mctf_stub_ctx;

	if (!st)
		return -EINVAL;
	st->calls++;
	if (st->fail_first) {
		st->fail_first--;
		return -ENOMEM;
	}
	ave->mctf_pool[0].dma = 0x100000;
	set_bit(AVE_MCTF_POOL_READY, &ave->mctf_pool_flags);
	return 0;
}

static void ave_sess_mctf_borrow_rollback_test(struct kunit *test)
{
	struct ave_sess_mctf_stub_state st = { .fail_first = 1 };
	struct device *dev;
	struct ave_dev *ave;
	struct ave_ctx *ctx1, *ctx2;
	struct ave_session *sess1, *sess2;
	struct ave_mctf_layout *layout;

	dev = kunit_device_register(test, "ave-sess-mctf-test");
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx1 = kunit_kzalloc(test, sizeof(*ctx1), GFP_KERNEL);
	ctx2 = kunit_kzalloc(test, sizeof(*ctx2), GFP_KERNEL);
	sess1 = kunit_kzalloc(test, sizeof(*sess1), GFP_KERNEL);
	sess2 = kunit_kzalloc(test, sizeof(*sess2), GFP_KERNEL);
	layout = kunit_kzalloc(test, sizeof(*layout), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx1);
	KUNIT_ASSERT_NOT_NULL(test, ctx2);
	KUNIT_ASSERT_NOT_NULL(test, sess1);
	KUNIT_ASSERT_NOT_NULL(test, sess2);
	KUNIT_ASSERT_NOT_NULL(test, layout);

	mutex_init(&ave->hw_lock);
	ave->dev = dev;
	layout->n_surfaces = 1;
	ctx1->ave = ave;
	ctx1->sess = sess1;
	sess1->mctf = layout;
	ctx2->ave = ave;
	ctx2->sess = sess2;
	sess2->mctf = layout;

	ave_sess_mctf_stub_ctx = &st;
	kunit_activate_static_stub(test, ave_mctf_pool_fill,
				   ave_sess_mctf_pool_fill_stub);

	mutex_lock(&ave->hw_lock);
	/* Failed pool fill must clear AVE_MCTF_POOL_LENT and mctf_borrowed. */
	KUNIT_EXPECT_EQ(test, ave_sess_mctf_borrow(ctx1), -ENOMEM);
	KUNIT_EXPECT_FALSE(test, sess1->mctf_borrowed);
	KUNIT_EXPECT_FALSE(test, test_bit(AVE_MCTF_POOL_LENT,
					  &ave->mctf_pool_flags));

	/* Subsequent session must not get stuck on -EBUSY and must succeed. */
	KUNIT_EXPECT_EQ(test, ave_sess_mctf_borrow(ctx2), 0);
	KUNIT_EXPECT_TRUE(test, sess2->mctf_borrowed);
	KUNIT_EXPECT_TRUE(test, test_bit(AVE_MCTF_POOL_LENT,
					 &ave->mctf_pool_flags));
	KUNIT_EXPECT_EQ(test, sess2->mctf_iova[0], (dma_addr_t)0x100000);

	/* While ctx2 holds the pool, ctx1 is properly rejected with -EBUSY. */
	KUNIT_EXPECT_EQ(test, ave_sess_mctf_borrow(ctx1), -EBUSY);
	KUNIT_EXPECT_FALSE(test, sess1->mctf_borrowed);
	mutex_unlock(&ave->hw_lock);

	ave_sess_mctf_stub_ctx = NULL;
}

static void ave_sess_bitrate_cap_test(struct kunit *test)
{
	static const struct {
		u32 pixelformat, width, height, fps, mode, asked, want;
		bool hevc_8k;
	} cases[] = {
		{ V4L2_PIX_FMT_HEVC, 3840, 2160, 30, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR,
		  50000000, 40000000 },
		{ V4L2_PIX_FMT_HEVC, 1920, 1080, 60, V4L2_MPEG_VIDEO_BITRATE_MODE_CBR,
		  100000000, 40000000 },
		{ V4L2_PIX_FMT_HEVC, 1920, 1080, 30, V4L2_MPEG_VIDEO_BITRATE_MODE_CQ,
		  100000000, 40000000 },
		{ V4L2_PIX_FMT_HEVC, 3840, 2160, 30, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR,
		  40000000, 40000000 },
		{ V4L2_PIX_FMT_HEVC, 3840, 2160, 30, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR,
		  100000000, 100000000, true },
		{ V4L2_PIX_FMT_H264, 3840, 2160, 60, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR,
		  100000000, 100000000 },
	};
	struct ave_variant *variant = kunit_kzalloc(test, sizeof(*variant), GFP_KERNEL);
	struct ave_dev *ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, variant);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	ave->layout = &ave_layout_9003_78_0;
	ave->variant = variant;

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct ave_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
		struct ave_params p = {};

		KUNIT_ASSERT_NOT_NULL(test, ctx);
		variant->hevc_8k = cases[i].hevc_8k;
		ctx->ave = ave;
		ctx->src_fmt.pixelformat = V4L2_PIX_FMT_NV12;
		ctx->src_fmt.width = cases[i].width;
		ctx->src_fmt.height = cases[i].height;
		ctx->dst_fmt.pixelformat = cases[i].pixelformat;
		ctx->timeperframe = (struct v4l2_fract){ 1, cases[i].fps };
		ctx->h264_profile = V4L2_MPEG_VIDEO_H264_PROFILE_MAIN;
		ctx->bitrate_mode = cases[i].mode;
		ctx->bitrate = cases[i].asked;

		KUNIT_EXPECT_EQ_MSG(test, ave_sess_params(ctx, &p), 0, "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, p.bitrate, cases[i].want, "case %u", i);
		KUNIT_EXPECT_GE_MSG(test, p.bitrate_max, p.bitrate, "case %u", i);
		if (cases[i].mode == V4L2_MPEG_VIDEO_BITRATE_MODE_VBR)
			KUNIT_EXPECT_EQ_MSG(test, p.limit_bytes, cases[i].want / 4,
					    "case %u", i);
	}
}

/* The bit rate control is changed while the stream runs. */
static void ave_sess_live_bitrate_test(struct kunit *test)
{
	static const struct {
		u32 pixelformat, start, live, want;
		bool hevc_8k;
	} cases[] = {
		/* Starts at level 4 (12 Mbit/s), may go up to level 5.1. */
		{ V4L2_PIX_FMT_HEVC, 5000000, 30000000, 30000000 },
		{ V4L2_PIX_FMT_HEVC, 5000000, 50000000, 40000000 },
		{ V4L2_PIX_FMT_HEVC, 50000000, 100000000, 40000000 },
		{ V4L2_PIX_FMT_HEVC, 50000000, 5000000, 5000000 },
		{ V4L2_PIX_FMT_HEVC, 5000000, 100000000, 100000000, true },
		{ V4L2_PIX_FMT_H264, 5000000, 100000000, 100000000 },
	};
	struct ave_variant *variant = kunit_kzalloc(test, sizeof(*variant), GFP_KERNEL);
	struct ave_dev *ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, variant);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	ave->layout = &ave_layout_9003_78_0;
	ave->variant = variant;

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct ave_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
		struct ave_session *sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, ctx);
		KUNIT_ASSERT_NOT_NULL(test, sess);
		variant->hevc_8k = cases[i].hevc_8k;
		ctx->ave = ave;
		ctx->sess = sess;
		ctx->src_fmt.pixelformat = V4L2_PIX_FMT_NV12;
		ctx->src_fmt.width = 1920;
		ctx->src_fmt.height = 1080;
		ctx->dst_fmt.pixelformat = cases[i].pixelformat;
		ctx->timeperframe = (struct v4l2_fract){ 1, 30 };
		ctx->h264_profile = V4L2_MPEG_VIDEO_H264_PROFILE_MAIN;
		ctx->bitrate_mode = V4L2_MPEG_VIDEO_BITRATE_MODE_VBR;
		ctx->bitrate = cases[i].start;

		KUNIT_ASSERT_EQ_MSG(test, ave_sess_params(ctx, &sess->p), 0, "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, ave_sess_frame_bitrate(ctx), sess->p.bitrate,
				    "case %u", i);
		ctx->bitrate = cases[i].live;
		KUNIT_EXPECT_EQ_MSG(test, ave_sess_frame_bitrate(ctx), cases[i].want,
				    "case %u", i);
	}
}

static void ave_sess_level_and_fps_guard_test(struct kunit *test)
{
	struct ave_params p = {
		.codec = AVE_CODEC_H264,
		.width = 1920,
		.height = 1080,
		.cw = 1920,
		.ch = 1088,
		.mbs = (1920 / 16) * (1088 / 16),
		.fps_num = 30,
		.fps_den = 1,
		.bitrate = 8000000,
	};
	struct ave_dev *ave;
	struct ave_ctx *ctx;
	struct ave_variant *variant;
	struct ave_params out = {};

	/* Out-of-range requested level index must be rejected. */
	KUNIT_EXPECT_EQ(test, ave_pick_level(&p, ARRAY_SIZE(ave_h264_levels), false),
			-EINVAL);
	p.codec = AVE_CODEC_HEVC;
	KUNIT_EXPECT_EQ(test, ave_pick_level(&p, AVE_HEVC_DEFAULT_LEVELS, false),
			-EINVAL);

	/* Zero fps_den or fps_num must fail with -EINVAL (no div-by-zero). */
	p.fps_den = 0;
	KUNIT_EXPECT_EQ(test, ave_pick_level(&p, 0, false), -EINVAL);
	p.fps_den = 1;
	p.fps_num = 0;
	KUNIT_EXPECT_EQ(test, ave_pick_level(&p, 0, false), -EINVAL);

	/* Valid params select a level within 1..ARRAY_SIZE. */
	p.fps_num = 30;
	KUNIT_EXPECT_GT(test, ave_pick_level(&p, 0, false), 0);
	KUNIT_EXPECT_LE(test, ave_pick_level(&p, 0, false),
			AVE_HEVC_DEFAULT_LEVELS);

	/* 8K needs a level above 5.1, which only hevc_8k variants have. */
	p.width = 7680;
	p.height = 4320;
	p.cw = 7680;
	p.ch = 4320;
	KUNIT_EXPECT_EQ(test, ave_pick_level(&p, 0, false), -EINVAL);
	KUNIT_EXPECT_GT(test, ave_pick_level(&p, 0, true), AVE_HEVC_DEFAULT_LEVELS);
	KUNIT_EXPECT_EQ(test, ave_pick_level(&p, ARRAY_SIZE(ave_hevc_levels), true),
			-EINVAL);

	/* ave_sess_params() must reject zero timeperframe numerator/denominator. */
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	variant = kunit_kzalloc(test, sizeof(*variant), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, variant);

	ave->layout = &ave_layout_6070_11_1;
	ave->variant = variant;
	ctx->ave = ave;
	ctx->src_fmt.width = 1920;
	ctx->src_fmt.height = 1080;
	ctx->src_fmt.pixelformat = V4L2_PIX_FMT_NV12;
	ctx->dst_fmt.pixelformat = V4L2_PIX_FMT_H264;
	ctx->timeperframe = (struct v4l2_fract){ .numerator = 0, .denominator = 30 };
	KUNIT_EXPECT_EQ(test, ave_sess_params(ctx, &out), -EINVAL);

	ctx->timeperframe = (struct v4l2_fract){ .numerator = 1, .denominator = 0 };
	KUNIT_EXPECT_EQ(test, ave_sess_params(ctx, &out), -EINVAL);
}

static void ave_sess_reply_done_fifo_cap_test(struct kunit *test)
{
	struct device *dev;
	struct ave_dev *ave;
	struct ave_ctx *ctx;
	struct ave_session *sess;
	struct ave_reply reply = {
		.op = AVE_OP_PROCESS,
		.client = 99,
		.status = 0,
		.bytes = 0x50,
	};

	dev = kunit_device_register(test, "ave-sess-fifo-test");
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, sess);

	ave->dev = dev;
	ave->layout = &ave_layout_6070_11_1;
	ave_usage_init(&ave->usage);
	ave->sessions[0] = ctx;
	ctx->ave = ave;
	ctx->sess = sess;
	sess->client = 99;
	sess->p.slots = 3;
	reply.subtype = ave->layout->process_subtype + 2;

	/* Fill done_fifo to capacity and verify new reply is dropped intact. */
	for (unsigned int i = 0; i < AVE_MAX_SLOTS; i++)
		sess->done_fifo[i] = i;
	sess->done_head = 0;
	sess->done_count = AVE_MAX_SLOTS;
	sess->slot[2].busy = true;
	sess->busy = 1;
	atomic_set(&ctx->ready, AVE_MAX_SLOTS);

	ave_sess_reply(ave, &reply);
	KUNIT_EXPECT_EQ(test, sess->done_count, (unsigned int)AVE_MAX_SLOTS);
	KUNIT_EXPECT_EQ(test, sess->done_fifo[0], (u8)0);
	KUNIT_EXPECT_TRUE(test, sess->slot[2].busy);
	KUNIT_EXPECT_FALSE(test, sess->slot[2].done);
	KUNIT_EXPECT_EQ(test, sess->busy, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->ready), AVE_MAX_SLOTS);

	/* Once one FIFO slot opens, the reply succeeds cleanly. */
	sess->done_count = AVE_MAX_SLOTS - 1;
	ave_sess_reply(ave, &reply);
	KUNIT_EXPECT_EQ(test, sess->done_count, (unsigned int)AVE_MAX_SLOTS);
	KUNIT_EXPECT_EQ(test, sess->done_fifo[AVE_MAX_SLOTS - 1], (u8)2);
	KUNIT_EXPECT_FALSE(test, sess->slot[2].busy);
	KUNIT_EXPECT_TRUE(test, sess->slot[2].done);
	KUNIT_EXPECT_EQ(test, sess->busy, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->ready), AVE_MAX_SLOTS + 1);
}

/* Held frames are flushed after a pause, but not while a large one is coded. */
static void ave_sess_starved_test(struct kunit *test)
{
	struct ave_session *sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, sess);
	sess->busy = 1;
	sess->handed = true;
	sess->p.bframes = 3;
	sess->progress = jiffies - msecs_to_jiffies(2 * AVE_STARVE_MS);
	KUNIT_EXPECT_TRUE(test, ave_sess_starved(sess));

	/* Frames take 60 ms: 100 ms without an answer is no pause yet. */
	sess->answer_time = msecs_to_jiffies(60);
	KUNIT_EXPECT_FALSE(test, ave_sess_starved(sess));
	sess->progress = jiffies - msecs_to_jiffies(3 * AVE_STARVE_MS);
	KUNIT_EXPECT_TRUE(test, ave_sess_starved(sess));

	/* One slow answer must not hold frames back for good. */
	sess->answer_time = msecs_to_jiffies(5000);
	KUNIT_EXPECT_FALSE(test, ave_sess_starved(sess));
	sess->progress = jiffies - msecs_to_jiffies(2 * AVE_STARVE_MAX_MS);
	KUNIT_EXPECT_TRUE(test, ave_sess_starved(sess));

	/* One Complete per pause, and none when no frame can be held. */
	sess->nudged = true;
	KUNIT_EXPECT_FALSE(test, ave_sess_starved(sess));
	sess->nudged = false;
	sess->p.bframes = 0;
	KUNIT_EXPECT_FALSE(test, ave_sess_starved(sess));
}

static void ave_sess_find_params_test(struct kunit *test)
{
	/* Real H.264 High@L4.0 SPS + PPS prefix from AVE metadata. */
	static const u8 h264_params[] = {
		0x00, 0x00, 0x00, 0x01, 0x27, 0x64, 0x00, 0x28,
		0xac, 0x56, 0x80, 0x78, 0x02, 0x27, 0xe5, 0x84,
		0x00, 0x00, 0x00, 0x01, 0x28, 0xee, 0x3c, 0xb0,
	};
	/* Real H.264 Baseline@L3.1 SPS prefix. */
	static const u8 h264_base_sps[] = {
		0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x1f, 0xd9,
		0x00, 0xa0, 0x47, 0xfe,
	};
	/* Real HEVC Main 10@L4.0 VPS prefix (with EPB 0x03 bytes). */
	static const u8 hevc_vps[] = {
		0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01,
		0xff, 0xff, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00,
		0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
		0x78, 0xac, 0x09,
	};
	/* 32-bit LE counter table from #9158: 0x0701, 0x0875, 0x0990, 0x0a5e, 0x0935. */
	static const u32 counters_0701[] = {
		0x00000500, 0x00000701, 0x00000875, 0x00000990,
		0x00000a5e, 0x00000935,
	};
	/* Higher counter with non-zero nal_ref_idc (0x2701) must also be rejected. */
	static const u32 counters_2701[] = {
		0x00000500, 0x00002701, 0x00002875, 0x00002990,
	};
	/* Counter mimicking High profile header but invalid level_idc (0x75). */
	static const u8 bad_level[] = {
		0x00, 0x00, 0x01, 0x27, 0x64, 0x00, 0x75, 0xac, 0x56,
	};
	/* Counter mimicking High@L4.0 header but invalid log2_max_frame_num_minus4 (32). */
	static const u8 bad_rbsp[] = {
		0x00, 0x00, 0x01, 0x27, 0x64, 0x00, 0x28, 0xac, 0x04, 0x38,
	};
	/* Fake HEVC VPS counter table without 0xffff reserved word. */
	static const u8 bad_vps[] = {
		0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0x00,
		0x00, 0x02, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00,
	};
	struct device *dev;
	struct ave_dev *ave;
	struct ave_ctx *ctx;
	struct ave_session *sess;
	struct ave_fw_layout *layout;
	struct ave_sess_test_vb2 *dst;
	u8 *meta, *coded;
	bool key = false;

	meta = kunit_kzalloc(test, 0xc000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, meta);

	/* 1. Counter tables matching 00 00 01 07 or 00 00 01 27 are rejected. */
	for (size_t i = 0; i < ARRAY_SIZE(counters_0701); i++)
		put_unaligned_le32(counters_0701[i], meta + 0x300 + i * 4);
	KUNIT_EXPECT_EQ(test, ave_find_params(meta, 0xc000, false), -ENOENT);

	memset(meta, 0, 0xc000);
	for (size_t i = 0; i < ARRAY_SIZE(counters_2701); i++)
		put_unaligned_le32(counters_2701[i], meta + 0x300 + i * 4);
	KUNIT_EXPECT_EQ(test, ave_find_params(meta, 0xc000, false), -ENOENT);

	memset(meta, 0, 0xc000);
	memcpy(meta + 0x300, bad_level, sizeof(bad_level));
	KUNIT_EXPECT_EQ(test, ave_find_params(meta, 0xc000, false), -ENOENT);

	memset(meta, 0, 0xc000);
	memcpy(meta + 0x300, bad_rbsp, sizeof(bad_rbsp));
	KUNIT_EXPECT_EQ(test, ave_find_params(meta, 0xc000, false), -ENOENT);

	/* 2. Counter table before a real H.264 SPS is skipped to find the SPS. */
	memset(meta, 0, 0xc000);
	for (size_t i = 0; i < ARRAY_SIZE(counters_0701); i++)
		put_unaligned_le32(counters_0701[i], meta + 0x300 + i * 4);
	memcpy(meta + 0x600, h264_params, sizeof(h264_params));
	KUNIT_EXPECT_EQ(test, ave_find_params(meta, 0xc000, false), 0x600);

	/* 3. Baseline 3-byte start-code SPS is accepted. */
	memset(meta, 0, 0xc000);
	memcpy(meta + 0x401, h264_base_sps, sizeof(h264_base_sps));
	KUNIT_EXPECT_EQ(test, ave_find_params(meta, 0xc000, false), 0x400);

	/* 4. HEVC: reject fake VPS at AVE_META_PARAMS, accept real VPS there. */
	memset(meta, 0, 0xc000);
	memcpy(meta + AVE_META_PARAMS, bad_vps, sizeof(bad_vps));
	KUNIT_EXPECT_EQ(test, ave_find_params(meta, 0xc000, true), -ENOENT);

	memset(meta, 0, 0xc000);
	memcpy(meta + AVE_META_PARAMS, hevc_vps, sizeof(hevc_vps));
	KUNIT_EXPECT_EQ(test, ave_find_params(meta, 0xc000, true),
			AVE_META_PARAMS);

	/* 5. End-to-end: P-frame and later keyframe with counter tables keep cached SPS/PPS. */
	dev = kunit_device_register(test, "ave-sess-params-test");
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);
	layout = kunit_kzalloc(test, sizeof(*layout), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	coded = kunit_kzalloc(test, 16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, sess);
	KUNIT_ASSERT_NOT_NULL(test, layout);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, coded);

	layout->kind = AVE_LAYOUT_9003;
	layout->result[0].coded_bytes = 0x120;
	ave->dev = dev;
	ave->layout = layout;
	ctx->ave = ave;
	ctx->sess = sess;
	sess->p.codec = AVE_CODEC_H264;
	sess->p.coded_cap = 128;
	sess->p.rc_mode = AVE_RC_CQ;
	sess->p.fps_num = 30;
	sess->p.fps_den = 1;
	sess->slot[0].meta.cpu = meta;
	sess->slot[0].meta.size = 0xc000;
	sess->slot[0].coded.cpu = coded;
	sess->slot[0].coded.size = 16;

	/* Frame 0 (IDR): real SPS/PPS in meta are prepended and cached. */
	memset(meta, 0, 0xc000);
	put_unaligned_le32(8, meta + 0x120);
	memcpy(meta + 0x600, h264_params, sizeof(h264_params));
	coded[0] = 0;
	coded[1] = 0;
	coded[2] = 0;
	coded[3] = 1;
	coded[4] = 0x65; /* IDR slice */
	coded[5] = 0x88;
	coded[6] = 0x84;
	coded[7] = 0x21;
	ave_sess_test_init_dst(dst);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_TRUE(test, key);
	KUNIT_EXPECT_EQ(test, sess->param_sets_cache_len, sizeof(h264_params));
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(h264_params) + 8);
	KUNIT_EXPECT_MEMEQ(test, dst->payload, h264_params, sizeof(h264_params));

	/* Frame 1 (P-frame): counter table in meta must not prepend or poison cache. */
	memset(meta, 0, 0xc000);
	put_unaligned_le32(8, meta + 0x120);
	for (size_t i = 0; i < ARRAY_SIZE(counters_0701); i++)
		put_unaligned_le32(counters_0701[i], meta + 0x300 + i * 4);
	coded[4] = 0x41; /* non-IDR P slice */
	key = false;
	ave_sess_test_init_dst(dst);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_FALSE(test, key);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0), 8U);
	KUNIT_EXPECT_EQ(test, sess->param_sets_cache_len, sizeof(h264_params));
	KUNIT_EXPECT_MEMEQ(test, sess->param_sets_cache, h264_params,
			   sizeof(h264_params));

	/* Frame 2 (IDR without inline SPS/PPS): counter table ignored, cache replayed. */
	coded[4] = 0x65;
	key = false;
	ave_sess_test_init_dst(dst);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_TRUE(test, key);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			sizeof(h264_params) + 8);
	KUNIT_EXPECT_MEMEQ(test, dst->payload, h264_params, sizeof(h264_params));
}

#define AVE_CBR_TEST_LEN	1000	/* a picture of a still screen */

/* Pad one small picture and return its length. */
static size_t ave_cbr_test_frame(struct ave_ctx *ctx, u8 *out, u32 bitrate)
{
	return ave_sess_cbr_fill(ctx, bitrate, out, AVE_CBR_TEST_LEN, SZ_512K, false);
}

/*
 * A client lowers the bit rate of a CBR stream of small pictures. No picture
 * may be padded beyond its share of its own rate, whatever was left unused at
 * the higher rate, also when pictures of both rates are still in flight.
 */
static void ave_sess_cbr_rate_drop_test(struct kunit *test)
{
	static const enum ave_codec codecs[] = { AVE_CODEC_H264, AVE_CODEC_HEVC };
	static const u32 high = 8000000, low = 1000000;
	const u32 reordered[] = { low, high, high, high, low };
	struct device *dev;
	struct ave_dev *ave;
	struct ave_ctx *ctx;
	struct ave_session *sess;
	size_t total;
	u8 *out;

	dev = kunit_device_register(test, "ave-sess-cbr-test");
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);
	out = kunit_kzalloc(test, SZ_512K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, sess);
	KUNIT_ASSERT_NOT_NULL(test, out);

	ave->dev = dev;
	ctx->ave = ave;
	ctx->sess = sess;

	for (size_t c = 0; c < ARRAY_SIZE(codecs); c++) {
		memset(sess, 0, sizeof(*sess));
		sess->p.codec = codecs[c];
		sess->p.rc_mode = AVE_RC_CBR;
		sess->p.bitrate = high;
		sess->p.fps_num = 30;
		sess->p.fps_den = 1;

		/* A constant rate: all of it is sent, but for the first 0.5 s. */
		total = 0;
		for (unsigned int i = 0; i < 60; i++)
			total += ave_cbr_test_frame(ctx, out, high);
		KUNIT_EXPECT_EQ(test, total, 60 * (high / 240) - high / 16);

		/* The lower rate holds from its first picture on. */
		for (unsigned int i = 0; i < 30; i++)
			KUNIT_EXPECT_EQ(test, ave_cbr_test_frame(ctx, out, low),
					low / 240);

		/* With B-frames a picture of the new rate can come out first. */
		for (unsigned int i = 0; i < 60; i++)
			ave_cbr_test_frame(ctx, out, high);
		for (size_t i = 0; i < ARRAY_SIZE(reordered); i++)
			KUNIT_EXPECT_LE(test,
					ave_cbr_test_frame(ctx, out, reordered[i]),
					reordered[i] / 240);
	}
}

struct ave_test_sps_vui {
	bool vui_present;
	bool video_signal_type_present;
	u8 video_format;
	bool video_full_range;
	bool colour_description_present;
	u8 colour_primaries;
	u8 transfer_characteristics;
	u8 matrix_coefficients;
	bool timing_info_present;
	u32 num_units_in_tick;
	u32 time_scale;
	bool fixed_frame_rate;
	bool nal_hrd_present;
	bool br_present;
	s64 max_reorder;
	s64 max_dec_buf;
};

static bool ave_test_parse_sps_vui(const u8 *nal, size_t nal_len,
				   struct ave_test_sps_vui *out)
{
	struct ave_sps_reader r;
	s64 profile_idc, v, poc_type;
	int bit, nal_hrd, vcl_hrd;

	memset(out, 0, sizeof(*out));
	out->max_reorder = -1;
	out->max_dec_buf = -1;
	if (nal_len < 5 || (nal[0] & 0x9f) != 7 || !(nal[0] & 0x60))
		return false;
	if (!ave_sps_unescape(&r, nal + 1, nal_len - 1))
		return false;
	profile_idc = ave_sps_bits(&r, 8);
	if (profile_idc < 0 || ave_sps_bits(&r, 16) < 0 || ave_sps_ue(&r) < 0)
		return false;
	if (ave_h264_high_profile(profile_idc)) {
		s64 chroma = ave_sps_ue(&r);

		if (chroma < 0 || chroma > 3)
			return false;
		if (chroma == 3 && ave_sps_bit(&r) < 0)
			return false;
		if (ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0 ||
		    ave_sps_bit(&r) < 0)
			return false;
		bit = ave_sps_bit(&r);
		if (bit < 0)
			return false;
		if (bit) {
			unsigned int count = chroma != 3 ? 8 : 12;

			for (unsigned int i = 0; i < count; i++) {
				bit = ave_sps_bit(&r);
				if (bit < 0)
					return false;
				if (bit && !ave_sps_skip_scaling_list(&r, i < 6 ? 16 : 64))
					return false;
			}
		}
	}
	if (ave_sps_ue(&r) < 0)
		return false;
	poc_type = ave_sps_ue(&r);
	if (poc_type == 0) {
		if (ave_sps_ue(&r) < 0)
			return false;
	} else if (poc_type == 1) {
		s64 n;

		if (ave_sps_bit(&r) < 0 || !ave_sps_se(&r, NULL) || !ave_sps_se(&r, NULL))
			return false;
		n = ave_sps_ue(&r);
		if (n < 0 || n > 255)
			return false;
		for (s64 i = 0; i < n; i++)
			if (!ave_sps_se(&r, NULL))
				return false;
	} else if (poc_type != 2) {
		return false;
	}
	if (ave_sps_ue(&r) < 0 || ave_sps_bit(&r) < 0 ||
	    ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0)
		return false;
	bit = ave_sps_bit(&r);
	if (bit < 0 || (!bit && ave_sps_bit(&r) < 0))
		return false;
	if (ave_sps_bit(&r) < 0)
		return false;
	bit = ave_sps_bit(&r);
	if (bit < 0)
		return false;
	if (bit) {
		for (unsigned int i = 0; i < 4; i++)
			if (ave_sps_ue(&r) < 0)
				return false;
	}
	bit = ave_sps_bit(&r);
	if (bit < 0)
		return false;
	out->vui_present = bit != 0;
	if (!bit)
		return ave_sps_trailing_valid(&r);
	bit = ave_sps_bit(&r);
	if (bit < 0)
		return false;
	if (bit) {
		v = ave_sps_bits(&r, 8);
		if (v < 0 || (v == 255 && ave_sps_bits(&r, 32) < 0))
			return false;
	}
	bit = ave_sps_bit(&r);
	if (bit < 0 || (bit && ave_sps_bit(&r) < 0))
		return false;
	bit = ave_sps_bit(&r);
	if (bit < 0)
		return false;
	out->video_signal_type_present = bit != 0;
	if (bit) {
		v = ave_sps_bits(&r, 3);
		if (v < 0)
			return false;
		out->video_format = v;
		bit = ave_sps_bit(&r);
		if (bit < 0)
			return false;
		out->video_full_range = bit != 0;
		bit = ave_sps_bit(&r);
		if (bit < 0)
			return false;
		out->colour_description_present = bit != 0;
		if (bit) {
			s64 prim = ave_sps_bits(&r, 8);
			s64 xfer = ave_sps_bits(&r, 8);
			s64 mat = ave_sps_bits(&r, 8);

			if (prim < 0 || xfer < 0 || mat < 0)
				return false;
			out->colour_primaries = prim;
			out->transfer_characteristics = xfer;
			out->matrix_coefficients = mat;
		}
	}
	bit = ave_sps_bit(&r);
	if (bit < 0 || (bit && (ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0)))
		return false;
	bit = ave_sps_bit(&r);
	if (bit < 0)
		return false;
	out->timing_info_present = bit != 0;
	if (bit) {
		s64 units = ave_sps_bits(&r, 32);
		s64 scale = ave_sps_bits(&r, 32);

		bit = ave_sps_bit(&r);
		if (units < 0 || scale < 0 || bit < 0)
			return false;
		out->num_units_in_tick = units;
		out->time_scale = scale;
		out->fixed_frame_rate = bit != 0;
	}
	nal_hrd = ave_sps_bit(&r);
	if (nal_hrd < 0 || (nal_hrd && !ave_sps_skip_hrd(&r)))
		return false;
	out->nal_hrd_present = nal_hrd != 0;
	vcl_hrd = ave_sps_bit(&r);
	if (vcl_hrd < 0 || (vcl_hrd && !ave_sps_skip_hrd(&r)))
		return false;
	if ((nal_hrd || vcl_hrd) && ave_sps_bit(&r) < 0)
		return false;
	if (ave_sps_bit(&r) < 0)
		return false;
	bit = ave_sps_bit(&r);
	if (bit < 0)
		return false;
	out->br_present = bit != 0;
	if (!bit)
		return ave_sps_trailing_valid(&r);
	if (ave_sps_bit(&r) < 0 || ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0 ||
	    ave_sps_ue(&r) < 0 || ave_sps_ue(&r) < 0)
		return false;
	out->max_reorder = ave_sps_ue(&r);
	out->max_dec_buf = ave_sps_ue(&r);
	return out->max_reorder >= 0 && out->max_dec_buf >= 0 &&
	       ave_sps_trailing_valid(&r);
}

static bool ave_test_parse_sps_vui_reorder(const u8 *nal, size_t nal_len,
					   bool *vui_present, bool *br_present,
					   s64 *max_reorder, s64 *max_dec_buf)
{
	struct ave_test_sps_vui info;

	if (!ave_test_parse_sps_vui(nal, nal_len, &info)) {
		*vui_present = info.vui_present;
		*br_present = info.br_present;
		*max_reorder = info.max_reorder;
		*max_dec_buf = info.max_dec_buf;
		return false;
	}
	*vui_present = info.vui_present;
	*br_present = info.br_present;
	*max_reorder = info.max_reorder;
	*max_dec_buf = info.max_dec_buf;
	return true;
}

static bool ave_test_w_bits(struct ave_sps_writer *w, u32 val, unsigned int n)
{
	for (unsigned int i = n; i > 0; i--)
		if (!ave_sps_w_bit(w, (val >> (i - 1)) & 1))
			return false;
	return true;
}

static void ave_sess_h264_zero_reorder_vui_test(struct kunit *test)
{
	/* Real T8122 Main@L3.1 720p30 SPS captured with B_FRAMES=0 (ref=1). */
	static const u8 sps_b0[] = {
		0x27, 0x4d, 0x00, 0x1f, 0xab, 0x40, 0x28, 0x02, 0xdc, 0x80,
	};
	/* Rewritten T8122 B=0 SPS with MV default 15/15 and max_num_reorder_frames=0. */
	static const u8 sps_b0_expected[] = {
		0x27, 0x4d, 0x00, 0x1f, 0xab, 0x40, 0x28,
		0x02, 0xdd, 0x00, 0xf0, 0x80, 0x42, 0xa0,
	};
	/* Real T8122 Main@L3.1 720p30 SPS captured with B_FRAMES=3 (ref=4). */
	static const u8 sps_b3[] = {
		0x27, 0x4d, 0x00, 0x1f, 0xab, 0x28, 0x0a, 0x00, 0xb7, 0x20,
	};
	static const u8 pps[] = { 0x00, 0x00, 0x00, 0x01, 0x28, 0xee, 0x3c, 0xb0 };
	static const u8 idr[] = { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 };
	u8 rewritten[AVE_SPS_OUT_NAL_MAX], with_vui[AVE_SPS_OUT_NAL_MAX];
	struct ave_test_sps_vui parsed;
	struct ave_sps_reader rd;
	struct ave_sps_writer wr;
	struct device *dev;
	struct ave_dev *ave;
	struct ave_ctx *ctx;
	struct ave_session *sess;
	struct ave_fw_layout *layout;
	struct ave_sess_test_vb2 *dst;
	u8 *meta, *coded;
	bool vui, br, key = false;
	s64 reorder, dec_buf;
	size_t n, vui_len, total;

	/* 1. T8122 B=0 sample gets VUI with max_num_reorder_frames=0, dec_buf=1. */
	n = ave_h264_sps_zero_reorder(sps_b0, sizeof(sps_b0),
				      rewritten, sizeof(rewritten));
	KUNIT_ASSERT_EQ(test, n, sizeof(sps_b0_expected));
	KUNIT_EXPECT_MEMEQ(test, rewritten, sps_b0_expected,
			   sizeof(sps_b0_expected));
	KUNIT_EXPECT_TRUE(test, ave_test_parse_sps_vui_reorder(
		rewritten, n, &vui, &br, &reorder, &dec_buf));
	KUNIT_EXPECT_TRUE(test, vui);
	KUNIT_EXPECT_TRUE(test, br);
	KUNIT_EXPECT_EQ(test, reorder, 0LL);
	KUNIT_EXPECT_EQ(test, dec_buf, 1LL);
	/* Idempotent on already-patched SPS. */
	KUNIT_EXPECT_EQ(test, ave_h264_sps_zero_reorder(
		rewritten, n, with_vui, sizeof(with_vui)), 0UL);

	/* 2. Existing VUI with colour description + timing + NAL HRD survives
	 *    bitstream_restriction append (bitstream_restriction_flag=0 -> 1).
	 */
	KUNIT_ASSERT_TRUE(test, ave_sps_unescape(&rd, sps_b0 + 1, sizeof(sps_b0) - 1));
	memset(&wr, 0, sizeof(wr));
	KUNIT_ASSERT_TRUE(test, ave_sps_w_copy_bits(&wr, rd.b, 63));
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* vui_parameters_present */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* aspect_ratio */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* overscan */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* video_signal_type */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 5, 3)); /* video_format */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* video_full_range */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* colour_description */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 1, 8));  /* BT.709 primaries */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 13, 8)); /* sRGB transfer */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 1, 8));  /* BT.709 matrix */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* chroma_loc */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* timing_info_present */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 1, 32));
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 60, 32));
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* fixed_frame_rate */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* nal_hrd_present */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 0));  /* cpb_cnt_minus1 */
	for (int i = 0; i < 8; i++)
		KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* scales */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 99)); /* bit_rate_value_minus1 */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 50)); /* cpb_size_value_minus1 */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* cbr_flag */
	for (int i = 0; i < 20; i++)
		KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* delay lengths */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* vcl_hrd_present */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* low_delay_hrd_flag */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* pic_struct_present */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* bitstream_restriction=0 */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_trailing(&wr));
	vui_len = ave_sps_escape_nal(with_vui, sizeof(with_vui), sps_b0[0],
				     wr.b, wr.bit_len / 8);
	KUNIT_ASSERT_GT(test, vui_len, 0UL);
	n = ave_h264_sps_zero_reorder(with_vui, vui_len,
				      rewritten, sizeof(rewritten));
	KUNIT_ASSERT_GT(test, n, vui_len);
	KUNIT_EXPECT_TRUE(test, ave_test_parse_sps_vui(rewritten, n, &parsed));
	KUNIT_EXPECT_TRUE(test, parsed.vui_present);
	KUNIT_EXPECT_TRUE(test, parsed.video_signal_type_present);
	KUNIT_EXPECT_EQ(test, parsed.video_format, (u8)5);
	KUNIT_EXPECT_TRUE(test, parsed.video_full_range);
	KUNIT_EXPECT_TRUE(test, parsed.colour_description_present);
	KUNIT_EXPECT_EQ(test, parsed.colour_primaries, (u8)1);
	KUNIT_EXPECT_EQ(test, parsed.transfer_characteristics, (u8)13);
	KUNIT_EXPECT_EQ(test, parsed.matrix_coefficients, (u8)1);
	KUNIT_EXPECT_TRUE(test, parsed.timing_info_present);
	KUNIT_EXPECT_EQ(test, parsed.num_units_in_tick, 1U);
	KUNIT_EXPECT_EQ(test, parsed.time_scale, 60U);
	KUNIT_EXPECT_TRUE(test, parsed.fixed_frame_rate);
	KUNIT_EXPECT_TRUE(test, parsed.nal_hrd_present);
	KUNIT_EXPECT_TRUE(test, parsed.br_present);
	KUNIT_EXPECT_EQ(test, parsed.max_reorder, 0LL);
	KUNIT_EXPECT_EQ(test, parsed.max_dec_buf, 1LL);

	/* 3. End-to-end ave_sess_output: B=0 rewrites + caches, B=3 leaves untouched,
	 *    inline repeated SPS is rewritten, and tight room leaves untouched safely.
	 */
	dev = kunit_device_register(test, "ave-sess-reorder-vui-test");
	ave = kunit_kzalloc(test, sizeof(*ave), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	sess = kunit_kzalloc(test, sizeof(*sess), GFP_KERNEL);
	layout = kunit_kzalloc(test, sizeof(*layout), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	meta = kunit_kzalloc(test, 0x1000, GFP_KERNEL);
	coded = kunit_kzalloc(test, 128, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, ave);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, sess);
	KUNIT_ASSERT_NOT_NULL(test, layout);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, meta);
	KUNIT_ASSERT_NOT_NULL(test, coded);

	layout->kind = AVE_LAYOUT_9003;
	layout->result[0].coded_bytes = 0x120;
	ave->dev = dev;
	ave->layout = layout;
	ctx->ave = ave;
	ctx->sess = sess;
	sess->p.codec = AVE_CODEC_H264;
	sess->p.coded_cap = 128;
	sess->p.rc_mode = AVE_RC_CQ;
	sess->p.fps_num = 30;
	sess->p.fps_den = 1;
	sess->slot[0].meta.cpu = meta;
	sess->slot[0].meta.size = 0x1000;
	sess->slot[0].coded.cpu = coded;
	sess->slot[0].coded.size = 128;

	/* 3a. B=3 (reorder_off=false, bframes=true): SPS untouched. */
	sess->p.reorder_off = false;
	sess->p.bframes = true;
	memset(meta, 0, 0x1000);
	put_unaligned_le32(sizeof(idr), meta + 0x120);
	meta[0x600] = 0; meta[0x601] = 0; meta[0x602] = 0; meta[0x603] = 1;
	memcpy(meta + 0x604, sps_b3, sizeof(sps_b3));
	memcpy(meta + 0x604 + sizeof(sps_b3), pps, sizeof(pps));
	memcpy(coded, idr, sizeof(idr));
	ave_sess_test_init_dst(dst);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			4 + sizeof(sps_b3) + sizeof(pps) + sizeof(idr));
	KUNIT_EXPECT_MEMEQ(test, dst->payload + 4, sps_b3, sizeof(sps_b3));

	/* 3b. B=0 (reorder_off=true, bframes=false): SPS rewritten and cached for repeat. */
	sess->p.reorder_off = true;
	sess->p.bframes = false;
	sess->param_sets_cache_len = 0;
	memset(meta, 0, 0x1000);
	put_unaligned_le32(sizeof(idr), meta + 0x120);
	meta[0x600] = 0; meta[0x601] = 0; meta[0x602] = 0; meta[0x603] = 1;
	memcpy(meta + 0x604, sps_b0, sizeof(sps_b0));
	memcpy(meta + 0x604 + sizeof(sps_b0), pps, sizeof(pps));
	ave_sess_test_init_dst(dst);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	total = vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0);
	KUNIT_ASSERT_GT(test, total, 4 + sizeof(sps_b0) + sizeof(pps) + sizeof(idr));
	KUNIT_EXPECT_TRUE(test, ave_test_parse_sps_vui_reorder(
		dst->payload + 4, total - 4 - sizeof(pps) - sizeof(idr),
		&vui, &br, &reorder, &dec_buf));
	KUNIT_EXPECT_TRUE(test, vui);
	KUNIT_EXPECT_TRUE(test, br);
	KUNIT_EXPECT_EQ(test, reorder, 0LL);
	KUNIT_EXPECT_EQ(test, dec_buf, 1LL);
	/* Repeated keyframe with empty meta replays patched SPS from cache. */
	memset(meta, 0, 0x1000);
	put_unaligned_le32(sizeof(idr), meta + 0x120);
	ave_sess_test_init_dst(dst);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0), total);

	/* 3c. Inline repeated SPS inside coded payload (no meta params). */
	sess->param_sets_cache_len = 0;
	memset(meta, 0, 0x1000);
	coded[0] = 0; coded[1] = 0; coded[2] = 0; coded[3] = 1;
	memcpy(coded + 4, sps_b0, sizeof(sps_b0));
	memcpy(coded + 4 + sizeof(sps_b0), pps, sizeof(pps));
	memcpy(coded + 4 + sizeof(sps_b0) + sizeof(pps), idr, sizeof(idr));
	put_unaligned_le32(4 + sizeof(sps_b0) + sizeof(pps) + sizeof(idr),
			   meta + 0x120);
	ave_sess_test_init_dst(dst);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0), total);
	KUNIT_EXPECT_TRUE(test, ave_test_parse_sps_vui_reorder(
		dst->payload + 4, total - 4 - sizeof(pps) - sizeof(idr),
		&vui, &br, &reorder, &dec_buf));
	KUNIT_EXPECT_EQ(test, reorder, 0LL);

	/* 3d. Tight capacity: exact-fit buffer leaves SPS untouched without -EPROTO. */
	ave_sess_test_init_dst(dst);
	dst->vbuf.vb2_buf.planes[0].length =
		4 + sizeof(sps_b0) + sizeof(pps) + sizeof(idr);
	KUNIT_EXPECT_EQ(test, ave_sess_output(ctx, 0, &dst->vbuf, &key), 0);
	KUNIT_EXPECT_EQ(test, vb2_get_plane_payload(&dst->vbuf.vb2_buf, 0),
			4 + sizeof(sps_b0) + sizeof(pps) + sizeof(idr));
	KUNIT_EXPECT_MEMEQ(test, dst->payload + 4, sps_b0, sizeof(sps_b0));

	/* 4. Existing bitstream_restriction_flag=1 preserves colour description and
	 *    larger max_dec_frame_buffering when zeroing max_num_reorder_frames.
	 */
	KUNIT_ASSERT_TRUE(test, ave_sps_unescape(&rd, sps_b0 + 1, sizeof(sps_b0) - 1));
	memset(&wr, 0, sizeof(wr));
	KUNIT_ASSERT_TRUE(test, ave_sps_w_copy_bits(&wr, rd.b, 63));
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* vui_parameters_present */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* aspect_ratio */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* overscan */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* video_signal_type */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 5, 3)); /* video_format */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* video_full_range */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* colour_description */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 1, 8)); /* BT.709 primaries */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 1, 8)); /* BT.709 transfer */
	KUNIT_ASSERT_TRUE(test, ave_test_w_bits(&wr, 1, 8)); /* BT.709 matrix */
	for (int i = 0; i < 5; i++)
		KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* chroma..pic_struct */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* bitstream_restriction=1 */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* mv_over_pic_boundaries */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 0));  /* max_bytes_per_pic_denom */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 0));  /* max_bits_per_mb_denom */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 15)); /* log2_max_mv_length_h */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 15)); /* log2_max_mv_length_v */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 2));  /* max_num_reorder_frames */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 4));  /* max_dec_frame_buffering */
	KUNIT_ASSERT_TRUE(test, ave_sps_w_trailing(&wr));
	vui_len = ave_sps_escape_nal(with_vui, sizeof(with_vui), sps_b0[0],
				     wr.b, wr.bit_len / 8);
	KUNIT_ASSERT_GT(test, vui_len, 0UL);
	n = ave_h264_sps_zero_reorder(with_vui, vui_len,
				      rewritten, sizeof(rewritten));
	KUNIT_ASSERT_GT(test, n, 0UL);
	KUNIT_EXPECT_TRUE(test, ave_test_parse_sps_vui(rewritten, n, &parsed));
	KUNIT_EXPECT_TRUE(test, parsed.video_signal_type_present);
	KUNIT_EXPECT_EQ(test, parsed.video_format, (u8)5);
	KUNIT_EXPECT_FALSE(test, parsed.video_full_range);
	KUNIT_EXPECT_TRUE(test, parsed.colour_description_present);
	KUNIT_EXPECT_EQ(test, parsed.colour_primaries, (u8)1);
	KUNIT_EXPECT_EQ(test, parsed.transfer_characteristics, (u8)1);
	KUNIT_EXPECT_EQ(test, parsed.matrix_coefficients, (u8)1);
	KUNIT_EXPECT_EQ(test, parsed.max_reorder, 0LL);
	KUNIT_EXPECT_EQ(test, parsed.max_dec_buf, 4LL);

	/* 5. Invalid EPB sequences fail closed (ITU-T H.264 7.4.1). */
	{
		static const u8 bad_00[] = { 0x4d, 0x00, 0x00, 0x00, 0x1f };
		static const u8 bad_01[] = { 0x4d, 0x00, 0x00, 0x01, 0x1f };
		static const u8 bad_02[] = { 0x4d, 0x00, 0x00, 0x02, 0x1f };
		static const u8 bad_03_hi[] = { 0x4d, 0x00, 0x00, 0x03, 0x04 };
		static const u8 bad_03_eof[] = { 0x4d, 0x00, 0x00, 0x03 };

		KUNIT_EXPECT_FALSE(test, ave_sps_unescape(&rd, bad_00, sizeof(bad_00)));
		KUNIT_EXPECT_FALSE(test, ave_sps_unescape(&rd, bad_01, sizeof(bad_01)));
		KUNIT_EXPECT_FALSE(test, ave_sps_unescape(&rd, bad_02, sizeof(bad_02)));
		KUNIT_EXPECT_FALSE(test, ave_sps_unescape(&rd, bad_03_hi, sizeof(bad_03_hi)));
		KUNIT_EXPECT_FALSE(test, ave_sps_unescape(&rd, bad_03_eof, sizeof(bad_03_eof)));
	}

	/* 6. poc_type == 2 already implies zero reordering: no rewrite. */
	{
		memset(&wr, 0, sizeof(wr));
		for (int i = 7; i >= 0; i--)
			KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, (77U >> i) & 1));
		for (int i = 0; i < 8; i++)
			KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0));
		for (int i = 7; i >= 0; i--)
			KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, (31U >> i) & 1));
		KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 0)); /* sps_id */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 0)); /* log2_max_frame_num */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 2)); /* poc_type = 2 */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 1)); /* max_ref */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* gaps */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 79)); /* width */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_ue(&wr, 44)); /* height */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* frame_mbs_only */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 1)); /* direct_8x8 */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* crop */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_bit(&wr, 0)); /* vui=0 */
		KUNIT_ASSERT_TRUE(test, ave_sps_w_trailing(&wr));
		vui_len = ave_sps_escape_nal(with_vui, sizeof(with_vui), sps_b0[0],
					     wr.b, wr.bit_len / 8);
		KUNIT_ASSERT_GT(test, vui_len, 0UL);
		KUNIT_EXPECT_EQ(test, ave_h264_sps_zero_reorder(
			with_vui, vui_len, rewritten, sizeof(rewritten)), 0UL);
	}
}

static struct kunit_case ave_sess_kunit_cases[] = {
	KUNIT_CASE(ave_sess_starved_test),
	KUNIT_CASE(ave_sess_dump_bounds_test),
	KUNIT_CASE(ave_sess_output_bounds_test),
	KUNIT_CASE(ave_sess_6070_param_sets_test),
	KUNIT_CASE(ave_sess_mctf_borrow_rollback_test),
	KUNIT_CASE(ave_sess_bitrate_cap_test),
	KUNIT_CASE(ave_sess_live_bitrate_test),
	KUNIT_CASE(ave_sess_level_and_fps_guard_test),
	KUNIT_CASE(ave_sess_reply_done_fifo_cap_test),
	KUNIT_CASE(ave_sess_find_params_test),
	KUNIT_CASE(ave_sess_cbr_rate_drop_test),
	KUNIT_CASE(ave_sess_h264_zero_reorder_vui_test),
	{}
};

static struct kunit_suite ave_sess_kunit_suite = {
	.name = "apple-ave-sess",
	.test_cases = ave_sess_kunit_cases,
};

kunit_test_suite(ave_sess_kunit_suite);
#endif /* CONFIG_VIDEO_APPLE_AVE_KUNIT_TEST */
