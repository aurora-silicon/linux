#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""A port that misses its clock or its link once after a sleep gets another try from reset."""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pcie_apple_source import pcie_source  # noqa: E402

SRC = pcie_source()


def extract_function(src: str, name: str) -> str:
    m = re.search(rf"^static (?:void|int) {name}\([^;]*?\)\n\{{.*?^\}}\n", src, re.M | re.S)
    if not m:
        raise RuntimeError(f"function {name} not found")
    return m.group(0)


FIXTURE = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
#define __iomem
#define BIT(nr) (1U << (nr))
#define IS_REACHABLE(x) 1
#define CONFIG_MFD_MACSMC 1
#define PHY_LANE_CFG 0x0
#define PHY_LANE_CFG_REFCLK0REQ BIT(0)
#define PHY_LANE_CFG_REFCLK1REQ BIT(1)
#define PHY_LANE_CFG_REFCLK0ACK BIT(2)
#define PHY_LANE_CFG_REFCLK1ACK BIT(3)
#define PHY_LANE_CFG_REFCLKEN (BIT(9) | BIT(10))
#define PHY_LANE_CFG_REFBUF_OFF BIT(17)
#define PHY_LANE_CFG_REFCLKCGEN (BIT(30) | BIT(31))
#define PHY_LANE_CTL_CFGACC BIT(15)
#define PORT_LTSSMCTL 0x80
#define PORT_INTSTAT 0x100
#define PORT_APPCLK 0x800
#define PORT_APPCLK_EN BIT(0)
#define PORT_STATUS 0x804
#define PORT_STATUS_READY BIT(0)
#define PORT_REFCLK_EN BIT(0)
#define PORT_PERST_OFF BIT(0)
#define PORT_T8152_PERST_GUARD 0x900
#define PORT_T8152_PERST_GUARD_EN BIT(0)
#define PORT_T8152_UCTRL_IDLE BIT(1)
#define PORT_T8152_PIPE_RST BIT(2)
#define PORT_T8152_PIPE_RST_STS 0x904
#define PORT_T8152_PIPE_RST_STS_IDLE BIT(0)

struct gpio_desc { int value; int sets; };
struct device { int id; };
struct device_node { int id; };
struct apple_smc_warm_reset { int count; };
struct hw_info {
	u32 port_perst, port_refclk, phy_lane_ctl;
	bool pipe_rst, retain_clocks, refbuf_off;
};
struct apple_pcie_port {
	struct device_node *np;
	uint8_t *base, *phy;
	struct gpio_desc *perst_gpio, *pwren_gpio;
	struct apple_smc_warm_reset hib_warm_reset;
};
struct apple_pcie {
	struct device *dev;
	const struct hw_info *hw;
};

static uint32_t port_mem[0x400], phy_mem[4];
static int setups, starts, fail_clock, fail_link, slept;

static u32 *cell(void *addr) { return addr; }
static void settle(void *addr)
{
	/* The PHY acknowledges a dropped clock request; READY follows the port's clock. */
	if ((uint8_t *)addr == (uint8_t *)phy_mem) {
		if (!(phy_mem[0] & PHY_LANE_CFG_REFCLK0REQ))
			phy_mem[0] &= ~PHY_LANE_CFG_REFCLK0ACK;
		if (!(phy_mem[0] & PHY_LANE_CFG_REFCLK1REQ))
			phy_mem[0] &= ~PHY_LANE_CFG_REFCLK1ACK;
	}
	if (!(port_mem[PORT_APPCLK / 4] & PORT_APPCLK_EN))
		port_mem[PORT_STATUS / 4] &= ~PORT_STATUS_READY;
}
static void rmw_set(u32 set, void *addr) { *cell(addr) |= set; settle(addr); }
static void rmw_clear(u32 clr, void *addr) { *cell(addr) &= ~clr; settle(addr); }
static u32 readl_relaxed(void *addr) { return *cell(addr); }
static void apple_pcie_port_writel(struct apple_pcie_port *port, u32 val, u32 off)
{
	*cell(port->base + off) = off == PORT_INTSTAT ? 0 : val;
}
static int gpiod_set_value_cansleep(struct gpio_desc *g, int val)
{
	if (g) {
		g->value = val;
		g->sets++;
	}
	return 0;
}
static void msleep(int ms) { slept += ms; }
static void usleep_range(int a, int b) { (void)a; (void)b; }
static int apple_smc_warm_reset(struct apple_smc_warm_reset *r, bool noirq)
{
	(void)r; (void)noirq;
	return 0;
}
static void apple_pcie_t8152_port_reset(struct apple_pcie_port *port) { (void)port; }
#define readl_relaxed_poll_timeout(addr, val, cond, d, t) ({ \
	(val) = readl_relaxed(addr); (cond) ? 0 : -ETIMEDOUT; })
#define dev_info(dev, ...) ((void)(dev))
#define dev_warn(dev, ...) ((void)(dev))
#define dev_dbg(dev, ...) ((void)(dev))

/* Each try has to start from a port in reset without clocks and power. */
static int apple_pcie_setup_link(struct apple_pcie *pcie, struct apple_pcie_port *port,
				 struct device_node *np)
{
	(void)np;
	if (setups++) {
		assert(port->perst_gpio->value == 1);
		assert(!(*cell(port->base + pcie->hw->port_perst) & PORT_PERST_OFF));
		assert(!port_mem[PORT_LTSSMCTL / 4]);
		assert(slept >= 100);
		if (!pcie->hw->retain_clocks) {
			assert(!(phy_mem[0] & (PHY_LANE_CFG_REFCLK0REQ | PHY_LANE_CFG_REFCLK1REQ |
					       PHY_LANE_CFG_REFCLK0ACK | PHY_LANE_CFG_REFCLK1ACK |
					       PHY_LANE_CFG_REFCLKEN)));
			assert(!(port_mem[PORT_APPCLK / 4] & PORT_APPCLK_EN));
			assert(!(port_mem[PORT_STATUS / 4] & PORT_STATUS_READY));
			if (pcie->hw->port_refclk)
				assert(!(*cell(port->base + pcie->hw->port_refclk) & PORT_REFCLK_EN));
		}
		if (port->pwren_gpio)
			assert(port->pwren_gpio->value == 0);
	}
	slept = 0;
	port_mem[PORT_APPCLK / 4] |= PORT_APPCLK_EN;
	gpiod_set_value_cansleep(port->pwren_gpio, 1);
	phy_mem[0] |= PHY_LANE_CFG_REFCLK0REQ;
	if (fail_clock && fail_clock--)
		return -ETIMEDOUT;
	phy_mem[0] |= PHY_LANE_CFG_REFCLK0ACK | PHY_LANE_CFG_REFCLK1REQ |
		      PHY_LANE_CFG_REFCLK1ACK | PHY_LANE_CFG_REFCLKEN;
	if (pcie->hw->port_refclk)
		*cell(port->base + pcie->hw->port_refclk) |= PORT_REFCLK_EN;
	*cell(port->base + pcie->hw->port_perst) |= PORT_PERST_OFF;
	port->perst_gpio->value = 0;
	port_mem[PORT_STATUS / 4] |= PORT_STATUS_READY;
	return 0;
}
static int apple_pcie_hib_port_start(struct apple_pcie *pcie, struct apple_pcie_port *port)
{
	(void)pcie; (void)port;
	starts++;
	port_mem[PORT_LTSSMCTL / 4] = 1;
	return 0;
}
static int apple_pcie_hib_port_trained(struct apple_pcie *pcie, struct apple_pcie_port *port)
{
	(void)pcie; (void)port;
	return fail_link && fail_link-- ? -ETIMEDOUT : 0;
}

/* PRODUCTION_CODE */

static int run(const struct hw_info *hw, bool power, int clock, int link)
{
	static struct gpio_desc perst, pwren;
	struct device dev = {};
	struct device_node np = {};
	struct apple_pcie pcie = { .dev = &dev, .hw = hw };
	struct apple_pcie_port port = {
		.np = &np, .base = (uint8_t *)port_mem, .phy = (uint8_t *)phy_mem,
		.perst_gpio = &perst, .pwren_gpio = power ? &pwren : NULL,
	};

	memset(port_mem, 0, sizeof(port_mem));
	memset(phy_mem, 0, sizeof(phy_mem));
	memset(&perst, 0, sizeof(perst));
	memset(&pwren, 0, sizeof(pwren));
	setups = starts = slept = 0;
	fail_clock = clock;
	fail_link = link;
	return apple_pcie_hib_port_up(&pcie, &port, false);
}

int main(void)
{
	/* M2 Pro to M3; M1 and M2 with their own clock and lane registers; M3 Pro. */
	const struct hw_info hws[] = {
		{ .port_perst = 0x82c },
		{ .port_perst = 0x814, .port_refclk = 0x810, .phy_lane_ctl = 4 },
		{ .port_perst = 0x82c, .refbuf_off = true },
	};
	unsigned int i, power;

	for (i = 0; i < sizeof(hws) / sizeof(hws[0]); i++) {
		for (power = 0; power < 2; power++) {
			/* A good port comes up at once and is not reset. */
			assert(run(&hws[i], power, 0, 0) == 0 && setups == 1);
			/* The clock or the link missing once, then both in turn. */
			assert(run(&hws[i], power, 1, 0) == 0 && setups == 2 && starts == 1);
			assert(run(&hws[i], power, 0, 1) == 0 && setups == 2 && starts == 2);
			assert(run(&hws[i], power, 1, 1) == 0 && setups == 3);
			/* A dead port is given up on. */
			assert(run(&hws[i], power, 9, 0) == -ETIMEDOUT && setups == 3);
		}
	}
	printf("pcie-apple-link-retry-tests: all assertions passed\n");
	return 0;
}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mutation", default=None)
    args = ap.parse_args()

    code = extract_function(SRC, "apple_pcie_hib_port_clocks_off")
    code += "\n" + extract_function(SRC, "apple_pcie_hib_port_up")
    if args.mutation:
        old, new = {
            "one-try": ("const int tries = 3;", "const int tries = 1;"),
            "keep-clock-request":
                ("rmw_clear(PHY_LANE_CFG_REFCLK0REQ | PHY_LANE_CFG_REFCLK1REQ, lane);", ""),
            "keep-power": ("gpiod_set_value_cansleep(port->pwren_gpio, 0);", ""),
        }[args.mutation]
        assert code.count(old) == 1
        code = code.replace(old, new)

    with tempfile.TemporaryDirectory() as td:
        c_path = Path(td) / "test.c"
        bin_path = Path(td) / "test"
        c_path.write_text(FIXTURE.replace("/* PRODUCTION_CODE */", code))
        subprocess.run(["cc", "-O2", "-Wall", "-Werror", "-Wno-unused-function",
                        str(c_path), "-o", str(bin_path)], check=True)
        return 1 if subprocess.run([str(bin_path)]).returncode else 0


if __name__ == "__main__":
    sys.exit(main())
