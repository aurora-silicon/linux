#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Fail when a pull request or commit from a previous release is missing.

Compares a candidate commit against one or more previous release refs (for
example, the prior dist-release-<ver>-aurora<N> tag and any older
release/<series>-aurora* branch tips). A change from a previous release counts
as present if its commit is an ancestor of the candidate, or if the candidate
carries a commit with the same stable git patch-id (including a squashed PR
cherry-pick). Explicit reverts of commits contained in a previous release also
fail unless listed in the intended-removals file.

Exit codes:
  0: all previous-release PRs and commits are present or explicitly allowed
  1: one or more PRs or commits are missing without an allowlist entry
  2: invocation, git, or allowlist error (fail closed)
"""

import argparse
import os
import re
import subprocess
import sys

PR_MERGE_RE = re.compile(r"^Merge pull request #(\d+)\b")
PR_SUBJECT_RE = re.compile(r"\(#(\d+)\)\s*$")
REVERT_LINE_RE = re.compile(r"^This reverts commit ([0-9a-f]{7,40})\b", re.M)
HEX_SHA_RE = re.compile(r"^[0-9a-f]{12,40}$")
PR_ID_RE = re.compile(r"^#(\d+)$")
SERIES_RE = re.compile(r"^(\*|\d+\.\d+)$")


class CheckError(Exception):
    pass


def git(repo, *args, inp=None, check=True):
    p = subprocess.run(
        ["git", "-C", repo, *args],
        input=inp,
        capture_output=True,
    )
    if check and p.returncode != 0:
        msg = p.stderr.decode(errors="replace").strip()[:300]
        raise CheckError(f"git {' '.join(args)} failed: {msg}")
    return p


def rev_parse(repo, ref):
    return git(repo, "rev-parse", "--verify", f"{ref}^{{commit}}").stdout.decode().strip()


def is_ancestor(repo, anc, desc):
    return git(repo, "merge-base", "--is-ancestor", anc, desc, check=False).returncode == 0


def detect_series(repo, cand):
    mk = git(repo, "show", f"{cand}:Makefile").stdout.decode(errors="replace")
    m_ver = re.search(r"^VERSION\s*=\s*(\d+)$", mk, re.M)
    m_pl = re.search(r"^PATCHLEVEL\s*=\s*(\d+)$", mk, re.M)
    if not (m_ver and m_pl):
        raise CheckError(f"could not read VERSION/PATCHLEVEL from {cand[:12]}:Makefile")
    return f"{m_ver.group(1)}.{m_pl.group(1)}"


def load_allowlist(path):
    """Return dict[series -> list[(entry_type, value, reason)]]."""
    entries = {}
    if not path:
        return entries
    try:
        with open(path, encoding="utf-8") as fh:
            lines = fh.readlines()
    except OSError as exc:
        raise CheckError(f"cannot read allowlist {path}: {exc}") from exc

    for lineno, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 2)
        if len(parts) != 3:
            raise CheckError(
                f"{path}:{lineno}: expected '<series> <#pr|sha> <reason>', got {raw.strip()!r}"
            )
        series, ident, reason = parts[0], parts[1].lower(), parts[2].strip()
        if not SERIES_RE.match(series):
            raise CheckError(f"{path}:{lineno}: invalid series {series!r}")
        if m := PR_ID_RE.match(ident):
            kind, val = "pr", m.group(1)
        elif HEX_SHA_RE.match(ident):
            kind, val = "sha", ident
        else:
            raise CheckError(
                f"{path}:{lineno}: identifier must be #<pr> or 12..40 hex sha, got {parts[1]!r}"
            )
        if not reason:
            raise CheckError(f"{path}:{lineno}: missing reason")
        entries.setdefault(series, []).append((kind, val, reason))
    return entries


def allow_reason(allowlist, series, pr_num=None, shas=()):
    """Return matching allowlist reason if PR or all given commit SHAs are allowed."""
    rules = allowlist.get(series, []) + allowlist.get("*", [])
    if not rules:
        return None
    if pr_num is not None:
        for kind, val, reason in rules:
            if kind == "pr" and val == str(pr_num):
                return f"#{pr_num} ({reason})"
    if shas:
        reasons = []
        for sha in shas:
            matched = None
            for kind, val, reason in rules:
                if kind == "sha" and sha.startswith(val):
                    matched = reason
                    break
            if matched is None:
                return None
            reasons.append(matched)
        return reasons[0]
    return None


def patch_ids_for_commits(repo, shas, cache=None):
    if not shas:
        return {}
    if cache is None:
        cache = {}
    todo = [s for s in shas if s not in cache]
    if todo:
        inp = "".join(s + "\n" for s in todo).encode()
        diff = git(repo, "diff-tree", "--stdin", "-p", "--no-ext-diff", inp=inp).stdout
        if diff:
            out = git(repo, "patch-id", "--stable", inp=diff).stdout.decode(errors="replace")
            for line in out.splitlines():
                parts = line.split()
                if len(parts) == 2:
                    cache[parts[1]] = parts[0]
        for s in todo:
            cache.setdefault(s, None)
    return {s: cache[s] for s in shas if cache.get(s)}


def diff_patch_id(repo, a, b):
    diff = git(repo, "diff-tree", "-p", "--no-ext-diff", a, b).stdout
    if not diff:
        return None
    out = git(repo, "patch-id", "--stable", inp=diff).stdout.decode(errors="replace").strip()
    return out.split()[0] if out else None


def commit_subject(repo, sha):
    return git(repo, "log", "-1", "--format=%s", sha).stdout.decode(errors="replace").strip()


def commit_parents(repo, sha):
    out = git(repo, "rev-list", "--parents", "-n", "1", sha).stdout.decode().strip().split()
    return out[1:] if len(out) > 1 else []


def pr_of_commit_in_ref(repo, sha, ref):
    """Best-effort PR number for a commit reachable from ref."""
    subj = commit_subject(repo, sha)
    if m := PR_MERGE_RE.match(subj):
        return m.group(1)
    if m := PR_SUBJECT_RE.search(subj):
        return m.group(1)
    # Find earliest PR merge commit on the ancestry path from sha to ref.
    # Do not pass -n 1 with --reverse: git applies -n before reversing.
    out = git(
        repo,
        "log",
        "--merges",
        "--ancestry-path",
        "--reverse",
        "--grep=^Merge pull request #[0-9]",
        "--format=%s",
        f"{sha}..{ref}",
        check=False,
    ).stdout.decode(errors="replace")
    for line in out.splitlines():
        if m := PR_MERGE_RE.match(line.strip()):
            return m.group(1)
    return None


def commit_files(repo, shas):
    """Return set of file paths touched by the given commits (no blob fetch needed)."""
    if not shas:
        return set()
    inp = "".join(s + "\n" for s in shas).encode()
    out = git(
        repo,
        "diff-tree",
        "--stdin",
        "--no-commit-id",
        "--name-only",
        "-r",
        "-m",
        "--first-parent",
        inp=inp,
    ).stdout.decode(errors="replace")
    return {line.strip() for line in out.splitlines() if line.strip()}


def check_against_previous(repo, cand, prev_ref, series, allowlist, check_reverts=True, pid_cache=None):
    if pid_cache is None:
        pid_cache = {}
    prev = rev_parse(repo, prev_ref)
    mb_out = git(repo, "merge-base", prev, cand, check=False).stdout.decode().split()
    if not mb_out:
        raise CheckError(
            f"no common ancestor between {prev_ref} ({prev[:12]}) and {cand[:12]} "
            "(history truncated?)"
        )
    base = mb_out[0]

    cand_commits = [
        line.strip()
        for line in git(repo, "rev-list", "--no-merges", f"{base}..{cand}").stdout.decode().splitlines()
        if line.strip()
    ]

    def cand_pids_for_paths(paths):
        """Compute stable patch-ids only for base..cand commits touching paths."""
        if not cand_commits or not paths:
            return {}
        subset = [
            line.strip()
            for line in git(
                repo,
                "rev-list",
                "--no-merges",
                f"{base}..{cand}",
                "--",
                *sorted(paths),
            ).stdout.decode().splitlines()
            if line.strip()
        ]
        return patch_ids_for_commits(repo, subset, pid_cache)

    missing = []
    allowed = []

    # 1. Non-ancestor commits / PRs present in prev_ref but not reachable from cand.
    if prev != base:
        fp_out = git(
            repo,
            "log",
            "--first-parent",
            "--format=%H\t%P\t%s",
            f"{cand}..{prev}",
        ).stdout.decode(errors="replace")
        fp_entries = [l.split("\t", 2) for l in fp_out.splitlines() if l.strip()]

        # Precompute patch-ids for non-merge commits in cand..prev, and only
        # diff base..cand commits whose touched paths overlap cand..prev.
        all_prev_nonmerge = [
            l.strip()
            for l in git(repo, "rev-list", "--no-merges", f"{cand}..{prev}").stdout.decode().splitlines()
            if l.strip()
        ]
        prev_pids = patch_ids_for_commits(repo, all_prev_nonmerge, pid_cache)
        prev_paths = commit_files(repo, all_prev_nonmerge)
        cand_pids = set(cand_pids_for_paths(prev_paths).values())

        for sha, parents_str, subj in fp_entries:
            parents = parents_str.split()
            m_pr = PR_MERGE_RE.match(subj)
            if len(parents) >= 2 and m_pr:
                pr_num = m_pr.group(1)
                pr_commits = [
                    l.strip()
                    for l in git(
                        repo, "rev-list", "--no-merges", f"{parents[0]}..{sha}"
                    ).stdout.decode().splitlines()
                    if l.strip()
                ]
                unmatched = [
                    c
                    for c in pr_commits
                    if not is_ancestor(repo, c, cand)
                    and prev_pids.get(c) not in cand_pids
                ]
                if not unmatched:
                    continue
                # Also allow a squashed cherry-pick whose combined diff matches.
                merged_pid = diff_patch_id(repo, parents[0], sha)
                if merged_pid and merged_pid in cand_pids:
                    continue
                if reason := allow_reason(allowlist, series, pr_num=pr_num, shas=unmatched):
                    allowed.append((prev_ref, f"#{pr_num}", subj, reason))
                else:
                    missing.append(
                        {
                            "source": prev_ref,
                            "kind": "missing",
                            "pr": pr_num,
                            "shas": unmatched,
                            "subject": subj,
                        }
                    )
            elif len(parents) >= 2:
                # Non-PR merge commit: check its non-merge commits individually.
                sub_commits = [
                    l.strip()
                    for l in git(
                        repo, "rev-list", "--no-merges", f"{parents[0]}..{sha}"
                    ).stdout.decode().splitlines()
                    if l.strip()
                ]
                for c in sub_commits:
                    if is_ancestor(repo, c, cand) or prev_pids.get(c) in cand_pids:
                        continue
                    c_subj = commit_subject(repo, c)
                    c_pr = (m := PR_SUBJECT_RE.search(c_subj)) and m.group(1)
                    if reason := allow_reason(allowlist, series, pr_num=c_pr, shas=(c,)):
                        allowed.append((prev_ref, c[:12], c_subj, reason))
                    else:
                        missing.append(
                            {
                                "source": prev_ref,
                                "kind": "missing",
                                "pr": c_pr,
                                "shas": [c],
                                "subject": c_subj,
                            }
                        )
            else:
                if prev_pids.get(sha) in cand_pids:
                    continue
                c_pr = (m := PR_SUBJECT_RE.search(subj)) and m.group(1)
                if reason := allow_reason(allowlist, series, pr_num=c_pr, shas=(sha,)):
                    allowed.append((prev_ref, f"#{c_pr}" if c_pr else sha[:12], subj, reason))
                else:
                    missing.append(
                        {
                            "source": prev_ref,
                            "kind": "missing",
                            "pr": c_pr,
                            "shas": [sha],
                            "subject": subj,
                        }
                    )

    # 2. Explicit reverts in base..cand of commits that were contained in prev.
    if check_reverts and cand_commits:
        revert_commits = [
            line.strip()
            for line in git(
                repo,
                "rev-list",
                "--no-merges",
                "--grep=This reverts commit ",
                f"{base}..{cand}",
            ).stdout.decode().splitlines()
            if line.strip()
        ]
        if revert_commits:
            chron = list(reversed(cand_commits))
            chron_pos = {sha: i for i, sha in enumerate(chron)}
            for c in reversed(revert_commits):
                idx = chron_pos[c]
                body = git(repo, "log", "-1", "--format=%B", c).stdout.decode(errors="replace")
                for rev_match in REVERT_LINE_RE.finditer(body):
                    target = rev_match.group(1)
                    p = git(repo, "rev-parse", "--verify", f"{target}^{{commit}}", check=False)
                    if p.returncode != 0:
                        continue
                    target_sha = p.stdout.decode().strip()
                    if not is_ancestor(repo, target_sha, prev):
                        continue
                    # Check if later commits in base..cand re-applied the reverted change
                    # (handling both single commits and reverted merge commits).
                    later_commits = chron[idx + 1 :]
                    t_parents = commit_parents(repo, target_sha)
                    reapplied = False
                    if later_commits:
                        t_paths = commit_files(repo, [target_sha])
                        if t_paths:
                            later_touched = set(
                                git(
                                    repo,
                                    "rev-list",
                                    "--no-merges",
                                    f"{c}..{cand}",
                                    "--",
                                    *sorted(t_paths),
                                ).stdout.decode().splitlines()
                            )
                            later_sub = [lc for lc in later_commits if lc in later_touched]
                        else:
                            later_sub = []
                        later_pids = set(patch_ids_for_commits(repo, later_sub, pid_cache).values())
                        if len(t_parents) >= 2:
                            merged_pid = diff_patch_id(repo, t_parents[0], target_sha)
                            if merged_pid and merged_pid in later_pids:
                                reapplied = True
                            else:
                                sub_shas = [
                                    s.strip()
                                    for s in git(
                                        repo, "rev-list", "--no-merges", f"{t_parents[0]}..{target_sha}"
                                    ).stdout.decode().splitlines()
                                    if s.strip()
                                ]
                                sub_pids = patch_ids_for_commits(repo, sub_shas, pid_cache)
                                if sub_shas and all(sub_pids.get(s) in later_pids for s in sub_shas):
                                    reapplied = True
                        else:
                            target_pid = patch_ids_for_commits(repo, [target_sha], pid_cache).get(target_sha)
                            if target_pid and target_pid in later_pids:
                                reapplied = True
                    if reapplied:
                        continue
                    t_subj = commit_subject(repo, target_sha)
                    t_pr = pr_of_commit_in_ref(repo, target_sha, prev)
                    if reason := allow_reason(allowlist, series, pr_num=t_pr, shas=(target_sha,)):
                        allowed.append(
                            (prev_ref, f"#{t_pr}" if t_pr else target_sha[:12], t_subj, reason)
                        )
                    else:
                        missing.append(
                            {
                                "source": prev_ref,
                                "kind": f"reverted by {c[:12]}",
                                "pr": t_pr,
                                "shas": [target_sha],
                                "subject": t_subj,
                            }
                        )

    return missing, allowed


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", default=".", help="Path to git repository")
    ap.add_argument("--candidate", default="HEAD", help="Candidate commit/ref to check")
    ap.add_argument(
        "--previous",
        action="append",
        required=True,
        help="Previous release tag or branch ref (may be repeated)",
    )
    ap.add_argument("--series", default=None, help="Kernel series X.Y (default: read Makefile)")
    ap.add_argument("--allowlist", default=None, help="Path to intended-removals.txt")
    ap.add_argument(
        "--no-check-reverts",
        action="store_true",
        help="Do not flag explicit git-revert commits of previous-release commits",
    )
    args = ap.parse_args(argv)

    try:
        cand = rev_parse(args.repo, args.candidate)
        series = args.series or detect_series(args.repo, cand)
        allowlist_path = args.allowlist
        if allowlist_path is None:
            default_path = os.path.join(args.repo, ".github", "kernel-dist", "intended-removals.txt")
            if os.path.exists(default_path):
                allowlist_path = default_path
        allowlist = load_allowlist(allowlist_path)

        all_missing = []
        all_allowed = []
        seen_keys = set()
        pid_cache = {}
        for prev_ref in args.previous:
            missing, allowed = check_against_previous(
                args.repo,
                cand,
                prev_ref,
                series,
                allowlist,
                check_reverts=not args.no_check_reverts,
                pid_cache=pid_cache,
            )
            for item in missing:
                key = (item["pr"], tuple(item["shas"]))
                if key not in seen_keys:
                    seen_keys.add(key)
                    all_missing.append(item)
            all_allowed.extend(allowed)
    except CheckError as exc:
        print(f"::error::carryover check error: {exc}", file=sys.stderr)
        return 2

    for src, ident, subj, reason in all_allowed:
        print(f"ALLOWED ({src}): {ident} {subj} — {reason}")

    if all_missing:
        print(
            f"::error::candidate {cand[:12]} ({series}) is missing {len(all_missing)} "
            f"pull request(s)/commit(s) from previous release(s):",
            file=sys.stderr,
        )
        for item in all_missing:
            ident = f"#{item['pr']}" if item["pr"] else item["shas"][0]
            short_shas = ",".join(s[:12] for s in item["shas"])
            print(
                f"  - [{item['kind']}] from {item['source']}: {ident} ({short_shas}) {item['subject']}",
                file=sys.stderr,
            )
            print(
                f"    If intentional, add to .github/kernel-dist/intended-removals.txt: "
                f"{series} {ident} <reason>",
                file=sys.stderr,
            )
        return 1

    print(
        f"CARRYOVER OK: {cand[:12]} ({series}) preserves all PRs/commits from "
        f"{', '.join(args.previous)} ({len(all_allowed)} intended removal(s) allowed)."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
