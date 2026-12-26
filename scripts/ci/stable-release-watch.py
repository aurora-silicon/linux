#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Report a new upstream point release that a branch does not have yet.

  stable-release-watch.py --branch REF [--upstream URL] [--body FILE]

REF's Makefile gives the version it is based on (7.4.2). When upstream has a
newer point release of the same series (v7.4.5), a trial merge of its tag into
REF is made in memory, and the release, the number of its changes and the files
that conflict go to FILE as an issue body. Nothing is checked out, merged or
pushed. A shallow clone gets the rest of its history from origin first. Prints 'title=...' (for $GITHUB_OUTPUT), or 'title=' when REF is up to
date.
"""
import argparse
import re
import subprocess
import sys

UPSTREAM = 'https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git'


def git(*args, ok=(0,)):
    r = subprocess.run(['git', *args], capture_output=True, text=True, errors='replace')
    if r.returncode not in ok:
        sys.exit(f"git {' '.join(args)}: exit {r.returncode}\n{r.stderr}")
    return r


def base_version(makefile):
    """(7, 4, 2) from the top of a kernel Makefile."""
    return tuple(int(re.search(rf'^{name}\s*=\s*(\d+)\s*$', makefile, re.M)[1])
                 for name in ('VERSION', 'PATCHLEVEL', 'SUBLEVEL'))


def newest_point_release(ls_remote, base):
    """Newest vA.B.C of base's series that is newer than base, or None. Release candidates don't count."""
    found = [tuple(map(int, m)) for m in
             re.findall(r'refs/tags/v(\d+)\.(\d+)\.(\d+)$', ls_remote, re.M)]
    newer = [v for v in found if v[:2] == base[:2] and v > base]
    return max(newer, default=None)


def trial_merge(branch, tag):
    """Files that conflict when tag is merged into branch."""
    r = git('merge-tree', '--write-tree', '--name-only', '--no-messages', '-z', branch, tag, ok=(0, 1))
    return sorted(set(f for f in r.stdout.split('\0')[1:] if f))


def issue_body(branch, base, new, changes, conflicts):
    have, want = ('.'.join(map(str, v)) for v in (base, new))
    lines = [f'`{branch}` is based on {have}; upstream released {want}. '
             f'It brings {changes} changes that `{branch}` does not have.', '',
             'Point releases carry security fixes, so please merge it soon '
             '(RELEASES.md, "Upstream stable updates").', '',
             f'- [Changes in {want}](https://cdn.kernel.org/pub/linux/kernel/v{new[0]}.x/ChangeLog-{want})',
             f'- Trial merge: {len(conflicts)} files conflict' + (':' if conflicts else '.')]
    lines += [f'  - `{f}`' for f in conflicts]
    lines += ['', 'The trial merge only looks at the text. Nothing was built or started.', '']
    return '\n'.join(lines)


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument('--branch', required=True)
    p.add_argument('--name', help='branch name for the report (default: REF)')
    p.add_argument('--upstream', default=UPSTREAM)
    p.add_argument('--body', default='body.md')
    args = p.parse_args()
    name = args.name or args.branch

    base = base_version(git('show', f'{args.branch}:Makefile').stdout)
    new = newest_point_release(git('ls-remote', '--tags', args.upstream).stdout, base)
    if not new:
        print('title=')
        return
    tag = 'v' + '.'.join(map(str, new))
    # A daily run only needs the Makefile. Get the history once there is something to merge.
    if git('rev-parse', '--is-shallow-repository').stdout.strip() == 'true':
        git('fetch', '--unshallow', '--no-tags', '--filter=blob:none', 'origin', name)
    git('fetch', '--no-tags', '--filter=blob:none', args.upstream, f'refs/tags/{tag}:refs/tags/{tag}')
    changes = int(git('rev-list', '--count', '--no-merges', f'{args.branch}..{tag}').stdout)
    with open(args.body, 'w') as f:
        f.write(issue_body(name, base, new, changes, trial_merge(args.branch, tag)))
    print(f'title=Merge upstream {tag[1:]} into {name}')


if __name__ == '__main__':
    main()
