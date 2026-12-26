#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""T8122: a reference clock that stays away after a sleep starts the shared PCIe part again."""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
APPLE = ROOT / "drivers/soc/apple"

# name -> (text, replacement) in sleep-t8122.h
MUTATIONS = {
    "one-try": ("#define T8122_APCIE_WAKE_TRIES\t\t3", "#define T8122_APCIE_WAKE_TRIES\t\t1"),
    "drop-port0-error": ("\t\t\tret = t8122_port0_wake(s);", "\t\t\tt8122_port0_wake(s);"),
    "keep-phy-domain": ("\tsleep_ps_lower(s, T8122_PS_APCIE_PHY_SW);\n", ""),
    "keep-port-domain": ("\t\tsleep_ps_lower(s, T8122_PS_APCIE_GP);\n", ""),
    "undo-without-clock": ("if (!t8122.apcie_clocked || try ==", "if (try =="),
    "undo-a-phy-that-never-came-up": ("\tif (t8122.apcie_phy_up) {", "\tif (true) {"),
    "fail-the-other-ports": ("\treturn shared;\n", "\treturn ret;\n"),
}

FIXTURE = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef uint16_t u16;
#define __iomem
#define BIT(n) (1U << (n))
#define GENMASK(h, l) (((~0U) << (l)) & (~0U >> (31 - (h))))
#define FIELD_GET(m, v) (((v) & (m)) / ((m) & -(m)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define PS_ACTUAL GENMASK(7, 4)

struct device { int id; };
struct apple_sleep { struct device *dev; char *ps; };

/* One buffer for each register block. */
enum { AXI, RC, CLK, PHY, IP, PORT, PSW, NBLK };
static u32 mem[NBLK][0x5000];
#define BLK(b) ((char *)mem[b])

static bool clk_dead;		/* the clock generator never settles */
static bool phy_clk_dead;	/* the PHY's own clocks stay away until its domain went off */
static int sick;		/* 1: until the PHY's domain went off, 2: the ports' as well, 3: for good */
static int warned, informed, phy_off, gp_off, raises;

static int block(const char *p, u32 *off)
{
	int b;

	for (b = 0; b < NBLK; b++)
		if (p >= BLK(b) && p < BLK(b) + sizeof(mem[b])) {
			*off = p - BLK(b);
			return b;
		}
	assert(!"stray access");
	return -1;
}

/* The PHY IP and the lanes answer only once the PHY has both clocks and is out of reset. */
static void phy_access(int b, u32 off)
{
	u32 ctrl = mem[PHY][APCIE_PHY_CTRL / 4];

	if (b == PHY || b == IP)
		assert(!clk_dead);	/* no clock, no answer */
	if (b == IP || (b == PHY && off == T8122_APCIE_PHY_LANE0))
		assert(!phy_clk_dead && (ctrl & 3) == 3 && !(ctrl & T8122_APCIE_PHY_CTRL_RESET));
}

static u32 readl(const char *p)
{
	u32 off, v, up;
	int b = block(p, &off);

	v = mem[b][off / 4];
	phy_access(b, off);
	if (b == CLK && off == APCIE_CLK_CTRL)
		return clk_dead ? v | APCIE_CLK_BUSY : v & ~APCIE_CLK_BUSY;
	if (b == PHY && off == APCIE_PHY_CTRL)
		return (v & ~0xcU) | (phy_clk_dead ? 0 : (v & 3) << 2);
	if (b == PHY && off == APCIE_PHY_READY)
		return !!(mem[PHY][APCIE_PHY_RUN / 4] & APCIE_PHY_RUN_EN2);
	if (b == PHY && off == T8122_APCIE_PHY_LANE0) {
		up = (mem[PHY][APCIE_PHY_CTRL / 4] & 3) == 3 && !sick;
		return (v & ~0xcU) | (up ? (v & 3) << 2 : 0);
	}
	if (b == RC && off == APCIE_RC_READY_STAT)
		return mem[RC][APCIE_RC_READY_START / 4] & 1;
	if (b == PORT && off == 0x804)
		return mem[PORT][APCIE_PORT_APPCLK / 4] & 1;
	return v;
}

static void writel(u32 v, char *p)
{
	u32 off;
	int b = block(p, &off);

	phy_access(b, off);
	mem[b][off / 4] = v;
	if (b == PSW && off == T8122_PS_APCIE_PHY_SW)
		mem[b][off / 4] = (v & ~PS_ACTUAL) | 0x40;
}

#define readl_poll_timeout_atomic(addr, val, cond, delay, timeout) \
	({ (val) = readl(addr); (cond) ? 0 : -ETIMEDOUT; })
#define dev_warn(dev, ...) ((void)(dev), warned++, printf(__VA_ARGS__))
#define dev_info(dev, ...) ((void)(dev), informed++, printf(__VA_ARGS__))

static int sleep_ps_raise_start(struct apple_sleep *s, u32 off)
{
	raises += off == T8122_PS_APCIE;
	return 0;
}

static void sleep_ps_lower(struct apple_sleep *s, u32 off)
{
	if (off == T8122_PS_APCIE_PHY_SW) {
		phy_off++;
		phy_clk_dead = false;
		if (sick == 1)
			sick = 0;
	} else {
		assert(off == T8122_PS_APCIE_GP);
		gp_off++;
		if (sick == 2)
			sick = 0;
	}
}

static int sleep_ps_wait_off(struct apple_sleep *s, u32 off) { return 0; }

static const struct { u32 off, val; } t8122_phy_ip_words[] = { { 0x28, 1 } };
static void t8122_port_lane_restore(unsigned int i) { }

static struct {
	char *apcie_axi, *apcie_rc, *apcie_clkgen, *apcie_phy, *apcie_phy_ip;
	struct { char *port, *phy; bool saved; } apcie_port[T8122_APCIE_PORTS];
	u32 apcie_axi_ports;
	const char *apcie_step;
	bool apcie_clocked, apcie_phy_up;
} t8122;
"""

MAIN = r"""
static struct device dev;
static struct apple_sleep s = { .dev = &dev };

static int wake(int is_sick, bool dead)
{
	memset(mem, 0, sizeof(mem));
	warned = informed = phy_off = gp_off = raises = 0;
	sick = is_sick;
	clk_dead = dead;
	return t8122_apcie_wake(&s);
}

static bool lane_up(void)
{
	return (readl(t8122.apcie_port[0].phy) & 0x60f) == 0x60f;
}

int main(void)
{
	s.ps = BLK(PSW);
	t8122.apcie_axi = BLK(AXI);
	t8122.apcie_rc = BLK(RC);
	t8122.apcie_clkgen = BLK(CLK);
	t8122.apcie_phy = BLK(PHY);
	t8122.apcie_phy_ip = BLK(IP);
	t8122.apcie_port[0].port = BLK(PORT);
	t8122.apcie_port[0].phy = BLK(PHY) + T8122_APCIE_PHY_LANE0;

	/* A wake where everything answers: one pass, no domain switched off, no line. */
	assert(wake(0, false) == 0 && lane_up());
	assert(raises == 1 && !phy_off && !gp_off && !warned && !informed);

	/* The lane's clock is back once the PHY's domain has been off. */
	assert(wake(1, false) == 0 && lane_up());
	assert(raises == 2 && phy_off == 1 && !gp_off && warned == 1 && informed == 1);

	/* Only once the ports' domain has been off as well. */
	assert(wake(2, false) == 0 && lane_up());
	assert(raises == 3 && phy_off == 2 && gp_off == 1 && warned == 2 && informed == 1);

	/* The PHY's own clock stays away: its inner block and the lane aren't touched. */
	phy_clk_dead = true;
	assert(wake(0, false) == 0 && lane_up());
	assert(raises == 2 && phy_off == 1 && !gp_off && warned == 1 && informed == 1);

	/* Never: three tries, and the ports past port 0 still get theirs. */
	assert(wake(3, false) == 0 && !lane_up());
	assert(raises == 3 && warned == 3 && !informed);

	/* No clock generator: nothing past it is touched, and no port can come back. */
	assert(wake(0, true) == -ETIMEDOUT);
	assert(raises == 1 && !phy_off && !gp_off && warned == 1);
	printf("t8122-apcie-wake-retry-tests: all assertions passed\n");
	return 0;
}
"""


def function(src: str, name: str) -> str:
    m = re.search(rf"^static (?:void|int) {name}\([^;]*?\)\n\{{.*?^\}}\n", src, re.M | re.S)
    if not m:
        raise RuntimeError(f"function {name} not found")
    return m.group(0)


def defines(src: str, pattern: str) -> str:
    return "".join(m.group(0) for m in re.finditer(rf"^#define\s+(?:{pattern})\s.*\n", src, re.M))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--mutation", choices=sorted(MUTATIONS))
    args = ap.parse_args()
    sleep = (APPLE / "sleep.c").read_text()
    t8122 = (APPLE / "sleep-t8122.h").read_text()
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        if t8122.count(old) != 1:
            raise RuntimeError(f"{args.mutation}: text to change not found once")
        t8122 = t8122.replace(old, new)
    code = (
        defines(sleep, r"APCIE_\w+") + defines(t8122, r"T8122_(?:PS_)?APCIE\w*|T8122_PS_ANS|T8122_PS_AUTO_IDLE")
        + FIXTURE
        + "".join(function(sleep, f) for f in ("sleep_apcie_phy_clock", "sleep_apcie_port_clock"))
        + "".join(function(t8122, f) for f in (
            "t8122_apcie_phy_ip_down", "t8122_apcie_shared_down", "t8122_raise_apcie", "t8122_port_start",
            "t8122_port0_wake", "t8122_apcie_wake_undo", "t8122_apcie_wake"))
        + MAIN
    )
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / "test.c"
        c.write_text(code)
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wno-unused", "-o", f"{tmp}/test", str(c)], check=True)
        return 1 if subprocess.run([f"{tmp}/test"], cwd=tmp).returncode else 0


if __name__ == "__main__":
    raise SystemExit(main())
