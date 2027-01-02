#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run stable-release-watch.py on small repositories: an upstream with point releases and our branch."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

WATCH = Path(__file__).resolve().with_name('stable-release-watch.py')
ENV = {**os.environ, 'GIT_CONFIG_GLOBAL': os.devnull, 'GIT_CONFIG_SYSTEM': os.devnull,
       **{f'GIT_{who}_{what}': val for who in ('AUTHOR', 'COMMITTER')
          for what, val in (('NAME', 'Test'), ('EMAIL', 'test@example.org'))}}


class Watch(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.up, self.ours = Path(tmp.name, 'up'), Path(tmp.name, 'ours')
        self.git(tmp.name, 'init', '-q', '-b', 'stable', str(self.up))
        self.git(self.up, 'config', 'uploadpack.allowFilter', 'true')
        self.commit(self.up, 0, a='one\n', b='one\n')
        self.git(self.up, 'tag', 'v7.4')
        self.git(tmp.name, 'clone', '-q', str(self.up), str(self.ours))
        self.git(self.ours, 'checkout', '-q', '-b', 'main')

    def git(self, cwd, *args):
        return subprocess.run(['git', *args], cwd=cwd, env=ENV, check=True,
                              capture_output=True, text=True).stdout

    def commit(self, repo, sublevel, **files):
        files = {'Makefile': f'VERSION = 7\nPATCHLEVEL = 4\nSUBLEVEL = {sublevel}\n', **files}
        for name, text in files.items():
            Path(repo, name).write_text(text)
        self.git(repo, 'add', '.')
        self.git(repo, 'commit', '-q', '-m', 'change')

    def release(self, sublevel, **files):
        self.commit(self.up, sublevel, **files)
        self.git(self.up, 'tag', f'v7.4.{sublevel}')

    def watch(self):
        out = subprocess.run([sys.executable, '-I', str(WATCH), '--branch', 'main', '--upstream', self.up.as_uri(),
                              '--body', 'body.md'], cwd=self.ours, env=ENV, capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr)
        body = Path(self.ours, 'body.md')
        return out.stdout, body.read_text() if body.exists() else ''

    def test_up_to_date(self):
        self.git(self.up, 'tag', 'v7.3.9')
        self.git(self.up, 'tag', 'v7.5.1')
        self.git(self.up, 'tag', 'v7.4.1-rc1')
        self.assertEqual(self.watch(), ('title=\n', ''))

    def test_newest_release_without_conflict(self):
        self.commit(self.ours, 0, a='ours\n')
        self.release(2, b='two\n')
        self.release(10, b='ten\n')
        title, body = self.watch()
        self.assertEqual(title, 'title=Merge upstream 7.4.10 into main\n')
        self.assertIn('It brings 2 changes', body)
        self.assertIn('0 files conflict.', body)

    def test_conflict_is_named(self):
        self.commit(self.ours, 0, a='ours\n')
        self.release(1, a='theirs\n', b='two\n')
        body = self.watch()[1]
        self.assertIn('1 files conflict:\n  - `a`\n', body)
        self.assertNotIn('`b`', body)

    def test_merged_release_is_not_reported(self):
        self.release(1, b='two\n')
        self.git(self.ours, 'pull', '-q', '--no-rebase', str(self.up), 'v7.4.1')
        self.assertEqual(self.watch()[0], 'title=\n')

    def test_shallow_clone_gets_its_history(self):
        self.commit(self.ours, 0, c='ours\n')
        self.commit(self.ours, 0, a='ours\n')
        self.git(self.ours, 'config', 'uploadpack.allowFilter', 'true')
        self.release(1, a='theirs\n')
        full, self.ours = self.ours, self.ours.with_name('shallow')
        self.git(self.up, 'clone', '-q', '--depth=1', '--branch=main', full.as_uri(), str(self.ours))
        self.assertIn('1 files conflict:\n  - `a`\n', self.watch()[1])


if __name__ == '__main__':
    unittest.main()
