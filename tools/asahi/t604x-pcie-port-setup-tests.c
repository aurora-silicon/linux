// SPDX-License-Identifier: GPL-2.0-only
/* A T604x port's setup over a deep sleep: apple-sleep's stop and wake, then the host's start. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef uint16_t u16;
#define __iomem
#define U32_MAX (~0U)
#define BIT(n) (1U << (n))
#define GENMASK(h, l) ((~0U << (l)) & (~0U >> (31 - (h))))
#define FIELD_PREP(m, v) (((u32)(v) << __builtin_ctz(m)) & (m))
#define FIELD_GET(m, v) (((v) & (m)) >> __builtin_ctz(m))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define ERR_PTR(e) ((void *)(long)(e))
#define PCI_DEVFN(s, f) (((s) << 3) | (f))
#define PCIE_ECAM_OFFSET(b, d, w) (((b) << 20) | ((d) << 12) | (w))
#define PCI_EXP_LNKCAP_SLS 0xf
#define PCI_EXP_LNKCAP_MLW GENMASK(9, 4)
#define PCI_EXP_LNKCTL2_TLS 0xf
/* ACTUAL_DEFINES */
#define T6040_PERST_HOLD_US 1000
#define T6040_L2_WAIT_US 50000
#define SLEEP_PCIE_PORT_LINKSTS_L2 BIT(6)
#define T6040_GP_PORTS 4
#define PS_APCIE_GP 0
#define PS_APCIE_SYS_GP 4
#define PS_ACTUAL GENMASK(7, 4)
#define PS_ACTIVE 0xf
#define GP_PIN_DATA BIT(0)

struct device { int unused; };
struct platform_device { struct device dev; };
struct device_node { int unused; };
struct apple_tunable {
	size_t sz;
	struct { u32 offset, mask, value; } values[4];
};
struct hw_info {
	bool pipe_rst, retain_clocks, s2r_rc_setup;
	u32 port_refclk, port_perst;
};
struct pci_config_window { char *win; };
struct apple_radio { struct { struct device *provider; } dart; };
struct apple_pcie {
	struct device *dev;
	const struct hw_info *hw;
	struct pci_config_window *cfg;
	struct apple_radio *radio;
};
struct apple_pcie_port {
	struct apple_pcie *pcie;
	struct device_node *np;
	char *base, *phy;
	int idx;
	struct device *cold_dart;
	struct apple_tunable *sleep_tables[4];
	u32 saved_link_mode, saved_link_width, saved_lnkcap;
	bool saved_rc_valid, managed;
};
/* ACTUAL_WORDS */
struct apple_sleep {
	bool pins_saved_valid;
	int npins;
	u32 *pins_saved;
	unsigned long *pins_skip;
};

static inline bool test_bit(int nr, const unsigned long *addr)
{
	return (addr[nr / (8 * sizeof(unsigned long))] >>
		(nr % (8 * sizeof(unsigned long)))) & 1UL;
}

struct t6040_sleep {
	struct apple_sleep *core;
	char *gp_port[T6040_GP_PORTS], *gp_phy[T6040_GP_PORTS], *gp_pins, *soc_east;
	int gp_perst[T6040_GP_PORTS];
	bool gp_perst_low[T6040_GP_PORTS], gp_saved[T6040_GP_PORTS], gp_perst_on_ap;
	u32 gp_phy_saved[T6040_GP_PORTS], gp_appclk_saved[T6040_GP_PORTS];
	u32 gp_perst_saved[T6040_GP_PORTS];
	u32 gp_words_saved[T6040_GP_PORTS][ARRAY_SIZE(t6040_gp_port_words)];
	unsigned int poll_timeouts, gp_clk_timeouts;
};

static u32 regs[0x4000 / 4], phy[1], ecam[2 * 0x8000 / 4], eq[2], pmgr[2] = { 0xf0, 0xf0 };
static bool started, stuck_busy, stuck_dbi, no_table, bad_table;
static int warned, late_words, limits_after_start;
static u32 *const dbi = &ecam[0x8000 / 4];
#define PORT(o) regs[(o) / 4]
#define DBI(o) dbi[(o) / 4]

static u32 readl(const void *p)
{
	const u32 *r = p;

	if (r >= dbi && r < dbi + 0x1000 / 4) {
		if (stuck_dbi)
			return ~0U;
		if (r == &DBI(0x8a8))
			return eq[FIELD_GET(GENMASK(25, 24), DBI(0x890)) & 1];
	}
	return *r;
}
static u16 readw(const void *p) { return *(const u16 *)p; }
static void writew(u16 v, void *p) { *(u16 *)p = v; }

static void writel(u32 v, void *p)
{
	u32 *r = p;

	if (r >= dbi && r < dbi + 0x1000 / 4) {
		if (started)
			limits_after_start++;
		if (stuck_dbi)
			return;
		if (r == &DBI(0x7c) && !(DBI(0x8bc) & 1))
			return;		/* read-only until opened */
		if (r == &DBI(0x8a8)) {
			eq[FIELD_GET(GENMASK(25, 24), DBI(0x890)) & 1] = v;
			return;
		}
	}
	if (r >= regs && r < regs + ARRAY_SIZE(regs)) {
		u32 off = (r - regs) * 4;

		/* The setup words only go in with the port's core in reset. */
		if ((off == 0x130 || off == 0x140 || off == 0x144 || off == 0x808 ||
		     off == 0x834 || off == 0x83c) && (PORT(0x82c) & 1))
			late_words++;
		if (off == PORT_LTSSMCTL && (v & PORT_LTSSMCTL_START)) {
			assert(!(DBI(0x8bc) & 1));
			started = true;
		}
	}
	*r = v;
	if (r == phy)
		*r = (v & ~0xcU) | ((v & 3) << 2);
	PORT(0x88) &= ~1U;
	PORT(0x804) = (PORT(0x800) & 1) && (PORT(0x82c) & 1);
}

#define rmw_set(b, p) writel(readl(p) | (b), p)
#define rmw_clear(b, p) writel(readl(p) & ~(b), p)
#define readl_relaxed readl
#define udelay(n) ((void)(n))
#define poll(p, v, c) ({ (v) = readl(p); (c) ? 0 : -ETIMEDOUT; })
#define readl_relaxed_poll_timeout(p, v, c, s, t) poll(p, v, c)
#define readl_poll_timeout_atomic(p, v, c, s, t) poll(p, v, c)
#define dev_dbg(d, f, ...) ((void)(d))
#define dev_warn(d, f, ...) ((void)(d), warned++)
#define to_platform_device(d) ((struct platform_device *)(d))

static void apple_pcie_port_writel(struct apple_pcie_port *p, u32 v, u32 o) { writel(v, p->base + o); }
static void apple_pcie_port_enable_cg(struct apple_pcie *p, struct apple_pcie_port *q) { }
static void apple_pcie_tunnel_restore_irq_hw(struct apple_pcie_port *p) { }
static void apple_pcie_hib_rid2sid(struct apple_pcie *p, struct apple_pcie_port *q) { }
static int apple_dart_host_restart(struct device *d) { return 0; }
static int radio_dart;
static int apple_dart_radio_usable(struct device *d) { return radio_dart; }

/* The J614s' Wi-Fi port, as its loader publishes it */
static struct apple_tunable tables[4] = {
	{ 1, { { 0x140, 1, 1 } } },
	{ 3, { { 0x78, 0x7000, 0 }, { 0x8c4, 0x3000000, 0x3000000 }, { 0xb80, 0x7f0000, 0x1f0000 } } },
	{ 3, { { 0x154, 0xf0f, 0x404 }, { 0x890, 0x3000000, 0 }, { 0x8a8, 0xffff0f, 1 } } },
	{ 3, { { 0x188, 0xff, 0x44 }, { 0x890, 0x3000000, 0x1000000 }, { 0x8a8, 0xffff0f, 1 } } },
};

static int apple_pcie_port_parse_tables(struct platform_device *d, struct apple_pcie_port *port)
{
	if (bad_table)
		return -EINVAL;
	for (int i = 0; i < 4; i++)
		port->sleep_tables[i] = no_table && i == 3 ? NULL : &tables[i];
	return 0;
}

/* ACTUAL_FUNCTIONS */

/* What a port's core reads once its power is back. The model's values, not the hardware's. */
static void power_loss(void)
{
	memset(regs, 0, sizeof(regs));
	memset(ecam, 0, sizeof(ecam));
	phy[0] = 0;
	DBI(0) = 0x100c106b;
	DBI(0x78) = 0x2000;
	DBI(0x7c) = 0x00400044;
	DBI(0x9c) = 0x1e;
	DBI(0x710) = 0x00070120;
	DBI(0x80c) = 0x00000400;
	eq[0] = eq[1] = 0xffff00;
}

static void boot(void)
{
	power_loss();
	started = false;
	phy[0] = 0x80000000 | 0x60f;
	PORT(0x130) = 0x03000000;
	PORT(0x13c) = 0x10;
	PORT(0x140) = 0x11;
	PORT(0x144) = 0x00253770;
	PORT(0x808) = 0x001000ff;
	PORT(0x800) = 0x00100001;
	PORT(0x82c) = 1;
	PORT(0x804) = 1;
	PORT(0x208) = 1;
	DBI(0x78) = 0;
	DBI(0x7c) = 0x00400012;
	DBI(0x710) = 0x00010120;
	DBI(0x80c) = 0x00000100;
	DBI(0x8c4) = 0x3000000;
	DBI(0xb80) = 0x1f0000;
}

static struct device host;
static const struct hw_info hw = { .s2r_rc_setup = true, .port_perst = 0x82c };
static struct pci_config_window cfg = { (char *)ecam };
static struct apple_pcie pcie = { &host, &hw, &cfg };

/* @t6041: its sleep driver brings the clocks and PERST back, but not the setup words */
static struct apple_pcie_port cycle_as(bool t6041)
{
	struct apple_pcie_port port = { .pcie = &pcie, .base = (char *)regs, .phy = (char *)phy,
					.idx = 1 };
	struct t6040_sleep s = { .gp_port = { (char *)regs }, .gp_phy = { (char *)phy },
				 .gp_perst = { -1, -1, -1, -1 }, .soc_east = (char *)pmgr };

	warned = late_words = limits_after_start = 0;
	stuck_busy = stuck_dbi = false;
	boot();
	apple_pcie_s2r_keep_rc_setup(&port);
	t6040_gp_port_stop(&s, 0);
	assert(!(PORT(0x82c) & 1) && !(PORT(0x800) & 1));
	power_loss();
	if (t6041)
		for (int w = 0; w < ARRAY_SIZE(t6040_gp_port_words); w++)
			s.gp_words_saved[0][w] = PORT(t6040_gp_port_words[w]);
	t6040_gp_pcie_clk(&s);
	assert(!s.gp_clk_timeouts && !late_words);
	return port;
}

static struct apple_pcie_port cycle(void)
{
	return cycle_as(false);
}

int main(void)
{
	struct apple_pcie_port port;

	/* All of it back, before the link starts */
	port = cycle();
	assert(!apple_pcie_hib_port_start(&pcie, &port) && started && !limits_after_start);
	assert(!warned);
	assert(PORT(0x140) == 0x11 && PORT(0x144) == 0x00253770 && PORT(0x808) == 0x001000ff);
	assert(PORT(0x130) == 0x03000000 && PORT(0x13c) == 0x10 && (PORT(0x800) & BIT(20)));
	assert((DBI(0x7c) & 0x3ff) == 0x12 && (DBI(0x710) >> 16) == 1);
	assert(((DBI(0x80c) >> 8) & 0x1f) == 1 && (DBI(0x8c4) & 0x3000000) == 0x3000000);
	assert(DBI(0xb80) == 0x1f0000 && (DBI(0xa0) & 0xf) == 2 && ((DBI(0x9c) >> 1) & 0x3f) == 3);
	assert((eq[0] & 0xffff0f) == 1 && (eq[1] & 0xffff0f) == 1 && !(DBI(0x8bc) & 1));

	/* T6041: the host writes the port's own table */
	port = cycle_as(true);
	assert(!(PORT(0x140) & 1));
	assert(!apple_pcie_hib_port_start(&pcie, &port) && started && !limits_after_start);
	assert(!warned && (PORT(0x140) & 1) && (DBI(0x7c) & 0x3ff) == 0x12);

	/* Link busy: nothing written to the root port */
	port = cycle();
	PORT(0x208) = PORT_LINKSTS_BUSY;
	assert(!apple_pcie_hib_port_start(&pcie, &port) && started);
	assert(warned == 1 && (DBI(0x7c) & 0x3ff) == 0x44);

	/* The root port does not answer */
	port = cycle();
	stuck_dbi = true;
	assert(!apple_pcie_hib_port_start(&pcie, &port) && started);
	assert(warned == 1);

	/* A table missing or unusable: as before this change */
	no_table = true;
	port = cycle();
	assert(!port.saved_rc_valid && !apple_pcie_hib_port_start(&pcie, &port) && started);
	assert(!warned && (DBI(0x7c) & 0x3ff) == 0x44);
	no_table = false;
	bad_table = true;
	port = cycle();
	assert(!port.saved_rc_valid && !apple_pcie_hib_port_start(&pcie, &port) && started);
	assert(warned == 1 && (DBI(0x7c) & 0x3ff) == 0x44);

	/* The managed radio's port is used only if its DART came back; others don't ask */
	bad_table = false;
	port = cycle();
	radio_dart = -EIO;
	assert(!apple_pcie_hib_radio_usable(&pcie, &port));
	port.managed = true;
	assert(apple_pcie_hib_radio_usable(&pcie, &port) == -ENODEV);
	pcie.radio = &(struct apple_radio){ { &host } };
	assert(apple_pcie_hib_radio_usable(&pcie, &port) == -EIO);
	radio_dart = 0;
	assert(!apple_pcie_hib_radio_usable(&pcie, &port));
	pcie.radio = NULL;

	puts("T604x PCIe port setup: 7 cases passed");
	return 0;
}
