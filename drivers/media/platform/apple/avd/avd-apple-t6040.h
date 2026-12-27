/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef AVD_APPLE_T6040_H_
#define AVD_APPLE_T6040_H_

#include <linux/errno.h>
#include <linux/types.h>

/*
 * T6040/T6041 (hardware version 0x40010) Cortex-M3 native frame-parameter
 * layout and 24-word command packing helpers.
 *
 * All four codecs share the 0x0b8950-byte per-slot coherent buffer (sized by
 * H.264, the largest union member) and a 42-bit DART IOVA wire encoding
 * (32-bit low word plus 10-bit high field).
 */

#define AVD_T6040_FP_SIZE		0x0b8950U
#define AVD_T6040_IOVA_BITS		42
#define AVD_T6040_IOVA_MASK		((1ULL << AVD_T6040_IOVA_BITS) - 1ULL)
#define AVD_T6040_FIFO_SLOTS		15
#define AVD_T6040_WORK_SEQ_MOD		6
#define AVD_T6040_DMEM_WORK_STRIDE	0x188cU
#define AVD_T6040_PIODMA_SLOT_BASE	0x000270fcU
#define AVD_T6040_DMEM_DMA_CFG_BASE	0x01097058U
#define AVD_T6040_DMEM_DMA_CFG_WORDS	40

#define AVD_T6040_CODEC_HEVC		0
#define AVD_T6040_CODEC_H264		1
#define AVD_T6040_CODEC_VP9		2
#define AVD_T6040_CODEC_AV1		3

/* Constant PIO headers for scaling tables and clear-stream auxiliary blocks. */
#define AVD_T6040_PIO_AUX0_HDR		0x00771c29U
#define AVD_T6040_PIO_AUX1_HDR		0x00131ca1U
#define AVD_T6040_PIO_HEVC_SCL_HDR	0x03df0445U
#define AVD_T6040_PIO_H264_SCL_HDR	0x01df0445U

/* Common frame-parameter header offsets (all four codecs). */
#define AVD_T6040_FP_PIO0		0x000
#define AVD_T6040_FP_CODEC		0x004
#define AVD_T6040_FP_FRAME_NUM		0x010
#define AVD_T6040_FP_FLAG0		0x018
#define AVD_T6040_FP_FLAG1		0x019

/* ---------------- HEVC (selector 0, footprint 0x66a54) ---------------- */
#define AVD_T6040_HEVC_NUM_SLICES	0x01a	/* u16 (<= 600) */
#define AVD_T6040_HEVC_NUM_WORKS	0x01c	/* u16[4] */
#define AVD_T6040_HEVC_WORK_OFF		0x024	/* u32[4] */
#define AVD_T6040_HEVC_DIM_OFF		0x034	/* DMEM 0x0109712c */
#define AVD_T6040_HEVC_HDR_OFF		0x058	/* DMEM 0x01097150 */
#define AVD_T6040_HEVC_BUFS_OFF		0x0a8	/* DMEM 0x010971a0 */
#define AVD_T6040_HEVC_TILE_DIMS_OFF	0x314	/* DMEM 0x0109740c */
#define AVD_T6040_HEVC_FLAGS_OFF	0x374
#define AVD_T6040_HEVC_SCL0_OFF		0x378
#define AVD_T6040_HEVC_SCL1_OFF		0x75c
#define AVD_T6040_HEVC_AUX0_OFF		0xb40
#define AVD_T6040_HEVC_AUX1_OFF		0xbbc
#define AVD_T6040_HEVC_SLICES_OFF	0xbd4
#define AVD_T6040_HEVC_SLICE_STRIDE	0x170
#define AVD_T6040_HEVC_MAX_SLICES	600
#define AVD_T6040_HEVC_WORKS_OFF	0x36a54
#define AVD_T6040_HEVC_WORK_STRIDE	0x30
#define AVD_T6040_HEVC_MAX_WORKS	4096
#define AVD_T6040_HEVC_END		0x66a54
#define AVD_T6040_HEVC_MAX_REFS		8
#define AVD_T6040_HEVC_MAX_WEIGHTS	24
#define AVD_T6040_HEVC_DMEM_DIM		0x0109712cU
#define AVD_T6040_HEVC_DMEM_HDR		0x01097150U
#define AVD_T6040_HEVC_DMEM_BUFS	0x010971a0U
#define AVD_T6040_HEVC_DMEM_TILES	0x0109740cU
#define AVD_T6040_HEVC_DMEM_EXTRA	0x01097468U

/* ---------------- H.264 (selector 1, footprint 0x0b8950) ---------------- */
#define AVD_T6040_H264_NUM_SLICES	0x01a	/* u16 (<= 600) */
#define AVD_T6040_H264_NUM_WORKS	0x01c	/* u16[2] (slot 1 must be 0) */
#define AVD_T6040_H264_WORK_OFF		0x020	/* u32[2] (slot 1 must be 0) */
#define AVD_T6040_H264_DIM_OFF		0x028	/* DMEM 0x01097120 */
#define AVD_T6040_H264_HDR_OFF		0x034	/* DMEM 0x0109712c */
#define AVD_T6040_H264_BUFS_OFF		0x05c	/* DMEM 0x01097154 */
#define AVD_T6040_H264_FLAGS_OFF	0x450
#define AVD_T6040_H264_SCL0_OFF		0x454
#define AVD_T6040_H264_SCL1_OFF		0x638
#define AVD_T6040_H264_AUX0_OFF		0x81c
#define AVD_T6040_H264_AUX1_OFF		0x898
#define AVD_T6040_H264_SLICES_OFF	0x8b0
#define AVD_T6040_H264_SLICE_STRIDE	0x3bc
#define AVD_T6040_H264_MAX_SLICES	600
#define AVD_T6040_H264_WORKS_OFF	0x8c950
#define AVD_T6040_H264_WORK_STRIDE	0x2c
#define AVD_T6040_H264_MAX_WORKS	4096
#define AVD_T6040_H264_END		0x0b8950
#define AVD_T6040_H264_MAX_REFS		16
#define AVD_T6040_H264_MAX_WEIGHTS	96
#define AVD_T6040_H264_DMEM_DIM		0x01097120U
#define AVD_T6040_H264_DMEM_HDR		0x0109712cU
#define AVD_T6040_H264_DMEM_BUFS	0x01097154U
#define AVD_T6040_H264_DMEM_AUX0	0x010974e8U
#define AVD_T6040_H264_DMEM_AUX1	0x01097544U

/* ---------------- VP9 (selector 2, footprint 0x24fa4) ---------------- */
#define AVD_T6040_VP9_NUM_WORKS		0x01a	/* u16[2] (slot 1 must be 0) */
#define AVD_T6040_VP9_WORK_OFF		0x020	/* u32[2] (slot 1 must be 0) */
#define AVD_T6040_VP9_DIM_OFF		0x028	/* DMEM 0x01097120 */
#define AVD_T6040_VP9_HDR_OFF		0x030	/* DMEM 0x01097128 */
#define AVD_T6040_VP9_BUFS_OFF		0x0a8	/* DMEM 0x010971a0 */
#define AVD_T6040_VP9_TILE_INFO_OFF	0x278	/* DMEM 0x01097370 */
#define AVD_T6040_VP9_FLAGS_OFF		0x30c
#define AVD_T6040_VP9_AUX0_OFF		0x310
#define AVD_T6040_VP9_AUX1_OFF		0x38c
#define AVD_T6040_VP9_TILES_OFF		0x3a4
#define AVD_T6040_VP9_TILE_STRIDE	0x0c
#define AVD_T6040_VP9_MAX_TILES		256
#define AVD_T6040_VP9_WORKS_OFF		0xfa4
#define AVD_T6040_VP9_WORK_STRIDE	0x24
#define AVD_T6040_VP9_MAX_WORKS		4096
#define AVD_T6040_VP9_END		0x24fa4
#define AVD_T6040_VP9_DMEM_DIM		0x01097120U
#define AVD_T6040_VP9_DMEM_HDR		0x01097128U
#define AVD_T6040_VP9_DMEM_BUFS		0x010971a0U
#define AVD_T6040_VP9_DMEM_TILES	0x01097370U
#define AVD_T6040_VP9_DMEM_EXTRA	0x01097400U

/* ---------------- AV1 (selector 3, footprint 0x30654) ---------------- */
#define AVD_T6040_AV1_NUM_WORKS		0x01a	/* u16[3] */
#define AVD_T6040_AV1_WORK_OFF		0x020	/* u32[3] */
#define AVD_T6040_AV1_DIM_OFF		0x02c	/* DMEM 0x01097124 */
#define AVD_T6040_AV1_HDR_OFF		0x034	/* DMEM 0x0109712c */
#define AVD_T6040_AV1_BUFS_OFF		0x1d4	/* DMEM 0x010972cc */
#define AVD_T6040_AV1_TILE_INFO_OFF	0x460	/* DMEM 0x01097558 */
#define AVD_T6040_AV1_CTX_UPD_TILE_OFF	0x568	/* tile_info + 0x108 */
#define AVD_T6040_AV1_FLAGS_OFF		0x570
#define AVD_T6040_AV1_EXTRA_OFF		0x574
#define AVD_T6040_AV1_AUX0_OFF		0x578
#define AVD_T6040_AV1_AUX1_OFF		0x5f4
#define AVD_T6040_AV1_TILES_OFF		0x60c
#define AVD_T6040_AV1_TILE_STRIDE	0x0c
#define AVD_T6040_AV1_MAX_TILES		4096
#define AVD_T6040_AV1_WORKS_OFF		0xc60c
#define AVD_T6040_AV1_WORK_STRIDE	0x24
#define AVD_T6040_AV1_MAX_WORKS		4098
#define AVD_T6040_AV1_END		0x30654
#define AVD_T6040_AV1_DMEM_DIM		0x01097124U
#define AVD_T6040_AV1_DMEM_HDR		0x0109712cU
#define AVD_T6040_AV1_DMEM_BUFS		0x010972ccU
#define AVD_T6040_AV1_DMEM_TILES	0x01097558U
#define AVD_T6040_AV1_DMEM_EXTRA	0x01097664U

static inline void avd_t6040_put_le16(u8 *base, size_t off, u16 val)
{
	base[off] = val & 0xffU;
	base[off + 1] = (val >> 8) & 0xffU;
}

static inline void avd_t6040_put_le32(u8 *base, size_t off, u32 val)
{
	base[off] = val & 0xffU;
	base[off + 1] = (val >> 8) & 0xffU;
	base[off + 2] = (val >> 16) & 0xffU;
	base[off + 3] = (val >> 24) & 0xffU;
}

static inline u16 avd_t6040_get_le16(const u8 *base, size_t off)
{
	return (u16)base[off] | ((u16)base[off + 1] << 8);
}

static inline u32 avd_t6040_get_le32(const u8 *base, size_t off)
{
	return (u32)base[off] | ((u32)base[off + 1] << 8) |
	       ((u32)base[off + 2] << 16) | ((u32)base[off + 3] << 24);
}

static inline void avd_t6040_put_iova_split(u8 *base, size_t lo_off,
					    size_t hi_off, u64 addr)
{
	avd_t6040_put_le32(base, lo_off, (u32)addr);
	avd_t6040_put_le32(base, hi_off, (u32)(addr >> 32));
}

static inline void avd_t6040_put_iova_pair(u8 *base, size_t off, u64 addr)
{
	avd_t6040_put_le32(base, off, (u32)addr);
	avd_t6040_put_le32(base, off + 4, (u32)(addr >> 32));
}

static inline u32 avd_t6040_hi10(u64 addr)
{
	return (u32)((addr >> 32) & 0x3ffU);
}

static inline u32 avd_t6040_pio_hdr(u32 dmem_addr, u32 payload_bytes)
{
	return (dmem_addr & 0x3fffcU) | (payload_bytes << 16) | 1U;
}

static inline u32 avd_t6040_dmem_slot(u32 work_seq)
{
	return AVD_T6040_PIODMA_SLOT_BASE +
	       work_seq * AVD_T6040_DMEM_WORK_STRIDE;
}

/*
 * Default 40-word DMEM DMA configuration table written to 0x01097058 at M3
 * boot (four 10-word groups covering HEVC, H.264, VP9 and AV1).
 */
static inline void avd_t6040_fill_dma_config(u32 cfg[AVD_T6040_DMEM_DMA_CFG_WORDS],
					     u8 dma_byte)
{
	u32 base = (u32)dma_byte | ((u32)dma_byte << 16);
	u32 hi = base | 0x04000000U;
	unsigned int g;

	for (g = 0; g < 4; g++) {
		u32 *p = &cfg[g * 10];

		p[0] = hi;
		p[1] = base;
		p[2] = hi;
		p[3] = hi;
		p[4] = hi;
		p[5] = 0x00070007U;
		p[6] = 0x00070007U;
		p[7] = 0x00070007U;
		p[8] = 0x00070007U;
		p[9] = 0x00070007U;
	}
}

static inline bool avd_t6040_iova_valid(u64 fp_iova, size_t len)
{
	if (!fp_iova || len > AVD_T6040_FP_SIZE)
		return false;
	return (fp_iova <= AVD_T6040_IOVA_MASK) &&
	       (AVD_T6040_IOVA_MASK - fp_iova >= (u64)len - 1ULL);
}

static inline void avd_t6040_set_cmd_fp_iova(u32 cmd[24], u64 fp_iova)
{
	cmd[1] = (cmd[1] & 0x003fffffU) | (avd_t6040_hi10(fp_iova) << 22);
	cmd[2] = (u32)fp_iova;
}

static inline int avd_t6040_validate_vp9(const u8 *fp, size_t fp_size)
{
	u32 cols, rows, works0, works1, off0, off1, end;

	if (fp_size < AVD_T6040_VP9_END)
		return -EINVAL;
	cols = avd_t6040_get_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF);
	rows = avd_t6040_get_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF + 2);
	if (!cols || !rows || cols * rows > AVD_T6040_VP9_MAX_TILES)
		return -EINVAL;
	works0 = avd_t6040_get_le16(fp, AVD_T6040_VP9_NUM_WORKS);
	works1 = avd_t6040_get_le16(fp, AVD_T6040_VP9_NUM_WORKS + 2);
	off0 = avd_t6040_get_le32(fp, AVD_T6040_VP9_WORK_OFF);
	off1 = avd_t6040_get_le32(fp, AVD_T6040_VP9_WORK_OFF + 4);
	if (!works0 || works0 > AVD_T6040_VP9_MAX_WORKS || works1 || off1)
		return -EINVAL;
	if (off0 < AVD_T6040_VP9_WORKS_OFF)
		return -EINVAL;
	end = off0 + works0 * AVD_T6040_VP9_WORK_STRIDE;
	if (end < off0 || end > AVD_T6040_VP9_END)
		return -EINVAL;
	return 0;
}

static inline int avd_t6040_pack_vp9_cmd(u8 *fp, size_t fp_size, u64 fp_iova,
					 u32 work_seq, u32 cmd[24])
{
	u32 slot, slot_off, cols, rows, tiles, works, work_off, flags, i;
	u32 tile_hdr, work_hdr;
	u64 work_iova, tile_iova, aux0_iova, aux1_iova;
	int ret;

	if (work_seq >= AVD_T6040_WORK_SEQ_MOD ||
	    !avd_t6040_iova_valid(fp_iova, AVD_T6040_VP9_END))
		return -EINVAL;
	ret = avd_t6040_validate_vp9(fp, fp_size);
	if (ret)
		return ret;

	slot = avd_t6040_dmem_slot(work_seq);
	slot_off = work_seq * AVD_T6040_DMEM_WORK_STRIDE;
	cols = avd_t6040_get_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF);
	rows = avd_t6040_get_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF + 2);
	tiles = cols * rows;
	works = avd_t6040_get_le16(fp, AVD_T6040_VP9_NUM_WORKS);
	work_off = avd_t6040_get_le32(fp, AVD_T6040_VP9_WORK_OFF);

	/* Patch work_seq-dependent PIO headers. */
	avd_t6040_put_le32(fp, AVD_T6040_FP_PIO0,
			   avd_t6040_pio_hdr(slot, 0x308));
	avd_t6040_put_le32(fp, AVD_T6040_VP9_AUX0_OFF, AVD_T6040_PIO_AUX0_HDR);
	avd_t6040_put_le32(fp, AVD_T6040_VP9_AUX1_OFF, AVD_T6040_PIO_AUX1_HDR);
	tile_hdr = avd_t6040_pio_hdr(slot + 0x310U, 0x04);
	for (i = 0; i < tiles; i++)
		avd_t6040_put_le32(fp, AVD_T6040_VP9_TILES_OFF +
				   i * AVD_T6040_VP9_TILE_STRIDE, tile_hdr);
	work_hdr = avd_t6040_pio_hdr(slot + 0x328U, 0x1c);
	for (i = 0; i < works; i++)
		avd_t6040_put_le32(fp, work_off + i * AVD_T6040_VP9_WORK_STRIDE,
				   work_hdr);

	flags = avd_t6040_get_le32(fp, AVD_T6040_VP9_FLAGS_OFF);
	work_iova = fp_iova + work_off;
	tile_iova = fp_iova + AVD_T6040_VP9_TILES_OFF;
	aux0_iova = fp_iova + AVD_T6040_VP9_AUX0_OFF;
	aux1_iova = fp_iova + AVD_T6040_VP9_AUX1_OFF;

	avd_t6040_set_cmd_fp_iova(cmd, fp_iova);
	cmd[4] = (fp[AVD_T6040_FP_FLAG0] & 1U) |
		 ((fp[AVD_T6040_FP_FLAG1] & 1U) << 1) |
		 ((flags & 0x1fU) << 2);
	cmd[5] = AVD_T6040_VP9_DMEM_DIM + slot_off;
	cmd[6] = AVD_T6040_VP9_DMEM_HDR + slot_off;
	cmd[7] = works;
	cmd[8] = (u32)work_iova;
	cmd[9] = AVD_T6040_VP9_DMEM_BUFS + slot_off;
	cmd[10] = AVD_T6040_VP9_DMEM_TILES + slot_off;
	cmd[11] = AVD_T6040_VP9_DMEM_EXTRA + slot_off;
	cmd[12] = (u32)tile_iova;
	cmd[13] = (u32)aux0_iova;
	cmd[14] = (u32)aux1_iova;
	cmd[15] = avd_t6040_hi10(work_iova) << 20;
	cmd[16] = 0;
	cmd[17] = avd_t6040_hi10(tile_iova) |
		  (avd_t6040_hi10(aux0_iova) << 10) |
		  (avd_t6040_hi10(aux1_iova) << 20);
	for (i = 18; i < 24; i++)
		cmd[i] = 0;
	return 0;
}

static inline int avd_t6040_validate_h264(const u8 *fp, size_t fp_size)
{
	u32 slices, works0, works1, off0, off1, end;

	if (fp_size < AVD_T6040_H264_END)
		return -EINVAL;
	slices = avd_t6040_get_le16(fp, AVD_T6040_H264_NUM_SLICES);
	if (!slices || slices > AVD_T6040_H264_MAX_SLICES)
		return -EINVAL;
	works0 = avd_t6040_get_le16(fp, AVD_T6040_H264_NUM_WORKS);
	works1 = avd_t6040_get_le16(fp, AVD_T6040_H264_NUM_WORKS + 2);
	off0 = avd_t6040_get_le32(fp, AVD_T6040_H264_WORK_OFF);
	off1 = avd_t6040_get_le32(fp, AVD_T6040_H264_WORK_OFF + 4);
	if (!works0 || works0 > AVD_T6040_H264_MAX_WORKS || works1 || off1)
		return -EINVAL;
	if (off0 < AVD_T6040_H264_WORKS_OFF)
		return -EINVAL;
	end = off0 + works0 * AVD_T6040_H264_WORK_STRIDE;
	if (end < off0 || end > AVD_T6040_H264_END)
		return -EINVAL;
	return 0;
}

static inline int avd_t6040_pack_h264_cmd(u8 *fp, size_t fp_size, u64 fp_iova,
					  u32 work_seq, u32 cmd[24])
{
	u32 slot, slot_off, slices, works, work_off, flags, i;
	u32 slice_hdr, work_hdr;
	u64 scl0_iova, scl1_iova, slice_iova, work_iova, aux0_iova, aux1_iova;
	int ret;

	if (work_seq >= AVD_T6040_WORK_SEQ_MOD ||
	    !avd_t6040_iova_valid(fp_iova, AVD_T6040_H264_END))
		return -EINVAL;
	ret = avd_t6040_validate_h264(fp, fp_size);
	if (ret)
		return ret;

	slot = avd_t6040_dmem_slot(work_seq);
	slot_off = work_seq * AVD_T6040_DMEM_WORK_STRIDE;
	slices = avd_t6040_get_le16(fp, AVD_T6040_H264_NUM_SLICES);
	works = avd_t6040_get_le16(fp, AVD_T6040_H264_NUM_WORKS);
	work_off = avd_t6040_get_le32(fp, AVD_T6040_H264_WORK_OFF);

	avd_t6040_put_le32(fp, AVD_T6040_FP_PIO0,
			   avd_t6040_pio_hdr(slot, 0x44c));
	avd_t6040_put_le32(fp, AVD_T6040_H264_SCL0_OFF,
			   AVD_T6040_PIO_H264_SCL_HDR);
	avd_t6040_put_le32(fp, AVD_T6040_H264_SCL1_OFF,
			   AVD_T6040_PIO_H264_SCL_HDR);
	avd_t6040_put_le32(fp, AVD_T6040_H264_AUX0_OFF, AVD_T6040_PIO_AUX0_HDR);
	avd_t6040_put_le32(fp, AVD_T6040_H264_AUX1_OFF, AVD_T6040_PIO_AUX1_HDR);
	slice_hdr = avd_t6040_pio_hdr(slot + 0x454U, 0x3b4);
	for (i = 0; i < slices; i++)
		avd_t6040_put_le32(fp, AVD_T6040_H264_SLICES_OFF +
				   i * AVD_T6040_H264_SLICE_STRIDE, slice_hdr);
	work_hdr = avd_t6040_pio_hdr(slot + 0x1700U, 0x24);
	for (i = 0; i < works; i++)
		avd_t6040_put_le32(fp, work_off +
				   i * AVD_T6040_H264_WORK_STRIDE, work_hdr);

	flags = avd_t6040_get_le32(fp, AVD_T6040_H264_FLAGS_OFF);
	scl0_iova = fp_iova + AVD_T6040_H264_SCL0_OFF;
	scl1_iova = fp_iova + AVD_T6040_H264_SCL1_OFF;
	slice_iova = fp_iova + AVD_T6040_H264_SLICES_OFF;
	work_iova = fp_iova + work_off;
	aux0_iova = fp_iova + AVD_T6040_H264_AUX0_OFF;
	aux1_iova = fp_iova + AVD_T6040_H264_AUX1_OFF;

	avd_t6040_set_cmd_fp_iova(cmd, fp_iova);
	cmd[4] = (fp[AVD_T6040_FP_FLAG0] & 1U) |
		 ((fp[AVD_T6040_FP_FLAG1] & 1U) << 1) |
		 ((flags & 0x1fU) << 2) | (slices << 16);
	cmd[5] = works;
	cmd[6] = 0;
	cmd[7] = AVD_T6040_H264_DMEM_DIM + slot_off;
	cmd[8] = (u32)scl0_iova;
	cmd[9] = AVD_T6040_H264_DMEM_HDR + slot_off;
	cmd[10] = (u32)scl1_iova;
	cmd[11] = (u32)slice_iova;
	cmd[12] = (u32)work_iova;
	cmd[13] = 0;
	cmd[14] = AVD_T6040_H264_DMEM_BUFS + slot_off;
	cmd[15] = AVD_T6040_H264_DMEM_AUX0 + slot_off;
	cmd[16] = AVD_T6040_H264_DMEM_AUX1 + slot_off;
	cmd[17] = (u32)aux0_iova;
	cmd[18] = (u32)aux1_iova;
	cmd[19] = avd_t6040_hi10(scl0_iova) << 10;
	cmd[20] = avd_t6040_hi10(scl1_iova) |
		  (avd_t6040_hi10(slice_iova) << 10) |
		  (avd_t6040_hi10(work_iova) << 20);
	cmd[21] = 0;
	cmd[22] = avd_t6040_hi10(aux0_iova) |
		  (avd_t6040_hi10(aux1_iova) << 10);
	cmd[23] = 0;
	return 0;
}

static inline int avd_t6040_validate_hevc(const u8 *fp, size_t fp_size)
{
	u32 slices, vp_cnt = 0, first_vp = 4, max_per_vp, i;

	if (fp_size < AVD_T6040_HEVC_END)
		return -EINVAL;
	slices = avd_t6040_get_le16(fp, AVD_T6040_HEVC_NUM_SLICES);
	if (!slices || slices > AVD_T6040_HEVC_MAX_SLICES)
		return -EINVAL;

	for (i = 0; i < 4; i++) {
		u32 w = avd_t6040_get_le16(fp, AVD_T6040_HEVC_NUM_WORKS + i * 2);
		u32 off = avd_t6040_get_le32(fp, AVD_T6040_HEVC_WORK_OFF + i * 4);
		u32 end;

		if (w > AVD_T6040_HEVC_MAX_WORKS)
			return -EINVAL;
		if (w) {
			if (off < AVD_T6040_HEVC_WORKS_OFF)
				return -EINVAL;
			end = off + w * AVD_T6040_HEVC_WORK_STRIDE;
			if (end < off || end > AVD_T6040_HEVC_END)
				return -EINVAL;
			if (first_vp == 4)
				first_vp = i;
			vp_cnt++;
		}
	}
	if (!vp_cnt || first_vp + vp_cnt > 4)
		return -EINVAL;
	max_per_vp = AVD_T6040_HEVC_MAX_WORKS / vp_cnt;
	for (i = first_vp; i < first_vp + vp_cnt; i++) {
		u32 w = avd_t6040_get_le16(fp, AVD_T6040_HEVC_NUM_WORKS + i * 2);

		if (w > max_per_vp)
			return -EINVAL;
	}
	if (vp_cnt >= 2) {
		u32 o0 = avd_t6040_get_le32(fp, AVD_T6040_HEVC_WORK_OFF +
					    first_vp * 4);
		u32 o1 = avd_t6040_get_le32(fp, AVD_T6040_HEVC_WORK_OFF +
					    (first_vp + 1) * 4);

		if (o1 < o0)
			return -EINVAL;
	}
	return 0;
}

static inline int avd_t6040_pack_hevc_cmd(u8 *fp, size_t fp_size, u64 fp_iova,
					  u32 work_seq, u32 cmd[24])
{
	u32 slot, slot_off, slices, flags, vp_cnt = 0, first_vp = 4;
	u32 wcnt[4], woff[4], work_stride = 0, slice_hdr, work_hdr, i, j;
	u64 scl0_iova, scl1_iova, slice_iova, work_iova, aux0_iova, aux1_iova;
	int ret;

	if (work_seq >= AVD_T6040_WORK_SEQ_MOD ||
	    !avd_t6040_iova_valid(fp_iova, AVD_T6040_HEVC_END))
		return -EINVAL;
	ret = avd_t6040_validate_hevc(fp, fp_size);
	if (ret)
		return ret;

	slot = avd_t6040_dmem_slot(work_seq);
	slot_off = work_seq * AVD_T6040_DMEM_WORK_STRIDE;
	slices = avd_t6040_get_le16(fp, AVD_T6040_HEVC_NUM_SLICES);
	for (i = 0; i < 4; i++) {
		wcnt[i] = avd_t6040_get_le16(fp, AVD_T6040_HEVC_NUM_WORKS + i * 2);
		woff[i] = avd_t6040_get_le32(fp, AVD_T6040_HEVC_WORK_OFF + i * 4);
		if (wcnt[i]) {
			if (first_vp == 4)
				first_vp = i;
			vp_cnt++;
		}
	}
	if (vp_cnt >= 2)
		work_stride = woff[first_vp + 1] - woff[first_vp];

	avd_t6040_put_le32(fp, AVD_T6040_FP_PIO0,
			   avd_t6040_pio_hdr(slot, 0x370));
	avd_t6040_put_le32(fp, AVD_T6040_HEVC_SCL0_OFF,
			   AVD_T6040_PIO_HEVC_SCL_HDR);
	avd_t6040_put_le32(fp, AVD_T6040_HEVC_SCL1_OFF,
			   AVD_T6040_PIO_HEVC_SCL_HDR);
	avd_t6040_put_le32(fp, AVD_T6040_HEVC_AUX0_OFF, AVD_T6040_PIO_AUX0_HDR);
	avd_t6040_put_le32(fp, AVD_T6040_HEVC_AUX1_OFF, AVD_T6040_PIO_AUX1_HDR);
	slice_hdr = avd_t6040_pio_hdr(slot + 0x378U, 0x168);
	for (i = 0; i < slices; i++)
		avd_t6040_put_le32(fp, AVD_T6040_HEVC_SLICES_OFF +
				   i * AVD_T6040_HEVC_SLICE_STRIDE, slice_hdr);
	work_hdr = avd_t6040_pio_hdr(slot + 0xaa8U, 0x28);
	for (i = 0; i < 4; i++)
		for (j = 0; j < wcnt[i]; j++)
			avd_t6040_put_le32(fp, woff[i] +
					   j * AVD_T6040_HEVC_WORK_STRIDE,
					   work_hdr);

	flags = avd_t6040_get_le32(fp, AVD_T6040_HEVC_FLAGS_OFF);
	scl0_iova = fp_iova + AVD_T6040_HEVC_SCL0_OFF;
	scl1_iova = fp_iova + AVD_T6040_HEVC_SCL1_OFF;
	slice_iova = fp_iova + AVD_T6040_HEVC_SLICES_OFF;
	work_iova = fp_iova + woff[first_vp];
	aux0_iova = fp_iova + AVD_T6040_HEVC_AUX0_OFF;
	aux1_iova = fp_iova + AVD_T6040_HEVC_AUX1_OFF;

	avd_t6040_set_cmd_fp_iova(cmd, fp_iova);
	cmd[4] = (fp[AVD_T6040_FP_FLAG0] & 1U) |
		 ((fp[AVD_T6040_FP_FLAG1] & 1U) << 1) |
		 ((flags & 0x1fU) << 2) | (slices << 16);
	cmd[5] = wcnt[0] | (wcnt[1] << 16);
	cmd[6] = wcnt[2] | (wcnt[3] << 16);
	cmd[7] = AVD_T6040_HEVC_DMEM_DIM + slot_off;
	cmd[8] = (u32)scl0_iova;
	cmd[9] = AVD_T6040_HEVC_DMEM_HDR + slot_off;
	cmd[10] = (u32)scl1_iova;
	cmd[11] = (u32)slice_iova;
	cmd[12] = (u32)work_iova;
	cmd[13] = work_stride;
	cmd[14] = AVD_T6040_HEVC_DMEM_BUFS + slot_off;
	cmd[15] = AVD_T6040_HEVC_DMEM_TILES + slot_off;
	cmd[16] = AVD_T6040_HEVC_DMEM_EXTRA + slot_off;
	cmd[17] = (u32)aux0_iova;
	cmd[18] = (u32)aux1_iova;
	cmd[19] = avd_t6040_hi10(scl0_iova) << 10;
	cmd[20] = avd_t6040_hi10(scl1_iova) |
		  (avd_t6040_hi10(slice_iova) << 10) |
		  (avd_t6040_hi10(work_iova) << 20);
	cmd[21] = 0;
	cmd[22] = avd_t6040_hi10(aux0_iova) |
		  (avd_t6040_hi10(aux1_iova) << 10);
	cmd[23] = 0;
	return 0;
}

static inline int avd_t6040_validate_av1(const u8 *fp, size_t fp_size)
{
	u32 cols, rows, vp_cnt = 0, first_vp = 3, max_per_vp, i;

	if (fp_size < AVD_T6040_AV1_END)
		return -EINVAL;
	cols = avd_t6040_get_le16(fp, AVD_T6040_AV1_TILE_INFO_OFF);
	rows = avd_t6040_get_le16(fp, AVD_T6040_AV1_TILE_INFO_OFF + 2);
	if (!cols || !rows || cols * rows > AVD_T6040_AV1_MAX_TILES)
		return -EINVAL;

	for (i = 0; i < 3; i++) {
		u32 w = avd_t6040_get_le16(fp, AVD_T6040_AV1_NUM_WORKS + i * 2);
		u32 off = avd_t6040_get_le32(fp, AVD_T6040_AV1_WORK_OFF + i * 4);
		u32 end;

		if (w > AVD_T6040_AV1_MAX_WORKS)
			return -EINVAL;
		if (w) {
			if (off < AVD_T6040_AV1_WORKS_OFF)
				return -EINVAL;
			end = off + w * AVD_T6040_AV1_WORK_STRIDE;
			if (end < off || end > AVD_T6040_AV1_END)
				return -EINVAL;
			if (first_vp == 3)
				first_vp = i;
			vp_cnt++;
		}
	}
	if (!vp_cnt || first_vp + vp_cnt > 3)
		return -EINVAL;
	max_per_vp = AVD_T6040_AV1_MAX_WORKS / vp_cnt;
	for (i = first_vp; i < first_vp + vp_cnt; i++) {
		u32 w = avd_t6040_get_le16(fp, AVD_T6040_AV1_NUM_WORKS + i * 2);

		if (w > max_per_vp)
			return -EINVAL;
	}
	if (vp_cnt >= 2) {
		u32 o0 = avd_t6040_get_le32(fp, AVD_T6040_AV1_WORK_OFF +
					    first_vp * 4);
		u32 o1 = avd_t6040_get_le32(fp, AVD_T6040_AV1_WORK_OFF +
					    (first_vp + 1) * 4);

		if (o1 < o0)
			return -EINVAL;
	}
	return 0;
}

static inline int avd_t6040_pack_av1_cmd(u8 *fp, size_t fp_size, u64 fp_iova,
					 u32 work_seq, u32 cmd[24])
{
	u32 slot, slot_off, cols, rows, tiles, flags, vp_cnt = 0, first_vp = 3;
	u32 wcnt[3], woff[3], work_stride = 0, tile_hdr, work_hdr, i, j;
	u64 work_iova, tile_iova, aux0_iova, aux1_iova;
	int ret;

	if (work_seq >= AVD_T6040_WORK_SEQ_MOD ||
	    !avd_t6040_iova_valid(fp_iova, AVD_T6040_AV1_END))
		return -EINVAL;
	ret = avd_t6040_validate_av1(fp, fp_size);
	if (ret)
		return ret;

	slot = avd_t6040_dmem_slot(work_seq);
	slot_off = work_seq * AVD_T6040_DMEM_WORK_STRIDE;
	cols = avd_t6040_get_le16(fp, AVD_T6040_AV1_TILE_INFO_OFF);
	rows = avd_t6040_get_le16(fp, AVD_T6040_AV1_TILE_INFO_OFF + 2);
	tiles = cols * rows;
	for (i = 0; i < 3; i++) {
		wcnt[i] = avd_t6040_get_le16(fp, AVD_T6040_AV1_NUM_WORKS + i * 2);
		woff[i] = avd_t6040_get_le32(fp, AVD_T6040_AV1_WORK_OFF + i * 4);
		if (wcnt[i]) {
			if (first_vp == 3)
				first_vp = i;
			vp_cnt++;
		}
	}
	if (vp_cnt >= 2)
		work_stride = woff[first_vp + 1] - woff[first_vp];

	avd_t6040_put_le32(fp, AVD_T6040_FP_PIO0,
			   avd_t6040_pio_hdr(slot, 0x570));
	avd_t6040_put_le32(fp, AVD_T6040_AV1_AUX0_OFF, AVD_T6040_PIO_AUX0_HDR);
	avd_t6040_put_le32(fp, AVD_T6040_AV1_AUX1_OFF, AVD_T6040_PIO_AUX1_HDR);
	tile_hdr = avd_t6040_pio_hdr(slot + 0x578U, 0x04);
	for (i = 0; i < tiles; i++)
		avd_t6040_put_le32(fp, AVD_T6040_AV1_TILES_OFF +
				   i * AVD_T6040_AV1_TILE_STRIDE, tile_hdr);
	work_hdr = avd_t6040_pio_hdr(slot + 0x5a8U, 0x1c);
	for (i = 0; i < 3; i++)
		for (j = 0; j < wcnt[i]; j++)
			avd_t6040_put_le32(fp, woff[i] +
					   j * AVD_T6040_AV1_WORK_STRIDE,
					   work_hdr);

	flags = avd_t6040_get_le32(fp, AVD_T6040_AV1_FLAGS_OFF);
	work_iova = fp_iova + woff[first_vp];
	tile_iova = fp_iova + AVD_T6040_AV1_TILES_OFF;
	aux0_iova = fp_iova + AVD_T6040_AV1_AUX0_OFF;
	aux1_iova = fp_iova + AVD_T6040_AV1_AUX1_OFF;

	avd_t6040_set_cmd_fp_iova(cmd, fp_iova);
	cmd[4] = (fp[AVD_T6040_FP_FLAG0] & 1U) |
		 ((fp[AVD_T6040_FP_FLAG1] & 1U) << 1) |
		 ((flags & 0xffffU) << 2);
	cmd[5] = wcnt[0] | (wcnt[1] << 16);
	cmd[6] = wcnt[2];
	cmd[7] = AVD_T6040_AV1_DMEM_DIM + slot_off;
	cmd[8] = 0;
	cmd[9] = AVD_T6040_AV1_DMEM_HDR + slot_off;
	cmd[10] = 0;
	cmd[11] = (u32)work_iova;
	cmd[12] = work_stride;
	cmd[13] = AVD_T6040_AV1_DMEM_BUFS + slot_off;
	cmd[14] = AVD_T6040_AV1_DMEM_TILES + slot_off;
	cmd[15] = AVD_T6040_AV1_DMEM_EXTRA + slot_off;
	cmd[16] = (u32)tile_iova;
	cmd[17] = (u32)aux0_iova;
	cmd[18] = (u32)aux1_iova;
	cmd[19] = 0;
	cmd[20] = avd_t6040_hi10(work_iova) << 10;
	cmd[21] = avd_t6040_hi10(tile_iova) << 20;
	cmd[22] = avd_t6040_hi10(aux0_iova) |
		  (avd_t6040_hi10(aux1_iova) << 10);
	cmd[23] = avd_t6040_get_le32(fp, AVD_T6040_AV1_EXTRA_OFF);
	return 0;
}

#endif /* AVD_APPLE_T6040_H_ */
