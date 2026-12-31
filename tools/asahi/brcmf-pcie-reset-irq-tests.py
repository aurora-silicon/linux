#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Exercise brcmfmac PCIe reset ordering and firmware ownership during IRQ setup."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PCIE = ROOT / 'drivers/net/wireless/broadcom/brcm80211/brcmfmac/pcie.c'
PCIE_H = ROOT / 'drivers/net/wireless/broadcom/brcm80211/brcmfmac/pcie.h'


def function(source, name):
    match = re.search(
        r'^(?:static\s+)?(?:inline\s+)?(?:void|int|bool|u32)\s+' + name + r'\([^;]*?\)\s*\{',
        source,
        re.M,
    )
    if not match:
        raise ValueError('Missing function ' + name)
    end = source.index('{', match.start()) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end] + '\n'


PREFIX = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define HZ 100
#define time_after(a, b) ((long)((b) - (a)) < 0)
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
#define smp_store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define wake_up_all(w) ((void)(w))
#define brcmf_dbg(...) ((void)0)
#define brcmf_err(...) ((void)0)
#define pci_err(...) ((void)0)
#define dev_err(...) ((void)0)
typedef int spinlock_t;
#define spin_lock_irqsave(l, f) do { (void)(l); (f) = 0; } while (0)
#define spin_unlock_irqrestore(l, f) do { (void)(l); (void)(f); } while (0)
static unsigned long jiffies = 1000;

struct completion {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	bool done;
};

static void init_completion(struct completion *c)
{
	pthread_mutex_init(&c->lock, NULL);
	pthread_cond_init(&c->cond, NULL);
	c->done = false;
}

static void reinit_completion(struct completion *c)
{
	pthread_mutex_lock(&c->lock);
	c->done = false;
	pthread_mutex_unlock(&c->lock);
}

static void complete_all(struct completion *c)
{
	pthread_mutex_lock(&c->lock);
	c->done = true;
	pthread_cond_broadcast(&c->cond);
	pthread_mutex_unlock(&c->lock);
}

static void wait_for_completion(struct completion *c)
{
	pthread_mutex_lock(&c->lock);
	while (!c->done)
		pthread_cond_wait(&c->cond, &c->lock);
	pthread_mutex_unlock(&c->lock);
}

static bool completion_done(struct completion *c)
{
	bool d;

	pthread_mutex_lock(&c->lock);
	d = c->done;
	pthread_mutex_unlock(&c->lock);
	return d;
}

#define BRCMF_PCIE_REG_LINK_STATUS_CTRL 0xbc
#define BRCMF_PCIE_CFGREG_STATUS_CMD 0x04
#define BRCMF_PCIE_CFGREG_PM_CSR 0x4c
#define BRCMF_PCIE_CFGREG_MSI_CAP 0x58
#define BRCMF_PCIE_CFGREG_MSI_ADDR_L 0x5c
#define BRCMF_PCIE_CFGREG_MSI_ADDR_H 0x60
#define BRCMF_PCIE_CFGREG_MSI_DATA 0x64
#define BRCMF_PCIE_CFGREG_LINK_STATUS_CTRL2 0xdc
#define BRCMF_PCIE_CFGREG_RBAR_CTRL 0x228
#define BRCMF_PCIE_CFGREG_PML1_SUB_CTRL1 0x248
#define BRCMF_PCIE_CFGREG_REG_BAR2_CONFIG 0x4e0
#define BRCMF_PCIE_CFGREG_REG_BAR3_CONFIG 0x4f4
#define BRCMF_PCIE_LINK_STATUS_CTRL_ASPM_ENAB 3
#define BRCMF_PCIE_PCIE2REG_CONFIGADDR 0x120
#define BRCMF_PCIE_PCIE2REG_CONFIGDATA 0x124
#define BCMA_CORE_PCIE2 0x83c
#define BCMA_CORE_CHIPCOMMON 0x800
#define CC_WD_SSRESET_PCIE_F0_EN (1U << 28)
#define CC_WD_SSRESET_PCIE_ALL_FN_EN (1U << 29)
#define CC_WD_ENABLE_MASK 0x70000000U
#define CC_WD_COUNTER_MASK 0x0fffffffU
#define PCIE_LINK_STATE_L1 1
#define BRCMF_PCIE_L1_HOLD_UNASSOC 2
#define BRCMF_PCIE_L1_HOLD_ALL 3

enum brcmf_bus_state { BRCMF_BUS_DOWN, BRCMF_BUS_UP };
enum brcmf_pcie_state { BRCMFMAC_PCIE_STATE_DOWN, BRCMFMAC_PCIE_STATE_UP };

struct mutex { int held; };
struct work_struct { int dummy; };
struct device { void *drvdata; };
struct pci_dev {
	struct device dev;
	int irq;
	bool msi_enabled;
	bool state_saved;
};
struct brcmf_core { u32 id; u32 rev; };
struct brcmf_chip { struct brcmf_core cc; struct brcmf_core pcie2; };
struct brcmf_pcie_reginfo { u32 mailboxint; u32 mailboxmask; };
#define BRCMF_NROF_COMMON_MSGRINGS 5
struct brcmf_commonring { int dummy; };
struct ring { struct brcmf_commonring commonring; };
struct firmware { const u8 *data; u32 size; };
struct brcmf_pcie_recovery_budget { u32 count; unsigned long window; };
struct brcmf_pciedev_info {
	bool fw_dead;
	struct {
		struct ring *commonrings[BRCMF_NROF_COMMON_MSGRINGS], *flowrings;
		u32 rx_dataoffset, max_rxbufpost, max_flowrings;
		struct { u32 base_addr; } console;
	} shared;
	enum brcmf_pcie_state state;
	struct pci_dev *pdev;
	struct brcmf_chip *ci;
	const struct brcmf_pcie_reginfo *reginfo;
	bool irq_allocated;
	bool irq_ready;
	bool in_irq;
	bool wakeup_created;
	bool wakeup_capable;
	bool wowl_irq;
	bool wowl_deep_hot;
	bool reset_wanted;
	bool setup_complete;
	bool setup_failed;
	bool unbinding;
	bool skip_reset_vector;
	int setup_wait;
	struct completion fw_done;
	struct work_struct l1_hold_work;
	bool link_active;
	const struct firmware *clm_fw;
	const struct firmware *txcap_fw;
	void *settings;
	spinlock_t recovery_lock;
	struct brcmf_pcie_recovery_budget crash_budget;
};
struct brcmf_pciedev { struct brcmf_pciedev_info *devinfo; };
struct brcmf_msgbuf {
	struct brcmf_commonring *commonrings[BRCMF_NROF_COMMON_MSGRINGS], **flowrings;
	u32 rx_dataoffset, max_rxbufpost, max_flowrings;
};
struct brcmf_pub { struct mutex proto_block; };
struct brcmf_bus {
	struct brcmf_pub *drvr;
	struct brcmf_msgbuf *msgbuf;
	bool wowl_s2idle_only;
	bool setup_running;
	bool removing;
	struct { struct brcmf_pciedev *pcie; } bus_priv;
};
struct brcmf_fw_request {
	struct {
		const struct firmware *binary;
		struct { void *data; u32 len; } nv_data;
	} items[5];
};

enum ev_kind {
	EV_FREE_IRQ,
	EV_DISABLE_MSI,
	EV_WD_WRITE,
	EV_SET_PASSIVE,
	EV_SRPWR_RELEASE,
	EV_PCI_SAVE,
	EV_PCI_RESTORE,
	EV_DETACH,
	EV_FREE,
	EV_FW_REQ,
};

struct event {
	enum ev_kind kind;
	bool msi_enabled;
	bool detached;
};

static struct event log_ev[64];
static unsigned log_n;
static bool detached_state;
static bool reset_work_cancelled;
static bool pci_lsc_written;
static bool link_down;
static unsigned int chip_accesses;
static u32 cc_watchdog;
static u32 cc_intstatus;

static void record(enum ev_kind k, struct pci_dev *pdev)
{
	assert(log_n < ARRAY_SIZE(log_ev));
	log_ev[log_n].kind = k;
	log_ev[log_n].msi_enabled = pdev ? pdev->msi_enabled : false;
	log_ev[log_n].detached = detached_state;
	log_n++;
}

static struct brcmf_bus *dev_get_drvdata(struct device *d) { return d->drvdata; }
static void dev_set_drvdata(struct device *d, void *p) { d->drvdata = p; }
static void mutex_lock(struct mutex *m) { m->held++; }
static void mutex_unlock(struct mutex *m) { m->held--; }
static void msleep(unsigned ms) { (void)ms; }
static bool real_kfree;
static void kfree(const void *p) { if (real_kfree) free((void *)p); }
static int dev_refs;
static struct device *get_device(struct device *d) { dev_refs++; return d; }
static void put_device(struct device *d) { (void)d; assert(dev_refs > 0); dev_refs--; }
static bool apple_radio_sleep_owned(struct device *d) { (void)d; return false; }
static bool pci_present = true;
static bool pci_device_is_present(struct pci_dev *pdev) { (void)pdev; return pci_present && !link_down; }
static unsigned int retry_resets;

static void brcmf_pcie_bus_console_read(struct brcmf_pciedev_info *d, bool e) { (void)d; (void)e; }
static void brcmf_pcie_fwcon_timer(struct brcmf_pciedev_info *d, bool a) { (void)d; (void)a; }
static bool pci_channel_offline(struct pci_dev *p) { (void)p; return false; }
static void brcmf_pcie_intr_disable(struct brcmf_pciedev_info *d) { d->irq_ready = false; chip_accesses++; }
static void brcmf_pcie_disable_irq_wake(struct brcmf_pciedev_info *d) { (void)d; }
static void synchronize_irq(int irq) { (void)irq; }
static void device_wakeup_disable(struct device *d) { (void)d; }
static void device_set_wakeup_capable(struct device *d, bool c) { (void)d; (void)c; }
static void brcmf_bus_change_state(struct brcmf_bus *b, enum brcmf_bus_state s) { (void)b; (void)s; }
static void brcmf_bus_cancel_reset_work(struct brcmf_bus *b) { b->removing = true; reset_work_cancelled = true; }
static void brcmf_bus_setup_begin(struct brcmf_bus *b) { b->setup_running = true; }
static void brcmf_bus_setup_end(struct brcmf_bus *b) { b->setup_running = false; }
static void brcmf_bus_schedule_reset(struct brcmf_bus *b) { assert(!b->setup_running); }
static bool brcmf_bus_retry_reset(struct brcmf_bus *b)
{
	if (!b->drvr || b->removing)
		return false;
	b->setup_running = false;
	retry_resets++;
	return true;
}
static bool cancel_work_sync(struct work_struct *w) { (void)w; return false; }
static int brcmf_pcie_l1_hold_update(struct brcmf_pciedev_info *d, unsigned int m, bool h) { (void)d; (void)m; (void)h; return 0; }
static void brcmf_pcie_release_scratchbuffers(struct brcmf_pciedev_info *d) { (void)d; }
static void brcmf_pcie_release_ringbuffers(struct brcmf_pciedev_info *d) { (void)d; }
static void brcmf_pcie_release_resource(struct brcmf_pciedev_info *d) { (void)d; }
static const struct firmware code, sig, clm, txcap;
static u8 nvram;
static unsigned int code_puts, sig_puts, nvram_puts, clm_puts, txcap_puts, crashes, unbinds;
static int ram_error, irq_error, dl_error;

static void release_firmware(const struct firmware *fw)
{
	if (fw == &code)
		code_puts++;
	else if (fw == &sig)
		sig_puts++;
	else if (fw == &clm)
		clm_puts++;
	else if (fw == &txcap)
		txcap_puts++;
	else
		assert(!fw);
}

static void brcmf_fw_nvram_free(void *data)
{
	if (data) {
		assert(data == &nvram);
		nvram_puts++;
	}
}
static bool race_mode;
static _Atomic bool race_in_download;
static _Atomic bool race_allow_exit;
static _Atomic bool race_download_done;

static void brcmf_chip_detach(struct brcmf_chip *ci)
{
	assert(!race_mode || atomic_load(&race_download_done));
	if (real_kfree)
		free(ci);
}
static void brcmf_chip_set_passive(struct brcmf_chip *ci) { (void)ci; record(EV_SET_PASSIVE, NULL); }
static void brcmf_chip_srpwr_release(struct brcmf_chip *ci) { if (ci) record(EV_SRPWR_RELEASE, NULL); }
static void brcmf_release_module_param(void *s) { (void)s; }
static void brcmf_pcie_select_core(struct brcmf_pciedev_info *d, u32 id) { (void)d; (void)id; }
static u32 brcmf_pcie_read_pcie32(struct brcmf_pciedev_info *d, u32 r) { (void)d; (void)r; chip_accesses++; return 0; }
static void brcmf_pcie_write_pcie32(struct brcmf_pciedev_info *d, u32 r, u32 v) { (void)d; (void)r; (void)v; chip_accesses++; }
static struct brcmf_core *brcmf_chip_get_chipcommon(struct brcmf_chip *ci) { return &ci->cc; }
static struct brcmf_core *brcmf_chip_get_core(struct brcmf_chip *ci, u32 id) { (void)id; return &ci->pcie2; }
static int pci_read_config_dword(struct pci_dev *p, int w, u32 *v) { (void)p; (void)w; *v = 2; return 0; }
static int pci_write_config_dword(struct pci_dev *p, int w, u32 v) { (void)p; (void)w; (void)v; pci_lsc_written = true; return 0; }

static void free_irq(int irq, void *dev_id)
{
	struct brcmf_pciedev_info *d = dev_id;
	(void)irq;
	record(EV_FREE_IRQ, d->pdev);
}

static void pci_disable_msi(struct pci_dev *pdev)
{
	pdev->msi_enabled = false;
	record(EV_DISABLE_MSI, pdev);
}

static int pci_save_state(struct pci_dev *pdev)
{
	pdev->state_saved = true;
	record(EV_PCI_SAVE, pdev);
	return 0;
}

static void pci_restore_state(struct pci_dev *pdev)
{
	pdev->state_saved = false;
	record(EV_PCI_RESTORE, pdev);
}

#define READCC32(d, reg) ((void)(d), cc_##reg)
#define WRITECC32(d, reg, val) do { \
	cc_##reg = (val); \
	if (strcmp(#reg, "watchdog") == 0) \
		record(EV_WD_WRITE, (d)->pdev); \
} while (0)

static void brcmf_detach(struct device *dev)
{
	struct brcmf_bus *bus = dev_get_drvdata(dev);
	assert(!race_mode || atomic_load(&race_download_done));
	detached_state = true;
	record(EV_DETACH, bus ? bus->bus_priv.pcie->devinfo->pdev : NULL);
}

static void brcmf_free(struct device *dev)
{
	struct brcmf_bus *bus = dev_get_drvdata(dev);
	record(EV_FREE, bus ? bus->bus_priv.pcie->devinfo->pdev : NULL);
}

static struct brcmf_fw_request fw_req_stub;
static struct brcmf_fw_request *brcmf_pcie_prepare_fw_request(struct brcmf_pciedev_info *d)
{
	(void)d;
	return &fw_req_stub;
}

#define brcmf_pcie_attach(d) ((void)(d))
#define brcmf_chip_get_raminfo(ci) ram_error
#define brcmf_pcie_adjust_ramsize(d, data, size) ((void)(d))
#define brcmf_pcie_request_irq(d) irq_error
#define brcmf_fw_crashed(dev) (crashes++)
static bool unbind_saw_fw_done;
static void device_release_driver(struct device *dev)
{
	struct brcmf_bus *bus = dev_get_drvdata(dev);
	struct brcmf_pciedev_info *info = bus ? bus->bus_priv.pcie->devinfo : NULL;

	unbinds++;
	if (info)
		unbind_saw_fw_done = completion_done(&info->fw_done);
}
#define brcmf_pcie_init_ringbuffers(d) (abort(), 0)
#define brcmf_pcie_init_scratchbuffers(d) (abort(), 0)
#define kzalloc_objs(obj, count) calloc(count, sizeof(obj))
#define init_waitqueue_head(q) ((void)0)
#define brcmf_attach(dev) (abort(), 0)

/* Download consumes all three inputs even if firmware boot times out. */
static int brcmf_pcie_download_fw_nvram(struct brcmf_pciedev_info *d,
					const struct firmware *fw,
					const struct firmware *signature,
					void *data, u32 len)
{
	(void)len;
	assert(!ram_error && !irq_error && !code_puts && !sig_puts && !nvram_puts);
	release_firmware(fw);
	release_firmware(signature);
	brcmf_fw_nvram_free(data);
	if (race_mode) {
		atomic_store(&race_in_download, true);
		/* Keep reading d->ci while brcmf_pcie_remove() runs concurrently. */
		for (int i = 0; i < 200; i++) {
			volatile u32 rev = d->ci->cc.rev;
			(void)rev;
			if (atomic_load(&race_allow_exit))
				break;
			usleep(1000);
		}
		assert(d->ci->cc.rev == 68);
		atomic_store(&race_download_done, true);
	}
	return dl_error;
}

static int brcmf_fw_get_firmwares(struct device *d, struct brcmf_fw_request *f,
				  void (*cb)(struct device *, int, struct brcmf_fw_request *))
{
	struct brcmf_bus *bus = dev_get_drvdata(d);
	(void)f; (void)cb;
	record(EV_FW_REQ, bus ? bus->bus_priv.pcie->devinfo->pdev : NULL);
	return 0;
}
'''

TESTS = r'''
static int find_event(enum ev_kind k)
{
	for (unsigned i = 0; i < log_n; i++)
		if (log_ev[i].kind == k)
			return (int)i;
	return -1;
}

static int find_last_event(enum ev_kind k)
{
	for (int i = (int)log_n - 1; i >= 0; i--)
		if (log_ev[i].kind == k)
			return i;
	return -1;
}

static void reset_log(void)
{
	log_n = 0;
	detached_state = false;
	reset_work_cancelled = false;
	pci_lsc_written = false;
	cc_watchdog = 0;
	cc_intstatus = 0;
}

static void check_remove(u32 cc_rev, bool has_ci)
{
	struct brcmf_pcie_reginfo reginfo = { .mailboxint = 0x10, .mailboxmask = 0x14 };
	struct brcmf_chip chip = { .cc = { BCMA_CORE_CHIPCOMMON, cc_rev },
				   .pcie2 = { BCMA_CORE_PCIE2, 66 } };
	struct pci_dev pdev = { .irq = 42, .msi_enabled = true };
	struct brcmf_pub drvr = { 0 };
	struct brcmf_msgbuf msgbuf = { 0 };
	struct brcmf_pciedev_info devinfo = {
		.state = BRCMFMAC_PCIE_STATE_UP,
		.pdev = &pdev,
		.ci = has_ci ? &chip : NULL,
		.reginfo = &reginfo,
		.irq_allocated = true,
		.irq_ready = true,
	};
	struct brcmf_pciedev buspub = { .devinfo = &devinfo };
	struct brcmf_bus bus = {
		.drvr = &drvr,
		.msgbuf = &msgbuf,
		.bus_priv = { .pcie = &buspub },
	};

	reset_log();
	chip_accesses = 0;
	init_completion(&devinfo.fw_done);
	complete_all(&devinfo.fw_done);
	pdev.dev.drvdata = &bus;
	brcmf_pcie_remove(&pdev);
	/* A restore without a link removes the device after ci is gone. */
	assert(!devinfo.irq_ready);
	assert(!link_down == !!chip_accesses);

	assert(reset_work_cancelled);
	assert(!devinfo.irq_allocated);
	assert(!pdev.msi_enabled);

	int idx_msi = find_event(EV_DISABLE_MSI);
	int idx_detach = find_event(EV_DETACH);
	assert(idx_msi >= 0);
	assert(idx_detach >= 0);

	if (has_ci) {
		int idx_passive = find_event(EV_SET_PASSIVE);
		int idx_wd = find_event(EV_WD_WRITE);
		int idx_wd_last = find_last_event(EV_WD_WRITE);
		int idx_rel = find_event(EV_SRPWR_RELEASE);
		assert(idx_passive >= 0 && idx_wd >= 0 && idx_rel >= 0);
		assert(idx_msi < idx_passive);
		assert(idx_passive < idx_wd);
		assert(idx_wd_last < idx_rel);
		assert(idx_rel < idx_detach);
		for (unsigned i = 0; i < log_n; i++) {
			if (log_ev[i].kind == EV_WD_WRITE) {
				assert(!log_ev[i].msi_enabled);
				assert(!log_ev[i].detached);
			}
			if (log_ev[i].kind == EV_PCI_RESTORE)
				assert(!log_ev[i].msi_enabled);
		}
	} else {
		assert(find_event(EV_WD_WRITE) < 0);
		assert(find_event(EV_SET_PASSIVE) < 0);
		assert(find_event(EV_SRPWR_RELEASE) < 0);
	}
}

static void check_reset(u32 cc_rev)
{
	struct brcmf_pcie_reginfo reginfo = { .mailboxint = 0x10, .mailboxmask = 0x14 };
	struct brcmf_chip chip = { .cc = { BCMA_CORE_CHIPCOMMON, cc_rev },
				   .pcie2 = { BCMA_CORE_PCIE2, 66 } };
	struct pci_dev pdev = { .irq = 42, .msi_enabled = true };
	struct brcmf_pub drvr = { 0 };
	struct brcmf_msgbuf msgbuf = { 0 };
	struct brcmf_pciedev_info devinfo = {
		.state = BRCMFMAC_PCIE_STATE_UP,
		.pdev = &pdev,
		.ci = &chip,
		.reginfo = &reginfo,
		.irq_allocated = true,
		.shared = { .console = { .base_addr = 0x1234 } },
		.clm_fw = &clm,
		.txcap_fw = &txcap,
		.skip_reset_vector = true,
	};
	struct brcmf_pciedev buspub = { .devinfo = &devinfo };
	struct brcmf_bus bus = {
		.drvr = &drvr,
		.msgbuf = &msgbuf,
		.bus_priv = { .pcie = &buspub },
	};

	reset_log();
	init_completion(&devinfo.fw_done);
	complete_all(&devinfo.fw_done);
	clm_puts = txcap_puts = 0;
	pdev.dev.drvdata = &bus;
	assert(brcmf_pcie_reset(&pdev.dev) == 0);
	/* The firmware load it started ends the setup. */
	assert(bus.setup_running);

	assert(!devinfo.irq_allocated);
	assert(!pdev.msi_enabled);
	assert(devinfo.shared.console.base_addr == 0);
	assert(!devinfo.clm_fw && !devinfo.txcap_fw);
	assert(!devinfo.skip_reset_vector);
	assert(clm_puts == 1 && txcap_puts == 1);

	int idx_msi = find_event(EV_DISABLE_MSI);
	int idx_passive_pre = find_event(EV_SET_PASSIVE);
	int idx_wd = find_event(EV_WD_WRITE);
	int idx_wd_last = find_last_event(EV_WD_WRITE);
	int idx_passive_post = find_last_event(EV_SET_PASSIVE);
	int idx_detach = find_event(EV_DETACH);
	int idx_fw = find_event(EV_FW_REQ);

	assert(idx_msi >= 0 && idx_passive_pre >= 0 && idx_wd >= 0 &&
	       idx_passive_post >= 0 && idx_detach >= 0 && idx_fw >= 0);
	assert(idx_msi < idx_passive_pre);
	assert(idx_passive_pre < idx_wd);
	assert(idx_wd_last < idx_passive_post);
	assert(idx_passive_post < idx_detach);
	assert(idx_detach < idx_fw);

	for (unsigned i = 0; i < log_n; i++) {
		if (log_ev[i].kind == EV_WD_WRITE) {
			assert(!log_ev[i].msi_enabled);
			assert(!log_ev[i].detached);
		}
		if (log_ev[i].kind == EV_PCI_RESTORE)
			assert(!log_ev[i].msi_enabled);
	}
}

static void init_fw_req(struct brcmf_fw_request *req)
{
	memset(req, 0, sizeof(*req));
	req->items[BRCMF_PCIE_FW_CODE].binary = &code;
	req->items[BRCMF_PCIE_FW_SIG].binary = &sig;
	req->items[BRCMF_PCIE_FW_NVRAM].nv_data.data = &nvram;
	req->items[BRCMF_PCIE_FW_CLM].binary = &clm;
	req->items[BRCMF_PCIE_FW_TXCAP].binary = &txcap;
}

static void check_setup(int ram, int irq)
{
	struct pci_dev pdev = {};
	struct brcmf_pub drvr = {};
	struct brcmf_pciedev_info info = { .pdev = &pdev };
	struct brcmf_pciedev link = { .devinfo = &info };
	struct brcmf_bus bus = {
		.drvr = &drvr,
		.bus_priv.pcie = &link,
		.setup_running = true,
	};
	struct brcmf_fw_request req;

	pdev.dev.drvdata = &bus;
	init_completion(&info.fw_done);
	init_fw_req(&req);
	pci_present = true;
	ram_error = ram;
	irq_error = irq;
	dl_error = -ENODEV;
	code_puts = sig_puts = nvram_puts = crashes = unbinds = retry_resets = 0;
	unbind_saw_fw_done = false;
	dev_refs = 0;
	brcmf_pcie_setup(&pdev.dev, 0, &req);
	assert(info.setup_failed && unbinds == 1 && retry_resets == 0);
	assert(unbind_saw_fw_done && dev_refs == 0);
	/* No reset may start while the driver is unbound. */
	assert(bus.setup_running);
	assert(info.clm_fw == &clm && info.txcap_fw == &txcap);
	assert(crashes == 0);
	assert(code_puts == 1 && sig_puts == 1 && nvram_puts == 1);
}

static void check_setup_retry_budget(void)
{
	struct pci_dev pdev = {};
	struct brcmf_pub drvr = {};
	struct brcmf_pciedev_info info = { .pdev = &pdev };
	struct brcmf_pciedev link = { .devinfo = &info };
	struct brcmf_bus bus = {
		.drvr = &drvr,
		.bus_priv.pcie = &link,
		.setup_running = true,
	};
	struct brcmf_fw_request req;

	pdev.dev.drvdata = &bus;
	init_completion(&info.fw_done);
	pci_present = true;
	ram_error = 0;
	irq_error = 0;
	dl_error = -ENODEV;
	crashes = unbinds = retry_resets = 0;

	/* Retries consume the crash budget instead of unbinding on first failure. */
	for (unsigned i = 1; i <= BRCMF_PCIE_RECOVERY_MAX; i++) {
		bus.setup_running = true;
		info.setup_failed = false;
		info.reset_wanted = false;
		info.state = BRCMFMAC_PCIE_STATE_UP;
		info.irq_ready = true;
		reinit_completion(&info.fw_done);
		code_puts = sig_puts = nvram_puts = 0;
		init_fw_req(&req);
		jiffies += 10 * HZ;
		brcmf_pcie_setup(&pdev.dev, 0, &req);
		assert(!info.setup_failed && unbinds == 0);
		assert(!bus.setup_running);
		assert(completion_done(&info.fw_done));
		assert(retry_resets == i && crashes == i);
		assert(info.fw_dead && info.reset_wanted);
		assert(info.state == BRCMFMAC_PCIE_STATE_DOWN);
		assert(!info.irq_ready);
		assert(code_puts == 1 && sig_puts == 1 && nvram_puts == 1);
	}

	/* Exhausting the budget unbinds and keeps setup_running set. */
	bus.setup_running = true;
	reinit_completion(&info.fw_done);
	unbind_saw_fw_done = false;
	code_puts = sig_puts = nvram_puts = 0;
	init_fw_req(&req);
	brcmf_pcie_setup(&pdev.dev, 0, &req);
	assert(info.setup_failed && unbinds == 1 && unbind_saw_fw_done);
	assert(retry_resets == BRCMF_PCIE_RECOVERY_MAX);
	assert(bus.setup_running);
	assert(code_puts == 1 && sig_puts == 1 && nvram_puts == 1);
}

static void check_setup_no_retry_guards(void)
{
	struct pci_dev pdev = {};
	struct brcmf_pub drvr = {};
	struct brcmf_pciedev_info info = { .pdev = &pdev };
	struct brcmf_pciedev link = { .devinfo = &info };
	struct brcmf_bus bus = {
		.drvr = &drvr,
		.bus_priv.pcie = &link,
		.setup_running = true,
	};
	struct brcmf_fw_request req;

	pdev.dev.drvdata = &bus;
	ram_error = irq_error = 0;

	/* Absent PCIe device unbinds immediately without burning budget. */
	init_completion(&info.fw_done);
	pci_present = false;
	dl_error = -ENODEV;
	code_puts = sig_puts = nvram_puts = crashes = unbinds = retry_resets = 0;
	init_fw_req(&req);
	brcmf_pcie_setup(&pdev.dev, 0, &req);
	assert(info.setup_failed && unbinds == 1 && retry_resets == 0);
	assert(bus.setup_running && info.crash_budget.count == 0);
	assert(crashes == 1);

	/* OOM skips retry. */
	memset(&info, 0, sizeof(info));
	info.pdev = &pdev;
	init_completion(&info.fw_done);
	bus.setup_running = true;
	pci_present = true;
	dl_error = -ENOMEM;
	code_puts = sig_puts = nvram_puts = crashes = unbinds = retry_resets = 0;
	init_fw_req(&req);
	brcmf_pcie_setup(&pdev.dev, 0, &req);
	assert(info.setup_failed && unbinds == 1 && retry_resets == 0);
	assert(bus.setup_running && info.crash_budget.count == 0);

	/* Concurrent removal refuses retry and keeps setup_running set. */
	memset(&info, 0, sizeof(info));
	info.pdev = &pdev;
	init_completion(&info.fw_done);
	bus.setup_running = true;
	bus.removing = true;
	pci_present = true;
	dl_error = -ENODEV;
	code_puts = sig_puts = nvram_puts = crashes = unbinds = retry_resets = 0;
	init_fw_req(&req);
	brcmf_pcie_setup(&pdev.dev, 0, &req);
	assert(info.setup_failed && unbinds == 1 && retry_resets == 0);
	assert(bus.setup_running && !info.reset_wanted);

	/* Setup entered after remove began frees fwreq, signals fw_done, skips unbind. */
	memset(&info, 0, sizeof(info));
	info.pdev = &pdev;
	info.unbinding = true;
	init_completion(&info.fw_done);
	bus.setup_running = true;
	code_puts = sig_puts = nvram_puts = clm_puts = txcap_puts = crashes = unbinds = 0;
	init_fw_req(&req);
	brcmf_pcie_setup(&pdev.dev, 0, &req);
	assert(info.setup_failed && unbinds == 0 && completion_done(&info.fw_done));
	assert(code_puts == 1 && sig_puts == 1 && nvram_puts == 1 &&
	       clm_puts == 1 && txcap_puts == 1);
}

struct race_ctx {
	struct pci_dev *pdev;
	struct brcmf_fw_request *req;
};

static void *race_setup_thread(void *arg)
{
	struct race_ctx *ctx = arg;

	brcmf_pcie_setup(&ctx->pdev->dev, 0, ctx->req);
	return NULL;
}

static void *race_release_thread(void *arg)
{
	(void)arg;
	usleep(30000);
	atomic_store(&race_allow_exit, true);
	return NULL;
}

static void check_remove_waits_for_setup(void)
{
	struct brcmf_pcie_reginfo reginfo = { .mailboxint = 0x10, .mailboxmask = 0x14 };
	struct pci_dev pdev = { .irq = 42, .msi_enabled = true };
	struct brcmf_pub drvr = { 0 };
	struct brcmf_chip *chip = calloc(1, sizeof(*chip));
	struct brcmf_msgbuf *msgbuf = calloc(1, sizeof(*msgbuf));
	struct brcmf_pciedev_info *devinfo = calloc(1, sizeof(*devinfo));
	struct brcmf_pciedev *buspub = calloc(1, sizeof(*buspub));
	struct brcmf_bus *bus = calloc(1, sizeof(*bus));
	struct brcmf_fw_request *req = calloc(1, sizeof(*req));
	struct race_ctx rctx = { .pdev = &pdev, .req = req };
	pthread_t th, releaser;

	chip->cc = (struct brcmf_core){ BCMA_CORE_CHIPCOMMON, 68 };
	chip->pcie2 = (struct brcmf_core){ BCMA_CORE_PCIE2, 66 };
	devinfo->pdev = &pdev;
	devinfo->ci = chip;
	devinfo->reginfo = &reginfo;
	init_completion(&devinfo->fw_done);
	buspub->devinfo = devinfo;
	bus->drvr = &drvr;
	bus->msgbuf = msgbuf;
	bus->bus_priv.pcie = buspub;
	bus->setup_running = true;
	pdev.dev.drvdata = bus;

	init_fw_req(req);
	reset_log();
	pci_present = true;
	ram_error = irq_error = 0;
	dl_error = -ENODEV;
	code_puts = sig_puts = nvram_puts = clm_puts = txcap_puts = 0;
	crashes = unbinds = retry_resets = 0;
	real_kfree = true;
	race_mode = true;
	atomic_store(&race_in_download, false);
	atomic_store(&race_allow_exit, false);
	atomic_store(&race_download_done, false);

	assert(pthread_create(&th, NULL, race_setup_thread, &rctx) == 0);
	while (!atomic_load(&race_in_download))
		usleep(1000);

	/* Release setup thread shortly after remove begins waiting on fw_done. */
	assert(pthread_create(&releaser, NULL, race_release_thread, NULL) == 0);

	/* ASan catches UAF/NULL-deref if remove frees ci/devinfo before setup finishes. */
	brcmf_pcie_remove(&pdev);
	assert(pthread_join(th, NULL) == 0);
	assert(pthread_join(releaser, NULL) == 0);
	assert(unbinds == 0 && retry_resets == 0);

	race_mode = false;
	real_kfree = false;
}

static void check_reset_aborts_when_unbinding(void)
{
	struct brcmf_pcie_reginfo reginfo = { .mailboxint = 0x10, .mailboxmask = 0x14 };
	struct brcmf_chip chip = { .cc = { BCMA_CORE_CHIPCOMMON, 68 },
				   .pcie2 = { BCMA_CORE_PCIE2, 66 } };
	struct pci_dev pdev = { .irq = 42, .msi_enabled = true };
	struct brcmf_pub drvr = { 0 };
	struct brcmf_msgbuf msgbuf = { 0 };
	struct brcmf_pciedev_info devinfo = {
		.state = BRCMFMAC_PCIE_STATE_UP,
		.pdev = &pdev,
		.ci = &chip,
		.reginfo = &reginfo,
		.unbinding = true,
	};
	struct brcmf_pciedev buspub = { .devinfo = &devinfo };
	struct brcmf_bus bus = {
		.drvr = &drvr,
		.msgbuf = &msgbuf,
		.bus_priv = { .pcie = &buspub },
	};

	reset_log();
	init_completion(&devinfo.fw_done);
	complete_all(&devinfo.fw_done);
	pdev.dev.drvdata = &bus;
	assert(brcmf_pcie_reset(&pdev.dev) == 0);
	assert(log_n == 0);
	assert(completion_done(&devinfo.fw_done));
}

int main(void)
{
	check_remove(68, true);
	check_remove(54, true);
	check_remove(68, false);
	link_down = true;
	check_remove(68, false);
	link_down = false;
	check_reset(68);
	check_reset(54);
	check_setup(-EINVAL, 0);
	check_setup(0, -EIO);
	check_setup_retry_budget();
	check_setup_no_retry_guards();
	check_remove_waits_for_setup();
	check_reset_aborts_when_unbinding();
	printf("12/12 brcmf PCIe reset, remove and firmware setup controls PASS\n");
	return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path)
    parser.add_argument(
        '--mutation',
        choices=[
            'remove-irq-after-reset',
            'reset-irq-after-reset',
            'remove-reset-after-detach',
            'remove-no-passive',
            'remove-no-srpwr-release',
            'reset-no-pre-passive',
            'reset-no-passive',
            'setup-no-retry',
            'setup-retry-absent',
            'setup-retry-enomem',
            'remove-no-fw-wait',
            'setup-unbind-before-done',
            'reset-no-unbinding-check',
        ],
    )
    args = parser.parse_args()
    source = PCIE.read_text()
    header = PCIE_H.read_text()

    reset_device = function(source, 'brcmf_pcie_reset_device')
    release_irq = function(source, 'brcmf_pcie_release_irq')
    pcie_reset = function(source, 'brcmf_pcie_reset')
    pcie_remove = function(source, 'brcmf_pcie_remove')
    setup_done = function(source, 'brcmf_pcie_setup_done')
    setup_retry = function(source, 'brcmf_pcie_setup_retry')
    pcie_setup = function(source, 'brcmf_pcie_setup')

    if args.mutation == 'remove-irq-after-reset':
        assert '\tbrcmf_pcie_release_irq(devinfo);\n' in pcie_remove
        pcie_remove = pcie_remove.replace('\tbrcmf_pcie_release_irq(devinfo);\n', '', 1)
        pcie_remove = pcie_remove.replace(
            '\tbrcmf_free(&pdev->dev);\n',
            '\tbrcmf_free(&pdev->dev);\n\tbrcmf_pcie_release_irq(devinfo);\n',
            1,
        )
    elif args.mutation == 'reset-irq-after-reset':
        assert '\tbrcmf_pcie_release_irq(devinfo);\n' in pcie_reset
        pcie_reset = pcie_reset.replace('\tbrcmf_pcie_release_irq(devinfo);\n', '', 1)
        pcie_reset = pcie_reset.replace(
            '\tbrcmf_detach(dev);\n',
            '\tbrcmf_detach(dev);\n\tbrcmf_pcie_release_irq(devinfo);\n',
            1,
        )
    elif args.mutation == 'remove-reset-after-detach':
        assert '\tbrcmf_pcie_reset_device(devinfo);\n' in pcie_remove
        pcie_remove = pcie_remove.replace('\tbrcmf_pcie_reset_device(devinfo);\n', '', 1)
        pcie_remove = pcie_remove.replace(
            '\tbrcmf_detach(&pdev->dev);\n',
            '\tbrcmf_detach(&pdev->dev);\n\tbrcmf_pcie_reset_device(devinfo);\n',
            1,
        )
    elif args.mutation == 'remove-no-passive':
        assert '\t\tbrcmf_chip_set_passive(devinfo->ci);\n' in pcie_remove
        pcie_remove = pcie_remove.replace('\t\tbrcmf_chip_set_passive(devinfo->ci);\n', '', 1)
    elif args.mutation == 'remove-no-srpwr-release':
        assert '\tbrcmf_chip_srpwr_release(devinfo->ci);\n' in pcie_remove
        pcie_remove = pcie_remove.replace('\tbrcmf_chip_srpwr_release(devinfo->ci);\n', '', 1)
    elif args.mutation == 'reset-no-pre-passive':
        assert pcie_reset.count('\t\tbrcmf_chip_set_passive(devinfo->ci);\n') >= 2
        pcie_reset = pcie_reset.replace('\t\tbrcmf_chip_set_passive(devinfo->ci);\n', '', 1)
    elif args.mutation == 'reset-no-passive':
        needle = '\t\tbrcmf_chip_set_passive(devinfo->ci);\n'
        idx = pcie_reset.rfind(needle)
        assert idx >= 0
        pcie_reset = pcie_reset[:idx] + pcie_reset[idx + len(needle):]
    elif args.mutation == 'setup-no-retry':
        old = (
            '\t\t\tif (ret != -ENOMEM && brcmf_pcie_setup_retry(devinfo, bus)) {\n'
            '\t\t\t\tcomplete_all(&devinfo->fw_done);\n'
            '\t\t\t\treturn;\n'
            '\t\t\t}\n'
        )
        assert old in pcie_setup
        pcie_setup = pcie_setup.replace(old, '', 1)
    elif args.mutation == 'setup-retry-absent':
        old = '\tif (!pci_device_is_present(devinfo->pdev) ||\n\t    apple_radio_sleep_owned(dev))\n'
        assert old in setup_retry
        setup_retry = setup_retry.replace(old, '\tif (apple_radio_sleep_owned(dev))\n', 1)
    elif args.mutation == 'setup-retry-enomem':
        old = '\t\t\tif (ret != -ENOMEM && brcmf_pcie_setup_retry(devinfo, bus)) {\n'
        assert old in pcie_setup
        pcie_setup = pcie_setup.replace(old, '\t\t\tif (brcmf_pcie_setup_retry(devinfo, bus)) {\n', 1)
    elif args.mutation == 'remove-no-fw-wait':
        old = '\twait_for_completion(&devinfo->fw_done);\n'
        assert old in pcie_remove
        pcie_remove = pcie_remove.replace(old, '', 1)
    elif args.mutation == 'setup-unbind-before-done':
        old = (
            '\tcomplete_all(&devinfo->fw_done);\n'
            '\tif (unbind) {\n'
            '\t\tdevice_release_driver(dev);\n'
            '\t\tput_device(dev);\n'
            '\t}\n'
        )
        assert old in pcie_setup
        pcie_setup = pcie_setup.replace(
            old,
            '\tif (unbind) {\n'
            '\t\tdevice_release_driver(dev);\n'
            '\t\tput_device(dev);\n'
            '\t}\n'
            '\tcomplete_all(&devinfo->fw_done);\n',
            1,
        )
    elif args.mutation == 'reset-no-unbinding-check':
        old = '\tif (READ_ONCE(devinfo->unbinding))\n\t\treturn 0;\n'
        assert old in pcie_reset
        pcie_reset = pcie_reset.replace(old, '', 1)

    items = re.findall(
        r'^#define BRCMF_PCIE_(?:FW_(?:CODE|NVRAM|CLM|TXCAP|SIG)|RECOVERY_(?:MAX|WINDOW_S))\s+\d+$',
        source,
        re.M,
    )
    budget = function(header, 'brcmf_pcie_recovery_budget_take')
    setup = '\n'.join(items) + '\n' + budget + setup_done + setup_retry + pcie_setup
    code = PREFIX + setup + reset_device + release_irq + pcie_reset + pcie_remove + TESTS

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        cfile = out / 'controls.c'
        cfile.write_text(code)
        exe = out / 'controls'
        subprocess.run(
            ['clang', '-std=gnu11', '-O1', '-g', '-pthread', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', str(cfile), '-o', str(exe)],
            check=True,
        )
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        receipt = {'exit': res.returncode, 'stdout': res.stdout, 'stderr': res.stderr}
        (out / 'results.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print(json.dumps(receipt))
        return res.returncode

    if args.out:
        raise SystemExit(run(args.out))
    with tempfile.TemporaryDirectory(prefix='brcmf-pcie-reset-irq-') as temp:
        raise SystemExit(run(Path(temp)))


if __name__ == '__main__':
    main()
