#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the AGX probe predicates and the native display shim on the host."""

import os
from pathlib import Path
import subprocess
import tempfile

DRM = Path(__file__).resolve().parents[2] / "drivers/gpu/drm"


def item(source, start):
    begin = source.index(start)
    return source[begin:source.index("\n}", begin) + 2]


def firmware_tests():
    compat = (DRM / "aurora/fw_compat.rs").read_text()
    driver = (DRM / "asahi/driver.rs").read_text()
    abi = (DRM / "aurora/abi.rs").read_text()
    chip = (DRM / "aurora/chip.rs").read_text()
    m5 = (DRM / "asahi/m5/mod.rs").read_text()
    fwid = (DRM / "asahi/fwid.rs").read_text()
    return "\n".join([
        "use std::ffi::CStr; mod fw_compat {",
        next(line for line in compat.splitlines() if "const FIXED_PROFILE_MIN:" in line),
        item(compat, "pub(crate) fn parse_os_fw_version("),
        item(compat, "fn resolve_handoff(").replace("fn ", "pub fn ", 1),
        item(compat, "pub(crate) fn legacy_m5("),
        "}",
        item(driver, "pub(crate) const fn should_bind_generation("),
        item(driver, "fn fixed_profile_enabled("),
        item(driver, "fn classic_profile_enabled("),
        item(chip, "pub(crate) struct ClassicHandoff"),
        item(chip, "const G16_HANDOFF:") + ";",
        *(line for line in abi.splitlines() if line.startswith("const CLASSIC_FW_SEG_")),
        item(abi, "pub(crate) const fn validate_classic_handoff("),
        "mod fwid {", item(fwid, "fn record("), item(fwid, "pub(crate) fn record_at("), "}",
        m5[m5.index("const FIRMWARE_PROFILE:"):m5.index("fn known_firmware(")],
        r"""
#[test]
fn classic_ownership() {
    use fw_compat::*;
    let vas = [0xffff_fc00_0000_0000, 0xffff_fc00_0006_4000, 0xffff_fc00_0013_4000];
    assert_eq!(G16_HANDOFF.property, c"apple,g16-handoff-version");
    let flags = G16_HANDOFF.seg_flags;
    let m4 = ClassicHandoff { compat: None, ..G16_HANDOFF };
    for version in [None, parse_os_fw_version(b"bad"), Some([27, 2, 0])] {
        for generic in [None, Some(1)] {
            let v = resolve_handoff(generic, Some(1)).unwrap();
            assert!(classic_profile_enabled(true, -1, version, Some(v)));
            assert!(!validate_classic_handoff(&m4, v, [0; 3], vas, flags));
        }
        for (a, b) in [(None, Some(2)), (Some(2), None), (Some(2), Some(2))] {
            let v = resolve_handoff(a, b).unwrap();
            assert!(!classic_profile_enabled(true, -1, version, Some(v)));
            assert!(validate_classic_handoff(&m4, v, [0; 3], vas, flags));
            assert!(validate_classic_handoff(&G16_HANDOFF, v, [27, 2, 0], vas, flags));
        }
    }
    assert_eq!(resolve_handoff(Some(2), Some(1)), None);
    assert_eq!(resolve_handoff(None, None), None);
    assert!(classic_profile_enabled(true, -1, None, None));
    assert!(!classic_profile_enabled(true, 0, None, Some(1)));
    assert!(classic_profile_enabled(true, 1, None, Some(2)));
    assert!(classic_profile_enabled(false, -1, None, Some(2)));
    assert!(!validate_classic_handoff(&m4, 2, [0; 3], vas, [1, 0, 0]));
    for old in [[14, 8, 3], [26, 6, 2]] {
        assert!(fixed_profile_enabled(true, -1, Some(old)));
        assert!(!validate_classic_handoff(&G16_HANDOFF, 2, old, vas, flags));
    }
}

#[test]
fn m5_ownership() {
    for version in [None, Some([26, 6, 2]), Some([27, 0, 0]), Some([27, 2, 0])] {
        for receipt in [false, true] {
            let legacy = fw_compat::legacy_m5(receipt, version);
            assert_eq!(legacy, receipt || version == Some([26, 6, 2]));
            assert_eq!(should_bind_generation(true, !legacy, -1, -1), legacy);
            assert!(!should_bind_generation(true, !legacy, -1, 0));
            assert!(should_bind_generation(true, !legacy, -1, 1));
        }
    }
}

#[test]
fn m5_without_receipt_requires_both_images() {
    let mut text = vec![0; TEXT_SIZE];
    let build = b"RTKit-3255.160.4.release";
    for (base, gkts, ecap) in [(0, 0x45d09, 0x45dec), (GFX_TEXT, 0x45841, 0x45924)] {
        assert!(!matches_25g76(&text));
        text[base..base + build.len()].copy_from_slice(build);
        for (offset, tag) in [(gkts, b"GKTS"), (ecap, b"ECAP")] {
            let at = base + offset;
            text[at..at+4].copy_from_slice(tag);
            text[at+4] = 8;
        }
    }
    assert!(matches_25g76(&text));
    assert!(!matches_25g76(&text[1..]));
    text[GFX_TEXT] = 0;
    assert!(!matches_25g76(&text));
}
"""])


def display_tests():
    shim = (DRM / "aurora/shim/core.rs").read_text()
    return "\n".join([
        r"""
#![allow(unused)]
use core::ffi::{c_char, c_int};
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicUsize, Ordering};

type Result = core::result::Result<(), c_int>;

fn to_result(ret: c_int) -> Result {
    if ret == 0 { Ok(()) } else { Err(ret) }
}

mod bindings {
    use core::ffi::c_char;
    use core::sync::atomic::{AtomicBool, Ordering};
    #[repr(C)]
    pub struct device { pub unused: i32 }
    #[repr(C)]
    pub struct device_node { pub available: AtomicBool }

    #[cfg(CONFIG_DRM_APPLE)]
    pub unsafe fn of_find_compatible_node(
        _from: *mut device_node,
        _type_: *const c_char,
        _compat: *const c_char,
    ) -> *mut device_node {
        super::DISPLAY.load(Ordering::SeqCst)
    }

    #[cfg(CONFIG_DRM_APPLE)]
    pub unsafe fn of_device_is_available(np: *const device_node) -> bool {
        (*np).available.load(Ordering::SeqCst)
    }

    #[cfg(CONFIG_DRM_APPLE)]
    pub unsafe fn of_node_put(np: *mut device_node) {
        if !np.is_null() {
            super::PUTS.fetch_add(1, Ordering::SeqCst);
        }
    }
}

#[cfg(CONFIG_DRM_APPLE)]
static DISPLAY: core::sync::atomic::AtomicPtr<bindings::device_node> =
    core::sync::atomic::AtomicPtr::new(core::ptr::null_mut());
#[cfg(CONFIG_DRM_APPLE)]
static LINKS: AtomicUsize = AtomicUsize::new(0);
#[cfg(CONFIG_DRM_APPLE)]
static PUTS: AtomicUsize = AtomicUsize::new(0);
#[cfg(CONFIG_DRM_APPLE)]
static RESULT: AtomicI32 = AtomicI32::new(0);

#[cfg(CONFIG_DRM_APPLE)]
unsafe fn apple_drm_link_device(
    _dev: *mut bindings::device,
    _np: *const bindings::device_node,
) -> c_int {
    LINKS.fetch_add(1, Ordering::SeqCst);
    RESULT.load(Ordering::SeqCst)
}
""",
        item(shim, "pub(crate) fn display_prepare("),
        r"""
#[test]
fn display_prepare_handoff() {
    let mut dev = bindings::device { unused: 0 };
    let compat = b"display\0".as_ptr().cast::<c_char>();
    assert_eq!(display_prepare(&mut dev, compat), Ok(()));
    #[cfg(CONFIG_DRM_APPLE)]
    {
        assert_eq!(LINKS.load(Ordering::SeqCst), 0);
        assert_eq!(PUTS.load(Ordering::SeqCst), 0);
        let mut node = bindings::device_node { available: AtomicBool::new(false) };
        DISPLAY.store(&mut node, Ordering::SeqCst);
        assert_eq!(display_prepare(&mut dev, compat), Ok(()));
        assert_eq!(LINKS.load(Ordering::SeqCst), 0);
        assert_eq!(PUTS.load(Ordering::SeqCst), 1);
        node.available.store(true, Ordering::SeqCst);
        RESULT.store(-517, Ordering::SeqCst); /* -EPROBE_DEFER */
        assert_eq!(display_prepare(&mut dev, compat), Err(-517));
        RESULT.store(-22, Ordering::SeqCst);
        assert_eq!(display_prepare(&mut dev, compat), Err(-22));
        RESULT.store(0, Ordering::SeqCst);
        assert_eq!(display_prepare(&mut dev, compat), Ok(()));
        assert_eq!(LINKS.load(Ordering::SeqCst), 3);
        assert_eq!(PUTS.load(Ordering::SeqCst), 4);
    }
}
""",
    ])


with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "test"
    rustc = os.environ.get("HOSTRUSTC", "rustc")
    subprocess.run([rustc, "--edition=2021", "--test", "-", "-o", exe],
                   input=firmware_tests(), text=True, check=True)
    subprocess.run([exe], check=True)
    for cfgs in ([], ["--cfg", "CONFIG_DRM_APPLE"]):
        subprocess.run([rustc, "--edition=2021", "--test", *cfgs, "-", "-o", exe],
                       input=display_tests(), text=True, check=True)
        subprocess.run([exe], check=True)
