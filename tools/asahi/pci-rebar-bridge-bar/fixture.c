// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host unit tests for releasing unclaimed downstream bridge BARs during
 * PCI resizable BAR reassignment (drivers/pci/setup-bus.c).
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint16_t u16;
typedef uint64_t u64;
typedef uint64_t resource_size_t;

#define BIT(nr) (1UL << (nr))
#define WARN_ON_ONCE(cond) (!!(cond))

#define IORESOURCE_IO        0x00000100UL
#define IORESOURCE_MEM       0x00000200UL
#define IORESOURCE_PREFETCH  0x00002000UL
#define IORESOURCE_MEM_64    0x00100000UL
#define IORESOURCE_DISABLED  0x10000000UL
#define IORESOURCE_UNSET     0x20000000UL
#define IORESOURCE_BUSY      0x80000000UL
#define IORESOURCE_PCI_FIXED (1UL << 4)
#define IORESOURCE_ROM_ENABLE (1UL << 0)

#define PCI_RES_TYPE_MASK \
	(IORESOURCE_IO | IORESOURCE_MEM | IORESOURCE_PREFETCH | \
	 IORESOURCE_MEM_64)

#define PCI_COMMAND        0x04
#define PCI_COMMAND_MEMORY 0x02

#define PCI_HEADER_TYPE_NORMAL 0
#define PCI_HEADER_TYPE_BRIDGE 1

#define PCI_STD_RESOURCES    0
#define PCI_STD_RESOURCE_END 5
#define PCI_ROM_RESOURCE     6
#define PCI_BRIDGE_RESOURCES 7
#define PCI_BRIDGE_RESOURCE_END 10
#define PCI_NUM_RESOURCES    11
#define PCI_BRIDGE_PREF_MEM_WINDOW (PCI_BRIDGE_RESOURCES + 2)

#define kmalloc_obj(x) malloc(sizeof(x))
#define kfree(p) free(p)

#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))

struct list_head {
	struct list_head *next, *prev;
};

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)

static inline void INIT_LIST_HEAD(struct list_head *list)
{
	list->next = list;
	list->prev = list;
}

static inline void list_add(struct list_head *new_n, struct list_head *head)
{
	new_n->next = head->next;
	new_n->prev = head;
	head->next->prev = new_n;
	head->next = new_n;
}

static inline void list_add_tail(struct list_head *new_n, struct list_head *head)
{
	new_n->next = head;
	new_n->prev = head->prev;
	head->prev->next = new_n;
	head->prev = new_n;
}

static inline void list_del(struct list_head *entry)
{
	entry->next->prev = entry->prev;
	entry->prev->next = entry->next;
	entry->next = NULL;
	entry->prev = NULL;
}

static inline bool list_empty(const struct list_head *head)
{
	return head->next == head;
}

static inline void list_splice(const struct list_head *list,
			       struct list_head *head)
{
	if (!list_empty(list)) {
		struct list_head *first = list->next;
		struct list_head *last = list->prev;
		struct list_head *at = head->next;

		first->prev = head;
		head->next = first;
		last->next = at;
		at->prev = last;
	}
}

#define list_for_each_entry(pos, head, member) \
	for (pos = container_of((head)->next, typeof(*pos), member); \
	     &pos->member != (head); \
	     pos = container_of(pos->member.next, typeof(*pos), member))

#define list_for_each_entry_safe(pos, n, head, member) \
	for (pos = container_of((head)->next, typeof(*pos), member), \
	     n = container_of(pos->member.next, typeof(*pos), member); \
	     &pos->member != (head); \
	     pos = n, n = container_of(n->member.next, typeof(*n), member))

struct device {
	int lock_count;
	bool lock_contended;
};

static inline int device_trylock(struct device *dev)
{
	if (dev->lock_contended || dev->lock_count > 0)
		return 0;
	dev->lock_count++;
	return 1;
}

static inline void device_unlock(struct device *dev)
{
	if (dev->lock_count <= 0) {
		fprintf(stderr, "FAIL line %d: unbalanced device_unlock\n",
			__LINE__);
		abort();
	}
	dev->lock_count--;
}

struct resource {
	resource_size_t start;
	resource_size_t end;
	const char *name;
	unsigned long flags;
	struct resource *parent, *sibling, *child;
};

struct pci_driver {
	const char *name;
};

struct pci_bus;

struct pci_dev {
	const char *name;
	struct device dev;
	struct list_head bus_list;
	struct pci_bus *bus;
	struct pci_bus *subordinate;
	struct pci_driver *driver;
	uint8_t hdr_type;
	uint16_t pci_command;
	bool cfg_read_fail;
	unsigned int mmio_always_on:1;
	unsigned int msix_enabled:1;
	struct resource resource[PCI_NUM_RESOURCES];
	int setup_bridge_calls;
	int update_bar_calls[PCI_BRIDGE_RESOURCES];
	bool locked_on_bar_update[PCI_BRIDGE_RESOURCES];
};

struct pci_bus {
	struct pci_bus *parent;
	struct pci_dev *self;
	struct list_head devices;
	struct resource *pref_win;
};

struct pci_dev_resource {
	struct list_head list;
	struct resource *res;
	struct pci_dev *dev;
	resource_size_t start;
	resource_size_t end;
	unsigned long flags;
};

static int pci_bus_sem;
static void down_read(int *s) { (*s)++; }
static void up_read(int *s) { (*s)--; }

static inline int pci_read_config_word(const struct pci_dev *dev, int where,
				       u16 *val)
{
	if (dev->cfg_read_fail)
		return -EIO;
	if (where == PCI_COMMAND) {
		*val = dev->pci_command;
		return 0;
	}
	*val = 0;
	return 0;
}

static bool pci_is_root_bus(struct pci_bus *bus)
{
	return bus->parent == NULL;
}

static struct pci_dev *pci_upstream_bridge(struct pci_dev *dev)
{
	return dev->bus ? dev->bus->self : NULL;
}

static struct resource *pci_resource_n(struct pci_dev *dev, int n)
{
	return &dev->resource[n];
}

static unsigned int pci_resource_num(const struct pci_dev *dev,
				     const struct resource *res)
{
	return (unsigned int)(res - dev->resource);
}

static bool pci_resource_is_bridge_win(int resno)
{
	return resno >= PCI_BRIDGE_RESOURCES && resno <= PCI_BRIDGE_RESOURCE_END;
}

static bool pci_resource_is_optional(const struct pci_dev *dev, int resno)
{
	const struct resource *res = &dev->resource[resno];

	if (resno == PCI_ROM_RESOURCE && !(res->flags & IORESOURCE_ROM_ENABLE))
		return true;
	if (pci_resource_is_bridge_win(resno) && res->start > res->end)
		return true;
	return false;
}

static const char *pci_resource_name(struct pci_dev *dev, unsigned int i)
{
	(void)dev;
	(void)i;
	return "res";
}

#define pci_dev_for_each_resource(dev, res, i) \
	for (i = 0; i < PCI_NUM_RESOURCES && ((res) = &(dev)->resource[i]); i++)

static inline void pci_log_stub(const void *dev, const char *fmt, ...)
{
	(void)dev;
	(void)fmt;
}

#define pci_warn(dev, fmt, ...) pci_log_stub((dev), (fmt), ##__VA_ARGS__)
#define pci_info(dev, fmt, ...) pci_log_stub((dev), (fmt), ##__VA_ARGS__)

static bool resource_assigned(struct resource *res)
{
	return res->parent != NULL;
}

static struct resource *pbus_select_window(struct pci_bus *bus,
					   struct resource *res)
{
	if ((res->flags & (IORESOURCE_MEM | IORESOURCE_PREFETCH)) ==
	    (IORESOURCE_MEM | IORESOURCE_PREFETCH))
		return bus->pref_win;
	return NULL;
}

static void insert_child_res(struct resource *parent, struct resource *child)
{
	child->parent = parent;
	child->sibling = parent->child;
	parent->child = child;
}

static void detach_child_res(struct resource *res)
{
	struct resource **pp;

	if (!res->parent)
		return;
	pp = &res->parent->child;
	while (*pp && *pp != res)
		pp = &(*pp)->sibling;
	if (*pp == res)
		*pp = res->sibling;
	res->parent = NULL;
	res->sibling = NULL;
}

static void release_child_resources(struct resource *r)
{
	struct resource *c = r->child;

	while (c) {
		struct resource *next = c->sibling;

		release_child_resources(c);
		c->parent = NULL;
		c->sibling = NULL;
		c->flags |= IORESOURCE_UNSET;
		c = next;
	}
	r->child = NULL;
}

static int pci_release_resource(struct pci_dev *dev, int resno)
{
	struct resource *res = &dev->resource[resno];

	if (!res->parent)
		return 0;
	detach_child_res(res);
	res->end = res->end - res->start;
	res->start = 0;
	res->flags |= IORESOURCE_UNSET;
	return 0;
}

static int pci_dev_res_add_to_list(struct list_head *list, struct pci_dev *dev,
				   struct resource *res, resource_size_t add_size,
				   resource_size_t min_align)
{
	struct pci_dev_resource *dr = calloc(1, sizeof(*dr));

	(void)add_size;
	(void)min_align;
	if (!dr)
		return -ENOMEM;
	dr->dev = dev;
	dr->res = res;
	dr->start = res->start;
	dr->end = res->end;
	dr->flags = res->flags;
	list_add(&dr->list, list);
	return 0;
}

static void pci_dev_res_free_list(struct list_head *list)
{
	struct list_head *cur = list->next;

	while (cur != list) {
		struct list_head *next = cur->next;
		struct pci_dev_resource *dr =
			container_of(cur, struct pci_dev_resource, list);

		free(dr);
		cur = next;
	}
	INIT_LIST_HEAD(list);
}

static void pci_dev_res_restore(struct pci_dev_resource *dr)
{
	dr->res->start = dr->start;
	dr->res->end = dr->end;
	dr->res->flags = dr->flags;
}

static int pci_claim_resource(struct pci_dev *dev, int i)
{
	struct resource *res = &dev->resource[i];
	struct resource *parent = pbus_select_window(dev->bus, res);

	if (!parent)
		return -EINVAL;
	insert_child_res(parent, res);
	return 0;
}

/* Mocked rebar & assignment hooks */
static int g_rebar_size = 8; /* 256 MiB */
static bool g_assign_should_fail;
static struct pci_dev *g_fail_bar_dev;
static int g_fail_bar_idx;
static bool g_disable_empty_bridges;
static struct pci_dev *g_top_assigned_bridge;
static bool g_bridge_win_was_unset_during_setup;
static struct pci_dev *g_check_locked_bridge;
static struct pci_dev *g_check_locked_sibling;
static bool g_bridge_was_released_before_assign;
static bool g_bridge_locked_during_assign;
static bool g_sibling_locked_during_assign;

static int pci_rebar_get_current_size(struct pci_dev *pdev, int resno)
{
	(void)pdev;
	(void)resno;
	return g_rebar_size;
}

static int pci_rebar_set_size(struct pci_dev *pdev, int resno, int size)
{
	(void)pdev;
	(void)resno;
	g_rebar_size = size;
	return 0;
}

static void pci_resize_resource_set_size(struct pci_dev *pdev, int resno, int size)
{
	struct resource *res = &pdev->resource[resno];

	res->start = 0;
	res->end = (1ULL << (size + 20)) - 1;
}

static void pci_update_resource(struct pci_dev *dev, int i)
{
	if (i < PCI_BRIDGE_RESOURCES) {
		dev->update_bar_calls[i]++;
		dev->locked_on_bar_update[i] = (dev->dev.lock_count > 0);
	}
}

static void pci_setup_bridge(struct pci_bus *bus)
{
	if (!bus || !bus->self)
		return;
	bus->self->setup_bridge_calls++;
	if ((bus->self->resource[PCI_BRIDGE_PREF_MEM_WINDOW].flags &
	     IORESOURCE_UNSET) &&
	    !(bus->self->resource[PCI_BRIDGE_PREF_MEM_WINDOW].flags &
	      IORESOURCE_DISABLED))
		g_bridge_win_was_unset_during_setup = true;
}

static void __pci_bus_size_bridges(struct pci_bus *bus, struct list_head *add_list)
{
	struct pci_dev *dev;

	(void)add_list;
	if (!bus)
		return;
	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (!dev->subordinate)
			continue;
		__pci_bus_size_bridges(dev->subordinate, add_list);
		if (g_disable_empty_bridges &&
		    list_empty(&dev->subordinate->devices)) {
			struct resource *win =
				&dev->resource[PCI_BRIDGE_PREF_MEM_WINDOW];

			if (!resource_assigned(win) && win->flags)
				win->flags |= IORESOURCE_DISABLED;
		}
	}
}

static void assign_bus_recursive(struct pci_bus *bus, struct list_head *failed)
{
	struct pci_dev *dev;

	if (!bus)
		return;
	list_for_each_entry(dev, &bus->devices, bus_list) {
		unsigned int i;

		for (i = 0; i <= PCI_BRIDGE_RESOURCE_END; i++) {
			struct resource *r = &dev->resource[i];

			if (!r->flags || resource_assigned(r))
				continue;
			if (pci_resource_is_bridge_win(i) &&
			    (r->flags & IORESOURCE_DISABLED))
				continue;
			if (dev == g_fail_bar_dev && (int)i == g_fail_bar_idx) {
				pci_dev_res_add_to_list(failed, dev, r, 0, 0);
				continue;
			}
			if (pbus_select_window(bus, r)) {
				r->flags &= ~IORESOURCE_UNSET;
				insert_child_res(pbus_select_window(bus, r), r);
				if (i < PCI_BRIDGE_RESOURCES)
					pci_update_resource(dev, i);
			}
		}
		if (dev->subordinate)
			assign_bus_recursive(dev->subordinate, failed);
	}
}

static void __pci_bridge_assign_resources(struct pci_dev *bridge,
					  struct list_head *add_list,
					  struct list_head *failed)
{
	struct resource *b_win = &bridge->resource[PCI_BRIDGE_PREF_MEM_WINDOW];

	(void)add_list;
	g_top_assigned_bridge = bridge;

	if (g_check_locked_bridge) {
		g_bridge_was_released_before_assign =
			!resource_assigned(&g_check_locked_bridge->resource[0]);
		g_bridge_locked_during_assign =
			(g_check_locked_bridge->dev.lock_count > 0);
	}
	if (g_check_locked_sibling)
		g_sibling_locked_during_assign =
			(g_check_locked_sibling->dev.lock_count > 0);

	if (g_assign_should_fail) {
		pci_dev_res_add_to_list(failed, bridge, b_win, 0, 0);
		return;
	}

	if (!resource_assigned(b_win) && pbus_select_window(bridge->bus, b_win)) {
		b_win->flags &= ~IORESOURCE_UNSET;
		insert_child_res(pbus_select_window(bridge->bus, b_win), b_win);
	}
	assign_bus_recursive(bridge->subordinate, failed);
}

static bool pci_required_resource_failed(struct list_head *failed,
					 unsigned long type)
{
	struct pci_dev_resource *fail_res;

	type &= PCI_RES_TYPE_MASK;

	list_for_each_entry(fail_res, failed, list) {
		int idx = pci_resource_num(fail_res->dev, fail_res->res);

		if (type && (fail_res->flags & PCI_RES_TYPE_MASK) != type)
			continue;

		if (!pci_resource_is_optional(fail_res->dev, idx))
			return true;
	}
	return false;
}

static void pci_bus_assign_resources(struct pci_bus *bus)
{
	(void)bus;
}

#include "extracted.h"

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); \
		return 1; \
	} \
} while (0)

struct dg2_topo {
	struct pci_driver drv_pcieport;
	struct pci_driver drv_shpchp;
	struct pci_driver drv_hda;

	struct resource root_pref;
	struct pci_bus b0, b1, b2, b3, b4, b5, b6;
	struct pci_dev rp0;        /* 0003:00:00.0 */
	struct pci_dev tb_usp;     /* 0003:01:00.0 */
	struct pci_dev tb_dsp0;    /* 0003:02:00.0 */
	struct pci_dev tb_hp1;     /* 0003:02:01.0 (empty hotplug port) */
	struct pci_dev dg2_usp;    /* 0003:03:00.0 (has 8 MiB 64-bit pref BAR 0) */
	struct pci_dev dg2_dsp_gpu;/* 0003:04:01.0 */
	struct pci_dev dg2_dsp_hda;/* 0003:04:04.0 */
	struct pci_dev gpu;        /* 0003:05:00.0 (resize_dev) */
	struct pci_dev hda;        /* 0003:06:00.0 (sibling endpoint) */
	struct pci_bus b_hp1;
};

static void init_bridge(struct pci_dev *dev, const char *name,
			struct pci_bus *parent_bus, struct pci_bus *sub_bus,
			struct pci_driver *drv, resource_size_t start,
			resource_size_t end)
{
	dev->name = name;
	dev->hdr_type = PCI_HEADER_TYPE_BRIDGE;
	dev->bus = parent_bus;
	dev->subordinate = sub_bus;
	dev->driver = drv;
	list_add_tail(&dev->bus_list, &parent_bus->devices);

	sub_bus->parent = parent_bus;
	sub_bus->self = dev;
	INIT_LIST_HEAD(&sub_bus->devices);

	dev->resource[PCI_BRIDGE_PREF_MEM_WINDOW].start = start;
	dev->resource[PCI_BRIDGE_PREF_MEM_WINDOW].end = end;
	dev->resource[PCI_BRIDGE_PREF_MEM_WINDOW].flags =
		IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64;
	sub_bus->pref_win = &dev->resource[PCI_BRIDGE_PREF_MEM_WINDOW];
	insert_child_res(parent_bus->pref_win,
			 &dev->resource[PCI_BRIDGE_PREF_MEM_WINDOW]);
}

static void init_dg2_topo(struct dg2_topo *t)
{
	memset(t, 0, sizeof(*t));
	g_rebar_size = 8;
	g_assign_should_fail = false;
	g_fail_bar_dev = NULL;
	g_fail_bar_idx = -1;
	g_disable_empty_bridges = false;
	g_top_assigned_bridge = NULL;
	g_bridge_win_was_unset_during_setup = false;
	g_check_locked_bridge = NULL;
	g_check_locked_sibling = NULL;
	g_bridge_was_released_before_assign = false;
	g_bridge_locked_during_assign = false;
	g_sibling_locked_during_assign = false;

	t->drv_pcieport.name = "pcieport";
	t->drv_shpchp.name = "shpchp";
	t->drv_hda.name = "snd_hda_intel";

	t->root_pref.start = 0x1000000000ULL;
	t->root_pref.end   = 0x11ffffffffULL;
	t->root_pref.flags = IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64;
	INIT_LIST_HEAD(&t->b0.devices);
	t->b0.pref_win = &t->root_pref;

	init_bridge(&t->rp0, "0003:00:00.0", &t->b0, &t->b1, &t->drv_pcieport,
		    0x1000000000ULL, 0x1010ffffffULL);
	init_bridge(&t->tb_usp, "0003:01:00.0", &t->b1, &t->b2, &t->drv_pcieport,
		    0x1000000000ULL, 0x1010ffffffULL);
	init_bridge(&t->tb_dsp0, "0003:02:00.0", &t->b2, &t->b3, &t->drv_pcieport,
		    0x1000000000ULL, 0x10107fffffULL);
	init_bridge(&t->tb_hp1, "0003:02:01.0", &t->b2, &t->b_hp1, &t->drv_pcieport,
		    0x1010800000ULL, 0x10109fffffULL);
	init_bridge(&t->dg2_usp, "0003:03:00.0", &t->b3, &t->b4, &t->drv_pcieport,
		    0x1000000000ULL, 0x100fffffffULL);

	/* DG2 upstream switch port 8 MiB 64-bit pref BAR 0 inside 0003:02:00.0 */
	t->dg2_usp.resource[0].start = 0x1010000000ULL;
	t->dg2_usp.resource[0].end   = 0x10107fffffULL;
	t->dg2_usp.resource[0].flags =
		IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64;
	insert_child_res(t->b3.pref_win, &t->dg2_usp.resource[0]);

	init_bridge(&t->dg2_dsp_gpu, "0003:04:01.0", &t->b4, &t->b5, &t->drv_pcieport,
		    0x1000000000ULL, 0x100fffffffULL);

	/* HDA downstream port has non-pref window only */
	t->dg2_dsp_hda.name = "0003:04:04.0";
	t->dg2_dsp_hda.hdr_type = PCI_HEADER_TYPE_BRIDGE;
	t->dg2_dsp_hda.bus = &t->b4;
	t->dg2_dsp_hda.subordinate = &t->b6;
	t->dg2_dsp_hda.driver = &t->drv_pcieport;
	list_add_tail(&t->dg2_dsp_hda.bus_list, &t->b4.devices);
	t->b6.parent = &t->b4;
	t->b6.self = &t->dg2_dsp_hda;
	INIT_LIST_HEAD(&t->b6.devices);

	/* GPU endpoint (resize_dev); caller holds device_lock(&gpu.dev) */
	t->gpu.name = "0003:05:00.0";
	t->gpu.hdr_type = PCI_HEADER_TYPE_NORMAL;
	t->gpu.bus = &t->b5;
	t->gpu.dev.lock_count = 1;
	list_add_tail(&t->gpu.bus_list, &t->b5.devices);
	t->gpu.resource[2].start = 0x1000000000ULL;
	t->gpu.resource[2].end   = 0x100fffffffULL;
	t->gpu.resource[2].flags =
		IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64;
	insert_child_res(t->b5.pref_win, &t->gpu.resource[2]);

	/* HDA sibling endpoint (unbound at initial xe probe) */
	t->hda.name = "0003:06:00.0";
	t->hda.hdr_type = PCI_HEADER_TYPE_NORMAL;
	t->hda.bus = &t->b6;
	list_add_tail(&t->hda.bus_list, &t->b6.devices);
	t->hda.resource[0].start = 0x1200d00000ULL;
	t->hda.resource[0].end   = 0x1200d03fffULL;
	t->hda.resource[0].flags = IORESOURCE_MEM;
}

static bool all_non_gpu_locks_clear(struct dg2_topo *t)
{
	return t->rp0.dev.lock_count == 0 &&
	       t->tb_usp.dev.lock_count == 0 &&
	       t->tb_dsp0.dev.lock_count == 0 &&
	       t->tb_hp1.dev.lock_count == 0 &&
	       t->dg2_usp.dev.lock_count == 0 &&
	       t->dg2_dsp_gpu.dev.lock_count == 0 &&
	       t->dg2_dsp_hda.dev.lock_count == 0 &&
	       t->hda.dev.lock_count == 0 &&
	       t->gpu.dev.lock_count == 1;
}

static int check_releasable(struct pci_bus *bus, struct resource *win,
			    struct pci_dev *resize_dev)
{
	LIST_HEAD(held);
	LIST_HEAD(newly);
	bool ok;

	ok = pbus_window_children_releasable(bus, win, resize_dev,
					     &held, &newly);
	pci_unlock_dev_list(&newly);
	return ok ? 1 : 0;
}

static int test_dg2_resize_releases_switch_bar0_and_succeeds(void)
{
	struct dg2_topo t;
	int ret;

	init_dg2_topo(&t);
	g_disable_empty_bridges = true;
	g_check_locked_bridge = &t.dg2_usp;
	g_check_locked_sibling = &t.hda;

	ret = pci_do_resource_release_and_resize(&t.gpu, 2, 12, 0); /* 4 GiB */
	CHECK(ret == 0);
	/* All bridges up to root port must have been released so root port assigns */
	CHECK(g_top_assigned_bridge == &t.rp0);
	CHECK(g_bridge_was_released_before_assign);
	/* Bridge and downstream sibling locks must be held across 64-bit BAR update */
	CHECK(g_bridge_locked_during_assign);
	CHECK(g_sibling_locked_during_assign);
	CHECK(t.dg2_usp.locked_on_bar_update[0]);
	/* Reassigned cleanly on success */
	CHECK(resource_assigned(&t.dg2_usp.resource[0]));
	CHECK(resource_assigned(&t.gpu.resource[2]));
	CHECK(t.dg2_usp.update_bar_calls[0] == 1);
	/* dg2_usp has BOTH BAR0 and bridge win in saved; setup_bridge must run once */
	CHECK(t.dg2_usp.setup_bridge_calls == 1);
	CHECK(t.tb_dsp0.setup_bridge_calls == 1);
	CHECK(t.tb_hp1.setup_bridge_calls == 1);
	CHECK(t.rp0.setup_bridge_calls == 0); /* skipped: bridge == dev */
	CHECK(!g_bridge_win_was_unset_during_setup);
	CHECK(all_non_gpu_locks_clear(&t));
	return 0;
}

static int test_dg2_resize_enospc_restores_cleanly(void)
{
	struct dg2_topo t;
	int ret;

	init_dg2_topo(&t);
	g_assign_should_fail = true;
	g_check_locked_bridge = &t.dg2_usp;
	g_check_locked_sibling = &t.hda;

	ret = pci_do_resource_release_and_resize(&t.gpu, 2, 13, 0); /* 8 GiB -> ENOSPC */
	CHECK(ret == -ENOSPC);
	CHECK(g_rebar_size == 8);
	/* BAR 0 restored in hardware & resource tree while locks are held */
	CHECK(resource_assigned(&t.dg2_usp.resource[0]));
	CHECK(t.dg2_usp.resource[0].start == 0x1010000000ULL);
	CHECK(t.dg2_usp.resource[0].end == 0x10107fffffULL);
	CHECK(t.dg2_usp.update_bar_calls[0] == 1);
	CHECK(t.dg2_usp.locked_on_bar_update[0]);
	/* setup_bridge on dg2_usp must run ONCE, only after its window is restored */
	CHECK(t.dg2_usp.setup_bridge_calls == 1);
	CHECK(!g_bridge_win_was_unset_during_setup);
	CHECK(resource_assigned(&t.gpu.resource[2]));
	CHECK(t.gpu.update_bar_calls[2] == 1);
	CHECK(all_non_gpu_locks_clear(&t));
	return 0;
}

static int test_refuse_when_sibling_hda_driver_bound(void)
{
	struct dg2_topo t;

	init_dg2_topo(&t);
	t.hda.driver = &t.drv_hda;

	/* Detach dg2_usp pref window as if already released by upstream walk */
	pci_release_resource(&t.dg2_usp, PCI_BRIDGE_PREF_MEM_WINDOW);

	/* 64-bit BAR0 with !mmio_always_on MUST be refused while HDA is bound */
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/* If HDA is unbound but still has a claimed MEM BAR, still refuse */
	t.hda.driver = NULL;
	t.hda.resource[0].flags |= IORESOURCE_BUSY;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/* If BAR0 is 32-bit (no PCI_COMMAND_MEMORY toggle), allow even with HDA bound */
	t.hda.driver = &t.drv_hda;
	t.dg2_usp.resource[0].flags &= ~IORESOURCE_MEM_64;
	CHECK(check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));
	return 0;
}

static int test_refuse_non_pcieport_bridge_or_claimed_bar(void)
{
	struct dg2_topo t;
	struct resource fake_child = { 0 };

	init_dg2_topo(&t);
	pci_release_resource(&t.dg2_usp, PCI_BRIDGE_PREF_MEM_WINDOW);

	/* Non-pcieport driver (e.g. shpchp) on bridge -> refuse */
	t.dg2_usp.driver = &t.drv_shpchp;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/* Unbound bridge -> allowed */
	t.dg2_usp.driver = NULL;
	CHECK(check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/* Claimed bridge BAR (child != NULL or BUSY or FIXED) -> refuse */
	t.dg2_usp.driver = &t.drv_pcieport;
	t.dg2_usp.resource[0].child = &fake_child;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	t.dg2_usp.resource[0].child = NULL;

	t.dg2_usp.resource[0].flags |= IORESOURCE_BUSY;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	t.dg2_usp.resource[0].flags &= ~IORESOURCE_BUSY;

	t.dg2_usp.resource[0].flags |= IORESOURCE_PCI_FIXED;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	t.dg2_usp.resource[0].flags &= ~IORESOURCE_PCI_FIXED;

	/* Nested downstream bridge with non-pcieport driver -> refuse */
	t.dg2_dsp_hda.driver = &t.drv_shpchp;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	t.dg2_dsp_hda.driver = &t.drv_pcieport;

	/* Expansion ROM resource (idx == PCI_ROM_RESOURCE) -> refuse */
	pci_release_resource(&t.dg2_usp, 0);
	t.dg2_usp.resource[PCI_ROM_RESOURCE].start = 0x1010000000ULL;
	t.dg2_usp.resource[PCI_ROM_RESOURCE].end   = 0x101000ffffULL;
	t.dg2_usp.resource[PCI_ROM_RESOURCE].flags =
		IORESOURCE_MEM | IORESOURCE_PREFETCH;
	insert_child_res(t.b3.pref_win, &t.dg2_usp.resource[PCI_ROM_RESOURCE]);
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));
	return 0;
}

static int test_refuse_msix_enabled_bridge_and_nested_port(void)
{
	struct dg2_topo t;

	init_dg2_topo(&t);
	pci_release_resource(&t.dg2_usp, PCI_BRIDGE_PREF_MEM_WINDOW);

	/* Finding 1a: MSI-X enabled on bridge itself -> refuse even for 32-bit BAR */
	t.dg2_usp.msix_enabled = 1;
	t.dg2_usp.mmio_always_on = 1;
	t.dg2_usp.resource[0].flags &= ~IORESOURCE_MEM_64;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/* Finding 1b: MSI-X enabled on nested pcieport bridge -> treat as active */
	init_dg2_topo(&t);
	pci_release_resource(&t.dg2_usp, PCI_BRIDGE_PREF_MEM_WINDOW);
	t.dg2_dsp_hda.msix_enabled = 1;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));
	return 0;
}

static int test_device_trylock_contention_refuses_and_unlocks(void)
{
	struct dg2_topo t;

	/* Contended bridge lock -> refuse, no leaked locks */
	init_dg2_topo(&t);
	pci_release_resource(&t.dg2_usp, PCI_BRIDGE_PREF_MEM_WINDOW);
	t.dg2_usp.dev.lock_contended = true;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/* Contended downstream sibling lock -> refuse and unlock bridge + peers */
	init_dg2_topo(&t);
	pci_release_resource(&t.dg2_usp, PCI_BRIDGE_PREF_MEM_WINDOW);
	t.hda.dev.lock_contended = true;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/* Full resize path when sibling lock is contended: refuses BAR0 release */
	init_dg2_topo(&t);
	t.hda.dev.lock_contended = true;
	g_check_locked_bridge = &t.dg2_usp;
	/* tb_dsp0 cannot release dg2_usp BAR0, so dg2_usp BAR0 stays assigned */
	(void)pci_do_resource_release_and_resize(&t.gpu, 2, 12, 0);
	CHECK(!g_bridge_was_released_before_assign);
	CHECK(all_non_gpu_locks_clear(&t));
	return 0;
}

static int test_unassigned_mismatched_type_bridge_bar_rolls_back(void)
{
	struct dg2_topo t;
	int ret;

	/*
	 * Finding 3: 32-bit prefetchable bridge BAR (MEM|PREFETCH) released
	 * during a 64-bit prefetchable GPU BAR resize (MEM|PREFETCH|MEM_64).
	 * When reassignment of the bridge BAR fails, pci_required_resource_failed()
	 * ignores it due to mismatched PCI_RES_TYPE_MASK, so the saved-list
	 * check must catch the unassigned bridge BAR and return -ENOSPC.
	 */
	init_dg2_topo(&t);
	t.dg2_usp.resource[0].flags = IORESOURCE_MEM | IORESOURCE_PREFETCH;
	g_fail_bar_dev = &t.dg2_usp;
	g_fail_bar_idx = 0;

	ret = pci_do_resource_release_and_resize(&t.gpu, 2, 12, 0);
	CHECK(ret == -ENOSPC);
	CHECK(g_rebar_size == 8);
	/* Both dg2_usp BAR0 and GPU BAR2 must be restored */
	CHECK(resource_assigned(&t.dg2_usp.resource[0]));
	CHECK(t.dg2_usp.resource[0].start == 0x1010000000ULL);
	CHECK(t.dg2_usp.resource[0].end == 0x10107fffffULL);
	CHECK(t.dg2_usp.update_bar_calls[0] == 1);
	CHECK(t.dg2_usp.locked_on_bar_update[0]);
	CHECK(resource_assigned(&t.gpu.resource[2]));
	CHECK(all_non_gpu_locks_clear(&t));
	return 0;
}

static int test_resize_dev_mem_enabled_and_bridge_subordinate(void)
{
	struct dg2_topo t;

	/*
	 * Finding 4a: SR-IOV VF BAR resize leaves PCI_COMMAND_MEMORY set on
	 * the PF (resize_dev). Must treat resize_dev as active.
	 */
	init_dg2_topo(&t);
	pci_release_resource(&t.dg2_usp, PCI_BRIDGE_PREF_MEM_WINDOW);
	t.gpu.pci_command = PCI_COMMAND_MEMORY;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/* Config read failure on resize_dev fails closed */
	t.gpu.pci_command = 0;
	t.gpu.cfg_read_fail = true;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	CHECK(all_non_gpu_locks_clear(&t));

	/*
	 * Finding 4b: If resize_dev is a bridge with PCI_COMMAND_MEMORY clear,
	 * pbus_has_active_mem_devices() must still descend into its subordinate
	 * bus and detect an active downstream endpoint.
	 */
	init_dg2_topo(&t);
	pci_release_resource(&t.dg2_usp, PCI_BRIDGE_PREF_MEM_WINDOW);
	t.gpu.dev.lock_count = 0;
	t.dg2_dsp_hda.dev.lock_count = 1; /* caller holds resize_dev lock */
	t.dg2_dsp_hda.pci_command = 0;
	t.hda.driver = &t.drv_hda;
	CHECK(!check_releasable(&t.b3, t.b3.pref_win, &t.dg2_dsp_hda));
	CHECK(t.dg2_dsp_hda.dev.lock_count == 1);
	CHECK(t.dg2_usp.dev.lock_count == 0);
	CHECK(t.hda.dev.lock_count == 0);
	return 0;
}

int main(void)
{
	if (test_dg2_resize_releases_switch_bar0_and_succeeds())
		return 1;
	if (test_dg2_resize_enospc_restores_cleanly())
		return 1;
	if (test_refuse_when_sibling_hda_driver_bound())
		return 1;
	if (test_refuse_non_pcieport_bridge_or_claimed_bar())
		return 1;
	if (test_refuse_msix_enabled_bridge_and_nested_port())
		return 1;
	if (test_device_trylock_contention_refuses_and_unlocks())
		return 1;
	if (test_unassigned_mismatched_type_bridge_bar_rolls_back())
		return 1;
	if (test_resize_dev_mem_enabled_and_bridge_subordinate())
		return 1;
	printf("pci-rebar-bridge-bar: 8/8 PASS\n");
	return 0;
}
