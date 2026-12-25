#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Verify MGMT get_supported_phys() respects HCI_QUIRK_BROKEN_LE_CODED."""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MGMT_C = Path("net/bluetooth/mgmt.c")
HCI_CORE_H = Path("include/net/bluetooth/hci_core.h")

PREFIX = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t u8;
typedef uint32_t u32;

#define LMP_3SLOT			0x01
#define LMP_5SLOT			0x02

#define HCI_LE_PHY_2M			0x01
#define HCI_LE_PHY_CODED		0x08

#define HCI_QUIRK_BROKEN_LE_CODED	15

#define MGMT_PHY_BR_1M_1SLOT		0x00000001
#define MGMT_PHY_BR_1M_3SLOT		0x00000002
#define MGMT_PHY_BR_1M_5SLOT		0x00000004
#define MGMT_PHY_EDR_2M_1SLOT		0x00000008
#define MGMT_PHY_EDR_2M_3SLOT		0x00000010
#define MGMT_PHY_EDR_2M_5SLOT		0x00000020
#define MGMT_PHY_EDR_3M_1SLOT		0x00000040
#define MGMT_PHY_EDR_3M_3SLOT		0x00000080
#define MGMT_PHY_EDR_3M_5SLOT		0x00000100
#define MGMT_PHY_LE_1M_TX		0x00000200
#define MGMT_PHY_LE_1M_RX		0x00000400
#define MGMT_PHY_LE_2M_TX		0x00000800
#define MGMT_PHY_LE_2M_RX		0x00001000
#define MGMT_PHY_LE_CODED_TX		0x00002000
#define MGMT_PHY_LE_CODED_RX		0x00004000

struct hci_dev {
	bool bredr;
	bool le;
	u8 features[1][8];
	u8 le_features[8];
	unsigned long quirks;
};

static __attribute__((unused)) bool hci_test_quirk(struct hci_dev *hdev, int nr)
{
	return !!(hdev->quirks & (1UL << nr));
}

static bool lmp_bredr_capable(struct hci_dev *hdev) { return hdev->bredr; }
static bool lmp_edr_2m_capable(struct hci_dev *hdev) { (void)hdev; return false; }
static bool lmp_edr_3slot_capable(struct hci_dev *hdev) { (void)hdev; return false; }
static bool lmp_edr_5slot_capable(struct hci_dev *hdev) { (void)hdev; return false; }
static bool lmp_edr_3m_capable(struct hci_dev *hdev) { (void)hdev; return false; }
static bool lmp_le_capable(struct hci_dev *hdev) { return hdev->le; }
"""

MAIN = r"""
int main(void)
{
	struct hci_dev hdev = { 0 };
	u32 sup, cfg;
	unsigned int controls = 0;

	/* 1. LE Coded feature bit set without quirk -> Coded PHY supported & configurable. */
	hdev.le = true;
	hdev.le_features[1] = HCI_LE_PHY_2M | HCI_LE_PHY_CODED;
	hdev.quirks = 0;
	sup = get_supported_phys(&hdev);
	cfg = get_configurable_phys(&hdev);
	assert(sup & MGMT_PHY_LE_1M_TX);
	assert(sup & MGMT_PHY_LE_1M_RX);
	assert(sup & MGMT_PHY_LE_2M_TX);
	assert(sup & MGMT_PHY_LE_2M_RX);
	assert(sup & MGMT_PHY_LE_CODED_TX);
	assert(sup & MGMT_PHY_LE_CODED_RX);
	assert(cfg & MGMT_PHY_LE_CODED_TX);
	assert(cfg & MGMT_PHY_LE_CODED_RX);
	controls++;

	/* 2. HCI_QUIRK_BROKEN_LE_CODED set -> Coded PHY masked out, 1M/2M preserved. */
	hdev.quirks = 1UL << HCI_QUIRK_BROKEN_LE_CODED;
	sup = get_supported_phys(&hdev);
	cfg = get_configurable_phys(&hdev);
	assert(sup & MGMT_PHY_LE_1M_TX);
	assert(sup & MGMT_PHY_LE_1M_RX);
	assert(sup & MGMT_PHY_LE_2M_TX);
	assert(sup & MGMT_PHY_LE_2M_RX);
	assert(!(sup & MGMT_PHY_LE_CODED_TX));
	assert(!(sup & MGMT_PHY_LE_CODED_RX));
	assert(!(cfg & MGMT_PHY_LE_CODED_TX));
	assert(!(cfg & MGMT_PHY_LE_CODED_RX));
	controls++;

	/* 3. LE Coded feature bit clear -> Coded PHY never reported. */
	hdev.le_features[1] = HCI_LE_PHY_2M;
	hdev.quirks = 0;
	sup = get_supported_phys(&hdev);
	assert(!(sup & (MGMT_PHY_LE_CODED_TX | MGMT_PHY_LE_CODED_RX)));
	controls++;

	printf("%u MGMT LE Coded PHY controls passed\n", controls);
	return 0;
}
"""

MUTATIONS = {
    "ignore-broken-le-coded": (
        "if (le_coded_capable(hdev)) {",
        "if (hdev->le_features[1] & HCI_LE_PHY_CODED) {",
    ),
}


def extract_function(source, name):
    match = re.search(r"^static u32 " + name + r"\(", source, re.M)
    if not match:
        raise ValueError(f"{name} not found")
    opening = source.index("{", match.end())
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start() : end] + "\n"


def extract_le_coded_macro(header):
    match = re.search(r"^#define le_coded_capable\(dev\).*?\n(?:\s+.*\n)*?\s+HCI_QUIRK_BROKEN_LE_CODED\)\)", header, re.M)
    if not match:
        raise ValueError("le_coded_capable macro not found")
    return match.group(0) + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--out", type=Path, help="retain executable and results")
    parser.add_argument("--cc", default=os.environ.get("CC", "clang"))
    parser.add_argument("--mutation", choices=sorted(MUTATIONS))
    args = parser.parse_args()

    mgmt = (args.root / MGMT_C).read_text()
    hci_core = (args.root / HCI_CORE_H).read_text()

    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        if old not in mgmt:
            raise RuntimeError(f"mutation {args.mutation!r} target missing")
        mgmt = mgmt.replace(old, new, 1)

    macro = extract_le_coded_macro(hci_core)
    fn_sup = extract_function(mgmt, "get_supported_phys")
    fn_cfg = extract_function(mgmt, "get_configurable_phys")
    code = PREFIX + "\n" + macro + "\n" + fn_sup + "\n" + fn_cfg + MAIN

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        src, exe = out / "controls.c", out / "controls"
        src.write_text(code)
        subprocess.run(
            [
                args.cc,
                "-std=gnu11",
                "-O1",
                "-g",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all",
                str(src),
                "-o",
                str(exe),
            ],
            check=True,
        )
        result = subprocess.run([str(exe)], capture_output=True, text=True, cwd=out)
        receipt = {
            "exit": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
            "limits": "MGMT PHY helper runs with host stubs; no Bluetooth controller.",
        }
        (out / "results.json").write_text(json.dumps(receipt, indent=2) + "\n")
        sys.stdout.write(result.stdout or result.stderr)
        return result.returncode != 0

    if args.out:
        return run(args.out.resolve())
    with tempfile.TemporaryDirectory(prefix="bt-mgmt-le-coded-") as out:
        return run(Path(out))


if __name__ == "__main__":
    raise SystemExit(main())
