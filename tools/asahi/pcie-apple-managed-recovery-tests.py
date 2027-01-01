#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify RTL8127 D3hot rollback, link-speed matching, and lost-port config fencing."""

from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

# python3 -I, as run-host-tests.py runs it, leaves this directory off sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from pcie_apple_source import pcie_source  # noqa: E402


def extract_block(source: str, anchor: str) -> str:
    start = source.index(anchor)
    brace = source.index("{", start)
    depth = 0
    for idx in range(brace, len(source)):
        if source[idx] == "{":
            depth += 1
        elif source[idx] == "}":
            depth -= 1
            if depth == 0:
                end = idx + 1
                if end < len(source) and source[end] == ";":
                    end += 1
                return source[start:end]
    raise AssertionError(f"unterminated block: {anchor}")


ITEMS = (
    "static bool apple_pcie_managed_link_up_x1(",
    "static bool apple_pcie_managed_link_match(",
    "static bool apple_pcie_managed_endpoint(",
    "static int apple_pcie_managed_pmcsr(",
    "static bool apple_pcie_managed_d3hot_resets(",
    "static int apple_pcie_managed_power(",
    "static bool apple_pcie_managed_nic_ready(",
    "enum apple_pcie_managed_nic_decode {",
    "static enum apple_pcie_managed_nic_decode\napple_pcie_managed_nic_decode_state(",
    "static int apple_pcie_managed_l23(",
    "static int apple_pcie_managed_rebind(",
    "static bool apple_pcie_managed_owns_config(",
    "static bool apple_pcie_managed_config_unavailable(",
)

HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t resource_size_t;
typedef uint64_t pci_bus_addr_t;

#define __iomem
#define __force
#define READ_ONCE(x) (x)
#define BIT(n) (1UL << (n))
#define lower_32_bits(n) ((u32)((n) & 0xffffffffU))
#define upper_32_bits(n) ((u32)(((n) >> 16) >> 16))
#define FIELD_GET(mask, reg) (((reg) & (mask)) / ((mask) & ~((mask) - 1)))
#define FIELD_PREP(mask, val) (((val) * ((mask) & ~((mask) - 1))) & (mask))
#define PCI_POSSIBLE_ERROR(val) ((val) == (typeof(val))~0)
#define time_after(a, b) ((long)((b) - (a)) < 0)

#define PCI_VENDOR_ID			0x00
#define PCI_COMMAND			0x04
#define PCI_COMMAND_IO			0x0001
#define PCI_COMMAND_MEMORY		0x0002
#define PCI_COMMAND_MASTER		0x0004
#define PCI_COMMAND_INTX_DISABLE	0x0400
#define PCI_BASE_ADDRESS_2		0x18
#define PCI_BASE_ADDRESS_3		0x1c
#define PCI_BASE_ADDRESS_MEM_TYPE_64	0x04

#define PCI_PM_CTRL_STATE_MASK		0x0003
#define PCI_PM_CTRL_NO_SOFT_RESET	0x0008
#define PCI_PM_CTRL_PME_ENABLE		0x0100
#define PCI_PM_CTRL_PME_STATUS		0x8000

#define PCI_EXP_DEVSTA_FED		0x0004
#define PCI_EXP_DEVSTA_NFED		0x0002
#define PCI_EXP_DEVSTA_TRPND		0x0020
#define PCI_EXP_LNKSTA_CLS		0x000f
#define PCI_EXP_LNKSTA_NLW		0x03f0

#define PORT_LINKSTS			0x00208
#define RC_T6050_PORT_DEBUG0		0x00728

#define PCI_SLOT(devfn)			(((devfn) >> 3) & 31)
#define PCI_FUNC(devfn)			((devfn) & 7)
#define PCI_DEVFN(slot, func)		((((slot) & 31) << 3) | ((func) & 7))

#define PM_SUSPEND_ON			0
#define PM_SUSPEND_TO_IDLE		1
#define PM_SUSPEND_MEM			3

enum {
	PCI_D0 = 0,
	PCI_D3hot = 3,
};

struct device {
	int dummy;
};

struct pci_dev;
struct pci_bus {
	struct device dev;
	struct pci_dev *self;
};

struct pci_dev {
	struct pci_bus *bus;
	struct pci_bus *subordinate;
	unsigned int devfn;
};

struct pci_host_bridge {
	struct pci_bus *bus;
};

struct apple_pcie {
	unsigned long t6050_parked;
	unsigned long t6050_cold_lost;
	bool managed_pinned;
};

struct apple_pcie_port {
	struct apple_pcie *pcie;
	unsigned int idx;
	bool link_failed;
};

struct apple_pcie_managed_nic {
	resource_size_t start;
	pci_bus_addr_t addr;
	int devsta;
	bool changed;
};

struct apple_pcie_managed_state {
	struct apple_pcie_port *port;
	struct pci_dev *rp;
	struct apple_pcie_managed_nic nic;
	int pm;
	unsigned int delay;
	u16 before;
	bool before_valid, pinned, removed, down;
};

static int pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
static unsigned long jiffies;
static u32 dummy_dbi[0x400];

static inline unsigned long msecs_to_jiffies(unsigned int ms)
{
	return ms;
}

static inline void msleep(unsigned int ms)
{
	jiffies += ms;
}

static inline void dev_log_stub(const void *dev, const char *fmt, ...)
{
	(void)dev;
	(void)fmt;
}

#define dev_dbg(dev, fmt, ...) dev_log_stub(dev, fmt, ##__VA_ARGS__)
#define dev_warn(dev, fmt, ...) dev_log_stub(dev, fmt, ##__VA_ARGS__)

static u32 apple_pcie_port_readl(struct apple_pcie_port *port, u32 off)
{
	(void)port;
	(void)off;
	return 0;
}

static void __iomem *apple_pcie_t6050_dbi(struct apple_pcie_port *port)
{
	(void)port;
	return dummy_dbi;
}

static u32 readl(const void __iomem *addr)
{
	(void)addr;
	return 0;
}

static struct apple_pcie host_pcie;

static struct apple_pcie *pci_host_bridge_priv(struct pci_host_bridge *bridge)
{
	(void)bridge;
	return &host_pcie;
}

/* Mock RTL8127 PCI config and BAR2 MMIO state. */
static const pci_bus_addr_t NIC_ADDR = 0x1020304000ULL;
static const int NIC_PM_OFF = 0x44;
static const int NIC_DEVSTA_OFF = 0x7a;

static u32 nic_id;
static u16 nic_cmd;
static u16 nic_pm;
static u16 nic_devsta;
static u32 nic_bar2;
static u32 nic_bar3;
static u8 nic_mmio[0x100];
static bool nic_soft_reset_clears_cfg3;
static int nic_soft_reset_crs;
static int nic_crs_reads;
static bool fail_ioremap;
static bool mem_region_held;
static int cfg_accesses;
static int mmio_writes_cfg3;
static int rescan_calls;
static struct pci_dev *rescan_rp;
static unsigned int rescan_funcs;

static void nic_reset_mock(bool no_soft_reset, bool in_d3hot, bool cfg3_l23)
{
	nic_id = 0x10ecU | (0x8127U << 16);
	nic_cmd = PCI_COMMAND_MEMORY;
	nic_pm = (no_soft_reset ? PCI_PM_CTRL_NO_SOFT_RESET : 0) |
		 (in_d3hot ? (PCI_D3hot | PCI_PM_CTRL_PME_ENABLE) : PCI_D0);
	nic_devsta = 0;
	nic_bar2 = lower_32_bits(NIC_ADDR) | PCI_BASE_ADDRESS_MEM_TYPE_64;
	nic_bar3 = upper_32_bits(NIC_ADDR);
	memset(nic_mmio, 0, sizeof(nic_mmio));
	nic_mmio[0x54] = 0x60 | (cfg3_l23 ? BIT(1) : 0);
	nic_soft_reset_clears_cfg3 = false;
	nic_soft_reset_crs = 0;
	nic_crs_reads = 0;
	fail_ioremap = false;
	mem_region_held = false;
	cfg_accesses = 0;
	mmio_writes_cfg3 = 0;
	rescan_calls = 0;
	rescan_rp = NULL;
	rescan_funcs = 0;
}

static int pci_bus_read_config_dword(struct pci_bus *bus, unsigned int devfn, int where, u32 *val)
{
	(void)bus;
	assert(devfn == 0);
	cfg_accesses++;
	if (nic_crs_reads > 0) {
		nic_crs_reads--;
		*val = 0xffffffffU;
		return 0;
	}
	if (where == PCI_VENDOR_ID)
		*val = nic_id;
	else if (where == PCI_BASE_ADDRESS_2)
		*val = nic_bar2;
	else if (where == PCI_BASE_ADDRESS_3)
		*val = nic_bar3;
	else
		return -EINVAL;
	return 0;
}

static int pci_bus_read_config_word(struct pci_bus *bus, unsigned int devfn, int where, u16 *val)
{
	(void)bus;
	assert(devfn == 0);
	cfg_accesses++;
	if (nic_crs_reads > 0) {
		nic_crs_reads--;
		*val = 0xffffU;
		return 0;
	}
	if (where == PCI_COMMAND)
		*val = nic_cmd;
	else if (where == NIC_PM_OFF)
		*val = nic_pm;
	else if (where == NIC_DEVSTA_OFF)
		*val = nic_devsta;
	else
		return -EINVAL;
	return 0;
}

static int pci_bus_write_config_dword(struct pci_bus *bus, unsigned int devfn, int where, u32 val)
{
	(void)bus;
	assert(devfn == 0);
	cfg_accesses++;
	/* Never reprogram BAR2/3 while memory decoding is active. */
	assert(!(nic_cmd & PCI_COMMAND_MEMORY));
	if (where == PCI_BASE_ADDRESS_2)
		nic_bar2 = (val & ~0xfU) | PCI_BASE_ADDRESS_MEM_TYPE_64;
	else if (where == PCI_BASE_ADDRESS_3)
		nic_bar3 = val;
	else
		return -EINVAL;
	return 0;
}

static int pci_bus_write_config_word(struct pci_bus *bus, unsigned int devfn, int where, u16 val)
{
	(void)bus;
	assert(devfn == 0);
	cfg_accesses++;
	if (where == PCI_COMMAND) {
		nic_cmd = val;
		return 0;
	}
	if (where == NIC_PM_OFF) {
		u16 old_state = nic_pm & PCI_PM_CTRL_STATE_MASK;
		u16 new_state = val & PCI_PM_CTRL_STATE_MASK;
		bool no_sr = !!(nic_pm & PCI_PM_CTRL_NO_SOFT_RESET);

		nic_pm = (val & (PCI_PM_CTRL_STATE_MASK | PCI_PM_CTRL_PME_ENABLE)) |
			 (no_sr ? PCI_PM_CTRL_NO_SOFT_RESET : 0);
		if (old_state == PCI_D3hot && new_state == PCI_D0 && !no_sr) {
			/* PCI PM 1.2 D3hot -> D0uninitialized soft reset. */
			nic_cmd = 0;
			nic_bar2 = PCI_BASE_ADDRESS_MEM_TYPE_64;
			nic_bar3 = 0;
			nic_crs_reads = nic_soft_reset_crs;
			if (nic_soft_reset_clears_cfg3)
				nic_mmio[0x54] &= ~BIT(1);
		}
		return 0;
	}
	return -EINVAL;
}

static void *request_mem_region(resource_size_t start, resource_size_t n, const char *name)
{
	(void)start;
	(void)n;
	(void)name;
	assert(!mem_region_held);
	mem_region_held = true;
	return (void *)1;
}

static void release_mem_region(resource_size_t start, resource_size_t n)
{
	(void)start;
	(void)n;
	assert(mem_region_held);
	mem_region_held = false;
}

static void __iomem *ioremap(resource_size_t start, size_t size)
{
	(void)start;
	(void)size;
	assert(mem_region_held);
	return fail_ioremap ? NULL : nic_mmio;
}

static void iounmap(void __iomem *addr)
{
	assert(addr == nic_mmio);
	assert(mem_region_held);
}

static u8 readb(const void __iomem *addr)
{
	ptrdiff_t off = (const u8 *)addr - nic_mmio;

	assert(off >= 0 && off < (ptrdiff_t)sizeof(nic_mmio));
	assert((nic_pm & PCI_PM_CTRL_STATE_MASK) == PCI_D0);
	assert((nic_cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) == PCI_COMMAND_MEMORY);
	assert(nic_bar2 == (lower_32_bits(NIC_ADDR) | PCI_BASE_ADDRESS_MEM_TYPE_64));
	assert(nic_bar3 == upper_32_bits(NIC_ADDR));
	return nic_mmio[off];
}

static void writeb(u8 val, void __iomem *addr)
{
	ptrdiff_t off = (u8 *)addr - nic_mmio;

	assert(off >= 0 && off < (ptrdiff_t)sizeof(nic_mmio));
	assert((nic_pm & PCI_PM_CTRL_STATE_MASK) == PCI_D0);
	assert((nic_cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) == PCI_COMMAND_MEMORY);
	assert(nic_bar2 == (lower_32_bits(NIC_ADDR) | PCI_BASE_ADDRESS_MEM_TYPE_64));
	assert(nic_bar3 == upper_32_bits(NIC_ADDR));
	if (off == 0x54) {
		assert(nic_mmio[0x50] == 0xc0);
		mmio_writes_cfg3++;
	}
	nic_mmio[off] = val;
}

static int apple_sleep_defer_rescan(struct pci_dev *bridge, unsigned int functions)
{
	rescan_calls++;
	rescan_rp = bridge;
	rescan_funcs = functions;
	return 0;
}

%s

static struct apple_pcie_managed_state make_nic_state(struct apple_pcie_port *port,
						      struct pci_dev *rp, bool changed)
{
	struct apple_pcie_managed_state st = {
		.port = port,
		.rp = rp,
		.nic = {
			.start = NIC_ADDR,
			.addr = NIC_ADDR,
			.devsta = NIC_DEVSTA_OFF,
			.changed = changed,
		},
		.pm = NIC_PM_OFF,
		.delay = 10,
		.removed = true,
	};

	return st;
}

static void test_d3hot_rollback(void)
{
	struct pci_bus root = {};
	struct pci_bus sub = {};
	struct pci_dev rp = { .bus = &root, .subordinate = &sub, .devfn = PCI_DEVFN(2, 0) };
	struct apple_pcie_port port = { .pcie = &host_pcie, .idx = 2, .link_failed = false };
	struct apple_pcie_managed_state st;

	memset(&host_pcie, 0, sizeof(host_pcie));

	/* 1. NO_SOFT_RESET=1: config preserved across D3hot -> D0, Rdy_to_L23 cleared, rescan queued. */
	nic_reset_mock(true, true, true);
	st = make_nic_state(&port, &rp, true);
	assert(apple_pcie_managed_rebind(&st, true) == 0);
	assert((nic_pm & (PCI_PM_CTRL_STATE_MASK | PCI_PM_CTRL_PME_ENABLE)) == 0);
	assert(nic_cmd == PCI_COMMAND_MEMORY);
	assert((nic_mmio[0x54] & BIT(1)) == 0);
	assert(mmio_writes_cfg3 == 1);
	assert(!st.nic.changed);
	assert(rescan_calls == 1 && rescan_rp == &rp && rescan_funcs == BIT(0));
	assert(!mem_region_held);

	/* 2. NO_SOFT_RESET=0 with CRS delay and sticky Config3: BAR2/3 + CMD restored, cleared, CMD back to 0. */
	nic_reset_mock(false, true, true);
	nic_soft_reset_crs = 2;
	st = make_nic_state(&port, &rp, true);
	assert(apple_pcie_managed_rebind(&st, true) == 0);
	assert(nic_crs_reads == 0);
	assert((nic_pm & (PCI_PM_CTRL_STATE_MASK | PCI_PM_CTRL_PME_ENABLE)) == 0);
	assert(nic_cmd == 0);
	assert(nic_bar2 == (lower_32_bits(NIC_ADDR) | PCI_BASE_ADDRESS_MEM_TYPE_64));
	assert(nic_bar3 == upper_32_bits(NIC_ADDR));
	assert((nic_mmio[0x54] & BIT(1)) == 0);
	assert(mmio_writes_cfg3 == 1);
	assert(!st.nic.changed);
	assert(rescan_calls == 1 && rescan_rp == &rp && rescan_funcs == BIT(0));
	assert(!mem_region_held);

	/* 3. NO_SOFT_RESET=0 where soft reset already cleared Rdy_to_L23: verified without writing Config3. */
	nic_reset_mock(false, true, true);
	nic_soft_reset_clears_cfg3 = true;
	st = make_nic_state(&port, &rp, true);
	assert(apple_pcie_managed_rebind(&st, true) == 0);
	assert(nic_cmd == 0);
	assert(mmio_writes_cfg3 == 0);
	assert(!st.nic.changed);
	assert(rescan_calls == 1);

	/* 4. L23 rollback failure after successful D0 transition still defers rescan (no orphaned NIC). */
	nic_reset_mock(false, true, true);
	fail_ioremap = true;
	st = make_nic_state(&port, &rp, true);
	assert(apple_pcie_managed_rebind(&st, true) == -EIO);
	assert(nic_cmd == 0);
	assert(rescan_calls == 1 && rescan_rp == &rp && rescan_funcs == BIT(0));
	assert(!mem_region_held);

	/* 5. Post-PERST# wake (nic.changed == false, already in D0): skips L23 and defers rescan. */
	nic_reset_mock(false, false, false);
	nic_cmd = 0;
	nic_bar2 = PCI_BASE_ADDRESS_MEM_TYPE_64;
	nic_bar3 = 0;
	st = make_nic_state(&port, &rp, false);
	assert(apple_pcie_managed_rebind(&st, false) == 0);
	assert(mmio_writes_cfg3 == 0);
	assert(rescan_calls == 1);

	/* 6. Lost port: refuses without touching config space or queuing rescan. */
	nic_reset_mock(true, true, true);
	host_pcie.t6050_cold_lost = BIT(2);
	st = make_nic_state(&port, &rp, true);
	assert(apple_pcie_managed_rebind(&st, true) == -ENOLINK);
	assert(cfg_accesses == 0);
	assert(rescan_calls == 0);
	host_pcie.t6050_cold_lost = 0;
}

static void test_link_speed_matching(void)
{
	u16 gen3_x1 = FIELD_PREP(PCI_EXP_LNKSTA_NLW, 1) | FIELD_PREP(PCI_EXP_LNKSTA_CLS, 3);
	u16 gen1_x1 = FIELD_PREP(PCI_EXP_LNKSTA_NLW, 1) | FIELD_PREP(PCI_EXP_LNKSTA_CLS, 1);

	/* Pre-detach D0 snapshot (Gen3) matches post-PERST# D0 (Gen3) even if D3hot ran at Gen1. */
	assert(apple_pcie_managed_link_up_x1(gen1_x1));
	assert(apple_pcie_managed_link_match(gen3_x1, gen3_x1, true));
	/* Real post-wake speed degradation (Gen3 -> Gen1) still fails. */
	assert(!apple_pcie_managed_link_match(gen3_x1, gen1_x1, true));
	/* Radio warm-reset path checks width/speed validity without requiring matching speed. */
	assert(apple_pcie_managed_link_match(gen3_x1, gen1_x1, false));
}

static void test_lost_port_config_unavailable(void)
{
	struct pci_bus root = {};
	struct pci_bus child = {};
	struct pci_host_bridge bridge = { .bus = &root };
	struct pci_dev rp[5] = {};
	struct pci_dev fn1 = { .bus = &root, .devfn = PCI_DEVFN(2, 1) };
	struct pci_dev ep = { .bus = &child, .devfn = PCI_DEVFN(0, 0) };

	for (unsigned int i = 0; i < 5; i++) {
		rp[i].bus = &root;
		rp[i].devfn = PCI_DEVFN(i, 0);
	}

	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;

	/* Active managed suspend: all 4 root ports unavailable, slot 4 and non-root unaffected. */
	host_pcie.managed_pinned = true;
	host_pcie.t6050_parked = 0xf;
	host_pcie.t6050_cold_lost = 0xf;
	for (unsigned int i = 0; i < 4; i++)
		assert(apple_pcie_managed_config_unavailable(&bridge, &rp[i]));
	assert(!apple_pcie_managed_config_unavailable(&bridge, &rp[4]));
	assert(!apple_pcie_managed_config_unavailable(&bridge, &fn1));
	assert(!apple_pcie_managed_config_unavailable(&bridge, &ep));

	/* Failed managed suspend with port 2 lost and managed_pinned cleared: protect only port 2. */
	host_pcie.managed_pinned = false;
	host_pcie.t6050_parked = BIT(2);
	host_pcie.t6050_cold_lost = BIT(2);
	assert(!apple_pcie_managed_config_unavailable(&bridge, &rp[0]));
	assert(!apple_pcie_managed_config_unavailable(&bridge, &rp[1]));
	assert(apple_pcie_managed_config_unavailable(&bridge, &rp[2]));
	assert(!apple_pcie_managed_config_unavailable(&bridge, &rp[3]));
	assert(!apple_pcie_managed_config_unavailable(&bridge, &fn1));
	assert(!apple_pcie_managed_config_unavailable(&bridge, &ep));

	/* Outside s2idle target state, callback returns false. */
	pm_suspend_target_state = PM_SUSPEND_ON;
	assert(!apple_pcie_managed_config_unavailable(&bridge, &rp[2]));
	pm_suspend_target_state = PM_SUSPEND_MEM;
	assert(!apple_pcie_managed_config_unavailable(&bridge, &rp[2]));
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;

	/* All healthy: nothing masked. */
	host_pcie.t6050_parked = 0;
	host_pcie.t6050_cold_lost = 0;
	for (unsigned int i = 0; i < 4; i++)
		assert(!apple_pcie_managed_config_unavailable(&bridge, &rp[i]));
}

int main(void)
{
	test_d3hot_rollback();
	test_link_speed_matching();
	test_lost_port_config_unavailable();
	printf("PASS pcie-apple-managed-recovery\n");
	return 0;
}
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()

    src = pcie_source()
    extracted = "\n\n".join(extract_block(src, item) for item in ITEMS)

    with tempfile.TemporaryDirectory(prefix="pcie-managed-recovery-") as d:
        c_path = Path(d) / "test.c"
        bin_path = Path(d) / "test"
        c_path.write_text(HARNESS % extracted)
        subprocess.run(
            [args.cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
             str(c_path), "-o", str(bin_path)],
            check=True,
        )
        rc = subprocess.run([str(bin_path)]).returncode
        if rc != 0:
            return rc if rc > 0 else 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
