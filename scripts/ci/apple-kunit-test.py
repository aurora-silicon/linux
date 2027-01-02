#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check that every kunitconfig of the tree is in apple-kunit.py, or is listed here with the reason."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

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


class ResultCheck(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mod = load()

    def write_results(self, tmp, payload):
        path = Path(tmp) / 'results.json'
        path.write_text(json.dumps(payload))
        return str(path)

    def make_payload(self, passed=0, failed=0, crashed=0, skipped=0, errors=0, tests=None, sub_groups=None):
        if tests is None:
            tests = passed + failed + crashed + skipped
        return {
            'name': 'KUnit Test Group',
            'sub_groups': sub_groups if sub_groups is not None else [],
            'test_cases': [],
            'misc': {
                'tests': tests,
                'passed': passed,
                'failed': failed,
                'crashed': crashed,
                'skipped': skipped,
                'errors': errors,
            },
        }

    def test_normal_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = self.write_results(tmp, self.make_payload(passed=10))
            self.assertEqual(self.mod.check_results(path), '')

    def test_pass_with_partial_skip(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = self.write_results(tmp, self.make_payload(passed=8, skipped=2))
            self.assertEqual(self.mod.check_results(path), '')

    def test_all_skipped_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            sub = [{
                'name': 'example-suite',
                'sub_groups': [],
                'test_cases': [{'name': 't1', 'status': 'SKIP'}, {'name': 't2', 'status': 'SKIP'}],
                'misc': {'tests': 2, 'passed': 0, 'failed': 0, 'crashed': 0, 'skipped': 2, 'errors': 0},
            }]
            path = self.write_results(tmp, self.make_payload(passed=0, skipped=2, sub_groups=sub))
            why = self.mod.check_results(path)
            self.assertIn('skipped', why)
            self.assertIn('0 passed', why)

    def test_zero_tests_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = self.write_results(tmp, self.make_payload(tests=0, passed=0))
            why = self.mod.check_results(path)
            self.assertIn('0 tests', why)

    def test_missing_results_file_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            why = self.mod.check_results(str(Path(tmp) / 'results.json'))
            self.assertIn('no results', why)

    def test_counted_errors_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = self.write_results(tmp, self.make_payload(passed=5, errors=2))
            why = self.mod.check_results(path)
            self.assertIn('counted errors: 2', why)

    def test_failed_or_crashed_with_zero_exit_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = self.write_results(tmp, self.make_payload(passed=2, failed=1))
            self.assertIn('failed=1', self.mod.check_results(path))
            path = self.write_results(tmp, self.make_payload(passed=2, crashed=1))
            self.assertIn('crashed=1', self.mod.check_results(path))

    def test_malformed_or_missing_misc_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad_json = Path(tmp) / 'bad.json'
            bad_json.write_text('{not json')
            self.assertIn('unreadable results', self.mod.check_results(str(bad_json)))

            no_misc = self.write_results(tmp, {'name': 'KUnit Test Group'})
            self.assertIn('missing misc', self.mod.check_results(no_misc))

            bad_counts = self.write_results(tmp, {'misc': {'tests': '5', 'passed': 5}})
            self.assertIn('invalid misc counts', self.mod.check_results(bad_counts))

    def test_run_fails_on_all_skipped_and_passes_on_partial_skip(self):
        for payload, expected_rc in (
            (self.make_payload(passed=0, skipped=3), 1),
            (self.make_payload(passed=0, tests=0), 1),
            (self.make_payload(passed=4, skipped=1), 0),
        ):
            with self.subTest(payload=payload['misc'], expected_rc=expected_rc):
                with tempfile.TemporaryDirectory() as tmp:
                    def fake_run(cmd, env=None):
                        (Path(tmp) / 'results.json').write_text(json.dumps(payload))
                        return mock.Mock(returncode=0)

                    buf = io.StringIO()
                    with (
                        mock.patch.object(self.mod.subprocess, 'run', side_effect=fake_run),
                        mock.patch.dict(os.environ, {'GITHUB_STEP_SUMMARY': ''}),
                        contextlib.redirect_stdout(buf),
                    ):
                        rc = self.mod.run(['adt-sysfs'], tmp, 1)
                    self.assertEqual(rc, expected_rc, buf.getvalue())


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
                with mock.patch.object(mod, 'open', wraps=open, create=True) as reader:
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

    def test_tracked_names_with_literal_line_breaks(self):
        for separator in ('\r', '\r\n', '\n'):
            with self.subTest(separator=repr(separator)):
                src = f'drivers/gpu/drm/apple/file{separator}name.c'
                mod, found, reads = self.mentioned({
                    src: '#include <linux/fixture.h>\n',
                })
                owners = [s[0] for s in mod.SUITES if mod.match(src, s[3])]
                self.assertGreater(len(owners), 1)
                self.assertEqual(reads, [src])
                self.assertEqual([s for s, text in found.items()
                                  if text == 'linux/fixture.h'], owners)


class ChangedPaths(unittest.TestCase):
    def check_plan(self, root, args, paths):
        mod = load()
        names, why = mod.plan(paths)
        self.assertTrue(names)
        result = subprocess.run([sys.executable, Path(__file__).with_name('apple-kunit.py').resolve(),
                                 'plan', *args], cwd=root, check=True, capture_output=True)
        self.assertEqual(json.loads(result.stdout), mod.matrix(names, False))
        expected = ''.join(f'{f}: {" ".join(hit) or "-"}\n' for f, hit in why.items())
        self.assertEqual(result.stderr, os.fsencode(expected))

    def test_git_diff_keeps_unquoted_paths(self):
        paths = ['drivers/gpu/drm/apple/file with space-é.c',
                 'drivers/gpu/drm/apple/other\r\nname.c',
                 'drivers/hid/spi-hid/fixture.c']
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(['git', 'init', '-q'], cwd=root, check=True)
            git_commit = ['git', '-c', 'user.name=Fixture', '-c', 'user.email=fixture@example.invalid',
                          'commit', '-q', '-m']
            subprocess.run([*git_commit, 'base', '--allow-empty'], cwd=root, check=True)
            for path in paths:
                f = root / path
                f.parent.mkdir(parents=True, exist_ok=True)
                f.touch()
            subprocess.run(['git', 'add', '--all'], cwd=root, check=True)
            subprocess.run([*git_commit, 'change'], cwd=root, check=True)
            self.check_plan(root, [], paths)

    def test_files_are_literal_lines(self):
        paths = ['drivers/hid/spi-hid/fixture.c',
                 'drivers/gpu/drm/apple/file with space-é.c',
                 'drivers/gpu/drm/apple/other\rname.c',
                 'notes drivers/gpu/drm/asahi/fixture.c']
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            changed = root / 'changed.txt'
            changed.write_bytes(os.fsencode('\r\n'.join(paths) + '\r\n\r\n'))
            self.check_plan(root, ['--files', str(changed)], paths)


if __name__ == '__main__':
    unittest.main()
