// SPDX-License-Identifier: GPL-2.0-only
/* The T8132 host's own sleep and wake code, on two modelled ports. */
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
#define GENMASK(h, l) ((~0U << (l)) & (~0U >> (31 - (h))))
#define FIELD_PREP(m, v) (((u32)(v) << __builtin_ctz(m)) & (m))
#define FIELD_GET(m, v) (((v) & (m)) >> __builtin_ctz(m))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define PCI_SLOT(d) ((d) >> 3)
#define PCI_DEVFN(s, f) (((s) << 3) | (f))
#define PCIE_ECAM_OFFSET(b, d, w) (((b) << 20) | ((d) << 12) | (w))
#define PCIE_T_PVPERL_MS 100
#define PCIE_RESET_CONFIG_WAIT_MS 100
#define PCI_EXP_LNKCAP_SLS 0xf
#define PCI_EXP_LNKCAP_MLW GENMASK(9, 4)
#define PCI_EXP_LNKCTL2_TLS 0xf
#define PORT_LTSSMCTL 0x80
#define PORT_LTSSMCTL_START BIT(0)
#define PORT_INTSTAT 0x100
#define PORT_INTMSK 0x104
#define PORT_MSICFG 0x124
#define PORT_MSICFG_EN BIT(0)
#define PORT_MSIBASE 0x128
#define PORT_LINKSTS 0x208
#define PORT_LINKSTS_UP BIT(0)
#define PORT_LINKSTS_BUSY BIT(2)
#define PORT_APPCLK 0x800
#define PORT_APPCLK_EN BIT(0)
#define PORT_APPCLK_CGDIS BIT(8)
#define PORT_STATUS 0x804
#define PORT_STATUS_READY BIT(0)
#define PORT_PERST_OFF BIT(0)
#define PHY_LANE_CFG 0
#define PHY_LANE_CFG_REFCLK0REQ BIT(0)
#define PHY_LANE_CFG_REFCLK1REQ BIT(1)
#define PHY_LANE_CFG_REFCLK0ACK BIT(2)
#define PHY_LANE_CFG_REFCLK1ACK BIT(3)
#define PHY_LANE_CFG_REFBUF_OFF BIT(4)
#define PHY_LANE_CFG_REFCLKEN (BIT(9) | BIT(10))
#define PHY_LANE_CFG_REFCLKCGEN (BIT(30) | BIT(31))
#define NEO_PHY_POLL_US 50000
#define NEO_RC_POLL_US 250000
#define NEO_DBI_CAP_LNKCAP 0x7c
#define NEO_DBI_CAP_LNKCAP2 0x9c
#define NEO_DBI_LNKCAP2_SLS GENMASK(6, 1)
#define NEO_DBI_CAP_LNKCTL2 0xa0
#define NEO_DBI_PORT_LINK_CONTROL 0x710
#define NEO_DBI_PORT_LINK_MODE GENMASK(21, 16)
#define NEO_DBI_WIDTH_SPEED_CONTROL 0x80c
#define NEO_DBI_LINK_WIDTH GENMASK(12, 8)
#define NEO_DBI_SPEED_CHANGE BIT(17)
#define NEO_DBI_RO_WR 0x8bc
#define NEO_DBI_RO_WR_EN BIT(0)
#define PORTS 2
#define VECS 4
#define RIDS 8
#define RID2SID 0x3000
#define MSIMAP 0x3800
#define MSIADDR 0x168
#define MSIADDR_HI 0x16c

struct apple_pcie_reset_reg {
	u16 offset;
	u32 value;
};

struct device_node {
	int id;
};

struct device {
	struct device_node *of_node;
	bool awake_path, gated, fails;
	int resumed;
};

struct gpio_desc {
	int port;
	bool asserted, stuck;
};

struct apple_tunable {
	int unused;
};

struct pci_bus;
struct pci_dev {
	struct device dev;
	unsigned int devfn;
	bool disconnected, restored;
	struct pci_bus *subordinate;
};

struct pci_bus {
	struct pci_bus *parent;
	struct pci_dev *self;
	int index;
};

struct pci_host_bridge {
	struct pci_bus *bus;
};

struct pci_config_window {
	char *win;
};

struct hw_info {
	u32 port_msiaddr, port_msiaddr_hi, port_msimap, port_perst;
	bool adopt_link;
};

struct apple_pcie {
	struct device *dev;
	const struct hw_info *hw;
	struct pci_config_window *cfg;
	int nvecs;
	bool t8132_sleep, t8132_sleep_down, t8132_host_failed;
};

struct apple_pcie_port {
	struct apple_pcie *pcie;
	char *base, *phy;
	int idx, sid_map_sz, lock;
	bool link_failed, irq_disabled, sleep_clock_failed, managed;
	u32 sid_map;
	u32 saved_intmask, saved_rid2sid[RIDS];
	struct gpio_desc *sleep_perst, *sleep_clkreq;
	struct device *sleep_dart;
	struct apple_tunable *sleep_tables[4];
	u32 *saved_msimap;
	u32 saved_appclk, saved_msicfg, saved_msibase, saved_msiaddr, saved_msiaddr_hi;
	u32 saved_link_mode, saved_link_width, saved_lnkcap;
};

static u32 regs[PORTS][0x4000 / 4], phys[PORTS][1];
static u32 ecam[3 * 0x8000 / 4];
static unsigned int reads[PORTS], writes[PORTS], dbi_writes[PORTS], ups[PORTS];
/* The first poll of this number (from 1) that times out, on this port */
static int fail_port, fail_poll, polls;
static unsigned int reads_at_timeout, writes_at_timeout;
static bool via_firmware;

static struct device host, darts[PORTS];
static struct gpio_desc perst[PORTS], clkreq;
static u32 msimaps[PORTS][VECS];
static struct pci_config_window cfg = { .win = (char *)ecam };
static const struct hw_info hw = { MSIADDR, MSIADDR_HI, MSIMAP, 0x82c };
static struct apple_pcie pcie = { .dev = &host, .hw = &hw, .cfg = &cfg, .nvecs = VECS };
static struct apple_pcie_port ports[PORTS];
static struct pci_bus root_bus, child_bus[PORTS], far_bus;
static struct pci_dev rps[PORTS], fns[PORTS], bridge_below;
static struct pci_host_bridge host_bridge = { &root_bus };

#define list_for_each_entry(p, head, member) \
	for (p = ports; p < ports + PORTS ; p++)
#define pci_host_bridge_from_priv(p) ((void)(p), &host_bridge)
#define dev_err(d, ...) ((void)(d), printf(__VA_ARGS__))
#define dev_info(d, ...) ((void)(d), printf(__VA_ARGS__))

static int port_of(const char *p)
{
	for (int i = 0; i < PORTS; i++)
		if (p >= (char *)regs[i] && p < (char *)regs[i] + sizeof(regs[i]))
			return i;
	return -1;
}

static int phy_of(const char *p)
{
	for (int i = 0; i < PORTS; i++)
		if (p == (char *)phys[i])
			return i;
	return -1;
}

static u32 readl(const void *p)
{
	int i = port_of(p);

	if (i >= 0)
		reads[i]++;
	else if (phy_of(p) >= 0)
		reads[phy_of(p)]++;
	return *(const u32 *)p;
}

static u16 readw(const void *p)
{
	return *(const u16 *)p;
}

static void writel(u32 v, void *p)
{
	int i = port_of(p);

	if (i >= 0) {
		u32 off = (char *)p - (char *)regs[i];

		writes[i]++;
		if (off == hw.port_perst && (v & PORT_PERST_OFF))
			regs[i][PORT_STATUS / 4] = PORT_STATUS_READY;
		if (off == PORT_LTSSMCTL && (v & PORT_LTSSMCTL_START)) {
			/* Nothing behind the port runs before its DART and its routes are back. */
			assert(!darts[i].gated && !perst[i].asserted);
			assert(regs[i][RID2SID / 4] == ports[i].saved_rid2sid[0]);
			regs[i][PORT_LINKSTS / 4] |= PORT_LINKSTS_UP;
		}
		if (off == PORT_INTMSK && v != ~0U)
			assert(regs[i][PORT_LINKSTS / 4] & PORT_LINKSTS_UP);
	} else if (phy_of(p) >= 0) {
		v &= ~(PHY_LANE_CFG_REFCLK0ACK | PHY_LANE_CFG_REFCLK1ACK);
		v |= (v & (PHY_LANE_CFG_REFCLK0REQ | PHY_LANE_CFG_REFCLK1REQ)) << 2;
		writes[phy_of(p)]++;
	} else {
		size_t off = (char *)p - (char *)ecam;

		assert(off < sizeof(ecam));
		for (i = 0; i < PORTS; i++)
			if (off / 0x8000 == (size_t)ports[i].idx) {
				/* Only a core that's ready answers. */
				assert(regs[i][PORT_STATUS / 4] & PORT_STATUS_READY);
				dbi_writes[i]++;
			}
	}
	*(u32 *)p = v;
}

static void writew(u16 v, void *p)
{
	*(u16 *)p = v;
}

static void rmw_set(u32 set, void *p)
{
	writel(readl(p) | set, p);
}

static void rmw_clear(u32 clr, void *p)
{
	writel(readl(p) & ~clr, p);
}

static bool poll_fails(const char *p)
{
	int i = port_of(p) >= 0 ? port_of(p) : phy_of(p);

	if (i != fail_port)
		return false;
	if (++polls != fail_poll)
		return false;
	reads_at_timeout = reads[i];
	writes_at_timeout = writes[i];
	return true;
}

#define readl_poll_timeout(p, v, cond, delay, us)                      \
	({                                                              \
		char *_p = (char *)(p);                                 \
		(void)(delay);                                          \
		(void)(us);                                             \
		(v) = readl(_p);                                        \
		poll_fails(_p) ? -ETIMEDOUT : (cond) ? 0 : -ETIMEDOUT;  \
	})

static u32 apple_pcie_port_readl(struct apple_pcie_port *port, u32 off)
{
	return readl(port->base + off);
}

static void apple_pcie_port_writel(struct apple_pcie_port *port, u32 v, u32 off)
{
	writel(v, port->base + off);
}

static void apple_pcie_port_rmw_set(struct apple_pcie_port *port, u32 set, u32 off)
{
	rmw_set(set, port->base + off);
}

static void apple_pcie_port_rmw_clear(struct apple_pcie_port *port, u32 clr, u32 off)
{
	rmw_clear(clr, port->base + off);
}

static u32 port_rid2sid_offset(struct apple_pcie_port *port, int i)
{
	(void)port;
	return RID2SID + 4 * i;
}

static u32 apple_pcie_rid2sid_write(struct apple_pcie_port *port, int i, u32 v)
{
	apple_pcie_port_writel(port, v, port_rid2sid_offset(port, i));
	return v;
}

static void apple_pcie_port_disable_irq(struct apple_pcie_port *port)
{
	port->irq_disabled = true;
}

static void apple_pcie_port_enable_irq(struct apple_pcie_port *port)
{
	port->irq_disabled = false;
}

static int gpiod_direction_output(struct gpio_desc *g, int v)
{
	if (g->stuck)
		return -EIO;
	g->asserted = v;
	if (v)
		regs[g->port][PORT_LINKSTS / 4] &= ~PORT_LINKSTS_UP;
	return 0;
}

static int gpiod_set_value(struct gpio_desc *g, int v)
{
	return gpiod_direction_output(g, v);
}

static int gpiod_direction_input(struct gpio_desc *g)
{
	return g->stuck ? -EIO : 0;
}

static int apple_dart_host_resume(struct device *dart)
{
	assert(dart->gated);
	if (dart->fails)
		return -EIO;
	dart->gated = false;
	dart->resumed++;
	return 0;
}

static void apple_tunable_apply(void *base, struct apple_tunable *t)
{
	(void)base;
	(void)t;
}

static bool pm_resume_via_firmware(void)
{
	return via_firmware;
}

#define APCIE_PORT_APPCLK PORT_APPCLK
#define APCIE_PORT_APPCLK_EN PORT_APPCLK_EN
#define APCIE_PORT_LINKSTS PORT_LINKSTS
#define APCIE_PORT_LINKSTS_UP PORT_LINKSTS_UP
#define sleep_ps_on(...) true

static bool apcie_ports_host_owned = true;
static unsigned int stops[PORTS];

static void sleep_apcie_port_stop(void *s, void *port, void *phy, int pin, bool low, bool radio)
{
	int i = port_of(port);

	assert(i >= 0 && radio == (i == 0));
	stops[i]++;
}

static struct apple_sleep {
	struct sleep_soc {
		bool apcie_ports_host;
	} *soc;
	struct device_node *pins_np;
	bool apcie_ports_unowned, pins_lost;
	void *pins, *dev;
	unsigned int npins, pin_irq_groups;
	u32 pins_saved[4];
	unsigned long pins_skip;
	bool apcie_port_stopped;
	unsigned int napcie_ports;
	int radio_perst;
	bool radio_perst_low;
	int hid_en_pin;
	bool hid_en_active_low;
	struct {
		void *port, *phy;
		int idx, perst;
		bool enabled, down, perst_low;
	} apcie_ports[PORTS];
	bool pcie_ans_stopped;
	int pcie_ans_on_ret;
} wake, *apple_sleep = &wake;

static bool s2idle_apcie_lowered;
static bool s2idle_ans_failed;

static bool apple_sleep_s2idle_apcie_lowered(void)
{
	return s2idle_apcie_lowered;
}

static bool apple_sleep_s2idle_ans_failed(void)
{
	return s2idle_ans_failed;
}

static void device_set_awake_path(struct device *dev)
{
	dev->awake_path = true;
}

static void apple_sleep_apcie_port_up(unsigned int idx)
{
	for (int i = 0; i < PORTS; i++)
		if (ports[i].idx == (int)idx) {
			wake.apcie_ports[i].down = false;
			ups[i]++;
		}
}

static struct pci_dev *pci_get_slot(struct pci_bus *bus, unsigned int devfn)
{
	assert(bus == &root_bus);
	for (int i = 0; i < PORTS; i++)
		if (rps[i].devfn == devfn)
			return &rps[i];
	return NULL;
}

static void pci_dev_put(struct pci_dev *dev)
{
	(void)dev;
}

static void pci_restore_state(struct pci_dev *dev)
{
	dev->restored = true;
}

static int pci_dev_set_disconnected(struct pci_dev *dev, void *data)
{
	(void)data;
	dev->disconnected = true;
	return 0;
}

static void pci_walk_bus(struct pci_bus *bus, int (*fn)(struct pci_dev *, void *), void *data)
{
	fn(&fns[bus->index], data);
}

static bool pci_is_root_bus(struct pci_bus *bus)
{
	return !bus->parent;
}

static void msleep(unsigned int ms)
{
	(void)ms;
}

/* One allocated RID slot per endpoint for the final pci_disable_device(). */
#define pci_dev_id(dev) (0x100U + (unsigned int)((dev) - fns))
#define mutex_lock(...) ((void)0)
#define mutex_unlock(...) ((void)0)
#define apple_radio_writer_closed(p) ((void)(p), false)
#define apple_pcie_radio_terminal() assert(0)
#define dev_dbg(...) ((void)0)
#define for_each_set_bit(i, map, size) \
	for ((i) = 0; (i) < (size); (i)++) \
		if ((map) & BIT(i))
#define bitmap_release_region(map, i, order) ((void)(order), (map) &= ~BIT(i))

static struct apple_pcie_port *apple_pcie_get_port(struct pci_dev *dev)
{
	return &ports[dev - fns];
}

struct irq_data {
	struct apple_pcie_port *port;
	unsigned int hwirq;
};

#define PORT_INT_INTx_MASK 15
#define PORT_INT_LINK_DOWN 14
#define irq_data_get_irq_chip_data(data) ((data)->port)
#define guard(type) mock_guard
#define mock_guard(lock) ((void)(lock))

/* ACTUAL_FUNCTIONS */

/* Two modelled reset lines on pins 1 and 3, with an unrelated pin between. */
struct apple_gpio_pinctrl {
	struct {
		unsigned int npins;
	} pinctrl_desc;
	unsigned long saved_valid;
	u32 *saved;
};

static struct apple_gpio_pinctrl controller;
static struct device_node bank, other;
static struct sleep_soc soc = { .apcie_ports_host = true };
static u32 pins[1024];

#define dev_get_drvdata(...) (&controller)
#define clear_bit(i, bits) ((bits) &= ~BIT(i))
#define test_bit(i, bits) ((bits) & BIT(i))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define U32_MAX UINT32_MAX
#define bitmap_weight(...) 0U
#define apple_sleep_pcie_pwren_hold_perst(...) false
#define apple_sleep_pcie_wake_hold_perst(...) false
#define readl(p) (*(u32 *)(p))
#define writel(v, p) (*(u32 *)(p) = (v))

static void apple_gpio_pinctrl_put_back(struct device *dev, struct apple_gpio_pinctrl *ctl)
{
	for (int i = 0; i < 4; i++)
		if (test_bit(i, ctl->saved_valid))
			pins[i] = ctl->saved[i];
	ctl->saved_valid = 0;
}

/* PIN_FUNCTIONS */
#undef readl
#undef writel

static void check_disable(int i, bool available)
{
	unsigned int before = reads[i], written = writes[i];

	ports[i].sid_map = BIT(0);
	if (available)
		regs[i][RID2SID / 4] = pci_dev_id(&fns[i]);
	apple_pcie_disable_device(&host_bridge, &fns[i]);
	assert(reads[i] == before + available);
	assert(writes[i] == written + available);
	assert(ports[i].sid_map == (available ? 0 : BIT(0)));
}

static u32 *ecam_reg(int i, u32 off)
{
	return &ecam[(ports[i].idx * 0x8000 + off) / 4];
}

static void boot(void)
{
	memset(regs, 0, sizeof(regs));
	memset(phys, 0, sizeof(phys));
	memset(ecam, 0, sizeof(ecam));
	memset(ports, 0, sizeof(ports));
	memset(darts, 0, sizeof(darts));
	memset(perst, 0, sizeof(perst));
	clkreq.stuck = false;
	memset(rps, 0, sizeof(rps));
	memset(fns, 0, sizeof(fns));
	memset(ups, 0, sizeof(ups));
	fail_port = -1;
	pcie.t8132_sleep = true;
	pcie.t8132_host_failed = false;
	wake.hid_en_pin = -1;
	wake.hid_en_active_low = false;
	wake.napcie_ports = PORTS;
	for (int i = 0; i < PORTS; i++) {
		struct apple_pcie_port *p = &ports[i];

		perst[i].port = i;
		p->pcie = &pcie;
		p->base = (char *)regs[i];
		p->phy = (char *)phys[i];
		p->idx = 2 * i;
		wake.apcie_ports[i].port = p->base;
		wake.apcie_ports[i].idx = p->idx;
		wake.apcie_ports[i].enabled = true;
		wake.apcie_ports[i].down = false;
		p->sid_map_sz = RIDS;
		p->sleep_perst = &perst[i];
		p->sleep_clkreq = i ? NULL : &clkreq;
		p->sleep_dart = &darts[i];
		p->saved_msimap = msimaps[i];
		rps[i].devfn = PCI_DEVFN(p->idx, 0);
		child_bus[i] = (struct pci_bus){ &root_bus, &rps[i], i };
		rps[i].subordinate = &child_bus[i];
		regs[i][PORT_INTMSK / 4] = 0xfb512f0 + i;
		regs[i][PORT_APPCLK / 4] = PORT_APPCLK_EN | (i ? PORT_APPCLK_CGDIS : 0);
		regs[i][PORT_MSICFG / 4] = PORT_MSICFG_EN | 0x50;
		regs[i][PORT_MSIBASE / 4] = 0x40 + i;
		regs[i][MSIADDR / 4] = 0xfffff000;
		regs[i][MSIADDR_HI / 4] = 0x7;
		regs[i][PORT_LINKSTS / 4] = PORT_LINKSTS_UP;
		regs[i][PORT_STATUS / 4] = PORT_STATUS_READY;
		for (int j = 0; j < RIDS; j++)
			regs[i][(RID2SID + 4 * j) / 4] = 0x80000000 + 0x100 * i + j;
		for (int j = 0; j < VECS; j++)
			regs[i][(MSIMAP + 4 * j) / 4] = 0x80000010 + 0x100 * i + j;
		*ecam_reg(i, NEO_DBI_CAP_LNKCAP) = 0x10 | (i ? 1 : 2);
		*ecam_reg(i, NEO_DBI_PORT_LINK_CONTROL) = FIELD_PREP(NEO_DBI_PORT_LINK_MODE, 1);
		*ecam_reg(i, NEO_DBI_WIDTH_SPEED_CONTROL) = FIELD_PREP(NEO_DBI_LINK_WIDTH, 1);
	}
}

/* What the deep sleep takes: every register, the link, and what the DARTs can answer. */
static void lose_power(void)
{
	memset(regs, 0, sizeof(regs));
	memset(phys, 0, sizeof(phys));
	memset(ecam, 0, sizeof(ecam));
	for (int i = 0; i < PORTS; i++) {
		darts[i].gated = true;
		rps[i].restored = false;
		*ecam_reg(i, NEO_DBI_CAP_LNKCAP) = 0x44;
	}
	polls = 0;
	memset(reads, 0, sizeof(reads));
	memset(writes, 0, sizeof(writes));
	memset(dbi_writes, 0, sizeof(dbi_writes));
	via_firmware = true;
	sleep_apcie_ports_mark_down(&wake);
}

static void check_up(int i)
{
	struct apple_pcie_port *p = &ports[i];

	assert(!p->sleep_clock_failed);
	assert(!p->link_failed && !p->irq_disabled && !perst[i].asserted);
	assert(darts[i].resumed && !darts[i].gated && rps[i].restored);
	assert(!rps[i].disconnected && !fns[i].disconnected);
	assert(regs[i][PORT_LINKSTS / 4] & PORT_LINKSTS_UP);
	assert(regs[i][PORT_INTMSK / 4] == 0xfb512f0u + i);
	assert(regs[i][PORT_MSICFG / 4] == (PORT_MSICFG_EN | 0x50));
	assert(regs[i][PORT_MSIBASE / 4] == 0x40u + i);
	assert(regs[i][MSIADDR / 4] == 0xfffff000 && regs[i][MSIADDR_HI / 4] == 0x7);
	for (int j = 0; j < RIDS; j++)
		assert(regs[i][(RID2SID + 4 * j) / 4] == 0x80000000u + 0x100 * i + j);
	for (int j = 0; j < VECS; j++)
		assert(regs[i][(MSIMAP + 4 * j) / 4] == 0x80000010u + 0x100 * i + j);
	assert(!!(regs[i][PORT_APPCLK / 4] & PORT_APPCLK_CGDIS) == !!i);
	/* The loader's width and speed, and not the reset values 4 and x4 */
	assert(*ecam_reg(i, NEO_DBI_CAP_LNKCAP) == (0x10u | (i ? 1 : 2)));
	assert(*ecam_reg(i, NEO_DBI_CAP_LNKCAP2) == (i ? 0x2u : 0x6u));
	assert(FIELD_GET(NEO_DBI_PORT_LINK_MODE, *ecam_reg(i, NEO_DBI_PORT_LINK_CONTROL)) == 1);
	assert(FIELD_GET(NEO_DBI_LINK_WIDTH, *ecam_reg(i, NEO_DBI_WIDTH_SPEED_CONTROL)) == 1);
	assert(!(*ecam_reg(i, NEO_DBI_RO_WR) & NEO_DBI_RO_WR_EN));
	assert(!apple_pcie_t8132_port_lost(&pcie, &root_bus, rps[i].devfn));
	assert(!apple_pcie_t8132_port_lost(&pcie, &child_bus[i], 0));
}

static void check_lost(int i)
{
	assert(ports[i].link_failed && ports[i].irq_disabled);
	assert(rps[i].disconnected && fns[i].disconnected);
	assert(!(regs[i][PORT_LTSSMCTL / 4] & PORT_LTSSMCTL_START));
	assert(!(regs[i][PORT_LINKSTS / 4] & PORT_LINKSTS_UP));
	assert(apple_pcie_t8132_port_lost(&pcie, &root_bus, rps[i].devfn));
	assert(apple_pcie_t8132_port_lost(&pcie, &child_bus[i], PCI_DEVFN(3, 1)));
	bridge_below.devfn = PCI_DEVFN(5, 0);
	far_bus = (struct pci_bus){ &child_bus[i], &bridge_below, 0 };
	assert(apple_pcie_t8132_port_lost(&pcie, &far_bus, 0));
}

/* A root bus scan also probes slots absent from the port list. */
static void check_config_scan(bool shared_failure)
{
	for (int slot = 0; slot < 32; slot++) {
		bool lost = shared_failure;

		for (int i = 0; i < PORTS; i++)
			if (ports[i].idx == slot && ports[i].link_failed)
				lost = true;
		assert(apple_pcie_t8132_port_lost(&pcie, &root_bus, PCI_DEVFN(slot, 0)) == lost);
	}
}

/* Both shared domains are on. Only restored ports may be accessed. */
static void check_next_stop(void)
{
	unsigned int before[PORTS];

	memcpy(before, reads, sizeof(before));
	memset(stops, 0, sizeof(stops));
	wake.apcie_port_stopped = false;
	sleep_apcie_port_stop_once(&wake);
	for (int i = 0; i < PORTS; i++) {
		if (ports[i].link_failed)
			assert(reads[i] == before[i] && !stops[i]);
		else
			assert(stops[i] == 1);
	}
}

static void sleep_and_wake(void)
{
	assert(!apple_pcie_t8132_suspend_noirq(&pcie));
	assert(pcie.t8132_sleep_down && host.awake_path);
	lose_power();
	assert(!apple_pcie_t8132_resume_noirq(&pcie));
	assert(!pcie.t8132_sleep_down);
	check_next_stop();
}

/* A local clock failure in s2idle, a refused sleep, then a deep wake. */
static void check_s2idle_clock_failure(int bad)
{
	boot();
	wake.pcie_ans_on_ret = 0;
	fail_port = bad;
	fail_poll = 1;
	assert(!apple_pcie_t8132_suspend_noirq(&pcie));
	lose_power();
	via_firmware = false;
	s2idle_apcie_lowered = true;
	assert(!apple_pcie_t8132_resume_noirq(&pcie));
	s2idle_apcie_lowered = false;
	check_up(!bad);
	check_lost(bad);
	assert(ports[bad].sleep_clock_failed && darts[bad].gated);
	assert(reads[bad] == reads_at_timeout && writes[bad] == writes_at_timeout);

	fail_port = -1;
	assert(!apple_pcie_t8132_suspend_noirq(&pcie));
	assert(!apple_pcie_t8132_resume_noirq(&pcie));
	check_up(!bad);
	check_lost(bad);
	assert(reads[bad] == reads_at_timeout && writes[bad] == writes_at_timeout);

	sleep_and_wake();
	check_up(!bad);
	check_lost(bad);
	assert(!reads[bad] && !writes[bad] && !dbi_writes[bad]);
	assert(ups[!bad] == 2 && !ups[bad]);
}

/* A shared power failure must also cover the port lost on the preceding cycle. */
static void check_lost_then_raise_failure(int bad, bool deep)
{
	boot();
	wake.pcie_ans_stopped = true;
	wake.pcie_ans_on_ret = 0;
	fail_port = bad;
	fail_poll = 5;
	sleep_and_wake();
	check_lost(bad);
	check_up(!bad);
	check_config_scan(false);

	fail_port = -1;
	assert(!apple_pcie_t8132_suspend_noirq(&pcie));
	lose_power();
	via_firmware = deep;
	s2idle_apcie_lowered = !deep;
	s2idle_ans_failed = !deep;
	wake.pcie_ans_on_ret = deep ? -ETIMEDOUT : 0;
	assert(!apple_pcie_t8132_resume_noirq(&pcie));
	check_config_scan(true);
	for (int i = 0; i < PORTS; i++) {
		check_lost(i);
		check_disable(i, false);
		assert(!reads[i] && !writes[i] && !dbi_writes[i]);
	}
	s2idle_apcie_lowered = false;
	s2idle_ans_failed = false;
	wake.pcie_ans_on_ret = 0;
}

/* A link edge after suspend_device_irqs() can leave the child masked. */
static void check_link_irq_after_raise(int i, bool failed)
{
	struct irq_data irq = { .port = &ports[i], .hwirq = PORT_INT_LINK_DOWN };
	unsigned int before, written;

	boot();
	regs[i][PORT_INTMSK / 4] &= ~BIT(irq.hwirq);
	apple_port_irq_mask(&irq);
	apple_port_irq_ack(&irq);
	assert(regs[i][PORT_INTMSK / 4] & BIT(irq.hwirq));
	wake.pcie_ans_stopped = true;
	wake.pcie_ans_on_ret = failed ? -ETIMEDOUT : 0;
	sleep_and_wake();
	before = reads[i];
	written = writes[i];
	/* resume_device_irqs() can unmask independently of the chained parent. */
	apple_port_irq_unmask(&irq);
	if (!failed)
		assert(!(regs[i][PORT_INTMSK / 4] & BIT(irq.hwirq)));
	apple_port_irq_ack(&irq);
	apple_port_irq_mask(&irq);
	assert(reads[i] == before + (failed ? 0 : 2));
	assert(writes[i] == written + (failed ? 0 : 3));
	wake.pcie_ans_on_ret = 0;
}

static void check_pin_replay(unsigned int failed, bool shared)
{
	struct device gpio = { .of_node = &bank };
	u32 saved[] = { 0, 3, 5, 3 };
	unsigned int i;

	boot();
	wake.soc = &soc;
	wake.pcie_ans_stopped = true;
	wake.pcie_ans_on_ret = shared ? -ETIMEDOUT : 0;
	wake.pins_np = &bank;
	wake.pins = pins;
	wake.npins = ARRAY_SIZE(saved);
	wake.apcie_ports_unowned = true;
	for (i = 0; i < PORTS; i++) {
		wake.apcie_ports[i].perst = 1 + 2 * i;
		wake.apcie_ports[i].perst_low = true;
		darts[i].fails = !shared && (failed & BIT(i));
	}
	sleep_and_wake();
	wake.pins_lost = true;
	memcpy(wake.pins_saved, saved, sizeof(saved));
	controller.pinctrl_desc.npins = ARRAY_SIZE(saved);
	controller.saved = saved;
	controller.saved_valid = GENMASK(3, 1);
	assert(!apple_sleep_apcie_owns_perst(&other, 1));
	wake.apcie_ports[0].enabled = false;
	assert(!apple_sleep_apcie_owns_perst(&bank, 1));
	wake.apcie_ports[0].enabled = true;
	wake.apcie_ports_unowned = false;
	assert(!apple_sleep_apcie_owns_perst(&bank, 1));
	wake.apcie_ports_unowned = true;
	/* Pinctrl can run while even a healthy port is still in reset. */
	pins[1] = pins[3] = 2;
	pins[2] = 0;
	assert(!apple_gpio_pinctrl_resume_noirq(&gpio));
	assert(pins[1] == 2 && pins[2] == 5 && pins[3] == 2);
	for (i = 0; i < PORTS; i++) {
		assert(perst[i].asserted == !!(failed & BIT(i)));
		pins[1 + 2 * i] = perst[i].asserted ? 2 : 3;
	}
	apple_sleep_restore_pins();
	for (i = 0; i < PORTS; i++)
		assert(pins[1 + 2 * i] == ((failed & BIT(i)) ? 2 : 3));
	assert(!apple_sleep_apcie_owns_perst(&bank, 1));
}

int main(void)
{
	unsigned int before;

	/* A host without per-port notifications still uses the hardware link. */
	boot();
	apcie_ports_host_owned = false;
	wake.apcie_ports[1].down = true;
	regs[1][PORT_APPCLK / 4] |= PORT_APPCLK_EN;
	regs[1][PORT_LINKSTS / 4] |= PORT_LINKSTS_UP;
	check_next_stop();
	apcie_ports_host_owned = true;

	/* Other hosts can recover links and still release their RID slots. */
	boot();
	pcie.t8132_sleep = false;
	ports[0].link_failed = true;
	check_disable(0, true);

	/* Three good cycles */
	boot();
	for (unsigned int n = 1; n <= 3; n++) {
		sleep_and_wake();
		check_config_scan(false);
		for (int i = 0; i < PORTS; i++) {
			check_up(i);
			assert(ups[i] == n);
		}
	}

	for (int i = 0; i < PORTS; i++)
		check_disable(i, true);

	/* A prior error is irrelevant if this wake did not power-cycle the block. */
	boot();
	wake.pcie_ans_on_ret = -ETIMEDOUT;
	sleep_and_wake();
	for (int i = 0; i < PORTS; i++)
		check_up(i);
	wake.pcie_ans_stopped = true;

	/* A refused sleep: nothing was lost and nothing is written */
	boot();
	assert(!apple_pcie_t8132_suspend_noirq(&pcie));
	memset(writes, 0, sizeof(writes));
	via_firmware = false;
	assert(!apple_pcie_t8132_resume_noirq(&pcie));
	for (int i = 0; i < PORTS; i++)
		assert(!ports[i].irq_disabled && !writes[i] && !ups[i] && !darts[i].resumed);
	wake.pcie_ans_on_ret = 0;

	/*
	 * Either port failing at each wait: both clock acks, ready, not busy, link up. The other
	 * one comes back, and the DART is only restored under a port that's clocked.
	 */
	for (int bad = 0; bad < PORTS; bad++)
		for (int poll = 1; poll <= 5; poll++) {
			u32 rid2sid[RIDS], msimap[VECS];

			boot();
			fail_port = bad;
			fail_poll = poll;
			sleep_and_wake();
			check_lost(bad);
			check_up(!bad);
			assert(perst[bad].asserted && !ups[bad] && ups[!bad] == 1);
			assert(darts[bad].resumed == (poll == 5));
			assert(!!dbi_writes[bad] == (poll == 5));
			assert(ports[bad].sleep_clock_failed == (poll < 5));
			/* No cleanup access until clock setup has succeeded. */
			if (poll < 5) {
				assert(reads[bad] == reads_at_timeout);
				assert(writes[bad] == writes_at_timeout);
			}

			/* Final disable must leave the disconnected function alone. */
			check_disable(bad, false);

			/* The next sleep keeps the good copy and leaves the lost port alone. */
			memcpy(rid2sid, ports[bad].saved_rid2sid, sizeof(rid2sid));
			memcpy(msimap, ports[bad].saved_msimap, sizeof(msimap));
			before = ports[bad].saved_intmask;
			fail_port = -1;
			sleep_and_wake();
			check_lost(bad);
			check_up(!bad);
			check_disable(bad, false);
			check_disable(!bad, true);
			assert(!writes[bad] && !dbi_writes[bad] && !ups[bad] && ups[!bad] == 2);
			assert(!memcmp(rid2sid, ports[bad].saved_rid2sid, sizeof(rid2sid)));
			assert(!memcmp(msimap, ports[bad].saved_msimap, sizeof(msimap)));
			assert(before == 0xfb512f0u + bad && before == ports[bad].saved_intmask);
		}

	/* A DART that can't be restored: no link is trained over it. */
	boot();
	darts[0].fails = true;
	sleep_and_wake();
	check_lost(0);
	check_up(1);
	assert(perst[0].asserted && darts[0].gated);
	check_disable(0, false);

	/* Neither GPIO failure gets as far as touching the port. */
	boot();
	perst[1].stuck = true;
	sleep_and_wake();
	check_lost(1);
	check_up(0);
	assert(!reads[1] && !writes[1] && !dbi_writes[1]);
	check_disable(1, false);

	boot();
	clkreq.stuck = true;
	sleep_and_wake();
	check_lost(0);
	check_up(1);
	assert(!reads[0] && !writes[0] && !dbi_writes[0]);
	check_disable(0, false);

	/* Deep wake failed before the shared block was ready for port MMIO. */
	boot();
	wake.pcie_ans_stopped = true;
	wake.pcie_ans_on_ret = -ETIMEDOUT;
	sleep_and_wake();
	check_config_scan(true);
	for (int i = 0; i < PORTS; i++) {
		check_lost(i);
		check_disable(i, false);
		assert(perst[i].asserted && !reads[i] && !writes[i] && !dbi_writes[i]);
		assert(!ups[i] && !darts[i].resumed);
	}

	/* s2idle APCIe power-cycle restores both ports without pm_resume_via_firmware() */
	boot();
	assert(!apple_pcie_t8132_suspend_noirq(&pcie));
	lose_power();
	via_firmware = false;
	s2idle_apcie_lowered = true;
	s2idle_ans_failed = false;
	assert(!apple_pcie_t8132_resume_noirq(&pcie));
	for (int i = 0; i < PORTS; i++) {
		check_up(i);
		assert(ups[i] == 1);
	}

	/* s2idle APCIe raise failure disconnects every port without MMIO */
	boot();
	assert(!apple_pcie_t8132_suspend_noirq(&pcie));
	lose_power();
	via_firmware = false;
	s2idle_apcie_lowered = true;
	s2idle_ans_failed = true;
	assert(!apple_pcie_t8132_resume_noirq(&pcie));
	check_config_scan(true);
	check_next_stop();
	for (int i = 0; i < PORTS; i++) {
		check_lost(i);
		check_disable(i, false);
		assert(perst[i].asserted && !reads[i] && !writes[i] && !dbi_writes[i]);
		assert(!ups[i] && !darts[i].resumed);
	}
	s2idle_apcie_lowered = false;
	s2idle_ans_failed = false;

	for (int bad = 0; bad < PORTS; bad++) {
		check_s2idle_clock_failure(bad);
		check_lost_then_raise_failure(bad, true);
		check_lost_then_raise_failure(bad, false);
	}

	for (int i = 0; i < PORTS; i++) {
		check_link_irq_after_raise(i, false);
		check_link_irq_after_raise(i, true);
	}

	for (unsigned int failed = 0; failed < 4; failed++)
		check_pin_replay(failed, false);
	check_pin_replay(3, true);

	puts("PASS: T8132 APCIe deep sleep, failed restores and the sleep after them");
	return 0;
}
