// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for Apple JPEG identity matching, encode and decode job programming. */
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/anon_inodes.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "apple-jpeg-hw.h"

static void apple_jpeg_hwrev_test(struct kunit *test)
{
	/* The stepping nibble (bits 15:12) is ignored. */
	KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8140, 0x110000));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8140, 0x11f000));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8140, 0x110001));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8140, 0xd1013));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8140, 0));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8140, U32_MAX));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t6041, 0x110000));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t6041, 0x101008));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t6041, 0x10f008));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t6041, 0x101009));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8140, 0x101008));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t6050, 0x111010));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t6050, 0x110000));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8140, 0x111010));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8152, 0x120008));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8152, 0x121008));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t8152, 0x111010));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(NULL, 0x110000));
}

static void apple_jpeg_quant_test(struct kunit *test)
{
	u8 luma[64], chroma[64];

	/* Quality 50 is the Annex K table itself. */
	apple_jpeg_quant_tables(50, luma, chroma);
	KUNIT_EXPECT_EQ(test, luma[0], 16);
	KUNIT_EXPECT_EQ(test, luma[63], 99);
	KUNIT_EXPECT_EQ(test, chroma[0], 17);
	/* Quality 75 halves it, rounding to nearest. */
	apple_jpeg_quant_tables(75, luma, chroma);
	KUNIT_EXPECT_EQ(test, luma[0], 8);
	KUNIT_EXPECT_EQ(test, luma[1], 6);	/* 11 * 50 / 100 = 5.5 */
	KUNIT_EXPECT_EQ(test, chroma[63], 50);
	/* The extremes clamp to 1..255. */
	apple_jpeg_quant_tables(100, luma, chroma);
	KUNIT_EXPECT_EQ(test, luma[0], 1);
	apple_jpeg_quant_tables(1, luma, chroma);
	KUNIT_EXPECT_EQ(test, luma[0], 255);
	KUNIT_EXPECT_EQ(test, chroma[63], 255);
}

static struct apple_jpeg_job apple_jpeg_test_job(void)
{
	return (struct apple_jpeg_job){
		.width = 1920, .height = 1080,
		.luma_stride = 1920, .chroma_stride = 1920,
		.luma = 0x10000100000ULL, .chroma = 0x10000400000ULL,
		.input_end = 0x100004fffffULL,
		.output = 0x10001000000ULL, .output_size = 0x800000,
		.quality = 75,
	};
}

static u32 apple_jpeg_last(const struct apple_jpeg_write *w, int n, u32 offset)
{
	u32 value = 0xdeadbeef;

	for (int i = 0; i < n; i++)
		if (w[i].offset == offset)
			value = w[i].value;
	return value;
}

/* The first write to @offset at or after @from, or -1. */
static int apple_jpeg_index(const struct apple_jpeg_write *w, int n, int from, u32 offset)
{
	for (int i = from; i < n; i++)
		if (w[i].offset == offset)
			return i;
	return -1;
}

static void apple_jpeg_job_420_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	struct apple_jpeg_job job = apple_jpeg_test_job();
	int n;

	KUNIT_ASSERT_NOT_NULL(test, w);
	n = apple_jpeg_build_job(apple_jpeg_t8140.layout, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	/* Mode opens first; the start command is the very last write. */
	KUNIT_EXPECT_EQ(test, w[0].offset, AJ_MODE);
	KUNIT_EXPECT_EQ(test, w[0].value, AJ_MODE_SETUP);
	KUNIT_EXPECT_EQ(test, w[n - 2].offset, AJ_MAIN_RUN);
	KUNIT_EXPECT_EQ(test, w[n - 2].value, 1);
	KUNIT_EXPECT_EQ(test, w[n - 1].offset, AJ_COMMAND);
	KUNIT_EXPECT_EQ(test, w[n - 1].value, 1);

	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), AJ_CODEC_420);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W), 120);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H), 68);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V), 16);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_HEIGHT_M1), 539);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x090), 0x00100000);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x090 + 4), 0x100);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0b0), 0x004fffff);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0d0), 0x01000000);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0e0), 0x017fffff);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0b8), 3);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS), 0x32);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x1c0), 0x03000000);	/* floor */
	/* Table slot 0 holds luma 8, 6, 5, 8 at quality 75, MSB first. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL(0)), 0x08060508);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL_SEL), 0x14);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_IRQ_MASK), 0xff);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x19c), 1);
}

static void apple_jpeg_job_422_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	struct apple_jpeg_job job = apple_jpeg_test_job();
	int n;

	KUNIT_ASSERT_NOT_NULL(test, w);
	job.subsampling = AJ_SUBSAMPLING_422;
	job.width = 641;	/* odd width: chroma rounds up */
	job.luma_stride = 656;
	job.chroma_stride = 656;
	n = apple_jpeg_build_job(apple_jpeg_t8140.layout, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), AJ_CODEC_422);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W), 41);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H), 135);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_WIDTH_M1), 641);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_HEIGHT_M1), 1079);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0b8), 8);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0bc), 2);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS), 0x31);
	/* Large pictures get three cycles per input byte. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_timeout(8192, 8192), 3 * 8192 * 8192);
}

static void apple_jpeg_job_444_test(struct kunit *test)
{
	const struct apple_jpeg_reg_layout *layouts[] = {
		apple_jpeg_t8140.layout, apple_jpeg_t6000.layout,
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);
	for (unsigned int i = 0; i < ARRAY_SIZE(layouts); i++) {
		const struct apple_jpeg_reg_layout *l = layouts[i];
		struct apple_jpeg_layout rl;
		struct apple_jpeg_job job = apple_jpeg_test_job();
		int n;

		job.width = 641;
		job.height = 481;
		job.subsampling = AJ_SUBSAMPLING_444;
		apple_jpeg_raw_layout(job.width, job.height, AJ_SUBSAMPLING_444, &rl);
		job.luma_stride = rl.bytesperline;
		job.chroma_stride = rl.chroma_stride;
		job.luma = l->dma_addr_bits == 32 ? 0x100000 : 0x10000100000ULL;
		job.chroma = job.luma + rl.chroma_offset;
		job.input_end = job.luma + rl.sizeimage - 1;
		job.output = l->dma_addr_bits == 32 ? 0x1000000 : 0x10001000000ULL;

		n = apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_444);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_USE_PLANE1), 1U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W), 81U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H), 61U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_WIDTH_M1), 640U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_HEIGHT_M1), 480U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_H), 1U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V), 8U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_WIDTH_M1), 1281U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_HEIGHT_M1), 480U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_TILE_H), 2U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_TILE_V), 8U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_STRIDE),
				rl.chroma_stride);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->pipe_limit0), 0xcU);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->pipe_limit1), 2U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS),
				(u32)(AJ_IO_FLAGS_ORDER | AJ_IO_FLAGS_444));
		KUNIT_EXPECT_EQ(test, w[n - 1].offset, (u32)AJ_COMMAND);

		/* NV24 chroma stride must cover 2 * width; input_end must cover chroma. */
		job.chroma_stride = 2 * job.width - 1;
		KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.chroma_stride = rl.chroma_stride;
		job.input_end--;
		KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES),
				-EINVAL);
	}
}

static void apple_jpeg_job_grey_test(struct kunit *test)
{
	const struct apple_jpeg_reg_layout *layouts[] = {
		apple_jpeg_t8140.layout, apple_jpeg_t6000.layout,
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);
	for (unsigned int i = 0; i < ARRAY_SIZE(layouts); i++) {
		const struct apple_jpeg_reg_layout *l = layouts[i];
		struct apple_jpeg_layout rl;
		struct apple_jpeg_job job = apple_jpeg_test_job();
		int n, open_idx;

		job.width = 642;
		job.height = 481;
		job.subsampling = AJ_SUBSAMPLING_GREY;
		apple_jpeg_raw_layout(job.width, job.height, AJ_SUBSAMPLING_GREY, &rl);
		job.luma_stride = rl.bytesperline;
		job.chroma_stride = 0;
		job.luma = l->dma_addr_bits == 32 ? 0x100000 : 0x10000100000ULL;
		job.chroma = job.luma;
		job.input_end = job.luma + rl.sizeimage - 1;
		job.output = l->dma_addr_bits == 32 ? 0x1000000 : 0x10001000000ULL;

		n = apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_GREY);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_USE_PLANE1), 0U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W), 81U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H), 61U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_WIDTH_M1), 641U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_HEIGHT_M1), 480U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_H), 1U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V), 8U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->pipe_limit0), 0xbU);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->pipe_limit1), 2U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS),
				(u32)(AJ_IO_FLAGS_ORDER | AJ_IO_FLAGS_GREY));
		KUNIT_EXPECT_EQ(test, w[n - 1].offset, (u32)AJ_COMMAND);

		/* Plane-1 geometry/stride stay at reset defaults (1) after MODE_OPEN. */
		open_idx = apple_jpeg_index(w, n, 1, AJ_MODE);
		KUNIT_ASSERT_GT(test, open_idx, 0);
		for (u32 reg = AJ_PX_PLANE1_WIDTH_M1; reg <= AJ_PX_PLANE1_STRIDE; reg += 4) {
			KUNIT_EXPECT_EQ(test, apple_jpeg_index(w, n, open_idx + 1, reg), -1);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, reg), 1U);
		}

		/* MCU-padded luma rows must fit within input_end. */
		job.input_end--;
		KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES),
				-EINVAL);
	}
}

static void apple_jpeg_job_reject_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	const struct apple_jpeg_reg_layout *layout = apple_jpeg_t8140.layout;
	struct apple_jpeg_job job;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, w);
	job = apple_jpeg_test_job();
	job.luma_stride = 1000;
	ret = apple_jpeg_build_job(layout, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	job = apple_jpeg_test_job();
	job.output += 16;
	ret = apple_jpeg_build_job(layout, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	job = apple_jpeg_test_job();
	job.input_end = job.chroma - 1;
	ret = apple_jpeg_build_job(layout, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	job = apple_jpeg_test_job();
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(layout, &job, w, 10), -ENOSPC);
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(NULL, &job, w, APPLE_JPEG_MAX_WRITES), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(layout, NULL, w, APPLE_JPEG_MAX_WRITES),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(layout, &job, NULL, 1), -EINVAL);
}

static void apple_jpeg_layout_test(struct kunit *test)
{
	const struct apple_jpeg_reg_layout *wide = apple_jpeg_t8140.layout;
	const struct apple_jpeg_reg_layout *legacy = apple_jpeg_t6000.layout;

	KUNIT_EXPECT_PTR_EQ(test, apple_jpeg_t8112.layout, wide);
	KUNIT_EXPECT_PTR_EQ(test, apple_jpeg_t6020.layout, wide);
	KUNIT_EXPECT_PTR_EQ(test, apple_jpeg_t6041.layout, wide);
	KUNIT_EXPECT_PTR_EQ(test, apple_jpeg_t8122.layout, wide);
	KUNIT_EXPECT_PTR_NE(test, legacy, wide);
	KUNIT_EXPECT_TRUE(test, wide->reset_complete);
	KUNIT_EXPECT_TRUE(test, legacy->reset_complete);
	KUNIT_EXPECT_EQ(test, legacy->num_defaults, 111);
	KUNIT_EXPECT_EQ(test, wide->dma_addr_bits, 64);
	KUNIT_EXPECT_EQ(test, legacy->dma_addr_bits, 32);
	KUNIT_EXPECT_EQ(test, wide->input_plane0, 0x090);
	KUNIT_EXPECT_EQ(test, wide->input_plane1, 0x0a0);
	KUNIT_EXPECT_EQ(test, wide->input_end, 0x0b0);
	KUNIT_EXPECT_EQ(test, wide->pipe_limit0, 0x0b8);
	KUNIT_EXPECT_EQ(test, wide->pipe_limit1, 0x0bc);
	KUNIT_EXPECT_EQ(test, wide->output_start0, 0x0c0);
	KUNIT_EXPECT_EQ(test, wide->output_start1, 0x0d0);
	KUNIT_EXPECT_EQ(test, wide->output_end, 0x0e0);
	KUNIT_EXPECT_EQ(test, wide->matrix_base, 0x0e8);
	KUNIT_EXPECT_EQ(test, wide->encode_format, 0x13c);
	KUNIT_EXPECT_EQ(test, wide->component_pos_base, 0x140);
	KUNIT_EXPECT_EQ(test, wide->convert_cs, 0x150);
	KUNIT_EXPECT_EQ(test, wide->prefetch_read, 0x154);
	KUNIT_EXPECT_EQ(test, wide->prefetch_write, 0x158);
	KUNIT_EXPECT_EQ(test, wide->tiling, 0x19c);
	KUNIT_EXPECT_EQ(test, wide->timeout, 0x1c0);
	KUNIT_EXPECT_EQ(test, wide->hwrev, 0x1c4);
	KUNIT_EXPECT_EQ(test, wide->image_width, 0x258);
	KUNIT_EXPECT_EQ(test, wide->image_height, 0x25c);
	KUNIT_EXPECT_EQ(test, wide->decode_block_base, 0x16c);
	KUNIT_EXPECT_EQ(test, legacy->input_plane0, 0x08c);
	KUNIT_EXPECT_EQ(test, legacy->input_plane1, 0x090);
	KUNIT_EXPECT_EQ(test, legacy->input_end, 0x09c);
	KUNIT_EXPECT_EQ(test, legacy->pipe_limit0, 0x094);
	KUNIT_EXPECT_EQ(test, legacy->pipe_limit1, 0x098);
	KUNIT_EXPECT_EQ(test, legacy->output_start0, 0x0a0);
	KUNIT_EXPECT_EQ(test, legacy->output_start1, 0x0a4);
	KUNIT_EXPECT_EQ(test, legacy->output_end, 0x0a8);
	KUNIT_EXPECT_EQ(test, legacy->matrix_base, 0x0ac);
	KUNIT_EXPECT_EQ(test, legacy->encode_format, 0x100);
	KUNIT_EXPECT_EQ(test, legacy->component_pos_base, 0x104);
	KUNIT_EXPECT_EQ(test, legacy->convert_cs, 0x114);
	KUNIT_EXPECT_EQ(test, legacy->prefetch_read, 0x118);
	KUNIT_EXPECT_EQ(test, legacy->prefetch_write, 0x11c);
	KUNIT_EXPECT_EQ(test, legacy->tiling, 0x160);
	KUNIT_EXPECT_EQ(test, legacy->timeout, 0x184);
	KUNIT_EXPECT_EQ(test, legacy->hwrev, 0x188);
	KUNIT_EXPECT_EQ(test, legacy->image_width, 0x20c);
	KUNIT_EXPECT_EQ(test, legacy->image_height, 0x210);
	KUNIT_EXPECT_EQ(test, legacy->decode_block_base, 0x130);
	KUNIT_EXPECT_EQ(test, apple_jpeg_t8140.int_done_mask, BIT(31));
	KUNIT_EXPECT_EQ(test, apple_jpeg_t6050.int_done_mask, BIT(31));
	KUNIT_EXPECT_EQ(test, apple_jpeg_t8112.int_done_mask, BIT(31) | BIT(30));
	KUNIT_EXPECT_EQ(test, apple_jpeg_t6020.int_done_mask, BIT(31) | BIT(30));
	KUNIT_EXPECT_EQ(test, apple_jpeg_t8122.int_done_mask, BIT(31) | BIT(30));
	KUNIT_EXPECT_EQ(test, apple_jpeg_t6000.int_done_mask, BIT(31));
}

/* T6050: T8140's register map, its own reset image and per-engine DMA identifiers. */
static void apple_jpeg_t6050_layout_test(struct kunit *test)
{
	const struct apple_jpeg_reg_layout *wide = apple_jpeg_t8140.layout;
	const struct apple_jpeg_reg_layout *l = apple_jpeg_t6050.layout;
	struct apple_jpeg_write w[16];
	int n;

	KUNIT_EXPECT_PTR_NE(test, l, wide);
	KUNIT_EXPECT_EQ(test, l->input_plane0, wide->input_plane0);
	KUNIT_EXPECT_EQ(test, l->output_start0, wide->output_start0);
	KUNIT_EXPECT_EQ(test, l->output_end, wide->output_end);
	KUNIT_EXPECT_EQ(test, l->hwrev, wide->hwrev);
	KUNIT_EXPECT_EQ(test, l->image_height, wide->image_height);
	KUNIT_EXPECT_EQ(test, l->dma_addr_bits, 64);
	KUNIT_EXPECT_EQ(test, l->num_defaults, 124);
	KUNIT_EXPECT_EQ(test, l->defaults[l->num_defaults - 1].offset, 0x020);
	KUNIT_EXPECT_EQ(test, wide->num_dma_ids, 0);

	n = apple_jpeg_dma_ids(l, 0, w, ARRAY_SIZE(w));
	KUNIT_ASSERT_EQ(test, n, 12);
	KUNIT_EXPECT_EQ(test, w[0].offset, 0x098);
	KUNIT_EXPECT_EQ(test, w[0].value, 1);
	KUNIT_EXPECT_EQ(test, w[11].value, 8);
	n = apple_jpeg_dma_ids(l, 1, w, ARRAY_SIZE(w));
	KUNIT_ASSERT_EQ(test, n, 12);
	KUNIT_EXPECT_EQ(test, w[0].value, 9);
	KUNIT_EXPECT_EQ(test, w[2].value, 0x7f);	/* shared, not per engine */
	KUNIT_EXPECT_EQ(test, w[6].value, 8);
	KUNIT_EXPECT_EQ(test, w[11].value, 16);
	KUNIT_EXPECT_EQ(test, apple_jpeg_dma_ids(l, 0, w, 11), -ENOSPC);
	/* Stream index whose 8 * stream overflows u32 must not wrap to engine 0. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_dma_ids(l, BIT(29), w, ARRAY_SIZE(w)), -ERANGE);
	KUNIT_EXPECT_EQ(test, apple_jpeg_dma_ids(l, U32_MAX, w, ARRAY_SIZE(w)), -ERANGE);
	KUNIT_EXPECT_EQ(test, apple_jpeg_dma_ids(NULL, 0, w, ARRAY_SIZE(w)), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_jpeg_dma_ids(l, 0, NULL, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_jpeg_defaults(NULL, true, w, ARRAY_SIZE(w)), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_jpeg_defaults(l, true, NULL, 1), -EINVAL);
	/* All layouts accept 4:2:0, 4:2:2, 4:4:4 and greyscale; reject invalid values. */
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(l, AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(l, AJ_SUBSAMPLING_422));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(l, AJ_SUBSAMPLING_444));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(l, AJ_SUBSAMPLING_GREY));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(wide, AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(wide, AJ_SUBSAMPLING_422));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(wide, AJ_SUBSAMPLING_444));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(wide, AJ_SUBSAMPLING_GREY));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(apple_jpeg_t6000.layout,
							   AJ_SUBSAMPLING_444));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_subsampling(apple_jpeg_t6000.layout,
							   AJ_SUBSAMPLING_GREY));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_has_subsampling(NULL, AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_has_subsampling(wide, AJ_SUBSAMPLING_GREY + 1));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_has_subsampling(l, AJ_SUBSAMPLING_GREY + 1));
}

/* The T6050 programming of the subsamplings besides 4:2:0, as checked on a J815 */
static const struct apple_jpeg_t6050_case {
	enum apple_jpeg_subsampling subsampling;
	u32 codec, io, mcu_w, mcu_h, tile0_w, tile1_w;
} apple_jpeg_t6050_cases[] = {
	{ AJ_SUBSAMPLING_422, AJ_CODEC_422, AJ_IO_FLAGS_422, 16, 8, 2, 2 },
	{ AJ_SUBSAMPLING_444, AJ_CODEC_444, AJ_IO_FLAGS_444, 8, 8, 1, 2 },
	{ AJ_SUBSAMPLING_GREY, AJ_CODEC_GREY, AJ_IO_FLAGS_GREY, 8, 8, 1, 0 },
};

/* T6050 jobs: macOS's sequence, with 16-bit tables and no plane size registers. */
static void apple_jpeg_t6050_job_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	const struct apple_jpeg_reg_layout *l = apple_jpeg_t6050.layout;
	struct apple_jpeg_job job = apple_jpeg_test_job();
	static const u32 absent[] = { 0x064, 0x068, 0x078, 0x07c, 0x150, AJ_QTBL16(2) };
	int n;

	KUNIT_ASSERT_NOT_NULL(test, w);
	job.quality = 50;
	/* Tiling sits inside this reset image: set in place, nothing appended. */
	n = apple_jpeg_defaults(l, true, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_EQ(test, n, 124);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->tiling), 1);
	n = apple_jpeg_defaults(l, false, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->tiling), 0);

	n = apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_EQ(test, n, 238);
	KUNIT_EXPECT_EQ(test, w[0].offset, AJ_MODE);
	KUNIT_EXPECT_EQ(test, w[0].value, AJ_MODE_SETUP);
	KUNIT_EXPECT_EQ(test, w[126].offset, AJ_MODE);
	KUNIT_EXPECT_EQ(test, w[126].value, AJ_MODE_OPEN);
	KUNIT_EXPECT_EQ(test, w[n - 2].offset, AJ_MAIN_RUN);
	KUNIT_EXPECT_EQ(test, w[n - 1].offset, AJ_COMMAND);
	for (unsigned int i = 0; i < ARRAY_SIZE(absent); i++)
		KUNIT_EXPECT_EQ(test, apple_jpeg_index(w, n, 0, absent[i]), -1);

	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), AJ_CODEC_420);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_PX_MODE), 3);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_ENC_CTRL), 0x35);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H), 68);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_STRIDE), 1920);
	/* The pipe limits keep the reset image's value. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0b8), 0x7f);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0bc), 0x7f);
	/* Low address words first, then the high ones. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0e0), 0x017fffff);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0e4), 0x100);
	KUNIT_EXPECT_LT(test, apple_jpeg_index(w, n, 127, 0x0e0),
			apple_jpeg_index(w, n, 127, 0x094));
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS), 0xb2);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_HUFFMAN_TABLE), 0x550);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL_SEL), 0x14);
	/* Annex K at quality 50, two entries per word, the first one high. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL16(0)), 0x0010000b);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL16(0) + 0x7c), 0x00670063);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL16(1)), 0x00110012);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL16(1) + 0x7c), 0x00630063);

	/* The other subsamplings: codec, chroma layout, MCU grid, tiles, header */
	for (unsigned int i = 0; i < ARRAY_SIZE(apple_jpeg_t6050_cases); i++) {
		const struct apple_jpeg_t6050_case *c = &apple_jpeg_t6050_cases[i];
		struct apple_jpeg_layout rl;

		job.subsampling = c->subsampling;
		apple_jpeg_raw_layout(job.width, job.height, c->subsampling, &rl);
		/* NV24's chroma rows are full width: twice the luma stride */
		job.chroma_stride = c->subsampling == AJ_SUBSAMPLING_444 ? 2 * job.width : job.width;
		job.input_end = job.chroma + rl.sizeimage - 1;
		n = apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), c->codec);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_PX_MODE), c->codec);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W),
				DIV_ROUND_UP(job.width, c->mcu_w));
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H),
				DIV_ROUND_UP(job.height, c->mcu_h));
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_H), c->tile0_w);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_USE_PLANE1), !!c->tile1_w);
		if (c->tile1_w)
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_TILE_H),
					c->tile1_w);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS),
				AJ_IO_FLAGS_T6050 | AJ_IO_FLAGS_ORDER | c->io);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_ENC_CTRL), 0x35);
	}
}

static void apple_jpeg_older_hwrev_test(struct kunit *test)
{
	const struct apple_jpeg_variant *variants[] = {
		&apple_jpeg_t6000, &apple_jpeg_t6041, &apple_jpeg_t6050,
		&apple_jpeg_t8112, &apple_jpeg_t8140,
		&apple_jpeg_t8122, &apple_jpeg_t6020,
	};
	const u32 raw[] = { 0x0d1013, 0x101008, 0x111010, 0x0e0008, 0x110000, 0x0f0008, 0x0e0010 };

	for (unsigned int i = 0; i < ARRAY_SIZE(variants); i++) {
		KUNIT_EXPECT_EQ(test, variants[i]->hwrev_mask, 0xffff0fff);
		for (unsigned int nibble = 0; nibble < 16; nibble++) {
			u32 hwrev = (raw[i] & 0xffff0fff) | (nibble << 12);

			KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(variants[i], hwrev));
		}
		for (unsigned int j = 0; j < ARRAY_SIZE(raw); j++)
			KUNIT_EXPECT_EQ(test, apple_jpeg_hwrev_supported(variants[i], raw[j]),
					i == j);
		KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(variants[i], raw[i] ^ 1));
		KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(variants[i], 0));
		KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(variants[i], U32_MAX));
	}
	/* The legacy selector is not in the HWREV namespace. */
	KUNIT_EXPECT_FALSE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t6000, 0x0a0103));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_hwrev_supported(&apple_jpeg_t6000, 0x0d2013));
}

static void apple_jpeg_legacy_job_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES,
						 sizeof(*w), GFP_KERNEL);
	struct apple_jpeg_job job = apple_jpeg_test_job();
	int n;

	KUNIT_ASSERT_NOT_NULL(test, w);
	job.luma = 0x100000;
	job.chroma = 0x400000;
	job.output = 0x1000000;
	for (unsigned int is422 = 0; is422 < 2; is422++) {
		u32 input_end = is422 ? 0x5ffff8 : 0x4ffff8;

		job.subsampling = is422 ? AJ_SUBSAMPLING_422 : AJ_SUBSAMPLING_420;
		job.input_end = input_end;
		n = apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
					 APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x08c), 0x100000);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x090), 0x400000);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x094), is422 ? 8 : 3);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x098), is422 ? 2 : 1);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x09c), input_end | 7);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a0), 0x1000000);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a4), 0x1000000);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a8), 0x17fffff);
		/* One default and one job write for each single-word pointer. */
		for (unsigned int pointer = 0; pointer < 6; pointer++) {
			const u32 offsets[] = { 0x08c, 0x090, 0x09c, 0x0a0, 0x0a4, 0x0a8 };
			unsigned int count = 0;

			for (int i = 0; i < n; i++)
				count += w[i].offset == offsets[pointer];
			KUNIT_EXPECT_EQ(test, count, 2);
		}
		/* A spurious output high half would overwrite the matrix. */
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0ac), 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x100), 4);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x10c), 1);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x114), 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x118), 1);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x11c), 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x160), 1);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x184), 0x03000000);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x20c), 1920);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x210), 1080);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS), is422 ? 0x31 : 0x32);
		KUNIT_EXPECT_EQ(test, w[n - 1].offset, AJ_COMMAND);
	}
	/* Last representable inclusive boundaries are valid. */
	job.input_end = U32_MAX;
	job.output = 0xff800000;
	n = apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a8), U32_MAX);
}

static void apple_jpeg_defaults_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES,
						 sizeof(*w), GFP_KERNEL);
	const struct apple_jpeg_reg_layout *wide = apple_jpeg_t8140.layout;
	const struct apple_jpeg_reg_layout *legacy = apple_jpeg_t6000.layout;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, w);
	n = apple_jpeg_defaults(wide, false, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0b0), U32_MAX);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0b4), 0xf);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0e4), 0xf);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x19c), 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x280), 0x1f40);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x294), 7);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x2b0), 7);
	/* Neither reset image may write its read-only identity register. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x1c4), 0xdeadbeef);
	n = apple_jpeg_defaults(legacy, true, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x09c), U32_MAX);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a8), U32_MAX);
	for (u32 off = 0x0d8; off <= 0x0fc; off += 4)
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, off), 0xff);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x160), 1);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x188), 0xdeadbeef);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x120), 0xdeadbeef);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x124), 0xdeadbeef);
	/* Wide reset literals must not leak into the legacy image. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x280), 0xdeadbeef);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x2b0), 0xdeadbeef);
	/* The sparse scratch block: one non-zero default, holes stay holes. */
	KUNIT_EXPECT_EQ(test, n, 112);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x234), 0x1f40);
	for (u32 off = 0x1fc; off <= 0x25c; off += 4) {
		if (off == 0x20c || off == 0x210 || off == 0x234 || off == 0x238 ||
		    off == 0x24c)
			continue;
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, off), 0);
	}
	for (u32 off = 0x1a0; off <= 0x1d4; off += 4) {
		if (off == 0x1a4 || off == 0x1b8)
			continue;
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, off), 0);
	}
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x1a4), 0xdeadbeef);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x1b8), 0xdeadbeef);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x20c), 0xdeadbeef);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x210), 0xdeadbeef);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x238), 0xdeadbeef);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x24c), 0xdeadbeef);
	n = apple_jpeg_defaults(legacy, false, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_EXPECT_EQ(test, n, 112);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x160), 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_defaults(legacy, true, w, 111), -ENOSPC);
	KUNIT_EXPECT_EQ(test, apple_jpeg_defaults(wide, true, w, 1), -ENOSPC);
	KUNIT_EXPECT_EQ(test, apple_jpeg_defaults(legacy, true, w, 1), -ENOSPC);
}

static void apple_jpeg_address_reject_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES,
						 sizeof(*w), GFP_KERNEL);
	struct apple_jpeg_job job = apple_jpeg_test_job();
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, w);
	/* Each address and inclusive end must fit, without truncation. */
	job.luma = 0x100000;
	job.chroma = 0x400000;
	job.input_end = 0x4fffff;
	job.output = 0x1000000;
	for (unsigned int i = 0; i < 5; i++) {
		struct apple_jpeg_job bad = job;

		switch (i) {
		case 0:
			bad.luma |= BIT_ULL(32);
			bad.input_end = bad.luma + 0x500000;
			break;
		case 1:
			bad.chroma |= BIT_ULL(32);
			bad.input_end = bad.chroma + 0x500000;
			break;
		case 2:
			bad.input_end |= BIT_ULL(32);
			break;
		case 3:
			bad.output |= BIT_ULL(32);
			break;
		default:
			bad.output = 0xffffffe0;
			break;
		}
		w[0].value = 0xdeadbeef;
		ret = apple_jpeg_build_job(apple_jpeg_t6000.layout, &bad, w,
					   APPLE_JPEG_MAX_WRITES);
		KUNIT_EXPECT_EQ(test, ret, -ERANGE);
		KUNIT_EXPECT_EQ(test, w[0].value, 0xdeadbeef);
	}
	job.output = U64_MAX & ~31ULL;
	ret = apple_jpeg_build_job(apple_jpeg_t8140.layout, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_EXPECT_EQ(test, ret, -ERANGE);
}

/*
 * One buffer: chroma straight after the visible luma rows, then chroma up to
 * the MCU boundary. 1080p NV12: chroma at 1080 rows, 544 chroma rows.
 */
static void apple_jpeg_raw_layout_test(struct kunit *test)
{
	static const struct {
		u32 w, h;
		enum apple_jpeg_subsampling s;
		u32 bpl, chroma, size;
	} cases[] = {
		{ 1920, 1080, AJ_SUBSAMPLING_420, 1920, 1920 * 1080, 1920 * (1080 + 544) },
		{ 1280, 720, AJ_SUBSAMPLING_420, 1280, 1280 * 720, 1280 * (720 + 360) },
		{ 640, 480, AJ_SUBSAMPLING_420, 640, 640 * 480, 640 * (480 + 240) },
		{ 3840, 2160, AJ_SUBSAMPLING_420, 3840, 3840 * 2160, 3840 * (2160 + 1080) },
		/* Odd height and a width that pads the stride to 16. */
		{ 642, 481, AJ_SUBSAMPLING_420, 656, 656 * 481, 656 * (481 + 248) },
		/* 4:2:2 MCUs are 8 rows high and chroma has every row. */
		{ 1920, 1084, AJ_SUBSAMPLING_422, 1920, 1920 * 1084, 1920 * (1084 + 1088) },
		/* 4:4:4: full-width interleaved chroma, twice the luma stride. */
		{ 640, 480, AJ_SUBSAMPLING_444, 640, 640 * 480, 640 * 480 + 1280 * 480 },
		/* GREY: the luma rows alone, padded to the 8-row MCU. */
		{ 640, 481, AJ_SUBSAMPLING_GREY, 640, 640 * 481, 640 * 488 },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct apple_jpeg_layout l;

		apple_jpeg_raw_layout(cases[i].w, cases[i].h, cases[i].s, &l);
		KUNIT_EXPECT_EQ(test, l.bytesperline, cases[i].bpl);
		KUNIT_EXPECT_EQ(test, l.chroma_offset, cases[i].chroma);
		KUNIT_EXPECT_EQ(test, l.sizeimage, cases[i].size);
		/* The 4-byte start alignment of luma carries to chroma. */
		KUNIT_EXPECT_EQ(test, l.chroma_offset & 3, 0U);
	}
}

static void apple_jpeg_coded_size_test(struct kunit *test)
{
	static const struct {
		u32 width, height;
		enum apple_jpeg_subsampling subsampling;
		u32 unaligned;
	} cases[] = {
		{ 3840, 2160, AJ_SUBSAMPLING_420, 25029184 },
		{ 3840, 2160, AJ_SUBSAMPLING_422, 33453184 },
		{ 3840, 2160, AJ_SUBSAMPLING_444, 50301184 },
		{ 3840, 2160, AJ_SUBSAMPLING_GREY, 17123584 },
		{ 638, 481, AJ_SUBSAMPLING_422, 1275424 },
		{ 16384, 16384, AJ_SUBSAMPLING_444, 1627406336 },
	};
	u32 need720 = PAGE_ALIGN(2795584);
	u32 need1080 = PAGE_ALIGN(6315904);

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		u32 size = apple_jpeg_coded_size(cases[i].width, cases[i].height,
						cases[i].subsampling, 0);

		KUNIT_EXPECT_EQ(test, size, (u32)PAGE_ALIGN(cases[i].unaligned));
	}

	/* CAPTURE was sized at the 1080p default before OUTPUT moved to 720p. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_coded_size(1280, 720, AJ_SUBSAMPLING_420, 4096),
			need720);
	KUNIT_EXPECT_EQ(test, apple_jpeg_coded_size(1280, 720, AJ_SUBSAMPLING_420, need1080),
			need1080);
	KUNIT_EXPECT_EQ(test, apple_jpeg_coded_size(1280, 720, AJ_SUBSAMPLING_420, need1080 - 1),
			need1080);
	KUNIT_EXPECT_EQ(test, apple_jpeg_coded_size(1280, 720, AJ_SUBSAMPLING_420, U32_MAX),
			(u32)APPLE_JPEG_CODED_LIMIT);
	/* A mode that needs more than the client limit still gets its minimum. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_coded_size(16384, 16384, AJ_SUBSAMPLING_444, U32_MAX),
			(u32)PAGE_ALIGN(1627406336));
	/* Oversized dimensions must saturate instead of wrapping or truncating u32. */
	{
		u32 cap = ALIGN_DOWN((u64)U32_MAX, PAGE_SIZE);

		KUNIT_EXPECT_EQ(test, apple_jpeg_coded_size(U32_MAX, 1080, AJ_SUBSAMPLING_420, 0),
				cap);
		KUNIT_EXPECT_EQ(test, apple_jpeg_coded_size(1920, U32_MAX, AJ_SUBSAMPLING_420, 0),
				cap);
		KUNIT_EXPECT_EQ(test, apple_jpeg_coded_size(65535, 65535, AJ_SUBSAMPLING_444, 0),
				cap);
	}
}

/* ---- decode ------------------------------------------------------------ */

/*
 * A minimal JPEG header: SOI, SOF (marker @sof), SOS, two bytes of entropy
 * data and EOI. @ids gives each component's identifier and H/V factors.
 */
static size_t apple_jpeg_test_hdr(u8 *b, u8 sof, u8 precision, u16 w, u16 h, u8 nf,
				  const u8 (*comp)[2], u8 ns, u8 tdta)
{
	size_t n = 0;

	b[n++] = 0xff; b[n++] = 0xd8;
	b[n++] = 0xff; b[n++] = sof;
	b[n++] = 0; b[n++] = 8 + 3 * nf;
	b[n++] = precision;
	b[n++] = h >> 8; b[n++] = h;
	b[n++] = w >> 8; b[n++] = w;
	b[n++] = nf;
	for (unsigned int i = 0; i < nf; i++) {
		b[n++] = comp[i][0];
		b[n++] = comp[i][1];
		b[n++] = i ? 1 : 0;
	}
	b[n++] = 0xff; b[n++] = 0xda;
	b[n++] = 0; b[n++] = 6 + 2 * ns;
	b[n++] = ns;
	for (unsigned int i = 0; i < ns; i++) {
		b[n++] = comp[i][0];
		b[n++] = i ? tdta : 0;
	}
	b[n++] = 0; b[n++] = 63; b[n++] = 0;
	b[n++] = 0x12; b[n++] = 0x34;
	b[n++] = 0xff; b[n++] = 0xd9;
	return n;
}

static void apple_jpeg_parse_test(struct kunit *test)
{
	static const u8 c420[3][2] = { { 1, 0x22 }, { 2, 0x11 }, { 3, 0x11 } };
	static const u8 c422[3][2] = { { 1, 0x21 }, { 2, 0x11 }, { 3, 0x11 } };
	static const u8 c444[3][2] = { { 1, 0x11 }, { 2, 0x11 }, { 3, 0x11 } };
	static const u8 c411[3][2] = { { 1, 0x41 }, { 2, 0x11 }, { 3, 0x11 } };
	static const u8 cmyk[4][2] = { { 1, 0x11 }, { 2, 0x11 }, { 3, 0x11 }, { 4, 0x11 } };
	struct apple_jpeg_dec_header hdr;
	u8 *b = kunit_kzalloc(test, 128, GFP_KERNEL);
	size_t n;

	KUNIT_ASSERT_NOT_NULL(test, b);
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 1920, 1080, 3, c420, 3, 0x11);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), 0);
	KUNIT_EXPECT_EQ(test, hdr.width, 1920);
	KUNIT_EXPECT_EQ(test, hdr.height, 1080);
	KUNIT_EXPECT_EQ(test, hdr.coded, AJ_SUBSAMPLING_420);

	n = apple_jpeg_test_hdr(b, 0xc0, 8, 643, 479, 3, c422, 3, 0x11);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), 0);
	KUNIT_EXPECT_EQ(test, hdr.coded, AJ_SUBSAMPLING_422);
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 33, 17, 3, c444, 3, 0x11);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), 0);
	KUNIT_EXPECT_EQ(test, hdr.coded, AJ_SUBSAMPLING_444);
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 642, 482, 1, c444, 1, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), 0);
	KUNIT_EXPECT_EQ(test, hdr.coded, AJ_SUBSAMPLING_GREY);

	/* Progressive, 8-bit extended, 12-bit, 4:1:1, four components. */
	n = apple_jpeg_test_hdr(b, 0xc2, 8, 640, 480, 3, c420, 3, 0x11);
	KUNIT_EXPECT_LT(test, apple_jpeg_parse_header(b, n, &hdr), 0);
	n = apple_jpeg_test_hdr(b, 0xc1, 8, 640, 480, 3, c420, 3, 0x11);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);
	n = apple_jpeg_test_hdr(b, 0xc1, 12, 640, 480, 3, c420, 3, 0x11);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 3, c411, 3, 0x11);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 4, cmyk, 4, 0x11);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);
	/* A scan of one of three components, or a third Huffman table. */
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 3, c420, 1, 0x11);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 3, c420, 3, 0x21);
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);
	/* Cut before the scan header, and not a JPEG at all. */
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 3, c420, 3, 0x11);
	KUNIT_EXPECT_LT(test, apple_jpeg_parse_header(b, 21, &hdr), 0);
	b[0] = 0;
	KUNIT_EXPECT_LT(test, apple_jpeg_parse_header(b, n, &hdr), 0);

	/* Non-baseline SOS spectral selection or successive approximation. */
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 3, c420, 3, 0x11);
	b[n - 7] = 1;	/* Ss = 1 */
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 3, c420, 3, 0x11);
	b[n - 6] = 62;	/* Se = 62 */
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);
	n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 3, c420, 3, 0x11);
	b[n - 5] = 0x10;	/* Ah = 1 */
	KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EOPNOTSUPP);

	/* Greyscale sampling factors outside ITU-T T.81 range 1..4. */
	{
		static const u8 gzero[1][2] = { { 1, 0x00 } };
		static const u8 ghigh[1][2] = { { 1, 0x51 } };
		static const u8 dupid[3][2] = { { 1, 0x22 }, { 1, 0x11 }, { 3, 0x11 } };

		n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 1, gzero, 1, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EINVAL);
		n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 1, ghigh, 1, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EINVAL);
		/* Duplicate SOF0 component identifiers. */
		n = apple_jpeg_test_hdr(b, 0xc0, 8, 640, 480, 3, dupid, 3, 0x11);
		KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, &hdr), -EINVAL);
		KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(NULL, n, &hdr), -EINVAL);
		KUNIT_EXPECT_EQ(test, apple_jpeg_parse_header(b, n, NULL), -EINVAL);
	}
}

static void apple_jpeg_dec_layout_test(struct kunit *test)
{
	static const struct {
		u32 w, h;
		enum apple_jpeg_subsampling coded, out;
		u32 cw, ch, cstride, coff, size;
	} cases[] = {
		{ 1920, 1080, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, 1920, 1088, 1920,
		  1920 * 1088, 1920 * 1088 * 3 / 2 },
		{ 642, 482, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, 656, 496, 656,
		  656 * 496, 656 * 496 * 3 / 2 },
		{ 643, 479, AJ_SUBSAMPLING_422, AJ_SUBSAMPLING_422, 656, 480, 656,
		  656 * 480, 656 * 480 * 2 },
		{ 642, 482, AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_444, 656, 488, 1312,
		  656 * 488, 656 * 488 * 3 },
		{ 1920, 1080, AJ_SUBSAMPLING_GREY, AJ_SUBSAMPLING_420, 1920, 1080, 1920,
		  1920 * 1080, 1920 * 1080 * 3 / 2 },
		{ 1920, 1080, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_444, 1920, 1088, 3840,
		  1920 * 1088, 1920 * 1088 * 3 },
	};
	struct apple_jpeg_dec_layout l;

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		apple_jpeg_dec_layout(cases[i].w, cases[i].h, cases[i].coded, cases[i].out, &l);
		KUNIT_EXPECT_EQ(test, l.coded_width, cases[i].cw);
		KUNIT_EXPECT_EQ(test, l.coded_height, cases[i].ch);
		KUNIT_EXPECT_EQ(test, l.bytesperline, cases[i].cw);
		KUNIT_EXPECT_EQ(test, l.chroma_stride, cases[i].cstride);
		KUNIT_EXPECT_EQ(test, l.chroma_offset, cases[i].coff);
		KUNIT_EXPECT_EQ(test, l.sizeimage, cases[i].size);
	}
}

static struct apple_jpeg_dec_job apple_jpeg_test_dec_job(void)
{
	struct apple_jpeg_dec_layout l;
	struct apple_jpeg_dec_job job = {
		.width = 1920, .height = 1080,
		.coded = AJ_SUBSAMPLING_420, .out = AJ_SUBSAMPLING_420,
		.input = 0x10000100000ULL, .input_size = 0x800000,
		.luma = 0x10001000000ULL,
	};

	apple_jpeg_dec_layout(job.width, job.height, job.coded, job.out, &l);
	job.chroma = job.luma + l.chroma_offset;
	job.luma_stride = l.bytesperline;
	job.chroma_stride = l.chroma_stride;
	job.output_end = job.luma + l.sizeimage - 1;
	return job;
}

static void apple_jpeg_decode_job_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	const struct apple_jpeg_reg_layout *rl = apple_jpeg_t8140.layout;
	struct apple_jpeg_dec_job job = apple_jpeg_test_dec_job();
	u32 base = rl->decode_block_base;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, w);
	n = apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, w[0].offset, (u32)AJ_MODE);
	KUNIT_EXPECT_EQ(test, w[0].value, (u32)AJ_MODE_SETUP);
	KUNIT_EXPECT_EQ(test, w[n - 2].offset, (u32)AJ_MAIN_RUN);
	KUNIT_EXPECT_EQ(test, w[n - 2].value, 1U);
	KUNIT_EXPECT_EQ(test, w[n - 1].offset, (u32)AJ_COMMAND);
	KUNIT_EXPECT_EQ(test, w[n - 1].value, 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_MODE), (u32)AJ_MODE_DECODE);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_DECODE_ENABLE), 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_ENCODE_ENABLE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC_MODE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_420);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_PIXEL_FORMAT),
			(u32)AJ_DEC_FMT_420);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_MCUS_W), 120U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_MCUS_H), 68U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_BOTTOM_PIXELS), 8U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_BOTTOM_SAMPLES), 4U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_SCALE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W), 120U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H), 68U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V), 16U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_TILE_V), 8U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_HEIGHT_M1), 539U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_STRIDE), 1920U);
	/* Wide addresses: low then high word. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->input_plane0), 0x00100000U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->input_plane0 + 4), 0x100U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->input_end), 0x008fffffU);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->output_start1),
			lower_32_bits(job.chroma));
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->output_end),
			lower_32_bits(job.output_end));
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->pipe_limit0), 0x1fU);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->prefetch_write), 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_DEC_STREAM_CTRL),
			(u32)AJ_DEC_STREAM_CTRL_BASELINE);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS), 0x3fU);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->tiling), 0U);

	/* 4:2:2 at an odd width: the half-filled chroma column counts. */
	job.width = 643;
	job.height = 479;
	job.coded = AJ_SUBSAMPLING_422;
	job.out = AJ_SUBSAMPLING_422;
	job.luma_stride = 656;
	job.chroma_stride = 656;
	n = apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_RIGHT_PIXELS), 3U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_RIGHT_SAMPLES), 2U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_WIDTH_M1), 643U);

	/* 4:4:4 to NV12: chroma halved both ways, 8-pixel MCUs. */
	job.coded = AJ_SUBSAMPLING_444;
	job.out = AJ_SUBSAMPLING_420;
	n = apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_444);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_MCUS_W), 81U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W), 41U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_H), 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_V), 1U);

	/* Greyscale: no horizontal halving of the absent chroma. */
	job.coded = AJ_SUBSAMPLING_GREY;
	n = apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_GREY);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_H), 0U);
}

static void apple_jpeg_t6050_decode_job_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	static const u32 absent[] = {
		0x064, 0x068, 0x078, 0x07c, 0x0e8, 0x0ec, 0x0f0, 0x0f4,
		0x0f8, 0x0fc, 0x100, 0x104, 0x108, 0x10c, 0x110, 0x150,
	};
	struct apple_jpeg_variant t6050_dec = apple_jpeg_t6050;
	struct apple_jpeg_variant t8152_dec = apple_jpeg_t8152;
	const struct apple_jpeg_reg_layout *rl = t6050_dec.layout;
	struct apple_jpeg_dec_job job = apple_jpeg_test_dec_job();
	u32 base = rl->decode_block_base;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, w);
	t6050_dec.decode = true;
	t8152_dec.decode = true;

	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&t6050_dec, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&t8152_dec, AJ_SUBSAMPLING_GREY,
						      AJ_SUBSAMPLING_444));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode(&t6050_dec, AJ_SUBSAMPLING_420,
						       AJ_SUBSAMPLING_GREY));

	n = apple_jpeg_build_decode(&t6050_dec, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, w[0].offset, (u32)AJ_MODE);
	KUNIT_EXPECT_EQ(test, w[0].value, (u32)AJ_MODE_SETUP);
	KUNIT_EXPECT_EQ(test, w[126].offset, (u32)AJ_MODE);
	KUNIT_EXPECT_EQ(test, w[126].value, (u32)AJ_MODE_OPEN);
	KUNIT_EXPECT_EQ(test, w[n - 2].offset, (u32)AJ_MAIN_RUN);
	KUNIT_EXPECT_EQ(test, w[n - 2].value, 1U);
	KUNIT_EXPECT_EQ(test, w[n - 1].offset, (u32)AJ_COMMAND);
	KUNIT_EXPECT_EQ(test, w[n - 1].value, 1U);

	for (unsigned int i = 0; i < ARRAY_SIZE(absent); i++)
		KUNIT_EXPECT_EQ(test, apple_jpeg_index(w, n, 0, absent[i]), -1);

	/* T6050 pipe limits / DMA IDs must keep their reset value (0x7f). */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0b8), 0x7fU);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0bc), 0x7fU);
	KUNIT_EXPECT_EQ(test, apple_jpeg_index(w, n, 127, 0x0b8), -1);
	KUNIT_EXPECT_EQ(test, apple_jpeg_index(w, n, 127, 0x0bc), -1);

	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_MODE), (u32)AJ_MODE_DECODE);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_DECODE_ENABLE), 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_ENCODE_ENABLE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC_MODE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_420);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->image_width), 1920U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->image_height), 1080U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_DEC_WIDTH), 1920U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_DEC_HEIGHT), 1080U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_PX_MODE), (u32)AJ_CODEC_420);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_PIXEL_FORMAT),
			(u32)AJ_DEC_FMT_420);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_MCUS_W), 120U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_MCUS_H), 68U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_BOTTOM_PIXELS), 8U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_BOTTOM_SAMPLES), 4U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_SCALE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_STRIDE), 1920U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->tiling), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->prefetch_read), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->prefetch_write), 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_PRE_ENCODE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_DEC_STREAM_CTRL),
			(u32)AJ_DEC_STREAM_CTRL_BASELINE);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS),
			(u32)(AJ_IO_FLAGS_T6050 | AJ_IO_FLAGS_ORDER |
			      AJ_IO_FLAGS_DECODE | AJ_IO_FLAGS_FROM_STREAM));

	/* Low address words first, then every high address word. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->input_plane0), 0x00100000U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->input_plane0 + 4), 0x100U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->output_end),
			lower_32_bits(job.output_end));
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, rl->output_end + 4),
			upper_32_bits(job.output_end));
	KUNIT_EXPECT_LT(test, apple_jpeg_index(w, n, 127, rl->output_end),
			apple_jpeg_index(w, n, 127, rl->input_plane0 + 4));

	/* T8152 shares the T6050 layout; verify 4:2:2, 4:4:4 and greyscale. */
	job.width = 643;
	job.height = 479;
	job.coded = AJ_SUBSAMPLING_422;
	job.out = AJ_SUBSAMPLING_422;
	job.luma_stride = 656;
	job.chroma_stride = 656;
	n = apple_jpeg_build_decode(&t8152_dec, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_422);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_PX_MODE), (u32)AJ_CODEC_422);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_RIGHT_PIXELS), 3U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_RIGHT_SAMPLES), 2U);

	job.coded = AJ_SUBSAMPLING_444;
	job.out = AJ_SUBSAMPLING_444;
	job.chroma_stride = 1312;
	n = apple_jpeg_build_decode(&t8152_dec, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_444);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_PX_MODE), (u32)AJ_CODEC_444);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_PIXEL_FORMAT),
			(u32)AJ_DEC_FMT_444);

	job.coded = AJ_SUBSAMPLING_GREY;
	job.out = AJ_SUBSAMPLING_420;
	job.chroma_stride = 656;
	n = apple_jpeg_build_decode(&t8152_dec, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_GREY);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_T6050_PX_MODE), (u32)AJ_CODEC_420);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_H), 0U);
}

static void apple_jpeg_decode_reject_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	struct apple_jpeg_dec_job job;

	KUNIT_ASSERT_NOT_NULL(test, w);
	/* Decode is enabled only where it was verified. */
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t8140, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t6041, AJ_SUBSAMPLING_GREY,
						      AJ_SUBSAMPLING_444));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t8122, AJ_SUBSAMPLING_422,
						      AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t8112, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t6020, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t6000, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t6000, AJ_SUBSAMPLING_GREY,
						      AJ_SUBSAMPLING_444));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t6041, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_GREY));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t6000, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_GREY));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t6050, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode(&apple_jpeg_t6050, AJ_SUBSAMPLING_420,
						       AJ_SUBSAMPLING_GREY));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_can_decode(&apple_jpeg_t8152, AJ_SUBSAMPLING_420,
						      AJ_SUBSAMPLING_420));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode(&apple_jpeg_t8152, AJ_SUBSAMPLING_420,
						       AJ_SUBSAMPLING_GREY));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode(NULL, AJ_SUBSAMPLING_420,
						       AJ_SUBSAMPLING_420));

	job = apple_jpeg_test_dec_job();
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(NULL, &job, w, APPLE_JPEG_MAX_WRITES),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, NULL, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &job, NULL, 1), -EINVAL);
	{
		struct apple_jpeg_variant no_dec = apple_jpeg_t8152;

		no_dec.decode = false;
		KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode(&no_dec, AJ_SUBSAMPLING_420,
							       AJ_SUBSAMPLING_420));
		KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&no_dec, &job, w,
							      APPLE_JPEG_MAX_WRITES), -EOPNOTSUPP);
	}
	job.input |= 4;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);
	job = apple_jpeg_test_dec_job();
	job.luma_stride = 1904;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);
	job = apple_jpeg_test_dec_job();
	job.input_size = 0;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);
	job = apple_jpeg_test_dec_job();
	job.output_end = job.chroma - 1;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);
	job = apple_jpeg_test_dec_job();
	job.width = 0;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);
	job = apple_jpeg_test_dec_job();
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &job, w, 8), -ENOSPC);
}

static void apple_jpeg_legacy_decode_job_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	const struct apple_jpeg_reg_layout *rl = apple_jpeg_t6000.layout;
	struct apple_jpeg_dec_layout dl;
	struct apple_jpeg_dec_job job = {
		.width = 1920, .height = 1080,
		.coded = AJ_SUBSAMPLING_420, .out = AJ_SUBSAMPLING_420,
		.input = 0x100000, .input_size = 0x800000,
		.luma = 0x1000000,
	};
	int n;

	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_ASSERT_EQ(test, rl->decode_block_base, 0x130);
	apple_jpeg_dec_layout(job.width, job.height, job.coded, job.out, &dl);
	job.chroma = job.luma + dl.chroma_offset;
	job.luma_stride = dl.bytesperline;
	job.chroma_stride = dl.chroma_stride;
	job.output_end = job.luma + dl.sizeimage - 1;

	n = apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w, APPLE_JPEG_MAX_WRITES);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_EXPECT_EQ(test, w[0].offset, (u32)AJ_MODE);
	KUNIT_EXPECT_EQ(test, w[0].value, (u32)AJ_MODE_SETUP);
	KUNIT_EXPECT_EQ(test, w[n - 2].offset, (u32)AJ_MAIN_RUN);
	KUNIT_EXPECT_EQ(test, w[n - 2].value, 1U);
	KUNIT_EXPECT_EQ(test, w[n - 1].offset, (u32)AJ_COMMAND);
	KUNIT_EXPECT_EQ(test, w[n - 1].value, 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_MODE), (u32)AJ_MODE_DECODE);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_DECODE_ENABLE), 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_ENCODE_ENABLE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC_MODE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC), (u32)AJ_CODEC_420);

	/* Decode block sits at 0x130 on the legacy32 layout. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x130 + AJ_DEC_MCUS_W), 120U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x130 + AJ_DEC_MCUS_H), 68U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x130 + AJ_DEC_RIGHT_PIXELS), 16U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x130 + AJ_DEC_BOTTOM_PIXELS), 8U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x130 + AJ_DEC_RIGHT_SAMPLES), 8U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x130 + AJ_DEC_BOTTOM_SAMPLES), 4U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x130 + AJ_DEC_SCALE), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x130 + AJ_DEC_PIXEL_FORMAT),
			(u32)AJ_DEC_FMT_420);

	/* Single-word 32-bit DMA addresses must not overwrite adjacent registers. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x08c), 0x00100000U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x090), 0x00100000U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x094), 0x1fU);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x098), 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x09c), 0x008fffffU);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a0), 0x01000000U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a4), lower_32_bits(job.chroma));
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a8), lower_32_bits(job.output_end));
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0ac), 0x100U);
	for (unsigned int pointer = 0; pointer < 6; pointer++) {
		const u32 offsets[] = { 0x08c, 0x090, 0x09c, 0x0a0, 0x0a4, 0x0a8 };
		unsigned int count = 0;

		for (int i = 0; i < n; i++)
			count += w[i].offset == offsets[pointer];
		KUNIT_EXPECT_EQ(test, count, 2U);
	}
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x118), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x11c), 1U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x160), 0U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x184), 0x03000000U);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_DEC_STREAM_CTRL),
			(u32)AJ_DEC_STREAM_CTRL_BASELINE);
	KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS), 0x3fU);

	/* Last representable 32-bit inclusive boundaries are valid. */
	{
		struct apple_jpeg_dec_job edge = job;

		edge.input = 0xff800000;
		edge.output_end = U32_MAX;
		n = apple_jpeg_build_decode(&apple_jpeg_t6000, &edge, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x09c), U32_MAX);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, 0x0a8), U32_MAX);
	}

	/* Any >32-bit DMA address or 32-bit end overflow must fail with -ERANGE. */
	for (unsigned int i = 0; i < 5; i++) {
		struct apple_jpeg_dec_job bad = job;
		int ret;

		switch (i) {
		case 0:
			bad.input |= BIT_ULL(32);
			break;
		case 1:
			bad.input = 0xffffffe0;
			break;
		case 2:
			bad.luma |= BIT_ULL(32);
			bad.chroma = bad.luma + dl.chroma_offset;
			bad.output_end = bad.luma + dl.sizeimage - 1;
			break;
		case 3:
			bad.chroma |= BIT_ULL(32);
			bad.output_end = bad.chroma + dl.sizeimage;
			break;
		default:
			bad.output_end |= BIT_ULL(32);
			break;
		}
		w[0].value = 0xdeadbeef;
		ret = apple_jpeg_build_decode(&apple_jpeg_t6000, &bad, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_EXPECT_EQ(test, ret, -ERANGE);
		KUNIT_EXPECT_EQ(test, w[0].value, 0xdeadbeefU);
	}
}

/*
 * Encode/decode builders must verify that the full luma and chroma DMA spans
 * fit inside [luma/chroma, input_end] and [luma, chroma) / [chroma, output_end]
 * without overlap or u64 wrap, and raw/decode layout helpers must saturate on
 * 32-bit overflow rather than wrapping to zero or a smaller size.
 */
static void apple_jpeg_plane_bounds_and_layout_overflow_test(struct kunit *test)
{
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	const struct apple_jpeg_reg_layout *wide = apple_jpeg_t8140.layout;
	const struct apple_jpeg_reg_layout *t6050 = apple_jpeg_t6050.layout;
	struct apple_jpeg_layout rl;
	struct apple_jpeg_dec_layout dl;
	struct apple_jpeg_job enc;
	struct apple_jpeg_dec_job dec;

	KUNIT_ASSERT_NOT_NULL(test, w);

	/* Encode 4:2:0: exact input_end succeeds; 1 byte short on chroma or luma fails. */
	apple_jpeg_raw_layout(1920, 1080, AJ_SUBSAMPLING_420, &rl);
	enc = apple_jpeg_test_job();
	enc.chroma = enc.luma + rl.chroma_offset;
	enc.input_end = enc.luma + rl.sizeimage - 1;
	KUNIT_EXPECT_GT(test, apple_jpeg_build_job(wide, &enc, w, APPLE_JPEG_MAX_WRITES), 0);
	enc.input_end--;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(wide, &enc, w, APPLE_JPEG_MAX_WRITES), -EINVAL);

	/* Encode 4:2:2 / 4:4:4: chroma plane exceeding input_end must fail. */
	apple_jpeg_raw_layout(1920, 1080, AJ_SUBSAMPLING_422, &rl);
	enc = apple_jpeg_test_job();
	enc.subsampling = AJ_SUBSAMPLING_422;
	enc.chroma = enc.luma + rl.chroma_offset;
	enc.input_end = enc.luma + rl.sizeimage - 1;
	KUNIT_EXPECT_GT(test, apple_jpeg_build_job(wide, &enc, w, APPLE_JPEG_MAX_WRITES), 0);
	enc.input_end--;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(wide, &enc, w, APPLE_JPEG_MAX_WRITES), -EINVAL);

	apple_jpeg_raw_layout(1920, 1080, AJ_SUBSAMPLING_444, &rl);
	enc = apple_jpeg_test_job();
	enc.subsampling = AJ_SUBSAMPLING_444;
	enc.chroma_stride = rl.chroma_stride;
	enc.chroma = enc.luma + rl.chroma_offset;
	enc.input_end = enc.luma + rl.sizeimage - 1;
	KUNIT_EXPECT_GT(test, apple_jpeg_build_job(t6050, &enc, w, APPLE_JPEG_MAX_WRITES), 0);
	enc.input_end--;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(t6050, &enc, w, APPLE_JPEG_MAX_WRITES), -EINVAL);

	/* Encode GREY: MCU-padded luma must fit within input_end. */
	apple_jpeg_raw_layout(640, 481, AJ_SUBSAMPLING_GREY, &rl);
	enc = apple_jpeg_test_job();
	enc.width = 640;
	enc.height = 481;
	enc.subsampling = AJ_SUBSAMPLING_GREY;
	enc.luma_stride = rl.bytesperline;
	enc.chroma_stride = 0;
	enc.chroma = enc.luma;
	enc.input_end = enc.luma + rl.sizeimage - 1;
	KUNIT_EXPECT_GT(test, apple_jpeg_build_job(t6050, &enc, w, APPLE_JPEG_MAX_WRITES), 0);
	enc.input_end--;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(t6050, &enc, w, APPLE_JPEG_MAX_WRITES), -EINVAL);

	/* Decode: exact boundaries succeed; overlapping chroma or short output_end fail. */
	dec = apple_jpeg_test_dec_job();
	KUNIT_EXPECT_GT(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &dec, w,
						      APPLE_JPEG_MAX_WRITES), 0);
	dec.output_end--;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &dec, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);
	dec = apple_jpeg_test_dec_job();
	dec.chroma -= 32;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &dec, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);
	dec = apple_jpeg_test_dec_job();
	dec.chroma = dec.luma;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &dec, w,
						      APPLE_JPEG_MAX_WRITES), -EINVAL);

	/* Layout helpers: 65535x65535 and U32_MAX must saturate, never wrap to 0 or smaller. */
	apple_jpeg_raw_layout(65535, 65535, AJ_SUBSAMPLING_420, &rl);
	KUNIT_EXPECT_EQ(test, rl.bytesperline, 65536U);
	KUNIT_EXPECT_EQ(test, rl.chroma_offset, 65536U * 65535U);
	KUNIT_EXPECT_EQ(test, rl.sizeimage, U32_MAX);

	apple_jpeg_raw_layout(U32_MAX, U32_MAX, AJ_SUBSAMPLING_444, &rl);
	KUNIT_EXPECT_EQ(test, rl.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, rl.sizeimage, U32_MAX);

	apple_jpeg_dec_layout(65535, 65535, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, &dl);
	KUNIT_EXPECT_EQ(test, dl.coded_width, 65536U);
	KUNIT_EXPECT_EQ(test, dl.coded_height, 65536U);
	KUNIT_EXPECT_EQ(test, dl.chroma_offset, U32_MAX);
	KUNIT_EXPECT_EQ(test, dl.sizeimage, U32_MAX);

	apple_jpeg_dec_layout(49152, 49152, AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_444, &dl);
	KUNIT_EXPECT_EQ(test, dl.chroma_offset, 49152U * 49152U);
	KUNIT_EXPECT_EQ(test, dl.sizeimage, U32_MAX);

	/* 64-bit plane end wraparound must fail with -ERANGE; NULL layouts are safe. */
	enc = apple_jpeg_test_job();
	enc.chroma = U64_MAX - 31;
	enc.input_end = U64_MAX;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_job(wide, &enc, w, APPLE_JPEG_MAX_WRITES), -ERANGE);

	dec = apple_jpeg_test_dec_job();
	dec.chroma = U64_MAX - 31;
	dec.output_end = U64_MAX;
	KUNIT_EXPECT_EQ(test, apple_jpeg_build_decode(&apple_jpeg_t8140, &dec, w,
						      APPLE_JPEG_MAX_WRITES), -ERANGE);

	apple_jpeg_raw_layout(1920, 1080, AJ_SUBSAMPLING_420, NULL);
	apple_jpeg_dec_layout(1920, 1080, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, NULL);
}

struct aj_test_wd_obs {
	unsigned int writes;
	unsigned int resets;
	unsigned int resets_at_finish;
	int reset_error;
	int power_off_error;
	unsigned int power_checks;
	struct v4l2_m2m_dev *m2m;
	struct v4l2_m2m_ctx *m2m_ctx;
	unsigned int finishes;
	struct apple_jpeg_ctx *finished_ctx;
	int finish_err;
	unsigned int frees;
};

static void aj_test_stub_write(struct apple_jpeg *jpeg, u32 reg, u32 val)
{
	struct kunit *test = kunit_get_current_test();
	struct aj_test_wd_obs *obs = test ? test->priv : NULL;

	if (obs)
		obs->writes++;
}

static int aj_test_stub_reset(struct apple_jpeg *jpeg)
{
	struct kunit *test = kunit_get_current_test();
	struct aj_test_wd_obs *obs = test->priv;

	obs->resets++;
	return obs->reset_error;
}

static int aj_test_stub_power_off(struct apple_jpeg *jpeg)
{
	struct kunit *test = kunit_get_current_test();
	struct aj_test_wd_obs *obs = test->priv;

	obs->power_checks++;
	return obs->power_off_error;
}

static void aj_test_stub_finish(struct apple_jpeg *jpeg,
				struct apple_jpeg_ctx *ctx, int err)
{
	struct kunit *test = kunit_get_current_test();
	struct aj_test_wd_obs *obs = test ? test->priv : NULL;

	if (obs) {
		obs->resets_at_finish = obs->resets;
		obs->finishes++;
		obs->finished_ctx = ctx;
		obs->finish_err = err;
		if (obs->m2m_ctx)
			v4l2_m2m_job_finish(obs->m2m, obs->m2m_ctx);
	}
}

static void aj_test_stub_free(struct v4l2_device *v4l2_dev)
{
	struct aj_test_wd_obs *obs = kunit_get_current_test()->priv;

	obs->frees++;
}

static int aj_test_stub_force_suspend_fail(struct device *dev)
{
	return -EBUSY;
}

static void aj_test_free_dev_action(void *data)
{
	aj_kunit_free_dev(data);
}

static void aj_test_release_m2m_action(void *data)
{
	v4l2_m2m_release(data);
}

static void aj_test_pm_disable_action(void *data)
{
	pm_runtime_disable(data);
}

struct aj_test_m2m_ctx {
	struct device *dev;
	struct mutex lock;	/* serialises test vb2 queues */
	struct v4l2_m2m_dev *m2m_dev;
	struct v4l2_m2m_ctx *m2m_ctx;
	unsigned int pending;
	unsigned int run_count;
	bool hold_job;
};

static int aj_test_m2m_job_ready(void *priv)
{
	struct aj_test_m2m_ctx *tctx = priv;

	return tctx->pending > 0;
}

static void aj_test_m2m_device_run(void *priv)
{
	struct aj_test_m2m_ctx *tctx = priv;

	tctx->pending--;
	tctx->run_count++;
	if (tctx->hold_job)
		return;
	v4l2_m2m_job_finish(tctx->m2m_dev, tctx->m2m_ctx);
}

static const struct v4l2_m2m_ops aj_test_m2m_ops = {
	.device_run = aj_test_m2m_device_run,
	.job_ready = aj_test_m2m_job_ready,
};

static int aj_test_queue_setup(struct vb2_queue *q, unsigned int *nbufs,
			       unsigned int *nplanes, unsigned int sizes[],
			       struct device *alloc_devs[])
{
	return 0;
}

static void aj_test_buf_queue(struct vb2_buffer *vb)
{
}

static const struct vb2_ops aj_test_vb2_ops = {
	.queue_setup = aj_test_queue_setup,
	.buf_queue = aj_test_buf_queue,
};

static int aj_test_queue_init(void *priv, struct vb2_queue *src,
			      struct vb2_queue *dst)
{
	struct aj_test_m2m_ctx *tctx = priv;
	int ret;

	src->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->io_modes = VB2_MMAP;
	src->drv_priv = tctx;
	src->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src->ops = &aj_test_vb2_ops;
	src->mem_ops = &vb2_dma_contig_memops;
	src->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src->lock = &tctx->lock;
	src->dev = tctx->dev;
	ret = vb2_queue_init(src);
	if (ret)
		return ret;

	dst->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst->io_modes = VB2_MMAP;
	dst->drv_priv = tctx;
	dst->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst->ops = &aj_test_vb2_ops;
	dst->mem_ops = &vb2_dma_contig_memops;
	dst->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst->lock = &tctx->lock;
	dst->dev = tctx->dev;
	return vb2_queue_init(dst);
}

static void aj_test_release_m2m_ctx_action(void *data)
{
	struct v4l2_m2m_ctx *m2m_ctx = data;

	v4l2_m2m_get_src_vq(m2m_ctx)->streaming = 0;
	v4l2_m2m_get_dst_vq(m2m_ctx)->streaming = 0;
	v4l2_m2m_ctx_release(m2m_ctx);
}

static void apple_jpeg_watchdog_unpowered_no_mmio_test(struct kunit *test)
{
	struct apple_jpeg_ctx *dummy_ctx = (struct apple_jpeg_ctx *)(uintptr_t)0x1234;
	struct apple_jpeg_ctx *active = dummy_ctx;
	struct aj_test_wd_obs *obs;
	struct device *dev;
	struct apple_jpeg *jpeg;
	int ret;

	obs = kunit_kzalloc(test, sizeof(*obs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, obs);

	dev = kunit_device_register(test, "aj-watchdog-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	jpeg = aj_kunit_alloc_dev(dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	ret = kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg);
	KUNIT_ASSERT_EQ(test, ret, 0);

	pm_runtime_enable(dev);
	ret = kunit_add_action_or_reset(test, aj_test_pm_disable_action, dev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	test->priv = obs;
	kunit_activate_static_stub(test, aj_write, aj_test_stub_write);
	kunit_activate_static_stub(test, aj_reset, aj_test_stub_reset);
	kunit_activate_static_stub(test, aj_verify_power_off, aj_test_stub_power_off);
	kunit_activate_static_stub(test, aj_finish, aj_test_stub_finish);

	/*
	 * Case 1: runtime PM is enabled and the device is RPM_SUSPENDED.
	 * Watchdog must retire the active job without touching engine MMIO.
	 */
	pm_runtime_get_noresume(dev);
	aj_kunit_set_watchdog_state(jpeg, dummy_ctx, jiffies - 1, false);
	aj_kunit_run_watchdog(jpeg);
	aj_kunit_get_watchdog_state(jpeg, &active, NULL);

	KUNIT_EXPECT_EQ(test, obs->writes, 0U);
	KUNIT_EXPECT_EQ(test, obs->resets, 0U);
	KUNIT_EXPECT_EQ(test, obs->finishes, 1U);
	KUNIT_EXPECT_PTR_EQ(test, obs->finished_ctx, dummy_ctx);
	KUNIT_EXPECT_EQ(test, obs->finish_err, -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, active);
	KUNIT_EXPECT_EQ(test, obs->power_checks, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dev->power.usage_count), 1);

	/*
	 * Case 2: device is RPM_ACTIVE. Watchdog pins PM under hw_lock,
	 * quiesces AJ_MAIN_RUN + AJ_IRQ_MASK, and releases its PM reference.
	 */
	*obs = (struct aj_test_wd_obs){};
	pm_runtime_disable(dev);
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(dev), 0);
	pm_runtime_enable(dev);
	aj_kunit_set_watchdog_state(jpeg, dummy_ctx, jiffies - 1, false);
	aj_kunit_run_watchdog(jpeg);
	aj_kunit_get_watchdog_state(jpeg, &active, NULL);

	KUNIT_EXPECT_EQ(test, obs->resets_at_finish, 1U);
	KUNIT_EXPECT_EQ(test, obs->writes, 2U);
	KUNIT_EXPECT_EQ(test, obs->finishes, 1U);
	KUNIT_EXPECT_EQ(test, obs->finish_err, -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, active);
	KUNIT_EXPECT_EQ(test, atomic_read(&dev->power.usage_count), 1);

	/*
	 * Case 3: stale watchdog firing before current job's deadline must not
	 * cancel the job or touch MMIO.
	 */
	*obs = (struct aj_test_wd_obs){};
	aj_kunit_set_watchdog_state(jpeg, dummy_ctx,
				    jiffies + msecs_to_jiffies(60000), false);
	aj_kunit_run_watchdog(jpeg);
	aj_kunit_get_watchdog_state(jpeg, &active, NULL);

	KUNIT_EXPECT_EQ(test, obs->writes, 0U);
	KUNIT_EXPECT_EQ(test, obs->finishes, 0U);
	KUNIT_EXPECT_PTR_EQ(test, active, dummy_ctx);
	aj_kunit_set_watchdog_state(jpeg, NULL, 0, false);
	pm_runtime_put_noidle(dev);
}

static const struct file_operations aj_test_fops = {
	.owner = THIS_MODULE,
};

static void apple_jpeg_persistent_failure_test(struct kunit *test)
{
	struct aj_test_wd_obs obs = { .reset_error = -ETIMEDOUT,
				      .power_off_error = -EBUSY };
	struct aj_test_m2m_ctx *tctx;
	struct v4l2_m2m_dev *m2m;
	struct apple_jpeg_ctx *ctx;
	struct apple_jpeg *jpeg;
	struct device *dev;
	struct file *file;
	bool pending;

	dev = kunit_device_register(test, "aj-recovery");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	m2m = v4l2_m2m_init(&aj_test_m2m_ops);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, m2m);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_release_m2m_action, m2m), 0);
	jpeg = aj_kunit_alloc_dev(dev, m2m);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg), 0);
	tctx = kunit_kzalloc(test, sizeof(*tctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tctx);
	tctx->hold_job = true;
	tctx->dev = dev;
	tctx->m2m_dev = m2m;
	mutex_init(&tctx->lock);
	tctx->m2m_ctx = v4l2_m2m_ctx_init(m2m, tctx, aj_test_queue_init);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tctx->m2m_ctx);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_release_m2m_ctx_action,
							tctx->m2m_ctx), 0);
	v4l2_m2m_set_src_buffered(tctx->m2m_ctx, true);
	v4l2_m2m_set_dst_buffered(tctx->m2m_ctx, true);
	v4l2_m2m_get_src_vq(tctx->m2m_ctx)->streaming = 1;
	v4l2_m2m_get_dst_vq(tctx->m2m_ctx)->streaming = 1;
	obs.m2m = m2m;
	obs.m2m_ctx = tctx->m2m_ctx;
	file = anon_inode_getfile("aj-test", &aj_test_fops, NULL, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	ctx = aj_kunit_start_job(jpeg, file, tctx->m2m_ctx);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = &obs;
	kunit_activate_static_stub(test, aj_write, aj_test_stub_write);
	kunit_activate_static_stub(test, aj_reset, aj_test_stub_reset);
	kunit_activate_static_stub(test, aj_verify_power_off, aj_test_stub_power_off);
	kunit_activate_static_stub(test, aj_finish, aj_test_stub_finish);

	tctx->pending = 1;
	v4l2_m2m_try_schedule(tctx->m2m_ctx);
	KUNIT_EXPECT_PTR_EQ(test, v4l2_m2m_get_curr_priv(m2m), tctx);

	/* Runtime PM disabled, even with an active status and a job pin. */
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(dev), 0);
	pm_runtime_get_noresume(dev);
	aj_kunit_run_watchdog(jpeg);
	aj_kunit_get_watchdog_state(jpeg, NULL, &pending);
	KUNIT_EXPECT_FALSE(test, pending);
	KUNIT_EXPECT_EQ(test, obs.writes, 0U);
	KUNIT_EXPECT_EQ(test, obs.resets, 0U);
	KUNIT_EXPECT_EQ(test, obs.finishes, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dev->power.usage_count), 1);

	pm_runtime_enable(dev);
	KUNIT_EXPECT_EQ(test, aj_streamoff(file, NULL, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE), -EBUSY);
	KUNIT_EXPECT_EQ(test, obs.resets, 1U);
	KUNIT_EXPECT_EQ(test, obs.writes, 2U);
	KUNIT_EXPECT_EQ(test, obs.finishes, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dev->power.usage_count), 1);
	KUNIT_EXPECT_EQ(test, file_count(file), 2UL);
	fput(file);	/* Last userspace close leaves DMA and its queues pinned. */
	KUNIT_EXPECT_EQ(test, aj_suspend(dev), -EBUSY);
	KUNIT_EXPECT_EQ(test, file_count(file), 1UL);
	KUNIT_EXPECT_PTR_EQ(test, v4l2_m2m_get_curr_priv(m2m), tctx);
	KUNIT_EXPECT_EQ(test, obs.finishes, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&dev->power.usage_count), 1);
	aj_kunit_run_watchdog(jpeg);
	KUNIT_EXPECT_EQ(test, obs.power_checks, 3U);

	/* Cancellation and suspend can retry, each with one bounded attempt. */
	obs.power_off_error = 0;
	KUNIT_EXPECT_EQ(test, aj_suspend(dev), 0);
	KUNIT_EXPECT_EQ(test, obs.finishes, 1U);
	KUNIT_EXPECT_PTR_EQ(test, obs.finished_ctx, ctx);
	KUNIT_EXPECT_EQ(test, obs.power_checks, 4U);
	KUNIT_EXPECT_NULL(test, v4l2_m2m_get_curr_priv(m2m));
	/* The finish stub observes completion without consuming the job pin. */
	pm_runtime_put_noidle(dev);
	pm_runtime_disable(dev);
}

/* A completed job: the engine reports done and the completion interrupt. */
static u32 aj_test_stub_read_done(struct apple_jpeg *jpeg, u32 reg)
{
	if (reg == AJ_STATUS)
		return AJ_STATUS_DONE;
	if (reg == AJ_INT_STATUS)
		return apple_jpeg_t6050.int_done_mask;
	return 0;
}

struct aj_test_irq_thread {
	struct kunit *test;
	struct apple_jpeg *jpeg;
	struct completion done;
	irqreturn_t ret;
};

/* The job's completion interrupt, while STREAMOFF is waiting for it. */
static int aj_test_irq_fn(void *data)
{
	struct aj_test_irq_thread *irq = data;

	current->kunit_test = irq->test;
	msleep(20);
	irq->ret = aj_kunit_irq(irq->jpeg);
	current->kunit_test = NULL;
	complete(&irq->done);
	return 0;
}

/*
 * STREAMOFF with this context's job still on the engine: the job ends on its
 * own interrupt, as the mem2mem core expects. Resetting the engine under it
 * abandons the DMA it has in flight; the DART then cannot invalidate the
 * buffers vb2 unmaps next (aurora-silicon/linux#7238).
 */
static void apple_jpeg_streamoff_waits_for_running_job_test(struct kunit *test)
{
	struct aj_test_wd_obs obs = {};
	struct aj_test_irq_thread irq = { .test = test };
	struct aj_test_m2m_ctx *tctx;
	struct task_struct *thread;
	struct v4l2_m2m_dev *m2m;
	struct apple_jpeg_ctx *ctx, *active;
	struct apple_jpeg *jpeg;
	struct device *dev;
	struct file *file;

	dev = kunit_device_register(test, "aj-streamoff-wait");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	m2m = v4l2_m2m_init(&aj_test_m2m_ops);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, m2m);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_release_m2m_action, m2m), 0);
	jpeg = aj_kunit_alloc_dev(dev, m2m);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg), 0);
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6050);
	tctx = kunit_kzalloc(test, sizeof(*tctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tctx);
	tctx->hold_job = true;
	tctx->dev = dev;
	tctx->m2m_dev = m2m;
	mutex_init(&tctx->lock);
	tctx->m2m_ctx = v4l2_m2m_ctx_init(m2m, tctx, aj_test_queue_init);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tctx->m2m_ctx);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_release_m2m_ctx_action,
							tctx->m2m_ctx), 0);
	v4l2_m2m_set_src_buffered(tctx->m2m_ctx, true);
	v4l2_m2m_set_dst_buffered(tctx->m2m_ctx, true);
	v4l2_m2m_get_src_vq(tctx->m2m_ctx)->streaming = 1;
	v4l2_m2m_get_dst_vq(tctx->m2m_ctx)->streaming = 1;
	obs.m2m = m2m;
	obs.m2m_ctx = tctx->m2m_ctx;
	file = anon_inode_getfile("aj-test", &aj_test_fops, NULL, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	ctx = aj_kunit_start_job(jpeg, file, tctx->m2m_ctx);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	/* A job that has just started: its deadline is the full job timeout. */
	aj_kunit_set_watchdog_state(jpeg, ctx, jiffies + msecs_to_jiffies(2000), false);
	test->priv = &obs;
	kunit_activate_static_stub(test, aj_write, aj_test_stub_write);
	kunit_activate_static_stub(test, aj_read, aj_test_stub_read_done);
	kunit_activate_static_stub(test, aj_reset, aj_test_stub_reset);
	kunit_activate_static_stub(test, aj_verify_power_off, aj_test_stub_power_off);
	kunit_activate_static_stub(test, aj_finish, aj_test_stub_finish);

	tctx->pending = 1;
	v4l2_m2m_try_schedule(tctx->m2m_ctx);
	KUNIT_EXPECT_PTR_EQ(test, v4l2_m2m_get_curr_priv(m2m), tctx);
	/* Powered, with the job's runtime PM reference: recovery could reset. */
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(dev), 0);
	pm_runtime_enable(dev);
	pm_runtime_get_noresume(dev);

	init_completion(&irq.done);
	irq.jpeg = jpeg;
	thread = kthread_run(aj_test_irq_fn, &irq, "aj-test-irq");
	KUNIT_ASSERT_FALSE(test, IS_ERR(thread));

	KUNIT_EXPECT_EQ(test, aj_streamoff(file, NULL, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE), 0);
	wait_for_completion(&irq.done);

	KUNIT_EXPECT_EQ(test, irq.ret, IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, obs.resets, 0U);
	KUNIT_EXPECT_EQ(test, obs.finishes, 1U);
	KUNIT_EXPECT_PTR_EQ(test, obs.finished_ctx, ctx);
	KUNIT_EXPECT_EQ(test, obs.finish_err, 0);
	aj_kunit_get_watchdog_state(jpeg, &active, NULL);
	KUNIT_EXPECT_NULL(test, active);
	KUNIT_EXPECT_NULL(test, v4l2_m2m_get_curr_priv(m2m));
	KUNIT_EXPECT_EQ(test, file_count(file), 1UL);	/* The job's reference dropped. */
	fput(file);
	pm_runtime_put_noidle(dev);
	pm_runtime_disable(dev);
}

/* Unbind during a job whose DMA cannot be fenced, as after a hung engine. */
static void apple_jpeg_unbind_job_test(struct kunit *test)
{
	struct aj_test_wd_obs obs = { .reset_error = -ETIMEDOUT,
				      .power_off_error = -EBUSY };
	struct aj_test_m2m_ctx *tctx;
	struct v4l2_device *v4l2;
	struct v4l2_m2m_dev *m2m;
	struct apple_jpeg_ctx *ctx;
	struct apple_jpeg *jpeg;
	struct device *dev;
	struct file *file;
	bool pending;

	dev = kunit_device_register(test, "aj-unbind");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	m2m = v4l2_m2m_init(&aj_test_m2m_ops);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, m2m);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_release_m2m_action, m2m), 0);
	jpeg = aj_kunit_alloc_dev(dev, m2m);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg), 0);
	v4l2 = aj_kunit_v4l2_dev(jpeg);
	KUNIT_ASSERT_EQ(test, v4l2_device_register(dev, v4l2), 0);
	v4l2->release = aj_free;
	v4l2_device_get(v4l2);	/* An open video node. */
	tctx = kunit_kzalloc(test, sizeof(*tctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tctx);
	tctx->hold_job = true;
	tctx->dev = dev;
	tctx->m2m_dev = m2m;
	mutex_init(&tctx->lock);
	tctx->m2m_ctx = v4l2_m2m_ctx_init(m2m, tctx, aj_test_queue_init);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tctx->m2m_ctx);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_release_m2m_ctx_action,
							tctx->m2m_ctx), 0);
	v4l2_m2m_set_src_buffered(tctx->m2m_ctx, true);
	v4l2_m2m_set_dst_buffered(tctx->m2m_ctx, true);
	v4l2_m2m_get_src_vq(tctx->m2m_ctx)->streaming = 1;
	v4l2_m2m_get_dst_vq(tctx->m2m_ctx)->streaming = 1;
	obs.m2m = m2m;
	obs.m2m_ctx = tctx->m2m_ctx;
	file = anon_inode_getfile("aj-test", &aj_test_fops, NULL, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	ctx = aj_kunit_start_job(jpeg, file, tctx->m2m_ctx);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = &obs;
	kunit_activate_static_stub(test, aj_write, aj_test_stub_write);
	kunit_activate_static_stub(test, aj_reset, aj_test_stub_reset);
	kunit_activate_static_stub(test, aj_verify_power_off, aj_test_stub_power_off);
	kunit_activate_static_stub(test, aj_finish, aj_test_stub_finish);
	kunit_activate_static_stub(test, aj_free, aj_test_stub_free);

	tctx->pending = 1;
	v4l2_m2m_try_schedule(tctx->m2m_ctx);
	KUNIT_EXPECT_PTR_EQ(test, v4l2_m2m_get_curr_priv(m2m), tctx);
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(dev), 0);
	pm_runtime_get_noresume(dev);

	/* Runtime PM disabled and power-off refused: unbind keeps the job. */
	KUNIT_EXPECT_EQ(test, aj_unbind(jpeg), -EBUSY);
	KUNIT_EXPECT_EQ(test, obs.writes, 0U);
	KUNIT_EXPECT_EQ(test, obs.finishes, 0U);
	KUNIT_EXPECT_EQ(test, obs.power_checks, 1U);
	KUNIT_EXPECT_PTR_EQ(test, v4l2_m2m_get_curr_priv(m2m), tctx);
	aj_kunit_get_watchdog_state(jpeg, NULL, &pending);
	KUNIT_EXPECT_FALSE(test, pending);
	KUNIT_EXPECT_EQ(test, file_count(file), 2UL);
	fput(file);	/* Last close: the job's reference defers release. */
	KUNIT_EXPECT_EQ(test, file_count(file), 1UL);

	/* Devm teardown drops unbind's reference, not the open node's. */
	aj_cleanup(jpeg);
	KUNIT_EXPECT_EQ(test, obs.frees, 0U);

	/* Once power-off is confirmed the job ends once and drops the file. */
	obs.power_off_error = 0;
	KUNIT_EXPECT_EQ(test, aj_unbind(jpeg), 0);
	KUNIT_EXPECT_EQ(test, obs.finishes, 1U);
	KUNIT_EXPECT_PTR_EQ(test, obs.finished_ctx, ctx);
	KUNIT_EXPECT_EQ(test, obs.finish_err, -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, v4l2_m2m_get_curr_priv(m2m));
	KUNIT_EXPECT_EQ(test, obs.frees, 0U);

	/* The deferred release of the last open file frees the state. */
	v4l2_device_put(v4l2);
	KUNIT_EXPECT_EQ(test, obs.frees, 1U);
	pm_runtime_put_noidle(dev);
}

static void apple_jpeg_suspend_cancels_watchdog_test(struct kunit *test)
{
	struct v4l2_m2m_dev *m2m_dev;
	struct device *dev;
	struct apple_jpeg *jpeg;
	bool pending = true;
	int ret;

	dev = kunit_device_register(test, "aj-suspend-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	m2m_dev = v4l2_m2m_init(&aj_test_m2m_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(m2m_dev));
	ret = kunit_add_action_or_reset(test, aj_test_release_m2m_action,
					m2m_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	jpeg = aj_kunit_alloc_dev(dev, m2m_dev);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	ret = kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg);
	KUNIT_ASSERT_EQ(test, ret, 0);

	aj_kunit_set_watchdog_state(jpeg, NULL, 0, true);
	aj_kunit_get_watchdog_state(jpeg, NULL, &pending);
	KUNIT_ASSERT_TRUE(test, pending);

	KUNIT_EXPECT_EQ(test, aj_suspend(dev), 0);
	aj_kunit_get_watchdog_state(jpeg, NULL, &pending);
	KUNIT_EXPECT_FALSE(test, pending);
}

static void apple_jpeg_suspend_error_resumes_m2m_test(struct kunit *test)
{
	struct aj_test_m2m_ctx *tctx;
	struct v4l2_m2m_dev *m2m_dev;
	struct v4l2_m2m_ctx *m2m_ctx;
	struct device *dev;
	struct apple_jpeg *jpeg;
	bool pending = true;
	int ret;

	tctx = kunit_kzalloc(test, sizeof(*tctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tctx);

	dev = kunit_device_register(test, "aj-suspend-err-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	m2m_dev = v4l2_m2m_init(&aj_test_m2m_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(m2m_dev));
	ret = kunit_add_action_or_reset(test, aj_test_release_m2m_action,
					m2m_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	tctx->dev = dev;
	mutex_init(&tctx->lock);
	tctx->m2m_dev = m2m_dev;
	m2m_ctx = v4l2_m2m_ctx_init(m2m_dev, tctx, aj_test_queue_init);
	KUNIT_ASSERT_FALSE(test, IS_ERR(m2m_ctx));
	tctx->m2m_ctx = m2m_ctx;
	ret = kunit_add_action_or_reset(test, aj_test_release_m2m_ctx_action,
					m2m_ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	v4l2_m2m_set_src_buffered(m2m_ctx, true);
	v4l2_m2m_set_dst_buffered(m2m_ctx, true);
	v4l2_m2m_get_src_vq(m2m_ctx)->streaming = 1;
	v4l2_m2m_get_dst_vq(m2m_ctx)->streaming = 1;

	jpeg = aj_kunit_alloc_dev(dev, m2m_dev);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	ret = kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg);
	KUNIT_ASSERT_EQ(test, ret, 0);

	aj_kunit_set_watchdog_state(jpeg, NULL, 0, true);
	kunit_activate_static_stub(test, aj_force_suspend,
				   aj_test_stub_force_suspend_fail);

	KUNIT_EXPECT_EQ(test, aj_suspend(dev), -EBUSY);
	aj_kunit_get_watchdog_state(jpeg, NULL, &pending);
	KUNIT_EXPECT_FALSE(test, pending);

	/*
	 * After a failed suspend, m2m_dev must have been resumed so new jobs
	 * are not permanently wedged behind QUEUE_PAUSED.
	 */
	tctx->pending = 1;
	v4l2_m2m_try_schedule(m2m_ctx);
	KUNIT_EXPECT_EQ(test, tctx->run_count, 1U);
}

static void aj_test_free_dec_ctx_action(void *data)
{
	aj_kunit_free_dec_ctx(data);
}

static struct apple_jpeg_ctx *
aj_test_setup_dec_m2m(struct kunit *test, const char *name,
		      struct v4l2_m2m_ctx **m2m_ctx_out)
{
	struct aj_test_m2m_ctx *tctx;
	struct v4l2_m2m_dev *m2m_dev;
	struct v4l2_m2m_ctx *m2m_ctx;
	struct device *dev;
	struct apple_jpeg *jpeg;
	struct apple_jpeg_ctx *ctx;
	int ret;

	tctx = kunit_kzalloc(test, sizeof(*tctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tctx);

	dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	m2m_dev = v4l2_m2m_init(&aj_test_m2m_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(m2m_dev));
	ret = kunit_add_action_or_reset(test, aj_test_release_m2m_action,
					m2m_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	jpeg = aj_kunit_alloc_dev(dev, m2m_dev);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	ret = kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ctx = aj_kunit_alloc_dec_ctx(jpeg);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ret = kunit_add_action_or_reset(test, aj_test_free_dec_ctx_action, ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	tctx->dev = dev;
	mutex_init(&tctx->lock);
	tctx->m2m_dev = m2m_dev;
	m2m_ctx = v4l2_m2m_ctx_init(m2m_dev, tctx, aj_test_queue_init);
	KUNIT_ASSERT_FALSE(test, IS_ERR(m2m_ctx));
	tctx->m2m_ctx = m2m_ctx;
	ret = kunit_add_action_or_reset(test, aj_test_release_m2m_ctx_action,
					m2m_ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	aj_kunit_bind_dec_m2m(ctx, m2m_ctx);
	v4l2_m2m_get_src_vq(m2m_ctx)->streaming = 1;
	v4l2_m2m_get_dst_vq(m2m_ctx)->streaming = 1;
	*m2m_ctx_out = m2m_ctx;
	return ctx;
}

static void apple_jpeg_drc_capture_restart_preserves_drain_test(struct kunit *test)
{
	struct v4l2_m2m_ctx *m2m_ctx;
	struct apple_jpeg_ctx *ctx;
	struct vb2_queue *dst_vq;
	bool cap_restart = true, change_last = true;

	ctx = aj_test_setup_dec_m2m(test, "aj-drc-cap-restart", &m2m_ctx);
	dst_vq = v4l2_m2m_get_dst_vq(m2m_ctx);

	aj_kunit_set_dec_state(ctx, true, true, false);
	m2m_ctx->is_draining = true;
	m2m_ctx->next_buf_last = true;

	/* OUTPUT is still streaming: CAPTURE restart preserves pending STOP drain. */
	aj_kunit_stop_streaming(dst_vq);
	dst_vq->streaming = 0;

	KUNIT_EXPECT_TRUE(test, m2m_ctx->is_draining);
	KUNIT_EXPECT_TRUE(test, m2m_ctx->next_buf_last);
	aj_kunit_get_dec_state(ctx, NULL, &cap_restart, &change_last);
	KUNIT_EXPECT_FALSE(test, cap_restart);
	KUNIT_EXPECT_FALSE(test, change_last);
}

static void apple_jpeg_streamoff_both_clears_drain_after_drc_test(struct kunit *test)
{
	struct v4l2_m2m_ctx *m2m_ctx;
	struct apple_jpeg_ctx *ctx;
	struct vb2_queue *src_vq, *dst_vq;
	bool stalled = true, cap_restart = true, change_last = true;

	ctx = aj_test_setup_dec_m2m(test, "aj-drc-streamoff-both", &m2m_ctx);
	src_vq = v4l2_m2m_get_src_vq(m2m_ctx);
	dst_vq = v4l2_m2m_get_dst_vq(m2m_ctx);

	/* DRC already delivered LAST on a CAPTURE buffer, and DEC_CMD_STOP is active. */
	aj_kunit_set_dec_state(ctx, true, true, false);
	m2m_ctx->is_draining = true;

	/* Client stops OUTPUT first, then stops CAPTURE to reuse the fd. */
	aj_kunit_stop_streaming(src_vq);
	src_vq->streaming = 0;
	KUNIT_ASSERT_TRUE(test, m2m_ctx->next_buf_last);

	aj_kunit_stop_streaming(dst_vq);
	dst_vq->streaming = 0;

	/* Drain state must not leak onto the next stream after both queues stop. */
	KUNIT_EXPECT_FALSE(test, m2m_ctx->is_draining);
	KUNIT_EXPECT_FALSE(test, m2m_ctx->next_buf_last);
	KUNIT_EXPECT_FALSE(test, m2m_ctx->has_stopped);
	KUNIT_EXPECT_PTR_EQ(test, m2m_ctx->last_src_buf, NULL);
	aj_kunit_get_dec_state(ctx, &stalled, &cap_restart, &change_last);
	KUNIT_EXPECT_FALSE(test, stalled);
	KUNIT_EXPECT_FALSE(test, cap_restart);
	KUNIT_EXPECT_FALSE(test, change_last);
}

static void apple_jpeg_reverse_streamoff_clears_drain_after_drc_test(struct kunit *test)
{
	struct v4l2_m2m_ctx *m2m_ctx;
	struct apple_jpeg_ctx *ctx;
	struct vb2_queue *src_vq, *dst_vq;
	struct vb2_v4l2_buffer dummy_src = { };
	bool stalled = true, cap_restart = true, change_last = true;

	ctx = aj_test_setup_dec_m2m(test, "aj-drc-reverse-streamoff", &m2m_ctx);
	src_vq = v4l2_m2m_get_src_vq(m2m_ctx);
	dst_vq = v4l2_m2m_get_dst_vq(m2m_ctx);

	/* DRC + DEC_CMD_STOP active; client stops CAPTURE first, then aborts OUTPUT. */
	aj_kunit_set_dec_state(ctx, true, true, false);
	m2m_ctx->is_draining = true;
	m2m_ctx->last_src_buf = &dummy_src;

	aj_kunit_stop_streaming(dst_vq);
	dst_vq->streaming = 0;
	KUNIT_ASSERT_TRUE(test, m2m_ctx->is_draining);
	KUNIT_ASSERT_PTR_EQ(test, m2m_ctx->last_src_buf, &dummy_src);

	aj_kunit_stop_streaming(src_vq);
	src_vq->streaming = 0;

	/* Both queues are stopped: drain state must be cleared, not armed for EOS. */
	KUNIT_EXPECT_FALSE(test, m2m_ctx->is_draining);
	KUNIT_EXPECT_FALSE(test, m2m_ctx->next_buf_last);
	KUNIT_EXPECT_FALSE(test, m2m_ctx->has_stopped);
	KUNIT_EXPECT_PTR_EQ(test, m2m_ctx->last_src_buf, NULL);
	aj_kunit_get_dec_state(ctx, &stalled, &cap_restart, &change_last);
	KUNIT_EXPECT_FALSE(test, stalled);
	KUNIT_EXPECT_FALSE(test, cap_restart);
	KUNIT_EXPECT_FALSE(test, change_last);
}

static void apple_jpeg_output_seek_clears_empty_drc_wedge_test(struct kunit *test)
{
	struct v4l2_m2m_ctx *m2m_ctx;
	struct apple_jpeg_ctx *ctx;
	struct vb2_queue *src_vq;
	bool stalled = true, cap_restart = true, change_last = true;

	ctx = aj_test_setup_dec_m2m(test, "aj-drc-output-seek", &m2m_ctx);
	src_vq = v4l2_m2m_get_src_vq(m2m_ctx);

	/* DRC fired on empty CAPTURE before aj_dec_adopt(): LAST not yet delivered. */
	aj_kunit_set_dec_state(ctx, true, true, true);

	/* OUTPUT-only seek drops the stalling JPEG without restarting CAPTURE. */
	aj_kunit_stop_streaming(src_vq);
	src_vq->streaming = 0;

	aj_kunit_get_dec_state(ctx, &stalled, &cap_restart, &change_last);
	KUNIT_EXPECT_FALSE(test, stalled);
	KUNIT_EXPECT_FALSE(test, change_last);
	KUNIT_EXPECT_FALSE(test, cap_restart);
}

static void apple_jpeg_output_seek_after_adopt_preserves_drc_restart_test(struct kunit *test)
{
	struct v4l2_m2m_ctx *m2m_ctx;
	struct apple_jpeg_ctx *ctx;
	struct vb2_queue *src_vq, *dst_vq;
	bool stalled = true, cap_restart = false, change_last = false;

	ctx = aj_test_setup_dec_m2m(test, "aj-drc-post-adopt-seek", &m2m_ctx);
	src_vq = v4l2_m2m_get_src_vq(m2m_ctx);
	dst_vq = v4l2_m2m_get_dst_vq(m2m_ctx);

	/*
	 * aj_dec_adopt() already switched ctx->cfg/ctx->dst to the new format
	 * and cleared ctx->stalled, while LAST has not yet been delivered.
	 */
	aj_kunit_set_dec_state(ctx, false, true, true);

	/* OUTPUT-only seek must not drop cap_restart/change_last after adoption. */
	aj_kunit_stop_streaming(src_vq);
	src_vq->streaming = 0;

	aj_kunit_get_dec_state(ctx, &stalled, &cap_restart, &change_last);
	KUNIT_EXPECT_FALSE(test, stalled);
	KUNIT_EXPECT_TRUE(test, change_last);
	KUNIT_EXPECT_TRUE(test, cap_restart);

	/* Stopping CAPTURE finishes the restart cleanly. */
	aj_kunit_stop_streaming(dst_vq);
	dst_vq->streaming = 0;

	aj_kunit_get_dec_state(ctx, &stalled, &cap_restart, &change_last);
	KUNIT_EXPECT_FALSE(test, change_last);
	KUNIT_EXPECT_FALSE(test, cap_restart);
}

/*
 * The decoder reads from the picture it writes, so its CAPTURE buffers are mapped
 * for both directions. The JPEGs it reads and both queues of the encoder keep the
 * direction of the queue.
 */
static void apple_jpeg_queue_dma_dir_test(struct kunit *test)
{
	struct v4l2_m2m_ctx *m2m_ctx;
	struct apple_jpeg_ctx *ctx = aj_test_setup_dec_m2m(test, "aj-queue-dir", &m2m_ctx);
	struct vb2_queue *q;

	/* two queues each for the encoder and the decoder */
	q = kunit_kcalloc(test, 4, sizeof(*q), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, q);
	KUNIT_ASSERT_EQ(test, aj_kunit_queue_init(ctx, false, &q[0], &q[1]), 0);
	KUNIT_EXPECT_EQ(test, q[0].dma_dir, DMA_TO_DEVICE);
	KUNIT_EXPECT_EQ(test, q[1].dma_dir, DMA_FROM_DEVICE);
	KUNIT_ASSERT_EQ(test, aj_kunit_queue_init(ctx, true, &q[2], &q[3]), 0);
	KUNIT_EXPECT_EQ(test, q[2].dma_dir, DMA_TO_DEVICE);
	KUNIT_EXPECT_EQ(test, q[3].dma_dir, DMA_BIDIRECTIONAL);
}

/* 4:2:0 decodes whole 16x16 blocks: the buffer is larger than the picture. */
static void apple_jpeg_dec_selection_test(struct kunit *test)
{
	static const struct {
		u32 target, width, height;
	} cases[] = {
		{ V4L2_SEL_TGT_COMPOSE, 1918, 1078 },
		{ V4L2_SEL_TGT_COMPOSE_DEFAULT, 1918, 1078 },
		{ V4L2_SEL_TGT_COMPOSE_PADDED, 1920, 1088 },
		{ V4L2_SEL_TGT_COMPOSE_BOUNDS, 1920, 1088 },
	};
	struct v4l2_m2m_ctx *m2m_ctx;
	struct apple_jpeg_ctx *ctx = aj_test_setup_dec_m2m(test, "aj-selection", &m2m_ctx);

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct v4l2_selection s = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.target = cases[i].target,
		};

		KUNIT_ASSERT_EQ(test, aj_kunit_dec_selection(ctx, 1918, 1078, &s), 0);
		KUNIT_EXPECT_EQ_MSG(test, s.r.width, cases[i].width, "target %#x", s.target);
		KUNIT_EXPECT_EQ_MSG(test, s.r.height, cases[i].height, "target %#x", s.target);
	}
}

static void apple_jpeg_low_quality_quant_job_test(struct kunit *test)
{
	static const u32 qualities[] = { 1, 38, 43 };
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);
	struct apple_jpeg_job job = apple_jpeg_test_job();
	u8 luma[64], chroma[64];

	KUNIT_ASSERT_NOT_NULL(test, w);
	job.luma = 0x100000;
	job.chroma = 0x400000;
	job.input_end = 0x4fffff;
	job.output = 0x1000000;

	/*
	 * Quality <= 43 yields quant entries >= 128; packing them into the
	 * legacy32 AJ_QTBL registers must not trigger signed << 24 shift UB.
	 */
	for (unsigned int q = 0; q < ARRAY_SIZE(qualities); q++) {
		int n;

		job.quality = qualities[q];
		apple_jpeg_quant_tables(job.quality, luma, chroma);
		n = apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);

		for (unsigned int i = 0; i < 16; i++) {
			u32 exp_y = ((u32)luma[4 * i] << 24) | ((u32)luma[4 * i + 1] << 16) |
				    ((u32)luma[4 * i + 2] << 8) | luma[4 * i + 3];
			u32 exp_c = ((u32)chroma[4 * i] << 24) | ((u32)chroma[4 * i + 1] << 16) |
				    ((u32)chroma[4 * i + 2] << 8) | chroma[4 * i + 3];

			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL(0) + 4 * i), exp_y);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_QTBL(1) + 4 * i), exp_c);
		}
	}
}

static void apple_jpeg_decode_chroma_stride_tile_bound_test(struct kunit *test)
{
	static const struct {
		enum apple_jpeg_subsampling coded;
		enum apple_jpeg_subsampling out;
		u32 cwidth;
		u32 hw_min_stride;
	} cases[] = {
		/* width=17: 4:2:0 -> 4:4:4 writes 2*4*8 = 64 B/row (cwidth=34). */
		{ AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_444, 34, 64 },
		/* width=17: 4:4:4 -> 4:4:4 writes 3*2*8 = 48 B/row (cwidth=34). */
		{ AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_444, 34, 48 },
		/* width=17: 4:2:0 -> 4:2:0 writes 2*2*8 = 32 B/row (cwidth=18). */
		{ AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, 18, 32 },
		/* width=17: 4:2:2 -> 4:2:2 writes 2*2*8 = 32 B/row (cwidth=18). */
		{ AJ_SUBSAMPLING_422, AJ_SUBSAMPLING_422, 18, 32 },
	};
	static const struct apple_jpeg_variant * const variants[] = {
		&apple_jpeg_t6000,
		&apple_jpeg_t6050,
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);

	for (unsigned int v = 0; v < ARRAY_SIZE(variants); v++) {
		for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
			struct apple_jpeg_dec_job job = {
				.width = 17,
				.height = 17,
				.coded = cases[i].coded,
				.out = cases[i].out,
				.input = 0x100000,
				.input_size = 0x1000,
				.luma = 0x200000,
				.chroma = 0x210000,
				.output_end = 0x2fffff,
				.luma_stride = 32,
			};

			job.chroma_stride = cases[i].cwidth;
			KUNIT_EXPECT_EQ(test,
					apple_jpeg_build_decode(variants[v], &job, w,
								APPLE_JPEG_MAX_WRITES),
					-EINVAL);

			job.chroma_stride = cases[i].hw_min_stride - 1;
			KUNIT_EXPECT_EQ(test,
					apple_jpeg_build_decode(variants[v], &job, w,
								APPLE_JPEG_MAX_WRITES),
					-EINVAL);

			job.chroma_stride = cases[i].hw_min_stride;
			KUNIT_EXPECT_GT(test,
					apple_jpeg_build_decode(variants[v], &job, w,
								APPLE_JPEG_MAX_WRITES),
					0);
		}
	}
}

static void apple_jpeg_release_ctrl_event_cleanup(void *data)
{
	v4l2_m2m_release(data);
}

static void apple_jpeg_release_ctrl_event_dummy_run(void *priv)
{
}

static void apple_jpeg_release_unsubscribes_ctrl_events_before_ctrl_free_test(struct kunit *test)
{
	static const struct v4l2_m2m_ops dummy_ops = {
		.device_run = apple_jpeg_release_ctrl_event_dummy_run,
	};
	struct device *dev = kunit_device_register(test, "apple-jpeg-rel-test");
	struct v4l2_m2m_dev *m2m_dev;
	struct apple_jpeg *jpeg;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	m2m_dev = v4l2_m2m_init(&dummy_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(m2m_dev));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_jpeg_release_ctrl_event_cleanup,
						  m2m_dev),
			0);

	jpeg = aj_kunit_alloc_dev(dev, m2m_dev);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg),
			0);
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6000);

	KUNIT_EXPECT_EQ(test, aj_kunit_release_with_ctrl_event(jpeg), 0);
#ifdef CONFIG_DEBUG_MUTEXES
	KUNIT_EXPECT_NE(test, debug_locks, 0);
#endif
}

/* A size above the maximum gets the maximum, up to the largest value. */
static void apple_jpeg_oversized_format_test(struct kunit *test)
{
	static const u32 sizes[] = { 16384, 16385, U32_MAX - 1, U32_MAX };
	struct device *dev = kunit_device_register(test, "apple-jpeg-fmt-test");
	struct apple_jpeg *jpeg;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	jpeg = aj_kunit_alloc_dev(dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg),
			0);
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6000);

	for (unsigned int i = 0; i < ARRAY_SIZE(sizes); i++) {
		struct v4l2_pix_format_mplane pix = {
			.width = sizes[i],
			.height = sizes[i],
			.pixelformat = V4L2_PIX_FMT_NV12,
		};

		aj_fill_raw(jpeg, &pix);
		KUNIT_EXPECT_EQ(test, pix.width, 16384U);
		KUNIT_EXPECT_EQ(test, pix.height, 16384U);
	}
}

static void apple_jpeg_rgb_layout_test(struct kunit *test)
{
	struct apple_jpeg_layout rl;
	struct apple_jpeg_dec_layout dl;

	/* Encoder RGB32 pads width to 16 pixels (64 B) and height to 16 rows. */
	apple_jpeg_rgb_layout(1920, 1080, &rl);
	KUNIT_EXPECT_EQ(test, rl.bytesperline, 7680U);
	KUNIT_EXPECT_EQ(test, rl.chroma_stride, 0U);
	KUNIT_EXPECT_EQ(test, rl.chroma_offset, 0U);
	KUNIT_EXPECT_EQ(test, rl.sizeimage, 7680U * 1088U);

	apple_jpeg_rgb_layout(318, 157, &rl);
	KUNIT_EXPECT_EQ(test, rl.bytesperline, 1280U);
	KUNIT_EXPECT_EQ(test, rl.sizeimage, 1280U * 160U);

	/* Saturation on u32 overflow and NULL safety. */
	apple_jpeg_rgb_layout(65535, 65535, &rl);
	KUNIT_EXPECT_EQ(test, rl.bytesperline, 65536U * 4U);
	KUNIT_EXPECT_EQ(test, rl.sizeimage, U32_MAX);
	apple_jpeg_rgb_layout(U32_MAX, U32_MAX, &rl);
	KUNIT_EXPECT_EQ(test, rl.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, rl.sizeimage, U32_MAX);
	apple_jpeg_rgb_layout(640, 480, NULL);

	/* Decoder RGB32 pads coded_width to 16 and coded_height to coded MCU rows. */
	apple_jpeg_dec_rgb_layout(317, 157, AJ_SUBSAMPLING_420, &dl);
	KUNIT_EXPECT_EQ(test, dl.coded_width, 320U);
	KUNIT_EXPECT_EQ(test, dl.coded_height, 160U);
	KUNIT_EXPECT_EQ(test, dl.bytesperline, 1280U);
	KUNIT_EXPECT_EQ(test, dl.chroma_stride, 0U);
	KUNIT_EXPECT_EQ(test, dl.chroma_offset, 0U);
	KUNIT_EXPECT_EQ(test, dl.sizeimage, 1280U * 160U);

	apple_jpeg_dec_rgb_layout(317, 157, AJ_SUBSAMPLING_444, &dl);
	KUNIT_EXPECT_EQ(test, dl.coded_width, 320U);
	KUNIT_EXPECT_EQ(test, dl.coded_height, 160U);
	KUNIT_EXPECT_EQ(test, dl.bytesperline, 1280U);

	apple_jpeg_dec_rgb_layout(317, 150, AJ_SUBSAMPLING_422, &dl);
	KUNIT_EXPECT_EQ(test, dl.coded_height, 152U);
	KUNIT_EXPECT_EQ(test, dl.sizeimage, 1280U * 152U);

	apple_jpeg_dec_rgb_layout(65535, 65535, AJ_SUBSAMPLING_420, &dl);
	KUNIT_EXPECT_EQ(test, dl.coded_width, 65536U);
	KUNIT_EXPECT_EQ(test, dl.sizeimage, U32_MAX);
	apple_jpeg_dec_rgb_layout(640, 480, AJ_SUBSAMPLING_420, NULL);
}

static void apple_jpeg_rgb_encode_job_test(struct kunit *test)
{
	static const struct {
		enum apple_jpeg_pixel_format fmt;
		u8 pos[4];
	} fmts[] = {
		{ AJ_PIXFMT_ABGR32, { 2, 1, 0, 3 } },
		{ AJ_PIXFMT_XBGR32, { 2, 1, 0, 3 } },
		{ AJ_PIXFMT_RGBA32, { 0, 1, 2, 3 } },
		{ AJ_PIXFMT_RGBX32, { 0, 1, 2, 3 } },
		{ AJ_PIXFMT_ARGB32, { 1, 2, 3, 0 } },
		{ AJ_PIXFMT_XRGB32, { 1, 2, 3, 0 } },
		{ AJ_PIXFMT_BGRA32, { 3, 2, 1, 0 } },
		{ AJ_PIXFMT_BGRX32, { 3, 2, 1, 0 } },
	};
	static const struct {
		enum apple_jpeg_subsampling ss;
		u32 codec, io, tile_w, tile_h, halve_h, halve_v, mcu_w;
	} modes[] = {
		{ AJ_SUBSAMPLING_420, AJ_CODEC_420, AJ_IO_FLAGS_420, 8, 16, 1, 1, 16 },
		{ AJ_SUBSAMPLING_422, AJ_CODEC_422, AJ_IO_FLAGS_422, 8, 8, 1, 0, 16 },
		{ AJ_SUBSAMPLING_444, AJ_CODEC_444, AJ_IO_FLAGS_444, 4, 8, 0, 0, 8 },
		{ AJ_SUBSAMPLING_GREY, AJ_CODEC_GREY, AJ_IO_FLAGS_GREY, 4, 8, 0, 0, 8 },
	};
	static const u32 exp_matrix[11] = {
		0x4d, 0x96, 0x1d,
		0xffffffd5, 0xffffffab, 0x80,
		0x80, 0xffffff95, 0xffffffeb,
		0x0, 0x80,
	};
	const struct apple_jpeg_reg_layout *layouts[] = {
		apple_jpeg_t6000.layout, apple_jpeg_t8140.layout,
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_rgb(apple_jpeg_t6000.layout));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_rgb(apple_jpeg_t8140.layout));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_has_rgb(apple_jpeg_t6050.layout));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_has_rgb(NULL));

	for (unsigned int li = 0; li < ARRAY_SIZE(layouts); li++) {
		const struct apple_jpeg_reg_layout *l = layouts[li];

		for (unsigned int fi = 0; fi < ARRAY_SIZE(fmts); fi++) {
			for (unsigned int mi = 0; mi < ARRAY_SIZE(modes); mi++) {
				struct apple_jpeg_layout rl;
				struct apple_jpeg_job job = {
					.width = 318,
					.height = 157,
					.subsampling = modes[mi].ss,
					.pixfmt = fmts[fi].fmt,
					.quality = 85,
				};
				int n, open_idx;

				apple_jpeg_rgb_layout(job.width, job.height, &rl);
				job.luma_stride = rl.bytesperline;
				job.luma = l->dma_addr_bits == 32 ? 0x100000 : 0x10000100000ULL;
				job.input_end = job.luma + rl.sizeimage - 1;
				job.output = l->dma_addr_bits == 32 ? 0x1000000 : 0x10001000000ULL;
				job.output_size = 0x200000;

				n = apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES);
				KUNIT_ASSERT_GT(test, n, 0);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_MODE),
						(u32)(AJ_MODE_ENCODE | AJ_MODE_CSC));
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC),
						modes[mi].codec);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_USE_PLANE1), 0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W),
						DIV_ROUND_UP(job.width, modes[mi].mcu_w));
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H),
						DIV_ROUND_UP(job.height, modes[mi].tile_h));
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_WIDTH_M1),
						4 * job.width - 1);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_HEIGHT_M1),
						job.height - 1);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_H),
						modes[mi].tile_w);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V),
						modes[mi].tile_h);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_H),
						modes[mi].halve_h);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_V),
						modes[mi].halve_v);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->encode_format),
						(u32)AJ_PIXEL_FORMAT_RGB888);
				for (unsigned int c = 0; c < 4; c++)
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n,
									l->component_pos_base +
									4 * c),
							(u32)fmts[fi].pos[c]);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->convert_cs), 1U);
				for (unsigned int m = 0; m < ARRAY_SIZE(exp_matrix); m++)
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n,
									l->matrix_base + 4 * m),
							exp_matrix[m]);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->input_plane1),
						lower_32_bits(job.luma));
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_JPEG_IO_FLAGS),
						(u32)(AJ_IO_FLAGS_ORDER | modes[mi].io));

				/* Plane-1 geometry/stride stay at defaults after MODE_OPEN. */
				open_idx = apple_jpeg_index(w, n, 1, AJ_MODE);
				KUNIT_ASSERT_GT(test, open_idx, 0);
				for (u32 reg = AJ_PX_PLANE1_WIDTH_M1; reg <= AJ_PX_PLANE1_STRIDE;
				     reg += 4)
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_index(w, n, open_idx + 1, reg),
							-1);
			}
		}
	}

	/* Rejection paths: T6050, invalid pixfmt, short stride/input_end, >32-bit DMA. */
	{
		struct apple_jpeg_layout rl;
		struct apple_jpeg_job job = {
			.width = 318,
			.height = 157,
			.subsampling = AJ_SUBSAMPLING_420,
			.pixfmt = AJ_PIXFMT_ABGR32,
			.luma = 0x100000,
			.output = 0x1000000,
			.output_size = 0x200000,
			.quality = 75,
		};

		apple_jpeg_rgb_layout(job.width, job.height, &rl);
		job.luma_stride = rl.bytesperline;
		job.input_end = job.luma + rl.sizeimage - 1;

		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6050.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.pixfmt = AJ_PIXFMT_VYUY + 1;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.pixfmt = AJ_PIXFMT_ABGR32;
		job.luma_stride = 4 * job.width;	/* smaller than ALIGN(width, 16) * 4 */
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.luma_stride = rl.bytesperline;
		job.input_end--;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.input_end = job.luma + rl.sizeimage - 1;
		job.luma |= BIT_ULL(32);
		job.input_end = job.luma + rl.sizeimage - 1;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-ERANGE);
	}
}

static void apple_jpeg_rgb_decode_job_test(struct kunit *test)
{
	static const struct {
		enum apple_jpeg_pixel_format fmt;
		u32 order;
		bool has_alpha;
	} fmts[] = {
		{ AJ_PIXFMT_ABGR32, AJ_DEC_RGBA_ORDER_BGRA, true },
		{ AJ_PIXFMT_XBGR32, AJ_DEC_RGBA_ORDER_BGRA, false },
		{ AJ_PIXFMT_RGBA32, AJ_DEC_RGBA_ORDER_RGBA, true },
		{ AJ_PIXFMT_RGBX32, AJ_DEC_RGBA_ORDER_RGBA, false },
	};
	static const struct {
		enum apple_jpeg_subsampling coded;
		u32 codec, tile_w, tile_h, dbl_h, dbl_v, mcu_w;
	} modes[] = {
		{ AJ_SUBSAMPLING_420, AJ_CODEC_420, 8, 16, 1, 1, 16 },
		{ AJ_SUBSAMPLING_422, AJ_CODEC_422, 8, 8, 1, 0, 16 },
		{ AJ_SUBSAMPLING_444, AJ_CODEC_444, 4, 8, 0, 0, 8 },
		{ AJ_SUBSAMPLING_GREY, AJ_CODEC_GREY, 4, 8, 0, 0, 8 },
	};
	const struct apple_jpeg_variant *variants[] = {
		&apple_jpeg_t6000, &apple_jpeg_t8140,
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);
	for (unsigned int vi = 0; vi < ARRAY_SIZE(variants); vi++) {
		const struct apple_jpeg_variant *v = variants[vi];
		const struct apple_jpeg_reg_layout *l = v->layout;
		u32 base = l->decode_block_base;

		for (unsigned int fi = 0; fi < ARRAY_SIZE(fmts); fi++) {
			for (unsigned int mi = 0; mi < ARRAY_SIZE(modes); mi++) {
				struct apple_jpeg_dec_layout dl;
				struct apple_jpeg_dec_job job = {
					.width = 317,
					.height = 157,
					.coded = modes[mi].coded,
					.pixfmt = fmts[fi].fmt,
					.alpha = 0x5a,
					.input = l->dma_addr_bits == 32 ?
						 0x100000 : 0x10000100000ULL,
					.input_size = 0x80000,
					.luma = l->dma_addr_bits == 32 ?
						0x1000000 : 0x10001000000ULL,
				};
				int n, open_idx;

				KUNIT_EXPECT_TRUE(test,
						  apple_jpeg_can_decode_pixfmt(v, job.coded,
									       job.pixfmt));
				apple_jpeg_dec_rgb_layout(job.width, job.height, job.coded, &dl);
				job.luma_stride = dl.bytesperline;
				job.output_end = job.luma + dl.sizeimage - 1;

				n = apple_jpeg_build_decode(v, &job, w, APPLE_JPEG_MAX_WRITES);
				KUNIT_ASSERT_GT(test, n, 0);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_MODE),
						(u32)(AJ_MODE_DECODE | AJ_MODE_CSC));
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC),
						modes[mi].codec);
				KUNIT_EXPECT_EQ(test,
						apple_jpeg_last(w, n, base + AJ_DEC_PIXEL_FORMAT),
						(u32)AJ_DEC_FMT_RGBA8888);
				KUNIT_EXPECT_EQ(test,
						apple_jpeg_last(w, n, base + AJ_DEC_RGBA_ORDER),
						fmts[fi].order);
				KUNIT_EXPECT_EQ(test,
						apple_jpeg_last(w, n, base + AJ_DEC_RGBA_ALPHA),
						fmts[fi].has_alpha ? 0x5aU : 0xffU);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_USE_PLANE1), 0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W),
						DIV_ROUND_UP(job.width, modes[mi].mcu_w));
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H),
						DIV_ROUND_UP(job.height, modes[mi].tile_h));
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_WIDTH_M1),
						4 * job.width - 1);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_HEIGHT_M1),
						job.height - 1);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_H),
						modes[mi].tile_w);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V),
						modes[mi].tile_h);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_H), 0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_V), 0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_DOUBLE_H),
						modes[mi].dbl_h);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_DOUBLE_V),
						modes[mi].dbl_v);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->output_start1),
						lower_32_bits(job.luma));

				open_idx = apple_jpeg_index(w, n, 1, AJ_MODE);
				KUNIT_ASSERT_GT(test, open_idx, 0);
				for (u32 reg = AJ_PX_PLANE1_WIDTH_M1; reg <= AJ_PX_PLANE1_STRIDE;
				     reg += 4)
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_index(w, n, open_idx + 1, reg),
							-1);
			}
		}
	}

	/* Rejection paths: T6050, encode-only ARGB32/BGRA32, invalid pixfmt, bounds. */
	{
		struct apple_jpeg_dec_layout dl;
		struct apple_jpeg_dec_job job = {
			.width = 317,
			.height = 157,
			.coded = AJ_SUBSAMPLING_420,
			.pixfmt = AJ_PIXFMT_ABGR32,
			.alpha = 0xff,
			.input = 0x100000,
			.input_size = 0x80000,
			.luma = 0x1000000,
		};

		apple_jpeg_dec_rgb_layout(job.width, job.height, job.coded, &dl);
		job.luma_stride = dl.bytesperline;
		job.output_end = job.luma + dl.sizeimage - 1;

		KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode_pixfmt(&apple_jpeg_t6050,
								      AJ_SUBSAMPLING_420,
								      AJ_PIXFMT_ABGR32));
		KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode_pixfmt(&apple_jpeg_t6000,
								      AJ_SUBSAMPLING_420,
								      AJ_PIXFMT_ARGB32));
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6050, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.pixfmt = AJ_PIXFMT_ARGB32;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.pixfmt = AJ_PIXFMT_VYUY + 1;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.pixfmt = AJ_PIXFMT_ABGR32;
		job.luma_stride -= 4;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.luma_stride = dl.bytesperline;
		job.output_end--;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.output_end = job.luma + dl.sizeimage - 1;
		job.luma |= 4;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.luma = BIT_ULL(32) | 0x1000000;
		job.output_end = job.luma + dl.sizeimage - 1;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-ERANGE);
	}
}

static void apple_jpeg_rgb_v4l2_fmt_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "apple-jpeg-rgb-fmt");
	struct apple_jpeg *jpeg;
	struct apple_jpeg_ctx *dec_ctx;
	struct v4l2_pix_format_mplane src, dst, cap;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	jpeg = aj_kunit_alloc_dev(dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg),
			0);

	/* Legacy32 / wide64 accept RGB32 with DEFAULT ycbcr_enc and 4:4:4 coded budget. */
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6000);
	src = (struct v4l2_pix_format_mplane){
		.width = 318,
		.height = 157,
		.pixelformat = V4L2_PIX_FMT_ABGR32,
	};
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.pixelformat, (u32)V4L2_PIX_FMT_ABGR32);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].bytesperline, 1280U);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].sizeimage, 1280U * 160U);
	KUNIT_EXPECT_EQ(test, src.colorspace, (u32)V4L2_COLORSPACE_SRGB);
	KUNIT_EXPECT_EQ(test, src.ycbcr_enc, (u8)V4L2_YCBCR_ENC_DEFAULT);
	KUNIT_EXPECT_EQ(test, src.quantization, (u8)V4L2_QUANTIZATION_FULL_RANGE);

	aj_kunit_fill_coded(jpeg, &dst, &src, 0);
	KUNIT_EXPECT_EQ(test, dst.pixelformat, (u32)V4L2_PIX_FMT_JPEG);
	KUNIT_EXPECT_EQ(test, dst.ycbcr_enc, (u8)V4L2_YCBCR_ENC_601);
	KUNIT_EXPECT_EQ(test, dst.quantization, (u8)V4L2_QUANTIZATION_FULL_RANGE);
	KUNIT_EXPECT_EQ(test, dst.plane_fmt[0].sizeimage,
			apple_jpeg_coded_size(318, 157, AJ_SUBSAMPLING_444, 0));

	/* T6050 falls back from RGB32 to NV12 on encoder OUTPUT. */
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6050);
	src = (struct v4l2_pix_format_mplane){
		.width = 320,
		.height = 240,
		.pixelformat = V4L2_PIX_FMT_ABGR32,
	};
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.pixelformat, (u32)V4L2_PIX_FMT_NV12);
	KUNIT_EXPECT_EQ(test, src.ycbcr_enc, (u8)V4L2_YCBCR_ENC_601);

	/* Decoder CAPTURE negotiates RGBA32 on legacy32, rejects ARGB32 and T6050 RGB32. */
	dec_ctx = aj_kunit_alloc_dec_ctx(jpeg);
	KUNIT_ASSERT_NOT_NULL(test, dec_ctx);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dec_ctx_action, dec_ctx),
			0);
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6000);
	cap = (struct v4l2_pix_format_mplane){ .pixelformat = V4L2_PIX_FMT_RGBA32 };
	/* aj_dec_fill_cap uses ctx->src when cfg_valid is false; seed size via selection helper. */
	{
		struct v4l2_selection s = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.target = V4L2_SEL_TGT_COMPOSE,
		};

		KUNIT_ASSERT_EQ(test, aj_kunit_dec_selection(dec_ctx, 317, 157, &s), 0);
	}
	aj_kunit_dec_fill_cap(dec_ctx, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_RGBA32);
	KUNIT_EXPECT_EQ(test, cap.width, 320U);
	KUNIT_EXPECT_EQ(test, cap.height, 160U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 1280U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].sizeimage, 1280U * 160U);
	KUNIT_EXPECT_EQ(test, cap.ycbcr_enc, (u8)V4L2_YCBCR_ENC_DEFAULT);

	cap = (struct v4l2_pix_format_mplane){ .pixelformat = V4L2_PIX_FMT_ARGB32 };
	aj_kunit_dec_fill_cap(dec_ctx, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_NV12);
	KUNIT_EXPECT_EQ(test, cap.ycbcr_enc, (u8)V4L2_YCBCR_ENC_601);

	aj_kunit_set_variant(jpeg, &apple_jpeg_t6050);
	cap = (struct v4l2_pix_format_mplane){ .pixelformat = V4L2_PIX_FMT_ABGR32 };
	aj_kunit_dec_fill_cap(dec_ctx, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_NV12);
}

static void apple_jpeg_dec_scale_layout_test(struct kunit *test)
{
	static const struct {
		u32 w, h;
		enum apple_jpeg_subsampling coded, out;
		u8 shift;
		u32 cw, ch, cstride, coff, size;
	} cases[] = {
		/* 4K 4:2:0 -> NV12 across 1/1, 1/2, 1/4, 1/8. */
		{ 3840, 2160, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, 0,
		  3840, 2160, 3840, 3840 * 2160, 3840 * 2160 * 3 / 2 },
		{ 3840, 2160, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, 1,
		  1920, 1080, 1920, 1920 * 1080, 1920 * 1080 * 3 / 2 },
		{ 3840, 2160, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, 2,
		  960, 540, 960, 960 * 540, 960 * 540 * 3 / 2 },
		{ 3840, 2160, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, 3,
		  480, 270, 480, 480 * 270, 480 * 270 * 3 / 2 },
		/* Odd 8-row-MCU count at 1/8: keep coded_height even (chroma_offset % 32 == 0). */
		{ 321, 145, AJ_SUBSAMPLING_422, AJ_SUBSAMPLING_420, 3,
		  48, 20, 48, 48 * 20, 48 * 20 * 3 / 2 },
		{ 321, 145, AJ_SUBSAMPLING_422, AJ_SUBSAMPLING_422, 3,
		  48, 20, 48, 48 * 20, 48 * 20 * 2 },
		{ 321, 145, AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_444, 3,
		  48, 20, 96, 48 * 20, 48 * 20 * 3 },
		{ 65, 65, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420, 2,
		  32, 20, 32, 32 * 20, 32 * 20 * 3 / 2 },
		{ 8, 8, AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_420, 3,
		  16, 2, 16, 16 * 2, 16 * 2 * 3 / 2 },
	};
	struct apple_jpeg_dec_layout l;

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		apple_jpeg_dec_layout_scaled(cases[i].w, cases[i].h, cases[i].coded,
					     cases[i].out, cases[i].shift, &l);
		KUNIT_EXPECT_EQ(test, l.coded_width, cases[i].cw);
		KUNIT_EXPECT_EQ(test, l.coded_height, cases[i].ch);
		KUNIT_EXPECT_EQ(test, l.bytesperline, cases[i].cw);
		KUNIT_EXPECT_EQ(test, l.chroma_stride, cases[i].cstride);
		KUNIT_EXPECT_EQ(test, l.chroma_offset, cases[i].coff);
		KUNIT_EXPECT_EQ(test, l.chroma_offset & 31, 0U);
		KUNIT_EXPECT_EQ(test, l.sizeimage, cases[i].size);
	}

	/* RGB32 has no plane 1, so 8-row-MCU 1/8 keeps exact odd coded_height. */
	apple_jpeg_dec_rgb_layout_scaled(321, 145, AJ_SUBSAMPLING_422, 3, &l);
	KUNIT_EXPECT_EQ(test, l.coded_width, 48U);
	KUNIT_EXPECT_EQ(test, l.coded_height, 19U);
	KUNIT_EXPECT_EQ(test, l.bytesperline, 192U);
	KUNIT_EXPECT_EQ(test, l.sizeimage, 192U * 19U);

	/* U32_MAX must not wrap in apple_jpeg_scaled_dim or layout helpers. */
	KUNIT_EXPECT_EQ(test, apple_jpeg_scaled_dim(U32_MAX, 0), U32_MAX);
	KUNIT_EXPECT_EQ(test, apple_jpeg_scaled_dim(U32_MAX, 3), 0x20000000U);
	apple_jpeg_dec_layout_scaled(U32_MAX, U32_MAX, AJ_SUBSAMPLING_420,
				     AJ_SUBSAMPLING_420, 3, &l);
	KUNIT_EXPECT_EQ(test, l.sizeimage, U32_MAX);
	apple_jpeg_dec_rgb_layout_scaled(U32_MAX, U32_MAX, AJ_SUBSAMPLING_420, 3, &l);
	KUNIT_EXPECT_EQ(test, l.sizeimage, U32_MAX);
}

static void apple_jpeg_dec_scale_job_test(struct kunit *test)
{
	static const struct apple_jpeg_variant * const variants[] = {
		&apple_jpeg_t6000,
		&apple_jpeg_t8140,
	};
	static const struct {
		u32 w, h;
		enum apple_jpeg_subsampling coded, out;
		enum apple_jpeg_pixel_format pixfmt;
		u8 shift;
		u32 dec_mcus_w, dec_mcus_h, px_mcus_w, tile0_h, tile1_h;
		u32 halve_v, planar_halve;
	} cases[] = {
		/* 1920x1080 4:2:0 -> NV12 at 1/2, 1/4, 1/8. */
		{ 1920, 1080, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420,
		  AJ_PIXFMT_YUV_PLANAR, 1, 120, 68, 60, 8, 4, 0, 0 },
		{ 1920, 1080, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420,
		  AJ_PIXFMT_YUV_PLANAR, 2, 120, 68, 30, 4, 2, 0, 0 },
		{ 1920, 1080, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_420,
		  AJ_PIXFMT_YUV_PLANAR, 3, 120, 68, 15, 2, 1, 0, 0 },
		/* 8-row-MCU -> NV12 at 1/4 uses per-MCU CHROMA_HALVE_V. */
		{ 321, 145, AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_420,
		  AJ_PIXFMT_YUV_PLANAR, 2, 41, 19, 6, 2, 1, 1, 0 },
		/* 8-row-MCU -> NV12 at 1/8 switches to PLANAR_CHROMA_HALVING. */
		{ 321, 145, AJ_SUBSAMPLING_422, AJ_SUBSAMPLING_420,
		  AJ_PIXFMT_YUV_PLANAR, 3, 21, 19, 3, 1, 1, 0, 1 },
		{ 321, 145, AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_420,
		  AJ_PIXFMT_YUV_PLANAR, 3, 41, 19, 3, 1, 1, 0, 1 },
		{ 321, 145, AJ_SUBSAMPLING_GREY, AJ_SUBSAMPLING_420,
		  AJ_PIXFMT_YUV_PLANAR, 3, 41, 19, 3, 1, 1, 0, 1 },
		/* 8-row-MCU -> NV16/NV24/ABGR32 at 1/8 keep PLANAR_CHROMA_HALVING clear. */
		{ 321, 145, AJ_SUBSAMPLING_422, AJ_SUBSAMPLING_422,
		  AJ_PIXFMT_YUV_PLANAR, 3, 21, 19, 3, 1, 1, 0, 0 },
		{ 321, 145, AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_444,
		  AJ_PIXFMT_YUV_PLANAR, 3, 41, 19, 6, 1, 1, 0, 0 },
		{ 321, 145, AJ_SUBSAMPLING_420, AJ_SUBSAMPLING_444,
		  AJ_PIXFMT_ABGR32, 3, 21, 10, 3, 2, 0, 0, 0 },
		{ 321, 145, AJ_SUBSAMPLING_444, AJ_SUBSAMPLING_444,
		  AJ_PIXFMT_RGBA32, 2, 41, 19, 11, 2, 0, 0, 0 },
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);

	for (unsigned int vi = 0; vi < ARRAY_SIZE(variants); vi++) {
		const struct apple_jpeg_variant *v = variants[vi];
		u32 base = v->layout->decode_block_base;

		for (unsigned int ci = 0; ci < ARRAY_SIZE(cases); ci++) {
			bool rgb = cases[ci].pixfmt != AJ_PIXFMT_YUV_PLANAR;
			u32 out_w = apple_jpeg_scaled_dim(cases[ci].w, cases[ci].shift);
			u32 out_h = apple_jpeg_scaled_dim(cases[ci].h, cases[ci].shift);
			u64 input_base = v->layout->dma_addr_bits == 32 ?
					 0x100000ULL : 0x10000100000ULL;
			u64 luma_base = v->layout->dma_addr_bits == 32 ?
					0x1000000ULL : 0x10001000000ULL;
			struct apple_jpeg_dec_layout dl;
			struct apple_jpeg_dec_job job = {
				.width = cases[ci].w,
				.height = cases[ci].h,
				.coded = cases[ci].coded,
				.out = cases[ci].out,
				.pixfmt = cases[ci].pixfmt,
				.scale_shift = cases[ci].shift,
				.alpha = 0x5a,
				.input = input_base,
				.input_size = 0x80000,
				.luma = luma_base,
			};
			int n;

			if (rgb) {
				apple_jpeg_dec_rgb_layout_scaled(job.width, job.height,
								 job.coded, job.scale_shift, &dl);
				job.luma_stride = dl.bytesperline;
			} else {
				apple_jpeg_dec_layout_scaled(job.width, job.height, job.coded,
							     job.out, job.scale_shift, &dl);
				job.chroma = job.luma + dl.chroma_offset;
				job.luma_stride = dl.bytesperline;
				job.chroma_stride = dl.chroma_stride;
			}
			job.output_end = job.luma + dl.sizeimage - 1;

			n = apple_jpeg_build_decode(v, &job, w, APPLE_JPEG_MAX_WRITES);
			KUNIT_ASSERT_GT(test, n, 0);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_SCALE),
					(u32)cases[ci].shift);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_MCUS_W),
					cases[ci].dec_mcus_w);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, base + AJ_DEC_MCUS_H),
					cases[ci].dec_mcus_h);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_W),
					cases[ci].px_mcus_w);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_MCUS_H),
					cases[ci].dec_mcus_h);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_WIDTH_M1),
					(rgb ? 4 * out_w : out_w) - 1);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_HEIGHT_M1),
					out_h - 1);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V),
					cases[ci].tile0_h);
			if (!rgb)
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_TILE_V),
						cases[ci].tile1_h);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_V),
					cases[ci].halve_v);
			KUNIT_EXPECT_EQ(test,
					apple_jpeg_last(w, n,
							base + AJ_DEC_PLANAR_CHROMA_HALVING),
					cases[ci].planar_halve);
		}
	}

	/* Rejection paths: out-of-range shift, T6050 downscale, undersized buffer. */
	{
		struct apple_jpeg_dec_layout dl;
		struct apple_jpeg_dec_job job = {
			.width = 640, .height = 480,
			.coded = AJ_SUBSAMPLING_420, .out = AJ_SUBSAMPLING_420,
			.scale_shift = 2,
			.input = 0x100000, .input_size = 0x80000,
			.luma = 0x1000000,
		};

		apple_jpeg_dec_layout_scaled(job.width, job.height, job.coded, job.out,
					     job.scale_shift, &dl);
		job.chroma = job.luma + dl.chroma_offset;
		job.luma_stride = dl.bytesperline;
		job.chroma_stride = dl.chroma_stride;
		job.output_end = job.luma + dl.sizeimage - 1;

		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6050, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t8152, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.scale_shift = AJ_DEC_SCALE_MAX_SHIFT + 1;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.scale_shift = 2;
		job.output_end--;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);
	}
}

static void apple_jpeg_dec_scale_v4l2_fmt_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "apple-jpeg-scale-fmt");
	struct apple_jpeg *jpeg;
	struct apple_jpeg_ctx *ctx;
	struct v4l2_pix_format_mplane cap;
	struct v4l2_selection sel;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	jpeg = aj_kunit_alloc_dev(dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg),
			0);
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6000);

	ctx = aj_kunit_alloc_dec_ctx(jpeg);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dec_ctx_action, ctx),
			0);

	/* Seed 1918x1078 4:2:0 stream via selection helper. */
	sel = (struct v4l2_selection){
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.target = V4L2_SEL_TGT_COMPOSE,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_selection(ctx, 1918, 1078, &sel), 0);
	KUNIT_EXPECT_EQ(test, sel.r.width, 1918U);
	KUNIT_EXPECT_EQ(test, sel.r.height, 1078U);

	/* TRY_FMT for 1/4 previews 480x272 without changing active COMPOSE. */
	cap = (struct v4l2_pix_format_mplane){
		.pixelformat = V4L2_PIX_FMT_ABGR32,
		.width = 480,
		.height = 270,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_try_fmt_cap(ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.width, 480U);
	KUNIT_EXPECT_EQ(test, cap.height, 272U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 1920U);
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_selection(ctx, 1918, 1078, &sel), 0);
	KUNIT_EXPECT_EQ(test, sel.r.width, 1918U);
	KUNIT_EXPECT_EQ(test, sel.r.height, 1078U);

	/* S_FMT for 1/2 updates CAPTURE format and COMPOSE rectangles. */
	cap = (struct v4l2_pix_format_mplane){
		.pixelformat = V4L2_PIX_FMT_NV12,
		.width = 959,
		.height = 539,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.width, 960U);
	KUNIT_EXPECT_EQ(test, cap.height, 544U);
	sel.target = V4L2_SEL_TGT_COMPOSE;
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_selection(ctx, 1918, 1078, &sel), 0);
	KUNIT_EXPECT_EQ(test, sel.r.width, 959U);
	KUNIT_EXPECT_EQ(test, sel.r.height, 539U);
	sel.target = V4L2_SEL_TGT_COMPOSE_PADDED;
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_selection(ctx, 1918, 1078, &sel), 0);
	KUNIT_EXPECT_EQ(test, sel.r.width, 960U);
	KUNIT_EXPECT_EQ(test, sel.r.height, 544U);

	/* Changing pixelformat with zero dimensions keeps active scale. */
	cap = (struct v4l2_pix_format_mplane){ .pixelformat = V4L2_PIX_FMT_RGBA32 };
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.width, 960U);
	KUNIT_EXPECT_EQ(test, cap.height, 544U);

	/* S_FMT(G_FMT()) is idempotent even on small images (100x100 at 1/2 -> 64x56). */
	sel.target = V4L2_SEL_TGT_COMPOSE;
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_selection(ctx, 100, 100, &sel), 0);
	cap = (struct v4l2_pix_format_mplane){
		.pixelformat = V4L2_PIX_FMT_NV12,
		.width = 50,
		.height = 50,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.width, 64U);
	KUNIT_EXPECT_EQ(test, cap.height, 56U);
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.width, 64U);
	KUNIT_EXPECT_EQ(test, cap.height, 56U);

	/* Requesting full resolution resets back to 1/1. */
	cap = (struct v4l2_pix_format_mplane){
		.pixelformat = V4L2_PIX_FMT_NV12,
		.width = 100,
		.height = 100,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.width, 112U);
	KUNIT_EXPECT_EQ(test, cap.height, 112U);

	/* T6050 ignores downscale requests and keeps full 1/1 geometry. */
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6050);
	cap = (struct v4l2_pix_format_mplane){
		.pixelformat = V4L2_PIX_FMT_NV12,
		.width = 25,
		.height = 25,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.width, 112U);
	KUNIT_EXPECT_EQ(test, cap.height, 112U);
}

static void apple_jpeg_packed_yuv_grey_layout_test(struct kunit *test)
{
	struct apple_jpeg_layout enc;
	struct apple_jpeg_dec_layout dec;

	/* Packed 4:2:2 encoder layout: 16-pixel stride (32-byte aligned), 8-row MCU. */
	apple_jpeg_yuv422_layout(318, 157, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 640U);
	KUNIT_EXPECT_EQ(test, enc.chroma_stride, 0U);
	KUNIT_EXPECT_EQ(test, enc.chroma_offset, 0U);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, 640U * 160U);

	apple_jpeg_yuv422_layout(1920, 1080, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 3840U);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, 3840U * 1080U);

	apple_jpeg_yuv422_layout(U32_MAX, U32_MAX, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, U32_MAX);
	apple_jpeg_yuv422_layout(320, 240, NULL);

	/* Packed 4:2:2 decoder layout across 1/1..1/8 and non-MCU / odd dimensions. */
	apple_jpeg_dec_yuv422_layout(317, 157, AJ_SUBSAMPLING_420, &dec);
	KUNIT_EXPECT_EQ(test, dec.coded_width, 320U);
	KUNIT_EXPECT_EQ(test, dec.coded_height, 160U);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 640U);
	KUNIT_EXPECT_EQ(test, dec.chroma_stride, 0U);
	KUNIT_EXPECT_EQ(test, dec.chroma_offset, 0U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 640U * 160U);

	apple_jpeg_dec_yuv422_layout_scaled(317, 157, AJ_SUBSAMPLING_422, 3, &dec);
	KUNIT_EXPECT_EQ(test, dec.coded_width, 48U);
	KUNIT_EXPECT_EQ(test, dec.coded_height, 20U);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 96U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 96U * 20U);

	apple_jpeg_dec_yuv422_layout_scaled(17, 13, AJ_SUBSAMPLING_444, 3, &dec);
	KUNIT_EXPECT_EQ(test, dec.coded_width, 16U);
	KUNIT_EXPECT_EQ(test, dec.coded_height, 2U);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 32U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 64U);

	apple_jpeg_dec_yuv422_layout_scaled(U32_MAX, U32_MAX, AJ_SUBSAMPLING_420, 0, &dec);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, U32_MAX);

	/* Single-plane GREY decoder layout: no chroma plane, odd coded_height allowed at 1/8. */
	apple_jpeg_dec_layout(317, 157, AJ_SUBSAMPLING_GREY, AJ_SUBSAMPLING_GREY, &dec);
	KUNIT_EXPECT_EQ(test, dec.coded_width, 320U);
	KUNIT_EXPECT_EQ(test, dec.coded_height, 160U);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 320U);
	KUNIT_EXPECT_EQ(test, dec.chroma_stride, 0U);
	KUNIT_EXPECT_EQ(test, dec.chroma_offset, 0U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 320U * 160U);

	apple_jpeg_dec_layout_scaled(1920, 1080, AJ_SUBSAMPLING_GREY, AJ_SUBSAMPLING_GREY,
				     3, &dec);
	KUNIT_EXPECT_EQ(test, dec.coded_width, 240U);
	KUNIT_EXPECT_EQ(test, dec.coded_height, 135U);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 240U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 240U * 135U);

	apple_jpeg_dec_layout_scaled(U32_MAX, U32_MAX, AJ_SUBSAMPLING_GREY,
				     AJ_SUBSAMPLING_GREY, 0, &dec);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, U32_MAX);
}

static void apple_jpeg_packed_yuv_encode_job_test(struct kunit *test)
{
	static const struct {
		enum apple_jpeg_pixel_format fmt;
		u8 pos[4];
	} fmts[] = {
		{ AJ_PIXFMT_UYVY, { 1, 0, 2, 3 } },
		{ AJ_PIXFMT_YUYV, { 0, 1, 3, 2 } },
		{ AJ_PIXFMT_YVYU, { 0, 3, 1, 2 } },
		{ AJ_PIXFMT_VYUY, { 1, 2, 0, 3 } },
	};
	static const struct apple_jpeg_variant * const variants[] = {
		&apple_jpeg_t6000,
		&apple_jpeg_t8112,
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_yuv422_packed(apple_jpeg_t6000.layout));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_yuv422_packed(apple_jpeg_t8112.layout));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_has_yuv422_packed(apple_jpeg_t6050.layout));

	for (unsigned int vi = 0; vi < ARRAY_SIZE(variants); vi++) {
		const struct apple_jpeg_reg_layout *l = variants[vi]->layout;

		for (unsigned int fi = 0; fi < ARRAY_SIZE(fmts); fi++) {
			struct apple_jpeg_layout rl;
			struct apple_jpeg_job job = {
				.width = 318,
				.height = 157,
				.subsampling = AJ_SUBSAMPLING_422,
				.pixfmt = fmts[fi].fmt,
				.luma = 0x1000000,
				.chroma = 0x1000000,
				.output = 0x2000000,
				.output_size = 0x200000,
				.quality = 90,
				.restart_interval = 16,
			};
			int n;

			apple_jpeg_yuv422_layout(job.width, job.height, &rl);
			job.luma_stride = rl.bytesperline;
			job.input_end = job.luma + rl.sizeimage - 1;

			n = apple_jpeg_build_job(l, &job, w, APPLE_JPEG_MAX_WRITES);
			KUNIT_ASSERT_GT(test, n, 0);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_MODE),
					(u32)AJ_MODE_ENCODE);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC),
					(u32)AJ_CODEC_422);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_USE_PLANE1), 0U);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_WIDTH_M1),
					2U * job.width - 1);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_HEIGHT_M1),
					job.height - 1);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_H), 4U);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V), 8U);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_STRIDE), 640U);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->encode_format),
					(u32)AJ_PIXEL_FORMAT_YUV_LINEAR);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->convert_cs), 0U);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->component_pos_base),
					(u32)fmts[fi].pos[0]);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->component_pos_base + 4),
					(u32)fmts[fi].pos[1]);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->component_pos_base + 8),
					(u32)fmts[fi].pos[2]);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->component_pos_base + 12),
					(u32)fmts[fi].pos[3]);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_H), 0U);
			KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_V), 0U);
		}
	}

	/* Rejection paths: T6050, non-4:2:2 subsampling, odd width, bounds, 32-bit range. */
	{
		struct apple_jpeg_layout rl;
		struct apple_jpeg_job job = {
			.width = 320,
			.height = 240,
			.subsampling = AJ_SUBSAMPLING_422,
			.pixfmt = AJ_PIXFMT_UYVY,
			.luma = 0x1000000,
			.chroma = 0x1000000,
			.output = 0x2000000,
			.output_size = 0x200000,
			.quality = 80,
		};

		apple_jpeg_yuv422_layout(job.width, job.height, &rl);
		job.luma_stride = rl.bytesperline;
		job.input_end = job.luma + rl.sizeimage - 1;

		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6050.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.subsampling = AJ_SUBSAMPLING_420;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.subsampling = AJ_SUBSAMPLING_444;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.subsampling = AJ_SUBSAMPLING_422;
		job.width = 319;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.width = 320;
		job.luma_stride -= 2;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.luma_stride = rl.bytesperline;
		job.input_end--;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.input_end = job.luma + rl.sizeimage - 1;
		job.luma |= BIT_ULL(32);
		job.chroma = job.luma;
		job.input_end = job.luma + rl.sizeimage - 1;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_job(apple_jpeg_t6000.layout, &job, w,
						     APPLE_JPEG_MAX_WRITES),
				-ERANGE);
	}
}

static void apple_jpeg_packed_yuv_grey_decode_job_test(struct kunit *test)
{
	static const struct {
		enum apple_jpeg_subsampling coded;
		u8 codec;
		u8 dec_fmt_grey;
		u8 tile0_w_grey;
		u8 mcu_h;
		u8 halve_h_422;
		u8 double_v_422;
	} modes[] = {
		{ AJ_SUBSAMPLING_420,  AJ_CODEC_420,  AJ_DEC_FMT_420, 2, 16, 0, 1 },
		{ AJ_SUBSAMPLING_422,  AJ_CODEC_422,  AJ_DEC_FMT_422, 2,  8, 0, 0 },
		{ AJ_SUBSAMPLING_444,  AJ_CODEC_444,  AJ_DEC_FMT_444, 1,  8, 1, 0 },
		{ AJ_SUBSAMPLING_GREY, AJ_CODEC_GREY, AJ_DEC_FMT_444, 1,  8, 0, 0 },
	};
	static const struct apple_jpeg_variant * const variants[] = {
		&apple_jpeg_t6000,
		&apple_jpeg_t8112,
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES, sizeof(*w),
						   GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_dec_grey(apple_jpeg_t6000.layout));
	KUNIT_EXPECT_TRUE(test, apple_jpeg_has_dec_grey(apple_jpeg_t8112.layout));
	KUNIT_EXPECT_FALSE(test, apple_jpeg_has_dec_grey(apple_jpeg_t6050.layout));

	for (unsigned int vi = 0; vi < ARRAY_SIZE(variants); vi++) {
		const struct apple_jpeg_variant *v = variants[vi];
		const struct apple_jpeg_reg_layout *l = v->layout;
		u32 base = l->decode_block_base;

		for (unsigned int mi = 0; mi < ARRAY_SIZE(modes); mi++) {
			for (u8 shift = 0; shift <= AJ_DEC_SCALE_MAX_SHIFT; shift++) {
				u32 width = 317, height = 157;
				u32 out_w = apple_jpeg_scaled_dim(width, shift);
				u32 out_h = apple_jpeg_scaled_dim(height, shift);
				struct apple_jpeg_dec_layout dl;
				struct apple_jpeg_dec_job job;
				int n;

				/* Packed 4:2:2 UYVY and YUYV decode. */
				for (int ord = 0; ord < 2; ord++) {
					enum apple_jpeg_pixel_format pf = ord ? AJ_PIXFMT_YUYV :
										AJ_PIXFMT_UYVY;

					apple_jpeg_dec_yuv422_layout_scaled(width, height,
									    modes[mi].coded,
									    shift, &dl);
					job = (struct apple_jpeg_dec_job){
						.width = width, .height = height,
						.coded = modes[mi].coded,
						.out = AJ_SUBSAMPLING_422,
						.pixfmt = pf,
						.scale_shift = shift,
						.input = 0x100000, .input_size = 0x40000,
						.luma = 0x1000000, .chroma = 0x1000000,
						.luma_stride = dl.bytesperline,
						.output_end = 0x1000000 + dl.sizeimage - 1,
					};
					KUNIT_EXPECT_TRUE(test,
							  apple_jpeg_can_decode_pixfmt(v,
										       job.coded,
										       pf));
					n = apple_jpeg_build_decode(v, &job, w,
								    APPLE_JPEG_MAX_WRITES);
					KUNIT_ASSERT_GT(test, n, 0);
					KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_MODE),
							(u32)AJ_MODE_DECODE);
					KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC),
							(u32)modes[mi].codec);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n,
									base + AJ_DEC_PIXEL_FORMAT),
							(u32)AJ_DEC_FMT_YUV422_LINEAR);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n,
									base + AJ_DEC_YUV422_ORDER),
							(u32)(ord ? AJ_DEC_YUV422_ORDER_YUYV :
								    AJ_DEC_YUV422_ORDER_UYVY));
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n, AJ_PX_USE_PLANE1),
							0U);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n,
									AJ_PX_PLANE0_WIDTH_M1),
							ALIGN(out_w, 2) * 2 - 1);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n,
									AJ_PX_PLANE0_HEIGHT_M1),
							out_h - 1);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_H),
							4U);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V),
							(u32)(modes[mi].mcu_h >> shift));
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n, AJ_CHROMA_HALVE_H),
							(u32)modes[mi].halve_h_422);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n, AJ_CHROMA_HALVE_V),
							0U);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n, AJ_CHROMA_DOUBLE_H),
							0U);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n, AJ_CHROMA_DOUBLE_V),
							(u32)modes[mi].double_v_422);
					KUNIT_EXPECT_EQ(test,
							apple_jpeg_last(w, n, l->output_start1),
							lower_32_bits(job.luma));
				}

				/* Single-plane GREY decode. */
				apple_jpeg_dec_layout_scaled(width, height, modes[mi].coded,
							     AJ_SUBSAMPLING_GREY, shift, &dl);
				job = (struct apple_jpeg_dec_job){
					.width = width, .height = height,
					.coded = modes[mi].coded,
					.out = AJ_SUBSAMPLING_GREY,
					.pixfmt = AJ_PIXFMT_YUV_PLANAR,
					.scale_shift = shift,
					.input = 0x100000, .input_size = 0x40000,
					.luma = 0x1000000, .chroma = 0x1000000,
					.luma_stride = dl.bytesperline,
					.output_end = 0x1000000 + dl.sizeimage - 1,
				};
				n = apple_jpeg_build_decode(v, &job, w, APPLE_JPEG_MAX_WRITES);
				KUNIT_ASSERT_GT(test, n, 0);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_MODE),
						(u32)AJ_MODE_DECODE);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CODEC),
						(u32)modes[mi].codec);
				KUNIT_EXPECT_EQ(test,
						apple_jpeg_last(w, n, base + AJ_DEC_PIXEL_FORMAT),
						(u32)modes[mi].dec_fmt_grey);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_USE_PLANE1), 0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_WIDTH_M1),
						out_w - 1);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_HEIGHT_M1),
						out_h - 1);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_H),
						(u32)modes[mi].tile0_w_grey);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_TILE_V),
						(u32)(modes[mi].mcu_h >> shift));
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_H), 0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_HALVE_V), 0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_DOUBLE_H),
						0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_CHROMA_DOUBLE_V),
						0U);
				KUNIT_EXPECT_EQ(test,
						apple_jpeg_last(w, n, base +
								AJ_DEC_PLANAR_CHROMA_HALVING),
						0U);
				KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, l->output_start1),
						lower_32_bits(job.luma));
			}
		}
	}

	/* Rejection paths: T6050/T8152, encode-only YVYU/VYUY, undersized stride/end. */
	{
		struct apple_jpeg_dec_layout dl;
		struct apple_jpeg_dec_job job = {
			.width = 320, .height = 240,
			.coded = AJ_SUBSAMPLING_420,
			.out = AJ_SUBSAMPLING_422,
			.pixfmt = AJ_PIXFMT_UYVY,
			.input = 0x100000, .input_size = 0x40000,
			.luma = 0x1000000,
		};

		apple_jpeg_dec_yuv422_layout(job.width, job.height, job.coded, &dl);
		job.luma_stride = dl.bytesperline;
		job.output_end = job.luma + dl.sizeimage - 1;

		KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode_pixfmt(&apple_jpeg_t6050,
								      AJ_SUBSAMPLING_420,
								      AJ_PIXFMT_UYVY));
		KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode_pixfmt(&apple_jpeg_t6000,
								      AJ_SUBSAMPLING_420,
								      AJ_PIXFMT_YVYU));
		KUNIT_EXPECT_FALSE(test, apple_jpeg_can_decode_pixfmt(&apple_jpeg_t6000,
								      AJ_SUBSAMPLING_420,
								      AJ_PIXFMT_VYUY));
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6050, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.pixfmt = AJ_PIXFMT_YVYU;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.pixfmt = AJ_PIXFMT_UYVY;
		job.luma_stride -= 2;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);
		job.luma_stride = dl.bytesperline;
		job.output_end--;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);

		/* T6050 rejects GREY decode. */
		apple_jpeg_dec_layout(320, 240, AJ_SUBSAMPLING_GREY, AJ_SUBSAMPLING_GREY, &dl);
		job.coded = AJ_SUBSAMPLING_GREY;
		job.out = AJ_SUBSAMPLING_GREY;
		job.pixfmt = AJ_PIXFMT_YUV_PLANAR;
		job.luma_stride = dl.bytesperline;
		job.output_end = job.luma + dl.sizeimage - 1;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6050, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EOPNOTSUPP);
		job.output_end--;
		KUNIT_EXPECT_EQ(test,
				apple_jpeg_build_decode(&apple_jpeg_t6000, &job, w,
							APPLE_JPEG_MAX_WRITES),
				-EINVAL);
	}
}

static void apple_jpeg_packed_yuv_grey_v4l2_fmt_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "apple-jpeg-packed-yuv-fmt");
	struct apple_jpeg *jpeg;
	struct apple_jpeg_ctx *dec_ctx;
	struct v4l2_pix_format_mplane src, dst, cap;
	struct apple_jpeg_dec_header grey_hdr = {
		.width = 317,
		.height = 157,
		.coded = AJ_SUBSAMPLING_GREY,
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	jpeg = aj_kunit_alloc_dev(dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg),
			0);

	/* Encoder accepts UYVY/YUYV/YVYU/VYUY with 4:2:2 coded budget on legacy32. */
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6000);
	src = (struct v4l2_pix_format_mplane){
		.width = 318,
		.height = 157,
		.pixelformat = V4L2_PIX_FMT_UYVY,
	};
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.pixelformat, (u32)V4L2_PIX_FMT_UYVY);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].bytesperline, 640U);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].sizeimage, 640U * 160U);
	KUNIT_EXPECT_EQ(test, src.ycbcr_enc, (u8)V4L2_YCBCR_ENC_601);
	KUNIT_EXPECT_EQ(test, src.quantization, (u8)V4L2_QUANTIZATION_FULL_RANGE);

	aj_kunit_fill_coded(jpeg, &dst, &src, 0);
	KUNIT_EXPECT_EQ(test, dst.plane_fmt[0].sizeimage,
			apple_jpeg_coded_size(318, 157, AJ_SUBSAMPLING_422, 0));

	/* T6050 falls back from packed 4:2:2 to NV12 on encoder OUTPUT. */
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6050);
	src = (struct v4l2_pix_format_mplane){
		.width = 320,
		.height = 240,
		.pixelformat = V4L2_PIX_FMT_YUYV,
	};
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.pixelformat, (u32)V4L2_PIX_FMT_NV12);

	/* Decoder: 4:0:0 stream picks GREY natively on legacy32, NV12 on T6050. */
	dec_ctx = aj_kunit_alloc_dec_ctx(jpeg);
	KUNIT_ASSERT_NOT_NULL(test, dec_ctx);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dec_ctx_action, dec_ctx),
			0);
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6000);
	aj_kunit_dec_take(dec_ctx, &grey_hdr, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_GREY);
	KUNIT_EXPECT_EQ(test, cap.width, 320U);
	KUNIT_EXPECT_EQ(test, cap.height, 160U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 320U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].sizeimage, 320U * 160U);

	/* Decoder negotiates UYVY/YUYV with 1/2 scaling and rejects YVYU on legacy32. */
	cap = (struct v4l2_pix_format_mplane){
		.pixelformat = V4L2_PIX_FMT_YUYV,
		.width = 159,
		.height = 79,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(dec_ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_YUYV);
	KUNIT_EXPECT_EQ(test, cap.width, 160U);
	KUNIT_EXPECT_EQ(test, cap.height, 80U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 320U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].sizeimage, 320U * 80U);

	cap = (struct v4l2_pix_format_mplane){ .pixelformat = V4L2_PIX_FMT_YVYU };
	aj_kunit_dec_fill_cap(dec_ctx, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_GREY);

	/* T6050 keeps NV12 for 4:0:0 streams and rejects GREY/UYVY/YUYV. */
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6050);
	aj_kunit_dec_take(dec_ctx, &grey_hdr, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_NV12);

	cap = (struct v4l2_pix_format_mplane){ .pixelformat = V4L2_PIX_FMT_UYVY };
	aj_kunit_dec_fill_cap(dec_ctx, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_NV12);

	cap = (struct v4l2_pix_format_mplane){ .pixelformat = V4L2_PIX_FMT_GREY };
	aj_kunit_dec_fill_cap(dec_ctx, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_NV12);
}

static void apple_jpeg_custom_stride_layout_test(struct kunit *test)
{
	struct apple_jpeg_layout enc;
	struct apple_jpeg_dec_layout dec;

	/* Encoder planar YUV: align custom stride to 16 B, scale NV24 chroma x2. */
	apple_jpeg_raw_layout_stride(642, 481, AJ_SUBSAMPLING_420, 769, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 784U);
	KUNIT_EXPECT_EQ(test, enc.chroma_stride, 784U);
	KUNIT_EXPECT_EQ(test, enc.chroma_offset, 784U * 481U);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, 784U * (481U + 248U));

	apple_jpeg_raw_layout_stride(640, 481, AJ_SUBSAMPLING_422, 1024, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 1024U);
	KUNIT_EXPECT_EQ(test, enc.chroma_stride, 1024U);
	KUNIT_EXPECT_EQ(test, enc.chroma_offset, 1024U * 481U);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, 1024U * (481U + 488U));

	apple_jpeg_raw_layout_stride(640, 480, AJ_SUBSAMPLING_444, 768, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 768U);
	KUNIT_EXPECT_EQ(test, enc.chroma_stride, 1536U);
	KUNIT_EXPECT_EQ(test, enc.chroma_offset, 768U * 480U);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, 768U * 480U + 1536U * 480U);

	apple_jpeg_raw_layout_stride(640, 481, AJ_SUBSAMPLING_GREY, 700, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 704U);
	KUNIT_EXPECT_EQ(test, enc.chroma_stride, 0U);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, 704U * 488U);

	/* Encoder packed 4:2:2 (32 B align) and RGB32 (64 B align). */
	apple_jpeg_yuv422_layout_stride(320, 241, 641, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 672U);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, 672U * 248U);

	apple_jpeg_rgb_layout_stride(320, 241, 1281, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 1344U);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, 1344U * 256U);

	/* Stride below minimum clamps up to minimum; U32_MAX saturates cleanly. */
	apple_jpeg_raw_layout_stride(640, 480, AJ_SUBSAMPLING_420, 128, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, 640U);
	apple_jpeg_raw_layout_stride(640, 480, AJ_SUBSAMPLING_420, U32_MAX, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, U32_MAX);
	apple_jpeg_rgb_layout_stride(640, 480, U32_MAX, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, U32_MAX);
	apple_jpeg_yuv422_layout_stride(640, 480, U32_MAX, &enc);
	KUNIT_EXPECT_EQ(test, enc.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, enc.sizeimage, U32_MAX);

	/* Decoder planar YUV with custom stride and 1/2, 1/8 downscaling. */
	apple_jpeg_dec_layout_scaled_stride(1920, 1080, AJ_SUBSAMPLING_420,
					    AJ_SUBSAMPLING_420, 1, 1024, &dec);
	KUNIT_EXPECT_EQ(test, dec.coded_width, 960U);
	KUNIT_EXPECT_EQ(test, dec.coded_height, 544U);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 1024U);
	KUNIT_EXPECT_EQ(test, dec.chroma_stride, 1024U);
	KUNIT_EXPECT_EQ(test, dec.chroma_offset, 1024U * 544U);
	KUNIT_EXPECT_EQ(test, dec.chroma_offset & 31U, 0U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 1024U * (544U + 272U));

	/* 1/8 scale of odd-MCU 4:2:2 keeps even coded_height and 32 B chroma alignment. */
	apple_jpeg_dec_layout_scaled_stride(640, 24, AJ_SUBSAMPLING_422,
					    AJ_SUBSAMPLING_420, 3, 97, &dec);
	KUNIT_EXPECT_EQ(test, dec.coded_width, 80U);
	KUNIT_EXPECT_EQ(test, dec.coded_height, 4U);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 112U);
	KUNIT_EXPECT_EQ(test, dec.chroma_offset, 112U * 4U);
	KUNIT_EXPECT_EQ(test, dec.chroma_offset & 31U, 0U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 112U * 6U);

	apple_jpeg_dec_layout_scaled_stride(640, 480, AJ_SUBSAMPLING_444,
					    AJ_SUBSAMPLING_444, 0, 768, &dec);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 768U);
	KUNIT_EXPECT_EQ(test, dec.chroma_stride, 1536U);
	KUNIT_EXPECT_EQ(test, dec.chroma_offset, 768U * 480U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 768U * 480U + 1536U * 480U);

	apple_jpeg_dec_layout_scaled_stride(320, 160, AJ_SUBSAMPLING_GREY,
					    AJ_SUBSAMPLING_GREY, 0, 384, &dec);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 384U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 384U * 160U);

	apple_jpeg_dec_yuv422_layout_scaled_stride(320, 160, AJ_SUBSAMPLING_420,
						   1, 353, &dec);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 384U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 384U * 80U);

	apple_jpeg_dec_rgb_layout_scaled_stride(320, 160, AJ_SUBSAMPLING_420,
						1, 705, &dec);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, 768U);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, 768U * 80U);

	apple_jpeg_dec_layout_scaled_stride(640, 480, AJ_SUBSAMPLING_420,
					    AJ_SUBSAMPLING_420, 0, U32_MAX, &dec);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, U32_MAX);
	apple_jpeg_dec_rgb_layout_scaled_stride(640, 480, AJ_SUBSAMPLING_420,
						0, U32_MAX, &dec);
	KUNIT_EXPECT_EQ(test, dec.bytesperline, U32_MAX);
	KUNIT_EXPECT_EQ(test, dec.sizeimage, U32_MAX);
}

static void apple_jpeg_custom_stride_job_test(struct kunit *test)
{
	const struct apple_jpeg_variant *variants[] = {
		&apple_jpeg_t6000, &apple_jpeg_t8140, &apple_jpeg_t6050,
	};
	struct apple_jpeg_write *w = kunit_kcalloc(test, APPLE_JPEG_MAX_WRITES,
						   sizeof(*w), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, w);
	for (unsigned int v = 0; v < ARRAY_SIZE(variants); v++) {
		const struct apple_jpeg_variant *var = variants[v];
		const struct apple_jpeg_reg_layout *l = var->layout;
		u64 base = l->dma_addr_bits == 32 ? 0x100000 : 0x10000100000ULL;
		u64 out = l->dma_addr_bits == 32 ? 0x1000000 : 0x10001000000ULL;
		struct apple_jpeg_layout enc_l;
		struct apple_jpeg_dec_layout dec_l;
		struct apple_jpeg_job enc;
		struct apple_jpeg_dec_job dec;
		int n;

		/* Strided NV24 encode: chroma_stride = 2 * luma_stride. */
		apple_jpeg_raw_layout_stride(640, 480, AJ_SUBSAMPLING_444, 768, &enc_l);
		enc = (struct apple_jpeg_job){
			.width = 640,
			.height = 480,
			.subsampling = AJ_SUBSAMPLING_444,
			.luma_stride = enc_l.bytesperline,
			.chroma_stride = enc_l.chroma_stride,
			.luma = base,
			.chroma = base + enc_l.chroma_offset,
			.input_end = base + enc_l.sizeimage - 1,
			.output = out,
			.output_size = 0x400000,
			.quality = 80,
		};
		n = apple_jpeg_build_job(l, &enc, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_STRIDE), 768U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_STRIDE), 1536U);

		/* Strided NV12 decode across legacy32, wide64, and T6050. */
		apple_jpeg_dec_layout_scaled_stride(640, 480, AJ_SUBSAMPLING_420,
						    AJ_SUBSAMPLING_420, 0, 1024, &dec_l);
		dec = (struct apple_jpeg_dec_job){
			.width = 640,
			.height = 480,
			.coded = AJ_SUBSAMPLING_420,
			.out = AJ_SUBSAMPLING_420,
			.input = base,
			.input_size = 0x10000,
			.luma = out,
			.chroma = out + dec_l.chroma_offset,
			.luma_stride = dec_l.bytesperline,
			.chroma_stride = dec_l.chroma_stride,
			.output_end = out + dec_l.sizeimage - 1,
		};
		n = apple_jpeg_build_decode(var, &dec, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_STRIDE), 1024U);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE1_STRIDE), 1024U);

		if (!apple_jpeg_has_rgb(l))
			continue;

		/* Strided RGB32 encode and 1/2-scale decode on legacy32/wide64. */
		apple_jpeg_rgb_layout_stride(640, 480, 3072, &enc_l);
		enc = (struct apple_jpeg_job){
			.width = 640,
			.height = 480,
			.subsampling = AJ_SUBSAMPLING_420,
			.pixfmt = AJ_PIXFMT_ABGR32,
			.luma_stride = enc_l.bytesperline,
			.luma = base,
			.chroma = base,
			.input_end = base + enc_l.sizeimage - 1,
			.output = out,
			.output_size = 0x400000,
			.quality = 80,
		};
		n = apple_jpeg_build_job(l, &enc, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_STRIDE), 3072U);

		apple_jpeg_dec_rgb_layout_scaled_stride(640, 480, AJ_SUBSAMPLING_420,
							1, 1536, &dec_l);
		dec = (struct apple_jpeg_dec_job){
			.width = 640,
			.height = 480,
			.coded = AJ_SUBSAMPLING_420,
			.out = AJ_SUBSAMPLING_444,
			.pixfmt = AJ_PIXFMT_RGBA32,
			.scale_shift = 1,
			.alpha = 0xff,
			.input = base,
			.input_size = 0x10000,
			.luma = out,
			.luma_stride = dec_l.bytesperline,
			.output_end = out + dec_l.sizeimage - 1,
		};
		n = apple_jpeg_build_decode(var, &dec, w, APPLE_JPEG_MAX_WRITES);
		KUNIT_ASSERT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, apple_jpeg_last(w, n, AJ_PX_PLANE0_STRIDE), 1536U);
	}
}

static void apple_jpeg_custom_stride_v4l2_fmt_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "apple-jpeg-stride-fmt");
	struct apple_jpeg *jpeg;
	struct apple_jpeg_ctx *dec_ctx;
	struct v4l2_pix_format_mplane src, dst, cap, again;
	struct apple_jpeg_dec_header hdr = {
		.width = 1920,
		.height = 1080,
		.coded = AJ_SUBSAMPLING_420,
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	jpeg = aj_kunit_alloc_dev(dev, NULL);
	KUNIT_ASSERT_NOT_NULL(test, jpeg);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, aj_test_free_dev_action, jpeg), 0);
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6000);

	/* Encoder OUTPUT: honour custom 128 B / 256 B strides and stay idempotent. */
	src = (struct v4l2_pix_format_mplane){
		.width = 1280,
		.height = 720,
		.pixelformat = V4L2_PIX_FMT_NV12,
		.plane_fmt[0].bytesperline = 1408,
	};
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].bytesperline, 1408U);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].sizeimage, 1408U * (720U + 360U));
	again = src;
	aj_fill_raw(jpeg, &again);
	KUNIT_EXPECT_EQ(test, again.plane_fmt[0].bytesperline, 1408U);
	KUNIT_EXPECT_EQ(test, again.plane_fmt[0].sizeimage, src.plane_fmt[0].sizeimage);

	/* Coded JPEG CAPTURE keeps bytesperline == 0 regardless of raw stride. */
	aj_kunit_fill_coded(jpeg, &dst, &src, 0);
	KUNIT_EXPECT_EQ(test, dst.plane_fmt[0].bytesperline, 0U);

	/* Encoder NV24 caps luma stride at 32768 so chroma_stride stays <= 65536. */
	src = (struct v4l2_pix_format_mplane){
		.width = 640,
		.height = 480,
		.pixelformat = V4L2_PIX_FMT_NV24,
		.plane_fmt[0].bytesperline = U32_MAX,
	};
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].bytesperline, 32768U);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].sizeimage,
			32768U * 480U + 65536U * 480U);

	/* Encoder RGB32 rounds up to 64 B and clamps U32_MAX to 65536 without wrap. */
	src = (struct v4l2_pix_format_mplane){
		.width = 640,
		.height = 480,
		.pixelformat = V4L2_PIX_FMT_ABGR32,
		.plane_fmt[0].bytesperline = 2561,
	};
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].bytesperline, 2624U);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].sizeimage, 2624U * 480U);

	src.plane_fmt[0].bytesperline = U32_MAX;
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].bytesperline, 65536U);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].sizeimage, 65536U * 480U);

	/* Unsupported fourcc falls back to NV12 with tight default stride. */
	src = (struct v4l2_pix_format_mplane){
		.width = 640,
		.height = 480,
		.pixelformat = V4L2_PIX_FMT_RGB24,
		.plane_fmt[0].bytesperline = 4096,
	};
	aj_fill_raw(jpeg, &src);
	KUNIT_EXPECT_EQ(test, src.pixelformat, (u32)V4L2_PIX_FMT_NV12);
	KUNIT_EXPECT_EQ(test, src.plane_fmt[0].bytesperline, 640U);

	/* Decoder CAPTURE: custom stride with 1/2 scaling and DRC reset. */
	dec_ctx = aj_kunit_alloc_dec_ctx(jpeg);
	KUNIT_ASSERT_NOT_NULL(test, dec_ctx);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aj_test_free_dec_ctx_action, dec_ctx),
			0);
	aj_kunit_dec_take(dec_ctx, &hdr, &cap);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 1920U);

	cap = (struct v4l2_pix_format_mplane){
		.pixelformat = V4L2_PIX_FMT_ABGR32,
		.width = 960,
		.height = 540,
		.plane_fmt[0].bytesperline = 4096,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(dec_ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.width, 960U);
	KUNIT_EXPECT_EQ(test, cap.height, 544U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 4096U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].sizeimage, 4096U * 544U);

	again = cap;
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_try_fmt_cap(dec_ctx, &again), 0);
	KUNIT_EXPECT_EQ(test, again.plane_fmt[0].bytesperline, 4096U);
	KUNIT_EXPECT_EQ(test, again.plane_fmt[0].sizeimage, 4096U * 544U);

	/* Decoder NV24 clamps U32_MAX to 32768; NV12 clamps U32_MAX to 65536. */
	cap = (struct v4l2_pix_format_mplane){
		.pixelformat = V4L2_PIX_FMT_NV24,
		.width = 1920,
		.height = 1080,
		.plane_fmt[0].bytesperline = U32_MAX,
	};
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_try_fmt_cap(dec_ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 32768U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].sizeimage,
			32768U * 1088U + 65536U * 1088U);

	/* New stream (DRC) resets CAPTURE stride to tight native default. */
	hdr.width = 640;
	hdr.height = 480;
	aj_kunit_dec_take(dec_ctx, &hdr, &cap);
	KUNIT_EXPECT_EQ(test, cap.pixelformat, (u32)V4L2_PIX_FMT_NV12);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 640U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].sizeimage, 640U * (480U + 240U));

	/* T6050 supports custom stride on NV12/NV16/NV24 too. */
	aj_kunit_set_variant(jpeg, &apple_jpeg_t6050);
	aj_kunit_dec_take(dec_ctx, &hdr, &cap);
	cap.plane_fmt[0].bytesperline = 768;
	KUNIT_ASSERT_EQ(test, aj_kunit_dec_s_fmt_cap(dec_ctx, &cap), 0);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].bytesperline, 768U);
	KUNIT_EXPECT_EQ(test, cap.plane_fmt[0].sizeimage, 768U * (480U + 240U));
}

static struct kunit_case apple_jpeg_cases[] = {
	KUNIT_CASE(apple_jpeg_hwrev_test),
	KUNIT_CASE(apple_jpeg_layout_test),
	KUNIT_CASE(apple_jpeg_older_hwrev_test),
	KUNIT_CASE(apple_jpeg_t6050_layout_test),
	KUNIT_CASE(apple_jpeg_t6050_job_test),
	KUNIT_CASE(apple_jpeg_legacy_job_test),
	KUNIT_CASE(apple_jpeg_address_reject_test),
	KUNIT_CASE(apple_jpeg_defaults_test),
	KUNIT_CASE(apple_jpeg_quant_test),
	KUNIT_CASE(apple_jpeg_job_420_test),
	KUNIT_CASE(apple_jpeg_job_422_test),
	KUNIT_CASE(apple_jpeg_job_444_test),
	KUNIT_CASE(apple_jpeg_job_grey_test),
	KUNIT_CASE(apple_jpeg_job_reject_test),
	KUNIT_CASE(apple_jpeg_raw_layout_test),
	KUNIT_CASE(apple_jpeg_coded_size_test),
	KUNIT_CASE(apple_jpeg_parse_test),
	KUNIT_CASE(apple_jpeg_dec_layout_test),
	KUNIT_CASE(apple_jpeg_decode_job_test),
	KUNIT_CASE(apple_jpeg_t6050_decode_job_test),
	KUNIT_CASE(apple_jpeg_legacy_decode_job_test),
	KUNIT_CASE(apple_jpeg_decode_reject_test),
	KUNIT_CASE(apple_jpeg_plane_bounds_and_layout_overflow_test),
	KUNIT_CASE(apple_jpeg_watchdog_unpowered_no_mmio_test),
	KUNIT_CASE(apple_jpeg_persistent_failure_test),
	KUNIT_CASE(apple_jpeg_streamoff_waits_for_running_job_test),
	KUNIT_CASE(apple_jpeg_unbind_job_test),
	KUNIT_CASE(apple_jpeg_suspend_cancels_watchdog_test),
	KUNIT_CASE(apple_jpeg_suspend_error_resumes_m2m_test),
	KUNIT_CASE(apple_jpeg_drc_capture_restart_preserves_drain_test),
	KUNIT_CASE(apple_jpeg_streamoff_both_clears_drain_after_drc_test),
	KUNIT_CASE(apple_jpeg_reverse_streamoff_clears_drain_after_drc_test),
	KUNIT_CASE(apple_jpeg_output_seek_clears_empty_drc_wedge_test),
	KUNIT_CASE(apple_jpeg_output_seek_after_adopt_preserves_drc_restart_test),
	KUNIT_CASE(apple_jpeg_queue_dma_dir_test),
	KUNIT_CASE(apple_jpeg_dec_selection_test),
	KUNIT_CASE(apple_jpeg_oversized_format_test),
	KUNIT_CASE(apple_jpeg_low_quality_quant_job_test),
	KUNIT_CASE(apple_jpeg_decode_chroma_stride_tile_bound_test),
	KUNIT_CASE(apple_jpeg_release_unsubscribes_ctrl_events_before_ctrl_free_test),
	KUNIT_CASE(apple_jpeg_rgb_layout_test),
	KUNIT_CASE(apple_jpeg_rgb_encode_job_test),
	KUNIT_CASE(apple_jpeg_rgb_decode_job_test),
	KUNIT_CASE(apple_jpeg_rgb_v4l2_fmt_test),
	KUNIT_CASE(apple_jpeg_dec_scale_layout_test),
	KUNIT_CASE(apple_jpeg_dec_scale_job_test),
	KUNIT_CASE(apple_jpeg_dec_scale_v4l2_fmt_test),
	KUNIT_CASE(apple_jpeg_packed_yuv_grey_layout_test),
	KUNIT_CASE(apple_jpeg_packed_yuv_encode_job_test),
	KUNIT_CASE(apple_jpeg_packed_yuv_grey_decode_job_test),
	KUNIT_CASE(apple_jpeg_packed_yuv_grey_v4l2_fmt_test),
	KUNIT_CASE(apple_jpeg_custom_stride_layout_test),
	KUNIT_CASE(apple_jpeg_custom_stride_job_test),
	KUNIT_CASE(apple_jpeg_custom_stride_v4l2_fmt_test),
	{ }
};

static struct kunit_suite apple_jpeg_suite = {
	.name = "apple-jpeg",
	.test_cases = apple_jpeg_cases,
};
kunit_test_suite(apple_jpeg_suite);

MODULE_DESCRIPTION("KUnit tests for the Apple JPEG encoder and decoder");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
