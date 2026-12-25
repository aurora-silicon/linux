#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the card-reader port logic of pcie-apple.c and apple-dart.c on the host.

The real SD card-detect helpers are cut out of drivers/pci/controller/pcie-apple.c
and the retained-reset DART helpers and sleep gates out of drivers/iommu/apple-dart.c,
then built against a host fixture covering:
  - apple_pcie_sd_work() slot-power decision (6 cases);
  - failed power-up bounded retries with exponential backoff, card-removal
    reset, fresh card-detect IRQ reset, and probe link-failure recovery;
  - apple_pcie_sd_pm_notify() keeping empty slots off across suspend, powering up
    for hibernation prepare, and failure unwind;
  - apple_pcie_sd_power_down() root-port RPM, pci_save_state(), pci_store_saved_state(),
    DART hold/save/quiesce, root-port PM masking/restoration, and T8132 radio port save;
  - apple_pcie_sd_power_up() and apple_pcie_sd_resume_dart(): DART host_resume and
    fallback (-EINVAL -> resume_commands -> state_restore) TLB timeout rollback,
    re-quiescing, preserving recovery state/holds, backoff retry through
    apple_pcie_sd_work(), retry recovery, and subordinate-bus rescan scoping;
  - normal modular unload (CONFIG_PCIE_APPLE=m) of a healthy powered-down SD port;
  - failed restore during modular unload / remove(): handoff to apple-dart, clean
    pcie-apple notifier teardown, sleep rejection with logging and apple-dart
    module pinning across pcie-apple unload, idempotent repeated failures, and
    reprobe recovery.

--mutation NAME rebuilds with one known defect, and the run must then fail:
  empty-kept-up                 an empty slot does not power the port down
  cd-inverted                   the card-detect level is read the wrong way round
  read-error                    a failed card-detect read counts as an empty slot
  no-power-up-retry             a failed power-up with a card present is not retried
  probe-link-fail-ignored       probe link failure with a card in is ignored
  suspend-wakes-empty-slot      suspend prepare wakes an empty powered-down slot
  pm-ignore-restore-err         hibernation prepare ignores a failed power-up
  rp-rpm-fail-continues         power-down continues when root-port RPM get fails
  rp-save-fail-continues        power-down ignores a failed pci_save_state()
  rp-pm-not-masked              power-down leaves root-port pm_cap unmasked while off
  dart-restore-err-ignored      power-up ignores a DART restore failure and rescans
  rescan-root-bus               power-up rescans bridge->bus instead of subordinate bus
  remove-drops-dart             remove drops the DART ref instead of handing to apple-dart
  stopping-allows-suspend       suspend prepare ignores in-flight apple_pcie_sd_stop()
  dart-retain-skips-module-get  apple-dart reset hold fails to pin apple-dart module
  dart-suspend-ignores-hold     apple-dart system suspend ignores port_reset_held
"""

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / "drivers/pci/controller/pcie-apple.c"
RADIO_DRIVER = ROOT / "drivers/pci/controller/pcie-apple-radio.c"
DART_DRIVER = ROOT / "drivers/iommu/apple-dart-core.c"

RADIO_FUNCTIONS = (
    "apple_radio_ports_save",
)

DART_FUNCTIONS = (
    "apple_dart_retain_reset_hold",
    "apple_dart_release_reset_hold",
    "apple_dart_system_suspend",
    "apple_dart_sys_suspend_noirq",
)

PCIE_FUNCTIONS = (
    "apple_pcie_sd_find_dart",
    "apple_pcie_sd_retain_dart",
    "apple_pcie_sd_hold_dart",
    "apple_pcie_sd_restore_rp_pm",
    "apple_pcie_sd_uses_t8132_restore",
    "apple_pcie_sd_power_down",
    "apple_pcie_sd_release_rp",
    "apple_pcie_sd_resume_dart",
    "apple_pcie_sd_power_up",
    "apple_pcie_sd_work",
    "apple_pcie_sd_cd_irq",
    "apple_pcie_sd_pm_notify",
    "apple_pcie_sd_pm_nb_sync_locked",
    "apple_pcie_sd_list",
    "apple_pcie_sd_unlist",
    "apple_pcie_sd_stop_begin",
    "apple_pcie_sd_stop_end",
    "apple_pcie_sd_start",
    "apple_pcie_sd_stop",
)

MUTATIONS = {
    "empty-kept-up": ("\toff = !present;\n", "\toff = false;\n"),
    "cd-inverted": ("\toff = !present;\n", "\toff = present;\n"),
    "read-error": ("\tif (present < 0)\n\t\treturn;\n", "\tif (present < 0)\n\t\tpresent = 0;\n"),
    "no-power-up-retry": (
        "\tif (port->sd_retries < APPLE_PCIE_SD_POWER_UP_RETRIES) {\n",
        "\tif (false && port->sd_retries < APPLE_PCIE_SD_POWER_UP_RETRIES) {\n",
    ),
    "probe-link-fail-ignored": (
        "\tif (!port->sd_off && !link_down) {\n",
        "\t(void)link_down;\n\tif (!port->sd_off) {\n",
    ),
    "suspend-wakes-empty-slot": (
        "\t\t\tif (action == PM_HIBERNATION_PREPARE && port->sd_off) {\n",
        "\t\t\tif (port->sd_off) {\n",
    ),
    "pm-ignore-restore-err": (
        "\t\t\tif (action == PM_HIBERNATION_PREPARE && port->sd_off) {\n"
        "\t\t\t\tret = apple_pcie_sd_power_up(port->pcie, port);\n"
        "\t\t\t\tif (ret)\n"
        "\t\t\t\t\tbreak;\n"
        "\t\t\t}\n",
        "\t\t\tif (action == PM_HIBERNATION_PREPARE && port->sd_off)\n"
        "\t\t\t\tapple_pcie_sd_power_up(port->pcie, port);\n",
    ),
    "rp-rpm-fail-continues": (
        "\t\tret = pm_runtime_resume_and_get(&rp->dev);\n"
        "\t\tif (ret < 0) {\n"
        "\t\t\tpci_dev_put(rp);\n"
        "\t\t\tpci_unlock_rescan_remove();\n"
        "\t\t\tdev_warn(pcie->dev,\n"
        "\t\t\t\t \"port %pOF: could not hold root port (%d), reader stays powered\\n\",\n"
        "\t\t\t\t port->np, ret);\n"
        "\t\t\treturn;\n"
        "\t\t}\n"
        "\t\tport->sd_rp_held = pci_dev_get(rp);\n"
        "\t}\n"
        "\t/* The port's reset takes the root port's config too: kept across sleeps for power-up. */\n"
        "\tret = pci_save_state(port->sd_rp_held);\n"
        "\tif (ret) {\n"
        "\t\tapple_pcie_sd_release_rp(port);\n"
        "\t\tpci_dev_put(rp);\n"
        "\t\tpci_unlock_rescan_remove();\n"
        "\t\tdev_warn(pcie->dev,\n"
        "\t\t\t \"port %pOF: could not save root port state (%d), reader stays powered\\n\",\n"
        "\t\t\t port->np, ret);\n"
        "\t\treturn;\n"
        "\t}\n",
        "\t\tif (pm_runtime_resume_and_get(&rp->dev) >= 0)\n"
        "\t\t\tport->sd_rp_held = pci_dev_get(rp);\n"
        "\t}\n"
        "\tif (port->sd_rp_held)\n"
        "\t\tpci_save_state(port->sd_rp_held);\n",
    ),
    "rp-save-fail-continues": (
        "\tret = pci_save_state(port->sd_rp_held);\n"
        "\tif (ret) {\n"
        "\t\tapple_pcie_sd_release_rp(port);\n"
        "\t\tpci_dev_put(rp);\n"
        "\t\tpci_unlock_rescan_remove();\n"
        "\t\tdev_warn(pcie->dev,\n"
        "\t\t\t \"port %pOF: could not save root port state (%d), reader stays powered\\n\",\n"
        "\t\t\t port->np, ret);\n"
        "\t\treturn;\n"
        "\t}\n",
        "\tpci_save_state(port->sd_rp_held);\n",
    ),
    "rp-pm-not-masked": (
        "\t\trp->pm_cap = 0;\n",
        "\t\t/* unmasked */\n",
    ),
    "dart-restore-err-ignored": (
        "\tif (port->sd_dart) {\n"
        "\t\tret = apple_pcie_sd_resume_dart(port->sd_dart);\n"
        "\t\tif (ret) {\n"
        "\t\t\tmutex_lock(&pcie->lock);\n"
        "\t\t\tapple_pcie_sd_port_off(pcie, port);\n"
        "\t\t\tmutex_unlock(&pcie->lock);\n"
        "\t\t\tdev_err(pcie->dev,\n"
        "\t\t\t\t\"port %pOF: reader DART restore failed (%d); keeping reader off\\n\",\n"
        "\t\t\t\tport->np, ret);\n"
        "\t\t\treturn ret;\n"
        "\t\t}\n"
        "\t}\n",
        "\tif (port->sd_dart)\n"
        "\t\tapple_pcie_sd_resume_dart(port->sd_dart);\n",
    ),
    "rescan-root-bus": (
        "\tif (port->sd_rp_held && port->sd_rp_held->subordinate)\n"
        "\t\tpci_rescan_bus(port->sd_rp_held->subordinate);\n"
        "\telse if (bridge->bus)\n"
        "\t\tpci_rescan_bus(bridge->bus);\n",
        "\tif (bridge->bus)\n"
        "\t\tpci_rescan_bus(bridge->bus);\n",
    ),
    "remove-drops-dart": (
        "\tret = apple_dart_retain_reset_hold(dart);\n",
        "\tret = 0;\n",
    ),
    "stopping-allows-suspend": (
        "\t\tif (apple_pcie_sd_stopping) {\n"
        "\t\t\tmutex_unlock(&apple_pcie_sd_lock);\n"
        "\t\t\treturn notifier_from_errno(-EBUSY);\n"
        "\t\t}\n",
        "\t\t(void)apple_pcie_sd_stopping;\n",
    ),
    "dart-retain-skips-module-get": (
        "\tif (!try_module_get(THIS_MODULE)) {\n"
        "\t\tmutex_unlock(&apple_dart_port_reset_lock);\n"
        "\t\treturn -ENODEV;\n"
        "\t}\n",
        "\t(void)THIS_MODULE;\n",
    ),
    "dart-suspend-ignores-hold": (
        "\tif (READ_ONCE(dart->port_reset_held)) {\n"
        "\t\tdev_err(dev, \"refusing suspend: PCIe port still held in reset after failed restore\\n\");\n"
        "\t\treturn -EBUSY;\n"
        "\t}\n"
        "\tif (dart->pmp_sleep_managed && READ_ONCE(dart->pmp_wake_gated))\n",
        "\tif (dart->pmp_sleep_managed && READ_ONCE(dart->pmp_wake_gated))\n",
    ),
    "link-failed-skips-park": (
        "\tif (!port->sd_off) {\n"
        "\t\tapple_pcie_sd_power_down(port->pcie, port);\n",
        "\tif (!port->sd_off && !READ_ONCE(port->link_failed)) {\n"
        "\t\tapple_pcie_sd_power_down(port->pcie, port);\n",
    ),
    "intmask-not-restored": (
        "\tif (restored_t8132)\n"
        "\t\tapple_pcie_port_writel(port, port->saved_intmask, PORT_INTMSK);\n",
        "\t(void)restored_t8132;\n",
    ),
    "radio-save-clobbers-sd-off": (
        "\t\tif (port->sd_off) {\n"
        "\t\t\to->up = false;\n"
        "\t\t\tcontinue;\n"
        "\t\t}\n",
        "\t\t/* clobber */\n",
    ),
    "limits-before-reset": (
        "\t\tapple_pcie_t8132_port_routes(port);\n"
        "\t}\n"
        "\tif (port->pwren_gpio) {\n"
        "\t\tret = gpiod_set_value_cansleep(port->pwren_gpio, 1);\n"
        "\t\tif (ret)\n"
        "\t\t\tgoto off;\n"
        "\t\tmsleep(pcie->hw->pwren_on_ms ?: 100);\n"
        "\t}\n"
        "\t/*\n"
        "\t * As probe does: the endpoint reset, then training with its endpoint-reset retries.\n"
        "\t * PORT_PERST_OFF resets the root-port DBI core, so apply the T8132 RC tunables and\n"
        "\t * link limits after each reset once PORT_STATUS_READY is set.\n"
        "\t */\n"
        "\tret = apple_pcie_port_reset_endpoint(pcie, port);\n"
        "\tfor (attempt = 0; !ret; attempt++) {\n"
        "\t\tif (t8132_restore)\n"
        "\t\t\tapple_pcie_t8132_port_limits(port);\n",
        "\t\tapple_pcie_t8132_port_limits(port);\n"
        "\t\tapple_pcie_t8132_port_routes(port);\n"
        "\t}\n"
        "\tif (port->pwren_gpio) {\n"
        "\t\tret = gpiod_set_value_cansleep(port->pwren_gpio, 1);\n"
        "\t\tif (ret)\n"
        "\t\t\tgoto off;\n"
        "\t\tmsleep(pcie->hw->pwren_on_ms ?: 100);\n"
        "\t}\n"
        "\tret = apple_pcie_port_reset_endpoint(pcie, port);\n"
        "\tfor (attempt = 0; !ret; attempt++) {\n"
        "\t\t(void)t8132_restore;\n",
    ),
}

FIXTURE = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int irqreturn_t;
#define IRQ_HANDLED 1

#define __maybe_unused __attribute__((unused))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define BIT(n) (1U << (n))
#define FIELD_GET(m, v) (((v) & (m)) >> __builtin_ctz(m))
#define PORT_LTSSMCTL 0x00080
#define PORT_LTSSMCTL_START BIT(0)
#define PORT_INTSTAT 0x00100
#define PORT_INTMSK 0x00104
#define PORT_MSICFG 0x00124
#define PORT_MSIBASE 0x00128
#define PORT_LINKSTS 0x00208
#define PORT_LINKSTS_UP BIT(0)
#define PORT_STATUS 0x00804
#define PORT_STATUS_READY BIT(0)
#define PORT_PERST_OFF BIT(0)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define for_each_set_bit(bit, addr, size) \
	for ((bit) = 0; (bit) < (int)(size); (bit)++) \
		if (((addr)[0] >> (bit)) & 1UL)
#define LINK_RESET_RETRIES 3
#define USEC_PER_MSEC 1000
#define PCI_EXP_LNKSTA 0x12
#define PCI_EXP_LNKSTA_CLS 0x000f
#define PCI_EXP_LNKSTA_NLW 0x03f0
#define PCI_D0 0
#define PCI_D3cold 4
#define APPLE_PCIE_SD_DEBOUNCE_MS 200
#define APPLE_PCIE_SD_POWER_UP_RETRIES 3
#define APPLE_PCIE_SD_RETRY_BASE_MS 500
#define PCI_DEVFN(slot, func) ((((slot) & 0x1f) << 3) | ((func) & 0x07))
#define PCI_DEVID(bus, devfn) ((((u32)(bus)) << 8) | (devfn))

static inline void *ERR_PTR(long err) { return (void *)(intptr_t)err; }
static inline long PTR_ERR(const void *p) { return (long)(intptr_t)p; }
static inline bool IS_ERR(const void *p) { return (uintptr_t)p >= (uintptr_t)-4095L; }
static inline bool IS_ERR_OR_NULL(const void *p) { return !p || IS_ERR(p); }

#define NOTIFY_OK 0x0001
#define NOTIFY_STOP_MASK 0x8000
static inline int notifier_from_errno(int err)
{
	if (err)
		return NOTIFY_STOP_MASK | (NOTIFY_OK - err);
	return NOTIFY_OK;
}
static inline int notifier_to_errno(int ret)
{
	ret &= ~NOTIFY_STOP_MASK;
	return ret > NOTIFY_OK ? NOTIFY_OK - ret : 0;
}

#define PM_HIBERNATION_PREPARE 0x0001
#define PM_POST_HIBERNATION    0x0002
#define PM_SUSPEND_PREPARE     0x0003
#define PM_POST_SUSPEND        0x0004
#define PM_SUSPEND_TO_IDLE     1

struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)
static inline void INIT_LIST_HEAD(struct list_head *list)
{
	list->next = list;
	list->prev = list;
}
static inline bool list_empty(const struct list_head *head)
{
	return head->next == head;
}
static inline void __list_add(struct list_head *n, struct list_head *prev, struct list_head *next)
{
	next->prev = n;
	n->next = next;
	n->prev = prev;
	prev->next = n;
}
static inline void list_add_tail(struct list_head *n, struct list_head *head)
{
	__list_add(n, head->prev, head);
}
static inline void list_del_init(struct list_head *entry)
{
	entry->next->prev = entry->prev;
	entry->prev->next = entry->next;
	INIT_LIST_HEAD(entry);
}
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_first_entry(ptr, type, member) list_entry((ptr)->next, type, member)
#define list_next_entry(pos, member) list_entry((pos)->member.next, typeof(*(pos)), member)
#define list_entry_is_head(pos, head, member) (&(pos)->member == (head))
#define list_for_each_entry(pos, head, member) \
	for (pos = list_first_entry(head, typeof(*pos), member); \
	     !list_entry_is_head(pos, head, member); \
	     pos = list_next_entry(pos, member))
#define list_for_each_entry_safe_reverse(pos, n, head, member) \
	for (pos = list_entry((head)->prev, typeof(*pos), member), \
	     n = list_entry(pos->member.prev, typeof(*pos), member); \
	     !list_entry_is_head(pos, head, member); \
	     pos = n, n = list_entry(n->member.prev, typeof(*pos), member))

struct mutex { int locked; };
static inline void mutex_lock(struct mutex *m) { assert(!m->locked); m->locked = 1; }
static inline void mutex_unlock(struct mutex *m) { assert(m->locked); m->locked = 0; }

struct device_node { int refs; };
static void of_node_put(struct device_node *np) { if (np) { assert(np->refs > 0); np->refs--; } }

struct device_driver { const char *name; };
struct device {
	struct device_node *of_node;
	struct device_driver *driver;
	void *drvdata;
	int dev_refs;
	int rpm_refs;
	int rpm_get_ret;
};
struct platform_device { struct device dev; };
struct platform_driver { struct device_driver driver; };
struct of_phandle_args { struct device_node *np; };
struct notifier_block { int unused; };

static void *dev_get_drvdata(const struct device *dev) { return dev->drvdata; }
static struct device *get_device(struct device *dev)
{
	if (dev)
		dev->dev_refs++;
	return dev;
}
static void put_device(struct device *dev)
{
	if (dev) {
		assert(dev->dev_refs > 0);
		dev->dev_refs--;
	}
}

struct work_struct { int unused; };
struct delayed_work {
	struct work_struct work;
	int queued;
	int cancelled;
	unsigned long last_delay;
};
static struct delayed_work *to_delayed_work(struct work_struct *w)
{
	return container_of(w, struct delayed_work, work);
}
static int system_freezable_wq_val;
#define system_freezable_wq (&system_freezable_wq_val)
static unsigned long msecs_to_jiffies(unsigned int m) { return m; }
static bool mod_delayed_work(void *wq, struct delayed_work *dw, unsigned long delay)
{
	(void)wq;
	dw->queued++;
	dw->last_delay = delay;
	return true;
}
static bool queue_delayed_work(void *wq, struct delayed_work *dw, unsigned long delay)
{
	(void)wq;
	dw->queued++;
	dw->last_delay = delay;
	return true;
}
static bool cancel_delayed_work_sync(struct delayed_work *dw)
{
	dw->cancelled++;
	return true;
}

struct gpio_desc { int level; int set_ret; };
static int gpiod_get_value_cansleep(struct gpio_desc *d) { return d->level; }
static int gpiod_set_value_cansleep(struct gpio_desc *d, int v)
{
	if (d->set_ret)
		return d->set_ret;
	d->level = v;
	return 0;
}
static void msleep(unsigned int ms) { (void)ms; }

struct pci_bus {
	unsigned char number;
	struct list_head devices;
};
struct pci_saved_state { int dummy; };
struct pci_dev {
	struct device dev;
	struct pci_bus *subordinate;
	struct list_head bus_list;
	u8 pm_cap;
	u8 pme_support;
	bool bridge_d3;
	int current_state;
	int save_ret;
	int save_calls;
	int restore_calls;
	int set_power_calls;
	int removed;
};
struct pci_host_bridge {
	struct pci_bus *bus;
	struct apple_pcie *pcie;
};

struct hw_info {
	u32 port_perst;
	u32 port_msimap;
	u32 port_msiaddr;
	u32 port_msiaddr_hi;
	bool t8132_sleep;
	unsigned int pwren_on_ms;
};

struct apple_pcie {
	struct device *dev;
	const struct hw_info *hw;
	bool t8132_sleep;
	void *radio;
	struct mutex lock;
	struct list_head ports;
	struct pci_host_bridge bridge;
};

struct apple_pcie_port {
	struct apple_pcie *pcie;
	struct device_node *np;
	unsigned char *base;
	void *phy;
	u32 idx;
	u32 linksts;
	bool link_failed;
	u32 saved_intmask;
	unsigned long sid_map[1];
	unsigned int sid_map_sz;
	u32 saved_rid2sid[16];
	struct list_head entry;
	struct gpio_desc *pwren_gpio;
	struct gpio_desc *card_detect;
	int sd_irq;
	bool sd_started;
	bool sd_asleep;
	struct delayed_work sd_work;
	struct list_head sd_entry;
	bool sd_off;
	bool sd_lost_power;
	unsigned int sd_retries;
	struct pci_dev *sd_rp_held;
	struct pci_saved_state *sd_rp_state;
	u8 sd_rp_pm_cap;
	u8 sd_rp_pme_support;
	bool sd_rp_bridge_d3;
	bool sd_rp_pm_saved;
	struct device *sd_dart;
	int power_up_ret;
	int power_up_calls;
};

struct module {
	int refs;
	bool going;
};
static struct module pcie_module;
static struct module dart_module;
static inline __attribute__((unused)) bool try_module_get(struct module *m)
{
	if (m->going)
		return false;
	m->refs++;
	return true;
}
static inline __attribute__((unused)) void module_put(struct module *m)
{
	assert(m->refs > 0);
	m->refs--;
}
static int try_stop_module(struct module *m)
{
	if (m->refs != 0)
		return -EWOULDBLOCK;
	m->going = true;
	return 0;
}

static LIST_HEAD(apple_pcie_sd_ports);
static struct mutex apple_pcie_sd_lock;
static bool apple_pcie_sd_sleeping;
static unsigned int apple_pcie_sd_stopping;
static struct mutex apple_pcie_sd_nb_lock;
static bool apple_pcie_sd_pm_nb_registered;
static struct mutex apple_dart_port_reset_lock;

static struct notifier_block apple_pcie_sd_pm_nb;
static bool pm_nb_registered;
static int pm_nb_reg_calls;
static int pm_nb_unreg_calls;
static int register_pm_notifier(struct notifier_block *nb)
{
	assert(nb == &apple_pcie_sd_pm_nb);
	assert(!pm_nb_registered);
	pm_nb_registered = true;
	pm_nb_reg_calls++;
	return 0;
}
static int unregister_pm_notifier(struct notifier_block *nb)
{
	assert(nb == &apple_pcie_sd_pm_nb);
	assert(pm_nb_registered);
	pm_nb_registered = false;
	pm_nb_unreg_calls++;
	return 0;
}

static int irq_disabled_depth[8];
static int irq_disable_calls[8];
static int irq_enable_calls[8];
static void disable_irq(int irq) { irq_disabled_depth[irq]++; irq_disable_calls[irq]++; }
static void enable_irq(int irq)
{
	assert(irq_disabled_depth[irq] > 0);
	irq_disabled_depth[irq]--;
	irq_enable_calls[irq]++;
}

static int rescan_locked;
static void pci_lock_rescan_remove(void) { assert(!rescan_locked); rescan_locked = 1; }
static void pci_unlock_rescan_remove(void) { assert(rescan_locked); rescan_locked = 0; }

static struct pci_host_bridge *pci_host_bridge_from_priv(struct apple_pcie *pcie)
{
	return &pcie->bridge;
}

static struct pci_dev *slot_rp;
static struct pci_dev *pci_get_slot(struct pci_bus *bus, unsigned int devfn)
{
	(void)bus; (void)devfn;
	if (!slot_rp)
		return NULL;
	slot_rp->dev.dev_refs++;
	return slot_rp;
}
static struct pci_dev *pci_dev_get(struct pci_dev *dev)
{
	if (dev)
		dev->dev.dev_refs++;
	return dev;
}
static void pci_dev_put(struct pci_dev *dev)
{
	if (dev) {
		assert(dev->dev.dev_refs > 0);
		dev->dev.dev_refs--;
	}
}
static int pci_save_state(struct pci_dev *dev)
{
	dev->save_calls++;
	return dev->save_ret;
}
static void pci_restore_state(struct pci_dev *dev)
{
	dev->restore_calls++;
}
static int pci_set_power_state(struct pci_dev *dev, int state)
{
	dev->set_power_calls++;
	dev->current_state = state;
	return 0;
}
static int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val)
{
	(void)dev; (void)pos;
	*val = 0x0011;
	return 0;
}
static int rescan_calls;
static struct pci_bus *last_rescan_bus;
static unsigned int pci_rescan_bus(struct pci_bus *bus)
{
	rescan_calls++;
	last_rescan_bus = bus;
	return 0;
}
static bool fail_store_saved_state;
static struct pci_saved_state *pci_store_saved_state(struct pci_dev *dev)
{
	(void)dev;
	if (fail_store_saved_state)
		return NULL;
	return calloc(1, sizeof(struct pci_saved_state));
}
static int pci_load_and_free_saved_state(struct pci_dev *dev, struct pci_saved_state **state)
{
	(void)dev;
	free(*state);
	*state = NULL;
	return 0;
}
static void kfree(const void *p) { free((void *)p); }
struct apple_radio_port {
	struct apple_pcie_port *port;
	bool up;
	u32 msi[32];
	u32 msicfg;
	u32 msibase;
	u32 msiaddr;
	u32 msiaddr_hi;
};

struct apple_radio_sleep {
	struct apple_pcie *pcie;
	unsigned int nothers;
	struct apple_radio_port other[2];
};

static u32 port_rid2sid_offset(struct apple_pcie_port *port, int idx)
{
	(void)port;
	return 0x400 + 4 * (u32)idx;
}

static int op_seq;
static int reset_ep_calls, last_reset_ep_seq;
static int last_limits_seq, last_ltssm_start_seq;
static int intmask_write_calls, last_intmask_write_seq;
static int last_irq_enable_seq;
static int poll_link_fail_count;
static int t8132_save_calls;
static int t8132_clock_calls, t8132_limits_calls, t8132_routes_calls;
static int t8132_clock_ret;
static void apple_pcie_t8132_save_port(struct apple_pcie_port *port)
{
	(void)port;
	t8132_save_calls++;
}
static int apple_pcie_t8132_port_clock(struct apple_pcie_port *port)
{
	t8132_clock_calls++;
	if (!t8132_clock_ret && port->base)
		*(u32 *)(port->base + PORT_INTMSK) = 0xffffffffU;
	return t8132_clock_ret;
}
static void apple_pcie_t8132_port_limits(struct apple_pcie_port *port)
{
	(void)port;
	t8132_limits_calls++;
	last_limits_seq = ++op_seq;
}
static void apple_pcie_t8132_port_routes(struct apple_pcie_port *port)
{
	(void)port;
	t8132_routes_calls++;
}
static int dart_state_save_calls;
static int dart_quiesce_calls;
static int dart_host_resume_calls, dart_resume_cmds_calls, dart_state_restore_calls;
static int dart_host_resume_ret, dart_resume_cmds_ret, dart_state_restore_ret;
static int apple_dart_state_save(struct device *dev)
{
	(void)dev;
	dart_state_save_calls++;
	return 0;
}
static int apple_dart_quiesce_commands(struct device *dev)
{
	(void)dev;
	dart_quiesce_calls++;
	return 0;
}
static int apple_dart_host_resume(struct device *dev)
{
	(void)dev;
	dart_host_resume_calls++;
	return dart_host_resume_ret;
}
static int apple_dart_resume_commands(struct device *dev)
{
	(void)dev;
	dart_resume_cmds_calls++;
	return dart_resume_cmds_ret;
}
static int apple_dart_state_restore(struct device *dev)
{
	(void)dev;
	dart_state_restore_calls++;
	return dart_state_restore_ret;
}
static void pci_stop_and_remove_bus_device(struct pci_dev *dev)
{
	dev->removed++;
	list_del_init(&dev->bus_list);
}

static int pm_runtime_resume_and_get(struct device *dev)
{
	if (dev->rpm_get_ret < 0)
		return dev->rpm_get_ret;
	dev->rpm_refs++;
	return 0;
}
static int pm_runtime_put(struct device *dev)
{
	assert(dev->rpm_refs > 0);
	dev->rpm_refs--;
	return 0;
}

struct apple_dart_hw { u32 tcr_bypass; };
struct apple_dart {
	const struct apple_dart_hw *hw;
	bool live_mtp;
	bool live_mtp_sleep;
	bool sleep_passthrough_failed;
	bool restore_resume_pending;
	bool hib_live_restored;
	bool port_reset_held;
	bool cio_sleep;
	bool pmp_sleep_managed;
	bool pmp_wake_gated;
	bool m5_sleep_owner;
	bool display_dark;
	bool v27_noirq_skip;
};
static struct platform_driver apple_dart_driver = { .driver = { .name = "apple-dart" } };
static struct apple_dart_hw dart_hw = { .tcr_bypass = 0x100 };
static struct apple_dart dart_state;

static bool fw_sleep;
static int pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
static int dart_force_suspend_calls;
static bool pm_suspend_via_firmware(void) { return fw_sleep; }
static int pm_runtime_force_suspend(struct device *dev)
{
	(void)dev;
	dart_force_suspend_calls++;
	return 0;
}
static u32 apple_dart_readl(struct apple_dart *dart, u32 reg)
{
	(void)reg;
	return dart->hw->tcr_bypass;
}
#define DART_TCR(d, s) ((u32)(s))
static void device_set_awake_path(struct device *dev) { (void)dev; }

static struct device_node dart_np;
static struct platform_device dart_pdev;
static int iommu_map_ret;
static bool iommu_has_dart = true;
static int of_map_iommu_id(struct device_node *np, u32 id, struct of_phandle_args *args)
{
	(void)np; (void)id;
	if (iommu_map_ret)
		return iommu_map_ret;
	if (iommu_has_dart) {
		dart_np.refs++;
		args->np = &dart_np;
	}
	return 0;
}
static struct platform_device *of_find_device_by_node(struct device_node *np)
{
	if (np != &dart_np)
		return NULL;
	dart_pdev.dev.dev_refs++;
	return &dart_pdev;
}

static int err_logs;
static int warn_logs;
#define dev_err(dev, fmt, ...) do { (void)(dev); err_logs++; } while (0)
#define dev_warn(dev, fmt, ...) do { (void)(dev); warn_logs++; } while (0)
#define dev_info(dev, fmt, ...) do { (void)(dev); } while (0)
#define dev_dbg(dev, fmt, ...) do { (void)(dev); } while (0)

static u32 port_regs[0x1000 / 4];
static unsigned int link_up_timeout = 100;
static int reset_ep_ret;
static int poll_link_ret;
static int port_irq_enable_calls;
static int sleep_port_up_calls;

#define readl_relaxed_poll_timeout(addr, val, cond, sleep_us, timeout_us) ({ \
	int __poll_rc; \
	(void)(sleep_us); (void)(timeout_us); \
	(val) = *(u32 *)(addr); \
	if (poll_link_fail_count > 0) { \
		poll_link_fail_count--; \
		__poll_rc = -ETIMEDOUT; \
	} else { \
		__poll_rc = poll_link_ret ? poll_link_ret : ((cond) ? 0 : -ETIMEDOUT); \
	} \
	__poll_rc; \
})

static int apple_pcie_port_reset_endpoint(struct apple_pcie *pcie,
					  struct apple_pcie_port *port)
{
	(void)pcie; (void)port;
	reset_ep_calls++;
	last_reset_ep_seq = ++op_seq;
	return reset_ep_ret;
}
static void apple_pcie_port_enable_irq(struct apple_pcie_port *port)
{
	(void)port;
	port_irq_enable_calls++;
	last_irq_enable_seq = ++op_seq;
}
static void apple_sleep_apcie_port_up(u32 idx)
{
	(void)idx;
	sleep_port_up_calls++;
}

static u32 apple_pcie_port_readl(struct apple_pcie_port *port, u32 reg)
{
	if (reg == PORT_LINKSTS)
		return port->linksts;
	assert(port->base != NULL);
	return *(u32 *)(port->base + reg);
}
static void apple_pcie_port_writel(struct apple_pcie_port *port, u32 val, u32 reg)
{
	assert(port->base != NULL);
	*(u32 *)(port->base + reg) = val;
	if (reg == PORT_LTSSMCTL && (val & PORT_LTSSMCTL_START))
		last_ltssm_start_seq = ++op_seq;
	if (reg == PORT_INTMSK) {
		intmask_write_calls++;
		last_intmask_write_seq = ++op_seq;
	}
}

static int downs, ups;
static bool stub_power_down;
static bool use_real_power_up;
static void (*power_up_hook)(struct apple_pcie_port *port);
static void apple_pcie_sd_port_off(struct apple_pcie *pcie, struct apple_pcie_port *port)
{
	(void)pcie;
	port->link_failed = true;
	port->sd_off = true;
}
static void apple_pcie_sd_pm_nb_sync_locked(void);
static void apple_pcie_sd_release_rp(struct apple_pcie_port *port);
static int apple_pcie_sd_pm_notify(struct notifier_block *nb, unsigned long action, void *data);
int apple_dart_retain_reset_hold(struct device *dev);
void apple_dart_release_reset_hold(struct device *dev);
static int system_prepare(unsigned long action)
{
	if (!pm_nb_registered)
		return NOTIFY_OK;
	return apple_pcie_sd_pm_notify(&apple_pcie_sd_pm_nb, action, NULL);
}
static int real_apple_pcie_sd_power_up(struct apple_pcie *pcie, struct apple_pcie_port *port);
static int apple_pcie_sd_power_up(struct apple_pcie *pcie, struct apple_pcie_port *port)
{
	ups++;
	port->power_up_calls++;
	if (power_up_hook)
		power_up_hook(port);
	if (use_real_power_up)
		return real_apple_pcie_sd_power_up(pcie, port);
	if (port->power_up_ret) {
		apple_pcie_sd_port_off(pcie, port);
		return port->power_up_ret;
	}
	port->link_failed = false;
	port->sd_off = false;
	port->sd_lost_power = false;
	port->linksts = PORT_LINKSTS_UP;
	if (port->sd_dart)
		apple_dart_release_reset_hold(port->sd_dart);
	apple_pcie_sd_release_rp(port);
	return 0;
}
static void real_apple_pcie_sd_power_down(struct apple_pcie *pcie, struct apple_pcie_port *port);
static void apple_pcie_sd_power_down(struct apple_pcie *pcie, struct apple_pcie_port *port)
{
	downs++;
	if (stub_power_down) {
		apple_pcie_sd_port_off(pcie, port);
		return;
	}
	real_apple_pcie_sd_power_down(pcie, port);
}
"""

TESTS = r"""
static const struct hw_info test_hw = {
	.port_perst = 0x82c,
	.port_msimap = 0x200,
	.port_msiaddr = 0x168,
	.port_msiaddr_hi = 0x16c,
	.t8132_sleep = true,
};

static void reset_globals(void)
{
	INIT_LIST_HEAD(&apple_pcie_sd_ports);
	apple_pcie_sd_lock.locked = 0;
	apple_pcie_sd_nb_lock.locked = 0;
	apple_dart_port_reset_lock.locked = 0;
	apple_pcie_sd_sleeping = false;
	apple_pcie_sd_stopping = 0;
	apple_pcie_sd_pm_nb_registered = false;
	pm_nb_registered = false;
	pm_nb_reg_calls = pm_nb_unreg_calls = 0;
	pcie_module = (struct module){0};
	dart_module = (struct module){0};
	fw_sleep = false;
	dart_force_suspend_calls = 0;
	dart_state_save_calls = dart_quiesce_calls = 0;
	dart_host_resume_calls = dart_resume_cmds_calls = dart_state_restore_calls = 0;
	dart_host_resume_ret = dart_resume_cmds_ret = dart_state_restore_ret = 0;
	t8132_save_calls = 0;
	t8132_clock_calls = t8132_limits_calls = t8132_routes_calls = 0;
	t8132_clock_ret = 0;
	op_seq = 0;
	reset_ep_calls = last_reset_ep_seq = 0;
	last_limits_seq = last_ltssm_start_seq = 0;
	intmask_write_calls = last_intmask_write_seq = 0;
	last_irq_enable_seq = 0;
	poll_link_fail_count = 0;
	rescan_calls = 0;
	last_rescan_bus = NULL;
	reset_ep_ret = poll_link_ret = 0;
	port_irq_enable_calls = sleep_port_up_calls = 0;
	fail_store_saved_state = false;
	power_up_hook = NULL;
	rescan_locked = 0;
	downs = ups = 0;
	err_logs = warn_logs = 0;
	stub_power_down = false;
	use_real_power_up = false;
	for (unsigned int i = 0; i < sizeof(port_regs) / sizeof(port_regs[0]); i++)
		port_regs[i] = 0;
	slot_rp = NULL;
	iommu_map_ret = 0;
	iommu_has_dart = true;
	dart_np = (struct device_node){0};
	dart_state = (struct apple_dart){ .hw = &dart_hw };
	dart_pdev = (struct platform_device){
		.dev = {
			.driver = &apple_dart_driver.driver,
			.drvdata = &dart_state,
		},
	};
	for (int i = 0; i < 8; i++)
		irq_disabled_depth[i] = irq_disable_calls[i] = irq_enable_calls[i] = 0;
}

static void test_work_decisions(void)
{
	static struct apple_pcie pcie;
	static struct gpio_desc cd;
	static struct apple_pcie_port port;
	/* level: 1 card, 0 empty, -5 read error; state -> expected downs, ups */
	const struct { int level; bool off; int down, up; } c[] = {
		{ 0, false, 1, 0 },	/* empty, up -> down */
		{ 0, true, 0, 0 },	/* already down */
		{ 1, true, 0, 1 },	/* card in while down -> up */
		{ 1, false, 0, 0 },	/* card, up: nothing */
		{ -5, false, 0, 0 },	/* unreadable line: leave it */
		{ -5, true, 0, 0 },
	};

	reset_globals();
	stub_power_down = true;
	port = (struct apple_pcie_port){
		.pcie = &pcie, .card_detect = &cd, .linksts = PORT_LINKSTS_UP,
	};
	for (unsigned int i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		downs = ups = 0;
		cd.level = c[i].level;
		port.sd_off = c[i].off;
		port.link_failed = c[i].off;
		apple_pcie_sd_work(&port.sd_work.work);
		if (downs != c[i].down || ups != c[i].up) {
			printf("work case %u: level %d off %d -> down %d up %d\n",
			       i, c[i].level, c[i].off, downs, ups);
			assert(0);
		}
	}
}

static void test_power_up_retries(void)
{
	struct device host_dev = {0};
	struct device_node port_np = { .refs = 1 };
	struct apple_pcie pcie = { .dev = &host_dev, .hw = &test_hw };
	struct gpio_desc cd = { .level = 1 };
	struct apple_pcie_port port;

	/* 1. Failed power-up schedules bounded retries with exponential backoff */
	reset_globals();
	stub_power_down = true;
	port = (struct apple_pcie_port){
		.pcie = &pcie, .np = &port_np, .card_detect = &cd,
		.sd_off = true, .link_failed = true, .power_up_ret = -ETIMEDOUT,
	};
	apple_pcie_sd_work(&port.sd_work.work);
	assert(ups == 1 && port.sd_off && port.sd_retries == 1);
	assert(port.sd_work.queued == 1 && port.sd_work.last_delay == 500);

	apple_pcie_sd_work(&port.sd_work.work);
	assert(ups == 2 && port.sd_off && port.sd_retries == 2);
	assert(port.sd_work.queued == 2 && port.sd_work.last_delay == 1000);

	apple_pcie_sd_work(&port.sd_work.work);
	assert(ups == 3 && port.sd_off && port.sd_retries == 3);
	assert(port.sd_work.queued == 3 && port.sd_work.last_delay == 2000);

	/* 4th failure exhausts retries: logs error and stops requeuing */
	err_logs = 0;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(ups == 4 && port.sd_off && port.sd_retries == 3);
	assert(port.sd_work.queued == 3);
	assert(err_logs == 1);

	/* Fresh card-detect edge resets retry counter and schedules debounce */
	assert(apple_pcie_sd_cd_irq(1, &port) == IRQ_HANDLED);
	assert(port.sd_retries == 0);
	assert(port.sd_work.queued == 4 && port.sd_work.last_delay == APPLE_PCIE_SD_DEBOUNCE_MS);

	/* Recovery on a retry clears sd_retries */
	apple_pcie_sd_work(&port.sd_work.work);
	assert(port.sd_retries == 1 && port.sd_work.queued == 5);
	port.power_up_ret = 0;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(!port.sd_off && !port.link_failed && port.sd_retries == 0);
	assert(port.sd_work.queued == 5);

	/* 2. Card removal during retries resets sd_retries and stops retrying */
	reset_globals();
	stub_power_down = true;
	port = (struct apple_pcie_port){
		.pcie = &pcie, .np = &port_np, .card_detect = &cd,
		.sd_off = true, .link_failed = true, .power_up_ret = -ETIMEDOUT,
	};
	cd.level = 1;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(port.sd_retries == 1 && port.sd_work.queued == 1);
	cd.level = 0;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(port.sd_off && port.sd_retries == 0 && port.sd_work.queued == 1);

	/* 3. Sleep-resume link_failed with card in (sd_off=false, link_failed=true) parks first */
	reset_globals();
	stub_power_down = true;
	port = (struct apple_pcie_port){
		.pcie = &pcie, .np = &port_np, .card_detect = &cd,
		.sd_off = false, .link_failed = true, .power_up_ret = -ETIMEDOUT,
	};
	cd.level = 1;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(downs == 1 && ups == 1 && port.sd_off && port.sd_retries == 1);
	assert(port.sd_work.queued == 1 && port.sd_work.last_delay == 500);

	/* 4. Probe link failure (sd_off=false, link_failed=false, linksts=0) saves RP/DART first */
	reset_globals();
	stub_power_down = true;
	port = (struct apple_pcie_port){
		.pcie = &pcie, .np = &port_np, .base = (unsigned char *)port_regs,
		.card_detect = &cd, .sd_off = false, .link_failed = false,
		.linksts = 0, .power_up_ret = 0,
	};
	cd.level = 1;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(downs == 1 && ups == 1 && !port.sd_off && !port.link_failed);
	assert(port.sd_retries == 0);
}

static void test_pm_notify(void)
{
	struct device host_dev = {0};
	struct device_node port_np = { .refs = 1 };
	struct apple_pcie pcie = { .dev = &host_dev, .hw = &test_hw };
	struct apple_pcie_port p0 = {0}, p1 = {0}, p2 = {0};
	struct notifier_block nb = {0};
	int rc;

	/* 1. Control: empty slot stays powered down across suspend prepare + post */
	reset_globals();
	p0 = (struct apple_pcie_port){
		.pcie = &pcie, .np = &port_np, .base = (unsigned char *)port_regs,
		.sd_irq = 1, .sd_started = true, .sd_off = true, .link_failed = true,
	};
	INIT_LIST_HEAD(&p0.sd_entry);
	list_add_tail(&p0.sd_entry, &apple_pcie_sd_ports);

	rc = apple_pcie_sd_pm_notify(&nb, PM_SUSPEND_PREPARE, NULL);
	assert(rc == NOTIFY_OK);
	assert(apple_pcie_sd_sleeping);
	assert(p0.sd_asleep && p0.sd_off && p0.link_failed);
	assert(ups == 0 && p0.power_up_calls == 0);
	assert(irq_disabled_depth[1] == 1);

	rc = apple_pcie_sd_pm_notify(&nb, PM_POST_SUSPEND, NULL);
	assert(rc == NOTIFY_OK);
	assert(!apple_pcie_sd_sleeping);
	assert(!p0.sd_asleep && p0.sd_off && p0.link_failed);
	assert(ups == 0 && irq_disabled_depth[1] == 0 && p0.sd_work.queued == 1);

	/* 2. Hibernation prepare powers up off port; failure aborts and unwinds */
	reset_globals();
	p0 = (struct apple_pcie_port){
		.pcie = &pcie, .np = &port_np, .base = (unsigned char *)port_regs,
		.sd_irq = 1, .sd_started = true, .sd_off = true, .link_failed = true,
		.power_up_ret = -ETIMEDOUT,
	};
	INIT_LIST_HEAD(&p0.sd_entry);
	list_add_tail(&p0.sd_entry, &apple_pcie_sd_ports);

	rc = apple_pcie_sd_pm_notify(&nb, PM_HIBERNATION_PREPARE, NULL);
	assert(rc & NOTIFY_STOP_MASK);
	assert(notifier_to_errno(rc) == -ETIMEDOUT);
	assert(p0.sd_off && p0.link_failed);
	assert(!apple_pcie_sd_sleeping);
	assert(!p0.sd_asleep);
	assert(irq_disabled_depth[1] == 0);
	assert(irq_disable_calls[1] == 1 && irq_enable_calls[1] == 1);
	assert(p0.sd_work.queued == 1);

	/* 3. Multi-port hibernation prepare: p0 powers up, p1 fails, p2 untouched */
	reset_globals();
	p0 = (struct apple_pcie_port){
		.pcie = &pcie, .sd_irq = 1, .sd_started = true, .sd_off = true, .link_failed = true,
	};
	p1 = (struct apple_pcie_port){
		.pcie = &pcie, .sd_irq = 2, .sd_started = true, .sd_off = true, .link_failed = true,
		.power_up_ret = -EIO,
	};
	p2 = (struct apple_pcie_port){
		.pcie = &pcie, .sd_irq = 3, .sd_started = true, .sd_off = true, .link_failed = true,
	};
	INIT_LIST_HEAD(&p0.sd_entry);
	INIT_LIST_HEAD(&p1.sd_entry);
	INIT_LIST_HEAD(&p2.sd_entry);
	list_add_tail(&p0.sd_entry, &apple_pcie_sd_ports);
	list_add_tail(&p1.sd_entry, &apple_pcie_sd_ports);
	list_add_tail(&p2.sd_entry, &apple_pcie_sd_ports);

	rc = apple_pcie_sd_pm_notify(&nb, PM_HIBERNATION_PREPARE, NULL);
	assert(rc & NOTIFY_STOP_MASK);
	assert(notifier_to_errno(rc) == -EIO);
	assert(!apple_pcie_sd_sleeping);
	assert(!p0.sd_off && p0.power_up_calls == 1);
	assert(!p0.sd_asleep && irq_disabled_depth[1] == 0 && p0.sd_work.queued == 1);
	assert(p1.sd_off && !p1.sd_asleep);
	assert(irq_disabled_depth[2] == 0 && p1.sd_work.queued == 1);
	assert(p2.sd_off && !p2.sd_asleep && irq_disable_calls[3] == 0 && irq_enable_calls[3] == 0);
}

static void setup_bus(struct apple_pcie *pcie, struct device *host_dev,
		      struct device_node *port_np, struct apple_pcie_port *port,
		      struct pci_bus *root_bus, struct pci_bus *sub_bus,
		      struct pci_dev *rp, struct pci_dev *ep)
{
	*host_dev = (struct device){0};
	*port_np = (struct device_node){ .refs = 1 };
	*root_bus = (struct pci_bus){ .number = 0 };
	*sub_bus = (struct pci_bus){ .number = 2 };
	INIT_LIST_HEAD(&root_bus->devices);
	INIT_LIST_HEAD(&sub_bus->devices);
	*rp = (struct pci_dev){
		.subordinate = sub_bus,
		.pm_cap = 0x40,
		.pme_support = 0x1f,
		.bridge_d3 = true,
	};
	*ep = (struct pci_dev){0};
	INIT_LIST_HEAD(&ep->bus_list);
	list_add_tail(&ep->bus_list, &sub_bus->devices);
	*pcie = (struct apple_pcie){
		.dev = host_dev, .hw = &test_hw, .radio = (void *)1,
		.bridge = { .bus = root_bus },
	};
	INIT_LIST_HEAD(&pcie->ports);
	*port = (struct apple_pcie_port){
		.pcie = pcie, .np = port_np, .base = (unsigned char *)port_regs,
		.phy = (void *)1, .idx = 2,
		.sd_irq = 4, .sd_started = true, .linksts = PORT_LINKSTS_UP,
	};
	INIT_LIST_HEAD(&port->entry);
	INIT_LIST_HEAD(&port->sd_entry);
	list_add_tail(&port->entry, &pcie->ports);
	slot_rp = rp;
}

static void test_power_down_errors(void)
{
	struct device host_dev;
	struct device_node port_np;
	struct apple_pcie pcie;
	struct apple_pcie_port port;
	struct pci_bus root_bus, sub_bus;
	struct pci_dev rp, ep;

	/* 1. Missing root port keeps reader powered */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	slot_rp = NULL;
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(!port.sd_off && !port.sd_rp_held && !port.sd_dart && ep.removed == 0);
	assert(!rescan_locked);

	/* 2. Root-port runtime PM get failure keeps reader powered and skips save */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	rp.dev.rpm_get_ret = -EIO;
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(!port.sd_off && !port.sd_rp_held && !port.sd_dart);
	assert(rp.save_calls == 0 && ep.removed == 0);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);

	/* 3. pci_save_state() failure releases RP hold and keeps reader powered */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	rp.save_ret = -ENOMEM;
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(!port.sd_off && !port.sd_rp_held && !port.sd_dart);
	assert(rp.save_calls == 1 && ep.removed == 0);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);

	/* 4. pci_store_saved_state() OOM releases RP hold and keeps reader powered */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	fail_store_saved_state = true;
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(!port.sd_off && !port.sd_rp_held && !port.sd_rp_state && !port.sd_dart);
	assert(rp.save_calls == 1 && ep.removed == 0);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);

	/* 5. DART hold failure releases RP hold and stored state, keeps reader powered */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	dart_pdev.dev.rpm_get_ret = -EIO;
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(!port.sd_off && !port.sd_rp_held && !port.sd_rp_state && !port.sd_dart);
	assert(rp.save_calls == 1 && ep.removed == 0);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);

	/*
	 * 6. Normal power-down holds RP and DART without pinning modules, masks RP PM
	 *    fields, saves/quiesces DART, and snapshots T8132 port state on radio hosts.
	 */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(port.sd_off && !port.sd_lost_power);
	assert(port.sd_rp_held == &rp && port.sd_rp_state != NULL && port.sd_dart == &dart_pdev.dev);
	assert(rp.save_calls == 1 && ep.removed == 1);
	assert(port.sd_rp_pm_saved && rp.pm_cap == 0 && rp.pme_support == 0 && !rp.bridge_d3);
	assert(dart_state_save_calls == 1 && dart_quiesce_calls == 1 && t8132_save_calls == 1);
	assert(rp.dev.dev_refs == 1 && rp.dev.rpm_refs == 1);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(pcie_module.refs == 0 && dart_module.refs == 0);
	apple_pcie_sd_release_rp(&port);
	assert(!port.sd_rp_pm_saved && !port.sd_rp_state);
	assert(rp.pm_cap == 0x40 && rp.pme_support == 0x1f && rp.bridge_d3);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);
	assert(pcie_module.refs == 0 && dart_module.refs == 0);
	assert(port_np.refs == 1);
}

static int mid_stop_prepare_rc;
static void check_suspend_during_stop(struct apple_pcie_port *port)
{
	(void)port;
	assert(pm_nb_registered);
	mid_stop_prepare_rc = system_prepare(PM_SUSPEND_PREPARE);
}

static void test_modular_unload_and_retained_dart_recovery(void)
{
	struct device host_dev;
	struct device_node port_np;
	struct apple_pcie pcie;
	struct apple_pcie_port port;
	struct pci_bus root_bus, sub_bus;
	struct pci_dev rp, ep;
	struct gpio_desc cd = { .level = 0 };
	int rc;

	/* Control: healthy empty SD slot allows normal CONFIG_PCIE_APPLE=m unload */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	port.card_detect = &cd;
	apple_pcie_sd_list(&port);
	assert(pm_nb_registered);
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(port.sd_off && port.sd_dart == &dart_pdev.dev);
	assert(pcie_module.refs == 0 && dart_module.refs == 0);
	assert(!dart_state.port_reset_held);

	rc = try_stop_module(&pcie_module);
	assert(rc == 0 && pcie_module.going);
	apple_pcie_sd_stop(&pcie);
	apple_pcie_sd_unlist(&port);
	assert(port.power_up_calls == 1 && !port.sd_off);
	assert(!dart_state.port_reset_held);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);
	assert(pcie_module.refs == 0 && dart_module.refs == 0);
	assert(!pm_nb_registered && !apple_pcie_sd_pm_nb_registered);
	assert(system_prepare(PM_SUSPEND_PREPARE) == NOTIFY_OK);
	assert(apple_dart_system_suspend(&dart_pdev.dev) == 0);
	assert(try_stop_module(&dart_module) == 0);

	/*
	 * Cycle 1: failed restore DURING final modular unload (pcie_module in GOING state):
	 * ownership and sleep protection transfer to apple-dart, while pcie-apple unregisters
	 * its notifier cleanly and finishes unloading without UAF.
	 */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	port.card_detect = &cd;
	apple_pcie_sd_list(&port);
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(pcie_module.refs == 0 && dart_module.refs == 0);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);

	rc = try_stop_module(&pcie_module);
	assert(rc == 0 && pcie_module.going);
	port.power_up_ret = -ETIMEDOUT;
	mid_stop_prepare_rc = 0;
	power_up_hook = check_suspend_during_stop;
	apple_pcie_sd_stop(&pcie);
	power_up_hook = NULL;
	apple_pcie_sd_unlist(&port);

	/* Mid-stop prepare was rejected by pcie-apple's notifier */
	assert(mid_stop_prepare_rc & NOTIFY_STOP_MASK);
	assert(notifier_to_errno(mid_stop_prepare_rc) == -EBUSY);
	/* pcie-apple finished teardown cleanly with no dangling notifier */
	assert(port.sd_off && port.sd_dart == NULL && port.sd_rp_held == NULL);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(list_empty(&apple_pcie_sd_ports));
	assert(!pm_nb_registered && !apple_pcie_sd_pm_nb_registered);
	assert(pcie_module.refs == 0);

	/* apple-dart now owns the DART hold, pins itself, and blocks every sleep path with logs */
	assert(dart_state.port_reset_held);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(dart_module.refs == 1);
	assert(try_stop_module(&dart_module) == -EWOULDBLOCK);
	fw_sleep = false;
	err_logs = 0;
	assert(apple_dart_system_suspend(&dart_pdev.dev) == -EBUSY);
	assert(err_logs == 1);
	assert(dart_force_suspend_calls == 0);
	fw_sleep = true;
	assert(apple_dart_system_suspend(&dart_pdev.dev) == -EBUSY);
	assert(apple_dart_sys_suspend_noirq(&dart_pdev.dev) == -EBUSY);
	assert(err_logs == 3);
	assert(dart_force_suspend_calls == 0);

	/* Reload pcie-apple and reprobe with link still DOWN: apple-dart keeps hold & sleep block */
	pcie_module.going = false;
	port.sd_started = false;
	port.sd_off = false;
	port.link_failed = false;
	port.linksts = 0;
	apple_pcie_sd_list(&port);
	apple_pcie_sd_start(&pcie);
	assert(dart_state.port_reset_held);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(dart_module.refs == 1);
	fw_sleep = false;
	assert(apple_dart_system_suspend(&dart_pdev.dev) == -EBUSY);

	/* Cycle 2: second off/remove reuses apple-dart's retained hold without stacking refs */
	INIT_LIST_HEAD(&ep.bus_list);
	list_add_tail(&ep.bus_list, &sub_bus.devices);
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(port.sd_off && port.sd_dart == &dart_pdev.dev);
	assert(dart_pdev.dev.dev_refs == 2 && dart_pdev.dev.rpm_refs == 2);
	assert(dart_module.refs == 1 && pcie_module.refs == 0);

	port.power_up_ret = -ETIMEDOUT;
	apple_pcie_sd_stop(&pcie);
	assert(dart_state.port_reset_held);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(dart_module.refs == 1 && !pm_nb_registered);
	assert(apple_dart_system_suspend(&dart_pdev.dev) == -EBUSY);

	/* Reload/reprobe with link UP releases apple-dart's hold, module ref, and sleep block */
	port.sd_started = false;
	port.sd_off = false;
	port.link_failed = false;
	port.linksts = PORT_LINKSTS_UP;
	apple_pcie_sd_start(&pcie);
	assert(!dart_state.port_reset_held);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);
	assert(dart_module.refs == 0 && pcie_module.refs == 0);
	assert(port_np.refs == 1);
	assert(apple_dart_system_suspend(&dart_pdev.dev) == 0);
	assert(try_stop_module(&dart_module) == 0);
}

static void test_power_up_dart_restore(void)
{
	struct device host_dev;
	struct device_node port_np;
	struct apple_pcie pcie;
	struct apple_pcie_port port;
	struct pci_bus root_bus, sub_bus;
	struct pci_dev rp, ep;
	struct gpio_desc cd = { .level = 1 };

	/* 1. apple_dart_host_resume() TLB timeout keeps reader off, preserves holds, and retries */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	port.card_detect = &cd;
	real_apple_pcie_sd_power_down(&pcie, &port);
	port.sd_lost_power = true;
	port_regs[PORT_LINKSTS / 4] = PORT_LINKSTS_UP;
	dart_host_resume_ret = -ETIMEDOUT;
	use_real_power_up = true;

	apple_pcie_sd_work(&port.sd_work.work);
	assert(port.sd_off && port.link_failed && port.sd_lost_power);
	assert(port.sd_retries == 1 && port.sd_work.queued == 1 && port.sd_work.last_delay == 500);
	assert(dart_host_resume_calls == 1 && dart_resume_cmds_calls == 0);
	assert(dart_state_restore_calls == 0);
	/* Re-quiesced before parking the port again (1 from power_down + 1 on failure) */
	assert(dart_quiesce_calls == 2);
	assert(rescan_calls == 0 && port_irq_enable_calls == 0 && sleep_port_up_calls == 0);
	assert(port.sd_rp_held == &rp && port.sd_rp_state != NULL && port.sd_rp_pm_saved);
	assert(rp.pm_cap == 0 && port.sd_dart == &dart_pdev.dev);
	assert(rp.dev.dev_refs == 1 && rp.dev.rpm_refs == 1);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);

	/* 2. -EINVAL fallback state_restore TLB timeout also rolls back and retries */
	dart_host_resume_ret = -EINVAL;
	dart_resume_cmds_ret = 0;
	dart_state_restore_ret = -ETIMEDOUT;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(port.sd_off && port.link_failed && port.sd_lost_power);
	assert(port.sd_retries == 2 && port.sd_work.queued == 2 && port.sd_work.last_delay == 1000);
	assert(dart_host_resume_calls == 2 && dart_resume_cmds_calls == 1);
	assert(dart_state_restore_calls == 1 && dart_quiesce_calls == 3);
	assert(rescan_calls == 0 && port.sd_rp_held == &rp && port.sd_rp_state != NULL);
	assert(port.sd_dart == &dart_pdev.dev);

	/* 3. -EINVAL fallback resume_commands failure skips state_restore and rolls back */
	dart_resume_cmds_ret = -EIO;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(port.sd_off && port.link_failed && port.sd_lost_power);
	assert(port.sd_retries == 3 && port.sd_work.queued == 3 && port.sd_work.last_delay == 2000);
	assert(dart_resume_cmds_calls == 2 && dart_state_restore_calls == 1);
	assert(dart_quiesce_calls == 4 && rescan_calls == 0);

	/* 4. Subsequent retry succeeds: restores RP PM/D0/config, rescans ONLY sub_bus, releases */
	dart_resume_cmds_ret = 0;
	dart_state_restore_ret = 0;
	rp.current_state = PCI_D3cold;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(!port.sd_off && !port.link_failed && !port.sd_lost_power);
	assert(port.sd_retries == 0 && port.sd_work.queued == 3);
	assert(t8132_clock_calls == 4 && t8132_limits_calls == 4 && t8132_routes_calls == 4);
	assert(dart_resume_cmds_calls == 3 && dart_state_restore_calls == 2);
	assert(port_irq_enable_calls == 1);
	assert(!port.sd_rp_pm_saved && rp.pm_cap == 0x40 && rp.pme_support == 0x1f && rp.bridge_d3);
	assert(rp.current_state == PCI_D0 && rp.set_power_calls == 1 && rp.restore_calls == 1);
	assert(rescan_calls == 1 && last_rescan_bus == &sub_bus);
	assert(port.sd_rp_held == NULL && port.sd_rp_state == NULL && port.sd_dart == NULL);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);
}

static void test_link_failed_park_and_t8132_restore(void)
{
	struct device host_dev;
	struct device_node port_np;
	struct apple_pcie pcie;
	struct apple_pcie_port port;
	struct pci_bus root_bus, sub_bus;
	struct pci_dev rp, ep;
	struct gpio_desc cd = { .level = 1 };
	struct apple_radio_sleep rs;

	/*
	 * 1. Deep-sleep resume left sd_off=false, link_failed=true, sd_lost_power=true
	 *    with a card present: apple_pcie_sd_work() must park the port first (acquiring
	 *    sd_rp_held/sd_rp_state/sd_dart, removing ep, preserving pre-sleep DART/T8132
	 *    state and sd_lost_power), then power up, apply T8132 port_limits AFTER each
	 *    endpoint reset and BEFORE LTSSM start, restore PORT_INTMSK before enabling IRQ,
	 *    resume DART, restore RP config, and rescan ONLY sub_bus (never root_bus).
	 */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	port.card_detect = &cd;
	port.sd_off = false;
	port.link_failed = true;
	port.sd_lost_power = true;
	port.saved_intmask = 0xfffffeefU;
	port_regs[PORT_INTMSK / 4] = 0xffffffffU;
	port_regs[PORT_LINKSTS / 4] = PORT_LINKSTS_UP;
	poll_link_fail_count = 1; /* force one endpoint-reset retry */
	use_real_power_up = true;

	apple_pcie_sd_work(&port.sd_work.work);
	assert(downs == 1 && ups == 1);
	assert(!port.sd_off && !port.link_failed && !port.sd_lost_power);
	assert(ep.removed == 1);
	assert(dart_state_save_calls == 0 && dart_quiesce_calls == 1);
	assert(t8132_save_calls == 0);
	assert(t8132_clock_calls == 1 && t8132_routes_calls == 1);
	assert(reset_ep_calls == 2 && t8132_limits_calls == 2);
	assert(last_reset_ep_seq < last_limits_seq && last_limits_seq < last_ltssm_start_seq);
	assert(port_regs[PORT_INTMSK / 4] == 0xfffffeefU);
	assert(intmask_write_calls == 1 && last_intmask_write_seq < last_irq_enable_seq);
	assert(port_irq_enable_calls == 1);
	assert(dart_host_resume_calls == 1);
	assert(rp.save_calls == 1 && rp.restore_calls == 1);
	assert(rescan_calls == 1 && last_rescan_bus == &sub_bus);
	assert(port.sd_rp_held == NULL && port.sd_rp_state == NULL && port.sd_dart == NULL);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);

	/*
	 * 2. Consecutive empty-slot deep sleeps: apple_radio_ports_save() must not
	 *    overwrite port->saved_intmask while port->sd_off is true, and card
	 *    insertion afterwards restores the preserved mask before enabling IRQ.
	 */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	port.card_detect = &cd;
	port.saved_intmask = 0xfffffe01U;
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(port.sd_off);
	/* Simulate post-power-loss hardware reset value in PORT_INTMSK across 2 sleeps */
	port_regs[PORT_INTMSK / 4] = 0xffffffffU;
	port.linksts = 0;
	rs = (struct apple_radio_sleep){
		.pcie = &pcie,
		.nothers = 1,
		.other = { { .port = &port, .up = true } },
	};
	apple_radio_ports_save(&rs);
	assert(!rs.other[0].up);
	assert(port.saved_intmask == 0xfffffe01U);
	port.sd_lost_power = true;
	apple_radio_ports_save(&rs);
	assert(!rs.other[0].up);
	assert(port.saved_intmask == 0xfffffe01U);

	port_regs[PORT_LINKSTS / 4] = PORT_LINKSTS_UP;
	use_real_power_up = true;
	apple_pcie_sd_work(&port.sd_work.work);
	assert(!port.sd_off && !port.link_failed && !port.sd_lost_power);
	assert(port_regs[PORT_INTMSK / 4] == 0xfffffe01U);
	assert(intmask_write_calls == 1 && last_intmask_write_seq < last_irq_enable_seq);
	assert(reset_ep_calls == 1 && t8132_limits_calls == 1);
	assert(last_reset_ep_seq < last_limits_seq && last_limits_seq < last_ltssm_start_seq);
	assert(rescan_calls == 1 && last_rescan_bus == &sub_bus);
}

int main(void)
{
	test_work_decisions();
	test_power_up_retries();
	test_pm_notify();
	test_power_down_errors();
	test_power_up_dart_restore();
	test_link_failed_park_and_t8132_restore();
	test_modular_unload_and_retained_dart_recovery();
	puts("pcie sd-off tests: all cases passed");
	return 0;
}
"""


def cut(text, name):
    m = re.search(
        r"\n((?:static\s+(?:__maybe_unused\s+)?|(?:int|void|irqreturn_t)\s+)[^\n;]*(?:\n)?\b%s\([^;]*?\n\{\n.*?\n\}\n)"
        % re.escape(name),
        text,
        re.S,
    )
    assert m, name
    return m.group(1)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", default=None)
    ap.add_argument("--mutation", choices=sorted(MUTATIONS))
    args = ap.parse_args()
    dart_src = DART_DRIVER.read_text()
    pcie_src = DRIVER.read_text()
    radio_src = RADIO_DRIVER.read_text()
    dart_body = "\n#define THIS_MODULE (&dart_module)\n" + "".join(
        cut(dart_src, name) for name in DART_FUNCTIONS
    ) + "\n#undef THIS_MODULE\n"
    pcie_body = "\n#define THIS_MODULE (&pcie_module)\n" + "".join(
        cut(pcie_src, name) for name in PCIE_FUNCTIONS
    ) + "".join(
        cut(radio_src, name) for name in RADIO_FUNCTIONS
    ) + "\n#undef THIS_MODULE\n"
    pcie_body = pcie_body.replace(
        "static void apple_pcie_sd_power_down(",
        "static void real_apple_pcie_sd_power_down(",
        1,
    )
    pcie_body = pcie_body.replace(
        "static int apple_pcie_sd_power_up(",
        "static int real_apple_pcie_sd_power_up(",
        1,
    )
    body = dart_body + pcie_body
    if args.mutation:
        a, b = MUTATIONS[args.mutation]
        assert body.count(a) == 1, args.mutation
        body = body.replace(a, b)
    with tempfile.TemporaryDirectory(prefix="pcie-sd-off-") as tmp:
        out = Path(args.out) if args.out else Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        src = out / "sd-off.c"
        src.write_text(FIXTURE + body + TESTS)
        exe = out / "sd-off"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                        str(src), "-o", str(exe)], check=True)
        rc = subprocess.run([str(exe)]).returncode
    if args.mutation:
        if rc == 0:
            print("mutation %s survived" % args.mutation)
            return 1
        print("mutation %s killed" % args.mutation)
        return 0
    return rc


if __name__ == "__main__":
    sys.exit(main())
