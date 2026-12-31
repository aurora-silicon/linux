/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AURORA_CENTAURI_IPC_TEST_H
#define AURORA_CENTAURI_IPC_TEST_H

#include <kunit/test.h>
#include <linux/sizes.h>
#include <linux/unaligned.h>

static void centauri_ipc_context_format_test(struct kunit *test)
{
	u8 *buf;
	struct cen_buffer header;
	struct cen_context ctx;
	static const u32 ctrl_idx[4] = { 120, 122, 148, 150 };
	static const u32 alpha_idx[4] = { 120, 588, 972, 1440 };
	const dma_addr_t dma = 0x123400080000ULL;
	const dma_addr_t scratch = 0x456700000000ULL;
	int i;

	buf = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	header = (struct cen_buffer){ .cpu = buf, .dma = dma, .size = SZ_32K };
	memset(&ctx, 0, sizeof(ctx));
	ctx.buffer = &header;

	cen_context_format(&ctx, 13, 1, 0, 0);
	KUNIT_EXPECT_EQ(test, ctx.tr_count, 13);
	KUNIT_EXPECT_EQ(test, ctx.cr_count, 1);
	for (i = 0; i < 4; i++) {
		KUNIT_EXPECT_EQ(test, ctx.index[i], ctrl_idx[i]);
		KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x10 + 8 * i),
				dma + ctrl_idx[i]);
	}
	KUNIT_EXPECT_EQ(test, ctx.mtr, 176U);
	KUNIT_EXPECT_EQ(test, ctx.mcr, 432U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf), 768);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 2), 0x68);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 8), dma + 0x68);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 0x30), 1);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 0x32), 13);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x34), dma + 432);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x3c), dma + 176);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 0x44), 16);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 0x46), 16);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x58), dma + 0x2b0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x60), 0ULL);

	memset(buf, 0, SZ_4K);
	memset(&ctx, 0, sizeof(ctx));
	ctx.buffer = &header;

	cen_context_format(&ctx, 192, 234, scratch, SZ_4K);
	KUNIT_EXPECT_EQ(test, ctx.tr_count, 192);
	KUNIT_EXPECT_EQ(test, ctx.cr_count, 234);
	for (i = 0; i < 4; i++) {
		KUNIT_EXPECT_EQ(test, ctx.index[i], alpha_idx[i]);
		KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x10 + 8 * i),
				dma + alpha_idx[i]);
	}
	KUNIT_EXPECT_EQ(test, ctx.mtr, 1824U);
	KUNIT_EXPECT_EQ(test, ctx.mcr, 2080U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 0x30), 234);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 0x32), 192);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x34), dma + 2080);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x3c), dma + 1824);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x58), scratch);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 0x60), (u64)SZ_4K);
}

static void centauri_ipc_open_transfer_msg_test(struct kunit *test)
{
	static const struct {
		u16 id;
		u16 footer;
		u8 words;
		u8 shift;
	} cases[] = {
		{ 4, 1024, 16, 0x40 },
		{ 3, 1024, 16, 0x40 },
		{ 5, 256, 4, 0x40 },
	};
	const dma_addr_t dma = 0xabcde0123000ULL;
	u8 msg[0x34];
	size_t i, j;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		memset(msg, 0xaa, sizeof(msg));
		cen_ipc_open_transfer_msg(msg, cases[i].id, dma,
					  cases[i].footer);
		KUNIT_EXPECT_EQ(test, msg[0], 1);
		KUNIT_EXPECT_EQ(test, msg[1], 0);
		KUNIT_EXPECT_EQ(test, msg[2], cases[i].words);
		KUNIT_EXPECT_EQ(test, msg[3], cases[i].shift);
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(msg + 4), cases[i].id);
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(msg + 6), 0);
		KUNIT_EXPECT_EQ(test, get_unaligned_le64(msg + 8), dma);
		KUNIT_EXPECT_EQ(test, get_unaligned_le64(msg + 0x10), ~0ULL);
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(msg + 0x18), 16);
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(msg + 0x1a), 0xffff);
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(msg + 0x1c),
				cases[i].id);
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(msg + 0x1e), 0x40);
		for (j = 0x20; j < sizeof(msg); j++)
			KUNIT_EXPECT_EQ(test, msg[j], 0);
	}
}

static void centauri_ipc_message_bounds_test(struct kunit *test)
{
	struct cen_context ctx = {};
	u8 payload[4] = { 9, 0, 0xff, 0xff };

	KUNIT_EXPECT_EQ(test, cen_ipc_message(&ctx, NULL, payload, 0), -ENOSPC);
	KUNIT_EXPECT_EQ(test, cen_ipc_message(&ctx, NULL, payload, 513),
			-ENOSPC);
	KUNIT_EXPECT_EQ(test, ctx.message_head, 0);

	ctx.message_head = 15;
	KUNIT_EXPECT_EQ(test, cen_ipc_message(&ctx, NULL, payload, 1), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ctx.message_head, 15);
}
#endif
