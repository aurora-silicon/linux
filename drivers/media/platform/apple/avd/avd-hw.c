/* SPDX-License-Identifier: MIT */

#include <kunit/static_stub.h>
#include <linux/dev_printk.h>
#include <linux/iopoll.h>

#include "avd.h"
#include "avd-inst.h"
#include "avd-regs.h"

/* The plan is to move this to the cm3 */

#define AVD_V3_VP_INSN_FIFO_IOVA	0x4068
#define AVD_V3_VP_INSN_FIFO_MASK	0x4084
#define AVD_V3_VP_INSN_FIFO_CACH	0x40a0
#define AVD_V3_VP_INSN_FIFO_XFER	0x40bc
#define AVD_V3_VP_CTRL_UNK	  0x4040
#define AVD_V3_CTRL_CM3_IRQ_MASK	0x405c

#define AVD_V4_VP_INSN_FIFO_IOVA_HI	0x30c
#define AVD_V4_VP_INSN_FIFO_IOVA_LO	0x150
#define AVD_V4_VP_INSN_FIFO_MASK	0x18c
#define AVD_V4_VP_INSN_FIFO_CACH	0x1c8
#define AVD_V4_VP_INSN_FIFO_XFER	0x204
#define AVD_V4_VP_CTRL_CM3_IRQ_MASK	0x0fc
#define AVD_V4_PP_CTRL_CM3_IRQ_MASK	0x120

/* seems stabile after this */
#define AVD_V5_VP_INSN_FIFO_IOVA_HI	0x20c
#define AVD_V5_VP_INSN_FIFO_IOVA_LO	0x1d0
#define AVD_V5_VP_INSN_FIFO_MASK	0x248
#define AVD_V5_VP_INSN_FIFO_CACH	0x284
#define AVD_V5_VP_INSN_FIFO_XFER	0x2c0
#define AVD_V5_VP_CTRL_CM3_IRQ_MASK	0x15c
#define AVD_V5_PP_CTRL_CM3_IRQ_MASK	0x190

#define AVD_CM3_UNK	  BIT(0)
#define AVD_CM3_ERROR	BIT(1)
#define AVD_CM3_DONE	BIT(2)
#define AVD_CM3_FULL	BIT(3)

#define AVD_VP_CM3_MASK (AVD_CM3_UNK | AVD_CM3_ERROR | AVD_CM3_DONE)
#define AVD_PP_CM3_MASK (AVD_CM3_UNK | AVD_CM3_DONE)

int avd_boot(struct avd_dev *avd)
{
	struct resource *code = platform_get_resource_byname(avd->pdev, IORESOURCE_MEM, "code");
	u32 val;
	int ret;

	if (!avd->fw || !avd->fw->size || !code || avd->fw->size > resource_size(code))
		return -EINVAL;
	if (avd->variant->revision != 3)
		dev_info_once(avd->dev, "booting hw version: %04x",
				readl_relaxed(avd->ctrl));

	memcpy_toio(avd->code, avd->fw->data, avd->fw->size);
	/* Order the unbarriered ITCM firmware copy before releasing CM3 reset. */
	wmb();

	writel_relaxed(AVD_MBOX_ENABLE, avd->mbox + AVD_REG_MBOX1_STATUS);
	writel_relaxed(AVD_MBOX1_NOT_EMPTY, avd->mbox + AVD_REG_MBOX_IRQ_ENABLE);
	writel(AVD_RUN_CTRL_UNK_RUN, avd->mbox + AVD_REG_RUN_CTRL);

	/* wait for cm3 to boot */
	ret = readl_poll_timeout(avd->mbox + AVD_REG_FLAG0_SET,
			val, val == 1, 10, 10000);
	if (ret) {
		dev_err(avd->dev, "cm3 did not start: flag0 %#x\n", val);
		avd_shutdown(avd);
		return ret;
	}

	return 0;
}

static void avd_mbox_write_irq_clr(struct avd_dev *avd)
{
	KUNIT_STATIC_STUB_REDIRECT(avd_mbox_write_irq_clr, avd);
	writel(AVD_MBOX1_NOT_EMPTY, avd->mbox + AVD_REG_MBOX_IRQ_CLR);
}

/*
 * Pop one firmware message. Reading RETRIEVE on an empty mailbox returns the
 * previous message again, and a repeated PP DONE completes the next frame
 * before its PP has run. An interrupt can also come just before its message
 * is readable, so allow 10 us; after that treat the interrupt as spurious.
 * Acknowledge NOT_EMPTY before polling MBOX1_STATUS so a token pushed after
 * the final empty check cannot have its interrupt swallowed by a late clear.
 * Returns false when there is no message.
 */
bool avd_mbox_pop(struct avd_dev *avd, u32 *msg)
{
	u32 st;
	int ret;

	avd_mbox_write_irq_clr(avd);
	ret = readl_poll_timeout_atomic(avd->mbox + AVD_REG_MBOX1_STATUS, st,
					!(st & AVD_MBOX1_STATUS_EMPTY), 1, 10);
	if (!ret) {
		*msg = readl(avd->mbox + AVD_REG_MBOX1_RETRIEVE);
		avd_mbox_write_irq_clr(avd);
		return true;
	}
	dev_dbg_ratelimited(avd->dev, "spurious interrupt, mailbox empty\n");
	return false;
}

void avd_shutdown(struct avd_dev *avd)
{
	writel(AVD_RUN_CTRL_UNK_STOP, avd->mbox + AVD_REG_RUN_CTRL);
	writel_relaxed(1, avd->mbox + AVD_REG_FLAG0_CLR);
	writel(0, avd->mbox + AVD_REG_MBOX_IRQ_ENABLE);
}

#define w32(reg, val) (writel_relaxed(val, avd->ctrl + (reg)))
#define m32(reg, val) (w32(reg, (val) | readl_relaxed(avd->ctrl + (reg))))

void t8103_configure_stream(struct avd_dev *avd, dma_addr_t addr, u8 fifo_idx,
			  u32 vp_slot)
{
	w32(AVD_V3_VP_INSN_FIFO_IOVA + (fifo_idx * 4),
	    addr >> AVD_LSR_ADDR_SHIFT);
	w32(AVD_V3_VP_INSN_FIFO_MASK + (fifo_idx * 4), 0);
	w32(AVD_V3_VP_INSN_FIFO_CACH + (fifo_idx * 4), 0);
	w32(AVD_V3_VP_INSN_FIFO_XFER + (fifo_idx * 4), 0);

	w32(AVD_V3_VP_CTRL_UNK + (vp_slot * 4), 0);
	m32(AVD_V3_CTRL_CM3_IRQ_MASK,
	    AVD_VP_CM3_MASK << (vp_slot * 5) | (AVD_PP_CM3_MASK << 20));
}

void t8112_configure_stream(struct avd_dev *avd, dma_addr_t addr, u8 fifo_idx,
			  u32 vp_slot)
{
	if (avd->variant->quirks & AVD_QUIRK_LSR) {
		w32(AVD_V4_VP_INSN_FIFO_IOVA_LO + (fifo_idx * 4),
		    addr >> AVD_LSR_ADDR_SHIFT);
	} else {
		w32(AVD_V4_VP_INSN_FIFO_IOVA_HI + (fifo_idx * 4), addr >> 32);
		w32(AVD_V4_VP_INSN_FIFO_IOVA_LO + (fifo_idx * 4), addr & 0xffffffff);
	}
	w32(AVD_V4_VP_INSN_FIFO_MASK + (fifo_idx * 4), 0);
	w32(AVD_V4_VP_INSN_FIFO_CACH + (fifo_idx * 4), 0);
	w32(AVD_V4_VP_INSN_FIFO_XFER + (fifo_idx * 4), 0);

	m32(AVD_V4_VP_CTRL_CM3_IRQ_MASK + (vp_slot * 4), AVD_VP_CM3_MASK);
	m32(AVD_V4_PP_CTRL_CM3_IRQ_MASK, AVD_PP_CM3_MASK);
}

void t8122_configure_stream(struct avd_dev *avd, dma_addr_t addr, u8 fifo_idx,
			  u32 vp_slot)
{
	w32(AVD_V5_VP_INSN_FIFO_IOVA_HI + (fifo_idx * 4), addr >> 32);
	w32(AVD_V5_VP_INSN_FIFO_IOVA_LO + (fifo_idx * 4), addr & 0xffffffff);
	w32(AVD_V5_VP_INSN_FIFO_MASK + (fifo_idx * 4), 0);
	w32(AVD_V5_VP_INSN_FIFO_CACH + (fifo_idx * 4), 0);
	w32(AVD_V5_VP_INSN_FIFO_XFER + (fifo_idx * 4), 0);

	m32(AVD_V5_VP_CTRL_CM3_IRQ_MASK + (vp_slot * 4), AVD_VP_CM3_MASK);
	m32(AVD_V5_PP_CTRL_CM3_IRQ_MASK, AVD_PP_CM3_MASK);
}

void avd_status(struct avd_dev *avd, u32 vp)
{
	/*
	 * the command 0x2d000000 resets theese
	 *
	 * 0  config 0x80000000 or 0xc0000000
	 * 1  related to buffers? example 0x0e6733a0
	 * 2  unkown zero
	 * 3  unkown zero
	 * 4  mb parsed? starts at zero same as h264 cm3_set_mb_dims
	 * 5  status 0x3f on succes, could be usefull
	 * 6  slice bytes parsed
	 * 7  insn bytes written/parsed
	 */
	u32 start;
	u32 val[8];
	if (avd->variant->revision == 3)
		start = vp << 12;
	else
		start = 0x1000 | (vp << 8);

	for (int i = 0; i < 8; i++)
		val[i] = readl_relaxed(avd->ctrl + start + (i * 4));

	dev_info(avd->dev, "VP%d: %08x %08x %08x %08x", vp, val[0], val[1],
		 val[2], val[3]);
	dev_info(avd->dev, "VP%d: %08x %08x %08x %08x", vp, val[4], val[5],
		 val[6], val[7]);
}

#undef w32
#undef r32
#undef m32

#if IS_REACHABLE(CONFIG_VIDEO_APPLE_AVD_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/firmware.h>
#include <linux/platform_device.h>

struct avd_hw_mbox_stub_ctx {
	unsigned int clr_calls;
	bool inject_on_first_clr;
	u32 token;
};

static struct avd_hw_mbox_stub_ctx *avd_hw_stub_ctx;

static void avd_hw_restore_stub_ctx(void *data)
{
	avd_hw_stub_ctx = NULL;
}

static void avd_hw_mbox_irq_clr_stub(struct avd_dev *avd)
{
	struct avd_hw_mbox_stub_ctx *ctx = avd_hw_stub_ctx;

	writel(AVD_MBOX1_NOT_EMPTY, avd->mbox + AVD_REG_MBOX_IRQ_CLR);
	if (!ctx)
		return;
	ctx->clr_calls++;
	if (ctx->inject_on_first_clr && ctx->clr_calls == 1) {
		writel(ctx->token, avd->mbox + AVD_REG_MBOX1_RETRIEVE);
		writel(AVD_MBOX_ENABLE, avd->mbox + AVD_REG_MBOX1_STATUS);
	}
}

static struct avd_dev *avd_hw_test_alloc_dev(struct kunit *test)
{
	struct avd_dev *avd;
	struct device *dev;

	dev = kunit_device_register(test, "apple-avd-hw-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	avd->dev = dev;
	avd->mbox = (__force void __iomem *)kunit_kzalloc(test, 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (__force void *)avd->mbox);
	return avd;
}

static void avd_hw_mbox_pop_race_and_empty_test(struct kunit *test)
{
	struct avd_dev *avd = avd_hw_test_alloc_dev(test);
	struct avd_hw_mbox_stub_ctx ctx = {
		.inject_on_first_clr = true,
		.token = 0x12345678U,
	};
	u32 msg = 0xdeadbeefU;

	avd_hw_stub_ctx = &ctx;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, avd_hw_restore_stub_ctx, NULL),
			0);
	kunit_activate_static_stub(test, avd_mbox_write_irq_clr,
				   avd_hw_mbox_irq_clr_stub);

	/*
	 * 1. Token arrives right at the IRQ_CLR boundary: because IRQ_CLR runs
	 * before polling MBOX1_STATUS, the token is retrieved instead of having
	 * its interrupt swallowed while returning false.
	 */
	writel(AVD_MBOX1_STATUS_EMPTY, avd->mbox + AVD_REG_MBOX1_STATUS);
	writel(0xfeedfaceU, avd->mbox + AVD_REG_MBOX1_RETRIEVE);
	writel(0, avd->mbox + AVD_REG_MBOX_IRQ_CLR);
	KUNIT_EXPECT_TRUE(test, avd_mbox_pop(avd, &msg));
	KUNIT_EXPECT_EQ(test, msg, 0x12345678U);
	KUNIT_EXPECT_EQ(test, ctx.clr_calls, 2U);
	KUNIT_EXPECT_EQ(test, readl(avd->mbox + AVD_REG_MBOX_IRQ_CLR),
			(u32)AVD_MBOX1_NOT_EMPTY);

	/*
	 * 2. Truly empty mailbox: IRQ_CLR runs exactly once before the poll
	 * timeout, and RETRIEVE is never read.
	 */
	memset(&ctx, 0, sizeof(ctx));
	msg = 0xdeadbeefU;
	writel(AVD_MBOX1_STATUS_EMPTY, avd->mbox + AVD_REG_MBOX1_STATUS);
	writel(0xfeedfaceU, avd->mbox + AVD_REG_MBOX1_RETRIEVE);
	writel(0, avd->mbox + AVD_REG_MBOX_IRQ_CLR);
	KUNIT_EXPECT_FALSE(test, avd_mbox_pop(avd, &msg));
	KUNIT_EXPECT_EQ(test, msg, 0xdeadbeefU);
	KUNIT_EXPECT_EQ(test, ctx.clr_calls, 1U);
	KUNIT_EXPECT_EQ(test, readl(avd->mbox + AVD_REG_MBOX_IRQ_CLR),
			(u32)AVD_MBOX1_NOT_EMPTY);
}

static void avd_hw_boot_timeout_shutdown_test(struct kunit *test)
{
	static const struct avd_variant variant = {
		.revision = 3,
	};
	static const u8 image[16] = {
		0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe,
		0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
	};
	struct firmware fw = {
		.data = image,
		.size = sizeof(image),
	};
	struct resource res = {
		.name = "code",
		.flags = IORESOURCE_MEM,
		.start = 0,
		.end = 0xff,
	};
	struct platform_device *pdev;
	struct avd_dev *avd = avd_hw_test_alloc_dev(test);
	u8 observed[sizeof(image)];

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	pdev->resource = &res;
	pdev->num_resources = 1;

	avd->pdev = pdev;
	avd->variant = &variant;
	avd->fw = &fw;
	avd->code = (__force void __iomem *)kunit_kzalloc(test, 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (__force void *)avd->code);

	/* FLAG0 never raises -> avd_boot() times out and stops CM3 via avd_shutdown(). */
	writel(0, avd->mbox + AVD_REG_FLAG0_SET);
	writel(0, avd->mbox + AVD_REG_FLAG0_CLR);
	KUNIT_EXPECT_EQ(test, avd_boot(avd), -ETIMEDOUT);

	memcpy_fromio(observed, avd->code, sizeof(observed));
	KUNIT_EXPECT_MEMEQ(test, observed, image, sizeof(image));
	KUNIT_EXPECT_EQ(test, readl(avd->mbox + AVD_REG_RUN_CTRL),
			(u32)(AVD_RUN_CTRL_UNK_STOP));
	KUNIT_EXPECT_EQ(test, readl(avd->mbox + AVD_REG_FLAG0_CLR), 1U);
	KUNIT_EXPECT_EQ(test, readl(avd->mbox + AVD_REG_MBOX_IRQ_ENABLE), 0U);
}

static struct kunit_case apple_avd_hw_test_cases[] = {
	KUNIT_CASE(avd_hw_mbox_pop_race_and_empty_test),
	KUNIT_CASE(avd_hw_boot_timeout_shutdown_test),
	{}
};

static struct kunit_suite apple_avd_hw_test_suite = {
	.name = "apple-avd-hw",
	.test_cases = apple_avd_hw_test_cases,
};

kunit_test_suite(apple_avd_hw_test_suite);
#endif
