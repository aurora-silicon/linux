#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run upstreamability-lint.py on small repositories, one change each."""
import os
import runpy
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

LINT = Path(__file__).resolve().with_name('upstreamability-lint.py')
ENV = {**{k: v for k, v in os.environ.items() if not k.startswith('GITHUB_')},
       'GIT_CONFIG_GLOBAL': os.devnull, 'GIT_CONFIG_SYSTEM': os.devnull,
       **{f'GIT_{who}_{what}': val for who in ('AUTHOR', 'COMMITTER')
          for what, val in (('NAME', 'Test'), ('EMAIL', 'test@example.org'))}}
C = 'drivers/soc/apple/foo.c'
RS = 'drivers/soc/apple/foo.rs'
BOARD = 'static bool f(void)\n{\n\treturn of_machine_is_compatible("apple,j613");\n}\n'
GET = 'static void g(void)\n{\n\tfn = symbol_get(apple_bar);\n}\n'
CODE = 'static int x;\n'


class Lint(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name)
        self.git('init', '-q', '-b', 'main')
        self.git('commit', '-q', '--allow-empty', '-m', 'root')

    def git(self, *args):
        return subprocess.run(['git', *args], cwd=self.repo, env=ENV, check=True,
                              capture_output=True, text=True).stdout.strip()

    def commit(self, files):
        """Write files. None removes one."""
        for name, text in files.items():
            path = self.repo / name
            if text is None:
                path.unlink()
                continue
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        self.git('add', '-A', '-f')
        self.git('commit', '-q', '--allow-empty', '-m', 'change')

    def run_lint(self, *args, **env):
        return subprocess.run([sys.executable, '-I', str(LINT), *args], cwd=self.repo, env={**ENV, **env},
                              capture_output=True, text=True)

    def errors(self, new, old=None):
        """-> ['path:line check key'] for the change from old to new."""
        self.commit(old or {})
        self.commit(new)
        out = self.run_lint('HEAD~1..HEAD')
        self.assertEqual(out.stderr, '')
        found = [line for line in out.stdout.splitlines() if ': new ' in line]
        self.assertEqual(out.returncode, 1 if found else 0)
        return [line.split(';')[0].replace(': new', '').replace(': ', ' ') for line in found]

    # board-id

    def test_board_in_c(self):
        self.assertEqual(self.errors({C: BOARD}), [f'{C}:3 board-id apple,j613'])

    def test_board_over_two_lines(self):
        self.assertEqual(self.errors({C: 'x = of_machine_is_compatible(\n\t"apple,j716c");\n'}),
                         [f'{C}:1 board-id apple,j716c'])

    def test_board_in_flat_tree(self):
        call = 'x = !fdt_node_check_compatible(fdt, fdt_path_offset(fdt, "/"),\n\t"apple,k114s");\n'
        self.assertEqual(self.errors({'arch/arm64/kernel/setup.c': call}),
                         ['arch/arm64/kernel/setup.c:1 board-id apple,k114s'])

    def test_board_in_rust(self):
        self.assertEqual(self.errors({RS: "fn f<'a>() -> bool {\n    crate::machine_has(b\"apple,j700\")\n}\n"}),
                         [f'{RS}:2 board-id apple,j700'])

    def test_every_production_directory(self):
        for top in 'drivers', 'sound', 'arch/arm64', 'kernel', 'mm', 'fs':
            with self.subTest(top):
                self.assertEqual(self.errors({f'{top}/foo.c': BOARD}), [f'{top}/foo.c:3 board-id apple,j613'])

    def test_other_compatibles(self):
        self.assertEqual(self.errors({C: 'a = of_machine_is_compatible("apple,t6050");\n'
                                         'b = of_machine_is_compatible("apple,arm-platform");\n'
                                         'c = of_machine_is_compatible("apple,jpeg");\n'
                                         'd = of_device_is_compatible(np, "apple,j700-multitouch");\n'
                                         'e = of_machine_is_compatible(name) ? "apple,j613" : "";\n'}), [])

    def test_places_that_may_name_boards(self):
        self.assertEqual(self.errors({p: BOARD for p in (
            'arch/arm64/boot/dts/apple/foo.c', 'Documentation/foo.c', 'drivers/soc/apple/Kconfig',
            'tools/foo.c', 'drivers/soc/apple/foo-test.c', 'drivers/soc/apple/foo_test_bar.c',
            'drivers/soc/apple/foo_kunit.c', 'drivers/media/platform/apple/avd/tests/foo.c')}), [])

    def test_names_that_only_look_like_tests(self):
        for path in 'drivers/soc/apple/latest.c', 'drivers/soc/apple/testify.c':
            with self.subTest(path):
                self.assertEqual(self.errors({path: BOARD}), [f'{path}:3 board-id apple,j613'])

    # symbol-get

    def test_symbol_get(self):
        for path in C, 'sound/soc/apple/foo.c':
            with self.subTest(path):
                self.assertEqual(self.errors({path: GET}), [f'{path}:3 symbol-get apple_bar'])

    def test_symbol_get_elsewhere(self):
        self.assertEqual(self.errors({'kernel/foo.c': GET, 'drivers/soc/apple/foo_test.c': GET}), [])

    # comments, strings and test-only code

    def test_comments_and_strings(self):
        self.assertEqual(self.errors({
            C: '/* call it with symbol_get(bar),\n * not of_machine_is_compatible("apple,j613")\n */\n'
               '// symbol_get(bar) \\\n   symbol_get(baz)\n'
               'char *s = "symbol_get(\\"bar)", c = \'"\', *t = "/*";\n'
               '/*\n#include "foo.c"\n*/\n',
            RS: '/// machine_has(b"apple,j613")\nconst S: &str = r#"machine_has("apple,j613")"#;\n'}), [])

    def test_code_after_odd_literals(self):
        self.assertEqual(self.errors({C: 'char q = \'"\', *s = "a\\\\", *u = "http://x";\n' + GET}),
                         [f'{C}:4 symbol-get apple_bar'])

    def test_kunit_blocks(self):
        for cond in ('#ifdef CONFIG_FOO_KUNIT_TEST', '#if IS_ENABLED(CONFIG_FOO_KUNIT_TEST)',
                     '#if IS_BUILTIN(CONFIG_KUNIT) && \\\n    !defined(MODULE)', '#if IS_ENABLED(CONFIG_I915_SELFTEST)',
                     '#if defined(CONFIG_A_KUNIT_TEST) || defined(CONFIG_B_KUNIT_TEST)',
                     '#ifndef CONFIG_KUNIT\n#else', '#if FOO\n#elif IS_ENABLED(CONFIG_KUNIT)',
                     '#ifdef CONFIG_KUNIT\n#if FOO\n#endif'):
            with self.subTest(cond):
                self.assertEqual(self.errors({C: f'{CODE}{cond}\n{BOARD}{GET}#include "bar.c"\n#endif\n'}), [])

    def test_blocks_that_are_not_tests(self):
        for cond in ('#ifdef CONFIG_FOO', '#ifndef CONFIG_KUNIT', '#if !IS_ENABLED(CONFIG_KUNIT)',
                     '#if defined(CONFIG_FOO) || IS_ENABLED(CONFIG_KUNIT)', '#ifdef CONFIG_COMPILE_TEST',
                     '#ifdef CONFIG_KUNIT\n#else', '#ifdef CONFIG_KUNIT\n#endif\n#if FOO'):
            with self.subTest(cond):
                line = cond.count('\n') + 4
                self.assertEqual(self.errors({C: f'{cond}\n{BOARD}#endif\n'}), [f'{C}:{line} board-id apple,j613'])
                self.commit({C: None})

    def test_rust_tests(self):
        call = 'fn t() {\n    assert!(machine_has(b"apple,j613"), "}");\n}\n'
        self.assertEqual(self.errors({RS: f'#[kunit_tests(foo)]\nmod tests {{\n{call}}}\n'
                                          f'#[cfg(CONFIG_KUNIT = "y")]\n{call}'}), [])
        other = 'drivers/soc/apple/bar.rs'
        self.assertEqual(self.errors({RS: f'#[cfg(CONFIG_KUNIT)]\nuse foo::bar;\n{call}'.replace('j613', 'j615'),
                                      other: f'#[cfg(not(CONFIG_KUNIT))]\n{call}#[cfg(CONFIG_PM)]\n{call}'}),
                         [f'{other}:3 board-id apple,j613', f'{other}:7 board-id apple,j613',
                          f'{RS}:4 board-id apple,j615'])

    # text-include

    def test_text_include(self):
        self.assertEqual(self.errors({C: '#include "late.h"\n#include "whole.c"\n' + CODE + '#include "part.inc"\n'}),
                         [f'{C}:2 text-include whole.c', f'{C}:4 text-include part.inc'])

    def test_includes_that_are_fine(self):
        self.assertEqual(self.errors({
            C: '/* A table. */\n#include <linux/foo.h>\n#include "table.inc"\n' + CODE +
               '#include "foo-test.c"\n#include "tests/foo.c"\n#include "foo_kunit.c"\n#include "late.h"\n'
               '#include <generated/oob.c>\n',
            'drivers/soc/apple/foo_test.c': CODE + '#include "foo.c"\n'}), [])

    def test_unchanged_include_becomes_late(self):
        old = '#include "table.inc"\n'
        self.assertEqual(self.errors({C: CODE + old}, {C: old}),
                         [f'{C}:2 text-include table.inc'])

    def test_unchanged_include_leaves_test_block(self):
        old = '#ifdef CONFIG_KUNIT\n#include "whole.c"\n#endif\n'
        self.assertEqual(self.errors({C: '#include "whole.c"\n'}, {C: old}),
                         [f'{C}:1 text-include whole.c'])

    def test_pure_rename_out_of_a_test(self):
        test = 'drivers/soc/apple/foo-test.c'
        old = '#include "whole.c"\n' + CODE
        self.assertEqual(self.errors({test: None, C: old}, {test: old}),
                         [f'{C}:1 text-include whole.c'])

    def test_pure_rename_into_a_test(self):
        test = 'drivers/soc/apple/foo-test.c'
        old = '#include "whole.c"\n' + CODE
        self.assertEqual(self.errors({C: None, test: old}, {C: old}), [])

    def test_unchanged_hit_is_not_reported_instead_of_new_duplicate(self):
        old = '#include "whole.c"\n' + CODE
        self.assertEqual(self.errors({C: old + '#include "whole.c"\n'}, {C: old}),
                         [f'{C}:3 text-include whole.c'])

    def test_line_shift_of_existing_hit_is_not_new(self):
        old = '#include "whole.c"\n'
        self.assertEqual(self.errors({C: CODE + old}, {C: old}), [])

    # driver-data

    def test_driver_data(self):
        self.assertEqual(self.errors({'drivers/gpu/drm/asahi/facts.json': '{}\n', 'drivers/soc/apple/fw.bin.gz': 'x\n',
                                      'tools/facts.json': '{}\n', 'drivers/foo/tools/facts.json': '{}\n',
                                      'drivers/foo/fw.bin.gz.S': 'x\n'}),
                         ['drivers/gpu/drm/asahi/facts.json:1 driver-data facts.json',
                          'drivers/soc/apple/fw.bin.gz:1 driver-data fw.bin.gz'])

    def test_driver_data_changed_or_moved(self):
        body = ''.join(f'"{i}": {i},\n' for i in range(50))
        old = {'drivers/a/facts.json': '{}\n', 'drivers/b/facts.json': body, 'tools/c.json': body[::-1]}
        self.assertEqual(self.errors({'drivers/a/facts.json': '{ }\n', 'drivers/b/facts.json': None,
                                      'drivers/b/renamed.json': body}, old), [])
        self.assertEqual(self.errors({'tools/c.json': None, 'drivers/a/c.json': body[::-1]}),
                         ['drivers/a/c.json:1 driver-data c.json'])

    # only what the change adds

    def test_old_code_is_left_alone(self):
        old = BOARD + GET + '#include "bar.c"\n'
        self.assertEqual(self.errors({C: CODE + old + CODE}, {C: old}), [])

    def test_reindented_and_moved(self):
        self.assertEqual(self.errors({C: BOARD.replace('\t', '\t\t') + GET}, {C: GET + BOARD}), [])
        self.assertEqual(self.errors({C: CODE, 'drivers/soc/apple/bar.c': BOARD + GET}), [])

    def test_renamed(self):
        body = BOARD + ''.join(f'int a{i};\n' for i in range(50))
        self.assertEqual(self.errors({C: None, 'drivers/soc/apple/bar.c': body}, {C: body}), [])

    def test_moved_out_of_a_test(self):
        self.assertEqual(self.errors({C: BOARD, 'drivers/soc/apple/foo-test.c': CODE},
                                     {'drivers/soc/apple/foo-test.c': BOARD}), [f'{C}:3 board-id apple,j613'])

    def test_one_more_of_the_same(self):
        self.assertEqual(self.errors({C: BOARD.replace('\t', '  '), 'drivers/soc/apple/bar.c': BOARD}, {C: BOARD}),
                         ['drivers/soc/apple/bar.c:3 board-id apple,j613'])

    def test_another_board(self):
        self.assertEqual(self.errors({C: BOARD.replace('j613', 'j615')}, {C: BOARD}), [f'{C}:3 board-id apple,j615'])

    def test_removed(self):
        self.assertEqual(self.errors({C: None}, {C: BOARD}), [])

    def test_lines_that_look_like_a_patch(self):
        old = {C: '-- a/x\n' + CODE}
        self.assertEqual(self.errors({C: '++ b/y\n@@ -1 +1 @@\n' + GET}, old), [f'{C}:5 symbol-get apple_bar'])

    def test_file_names(self):
        path = 'drivers/soc/apple/é b.c'
        self.assertEqual(self.errors({path: GET}), [f'{path}:3 symbol-get apple_bar'])

    def test_raw_and_patch_path_boundaries(self):
        paths = ['drivers/soc/apple/a\tb.c', 'drivers/soc/apple/cr\rname.c',
                 'drivers/soc/apple/line\nname.c', 'drivers/soc/apple/quote"slash\\name.c',
                 'drivers/soc/apple/é b.c']
        untouched = 'drivers/mode.c'
        renamed = 'drivers/old.c'
        deleted = 'drivers/deleted.c'
        binary = 'drivers/blob.bin'
        source = 'first\nold\nlast\n'
        self.commit({**{p: source for p in paths}, untouched: 'mode\n',
                     renamed: 'unique rename content\n', deleted: 'delete\n', binary: 'old'})
        (self.repo / binary).write_bytes(b'\x00\xff')
        self.commit({**{p: 'first\nnew\nlast\nadded\n' for p in paths},
                     renamed: None, 'drivers/new.c': 'unique rename content\n',
                     deleted: None, 'drivers/added.c': 'add\n'})
        self.git('update-index', '--chmod=+x', untouched)
        self.git('commit', '--amend', '-q', '--no-edit')
        mod = runpy.run_path(str(LINT))
        calls = []

        def git(*args):
            calls.append(args)
            return subprocess.check_output(['git', *args], cwd=self.repo, env=ENV)

        with patch.dict(mod['read_changes'].__globals__, {'git': git}):
            changes = {c.path: c for c in mod['read_changes']('HEAD~1', 'HEAD')}
        for path in paths:
            with self.subTest(path=path):
                self.assertEqual(changes[path].added, {2, 4})
                self.assertEqual(changes[path].removed, {2})
        self.assertEqual(changes[untouched].added, set())
        self.assertEqual(changes[untouched].removed, set())
        self.assertEqual(changes['drivers/new.c'].old, renamed)
        self.assertEqual(changes['drivers/new.c'].status, 'R')
        self.assertEqual(changes['drivers/new.c'].added, set())
        self.assertEqual(changes[deleted].removed, {1})
        self.assertEqual(changes['drivers/added.c'].added, {1})
        self.assertEqual(changes[binary].added, set())
        self.assertEqual(changes[binary].removed, set())
        self.assertEqual(len(calls), 1)

    def test_raw_and_patch_type_changes(self):
        symlink = 'drivers/a-type.c'
        gitlink = 'drivers/b-type'
        renamed = 'drivers/m-rename.c'
        renamed_to = 'drivers/n-renamed.c'
        changed = 'drivers/z-change.c'
        self.commit({symlink: 'old symlink content\nsecond line\n',
                     gitlink: 'old gitlink content\nsecond line\n',
                     renamed: 'unique rename content\n',
                     changed: 'first\n'})
        base = self.git('rev-parse', 'HEAD')
        (self.repo / symlink).unlink()
        (self.repo / symlink).symlink_to('z-change.c')
        (self.repo / gitlink).unlink()
        (self.repo / renamed).rename(self.repo / renamed_to)
        (self.repo / changed).write_text('first\nsecond\n')
        self.git('add', '-A')
        # Model a submodule entry locally without a checkout/network access.
        self.git('update-index', '--add', '--cacheinfo', f'160000,{base},{gitlink}')
        self.git('commit', '-q', '-m', 'type changes')
        mod = runpy.run_path(str(LINT))

        def git(*args):
            return subprocess.check_output(['git', *args], cwd=self.repo, env=ENV)

        with patch.dict(mod['read_changes'].__globals__, {'git': git}):
            for before, after, reverse in [('HEAD~1', 'HEAD', False), ('HEAD', 'HEAD~1', True)]:
                with self.subTest(reverse=reverse):
                    changes = {c.path: c for c in mod['read_changes'](before, after)}
                    for path in (symlink, gitlink):
                        self.assertEqual(changes[path].status, 'T')
                        self.assertEqual(changes[path].removed, {1} if reverse else {1, 2})
                        self.assertEqual(changes[path].added, {1, 2} if reverse else {1})
                    rename = changes[renamed if reverse else renamed_to]
                    self.assertEqual(rename.status, 'R')
                    self.assertEqual(rename.old, renamed_to if reverse else renamed)
                    self.assertEqual((rename.added, rename.removed), (set(), set()))
                    self.assertEqual(changes[changed].added, set() if reverse else {2})
                    self.assertEqual(changes[changed].removed, {2} if reverse else set())
                    self.assertEqual(len(changes), 4)

    def test_empty_diff(self):
        mod = runpy.run_path(str(LINT))
        with patch.dict(mod['read_changes'].__globals__, {
            'git': lambda *args: subprocess.check_output(['git', *args], cwd=self.repo, env=ENV),
        }):
            self.assertEqual(mod['read_changes']('HEAD', 'HEAD'), [])

    def test_binary_file_and_no_newline(self):
        self.commit({'drivers/x.bin': 'x'})
        (self.repo / 'drivers/x.bin').write_bytes(b'\0\xff')
        self.assertEqual(self.errors({C: GET.rstrip('\n') + ' '}, {C: CODE.rstrip('\n')}),
                         [f'{C}:3 symbol-get apple_bar'])

    # the range

    def test_base_that_moved_on(self):
        self.commit({C: GET})
        self.git('checkout', '-q', '-b', 'topic')
        self.commit({'drivers/a.c': CODE})
        self.git('checkout', '-q', 'main')
        self.commit({C: CODE})
        out = self.run_lint('main..topic')
        self.assertEqual((out.returncode, out.stderr), (0, ''))
        self.assertIn('0 error(s) in 1 changed file(s)', out.stdout)

    def test_merge_commit_by_default(self):
        self.git('checkout', '-q', '-b', 'topic')
        self.commit({C: GET})
        self.git('checkout', '-q', 'main')
        self.commit({'drivers/b.c': BOARD})
        self.git('merge', '-q', '--no-ff', '-m', 'merge', 'topic')
        out = self.run_lint()
        self.assertEqual(out.returncode, 1)
        self.assertIn(f'{C}:3: new symbol-get', out.stdout)
        self.assertNotIn('board-id', out.stdout)

    def test_bad_arguments(self):
        for args in ['HEAD'], ['--help'], ['a..b', 'c'], ['HEAD...HEAD'], ['nope..HEAD']:
            with self.subTest(args):
                out = self.run_lint(*args)
                self.assertNotEqual(out.returncode, 0)
                self.assertNotIn('Traceback', out.stderr)

    # the report

    def test_core_report(self):
        self.commit({'mm/a.c': 'int a;\nint b;\n'})
        self.commit({'mm/a.c': 'int a;\nint c;\nint d;\n', 'drivers/pci/quirks.c': CODE,
                     'drivers/pci/controller/pcie-apple.c': CODE, 'drivers/gpu/drm/apple/dcp.c': CODE,
                     'include/linux/foo.h': CODE, 'include/linux/soc/apple/foo.h': CODE})
        out = self.run_lint('HEAD~1..HEAD')
        self.assertEqual(out.returncode, 0)
        self.assertEqual([line for line in out.stdout.splitlines() if line.startswith(('Core', '| `'))], [
            'Core kernel code: 3 file(s), +4 -1 lines. Each needs its own patch for that subsystem.',
            '| `drivers/pci/*.c` | 1 | 1 | 0 |', '| `include/linux/` | 1 | 1 | 0 |', '| `mm/` | 1 | 2 | 1 |'])

    def test_dt_style_never_fails(self):
        dts = '/dts-v1/;\n\n/ {\n        model = "x";\n};\n'
        self.commit({'arch/arm64/boot/dts/apple/a.dts': '/dts-v1/;\n', 'arch/arm64/boot/dts/apple/b.dts': dts})
        self.commit({'arch/arm64/boot/dts/apple/a.dts': dts, 'arch/arm64/boot/dts/apple/b.dts': dts + '\n/ {\n};\n'})
        out = self.run_lint('HEAD~1..HEAD')
        self.assertEqual((out.returncode, out.stderr), (0, ''))
        if 'ruamel' in out.stdout:
            self.skipTest('dt-check-style needs ruamel.yaml')
        self.assertIn('a.dts:4:', out.stdout)
        # That line of b.dts is as bad, but old.
        self.assertNotIn('b.dts:4:', out.stdout)

    def test_dt_report_does_not_hide_input_errors(self):
        mod = runpy.run_path(str(LINT))
        path = 'Documentation/devicetree/bindings/broken.yaml'
        blob = 'a' * 40
        change = mod['Change']('A', path, path, '0' * 40, blob, {1}, set())
        report = mod['dt_report']
        for error in ('error loading YAML: invalid input', 'error reading: failed to open'):
            message = f'{path}: {error}'
            result = subprocess.CompletedProcess([], 1, stdout='', stderr=message + '\n')
            with (patch.dict(report.__globals__, {'read_blobs': lambda ids: {blob: 'examples: [\n'}}),
                  patch('subprocess.run', return_value=result)):
                self.assertEqual(report([change]), ['Device tree style: not fully checked, ' + message])

    def test_actions_output(self):
        self.commit({'drivers/a,b.c': GET})
        summary = self.repo / 'summary'
        out = self.run_lint('HEAD~1..HEAD', GITHUB_ACTIONS='true', GITHUB_STEP_SUMMARY=str(summary))
        self.assertEqual(out.returncode, 1)
        self.assertIn('::error file=drivers/a%2Cb.c,line=3::new symbol-get%3A apple_bar', out.stdout)
        self.assertIn('drivers/a,b.c:3: new symbol-get: apple_bar', summary.read_text())
        self.assertNotIn('::error', summary.read_text())


class MovedHits(unittest.TestCase):
    def test_same_file_moves_precede_cross_file_moves(self):
        mod = runpy.run_path(str(LINT))
        hit = mod['Hit']
        added = [hit('text-include', 'new.c', 1, 1, 'a.inc'),
                 hit('text-include', 'renamed.c', 2, 2, 'a.inc'),
                 hit('text-include', 'other.c', 3, 3, 'b.inc'),
                 hit('text-include', 'other.c', 4, 4, 'b.inc'),
                 hit('text-include', 'other.c', 5, 5, 'c.inc')]
        removed = [hit('text-include', 'old.c', 2, 2, 'a.inc'),
                   hit('text-include', 'deleted.c', 1, 1, 'b.inc')]
        renamed = {'new.c': 'new.c', 'renamed.c': 'old.c', 'other.c': 'other.c'}
        self.assertEqual(mod['cancel_moved_hits'](added, removed, renamed),
                         [added[0], added[3], added[4]])


class CheckoutScripts(unittest.TestCase):
    def test_dt_style_scripts_are_executable(self):
        # make dt_style_selftest executes run.sh directly, and run.sh
        # executes dt-check-style directly. Invoking the checker through
        # Python in the lint test cannot catch a lost executable bit.
        paths = ['scripts/dtc/dt-check-style', 'scripts/dtc/dt-style-selftest/run.sh']
        staged = subprocess.run(['git', 'ls-files', '--stage', '--', *paths],
                                cwd=LINT.parents[2], check=True,
                                capture_output=True, text=True).stdout.splitlines()
        modes = {}
        for line in staged:
            meta, path = line.split('\t', 1)
            mode, _, stage = meta.split()
            self.assertEqual(stage, '0', path)
            modes[path] = mode
        self.assertEqual(modes, {path: '100755' for path in paths})


if __name__ == '__main__':
    unittest.main()
