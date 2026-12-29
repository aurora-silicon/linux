// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for hci_bcm4377 transport and recovery. Built as part of
 * hci_bcm4377.c, so the tests reach its static helpers. They run without
 * the radio: BAR0 and the shared ring state are plain kernel memory.
 */
#include <kunit/test.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/sched/signal.h>
#include <linux/vmalloc.h>

#define BCM4377_TEST_BAR0_SIZE 0x200

struct bcm4377_test_ctx {
	struct bcm4377_data *bcm4377;
	struct pci_dev *pdev;
};

static int bcm4377_test_init(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->pdev = kunit_kzalloc(test, sizeof(*ctx->pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->pdev);
	ctx->pdev->dev.init_name = "bcm4377-kunit";
	ctx->bcm4377 = kunit_kzalloc(test, sizeof(*ctx->bcm4377), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->bcm4377);
	ctx->bcm4377->pdev = ctx->pdev;
	ctx->bcm4377->ring_state =
		kunit_kzalloc(test, sizeof(*ctx->bcm4377->ring_state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->bcm4377->ring_state);
	ctx->bcm4377->bar0 = (void __iomem *)kunit_kzalloc(test, BCM4377_TEST_BAR0_SIZE,
							   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (void __force *)ctx->bcm4377->bar0);
	spin_lock_init(&ctx->bcm4377->sleep_lock);
	init_waitqueue_head(&ctx->bcm4377->event);
	test->priv = ctx;
	return 0;
}

/*
 * The slot the host fills comes from its own producer index: whatever the
 * device leaves in the shared head, the entry lands inside the ring.
 */
static void bcm4377_enqueue_uses_host_head_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ring = &bcm4377->hci_h2d_ring;
	const size_t slot = sizeof(struct bcm4377_xfer_ring_entry) + 16;
	const size_t guard = slot;
	struct bcm4377_xfer_ring_entry *entry;
	u8 data[8], *buf;
	size_t i;

	ring->ring_id = BCM4377_XFER_RING_HCI_H2D;
	ring->n_entries = 4;
	ring->payload_size = 16;
	ring->sync = true;
	spin_lock_init(&ring->lock);
	buf = kunit_kzalloc(test, ring->n_entries * slot + guard, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	ring->ring = buf;
	memset(data, 0x5a, sizeof(data));

	/* A head one past the last slot, as the device could write it. */
	bcm4377->ring_state->xfer_ring_head[ring->ring_id] = cpu_to_le16(4);
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, data, sizeof(data), false), 0);

	for (i = 0; i < guard; i++)
		KUNIT_EXPECT_EQ(test, buf[ring->n_entries * slot + i], 0);
	entry = (void *)buf;
	KUNIT_EXPECT_EQ(test, le16_to_cpu(entry->len), sizeof(data));
	KUNIT_EXPECT_EQ(test, entry->flags, BCM4377_XFER_RING_FLAG_PAYLOAD_IN_FOOTER);
	KUNIT_EXPECT_EQ(test, ring->head, 1);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(bcm4377->ring_state->xfer_ring_head[ring->ring_id]), 1);

	/* A far-off value written later does not move the next slot either. */
	bcm4377->ring_state->xfer_ring_head[ring->ring_id] = cpu_to_le16(0xffff);
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, data, sizeof(data), false), 0);
	entry = (void *)(buf + slot);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(entry->len), sizeof(data));
	KUNIT_EXPECT_EQ(test, ring->head, 2);
	for (i = 0; i < guard; i++)
		KUNIT_EXPECT_EQ(test, buf[ring->n_entries * slot + i], 0);
}

/*
 * An event whose payload sits in the completion entry's footer can be no
 * longer than that footer; a longer one is dropped and the ring moves on.
 */
static void bcm4377_footer_event_len_test(struct kunit *test)
{
	static const u32 lens[] = { 9, 0xfffffff8, 0xffffffff, 8 };
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ring = &bcm4377->hci_d2h_ring;
	struct bcm4377_completion_ring_entry *entry;
	struct bcm4377_completion_ring cring = {
		.ring_id = BCM4377_EVENT_RING_HCI_ACL,
		.payload_size = 8,
		.n_entries = 2,
		.transfer_rings = BIT(BCM4377_XFER_RING_HCI_D2H),
	};
	size_t i;

	ring->ring_id = BCM4377_XFER_RING_HCI_D2H;
	ring->n_entries = 8;
	ring->virtual = true;
	ring->enabled = true;
	spin_lock_init(&ring->lock);
	/* Room past the footer, so a missing check reads this, not a neighbour. */
	cring.ring = kunit_kzalloc(test, 2 * (sizeof(*entry) + cring.payload_size) + 64,
				   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cring.ring);
	entry = cring.ring;
	entry->ring_id = cpu_to_le16(BCM4377_XFER_RING_HCI_D2H);
	entry->flags = BCM4377_XFER_RING_FLAG_PAYLOAD_IN_FOOTER;

	/* No HCI device: an accepted frame is freed by hci_recv_frame(). */
	for (i = 0; i < ARRAY_SIZE(lens); i++) {
		entry->len = cpu_to_le32(lens[i]);
		bcm4377_handle_completion(bcm4377, &cring, 0);
		KUNIT_EXPECT_EQ(test, ring->head, i + 1);
	}
}

/*
 * BCM4388 returns separate ID and transport arrays for Read Local Supported
 * Codecs v2; verify re-interleaving against a live BCM4388 capture.
 */
static void bcm4377_fixup_codecs_v2_bcm4388_test(struct kunit *test)
{
	static const u8 raw[] = {
		HCI_EV_CMD_COMPLETE, 0x19, 0x01, 0x0d, 0x10,
		0x00, 0x07,
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
		0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x04,
		0x01,
		0x75, 0x00, 0x10, 0x00,
		0x02,
	};
	static const u8 expected[] = {
		HCI_EV_CMD_COMPLETE, 0x19, 0x01, 0x0d, 0x10,
		0x00, 0x07,
		0x00, 0x02, 0x01, 0x02, 0x02, 0x02, 0x03, 0x02,
		0x04, 0x02, 0x05, 0x02, 0x06, 0x04,
		0x01,
		0x75, 0x00, 0x10, 0x00, 0x02,
	};
	struct sk_buff *skb;

	skb = bt_skb_alloc(sizeof(raw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	memcpy(skb_put(skb, sizeof(raw)), raw, sizeof(raw));

	bcm4377_fixup_codecs_v2(skb);
	KUNIT_EXPECT_EQ(test, skb->len, sizeof(expected));
	KUNIT_EXPECT_EQ(test, memcmp(skb->data, expected, sizeof(expected)), 0);
	kfree_skb(skb);
}

static void bcm4377_fixup_codecs_v2_multi_vendor_test(struct kunit *test)
{
	static const u8 raw[] = {
		HCI_EV_CMD_COMPLETE, 0x14, 0x01, 0x0d, 0x10,
		0x00, 0x02,
		0x05, 0x06,
		0x02, 0x04,
		0x02,
		0x75, 0x00, 0x10, 0x00,
		0x4c, 0x00, 0x01, 0x02,
		0x02, 0x04,
	};
	static const u8 expected[] = {
		HCI_EV_CMD_COMPLETE, 0x14, 0x01, 0x0d, 0x10,
		0x00, 0x02,
		0x05, 0x02, 0x06, 0x04,
		0x02,
		0x75, 0x00, 0x10, 0x00, 0x02,
		0x4c, 0x00, 0x01, 0x02, 0x04,
	};
	struct sk_buff *skb;

	skb = bt_skb_alloc(sizeof(raw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	memcpy(skb_put(skb, sizeof(raw)), raw, sizeof(raw));

	bcm4377_fixup_codecs_v2(skb);
	KUNIT_EXPECT_EQ(test, skb->len, sizeof(expected));
	KUNIT_EXPECT_EQ(test, memcmp(skb->data, expected, sizeof(expected)), 0);
	kfree_skb(skb);
}

static void bcm4377_fixup_codecs_v2_ignored_test(struct kunit *test)
{
	static const u8 err_status[] = {
		HCI_EV_CMD_COMPLETE, 0x08, 0x01, 0x0d, 0x10,
		0x12, 0x01, 0x05, 0x02, 0x00,
	};
	static const u8 other_opcode[] = {
		HCI_EV_CMD_COMPLETE, 0x08, 0x01, 0x0b, 0x10,
		0x00, 0x01, 0x05, 0x02, 0x00,
	};
	static const u8 truncated_skb[] = {
		HCI_EV_CMD_COMPLETE, 0x19, 0x01, 0x0d, 0x10,
		0x00, 0x07, 0x00, 0x01, 0x02,
	};
	static const u8 truncated_plen[] = {
		HCI_EV_CMD_COMPLETE, 0x08, 0x01, 0x0d, 0x10,
		0x00, 0x07, 0x00, 0x01, 0x02,
	};
	static const u8 empty_codecs[] = {
		HCI_EV_CMD_COMPLETE, 0x06, 0x01, 0x0d, 0x10,
		0x00, 0x00, 0x00,
	};
	static const struct {
		const u8 *data;
		size_t len;
	} cases[] = {
		{ err_status, sizeof(err_status) },
		{ other_opcode, sizeof(other_opcode) },
		{ truncated_skb, sizeof(truncated_skb) },
		{ truncated_plen, sizeof(truncated_plen) },
		{ empty_codecs, sizeof(empty_codecs) },
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct sk_buff *skb = bt_skb_alloc(cases[i].len, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, skb);
		memcpy(skb_put(skb, cases[i].len), cases[i].data, cases[i].len);
		bcm4377_fixup_codecs_v2(skb);
		KUNIT_EXPECT_EQ(test, skb->len, cases[i].len);
		KUNIT_EXPECT_EQ(test, memcmp(skb->data, cases[i].data, cases[i].len), 0);
		kfree_skb(skb);
	}
}

struct bcm4377_kunit_cfg {
	u32 regs[64];
	bool absent;
	int ro_offset;
};

static int bcm4377_kunit_cfg_read(struct pci_bus *bus, unsigned int devfn,
				  int where, int size, u32 *val)
{
	struct bcm4377_kunit_cfg *cfg = bus->sysdata;
	u32 word;

	if (where < 0 || where + size > sizeof(cfg->regs))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	if (cfg->absent) {
		*val = size == 1 ? 0xff : (size == 2 ? 0xffff : 0xffffffff);
		return PCIBIOS_SUCCESSFUL;
	}
	word = cfg->regs[where / 4];
	if (size == 1)
		*val = (word >> ((where & 3) * 8)) & 0xff;
	else if (size == 2)
		*val = (word >> ((where & 2) * 8)) & 0xffff;
	else
		*val = word;
	return PCIBIOS_SUCCESSFUL;
}

static int bcm4377_kunit_cfg_write(struct pci_bus *bus, unsigned int devfn,
				   int where, int size, u32 val)
{
	struct bcm4377_kunit_cfg *cfg = bus->sysdata;
	u32 shift, mask, word;

	if (where < 0 || where + size > sizeof(cfg->regs))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	if (cfg->absent)
		return PCIBIOS_SUCCESSFUL;
	if (cfg->ro_offset && where == cfg->ro_offset)
		return PCIBIOS_SUCCESSFUL;
	if (size == 4) {
		cfg->regs[where / 4] = val;
		return PCIBIOS_SUCCESSFUL;
	}
	if (size == 2 && !(where & 1)) {
		shift = (where & 2) * 8;
		mask = 0xffffU << shift;
	} else if (size == 1) {
		shift = (where & 3) * 8;
		mask = 0xffU << shift;
	} else {
		return PCIBIOS_BAD_REGISTER_NUMBER;
	}
	word = cfg->regs[where / 4];
	cfg->regs[where / 4] = (word & ~mask) | ((val << shift) & mask);
	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops bcm4377_kunit_pci_ops = {
	.read = bcm4377_kunit_cfg_read,
	.write = bcm4377_kunit_cfg_write,
};

static void bcm4377_kunit_vfree(void *ptr)
{
	vfree(ptr);
}

static struct bcm4377_kunit_cfg *bcm4377_test_attach_pci(struct kunit *test,
							 struct bcm4377_data *bcm4377)
{
	struct bcm4377_kunit_cfg *cfg;
	struct pci_bus *bus;
	struct pci_dev *pdev = bcm4377->pdev;

	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	KUNIT_ASSERT_NOT_NULL(test, bus);

	cfg->regs[PCI_VENDOR_ID / 4] =
		PCI_VENDOR_ID_BROADCOM | ((u32)BCM4388_DEVICE_ID << 16);
	cfg->regs[PCI_COMMAND / 4] = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;

	bus->ops = &bcm4377_kunit_pci_ops;
	bus->sysdata = cfg;
	pdev->bus = bus;
	pdev->devfn = PCI_DEVFN(0, 1);
	pdev->vendor = PCI_VENDOR_ID_BROADCOM;
	pdev->device = BCM4388_DEVICE_ID;
	dev_set_drvdata(&pdev->dev, bcm4377);
	bcm4377->hw = &bcm4377_hw_variants[BCM4388];
	return cfg;
}

static void bcm4377_mmio_ready_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, ctx->bcm4377);

	KUNIT_EXPECT_TRUE(test, bcm4377_mmio_ready(ctx->pdev));

	cfg->absent = true;
	KUNIT_EXPECT_FALSE(test, bcm4377_mmio_ready(ctx->pdev));
	cfg->absent = false;

	cfg->regs[PCI_COMMAND / 4] = 0;
	KUNIT_EXPECT_FALSE(test, bcm4377_mmio_ready(ctx->pdev));

	cfg->regs[PCI_COMMAND / 4] = 0xffff;
	KUNIT_EXPECT_FALSE(test, bcm4377_mmio_ready(ctx->pdev));
}

static void bcm4377_resume_absent_skips_bar0_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);

	cfg->absent = true;
	bcm4377->quiesced = true;
	bcm4377->resume_powered = true;
	/* NULL BAR0 ensures any unguarded MMIO access faults the test. */
	bcm4377->bar0 = NULL;

	KUNIT_EXPECT_EQ(test, bcm4377_resume(&ctx->pdev->dev), -ENODEV);
	KUNIT_EXPECT_FALSE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_powered);
}

static void bcm4377_resume_mmio_disabled_skips_bar0_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);

	cfg->regs[PCI_COMMAND / 4] = 0;
	bcm4377->quiesced = true;
	bcm4377->resume_powered = true;
	bcm4377->bar0 = NULL;

	KUNIT_EXPECT_EQ(test, bcm4377_resume(&ctx->pdev->dev), -ENODEV);
	KUNIT_EXPECT_FALSE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_powered);
}

static void bcm4377_read_rom_ready_guards_bar2_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	bool ready = true;

	/* NULL BAR2 ensures any unguarded MMIO read faults the test. */
	bcm4377->bar2 = NULL;

	cfg->absent = true;
	KUNIT_EXPECT_EQ(test, bcm4377_read_rom_ready(bcm4377, "absent", &ready), -EIO);
	cfg->absent = false;

	cfg->regs[PCI_COMMAND / 4] = 0;
	KUNIT_EXPECT_EQ(test, bcm4377_read_rom_ready(bcm4377, "no-mmio", &ready), -EIO);
}

static void bcm4377_read_rom_ready_cold_rom_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	size_t bar2_sz = bcm4377->hw->bar2_offset + BCM4377_BAR2_RTI_STATUS + sizeof(u32);
	bool ready = false;
	void *bar2;

	bar2 = vzalloc(bar2_sz);
	KUNIT_ASSERT_NOT_NULL(test, bar2);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bcm4377_kunit_vfree, bar2), 0);
	bcm4377->bar2 = (void __iomem *)bar2;

	KUNIT_EXPECT_EQ(test, bcm4377_read_rom_ready(bcm4377, "cold", &ready), 0);
	KUNIT_EXPECT_TRUE(test, ready);
	KUNIT_EXPECT_EQ(test, cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4],
			bcm4377->hw->bar0_window1);
}

static void bcm4377_clamp_acl_mtu_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct hci_dev *hdev;

	hdev = kunit_kzalloc(test, sizeof(*hdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hdev);
	hci_set_drvdata(hdev, ctx->bcm4377);

	hdev->acl_mtu = 2586;
	hdev->le_mtu = 251;
	bcm4377_clamp_acl_mtu(hdev);
	KUNIT_EXPECT_EQ(test, hdev->acl_mtu, 2586);
	KUNIT_EXPECT_EQ(test, hdev->le_mtu, 251);

	hdev->acl_mtu = BCM4377_MAX_ACL_SIZE;
	hdev->le_mtu = BCM4377_MAX_ACL_SIZE;
	bcm4377_clamp_acl_mtu(hdev);
	KUNIT_EXPECT_EQ(test, hdev->acl_mtu, BCM4377_MAX_ACL_SIZE);
	KUNIT_EXPECT_EQ(test, hdev->le_mtu, BCM4377_MAX_ACL_SIZE);

	hdev->acl_mtu = BCM4377_MAX_ACL_SIZE + 1;
	hdev->le_mtu = 8192;
	bcm4377_clamp_acl_mtu(hdev);
	KUNIT_EXPECT_EQ(test, hdev->acl_mtu, BCM4377_MAX_ACL_SIZE);
	KUNIT_EXPECT_EQ(test, hdev->le_mtu, BCM4377_MAX_ACL_SIZE);
}

/*
 * An event arriving for a disabled transfer ring must be ignored without
 * advancing the host head, shared ring_state, or ringing the doorbell.
 */
static void bcm4377_handle_event_disabled_ring_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ring = &bcm4377->hci_d2h_ring;
	u8 payload[8] = { 0 };

	ring->ring_id = BCM4377_XFER_RING_HCI_D2H;
	ring->doorbell = BCM4377_DOORBELL_HCI_D2H;
	ring->n_entries = 8;
	ring->virtual = true;
	ring->enabled = false;
	spin_lock_init(&ring->lock);

	bcm4377_handle_event(bcm4377, ring, 0,
			     BCM4377_XFER_RING_FLAG_PAYLOAD_IN_FOOTER,
			     HCI_EVENT_PKT, payload, sizeof(payload),
			     sizeof(payload));

	KUNIT_EXPECT_EQ(test, ring->head, 0);
	KUNIT_EXPECT_EQ(test,
			le16_to_cpu(bcm4377->ring_state->xfer_ring_head[ring->ring_id]),
			0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_DOORBELL), 0U);
}

/*
 * If enqueueing the CREATE_XFER_RING control message fails, the transfer ring
 * must stay disabled with head 0 and no doorbell write.
 */
static void bcm4377_create_transfer_ring_enqueue_error_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ctrl = &bcm4377->control_h2d_ring;
	struct bcm4377_transfer_ring *ring = &bcm4377->hci_d2h_ring;
	int ret;

	/* Make control_h2d_ring full so bcm4377_enqueue() fails immediately. */
	ctrl->ring_id = BCM4377_XFER_RING_CONTROL;
	ctrl->payload_size = BCM4377_CONTROL_MSG_SIZE;
	ctrl->allow_wait = true;
	ctrl->n_entries = 4;
	ctrl->head = 3;
	spin_lock_init(&ctrl->lock);
	bcm4377->ring_state->xfer_ring_tail[ctrl->ring_id] = cpu_to_le16(0);

	ring->ring_id = BCM4377_XFER_RING_HCI_D2H;
	ring->doorbell = BCM4377_DOORBELL_HCI_D2H;
	ring->virtual = true;
	ring->n_entries = 16;
	spin_lock_init(&ring->lock);

	ret = bcm4377_create_transfer_ring(bcm4377, ring);

	KUNIT_EXPECT_LT(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, ring->enabled);
	KUNIT_EXPECT_EQ(test, ring->head, 0);
	KUNIT_EXPECT_EQ(test,
			le16_to_cpu(bcm4377->ring_state->xfer_ring_head[ring->ring_id]),
			0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_DOORBELL), 0U);
}

struct bcm4377_kunit_ctrl_responder {
	struct bcm4377_data *bcm4377;
	u16 fail_create_xfer_ring_id;
	u16 destroyed_xfer_rings[8];
	size_t n_destroyed_xfer_rings;
};

static void bcm4377_kunit_stop_kthread(void *data)
{
	kthread_stop(data);
}

static int bcm4377_kunit_ctrl_responder_fn(void *data)
{
	struct bcm4377_kunit_ctrl_responder *resp = data;
	struct bcm4377_data *bcm4377 = resp->bcm4377;
	struct bcm4377_transfer_ring *ctrl = &bcm4377->control_h2d_ring;
	const size_t slot = sizeof(struct bcm4377_xfer_ring_entry) + ctrl->payload_size;
	u16 tail = 0;

	while (!kthread_should_stop()) {
		struct bcm4377_xfer_ring_entry *entry;
		const u8 *payload;
		u16 raw_msgid;
		u8 msg_type;
		bool ack = true;
		unsigned long flags;

		spin_lock_irqsave(&ctrl->lock, flags);
		if (tail == ctrl->head) {
			spin_unlock_irqrestore(&ctrl->lock, flags);
			usleep_range(500, 1000);
			continue;
		}

		entry = ctrl->ring + tail * slot;
		payload = ctrl->ring + tail * slot + sizeof(*entry);
		raw_msgid = le16_to_cpu(entry->id);
		msg_type = payload[0];

		if (msg_type == BCM4377_CONTROL_MSG_CREATE_XFER_RING) {
			const struct bcm4377_create_transfer_ring_msg *msg =
				(const void *)payload;

			if (le16_to_cpu(msg->ring_id) == resp->fail_create_xfer_ring_id)
				ack = false;
		} else if (msg_type == BCM4377_CONTROL_MSG_DESTROY_XFER_RING) {
			const struct bcm4377_destroy_transfer_ring_msg *msg =
				(const void *)payload;

			if (resp->n_destroyed_xfer_rings <
			    ARRAY_SIZE(resp->destroyed_xfer_rings))
				resp->destroyed_xfer_rings[resp->n_destroyed_xfer_rings++] =
					le16_to_cpu(msg->ring_id);
		}

		tail = (tail + 1) % ctrl->n_entries;
		bcm4377->ring_state->xfer_ring_tail[ctrl->ring_id] = cpu_to_le16(tail);
		spin_unlock_irqrestore(&ctrl->lock, flags);

		if (ack)
			bcm4377_handle_ack(bcm4377, ctrl, raw_msgid);
	}

	return 0;
}

static void bcm4377_test_init_cring(struct kunit *test,
				    struct bcm4377_completion_ring *ring,
				    enum bcm4377_completion_ring_id id)
{
	ring->ring_id = id;
	ring->n_entries = 4;
	ring->ring = kunit_kzalloc(test,
				   ring->n_entries *
					   sizeof(struct bcm4377_completion_ring_entry),
				   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->ring);
}

/*
 * When creating hci_d2h_ring fails in bcm4377_hci_open_rings(), unwind must
 * destroy hci_h2d_ring (not the uncreated hci_d2h_ring) and disable it.
 */
static void bcm4377_hci_open_rings_d2h_fail_unwind_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ctrl = &bcm4377->control_h2d_ring;
	struct bcm4377_kunit_ctrl_responder *resp;
	struct task_struct *task;
	size_t ctrl_slot;
	int ret;

	resp = kunit_kzalloc(test, sizeof(*resp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, resp);

	ctrl->ring_id = BCM4377_XFER_RING_CONTROL;
	ctrl->doorbell = BCM4377_DOORBELL_CONTROL;
	ctrl->payload_size = BCM4377_CONTROL_MSG_SIZE;
	ctrl->allow_wait = true;
	ctrl->n_entries = 32;
	spin_lock_init(&ctrl->lock);
	ctrl_slot = sizeof(struct bcm4377_xfer_ring_entry) + ctrl->payload_size;
	ctrl->ring = kunit_kzalloc(test, ctrl->n_entries * ctrl_slot, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl->ring);
	ctrl->events = kunit_kcalloc(test, ctrl->n_entries, sizeof(*ctrl->events),
				     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl->events);

	bcm4377_test_init_cring(test, &bcm4377->hci_acl_ack_ring,
				BCM4377_ACK_RING_HCI_ACL);
	bcm4377_test_init_cring(test, &bcm4377->hci_acl_event_ring,
				BCM4377_EVENT_RING_HCI_ACL);
	bcm4377_test_init_cring(test, &bcm4377->sco_ack_ring,
				BCM4377_ACK_RING_SCO);
	bcm4377_test_init_cring(test, &bcm4377->sco_event_ring,
				BCM4377_EVENT_RING_SCO);

	bcm4377->hci_h2d_ring.ring_id = BCM4377_XFER_RING_HCI_H2D;
	bcm4377->hci_h2d_ring.doorbell = BCM4377_DOORBELL_HCI_H2D;
	bcm4377->hci_h2d_ring.n_entries = 16;
	spin_lock_init(&bcm4377->hci_h2d_ring.lock);

	bcm4377->hci_d2h_ring.ring_id = BCM4377_XFER_RING_HCI_D2H;
	bcm4377->hci_d2h_ring.doorbell = BCM4377_DOORBELL_HCI_D2H;
	bcm4377->hci_d2h_ring.virtual = true;
	bcm4377->hci_d2h_ring.n_entries = 16;
	spin_lock_init(&bcm4377->hci_d2h_ring.lock);

	resp->bcm4377 = bcm4377;
	resp->fail_create_xfer_ring_id = BCM4377_XFER_RING_HCI_D2H;

	task = kthread_run(bcm4377_kunit_ctrl_responder_fn, resp,
			   "bcm4377-kunit-ctrl");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, bcm4377_kunit_stop_kthread,
						  task),
			0);

	ret = bcm4377_hci_open_rings(bcm4377);
	kunit_release_action(test, bcm4377_kunit_stop_kthread, task);

	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_ASSERT_EQ(test, resp->n_destroyed_xfer_rings, 1U);
	KUNIT_EXPECT_EQ(test, resp->destroyed_xfer_rings[0],
			BCM4377_XFER_RING_HCI_H2D);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_h2d_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_d2h_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->sco_event_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->sco_ack_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_acl_event_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_acl_ack_ring.enabled);
}

/*
 * Hibernation restore must block the MSI handler before resume_device_irqs()
 * unmasks interrupts, because the frozen image's rings do not match the
 * controller and private BAR windows may be unprogrammed until rebind.
 */
static void bcm4377_restore_noirq_blocks_irq_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP is disabled");

	bcm4377_test_attach_pci(test, bcm4377);
	/* NULL BAR2 ensures any unblocked bcm4377_irq() MMIO read faults. */
	bcm4377->bar2 = NULL;

	KUNIT_ASSERT_NOT_NULL(test, bcm4377_ops.restore_noirq);
	KUNIT_EXPECT_EQ(test, bcm4377_ops.restore_noirq(&ctx->pdev->dev), 0);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_EQ(test, bcm4377_irq(0, bcm4377), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, atomic_read(&bcm4377->irq_count), 0);
}

/*
 * bcm4377_restore() must keep IRQs blocked and clear stale sleep-tracking
 * state so neither a pending MSI nor a high-window radio (where rebind is
 * skipped) touches stale rings or BAR2.
 */
static void bcm4377_restore_blocks_irq_and_clears_state_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;

	bcm4377_test_attach_pci(test, bcm4377);
	bcm4377->bar2 = NULL;
	bcm4377->quiesced = true;
	bcm4377->hci_quiesced = true;
	WRITE_ONCE(bcm4377->unquiesce_pending, true);
	bcm4377->windows_reset = true;
	bcm4377->rom_ready = true;
	bcm4377->dark_held = true;
	bcm4377->resume_powered = true;
	WRITE_ONCE(bcm4377->setup_retry_blocked, true);

	KUNIT_EXPECT_EQ(test, bcm4377_restore(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_FALSE(test, bcm4377->dark_held);
	KUNIT_EXPECT_FALSE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_quiesced);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->unquiesce_pending));
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_powered);
	KUNIT_EXPECT_FALSE(test, bcm4377->windows_reset);
	KUNIT_EXPECT_FALSE(test, bcm4377->rom_ready);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->setup_retry_blocked));
	KUNIT_ASSERT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_EQ(test, bcm4377_irq(0, bcm4377), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, atomic_read(&bcm4377->irq_count), 0);
}

static void bcm4377_kunit_free_hdev(void *data)
{
	struct hci_dev *hdev = data;

	clear_bit(HCI_UP, &hdev->flags);
	hci_free_dev(hdev);
}

static struct hci_dev *bcm4377_test_attach_hci(struct kunit *test,
					       struct bcm4377_data *bcm4377)
{
	struct hci_dev *hdev = hci_alloc_dev();

	KUNIT_ASSERT_NOT_NULL(test, hdev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, bcm4377_kunit_free_hdev, hdev), 0);
	hci_set_drvdata(hdev, bcm4377);
	bcm4377->hdev = hdev;
	return hdev;
}

/* An open that won req_lock has already booted firmware, with rom_ready false. */
static void bcm4377_power_lost_after_open_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct hci_dev *hdev = bcm4377_test_attach_hci(test, bcm4377);

	bcm4377->bar2 = NULL;
	bcm4377->hci_h2d_ring.enabled = true;
	bcm4377->hci_h2d_ring.head = 3;
	set_bit(HCI_UP, &hdev->flags);

	KUNIT_EXPECT_EQ(test, bcm4377_recover_power_lost(bcm4377, false), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(HCI_UP, &hdev->flags));
	KUNIT_EXPECT_TRUE(test, bcm4377->hci_h2d_ring.enabled);
	KUNIT_EXPECT_EQ(test, bcm4377->hci_h2d_ring.head, 3);
	KUNIT_EXPECT_FALSE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_FALSE(test, bcm4377->rom_ready);
	KUNIT_EXPECT_FALSE(test, bcm4377->power_lost_booting);

	/* Closing again before the worker runs must also leave firmware alone. */
	clear_bit(HCI_UP, &hdev->flags);
	KUNIT_EXPECT_EQ(test, bcm4377_recover_power_lost(bcm4377, false), 0);
}

struct bcm4377_kunit_recovery {
	struct bcm4377_data *bcm4377;
	struct completion started;
	struct completion done;
	int ret;
};

static int bcm4377_kunit_recovery_fn(void *data)
{
	struct bcm4377_kunit_recovery *recovery = data;

	complete(&recovery->started);
	recovery->ret = bcm4377_recover_power_lost(recovery->bcm4377, false);
	complete(&recovery->done);
	return 0;
}

static void bcm4377_power_lost_serializes_open_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct hci_dev *hdev = bcm4377_test_attach_hci(test, bcm4377);
	struct bcm4377_kunit_recovery recovery = { .bcm4377 = bcm4377 };
	struct task_struct *task;
	unsigned long started, done;

	init_completion(&recovery.started);
	init_completion(&recovery.done);
	bcm4377->bar2 = NULL;
	bcm4377->needs_reset = true;
	hci_req_sync_lock(hdev);
	task = kthread_create(bcm4377_kunit_recovery_fn, &recovery, "bcm4377-recovery");
	if (IS_ERR(task)) {
		hci_req_sync_unlock(hdev);
		KUNIT_FAIL(test, "cannot start recovery thread");
		return;
	}
	get_task_struct(task);
	wake_up_process(task);
	started = wait_for_completion_timeout(&recovery.started, HZ);
	/* Model the open finishing while the deferred worker waits for req_lock. */
	bcm4377->needs_reset = false;
	set_bit(HCI_UP, &hdev->flags);
	hci_req_sync_unlock(hdev);
	done = wait_for_completion_timeout(&recovery.done, HZ);
	kthread_stop_put(task);

	KUNIT_EXPECT_NE(test, started, 0UL);
	KUNIT_EXPECT_NE(test, done, 0UL);
	KUNIT_EXPECT_EQ(test, recovery.ret, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(HCI_UP, &hdev->flags));
}

static int bcm4377_kunit_device_lock_fn(void *data)
{
	struct bcm4377_kunit_recovery *recovery = data;
	struct bcm4377_data *bcm4377 = recovery->bcm4377;

	/* The lock order used by suspend and unregister. */
	device_lock(&bcm4377->pdev->dev);
	complete(&recovery->started);
	hci_req_sync_lock(bcm4377->hdev);
	hci_req_sync_unlock(bcm4377->hdev);
	device_unlock(&bcm4377->pdev->dev);
	complete(&recovery->done);
	return 0;
}

static void bcm4377_open_reset_lock_contention_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct hci_dev *hdev = bcm4377_test_attach_hci(test, bcm4377);
	struct bcm4377_kunit_recovery recovery = { .bcm4377 = bcm4377 };
	struct task_struct *task;
	unsigned long started, done;
	int ret = 0;

	bcm4377_test_attach_pci(test, bcm4377);
	mutex_init(&ctx->pdev->dev.mutex);
	/* Advertise reset support; contention prevents any method from running. */
	ctx->pdev->reset_methods[0] = 1;
	bcm4377->needs_reset = true;
	init_completion(&recovery.started);
	init_completion(&recovery.done);
	hci_req_sync_lock(hdev);
	task = kthread_create(bcm4377_kunit_device_lock_fn, &recovery, "bcm4377-lock");
	if (IS_ERR(task)) {
		hci_req_sync_unlock(hdev);
		KUNIT_FAIL(test, "cannot start device lock thread");
		return;
	}
	get_task_struct(task);
	wake_up_process(task);
	started = wait_for_completion_timeout(&recovery.started, HZ);
	if (started)
		ret = bcm4377_hci_open(hdev);
	hci_req_sync_unlock(hdev);
	done = wait_for_completion_timeout(&recovery.done, HZ);
	kthread_stop_put(task);

	KUNIT_EXPECT_NE(test, started, 0UL);
	KUNIT_EXPECT_NE(test, done, 0UL);
	KUNIT_EXPECT_EQ(test, ret, -EAGAIN);
	KUNIT_EXPECT_TRUE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_FALSE(test, bcm4377->own_reset);
}

static void bcm4377_open_reset_removing_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct hci_dev *hdev = bcm4377_test_attach_hci(test, bcm4377);
	int ret;

	bcm4377_test_attach_pci(test, bcm4377);
	bcm4377->needs_reset = true;
	WRITE_ONCE(bcm4377->removing, true);
	hci_req_sync_lock(hdev);
	ret = bcm4377_hci_open(hdev);
	hci_req_sync_unlock(hdev);

	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_TRUE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_FALSE(test, bcm4377->own_reset);
}

static struct hci_dev *bcm4377_test_init_resume_recovery(struct kunit *test,
							 struct bcm4377_data *bcm4377)
{
	struct hci_dev *hdev = bcm4377_test_attach_hci(test, bcm4377);

	bcm4377_test_attach_pci(test, bcm4377);
	bcm4377->hw = &bcm4377_hw_variants[BCM4378];
	spin_lock_init(&bcm4377->resume_lock);
	INIT_WORK(&bcm4377->resume_work, bcm4377_resume_recovery_work);
	INIT_WORK(&bcm4377->power_lost_work, bcm4377_power_lost_work);
	INIT_DELAYED_WORK(&bcm4377->setup_retry_work, bcm4377_setup_retry_work);
	/* Nonzero sentinel lets bcm4377_queue_rebind() record hits without PCI rebind. */
	bcm4377->dma_window_base = 1;
	set_bit(HCI_UP, &hdev->flags);
	return hdev;
}

/*
 * After a deep sleep that takes the power-lost resume path, timeout recovery
 * must be unblocked once power_lost_work is queued, while still deferring
 * rebind until firmware boot finishes.
 */
static void bcm4377_resume_power_lost_unblocks_timeout_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct hci_dev *hdev = bcm4377_test_init_resume_recovery(test, bcm4377);
	int i;

	bcm4377->resume_epoch = 3;
	bcm4377->resume_armed = true;
	bcm4377->resume_guarded = true;

	bcm4377_resume_recovery_stop(bcm4377);
	KUNIT_EXPECT_TRUE(test, bcm4377->resume_blocked);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_armed);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_guarded);
	KUNIT_EXPECT_EQ(test, bcm4377->resume_epoch, 4ULL);

	/* Timeouts while suspended stay blocked. */
	bcm4377_hci_timeout(hdev);
	KUNIT_EXPECT_FALSE(test, test_bit(0, &bcm4377->reboot_reported));

	/* Hold req_lock so power_lost_work blocks at boot entry during the check. */
	hci_req_sync_lock(hdev);
	KUNIT_ASSERT_EQ(test, bcm4377_resume_power_lost(&ctx->pdev->dev, bcm4377), 0);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_blocked);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_guarded);
	KUNIT_EXPECT_TRUE(test, bcm4377->needs_reset);

	/* Let power_lost_work enter bcm4377_recover_power_lost() and block on req_lock. */
	for (i = 0; i < 200 && !READ_ONCE(bcm4377->power_lost_booting); i++)
		usleep_range(500, 1000);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->power_lost_booting));

	/* Timeout while firmware is still booting after sleep does not rebind. */
	bcm4377_hci_timeout(hdev);
	KUNIT_EXPECT_FALSE(test, test_bit(0, &bcm4377->reboot_reported));

	/* Model boot completion and drain power_lost_work cleanly. */
	bcm4377->needs_reset = false;
	hci_req_sync_unlock(hdev);
	flush_work(&bcm4377->power_lost_work);

	/* Ordinary runtime timeout recovery must work after deep sleep. */
	bcm4377_hci_timeout(hdev);
	KUNIT_EXPECT_TRUE(test, test_bit(0, &bcm4377->reboot_reported));
}

/*
 * bcm4377_resume_recovery_stop() must clear resume_guarded so a subsequent
 * sleep_finish/unblock restores ordinary timeout recovery, while sleep_finish
 * after a hot resume must not clobber active resume_armed/resume_guarded state,
 * and unblock must remain a no-op once device removal begins.
 */
static void bcm4377_resume_recovery_unblock_and_sleep_finish_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct hci_dev *hdev = bcm4377_test_init_resume_recovery(test, bcm4377);

	/* Exhausted guarded epoch entering suspend, then unwinding via sleep_finish. */
	bcm4377->resume_guarded = true;
	bcm4377->resume_armed = false;
	WRITE_ONCE(bcm4377->setup_retry_blocked, true);

	bcm4377_resume_recovery_stop(bcm4377);
	KUNIT_EXPECT_TRUE(test, bcm4377->resume_blocked);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_guarded);

	bcm4377_sleep_finish(&ctx->pdev->dev);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->setup_retry_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_blocked);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_guarded);

	bcm4377_hci_timeout(hdev);
	KUNIT_EXPECT_TRUE(test, test_bit(0, &bcm4377->reboot_reported));

	/* Hot resume followed by sleep_finish preserves resume_armed/resume_guarded. */
	bcm4377->resume_armed = true;
	bcm4377->resume_guarded = true;
	bcm4377_sleep_finish(&ctx->pdev->dev);
	KUNIT_EXPECT_FALSE(test, bcm4377->resume_blocked);
	KUNIT_EXPECT_TRUE(test, bcm4377->resume_armed);
	KUNIT_EXPECT_TRUE(test, bcm4377->resume_guarded);

	/* Removal keeps resume_blocked latched even if unblock is called. */
	WRITE_ONCE(bcm4377->removing, true);
	bcm4377_resume_recovery_stop(bcm4377);
	bcm4377_resume_recovery_unblock(bcm4377);
	KUNIT_EXPECT_TRUE(test, bcm4377->resume_blocked);
}

/*
 * Recreating a transfer ring after unacknowledged H2D frames must clear
 * ring->msgids (and any stale ring->events pointers) alongside bumping
 * ring->generation, so old unacked packets cannot exhaust message IDs.
 */
static void bcm4377_create_transfer_ring_resets_msgids_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ctrl = &bcm4377->control_h2d_ring;
	struct bcm4377_transfer_ring *ring = &bcm4377->hci_h2d_ring;
	struct bcm4377_kunit_ctrl_responder *resp;
	struct bcm4377_xfer_ring_entry *entry;
	struct completion stale_event;
	struct task_struct *task;
	size_t ctrl_slot, ring_slot;
	u8 payload[8];
	u16 expected_id;
	int ret;

	resp = kunit_kzalloc(test, sizeof(*resp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, resp);

	ctrl->ring_id = BCM4377_XFER_RING_CONTROL;
	ctrl->doorbell = BCM4377_DOORBELL_CONTROL;
	ctrl->payload_size = BCM4377_CONTROL_MSG_SIZE;
	ctrl->allow_wait = true;
	ctrl->n_entries = 16;
	spin_lock_init(&ctrl->lock);
	ctrl_slot = sizeof(struct bcm4377_xfer_ring_entry) + ctrl->payload_size;
	ctrl->ring = kunit_kzalloc(test, ctrl->n_entries * ctrl_slot, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl->ring);
	ctrl->events = kunit_kcalloc(test, ctrl->n_entries, sizeof(*ctrl->events),
				     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl->events);

	ring->ring_id = BCM4377_XFER_RING_HCI_H2D;
	ring->doorbell = BCM4377_DOORBELL_HCI_H2D;
	ring->payload_size = 16;
	ring->n_entries = 4;
	ring->sync = true;
	spin_lock_init(&ring->lock);
	ring_slot = sizeof(struct bcm4377_xfer_ring_entry) + ring->payload_size;
	ring->ring = kunit_kzalloc(test, ring->n_entries * ring_slot, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->ring);
	ring->events = kunit_kcalloc(test, ring->n_entries, sizeof(*ring->events),
				     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->events);
	init_completion(&stale_event);
	memset(payload, 0xa5, sizeof(payload));

	/* Exhaust all msgids as if prior packets went unacknowledged before reset. */
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	/* Advance tail without ACKs so the fourth slot has room but exhausts msgids. */
	bcm4377->ring_state->xfer_ring_tail[ring->ring_id] = cpu_to_le16(1);
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	bcm4377->ring_state->xfer_ring_tail[ring->ring_id] = cpu_to_le16(2);
	KUNIT_EXPECT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false),
			-EINVAL);
	ring->events[0] = &stale_event;

	resp->bcm4377 = bcm4377;
	resp->fail_create_xfer_ring_id = U16_MAX;
	task = kthread_run(bcm4377_kunit_ctrl_responder_fn, resp,
			   "bcm4377-kunit-msgids");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, bcm4377_kunit_stop_kthread,
						  task),
			0);

	ret = bcm4377_create_transfer_ring(bcm4377, ring);
	kunit_release_action(test, bcm4377_kunit_stop_kthread, task);

	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, ring->enabled);
	KUNIT_EXPECT_EQ(test, ring->generation, 1);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(ring->msgids, ring->n_entries));
	KUNIT_EXPECT_NULL(test, ring->events[0]);

	/* A late ACK from the previous generation is ignored cleanly. */
	bcm4377_handle_ack(bcm4377, ring, 0);
	KUNIT_EXPECT_TRUE(test, bitmap_empty(ring->msgids, ring->n_entries));

	/* Fresh enqueue succeeds immediately with the new generation and msgid 0. */
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	entry = ring->ring;
	expected_id = FIELD_PREP(BCM4377_MSGID_GENERATION, 1) |
		      FIELD_PREP(BCM4377_MSGID_ID, 0);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(entry->id), expected_id);
}

struct bcm4377_kunit_close_sync {
	struct hci_dev *hdev;
	atomic_t started;
	atomic_t done;
	struct completion finished;
	int ret;
};

static int bcm4377_kunit_close_fn(void *data)
{
	struct bcm4377_kunit_close_sync *sync = data;

	atomic_set(&sync->started, 1);
	sync->ret = bcm4377_hci_close(sync->hdev);
	atomic_set(&sync->done, 1);
	complete(&sync->finished);
	return 0;
}

/*
 * When bcm4377_hci_close() runs with needs_reset set, disabling transfer rings
 * must synchronize with ring->lock so an in-flight bcm4377_handle_event() in
 * IRQ context finishes before ring->enabled turns false.
 */
static void bcm4377_hci_close_needs_reset_locks_rings_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct hci_dev *hdev = bcm4377_test_attach_hci(test, bcm4377);
	struct bcm4377_kunit_close_sync sync = {
		.hdev = hdev,
		.started = ATOMIC_INIT(0),
		.done = ATOMIC_INIT(0),
	};
	struct task_struct *task;
	unsigned long flags;
	u64 deadline;
	bool started_under_lock = false;
	bool still_enabled = true;
	bool finished_early = false;

	spin_lock_init(&bcm4377->resume_lock);
	spin_lock_init(&bcm4377->acl_d2h_ring.lock);
	spin_lock_init(&bcm4377->acl_h2d_ring.lock);
	spin_lock_init(&bcm4377->sco_d2h_ring.lock);
	spin_lock_init(&bcm4377->sco_h2d_ring.lock);
	spin_lock_init(&bcm4377->hci_d2h_ring.lock);
	spin_lock_init(&bcm4377->hci_h2d_ring.lock);

	bcm4377->acl_d2h_ring.enabled = true;
	bcm4377->acl_h2d_ring.enabled = true;
	bcm4377->sco_d2h_ring.enabled = true;
	bcm4377->sco_h2d_ring.enabled = true;
	bcm4377->hci_d2h_ring.enabled = true;
	bcm4377->hci_h2d_ring.enabled = true;
	bcm4377->sco_event_ring.enabled = true;
	bcm4377->sco_ack_ring.enabled = true;
	bcm4377->hci_acl_event_ring.enabled = true;
	bcm4377->hci_acl_ack_ring.enabled = true;
	bcm4377->needs_reset = true;

	if (num_online_cpus() >= 2) {
		init_completion(&sync.finished);
		task = kthread_create(bcm4377_kunit_close_fn, &sync,
				      "bcm4377-close-lock");
		KUNIT_ASSERT_FALSE(test, IS_ERR(task));
		get_task_struct(task);

		spin_lock_irqsave(&bcm4377->hci_d2h_ring.lock, flags);
		wake_up_process(task);
		deadline = ktime_get_mono_fast_ns() + 200 * NSEC_PER_MSEC;
		while (!atomic_read(&sync.started) &&
		       ktime_get_mono_fast_ns() < deadline)
			cpu_relax();
		started_under_lock = atomic_read(&sync.started);
		if (started_under_lock) {
			deadline = ktime_get_mono_fast_ns() + 2 * NSEC_PER_MSEC;
			while (ktime_get_mono_fast_ns() < deadline)
				cpu_relax();
		}
		still_enabled = READ_ONCE(bcm4377->hci_d2h_ring.enabled);
		finished_early = atomic_read(&sync.done);
		spin_unlock_irqrestore(&bcm4377->hci_d2h_ring.lock, flags);

		KUNIT_EXPECT_NE(test,
				wait_for_completion_timeout(&sync.finished, HZ),
				0UL);
		kthread_stop_put(task);
		KUNIT_EXPECT_TRUE(test, started_under_lock);
		KUNIT_EXPECT_TRUE(test, still_enabled);
		KUNIT_EXPECT_FALSE(test, finished_early);
		KUNIT_EXPECT_EQ(test, sync.ret, 0);
	} else {
		KUNIT_EXPECT_EQ(test, bcm4377_hci_close(hdev), 0);
	}

	KUNIT_EXPECT_FALSE(test, bcm4377->acl_d2h_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->acl_h2d_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->sco_d2h_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->sco_h2d_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_d2h_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_h2d_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->sco_event_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->sco_ack_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_acl_event_ring.enabled);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_acl_ack_ring.enabled);
}

struct bcm4377_signal_wait_ctx {
	struct bcm4377_data *bcm4377;
	struct completion started;
	struct completion finished;
	unsigned long timeout;
	int ret;
	bool rti;
	u32 state;
};

static int bcm4377_signal_wait_fn(void *data)
{
	struct bcm4377_signal_wait_ctx *ctx = data;

	allow_signal(SIGINT);
	send_sig(SIGINT, current, 1);
	complete(&ctx->started);
	ctx->ret = bcm4377_wait_for_state(ctx->bcm4377, ctx->rti, ctx->state,
					  ctx->timeout);
	complete(&ctx->finished);
	return 0;
}

/*
 * Firmware boot and RTI handshakes run with DMA live and no caller handles
 * -ERESTARTSYS: a pending signal must neither abort bcm4377_wait_for_state()
 * nor turn a real timeout into -ERESTARTSYS.
 */
static void bcm4377_wait_for_state_ignores_signal_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_signal_wait_ctx *wctx;
	struct task_struct *task;

	wctx = kunit_kzalloc(test, sizeof(*wctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wctx);

	init_waitqueue_head(&bcm4377->event);
	WRITE_ONCE(bcm4377->bootstage, 0);

	wctx->bcm4377 = bcm4377;
	wctx->rti = false;
	wctx->state = 2;
	wctx->timeout = msecs_to_jiffies(500);
	wctx->ret = -EINVAL;
	init_completion(&wctx->started);
	init_completion(&wctx->finished);

	task = kthread_create(bcm4377_signal_wait_fn, wctx, "bcm4377-kunit-sigwait");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	get_task_struct(task);
	wake_up_process(task);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wctx->started, HZ), 0UL);
	msleep(20);
	KUNIT_EXPECT_FALSE(test, completion_done(&wctx->finished));
	WRITE_ONCE(bcm4377->bootstage, 2);
	wake_up_all(&bcm4377->event);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wctx->finished, HZ), 0UL);
	kthread_stop_put(task);
	KUNIT_EXPECT_EQ(test, wctx->ret, 0);

	/* Without a state transition, a pending signal still reports -ETIMEDOUT. */
	WRITE_ONCE(bcm4377->bootstage, 0);
	wctx->timeout = msecs_to_jiffies(30);
	wctx->ret = -EINVAL;
	reinit_completion(&wctx->started);
	reinit_completion(&wctx->finished);

	task = kthread_create(bcm4377_signal_wait_fn, wctx, "bcm4377-kunit-sigto");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	get_task_struct(task);
	wake_up_process(task);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wctx->started, HZ), 0UL);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&wctx->finished, HZ), 0UL);
	kthread_stop_put(task);
	KUNIT_EXPECT_EQ(test, wctx->ret, -ETIMEDOUT);
}

struct bcm4377_signal_enqueue_ctx {
	struct bcm4377_data *bcm4377;
	struct bcm4377_transfer_ring *ring;
	struct completion started;
	struct completion finished;
	int ret;
};

static int bcm4377_signal_enqueue_fn(void *data)
{
	struct bcm4377_signal_enqueue_ctx *ctx = data;
	u8 payload[8] = { 0x11, 0x22, 0x33, 0x44 };

	allow_signal(SIGINT);
	send_sig(SIGINT, current, 1);
	complete(&ctx->started);
	ctx->ret = bcm4377_enqueue(ctx->bcm4377, ctx->ring, payload,
				   sizeof(payload), true);
	complete(&ctx->finished);
	return 0;
}

/*
 * Synchronous control-ring sends in bcm4377_enqueue() must complete or time out
 * with -ETIMEDOUT even when the calling task has a pending signal.
 */
static void bcm4377_enqueue_wait_ignores_signal_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ring = &bcm4377->control_h2d_ring;
	const size_t slot = sizeof(struct bcm4377_xfer_ring_entry) + 16;
	struct bcm4377_signal_enqueue_ctx *ectx;
	struct task_struct *task;
	unsigned long flags, deadline;
	bool armed = false;

	ectx = kunit_kzalloc(test, sizeof(*ectx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ectx);

	ring->ring_id = BCM4377_XFER_RING_CONTROL;
	ring->n_entries = 4;
	ring->payload_size = 16;
	ring->sync = true;
	ring->allow_wait = true;
	spin_lock_init(&ring->lock);
	ring->ring = kunit_kzalloc(test, ring->n_entries * slot, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->ring);
	ring->events = kunit_kcalloc(test, ring->n_entries, sizeof(*ring->events),
				     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->events);
	bitmap_zero(ring->msgids, ring->n_entries);

	ectx->bcm4377 = bcm4377;
	ectx->ring = ring;
	ectx->ret = -EINVAL;
	init_completion(&ectx->started);
	init_completion(&ectx->finished);

	task = kthread_create(bcm4377_signal_enqueue_fn, ectx, "bcm4377-kunit-enqsig");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	get_task_struct(task);
	wake_up_process(task);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ectx->started, HZ), 0UL);

	deadline = jiffies + HZ;
	while (time_before(jiffies, deadline)) {
		spin_lock_irqsave(&ring->lock, flags);
		armed = !!ring->events[0];
		spin_unlock_irqrestore(&ring->lock, flags);
		if (armed)
			break;
		usleep_range(1000, 2000);
	}
	KUNIT_EXPECT_TRUE(test, armed);
	msleep(20);
	KUNIT_EXPECT_FALSE(test, completion_done(&ectx->finished));

	spin_lock_irqsave(&ring->lock, flags);
	if (ring->events[0])
		complete(ring->events[0]);
	spin_unlock_irqrestore(&ring->lock, flags);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ectx->finished, HZ), 0UL);
	kthread_stop_put(task);
	KUNIT_EXPECT_EQ(test, ectx->ret, 0);
	KUNIT_EXPECT_NULL(test, ring->events[0]);

	/* Without an ACK completion, a pending signal still yields -ETIMEDOUT. */
	ectx->ret = -EINVAL;
	reinit_completion(&ectx->started);
	reinit_completion(&ectx->finished);

	task = kthread_create(bcm4377_signal_enqueue_fn, ectx, "bcm4377-kunit-enqto");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	get_task_struct(task);
	wake_up_process(task);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ectx->started, HZ), 0UL);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ectx->finished,
							  BCM4377_TIMEOUT + HZ), 0UL);
	kthread_stop_put(task);
	KUNIT_EXPECT_EQ(test, ectx->ret, -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, ring->events[1]);
}

/*
 * On firmware boot failure, low-window controllers must drop PCI bus mastering
 * before freeing the coherent firmware buffer, while shared high-window radios
 * preserve their PCI command state.
 */
static void bcm4377_stop_boot_dma_clears_master_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);

	bcm4377->dma_window_base = 0;
	ctx->pdev->is_busmaster = 1;
	cfg->regs[PCI_COMMAND / 4] = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;

	bcm4377_stop_boot_dma(bcm4377);
	KUNIT_EXPECT_EQ(test, cfg->regs[PCI_COMMAND / 4] & PCI_COMMAND_MASTER, 0U);
	KUNIT_EXPECT_NE(test, cfg->regs[PCI_COMMAND / 4] & PCI_COMMAND_MEMORY, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->pdev->is_busmaster);

	bcm4377->dma_window_base = 1ULL << 40;
	ctx->pdev->is_busmaster = 1;
	cfg->regs[PCI_COMMAND / 4] = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;

	bcm4377_stop_boot_dma(bcm4377);
	KUNIT_EXPECT_NE(test, cfg->regs[PCI_COMMAND / 4] & PCI_COMMAND_MASTER, 0U);
	KUNIT_EXPECT_TRUE(test, ctx->pdev->is_busmaster);
}

struct bcm4377_devres_trace {
	struct bcm4377_kunit_cfg *cfg;
	struct pci_dev *pdev;
	unsigned int count;
	const char *events[8];
	bool master_at_event[8];
};

struct bcm4377_devres_step {
	struct bcm4377_devres_trace *trace;
	const char *name;
};

static void bcm4377_devres_record(void *data)
{
	struct bcm4377_devres_step *step = data;
	struct bcm4377_devres_trace *trace = step->trace;

	if (trace->count < ARRAY_SIZE(trace->events)) {
		trace->events[trace->count] = step->name;
		trace->master_at_event[trace->count] =
			!!(trace->cfg->regs[PCI_COMMAND / 4] & PCI_COMMAND_MASTER);
		trace->count++;
	}
}

static void bcm4377_devres_add_step(struct kunit *test, struct device *dev,
				    struct bcm4377_devres_trace *trace,
				    const char *name)
{
	struct bcm4377_devres_step *step;

	step = kunit_kzalloc(test, sizeof(*step), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, step);
	step->trace = trace;
	step->name = name;
	KUNIT_ASSERT_EQ(test,
			devm_add_action_or_reset(dev, bcm4377_devres_record, step),
			0);
}

/*
 * During remove/unbind, LIFO devres must unregister HCI while bus mastering is
 * still live, then clear PCI_COMMAND_MASTER via bcm4377_pci_clear_master()
 * before free_irq (which writes MSI zero_msg) and pci_free_irq_vectors().
 */
static void bcm4377_devres_clear_master_remove_order_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	struct device *dev = &ctx->pdev->dev;
	struct bcm4377_devres_trace trace = {
		.cfg = cfg,
		.pdev = ctx->pdev,
	};
	void *group;

	device_initialize(dev);
	ctx->pdev->is_busmaster = 1;
	cfg->regs[PCI_COMMAND / 4] = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	bcm4377_devres_add_step(test, dev, &trace, "pcim_disable_device");
	bcm4377_devres_add_step(test, dev, &trace, "pci_free_irq_vectors");
	bcm4377_devres_add_step(test, dev, &trace, "hci_free_dev");
	bcm4377_devres_add_step(test, dev, &trace, "free_irq");
	KUNIT_ASSERT_EQ(test,
			devm_add_action_or_reset(dev, bcm4377_pci_clear_master,
						 ctx->pdev),
			0);
	bcm4377_devres_add_step(test, dev, &trace, "hci_unregister_dev");

	devres_release_group(dev, group);

	KUNIT_ASSERT_EQ(test, trace.count, 5U);
	KUNIT_EXPECT_STREQ(test, trace.events[0], "hci_unregister_dev");
	KUNIT_EXPECT_TRUE(test, trace.master_at_event[0]);
	KUNIT_EXPECT_STREQ(test, trace.events[1], "free_irq");
	KUNIT_EXPECT_FALSE(test, trace.master_at_event[1]);
	KUNIT_EXPECT_STREQ(test, trace.events[2], "hci_free_dev");
	KUNIT_EXPECT_FALSE(test, trace.master_at_event[2]);
	KUNIT_EXPECT_STREQ(test, trace.events[3], "pci_free_irq_vectors");
	KUNIT_EXPECT_FALSE(test, trace.master_at_event[3]);
	KUNIT_EXPECT_STREQ(test, trace.events[4], "pcim_disable_device");
	KUNIT_EXPECT_FALSE(test, trace.master_at_event[4]);
	KUNIT_EXPECT_EQ(test, cfg->regs[PCI_COMMAND / 4] & PCI_COMMAND_MASTER, 0U);
	KUNIT_EXPECT_NE(test, cfg->regs[PCI_COMMAND / 4] & PCI_COMMAND_MEMORY, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->pdev->is_busmaster);
}

/*
 * On probe failure after bcm4377_boot() or bcm4377_setup_rti() (before
 * hci_unregister_dev is registered), LIFO devres must clear PCI_COMMAND_MASTER
 * first, ahead of free_irq and pci_free_irq_vectors.
 */
static void bcm4377_devres_clear_master_probe_rollback_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	struct device *dev = &ctx->pdev->dev;
	struct bcm4377_devres_trace trace = {
		.cfg = cfg,
		.pdev = ctx->pdev,
	};
	void *group;

	device_initialize(dev);
	ctx->pdev->is_busmaster = 1;
	cfg->regs[PCI_COMMAND / 4] = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	bcm4377_devres_add_step(test, dev, &trace, "pcim_disable_device");
	bcm4377_devres_add_step(test, dev, &trace, "pci_free_irq_vectors");
	bcm4377_devres_add_step(test, dev, &trace, "hci_free_dev");
	bcm4377_devres_add_step(test, dev, &trace, "free_irq");
	KUNIT_ASSERT_EQ(test,
			devm_add_action_or_reset(dev, bcm4377_pci_clear_master,
						 ctx->pdev),
			0);

	devres_release_group(dev, group);

	KUNIT_ASSERT_EQ(test, trace.count, 4U);
	KUNIT_EXPECT_STREQ(test, trace.events[0], "free_irq");
	KUNIT_EXPECT_FALSE(test, trace.master_at_event[0]);
	KUNIT_EXPECT_STREQ(test, trace.events[1], "hci_free_dev");
	KUNIT_EXPECT_FALSE(test, trace.master_at_event[1]);
	KUNIT_EXPECT_STREQ(test, trace.events[2], "pci_free_irq_vectors");
	KUNIT_EXPECT_FALSE(test, trace.master_at_event[2]);
	KUNIT_EXPECT_STREQ(test, trace.events[3], "pcim_disable_device");
	KUNIT_EXPECT_FALSE(test, trace.master_at_event[3]);
	KUNIT_EXPECT_EQ(test, cfg->regs[PCI_COMMAND / 4] & PCI_COMMAND_MASTER, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->pdev->is_busmaster);
}

/*
 * The consumer index of a completion ring is kept by the host: device writes
 * to the shared tail in ring_state must neither skip published completions nor
 * trigger spurious polls from an out-of-range slot.
 */
static void bcm4377_poll_completion_uses_host_tail_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ctrl = &bcm4377->control_h2d_ring;
	struct bcm4377_completion_ring *cring = &bcm4377->control_ack_ring;
	struct bcm4377_completion_ring_entry *entries;
	DECLARE_COMPLETION_ONSTACK(event0);
	DECLARE_COMPLETION_ONSTACK(event1);

	ctrl->ring_id = BCM4377_XFER_RING_CONTROL;
	ctrl->n_entries = 4;
	ctrl->allow_wait = true;
	spin_lock_init(&ctrl->lock);
	ctrl->events = kunit_kcalloc(test, ctrl->n_entries,
				     sizeof(*ctrl->events), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl->events);

	set_bit(0, ctrl->msgids);
	set_bit(1, ctrl->msgids);
	ctrl->events[0] = &event0;
	ctrl->events[1] = &event1;

	cring->ring_id = BCM4377_ACK_RING_CONTROL;
	cring->n_entries = 4;
	cring->enabled = true;
	cring->transfer_rings = BIT(BCM4377_XFER_RING_CONTROL);
	entries = kunit_kcalloc(test, cring->n_entries, sizeof(*entries),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, entries);
	cring->ring = entries;

	entries[0].ring_id = cpu_to_le16(BCM4377_XFER_RING_CONTROL);
	entries[0].msg_id = cpu_to_le16(0);
	entries[1].ring_id = cpu_to_le16(BCM4377_XFER_RING_CONTROL);
	entries[1].msg_id = cpu_to_le16(1);

	/* Corrupt shared tail to match head: host tail (0) must still consume slot 0. */
	bcm4377->ring_state->completion_ring_head[cring->ring_id] = cpu_to_le16(1);
	bcm4377->ring_state->completion_ring_tail[cring->ring_id] = cpu_to_le16(1);
	bcm4377_poll_completion_ring(bcm4377, cring);
	KUNIT_EXPECT_TRUE(test, completion_done(&event0));
	KUNIT_EXPECT_FALSE(test, completion_done(&event1));
	KUNIT_EXPECT_EQ(test,
			le16_to_cpu(bcm4377->ring_state->completion_ring_tail[cring->ring_id]),
			1);

	/* Corrupt shared tail out of range with head == host tail: must stay idle. */
	bcm4377->ring_state->completion_ring_tail[cring->ring_id] = cpu_to_le16(U16_MAX);
	WRITE_ONCE(bcm4377->unquiesce_pending, true);
	bcm4377_poll_completion_ring(bcm4377, cring);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->unquiesce_pending));
	KUNIT_EXPECT_FALSE(test, completion_done(&event1));

	/* Advance head to 2 with shared tail still corrupt: must consume slot 1 only. */
	bcm4377->ring_state->completion_ring_head[cring->ring_id] = cpu_to_le16(2);
	bcm4377_poll_completion_ring(bcm4377, cring);
	KUNIT_EXPECT_TRUE(test, completion_done(&event1));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->unquiesce_pending));
	KUNIT_EXPECT_EQ(test,
			le16_to_cpu(bcm4377->ring_state->completion_ring_tail[cring->ring_id]),
			2);
}

/*
 * Running firmware keeps its producer index when HCI is closed and opened
 * again, so its next completion lands behind the last one, not in slot 0.
 */
static void bcm4377_reopen_keeps_completion_tail_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ctrl = &bcm4377->control_h2d_ring;
	struct bcm4377_transfer_ring *h2d = &bcm4377->hci_h2d_ring;
	struct bcm4377_completion_ring *cring = &bcm4377->hci_acl_ack_ring;
	__le16 *head = &bcm4377->ring_state->completion_ring_head[BCM4377_ACK_RING_HCI_ACL];
	__le16 *tail = &bcm4377->ring_state->completion_ring_tail[BCM4377_ACK_RING_HCI_ACL];
	struct bcm4377_completion_ring_entry *entries;
	struct bcm4377_kunit_ctrl_responder *resp;
	struct task_struct *task;
	int i;

	resp = kunit_kzalloc(test, sizeof(*resp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, resp);

	ctrl->ring_id = BCM4377_XFER_RING_CONTROL;
	ctrl->doorbell = BCM4377_DOORBELL_CONTROL;
	ctrl->payload_size = BCM4377_CONTROL_MSG_SIZE;
	ctrl->allow_wait = true;
	ctrl->n_entries = 32;
	spin_lock_init(&ctrl->lock);
	ctrl->ring = kunit_kzalloc(test, ctrl->n_entries *
				   (sizeof(struct bcm4377_xfer_ring_entry) +
				    ctrl->payload_size), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl->ring);
	ctrl->events = kunit_kcalloc(test, ctrl->n_entries, sizeof(*ctrl->events),
				     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl->events);

	h2d->ring_id = BCM4377_XFER_RING_HCI_H2D;
	h2d->n_entries = 4;
	spin_lock_init(&h2d->lock);
	bcm4377_test_init_cring(test, cring, BCM4377_ACK_RING_HCI_ACL);
	cring->transfer_rings = BIT(BCM4377_XFER_RING_HCI_H2D);
	entries = cring->ring;

	resp->bcm4377 = bcm4377;
	resp->fail_create_xfer_ring_id = U16_MAX;
	task = kthread_run(bcm4377_kunit_ctrl_responder_fn, resp,
			   "bcm4377-kunit-ctrl");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, bcm4377_kunit_stop_kthread,
						  task),
			0);

	KUNIT_ASSERT_EQ(test, bcm4377_create_completion_ring(bcm4377, cring), 0);
	for (i = 0; i < 3; i++) {
		set_bit(i, h2d->msgids);
		entries[i].ring_id = cpu_to_le16(BCM4377_XFER_RING_HCI_H2D);
		entries[i].msg_id = cpu_to_le16(i);
	}
	*head = cpu_to_le16(3);
	bcm4377_poll_completion_ring(bcm4377, cring);
	KUNIT_ASSERT_TRUE(test, bitmap_empty(h2d->msgids, h2d->n_entries));

	/* Close and open without a reset. */
	KUNIT_ASSERT_EQ(test, bcm4377_destroy_completion_ring(bcm4377, cring), 0);
	KUNIT_ASSERT_EQ(test, bcm4377_create_completion_ring(bcm4377, cring), 0);
	kunit_release_action(test, bcm4377_kunit_stop_kthread, task);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(*tail), 3);

	/* The first completion after the open fills the last slot and wraps. */
	set_bit(0, h2d->msgids);
	entries[3].ring_id = cpu_to_le16(BCM4377_XFER_RING_HCI_H2D);
	entries[3].msg_id = cpu_to_le16(0);
	*head = 0;
	bcm4377_poll_completion_ring(bcm4377, cring);
	KUNIT_EXPECT_FALSE(test, test_bit(0, h2d->msgids));
	KUNIT_EXPECT_EQ(test, le16_to_cpu(*tail), 0);
}

/* Freshly booted firmware starts every ring at 0, and so must the host. */
static void bcm4377_reset_ring_state_clears_tails_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_completion_ring *rings[] = {
		&bcm4377->control_ack_ring, &bcm4377->hci_acl_ack_ring,
		&bcm4377->hci_acl_event_ring, &bcm4377->sco_ack_ring,
		&bcm4377->sco_event_ring,
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(rings); i++)
		rings[i]->tail = i + 1;
	memset(bcm4377->ring_state, 0xff, sizeof(*bcm4377->ring_state));

	bcm4377_reset_ring_state(bcm4377);
	for (i = 0; i < ARRAY_SIZE(rings); i++)
		KUNIT_EXPECT_EQ(test, rings[i]->tail, 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(bcm4377->ring_state, 0,
					   sizeof(*bcm4377->ring_state)));
}

struct bcm4377_enqueue_race_ctx {
	struct bcm4377_data *bcm4377;
	struct bcm4377_transfer_ring *ring;
	int ret;
	struct completion done;
};

static int bcm4377_enqueue_race_worker(void *arg)
{
	struct bcm4377_enqueue_race_ctx *rctx = arg;
	u8 payload[8] = { 0x11, 0x22, 0x33, 0x44 };

	rctx->ret = bcm4377_enqueue(rctx->bcm4377, rctx->ring, payload,
				    sizeof(payload), true);
	complete(&rctx->done);
	return 0;
}

/*
 * Once bcm4377_handle_ack() completes a waiter and releases its msgid, another
 * waiter may reuse that slot before the first waiter re-acquires ring->lock.
 * The waking waiter must not clear the new waiter's completion pointer.
 */
static void bcm4377_enqueue_preserves_reused_msgid_event_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ring = &bcm4377->control_h2d_ring;
	struct bcm4377_enqueue_race_ctx rctx = {
		.bcm4377 = bcm4377,
		.ring = ring,
	};
	DECLARE_COMPLETION_ONSTACK(reused_event);
	struct task_struct *worker;
	unsigned long flags;
	bool armed = false;
	int i;

	ring->ring_id = BCM4377_XFER_RING_CONTROL;
	ring->n_entries = 4;
	ring->payload_size = 16;
	ring->allow_wait = true;
	ring->sync = true;
	spin_lock_init(&ring->lock);
	ring->ring = kunit_kzalloc(test,
				   ring->n_entries * (sizeof(struct bcm4377_xfer_ring_entry) +
						      ring->payload_size),
				   GFP_KERNEL);
	ring->events = kunit_kcalloc(test, ring->n_entries,
				     sizeof(*ring->events), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->ring);
	KUNIT_ASSERT_NOT_NULL(test, ring->events);

	init_completion(&rctx.done);
	worker = kthread_run(bcm4377_enqueue_race_worker, &rctx,
			     "bcm4377-enq-race");
	KUNIT_ASSERT_FALSE(test, IS_ERR(worker));

	for (i = 0; i < 1000; i++) {
		spin_lock_irqsave(&ring->lock, flags);
		if (ring->events[0]) {
			/* Complete waiter A and hand msgid 0 to waiter B atomically. */
			complete(ring->events[0]);
			ring->events[0] = NULL;
			bitmap_release_region(ring->msgids, 0, 0);
			KUNIT_ASSERT_EQ(test,
					bitmap_find_free_region(ring->msgids,
								ring->n_entries, 0),
					0);
			ring->events[0] = &reused_event;
			armed = true;
			spin_unlock_irqrestore(&ring->lock, flags);
			break;
		}
		spin_unlock_irqrestore(&ring->lock, flags);
		usleep_range(200, 400);
	}

	KUNIT_ASSERT_TRUE(test, armed);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&rctx.done, 5 * HZ), 0UL);
	KUNIT_EXPECT_EQ(test, rctx.ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, ring->events[0], &reused_event);
}

/*
 * Device-supplied ring_id values at or above BCM4377_N_TRANSFER_RINGS (in
 * particular >= BITS_PER_LONG) must be rejected before shifting BIT(ring_id).
 */
static void bcm4377_completion_oob_transfer_ring_test(struct kunit *test)
{
	static const u16 bad_ids[] = {
		BCM4377_N_TRANSFER_RINGS,
		BITS_PER_LONG + BCM4377_XFER_RING_CONTROL,
		U16_MAX,
	};
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ctrl = &bcm4377->control_h2d_ring;
	struct bcm4377_completion_ring cring = {
		.ring_id = BCM4377_ACK_RING_CONTROL,
		.n_entries = 2,
		.enabled = true,
		.transfer_rings = BIT(BCM4377_XFER_RING_CONTROL),
	};
	struct bcm4377_completion_ring_entry *entry;
	DECLARE_COMPLETION_ONSTACK(event0);
	size_t i;

	ctrl->ring_id = BCM4377_XFER_RING_CONTROL;
	ctrl->n_entries = 4;
	ctrl->allow_wait = true;
	spin_lock_init(&ctrl->lock);
	ctrl->events = kunit_kcalloc(test, ctrl->n_entries,
				     sizeof(*ctrl->events), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctrl->events);
	set_bit(0, ctrl->msgids);
	ctrl->events[0] = &event0;

	entry = kunit_kcalloc(test, cring.n_entries, sizeof(*entry), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, entry);
	cring.ring = entry;

	for (i = 0; i < ARRAY_SIZE(bad_ids); i++) {
		entry[0].ring_id = cpu_to_le16(bad_ids[i]);
		entry[0].msg_id = cpu_to_le16(0);
		bcm4377_handle_completion(bcm4377, &cring, 0);
		KUNIT_EXPECT_FALSE(test, completion_done(&event0));
		KUNIT_EXPECT_TRUE(test, test_bit(0, ctrl->msgids));
	}
}

/*
 * Controllers with autonomous peripheral sleep acknowledge sleep requests
 * in BAR0_SLEEP_CONTROL, defer doorbells while asleep, request wake with
 * AWAKE once, and flush queued doorbells after returning to ACTIVE.
 */
static void bcm4377_periph_sleep_handshake_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ring = &bcm4377->hci_h2d_ring;
	struct bcm4377_peripheral_info *pinfo;
	u8 payload[8] = { 0x01, 0x02, 0x03, 0x04 };
	u32 reg;

	bcm4377->hw = &bcm4377_hw_variants[BCM4388];
	pinfo = kunit_kzalloc(test, sizeof(*pinfo), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pinfo);
	bcm4377->peripheral_info = pinfo;

	ring->ring_id = BCM4377_XFER_RING_HCI_H2D;
	ring->doorbell = BCM4377_DOORBELL_HCI_H2D;
	ring->n_entries = 4;
	ring->payload_size = 16;
	spin_lock_init(&ring->lock);
	ring->ring = kunit_kzalloc(test,
				   ring->n_entries * (sizeof(struct bcm4377_xfer_ring_entry) +
						      ring->payload_size),
				   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->ring);

	/* Active enqueue rings doorbell without pinning SLEEP_CONTROL to AWAKE. */
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	reg = ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL);
	KUNIT_EXPECT_EQ(test, reg, (u32)BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	reg = ioread32(bcm4377->bar0 + BCM4377_BAR0_DOORBELL);
	KUNIT_EXPECT_EQ(test, FIELD_GET(BCM4377_BAR0_DOORBELL_IDX, reg),
			(u32)BCM4377_DOORBELL_HCI_H2D);
	KUNIT_EXPECT_EQ(test, FIELD_GET(BCM4377_BAR0_DOORBELL_VALUE, reg), 1U);

	/* Firmware requests peripheral sleep -> host acks with PERIPH_SLEEP (1). */
	pinfo->sleep_state = cpu_to_le32(BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);
	bcm4377_handle_sleep_state(bcm4377);
	KUNIT_EXPECT_EQ(test, bcm4377->sleep_state,
			(u32)BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);

	/* Enqueue while asleep defers doorbell and writes AWAKE (2) once. */
	iowrite32(0, bcm4377->bar0 + BCM4377_BAR0_DOORBELL);
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_DOORBELL), 0U);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	KUNIT_EXPECT_TRUE(test, bcm4377->periph_wake_pending);
	KUNIT_EXPECT_EQ(test, bcm4377->pending_doorbells,
			(u8)BIT(BCM4377_DOORBELL_HCI_H2D));
	KUNIT_EXPECT_EQ(test, bcm4377->pending_doorbell_val[BCM4377_DOORBELL_HCI_H2D], 2U);

	/* Second enqueue while wake is pending updates shadow value without clobbering. */
	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_DOORBELL), 0U);
	KUNIT_EXPECT_EQ(test, bcm4377->pending_doorbell_val[BCM4377_DOORBELL_HCI_H2D], 3U);

	/* Firmware wakes to ACTIVE (0) -> host writes 0 and flushes deferred doorbell. */
	pinfo->sleep_state = cpu_to_le32(BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	bcm4377_handle_sleep_state(bcm4377);
	KUNIT_EXPECT_EQ(test, bcm4377->sleep_state,
			(u32)BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	KUNIT_EXPECT_FALSE(test, bcm4377->periph_wake_pending);
	KUNIT_EXPECT_EQ(test, bcm4377->pending_doorbells, (u8)0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	reg = ioread32(bcm4377->bar0 + BCM4377_BAR0_DOORBELL);
	KUNIT_EXPECT_EQ(test, FIELD_GET(BCM4377_BAR0_DOORBELL_IDX, reg),
			(u32)BCM4377_DOORBELL_HCI_H2D);
	KUNIT_EXPECT_EQ(test, FIELD_GET(BCM4377_BAR0_DOORBELL_VALUE, reg), 3U);

	/* Pinning AWAKE for s2idle remote wake blocks peripheral sleep until unpinned. */
	bcm4377_sleep_pin_awake(bcm4377);
	KUNIT_EXPECT_TRUE(test, bcm4377->periph_sleep_pinned);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	pinfo->sleep_state = cpu_to_le32(BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);
	bcm4377_handle_sleep_state(bcm4377);
	KUNIT_EXPECT_EQ(test, bcm4377->sleep_state,
			(u32)BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	bcm4377_sleep_unpin_awake(bcm4377);
	KUNIT_EXPECT_FALSE(test, bcm4377->periph_sleep_pinned);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
}

/*
 * Legacy BCM4377 does not advertise peripheral sleep and retains the original
 * per-enqueue AWAKE poke.
 */
static void bcm4377_legacy_chip_keeps_awake_poke_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_transfer_ring *ring = &bcm4377->hci_h2d_ring;
	struct bcm4377_peripheral_info *pinfo;
	u8 payload[8] = { 0xaa };

	bcm4377->hw = &bcm4377_hw_variants[BCM4377];
	pinfo = kunit_kzalloc(test, sizeof(*pinfo), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pinfo);
	bcm4377->peripheral_info = pinfo;

	ring->ring_id = BCM4377_XFER_RING_HCI_H2D;
	ring->doorbell = BCM4377_DOORBELL_HCI_H2D;
	ring->n_entries = 4;
	ring->payload_size = 16;
	spin_lock_init(&ring->lock);
	ring->ring = kunit_kzalloc(test,
				   ring->n_entries * (sizeof(struct bcm4377_xfer_ring_entry) +
						      ring->payload_size),
				   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->ring);

	KUNIT_ASSERT_EQ(test, bcm4377_enqueue(bcm4377, ring, payload, sizeof(payload), false), 0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_AWAKE);

	pinfo->sleep_state = cpu_to_le32(BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);
	bcm4377_handle_sleep_state(bcm4377);
	KUNIT_EXPECT_EQ(test, bcm4377->sleep_state,
			(u32)BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
}

/*
 * While booting/starting RTI (!running), bcm4377_irq() reads BAR2 bootstage
 * and RTI status to wake waiters. Once running, BAR2 reads are skipped on
 * every IRQ; while runtime-suspended, the IRQ exits before touching hardware.
 */
static void bcm4377_irq_skips_bar2_when_running_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	size_t bar2_size = BCM4377_BAR2_RTI_STATUS + sizeof(u32);
	void *bar2;

	bcm4377->hw = &bcm4377_hw_variants[BCM4377];
	init_waitqueue_head(&bcm4377->event);
	bar2 = vzalloc(bar2_size);
	KUNIT_ASSERT_NOT_NULL(test, bar2);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, bcm4377_kunit_vfree, bar2),
			0);
	bcm4377->bar2 = (void __iomem *)bar2;

	/* Before running, IRQ samples BAR2 bootstage and RTI status. */
	iowrite32(2, bcm4377->bar2 + BCM4377_BAR2_BOOTSTAGE);
	iowrite32(1, bcm4377->bar2 + BCM4377_BAR2_RTI_STATUS);
	KUNIT_EXPECT_EQ(test, bcm4377_irq(0, bcm4377), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, atomic_read(&bcm4377->irq_count), 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(bcm4377->bootstage), 2U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(bcm4377->rti_status), 1U);

	/* Once running, BAR2 reads are skipped even if BAR2 changes. */
	WRITE_ONCE(bcm4377->running, true);
	iowrite32(9, bcm4377->bar2 + BCM4377_BAR2_BOOTSTAGE);
	iowrite32(9, bcm4377->bar2 + BCM4377_BAR2_RTI_STATUS);
	KUNIT_EXPECT_EQ(test, bcm4377_irq(0, bcm4377), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, atomic_read(&bcm4377->irq_count), 2);
	KUNIT_EXPECT_EQ(test, READ_ONCE(bcm4377->bootstage), 2U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(bcm4377->rti_status), 1U);

	/* While runtime-suspended, IRQ returns without touching device state. */
	WRITE_ONCE(bcm4377->rpm_suspended, true);
	KUNIT_EXPECT_EQ(test, bcm4377_irq(0, bcm4377), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, atomic_read(&bcm4377->irq_count), 2);
}

/*
 * Runtime PM is strictly gated on pci_d3_sleep and low-window
 * radios: runtime suspend quiesces a live closed controller, saves PCI state,
 * defers while power-lost boot is active, runtime resume restores drifted
 * private PCI windows and detects a D3hot reset back to boot ROM or BAR2 read
 * failure, and system suspend does not double-touch BAR0 when already quiesced.
 */
static void bcm4377_runtime_pm_and_suspend_interaction_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	struct hci_dev *hdev = bcm4377_test_attach_hci(test, bcm4377);
	size_t bar2_sz = bcm4377->hw->bar2_offset + BCM4377_BAR2_RTI_STATUS +
			 sizeof(u32);
	void *bar2;

	KUNIT_EXPECT_FALSE(test, bcm4377_hw_variants[BCM4377].pci_d3_sleep);
	KUNIT_EXPECT_TRUE(test, bcm4377_hw_variants[BCM4378].pci_d3_sleep);
	KUNIT_EXPECT_TRUE(test, bcm4377_hw_variants[BCM4387].pci_d3_sleep);
	KUNIT_EXPECT_TRUE(test, bcm4377_hw_variants[BCM4388].pci_d3_sleep);

	bar2 = vzalloc(bar2_sz);
	KUNIT_ASSERT_NOT_NULL(test, bar2);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, bcm4377_kunit_vfree, bar2),
			0);
	bcm4377->bar2 = (void __iomem *)bar2;

	device_initialize(&ctx->pdev->dev);
	INIT_WORK(&bcm4377->power_lost_work, bcm4377_power_lost_work);
	INIT_DELAYED_WORK(&bcm4377->setup_retry_work, bcm4377_setup_retry_work);
	spin_lock_init(&bcm4377->resume_lock);
	INIT_WORK(&bcm4377->resume_work, bcm4377_resume_recovery_work);

	/* High-window radios stay out of runtime PM until D3hot retention is proven. */
	bcm4377->dma_window_base = 0x100000000ULL;
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_suspend(&ctx->pdev->dev), -EBUSY);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->rpm_suspended));
	bcm4377->dma_window_base = 0;

	/* Active power-lost boot blocks runtime suspend with -EBUSY. */
	WRITE_ONCE(bcm4377->power_lost_booting, true);
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_suspend(&ctx->pdev->dev), -EBUSY);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->rpm_suspended));
	WRITE_ONCE(bcm4377->power_lost_booting, false);

	/* Closed unquiesced controller quiesces and saves state on runtime suspend. */
	WRITE_ONCE(bcm4377->running, true);
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_suspend(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_QUIESCE);
	KUNIT_EXPECT_TRUE(test, bcm4377->hci_quiesced);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->rpm_suspended));
	KUNIT_EXPECT_TRUE(test, ctx->pdev->state_saved);

	/*
	 * Runtime resume restores drifted private BAR windows and keeps
	 * hci_quiesced when BAR2 confirms firmware stayed live.
	 */
	iowrite32(2, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_BOOTSTAGE);
	iowrite32(2, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_RTI_STATUS);
	cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4] = 0;
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_resume(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_EQ(test, cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4],
			bcm4377->hw->bar0_window1);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->rpm_suspended));
	KUNIT_EXPECT_TRUE(test, bcm4377->hci_quiesced);
	KUNIT_EXPECT_FALSE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->running));

	/*
	 * Drifted private BAR windows with BOOTSTAGE == 0 and RTI == 0 mean
	 * D3hot soft-reset back into the boot ROM: flag reset and clear quiesce.
	 */
	iowrite32(0, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_BOOTSTAGE);
	iowrite32(0, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_RTI_STATUS);
	cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4] = 0;
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_resume(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_TRUE(test, bcm4377->rom_ready);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_quiesced);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->running));

	/* Drifted windows with a failed BAR2 read mark needs_reset. */
	bcm4377->needs_reset = false;
	bcm4377->rom_ready = false;
	bcm4377->hci_quiesced = true;
	iowrite32(U32_MAX, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_BOOTSTAGE);
	cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4] = 0;
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_resume(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->needs_reset);
	bcm4377->needs_reset = false;

	/*
	 * System suspend while awake in D0 still writes QUIESCE even when
	 * hci_quiesced is already set, and system resume keeps hci_quiesced
	 * without writing UNQUIESCE.
	 */
	iowrite32(0x12345678, bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL);
	KUNIT_EXPECT_EQ(test, __bcm4377_suspend(&ctx->pdev->dev, false), 0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_QUIESCE);
	KUNIT_EXPECT_TRUE(test, bcm4377->quiesced);
	KUNIT_EXPECT_TRUE(test, bcm4377->hci_quiesced);

	/* System resume clears quiesced and leaves BAR0 untouched while hci_quiesced is true. */
	KUNIT_EXPECT_EQ(test, bcm4377_resume(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_EQ(test, ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
			(u32)BCM4377_BAR0_SLEEP_CONTROL_QUIESCE);
	KUNIT_EXPECT_FALSE(test, bcm4377->quiesced);
	KUNIT_EXPECT_TRUE(test, bcm4377->hci_quiesced);

	/* System suspend while pm_runtime_suspended() must not touch BAR0 either. */
	if (IS_ENABLED(CONFIG_PM)) {
		bcm4377->hci_quiesced = false;
		pm_runtime_set_suspended(&ctx->pdev->dev);
		pm_runtime_enable(&ctx->pdev->dev);
		KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(&ctx->pdev->dev));
		iowrite32(0x87654321, bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL);
		KUNIT_EXPECT_EQ(test, __bcm4377_suspend(&ctx->pdev->dev, false), 0);
		KUNIT_EXPECT_EQ(test,
				ioread32(bcm4377->bar0 + BCM4377_BAR0_SLEEP_CONTROL),
				0x87654321U);
		KUNIT_EXPECT_FALSE(test, bcm4377->quiesced);
		pm_runtime_disable(&ctx->pdev->dev);
	}
	(void)hdev;
}

static void bcm4377_bcm4378_runtime_pm_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	size_t bar2_sz = bcm4377_hw_variants[BCM4378].bar2_offset +
			 BCM4377_BAR2_RTI_STATUS + sizeof(u32);
	void *bar2;

	bcm4377->hw = &bcm4377_hw_variants[BCM4378];
	ctx->pdev->device = BCM4378_DEVICE_ID;
	cfg->regs[PCI_VENDOR_ID / 4] =
		PCI_VENDOR_ID_BROADCOM | ((u32)BCM4378_DEVICE_ID << 16);

	bar2 = vzalloc(bar2_sz);
	KUNIT_ASSERT_NOT_NULL(test, bar2);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, bcm4377_kunit_vfree, bar2),
			0);
	bcm4377->bar2 = (void __iomem *)bar2;

	device_initialize(&ctx->pdev->dev);
	INIT_WORK(&bcm4377->power_lost_work, bcm4377_power_lost_work);

	WRITE_ONCE(bcm4377->running, true);
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_suspend(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->hci_quiesced);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->rpm_suspended));

	/*
	 * Drifted private windows restore BAR0 windows (including core2
	 * window 2) and keep SUBSYSTEM_CTRL bit 19 intact while setting bit 16.
	 */
	iowrite32(2, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_BOOTSTAGE);
	iowrite32(2, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_RTI_STATUS);
	cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4] = 0;
	cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW2 / 4] = 0;
	cfg->regs[BCM4377_PCIECFG_BAR0_CORE2_WINDOW2 / 4] = 0;
	cfg->regs[BCM4377_PCIECFG_SUBSYSTEM_CTRL / 4] = BIT(19);
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_resume(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_EQ(test, cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4],
			bcm4377->hw->bar0_window1);
	KUNIT_EXPECT_EQ(test, cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW2 / 4],
			bcm4377->hw->bar0_window2);
	KUNIT_EXPECT_EQ(test, cfg->regs[BCM4377_PCIECFG_BAR0_CORE2_WINDOW2 / 4],
			bcm4377->hw->bar0_core2_window2);
	KUNIT_EXPECT_EQ(test, cfg->regs[BCM4377_PCIECFG_SUBSYSTEM_CTRL / 4] &
			(BIT(19) | BIT(16)), (u32)(BIT(19) | BIT(16)));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->rpm_suspended));
	KUNIT_EXPECT_FALSE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->running));

	/* Drifted windows back in boot ROM flag needs_reset and rom_ready. */
	iowrite32(0, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_BOOTSTAGE);
	iowrite32(0, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_RTI_STATUS);
	cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4] = 0;
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_resume(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_TRUE(test, bcm4377->rom_ready);
	KUNIT_EXPECT_FALSE(test, bcm4377->hci_quiesced);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->running));
}

static void bcm4377_bcm4387_runtime_pm_test(struct kunit *test)
{
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	size_t bar2_sz = bcm4377_hw_variants[BCM4387].bar2_offset +
			 BCM4377_BAR2_RTI_STATUS + sizeof(u32);
	void *bar2;

	bcm4377->hw = &bcm4377_hw_variants[BCM4387];
	ctx->pdev->device = BCM4387_DEVICE_ID;
	cfg->regs[PCI_VENDOR_ID / 4] =
		PCI_VENDOR_ID_BROADCOM | ((u32)BCM4387_DEVICE_ID << 16);

	bar2 = vzalloc(bar2_sz);
	KUNIT_ASSERT_NOT_NULL(test, bar2);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, bcm4377_kunit_vfree, bar2),
			0);
	bcm4377->bar2 = (void __iomem *)bar2;

	device_initialize(&ctx->pdev->dev);
	INIT_WORK(&bcm4377->power_lost_work, bcm4377_power_lost_work);

	WRITE_ONCE(bcm4377->running, true);
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_suspend(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->hci_quiesced);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->rpm_suspended));

	/* Drifted private windows restore BAR0 and clear SUBSYSTEM_CTRL bit 19. */
	iowrite32(2, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_BOOTSTAGE);
	iowrite32(2, bcm4377->bar2 + bcm4377->hw->bar2_offset +
		  BCM4377_BAR2_RTI_STATUS);
	cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4] = 0;
	cfg->regs[BCM4377_PCIECFG_SUBSYSTEM_CTRL / 4] = BIT(19);
	KUNIT_EXPECT_EQ(test, bcm4377_runtime_resume(&ctx->pdev->dev), 0);
	KUNIT_EXPECT_EQ(test, cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4],
			bcm4377->hw->bar0_window1);
	KUNIT_EXPECT_EQ(test, cfg->regs[BCM4377_PCIECFG_SUBSYSTEM_CTRL / 4] &
			(BIT(19) | BIT(16)), (u32)BIT(16));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->rpm_suspended));
	KUNIT_EXPECT_FALSE(test, bcm4377->needs_reset);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->running));
}

/* A device that is gone must fail the probe, which takes only a negative value as failure. */
static void bcm4377_init_cfg_absent_device_test(struct kunit *test)
{
	static const struct bcm4377_hw hw = { .has_bar0_core2_window2 = true };
	struct bcm4377_test_ctx *ctx = test->priv;

	ctx->bcm4377->hw = &hw;
	ctx->pdev->error_state = pci_channel_io_perm_failure;
	KUNIT_EXPECT_EQ(test, bcm4377_init_cfg(ctx->bcm4377), -ENODEV);
}

/*
 * Keeping the PCI function in D0 with an armed wake IRQ across s2idle only
 * makes sense when Bluetooth is powered on and hci_suspend_dev() actually
 * armed BR/EDR page scan or LE passive scan for a wake-allowed peer.
 * Otherwise bcm4377_may_wakeup() must return false so the driver quiesces the
 * firmware and lets the PCI core put the function into D3hot.
 */
static void bcm4377_may_wakeup_requires_wake_source_test(struct kunit *test)
{
#if IS_ENABLED(CONFIG_PM_SLEEP) && IS_ENABLED(CONFIG_SUSPEND)
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct pci_dev *pdev = ctx->pdev;
	struct wakeup_source ws = {};
	struct bcm4377_hw hw = {};
	struct hci_dev *hdev;
	suspend_state_t saved_state = pm_suspend_target_state;

	hdev = kunit_kzalloc(test, sizeof(*hdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hdev);
	bcm4377->hdev = hdev;
	bcm4377->hw = &hw;
	pci_set_drvdata(pdev, bcm4377);

	pdev->dev.power.can_wakeup = true;
	pdev->dev.power.wakeup = &ws;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;

	/* Powered off: must quiesce to D3hot on all chips, not stay in D0. */
	KUNIT_EXPECT_FALSE(test, bcm4377_may_wakeup(&pdev->dev));

	/*
	 * Chips without s2idle_d3hot_open_rings (e.g. BCM4378) keep D0 when
	 * powered on to avoid open-ring D3hot -> D0 resume timeouts.
	 */
	set_bit(HCI_UP, &hdev->flags);
	hdev->suspended = true;
	hdev->suspend_state = BT_SUSPEND_CONFIGURE_WAKE;
	KUNIT_EXPECT_TRUE(test, bcm4377_may_wakeup(&pdev->dev));

	/* Chips with s2idle_d3hot_open_rings (BCM4388) require an armed wake scan. */
	hw.s2idle_d3hot_open_rings = true;
	hdev->suspended = false;
	KUNIT_EXPECT_FALSE(test, bcm4377_may_wakeup(&pdev->dev));

	/* Suspended with disconnect-only state (not CONFIGURE_WAKE). */
	hdev->suspended = true;
	hdev->suspend_state = BT_SUSPEND_DISCONNECT;
	set_bit(HCI_PSCAN, &hdev->flags);
	KUNIT_EXPECT_FALSE(test, bcm4377_may_wakeup(&pdev->dev));

	/* Suspended with CONFIGURE_WAKE but zero wake-allowed peers (no scan). */
	clear_bit(HCI_PSCAN, &hdev->flags);
	hdev->suspend_state = BT_SUSPEND_CONFIGURE_WAKE;
	KUNIT_EXPECT_FALSE(test, bcm4377_may_wakeup(&pdev->dev));

	/* Wake-allowed BR/EDR peer armed page scan: keep D0 wakeup. */
	set_bit(HCI_PSCAN, &hdev->flags);
	KUNIT_EXPECT_TRUE(test, bcm4377_may_wakeup(&pdev->dev));

	/* Wake-allowed LE peer armed passive scan: keep D0 wakeup. */
	clear_bit(HCI_PSCAN, &hdev->flags);
	hci_dev_set_flag(hdev, HCI_LE_SCAN);
	KUNIT_EXPECT_TRUE(test, bcm4377_may_wakeup(&pdev->dev));

	/* Non-s2idle (deep sleep): must quiesce even with scan armed. */
	pm_suspend_target_state = PM_SUSPEND_MEM;
	KUNIT_EXPECT_FALSE(test, bcm4377_may_wakeup(&pdev->dev));

	/* Wakeup disabled on PCI device: must quiesce in s2idle. */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	pdev->dev.power.wakeup = NULL;
	KUNIT_EXPECT_FALSE(test, bcm4377_may_wakeup(&pdev->dev));

	pdev->dev.power.can_wakeup = false;
	pm_suspend_target_state = saved_state;
#else
	kunit_skip(test, "requires CONFIG_PM_SLEEP and CONFIG_SUSPEND");
#endif
}

static void bcm4377_kunit_noop_work(struct work_struct *work)
{
}

/*
 * When s2idle suspends without an armed Bluetooth wake source on a low-window
 * pci_d3_sleep chip (BCM4388), __bcm4377_suspend() must quiesce BAR0, fence
 * live IRQs before leaving D0, save PCI state, explicitly clear PME_ENABLE
 * (even when wakeup_prepared is false), and enter D3hot even when
 * device_may_wakeup() is true and pme_support lacks D3hot. Resume clears
 * irq_blocked once back in D0 with restored PCI state.
 */
static void bcm4377_s2idle_no_wake_enters_d3hot_test(struct kunit *test)
{
#if IS_ENABLED(CONFIG_PM_SLEEP) && IS_ENABLED(CONFIG_SUSPEND)
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct pci_dev *pdev = ctx->pdev;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	struct wakeup_source ws = {};
	struct hci_dev *hdev;
	suspend_state_t saved_state = pm_suspend_target_state;
	const int pm_cap = 0x40;
	u32 pmcsr;

	hdev = kunit_kzalloc(test, sizeof(*hdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hdev);
	mutex_init(&hdev->req_lock);
	INIT_WORK(&hdev->power_on, bcm4377_kunit_noop_work);
	INIT_DELAYED_WORK(&hdev->power_off, bcm4377_kunit_noop_work);
	INIT_WORK(&bcm4377->power_lost_work, bcm4377_kunit_noop_work);
	INIT_DELAYED_WORK(&bcm4377->setup_retry_work, bcm4377_kunit_noop_work);
	spin_lock_init(&bcm4377->resume_lock);
	bcm4377->hdev = hdev;

	pdev->pm_cap = pm_cap;
	pdev->current_state = PCI_D0;
	/* Advertise PME only from D0 (not D3hot) so D3hot is not gated on pme_support. */
	pdev->pme_support = PCI_PM_CAP_PME_D0 >> PCI_PM_CAP_PME_SHIFT;
	pdev->wakeup_prepared = true;
	pdev->d3hot_delay = 0;
	cfg->regs[pm_cap / 4] = PCI_CAP_ID_PM;
	cfg->regs[(pm_cap + PCI_PM_CTRL) / 4] = PCI_PM_CTRL_PME_ENABLE | PCI_D0;

	pdev->dev.power.can_wakeup = true;
	pdev->dev.power.wakeup = &ws;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;

	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, bcm4377->wake_armed);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_TRUE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_EXPECT_TRUE(test, pdev->state_saved);
	KUNIT_EXPECT_FALSE(test, pdev->wakeup_prepared);
	KUNIT_EXPECT_EQ(test, pdev->current_state, PCI_D3hot);
	pmcsr = cfg->regs[(pm_cap + PCI_PM_CTRL) / 4];
	KUNIT_EXPECT_EQ(test, pmcsr & PCI_PM_CTRL_PME_ENABLE, 0U);
	KUNIT_EXPECT_EQ(test, pmcsr & PCI_PM_CTRL_STATE_MASK, (u32)PCI_D3hot);

	/* Live MSI arriving while in D3hot must exit before touching MMIO. */
	KUNIT_EXPECT_EQ(test, bcm4377_irq(0, bcm4377), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, atomic_read(&bcm4377->irq_count), 0);

	/* Simulate PCI core resume back to D0 and verify driver resume clears irq_blocked. */
	KUNIT_ASSERT_EQ(test, pci_set_power_state(pdev, PCI_D0), 0);
	pci_restore_state(pdev);
	KUNIT_ASSERT_EQ(test, bcm4377_resume(&pdev->dev), 0);
	KUNIT_EXPECT_FALSE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_EXPECT_EQ(test, pdev->current_state, PCI_D0);

	/*
	 * With wakeup_prepared == false, pci_enable_wake(..., false) is a
	 * no-op: pci_pme_active(pdev, false) must still clear PME_ENABLE.
	 */
	pdev->wakeup_prepared = false;
	cfg->regs[(pm_cap + PCI_PM_CTRL) / 4] = PCI_PM_CTRL_PME_ENABLE | PCI_D0;
	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_EXPECT_EQ(test, pdev->current_state, PCI_D3hot);
	pmcsr = cfg->regs[(pm_cap + PCI_PM_CTRL) / 4];
	KUNIT_EXPECT_EQ(test, pmcsr & PCI_PM_CTRL_PME_ENABLE, 0U);
	KUNIT_EXPECT_EQ(test, pmcsr & PCI_PM_CTRL_STATE_MASK, (u32)PCI_D3hot);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));

	KUNIT_ASSERT_EQ(test, pci_set_power_state(pdev, PCI_D0), 0);
	pci_restore_state(pdev);
	KUNIT_ASSERT_EQ(test, bcm4377_resume(&pdev->dev), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);

	pdev->dev.power.can_wakeup = false;
	pm_suspend_target_state = saved_state;
#else
	kunit_skip(test, "requires CONFIG_PM_SLEEP and CONFIG_SUSPEND");
#endif
}

/*
 * Direct s2idle D3hot entry must exclude high-window radios and non-pci_d3_sleep
 * chips, roll back cleanly (without leaking irq_blocked) when D3hot transition
 * fails and D0 recovery succeeds, keep irq_blocked set when D0 recovery fails or
 * resume finds the device still out of D0, and yield irq_blocked ownership on
 * window-reset or hibernation restore paths.
 */
static void bcm4377_s2idle_d3hot_guards_and_rollback_test(struct kunit *test)
{
#if IS_ENABLED(CONFIG_PM_SLEEP) && IS_ENABLED(CONFIG_SUSPEND)
	struct bcm4377_test_ctx *ctx = test->priv;
	struct bcm4377_data *bcm4377 = ctx->bcm4377;
	struct pci_dev *pdev = ctx->pdev;
	struct bcm4377_kunit_cfg *cfg = bcm4377_test_attach_pci(test, bcm4377);
	struct wakeup_source ws = {};
	suspend_state_t saved_state = pm_suspend_target_state;
	const int pm_cap = 0x40;

	bcm4377_test_attach_hci(test, bcm4377);
	INIT_WORK(&bcm4377->resume_work, bcm4377_kunit_noop_work);
	INIT_WORK(&bcm4377->power_lost_work, bcm4377_kunit_noop_work);
	INIT_DELAYED_WORK(&bcm4377->setup_retry_work, bcm4377_kunit_noop_work);
	spin_lock_init(&bcm4377->resume_lock);

	pdev->pm_cap = pm_cap;
	pdev->current_state = PCI_D0;
	pdev->pme_support = PCI_PM_CAP_PME_D0 >> PCI_PM_CAP_PME_SHIFT;
	pdev->d3hot_delay = 0;
	cfg->regs[pm_cap / 4] = PCI_CAP_ID_PM;
	cfg->regs[(pm_cap + PCI_PM_CTRL) / 4] = PCI_D0;
	pdev->dev.power.can_wakeup = true;
	pdev->dev.power.wakeup = &ws;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;

	/* High-window BCM4388 must not enter direct D3hot in __bcm4377_suspend(). */
	bcm4377->dma_window_base = 1ULL << 40;
	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, pdev->state_saved);
	KUNIT_EXPECT_EQ(test, pdev->current_state, PCI_D0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_ASSERT_EQ(test, bcm4377_resume(&pdev->dev), 0);
	bcm4377->dma_window_base = 0;

	/* Chips without pci_d3_sleep (BCM4377) skip direct D3hot in __bcm4377_suspend(). */
	bcm4377->hw = &bcm4377_hw_variants[BCM4377];
	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, pdev->state_saved);
	KUNIT_EXPECT_EQ(test, pdev->current_state, PCI_D0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_ASSERT_EQ(test, bcm4377_resume(&pdev->dev), 0);

	/*
	 * BCM4378 (pci_d3_sleep=true, s2idle_d3hot_open_rings=false):
	 * powered off enters direct D3hot, while powered on with wakeup
	 * disabled skips direct D3hot to avoid open-ring resume timeouts.
	 */
	bcm4377->hw = &bcm4377_hw_variants[BCM4378];
	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->quiesced);
	KUNIT_EXPECT_TRUE(test, pdev->state_saved);
	KUNIT_EXPECT_EQ(test, pdev->current_state, PCI_D3hot);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_TRUE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_ASSERT_EQ(test, pci_set_power_state(pdev, PCI_D0), 0);
	pci_restore_state(pdev);
	KUNIT_ASSERT_EQ(test, bcm4377_resume(&pdev->dev), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);

	set_bit(HCI_UP, &bcm4377->hdev->flags);
	pdev->dev.power.wakeup = NULL;
	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, pdev->state_saved);
	KUNIT_EXPECT_EQ(test, pdev->current_state, PCI_D0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_ASSERT_EQ(test, bcm4377_resume(&pdev->dev), 0);
	clear_bit(HCI_UP, &bcm4377->hdev->flags);
	pdev->dev.power.wakeup = &ws;
	bcm4377->hw = &bcm4377_hw_variants[BCM4388];

	/*
	 * D3hot transition failure (!pm_cap -> -EIO while still in D0) rolls
	 * back PCI state, quiesce, and irq_blocked cleanly.
	 */
	pdev->pm_cap = 0;
	KUNIT_EXPECT_EQ(test, bcm4377_suspend(&pdev->dev), -EIO);
	KUNIT_EXPECT_FALSE(test, pdev->state_saved);
	KUNIT_EXPECT_EQ(test, pdev->current_state, PCI_D0);
	KUNIT_EXPECT_FALSE(test, bcm4377->quiesced);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);

	/*
	 * D3hot transition failure with inaccessible PMCSR (0xffff -> D3cold,
	 * D0 recovery fails) must keep irq_blocked set and clear state_saved.
	 */
	pdev->pm_cap = pm_cap;
	cfg->regs[(pm_cap + PCI_PM_CTRL) / 4] = 0xffff;
	cfg->ro_offset = pm_cap + PCI_PM_CTRL;
	KUNIT_EXPECT_EQ(test, bcm4377_suspend(&pdev->dev), -EIO);
	KUNIT_EXPECT_FALSE(test, pdev->state_saved);
	KUNIT_EXPECT_FALSE(test, bcm4377->quiesced);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);
	cfg->ro_offset = 0;

	/* Resume while still in D3hot must refuse BAR0 access and keep irq_blocked set. */
	WRITE_ONCE(bcm4377->irq_blocked, false);
	pdev->current_state = PCI_D0;
	cfg->regs[(pm_cap + PCI_PM_CTRL) / 4] = PCI_D0;
	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_TRUE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_EXPECT_EQ(test, bcm4377_resume(&pdev->dev), -EIO);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);

	/* Window reset in resume_noirq takes ownership of irq_blocked for power_lost_work. */
	WRITE_ONCE(bcm4377->irq_blocked, false);
	KUNIT_ASSERT_EQ(test, pci_set_power_state(pdev, PCI_D0), 0);
	pci_restore_state(pdev);
	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_ASSERT_EQ(test, pci_set_power_state(pdev, PCI_D0), 0);
	pci_restore_state(pdev);
	cfg->regs[BCM4377_PCIECFG_BAR0_WINDOW1 / 4] = 0;
	KUNIT_ASSERT_EQ(test, bcm4377_resume_noirq(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->windows_reset);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_ASSERT_EQ(test, bcm4377_resume(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	cancel_work_sync(&bcm4377->power_lost_work);

	/* Hibernation restore_noirq keeps irq_blocked set and clears d3hot ownership. */
	WRITE_ONCE(bcm4377->irq_blocked, false);
	KUNIT_ASSERT_EQ(test, bcm4377_suspend(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, bcm4377->d3hot_irq_blocked);
	KUNIT_ASSERT_EQ(test, bcm4377_restore_noirq(&pdev->dev), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(bcm4377->irq_blocked));
	KUNIT_EXPECT_FALSE(test, bcm4377->d3hot_irq_blocked);

	pdev->dev.power.can_wakeup = false;
	pm_suspend_target_state = saved_state;
#else
	kunit_skip(test, "requires CONFIG_PM_SLEEP and CONFIG_SUSPEND");
#endif
}

static struct kunit_case bcm4377_test_cases[] = {
	KUNIT_CASE(bcm4377_enqueue_uses_host_head_test),
	KUNIT_CASE(bcm4377_footer_event_len_test),
	KUNIT_CASE(bcm4377_fixup_codecs_v2_bcm4388_test),
	KUNIT_CASE(bcm4377_fixup_codecs_v2_multi_vendor_test),
	KUNIT_CASE(bcm4377_fixup_codecs_v2_ignored_test),
	KUNIT_CASE(bcm4377_mmio_ready_test),
	KUNIT_CASE(bcm4377_resume_absent_skips_bar0_test),
	KUNIT_CASE(bcm4377_resume_mmio_disabled_skips_bar0_test),
	KUNIT_CASE(bcm4377_read_rom_ready_guards_bar2_test),
	KUNIT_CASE(bcm4377_read_rom_ready_cold_rom_test),
	KUNIT_CASE(bcm4377_clamp_acl_mtu_test),
	KUNIT_CASE(bcm4377_handle_event_disabled_ring_test),
	KUNIT_CASE(bcm4377_create_transfer_ring_enqueue_error_test),
	KUNIT_CASE(bcm4377_hci_open_rings_d2h_fail_unwind_test),
	KUNIT_CASE(bcm4377_restore_noirq_blocks_irq_test),
	KUNIT_CASE(bcm4377_restore_blocks_irq_and_clears_state_test),
	KUNIT_CASE(bcm4377_power_lost_after_open_test),
	KUNIT_CASE(bcm4377_power_lost_serializes_open_test),
	KUNIT_CASE(bcm4377_open_reset_lock_contention_test),
	KUNIT_CASE(bcm4377_open_reset_removing_test),
	KUNIT_CASE(bcm4377_resume_power_lost_unblocks_timeout_test),
	KUNIT_CASE(bcm4377_resume_recovery_unblock_and_sleep_finish_test),
	KUNIT_CASE(bcm4377_create_transfer_ring_resets_msgids_test),
	KUNIT_CASE(bcm4377_hci_close_needs_reset_locks_rings_test),
	KUNIT_CASE(bcm4377_wait_for_state_ignores_signal_test),
	KUNIT_CASE(bcm4377_enqueue_wait_ignores_signal_test),
	KUNIT_CASE(bcm4377_stop_boot_dma_clears_master_test),
	KUNIT_CASE(bcm4377_devres_clear_master_remove_order_test),
	KUNIT_CASE(bcm4377_devres_clear_master_probe_rollback_test),
	KUNIT_CASE(bcm4377_poll_completion_uses_host_tail_test),
	KUNIT_CASE(bcm4377_reopen_keeps_completion_tail_test),
	KUNIT_CASE(bcm4377_reset_ring_state_clears_tails_test),
	KUNIT_CASE(bcm4377_enqueue_preserves_reused_msgid_event_test),
	KUNIT_CASE(bcm4377_completion_oob_transfer_ring_test),
	KUNIT_CASE(bcm4377_init_cfg_absent_device_test),
	KUNIT_CASE(bcm4377_periph_sleep_handshake_test),
	KUNIT_CASE(bcm4377_legacy_chip_keeps_awake_poke_test),
	KUNIT_CASE(bcm4377_irq_skips_bar2_when_running_test),
	KUNIT_CASE(bcm4377_runtime_pm_and_suspend_interaction_test),
	KUNIT_CASE(bcm4377_bcm4378_runtime_pm_test),
	KUNIT_CASE(bcm4377_bcm4387_runtime_pm_test),
	KUNIT_CASE(bcm4377_may_wakeup_requires_wake_source_test),
	KUNIT_CASE(bcm4377_s2idle_no_wake_enters_d3hot_test),
	KUNIT_CASE(bcm4377_s2idle_d3hot_guards_and_rollback_test),
	{}
};

static struct kunit_suite bcm4377_test_suite = {
	.name = "hci_bcm4377",
	.init = bcm4377_test_init,
	.test_cases = bcm4377_test_cases,
};

kunit_test_suite(bcm4377_test_suite);
