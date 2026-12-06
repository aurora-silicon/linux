#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host test verifying M5 render pair host-port submissions hold off core gating.

Verifies:
1. `submit_m5_render_pair()` (`g17/mod.rs`) and `write_m5_render_pair()` (`g17/port.rs`)
   both call `submit_m5_work_held` (never ungated `submit_m5_work`) strictly between
   `commit_accounting()?` and `publish_inner()`.
2. `Firmware::advance_m5_render_pair()` (`g17/mod.rs`) and
   `Port::advance_m5_render_pair()` (`g17/port.rs`) both call `submit_m5_work_held`
   (never ungated `submit_m5_work`) strictly between `commit_accounting()?` and the
   post-MMIO `m5_host_powered()` check.
3. `submit_m5_work_held()` (`regs.rs`) sets `G17_GATING_HOLD` in `G17_GATING_CONTROL`,
   reads `G17_GATING_CONTROL` back, executes `write_m5_submission`, clears
   `G17_GATING_HOLD`, and reads `G17_GATING_CONTROL` back.
"""
import argparse
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ASAHI = ROOT / "drivers/gpu/drm/asahi"


def item(source, signature):
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    begin = source.index("{", start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def ordered_ok(source, *parts):
    at = -1
    for part in parts:
        if source.count(part) != 1:
            return False
        idx = source.index(part)
        if idx <= at:
            return False
        at = idx
    return True


def check(cond, msg):
    if not cond:
        print(f"Assertion failed: {msg}", file=sys.stderr)
        sys.exit(1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mutation", default=None)
    args = ap.parse_args()

    mod_src = (ASAHI / "g17/mod.rs").read_text()
    port_src = (ASAHI / "g17/port.rs").read_text()
    regs_src = (ASAHI / "regs.rs").read_text()

    submit_pair = item(mod_src, "fn submit_m5_render_pair(")
    write_pair = item(port_src, "pub(super) fn write_m5_render_pair(")
    advance_mod = item(mod_src, "fn advance_m5_render_pair(")
    advance_port = item(port_src, "pub(super) fn advance_m5_render_pair(")
    work_held = item(regs_src, "pub(crate) fn submit_m5_work_held(")

    if args.mutation == "ungated-device-mutex-render":
        submit_pair = submit_pair.replace("submit_m5_work_held(", "submit_m5_work(", 1)
    elif args.mutation == "ungated-direct-render":
        write_pair = write_pair.replace("submit_m5_work_held(", "submit_m5_work(", 1)
    elif args.mutation == "ungated-device-mutex-advance":
        advance_mod = advance_mod.replace("submit_m5_work_held(", "submit_m5_work(", 1)
    elif args.mutation == "ungated-direct-advance":
        advance_port = advance_port.replace("submit_m5_work_held(", "submit_m5_work(", 1)
    elif args.mutation == "gating-after-submit":
        work_held = work_held.replace(
            "view.try_write32(gating | G17_GATING_HOLD, G17_GATING_CONTROL)?;",
            "",
            1,
        )
    elif args.mutation is not None:
        raise SystemExit(f"unknown mutation: {args.mutation}")

    check("submit_m5_work(" not in submit_pair, "submit_m5_render_pair must not use ungated submit_m5_work")
    check(
        ordered_ok(
            submit_pair,
            "commit_accounting()?;",
            "self.bridge.regs.submit_m5_work_held(submission)?;",
            "publish_inner();",
        ),
        "submit_m5_render_pair must call submit_m5_work_held between commit_accounting and publish_inner",
    )

    check("submit_m5_work(" not in write_pair, "write_m5_render_pair must not use ungated submit_m5_work")
    check(
        ordered_ok(
            write_pair,
            "commit_accounting()?;",
            "regs.submit_m5_work_held(&submission)?;",
            "publish_inner();",
        ),
        "write_m5_render_pair must call submit_m5_work_held between commit_accounting and publish_inner",
    )

    check("submit_m5_work(" not in advance_mod, "Firmware::advance_m5_render_pair must not use ungated submit_m5_work")
    check(
        ordered_ok(
            advance_mod,
            "commit_accounting()?;",
            "self.bridge.regs.submit_m5_work_held(&submission)?;",
            "let powered = self.bridge.regs.m5_host_powered()?;",
        ),
        "Firmware::advance_m5_render_pair must call submit_m5_work_held between commit_accounting and m5_host_powered",
    )

    check("submit_m5_work(" not in advance_port, "Port::advance_m5_render_pair must not use ungated submit_m5_work")
    check(
        ordered_ok(
            advance_port,
            "commit_accounting()?;",
            "regs.submit_m5_work_held(&submission)?;",
            "let powered = regs.m5_host_powered()?;",
        ),
        "Port::advance_m5_render_pair must call submit_m5_work_held between commit_accounting and m5_host_powered",
    )

    check(
        ordered_ok(
            work_held,
            "view.try_write32(gating | G17_GATING_HOLD, G17_GATING_CONTROL)?;",
            "let result = Self::write_m5_submission(&*sgx, submission);",
            "view.try_write32(gating & !G17_GATING_HOLD, G17_GATING_CONTROL)?;",
        ),
        "submit_m5_work_held must hold G17_GATING_HOLD across write_m5_submission",
    )

    print("ok g17-m5-render-gating-hold-tests")
    return 0


if __name__ == "__main__":
    sys.exit(main())
