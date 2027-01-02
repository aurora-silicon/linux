// SPDX-License-Identifier: GPL-2.0-only
/* Apple N1 Beta HCI transport driver.
 *
 * The Centauri Control driver boots the shared firmware first. This driver
 * owns only the Beta (Bluetooth) PCI function and its ACIPC rings.
 */
#include <linux/apple-centauri.h>
#include <linux/bitmap.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/property.h>
#include <linux/random.h>
#include <linux/rculist.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/suspend.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#define CEN_ARENA_SIZE SZ_1M
#define CEN_MTR 0x2000
#define CEN_MCR 0x2200
#define CEN_MESSAGES 0x4000
#define CEN_RX 0x8000
#define CEN_TX 0xa000
#define CEN_FOOTER 260
#define CEN_STRIDE (16 + CEN_FOOTER)
#define CEN_RX_SLOTS 17
#define CEN_TX_SLOTS 5
#define CEN_LE_RX 0xc000
#define CEN_LE_TX 0xe000
#define CEN_LE_FOOTER 256
#define CEN_LE_STRIDE (16 + CEN_LE_FOOTER)
#define CEN_LE_SLOTS 17
#define CEN_MESSAGE_SLOTS 16
#define CEN_AUX_BASE 0x20000
#define CEN_POLL_GRACE_POLLS 25
#define CEN_POLL_STEP_POLLS 4
#define CEN_POLL_CONN_MAX_MS 8
#define CEN_POLL_ACTIVE_MAX_MS 50
#define CEN_POLL_CONNECTABLE_MAX_MS 250
#define CEN_POLL_QUIET_MAX_MS 1000
#define CEN_POLL_MAX_SHIFT 10

static bool accept_list;
module_param(accept_list, bool, 0444);
MODULE_PARM_DESC(accept_list, "Let the controller filter LE scans by its accept list (off: report its size as 0, the host filters)");

#ifndef HCI_OP_LE_SET_CIG_PARAMS_TEST
#define HCI_OP_LE_SET_CIG_PARAMS_TEST 0x2063
#endif

#define CEN_CIG_BYPASS_MODE_ONLY 2

struct cen_cis_params_test {
	u8 cis_id;
	u8 nse;
	__le16 c_sdu;
	__le16 p_sdu;
	__le16 c_pdu;
	__le16 p_pdu;
	u8 c_phy;
	u8 p_phy;
	u8 c_bn;
	u8 p_bn;
} __packed;

struct cen_cp_le_set_cig_params_test {
	u8 cig_id;
	u8 c_interval[3];
	u8 p_interval[3];
	u8 c_ft;
	u8 p_ft;
	__le16 iso_interval;
	u8 sca;
	u8 packing;
	u8 framing;
	u8 num_cis;
	struct cen_cis_params_test cis[] __counted_by(num_cis);
} __packed;

#define CEN_OP_READ_PROP_FEATURES 0xffa3
#define CEN_OP_HRB_CREATE_CONN 0xff7b
#define CEN_OP_HRB_SETUP_SYNC_CONN 0xfdc7
#define CEN_OP_HRB_ACCEPT_SYNC_CONN 0xfdf8
#define CEN_OP_WRITE_VOICE_CONFIG 0xfe10
#define CEN_OP_FLUSH_DUPLICATES 0xff3f
#define CEN_OP_CIG_ALLOWLIST_BYPASS 0xfd5f
#define CEN_PROP_HRB_CREATE BIT(9)
#define CEN_VOICE_TRANSPARENT 0x0003
#define CEN_VOICE_TRANSPARENT_16BIT 0x0063
/* Bits 13:10 select extended high-rate eSCO packet types; keep clear on standard calls. */
#define CEN_HRB_SYNC_PKT_HDR_MASK 0x3c00
#define CEN_MAX_HRB_CONNS 16
#define CEN_MAX_CIGS 0xf0
#define CEN_MAX_CIS_CONNS 8

struct cen_hrb_conn {
	bool valid;
	u16 handle;
	u8 bdaddr[6];
};

struct cen_aux_spec {
	u16 id, slots, footer;
	bool receive;
};

/* Beta's auxiliary rings. Only the ACL, SCO and LE Audio rings are armed (see
 * cen_aux_required()); the others keep their arena space unused. HCI and LE rings
 * have their own arenas.
 */
static const struct cen_aux_spec cen_aux_specs[] = {
	{ 2, 9, 2592, false }, /* ACL TX */
	{ 3, 9, 724, false },  /* SCO TX */
	{ 5, 9, 260, false },  /* LEA TX */
	{ 6, 5, 1024, false }, /* LLA TX */
	{ 8, 9, 2592, true },  /* ACL RX */
	{ 9, 9, 724, true },   /* SCO RX */
	{ 11, 9, 268, true },  /* LEA RX */
	{ 12, 128, 1024, true }, /* Firmware debug RX */
	{ 13, 17, 260, true }, /* LMP RX */
	{ 14, 9, 1304, false }, /* TSI TX */
	{ 15, 9, 1304, true }, /* TSI RX */
};

struct cen_aux_state {
	u32 offset, packets;
	u16 head, post, tail;
	bool opened;
};

struct cen_bt {
	struct pci_dev *pdev;
	struct hci_dev *hdev;
	struct dentry *debug;
	void __iomem *bar;
	u8 *arena;
	dma_addr_t dma;
	struct mutex lock;
	struct delayed_work poll;
	unsigned int idle_polls;
	struct delayed_work fault_work;
	bool faulted, removing;
	struct sk_buff_head txq;
	struct sk_buff_head acl_txq, le_txq, sco_txq, iso_txq;
	u16 acl_tx_head, le_tx_head, sco_tx_head, iso_tx_head;
	u16 message_head, message_tag, tx_head, rx_head, rx_post;
	u16 le_rx_head, le_rx_post, le_rx_tail;
	u32 le_rx_packets;
	u32 iso_tx, iso_ring_full;
	struct cen_aux_state aux[ARRAY_SIZE(cen_aux_specs)];
	bool ipc_requested, running;
	u8 startup_steps;
	bool hrb_supported, hrb_status_pending;
	u16 hrb_sync_pending_wire, hrb_sync_pending_orig;
	bool voice_hci_routed;
	struct cen_hrb_conn hrb_conns[CEN_MAX_HRB_CONNS];
	u32 proprietary_features, hrb_commands, hrb_status_events;
	u32 hrb_sync_commands, hrb_sync_status_events;
	u32 hrb_connection_events;
	u8 hrb_last_link_type;
	u32 scan_dup_rewritten, accept_list_hidden;
	bool dup_filter_fallback;
	bool cig_allowlist_bypassed;
	bool cig_test_pending;
	DECLARE_BITMAP(active_cigs, CEN_MAX_CIGS);
	u8 last_remove_cig;
	bool last_remove_cig_valid;
	struct {
		bool valid;
		bool established;
		u16 handle;
	} cis_conns[CEN_MAX_CIS_CONNS];
	bool cig_oom_logged;
	bool transport_paused, transport_sleep_sent, deep_d3;
	u32 saved_memswap[3];
	/* MSI backed by a DMA buffer, outside the PCI core's IRQ allocation. */
	struct {
		u32 lo, hi;
		u16 flags, data;
		u8 cap;
		bool saved;
	} sleep_msi;
};

static u16 cen_tail(struct cen_bt *bt, u16 ring)
{
	return le16_to_cpu(READ_ONCE(*(__le16 *)(bt->arena + 0x7a + ring * 2)));
}

static void cen_post(struct cen_bt *bt, u16 ring, u16 value)
{
	put_unaligned_le16(value, bt->arena + 0xa8 + ring * 2);
	dma_wmb();
	writel(value, bt->bar + 0x1000 + ring * 4);
}

static int cen_message(struct cen_bt *bt, const void *data, size_t length)
{
	u16 head = bt->message_head, tail, next = (head + 1) % CEN_MESSAGE_SLOTS;
	u16 tag = bt->message_tag + 1;
	u8 *descriptor = bt->arena + CEN_MTR + head * 16;
	u8 *completion = bt->arena + CEN_MCR + head * 32;
	int ret;

	if (head >= CEN_MESSAGE_SLOTS || !length || length > 512)
		return -EINVAL;
	memset(descriptor, 0, 16);
	memset(completion, 0, 32);
	memcpy(bt->arena + CEN_MESSAGES + head * 512, data, length);
	put_unaligned_le32(1 | (length << 8), descriptor);
	put_unaligned_le64(bt->dma + CEN_MESSAGES + head * 512, descriptor + 4);
	put_unaligned_le16(tag, descriptor + 12);
	cen_post(bt, 0, next);
	ret = read_poll_timeout(cen_tail, tail, tail == next,
			      100, 1500000, false, bt, 0);
	if (ret)
		return ret;
	/* The device publishes the message completion before advancing its head. */
	ret = read_poll_timeout(le16_to_cpu, tail, tail == next,
			      100, 1500000, false,
			      READ_ONCE(*(__le16 *)(bt->arena + 0x78)));
	if (ret)
		return ret;
	dma_rmb();
	if (get_unaligned_le16(completion + 4) != tag ||
	    get_unaligned_le16(completion + 6) != length ||
	    get_unaligned_le32(completion + 8))
		return -EPROTO;
	bt->message_head = next;
	bt->message_tag = tag;
	put_unaligned_le16(bt->message_head, bt->arena + 0xa6);
	dma_wmb();
	return 0;
}

static int cen_open_ring(struct cen_bt *bt, u16 id, u16 slots, u32 offset, u16 footer)
{
	u8 message[0x34] = { 1 };
	u32 words = footer / 4, shift = 0;

	if (!words || footer % 4)
		return -EINVAL;
	if (words > 255)
		shift = min_t(u32, __ffs(words), 4);
	if ((words >> shift) > 255)
		return -EINVAL;
	message[2] = words >> shift;
	message[3] = shift << 4;
	put_unaligned_le16(id, message + 4);
	put_unaligned_le64(bt->dma + offset, message + 8);
	put_unaligned_le64(~0ULL, message + 0x10);
	put_unaligned_le16(slots, message + 0x18);
	put_unaligned_le16(0xffff, message + 0x1a);
	put_unaligned_le16(id, message + 0x1c);
	put_unaligned_le16(0x40, message + 0x1e);
	return cen_message(bt, message, sizeof(message));
}

static void cen_rx_buffer(struct cen_bt *bt, u16 slot)
{
	u8 *descriptor = bt->arena + CEN_RX + slot * CEN_STRIDE;

	memset(descriptor, 0, CEN_STRIDE);
	put_unaligned_le32(1 | (CEN_FOOTER << 8), descriptor);
	put_unaligned_le16(slot + 1, descriptor + 12);
}

static void cen_le_rx_buffer(struct cen_bt *bt, u16 slot)
{
	u8 *descriptor = bt->arena + CEN_LE_RX + slot * CEN_LE_STRIDE;

	memset(descriptor, 0, CEN_LE_STRIDE);
	put_unaligned_le32(1 | (CEN_LE_FOOTER << 8), descriptor);
	put_unaligned_le16(slot + 1, descriptor + 12);
}

static void cen_skip_rx_attrs(struct cen_bt *bt, const char *kind,
			      const u8 *data, u32 offset, u32 length)
{
	u32 pos;

	/* Trailing RX metadata attributes follow the HCI data payload. */
	for (pos = offset; pos < length;) {
		if (!data[pos])
			break;
		if (data[pos] == 1)
			pos++;
		else if (data[pos] == 2 && length - pos >= 9)
			pos += 9;
		else {
			dev_warn_once(&bt->pdev->dev,
				      "Ignoring unknown %s RX trailing attribute %#x (remaining=%u)\n",
				      kind, data[pos], length - pos);
			break;
		}
	}
}

static void cen_receive_acl(struct cen_bt *bt, const u8 *data, u32 length)
{
	struct sk_buff *skb;
	u32 packet_length;

	if (length < HCI_ACL_HDR_SIZE) {
		bt->hdev->stat.err_rx++;
		dev_warn_ratelimited(&bt->pdev->dev,
				     "Dropping truncated ACL frame (len=%u)\n",
				     length);
		return;
	}
	packet_length = HCI_ACL_HDR_SIZE + get_unaligned_le16(data + 2);
	if (packet_length > length) {
		bt->hdev->stat.err_rx++;
		dev_warn_ratelimited(&bt->pdev->dev,
				     "Dropping malformed ACL frame (hdr_len=%u ring_len=%u)\n",
				     packet_length, length);
		return;
	}
	cen_skip_rx_attrs(bt, "ACL", data, packet_length, length);
	skb = bt_skb_alloc(packet_length, GFP_KERNEL);
	if (!skb) {
		bt->hdev->stat.err_rx++;
		return;
	}
	skb_put_data(skb, data, packet_length);
	hci_skb_pkt_type(skb) = HCI_ACLDATA_PKT;
	bt->hdev->stat.byte_rx += packet_length;
	hci_recv_frame(bt->hdev, skb);
}

static void cen_receive_sco(struct cen_bt *bt, const u8 *data, u32 length)
{
	struct sk_buff *skb;
	u32 packet_length;

	if (length < HCI_SCO_HDR_SIZE) {
		bt->hdev->stat.err_rx++;
		dev_warn_ratelimited(&bt->pdev->dev,
				     "Dropping truncated SCO frame (len=%u)\n",
				     length);
		return;
	}
	packet_length = HCI_SCO_HDR_SIZE + data[2];
	if (packet_length > length) {
		bt->hdev->stat.err_rx++;
		dev_warn_ratelimited(&bt->pdev->dev,
				     "Dropping malformed SCO frame (hdr_len=%u ring_len=%u)\n",
				     packet_length, length);
		return;
	}
	cen_skip_rx_attrs(bt, "SCO", data, packet_length, length);
	skb = bt_skb_alloc(packet_length, GFP_KERNEL);
	if (!skb) {
		bt->hdev->stat.err_rx++;
		return;
	}
	skb_put_data(skb, data, packet_length);
	hci_skb_pkt_type(skb) = HCI_SCODATA_PKT;
	bt->hdev->stat.byte_rx += packet_length;
	hci_recv_frame(bt->hdev, skb);
}

static void cen_receive_iso(struct cen_bt *bt, const u8 *data, u32 length)
{
	struct sk_buff *skb;
	u32 packet_length;

	/* Ring 11 prefixes each payload with an H4 packet indicator byte. */
	if (length < 1) {
		bt->hdev->stat.err_rx++;
		dev_warn_ratelimited(&bt->pdev->dev,
				     "Dropping empty ISO ring frame\n");
		return;
	}
	if (data[0] == HCI_ACLDATA_PKT) {
		cen_receive_acl(bt, data + 1, length - 1);
		return;
	}
	if (data[0] != HCI_ISODATA_PKT) {
		bt->hdev->stat.err_rx++;
		dev_warn_ratelimited(&bt->pdev->dev,
				     "Dropping unexpected ISO ring packet type %#x (len=%u)\n",
				     data[0], length);
		return;
	}
	data++;
	length--;
	if (length < HCI_ISO_HDR_SIZE) {
		bt->hdev->stat.err_rx++;
		dev_warn_ratelimited(&bt->pdev->dev,
				     "Dropping truncated ISO frame (len=%u)\n",
				     length);
		return;
	}
	packet_length = HCI_ISO_HDR_SIZE + (get_unaligned_le16(data + 2) & 0x3fff);
	if (packet_length > length) {
		bt->hdev->stat.err_rx++;
		dev_warn_ratelimited(&bt->pdev->dev,
				     "Dropping malformed ISO frame (hdr_len=%u ring_len=%u)\n",
				     packet_length, length);
		return;
	}
	cen_skip_rx_attrs(bt, "ISO", data, packet_length, length);
	skb = bt_skb_alloc(packet_length, GFP_KERNEL);
	if (!skb) {
		bt->hdev->stat.err_rx++;
		return;
	}
	skb_put_data(skb, data, packet_length);
	hci_skb_pkt_type(skb) = HCI_ISODATA_PKT;
	bt->hdev->stat.byte_rx += packet_length;
	hci_recv_frame(bt->hdev, skb);
}

static void cen_aux_rx_buffer(struct cen_bt *bt, unsigned int index, u16 slot)
{
	const struct cen_aux_spec *spec = &cen_aux_specs[index];
	u8 *descriptor = bt->arena + bt->aux[index].offset + slot * (16 + spec->footer);

	memset(descriptor, 0, 16 + spec->footer);
	put_unaligned_le32(1 | (spec->footer << 8), descriptor);
	put_unaligned_le16(slot + 1, descriptor + 12);
}

static bool cen_aux_required(u16 id)
{
	return id == 2 || id == 3 || id == 5 || id == 8 || id == 9 || id == 11;
}

static int cen_aux_start(struct cen_bt *bt)
{
	u32 offset = CEN_AUX_BASE;
	unsigned int i, slot;
	int ret;

	for (i = 0; i < ARRAY_SIZE(cen_aux_specs); i++) {
		const struct cen_aux_spec *spec = &cen_aux_specs[i];
		struct cen_aux_state *state = &bt->aux[i];
		u32 length = spec->slots * (16U + spec->footer);

		if (offset > CEN_ARENA_SIZE || length > CEN_ARENA_SIZE - offset)
			return -ENOSPC;
		state->offset = offset;
		offset = ALIGN(offset + length, SZ_4K);
		if (!cen_aux_required(spec->id))
			continue;
		ret = cen_open_ring(bt, spec->id, spec->slots, state->offset, spec->footer);
		if (ret) {
			dev_err(&bt->pdev->dev, "Auxiliary ring %u open failed: %d\n", spec->id, ret);
			return ret;
		}
		state->opened = true;
		if (!spec->receive)
			continue;
		for (slot = 0; slot < spec->slots - 1; slot++)
			cen_aux_rx_buffer(bt, i, slot);
		state->post = spec->slots - 1;
		cen_post(bt, spec->id, state->post);
	}
	return 0;
}

/*
 * Note how far the firmware has filled the ACL, SCO and ISO rings. Events have
 * a ring of their own, and data depends on them: the host drops a packet for a
 * connection it does not know yet, and refuses a channel on a link it does not
 * know to be encrypted. The event ring is read after this and delivered first,
 * so every event sent before a packet noted here is ahead of that packet.
 */
static int cen_note_data(struct cen_bt *bt)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cen_aux_specs); i++) {
		if (!bt->aux[i].opened || !cen_aux_specs[i].receive)
			continue;
		bt->aux[i].tail = cen_tail(bt, cen_aux_specs[i].id);
		if (bt->aux[i].tail >= cen_aux_specs[i].slots)
			return -EPROTO;
	}
	bt->le_rx_tail = cen_tail(bt, 10);
	if (bt->le_rx_tail >= CEN_LE_SLOTS)
		return -EPROTO;
	/* The event ring's tail must not be read before these. */
	dma_rmb();
	return 0;
}

static void cen_aux_drain(struct cen_bt *bt, bool repost, bool *active)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cen_aux_specs); i++) {
		const struct cen_aux_spec *spec = &cen_aux_specs[i];
		struct cen_aux_state *state = &bt->aux[i];
		int budget = spec->slots;

		if (!state->opened || !spec->receive)
			continue;
		while (state->head != state->tail && budget--) {
			u8 *descriptor = bt->arena + state->offset + state->head * (16 + spec->footer);
			u32 length;

			if (active)
				*active = true;
			dma_rmb();
			length = get_unaligned_le32(descriptor) >> 8;
			if (length > spec->footer) {
				bt->hdev->stat.err_rx++;
				dev_warn_ratelimited(&bt->pdev->dev,
						     "Dropping RX descriptor with bad length (ring=%u head=%u tail=%u len=%u)\n",
						     spec->id, state->head,
						     state->tail, length);
			} else {
				if (repost) {
					if (spec->id == 8)
						cen_receive_acl(bt, descriptor + 16, length);
					else if (spec->id == 9)
						cen_receive_sco(bt, descriptor + 16, length);
					else if (spec->id == 11)
						cen_receive_iso(bt, descriptor + 16, length);
				}
				state->packets++;
			}
			state->head = (state->head + 1) % spec->slots;
			if (repost) {
				cen_aux_rx_buffer(bt, i, state->post);
				state->post = (state->post + 1) % spec->slots;
				cen_post(bt, spec->id, state->post);
			}
		}
	}
}

/* Deliver what cen_note_data() has seen on every data ring. */
static void cen_drain_data(struct cen_bt *bt, bool *active)
{
	int budget = CEN_LE_SLOTS;

	cen_aux_drain(bt, true, active);
	while (bt->le_rx_head != bt->le_rx_tail && budget--) {
		u8 *descriptor = bt->arena + CEN_LE_RX + bt->le_rx_head * CEN_LE_STRIDE;
		u32 length;

		*active = true;
		dma_rmb();
		length = get_unaligned_le32(descriptor) >> 8;
		if (length > CEN_LE_FOOTER) {
			bt->hdev->stat.err_rx++;
			dev_warn_ratelimited(&bt->pdev->dev,
					     "Dropping RX descriptor with bad length (ring=10 head=%u tail=%u len=%u)\n",
					     bt->le_rx_head, bt->le_rx_tail, length);
		} else {
			bt->le_rx_packets++;
			cen_receive_acl(bt, descriptor + 16, length);
		}
		bt->le_rx_head = (bt->le_rx_head + 1) % CEN_LE_SLOTS;
		cen_le_rx_buffer(bt, bt->le_rx_post);
		bt->le_rx_post = (bt->le_rx_post + 1) % CEN_LE_SLOTS;
		cen_post(bt, 10, bt->le_rx_post);
	}
}

static int cen_start(struct cen_bt *bt)
{
	static const u16 indices[] = { 0x78, 0x7a, 0xa6, 0xa8 };
	u8 config[4] = { 9, 0, 0xff, 0xff };
	u32 status;
	int i, ret;

	put_unaligned_le16(0x300, bt->arena);
	put_unaligned_le16(0x68, bt->arena + 2);
	put_unaligned_le64(bt->dma + 0x68, bt->arena + 8);
	for (i = 0; i < ARRAY_SIZE(indices); i++)
		put_unaligned_le64(bt->dma + indices[i], bt->arena + 0x10 + i * 8);
	put_unaligned_le16(1, bt->arena + 0x30);
	put_unaligned_le16(22, bt->arena + 0x32);
	put_unaligned_le64(bt->dma + CEN_MCR, bt->arena + 0x34);
	put_unaligned_le64(bt->dma + CEN_MTR, bt->arena + 0x3c);
	put_unaligned_le16(16, bt->arena + 0x44);
	put_unaligned_le16(16, bt->arena + 0x46);
	/* MCR footer length is encoded in 4-byte words. */
	bt->arena[0x53] = 4;
	put_unaligned_le64(bt->dma + 0x10000, bt->arena + 0x58);
	pci_set_master(bt->pdev);
	writel(lower_32_bits(bt->dma), bt->bar + 0xc);
	writel(upper_32_bits(bt->dma), bt->bar + 0x10);
	writel(CEN_ARENA_SIZE, bt->bar + 0x14);
	bt->ipc_requested = true;
	writel(1, bt->bar + 0x107c);
	ret = readl_poll_timeout(bt->bar, status, status == 1, 100, 2000000);
	if (ret)
		return ret;
	dma_wmb();
	writel(lower_32_bits(bt->dma), bt->bar + 4);
	writel(upper_32_bits(bt->dma), bt->bar + 8);
	writel(2, bt->bar + 0x107c);
	ret = readl_poll_timeout(bt->bar, status, status == 2, 100, 2000000);
	if (ret)
		return ret;
	ret = cen_message(bt, config, sizeof(config));
	if (!ret)
		ret = cen_open_ring(bt, 7, CEN_RX_SLOTS, CEN_RX, CEN_FOOTER);
	if (!ret)
		ret = cen_open_ring(bt, 1, CEN_TX_SLOTS, CEN_TX, CEN_FOOTER);
	if (!ret)
		ret = cen_open_ring(bt, 10, CEN_LE_SLOTS, CEN_LE_RX, CEN_LE_FOOTER);
	if (!ret)
		ret = cen_open_ring(bt, 4, CEN_LE_SLOTS, CEN_LE_TX, CEN_LE_FOOTER);
	if (ret)
		return ret;
	for (i = 0; i < CEN_RX_SLOTS - 1; i++)
		cen_rx_buffer(bt, i);
	bt->rx_post = CEN_RX_SLOTS - 1;
	cen_post(bt, 7, bt->rx_post);
	for (i = 0; i < CEN_LE_SLOTS - 1; i++)
		cen_le_rx_buffer(bt, i);
	bt->le_rx_post = CEN_LE_SLOTS - 1;
	cen_post(bt, 10, bt->le_rx_post);
	return cen_aux_start(bt);
}

static void cen_hrb_clear(struct cen_bt *bt)
{
	memset(bt->hrb_conns, 0, sizeof(bt->hrb_conns));
	bt->hrb_status_pending = false;
	bt->hrb_sync_pending_wire = 0;
	bt->hrb_sync_pending_orig = 0;
}

static void cen_hrb_track_add(struct cen_bt *bt, u16 handle, const u8 bdaddr[6])
{
	unsigned int i, free_slot = CEN_MAX_HRB_CONNS;

	handle &= 0x0fff;
	for (i = 0; i < CEN_MAX_HRB_CONNS; i++) {
		if (bt->hrb_conns[i].valid && bt->hrb_conns[i].handle == handle) {
			memcpy(bt->hrb_conns[i].bdaddr, bdaddr, 6);
			return;
		}
		if (!bt->hrb_conns[i].valid && free_slot == CEN_MAX_HRB_CONNS)
			free_slot = i;
	}
	if (free_slot < CEN_MAX_HRB_CONNS) {
		bt->hrb_conns[free_slot].valid = true;
		bt->hrb_conns[free_slot].handle = handle;
		memcpy(bt->hrb_conns[free_slot].bdaddr, bdaddr, 6);
	}
}

static void cen_hrb_track_del(struct cen_bt *bt, u16 handle)
{
	unsigned int i;

	handle &= 0x0fff;
	for (i = 0; i < CEN_MAX_HRB_CONNS; i++) {
		if (bt->hrb_conns[i].valid && bt->hrb_conns[i].handle == handle)
			bt->hrb_conns[i].valid = false;
	}
}

static void cen_cis_clear(struct cen_bt *bt)
{
	memset(bt->cis_conns, 0, sizeof(bt->cis_conns));
}

static void cen_cis_track_update(struct cen_bt *bt, u16 handle,
				 bool established)
{
	unsigned int i, free_slot = CEN_MAX_CIS_CONNS;

	handle &= 0x0fff;
	if (handle > 0x0eff)
		return;
	for (i = 0; i < CEN_MAX_CIS_CONNS; i++) {
		if (bt->cis_conns[i].valid && bt->cis_conns[i].handle == handle) {
			if (established)
				bt->cis_conns[i].established = true;
			return;
		}
		if (!bt->cis_conns[i].valid && free_slot == CEN_MAX_CIS_CONNS)
			free_slot = i;
	}
	if (free_slot < CEN_MAX_CIS_CONNS) {
		bt->cis_conns[free_slot].valid = true;
		bt->cis_conns[free_slot].established = established;
		bt->cis_conns[free_slot].handle = handle;
	}
}

static void cen_cis_track_clear_pending(struct cen_bt *bt)
{
	unsigned int i;

	for (i = 0; i < CEN_MAX_CIS_CONNS; i++) {
		if (bt->cis_conns[i].valid && !bt->cis_conns[i].established)
			bt->cis_conns[i].valid = false;
	}
}

static void cen_cis_track_del(struct cen_bt *bt, u16 handle)
{
	unsigned int i;

	handle &= 0x0fff;
	for (i = 0; i < CEN_MAX_CIS_CONNS; i++) {
		if (bt->cis_conns[i].valid && bt->cis_conns[i].handle == handle)
			bt->cis_conns[i].valid = false;
	}
}

static void cen_cig_state_clear(struct cen_bt *bt)
{
	bitmap_zero(bt->active_cigs, CEN_MAX_CIGS);
	cen_cis_clear(bt);
	bt->last_remove_cig_valid = false;
	bt->cig_oom_logged = false;
	bt->cig_test_pending = false;
}

static void cen_cig_on_cmd_queued(struct cen_bt *bt, const struct sk_buff *skb)
{
	u16 opcode;

	if (hci_skb_pkt_type(skb) != HCI_COMMAND_PKT ||
	    skb->len < HCI_COMMAND_HDR_SIZE)
		return;
	opcode = get_unaligned_le16(skb->data);
	if (opcode == HCI_OP_LE_CREATE_CIS &&
	    skb->len >= HCI_COMMAND_HDR_SIZE + sizeof(struct hci_cp_le_create_cis)) {
		const struct hci_cp_le_create_cis *cp =
			(const void *)(skb->data + HCI_COMMAND_HDR_SIZE);
		u8 n = cp->num_cis;
		int i;

		if (skb->len != HCI_COMMAND_HDR_SIZE + struct_size(cp, cis, n))
			return;
		for (i = 0; i < n; i++) {
			u16 cis_h = le16_to_cpu(cp->cis[i].cis_handle);
			u16 acl_h = le16_to_cpu(cp->cis[i].acl_handle);

			bt_dev_dbg(bt->hdev,
				   "LE Create CIS[%d/%u]: cis_handle=0x%04x acl_handle=0x%04x",
				   i, n, cis_h, acl_h);
			cen_cis_track_update(bt, cis_h, false);
		}
	} else if (opcode == HCI_OP_LE_REMOVE_CIG &&
		   skb->len == HCI_COMMAND_HDR_SIZE + 1) {
		bt->last_remove_cig = skb->data[HCI_COMMAND_HDR_SIZE];
		bt->last_remove_cig_valid = true;
	}
}

static void cen_cig_handle_event(struct cen_bt *bt, const struct sk_buff *skb)
{
	if (skb->len == 6 && skb->data[0] == HCI_EV_CMD_STATUS &&
	    get_unaligned_le16(skb->data + 4) == HCI_OP_LE_CREATE_CIS &&
	    skb->data[2]) {
		cen_cis_track_clear_pending(bt);
		return;
	}
	if (skb->len >= 6 && skb->data[0] == HCI_EV_CMD_COMPLETE) {
		u16 opcode = get_unaligned_le16(skb->data + 3);
		u8 status = skb->data[5];

		if (opcode == HCI_OP_RESET && !status) {
			cen_cig_state_clear(bt);
		} else if (opcode == HCI_OP_LE_SET_CIG_PARAMS ||
			   opcode == HCI_OP_LE_SET_CIG_PARAMS_TEST) {
			u8 cig_id = skb->len >= 7 ? skb->data[6] : 0xff;

			if (!status && cig_id < CEN_MAX_CIGS) {
				__set_bit(cig_id, bt->active_cigs);
				bt->cig_oom_logged = false;
			} else if (status == 0x07 && !bt->cig_oom_logged) {
				bt->cig_oom_logged = true;
				bt_dev_err(bt->hdev,
					   "LE Set CIG Params failed (0x07): controller out of CIG capacity (cig=%u active_cigs=%*pbl)",
					   cig_id, CEN_MAX_CIGS, bt->active_cigs);
			}
		} else if (opcode == HCI_OP_LE_REMOVE_CIG) {
			u8 cig_id = skb->len >= 7 ? skb->data[6] :
				    (bt->last_remove_cig_valid ?
				     bt->last_remove_cig : 0xff);

			if ((!status || status == 0x02) && cig_id < CEN_MAX_CIGS) {
				__clear_bit(cig_id, bt->active_cigs);
				if (bitmap_empty(bt->active_cigs, CEN_MAX_CIGS))
					cen_cis_clear(bt);
			}
			bt->last_remove_cig_valid = false;
		}
		return;
	}
	if (skb->len >= HCI_EVENT_HDR_SIZE + 1 && skb->data[0] == HCI_EV_LE_META &&
	    skb->data[2] == HCI_EVT_LE_CIS_ESTABLISHED &&
	    skb->len >= HCI_EVENT_HDR_SIZE + 1 + sizeof(struct hci_evt_le_cis_established)) {
		const struct hci_evt_le_cis_established *ev = (const void *)(skb->data + 3);

		if (!ev->status)
			cen_cis_track_update(bt, le16_to_cpu(ev->handle), true);
		else
			cen_cis_track_del(bt, le16_to_cpu(ev->handle));
	}
}

static bool cen_hrb_has_handle(const struct cen_bt *bt, u16 handle)
{
	unsigned int i;

	handle &= 0x0fff;
	for (i = 0; i < CEN_MAX_HRB_CONNS; i++) {
		if (bt->hrb_conns[i].valid && bt->hrb_conns[i].handle == handle)
			return true;
	}
	return false;
}

static bool cen_hrb_has_bdaddr(const struct cen_bt *bt, const u8 bdaddr[6])
{
	unsigned int i;

	for (i = 0; i < CEN_MAX_HRB_CONNS; i++) {
		if (bt->hrb_conns[i].valid &&
		    !memcmp(bt->hrb_conns[i].bdaddr, bdaddr, 6))
			return true;
	}
	return false;
}

static u16 cen_hrb_sync_pkt_mask(u16 pkt_type)
{
	return pkt_type & ~CEN_HRB_SYNC_PKT_HDR_MASK;
}

static u8 cen_hrb_normalize_link_type(u8 ev_code, u8 link_type)
{
	if (ev_code == HCI_EV_CONN_COMPLETE && (link_type & 0xfe) == 0xf0)
		return ACL_LINK;
	if (ev_code == HCI_EV_SYNC_CONN_COMPLETE && link_type >= 0xf0)
		return ESCO_LINK;
	if (ev_code == HCI_EV_CONN_REQUEST) {
		if ((link_type & 0xfe) == 0xf0)
			return ACL_LINK;
		if ((link_type & 0xfe) == 0xf2)
			return ESCO_LINK;
	}
	return link_type;
}

static const struct hci_cp_le_set_cig_params *
cen_cig_get_params(const struct sk_buff *skb)
{
	const struct hci_cp_le_set_cig_params *cp;
	u8 n;

	if (skb->len < HCI_COMMAND_HDR_SIZE + sizeof(*cp))
		return NULL;
	cp = (const void *)(skb->data + HCI_COMMAND_HDR_SIZE);
	n = cp->num_cis;
	if (n == 0 || n > 2 ||
	    skb->len != HCI_COMMAND_HDR_SIZE + struct_size(cp, cis, n))
		return NULL;
	return cp;
}

static bool cen_cig_is_unidir_sink(const struct hci_cp_le_set_cig_params *cp)
{
	int i;

	for (i = 0; i < cp->num_cis; i++) {
		if (le16_to_cpu(cp->cis[i].c_sdu) == 0 ||
		    le16_to_cpu(cp->cis[i].p_sdu) != 0)
			return false;
	}
	return true;
}

static u8 cen_cig_pick_phy(u8 phys)
{
	if (phys & 0x02)
		return 0x02;
	if (phys & 0x01)
		return 0x01;
	if (phys & 0x04)
		return 0x04;
	return 0;
}

static bool cen_cig_params_test_eligible(const struct cen_bt *bt,
					 const struct sk_buff *skb)
{
	const struct hci_cp_le_set_cig_params *cp;
	u32 c_int, iso_int;
	int i;

	if (!READ_ONCE(bt->cig_allowlist_bypassed))
		return false;

	cp = cen_cig_get_params(skb);
	if (!cp || cp->framing != 0 || !cen_cig_is_unidir_sink(cp))
		return false;

	c_int = get_unaligned_le24(cp->c_interval);
	if (c_int < 5000 || (c_int % 1250) != 0)
		return false;
	iso_int = c_int / 1250;
	if (iso_int < 4 || iso_int > 0x0c80)
		return false;

	for (i = 0; i < cp->num_cis; i++) {
		u16 c_sdu = le16_to_cpu(cp->cis[i].c_sdu);

		if (cp->cis[i].c_rtn == 0 || c_sdu > 251 ||
		    !cen_cig_pick_phy(cp->cis[i].c_phys))
			return false;
		if (cp->cis[i].p_phys && !cen_cig_pick_phy(cp->cis[i].p_phys))
			return false;
	}
	return true;
}

static u32 cen_translate_cig_params_test(struct cen_bt *bt,
					 const struct sk_buff *skb,
					 const struct hci_cp_le_set_cig_params *cp,
					 u8 *command, u16 footer)
{
	struct cen_cp_le_set_cig_params_test *test;
	u32 c_int, int_ms, ft_c, param_len;
	u16 c_lat, iso_int;
	u8 n = cp->num_cis, max_nse, nse0 = 0;
	int i;

	param_len = struct_size(test, cis, n);
	if (HCI_COMMAND_HDR_SIZE + param_len > footer)
		return skb->len;

	c_int = get_unaligned_le24(cp->c_interval);
	c_lat = le16_to_cpu(cp->c_latency);
	iso_int = c_int / 1250;
	int_ms = c_int / 1000;
	ft_c = (c_lat > 10) ? (c_lat - 10) / int_ms : 1;
	ft_c = clamp_t(u32, ft_c, 1, 3);
	max_nse = (n == 1) ? 4 : 3;

	put_unaligned_le16(HCI_OP_LE_SET_CIG_PARAMS_TEST, command);
	command[2] = param_len;

	test = (struct cen_cp_le_set_cig_params_test *)(command + HCI_COMMAND_HDR_SIZE);
	test->cig_id = cp->cig_id;
	put_unaligned_le24(c_int, test->c_interval);
	put_unaligned_le24(255, test->p_interval);
	test->c_ft = ft_c;
	test->p_ft = 1;
	test->iso_interval = cpu_to_le16(iso_int);
	test->sca = 7;
	test->packing = 1;
	test->framing = 0;
	test->num_cis = n;

	for (i = 0; i < n; i++) {
		u16 c_sdu = le16_to_cpu(cp->cis[i].c_sdu);
		u8 nse = clamp_t(u32, (u32)cp->cis[i].c_rtn + 1, 2, max_nse);
		u8 c_phy = cen_cig_pick_phy(cp->cis[i].c_phys);
		u8 p_phy = cen_cig_pick_phy(cp->cis[i].p_phys);

		if (i == 0)
			nse0 = nse;
		test->cis[i].cis_id = cp->cis[i].cis_id;
		test->cis[i].nse = nse;
		test->cis[i].c_sdu = cpu_to_le16(c_sdu);
		test->cis[i].p_sdu = 0;
		test->cis[i].c_pdu = cpu_to_le16(c_sdu);
		test->cis[i].p_pdu = 0;
		test->cis[i].c_phy = c_phy;
		test->cis[i].p_phy = p_phy ? p_phy : c_phy;
		test->cis[i].c_bn = 1;
		test->cis[i].p_bn = 0;
	}

	bt->cig_test_pending = true;
	bt_dev_dbg(bt->hdev,
		   "LE Set CIG Params -> 0x2063: cig=%u int=%u lat=%u n=%u sdu0=%u rtn0=%u iso_int=%u nse=%u bn=1 ft=%u pack=1",
		   cp->cig_id, c_int, c_lat, n,
		   le16_to_cpu(cp->cis[0].c_sdu), cp->cis[0].c_rtn,
		   iso_int, nse0, ft_c);

	return HCI_COMMAND_HDR_SIZE + param_len;
}

static int cen_transmit(struct cen_bt *bt, struct sk_buff_head *queue,
			u16 ring, u16 slots, u32 offset, u16 footer, u16 *head,
			bool *active)
{
	struct sk_buff *skb;
	u16 tail, next;
	u8 *descriptor;
	u32 wire_length;
	bool posted = false;

	while (!skb_queue_empty(queue)) {
		tail = cen_tail(bt, ring);
		if (tail >= slots)
			return -EPROTO;
		next = (*head + 1) % slots;
		if (next == tail) {
			if (ring == 5)
				bt->iso_ring_full++;
			break;
		}
		dma_rmb();
		skb = skb_dequeue(queue);
		if (!skb)
			break;
		if (active)
			*active = true;
		descriptor = bt->arena + offset + *head * (16 + footer);
		memset(descriptor, 0, 16 + footer);
		put_unaligned_le16(*head + 1, descriptor + 12);
		if (ring == 5) {
			descriptor[16] = HCI_ISODATA_PKT;
			memcpy(descriptor + 17, skb->data, skb->len);
			wire_length = skb->len + 1;
		} else {
			memcpy(descriptor + 16, skb->data, skb->len);
			wire_length = skb->len;
		}
		if (ring == 1 && get_unaligned_le16(skb->data) == HCI_OP_RESET) {
			cen_hrb_clear(bt);
			bt->cig_test_pending = false;
		}
		if (ring == 1 &&
		    get_unaligned_le16(skb->data) == HCI_OP_LE_SET_CIG_PARAMS &&
		    cen_cig_params_test_eligible(bt, skb)) {
			const struct hci_cp_le_set_cig_params *cp =
				cen_cig_get_params(skb);

			if (cp)
				wire_length = cen_translate_cig_params_test(bt, skb, cp,
									    descriptor + 16,
									    footer);
		}
		if (ring == 1 && READ_ONCE(bt->hrb_supported) &&
		    get_unaligned_le16(skb->data) == HCI_OP_CREATE_CONN) {
			u8 *command = descriptor + 16;

			/* Extended Create Connection extends the 13-byte HCI
			 * parameter payload with two zero bytes while leaving
			 * the core's skb opcode unchanged.
			 */
			put_unaligned_le16(CEN_OP_HRB_CREATE_CONN, command);
			command[2] = 15;
			command[HCI_COMMAND_HDR_SIZE + 9] = 0;
			command[HCI_COMMAND_HDR_SIZE + 12] = 0;
			wire_length = HCI_COMMAND_HDR_SIZE + 15;
			bt->hrb_status_pending = true;
			bt->hrb_commands++;
		}
		if (ring == 1 &&
		    get_unaligned_le16(skb->data) == HCI_OP_SETUP_SYNC_CONN &&
		    skb->len == HCI_COMMAND_HDR_SIZE + sizeof(struct hci_cp_setup_sync_conn)) {
			u8 *command = descriptor + 16;
			u16 handle = get_unaligned_le16(command + HCI_COMMAND_HDR_SIZE);

			/* Firmware requires 16-bit 2's complement input format
			 * alongside transparent air coding (0x0063 vs 0x0003).
			 */
			if (get_unaligned_le16(command + HCI_COMMAND_HDR_SIZE + 12) ==
			    CEN_VOICE_TRANSPARENT)
				put_unaligned_le16(CEN_VOICE_TRANSPARENT_16BIT,
						   command + HCI_COMMAND_HDR_SIZE + 12);
			/* Extended links (0xf0/0xf1) require the 18-byte
			 * extended synchronous setup command with 24-bit
			 * packet type mask and high-rate packet bits masked off.
			 */
			if (READ_ONCE(bt->hrb_supported) &&
			    cen_hrb_has_handle(bt, handle)) {
				u16 pkt = get_unaligned_le16(command + HCI_COMMAND_HDR_SIZE + 15);

				put_unaligned_le16(CEN_OP_HRB_SETUP_SYNC_CONN, command);
				command[2] = 18;
				put_unaligned_le16(cen_hrb_sync_pkt_mask(pkt),
						   command + HCI_COMMAND_HDR_SIZE + 15);
				command[HCI_COMMAND_HDR_SIZE + 17] = 0;
				wire_length = HCI_COMMAND_HDR_SIZE + 18;
				bt->hrb_sync_pending_wire = CEN_OP_HRB_SETUP_SYNC_CONN;
				bt->hrb_sync_pending_orig = HCI_OP_SETUP_SYNC_CONN;
				bt->hrb_sync_commands++;
			}
		}
		if (ring == 1 &&
		    get_unaligned_le16(skb->data) == HCI_OP_ACCEPT_SYNC_CONN_REQ &&
		    skb->len == HCI_COMMAND_HDR_SIZE + sizeof(struct hci_cp_accept_sync_conn_req)) {
			u8 *command = descriptor + 16;

			if (get_unaligned_le16(command + HCI_COMMAND_HDR_SIZE + 16) ==
			    CEN_VOICE_TRANSPARENT)
				put_unaligned_le16(CEN_VOICE_TRANSPARENT_16BIT,
						   command + HCI_COMMAND_HDR_SIZE + 16);
			if (READ_ONCE(bt->hrb_supported) &&
			    cen_hrb_has_bdaddr(bt, command + HCI_COMMAND_HDR_SIZE)) {
				u16 pkt = get_unaligned_le16(command + HCI_COMMAND_HDR_SIZE + 19);

				put_unaligned_le16(CEN_OP_HRB_ACCEPT_SYNC_CONN, command);
				command[2] = 22;
				put_unaligned_le16(cen_hrb_sync_pkt_mask(pkt),
						   command + HCI_COMMAND_HDR_SIZE + 19);
				command[HCI_COMMAND_HDR_SIZE + 21] = 0;
				wire_length = HCI_COMMAND_HDR_SIZE + 22;
				bt->hrb_sync_pending_wire = CEN_OP_HRB_ACCEPT_SYNC_CONN;
				bt->hrb_sync_pending_orig = HCI_OP_ACCEPT_SYNC_CONN_REQ;
				bt->hrb_sync_commands++;
			}
		}
		put_unaligned_le32(1 | (wire_length << 8), descriptor);
		*head = next;
		posted = true;
		if (hci_skb_pkt_type(skb) == HCI_COMMAND_PKT)
			bt->hdev->stat.cmd_tx++;
		else if (hci_skb_pkt_type(skb) == HCI_ACLDATA_PKT)
			bt->hdev->stat.acl_tx++;
		else if (hci_skb_pkt_type(skb) == HCI_SCODATA_PKT)
			bt->hdev->stat.sco_tx++;
		else if (hci_skb_pkt_type(skb) == HCI_ISODATA_PKT)
			bt->iso_tx++;
		bt->hdev->stat.byte_tx += wire_length;
		kfree_skb(skb);
	}
	if (posted)
		cen_post(bt, ring, *head);
	return 0;
}

/* The N1 reports legacy scan responses in LE Extended Advertising Reports with an event type whose low
 * byte is 0x18 (legacy PDU and scan response, neither connectable nor scannable) and other bits in the
 * high byte (seen: 0x2518, 0x2618, 0x2718). Linux accepts only the Core values 0x1a and 0x1b for a
 * legacy scan response and drops anything else as "Unknown advertising packet type", so report the
 * low byte 0x18 as 0x1a and keep the high byte.
 */
static void cen_normalize_ext_adv(struct sk_buff *skb)
{
	unsigned int offset = HCI_EVENT_HDR_SIZE + 2, reports;

	if (skb->len < offset + 1 || skb->data[0] != HCI_EV_LE_META ||
	    skb->data[2] != HCI_EV_LE_EXT_ADV_REPORT)
		return;
	reports = skb->data[3];
	while (reports--) {
		struct hci_ev_le_ext_adv_info *info;

		if (offset + sizeof(*info) > skb->len)
			return;
		info = (struct hci_ev_le_ext_adv_info *)(skb->data + offset);
		if ((le16_to_cpu(info->type) & 0x00ff) == 0x0018)
			info->type = cpu_to_le16((le16_to_cpu(info->type) & 0xff00) | 0x001a);
		offset += sizeof(*info) + info->length;
	}
}

static u16 cen_clamp_mtu(u16 reported, u16 max_mtu)
{
	return reported > max_mtu ? max_mtu : reported;
}

/*
 * When a paired LE device is put on the accept list and hci_sync scans
 * passively with filter policy 1, the N1 sends no advertising report and no
 * other event at all, so the connection is never made. Unless accept_list is
 * set, report an accept list of size 0: hci_update_accept_list_sync() then
 * finds no room and scans with filter policy 0, and the host matches
 * pend_le_conns itself, as for a controller whose list is full.
 */
static void cen_fixup_event(struct cen_bt *bt, struct sk_buff *skb)
{
	if (skb->len >= 7 && skb->data[0] == HCI_EV_CMD_COMPLETE &&
	    get_unaligned_le16(skb->data + 3) == HCI_OP_LE_READ_ACCEPT_LIST_SIZE &&
	    !skb->data[5] && !accept_list) {
		bt_dev_info(bt->hdev, "LE accept list (%u entries) not used; the host filters scans",
			    skb->data[6]);
		skb->data[6] = 0;
		bt->accept_list_hidden++;
	}
	if (skb->len >= HCI_EVENT_HDR_SIZE + 3 + sizeof(struct hci_rp_read_buffer_size) &&
	    skb->data[0] == HCI_EV_CMD_COMPLETE &&
	    get_unaligned_le16(skb->data + 3) == HCI_OP_READ_BUFFER_SIZE &&
	    !skb->data[5]) {
		struct hci_rp_read_buffer_size *rp = (void *)(skb->data + 5);
		u16 max_acl = cen_aux_specs[0].footer - HCI_ACL_HDR_SIZE;
		u16 acl_mtu = le16_to_cpu(rp->acl_mtu);

		if (acl_mtu > max_acl) {
			bt_dev_warn(bt->hdev,
				    "Clamping ACL MTU from %u to ring slot limit %u",
				    acl_mtu, max_acl);
			rp->acl_mtu = cpu_to_le16(cen_clamp_mtu(acl_mtu, max_acl));
		}
		if (!rp->sco_mtu || !le16_to_cpu(rp->sco_max_pkt)) {
			bt_dev_info(bt->hdev,
				    "Controller reported SCO buffers %u:%u; using ring defaults 60:8",
				    rp->sco_mtu, le16_to_cpu(rp->sco_max_pkt));
			if (!rp->sco_mtu)
				rp->sco_mtu = 60;
			if (!le16_to_cpu(rp->sco_max_pkt))
				rp->sco_max_pkt = cpu_to_le16(8);
		}
	}
	if (skb->len >= HCI_EVENT_HDR_SIZE + 3 + sizeof(struct hci_rp_le_read_buffer_size) &&
	    skb->data[0] == HCI_EV_CMD_COMPLETE &&
	    get_unaligned_le16(skb->data + 3) == HCI_OP_LE_READ_BUFFER_SIZE &&
	    !skb->data[5]) {
		struct hci_rp_le_read_buffer_size *rp = (void *)(skb->data + 5);
		u16 max_le = CEN_LE_FOOTER - HCI_ACL_HDR_SIZE;
		u16 le_mtu = le16_to_cpu(rp->le_mtu);

		if (le_mtu > max_le) {
			bt_dev_warn(bt->hdev,
				    "Clamping LE ACL MTU from %u to ring slot limit %u",
				    le_mtu, max_le);
			rp->le_mtu = cpu_to_le16(cen_clamp_mtu(le_mtu, max_le));
		}
	}
	if (skb->len >= HCI_EVENT_HDR_SIZE + 3 + sizeof(struct hci_rp_le_read_buffer_size_v2) &&
	    skb->data[0] == HCI_EV_CMD_COMPLETE &&
	    get_unaligned_le16(skb->data + 3) == HCI_OP_LE_READ_BUFFER_SIZE_V2 &&
	    !skb->data[5]) {
		struct hci_rp_le_read_buffer_size_v2 *rp = (void *)(skb->data + 5);
		u16 max_le = CEN_LE_FOOTER - HCI_ACL_HDR_SIZE;
		u16 max_iso = cen_aux_specs[2].footer - 1 - HCI_ISO_HDR_SIZE;
		u16 le_mtu = le16_to_cpu(rp->acl_mtu);
		u16 iso_mtu = le16_to_cpu(rp->iso_mtu);

		if (le_mtu > max_le) {
			bt_dev_warn(bt->hdev,
				    "Clamping LE ACL MTU from %u to ring slot limit %u",
				    le_mtu, max_le);
			rp->acl_mtu = cpu_to_le16(cen_clamp_mtu(le_mtu, max_le));
		}
		if (iso_mtu > max_iso) {
			bt_dev_warn(bt->hdev,
				    "Clamping LE ISO MTU from %u to ring slot limit %u",
				    iso_mtu, max_iso);
			rp->iso_mtu = cpu_to_le16(cen_clamp_mtu(iso_mtu, max_iso));
		}
	}
	cen_cig_handle_event(bt, skb);
}

static bool cen_rx_pending(struct cen_bt *bt)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cen_aux_specs); i++) {
		if (!bt->aux[i].opened || !cen_aux_specs[i].receive)
			continue;
		if (bt->aux[i].head != cen_tail(bt, cen_aux_specs[i].id))
			return true;
	}
	if (bt->le_rx_head != cen_tail(bt, 10))
		return true;
	return bt->rx_head != cen_tail(bt, 7);
}

static bool cen_tx_ready(struct cen_bt *bt, struct sk_buff_head *queue,
			 u16 ring, u16 slots, u16 head)
{
	if (skb_queue_empty(queue))
		return false;
	return (head + 1) % slots != cen_tail(bt, ring);
}

static bool cen_work_pending(struct cen_bt *bt)
{
	return cen_rx_pending(bt) ||
	       cen_tx_ready(bt, &bt->txq, 1, CEN_TX_SLOTS, bt->tx_head) ||
	       (bt->aux[0].opened &&
		cen_tx_ready(bt, &bt->acl_txq, 2, cen_aux_specs[0].slots,
			     bt->acl_tx_head)) ||
	       cen_tx_ready(bt, &bt->le_txq, 4, CEN_LE_SLOTS, bt->le_tx_head) ||
	       (bt->aux[1].opened &&
		cen_tx_ready(bt, &bt->sco_txq, 3, cen_aux_specs[1].slots,
			     bt->sco_tx_head)) ||
	       (bt->aux[2].opened &&
		cen_tx_ready(bt, &bt->iso_txq, 5, cen_aux_specs[2].slots,
			     bt->iso_tx_head));
}

static bool cen_has_conns(struct hci_dev *hdev)
{
	bool active;

	rcu_read_lock();
	active = list_first_or_null_rcu(&hdev->conn_hash.list,
					struct hci_conn, list) != NULL;
	rcu_read_unlock();
	return active;
}

static bool cen_has_rt_audio(struct hci_dev *hdev)
{
	return READ_ONCE(hdev->conn_hash.sco_num) ||
	       READ_ONCE(hdev->conn_hash.cis_num) ||
	       READ_ONCE(hdev->conn_hash.bis_num);
}

static unsigned int cen_poll_max_ms(struct hci_dev *hdev)
{
	if (cen_has_conns(hdev))
		return CEN_POLL_CONN_MAX_MS;
	if (test_bit(HCI_INQUIRY, &hdev->flags) ||
	    test_bit(HCI_ISCAN, &hdev->flags) ||
	    hci_dev_test_flag(hdev, HCI_LE_SCAN) ||
	    hci_dev_test_flag(hdev, HCI_ADVERTISING) ||
	    hci_dev_test_flag(hdev, HCI_LE_ADV) ||
	    hci_dev_test_flag(hdev, HCI_LE_PER_ADV) ||
	    hci_dev_test_flag(hdev, HCI_PA_SYNC) ||
	    hci_dev_test_flag(hdev, HCI_DISCOVERABLE) ||
	    hci_dev_test_flag(hdev, HCI_PERIODIC_INQ) ||
	    hci_dev_test_flag(hdev, HCI_CMD_PENDING) ||
	    hci_dev_test_flag(hdev, HCI_USER_CHANNEL))
		return CEN_POLL_ACTIVE_MAX_MS;
	if (test_bit(HCI_PSCAN, &hdev->flags) ||
	    hci_dev_test_flag(hdev, HCI_CONNECTABLE))
		return CEN_POLL_CONNECTABLE_MAX_MS;
	return CEN_POLL_QUIET_MAX_MS;
}

static unsigned int cen_poll_delay_ms(unsigned int idle_polls,
				      unsigned int max_ms)
{
	unsigned int shift, delay_ms;

	if (idle_polls < CEN_POLL_GRACE_POLLS)
		return 1;
	shift = (idle_polls - CEN_POLL_GRACE_POLLS) / CEN_POLL_STEP_POLLS + 1;
	if (shift > CEN_POLL_MAX_SHIFT)
		shift = CEN_POLL_MAX_SHIFT;
	delay_ms = 1U << shift;
	return delay_ms > max_ms ? max_ms : delay_ms;
}

static unsigned int cen_next_poll_delay_ms(struct cen_bt *bt, bool active,
					   bool work_pending,
					   unsigned int max_ms)
{
	if (work_pending) {
		bt->idle_polls = 0;
		return 0;
	}
	if (active) {
		bt->idle_polls = 0;
		return 1;
	}
	if (bt->idle_polls < UINT_MAX)
		bt->idle_polls++;
	return cen_poll_delay_ms(bt->idle_polls, max_ms);
}

static void cen_queue_fault_locked(struct cen_bt *bt)
{
	bt->running = false;
	if (!bt->removing && !bt->faulted) {
		bt->faulted = true;
		queue_delayed_work(system_freezable_wq, &bt->fault_work, 2 * HZ);
	}
}

static void cen_poll(struct work_struct *work)
{
	struct cen_bt *bt = container_of(to_delayed_work(work), struct cen_bt, poll);
	struct hci_dev *hdev = bt->hdev;
	struct sk_buff *skb;
	u16 tail;
	u8 *descriptor;
	u32 length, exec = 2, ipc = 2;
	int budget = CEN_RX_SLOTS;
	bool active = false;
	unsigned int delay_ms;

	mutex_lock(&bt->lock);
	if (!bt->running || READ_ONCE(bt->transport_paused))
		goto unlock;
	exec = readl(bt->bar + 0x18);
	ipc = readl(bt->bar);
	if (exec != 2 || ipc != 2) {
		/* Count already completed frames after abort, without posting
		 * any more buffers or ringing doorbells to the failed firmware.
		 */
		if (ipc == 2 && !cen_note_data(bt))
			cen_aux_drain(bt, false, NULL);
		goto protocol_error;
	}
	if (cen_note_data(bt))
		goto protocol_error;
	tail = cen_tail(bt, 7);
	if (tail >= CEN_RX_SLOTS)
		goto protocol_error;
	while (bt->rx_head != tail && budget--) {
		active = true;
		dma_rmb();
		descriptor = bt->arena + CEN_RX + bt->rx_head * CEN_STRIDE;
		length = get_unaligned_le32(descriptor) >> 8;
		if (length < HCI_EVENT_HDR_SIZE || length > CEN_FOOTER ||
		    length != descriptor[17] + HCI_EVENT_HDR_SIZE) {
			hdev->stat.err_rx++;
			dev_warn_ratelimited(&bt->pdev->dev,
					     "Dropping malformed event (ring=7 head=%u tail=%u len=%u plen=%u)\n",
					     bt->rx_head, tail, length,
					     descriptor[17]);
			bt->rx_head = (bt->rx_head + 1) % CEN_RX_SLOTS;
			cen_rx_buffer(bt, bt->rx_post);
			bt->rx_post = (bt->rx_post + 1) % CEN_RX_SLOTS;
			cen_post(bt, 7, bt->rx_post);
			continue;
		}
		skb = bt_skb_alloc(length, GFP_KERNEL);
		if (skb) {
			skb_put_data(skb, descriptor + 16, length);
			/* The firmware's status belongs to the standard connection
			 * request tracked by Linux. Restore only its opcode while
			 * preserving status and command credit.
			 */
			if (bt->hrb_status_pending && length == 6 &&
			    skb->data[0] == HCI_EV_CMD_STATUS &&
			    get_unaligned_le16(skb->data + 4) == CEN_OP_HRB_CREATE_CONN) {
				put_unaligned_le16(HCI_OP_CREATE_CONN, skb->data + 4);
				bt->hrb_status_pending = false;
				bt->hrb_status_events++;
			}
			if (bt->hrb_sync_pending_wire && length == 6 &&
			    skb->data[0] == HCI_EV_CMD_STATUS &&
			    get_unaligned_le16(skb->data + 4) == bt->hrb_sync_pending_wire) {
				put_unaligned_le16(bt->hrb_sync_pending_orig, skb->data + 4);
				bt->hrb_sync_pending_wire = 0;
				bt->hrb_sync_pending_orig = 0;
				bt->hrb_sync_status_events++;
			}
			if (bt->cig_test_pending && length >= 6 &&
			    skb->data[0] == HCI_EV_CMD_COMPLETE &&
			    get_unaligned_le16(skb->data + 3) == HCI_OP_LE_SET_CIG_PARAMS_TEST) {
				put_unaligned_le16(HCI_OP_LE_SET_CIG_PARAMS, skb->data + 3);
				bt->cig_test_pending = false;
			} else if (bt->cig_test_pending && length == 6 &&
				   skb->data[0] == HCI_EV_CMD_STATUS &&
				   get_unaligned_le16(skb->data + 4) ==
				   HCI_OP_LE_SET_CIG_PARAMS_TEST) {
				put_unaligned_le16(HCI_OP_LE_SET_CIG_PARAMS, skb->data + 4);
				bt->cig_test_pending = false;
			}
			/* Normalize vendor 0xf0/0xf1 Connection Complete link types
			 * to standard ACL_LINK so HCI matches the pending connection,
			 * and record the handle so subsequent SCO setup uses the
			 * extended synchronous command.
			 */
			if (READ_ONCE(bt->hrb_supported) &&
			    length == HCI_EVENT_HDR_SIZE + sizeof(struct hci_ev_conn_complete) &&
			    skb->data[0] == HCI_EV_CONN_COMPLETE &&
			    (skb->data[11] & 0xfe) == 0xf0) {
				bt->hrb_last_link_type = skb->data[11];
				if (!skb->data[2])
					cen_hrb_track_add(bt,
							  get_unaligned_le16(skb->data + 3),
							  skb->data + 5);
				skb->data[11] = cen_hrb_normalize_link_type(HCI_EV_CONN_COMPLETE,
									    skb->data[11]);
				bt->hrb_connection_events++;
			}
			if (READ_ONCE(bt->hrb_supported) &&
			    length == HCI_EVENT_HDR_SIZE +
				      sizeof(struct hci_ev_sync_conn_complete) &&
			    skb->data[0] == HCI_EV_SYNC_CONN_COMPLETE &&
			    skb->data[11] >= 0xf0) {
				skb->data[11] = cen_hrb_normalize_link_type(
					HCI_EV_SYNC_CONN_COMPLETE, skb->data[11]);
			}
			if (READ_ONCE(bt->hrb_supported) &&
			    length == HCI_EVENT_HDR_SIZE + sizeof(struct hci_ev_conn_request) &&
			    skb->data[0] == HCI_EV_CONN_REQUEST &&
			    skb->data[11] >= 0xf0)
				skb->data[11] = cen_hrb_normalize_link_type(HCI_EV_CONN_REQUEST,
									    skb->data[11]);
			if (length == HCI_EVENT_HDR_SIZE + sizeof(struct hci_ev_disconn_complete) &&
			    skb->data[0] == HCI_EV_DISCONN_COMPLETE &&
			    !skb->data[2]) {
				u16 disconn_handle = get_unaligned_le16(skb->data + 3);

				cen_hrb_track_del(bt, disconn_handle);
				cen_cis_track_del(bt, disconn_handle);
			}
			cen_normalize_ext_adv(skb);
			cen_fixup_event(bt, skb);
			/* A link's data comes before its end. */
			if (skb->data[0] == HCI_EV_DISCONN_COMPLETE)
				cen_drain_data(bt, &active);
			hci_skb_pkt_type(skb) = HCI_EVENT_PKT;
			hdev->stat.byte_rx += length;
			hci_recv_frame(hdev, skb);
		} else {
			hdev->stat.err_rx++;
		}
		bt->rx_head = (bt->rx_head + 1) % CEN_RX_SLOTS;
		cen_rx_buffer(bt, bt->rx_post);
		bt->rx_post = (bt->rx_post + 1) % CEN_RX_SLOTS;
		cen_post(bt, 7, bt->rx_post);
	}
	cen_drain_data(bt, &active);
	if (cen_transmit(bt, &bt->txq, 1, CEN_TX_SLOTS, CEN_TX,
			 CEN_FOOTER, &bt->tx_head, &active))
		goto protocol_error;
	/* cen_aux_specs[0/1/2] are BR/EDR ACL (2), SCO (3), and ISO (5) TX rings. */
	if ((bt->aux[2].opened &&
	     cen_transmit(bt, &bt->iso_txq, 5, cen_aux_specs[2].slots,
			  bt->aux[2].offset, cen_aux_specs[2].footer,
			  &bt->iso_tx_head, &active)) ||
	    (bt->aux[0].opened &&
	     cen_transmit(bt, &bt->acl_txq, 2, cen_aux_specs[0].slots,
			  bt->aux[0].offset, cen_aux_specs[0].footer,
			  &bt->acl_tx_head, &active)) ||
	    cen_transmit(bt, &bt->le_txq, 4, CEN_LE_SLOTS, CEN_LE_TX,
			 CEN_LE_FOOTER, &bt->le_tx_head, &active) ||
	    (bt->aux[1].opened &&
	     cen_transmit(bt, &bt->sco_txq, 3, cen_aux_specs[1].slots,
			  bt->aux[1].offset, cen_aux_specs[1].footer,
			  &bt->sco_tx_head, &active)))
		goto protocol_error;
	/*
	 * Beta's MSI is a DMA-backed mailbox the firmware programs itself, not a
	 * vector the PCI core hands out (see cen_resume_noirq()), so the rings
	 * are polled. Back off the interval while idle to avoid waking CPUs
	 * continuously when no Bluetooth traffic is flowing, while keeping 1 ms
	 * polling whenever ISO/CIS/BIS/SCO real-time audio links are active.
	 */
	delay_ms = cen_next_poll_delay_ms(bt,
					  active || cen_has_rt_audio(hdev),
					  cen_work_pending(bt),
					  cen_poll_max_ms(hdev));
	mod_delayed_work(system_power_efficient_wq, &bt->poll,
			 delay_ms ? msecs_to_jiffies(delay_ms) : 0);
	goto unlock;
protocol_error:
	if (exec == 2 && ipc == 2) {
		exec = readl(bt->bar + 0x18);
		ipc = readl(bt->bar);
	}
	bt->running = false;
	hdev->stat.err_rx++;
	dev_err(&bt->pdev->dev, "Beta transport stopped (exec=%u ipc=%u)\n",
		exec, ipc);
	/*
	 * ipc != 2 alone means the host gave up IPC ownership, which teardown
	 * handles. A firmware that left execution state 2 never recovers on
	 * its own, so wait 2 s, drop links, and ask function 0 to warm-reset.
	 */
	if (exec != 2 && !READ_ONCE(bt->transport_paused))
		cen_queue_fault_locked(bt);
unlock:
	mutex_unlock(&bt->lock);
}

static void cen_fault_work(struct work_struct *work)
{
	struct cen_bt *bt = container_of(to_delayed_work(work), struct cen_bt,
					 fault_work);

	mutex_lock(&bt->lock);
	if (bt->removing) {
		mutex_unlock(&bt->lock);
		return;
	}
	if (READ_ONCE(bt->transport_paused)) {
		queue_delayed_work(system_freezable_wq, &bt->fault_work, 2 * HZ);
		mutex_unlock(&bt->lock);
		return;
	}
	mutex_unlock(&bt->lock);
	dev_err(&bt->pdev->dev,
		"Beta transport stopped 2 s ago; requesting an N1 restart\n");
	hci_reset_dev(bt->hdev);
	apple_centauri_n1_beta_fault(bt->pdev, "Bluetooth transport stopped");
}

/*
 * Beta ACIPC host-sleep uses BAR0 + 0x1078 for sleep_control (3 = sleep,
 * 0 = wake) and polls peripheral_info.sleep_status at context + 0x70
 * (3 = asleep, <= 1 = awake). Keep all ring doorbells paused until wake.
 */
static u32 cen_sleep_status(struct cen_bt *bt)
{
	dma_rmb();
	return le32_to_cpu(READ_ONCE(*(__le32 *)(bt->arena + 0x70)));
}

static int cen_transport_state(struct cen_bt *bt, bool asleep, bool *posted)
{
	u32 status;
	int ret;

	lockdep_assert_held(&bt->lock);
	if (posted)
		*posted = false;
	if (readl(bt->bar + 0x18) != 2 || readl(bt->bar) != 2)
		return -EIO;
	dma_wmb();
	writel(asleep ? 3 : 0, bt->bar + 0x1078);
	if (posted)
		*posted = true;
	ret = read_poll_timeout(cen_sleep_status, status,
				(asleep ? status == 3 : status <= 1) ||
				readl(bt->bar + 0x18) != 2,
				100, 2000000, false, bt);
	dma_rmb();
	if (readl(bt->bar + 0x18) != 2)
		ret = -EIO;
	dev_dbg(&bt->pdev->dev,
		"ACIPC host %s: ret=%d status=%u exec=%u ipc=%u\n",
		asleep ? "sleep" : "wake", ret, status,
		readl(bt->bar + 0x18), readl(bt->bar));
	return ret;
}

static int cen_transport_wake_locked(struct cen_bt *bt)
{
	int ret;

	lockdep_assert_held(&bt->lock);
	if (!bt->transport_sleep_sent)
		return 0;

	ret = cen_transport_state(bt, false, NULL);
	if (!ret) {
		bt->transport_sleep_sent = false;
		return 0;
	}
	/*
	 * Clear transport_sleep_sent if firmware stopped or host IPC ownership
	 * dropped. On a timeout with exec=2 and ipc=2, keep it set so a later
	 * open retries wake instead of ringing doorbells against a sleeping
	 * transport.
	 */
	if (readl(bt->bar + 0x18) != 2 || readl(bt->bar) != 2)
		bt->transport_sleep_sent = false;
	return ret;
}

static int cen_transport_sleep_locked(struct cen_bt *bt)
{
	bool posted;
	int ret;

	lockdep_assert_held(&bt->lock);
	if (!bt->ipc_requested || readl(bt->bar + 0x18) != 2 ||
	    readl(bt->bar) != 2)
		return 0;
	if (bt->transport_sleep_sent && cen_sleep_status(bt) == 3)
		return 0;

	ret = cen_transport_state(bt, true, &posted);
	if (!ret || posted)
		bt->transport_sleep_sent = true;
	return ret;
}

static void cen_transport_sleep_unwind_locked(struct cen_bt *bt)
{
	lockdep_assert_held(&bt->lock);
	if (readl(bt->bar + 0x18) != 2) {
		bt->transport_sleep_sent = false;
		cen_queue_fault_locked(bt);
		return;
	}
	if (bt->transport_sleep_sent && cen_transport_wake_locked(bt) &&
	    readl(bt->bar + 0x18) != 2)
		cen_queue_fault_locked(bt);
}

static int cen_hci_open(struct hci_dev *hdev)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);
	int ret;

	mutex_lock(&bt->lock);
	if (bt->removing || bt->faulted) {
		mutex_unlock(&bt->lock);
		return -ENETDOWN;
	}
	if (!READ_ONCE(bt->transport_paused)) {
		ret = cen_transport_wake_locked(bt);
		if (ret) {
			u32 exec = readl(bt->bar + 0x18);
			u32 ipc = readl(bt->bar);

			dev_err(&bt->pdev->dev,
				"Beta host wake failed on open (ret=%d exec=%u ipc=%u)\n",
				ret, exec, ipc);
			if (exec != 2)
				cen_queue_fault_locked(bt);
			mutex_unlock(&bt->lock);
			return ret;
		}
		bt->running = true;
		bt->idle_polls = 0;
		mod_delayed_work(system_power_efficient_wq, &bt->poll, 0);
	} else {
		bt->running = true;
		bt->idle_polls = 0;
	}
	mutex_unlock(&bt->lock);
	return 0;
}

static bool cen_transport_running(struct cen_bt *bt)
{
	bool running;

	mutex_lock(&bt->lock);
	running = bt->running && !READ_ONCE(bt->transport_paused);
	mutex_unlock(&bt->lock);
	return running;
}

static int cen_hci_shutdown(struct hci_dev *hdev)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);
	DECLARE_BITMAP(cigs, CEN_MAX_CIGS);
	u16 cis_handles[CEN_MAX_CIS_CONNS];
	unsigned int i, n_cis = 0;
	unsigned int cig;

	mutex_lock(&bt->lock);
	if (!bt->running || READ_ONCE(bt->transport_paused)) {
		mutex_unlock(&bt->lock);
		return 0;
	}
	bitmap_copy(cigs, bt->active_cigs, CEN_MAX_CIGS);
	for (i = 0; i < CEN_MAX_CIS_CONNS; i++) {
		if (bt->cis_conns[i].valid)
			cis_handles[n_cis++] = bt->cis_conns[i].handle;
	}
	mutex_unlock(&bt->lock);

	if (bitmap_empty(cigs, CEN_MAX_CIGS) && !n_cis)
		return 0;

	/* hci_dev_close_sync() invokes hdev->shutdown() before flushing
	 * hdev->conn_hash. Disconnect any active CIS handles first so the controller
	 * does not reject LE Remove CIG (0x2065) with Command Disallowed (0x0c) and
	 * leave CIG state allocated across subsequent HCI Reset.
	 */
	for (i = 0; i < n_cis; i++) {
		struct hci_cp_disconnect dc = {
			.handle = cpu_to_le16(cis_handles[i]),
			.reason = HCI_ERROR_REMOTE_USER_TERM,
		};
		int err;

		if (!cen_transport_running(bt))
			goto out_clear;
		err = __hci_cmd_sync_status_sk(hdev, HCI_OP_DISCONNECT,
					       sizeof(dc), &dc,
					       HCI_EV_DISCONN_COMPLETE,
					       msecs_to_jiffies(500), NULL);
		if (err && err != -ENOTCONN) {
			bt_dev_warn(hdev,
				    "CIS disconnect (handle=0x%04x) on shutdown returned %d",
				    cis_handles[i], err);
			if (err == -ENETDOWN || !cen_transport_running(bt))
				goto out_clear;
		}
	}

	for_each_set_bit(cig, cigs, CEN_MAX_CIGS) {
		u8 cig_id = cig;
		struct sk_buff *skb;

		if (!cen_transport_running(bt))
			break;
		skb = __hci_cmd_sync(hdev, HCI_OP_LE_REMOVE_CIG, sizeof(cig_id),
				     &cig_id, HCI_CMD_TIMEOUT);
		if (IS_ERR(skb)) {
			long err = PTR_ERR(skb);

			bt_dev_warn(hdev,
				    "LE Remove CIG (0x2065) on shutdown failed for cig=%u: %ld",
				    cig_id, err);
			if (err == -ETIMEDOUT || err == -ENETDOWN ||
			    !cen_transport_running(bt))
				break;
		} else {
			u8 st = skb->len ? skb->data[0] : 0xff;

			if (st && st != 0x02)
				bt_dev_warn(hdev,
					    "LE Remove CIG (0x2065) on shutdown returned status=0x%02x for cig=%u",
					    st, cig_id);
			kfree_skb(skb);
		}
	}

out_clear:
	mutex_lock(&bt->lock);
	cen_cig_state_clear(bt);
	mutex_unlock(&bt->lock);

	return 0;
}

static int cen_hci_close(struct hci_dev *hdev)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);
	int ret;

	mutex_lock(&bt->lock);
	bt->running = false;
	bt->idle_polls = 0;
	cen_cig_state_clear(bt);
	cen_hrb_clear(bt);
	mutex_unlock(&bt->lock);
	cancel_delayed_work_sync(&bt->poll);
	skb_queue_purge(&bt->txq);
	skb_queue_purge(&bt->acl_txq);
	skb_queue_purge(&bt->le_txq);
	skb_queue_purge(&bt->sco_txq);
	skb_queue_purge(&bt->iso_txq);
	mutex_lock(&bt->lock);
	if (!bt->running && !bt->removing && !bt->faulted &&
	    !READ_ONCE(bt->transport_paused)) {
		ret = cen_transport_sleep_locked(bt);
		if (ret) {
			dev_warn(&bt->pdev->dev,
				 "Beta idle host sleep failed: %d (exec=%u ipc=%u)\n",
				 ret, readl(bt->bar + 0x18), readl(bt->bar));
			cen_transport_sleep_unwind_locked(bt);
		}
	}
	mutex_unlock(&bt->lock);
	return 0;
}

static void cen_hci_reset(struct hci_dev *hdev)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);
	bool paused;
	u32 exec, ipc;

	mutex_lock(&bt->lock);
	bt->hrb_status_pending = false;
	bt->hrb_sync_pending_wire = 0;
	bt->hrb_sync_pending_orig = 0;
	bt->cig_test_pending = false;
	bt->last_remove_cig_valid = false;
	paused = READ_ONCE(bt->transport_paused);
	if (!paused && bt->bar && bt->arena) {
		exec = readl(bt->bar + 0x18);
		ipc = readl(bt->bar);
		bt_dev_err(hdev,
			   "HCI command timeout (exec=%u ipc=%u running=%u tx=%u/%u rx=%u/%u)",
			   exec, ipc, bt->running, bt->tx_head, cen_tail(bt, 1),
			   bt->rx_head, cen_tail(bt, 7));
	} else {
		bt_dev_err(hdev,
			   "HCI command timeout while transport unavailable (running=%u paused=%u)",
			   bt->running, paused);
	}
	if (bt->running && !paused) {
		bt->idle_polls = 0;
		mod_delayed_work(system_power_efficient_wq, &bt->poll, 0);
	}
	mutex_unlock(&bt->lock);
}

static int cen_vendor_command(struct hci_dev *hdev, u16 opcode,
			      const void *data, u8 length)
{
	struct sk_buff *skb;
	int ret;

	skb = __hci_cmd_sync(hdev, opcode, length, data, HCI_INIT_TIMEOUT);
	if (IS_ERR(skb))
		return PTR_ERR(skb);
	ret = skb->len < 1 ? -EPROTO : -bt_to_errno(skb->data[0]);
	kfree_skb(skb);
	return ret;
}

static int cen_hci_reset_dup_filter(struct hci_dev *hdev)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);
	static const u8 flags;
	int ret;

	if (READ_ONCE(bt->dup_filter_fallback))
		return 0;
	ret = __hci_cmd_sync_status(hdev, CEN_OP_FLUSH_DUPLICATES,
				    sizeof(flags), &flags, HCI_CMD_TIMEOUT);
	if (ret) {
		bt_dev_warn(hdev,
			    "Duplicate filter reset failed (%d); falling back to host filtering",
			    ret);
		WRITE_ONCE(bt->dup_filter_fallback, true);
	}
	return 0;
}

static int cen_hci_post_init(struct hci_dev *hdev)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);
	static const u8 voice_hci[6] = { 0x01, 0x00, 0xff, 0xff, 0xff, 0xff };
	struct sk_buff *skb;
	u32 features;
	int ret;

	/* Route synchronous voice audio over the HCI SCO rings (3/9). */
	ret = cen_vendor_command(hdev, CEN_OP_WRITE_VOICE_CONFIG,
				 voice_hci, sizeof(voice_hci));
	if (ret) {
		bt_dev_dbg(hdev, "Voice HCI routing command returned %d", ret);
		WRITE_ONCE(bt->voice_hci_routed, false);
	} else {
		WRITE_ONCE(bt->voice_hci_routed, true);
	}

	WRITE_ONCE(bt->cig_allowlist_bypassed, false);
	{
		u8 mode = CEN_CIG_BYPASS_MODE_ONLY;

		ret = cen_vendor_command(hdev, CEN_OP_CIG_ALLOWLIST_BYPASS,
					 &mode, sizeof(mode));
		if (ret) {
			bt_dev_warn(hdev,
				    "CIG allowlist bypass (0x%04x mode=%u) failed: %d; falling back to preset normalization",
				    CEN_OP_CIG_ALLOWLIST_BYPASS, mode, ret);
		} else {
			WRITE_ONCE(bt->cig_allowlist_bypassed, true);
			bt_dev_dbg(hdev,
				   "CIG allowlist bypass enabled (0x%04x mode=%u)",
				   CEN_OP_CIG_ALLOWLIST_BYPASS, mode);
		}
	}

	WRITE_ONCE(bt->hrb_supported, false);
	skb = __hci_cmd_sync(hdev, CEN_OP_READ_PROP_FEATURES, 0, NULL,
			     HCI_INIT_TIMEOUT);
	if (IS_ERR(skb))
		return PTR_ERR(skb);
	ret = skb->len == 5 ? -bt_to_errno(skb->data[0]) : -EPROTO;
	features = skb->len == 5 ? get_unaligned_le32(skb->data + 1) : 0;
	kfree_skb(skb);
	WRITE_ONCE(bt->proprietary_features, features);
	if (!ret && !(features & CEN_PROP_HRB_CREATE))
		ret = -EOPNOTSUPP;
	if (ret) {
		bt_dev_warn(hdev, "Firmware connection command unavailable: %d",
			    ret);
		return 0;
	}
	WRITE_ONCE(bt->hrb_supported, true);
	bt_dev_dbg(hdev, "Extended Create Connection capability confirmed");
	return 0;
}

/*
 * The factory address in network byte order, for WriteBdAddr, from the
 * standard local-bd-address (least significant byte first; the loader fills
 * it from the ADT for the bluetooth0 alias). As in btcentauri_t6050.c.
 */
static int cen_bt_address(struct device *dev, u8 address[6])
{
	u8 bd[6];
	int i, ret;

	if (device_property_count_u8(dev, "local-bd-address") != 6)
		return -ENOENT;
	ret = device_property_read_u8_array(dev, "local-bd-address", bd, sizeof(bd));
	if (ret)
		return ret;
	for (i = 0; i < 6; i++)
		address[i] = bd[5 - i];
	if (is_zero_ether_addr(address) || is_broadcast_ether_addr(address))
		return -EINVAL;
	return 0;
}

static int cen_hci_set_bdaddr(struct hci_dev *hdev, const bdaddr_t *bdaddr)
{
	u8 address[6];
	int i;

	for (i = 0; i < 6; i++)
		address[i] = bdaddr->b[5 - i];
	if (is_zero_ether_addr(address) || is_broadcast_ether_addr(address))
		return -EINVAL;
	return cen_vendor_command(hdev, 0xfc06, address, sizeof(address));
}

static int cen_hci_setup(struct hci_dev *hdev)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);
	u8 address[6], init_done[16], seed[24];
	int ret;

	/*
	 * Without WriteBdAddr the controller reports BD_ADDR 00:00:00:00:00:00
	 * and bluetoothd ignores it ("No Bluetooth address for index 0").
	 */
	if (cen_bt_address(&bt->pdev->dev, address)) {
		bt_dev_info(hdev, "No factory local-bd-address from the loader");
		return 0;
	}

	/* Controller initialization runs WriteBdAddr, InitDone, and RNG seed
	 * before the core's standard HCI Reset sequence.
	 */
	get_random_bytes(seed, sizeof(seed));
	memset(init_done, 0xff, sizeof(init_done));
	ret = cen_vendor_command(hdev, 0xfc06, address, sizeof(address));
	if (ret)
		goto out;
	WRITE_ONCE(bt->startup_steps, 1);
	ret = cen_vendor_command(hdev, 0xff0b, init_done, sizeof(init_done));
	if (ret)
		goto out;
	WRITE_ONCE(bt->startup_steps, 2);
	ret = cen_vendor_command(hdev, 0xfe44, seed, sizeof(seed));
	if (!ret)
		WRITE_ONCE(bt->startup_steps, 3);
out:
	memzero_explicit(seed, sizeof(seed));
	if (ret)
		bt_dev_err(hdev, "Native startup stopped after %u commands: %d",
			   bt->startup_steps, ret);
	else
		bt_dev_info(hdev, "Native startup accepted; factory address in use");
	return ret;
}

static int cen_hci_flush(struct hci_dev *hdev)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);

	skb_queue_purge(&bt->txq);
	skb_queue_purge(&bt->acl_txq);
	skb_queue_purge(&bt->le_txq);
	skb_queue_purge(&bt->sco_txq);
	skb_queue_purge(&bt->iso_txq);
	return 0;
}

/*
 * Fallback for controllers that reject LE Set CIG Parameters (0x2062)
 * outside a restricted set of BAP parameter combinations when 0xfd5f
 * bypass is unavailable.
 *
 * Observed accepted combinations use SCA=7, Packing=1 (Interleaved),
 * Framing=0 (Unframed), and PHY=2 (LE 2M) in both directions; accepted
 * unidirectional sink combinations use a 10 ms SDU interval
 * (c_int=10000, p_int=255, lat=95/5, rtn=13/0).
 */
static void cen_normalize_cig_params(struct cen_bt *bt, struct sk_buff *skb)
{
	struct hci_cp_le_set_cig_params *cp;
	u32 c_int, p_int;
	u16 c_sdu = 0, p_sdu = 0, c_lat, p_lat;
	bool all_c_nonzero = true, any_p_nonzero = false;
	u8 n;
	int i;

	if (!cen_cig_get_params(skb) || skb_ensure_writable(skb, skb->len))
		return;
	cp = (struct hci_cp_le_set_cig_params *)(skb->data + HCI_COMMAND_HDR_SIZE);
	n = cp->num_cis;
	c_int = get_unaligned_le24(cp->c_interval);
	p_int = get_unaligned_le24(cp->p_interval);
	c_lat = le16_to_cpu(cp->c_latency);
	p_lat = le16_to_cpu(cp->p_latency);
	for (i = 0; i < n; i++) {
		u16 ci = le16_to_cpu(cp->cis[i].c_sdu);
		u16 pi = le16_to_cpu(cp->cis[i].p_sdu);

		if (ci == 0)
			all_c_nonzero = false;
		if (pi > 0)
			any_p_nonzero = true;
		if (ci > c_sdu)
			c_sdu = ci;
		if (pi > p_sdu)
			p_sdu = pi;
	}

	bt_dev_dbg(bt->hdev,
		   "LE Set CIG Params in: cig=%u int=%u/%u sca=%u pack=%u fram=%u lat=%u/%u n=%u max_sdu=%u/%u",
		   cp->cig_id, c_int, p_int, cp->sca, cp->packing, cp->framing,
		   c_lat, p_lat, n, c_sdu, p_sdu);

	/* Unidirectional C->P (sink only): 10 ms BAP presets */
	if (cen_cig_is_unidir_sink(cp)) {
		u16 target_sdu = 0;

		if (c_int != 10000) {
			bt_dev_warn(bt->hdev,
				    "LE Set CIG Params: unidir %u us (sdu=%u, n=%u) has no N1 preset; configure 10 ms BAP preset",
				    c_int, c_sdu, n);
			return;
		}
		if (n == 1) {
			if (c_sdu <= 60)
				target_sdu = 60;
			else if (c_sdu <= 200)
				target_sdu = 200;
		} else {
			if (c_sdu <= 40)
				target_sdu = 40;
			else if (c_sdu <= 60)
				target_sdu = 60;
			else if (c_sdu <= 100)
				target_sdu = 100;
		}
		if (!target_sdu) {
			bt_dev_warn(bt->hdev,
				    "LE Set CIG Params: unidir 10 ms sdu=%u n=%u exceeds N1 allowlist",
				    c_sdu, n);
			return;
		}

		put_unaligned_le24(10000, cp->c_interval);
		put_unaligned_le24(255, cp->p_interval);
		cp->sca = 7;
		cp->packing = 1;
		cp->framing = 0;
		cp->c_latency = cpu_to_le16(95);
		cp->p_latency = cpu_to_le16(5);
		for (i = 0; i < n; i++) {
			cp->cis[i].c_sdu = cpu_to_le16(target_sdu);
			cp->cis[i].p_sdu = 0;
			cp->cis[i].c_phys = 0x02;
			cp->cis[i].p_phys = 0x02;
			cp->cis[i].c_rtn = 13;
			cp->cis[i].p_rtn = 0;
		}
		bt_dev_dbg(bt->hdev,
			   "LE Set CIG Params -> unidir preset: int=10000/255 lat=95/5 n=%u sdu=%u/0",
			   n, target_sdu);
		return;
	}

	/* Bidirectional (duplex): 7.5 ms and 10 ms BAP presets */
	if (all_c_nonzero && any_p_nonzero) {
		/*
		 * The two-CIS fallback preset only models an asymmetric duplex
		 * layout (uplink on CIS 0 only, matching BAP AC 8(ii)); leave
		 * requests with a peripheral-to-central SDU on CIS 1 untouched.
		 */
		if (n == 2 && cp->cis[1].p_sdu)
			return;
		u16 c0_sdu = 0, p0_sdu = 0;
		u16 lat = (c_int == 10000) ? 10 : 8;

		if (c_int == 7500 && n == 1) {
			if (c_sdu <= 60 && p_sdu <= 30) {
				c0_sdu = 60;
				p0_sdu = 30;
			} else if (c_sdu <= 120 && p_sdu <= 60) {
				c0_sdu = 120;
				p0_sdu = 60;
			}
		} else if (c_int == 7500 && n == 2) {
			if (c_sdu <= 30 && p_sdu <= 30) {
				c0_sdu = 30;
				p0_sdu = 30;
			} else if (c_sdu <= 60 && p_sdu <= 60) {
				c0_sdu = 60;
				p0_sdu = 60;
			}
		} else if (c_int == 10000 && n == 2 && c_sdu <= 40 && p_sdu <= 40) {
			c0_sdu = 40;
			p0_sdu = 40;
		}
		if (!c0_sdu)
			return;

		put_unaligned_le24(c_int, cp->c_interval);
		put_unaligned_le24(c_int, cp->p_interval);
		cp->sca = 7;
		cp->packing = 1;
		cp->framing = 0;
		cp->c_latency = cpu_to_le16(lat);
		cp->p_latency = cpu_to_le16(lat);
		cp->cis[0].c_sdu = cpu_to_le16(c0_sdu);
		cp->cis[0].p_sdu = cpu_to_le16(p0_sdu);
		cp->cis[0].c_phys = 0x02;
		cp->cis[0].p_phys = 0x02;
		cp->cis[0].c_rtn = 2;
		cp->cis[0].p_rtn = 2;
		if (n == 2) {
			cp->cis[1].c_sdu = cpu_to_le16(c0_sdu);
			cp->cis[1].p_sdu = 0;
			cp->cis[1].c_phys = 0x02;
			cp->cis[1].p_phys = 0x02;
			cp->cis[1].c_rtn = 2;
			cp->cis[1].p_rtn = 0;
		}
		bt_dev_dbg(bt->hdev,
			   "LE Set CIG Params -> bidir preset: int=%u lat=%u n=%u sdu=%u/%u",
			   c_int, lat, n, c0_sdu, p0_sdu);
	}
}

static void cen_tune_cig_params(struct cen_bt *bt, struct sk_buff *skb)
{
	struct hci_cp_le_set_cig_params *cp;
	u32 c_int, p_int;

	if (!cen_cig_get_params(skb) || skb_ensure_writable(skb, skb->len))
		return;
	cp = (struct hci_cp_le_set_cig_params *)(skb->data + HCI_COMMAND_HDR_SIZE);

	c_int = get_unaligned_le24(cp->c_interval);
	p_int = get_unaligned_le24(cp->p_interval);
	cp->packing = 1;
	cp->sca = 7;
	if (cen_cig_is_unidir_sink(cp)) {
		put_unaligned_le24(255, cp->p_interval);
		cp->p_latency = cpu_to_le16(5);
		p_int = 255;
	}

	bt_dev_dbg(bt->hdev,
		   "LE Set CIG Params tuned: cig=%u int=%u/%u sca=%u pack=%u fram=%u lat=%u/%u n=%u",
		   cp->cig_id, c_int, p_int, cp->sca, cp->packing, cp->framing,
		   le16_to_cpu(cp->c_latency), le16_to_cpu(cp->p_latency),
		   cp->num_cis);
}

static void cen_cig_prepare_cmd(struct cen_bt *bt, struct sk_buff *skb)
{
	if (!READ_ONCE(bt->cig_allowlist_bypassed)) {
		cen_normalize_cig_params(bt, skb);
		return;
	}
	if (cen_cig_params_test_eligible(bt, skb))
		return;
	cen_tune_cig_params(bt, skb);
}

static int cen_hci_send(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct cen_bt *bt = hci_get_drvdata(hdev);
	struct sk_buff_head *queue = &bt->txq;
	struct hci_conn *conn;
	u16 handle;
	u8 link_type;
	int ret = 0;

	if (hci_skb_pkt_type(skb) == HCI_ACLDATA_PKT) {
		if (skb->len < HCI_ACL_HDR_SIZE ||
		    skb->len != HCI_ACL_HDR_SIZE + get_unaligned_le16(skb->data + 2)) {
			ret = -EMSGSIZE;
			goto out;
		}
		handle = get_unaligned_le16(skb->data);
		rcu_read_lock();
		conn = hci_conn_hash_lookup_handle(hdev, hci_handle(handle));
		link_type = conn ? conn->type : 0xff;
		rcu_read_unlock();
		if (link_type == LE_LINK && (handle & 0x3000) != 0x3000) {
			queue = &bt->le_txq;
			if (skb->len > CEN_LE_FOOTER)
				ret = -EMSGSIZE;
		} else if (link_type == ACL_LINK && bt->aux[0].opened) {
			queue = &bt->acl_txq;
			if (skb->len > cen_aux_specs[0].footer)
				ret = -EMSGSIZE;
		} else {
			ret = -EOPNOTSUPP;
		}
		if (ret)
			goto out;
	} else if (hci_skb_pkt_type(skb) == HCI_SCODATA_PKT && bt->aux[1].opened) {
		if (skb->len < HCI_SCO_HDR_SIZE ||
		    skb->len != HCI_SCO_HDR_SIZE + skb->data[2] ||
		    skb->len > cen_aux_specs[1].footer) {
			ret = -EMSGSIZE;
			goto out;
		}
		queue = &bt->sco_txq;
	} else if (hci_skb_pkt_type(skb) == HCI_ISODATA_PKT && bt->aux[2].opened) {
		if (skb->len < HCI_ISO_HDR_SIZE ||
		    skb->len != HCI_ISO_HDR_SIZE +
				(get_unaligned_le16(skb->data + 2) & 0x3fff) ||
		    skb->len + 1 > cen_aux_specs[2].footer) {
			ret = -EMSGSIZE;
			goto out;
		}
		queue = &bt->iso_txq;
	} else if (hci_skb_pkt_type(skb) != HCI_COMMAND_PKT) {
		ret = -EOPNOTSUPP;
		goto out;
	} else if (skb->len < HCI_COMMAND_HDR_SIZE || skb->len > CEN_FOOTER ||
		   skb->len != HCI_COMMAND_HDR_SIZE + skb->data[2]) {
		ret = -EMSGSIZE;
		goto out;
	}
	if (hci_skb_pkt_type(skb) == HCI_COMMAND_PKT) {
		u16 opcode = get_unaligned_le16(skb->data);

		/* Do not mix unmanaged native commands with translated requests. */
		if (opcode == CEN_OP_HRB_CREATE_CONN ||
		    opcode == CEN_OP_HRB_SETUP_SYNC_CONN ||
		    opcode == CEN_OP_HRB_ACCEPT_SYNC_CONN) {
			ret = -EOPNOTSUPP;
			goto out;
		}
		if (opcode == HCI_OP_CREATE_CONN &&
		    skb->len != HCI_COMMAND_HDR_SIZE + sizeof(struct hci_cp_create_conn)) {
			ret = -EMSGSIZE;
			goto out;
		}
		if (opcode == HCI_OP_SETUP_SYNC_CONN &&
		    skb->len != HCI_COMMAND_HDR_SIZE + sizeof(struct hci_cp_setup_sync_conn)) {
			ret = -EMSGSIZE;
			goto out;
		}
		if (opcode == HCI_OP_ACCEPT_SYNC_CONN_REQ &&
		    skb->len != HCI_COMMAND_HDR_SIZE + sizeof(struct hci_cp_accept_sync_conn_req)) {
			ret = -EMSGSIZE;
			goto out;
		}
		if (opcode == HCI_OP_LE_SET_CIG_PARAMS)
			cen_cig_prepare_cmd(bt, skb);
	}
	mutex_lock(&bt->lock);
	/*
	 * The N1 does not reset its duplicate filter when scanning is enabled
	 * again. A discovery shortly after another one reports only addresses
	 * not seen before, and so does the passive scan hci_sync starts for a
	 * pending LE connection: a device found in discovery never matches
	 * pend_le_conns and no LE Create Connection is sent. The core resets
	 * it through hdev->reset_dup_filter; if the firmware refuses that,
	 * enable scans with Filter_Duplicates = 0; the host copes with
	 * repeated reports.
	 */
	if (hci_skb_pkt_type(skb) == HCI_COMMAND_PKT && skb->len >= 5 &&
	    READ_ONCE(bt->dup_filter_fallback) &&
	    (get_unaligned_le16(skb->data) == HCI_OP_LE_SET_EXT_SCAN_ENABLE ||
	     get_unaligned_le16(skb->data) == HCI_OP_LE_SET_SCAN_ENABLE) &&
	    skb->data[3] && skb->data[4] && !skb_ensure_writable(skb, 5)) {
		skb->data[4] = 0;
		bt->scan_dup_rewritten++;
	}
	if (!bt->running)
		ret = -ENETDOWN;
	else if (skb_queue_len(queue) >= 64)
		ret = -ENOBUFS;
	else {
		cen_cig_on_cmd_queued(bt, skb);
		skb_queue_tail(queue, skb);
		bt->idle_polls = 0;
		if (!READ_ONCE(bt->transport_paused))
			mod_delayed_work(system_power_efficient_wq, &bt->poll, 0);
	}
	mutex_unlock(&bt->lock);
	if (!ret)
		return 0;
out:
	/* hci_send_frame() frees rejected packets. Ownership transfers to this
	 * driver only when the skb is queued and send returns success.
	 */
	return ret;
}

static void cen_stop(struct cen_bt *bt)
{
	cancel_delayed_work_sync(&bt->poll);
	pci_clear_master(bt->pdev);
	/* Retain any published arena after detaching until a fresh firmware boot. */
	if (bt->ipc_requested || !pci_wait_for_pending_transaction(bt->pdev))
		dev_warn(&bt->pdev->dev, "Beta detach requires fresh firmware boot; retaining DMA arena\n");
	else
		dma_free_coherent(&bt->pdev->dev, CEN_ARENA_SIZE, bt->arena, bt->dma);
}

static int cen_status_show(struct seq_file *s, void *unused)
{
	struct cen_bt *bt = s->private;
	unsigned int i;

	mutex_lock(&bt->lock);
	seq_printf(s, "exec=%u ipc=%u running=%u tx_head=%u tx_consumed=%u rx_head=%u rx_consumed=%u queued=%u\n",
		   readl(bt->bar + 0x18), readl(bt->bar), bt->running,
		   bt->tx_head, cen_tail(bt, 1), bt->rx_head, cen_tail(bt, 7),
		   skb_queue_len(&bt->txq));
	seq_printf(s, "peripheral_exec=%u peripheral_ipc=%u sleep_status=%u transport_paused=%u transport_sleep_sent=%u\n",
		   le32_to_cpu(READ_ONCE(*(__le32 *)(bt->arena + 0x68))),
		   le32_to_cpu(READ_ONCE(*(__le32 *)(bt->arena + 0x6c))),
		   cen_sleep_status(bt),
		   bt->transport_paused, bt->transport_sleep_sent);
	seq_printf(s, "commands=%u events=%u tx_bytes=%u rx_bytes=%u tx_errors=%u rx_errors=%u\n",
		   bt->hdev->stat.cmd_tx, bt->hdev->stat.evt_rx,
		   bt->hdev->stat.byte_tx, bt->hdev->stat.byte_rx,
		   bt->hdev->stat.err_tx, bt->hdev->stat.err_rx);
	seq_printf(s, "le_rx_packets=%u\n", bt->le_rx_packets);
	seq_printf(s, "startup_steps=%u\n", READ_ONCE(bt->startup_steps));
	seq_printf(s, "hrb_supported=%u proprietary_features=0x%08x hrb_commands=%u hrb_status_events=%u hrb_pending=%u\n",
		   READ_ONCE(bt->hrb_supported),
		   READ_ONCE(bt->proprietary_features), bt->hrb_commands,
		   bt->hrb_status_events, bt->hrb_status_pending);
	seq_printf(s, "hrb_connection_events=%u hrb_last_link_type=0x%02x hrb_sync_commands=%u hrb_sync_status_events=%u voice_hci_routed=%u\n",
		   bt->hrb_connection_events, bt->hrb_last_link_type,
		   bt->hrb_sync_commands, bt->hrb_sync_status_events,
		   READ_ONCE(bt->voice_hci_routed));
	seq_printf(s, "accept_list=%u accept_list_hidden=%u\n", accept_list,
		   bt->accept_list_hidden);
	seq_printf(s, "scan_dup_fallback=%u scan_dup_rewritten=%u\n",
		   READ_ONCE(bt->dup_filter_fallback), bt->scan_dup_rewritten);
	seq_printf(s, "acl_tx=%u acl_rx=%u acl_queued=%u le_queued=%u\n",
		   bt->hdev->stat.acl_tx, bt->hdev->stat.acl_rx,
		   skb_queue_len(&bt->acl_txq), skb_queue_len(&bt->le_txq));
	seq_printf(s, "sco_tx=%u sco_rx=%u sco_queued=%u iso_queued=%u sco_mtu=%u sco_pkts=%u\n",
		   bt->hdev->stat.sco_tx, bt->hdev->stat.sco_rx,
		   skb_queue_len(&bt->sco_txq), skb_queue_len(&bt->iso_txq),
		   bt->hdev->sco_mtu, bt->hdev->sco_pkts);
	seq_printf(s, "iso_tx=%u iso_ring_head=%u iso_ring_tail=%u iso_ring_full=%u iso_mtu=%u iso_pkts=%u iso_cnt=%u\n",
		   bt->iso_tx, bt->iso_tx_head,
		   bt->aux[2].opened ? cen_tail(bt, 5) : 0,
		   bt->iso_ring_full,
		   bt->hdev->iso_mtu, bt->hdev->iso_pkts,
		   bt->hdev->iso_cnt);
	seq_printf(s, "cig_allowlist_bypassed=%u\n",
		   READ_ONCE(bt->cig_allowlist_bypassed));
	{
		unsigned int n_cis = 0;

		for (i = 0; i < CEN_MAX_CIS_CONNS; i++)
			if (bt->cis_conns[i].valid)
				n_cis++;
		seq_printf(s, "active_cigs=%*pbl active_cis=%u cig_oom_logged=%u\n",
			   CEN_MAX_CIGS, bt->active_cigs, n_cis,
			   bt->cig_oom_logged);
	}
	seq_printf(s, "messages=%u message_head=%u\n", bt->message_tag, bt->message_head);
	seq_printf(s, "idle_polls=%u poll_delay_ms=%u poll_max_ms=%u\n",
		   bt->idle_polls,
		   cen_has_rt_audio(bt->hdev) ? 1 :
		   cen_poll_delay_ms(bt->idle_polls, cen_poll_max_ms(bt->hdev)),
		   cen_poll_max_ms(bt->hdev));
	for (i = 0; i < ARRAY_SIZE(cen_aux_specs); i++)
		if (cen_aux_specs[i].receive && bt->aux[i].opened)
			seq_printf(s, "aux_rx ring=%u packets=%u consumed=%u device_tail=%u\n",
				   cen_aux_specs[i].id, bt->aux[i].packets,
				   bt->aux[i].head, cen_tail(bt, cen_aux_specs[i].id));
	mutex_unlock(&bt->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(cen_status);

static int cen_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct cen_bt *bt;
	struct hci_dev *hdev;
	int ret;
	struct pci_host_bridge *bridge = pci_find_host_bridge(pdev->bus);

	/*
	 * The T6050 transport (btcentauri_t6050.c) owns every N1 function behind
	 * an "apple,t6050-pcie" host, as in centauri_pci.c. Any other host is
	 * ours; the firmware and IPC state are checked below.
	 */
	if ((bridge && bridge->dev.parent &&
	     of_device_is_compatible(bridge->dev.parent->of_node, "apple,t6050-pcie")) ||
	    PCI_FUNC(pdev->devfn) != 2)
		return -ENODEV;
	bt = devm_kzalloc(&pdev->dev, sizeof(*bt), GFP_KERNEL);
	if (!bt)
		return -ENOMEM;
	bt->pdev = pdev;
	mutex_init(&bt->lock);
	skb_queue_head_init(&bt->txq);
	skb_queue_head_init(&bt->acl_txq);
	skb_queue_head_init(&bt->le_txq);
	skb_queue_head_init(&bt->sco_txq);
	skb_queue_head_init(&bt->iso_txq);
	INIT_DELAYED_WORK(&bt->poll, cen_poll);
	INIT_DELAYED_WORK(&bt->fault_work, cen_fault_work);
	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	if (pci_resource_len(pdev, 0) != SZ_64K)
		return -ENODEV;
	ret = pcim_iomap_regions(pdev, BIT(0), "btcentauri");
	if (ret)
		return ret;
	bt->bar = pcim_iomap_table(pdev)[0];
	/*
	 * The function appears with the N1's IPC start, before Beta's firmware runs.
	 * apple_centauri attaches it again once that firmware is up.
	 */
	if (readl(bt->bar + 0x18) != 2 || readl(bt->bar) != 0) {
		dev_info(&pdev->dev, "waiting for Beta's firmware (exec=%u ipc=%u)\n",
			 readl(bt->bar + 0x18), readl(bt->bar));
		return -ENXIO;
	}
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(40));
	if (ret)
		return ret;
	bt->arena = dma_alloc_coherent(&pdev->dev, CEN_ARENA_SIZE, &bt->dma, GFP_KERNEL);
	if (!bt->arena)
		return -ENOMEM;
	memset(bt->arena, 0, CEN_ARENA_SIZE);
	ret = cen_start(bt);
	if (ret) {
		dev_err(&pdev->dev, "Beta IPC initialization failed: %d\n", ret);
		goto stop;
	}
	hdev = hci_alloc_dev();
	if (!hdev) {
		ret = -ENOMEM;
		goto stop;
	}
	bt->hdev = hdev;
	hdev->bus = HCI_PCI;
	hdev->open = cen_hci_open;
	hdev->close = cen_hci_close;
	hdev->shutdown = cen_hci_shutdown;
	hdev->flush = cen_hci_flush;
	hdev->send = cen_hci_send;
	hdev->setup = cen_hci_setup;
	hdev->set_bdaddr = cen_hci_set_bdaddr;
	hdev->post_init = cen_hci_post_init;
	hdev->reset = cen_hci_reset;
	hdev->reset_dup_filter = cen_hci_reset_dup_filter;
	/*
	 * The N1 sets bits above the PHY value in LE Extended Advertising
	 * Reports, as on T6050 (btcentauri_t6050.c). Unmasked, no PHY matches in
	 * hci_le_ext_create_conn_sync(): LE Extended Create Connection goes out
	 * with no initiating PHY and LE devices never connect.
	 */
	hci_set_quirk(hdev, HCI_QUIRK_FIXUP_LE_EXT_ADV_REPORT_PHY);
	hci_set_quirk(hdev, HCI_QUIRK_WIDEBAND_SPEECH_SUPPORTED);
	/*
	 * The N1 lists Enhanced Setup Synchronous Connection in its supported
	 * commands but answers it with Unsupported Feature or Parameter Value
	 * (0x11), so no SCO/eSCO link comes up and a headset's microphone stays
	 * silent. Use Setup Synchronous Connection instead, with the air mode
	 * (transparent for mSBC) in the voice setting.
	 */
	hci_set_quirk(hdev, HCI_QUIRK_BROKEN_ENHANCED_SETUP_SYNC_CONN);
	SET_HCIDEV_DEV(hdev, &pdev->dev);
	hci_set_drvdata(hdev, bt);
	pci_set_drvdata(pdev, bt);
	ret = hci_register_dev(hdev);
	if (ret) {
		hci_free_dev(hdev);
		goto stop;
	}
	bt->debug = debugfs_create_dir("btcentauri", NULL);
	debugfs_create_file("status", 0400, bt->debug, bt, &cen_status_fops);
	dev_info(&pdev->dev, "Beta HCI transport registered\n");
	return 0;
stop:
	cen_stop(bt);
	return ret;
}

static void cen_remove(struct pci_dev *pdev)
{
	struct cen_bt *bt = pci_get_drvdata(pdev);

	mutex_lock(&bt->lock);
	bt->removing = true;
	mutex_unlock(&bt->lock);
	cancel_delayed_work_sync(&bt->fault_work);
	debugfs_remove_recursive(bt->debug);
	/*
	 * hci_unregister_dev() sets HCI_UNREGISTER before closing the device,
	 * which makes hci_dev_shutdown() skip hdev->shutdown(). Tear down any
	 * active CIS/CIG state here while the HCI device is still up.
	 */
	if (test_bit(HCI_UP, &bt->hdev->flags)) {
		hci_req_sync_lock(bt->hdev);
		if (test_bit(HCI_UP, &bt->hdev->flags) &&
		    !hci_dev_test_flag(bt->hdev, HCI_USER_CHANNEL))
			cen_hci_shutdown(bt->hdev);
		hci_req_sync_unlock(bt->hdev);
	}
	hci_unregister_dev(bt->hdev);
	cen_hci_close(bt->hdev);
	hci_free_dev(bt->hdev);
	cen_stop(bt);
}

static int cen_resume(struct device *dev);

static int cen_suspend(struct device *dev)
{
	struct cen_bt *bt = pci_get_drvdata(to_pci_dev(dev));
	struct pci_dev *pdev = bt->pdev;
	u16 flags;
	int cap, ret;

	mutex_lock(&bt->lock);
	WRITE_ONCE(bt->transport_paused, true);
	mutex_unlock(&bt->lock);
	cancel_delayed_work_sync(&bt->poll);
	/*
	 * Tell Beta's firmware the host is going to sleep on every N1 board, as
	 * Alpha does. Only a running firmware can take the request; one that
	 * isn't running has nothing to quiesce, and a closed HCI that already
	 * put Beta into host sleep stays asleep without re-posting.
	 */
	mutex_lock(&bt->lock);
	ret = cen_transport_sleep_locked(bt);
	if (ret && !bt->running) {
		cen_transport_sleep_unwind_locked(bt);
		WRITE_ONCE(bt->transport_paused, false);
		mutex_unlock(&bt->lock);
		return ret;
	}
	mutex_unlock(&bt->lock);
	if (ret)
		goto undo;
	bt->sleep_msi.saved = false;
	cap = pci_find_capability(pdev, PCI_CAP_ID_MSI);
	if (cap && !pdev->msi_enabled &&
	    !pci_read_config_word(pdev, cap + PCI_MSI_FLAGS, &flags) &&
	    (flags & PCI_MSI_FLAGS_ENABLE) && (flags & PCI_MSI_FLAGS_64BIT)) {
		bt->sleep_msi.cap = cap;
		bt->sleep_msi.flags = flags;
		bt->sleep_msi.saved =
			!pci_read_config_dword(pdev, cap + PCI_MSI_ADDRESS_LO, &bt->sleep_msi.lo) &&
			!pci_read_config_dword(pdev, cap + PCI_MSI_ADDRESS_HI, &bt->sleep_msi.hi) &&
			!pci_read_config_word(pdev, cap + PCI_MSI_DATA_64, &bt->sleep_msi.data);
	}
	dev_dbg(dev, "Beta suspend exec=%x ipc=%x fallback MSI saved=%d\n",
		readl(bt->bar + 0x18), readl(bt->bar), bt->sleep_msi.saved);
	bt->deep_d3 = false;
	if (pm_suspend_via_firmware()) {
		u32 id = 0;

		if (!pci_read_config_dword(pdev, PCI_VENDOR_ID, &id) &&
		    (id & 0xffff) == pdev->vendor && id != ~0U) {
			pci_read_config_dword(pdev, 0xf88, &bt->saved_memswap[0]);
			pci_read_config_dword(pdev, 0xf8c, &bt->saved_memswap[1]);
			pci_read_config_dword(pdev, 0xf90, &bt->saved_memswap[2]);
			bt->deep_d3 = true;
		}
	}
	device_set_awake_path(dev);
	ret = pci_save_state(pdev);
	if (!ret)
		return 0;
	bt->deep_d3 = false;
undo:
	cen_resume(dev);
	return ret;
}

static int cen_suspend_noirq(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct cen_bt *bt = pci_get_drvdata(pdev);
	u16 pmctrl;

	if (!bt->deep_d3 || !pm_suspend_via_firmware())
		return 0;
	pci_clear_master(pdev);
	if (pdev->pm_cap &&
	    !pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, &pmctrl)) {
		pmctrl &= ~(PCI_PM_CTRL_STATE_MASK | PCI_PM_CTRL_PME_ENABLE);
		pmctrl |= (__force u16)PCI_D3hot;
		if (device_may_wakeup(dev) && READ_ONCE(bt->running))
			pmctrl |= PCI_PM_CTRL_PME_ENABLE;
		pci_write_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, pmctrl);
		mdelay(pdev->d3hot_delay);
	}
	return 0;
}

static void cen_restore_pci(struct cen_bt *bt)
{
	struct pci_dev *pdev = bt->pdev;
	int cap = bt->sleep_msi.cap;

	if (bt->deep_d3) {
		u16 pmctrl;
		u32 cur[3];

		if (pdev->pm_cap &&
		    !pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, &pmctrl) &&
		    (pmctrl & PCI_PM_CTRL_STATE_MASK) != (__force u16)PCI_D0) {
			pci_write_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL,
					      pmctrl & ~PCI_PM_CTRL_STATE_MASK);
			mdelay(pdev->d3hot_delay);
		}
		if (bt->ipc_requested)
			pci_set_master(pdev);
		pci_read_config_dword(pdev, 0xf88, &cur[0]);
		pci_read_config_dword(pdev, 0xf8c, &cur[1]);
		pci_read_config_dword(pdev, 0xf90, &cur[2]);
		if (cur[0] != bt->saved_memswap[0] || cur[1] != bt->saved_memswap[1] ||
		    cur[2] != bt->saved_memswap[2]) {
			pci_info(pdev, "Beta restoring memswap after sleep\n");
			pci_write_config_dword(pdev, 0xf88, bt->saved_memswap[0]);
			pci_write_config_dword(pdev, 0xf8c, bt->saved_memswap[1]);
			pci_write_config_dword(pdev, 0xf90, bt->saved_memswap[2]);
		}
		bt->deep_d3 = false;
	}
	/*
	 * PERST clears MSI. The PCI core only restores vectors it allocated;
	 * Centauri's DMA-backed MSI mailbox is programmed directly by the
	 * Control driver. Restore it before interrupts and polling resume.
	 */
	if (bt->sleep_msi.saved && !pdev->msi_enabled) {
		pci_write_config_word(pdev, cap + PCI_MSI_FLAGS,
				      bt->sleep_msi.flags & ~PCI_MSI_FLAGS_ENABLE);
		pci_write_config_dword(pdev, cap + PCI_MSI_ADDRESS_LO, bt->sleep_msi.lo);
		pci_write_config_dword(pdev, cap + PCI_MSI_ADDRESS_HI, bt->sleep_msi.hi);
		pci_write_config_word(pdev, cap + PCI_MSI_DATA_64, bt->sleep_msi.data);
		pci_write_config_word(pdev, cap + PCI_MSI_FLAGS, bt->sleep_msi.flags);
		bt->sleep_msi.saved = false;
	}
}

static int cen_resume_noirq(struct device *dev)
{
	struct cen_bt *bt = pci_get_drvdata(to_pci_dev(dev));
	struct pci_dev *pdev = bt->pdev;
	u32 id = 0;

	if (pci_read_config_dword(pdev, PCI_VENDOR_ID, &id) || id == ~0U)
		return 0;

	cen_restore_pci(bt);
	dev_dbg(dev, "Beta noirq exec=%x ipc=%x\n",
		readl(bt->bar + 0x18), readl(bt->bar));
	return 0;
}

static int cen_resume(struct device *dev)
{
	struct cen_bt *bt = pci_get_drvdata(to_pci_dev(dev));
	u32 id = 0;
	int ret;

	if (pci_read_config_dword(bt->pdev, PCI_VENDOR_ID, &id) || id == ~0U) {
		bt->deep_d3 = false;
		bt->sleep_msi.saved = false;
		mutex_lock(&bt->lock);
		bt->transport_sleep_sent = false;
		WRITE_ONCE(bt->transport_paused, false);
		if (bt->running) {
			bt->running = false;
			cen_queue_fault_locked(bt);
		}
		mutex_unlock(&bt->lock);
		return 0;
	}
	if (bt->deep_d3 || bt->sleep_msi.saved)
		cen_restore_pci(bt);
	mutex_lock(&bt->lock);
	if (bt->running) {
		ret = cen_transport_wake_locked(bt);
		if (ret) {
			u32 exec = readl(bt->bar + 0x18);
			u32 ipc = readl(bt->bar);

			dev_err(dev, "Beta wake failed (ret=%d exec=%u ipc=%u)\n",
				ret, exec, ipc);
			WRITE_ONCE(bt->transport_paused, false);
			bt->running = false;
			if (exec != 2)
				cen_queue_fault_locked(bt);
			mutex_unlock(&bt->lock);
			return ret;
		}
		WRITE_ONCE(bt->transport_paused, false);
		bt->idle_polls = 0;
		mod_delayed_work(system_power_efficient_wq, &bt->poll, 0);
	} else {
		if (bt->ipc_requested && !bt->removing) {
			u32 exec = readl(bt->bar + 0x18);
			u32 ipc = readl(bt->bar);

			if (!bt->faulted && exec != 2) {
				dev_err(dev,
					"Beta stopped during sleep (exec=%u ipc=%u)\n",
					exec, ipc);
				bt->transport_sleep_sent = false;
				WRITE_ONCE(bt->transport_paused, false);
				cen_queue_fault_locked(bt);
				mutex_unlock(&bt->lock);
				return -EIO;
			}
			if (exec != 2 || ipc != 2) {
				bt->transport_sleep_sent = false;
			} else if (!bt->faulted && bt->transport_sleep_sent &&
				   cen_sleep_status(bt) != 3) {
				ret = cen_transport_sleep_locked(bt);
				if (ret) {
					dev_warn(dev,
						 "Beta idle host sleep after resume failed: %d\n",
						 ret);
					cen_transport_sleep_unwind_locked(bt);
				}
			}
		} else if (bt->removing && readl(bt->bar + 0x18) != 2) {
			bt->transport_sleep_sent = false;
		}
		WRITE_ONCE(bt->transport_paused, false);
	}
	mutex_unlock(&bt->lock);
	return 0;
}

static const struct dev_pm_ops cen_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(cen_suspend, cen_resume)
	NOIRQ_SYSTEM_SLEEP_PM_OPS(cen_suspend_noirq, cen_resume_noirq)
};

static const struct pci_device_id cen_ids[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_APPLE, 0x1903) },
	{ }
};
MODULE_DEVICE_TABLE(pci, cen_ids);

static struct pci_driver cen_driver = {
	.name = "btcentauri",
	.id_table = cen_ids,
	.probe = cen_probe,
	.remove = cen_remove,
	.driver = {
		.pm = pm_sleep_ptr(&cen_pm_ops),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
};
module_pci_driver(cen_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Apple N1 Beta HCI Bluetooth transport");
