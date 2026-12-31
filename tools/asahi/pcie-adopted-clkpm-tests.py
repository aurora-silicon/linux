#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Exercise adopted-link Clock PM and ASPM policy using the production C helpers."""
from pathlib import Path
import re, resource, subprocess, sys, tempfile

# python3 -I, as run-host-tests.py runs it, leaves this directory off sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from pcie_apple_source import pcie_source  # noqa: E402

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
root = Path(__file__).resolve().parents[2]
src = pcie_source()

def function(name):
    start = re.search(r'^static (?:void|int|bool) ' + name + r'\(', src, re.M).start()
    end = src.index('{', start) + 1
    depth = 1
    while depth:
        depth += (src[end] == '{') - (src[end] == '}')
        end += 1
    return src[start:end]

production = '\n'.join(function(n) for n in [
    'apple_pcie_is_t6050_n1_control',
    'apple_pcie_adopted_no_clkpm',
    'apple_pcie_adopted_configure_aspm',
    'apple_pcie_host_init',
])

fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
typedef uint32_t u32;
typedef uint16_t u16;
#define PCI_VENDOR_ID_APPLE 0x106b
#define PCI_EXP_LNKCAP 12
#define PCI_EXP_LNKCAP_CLKPM (1U << 18)
#define PCIE_LINK_STATE_L0S (1U << 0)
#define PCIE_LINK_STATE_L1 (1U << 1)
#define PCIE_LINK_STATE_CLKPM (1U << 2)
#define PCIE_LINK_STATE_L1_1 (1U << 3)
#define PCIE_LINK_STATE_L1_2 (1U << 4)
#define PCIE_LINK_STATE_L1_1_PCIPM (1U << 5)
#define PCIE_LINK_STATE_L1_2_PCIPM (1U << 6)
#define APPLE_PCIE_T6050_ASPM_L1_STATES \
	(PCIE_LINK_STATE_L1 | PCIE_LINK_STATE_L1_1 | PCIE_LINK_STATE_L1_2 | \
	 PCIE_LINK_STATE_L1_1_PCIPM | PCIE_LINK_STATE_L1_2_PCIPM)
#define PCI_DEVFN(slot, func) ((((slot) & 0x1f) << 3) | ((func) & 0x07))
struct list_head { struct list_head *next, *prev; };
#define list_for_each_entry(pos, head, member) \
	for (pos = (typeof(pos))((char *)(head)->next - offsetof(typeof(*pos), member)); \
	     &pos->member != (head); \
	     pos = (typeof(pos))((char *)pos->member.next - offsetof(typeof(*pos), member)))
struct pci_dev;
struct pci_bus { bool root; struct pci_dev *slot_dev; };
struct pci_dev { struct pci_bus *bus; struct pci_bus *subordinate; bool pcie; u16 vendor; u16 device; };
struct platform_device { int unused; };
struct hw_info { bool adopt_link; bool tunneled; bool s2r_keep_l1_2; };
struct apple_pcie_port { struct list_head entry; int idx; bool supports_clkreq; };
struct apple_pcie { struct hw_info *hw; struct list_head ports; int lock; };
struct pci_host_bridge { struct pci_bus *bus; struct apple_pcie *priv; bool no_reassign_bus; bool mps_performance; };
static int reads, disables, enables, sleep_disables, cg_enables, locks, warnings, infos, walks, ltr_calls, save_rp_caps_calls;
static int common_ret, disable_ret, read_ret, last_enable_mask, last_sleep_mask;
static u32 cap;
static int apple_pcie_cfg_ecam_ops;
static void mutex_lock(int *m) { assert(!*m); *m = 1; }
static void mutex_unlock(int *m) { assert(*m); *m = 0; }
static int apple_pcie_configure_default_ltr(struct pci_dev *p, void *data) { ltr_calls++; return 0; }
static int apple_pcie_s2r_save_rp_caps(struct pci_dev *p, void *data) { save_rp_caps_calls++; return 0; }
static void apple_pcie_t6050_enable_cg(struct apple_pcie_port *port) { cg_enables++; }
static bool pci_is_root_bus(struct pci_bus *b) { return b->root; }
static bool pci_is_pcie(struct pci_dev *p) { return p->pcie; }
static int pcie_capability_read_dword(struct pci_dev *p, int reg, u32 *v)
{ assert(reg == PCI_EXP_LNKCAP); reads++; *v = cap; return read_ret; }
static int pci_disable_link_state(struct pci_dev *p, int mask)
{ assert(mask == PCIE_LINK_STATE_CLKPM); disables++; return disable_ret; }
static int pci_disable_link_state_locked(struct pci_dev *p, int mask)
{ locks++; return pci_disable_link_state(p, mask); }
static int pci_enable_link_state(struct pci_dev *p, int mask)
{ enables++; last_enable_mask = mask; return 0; }
static int pcie_aspm_sleep_disable(struct pci_dev *p, int mask)
{ sleep_disables++; last_sleep_mask = mask; return 0; }
static struct pci_dev *pci_get_slot(struct pci_bus *b, unsigned int devfn)
{ return b ? b->slot_dev : NULL; }
static void pci_dev_put(struct pci_dev *p) {}
#define pci_warn(...) (warnings++)
#define pci_info(...) (infos++)
static struct apple_pcie *pci_host_bridge_priv(struct pci_host_bridge *b) { return b->priv; }
static int pci_host_common_init(struct platform_device *p, struct pci_host_bridge *b, void *ops)
{ assert(ops == &apple_pcie_cfg_ecam_ops); return common_ret; }
static void pci_walk_bus(struct pci_bus *b, int (*fn)(struct pci_dev *, void *), void *data)
{ struct pci_dev p = { .bus = b, .pcie = true }; walks++; assert(fn(&p, data) == 0); }
/*PRODUCTION*/
static void reset(void)
{
	reads = disables = enables = sleep_disables = cg_enables = locks = warnings = infos = walks = ltr_calls = save_rp_caps_calls = 0;
	common_ret = disable_ret = read_ret = last_enable_mask = last_sleep_mask = 0;
	cap = PCI_EXP_LNKCAP_CLKPM;
}
int main(void)
{
	struct pci_bus sub = { .root = false };
	struct pci_dev ep = { .bus = &sub, .pcie = true, .vendor = 0x17a0, .device = 0x9755 };
	struct pci_dev rp = { .subordinate = &sub, .pcie = true };
	struct pci_bus root_bus = { .root = true, .slot_dev = &rp };
	sub.slot_dev = &ep;

	/* apple_pcie_adopted_no_clkpm unit cases */
	reset(); sub.root = true; apple_pcie_adopted_no_clkpm(&ep, false); assert(!reads && !disables); sub.root = false;
	reset(); ep.pcie = false; apple_pcie_adopted_no_clkpm(&ep, false); assert(!reads && !disables); ep.pcie = true;
	reset(); read_ret = -EIO; apple_pcie_adopted_no_clkpm(&ep, false); assert(reads == 1 && !disables);
	reset(); cap = 0; apple_pcie_adopted_no_clkpm(&ep, false); assert(reads == 1 && !disables);
	for (int log = 0; log < 2; log++) {
		reset(); apple_pcie_adopted_no_clkpm(&ep, log); assert(disables == 1 && !locks && infos == log && !warnings);
		reset(); disable_ret = -EINVAL; apple_pcie_adopted_no_clkpm(&ep, log); assert(disables == 1 && !locks && !infos && !warnings);
		reset(); disable_ret = -EIO; apple_pcie_adopted_no_clkpm(&ep, log); assert(disables == 1 && !locks && !infos && warnings == 1);
	}

	/* apple_pcie_host_init + apple_pcie_adopted_configure_aspm cases */
	struct hw_info hw = { false, false, false };
	struct apple_pcie_port port = { .idx = 0, .supports_clkreq = false };
	struct apple_pcie pcie = { .hw = &hw, .lock = 0 };
	pcie.ports.next = &port.entry; pcie.ports.prev = &port.entry;
	port.entry.next = &pcie.ports; port.entry.prev = &pcie.ports;
	struct pci_host_bridge bridge = { .bus = &root_bus, .priv = &pcie };
	struct platform_device platform = { 0 };

	/* Non-adopted, non-tunneled: walks bus for default LTR */
	reset(); assert(apple_pcie_host_init(&platform, &bridge) == 0);
	assert(walks == 1 && ltr_calls == 1 && !save_rp_caps_calls && !disables && !enables && !sleep_disables && !bridge.mps_performance);

	/* Non-adopted with s2r_keep_l1_2: also snapshots root-port caps */
	reset(); hw.s2r_keep_l1_2 = true; assert(apple_pcie_host_init(&platform, &bridge) == 0);
	assert(walks == 2 && ltr_calls == 1 && save_rp_caps_calls == 1 && !disables && !enables && !sleep_disables && !bridge.mps_performance);
	hw.s2r_keep_l1_2 = false;

	/* Tunneled: sets mps_performance; neither walk nor adopted config */
	reset(); hw.tunneled = true; assert(apple_pcie_host_init(&platform, &bridge) == 0);
	assert(bridge.mps_performance && !walks && !ltr_calls && !disables && !enables);
	hw.tunneled = false; bridge.mps_performance = false;

	/* Adopted without supports-clkreq: disables Clock PM, no ASPM/CG */
	reset(); hw.adopt_link = true; port.supports_clkreq = false;
	assert(apple_pcie_host_init(&platform, &bridge) == 0);
	assert(!walks && !ltr_calls && disables == 1 && !locks && !enables && !cg_enables && !bridge.mps_performance);

	/* Adopted with supports-clkreq, non-N1 endpoint: LTR + CG + L1/L1SS/ClockPM */
	reset(); port.supports_clkreq = true; ep.vendor = 0x17a0; ep.device = 0x9755;
	assert(apple_pcie_host_init(&platform, &bridge) == 0);
	assert(ltr_calls == 1 && cg_enables == 1 && enables == 1 && !sleep_disables && !disables && !bridge.mps_performance);
	assert(last_enable_mask == (APPLE_PCIE_T6050_ASPM_L1_STATES | PCIE_LINK_STATE_CLKPM));

	/* Adopted with supports-clkreq, N1 ROM control endpoint: LTR + sleep_disable hold, no CG/enable */
	reset(); ep.vendor = PCI_VENDOR_ID_APPLE; ep.device = 0x1900;
	assert(apple_pcie_host_init(&platform, &bridge) == 0);
	assert(ltr_calls == 1 && sleep_disables == 1 && !enables && !cg_enables && !disables && !bridge.mps_performance);
	assert(last_sleep_mask == (PCIE_LINK_STATE_L0S | PCIE_LINK_STATE_L1));

	/* Host init error: nothing touched */
	reset(); common_ret = -EIO; assert(apple_pcie_host_init(&platform, &bridge) == -EIO);
	assert(!walks && !ltr_calls && !disables && !enables && !sleep_disables && !bridge.mps_performance);
	return 0;
}
'''

variants = {
    'production': production,
    'wrong-mask': production.replace('PCIE_LINK_STATE_CLKPM', '1', 2),
    'lost-host-gate': production.replace('if (pcie->hw->adopt_link)', 'if (pcie->hw->adopt_link || true)'),
    'lost-n1-hold': production.replace('if (apple_pcie_is_t6050_n1_control(ep))', 'if (false)'),
}
with tempfile.TemporaryDirectory() as td:
    d = Path(td)
    for name, body in variants.items():
        c = d / (name + '.c')
        exe = d / name
        c.write_text(fixture.replace('/*PRODUCTION*/', body))
        subprocess.run(['clang', '-std=gnu11', '-Wall', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', str(c), '-o', str(exe)], check=True)
        r = subprocess.run([str(exe)], capture_output=True)
        assert (r.returncode == 0) == (name == 'production'), (name, r.stderr.decode())
        print(name, 'PASS' if not r.returncode else 'negative control rejected', flush=True)
print('16 production cases; 3 negative controls PASS')
