#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Unit tests for scripts/ci/check-rust-frame-size.py."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True

SCRIPT = Path(__file__).resolve().with_name("check-rust-frame-size.py")


def _load_module():
    spec = importlib.util.spec_from_file_location("check_rust_frame_size", SCRIPT)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


MOD = _load_module()


def _make_fake_objdump(directory: Path, name: str, body: str) -> Path:
    path = directory / name
    path.write_text(f"#!{sys.executable}\n{body}\n", encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


class AnalyzeFunctionTests(unittest.TestCase):
    def test_normal_single_prologue_and_epilogue(self) -> None:
        lines = [
            "       0: d10103ff\tsub\tsp, sp, #0x40",
            "       4: a9bf7bfd\tstp\tx29, x30, [sp, #-0x10]!",
            "       8: 94000000\tbl\t0x8 <helper>",
            "       c: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      10: 910103ff\tadd\tsp, sp, #0x40",
            "      14: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (80, False))

    def test_shifted_immediate_and_dynamic_sp(self) -> None:
        lines = [
            "       0: d14007ff\tsub\tsp, sp, #0x1, lsl #12",
            "       4: d10043ff\tsub\tsp, sp, #0x10",
            "       8: cb2863ff\tsub\tsp, sp, x8",
            "       c: 910043ff\tadd\tsp, sp, #0x10",
            "      10: 914007ff\tadd\tsp, sp, #0x1, lsl #12",
            "      14: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (4112, True))

    def test_shrink_wrapped_early_ret_before_prologue(self) -> None:
        lines = [
            "       0: b5000060\tcbnz\tx0, 0xc <func+0xc>",
            "       4: 52800000\tmov\tw0, #0x0",
            "       8: d65f03c0\tret",
            "       c: d10203ff\tsub\tsp, sp, #0x80",
            "      10: a9bf7bfd\tstp\tx29, x30, [sp, #-0x10]!",
            "      14: 94000000\tbl\t0x14 <work>",
            "      18: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      1c: 910203ff\tadd\tsp, sp, #0x80",
            "      20: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (144, False))

    def test_shrink_wrapped_early_ret_before_prologue_no_addrs(self) -> None:
        lines = [
            "\tcbnz\tx0, .Lbody",
            "\tmov\tw0, #0",
            "\tret",
            "\tsub\tsp, sp, #128",
            "\tstp\tx29, x30, [sp, #-16]!",
            "\tbl\twork",
            "\tldp\tx29, x30, [sp], #16",
            "\tadd\tsp, sp, #128",
            "\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (144, False))

    def test_two_independent_shrink_wrapped_paths_do_not_overcount(self) -> None:
        lines = [
            "       0: b4000100\tcbz\tx0, 0x20 <func+0x20>",
            "       4: d10103ff\tsub\tsp, sp, #0x40",
            "       8: a9bf7bfd\tstp\tx29, x30, [sp, #-0x10]!",
            "       c: 94000000\tbl\t0xc <fast_work>",
            "      10: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      14: 910103ff\tadd\tsp, sp, #0x40",
            "      18: d65f03c0\tret",
            "      20: d10203ff\tsub\tsp, sp, #0x80",
            "      24: a9bf7bfd\tstp\tx29, x30, [sp, #-0x10]!",
            "      28: 94000000\tbl\t0x28 <slow_work>",
            "      2c: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      30: 910203ff\tadd\tsp, sp, #0x80",
            "      34: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (144, False))

    def test_early_epilogue_ret_then_cold_block_stack_ops(self) -> None:
        lines = [
            "       0: d11003ff\tsub\tsp, sp, #0x400",
            "       4: a9bf7bfd\tstp\tx29, x30, [sp, #-0x10]!",
            "       8: b40000a0\tcbz\tx0, 0x1c <func+0x1c>",
            "       c: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      10: 911003ff\tadd\tsp, sp, #0x400",
            "      14: d65f03c0\tret",
            "      18: 00000000\t.word\t0x00000000",
            "      1c: d11803ff\tsub\tsp, sp, #0x600",
            "      20: 94000000\tbl\t0x20 <cold_path>",
            "      24: 911803ff\tadd\tsp, sp, #0x600",
            "      28: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      2c: 911003ff\tadd\tsp, sp, #0x400",
            "      30: d65f03c0\tret",
        ]
        # 1024 + 16 (prologue) + 1536 (cold block) = 2576
        self.assertEqual(MOD.analyze_function(lines), (2576, False))

    def test_early_epilogue_ret_then_cold_block_no_addrs(self) -> None:
        lines = [
            "\tsub\tsp, sp, #1024",
            "\tstp\tx29, x30, [sp, #-16]!",
            "\tcbz\tx0, .Lcold",
            "\tldp\tx29, x30, [sp], #16",
            "\tadd\tsp, sp, #1024",
            "\tret",
            "\tsub\tsp, sp, #1536",
            "\tbl\tcold_path",
            "\tadd\tsp, sp, #1536",
            "\tldp\tx29, x30, [sp], #16",
            "\tadd\tsp, sp, #1024",
            "\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (2576, False))

    def test_early_epilogue_ret_then_second_epilogue_ret(self) -> None:
        lines = [
            "       0: d11003ff\tsub\tsp, sp, #0x400",
            "       4: a9bf7bfd\tstp\tx29, x30, [sp, #-0x10]!",
            "       8: b40000a0\tcbz\tx0, 0x1c <func+0x1c>",
            "       c: 52800020\tmov\tw0, #0x1",
            "      10: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      14: 911003ff\tadd\tsp, sp, #0x400",
            "      18: d65f03c0\tret",
            "      1c: 52800000\tmov\tw0, #0x0",
            "      20: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      24: 911003ff\tadd\tsp, sp, #0x400",
            "      28: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (1040, False))

    def test_tail_call_epilogue_and_pac_ret_preserve_cold_depth(self) -> None:
        lines = [
            "       0: d10403ff\tsub\tsp, sp, #0x100",
            "       4: b40000a0\tcbz\tx0, 0x18 <func+0x18>",
            "       8: 910403ff\tadd\tsp, sp, #0x100",
            "       c: 14000000\tb\t0xc <tail_callee>",
            "      18: d10203ff\tsub\tsp, sp, #0x80",
            "      1c: 94000000\tbl\t0x1c <slow>",
            "      20: 910203ff\tadd\tsp, sp, #0x80",
            "      24: 910403ff\tadd\tsp, sp, #0x100",
            "      28: d65f0bff\tretaa",
        ]
        self.assertEqual(MOD.analyze_function(lines), (384, False))

    def test_shrink_wrapped_prologue_then_early_ret_then_cold_block(self) -> None:
        lines = [
            "       0: b5000060\tcbnz\tx0, 0xc <func+0xc>",
            "       4: 52800000\tmov\tw0, #0x0",
            "       8: d65f03c0\tret",
            "       c: d11003ff\tsub\tsp, sp, #0x400",
            "      10: b4000081\tcbz\tx1, 0x20 <func+0x20>",
            "      14: 911003ff\tadd\tsp, sp, #0x400",
            "      18: d65f03c0\tret",
            "      20: d11803ff\tsub\tsp, sp, #0x600",
            "      24: 94000000\tbl\t0x24 <cold>",
            "      28: 911803ff\tadd\tsp, sp, #0x600",
            "      2c: 911003ff\tadd\tsp, sp, #0x400",
            "      30: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (2560, False))

    def test_post_ret_nop_alignment_padding_and_ellipsis_preserve_target(self) -> None:
        lines = [
            "Disassembly of section .text:",
            "       0: d11003ff\tsub\tsp, sp, #0x400",
            "       4: a9bf7bfd\tstp\tx29, x30, [sp, #-0x10]!",
            "       8: b4000100\tcbz\tx0, 0x28 <func+0x28>",
            "       c: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      10: 911003ff\tadd\tsp, sp, #0x400",
            "      14: d65f03c0\tret",
            "      18: d503201f\tnop",
            "      1c: d503201f\tnop",
            "\t...",
            "      28: d11803ff\tsub\tsp, sp, #0x600",
            "      2c: 94000000\tbl\t0x2c <cold_path>",
            "      30: 911803ff\tadd\tsp, sp, #0x600",
            "      34: a8c17bfd\tldp\tx29, x30, [sp], #0x10",
            "      38: 911003ff\tadd\tsp, sp, #0x400",
            "      3c: d65f03c0\tret",
        ]
        # 1024 + 16 (prologue) + 1536 (cold block) = 2576
        self.assertEqual(MOD.analyze_function(lines), (2576, False))

    def test_noreturn_panic_block_restores_branch_target_depth(self) -> None:
        lines = [
            "       0: d11003ff\tsub\tsp, sp, #0x400",
            "       4: b40000a0\tcbz\tx0, 0x18 <func+0x18>",
            "       8: 911003ff\tadd\tsp, sp, #0x400",
            "       c: 94000000\tbl\t0xc <core::panicking::panic>",
            "      18: d11803ff\tsub\tsp, sp, #0x600",
            "      1c: 94000000\tbl\t0x1c <cold_path>",
            "      20: 911803ff\tadd\tsp, sp, #0x600",
            "      24: 911003ff\tadd\tsp, sp, #0x400",
            "      28: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (2560, False))

    def test_udf_trap_block_restores_branch_target_depth(self) -> None:
        lines = [
            "       0: d11003ff\tsub\tsp, sp, #0x400",
            "       4: b40000a0\tcbz\tx0, 0x18 <func+0x18>",
            "       8: 911003ff\tadd\tsp, sp, #0x400",
            "       c: 00000000\tudf\t#0x0",
            "      10: d503201f\tnop",
            "      18: d11803ff\tsub\tsp, sp, #0x600",
            "      1c: 911803ff\tadd\tsp, sp, #0x600",
            "      20: 911003ff\tadd\tsp, sp, #0x400",
            "      24: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (2560, False))

    def test_brk_warn_on_fallthrough_preserves_cur_depth(self) -> None:
        lines = [
            "       0: d11003ff\tsub\tsp, sp, #0x400",
            "       4: b4000100\tcbz\tx0, 0x24 <func+0x24>",
            "       8: d10403ff\tsub\tsp, sp, #0x100",
            "       c: d4210000\tbrk\t#0x800",
            "      10: d10803ff\tsub\tsp, sp, #0x200",
            "      14: 910803ff\tadd\tsp, sp, #0x200",
            "      18: 910403ff\tadd\tsp, sp, #0x100",
            "      1c: 911003ff\tadd\tsp, sp, #0x400",
            "      20: d65f03c0\tret",
            "      24: 911003ff\tadd\tsp, sp, #0x400",
            "      28: d65f03c0\tret",
        ]
        # 1024 + 256 + 512 = 1792; brk must not reset cur_depth to entry prologue
        self.assertEqual(MOD.analyze_function(lines), (1792, False))

    def test_multiple_branches_to_same_target_use_max_depth(self) -> None:
        lines = [
            "       0: d10403ff\tsub\tsp, sp, #0x100",
            "       4: b4000100\tcbz\tx0, 0x24 <func+0x24>",
            "       8: d10403ff\tsub\tsp, sp, #0x100",
            "       c: b40000c1\tcbz\tx1, 0x24 <func+0x24>",
            "      10: 910803ff\tadd\tsp, sp, #0x200",
            "      14: d65f03c0\tret",
            "      24: d10203ff\tsub\tsp, sp, #0x80",
            "      28: 910a03ff\tadd\tsp, sp, #0x280",
            "      2c: d65f03c0\tret",
        ]
        # max(0x100, 0x200) + 0x80 = 0x280 (640)
        self.assertEqual(MOD.analyze_function(lines), (640, False))

    def test_live_fallthrough_join_preserves_deeper_stack_depth(self) -> None:
        lines = [
            "0000000000000000 <live_fallthrough_join>:",
            "       0: d10803ff\tsub\tsp, sp, #0x200",
            "       4: b4000060\tcbz\tx0, 0x10 <live_fallthrough_join+0x10>",
            "       8: d11003ff\tsub\tsp, sp, #0x400",
            "       c: 94000000\tbl\t0xc <work>",
            "      10: d11003ff\tsub\tsp, sp, #0x400",
            "      14: 94000000\tbl\t0x14 <join_work>",
            "      18: 911003ff\tadd\tsp, sp, #0x400",
            "      1c: 911803ff\tadd\tsp, sp, #0x600",
            "      20: d65f03c0\tret",
        ]
        # 512 (entry) + 1024 (live fallthrough) + 1024 (join block) = 2560 B;
        # overwriting with the shallower branch target (512 B) would undercount
        # as 1536 B and falsely pass a 2048 B limit.
        frames, dynamic = MOD.scan_lines(lines)
        self.assertEqual(frames, {"live_fallthrough_join": 2560})
        self.assertEqual(dynamic, [])

    def test_symbol_annotations_and_comments_do_not_trigger_false_matches(self) -> None:
        lines = [
            "       0: d10403ff\tsub\tsp, sp, #0x100",
            "       4: 90000000\tadrp\tx0, 0x0 <aurora::hdcp::ret::check+0x0> // ret b br",
            "       8: d10403ff\tsub\tsp, sp, #0x100",
            "       c: b4000100\tcbz\tx0, 0x2c <aurora::hdcp::ret::check+0x2c> // ret b br",
            "      10: d10203ff\tsub\tsp, sp, #0x80",
            "      14: 94000000\tbl\t0x14 <aurora::hdcp::ret::check+0xc> // ret b br",
            "      18: d10203ff\tsub\tsp, sp, #0x80",
            "      1c: 910c03ff\tadd\tsp, sp, #0x300",
            "      20: d65f03c0\tret",
            "      2c: d10103ff\tsub\tsp, sp, #0x40",
            "      30: 910903ff\tadd\tsp, sp, #0x240",
            "      34: d65f03c0\tret",
        ]
        # 0x100 + 0x100 (still in entry prologue across adrp) + 0x80 + 0x80 = 0x300 (768)
        self.assertEqual(MOD.analyze_function(lines), (768, False))

    def test_backward_prologue_edge_propagates_frame_depth(self) -> None:
        lines = [
            "0000000000000000 <backward>:",
            "       0: 14000005\tb\t0x14 <backward+0x14>",
            "       4: d11003ff\tsub\tsp, sp, #0x400",
            "       8: 911003ff\tadd\tsp, sp, #0x400",
            "       c: 911803ff\tadd\tsp, sp, #0x600",
            "      10: d65f03c0\tret",
            "      14: d11803ff\tsub\tsp, sp, #0x600",
            "      18: 17fffffb\tb\t0x4 <backward+0x4>",
        ]
        # 1536 (prologue at 0x14) + 1024 (body at 0x4) = 2560 B
        frames, dynamic = MOD.scan_lines(lines)
        self.assertEqual(frames, {"backward": 2560})
        self.assertEqual(dynamic, [])

    def test_balanced_backward_loop_converges_without_false_positive(self) -> None:
        lines = [
            "       0: d10103ff\tsub\tsp, sp, #0x40",
            "       4: d10083ff\tsub\tsp, sp, #0x20",
            "       8: 910083ff\tadd\tsp, sp, #0x20",
            "       c: b5ffffc0\tcbnz\tx0, 0x4 <loop+0x4>",
            "      10: 54ffffa1\tb.ne\t0x4 <loop+0x4>",
            "      14: 910103ff\tadd\tsp, sp, #0x40",
            "      18: d65f03c0\tret",
        ]
        # 64 (outer) + 32 (balanced loop body) = 96 B; converges cleanly
        self.assertEqual(MOD.analyze_function(lines), (96, False))

    def test_non_convergent_stack_growing_loop_fails_closed(self) -> None:
        lines = [
            "       0: d10103ff\tsub\tsp, sp, #0x40",
            "       4: b5ffffe0\tcbnz\tx0, 0x0 <growing_loop>",
            "       8: d65f03c0\tret",
        ]
        size, is_dynamic = MOD.analyze_function(lines)
        self.assertGreaterEqual(size, 64)
        self.assertTrue(is_dynamic)

    def test_rotated_balanced_jump_table_loop_does_not_false_positive(self) -> None:
        lines = [
            "       0: d61f0100\tbr\tx8",
            "       4: 910003e0\tmov\tx0, sp",
            "       8: 94000000\tbl\t0x8 <helper>",
            "       c: 910083ff\tadd\tsp, sp, #0x20",
            "      10: b4000081\tcbz\tx1, 0x20 <rot_loop+0x20>",
            "      14: d10083ff\tsub\tsp, sp, #0x20",
            "      18: 17fffffb\tb\t0x4 <rot_loop+0x4>",
            "      20: d65f03c0\tret",
        ]
        self.assertEqual(MOD.analyze_function(lines), (32, False))

    def test_shrink_wrapped_indirect_jump_table_propagates_live_frame(self) -> None:
        lines = [
            "       0: b40000e0\tcbz\tx0, 0x1c <jt+0x1c>",
            "       4: d11003ff\tsub\tsp, sp, #0x400",
            "       8: d61f0100\tbr\tx8",
            "       c: d11803ff\tsub\tsp, sp, #0x600",
            "      10: 911803ff\tadd\tsp, sp, #0x600",
            "      14: 911003ff\tadd\tsp, sp, #0x400",
            "      18: d65f03c0\tret",
            "      1c: d65f03c0\tret",
        ]
        # 1024 (live at br x8) + 1536 (jump-table arm) = 2560 B
        self.assertEqual(MOD.analyze_function(lines), (2560, False))

    def test_nested_indirect_jump_table_reseeds_earlier_arm(self) -> None:
        lines = [
            "       0: b4000180\tcbz\tx0, 0x30 <nested+0x30>",
            "       4: d10403ff\tsub\tsp, sp, #0x100",
            "       8: d61f0100\tbr\tx8",
            "       c: d10c03ff\tsub\tsp, sp, #0x300",
            "      10: 910c03ff\tadd\tsp, sp, #0x300",
            "      14: 910803ff\tadd\tsp, sp, #0x200",
            "      18: 910403ff\tadd\tsp, sp, #0x100",
            "      1c: d65f03c0\tret",
            "      20: d10803ff\tsub\tsp, sp, #0x200",
            "      24: d61f0120\tbr\tx9",
            "      30: d65f03c0\tret",
        ]
        # 256 (outer br x8) + 512 (arm at 0x20 br x9) + 768 (arm at 0xc) = 1536 B
        self.assertEqual(MOD.analyze_function(lines), (1536, False))

    def test_indirect_tail_call_after_epilogue_does_not_overcount(self) -> None:
        lines = [
            "       0: d10103ff\tsub\tsp, sp, #0x40",
            "       4: 910103ff\tadd\tsp, sp, #0x40",
            "       8: d61f0200\tbr\tx16",
        ]
        self.assertEqual(MOD.analyze_function(lines), (64, False))

    def test_symbolic_label_backward_prologue_propagates_frame_depth(self) -> None:
        lines = [
            "\tb\t.Lalloc",
            ".Lbody:",
            "\tsub\tsp, sp, #0x400",
            "\tadd\tsp, sp, #0x400",
            "\tadd\tsp, sp, #0x600",
            "\tret",
            ".Lalloc:",
            "\tsub\tsp, sp, #0x600",
            "\tb\t.Lbody",
        ]
        # 1536 (.Lalloc) + 1024 (.Lbody) = 2560 B
        self.assertEqual(MOD.analyze_function(lines), (2560, False))

    def test_unlinked_external_tail_call_reloc_placeholder_ignored(self) -> None:
        lines = [
            "0000000000000000 <caller>:",
            "       0: d10103ff\tsub\tsp, sp, #0x40",
            "       4: 910103ff\tadd\tsp, sp, #0x40",
            "       8: 14000000\tb\t0x0 <external_tail_callee>",
            "000000000000000c <caller_noreturn>:",
            "       0: d10103ff\tsub\tsp, sp, #0x40",
            "       4: 14000000\tb\t0x0 <external_noreturn>",
        ]
        frames, dynamic = MOD.scan_lines(lines)
        self.assertEqual(frames, {"caller": 64, "caller_noreturn": 64})
        self.assertEqual(dynamic, [])


class StreamingAndFailureTests(unittest.TestCase):
    def test_nonzero_objdump_exit_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake = _make_fake_objdump(
                tmp_path,
                "fake-objdump-fail",
                (
                    "import sys\n"
                    "print('0000000000000000 <ok_fn>:')\n"
                    "print('       0: d10043ff\\tsub\\tsp, sp, #0x10')\n"
                    "print('       4: 910043ff\\tadd\\tsp, sp, #0x10')\n"
                    "print('       8: d65f03c0\\tret')\n"
                    "sys.stdout.flush()\n"
                    "sys.stderr.write('truncated object\\n' * 8192)\n"
                    "sys.exit(2)\n"
                ),
            )

            with self.assertRaises(subprocess.CalledProcessError) as ctx:
                MOD.scan_object(str(fake), "dummy.o")
            self.assertEqual(ctx.exception.returncode, 2)
            self.assertIn("truncated object", ctx.exception.stderr)

            res = subprocess.run(
                [sys.executable, "-I", str(SCRIPT), "--objdump", str(fake), "dummy.o"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn("exit 2", res.stderr)
            self.assertIn("truncated object", res.stderr)

    def test_cli_detects_cold_block_frame_overflow(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake = _make_fake_objdump(
                tmp_path,
                "fake-objdump-overflow",
                (
                    "print('0000000000000000 <big_cold>:')\n"
                    "print('       0: d11003ff\\tsub\\tsp, sp, #0x400')\n"
                    "print('       4: b4000080\\tcbz\\tx0, 0x14 <big_cold+0x14>')\n"
                    "print('       8: 911003ff\\tadd\\tsp, sp, #0x400')\n"
                    "print('       c: d65f03c0\\tret')\n"
                    "print('      14: d11803ff\\tsub\\tsp, sp, #0x600')\n"
                    "print('      18: 911803ff\\tadd\\tsp, sp, #0x600')\n"
                    "print('      1c: 911003ff\\tadd\\tsp, sp, #0x400')\n"
                    "print('      20: d65f03c0\\tret')\n"
                ),
            )
            res = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(SCRIPT),
                    "--max-bytes",
                    "2048",
                    "--objdump",
                    str(fake),
                    "dummy.o",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn("2560 B", res.stdout)
            self.assertIn("exceeds 2048 B limit: big_cold", res.stderr)

    def test_cli_fails_closed_on_live_fallthrough_join_overflow(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake = _make_fake_objdump(
                tmp_path,
                "fake-objdump-fallthrough-join",
                (
                    "print('0000000000000000 <live_fallthrough_join>:')\n"
                    "print('       0: d10803ff\\tsub\\tsp, sp, #0x200')\n"
                    "print('       4: b4000060\\tcbz\\tx0, 0x10 <live_fallthrough_join+0x10>')\n"
                    "print('       8: d11003ff\\tsub\\tsp, sp, #0x400')\n"
                    "print('       c: 94000000\\tbl\\t0xc <work>')\n"
                    "print('      10: d11003ff\\tsub\\tsp, sp, #0x400')\n"
                    "print('      14: 94000000\\tbl\\t0x14 <join_work>')\n"
                    "print('      18: 911003ff\\tadd\\tsp, sp, #0x400')\n"
                    "print('      1c: 911803ff\\tadd\\tsp, sp, #0x600')\n"
                    "print('      20: d65f03c0\\tret')\n"
                ),
            )
            res = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(SCRIPT),
                    "--max-bytes",
                    "2048",
                    "--objdump",
                    str(fake),
                    "dummy.o",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn("2560 B", res.stdout)
            self.assertIn("exceeds 2048 B limit: live_fallthrough_join", res.stderr)

    def test_cli_fails_closed_on_backward_prologue_overflow(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake = _make_fake_objdump(
                tmp_path,
                "fake-objdump-backward-prologue",
                (
                    "print('0000000000000000 <backward>:')\n"
                    "print('       0: 14000005\\tb\\t0x14 <backward+0x14>')\n"
                    "print('       4: d11003ff\\tsub\\tsp, sp, #0x400')\n"
                    "print('       8: 911003ff\\tadd\\tsp, sp, #0x400')\n"
                    "print('       c: 911803ff\\tadd\\tsp, sp, #0x600')\n"
                    "print('      10: d65f03c0\\tret')\n"
                    "print('      14: d11803ff\\tsub\\tsp, sp, #0x600')\n"
                    "print('      18: 17fffffb\\tb\\t0x4 <backward+0x4>')\n"
                ),
            )
            res = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(SCRIPT),
                    "--max-bytes",
                    "2048",
                    "--objdump",
                    str(fake),
                    "dummy.o",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn("2560 B", res.stdout)
            self.assertIn("exceeds 2048 B limit: backward", res.stderr)

    def test_cli_fails_closed_on_stack_growing_loop(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake = _make_fake_objdump(
                tmp_path,
                "fake-objdump-growing-loop",
                (
                    "print('0000000000000000 <growing_loop>:')\n"
                    "print('       0: d10103ff\\tsub\\tsp, sp, #0x40')\n"
                    "print('       4: b5ffffe0\\tcbnz\\tx0, 0x0 <growing_loop>')\n"
                    "print('       8: d65f03c0\\tret')\n"
                ),
            )
            res = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(SCRIPT),
                    "--max-bytes",
                    "2048",
                    "--objdump",
                    str(fake),
                    "dummy.o",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn(
                "dynamic or unbounded stack allocation in growing_loop",
                res.stderr,
            )

    def test_cli_fails_closed_on_shrink_wrapped_indirect_jump_table(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake = _make_fake_objdump(
                tmp_path,
                "fake-objdump-shrink-wrapped-br",
                (
                    "print('0000000000000000 <shrink_wrapped_jt>:')\n"
                    "print('       0: b40000e0\\tcbz\\tx0, 0x1c <shrink_wrapped_jt+0x1c>')\n"
                    "print('       4: d11003ff\\tsub\\tsp, sp, #0x400')\n"
                    "print('       8: d61f0100\\tbr\\tx8')\n"
                    "print('       c: d11803ff\\tsub\\tsp, sp, #0x600')\n"
                    "print('      10: 911803ff\\tadd\\tsp, sp, #0x600')\n"
                    "print('      14: 911003ff\\tadd\\tsp, sp, #0x400')\n"
                    "print('      18: d65f03c0\\tret')\n"
                    "print('      1c: d65f03c0\\tret')\n"
                ),
            )
            res = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(SCRIPT),
                    "--max-bytes",
                    "2048",
                    "--objdump",
                    str(fake),
                    "dummy.o",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn("2560 B", res.stdout)
            self.assertIn("exceeds 2048 B limit: shrink_wrapped_jt", res.stderr)

    def test_streaming_large_output_succeeds(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake = _make_fake_objdump(
                tmp_path,
                "fake-objdump-stream",
                (
                    "import sys\n"
                    "out = sys.stdout.write\n"
                    "for i in range(500):\n"
                    "    out(f'{i * 64:016x} <fn_{i}>:\\n')\n"
                    "    out('       0: d10103ff\\tsub\\tsp, sp, #0x40\\n')\n"
                    "    for j in range(18):\n"
                    "        out(f'      {4 + j * 4:x}: d503201f\\tnop\\n')\n"
                    "    out('      50: 910103ff\\tadd\\tsp, sp, #0x40\\n')\n"
                    "    out('      54: d65f03c0\\tret\\n')\n"
                ),
            )
            frames, dynamic = MOD.scan_object(str(fake), "dummy.o")
            self.assertEqual(len(frames), 500)
            self.assertEqual(max(frames.values()), 64)
            self.assertEqual(dynamic, [])


if __name__ == "__main__":
    unittest.main()
