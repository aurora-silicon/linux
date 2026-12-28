#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise PCI resume ownership with a parked port and a resetting endpoint."""

import argparse
from pathlib import Path
import subprocess
import tempfile

PRELUDE = r"""

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define PM_SUSPEND_MEM 3
static int pm_suspend_target_state = PM_SUSPEND_MEM;
#define READ_ONCE(x) (x)
#define BIT(n) (1UL << (n))
#define BITS_PER_LONG 64
#define PCI_SLOT(x) (((x) >> 3) & 31)
#define PCI_FUNC(x) ((x) & 7)
struct pci_dev;
struct device { struct sdhci_pci_chip *chip; struct pci_dev *owner; };
struct pci_bus {
  struct pci_dev *self;
  struct pci_dev *slot_dev;
};
struct pci_dev {
  struct pci_bus *bus;
  int devfn, error_state, current_state, pm_cap;
  struct pci_bus *subordinate;
  bool state_saved, present, rpm_resumed;
  struct device dev;
};
struct apple_pcie_port {
  int idx;
  bool cold_rp_state, powered, cold_dart, supports_clkreq;
  bool pme_irq, pme_irq_disabled, link_failed, pwren;
  struct apple_pcie *pcie;
  struct pci_dev *cold_pm_hold;
  unsigned int appclk, phy[1], pwren_on_ms;
  unsigned int saved_intmask, saved_rid2sid[4];
  unsigned long adopted_slots;
};
struct apple_pcie_hw_stub {
  bool adopt_link;
};
struct apple_pcie {
  const struct apple_pcie_hw_stub *hw;
  bool managed_sids;
  struct apple_pcie_port *t6050_port;
  bool t6050_woke, t6050_warm_done, t6050_keep_alive, t6050_lost, t6050_down;
  unsigned long t6050_cold_lost, t6050_keep, t6050_parked, t6050_cg_held;
  bool t6050_keep_early, t6050_early_tried;
  bool t8122_native, cio_dart, cio_prepared, t6050_dart, hib_l1ss_held;
  unsigned long t6050_cold_noirq, t6050_rescan, t6050_replace, t6050_missing;
  unsigned long t6050_rp_restored;
  int t6050_link_up;
  bool lock, t6050_recycle_lock;
  bool t6050_reset_before_sleep;
  unsigned int t6050_retired_fns, t6050_reset_slot;
};
struct pci_host_bridge {
  struct pci_bus *bus;
  bool (*resume_config_unavailable)(struct pci_host_bridge *, struct pci_dev *);
};
static const struct apple_pcie_hw_stub adopted_hw = { .adopt_link = true };
static struct apple_pcie_port ports[] = {{0, false}, {1, true}};
static struct apple_pcie host = { .hw = &adopted_hw };
static struct pci_host_bridge bridge;
static unsigned int kept_saves, kept_disconnects, kept_rpm_wakes, kept_slot_refs;
static struct pci_host_bridge *pci_host_bridge_from_priv(struct apple_pcie *p) { return &bridge; }
#define PCI_DEVFN(slot, fn) (((slot) << 3) | (fn))
static struct pci_dev *pci_get_slot(struct pci_bus *b, unsigned int devfn) {
  if (b && b->slot_dev && (unsigned int)b->slot_dev->devfn == devfn) {
    kept_slot_refs++;
    return b->slot_dev;
  }
  return NULL;
}
#define pci_dev_put(p) do { assert(kept_slot_refs > 0); kept_slot_refs--; } while (0)
static void pci_walk_bus(struct pci_bus *b, int (*cb)(struct pci_dev *, void *), void *data) {
  if (b && b->slot_dev)
    cb(b->slot_dev, data);
}
static bool pci_device_is_present(struct pci_dev *d) {
  return d && d->present && d->error_state != 3;
}
static int pci_dev_set_disconnected(struct pci_dev *d, void *unused) {
  (void)unused;
  d->error_state = 3;
  kept_disconnects++;
  return 0;
}
static int kept_pci_save_state(struct pci_dev *d) {
  assert(d && d->present && !d->state_saved);
  d->state_saved = true;
  kept_saves++;
  return 0;
}
#define pci_save_state(d) kept_pci_save_state(d)
static int pm_runtime_resume(struct device *d) {
  if (d && d->owner)
    d->owner->rpm_resumed = true;
  kept_rpm_wakes++;
  return 0;
}
static bool s2r_reinit_on;
static unsigned int hib_rechecks;
static int hib_recheck_err;
static int stub_hib_recheck_l1ss(struct apple_pcie *p) {
  hib_rechecks++;
  if (p->t6050_parked || p->t6050_cold_lost)
    return -ENODEV;
  return hib_recheck_err;
}
#define apple_pcie_hib_recheck_l1ss(p) stub_hib_recheck_l1ss(p)
#define apple_pcie_hib_resume(d, s, b) 0
#define list_for_each_entry(p, head, field) for (p = ports; p < ports + 2; p++)
#define dev_dbg(...) ((void)0)
#define apple_pcie_t6050_park_port(p, port) do { \
  (p)->t6050_parked |= BIT((port)->idx); (port)->link_failed = true; \
} while (0)
#define dev_warn(...) ((void)0)
enum apple_pcie_t6050_wake_phase { T6050_WAKE_NOIRQ, T6050_WAKE_EARLY, T6050_WAKE_LATE };
static int wakes, failures, restores, irqs;
static bool dark, fail_link;
typedef unsigned int u32;
#define WRITE_ONCE(x, v) ((x) = (v))
#define pm_dark_wake() dark
#define ktime_t int
#define ktime_get() 0
#define dev_info(...) ((void)start)
#define dev_err(...) ((void)0)
static bool waited;
static unsigned int cg_enable_writes, cg_disable_writes;
#define mutex_lock(x) do { assert(!*(x)); *(x) = true; } while (0)
#define mutex_unlock(x) do { assert(*(x)); *(x) = false; } while (0)
#define T6050_COLD_PWREN_ON_DEFAULT_MS 150
static void wait_for_port(struct apple_pcie_port *p, unsigned int ms) {
  assert(!host.lock && p->link_failed);
  unsigned int delay = PER_PORT_DELAY && p->pwren_on_ms ? p->pwren_on_ms : 150;
  assert(ms == delay || ms == 100);
  waited = ms == 100;
}
#define msleep(ms) wait_for_port(port, ms)
#define PORT_APPCLK 0
#define PORT_APPCLK_CGDIS BIT(8)
#define PHY_LANE_CFG 0
#define PHY_LANE_CFG_REFCLKCGEN_B31 BIT(31)
static inline void apple_pcie_port_rmw_clear(struct apple_pcie_port *port, u32 bits, int reg) {
  assert(host.lock && reg == PORT_APPCLK);
  port->appclk &= ~bits;
  cg_enable_writes++;
}
static inline void apple_pcie_port_rmw_set(struct apple_pcie_port *port, u32 bits, int reg) {
  assert(host.lock && reg == PORT_APPCLK);
  port->appclk |= bits;
  cg_disable_writes++;
}
static inline void rmw_set(u32 bits, u32 *reg) {
  assert(host.lock);
  *reg |= bits;
  cg_enable_writes++;
}
static inline void rmw_clear(u32 bits, u32 *reg) {
  assert(host.lock);
  *reg &= ~bits;
  cg_disable_writes++;
}
#define apple_dart_quiesce_commands(x) assert(0)
#define apple_pcie_t6050_port_park(p, up) do { (p)->powered = false; } while (0)
#define apple_pcie_t6050_perst(p, asserted) ((p)->link_failed = (asserted), 0)
#define gpiod_set_value_cansleep(pin, level) 0
#define CORE_RC_CTL_RUN 1
#define CORE_RC_STAT_READY 1
#define apple_pcie_t6050_port_enable(p) 0
#define apple_pcie_t6050_port_configure(p) 0
#define apple_pcie_t6050_port_routes(p, routes) 0
#define apple_dart_host_restart(dart) 0
#define apple_pcie_port_readl(p, reg) 0
#define apple_pcie_port_writel(p, value, reg) ((void)0)
static int apple_pcie_t6050_port_link(struct apple_pcie_port *port) {
  assert(host.lock && port->idx == 1 && port->link_failed);
  wakes++;
  return fail_link ? -ENOLINK : 0;
}
static void apple_pcie_t6050_restore_cold_root(struct apple_pcie *p, struct apple_pcie_port *port) {
  assert(port->idx == 1 && !p->t6050_cold_lost && !irqs);
  restores++;
}
static void apple_pcie_port_enable_irq(struct apple_pcie_port *port) {
  assert(port->idx == 1 && !host.t6050_cold_lost);
  irqs++;
}
static void apple_pcie_t6050_kept_failed(struct apple_pcie *p, struct apple_pcie_port *port) {
  failures++;
}
static struct pci_host_bridge *pci_find_host_bridge(struct pci_bus *bus) {
  return &bridge;
}
static struct apple_pcie *pci_host_bridge_priv(struct pci_host_bridge *b) {
  return &host;
}
static struct apple_pcie_port *apple_pcie_port_from_root(struct apple_pcie *p,
                                                         struct pci_dev *rp) {
  return PCI_SLOT(rp->devfn) < 2 ? &ports[PCI_SLOT(rp->devfn)] : 0;
}
/* Old SDHCI function after a failed link restore, before the rescan. */
enum { pci_channel_io_normal = 1, pci_channel_io_frozen, pci_channel_io_perm_failure };
#define U32_MAX UINT32_MAX
#define SDHCI_DEVICE_DEAD BIT(3)
#define SDHCI_QUIRK_NO_LED 1
#define SDHCI_CTRL_LED 1
typedef uint8_t u8;
#define MMC_POWER_OFF 0
struct mmc_host {
  struct sdhci_host *host;
  struct { int power_mode; } ios;
  bool card;
};
struct sdhci_host {
  bool irq_requested;
  int ier, tuning_mode;
  struct {
    int (*get_cd)(struct mmc_host *);
  } mmc_host_ops;
  struct { int (*get_cd)(struct mmc_host *); } reader;
  int lock, flags, quirks;
  struct mmc_host *mmc;
  bool sdhci_core_to_disable_vqmmc, use_external_dma;
  void *align_buffer, *adma_table;
};
#define mmc_priv(m) ((m)->host)
#define gl9755_priv(h) (&(h)->reader)
struct sdhci_pci_slot {
  struct sdhci_host *host;
  struct sdhci_pci_chip *chip;
};
struct sdhci_pci_fixes {
  int (*runtime_suspend)(struct sdhci_pci_chip *);
  int (*runtime_resume)(struct sdhci_pci_chip *);
  void (*remove_host)(struct sdhci_pci_slot *, int);
  void (*remove_slot)(struct sdhci_pci_slot *, int);
};
struct sdhci_pci_chip {
  struct pci_dev *pdev;
  struct sdhci_pci_fixes *fixes;
  struct sdhci_pci_slot *slots[2];
  int num_slots, pm_retune;
};
static struct sdhci_pci_fixes sdhci_gl9755;
#define SDHCI_TUNING_MODE_3 3
#define sdhci_pci_init_wakeup(c) ((void)0)
#define mmc_retune_needed(m) ((void)0)
#define sdhci_resume_host(h) assert(0)
#define device_may_wakeup(d) false
#define mmc_gpio_set_cd_wake(m, on) assert(0)
#define mmc_retune_timer_stop(m) ((void)0)
#define sdhci_enable_irq_wakeups(h) false
#define PM_SUSPEND_ON 0
#define PM_SUSPEND_TO_IDLE 1
#define apple_pcie_lookup(d) (&host)
#define apple_sleep_t8122_failed_ports() false
#define apple_pcie_can_keep_link(p) true
#define apple_pcie_adopted_sleep_host(p) (!host.t6050_down)
#define pm_suspend_via_firmware() (pm_suspend_target_state == PM_SUSPEND_MEM)
#define apple_pcie_adopted_links_ready(p) 0
static unsigned int radio_prepares, radio_completes;
#define apple_radio_prepare(d) (radio_prepares++, 0)
#define apple_pcie_radio_prepare(d) apple_radio_prepare(d)
#define apple_radio_complete(d) (radio_completes++)
#define apple_pcie_radio_complete(d) apple_radio_complete(d)
#define apple_pcie_s2r_reinit(p) (s2r_reinit_on)
#define apple_pcie_l1ss_hold(p) 0
#define apple_pcie_l1ss_release(p) assert(0)
#define disable_irq(n) assert(0)
#define enable_irq(n) assert(0)
static unsigned int accesses, errors, removals, releases, resets, runtime;
static u32 status;
static int runtime_op(struct sdhci_pci_chip *chip) { runtime++; return 0; }
#define dev_get_drvdata(dev) ((dev)->chip)
#define spin_lock_irqsave(l, f) do { assert(!*(l)); *(l) = 1; (f) = 9; } while (0)
#define spin_unlock_irqrestore(l, f) do { assert(*(l) && (f) == 9); *(l) = 0; } while (0)
#define sdhci_pci_runtime_suspend_host runtime_op
#define sdhci_pci_runtime_resume_host runtime_op
#define readl(reg) (accesses++, status)
#define sdhci_readb(h, reg) (accesses++, 0)
#define sdhci_writeb(h, val, reg) do { assert(!((val) & SDHCI_CTRL_LED)); accesses++; } while (0)
#define sdhci_writel(h, val, reg) accesses++
#define sdhci_disable_card_detection(h) accesses++
#define sdhci_led_unregister(h) __sdhci_led_deactivate(h)
#define sdhci_has_requests(h) true
#define sdhci_error_out_mrqs(h, e) do { assert((e) == -ENOMEDIUM); errors++; } while (0)
#define pr_err(...)
#define mmc_remove_host(m) do { assert(!(m)); removals++; } while (0)
#define sdhci_reset_for_all(h) resets++
#define sdhci_free_irq(h) releases++
#define timer_delete_sync(...)
#define destroy_workqueue(...)
#define regulator_disable(...) assert(0)
#define dma_free_coherent(...) assert(0)
#define sdhci_external_dma_release(...) assert(0)

"""

REPLACEMENT = r"""
/* One permanently disconnected function after a failed early wake. */
enum { OK, NO_ROOT, PM_ERROR, NO_BUS, POWER_ERROR, OLD_STATE, READ_ERROR, BAD_D0 };
static int fault, refs, holds, removed, scans, plans, jobs;
enum { FIRST, SECOND, ABSENT, ADDED, BUS_LOST, ROOT_LOST, D0_LOST, ALWAYS_EMPTY };
static int scenario, waits, restored;
static bool queued, rescan_lock, present;
static struct pci_bus bus;
static struct pci_dev root_port, child = {.error_state = pci_channel_io_perm_failure};
static int t6050_sd_port_wake = 4;
struct work_struct;
struct notifier_block;
typedef uint16_t u16;
#define __force
#define PCI_D0 0
#define PCI_PM_CTRL 4
#define PCI_PM_CTRL_STATE_MASK 3
#define pci_get_domain_bus_and_slot(...) \
  ((void)bridge, fault == NO_ROOT ? NULL : (++refs, &root_port))
#undef pci_dev_put
#define pci_dev_put(p) assert(refs-- == 1)
#define pm_runtime_resume_and_get(d) (fault == PM_ERROR ? -EIO : (holds++, 0))
#define pm_runtime_put(d) assert(holds-- == 1)
#define lockdep_assert_not_held(m) assert(!*(m))
static void pci_lock_rescan_remove(void) {
  assert(!host.lock && !host.t6050_recycle_lock && !rescan_lock);
  rescan_lock = true;
}
#define pci_unlock_rescan_remove() do { assert(rescan_lock); rescan_lock = false; } while (0)
#define pci_set_power_state(p, s) (fault == POWER_ERROR ? -EIO : 0)
#define pci_read_config_word(p, off, v) (*(v) = fault == BAD_D0 ? 3 : 0, fault == READ_ERROR)
#define list_for_each_entry_safe_reverse(d, tmp, list, entry) \
  for (tmp = NULL, d = present ? &child : NULL; d; d = tmp)
#define pci_stop_and_remove_bus_device(d) do { \
  assert(rescan_lock && holds && !fault && present && !removed++); present = false; \
} while (0)
#define pci_restore_state(p) assert(rescan_lock && holds && !restored++)
#define list_empty(l) (assert(rescan_lock), !present)
static void pci_rescan_bus(struct pci_bus *b) {
  assert(b == &bus && rescan_lock && holds && !present && !fault);
  assert(restored || (host.t6050_keep & 2));
  assert(scans++ == waits && scans <= 2);
  present = scenario == FIRST || (scenario == SECOND && scans == 2);
}
#undef msleep
static void msleep(unsigned int ms) {
  assert(!host.lock && !host.t6050_recycle_lock && !rescan_lock && holds && refs);
  assert(removed && scans == 1 && ms == 100 && !waits++);
  if (scenario == ADDED)
    present = true;
  if (scenario == BUS_LOST)
    root_port.subordinate = NULL;
  if (scenario == ROOT_LOST)
    root_port.error_state = pci_channel_io_perm_failure;
  if (scenario == D0_LOST)
    fault = BAD_D0;
}
#define container_of(ptr, type, member) (&host)
#define PM_POST_SUSPEND 1
#define PM_SUSPEND_PREPARE 2
#define NOTIFY_DONE 0
#define NOTIFY_BAD (-EINVAL)
#define notifier_from_errno(e) (e)
#define apple_pcie_t6050_report_kept(p) ((void)0)
#define queue_work(q, w) do { assert(!queued); queued = true; jobs++; } while (0)
#define flush_work(w) do { \
  if (queued) { queued = false; apple_pcie_t6050_unpark_work(NULL); } \
} while (0)
#define apple_pcie_t6050_ensure_dart(p) ((void)0)
#define pm_suspend_default_s2idle() (pm_suspend_target_state == PM_SUSPEND_TO_IDLE)
#define pm_suspend_no_platform() false
#define apple_pcie_t6050_plan_keep(p, lost) do { assert(!host.t6050_replace); plans++; } while (0)
#define apple_pcie_t6050_watch_kept(p) ((void)0)
#undef dev_info
#define dev_info(...) ((void)found)
"""

COLD = r"""
/* The cold park traverses root ports, then removes their children. */
#undef list_for_each_entry_safe_reverse
#define list_for_each_entry_safe_reverse(d, tmp, list, entry) \
  for (tmp = NULL, d = &root_port; d; d = tmp)
#define apple_pcie_t6050_watch_roots(p, b) assert(rescan_lock && (b) == &bus)
#define apple_pcie_t6050_cold_dart(p) false
#define pm_runtime_get_sync(d) do { assert(!holds++); } while (0)
#define pm_runtime_put_sync_suspend(d) pm_runtime_put(d)
#define pm_runtime_enable(d) assert(0)
#define kfree(p) ((void)0)
#undef pci_save_state
#define pci_save_state(d) 0
#define pci_store_saved_state(d) true
#define pci_load_saved_state(d, s) ((void)0)
#define pci_load_and_free_saved_state(d, s) (*(s) = false)
#undef pci_restore_state
static void cold_restore(void) { assert(holds && !restored++); }
#define pci_restore_state(d) cold_restore()
#undef pci_set_power_state
#define pci_set_power_state(d, s) ((void)0)
"""

PARK_PORT = r"""
#undef apple_pcie_t6050_park_port
#undef apple_pcie_port_readl
#undef apple_dart_quiesce_commands
#undef apple_pcie_t6050_port_park
#define PORT_LINKSTS 1
#define PORT_LINKSTS_UP BIT(0)
#define PORT_INTMSK 2
#define port_rid2sid_offset(p, s) (16 + (s))
#define for_each_set_bit(bit, addr, size) \
  for ((bit) = 0; (bit) < 4; (bit)++) if (*(addr) & BIT(bit))
static unsigned int park_reads, park_dart_saves, park_dart_quiesces, park_calls;
static u32 park_linksts;
static u32 park_port_readl(struct apple_pcie_port *port, int reg) {
  assert(host.lock);
  if (port->supports_clkreq) {
    assert(port->appclk & PORT_APPCLK_CGDIS);
    assert(!(port->phy[0] & PHY_LANE_CFG_REFCLKCGEN_B31));
  }
  park_reads++;
  return reg == PORT_LINKSTS ? park_linksts : (u32)reg;
}
#define apple_pcie_port_readl(p, reg) park_port_readl(p, reg)
#define apple_pcie_port_disable_irq(p) do { \
  assert(host.lock); \
  if ((p)->supports_clkreq) { \
    assert((p)->appclk & PORT_APPCLK_CGDIS); \
    assert(!((p)->phy[0] & PHY_LANE_CFG_REFCLKCGEN_B31)); \
  } \
} while (0)
static void apple_dart_state_save(bool dart) {
  assert(dart && host.lock);
  if (ports[1].supports_clkreq) {
    assert(ports[1].appclk & PORT_APPCLK_CGDIS);
    assert(!(ports[1].phy[0] & PHY_LANE_CFG_REFCLKCGEN_B31));
  }
  park_dart_saves++;
}
static void apple_dart_quiesce_commands(bool dart) {
  assert(dart && host.lock);
  park_dart_quiesces++;
}
static void park_port_finish(struct apple_pcie_port *port, bool link_up) {
  assert(host.lock && link_up == !!(park_linksts & PORT_LINKSTS_UP));
  if (port->supports_clkreq) {
    assert(port->appclk & PORT_APPCLK_CGDIS);
    assert(!(port->phy[0] & PHY_LANE_CFG_REFCLKCGEN_B31));
  }
  port->link_failed = true;
  park_calls++;
}
#define apple_pcie_t6050_port_park(p, up) park_port_finish(p, up)
"""

TESTS = r"""

static void remove_reader(struct sdhci_pci_slot *slot, int dead) {
  assert(dead == (pci_dev_is_disconnected(slot->chip->pdev) || status == U32_MAX));
  sdhci_remove_host(slot->host, dead);
}

static int native_cd(struct mmc_host *mmc) {
  accesses++;
  return !!status;
}

static void test_reader_resuspend(void) {
  /* A failed IRQ request after host init still needs the interrupt mask cleared. */
  for (int i = 0; i < 64; i++) {
    struct sdhci_host h = {.irq_requested = i & 1, .ier = i & 2};
    struct mmc_host mmc = {.host = &h, .card = i & 4, .ios.power_mode = !!(i & 8)};
    struct sdhci_pci_chip chip = {.num_slots = 1 + !!(i & 16)};
    struct sdhci_pci_slot slot = {&h, &chip};

    chip.fixes = i & 32 ? NULL : &sdhci_gl9755;
    chip.slots[0] = &slot;
    h.mmc = &mmc;
    accesses = releases = 0;
    assert(!sdhci_pci_suspend_host(&chip));
    assert(!h.ier && accesses == (i ? 3 : 0) && releases == !!i);

    /* Once the next resume has installed a handler, suspend normally. */
    h.irq_requested = true;
    accesses = releases = 0;
    assert(!sdhci_pci_suspend_host(&chip));
    assert(accesses == 3 && releases == 1);

    /* A dead host must release its IRQ without touching dead MMIO registers. */
    h.flags = SDHCI_DEVICE_DEAD;
    h.irq_requested = true;
    h.ier = 1;
    accesses = releases = 0;
    assert(!sdhci_suspend_host(&h));
    assert(!h.ier && accesses == 0 && releases == 1);
  }
  puts("PASS 64 GL9755 repeat suspend cases (incl. dead host)");
}

static void test_reader_detect(void) {
  /* Completion can run even when resume never installed a handler. */
  for (int i = 0; i < 16; i++) {
    struct sdhci_host h = {0};
    struct mmc_host mmc = {.host = &h, .card = i & 1, .ios.power_mode = !!(i & 2)};
    h.irq_requested = i & 4;
    h.mmc = &mmc;
    h.mmc_host_ops.get_cd = native_cd;
    gl9755_init_card_detect(&h);
    bool defer = !h.irq_requested && !mmc.card && !mmc.ios.power_mode;
    status = i & 8 ? U32_MAX : 0;
    accesses = 0;
    assert(h.mmc_host_ops.get_cd(&mmc) == (!defer && status));
    assert(accesses == !defer);

    /* The next successful resume can find an insertion without a new edge. */
    h.irq_requested = true;
    status = 1;
    assert(h.mmc_host_ops.get_cd(&mmc) == 1 && accesses == 2 - defer);
  }
  puts("PASS 16 GL9755 card detection cases");
}

static void test_reader(void) {
  struct sdhci_pci_fixes fixes = {runtime_op, runtime_op, remove_reader};
  struct pci_dev pdev = {0};
  struct sdhci_pci_chip chip = {&pdev};
  struct device dev = {&chip};
  for (int state = pci_channel_io_normal; state <= pci_channel_io_perm_failure; state++) {
    bool gone = state == pci_channel_io_perm_failure;
    pdev.error_state = state;
    for (int mode = 0; mode < 4; mode++) {
      struct sdhci_host h = {0};
      struct sdhci_pci_slot slot = {&h, &chip};
      chip.fixes = mode & 1 ? &fixes : NULL;
      status = mode & 2 ? U32_MAX : 0;
      accesses = errors = removals = releases = resets = runtime = 0;
      assert(sdhci_pci_runtime_suspend(&dev) == (gone ? -ENODEV : 0));
      assert(sdhci_pci_runtime_resume(&dev) == (gone ? -ENODEV : 0));
      assert(runtime == (gone ? 0 : 2));
      sdhci_pci_remove_slot(&slot);
      assert(!h.lock && removals == 1 && releases == 1);
      assert(errors == (gone || status == U32_MAX) && resets == !errors);
      assert(gone ? !accesses : accesses >= 4);
    }
  }
  puts("PASS 12 SDHCI runtime and removal cases");
}

static void test_replacement(void) {
  /* Seven root failures and a healthy root, light or deep, worker done or queued. */
  for (int i = 0; i < 32; i++) {
    host = (struct apple_pcie){.t6050_keep = 2, .t6050_parked = 2, .t6050_cold_lost = 2};
    ports[1].link_failed = true;
    fault = i & 7;
    root_port = (struct pci_dev){.pm_cap = 64, .current_state = fault == OLD_STATE ? 3 : 0,
                                 .subordinate = fault == NO_BUS ? NULL : &bus};
    pm_suspend_target_state = i & 8 ? PM_SUSPEND_TO_IDLE : PM_SUSPEND_MEM;
    scenario = FIRST;
    present = true;
    waits = restored = 0;
    wakes = irqs = jobs = plans = scans = removed = 0;
    assert(!apple_pcie_t6050_pm_notify(NULL, PM_POST_SUSPEND, NULL));
    assert(queued);
    if (i & 16)
      flush_work(NULL);
    /* PREPARE must drain the last POST and retry once before planning a park. */
    int ret = apple_pcie_t6050_pm_notify(NULL, PM_SUSPEND_PREPARE, NULL);
    assert(!queued && !refs && !holds && !host.lock && !host.t6050_recycle_lock && !rescan_lock);
    assert(!host.t6050_keep && !host.t6050_parked && wakes == 1 && irqs == 1);
    if (fault) {
      assert(ret == -EBUSY && jobs == 2 && !plans && !removed && !scans);
      assert(host.t6050_replace == 2 && apple_pcie_prepare(NULL) == -EBUSY);
      /* A notifier veto gets no POST. The next PREPARE can recover alone. */
      fault = OK;
      root_port.current_state = PCI_D0;
      root_port.subordinate = &bus;
      ret = apple_pcie_t6050_pm_notify(NULL, PM_SUSPEND_PREPARE, NULL);
      assert(jobs == 3);
    } else {
      assert(jobs == 1);
    }
    assert(!ret && !host.t6050_replace && plans == !(i & 8));
    assert(!queued && !refs && !holds && !host.lock && !host.t6050_recycle_lock && !rescan_lock);
    assert(wakes == 1 && irqs == 1 && removed == 1 && scans == 1);
  }
  host = (struct apple_pcie){0};
  puts("PASS 32 late replacement and notifier retry cases");
}

static void test_empty_scan(void) {
  /* A replacement with no child left cannot strand a disconnected driver. */
  for (int i = 0; i < 32; i++) {
    scenario = i & 7;
    present = scenario != ALWAYS_EMPTY;
    host = (struct apple_pcie){.t6050_replace = 2};
    root_port = (struct pci_dev){.pm_cap = 64, .subordinate = &bus};
    pm_suspend_target_state = i & 8 ? PM_SUSPEND_TO_IDLE : PM_SUSPEND_MEM;
    fault = waits = restored = jobs = plans = scans = removed = 0;
    assert(!apple_pcie_t6050_pm_notify(NULL, PM_POST_SUSPEND, NULL));
    if (i & 16)
      flush_work(NULL);
    assert(!apple_pcie_t6050_pm_notify(NULL, PM_SUSPEND_PREPARE, NULL));
    assert(!queued && !refs && !holds && !host.lock && !host.t6050_recycle_lock && !rescan_lock);
    assert(!host.t6050_replace && jobs == 1 && plans == !(i & 8));
    assert(removed == (scenario != ALWAYS_EMPTY) && restored == 1);
    assert(host.t6050_missing == (removed && !present ? 2 : 0));
    assert(present == (scenario == FIRST || scenario == SECOND || scenario == ADDED));
    assert(waits == (scenario != FIRST && scenario != ALWAYS_EMPTY));
    assert(scans == 1 + (scenario == SECOND || scenario == ABSENT));
  }
  host = (struct apple_pcie){0};
  puts("PASS 32 empty scan and independent enumeration cases");
}

static void test_cold_to_kept(void) {
  /* A fallback to removal can miss the reader before a later kept wake. */
  for (int i = 0; i < 16; i++) {
    bool was_present = i & 1;
    int result = (i >> 1) & 3;
    host = (struct apple_pcie){.t6050_port = ports, .t6050_keep_early = i & 8};
    bridge.bus = &bus;
    root_port = (struct pci_dev){.devfn = 8, .pm_cap = 64, .subordinate = &bus};
    ports[1].pwren = true;
    present = was_present;
    fault = waits = restored = scans = removed = jobs = irqs = 0;
    apple_pcie_t6050_park_cold(&host);
    assert(!present && removed == was_present && host.t6050_parked == 2);
    scenario = result == 0 ? FIRST : ABSENT;
    if (result == 2)
      fault = NO_ROOT;
    if (result == 3)
      ports[1].cold_rp_state = false;
    apple_pcie_t6050_unpark_work(NULL);
    assert(!host.t6050_parked && !host.t6050_rescan && !holds && !refs);
    assert(scans == (result < 2) && present == (result == 0));

    fault = scans = irqs = 0;
    host.t6050_keep = 2;
    apple_pcie_t6050_park_kept(&host);
    host.t6050_cold_lost = 2;
    apple_pcie_t6050_unpark_kept(&host, T6050_WAKE_NOIRQ);
    apple_pcie_t6050_unpark_kept(&host, T6050_WAKE_EARLY);
    scenario = FIRST;
    assert(!apple_pcie_t6050_pm_notify(NULL, PM_POST_SUSPEND, NULL));
    flush_work(NULL);
    assert(jobs == (was_present && result != 0) && scans == jobs);
    assert(present == (was_present || result == 0) && removed == was_present);
    assert(!host.t6050_missing && !host.t6050_rescan && !holds && !refs && !rescan_lock);
  }
  ports[1].pwren = false;
  ports[1].cold_rp_state = true;
  host = (struct apple_pcie){0};
  puts("PASS 16 cold to kept wake cases");
}

static void test_missing_reader(void) {
  /* Both replacement scans missed. Exercise a later kept wake with or
   * without a dark wake, all root faults, and an independent hotplug.
   */
  for (int i = 0; i < 128; i++) {
    host = (struct apple_pcie){.t6050_replace = 2, .t6050_keep_early = i & 8};
    root_port = (struct pci_dev){.pm_cap = 64, .subordinate = &bus};
    scenario = ABSENT;
    child.error_state = pci_channel_io_perm_failure;
    present = true;
    fault = waits = restored = scans = removed = jobs = 0;
    apple_pcie_t6050_unpark_work(NULL);
    assert(!present && !host.t6050_replace && removed == 1 && scans == 2 && waits == 1);
    host.t6050_keep = 2;
    for (int cycle = 0; cycle <= !!(i & 16); cycle++) {
      apple_pcie_t6050_park_kept(&host);
      assert(!host.t6050_rescan);
      host.t6050_cold_lost = 2;
      irqs = 0;
      apple_pcie_t6050_unpark_kept(&host, T6050_WAKE_NOIRQ);
      apple_pcie_t6050_unpark_kept(&host, T6050_WAKE_EARLY);
      assert(!host.t6050_parked && irqs == 1 && !queued && scans == 2);
    }
    present = i & 32;
    child.error_state = pci_channel_io_normal;
    scenario = i & 64 ? ABSENT : FIRST;
    fault = i & 7;
    if (fault == NO_BUS)
      root_port.subordinate = NULL;
    if (fault == OLD_STATE)
      root_port.current_state = 3;
    scans = waits = 0;
    assert(!apple_pcie_t6050_pm_notify(NULL, PM_POST_SUSPEND, NULL));
    flush_work(NULL);
    assert(scans == (!fault && !(i & 32)));
    assert(present == (!!(i & 32) || (!fault && scenario == FIRST)));
    assert(host.t6050_missing == (fault || !present ? 2 : 0));
    assert(!host.t6050_rescan && !host.t6050_replace && !refs && !holds && !rescan_lock);
    assert(!waits && removed == 1 && restored == 1);
  }
  host = (struct apple_pcie){0};
  child.error_state = pci_channel_io_perm_failure;
  puts("PASS 128 later kept wake cases");
}

static void test_repark(void) {
  /* A good dark wake followed by a failed final wake needs late training.
   * A live child added before replacement must survive it.
   */
  for (int i = 0; i < 8; i++) {
    host = (struct apple_pcie){.t6050_keep = 2, .t6050_missing = 2, .t6050_keep_early = i & 1};
    root_port = (struct pci_dev){.pm_cap = 64, .subordinate = &bus};
    scenario = FIRST;
    fault = waits = restored = scans = removed = jobs = wakes = failures = irqs = 0;
    fail_link = false;
    apple_pcie_t6050_park_kept(&host);
    host.t6050_cold_lost = 2;
    apple_pcie_t6050_unpark_kept(&host, T6050_WAKE_NOIRQ);
    apple_pcie_t6050_unpark_kept(&host, T6050_WAKE_EARLY);
    assert(host.t6050_rescan == 2 && !host.t6050_parked);
    apple_pcie_t6050_park_kept(&host);
    host.t6050_cold_lost = 2;
    fail_link = true;
    apple_pcie_t6050_unpark_kept(&host, T6050_WAKE_NOIRQ);
    apple_pcie_t6050_unpark_kept(&host, T6050_WAKE_EARLY);
    assert(!host.t6050_rescan && host.t6050_parked == 2 && failures == 1);
    fail_link = false;
    present = i & 2;
    bool live = present && (i & 4);
    child.error_state = live ? pci_channel_io_normal : pci_channel_io_perm_failure;
    assert(!apple_pcie_t6050_pm_notify(NULL, PM_POST_SUSPEND, NULL));
    flush_work(NULL);
    assert(!host.t6050_parked && !host.t6050_keep && !host.t6050_replace);
    assert(!host.t6050_missing && !host.t6050_rescan && present && irqs == 2);
    assert(removed == (!!(i & 2) && !live) && restored == !live && scans == !live);
    assert(!refs && !holds && !rescan_lock);
  }
  child.error_state = pci_channel_io_perm_failure;
  host = (struct apple_pcie){0};
  puts("PASS 8 dark wake and late replacement cases");
}

static void test_scan_gate(void) {
  for (int i = 0; i < 8; i++) {
    host = (struct apple_pcie){.t6050_keep = 2, .t6050_missing = 2, .t6050_rescan = 2,
                              .t6050_down = i & 1, .t6050_lost = i & 2};
    ports[1].link_failed = i & 4;
    root_port = (struct pci_dev){.pm_cap = 64, .subordinate = &bus};
    present = false;
    scenario = FIRST;
    fault = waits = scans = removed = 0;
    restored = 0;
    apple_pcie_t6050_unpark_work(NULL);
    assert(!host.t6050_rescan && host.t6050_missing == (i ? 2 : 0));
    assert(scans == !i && present == !i && !removed && !restored && !refs && !holds && !rescan_lock);
  }
  ports[1].link_failed = false;
  host = (struct apple_pcie){0};
  puts("PASS 8 kept rescan gate cases");
}

int main(void) {
  ports[1].pcie = &host;
  test_cold_to_kept();
  test_scan_gate();
  test_repark();
  test_missing_reader();
  test_reader_resuspend();
  test_reader_detect();
  test_reader();
  test_replacement();
  test_empty_scan();
  /* Before late recovery, only a kept port still parked needs replacement.
   * A fresh keep has not parked yet. Removed ports can stay parked.
   */
  host.t6050_port = ports;
  host.t6050_dart = true;
  for (int i = 0; i < 64; i++) {
    pm_suspend_target_state = i & 1 ? PM_SUSPEND_TO_IDLE : PM_SUSPEND_MEM;
    host.t6050_keep_early = i & 2;
    host.t6050_down = i & 4;
    host.t6050_keep = i & 8 ? 2 : 0;
    host.t6050_parked = (i >> 4) & 3;
    radio_prepares = 0;
    bool stale = (i & 8) && (i & 32);
    assert(apple_pcie_prepare(NULL) == (stale ? -EBUSY : 0));
    assert(radio_prepares == !stale);
  }
  puts("PASS 64 repeat sleep admission cases");
  pm_suspend_target_state = PM_SUSPEND_MEM;
  host.t6050_keep = host.t6050_parked = 0;
  host.t6050_down = host.t6050_keep_early = false;
  struct pci_bus root = {0};
  struct pci_dev port = {&root, 0}, sd = {&root, 8}, other = {&root, 16};
  struct pci_bus radio = {&port}, card = {&sd};
  struct pci_dev switchdev = {&radio, 8};
  struct pci_bus indirect = {&switchdev};
  struct pci_dev fn = {&radio, 0};
  bridge.bus = &root;
  host.t6050_port = ports;
  host.t6050_cold_lost = 2;
  assert(!pci_pm_config_unavailable(&sd));
  bridge.resume_config_unavailable = apple_pcie_t6050_config_unavailable;
  pm_suspend_target_state = 0;
  assert(!pci_pm_config_unavailable(&sd));
  pm_suspend_target_state = PM_SUSPEND_MEM;
  struct pci_dev reader = {&card, 0};
  ports[1].cold_rp_state = false;
  host.t6050_keep = 2;
  /* Clock gating stays off across cold_wake() and restores at complete(). */
  for (unsigned v = 0; v < 24; v++) {
    enum apple_pcie_t6050_wake_phase phase = v / 8;
    bool kept = v & 1, clkreq = v & 2;
    fail_link = v & 4;
    bool defer_cg = kept && clkreq && !fail_link && phase != T6050_WAKE_LATE;
    host.t6050_keep = kept ? 2 : 0;
    host.t6050_parked = host.t6050_cold_lost = 2;
    host.t6050_cg_held = 0;
    ports[1].pwren_on_ms = clkreq ? 180 : 0;
    ports[1].supports_clkreq = clkreq;
    ports[1].appclk = PORT_APPCLK_CGDIS | 1;
    ports[1].phy[0] = 2;
    cg_enable_writes = cg_disable_writes = irqs = 0;
    waited = false;
    assert(apple_pcie_t6050_cold_wake(&host, &ports[1], phase) ==
           (fail_link ? -ENOLINK : 0));
    assert(ports[1].link_failed == fail_link && waited == !fail_link);
    assert(!host.lock && !cg_enable_writes && !cg_disable_writes);
    assert(host.t6050_cg_held == (defer_cg ? 2 : 0));
    assert(ports[1].appclk == (PORT_APPCLK_CGDIS | 1));
    assert(ports[1].phy[0] == 2);
    apple_pcie_complete(NULL);
    assert(!host.lock && !host.t6050_cg_held);
    assert(cg_enable_writes == (defer_cg ? 2 : 0));
    assert(ports[1].appclk == (defer_cg ? 1 : PORT_APPCLK_CGDIS | 1));
    assert(ports[1].phy[0] == (defer_cg ? PHY_LANE_CFG_REFCLKCGEN_B31 | 2 : 2));
  }
  puts("PASS 24 port clock wake-to-complete cases");
  /* prepare() disables CG for live clkreq ports in both s2idle and deep sleep;
   * complete() re-enables CG only if the port stayed up and healthy.
   */
  host.t6050_port = ports;
  host.t6050_dart = true;
  ports[1].pwren = true;
  for (unsigned v = 0; v < 64; v++) {
    bool mem = v & 1, clkreq = v & 2, down = v & 4, parked = v & 8;
    bool failed = v & 16, lost_at_complete = v & 32;
    pm_suspend_target_state = mem ? PM_SUSPEND_MEM : PM_SUSPEND_TO_IDLE;
    host.t6050_down = down;
    host.t6050_keep = 0;
    host.t6050_parked = parked ? 2 : 0;
    host.t6050_cold_lost = 0;
    host.t6050_cg_held = 0;
    ports[1].supports_clkreq = clkreq;
    ports[1].link_failed = failed;
    ports[1].appclk = 1;
    ports[1].phy[0] = PHY_LANE_CFG_REFCLKCGEN_B31 | 2;
    cg_enable_writes = cg_disable_writes = 0;
    bool hold = clkreq && !down && !parked && !failed;
    assert(apple_pcie_prepare(NULL) == 0);
    assert(!host.lock && host.t6050_cg_held == (hold ? 2 : 0));
    assert(cg_disable_writes == (hold ? 2 : 0) && !cg_enable_writes);
    assert(ports[1].appclk == (hold ? (PORT_APPCLK_CGDIS | 1) : 1));
    assert(ports[1].phy[0] == (hold ? 2 : (PHY_LANE_CFG_REFCLKCGEN_B31 | 2)));
    host.t6050_cold_lost = lost_at_complete ? 2 : 0;
    apple_pcie_complete(NULL);
    bool restore = hold && !lost_at_complete;
    assert(!host.lock && !host.t6050_cg_held);
    assert(cg_enable_writes == (restore ? 2 : 0));
    assert(ports[1].appclk == (hold && !restore ? (PORT_APPCLK_CGDIS | 1) : 1));
    assert(ports[1].phy[0] ==
           (hold && !restore ? 2 : (PHY_LANE_CFG_REFCLKCGEN_B31 | 2)));
  }
  puts("PASS 64 prepare/complete clock-gating hold cases");
  /* park_port() must disable CG before reading port registers or saving DART,
   * and mark the port cold-lost as soon as its clocks stop.
   */
  for (unsigned v = 0; v < 8; v++) {
    bool clkreq = v & 1, dart = v & 2, up = v & 4;
    host.t6050_parked = host.t6050_cold_lost = 0;
    host.t6050_keep = 0;
    ports[1].cold_rp_state = true;
    ports[1].supports_clkreq = clkreq;
    ports[1].cold_dart = dart;
    ports[1].adopted_slots = BIT(0) | BIT(2);
    ports[1].appclk = 1;
    ports[1].phy[0] = PHY_LANE_CFG_REFCLKCGEN_B31 | 2;
    park_linksts = up ? PORT_LINKSTS_UP : 0;
    cg_enable_writes = cg_disable_writes = 0;
    park_reads = park_dart_saves = park_dart_quiesces = park_calls = 0;
    assert(!pci_pm_config_unavailable(&sd));
    apple_pcie_t6050_park_port(&host, &ports[1]);
    assert(!host.lock && host.t6050_parked == 2 && host.t6050_cold_lost == 2);
    assert(ports[1].link_failed && pci_pm_config_unavailable(&sd));
    assert(cg_disable_writes == (clkreq ? 2 : 0) && !cg_enable_writes);
    assert(park_reads == 4 && park_calls == 1);
    assert(park_dart_saves == dart && park_dart_quiesces == dart);
  }
  ports[1].cold_rp_state = false;
  puts("PASS 8 park_port clock-gating and cold-lost order cases");
  ports[1].pwren = false;
  ports[1].cold_dart = false;
  ports[1].link_failed = false;
  host.t6050_down = false;
  host.t6050_parked = host.t6050_cold_lost = host.t6050_cg_held = 0;
  pm_suspend_target_state = PM_SUSPEND_MEM;
  ports[1].supports_clkreq = false;
  host.t6050_rescan = 0;
  host.t6050_keep = 2;
  /* Modes 3 and 4: noirq may be skipped entirely on suspend abort. */
  unsigned kept_cases = 0;
  for (int mode = 3; mode <= 4; mode++) {
    /* Eight combinations of radio and link state, plus absent noirq. */
    for (int first = 0; first <= 8; first++) {
      for (int second = 0; second < 8; second++) {
        host.t6050_keep_early = mode == 4;
        host.t6050_parked = host.t6050_cold_lost = 2;
        wakes = failures = restores = irqs = 0;
        int attempts = 0;
        bool up = false;
        for (int early = 0; early <= 1; early++) {
          int state = early ? second : first;
          host.t6050_down = !!(state & 1);
          host.t6050_lost = !!(state & 2);
          fail_link = !!(state & 4);
          if (state != 8) {
            if (!up && (early || mode == 3) && !(state & 3)) {
              attempts++;
              up = !fail_link;
            }
            apple_pcie_t6050_unpark_kept(&host, early ? T6050_WAKE_EARLY :
                                                        T6050_WAKE_NOIRQ);
          }
          assert(wakes == attempts && failures == (early && !up));
          assert(irqs == up && !restores && !host.t6050_rescan);
          assert(host.t6050_parked == (up ? 0 : 2));
          assert(host.t6050_cold_lost == (up ? 0 : 2));
          assert(pci_pm_config_unavailable(&sd) == !up);
          assert(pci_pm_config_unavailable(&reader) == !up);
          assert(!pci_pm_config_unavailable(&fn));
          assert(!pci_pm_config_unavailable(&other));
        }
        /* The last early failure disconnected the endpoint. A second
         * device suspend must wait until the late worker replaces it.
         */
        assert(apple_pcie_prepare(NULL) == (up ? 0 : -EBUSY));
        kept_cases++;
      }
    }
  }
  printf("PASS %u kept-port resume sequences\n", kept_cases);
  host.t6050_keep = 0;
  ports[1].cold_rp_state = true;
  /* Mode 5: the link can train in noirq, but the root image and IRQ wait. */
  for (unsigned v = 0; v < 1024; v++) {
    host.t6050_woke = !(v & 1);
    host.t6050_down = !!(v & 2);
    host.t6050_lost = !!(v & 4);
    dark = !!(v & 8);
    host.t6050_keep = v & 16 ? 2 : 0;
    host.t6050_parked = v & 32 ? 0 : 2;
    host.t6050_cold_lost = v & 512 ? 0 : 2;
    host.t6050_cold_noirq = v & 64 ? 0 : 2;
    ports[1].cold_rp_state = !(v & 128);
    fail_link = !!(v & 256);
    host.t6050_rescan = 0;
    wakes = restores = irqs = 0;
    apple_pcie_t6050_train_removed(&host);
    assert(wakes == !(v & ~256U) && !restores && !irqs);
    assert(host.t6050_rescan == (v ? 0 : 2));
    assert(host.t6050_parked == (v && !(v & 32) ? 2 : 0));
    if (!(v & (512 | 128)))
      assert(pci_pm_config_unavailable(&sd));
    apple_pcie_t6050_finish_removed(&host);
    apple_pcie_t6050_finish_removed(&host);
    assert(restores == !v && irqs == !v);
    if (!v)
      assert(!pci_pm_config_unavailable(&sd));
    if (v == 256)
      assert(pci_pm_config_unavailable(&sd));
  }
  ports[1].cold_rp_state = true;
  host.t6050_keep = 0;
  puts("PASS 1024 removed-port wake combinations");
  unsigned checked = 0, matched = 0;
  for (int v = 0; v < 128; v++) {
    host.t6050_woke = !!(v & 1);
    host.t6050_warm_done = !!(v & 2);
    host.t6050_keep_alive = !!(v & 4);
    host.t6050_down = !!(v & 8);
    host.t6050_lost = !!(v & 16);
    host.t6050_retired_fns = (v & 32) ? 6 : 0;
    host.t6050_reset_slot = (v & 64) ? 1 : 0;
    for (int i = 0; i < 256; i++) {
      fn.devfn = i;
      fn.bus = &radio;
      bool control_up = (v & 31) == 3;
      bool same_slot = (i / 8) == ((v >> 6) & 1);
      bool want =
          control_up && same_slot && (v & 32) && (i % 8 == 1 || i % 8 == 2);
      assert(pci_pm_config_unavailable(&fn) == want);
      matched += want;
      fn.bus = &card;
      assert(!pci_pm_config_unavailable(&fn));
      fn.bus = &indirect;
      assert(!pci_pm_config_unavailable(&fn));
      checked += 3;
    }
  }
  for (int mask = 0; mask < 4; mask++) {
    host.t6050_cold_lost = mask;
    for (int saved = 0; saved < 2; saved++) {
      ports[1].cold_rp_state = saved;
      for (int keep = 0; keep < 4; keep++) {
        /* A port kept over the sleep is unreachable while it is still lost. */
        host.t6050_keep = keep;
        assert(pci_pm_config_unavailable(&sd) ==
               ((saved && (mask & 2)) || (keep & mask & 2)));
        assert(pci_pm_config_unavailable(&port) == !!(keep & mask & 1));
        assert(!pci_pm_config_unavailable(&other));
        checked += 3;
      }
      host.t6050_keep = 0;
    }
  }
  printf("PASS %u routing cases, %u matching endpoints, opt-out default "
         "preserved\n",
         checked, matched);

  /* Pre-SMC suspend park: save valid config before parking, skip dead config
   * save, wake kept children in prepare, and recover on aborted suspend.
   */
  struct pci_bus k_root = {}, k_sub = {};
  struct pci_dev k_rp = {.bus = &k_root, .devfn = PCI_DEVFN(1, 0),
                         .subordinate = &k_sub, .present = true};
  struct pci_dev k_ep = {.bus = &k_sub, .devfn = PCI_DEVFN(0, 0),
                         .present = true};
  k_ep.dev.owner = &k_ep;
  k_rp.dev.owner = &k_rp;
  k_root.slot_dev = &k_rp;
  k_sub.slot_dev = &k_ep;
  bridge.bus = &k_root;
  host.hw = &adopted_hw;
  ports[1].pwren = true;
  ports[1].link_failed = false;
  host.t6050_down = host.t6050_lost = false;
  host.t6050_keep = BIT(1);
  host.t6050_keep_early = true;
  host.t6050_parked = host.t6050_cold_lost = host.t6050_replace = 0;
  host.t6050_early_tried = false;
  pm_suspend_target_state = PM_SUSPEND_MEM;
  kept_saves = kept_disconnects = kept_rpm_wakes = kept_slot_refs = 0;
  assert(apple_pcie_prepare(NULL) == 0);
  assert(kept_rpm_wakes == 1 && k_ep.rpm_resumed && kept_slot_refs == 0);
  /* s2idle must not park the kept port in apple_pcie_suspend(). */
  pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
  assert(apple_pcie_suspend(NULL) == 0);
  assert(!host.t6050_parked && !kept_saves);
  /* Deep sleep rechecks L1SS while port is live, then saves and parks. */
  pm_suspend_target_state = PM_SUSPEND_MEM;
  s2r_reinit_on = true;
  hib_rechecks = 0;
  hib_recheck_err = 0;
  assert(apple_pcie_suspend(NULL) == 0);
  assert(hib_rechecks == 1);
  assert(host.t6050_parked == BIT(1) && kept_saves == 2 && !kept_disconnects);
  assert(k_ep.state_saved && k_rp.state_saved && !host.t6050_replace);
  assert(kept_slot_refs == 0);
  /* L1SS recheck failure aborts suspend before parking the kept port. */
  host.t6050_parked = host.t6050_cold_lost = 0;
  k_ep.state_saved = k_rp.state_saved = false;
  kept_saves = 0;
  hib_rechecks = 0;
  hib_recheck_err = -EIO;
  assert(apple_pcie_suspend(NULL) == -EIO);
  assert(hib_rechecks == 1 && !host.t6050_parked && !kept_saves);
  hib_recheck_err = 0;
  assert(apple_pcie_suspend(NULL) == 0);
  assert(host.t6050_parked == BIT(1) && kept_saves == 2);
  /* Aborted suspend (resume_early skipped): apple_pcie_resume() unparks once. */
  wakes = failures = irqs = 0;
  fail_link = false;
  host.t6050_cold_lost = BIT(1);
  assert(apple_pcie_resume(NULL) == 0);
  assert(wakes == 1 && !failures && !host.t6050_parked && host.t6050_early_tried);
  /* Second resume when early already ran and failed does not retry twice. */
  host.t6050_parked = host.t6050_cold_lost = BIT(1);
  wakes = failures = irqs = 0;
  assert(apple_pcie_resume(NULL) == 0);
  assert(wakes == 0 && !failures);
  /* Dead function before park: do not save 0xffffffff, mark disconnected/replace. */
  k_ep.state_saved = k_rp.state_saved = false;
  k_ep.present = false;
  k_ep.error_state = pci_channel_io_normal;
  host.t6050_parked = host.t6050_cold_lost = host.t6050_replace = 0;
  kept_saves = kept_disconnects = 0;
  assert(apple_pcie_suspend(NULL) == 0);
  assert(host.t6050_parked == BIT(1) && kept_saves == 1 && kept_disconnects == 1);
  assert(!k_ep.state_saved && k_rp.state_saved && host.t6050_replace == BIT(1));
  assert(pci_dev_is_disconnected(&k_ep) && kept_slot_refs == 0);
  s2r_reinit_on = false;
  bridge.bus = &root;
  puts("PASS pre-SMC kept-port save/park/wake/abort cases");
}
"""


def function(path, signature):
    source = path.read_text()
    start = source.index(signature)
    return source[start:source.index("\n}", start) + 2] + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=Path(__file__).resolve().parents[5])
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()
    pci = args.source / "drivers/pci"
    source = pci / "controller/pcie-apple-core.c"
    if not source.exists():
        source = pci / "controller/pcie-apple.c"
    host = function(source, "static bool apple_pcie_t6050_config_unavailable(")
    if "apple_pcie_t6050_kept_unreachable(" in host:
        host = function(source, "static bool apple_pcie_t6050_kept_unreachable(") + host
    host += function(source, "static void apple_pcie_t6050_enable_cg(")
    host += function(source, "static void apple_pcie_t6050_disable_cg(")
    host += "\n#undef readl\n#define readl(reg) 1\n"
    cold_up = function(source, "static int apple_pcie_t6050_cold_up(")
    per_port = "port->pwren_on_ms" in cold_up
    prelude = f"#define PER_PORT_DELAY {int(per_port)}\n" + PRELUDE
    host += cold_up
    host += "\n#undef readl\n#define readl(reg) (accesses++, status)\n"
    host += function(source, "static int apple_pcie_t6050_cold_wake(")
    host += function(source, "static void apple_pcie_t6050_train_removed(")
    host += function(source, "static void apple_pcie_t6050_finish_removed(")
    host += function(source, "static int apple_pcie_t6050_save_kept_dev(")
    host += function(source, "static void apple_pcie_t6050_save_kept(")
    host += function(source, "static void apple_pcie_t6050_wake_kept_children(")
    host += function(source, "static void apple_pcie_t6050_park_kept(")
    host += function(source, "static void apple_pcie_t6050_unpark_kept(")
    host += function(source, "static int apple_pcie_prepare(")
    host += function(source, "static int apple_pcie_suspend(")
    host += function(source, "static int apple_pcie_resume(")
    host += function(source, "static void apple_pcie_complete(")
    host += function(args.source / "include/linux/pci.h", "static inline bool pci_dev_is_disconnected(")
    host += REPLACEMENT
    host += function(source, "static void apple_pcie_t6050_kept_recover(")
    host += "\n#undef dev_info\n#define dev_info(...) ((void)0)\n"
    host += COLD
    host += function(source, "static void apple_pcie_t6050_park_cold(")
    host += function(source, "static void apple_pcie_t6050_cold_rescan(")
    host += function(source, "static void apple_pcie_t6050_unpark_cold(")
    host += function(source, "static void apple_pcie_t6050_unpark_work(")
    host += function(source, "static int apple_pcie_t6050_pm_notify(")
    host += PARK_PORT
    host += function(source, "static void apple_pcie_t6050_park_port(")
    core = function(pci / "pci-driver.c", "static bool pci_pm_config_unavailable(")
    mmc = args.source / "drivers/mmc/host"
    core += function(mmc / "sdhci-pci-gli.c", "static int gl9755_get_cd(")
    core += function(mmc / "sdhci-pci-gli.c", "static void gl9755_init_card_detect(")
    core += function(mmc / "sdhci.c", "static void __sdhci_led_deactivate(")
    core += function(mmc / "sdhci.c", "void sdhci_remove_host(")
    core += function(mmc / "sdhci.c", "int sdhci_suspend_host(")
    core += function(mmc / "sdhci-pci-core.c", "static bool sdhci_pci_slot_quiesced(")
    core += function(mmc / "sdhci-pci-core.c", "static int sdhci_pci_suspend_host(")
    core += function(mmc / "sdhci-pci-core.c", "static int sdhci_pci_runtime_suspend(")
    core += function(mmc / "sdhci-pci-core.c", "static int sdhci_pci_runtime_resume(")
    core += function(mmc / "sdhci-pci-core.c", "static void sdhci_pci_remove_slot(")
    with tempfile.TemporaryDirectory() as directory:
        binary = Path(directory) / "resume"
        subprocess.run([args.cc, "-x", "c", "-std=c11", "-Wall", "-Werror", "-O2",
                        "-o", str(binary), "-"], input=prelude + host + core + TESTS,
                       text=True, check=True)
        subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    main()
