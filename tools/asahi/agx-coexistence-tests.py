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
    shim = (DRM / "aurora/shim.c").read_text()
    return r"""
#include <assert.h>
#include <stddef.h>
#define IS_ENABLED(x) (x)
struct device { int unused; };
#if CONFIG_DRM_APPLE
struct device_node { int available; };
static struct device_node node, *display;
static int links, puts, result;
#define of_find_compatible_node(a,b,c) display
#define of_device_is_available(np) ((np)->available)
#define of_node_put(np) (puts += !!(np))
#define apple_drm_link_device(dev,np) (++links, result)
#endif
""" + item(shim, "int aurora_shim_display_prepare(struct device *dev, const char *compat)\n{") + r"""
int main(void)
{
    struct device dev;
    assert(!aurora_shim_display_prepare(&dev, "display"));
#if CONFIG_DRM_APPLE
    assert(!links && !puts);
    display = &node;
    assert(!aurora_shim_display_prepare(&dev, "display"));
    assert(!links && puts == 1);
    node.available = 1;
    result = -517; /* -EPROBE_DEFER */
    assert(aurora_shim_display_prepare(&dev, "display") == result);
    result = -22;
    assert(aurora_shim_display_prepare(&dev, "display") == result);
    result = 0;
    assert(!aurora_shim_display_prepare(&dev, "display"));
    assert(links == 3 && puts == 4);
#endif
}
"""


with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "test"
    subprocess.run([os.environ.get("HOSTRUSTC", "rustc"), "--edition=2021", "--test",
                    "-", "-o", exe], input=firmware_tests(), text=True, check=True)
    subprocess.run([exe], check=True)
    for enabled in (0, 1):
        subprocess.run(["cc", f"-DCONFIG_DRM_APPLE={enabled}", "-x", "c", "-", "-o", exe],
                       input=display_tests(), text=True, check=True)
        subprocess.run([exe], check=True)
