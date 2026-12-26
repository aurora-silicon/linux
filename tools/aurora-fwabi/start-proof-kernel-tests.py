#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Break a small Mac in one place at a time: start-proof-kernel.py must name that place."""

import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest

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
    strings, body = b"", b""
    children = {p: [c for c in tree if c.rpartition("/")[0] == p and c != p] for p in tree}

    def pad(value):
        return value + bytes(-len(value) % 4)

    def emit(path):
        nonlocal strings, body
        body += struct.pack(">I", 1) + pad(path.rpartition("/")[2].encode() + b"\0")
        for name, value in tree[path].items():
            body += struct.pack(">3I", 3, len(value), len(strings)) + pad(value)
            strings += name.encode() + b"\0"
        for child in children[path]:
            emit(child)
        body += struct.pack(">I", 2)

    emit("")
    body += struct.pack(">I", 9)
    header = struct.pack(">10I", 0xd00dfeed, 56 + len(body) + len(strings), 56, 56 + len(body), 40,
                         17, 16, 0, len(strings), len(body))
    return header + bytes(16) + body + strings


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


def adt_node(props, *children):
    out = struct.pack("<II", len(props), len(children))
    for name, value in props.items():
        out += name.encode().ljust(32, b"\0") + struct.pack("<I", len(value))
        out += value.ljust((len(value) + 3) & ~3, b"\0")
    return out + b"".join(children)


class Power(unittest.TestCase):
    """Synthetic power tables in both forms; no Apple data."""

    @staticmethod
    def raw(form):
        def entry(name, flags=0, index=0, group=0, offset=0):
            head = bytearray(32)
            struct.pack_into("<I", head, 0, flags)
            if form == "ps-regs":
                head[10], head[11] = index, group
            else:
                struct.pack_into("<I", head, 16, group << 24 | offset)
            return bytes(head) + name.encode().ljust(16, b"\0")

        pmgr = {"name": b"pmgr\0", "reg": struct.pack("<4Q", 0x1000, 0x1000, 0x8000, 0x1000),
                form: struct.pack("<6I", 0, 0x100, 0xf, 1, 0, 0xf) if form == "ps-regs"
                else struct.pack("<6I", 0, 0, 0, 1, 0, 0),
                "devices": entry("ANS", index=2, offset=0x110) + entry("SIO", group=1) +
                entry("VIRTUAL", flags=0x10)}
        io = adt_node({"name": b"arm-io\0", "ranges": struct.pack("<3Q", 0, 0x200000000, 0x10000)},
                      adt_node(pmgr))
        return proof.PowerWords(adt_node({"name": b"device-tree\0"}, io))

    def test_both_forms(self):
        for form in ("ps-regs", "ps-groups"):
            power = self.raw(form)
            self.assertIs(power.judge(0x200001110, "ans"), True, form)
            self.assertIs(power.judge(0x2200001110, "ans_die1"), True, form)
            self.assertIs(power.judge(0x200001118, "ans"), False, form)
            self.assertIs(power.judge(0x200008000, "ans"), False, form)
            self.assertIsNone(power.judge(0x200001118, "isp_set1"), form)
            self.assertIsNone(power.judge(0x200001118, "virtual"), form)
            self.assertIsNone(power.judge(0x900000000, "ans"), form)

    def domains(self, offset, power):
        """The storage check of a Mac whose NVMe controller sits in the power domain at offset."""
        tree = {
            "": {"compatible": b"apple,j1\0", "#address-cells": u32(2), "#size-cells": u32(2)},
            "/pmgr": {"compatible": b"apple,pmgr\0", "reg": u32(2, 0x1000, 0, 0x1000),
                      "#address-cells": u32(1), "#size-cells": u32(1)},
            "/pmgr/ps": {"compatible": b"apple,pmgr-pwrstate\0", "reg": u32(offset, 4),
                         "label": b"ans\0", "phandle": u32(9), "#power-domain-cells": u32(0)},
            "/nvme": {"compatible": b"apple,nvme-ans2\0", "power-domains": u32(9)}}

        class Drivers:
            match = {c: {"x.c"} for c in ("apple,pmgr", "apple,pmgr-pwrstate", "apple,nvme-ans2")}

            @classmethod
            def driver(cls, names):
                return next((n for n in names if n in cls.match), None)
        p = proof.Proof("t0001-j1", proof.Tree(blob(tree)), None, Drivers, {}, power=power)
        p.device("start", "storage", "apple,nvme-ans2", values=False)
        p.power_domains()
        return next(x for x in p.lines if x["check"] == "power-domains" and x["level"] == "start")

    def test_a_disk_in_a_wrong_domain_does_not_start(self):
        self.assertIs(self.domains(0x110, self.raw("ps-regs"))["ok"], True)
        line = self.domains(0x118, self.raw("ps-regs"))
        self.assertIs(line["ok"], False)
        self.assertIn("ans at 0x200001118", line["why"])
        self.assertIsNone(self.domains(0x118, False)["ok"])
        with self.assertRaises(StopIteration):  # not asked for: no start condition
            self.domains(0x118, None)


class Variants(unittest.TestCase):
    CLUSTER = {f"/cpus/cpu@{0x10100 + i:x}": {
        "device_type": b"cpu\0", "reg": u32(0, 0x10100 + i), "phandle": u32(0x20 + i),
        "performance-domains": u32(0x30), "#cooling-cells": u32(2)} for i in range(3)}

    def tree(self, **extra):
        return {"": {"compatible": b"apple,j1\0"}, "/cpus": {"#address-cells": u32(2),
                                                             "#size-cells": u32(0)},
                **{k: dict(v) for k, v in self.CLUSTER.items()},
                "/cpus/cpu-map": {}, "/cpus/cpu-map/core2": {"cpu": u32(0x22)},
                "/freq": {"compatible": b"apple,freq\0", "phandle": u32(0x30),
                          "#performance-domain-cells": u32(0)},
                **{"/" + k: v for k, v in extra.items()}}

    def prove(self, tree, cpu, gpu=32, **variant):
        class Drivers:
            match = {"apple,freq": {"x.c"}, "apple,p": {"x.c"}}
            sleep = {"apple,sleep": {"clusters": 1, "cores": 3, "most": 2, "exact": None,
                                     "boot": 0x10100}}
            gpu_boards = {"B": {"cores": 40, "controllers": 8, "topology": 40}}
            gpu_controllers, gpu_chips = {0x1: 6}, {1}
            driver = staticmethod(lambda names: next((n for n in names if n == "apple,freq"), None))
        v = {"id": f"{sum(cpu)}c-{gpu}g", "cpu": cpu, "gpu": gpu, "gpu_board": "B",
             "chip_id": "0x1", "memory_gbs": 400, "family": (400, 8)} | variant
        p = proof.Proof("t0001-j1", proof.Tree(blob(tree)), None, Drivers, {}, variant=v)
        p.variant_cpus()
        p.variant_gpu()
        self.assertEqual({x["variant"] for x in p.lines}, {v["id"]})
        return {x["check"]: x for x in p.lines}

    def test_binned_cpus(self):
        lines = self.prove(self.tree(), [2])
        for check in ("variant-cpus", "variant-cpu-refs", "variant-cpufreq"):
            self.assertIs(lines[check]["ok"], True, lines[check])
        self.assertIs(self.prove(self.tree(), [4])["variant-cpus"]["ok"], False)
        self.assertIs(self.prove(self.tree(), [2, 2])["variant-cpus"]["ok"], False)

    def test_reference_to_a_removed_cpu(self):
        for extra in ({"pmu": {"interrupt-affinity": u32(0x21, 0x22)}},
                      {"map": {"cooling-device": u32(0x22, 0, 1)}}):
            self.assertIs(self.prove(self.tree(**extra), [2])["variant-cpu-refs"]["ok"], False)
            self.assertIs(self.prove(self.tree(**extra), [3])["variant-cpu-refs"]["ok"], True)
        both = {"map": {"cooling-device": u32(0x21, 0, 1, 0x22, 0, 1)}}
        self.assertIs(self.prove(self.tree(**both), [2])["variant-cpu-refs"]["ok"], True)

    def test_cpu_without_frequency_control(self):
        tree = self.tree()
        del tree["/cpus/cpu@10102"]["performance-domains"]
        self.assertIs(self.prove(tree, [2])["variant-cpufreq"]["ok"], True)
        self.assertIs(self.prove(tree, [3])["variant-cpufreq"]["ok"], False)

    def test_sleep_profile_limit(self):
        tree = self.tree(sleep={"compatible": b"apple,sleep\0"})
        self.assertIs(self.prove(tree, [2])["variant-sleep"]["ok"], True)
        self.assertIn("at most 2", self.prove(tree, [3])["variant-sleep"]["why"])

    def test_gpu(self):
        lines = self.prove(self.tree(), [2], gpu=40)
        self.assertNotIn("variant-gpu-topology", lines)
        self.assertIs(lines["variant-gpu-memory"]["ok"], True)
        lines = self.prove(self.tree(), [2], memory_gbs=300)
        self.assertIs(lines["variant-gpu-topology"]["ok"], False)
        self.assertIn("means 6", lines["variant-gpu-memory"]["why"])
        self.assertIs(self.prove(self.tree(), [2], gpu=48)["variant-gpu"]["ok"], False)
        classic = self.prove(self.tree(), [2], gpu_board=None, memory_gbs=300)
        self.assertIs(classic["variant-gpu-memory"]["ok"], True)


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

    def picture(self, **nodes):
        tree = {"": {"compatible": b"apple,j1\0apple,t0001\0"}, "/chosen": {}}
        tree.update({path.replace("__", "/"): {"compatible": value} for path, value in nodes.items()})
        p = proof.Proof("t0001-j1", proof.Tree(blob(tree)), None, self.drivers, {})
        p.picture()
        return p.lines[0]["level"], p.lines[0]["ok"]

    def test_picture(self):
        frame = {"__chosen__framebuffer@0": b"apple,simple-framebuffer\0simple-framebuffer\0"}
        native = {"__display-subsystem": b"apple,display-subsystem\0"}
        self.assertEqual(self.picture(**frame, **native), ("start", True))
        self.assertEqual(self.picture(**native), ("extra", False))
        self.assertEqual(self.picture(), ("start", False))

    def test_variant_tables(self):
        self.assertEqual(self.drivers.gpu_boards["J716C"]["cores"], 40)
        self.assertEqual({c: self.drivers.gpu_controllers[c] for c in (0x6031, 0x6034, 0x6041)},
                         {0x6031: 8, 0x6034: 6, 0x6041: "read"})
        self.assertEqual(self.drivers.sleep["apple,t6050-sleep"]["most"], 18)
        self.assertEqual(self.drivers.sleep["apple,t6001-sleep"]["exact"], 10)
        self.assertEqual(self.drivers.sleep["apple,t6041-sleep"]["most"], 16)

    def test_gpu(self):
        self.assertLessEqual(set(self.drivers.gpu_ids.values()), self.drivers.gpu_chips)


if __name__ == "__main__":
    unittest.main()
