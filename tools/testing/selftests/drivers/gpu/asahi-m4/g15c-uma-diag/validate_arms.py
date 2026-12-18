#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Validate one arm of the G15C single-variable render UMA diagnostic."""

import argparse
from pathlib import Path
import re
import sys

DIAG_RE = re.compile(
    r"^render_uma_diag:\s+param\s+(\d+)\s+vms\s+(\d+)\s+evicted\s+(\d+)\s*$"
)
VM_RE = re.compile(
    r"^render_uma_vm:\s+seq\s+(\d+)\s+vm\s+(\d+)\s+mode\s+(\S+)\s+"
    r"backing\s+(\d+)\s+active\s+(\d+)\s+base_hw\s+(\d+),(\d+)\s+"
    r"base_flights\s+(\d+),(\d+)\s+base_renders\s+(\d+),(\d+)\s+"
    r"ext_flights\s+(\d+)\s+ext_renders\s+(\d+)\s+"
    r"ext_hw_mask\s+(0x[0-9a-fA-F]+)\s+scs_flights\s+(\d+)\s+arm\s+(\S+)\s*$"
)
DMESG_RE = re.compile(
    r"G16: render UMA diag:\s+vm=(\d+)\s+local=(\d+)\s+hw_slot=(\d+)\s+"
    r"uma_slot=(\d+)\s+desc=(0x[0-9a-fA-F]+)\s+"
    r"pool=(0x[0-9a-fA-F]+)\.\.(0x[0-9a-fA-F]+)\s+\((\d+)\s+MiB\)\s+"
    r"freelist=(0x[0-9a-fA-F]+)\.\.(0x[0-9a-fA-F]+)\s+"
    r"\((\d+)\s+KiB,\s+records=(0x[0-9a-fA-F]+)\)\s+"
    r"list=(0x[0-9a-fA-F]+)\s+aux=(0x[0-9a-fA-F]+)\s+"
    r"active_seeds=(\d+)\s+row_words=(\d+)\s+shrink=(\S+)"
)


def parse_stats(path: Path):
    diag = None
    vms = {}
    for line in path.read_text().splitlines():
        m = DIAG_RE.match(line)
        if m:
            diag = {
                "param": int(m[1]),
                "vms": int(m[2]),
                "evicted": int(m[3]),
            }
            continue
        m = VM_RE.match(line)
        if m:
            row = {
                "seq": int(m[1]),
                "vm": int(m[2]),
                "mode": m[3],
                "backing": int(m[4]),
                "active": int(m[5]),
                "base_hw": (int(m[6]), int(m[7])),
                "base_flights": (int(m[8]), int(m[9])),
                "base_renders": (int(m[10]), int(m[11])),
                "ext_flights": int(m[12]),
                "ext_renders": int(m[13]),
                "ext_hw_mask": int(m[14], 16),
                "scs_flights": int(m[15]),
                "arm": m[16],
            }
            vms[row["vm"]] = row
    if diag is None:
        raise ValueError(f"missing render_uma_diag line in {path}")
    return diag, vms


def parse_dmesg(path: Path, vm_id: int):
    entries = {}
    for line in path.read_text().splitlines():
        m = DMESG_RE.search(line)
        if not m or int(m[1]) != vm_id:
            continue
        local = int(m[2])
        entries[local] = {
            "vm": int(m[1]),
            "local": local,
            "hw_slot": int(m[3]),
            "uma_slot": int(m[4]),
            "pool_start": int(m[6], 16),
            "pool_end": int(m[7], 16),
            "pool_mib": int(m[8]),
            "freelist_start": int(m[9], 16),
            "freelist_end": int(m[10], 16),
            "freelist_kib": int(m[11]),
            "records": int(m[12], 16),
            "active_seeds": int(m[15]),
            "row_words": int(m[16]),
            "shrink": m[17],
        }
    return entries


def validate_arm(before: Path, after: Path, expected_active: int,
                 other_vm=None, mid_paths=(), dmesg_path=None):
    d0, v0 = parse_stats(before)
    d1, v1 = parse_stats(after)

    evicted_delta = d1["evicted"] - d0["evicted"]
    if evicted_delta != 0:
        return False, f"EXCLUDED: evicted delta {evicted_delta} != 0"
    if d1["param"] != expected_active:
        return False, (
            f"EXCLUDED: param {d1['param']} != expected {expected_active}"
        )

    new_vms = [row for vm, row in v1.items() if vm not in v0]
    if len(new_vms) != 1:
        ids = [r["vm"] for r in new_vms]
        return False, (
            f"EXCLUDED: expected exactly 1 fresh VM, saw {len(new_vms)}: {ids}"
        )

    row = new_vms[0]
    if other_vm is not None and row["vm"] == other_vm:
        return False, f"EXCLUDED: VM {row['vm']} reused from other arm"

    for mid_path in mid_paths:
        dm, vm_map = parse_stats(mid_path)
        if dm["evicted"] != d0["evicted"]:
            return False, (
                f"EXCLUDED: evicted changed during mid snapshot {mid_path}"
            )
        if row["vm"] in vm_map and vm_map[row["vm"]]["seq"] != row["seq"]:
            return False, (
                f"EXCLUDED: VM {row['vm']} seq changed "
                f"({vm_map[row['vm']]['seq']} -> {row['seq']})"
            )

    checks = [
        (row["mode"] == "diag", f"mode={row['mode']} != diag"),
        (row["backing"] == 32768, f"backing={row['backing']} != 32768"),
        (
            row["active"] == expected_active,
            f"active={row['active']} != {expected_active}",
        ),
        (sum(row["base_flights"]) > 0, f"base_flights={row['base_flights']} == 0"),
        (sum(row["base_renders"]) > 0, f"base_renders={row['base_renders']} == 0"),
        (row["ext_flights"] == 0, f"ext_flights={row['ext_flights']} != 0"),
        (row["ext_renders"] == 0, f"ext_renders={row['ext_renders']} != 0"),
        (
            row["ext_hw_mask"] == 0,
            f"ext_hw_mask={hex(row['ext_hw_mask'])} != 0x0",
        ),
        (row["scs_flights"] == 0, f"scs_flights={row['scs_flights']} != 0"),
        (row["arm"] == "clean_base", f"arm={row['arm']} != clean_base"),
    ]
    failed = [msg for ok, msg in checks if not ok]

    if dmesg_path is not None:
        expected_row_words = 128 if expected_active == 8192 else 512
        expected_pools = {
            0: (0x70d0000000, 0x70d8000000, 0x70d8400000),
            1: (0x70e0000000, 0x70e8000000, 0x70e8400000),
        }
        dmesg_entries = parse_dmesg(dmesg_path, row["vm"])
        for local, (p0, p1, f1) in expected_pools.items():
            e = dmesg_entries.get(local)
            if e is None:
                failed.append(f"dmesg missing vm={row['vm']} local={local}")
                continue
            if e["hw_slot"] != row["base_hw"][local]:
                failed.append(
                    f"dmesg local={local} hw_slot={e['hw_slot']} != "
                    f"base_hw[{local}]={row['base_hw'][local]}"
                )
            if (e["pool_start"], e["pool_end"], e["freelist_start"],
                    e["freelist_end"]) != (p0, p1, p1, f1):
                failed.append(f"dmesg local={local} unexpected VA range")
            if (e["pool_mib"], e["freelist_kib"], e["records"],
                    e["active_seeds"], e["row_words"], e["shrink"]) != (
                    128, 4096, 0x80000, expected_active,
                    expected_row_words, "false"):
                failed.append(f"dmesg local={local} unexpected diag fields")

    if failed:
        return False, "EXCLUDED: " + "; ".join(failed)

    return True, (
        f"ACCEPTED: vm={row['vm']} seq={row['seq']} mode={row['mode']} "
        f"backing={row['backing']} active={row['active']} "
        f"base_hw={row['base_hw']} base_flights={row['base_flights']} "
        f"base_renders={row['base_renders']} arm={row['arm']}"
    )


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("before", type=Path, help="Pre-arm aurora-g16/stats file")
    ap.add_argument("after", type=Path, help="Post-arm aurora-g16/stats file")
    ap.add_argument(
        "--expected-active",
        type=int,
        choices=[8192, 32768],
        required=True,
        help="Intended active_seeds for this arm (8192 or 32768)",
    )
    ap.add_argument(
        "--other-vm",
        type=int,
        default=None,
        help="VM ID accepted in the other arm (must not be reused)",
    )
    ap.add_argument(
        "--mid",
        type=Path,
        action="append",
        default=[],
        help="Optional intermediate aurora-g16/stats snapshot(s)",
    )
    ap.add_argument(
        "--dmesg",
        type=Path,
        default=None,
        help="Optional dmesg delta file to cross-check vm/VA/hw_slot/shrink",
    )
    args = ap.parse_args()
    try:
        ok, msg = validate_arm(
            args.before,
            args.after,
            args.expected_active,
            other_vm=args.other_vm,
            mid_paths=args.mid,
            dmesg_path=args.dmesg,
        )
    except ValueError as err:
        sys.exit(f"EXCLUDED: {err}")
    print(msg)
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
