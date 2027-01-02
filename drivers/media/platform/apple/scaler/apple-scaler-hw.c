// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple silicon scaler/CSC (MSR): format table, colour matrices and
 * scale ratios in register encoding.
 *
 * The colour matrices are derived here from the luma coefficients the
 * standards define (Kr, Kb), not looked up, so every encoding/range pair
 * comes from one formula. The format codes and component orders are the
 * values the engine is driven with for those layouts.
 */
#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/limits.h>
#include <linux/log2.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/string.h>
#include <linux/wordpart.h>

#include <kunit/visibility.h>

#include "apple-scaler-hw.h"

/*
 * RDMA/WDMA component crossbar: byte k selects component 0..3 of the engine's
 * native [B, G, R, A] (or [Cr, Cb, Y, -]) internal pipe.
 *
 * Self-inverse permutations use the same word on both RDMA and WDMA:
 *  - 0x03020100: [B, G, R, A] (V4L2 ABGR32/XBGR32)
 *  - 0x00010203: [A, R, G, B] (V4L2 ARGB32/XRGB32)
 *  - 0x03000102: [R, G, B, A] (V4L2 RGBA32/RGBX32) and [Y, Cb, Cr] (NV12/P010/AL8V)
 *
 * Non-involutive permutations use inverse words on RDMA and WDMA:
 *  - BGRA32/BGRX32 ([A, B, G, R]): RDMA 0x00030201, WDMA 0x02010003
 *  - NV21/NV21M ([Y, Cr, Cb]):     RDMA 0x03000201, WDMA 0x03010002
 */
#define ASC_SWIZZLE_IDENTITY	0x03020100
#define ASC_SWIZZLE_CBCR	0x03000102
#define ASC_SWIZZLE_ARGB	0x00010203
#define ASC_SWIZZLE_RGBA	0x03000102
#define ASC_SWIZZLE_BGRA_RD	0x00030201
#define ASC_SWIZZLE_BGRA_WR	0x02010003
#define ASC_SWIZZLE_CRCB_RD	0x03000201
#define ASC_SWIZZLE_CRCB_WR	0x03010002
/* Compression word value for the lossless formats */
#define ASC_LOSSLESS		0x40

static const struct asc_format asc_formats[] = {
	{
		/* Bytes B, G, R, A in memory (V4L2 ABGR32, DRM ARGB8888). */
		.fourcc = V4L2_PIX_FMT_ABGR32, .layout = 0x1, .code = 0x1e,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_IDENTITY,
		.wswizzle = ASC_SWIZZLE_IDENTITY, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1, .alpha = true,
	}, {
		/* Bytes B, G, R, X in memory (V4L2 XBGR32, DRM XRGB8888). */
		.fourcc = V4L2_PIX_FMT_XBGR32, .layout = 0x1, .code = 0x1e,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_IDENTITY,
		.wswizzle = ASC_SWIZZLE_IDENTITY, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1,
	}, {
		/* Bytes R, G, B, A in memory (V4L2 RGBA32, DRM ABGR8888). */
		.fourcc = V4L2_PIX_FMT_RGBA32, .layout = 0x1, .code = 0x1e,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_RGBA,
		.wswizzle = ASC_SWIZZLE_RGBA, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1, .alpha = true,
	}, {
		/* Bytes R, G, B, X in memory (V4L2 RGBX32, DRM XBGR8888). */
		.fourcc = V4L2_PIX_FMT_RGBX32, .layout = 0x1, .code = 0x1e,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_RGBA,
		.wswizzle = ASC_SWIZZLE_RGBA, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1,
	}, {
		/* Bytes A, R, G, B in memory (V4L2 ARGB32), via DMA swizzle. */
		.fourcc = V4L2_PIX_FMT_ARGB32, .layout = 0x1, .code = 0x1e,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_ARGB,
		.wswizzle = ASC_SWIZZLE_ARGB, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1, .alpha = true,
	}, {
		/* Bytes X, R, G, B in memory (V4L2 XRGB32), via DMA swizzle. */
		.fourcc = V4L2_PIX_FMT_XRGB32, .layout = 0x1, .code = 0x1e,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_ARGB,
		.wswizzle = ASC_SWIZZLE_ARGB, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1,
	}, {
		/* Bytes A, B, G, R in memory (V4L2 BGRA32), via DMA swizzle. */
		.fourcc = V4L2_PIX_FMT_BGRA32, .layout = 0x1, .code = 0x1e,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_BGRA_RD,
		.wswizzle = ASC_SWIZZLE_BGRA_WR, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1, .alpha = true,
	}, {
		/* Bytes X, B, G, R in memory (V4L2 BGRX32), via DMA swizzle. */
		.fourcc = V4L2_PIX_FMT_BGRX32, .layout = 0x1, .code = 0x1e,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_BGRA_RD,
		.wswizzle = ASC_SWIZZLE_BGRA_WR, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1,
	}, {
		/* Packed 2-10-10-10 A, R, G, B (V4L2 ARGB2101010, DRM ARGB2101010). */
		.fourcc = V4L2_PIX_FMT_ARGB2101010, .layout = 0x1, .code = 0x19,
		.sampling = 0x0, .swizzle = ASC_SWIZZLE_IDENTITY,
		.wswizzle = ASC_SWIZZLE_IDENTITY, .planes = 1,
		.bpp = { 4 }, .hsub = 1, .vsub = 1, .alpha = true, .wide = true,
	}, {
		.fourcc = V4L2_PIX_FMT_NV12M, .layout = 0xc, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 2, .yuv = true,
	}, {
		.fourcc = V4L2_PIX_FMT_NV12, .layout = 0xc, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 2, .yuv = true,
	}, {
		.fourcc = V4L2_PIX_FMT_NV21M, .layout = 0xc, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CRCB_RD,
		.wswizzle = ASC_SWIZZLE_CRCB_WR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 2, .yuv = true,
	}, {
		.fourcc = V4L2_PIX_FMT_NV21, .layout = 0xc, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CRCB_RD,
		.wswizzle = ASC_SWIZZLE_CRCB_WR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 2, .yuv = true,
	}, {
		/* 10 bits in the top of each 16-bit sample (4:2:0). */
		.fourcc = V4L2_PIX_FMT_P010, .layout = 0xc, .code = 0x2,
		.sampling = 0x12, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 2, 4 }, .hsub = 2, .vsub = 2, .yuv = true, .wide = true,
	}, {
		.fourcc = V4L2_PIX_FMT_P010M, .layout = 0xc, .code = 0x2,
		.sampling = 0x12, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 2, 4 }, .hsub = 2, .vsub = 2, .yuv = true, .wide = true,
	}, {
		/* 8-bit 4:2:2 semi-planar Y'CbCr. */
		.fourcc = V4L2_PIX_FMT_NV16M, .layout = 0x4, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 1, .yuv = true,
	}, {
		.fourcc = V4L2_PIX_FMT_NV16, .layout = 0x4, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 1, .yuv = true,
	}, {
		.fourcc = V4L2_PIX_FMT_NV61M, .layout = 0x4, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CRCB_RD,
		.wswizzle = ASC_SWIZZLE_CRCB_WR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 1, .yuv = true,
	}, {
		.fourcc = V4L2_PIX_FMT_NV61, .layout = 0x4, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CRCB_RD,
		.wswizzle = ASC_SWIZZLE_CRCB_WR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 1, .yuv = true,
	}, {
		/* 10 bits in the top of each 16-bit sample (4:2:2). */
		.fourcc = V4L2_PIX_FMT_P210, .layout = 0x4, .code = 0x2,
		.sampling = 0x12, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 2, 4 }, .hsub = 2, .vsub = 1, .yuv = true, .wide = true,
	}, {
		/* 8-bit 4:4:4 semi-planar Y'CbCr. */
		.fourcc = V4L2_PIX_FMT_NV24, .layout = 0x0, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 1, .vsub = 1, .yuv = true,
	}, {
		.fourcc = V4L2_PIX_FMT_NV42, .layout = 0x0, .code = 0x1,
		.sampling = 0x6, .swizzle = ASC_SWIZZLE_CRCB_RD,
		.wswizzle = ASC_SWIZZLE_CRCB_WR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 1, .vsub = 1, .yuv = true,
	}, {
		/* MSR23 only: one 8-bit component, no colorimetry (GREY to GREY only). */
		.fourcc = V4L2_PIX_FMT_GREY, .layout = 0x1, .code = 0x1, .planes = 1,
		.bpp = { 1 }, .hsub = 1, .vsub = 1, .msr23_only = true,
	}, {
		/* The AVE temporal filter's picture form; one buffer, four regions. */
		.fourcc = V4L2_PIX_FMT_APPLE_L8V0, .layout = 0xc, .code = 0x78,
		.sampling = 0x46, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 2, .yuv = true, .lossless = true,
	}, {
		/* Apple Interchange 8-bit 4:2:0 compressed tiles. */
		.fourcc = V4L2_PIX_FMT_APPLE_AX12, .layout = 0xc, .code = 0x78,
		.sampling = 0x46, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 1, 2 }, .hsub = 2, .vsub = 2, .yuv = true, .interchange = true,
	}, {
		/* Apple Interchange 10-bit 4:2:0 dense compressed tiles. */
		.fourcc = V4L2_PIX_FMT_APPLE_AX03, .layout = 0xc, .code = 0x7c,
		.sampling = 0x61, .swizzle = ASC_SWIZZLE_CBCR,
		.wswizzle = ASC_SWIZZLE_CBCR, .planes = 2,
		.bpp = { 2, 4 }, .hsub = 2, .vsub = 2,
		.yuv = true, .wide = true, .interchange = true,
	},
};

void asc_lossless_geom(u32 width, u32 height, struct asc_lossless_geom *g)
{
	u32 tx = DIV_ROUND_UP(width, 32), ty = DIV_ROUND_UP(height, 32);
	u32 grid = roundup_pow_of_two(max3(tx, ty, 64u));

	if (!g)
		return;
	g->tiles_x = tx;
	g->y_pitch = tx * 1024;
	g->y_meta = ty * g->y_pitch;
	g->c = g->y_meta + grid * grid * 32;
	g->c_pitch = tx * 512;
	g->c_meta = g->c + ty * g->c_pitch;
	g->bytes = g->c_meta + grid * grid * 8;
}
EXPORT_SYMBOL_IF_KUNIT(asc_lossless_geom);

void asc_interchange_geom(u32 width, u32 height, bool tenbit,
			  struct asc_interchange_geom *g)
{
	u32 y_tx = DIV_ROUND_UP(width, 32);
	u32 y_ty = DIV_ROUND_UP(height, 32);
	u32 c_tx = DIV_ROUND_UP(DIV_ROUND_UP(width, 2), 16);
	u32 c_ty = DIV_ROUND_UP(DIV_ROUND_UP(height, 2), 16);
	u32 y_tb = tenbit ? 1280 : 1024;
	u32 c_tb = tenbit ? 640 : 512;
	u32 y_data, y_meta_sz, c_data, c_meta_sz;

	if (!g)
		return;
	g->y_pitch = y_tx * y_tb;
	y_data = ALIGN(y_tx * y_ty * y_tb, 128);
	y_meta_sz = ALIGN(roundup_pow_of_two(y_tx) * roundup_pow_of_two(y_ty) * 32, 128);
	g->y_meta = y_data;
	g->c = g->y_meta + y_meta_sz;
	g->c_pitch = c_tx * c_tb;
	c_data = ALIGN(c_tx * c_ty * c_tb, 128);
	c_meta_sz = ALIGN(roundup_pow_of_two(c_tx) * roundup_pow_of_two(c_ty) * 8, 128);
	g->c_meta = g->c + c_data;
	g->bytes = g->c_meta + c_meta_sz;
}
EXPORT_SYMBOL_IF_KUNIT(asc_interchange_geom);

const struct asc_format *asc_format_by_index(unsigned int index)
{
	return index < ARRAY_SIZE(asc_formats) ? &asc_formats[index] : NULL;
}
EXPORT_SYMBOL_IF_KUNIT(asc_format_by_index);

const struct asc_format *asc_find_format(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(asc_formats); i++)
		if (asc_formats[i].fourcc == fourcc)
			return &asc_formats[i];
	return NULL;
}
EXPORT_SYMBOL_IF_KUNIT(asc_find_format);

/* Luma coefficients Kr and Kb in units of 1/10000. */
struct asc_luma {
	s64 kr, kb;
};

static int asc_luma_coefs(enum v4l2_ycbcr_encoding enc, struct asc_luma *l)
{
	switch (enc) {
	case V4L2_YCBCR_ENC_601:
	case V4L2_YCBCR_ENC_XV601:
		*l = (struct asc_luma){ 2990, 1140 };
		return 0;
	case V4L2_YCBCR_ENC_709:
	case V4L2_YCBCR_ENC_XV709:
		*l = (struct asc_luma){ 2126, 722 };
		return 0;
	case V4L2_YCBCR_ENC_BT2020:
		*l = (struct asc_luma){ 2627, 593 };
		return 0;
	default:
		return -EINVAL;
	}
}

/* round(num / den) for signed num and positive den */
static s64 asc_div_round(s64 num, s64 den)
{
	return num >= 0 ? div64_s64(num + den / 2, den) : -div64_s64(-num + den / 2, den);
}

/* A coefficient num/den (with the range scale sn/sd applied) in Q3.12. */
static s16 asc_q12(s64 num, s64 den, s64 sn, s64 sd)
{
	return (s16)asc_div_round(num * sn << ASC_CSC_COEF_SHIFT, den * sd);
}

/*
 * Offsets are in units of 2^-24 of full scale. The engine works on a
 * 16-bit internal scale, so the limited-range black level (8-bit code 16)
 * is 0x1010 there; the chroma midpoint is 0x8020 (10-bit code 512). These
 * are the levels the engine is driven with on macOS for every encoding
 * and depth.
 */
#define ASC_LUMA_BLACK	(0x1010 << 8)
#define ASC_CHROMA_MID	(0x8020 << 8)

static enum v4l2_ycbcr_encoding asc_norm_enc(enum v4l2_ycbcr_encoding enc)
{
	switch (enc) {
	case V4L2_YCBCR_ENC_601:
	case V4L2_YCBCR_ENC_XV601:
		return V4L2_YCBCR_ENC_601;
	case V4L2_YCBCR_ENC_709:
	case V4L2_YCBCR_ENC_XV709:
		return V4L2_YCBCR_ENC_709;
	default:
		return enc;
	}
}

static bool asc_desc_limited(const struct asc_csc_desc *d)
{
	if (d->yuv)
		return d->quant != V4L2_QUANTIZATION_FULL_RANGE;
	return d->quant == V4L2_QUANTIZATION_LIM_RANGE;
}

/* Reduced range scale ratio (dst_span / src_span) cancelling the common /255. */
static void asc_range_scale(bool src_lim, s64 src_span, bool dst_lim, s64 dst_span,
			    s64 *sn, s64 *sd)
{
	if (src_lim && dst_lim) {
		*sn = src_span == dst_span ? 1 : dst_span;
		*sd = src_span == dst_span ? 1 : src_span;
	} else if (dst_lim) {
		*sn = dst_span;
		*sd = 255;
	} else if (src_lim) {
		*sn = 255;
		*sd = src_span;
	} else {
		*sn = 1;
		*sd = 1;
	}
}

/**
 * asc_csc_needed - whether converting @src to @dst requires the CSC block
 * @src: source colour space and quantization
 * @dst: destination colour space and quantization
 *
 * Return: true when the families, Y'CbCr encodings, or quantization ranges differ.
 */
bool asc_csc_needed(const struct asc_csc_desc *src,
		    const struct asc_csc_desc *dst)
{
	if (!src || !dst)
		return false;
	if (src->yuv != dst->yuv)
		return true;
	if (asc_desc_limited(src) != asc_desc_limited(dst))
		return true;
	if (src->yuv)
		return asc_norm_enc(src->enc) != asc_norm_enc(dst->enc);
	return false;
}
EXPORT_SYMBOL_IF_KUNIT(asc_csc_needed);

/**
 * asc_csc_compute_pair - colour and range conversion for any src/dst pair
 * @src: source colour space, encoding and quantization
 * @dst: destination colour space, encoding and quantization
 * @csc: result in register encoding
 *
 * Computes a single-pass affine 3x3 matrix and offsets for Y'CbCr <-> R'G'B',
 * Y'CbCr -> Y'CbCr (matrix and/or range conversion), or R'G'B' -> R'G'B'
 * (range conversion) in exact rational arithmetic rounded once to Q3.12.
 *
 * Return: 0, or -EINVAL for an encoding the matrix cannot express.
 */
int asc_csc_compute_pair(const struct asc_csc_desc *src,
			 const struct asc_csc_desc *dst,
			 struct asc_csc *csc)
{
	const s64 one = 10000;
	bool slim, dlim;
	s64 ysn, ysd, csn, csd;
	int i;

	if (!src || !dst || !csc)
		return -EINVAL;
	slim = asc_desc_limited(src);
	dlim = asc_desc_limited(dst);
	memset(csc, 0, sizeof(*csc));

	if (src->yuv && !dst->yuv) {
		struct asc_luma l;
		s64 kg;

		if (asc_luma_coefs(src->enc, &l))
			return -EINVAL;
		kg = one - l.kr - l.kb;
		asc_range_scale(slim, 219, dlim, 219, &ysn, &ysd);
		asc_range_scale(slim, 224, dlim, 219, &csn, &csd);
		/* R = Y + 2(1-Kr) Cr, B = Y + 2(1-Kb) Cb, G from Y = Kr R + Kg G + Kb B */
		for (i = 0; i < 3; i++)
			csc->coef[i][0] = asc_q12(1, 1, ysn, ysd);
		csc->coef[0][2] = asc_q12(2 * (one - l.kr), one, csn, csd);
		csc->coef[1][1] = asc_q12(-2 * l.kb * (one - l.kb), one * kg, csn, csd);
		csc->coef[1][2] = asc_q12(-2 * l.kr * (one - l.kr), one * kg, csn, csd);
		csc->coef[2][1] = asc_q12(2 * (one - l.kb), one, csn, csd);
		csc->pre[0] = slim ? -ASC_LUMA_BLACK : 0;
		csc->pre[1] = -ASC_CHROMA_MID;
		csc->pre[2] = -ASC_CHROMA_MID;
		if (dlim)
			for (i = 0; i < 3; i++)
				csc->post[i] = ASC_LUMA_BLACK;
		return 0;
	}

	if (!src->yuv && dst->yuv) {
		struct asc_luma l;
		s64 kg;

		if (asc_luma_coefs(dst->enc, &l))
			return -EINVAL;
		kg = one - l.kr - l.kb;
		asc_range_scale(slim, 219, dlim, 219, &ysn, &ysd);
		asc_range_scale(slim, 219, dlim, 224, &csn, &csd);
		/* Y = Kr R + Kg G + Kb B, Cb = (B - Y) / 2(1-Kb), Cr = (R - Y) / 2(1-Kr) */
		csc->coef[0][0] = asc_q12(l.kr, one, ysn, ysd);
		csc->coef[0][1] = asc_q12(kg, one, ysn, ysd);
		csc->coef[0][2] = asc_q12(l.kb, one, ysn, ysd);
		csc->coef[1][0] = asc_q12(-l.kr, 2 * (one - l.kb), csn, csd);
		csc->coef[1][1] = asc_q12(-kg, 2 * (one - l.kb), csn, csd);
		csc->coef[1][2] = asc_q12(1, 2, csn, csd);
		csc->coef[2][0] = asc_q12(1, 2, csn, csd);
		csc->coef[2][1] = asc_q12(-kg, 2 * (one - l.kr), csn, csd);
		csc->coef[2][2] = asc_q12(-l.kb, 2 * (one - l.kr), csn, csd);
		if (slim)
			for (i = 0; i < 3; i++)
				csc->pre[i] = -ASC_LUMA_BLACK;
		csc->post[0] = dlim ? ASC_LUMA_BLACK : 0;
		csc->post[1] = ASC_CHROMA_MID;
		csc->post[2] = ASC_CHROMA_MID;
		return 0;
	}

	if (!src->yuv && !dst->yuv) {
		s16 diag;

		asc_range_scale(slim, 219, dlim, 219, &ysn, &ysd);
		diag = asc_q12(1, 1, ysn, ysd);
		for (i = 0; i < 3; i++) {
			csc->coef[i][i] = diag;
			csc->pre[i] = slim ? -ASC_LUMA_BLACK : 0;
			csc->post[i] = dlim ? ASC_LUMA_BLACK : 0;
		}
		return 0;
	}

	/* Y'CbCr -> Y'CbCr: exact composition M_r2y(dst) * M_y2r(src). */
	{
		struct asc_luma l1, l2;
		s64 kg1, kg2, ycn, ycd;

		if (asc_luma_coefs(src->enc, &l1) || asc_luma_coefs(dst->enc, &l2))
			return -EINVAL;
		kg1 = one - l1.kr - l1.kb;
		kg2 = one - l2.kr - l2.kb;
		asc_range_scale(slim, 219, dlim, 219, &ysn, &ysd);
		asc_range_scale(slim, 224, dlim, 219, &ycn, &ycd);
		asc_range_scale(slim, 224, dlim, 224, &csn, &csd);

		csc->coef[0][0] = asc_q12(1, 1, ysn, ysd);
		csc->coef[0][1] = asc_q12(2 * (one - l1.kb) * (l2.kb * kg1 - kg2 * l1.kb),
					  one * one * kg1, ycn, ycd);
		csc->coef[0][2] = asc_q12(2 * (one - l1.kr) * (l2.kr * kg1 - kg2 * l1.kr),
					  one * one * kg1, ycn, ycd);
		csc->coef[1][1] = asc_q12((one - l1.kb) * (kg2 * l1.kb + (one - l2.kb) * kg1),
					  one * (one - l2.kb) * kg1, csn, csd);
		csc->coef[1][2] = asc_q12((one - l1.kr) * (kg2 * l1.kr - l2.kr * kg1),
					  one * (one - l2.kb) * kg1, csn, csd);
		csc->coef[2][1] = asc_q12((one - l1.kb) * (kg2 * l1.kb - l2.kb * kg1),
					  one * (one - l2.kr) * kg1, csn, csd);
		csc->coef[2][2] = asc_q12((one - l1.kr) * ((one - l2.kr) * kg1 + kg2 * l1.kr),
					  one * (one - l2.kr) * kg1, csn, csd);
		csc->pre[0] = slim ? -ASC_LUMA_BLACK : 0;
		csc->pre[1] = -ASC_CHROMA_MID;
		csc->pre[2] = -ASC_CHROMA_MID;
		csc->post[0] = dlim ? ASC_LUMA_BLACK : 0;
		csc->post[1] = ASC_CHROMA_MID;
		csc->post[2] = ASC_CHROMA_MID;
		return 0;
	}
}
EXPORT_SYMBOL_IF_KUNIT(asc_csc_compute_pair);

/**
 * asc_csc_compute - colour conversion between Y'CbCr and full-range R'G'B'
 * @enc: Y'CbCr encoding (luma coefficients)
 * @quant: range of the Y'CbCr side (the R'G'B' side is full range)
 * @yuv_to_rgb: direction
 * @csc: result in register encoding
 *
 * Return: 0, or -EINVAL for an encoding the matrix cannot express.
 */
int asc_csc_compute(enum v4l2_ycbcr_encoding enc,
		    enum v4l2_quantization quant, bool yuv_to_rgb,
		    struct asc_csc *csc)
{
	struct asc_csc_desc yuv = { .yuv = true, .enc = enc, .quant = quant };
	struct asc_csc_desc rgb = { .yuv = false, .quant = V4L2_QUANTIZATION_FULL_RANGE };

	return asc_csc_compute_pair(yuv_to_rgb ? &yuv : &rgb,
				    yuv_to_rgb ? &rgb : &yuv, csc);
}
EXPORT_SYMBOL_IF_KUNIT(asc_csc_compute);

u32 asc_csc_offset_reg(s32 offset)
{
	return (u32)offset & ASC_CSC_OFFSET_MASK;
}
EXPORT_SYMBOL_IF_KUNIT(asc_csc_offset_reg);

/**
 * asc_scale_ratio - one scaler ratio register value
 * @in: input extent in pixels
 * @out: output extent in pixels
 *
 * Return: in/out in Q22 with the two lowest bits clear, as the engine
 * takes it; 0 if @out is 0.
 */
u32 asc_scale_ratio(u32 in, u32 out)
{
	if (!out)
		return 0;
	return (u32)div_u64((u64)in << ASC_RATIO_SHIFT, out) & ~3u;
}
EXPORT_SYMBOL_IF_KUNIT(asc_scale_ratio);

/*
 * Job programming. The engine takes the whole pipeline state for every
 * job; nothing carries over from the previous one. The order below follows
 * the pipeline (source, destination, chroma, scaler, CSC, memory system)
 * and ends with the pre-start tag and START.
 */
struct asc_emit {
	struct asc_reg *w;
	unsigned int n, max;
};

static void asc_emit(struct asc_emit *e, u32 off, u32 val)
{
	if (e->n < e->max)
		e->w[e->n] = (struct asc_reg){ off, val };
	e->n++;
}

/* Source (read DMA) and destination (write DMA) register banks. */
struct asc_dma_regs {
	u32 layout, code, sampling, plane, stride, offset, swizzle, size;
	u32 plane_width, plane_height;
	u32 meta;	/* first metadata address slot */
	u32 flag;	/* or-ed into layout-adjacent words on the write side */
	bool addr32;	/* 32-bit plane and metadata address slots (MSR10) */
};

/*
 * MSR10 (T8103) uses 32-bit plane and metadata DMA address slots (matching its
 * 32-bit DART IOVA space), which shifts the remaining RDMA registers by -0x24
 * (4-byte alignment gap plus 4+4 address words) and WDMA registers by -0x18
 * (3+3 address words) relative to MSR12+, and uses bit 11 on WDMA control words.
 */
static const struct asc_dma_regs asc_rdma_msr10 = {
	.layout = 0x180, .code = 0x184, .sampling = 0x188, .plane = 0x194,
	.stride = 0x1b4, .offset = 0x1c4, .swizzle = 0x1d4, .size = 0x1d8,
	.plane_width = 0x210, .plane_height = 0x220, .meta = 0x1a4, .flag = 0,
	.addr32 = true,
};

static const struct asc_dma_regs asc_wdma_msr10 = {
	.layout = 0x280, .code = 0x284, .sampling = 0x288, .plane = 0x290,
	.stride = 0x2a8, .offset = 0x2b4, .swizzle = 0x2c0, .size = 0x2c4,
	.plane_width = 0x2f0, .plane_height = 0x2fc, .meta = 0x29c, .flag = BIT(11),
	.addr32 = true,
};

static const struct asc_dma_regs asc_rdma = {
	.layout = 0x180, .code = 0x184, .sampling = 0x188, .plane = 0x198,
	.stride = 0x1d8, .offset = 0x1e8, .swizzle = 0x1f8, .size = 0x1fc,
	.plane_width = 0x234, .plane_height = 0x244, .meta = 0x1b8, .flag = 0,
};

static const struct asc_dma_regs asc_wdma = {
	.layout = 0x280, .code = 0x284, .sampling = 0x288, .plane = 0x290,
	.stride = 0x2c0, .offset = 0x2cc, .swizzle = 0x2d8, .size = 0x2dc,
	.plane_width = 0x308, .plane_height = 0x314, .meta = 0x2a8, .flag = BIT(15),
};

static void asc_emit_image(struct asc_emit *e, const struct asc_dma_regs *r,
			   const struct asc_image *img)
{
	const struct asc_format *f = img->fmt;
	u32 bw = img->buf_width ?: img->width;
	u32 bh = img->buf_height ?: img->height;
	/* Plane 2 is never used; the engine still takes it at luma size. */
	u32 pw[3] = { bw, bw / f->hsub, bw };
	u32 ph[3] = { bh, bh / f->vsub, bh };
	u32 off[3] = {
		img->top << 16 | img->left,
		(img->top / f->vsub) << 16 | (img->left / f->hsub),
		0,
	};
	bool comp = f->lossless || f->interchange;
	unsigned int i, nplanes = f->planes == 1 ? 3 : f->planes;

	asc_emit(e, r->layout, f->layout);
	asc_emit(e, r->code, r->flag | f->code);
	asc_emit(e, r->sampling, r->flag | f->sampling);
	/* Compressed tile layouts: one word on write, two on read. */
	if (r->flag)
		asc_emit(e, r->sampling + 4, r->flag | (comp ? ASC_LOSSLESS : 0));
	else {
		asc_emit(e, r->sampling + 4, comp ? ASC_LOSSLESS : 0);
		asc_emit(e, r->sampling + 8, comp ? ASC_LOSSLESS : 0);
	}
	for (i = 0; i < nplanes; i++) {
		u64 dva = i < f->planes ? img->dva[i] : 0;

		if (r->addr32) {
			asc_emit(e, r->plane + 4 * i, lower_32_bits(dva));
		} else {
			asc_emit(e, r->plane + 8 * i, lower_32_bits(dva));
			asc_emit(e, r->plane + 8 * i + 4, upper_32_bits(dva));
		}
		asc_emit(e, r->stride + 4 * i, i < f->planes ? img->stride[i] : 0);
	}
	/* Metadata addresses follow the plane address slots. */
	for (i = 0; comp && i < f->planes; i++) {
		if (r->addr32) {
			asc_emit(e, r->meta + 4 * i, lower_32_bits(img->meta[i]));
		} else {
			asc_emit(e, r->meta + 8 * i, lower_32_bits(img->meta[i]));
			asc_emit(e, r->meta + 8 * i + 4, upper_32_bits(img->meta[i]));
		}
	}
	for (i = 0; i < 3; i++)
		asc_emit(e, r->offset + 4 * i, i < f->planes ? off[i] : 0);
	asc_emit(e, r->swizzle, r->flag ? f->wswizzle : f->swizzle);
	asc_emit(e, r->size, img->width);
	asc_emit(e, r->size + 4, img->height);
	for (i = 0; i < 3; i++) {
		asc_emit(e, r->plane_width + 4 * i, f->planes == 1 ? bw : pw[i]);
		asc_emit(e, r->plane_height + 4 * i, f->planes == 1 ? bh : ph[i]);
	}
}

/*
 * Per-plane memory request words, as the engine is driven on macOS. Bit 1 of
 * the 0x13810 (read) and 0x13c10 (write) words marks 16-bit samples: macOS
 * sets it for a P010 source, and the write words have the same layout.
 */
static void asc_emit_memory(struct asc_emit *e, const struct asc_job *job)
{
	const struct asc_format *s = job->src.fmt, *d = job->dst.fmt;
	u32 rdma_base = job->msr10 ? 0x1e0 : 0x204;
	u32 wdma_base = job->msr10 ? 0x2cc : 0x2e4;
	u32 rwide = s->wide ? BIT(1) : 0, wwide = d->wide ? BIT(1) : 0;
	unsigned int i;

	for (i = 0; i < 4; i++) {
		asc_emit(e, rdma_base + 4 * i, 0x0007d311);
		asc_emit(e, rdma_base + 0x10 + 4 * i, 0x00000707);
		asc_emit(e, rdma_base + 0x20 + 4 * i, 0x00000020);
	}
	for (i = 0; i < 3; i++) {
		asc_emit(e, wdma_base + 4 * i, 0x000ac211);
		asc_emit(e, wdma_base + 0x0c + 4 * i, 0x0c0ac207);
		asc_emit(e, wdma_base + 0x18 + 4 * i, 0x04000620);
	}
	if (!job->msr10)
		asc_emit(e, 0x254, 1);

	for (i = 0; i < 4; i++)
		asc_emit(e, 0x13800 + 4 * i, 0);
	asc_emit(e, 0x13810, 0x8 | rwide);
	asc_emit(e, 0x13814, (s->yuv ? 0x28 : 0x8) | rwide);
	asc_emit(e, 0x13818, (s->yuv ? 0x28 : 0x8) | rwide);
	asc_emit(e, 0x1381c, s->yuv ? 0x20 : 0x8);
	asc_emit(e, 0x13c04, 0);
	asc_emit(e, 0x13c10, 0x8 | wwide);
	asc_emit(e, 0x13c14, (d->yuv ? 0x28 : 0x8) | wwide);
	asc_emit(e, 0x13c18, (d->yuv ? 0x28 : 0x8) | wwide);
	asc_emit(e, 0x13c1c, d->yuv ? 0x20 : 0x8);
	asc_emit(e, 0x13c00, 1);
}

static void asc_emit_chroma(struct asc_emit *e, const struct asc_job *job)
{
	/* Upsampler interpolation weights, 0x800 = one half. */
	static const u32 up[8] = { 0, 0x800, 0x800, 0, 0, 0x800, 0x800, 0 };
	/* 2x2 ordered-dither index pattern, repeated over 4x4. */
	static const u32 dither[16] = { 0, 2, 0, 2, 3, 1, 3, 1, 0, 2, 0, 2, 3, 1, 3, 1 };
	const struct asc_format *s = job->src.fmt, *d = job->dst.fmt;
	/*
	 * Same subsampling on both sides at 1:1 without CSC: chroma passes
	 * through untouched, except a quarter turn of asymmetric 4:2:2 which
	 * swaps horizontal and vertical axes and must resample through 4:4:4.
	 * Scaled jobs and CSC jobs run in 4:4:4, so chroma is upsampled ahead
	 * of the scaler/CSC and downsampled afterwards.
	 */
	bool quarter_asym = asc_rotate_quarter(job->rotate) && s->hsub != s->vsub;
	bool same = s->yuv && d->yuv && s->hsub == d->hsub && s->vsub == d->vsub &&
		    !asc_job_scaled(job) && !job->csc && !quarter_asym;
	bool up_on = s->yuv && (s->hsub > 1 || s->vsub > 1) && !same;
	u32 down = 0;
	unsigned int i;

	if (d->yuv && !same) {
		if (d->hsub > 1 && d->vsub > 1)
			down = 0x00010103;
		else if (d->hsub > 1)
			down = 0x00000001;
	}

	asc_emit(e, 0x800, up_on ? 0xd : 0xc);
	/* The weights are loaded for any subsampled source, used only when on. */
	if (s->yuv && (s->hsub > 1 || s->vsub > 1))
		for (i = 0; i < ARRAY_SIZE(up); i++)
			asc_emit(e, 0x804 + 4 * i, up[i]);
	asc_emit(e, 0x824, 0xc);
	asc_emit(e, 0x900, down);
	if (s->wide && !d->wide) {
		asc_emit(e, 0xa00, 0x02020200);
		for (i = 0; i < ARRAY_SIZE(dither); i++)
			asc_emit(e, 0xa80 + 4 * i, dither[i]);
	} else {
		asc_emit(e, 0xa00, 0);
	}
}

/*
 * The polyphase filters, one set per ratio bin (src/dst in Q22; a step uses
 * the first bin whose ratio is at least the step): phases f = p/32 for
 * p = 0..16 of a symmetric 9-tap kernel, tap k at k - 4 - f source pixels from
 * the output position, in Q12 (4096 = 1.0), every phase summing to 4096.
 * These are the kernels and bins of the MSR23 table (apple-scaler-msr23.c):
 *
 *  - downscaling (ratio s > 1): sinc(x / s), a low-pass at the output's
 *    Nyquist frequency, under a Kaiser window of radius 3.5 s, beta 6.5;
 *  - upscaling (steps below 1): an interpolating 4-tap kernel, sinc(x) under
 *    a Kaiser window of radius 31/16, beta 5.
 *
 * Generated by tools/media/apple-scaler/mmio_filters.py; regenerate rather
 * than edit.
 */
static const struct asc_filter asc_filters[] = {
	{ .ratio = 0x3fffff, .phase = {
		{ 0, 0, 0, 0, 4096, 0, 0, 0, 0 },
		{ 0, 0, 0, -63, 4086, 73, 0, 0, 0 },
		{ 0, 0, 0, -116, 4056, 156, 0, 0, 0 },
		{ 0, 0, 0, -160, 4015, 250, -9, 0, 0 },
		{ 0, 0, 0, -196, 3953, 353, -14, 0, 0 },
		{ 0, 0, 0, -223, 3873, 467, -21, 0, 0 },
		{ 0, 0, 0, -242, 3776, 591, -29, 0, 0 },
		{ 0, 0, 0, -255, 3665, 724, -38, 0, 0 },
		{ 0, 0, 0, -261, 3540, 866, -49, 0, 0 },
		{ 0, 0, 0, -262, 3402, 1017, -61, 0, 0 },
		{ 0, 0, 0, -259, 3256, 1174, -75, 0, 0 },
		{ 0, 0, 0, -251, 3098, 1339, -90, 0, 0 },
		{ 0, 0, 0, -240, 2933, 1509, -106, 0, 0 },
		{ 0, 0, 0, -227, 2762, 1684, -123, 0, 0 },
		{ 0, 0, 0, -211, 2586, 1862, -141, 0, 0 },
		{ 0, 0, 0, -194, 2406, 2043, -159, 0, 0 },
		{ 0, 0, 0, -177, 2225, 2225, -177, 0, 0 },
	} },
	{ .ratio = 0x492490, .phase = {
		{ 0, 55, -208, 412, 3578, 412, -208, 55, 0 },
		{ 0, 50, -181, 312, 3575, 518, -235, 61, -4 },
		{ 0, 45, -156, 217, 3560, 629, -261, 66, -4 },
		{ 0, 40, -130, 128, 3535, 745, -288, 71, -5 },
		{ 0, 35, -106, 45, 3500, 865, -314, 76, -5 },
		{ 0, 30, -83, -32, 3457, 989, -339, 80, -6 },
		{ 0, 25, -61, -103, 3404, 1116, -363, 84, -6 },
		{ 0, 21, -40, -167, 3341, 1246, -386, 88, -7 },
		{ 0, 17, -20, -225, 3268, 1379, -407, 91, -7 },
		{ 0, 13, -2, -276, 3189, 1512, -426, 93, -7 },
		{ 0, 10, 14, -321, 3101, 1647, -442, 94, -7 },
		{ 0, 7, 29, -360, 3006, 1782, -456, 95, -7 },
		{ 0, 4, 42, -393, 2905, 1917, -466, 94, -7 },
		{ 0, 2, 54, -420, 2796, 2051, -473, 92, -6 },
		{ 0, -1, 64, -441, 2682, 2184, -475, 89, -6 },
		{ 0, -2, 72, -457, 2564, 2313, -474, 85, -5 },
		{ 0, -4, 79, -468, 2442, 2440, -468, 79, -4 },
	} },
	{ .ratio = 0x555550, .phase = {
		{ 0, 77, -367, 802, 3072, 802, -367, 77, 0 },
		{ -1, 79, -354, 712, 3068, 895, -379, 74, 2 },
		{ -3, 80, -339, 625, 3059, 989, -389, 71, 3 },
		{ -4, 81, -323, 540, 3044, 1084, -397, 66, 5 },
		{ -4, 81, -306, 458, 3019, 1182, -403, 61, 8 },
		{ -5, 80, -288, 379, 2991, 1280, -406, 55, 10 },
		{ -5, 79, -269, 304, 2956, 1378, -407, 47, 13 },
		{ -6, 77, -250, 232, 2917, 1478, -406, 39, 15 },
		{ -6, 75, -231, 164, 2870, 1577, -401, 30, 18 },
		{ -6, 72, -211, 99, 2819, 1675, -393, 19, 22 },
		{ -6, 69, -191, 38, 2762, 1773, -382, 8, 25 },
		{ -6, 66, -172, -18, 2700, 1870, -368, -4, 28 },
		{ -6, 63, -152, -71, 2632, 1965, -350, -17, 32 },
		{ -6, 59, -133, -120, 2562, 2059, -329, -32, 36 },
		{ -5, 55, -115, -165, 2487, 2150, -304, -47, 40 },
		{ -5, 51, -97, -205, 2408, 2239, -275, -63, 43 },
		{ -5, 47, -79, -242, 2325, 2324, -242, -79, 47 },
	} },
	{ .ratio = 0x666660, .phase = {
		{ 56, -66, -310, 1092, 2552, 1092, -310, -66, 56 },
		{ 54, -54, -320, 1023, 2552, 1160, -299, -78, 58 },
		{ 51, -43, -327, 956, 2546, 1229, -286, -90, 60 },
		{ 49, -32, -333, 889, 2536, 1298, -270, -103, 62 },
		{ 46, -22, -336, 822, 2525, 1367, -253, -116, 63 },
		{ 43, -13, -338, 757, 2509, 1435, -233, -129, 65 },
		{ 41, -3, -339, 693, 2489, 1503, -211, -143, 66 },
		{ 38, 5, -338, 630, 2467, 1571, -187, -157, 67 },
		{ 35, 13, -335, 568, 2441, 1637, -160, -170, 67 },
		{ 32, 21, -332, 508, 2412, 1703, -131, -184, 67 },
		{ 30, 27, -326, 450, 2379, 1767, -100, -198, 67 },
		{ 27, 34, -320, 393, 2341, 1831, -66, -211, 67 },
		{ 25, 39, -313, 338, 2304, 1892, -30, -225, 66 },
		{ 22, 45, -304, 284, 2263, 1952, 8, -238, 64 },
		{ 20, 49, -295, 233, 2218, 2011, 48, -250, 62 },
		{ 18, 53, -285, 184, 2171, 2067, 91, -263, 60 },
		{ 15, 57, -274, 137, 2120, 2121, 137, -274, 57 },
	} },
	{ .ratio = 0x800000, .phase = {
		{ 0, -250, 0, 1252, 2092, 1252, 0, -250, 0 },
		{ 6, -244, -25, 1208, 2090, 1296, 26, -255, -6 },
		{ 11, -238, -49, 1164, 2088, 1339, 53, -260, -12 },
		{ 16, -231, -71, 1119, 2082, 1382, 82, -265, -18 },
		{ 20, -224, -92, 1074, 2077, 1424, 111, -269, -25 },
		{ 25, -216, -112, 1029, 2067, 1465, 142, -272, -32 },
		{ 29, -208, -131, 984, 2055, 1506, 174, -274, -39 },
		{ 32, -200, -149, 939, 2044, 1545, 207, -276, -46 },
		{ 36, -192, -165, 894, 2029, 1584, 241, -277, -54 },
		{ 39, -183, -180, 849, 2012, 1622, 276, -277, -62 },
		{ 42, -175, -194, 804, 1996, 1658, 312, -277, -70 },
		{ 44, -166, -207, 760, 1975, 1694, 349, -275, -78 },
		{ 46, -157, -219, 716, 1956, 1728, 386, -273, -87 },
		{ 48, -148, -229, 673, 1931, 1761, 425, -270, -95 },
		{ 50, -139, -238, 630, 1905, 1793, 464, -265, -104 },
		{ 51, -130, -247, 587, 1879, 1823, 505, -260, -112 },
		{ 53, -121, -254, 545, 1852, 1851, 545, -254, -121 },
	} },
	{ .ratio = 0xaaaaa8, .phase = {
		{ -185, -122, 405, 1175, 1550, 1175, 405, -122, -185 },
		{ -182, -131, 382, 1154, 1550, 1196, 428, -113, -188 },
		{ -179, -139, 360, 1131, 1549, 1217, 452, -104, -191 },
		{ -175, -146, 337, 1109, 1547, 1237, 475, -94, -194 },
		{ -171, -153, 315, 1086, 1543, 1256, 499, -83, -196 },
		{ -167, -160, 294, 1063, 1538, 1275, 523, -72, -198 },
		{ -163, -166, 272, 1039, 1535, 1293, 547, -61, -200 },
		{ -158, -171, 251, 1015, 1527, 1311, 571, -48, -202 },
		{ -154, -177, 231, 991, 1522, 1327, 595, -36, -203 },
		{ -149, -181, 211, 966, 1513, 1344, 619, -23, -204 },
		{ -145, -185, 191, 941, 1504, 1359, 644, -9, -204 },
		{ -140, -189, 171, 916, 1496, 1374, 668, 5, -205 },
		{ -135, -192, 153, 891, 1485, 1388, 692, 19, -205 },
		{ -130, -195, 134, 865, 1475, 1401, 716, 34, -204 },
		{ -125, -197, 116, 840, 1461, 1413, 741, 50, -203 },
		{ -120, -199, 99, 814, 1449, 1425, 765, 65, -202 },
		{ -115, -200, 82, 789, 1433, 1436, 789, 82, -200 },
	} },
	{ .ratio = 0x1000000, .phase = {
		{ 0, 238, 546, 808, 912, 808, 546, 238, 0 },
		{ -5, 229, 536, 802, 912, 814, 555, 247, 6 },
		{ -11, 220, 527, 796, 912, 820, 565, 256, 11 },
		{ -16, 211, 517, 789, 912, 826, 574, 266, 17 },
		{ -21, 203, 507, 783, 910, 832, 584, 275, 23 },
		{ -26, 194, 498, 776, 910, 838, 593, 284, 29 },
		{ -31, 186, 488, 769, 908, 843, 603, 294, 36 },
		{ -36, 177, 479, 762, 908, 849, 612, 303, 42 },
		{ -40, 169, 469, 755, 905, 854, 622, 313, 49 },
		{ -45, 161, 459, 748, 905, 859, 631, 323, 55 },
		{ -49, 152, 450, 741, 904, 864, 640, 332, 62 },
		{ -53, 144, 440, 733, 902, 869, 650, 342, 69 },
		{ -57, 136, 430, 726, 901, 873, 659, 352, 76 },
		{ -61, 129, 421, 718, 898, 878, 668, 362, 83 },
		{ -65, 121, 411, 711, 896, 882, 677, 372, 91 },
		{ -69, 113, 402, 703, 894, 887, 686, 382, 98 },
		{ -72, 106, 392, 695, 891, 891, 695, 392, 106 },
	} },
};

const struct asc_filter *asc_filter_for(u32 step)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(asc_filters); i++)
		if (asc_filters[i].ratio >= step)
			return &asc_filters[i];
	return NULL;
}
EXPORT_SYMBOL_IF_KUNIT(asc_filter_for);

/**
 * asc_filter_coef - one coefficient of an engine filter bank
 * @f: filter set
 * @taps: taps of the bank (9 vertical, 15 horizontal)
 * @tap: tap index, 0 to @taps - 1
 * @slot: phase slot, 0 to 31
 *
 * The banks hold, for each tap, 32 phase slots: slot s is the output s/32
 * of a source pixel right of the centre tap for s < 16, and (32 - s)/32
 * left of it otherwise. The 9-tap kernel sits on the centre taps; a wider
 * bank has zeros outside it. A left phase is the mirror of the right one.
 *
 * Return: the coefficient, Q12.
 */
s16 asc_filter_coef(const struct asc_filter *f, unsigned int taps, unsigned int tap,
		    unsigned int slot)
{
	s64 k;

	if (!f || slot >= ASC_FILTER_PHASES || tap >= taps)
		return 0;
	k = (s64)tap - (s64)(taps / 2) + ASC_FILTER_TAPS / 2;
	if (k < 0 || k >= ASC_FILTER_TAPS)
		return 0;
	if (slot < ASC_FILTER_PHASES / 2)
		return f->phase[slot][k];
	return f->phase[ASC_FILTER_PHASES - slot][ASC_FILTER_TAPS - 1 - k];
}
EXPORT_SYMBOL_IF_KUNIT(asc_filter_coef);

/*
 * One axis of the scaler: vertical at 0x1000, horizontal at 0x2000. Each
 * has three steps (src/dst) and three inverse steps in Q22, three initial
 * phases, and two banks of the same filter: the first one coefficient per
 * word in both halves (at +0x400), the second two consecutive coefficients
 * per word (at +0xc00). At 1:1 the filter is off and the steps are 1.0.
 *
 * Flags: bit 0 runs the filter, bit 1 is set for a subsampled Y'CbCr
 * source, bits 5-8 (downscaling) or 5-6 (upscaling) select the mode, as
 * macOS programs them.
 *
 * Initial phase: the first output pixel's centre in source pixels from the
 * first source pixel's, (step - 1) / 2, so that output and source are
 * centred on each other (as swscale and GStreamer place them). The field is
 * signed Q1.22, so from a step of 3 the phase stops just under one pixel.
 * The third word (+0x08) is the phase of a subsampled source's chroma.
 * Between two 4:2:0 pictures it is twice the luma phase, otherwise the luma
 * phase (measured against swscale; the other choice costs 2 to 8 dB in
 * chroma or R'G'B' PSNR). macOS uses the same phases when
 * upscaling and starts downscaling on the first source pixel; on the M4 Pro
 * and A18 Pro the centred phases match swscale by 10 dB or more in PSNR.
 */
static void asc_emit_axis(struct asc_emit *e, const struct asc_job *job, bool horizontal)
{
	u32 base = horizontal ? 0x2000 : 0x1000;
	unsigned int taps = horizontal ? 15 : 9, t, s;
	u32 sw, sh;
	u32 in, out;
	u32 ssub = (horizontal ^ asc_rotate_quarter(job->rotate)) ?
		   job->src.fmt->hsub : job->src.fmt->vsub;
	u32 dsub = horizontal ? job->dst.fmt->hsub : job->dst.fmt->vsub;
	u32 flags = job->src.fmt->yuv && ssub > 1 ? BIT(1) : 0;
	u32 step, inv;
	const struct asc_filter *f = NULL;
	bool sub_to_sub = flags && job->dst.fmt->yuv && dsub > 1;
	s32 init = 0, cinit;

	asc_job_src_dims(job, &sw, &sh);
	in = horizontal ? sw : sh;
	out = horizontal ? job->dst.width : job->dst.height;
	step = asc_scale_ratio(in, out);
	inv = asc_scale_ratio(out, in);

	if (in != out) {
		f = asc_filter_for(step);
		flags |= BIT(0) | (step > BIT(ASC_RATIO_SHIFT) ? 0xf << 5 : 0x3 << 5);
		init = (s32)asc_div_round(((s64)in - out) * (s64)BIT(ASC_RATIO_SHIFT),
					  2 * (s64)out);
	}
	cinit = sub_to_sub ? 2 * init : init;
	init = clamp(init, ASC_DDA_MIN, ASC_DDA_MAX);
	cinit = clamp(cinit, ASC_DDA_MIN, ASC_DDA_MAX);
	asc_emit(e, base + 0x04, (u32)init & ASC_DDA_MASK);
	asc_emit(e, base + 0x1c, (u32)init & ASC_DDA_MASK);
	asc_emit(e, base + 0x08, (u32)cinit & ASC_DDA_MASK & ~3u);
	asc_emit(e, base + 0x0c, step);
	asc_emit(e, base + 0x20, step);
	asc_emit(e, base + 0x10, step);
	asc_emit(e, base + 0x14, inv);
	asc_emit(e, base + 0x18, inv);
	asc_emit(e, base + 0x24, inv);
	asc_emit(e, base, flags);
	if (!f)
		return;
	for (t = 0; t < taps; t++)
		for (s = 0; s < ASC_FILTER_PHASES; s++) {
			u16 c = asc_filter_coef(f, taps, t, s);

			asc_emit(e, base + 0x400 + 4 * (t * ASC_FILTER_PHASES + s),
				 (u32)c << 16 | c);
		}
	for (t = 0; t < taps * ASC_FILTER_PHASES; t += 2) {
		u16 lo = asc_filter_coef(f, taps, t / ASC_FILTER_PHASES, t % ASC_FILTER_PHASES);
		u16 hi = asc_filter_coef(f, taps, (t + 1) / ASC_FILTER_PHASES,
					 (t + 1) % ASC_FILTER_PHASES);

		asc_emit(e, base + 0xc00 + 2 * t, (u32)hi << 16 | lo);
	}
}

/*
 * Scaler: both axes, then the pseudo-linear mode off. macOS turns that on
 * for a scaled R'G'B' source; it filters in a different light space, which
 * moves the result away from what swscale gives (by 9 dB in PSNR on a
 * BGRA downscale on the M4 Pro), so the engine scales the coded values.
 */
static void asc_emit_scaler(struct asc_emit *e, const struct asc_job *job)
{
	asc_emit_axis(e, job, false);
	asc_emit_axis(e, job, true);
	asc_emit(e, 0x480, 0);
}

static void asc_emit_csc(struct asc_emit *e, const struct asc_csc *csc)
{
	unsigned int r, c;

	asc_emit(e, ASC_CSC_MODE, ASC_CSC_MODE_DEFAULT);
	for (c = 0; c < 3; c++)
		asc_emit(e, ASC_CSC_PRE_OFFSET(c), asc_csc_offset_reg(csc->pre[c]));
	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			asc_emit(e, ASC_CSC_COEF(r, c), (u16)csc->coef[r][c]);
	for (c = 0; c < 3; c++)
		asc_emit(e, ASC_CSC_POST_OFFSET(c), asc_csc_offset_reg(csc->post[c]));
	/* Output clamps: full signed range on every channel. */
	for (c = 0; c < 3; c++) {
		asc_emit(e, 0xa98c + 4 * c, 0x80000001);
		asc_emit(e, 0xa998 + 4 * c, 0x7fffffff);
		asc_emit(e, 0xa9a4 + 4 * c, 0x80000001);
		asc_emit(e, 0xa9b0 + 4 * c, 0x7fffffff);
	}
	asc_emit(e, ASC_CSC_CTRL, ASC_CSC_CTRL_ENABLE);
}

/* Control words the engine is driven with for every job on macOS. */
static const struct asc_reg asc_job_fixed[] = {
	{ 0x000e4, 0x00000000 }, { 0x000e8, 0x00000038 }, { 0x00124, 0x00000000 },
	{ 0x03000, 0x00000000 }, { 0x07418, 0xffffffff },
	{ 0x16000, 0x00000000 }, { 0x16004, 0x244024c0 }, { 0x16080, 0x00000000 },
	{ 0x16084, 0x0b710367 }, { 0x16088, 0x00000128 }, { 0x16504, 0x02000500 },
	{ 0x16508, 0x00003200 }, { 0x1651c, 0x00851400 }, { 0x16534, 0x00000008 },
	{ 0x16568, 0x00250500 }, { 0x16588, 0x00496513 }, { 0x16600, 0x00000015 },
	{ 0x16800, 0x00000000 }, { 0x25080, 0x00000000 },
};

/*
 * Orientation control at ASC_FLIP_ROTATE (0x380): bits 1:0 encode clockwise
 * quarter turns (0, 90, 180, 270), bit 2 mirrors top-to-bottom, and bit 3
 * mirrors left-to-right. Reduce every (rotate, hflip, vflip) combination to
 * its canonical D4 representation (clockwise rotation followed by mirroring
 * the rotated picture).
 */
static u32 asc_job_orient(const struct asc_job *job)
{
	unsigned int rot = job->rotate / 90;
	bool h = job->hflip, v = job->vflip;

	if (h && v) {
		rot = (rot + 2) & 3;
		h = false;
		v = false;
	}
	if (rot == 2 && (h || v)) {
		rot = 0;
		swap(h, v);
	}
	if (rot == 3 && (h || v)) {
		rot = 1;
		swap(h, v);
	}
	return FIELD_PREP(ASC_FLIP_ROTATE_ROT_MASK, rot) |
	       (v ? ASC_FLIP_ROTATE_VFLIP : 0) |
	       (h ? ASC_FLIP_ROTATE_HFLIP : 0);
}

/*
 * The MSR20 generation (M4, M4 Pro/Max, A18 Pro) has a control block at
 * 0x2e300 beyond the 0x28000 aperture of older engines. Engines without
 * it run the same jobs with only the common words above.
 */
static const struct asc_reg asc_job_fixed_msr20[] = {
	{ 0x2e300, 0x03804038 }, { 0x2e304, 0xa0a0a0a0 }, { 0x2e308, 0x02550000 },
	{ 0x2e30c, 0x02550255 }, { 0x2e310, 0x00000000 }, { 0x2e314, 0x00100008 },
	{ 0x2e318, 0x02550000 },
};

static bool asc_image_ok(const struct asc_image *img, bool msr10)
{
	const struct asc_format *f = img->fmt;
	u32 bw, bh, plane_bytes;
	unsigned int i;
	u64 min_stride;

	if (!f || f->msr23_only || !f->hsub || !f->vsub || !f->planes ||
	    f->planes > ASC_MAX_PLANES || !img->width || !img->height)
		return false;
	if (!!img->buf_width != !!img->buf_height)
		return false;
	bw = img->buf_width ?: img->width;
	bh = img->buf_height ?: img->height;
	if (img->left > U16_MAX || img->top > U16_MAX ||
	    img->left > bw || img->width > bw - img->left ||
	    img->top > bh || img->height > bh - img->top)
		return false;
	if (img->width % f->hsub || img->height % f->vsub ||
	    bw % f->hsub || bh % f->vsub ||
	    img->left % f->hsub || img->top % f->vsub)
		return false;
	if (msr10) {
		for (i = 0; i < f->planes; i++) {
			if (img->dva[i] > U32_MAX)
				return false;
			if ((f->lossless || f->interchange) && img->meta[i] > U32_MAX)
				return false;
		}
	}
	if (f->lossless) {
		u64 tx = DIV_ROUND_UP_ULL(bw, 32);
		u64 ty = DIV_ROUND_UP_ULL(bh, 32);
		u64 grid, y_pitch, c_pitch, bytes;

		if (img->left || img->top || img->width != bw || img->height != bh)
			return false;

		if (tx > U32_MAX / 1024 || ty > U32_MAX / 1024)
			return false;
		grid = roundup_pow_of_two(max3(tx, ty, 64ULL));
		y_pitch = tx * 1024;
		c_pitch = tx * 512;
		bytes = ty * y_pitch + grid * grid * 32 + ty * c_pitch + grid * grid * 8;
		if (bytes > U32_MAX)
			return false;
		return img->stride[0] >= y_pitch && img->stride[1] >= c_pitch;
	}
	if (f->interchange) {
		u64 y_tx = DIV_ROUND_UP_ULL(bw, 32);
		u64 y_ty = DIV_ROUND_UP_ULL(bh, 32);
		u64 c_tx = DIV_ROUND_UP_ULL(DIV_ROUND_UP_ULL(bw, 2), 16);
		u64 c_ty = DIV_ROUND_UP_ULL(DIV_ROUND_UP_ULL(bh, 2), 16);
		u64 y_tb = f->wide ? 1280 : 1024;
		u64 c_tb = f->wide ? 640 : 512;
		u64 y_pitch, c_pitch, y_data, y_meta, c_data, c_meta, bytes;

		if (y_tx > U32_MAX / y_tb || y_ty > U32_MAX / y_tb ||
		    c_tx > U32_MAX / c_tb || c_ty > U32_MAX / c_tb)
			return false;
		y_pitch = y_tx * y_tb;
		c_pitch = c_tx * c_tb;
		y_data = ALIGN(y_tx * y_ty * y_tb, 128ULL);
		y_meta = ALIGN((u64)roundup_pow_of_two(y_tx) *
			       roundup_pow_of_two(y_ty) * 32ULL, 128ULL);
		c_data = ALIGN(c_tx * c_ty * c_tb, 128ULL);
		c_meta = ALIGN((u64)roundup_pow_of_two(c_tx) *
			       roundup_pow_of_two(c_ty) * 8ULL, 128ULL);
		bytes = y_data + y_meta + c_data + c_meta;
		if (bytes > U32_MAX)
			return false;
		return img->stride[0] == y_pitch && img->stride[1] == c_pitch;
	}
	if (check_mul_overflow((u64)bw, (u64)f->bpp[0], &min_stride) ||
	    img->stride[0] < min_stride ||
	    img->stride[0] > ASC_MAX_LINEAR_STRIDE ||
	    check_mul_overflow(bh, img->stride[0], &plane_bytes))
		return false;
	if (f->planes > 1) {
		u64 cw = bw / f->hsub;

		if (check_mul_overflow(cw, (u64)f->bpp[1], &min_stride) ||
		    img->stride[1] < min_stride ||
		    img->stride[1] > ASC_MAX_LINEAR_STRIDE ||
		    check_mul_overflow(bh / f->vsub, img->stride[1], &plane_bytes))
			return false;
	}
	return true;
}

/**
 * asc_job_build - register writes for one job, in order
 * @job: the conversion; each axis scales by up to ASC_MAX_SCALE either way
 * @w: output array
 * @max: capacity of @w
 *
 * Return: number of writes, -EINVAL for a job this path cannot run, or
 * -ENOSPC if @w is too small.
 */
int asc_job_build(const struct asc_job *job, struct asc_reg *w, unsigned int max)
{
	const struct asc_format *s, *d;
	struct asc_emit e = { .w = w, .max = max };
	unsigned int i;
	u32 sw, sh;

	if (!job || (!w && max) || (job->msr10 && job->msr20))
		return -EINVAL;
	if (job->rotate % 90 || job->rotate > 270)
		return -EINVAL;
	/* Destination compose is applied to dst.dva by the caller. */
	if (job->dst.left || job->dst.top || job->dst.buf_width || job->dst.buf_height)
		return -EINVAL;
	s = job->src.fmt;
	d = job->dst.fmt;
	asc_job_src_dims(job, &sw, &sh);
	if (!asc_image_ok(&job->src, job->msr10) || !asc_image_ok(&job->dst, job->msr10) ||
	    !asc_scale_ok(sw, job->dst.width) ||
	    !asc_scale_ok(sh, job->dst.height))
		return -EINVAL;
	/* The lossless layouts are converted at 1:1 only. */
	if ((s->lossless || d->lossless) && asc_job_scaled(job))
		return -EINVAL;
	/*
	 * Y'CbCr <-> R'G'B' requires a matrix; same-family jobs may also carry
	 * one for colourimetry or quantization range conversion.
	 */
	if (s->yuv != d->yuv && !job->csc)
		return -EINVAL;

	asc_emit(&e, ASC_CSC_CTRL, ASC_CSC_CTRL_BYPASS);
	asc_emit_image(&e, job->msr10 ? &asc_rdma_msr10 : &asc_rdma, &job->src);
	asc_emit_image(&e, job->msr10 ? &asc_wdma_msr10 : &asc_wdma, &job->dst);
	asc_emit(&e, ASC_FLIP_ROTATE, asc_job_orient(job));
	asc_emit_memory(&e, job);
	/*
	 * Alpha fill: constant opaque alpha for R'G'B' written from a source
	 * without alpha. The engine applies fill on internal channel 3 before
	 * WDMA swizzle (byte 3 for ABGR32/XBGR32/RGBA32/RGBX32, byte 0 for
	 * ARGB32/XRGB32/BGRA32/BGRX32), and writes X* destinations just like
	 * their A* counterparts.
	 */
	asc_emit(&e, 0x8c, (!d->yuv && !s->alpha ? BIT(31) : 0) | 0xffff);
	asc_emit_chroma(&e, job);
	asc_emit_scaler(&e, job);
	if (job->csc)
		asc_emit_csc(&e, job->csc);
	for (i = 0; i < ARRAY_SIZE(asc_job_fixed); i++)
		asc_emit(&e, asc_job_fixed[i].off, asc_job_fixed[i].val);
	if (job->msr20)
		for (i = 0; i < ARRAY_SIZE(asc_job_fixed_msr20); i++)
			asc_emit(&e, asc_job_fixed_msr20[i].off, asc_job_fixed_msr20[i].val);
	asc_emit(&e, 0x110, job->transform_id);
	asc_emit(&e, 0x098, 0xfffffffe);
	asc_emit(&e, 0x080, 1);

	return e.n <= max ? e.n : -ENOSPC;
}
EXPORT_SYMBOL_IF_KUNIT(asc_job_build);
