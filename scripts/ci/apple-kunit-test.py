#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check that every kunitconfig of the tree is in apple-kunit.py, or is listed here with the reason."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]

# Suites of code we take from upstream as it is. Upstream's own CI runs them.
UPSTREAM = '''
drivers/base/test/.kunitconfig
drivers/clk/.kunitconfig
drivers/dma-buf/.kunitconfig
drivers/firewire/.kunitconfig
drivers/fpga/tests/.kunitconfig
drivers/gpu/drm/amd/display/amdgpu_dm/tests/.kunitconfig
drivers/gpu/drm/i915/.kunitconfig
drivers/gpu/drm/scheduler/.kunitconfig
drivers/gpu/drm/tests/.kunitconfig
drivers/gpu/drm/ttm/tests/.kunitconfig
drivers/gpu/drm/vc4/tests/.kunitconfig
drivers/gpu/drm/vkms/tests/.kunitconfig
drivers/gpu/drm/xe/.kunitconfig
drivers/gpu/drm/xe/.kunitconfig-display
drivers/gpu/tests/.kunitconfig
drivers/hid/.kunitconfig
drivers/input/tests/.kunitconfig
drivers/iommu/generic_pt/.kunitconfig
drivers/irqchip/.kunitconfig
drivers/leds/.kunitconfig
drivers/nvme/common/.kunitconfig
drivers/of/.kunitconfig
drivers/spi/.kunitconfig
fs/ext4/.kunitconfig
fs/fat/.kunitconfig
fs/hfs/.kunitconfig
fs/hfsplus/.kunitconfig
fs/tests/.kunitconfig
fs/unicode/tests/.kunitconfig
init/.kunitconfig
kernel/kcsan/.kunitconfig
kernel/printk/.kunitconfig
kernel/tests/.kunitconfig
kernel/time/.kunitconfig
lib/crc/.kunitconfig
lib/crypto/.kunitconfig
lib/kunit/.kunitconfig
lib/raid/.kunitconfig
mm/damon/tests/.kunitconfig
mm/kfence/.kunitconfig
net/handshake/.kunitconfig
net/mac80211/tests/.kunitconfig
net/rxrpc/.kunitconfig
rust/.kunitconfig
security/apparmor/.kunitconfig
security/landlock/.kunitconfig
sound/core/.kunitconfig
'''.split()

# Ours, for running one test by hand. The suite named here sets every option of it.
IN_SUITE = {
    'drivers/thermal/.kunitconfig.power_allocator': 'core',
    'kernel/dma/.kunitconfig': 'core',
}

# Ours, and no job runs them.
BY_HAND = {
    'drivers/gpu/drm/nouveau/galax-led.kunitconfig':
        'the LED controller of a PC graphics card, which no Mac has',
    'drivers/mmc/host/sdhci-pci-gli-pwrseq.kunitconfig':
        'needs UML, and only its test builds the code (sdhci-pci-gli-pwrseq.rst)',
}


def load():
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location('apple_kunit', Path(__file__).with_name('apple-kunit.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def options(path):
    return {line for line in (ROOT / path).read_text().splitlines() if line and not line.startswith('#')}


class Suites(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.suites = {s[0]: s[1] for s in load().SUITES}
        cls.names = [s[0] for s in load().SUITES]
        cls.tree = subprocess.run(['git', 'ls-files', '*kunitconfig*', '*kunit.config'], cwd=ROOT, check=True,
                                  capture_output=True, text=True).stdout.splitlines()
        cls.listed = [*UPSTREAM, *IN_SUITE, *BY_HAND]

    def test_every_config_is_run_or_listed(self):
        self.assertTrue(self.tree)
        missing = sorted(set(self.tree) - set(self.suites.values()) - set(self.listed))
        self.assertEqual(missing, [], 'add these to SUITES in scripts/ci/apple-kunit.py, '
                         'or to a list in scripts/ci/apple-kunit-test.py with the reason')

    def test_suites_name_real_configs(self):
        self.assertEqual([p for p in self.suites.values() if not (ROOT / p).is_file()], [])

    def test_suite_names_are_unique(self):
        self.assertEqual(sorted(self.names), sorted(set(self.names)))

    def test_lists_are_current(self):
        self.assertEqual(sorted(self.listed), sorted(set(self.listed)), 'listed twice')
        self.assertEqual(sorted(set(self.listed) - set(self.tree)), [], 'listed, but not in the tree')
        self.assertEqual(sorted(set(self.listed) & set(self.suites.values())), [], 'listed, but a suite runs it')

    def test_named_suite_sets_the_options(self):
        for path, suite in IN_SUITE.items():
            with self.subTest(path):
                self.assertEqual(options(path) - options(self.suites[suite]), set())


class HeaderSelection(unittest.TestCase):
    def mentioned(self, files):
        mod = load()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(['git', 'init', '-q'], cwd=root, check=True)
            for name, text in files.items():
                f = root / name
                f.parent.mkdir(parents=True, exist_ok=True)
                f.write_text(text)
            subprocess.run(['git', 'add', '--all'], cwd=root, check=True)
            cwd = Path.cwd()
            try:
                os.chdir(root)
                with patch.object(mod, 'open', wraps=open, create=True) as reader:
                    found = mod.mentioned_headers()
                reads = [call.args[0] for call in reader.call_args_list]
            finally:
                os.chdir(cwd)
        return mod, found, reads

    def test_shared_sources_are_read_once(self):
        shared = 'drivers/mfd/macsmc-fixture.c'
        other = 'drivers/mfd/macsmc-other.c'
        unrelated = 'drivers/fixture-other.c'
        mod, found, reads = self.mentioned({
            shared: '#include <linux/shared.h>\n#include <linux/a.h>\n',
            other: '#include <linux/shared.h>\n',
            unrelated: '#include <linux/unrelated.h>\n',
        })
        owners = [s[0] for s in mod.SUITES if mod.match(shared, s[3])]
        self.assertGreater(len(owners), 1)
        self.assertEqual(sorted(reads), sorted([shared, other]))
        for suite in found:
            expected = 'linux/a.h\nlinux/shared.h' if suite in owners else ''
            self.assertEqual(found[suite], expected, suite)

    def test_tracked_names_with_spaces_and_unicode(self):
        src = 'drivers/gpu/drm/apple/file with space-é.c'
        mod, found, reads = self.mentioned({src: '#include <linux/fixture.h>\n'})
        owners = [s[0] for s in mod.SUITES if mod.match(src, s[3])]
        self.assertGreater(len(owners), 1)
        self.assertEqual(reads, [src])
        self.assertEqual([s for s, text in found.items() if text == 'linux/fixture.h'], owners)


if __name__ == '__main__':
    unittest.main()
