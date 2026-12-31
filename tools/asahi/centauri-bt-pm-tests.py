#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for btcentauri sleep/resume fault recovery.

Compiles the actual cen_queue_fault_locked(), cen_fault_work(), cen_hci_open(),
cen_hci_reset(), cen_suspend(), cen_resume(), and cen_restore() helpers from
drivers/bluetooth/btcentauri.c with lightweight kernel stubs and verifies
recovery when Beta's firmware leaves execution state 2 across system sleep or
while paused, that a cold hibernation restore stops the transport, and that the
registers of an absent function are left alone.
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
#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define dev_err(dev, fmt, ...) do { (void)(dev); if (0) printf(fmt, ##__VA_ARGS__); } while (0)
#define bt_dev_err(hdev, fmt, ...) do { (void)(hdev); if (0) printf(fmt, ##__VA_ARGS__); } while (0)
#define dev_dbg(dev, fmt, ...) do { (void)(dev); if (0) printf(fmt, ##__VA_ARGS__); } while (0)

struct device { int dummy; };
struct pci_dev {
	struct device dev;
	void *drvdata;
	u16 vendor;
	bool msi_enabled;
};
struct hci_dev { void *drvdata; };
struct work_struct { int queued; };
struct delayed_work { struct work_struct work; unsigned long delay; int queued; };

struct cen_sleep_msi {
	int cap;
	u16 flags, data;
	u32 lo, hi;
	bool saved;
};

struct cen_bt {
	struct pci_dev *pdev;
	struct hci_dev *hdev;
	void *bar;
	int lock;
	struct delayed_work poll;
	struct delayed_work fault_work;
	bool ipc_requested, running, removing, faulted;
	bool transport_paused, transport_sleep_sent, cold_restored, absent;
	bool hrb_status_pending;
	u16 hrb_sync_pending_wire, hrb_sync_pending_orig;
	u16 tx_head, rx_head;
	void *arena;
	bool deep_d3;
	u32 saved_memswap[3];
	unsigned int idle_polls;
	struct cen_sleep_msi sleep_msi;
};

/* Distinct, so that work put on the wrong queue is noticed. */
enum { system_power_efficient_wq = 1, system_freezable_wq };

static struct cen_bt *active;
static unsigned int bar_exec, bar_ipc;
static bool suspend_via_fw;
static u32 pci_vendor_id_val;
static int transport_sleep_ret, transport_wake_ret;
static int transport_sleep_calls, transport_wake_calls;
static int pci_save_ret;
static bool restored_cold;
static int hci_reset_calls, beta_fault_calls;
static int poll_cancel_calls, poll_mod_calls, fault_queue_calls;

static void mutex_lock(int *m) { (void)m; }
static void mutex_unlock(int *m) { (void)m; }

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

static int bar_reads;

static unsigned int cen_mock_readl(void *addr)
{
	bar_reads++;
	return (char *)addr - (char *)active->bar == 0x18 ? bar_exec : bar_ipc;
}
#define readl cen_mock_readl

static u16 cen_tail(struct cen_bt *bt, u16 ring) { (void)bt; return ring; }

static void cancel_delayed_work_sync(struct delayed_work *dw)
{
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

static int cen_transport_state(struct cen_bt *bt, bool asleep)
{
	(void)bt;
	if (asleep) {
		transport_sleep_calls++;
		return transport_sleep_ret;
	}
	transport_wake_calls++;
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
static bool pm_hibernate_restored_cold(void) { return restored_cold; }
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
	bt->ipc_requested = true;
	bt->running = true;
	bar_exec = 2;
	bar_ipc = 2;
	suspend_via_fw = false;
	pci_vendor_id_val = 0x1903106b;
	pdev->vendor = 0x106b;
	transport_sleep_ret = 0;
	transport_wake_ret = 0;
	transport_sleep_calls = 0;
	transport_wake_calls = 0;
	pci_save_ret = 0;
	restored_cold = false;
	hci_reset_calls = 0;
	beta_fault_calls = 0;
	poll_cancel_calls = 0;
	poll_mod_calls = 0;
	fault_queue_calls = 0;
	restore_pci_calls = 0;
	bar_reads = 0;
}

int main(void)
{
	struct cen_bt bt;
	struct pci_dev pdev;
	struct hci_dev hdev;
	char bar[0x100];

	/* 1. Healthy sleep and wake resumes polling at once, without the idle
	 * back-off from before the sleep and without faulting.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	bt.idle_polls = 100;
	assert(cen_suspend(&pdev.dev) == 0);
	assert(bt.transport_sleep_sent && bt.transport_paused);
	assert(cen_resume(&pdev.dev) == 0);
	assert(!bt.transport_sleep_sent && !bt.transport_paused);
	assert(bt.running && !bt.faulted && fault_queue_calls == 0);
	assert(poll_mod_calls == 1 && bt.poll.queued == 1);
	assert(bt.poll.delay == 0 && bt.idle_polls == 0);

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

	/* 7. A cold hibernation restore leaves no firmware to answer: the
	 * transport stops, so cen_hci_send() refuses commands, and it cannot be
	 * opened again. The dead chip is not touched and no fault is reported.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	assert(cen_suspend(&pdev.dev) == 0);
	restored_cold = true;
	bar_exec = 0xffffffff;
	bar_ipc = 0xffffffff;
	assert(cen_restore(&pdev.dev) == 0);
	assert(bt.cold_restored && bt.transport_paused);
	assert(!bt.running);
	assert(cen_hci_open(&hdev) == -ENETDOWN);
	assert(!bt.transport_sleep_sent && transport_wake_calls == 0);
	assert(!bt.faulted && fault_queue_calls == 0 && poll_mod_calls == 0);

	/* Another sleep before the N1 was booted again: function 2 is still
	 * missing, so its BAR is not read and the transport stays paused.
	 */
	bar_reads = 0;
	assert(cen_suspend(&pdev.dev) == 0);
	assert(cen_resume(&pdev.dev) == 0);
	assert(bar_reads == 0);
	assert(bt.transport_paused && transport_wake_calls == 0);
	assert(!bt.faulted && fault_queue_calls == 0 && poll_mod_calls == 0);

	/* 8. A restore that kept the firmware running resumes as after a sleep. */
	reset_env(&bt, &pdev, &hdev, bar);
	assert(cen_suspend(&pdev.dev) == 0);
	assert(cen_restore(&pdev.dev) == 0);
	assert(!bt.cold_restored && !bt.transport_paused && bt.running);
	assert(transport_wake_calls == 1 && poll_mod_calls == 1);
	assert(cen_hci_open(&hdev) == 0);

	/* 9. Firmware deep sleep: healthy suspend/resume saves memswap, marks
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

	/* 10. Firmware deep sleep with absent endpoint (PCI_VENDOR_ID == ~0U)
	 * on wake queues fault recovery.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	suspend_via_fw = true;
	assert(cen_suspend(&pdev.dev) == 0);
	assert(bt.deep_d3 && bt.transport_sleep_sent && bt.transport_paused);
	pci_vendor_id_val = ~0U;
	bar_reads = 0;
	assert(cen_resume(&pdev.dev) == 0);
	assert(!bt.deep_d3 && !bt.transport_sleep_sent && !bt.transport_paused);
	assert(!bt.running && bt.faulted && fault_queue_calls == 1);

	/* A command timeout and another sleep leave the missing function alone,
	 * and the request for an N1 restart is still made after them.
	 */
	cen_hci_reset(&hdev);
	assert(cen_suspend(&pdev.dev) == 0);
	assert(cen_resume(&pdev.dev) == 0);
	assert(bar_reads == 0 && transport_wake_calls == 0);
	cen_fault_work(&bt.fault_work.work);
	assert(hci_reset_calls == 1 && beta_fault_calls == 1);

	/* 11. The same with Bluetooth turned off: turning it on must not poll the
	 * missing function, so the N1 restart is requested here as well.
	 */
	reset_env(&bt, &pdev, &hdev, bar);
	bt.running = false;
	assert(cen_suspend(&pdev.dev) == 0);
	pci_vendor_id_val = ~0U;
	assert(cen_resume(&pdev.dev) == 0);
	assert(cen_hci_open(&hdev) == -ENETDOWN);
	assert(!bt.running && poll_mod_calls == 0);
	assert(bt.faulted && fault_queue_calls == 1);

	/* 12. A command timeout with the firmware there reports its state. */
	reset_env(&bt, &pdev, &hdev, bar);
	cen_hci_reset(&hdev);
	assert(bar_reads == 2 && poll_mod_calls == 1);

	printf("centauri-bt-pm-tests: PASS (12 cases)\n");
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
    # before cen_fault_work/cen_resume.
    helpers = "\n".join(function(source, name) for name in (
        "cen_queue_fault_locked", "cen_fault_work", "cen_hci_open",
        "cen_hci_reset", "cen_suspend", "cen_resume", "cen_restore"))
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
                    "\tif (bt->running) {\n\t\tbt->idle_polls = 0;\n",
                    "\tif (bt->running) {\n",
                    "bt.poll.delay == 0 && bt.idle_polls == 0",
                ),
                "early-return-before-unpause": (
                    "\t\tif (ret) {\n"
                    "\t\t\tu32 exec = readl(bt->bar + 0x18);\n"
                    "\t\t\tu32 ipc = readl(bt->bar);\n\n"
                    "\t\t\tdev_err(dev, \"Beta wake failed (ret=%d exec=%u ipc=%u)\\n\",\n"
                    "\t\t\t\tret, exec, ipc);\n"
                    "\t\t\tmutex_lock(&bt->lock);\n"
                    "\t\t\tWRITE_ONCE(bt->transport_paused, false);\n"
                    "\t\t\tbt->running = false;\n"
                    "\t\t\tif (exec != 2)\n"
                    "\t\t\t\tcen_queue_fault_locked(bt);\n"
                    "\t\t\tmutex_unlock(&bt->lock);\n"
                    "\t\t\treturn ret;\n"
                    "\t\t}",
                    "\t\tif (ret)\n\t\t\treturn ret;",
                    "!bt.transport_sleep_sent && !bt.transport_paused",
                ),
                "missing-resume-fault-queue": (
                    "\t\t\tif (exec != 2)\n\t\t\t\tcen_queue_fault_locked(bt);",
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
                "cold-restore-keeps-running": (
                    "\tbt->transport_sleep_sent = false;\n"
                    "\tbt->running = false;\n",
                    "\tbt->transport_sleep_sent = false;\n",
                    "!bt.running",
                ),
                "cold-restore-allows-open": (
                    "bt->faulted || bt->absent",
                    "bt->faulted",
                    "cen_hci_open(&hdev) == -ENETDOWN",
                ),
                "sleep-after-cold-restore-reads-bar": (
                    "\tif (bt->absent) {\n"
                    "\t\tdevice_set_awake_path(dev);\n",
                    "\tif (0) {\n"
                    "\t\tdevice_set_awake_path(dev);\n",
                    "bar_reads == 0",
                ),
                "sleep-after-cold-restore-unpauses": (
                    "\tif (bt->absent)\n\t\treturn 0;\n"
                    "\tif (pci_read_config_dword(",
                    "\tif (pci_read_config_dword(",
                    "bt.transport_paused && transport_wake_calls == 0",
                ),
                "timeout-reads-absent-bar": (
                    "!paused && !bt->absent && bt->bar",
                    "!paused && bt->bar",
                    "bar_reads == 0 && transport_wake_calls == 0",
                ),
                "sleep-while-absent-pauses": (
                    "\tif (bt->absent) {\n"
                    "\t\tdevice_set_awake_path(dev);\n",
                    "\tif (bt->absent) {\n"
                    "\t\tWRITE_ONCE(bt->transport_paused, true);\n"
                    "\t\tdevice_set_awake_path(dev);\n",
                    "hci_reset_calls == 1 && beta_fault_calls == 1",
                ),
                "absent-while-off-is-forgotten": (
                    "\t\tWRITE_ONCE(bt->transport_paused, false);\n"
                    "\t\tcen_queue_fault_locked(bt);\n",
                    "\t\tWRITE_ONCE(bt->transport_paused, false);\n"
                    "\t\tif (bt->running)\n"
                    "\t\t\tcen_queue_fault_locked(bt);\n",
                    "bt.faulted && fault_queue_calls == 1",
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
