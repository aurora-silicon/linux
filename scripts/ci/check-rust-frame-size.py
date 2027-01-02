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
from collections import deque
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
    r"^(?:bl|blr|br(?:aa|ab|aaz|abz)?|bc?\.\w+|b|cbn?z|tbn?z|e?ret(?:aa|ab)?)$"
)
INDIRECT_BRANCH_RE = re.compile(r"^br(?:aa|ab|aaz|abz)?$")
BRANCH_TARGET_MNEMONIC_RE = re.compile(r"^(?:bc?\.\w+|b|cbn?z|tbn?z)$")
BRANCH_TARGET_ADDR_RE = re.compile(
    r"^(?:[^,]+,\s*)*(?:0x)?([0-9a-f]+)$",
    re.IGNORECASE,
)
BRANCH_TARGET_LABEL_RE = re.compile(r"^(?:[^,]+,\s*)*([A-Za-z_.][\w.$]*)$")
LABEL_DEF_RE = re.compile(r"^\s*([A-Za-z_.][\w.$]*):\s*(?:(?://|;|#).*)?$")
SYM_OFFSET_RE = re.compile(r"[+-]0x[0-9a-fA-F]+$")
TERMINATOR_RE = re.compile(r"^(?:e?ret(?:aa|ab)?|br(?:aa|ab|aaz|abz)?|b|udf)$")


def parse_imm(match: re.Match[str]) -> int:
    val = int(match.group(1), 0)
    if match.lastindex and match.lastindex >= 2 and match.group(2):
        val <<= 12
    return val


def _parse_instruction(line: str) -> tuple[int | None, str, str, str | None] | None:
    """Parse one objdump or assembly line into (addr, mnemonic, operands, target_sym).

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

    target_sym: str | None = None
    if len(parts) > 1:
        raw_operands = parts[1]
        lt = raw_operands.find("<")
        if lt != -1:
            operands = raw_operands[:lt].strip()
            gt = raw_operands.rfind(">", lt + 1)
            if gt != -1:
                target_sym = SYM_OFFSET_RE.sub("", raw_operands[lt + 1 : gt])
        else:
            operands = raw_operands.strip()
    else:
        operands = ""
    return cur_addr, mnemonic, operands, target_sym


class _FunctionAnalyzer:
    """Track arm64 stack frame depth via bounded per-function CFG propagation."""

    __slots__ = (
        "func_name",
        "in_entry_prologue",
        "entry_prologue_bytes",
        "has_dynamic",
        "_insns",
        "_addr_to_idx",
        "_label_to_idx",
    )

    def __init__(self, func_name: str | None = None) -> None:
        self.func_name = func_name
        self.in_entry_prologue = True
        self.entry_prologue_bytes = 0
        self.has_dynamic = False
        # Compact per-instruction records:
        # (delta, target, is_terminator, is_nop, is_indirect_branch)
        self._insns: list[tuple[int, int | str | None, bool, bool, bool]] = []
        self._addr_to_idx: dict[int, int] = {}
        self._label_to_idx: dict[str, int] = {}

    def feed(self, line: str) -> None:
        raw = line.rstrip()
        if self.func_name is None:
            fm = FUNC_HEADER_RE.match(raw)
            if fm:
                self.func_name = fm.group(1)
                return

        if not INSN_ADDR_RE.match(raw):
            lm = LABEL_DEF_RE.match(raw)
            if lm:
                self._label_to_idx.setdefault(lm.group(1), len(self._insns))
                return

        parsed = _parse_instruction(line)
        if parsed is None:
            return
        cur_addr, mnemonic, operands, target_sym = parsed

        idx = len(self._insns)
        if cur_addr is not None:
            self._addr_to_idx.setdefault(cur_addr, idx)

        if mnemonic == "sub" and DYN_SP_RE.match(operands):
            self.has_dynamic = True

        target: int | str | None = None
        if BRANCH_TARGET_MNEMONIC_RE.match(mnemonic):
            is_internal_sym = (
                self.func_name is None
                or target_sym is None
                or target_sym == self.func_name
                or target_sym.startswith(".L")
            )
            if cur_addr is not None:
                if is_internal_sym:
                    bm = BRANCH_TARGET_ADDR_RE.match(operands)
                    if bm:
                        addr = int(bm.group(1), 16)
                        if addr != cur_addr:
                            target = addr
            else:
                lm = BRANCH_TARGET_LABEL_RE.match(operands)
                if lm:
                    target = lm.group(1)

        if BRANCH_RE.match(mnemonic):
            self.in_entry_prologue = False

        delta = 0
        if mnemonic == "sub":
            m = SUB_SP_IMM_RE.match(operands)
            if m:
                delta = parse_imm(m)
        elif mnemonic in ("stp", "str"):
            m = PRE_DEC_RE.match(operands)
            if m:
                delta = int(m.group(1), 0)
        elif mnemonic == "add":
            m = ADD_SP_IMM_RE.match(operands)
            if m:
                delta = -parse_imm(m)
        elif mnemonic in ("ldp", "ldr"):
            m = POST_INC_RE.match(operands)
            if m:
                delta = -int(m.group(1), 0)

        if delta > 0 and self.in_entry_prologue:
            self.entry_prologue_bytes += delta
        elif delta < 0:
            self.in_entry_prologue = False

        is_terminator = bool(TERMINATOR_RE.match(mnemonic))
        if is_terminator:
            self.in_entry_prologue = False
        is_indirect = bool(INDIRECT_BRANCH_RE.match(mnemonic))

        self._insns.append(
            (delta, target, is_terminator, mnemonic == "nop", is_indirect)
        )

    def result(self) -> tuple[int, bool]:
        insns = self._insns
        n = len(insns)
        if n == 0:
            return 0, self.has_dynamic

        addr_to_idx = self._addr_to_idx
        label_to_idx = self._label_to_idx
        in_depth: list[int | None] = [None] * n
        path_len = [0] * n
        in_queue = [False] * n
        queue: deque[int] = deque()
        max_depth = 0
        indirect_seed = self.entry_prologue_bytes
        unbounded = False

        def propagate(start_idx: int, start_depth: int) -> bool:
            nonlocal max_depth, indirect_seed
            prev_start = in_depth[start_idx]
            if prev_start is not None and start_depth <= prev_start:
                return True
            in_depth[start_idx] = start_depth
            path_len[start_idx] = 0
            if not in_queue[start_idx]:
                queue.append(start_idx)
                in_queue[start_idx] = True

            while queue:
                i = queue.popleft()
                in_queue[i] = False
                cur = in_depth[i]
                assert cur is not None

                delta, target, is_terminator, _, is_indirect = insns[i]
                out = cur + delta
                if out < 0:
                    out = 0
                if cur > max_depth:
                    max_depth = cur
                if out > max_depth:
                    max_depth = out
                if is_indirect and out > indirect_seed:
                    indirect_seed = out

                succ1 = i + 1 if (not is_terminator and i + 1 < n) else -1
                succ2 = -1
                if isinstance(target, int):
                    t_idx = addr_to_idx.get(target)
                elif isinstance(target, str):
                    t_idx = label_to_idx.get(target)
                else:
                    t_idx = None
                if (
                    t_idx is not None
                    and 0 <= t_idx < n
                    and t_idx != i
                    and t_idx != succ1
                ):
                    succ2 = t_idx

                next_len = 0 if out == 0 else path_len[i] + 1
                for j in (succ1, succ2):
                    if j < 0:
                        continue
                    prev = in_depth[j]
                    if prev is None or out > prev:
                        if prev is not None and next_len >= n:
                            # A strictly increasing stack-depth path of length >= N
                            # must revisit a node with higher depth: stack-growing cycle.
                            return False
                        in_depth[j] = out
                        path_len[j] = next_len
                        if not in_queue[j]:
                            queue.append(j)
                            in_queue[j] = True
            return True

        if not propagate(0, 0):
            unbounded = True
        else:
            # Conservatively scan unreachable/indirect blocks (e.g. jump tables or
            # unaddressed assembly snippets after a terminator) from the live
            # indirect-branch depth (at least entry prologue depth).
            seeded_roots: list[int] = []
            for k in range(n):
                if in_depth[k] is None and not insns[k][3]:
                    prev_seed = indirect_seed
                    if not propagate(k, indirect_seed):
                        unbounded = True
                        break
                    if indirect_seed > prev_seed:
                        target_seed = indirect_seed
                        for root in seeded_roots:
                            if not propagate(root, target_seed):
                                unbounded = True
                                break
                        if unbounded:
                            break
                    seeded_roots.append(k)

        return max(self.entry_prologue_bytes, max_depth), (self.has_dynamic or unbounded)


def analyze_function(
    lines: Iterable[str], func_name: str | None = None
) -> tuple[int, bool]:
    """Return (max_frame_bytes, has_dynamic_sp) for one disassembled arm64 function."""
    analyzer = _FunctionAnalyzer(func_name=func_name)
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
            analyzer = _FunctionAnalyzer(func_name=cur_name)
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
                f"FAIL: {path}: dynamic or unbounded stack allocation in {name}",
                file=sys.stderr,
            )
            failed = True

    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
