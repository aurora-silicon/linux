#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for scripts/ci/check-hotplug-config.py."""

import importlib.util
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "check-hotplug-config.py"
SPEC = importlib.util.spec_from_file_location("check_hotplug_config", SCRIPT)
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class CheckHotplugConfigTest(unittest.TestCase):
    def run_check(self, manifest_text: str, config_text: str, kver: str | None = None):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            m = root / "hotplug.config"
            c = root / ".config"
            m.write_text(manifest_text, encoding="utf-8")
            c.write_text(config_text, encoding="utf-8")
            return MOD.check(m, c, kver=kver)

    def test_valid_config_passes(self):
        manifest = (
            "CONFIG_MT7925U=m\n"
            "CONFIG_BT_HCIBTUSB_MTK=y\n"
            "# CONFIG_USB_KBD is not set\n"
            "CONFIG_NINTENDO_SWITCH2_USB=m # only: 7.4\n"
            "CONFIG_HID_KYSONA=m # only: 7.3\n"
        )
        cfg = (
            "# Linux/arm64 7.4.0 Kernel Configuration\n"
            "CONFIG_MT7925U=m\n"
            "CONFIG_BT_HCIBTUSB_MTK=y\n"
            "# CONFIG_USB_KBD is not set\n"
            "CONFIG_NINTENDO_SWITCH2_USB=m\n"
        )
        self.assertEqual(self.run_check(manifest, cfg), [])

    def test_missing_module_fails(self):
        errors = self.run_check(
            "CONFIG_MT7925U=m\n",
            "# Linux/arm64 7.4.0 Kernel Configuration\n# CONFIG_MT7925U is not set\n",
        )
        self.assertEqual(len(errors), 1)
        self.assertIn("CONFIG_MT7925U", errors[0])

    def test_builtin_when_module_required_fails(self):
        errors = self.run_check(
            "CONFIG_MT7925U=m\n",
            "# Linux/arm64 7.4.0 Kernel Configuration\nCONFIG_MT7925U=y\n",
        )
        self.assertEqual(len(errors), 1)
        self.assertIn("must stay modular", errors[0])

    def test_forbidden_driver_enabled_fails(self):
        errors = self.run_check(
            "# CONFIG_USB_KBD is not set\n",
            "# Linux/arm64 7.4.0 Kernel Configuration\nCONFIG_USB_KBD=m\n",
        )
        self.assertEqual(len(errors), 1)
        self.assertIn("forbidden", errors[0])

    def test_version_filter_73_skips_74_only(self):
        manifest = (
            "CONFIG_MT7925U=m\n"
            "CONFIG_NINTENDO_SWITCH2_USB=m # only: 7.4\n"
            "CONFIG_HID_KYSONA=m # only: 7.3\n"
        )
        cfg73 = (
            "# Linux/arm64 7.3.0 Kernel Configuration\n"
            "CONFIG_MT7925U=m\n"
            "CONFIG_HID_KYSONA=m\n"
        )
        self.assertEqual(self.run_check(manifest, cfg73), [])

    def test_repo_manifest_parses_cleanly(self):
        repo_manifest = HERE.parents[1] / "arch/arm64/configs/aurora-hotplug.config"
        if repo_manifest.exists():
            wanted = MOD.load_manifest(repo_manifest, "7.4")
            self.assertGreater(len(wanted), 300)
            self.assertEqual(wanted.get("CONFIG_MT7925U"), "m")
            self.assertEqual(wanted.get("CONFIG_USB_KBD"), "n")


if __name__ == "__main__":
    unittest.main()
