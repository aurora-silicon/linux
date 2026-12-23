#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Break a small Mac in one place at a time: start-proof-kernel.py must name that place."""

import importlib.util
from pathlib import Path
import tempfile
import unittest

import libfdt

spec = importlib.util.spec_from_file_location(
    "proof", Path(__file__).with_name("start-proof-kernel.py"))
proof = importlib.util.module_from_spec(spec)
spec.loader.exec_module(proof)

SOURCES = {
    "drivers/Makefile": "obj-y += nvme/ iommu/ bus.o\nobj-$(CONFIG_AIC) += irq.o\n",
    "drivers/bus.c": '{ .compatible = "simple-bus", },\n',
    "drivers/nvme/Makefile": "obj-$(CONFIG_NVME) += both.o\nboth-y := apple.o \\\n\tquirk.o\n"
                             "ifdef CONFIG_NEVER\nboth-y += never.o\nendif\n",
    "drivers/nvme/apple.c": '{ .compatible = "apple,nvme-ans2" },\n#include "tables.h"\n',
    "drivers/nvme/tables.h": '{ .compatible = "apple,wdt" },\n',
    "drivers/nvme/quirk.c": 'of_find_compatible_node(NULL, NULL, "apple,named-only");\n',
    "drivers/nvme/never.c": '{ .compatible = "apple,never" },\n',
    "drivers/iommu/Makefile": "obj-$(CONFIG_SART) += sart.o\nobj-y += rust.o dart-test.o\n",
    "drivers/iommu/sart.c": '{ .compatible = "apple,sart" },\n',
    "drivers/iommu/rust.rs": "mod inner;\n",
    "drivers/iommu/inner.rs": '(of::DeviceId::new(c"apple,dart"), ()),\n',
    "drivers/iommu/dart-test.c": '{ .compatible = "apple,only-in-a-test" },\n',
    "drivers/irq.c": 'IRQCHIP_DECLARE(aic, "apple,aic", init);\n',
}
CONFIG = {"CONFIG_AIC": "y", "CONFIG_NVME": "m", "CONFIG_SART": "y"}

ADT = """device-tree {
    compatible = [J1AP, Mac1,1, AppleARM]

    cpus {
        cpu0 {
            reg = 0
        }
        cpu1 {
            reg = 256
        }
    }
    arm-io {
        ranges = [Container: 
    bus_addr = 0x0000000000000000
    parent_addr = 0x0000000200000000
    size = 0x0000000100000000]

        ans {
            interrupts = [7, 9]
            reg = [Container: 
    addr = 0x0000000000400000
    size = 0x0000000000004000, Container: 
    addr = 0x0000000009000000
    size = 0x0000000000004000]
        }
        dart-ans {
            reg = [Container: 
    addr = 0x0000000005000000
    size = 0x0000000000004000]

            mapper-ans {
                reg = 3
            }
        }
    }
}
"""

SART, AIC, DART = 1, 2, 3


def u32(*values):
    return b"".join(v.to_bytes(4, "big") for v in values)


def mac(**change):
    """{path: props} of the smallest tree the storage check needs."""
    tree = {
        "": {"compatible": b"apple,j1\0apple,t0001\0", "#address-cells": u32(2),
             "#size-cells": u32(2), "interrupt-parent": u32(AIC)},
        "/cpus": {"#address-cells": u32(2), "#size-cells": u32(0)},
        "/cpus/cpu@0": {"device_type": b"cpu\0", "reg": u32(0, 0),
                        "enable-method": b"spin-table\0"},
        "/cpus/cpu@10100": {"device_type": b"cpu\0", "reg": u32(0, 0x10100),
                            "enable-method": b"spin-table\0"},
        "/soc": {"compatible": b"simple-bus\0", "ranges": b"", "#address-cells": u32(2),
                 "#size-cells": u32(2)},
        "/soc/aic": {"compatible": b"apple,aic\0", "#interrupt-cells": u32(3),
                     "phandle": u32(AIC)},
        "/soc/dart": {"compatible": b"apple,dart\0", "#iommu-cells": u32(1),
                      "phandle": u32(DART), "reg": u32(2, 0x5000000, 0, 0x4000)},
        "/soc/sart": {"compatible": b"apple,sart\0", "phandle": u32(SART)},
        "/soc/nvme": {"compatible": b"apple,nvme-ans2\0", "reg": u32(2, 0x9000000, 0, 0x4000),
                      "interrupts": u32(0, 9, 4), "apple,sart": u32(SART),
                      "iommus": u32(DART, 3)},
    }
    for path, props in change.items():
        path = path.replace("__", "/")
        for prop, value in props.items():
            tree[path][prop] = value
    return tree


def blob(tree):
    fdt = libfdt.FdtSw()
    fdt.finish_reservemap()
    children = {p: [c for c in tree if c.rpartition("/")[0] == p and c != p] for p in tree}

    def emit(path):
        with fdt.add_node(path.rpartition("/")[2]):
            for name, value in tree[path].items():
                fdt.property(name, value)
            for child in children[path]:
                emit(child)

    emit("")
    out = fdt.as_fdt()
    out.pack()
    return bytes(out.as_bytearray())


class SmallMac(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.dir.cleanup)
        for name, text in SOURCES.items():
            path = Path(cls.dir.name) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)

    def prove(self, tree=None, config=None, adt=ADT, siblings=None):
        config = CONFIG if config is None else config
        drivers = proof.Drivers(proof.Kbuild(self.dir.name, config))
        p = proof.Proof("t0001-j1", proof.Tree(blob(tree or mac())), adt and proof.Adt(adt),
                        drivers, config, siblings)
        p.device("start", "storage", r"apple,nvme-ans2")
        p.cpus()
        return {x["check"]: x for x in p.lines}

    def fails(self, check, text, **kw):
        line = self.prove(**kw)[check]
        self.assertIs(line["ok"], False, line)
        self.assertIn(text, line["why"])

    def test_the_whole_mac_passes(self):
        for line in self.prove().values():
            self.assertIs(line["ok"], True, line)

    def test_kbuild(self):
        drivers = proof.Drivers(proof.Kbuild(self.dir.name, CONFIG))
        self.assertEqual(set(drivers.match), {"apple,nvme-ans2", "apple,wdt", "apple,sart",
                                              "apple,dart", "apple,aic", "simple-bus"})
        self.assertIn("apple,named-only", drivers.named)

    def test_driver_not_configured(self):
        self.fails("storage", "no built driver", config=CONFIG | {"CONFIG_NVME": "n"})

    def test_supplier_not_configured(self):
        self.fails("storage", "/soc/sart (apple,sart) has no built driver",
                   config=CONFIG | {"CONFIG_SART": "n"})

    def test_supplier_disabled(self):
        self.fails("storage", "/soc/sart is disabled",
                   tree=mac(__soc__sart={"status": b"disabled\0"}))

    def test_supplier_missing(self):
        tree = mac()
        del tree["/soc/sart"]
        self.fails("storage", "phandle 0x1 does not exist", tree=tree)

    def test_node_missing(self):
        tree = mac()
        del tree["/soc/nvme"]
        self.fails("storage", "no node matches", tree=tree)

    def test_loader_enables(self):
        line = self.prove(mac(__soc__nvme={"status": b"disabled\0"},
                              __soc__sart={"status": b"disabled\0"}))["storage"]
        self.assertIs(line["ok"], True)
        self.assertEqual(line["needs"], ["/soc/nvme", "/soc/sart"])

    def test_wrong_register(self):
        self.fails("storage-values", "0x20a000000 is in no ADT region",
                   tree=mac(__soc__nvme={"reg": u32(2, 0xa000000, 0, 0x4000)}))

    def test_wrong_interrupt(self):
        self.fails("storage-values", "interrupt 8 is not ans's",
                   tree=mac(__soc__nvme={"interrupts": u32(0, 8, 4)}))

    def test_wrong_stream(self):
        self.fails("storage-values", "streams [4]",
                   tree=mac(__soc__nvme={"iommus": u32(DART, 4)}))

    def test_no_dump_is_not_a_pass(self):
        self.assertIsNone(self.prove(adt=None)["storage-values"]["ok"])

    def test_cpus(self):
        self.fails("cpu-ids", "0x101", tree={**mac(), "/cpus/cpu@10101": {
            "device_type": b"cpu\0", "reg": u32(0, 0x10101), "enable-method": b"spin-table\0"}})
        tree = mac()
        del tree["/cpus/cpu@0"]["enable-method"]
        self.assertEqual(self.prove(tree)["cpu-enable"]["needs"], ["boot on /cpus/cpu@0"])
        del tree["/cpus/cpu@10100"]["enable-method"]
        self.fails("cpu-enable", "/cpus/cpu@0", tree=tree)

    def test_ranges(self):
        tree = mac(__soc={"ranges": u32(0, 0, 3, 0, 1, 0)})
        node = next(n for n in proof.Tree(blob(tree)).nodes if n.path == "/soc/nvme")
        self.assertEqual(node.regs, [])
        tree["/soc/nvme"]["reg"] = u32(0, 0x9000000, 0, 0x4000)
        node = next(n for n in proof.Tree(blob(tree)).nodes if n.path == "/soc/nvme")
        self.assertEqual(node.regs, [(0x309000000, 0x4000)])


class RealTables(unittest.TestCase):
    """The per-SoC tables are found in this tree's own drivers."""

    @classmethod
    def setUpClass(cls):
        class Files:
            root, files = proof.ROOT, {}
        cls.drivers = proof.Drivers(Files)
        proof.attach_tables(cls.drivers, Files)

    def test_display(self):
        self.assertIn(("apple,t6031", "apple,t6031-handoff"), self.drivers.gates)
        self.assertEqual(self.drivers.dcp_marker("apple,t6031-dcp"), "apple,t6031-handoff")
        self.assertIsNone(self.drivers.dcp_marker("apple,t8103-dcp"))

    def display(self, soc):
        tree = {"": {"compatible": f"apple,j1\0apple,{soc}\0".encode()},
                "/display-subsystem": {"compatible": b"apple,t6031-display-subsystem\0"},
                "/dcp": {"compatible": b"apple,t6031-dcp\0"}}
        for name in ("apple,t6031-dcp", "apple,t6031-display-subsystem"):
            self.drivers.match[name].add("dcp.c")
        p = proof.Proof(f"{soc}-j1", proof.Tree(blob(tree)), None, self.drivers, {})
        p.display()
        return p.lines[0]

    def test_gate_of_another_soc(self):
        self.assertIs(self.display("t6031")["ok"], True)
        line = self.display("t9999")
        self.assertIs(line["ok"], False)
        self.assertIn("boot framebuffer only", line["why"])

    def test_gpu(self):
        self.assertLessEqual(set(self.drivers.gpu_ids.values()), self.drivers.gpu_chips)


if __name__ == "__main__":
    unittest.main()
