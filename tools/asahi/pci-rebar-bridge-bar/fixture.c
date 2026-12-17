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

typedef uint64_t u64;
typedef uint64_t resource_size_t;

#define BIT(nr) (1UL << (nr))
#define READ_ONCE(x) (x)
#define WARN_ON_ONCE(cond) (!!(cond))

#define IORESOURCE_IO        0x00000100UL
#define IORESOURCE_MEM       0x00000200UL
#define IORESOURCE_PREFETCH  0x00002000UL
#define IORESOURCE_MEM_64    0x00100000UL
#define IORESOURCE_UNSET     0x20000000UL
#define IORESOURCE_BUSY      0x80000000UL
#define IORESOURCE_PCI_FIXED (1UL << 4)

#define PCI_HEADER_TYPE_NORMAL 0
#define PCI_HEADER_TYPE_BRIDGE 1

#define PCI_STD_RESOURCES    0
#define PCI_STD_RESOURCE_END 5
#define PCI_ROM_RESOURCE     6
#define PCI_BRIDGE_RESOURCES 7
#define PCI_BRIDGE_RESOURCE_END 10
#define PCI_NUM_RESOURCES    11
#define PCI_BRIDGE_PREF_MEM_WINDOW (PCI_BRIDGE_RESOURCES + 2)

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

static inline bool list_empty(const struct list_head *head)
{
	return head->next == head;
}

#define list_for_each_entry(pos, head, member) \
	for (pos = container_of((head)->next, typeof(*pos), member); \
	     &pos->member != (head); \
	     pos = container_of(pos->member.next, typeof(*pos), member))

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
	struct list_head bus_list;
	struct pci_bus *bus;
	struct pci_bus *subordinate;
	struct pci_driver *driver;
	uint8_t hdr_type;
	unsigned int mmio_always_on:1;
	struct resource resource[PCI_NUM_RESOURCES];
	int setup_bridge_calls;
	int update_bar_calls[PCI_BRIDGE_RESOURCES];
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
static struct pci_dev *g_top_assigned_bridge;
static bool g_bridge_win_was_unset_during_setup;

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
	if (i < PCI_BRIDGE_RESOURCES)
		dev->update_bar_calls[i]++;
}

static void pci_setup_bridge(struct pci_bus *bus)
{
	if (!bus || !bus->self)
		return;
	bus->self->setup_bridge_calls++;
	if (bus->self->resource[PCI_BRIDGE_PREF_MEM_WINDOW].flags & IORESOURCE_UNSET)
		g_bridge_win_was_unset_during_setup = true;
}

static void __pci_bus_size_bridges(struct pci_bus *bus, struct list_head *add_list)
{
	(void)bus;
	(void)add_list;
}

static void __pci_bridge_assign_resources(struct pci_dev *bridge,
					  struct list_head *add_list,
					  struct list_head *failed)
{
	(void)add_list;
	g_top_assigned_bridge = bridge;
	if (g_assign_should_fail) {
		pci_dev_res_add_to_list(failed, bridge,
					&bridge->resource[PCI_BRIDGE_PREF_MEM_WINDOW],
					0, 0);
	}
}

static bool pci_required_resource_failed(struct list_head *failed,
					 unsigned long type)
{
	(void)type;
	return !list_empty(failed);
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

	/* GPU endpoint (resize_dev) */
	t->gpu.name = "0003:05:00.0";
	t->gpu.hdr_type = PCI_HEADER_TYPE_NORMAL;
	t->gpu.bus = &t->b5;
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

static int test_dg2_resize_releases_switch_bar0_and_succeeds(void)
{
	struct dg2_topo t;
	int ret;

	init_dg2_topo(&t);
	g_rebar_size = 8;
	g_assign_should_fail = false;
	g_top_assigned_bridge = NULL;
	g_bridge_win_was_unset_during_setup = false;

	ret = pci_do_resource_release_and_resize(&t.gpu, 2, 12, 0); /* 4 GiB */
	CHECK(ret == 0);
	/* All bridges up to root port must have been released so root port assigns */
	CHECK(g_top_assigned_bridge == &t.rp0);
	CHECK(!resource_assigned(&t.dg2_usp.resource[0]));
	CHECK(!resource_assigned(&t.tb_dsp0.resource[PCI_BRIDGE_PREF_MEM_WINDOW]));
	CHECK(!resource_assigned(&t.tb_usp.resource[PCI_BRIDGE_PREF_MEM_WINDOW]));
	CHECK(!resource_assigned(&t.rp0.resource[PCI_BRIDGE_PREF_MEM_WINDOW]));
	/* dg2_usp has BOTH BAR0 and bridge win in saved; setup_bridge must run once */
	CHECK(t.dg2_usp.setup_bridge_calls == 1);
	CHECK(t.tb_dsp0.setup_bridge_calls == 1);
	CHECK(t.tb_hp1.setup_bridge_calls == 1);
	CHECK(t.rp0.setup_bridge_calls == 0); /* skipped: bridge == dev */
	return 0;
}

static int test_dg2_resize_enospc_restores_cleanly(void)
{
	struct dg2_topo t;
	int ret;

	init_dg2_topo(&t);
	g_rebar_size = 8;
	g_assign_should_fail = true;
	g_bridge_win_was_unset_during_setup = false;

	ret = pci_do_resource_release_and_resize(&t.gpu, 2, 13, 0); /* 8 GiB -> ENOSPC */
	CHECK(ret == -ENOSPC);
	CHECK(g_rebar_size == 8);
	/* BAR 0 restored in hardware & resource tree */
	CHECK(resource_assigned(&t.dg2_usp.resource[0]));
	CHECK(t.dg2_usp.resource[0].start == 0x1010000000ULL);
	CHECK(t.dg2_usp.resource[0].end == 0x10107fffffULL);
	CHECK(t.dg2_usp.update_bar_calls[0] == 1);
	/* setup_bridge on dg2_usp must run ONCE, only after its window is restored */
	CHECK(t.dg2_usp.setup_bridge_calls == 1);
	CHECK(!g_bridge_win_was_unset_during_setup);
	CHECK(resource_assigned(&t.gpu.resource[2]));
	CHECK(t.gpu.update_bar_calls[2] == 1);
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
	CHECK(!pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));

	/* If HDA is unbound but still has a claimed MEM BAR, still refuse */
	t.hda.driver = NULL;
	t.hda.resource[0].flags |= IORESOURCE_BUSY;
	CHECK(!pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));

	/* If BAR0 is 32-bit (no PCI_COMMAND_MEMORY toggle), allow even with HDA bound */
	t.hda.driver = &t.drv_hda;
	t.dg2_usp.resource[0].flags &= ~IORESOURCE_MEM_64;
	CHECK(pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));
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
	CHECK(!pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));

	/* Unbound bridge -> allowed */
	t.dg2_usp.driver = NULL;
	CHECK(pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));

	/* Claimed bridge BAR (child != NULL or BUSY or FIXED) -> refuse */
	t.dg2_usp.driver = &t.drv_pcieport;
	t.dg2_usp.resource[0].child = &fake_child;
	CHECK(!pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	t.dg2_usp.resource[0].child = NULL;

	t.dg2_usp.resource[0].flags |= IORESOURCE_BUSY;
	CHECK(!pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	t.dg2_usp.resource[0].flags &= ~IORESOURCE_BUSY;

	t.dg2_usp.resource[0].flags |= IORESOURCE_PCI_FIXED;
	CHECK(!pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	t.dg2_usp.resource[0].flags &= ~IORESOURCE_PCI_FIXED;

	/* Nested downstream bridge with non-pcieport driver -> refuse */
	t.dg2_dsp_hda.driver = &t.drv_shpchp;
	CHECK(!pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));
	t.dg2_dsp_hda.driver = &t.drv_pcieport;

	/* Expansion ROM resource (idx == PCI_ROM_RESOURCE) -> refuse */
	pci_release_resource(&t.dg2_usp, 0);
	t.dg2_usp.resource[PCI_ROM_RESOURCE].start = 0x1010000000ULL;
	t.dg2_usp.resource[PCI_ROM_RESOURCE].end   = 0x101000ffffULL;
	t.dg2_usp.resource[PCI_ROM_RESOURCE].flags =
		IORESOURCE_MEM | IORESOURCE_PREFETCH;
	insert_child_res(t.b3.pref_win, &t.dg2_usp.resource[PCI_ROM_RESOURCE]);
	CHECK(!pbus_window_children_releasable(&t.b3, t.b3.pref_win, &t.gpu));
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
	printf("pci-rebar-bridge-bar: 4/4 PASS\n");
	return 0;
}
