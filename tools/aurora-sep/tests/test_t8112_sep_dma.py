"""T8112 SEP DMA aperture and DART address admission controls (issue #33).

Set DTC to this kernel's built scripts/dtc/dtc for Apple floating-point cells.
"""

from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[3]
DTS = ROOT / "arch/arm64/boot/dts/apple"
DTC = os.environ.get("DTC", "dtc")
DART = (ROOT / "drivers/iommu/apple-dart-core.c").read_text()


def function(source, name):
    match = re.search(r"^static [^;{}]*?\b" + re.escape(name) + r"\(", source, re.M)
    if match is None:
        raise ValueError(f"function not found: {name}")
    start = match.start()
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


@unittest.skipUnless(all(shutil.which(tool) for tool in ("cpp", DTC, "fdtget", "cc")),
                     "requires cpp, dtc, fdtget and cc")
class T8112SepDmaTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="aurora-sep-dma-")
        cls.addClassCleanup(cls.temp.cleanup)
        cls.out = Path(cls.temp.name)
        # Compile the actual property parser, including its fail-closed exits.
        # io-pgtable-dart-test.c (KUnit) has the translation of high physical pages.
        probe = DART[DART.index("\tdart->dma_min = 0;\n\tdart->dma_max = DMA_BIT_MASK(dart->ias);\n"):]
        probe = probe[:probe.index("\n\t/*\n\t * Older FDTs described")]
        c_source = r'''
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t u64;
typedef uint32_t u32;
#define DMA_BIT_MASK(n) ((1ULL << (n)) - 1)
#define IS_ALIGNED(x, a) (!((x) & ((a) - 1)))
#define check_add_overflow(a, b, out) __builtin_add_overflow(a, b, out)
#define dev_err(...) ((void)0)
#define dev_dbg(...) ((void)0)
struct device { void *of_node; };
struct platform_device { struct device dev; };
struct apple_dart {
    u32 ias, pgsize;
    u64 dma_min, dma_max, dma_offset;
};
static u64 supplied[3];
static int of_property_read_u64_array(void *node, const char *name,
                                      u64 *value, size_t count)
{ memcpy(value, supplied, 2 * sizeof(u64)); return 0; }
static int of_property_read_u64(void *node, const char *name, u64 *value)
{ *value = supplied[2]; return 0; }
/* Only the DART of a PCIe tunnel has this doorbell. */
#define apple_dart_pciec_clamp_doorbell(...) (abort(), 0)
'''
        c_source += "\n".join(function(DART, name) for name in (
            "apple_dart_dma_window", "apple_dart_dma_window_aligned"))
        c_source += '''
static int admission(struct apple_dart *dart)
{
    struct platform_device p = {}, *pdev = &p;
    struct device *dev = &p.dev;
    bool tunneled = false;
    u64 dma_range[2];
    int ret;

''' + probe + r'''
    return 0;
err_clk_disable:
    return ret;
}
int main(int argc, char **argv)
{
    struct apple_dart dart = { .ias = 32, .pgsize = 0x4000 };
    int ret;

    if (argc != 4)
        return 2;
    for (int i = 0; i < 3; ++i)
        supplied[i] = strtoull(argv[i + 1], NULL, 0);
    ret = admission(&dart);
    printf("admission=%d\n", ret);
    if (ret)
        return 1;
    return dart.dma_min == 0x4000 && dart.dma_max == 0xffff3fff && !dart.dma_offset ? 0 : 3;
}
'''
        source = cls.out / "admission.c"
        source.write_text(c_source)
        cls.admission = cls.out / "admission"
        subprocess.run(["cc", "-std=gnu11", "-Werror", str(source), "-o", str(cls.admission)],
                       check=True, capture_output=True)

    def compile_board(self, board):
        pp = subprocess.run(["cpp", "-nostdinc", "-undef", "-D__DTS__", "-x",
                             "assembler-with-cpp", "-I", str(ROOT / "include"),
                             "-I", str(DTS), str(DTS / f"t8112-{board}.dts")],
                            check=True, capture_output=True)
        output = self.out / f"{board}.dtb"
        subprocess.run([DTC, "-q", "-I", "dts", "-O", "dtb", "-o", str(output)],
                       input=pp.stdout, check=True, capture_output=True)
        return output

    def prop(self, dtb, node, name, kind="x"):
        return subprocess.run(["fdtget", "-t", kind, str(dtb), node, name],
                              check=True, capture_output=True, text=True).stdout.split()

    def test_compiled_t8112_boards_remain_disabled_with_low_aperture(self):
        for board in ("j413", "j415", "j473", "j493"):
            with self.subTest(board=board):
                dtb = self.compile_board(board)
                dart = "/soc/iommu@25d2c0000"
                self.assertEqual(self.prop(dtb, dart, "status", "s"), ["disabled"])
                self.assertEqual(self.prop(dtb, "/soc/sep@25e400000", "status", "s"),
                                 ["disabled"])
                offset = [int(cell, 16) for cell in self.prop(dtb, dart, "apple,dma-offset")]
                window = [int(cell, 16) for cell in self.prop(dtb, dart, "apple,dma-range")]
                self.assertEqual(offset, [0, 0])
                self.assertEqual(window, [0, 0x4000, 0, 0xffff0000])
                subprocess.run([str(self.admission), "0x4000", "0xffff0000", "0"],
                               check=True, capture_output=True)

    def test_probe_rejects_old_alias_and_malformed_windows(self):
        cases = [(0, 1 << 32, 1 << 40), (0x4000, 0xffff0000, 1 << 40),
                 (0x4001, 0xffff0000, 0), (0x4000, 0xffff0001, 0),
                 (0x4000, 0, 0), (0x4000, 1 << 32, 0), (0x8000, (1 << 64) - 0x4000, 0),
                 (0x4000, 0xffff0000, 0x10000)]
        for window in cases:
            with self.subTest(window=window):
                proc = subprocess.run([str(self.admission), *map(str, window)],
                                      capture_output=True, text=True)
                self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
                self.assertIn("admission=-22", proc.stdout)

    def test_j493_sensor_and_manifest_handoff(self):
        dtb = self.compile_board("j493")
        self.assertEqual(self.prop(dtb, "/aliases", "sep", "s"),
                         ["/soc/sep@25e400000"])
        bus = "/soc/spi@235108000"
        sensor = bus + "/fingerprint@0"
        self.assertEqual(self.prop(dtb, bus, "status", "s"), ["okay"])
        self.assertEqual(self.prop(dtb, sensor, "status", "s"), ["okay"])
        self.assertEqual(self.prop(dtb, sensor, "firmware-name", "s"),
                         ["apple/mesacal-j493.bin"])
        power = [int(value, 16) for value in self.prop(dtb, sensor, "enable-gpios")]
        gpio = int(self.prop(dtb, "/soc/pinctrl@23c100000", "phandle")[0], 16)
        self.assertEqual(power, [gpio, 178, 0])
        self.assertEqual(self.prop(dtb, sensor, "spi-max-frequency", "u"), ["8000000"])
        self.assertEqual(self.prop(dtb, sensor, "spi-cs-setup-delay-ns", "u"), ["20"])
        self.assertEqual(self.prop(dtb, sensor, "spi-cs-hold-delay-ns", "u"), ["20"])
        properties = subprocess.run(["fdtget", "-p", str(dtb), sensor],
                                    check=True, capture_output=True, text=True).stdout.split()
        self.assertIn("spi-cpha", properties)
        self.assertNotIn("spi-cpol", properties)
        self.assertEqual([int(value, 16) for value in self.prop(dtb, sensor, "interrupt-parent")],
                         [gpio])
        self.assertEqual([int(value, 16) for value in self.prop(dtb, sensor, "interrupts")],
                         [177, 1])
        self.assertNotIn("interrupts-extended", properties)
        bus_properties = subprocess.run(["fdtget", "-p", str(dtb), bus],
                                        check=True, capture_output=True, text=True).stdout.split()
        self.assertNotIn("cs-gpios", bus_properties)


if __name__ == "__main__":
    unittest.main()
