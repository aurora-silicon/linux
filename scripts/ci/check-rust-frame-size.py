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
from collections.abc import Iterable
import re
import subprocess
import sys
import tempfile


FUNC_HEADER_RE = re.compile(r"^[0-9a-f]+ <(.+)>:$")
INSN_ADDR_RE = re.compile(r"^\s*([0-9a-fA-F]+):(?:\s+(.*))?$")
RAW_BYTES_RE = re.compile(
    r"^(?:(?:[0-9a-fA-F]{2}\s+)+|[0-9a-fA-F]{8}\s+|[0-9a-fA-F]{16}\s+"
    r"|[0-9a-fA-F]{4}\s+(?=\.(?:short|hword)\b)"
    r"|[0-9a-fA-F]{2}\s+(?=\.byte\b))"
)
DATA_DIR_RE = re.compile(r"^\.(?:word|short|byte|xword|quad)$")
SUB_SP_IMM_RE = re.compile(
    r"^sp,\s*sp,\s*#(0x[0-9a-f]+|\d+)(?:,\s*lsl\s*#(12))?$",
    re.IGNORECASE,
)
ADD_SP_IMM_RE = re.compile(
    r"^sp,\s*sp,\s*#(0x[0-9a-f]+|\d+)(?:,\s*lsl\s*#(12))?$",
    re.IGNORECASE,
)
PRE_DEC_RE = re.compile(
    r"^.+,\s*\[sp,\s*#-(0x[0-9a-f]+|\d+)\]!$",
    re.IGNORECASE,
)
POST_INC_RE = re.compile(
    r"^.+,\s*\[sp\],\s*#(0x[0-9a-f]+|\d+)$",
    re.IGNORECASE,
)
DYN_SP_RE = re.compile(r"^sp,\s*sp,\s*[xw]\d+\b", re.IGNORECASE)
BRANCH_RE = re.compile(
    r"^(?:bl|blr|br(?:aa|ab|aaz|abz)?|b(?:\.\w+)?|cbn?z|tbn?z|ret(?:aa|ab)?)$"
)
BRANCH_TARGET_MNEMONIC_RE = re.compile(r"^(?:b(?:\.\w+)?|cbn?z|tbn?z)$")
BRANCH_TARGET_ADDR_RE = re.compile(
    r"^(?:[^,]+,\s*)*(?:0x)?([0-9a-f]+)$",
    re.IGNORECASE,
)
TERMINATOR_RE = re.compile(r"^(?:ret(?:aa|ab)?|br(?:aa|ab|aaz|abz)?|b|udf)$")


def parse_imm(match: re.Match[str]) -> int:
    val = int(match.group(1), 0)
    if match.lastindex and match.lastindex >= 2 and match.group(2):
        val <<= 12
    return val


def _parse_instruction(line: str) -> tuple[int | None, str, str] | None:
    """Parse one objdump or assembly line into (addr, mnemonic, operands).

    Returns None for blank lines, section headers, zero-run ellipses, inline
    data directives, and other non-instruction objdump output.
    """
    raw = line.rstrip()
    stripped = raw.strip()
    if not stripped or stripped == "...":
        return None

    addr_m = INSN_ADDR_RE.match(raw)
    if addr_m:
        cur_addr: int | None = int(addr_m.group(1), 16)
        rest = (addr_m.group(2) or "").strip()
        if not rest or rest.startswith("file format"):
            return None
        rest = RAW_BYTES_RE.sub("", rest, count=1).strip()
    else:
        if not raw[0].isspace():
            return None
        cur_addr = None
        rest = stripped

    rest = rest.split("//", 1)[0].strip()
    if not rest or rest.startswith((";", "#", "<")):
        return None

    parts = rest.split(None, 1)
    mnemonic = parts[0].lower()
    if mnemonic.endswith(":") or DATA_DIR_RE.match(mnemonic):
        return None

    operands = parts[1].split("<", 1)[0].strip() if len(parts) > 1 else ""
    return cur_addr, mnemonic, operands


class _FunctionAnalyzer:
    """Incrementally track arm64 stack frame depth across basic blocks."""

    __slots__ = (
        "in_entry_prologue",
        "entry_prologue_bytes",
        "cur_depth",
        "max_depth",
        "has_dynamic",
        "after_terminator",
        "target_depths",
    )

    def __init__(self) -> None:
        self.in_entry_prologue = True
        self.entry_prologue_bytes = 0
        self.cur_depth = 0
        self.max_depth = 0
        self.has_dynamic = False
        self.after_terminator = False
        self.target_depths: dict[int, int] = {}

    def feed(self, line: str) -> None:
        parsed = _parse_instruction(line)
        if parsed is None:
            return
        cur_addr, mnemonic, operands = parsed

        if cur_addr is not None and cur_addr in self.target_depths:
            incoming = self.target_depths[cur_addr]
            self.cur_depth = (
                incoming
                if self.after_terminator
                else max(self.cur_depth, incoming)
            )
            self.after_terminator = False
            self.in_entry_prologue = False
        elif self.after_terminator:
            if mnemonic == "nop":
                return
            self.cur_depth = self.entry_prologue_bytes
            self.after_terminator = False

        if mnemonic == "sub" and DYN_SP_RE.match(operands):
            self.has_dynamic = True

        if cur_addr is not None and BRANCH_TARGET_MNEMONIC_RE.match(mnemonic):
            bm = BRANCH_TARGET_ADDR_RE.match(operands)
            if bm:
                target_addr = int(bm.group(1), 16)
                if target_addr > cur_addr:
                    self.target_depths[target_addr] = max(
                        self.target_depths.get(target_addr, 0), self.cur_depth
                    )

        if BRANCH_RE.match(mnemonic):
            self.in_entry_prologue = False

        sub = 0
        if mnemonic == "sub":
            m = SUB_SP_IMM_RE.match(operands)
            if m:
                sub = parse_imm(m)
        elif mnemonic in ("stp", "str"):
            m = PRE_DEC_RE.match(operands)
            if m:
                sub = int(m.group(1), 0)

        if sub:
            if self.in_entry_prologue:
                self.entry_prologue_bytes += sub
            self.cur_depth += sub
            if self.cur_depth > self.max_depth:
                self.max_depth = self.cur_depth
            return

        add = 0
        if mnemonic == "add":
            m = ADD_SP_IMM_RE.match(operands)
            if m:
                add = parse_imm(m)
        elif mnemonic in ("ldp", "ldr"):
            m = POST_INC_RE.match(operands)
            if m:
                add = int(m.group(1), 0)

        if add:
            self.in_entry_prologue = False
            self.cur_depth = max(0, self.cur_depth - add)

        if TERMINATOR_RE.match(mnemonic):
            self.in_entry_prologue = False
            self.after_terminator = True

    def result(self) -> tuple[int, bool]:
        return max(self.entry_prologue_bytes, self.max_depth), self.has_dynamic


def analyze_function(lines: Iterable[str]) -> tuple[int, bool]:
    """Return (max_frame_bytes, has_dynamic_sp) for one disassembled arm64 function."""
    analyzer = _FunctionAnalyzer()
    for line in lines:
        analyzer.feed(line)
    return analyzer.result()


def scan_lines(lines: Iterable[str]) -> tuple[dict[str, int], list[str]]:
    """Stream disassembly lines and compute per-function peak stack frame sizes."""
    frames: dict[str, int] = {}
    dynamic: list[str] = []
    cur_name: str | None = None
    analyzer: _FunctionAnalyzer | None = None

    for line in lines:
        m = FUNC_HEADER_RE.match(line)
        if m:
            if cur_name is not None and analyzer is not None:
                size, is_dyn = analyzer.result()
                frames[cur_name] = max(frames.get(cur_name, 0), size)
                if is_dyn:
                    dynamic.append(cur_name)
            cur_name = m.group(1)
            analyzer = _FunctionAnalyzer()
        elif analyzer is not None:
            analyzer.feed(line)

    if cur_name is not None and analyzer is not None:
        size, is_dyn = analyzer.result()
        frames[cur_name] = max(frames.get(cur_name, 0), size)
        if is_dyn:
            dynamic.append(cur_name)

    return frames, dynamic


def scan_object(objdump: str, path: str) -> tuple[dict[str, int], list[str]]:
    cmd = [objdump, "-d", "--demangle", path]
    with tempfile.TemporaryFile(
        mode="w+t", encoding="utf-8", errors="replace"
    ) as stderr_file:
        proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=stderr_file,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        assert proc.stdout is not None
        try:
            frames, dynamic = scan_lines(proc.stdout)
        except BaseException:
            proc.kill()
            proc.wait()
            raise
        finally:
            proc.stdout.close()

        rc = proc.wait()
        if rc != 0:
            stderr_file.seek(0)
            stderr_text = stderr_file.read().strip()
            raise subprocess.CalledProcessError(rc, cmd, stderr=stderr_text)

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
        try:
            frames, dynamic = scan_object(args.objdump, path)
        except subprocess.CalledProcessError as exc:
            msg = f"ERROR: {args.objdump} failed for {path} (exit {exc.returncode})"
            if exc.stderr:
                msg = f"{msg}: {exc.stderr}"
            print(msg, file=sys.stderr)
            failed = True
            continue
        except OSError as exc:
            print(f"ERROR: failed to execute {args.objdump}: {exc}", file=sys.stderr)
            failed = True
            continue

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
