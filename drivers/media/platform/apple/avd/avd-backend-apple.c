// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/iopoll.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "avd.h"
#include "avd-apple-protocol.h"
#include "avd-apple-t6040.h"
#include "avd-queue-internal.h"

/* Borage 128-bit mailbox channel configuration table. */
const u8 avd_borage_config[64] = {
	[0x0a] = 0x55, [0x0b] = 0x01, /* +0x08: 0x01558000 (mailbox) */
	[0x09] = 0x80,
	[0x11] = 0x8a, [0x12] = 0x55, [0x13] = 0x01, /* +0x10: 0x01558a00 (dashboard) */
	[0x19] = 0x8e, [0x1a] = 0x55, [0x1b] = 0x01, /* +0x18: 0x01558e00 (doorbell) */
	[0x28] = 0x0a, [0x2a] = 0x04,
	[0x2c] = 0x04,
	[0x38] = 0x08, [0x3a] = 0x10, [0x3b] = 0x01,
};

#define AVD_APPLE_V4_REPLY_LAYOUT { \
	.type_word = 0, \
	.type_shift = 0, \
	.type_mask = 0x1f, \
	.client_word = 0, \
	.client_shift = 22, \
	.client_mask = 0x3ff, \
	.frame_word = 1, \
	.status_word = 0, \
	.status_shift = 5, \
	.status_mask = 0xf, \
	.done_type = AVD_APPLE_CMD_FRAME_DONE, \
	.verified = true, \
}

/*
 * T6040/T6041 (hw version 0x40010) uses the Cortex-M3 firmware transport
 * inside the existing code/sram/mbox windows rather than the newer 128-bit
 * mailbox generation. Activation remains disabled until codec frame_ops
 * packers exist.
 */
const struct avd_apple_hw avd_t6040_apple_hw = {
	.fw_name = "apple/avd-apple-t6040.bin",
	.transport = AVD_APPLE_TRANSPORT_M3,
	.imem = 0x01080000,
	.imem_size = 0x00012000,
	.dmem = 0x01094000,
	.dmem_size = 0x00012000,
	.inbox_base = AVD_APPLE_T6040_INBOX_BASE,
	.abort_base = 0x01096ff8,
	.work_seq_mod = 6,
	.mcpu_ctrl = 0x010a8008,
	.mcpu_run_value = 0x1,
	.mcpu_stop_value = 0xe,
	.mcpu_halt_aux = 0x010a8010,
	.ready = 0x010a8090,
	.ready_clr = 0x010a8098,
	.mbox_enable = { 0x010a8050, 0x010a8068, 0x010a805c, 0x010a8074 },
	.irq_enable = 0x010a8048,
	.irq_enable_value = BIT(3),
	.tx_status = 0x010a8050,
	.tx_status_mask = BIT(16),
	.notify = 0x010a8054,
	.abort_status = 0x010a8068,
	.abort_notify = 0x010a806c,
	.receive = 0x010a8064,
	.receive_status = 0x010a805c,
	.receive_mask = BIT(17),
	.receive_ack = 0x010a804c,
	.receive_ack_value = BIT(3),
	.reply = AVD_APPLE_V4_REPLY_LAYOUT,
	.dma_addr_bits = AVD_T6040_IOVA_BITS,
	.verified = false,
};

/*
 * Borage (hw version 0x40028/0x40038) uses the Mx MCPU and 128-bit mailbox
 * transport. Activation remains disabled until DT bindings and codec frame_ops
 * packers exist.
 */
const struct avd_apple_hw avd_borage_hw = {
	.fw_name = "apple/avd-apple-borage.bin",
	.transport = AVD_APPLE_TRANSPORT_MBOX128,
	.imem = 0x01400000,
	.imem_size = 0x00010000,
	.version_offset = 0x400,
	.dmem = 0x01480000,
	.dmem_size = 0x00010000,
	.inbox_base = AVD_APPLE_INBOX_BASE,
	.abort_base = 0x01482ff8,
	.work_seq_mod = 4,
	.itcm_start = 0x01500060,
	.itcm_end = 0x01500064,
	.itcm_lock0 = 0x01500054,
	.itcm_lock1 = 0x01500058,
	.mcpu_ctrl = 0x01500028,
	.mcpu_run_value = 0x0,
	.mcpu_stop_value = 0xe,
	.mcpu_halt = 0x01500040,
	.mcpu_halt_mask = BIT(24),
	.mcpu_halt_aux = 0x01500104,
	.ready = 0x01500170,
	.ready_clr = 0x01500178,
	.link_state = 0x015580c4,
	.link_state_shift = 8,
	.link_state_mask = 0x7,
	.link_up = 0x015580c4,
	.link_up_value = 1,
	.link_down_value = 2,
	.tx_status = 0x01558020,
	.tx_status_mask = 0xf00,
	.notify = 0x01558010,
	.receive = 0x01558000,
	.receive_status = 0x01558020,
	.receive_mask = 0xf,
	.reply = AVD_APPLE_V4_REPLY_LAYOUT,
	.dma_addr_bits = AVD_T6040_IOVA_BITS,
	.verified = false,
};

struct avd_apple {
	void __iomem *regs;
	void __iomem *code;
	void __iomem *sram;
	void __iomem *mbox;
	u32 mbox_base;
	const struct avd_apple_hw *hw;
	const struct firmware *image;
	u32 shadow[AVD_APPLE_SHADOW_SIZE];
	unsigned int shadow_read;
	unsigned int shadow_write;
	unsigned int producer;
	unsigned int consumer;
	u32 version;
};

static inline void __iomem *avd_apple_reg(const struct avd_apple *apple,
					  u32 offset)
{
	const struct avd_apple_hw *hw = apple->hw;

	if (apple->regs)
		return apple->regs + (offset - hw->aperture_origin);
	if (offset >= hw->imem && offset - hw->imem < hw->imem_size)
		return apple->code + (offset - hw->imem);
	if (offset >= hw->dmem && offset - hw->dmem < hw->dmem_size)
		return apple->sram + (offset - hw->dmem);
	return apple->mbox + (offset - apple->mbox_base);
}

static void avd_apple_release_image(void *data)
{
	struct avd_apple *apple = data;

	release_firmware(apple->image);
}

static int avd_apple_image_present(struct avd_apple *apple)
{
	const struct avd_apple_hw *hw = apple->hw;
	u32 start, end, version;

	if (!hw->itcm_end)
		return -ENOENT;
	start = readl(avd_apple_reg(apple, hw->itcm_start));
	end = readl(avd_apple_reg(apple, hw->itcm_end));
	if (end <= start || end - start < 4 || end - start > hw->imem_size ||
	    hw->version_offset > end - start - 4)
		return -ENOENT;
	version = readl(avd_apple_reg(apple, hw->imem + hw->version_offset));
	if (!version || version == U32_MAX)
		return -ENOENT;
	apple->version = version;
	return 0;
}

static int avd_apple_map_windows(struct avd_dev *avd, struct avd_apple *apple)
{
	const struct avd_apple_hw *hw = apple->hw;
	struct resource *res, *code, *sram, *mbox;

	res = platform_get_resource_byname(avd->pdev, IORESOURCE_MEM, "apple");
	if (res) {
		apple->regs = devm_ioremap_resource(avd->dev, res);
		return PTR_ERR_OR_ZERO(apple->regs);
	}
	if (hw->transport != AVD_APPLE_TRANSPORT_M3)
		return -ENXIO;

	code = platform_get_resource_byname(avd->pdev, IORESOURCE_MEM, "code");
	sram = platform_get_resource_byname(avd->pdev, IORESOURCE_MEM, "sram");
	mbox = platform_get_resource_byname(avd->pdev, IORESOURCE_MEM, "mbox");
	if (!avd->code || !avd->mbox || !code || !sram || !mbox ||
	    resource_size(code) < hw->imem_size ||
	    resource_size(sram) < hw->dmem_size ||
	    resource_size(mbox) < 0x100)
		return -ENXIO;
	if (!avd->sram) {
		avd->sram = devm_ioremap_resource(avd->dev, sram);
		if (IS_ERR(avd->sram)) {
			int ret = PTR_ERR(avd->sram);

			avd->sram = NULL;
			return ret;
		}
		avd->sram_size = resource_size(sram);
	}
	apple->code = avd->code;
	apple->sram = avd->sram;
	apple->mbox = avd->mbox;
	apple->mbox_base = hw->mcpu_ctrl & ~0xfffU;
	return 0;
}

static int avd_apple_probe(struct avd_dev *avd)
{
	const struct avd_apple_hw *hw = avd->variant->apple;
	struct avd_apple *apple;
	int ret;

	if (!hw || !hw->verified || !hw->reply.verified) {
		dev_info(avd->dev, "Apple transport awaits codec frame_ops; using open firmware\n");
		return -EOPNOTSUPP;
	}
	apple = devm_kzalloc(avd->dev, sizeof(*apple), GFP_KERNEL);
	if (!apple)
		return -ENOMEM;
	apple->hw = hw;
	ret = avd_apple_map_windows(avd, apple);
	if (ret)
		return ret;
	/* Firmware bytes remain in vendorfw; this driver never embeds an image. */
	ret = firmware_request_nowarn(&apple->image, hw->fw_name, avd->dev);
	if (ret && ret != -ENOENT)
		return ret;
	ret = devm_add_action_or_reset(avd->dev, avd_apple_release_image, apple);
	if (ret)
		return ret;
	avd->backend_priv = apple;
	return 0;
}

static int avd_apple_load(struct avd_dev *avd)
{
	struct avd_apple *apple = avd->backend_priv;
	const struct avd_apple_hw *hw = apple->hw;
	const struct firmware *fw = apple->image;
	u32 lock0 = 0, lock1 = 0, itcm_start = 0;
	size_t i, rounded;

	if (!fw)
		return -ENOENT;
	if (!fw->size || fw->size > hw->imem_size || hw->imem_size < 4 ||
	    (hw->itcm_end && hw->version_offset > hw->imem_size - 4))
		return -EINVAL;
	rounded = ALIGN(fw->size, 4);
	if (rounded > hw->imem_size)
		return -EFBIG;
	if (hw->itcm_end) {
		lock1 = readl(avd_apple_reg(apple, hw->itcm_lock1));
		lock0 = readl(avd_apple_reg(apple, hw->itcm_lock0));
		itcm_start = readl(avd_apple_reg(apple, hw->itcm_start));
		writel(0, avd_apple_reg(apple, hw->itcm_lock1));
		writel(0, avd_apple_reg(apple, hw->itcm_lock0));
		writel(itcm_start + rounded, avd_apple_reg(apple, hw->itcm_end));
	}
	/* Bounded word copies pad the last word without reading past fw->data. */
	for (i = 0; i < rounded; i += 4) {
		u8 bytes[4] = {};

		memcpy(bytes, fw->data + i, min_t(size_t, 4, fw->size - i));
		writel(get_unaligned_le32(bytes), avd_apple_reg(apple, hw->imem + i));
	}
	for (; i < hw->imem_size; i += 4)
		writel(0, avd_apple_reg(apple, hw->imem + i));
	/* Flush IMEM writes before restoring CTRR locks or releasing reset. */
	wmb();
	if (hw->itcm_end) {
		writel(lock0, avd_apple_reg(apple, hw->itcm_lock0));
		writel(lock1, avd_apple_reg(apple, hw->itcm_lock1));
		return avd_apple_image_present(apple);
	}
	return 0;
}

static void avd_apple_mcpu_enable(struct avd_apple *apple)
{
	const struct avd_apple_hw *hw = apple->hw;
	unsigned int i;

	if (hw->transport == AVD_APPLE_TRANSPORT_MBOX128) {
		u32 val = readl(avd_apple_reg(apple, hw->mcpu_halt));

		writel(val & ~hw->mcpu_halt_mask, avd_apple_reg(apple, hw->mcpu_halt));
		writel(hw->mcpu_run_value, avd_apple_reg(apple, hw->mcpu_ctrl));
		return;
	}
	for (i = 0; i < ARRAY_SIZE(hw->mbox_enable); i++)
		if (hw->mbox_enable[i])
			writel(1, avd_apple_reg(apple, hw->mbox_enable[i]));
	if (hw->irq_enable)
		writel(hw->irq_enable_value, avd_apple_reg(apple, hw->irq_enable));
	writel(hw->mcpu_run_value, avd_apple_reg(apple, hw->mcpu_ctrl));
}

static int avd_apple_boot(struct avd_dev *avd)
{
	struct avd_apple *apple = avd->backend_priv;
	const struct avd_apple_hw *hw = apple->hw;
	u32 value;
	int ret;

	ret = avd_apple_image_present(apple);
	if (ret) {
		ret = avd_apple_load(avd);
		if (ret)
			return ret;
	}
	if (apple->version)
		dev_info(avd->dev, "Apple MCPU firmware %u.%u.%u (%08x)\n",
			 apple->version >> 8, (apple->version >> 4) & 0xf,
			 apple->version & 0xf, apple->version);
	if (hw->transport == AVD_APPLE_TRANSPORT_M3)
		avd_pm_prepare_piodma_apple(avd);
	avd_apple_mcpu_enable(apple);
	ret = readl_poll_timeout(avd_apple_reg(apple, hw->ready), value,
				 value == 1, 10, 10000);
	if (ret)
		return ret;
	if (hw->transport == AVD_APPLE_TRANSPORT_MBOX128) {
		u32 state = (readl(avd_apple_reg(apple, hw->link_state)) >>
			     hw->link_state_shift) & hw->link_state_mask;

		if (state != 4) {
			if (!state) {
				writel(hw->link_up_value,
				       avd_apple_reg(apple, hw->link_up));
				usleep_range(10, 20);
			}
			ret = readl_poll_timeout(avd_apple_reg(apple, hw->link_state),
						 value,
						 ((value >> hw->link_state_shift) &
						  hw->link_state_mask) == 4,
						 10, 10000);
			if (ret)
				return ret;
		}
	}
	if (hw->transport == AVD_APPLE_TRANSPORT_M3) {
		u32 dma_cfg[AVD_T6040_DMEM_DMA_CFG_WORDS];
		unsigned int i;

		avd_t6040_fill_dma_config(dma_cfg, 0);
		for (i = 0; i < ARRAY_SIZE(dma_cfg); i++)
			writel(dma_cfg[i],
			       avd_apple_reg(apple,
					     AVD_T6040_DMEM_DMA_CFG_BASE +
					     i * 4));
		/* Ensure the DMEM DMA config table is visible before ring use. */
		wmb();
	}
	apple->producer = 0;
	apple->consumer = 0;
	apple->shadow_read = 0;
	apple->shadow_write = 0;
	return 0;
}

static void avd_apple_shutdown(struct avd_dev *avd)
{
	struct avd_apple *apple = avd->backend_priv;
	const struct avd_apple_hw *hw = apple->hw;

	writel(hw->mcpu_stop_value, avd_apple_reg(apple, hw->mcpu_ctrl));
	if (hw->transport == AVD_APPLE_TRANSPORT_MBOX128) {
		u32 val = readl(avd_apple_reg(apple, hw->mcpu_halt));

		writel(val | hw->mcpu_halt_mask, avd_apple_reg(apple, hw->mcpu_halt));
		if (hw->ready_clr)
			writel(1, avd_apple_reg(apple, hw->ready_clr));
		if (hw->mcpu_halt_aux)
			writel(0, avd_apple_reg(apple, hw->mcpu_halt_aux));
		if (((readl(avd_apple_reg(apple, hw->link_state)) >>
		      hw->link_state_shift) & hw->link_state_mask) != 0) {
			writel(hw->link_down_value, avd_apple_reg(apple, hw->link_up));
			usleep_range(10, 20);
		}
		return;
	}
	if (hw->mcpu_halt_aux)
		writel(0, avd_apple_reg(apple, hw->mcpu_halt_aux));
	if (hw->ready_clr)
		writel(1, avd_apple_reg(apple, hw->ready_clr));
	if (hw->irq_enable)
		writel(0, avd_apple_reg(apple, hw->irq_enable));
}

static unsigned int avd_apple_max_inflight(struct avd_dev *avd)
{
	/*
	 * Every frame in VP->PP flight owns one hardware instruction FIFO
	 * (EXEC bits 7:4), so the FIFO count bounds the frames in flight:
	 * 15 on v3+ tier 1 parts, 7 on T8103 and T8140.
	 */
	return min_t(unsigned int, AVD_MAX_FRAMES, avd->variant->fifo_slots ?: 1);
}

static int avd_apple_tx_notify(struct avd_apple *apple, u32 address, bool abort)
{
	const struct avd_apple_hw *hw = apple->hw;

	if (hw->transport == AVD_APPLE_TRANSPORT_MBOX128) {
		if (!(readl(avd_apple_reg(apple, hw->tx_status)) & hw->tx_status_mask))
			return -EBUSY;
		writeq(address, avd_apple_reg(apple, hw->notify));
		writeq(0, avd_apple_reg(apple, hw->notify + 8));
		return 0;
	}
	if (abort) {
		if (readl(avd_apple_reg(apple, hw->abort_status)) & hw->tx_status_mask)
			return -EBUSY;
		writel(address, avd_apple_reg(apple, hw->abort_notify));
		return 0;
	}
	if (readl(avd_apple_reg(apple, hw->tx_status)) & hw->tx_status_mask)
		return -EBUSY;
	writel(address, avd_apple_reg(apple, hw->notify));
	return 0;
}

static int avd_apple_send(struct avd_dev *avd, const u32 cmd[24])
{
	struct avd_apple *apple = avd->backend_priv;
	const struct avd_apple_hw *hw = apple->hw;
	u32 address = avd_apple_slot_offset(hw->inbox_base, apple->producer);
	unsigned int i;
	int ret;

	if (hw->transport == AVD_APPLE_TRANSPORT_MBOX128 &&
	    avd_inbox_full(apple->producer, apple->consumer))
		return -EBUSY;
	for (i = 0; i < 24; i++)
		writel(cmd[i], avd_apple_reg(apple, address + i * 4));
	/* MMIO commands and coherent fp payload precede the mailbox doorbell. */
	wmb();
	ret = avd_apple_tx_notify(apple, address, false);
	if (ret)
		return ret;
	apple->producer = (apple->producer + 1) & 7;
	return 0;
}

static int avd_apple_session_start(struct avd_ctx *ctx)
{
	u32 cmd[24] = {};

	if (avd_apple_session_command(cmd, ctx->client_id,
				      AVD_APPLE_CMD_START_SESSION, 0, 0))
		return -EINVAL;
	return avd_apple_send(ctx->dev, cmd);
}

static void avd_apple_session_stop(struct avd_ctx *ctx)
{
	u32 cmd[24] = {};

	if (avd_apple_session_command(cmd, ctx->client_id,
				      AVD_APPLE_CMD_STOP_SESSION, 0, 0))
		return;
	if (avd_apple_send(ctx->dev, cmd))
		dev_warn(ctx->dev->dev, "session stop inbox full\n");
}

static void avd_apple_abort(struct avd_ctx *ctx)
{
	struct avd_apple *apple = ctx->dev->backend_priv;
	const struct avd_apple_hw *hw = apple->hw;
	u32 cmd[24] = {};
	unsigned int i;

	if (avd_apple_session_command(cmd, ctx->client_id,
				      AVD_APPLE_CMD_ABORT, 0, 0))
		return;
	for (i = 0; i < AVD_APPLE_ABORT_WORDS; i++)
		writel(cmd[i], avd_apple_reg(apple, hw->abort_base + i * 4));
	/* Flush abort payload words to DMEM before ringing the abort doorbell. */
	wmb();
	/* Core follows abort with reset before returning any DMA buffer. */
	avd_apple_tx_notify(apple, hw->abort_base, true);
}

static int avd_apple_set_property(struct avd_ctx *ctx, u32 property, u32 value)
{
	u32 cmd[24] = {};

	if (avd_apple_session_command(cmd, ctx->client_id,
				      AVD_APPLE_CMD_SET_PROPERTY,
				      property, value))
		return -EINVAL;
	return avd_apple_send(ctx->dev, cmd);
}

static int avd_apple_submit(struct avd_dev *avd, struct avd_frame *f)
{
	struct avd_apple *apple = avd->backend_priv;
	const struct avd_codec_frame_ops *ops = f->ctx->coded_fmt_desc->frame_ops;
	u32 selector, work_seq_mod;
	int ret;

	if (!ops || !ops->pack_cmd || !f->fp || !f->fp->cpu ||
	    f->fp->size < 8 || f->ctx->client_id >= 1024)
		return -EOPNOTSUPP;
	work_seq_mod = (apple && apple->hw && apple->hw->work_seq_mod) ?
		       apple->hw->work_seq_mod : 4;
	selector = get_unaligned_le32(f->fp->cpu + 4) & 0xf;
	ret = avd_apple_decode_prefix(f, f->ctx->client_id, selector,
				      f->seq % work_seq_mod);
	if (ret)
		return ret;
	ret = ops->pack_cmd(f->ctx, f);
	if (ret)
		return ret;
	return avd_apple_send(avd, f->cmd);
}

bool avd_apple_complete_reply(struct avd_dev *avd,
			      const struct avd_apple_reply *reply)
{
	unsigned long flags;
	unsigned int i;
	bool accepted = false;

	spin_lock_irqsave(&avd->queue_lock, flags);
	for (i = 0; i < AVD_MAX_FRAMES; i++) {
		struct avd_frame *f = &avd->frames[i];

		if (f->state == AVD_FRAME_SUBMITTED && f->ctx &&
		    f->frame_num == reply->frame &&
		    f->ctx->client_id == reply->client) {
			dma_rmb();
			accepted = avd_slot_complete(f, f->tag, reply->status);
			break;
		}
	}
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	return accepted;
}

static bool avd_apple_rx_pop(struct avd_apple *apple, u32 *addr)
{
	const struct avd_apple_hw *hw = apple->hw;
	u32 status = readl(avd_apple_reg(apple, hw->receive_status));

	if (hw->transport == AVD_APPLE_TRANSPORT_MBOX128) {
		u64 lo;

		if (!(status & hw->receive_mask))
			return false;
		lo = readq(avd_apple_reg(apple, hw->receive));
		(void)readq(avd_apple_reg(apple, hw->receive + 8));
		*addr = (u32)lo;
		return true;
	}
	if (status & hw->receive_mask)
		return false;
	*addr = readl(avd_apple_reg(apple, hw->receive));
	if (hw->receive_ack)
		writel(hw->receive_ack_value, avd_apple_reg(apple, hw->receive_ack));
	return true;
}

static irqreturn_t avd_apple_irq(struct avd_dev *avd)
{
	struct avd_apple *apple = avd->backend_priv;
	const struct avd_apple_hw *hw = apple->hw;
	unsigned int budget = AVD_APPLE_SHADOW_SIZE;
	bool completed = false;
	u32 addr;

	while (budget--) {
		unsigned int next = (apple->shadow_write + 1) & 63;

		if (next == apple->shadow_read)
			break;
		if (!avd_apple_rx_pop(apple, &addr))
			break;
		apple->shadow[apple->shadow_write] = addr;
		apple->shadow_write = next;
	}
	while (apple->shadow_read != apple->shadow_write) {
		u32 record[AVD_APPLE_RESULT_WORDS];
		struct avd_apple_reply reply;
		unsigned int i;
		int ret;

		addr = apple->shadow[apple->shadow_read];
		apple->shadow_read = (apple->shadow_read + 1) & 63;
		if (!avd_apple_result_offset_valid(addr, hw->dmem, hw->dmem_size))
			continue;
		for (i = 0; i < AVD_APPLE_RESULT_WORDS; i++)
			record[i] = readl(avd_apple_reg(apple, addr + i * 4));
		ret = avd_apple_parse_reply(record, ARRAY_SIZE(record), &hw->reply, &reply);
		if (ret == -ENOMSG && avd_apple_reply_is_cmd_ack(reply.type)) {
			if (hw->transport == AVD_APPLE_TRANSPORT_MBOX128 &&
			    apple->consumer != apple->producer)
				apple->consumer = (apple->consumer + 1) & 7;
			continue;
		}
		if (ret)
			continue;
		if (avd_apple_complete_reply(avd, &reply))
			completed = true;
	}
	if (completed)
		mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	return IRQ_HANDLED;
}

const struct avd_backend_ops avd_apple_backend = {
	.name = "apple-mcpu",
	.probe = avd_apple_probe,
	.boot = avd_apple_boot,
	.shutdown = avd_apple_shutdown,
	.max_inflight = avd_apple_max_inflight,
	.session_start = avd_apple_session_start,
	.session_stop = avd_apple_session_stop,
	.submit = avd_apple_submit,
	.abort = avd_apple_abort,
	.set_property = avd_apple_set_property,
	.irq = avd_apple_irq,
	.suspend = avd_pm_backend_suspend,
	.resume = avd_pm_backend_resume,
};
