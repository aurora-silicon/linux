/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Apple AVD VPU codec driver
 *
 * Copyright The Asahi Linux Contributors
 * Copyright 2023 Eileen Yoon <eyn@gmx.com>
 *
 * Copyright (C) 2019 Collabora, Ltd.
 *	Boris Brezillon <boris.brezillon@collabora.com>
 * Copyright (C) 2021 Collabora, Ltd.
 *	Andrzej Pietrasiewicz <andrzej.p@collabora.com>
 *
 * Copyright (C) 2016 Rockchip Electronics Co., Ltd.
 *	Alpha Lin <Alpha.Lin@rock-chips.com>
 */

#include <kunit/visibility.h>
#include <linux/unaligned.h>

#include <media/v4l2-vp9.h>
#include <media/videobuf2-dma-contig.h>

#include "avd.h"
#include "avd-apple-t6040.h"
#include "avd-inst.h"

#define VP9_Q_IDX(v)	FIELD_PREP(GENMASK(31, 15), v)
#define VP9_Q_DC_Y(v)	FIELD_PREP(GENMASK(14, 10), v)
#define VP9_Q_DC_UV(v)	FIELD_PREP(GENMASK(9, 5), v)
#define VP9_Q_AC_UV(v)	FIELD_PREP(GENMASK(4, 0), v)

#define VP9_LF_SHARPNESS(v)	FIELD_PREP(GENMASK(31, 28), v)
#define VP9_LF_REF0(v)		FIELD_PREP(GENMASK(27, 21), v)
#define VP9_LF_REF1(v)		FIELD_PREP(GENMASK(20, 14), v)
#define VP9_LF_REF2(v)		FIELD_PREP(GENMASK(13, 7), v)
#define VP9_LF_REF3(v)		FIELD_PREP(GENMASK(6, 0), v)

#define VP9_LF_LV(v)	FIELD_PREP(GENMASK(31, 14), v)
#define VP9_LF_MODE0(v)	FIELD_PREP(GENMASK(13, 7), v)
#define VP9_LF_MODE1(v)	FIELD_PREP(GENMASK(6, 0), v)

#define VP9_FEAT_LVL_ALT_Q_EN(v)	FIELD_PREP(BIT(21), !!(v))
#define VP9_FEAT_LVL_ALT_Q(v)		FIELD_PREP(GENMASK(20, 12), v)
#define VP9_FEAT_LVL_ALT_L_EN(v)	FIELD_PREP(BIT(11), !!(v))
#define VP9_FEAT_LVL_ALT_L(v)		FIELD_PREP(GENMASK(10, 4), v)
#define VP9_FEAT_LVL_REF_FRAME_EN(v)	FIELD_PREP(BIT(3), !!(v))
#define VP9_FEAT_LVL_REF_FRAME(v)	FIELD_PREP(GENMASK(2, 1), v)
#define VP9_FEAT_LVL_SKIP_EN(v)		FIELD_PREP(BIT(0), !!(v))
#define VP9_FEAT_LVL_SKIP(v)

#define VP9_REF_SEL_LAST(v)	FIELD_PREP(GENMASK(2, 0), v)
#define VP9_REF_BIAS_LAST(v)	FIELD_PREP(BIT(3), !!(v))
#define VP9_REF_SEL_GOLDEN(v)	FIELD_PREP(GENMASK(6, 4), v)
#define VP9_REF_BIAS_GOLDEN(v)	FIELD_PREP(BIT(7), !!(v))
#define VP9_REF_SEL_ALT(v)	FIELD_PREP(GENMASK(10, 8), v)
#define VP9_REF_BIAS_ALT(v)	FIELD_PREP(BIT(11), !!(v))
#define VP9_REFERENCE_MODE(v)	FIELD_PREP(GENMASK(13, 12), v)
#define VP9_PARALLEL_DEC(v)	FIELD_PREP(BIT(14), !!(v))
#define VP9_REFRESH_CTX(v)	FIELD_PREP(BIT(15), !!(v))
#define VP9_INTERP_FILTER(v)	FIELD_PREP(GENMASK(18, 16), v)
#define VP9_HIGH_PREC_MV(v)	FIELD_PREP(BIT(19), !!(v))
#define VP9_ERR_RES(v)		FIELD_PREP(BIT(20), !!(v))
#define VP9_HAS_REF(v)		FIELD_PREP(BIT(21), !!(v))
#define VP9_SEG_ABS(v)		FIELD_PREP(BIT(22), !!(v))
#define VP9_SEG_TEMPORAL_UPDATE(v) FIELD_PREP(BIT(23), !!(v))
#define VP9_SEG_UPDATE_MAP(v)	FIELD_PREP(BIT(24), !!(v))
#define VP9_SEG_ENABLED(v)	FIELD_PREP(BIT(25), !!(v))
#define VP9_SEG_RESET(v)	FIELD_PREP(BIT(26), !!(v))

#define VP9_MAX_TILE_ROWS_LOG2	2
#define VP9_MAX_TILE_ROWS	BIT(VP9_MAX_TILE_ROWS_LOG2)
#define VP9_MAX_TILE_COLS_LOG2	4
#define VP9_MAX_TILE_COLS	BIT(VP9_MAX_TILE_COLS_LOG2)
#define AVD_VP9_MAX_TILES	(VP9_MAX_TILE_ROWS * VP9_MAX_TILE_COLS)
#define VP9_REF_SCALE_SHIFT	14
#define VP9_LAST_FRAME		1
#define VP9_GOLDEN_FRAME	2
#define VP9_ALTREF_FRAME	3

struct avd_vp9_seg_probs {
	u8 tree_probs[7];
	u8 pred_probs[3];
};

struct avd_vp9_probs {
	struct avd_vp9_seg_probs seg;
	u8 tx8[2][1];
	u8 tx16[2][2];
	u8 tx32[2][3];
	/* [4][2][2][k=6][(k == 0) ? 3 : 6][3] */
	u8 coef[1584];
	u8 skip[3];
	u8 inter_mode[7][3];
	u8 interp_filter[4][2];
	u8 is_inter[4];
	u8 comp_mode[5];
	u8 single_ref[5][2];
	u8 comp_ref[5];
	u8 y_mode[4][9];
	u8 uv_mode[10][9];
	u8 partition[16][3];
	u8 joint[3];
	struct mv_comp {
		u8 sign;
		u8 classes[10];
		u8 class0_bit;
		u8 bits[10];
	} mv_comp[2];
	struct mv_fr {
		u8 class0_fr[2][3];
		u8 fr[3];
	} mv_fr[2];
	struct mv_hp {
		u8 class0_hp;
		u8 hp;
	} mv_hp[2];
};
static_assert(sizeof(struct avd_vp9_probs) == 1905);

struct avd_vp9_frame_symbol_counts {
	u32 padding;
	u32 tx8p[2][2];
	u32 tx16p[2][3];
	u32 tx32p[2][4];
	/* [4][2][2][k=6][(k == 0) ? 3 : 6] */
	u32 eob_0[528];
	/*
	 * struct ref_cnt { u32 coef[3]; u32 eob_1; }
	 * struct ref_cnt cef_counts[4][2][2][k=6][(k == 0) ? 3 : 6];
	 */
	u32 ref_cnt[2112];
	u32 skip[3][2];
	u32 mv_mode[7][4];
	u32 filter[4][3];
	u32 intra_inter[4][2];
	u32 comp[5][2];
	u32 single_ref[5][2][2];
	u32 comp_ref[5][2];
	u32 y_mode[4][10];
	u32 uv_mode[10][10];
	u32 partition[16][4];
	u32 mv_joint[4];
	struct mv_comp_ctn {
		u32 sign[2];
		u32 classes[11];
		u32 class0[2];
		u32 bits[10][2];
	} mv_comp[2];
	struct mv_fr_cnt {
		u32 class0_fr[2][4];
		u32 fr[4];
	} mv_fr[2];
	struct mv_hp_cnt {
		u32 class0_hp[2];
		u32 hp[2];
	} mv_hp[2];
};
static_assert(sizeof(struct avd_vp9_frame_symbol_counts) == 12252);

struct avd_vp9_frame_info {
	u32 valid : 1;
	u32 segmapid : 1;
	u32 frame_context_idx : 2;
	u32 reference_mode : 2;
	u32 tx_mode : 3;
	u32 interpolation_filter : 3;
	u32 flags;
	u32 width;
	u32 height;
	u64 timestamp;
	dma_addr_t color;
	struct v4l2_vp9_segmentation seg;
	struct v4l2_vp9_loop_filter lf;
};

struct avd_vp9_tile {
	u32 offset;
	u32 size;
};

struct avd_vp9_run {
	struct avd_run base;

	const struct v4l2_ctrl_vp9_frame *decode_params;
	const struct v4l2_ctrl_vp9_compressed_hdr *prob_updates;
	const struct avd_vp9_tile *tiles;
	u32 num_tiles;
};

#define AVD_VP9_BANKS 2

/* Every DMA scratch mapping stays owned until PP retirement, including counts. */
struct avd_vp9_bank {
	bool busy;
	bool updated;
	struct v4l2_vp9_frame_symbol_counts cnts;
	struct v4l2_vp9_frame_context probability_tables;
	struct avd_vp9_bufs {
		struct avd_buf inst;
		struct avd_buf az_left;
		struct avd_buf above_info;
		struct avd_buf ip_above;
		struct avd_buf lf_above;
		struct avd_buf lf_left_info;
		struct avd_buf lf_left;
		struct avd_buf color;
		struct avd_buf pipe_state;
		struct avd_buf counts;
		struct avd_buf probs;
	} bufs;
	struct avd_vp9_frame_info cur;
	struct avd_vp9_frame_info last;
	u32 submit_num;
};

#define AVD_VP9_ALL_PROBS GENMASK(V4L2_VP9_NUM_FRAME_CTX - 1, 0)

struct avd_vp9_ctx {
	struct v4l2_vp9_frame_context frame_context[V4L2_VP9_NUM_FRAME_CTX];
	/*
	 * The tables in frame_context that are not what the stream expects, a
	 * bit each: no frame has set them yet, or a frame was lost since.
	 */
	u8 stale_probs;
	struct avd_vp9_frame_info last;
	unsigned int nbanks;
	struct avd_vp9_bank bank[AVD_VP9_BANKS];
	struct avd_vp9_bank *b;
	/* The size changed, and no frame has updated the segmentation map since. */
	bool seg_reset;
	/*
	 * The segmentation map, one per stream. A frame reads the map the frame
	 * before it left (temporal prediction, or a frame without a map update),
	 * so the two banks of the queued transport must share it: with one
	 * buffer per bank, a frame read the map of the frame before last. A size
	 * change moves to the other, cleared buffer (avd_vp9_run_preamble()): the frame
	 * still in flight keeps reading the old one.
	 */
	struct avd_buf seg_buf[2];
	unsigned int seg_cur;
	struct {
		struct v4l2_ctrl_vp9_frame decode_params;
		struct v4l2_ctrl_vp9_compressed_hdr prob_updates;
		struct avd_vp9_tile tiles[AVD_VP9_MAX_TILES];
	} scratch;
};

static bool avd_vp9_needs_counts(u32 flags)
{
	return (flags & V4L2_VP9_FRAME_FLAG_REFRESH_FRAME_CTX) &&
	       !(flags & (V4L2_VP9_FRAME_FLAG_PARALLEL_DEC_MODE |
			  V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT));
}

/*
 * A lost frame did not adapt its probability table, and the frames that load
 * the table later were coded with the adapted one. Decoded with the old one
 * they are garbage, which can make the decoder fail and needs a reset that
 * other streams feel too. The next frame can also predict from the lost
 * frame's motion vectors, whatever table it loads. So trust none of them until
 * a frame resets them.
 */
static void avd_vp9_frame_lost(struct avd_vp9_ctx *vp9_ctx)
{
	vp9_ctx->stale_probs = AVD_VP9_ALL_PROBS;
}

/* The tables that are still stale after the resets of v4l2_vp9_reset_frame_ctx(). */
static u8 avd_vp9_stale_after_reset(const struct v4l2_ctrl_vp9_frame *frame,
				    u8 stale)
{
	if (frame->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
			    V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT))
		return 0;
	if (!(frame->flags & V4L2_VP9_FRAME_FLAG_INTRA_ONLY))
		return stale;

	switch (frame->reset_frame_context) {
	case V4L2_VP9_RESET_FRAME_CTX_ALL:
		return 0;
	case V4L2_VP9_RESET_FRAME_CTX_SPEC:
		return stale & ~BIT(frame->frame_context_idx);
	default:
		return stale;
	}
}

static bool avd_vp9_loads_stale_probs(const struct v4l2_ctrl_vp9_frame *frame,
				      u8 stale)
{
	/* setup_past_independence() makes these load the first table. */
	bool first = frame->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
				     V4L2_VP9_FRAME_FLAG_INTRA_ONLY |
				     V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT);

	return avd_vp9_stale_after_reset(frame, stale) &
	       BIT(first ? 0 : frame->frame_context_idx);
}

static bool avd_vp9_ready(struct avd_ctx *ctx)
{
	struct avd_vp9_ctx *vp9_ctx = smp_load_acquire(&ctx->priv);

	if (!vp9_ctx)
		return false;
	/* Only a producer doing backward adaptation holds the next prepare. */
	for (unsigned int i = 0; i < vp9_ctx->nbanks; i++)
		if (READ_ONCE(vp9_ctx->bank[i].busy) &&
		    !READ_ONCE(vp9_ctx->bank[i].updated))
			return false;
	return true;
}

static void set_refs(struct avd_ctx *ctx, struct avd_vp9_run *run)
{
	const struct v4l2_ctrl_vp9_frame *frame = run->decode_params;
	struct avd_decoded_buffer *dst, *ref_buf[4];
	dma_addr_t addr;
	int xscale, yscale;

	dst = vb2_to_avd_decoded_buf(&run->base.bufs.dst->vb2_buf);

	ref_buf[0] = avd_get_ref_buf(ctx, &dst->base.vb, frame->last_frame_ts);
	ref_buf[1] =
		avd_get_ref_buf(ctx, &dst->base.vb, frame->golden_frame_ts);
	ref_buf[2] = avd_get_ref_buf(ctx, &dst->base.vb, frame->alt_frame_ts);

	push(0, "");
	push(0, "");
	push(0, "");

	for (int i = 0; i < V4L2_VP9_NUM_FRAME_CTX - 1; i++) {
		addr = vb2_dma_contig_plane_dma_addr(
			       &ref_buf[i]->base.vb.vb2_buf, 0) +
		       ref_buf[i]->comp.start_offset;

		push(AVD_REF_FLAG_CONST, "hdr_9c_ref_100");
		push(AVD_HDR_HEIGHT(ref_buf[i]->vp9.height - 1) |
			     AVD_HDR_WIDTH(ref_buf[i]->vp9.width - 1),
		     "hdr_70_ref_height_width");

		xscale = (ref_buf[i]->vp9.width << VP9_REF_SCALE_SHIFT) /
			 dst->vp9.width;
		yscale = (ref_buf[i]->vp9.height << VP9_REF_SCALE_SHIFT) /
			 dst->vp9.height;
		push(AVD_HDR_HEIGHT(yscale) | AVD_HDR_WIDTH(xscale),
		     "ref_scale");

		push_comp(ctx, addr, ref_buf[i]->comp.offsets);
	}
}

static bool avd_vp9_same_size(const struct v4l2_ctrl_vp9_frame *frame,
			      const struct avd_vp9_frame_info *last)
{
	return last->width == frame->frame_width_minus_1 + 1 &&
	       last->height == frame->frame_height_minus_1 + 1;
}

/*
 * Temporal MV input is the previous shown inter picture, not the new bank.
 * VP9 uses it only if that picture has the same frame size.
 */
static bool avd_vp9_uses_prev_mv(const struct v4l2_ctrl_vp9_frame *frame,
				 const struct avd_vp9_frame_info *last)
{
	return !(frame->flags & (V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT |
				 V4L2_VP9_FRAME_FLAG_KEY_FRAME |
				 V4L2_VP9_FRAME_FLAG_INTRA_ONLY)) &&
	       last->valid &&
	       (last->flags & V4L2_VP9_FRAME_FLAG_SHOW_FRAME) &&
	       !(last->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
				V4L2_VP9_FRAME_FLAG_INTRA_ONLY)) &&
	       avd_vp9_same_size(frame, last);
}

static u32 make_flags1(struct avd_ctx *ctx, struct avd_vp9_run *run)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	const struct v4l2_ctrl_vp9_frame *frame = run->decode_params;
	struct avd_decoded_buffer *dst, *last, *golden, *alt;
	bool seg_en, seg_map;

	dst = vb2_to_avd_decoded_buf(&run->base.bufs.dst->vb2_buf);
	if (frame->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
			    V4L2_VP9_FRAME_FLAG_INTRA_ONLY)) {
		last = dst;
		golden = dst;
		alt = dst;
	} else {
		last = avd_get_ref_buf(ctx, &dst->base.vb, frame->last_frame_ts);
		golden = avd_get_ref_buf(ctx, &dst->base.vb,
					 frame->golden_frame_ts);
		alt = avd_get_ref_buf(ctx, &dst->base.vb, frame->alt_frame_ts);
	}

	/*
	 * i have only seen V4L2_VP9_SIGN_BIAS_ALT, im simply guessing the
	 * same applies for last and golden
	 */
	u32 flags = VP9_REF_SEL_LAST(VP9_LAST_FRAME);
	flags |= VP9_REF_BIAS_LAST(frame->ref_frame_sign_bias &
				   V4L2_VP9_SIGN_BIAS_LAST);
	flags |= VP9_REF_SEL_GOLDEN(golden == last ? VP9_LAST_FRAME :
						     VP9_GOLDEN_FRAME);
	flags |= VP9_REF_BIAS_GOLDEN(frame->ref_frame_sign_bias &
				     V4L2_VP9_SIGN_BIAS_GOLDEN);
	flags |= VP9_REF_SEL_ALT(alt == last   ? VP9_LAST_FRAME :
				 alt == golden ? VP9_GOLDEN_FRAME :
						 VP9_ALTREF_FRAME);
	flags |= VP9_REF_BIAS_ALT(frame->ref_frame_sign_bias &
				  V4L2_VP9_SIGN_BIAS_ALT);

	flags |= VP9_REFERENCE_MODE(frame->reference_mode);

	flags |= VP9_PARALLEL_DEC(frame->flags &
				  V4L2_VP9_FRAME_FLAG_PARALLEL_DEC_MODE);
	flags |= VP9_REFRESH_CTX(frame->flags &
				 V4L2_VP9_FRAME_FLAG_REFRESH_FRAME_CTX);
	flags |= VP9_INTERP_FILTER(frame->interpolation_filter);
	flags |= VP9_HIGH_PREC_MV(frame->flags &
				  V4L2_VP9_FRAME_FLAG_ALLOW_HIGH_PREC_MV);

	flags |=
		VP9_ERR_RES(frame->flags & V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT);

	seg_en = !!(frame->seg.flags & V4L2_VP9_SEGMENTATION_FLAG_ENABLED);
	seg_map = seg_en &&
		  (frame->seg.flags & V4L2_VP9_SEGMENTATION_FLAG_UPDATE_MAP);

	flags |= VP9_SEG_ABS(seg_en &&
			     (frame->seg.flags &
			      V4L2_VP9_SEGMENTATION_FLAG_ABS_OR_DELTA_UPDATE));
	/*
	 * VP9 6.2.11: segmentation_temporal_update depends on
	 * segmentation_enabled and segmentation_update_map, independent of
	 * segmentation_update_data (which only updates feature values).
	 */
	flags |= VP9_SEG_TEMPORAL_UPDATE(seg_map &&
			(frame->seg.flags &
			 V4L2_VP9_SEGMENTATION_FLAG_TEMPORAL_UPDATE));
	flags |= VP9_SEG_UPDATE_MAP(seg_map);
	flags |= VP9_SEG_ENABLED(seg_en);

	flags |= VP9_HAS_REF(avd_vp9_uses_prev_mv(frame, &vp9_ctx->last));

	flags |= VP9_SEG_RESET(
		frame->seg.flags & V4L2_VP9_SEGMENTATION_FLAG_ENABLED &&
		(frame->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
				 V4L2_VP9_FRAME_FLAG_INTRA_ONLY |
				 V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT) ||
		 vp9_ctx->seg_reset ||
		 (vp9_ctx->last.valid &&
		  !(vp9_ctx->last.seg.flags &
		    V4L2_VP9_SEGMENTATION_FLAG_ENABLED) &&
		  vp9_ctx->last.flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
					 V4L2_VP9_FRAME_FLAG_INTRA_ONLY |
					 V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT))));

	return flags;
}

static u32 seg_features(struct avd_ctx *ctx, struct avd_vp9_run *run,
			unsigned int segid)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	const struct v4l2_vp9_segmentation *seg = &vp9_ctx->b->cur.seg;
	u32 feature_val = 0;
	int feature_id = 0;

	/*
	 * Feature data persists while segmentation is off, but only applies
	 * while it is on (VP9 seg_feature_active()). The hardware applies
	 * whatever it is given, so send none for an unsegmented frame.
	 */
	if (!(seg->flags & V4L2_VP9_SEGMENTATION_FLAG_ENABLED))
		return 0;

	feature_id = V4L2_VP9_SEG_LVL_ALT_Q;
	feature_val |= VP9_FEAT_LVL_ALT_Q_EN(v4l2_vp9_seg_feat_enabled(
		seg->feature_enabled, feature_id, segid));
	feature_val |= VP9_FEAT_LVL_ALT_Q(seg->feature_data[segid][feature_id]);

	feature_id = V4L2_VP9_SEG_LVL_ALT_L;
	feature_val |= VP9_FEAT_LVL_ALT_L_EN(v4l2_vp9_seg_feat_enabled(
		seg->feature_enabled, feature_id, segid));
	feature_val |= VP9_FEAT_LVL_ALT_L(seg->feature_data[segid][feature_id]);

	feature_id = V4L2_VP9_SEG_LVL_REF_FRAME;
	feature_val |= VP9_FEAT_LVL_REF_FRAME_EN(v4l2_vp9_seg_feat_enabled(
		seg->feature_enabled, feature_id, segid));
	feature_val |=
		VP9_FEAT_LVL_REF_FRAME(seg->feature_data[segid][feature_id]);

	feature_id = V4L2_VP9_SEG_LVL_SKIP;
	feature_val |= VP9_FEAT_LVL_SKIP_EN(v4l2_vp9_seg_feat_enabled(
		seg->feature_enabled, feature_id, segid));

	return feature_val;
}

static void set_header(struct avd_ctx *ctx, struct avd_vp9_run *run)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	const struct v4l2_ctrl_vp9_compressed_hdr *prob_updates =
		run->prob_updates;
	const struct v4l2_ctrl_vp9_frame *frame = run->decode_params;
	struct avd_dev *avd = ctx->dev;
	u32 bytesperline;

	bool intra_only = !!(frame->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
					     V4L2_VP9_FRAME_FLAG_INTRA_ONLY));

	push(AVD_OP_HDR | AVD_OP_HDR_FLAG_DECOMP(ctx->decomp) |
		     AVD_OP_HDR_FLAG_INTRA(intra_only) | AVD_OP_HDR_CONST |
		     AVD_OP_HDR_FLAG_PIPE_STATE(
			     !(avd->variant->quirks & AVD_QUIRK_NO_PIPE_STATE)),
	     "hdr_34_start_hdr");

	push(AVD_HDR_CODEC_MODE(AVD_CODEC_VP9), "hdr_38_mode");

	push(AVD_HDR_HEIGHT(frame->frame_height_minus_1) |
		     AVD_HDR_WIDTH(frame->frame_width_minus_1),
	     "hdr_28_height_width_shift3");
	push(0, "");
	push(AVD_HDR_HEIGHT(frame->frame_height_minus_1) |
		     AVD_HDR_WIDTH(frame->frame_width_minus_1),
	     "hdr_38_height_width_shift3");

	push(AVD_HDR_COMMON_CHROMA_FORMAT(1) |
		     AVD_HDR_COMMON_BIT_DEPTH_C(frame->profile) |
		     AVD_HDR_COMMON_BIT_DEPTH_L(frame->bit_depth - 8) |
		     AVD_HDR_COMMON_LUMA_CBS(3) |
		     AVD_HDR_COMMON_LUMA_TBS(min(prob_updates->tx_mode, 3)) |
		     AVD_HDR_COMMON_FLAG0(prob_updates->tx_mode &
					  V4L2_VP9_TX_MODE_SELECT),
	     "hdr_2c_txfm_mode");

	push(make_flags1(ctx, run), "hdr_40_flags1_pt1");

	for (int i = 0; i < 8; i++)
		push(seg_features(ctx, run, i), "seg");

	/* some kind of feature enable? h26{2,5} has 3 instread */
	push(AVD_HDR_FEAT_VP9, "unk_const");
	push(0, "");
	push(0, "");

	pusha(vp9_ctx->b->bufs.counts.addr, "counts", 0);
	pusha(vp9_ctx->b->bufs.probs.addr, "probs", 0);
	pusha(vp9_ctx->b->bufs.above_info.addr, "above_info", 0);
	pusha(vp9_ctx->seg_buf[vp9_ctx->seg_cur].addr, "seg", 1);
	pusha(vp9_ctx->seg_buf[vp9_ctx->seg_cur].addr, "seg", 2);
	pusha(vp9_ctx->b->bufs.color.addr, "color", 3);
	pusha(avd_vp9_uses_prev_mv(frame, &vp9_ctx->last) ?
		      vp9_ctx->last.color : vp9_ctx->b->bufs.color.addr,
	      "color", 4);

	push(VP9_Q_IDX(frame->quant.base_q_idx) |
		     VP9_Q_DC_Y(frame->quant.delta_q_y_dc) |
		     VP9_Q_DC_UV(frame->quant.delta_q_uv_dc) |
		     VP9_Q_AC_UV(frame->quant.delta_q_uv_ac),
	     "hdr_4c_base_q_idx");
	/* filter related flags? */
	push(VP9_LF_SHARPNESS(frame->lf.sharpness) |
		     (frame->lf.flags &
				      V4L2_VP9_LOOP_FILTER_FLAG_DELTA_ENABLED ?
			      VP9_LF_REF0(frame->lf.ref_deltas[0]) |
				      VP9_LF_REF1(frame->lf.ref_deltas[1]) |
				      VP9_LF_REF2(frame->lf.ref_deltas[2]) |
				      VP9_LF_REF3(frame->lf.ref_deltas[3]) :
			      0),
	     "hdr_44_flags1_pt2");

	push(VP9_LF_LV(frame->lf.level) |
		     (frame->lf.flags &
				      V4L2_VP9_LOOP_FILTER_FLAG_DELTA_ENABLED ?
			      VP9_LF_MODE0(frame->lf.mode_deltas[0]) |
				      VP9_LF_MODE1(frame->lf.mode_deltas[1]) :
			      0),
	     "hdr_48_loop_filter_level");

	push(0, "");
	push(0, "");

	if (avd->variant->revision == 3)
		push(0, "");
	if (!(avd->variant->quirks & AVD_QUIRK_NO_PIPE_STATE))
		pusha(vp9_ctx->b->bufs.pipe_state.addr, "pipe_state", 0);

	pusha(vp9_ctx->b->bufs.ip_above.addr, "ip_above", 0);
	pusha(vp9_ctx->b->bufs.lf_above.addr, "lf_above", 0);
	/* no lf_above_info? */
	pusha((u64)0, "hdr_e8_sps0_tile_addr_lsb8", 0);
	pusha(vp9_ctx->b->bufs.lf_left.addr, "lf_left", 0);
	pusha(vp9_ctx->b->bufs.lf_left_info.addr, "lf_left_info", 0);
	pusha(vp9_ctx->b->bufs.az_left.addr, "az_left", 0);

	push(0, "");

	push_comp(ctx, run->base.comp_out, ctx->comp.offsets);

	pusha((u64)0, "packed_fmt_scratch", 0);

	bytesperline = ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	if (avd->variant->quirks & AVD_QUIRK_LSR)
		bytesperline = bytesperline >> 4;

	pusha(run->base.y_out, "hdr_168_y_addr_lsb8", 0);
	push(bytesperline, "hdr_170_width_align");
	pusha(run->base.uv_out, "hdr_16c_uv_addr_lsb8", 0);
	push(bytesperline, "hdr_174_width_align");
	push(0, "");
	push(AVD_HDR_HEIGHT(frame->frame_height_minus_1) |
		     AVD_HDR_WIDTH(frame->frame_width_minus_1),
	     "cm3_height_width");

	if (!(intra_only))
		set_refs(ctx, run);
}

/*
 * Find the next tile in the frame (VP9 6.4 decode_tiles()): at @offset each
 * tile but the last starts with its size as a 32-bit big-endian word, the
 * last one takes the rest of the payload. Returns the tile's data offset in
 * @offset and its size in @size, both within @payload. A tile holds at least
 * one byte (9.2.1: sz is at least 1).
 */
VISIBLE_IF_KUNIT int avd_vp9_next_tile(const u8 *data, u32 payload, bool last,
				       u32 *offset, u32 *size)
{
	u32 off = *offset, tile_size;

	if (!data || off > payload)
		return -EINVAL;

	if (last) {
		tile_size = payload - off;
	} else {
		if (payload - off < 4)
			return -EINVAL;
		tile_size = get_unaligned_be32(&data[off]);
		off += 4;
		if (tile_size > payload - off)
			return -EINVAL;
	}
	if (!tile_size)
		return -EINVAL;

	*offset = off;
	*size = tile_size;
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_next_tile);

static void set_tiles(struct avd_ctx *ctx, const struct avd_vp9_run *run)
{
	const struct v4l2_ctrl_vp9_frame *frame = run->decode_params;
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	u32 num_tile_rows = 1U << frame->tile_rows_log2;
	u32 num_tile_cols = 1U << frame->tile_cols_log2;
	u32 tile_idx = 0;

	/* 6.2.6 Compute image size syntax */
	u32 sb_64_cols = (((frame->frame_width_minus_1 + 8) >> 3) + 7) >> 3;
	u32 sb_64_rows = (((frame->frame_height_minus_1 + 8) >> 3) + 7) >> 3;

	for (u32 row = 0; row < num_tile_rows; row++) {
		for (u32 col = 0; col < num_tile_cols; col++) {
			const struct avd_vp9_tile *tile = &run->tiles[tile_idx++];

			ctx->job.num++;
			push_coded_data(ctx, run->base.coded_in + tile->offset, 0);
			push(tile->size, "til_ab8_tile_size");
			push(AVD_OP_SL_DIM_START |
				     AVD_OP_SL_DIM_START_Y((row * sb_64_rows) /
							   num_tile_rows) |
				     AVD_OP_SL_DIM_START_X((col * sb_64_cols) /
							   num_tile_cols),
			     "i");

			push(AVD_SL_DIM_END_COL(col) |
				     AVD_SL_DIM_END_Y(((row + 1) * sb_64_rows) /
							      num_tile_rows - 1) |
				     AVD_SL_DIM_END_X(((col + 1) * sb_64_cols) /
							      num_tile_cols - 1),
			     "til_ac0_tile_dims");

			vp9_ctx->b->submit_num++;
		}
	}
}

static void update_dec_buf_info(struct avd_decoded_buffer *buf,
				const struct v4l2_ctrl_vp9_frame *dec_params)
{
	buf->vp9.width = dec_params->frame_width_minus_1 + 1;
	buf->vp9.height = dec_params->frame_height_minus_1 + 1;
	buf->vp9.bit_depth = dec_params->bit_depth;
}

static void update_ctx_cur_info(struct avd_vp9_ctx *vp9_ctx,
				struct avd_decoded_buffer *buf,
				const struct v4l2_ctrl_vp9_frame *dec_params)
{
	vp9_ctx->b->cur.valid = true;
	vp9_ctx->b->cur.reference_mode = dec_params->reference_mode;
	vp9_ctx->b->cur.interpolation_filter = dec_params->interpolation_filter;
	vp9_ctx->b->cur.flags = dec_params->flags;
	vp9_ctx->b->cur.width = dec_params->frame_width_minus_1 + 1;
	vp9_ctx->b->cur.height = dec_params->frame_height_minus_1 + 1;
	vp9_ctx->b->cur.timestamp = buf->base.vb.vb2_buf.timestamp;
	vp9_ctx->b->cur.color = vp9_ctx->b->bufs.color.addr;
	vp9_ctx->b->cur.seg = dec_params->seg;
	vp9_ctx->b->cur.lf = dec_params->lf;
}

static void update_ctx_last_info(struct avd_vp9_ctx *vp9_ctx)
{
	vp9_ctx->last = vp9_ctx->b->cur;
	/*
	 * The decoder does not carry a reset map forward: a frame that keeps the
	 * map after one with VP9_SEG_RESET reads the old map again. So the reset
	 * stays until a frame has written a new map.
	 */
	if ((vp9_ctx->last.seg.flags & V4L2_VP9_SEGMENTATION_FLAG_ENABLED) &&
	    (vp9_ctx->last.seg.flags & V4L2_VP9_SEGMENTATION_FLAG_UPDATE_MAP))
		vp9_ctx->seg_reset = false;
}

static void copy_vp9_frame_mv(struct avd_vp9_probs *avd_probs,
			      const struct v4l2_vp9_frame_context *probs)
{
	memcpy(avd_probs->joint, probs->mv.joint, sizeof(avd_probs->joint));
	for (int i = 0; i < 2; i++) {
		avd_probs->mv_comp[i].sign = probs->mv.sign[i];
		memcpy(avd_probs->mv_comp[i].bits, probs->mv.bits[i],
		       sizeof(avd_probs->mv_comp[i].bits));
		avd_probs->mv_comp[i].class0_bit = probs->mv.class0_bit[i];
		memcpy(avd_probs->mv_comp[i].classes, probs->mv.classes[i],
		       sizeof(avd_probs->mv_comp[i].classes));

		memcpy(avd_probs->mv_fr[i].class0_fr, probs->mv.class0_fr[i],
		       sizeof(avd_probs->mv_fr[i].class0_fr));
		memcpy(avd_probs->mv_fr[i].fr, probs->mv.fr[i],
		       sizeof(avd_probs->mv_fr[i].fr));

		avd_probs->mv_hp[i].class0_hp = probs->mv.class0_hp[i];
		avd_probs->mv_hp[i].hp = probs->mv.hp[i];
	}
}

static void init_probs(struct avd_ctx *ctx, const struct avd_vp9_run *run)
{
	const struct v4l2_ctrl_vp9_frame *dec_params;
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	struct avd_vp9_probs *avd_probs = vp9_ctx->b->bufs.probs.cpu;
	const struct v4l2_vp9_segmentation *seg;
	const struct v4l2_vp9_frame_context *probs;
	bool intra_only;
	int count = 0;

	dec_params = run->decode_params;
	probs = &vp9_ctx->b->probability_tables;
	seg = &dec_params->seg;

	memset(avd_probs, 0, sizeof(*avd_probs));

	intra_only = !!(dec_params->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
					     V4L2_VP9_FRAME_FLAG_INTRA_ONLY));

	memcpy(avd_probs->tx8, probs->tx8, sizeof(avd_probs->tx8));
	memcpy(avd_probs->tx16, probs->tx16, sizeof(avd_probs->tx16));
	memcpy(avd_probs->tx32, probs->tx32, sizeof(avd_probs->tx32));
	memcpy(avd_probs->skip, probs->skip, sizeof(avd_probs->skip));
	memcpy(avd_probs->inter_mode, probs->inter_mode,
	       sizeof(avd_probs->inter_mode));
	memcpy(avd_probs->interp_filter, probs->interp_filter,
	       sizeof(avd_probs->interp_filter));
	memcpy(avd_probs->is_inter, probs->is_inter,
	       sizeof(avd_probs->is_inter));
	memcpy(avd_probs->comp_mode, probs->comp_mode,
	       sizeof(avd_probs->comp_mode));
	memcpy(avd_probs->single_ref, probs->single_ref,
	       sizeof(avd_probs->single_ref));
	memcpy(avd_probs->comp_ref, probs->comp_ref,
	       sizeof(avd_probs->comp_ref));
	memcpy(avd_probs->y_mode, probs->y_mode, sizeof(avd_probs->y_mode));

	memcpy(avd_probs->partition,
	       intra_only ? v4l2_vp9_kf_partition_probs : probs->partition,
	       sizeof(avd_probs->partition));
	memcpy(avd_probs->uv_mode,
	       intra_only ? v4l2_vp9_kf_uv_mode_prob : probs->uv_mode,
	       sizeof(avd_probs->uv_mode));

	copy_vp9_frame_mv(avd_probs, probs);

	/* please mister gcc optimise this away */
	for (int t = 0; t < 4; t++)
		for (int i = 0; i < 2; i++)
			for (int j = 0; j < 2; j++)
				for (int k = 0; k < 6; k++) {
					int max_l = (k == 0) ? 3 : 6;
					for (int l = 0; l < max_l; l++) {
						for (int n = 0; n < 3; n++)
							avd_probs->coef[count++] =
								probs->coef[t][i][j][k][l][n];
					}
				}

	memcpy(avd_probs->seg.pred_probs, seg->pred_probs,
	       sizeof(avd_probs->seg.pred_probs));
	memcpy(avd_probs->seg.tree_probs, seg->tree_probs,
	       sizeof(avd_probs->seg.tree_probs));
}

static enum avd_image_fmt
avd_vp9_frame_image_fmt(const struct v4l2_ctrl_vp9_frame *frame)
{
	/* avd_vp9_try_ctrl() admits only 4:2:0 (profiles 0 and 2). */
	return frame->bit_depth == 8 ? AVD_IMG_FMT_420_8BIT :
				       AVD_IMG_FMT_420_10BIT;
}

/*
 * The row and column scratch is sized at STREAMON from the OUTPUT (coded)
 * format, which cannot change while it streams. The CAPTURE format can be
 * larger and can change meanwhile, so the frame must fit the coded size.
 */
VISIBLE_IF_KUNIT bool
avd_vp9_frame_fits(const struct v4l2_ctrl_vp9_frame *frame, u32 width,
		   u32 height)
{
	return frame->frame_width_minus_1 + 1 <= width &&
	       frame->frame_height_minus_1 + 1 <= height;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_frame_fits);

static bool avd_vp9_allows_smaller_frames(const struct avd_dev *avd)
{
	return avd_backend_is_open(avd) || avd_backend_is_qfw(avd);
}

static int validate_dec_params(struct avd_ctx *ctx,
			       const struct v4l2_ctrl_vp9_frame *dec_params)
{
	unsigned int aligned_width, aligned_height, width, height;
	/* Interchange images are laid out on 32-pixel tile columns. */
	unsigned int width_align =
		avd_fmt_is_interchange(ctx->decoded_fmt.fmt.pix_mp.pixelformat) ?
		AVD_IX_TILE : 64;

	/*
	 * The CAPTURE format is at least 64x64, the minimum of the VP9 frame
	 * size range, so a smaller frame is decoded into a 64x64 buffer, as
	 * H.264, HEVC and AV1 frames are. Both open-firmware transports
	 * (legacy and queued) build the same VP instruction program and
	 * decode sub-64 frames directly. The Apple and Kopsia firmware
	 * backends keep the 64-pixel floor until it is measured there: an
	 * input their firmware does not expect can reset the engine instead
	 * of failing the frame.
	 */
	if (!avd_vp9_allows_smaller_frames(ctx->dev) &&
	    (dec_params->frame_width_minus_1 + 1 < 64 ||
	     dec_params->frame_height_minus_1 + 1 < 64))
		return -EINVAL;

	if (!avd_vp9_frame_fits(dec_params, fmt_width(ctx), fmt_height(ctx)))
		return -EINVAL;

	aligned_width = max_t(unsigned int,
			      round_up(dec_params->frame_width_minus_1 + 1,
				       width_align),
			      64);
	aligned_height = max_t(unsigned int,
			       round_up(dec_params->frame_height_minus_1 + 1, 16),
			       64);

	/*
	 * A larger frame needs a new capture format. On the open-firmware
	 * transports (legacy and queued) a smaller one is decoded into the
	 * current buffers with their stride: VP9 inter frames can change
	 * size and keep predicting from references of the old size, which
	 * set_refs() scales, so userspace may keep the buffers. The Apple
	 * and Kopsia firmware backends keep requiring the format's size
	 * until that is measured there, as for the floor above.
	 */
	width = ctx->decoded_fmt.fmt.pix_mp.width;
	height = ctx->decoded_fmt.fmt.pix_mp.height;
	if (avd_vp9_allows_smaller_frames(ctx->dev) ?
	    (aligned_width > width || aligned_height > height) :
	    (aligned_width != width || aligned_height != height)) {
		dev_err(ctx->dev->dev,
			"unexpected bitstream resolution %dx%d\n",
			aligned_width, aligned_height);
		return -EINVAL;
	}

	return 0;
}

static int avd_vp9_alloc_bufs(struct avd_ctx *ctx, struct avd_vp9_bank *bank)
{
	struct avd_dev *avd = ctx->dev;
	int ret, w, h, bit_depth;
	w = fmt_width(ctx);
	h = fmt_height(ctx);
	bit_depth = (ctx->image_fmt == AVD_IMG_FMT_420_10BIT ||
		     ctx->image_fmt == AVD_IMG_FMT_422_10BIT) ?
			    10 :
			    8;

	ret = avd_buf_alloc(avd, &bank->bufs.inst, ctx->fifo_size);
	if (ret)
		return ret;

	if (!(avd->variant->quirks & AVD_QUIRK_NO_PIPE_STATE)) {
		ret = avd_buf_alloc(avd, &bank->bufs.pipe_state, 0x200);
		if (ret)
			return ret;
	}

	ret = avd_buf_alloc(avd, &bank->bufs.probs,
			    sizeof(struct avd_vp9_probs));
	if (ret)
		return ret;

	ret = avd_buf_alloc(avd, &bank->bufs.counts,
			    sizeof(struct avd_vp9_frame_symbol_counts));
	if (ret)
		return ret;

	ret = avd_buf_alloc(avd, &bank->bufs.color,
			    DIV_ROUND_UP(w, 16) * DIV_ROUND_UP(h, 64) * 144);
	if (ret)
		return ret;

	ret = avd_buf_alloc(avd, &bank->bufs.ip_above,
			    DIV_ROUND_UP(w, 16) * 4 * bit_depth +
				    (VP9_MAX_TILE_COLS - 1) * 128);
	if (ret)
		return ret;
	ret = avd_buf_alloc(avd, &bank->bufs.lf_above,
			    DIV_ROUND_UP(w, 8) * 16 * bit_depth);
	if (ret)
		return ret;

	ret = avd_buf_alloc(avd, &bank->bufs.lf_left,
			    DIV_ROUND_UP(h, 8) * 16 * bit_depth);
	if (ret)
		return ret;

	ret = avd_buf_alloc(avd, &bank->bufs.lf_left_info,
			    DIV_ROUND_UP(h, 64) * 16);
	if (ret)
		return ret;

	ret = avd_buf_alloc(avd, &bank->bufs.az_left,
			    bit_depth * 36 * DIV_ROUND_UP(h, 8) +
				    bit_depth * 18 * DIV_ROUND_UP(h, 16));
	if (ret)
		return ret;

	ret = avd_buf_alloc(avd, &bank->bufs.above_info,
			    DIV_ROUND_UP(w, 64) * 288 +
				    (VP9_MAX_TILE_COLS - 1) * 128);
	if (ret)
		return ret;

	return 0;
}

/*
 * VP9 6.2.13 tile_info(): tile_rows_log2 is 0, 1 or 2, and tile_cols_log2
 * lies between calc_min_log2_tile_cols() and calc_max_log2_tile_cols() of
 * 6.2.14, which follow from the frame width. The hardware slice descriptor
 * encodes the tile column in 4 bits and per-column scratch is sized for
 * VP9_MAX_TILE_COLS, so cap tile_cols_log2 at VP9_MAX_TILE_COLS_LOG2. Each
 * tile row must also span at least one 64x64 superblock so set_tiles() does
 * not underflow the inclusive end-row coordinate.
 */
#define VP9_MIN_TILE_WIDTH_B64	4
#define VP9_MAX_TILE_WIDTH_B64	64

VISIBLE_IF_KUNIT int
avd_vp9_check_tiling(const struct v4l2_ctrl_vp9_frame *frame)
{
	/* 6.2.6 Compute image size syntax */
	u32 sb_64_cols = (((frame->frame_width_minus_1 + 8) >> 3) + 7) >> 3;
	u32 sb_64_rows = (((frame->frame_height_minus_1 + 8) >> 3) + 7) >> 3;
	u32 min_log2 = 0, max_log2 = 1;

	if (frame->tile_rows_log2 > VP9_MAX_TILE_ROWS_LOG2 ||
	    (1U << frame->tile_rows_log2) > sb_64_rows)
		return -EINVAL;

	while ((VP9_MAX_TILE_WIDTH_B64 << min_log2) < sb_64_cols)
		min_log2++;
	while ((sb_64_cols >> max_log2) >= VP9_MIN_TILE_WIDTH_B64)
		max_log2++;
	max_log2--;
	if (max_log2 > VP9_MAX_TILE_COLS_LOG2)
		max_log2 = VP9_MAX_TILE_COLS_LOG2;

	if (frame->tile_cols_log2 < min_log2 ||
	    frame->tile_cols_log2 > max_log2)
		return -EINVAL;

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_check_tiling);

/*
 * Only VP9 profiles 0 and 2 (4:2:0, 8 and 10 bits) decode. A profile 1
 * frame (4:2:2 or 4:4:4) is never completed: it times out and the whole
 * decoder is reset, failing every other stream's frames too. Refuse
 * profiles 1 and 3, and 12-bit frames (no capture format), when the
 * control is set and again when the frame runs, so they never reach the
 * decoder.
 */
static int avd_vp9_validate_frame(struct avd_ctx *ctx,
				  const struct v4l2_ctrl_vp9_frame *frame)
{
	if (frame->profile != 0 && frame->profile != 2)
		return -EINVAL;
	if (frame->bit_depth != (frame->profile == 2 ? 10 : 8))
		return -EINVAL;

	return avd_vp9_check_tiling(frame);
}

static int avd_vp9_check_tiles(struct avd_ctx *ctx, struct avd_vp9_run *run)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	const struct v4l2_ctrl_vp9_frame *frame = run->decode_params;
	struct vb2_v4l2_buffer *src = run->base.bufs.src;
	const u8 *data = src ? vb2_plane_vaddr(&src->vb2_buf, 0) : NULL;
	u32 payload = src ? vb2_get_plane_payload(&src->vb2_buf, 0) : 0;
	u32 offset =
		frame->uncompressed_header_size + frame->compressed_header_size;
	u32 num_tile_rows, num_tile_cols;
	u32 tile_idx = 0;
	u32 tile_size;
	int ret;

	if (frame->tile_rows_log2 > VP9_MAX_TILE_ROWS_LOG2 ||
	    frame->tile_cols_log2 > VP9_MAX_TILE_COLS_LOG2)
		return -EINVAL;

	num_tile_rows = 1U << frame->tile_rows_log2;
	num_tile_cols = 1U << frame->tile_cols_log2;
	if (num_tile_rows * num_tile_cols > ARRAY_SIZE(vp9_ctx->scratch.tiles))
		return -EINVAL;

	for (u32 row = 0; row < num_tile_rows; row++) {
		for (u32 col = 0; col < num_tile_cols; col++) {
			ret = avd_vp9_next_tile(data, payload,
						row == num_tile_rows - 1 &&
						col == num_tile_cols - 1,
						&offset, &tile_size);
			if (ret)
				return ret;

			vp9_ctx->scratch.tiles[tile_idx].offset = offset;
			vp9_ctx->scratch.tiles[tile_idx].size = tile_size;
			tile_idx++;
			offset += tile_size;
		}
	}

	run->tiles = vp9_ctx->scratch.tiles;
	run->num_tiles = tile_idx;
	return 0;
}

/*
 * VP9 6.2.1 bounds reference scaling to [1/2, 16] on each axis, and the
 * hardware encodes xscale/yscale as 16-bit Q14 values (overflowing at 4x
 * downscale) and ref_w - 1 / ref_h - 1 (underflowing at 0).
 */
VISIBLE_IF_KUNIT bool avd_vp9_ref_scale_valid(u32 ref_w, u32 ref_h,
					      u32 dst_w, u32 dst_h)
{
	if (!ref_w || !ref_h || !dst_w || !dst_h)
		return false;

	return 2 * (u64)dst_w >= ref_w && (u64)dst_w <= 16 * (u64)ref_w &&
	       2 * (u64)dst_h >= ref_h && (u64)dst_h <= 16 * (u64)ref_h;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_ref_scale_valid);

static int avd_vp9_check_refs(struct avd_ctx *ctx,
			      const struct avd_vp9_run *run)
{
	const struct v4l2_ctrl_vp9_frame *dec_params = run->decode_params;
	struct avd_decoded_buffer *dst =
		vb2_to_avd_decoded_buf(&run->base.bufs.dst->vb2_buf);
	const u64 ref_ts[3] = {
		dec_params->last_frame_ts,
		dec_params->golden_frame_ts,
		dec_params->alt_frame_ts,
	};
	u32 dst_w = dec_params->frame_width_minus_1 + 1;
	u32 dst_h = dec_params->frame_height_minus_1 + 1;

	if (dec_params->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
				 V4L2_VP9_FRAME_FLAG_INTRA_ONLY))
		return 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(ref_ts); i++) {
		struct vb2_buffer *vb = avd_find_ref(ctx, ref_ts[i]);
		struct avd_decoded_buffer *ref;

		if (!vb)
			continue;
		ref = vb2_to_avd_decoded_buf(vb);
		/*
		 * avd_run_preamble() already published dst with src->timestamp
		 * before update_dec_buf_info() updates dst->vp9.{width,height}.
		 * When set_refs() runs, dst has the current frame's dimensions
		 * (1:1 scale), just like a missing reference falling back to dst.
		 */
		if (ref == dst)
			continue;
		if (!avd_vp9_ref_scale_valid(ref->vp9.width, ref->vp9.height,
					     dst_w, dst_h))
			return -EINVAL;
	}

	return 0;
}

static struct avd_vp9_bank *avd_vp9_find_free_bank(struct avd_vp9_ctx *vp9_ctx)
{
	for (unsigned int i = 0; i < vp9_ctx->nbanks; i++)
		if (!vp9_ctx->bank[i].busy)
			return &vp9_ctx->bank[i];

	return NULL;
}

static int avd_vp9_validate_run(struct avd_ctx *ctx, struct avd_vp9_run *run)
{
	struct v4l2_ctrl *ctrl, *hdr;
	const struct v4l2_ctrl_vp9_frame *dec_params;
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	int ret;

	hdr = v4l2_ctrl_find(&ctx->ctrl_hdl,
			     V4L2_CID_STATELESS_VP9_COMPRESSED_HDR);
	ctrl = v4l2_ctrl_find(&ctx->ctrl_hdl, V4L2_CID_STATELESS_VP9_FRAME);
	if (WARN_ON(!hdr || !ctrl))
		return -EINVAL;

	/*
	 * A plain VIDIOC_S_EXT_CTRLS can change the controls while the job is
	 * built; check and build from copies taken under the control lock.
	 */
	v4l2_ctrl_lock(ctrl);
	memcpy(&vp9_ctx->scratch.prob_updates, hdr->p_cur.p,
	       sizeof(vp9_ctx->scratch.prob_updates));
	memcpy(&vp9_ctx->scratch.decode_params, ctrl->p_cur.p,
	       sizeof(vp9_ctx->scratch.decode_params));
	v4l2_ctrl_unlock(ctrl);
	run->prob_updates = &vp9_ctx->scratch.prob_updates;
	run->decode_params = &vp9_ctx->scratch.decode_params;
	dec_params = run->decode_params;

	ret = validate_dec_params(ctx, dec_params);
	if (ret)
		return ret;

	/* The frame may have been set, unchecked, while another codec was selected. */
	ret = avd_vp9_validate_frame(ctx, dec_params);
	if (!ret)
		ret = avd_check_run_image_fmt(ctx,
					      avd_vp9_frame_image_fmt(dec_params));
	if (!ret)
		ret = avd_check_ix_grid(ctx, dec_params->frame_width_minus_1 + 1,
					dec_params->frame_height_minus_1 + 1);
	if (!ret)
		ret = avd_vp9_check_tiles(ctx, run);
	if (!ret)
		ret = avd_vp9_check_refs(ctx, run);
	if (ret)
		return ret;

	if (ctx->frame_refused) {
		ctx->frame_refused = false;
		avd_vp9_frame_lost(vp9_ctx);
	}
	if (avd_vp9_loads_stale_probs(dec_params, vp9_ctx->stale_probs))
		return -EINVAL;

	if (avd_backend_is_qfw(ctx->dev) && !avd_vp9_find_free_bank(vp9_ctx))
		return -EBUSY;

	return 0;
}

static int avd_vp9_run_preamble(struct avd_ctx *ctx, struct avd_vp9_run *run)
{
	avd_run_preamble(ctx, &run->base);
	if (run->base.setup_err)
		return run->base.setup_err;

	return avd_vp9_validate_run(ctx, run);
}

/*
 * Commit per-stream VP9 bank, segmentation and probability state once all
 * fallible validation and job allocation steps have succeeded.
 */
static void avd_vp9_prepare_state(struct avd_ctx *ctx, struct avd_vp9_run *run)
{
	const struct v4l2_ctrl_vp9_frame *dec_params = run->decode_params;
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	unsigned int fctx_idx;

	if (avd_backend_is_qfw(ctx->dev)) {
		struct avd_vp9_bank *bank = avd_vp9_find_free_bank(vp9_ctx);

		if (WARN_ON(!bank))
			return;
		vp9_ctx->b = bank;
		WRITE_ONCE(bank->busy, true);
		WRITE_ONCE(bank->updated, false);
		bank->last = vp9_ctx->last;
		vb2_to_avd_decoded_buf(&run->base.bufs.dst->vb2_buf)->bank =
			bank - vp9_ctx->bank + 1;
	}

	/*
	 * VP9 clears the segmentation map when the frame size changes or on
	 * past-independent frames (setup_past_independence(): key, intra-only,
	 * or error-resilient), and the decoder carries part of it over in the
	 * seg buffer. The frame in the other bank may still be reading the old
	 * map, so move to the other buffer and clear that one: at most one
	 * frame is in flight besides this one, and it uses the current buffer.
	 * The map reset goes to every frame that uses segmentation until one
	 * updates the map (make_flags1(), update_ctx_last_info()).
	 */
	bool past_independent = !!(dec_params->flags &
				   (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
				    V4L2_VP9_FRAME_FLAG_INTRA_ONLY |
				    V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT));

	if (vp9_ctx->last.valid &&
	    (past_independent || !avd_vp9_same_size(dec_params, &vp9_ctx->last))) {
		struct avd_buf *seg;

		vp9_ctx->seg_cur ^= 1;
		seg = &vp9_ctx->seg_buf[vp9_ctx->seg_cur];
		memset(seg->cpu, 0, seg->size);
		vp9_ctx->seg_reset = true;
	} else if (past_independent) {
		vp9_ctx->seg_reset = true;
	}

	vp9_ctx->b->cur.tx_mode = run->prob_updates->tx_mode;

	fctx_idx = v4l2_vp9_reset_frame_ctx(dec_params, vp9_ctx->frame_context);
	vp9_ctx->stale_probs = avd_vp9_stale_after_reset(dec_params,
							 vp9_ctx->stale_probs);
	vp9_ctx->b->cur.frame_context_idx = fctx_idx;

	vp9_ctx->b->probability_tables = vp9_ctx->frame_context[fctx_idx];
	v4l2_vp9_fw_update_probs(&vp9_ctx->b->probability_tables,
				 run->prob_updates, dec_params);
}

static void avd_vp9_update_probs(struct avd_ctx *ctx,
				 struct avd_vp9_bank *bank,
				 enum vb2_buffer_state result);

static int avd_vp9_run(struct avd_ctx *ctx)
{
	struct avd_vp9_run run = {};
	struct avd_vp9_ctx *vp9_ctx;
	struct avd_decoded_buffer *dst;
	int ret;

	ret = avd_vp9_run_preamble(ctx, &run);
	if (ret) {
		avd_run_postamble(ctx, &run.base);
		return ret;
	}

	/* One segment per tile, bounded by avd_vp9_check_tiling(), and the header. */
	ret = avd_init_job(ctx, AVD_CODEC_VP9,
			   ((size_t)1 << (run.decode_params->tile_rows_log2 +
					  run.decode_params->tile_cols_log2)) + 1);
	if (ret) {
		avd_run_postamble(ctx, &run.base);
		return ret;
	}

	avd_vp9_prepare_state(ctx, &run);
	init_probs(ctx, &run);

	vp9_ctx = ctx->priv;
	dst = vb2_to_avd_decoded_buf(&run.base.bufs.dst->vb2_buf);
	update_dec_buf_info(dst, run.decode_params);
	update_ctx_cur_info(vp9_ctx, dst, run.decode_params);

	set_header(ctx, &run);
	vp9_ctx->b->submit_num = 0;
	set_tiles(ctx, &run);
	avd_run_postamble(ctx, &run.base);

	if (avd_backend_is_qfw(ctx->dev)) {
		/* Forward updates need no hardware result; publish before next prepare. */
		if (!avd_vp9_needs_counts(vp9_ctx->b->cur.flags))
			avd_vp9_update_probs(ctx, vp9_ctx->b, VB2_BUF_STATE_DONE);
		update_ctx_last_info(vp9_ctx);
		ctx->job_fifo = vp9_ctx->b->bufs.inst.addr;
	}
	return avd_submit_job(ctx);
}

#define copy_tx_and_skip(p1, p2)                                    \
	do {                                                        \
		memcpy((p1)->tx8, (p2)->tx8, sizeof((p1)->tx8));    \
		memcpy((p1)->tx16, (p2)->tx16, sizeof((p1)->tx16)); \
		memcpy((p1)->tx32, (p2)->tx32, sizeof((p1)->tx32)); \
		memcpy((p1)->skip, (p2)->skip, sizeof((p1)->skip)); \
	} while (0)

static void avd_vp9_update_probs(struct avd_ctx *ctx,
				 struct avd_vp9_bank *bank,
				 enum vb2_buffer_state result)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	unsigned int fctx_idx;

	if (bank->updated)
		return;

	/* v4l2-specific stuff */
	if (result == VB2_BUF_STATE_ERROR) {
		avd_vp9_frame_lost(vp9_ctx);
		goto out;
	}

	/*
	 * vp9 stuff
	 *
	 * 6.1.2 refresh_probs()
	 *
	 * In the spec a complementary condition goes last in 6.1.2 refresh_probs(),
	 * but it makes no sense to perform all the activities from the first "if"
	 * there if we actually are not refreshing the frame context. On top of that,
	 * because of 6.2 uncompressed_header() whenever error_resilient_mode == 1,
	 * refresh_frame_context == 0. Consequently, if we don't jump to out
	 * it means error_resilient_mode must be 0.
	 */
	if (!(bank->cur.flags & V4L2_VP9_FRAME_FLAG_REFRESH_FRAME_CTX) ||
	    (bank->cur.flags & V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT))
		goto out;

	fctx_idx = bank->cur.frame_context_idx;

	if (avd_vp9_needs_counts(bank->cur.flags)) {
		/* error_resilient_mode == 0 && frame_parallel_decoding_mode == 0 */
		struct v4l2_vp9_frame_context *probs =
			&bank->probability_tables;
		bool frame_is_intra = bank->cur.flags &
				      (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
				       V4L2_VP9_FRAME_FLAG_INTRA_ONLY);
		struct tx_and_skip {
			u8 tx8[2][1];
			u8 tx16[2][2];
			u8 tx32[2][3];
			u8 skip[3];
		} _tx_skip, *tx_skip = &_tx_skip;
		struct v4l2_vp9_frame_symbol_counts *counts;

		/* buffer the forward-updated TX and skip probs */
		if (frame_is_intra)
			copy_tx_and_skip(tx_skip, probs);

		/* 6.1.2 refresh_probs(): load_probs() and load_probs2() */
		*probs = vp9_ctx->frame_context[fctx_idx];

		/* if FrameIsIntra then undo the effect of load_probs2() */
		if (frame_is_intra)
			copy_tx_and_skip(probs, tx_skip);

		counts = &bank->cnts;

		v4l2_vp9_adapt_coef_probs(
			probs, counts,
			!bank->last.valid ||
				bank->last.flags &
					V4L2_VP9_FRAME_FLAG_KEY_FRAME,
			frame_is_intra);
		if (!frame_is_intra) {
			const struct avd_vp9_frame_symbol_counts *cnts;
			int i;
			u32 tx16p[2][4] = {};
			u32 sign[2][2];
			u32 classes[2][11];
			u32 class0[2][2];
			u32 bits[2][10][2];
			u32 class0_fp[2][2][4];
			u32 fp[2][4];
			u32 class0_hp[2][2];
			u32 hp[2][2];

			cnts = bank->bufs.counts.cpu;

			for (i = 0; i < ARRAY_SIZE(cnts->tx16p); ++i)
				memcpy(tx16p[i], cnts->tx16p[i],
				       sizeof(cnts->tx16p[0]));

			for (i = 0; i < 2; i++) {
				memcpy(sign[i], cnts->mv_comp[i].sign,
				       sizeof(sign[0]));
				memcpy(classes[i], cnts->mv_comp[i].classes,
				       sizeof(classes[0]));
				memcpy(class0[i], cnts->mv_comp[i].class0,
				       sizeof(class0[0]));
				memcpy(bits[i], cnts->mv_comp[i].bits,
				       sizeof(bits[0]));
				memcpy(class0_fp[i], cnts->mv_fr[i].class0_fr,
				       sizeof(class0_fp[0]));
				memcpy(fp[i], cnts->mv_fr[i].fr, sizeof(fp[0]));
				memcpy(class0_hp[i], cnts->mv_hp[i].class0_hp,
				       sizeof(class0_hp[0]));
				memcpy(hp[i], cnts->mv_hp[i].hp, sizeof(hp[0]));
			}

			counts->tx16p = &tx16p;
			counts->sign = &sign;
			counts->classes = &classes;
			counts->class0 = &class0;
			counts->bits = &bits;
			counts->class0_fp = &class0_fp;
			counts->fp = &fp;
			counts->class0_hp = &class0_hp;
			counts->hp = &hp;

			/* load_probs2() already done */
			v4l2_vp9_adapt_noncoef_probs(
				&bank->probability_tables, counts,
				bank->cur.reference_mode,
				bank->cur.interpolation_filter,
				bank->cur.tx_mode, bank->cur.flags);

			counts->tx16p = NULL;
			counts->sign = NULL;
			counts->classes = NULL;
			counts->class0 = NULL;
			counts->bits = NULL;
			counts->class0_fp = NULL;
			counts->fp = NULL;
			counts->class0_hp = NULL;
			counts->hp = NULL;
		}
	}

	/* 6.1.2 refresh_probs(): save_probs(fctx_idx) */
	vp9_ctx->frame_context[fctx_idx] = bank->probability_tables;

out:
	WRITE_ONCE(bank->updated, true);
}


static void avd_vp9_vp_done(struct avd_ctx *ctx, struct vb2_v4l2_buffer *dst)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	unsigned int id = vb2_to_avd_decoded_buf(&dst->vb2_buf)->bank;

	if (id && id <= vp9_ctx->nbanks)
		avd_vp9_update_probs(ctx, &vp9_ctx->bank[id - 1], VB2_BUF_STATE_DONE);
}

static void avd_vp9_done(struct avd_ctx *ctx, struct vb2_v4l2_buffer *src,
			 struct vb2_v4l2_buffer *dst, enum vb2_buffer_state result)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	struct avd_decoded_buffer *buf = vb2_to_avd_decoded_buf(&dst->vb2_buf);
	struct avd_vp9_bank *bank;

	if (!buf->bank) {
		if (avd_backend_is_qfw(ctx->dev))
			return;
		vp9_ctx->b->last = vp9_ctx->last;
		WRITE_ONCE(vp9_ctx->b->updated, false);
		avd_vp9_update_probs(ctx, vp9_ctx->b, result);
		if (result == VB2_BUF_STATE_DONE)
			update_ctx_last_info(vp9_ctx);
		return;
	}
	if (buf->bank > vp9_ctx->nbanks)
		return;
	bank = &vp9_ctx->bank[buf->bank - 1];
	buf->bank = 0;
	/* Also covers old queue firmware and preparation/submission failures. */
	avd_vp9_update_probs(ctx, bank, result);
	/*
	 * Forward updates were published at submission, but the motion vectors
	 * are lost. A frame built since has its own, or fails here itself.
	 */
	if (result == VB2_BUF_STATE_ERROR && bank == vp9_ctx->b &&
	    !avd_vp9_needs_counts(bank->cur.flags))
		avd_vp9_frame_lost(vp9_ctx);
	WRITE_ONCE(bank->busy, false);
}

static noinline_for_stack void
avd_init_v4l2_vp9_count_tbl(struct avd_vp9_bank *bank)
{
	struct avd_vp9_frame_symbol_counts *cnts = bank->bufs.counts.cpu;
	int coeff_cnts = 0, eob_cnts = 0;

	bank->cnts.intra_inter = &cnts->intra_inter;
	bank->cnts.y_mode = &cnts->y_mode;
	bank->cnts.uv_mode = &cnts->uv_mode;
	bank->cnts.comp = &cnts->comp;
	bank->cnts.comp_ref = &cnts->comp_ref;
	bank->cnts.single_ref = &cnts->single_ref;
	bank->cnts.filter = &cnts->filter;
	bank->cnts.mv_mode = &cnts->mv_mode;
	bank->cnts.mv_joint = &cnts->mv_joint;

	/* all of the mv use a different structure, so they must all be copied */

	bank->cnts.tx8p = &cnts->tx8p;
	/* avd also uses "u32 tx16p[2][3]" instead of "u32 tx16p[2][4]" */
	bank->cnts.tx32p = &cnts->tx32p;

	/* it would suck if we need to reverse partition */
	bank->cnts.partition = &cnts->partition;
	/* these should work */
	bank->cnts.skip = &cnts->skip;

	for (int t = 0; t < 4; t++)
		for (int i = 0; i < 2; i++)
			for (int j = 0; j < 2; j++)
				for (int k = 0; k < 6; k++) {
					int max_l = (k == 0) ? 3 : 6;
					for (int l = 0; l < max_l; l++) {
						bank->cnts.coeff[t][i][j][k][l] =
							(u32 (*)[3])&cnts->ref_cnt[coeff_cnts];
						coeff_cnts += 3;
						bank->cnts.eob[t][i][j][k][l][0] =
							&cnts->eob_0[eob_cnts++];
						bank->cnts.eob[t][i][j][k][l][1] =
							&cnts->ref_cnt[coeff_cnts++];
					}
				}
}

static void avd_vp9_free(struct avd_ctx *ctx, struct avd_vp9_ctx *vp9_ctx)
{
	struct avd_dev *avd = ctx->dev;

	ctx->max_frames = 1;
	avd_buf_free(avd, &vp9_ctx->seg_buf[0]);
	avd_buf_free(avd, &vp9_ctx->seg_buf[1]);
	for (unsigned int i = 0; i < vp9_ctx->nbanks; i++) {
		struct avd_vp9_bank *bank = &vp9_ctx->bank[i];

		avd_buf_free(avd, &bank->bufs.pipe_state);
		avd_buf_free(avd, &bank->bufs.inst);
		avd_buf_free(avd, &bank->bufs.probs);
		avd_buf_free(avd, &bank->bufs.counts);
		avd_buf_free(avd, &bank->bufs.color);
		avd_buf_free(avd, &bank->bufs.ip_above);
		avd_buf_free(avd, &bank->bufs.lf_above);
		avd_buf_free(avd, &bank->bufs.above_info);
		avd_buf_free(avd, &bank->bufs.az_left);
		avd_buf_free(avd, &bank->bufs.lf_left_info);
		avd_buf_free(avd, &bank->bufs.lf_left);
	}

	kfree(vp9_ctx);
}

static void avd_vp9_stop(struct avd_ctx *ctx)
{
	/* drain() excludes readiness callbacks before private storage is freed. */
	avd_vp9_free(ctx, ctx->priv);
	ctx->priv = NULL;
	ctx->scratch_sized = false;
}

/*
 * The segmentation map holds a 3-bit segment id for each 8x8 block of the
 * picture, 24 bytes per 64x64 superblock. Sized from the width alone (eight
 * superblock rows), it overflowed its 16 KiB page once a picture had more
 * than about 43700 blocks (1440x2048 and up): the decoder wrote and read the
 * bottom of the map outside the buffer.
 */
VISIBLE_IF_KUNIT u32 avd_vp9_seg_map_size(u32 width, u32 height)
{
	return DIV_ROUND_UP(width, 64) * DIV_ROUND_UP(height, 64) * 24;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_seg_map_size);

static int avd_vp9_start(struct avd_ctx *ctx)
{
	struct avd_vp9_ctx *vp9_ctx;
	int ret;

	vp9_ctx = kzalloc(sizeof(*vp9_ctx), GFP_KERNEL);
	if (!vp9_ctx)
		return -ENOMEM;

	vp9_ctx->nbanks = avd_qfw_has_vp_done(ctx->dev) ? AVD_VP9_BANKS : 1;
	vp9_ctx->b = &vp9_ctx->bank[0];
	vp9_ctx->stale_probs = AVD_VP9_ALL_PROBS;
	for (unsigned int i = 0; i < ARRAY_SIZE(vp9_ctx->seg_buf); i++) {
		ret = avd_buf_alloc(ctx->dev, &vp9_ctx->seg_buf[i],
				    avd_vp9_seg_map_size(fmt_width(ctx),
							 fmt_height(ctx)));
		if (ret)
			goto err_free_ctx;
	}
	for (unsigned int i = 0; i < vp9_ctx->nbanks; i++) {
		ret = avd_vp9_alloc_bufs(ctx, &vp9_ctx->bank[i]);
		if (ret)
			goto err_free_ctx;
		avd_init_v4l2_vp9_count_tbl(&vp9_ctx->bank[i]);
	}
	ctx->max_frames = vp9_ctx->nbanks;
	/* avd_vp9_alloc_bufs() sized the scratch for this depth */
	ctx->scratch_fmt = ctx->image_fmt;
	ctx->scratch_sized = true;
	/* job_ready can run while STREAMON is still initializing this codec. */
	smp_store_release(&ctx->priv, vp9_ctx);

	return 0;

err_free_ctx:
	avd_vp9_free(ctx, vp9_ctx);
	return ret;
}

static enum avd_image_fmt avd_vp9_get_image_fmt(struct avd_ctx *ctx,
						struct v4l2_ctrl *ctrl)
{
	if (ctrl->id != V4L2_CID_STATELESS_VP9_FRAME)
		return AVD_IMG_FMT_ANY;

	return avd_vp9_frame_image_fmt(ctrl->p_new.p_vp9_frame);
}

static int avd_vp9_try_ctrl(struct avd_ctx *ctx, struct v4l2_ctrl *ctrl)
{
	const struct v4l2_ctrl_vp9_frame *frame = ctrl->p_new.p_vp9_frame;
	struct vb2_queue *vq;

	if (ctrl->id != V4L2_CID_STATELESS_VP9_FRAME)
		return 0;

	/*
	 * The OUTPUT format is fixed while its queue streams and the scratch
	 * is sized from it: a larger frame cannot be decoded, as the run
	 * finds too. Before that the format may still be set to the stream's.
	 */
	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (vb2_is_streaming(vq) &&
	    !avd_vp9_frame_fits(frame, fmt_width(ctx), fmt_height(ctx)))
		return -EINVAL;

	return avd_vp9_validate_frame(ctx, frame);
}

static unsigned int avd_vp9_pp_kicks(struct avd_ctx *ctx)
{
	struct avd_vp9_ctx *priv = ctx->priv;

	return max_t(u32, priv->b->submit_num, 1);
}

static void avd_vp9_submit(struct avd_ctx *ctx)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	struct avd_dev *avd = ctx->dev;
	u32 submit_mask = ctx->dev->variant->revision == 3 ?
				  AVD_OP_EXEC_REV3_VP9_MASK :
				  0;

	writel(AVD_OP_EXEC | submit_mask |
		       AVD_OP_EXEC_FLAG_START_REV4(avd->variant->revision ==
						   4) |
		       AVD_OP_EXEC_FLAG_START_REV3(avd->variant->revision ==
						   3) |
		       AVD_OP_EXEC_FIFO_IDX(ctx->fifo_idx) |
		       AVD_OP_EXEC_FIFO_MASK(avd->variant->fifo_slots),
	       avd->ctrl + avd->variant->submit_offset);
	for (u32 i = 1; i < vp9_ctx->b->submit_num; i++)
		writel(AVD_OP_EXEC | submit_mask |
			       AVD_OP_EXEC_FIFO_IDX(ctx->fifo_idx) |
			       AVD_OP_EXEC_FIFO_MASK(avd->variant->fifo_slots),
		       avd->ctrl + avd->variant->submit_offset);
}

static int avd_vp9_frame_prepare(struct avd_ctx *ctx, struct avd_frame *f)
{
	struct avd_vp9_ctx *vp9_ctx = ctx->priv;
	struct avd_vp9_run run = {};
	const struct v4l2_ctrl_vp9_compressed_hdr *prob_updates;
	const struct v4l2_ctrl_vp9_frame *frame;
	struct avd_decoded_buffer *dst, *ref_buf[3];
	u8 *fp, *dim, *hdr, *bufs;
	u32 num_cols, num_rows, num_tiles, sb_cols, sb_rows;
	u32 bytesperline, dims;
	bool intra_only;
	unsigned int i, row, col, tile_idx = 0;
	int ret;

	if (!f->fp || !f->fp->cpu || f->fp->size < AVD_T6040_VP9_END)
		return -EOPNOTSUPP;

	avd_frame_run_init(ctx, f, &run.base);
	if (run.base.setup_err)
		return run.base.setup_err;

	ret = avd_vp9_validate_run(ctx, &run);
	if (ret)
		return ret;

	frame = run.decode_params;
	prob_updates = run.prob_updates;
	num_cols = 1U << frame->tile_cols_log2;
	num_rows = 1U << frame->tile_rows_log2;
	num_tiles = num_cols * num_rows;
	if (num_tiles > AVD_T6040_VP9_MAX_TILES)
		return -EINVAL;

	avd_vp9_prepare_state(ctx, &run);
	init_probs(ctx, &run);

	dst = vb2_to_avd_decoded_buf(&run.base.bufs.dst->vb2_buf);
	update_dec_buf_info(dst, frame);
	update_ctx_cur_info(vp9_ctx, dst, frame);

	fp = f->fp->cpu;
	memset(fp, 0, AVD_T6040_VP9_WORKS_OFF +
	       num_tiles * AVD_T6040_VP9_WORK_STRIDE);

	avd_t6040_put_le32(fp, AVD_T6040_FP_CODEC, AVD_T6040_CODEC_VP9);
	avd_t6040_put_le32(fp, AVD_T6040_FP_FRAME_NUM, f->frame_num);
	avd_t6040_put_le16(fp, AVD_T6040_VP9_NUM_WORKS, num_tiles);
	avd_t6040_put_le32(fp, AVD_T6040_VP9_WORK_OFF, AVD_T6040_VP9_WORKS_OFF);

	dims = AVD_HDR_HEIGHT(frame->frame_height_minus_1) |
	       AVD_HDR_WIDTH(frame->frame_width_minus_1);
	intra_only = !!(frame->flags & (V4L2_VP9_FRAME_FLAG_KEY_FRAME |
					V4L2_VP9_FRAME_FLAG_INTRA_ONLY));

	dim = fp + AVD_T6040_VP9_DIM_OFF;
	avd_t6040_put_le32(dim, 0x00, dims);
	avd_t6040_put_le32(dim, 0x04,
			   AVD_HDR_COMMON_CHROMA_FORMAT(1) |
			   AVD_HDR_COMMON_BIT_DEPTH_C(frame->profile) |
			   AVD_HDR_COMMON_BIT_DEPTH_L(frame->bit_depth - 8) |
			   AVD_HDR_COMMON_LUMA_CBS(3) |
			   AVD_HDR_COMMON_LUMA_TBS(min(prob_updates->tx_mode, 3)) |
			   AVD_HDR_COMMON_FLAG0(prob_updates->tx_mode &
						V4L2_VP9_TX_MODE_SELECT));

	hdr = fp + AVD_T6040_VP9_HDR_OFF;
	avd_t6040_put_le32(hdr, 0x00,
			   AVD_OP_HDR | AVD_OP_HDR_FLAG_DECOMP(ctx->decomp) |
			   AVD_OP_HDR_FLAG_INTRA(intra_only) |
			   AVD_OP_HDR_CONST | AVD_OP_HDR_FLAG_PIPE_STATE(1));
	avd_t6040_put_le32(hdr, 0x04, AVD_HDR_CODEC_MODE(AVD_CODEC_VP9));
	avd_t6040_put_le32(hdr, 0x08, dims);
	avd_t6040_put_le32(hdr, 0x10, make_flags1(ctx, &run));
	avd_t6040_put_le32(hdr, 0x14,
			   VP9_LF_SHARPNESS(frame->lf.sharpness) |
			   (frame->lf.flags & V4L2_VP9_LOOP_FILTER_FLAG_DELTA_ENABLED ?
			    VP9_LF_REF0(frame->lf.ref_deltas[0]) |
			    VP9_LF_REF1(frame->lf.ref_deltas[1]) |
			    VP9_LF_REF2(frame->lf.ref_deltas[2]) |
			    VP9_LF_REF3(frame->lf.ref_deltas[3]) : 0));
	avd_t6040_put_le32(hdr, 0x18,
			   VP9_LF_LV(frame->lf.level) |
			   (frame->lf.flags & V4L2_VP9_LOOP_FILTER_FLAG_DELTA_ENABLED ?
			    VP9_LF_MODE0(frame->lf.mode_deltas[0]) |
			    VP9_LF_MODE1(frame->lf.mode_deltas[1]) : 0));
	avd_t6040_put_le32(hdr, 0x1c,
			   VP9_Q_IDX(frame->quant.base_q_idx) |
			   VP9_Q_DC_Y(frame->quant.delta_q_y_dc) |
			   VP9_Q_DC_UV(frame->quant.delta_q_uv_dc) |
			   VP9_Q_AC_UV(frame->quant.delta_q_uv_ac));
	for (i = 0; i < 8; i++)
		avd_t6040_put_le32(hdr, 0x20 + i * 4,
				   seg_features(ctx, &run, i));
	avd_t6040_put_le32(hdr, 0x64, dims);
	avd_t6040_put_le32(hdr, 0x68, AVD_HDR_FEAT_VP9);

	bufs = fp + AVD_T6040_VP9_BUFS_OFF;
	for (i = 0; i < AVD_T6040_FIFO_SLOTS; i++)
		avd_t6040_put_iova_split(bufs, i * 4, 0x110 + i * 4,
					 vp9_ctx->b->bufs.inst.addr);

	avd_t6040_put_iova_split(bufs, 0x78, 0x14c, vp9_ctx->b->bufs.counts.addr);
	avd_t6040_put_iova_split(bufs, 0x7c, 0x150, vp9_ctx->b->bufs.pipe_state.addr);
	avd_t6040_put_iova_split(bufs, 0x80, 0x154, vp9_ctx->b->bufs.ip_above.addr);
	avd_t6040_put_iova_split(bufs, 0x84, 0x158, vp9_ctx->b->bufs.lf_above.addr);
	avd_t6040_put_iova_split(bufs, 0x8c, 0x160, vp9_ctx->b->bufs.lf_left.addr);
	avd_t6040_put_iova_split(bufs, 0x90, 0x164, vp9_ctx->b->bufs.lf_left_info.addr);
	avd_t6040_put_iova_split(bufs, 0x98, 0x16c, vp9_ctx->b->bufs.az_left.addr);
	avd_t6040_put_iova_split(bufs, 0x9c, 0x170, vp9_ctx->b->bufs.probs.addr);
	avd_t6040_put_iova_split(bufs, 0xa0, 0x174, vp9_ctx->seg_buf[vp9_ctx->seg_cur].addr);
	avd_t6040_put_iova_split(bufs, 0xa4, 0x178, vp9_ctx->seg_buf[vp9_ctx->seg_cur].addr);
	avd_t6040_put_iova_split(bufs, 0xa8, 0x17c, vp9_ctx->b->bufs.color.addr);
	avd_t6040_put_iova_split(bufs, 0xac, 0x180,
				 avd_vp9_uses_prev_mv(frame, &vp9_ctx->last) ?
				 vp9_ctx->last.color : vp9_ctx->b->bufs.color.addr);
	avd_t6040_put_iova_split(bufs, 0xb0, 0x184, vp9_ctx->b->bufs.above_info.addr);

	for (i = 0; i < 4; i++)
		avd_t6040_put_iova_split(bufs, 0xb4 + i * 4, 0x188 + i * 4,
					 run.base.comp_out + ctx->comp.offsets[i]);

	bytesperline = ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	avd_t6040_put_iova_split(bufs, 0x100, 0x1c8, run.base.y_out);
	avd_t6040_put_iova_split(bufs, 0x104, 0x1cc, run.base.uv_out);
	avd_t6040_put_le32(bufs, 0x108, bytesperline);
	avd_t6040_put_le32(bufs, 0x10c, bytesperline);

	if (!intra_only) {
		ref_buf[0] = avd_get_ref_buf(ctx, &dst->base.vb, frame->last_frame_ts);
		ref_buf[1] = avd_get_ref_buf(ctx, &dst->base.vb, frame->golden_frame_ts);
		ref_buf[2] = avd_get_ref_buf(ctx, &dst->base.vb, frame->alt_frame_ts);

		for (i = 0; i < 3; i++) {
			struct vb2_buffer *ref_vb = &ref_buf[i]->base.vb.vb2_buf;
			dma_addr_t addr = vb2_dma_contig_plane_dma_addr(ref_vb, 0) +
					  ref_buf[i]->comp.start_offset;
			u32 xscale = (ref_buf[i]->vp9.width << VP9_REF_SCALE_SHIFT) /
				     dst->vp9.width;
			u32 yscale = (ref_buf[i]->vp9.height << VP9_REF_SCALE_SHIFT) /
				     dst->vp9.height;

			avd_t6040_put_le32(hdr, 0x6c + i * 4, AVD_REF_FLAG_CONST);
			avd_t6040_put_le32(hdr, 0x40 + i * 4,
					   AVD_HDR_HEIGHT(ref_buf[i]->vp9.height - 1) |
					   AVD_HDR_WIDTH(ref_buf[i]->vp9.width - 1));
			avd_t6040_put_le32(hdr, 0x4c + i * 4,
					   AVD_HDR_HEIGHT(yscale) |
					   AVD_HDR_WIDTH(xscale));
			avd_t6040_put_iova_split(bufs, 0xd0 + i * 4, 0x198 + i * 4,
						 addr + ref_buf[i]->comp.offsets[0]);
			avd_t6040_put_iova_split(bufs, 0xdc + i * 4, 0x1a4 + i * 4,
						 addr + ref_buf[i]->comp.offsets[1]);
			avd_t6040_put_iova_split(bufs, 0xe8 + i * 4, 0x1b0 + i * 4,
						 addr + ref_buf[i]->comp.offsets[2]);
			avd_t6040_put_iova_split(bufs, 0xf4 + i * 4, 0x1bc + i * 4,
						 addr + ref_buf[i]->comp.offsets[3]);
		}
	}

	avd_t6040_put_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF, num_cols);
	avd_t6040_put_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF + 2, num_rows);

	sb_cols = (((frame->frame_width_minus_1 + 8) >> 3) + 7) >> 3;
	sb_rows = (((frame->frame_height_minus_1 + 8) >> 3) + 7) >> 3;

	for (row = 0; row < num_rows; row++) {
		for (col = 0; col < num_cols; col++) {
			const struct avd_vp9_tile *tile = &run.tiles[tile_idx];
			u8 *w = fp + AVD_T6040_VP9_WORKS_OFF +
				tile_idx * AVD_T6040_VP9_WORK_STRIDE;
			dma_addr_t coded = run.base.coded_in + tile->offset;

			avd_t6040_put_le16(w, 0x04, tile_idx);
			avd_t6040_put_le16(w, 0x0a, tile_idx);
			avd_t6040_put_le16(w, 0x0c, 0x0004);
			avd_t6040_put_le16(w, 0x12, avd_t6040_hi10(coded));
			avd_t6040_put_le32(w, 0x14, (u32)coded);
			avd_t6040_put_le32(w, 0x18, tile->size);
			avd_t6040_put_le16(w, 0x1c, (col * sb_cols) / num_cols);
			avd_t6040_put_le16(w, 0x1e, (row * sb_rows) / num_rows);
			avd_t6040_put_le16(w, 0x20,
					   ((col + 1) * sb_cols) / num_cols - 1);
			avd_t6040_put_le16(w, 0x22,
					   ((row + 1) * sb_rows) / num_rows - 1);

			tile_idx++;
		}
	}

	f->dep = AVD_DEP_PREV_DONE;
	return 0;
}

static int avd_vp9_frame_pack_cmd(struct avd_ctx *ctx, struct avd_frame *f)
{
	u32 work_seq = (f->cmd[1] >> 16) & 0x3fU;

	return avd_t6040_pack_vp9_cmd(f->fp->cpu, f->fp->size, f->fp->addr,
				      work_seq, f->cmd);
}

static void avd_vp9_frame_retire(struct avd_ctx *ctx, struct avd_frame *f,
				 enum vb2_buffer_state result)
{
	avd_vp9_done(ctx, f->src, f->dst, result);
}

const struct avd_codec_frame_ops avd_vp9_frame_ops = {
	.prepare = avd_vp9_frame_prepare,
	.pack_cmd = avd_vp9_frame_pack_cmd,
	.retire = avd_vp9_frame_retire,
};

const struct avd_coded_fmt_ops avd_vp9_fmt_ops = {
	.start = avd_vp9_start,
	.stop = avd_vp9_stop,
	.run = avd_vp9_run,
	.done = avd_vp9_done,
	.vp_done = avd_vp9_vp_done,
	.ready = avd_vp9_ready,
	.submit = avd_vp9_submit,
	.pp_kicks = avd_vp9_pp_kicks,
	.try_ctrl = avd_vp9_try_ctrl,
	.get_image_fmt = avd_vp9_get_image_fmt,
};

#if IS_ENABLED(CONFIG_KUNIT)
int avd_vp9_kunit_update_inter_probs(u8 tx16[2][2], bool *dangling_ptrs)
{
	struct v4l2_ctrl_vp9_frame key = {
		.flags = V4L2_VP9_FRAME_FLAG_KEY_FRAME,
	};
	struct avd_vp9_frame_symbol_counts *hw_cnts;
	struct avd_vp9_ctx *vp9_ctx;
	struct avd_ctx ctx = {};
	struct avd_vp9_bank *bank;

	vp9_ctx = kzalloc_obj(*vp9_ctx);
	if (!vp9_ctx)
		return -ENOMEM;
	hw_cnts = kzalloc_obj(*hw_cnts);
	if (!hw_cnts) {
		kfree(vp9_ctx);
		return -ENOMEM;
	}

	ctx.priv = vp9_ctx;
	vp9_ctx->nbanks = 1;
	bank = &vp9_ctx->bank[0];
	vp9_ctx->b = bank;
	bank->bufs.counts.cpu = hw_cnts;
	avd_init_v4l2_vp9_count_tbl(bank);
	v4l2_vp9_reset_frame_ctx(&key, vp9_ctx->frame_context);

	bank->cur.flags = V4L2_VP9_FRAME_FLAG_REFRESH_FRAME_CTX;
	bank->cur.tx_mode = V4L2_VP9_TX_MODE_SELECT;
	bank->cur.frame_context_idx = 0;

	hw_cnts->tx16p[0][0] = 64;
	hw_cnts->tx16p[0][1] = 8;
	hw_cnts->tx16p[0][2] = 4;
	hw_cnts->tx16p[1][0] = 12;
	hw_cnts->tx16p[1][1] = 48;
	hw_cnts->tx16p[1][2] = 6;
	hw_cnts->tx32p[0][0] = 99;

	avd_vp9_update_probs(&ctx, bank, VB2_BUF_STATE_DONE);

	*dangling_ptrs = bank->cnts.tx16p || bank->cnts.sign ||
			 bank->cnts.classes || bank->cnts.class0 ||
			 bank->cnts.bits || bank->cnts.class0_fp ||
			 bank->cnts.fp || bank->cnts.class0_hp ||
			 bank->cnts.hp;
	memcpy(tx16, vp9_ctx->frame_context[0].tx16, sizeof(vp9_ctx->frame_context[0].tx16));

	kfree(hw_cnts);
	kfree(vp9_ctx);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_kunit_update_inter_probs);

struct avd_vp9_kunit_mem {
	dma_addr_t dma;
	void *vaddr;
};

static void *avd_vp9_kunit_cookie(struct vb2_buffer *vb, void *buf_priv)
{
	struct avd_vp9_kunit_mem *m = buf_priv;

	return &m->dma;
}

static void *avd_vp9_kunit_vaddr(struct vb2_buffer *vb, void *buf_priv)
{
	struct avd_vp9_kunit_mem *m = buf_priv;

	return m->vaddr;
}

static const struct vb2_mem_ops avd_vp9_kunit_mem_ops = {
	.cookie = avd_vp9_kunit_cookie,
	.vaddr = avd_vp9_kunit_vaddr,
};

int avd_vp9_kunit_error_done_preserves_last(bool *last_preserved,
					    bool *seg_reset_preserved,
					    bool *done_updates_last)
{
	struct avd_decoded_buffer *dst;
	struct avd_vp9_ctx *vp9_ctx;
	struct avd_dev *avd;
	struct avd_ctx *ctx;

	avd = kzalloc_obj(*avd);
	ctx = kzalloc_obj(*ctx);
	vp9_ctx = kzalloc_obj(*vp9_ctx);
	dst = kzalloc_obj(*dst);
	if (!avd || !ctx || !vp9_ctx || !dst) {
		kfree(dst);
		kfree(vp9_ctx);
		kfree(ctx);
		kfree(avd);
		return -ENOMEM;
	}

	ctx->dev = avd;
	ctx->priv = vp9_ctx;
	vp9_ctx->nbanks = 1;
	vp9_ctx->b = &vp9_ctx->bank[0];
	vp9_ctx->last.valid = true;
	vp9_ctx->last.width = 1920;
	vp9_ctx->last.height = 1080;
	vp9_ctx->last.flags = V4L2_VP9_FRAME_FLAG_KEY_FRAME;
	vp9_ctx->seg_reset = true;

	vp9_ctx->b->cur.valid = true;
	vp9_ctx->b->cur.width = 1280;
	vp9_ctx->b->cur.height = 720;
	vp9_ctx->b->cur.seg.flags = V4L2_VP9_SEGMENTATION_FLAG_ENABLED |
				    V4L2_VP9_SEGMENTATION_FLAG_UPDATE_MAP;

	avd_vp9_done(ctx, NULL, &dst->base.vb, VB2_BUF_STATE_ERROR);
	*last_preserved = vp9_ctx->last.valid &&
			  vp9_ctx->last.width == 1920 &&
			  vp9_ctx->last.height == 1080 &&
			  vp9_ctx->last.flags == V4L2_VP9_FRAME_FLAG_KEY_FRAME;
	*seg_reset_preserved = vp9_ctx->seg_reset;

	avd_vp9_done(ctx, NULL, &dst->base.vb, VB2_BUF_STATE_DONE);
	*done_updates_last = vp9_ctx->last.valid &&
			     vp9_ctx->last.width == 1280 &&
			     vp9_ctx->last.height == 720 &&
			     !vp9_ctx->seg_reset;

	kfree(dst);
	kfree(vp9_ctx);
	kfree(ctx);
	kfree(avd);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_kunit_error_done_preserves_last);

int avd_vp9_kunit_bad_tiles_preserves_state(int *run_ret,
					    bool *fctx_preserved,
					    bool *seg_preserved)
{
	static const struct v4l2_ctrl_config frame_cfg = {
		.id = V4L2_CID_STATELESS_VP9_FRAME,
	};
	static const struct v4l2_ctrl_config hdr_cfg = {
		.id = V4L2_CID_STATELESS_VP9_COMPRESSED_HDR,
	};
	static const struct avd_variant variant = {
		.revision = 4,
		.quirks = AVD_QUIRK_LSR,
		.capabilities = BIT(AVD_CODEC_VP9),
	};
	struct avd_vp9_kunit_mem src_mem, dst_mem;
	struct avd_frame building = {};
	struct avd_decoded_buffer *dst = NULL;
	struct v4l2_m2m_buffer *src = NULL;
	struct v4l2_m2m_ctx *m2m = NULL;
	struct avd_vp9_ctx *vp9_ctx = NULL;
	struct avd_dev *avd = NULL;
	struct avd_ctx *ctx = NULL;
	struct v4l2_ctrl *fctrl, *hctrl;
	struct v4l2_ctrl_vp9_frame *frame;
	u8 payload[4] = {};
	u8 *seg0 = NULL, *seg1 = NULL;
	struct avd_vp9_probs *probs = NULL;
	int ret = 0;

	avd = kzalloc_obj(*avd);
	ctx = kzalloc_obj(*ctx);
	m2m = kzalloc_obj(*m2m);
	vp9_ctx = kzalloc_obj(*vp9_ctx);
	src = kzalloc_obj(*src);
	dst = kzalloc_obj(*dst);
	seg0 = kzalloc(64, GFP_KERNEL);
	seg1 = kzalloc(64, GFP_KERNEL);
	probs = kzalloc_obj(*probs);
	if (!avd || !ctx || !m2m || !vp9_ctx || !src || !dst ||
	    !seg0 || !seg1 || !probs) {
		ret = -ENOMEM;
		goto out;
	}

	memset(seg0, 0x5a, 64);
	memset(seg1, 0x5a, 64);
	avd->variant = &variant;
	avd->capabilities = BIT(AVD_CODEC_VP9);
	avd->backend = &avd_open_backend;
	building.ctx = ctx;
	avd->building = &building;

	ctx->dev = avd;
	ctx->priv = vp9_ctx;
	ctx->fh.m2m_ctx = m2m;
	ctx->coded_fmt_desc = avd_find_coded_fmt_desc(ctx,
						      V4L2_PIX_FMT_VP9_FRAME);
	if (!ctx->coded_fmt_desc) {
		ret = -EINVAL;
		goto out;
	}
	ctx->coded_fmt.fmt.pix_mp.width = 1920;
	ctx->coded_fmt.fmt.pix_mp.height = 1088;
	ctx->decoded_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	ctx->decoded_fmt.fmt.pix_mp.width = 1920;
	ctx->decoded_fmt.fmt.pix_mp.height = 1088;
	ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline = 1920;
	ctx->image_fmt = AVD_IMG_FMT_420_8BIT;
	fill_comp(&ctx->comp, AVD_IMG_FMT_420_8BIT, 1920, 1088);
	ctx->fifo_size = avd_fifo_size(1920, 1088);
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);

	INIT_LIST_HEAD(&m2m->out_q_ctx.rdy_queue);
	INIT_LIST_HEAD(&m2m->cap_q_ctx.rdy_queue);
	spin_lock_init(&m2m->out_q_ctx.rdy_spinlock);
	spin_lock_init(&m2m->cap_q_ctx.rdy_spinlock);
	m2m->out_q_ctx.q.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	m2m->out_q_ctx.q.mem_ops = &avd_vp9_kunit_mem_ops;
	m2m->cap_q_ctx.q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	m2m->cap_q_ctx.q.mem_ops = &avd_vp9_kunit_mem_ops;

	src_mem = (struct avd_vp9_kunit_mem){
		.dma = 0x220000000ULL,
		.vaddr = payload,
	};
	dst_mem = (struct avd_vp9_kunit_mem){
		.dma = 0x230000000ULL,
		.vaddr = NULL,
	};

	src->vb.vb2_buf.vb2_queue = &m2m->out_q_ctx.q;
	src->vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->vb.vb2_buf.num_planes = 1;
	src->vb.vb2_buf.planes[0].mem_priv = &src_mem;
	src->vb.vb2_buf.planes[0].length = sizeof(payload);
	src->vb.vb2_buf.planes[0].bytesused = sizeof(payload);

	dst->base.vb.vb2_buf.vb2_queue = &m2m->cap_q_ctx.q;
	dst->base.vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst->base.vb.vb2_buf.num_planes = 1;
	dst->base.vb.vb2_buf.planes[0].mem_priv = &dst_mem;
	dst->base.vb.vb2_buf.planes[0].length = 1920 * 1088 * 2;

	v4l2_m2m_buf_queue(m2m, &src->vb);
	v4l2_m2m_buf_queue(m2m, &dst->base.vb);

	v4l2_ctrl_handler_init(&ctx->ctrl_hdl, 2);
	fctrl = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &frame_cfg, NULL);
	hctrl = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &hdr_cfg, NULL);
	if (ctx->ctrl_hdl.error || !fctrl || !hctrl) {
		ret = ctx->ctrl_hdl.error ?: -ENOMEM;
		goto out_hdl;
	}
	frame = fctrl->p_cur.p;
	frame->profile = 0;
	frame->bit_depth = 8;
	frame->frame_width_minus_1 = 1279;
	frame->frame_height_minus_1 = 719;
	frame->flags = V4L2_VP9_FRAME_FLAG_KEY_FRAME;
	/* Header exceeds the 4-byte payload, forcing tile parsing to fail. */
	frame->uncompressed_header_size = 16;

	vp9_ctx->nbanks = 1;
	vp9_ctx->b = &vp9_ctx->bank[0];
	vp9_ctx->b->bufs.probs.cpu = probs;
	vp9_ctx->seg_buf[0].cpu = seg0;
	vp9_ctx->seg_buf[0].size = 64;
	vp9_ctx->seg_buf[1].cpu = seg1;
	vp9_ctx->seg_buf[1].size = 64;
	vp9_ctx->last.valid = true;
	vp9_ctx->last.width = 1920;
	vp9_ctx->last.height = 1080;
	vp9_ctx->seg_cur = 0;
	vp9_ctx->seg_reset = false;
	vp9_ctx->frame_context[0].tx8[0][0] = 0x77;

	*run_ret = avd_vp9_run(ctx);
	avd_frame_put_refs(&building);
	*fctx_preserved = vp9_ctx->frame_context[0].tx8[0][0] == 0x77;
	*seg_preserved = vp9_ctx->seg_cur == 0 && !vp9_ctx->seg_reset &&
			 seg1[0] == 0x5a;

	kvfree(ctx->job.segments);
out_hdl:
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
out:
	kfree(probs);
	kfree(seg1);
	kfree(seg0);
	kfree(dst);
	kfree(src);
	kfree(vp9_ctx);
	kfree(m2m);
	kfree(ctx);
	kfree(avd);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_kunit_bad_tiles_preserves_state);

int avd_vp9_kunit_bad_ref_preserves_state(u32 ref_w, u32 ref_h,
					  u32 dst_w, u32 dst_h,
					  int *run_ret,
					  bool *fctx_preserved,
					  bool *seg_preserved)
{
	static const struct v4l2_ctrl_config frame_cfg = {
		.id = V4L2_CID_STATELESS_VP9_FRAME,
	};
	static const struct v4l2_ctrl_config hdr_cfg = {
		.id = V4L2_CID_STATELESS_VP9_COMPRESSED_HDR,
	};
	static const struct avd_variant variant = {
		.revision = 4,
		.quirks = AVD_QUIRK_LSR,
		.capabilities = BIT(AVD_CODEC_VP9),
	};
	struct avd_vp9_kunit_mem src_mem, dst_mem;
	struct avd_frame building = {};
	struct avd_decoded_buffer *dst = NULL, *ref = NULL;
	struct v4l2_m2m_buffer *src = NULL;
	struct v4l2_m2m_ctx *m2m = NULL;
	struct avd_vp9_ctx *vp9_ctx = NULL;
	struct avd_dev *avd = NULL;
	struct avd_ctx *ctx = NULL;
	struct v4l2_ctrl *fctrl, *hctrl;
	struct v4l2_ctrl_vp9_frame *frame;
	u8 payload[8] = {};
	u8 *seg0 = NULL, *seg1 = NULL;
	struct avd_vp9_probs *probs = NULL;
	int ret = 0;

	avd = kzalloc_obj(*avd);
	ctx = kzalloc_obj(*ctx);
	m2m = kzalloc_obj(*m2m);
	vp9_ctx = kzalloc_obj(*vp9_ctx);
	src = kzalloc_obj(*src);
	dst = kzalloc_obj(*dst);
	ref = kzalloc_obj(*ref);
	seg0 = kzalloc(64, GFP_KERNEL);
	seg1 = kzalloc(64, GFP_KERNEL);
	probs = kzalloc_obj(*probs);
	if (!avd || !ctx || !m2m || !vp9_ctx || !src || !dst || !ref ||
	    !seg0 || !seg1 || !probs) {
		ret = -ENOMEM;
		goto out;
	}

	memset(seg0, 0x5a, 64);
	memset(seg1, 0x5a, 64);
	avd->variant = &variant;
	avd->capabilities = BIT(AVD_CODEC_VP9);
	avd->backend = &avd_open_backend;
	building.ctx = ctx;
	avd->building = &building;

	ctx->dev = avd;
	ctx->priv = vp9_ctx;
	ctx->fh.m2m_ctx = m2m;
	ctx->coded_fmt_desc = avd_find_coded_fmt_desc(ctx,
						      V4L2_PIX_FMT_VP9_FRAME);
	if (!ctx->coded_fmt_desc) {
		ret = -EINVAL;
		goto out;
	}
	ctx->coded_fmt.fmt.pix_mp.width = 1920;
	ctx->coded_fmt.fmt.pix_mp.height = 1088;
	ctx->decoded_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	ctx->decoded_fmt.fmt.pix_mp.width = 1920;
	ctx->decoded_fmt.fmt.pix_mp.height = 1088;
	ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline = 1920;
	ctx->image_fmt = AVD_IMG_FMT_420_8BIT;
	fill_comp(&ctx->comp, AVD_IMG_FMT_420_8BIT, 1920, 1088);
	ctx->fifo_size = avd_fifo_size(1920, 1088);
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);

	INIT_LIST_HEAD(&m2m->out_q_ctx.rdy_queue);
	INIT_LIST_HEAD(&m2m->cap_q_ctx.rdy_queue);
	spin_lock_init(&m2m->out_q_ctx.rdy_spinlock);
	spin_lock_init(&m2m->cap_q_ctx.rdy_spinlock);
	m2m->out_q_ctx.q.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	m2m->out_q_ctx.q.mem_ops = &avd_vp9_kunit_mem_ops;
	m2m->cap_q_ctx.q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	m2m->cap_q_ctx.q.mem_ops = &avd_vp9_kunit_mem_ops;

	src_mem = (struct avd_vp9_kunit_mem){
		.dma = 0x220000000ULL,
		.vaddr = payload,
	};
	dst_mem = (struct avd_vp9_kunit_mem){
		.dma = 0x230000000ULL,
		.vaddr = NULL,
	};

	src->vb.vb2_buf.vb2_queue = &m2m->out_q_ctx.q;
	src->vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->vb.vb2_buf.num_planes = 1;
	src->vb.vb2_buf.planes[0].mem_priv = &src_mem;
	src->vb.vb2_buf.planes[0].length = sizeof(payload);
	src->vb.vb2_buf.planes[0].bytesused = sizeof(payload);

	dst->base.vb.vb2_buf.vb2_queue = &m2m->cap_q_ctx.q;
	dst->base.vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst->base.vb.vb2_buf.num_planes = 1;
	dst->base.vb.vb2_buf.planes[0].mem_priv = &dst_mem;
	dst->base.vb.vb2_buf.planes[0].length = 1920 * 1088 * 2;

	ref->base.vb.vb2_buf.vb2_queue = &m2m->cap_q_ctx.q;
	ref->vp9.width = ref_w;
	ref->vp9.height = ref_h;
	avd_ref_publish(ctx, ref, 1234);

	v4l2_m2m_buf_queue(m2m, &src->vb);
	v4l2_m2m_buf_queue(m2m, &dst->base.vb);

	v4l2_ctrl_handler_init(&ctx->ctrl_hdl, 2);
	fctrl = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &frame_cfg, NULL);
	hctrl = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &hdr_cfg, NULL);
	if (ctx->ctrl_hdl.error || !fctrl || !hctrl) {
		ret = ctx->ctrl_hdl.error ?: -ENOMEM;
		goto out_hdl;
	}
	frame = fctrl->p_cur.p;
	frame->profile = 0;
	frame->bit_depth = 8;
	frame->frame_width_minus_1 = dst_w - 1;
	frame->frame_height_minus_1 = dst_h - 1;
	frame->flags = 0;
	frame->uncompressed_header_size = 1;
	frame->compressed_header_size = 1;
	frame->last_frame_ts = 1234;

	vp9_ctx->nbanks = 1;
	vp9_ctx->b = &vp9_ctx->bank[0];
	vp9_ctx->b->bufs.probs.cpu = probs;
	vp9_ctx->seg_buf[0].cpu = seg0;
	vp9_ctx->seg_buf[0].size = 64;
	vp9_ctx->seg_buf[1].cpu = seg1;
	vp9_ctx->seg_buf[1].size = 64;
	vp9_ctx->last.valid = true;
	vp9_ctx->last.width = 1920;
	vp9_ctx->last.height = 1080;
	vp9_ctx->seg_cur = 0;
	vp9_ctx->seg_reset = false;
	vp9_ctx->frame_context[0].tx8[0][0] = 0x77;

	*run_ret = avd_vp9_run(ctx);
	avd_frame_put_refs(&building);
	*fctx_preserved = vp9_ctx->frame_context[0].tx8[0][0] == 0x77;
	*seg_preserved = vp9_ctx->seg_cur == 0 && !vp9_ctx->seg_reset &&
			 seg1[0] == 0x5a;

	kvfree(ctx->job.segments);
out_hdl:
	avd_ref_withdraw(ctx, ref);
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
out:
	kfree(probs);
	kfree(seg1);
	kfree(seg0);
	kfree(ref);
	kfree(dst);
	kfree(src);
	kfree(vp9_ctx);
	kfree(m2m);
	kfree(ctx);
	kfree(avd);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(avd_vp9_kunit_bad_ref_preserves_state);
#endif

#if IS_REACHABLE(CONFIG_VIDEO_APPLE_AVD_KUNIT_TEST)
#include <kunit/test.h>

static void avd_vp9_uses_prev_mv_test(struct kunit *test)
{
	struct v4l2_ctrl_vp9_frame frame = {
		.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME,
		.frame_width_minus_1 = 1279,
		.frame_height_minus_1 = 719,
	};
	struct avd_vp9_frame_info last = {
		.valid = true,
		.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME,
		.width = 1280,
		.height = 720,
	};

	/* Normal inter frame after a same-size shown inter frame uses prev MVs. */
	KUNIT_EXPECT_TRUE(test, avd_vp9_uses_prev_mv(&frame, &last));

	/* Current intra-only, key, or error-resilient frames must not use prev MVs. */
	frame.flags = V4L2_VP9_FRAME_FLAG_INTRA_ONLY | V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	KUNIT_EXPECT_FALSE(test, avd_vp9_uses_prev_mv(&frame, &last));

	frame.flags = V4L2_VP9_FRAME_FLAG_KEY_FRAME | V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	KUNIT_EXPECT_FALSE(test, avd_vp9_uses_prev_mv(&frame, &last));

	frame.flags = V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT | V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	KUNIT_EXPECT_FALSE(test, avd_vp9_uses_prev_mv(&frame, &last));

	/* An inter frame following an intra-only or key frame must not use prev MVs. */
	frame.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	last.flags = V4L2_VP9_FRAME_FLAG_INTRA_ONLY | V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	KUNIT_EXPECT_FALSE(test, avd_vp9_uses_prev_mv(&frame, &last));

	last.flags = V4L2_VP9_FRAME_FLAG_KEY_FRAME | V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	KUNIT_EXPECT_FALSE(test, avd_vp9_uses_prev_mv(&frame, &last));

	/* Unshown or different-size previous inter frame disables prev MVs. */
	last.flags = 0;
	KUNIT_EXPECT_FALSE(test, avd_vp9_uses_prev_mv(&frame, &last));

	last.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	last.width = 640;
	KUNIT_EXPECT_FALSE(test, avd_vp9_uses_prev_mv(&frame, &last));
}

static void avd_vp9_past_independence_seg_reset_test(struct kunit *test)
{
	static const u32 past_indep_flags[] = {
		V4L2_VP9_FRAME_FLAG_KEY_FRAME,
		V4L2_VP9_FRAME_FLAG_INTRA_ONLY,
		V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT,
	};
	struct v4l2_ctrl_vp9_compressed_hdr *prob_updates;
	struct v4l2_ctrl_vp9_frame frame = {
		.frame_width_minus_1 = 1279,
		.frame_height_minus_1 = 719,
	};
	struct avd_decoded_buffer *dst;
	struct avd_vp9_ctx *vp9_ctx;
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_vp9_run run = {};
	u8 *seg0, *seg1;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	vp9_ctx = kunit_kzalloc(test, sizeof(*vp9_ctx), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	prob_updates = kunit_kzalloc(test, sizeof(*prob_updates), GFP_KERNEL);
	seg0 = kunit_kzalloc(test, 64, GFP_KERNEL);
	seg1 = kunit_kzalloc(test, 64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, vp9_ctx);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, prob_updates);
	KUNIT_ASSERT_NOT_NULL(test, seg0);
	KUNIT_ASSERT_NOT_NULL(test, seg1);

	avd->backend = &avd_open_backend;
	ctx->dev = avd;
	ctx->priv = vp9_ctx;
	vp9_ctx->nbanks = 1;
	vp9_ctx->b = &vp9_ctx->bank[0];
	vp9_ctx->seg_buf[0].cpu = seg0;
	vp9_ctx->seg_buf[0].size = 64;
	vp9_ctx->seg_buf[1].cpu = seg1;
	vp9_ctx->seg_buf[1].size = 64;
	run.base.bufs.dst = &dst->base.vb;
	run.decode_params = &frame;
	run.prob_updates = prob_updates;

	/* First frame past-independent: sets seg_reset without swapping seg_cur. */
	frame.flags = V4L2_VP9_FRAME_FLAG_INTRA_ONLY;
	vp9_ctx->last.valid = false;
	vp9_ctx->seg_cur = 0;
	vp9_ctx->seg_reset = false;
	avd_vp9_prepare_state(ctx, &run);
	KUNIT_EXPECT_EQ(test, vp9_ctx->seg_cur, 0U);
	KUNIT_EXPECT_TRUE(test, vp9_ctx->seg_reset);

	/* Same-size normal inter frame preserves seg_cur and seg_reset = false. */
	memset(seg0, 0xa5, 64);
	memset(seg1, 0x5a, 64);
	vp9_ctx->last.valid = true;
	vp9_ctx->last.width = 1280;
	vp9_ctx->last.height = 720;
	vp9_ctx->last.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	vp9_ctx->seg_cur = 0;
	vp9_ctx->seg_reset = false;
	frame.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	avd_vp9_prepare_state(ctx, &run);
	KUNIT_EXPECT_EQ(test, vp9_ctx->seg_cur, 0U);
	KUNIT_EXPECT_FALSE(test, vp9_ctx->seg_reset);
	KUNIT_EXPECT_EQ(test, seg0[0], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, seg1[0], (u8)0x5a);

	/* Every past-independent flag swaps and clears the spare seg buffer at same size. */
	for (unsigned int i = 0; i < ARRAY_SIZE(past_indep_flags); i++) {
		struct v4l2_ctrl_vp9_frame keep = {
			.frame_width_minus_1 = 1279,
			.frame_height_minus_1 = 719,
			.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME,
			.seg.flags = V4L2_VP9_SEGMENTATION_FLAG_ENABLED,
		};
		struct avd_vp9_run keep_run = {
			.base.bufs.dst = &dst->base.vb,
			.decode_params = &keep,
		};
		struct avd_frame building = { .ctx = ctx };

		avd->building = &building;
		spin_lock_init(&ctx->ref_lock);
		INIT_LIST_HEAD(&ctx->refs);
		init_waitqueue_head(&ctx->ref_wait);

		memset(seg0, 0xa5, 64);
		memset(seg1, 0x5a, 64);
		vp9_ctx->seg_cur = 0;
		vp9_ctx->seg_reset = false;
		frame.flags = past_indep_flags[i];
		frame.seg.flags = 0;

		avd_vp9_prepare_state(ctx, &run);
		KUNIT_EXPECT_EQ(test, vp9_ctx->seg_cur, 1U);
		KUNIT_EXPECT_TRUE(test, vp9_ctx->seg_reset);
		KUNIT_EXPECT_EQ(test, seg0[0], (u8)0xa5);
		KUNIT_EXPECT_EQ(test, seg1[0], (u8)0x00);
		KUNIT_EXPECT_EQ(test, seg1[63], (u8)0x00);

		/* A subsequent inter frame keeping the map receives VP9_SEG_RESET. */
		KUNIT_EXPECT_NE(test, make_flags1(ctx, &keep_run) & VP9_SEG_RESET(1), 0U);
		avd_frame_put_refs(&building);
	}
}

static void avd_vp9_make_flags1_refs_test(struct kunit *test)
{
	struct avd_decoded_buffer *dst, *ref_a, *ref_b, *ref_c;
	struct avd_vp9_ctx *vp9_ctx;
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_frame building = {};
	struct v4l2_ctrl_vp9_frame frame = {};
	struct avd_vp9_run run = {};
	u32 flags;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	vp9_ctx = kunit_kzalloc(test, sizeof(*vp9_ctx), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	ref_a = kunit_kzalloc(test, sizeof(*ref_a), GFP_KERNEL);
	ref_b = kunit_kzalloc(test, sizeof(*ref_b), GFP_KERNEL);
	ref_c = kunit_kzalloc(test, sizeof(*ref_c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, vp9_ctx);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, ref_a);
	KUNIT_ASSERT_NOT_NULL(test, ref_b);
	KUNIT_ASSERT_NOT_NULL(test, ref_c);

	ctx->dev = avd;
	ctx->priv = vp9_ctx;
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);
	building.ctx = ctx;
	avd->building = &building;

	avd_ref_publish(ctx, ref_a, 100);
	avd_ref_publish(ctx, ref_b, 200);
	avd_ref_publish(ctx, ref_c, 300);

	run.base.bufs.dst = &dst->base.vb;
	run.decode_params = &frame;

	/* alt == last && alt != golden must select VP9_LAST_FRAME, not VP9_ALTREF_FRAME. */
	frame.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME;
	frame.last_frame_ts = 100;
	frame.golden_frame_ts = 200;
	frame.alt_frame_ts = 100;
	flags = make_flags1(ctx, &run);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(2, 0), flags), (u32)VP9_LAST_FRAME);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(6, 4), flags), (u32)VP9_GOLDEN_FRAME);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(10, 8), flags), (u32)VP9_LAST_FRAME);
	avd_frame_put_refs(&building);

	/* alt == golden && alt != last selects VP9_GOLDEN_FRAME. */
	frame.last_frame_ts = 100;
	frame.golden_frame_ts = 200;
	frame.alt_frame_ts = 200;
	flags = make_flags1(ctx, &run);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(6, 4), flags), (u32)VP9_GOLDEN_FRAME);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(10, 8), flags), (u32)VP9_GOLDEN_FRAME);
	avd_frame_put_refs(&building);

	/* All three distinct selects LAST, GOLDEN, ALTREF. */
	frame.last_frame_ts = 100;
	frame.golden_frame_ts = 200;
	frame.alt_frame_ts = 300;
	flags = make_flags1(ctx, &run);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(6, 4), flags), (u32)VP9_GOLDEN_FRAME);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(10, 8), flags), (u32)VP9_ALTREF_FRAME);
	avd_frame_put_refs(&building);

	/* golden == last && alt != last selects LAST, LAST, ALTREF. */
	frame.last_frame_ts = 100;
	frame.golden_frame_ts = 100;
	frame.alt_frame_ts = 300;
	flags = make_flags1(ctx, &run);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(6, 4), flags), (u32)VP9_LAST_FRAME);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(10, 8), flags), (u32)VP9_ALTREF_FRAME);
	avd_frame_put_refs(&building);

	/* KEY_FRAME and INTRA_ONLY must not pin references via avd_get_ref_buf(). */
	frame.last_frame_ts = 100;
	frame.golden_frame_ts = 200;
	frame.alt_frame_ts = 300;
	frame.flags = V4L2_VP9_FRAME_FLAG_KEY_FRAME;
	flags = make_flags1(ctx, &run);
	KUNIT_EXPECT_EQ(test, building.num_refs, 0U);
	KUNIT_EXPECT_EQ(test, ref_a->pins, 0U);
	KUNIT_EXPECT_EQ(test, ref_b->pins, 0U);
	KUNIT_EXPECT_EQ(test, ref_c->pins, 0U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(6, 4), flags), (u32)VP9_LAST_FRAME);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(10, 8), flags), (u32)VP9_LAST_FRAME);

	frame.flags = V4L2_VP9_FRAME_FLAG_INTRA_ONLY;
	flags = make_flags1(ctx, &run);
	KUNIT_EXPECT_EQ(test, building.num_refs, 0U);
	KUNIT_EXPECT_EQ(test, ref_a->pins, 0U);
	KUNIT_EXPECT_EQ(test, ref_b->pins, 0U);
	KUNIT_EXPECT_EQ(test, ref_c->pins, 0U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(6, 4), flags), (u32)VP9_LAST_FRAME);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GENMASK(10, 8), flags), (u32)VP9_LAST_FRAME);

	avd_ref_withdraw(ctx, ref_c);
	avd_ref_withdraw(ctx, ref_b);
	avd_ref_withdraw(ctx, ref_a);
}

static void avd_vp9_make_flags1_seg_test(struct kunit *test)
{
	const u32 seg_mask = VP9_SEG_ABS(1) | VP9_SEG_TEMPORAL_UPDATE(1) |
			     VP9_SEG_UPDATE_MAP(1) | VP9_SEG_ENABLED(1);
	const struct {
		const char *name;
		u8 seg_flags;
		u32 expected;
	} cases[] = {
		{
			"temporal map update without update_data",
			V4L2_VP9_SEGMENTATION_FLAG_ENABLED |
			V4L2_VP9_SEGMENTATION_FLAG_UPDATE_MAP |
			V4L2_VP9_SEGMENTATION_FLAG_TEMPORAL_UPDATE,
			VP9_SEG_ENABLED(1) | VP9_SEG_UPDATE_MAP(1) |
			VP9_SEG_TEMPORAL_UPDATE(1),
		},
		{
			"temporal map update with update_data and abs",
			V4L2_VP9_SEGMENTATION_FLAG_ENABLED |
			V4L2_VP9_SEGMENTATION_FLAG_UPDATE_MAP |
			V4L2_VP9_SEGMENTATION_FLAG_TEMPORAL_UPDATE |
			V4L2_VP9_SEGMENTATION_FLAG_UPDATE_DATA |
			V4L2_VP9_SEGMENTATION_FLAG_ABS_OR_DELTA_UPDATE,
			VP9_SEG_ENABLED(1) | VP9_SEG_UPDATE_MAP(1) |
			VP9_SEG_TEMPORAL_UPDATE(1) | VP9_SEG_ABS(1),
		},
		{
			"persisted abs feature mode without map or data update",
			V4L2_VP9_SEGMENTATION_FLAG_ENABLED |
			V4L2_VP9_SEGMENTATION_FLAG_ABS_OR_DELTA_UPDATE,
			VP9_SEG_ENABLED(1) | VP9_SEG_ABS(1),
		},
		{
			"temporal flag ignored when update_map is clear",
			V4L2_VP9_SEGMENTATION_FLAG_ENABLED |
			V4L2_VP9_SEGMENTATION_FLAG_TEMPORAL_UPDATE |
			V4L2_VP9_SEGMENTATION_FLAG_UPDATE_DATA,
			VP9_SEG_ENABLED(1),
		},
		{
			"all seg bits cleared when segmentation is disabled",
			V4L2_VP9_SEGMENTATION_FLAG_UPDATE_MAP |
			V4L2_VP9_SEGMENTATION_FLAG_TEMPORAL_UPDATE |
			V4L2_VP9_SEGMENTATION_FLAG_UPDATE_DATA |
			V4L2_VP9_SEGMENTATION_FLAG_ABS_OR_DELTA_UPDATE,
			0,
		},
	};
	struct avd_decoded_buffer *dst;
	struct avd_vp9_ctx *vp9_ctx;
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_frame building = {};
	struct v4l2_ctrl_vp9_frame frame = {
		.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME,
	};
	struct avd_vp9_run run = {};

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	vp9_ctx = kunit_kzalloc(test, sizeof(*vp9_ctx), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, vp9_ctx);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	ctx->dev = avd;
	ctx->priv = vp9_ctx;
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);
	building.ctx = ctx;
	avd->building = &building;

	run.base.bufs.dst = &dst->base.vb;
	run.decode_params = &frame;

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		u32 flags;

		frame.seg.flags = cases[i].seg_flags;
		flags = make_flags1(ctx, &run) & seg_mask;
		KUNIT_EXPECT_EQ_MSG(test, flags, cases[i].expected, "%s",
				    cases[i].name);
		avd_frame_put_refs(&building);
	}
}

static void avd_vp9_check_refs_self_dst_test(struct kunit *test)
{
	struct avd_decoded_buffer *dst, *ref;
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_frame building = {};
	struct v4l2_ctrl_vp9_frame frame = {
		.flags = V4L2_VP9_FRAME_FLAG_SHOW_FRAME,
		.frame_width_minus_1 = 479,
		.frame_height_minus_1 = 269,
		.last_frame_ts = 100,
		.golden_frame_ts = 200,
		.alt_frame_ts = 200,
	};
	struct avd_vp9_run run = {};

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	ref = kunit_kzalloc(test, sizeof(*ref), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, ref);

	ctx->dev = avd;
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);
	building.ctx = ctx;
	avd->building = &building;

	ref->vp9.width = 640;
	ref->vp9.height = 360;
	avd_ref_publish(ctx, ref, 100);
	/* Simulate avd_run_preamble() publishing dst with src->timestamp == 200. */
	avd_ref_publish(ctx, dst, 200);

	run.base.bufs.dst = &dst->base.vb;
	run.decode_params = &frame;

	/* Fresh dst (0x0 before update_dec_buf_info) must not cause false -EINVAL. */
	dst->vp9.width = 0;
	dst->vp9.height = 0;
	KUNIT_EXPECT_EQ(test, avd_vp9_check_refs(ctx, &run), 0);
	avd_frame_put_refs(&building);

	/* Reused dst with stale 4x-larger size must not cause false -EINVAL either. */
	dst->vp9.width = 1920;
	dst->vp9.height = 1080;
	KUNIT_EXPECT_EQ(test, avd_vp9_check_refs(ctx, &run), 0);
	avd_frame_put_refs(&building);

	/* An actual other published ref with 4x downscale still fails with -EINVAL. */
	ref->vp9.width = 1920;
	ref->vp9.height = 1080;
	KUNIT_EXPECT_EQ(test, avd_vp9_check_refs(ctx, &run), -EINVAL);
	avd_frame_put_refs(&building);

	avd_ref_withdraw(ctx, dst);
	avd_ref_withdraw(ctx, ref);
}

static void avd_vp9_single_fetch_tiles_test(struct kunit *test)
{
	static const u32 sizes_2x2[4] = { 3, 5, 2, 4 };
	static const u32 offsets_2x2[4] = { 6, 13, 22, 24 };
	struct avd_vp9_kunit_mem src_mem;
	struct vb2_v4l2_buffer *src;
	struct vb2_queue *out_q;
	struct avd_vp9_ctx *vp9_ctx;
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_vp9_run *run;
	struct v4l2_ctrl_vp9_frame frame = {
		.frame_width_minus_1 = 1919,
		.frame_height_minus_1 = 1079,
		.uncompressed_header_size = 1,
		.compressed_header_size = 1,
		.tile_rows_log2 = 1,
		.tile_cols_log2 = 1,
	};
	u8 *payload;
	u32 pos;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	vp9_ctx = kunit_kzalloc(test, sizeof(*vp9_ctx), GFP_KERNEL);
	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	out_q = kunit_kzalloc(test, sizeof(*out_q), GFP_KERNEL);
	run = kunit_kzalloc(test, sizeof(*run), GFP_KERNEL);
	payload = kunit_kzalloc(test, 512, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, vp9_ctx);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, out_q);
	KUNIT_ASSERT_NOT_NULL(test, run);
	KUNIT_ASSERT_NOT_NULL(test, payload);

	ctx->dev = avd;
	ctx->priv = vp9_ctx;
	vp9_ctx->nbanks = 1;
	vp9_ctx->b = &vp9_ctx->bank[0];

	out_q->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	out_q->mem_ops = &avd_vp9_kunit_mem_ops;
	src_mem = (struct avd_vp9_kunit_mem){
		.dma = 0x220000000ULL,
		.vaddr = payload,
	};
	src->vb2_buf.vb2_queue = out_q;
	src->vb2_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->vb2_buf.num_planes = 1;
	src->vb2_buf.planes[0].mem_priv = &src_mem;
	src->vb2_buf.planes[0].length = 512;

	/* Build a 2x2 (4-tile) payload after a 2-byte header. */
	pos = 2;
	for (unsigned int i = 0; i < 4; i++) {
		if (i < 3) {
			put_unaligned_be32(sizes_2x2[i], payload + pos);
			pos += 4;
		}
		memset(payload + pos, 0x10 + i, sizes_2x2[i]);
		pos += sizes_2x2[i];
	}
	src->vb2_buf.planes[0].bytesused = pos;

	run->base.bufs.src = src;
	run->base.coded_in = src_mem.dma;
	run->decode_params = &frame;

	KUNIT_ASSERT_EQ(test, avd_vp9_check_tiles(ctx, run), 0);
	KUNIT_ASSERT_EQ(test, run->num_tiles, 4U);
	for (unsigned int i = 0; i < 4; i++) {
		KUNIT_EXPECT_EQ(test, run->tiles[i].offset, offsets_2x2[i]);
		KUNIT_EXPECT_EQ(test, run->tiles[i].size, sizes_2x2[i]);
	}

	/*
	 * Corrupt the mmap'd source buffer after validation to simulate a
	 * concurrent userspace write (TOCTOU); set_tiles() must emit the
	 * originally validated tile snapshot rather than re-reading src.
	 */
	memset(payload, 0xff, pos);
	KUNIT_ASSERT_EQ(test, avd_init_job(ctx, AVD_CODEC_VP9, 5), 0);
	vp9_ctx->b->submit_num = 0;
	set_tiles(ctx, run);

	KUNIT_EXPECT_FALSE(test, ctx->job.overflow);
	KUNIT_EXPECT_EQ(test, ctx->job.num, 4U);
	KUNIT_EXPECT_EQ(test, vp9_ctx->b->submit_num, 4U);
	for (unsigned int i = 0; i < 4; i++) {
		const struct avd_segment *seg = &ctx->job.segments[i + 1];
		dma_addr_t expected = src_mem.dma + offsets_2x2[i];

		KUNIT_ASSERT_EQ(test, seg->num, 5U);
		KUNIT_EXPECT_EQ(test, seg->instructions[0],
				(u32)(AVD_OP_CODED_DATA |
				      AVD_OP_CODED_DATA_ADDR((u32)(expected >> 32))));
		KUNIT_EXPECT_EQ(test, seg->instructions[1],
				(u32)(expected & 0xffffffff));
		KUNIT_EXPECT_EQ(test, seg->instructions[2], sizes_2x2[i]);
	}
	kvfree(ctx->job.segments);
	ctx->job.segments = NULL;

	/* Exercise the maximum 4x16 (64-tile) snapshot boundary. */
	frame.frame_width_minus_1 = 4095;
	frame.frame_height_minus_1 = 2159;
	frame.tile_rows_log2 = VP9_MAX_TILE_ROWS_LOG2;
	frame.tile_cols_log2 = VP9_MAX_TILE_COLS_LOG2;
	pos = 2;
	for (unsigned int i = 0; i < AVD_VP9_MAX_TILES; i++) {
		u32 tsz = (i % 3) + 1;

		if (i < AVD_VP9_MAX_TILES - 1) {
			put_unaligned_be32(tsz, payload + pos);
			pos += 4;
		}
		memset(payload + pos, 0x20 + i, tsz);
		pos += tsz;
	}
	src->vb2_buf.planes[0].bytesused = pos;

	KUNIT_ASSERT_EQ(test, avd_vp9_check_tiles(ctx, run), 0);
	KUNIT_ASSERT_EQ(test, run->num_tiles, (u32)AVD_VP9_MAX_TILES);

	memset(payload, 0x00, pos);
	KUNIT_ASSERT_EQ(test, avd_init_job(ctx, AVD_CODEC_VP9,
					   AVD_VP9_MAX_TILES + 1), 0);
	vp9_ctx->b->submit_num = 0;
	set_tiles(ctx, run);
	KUNIT_EXPECT_FALSE(test, ctx->job.overflow);
	KUNIT_EXPECT_EQ(test, ctx->job.num, (u32)AVD_VP9_MAX_TILES);
	KUNIT_EXPECT_EQ(test, vp9_ctx->b->submit_num, (u32)AVD_VP9_MAX_TILES);
	for (unsigned int i = 0; i < AVD_VP9_MAX_TILES; i++) {
		const struct avd_segment *seg = &ctx->job.segments[i + 1];
		dma_addr_t expected = src_mem.dma + run->tiles[i].offset;

		KUNIT_ASSERT_EQ(test, seg->num, 5U);
		KUNIT_EXPECT_EQ(test, seg->instructions[1],
				(u32)(expected & 0xffffffff));
		KUNIT_EXPECT_EQ(test, seg->instructions[2],
				run->tiles[i].size);
	}
	kvfree(ctx->job.segments);
	ctx->job.segments = NULL;

	/* Invalid tile log2 bounds and NULL src must be rejected. */
	frame.tile_rows_log2 = VP9_MAX_TILE_ROWS_LOG2 + 1;
	KUNIT_EXPECT_EQ(test, avd_vp9_check_tiles(ctx, run), -EINVAL);
	frame.tile_rows_log2 = 0;
	frame.tile_cols_log2 = VP9_MAX_TILE_COLS_LOG2 + 1;
	KUNIT_EXPECT_EQ(test, avd_vp9_check_tiles(ctx, run), -EINVAL);
	frame.tile_cols_log2 = 0;
	run->base.bufs.src = NULL;
	KUNIT_EXPECT_EQ(test, avd_vp9_check_tiles(ctx, run), -EINVAL);
}

static void avd_vp9_frame_prepare_tiles_test(struct kunit *test)
{
	static const struct v4l2_ctrl_config frame_cfg = {
		.id = V4L2_CID_STATELESS_VP9_FRAME,
	};
	static const struct v4l2_ctrl_config hdr_cfg = {
		.id = V4L2_CID_STATELESS_VP9_COMPRESSED_HDR,
	};
	static const struct avd_variant variant = {
		.revision = 4,
		.quirks = AVD_QUIRK_LSR,
		.capabilities = BIT(AVD_CODEC_VP9),
	};
	static const u32 sizes_2x2[4] = { 3, 5, 2, 4 };
	static const u32 offsets_2x2[4] = { 6, 13, 22, 24 };
	struct avd_vp9_kunit_mem src_mem, dst_mem;
	struct avd_decoded_buffer *dst;
	struct vb2_v4l2_buffer *src;
	struct vb2_queue *out_q, *cap_q;
	struct avd_vp9_ctx *vp9_ctx;
	struct avd_vp9_probs *probs;
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct v4l2_ctrl *fctrl, *hctrl;
	struct v4l2_ctrl_vp9_frame *frame;
	struct avd_buf fp_buf = {};
	struct avd_frame f = {};
	u8 *payload, *seg0, *seg1;
	u32 pos;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	vp9_ctx = kunit_kzalloc(test, sizeof(*vp9_ctx), GFP_KERNEL);
	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	out_q = kunit_kzalloc(test, sizeof(*out_q), GFP_KERNEL);
	cap_q = kunit_kzalloc(test, sizeof(*cap_q), GFP_KERNEL);
	probs = kunit_kzalloc(test, sizeof(*probs), GFP_KERNEL);
	payload = kunit_kzalloc(test, 64, GFP_KERNEL);
	seg0 = kunit_kzalloc(test, 64, GFP_KERNEL);
	seg1 = kunit_kzalloc(test, 64, GFP_KERNEL);
	fp_buf.cpu = kvzalloc(AVD_T6040_VP9_END, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, vp9_ctx);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, out_q);
	KUNIT_ASSERT_NOT_NULL(test, cap_q);
	KUNIT_ASSERT_NOT_NULL(test, probs);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	KUNIT_ASSERT_NOT_NULL(test, seg0);
	KUNIT_ASSERT_NOT_NULL(test, seg1);
	KUNIT_ASSERT_NOT_NULL(test, fp_buf.cpu);

	fp_buf.size = AVD_T6040_VP9_END;
	memset(seg0, 0x5a, 64);
	memset(seg1, 0x5a, 64);

	avd->variant = &variant;
	avd->capabilities = BIT(AVD_CODEC_VP9);
	avd->backend = &avd_open_backend;

	ctx->dev = avd;
	ctx->priv = vp9_ctx;
	/* Leave ctx->fh.m2m_ctx NULL to prove prepare uses f->src, not m2m_ctx. */
	ctx->coded_fmt_desc = avd_find_coded_fmt_desc(ctx,
						      V4L2_PIX_FMT_VP9_FRAME);
	KUNIT_ASSERT_NOT_NULL(test, ctx->coded_fmt_desc);
	ctx->coded_fmt.fmt.pix_mp.width = 1920;
	ctx->coded_fmt.fmt.pix_mp.height = 1088;
	ctx->decoded_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	ctx->decoded_fmt.fmt.pix_mp.width = 1920;
	ctx->decoded_fmt.fmt.pix_mp.height = 1088;
	ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline = 1920;
	ctx->image_fmt = AVD_IMG_FMT_420_8BIT;
	fill_comp(&ctx->comp, AVD_IMG_FMT_420_8BIT, 1920, 1088);
	ctx->fifo_size = avd_fifo_size(1920, 1088);
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);

	out_q->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	out_q->mem_ops = &avd_vp9_kunit_mem_ops;
	cap_q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	cap_q->mem_ops = &avd_vp9_kunit_mem_ops;

	pos = 2;
	for (unsigned int i = 0; i < 4; i++) {
		if (i < 3) {
			put_unaligned_be32(sizes_2x2[i], payload + pos);
			pos += 4;
		}
		memset(payload + pos, 0x30 + i, sizes_2x2[i]);
		pos += sizes_2x2[i];
	}

	src_mem = (struct avd_vp9_kunit_mem){
		.dma = 0x220000000ULL,
		.vaddr = payload,
	};
	dst_mem = (struct avd_vp9_kunit_mem){
		.dma = 0x230000000ULL,
		.vaddr = NULL,
	};

	src->vb2_buf.vb2_queue = out_q;
	src->vb2_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->vb2_buf.num_planes = 1;
	src->vb2_buf.planes[0].mem_priv = &src_mem;
	src->vb2_buf.planes[0].length = 64;
	src->vb2_buf.planes[0].bytesused = pos;

	dst->base.vb.vb2_buf.vb2_queue = cap_q;
	dst->base.vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst->base.vb.vb2_buf.num_planes = 1;
	dst->base.vb.vb2_buf.planes[0].mem_priv = &dst_mem;
	dst->base.vb.vb2_buf.planes[0].length = 1920 * 1088 * 2;

	v4l2_ctrl_handler_init(&ctx->ctrl_hdl, 2);
	fctrl = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &frame_cfg, NULL);
	hctrl = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &hdr_cfg, NULL);
	KUNIT_ASSERT_EQ(test, ctx->ctrl_hdl.error, 0);
	KUNIT_ASSERT_NOT_NULL(test, fctrl);
	KUNIT_ASSERT_NOT_NULL(test, hctrl);

	frame = fctrl->p_cur.p;
	frame->profile = 0;
	frame->bit_depth = 8;
	frame->frame_width_minus_1 = 1279;
	frame->frame_height_minus_1 = 719;
	frame->flags = V4L2_VP9_FRAME_FLAG_KEY_FRAME;
	frame->uncompressed_header_size = 1;
	frame->compressed_header_size = 1;
	frame->tile_rows_log2 = 1;
	frame->tile_cols_log2 = 1;

	vp9_ctx->nbanks = 1;
	vp9_ctx->b = &vp9_ctx->bank[0];
	vp9_ctx->b->bufs.probs.cpu = probs;
	vp9_ctx->seg_buf[0].cpu = seg0;
	vp9_ctx->seg_buf[0].size = 64;
	vp9_ctx->seg_buf[1].cpu = seg1;
	vp9_ctx->seg_buf[1].size = 64;
	vp9_ctx->last.valid = true;
	vp9_ctx->last.width = 1920;
	vp9_ctx->last.height = 1080;
	vp9_ctx->seg_cur = 0;
	vp9_ctx->seg_reset = false;
	vp9_ctx->frame_context[0].tx8[0][0] = 0x77;

	f.ctx = ctx;
	f.src = src;
	f.dst = &dst->base.vb;
	f.fp = &fp_buf;
	avd->building = &f;

	KUNIT_ASSERT_EQ(test, avd_vp9_frame_prepare(ctx, &f), 0);
	KUNIT_EXPECT_EQ(test, avd_t6040_get_le16(fp_buf.cpu, AVD_T6040_VP9_NUM_WORKS),
			4);
	for (unsigned int i = 0; i < 4; i++) {
		const u8 *w = (const u8 *)fp_buf.cpu + AVD_T6040_VP9_WORKS_OFF +
			      i * AVD_T6040_VP9_WORK_STRIDE;
		dma_addr_t expected = src_mem.dma + offsets_2x2[i];

		KUNIT_EXPECT_EQ(test, avd_t6040_get_le16(w, 0x12),
				avd_t6040_hi10(expected));
		KUNIT_EXPECT_EQ(test, avd_t6040_get_le32(w, 0x14),
				(u32)expected);
		KUNIT_EXPECT_EQ(test, avd_t6040_get_le32(w, 0x18),
				sizes_2x2[i]);
	}
	avd_frame_put_refs(&f);
	avd_ref_withdraw(ctx, dst);

	/* Corrupting tile headers must fail before mutating VP9 state. */
	memset(payload, 0xff, pos);
	vp9_ctx->seg_cur = 0;
	vp9_ctx->seg_reset = false;
	memset(seg1, 0x5a, 64);
	vp9_ctx->frame_context[0].tx8[0][0] = 0x77;

	KUNIT_EXPECT_EQ(test, avd_vp9_frame_prepare(ctx, &f), -EINVAL);
	KUNIT_EXPECT_EQ(test, vp9_ctx->frame_context[0].tx8[0][0], (u8)0x77);
	KUNIT_EXPECT_EQ(test, vp9_ctx->seg_cur, 0U);
	KUNIT_EXPECT_FALSE(test, vp9_ctx->seg_reset);
	KUNIT_EXPECT_EQ(test, seg1[0], (u8)0x5a);
	avd_frame_put_refs(&f);
	avd_ref_withdraw(ctx, dst);

	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
	kvfree(fp_buf.cpu);
}

static void avd_vp9_stale_probs_test(struct kunit *test)
{
	static const u32 intra = V4L2_VP9_FRAME_FLAG_INTRA_ONLY;
	static const struct {
		const char *name;
		u32 flags;
		u8 reset, idx, stale;
		bool refused;
		u8 left;
	} cases[] = {
		{ "key", V4L2_VP9_FRAME_FLAG_KEY_FRAME, 0, 2, 0xf, false, 0 },
		{ "error resilient", V4L2_VP9_FRAME_FLAG_ERROR_RESILIENT, 0, 3, 0xf, false, 0 },
		{ "inter", 0, 0, 0, 0xf, true, 0xf },
		{ "inter, good table", 0, 0, 2, 0xb, false, 0xb },
		{ "inter, one stale table", 0, 0, 2, 0x4, true, 0x4 },
		/* Only intra-only frames act on the reset field here. */
		{ "inter, reset ignored", 0, V4L2_VP9_RESET_FRAME_CTX_ALL, 0, 0xf, true, 0xf },
		{ "intra, no reset", intra, V4L2_VP9_RESET_FRAME_CTX_NONE, 0, 0xf, true, 0xf },
		{ "intra, resets all", intra, V4L2_VP9_RESET_FRAME_CTX_ALL, 3, 0xf, false, 0 },
		{ "intra, resets the first", intra,
		  V4L2_VP9_RESET_FRAME_CTX_SPEC, 0, 0xf, false, 0xe },
		/* It loads the first table, whichever it resets. */
		{ "intra, resets another", intra,
		  V4L2_VP9_RESET_FRAME_CTX_SPEC, 1, 0xf, true, 0xd },
		{ "intra, nothing stale", intra, V4L2_VP9_RESET_FRAME_CTX_NONE, 1, 0, false, 0 },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct v4l2_ctrl_vp9_frame frame = {
			.flags = cases[i].flags,
			.reset_frame_context = cases[i].reset,
			.frame_context_idx = cases[i].idx,
		};

		KUNIT_EXPECT_EQ_MSG(test, cases[i].refused,
				    avd_vp9_loads_stale_probs(&frame, cases[i].stale),
				    "%s", cases[i].name);
		KUNIT_EXPECT_EQ_MSG(test, cases[i].left,
				    avd_vp9_stale_after_reset(&frame, cases[i].stale),
				    "%s", cases[i].name);
	}
}

static void avd_vp9_validate_dec_params_transport_test(struct kunit *test)
{
	static const struct {
		const char *name;
		const struct avd_backend_ops *backend;
		bool allows_smaller;
	} backends[] = {
		{ "open-compat", &avd_open_backend, true },
		{ "open-queue", &avd_qfw_backend, true },
		{ "apple", &avd_apple_backend, false },
		{ "kopsia", &avd_kopsia_backend, false },
		{ "none", NULL, false },
	};
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct v4l2_ctrl_vp9_frame frame = {};

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	ctx->dev = avd;
	ctx->decoded_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;

	for (unsigned int i = 0; i < ARRAY_SIZE(backends); i++) {
		int small_ret = backends[i].allows_smaller ? 0 : -EINVAL;

		avd->backend = backends[i].backend;

		/* Sub-64x64 into a 64x64 CAPTURE buffer. */
		ctx->coded_fmt.fmt.pix_mp.width = 64;
		ctx->coded_fmt.fmt.pix_mp.height = 64;
		ctx->decoded_fmt.fmt.pix_mp.width = 64;
		ctx->decoded_fmt.fmt.pix_mp.height = 64;

		frame.frame_width_minus_1 = 7;
		frame.frame_height_minus_1 = 7;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    small_ret, "%s 8x8 in 64x64",
				    backends[i].name);

		frame.frame_width_minus_1 = 31;
		frame.frame_height_minus_1 = 15;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    small_ret, "%s 32x16 in 64x64",
				    backends[i].name);

		frame.frame_width_minus_1 = 63;
		frame.frame_height_minus_1 = 31;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    small_ret, "%s 64x32 in 64x64",
				    backends[i].name);

		frame.frame_width_minus_1 = 31;
		frame.frame_height_minus_1 = 63;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    small_ret, "%s 32x64 in 64x64",
				    backends[i].name);

		/* Exact 64x64 works on every backend. */
		frame.frame_width_minus_1 = 63;
		frame.frame_height_minus_1 = 63;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    0, "%s 64x64 in 64x64",
				    backends[i].name);

		/* In-place smaller-than-CAPTURE resize (960x540 in 1920x1088). */
		ctx->coded_fmt.fmt.pix_mp.width = 1920;
		ctx->coded_fmt.fmt.pix_mp.height = 1088;
		ctx->decoded_fmt.fmt.pix_mp.width = 1920;
		ctx->decoded_fmt.fmt.pix_mp.height = 1088;

		frame.frame_width_minus_1 = 959;
		frame.frame_height_minus_1 = 539;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    small_ret, "%s 960x540 in 1920x1088",
				    backends[i].name);

		/* Exact 1920x1080 (aligns to 1920x1088) works on every backend. */
		frame.frame_width_minus_1 = 1919;
		frame.frame_height_minus_1 = 1079;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    0, "%s 1920x1080 in 1920x1088",
				    backends[i].name);

		/* Larger than CAPTURE is refused on every backend. */
		frame.frame_width_minus_1 = 1983;
		frame.frame_height_minus_1 = 1079;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    -EINVAL, "%s 1984x1080 in 1920x1088",
				    backends[i].name);

		/* Larger than OUTPUT coded_fmt is refused even if CAPTURE fits. */
		ctx->coded_fmt.fmt.pix_mp.width = 640;
		ctx->coded_fmt.fmt.pix_mp.height = 368;
		frame.frame_width_minus_1 = 959;
		frame.frame_height_minus_1 = 539;
		KUNIT_EXPECT_EQ_MSG(test, validate_dec_params(ctx, &frame),
				    -EINVAL, "%s 960x540 > coded 640x368",
				    backends[i].name);
	}
}

static struct kunit_case avd_vp9_state_test_cases[] = {
	KUNIT_CASE(avd_vp9_uses_prev_mv_test),
	KUNIT_CASE(avd_vp9_past_independence_seg_reset_test),
	KUNIT_CASE(avd_vp9_make_flags1_refs_test),
	KUNIT_CASE(avd_vp9_make_flags1_seg_test),
	KUNIT_CASE(avd_vp9_check_refs_self_dst_test),
	KUNIT_CASE(avd_vp9_single_fetch_tiles_test),
	KUNIT_CASE(avd_vp9_frame_prepare_tiles_test),
	KUNIT_CASE(avd_vp9_stale_probs_test),
	KUNIT_CASE(avd_vp9_validate_dec_params_transport_test),
	{}
};

static struct kunit_suite avd_vp9_state_test_suite = {
	.name = "apple-avd-vp9-state",
	.test_cases = avd_vp9_state_test_cases,
};

kunit_test_suite(avd_vp9_state_test_suite);
#endif
