#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Compile and execute G18 qualified telemetry (agx_stats / fdinfo) host tests."""

import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def extract_block(text: str, marker: str) -> str:
    start = text.index(marker)
    idx = text.index("{", start) + 1
    depth = 1
    while depth:
        depth += (text[idx] == "{") - (text[idx] == "}")
        idx += 1
    return text[start:idx]


def extract_j873_perf_states(initdata_text: str) -> list[int]:
    m = re.search(
        r"pub\(crate\)\s+const\s+J873_GPU_PERF_STATES:\s*\[\(u32,\s*u32\);\s*\d+\]\s*=\s*\[(.*?)\];",
        initdata_text,
        re.S,
    )
    if not m:
        raise RuntimeError("J873_GPU_PERF_STATES missing in g18/fw/initdata.rs")
    pairs = re.findall(r"\(\s*(\d+)\s*,\s*\d+\s*\)", m.group(1))
    if not pairs:
        raise RuntimeError("No entries parsed from J873_GPU_PERF_STATES")
    return [int(mhz) for mhz in pairs]


def extract_j873_num_perf_states(initdata_text: str) -> int:
    m = re.search(
        r"pub\(crate\)\s+const\s+J873_GPU_NUM_PERF_STATES:\s*u32\s*=\s*(\d+);",
        initdata_text,
    )
    if not m:
        raise RuntimeError("J873_GPU_NUM_PERF_STATES missing in g18/fw/initdata.rs")
    return int(m.group(1))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--mutation",
        choices=(
            "drop-26b123-protocol",
            "admit-26a428-pstate",
            "drop-register-qualified",
            "drop-stats-snapshot",
            "drop-detach-clear",
            "drop-suspend-guard",
            "drop-util-unsupported",
        ),
    )
    args = ap.parse_args()

    driver_text = (ROOT / "drivers/gpu/drm/asahi/driver.rs").read_text()
    drm_text = (ROOT / "drivers/gpu/drm/asahi/g18/drm.rs").read_text()
    g18_stats_text = (ROOT / "drivers/gpu/drm/asahi/g18/stats.rs").read_text()
    g17_stats_text = (ROOT / "drivers/gpu/drm/asahi/g17/stats.rs").read_text()
    initdata_text = (ROOT / "drivers/gpu/drm/asahi/g18/fw/initdata.rs").read_text()
    telemetry_path = ROOT / "drivers/gpu/drm/asahi/g17/telemetry.rs"

    if args.mutation == "drop-26b123-protocol":
        mutated = g18_stats_text.replace(
            "RootProfile::J873G18G26B123 => PSTATE_ONLY,",
            "RootProfile::J873G18G26B123 => Protocol::NONE,",
            1,
        )
        assert mutated != g18_stats_text
        g18_stats_text = mutated
    elif args.mutation == "admit-26a428-pstate":
        mutated = g18_stats_text.replace(
            "_ => Protocol::NONE,",
            "_ => PSTATE_ONLY,",
            1,
        )
        assert mutated != g18_stats_text
        g18_stats_text = mutated
    elif args.mutation == "drop-register-qualified":
        probe = extract_block(driver_text, "pub(crate) fn probe_g18")
        mutated_probe = probe.replace(
            "crate::sysfs_exports::register_qualified(",
            "crate::sysfs_exports::register(",
            1,
        )
        assert mutated_probe != probe
        driver_text = driver_text.replace(probe, mutated_probe, 1)
    elif args.mutation == "drop-stats-snapshot":
        impl_gpu = extract_block(drm_text, "impl gpu::Gpu for G18DrmGpu")
        mutated_impl = impl_gpu.replace(
            "fn stats_snapshot(&self) -> Option<Arc<stats::StatsSnapshot>> { self.stats.clone() }",
            "fn stats_snapshot(&self) -> Option<Arc<stats::StatsSnapshot>> { None }",
            1,
        )
        assert mutated_impl != impl_gpu
        drm_text = drm_text.replace(impl_gpu, mutated_impl, 1)
    elif args.mutation == "drop-detach-clear":
        detach = extract_block(g18_stats_text, "pub(crate) fn detach")
        mutated_detach = detach.replace("inner.rings = [None, None];", "", 1)
        assert mutated_detach != detach
        g18_stats_text = g18_stats_text.replace(detach, mutated_detach, 1)
    elif args.mutation == "drop-suspend-guard":
        drain = extract_block(g18_stats_text, "fn drain_role")
        mutated_drain = drain.replace("self.suspended || ", "", 1)
        assert mutated_drain != drain
        g18_stats_text = g18_stats_text.replace(drain, mutated_drain, 1)
    elif args.mutation == "drop-util-unsupported":
        read_fn = extract_block(g18_stats_text, "fn read_qualified")
        mutated_read = read_fn.replace("view.util_status = UNSUPPORTED;", "", 1)
        assert mutated_read != read_fn
        g18_stats_text = g18_stats_text.replace(read_fn, mutated_read, 1)

    probe_g18 = extract_block(driver_text, "pub(crate) fn probe_g18")
    impl_gpu = extract_block(drm_text, "impl gpu::Gpu for G18DrmGpu")
    pstate_only = extract_block(g18_stats_text, "pub(crate) const PSTATE_ONLY:") + ";"
    pstate_only = pstate_only.replace(": Protocol =", ": telemetry::Protocol =").replace(
        "= Protocol {", "= telemetry::Protocol {"
    )
    proto_fn = extract_block(g18_stats_text, "pub(crate) const fn protocol_for_profile")
    proto_fn = proto_fn.replace("Protocol::", "telemetry::Protocol::").replace(
        "-> Protocol", "-> telemetry::Protocol"
    )
    detach_fn = extract_block(g18_stats_text, "pub(crate) fn detach")
    drain_fn = extract_block(g18_stats_text, "fn drain_role")
    read_fn = extract_block(g18_stats_text, "fn read_qualified")

    state_freqs_struct = extract_block(g17_stats_text, "pub(crate) struct StateFrequencies")
    state_freqs_impl = extract_block(g17_stats_text, "impl StateFrequencies")
    reports_pstate_fn = extract_block(g17_stats_text, "pub(crate) const fn reports_pstate")
    qualify_fn = extract_block(g17_stats_text, "pub(crate) fn qualify")
    qualify_fn = qualify_fn.replace("super::telemetry::", "telemetry::")
    reports_pstate_fn = reports_pstate_fn.replace("super::telemetry::", "telemetry::")

    j873_mhz = extract_j873_perf_states(initdata_text)
    j873_num = extract_j873_num_perf_states(initdata_text)

    has_register_qualified = "crate::sysfs_exports::register_qualified(" in probe_g18
    has_stats_snapshot = "self.stats.clone()" in impl_gpu
    has_detach_clear = "inner.rings = [None, None];" in detach_fn and "inner.invalidate();" in detach_fn
    has_suspend_guard = "self.suspended || self.crashed" in drain_fn
    has_util_unsupported = (
        "view.util_status = UNSUPPORTED;" in read_fn
        and "0x13" not in drain_fn.split("let max_word = match tag")[1]
    )

    mhz_literal = ", ".join(str(x) for x in j873_mhz[: j873_num + 1])

    rust_src = f"""
#![allow(dead_code)]
#[path = "{telemetry_path}"]
mod telemetry;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum RootProfile {{
    J873G18G26A428,
    J873G18G26B123,
}}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
{state_freqs_struct}

{state_freqs_impl}

{reports_pstate_fn}

{qualify_fn}

{pstate_only}

{proto_fn}

fn main() {{
    assert!({str(has_register_qualified).lower()}, "probe_g18 must call sysfs_exports::register_qualified");
    assert!({str(has_stats_snapshot).lower()}, "G18DrmGpu::stats_snapshot must return self.stats.clone()");
    assert!({str(has_detach_clear).lower()}, "G18Stats::detach must clear ring pointers and invalidate telemetry");
    assert!({str(has_suspend_guard).lower()}, "G18StatsInner::drain_role must guard self.suspended");
    assert!({str(has_util_unsupported).lower()}, "G18Stats must fail closed on zero-filled tag-0x13 utilisation");

    let j873_mhz: [u32; {j873_num + 1}] = [{mhz_literal}];
    let freqs = StateFrequencies::new(j873_mhz.iter().copied())
        .expect("J873 14 states fit in StateFrequencies");
    assert_eq!(freqs.max_pstate(), {j873_num});
    assert_eq!(freqs.hz(0), None);
    assert_eq!(freqs.hz(1), Some(u64::from(j873_mhz[1]) * 1_000_000));
    assert_eq!(freqs.hz({j873_num}), Some(u64::from(j873_mhz[{j873_num}]) * 1_000_000));
    assert_eq!(freqs.hz({j873_num + 1}), None);
    assert_eq!(freqs.max_hz(), Some(1_735_000_000));

    let proto_b123 = protocol_for_profile(RootProfile::J873G18G26B123);
    assert!(proto_b123.reports_pstate(), "26B123 must report pstate");
    assert_eq!(proto_b123.util_period_ticks, 0, "26B123 does not emit tag-0x13 utilisation");
    let proto_a428 = protocol_for_profile(RootProfile::J873G18G26A428);
    assert!(!proto_a428.reports_pstate(), "unmeasured 26A428 must fail closed");

    const AGE: u64 = 16_000_000;
    let mut t = telemetry::Telemetry::new(proto_b123, freqs.max_pstate());

    // Performance state interval (0x19) + report (0x1b) at S13 (1735 MHz).
    let mut interval = [0u32; 18];
    interval[0] = 0x19;
    interval[1] = 0x1163_870c;
    t.record(&interval, 9_000_000, AGE);

    let mut state = [0u32; 18];
    state[0] = 0x1b;
    state[1] = {j873_num};
    state[3] = {j873_num};
    t.record(&state, 9_000_000, AGE);

    let mut view = qualify(proto_b123, t.read(9_000_000, AGE));
    assert_eq!(view.pstate_status, telemetry::VALID);
    assert_eq!(view.pstate, {j873_num});
    assert_eq!(view.busy_status, telemetry::UNSUPPORTED);
    view.achieved_frequency_hz = freqs.hz(view.pstate).unwrap_or(0);
    assert_eq!(view.achieved_frequency_hz, 1_735_000_000);

    // Out-of-range pstate (14 > max_pstate 13) must be rejected.
    state[1] = {j873_num + 1};
    state[3] = {j873_num + 1};
    t.record(&state, 9_500_000, AGE);
    assert_eq!(qualify(proto_b123, t.read(9_500_000, AGE)).pstate_status, telemetry::UNAVAILABLE);

    // Suspend/recovery invalidates pstate.
    state[1] = 1;
    state[3] = 1;
    t.record(&state, 9_600_000, AGE);
    assert_eq!(qualify(proto_b123, t.read(9_600_000, AGE)).pstate, 1);
    t.invalidate();
    let invalidated = qualify(proto_b123, t.read(9_600_001, AGE));
    assert_eq!(invalidated.pstate_status, telemetry::STALE);

    // Unmeasured 26A428 fails closed on pstate and busy_ns.
    let t_a428 = telemetry::Telemetry::new(proto_a428, freqs.max_pstate());
    let view_a428 = qualify(proto_a428, t_a428.read(0, AGE));
    assert_eq!(view_a428.pstate_status, telemetry::UNSUPPORTED);
    assert_eq!(view_a428.busy_status, telemetry::UNSUPPORTED);

    println!("ok: g18 qualified telemetry tests passed");
}}
"""

    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test.rs"
        exe = Path(td) / "test"
        src.write_text(rust_src)
        subprocess.run(["rustc", "--edition=2021", str(src), "-o", str(exe)], check=True)
        run = subprocess.run([str(exe)])
        return run.returncode


if __name__ == "__main__":
    sys.exit(main())
