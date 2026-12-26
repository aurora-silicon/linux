#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check arm64 object files for Rust/C functions exceeding a stack frame limit.

CONFIG_FRAME_WARN enforces a per-function stack frame ceiling for C translation
units, but rustc does not implement -Wframe-larger-than=. This script inspects
arm64 disassembly from llvm-objdump and fails when any function allocates a
stack frame larger than --max-bytes or performs dynamic stack allocation.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys


FUNC_HEADER_RE = re.compile(r"^[0-9a-f]+ <(.+)>:$")
SUB_SP_IMM_RE = re.compile(
    r"\bsub\s+sp,\s+sp,\s+#(0x[0-9a-f]+|\d+)(?:,\s+lsl\s+#(12))?\b"
)
ADD_SP_IMM_RE = re.compile(
    r"\badd\s+sp,\s+sp,\s+#(0x[0-9a-f]+|\d+)(?:,\s+lsl\s+#(12))?\b"
)
PRE_DEC_RE = re.compile(r"\b(?:stp|str)\s+.*,\s+\[sp,\s+#-(0x[0-9a-f]+|\d+)\]!")
POST_INC_RE = re.compile(r"\b(?:ldp|ldr)\s+.*,\s+\[sp\],\s+#(0x[0-9a-f]+|\d+)\b")
DYN_SP_RE = re.compile(r"\bsub\s+sp,\s+sp,\s+[xw]\d+\b")
BRANCH_RE = re.compile(r"\b(?:bl|blr|b|b\.\w+|cbz|cbnz|tbz|tbnz|ret)\b")
RET_RE = re.compile(r"\bret\b")


def parse_imm(match: re.Match[str]) -> int:
    val = int(match.group(1), 0)
    if match.lastindex and match.lastindex >= 2 and match.group(2):
        val <<= 12
    return val


def analyze_function(lines: list[str]) -> tuple[int, bool]:
    """Return (max_frame_bytes, has_dynamic_sp) for one disassembled arm64 function."""
    in_prologue = True
    prologue_bytes = 0
    cur_depth = 0
    max_depth = 0
    has_dynamic = False

    for line in lines:
        if DYN_SP_RE.search(line):
            has_dynamic = True
        if BRANCH_RE.search(line):
            in_prologue = False

        sub = 0
        m = SUB_SP_IMM_RE.search(line)
        if m:
            sub = parse_imm(m)
        else:
            m = PRE_DEC_RE.search(line)
            if m:
                sub = int(m.group(1), 0)

        if sub:
            if in_prologue:
                prologue_bytes += sub
            cur_depth += sub
            if cur_depth > max_depth:
                max_depth = cur_depth
            continue

        add = 0
        m = ADD_SP_IMM_RE.search(line)
        if m:
            add = parse_imm(m)
        else:
            m = POST_INC_RE.search(line)
            if m:
                add = int(m.group(1), 0)

        if add:
            cur_depth = max(0, cur_depth - add)

        if RET_RE.search(line):
            cur_depth = 0

    return max(prologue_bytes, max_depth), has_dynamic


def scan_object(objdump: str, path: str) -> tuple[dict[str, int], list[str]]:
    out = subprocess.check_output(
        [objdump, "-d", "--demangle", path],
        text=True,
    )
    frames: dict[str, int] = {}
    dynamic: list[str] = []
    cur_name: str | None = None
    cur_lines: list[str] = []

    for line in out.splitlines():
        m = FUNC_HEADER_RE.match(line)
        if m:
            if cur_name is not None:
                size, is_dyn = analyze_function(cur_lines)
                frames[cur_name] = max(frames.get(cur_name, 0), size)
                if is_dyn:
                    dynamic.append(cur_name)
            cur_name = m.group(1)
            cur_lines = []
        elif cur_name is not None:
            cur_lines.append(line)

    if cur_name is not None:
        size, is_dyn = analyze_function(cur_lines)
        frames[cur_name] = max(frames.get(cur_name, 0), size)
        if is_dyn:
            dynamic.append(cur_name)

    return frames, dynamic


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--max-bytes",
        type=int,
        default=2048,
        help="Maximum allowed stack frame size in bytes (default: 2048)",
    )
    parser.add_argument(
        "--objdump",
        default="llvm-objdump",
        help="Disassembler executable (default: llvm-objdump)",
    )
    parser.add_argument(
        "--top",
        type=int,
        default=10,
        help="Print the N largest frames per object (default: 10)",
    )
    parser.add_argument("objects", nargs="+", help="arm64 .o or .ko files to inspect")
    args = parser.parse_args()

    failed = False
    for path in args.objects:
        frames, dynamic = scan_object(args.objdump, path)
        if not frames:
            print(f"ERROR: no functions found in {path}", file=sys.stderr)
            failed = True
            continue

        ranked = sorted(frames.items(), key=lambda item: (-item[1], item[0]))
        max_name, max_size = ranked[0]
        over = [(name, size) for name, size in ranked if size > args.max_bytes]

        print(
            f"{path}: {len(frames)} functions, max frame {max_size} B ({max_name}), "
            f"limit {args.max_bytes} B"
        )
        for name, size in ranked[: args.top]:
            print(f"  {size:5d} B  {name}")

        for name, size in over:
            print(
                f"FAIL: {path}: stack frame {size} B exceeds {args.max_bytes} B limit: {name}",
                file=sys.stderr,
            )
            failed = True

        for name in dynamic:
            print(
                f"FAIL: {path}: dynamic stack allocation in {name}",
                file=sys.stderr,
            )
            failed = True

    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
