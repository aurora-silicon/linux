#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host test: M5 FanBoost partial-failure cleanup, reclaim re-request, and stop.

Compiles production `FanBoost` from drivers/gpu/drm/asahi/g17/thermal.rs
against a mock fan-request backend and verifies:
1. A partly failed budget boost request cleans up immediately and retries
   release on disable if immediate cleanup fails.
2. A partly failed first curve request cleans up immediately and retries
   release on subsequent steps and disable until cleanup succeeds.
3. A boosted fan handed back to the SMC behind the cache is requested again on
   the next governed step.
4. `stop()` releases boosted fans immediately inside the 30 s hold and reports
   a pending release when the SMC refuses until release succeeds.

--mutation drop-budget-release-pending removes the partial-failure cleanup
tracking and must fail the test.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

RUST_HARNESS = r"""
#![allow(dead_code)]

use std::sync::Mutex;

const FAN_HOLD_NS: u64 = 30_000_000_000;
const FAN_CURVE_RELEASE_MC: i32 = 82_000;
const FAN_CURVE_STEP_RPM: u32 = 150;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum FanCall {
    Budget(u32, u32),
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum ReqMode {
    Ok,
    PartialFail,
}

struct MockState {
    enabled: bool,
    fan_boost_enabled: bool,
    fan_curve_enabled: bool,
    budget_req: ReqMode,
    budget_rel_ok: bool,
    budget_owned_mask: u32,
    calls: Vec<FanCall>,
}

impl MockState {
    const fn new() -> Self {
        Self {
            enabled: false,
            fan_boost_enabled: false,
            fan_curve_enabled: true,
            budget_req: ReqMode::Ok,
            budget_rel_ok: true,
            budget_owned_mask: 0,
            calls: Vec::new(),
        }
    }

    fn reset(&mut self) {
        *self = Self::new();
    }
}

static TEST_LOCK: Mutex<()> = Mutex::new(());
static MOCK: Mutex<MockState> = Mutex::new(MockState::new());

fn enabled() -> bool {
    MOCK.lock().unwrap().enabled
}

fn fan_boost_enabled() -> bool {
    MOCK.lock().unwrap().fan_boost_enabled
}

fn fan_curve_enabled() -> bool {
    MOCK.lock().unwrap().fan_curve_enabled
}

fn target_mc() -> Option<i32> {
    Some(90_000)
}

fn fan_curve_permille(temp_mc: i32, target_mc: i32) -> i32 {
    if temp_mc <= 70_000 {
        0
    } else if temp_mc <= target_mc {
        (temp_mc - 70_000) * 660 / (target_mc - 70_000).max(1000)
    } else {
        800
    }
}

fn request_fans(permille: u32, min_step_rpm: u32) -> Option<u32> {
    let mut s = MOCK.lock().unwrap();
    s.calls.push(FanCall::Budget(permille, min_step_rpm));
    if permille == 0 {
        if s.budget_rel_ok {
            s.budget_owned_mask = 0;
            Some(0)
        } else {
            None
        }
    } else {
        match s.budget_req {
            ReqMode::Ok => {
                s.budget_owned_mask = 0b11;
                Some(5000)
            }
            ReqMode::PartialFail => {
                s.budget_owned_mask |= 0b01;
                None
            }
        }
    }
}

FAN_BOOST_BODY

fn take_calls() -> Vec<FanCall> {
    core::mem::take(&mut MOCK.lock().unwrap().calls)
}

#[test]
fn partial_budget_boost_failure_cleans_up_and_retries_until_released() {
    let _guard = TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    {
        let mut s = MOCK.lock().unwrap();
        s.reset();
        s.enabled = true;
        s.fan_boost_enabled = true;
        s.budget_req = ReqMode::PartialFail;
        s.budget_rel_ok = true;
    }

    let mut fans = FanBoost::new();
    fans.apply(true, Some(95_000), 1_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(1000, 0), FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0);
    assert!(!fans.boosted());

    // Fail both the partial budget boost and its immediate cleanup; verify
    // disabling retries cleanup until release succeeds.
    {
        let mut s = MOCK.lock().unwrap();
        s.budget_rel_ok = false;
    }
    fans.apply(true, Some(95_000), 2_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(1000, 0), FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0b01);
    assert!(fans.boosted());

    {
        let mut s = MOCK.lock().unwrap();
        s.enabled = false;
    }
    fans.apply(false, Some(99_000), 3_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0b01);
    assert!(fans.boosted());

    {
        let mut s = MOCK.lock().unwrap();
        s.budget_rel_ok = true;
    }
    fans.apply(false, Some(99_000), 4_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0);
    assert!(!fans.boosted());
}

#[test]
fn partial_first_curve_request_failure_cleans_up_and_retries_until_released() {
    let _guard = TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    {
        let mut s = MOCK.lock().unwrap();
        s.reset();
        s.enabled = true;
        s.fan_boost_enabled = false;
        s.fan_curve_enabled = true;
        s.budget_req = ReqMode::PartialFail;
        s.budget_rel_ok = true;
    }

    let mut fans = FanBoost::new();
    fans.apply(true, Some(95_000), 1_000_000_000);
    let calls = take_calls();
    assert_eq!(calls.len(), 2);
    assert!(matches!(calls[0], FanCall::Budget(p, 0) if p > 0));
    assert_eq!(calls[1], FanCall::Budget(0, 0));
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0);
    assert!(!fans.boosted());

    // Fail immediate cleanup after partial first curve request, then verify
    // both a subsequent budget-mode step and disable retry cleanup first.
    {
        let mut s = MOCK.lock().unwrap();
        s.budget_rel_ok = false;
    }
    fans.apply(true, Some(95_000), 2_000_000_000);
    let calls = take_calls();
    assert_eq!(calls.len(), 2);
    assert!(matches!(calls[0], FanCall::Budget(p, 0) if p > 0));
    assert_eq!(calls[1], FanCall::Budget(0, 0));
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0b01);
    assert!(fans.boosted());

    fans.apply(true, Some(95_000), 3_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0b01);
    assert!(fans.boosted());

    {
        let mut s = MOCK.lock().unwrap();
        s.enabled = false;
    }
    fans.apply(false, Some(99_000), 4_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0b01);
    assert!(fans.boosted());

    {
        let mut s = MOCK.lock().unwrap();
        s.budget_rel_ok = true;
    }
    fans.apply(false, Some(99_000), 5_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0);
    assert!(!fans.boosted());
}

#[test]
fn budget_boost_is_reapplied_after_the_smc_takes_the_fans_back() {
    let _guard = TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    {
        let mut s = MOCK.lock().unwrap();
        s.reset();
        s.enabled = true;
        s.fan_boost_enabled = true;
    }

    let mut fans = FanBoost::new();
    fans.apply(true, Some(99_000), 1_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(1000, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0b11);
    assert!(fans.boosted());

    // Suspend, or the hwmon cell unbound and bound again, hands the fans back
    // to the SMC behind the cache: the next governed step must ask again (a
    // fan already at its maximum keeps it).
    MOCK.lock().unwrap().budget_owned_mask = 0;
    fans.apply(true, Some(99_000), 2_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(1000, FAN_CURVE_STEP_RPM)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0b11);
    assert!(fans.boosted());
    fans.release();
}

#[test]
fn stop_releases_boosted_fans_inside_the_hold_and_reports_a_pending_release() {
    let _guard = TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    {
        let mut s = MOCK.lock().unwrap();
        s.reset();
        s.enabled = true;
        s.fan_boost_enabled = true;
    }

    let mut fans = FanBoost::new();
    fans.apply(true, Some(99_000), 1_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(1000, 0)]);

    // Not busy any more, inside the hold: a normal step keeps the fans boosted.
    fans.apply(false, Some(99_000), 2_000_000_000);
    assert_eq!(take_calls(), vec![]);
    assert!(fans.boosted());

    // The firmware stopped (fault, recovery or unbind): the fans go back at once.
    assert!(!fans.stop());
    assert_eq!(take_calls(), vec![FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0);
    assert!(!fans.boosted());

    // A release the SMC refuses stays pending, so the caller runs again until it lands.
    fans.apply(true, Some(99_000), 3_000_000_000);
    assert_eq!(take_calls(), vec![FanCall::Budget(1000, 0)]);
    MOCK.lock().unwrap().budget_rel_ok = false;
    assert!(fans.stop());
    assert_eq!(take_calls(), vec![FanCall::Budget(0, 0)]);
    MOCK.lock().unwrap().budget_rel_ok = true;
    assert!(!fans.stop());
    assert_eq!(take_calls(), vec![FanCall::Budget(0, 0)]);
    assert_eq!(MOCK.lock().unwrap().budget_owned_mask, 0);
}
"""


def extract_fan_boost(tree, mutation):
    thermal_src = (tree / "drivers/gpu/drm/asahi/g17/thermal.rs").read_text()
    start = thermal_src.index("pub(crate) struct FanBoost {")
    end_marker = (
        "impl Drop for FanBoost {\n"
        "    fn drop(&mut self) {\n"
        "        self.release();\n"
        "    }\n"
        "}"
    )
    end = thermal_src.index(end_marker, start) + len(end_marker)
    body = thermal_src[start:end]

    if mutation == "drop-budget-release-pending":
        body, n1 = re.subn(
            r'if let Some\(rpm\) = self\.set_curve_if_moved\(permille\) \{\n'
            r'\s*self\.curve_rpm = rpm;\n'
            r'\s*self\.budget_release_pending = false;\n'
            r'\s*\} else if self\.curve_rpm == 0 \{\n'
            r'(?:\s*//[^\n]*\n)*'
            r'\s*self\.budget_release_pending = !self\.set_budget\(false\);\n'
            r'\s*\}',
            'if let Some(rpm) = self.set_curve_if_moved(permille) {\n'
            '                self.curve_rpm = rpm;\n'
            '            }',
            body,
        )
        assert n1 == 1, f"mutation {mutation} curve replace failed ({n1})"
        body, n2 = re.subn(
            r'if self\.budget_boosted \{\n'
            r'\s*self\.budget_release_pending = false;\n'
            r'\s*\} else \{\n'
            r'(?:\s*//[^\n]*\n)*'
            r'\s*self\.budget_release_pending = !self\.set_budget\(false\);\n'
            r'\s*\}',
            'if self.budget_boosted {\n'
            '                self.budget_release_pending = false;\n'
            '            }',
            body,
        )
        assert n2 == 1, f"mutation {mutation} boost replace failed ({n2})"
    return body


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--mutation", choices=("drop-budget-release-pending",))
    ap.add_argument("--out", type=Path, help="build directory (default: temporary)")
    args = ap.parse_args()
    out = args.out or Path(tempfile.mkdtemp(prefix="g17-fan-boost-"))
    out.mkdir(parents=True, exist_ok=True)
    src = out / "fan_boost_test.rs"
    binary = out / "fan_boost_test"
    src.write_text(RUST_HARNESS.replace("FAN_BOOST_BODY", extract_fan_boost(ROOT, args.mutation)))
    rustc = os.environ.get("RUSTC", "rustc")
    subprocess.run(
        [rustc, "--edition=2021", "--test", "-Dwarnings", str(src), "-o", str(binary)],
        check=True,
    )
    res = subprocess.run([str(binary)], capture_output=True, text=True)
    if res.stdout:
        print(res.stdout, end="")
    if res.stderr:
        print(res.stderr, end="", file=sys.stderr)
    return res.returncode


if __name__ == "__main__":
    sys.exit(main())
