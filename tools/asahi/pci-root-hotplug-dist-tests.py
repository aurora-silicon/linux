#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for PCI root-bus hotplug bus-number and MMIO distribution."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]


def extract_func(path, declaration):
    lines = path.read_text().splitlines(keepends=True)
    matches = []
    for i, l in enumerate(lines):
        if l.startswith(declaration):
            if declaration.endswith("(") and i + 1 < len(lines) and lines[i + 1].rstrip().endswith(";"):
                continue
            if l.rstrip().endswith(";"):
                continue
            matches.append(i)
    if len(matches) != 1:
        raise RuntimeError(f"expected 1 match for {declaration!r} in {path}, got {len(matches)}")
    s = matches[0]
    e = next(i for i in range(s + 1, len(lines)) if lines[i] == "}\n")
    return "".join(lines[s:e + 1])


def extract_root_bus_scan_snippet(probe_path):
    lines = probe_path.read_text().splitlines(keepends=True)
    s, = (i for i, l in enumerate(lines) if l.startswith("int pci_scan_root_bus_bridge("))
    e = next(i for i in range(s + 1, len(lines)) if lines[i] == "}\n")
    return "".join(lines[s:e + 1])


MUTATIONS = {
    "drop-root-bus-extend": (
        "if (found && b->busn_res.end > bus)\n"
        "\t\tmax = pci_scan_child_bus_extend(b, b->busn_res.end - bus);\n"
        "\telse\n"
        "\t\tmax = pci_scan_child_bus(b);",
        "(void)found; (void)bus; max = pci_scan_child_bus(b);",
    ),
    "drop-bus-found-guard": (
        "if (found && b->busn_res.end > bus)",
        "(void)found;\n\tif (b->busn_res.end > bus)",
    ),
    "drop-used-buses-underflow-guard": (
        "if (used_buses && available_buses > used_buses - 1)\n"
        "\t\t\t\tbuses = min(buses,\n"
        "\t\t\t\t\t    available_buses - (used_buses - 1));\n"
        "\t\t\telse\n"
        "\t\t\t\tbuses = 0;",
        "buses = min(buses, available_buses - used_buses + 1);",
    ),
    "drop-normal-before-hotplug-pass": (
        "if (available_buses && hotplug_bridges && normal_bridges) {",
        "if (0 && available_buses && hotplug_bridges && normal_bridges) {",
    ),
    "drop-root-mmio-distribute": (
        "if (bus->self || !list_is_singular(&bus->devices))\n"
        "\t\treturn false;",
        "return false;",
    ),
    "drop-has-hotplug-guard": (
        "if (!sole->is_hotplug_bridge &&\n"
        "\t    !pci_bus_has_hotplug_bridge(sole->subordinate))\n"
        "\t\treturn false;",
        "if (0)\n\t\treturn false;",
    ),
    "drop-claimed-window-guard": (
        "if (!r || r == &ioport_resource || r == &iomem_resource ||\n"
        "\t\t\t    r->child || (r->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED)))",
        "if (!r || r == &ioport_resource || r == &iomem_resource ||\n"
        "\t\t\t    (r->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED)))",
    ),
    "drop-32bit-high-skip": (
        "if (i == 1 || (i == 2 && !want_64)) {",
        "if (0) {",
    ),
    "drop-singular-guard": (
        "if (bus->self || !list_is_singular(&bus->devices))\n"
        "\t\treturn false;",
        "if (bus->self || list_empty(&bus->devices))\n"
        "\t\treturn false;",
    ),
    "drop-disabled-avail-guard": (
        "if (!available[i].flags ||\n"
        "\t\t    (available[i].flags & IORESOURCE_DISABLED))\n"
        "\t\t\tcontinue;\n"
        "\n"
        "\t\t/*\n"
        "\t\t * The alignment of this bridge is yet to be considered,",
        "/*\n"
        "\t\t * The alignment of this bridge is yet to be considered,",
    ),
    "drop-remove-bridge-bars": (
        "if (!pci_root_bus_remove_bridge_bars(&cand, bridge, r,\n"
        "\t\t\t\t\t\t\t     (u64)region.start))\n"
        "\t\t\t\tcontinue;",
        "(void)pci_root_bus_remove_bridge_bars;",
    ),
    "drop-min-io-clamp": (
        "if (cand.start < min_addr) {\n"
        "\t\t\t\tif (min_addr > cand.end)\n"
        "\t\t\t\t\tcontinue;\n"
        "\t\t\t\tcand.start = min_addr;\n"
        "\t\t\t}",
        "(void)min_addr;",
    ),
    "regress-start-doubling": (
        "available[i].start = available[i].end + 1;",
        "available[i].start += available[i].end + 1;",
    ),
    "drop-pref-fallback-guard": (
        "if (i == 1 && !available[2].flags) {",
        "if (0 && i == 1 && !available[2].flags) {",
    ),
    "drop-disabled-not-assigned-allow": (
        "if (r->flags && !(r->flags & (IORESOURCE_STARTALIGN | IORESOURCE_DISABLED)))",
        "if (r->flags && !(r->flags & IORESOURCE_STARTALIGN))",
    ),
    "drop-cardbus-hdr-check": (
        "if (sole->hdr_type != PCI_HEADER_TYPE_BRIDGE || !sole->subordinate ||",
        "if (!pci_is_bridge(sole) || !sole->subordinate ||",
    ),
    "drop-post-align-check": (
        "if (!pci_root_bus_align_start(&cand, r->start,\n"
        "\t\t\t\t\t\t      (u64)region.start,\n"
        "\t\t\t\t\t\t      b_align))\n"
        "\t\t\t\tcontinue;",
        "(void)b_align;",
    ),
    "drop-distribute-win-align": (
        "new_size = ALIGN_DOWN_IF_NONZERO(new_size, win_align);",
        "(void)win_align;",
    ),
    "drop-disabled-bridge-win-align": (
        "if (!align) {\n"
        "\t\t\t\tunsigned long flags = available[i].flags;",
        "if (0 && !align) {\n"
        "\t\t\t\tunsigned long flags = available[i].flags;",
    ),
    "drop-bar-bus-align": (
        "if (!pci_root_bus_align_start(cand, root_res->start,\n"
        "\t\t\t\t\t      region_start, align))\n"
        "\t\t\treturn false;",
        "cand->start = align ? ALIGN(cand->start, align) : cand->start;\n"
        "\t\tif (cand->start > cand->end)\n"
        "\t\t\treturn false;",
    ),
    "drop-want-zero-guard": (
        "if (!b_res->flags || !want ||",
        "if (!b_res->flags ||",
    ),
    "prefer-tiny-high-window": (
        "if (!available[i].flags ||\n"
        "\t\t\t    cand_size > best_size ||\n"
        "\t\t\t    (cand_size == best_size && cand_high && !best_high)) {",
        "if (!available[i].flags ||\n"
        "\t\t\t    (cand_high && !best_high) ||\n"
        "\t\t\t    (cand_high == best_high && cand_size > best_size)) {",
    ),
    "drop-remove-dev-add-size": (
        "size += dev_res->add_size;",
        "(void)dev_res;",
    ),
    "drop-remove-dev-min-align": (
        "if ((res->flags & IORESOURCE_STARTALIGN) &&\n"
        "\t\t\t    dev_res->min_align > align)\n"
        "\t\t\t\talign = dev_res->min_align;",
        "if (0 && (res->flags & IORESOURCE_STARTALIGN) &&\n"
        "\t\t\t    dev_res->min_align > align)\n"
        "\t\t\t\talign = dev_res->min_align;",
    ),
    "subtract-receiving-bridge-add-size": (
        "if (!keep_bridge_add_size && pci_resource_is_bridge_win(resno))\n"
        "\t\t\tres_add_list = NULL;",
        "if (0 && !keep_bridge_add_size && pci_resource_is_bridge_win(resno))\n"
        "\t\t\tres_add_list = NULL;",
    ),
}

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t resource_size_t;
typedef uint64_t u64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;

#define EINVAL 22
#define U32_MAX ((u32)~0U)
#define SZ_1K (1024ULL)
#define SZ_1M (1024ULL * 1024ULL)
#define SZ_4G (4ULL * 1024ULL * 1024ULL * 1024ULL)
#define PCIBIOS_MIN_IO  0x1000ULL
#define PCIBIOS_MIN_MEM 0x100000ULL

#define PCI_MAX_NR_DEVS 32
#define PCI_DEVFN(slot, func) ((((slot) & 0x1f) << 3) | ((func) & 0x07))

#define PCI_HEADER_TYPE_NORMAL  0
#define PCI_HEADER_TYPE_BRIDGE  1
#define PCI_HEADER_TYPE_CARDBUS 2

#define IORESOURCE_TYPE_BITS	0x00001f00
#define IORESOURCE_IO		0x00000100
#define IORESOURCE_MEM		0x00000200
#define IORESOURCE_PREFETCH	0x00002000
#define IORESOURCE_MEM_64	0x00100000
#define IORESOURCE_BUS		0x01000000
#define IORESOURCE_STARTALIGN	0x00040000
#define IORESOURCE_DISABLED	0x10000000
#define IORESOURCE_UNSET	0x20000000

#define PCI_BRIDGE_IO_WINDOW		7
#define PCI_BRIDGE_MEM_WINDOW		8
#define PCI_BRIDGE_PREF_MEM_WINDOW	9
#define PCI_BRIDGE_RESOURCES		7
#define PCI_BRIDGE_RESOURCE_END		9
#define PCI_P2P_BRIDGE_RESOURCE_NUM	3
#define PCI_NUM_RESOURCES		17

#define ALIGN(x, a)		(((x) + ((a) - 1)) & ~((a) - 1))
#define ALIGN_DOWN(x, a)	((x) & ~((a) - 1))
#define ALIGN_DOWN_IF_NONZERO(addr, align) \
	((align) ? ALIGN_DOWN((addr), (align)) : (addr))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define div64_ul(n, d) ((d) ? ((uint64_t)(n) / (uint64_t)(d)) : 0)

#define EXPORT_SYMBOL(x)
#define EXPORT_SYMBOL_GPL(x)
#define __maybe_unused __attribute__((unused))

struct list_head {
	struct list_head *next, *prev;
};

#define LIST_HEAD(name) struct list_head name = { &(name), &(name) }

static inline void INIT_LIST_HEAD(struct list_head *list)
{
	list->next = list;
	list->prev = list;
}

static inline int list_empty(const struct list_head *head)
{
	return head->next == head;
}

static inline int list_is_singular(const struct list_head *head)
{
	return !list_empty(head) && (head->next == head->prev);
}

static inline void list_add_tail(struct list_head *new, struct list_head *head)
{
	struct list_head *prev = head->prev;

	head->prev = new;
	new->next = head;
	new->prev = prev;
	prev->next = new;
}

static inline void list_del(struct list_head *entry)
{
	entry->next->prev = entry->prev;
	entry->prev->next = entry->next;
	entry->next = entry;
	entry->prev = entry;
}

#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - __builtin_offsetof(type, member)))
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_first_entry(ptr, type, member) \
	list_entry((ptr)->next, type, member)
#define list_for_each_entry(pos, head, member) \
	for (pos = list_first_entry(head, typeof(*pos), member); \
	     &pos->member != (head); \
	     pos = list_entry(pos->member.next, typeof(*pos), member))
#define list_for_each_entry_safe(pos, n, head, member) \
	for (pos = list_first_entry(head, typeof(*pos), member), \
	     n = list_entry(pos->member.next, typeof(*pos), member); \
	     &pos->member != (head); \
	     pos = n, n = list_entry(n->member.next, typeof(*pos), member))

struct resource {
	resource_size_t start;
	resource_size_t end;
	const char *name;
	unsigned long flags;
	struct resource *parent, *sibling, *child;
};

struct resource_entry {
	struct list_head node;
	struct resource *res;
	resource_size_t offset;
};

#define resource_list_for_each_entry(entry, list) \
	list_for_each_entry(entry, list, node)

static inline resource_size_t resource_size(const struct resource *res)
{
	return res->end - res->start + 1;
}

static inline void resource_set_size(struct resource *res, resource_size_t size)
{
	res->end = res->start + size - 1;
}

static inline bool resource_assigned(const struct resource *res)
{
	return res->parent != NULL;
}

static struct resource ioport_resource;
static struct resource iomem_resource;

struct pci_bus_region {
	u64 start;
	u64 end;
};

struct device {
	int dummy;
};

struct pci_dev;

struct pci_bus {
	struct device dev;
	struct list_head node;
	struct pci_dev *self;
	struct pci_bus *parent;
	struct list_head devices;
	struct list_head children;
	struct resource busn_res;
	struct resource *resource[6];
	resource_size_t mem_offset;
	bool use_explicit_offset;
	unsigned int number;
	unsigned int is_added;
	unsigned int nr_res;
};

struct pci_dev {
	struct list_head bus_list;
	struct pci_bus *bus;
	struct pci_bus *subordinate;
	struct resource resource[PCI_NUM_RESOURCES];
	const char *name;
	u8 hdr_type;
	bool is_hotplug_bridge;
	bool is_bridge_dev;
	bool is_virtfn;
	bool configured;
	unsigned int extra_child_buses;
	unsigned int sec_bus;
	unsigned int sub_bus;
	unsigned int orig_sec;
	unsigned int orig_sub;
	unsigned int dev_index;
};

struct pci_host_bridge {
	struct pci_bus *bus;
	struct list_head windows;
	unsigned int busnr;
};

struct pci_dev_resource {
	struct list_head list;
	struct resource *res;
	resource_size_t add_size;
	resource_size_t min_align;
};

#define pci_resource_n(dev, i) (&(dev)->resource[i])
#define pci_resource_num(dev, res) ((int)((res) - &(dev)->resource[0]))
#define pci_dev_for_each_resource(dev, r) \
	for (int _ri = 0; _ri < PCI_NUM_RESOURCES && ((r) = &(dev)->resource[_ri]); _ri++)

#define pci_bus_for_each_resource(bus, r) \
	for (unsigned int _bi = 0; _bi < (bus)->nr_res && ((r) = (bus)->resource[_bi], 1); _bi++)

#define dev_dbg(d, fmt, ...) ((void)(d))
#define dev_info(d, fmt, ...) ((void)(d))
#define pci_dbg(d, fmt, ...) ((void)(d))
#define pci_warn(d, fmt, ...) ((void)(d))
#define pci_err(d, fmt, ...) ((void)(d))

static inline bool pci_is_bridge(struct pci_dev *dev)
{
	return dev->is_bridge_dev;
}

static inline bool pci_resource_is_bridge_win(int resno)
{
	return resno >= PCI_BRIDGE_RESOURCES &&
	       resno <= PCI_BRIDGE_RESOURCE_END;
}

#define for_each_pci_bridge(dev, bus) \
	list_for_each_entry(dev, &(bus)->devices, bus_list) \
		if (pci_is_bridge(dev))

static unsigned long pci_hotplug_bus_size = 1;
static resource_size_t pci_hotplug_io_size = 256;
static resource_size_t pci_hotplug_mmio_size = 2 * 1024 * 1024;
static resource_size_t pci_hotplug_mmio_pref_size = 2 * 1024 * 1024;

static struct pci_bus *last_registered_bus;
static unsigned int bus_insert_end;
static unsigned int bus_update_end;
static unsigned int scan_extend_calls;
static unsigned int last_scan_extend_avail;
static bool stub_only_record_scan;
static unsigned int force_used_buses_extra;
static struct pci_bus *bus_registry[256];

static int pci_register_host_bridge(struct pci_host_bridge *bridge)
{
	bridge->bus = last_registered_bus;
	bridge->bus->number = bridge->busnr;
	bridge->bus->busn_res.start = bridge->busnr;
	if (bridge->bus->busn_res.end == 0 && bus_insert_end)
		bridge->bus->busn_res.end = bus_insert_end;
	return 0;
}

static void pci_bus_insert_busn_res(struct pci_bus *b, int start, int end)
{
	b->busn_res.start = start;
	b->busn_res.end = end;
	b->busn_res.flags = IORESOURCE_BUS;
	bus_insert_end = end;
}

static void pci_bus_update_busn_res_end(struct pci_bus *b, int end)
{
	b->busn_res.end = end;
	bus_update_end = end;
}

static int pci_scan_slot(struct pci_bus *bus, int devfn)
{
	(void)bus;
	(void)devfn;
	return 0;
}

static unsigned int pci_iov_bus_range(struct pci_bus *bus)
{
	return bus->number == 0 ? force_used_buses_extra : 0;
}

static void pcibios_fixup_bus(struct pci_bus *bus)
{
	(void)bus;
}

static unsigned int pci_scan_child_bus_extend(struct pci_bus *bus,
					      unsigned int available_buses);

static unsigned int pci_scan_bridge_extend(struct pci_bus *bus,
					   struct pci_dev *dev,
					   unsigned int max,
					   unsigned int available_buses,
					   int pass)
{
	struct pci_bus *child = dev->subordinate;

	if (!child)
		return max;

	if (!pass) {
		if (!dev->configured)
			return max;
		child->busn_res.start = dev->orig_sec;
		child->busn_res.end = dev->orig_sub;
		max = pci_scan_child_bus_extend(child, dev->orig_sub - dev->orig_sec);
		return max > dev->orig_sub ? max : dev->orig_sub;
	}

	if (dev->configured)
		return max;

	unsigned int next_busnr = max + 1;

	if (next_busnr > bus->busn_res.end)
		return max;

	child->number = next_busnr;
	child->busn_res.start = next_busnr;
	child->busn_res.end = bus->busn_res.end;
	child->self = dev;
	child->parent = bus;
	dev->sec_bus = next_busnr;
	bus_registry[next_busnr] = child;

	max++;
	if (available_buses)
		available_buses--;

	max = pci_scan_child_bus_extend(child, available_buses);
	if (max > bus->busn_res.end)
		max = bus->busn_res.end;
	child->busn_res.end = max;
	dev->sub_bus = max;
	return max;
}

static void pcibios_resource_to_bus(struct pci_bus *bus,
				    struct pci_bus_region *region,
				    struct resource *res)
{
	resource_size_t offset = 0;

	if (res->flags & IORESOURCE_MEM) {
		if (bus && bus->use_explicit_offset)
			offset = bus->mem_offset;
		else if (res->start >= 0xa00000000ULL &&
			 res->start < 0xb00000000ULL)
			offset = 0xa00000000ULL;
	}
	region->start = res->start - offset;
	region->end = res->end - offset;
}

static resource_size_t pci_resource_alignment(struct pci_dev *dev,
					      struct resource *res)
{
	if (!res->flags || (res->flags & IORESOURCE_DISABLED))
		return 0;
	if (res->flags & IORESOURCE_STARTALIGN)
		return res->start;
	if (dev && pci_resource_num(dev, res) < PCI_BRIDGE_RESOURCES)
		return resource_size(res);
	if (res->flags & IORESOURCE_MEM)
		return SZ_1M;
	if (res->flags & IORESOURCE_IO)
		return 4 * SZ_1K;
	return 0;
}

static resource_size_t pci_min_window_alignment(struct pci_bus *bus,
						unsigned long type)
{
	(void)bus;
	if (type & IORESOURCE_MEM)
		return SZ_1M;
	if (type & IORESOURCE_IO)
		return 4 * SZ_1K;
	return 1;
}

static struct resource *pbus_select_window(struct pci_bus *bus,
					   struct resource *res)
{
	struct pci_dev *bridge = bus->self;

	if (!bridge || !res->flags)
		return NULL;
	if (res->flags & IORESOURCE_IO)
		return &bridge->resource[PCI_BRIDGE_IO_WINDOW];
	if (res->flags & IORESOURCE_PREFETCH)
		return &bridge->resource[PCI_BRIDGE_PREF_MEM_WINDOW];
	if (res->flags & IORESOURCE_MEM)
		return &bridge->resource[PCI_BRIDGE_MEM_WINDOW];
	return NULL;
}

static struct pci_dev_resource *res_to_dev_res(struct list_head *list,
					       struct resource *res)
{
	struct pci_dev_resource *dev_res;

	if (!list)
		return NULL;
	list_for_each_entry(dev_res, list, list) {
		if (dev_res->res == res)
			return dev_res;
	}
	return NULL;
}

static void pci_dev_res_remove_from_list(struct list_head *list,
					 struct resource *res)
{
	struct pci_dev_resource *dev_res, *tmp;

	if (!list)
		return;
	list_for_each_entry_safe(dev_res, tmp, list, list) {
		if (dev_res->res == res)
			list_del(&dev_res->list);
	}
}

static void add_dev_res_align(struct list_head *head, struct resource *res,
			      resource_size_t add_size,
			      resource_size_t min_align)
{
	struct pci_dev_resource *entry = calloc(1, sizeof(*entry));

	assert(entry);
	entry->res = res;
	entry->add_size = add_size;
	entry->min_align = min_align;
	list_add_tail(&entry->list, head);
}

static void add_dev_res(struct list_head *head, struct resource *res,
			resource_size_t add_size)
{
	add_dev_res_align(head, res, add_size, 0);
}

static unsigned int pci_scan_child_bus_real_or_stub(struct pci_bus *bus,
						    unsigned int avail);

static struct resource last_dist_avail[16][PCI_P2P_BRIDGE_RESOURCE_NUM];
static struct pci_bus *last_dist_bus[16];
static unsigned int dist_trace_count;

static void dist_trace_reset(void)
{
	dist_trace_count = 0;
}

static void pci_bus_distribute_available_resources(struct pci_bus *bus,
		    struct list_head *add_list,
		    struct resource available_in[PCI_P2P_BRIDGE_RESOURCE_NUM]);

static void record_and_dist(struct pci_bus *bus, struct list_head *add_list,
			    struct resource available_in[PCI_P2P_BRIDGE_RESOURCE_NUM])
{
	if (dist_trace_count < 16) {
		unsigned int k;

		last_dist_bus[dist_trace_count] = bus;
		for (k = 0; k < PCI_P2P_BRIDGE_RESOURCE_NUM; k++)
			last_dist_avail[dist_trace_count][k] = available_in[k];
		dist_trace_count++;
	}
	pci_bus_distribute_available_resources(bus, add_list, available_in);
}

/* Extracted kernel functions under test */
@EXTRACTED_FUNCTIONS@

static unsigned int pci_scan_child_bus_real_or_stub(struct pci_bus *bus,
						    unsigned int avail)
{
	scan_extend_calls++;
	last_scan_extend_avail = avail;
	if (stub_only_record_scan)
		return bus->busn_res.start;
	return pci_scan_child_bus_extend(bus, avail);
}

static void distribute_root(struct pci_bus *bus, struct list_head *add_list,
			    int tried_times)
{
	if (tried_times || !pci_root_bus_distribute_sole_bridge(bus, add_list))
		pci_root_bus_distribute_available_resources(bus, add_list);
}

static struct pci_bus *alloc_bus(unsigned int nr_res)
{
	struct pci_bus *b = calloc(1, sizeof(*b));

	assert(b);
	INIT_LIST_HEAD(&b->node);
	INIT_LIST_HEAD(&b->devices);
	INIT_LIST_HEAD(&b->children);
	b->nr_res = nr_res;
	return b;
}

static struct pci_dev *add_bridge(struct pci_bus *parent, struct pci_bus *sub,
				  bool hp, const char *name)
{
	struct pci_dev *d = calloc(1, sizeof(*d));

	assert(d);
	d->bus = parent;
	d->subordinate = sub;
	d->hdr_type = PCI_HEADER_TYPE_BRIDGE;
	d->is_bridge_dev = true;
	d->is_hotplug_bridge = hp;
	d->name = name;
	if (sub) {
		sub->self = d;
		sub->parent = parent;
		list_add_tail(&sub->node, &parent->children);
	}
	list_add_tail(&d->bus_list, &parent->devices);
	return d;
}

static struct pci_dev *add_endpoint(struct pci_bus *parent, const char *name)
{
	struct pci_dev *d = calloc(1, sizeof(*d));

	assert(d);
	d->bus = parent;
	d->hdr_type = PCI_HEADER_TYPE_NORMAL;
	d->is_bridge_dev = false;
	d->name = name;
	list_add_tail(&d->bus_list, &parent->devices);
	return d;
}

static void init_win_align(struct resource *r, resource_size_t size,
			   resource_size_t align, unsigned long flags)
{
	r->start = size ? align : 0;
	r->end = size ? r->start + size - 1 : (resource_size_t)-1;
	r->flags = flags | (size ? IORESOURCE_STARTALIGN : 0);
	r->parent = NULL;
	r->child = NULL;
}

static void init_win(struct resource *r, resource_size_t size, unsigned long flags)
{
	resource_size_t align = (flags & IORESOURCE_IO) ? 4 * SZ_1K : SZ_1M;

	init_win_align(r, size, align, flags);
}

static void init_bar(struct resource *r, resource_size_t size, unsigned long flags)
{
	r->start = 0;
	r->end = size - 1;
	r->flags = flags;
	r->parent = NULL;
	r->child = NULL;
}

static void init_root_res(struct resource *r, resource_size_t start,
			  resource_size_t end, unsigned long flags)
{
	r->start = start;
	r->end = end;
	r->flags = flags;
	r->parent = (flags & IORESOURCE_IO) ? &ioport_resource : &iomem_resource;
	r->child = NULL;
}

static void test_bus_dock_hotplug_split(void)
{
	struct pci_bus *b0 = alloc_bus(0);
	struct pci_bus *b1 = alloc_bus(0);
	struct pci_bus *b2 = alloc_bus(0);
	struct pci_bus *b3 = alloc_bus(0);
	struct pci_bus *b4 = alloc_bus(0);
	struct pci_bus *b5 = alloc_bus(0);
	struct pci_bus *b6 = alloc_bus(0);
	struct pci_dev *rp = add_bridge(b0, b1, false, "0001:00:00.0");
	struct pci_dev *up = add_bridge(b1, b2, false, "0001:01:00.0");
	struct pci_dev *d0 = add_bridge(b2, b3, false, "0001:02:00.0");
	struct pci_dev *d1 = add_bridge(b2, b4, true, "0001:02:01.0");
	struct pci_dev *d2 = add_bridge(b2, b5, true, "0001:02:02.0");
	struct pci_dev *d3 = add_bridge(b2, b6, true, "0001:02:03.0");
	struct resource bus_res = { .start = 0, .end = 0x7f, .flags = IORESOURCE_BUS };
	struct resource_entry win = { .res = &bus_res };
	struct pci_host_bridge hb = { .busnr = 0 };

	INIT_LIST_HEAD(&hb.windows);
	list_add_tail(&win.node, &hb.windows);
	b0->busn_res = bus_res;
	last_registered_bus = b0;
	stub_only_record_scan = false;
	force_used_buses_extra = 0;

	assert(pci_scan_root_bus_bridge(&hb) == 0);
	assert(rp->sec_bus == 0x01 && rp->sub_bus == 0x7e);
	assert(up->sec_bus == 0x02 && up->sub_bus == 0x7e);
	assert(d0->sec_bus == 0x03 && d0->sub_bus == 0x03);
	assert(d1->sec_bus == 0x04 && d1->sub_bus == 0x2c);
	assert(d2->sec_bus == 0x2d && d2->sub_bus == 0x55);
	assert(d3->sec_bus == 0x56 && d3->sub_bus == 0x7e);
	assert(d1->sub_bus - d1->sec_bus >= 5);
}

static void test_bus_nested_dock_at_boot(void)
{
	struct pci_bus *b0 = alloc_bus(0), *b1 = alloc_bus(0), *b2 = alloc_bus(0);
	struct pci_bus *d0b = alloc_bus(0), *d1b = alloc_bus(0), *d2b = alloc_bus(0), *d3b = alloc_bus(0);
	struct pci_bus *n2 = alloc_bus(0), *nd0b = alloc_bus(0), *nd1b = alloc_bus(0), *nd2b = alloc_bus(0), *nd3b = alloc_bus(0);
	struct pci_dev *rp = add_bridge(b0, b1, false, "rp");
	add_bridge(b1, b2, false, "up");
	struct pci_dev *d0 = add_bridge(b2, d0b, false, "d0");
	struct pci_dev *d1 = add_bridge(b2, d1b, true, "d1");
	struct pci_dev *d2 = add_bridge(b2, d2b, true, "d2");
	struct pci_dev *d3 = add_bridge(b2, d3b, true, "d3");
	add_bridge(d1b, n2, false, "nested-up");
	add_bridge(n2, nd0b, false, "nd0");
	struct pci_dev *nd1 = add_bridge(n2, nd1b, true, "nd1");
	struct pci_dev *nd2 = add_bridge(n2, nd2b, true, "nd2");
	struct pci_dev *nd3 = add_bridge(n2, nd3b, true, "nd3");
	struct resource bus_res = { .start = 0, .end = 0x7f, .flags = IORESOURCE_BUS };
	struct resource_entry win = { .res = &bus_res };
	struct pci_host_bridge hb = { .busnr = 0 };

	INIT_LIST_HEAD(&hb.windows);
	list_add_tail(&win.node, &hb.windows);
	b0->busn_res = bus_res;
	last_registered_bus = b0;
	stub_only_record_scan = false;
	force_used_buses_extra = 0;

	assert(pci_scan_root_bus_bridge(&hb) == 0);
	assert(rp->sub_bus <= 0x7f);
	assert(d0->sub_bus == d0->sec_bus);
	assert(d1->sub_bus - d1->sec_bus == 40);
	assert(d2->sub_bus - d2->sec_bus == 40);
	assert(d3->sub_bus - d3->sec_bus == 40);
	assert(nd1->sub_bus - nd1->sec_bus >= 10);
	assert(nd2->sub_bus - nd2->sec_bus >= 10);
	assert(nd3->sub_bus - nd3->sec_bus >= 10);
	assert(nd3->sub_bus <= d1->sub_bus);
}

static void test_bus_non_hotplug_unchanged(void)
{
	struct pci_bus *b0 = alloc_bus(0), *b1 = alloc_bus(0);
	struct pci_dev *rp = add_bridge(b0, b1, false, "rp");
	struct resource bus_res = { .start = 0, .end = 0x7f, .flags = IORESOURCE_BUS };
	struct resource_entry win = { .res = &bus_res };
	struct pci_host_bridge hb = { .busnr = 0 };

	add_endpoint(b1, "ep");
	INIT_LIST_HEAD(&hb.windows);
	list_add_tail(&win.node, &hb.windows);
	b0->busn_res = bus_res;
	last_registered_bus = b0;
	stub_only_record_scan = false;
	force_used_buses_extra = 0;

	assert(pci_scan_root_bus_bridge(&hb) == 0);
	assert(rp->sec_bus == 1 && rp->sub_bus == 1);

	struct pci_bus *rb0 = alloc_bus(0), *rb1 = alloc_bus(0), *rb2 = alloc_bus(0);
	struct pci_dev *rrp1 = add_bridge(rb0, rb1, false, "rp1");
	struct pci_dev *rrp2 = add_bridge(rb0, rb2, false, "rp2");
	struct resource rbus = { .start = 0, .end = 4, .flags = IORESOURCE_BUS };
	struct resource_entry rwin = { .res = &rbus };
	struct pci_host_bridge rhb = { .busnr = 0 };

	INIT_LIST_HEAD(&rhb.windows);
	list_add_tail(&rwin.node, &rhb.windows);
	rb0->busn_res = rbus;
	last_registered_bus = rb0;

	assert(pci_scan_root_bus_bridge(&rhb) == 0);
	assert(rrp1->sec_bus == 1 && rrp1->sub_bus == 1);
	assert(rrp2->sec_bus == 2 && rrp2->sub_bus == 2);
}

static void test_bus_no_busn_resource_passes_zero(void)
{
	struct pci_bus *b0 = alloc_bus(0);
	struct pci_host_bridge hb = { .busnr = 0 };

	INIT_LIST_HEAD(&hb.windows);
	last_registered_bus = b0;
	bus_insert_end = 0;
	scan_extend_calls = 0;
	last_scan_extend_avail = 99;
	stub_only_record_scan = true;
	force_used_buses_extra = 0;

	assert(pci_scan_root_bus_bridge(&hb) == 0);
	assert(bus_insert_end == 255);
	assert(scan_extend_calls == 1);
	assert(last_scan_extend_avail == 0);
	stub_only_record_scan = false;
}

static void test_bus_used_buses_underflow_guard(void)
{
	struct pci_bus *b0 = alloc_bus(0), *b1 = alloc_bus(0);
	struct pci_dev *hp = add_bridge(b0, b1, true, "hp");

	b0->busn_res.start = 0;
	b0->busn_res.end = 0x7f;
	b0->busn_res.flags = IORESOURCE_BUS;
	stub_only_record_scan = false;
	force_used_buses_extra = 10;

	unsigned int max = pci_scan_child_bus_extend(b0, 4);

	force_used_buses_extra = 0;
	assert(hp->sec_bus == 11 && hp->sub_bus == 11);
	assert(max == 11);
}

static void test_bus_multiport_normal_before_hotplug(void)
{
	struct pci_bus *b0 = alloc_bus(0), *b1 = alloc_bus(0), *b2 = alloc_bus(0);
	struct pci_bus *nb3 = alloc_bus(0), *nb4 = alloc_bus(0), *nb5 = alloc_bus(0);
	struct pci_dev *hp = add_bridge(b0, b1, true, "00:00.0");
	struct pci_dev *norm = add_bridge(b0, b2, false, "00:01.0");
	struct pci_dev *up = add_bridge(b2, nb3, false, "switch-up");
	struct pci_dev *dn1 = add_bridge(nb3, nb4, false, "switch-dn1");
	struct pci_dev *dn2 = add_bridge(nb3, nb5, false, "switch-dn2");
	struct resource bus_res = { .start = 0, .end = 0x7f, .flags = IORESOURCE_BUS };
	struct resource_entry win = { .res = &bus_res };
	struct pci_host_bridge hb = { .busnr = 0 };

	INIT_LIST_HEAD(&hb.windows);
	list_add_tail(&win.node, &hb.windows);
	b0->busn_res = bus_res;
	last_registered_bus = b0;
	stub_only_record_scan = false;
	force_used_buses_extra = 0;

	assert(pci_scan_root_bus_bridge(&hb) == 0);
	assert(norm->sec_bus == 1 && norm->sub_bus == 4);
	assert(up->sec_bus == 2 && up->sub_bus == 4);
	assert(dn1->sec_bus == 3 && dn1->sub_bus == 3);
	assert(dn2->sec_bus == 4 && dn2->sub_bus == 4);
	assert(hp->sec_bus == 5 && hp->sub_bus == 0x7f);
}

static void test_mmio_apple_pciec_distribution(void)
{
	struct pci_bus *b0 = alloc_bus(3), *b1 = alloc_bus(0), *b2 = alloc_bus(0);
	struct pci_bus *d0b = alloc_bus(0), *d1b = alloc_bus(0), *d2b = alloc_bus(0), *d3b = alloc_bus(0);
	struct resource r_pref64, r_np, r_pref32;
	struct pci_dev *rp = add_bridge(b0, b1, false, "rp");
	struct pci_dev *up = add_bridge(b1, b2, false, "up");
	struct pci_dev *d0 = add_bridge(b2, d0b, false, "d0");
	struct pci_dev *d1 = add_bridge(b2, d1b, true, "d1");
	struct pci_dev *d2 = add_bridge(b2, d2b, true, "d2");
	struct pci_dev *d3 = add_bridge(b2, d3b, true, "d3");
	LIST_HEAD(realloc_head);

	init_root_res(&r_pref64, 0x800000000ULL, 0x9ffffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH);
	init_root_res(&r_np, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	init_root_res(&r_pref32, 0xa40000000ULL, 0xa7fffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH);
	b0->resource[0] = &r_pref64;
	b0->resource[1] = &r_np;
	b0->resource[2] = &r_pref32;

	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 11 * SZ_1M, IORESOURCE_MEM);
	init_win(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 10 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	init_win(&up->resource[PCI_BRIDGE_MEM_WINDOW], 11 * SZ_1M, IORESOURCE_MEM);
	init_win(&up->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 10 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	init_win(&d0->resource[PCI_BRIDGE_MEM_WINDOW], 0, 0);
	init_win(&d0->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 0, 0);
	init_win(&d1->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&d1->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	init_win(&d2->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&d2->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	init_win(&d3->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&d3->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);

	add_dev_res(&realloc_head, &d1->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M);
	distribute_root(b0, &realloc_head, 0);

	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 1023 * SZ_1M);
	assert(resource_size(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 8192 * SZ_1M);
	assert(resource_size(&d1->resource[PCI_BRIDGE_MEM_WINDOW]) == 341 * SZ_1M);
	assert(resource_size(&d2->resource[PCI_BRIDGE_MEM_WINDOW]) == 341 * SZ_1M);
	assert(resource_size(&d3->resource[PCI_BRIDGE_MEM_WINDOW]) == 341 * SZ_1M);
	assert(resource_size(&d1->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 2730 * SZ_1M);
	assert(resource_size(&d2->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 2730 * SZ_1M);
	assert(resource_size(&d3->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 2730 * SZ_1M);
}

static void test_mmio_disabled_slot_with_add_list_no_deref(void)
{
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0), *b2 = alloc_bus(0);
	struct pci_bus *s1b = alloc_bus(0), *s2b = alloc_bus(0);
	struct resource r_np;
	struct pci_dev *rp = add_bridge(b0, b1, false, "rp");
	struct pci_dev *up = add_bridge(b1, b2, false, "up");
	struct pci_dev *s1 = add_bridge(b2, s1b, true, "s1");
	struct pci_dev *s2 = add_bridge(b2, s2b, true, "s2");
	LIST_HEAD(realloc_head);

	init_root_res(&r_np, 0xa00100000ULL, 0xa0fffffffULL, IORESOURCE_MEM);
	b0->resource[0] = &r_np;
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&up->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	/* s1 has unused {0, 0} window; s2 has 2 MiB window NOT in realloc_head. */
	s1->resource[PCI_BRIDGE_MEM_WINDOW].flags = 0;
	s1->resource[PCI_BRIDGE_MEM_WINDOW].start = 0;
	s1->resource[PCI_BRIDGE_MEM_WINDOW].end = 0;
	init_win(&s2->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	/* Disabled I/O windows on all bridges: must never underflow or deref NULL. */
	rp->resource[PCI_BRIDGE_IO_WINDOW].flags = IORESOURCE_IO | IORESOURCE_DISABLED;
	up->resource[PCI_BRIDGE_IO_WINDOW].flags = IORESOURCE_IO | IORESOURCE_DISABLED;
	s1->resource[PCI_BRIDGE_IO_WINDOW].flags = IORESOURCE_IO | IORESOURCE_DISABLED;
	s2->resource[PCI_BRIDGE_IO_WINDOW].flags = IORESOURCE_IO | IORESOURCE_DISABLED;

	distribute_root(b0, &realloc_head, 0);

	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 255 * SZ_1M);
	assert(s1->resource[PCI_BRIDGE_IO_WINDOW].flags == (IORESOURCE_IO | IORESOURCE_DISABLED));
	assert(resource_size(&s2->resource[PCI_BRIDGE_MEM_WINDOW]) == 128 * SZ_1M);
	assert((resource_size(&s2->resource[PCI_BRIDGE_MEM_WINDOW]) & (SZ_1M - 1)) == 0);

	/* Direct empty {0, -1} slot with non-NULL add_list must not touch bridge window. */
	struct pci_bus *eb0 = alloc_bus(0), *eb1 = alloc_bus(0);
	struct pci_dev *erp = add_bridge(eb0, eb1, true, "erp");
	struct resource empty_avail[PCI_P2P_BRIDGE_RESOURCE_NUM] = {};
	LIST_HEAD(empty_add_list);

	empty_avail[1].end = (resource_size_t)-1;
	init_win(&erp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	pci_bus_distribute_available_resources(eb1, &empty_add_list, empty_avail);
	assert(resource_size(&erp->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);

	/* Disabled slot carrying a non-zero range must also be skipped. */
	struct resource disabled_avail[PCI_P2P_BRIDGE_RESOURCE_NUM] = {};

	disabled_avail[1].start = 0xa00100000ULL;
	disabled_avail[1].end = 0xa0fffffffULL;
	disabled_avail[1].flags = IORESOURCE_MEM | IORESOURCE_DISABLED;
	pci_bus_distribute_available_resources(eb1, &empty_add_list, disabled_avail);
	assert(resource_size(&erp->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);
}

static void test_mmio_unaligned_and_bus_offset(void)
{
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0);
	struct resource r_np;
	struct pci_dev *rp = add_bridge(b0, b1, true, "rp");

	b0->use_explicit_offset = true;
	b0->mem_offset = 0x100080000ULL;
	/* CPU [0x100100000..0x1004fffff] -> bus [0x80000..0x47ffff] (unaligned). */
	init_root_res(&r_np, 0x100100000ULL, 0x1004fffffULL, IORESOURCE_MEM);
	b0->resource[0] = &r_np;
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0, NULL, 0);
	/* After aligning bus start (+512 KiB) and CPU start (+512 KiB), 3 MiB remains. */
	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 3 * SZ_1M);

	/* Tight unaligned window: raw size is 2.5 MiB (>= 2 MiB), aligned size is 1 MiB (< 2 MiB). */
	struct pci_bus *tb0 = alloc_bus(1), *tb1 = alloc_bus(0);
	struct resource tr_np;
	struct pci_dev *trp = add_bridge(tb0, tb1, true, "trp");

	tb0->use_explicit_offset = true;
	tb0->mem_offset = 0x100080000ULL;
	init_root_res(&tr_np, 0x100100000ULL, 0x10037ffffULL, IORESOURCE_MEM);
	tb0->resource[0] = &tr_np;
	init_win(&trp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(tb0, NULL, 0);
	assert(resource_size(&trp->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);
}

static void test_mmio_root_port_bars_subtracted(void)
{
	/* Case A: 64 KiB BAR0 consumes 1 MiB after bridge-window 1 MiB alignment. */
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0);
	struct resource r_np;
	struct pci_dev *rp = add_bridge(b0, b1, true, "rp");

	init_root_res(&r_np, 0xa00100000ULL, 0xa00ffffffULL, IORESOURCE_MEM); /* 15 MiB */
	b0->resource[0] = &r_np;
	init_bar(&rp->resource[0], 64 * SZ_1K, IORESOURCE_MEM);
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0, NULL, 0);
	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 14 * SZ_1M);

	/* Case B: 16 MiB BAR0 out of 64 MiB leaves 48 MiB. */
	struct pci_bus *b0b = alloc_bus(1), *b1b = alloc_bus(0);
	struct resource r_npb;
	struct pci_dev *rpb = add_bridge(b0b, b1b, true, "rpb");

	init_root_res(&r_npb, 0xa00000000ULL, 0xa03ffffffULL, IORESOURCE_MEM); /* 64 MiB */
	b0b->resource[0] = &r_npb;
	init_bar(&rpb->resource[0], 16 * SZ_1M, IORESOURCE_MEM);
	init_win(&rpb->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0b, NULL, 0);
	assert(resource_size(&rpb->resource[PCI_BRIDGE_MEM_WINDOW]) == 48 * SZ_1M);

	/* Case C: tight 3 MiB window with 2 MiB BAR0 leaves only 1 MiB (< 2 MiB b_res). */
	struct pci_bus *b0c = alloc_bus(1), *b1c = alloc_bus(0);
	struct resource r_npc;
	struct pci_dev *rpc = add_bridge(b0c, b1c, true, "rpc");

	init_root_res(&r_npc, 0xa00100000ULL, 0xa003fffffULL, IORESOURCE_MEM); /* 3 MiB */
	b0c->resource[0] = &r_npc;
	init_bar(&rpc->resource[0], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&rpc->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0c, NULL, 0);
	assert(resource_size(&rpc->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);

	/* Case D: 16 MiB BAR0 on unaligned [0xa00100000..0xa03ffffff] aligns BAR to 16 MiB. */
	struct pci_bus *b0d = alloc_bus(1), *b1d = alloc_bus(0);
	struct resource r_npd;
	struct pci_dev *rpd = add_bridge(b0d, b1d, true, "rpd");

	init_root_res(&r_npd, 0xa00100000ULL, 0xa03ffffffULL, IORESOURCE_MEM);
	b0d->resource[0] = &r_npd;
	init_bar(&rpd->resource[0], 16 * SZ_1M, IORESOURCE_MEM);
	init_win(&rpd->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0d, NULL, 0);
	/* BAR0 takes [0xa01000000..0xa01ffffff], leaving 32 MiB [0xa02000000..0xa03ffffff]. */
	assert(resource_size(&rpd->resource[PCI_BRIDGE_MEM_WINDOW]) == 32 * SZ_1M);

	/* Case E: bridge window requiring 4 MiB alignment respects IORESOURCE_STARTALIGN. */
	struct pci_bus *b0e = alloc_bus(1), *b1e = alloc_bus(0);
	struct resource r_npe;
	struct pci_dev *rpe = add_bridge(b0e, b1e, true, "rpe");

	init_root_res(&r_npe, 0xa00100000ULL, 0xa00ffffffULL, IORESOURCE_MEM);
	b0e->resource[0] = &r_npe;
	init_win_align(&rpe->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M,
		       4 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0e, NULL, 0);
	/* Aligning 0xa00100000 up to 4 MiB -> 0xa00400000..0xa00ffffff (12 MiB). */
	assert(resource_size(&rpe->resource[PCI_BRIDGE_MEM_WINDOW]) == 12 * SZ_1M);

	/*
	 * Case F: host bridge offset not aligned to 16 MiB BAR0 alignment.
	 * CPU [0x101000000..0x104ffffff] -> bus [0x800000..0x47fffff].
	 * Bus-space align moves start to bus 0x1000000 (CPU 0x101800000),
	 * CPU-space align moves start to 0x102000000, BAR0 ends at 0x102ffffff,
	 * leaving 32 MiB [0x103000000..0x104ffffff].
	 */
	struct pci_bus *b0f = alloc_bus(1), *b1f = alloc_bus(0);
	struct resource r_npf;
	struct pci_dev *rpf = add_bridge(b0f, b1f, true, "rpf");

	b0f->use_explicit_offset = true;
	b0f->mem_offset = 0x100800000ULL;
	init_root_res(&r_npf, 0x101000000ULL, 0x104ffffffULL, IORESOURCE_MEM);
	b0f->resource[0] = &r_npf;
	init_bar(&rpf->resource[0], 16 * SZ_1M, IORESOURCE_MEM);
	init_win(&rpf->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0f, NULL, 0);
	assert(resource_size(&rpf->resource[PCI_BRIDGE_MEM_WINDOW]) == 32 * SZ_1M);
}

static void test_io_min_clamped(void)
{
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0);
	struct resource r_io;
	struct pci_dev *rp = add_bridge(b0, b1, true, "rp");

	init_root_res(&r_io, 0x0, 0xffff, IORESOURCE_IO);
	b0->resource[0] = &r_io;
	init_win(&rp->resource[PCI_BRIDGE_IO_WINDOW], 4 * SZ_1K, IORESOURCE_IO);

	distribute_root(b0, NULL, 0);
	/* PCIBIOS_MIN_IO (0x1000) leaves 60 KiB. */
	assert(resource_size(&rp->resource[PCI_BRIDGE_IO_WINDOW]) == 60 * SZ_1K);

	/* Non-zero start below PCIBIOS_MIN_IO: [0x400..0xffff] -> 60 KiB. */
	struct pci_bus *nb0 = alloc_bus(1), *nb1 = alloc_bus(0);
	struct resource nr_io;
	struct pci_dev *nrp = add_bridge(nb0, nb1, true, "nrp");

	init_root_res(&nr_io, 0x400, 0xffff, IORESOURCE_IO);
	nb0->resource[0] = &nr_io;
	init_win(&nrp->resource[PCI_BRIDGE_IO_WINDOW], 4 * SZ_1K, IORESOURCE_IO);

	distribute_root(nb0, NULL, 0);
	assert(resource_size(&nrp->resource[PCI_BRIDGE_IO_WINDOW]) == 60 * SZ_1K);

	/* Completely below PCIBIOS_MIN_IO: [0x400..0xfff] -> skipped. */
	struct pci_bus *sb0 = alloc_bus(1), *sb1 = alloc_bus(0);
	struct resource sr_io;
	struct pci_dev *srp = add_bridge(sb0, sb1, true, "srp");

	init_root_res(&sr_io, 0x400, 0xfff, IORESOURCE_IO);
	sb0->resource[0] = &sr_io;
	init_win(&srp->resource[PCI_BRIDGE_IO_WINDOW], 4 * SZ_1K, IORESOURCE_IO);

	distribute_root(sb0, NULL, 0);
	assert(resource_size(&srp->resource[PCI_BRIDGE_IO_WINDOW]) == 4 * SZ_1K);

	/* Non-zero start below PCIBIOS_MIN_MEM: [0x40000..0x3fffff] -> 3 MiB. */
	struct pci_bus *mb0 = alloc_bus(1), *mb1 = alloc_bus(0);
	struct resource mr_mem;
	struct pci_dev *mrp = add_bridge(mb0, mb1, true, "mrp");

	init_root_res(&mr_mem, 0x40000, 0x3fffff, IORESOURCE_MEM);
	mb0->resource[0] = &mr_mem;
	init_win(&mrp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(mb0, NULL, 0);
	assert(resource_size(&mrp->resource[PCI_BRIDGE_MEM_WINDOW]) == 3 * SZ_1M);
}

static void test_mmio_high_base_multi_sibling(void)
{
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0), *b2 = alloc_bus(0);
	struct pci_bus *d1b = alloc_bus(0), *d2b = alloc_bus(0), *d3b = alloc_bus(0);
	struct resource r_pref64;
	struct pci_dev *rp = add_bridge(b0, b1, false, "rp");
	struct pci_dev *up = add_bridge(b1, b2, false, "up");
	struct pci_dev *d1 = add_bridge(b2, d1b, true, "d1");
	struct pci_dev *d2 = add_bridge(b2, d2b, true, "d2");
	struct pci_dev *d3 = add_bridge(b2, d3b, true, "d3");

	/* High 64-bit base at bit 63: += start doubling would wrap immediately. */
	init_root_res(&r_pref64, 0x8000000000000000ULL, 0x800000007fffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH);
	b0->resource[0] = &r_pref64;

	init_win(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 6 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	init_win(&up->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 6 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	init_win(&d1->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	init_win(&d2->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	init_win(&d3->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);

	dist_trace_reset();
	distribute_root(b0, NULL, 0);

	assert(resource_size(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 2048 * SZ_1M);
	assert(resource_size(&d1->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 682 * SZ_1M);
	assert(resource_size(&d2->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 682 * SZ_1M);
	assert(resource_size(&d3->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 682 * SZ_1M);

	/* All sibling apertures must stay inside r_pref64 and advance monotonically. */
	struct resource seen[3] = {};
	unsigned int seen_n = 0;

	for (unsigned int k = 0; k < dist_trace_count; k++) {
		if (last_dist_bus[k] == d1b || last_dist_bus[k] == d2b ||
		    last_dist_bus[k] == d3b) {
			assert(seen_n < 3);
			seen[seen_n] = last_dist_avail[k][2];
			assert(seen[seen_n].start >= r_pref64.start);
			assert(seen[seen_n].end <= r_pref64.end);
			if (seen_n > 0)
				assert(seen[seen_n].start + 2 * SZ_1M == seen[seen_n - 1].end + 1);
			seen_n++;
		}
	}
	assert(seen_n == 3);
}

static void test_mmio_disabled_io_window_allows_mmio(void)
{
	struct pci_bus *b0 = alloc_bus(2), *b1 = alloc_bus(0);
	struct resource r_np, r_pref;
	struct pci_dev *rp = add_bridge(b0, b1, true, "rp");

	init_root_res(&r_np, 0xa00100000ULL, 0xa0fffffffULL, IORESOURCE_MEM);
	init_root_res(&r_pref, 0x800000000ULL, 0x8ffffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH);
	b0->resource[0] = &r_np;
	b0->resource[1] = &r_pref;
	/* Unused I/O window marked IORESOURCE_DISABLED without IORESOURCE_STARTALIGN. */
	rp->resource[PCI_BRIDGE_IO_WINDOW].flags = IORESOURCE_IO | IORESOURCE_DISABLED;
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);

	distribute_root(b0, NULL, 0);
	assert(rp->resource[PCI_BRIDGE_IO_WINDOW].flags == (IORESOURCE_IO | IORESOURCE_DISABLED));
	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 255 * SZ_1M);
	assert(resource_size(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 4096 * SZ_1M);
}

static void test_cardbus_pref_tiebreak_and_retry_backoff(void)
{
	/* CardBus bridge must be ignored. */
	struct pci_bus *cb0 = alloc_bus(1), *cb1 = alloc_bus(0);
	struct resource cr_np;
	struct pci_dev *cb = add_bridge(cb0, cb1, true, "cb");

	cb->hdr_type = PCI_HEADER_TYPE_CARDBUS;
	init_root_res(&cr_np, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	cb0->resource[0] = &cr_np;
	init_win(&cb->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(cb0, NULL, 0);
	assert(resource_size(&cb->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);

	/* Larger < 4 GiB pref window beats tiny >= 4 GiB pref window. */
	struct pci_bus *pb0 = alloc_bus(2), *pb1 = alloc_bus(0);
	struct resource pr_high, pr_low;
	struct pci_dev *prp = add_bridge(pb0, pb1, true, "prp");

	init_root_res(&pr_high, 0x800000000ULL, 0x800ffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH); /* 16 MiB */
	init_root_res(&pr_low, 0x40000000ULL, 0xbfffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH); /* 2048 MiB */
	pb0->resource[0] = &pr_high;
	pb0->resource[1] = &pr_low;
	init_win(&prp->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);

	distribute_root(pb0, NULL, 0);
	assert(resource_size(&prp->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 2048 * SZ_1M);

	/* Retry round (tried_times > 0) skips sole-bridge distribution. */
	struct pci_bus *rb0 = alloc_bus(1), *rb1 = alloc_bus(0);
	struct resource rr_np;
	struct pci_dev *rrp = add_bridge(rb0, rb1, true, "rrp");

	init_root_res(&rr_np, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	rb0->resource[0] = &rr_np;
	init_win(&rrp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(rb0, NULL, 1);
	assert(resource_size(&rrp->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);
}

static void test_mmio_no_hotplug_unchanged(void)
{
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0);
	struct resource r_np;
	struct pci_dev *rp = add_bridge(b0, b1, false, "rp");

	add_endpoint(b1, "ep");
	init_root_res(&r_np, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	b0->resource[0] = &r_np;
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 4 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0, NULL, 0);
	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 4 * SZ_1M);
}

static void test_mmio_claimed_or_assigned_skipped(void)
{
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0);
	struct resource r_np, dummy_child;
	struct pci_dev *rp = add_bridge(b0, b1, true, "rp");

	init_root_res(&r_np, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	r_np.child = &dummy_child;
	b0->resource[0] = &r_np;
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0, NULL, 0);
	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);

	r_np.child = NULL;
	rp->resource[PCI_BRIDGE_MEM_WINDOW].parent = &r_np;
	rp->resource[PCI_BRIDGE_MEM_WINDOW].flags = IORESOURCE_MEM;
	distribute_root(b0, NULL, 0);
	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);
}

static void test_mmio_32bit_pref_selects_low_window(void)
{
	struct pci_bus *b0 = alloc_bus(2), *b1 = alloc_bus(0);
	struct resource r_pref64, r_pref32;
	struct pci_dev *rp = add_bridge(b0, b1, true, "rp");

	init_root_res(&r_pref64, 0x800000000ULL, 0x9ffffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH);
	init_root_res(&r_pref32, 0xa40000000ULL, 0xa7fffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH);
	b0->resource[0] = &r_pref64;
	b0->resource[1] = &r_pref32;
	init_win(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 2 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH); /* 32-bit only */

	distribute_root(b0, NULL, 0);
	assert(resource_size(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 1024 * SZ_1M);
}

static void test_mmio_pref_fallback_does_not_starve_on_nonpref_only_root(void)
{
	/* Case 1: non-pref-only root with active 64-bit pref window -> do not inflate MEM. */
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0);
	struct resource r_np;
	struct pci_dev *rp = add_bridge(b0, b1, true, "rp");

	init_root_res(&r_np, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	b0->resource[0] = &r_np;
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 16 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64);

	distribute_root(b0, NULL, 0);
	assert(resource_size(&rp->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);
	assert(resource_size(&rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 16 * SZ_1M);

	/* Case 2: r_np (<4G) + r_pref64 (>=4G) with 32-bit-only pref window -> do not inflate MEM. */
	struct pci_bus *b0b = alloc_bus(2), *b1b = alloc_bus(0);
	struct resource r_npb, r_pref64;
	struct pci_dev *rpb = add_bridge(b0b, b1b, true, "rpb");

	init_root_res(&r_npb, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	init_root_res(&r_pref64, 0x800000000ULL, 0x9ffffffffULL,
		      IORESOURCE_MEM | IORESOURCE_PREFETCH);
	b0b->resource[0] = &r_npb;
	b0b->resource[1] = &r_pref64;
	init_win(&rpb->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&rpb->resource[PCI_BRIDGE_PREF_MEM_WINDOW], 16 * SZ_1M,
		 IORESOURCE_MEM | IORESOURCE_PREFETCH); /* 32-bit only */

	distribute_root(b0b, NULL, 0);
	assert(resource_size(&rpb->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);
	assert(resource_size(&rpb->resource[PCI_BRIDGE_PREF_MEM_WINDOW]) == 16 * SZ_1M);

	/* Case 3: non-pref-only root with disabled pref window -> MEM expands normally. */
	struct pci_bus *b0c = alloc_bus(1), *b1c = alloc_bus(0);
	struct resource r_npc;
	struct pci_dev *rpc = add_bridge(b0c, b1c, true, "rpc");

	init_root_res(&r_npc, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	b0c->resource[0] = &r_npc;
	init_win(&rpc->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	rpc->resource[PCI_BRIDGE_PREF_MEM_WINDOW].flags =
		IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_DISABLED;

	distribute_root(b0c, NULL, 0);
	assert(resource_size(&rpc->resource[PCI_BRIDGE_MEM_WINDOW]) == 1023 * SZ_1M);
}

static void test_mmio_sibling_skipped(void)
{
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0), *b2 = alloc_bus(0);
	struct resource r_np;
	struct pci_dev *rp1 = add_bridge(b0, b1, true, "rp1");
	struct pci_dev *rp2 = add_bridge(b0, b2, false, "rp2");

	init_root_res(&r_np, 0xa00100000ULL, 0xa3fffffffULL, IORESOURCE_MEM);
	b0->resource[0] = &r_np;
	init_win(&rp1->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&rp2->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);

	distribute_root(b0, NULL, 0);
	assert(resource_size(&rp1->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);
	assert(resource_size(&rp2->resource[PCI_BRIDGE_MEM_WINDOW]) == 2 * SZ_1M);
}

static void test_mmio_unaligned_tail_and_want_zero(void)
{
	/* Trailing 64 KiB endpoint BAR must not leave unaligned bridge windows. */
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0), *b2 = alloc_bus(0);
	struct pci_bus *s1b = alloc_bus(0), *s2b = alloc_bus(0);
	struct resource r_np;
	struct pci_dev *rp = add_bridge(b0, b1, false, "rp");
	struct pci_dev *up = add_bridge(b1, b2, false, "up");
	struct pci_dev *s1 = add_bridge(b2, s1b, true, "s1");
	struct pci_dev *s2 = add_bridge(b2, s2b, true, "s2");
	struct pci_dev *ep = add_endpoint(b2, "ep");

	init_root_res(&r_np, 0xa00100000ULL, 0xa0fffffffULL, IORESOURCE_MEM);
	b0->resource[0] = &r_np;
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&up->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&s1->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&s2->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_bar(&ep->resource[0], 64 * SZ_1K, IORESOURCE_MEM);

	distribute_root(b0, NULL, 0);
	assert(resource_size(&s1->resource[PCI_BRIDGE_MEM_WINDOW]) == 126 * SZ_1M);
	assert(resource_size(&s2->resource[PCI_BRIDGE_MEM_WINDOW]) == 126 * SZ_1M);
	assert((resource_size(&s1->resource[PCI_BRIDGE_MEM_WINDOW]) & (SZ_1M - 1)) == 0);
	assert((resource_size(&s2->resource[PCI_BRIDGE_MEM_WINDOW]) & (SZ_1M - 1)) == 0);

	/* Defensive want == 0 guard: flags without IO/MEM/PREFETCH must not match IORESOURCE_BUS. */
	struct pci_bus *wb0 = alloc_bus(1), *wb1 = alloc_bus(0);
	struct resource r_bus;
	struct pci_dev *wrp = add_bridge(wb0, wb1, true, "wrp");

	init_root_res(&r_bus, 0x0, 0x3ffffffULL, IORESOURCE_BUS);
	wb0->resource[0] = &r_bus;
	wrp->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	wrp->resource[PCI_BRIDGE_MEM_WINDOW].end = 2 * SZ_1M - 1;
	wrp->resource[PCI_BRIDGE_MEM_WINDOW].flags = IORESOURCE_STARTALIGN;

	distribute_root(wb0, NULL, 0);
	assert(resource_size(&wrp->resource[PCI_BRIDGE_MEM_WINDOW]) == SZ_1M);
}

static void test_mmio_reserves_optional_add_size(void)
{
	/*
	 * Case 1 (K114s regression): non-hotplug bridge carrying a 2 MiB
	 * optional ROM add_size must keep its add_size reserved before the
	 * three free hotplug ports split what remains.
	 */
	struct pci_bus *b0 = alloc_bus(1), *b1 = alloc_bus(0), *b2 = alloc_bus(0);
	struct pci_bus *nb = alloc_bus(0);
	struct pci_bus *hb1 = alloc_bus(0), *hb2 = alloc_bus(0), *hb3 = alloc_bus(0);
	struct resource r_np;
	struct pci_dev *rp = add_bridge(b0, b1, false, "rp");
	struct pci_dev *up = add_bridge(b1, b2, false, "up");
	struct pci_dev *norm = add_bridge(b2, nb, false, "norm");
	struct pci_dev *hp1 = add_bridge(b2, hb1, true, "hp1");
	struct pci_dev *hp2 = add_bridge(b2, hb2, true, "hp2");
	struct pci_dev *hp3 = add_bridge(b2, hb3, true, "hp3");
	LIST_HEAD(add_list);

	init_root_res(&r_np, 0x02000000ULL, 0x3fffffffULL, IORESOURCE_MEM); /* 992 MiB */
	b0->resource[0] = &r_np;
	init_win(&rp->resource[PCI_BRIDGE_MEM_WINDOW], 17 * SZ_1M, IORESOURCE_MEM);
	init_win(&up->resource[PCI_BRIDGE_MEM_WINDOW], 17 * SZ_1M, IORESOURCE_MEM);
	init_win_align(&norm->resource[PCI_BRIDGE_MEM_WINDOW], 17 * SZ_1M,
		       16 * SZ_1M, IORESOURCE_MEM);
	init_win(&hp1->resource[PCI_BRIDGE_MEM_WINDOW], 0, IORESOURCE_MEM);
	init_win(&hp2->resource[PCI_BRIDGE_MEM_WINDOW], 0, IORESOURCE_MEM);
	init_win(&hp3->resource[PCI_BRIDGE_MEM_WINDOW], 0, IORESOURCE_MEM);
	hp1->resource[PCI_BRIDGE_MEM_WINDOW].flags |= IORESOURCE_STARTALIGN;
	hp2->resource[PCI_BRIDGE_MEM_WINDOW].flags |= IORESOURCE_STARTALIGN;
	hp3->resource[PCI_BRIDGE_MEM_WINDOW].flags |= IORESOURCE_STARTALIGN;
	hp1->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	hp1->resource[PCI_BRIDGE_MEM_WINDOW].end = SZ_1M - 1;
	hp2->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	hp2->resource[PCI_BRIDGE_MEM_WINDOW].end = SZ_1M - 1;
	hp3->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	hp3->resource[PCI_BRIDGE_MEM_WINDOW].end = SZ_1M - 1;

	add_dev_res_align(&add_list, &norm->resource[PCI_BRIDGE_MEM_WINDOW],
			  2 * SZ_1M, 16 * SZ_1M);
	add_dev_res_align(&add_list, &hp1->resource[PCI_BRIDGE_MEM_WINDOW],
			  2 * SZ_1M, SZ_1M);
	add_dev_res_align(&add_list, &hp2->resource[PCI_BRIDGE_MEM_WINDOW],
			  2 * SZ_1M, SZ_1M);
	add_dev_res_align(&add_list, &hp3->resource[PCI_BRIDGE_MEM_WINDOW],
			  2 * SZ_1M, SZ_1M);

	distribute_root(b0, &add_list, 0);

	assert(res_to_dev_res(&add_list, &norm->resource[PCI_BRIDGE_MEM_WINDOW]) != NULL);
	assert(resource_size(&hp1->resource[PCI_BRIDGE_MEM_WINDOW]) == 324 * SZ_1M);
	assert(resource_size(&hp2->resource[PCI_BRIDGE_MEM_WINDOW]) == 324 * SZ_1M);
	assert(resource_size(&hp3->resource[PCI_BRIDGE_MEM_WINDOW]) == 324 * SZ_1M);
	assert(res_to_dev_res(&add_list, &hp1->resource[PCI_BRIDGE_MEM_WINDOW]) == NULL);
	assert(res_to_dev_res(&add_list, &hp2->resource[PCI_BRIDGE_MEM_WINDOW]) == NULL);
	assert(res_to_dev_res(&add_list, &hp3->resource[PCI_BRIDGE_MEM_WINDOW]) == NULL);

	/*
	 * Case 2: optional-only non-receiving bridge (size == 0, add_size = 2 MiB)
	 * reserves its add_size; receiving hotplug bridges' default add_size is
	 * replaced by per_bridge and must NOT be subtracted.
	 */
	struct pci_bus *ob0 = alloc_bus(1), *ob1 = alloc_bus(0), *ob2 = alloc_bus(0);
	struct pci_bus *onb = alloc_bus(0), *ohb1 = alloc_bus(0), *ohb2 = alloc_bus(0);
	struct resource or_np;
	struct pci_dev *orp = add_bridge(ob0, ob1, false, "orp");
	struct pci_dev *oup = add_bridge(ob1, ob2, false, "oup");
	struct pci_dev *opt = add_bridge(ob2, onb, false, "opt");
	struct pci_dev *ohp1 = add_bridge(ob2, ohb1, true, "ohp1");
	struct pci_dev *ohp2 = add_bridge(ob2, ohb2, true, "ohp2");
	LIST_HEAD(oadd_list);

	init_root_res(&or_np, 0xa00000000ULL, 0xa009fffffULL, IORESOURCE_MEM); /* 10 MiB */
	ob0->resource[0] = &or_np;
	init_win(&orp->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	init_win(&oup->resource[PCI_BRIDGE_MEM_WINDOW], 2 * SZ_1M, IORESOURCE_MEM);
	opt->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	opt->resource[PCI_BRIDGE_MEM_WINDOW].end = SZ_1M - 1;
	opt->resource[PCI_BRIDGE_MEM_WINDOW].flags = IORESOURCE_MEM | IORESOURCE_STARTALIGN;
	ohp1->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	ohp1->resource[PCI_BRIDGE_MEM_WINDOW].end = SZ_1M - 1;
	ohp1->resource[PCI_BRIDGE_MEM_WINDOW].flags = IORESOURCE_MEM | IORESOURCE_STARTALIGN;
	ohp2->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	ohp2->resource[PCI_BRIDGE_MEM_WINDOW].end = SZ_1M - 1;
	ohp2->resource[PCI_BRIDGE_MEM_WINDOW].flags = IORESOURCE_MEM | IORESOURCE_STARTALIGN;

	add_dev_res_align(&oadd_list, &opt->resource[PCI_BRIDGE_MEM_WINDOW],
			  2 * SZ_1M, SZ_1M);
	add_dev_res_align(&oadd_list, &ohp1->resource[PCI_BRIDGE_MEM_WINDOW],
			  2 * SZ_1M, SZ_1M);
	add_dev_res_align(&oadd_list, &ohp2->resource[PCI_BRIDGE_MEM_WINDOW],
			  2 * SZ_1M, SZ_1M);

	distribute_root(ob0, &oadd_list, 0);

	assert(resource_size(&ohp1->resource[PCI_BRIDGE_MEM_WINDOW]) == 4 * SZ_1M);
	assert(resource_size(&ohp2->resource[PCI_BRIDGE_MEM_WINDOW]) == 4 * SZ_1M);

	/*
	 * Case 3: larger min_align in add_list aligns avail->start before
	 * subtracting size + add_size.
	 */
	struct pci_bus *ab0 = alloc_bus(1), *ab1 = alloc_bus(0), *ab2 = alloc_bus(0);
	struct pci_bus *anb = alloc_bus(0), *ahb1 = alloc_bus(0), *ahb2 = alloc_bus(0);
	struct resource ar_np;
	struct pci_dev *arp = add_bridge(ab0, ab1, false, "arp");
	struct pci_dev *aup = add_bridge(ab1, ab2, false, "aup");
	struct pci_dev *anorm = add_bridge(ab2, anb, false, "anorm");
	struct pci_dev *ahp1 = add_bridge(ab2, ahb1, true, "ahp1");
	struct pci_dev *ahp2 = add_bridge(ab2, ahb2, true, "ahp2");
	LIST_HEAD(aadd_list);

	init_root_res(&ar_np, 0xa00100000ULL, 0xa200fffffULL, IORESOURCE_MEM); /* 512 MiB */
	ab0->resource[0] = &ar_np;
	init_win(&arp->resource[PCI_BRIDGE_MEM_WINDOW], SZ_1M, IORESOURCE_MEM);
	init_win(&aup->resource[PCI_BRIDGE_MEM_WINDOW], SZ_1M, IORESOURCE_MEM);
	init_win_align(&anorm->resource[PCI_BRIDGE_MEM_WINDOW], SZ_1M,
		       SZ_1M, IORESOURCE_MEM);
	ahp1->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	ahp1->resource[PCI_BRIDGE_MEM_WINDOW].end = SZ_1M - 1;
	ahp1->resource[PCI_BRIDGE_MEM_WINDOW].flags = IORESOURCE_MEM | IORESOURCE_STARTALIGN;
	ahp2->resource[PCI_BRIDGE_MEM_WINDOW].start = SZ_1M;
	ahp2->resource[PCI_BRIDGE_MEM_WINDOW].end = SZ_1M - 1;
	ahp2->resource[PCI_BRIDGE_MEM_WINDOW].flags = IORESOURCE_MEM | IORESOURCE_STARTALIGN;

	add_dev_res_align(&aadd_list, &anorm->resource[PCI_BRIDGE_MEM_WINDOW],
			  2 * SZ_1M, 16 * SZ_1M);
	distribute_root(ab0, &aadd_list, 0);

	/* 0xa00100000 -> aligned to 0xa01000000 (+15 MiB) + 1 MiB + 2 MiB = 18 MiB; (512 - 18) / 2 = 247 MiB. */
	assert(resource_size(&ahp1->resource[PCI_BRIDGE_MEM_WINDOW]) == 247 * SZ_1M);
	assert(resource_size(&ahp2->resource[PCI_BRIDGE_MEM_WINDOW]) == 247 * SZ_1M);
}

int main(void)
{
	test_bus_dock_hotplug_split();
	test_bus_nested_dock_at_boot();
	test_bus_non_hotplug_unchanged();
	test_bus_no_busn_resource_passes_zero();
	test_bus_used_buses_underflow_guard();
	test_bus_multiport_normal_before_hotplug();
	test_mmio_apple_pciec_distribution();
	test_mmio_disabled_slot_with_add_list_no_deref();
	test_mmio_unaligned_and_bus_offset();
	test_mmio_root_port_bars_subtracted();
	test_io_min_clamped();
	test_mmio_high_base_multi_sibling();
	test_mmio_disabled_io_window_allows_mmio();
	test_cardbus_pref_tiebreak_and_retry_backoff();
	test_mmio_no_hotplug_unchanged();
	test_mmio_claimed_or_assigned_skipped();
	test_mmio_32bit_pref_selects_low_window();
	test_mmio_pref_fallback_does_not_starve_on_nonpref_only_root();
	test_mmio_sibling_skipped();
	test_mmio_unaligned_tail_and_want_zero();
	test_mmio_reserves_optional_add_size();
	printf("pci-root-hotplug-dist-tests: 21/21 passed\n");
	return 0;
}
'''


def build_and_run(out, mutation=None):
    probe = ROOT / "drivers/pci/probe.c"
    setup_bus = ROOT / "drivers/pci/setup-bus.c"

    extracted = "\n".join([
        extract_func(probe, "static unsigned int pci_scan_child_bus_extend("),
        extract_func(probe, "unsigned int pci_scan_child_bus("),
        extract_root_bus_scan_snippet(probe),
        extract_func(setup_bus, "static void adjust_bridge_window("),
        extract_func(setup_bus, "static void remove_dev_resource("),
        extract_func(setup_bus, "static void remove_dev_resources("),
        extract_func(setup_bus, "static void pci_bus_distribute_available_resources("),
        extract_func(setup_bus, "static void pci_bridge_distribute_available_resources("),
        extract_func(setup_bus, "static bool pci_bridge_resources_not_assigned("),
        extract_func(setup_bus, "static bool pci_bus_has_hotplug_bridge("),
        extract_func(setup_bus, "static bool pci_root_bus_align_start("),
        extract_func(setup_bus, "static bool pci_root_bus_remove_bridge_bars("),
        "static void\n" + extract_func(setup_bus, "pci_root_bus_select_available_resources("),
        extract_func(setup_bus, "static bool pci_root_bus_distribute_sole_bridge("),
        "static void\n" + extract_func(setup_bus, "pci_root_bus_distribute_available_resources("),
    ])

    if mutation:
        old, new = MUTATIONS[mutation]
        if old not in extracted:
            raise RuntimeError(f"mutation {mutation!r} target not found")
        extracted = extracted.replace(old, new, 1)

    src = HARNESS.replace("@EXTRACTED_FUNCTIONS@", extracted)
    src = src.replace(
        "\tmax = pci_scan_child_bus_extend(b, b->busn_res.end - bus);",
        "\tmax = pci_scan_child_bus_real_or_stub(b, b->busn_res.end - bus);",
    )
    src = src.replace(
        "\tmax = pci_scan_child_bus(b);",
        "\tmax = pci_scan_child_bus_real_or_stub(b, 0);",
    )
    src = src.replace(
        "\t\tpci_bus_distribute_available_resources(b, add_list, available);",
        "\t\trecord_and_dist(b, add_list, available);",
    )

    tag = mutation or "control"
    cfile = out / f"{tag}.c"
    exe = out / tag
    cfile.write_text(src)
    subprocess.run(
        ["gcc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
         "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
         str(cfile), "-o", str(exe)],
        check=True,
    )
    res = subprocess.run([str(exe)], capture_output=True, text=True)
    return res


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=sorted(MUTATIONS))
    parser.add_argument("--all-mutations", action="store_true")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    if args.mutation:
        res = build_and_run(args.out, args.mutation)
        sys.stdout.write(res.stdout)
        sys.stderr.write(res.stderr)
        return res.returncode

    res = build_and_run(args.out)
    if res.returncode != 0:
        sys.stdout.write(res.stdout)
        sys.stderr.write(res.stderr)
        return res.returncode
    print(res.stdout.strip())

    if args.all_mutations:
        for name in sorted(MUTATIONS):
            mres = build_and_run(args.out, name)
            if mres.returncode == 0:
                print(f"FAIL: mutation {name} unexpectedly passed")
                return 1
            print(f"ok: mutation {name} caught (rc={mres.returncode})")
        print(f"pci-root-hotplug-dist-tests: {len(MUTATIONS)}/{len(MUTATIONS)} mutations caught")
    return 0


if __name__ == "__main__":
    sys.exit(main())
