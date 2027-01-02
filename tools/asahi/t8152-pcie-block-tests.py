#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run T8152's stop and start of the shared PCIe block on a model of its registers.

The model aborts on an access to the PHY with its power gate closed.
"""
import argparse
import re
import resource
import subprocess
import sys
import tempfile
from pathlib import Path

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
ROOT = Path(__file__).resolve().parents[2]
SLEEP_SRC = (ROOT / "drivers/soc/apple/sleep.c").read_text()
T8152_SRC = (ROOT / "drivers/soc/apple/sleep-t8152.h").read_text()
FUNCTIONS = ("t8152_apcie_save", "t8152_apcie_stop_wait", "t8152_apcie_phy_off", "t8152_apcie_stop",
             "t8152_apcie_start")

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define __iomem
#define BIT(n) (1U << (n))
#define GENMASK(h, l) (((~0U) << (l)) & (~0U >> (31 - (h))))
#define WRITE_ONCE(x, v) ((x) = (v))
#define udelay(us) do { } while (0)
#define ESHUTDOWN 108
#define ETIMEDOUT 110

/*DEFINES*/

struct apple_tunable {
	size_t sz;
	struct { u32 offset, mask, value; } values[2];
};

struct apple_sleep {
	void *apcie_rc, *apcie_phy, *apcie_axi, *apcie_clkgen, *apcie_cio3pll;
	struct apple_tunable *apcie_phy_tunable;
	unsigned int npcie_quiesce;
	struct { void *port; } pcie_quiesce[2];
};

static u32 t8152_apcie_lane_cfg, t8152_apcie_axi_saved[2];
static bool t8152_apcie_lane_cfg_valid, t8152_apcie_axi_valid, t8152_apcie_left_stopped;
static u8 t8152_apcie_stopped;

enum { RC, PHY, AXI, CLK, AUS5, PORT, WINS };
static u32 regs[WINS][0x24000 / 4];
struct wr { int win; u32 off, val; };
static struct wr wlog[64];
static unsigned int nlog, clk_busy;
static bool pg_stuck, phy_stuck;
/* The windows that may be touched, one bit each */
static unsigned int allowed = ~0U;

static int find(const void *addr, u32 *off)
{
	int w = (int)(((uintptr_t)addr - (uintptr_t)regs) / sizeof(regs[0]));

	assert(w >= 0 && w < WINS && (allowed & BIT(w)));
	*off = (u32)((uintptr_t)addr - (uintptr_t)regs[w]);
	/* The PHY answers with its always-on part on and its power gate open */
	assert(w != PHY || ((regs[AUS5][0x410 / 4] & 1) && !(regs[AUS5][0x40c / 4] & 1)));
	return w;
}

static u32 readl(const void *addr)
{
	u32 off;
	int w = find(addr, &off);

	if (w == CLK && !off && clk_busy && !--clk_busy)
		regs[CLK][0] &= ~BIT(31);
	return regs[w][off / 4];
}

static void writel(u32 val, void *addr)
{
	u32 off;
	int w = find(addr, &off);

	assert(nlog < 64);
	wlog[nlog++] = (struct wr){ w, off, val };
	regs[w][off / 4] = val;
	if (w == PHY && off == 0x20004 && !phy_stuck)
		regs[PHY][0x20008 / 4] = val & BIT(4) ? 0x11 : 0;
	if (w == AUS5 && off == 0xc && !pg_stuck)
		regs[AUS5][0x40c / 4] = val & 1;
	if (w == CLK && !off && (val & BIT(1)) && !(val & BIT(2))) {
		regs[CLK][0] |= BIT(31);
		clk_busy = 3;
	}
	if (w == RC && off == 0x48 && (val & 1))
		regs[RC][0x50 / 4] |= 1;
}

#define readl_poll_timeout_atomic(addr, val, cond, delay_us, timeout_us) ({ \
	int __n = 100, __ret = 0; \
	while (((val) = readl(addr)), !(cond)) \
		if (!__n--) { __ret = -ETIMEDOUT; break; } \
	__ret; })

static void apple_tunable_apply(void *base, struct apple_tunable *t)
{
	for (size_t i = 0; i < t->sz; i++)
		writel((readl(base + t->values[i].offset) & ~t->values[i].mask) | t->values[i].value,
		       base + t->values[i].offset);
}

/*PRODUCTION*/

/*
 * The running block as measured on a J873g, where the gate's flag (AUS5 +0x40c) reads 0.
 * pcieclkgen's words are made up.
 */
static void running(void)
{
	memset(regs, 0, sizeof(regs));
	regs[RC][0x4c / 4] = 0x140;
	regs[RC][0x50 / 4] = 1;
	regs[PHY][0x4000 / 4] = 0x80300001;
	regs[PHY][0x10000 / 4] = 0x63000070;
	regs[PHY][0x20000 / 4] = 0xfbe03040;
	regs[PHY][0x20004 / 4] = 0x10;
	regs[PHY][0x20008 / 4] = 0x11;
	regs[AXI][0x104 / 4] = regs[AXI][0x108 / 4] = 1;
	regs[CLK][0] = 0x20;
	regs[CLK][0x800 / 4] = 0x15;
	regs[AUS5][0x410 / 4] = 1;
	nlog = clk_busy = 0;
	pg_stuck = phy_stuck = false;
}

/* What the wake finds after a power loss: the PHY kept its registers, the rest is at its defaults */
static void slept(void)
{
	memset(regs[AUS5], 0, sizeof(regs[AUS5]));
	regs[RC][4 / 4] = 0x103;
	regs[RC][0x50 / 4] = 0;
	regs[AXI][0x104 / 4] = regs[AXI][0x108 / 4] = 1;
	regs[CLK][0] = 0x20;
	regs[CLK][0x800 / 4] = 0x15;
	nlog = 0;
}

static void check(const char *what, const struct wr *want, size_t n)
{
	for (size_t i = 0; i < n || i < nlog; i++) {
		if (i < n && i < nlog && !memcmp(&wlog[i], &want[i], sizeof(*want)))
			continue;
		fprintf(stderr, "%s: write %zu of %u/%zu: %d+%#x = %#x, not %d+%#x = %#x\n",
			what, i, nlog, n, wlog[i].win, wlog[i].off, wlog[i].val,
			i < n ? want[i].win : -1, i < n ? want[i].off : 0, i < n ? want[i].val : 0);
		assert(!"order");
	}
}

int main(void)
{
	static struct apple_tunable table = { 2, {
		{ 0x20000, BIT(26), 0 }, { 0x10000, BIT(28), 0 } } };
	static const struct wr stop[] = {
		{ PHY, 0x4000, 0x80300000 }, { PHY, 0x20000, 0xfbc03040 },
		{ PHY, 0x20004, 0x30 }, { PHY, 0x20004, 0x20 },
		{ AUS5, 0x410, 0 }, { AUS5, 0xc, 1 },
		{ CLK, 0, 0x1a }, { CLK, 0, 0x1e }, { CLK, 0, 0x1d }, { CLK, 0x800, 0x10 },
		{ AXI, 0x104, 0 }, { AXI, 0x108, 0 },
	};
	static const struct wr start[] = {
		{ AUS5, 0x410, 1 },
		{ PHY, 0x20000, 0xfbc03040 }, { PHY, 0x10000, 0x63000070 },
		{ PHY, 0x20004, 0x30 }, { PHY, 0x20004, 0x10 },
		{ PHY, 0x20000, 0xfbe03040 }, { PHY, 0x4000, 0x80300001 },
		{ RC, 4, 0 }, { RC, 0x4c, 0x140 }, { RC, 0x48, 1 },
	};
	static const struct wr left_running[] = {
		{ AUS5, 0x410, 1 },
		{ PHY, 0x4000, 0x80300000 }, { PHY, 0x20000, 0xfbc03040 },
		{ PHY, 0x20004, 0x30 }, { PHY, 0x20004, 0x20 },
	};
	struct apple_sleep s = {
		.apcie_rc = regs[RC], .apcie_phy = regs[PHY], .apcie_axi = regs[AXI],
		.apcie_clkgen = regs[CLK], .apcie_cio3pll = regs[AUS5],
		.apcie_phy_tunable = &table,
		.npcie_quiesce = 2, .pcie_quiesce = { { regs[PORT] }, { regs[PORT] + 0x1000 } },
	};

	/* 1. The whole stop, and the start after the block lost its power */
	running();
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	check("stop", stop, sizeof(stop) / sizeof(stop[0]));
	assert(t8152_apcie_stopped == T8152_APCIE_STOP_RAN);
	slept();
	assert(!t8152_apcie_start(&s));
	check("start", start, sizeof(start) / sizeof(start[0]));
	assert(t8152_apcie_stopped == T8152_APCIE_STOP_RAN);

	/* 2. A wait that never ends is noted, and the rest still runs */
	running();
	pg_stuck = true;
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	check("stop with the gate stuck", stop, sizeof(stop) / sizeof(stop[0]));
	assert(t8152_apcie_stopped == (T8152_APCIE_STOP_RAN | BIT(2)));
	running();
	phy_stuck = true;
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	check("stop with the PHY stuck", stop, sizeof(stop) / sizeof(stop[0]));
	assert(t8152_apcie_stopped == (T8152_APCIE_STOP_RAN | BIT(0)));

	/* 3. A port that still has its clock keeps the block; the wake takes the PHY into reset */
	running();
	regs[PORT][(0x1000 * 4 + 0x800) / 4] = 0x100101;
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	assert(!nlog && !t8152_apcie_stopped);
	slept();
	assert(!t8152_apcie_start(&s));
	assert(nlog > 5 && !memcmp(wlog, left_running, sizeof(left_running)));

	/* 4. So do the ports of a host without its driver, which nobody stopped */
	running();
	s.npcie_quiesce = 0;
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	assert(!nlog && !t8152_apcie_stopped);
	s.npcie_quiesce = 2;

	/* 5. And a root complex that does not run */
	running();
	regs[RC][0x50 / 4] = 0;
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	assert(!nlog && !t8152_apcie_lane_cfg_valid);

	/*
	 * 6. A PHY that was left running and does not go into reset at the wake: the error comes
	 * back before its table is written, and the commit's note stays as it was
	 */
	running();
	regs[PORT][(0x1000 * 4 + 0x800) / 4] = 0x100101;
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	regs[PORT][(0x1000 * 4 + 0x800) / 4] = 0;
	slept();
	phy_stuck = true;
	assert(t8152_apcie_start(&s) == -ETIMEDOUT);
	check("start with the PHY stuck", left_running, sizeof(left_running) / sizeof(left_running[0]));
	assert(!t8152_apcie_stopped);

	/*
	 * 7. A wake that finds the block still powered and stopped: only the gate's flag is read.
	 * The next commit leaves it alone, and after a power loss it starts as ever.
	 */
	running();
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	nlog = 0;
	allowed = BIT(AUS5);
	assert(t8152_apcie_start(&s) == -ESHUTDOWN && !nlog);
	assert(t8152_apcie_left_stopped && t8152_apcie_stopped == T8152_APCIE_STOP_RAN);
	allowed = 0;
	t8152_apcie_save(&s);
	t8152_apcie_stop(&s);
	assert(!t8152_apcie_stopped);
	allowed = ~0U;
	slept();
	assert(!t8152_apcie_start(&s) && !t8152_apcie_left_stopped);
	check("start after the next sleep", start, sizeof(start) / sizeof(start[0]));
	return 0;
}
'''


def extract(name: str, src: str) -> str:
    m = re.search(rf"^static (?:void|int) {name}\([^;{{]*\)\n\{{.*?^\}}\n", src, re.M | re.S)
    if not m:
        raise AssertionError(f"function {name} not found")
    return m.group(0)


def swap(src: str, first: str, second: str) -> str:
    assert src.count(first) == 1 and src.count(second) == 1 and src.index(first) < src.index(second)
    return src.replace(second, "").replace(first, second + first)


def replace(src: str, old: str, new: str) -> str:
    assert src.count(old) == 1, old
    return src.replace(old, new)


PHY_OFF = "\tif (t8152_apcie_phy_off(s))\n\t\tt8152_apcie_stopped |= BIT(0);\n\n"
GATE = "\twritel(readl(aus5 + T8152_AUS5_GATE) | T8152_AUS5_GATE_CLOSE, aus5 + T8152_AUS5_GATE);\n"
PLL2 = "\twritel(readl(clk + T8152_CLK_PLL2) & ~T8152_CLK_PLL2_ON, clk + T8152_CLK_PLL2);\n"
RUNNING = "\t\tif (readl(s->pcie_quiesce[i].port + APCIE_PORT_APPCLK) & APCIE_PORT_APPCLK_EN)\n\t\t\treturn;\n"
NONE_ARMED = "\tif (!s->npcie_quiesce)\n\t\treturn;\n"
RUN = "\twritel(readl(phy + T8152_PHY_CTRL) | T8152_PHY_CTRL_RUN, phy + T8152_PHY_CTRL);\n"
COMMON = "\twritel(readl(phy + APCIE_PHY_COMMON) | BIT(0), phy + APCIE_PHY_COMMON);\n"
RESET = "\t\tret = t8152_apcie_phy_off(s);\n\t\tif (ret)\n\t\t\treturn ret;\n"
OPEN = "\tif (aus5)\n\t\twritel(readl(aus5 + T8152_AUS5_AON_PHY) | T8152_AUS5_AON_PHY_ON,\n" \
       "\t\t       aus5 + T8152_AUS5_AON_PHY);\n"
TABLE = "\tif (s->apcie_phy_tunable)\n\t\tapple_tunable_apply(phy, s->apcie_phy_tunable);\n"
MUTATIONS = {
    "drop-phy-reset": lambda s: replace(s, PHY_OFF, ""),
    "drop-gate": lambda s: replace(s, GATE, ""),
    "drop-second-pll-word": lambda s: replace(s, PLL2, ""),
    "stop-under-running-port": lambda s: replace(s, RUNNING, "\t\t;\n"),
    "stop-without-host-driver": lambda s: replace(s, NONE_ARMED, ""),
    "common-before-run": lambda s: swap(s, RUN, COMMON),
    "phy-table-before-gate": lambda s: swap(s, OPEN, TABLE),
    "start-behind-closed-gate": lambda s: replace(s, "\tif (closed)\n\t\treturn -ESHUTDOWN;\n", ""),
    "stop-what-is-stopped": lambda s: s.replace("\tif (t8152_apcie_left_stopped)\n\t\treturn;\n", ""),
    "start-ignores-phy-reset": lambda s: replace(s, RESET, "\t\tt8152_apcie_phy_off(s);\n"),
    "start-writes-stop-note": lambda s: replace(
        s, RESET, RESET.replace("return ret", "return (t8152_apcie_stopped |= BIT(0)), ret")),
    "stop-hides-phy-reset": lambda s: replace(s, PHY_OFF, "\tt8152_apcie_phy_off(s);\n\n"),
}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mutation", choices=MUTATIONS)
    args = ap.parse_args()

    src = MUTATIONS[args.mutation](T8152_SRC) if args.mutation else T8152_SRC
    defines = re.findall(r"^#define (?:APCIE|T8152)_\w+[ \t]+[^\n\\]+$", SLEEP_SRC + "\n" + src, re.M)
    prod = "\n".join(extract(name, src) for name in FUNCTIONS)
    try:
        with tempfile.TemporaryDirectory() as td:
            c_file, exe = Path(td) / "block.c", Path(td) / "block"
            c_file.write_text(HARNESS.replace("/*DEFINES*/", "\n".join(defines)).replace("/*PRODUCTION*/", prod))
            subprocess.run(["clang", "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-variable",
                            str(c_file), "-o", str(exe)], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            if r.returncode != 0:
                raise AssertionError(f"T8152 PCIe block test failed: {r.stderr.strip()}")
    except AssertionError as e:
        print(f"Assertion failed: {e}", file=sys.stderr)
        return 1

    print("7 T8152 shared PCIe block tests PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
