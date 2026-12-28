#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Check actual DART probe gates against the built J713 device tree.

Compile the production admission expressions with the DT's real compatible
strings and provider links. MMIO and OF are substituted; firmware/DMA
execution still requires a hardware boot.
"""
from pathlib import Path
import argparse
import json
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[6]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('dtb', type=Path, help='built J713 device tree')
parser.add_argument('--kernel-root', type=Path, default=ROOT,
                    help='kernel source whose production probe is checked')
args = parser.parse_args()
DTB, ROOT = args.dtb, args.kernel_root.resolve()
source = ''.join((ROOT / 'drivers/iommu' / name).read_text()
                 for name in ('apple-dart-internal.h', 'apple-dart-core.c'))


def property(node, name, kind='s'):
    return subprocess.check_output(['fdtget', '-t', kind, str(DTB), node, name], text=True).split()


def assigned(name):
    start = source.index('\n\t' + name + ' =', source.index('static int apple_dart_probe('))
    return source[start:source.index(';', start)].split('=', 1)[1].strip()


def condition_at(marker):
    start = source.index(marker, source.index('static int apple_dart_probe('))
    start = source.rindex('if (', 0, start) + len('if (')
    depth, cursor = 1, start
    while depth:
        depth += (source[cursor] == '(') - (source[cursor] == ')')
        cursor += 1
    return source[start:cursor - 1]


radio = assigned('radio_dart')
mtp = condition_at('apple_dart_serves_t8132_mtp(')
irq = condition_at('dart->preserve_display || radio_dart')
radio_node = '/soc/iommu@490000000'
mtp_node = '/soc/iommu@394800000'
client = '/soc/mtp@394600000'
host = '/soc/pcie@1cb0000000'
assert {'apple,j713', 'apple,t8132'} <= set(property('/', 'compatible'))
assert property(mtp_node, 'compatible') == ['apple,t8110-dart']
assert 'apple,t8132-mtp' in property(client, 'compatible')
assert 'apple,t8132-pcie' in property(host, 'compatible')
for node in (client, host, mtp_node, radio_node):
    assert property(node, 'status') in (['okay'], ['ok']), node


def cells(node, name):
    return [int(x, 16) for x in property(node, name, 'x')]


# Check the real J713 links. The OF overlay KUnit test exercises the
# production lookup functions with a different bus and a disabled client.
assert cells(client, 'iommus') == [*cells(mtp_node, 'phandle'), 0]
port = host + '/pci@0,0'
assert cells(port, 'reg')[0] == 0
bus = cells(port, 'bus-range')[0]
assert cells(host, 'iommu-map-mask') == [0xffff]
assert cells(host, 'iommu-map') == [bus << 8, *cells(radio_node, 'phandle'), 1, 2]
assert cells(host, 'apple,managed-sids') == cells(radio_node, 'apple,managed-sids') == [1, 2]
assert cells(radio_node, 'interrupts')
radio_compat = ', '.join(json.dumps(s) for s in property(radio_node, 'compatible'))
mtp_compat = ', '.join(json.dumps(s) for s in property(mtp_node, 'compatible'))
code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define DART_T8110 1
struct device_node { const char **compatible; unsigned int count; };
struct device { struct device_node *of_node; };
struct hw { unsigned int type; bool gen3; };
struct dart { struct hw *hw; bool locked, supports_bypass, preserve_display; };
static bool bypassed;
static unsigned int checks;
static const struct device_node *radio_provider, *mtp_provider;
static bool apple_dart_serves_radio(const struct device_node *n) { return n == radio_provider; }
static bool apple_dart_serves_t8132_mtp(const struct device_node *n) { return n == mtp_provider; }
static bool of_device_is_compatible(const struct device_node *n,const char *s) {
    for(unsigned int i=0;i<n->count;i++) if(!strcmp(n->compatible[i],s))return true;
    return false;
}
static bool apple_dart_streams_bypassed(struct dart *dart) { (void)dart;return bypassed; }
static bool radio_gate(struct device *dev,bool tunneled) {
    return RADIO_EXPRESSION;
}
static bool mtp_gate(struct dart *dart,struct device *dev,bool tunneled) {
    return MTP_EXPRESSION;
}
static bool optional_irq(struct dart *dart,bool radio_dart) { return IRQ_EXPRESSION; }
#define CHECK(x) do { assert(x);checks++; } while(0)
int main(void) {
    const char *radio_compat[]={RADIO_COMPAT};
    const char *mtp_compat[]={MTP_COMPAT};
    struct device_node rn={radio_compat,sizeof(radio_compat)/sizeof(*radio_compat)};
    struct device_node mn={mtp_compat,sizeof(mtp_compat)/sizeof(*mtp_compat)};
    struct device radio={&rn},mtp={&mn};
    struct device_node foreign=rn;
    struct device other={&foreign};
    struct hw hw={.type=DART_T8110};
    struct dart dart={.hw=&hw,.supports_bypass=true};
    radio_provider=&rn;mtp_provider=&mn;bypassed=true;
    CHECK(radio_gate(&radio,false));
    CHECK(!radio_gate(&radio,true));
    CHECK(!radio_gate(&other,false));
    radio_provider=&mn;CHECK(!radio_gate(&mtp,false));radio_provider=&rn;
    CHECK(mtp_gate(&dart,&mtp,false));
    CHECK(!mtp_gate(&dart,&mtp,true));
    CHECK(!mtp_gate(&dart,&radio,false));
    CHECK(!mtp_gate(&dart,&other,false));
    hw.gen3=true;CHECK(!mtp_gate(&dart,&mtp,false));hw.gen3=false;
    dart.locked=true;CHECK(!mtp_gate(&dart,&mtp,false));dart.locked=false;
    dart.supports_bypass=false;CHECK(!mtp_gate(&dart,&mtp,false));dart.supports_bypass=true;
    bypassed=false;CHECK(!mtp_gate(&dart,&mtp,false));bypassed=true;
    hw.type=0;CHECK(!mtp_gate(&dart,&mtp,false));hw.type=DART_T8110;
    for(unsigned int display=0;display<2;display++)for(unsigned int radio=0;radio<2;radio++) {
        dart.preserve_display=display;
        CHECK(optional_irq(&dart,radio)==(display||radio));
    }
    printf("%u production DART admission checks passed against real J713 DT properties\n",checks);
}
'''
for name, value in {
    'RADIO_EXPRESSION': radio, 'MTP_EXPRESSION': mtp, 'IRQ_EXPRESSION': irq,
    'RADIO_COMPAT': radio_compat, 'MTP_COMPAT': mtp_compat,
}.items():
    code = code.replace(name, value)
with tempfile.TemporaryDirectory() as directory:
    src, binary = Path(directory)/'contract.c', Path(directory)/'contract'
    src.write_text(code)
    subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
