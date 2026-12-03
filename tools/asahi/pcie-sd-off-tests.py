#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the card-reader port logic of drivers/pci/controller/pcie-apple.c on the host.

The real SD card-detect helpers are cut out of drivers/pci/controller/pcie-apple.c and built
against a host fixture covering:
  - apple_pcie_sd_work() slot-power decision (6 cases);
  - apple_pcie_sd_pm_notify() sleep prepare/post success and restore-failure unwind;
  - apple_pcie_sd_power_down() root-port RPM, pci_save_state() and DART hold failures;
  - apple_pcie_sd_stop() / apple_pcie_sd_hold_dart() / apple_pcie_sd_start() retained DART
    ownership across failed remove, repeated off/remove cycles, and reprobe recovery.

--mutation NAME rebuilds with one known defect, and the run must then fail:
  empty-kept-up               an empty slot does not power the port down
  cd-inverted                 the card-detect level is read the wrong way round
  read-error                  a failed card-detect read counts as an empty slot
  pm-ignore-restore-err       suspend prepare ignores a failed port restore
  rp-rpm-fail-continues       power-down continues when root-port RPM get fails
  rp-save-fail-continues      power-down ignores a failed pci_save_state()
  remove-drops-dart           remove drops the DART ref instead of retaining ownership
  retained-allows-suspend     suspend prepare ignores retained/stopping DART holds
  unlist-drops-nb-on-retained notifier sync ignores retained DARTs on last-port remove
  hold-skips-module-get       DART hold fails to pin the driver module
"""

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / "drivers/pci/controller/pcie-apple.c"

FUNCTIONS = (
    "apple_pcie_sd_put_dart_hold",
    "apple_pcie_sd_has_any_retained_dart",
    "apple_pcie_sd_has_retained_dart",
    "apple_pcie_sd_reclaim_dart",
    "apple_pcie_sd_retain_dart",
    "apple_pcie_sd_release_retained_dart",
    "apple_pcie_sd_hold_dart",
    "apple_pcie_sd_power_down",
    "apple_pcie_sd_release_rp",
    "apple_pcie_sd_work",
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
    "pm-ignore-restore-err": (
        "\t\t\tif (port->sd_off) {\n"
        "\t\t\t\tret = apple_pcie_sd_power_up(port->pcie, port);\n"
        "\t\t\t\tif (ret)\n"
        "\t\t\t\t\tbreak;\n"
        "\t\t\t}\n",
        "\t\t\tif (port->sd_off)\n"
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
        "\t/* The port's reset takes the root port's config too: kept for the power-up. */\n"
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
    "remove-drops-dart": (
        "\tif (!duplicate)\n"
        "\t\tlist_add_tail(&hold->entry, &apple_pcie_sd_retained_darts);\n",
        "\tif (!duplicate) {\n"
        "\t\tput_device(hold->dart);\n"
        "\t\tof_node_put(hold->port_np);\n"
        "\t\tkfree(hold);\n"
        "\t}\n",
    ),
    "retained-allows-suspend": (
        "\t\tif (apple_pcie_sd_stopping || apple_pcie_sd_has_any_retained_dart()) {\n"
        "\t\t\tmutex_unlock(&apple_pcie_sd_lock);\n"
        "\t\t\treturn notifier_from_errno(-EBUSY);\n"
        "\t\t}\n",
        "\t\t(void)apple_pcie_sd_has_any_retained_dart;\n",
    ),
    "unlist-drops-nb-on-retained": (
        "\tneed = !list_empty(&apple_pcie_sd_ports) || apple_pcie_sd_stopping ||\n"
        "\t       !list_empty(&apple_pcie_sd_retained_darts);\n",
        "\tneed = !list_empty(&apple_pcie_sd_ports);\n",
    ),
    "hold-skips-module-get": (
        "\tif (!try_module_get(THIS_MODULE)) {\n"
        "\t\tkfree(hold);\n"
        "\t\tput_device(&pdev->dev);\n"
        "\t\treturn -ENODEV;\n"
        "\t}\n",
        "\t(void)THIS_MODULE;\n",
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

typedef uint32_t u32;

#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define READ_ONCE(x) (x)
#define GFP_KERNEL 0
#define BIT(n) (1U << (n))
#define PORT_LINKSTS 0x00208
#define PORT_LINKSTS_UP BIT(0)
#define APPLE_PCIE_SD_DEBOUNCE_MS 200
#define PCI_DEVFN(slot, func) ((((slot) & 0x1f) << 3) | ((func) & 0x07))
#define PCI_DEVID(bus, devfn) ((((u32)(bus)) << 8) | (devfn))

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
static inline void list_move_tail(struct list_head *list, struct list_head *head)
{
	list_del_init(list);
	list_add_tail(list, head);
}
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_first_entry(ptr, type, member) list_entry((ptr)->next, type, member)
#define list_next_entry(pos, member) list_entry((pos)->member.next, typeof(*(pos)), member)
#define list_entry_is_head(pos, head, member) (&(pos)->member == (head))
#define list_for_each_entry(pos, head, member) \
	for (pos = list_first_entry(head, typeof(*pos), member); \
	     !list_entry_is_head(pos, head, member); \
	     pos = list_next_entry(pos, member))
#define list_for_each_entry_safe(pos, n, head, member) \
	for (pos = list_first_entry(head, typeof(*pos), member), \
	     n = list_next_entry(pos, member); \
	     !list_entry_is_head(pos, head, member); \
	     pos = n, n = list_next_entry(n, member))
#define list_for_each_entry_safe_reverse(pos, n, head, member) \
	for (pos = list_entry((head)->prev, typeof(*pos), member), \
	     n = list_entry(pos->member.prev, typeof(*pos), member); \
	     !list_entry_is_head(pos, head, member); \
	     pos = n, n = list_entry(n->member.prev, typeof(*pos), member))

struct mutex { int locked; };
static inline void mutex_lock(struct mutex *m) { assert(!m->locked); m->locked = 1; }
static inline void mutex_unlock(struct mutex *m) { assert(m->locked); m->locked = 0; }

struct device_node { int refs; };
static struct device_node *of_node_get(struct device_node *np) { if (np) np->refs++; return np; }
static void of_node_put(struct device_node *np) { if (np) { assert(np->refs > 0); np->refs--; } }

struct device {
	struct device_node *of_node;
	int dev_refs;
	int rpm_refs;
	int rpm_get_ret;
};
struct platform_device { struct device dev; };
struct of_phandle_args { struct device_node *np; };
struct notifier_block { int unused; };

struct work_struct { int unused; };
struct delayed_work { struct work_struct work; int queued; int cancelled; };
static struct delayed_work *to_delayed_work(struct work_struct *w)
{
	return container_of(w, struct delayed_work, work);
}
static int system_freezable_wq_val;
#define system_freezable_wq (&system_freezable_wq_val)
static unsigned long msecs_to_jiffies(unsigned int m) { return m; }
static bool mod_delayed_work(void *wq, struct delayed_work *dw, unsigned long delay)
{
	(void)wq; (void)delay;
	dw->queued++;
	return true;
}
static bool cancel_delayed_work_sync(struct delayed_work *dw)
{
	dw->cancelled++;
	return true;
}

struct gpio_desc { int level; };
static int gpiod_get_value_cansleep(struct gpio_desc *d) { return d->level; }

struct pci_bus {
	unsigned char number;
	struct list_head devices;
};
struct pci_dev {
	struct device dev;
	struct pci_bus *subordinate;
	struct list_head bus_list;
	int save_ret;
	int save_calls;
	int removed;
};
struct pci_host_bridge {
	struct pci_bus *bus;
	struct apple_pcie *pcie;
};

struct apple_pcie_sd_dart_hold {
	struct list_head entry;
	struct device_node *port_np;
	struct device *dart;
};

struct apple_pcie {
	struct device *dev;
	struct mutex lock;
	struct list_head ports;
	struct pci_host_bridge bridge;
};

struct apple_pcie_port {
	struct apple_pcie *pcie;
	struct device_node *np;
	void *base;
	u32 idx;
	u32 linksts;
	bool link_failed;
	struct list_head entry;
	struct gpio_desc *card_detect;
	int sd_irq;
	bool sd_started;
	bool sd_asleep;
	struct delayed_work sd_work;
	struct list_head sd_entry;
	bool sd_off;
	struct pci_dev *sd_rp_held;
	struct apple_pcie_sd_dart_hold *sd_dart;
	int power_up_ret;
	int power_up_calls;
};

static LIST_HEAD(apple_pcie_sd_ports);
static struct mutex apple_pcie_sd_lock;
static bool apple_pcie_sd_sleeping;
static unsigned int apple_pcie_sd_stopping;
static struct mutex apple_pcie_sd_nb_lock;
static bool apple_pcie_sd_pm_nb_registered;
static LIST_HEAD(apple_pcie_sd_retained_darts);
static struct mutex apple_pcie_sd_dart_lock;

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

struct module { int unused; };
static struct module this_module_obj;
#define THIS_MODULE (&this_module_obj)
static int module_refs;
static bool module_going;
static inline __attribute__((unused)) bool try_module_get(struct module *m)
{
	assert(m == THIS_MODULE);
	if (module_going)
		return false;
	module_refs++;
	return true;
}
static inline __attribute__((unused)) void module_put(struct module *m)
{
	assert(m == THIS_MODULE);
	assert(module_refs > 0);
	module_refs--;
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
static void put_device(struct device *dev)
{
	if (dev) {
		assert(dev->dev_refs > 0);
		dev->dev_refs--;
	}
}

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

static void *kzalloc(size_t sz, int gfp) { (void)gfp; return calloc(1, sz); }
static void kfree(const void *p) { free((void *)p); }
#define dev_warn(dev, fmt, ...) do { (void)(dev); } while (0)
#define dev_info(dev, fmt, ...) do { (void)(dev); } while (0)

static u32 apple_pcie_port_readl(struct apple_pcie_port *port, u32 reg)
{
	assert(reg == PORT_LINKSTS);
	return port->linksts;
}

static int downs, ups;
static bool stub_power_down;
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
static int system_prepare(unsigned long action)
{
	if (!pm_nb_registered)
		return NOTIFY_OK;
	return apple_pcie_sd_pm_notify(&apple_pcie_sd_pm_nb, action, NULL);
}
static int apple_pcie_sd_power_up(struct apple_pcie *pcie, struct apple_pcie_port *port)
{
	(void)pcie;
	ups++;
	port->power_up_calls++;
	if (power_up_hook)
		power_up_hook(port);
	if (port->power_up_ret)
		return port->power_up_ret;
	port->sd_off = false;
	apple_pcie_sd_release_rp(port);
	return 0;
}
static void real_apple_pcie_sd_power_down(struct apple_pcie *pcie, struct apple_pcie_port *port);
static void apple_pcie_sd_power_down(struct apple_pcie *pcie, struct apple_pcie_port *port)
{
	downs++;
	if (stub_power_down) {
		port->sd_off = true;
		return;
	}
	real_apple_pcie_sd_power_down(pcie, port);
}
"""

TESTS = r"""
static void reset_globals(void)
{
	INIT_LIST_HEAD(&apple_pcie_sd_ports);
	INIT_LIST_HEAD(&apple_pcie_sd_retained_darts);
	apple_pcie_sd_lock.locked = 0;
	apple_pcie_sd_nb_lock.locked = 0;
	apple_pcie_sd_dart_lock.locked = 0;
	apple_pcie_sd_sleeping = false;
	apple_pcie_sd_stopping = 0;
	apple_pcie_sd_pm_nb_registered = false;
	pm_nb_registered = false;
	pm_nb_reg_calls = pm_nb_unreg_calls = 0;
	module_refs = 0;
	module_going = false;
	power_up_hook = NULL;
	rescan_locked = 0;
	downs = ups = 0;
	stub_power_down = false;
	slot_rp = NULL;
	iommu_map_ret = 0;
	iommu_has_dart = true;
	dart_np = (struct device_node){0};
	dart_pdev = (struct platform_device){0};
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
	port = (struct apple_pcie_port){ .pcie = &pcie, .card_detect = &cd };
	for (unsigned int i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		downs = ups = 0;
		cd.level = c[i].level;
		port.sd_off = c[i].off;
		apple_pcie_sd_work(&port.sd_work.work);
		if (downs != c[i].down || ups != c[i].up) {
			printf("work case %u: level %d off %d -> down %d up %d\n",
			       i, c[i].level, c[i].off, downs, ups);
			assert(0);
		}
	}
}

static void test_pm_notify(void)
{
	struct apple_pcie pcie = {0};
	struct apple_pcie_port p0 = {0}, p1 = {0}, p2 = {0};
	struct notifier_block nb = {0};
	int rc;

	/* Control: successful restore across suspend prepare + post */
	reset_globals();
	p0.pcie = &pcie; p0.sd_irq = 1; p0.sd_started = true; p0.sd_off = true;
	INIT_LIST_HEAD(&p0.sd_entry);
	list_add_tail(&p0.sd_entry, &apple_pcie_sd_ports);

	rc = apple_pcie_sd_pm_notify(&nb, PM_SUSPEND_PREPARE, NULL);
	assert(rc == NOTIFY_OK);
	assert(apple_pcie_sd_sleeping);
	assert(p0.sd_asleep && !p0.sd_off);
	assert(irq_disabled_depth[1] == 1);

	rc = apple_pcie_sd_pm_notify(&nb, PM_POST_SUSPEND, NULL);
	assert(rc == NOTIFY_OK);
	assert(!apple_pcie_sd_sleeping);
	assert(!p0.sd_asleep && irq_disabled_depth[1] == 0);
	assert(p0.sd_work.queued == 1);

	/* Failure: single off port restore returns -ETIMEDOUT -> abort & unwind */
	reset_globals();
	p0 = (struct apple_pcie_port){
		.pcie = &pcie, .sd_irq = 1, .sd_started = true,
		.sd_off = true, .power_up_ret = -ETIMEDOUT,
	};
	INIT_LIST_HEAD(&p0.sd_entry);
	list_add_tail(&p0.sd_entry, &apple_pcie_sd_ports);

	rc = apple_pcie_sd_pm_notify(&nb, PM_SUSPEND_PREPARE, NULL);
	assert(rc & NOTIFY_STOP_MASK);
	assert(notifier_to_errno(rc) == -ETIMEDOUT);
	assert(p0.sd_off);
	assert(!apple_pcie_sd_sleeping);
	assert(!p0.sd_asleep);
	assert(irq_disabled_depth[1] == 0);
	assert(irq_disable_calls[1] == 1 && irq_enable_calls[1] == 1);
	assert(p0.sd_work.queued == 1);

	/* Failure: multi-port hibernation prepare; p0 succeeds, p1 fails, p2 untouched */
	reset_globals();
	p0 = (struct apple_pcie_port){
		.pcie = &pcie, .sd_irq = 1, .sd_started = true, .sd_off = true,
	};
	p1 = (struct apple_pcie_port){
		.pcie = &pcie, .sd_irq = 2, .sd_started = true, .sd_off = true,
		.power_up_ret = -EIO,
	};
	p2 = (struct apple_pcie_port){
		.pcie = &pcie, .sd_irq = 3, .sd_started = true, .sd_off = true,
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
	assert(!p0.sd_off && !p0.sd_asleep && irq_disabled_depth[1] == 0 && p0.sd_work.queued == 1);
	assert(p1.sd_off && !p1.sd_asleep && irq_disabled_depth[2] == 0 && p1.sd_work.queued == 1);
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
	*rp = (struct pci_dev){ .subordinate = sub_bus };
	*ep = (struct pci_dev){0};
	INIT_LIST_HEAD(&ep->bus_list);
	list_add_tail(&ep->bus_list, &sub_bus->devices);
	*pcie = (struct apple_pcie){ .dev = host_dev, .bridge = { .bus = root_bus } };
	INIT_LIST_HEAD(&pcie->ports);
	*port = (struct apple_pcie_port){
		.pcie = pcie, .np = port_np, .base = (void *)1, .idx = 2,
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

	/* 4. DART hold failure releases RP hold and keeps reader powered */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	dart_pdev.dev.rpm_get_ret = -EIO;
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(!port.sd_off && !port.sd_rp_held && !port.sd_dart);
	assert(rp.save_calls == 1 && ep.removed == 0);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);

	/* 5. Module teardown (try_module_get fails) releases RP hold and keeps reader powered */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	module_going = true;
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(!port.sd_off && !port.sd_rp_held && !port.sd_dart);
	assert(rp.save_calls == 1 && ep.removed == 0);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);
	assert(module_refs == 0);

	/* 6. Normal power-down succeeds and holds RP, DART, and module ref */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(port.sd_off && port.sd_rp_held == &rp && port.sd_dart != NULL);
	assert(rp.save_calls == 1 && ep.removed == 1);
	assert(rp.dev.dev_refs == 1 && rp.dev.rpm_refs == 1);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(module_refs == 1);
	apple_pcie_sd_release_rp(&port);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);
	assert(module_refs == 0);
	assert(port_np.refs == 1);
}

static int mid_stop_prepare_rc;
static void check_suspend_during_stop(struct apple_pcie_port *port)
{
	(void)port;
	assert(pm_nb_registered);
	mid_stop_prepare_rc = system_prepare(PM_SUSPEND_PREPARE);
}

static void test_remove_retained_dart_recovery(void)
{
	struct device host_dev;
	struct device_node port_np;
	struct apple_pcie pcie;
	struct apple_pcie_port port;
	struct pci_bus root_bus, sub_bus;
	struct pci_dev rp, ep;
	struct gpio_desc cd = { .level = 0 };
	int rc;

	/* Cycle 1: remove() of the last SD-managed port fails to restore */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	port.card_detect = &cd;
	apple_pcie_sd_list(&port);
	assert(pm_nb_registered);
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(port.sd_off && port.sd_dart != NULL);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(module_refs == 1);

	port.power_up_ret = -ETIMEDOUT;
	mid_stop_prepare_rc = 0;
	power_up_hook = check_suspend_during_stop;
	apple_pcie_sd_stop(&pcie);
	power_up_hook = NULL;
	assert(mid_stop_prepare_rc & NOTIFY_STOP_MASK);
	assert(notifier_to_errno(mid_stop_prepare_rc) == -EBUSY);
	assert(port.sd_off && port.sd_dart == NULL && port.sd_rp_held == NULL);
	assert(rp.dev.dev_refs == 0 && rp.dev.rpm_refs == 0);
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(module_refs == 1);
	assert(list_empty(&apple_pcie_sd_ports));
	assert(apple_pcie_sd_has_retained_dart(&port_np));
	assert(pm_nb_registered && apple_pcie_sd_pm_nb_registered);

	/* devres cleanup (apple_pcie_sd_unlist) after .remove must keep notifier armed */
	apple_pcie_sd_unlist(&port);
	assert(pm_nb_registered && apple_pcie_sd_pm_nb_registered);

	/* System suspend and hibernation prepare must be blocked while DART is retained */
	rc = system_prepare(PM_SUSPEND_PREPARE);
	assert((rc & NOTIFY_STOP_MASK) && notifier_to_errno(rc) == -EBUSY);
	rc = system_prepare(PM_HIBERNATION_PREPARE);
	assert((rc & NOTIFY_STOP_MASK) && notifier_to_errno(rc) == -EBUSY);
	rc = system_prepare(PM_POST_SUSPEND);
	assert(rc == NOTIFY_OK && pm_nb_registered);

	/* Reprobe with link still down must keep retained DART, module ref, and sleep block */
	port.sd_started = false;
	port.sd_off = false;
	port.link_failed = false;
	port.linksts = 0;
	apple_pcie_sd_list(&port);
	apple_pcie_sd_start(&pcie);
	assert(apple_pcie_sd_has_retained_dart(&port_np));
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(module_refs == 1 && pm_nb_registered);
	rc = system_prepare(PM_SUSPEND_PREPARE);
	assert((rc & NOTIFY_STOP_MASK) && notifier_to_errno(rc) == -EBUSY);

	/* Cycle 2: second off/remove reclaims retained hold without stacking refs */
	INIT_LIST_HEAD(&ep.bus_list);
	list_add_tail(&ep.bus_list, &sub_bus.devices);
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(port.sd_off && port.sd_dart != NULL);
	assert(!apple_pcie_sd_has_retained_dart(&port_np));
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(module_refs == 1);

	port.power_up_ret = -ETIMEDOUT;
	apple_pcie_sd_stop(&pcie);
	assert(apple_pcie_sd_has_retained_dart(&port_np));
	assert(dart_pdev.dev.dev_refs == 1 && dart_pdev.dev.rpm_refs == 1);
	assert(module_refs == 1 && pm_nb_registered);
	rc = system_prepare(PM_SUSPEND_PREPARE);
	assert((rc & NOTIFY_STOP_MASK) && notifier_to_errno(rc) == -EBUSY);

	/* Reprobe with link UP balances and releases DART, module ref, and sleep notifier */
	port.sd_started = false;
	port.sd_off = false;
	port.link_failed = false;
	port.linksts = PORT_LINKSTS_UP;
	apple_pcie_sd_start(&pcie);
	assert(!apple_pcie_sd_has_retained_dart(&port_np));
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);
	assert(module_refs == 0);
	assert(port_np.refs == 1);
	assert(!pm_nb_registered && !apple_pcie_sd_pm_nb_registered);
	assert(system_prepare(PM_SUSPEND_PREPARE) == NOTIFY_OK);

	/* Control: successful restore on last-port remove drops DART, module ref, and notifier */
	reset_globals();
	setup_bus(&pcie, &host_dev, &port_np, &port, &root_bus, &sub_bus, &rp, &ep);
	port.card_detect = &cd;
	apple_pcie_sd_list(&port);
	real_apple_pcie_sd_power_down(&pcie, &port);
	assert(module_refs == 1 && pm_nb_registered);
	apple_pcie_sd_stop(&pcie);
	assert(!port.sd_off && !apple_pcie_sd_has_retained_dart(&port_np));
	assert(dart_pdev.dev.dev_refs == 0 && dart_pdev.dev.rpm_refs == 0);
	assert(module_refs == 0);
	assert(!pm_nb_registered && !apple_pcie_sd_pm_nb_registered);
	assert(system_prepare(PM_SUSPEND_PREPARE) == NOTIFY_OK);
}

int main(void)
{
	test_work_decisions();
	test_pm_notify();
	test_power_down_errors();
	test_remove_retained_dart_recovery();
	puts("pcie sd-off tests: all cases passed");
	return 0;
}
"""


def cut(text, name):
    m = re.search(r"\n(static[^\n;]*(?:\n)?\b%s\([^;]*?\n\{\n.*?\n\}\n)" % re.escape(name),
                  text, re.S)
    assert m, name
    return m.group(1)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", default=None)
    ap.add_argument("--mutation", choices=sorted(MUTATIONS))
    args = ap.parse_args()
    driver = DRIVER.read_text()
    body = "".join(cut(driver, name) for name in FUNCTIONS)
    body = body.replace(
        "static void apple_pcie_sd_power_down(",
        "static void real_apple_pcie_sd_power_down(",
        1,
    )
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
