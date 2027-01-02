#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host unit tests and negative controls for the Centauri Bluetooth poll: its idle
backoff, and the order in which it delivers events and data."""
import argparse
import os
from pathlib import Path
import re
import resource
import shlex
import signal
import subprocess
import tempfile


def extract_fn(source, name):
    match = re.search(
        r"^static (?:void|bool|int|unsigned int|u8|u16) "
        + re.escape(name)
        + r"\([^;]*?\)\n\{",
        source,
        re.M,
    )
    if not match:
        raise RuntimeError(f"missing production function: {name}")
    brace = source.index("{", match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


def poll_functions(source, stubbed):
    """cen_poll() and every driver function it reaches, except the stubbed ones."""
    static = set(re.findall(r"^static [^\n;=]*?\b(cen_\w+)\([^;]*?\)\n\{", source, re.M))
    todo, found = ["cen_poll"], {}
    while todo:
        name = todo.pop()
        if name in found or name in stubbed:
            continue
        found[name] = extract_fn(source, name)
        code = re.sub(r"/\*.*?\*/", "", found[name], flags=re.S)
        todo += static.intersection(re.findall(r"\bcen_\w+", code))
    return "\n\n".join(sorted(found.values(), key=source.index))


def driver_types(source):
    """The driver's ring layout: its constants, structures and ring table."""
    defines = re.findall(r"^#define CEN_(?!OP_|PROP_|VOICE_|HRB_SYNC).*$", source, re.M)
    blocks = [
        re.search(r"^" + re.escape(start) + r".*?^\};$", source, re.M | re.S).group(0)
        for start in (
            "struct cen_hrb_conn {",
            "struct cen_aux_spec {",
            "static const struct cen_aux_spec cen_aux_specs[]",
            "struct cen_aux_state {",
            "struct cen_bt {",
        )
    ]
    return "\n".join(defines + blocks)


PRELUDE = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CEN_POLL_GRACE_POLLS 25
#define CEN_POLL_STEP_POLLS 4
#define CEN_POLL_CONN_MAX_MS 8
#define CEN_POLL_ACTIVE_MAX_MS 50
#define CEN_POLL_CONNECTABLE_MAX_MS 250
#define CEN_POLL_QUIET_MAX_MS 1000
#define CEN_POLL_MAX_SHIFT 10

enum {
	HCI_PSCAN,
	HCI_ISCAN,
	HCI_INQUIRY,
};

enum {
	HCI_USER_CHANNEL,
	HCI_LE_ADV,
	HCI_LE_PER_ADV,
	HCI_LE_SCAN,
	HCI_ADVERTISING,
	HCI_CONNECTABLE,
	HCI_DISCOVERABLE,
	HCI_PERIODIC_INQ,
	HCI_PA_SYNC,
	HCI_CMD_PENDING,
};

struct hci_dev {
	unsigned long flags;
	unsigned long dev_flags;
	bool has_conns;
};

static bool test_bit(int nr, const unsigned long *addr)
{
	return (*addr & (1UL << nr)) != 0;
}

static bool hci_dev_test_flag(const struct hci_dev *hdev, int nr)
{
	return test_bit(nr, &hdev->dev_flags);
}

static bool cen_has_conns(struct hci_dev *hdev)
{
	return hdev->has_conns;
}

struct cen_bt {
	unsigned int idle_polls;
};
'''

TESTS = r'''
int main(void)
{
	struct cen_bt bt;
	struct hci_dev hdev;
	unsigned int i;

	memset(&bt, 0, sizeof(bt));
	memset(&hdev, 0, sizeof(hdev));

	/* Idle ceiling tracks controller radio/HCI state. */
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_QUIET_MAX_MS);

	hdev.flags = 1UL << HCI_PSCAN;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_CONNECTABLE_MAX_MS);
	hdev.flags = 0;
	hdev.dev_flags = 1UL << HCI_CONNECTABLE;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_CONNECTABLE_MAX_MS);

	hdev.dev_flags = 1UL << HCI_LE_SCAN;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 1UL << HCI_ADVERTISING;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 1UL << HCI_DISCOVERABLE;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 1UL << HCI_CMD_PENDING;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 1UL << HCI_USER_CHANNEL;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 0;
	hdev.flags = 1UL << HCI_INQUIRY;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.flags = 1UL << HCI_ISCAN;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);

	hdev.has_conns = true;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_CONN_MAX_MS);

	/* Pending ring work always re-polls immediately and resets backoff. */
	bt.idle_polls = 100;
	assert(cen_next_poll_delay_ms(&bt, false, true, CEN_POLL_QUIET_MAX_MS) == 0);
	assert(bt.idle_polls == 0);

	/* Active RX/TX resets backoff and keeps the 1 ms hot cadence. */
	bt.idle_polls = 100;
	assert(cen_next_poll_delay_ms(&bt, true, false, CEN_POLL_QUIET_MAX_MS) == 1);
	assert(bt.idle_polls == 0);

	/* Grace window holds 1 ms for CEN_POLL_GRACE_POLLS - 1 idle polls. */
	for (i = 1; i < CEN_POLL_GRACE_POLLS; i++) {
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 1);
		assert(bt.idle_polls == i);
	}

	/* Exponential backoff in quiet idle: 2..512, then 1000 ms. */
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 2);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 4);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 8);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 16);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 32);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 64);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 128);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 256);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 512);
	for (i = 0; i < 16; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 1000);

	/* Tier caps hold at 8, 50, and 250 ms respectively. */
	assert(cen_poll_delay_ms(0, CEN_POLL_CONN_MAX_MS) == 1);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS - 1, CEN_POLL_CONN_MAX_MS) == 1);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS, CEN_POLL_CONN_MAX_MS) == 2);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS + CEN_POLL_STEP_POLLS,
				 CEN_POLL_CONN_MAX_MS) == 4);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS + 2 * CEN_POLL_STEP_POLLS,
				 CEN_POLL_CONN_MAX_MS) == 8);
	assert(cen_poll_delay_ms(1000, CEN_POLL_CONN_MAX_MS) == 8);
	assert(cen_poll_delay_ms(1000, CEN_POLL_ACTIVE_MAX_MS) == 50);
	assert(cen_poll_delay_ms(1000, CEN_POLL_CONNECTABLE_MAX_MS) == 250);
	assert(cen_poll_delay_ms(1000, CEN_POLL_QUIET_MAX_MS) == 1000);

	/* Saturation prevents UINT_MAX wraparound back into the grace window. */
	bt.idle_polls = UINT_MAX;
	assert(cen_next_poll_delay_ms(&bt, false, false,
				      CEN_POLL_QUIET_MAX_MS) == 1000);
	assert(bt.idle_polls == UINT_MAX);

	/* Activity immediately snaps back to 1 ms from steady-state idle. */
	assert(cen_next_poll_delay_ms(&bt, true, false,
				      CEN_POLL_QUIET_MAX_MS) == 1);
	assert(bt.idle_polls == 0);

	puts("PASS: Centauri Bluetooth idle poll backoff");
	return 0;
}
'''


ORDER_PRELUDE = r'''
/* The kernel does not build with this warning. */
#pragma GCC diagnostic ignored "-Wsign-compare"
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint16_t __le16;
typedef uint64_t dma_addr_t;
#define __iomem
#define SZ_1M 0x100000
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DECLARE_BITMAP(name, bits) unsigned long name[((bits) + 63) / 64]
#define READ_ONCE(x) (x)
#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define le16_to_cpu(x) (x)
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define GFP_KERNEL 0
#define dev_err(dev, ...) ((void)(dev), printf(__VA_ARGS__))
#define dev_warn_ratelimited dev_err
#define dev_warn_once dev_err

#define HCI_EVENT_HDR_SIZE 2
#define HCI_ACL_HDR_SIZE 4
#define HCI_SCO_HDR_SIZE 3
#define HCI_ISO_HDR_SIZE 4
#define HCI_ACLDATA_PKT 2
#define HCI_SCODATA_PKT 3
#define HCI_EVENT_PKT 4
#define HCI_ISODATA_PKT 5
#define HCI_EV_CONN_COMPLETE 0x03
#define HCI_EV_CONN_REQUEST 0x04
#define HCI_EV_DISCONN_COMPLETE 0x05
#define HCI_EV_ENCRYPT_CHANGE 0x08
#define HCI_EV_CMD_COMPLETE 0x0e
#define HCI_EV_CMD_STATUS 0x0f
#define HCI_EV_SYNC_CONN_COMPLETE 0x2c
#define HCI_EV_LE_META 0x3e
#define HCI_OP_CREATE_CONN 0x0405
#define HCI_OP_LE_SET_CIG_PARAMS 0x2062
#define HCI_OP_LE_SET_CIG_PARAMS_TEST 0x2063
#define CEN_OP_HRB_CREATE_CONN 0xff7b
struct hci_ev_conn_complete { u8 b[11]; };
struct hci_ev_sync_conn_complete { u8 b[17]; };
struct hci_ev_conn_request { u8 b[10]; };
struct hci_ev_disconn_complete { u8 b[4]; };

struct device { int dummy; };
struct pci_dev { struct device dev; };
struct dentry;
struct mutex { int dummy; };
struct work_struct { int dummy; };
struct delayed_work { struct work_struct work; };
struct sk_buff_head { int dummy; };
struct sk_buff { u32 len; u8 pkt_type; u8 data[4096]; };
struct hci_dev { struct { u32 err_rx, byte_rx; } stat; };

static struct delayed_work *to_delayed_work(struct work_struct *work)
{
	return container_of(work, struct delayed_work, work);
}

static void mutex_lock(struct mutex *lock) { (void)lock; }
static void mutex_unlock(struct mutex *lock) { (void)lock; }
static u32 get_unaligned_le32(const void *p) { u32 v; memcpy(&v, p, 4); return v; }
static u16 get_unaligned_le16(const void *p) { u16 v; memcpy(&v, p, 2); return v; }
static void put_unaligned_le32(u32 v, void *p) { memcpy(p, &v, 4); }
static void put_unaligned_le16(u16 v, void *p) { memcpy(p, &v, 2); }
static u32 readl(void *addr) { return *(u32 *)addr; }
static void writel(u32 v, void *addr) { *(u32 *)addr = v; }
static void dma_rmb(void) { }
static void dma_wmb(void) { }

#define hci_skb_pkt_type(skb) ((skb)->pkt_type)
static struct sk_buff *bt_skb_alloc(u32 length, int gfp)
{
	struct sk_buff *skb = calloc(1, sizeof(*skb));

	(void)gfp;
	assert(skb && length <= sizeof(skb->data));
	return skb;
}
static void skb_put_data(struct sk_buff *skb, const void *data, u32 length)
{
	memcpy(skb->data + skb->len, data, length);
	skb->len += length;
}
'''

# The transmit path, the event fixups and the poll interval have no part in the
# order of what is received.
ORDER_STUBS = r'''
static int hci_recv_frame(struct hci_dev *hdev, struct sk_buff *skb);

static bool requeued;
static int system_power_efficient_wq;
static unsigned long msecs_to_jiffies(unsigned int ms) { return ms; }
static void mod_delayed_work(int wq, struct delayed_work *work, unsigned long delay)
{
	(void)wq; (void)work;
	requeued = !delay;
}
static int cen_transmit(struct cen_bt *bt, struct sk_buff_head *queue, u16 ring, u16 slots,
			u32 offset, u16 footer, u16 *head, bool *active)
{
	(void)bt; (void)queue; (void)ring; (void)slots;
	(void)offset; (void)footer; (void)head; (void)active;
	return 0;
}
static bool cen_tx_ready(struct cen_bt *bt, struct sk_buff_head *queue, u16 ring, u16 slots,
			 u16 head)
{
	(void)bt; (void)queue; (void)ring; (void)slots; (void)head;
	return false;
}
static unsigned int cen_poll_max_ms(struct hci_dev *hdev) { (void)hdev; return 8; }
static bool cen_has_rt_audio(struct hci_dev *hdev) { (void)hdev; return false; }
static void cen_queue_fault_locked(struct cen_bt *bt) { bt->running = false; }
static void cen_fixup_event(struct cen_bt *bt, struct sk_buff *skb) { (void)bt; (void)skb; }
static void cen_normalize_ext_adv(struct sk_buff *skb) { (void)skb; }
static void cen_hrb_track_add(struct cen_bt *bt, u16 handle, const u8 bdaddr[6])
{
	(void)bt; (void)handle; (void)bdaddr;
}
static void cen_hrb_track_del(struct cen_bt *bt, u16 handle) { (void)bt; (void)handle; }
static u8 cen_hrb_normalize_link_type(u8 ev_code, u8 link_type) { (void)ev_code; return link_type; }
'''

ORDER_TESTS = r'''
static _Alignas(16) u8 arena[CEN_ARENA_SIZE];
static u32 bar[0x2000 / 4];
static struct pci_dev pdev;
static struct hci_dev hdev;
static struct cen_bt bt;
/* What the host received, in order: "E" and the event's code, or "D" and the packet's mark. */
static char seen[256];
static void (*while_receiving)(void);

static int hci_recv_frame(struct hci_dev *dev, struct sk_buff *skb)
{
	void (*hook)(void) = while_receiving;
	bool event = skb->pkt_type == HCI_EVENT_PKT;

	assert(dev == &hdev);
	sprintf(seen + strlen(seen), "%c%02x ", event ? 'E' : 'D',
		event ? skb->data[0] : skb->data[skb->len - 1]);
	free(skb);
	while_receiving = NULL;
	if (hook)
		hook();
	return 0;
}

/* The firmware: fill the next buffer of a receive ring, then move its tail. */
static void fw_send(u16 ring, const u8 *data, u32 length)
{
	u16 tail = get_unaligned_le16(arena + 0x7a + ring * 2), slots = CEN_RX_SLOTS;
	u32 offset = CEN_RX, stride = CEN_STRIDE;
	unsigned int i;
	u8 *slot;

	if (ring == 10) {
		slots = CEN_LE_SLOTS;
		offset = CEN_LE_RX;
		stride = CEN_LE_STRIDE;
	}
	for (i = 0; i < ARRAY_SIZE(cen_aux_specs); i++) {
		if (cen_aux_specs[i].id != ring)
			continue;
		slots = cen_aux_specs[i].slots;
		offset = bt.aux[i].offset;
		stride = 16 + cen_aux_specs[i].footer;
	}
	/* The buffer must be one the driver has given to the firmware. */
	assert(tail != get_unaligned_le16(arena + 0xa8 + ring * 2));
	slot = arena + offset + tail * stride;
	memcpy(slot + 16, data, length);
	put_unaligned_le32(1 | (length << 8), slot);
	put_unaligned_le16((tail + 1) % slots, arena + 0x7a + ring * 2);
}

static void fw_event(u8 code)
{
	u8 event[3] = { code, 1, 0 };

	fw_send(7, event, sizeof(event));
}

static void fw_acl(u16 ring, u8 mark)
{
	u8 packet[5] = { 0x40, 0x20, 1, 0, mark };

	fw_send(ring, packet, sizeof(packet));
}

static void fw_sco(u8 mark)
{
	u8 packet[4] = { 0x40, 0, 1, mark };

	fw_send(9, packet, sizeof(packet));
}

static void fw_iso(u8 mark)
{
	u8 packet[6] = { HCI_ISODATA_PKT, 0x40, 0x20, 1, 0, mark };

	fw_send(11, packet, sizeof(packet));
}

static void start(void)
{
	u32 offset = CEN_AUX_BASE;
	unsigned int i;

	memset(arena, 0, sizeof(arena));
	memset(&bt, 0, sizeof(bt));
	bt.pdev = &pdev;
	bt.hdev = &hdev;
	bt.bar = (void *)bar;
	bt.arena = arena;
	bt.running = true;
	bar[0] = bar[0x18 / 4] = 2;
	bt.rx_post = CEN_RX_SLOTS - 1;
	cen_post(&bt, 7, bt.rx_post);
	bt.le_rx_post = CEN_LE_SLOTS - 1;
	cen_post(&bt, 10, bt.le_rx_post);
	for (i = 0; i < ARRAY_SIZE(cen_aux_specs); i++) {
		const struct cen_aux_spec *spec = &cen_aux_specs[i];

		bt.aux[i].offset = offset;
		offset += (spec->slots * (16U + spec->footer) + 4095) & ~4095U;
		if (spec->id != 8 && spec->id != 9 && spec->id != 11)
			continue;
		bt.aux[i].opened = true;
		bt.aux[i].post = spec->slots - 1;
		cen_post(&bt, spec->id, bt.aux[i].post);
	}
	assert(offset <= sizeof(arena));
}

static const char *poll(void)
{
	seen[0] = 0;
	requeued = false;
	cen_poll(&bt.poll.work);
	return seen;
}

static void send_encryption_and_data(void)
{
	fw_event(HCI_EV_ENCRYPT_CHANGE);
	fw_acl(8, 0xa2);
}

int main(void)
{
	unsigned int i;
	u16 ring;

	/*
	 * A link comes up and its peer talks at once; both wait when the poll
	 * runs. More rounds than a ring has slots.
	 */
	start();
	for (i = 0; i < 40; i++) {
		fw_event(HCI_EV_CONN_COMPLETE);
		fw_acl(8, 0xa1);
		assert(!strcmp(poll(), "E03 Da1 "));
		fw_event(HCI_EV_LE_META);
		fw_acl(10, 0xb1);
		assert(!strcmp(poll(), "E3e Db1 "));
		fw_event(HCI_EV_SYNC_CONN_COMPLETE);
		fw_sco(0xc1);
		assert(!strcmp(poll(), "E2c Dc1 "));
		fw_event(HCI_EV_LE_META);
		fw_iso(0xd1);
		assert(!strcmp(poll(), "E3e Dd1 "));
	}
	assert(bt.running && !hdev.stat.err_rx);

	/*
	 * The firmware sends on while the host takes an event: the new event
	 * may wait for the next poll, but its data must not overtake it.
	 */
	fw_event(HCI_EV_CMD_STATUS);
	while_receiving = send_encryption_and_data;
	assert(!strcmp(poll(), "E0f "));
	assert(requeued);
	assert(!strcmp(poll(), "E08 Da2 "));
	assert(!requeued);

	/* A link's last data is still delivered before its end. */
	fw_acl(8, 0xa3);
	fw_acl(10, 0xb3);
	fw_event(HCI_EV_DISCONN_COMPLETE);
	assert(!strcmp(poll(), "Da3 Db3 E05 "));

	/* A tail outside its ring stops the transport before anything is taken. */
	for (ring = 7; ring <= 11; ring++) {
		start();
		fw_event(HCI_EV_CMD_STATUS);
		put_unaligned_le16(100, arena + 0x7a + ring * 2);
		assert(!strcmp(poll(), ""));
		assert(!bt.running);
	}

	puts("PASS: Centauri Bluetooth receive order");
	return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--negative-controls", action="store_true")
    parser.add_argument("--source-root", type=Path)
    args = parser.parse_args()
    root = args.source_root or Path(__file__).resolve().parents[2]
    c_src = (root / "drivers/bluetooth/btcentauri.c").read_text()

    for sym in (
        "CEN_POLL_GRACE_POLLS 25",
        "CEN_POLL_STEP_POLLS 4",
        "CEN_POLL_CONN_MAX_MS 8",
        "CEN_POLL_ACTIVE_MAX_MS 50",
        "CEN_POLL_CONNECTABLE_MAX_MS 250",
        "CEN_POLL_QUIET_MAX_MS 1000",
        "CEN_POLL_MAX_SHIFT 10",
        "system_power_efficient_wq",
    ):
        assert sym in c_src, f"missing {sym} in btcentauri.c"

    prod = "\n\n".join(
        extract_fn(c_src, name)
        for name in (
            "cen_poll_max_ms",
            "cen_poll_delay_ms",
            "cen_next_poll_delay_ms",
        )
    )

    stubbed = set(re.findall(r"^static [^\n;]*?\b(cen_\w+)\(", ORDER_STUBS, re.M))
    order_prelude = ORDER_PRELUDE + driver_types(c_src) + ORDER_STUBS
    order_prod = poll_functions(c_src, stubbed)

    variants = [
        ("bt-poll-production", PRELUDE + prod + TESTS, 0, None),
        ("bt-order-production", order_prelude + order_prod + ORDER_TESTS, 0, None),
    ]
    if args.negative_controls:
        controls = [
            (
                "missing-conn-cap",
                "if (cen_has_conns(hdev))\n\t\treturn CEN_POLL_CONN_MAX_MS;",
                "if (cen_has_conns(hdev))\n\t\treturn CEN_POLL_ACTIVE_MAX_MS;",
                "cen_poll_max_ms(&hdev) == CEN_POLL_CONN_MAX_MS",
            ),
            (
                "missing-le-scan-cap",
                "hci_dev_test_flag(hdev, HCI_LE_SCAN) ||\n\t    ",
                "",
                "cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS",
            ),
            (
                "missing-connectable-cap",
                "if (test_bit(HCI_PSCAN, &hdev->flags) ||\n\t    hci_dev_test_flag(hdev, HCI_CONNECTABLE))\n\t\treturn CEN_POLL_CONNECTABLE_MAX_MS;",
                "",
                "cen_poll_max_ms(&hdev) == CEN_POLL_CONNECTABLE_MAX_MS",
            ),
            (
                "stale-shift-clamp",
                "if (shift > CEN_POLL_MAX_SHIFT)\n\t\tshift = CEN_POLL_MAX_SHIFT;",
                "if (shift > 6)\n\t\tshift = 6;",
                "CEN_POLL_QUIET_MAX_MS) == 128",
            ),
            (
                "missing-active-reset",
                "if (active) {\n\t\tbt->idle_polls = 0;\n\t\treturn 1;\n\t}",
                "if (active)\n\t\treturn 1;",
                "bt.idle_polls == 0",
            ),
            (
                "missing-wrap-saturation",
                "if (bt->idle_polls < UINT_MAX)\n\t\tbt->idle_polls++;",
                "bt->idle_polls++;",
                "CEN_POLL_QUIET_MAX_MS) == 1000",
            ),
            (
                "missing-work-pending-immediate",
                "if (work_pending) {\n\t\tbt->idle_polls = 0;\n\t\treturn 0;\n\t}",
                "if (work_pending) {\n\t\tbt->idle_polls = 0;\n\t\treturn 1;\n\t}",
                "CEN_POLL_QUIET_MAX_MS) == 0",
            ),
        ]
        for name, old, new, expected_msg in controls:
            if old not in prod:
                raise RuntimeError(f"missing pattern for {name}")
            variants.append(
                (
                    name,
                    PRELUDE + prod.replace(old, new, 1) + TESTS,
                    -signal.SIGABRT,
                    expected_msg,
                )
            )

        note = "if (cen_note_data(bt))\n\t\tgoto protocol_error;\n"
        drain = "\t}\n\tcen_drain_data(bt, &active);\n"
        controls = [
            (
                "data-before-events",
                [(note, note + "\tcen_drain_data(bt, &active);\n")],
                '"E03 Da1 "',
            ),
            (
                "data-noted-after-events",
                [(note, ""), (drain, "\t}\n\t" + note + drain[3:])],
                '"E0f "',
            ),
            (
                "end-of-link-before-its-data",
                [("if (skb->data[0] == HCI_EV_DISCONN_COMPLETE)\n\t\t\t\tcen_drain_data(bt, &active);", "")],
                '"Da3 Db3 E05 "',
            ),
            (
                "unchecked-data-tail",
                [("if (bt->aux[i].tail >= cen_aux_specs[i].slots)\n\t\t\treturn -EPROTO;", "")],
                "poll()",
            ),
        ]
        for name, changes, expected_msg in controls:
            code = order_prod
            for old, new in changes:
                if code.count(old) != 1:
                    raise RuntimeError(f"missing pattern for {name}")
                code = code.replace(old, new)
            variants.append(
                (
                    name,
                    order_prelude + code + ORDER_TESTS,
                    -signal.SIGABRT,
                    expected_msg,
                )
            )

    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    compiler = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory(prefix="centauri-bt-poll-test-") as directory:
        out = args.out or Path(directory)
        out.mkdir(parents=True, exist_ok=True)
        for name, code, expected, msg in variants:
            harness, binary = out / (name + ".c"), out / name
            harness.write_text(code)
            subprocess.run(
                compiler
                + [
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    str(harness),
                    "-o",
                    str(binary),
                ],
                check=True,
            )
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            (out / (name + ".log")).write_text(result.stdout + result.stderr)
            if result.returncode != expected or (
                expected and ("Assertion" not in result.stderr or msg not in result.stderr)
            ):
                raise RuntimeError(
                    f"{name}: exit {result.returncode}, expected {expected}\n"
                    + result.stdout
                    + result.stderr
                )
            print(f"{name}: {'PASS' if expected == 0 else 'correctly rejected'}")


if __name__ == "__main__":
    main()
