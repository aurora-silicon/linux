#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host contract tests for M5 DT apple,idle-off-delay-ms Region C encoding."""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
G17 = ROOT / "drivers/gpu/drm/asahi/g17"


def item(source: str, signature: str) -> str:
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    begin = source.index("{", start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def run_rust_tests(power_src: str, fw_src: str) -> None:
    fn_policy = item(power_src, "pub(super) const fn m5_idle_off_delay_ms(")
    fn_encode = item(fw_src, "pub(crate) fn set_m5_region_idle_off_delay(")
    harness = f"""
const FIRMWARE_IDLE_OFF_MS: u32 = 2;
const REGION_C_SIZE: usize = 0xe80;
const M5_REGION_C_ALLOCATION: usize = 0x1ca0;

#[derive(Debug, PartialEq, Eq)]
enum InitdataError {{
    BufferSize,
    InterfaceMismatch,
}}

fn put_u32(out: &mut [u8], offset: usize, value: u32) {{
    out[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}}

fn get_u32(buf: &[u8], offset: usize) -> u32 {{
    u32::from_le_bytes([buf[offset], buf[offset + 1], buf[offset + 2], buf[offset + 3]])
}}

{fn_policy.replace("pub(super) ", "")}

{fn_encode.replace("pub(crate) ", "")}

fn main() {{
    // 1. Policy: native <= 2 ms leaves Region C unchanged; > 2 ms returns delay.
    assert_eq!(m5_idle_off_delay_ms(0), None);
    assert_eq!(m5_idle_off_delay_ms(1), None);
    assert_eq!(m5_idle_off_delay_ms(2), None);
    assert_eq!(m5_idle_off_delay_ms(3), Some(3));
    assert_eq!(m5_idle_off_delay_ms(200), Some(200));
    assert_eq!(m5_idle_off_delay_ms(1000), Some(1000));

    // 2. M5 layout (common26 = false): clears 0x034, writes 0x9c0, preserves 0x030/0x038/0x7c8/0x9c4.
    let mut m5 = vec![0u8; M5_REGION_C_ALLOCATION];
    put_u32(&mut m5, 0x030, 1);
    put_u32(&mut m5, 0x034, 1);
    put_u32(&mut m5, 0x038, 1);
    put_u32(&mut m5, 0x7c8, 3500);
    put_u32(&mut m5, 0x9c0, 2);
    put_u32(&mut m5, 0x9c4, 40);
    set_m5_region_idle_off_delay(&mut m5, false, 1000).unwrap();
    assert_eq!(get_u32(&m5, 0x030), 1, "0x030 CLPC enable must stay 1");
    assert_eq!(get_u32(&m5, 0x034), 0, "0x034 predictive branch must be cleared");
    assert_eq!(get_u32(&m5, 0x038), 1, "0x038 must stay 1");
    assert_eq!(get_u32(&m5, 0x7c8), 3500, "0x7c8 board standby must stay unchanged");
    assert_eq!(get_u32(&m5, 0x9c0), 1000, "0x9c0 M5 finite delay must be written");
    assert_eq!(get_u32(&m5, 0x9c4), 40, "0x9c4 must stay unchanged");

    // 3. common26 layout (common26 = true): clears 0x034, writes 0x9bc, preserves 0x030/0x7c8/0x9c0.
    let mut c26 = vec![0u8; REGION_C_SIZE];
    put_u32(&mut c26, 0x030, 1);
    put_u32(&mut c26, 0x034, 1);
    put_u32(&mut c26, 0x7c8, 1500);
    put_u32(&mut c26, 0x9bc, 2);
    put_u32(&mut c26, 0x9c0, 40);
    set_m5_region_idle_off_delay(&mut c26, true, 200).unwrap();
    assert_eq!(get_u32(&c26, 0x030), 1);
    assert_eq!(get_u32(&c26, 0x034), 0);
    assert_eq!(get_u32(&c26, 0x7c8), 1500);
    assert_eq!(get_u32(&c26, 0x9bc), 200);
    assert_eq!(get_u32(&c26, 0x9c0), 40);

    // 4. Error checks.
    assert_eq!(set_m5_region_idle_off_delay(&mut m5, false, 0), Err(InitdataError::InterfaceMismatch));
    let mut short_m5 = vec![0u8; REGION_C_SIZE];
    assert_eq!(set_m5_region_idle_off_delay(&mut short_m5, false, 200), Err(InitdataError::BufferSize));
    let mut short_c26 = vec![0u8; REGION_C_SIZE - 4];
    assert_eq!(set_m5_region_idle_off_delay(&mut short_c26, true, 200), Err(InitdataError::BufferSize));
}}
"""
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test.rs"
        exe = Path(td) / "test"
        src.write_text(harness)
        subprocess.run(["rustc", "-O", str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


def check(mutation: str | None) -> None:
    power_src = (G17 / "power.rs").read_text()
    fw_src = (G17 / "fw/m5/initdata.rs").read_text()
    init_src = (G17 / "initdata/m5.rs").read_text()
    mod_src = (G17 / "mod.rs").read_text()

    if mutation == "override-at-default":
        power_src = power_src.replace(
            "if configured_ms > FIRMWARE_IDLE_OFF_MS {",
            "if configured_ms >= FIRMWARE_IDLE_OFF_MS {",
            1,
        )
    elif mutation == "keep-predictive-enabled":
        fw_src = fw_src.replace("put_u32(out, 0x034, 0);", "put_u32(out, 0x034, 1);", 1)
    elif mutation == "clear-clpc-0x30":
        fw_src = fw_src.replace(
            "put_u32(out, 0x034, 0);",
            "put_u32(out, 0x030, 0);\n    put_u32(out, 0x034, 0);",
            1,
        )
    elif mutation == "wrong-common26-offset":
        fw_src = fw_src.replace("(REGION_C_SIZE, 0x9bc)", "(REGION_C_SIZE, 0x9c0)", 1)
    elif mutation == "skip-initdata-call":
        init_src = init_src.replace("m::set_m5_region_idle_off_delay(", "// skipped(", 1)
    elif mutation == "enable-m5-host-hold":
        mod_src = mod_src.replace("if self.init.is_m5() {\n            return None;\n        }", "", 1)

    run_rust_tests(power_src, fw_src)

    # Structural wiring checks in initdata/m5.rs and mod.rs
    assert "super::super::power::m5_idle_off_delay_ms(" in init_src, "build_m5 must call m5_idle_off_delay_ms"
    assert "m::set_m5_region_idle_off_delay(" in init_src, "build_m5 must call set_m5_region_idle_off_delay"
    sby_pos = init_src.index("m::set_m5_region_idle_standby(")
    del_pos = init_src.index("m::set_m5_region_idle_off_delay(")
    words_pos = init_src.index("m::set_m5_region_words(")
    assert sby_pos < del_pos < words_pos, "idle_off_delay must run after idle_standby and before board region_c_words"
    assert "if self.init.is_m5() {\n            return None;\n        }" in mod_src, (
        "runtime host idle hold must stay disabled on M5"
    )


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mutation", default=None)
    args = ap.parse_args()
    try:
        check(args.mutation)
    except (AssertionError, subprocess.CalledProcessError) as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        sys.exit(1)
    print("ok")


if __name__ == "__main__":
    main()
