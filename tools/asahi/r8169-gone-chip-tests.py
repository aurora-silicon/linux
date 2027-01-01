#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run r8169's open, sleep, close, shutdown and removal code with a chip that is gone.

The functions, the register accessors and the constants come from r8169_main.c. The chip, NAPI,
runtime PM and the calls of phylink, the PHY and the statistics are modelled here. An access to a
chip that the PCI core has marked as disconnected ends the test. So does a second napi_disable(),
which would never return in the kernel, and a second napi_enable(), which is a BUG() there.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
REALTEK = ROOT / 'drivers/net/ethernet/realtek'

ACCESSORS = ('rtl_chip_is_gone', 'RTL_W8', 'RTL_W16', 'RTL_W32', 'RTL_R8', 'RTL_R16', 'RTL_R32')
REGISTERS = (
    'rtl_is_8125', 'rtl_lock_config_regs', 'rtl_unlock_config_regs', 'rtl_pci_commit',
    'rtl_ocp_reg_failure', 'rtl_ocp_gphy_cond', 'r8168_phy_ocp_write', 'r8168_phy_ocp_read',
    '__r8168_mac_ocp_write', '__r8168_mac_ocp_read', 'r8168_mac_ocp_modify',
    'r8169_mdio_read_reg_c45', 'r8169_mdio_write_reg_c45',
    'rtl_ack_events', 'rtl_irq_disable', 'rtl8169_irq_mask_and_ack',
    'rtl_counters_cond', 'rtl8169_do_counters', 'rtl8169_update_counters', 'rtl8169_get_regs',
    'rtl_rar_set', 'rtl_chipcmd_cond', 'rtl_hw_reset', 'rtl_rx_close',
    'rtl8169_napi_disable', 'rtl8169_napi_enable',
)
STATES = (
    'rtl8169_down', 'rtl8169_up', 'rtl8169_close', 'rtl_open', 'rtl_task',
    'rtl8169_net_suspend', 'rtl8169_net_resume', 'rtl8169_runtime_resume',
    'rtl8169_suspend', 'rtl8169_resume',
    'rtl8169_runtime_suspend', 'rtl_shutdown', 'rtl_remove_one',
)

PRELUDE = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t dma_addr_t;
typedef int raw_spinlock_t;

#define __iomem
#define BIT(n) (1U << (n))
#define U8_MAX 0xff
#define U16_MAX 0xffff
#define U32_MAX 0xffffffff
#define GENMASK(h, l) ((~0U >> (31 - (h))) & (~0U << (l)))
#define IS_ENABLED(option) 0
#define likely(x) (x)
#define unlikely(x) (x)
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define lower_32_bits(n) ((u32)(n))
#define upper_32_bits(n) ((u32)((u64)(n) >> 32))
#define DECLARE_BITMAP(name, bits) unsigned long name[1]
#define bitmap_zero(p, n) ((p)[0] = 0)
#define WARN_ONCE(cond, ...) ({ assert(!(cond)); false; })
#define raw_spin_lock_irqsave(lock, flags) ((void)(lock), (flags) = 0)
#define raw_spin_unlock_irqrestore(lock, flags) ((void)(lock), (void)(flags))
#define net_ratelimit() true
#define netdev_err(...) ((void)(errors++))
#define netdev_warn_once(...) ((void)0)
#define rtnl_lock() ((void)0)
#define rtnl_unlock() ((void)0)

enum { pci_channel_io_normal = 1, pci_channel_io_frozen, pci_channel_io_perm_failure };
enum { MDIO_STAT2 = 8, MDIO_MMD_VEND2 = 31, WAKE_PHY = 1, SYSTEM_POWER_OFF = 3,
       PCIE_LINK_STATE_L0S = 1, PCIE_LINK_STATE_L1 = 4 };

struct device { int unused; };
struct clk { int enabled; };
struct work_struct { int disabled; };
struct phy_device { int unused; };
struct phylink { int unused; };
struct napi_struct { bool enabled, deleted; };
struct pci_dev { struct device dev; int error_state; };
struct net_device { void *priv; bool present, running, registered; u8 dev_addr[6], perm_addr[6]; };
struct rtl8169_counters { int unused; };
struct rtl8169_rx_ring { int filled; };
struct rtl8169_tx_ring { void *tx_desc_array; };
struct mii_bus { void *priv; };
struct ethtool_regs { int unused; };
struct rtl8169_private;

static struct pci_dev pdev;
static struct net_device ndev;
static struct phylink phylink;
static struct phy_device phydev;
static struct clk clk;
static u8 regs[0x2000];
static bool absent;			/* not marked, but it doesn't answer */
static bool stuck;			/* it answers, but never ends what it was told to do */
static unsigned int mark_at;
static unsigned int accesses, polled_us, errors, irqs, bus_resets;
static int system_state;

static bool pci_dev_is_disconnected(const struct pci_dev *p)
{
	/* Another CPU can set the mark at any moment: here before the question number @mark_at. */
	if (mark_at && !--mark_at)
		pdev.error_state = pci_channel_io_perm_failure;
	return p->error_state == pci_channel_io_perm_failure;
}
static bool pci_channel_offline(const struct pci_dev *p)
{
	return p->error_state != pci_channel_io_normal;
}
static bool pci_device_is_present(struct pci_dev *p)
{
	return !pci_dev_is_disconnected(p) && !absent;
}

static void access_register(void)
{
	accesses++;
	assert(pdev.error_state != pci_channel_io_perm_failure);
}
static u32 mmio_read(const volatile void *addr, unsigned int size)
{
	u32 val = 0;

	access_register();
	if (absent)
		return ~0U >> (32 - 8 * size);
	memcpy(&val, (const void *)addr, size);
	return val;
}
static void chip_reacts(void);
static void mmio_write(u32 val, volatile void *addr, unsigned int size)
{
	access_register();
	if (absent)
		return;
	memcpy((void *)addr, &val, size);
	if (!stuck)
		chip_reacts();
}
#define readb(a) ((u8)mmio_read(a, 1))
#define readw(a) ((u16)mmio_read(a, 2))
#define readl(a) mmio_read(a, 4)
#define writeb(v, a) mmio_write(v, a, 1)
#define writew(v, a) mmio_write(v, a, 2)
#define writel(v, a) mmio_write(v, a, 4)
static void memcpy_fromio(void *to, const volatile void *from, size_t size)
{
	u32 val = mmio_read(from, size);

	memcpy(to, &val, size);
}
static void fsleep(unsigned long us) { polled_us += us; }

static void napi_enable(struct napi_struct *n) { assert(!n->enabled); n->enabled = true; }
static void napi_disable(struct napi_struct *n)
{
	assert(n->enabled);	/* else it never returns */
	n->enabled = false;
}
static void synchronize_net(void) { }
static void disable_work_sync(struct work_struct *w) { w->disabled++; }
static void enable_work(struct work_struct *w) { assert(w->disabled > 0); w->disabled--; }

static void *netdev_priv(struct net_device *d) { return d->priv; }
static bool netif_running(const struct net_device *d) { return d->running; }
static void netif_device_detach(struct net_device *d) { d->present = false; }
static void netif_device_attach(struct net_device *d) { d->present = true; }
static void netif_tx_stop_all_queues(struct net_device *d) { (void)d; }
static void netif_tx_wake_all_queues(struct net_device *d) { (void)d; }
static void netif_tx_start_all_queues(struct net_device *d) { (void)d; }

static struct rtl8169_private *dev_get_drvdata(struct device *d) { (void)d; return ndev.priv; }
static struct rtl8169_private *pci_get_drvdata(struct pci_dev *p) { (void)p; return ndev.priv; }
static bool device_may_wakeup(struct device *d) { (void)d; return false; }
static int clk_prepare_enable(struct clk *c) { c->enabled++; return 0; }
static void clk_disable_unprepare(struct clk *c) { assert(c->enabled > 0); c->enabled--; }

/* Runtime PM: a resume that fails leaves the device suspended, and the next one tries again. */
static struct { bool suspended; int users, disabled; } rpm;
static int rtl8169_runtime_resume(struct device *d);
static int pm_runtime_resume(struct device *d)
{
	int ret = 0;

	assert(!rpm.disabled);
	if (rpm.suspended) {
		ret = rtl8169_runtime_resume(d);
		rpm.suspended = ret;
	}
	return ret;
}
static int pm_runtime_get_sync(struct device *d) { rpm.users++; return pm_runtime_resume(d); }
static int pm_runtime_resume_and_get(struct device *d)
{
	int ret = pm_runtime_get_sync(d);

	rpm.users -= ret < 0;
	return ret;
}
static void pm_runtime_put_sync(struct device *d) { (void)d; assert(rpm.users-- > 0); }
static void pm_runtime_get_noresume(struct device *d) { (void)d; rpm.users++; }
static void pm_runtime_disable(struct device *d) { (void)d; rpm.disabled++; }
static void pm_runtime_set_active(struct device *d) { (void)d; assert(rpm.disabled); rpm.suspended = false; }
static void pm_runtime_enable(struct device *d) { (void)d; assert(rpm.disabled-- > 0); }

static bool pci_dev_run_wake(struct pci_dev *p) { (void)p; return false; }
static void pci_set_master(struct pci_dev *p) { (void)p; }
static void pci_clear_master(struct pci_dev *p) { (void)p; }
static int pci_prepare_to_sleep(struct pci_dev *p) { (void)p; return 0; }
static int pci_disable_link_state(struct pci_dev *p, int s) { (void)p; (void)s; return 0; }
static int pci_reset_bus(struct pci_dev *p) { (void)p; bus_resets++; return -ENOTTY; }
static u16 get_unaligned_le16(const u8 *p) { return p[0] | p[1] << 8; }
static u32 get_unaligned_le32(const u8 *p) { return get_unaligned_le16(p) | (u32)get_unaligned_le16(p + 2) << 16; }
static bool test_and_clear_bit(int bit, unsigned long *p)
{
	bool was = *p & BIT(bit);

	*p &= ~(unsigned long)BIT(bit);
	return was;
}
"""

DRIVER = r"""
struct rtl8169_private {
	void __iomem *mmio_addr;
	struct pci_dev *pci_dev;
	struct net_device *dev;
	struct phy_device *phydev;
	enum mac_version mac_version;
	enum rtl_dash_type dash_type;
	enum rtl_sfp_mode sfp_mode;
	bool up;
	struct rtl8169_tx_ring *tx_ring;
	unsigned int num_tx_rings;
	struct napi_struct *rtl8169_napi;
	struct rtl8169_rx_ring *rx_ring;
	unsigned int num_rx_rings, irq_nvecs;
	u32 saved_wolopts;
	struct clk *clk;
	struct {
		DECLARE_BITMAP(flags, RTL_FLAG_MAX);
		struct work_struct work;
	} wk;
	raw_spinlock_t mac_ocp_lock;
	unsigned int dash_enabled;
	dma_addr_t counters_phys_addr;
	struct rtl8169_counters *counters;
	void *leds;
	struct phylink *phylink;
};

static struct device *tp_to_dev(struct rtl8169_private *tp) { return &tp->pci_dev->dev; }

/* A reset and a counter dump end at once, a PHY access is answered. */
static void chip_reacts(void)
{
	u32 phy, cnt;

	regs[ChipCmd] &= ~CmdReset;
	memcpy(&phy, regs + GPHY_OCP, 4);
	phy = phy & OCPAR_FLAG ? phy & ~OCPAR_FLAG : phy | OCPAR_FLAG;
	memcpy(regs + GPHY_OCP, &phy, 4);
	memcpy(&cnt, regs + CounterAddrLow, 4);
	cnt &= ~(CounterReset | CounterDump);
	memcpy(regs + CounterAddrLow, &cnt, 4);
}

/* Chip families this test doesn't run, and steps that only touch memory. */
static void rtl_rar_exgmac_set(struct rtl8169_private *tp, const u8 *a) { (void)tp; (void)a; }
static void rtl_sfp_reset(struct rtl8169_private *tp) { (void)tp; }
static void rtl8168_driver_start(struct rtl8169_private *tp) { (void)tp; }
static void rtl8168_driver_stop(struct rtl8169_private *tp) { (void)tp; }
static bool rtl_is_8116af(struct rtl8169_private *tp) { (void)tp; return false; }
static void rtl_lowpower_hidden_functions(struct pci_dev *p) { (void)p; }
static bool rtl8127_outer_ctag(struct rtl8169_private *tp) { (void)tp; return false; }
static void rtl_request_firmware(struct rtl8169_private *tp) { (void)tp; }
static void rtl_release_firmware(struct rtl8169_private *tp) { (void)tp; }
static int r8169_phy_connect(struct rtl8169_private *tp) { (void)tp; return 0; }
static void rtl8169_init_counter_offsets(struct rtl8169_private *tp) { (void)tp; }
static void r8169_remove_leds(void *leds) { (void)leds; }
static void rtl8169_rx_clear(struct rtl8169_private *tp, struct rtl8169_rx_ring *r)
{
	assert(!tp->rtl8169_napi[0].enabled);
	r->filled = 0;
}
static int rtl8169_init_ring(struct rtl8169_private *tp) { tp->rx_ring[0].filled = 1; return 0; }
static int rtl8169_request_irq(struct rtl8169_private *tp) { (void)tp; irqs++; return 0; }
static void rtl8169_free_irq(struct rtl8169_private *tp) { (void)tp; assert(irqs == 1); irqs = 0; }
static int rtl8169_alloc_desc(struct rtl8169_private *tp)
{
	tp->tx_ring[0].tx_desc_array = malloc(1);
	return 0;
}
static void rtl8169_free_desc(struct rtl8169_private *tp)
{
	free(tp->tx_ring[0].tx_desc_array);
	tp->tx_ring[0].tx_desc_array = NULL;
}
static void r8169_free_napi(struct rtl8169_private *tp)
{
	assert(!tp->rtl8169_napi[0].enabled);
	tp->rtl8169_napi[0].deleted = true;
}
static void phylink_start(struct phylink *pl) { (void)pl; }
static void phylink_disconnect_phy(struct phylink *pl) { (void)pl; }
static void phylink_destroy(struct phylink *pl) { (void)pl; }
#define kfree(p) ((void)(p))
"""

MODEL = r"""
static void rtl_init_rxcfg(struct rtl8169_private *tp) { RTL_W32(tp, RxConfig, RX_DMA_BURST); }
static void __rtl8169_set_wol(struct rtl8169_private *tp, u32 opts) { RTL_W8(tp, Config3, opts); }
static void rtl_disable_exit_l1(struct rtl8169_private *tp)
{
	r8168_mac_ocp_modify(tp, 0xc0ac, 0x1f80, 0);
}
static void rtl_prepare_power_down(struct rtl8169_private *tp) { (void)tp; }
static void rtl8169_cleanup(struct rtl8169_private *tp)
{
	rtl8169_napi_disable(tp);
	synchronize_net();
	rtl8169_irq_mask_and_ack(tp);
	rtl_rx_close(tp);
	rtl_hw_reset(tp);
}
static void rtl8169_init_phy(struct rtl8169_private *tp) { r8168_phy_ocp_write(tp, 0xa400, 0x1000); }
static void rtl_reset_work(struct rtl8169_private *tp)
{
	rtl8169_cleanup(tp);
	rtl8169_napi_enable(tp);
	RTL_W8(tp, ChipCmd, CmdTxEnb | CmdRxEnb);
}

/* phylib suspends the PHY, and the MAC is told to leave the low power idle state. */
static int phy_read_result;
static void phylink_stop(struct phylink *pl)
{
	struct mii_bus bus = { ndev.priv };

	(void)pl;
	phy_read_result = r8169_mdio_read_reg_c45(&bus, 0, MDIO_MMD_VEND2, 0xa400);
	r8169_mdio_write_reg_c45(&bus, 0, MDIO_MMD_VEND2, 0xa400, 0x0800);
	r8168_mac_ocp_modify(ndev.priv, 0xe040, 0x0003, 0);
}
static int rtl8169_close(struct net_device *dev);
static void unregister_netdev(struct net_device *d)
{
	if (d->running) {
		d->running = false;
		rtl8169_close(d);
	}
	d->registered = false;
}
"""

MAIN = r"""
static struct napi_struct napi[1];
static struct rtl8169_tx_ring tx_ring[1];
static struct rtl8169_rx_ring rx_ring[1];
static struct rtl8169_counters counters;
static struct rtl8169_private priv;

/* What the network core does once it has found the netdev attached */
static int ifup(void)
{
	int ret;

	ndev.running = true;
	ret = rtl_open(&ndev);
	ndev.running = !ret;
	return ret;
}
static void ifdown(void) { ndev.running = false; rtl8169_close(&ndev); }

static void runtime_suspend(void)
{
	assert(!rpm.users && !rpm.suspended && !rtl8169_runtime_suspend(&pdev.dev));
	rpm.suspended = true;
}
/* For a system sleep the PCI core resumes a device first that is suspended at run time. */
static void system_suspend(void)
{
	pm_runtime_resume(&pdev.dev);
	assert(!rtl8169_suspend(&pdev.dev));
}
static int system_resume(void)
{
	int ret = rtl8169_resume(&pdev.dev);

	assert(!rpm.disabled);
	return ret;
}

static void probe(bool open)
{
	memset(regs, 0, sizeof(regs));
	memset(&priv, 0, sizeof(priv));
	memset(napi, 0, sizeof(napi));
	pdev.error_state = pci_channel_io_normal;
	absent = stuck = false;
	mark_at = 0;
	memset(&rpm, 0, sizeof(rpm));
	clk.enabled = 1;
	irqs = errors = bus_resets = 0;
	ndev = (struct net_device){ .priv = &priv, .present = true, .registered = true };
	priv = (struct rtl8169_private){
		.mmio_addr = regs, .pci_dev = &pdev, .dev = &ndev, .phydev = &phydev,
		.mac_version = RTL_GIGA_MAC_VER_63, .tx_ring = tx_ring, .num_tx_rings = 1,
		.rtl8169_napi = napi, .rx_ring = rx_ring, .num_rx_rings = 1, .irq_nvecs = 1,
		.clk = &clk, .counters = &counters, .phylink = &phylink,
	};
	priv.wk.work.disabled = 1;
	free(tx_ring[0].tx_desc_array);
	tx_ring[0].tx_desc_array = NULL;
	if (open)
		assert(!ifup());
}
/*
 * What user space reads at any time: the statistics, and the PHY's temperature. ethtool's register
 * dump needs an attached netdev.
 */
static int user_space_looks(void)
{
	struct mii_bus bus = { &priv };
	u32 dump[R8169_REGS_SIZE / 4];

	if (ndev.present)
		rtl8169_get_regs(&ndev, NULL, dump);
	rtl8169_update_counters(&priv);
	return r8169_mdio_read_reg_c45(&bus, 0, MDIO_MMD_VEND2, 0xbd84);
}
static void expect_up(void)
{
	assert(ndev.present && napi[0].enabled && !priv.wk.work.disabled);
	assert(regs[ChipCmd] == (CmdTxEnb | CmdRxEnb));
}
static void expect_down(void)
{
	assert(!ndev.present && !napi[0].enabled && priv.wk.work.disabled == 1 && clk.enabled == 1);
}

/* Each accessor reaches the right bytes, and none of a chip that is gone. */
static void accessors(void)
{
	static const u8 wanted[8] = { 0x11, 0, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
	struct rtl8169_private *tp = &priv;

	probe(false);
	RTL_W8(tp, 0x20, 0x11);
	RTL_W16(tp, 0x22, 0x3322);
	RTL_W32(tp, 0x24, 0x77665544);
	assert(!memcmp(regs + 0x20, wanted, sizeof(wanted)));
	assert(RTL_R8(tp, 0x22) == 0x22 && RTL_R16(tp, 0x22) == 0x3322);
	assert(RTL_R32(tp, 0x24) == 0x77665544);

	pdev.error_state = pci_channel_io_perm_failure;
	RTL_W8(tp, 0x20, 0);
	RTL_W16(tp, 0x22, 0);
	RTL_W32(tp, 0x24, 0);
	assert(RTL_R8(tp, 0x20) == U8_MAX && RTL_R16(tp, 0x22) == U16_MAX);
	assert(RTL_R32(tp, 0x24) == U32_MAX);
	assert(!memcmp(regs + 0x20, wanted, sizeof(wanted)));
}

/* The chip is there: a sleep and an ifdown do what they always did. */
static void ordinary_sleep(void)
{
	probe(true);
	expect_up();
	for (int at_run_time = 0; at_run_time < 2; at_run_time++) {
		if (at_run_time)
			runtime_suspend();
		system_suspend();
		assert(!ndev.present && !napi[0].enabled && !regs[ChipCmd] && !clk.enabled);
		assert(!system_resume() && !rpm.suspended);
		expect_up();
	}
	ifdown();
	assert(!irqs && !napi[0].enabled && !tx_ring[0].tx_desc_array);
	system_suspend();
	assert(!system_resume());
	assert(ndev.present && !napi[0].enabled && priv.wk.work.disabled == 1);
}

/* Its link didn't come back. Whatever follows must leave the chip alone, and end. */
static void gone_after_a_sleep(bool open, bool marked)
{
	probe(open);
	system_suspend();
	if (marked)
		pdev.error_state = pci_channel_io_perm_failure;
	else
		absent = true;
	accesses = polled_us = 0;
	assert(system_resume() == -ENODEV);
	assert(!accesses);
	expect_down();
	user_space_looks();
	expect_down();
	system_suspend();			/* the next sleep */
	assert(system_resume() == -ENODEV);
	expect_down();
	runtime_suspend();			/* and one that suspends it at run time first */
	accesses = 0;
	assert(pm_runtime_resume(&pdev.dev) == -ENODEV);
	assert(!accesses);
	expect_down();
	system_suspend();
	assert(system_resume() == -ENODEV);
	expect_down();
}

static void gone_then_ifdown(bool marked)
{
	gone_after_a_sleep(true, marked);
	ifdown();
	assert(!irqs && !rx_ring[0].filled && !tx_ring[0].tx_desc_array);
	assert(!marked || (phy_read_result < 0 && !polled_us && !errors));
	system_suspend();
	assert(system_resume() == -ENODEV);
	expect_down();
	rtl_remove_one(&pdev);
	assert(!ndev.registered && napi[0].deleted);
}

static void gone_then_shutdown(bool open)
{
	gone_after_a_sleep(open, true);
	system_state = SYSTEM_POWER_OFF;
	rtl_shutdown(&pdev);
	system_state = 0;
	expect_down();
	assert(!polled_us && !errors);
}

static void gone_then_removed(bool open)
{
	gone_after_a_sleep(open, true);
	rtl_remove_one(&pdev);
	assert(!ndev.registered && napi[0].deleted && !irqs);
	assert(!polled_us && !errors);
}

/* A chip that was only away for one sleep works again after the next one. */
static void back_after_the_next_sleep(bool closed_meanwhile)
{
	gone_after_a_sleep(true, false);
	if (closed_meanwhile)
		ifdown();
	absent = false;
	system_suspend();
	assert(!system_resume());
	if (closed_meanwhile) {
		assert(ndev.present && !napi[0].enabled && priv.wk.work.disabled == 1);
		return;
	}
	expect_up();
	assert(user_space_looks() >= 0);
	ifdown();
	assert(!irqs && !napi[0].enabled);
}

/* The hotplug driver finds the slot empty at the wake and removes the function before its resume. */
static void removed_while_suspended(bool open)
{
	probe(open);
	system_suspend();
	pdev.error_state = pci_channel_io_perm_failure;
	polled_us = 0;
	rtl_remove_one(&pdev);
	assert(!ndev.registered && napi[0].deleted && !irqs && !rx_ring[0].filled);
	assert(!polled_us && !errors);
}

/* Unplugged while it runs: it is brought down once, without a register and without a wait. */
static void unplugged(void)
{
	probe(true);
	pdev.error_state = pci_channel_io_perm_failure;
	polled_us = 0;
	assert(user_space_looks() < 0);
	rtl_remove_one(&pdev);
	assert(!ndev.registered && napi[0].deleted && !napi[0].enabled && !irqs);
	assert(!polled_us && !errors);
}

/* Without an error handler a function stays "frozen" after a PCIe error. Its chip may work on. */
static void frozen(void)
{
	probe(true);
	pdev.error_state = pci_channel_io_frozen;
	accesses = 0;
	assert(user_space_looks() >= 0 && accesses);
	system_suspend();
	assert(!system_resume());
	expect_up();
}

/* The Tx timeout's work detaches a chip that a bus reset can't revive. It was never down. */
static void detached_by_a_timeout(void)
{
	probe(true);
	absent = true;
	priv.wk.flags[0] = BIT(RTL_FLAG_TASK_TX_TIMEOUT);
	rtl_task(&priv.wk.work);
	assert(bus_resets == 1 && !ndev.present && napi[0].enabled);
	ifdown();
	assert(!napi[0].enabled && !irqs && priv.wk.work.disabled == 1);
}

/*
 * Nobody uses the chip, and it is suspended at run time and lost after an open has just found the
 * netdev attached. If the open set it up nevertheless, the next good resume would do so once more.
 */
static void gone_while_opening(bool marked)
{
	probe(false);
	runtime_suspend();
	absent = !marked;
	pdev.error_state = marked ? pci_channel_io_perm_failure : pci_channel_io_normal;
	accesses = 0;
	assert(ifup() == -ENODEV);
	assert(!accesses && !irqs && !tx_ring[0].tx_desc_array && !rpm.users);
	expect_down();
	if (marked)
		return;
	absent = false;				/* it is back when it is wanted again */
	assert(!ifup());
	expect_up();
	ifdown();
	assert(!irqs && !napi[0].enabled && !rpm.users);
}

/*
 * It is suspended at run time and missing when a system sleep begins, and back at the wake. Runtime PM
 * has to know that it is up then: its next user, ethtool for example, must not bring it up once more.
 */
static void back_from_a_sleep_at_run_time(bool open)
{
	probe(open);
	runtime_suspend();
	absent = true;
	system_suspend();
	assert(system_resume() == -ENODEV && rpm.suspended);
	expect_down();
	system_suspend();
	absent = false;
	assert(!system_resume() && ndev.present);
	assert(!pm_runtime_get_sync(&pdev.dev));
	pm_runtime_put_sync(&pdev.dev);
	assert(!rpm.suspended && napi[0].enabled == open);
	if (open)
		ifdown();
	assert(!ifup());
	expect_up();
}

/*
 * The chip is marked while the driver waits for it, before each of the first 20 questions. That ends
 * the wait, and the all ones that are read from then on are not taken for an answer.
 */
static void marked_while_waiting(void)
{
	struct mii_bus bus = { &priv };

	for (unsigned int n = 1; n <= 20; n++) {
		probe(false);			/* for a bit to be set, at most 10 x 25 us */
		stuck = true;
		mark_at = n;
		polled_us = 0;
		assert(r8169_mdio_read_reg_c45(&bus, 0, MDIO_MMD_VEND2, 0xa400) < 0);
		assert(!errors && polled_us <= 25 * n / 2);

		probe(false);			/* for a bit to be cleared, at most 100 x 100 us */
		stuck = true;
		mark_at = n;
		polled_us = 0;
		rtl_hw_reset(&priv);
		assert(!errors && polled_us <= 100 * n / 2);
	}
}

int main(void)
{
	accessors();
	ordinary_sleep();
	for (int marked = 1; marked >= 0; marked--) {
		gone_after_a_sleep(false, marked);
		gone_then_ifdown(marked);
	}
	for (int open = 0; open < 2; open++) {
		gone_then_shutdown(open);
		gone_then_removed(open);
		removed_while_suspended(open);
	}
	gone_while_opening(true);
	gone_while_opening(false);
	back_from_a_sleep_at_run_time(true);
	back_from_a_sleep_at_run_time(false);
	marked_while_waiting();
	back_after_the_next_sleep(false);
	back_after_the_next_sleep(true);
	unplugged();
	frozen();
	detached_by_a_timeout();
	puts("r8169 with a chip that is gone: PASS");
	return 0;
}
"""

ASK = r'\t\tif \(rtl_chip_is_gone\(tp\)\)\n\t\t\treturn false;\n'
LOOK = r'\tif \(!pci_device_is_present\(tp->pci_dev\)\)\n\t\treturn -ENODEV;\n\n'
MUTATIONS = {
    'dump-unchecked': (r'\tif \(rtl_chip_is_gone\(tp\)\)\n\t\treturn;\n', ''),
    'poll-a-gone-chip': (ASK, ''),
    'poll-asks-only-once': (r'(\tfor \(i = 0; i < n; i\+\+\) \{\n\t\tbool met = .*\n\n.*\n)' + ASK,
                            r'\tif (rtl_chip_is_gone(tp))\n\t\treturn false;\n\1'),
    'poll-asks-before-it-looks': (r'(\t\tbool met) = (c->check\(tp\) == high;\n)(\n.*\n)' + ASK,
                                  r'\1;\n\3\t\tif (rtl_chip_is_gone(tp))\n\t\t\treturn false;\n\t\tmet = \2'),
    'open-without-looking': (r'\tretval = pm_runtime_resume_and_get\(&pdev->dev\);\n\tif \(retval < 0\)\n\t\treturn retval;\n',
                             r'\tpm_runtime_get_sync(&pdev->dev);\n'),
    'any-pci-error-is-gone': (r'pci_dev_is_disconnected\(tp->pci_dev\)', 'pci_channel_offline(tp->pci_dev)'),
    'resume-without-looking': (LOOK + r'(\t/\* A chip that was)', r'\1'),
    'resume-looks-too-late': ('(' + LOOK + r')((?:.+\n)+\n\t/\* Some chip versions.*\n\trtl_init_rxcfg\(tp\);\n\n)', r'\2\1'),
    'resume-looks-at-the-mark-only': (r'!pci_device_is_present(\(tp->pci_dev\)\)\n\t\treturn -ENODEV;\n\n\t/\* A chip that was)',
                                      r'pci_dev_is_disconnected\1'),
    'resume-untold-to-runtime-pm': (r'\tpm_runtime_disable\(device\);\n\tpm_runtime_set_active\(device\);\n'
                                    r'\tpm_runtime_enable\(device\);\n', ''),
    'runtime-resume-without-looking': (LOOK + r'(\trtl8169_net_resume)', r'\1'),
    'runtime-resume-looks-at-the-mark-only': (r'!pci_device_is_present(\(tp->pci_dev\)\)\n\t\treturn -ENODEV;\n\n\trtl)',
                                              r'pci_dev_is_disconnected\1'),
    'down-twice': (r'\tif \(!tp->up\)\n\t\treturn;\n', ''),
    'down-by-presence': (r'\tif \(!tp->up\)\n', '\tif (!tp->dev->present)\n'),
    'down-not-noted': (r'\ttp->up = false;\n', ''),
    'up-not-noted': (r'\ttp->up = true;\n', ''),
}
for size, io in ((8, 'b'), (16, 'w'), (32, 'l')):
    MUTATIONS[f'read{size}-unchecked'] = (rf'rtl_chip_is_gone\(tp\) \? U{size}_MAX : ', '')
    MUTATIONS[f'write{size}-unchecked'] = (rf'\tif \(!rtl_chip_is_gone\(tp\)\)\n(\t\twrite{io}\()', r'\1')


def block(source, start):
    """The text from start to the brace that closes the first one after it."""
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def functions(source, names):
    """The code of each function, or nothing for one that this version of the driver doesn't have."""
    for name in names:
        match = re.search(r'^DECLARE_RTL_COND\(' + name + r'\)\n\{|'
                          r'^static (?:inline )?(?:void|bool|int|u8|u16|u32) ' + name + r'\([^;{]*\)\n\{', source, re.M)
        if match:
            yield block(source, match.start()) + '\n'


def part(source, start, stop):
    first = source.index(start)
    return source[first:source.index(stop, first)]


def build(source, header):
    head = source[:source.index('struct rtl8169_private {')]
    constants = ''.join(re.findall(r'^#define (?:.*\\\n)*.*\n', head, re.M))
    enums = ''.join(block(text, m.start()) + ';\n' for text in (header, head)
                    for m in re.finditer(r'^enum \w+ \{', text, re.M))
    polls = part(source, 'struct rtl_cond {', '#define DECLARE_RTL_COND')
    cond = re.search(r'^#define DECLARE_RTL_COND(?:.*\\\n)*.*\n', source, re.M).group()
    # The model stands between the code that it uses and the code that uses it.
    return ''.join([PRELUDE, constants, enums, DRIVER, *functions(source, ACCESSORS), polls, cond,
                    *functions(source, REGISTERS), MODEL, *functions(source, STATES), MAIN])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path)
    parser.add_argument('--source', type=Path, default=REALTEK / 'r8169_main.c',
                        help='another r8169_main.c, such as the one before a change')
    parser.add_argument('--mutation', choices=MUTATIONS)
    args = parser.parse_args()
    source = args.source.read_text()
    if args.mutation:
        source, count = re.subn(*MUTATIONS[args.mutation], source)
        if count != 1:
            raise SystemExit(f'{args.mutation}: {count} places instead of 1')
    with tempfile.TemporaryDirectory() as tmp:
        out = args.out or Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        (out / 'test.c').write_text(build(source, (REALTEK / 'r8169.h').read_text()))
        subprocess.run(['cc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
                        '-fsanitize=undefined,address', str(out / 'test.c'), '-o', str(out / 'test')], check=True)
        result = subprocess.run([str(out / 'test')], capture_output=True, text=True)
    print(result.stdout + result.stderr, end='')
    if result.returncode:
        raise SystemExit(f'Assertion or abort in the built control: {result.returncode}')


if __name__ == '__main__':
    main()
