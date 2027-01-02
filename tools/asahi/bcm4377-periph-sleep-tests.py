#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run hci_bcm4377 autonomous peripheral sleep handshake tests on the host."""
from pathlib import Path
import re
import subprocess
import tempfile

DRIVER = Path(__file__).resolve().parents[2] / "drivers/bluetooth/hci_bcm4377.c"

FIXTURE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
typedef uint64_t dma_addr_t;
typedef int spinlock_t;
typedef int wait_queue_head_t;
typedef int atomic_t;
typedef int irqreturn_t;

#define IRQ_HANDLED 1
#define EINVAL 22
#define ENODEV 19
#define ETIMEDOUT 110
#define __packed __attribute__((packed))
#define __iomem
#define BIT(n) (1UL << (n))
#define GENMASK(h, l) (((~0U) - (1U << (l)) + 1) & (~0U >> (31 - (h))))
#define FIELD_PREP(mask, val) (((u32)(val) << __builtin_ctz(mask)) & (mask))
#define FIELD_GET(mask, reg) (((u32)(reg) & (mask)) >> __builtin_ctz(mask))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define unlikely(x) (x)
#define dma_rmb() ((void)0)
#define le16_to_cpu(x) (x)
#define cpu_to_le16(x) (x)
#define le32_to_cpu(x) (x)
#define cpu_to_le32(x) (x)
#define cpu_to_le64(x) (x)
#define spin_lock_irqsave(l, f) do { (void)(l); (f) = 0; } while (0)
#define spin_unlock_irqrestore(l, f) do { (void)(l); (void)(f); } while (0)
#define dev_dbg(...) ((void)0)
#define dev_warn(...) ((void)0)
#define dev_err(...) ((void)0)
#define for_each_set_bit(bit, addr, size) \
	for ((bit) = 0; (bit) < (size); (bit)++) if (*(addr) & BIT(bit))

#define BCM4377_TIMEOUT 1000
#define BCM4377_PERIPH_WAKE_TIMEOUT 50
static unsigned long jiffies;
#define time_after(a, b) ((long)((b) - (a)) < 0)
#define BCM4377_N_TRANSFER_RINGS 9
#define BCM4377_N_COMPLETION_RINGS 6
#define BCM4377_MAX_RING_SIZE 256
#define BCM4377_MAX_DOORBELLS 8
#define BCM4377_MSGID_GENERATION GENMASK(15, 8)
#define BCM4377_MSGID_ID GENMASK(7, 0)
#define BCM4377_BAR0_SLEEP_CONTROL 0x150
#define BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE 0
#define BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP 1
#define BCM4377_BAR0_SLEEP_CONTROL_AWAKE 2
#define BCM4377_BAR0_SLEEP_CONTROL_QUIESCE 3
#define BCM4377_BAR0_DOORBELL 0x174
#define BCM4377_BAR0_DOORBELL_VALUE GENMASK(31, 16)
#define BCM4377_BAR0_DOORBELL_IDX GENMASK(15, 8)
#define BCM4377_BAR0_DOORBELL_RING BIT(5)
#define BCM4377_BAR2_BOOTSTAGE 0x00
#define BCM4377_BAR2_RTI_STATUS 0x04

struct completion { int done; };
#define DECLARE_COMPLETION_ONSTACK(name) struct completion name = { 0 }
static unsigned long wait_for_completion_timeout(struct completion *c, unsigned long t)
{
	(void)t;
	return c->done ? 1 : 0;
}

static unsigned int wake_up_calls, pm_wake_events;
static void wake_up_all(wait_queue_head_t *q) { (void)q; wake_up_calls++; }
static void atomic_inc(atomic_t *v) { (*v)++; }

struct device { int dummy; };
struct pci_dev { struct device dev; };
static void pm_wakeup_dev_event(struct device *d, unsigned int msec, bool hard)
{
	(void)d; (void)msec; (void)hard;
	pm_wake_events++;
}

struct bcm4377_hw {
	u32 bar2_offset;
	bool supports_periph_sleep;
};

struct bcm4377_xfer_ring_entry {
#define BCM4377_XFER_RING_FLAG_PAYLOAD_MAPPED BIT(0)
#define BCM4377_XFER_RING_FLAG_PAYLOAD_IN_FOOTER BIT(1)
	u8 flags;
	__le16 len;
	u8 _unk0;
	__le64 payload;
	__le16 id;
	u8 _unk1[2];
} __packed;

struct bcm4377_peripheral_info {
	__le32 bootstage;
	__le32 rti_status;
	__le32 sleep_state;
	__le32 _reserved[5];
} __packed;

struct bcm4377_ring_state {
	__le16 completion_ring_head[BCM4377_N_COMPLETION_RINGS];
	__le16 completion_ring_tail[BCM4377_N_COMPLETION_RINGS];
	__le16 xfer_ring_head[BCM4377_N_TRANSFER_RINGS];
	__le16 xfer_ring_tail[BCM4377_N_TRANSFER_RINGS];
};

struct bcm4377_transfer_ring {
	u8 ring_id;
	u8 doorbell;
	size_t payload_size;
	size_t mapped_payload_size;
	u16 n_entries;
	u16 head;
	u8 generation;
	bool sync;
	bool virtual;
	bool allow_wait;
	void *ring;
	void *payloads;
	dma_addr_t payloads_dma;
	struct completion **events;
	unsigned long msgids[4];
	spinlock_t lock;
};

struct bcm4377_completion_ring {
	bool enabled;
};

struct bcm4377_data {
	struct pci_dev *pdev;
	const struct bcm4377_hw *hw;
	u8 *bar0;
	u8 *bar2;
	u32 bootstage;
	u32 rti_status;
	bool irq_blocked;
	u64 dma_window_base;
	bool running;
	bool rpm_suspended;
	bool wake_armed;
	bool quiesced;
	bool hci_quiesced;
	bool unquiesce_pending;
	atomic_t irq_count;
	wait_queue_head_t event;
	spinlock_t sleep_lock;
	u32 sleep_state;
	bool periph_wake_pending;
	bool periph_sleep_pinned;
	unsigned long periph_wake_jiffies;
	u8 pending_doorbells;
	u16 pending_doorbell_val[BCM4377_MAX_DOORBELLS];
	struct bcm4377_peripheral_info *peripheral_info;
	struct bcm4377_ring_state *ring_state;
	struct bcm4377_completion_ring control_ack_ring, hci_acl_event_ring,
		hci_acl_ack_ring, sco_ack_ring, sco_event_ring;
};

static u32 sleep_writes[16];
static unsigned int sleep_write_cnt;
static u32 doorbell_writes[16];
static unsigned int doorbell_write_cnt;
static struct bcm4377_data *active_dev;
static bool auto_wake_on_awake;

static void iowrite32(u32 val, void *addr)
{
	if (addr == active_dev->bar0 + BCM4377_BAR0_SLEEP_CONTROL) {
		assert(sleep_write_cnt < 16);
		sleep_writes[sleep_write_cnt++] = val;
		if (auto_wake_on_awake && val == BCM4377_BAR0_SLEEP_CONTROL_AWAKE) {
			active_dev->peripheral_info->sleep_state =
				BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE;
			active_dev->sleep_state =
				BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE;
			active_dev->periph_wake_pending = false;
		}
	} else if (addr == active_dev->bar0 + BCM4377_BAR0_DOORBELL) {
		assert(doorbell_write_cnt < 16);
		doorbell_writes[doorbell_write_cnt++] = val;
	}
	memcpy(addr, &val, sizeof(val));
}

static u32 ioread32(void *addr)
{
	u32 v;

	memcpy(&v, addr, sizeof(v));
	return v;
}

#define wait_event_timeout(wq, cond, timeout) ({ (void)(wq); (void)(timeout); (cond) ? 1UL : 0UL; })

static int bitmap_find_free_region(unsigned long *bm, unsigned int bits, int order)
{
	unsigned int i;

	(void)order;
	for (i = 0; i < bits; i++) {
		if (!(bm[i / 64] & (1UL << (i % 64)))) {
			bm[i / 64] |= (1UL << (i % 64));
			return i;
		}
	}
	return -1;
}

static void bcm4377_set_xfer_head(struct bcm4377_data *bcm4377,
				  struct bcm4377_transfer_ring *ring, u16 head)
{
	ring->head = head;
	bcm4377->ring_state->xfer_ring_head[ring->ring_id] = cpu_to_le16(head);
}

static void bcm4377_update_state(struct bcm4377_data *bcm4377,
				 u32 bootstage, u32 rti_status)
{
	bcm4377->bootstage = bootstage;
	bcm4377->rti_status = rti_status;
}

static void bcm4377_poll_completion_ring(struct bcm4377_data *bcm4377,
					 struct bcm4377_completion_ring *ring)
{
	(void)bcm4377;
	(void)ring;
}
"""

CASES = r"""
int main(void)
{
	struct pci_dev pdev = {};
	struct bcm4377_hw hw = { .supports_periph_sleep = true };
	struct bcm4377_hw legacy_hw = { .supports_periph_sleep = false };
	struct bcm4377_peripheral_info pinfo = {};
	struct bcm4377_ring_state rstate = {};
	u8 bar0[0x200] = {}, bar2[0x10] = {};
	u8 ring_buf[16 * (sizeof(struct bcm4377_xfer_ring_entry) + 16)] = {};
	struct bcm4377_transfer_ring ring = {
		.ring_id = 1,
		.doorbell = 1,
		.payload_size = 16,
		.n_entries = 16,
		.ring = ring_buf,
	};
	struct bcm4377_data d = {
		.pdev = &pdev,
		.hw = &hw,
		.bar0 = bar0,
		.bar2 = bar2,
		.peripheral_info = &pinfo,
		.ring_state = &rstate,
	};
	u8 payload[4] = { 1, 2, 3, 4 };
	u32 tmp;

	active_dev = &d;
	tmp = 2;
	memcpy(bar2 + BCM4377_BAR2_BOOTSTAGE, &tmp, sizeof(tmp));
	memcpy(bar2 + BCM4377_BAR2_RTI_STATUS, &tmp, sizeof(tmp));

	/* 1. Active enqueue writes doorbell directly and does NOT write AWAKE. */
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(sleep_write_cnt == 0);
	assert(doorbell_write_cnt == 1);
	assert(FIELD_GET(BCM4377_BAR0_DOORBELL_VALUE, doorbell_writes[0]) == 1);

	/* 2. Firmware requests peripheral sleep (1): IRQ acks with 1. */
	pinfo.sleep_state = BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP;
	bcm4377_irq(0, &d);
	assert(d.sleep_state == BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);
	assert(sleep_write_cnt == 1 && sleep_writes[0] == BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);

	/* 3. Two enqueues while asleep defer doorbell and emit exactly one AWAKE (2). */
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(doorbell_write_cnt == 1);
	assert(sleep_write_cnt == 2 && sleep_writes[1] == BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	assert(d.periph_wake_pending);
	assert(d.pending_doorbells == BIT(1));
	assert(d.pending_doorbell_val[1] == 3);

	/* 3b. After wake timeout, another enqueue retries AWAKE if firmware is still asleep. */
	jiffies += BCM4377_PERIPH_WAKE_TIMEOUT + 1;
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(doorbell_write_cnt == 1);
	assert(sleep_write_cnt == 3 && sleep_writes[2] == BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	assert(d.pending_doorbell_val[1] == 4);

	/* 4. Firmware wakes to ACTIVE (0): IRQ writes 0 and flushes latest doorbell (4). */
	pinfo.sleep_state = BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE;
	bcm4377_irq(0, &d);
	assert(d.sleep_state == BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	assert(!d.periph_wake_pending);
	assert(d.pending_doorbells == 0);
	assert(sleep_write_cnt == 4 && sleep_writes[3] == BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	assert(doorbell_write_cnt == 2);
	assert(FIELD_GET(BCM4377_BAR0_DOORBELL_VALUE, doorbell_writes[1]) == 4);
	assert(wake_up_calls == 1);

	/* 4b. Lost wake MSI recovery: firmware wrote ACTIVE (0) without IRQ, timeout flushes. */
	sleep_write_cnt = 0;
	doorbell_write_cnt = 0;
	pinfo.sleep_state = BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP;
	bcm4377_irq(0, &d);
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(d.periph_wake_pending && doorbell_write_cnt == 0);
	pinfo.sleep_state = BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE;
	jiffies += BCM4377_PERIPH_WAKE_TIMEOUT + 1;
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(d.sleep_state == BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	assert(!d.periph_wake_pending && d.pending_doorbells == 0);
	assert(doorbell_write_cnt == 1);
	assert(FIELD_GET(BCM4377_BAR0_DOORBELL_VALUE, doorbell_writes[0]) == 6);
	assert(wake_up_calls == 2);

	/* 4c. Command timeout re-pokes AWAKE when still waiting for peripheral wake. */
	sleep_write_cnt = 0;
	pinfo.sleep_state = BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP;
	bcm4377_irq(0, &d);
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(sleep_write_cnt == 2 && sleep_writes[1] == BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	bcm4377_sleep_poke_awake(&d);
	assert(sleep_write_cnt == 3 && sleep_writes[2] == BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	pinfo.sleep_state = BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE;
	bcm4377_irq(0, &d);

	/* 5. Remote wake s2idle pin: writes AWAKE, rejects sleep requests, keeps IRQ wakeup, unpins on resume. */
	sleep_write_cnt = 0;
	pm_wake_events = 0;
	bcm4377_sleep_pin_awake(&d);
	assert(d.periph_sleep_pinned);
	assert(sleep_write_cnt == 1 && sleep_writes[0] == BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	d.wake_armed = true;
	pinfo.sleep_state = BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP;
	bcm4377_irq(0, &d);
	assert(d.sleep_state == BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);
	assert(sleep_write_cnt == 2 && sleep_writes[1] == BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	assert(pm_wake_events == 1);
	d.wake_armed = false;
	bcm4377_sleep_unpin_awake(&d);
	assert(!d.periph_sleep_pinned);
	assert(sleep_write_cnt == 3 && sleep_writes[2] == BCM4377_BAR0_SLEEP_CONTROL_UNQUIESCE);

	/* 6. Quiesce while in PERIPH_SLEEP wakes with AWAKE (2) before writing QUIESCE (3). */
	sleep_write_cnt = 0;
	pinfo.sleep_state = BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP;
	bcm4377_irq(0, &d);
	assert(d.sleep_state == BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);
	assert(sleep_write_cnt == 1 && sleep_writes[0] == BCM4377_BAR0_SLEEP_CONTROL_PERIPH_SLEEP);
	auto_wake_on_awake = true;
	bcm4377_sleep_quiesce(&d, &d.quiesced);
	assert(d.quiesced);
	assert(sleep_write_cnt == 3);
	assert(sleep_writes[1] == BCM4377_BAR0_SLEEP_CONTROL_AWAKE);
	assert(sleep_writes[2] == BCM4377_BAR0_SLEEP_CONTROL_QUIESCE);

	/* 7. Legacy chip (supports_periph_sleep = false) keeps per-enqueue AWAKE poke. */
	d.quiesced = false;
	d.hw = &legacy_hw;
	auto_wake_on_awake = false;
	sleep_write_cnt = 0;
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(sleep_write_cnt == 1 && sleep_writes[0] == BCM4377_BAR0_SLEEP_CONTROL_AWAKE);

	/*
	 * 8. A high-window radio that isn't back after a sleep or hibernation is
	 * not written to. Low-window radios are as before.
	 */
	d.irq_blocked = true;
	sleep_write_cnt = doorbell_write_cnt = 0;
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);
	assert(sleep_write_cnt == 1 && doorbell_write_cnt == 1);
	d.dma_window_base = 1ULL << 40;
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == -ENODEV);
	assert(sleep_write_cnt == 1 && doorbell_write_cnt == 1);
	d.irq_blocked = false;
	assert(bcm4377_enqueue(&d, &ring, payload, sizeof(payload), false) == 0);

	puts("PASS: bcm4377 peripheral sleep handshake, wake timeout recovery, s2idle AWAKE pin, quiesce wake, legacy fallback");
	return 0;
}
"""


def extract(src: str, name: str) -> str:
    m = re.search(rf"^static [^\n]*\b{name}\([^;]*?\)\n\{{", src, re.M | re.S)
    if not m:
        raise ValueError(f"function not found: {name}")
    pos = src.index("{", m.start()) + 1
    depth = 1
    while depth:
        depth += (src[pos] == "{") - (src[pos] == "}")
        pos += 1
    return src[m.start():pos] + "\n"


def main() -> None:
    src = DRIVER.read_text()
    funcs = [
        "bcm4377_periph_sleep_enabled",
        "bcm4377_write_doorbell",
        "bcm4377_flush_doorbells_locked",
        "bcm4377_wake_peripheral_locked",
        "bcm4377_sleep_recover_active_locked",
        "bcm4377_sleep_poke_awake",
        "bcm4377_ring_doorbell",
        "bcm4377_sleep_reset_state",
        "bcm4377_sleep_pin_awake",
        "bcm4377_sleep_unpin_awake",
        "bcm4377_sleep_quiesce",
        "bcm4377_handle_sleep_state",
        "bcm4377_irq",
        "bcm4377_radio_blocked",
        "bcm4377_enqueue",
    ]
    extracted = "\n".join(extract(src, fn) for fn in funcs)
    with tempfile.TemporaryDirectory() as td:
        cfile = Path(td) / "test.c"
        exe = Path(td) / "test"
        cfile.write_text(FIXTURE + extracted + CASES)
        subprocess.run(
            [
                "cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-Wno-unused-parameter",
                "-fsanitize=address,undefined",
                str(cfile), "-o", str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
