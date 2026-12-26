// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Exercise the production helpers with deterministic shuffled completions. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../avd-apple-protocol.h"
#include "../avd-apple-t6040.h"
#include "../avd-queue-internal.h"

static void test_t6040_dma_config(void)
{
	u32 cfg[AVD_T6040_DMEM_DMA_CFG_WORDS];
	unsigned int g;

	avd_t6040_fill_dma_config(cfg, 0x05);
	for (g = 0; g < 4; g++) {
		const u32 *p = &cfg[g * 10];

		assert(p[0] == 0x04050005U);
		assert(p[1] == 0x00050005U);
		assert(p[2] == 0x04050005U);
		assert(p[3] == 0x04050005U);
		assert(p[4] == 0x04050005U);
		assert(p[5] == 0x00070007U);
		assert(p[9] == 0x00070007U);
	}
}

static void test_t6040_vp9_packing(u8 *fp)
{
	u32 cmd[24];
	u32 seq;
	/* Force 32-bit wrap between fp_iova and work_off (0xfa4). */
	const u64 fp_iova = 0x00000001fffff800ULL;

	assert(AVD_T6040_VP9_END == 0x24fa4U);
	assert(AVD_T6040_VP9_WORKS_OFF == 0xfa4U);

	memset(fp, 0, AVD_T6040_FP_SIZE);
	avd_t6040_put_le32(fp, AVD_T6040_FP_CODEC, AVD_T6040_CODEC_VP9);
	avd_t6040_put_le16(fp, AVD_T6040_VP9_NUM_WORKS, 4);
	avd_t6040_put_le32(fp, AVD_T6040_VP9_WORK_OFF, AVD_T6040_VP9_WORKS_OFF);
	avd_t6040_put_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF, 2);
	avd_t6040_put_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF + 2, 2);
	fp[AVD_T6040_FP_FLAG0] = 1;
	fp[AVD_T6040_FP_FLAG1] = 0;
	avd_t6040_put_le32(fp, AVD_T6040_VP9_FLAGS_OFF, 0x15);

	for (seq = 0; seq < AVD_T6040_WORK_SEQ_MOD; seq++) {
		u32 slot = avd_t6040_dmem_slot(seq);
		u32 slot_off = seq * AVD_T6040_DMEM_WORK_STRIDE;
		u64 work_iova = fp_iova + AVD_T6040_VP9_WORKS_OFF;
		u64 tile_iova = fp_iova + AVD_T6040_VP9_TILES_OFF;
		u64 aux0_iova = fp_iova + AVD_T6040_VP9_AUX0_OFF;
		u64 aux1_iova = fp_iova + AVD_T6040_VP9_AUX1_OFF;

		memset(cmd, 0, sizeof(cmd));
		cmd[1] = seq << 16;
		assert(!avd_t6040_pack_vp9_cmd(fp, AVD_T6040_FP_SIZE, fp_iova, seq, cmd));
		assert(avd_t6040_get_le32(fp, AVD_T6040_FP_PIO0) ==
		       avd_t6040_pio_hdr(slot, 0x308));
		assert(avd_t6040_get_le32(fp, AVD_T6040_VP9_AUX0_OFF) ==
		       AVD_T6040_PIO_AUX0_HDR);
		assert(avd_t6040_get_le32(fp, AVD_T6040_VP9_AUX1_OFF) ==
		       AVD_T6040_PIO_AUX1_HDR);
		assert(avd_t6040_get_le32(fp, AVD_T6040_VP9_TILES_OFF +
					  3 * AVD_T6040_VP9_TILE_STRIDE) ==
		       avd_t6040_pio_hdr(slot + 0x310U, 0x04));
		assert(avd_t6040_get_le32(fp, AVD_T6040_VP9_WORKS_OFF +
					  3 * AVD_T6040_VP9_WORK_STRIDE) ==
		       avd_t6040_pio_hdr(slot + 0x328U, 0x1c));

		/* Verify 32-bit wrap carried into hi10(work_iova) = 2 while fp_iova hi10 = 1. */
		assert((cmd[1] >> 22) == 1U);
		assert(((cmd[1] >> 16) & 0x3fU) == seq);
		assert(cmd[2] == (u32)fp_iova);
		assert(cmd[4] == (1U | (0x15U << 2)));
		assert(cmd[5] == AVD_T6040_VP9_DMEM_DIM + slot_off);
		assert(cmd[6] == AVD_T6040_VP9_DMEM_HDR + slot_off);
		assert(cmd[7] == 4U);
		assert(cmd[8] == (u32)work_iova);
		assert(cmd[9] == AVD_T6040_VP9_DMEM_BUFS + slot_off);
		assert(cmd[10] == AVD_T6040_VP9_DMEM_TILES + slot_off);
		assert(cmd[11] == AVD_T6040_VP9_DMEM_EXTRA + slot_off);
		assert(cmd[12] == (u32)tile_iova);
		assert(cmd[13] == (u32)aux0_iova);
		assert(cmd[14] == (u32)aux1_iova);
		assert(cmd[15] == (2U << 20));
		assert(cmd[16] == 0U);
		assert(cmd[17] == (avd_t6040_hi10(tile_iova) |
				   (avd_t6040_hi10(aux0_iova) << 10) |
				   (avd_t6040_hi10(aux1_iova) << 20)));
	}

	/* Boundary rejections. */
	assert(avd_t6040_pack_vp9_cmd(fp, AVD_T6040_FP_SIZE, fp_iova, 6, cmd) == -EINVAL);
	assert(avd_t6040_pack_vp9_cmd(fp, AVD_T6040_FP_SIZE, 0, 0, cmd) == -EINVAL);
	assert(avd_t6040_pack_vp9_cmd(fp, AVD_T6040_FP_SIZE,
				      AVD_T6040_IOVA_MASK - 0x100, 0, cmd) == -EINVAL);
	assert(avd_t6040_pack_vp9_cmd(fp, AVD_T6040_VP9_END - 1, fp_iova, 0, cmd) == -EINVAL);

	avd_t6040_put_le16(fp, AVD_T6040_VP9_NUM_WORKS + 2, 1);
	assert(avd_t6040_validate_vp9(fp, AVD_T6040_FP_SIZE) == -EINVAL);
	avd_t6040_put_le16(fp, AVD_T6040_VP9_NUM_WORKS + 2, 0);

	avd_t6040_put_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF, 17);
	avd_t6040_put_le16(fp, AVD_T6040_VP9_TILE_INFO_OFF + 2, 16);
	assert(avd_t6040_validate_vp9(fp, AVD_T6040_FP_SIZE) == -EINVAL);
}

static void test_t6040_h264_packing(u8 *fp)
{
	u32 cmd[24];
	const u64 fp_iova = 0x00000003fff80000ULL;
	const u32 seq = 5;
	const u32 slot = avd_t6040_dmem_slot(seq);
	const u32 slot_off = seq * AVD_T6040_DMEM_WORK_STRIDE;
	u64 scl0_iova = fp_iova + AVD_T6040_H264_SCL0_OFF;
	u64 scl1_iova = fp_iova + AVD_T6040_H264_SCL1_OFF;
	u64 slice_iova = fp_iova + AVD_T6040_H264_SLICES_OFF;
	u64 work_iova = fp_iova + AVD_T6040_H264_WORKS_OFF;
	u64 aux0_iova = fp_iova + AVD_T6040_H264_AUX0_OFF;
	u64 aux1_iova = fp_iova + AVD_T6040_H264_AUX1_OFF;

	assert(AVD_T6040_H264_END == 0x0b8950U);
	assert(AVD_T6040_H264_SLICES_OFF +
	       AVD_T6040_H264_MAX_SLICES * AVD_T6040_H264_SLICE_STRIDE ==
	       AVD_T6040_H264_WORKS_OFF);
	assert(AVD_T6040_H264_WORKS_OFF +
	       AVD_T6040_H264_MAX_WORKS * AVD_T6040_H264_WORK_STRIDE ==
	       AVD_T6040_H264_END);

	memset(fp, 0, AVD_T6040_FP_SIZE);
	avd_t6040_put_le32(fp, AVD_T6040_FP_CODEC, AVD_T6040_CODEC_H264);
	fp[AVD_T6040_FP_FLAG0] = 1;
	avd_t6040_put_le16(fp, AVD_T6040_H264_NUM_SLICES, 3);
	avd_t6040_put_le16(fp, AVD_T6040_H264_NUM_WORKS, 3);
	avd_t6040_put_le32(fp, AVD_T6040_H264_WORK_OFF, AVD_T6040_H264_WORKS_OFF);

	memset(cmd, 0, sizeof(cmd));
	cmd[1] = seq << 16;
	assert(!avd_t6040_pack_h264_cmd(fp, AVD_T6040_FP_SIZE, fp_iova, seq, cmd));
	assert(avd_t6040_get_le32(fp, AVD_T6040_FP_PIO0) ==
	       avd_t6040_pio_hdr(slot, 0x44c));
	assert(avd_t6040_get_le32(fp, AVD_T6040_H264_SCL0_OFF) ==
	       AVD_T6040_PIO_H264_SCL_HDR);
	assert(avd_t6040_get_le32(fp, AVD_T6040_H264_SCL1_OFF) ==
	       AVD_T6040_PIO_H264_SCL_HDR);
	assert(avd_t6040_get_le32(fp, AVD_T6040_H264_SLICES_OFF +
				  2 * AVD_T6040_H264_SLICE_STRIDE) ==
	       avd_t6040_pio_hdr(slot + 0x454U, 0x3b4));
	assert(avd_t6040_get_le32(fp, AVD_T6040_H264_WORKS_OFF +
				  2 * AVD_T6040_H264_WORK_STRIDE) ==
	       avd_t6040_pio_hdr(slot + 0x1700U, 0x24));

	/* fp_iova + 0x8c950 crosses 4 GiB: hi10(fp_iova)=3, hi10(work_iova)=4. */
	assert((cmd[1] >> 22) == 3U);
	assert(cmd[4] == (1U | (3U << 16)));
	assert(cmd[5] == 3U && cmd[6] == 0U);
	assert(cmd[7] == AVD_T6040_H264_DMEM_DIM + slot_off);
	assert(cmd[8] == (u32)scl0_iova);
	assert(cmd[9] == AVD_T6040_H264_DMEM_HDR + slot_off);
	assert(cmd[10] == (u32)scl1_iova);
	assert(cmd[11] == (u32)slice_iova);
	assert(cmd[12] == (u32)work_iova);
	assert(cmd[14] == AVD_T6040_H264_DMEM_BUFS + slot_off);
	assert(cmd[15] == AVD_T6040_H264_DMEM_AUX0 + slot_off);
	assert(cmd[16] == AVD_T6040_H264_DMEM_AUX1 + slot_off);
	assert(cmd[17] == (u32)aux0_iova);
	assert(cmd[18] == (u32)aux1_iova);
	assert(cmd[19] == (avd_t6040_hi10(scl0_iova) << 10));
	assert(cmd[20] == (avd_t6040_hi10(scl1_iova) |
			   (avd_t6040_hi10(slice_iova) << 10) |
			   (4U << 20)));
	assert(cmd[22] == (avd_t6040_hi10(aux0_iova) |
			   (avd_t6040_hi10(aux1_iova) << 10)));

	avd_t6040_put_le16(fp, AVD_T6040_H264_NUM_SLICES, AVD_T6040_H264_MAX_SLICES + 1);
	assert(avd_t6040_validate_h264(fp, AVD_T6040_FP_SIZE) == -EINVAL);
	avd_t6040_put_le16(fp, AVD_T6040_H264_NUM_SLICES, 0);
	assert(avd_t6040_validate_h264(fp, AVD_T6040_FP_SIZE) == -EINVAL);
}

static void test_t6040_hevc_packing(u8 *fp)
{
	u32 cmd[24];
	const u64 fp_iova = 0x0000002010000000ULL;
	const u32 seq = 2;
	const u32 slot = avd_t6040_dmem_slot(seq);
	const u32 slot_off = seq * AVD_T6040_DMEM_WORK_STRIDE;
	const u32 vp1_off = AVD_T6040_HEVC_WORKS_OFF + 0x18000U;

	assert(AVD_T6040_HEVC_END == 0x66a54U);
	assert(AVD_T6040_HEVC_SLICES_OFF +
	       AVD_T6040_HEVC_MAX_SLICES * AVD_T6040_HEVC_SLICE_STRIDE ==
	       AVD_T6040_HEVC_WORKS_OFF);
	assert(AVD_T6040_HEVC_WORKS_OFF +
	       AVD_T6040_HEVC_MAX_WORKS * AVD_T6040_HEVC_WORK_STRIDE ==
	       AVD_T6040_HEVC_END);

	memset(fp, 0, AVD_T6040_FP_SIZE);
	avd_t6040_put_le32(fp, AVD_T6040_FP_CODEC, AVD_T6040_CODEC_HEVC);
	fp[AVD_T6040_FP_FLAG0] = 1;
	avd_t6040_put_le16(fp, AVD_T6040_HEVC_NUM_SLICES, 2);
	avd_t6040_put_le16(fp, AVD_T6040_HEVC_NUM_WORKS, 5);
	avd_t6040_put_le16(fp, AVD_T6040_HEVC_NUM_WORKS + 2, 4);
	avd_t6040_put_le32(fp, AVD_T6040_HEVC_WORK_OFF, AVD_T6040_HEVC_WORKS_OFF);
	avd_t6040_put_le32(fp, AVD_T6040_HEVC_WORK_OFF + 4, vp1_off);

	memset(cmd, 0, sizeof(cmd));
	cmd[1] = seq << 16;
	assert(!avd_t6040_pack_hevc_cmd(fp, AVD_T6040_FP_SIZE, fp_iova, seq, cmd));
	assert(avd_t6040_get_le32(fp, AVD_T6040_FP_PIO0) ==
	       avd_t6040_pio_hdr(slot, 0x370));
	assert(avd_t6040_get_le32(fp, AVD_T6040_HEVC_SCL0_OFF) ==
	       AVD_T6040_PIO_HEVC_SCL_HDR);
	assert(avd_t6040_get_le32(fp, AVD_T6040_HEVC_SCL1_OFF) ==
	       AVD_T6040_PIO_HEVC_SCL_HDR);
	assert(avd_t6040_get_le32(fp, AVD_T6040_HEVC_SLICES_OFF +
				  AVD_T6040_HEVC_SLICE_STRIDE) ==
	       avd_t6040_pio_hdr(slot + 0x378U, 0x168));
	assert(avd_t6040_get_le32(fp, vp1_off + 3 * AVD_T6040_HEVC_WORK_STRIDE) ==
	       avd_t6040_pio_hdr(slot + 0xaa8U, 0x28));
	assert(cmd[4] == (1U | (2U << 16)));
	assert(cmd[5] == (5U | (4U << 16)));
	assert(cmd[6] == 0U);
	assert(cmd[7] == AVD_T6040_HEVC_DMEM_DIM + slot_off);
	assert(cmd[9] == AVD_T6040_HEVC_DMEM_HDR + slot_off);
	assert(cmd[13] == 0x18000U);
	assert(cmd[14] == AVD_T6040_HEVC_DMEM_BUFS + slot_off);
	assert(cmd[15] == AVD_T6040_HEVC_DMEM_TILES + slot_off);
	assert(cmd[16] == AVD_T6040_HEVC_DMEM_EXTRA + slot_off);

	/* 2 active VPs cap each VP at 4096 / 2 = 2048 works. */
	avd_t6040_put_le16(fp, AVD_T6040_HEVC_NUM_WORKS, 2049);
	assert(avd_t6040_validate_hevc(fp, AVD_T6040_FP_SIZE) == -EINVAL);
	avd_t6040_put_le16(fp, AVD_T6040_HEVC_NUM_WORKS, 5);
	avd_t6040_put_le32(fp, AVD_T6040_HEVC_WORK_OFF + 4, AVD_T6040_HEVC_WORKS_OFF - 4);
	assert(avd_t6040_validate_hevc(fp, AVD_T6040_FP_SIZE) == -EINVAL);
}

static void test_t6040_av1_packing(u8 *fp)
{
	u32 cmd[24];
	const u64 fp_iova = 0x0000018000000000ULL;
	const u32 seq = 3;
	const u32 slot = avd_t6040_dmem_slot(seq);
	const u32 slot_off = seq * AVD_T6040_DMEM_WORK_STRIDE;
	const u32 vp_stride = 0x0c000U;

	assert(AVD_T6040_AV1_END == 0x30654U);
	assert(AVD_T6040_AV1_TILES_OFF +
	       AVD_T6040_AV1_MAX_TILES * AVD_T6040_AV1_TILE_STRIDE ==
	       AVD_T6040_AV1_WORKS_OFF);
	assert(AVD_T6040_AV1_WORKS_OFF +
	       AVD_T6040_AV1_MAX_WORKS * AVD_T6040_AV1_WORK_STRIDE ==
	       AVD_T6040_AV1_END);

	memset(fp, 0, AVD_T6040_FP_SIZE);
	avd_t6040_put_le32(fp, AVD_T6040_FP_CODEC, AVD_T6040_CODEC_AV1);
	avd_t6040_put_le16(fp, AVD_T6040_AV1_TILE_INFO_OFF, 4);
	avd_t6040_put_le16(fp, AVD_T6040_AV1_TILE_INFO_OFF + 2, 3);
	avd_t6040_put_le16(fp, AVD_T6040_AV1_NUM_WORKS, 4);
	avd_t6040_put_le16(fp, AVD_T6040_AV1_NUM_WORKS + 2, 4);
	avd_t6040_put_le16(fp, AVD_T6040_AV1_NUM_WORKS + 4, 4);
	avd_t6040_put_le32(fp, AVD_T6040_AV1_WORK_OFF, AVD_T6040_AV1_WORKS_OFF);
	avd_t6040_put_le32(fp, AVD_T6040_AV1_WORK_OFF + 4,
			   AVD_T6040_AV1_WORKS_OFF + vp_stride);
	avd_t6040_put_le32(fp, AVD_T6040_AV1_WORK_OFF + 8,
			   AVD_T6040_AV1_WORKS_OFF + 2 * vp_stride);
	avd_t6040_put_le32(fp, AVD_T6040_AV1_EXTRA_OFF, 0xdeadbeefU);

	memset(cmd, 0, sizeof(cmd));
	cmd[1] = seq << 16;
	assert(!avd_t6040_pack_av1_cmd(fp, AVD_T6040_FP_SIZE, fp_iova, seq, cmd));
	assert(avd_t6040_get_le32(fp, AVD_T6040_FP_PIO0) ==
	       avd_t6040_pio_hdr(slot, 0x570));
	assert(avd_t6040_get_le32(fp, AVD_T6040_AV1_TILES_OFF +
				  11 * AVD_T6040_AV1_TILE_STRIDE) ==
	       avd_t6040_pio_hdr(slot + 0x578U, 0x04));
	assert(avd_t6040_get_le32(fp, AVD_T6040_AV1_WORKS_OFF + 2 * vp_stride +
				  3 * AVD_T6040_AV1_WORK_STRIDE) ==
	       avd_t6040_pio_hdr(slot + 0x5a8U, 0x1c));
	assert(cmd[5] == (4U | (4U << 16)));
	assert(cmd[6] == 4U);
	assert(cmd[7] == AVD_T6040_AV1_DMEM_DIM + slot_off);
	assert(cmd[9] == AVD_T6040_AV1_DMEM_HDR + slot_off);
	assert(cmd[12] == vp_stride);
	assert(cmd[13] == AVD_T6040_AV1_DMEM_BUFS + slot_off);
	assert(cmd[14] == AVD_T6040_AV1_DMEM_TILES + slot_off);
	assert(cmd[15] == AVD_T6040_AV1_DMEM_EXTRA + slot_off);
	assert(cmd[20] == (avd_t6040_hi10(fp_iova + AVD_T6040_AV1_WORKS_OFF) << 10));
	assert(cmd[21] == (avd_t6040_hi10(fp_iova + AVD_T6040_AV1_TILES_OFF) << 20));
	assert(cmd[23] == 0xdeadbeefU);

	/* 3 active VPs cap each VP at 4098 / 3 = 1366 works. */
	avd_t6040_put_le16(fp, AVD_T6040_AV1_NUM_WORKS + 4, 1367);
	assert(avd_t6040_validate_av1(fp, AVD_T6040_FP_SIZE) == -EINVAL);
}

int main(void)
{
	struct avd_frame pool[AVD_MAX_FRAMES] = {};
	int clients[3];
	u64 last[3] = {}, seq = 0;
	u32 rng = 0x3851, old_tag[AVD_MAX_FRAMES] = {};
	unsigned int i, step, completed = 0;

	for (i = 0; i < AVD_MAX_FRAMES; i++)
		pool[i].idx = i;
	for (step = 0; step < 100000; step++) {
		struct avd_frame *f;

		rng = rng * 1664525 + 1013904223;
		f = &pool[(rng >> 16) & 15];
		if (f->state == AVD_FRAME_FREE) {
			struct avd_ctx *ctx = (void *)&clients[(rng >> 8) % 3];

			assert(!avd_slot_reserve(f, ctx, ++seq));
			assert(!avd_slot_complete(f, f->tag, 0));
			f->deadline = step + 100;
			f->state = AVD_FRAME_SUBMITTED;
			assert(!avd_slot_complete(f, old_tag[f->idx], 0));
			old_tag[f->idx] = f->tag;
		} else if (f->state == AVD_FRAME_SUBMITTED) {
			assert(avd_slot_complete(f, f->tag, (rng & 1) ? -EIO : 0));
			assert(!avd_slot_complete(f, f->tag, 0));
		}
		for (i = 0; i < AVD_MAX_FRAMES; i++) {
			unsigned int c;

			f = &pool[i];
			if (f->state != AVD_FRAME_DONE || !avd_slot_first(pool, f))
				continue;
			for (c = 0; c < 3; c++)
				if (f->ctx == (void *)&clients[c])
					break;
			assert(c < 3 && f->seq > last[c]);
			last[c] = f->seq;
			f->state = AVD_FRAME_FREE;
			completed++;
		}
	}
	for (i = 0; i < 8; i++) {
		assert(avd_inbox_full(i, (i + 1) & 7));
		assert(!avd_inbox_full(i, (i + 2) & 7));
		assert(avd_apple_notification(i) == 0x01482cf8U + 0x60 * i);
	}
	{
		struct avd_apple_reply_layout layout = {
			.type_word = 0, .type_shift = 0, .type_mask = 0x1f,
			.client_word = 0, .client_shift = 22, .client_mask = 0x3ff,
			.frame_word = 1, .status_word = 0, .status_shift = 5,
			.status_mask = 0xf, .done_type = AVD_APPLE_CMD_FRAME_DONE,
			.verified = true,
		};
		struct avd_apple_reply reply;
		u32 record[20] = { AVD_APPLE_CMD_VP_DONE | (9U << 22), 1234, 999 };
		u32 cmd[24];

		assert(avd_apple_parse_reply(record, 20, &layout, &reply) == -EINPROGRESS);
		record[0] = AVD_APPLE_CMD_FRAME_DONE | (9U << 22);
		assert(!avd_apple_parse_reply(record, 20, &layout, &reply));
		assert(reply.frame == 1234 && reply.client == 9 && !reply.status);
		record[0] = AVD_APPLE_CMD_FRAME_DONE | (2U << 5) | (9U << 22);
		assert(!avd_apple_parse_reply(record, 20, &layout, &reply));
		assert(reply.ack == 2 && reply.status == -EIO);
		assert(avd_apple_parse_reply(record, 19, &layout, &reply) == -EMSGSIZE);
		assert(avd_apple_result_offset_valid(0x01094000, 0x01094000, 0x12000));
		assert(!avd_apple_result_offset_valid(0x010a5fb4, 0x01094000, 0x12000));
		assert(!avd_apple_session_command(cmd, 9, AVD_APPLE_CMD_SET_PROPERTY, 3, 7));
		assert(cmd[0] == (AVD_APPLE_CMD_SET_PROPERTY | (9U << 22)));
	}
	assert(completed > 1000);
	{
		struct avd_frame ordered[AVD_MAX_FRAMES] = {};
		struct avd_ctx *a = (void *)&clients[0], *b = (void *)&clients[1];

		ordered[1].idx = 1;
		ordered[2].idx = 2;
		assert(!avd_slot_reserve(&ordered[0], a, 1));
		assert(!avd_slot_reserve(&ordered[1], a, 2));
		assert(!avd_slot_reserve(&ordered[2], b, 3));
		assert(avd_slot_submit_first(ordered, &ordered[0]));
		assert(!avd_slot_submit_first(ordered, &ordered[1]));
		assert(avd_slot_submit_first(ordered, &ordered[2]));
		ordered[0].state = AVD_FRAME_SUBMITTED;
		assert(avd_slot_submit_first(ordered, &ordered[1]));
		avd_slot_submit_result(&ordered[0], -EBUSY);
		assert(!avd_slot_submit_first(ordered, &ordered[1]));
		ordered[0].state = AVD_FRAME_DONE;
		assert(avd_slot_submit_first(ordered, &ordered[1]));
	}
	{
		u8 *fp = calloc(1, AVD_T6040_FP_SIZE);

		assert(fp);
		test_t6040_dma_config();
		test_t6040_vp9_packing(fp);
		test_t6040_h264_packing(fp);
		test_t6040_hevc_packing(fp);
		test_t6040_av1_packing(fp);
		free(fp);
	}
	printf("PASS: 100000 shuffled operations, %u ordered retirements, T6040 packers\n",
	       completed);
	return 0;
}
