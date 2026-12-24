#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise apple-board-parts.py with synthetic DTS fixtures; needs dtc + pylibfdt."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


CHECKER = Path(__file__).with_name("apple-board-parts.py")

# What a complete laptop with fans has; each test leaves something out.
PARTS = {
    "gpu": 'gpu@1 { compatible = "apple,agx-g17s"; status = "disabled"; %s };',
    "avd": 'video@2 { compatible = "apple,t6050-avd"; };',
    "nvme": 'nvme@3 { compatible = "apple,t6050-nvme-ans2"; };',
    "hwmon": 'hwmon { compatible = "apple,smc-hwmon"; };',
    "wifi": 'wifi@4 { };',
    "sound": 'sound { compatible = "apple,j714-macaudio", "apple,macaudio"; };',
    "amp": 'codec@5 { compatible = "ti,sn012776", "ti,tas2764"; };',
    "isp": 'isp@6 { compatible = "apple,t6050-isp"; status = "disabled"; };',
    "hid": 'hid@7 { compatible = "apple,dockchannel-hid"; };',
    "leds": 'led-controller { compatible = "pwm-leds"; };',
    "sleep": 'sleep { compatible = "apple,t6050-sleep"; };',
    "fan": 'fan0 { };',
}
OPP = "operating-points-v2 = <1>;"
COOLING = "thermal-zones { cpu { cooling-maps { map0 { }; }; }; };"


def dts(chassis="laptop", without=(), gpu=OPP, extra=""):
    parts = [text % gpu if name == "gpu" else text
             for name, text in PARTS.items() if name not in without]
    return '/dts-v1/;\n/ { chassis-type = "%s"; %s %s };\n' % (chassis, " ".join(parts), extra)


class BoardPartsTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix="parts-test-")
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name)
        self.dtb("t6050-j714s", dts())

    def dtb(self, name, source):
        subprocess.run(["dtc", "-q", "-I", "dts", "-O", "dtb", "-o",
                        str(self.root / (name + ".dtb"))], input=source, text=True, check=True)

    def check(self, code, *args):
        result = subprocess.run([sys.executable, str(CHECKER), "--dtb-dir", str(self.root), *args],
                                text=True, capture_output=True)
        self.assertEqual(result.returncode, code, result.stdout + result.stderr)
        return result.stdout

    def test_complete_board_passes(self):
        self.assertEqual(self.check(0), "")

    def test_each_missing_part_fails(self):
        for left_out in PARTS:
            with self.subTest(left_out):
                self.dtb("t6050-j714s", dts(without=(left_out,)))
                self.assertIn("t6050-j714s (laptop) has no '", self.check(1))

    def test_gpu_without_tables_fails(self):
        self.dtb("t6050-j714s", dts(gpu=""))
        self.assertIn("has no 'gpu-tables'", self.check(1))

    def test_switched_off_part_the_loader_does_not_enable_fails(self):
        self.dtb("t6050-j714s", dts(without=("amp",), extra=PARTS["amp"].replace(
            "};", 'status = "disabled"; };')))
        self.assertIn("has no 'speakers'", self.check(1))

    def test_part_under_a_switched_off_parent_fails(self):
        self.dtb("t6050-j714s", dts(without=("amp",), extra='i2c@9 { status = "disabled"; %s };'
                                    % PARTS["amp"]))
        self.assertIn("has no 'speakers'", self.check(1))

    def test_known_gap_passes_and_is_reported(self):
        self.dtb("t6050-k114c", dts(gpu="", without=("sleep",)))
        self.assertEqual(self.check(0), "")
        self.assertIn("t6050-k114c: no 'gpu-tables': ", self.check(0, "--report"))

    def test_known_gap_that_is_closed_fails(self):
        self.dtb("t6050-k114c", dts(without=("sleep",)))
        self.assertIn("k114c no longer lacks 'gpu-tables'", self.check(1))

    def test_fanless_laptop_needs_cooling_maps_instead_of_fans(self):
        self.dtb("t8142-j813", dts(without=("fan",)))
        out = self.check(1)
        self.assertIn("has no 'cpu-cooling'", out)
        self.assertNotIn("'fans'", out)
        self.dtb("t8142-j813", dts(without=("fan",), extra=COOLING))
        self.check(0)

    def test_desktop_needs_ethernet_and_no_keyboard(self):
        without = ("isp", "hid", "leds", "sleep")
        self.dtb("t6050-j775c", dts("desktop", without))
        self.assertEqual(re.findall(r"has no '([^']+)'", self.check(1)), ["ethernet"])
        self.dtb("t6050-j775c", dts("desktop", without, extra="ethernet@8 { };"))
        self.check(0)

    def test_missing_chassis_type_fails(self):
        self.dtb("t6050-j714s", dts(chassis="tablet"))
        self.assertIn("chassis-type is 'tablet'", self.check(1))

    def test_variants_and_other_apple_devices_are_ignored(self):
        self.dtb("t8112-j413-fw27", dts(without=("amp",)))
        self.dtb("t8010-d10", dts(without=("amp",)))
        self.dtb("t8012-j132", dts(without=("amp",)))
        self.check(0)

    def test_empty_directory_fails(self):
        (self.root / "t6050-j714s.dtb").unlink()
        self.check(1)


if __name__ == "__main__":
    unittest.main()
