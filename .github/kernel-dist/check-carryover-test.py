#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for .github/kernel-dist/check-carryover.py."""

import os
import subprocess
import sys
import tempfile
import unittest

SCRIPT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "check-carryover.py")


def run(cmd, cwd=None, check=True):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if check and p.returncode != 0:
        raise AssertionError(f"{cmd} failed ({p.returncode}):\n{p.stdout}\n{p.stderr}")
    return p


class CarryoverTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="carryover-test-")
        self.repo = os.path.join(self.tmp.name, "repo")
        os.makedirs(self.repo)
        run(["git", "init", "-b", "main"], cwd=self.repo)
        run(["git", "config", "user.name", "Test Author"], cwd=self.repo)
        run(["git", "config", "user.email", "test@example.com"], cwd=self.repo)
        self._write("Makefile", "VERSION = 7\nPATCHLEVEL = 4\nSUBLEVEL = 0\n")
        self._write("driver.c", "int timeout = 2000;\n")
        self._commit("initial 7.4 tree")
        run(["git", "tag", "dist-release-7.4.0-aurora23"], cwd=self.repo)

    def tearDown(self):
        self.tmp.cleanup()

    def _write(self, rel, text):
        path = os.path.join(self.repo, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(text)

    def _commit(self, msg):
        run(["git", "add", "-A"], cwd=self.repo)
        run(["git", "commit", "-m", msg], cwd=self.repo)
        return run(["git", "rev-parse", "HEAD"], cwd=self.repo).stdout.strip()

    def _merge_pr(self, pr_num, branch, rel, text, commit_msg):
        cur = run(["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=self.repo).stdout.strip()
        run(["git", "checkout", "-b", branch], cwd=self.repo)
        self._write(rel, text)
        sha = self._commit(commit_msg)
        run(["git", "checkout", cur], cwd=self.repo)
        run(
            [
                "git",
                "merge",
                "--no-ff",
                branch,
                "-m",
                f"Merge pull request #{pr_num} from aurora-silicon/{branch}\n\n{commit_msg}",
            ],
            cwd=self.repo,
        )
        return sha

    def _check(self, *extra):
        return run(
            [sys.executable, "-I", SCRIPT, "--repo", self.repo, *extra],
            check=False,
        )

    def test_linear_ancestor_passes(self):
        self._write("extra.c", "int x = 1;\n")
        self._commit("add extra")
        r = self._check("--previous", "dist-release-7.4.0-aurora23", "--candidate", "HEAD")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("CARRYOVER OK", r.stdout)

    def test_missing_pr_on_stale_release_branch_fails(self):
        # Simulate aurora27 branching from aurora23, then #8742 merging onto release/aurora23.
        run(["git", "checkout", "-b", "release/7.4-aurora27"], cwd=self.repo)
        self._write("other.c", "int y = 2;\n")
        self._commit("aurora27 fix")

        run(["git", "checkout", "-b", "release/7.4-aurora23", "dist-release-7.4.0-aurora23"], cwd=self.repo)
        self._merge_pr(8742, "fix/74-altmode-link-wait", "driver.c", "int timeout = 8000;\n", "extend link wait")

        r = self._check(
            "--previous",
            "dist-release-7.4.0-aurora23",
            "--previous",
            "release/7.4-aurora23",
            "--candidate",
            "release/7.4-aurora27",
        )
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("#8742", r.stderr)
        self.assertIn("7.4 #8742 <reason>", r.stderr)

    def test_cherry_picked_patch_id_passes(self):
        run(["git", "checkout", "-b", "release/7.4-aurora23", "dist-release-7.4.0-aurora23"], cwd=self.repo)
        pr_sha = self._merge_pr(8742, "fix/74-altmode-link-wait", "driver.c", "int timeout = 8000;\n", "extend link wait")

        run(["git", "checkout", "-b", "release/7.4-aurora28", "dist-release-7.4.0-aurora23"], cwd=self.repo)
        self._write("other.c", "int y = 2;\n")
        self._commit("aurora28 other fix")
        run(["git", "cherry-pick", pr_sha], cwd=self.repo)

        r = self._check("--previous", "release/7.4-aurora23", "--candidate", "release/7.4-aurora28")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_squashed_pr_cherry_pick_passes(self):
        run(["git", "checkout", "-b", "release/7.4-aurora23", "dist-release-7.4.0-aurora23"], cwd=self.repo)
        run(["git", "checkout", "-b", "fix/two-part"], cwd=self.repo)
        self._write("driver.c", "int timeout = 4000;\n")
        self._commit("part 1")
        self._write("driver.c", "int timeout = 8000;\n")
        self._commit("part 2")
        run(["git", "checkout", "release/7.4-aurora23"], cwd=self.repo)
        run(
            ["git", "merge", "--no-ff", "fix/two-part", "-m", "Merge pull request #9001 from aurora-silicon/fix/two-part"],
            cwd=self.repo,
        )

        run(["git", "checkout", "-b", "release/7.4-aurora28", "dist-release-7.4.0-aurora23"], cwd=self.repo)
        self._write("driver.c", "int timeout = 8000;\n")
        self._commit("squashed port of #9001")

        r = self._check("--previous", "release/7.4-aurora23", "--candidate", "release/7.4-aurora28")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_allowlisted_pr_passes_and_wrong_series_fails(self):
        run(["git", "checkout", "-b", "release/7.4-aurora23", "dist-release-7.4.0-aurora23"], cwd=self.repo)
        self._merge_pr(8742, "fix/74-altmode-link-wait", "driver.c", "int timeout = 8000;\n", "extend link wait")

        run(["git", "checkout", "-b", "release/7.4-aurora28", "dist-release-7.4.0-aurora23"], cwd=self.repo)
        allow = os.path.join(self.tmp.name, "allow.txt")
        with open(allow, "w", encoding="utf-8") as fh:
            fh.write("7.3 #8742 wrong series\n")
        r = self._check("--previous", "release/7.4-aurora23", "--candidate", "HEAD", "--allowlist", allow)
        self.assertEqual(r.returncode, 1)

        with open(allow, "w", encoding="utf-8") as fh:
            fh.write("7.4 #8742 intentionally dropped for test\n")
        r = self._check("--previous", "release/7.4-aurora23", "--candidate", "HEAD", "--allowlist", allow)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("ALLOWED", r.stdout)

    def test_revert_of_previous_release_commit_requires_allowlist(self):
        pr_sha = self._merge_pr(8742, "fix/74-altmode-link-wait", "driver.c", "int timeout = 8000;\n", "extend link wait")
        run(["git", "tag", "dist-release-7.4.0-aurora24"], cwd=self.repo)

        # Revert #8742 after aurora24 was tagged.
        run(["git", "revert", "--no-edit", pr_sha], cwd=self.repo)
        r = self._check("--previous", "dist-release-7.4.0-aurora24", "--candidate", "HEAD")
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("#8742", r.stderr)
        self.assertIn("reverted by", r.stderr)

        # Allowlisting #8742 makes it pass.
        allow = os.path.join(self.tmp.name, "allow.txt")
        with open(allow, "w", encoding="utf-8") as fh:
            fh.write("7.4 #8742 reverted intentionally due to regression\n")
        r = self._check("--previous", "dist-release-7.4.0-aurora24", "--candidate", "HEAD", "--allowlist", allow)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_in_window_add_and_revert_passes(self):
        # Added and reverted AFTER aurora23: was never in aurora23.
        self._write("tmp.c", "int z = 1;\n")
        added = self._commit("temporary change")
        run(["git", "revert", "--no-edit", added], cwd=self.repo)
        r = self._check("--previous", "dist-release-7.4.0-aurora23", "--candidate", "HEAD")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_reapplied_after_revert_passes(self):
        pr_sha = self._merge_pr(8742, "fix/74-altmode-link-wait", "driver.c", "int timeout = 8000;\n", "extend link wait")
        run(["git", "tag", "dist-release-7.4.0-aurora24"], cwd=self.repo)
        run(["git", "revert", "--no-edit", pr_sha], cwd=self.repo)
        run(["git", "cherry-pick", pr_sha], cwd=self.repo)
        r = self._check("--previous", "dist-release-7.4.0-aurora24", "--candidate", "HEAD")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_revert_merge_commit_allowlist_and_reapply(self):
        pr_sha = self._merge_pr(8742, "fix/74-altmode-link-wait", "driver.c", "int timeout = 8000;\n", "extend link wait")
        merge_sha = run(["git", "rev-parse", "HEAD"], cwd=self.repo).stdout.strip()
        run(["git", "tag", "dist-release-7.4.0-aurora24"], cwd=self.repo)

        # Revert the PR merge commit with -m 1.
        run(["git", "revert", "-m", "1", "--no-edit", merge_sha], cwd=self.repo)
        r = self._check("--previous", "dist-release-7.4.0-aurora24", "--candidate", "HEAD")
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("#8742", r.stderr)

        # Allowlisting by PR number must match the reverted merge commit.
        allow = os.path.join(self.tmp.name, "allow.txt")
        with open(allow, "w", encoding="utf-8") as fh:
            fh.write("7.4 #8742 merge reverted intentionally\n")
        r = self._check("--previous", "dist-release-7.4.0-aurora24", "--candidate", "HEAD", "--allowlist", allow)
        self.assertEqual(r.returncode, 0, r.stderr)

        # Re-applying the PR commit after reverting the merge commit must pass without allowlist.
        run(["git", "cherry-pick", pr_sha], cwd=self.repo)
        r = self._check("--previous", "dist-release-7.4.0-aurora24", "--candidate", "HEAD")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_malformed_allowlist_fails_closed(self):
        allow = os.path.join(self.tmp.name, "bad.txt")
        with open(allow, "w", encoding="utf-8") as fh:
            fh.write("7.4 not-an-id reason\n")
        r = self._check("--previous", "dist-release-7.4.0-aurora23", "--candidate", "HEAD", "--allowlist", allow)
        self.assertEqual(r.returncode, 2)


if __name__ == "__main__":
    unittest.main()
