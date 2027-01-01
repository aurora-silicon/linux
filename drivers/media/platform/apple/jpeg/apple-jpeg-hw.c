// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon JPEG engine: encode and decode job programming, without hardware access
 * so that KUnit covers all of it.
 *
 * Quantisation tables are the ITU-T T.81 Annex K tables scaled with the
 * libjpeg quality formula.
 */
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/unaligned.h>

#include <kunit/visibility.h>
#include <media/v4l2-jpeg.h>

#include "apple-jpeg-hw.h"

/* T.81 Annex K, tables K.1 and K.2, in natural (row-major) order. */
static const u8 apple_jpeg_annex_k_luma[64] = {
	16, 11, 10, 16, 24, 40, 51, 61,
	12, 12, 14, 19, 26, 58, 60, 55,
	14, 13, 16, 24, 40, 57, 69, 56,
	14, 17, 22, 29, 51, 87, 80, 62,
	18, 22, 37, 56, 68, 109, 103, 77,
	24, 35, 55, 64, 81, 104, 113, 92,
	49, 64, 78, 87, 103, 121, 120, 101,
	72, 92, 95, 98, 112, 100, 103, 99,
};

static const u8 apple_jpeg_annex_k_chroma[64] = {
	17, 18, 24, 47, 99, 99, 99, 99,
	18, 21, 26, 66, 99, 99, 99, 99,
	24, 26, 56, 99, 99, 99, 99, 99,
	47, 66, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
};

void apple_jpeg_quant_tables(u32 quality, u8 luma[64], u8 chroma[64])
{
	u32 q = clamp_t(u32, quality, 1, 100);
	u32 scale = q < 50 ? 5000 / q : 200 - 2 * q;

	for (unsigned int i = 0; i < 64; i++) {
		luma[i] = clamp_t(u32, (apple_jpeg_annex_k_luma[i] * scale + 50) / 100, 1, 255);
		chroma[i] = clamp_t(u32, (apple_jpeg_annex_k_chroma[i] * scale + 50) / 100, 1, 255);
	}
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_quant_tables);

/* Engine cycles allowed per job: three per input byte, within fixed bounds. */
u32 apple_jpeg_timeout(u32 width, u32 height)
{
	u64 t = 3ULL * width * height;

	return clamp_t(u64, t, 0x03000000, 0x7ed6b400);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_timeout);

static const struct apple_jpeg_write aj_wide64_defaults[] = {
	{ 0x000, 0x0 },
	{ 0x004, 0x0 },
	{ 0x028, 0x0 },
	{ 0x02c, 0x0 },
	{ 0x030, 0x0 },
	{ 0x090, 0x0 },
	{ 0x094, 0x0 },
	{ 0x0a0, 0x0 },
	{ 0x0a4, 0x0 },
	{ 0x0c0, 0x0 },
	{ 0x0c4, 0x0 },
	{ 0x0d0, 0x0 },
	{ 0x0d4, 0x0 },
	{ 0x1c0, 0x0 },
	{ 0x1dc, 0x0 },
	{ 0x288, 0x0 },
	{ 0x28c, 0x0 },
	{ 0x290, 0x0 },
	{ 0x2a4, 0x0 },
	{ 0x2a8, 0x0 },
	{ 0x2ac, 0x0 },
	{ 0x03c, 0x0 },
	{ 0x040, 0x0 },
	{ 0x044, 0x0 },
	{ 0x048, 0x0 },
	{ 0x04c, 0x0 },
	{ 0x050, 0x0 },
	{ 0x054, 0x0 },
	{ 0x058, 0x0 },
	{ 0x0e8, 0x0 },
	{ 0x0ec, 0x0 },
	{ 0x0f0, 0x0 },
	{ 0x0f4, 0x0 },
	{ 0x0f8, 0x0 },
	{ 0x0fc, 0x0 },
	{ 0x100, 0x0 },
	{ 0x104, 0x0 },
	{ 0x108, 0x0 },
	{ 0x10c, 0x0 },
	{ 0x110, 0x0 },
	{ 0x13c, 0x0 },
	{ 0x140, 0x0 },
	{ 0x144, 0x0 },
	{ 0x148, 0x0 },
	{ 0x14c, 0x0 },
	{ 0x150, 0x0 },
	{ 0x154, 0x0 },
	{ 0x158, 0x0 },
	{ 0x16c, 0x0 },
	{ 0x170, 0x0 },
	{ 0x174, 0x0 },
	{ 0x178, 0x0 },
	{ 0x17c, 0x0 },
	{ 0x180, 0x0 },
	{ 0x184, 0x0 },
	{ 0x188, 0x0 },
	{ 0x18c, 0x0 },
	{ 0x190, 0x0 },
	{ 0x194, 0x0 },
	{ 0x198, 0x0 },
	{ 0x1e4, 0x0 },
	{ 0x1e8, 0x0 },
	{ 0x1ec, 0x0 },
	{ 0x1f0, 0x0 },
	{ 0x1f8, 0x0 },
	{ 0x1fc, 0x0 },
	{ 0x200, 0x0 },
	{ 0x204, 0x0 },
	{ 0x208, 0x0 },
	{ 0x20c, 0x0 },
	{ 0x210, 0x0 },
	{ 0x218, 0x0 },
	{ 0x21c, 0x0 },
	{ 0x220, 0x0 },
	{ 0x224, 0x0 },
	{ 0x228, 0x0 },
	{ 0x22c, 0x0 },
	{ 0x230, 0x0 },
	{ 0x234, 0x0 },
	{ 0x238, 0x0 },
	{ 0x23c, 0x0 },
	{ 0x240, 0x0 },
	{ 0x244, 0x0 },
	{ 0x248, 0x0 },
	{ 0x24c, 0x0 },
	{ 0x250, 0x0 },
	{ 0x254, 0x0 },
	{ 0x260, 0x0 },
	{ 0x264, 0x0 },
	{ 0x268, 0x0 },
	{ 0x26c, 0x0 },
	{ 0x270, 0x0 },
	{ 0x274, 0x0 },
	{ 0x278, 0x0 },
	{ 0x27c, 0x0 },
	{ 0x034, 0x1 },
	{ 0x038, 0x1 },
	{ 0x05c, 0x1 },
	{ 0x060, 0x1 },
	{ 0x064, 0x1 },
	{ 0x068, 0x1 },
	{ 0x06c, 0x1 },
	{ 0x070, 0x1 },
	{ 0x074, 0x1 },
	{ 0x078, 0x1 },
	{ 0x07c, 0x1 },
	{ 0x080, 0x1 },
	{ 0x084, 0x1 },
	{ 0x088, 0x1 },
	{ 0x0b0, 0xffffffff },
	{ 0x0b4, 0xf },
	{ 0x0e0, 0xffffffff },
	{ 0x0e4, 0xf },
	{ 0x0b8, 0x1 },
	{ 0x0bc, 0x1 },
	{ 0x280, 0x1f40 },
	{ 0x294, 0x7 },
	{ 0x2b0, 0x7 },
	{ 0x020, 0xff },
};

/* Complete legacy32 reset image; the layout helper appends tiling. */
static const struct apple_jpeg_write aj_legacy32_defaults[] = {
	{ 0x000, 0x0 },
	{ 0x004, 0x0 },
	{ 0x028, 0x0 },
	{ 0x02c, 0x0 },
	{ 0x030, 0x0 },
	{ 0x08c, 0x0 },
	{ 0x090, 0x0 },
	{ 0x0a0, 0x0 },
	{ 0x0a4, 0x0 },
	{ 0x184, 0x0 },
	{ 0x03c, 0x0 },
	{ 0x040, 0x0 },
	{ 0x044, 0x0 },
	{ 0x048, 0x0 },
	{ 0x04c, 0x0 },
	{ 0x050, 0x0 },
	{ 0x054, 0x0 },
	{ 0x058, 0x0 },
	{ 0x0ac, 0x0 },
	{ 0x0b0, 0x0 },
	{ 0x0b4, 0x0 },
	{ 0x0b8, 0x0 },
	{ 0x0bc, 0x0 },
	{ 0x0c0, 0x0 },
	{ 0x0c4, 0x0 },
	{ 0x0c8, 0x0 },
	{ 0x0cc, 0x0 },
	{ 0x0d0, 0x0 },
	{ 0x0d4, 0x0 },
	{ 0x0d8, 0xff },
	{ 0x0dc, 0xff },
	{ 0x0e0, 0xff },
	{ 0x0e4, 0xff },
	{ 0x0e8, 0xff },
	{ 0x0ec, 0xff },
	{ 0x0f0, 0xff },
	{ 0x0f4, 0xff },
	{ 0x0f8, 0xff },
	{ 0x0fc, 0xff },
	{ 0x100, 0x0 },
	{ 0x104, 0x0 },
	{ 0x108, 0x0 },
	{ 0x10c, 0x0 },
	{ 0x110, 0x0 },
	{ 0x114, 0x0 },
	{ 0x118, 0x0 },
	{ 0x11c, 0x0 },
	{ 0x130, 0x0 },
	{ 0x134, 0x0 },
	{ 0x138, 0x0 },
	{ 0x13c, 0x0 },
	{ 0x140, 0x0 },
	{ 0x144, 0x0 },
	{ 0x148, 0x0 },
	{ 0x14c, 0x0 },
	{ 0x150, 0x0 },
	{ 0x154, 0x0 },
	{ 0x158, 0x0 },
	{ 0x15c, 0x0 },
	{ 0x05c, 0x1 },
	{ 0x060, 0x1 },
	{ 0x064, 0x1 },
	{ 0x068, 0x1 },
	{ 0x06c, 0x1 },
	{ 0x070, 0x1 },
	{ 0x074, 0x1 },
	{ 0x078, 0x1 },
	{ 0x07c, 0x1 },
	{ 0x080, 0x1 },
	{ 0x084, 0x1 },
	{ 0x088, 0x1 },
	{ 0x034, 0x1 },
	{ 0x038, 0x1 },
	{ 0x09c, 0xffffffff },
	{ 0x0a8, 0xffffffff },
	{ 0x094, 0x1 },
	{ 0x098, 0x1 },
	{ 0x1fc, 0x0 },
	{ 0x200, 0x0 },
	{ 0x204, 0x0 },
	{ 0x208, 0x0 },
	{ 0x214, 0x0 },
	{ 0x218, 0x0 },
	{ 0x21c, 0x0 },
	{ 0x220, 0x0 },
	{ 0x224, 0x0 },
	{ 0x228, 0x0 },
	{ 0x22c, 0x0 },
	{ 0x230, 0x0 },
	{ 0x234, 0x1f40 },
	{ 0x244, 0x0 },
	{ 0x248, 0x0 },
	{ 0x258, 0x0 },
	{ 0x25c, 0x0 },
	{ 0x23c, 0x0 },
	{ 0x240, 0x0 },
	{ 0x250, 0x0 },
	{ 0x254, 0x0 },
	{ 0x1a0, 0x0 },
	{ 0x1a8, 0x0 },
	{ 0x1ac, 0x0 },
	{ 0x1b0, 0x0 },
	{ 0x1b4, 0x0 },
	{ 0x1bc, 0x0 },
	{ 0x1c0, 0x0 },
	{ 0x1c4, 0x0 },
	{ 0x1c8, 0x0 },
	{ 0x1cc, 0x0 },
	{ 0x1d0, 0x0 },
	{ 0x1d4, 0x0 },
	{ 0x020, 0xff },
};

static const struct apple_jpeg_reg_layout aj_wide64 = {
	.input_plane0 = 0x090,
	.input_plane1 = 0x0a0,
	.input_end = 0x0b0,
	.pipe_limit0 = 0x0b8,
	.pipe_limit1 = 0x0bc,
	.output_start0 = 0x0c0,
	.output_start1 = 0x0d0,
	.output_end = 0x0e0,
	.matrix_base = 0x0e8,
	.encode_format = 0x13c,
	.component_pos_base = 0x140,
	.convert_cs = 0x150,
	.prefetch_read = 0x154,
	.prefetch_write = 0x158,
	.tiling = 0x19c,
	.timeout = 0x1c0,
	.hwrev = 0x1c4,
	.image_width = 0x258,
	.image_height = 0x25c,
	.decode_block_base = 0x16c,
	.dma_addr_bits = 64,
	.reset_complete = true,
	.defaults = aj_wide64_defaults,
	.num_defaults = ARRAY_SIZE(aj_wide64_defaults),
};

/*
 * T6050's reset image, as AppleJPEGDriver writes it between MODE setup and
 * open: T8140's register map with its own default set.
 */
static const struct apple_jpeg_write aj_t6050_defaults[] = {
	{ 0x000, 0x0 },
	{ 0x004, 0x0 },
	{ 0x028, 0x0 },
	{ 0x02c, 0x0 },
	{ 0x034, 0x1 },
	{ 0x038, 0x1 },
	{ 0x1d8, 0x0 },
	{ 0x03c, 0x0 },
	{ 0x040, 0x0 },
	{ 0x044, 0x0 },
	{ 0x048, 0x0 },
	{ 0x04c, 0x0 },
	{ 0x050, 0x0 },
	{ 0x054, 0x0 },
	{ 0x198, 0x0 },
	{ 0x08c, 0x0 },
	{ 0x058, 0x0 },
	{ 0x05c, 0x1 },
	{ 0x060, 0x1 },
	{ 0x06c, 0x1 },
	{ 0x070, 0x1 },
	{ 0x074, 0x1 },
	{ 0x080, 0x1 },
	{ 0x084, 0x1 },
	{ 0x088, 0x1 },
	{ 0x1c8, 0x0 },
	{ 0x1cc, 0x0 },
	{ 0x090, 0x0 },
	{ 0x0a0, 0x0 },
	{ 0x094, 0x0 },
	{ 0x0a4, 0x0 },
	{ 0x0b8, 0x7f },
	{ 0x0bc, 0x7f },
	{ 0x0b0, 0xffffffff },
	{ 0x0b4, 0xf },
	{ 0x0c0, 0x0 },
	{ 0x0d0, 0x0 },
	{ 0x0c4, 0x0 },
	{ 0x0d4, 0x0 },
	{ 0x0e0, 0xffffffff },
	{ 0x0e4, 0xf },
	{ 0x410, 0x0 },
	{ 0x414, 0x0 },
	{ 0x444, 0x0 },
	{ 0x420, 0x0 },
	{ 0x424, 0x0 },
	{ 0x428, 0x0 },
	{ 0x418, 0x0 },
	{ 0x448, 0x0 },
	{ 0x42c, 0x0 },
	{ 0x430, 0x0 },
	{ 0x434, 0x0 },
	{ 0x41c, 0x0 },
	{ 0x44c, 0x0 },
	{ 0x438, 0x0 },
	{ 0x43c, 0x0 },
	{ 0x440, 0x0 },
	{ 0x13c, 0x0 },
	{ 0x400, 0x0 },
	{ 0x404, 0x0 },
	{ 0x140, 0x0 },
	{ 0x144, 0x0 },
	{ 0x148, 0x0 },
	{ 0x14c, 0x0 },
	{ 0x154, 0x0 },
	{ 0x158, 0x0 },
	{ 0x16c, 0x0 },
	{ 0x170, 0x0 },
	{ 0x184, 0x0 },
	{ 0x188, 0x0 },
	{ 0x408, 0x0 },
	{ 0x40c, 0x0 },
	{ 0x18c, 0x0 },
	{ 0x190, 0x0 },
	{ 0x194, 0x0 },
	{ 0x174, 0x0 },
	{ 0x178, 0x0 },
	{ 0x17c, 0x0 },
	{ 0x180, 0x0 },
	{ 0x238, 0x0 },
	{ 0x240, 0x0 },
	{ 0x248, 0x0 },
	{ 0x250, 0x0 },
	{ 0x24c, 0x0 },
	{ 0x254, 0x0 },
	{ 0x23c, 0x0 },
	{ 0x244, 0x0 },
	{ 0x260, 0x0 },
	{ 0x264, 0x0 },
	{ 0x268, 0x0 },
	{ 0x26c, 0x0 },
	{ 0x270, 0x0 },
	{ 0x274, 0x0 },
	{ 0x278, 0x0 },
	{ 0x27c, 0x0 },
	{ 0x280, 0x1eaa },
	{ 0x288, 0x0 },
	{ 0x28c, 0x0 },
	{ 0x2a4, 0x0 },
	{ 0x2a8, 0x0 },
	{ 0x218, 0x0 },
	{ 0x220, 0x0 },
	{ 0x224, 0x0 },
	{ 0x21c, 0x0 },
	{ 0x228, 0x0 },
	{ 0x230, 0x0 },
	{ 0x234, 0x0 },
	{ 0x22c, 0x0 },
	{ 0x1dc, 0x0 },
	{ 0x1e4, 0x0 },
	{ 0x1e8, 0x0 },
	{ 0x1ec, 0x0 },
	{ 0x1f0, 0x0 },
	{ 0x1f8, 0x0 },
	{ 0x1fc, 0x0 },
	{ 0x200, 0x0 },
	{ 0x204, 0x0 },
	{ 0x208, 0x0 },
	{ 0x20c, 0x0 },
	{ 0x210, 0x0 },
	{ 0x1d0, 0x2 },
	{ 0x19c, 0x0 },
	{ 0x1c0, 0x0 },
	{ 0x020, 0xff },
};

/* After the handshake, in AppleJPEGDriver's order; jpeg0 gets 1-8, jpeg1 9-16. */
static const struct apple_jpeg_dma_id aj_t6050_dma_ids[] = {
	{ 0x098, 1, true },
	{ 0x0a8, 2, true },
	{ 0x0b8, 0x7f, false },
	{ 0x0bc, 0x7f, false },
	{ 0x0c8, 3, true },
	{ 0x0d8, 4, true },
	{ 0x294, 8, false },
	{ 0x298, 5, true },
	{ 0x29c, 6, true },
	{ 0x2b0, 8, false },
	{ 0x2b4, 7, true },
	{ 0x2b8, 8, true },
};

static const struct apple_jpeg_reg_layout aj_wide64_t6050 = {
	.input_plane0 = 0x090,
	.input_plane1 = 0x0a0,
	.input_end = 0x0b0,
	.pipe_limit0 = 0x0b8,
	.pipe_limit1 = 0x0bc,
	.output_start0 = 0x0c0,
	.output_start1 = 0x0d0,
	.output_end = 0x0e0,
	.matrix_base = 0x0e8,
	.encode_format = 0x13c,
	.component_pos_base = 0x140,
	.convert_cs = 0x150,
	.prefetch_read = 0x154,
	.prefetch_write = 0x158,
	.tiling = 0x19c,
	.timeout = 0x1c0,
	.hwrev = 0x1c4,
	.image_width = 0x258,
	.image_height = 0x25c,
	.decode_block_base = 0x16c,
	.dma_addr_bits = 64,
	.reset_complete = true,
	.defaults = aj_t6050_defaults,
	.num_defaults = ARRAY_SIZE(aj_t6050_defaults),
	.dma_ids = aj_t6050_dma_ids,
	.num_dma_ids = ARRAY_SIZE(aj_t6050_dma_ids),
	.t6050_job = true,
};

static const struct apple_jpeg_reg_layout aj_legacy32 = {
	.input_plane0 = 0x08c,
	.input_plane1 = 0x090,
	.input_end = 0x09c,
	.pipe_limit0 = 0x094,
	.pipe_limit1 = 0x098,
	.output_start0 = 0x0a0,
	.output_start1 = 0x0a4,
	.output_end = 0x0a8,
	.matrix_base = 0x0ac,
	.encode_format = 0x100,
	.component_pos_base = 0x104,
	.convert_cs = 0x114,
	.prefetch_read = 0x118,
	.prefetch_write = 0x11c,
	.tiling = 0x160,
	.timeout = 0x184,
	.hwrev = 0x188,
	.image_width = 0x20c,
	.image_height = 0x210,
	.decode_block_base = 0x130,
	.dma_addr_bits = 32,
	.reset_complete = true,
	.defaults = aj_legacy32_defaults,
	.num_defaults = ARRAY_SIZE(aj_legacy32_defaults),
};

const struct apple_jpeg_variant apple_jpeg_t6000 = {
	.layout = &aj_legacy32,
	.hwrev_mask = AJ_HWREV_MASK,
	.hwrev = 0x0d0013,
	.int_done_mask = BIT(31),
	.decode = true,
};
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_t6000);

const struct apple_jpeg_variant apple_jpeg_t6041 = {
	.layout = &aj_wide64,
	.hwrev_mask = AJ_HWREV_MASK,
	.hwrev = AJ_HWREV_T6041,
	.int_done_mask = BIT(31) | BIT(30),
	.decode = true,
};
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_t6041);

const struct apple_jpeg_variant apple_jpeg_t6050 = {
	.layout = &aj_wide64_t6050,
	.hwrev_mask = AJ_HWREV_MASK,
	.hwrev = AJ_HWREV_T6050,
	.int_done_mask = AJ_INT_STATUS_DONE,
	.decode = true,
};
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_t6050);

const struct apple_jpeg_variant apple_jpeg_t8152 = {
	.layout = &aj_wide64_t6050,
	.hwrev_mask = AJ_HWREV_MASK,
	.hwrev = AJ_HWREV_T8152,
	.int_done_mask = AJ_INT_STATUS_DONE,
	.decode = true,
};
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_t8152);

const struct apple_jpeg_variant apple_jpeg_t8112 = {
	.layout = &aj_wide64,
	.hwrev_mask = AJ_HWREV_MASK,
	.hwrev = 0x0e0008,
	.int_done_mask = BIT(31) | BIT(30),
	.decode = true,
};
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_t8112);

const struct apple_jpeg_variant apple_jpeg_t6020 = {
	.layout = &aj_wide64,
	.hwrev_mask = AJ_HWREV_MASK,
	.hwrev = AJ_HWREV_T6020,
	.int_done_mask = BIT(31) | BIT(30),
	.decode = true,
};
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_t6020);

const struct apple_jpeg_variant apple_jpeg_t8122 = {
	.layout = &aj_wide64,
	.hwrev_mask = AJ_HWREV_MASK,
	.hwrev = AJ_HWREV_T8122,
	.int_done_mask = BIT(31) | BIT(30),
	.decode = true,
};
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_t8122);

const struct apple_jpeg_variant apple_jpeg_t8140 = {
	.layout = &aj_wide64,
	.hwrev_mask = AJ_HWREV_MASK,
	.hwrev = AJ_HWREV_T8140,
	.int_done_mask = AJ_INT_STATUS_DONE,
	.decode = true,
};
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_t8140);

struct aj_list {
	struct apple_jpeg_write *w;
	unsigned int n, max;
	int error;
};

static void aj_put(struct aj_list *l, u32 offset, u32 value)
{
	if (l->n < l->max)
		l->w[l->n] = (struct apple_jpeg_write){ offset, value };
	l->n++;
}

static void aj_put_addr(struct aj_list *l, const struct apple_jpeg_reg_layout *layout,
			u32 offset, u64 value)
{
	if (layout->dma_addr_bits == 32 && upper_32_bits(value)) {
		l->error = -ERANGE;
		return;
	}
	aj_put(l, offset, lower_32_bits(value));
	if (layout->dma_addr_bits == 64)
		aj_put(l, offset + 4, upper_32_bits(value));
}

/* Tiling is set for a job and clear for a reset: in place, or appended. */
static void aj_defaults(struct aj_list *l, const struct apple_jpeg_reg_layout *layout,
			bool encode)
{
	bool tiling = false;

	for (unsigned int i = 0; i < layout->num_defaults; i++) {
		const struct apple_jpeg_write *d = &layout->defaults[i];

		if (d->offset == layout->tiling) {
			aj_put(l, d->offset, encode);
			tiling = true;
		} else {
			aj_put(l, d->offset, d->value);
		}
	}
	if (!tiling)
		aj_put(l, layout->tiling, encode);
}

/* The reset image, as written between the mode changes of a reset. */
int apple_jpeg_dma_ids(const struct apple_jpeg_reg_layout *layout, u32 stream,
		       struct apple_jpeg_write *w, unsigned int max)
{
	struct aj_list l = { .w = w, .max = max };

	if (!layout || (!w && max))
		return -EINVAL;
	for (unsigned int i = 0; i < layout->num_dma_ids; i++) {
		const struct apple_jpeg_dma_id *id = &layout->dma_ids[i];
		u32 delta = 0, val;

		if (id->per_stream && check_mul_overflow(stream, 8U, &delta))
			return -ERANGE;
		if (check_add_overflow(id->value, delta, &val))
			return -ERANGE;
		aj_put(&l, id->offset, val);
	}
	return l.error ?: (l.n <= max ? l.n : -ENOSPC);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dma_ids);

int apple_jpeg_defaults(const struct apple_jpeg_reg_layout *layout, bool encode,
			struct apple_jpeg_write *w, unsigned int max)
{
	struct aj_list l = { .w = w, .max = max };

	if (!layout || (!w && max))
		return -EINVAL;
	aj_defaults(&l, layout, encode);
	return l.error ?: (l.n <= max ? l.n : -ENOSPC);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_defaults);

/*
 * Per-subsampling encoder programming. The engine reads the input in MCUs:
 * each plane's tile is its share of one MCU, in 8-byte columns and rows
 * (plane 1 holds interleaved CbCr, so a 4:4:4 chroma tile is twice as wide
 * as the luma one). The IO flags take the JPEG's own subsampling code,
 * which sets the frame header's sampling factors.
 *
 * The T6050 job layout omits pipe limits and plane-size registers; earlier
 * layouts (legacy32 and wide64) program per-mode pipe limits (0xc/2 for
 * 4:4:4, 8/2 for 4:2:2, 3/1 for 4:2:0, 0xb/2 for greyscale) and plane
 * dimensions.
 */
struct aj_enc_mode {
	u8 codec;
	u8 io;
	u8 mcu_w, mcu_h;
	u8 tile0_w, tile0_h;
	u8 tile1_w, tile1_h;	/* 0: no plane 1 */
	u8 pipe_limit0, pipe_limit1;
};

static const struct aj_enc_mode aj_enc_modes[] = {
	[AJ_SUBSAMPLING_420] = {
		.codec = AJ_CODEC_420, .io = AJ_IO_FLAGS_420,
		.mcu_w = 16, .mcu_h = 16, .tile0_w = 2, .tile0_h = 16,
		.tile1_w = 2, .tile1_h = 8,
		.pipe_limit0 = 3, .pipe_limit1 = 1,
	},
	[AJ_SUBSAMPLING_422] = {
		.codec = AJ_CODEC_422, .io = AJ_IO_FLAGS_422,
		.mcu_w = 16, .mcu_h = 8, .tile0_w = 2, .tile0_h = 8,
		.tile1_w = 2, .tile1_h = 8,
		.pipe_limit0 = 8, .pipe_limit1 = 2,
	},
	[AJ_SUBSAMPLING_444] = {
		.codec = AJ_CODEC_444, .io = AJ_IO_FLAGS_444,
		.mcu_w = 8, .mcu_h = 8, .tile0_w = 1, .tile0_h = 8,
		.tile1_w = 2, .tile1_h = 8,
		.pipe_limit0 = 0xc, .pipe_limit1 = 2,
	},
	[AJ_SUBSAMPLING_GREY] = {
		.codec = AJ_CODEC_GREY, .io = AJ_IO_FLAGS_GREY,
		.mcu_w = 8, .mcu_h = 8, .tile0_w = 1, .tile0_h = 8,
		.pipe_limit0 = 0xb, .pipe_limit1 = 2,
	},
};

bool apple_jpeg_has_subsampling(const struct apple_jpeg_reg_layout *layout,
				enum apple_jpeg_subsampling s)
{
	return layout && s < ARRAY_SIZE(aj_enc_modes);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_has_subsampling);

/*
 * The T6050 job. Unlike the earlier revisions it has no plane size or pipe
 * limit registers, takes 16-bit quantisation tables and two-bit Huffman
 * table selectors, and needs 0x08c, 0x334 and IO flag bit 7.
 */
static void aj_build_t6050(struct aj_list *l, const struct apple_jpeg_reg_layout *layout,
			   const struct apple_jpeg_job *job, const struct aj_enc_mode *m,
			   u64 output_end)
{
	const struct apple_jpeg_write addr[] = {
		{ layout->input_plane0, lower_32_bits(job->luma) },
		{ layout->input_plane1, lower_32_bits(job->chroma) },
		{ layout->input_end, lower_32_bits(job->input_end | 7) },
		{ layout->output_start0, lower_32_bits(job->output) },
		{ layout->output_start1, lower_32_bits(job->output) },
		{ layout->output_end, lower_32_bits(output_end) },
	};
	const u64 high[] = {
		job->luma, job->chroma, job->input_end, job->output, job->output, output_end,
	};
	u32 width = job->width, height = job->height;
	u8 q[2][64];

	aj_put(l, AJ_MODE, AJ_MODE_SETUP);
	aj_put(l, AJ_MAIN_RUN, 0);
	aj_defaults(l, layout, true);
	aj_put(l, AJ_MODE, AJ_MODE_OPEN);

	aj_put(l, AJ_ENCODE_ENABLE, 1);
	aj_put(l, AJ_CODEC_MODE, 1);
	aj_put(l, AJ_DECODE_ENABLE, 0);
	aj_put(l, AJ_CODEC, m->codec);
	aj_put(l, layout->image_width, width);
	aj_put(l, layout->image_height, height);
	aj_put(l, AJ_T6050_PX_MODE, m->codec);
	aj_put(l, AJ_PX_USE_PLANE1, !!m->tile1_w);
	aj_put(l, layout->timeout, apple_jpeg_timeout(width, height));
	aj_put(l, AJ_PX_MCUS_W, DIV_ROUND_UP(width, m->mcu_w));
	aj_put(l, AJ_PX_MCUS_H, DIV_ROUND_UP(height, m->mcu_h));
	aj_put(l, AJ_PX_PLANE0_TILE_H, m->tile0_w);
	aj_put(l, AJ_PX_PLANE0_TILE_V, m->tile0_h);
	if (m->tile1_w) {
		aj_put(l, AJ_PX_PLANE1_TILE_H, m->tile1_w);
		aj_put(l, AJ_PX_PLANE1_TILE_V, m->tile1_h);
	}
	aj_put(l, AJ_T6050_ENC_CTRL, AJ_T6050_ENC_CTRL_ENCODE);

	/* Two planes, Y then interleaved Cb, Cr. */
	aj_put(l, layout->encode_format, AJ_PIXEL_FORMAT_YUV_PLANES);
	aj_put(l, layout->component_pos_base, 0);
	aj_put(l, layout->component_pos_base + 4, 0);
	aj_put(l, layout->component_pos_base + 8, 1);

	/* Every low address word, then every high one. */
	for (unsigned int i = 0; i < ARRAY_SIZE(addr); i++)
		aj_put(l, addr[i].offset, addr[i].value);
	for (unsigned int i = 0; i < ARRAY_SIZE(addr); i++)
		aj_put(l, addr[i].offset + 4, upper_32_bits(high[i]));
	aj_put(l, AJ_PX_PLANE0_STRIDE, job->luma_stride);
	aj_put(l, AJ_PX_PLANE1_STRIDE, job->chroma_stride);
	aj_put(l, layout->prefetch_read, 1);
	aj_put(l, layout->prefetch_write, 0);
	aj_put(l, AJ_T6050_PRE_ENCODE, 0);

	aj_put(l, AJ_MODE, AJ_MODE_ENCODE);
	aj_put(l, AJ_JPEG_IO_FLAGS, AJ_IO_FLAGS_T6050 | AJ_IO_FLAGS_ORDER | m->io);
	aj_put(l, AJ_JPEG_WIDTH, width);
	aj_put(l, AJ_JPEG_HEIGHT, height);
	aj_put(l, AJ_RST_INTERVAL, job->restart_interval);
	aj_put(l, AJ_OUTPUT_FLAGS, 0);

	apple_jpeg_quant_tables(job->quality, q[0], q[1]);
	for (unsigned int t = 0; t < 2; t++)
		for (unsigned int i = 0; i < 32; i++)
			aj_put(l, AJ_QTBL16(t) + 4 * i, q[t][2 * i] << 16 | q[t][2 * i + 1]);
	aj_put(l, AJ_HUFFMAN_TABLE, AJ_HUFFMAN_T6050);
	aj_put(l, AJ_QTBL_SEL, AJ_QTBL_SEL_LUMA_CHROMA);

	aj_put(l, AJ_MAIN_RUN, 1);
	aj_put(l, AJ_COMMAND, 1);
}

/* Full-range BT.601 RGB to YCbCr in signed Q8, offsets (0, +128). */
static const u32 aj_enc_matrix[11] = {
	0x4d, 0x96, 0x1d,
	0xffffffd5, 0xffffffab, 0x80,
	0x80, 0xffffff95, 0xffffffeb,
	0x0, 0x80,
};

/* Byte positions of (R, G, B, A/X) within each 32-bit RGB pixel. */
static void aj_rgb_component_pos(enum apple_jpeg_pixel_format fmt, u8 pos[4])
{
	switch (fmt) {
	case AJ_PIXFMT_ABGR32:
	case AJ_PIXFMT_XBGR32:
		pos[0] = 2;
		pos[1] = 1;
		pos[2] = 0;
		pos[3] = 3;
		break;
	case AJ_PIXFMT_ARGB32:
	case AJ_PIXFMT_XRGB32:
		pos[0] = 1;
		pos[1] = 2;
		pos[2] = 3;
		pos[3] = 0;
		break;
	case AJ_PIXFMT_BGRA32:
	case AJ_PIXFMT_BGRX32:
		pos[0] = 3;
		pos[1] = 2;
		pos[2] = 1;
		pos[3] = 0;
		break;
	default:
		/* RGBA32 / RGBX32: R, G, B, A/X. */
		pos[0] = 0;
		pos[1] = 1;
		pos[2] = 2;
		pos[3] = 3;
		break;
	}
}

/* Byte positions of (Y0, Cb, Cr, Y1) within each 4-byte packed 4:2:2 pair. */
static void aj_yuv422_component_pos(enum apple_jpeg_pixel_format fmt, u8 pos[4])
{
	switch (fmt) {
	case AJ_PIXFMT_UYVY:
		pos[0] = 1;
		pos[1] = 0;
		pos[2] = 2;
		pos[3] = 3;
		break;
	case AJ_PIXFMT_YVYU:
		pos[0] = 0;
		pos[1] = 3;
		pos[2] = 1;
		pos[3] = 2;
		break;
	case AJ_PIXFMT_VYUY:
		pos[0] = 1;
		pos[1] = 2;
		pos[2] = 0;
		pos[3] = 3;
		break;
	default:
		/* YUYV: Y0, Cb, Y1, Cr. */
		pos[0] = 0;
		pos[1] = 1;
		pos[2] = 3;
		pos[3] = 2;
		break;
	}
}

/*
 * Every register write of one baseline encode of full-range YUV (NV12,
 * NV16, NV24, GREY, or packed 4:2:2) or 32-bit packed RGB, in order,
 * ending with the start command.
 */
int apple_jpeg_build_job(const struct apple_jpeg_reg_layout *layout,
			 const struct apple_jpeg_job *job, struct apple_jpeg_write *w,
			 unsigned int max)
{
	struct aj_list l = { .w = w, .max = max };
	const struct aj_enc_mode *m;
	bool rgb = false, yuv422 = false, single_plane;
	u32 width, height, cwidth, crows, min_lstride, min_cstride, plane0_w, tile0_h;
	u8 luma[64], chroma[64];
	u64 output_end, addr_mask, rows, luma_bytes, chroma_bytes, luma_end, chroma_end = 0;
	u64 plane1_addr;

	if (!layout || !job || (!w && max))
		return -EINVAL;
	width = job->width;
	height = job->height;
	addr_mask = DMA_BIT_MASK(layout->dma_addr_bits);

	if (!width || !height || width > U16_MAX || height > U16_MAX)
		return -EINVAL;
	if (!apple_jpeg_has_subsampling(layout, job->subsampling))
		return -EOPNOTSUPP;
	if (job->pixfmt == AJ_PIXFMT_YUV_PLANAR) {
		/* Planar NV12/NV16/NV24/GREY. */
	} else if (apple_jpeg_pixfmt_is_rgb(job->pixfmt)) {
		if (!apple_jpeg_has_rgb(layout))
			return -EOPNOTSUPP;
		rgb = true;
	} else if (apple_jpeg_pixfmt_is_yuv422_packed(job->pixfmt)) {
		if (!apple_jpeg_has_yuv422_packed(layout) ||
		    job->subsampling != AJ_SUBSAMPLING_422)
			return -EOPNOTSUPP;
		if (width & 1)
			return -EINVAL;
		yuv422 = true;
	} else {
		return -EINVAL;
	}
	single_plane = rgb || yuv422;
	m = &aj_enc_modes[job->subsampling];
	rows = ALIGN((u64)height, m->mcu_h);
	if (rgb) {
		cwidth = 0;
		crows = 0;
		min_lstride = ALIGN(width, m->mcu_w) * 4;
		min_cstride = 0;
		chroma_bytes = 0;
		plane1_addr = job->luma;
		plane0_w = 4 * width;
		tile0_h = m->tile0_w * 4;
	} else if (yuv422) {
		cwidth = 0;
		crows = 0;
		min_lstride = ALIGN(width, m->mcu_w) * 2;
		min_cstride = 0;
		chroma_bytes = 0;
		plane1_addr = job->luma;
		plane0_w = 2 * width;
		tile0_h = m->tile0_w * 2;
	} else {
		min_lstride = width;
		plane1_addr = job->chroma;
		plane0_w = width;
		tile0_h = m->tile0_w;
		switch (job->subsampling) {
		case AJ_SUBSAMPLING_444:
			cwidth = 2 * width;
			crows = height;
			min_cstride = cwidth;
			chroma_bytes = (u64)job->chroma_stride * rows;
			break;
		case AJ_SUBSAMPLING_422:
			cwidth = ALIGN(width, 2);
			crows = height;
			min_cstride = cwidth;
			chroma_bytes = (u64)job->chroma_stride * rows;
			break;
		case AJ_SUBSAMPLING_GREY:
			cwidth = 0;
			crows = 0;
			min_cstride = 0;
			chroma_bytes = 0;
			break;
		default:
			cwidth = ALIGN(width, 2);
			crows = DIV_ROUND_UP(height, 2);
			min_cstride = cwidth;
			chroma_bytes = (u64)job->chroma_stride * (rows / 2);
			break;
		}
	}
	if (job->luma_stride < min_lstride || job->chroma_stride < min_cstride)
		return -EINVAL;
	if ((job->luma | plane1_addr) & 3 || job->output & 31 || !job->output_size)
		return -EINVAL;
	if (job->input_end < job->luma || job->input_end < plane1_addr ||
	    job->restart_interval > U16_MAX)
		return -EINVAL;

	luma_bytes = (u64)job->luma_stride *
		     (single_plane || job->subsampling == AJ_SUBSAMPLING_GREY ? rows : height);
	/* Validate every inclusive boundary before emitting any address word. */
	if (check_add_overflow(job->output, (u64)job->output_size - 1, &output_end) ||
	    check_add_overflow(job->luma, luma_bytes - 1, &luma_end) ||
	    (chroma_bytes && check_add_overflow(plane1_addr, chroma_bytes - 1, &chroma_end)) ||
	    ((job->luma | plane1_addr | (job->input_end | 7) | job->output |
	      output_end) & ~addr_mask))
		return -ERANGE;
	if (luma_end > job->input_end || (chroma_bytes && chroma_end > job->input_end))
		return -EINVAL;

	if (layout->t6050_job) {
		aj_build_t6050(&l, layout, job, m, output_end);
		return l.error ?: (l.n <= max ? l.n : -ENOSPC);
	}

	aj_put(&l, AJ_MODE, AJ_MODE_SETUP);
	aj_put(&l, AJ_MAIN_RUN, 0);
	aj_defaults(&l, layout, true);
	aj_put(&l, AJ_MODE, AJ_MODE_OPEN);

	aj_put(&l, AJ_ENCODE_ENABLE, 1);
	aj_put(&l, AJ_CODEC_MODE, 1);
	aj_put(&l, AJ_DECODE_ENABLE, 0);
	aj_put(&l, AJ_CODEC, m->codec);

	aj_put(&l, AJ_PX_USE_PLANE1, !single_plane && m->tile1_w);
	aj_put(&l, AJ_PX_MCUS_W, DIV_ROUND_UP(width, m->mcu_w));
	aj_put(&l, AJ_PX_MCUS_H, DIV_ROUND_UP(height, m->mcu_h));
	aj_put(&l, AJ_PX_PLANE0_WIDTH_M1, plane0_w - 1);
	aj_put(&l, AJ_PX_PLANE0_HEIGHT_M1, height - 1);
	aj_put(&l, AJ_PX_PLANE0_TILE_H, tile0_h);
	aj_put(&l, AJ_PX_PLANE0_TILE_V, m->tile0_h);
	aj_put(&l, AJ_PX_PLANE0_STRIDE, job->luma_stride);
	if (!single_plane && m->tile1_w) {
		aj_put(&l, AJ_PX_PLANE1_WIDTH_M1, cwidth - 1);
		aj_put(&l, AJ_PX_PLANE1_HEIGHT_M1, crows - 1);
		aj_put(&l, AJ_PX_PLANE1_TILE_H, m->tile1_w);
		aj_put(&l, AJ_PX_PLANE1_TILE_V, m->tile1_h);
		aj_put(&l, AJ_PX_PLANE1_STRIDE, job->chroma_stride);
	}
	if (rgb) {
		aj_put(&l, AJ_CHROMA_HALVE_H,
		       job->subsampling == AJ_SUBSAMPLING_422 ||
		       job->subsampling == AJ_SUBSAMPLING_420);
		aj_put(&l, AJ_CHROMA_HALVE_V,
		       job->subsampling == AJ_SUBSAMPLING_420);
	}
	aj_put(&l, layout->image_width, width);
	aj_put(&l, layout->image_height, height);

	aj_put_addr(&l, layout, layout->input_plane0, job->luma);
	aj_put_addr(&l, layout, layout->input_plane1, plane1_addr);
	/* The engine treats the end as inclusive of a whole 8-byte word. */
	aj_put_addr(&l, layout, layout->input_end, job->input_end | 7);
	aj_put_addr(&l, layout, layout->output_start0, job->output);
	aj_put_addr(&l, layout, layout->output_start1, job->output);
	aj_put_addr(&l, layout, layout->output_end, output_end);
	aj_put(&l, layout->pipe_limit0, m->pipe_limit0);
	aj_put(&l, layout->pipe_limit1, m->pipe_limit1);

	if (rgb) {
		u8 pos[4];

		for (unsigned int i = 0; i < ARRAY_SIZE(aj_enc_matrix); i++)
			aj_put(&l, layout->matrix_base + 4 * i, aj_enc_matrix[i]);
		aj_rgb_component_pos(job->pixfmt, pos);
		aj_put(&l, layout->encode_format, AJ_PIXEL_FORMAT_RGB888);
		aj_put(&l, layout->component_pos_base, pos[0]);
		aj_put(&l, layout->component_pos_base + 4, pos[1]);
		aj_put(&l, layout->component_pos_base + 8, pos[2]);
		aj_put(&l, layout->component_pos_base + 12, pos[3]);
		aj_put(&l, layout->convert_cs, 1);
	} else if (yuv422) {
		u8 pos[4];

		aj_yuv422_component_pos(job->pixfmt, pos);
		aj_put(&l, layout->encode_format, AJ_PIXEL_FORMAT_YUV_LINEAR);
		aj_put(&l, layout->component_pos_base, pos[0]);
		aj_put(&l, layout->component_pos_base + 4, pos[1]);
		aj_put(&l, layout->component_pos_base + 8, pos[2]);
		aj_put(&l, layout->component_pos_base + 12, pos[3]);
		aj_put(&l, layout->convert_cs, 0);
	} else {
		/* Two planes, Y then interleaved Cb, Cr; no colour conversion. */
		aj_put(&l, layout->encode_format, AJ_PIXEL_FORMAT_YUV_PLANES);
		aj_put(&l, layout->component_pos_base, 0);
		aj_put(&l, layout->component_pos_base + 4, 0);
		aj_put(&l, layout->component_pos_base + 8, 1);
		aj_put(&l, layout->component_pos_base + 12, 0);
		aj_put(&l, layout->convert_cs, 0);
	}

	aj_put(&l, layout->timeout, apple_jpeg_timeout(width, height));
	aj_put(&l, layout->prefetch_read, 1);
	aj_put(&l, layout->prefetch_write, 0);

	aj_put(&l, AJ_MODE, rgb ? (AJ_MODE_ENCODE | AJ_MODE_CSC) : AJ_MODE_ENCODE);
	aj_put(&l, AJ_JPEG_IO_FLAGS, AJ_IO_FLAGS_ORDER | m->io);
	aj_put(&l, AJ_JPEG_WIDTH, width);
	aj_put(&l, AJ_JPEG_HEIGHT, height);
	aj_put(&l, AJ_RST_INTERVAL, job->restart_interval);
	aj_put(&l, AJ_OUTPUT_FLAGS, 0);

	apple_jpeg_quant_tables(job->quality, luma, chroma);
	for (unsigned int i = 0; i < 16; i++) {
		aj_put(&l, AJ_QTBL(0) + 4 * i, get_unaligned_be32(&luma[4 * i]));
		aj_put(&l, AJ_QTBL(1) + 4 * i, get_unaligned_be32(&chroma[4 * i]));
	}
	aj_put(&l, AJ_QTBL_SEL, AJ_QTBL_SEL_LUMA_CHROMA);
	aj_put(&l, AJ_HUFFMAN_TABLE, AJ_HUFFMAN_BASELINE);

	aj_put(&l, AJ_MAIN_RUN, 1);
	aj_put(&l, AJ_COMMAND, 1);
	return l.error ?: (l.n <= max ? l.n : -ENOSPC);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_build_job);

/*
 * Decode output programming, from the public m1n1 JPEG experiment
 * (proxyclient/experiments/jpeg.py): per JPEG sampling and planar output
 * format, the tile of each output plane in one MCU (8-byte columns and
 * rows, plane 1 holding interleaved CbCr) and the chroma resampling.
 */
struct aj_dec_mode {
	u8 tile0_w, tile0_h;
	u8 tile1_w, tile1_h;
	u8 halve_h:1, halve_v:1, double_h:1, double_v:1;
};

/* [out][coded]; 4:0:0 JPEGs use the 4:4:4 row. */
static const struct aj_dec_mode aj_dec_modes[3][3] = {
	[AJ_SUBSAMPLING_420] = {
		[AJ_SUBSAMPLING_420] = { 2, 16, 2, 8 },
		[AJ_SUBSAMPLING_422] = { 2, 8, 2, 4, .halve_v = 1 },
		[AJ_SUBSAMPLING_444] = { 2, 8, 2, 4, .halve_h = 1, .halve_v = 1 },
	},
	[AJ_SUBSAMPLING_422] = {
		[AJ_SUBSAMPLING_420] = { 2, 16, 2, 16, .double_v = 1 },
		[AJ_SUBSAMPLING_422] = { 2, 8, 2, 8 },
		[AJ_SUBSAMPLING_444] = { 2, 8, 2, 8, .halve_h = 1 },
	},
	[AJ_SUBSAMPLING_444] = {
		[AJ_SUBSAMPLING_420] = { 2, 16, 4, 16, .double_h = 1, .double_v = 1 },
		[AJ_SUBSAMPLING_422] = { 2, 8, 4, 8, .double_h = 1 },
		[AJ_SUBSAMPLING_444] = { 1, 8, 2, 8 },
	},
};

static const u8 aj_dec_codec[] = {
	[AJ_SUBSAMPLING_420] = AJ_CODEC_420,
	[AJ_SUBSAMPLING_422] = AJ_CODEC_422,
	[AJ_SUBSAMPLING_444] = AJ_CODEC_444,
	[AJ_SUBSAMPLING_GREY] = AJ_CODEC_GREY,
};

static const u8 aj_dec_format[] = {
	[AJ_SUBSAMPLING_420] = AJ_DEC_FMT_420,
	[AJ_SUBSAMPLING_422] = AJ_DEC_FMT_422,
	[AJ_SUBSAMPLING_444] = AJ_DEC_FMT_444,
};

/* YCbCr to RGB, unused for YUV output; the reset value the experiment sets. */
static const u32 aj_dec_matrix[11] = {
	0x100, 0x0, 0x167, 0x100, 0xffffffa8, 0xffffff49, 0x100, 0x1c6, 0x0, 0x0, 0xffffff80,
};

/*
 * Check that a JPEG is one the engine decodes: baseline (SOF0), 8-bit,
 * YCbCr 4:2:0, 4:2:2, 4:4:4 or greyscale, one interleaved scan of every
 * component with tables the engine can select. The engine parses the
 * tables and restart markers itself.
 */
int apple_jpeg_parse_header(void *buf, size_t len, struct apple_jpeg_dec_header *hdr)
{
	struct v4l2_jpeg_scan_header scan = {};
	struct v4l2_jpeg_header h = { .scan = &scan };
	const struct v4l2_jpeg_frame_header *f = &h.frame;
	int ret;

	if (!buf || !hdr)
		return -EINVAL;
	ret = v4l2_jpeg_parse_header(buf, len, &h);
	if (ret < 0)
		return ret;
	if (!h.sof.start || !h.sos.start || h.sos.length < 3 || h.ecs_offset >= len)
		return -EINVAL;
	/* The segment references start after the two marker bytes. */
	if (h.sof.start[-1] != 0xc0 || f->precision != 8)
		return -EOPNOTSUPP;
	if (f->num_components != 1 && f->num_components != 3)
		return -EOPNOTSUPP;
	if (f->num_components == 1) {
		u8 hs = f->component[0].horizontal_sampling_factor;
		u8 vs = f->component[0].vertical_sampling_factor;

		if (!hs || !vs || hs > 4 || vs > 4)
			return -EINVAL;
	}
	for (unsigned int i = 0; i < f->num_components; i++) {
		for (unsigned int j = i + 1; j < f->num_components; j++)
			if (f->component[i].component_identifier ==
			    f->component[j].component_identifier)
				return -EINVAL;
	}
	if (f->num_components == 3 && h.app14_tf == V4L2_JPEG_APP14_TF_CMYK_RGB)
		return -EOPNOTSUPP;
	/* Baseline sequential scans require Ss=0, Se=63, Ah=0, Al=0. */
	if (h.sos.start[h.sos.length - 3] != 0 ||
	    h.sos.start[h.sos.length - 2] != 63 ||
	    h.sos.start[h.sos.length - 1] != 0)
		return -EOPNOTSUPP;
	switch (f->subsampling) {
	case V4L2_JPEG_CHROMA_SUBSAMPLING_420:
		hdr->coded = AJ_SUBSAMPLING_420;
		break;
	case V4L2_JPEG_CHROMA_SUBSAMPLING_422:
		hdr->coded = AJ_SUBSAMPLING_422;
		break;
	case V4L2_JPEG_CHROMA_SUBSAMPLING_444:
		hdr->coded = AJ_SUBSAMPLING_444;
		break;
	case V4L2_JPEG_CHROMA_SUBSAMPLING_GRAY:
		hdr->coded = AJ_SUBSAMPLING_GREY;
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (scan.num_components != f->num_components)
		return -EOPNOTSUPP;
	for (unsigned int i = 0; i < f->num_components; i++) {
		if (f->component[i].quantization_table_selector > 3 ||
		    scan.component[i].component_selector != f->component[i].component_identifier ||
		    scan.component[i].dc_entropy_coding_table_selector > 1 ||
		    scan.component[i].ac_entropy_coding_table_selector > 1)
			return -EOPNOTSUPP;
	}
	hdr->width = f->width;
	hdr->height = f->height;
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_parse_header);

/*
 * Decode is programmed for the legacy32, wide-address and T6050 layouts and
 * enabled where it was verified.
 */
bool apple_jpeg_can_decode(const struct apple_jpeg_variant *variant,
			   enum apple_jpeg_subsampling coded,
			   enum apple_jpeg_subsampling out)
{
	const struct apple_jpeg_reg_layout *layout;

	if (!variant || !variant->layout)
		return false;
	layout = variant->layout;
	if (!variant->decode || !layout->decode_block_base)
		return false;
	if (coded > AJ_SUBSAMPLING_GREY)
		return false;
	if (out == AJ_SUBSAMPLING_GREY)
		return apple_jpeg_has_dec_grey(layout);
	return out <= AJ_SUBSAMPLING_444;
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_can_decode);

bool apple_jpeg_can_decode_pixfmt(const struct apple_jpeg_variant *variant,
				  enum apple_jpeg_subsampling coded,
				  enum apple_jpeg_pixel_format pixfmt)
{
	const struct apple_jpeg_reg_layout *layout;

	if (!variant || !variant->layout)
		return false;
	layout = variant->layout;
	if (!variant->decode || !layout->decode_block_base)
		return false;
	if (coded > AJ_SUBSAMPLING_GREY)
		return false;
	if (pixfmt == AJ_PIXFMT_YUV_PLANAR)
		return true;
	if (apple_jpeg_pixfmt_is_rgb(pixfmt))
		return apple_jpeg_has_rgb(layout) && apple_jpeg_pixfmt_can_decode(pixfmt);
	if (apple_jpeg_pixfmt_is_yuv422_packed(pixfmt))
		return apple_jpeg_has_yuv422_packed(layout) &&
		       apple_jpeg_pixfmt_can_decode(pixfmt);
	return false;
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_can_decode_pixfmt);

static void aj_dec_single_plane_layout(u32 width, u32 height,
				       enum apple_jpeg_subsampling coded,
				       u8 scale_shift, u32 bpp, u32 stride,
				       struct apple_jpeg_dec_layout *l)
{
	u32 out_w, out_h, row_align;
	u64 cw, ch, min_bpl, bpl, size;

	if (!l)
		return;
	if (scale_shift > AJ_DEC_SCALE_MAX_SHIFT)
		scale_shift = 0;
	out_w = apple_jpeg_scaled_dim(width, scale_shift);
	out_h = apple_jpeg_scaled_dim(height, scale_shift);
	row_align = apple_jpeg_mcu_rows(coded) >> scale_shift;
	cw = ALIGN((u64)out_w, 16);
	ch = ALIGN((u64)out_h, row_align);
	l->coded_width = min_t(u64, cw, U32_MAX);
	l->coded_height = min_t(u64, ch, U32_MAX);
	if (check_mul_overflow(cw, (u64)bpp, &min_bpl))
		min_bpl = U32_MAX;
	bpl = max_t(u64, min_bpl, ALIGN((u64)stride, 16ULL * bpp));
	if (bpl > U32_MAX)
		bpl = U32_MAX;
	if (check_mul_overflow(bpl, ch, &size))
		size = U32_MAX;
	l->bytesperline = bpl;
	l->chroma_stride = 0;
	l->chroma_offset = 0;
	l->sizeimage = min_t(u64, size, U32_MAX);
}

void apple_jpeg_dec_rgb_layout_scaled_stride(u32 width, u32 height,
					     enum apple_jpeg_subsampling coded,
					     u8 scale_shift, u32 stride,
					     struct apple_jpeg_dec_layout *l)
{
	aj_dec_single_plane_layout(width, height, coded, scale_shift, 4, stride, l);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_rgb_layout_scaled_stride);

void apple_jpeg_dec_rgb_layout_scaled(u32 width, u32 height,
				      enum apple_jpeg_subsampling coded,
				      u8 scale_shift,
				      struct apple_jpeg_dec_layout *l)
{
	apple_jpeg_dec_rgb_layout_scaled_stride(width, height, coded, scale_shift, 0, l);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_rgb_layout_scaled);

void apple_jpeg_dec_rgb_layout(u32 width, u32 height,
			       enum apple_jpeg_subsampling coded,
			       struct apple_jpeg_dec_layout *l)
{
	apple_jpeg_dec_rgb_layout_scaled(width, height, coded, 0, l);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_rgb_layout);

void apple_jpeg_dec_yuv422_layout_scaled_stride(u32 width, u32 height,
						enum apple_jpeg_subsampling coded,
						u8 scale_shift, u32 stride,
						struct apple_jpeg_dec_layout *l)
{
	aj_dec_single_plane_layout(width, height, coded, scale_shift, 2, stride, l);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_yuv422_layout_scaled_stride);

void apple_jpeg_dec_yuv422_layout_scaled(u32 width, u32 height,
					 enum apple_jpeg_subsampling coded,
					 u8 scale_shift,
					 struct apple_jpeg_dec_layout *l)
{
	apple_jpeg_dec_yuv422_layout_scaled_stride(width, height, coded, scale_shift, 0, l);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_yuv422_layout_scaled);

void apple_jpeg_dec_yuv422_layout(u32 width, u32 height,
				  enum apple_jpeg_subsampling coded,
				  struct apple_jpeg_dec_layout *l)
{
	apple_jpeg_dec_yuv422_layout_scaled(width, height, coded, 0, l);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_yuv422_layout);

void apple_jpeg_dec_layout_scaled_stride(u32 width, u32 height,
					 enum apple_jpeg_subsampling coded,
					 enum apple_jpeg_subsampling out,
					 u8 scale_shift, u32 stride,
					 struct apple_jpeg_dec_layout *l)
{
	u32 out_w, out_h, row_align;
	u64 cw, ch, bpl, coff, cstride, cbytes, size;

	if (!l)
		return;
	if (out == AJ_SUBSAMPLING_GREY) {
		aj_dec_single_plane_layout(width, height, coded, scale_shift, 1, stride, l);
		return;
	}
	if (scale_shift > AJ_DEC_SCALE_MAX_SHIFT)
		scale_shift = 0;
	out_w = apple_jpeg_scaled_dim(width, scale_shift);
	out_h = apple_jpeg_scaled_dim(height, scale_shift);
	row_align = apple_jpeg_mcu_rows(coded) >> scale_shift;
	/*
	 * Keep coded_height even for all planar YUV outputs: NV12 requires an
	 * even height, and with 16-byte-aligned luma strides an even height
	 * guarantees chroma_offset (bpl * ch) is always 32-byte aligned as the
	 * decoder DMA requires.
	 */
	if (row_align < 2)
		row_align = 2;
	cw = ALIGN((u64)out_w, 16);
	ch = ALIGN((u64)out_h, row_align);
	l->coded_width = min_t(u64, cw, U32_MAX);
	l->coded_height = min_t(u64, ch, U32_MAX);
	bpl = max_t(u64, cw, ALIGN((u64)stride, 16));
	if (bpl > U32_MAX)
		bpl = U32_MAX;
	l->bytesperline = bpl;
	if (check_mul_overflow(bpl, ch, &coff) || coff > U32_MAX)
		coff = U32_MAX;
	l->chroma_offset = coff;
	switch (out) {
	case AJ_SUBSAMPLING_420:
		cstride = bpl;
		if (check_mul_overflow(cstride, ch / 2, &cbytes) ||
		    check_add_overflow(coff, cbytes, &size))
			size = U32_MAX;
		break;
	case AJ_SUBSAMPLING_444:
		if (check_mul_overflow(bpl, 2ULL, &cstride))
			cstride = U32_MAX;
		if (check_mul_overflow(cstride, ch, &cbytes) ||
		    check_add_overflow(coff, cbytes, &size))
			size = U32_MAX;
		break;
	default:
		cstride = bpl;
		if (check_mul_overflow(cstride, ch, &cbytes) ||
		    check_add_overflow(coff, cbytes, &size))
			size = U32_MAX;
		break;
	}
	l->chroma_stride = min_t(u64, cstride, U32_MAX);
	l->sizeimage = min_t(u64, size, U32_MAX);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_layout_scaled_stride);

void apple_jpeg_dec_layout_scaled(u32 width, u32 height,
				  enum apple_jpeg_subsampling coded,
				  enum apple_jpeg_subsampling out,
				  u8 scale_shift,
				  struct apple_jpeg_dec_layout *l)
{
	apple_jpeg_dec_layout_scaled_stride(width, height, coded, out, scale_shift, 0, l);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_layout_scaled);

void apple_jpeg_dec_layout(u32 width, u32 height, enum apple_jpeg_subsampling coded,
			   enum apple_jpeg_subsampling out, struct apple_jpeg_dec_layout *l)
{
	apple_jpeg_dec_layout_scaled(width, height, coded, out, 0, l);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_dec_layout);

/*
 * T6050/T8142/T8152 decode job. Keeps the reset/DMA-ID pipe limits (0x0b8/0x0bc)
 * intact, omits the removed plane-size (0x064/0x068/0x078/0x07c) and legacy
 * colour-matrix (0x0e8..0x110) writes, programs image dimensions (0x258/0x25c),
 * decode output dimensions (0x360/0x364), 0x08c and IO flag bit 7, and emits
 * every low DMA address word before the high ones.
 */
static void aj_build_t6050_decode(struct aj_list *l,
				  const struct apple_jpeg_reg_layout *layout,
				  const struct apple_jpeg_dec_job *job,
				  const struct aj_dec_mode *m, u64 input_end,
				  u32 mcu_w, u32 mcu_h, u32 mcus_w, u32 mcus_h,
				  u32 right, u32 bottom)
{
	const struct apple_jpeg_write addr[] = {
		{ layout->input_plane0, lower_32_bits(job->input) },
		{ layout->input_plane1, lower_32_bits(job->input) },
		{ layout->input_end, lower_32_bits(input_end) },
		{ layout->output_start0, lower_32_bits(job->luma) },
		{ layout->output_start1, lower_32_bits(job->chroma) },
		{ layout->output_end, lower_32_bits(job->output_end) },
	};
	const u64 high[] = {
		job->input, job->input, input_end,
		job->luma, job->chroma, job->output_end,
	};
	u32 width = job->width;
	u32 height = job->height;
	u32 base = layout->decode_block_base;

	aj_put(l, AJ_MODE, AJ_MODE_SETUP);
	aj_put(l, AJ_MAIN_RUN, 0);
	aj_defaults(l, layout, false);
	aj_put(l, AJ_MODE, AJ_MODE_OPEN);

	aj_put(l, AJ_DECODE_ENABLE, 1);
	aj_put(l, AJ_CODEC_MODE, 0);
	aj_put(l, AJ_ENCODE_ENABLE, 0);
	aj_put(l, AJ_CODEC, aj_dec_codec[job->coded]);
	aj_put(l, layout->image_width, width);
	aj_put(l, layout->image_height, height);
	aj_put(l, AJ_T6050_DEC_WIDTH, width);
	aj_put(l, AJ_T6050_DEC_HEIGHT, height);
	aj_put(l, AJ_T6050_PX_MODE, aj_dec_codec[job->out]);
	aj_put(l, base + AJ_DEC_PIXEL_FORMAT, aj_dec_format[job->out]);

	aj_put(l, AJ_PX_USE_PLANE1, 1);
	aj_put(l, layout->timeout, apple_jpeg_timeout(width, height));

	aj_put(l, base + AJ_DEC_MCUS_W, mcus_w);
	aj_put(l, base + AJ_DEC_MCUS_H, mcus_h);
	aj_put(l, base + AJ_DEC_RIGHT_PIXELS, right);
	aj_put(l, base + AJ_DEC_BOTTOM_PIXELS, bottom);
	aj_put(l, base + AJ_DEC_RIGHT_SAMPLES, DIV_ROUND_UP(right, mcu_w / 8));
	aj_put(l, base + AJ_DEC_BOTTOM_SAMPLES, DIV_ROUND_UP(bottom, mcu_h / 8));
	aj_put(l, base + AJ_DEC_SCALE, 0);

	aj_put(l, AJ_PX_MCUS_H, mcus_h);
	aj_put(l, AJ_PX_MCUS_W, DIV_ROUND_UP(width, job->out == AJ_SUBSAMPLING_444 ?
						    mcu_w : 16));
	aj_put(l, AJ_PX_PLANE0_TILE_H, m->tile0_w);
	aj_put(l, AJ_PX_PLANE0_TILE_V, m->tile0_h);
	aj_put(l, AJ_PX_PLANE1_TILE_H, m->tile1_w);
	aj_put(l, AJ_PX_PLANE1_TILE_V, m->tile1_h);
	aj_put(l, AJ_CHROMA_HALVE_H, m->halve_h && job->coded != AJ_SUBSAMPLING_GREY);
	aj_put(l, AJ_CHROMA_HALVE_V, m->halve_v);
	aj_put(l, AJ_CHROMA_DOUBLE_H, m->double_h);
	aj_put(l, AJ_CHROMA_DOUBLE_V, m->double_v);

	/* Every low address word, then every high one. */
	for (unsigned int i = 0; i < ARRAY_SIZE(addr); i++)
		aj_put(l, addr[i].offset, addr[i].value);
	for (unsigned int i = 0; i < ARRAY_SIZE(addr); i++)
		aj_put(l, addr[i].offset + 4, upper_32_bits(high[i]));
	aj_put(l, AJ_PX_PLANE0_STRIDE, job->luma_stride);
	aj_put(l, AJ_PX_PLANE1_STRIDE, job->chroma_stride);

	aj_put(l, layout->prefetch_read, 0);
	aj_put(l, layout->prefetch_write, 1);
	aj_put(l, AJ_T6050_PRE_ENCODE, 0);

	aj_put(l, AJ_MODE, AJ_MODE_DECODE);
	aj_put(l, AJ_DEC_STREAM_CTRL, AJ_DEC_STREAM_CTRL_BASELINE);
	aj_put(l, AJ_JPEG_IO_FLAGS, AJ_IO_FLAGS_T6050 | AJ_IO_FLAGS_ORDER |
	       AJ_IO_FLAGS_DECODE | AJ_IO_FLAGS_FROM_STREAM);
	aj_put(l, AJ_MAIN_RUN, 1);
	aj_put(l, AJ_COMMAND, 1);
}

/* Every register write of one decode, in order, ending with the start command. */
int apple_jpeg_build_decode(const struct apple_jpeg_variant *variant,
			    const struct apple_jpeg_dec_job *job,
			    struct apple_jpeg_write *w, unsigned int max)
{
	const struct apple_jpeg_reg_layout *layout;
	bool rgb = false, yuv422 = false, grey = false, single_plane;
	bool planar_chroma_halve, chroma_halve_v;
	enum apple_jpeg_subsampling mode_coded, mode_out;
	u32 width, height, out_w, out_h, base;
	u64 addr_mask, input_end, dec_h, chroma_rows;
	u64 luma_bytes, chroma_bytes, luma_next, chroma_end, luma_end;
	struct aj_list l = { .w = w, .max = max };
	const struct aj_dec_mode *m;
	u32 mcu_w, mcu_h, mcus_w, mcus_h, px_mcus_w, right, bottom, cwidth = 0, crows = 0;
	u32 tile0_w, tile0_h, tile1_h = 0, plane0_w, min_luma_stride, min_chroma_stride = 0;
	u32 dec_fmt;

	if (!variant || !variant->layout || !job || (!w && max))
		return -EINVAL;
	layout = variant->layout;
	width = job->width;
	height = job->height;
	base = layout->decode_block_base;
	addr_mask = DMA_BIT_MASK(layout->dma_addr_bits);

	if (!width || !height || width > U16_MAX || height > U16_MAX)
		return -EINVAL;
	if (job->scale_shift > AJ_DEC_SCALE_MAX_SHIFT)
		return -EINVAL;
	if (job->scale_shift && !apple_jpeg_has_dec_scale(layout))
		return -EOPNOTSUPP;
	if (job->pixfmt == AJ_PIXFMT_YUV_PLANAR) {
		if (!apple_jpeg_can_decode(variant, job->coded, job->out))
			return -EOPNOTSUPP;
		grey = job->out == AJ_SUBSAMPLING_GREY;
	} else if (apple_jpeg_pixfmt_is_rgb(job->pixfmt)) {
		if (!apple_jpeg_can_decode_pixfmt(variant, job->coded, job->pixfmt))
			return -EOPNOTSUPP;
		rgb = true;
	} else if (apple_jpeg_pixfmt_is_yuv422_packed(job->pixfmt)) {
		if (!apple_jpeg_can_decode_pixfmt(variant, job->coded, job->pixfmt))
			return -EOPNOTSUPP;
		yuv422 = true;
	} else {
		return -EINVAL;
	}
	single_plane = rgb || yuv422 || grey;
	mode_coded = min(job->coded, AJ_SUBSAMPLING_444);
	if (rgb)
		mode_out = AJ_SUBSAMPLING_444;
	else if (yuv422)
		mode_out = AJ_SUBSAMPLING_422;
	else if (grey)
		mode_out = mode_coded;
	else
		mode_out = job->out;
	m = &aj_dec_modes[mode_out][mode_coded];
	mcu_w = apple_jpeg_mcu_cols(job->coded);
	mcu_h = apple_jpeg_mcu_rows(job->coded);
	mcus_w = DIV_ROUND_UP(width, mcu_w);
	mcus_h = DIV_ROUND_UP(height, mcu_h);
	out_w = apple_jpeg_scaled_dim(width, job->scale_shift);
	out_h = apple_jpeg_scaled_dim(height, job->scale_shift);
	px_mcus_w = DIV_ROUND_UP(out_w, (rgb || grey || mode_out == AJ_SUBSAMPLING_444) ?
				 mcu_w : 16);
	right = width - (mcus_w - 1) * mcu_w;
	bottom = height - (mcus_h - 1) * mcu_h;
	tile0_w = rgb ? m->tile0_w * 4 : (yuv422 ? m->tile0_w * 2 : m->tile0_w);
	tile0_h = m->tile0_h >> job->scale_shift;
	/*
	 * At 1/8 scale, an 8-row MCU (4:2:2, 4:4:4, or greyscale) produces a
	 * single row per MCU, so per-MCU vertical chroma halving cannot halve
	 * it to 4:2:0. Disable CHROMA_HALVE_V and enable post-image planar
	 * chroma halving instead.
	 */
	planar_chroma_halve = !single_plane && job->out == AJ_SUBSAMPLING_420 &&
			      job->coded != AJ_SUBSAMPLING_420 &&
			      job->scale_shift == AJ_DEC_SCALE_MAX_SHIFT;
	if (!single_plane) {
		tile1_h = planar_chroma_halve ? 1 : (m->tile1_h >> job->scale_shift);
		chroma_halve_v = planar_chroma_halve ? false : m->halve_v;
	} else {
		chroma_halve_v = false;
	}
	dec_h = (u64)mcus_h * tile0_h;

	if (single_plane) {
		if (rgb) {
			min_luma_stride = ALIGN(out_w, 16) * 4;
			plane0_w = 4 * out_w;
			dec_fmt = AJ_DEC_FMT_RGBA8888;
		} else if (yuv422) {
			min_luma_stride = ALIGN(out_w, 16) * 2;
			plane0_w = ALIGN(out_w, 2) * 2;
			dec_fmt = AJ_DEC_FMT_YUV422_LINEAR;
		} else {
			min_luma_stride = ALIGN(out_w, 16);
			plane0_w = out_w;
			dec_fmt = aj_dec_format[mode_coded];
		}
		if (job->luma_stride < min_luma_stride)
			return -EINVAL;
		if ((job->luma | job->input) & 31 || job->input_size < 4)
			return -EINVAL;
		if (job->output_end < job->luma)
			return -EINVAL;
		luma_bytes = (u64)job->luma_stride * dec_h;
		if (check_add_overflow(job->input, (u64)job->input_size - 1, &input_end) ||
		    check_add_overflow(job->luma, luma_bytes - 1, &luma_end) ||
		    ((job->input | input_end | job->luma | job->output_end) & ~addr_mask))
			return -ERANGE;
		if (job->output_end < luma_end)
			return -EINVAL;
	} else {
		dec_fmt = aj_dec_format[job->out];
		plane0_w = out_w;
		min_chroma_stride = px_mcus_w * m->tile1_w * 8;
		cwidth = job->out == AJ_SUBSAMPLING_444 ? 2 * out_w : ALIGN(out_w, 2);
		crows = job->out == AJ_SUBSAMPLING_420 ? DIV_ROUND_UP(out_h, 2) : out_h;

		if (job->luma_stride < ALIGN(out_w, 16) ||
		    job->chroma_stride < min_chroma_stride)
			return -EINVAL;
		if ((job->luma | job->chroma | job->input) & 31 || job->input_size < 4)
			return -EINVAL;
		if (job->output_end < job->chroma || job->chroma < job->luma)
			return -EINVAL;
		luma_bytes = (u64)job->luma_stride * dec_h;
		chroma_rows = job->out == AJ_SUBSAMPLING_420 ?
			      DIV_ROUND_UP_ULL(dec_h, 2) : dec_h;
		chroma_bytes = (u64)job->chroma_stride * chroma_rows;
		if (check_add_overflow(job->input, (u64)job->input_size - 1, &input_end) ||
		    check_add_overflow(job->luma, luma_bytes, &luma_next) ||
		    check_add_overflow(job->chroma, chroma_bytes - 1, &chroma_end) ||
		    ((job->input | input_end | job->luma | job->chroma |
		      job->output_end) & ~addr_mask))
			return -ERANGE;
		if (job->chroma < luma_next || job->output_end < chroma_end)
			return -EINVAL;
	}

	if (layout->t6050_job) {
		aj_build_t6050_decode(&l, layout, job, m, input_end, mcu_w, mcu_h,
				      mcus_w, mcus_h, right, bottom);
		return l.error ?: (l.n <= max ? l.n : -ENOSPC);
	}

	aj_put(&l, AJ_MODE, AJ_MODE_SETUP);
	aj_put(&l, AJ_MAIN_RUN, 0);
	aj_defaults(&l, layout, false);
	aj_put(&l, AJ_MODE, AJ_MODE_OPEN);

	aj_put(&l, AJ_DECODE_ENABLE, 1);
	aj_put(&l, AJ_CODEC_MODE, 0);
	aj_put(&l, AJ_ENCODE_ENABLE, 0);
	aj_put(&l, AJ_CODEC, aj_dec_codec[job->coded]);
	aj_put(&l, base + AJ_DEC_PIXEL_FORMAT, dec_fmt);
	if (rgb) {
		bool rgba = job->pixfmt == AJ_PIXFMT_RGBA32 ||
			    job->pixfmt == AJ_PIXFMT_RGBX32;
		bool has_alpha = job->pixfmt == AJ_PIXFMT_ABGR32 ||
				 job->pixfmt == AJ_PIXFMT_RGBA32;

		aj_put(&l, base + AJ_DEC_RGBA_ORDER,
		       rgba ? AJ_DEC_RGBA_ORDER_RGBA : AJ_DEC_RGBA_ORDER_BGRA);
		aj_put(&l, base + AJ_DEC_RGBA_ALPHA, has_alpha ? job->alpha : 0xff);
	} else if (yuv422) {
		aj_put(&l, base + AJ_DEC_YUV422_ORDER,
		       job->pixfmt == AJ_PIXFMT_YUYV ?
		       AJ_DEC_YUV422_ORDER_YUYV : AJ_DEC_YUV422_ORDER_UYVY);
	}

	aj_put(&l, AJ_PX_USE_PLANE1, !single_plane);
	aj_put(&l, AJ_PX_PLANE0_WIDTH_M1, plane0_w - 1);
	aj_put(&l, AJ_PX_PLANE0_HEIGHT_M1, out_h - 1);
	if (!single_plane) {
		aj_put(&l, AJ_PX_PLANE1_WIDTH_M1, cwidth - 1);
		aj_put(&l, AJ_PX_PLANE1_HEIGHT_M1, crows - 1);
	}
	aj_put(&l, layout->timeout, apple_jpeg_timeout(width, height));
	aj_put(&l, layout->pipe_limit0, 0x1f);
	aj_put(&l, layout->pipe_limit1, 1);

	aj_put(&l, base + AJ_DEC_MCUS_W, mcus_w);
	aj_put(&l, base + AJ_DEC_MCUS_H, mcus_h);
	aj_put(&l, base + AJ_DEC_RIGHT_PIXELS, right);
	aj_put(&l, base + AJ_DEC_BOTTOM_PIXELS, bottom);
	aj_put(&l, base + AJ_DEC_RIGHT_SAMPLES, DIV_ROUND_UP(right, mcu_w / 8));
	aj_put(&l, base + AJ_DEC_BOTTOM_SAMPLES, DIV_ROUND_UP(bottom, mcu_h / 8));

	aj_put(&l, AJ_PX_MCUS_H, mcus_h);
	aj_put(&l, AJ_PX_MCUS_W, px_mcus_w);
	aj_put(&l, AJ_PX_PLANE0_TILE_H, tile0_w);
	aj_put(&l, AJ_PX_PLANE0_TILE_V, tile0_h);
	if (!single_plane) {
		aj_put(&l, AJ_PX_PLANE1_TILE_H, m->tile1_w);
		aj_put(&l, AJ_PX_PLANE1_TILE_V, tile1_h);
	}
	aj_put(&l, AJ_CHROMA_HALVE_H, m->halve_h && job->coded != AJ_SUBSAMPLING_GREY);
	aj_put(&l, AJ_CHROMA_HALVE_V, chroma_halve_v);
	aj_put(&l, AJ_CHROMA_DOUBLE_H, m->double_h);
	aj_put(&l, AJ_CHROMA_DOUBLE_V, m->double_v);

	for (unsigned int i = 0; i < ARRAY_SIZE(aj_dec_matrix); i++)
		aj_put(&l, layout->matrix_base + 4 * i, aj_dec_matrix[i]);
	aj_put(&l, base + AJ_DEC_SCALE, job->scale_shift);
	if (planar_chroma_halve)
		aj_put(&l, base + AJ_DEC_PLANAR_CHROMA_HALVING, 1);

	aj_put_addr(&l, layout, layout->input_plane0, job->input);
	aj_put_addr(&l, layout, layout->input_plane1, job->input);
	aj_put_addr(&l, layout, layout->input_end, input_end);
	aj_put_addr(&l, layout, layout->output_start0, job->luma);
	aj_put_addr(&l, layout, layout->output_start1, single_plane ? job->luma : job->chroma);
	aj_put_addr(&l, layout, layout->output_end, job->output_end);
	aj_put(&l, AJ_PX_PLANE0_STRIDE, job->luma_stride);
	if (!single_plane)
		aj_put(&l, AJ_PX_PLANE1_STRIDE, job->chroma_stride);

	aj_put(&l, layout->prefetch_read, 0);
	aj_put(&l, layout->prefetch_write, 1);

	aj_put(&l, AJ_MODE, rgb ? (AJ_MODE_DECODE | AJ_MODE_CSC) : AJ_MODE_DECODE);
	aj_put(&l, AJ_DEC_STREAM_CTRL, AJ_DEC_STREAM_CTRL_BASELINE);
	aj_put(&l, AJ_JPEG_IO_FLAGS, AJ_IO_FLAGS_ORDER | AJ_IO_FLAGS_DECODE |
	       AJ_IO_FLAGS_FROM_STREAM);
	aj_put(&l, AJ_MAIN_RUN, 1);
	aj_put(&l, AJ_COMMAND, 1);
	return l.error ?: (l.n <= max ? l.n : -ENOSPC);
}
EXPORT_SYMBOL_IF_KUNIT(apple_jpeg_build_decode);
