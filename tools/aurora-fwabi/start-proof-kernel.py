#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check, without the hardware, that this kernel can start a given Mac.

For every board the program takes the compiled device tree, the resolved kernel
configuration, the driver sources that configuration builds and the board's
public ADT dump (aurora-silicon/adt-collection), and prints one JSON object per
check. "level" says what a failure costs:

  start     the Mac does not reach a console and its root disk
  input     it starts, but its keyboard, trackpad, USB or network is missing
  graphics  it starts on the boot framebuffer, without native display or GPU
  extra     something else in the device tree has no driver

"ok" is true, false, or null where the inputs cannot answer. The driver sources
are read, not copied: the match tables come from the files Kbuild would compile
with the given configuration, and the per-SoC tables (display gate, GPU chips)
from the code itself.

What this cannot show: timing, firmware behaviour, or a wrong value the ADT and
the device tree share.

Usage:
  start-proof-kernel.py --config .config --dtb-dir DIR --adt-dir DIR [--board t6031-j516c]...
"""

import argparse
from collections import Counter, defaultdict
import functools
import json
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
LEVELS = ("start", "input", "graphics", "extra")

# ------------------------------------------------------------------ Kbuild


def read_config(path):
    config = {}
    for line in Path(path).read_text().splitlines():
        m = re.match(r"(CONFIG_\w+)=(.*)", line)
        if m:
            config[m[1]] = m[2]
    return config


class Kbuild:
    """The source files a configuration compiles, from the Makefiles."""

    TOP = ("arch/arm64", "kernel", "drivers", "sound", "block", "net", "lib", "mm", "fs", "crypto",
           "init", "virt")
    ASSIGN = re.compile(r"^\s*([\w$(){}./-]+)\s*(:=|\+=|=)\s*(.*)$")

    def __init__(self, root, config):
        self.root, self.config = Path(root), config
        self.files = {}  # relative path -> reason
        self.dirs = set()
        for top in self.TOP:
            self._dir(top, top)

    def _enabled(self, cond):
        value = self.config.get(cond)
        return value in ("y", "m")

    def _subst(self, text):
        def repl(m):
            return self.config.get(m[1], "")
        return re.sub(r"\$[({](CONFIG_\w+)[)}]", repl, text)

    def _lines(self, path):
        """Logical lines with the simple CONFIG conditionals resolved."""
        text = re.sub(r"\\\n", " ", path.read_text(errors="replace"))
        stack = []
        for line in text.splitlines():
            line = line.split("#", 1)[0].rstrip()
            word = line.split(None, 1)[0] if line.split() else ""
            if word in ("ifdef", "ifndef", "ifeq", "ifneq"):
                rest = line.split(None, 1)[1] if len(line.split(None, 1)) > 1 else ""
                known = True
                if word in ("ifdef", "ifndef"):
                    if rest.strip().startswith("CONFIG_"):
                        known = bool(self.config.get(rest.strip())) == (word == "ifdef")
                else:
                    m = re.match(r"\((.*),(.*)\)$", self._subst(rest).strip())
                    if m and "$" not in m[0] and "CONFIG_" in rest:
                        known = (m[1].strip() == m[2].strip()) == (word == "ifeq")
                stack.append(known)
            elif word == "else" and stack:
                stack[-1] = not stack[-1]
            elif word == "endif" and stack:
                stack.pop()
            elif all(stack) and line:
                yield line

    def _dir(self, rel, why):
        if rel in self.dirs:
            return
        makefile = next((self.root / rel / n for n in ("Kbuild", "Makefile")
                         if (self.root / rel / n).is_file()), None)
        if not makefile:
            return
        self.dirs.add(rel)
        values = defaultdict(list)
        for line in self._lines(makefile):
            m = self.ASSIGN.match(line)
            if not m:
                continue
            name, value = self._subst(m[1]), self._subst(m[3])
            values[name].extend(value.split())
        for word in values["obj-y"] + values["obj-m"] + values["lib-y"]:
            self._object(rel, word, values, why)

    def _object(self, rel, word, values, why, seen=()):
        path = os.path.normpath(f"{rel}/{word}")
        if word.endswith("/"):
            self._dir(path, path)
            return
        if not word.endswith(".o") or path in seen:
            return
        stem = word[:-2]
        parts = [p for s in ("-y", "-objs", "-m") for p in values.get(stem + s, [])]
        for ext in (".c", ".S", ".rs"):
            if (self.root / (path[:-2] + ext)).is_file():
                self._file(path[:-2] + ext)
                break
        for part in parts:
            self._object(rel, part, values, why, seen + (path,))

    def _file(self, rel):
        if rel in self.files:
            return
        self.files[rel] = True
        text = (self.root / rel).read_text(errors="replace")
        here = os.path.dirname(rel)
        if rel.endswith(".rs"):
            for m in re.finditer(r"^\s*(?:pub(?:\([^)]*\))?\s+)?mod\s+(\w+)\s*;", text, re.M):
                stem = os.path.splitext(os.path.basename(rel))[0]
                for cand in (f"{here}/{m[1]}.rs", f"{here}/{m[1]}/mod.rs",
                             f"{here}/{stem}/{m[1]}.rs", f"{here}/{stem}/{m[1]}/mod.rs"):
                    if (self.root / cand).is_file():
                        self._file(cand)
                        break
        else:
            for m in re.finditer(r'^\s*#\s*include\s+"([^"]+\.[ch])"', text, re.M):
                cand = os.path.normpath(f"{here}/{m[1]}")
                if (self.root / cand).is_file():
                    self._file(cand)


class Drivers:
    """Which compatible strings the built sources bind to, and which they only name."""

    MATCH = re.compile(r'\.compatible\s*=\s*"([^"]+)"'
                       r'|\b\w*(?:DECLARE|IRQCHIP_MATCH)\w*\s*\(\s*(?:\w+\s*,\s*)?"([^"]+)"'
                       r'|DeviceId::new\(\s*c"([^"]+)"')
    NAMED = re.compile(r'"([a-z][\w.+-]*,[\w.,+-]+)"')

    def __init__(self, kbuild):
        self.match, self.named, self.text = defaultdict(set), defaultdict(set), {}
        for rel in kbuild.files:
            if re.search(r"(^|[/_-])tests?([/_.-]|$)|kunit", rel):
                continue
            text = (kbuild.root / rel).read_text(errors="replace")
            for m in self.MATCH.finditer(text):
                self.match[next(filter(None, m.groups()))].add(rel)
            for m in self.NAMED.finditer(text):
                self.named[m[1]].add(rel)

    def driver(self, compatibles):
        return next((c for c in compatibles if c in self.match), None)


# ------------------------------------------------------------- Device tree


def cells(raw):
    return [int.from_bytes(raw[i:i + 4], "big") for i in range(0, len(raw) - len(raw) % 4, 4)]


def number(words):
    value = 0
    for w in words:
        value = value << 32 | w
    return value


class Node:
    def __init__(self, path, parent, props):
        self.path, self.parent, self.props, self.children = path, parent, props, []
        if parent:
            parent.children.append(self)

    @property
    def name(self):
        return self.path.rpartition("/")[2]

    @property
    def compatible(self):
        return self.strings("compatible")

    def strings(self, prop):
        return self.props.get(prop, b"").rstrip(b"\0").decode("utf-8", "replace").split("\0") \
            if self.props.get(prop) else []

    def cells(self, prop):
        return cells(self.props.get(prop, b""))

    def cell(self, prop, default=None):
        return (self.cells(prop) or [default])[0]

    def ancestors(self):
        node = self
        while node:
            yield node
            node = node.parent

    @functools.cached_property
    def off(self):
        """The nearest disabled node from here up, or None."""
        return next((n for n in self.ancestors()
                     if n.props.get("status", b"okay\0") not in (b"okay\0", b"ok\0")), None)

    def translate(self, address):
        """A child bus address of this node to a CPU address, None outside its ranges."""
        node = self
        while node.parent:
            if "ranges" not in node.props:
                return None
            words = node.cells("ranges")
            if words:
                child = node.cell("#address-cells", 2)
                size = node.cell("#size-cells", 1)
                parent = node.parent.cell("#address-cells", 2)
                step = child + parent + size
                for i in range(0, len(words) - step + 1, step):
                    bus = number(words[i:i + child])
                    base = number(words[i + child:i + child + parent])
                    length = number(words[i + child + parent:i + step])
                    if bus <= address < bus + length:
                        address += base - bus
                        break
                else:
                    return None
            node = node.parent
        return address

    @functools.cached_property
    def regs(self):
        """CPU addresses and sizes, [] for a node that is not memory mapped."""
        if not self.parent or "reg" not in self.props:
            return []
        na, ns = self.parent.cell("#address-cells", 2), self.parent.cell("#size-cells", 1)
        words, out = self.cells("reg"), []
        if not ns or na > 2:
            return []
        for i in range(0, len(words) - na - ns + 1, na + ns):
            address = self.parent.translate(number(words[i:i + na]))
            if address is not None:
                out.append((address, number(words[i + na:i + na + ns])))
        return out


class Tree:
    # Property -> the provider's cell count property; None: a plain list of phandles
    SUPPLIERS = {
        "clocks": "#clock-cells", "power-domains": "#power-domain-cells", "iommus": "#iommu-cells",
        "mboxes": "#mbox-cells", "resets": "#reset-cells", "phys": "#phy-cells",
        "dmas": "#dma-cells", "interrupts-extended": "#interrupt-cells", "nvmem-cells": None,
        "apple,sart": None, "interrupt-parent": None,
    }

    def __init__(self, data):
        import libfdt

        fdt = libfdt.Fdt(data)
        self.nodes, self.phandles = [], {}

        def walk(offset, parent, path):
            props, p = {}, fdt.first_property_offset(offset, [libfdt.NOTFOUND])
            while p >= 0:
                prop = fdt.get_property_by_offset(p)
                props[prop.name] = bytes(prop)
                p = fdt.next_property_offset(p, [libfdt.NOTFOUND])
            node = Node(path, parent, props)
            self.nodes.append(node)
            if "phandle" in props:
                self.phandles[node.cell("phandle")] = node
            child = fdt.first_subnode(offset, [libfdt.NOTFOUND])
            while child >= 0:
                walk(child, node, path + "/" + fdt.get_name(child))
                child = fdt.next_subnode(child, [libfdt.NOTFOUND])

        walk(0, None, "")
        self.root = self.nodes[0]

    def references(self, node, prop, count):
        words, out, i = node.cells(prop), [], 0
        while i < len(words):
            target = self.phandles.get(words[i])
            if not target:
                if words[i]:
                    out.append((None, [words[i]]))
                i += 1
                continue
            n = target.cell(count, 0) if count else 0
            out.append((target, words[i + 1:i + 1 + n]))
            i += 1 + n
        return out

    def suppliers(self, node):
        for prop, count in self.SUPPLIERS.items():
            if prop in node.props:
                for target, args in self.references(node, prop, count):
                    yield prop, target, args
        for prop in node.props:
            if re.fullmatch(r"pinctrl-\d+", prop):
                for target, args in self.references(node, prop, None):
                    yield prop, target, args
            elif re.fullmatch(r"(?:.*-)?gpios?", prop) and prop != "gpio-hog":
                for target, args in self.references(node, prop, "#gpio-cells"):
                    yield prop, target, args

    def interrupts(self, node):
        """[(controller, cells)] of a node, through its interrupt parent."""
        if "interrupts-extended" in node.props:
            return self.references(node, "interrupts-extended", "#interrupt-cells")
        words = node.cells("interrupts")
        if not words:
            return []
        parent = next((n for n in node.ancestors() if "interrupt-parent" in n.props), None)
        parent = parent and self.phandles.get(parent.cell("interrupt-parent"))
        if not parent:
            return [(None, words)]
        n = parent.cell("#interrupt-cells", 1)
        return [(parent, words[i:i + n]) for i in range(0, len(words), n)]


# --------------------------------------------------------------- ADT dump


class Adt:
    """The text dumps of adt-collection: nodes, reg, interrupts; big blobs are redacted there."""

    REGION = re.compile(r"addr = (0x[0-9A-Fa-f]+)\s+size = (0x[0-9A-Fa-f]+)")
    RANGE = re.compile(r"bus_addr = (0x[0-9A-Fa-f]+)\s+parent_addr = (0x[0-9A-Fa-f]+)"
                       r"\s+size = (0x[0-9A-Fa-f]+)")

    def __init__(self, text):
        self.nodes, stack, key, value = [], [], None, []

        def flush():
            nonlocal key
            if key and stack:
                stack[-1]["props"][key] = "\n".join(value)
            key = None

        for line in text.splitlines():
            if m := re.match(r"\s*(.*\S) \{$", line):
                flush()
                name = m[1]
                node = {"path": (stack[-1]["path"] + "/" + name) if stack else "", "name": name,
                        "parent": stack[-1] if stack else None, "props": {}}
                self.nodes.append(node)
                stack.append(node)
            elif line.strip() == "}":
                flush()
                if stack:
                    stack.pop()
            elif (m := re.match(r"\s*([\w#,.+-]+) = (.*)$", line)) and \
                    not re.match(r"\s*(?:addr|size|bus_addr|parent_addr) = 0x", line):
                flush()
                key, value = m[1], [m[2]]
            elif key:
                value.append(line)
        by_name = defaultdict(list)
        for node in self.nodes:
            by_name[node["path"]].append(node)
        self.by_path = by_name
        io = by_name.get("/arm-io", [None])[0]
        if not io:
            raise ValueError("ADT dump has no /arm-io")
        self.ranges = [tuple(int(x, 16) for x in m)
                       for m in self.RANGE.findall(io["props"].get("ranges", ""))]
        self.regions = []  # (address, size, node)
        self.bases = defaultdict(list)
        for node in self.nodes:
            node["regs"] = []
            under_io = node["path"].startswith("/arm-io/")
            for a, s in self.REGION.findall(node["props"].get("reg", "")):
                a, s = int(a, 16), int(s, 16)
                if s:
                    a = self.translate(a) if under_io else a
                    node["regs"].append((a, s))
                    self.regions.append((a, s, node))
                    self.bases[a].append(node)

    def translate(self, address):
        for bus, parent, size in self.ranges:
            if bus <= address < bus + size:
                return address - bus + parent
        # T6050 Ultra: the template's ranges leave out die 1, whose devices keep the first offset
        return address - self.ranges[0][0] + self.ranges[0][1] if self.ranges else address

    @staticmethod
    def numbers(node, prop):
        return [int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+|\b\d+\b",
                                              re.sub(r"zeroes\([^)]*\)|<<.*?>>", "",
                                                     node["props"].get(prop, "")))]

    def covers(self, address):
        return [n for a, s, n in self.regions if a <= address < a + s]


# ----------------------------------------------------------------- Checks

# Below any real register: t8132.dtsi's placeholders, "populated by the loader" from the ADT
PLACEHOLDER = 0x1000000
DEPTH = 12


class Proof:
    def __init__(self, board, tree, adt, drivers, config, siblings=None):
        self.siblings = siblings or {}  # board -> Adt of the same SoC
        self.board, self.tree, self.adt = board, tree, adt
        self.drivers, self.config = drivers, config
        self.lines = []

    def report(self, level, check, ok, why="", source="", needs=()):
        assert level in LEVELS
        self.lines.append({"board": self.board.split("-", 1)[-1], "variant": "", "stage": "kernel",
                           "check": check, "level": level, "ok": ok, "why": why,
                           "source": source, "needs": sorted(needs)})

    def find(self, pattern):
        rx = re.compile(pattern)
        return [n for n in self.tree.nodes if any(rx.fullmatch(c) for c in n.compatible)]

    # A device can probe only when each supplier has a driver and is enabled, transitively.
    def blockers(self, node, needs=None, seen=None, depth=0):
        seen = set() if seen is None else seen
        if node in seen or depth > DEPTH:
            return []
        seen.add(node)
        out = []
        if node.off and needs is None:
            out.append(f"{node.off.path} is disabled")
        elif node.off:
            needs.add(node.off.path)
        # A node without a compatible (a pin group, a cell) belongs to the driver above it
        owner = next((n for n in node.ancestors() if n.compatible), node)
        if not self.drivers.driver(owner.compatible) and owner.parent:
            out.append(f"{owner.path} ({' '.join(owner.compatible)}) has no built driver")
        later = set(node.cells("post-init-providers"))
        for prop, target, args in self.tree.suppliers(node):
            if target is None:
                out.append(f"{node.path} {prop}: phandle {args[0]:#x} does not exist")
            elif target.cell("phandle") not in later:
                out += self.blockers(target, needs, seen, depth + 1)
        if node.parent and node.parent.parent:
            out += self.blockers(node.parent, needs, seen, depth + 1)
        return out

    def device(self, level, check, pattern, *, values=True):
        """Nodes of a role: present, their whole supplier chain bindable, ADT values.

        Where every node of the role is disabled, the boot loader has to enable one: the nodes
        it must turn on are listed in "needs" for the boot loader's stage of the proof.
        """
        nodes = self.find(pattern)
        on = [n for n in nodes if not n.off]
        loader = not on
        on = on or nodes
        if not on:
            self.report(level, check, False, f"no node matches {pattern}")
            return []
        for node in on:
            found = self.drivers.driver(node.compatible)
            if not found:
                self.report(level, check, False, f"{node.path}: no built driver for "
                            + " ".join(node.compatible))
                continue
            needs = set() if loader else None
            bad = self.blockers(node, needs)
            self.report(level, check, not bad, "; ".join(sorted(set(bad))[:4]),
                        f"{node.path} -> {sorted(self.drivers.match[found])[0]}", needs or ())
            if values:
                self.values(level, check, node)
        return on

    def aic(self, node):
        """[(die, interrupt)] a node has at the AIC."""
        for parent, words in self.tree.interrupts(node):
            if parent and words[0] == 0 and any(re.fullmatch(r"apple,(t\w+-)?aic\d?", c)
                                                for c in parent.compatible):
                yield (0, words[1]) if len(words) == 3 else (words[1], words[2])

    def owners(self, node):
        return [o for address, _ in node.regs for o in self.adt.bases.get(address, [])]

    @functools.cached_property
    def die_stride(self):
        """The ADT numbers interrupts across dies: the one distance that fits most nodes."""
        votes = Counter()
        for node in self.tree.nodes:
            for die, irq in self.aic(node):
                if die:
                    votes.update({(n - irq) // die for o in self.owners(node)
                                  for n in self.adt.numbers(o, "interrupts")
                                  if n > irq and not (n - irq) % die})
        return votes.most_common(1)[0][0] if votes else 0

    def values(self, level, check, node):
        """reg, interrupts and DART streams against the machine's ADT."""
        if not self.adt:
            self.report(level, check + "-values", None, "no public ADT dump for this board")
            return
        bad, notes = [], []
        if node.off and node.regs and all(a < PLACEHOLDER for a, _ in node.regs):
            self.report(level, check + "-values", True, "", node.path, (f"reg of {node.path}",))
            return
        names = node.strings("reg-names")
        for i, (address, _) in enumerate(node.regs):
            # The SMC firmware names its SRAM at run time; the ADT has no region for it
            if self.adt.covers(address) or names[i:i + 1] == ["sram"]:
                continue
            if other := next((b for b, x in self.siblings.items() if x.covers(address)), None):
                notes.append(f"reg {address:#x} is only in {other}'s ADT")
            else:
                bad.append(f"reg {address:#x} is in no ADT region")
        owners, streams = self.owners(node), {}
        irqs = {n for owner in owners for n in self.adt.numbers(owner, "interrupts")}
        for die, irq in self.aic(node):
            irq += die * self.die_stride
            if irqs and irq not in irqs:
                bad.append(f"interrupt {irq} is not {owners[0]['name']}'s")
        for target, args in self.tree.references(node, "iommus", "#iommu-cells"):
            if target and target.regs and args:
                darts = [d for a, _ in target.regs for d in self.adt.bases.get(a, [])]
                if not darts:
                    bad.append(f"DART {target.path} is not in the ADT")
                    continue
                sids = {s for n in self.adt.nodes if n["parent"] in darts
                        for s in self.adt.numbers(n, "reg")}
                key = darts[0]["path"]
                streams.setdefault(key, (sids, set()))[1].add(args[0])
        # A USB port has two DARTs under one ADT node, and the ADT maps only the host one
        for path, (sids, used) in streams.items():
            if sids and not sids & used:
                bad.append(f"streams {sorted(used)}: {path} has {sorted(sids)}")
        self.report(level, check + "-values", not bad, "; ".join((bad or notes)[:4]), node.path)

    def cpus(self):
        nodes = [n for n in self.tree.nodes if n.props.get("device_type") == b"cpu\0"]
        methods = {m for n in nodes for m in n.strings("enable-method")}
        missing = [n.path for n in nodes if not n.strings("enable-method")]
        # Only the CPU that boots can do without a method
        ok = bool(nodes) and len(missing) <= 1 and methods <= {"spin-table", "psci"}
        self.report("start", "cpu-enable", ok, "" if ok else f"{methods} {missing[:3]}", "",
                    [f"boot on {p}" for p in missing] if ok else ())
        if not self.adt:
            self.report("start", "cpu-ids", None, "no public ADT dump for this board")
            return
        # The ADT has die, cluster and core in the low 16 bits; MPIDR adds the core type above
        def ids(adt):
            return {adt.numbers(n, "reg")[0] for n in adt.nodes
                    if re.fullmatch(r"/cpus/cpu\d+", n["path"]) and adt.numbers(n, "reg")}
        want, have = ids(self.adt), {number(n.cells("reg")) & 0xffff for n in nodes}
        if extra := have - want:
            self.report("start", "cpu-ids", False,
                        "not in the ADT: " + " ".join(f"{r:#x}" for r in sorted(extra)))
        else:
            self.report("start", "cpu-ids", True, "" if have == want else
                        f"{len(have)} CPUs described; the template, shared with larger parts, has "
                        f"{len(want)}: absent " + " ".join(f"{r:#x}" for r in sorted(want - have)))

    def options(self):
        def on(*names):
            return [n for n in names if self.config.get("CONFIG_" + n) not in ("y", "m")]
        bad = on("ARCH_APPLE", "DRM_SIMPLEDRM", "FRAMEBUFFER_CONSOLE", "BLK_DEV_NVME", "EFI",
                 "EFI_STUB", "ARM64_16K_PAGES", "DEVTMPFS", "BLK_DEV_INITRD")
        self.report("start", "config", not bad, " ".join(bad))
        bad = on("DRM_APPLE", "DRM_AURORA", "APPLE_DISPLAY_GATE")
        self.report("graphics", "config-graphics", not bad, " ".join(bad))

    def input(self):
        root = self.tree.root
        chassis = (root.strings("chassis-type") or [""])[0]
        if chassis in ("laptop", "convertible"):
            self.device("input", "keyboard", r"apple,(?:t\w+-)?(?:spi-hid-transport|dockchannel-hid|mtp-hid)",
                        values=False)
        elif not chassis:
            self.report("input", "keyboard", None, "the device tree has no chassis-type")
        usb = self.device("input", "usb", r"apple,t\w+-dwc3")
        if self.adt:
            ports = {n["path"] for n in self.adt.nodes
                     if re.fullmatch(r"/arm-io/usb-drd\d+", n["path"])}
            absent = len(ports) - len(self.find(r"apple,t\w+-dwc3"))
            self.report("input", "usb-ports", absent <= 0, "" if absent <= 0 else
                        f"{absent} of the ADT's {len(ports)} controllers are not described")
            if off := [n.path for n in self.find(r"apple,t\w+-dwc3") if n not in usb]:
                self.report("extra", "usb-off", None, "left disabled: " + " ".join(off))
        cards = [n for n in self.tree.nodes if n.name.startswith("wifi@")]
        if not cards:
            self.report("input", "wifi", False, "no wifi node")
        for card in cards:
            ids = [m for c in card.compatible for m in re.findall(r"pci([0-9a-f]+),([0-9a-f]+)$", c)]
            device = ids[0][1] if ids else ""
            named = self.drivers.pci_driver(device)
            needs = set() if card.off else None
            bad = self.blockers(card.parent, needs)
            if not named:
                bad.append(f"no built wireless driver names PCI device {device}")
            self.report("input", "wifi", not bad, "; ".join(sorted(set(bad))[:4]),
                        f"{card.path} -> {named or '-'}", needs or ())

    def display(self):
        # These pipes need no display-subsystem: the driver takes iBoot's running DCP over
        if [n for n in self.find(r"apple,(?:t\w+-)?dcp-iboot") if not n.off]:
            self.device("graphics", "display", r"apple,(?:t\w+-)?dcp-iboot")
            return
        systems = [n for n in self.tree.nodes if n.path.endswith("/display-subsystem")
                   or "display-subsystem" in " ".join(n.compatible)]
        if not systems:
            self.report("graphics", "display", False,
                        "no display-subsystem node: boot framebuffer only")
            return
        internal = [n for n in self.find(r"apple,(?:t\w+-)?dcp(?:-iboot)?")]
        external = [n for n in self.find(r"apple,(?:t\w+-)?dcpext")]
        if not internal + external:
            self.report("graphics", "display", False, "no DCP node: boot framebuffer only")
            return
        if not any(self.drivers.driver(n.compatible) for n in systems):
            self.report("graphics", "display", False, "no built driver for "
                        + " ".join(systems[0].compatible))
            return
        for node in internal or external:
            why = ""
            found = self.drivers.driver(node.compatible)
            if not found:
                why = "no built driver for " + " ".join(node.compatible)
            elif marker := self.drivers.dcp_marker(found):
                soc = [m for m, k in self.drivers.gates if k == marker]
                if soc and not set(soc) & set(self.tree.root.compatible):
                    why = (f"{found} waits for {marker}, which display-gate.c completes only on "
                           f"{' '.join(soc)}, not on {' '.join(self.tree.root.compatible)}: "
                           "boot framebuffer only")
            needs = set()  # the boot loader hands the display and GPU over, parts of it too
            why = why or "; ".join(sorted(set(self.blockers(node, needs)))[:4])
            self.report("graphics", "display", not why, why, node.path, needs)
            self.values("graphics", "display", node)

    def gpu(self):
        nodes = self.find(r"apple,agx-\w+")
        if not nodes:
            self.report("graphics", "gpu", False, "no GPU node")
            return
        for node in nodes:
            chip = next((self.drivers.gpu_ids[c] for c in node.compatible
                         if c in self.drivers.gpu_ids), None)
            needs = set()  # the boot loader hands the display and GPU over, parts of it too
            why = "; ".join(sorted(set(self.blockers(node, needs)))[:4])
            if chip not in self.drivers.gpu_chips:
                why = f"{' '.join(node.compatible)}: no chip table entry ({chip})"
            self.report("graphics", "gpu", not why, why, node.path, needs)
            self.values("graphics", "gpu", node)

    def rest(self):
        for node in self.tree.nodes:
            if node.off or not node.compatible or not node.parent or \
                    node.props.get("device_type") == b"cpu\0":
                continue
            names = node.compatible
            if not self.drivers.driver(names) and not any(c in self.drivers.named for c in names) \
                    and not re.match(r"pci|usb|cache$|operating-points", names[0]):
                self.report("extra", "driver", False, f"{node.path}: nothing names {names[0]}")

    # A SoC cut from, or built of, another one: code that names the one and not the other
    COUSINS = {"t6001": "t6000", "t6002": "t6001", "t6021": "t6020", "t6022": "t6021",
               "t6031": "t6030", "t6032": "t6031", "t6034": "t6031", "t6041": "t6040",
               "t6040": "t6041"}

    def soc_lists(self):
        """Files keyed on the root compatible that name the cousin SoC only: to be read by hand."""
        soc = self.board.split("-")[0]
        cousin = self.COUSINS.get(soc)
        for name in sorted(self.drivers.named.get(f"apple,{cousin}", ())):
            if name not in self.drivers.named.get(f"apple,{soc}", ()):
                self.report("extra", "soc-list", None, f"{name} names apple,{cousin} but not "
                            f"apple,{soc}", name)

    def run(self):
        self.options()
        self.cpus()
        self.device("start", "irqchip", r"apple,(?:t\w+-)?aic\d?")
        self.device("start", "timer", r"arm,armv8-timer", values=False)
        self.device("start", "watchdog", r"apple,(?:t\w+-)?wdt")
        self.device("start", "storage", r"apple,(?:t\w+-)?nvme-ans2")
        self.device("input", "smc", r"apple,(?:t\w+-)?smc")
        self.input()
        self.display()
        self.gpu()
        self.rest()
        self.soc_lists()
        return self.lines


def attach_tables(drivers, kbuild):
    """The per-SoC tables that live in the driver code, read from that code."""
    root = drivers.root = kbuild.root
    wireless = {f: (root / f).read_text(errors="replace") for f in kbuild.files
                if re.match(r"drivers/net/wireless/(broadcom|mediatek|apple)/", f)}
    names = defaultdict(set)
    for top in ("broadcom", "mediatek", "apple"):
        for header in (root / "drivers/net/wireless" / top).rglob("*.h"):
            for m in re.finditer(r"#define\s+(\w*PCIE?_\w+)\s+0x([0-9a-fA-F]{4})\b",
                                 header.read_text(errors="replace")):
                names[m[2].lower()].add(m[1])

    def pci_driver(device):
        words = [rf"0x{device}"] + sorted(names[device])
        rx = re.compile(r"(?:PCI|DEVICE)\w*\([^;]{0,80}\b(?:" + "|".join(words) + r")\b", re.I)
        return next((f for f, text in sorted(wireless.items()) if device and rx.search(text)), None)
    drivers.pci_driver = functools.cache(pci_driver)
    gate = (root / "drivers/soc/apple/display-gate.c").read_text()
    drivers.gates = re.findall(r"static const struct gate_soc \w+ __initconst = \{\s*"
                               r"\.machine = \"([^\"]+)\",.*?\.marker = \"([^\"]+)\"", gate, re.S)
    dcp = (root / "drivers/gpu/drm/apple/dcp.c").read_text()
    data = dict(re.findall(r'\.compatible = "([^"]+)",\s*\.data = &(\w+)', dcp))
    marks = {m[1]: m[2] for m in re.finditer(
        r'struct apple_dcp_hw_data (\w+) = \{(?:(?!\n\};).)*?\.iboot_handoff = "([^"]+)"', dcp,
        re.S)}
    drivers.dcp_marker = lambda compatible: marks.get(data.get(compatible))
    driver = (root / "drivers/gpu/drm/aurora/driver.rs").read_text()
    drivers.gpu_ids = {c: int(i, 16) for c, i in re.findall(
        r'DeviceId::new\(c"([^"]+)"\), 0x([0-9a-fA-F]+)u32', driver)}
    chips = (root / "drivers/gpu/drm/aurora/chip.rs").read_text()
    table = chips[re.search(r"\bCHIPS\s*:", chips).start():]
    table = table[:table.index("\n];")]
    drivers.gpu_chips = {int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{4})\b", table)}
    if not drivers.gates or not marks or not drivers.gpu_ids or not drivers.gpu_chips:
        raise ValueError("a per-SoC table was not found in the driver sources")


def adt_for(directory, board):
    for sub in ("extracted/27.2", "live/27.2", "extracted/27.2.1", "extracted/27.3",
                "extracted/26.6.2", "live/26.6.2", "live/27.0", "live/13.5", "extracted/13.5", ""):
        path = Path(directory) / sub / f"{board}.txt"
        if path.is_file():
            return path
    return None


def summary(lines):
    state = {}
    for level in LEVELS:
        oks = [x["ok"] for x in lines if x["level"] == level]
        state[level] = False if False in oks else None if None in oks else True
    if not state["start"]:
        return "NOT PROVEN to start"
    if not state["input"]:
        return "starts, input or network missing"
    return "complete" if state["graphics"] else "starts without native display or GPU"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--config", required=True)
    parser.add_argument("--dtb-dir", type=Path, required=True)
    parser.add_argument("--adt-dir", type=Path, required=True)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--board", action="append", help="t6031-j516c; default: every t6*/t8* DTB")
    parser.add_argument("--summary", action="store_true", help="one line per board on stderr")
    args = parser.parse_args(argv)

    config = read_config(args.config)
    kbuild = Kbuild(args.root, config)
    drivers = Drivers(kbuild)
    attach_tables(drivers, kbuild)
    boards = args.board or sorted(p.stem for p in args.dtb_dir.glob("t*.dtb")
                                  if re.match(r"t(?:60|81)\d\d-[jk]\d+[a-z]*$", p.stem))
    failed = False

    @functools.cache
    def dump(board):
        path = adt_for(args.adt_dir, board)
        return Adt(path.read_text(errors="replace")) if path else None

    dumped = sorted(p.stem for p in args.adt_dir.glob("extracted/27.2/*.txt"))
    for board in boards:
        tree = Tree((args.dtb_dir / f"{board}.dtb").read_bytes())
        siblings = {b: dump(b) for b in dumped if b.split("-")[0] == board.split("-")[0]
                    and b != board}
        lines = Proof(board, tree, dump(board), drivers, config, siblings).run()
        failed |= any(x["ok"] is not True and x["level"] == "start" for x in lines)
        for line in lines:
            print(json.dumps(line))
        if args.summary:
            print(f"{board}: {summary(lines)}", file=sys.stderr)
    return failed


if __name__ == "__main__":
    sys.exit(main())
