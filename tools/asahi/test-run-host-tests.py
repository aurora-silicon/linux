#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for mutation kill classification in tools/asahi/run-host-tests.py."""
import importlib.util
import resource
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch


def load_runner():
    path = Path(__file__).resolve().with_name('run-host-tests.py')
    spec = importlib.util.spec_from_file_location('run_host_tests', path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def run_cases(mod):
    # Compile diagnostics containing Assertion/FAIL text must NOT count as a kill.
    compile_errors = [
        (
            'gcc static_assert with Assertion',
            '/tmp/t/test.c:12:1: error: static assertion failed: "Assertion failed: layout"\n'
            '   12 | _Static_assert(sizeof(int) == 8, "Assertion failed: layout");\n'
            '      | ^~~~~~~~~~~~~~\n',
        ),
        (
            'clang wrapped static_assert with Assertion',
            '/tmp/t/test.c:1:16: error: static assertion failed:\n'
            '      Assertion failed: layout\n'
            '    1 | _Static_assert(0, "Assertion failed: layout");\n'
            '      |                ^\n'
            '1 error generated.\n',
        ),
        (
            'clang no-gutter static_assert with Assertion',
            '/tmp/t/test.c:1:16: error: static assertion failed:\n'
            '      Assertion failed: layout\n'
            '_Static_assert(0, "Assertion failed: layout");\n'
            '               ^\n'
            '1 error generated.\n',
        ),
        (
            'gcc undeclared Assertion identifier',
            '/tmp/t/test.c:42:5: error: \'AssertionCount\' undeclared (first use in this function)\n'
            '   42 |     AssertionCount++;\n'
            '      |     ^~~~~~~~~~~~~~\n',
        ),
        (
            'gcc fatal error missing Assertion header',
            '/tmp/t/test.c:10:10: fatal error: Assertion.h: No such file or directory\n'
            '   10 | #include "Assertion.h"\n'
            '      |          ^~~~~~~~~~~~~\n'
            'compilation terminated.\n',
        ),
        (
            'gcc line-only #error Assertion failed',
            '/tmp/t/test.c:42: error: #error Assertion failed\n',
        ),
        (
            'gcc macro expansion quoting Assertion failed line',
            '/tmp/t/test.c:3:24: error: \'missing\' undeclared (first use in this function)\n'
            '    3 | int main(void) { CHECK(missing == 1); return 0; }\n'
            '      |                        ^~~~~~~\n'
            '/tmp/t/test.c:2:29: note: in definition of macro \'CHECK\'\n'
            '    2 | #define CHECK(c) do { if (!(c)) { printf("Assertion failed line %d: %s\\n", __LINE__, #c); return 1; } } while (0)\n'
            '      |                             ^\n',
        ),
        (
            'gcc error quoting FAIL line in source snippet',
            '/tmp/t/test.c:15:35: error: \'missing\' undeclared\n'
            '   15 |     fprintf(stderr, "FAIL line 15: %d\\n", missing);\n'
            '      |                                            ^~~~~~~\n',
        ),
        (
            'gcc error quoting FAIL line without gutter',
            '/tmp/t/test.c:15:35: error: \'missing\' undeclared\n'
            '    fprintf(stderr, "FAIL line 15: %d\\n", missing);\n'
            '                                           ^~~~~~~\n',
        ),
        (
            'gcc -Werror on Assertion variable',
            '/tmp/t/test.c:42:5: error: unused variable \'Assertion\' [-Werror=unused-variable]\n'
            '   42 |     int Assertion = 0;\n'
            '      |         ^~~~~~~~~\n'
            'cc1: all warnings being treated as errors\n',
        ),
        (
            'ansi-colored compiler error',
            '\x1b[01m/tmp/t/test.c:1:1:\x1b[m \x1b[01;31merror:\x1b[m static assertion failed: "Assertion failed"\n'
            '    1 | _Static_assert(0, "Assertion failed");\n'
            '      | ^~~~~~~~~~~~~~\n',
        ),
        (
            'path with spaces in compiler error',
            '/tmp/my dir/test.c:12:1: error: static assertion failed: "Assertion failed"\n'
            '   12 | _Static_assert(0, "Assertion failed");\n'
            '      | ^~~~~~~~~~~~~~\n',
        ),
        (
            'rustc const assert E0080',
            'error[E0080]: evaluation panicked: Assertion failed: layout\n'
            ' --> /tmp/t/test.rs:1:15\n'
            '  |\n'
            '1 | const _: () = assert!(false, "Assertion failed: layout");\n'
            '  |               ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^ evaluation of `_` failed here\n'
            '\n'
            'error: aborting due to 1 previous error\n',
        ),
        (
            'rustc const assert with panicked at on gutter',
            'error[E0080]: evaluation of constant value failed\n'
            ' --> /tmp/t/test.rs:1:15\n'
            '  |\n'
            '1 | const _: () = assert!(false);\n'
            '  |               ^^^^^^^^^^^^^^ the evaluated program panicked at \'assertion failed\', /tmp/t/test.rs:1:15\n'
            '\n'
            'error: aborting due to 1 previous error\n',
        ),
        (
            'rustc multiline compile_error',
            'error: line1\n'
            '       Assertion failed: multi\n'
            ' --> /tmp/t/test.rs:1:1\n'
            '  |\n'
            '1 | compile_error!("line1\\nAssertion failed: multi");\n'
            '  | ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^\n'
            '\n'
            'error: aborting due to 1 previous error\n',
        ),
        (
            'rustc E0425 quoting FAIL line',
            'error[E0425]: cannot find value `x` in this scope\n'
            ' --> /tmp/t/test.rs:42:34\n'
            '  |\n'
            '42 |     panic!("FAIL line 42: {}", x);\n'
            '   |                                ^ not found in this scope\n'
            '\n'
            'error: aborting due to 1 previous error\n',
        ),
        (
            'rustc --error-format=short E0080',
            '/tmp/t/test.rs:1:15: error[E0080]: evaluation panicked: Assertion failed: layout\n'
            'error: aborting due to 1 previous error\n',
        ),
        (
            'compiler warning quoting Assertion followed by unrelated exit',
            '/tmp/t/test.c:12:9: warning: unused variable \'x\' [-Wunused-variable]\n'
            '   12 |     int x = 0; /* Assertion failed */\n'
            '      |         ^\n'
            'fixture setup error\n',
        ),
        (
            'plain compile error without runtime kill',
            '/tmp/t/test.c:5:1: error: expected \';\' before \'}\' token\n',
        ),
    ]
    for name, text in compile_errors:
        assert not mod.is_kill(1, text), f'compile error misclassified as kill: {name}'

    # Real runtime kills must still be accepted, including after warnings or UBSan.
    real_kills = [
        (
            'glibc assert backtick-quote',
            -6,
            "/tmp/t/test: /tmp/t/test.c:42: main: Assertion `x == 1' failed.\n",
        ),
        (
            'glibc assert with inner quotes',
            1,
            "/tmp/t/test: /tmp/t/test.c:42: main: Assertion `c == \'a\'' failed.\n",
        ),
        (
            'glibc assert single-quoted',
            1,
            "/tmp/t/test: /tmp/t/test.c:42: main: Assertion 'x == 1' failed.\n",
        ),
        (
            'glibc assert in function named error',
            -6,
            "/tmp/t/test: /tmp/t/test.c:42: error: Assertion `x == 1' failed.\n",
        ),
        (
            'musl/BSD assert',
            -6,
            'Assertion failed: (x == 1), function main, file test.c, line 42.\n',
        ),
        (
            'Python AssertionError handler',
            1,
            'Assertion failed: expected 1, got 0\n',
        ),
        (
            'C CHECK macro Assertion failed line',
            1,
            'Assertion failed line 42: x == 1\n',
        ),
        (
            'explicit FAIL line',
            1,
            'FAIL line 42: expected 1, got 0\n',
        ),
        (
            'Rust panic',
            101,
            "thread 'main' panicked at /tmp/t/test.rs:42:9:\nassertion `left == right` failed\n",
        ),
        (
            'JSON abort -6 receipt',
            1,
            '{"mutation": "foo", "exit": -6}\n',
        ),
        (
            'JSON Rust exit 101 receipt',
            1,
            '{"mutation": "foo", "exit": 101}\n',
        ),
        (
            'compiler warning quoting Assertion followed by runtime glibc assert',
            1,
            '/tmp/t/test.c:12:9: warning: unused variable \'x\' [-Wunused-variable]\n'
            '   12 |     int x = 0; /* Assertion failed */\n'
            '      |         ^\n'
            "/tmp/t/test: /tmp/t/test.c:42: main: Assertion `val == 1' failed.\n",
        ),
        (
            'compiler warning without gutter immediately followed by glibc assert',
            1,
            '/tmp/t/test.c:12:9: warning: unused variable \'x\' [-Wunused-variable]\n'
            "/tmp/t/test: /tmp/t/test.c:42: main: Assertion `val == 1' failed.\n",
        ),
        (
            'compiler warning followed by pretty-printed JSON -6 receipt',
            1,
            '/tmp/t/test.c:12:9: warning: unused variable \'x\' [-Wunused-variable]\n'
            '   12 |     int x = 0;\n'
            '      |         ^\n'
            '{\n'
            '  "exit": -6\n'
            '}\n',
        ),
        (
            'rustc warning followed by runtime panic',
            101,
            'warning: unused variable: `x`\n'
            ' --> /tmp/t/test.rs:4:9\n'
            '  |\n'
            '4 |     let x = "Assertion failed";\n'
            '  |         ^\n'
            '  |\n'
            '  = note: `#[warn(unused_variables)]` on by default\n'
            '\n'
            "thread 'main' panicked at /tmp/t/test.rs:12:5:\n"
            'assertion failed\n',
        ),
        (
            'UBSan runtime error followed by glibc assert',
            1,
            "/tmp/t/test.c:123:45: runtime error: index 5 out of bounds for type 'int [4]'\n"
            "/tmp/t/test: /tmp/t/test.c:140: main: Assertion `val == 0' failed.\n",
        ),
        (
            'deliberate compile error diagnostic followed by runtime FAIL line',
            1,
            "/tmp/t/probe.c:10:5: error: expected ';' before '}' token\n"
            '   10 |     return 0\n'
            '      |             ^\n'
            'FAIL line 42: mutated path allowed stale grant\n',
        ),
        (
            'deliberate compile error diagnostic followed by runtime glibc assert',
            1,
            "/tmp/t/probe.c:10:5: error: static assertion failed: \"Assertion failed\"\n"
            '   10 | _Static_assert(0, "Assertion failed");\n'
            '      | ^~~~~~~~~~~~~~\n'
            "/tmp/t/test: /tmp/t/test.c:42: main: Assertion `val == 1' failed.\n",
        ),
    ]
    for name, rc, text in real_kills:
        assert mod.is_kill(rc, text), f'real runtime kill rejected: {name}'

    # Non-kill outcomes must be rejected even with a valid runtime kill marker.
    kill_text = "/tmp/t/test: /tmp/t/test.c:42: main: Assertion `x == 1' failed.\n"
    assert not mod.is_kill(0, kill_text), 'rc=0 surviving mutant must be rejected'
    assert not mod.is_kill('timeout', kill_text), 'timeout must be rejected'
    assert not mod.is_kill(-signal.SIGKILL, kill_text), 'SIGKILL must be rejected'
    assert not mod.is_kill(128 + signal.SIGKILL, kill_text), 'shell-wrapped SIGKILL must be rejected'
    assert not mod.is_kill((-signal.SIGKILL) & 0xff, kill_text), 'Python-wrapped SIGKILL must be rejected'
    assert not mod.is_kill(1, 'Traceback (most recent call last):\n' + kill_text), 'traceback must be rejected'


def run_subprocess_cases(mod):
    with tempfile.TemporaryDirectory(prefix='run-host-tests-unit-') as td:
        work = Path(td)
        cases = [
            (
                'compile-fail',
                'import sys; sys.stderr.write("/tmp/a.c:1:1: error: static assertion failed: \"Assertion failed\"\\n'
                '    1 | _Static_assert(0, \"Assertion failed\");\\n'
                '      | ^~~~~~~~~~~~~~\\n"); sys.exit(1)',
                False,
                'exit 1 without a control failure',
            ),
            (
                'runtime-assert',
                'import sys; sys.stderr.write("Assertion failed: bad state\\n"); sys.exit(1)',
                True,
                '',
            ),
            (
                'python-assertion-error',
                'import sys; sys.stderr.write("AssertionError: non-contiguous qblk loop\\n"); sys.exit(1)',
                True,
                '',
            ),
            (
                'python-traceback-assertion-error',
                'import sys; sys.stderr.write("Traceback (most recent call last):\\n  File \"t.py\", line 1\\nAssertionError: crash\\n"); sys.exit(1)',
                False,
                'exit 1 without a control failure',
            ),
            (
                'rustc-ice-with-build-failed',
                'import sys; sys.stderr.write("thread \'rustc\' panicked at compiler/rustc_middle/src/ty.rs:1:1:\\ninternal compiler error: ice\\nBUILD FAILED\\n"); sys.exit(1)',
                False,
                'exit 1 without a control failure',
            ),
            (
                'rustc-ice-alone',
                'import sys; sys.stderr.write("thread \'rustc\' panicked at compiler/rustc_middle/src/ty.rs:1:1:\\n"); sys.exit(1)',
                False,
                'exit 1 without a control failure',
            ),
            (
                'build-failed-overrides-kill',
                'import sys; sys.stderr.write("Assertion failed: echoed\\nBUILD FAILED\\n"); sys.exit(1)',
                False,
                'exit 1 without a control failure',
            ),
            (
                'runtime-rust-panic',
                'import sys; sys.stderr.write("thread \'main\' panicked at driver_map_charge.rs:42:5:\\nassertion failed\\n{\"mutation\": \"m\", \"exit\": 101}\\n"); sys.exit(1)',
                True,
                '',
            ),
            (
                'warning-then-assert',
                'import sys; sys.stderr.write("/tmp/a.c:2:9: warning: unused variable \'x\'\\n'
                '    2 |     int x = 0;\\n'
                '      |         ^\\n'
                '/tmp/a: /tmp/a.c:9: main: Assertion `ok\' failed.\\n"); sys.exit(1)',
                True,
                '',
            ),
            (
                'survived',
                'import sys; sys.stderr.write("Assertion failed: ignored\\n"); sys.exit(0)',
                False,
                'mutant survived (exit 0)',
            ),
            (
                'sigkill',
                'import os, signal, sys; sys.stderr.write("FAIL line 1\\n"); sys.stderr.flush(); '
                'os.kill(os.getpid(), signal.SIGKILL)',
                False,
                'killed by SIGKILL',
            ),
        ]
        for name, code, expect_ok, why_sub in cases:
            job = (name, [sys.executable, '-I', '-c', code], work, mod.KILL, work / name, {})
            _, ok, why, _, _ = mod.run(job, timeout=30)
            assert ok is expect_ok, f'{name}: got ok={ok} why={why!r}, expected {expect_ok}'
            if why_sub:
                assert why_sub in why, f'{name}: expected {why_sub!r} in {why!r}'

        # Some registered Python wrappers return SystemExit(result.returncode),
        # while shell wrappers return 128 + signal. Exercise actual child deaths.
        for sig in (signal.SIGKILL, signal.SIGABRT):
            child = ('import os, signal; print("FAIL line 1", flush=True); '
                     f'os.kill(os.getpid(), {int(sig)})')
            python = ('import subprocess, sys; '
                      f'raise SystemExit(subprocess.run([sys.executable, "-I", "-c", {child!r}]).returncode)')
            shell = shlex.join([sys.executable, '-I', '-c', child]) + '; exit $?'
            for name, cmd, rc in (
                ('python', [sys.executable, '-I', '-c', python], (-int(sig)) & 0xff),
                ('shell', ['sh', '-c', shell], 128 + int(sig)),
            ):
                name = f'{name}-{sig.name}'
                job = (name, cmd, work, mod.KILL, work / name, {})
                _, ok, why, _, log = mod.run(job, timeout=30)
                assert log.read_text().endswith(f'exit: {rc}\n'), name
                assert ok is (sig == signal.SIGABRT), f'{name}: got ok={ok} why={why!r}'
                if sig == signal.SIGKILL:
                    assert 'possible wrapped SIGKILL' in why, why

        # Exercise live host compilers when present so real diagnostic formatting is verified.
        for compiler in ('cc', 'gcc', 'clang'):
            path = shutil.which(compiler)
            if not path:
                continue
            src = work / f'{compiler}_static.c'
            src.write_text('_Static_assert(0, "Assertion failed: layout");\nint main(void) { return 0; }\n')
            comp = subprocess.run([path, str(src), '-o', str(work / f'{compiler}_out')],
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            assert comp.returncode != 0
            assert not mod.is_kill(comp.returncode, comp.stdout), f'{compiler} static_assert accepted as kill:\n{comp.stdout}'

            warn_src = work / f'{compiler}_warn_assert.c'
            warn_src.write_text('#include <assert.h>\nint main(void) { int unused = 0; assert(0); return 0; }\n')
            warn_bin = work / f'{compiler}_warn_bin'
            comp = subprocess.run([path, '-Wall', str(warn_src), '-o', str(warn_bin)],
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            assert comp.returncode == 0, comp.stdout
            ran = subprocess.run([str(warn_bin)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            combined = comp.stdout + ran.stdout
            assert mod.is_kill(ran.returncode, combined), f'{compiler} warning+assert rejected:\n{combined}'

        rustc = shutil.which('rustc')
        if rustc:
            rs = work / 'const_assert.rs'
            rs.write_text('const _: () = assert!(false, "Assertion failed: layout");\nfn main() {}\n')
            comp = subprocess.run([rustc, '--edition=2021', str(rs), '-o', str(work / 'rs_out')],
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            assert comp.returncode != 0
            assert not mod.is_kill(comp.returncode, comp.stdout), f'rustc const assert accepted as kill:\n{comp.stdout}'


def run_tool_selection_cases(mod):
    with tempfile.TemporaryDirectory(prefix='run-host-tests-tools-') as td:
        work = Path(td)

        def jobs(work, conf, dtc):
            def job(name, *args):
                return name, list(args), work, mod.PASS, work / name, {}
            return [job('plain', 'plain'), job('conf', '--conf', str(conf)),
                    job('dtc', 'env', f'DTC={dtc}'), job('both', str(conf), str(dtc))]

        cases = [
            ('plain', None, None, [], ['plain']),
            ('conf', None, None, ['allnoconfig'], ['conf']),
            ('dtc', None, None, ['allnoconfig', 'scripts_dtc'], ['dtc']),
            ('both', None, work / 'supplied-dtc', ['allnoconfig'], ['both']),
            ('both', work / 'supplied-conf', None, ['allnoconfig', 'scripts_dtc'], ['both']),
            ('both', work / 'supplied-conf', work / 'supplied-dtc', [], ['both']),
            (None, None, None, ['allnoconfig', 'scripts_dtc'], ['plain', 'conf', 'dtc', 'both']),
            ('no-such-test', None, None, [], []),
            (' ', None, None, [], []),
        ]
        for only, conf, dtc, wanted_make, wanted_jobs in cases:
            made, ran = [], []

            def make(cmd, **kw):
                assert cmd[0] == 'make'
                assert kw.get('check')
                made.append(cmd[-1])

            def run(job, timeout, git_dir):
                ran.append(job[0])
                return job[0], True, '', 0, job[4] / 'log'

            args = SimpleNamespace(only=only, conf=conf, dtc=dtc, jobs=1, timeout=30)
            with (patch.object(mod, 'jobs', jobs), patch.object(mod, 'run', run),
                  patch.object(mod, 'git_retry', lambda work: None),
                  patch.object(mod.subprocess, 'run', make)):
                try:
                    assert mod.run_all(args, work) == []
                except SystemExit:
                    assert not wanted_jobs, only
                else:
                    assert wanted_jobs, only
            assert made == wanted_make, (only, made, wanted_make)
            assert ran == wanted_jobs, (only, ran, wanted_jobs)


def main():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    mod = load_runner()
    run_cases(mod)
    run_subprocess_cases(mod)
    run_tool_selection_cases(mod)
    print('PASS: run-host-tests mutation kill classification checks passed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
