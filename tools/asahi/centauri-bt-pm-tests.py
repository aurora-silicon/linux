#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for btcentauri idle host-sleep and sleep/resume fault recovery.

Compiles the actual cen_state(), cen_queue_fault_locked(), cen_fault_work(),
cen_transport_wake_locked(), cen_transport_sleep_locked(),
cen_transport_sleep_unwind_locked(), cen_hci_open(), cen_hci_close(),
cen_hci_reset(), cen_suspend(), and cen_resume() helpers and the start of
cen_probe() from drivers/bluetooth/btcentauri.c with lightweight kernel stubs
and verifies idle ACIPC host-sleep transitions, locking, recovery when Beta's
firmware leaves execution state 2, and that nothing reads the chip behind a PCIe
port that its host has given up.
"""
import argparse
import os
import re
import resource
import shlex
import signal
import subprocess
import tempfile
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[2] / "drivers/bluetooth/btcentauri.c"


def function(source, name):
    match = re.search(r"^static [^\n]+\b" + name + r"\([^;]+?\)\n\{", source, re.M)
    if not match:
        raise RuntimeError(f"missing driver helper: {name}")
    start = match.start()
    pos = source.index("{", start)
    depth = 1
    end = pos + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


STUBS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint16_t u16;
typedef uint32_t u32;

#define U32_MAX UINT32_MAX
#define HZ 250
#define PCI_VENDOR_ID 0x00
#define PCI_CAP_ID_MSI 5
#define PCI_MSI_FLAGS 2
#define PCI_MSI_FLAGS_ENABLE 1
#define PCI_MSI_FLAGS_64BIT 0x80
#define PCI_MSI_ADDRESS_LO 4
#define PCI_MSI_ADDRESS_HI 8
#define PCI_MSI_DATA_64 12
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define lockdep_assert_held(m) assert(*(m))
#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define dev_err(dev, fmt, ...) do { (void)(dev); if (0) printf(fmt, ##__VA_ARGS__); } while (0)
#define dev_warn(dev, fmt, ...) do { (void)(dev); if (0) printf(fmt, ##__VA_ARGS__); } while (0)
/* As with dynamic debug on: the arguments are evaluated. */
#define dev_dbg(dev, fmt, ...) do { (void)(dev); snprintf(NULL, 0, fmt, ##__VA_ARGS__); } while (0)
#define bt_dev_err(hdev, fmt, ...) do { (void)(hdev); snprintf(NULL, 0, fmt, ##__VA_ARGS__); } while (0)

struct device { struct device *parent; void *of_node; };
struct pci_dev {
	struct device dev;
	void *drvdata, *bus;
	u16 vendor;
	bool msi_enabled;
	unsigned int devfn;
};
struct hci_dev { void *drvdata; };
struct work_struct { int queued; };
struct delayed_work { struct work_struct work; unsigned long delay; int queued; };
struct sk_buff_head { int purged; };

struct cen_sleep_msi {
	int cap;
	u16 flags, data;
	u32 lo, hi;
	bool saved;
};

struct cen_bt {
	struct pci_dev *pdev;
	struct hci_dev *hdev;
	void *bar, *arena;
	int lock;
	struct delayed_work poll;
	struct delayed_work fault_work;
	struct sk_buff_head txq;
	struct sk_buff_head acl_txq, le_txq, sco_txq, iso_txq;
	bool ipc_requested, running, removing, faulted;
	bool transport_paused, transport_sleep_sent;
	bool deep_d3;
	u32 saved_memswap[3];
	unsigned int idle_polls, tx_head, rx_head;
	bool hrb_status_pending;
	u16 hrb_sync_pending_wire, hrb_sync_pending_orig;
	struct cen_sleep_msi sleep_msi;
};

/* Distinct, so that work put on the wrong queue is noticed. */
enum { system_power_efficient_wq = 1, system_freezable_wq };

static struct cen_bt *active;
static bool port_given_up;
static unsigned int bar_exec, bar_ipc;
static bool suspend_via_fw;
static u32 pci_vendor_id_val;
static u32 sleep_status_val;
static int transport_sleep_ret, transport_wake_ret;
static bool transport_sleep_posted;
static unsigned int transport_sleep_exec_after;
static int transport_sleep_calls, transport_wake_calls;
static int pci_save_ret;
static int hci_reset_calls, beta_fault_calls;
static int poll_cancel_calls, poll_mod_calls, fault_queue_calls;
static int hrb_clear_calls, queue_purge_calls;

static void mutex_lock(int *m) { assert(!*m); *m = 1; }
static void mutex_unlock(int *m) { assert(*m); *m = 0; }

static struct pci_dev *to_pci_dev(struct device *dev)
{
	return container_of(dev, struct pci_dev, dev);
}

static void *pci_get_drvdata(struct pci_dev *pdev) { return pdev->drvdata; }
static void *hci_get_drvdata(struct hci_dev *hdev) { return hdev->drvdata; }
static struct delayed_work *to_delayed_work(struct work_struct *work)
{
	return container_of(work, struct delayed_work, work);
}

static bool pci_dev_is_disconnected(const struct pci_dev *pdev)
{
	assert(pdev == active->pdev);
	return port_given_up;
}

static unsigned int cen_mock_readl(void *addr)
{
	assert(!port_given_up);
	return (char *)addr - (char *)active->bar == 0x18 ? bar_exec : bar_ipc;
}
#define readl cen_mock_readl

static unsigned int cen_tail(struct cen_bt *bt, unsigned int ring)
{
	(void)bt; (void)ring;
	return 0;
}

static u32 cen_sleep_status(struct cen_bt *bt)
{
	(void)bt;
	return sleep_status_val;
}

static void cen_hrb_clear(struct cen_bt *bt)
{
	assert(bt->lock);
	hrb_clear_calls++;
}

static void skb_queue_purge(struct sk_buff_head *q)
{
	q->purged++;
	queue_purge_calls++;
}

static void cancel_delayed_work_sync(struct delayed_work *dw)
{
	/* Never cancel poll work while holding bt->lock (would deadlock cen_poll). */
	assert(!active->lock);
	dw->queued = 0;
	poll_cancel_calls++;
}

static bool mod_delayed_work(int wq, struct delayed_work *dw, unsigned long delay)
{
	assert(wq == system_power_efficient_wq);
	dw->queued = 1;
	dw->delay = delay;
	poll_mod_calls++;
	return true;
}

static bool queue_delayed_work(int wq, struct delayed_work *dw, unsigned long delay)
{
	assert(wq == system_freezable_wq);
	dw->queued = 1;
	dw->delay = delay;
	fault_queue_calls++;
	return true;
}

static int cen_transport_state(struct cen_bt *bt, bool asleep, bool *posted)
{
	assert(bt->lock);
	if (posted)
		*posted = false;
	if (asleep) {
		transport_sleep_calls++;
		if (posted)
			*posted = transport_sleep_posted;
		if (transport_sleep_exec_after != 2)
			bar_exec = transport_sleep_exec_after;
		if (!transport_sleep_ret)
			sleep_status_val = 3;
		return transport_sleep_ret;
	}
	transport_wake_calls++;
	if (!transport_wake_ret)
		sleep_status_val = 0;
	return transport_wake_ret;
}

static bool pm_suspend_via_firmware(void) { return suspend_via_fw; }
static int pci_find_capability(struct pci_dev *pdev, int cap) { (void)pdev; (void)cap; return 0; }
static int pci_read_config_word(struct pci_dev *pdev, int where, u16 *val)
{
	(void)pdev; (void)where; *val = 0; return 0;
}
static int pci_read_config_dword(struct pci_dev *pdev, int where, u32 *val)
{
	(void)pdev;
	*val = (where == PCI_VENDOR_ID) ? pci_vendor_id_val : 0;
	return 0;
}
static void device_set_awake_path(struct device *dev) { (void)dev; }
static int pci_save_state(struct pci_dev *pdev) { (void)pdev; return pci_save_ret; }

static void hci_reset_dev(struct hci_dev *hdev)
{
	(void)hdev;
	hci_reset_calls++;
}

static void apple_centauri_n1_beta_fault(struct pci_dev *pdev, const char *reason)
{
	(void)pdev;
	(void)reason;
	beta_fault_calls++;
}

/* What cen_probe() needs up to the point where it enables its function */
struct pci_device_id { int dummy; };
struct pci_host_bridge { struct device dev; };
#define PCI_FUNC(devfn) ((devfn) & 7)
#define GFP_KERNEL 0
#define INIT_DELAYED_WORK(dw, fn) ((dw)->queued = 0)
static struct pci_host_bridge host;

static struct pci_host_bridge *pci_find_host_bridge(void *bus) { (void)bus; return &host; }
static bool of_device_is_compatible(const void *np, const char *name)
{
	(void)np; (void)name;
	return false;
}
static void *devm_kzalloc(struct device *dev, size_t size, int flags)
{
	(void)dev; (void)flags;
	assert(size == sizeof(*active));
	return active;
}
static void mutex_init(int *m) { *m = 0; }
static void skb_queue_head_init(struct sk_buff_head *q) { q->purged = 0; }
static int pcim_enable_device(struct pci_dev *pdev) { (void)pdev; return -EIO; }

static int restore_pci_calls;
static void cen_restore_pci(struct cen_bt *bt)
{
	bt->deep_d3 = false;
	bt->sleep_msi.saved = false;
	restore_pci_calls++;
}

static int cen_resume(struct device *dev);
'''

TESTS = r'''
static void reset_env(struct cen_bt *bt, struct pci_dev *pdev, struct hci_dev *hdev,
		      char *bar)
{
	memset(bt, 0, sizeof(*bt));
	memset(pdev, 0, sizeof(*pdev));
	memset(hdev, 0, sizeof(*hdev));
	pdev->drvdata = bt;
	hdev->drvdata = bt;
	bt->pdev = pdev;
	bt->hdev = hdev;
	bt->bar = bar;
	bt->arena = bar;
	active = bt;
	port_given_up = false;
	bt->ipc_requested = true;
	bt->running = true;
	bar_exec = 2;
	bar_ipc = 2;
	suspend_via_fw = false;
	pci_vendor_id_val = 0x1903106b;
	pdev->vendor = 0x106b;
	sleep_status_val = 0;
	transport_sleep_ret = 0;
	transport_wake_ret = 0;
	transport_sleep_posted = true;
	transport_sleep_exec_after = 2;
	transport_sleep_calls = 0;
	transport_wake_calls = 0;
	pci_save_ret = 0;
	hci_reset_calls = 0;
	beta_fault_calls = 0;
	poll_cancel_calls = 0;
	poll_mod_calls = 0;
	fault_queue_calls = 0;
	restore_pci_calls = 0;
	hrb_clear_calls = 0;
	queue_purge_calls = 0;
}

int main(void)
{
	struct cen_bt bt;
	struct pci_dev pdev;
	struct hci_dev hdev;
	char bar[0x100];

	/* 1. Healthy sleep and wake while open resumes polling at once,
	 * without the idle back-off from before the sleep and without faulting.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	bt.idle_polls = 100;
	assert(cen_suspend(&pdev.dev) == 0);
	assert(bt.transport_sleep_sent && bt.transport_paused);
	assert(sleep_status_val == 3 && transport_sleep_calls == 1);
	assert(cen_resume(&pdev.dev) == 0);
	assert(!bt.transport_sleep_sent && !bt.transport_paused);
	assert(sleep_status_val == 0 && transport_wake_calls == 1);
	assert(bt.running && !bt.faulted && fault_queue_calls == 0);
	assert(poll_mod_calls == 1 && bt.poll.queued == 1);
	assert(bt.poll.delay == 0 && bt.idle_polls == 0);
	assert(!bt.lock);

	/* 2. Beta firmware dies during sleep (exec=0): wake fails, unpauses,
	 * stops transport, marks faulted, queues fault_work, and blocks open.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	assert(cen_suspend(&pdev.dev) == 0);
	bar_exec = 0;
	transport_wake_ret = -EIO;
	assert(cen_resume(&pdev.dev) == -EIO);
	assert(!bt.transport_sleep_sent && !bt.transport_paused);
	assert(!bt.running && bt.faulted);
	assert(fault_queue_calls == 1 && bt.fault_work.queued == 1);
	assert(bt.fault_work.delay == 2 * HZ);
	assert(cen_hci_open(&hdev) == -ENETDOWN);
	cen_fault_work(&bt.fault_work.work);
	assert(hci_reset_calls == 1 && beta_fault_calls == 1);
	assert(!bt.lock);

	/* 3. Wake fails while exec==2 (e.g. ipc dropped): unpauses & stops
	 * transport without spuriously requesting an N1 warm reset.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	assert(cen_suspend(&pdev.dev) == 0);
	bar_exec = 2;
	bar_ipc = 0;
	transport_wake_ret = -EIO;
	assert(cen_resume(&pdev.dev) == -EIO);
	assert(!bt.transport_sleep_sent && !bt.transport_paused);
	assert(!bt.running && !bt.faulted && fault_queue_calls == 0);
	assert(!bt.lock);

	/* 4. Suspend undo when Beta dies right at sleep entry queues recovery. */
	reset_env(&bt, &pdev, &hdev, bar);
	transport_sleep_ret = -EIO;
	transport_wake_ret = -EIO;
	/* Simulate exec leaving 2 during cen_transport_state(true): */
	bt.transport_sleep_sent = true;
	bt.transport_paused = true;
	bar_exec = 0xffffffff;
	assert(cen_resume(&pdev.dev) == -EIO);
	assert(!bt.transport_sleep_sent && !bt.transport_paused);
	assert(!bt.running && bt.faulted && fault_queue_calls == 1);
	assert(!bt.lock);

	/* 5. cen_fault_work racing with transport_paused re-queues instead of
	 * silently dropping the recovery request.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	bt.faulted = true;
	bt.transport_paused = true;
	cen_fault_work(&bt.fault_work.work);
	assert(hci_reset_calls == 0 && beta_fault_calls == 0);
	assert(fault_queue_calls == 1 && bt.fault_work.queued == 1);
	bt.transport_paused = false;
	cen_fault_work(&bt.fault_work.work);
	assert(hci_reset_calls == 1 && beta_fault_calls == 1);
	assert(!bt.lock);

	/* 6. Teardown (removing=true) suppresses fault queueing and dispatch. */
	reset_env(&bt, &pdev, &hdev, bar);
	bt.transport_sleep_sent = true;
	bt.transport_paused = true;
	bt.removing = true;
	bar_exec = 0;
	transport_wake_ret = -EIO;
	assert(cen_resume(&pdev.dev) == -EIO);
	assert(!bt.faulted && fault_queue_calls == 0);
	cen_fault_work(&bt.fault_work.work);
	assert(hci_reset_calls == 0 && beta_fault_calls == 0);
	assert(!bt.lock);

	/* 7. Firmware deep sleep: healthy suspend/resume saves memswap, marks
	 * deep_d3, and clears it on wake without faulting.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	suspend_via_fw = true;
	assert(cen_suspend(&pdev.dev) == 0);
	assert(bt.deep_d3 && bt.transport_sleep_sent && bt.transport_paused);
	assert(cen_resume(&pdev.dev) == 0);
	assert(!bt.deep_d3 && !bt.transport_sleep_sent && !bt.transport_paused);
	assert(bt.running && !bt.faulted && fault_queue_calls == 0);
	assert(restore_pci_calls == 1);
	assert(!bt.lock);

	/* 8. Firmware deep sleep with absent endpoint (PCI_VENDOR_ID == ~0U)
	 * on wake queues fault recovery.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	suspend_via_fw = true;
	assert(cen_suspend(&pdev.dev) == 0);
	assert(bt.deep_d3 && bt.transport_sleep_sent && bt.transport_paused);
	pci_vendor_id_val = ~0U;
	assert(cen_resume(&pdev.dev) == 0);
	assert(!bt.deep_d3 && !bt.transport_sleep_sent && !bt.transport_paused);
	assert(!bt.running && bt.faulted && fault_queue_calls == 1);
	assert(!bt.lock);

	/* 9. Closing HCI puts Beta into idle ACIPC host-sleep; repeat close is
	 * idempotent; opening HCI wakes Beta and resumes immediate polling.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	bt.idle_polls = 50;
	assert(cen_hci_close(&hdev) == 0);
	assert(!bt.running && bt.idle_polls == 0);
	assert(poll_cancel_calls == 1 && hrb_clear_calls == 1 && queue_purge_calls == 5);
	assert(bt.transport_sleep_sent && sleep_status_val == 3);
	assert(transport_sleep_calls == 1 && transport_wake_calls == 0);
	/* Repeat close does not re-post sleep while already at sleep_status==3. */
	assert(cen_hci_close(&hdev) == 0);
	assert(transport_sleep_calls == 1 && bt.transport_sleep_sent);
	/* Opening wakes Beta and schedules poll immediately. */
	assert(cen_hci_open(&hdev) == 0);
	assert(bt.running && !bt.transport_sleep_sent && sleep_status_val == 0);
	assert(transport_wake_calls == 1 && poll_mod_calls == 1 && bt.poll.queued == 1);
	assert(bt.poll.delay == 0 && bt.idle_polls == 0);
	assert(!bt.lock);

	/* 10. cen_hci_close() skips idle host-sleep when removing, faulted, or paused. */
	reset_env(&bt, &pdev, &hdev, bar);
	bt.removing = true;
	assert(cen_hci_close(&hdev) == 0);
	assert(!bt.transport_sleep_sent && transport_sleep_calls == 0);
	reset_env(&bt, &pdev, &hdev, bar);
	bt.faulted = true;
	assert(cen_hci_close(&hdev) == 0);
	assert(!bt.transport_sleep_sent && transport_sleep_calls == 0);
	reset_env(&bt, &pdev, &hdev, bar);
	bt.transport_paused = true;
	assert(cen_hci_close(&hdev) == 0);
	assert(!bt.transport_sleep_sent && transport_sleep_calls == 0);
	assert(!bt.lock);

	/* 11. cen_hci_open() wake errors:
	 *  - Transient timeout with exec==2 && ipc==2 keeps transport_sleep_sent
	 *    so a subsequent open retries wake instead of ringing sleeping rings.
	 *  - Firmware stop (exec!=2) clears transport_sleep_sent and queues fault.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	assert(cen_hci_close(&hdev) == 0);
	assert(bt.transport_sleep_sent);
	transport_wake_ret = -ETIMEDOUT;
	assert(cen_hci_open(&hdev) == -ETIMEDOUT);
	assert(!bt.running && !bt.faulted && bt.transport_sleep_sent);
	assert(poll_mod_calls == 0 && transport_wake_calls == 1);
	/* Retry succeeds once firmware responds. */
	transport_wake_ret = 0;
	assert(cen_hci_open(&hdev) == 0);
	assert(bt.running && !bt.transport_sleep_sent && transport_wake_calls == 2);
	/* Firmware stops while closed: open fails and schedules recovery. */
	assert(cen_hci_close(&hdev) == 0);
	bar_exec = 0;
	transport_wake_ret = -EIO;
	assert(cen_hci_open(&hdev) == -EIO);
	assert(!bt.running && !bt.transport_sleep_sent && bt.faulted);
	assert(fault_queue_calls == 1);
	assert(!bt.lock);

	/* 12. cen_hci_close() idle sleep failures unwind cleanly:
	 *  - Timeout with exec==2 wakes Beta back up without faulting.
	 *  - Firmware stop mid-sleep clears transport_sleep_sent and queues fault.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	transport_sleep_ret = -ETIMEDOUT;
	assert(cen_hci_close(&hdev) == 0);
	assert(!bt.running && !bt.faulted && fault_queue_calls == 0);
	assert(transport_sleep_calls == 1 && transport_wake_calls == 1);
	assert(!bt.transport_sleep_sent);

	reset_env(&bt, &pdev, &hdev, bar);
	transport_sleep_ret = -EIO;
	transport_sleep_exec_after = 3;
	assert(cen_hci_close(&hdev) == 0);
	assert(!bt.running && bt.faulted && fault_queue_calls == 1);
	assert(!bt.transport_sleep_sent && transport_wake_calls == 0);
	assert(!bt.lock);

	/* 13. System suspend/resume while HCI is closed:
	 *  - Already asleep: suspend does not re-post sleep; resume stays asleep.
	 *  - Firmware woke during resume (sleep_status!=3): resume re-sleeps.
	 *  - Firmware died during sleep (exec!=2): resume faults & returns -EIO.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	assert(cen_hci_close(&hdev) == 0);
	assert(transport_sleep_calls == 1 && sleep_status_val == 3);
	assert(cen_suspend(&pdev.dev) == 0);
	assert(transport_sleep_calls == 1 && bt.transport_paused && bt.transport_sleep_sent);
	assert(cen_resume(&pdev.dev) == 0);
	assert(!bt.transport_paused && bt.transport_sleep_sent && !bt.running);
	assert(transport_wake_calls == 0 && transport_sleep_calls == 1 && poll_mod_calls == 0);

	/* Firmware woke up on resume while closed: re-enter idle host-sleep. */
	assert(cen_suspend(&pdev.dev) == 0);
	sleep_status_val = 0;
	assert(cen_resume(&pdev.dev) == 0);
	assert(!bt.transport_paused && bt.transport_sleep_sent && sleep_status_val == 3);
	assert(transport_sleep_calls == 2 && transport_wake_calls == 0 && poll_mod_calls == 0);

	/* Firmware stopped during sleep while closed: detect and queue fault. */
	assert(cen_suspend(&pdev.dev) == 0);
	bar_exec = 0;
	assert(cen_resume(&pdev.dev) == -EIO);
	assert(!bt.transport_paused && !bt.transport_sleep_sent);
	assert(bt.faulted && fault_queue_calls == 1);
	assert(!bt.lock);

	/* 14. Aborted suspend & pause races:
	 *  - pci_save_state failure while closed keeps Beta asleep and unpauses.
	 *  - sleep failure in suspend while closed unwinds once without re-sleeping.
	 *  - cen_hci_open() while transport_paused defers wake to cen_resume().
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	assert(cen_hci_close(&hdev) == 0);
	pci_save_ret = -ENOMEM;
	assert(cen_suspend(&pdev.dev) == -ENOMEM);
	assert(!bt.transport_paused && bt.transport_sleep_sent && sleep_status_val == 3);
	assert(transport_sleep_calls == 1 && transport_wake_calls == 0);

	reset_env(&bt, &pdev, &hdev, bar);
	bt.running = false;
	transport_sleep_ret = -ETIMEDOUT;
	assert(cen_suspend(&pdev.dev) == -ETIMEDOUT);
	assert(!bt.transport_paused && !bt.transport_sleep_sent);
	assert(transport_sleep_calls == 1 && transport_wake_calls == 1);

	reset_env(&bt, &pdev, &hdev, bar);
	assert(cen_hci_close(&hdev) == 0);
	assert(cen_suspend(&pdev.dev) == 0);
	assert(cen_hci_open(&hdev) == 0);
	assert(bt.running && bt.transport_sleep_sent && transport_wake_calls == 0 && poll_mod_calls == 0);
	assert(cen_resume(&pdev.dev) == 0);
	assert(bt.running && !bt.transport_sleep_sent && !bt.transport_paused);
	assert(transport_wake_calls == 1 && poll_mod_calls == 1);
	assert(!bt.lock);

	/* 15. The port is not back after the sleep and its host has given it up.
	 * Until the N1's restart takes this driver away, nothing reads the chip:
	 * not a later sleep, light or deep, not switching Bluetooth on, and not
	 * the report of an HCI timeout. Bluetooth is off or on before the sleep.
	 */
	for (int on = 0; on < 2; on++) {
		reset_env(&bt, &pdev, &hdev, bar);
		if (!on)
			assert(cen_hci_close(&hdev) == 0);
		suspend_via_fw = true;
		assert(cen_suspend(&pdev.dev) == 0);
		port_given_up = true;
		pci_vendor_id_val = ~0U;
		assert(cen_resume(&pdev.dev) == 0);
		assert(bt.faulted == on);
		assert(cen_hci_open(&hdev) == -ENETDOWN);
		assert(!bt.running && poll_mod_calls == 0);
		cen_hci_reset(&hdev);
		for (int deep = 0; deep < 2; deep++) {
			suspend_via_fw = deep;
			assert(cen_suspend(&pdev.dev) == 0);
			assert(!bt.transport_sleep_sent && !bt.deep_d3);
			assert(cen_resume(&pdev.dev) == 0);
			assert(!bt.running && !bt.transport_paused);
		}
		assert(transport_sleep_calls == 1 && transport_wake_calls == 0);
		assert(!bt.lock);
	}

	/* 16. Loaded again behind such a port, the driver refuses before it enables its function. */
	reset_env(&bt, &pdev, &hdev, bar);
	pdev.devfn = 2;
	assert(cen_probe(&pdev, NULL) == -EIO);
	port_given_up = true;
	assert(cen_probe(&pdev, NULL) == -ENODEV);

	printf("centauri-bt-pm-tests: PASS (16 cases)\n");
	return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--negative-controls", action="store_true")
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    source = SOURCE.read_text()
    # cen_poll() uses cen_queue_fault_locked() too; keep cen_queue_fault_locked
    # before cen_fault_work/cen_transport_*/cen_hci_*/cen_suspend/cen_resume.
    helpers = "\n".join(function(source, name) for name in (
        "cen_state", "cen_queue_fault_locked", "cen_fault_work",
        "cen_transport_wake_locked", "cen_transport_sleep_locked",
        "cen_transport_sleep_unwind_locked",
        "cen_hci_open", "cen_hci_close", "cen_hci_reset",
        "cen_suspend", "cen_resume"))
    # The probe's start: nothing after the enabling is needed here.
    probe, enable, _ = function(source, "cen_probe").partition(
        "\tret = pcim_enable_device(pdev);\n\tif (ret)\n\t\treturn ret;\n")
    assert enable, "cen_probe() enables its function in another way"
    helpers += "\n" + probe + enable + "\t(void)id;\n\t(void)hdev;\n\treturn 0;\n}\n"
    # Root can read the status file behind a given-up port, too.
    assert "readl(" not in function(source, "cen_status_show"), "debugfs reads the chip"
    with tempfile.TemporaryDirectory(prefix="centauri-bt-pm-test-") as tmp:
        out = args.out or Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        compiler = shlex.split(os.environ.get("CC", "cc"))

        def run(name, body, flags=()):
            c, exe = out / (name + ".c"), out / name
            c.write_text(STUBS + body + TESTS)
            subprocess.run(
                compiler + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O0"]
                + list(flags) + [str(c), "-o", str(exe)],
                check=True,
            )
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            (out / (name + ".log")).write_text(result.stdout + result.stderr)
            return result

        result = run("production", helpers)
        if result.returncode:
            raise SystemExit(result.stdout + result.stderr)
        print(result.stdout, end="")

        if args.negative_controls:
            controls = {
                "resume-keeps-poll-backoff": (
                    "\t\tWRITE_ONCE(bt->transport_paused, false);\n\t\tbt->idle_polls = 0;\n",
                    "\t\tWRITE_ONCE(bt->transport_paused, false);\n",
                    "bt.poll.delay == 0 && bt.idle_polls == 0",
                ),
                "early-return-before-unpause": (
                    "\t\t\tWRITE_ONCE(bt->transport_paused, false);\n"
                    "\t\t\tbt->running = false;\n"
                    "\t\t\tif (exec != 2)\n"
                    "\t\t\t\tcen_queue_fault_locked(bt);\n"
                    "\t\t\tmutex_unlock(&bt->lock);\n"
                    "\t\t\treturn ret;",
                    "\t\t\tmutex_unlock(&bt->lock);\n"
                    "\t\t\treturn ret;",
                    "!bt.transport_sleep_sent && !bt.transport_paused",
                ),
                "missing-resume-fault-queue": (
                    "\t\t\tbt->running = false;\n"
                    "\t\t\tif (exec != 2)\n"
                    "\t\t\t\tcen_queue_fault_locked(bt);",
                    "\t\t\tbt->running = false;\n"
                    "\t\t\t(void)exec;",
                    "!bt.running && bt.faulted",
                ),
                "fault-work-drops-on-pause": (
                    "\tif (READ_ONCE(bt->transport_paused)) {\n"
                    "\t\tqueue_delayed_work(system_freezable_wq, &bt->fault_work, 2 * HZ);\n"
                    "\t\tmutex_unlock(&bt->lock);\n"
                    "\t\treturn;\n"
                    "\t}",
                    "\tif (READ_ONCE(bt->transport_paused)) {\n"
                    "\t\tmutex_unlock(&bt->lock);\n"
                    "\t\treturn;\n"
                    "\t}",
                    "fault_queue_calls == 1 && bt.fault_work.queued == 1",
                ),
                "close-missing-idle-sleep": (
                    "\t\tret = cen_transport_sleep_locked(bt);\n"
                    "\t\tif (ret) {\n"
                    "\t\t\tdev_warn(&bt->pdev->dev,\n"
                    "\t\t\t\t \"Beta idle host sleep failed: %d (exec=%u ipc=%u)\\n\",\n"
                    "\t\t\t\t ret, readl(bt->bar + 0x18), readl(bt->bar));\n"
                    "\t\t\tcen_transport_sleep_unwind_locked(bt);\n"
                    "\t\t}",
                    "\t\t(void)ret;",
                    "bt.transport_sleep_sent && sleep_status_val == 3",
                ),
                "open-missing-wake": (
                    "\tif (!READ_ONCE(bt->transport_paused)) {\n"
                    "\t\tret = cen_transport_wake_locked(bt);",
                    "\tif (!READ_ONCE(bt->transport_paused)) {\n"
                    "\t\tret = 0;",
                    "bt.running && !bt.transport_sleep_sent && sleep_status_val == 0",
                ),
                "resume-closed-misses-fw-stop": (
                    "\t\t\tif (!bt->faulted && exec != 2) {\n"
                    "\t\t\t\tdev_err(dev,\n"
                    "\t\t\t\t\t\"Beta stopped during sleep (exec=%u ipc=%u)\\n\",\n"
                    "\t\t\t\t\texec, ipc);\n"
                    "\t\t\t\tbt->transport_sleep_sent = false;\n"
                    "\t\t\t\tWRITE_ONCE(bt->transport_paused, false);\n"
                    "\t\t\t\tcen_queue_fault_locked(bt);\n"
                    "\t\t\t\tmutex_unlock(&bt->lock);\n"
                    "\t\t\t\treturn -EIO;\n"
                    "\t\t\t}",
                    "\t\t\t(void)ipc;",
                    "cen_resume(&pdev.dev) == -EIO",
                ),
                "sleep-reads-given-up-port": (
                    "cen_state(bt, 0x18) != 2 || cen_state(bt, 0) != 2)",
                    "readl(bt->bar + 0x18) != 2 || readl(bt->bar) != 2)",
                    "!port_given_up",
                ),
                "sleep-debug-line-reads-given-up-port": (
                    "\t\tcen_state(bt, 0x18), cen_state(bt, 0), bt->sleep_msi.saved);",
                    "\t\treadl(bt->bar + 0x18), readl(bt->bar), bt->sleep_msi.saved);",
                    "!port_given_up",
                ),
                "timeout-report-reads-given-up-port": (
                    "\t\texec = cen_state(bt, 0x18);\n\t\tipc = cen_state(bt, 0);\n",
                    "\t\texec = readl(bt->bar + 0x18);\n\t\tipc = readl(bt->bar);\n",
                    "!port_given_up",
                ),
                "open-polls-given-up-port": (
                    "bt->faulted || pci_dev_is_disconnected(bt->pdev)) {",
                    "bt->faulted) {",
                    "cen_hci_open(&hdev) == -ENETDOWN",
                ),
                "probe-enables-behind-given-up-port": (
                    "\tif (pci_dev_is_disconnected(pdev))\n\t\treturn -ENODEV;\n",
                    "",
                    "cen_probe(&pdev, NULL) == -ENODEV",
                ),
                "resume-closed-misses-resleep": (
                    "\t\t\t} else if (!bt->faulted && bt->transport_sleep_sent &&\n"
                    "\t\t\t\t   cen_sleep_status(bt) != 3) {",
                    "\t\t\t} else if (false) {",
                    "!bt.transport_paused && bt.transport_sleep_sent && sleep_status_val == 3",
                ),
            }
            for name, (old, new, expected_assert) in controls.items():
                assert helpers.count(old) == 1, name
                result = run(name, helpers.replace(old, new),
                             flags=("-Wno-unused-function",))
                assert (
                    result.returncode == -signal.SIGABRT
                    and "Assertion" in result.stderr
                    and expected_assert in result.stderr
                ), (name, result.returncode, result.stderr)
                print(f"Runtime negative control: {name}: PASS")


if __name__ == "__main__":
    main()
