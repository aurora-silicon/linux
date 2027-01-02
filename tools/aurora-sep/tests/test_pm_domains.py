# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Synthetic controls for the production SEP power-domain lifetime code."""

from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]


def function(source, name):
    match = re.search(r"^(?:static )?(?:int|void) " + name + r"\([^;]*?\)\n\{",
                      source, re.M | re.S)
    if match is None:
        raise AssertionError(name)
    end = source.index("{", match.start()) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


# The retained-domain controls originate in the public fd13ba30ec15 host
# harness. Keep only SEP stubs here; no device access or per-machine input.
PREFIX = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
typedef uint32_t u32;
#define PD_FLAG_DEV_LINK_ON 1
struct device { bool syscore; void *of_node; };
struct dev_pm_domain_list { unsigned num_pds; struct device **pd_devs; };
struct dev_pm_domain_attach_data { unsigned pd_flags; };
static int domain_count, attach_error, action_error;
static unsigned attach_calls;
static struct device pd0, pd1;
static struct device *pd_devices[] = { &pd0, &pd1 };
static struct dev_pm_domain_list domains = { 2, pd_devices };
static void (*cleanup)(void *);
static void *cleanup_data;
static int of_count_phandle_with_args(void *n, const char *a, const char *b)
{ return domain_count; }
static int devm_pm_domain_attach_list(struct device *d,
        struct dev_pm_domain_attach_data *a, struct dev_pm_domain_list **l)
{
    attach_calls++;
    assert(a->pd_flags == PD_FLAG_DEV_LINK_ON);
    *l = &domains;
    return attach_error;
}
static void dev_pm_syscore_device(struct device *d, bool v) { d->syscore = v; }
static int devm_add_action_or_reset(struct device *d, void (*f)(void *), void *p)
{
    if (action_error) { f(p); return action_error; }
    cleanup = f;
    cleanup_data = p;
    return 0;
}
"""

MAIN = r"""
int main(void)
{
    struct device d = {0};
    domain_count = -ENOENT;
    assert(!sep_pm_keep_domains(&d) && !attach_calls);
    domain_count = -EINVAL;
    assert(sep_pm_keep_domains(&d) == -EINVAL && !attach_calls);
    domain_count = 0;
    assert(!sep_pm_keep_domains(&d) && !attach_calls);
    domain_count = 1;
    assert(!sep_pm_keep_domains(&d) && !attach_calls);
    domain_count = 2;
    attach_error = -EAGAIN;
    assert(sep_pm_keep_domains(&d) == -EAGAIN && !pd0.syscore);
    attach_error = 0;
    assert(!sep_pm_keep_domains(&d) && pd0.syscore && pd1.syscore && cleanup);
    cleanup(cleanup_data);
    assert(!pd0.syscore && !pd1.syscore);
    action_error = -ENOMEM;
    assert(sep_pm_keep_domains(&d) == -ENOMEM && !pd0.syscore && !pd1.syscore);
    return 0;
}
"""


class PowerDomainTest(unittest.TestCase):
    def test_production_domain_admission_and_cleanup(self):
        source = (ROOT / "drivers/soc/apple/pm_shim.c").read_text()
        program = PREFIX + function(source, "sep_pm_release_domains")
        program += function(source, "sep_pm_keep_domains") + MAIN
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "control.c").write_text(program)
            subprocess.run(["cc", "-std=gnu11", str(path / "control.c"),
                            "-o", str(path / "control")], check=True,
                           capture_output=True)
            subprocess.run([str(path / "control")], check=True,
                           capture_output=True)


def extract_rust_fn(source, name):
    match = re.search(
        r"^[ \t]*(?:pub(?:\([^)]*\))? )?(?:unsafe )?(?:extern \"C\" )?fn "
        + re.escape(name)
        + r"\b[^{;]*\{",
        source,
        re.M,
    )
    if match is None:
        raise AssertionError(f"missing function: {name}")
    start = source.index("{", match.start())
    end, depth = start + 1, 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


def extract_rust_item(source, start_marker, end_marker):
    start = source.index(start_marker)
    end = source.index(end_marker, start)
    return source[start:end]


VETO_RUST_HARNESS = r"""
#![allow(dead_code, unused_imports, unused_variables)]
use std::cell::Cell;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::{Acquire, Relaxed}};

const PHASE_ATTACH: u32 = 0;
const PHASE_EXCHANGE: u32 = 1;
const PHASE_READY: u32 = 2;

macro_rules! dev_info_ratelimited { ($($a:tt)*) => {{}}; }

mod proto {
    pub const EP_CONTROL: u8 = 0;
}

mod pm {
    use std::cell::Cell;

    thread_local! {
        pub static PLATFORM_COMMIT: Cell<bool> = const { Cell::new(true) };
    }

    pub(crate) fn platform_commit() -> bool {
        PLATFORM_COMMIT.with(|v| v.get())
    }

    SLEEP_GATE
    DEEP_SLEEP_UNREADY
}

struct SepData {
    dev: (),
    shutting_down: AtomicBool,
    registered: AtomicBool,
    phase: AtomicU32,
    has_control: Cell<bool>,
    sleep_at_suspend: AtomicBool,
    sleep_unanswered: AtomicBool,
    gate: Cell<pm::SleepGate>,
    silent_result: Cell<bool>,
    silent_calls: Cell<u32>,
}

impl SepData {
    fn new_ready() -> Self {
        Self {
            dev: (),
            shutting_down: AtomicBool::new(false),
            registered: AtomicBool::new(true),
            phase: AtomicU32::new(PHASE_READY),
            has_control: Cell::new(true),
            sleep_at_suspend: AtomicBool::new(false),
            sleep_unanswered: AtomicBool::new(false),
            gate: Cell::new(pm::SleepGate::Open),
            silent_result: Cell::new(false),
            silent_calls: Cell::new(0),
        }
    }

    fn endpoint_present(&self, ep: u8) -> bool {
        assert_eq!(ep, proto::EP_CONTROL);
        self.has_control.get()
    }

    fn sleep_gate(&self) -> pm::SleepGate {
        self.gate.get()
    }

    fn silent_before_sleep(&self) -> bool {
        self.silent_calls.set(self.silent_calls.get() + 1);
        self.silent_result.get()
    }

    DEEP_SLEEP_VETOED
}

#[test]
fn unready_states_veto_without_probing_enclave() {
    pm::PLATFORM_COMMIT.with(|v| v.set(true));

    for setup in 0..7 {
        let sep = SepData::new_ready();
        match setup {
            0 => sep.registered.store(false, Relaxed),
            1 => sep.phase.store(PHASE_ATTACH, Relaxed),
            2 => sep.phase.store(PHASE_EXCHANGE, Relaxed),
            3 => sep.has_control.set(false),
            4 => sep.shutting_down.store(true, Relaxed),
            5 => sep.gate.set(pm::SleepGate::Lost),
            _ => sep.gate.set(pm::SleepGate::Draining),
        }
        assert!(sep.deep_sleep_vetoed(), "case {setup} must veto deep sleep");
        assert_eq!(sep.silent_calls.get(), 0, "case {setup} must not probe NOP");
    }
}

#[test]
fn ready_open_delegates_to_silent_probe() {
    pm::PLATFORM_COMMIT.with(|v| v.set(true));

    let sep = SepData::new_ready();
    assert!(!sep.deep_sleep_vetoed());
    assert_eq!(sep.silent_calls.get(), 1);

    sep.silent_result.set(true);
    assert!(sep.deep_sleep_vetoed());
    assert_eq!(sep.silent_calls.get(), 2);
}

#[test]
fn at_suspend_preserves_already_gated_lost_and_vetoes_unanswered() {
    pm::PLATFORM_COMMIT.with(|v| v.set(false));

    let sep = SepData::new_ready();
    sep.gate.set(pm::SleepGate::Lost);
    sep.sleep_at_suspend.store(true, Relaxed);
    assert!(!sep.deep_sleep_vetoed());
    assert_eq!(sep.silent_calls.get(), 1);

    sep.sleep_at_suspend.store(false, Relaxed);
    assert!(sep.deep_sleep_vetoed());
    assert_eq!(sep.silent_calls.get(), 1);

    let sep2 = SepData::new_ready();
    sep2.sleep_unanswered.store(true, Relaxed);
    assert!(sep2.deep_sleep_vetoed());
    assert_eq!(sep2.silent_calls.get(), 0);
}
"""


class PmBringupVetoTest(unittest.TestCase):
    def test_production_deep_sleep_veto_logic(self):
        pm_src = (ROOT / "drivers/soc/apple/pm.rs").read_text()
        sep_pm_src = (ROOT / "drivers/soc/apple/sep_pm.rs").read_text()

        sleep_gate = extract_rust_item(
            pm_src,
            "#[derive(Clone, Copy, Debug, PartialEq, Eq)]\npub(crate) enum SleepGate",
            "/// Stages `request`",
        )
        deep_sleep_unready = extract_rust_item(
            pm_src,
            "#[derive(Clone, Copy, Debug)]\npub(crate) struct DeepSleepState",
            "/// Whether a request ended without the answer",
        )
        deep_sleep_vetoed = extract_rust_fn(sep_pm_src, "deep_sleep_vetoed")

        program = (
            VETO_RUST_HARNESS.replace("SLEEP_GATE", sleep_gate)
            .replace("DEEP_SLEEP_UNREADY", deep_sleep_unready)
            .replace("DEEP_SLEEP_VETOED", deep_sleep_vetoed)
        )
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            src = path / "veto.rs"
            binary = path / "veto"
            src.write_text(program)
            res = subprocess.run(
                ["rustc", "--edition=2021", "--test", str(src), "-o", str(binary)],
                text=True,
                capture_output=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(binary)], text=True, capture_output=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_veto_hook_and_freezable_settle_wiring(self):
        pm_src = (ROOT / "drivers/soc/apple/pm.rs").read_text()
        bringup_src = (ROOT / "drivers/soc/apple/sep_bringup.rs").read_text()

        pm_silent = extract_rust_fn(pm_src, "pm_silent")
        self.assertIn("SepData::deep_sleep_vetoed", pm_silent)

        arm_settle = extract_rust_fn(bringup_src, "arm_settle_after")
        self.assertIn("workqueue::system_freezable()", arm_settle)
        self.assertNotIn("workqueue::system_dfl()", arm_settle)


if __name__ == "__main__":
    unittest.main()
