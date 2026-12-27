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
struct pci_bus {
  struct pci_dev *self;
};
struct pci_dev {
  struct pci_bus *bus;
  int devfn;
};
struct apple_pcie_port {
  int idx;
  bool cold_rp_state, powered, cold_dart, supports_clkreq;
  unsigned int appclk, phy[1];
};
struct apple_pcie {
  struct apple_pcie_port *t6050_port;
  bool t6050_woke, t6050_warm_done, t6050_keep_alive, t6050_lost, t6050_down;
  unsigned long t6050_cold_lost, t6050_keep, t6050_parked;
  bool t6050_keep_early;
  unsigned long t6050_cold_noirq, t6050_rescan;
  unsigned int t6050_retired_fns, t6050_reset_slot;
};
struct pci_host_bridge {
  struct pci_bus *bus;
  bool (*resume_config_unavailable)(struct pci_host_bridge *, struct pci_dev *);
};
static struct apple_pcie_port ports[] = {{0, false}, {1, true}};
static struct apple_pcie host;
static struct pci_host_bridge bridge;
#define list_for_each_entry(p, head, field) for (p = ports; p < ports + 2; p++)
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
static bool locked, waited;
static unsigned int clock_writes;
#define mutex_lock(x) do { assert(!locked); locked = true; } while (0)
#define mutex_unlock(x) do { assert(locked); locked = false; } while (0)
#define msleep(ms) do { assert(!locked && (ms) == 100); waited = true; } while (0)
#define PORT_APPCLK 0
#define PORT_APPCLK_CGDIS BIT(8)
#define PHY_LANE_CFG 0
#define PHY_LANE_CFG_REFCLKCGEN_B31 BIT(31)
static inline void apple_pcie_port_rmw_clear(struct apple_pcie_port *port, u32 bits, int reg) {
  assert(locked && waited && !irqs && reg == PORT_APPCLK);
  port->appclk &= ~bits;
  clock_writes++;
}
static inline void rmw_set(u32 bits, u32 *reg) {
  assert(locked && waited && !irqs);
  *reg |= bits;
  clock_writes++;
}
#define apple_dart_quiesce_commands(x) assert(0)
#define apple_pcie_t6050_port_park(x, y) assert(0)
static int apple_pcie_t6050_cold_up(struct apple_pcie_port *port, u32 *status) {
  assert(port->idx == 1);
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
"""

TESTS = r"""

int main(void) {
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
  /* A kept reader has no new probe to restore its clock policy. */
  for (unsigned v = 0; v < 24; v++) {
    enum apple_pcie_t6050_wake_phase phase = v / 8;
    bool kept = v & 1, clkreq = v & 2;
    fail_link = v & 4;
    bool gate = kept && clkreq && !fail_link && phase != T6050_WAKE_LATE;
    host.t6050_keep = kept ? 2 : 0;
    host.t6050_parked = host.t6050_cold_lost = 2;
    ports[1].supports_clkreq = clkreq;
    ports[1].appclk = PORT_APPCLK_CGDIS | 1;
    ports[1].phy[0] = 2;
    clock_writes = irqs = 0;
    waited = false;
    assert(apple_pcie_t6050_cold_wake(&host, &ports[1], phase) ==
           (fail_link ? -ENOLINK : 0));
    assert(!locked && clock_writes == (gate ? 2 : 0));
    assert(ports[1].appclk == (gate ? 1 : PORT_APPCLK_CGDIS | 1));
    assert(ports[1].phy[0] == (gate ? PHY_LANE_CFG_REFCLKCGEN_B31 | 2 : 2));
  }
  puts("PASS 24 port clock cases");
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
    host += function(source, "static int apple_pcie_t6050_cold_wake(")
    host += function(source, "static void apple_pcie_t6050_train_removed(")
    host += function(source, "static void apple_pcie_t6050_finish_removed(")
    host += function(source, "static void apple_pcie_t6050_unpark_kept(")
    core = function(pci / "pci-driver.c", "static bool pci_pm_config_unavailable(")
    with tempfile.TemporaryDirectory() as directory:
        binary = Path(directory) / "resume"
        subprocess.run([args.cc, "-x", "c", "-std=c11", "-Wall", "-Werror", "-O2",
                        "-o", str(binary), "-"], input=PRELUDE + host + core + TESTS,
                       text=True, check=True)
        subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    main()
