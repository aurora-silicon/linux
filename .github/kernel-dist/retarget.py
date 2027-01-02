#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Point a distribution checkout at a kernel-dist archive that is not published yet.

Usage: retarget.py CHECKOUT ARCHIVE COMMIT RELEASE [SOURCE]

The repackage jobs of kernel-dist.yml use this to build the distribution
packages while the kernel is still being tested. It rewrites the pin in
sources.json and the copies of it in the kernel recipe, and puts the archive
where the distribution's build looks for a download it already has. The result
is for a test build only: the distribution's own tracker makes the real pin.
SOURCE is GitHub's source tarball of COMMIT, for recipes that also ship it.
"""
import base64
import hashlib
import json
import re
import shutil
import sys
import tarfile
from pathlib import Path

RELEASE = re.compile(r'(\d+\.\d+\.\d+(?:-rc\d+)?)-aurora(\d+)')
COMMIT = re.compile(r'[0-9a-f]{40}')


def digest(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def retarget(root, archive, commit, release, source=None):
    new = RELEASE.fullmatch(release)
    if not new or not COMMIT.fullmatch(commit):
        raise SystemExit(f'retarget: bad release {release!r} or commit {commit!r}')
    sources = root / 'sources.json'
    pin = json.loads(sources.read_text())['kernel-aurora']
    old = RELEASE.fullmatch(pin.get('payload_release', ''))
    if not old:
        raise SystemExit(f'retarget: {root} does not package the shared kernel')
    sha256 = digest(archive)
    replace = {pin['commit']: commit, pin['payload_sha256']: sha256, old[0]: release}
    if source:
        source_sha256 = digest(source)
        replace[pin['sha256']] = source_sha256
        if 'nix_hash' in pin:
            replace[pin['nix_hash']] = 'sha256-' + base64.b64encode(bytes.fromhex(source_sha256)).decode()

    recipes = [path for path in (root / 'packages/linux-aurora', root / 'packages/kernel-aurora') if path.is_dir()]
    files = [sources, *(path for recipe in recipes for path in sorted(recipe.rglob('*')) if path.is_file())]
    if (root / 'kernel/provenance.json').is_file():
        files.append(root / 'kernel/provenance.json')
    changed = []
    for path in files:
        try:
            text = path.read_text()
        except UnicodeDecodeError:
            continue
        result = text
        for before, after in replace.items():
            result = result.replace(before, after)
        if path == sources:
            entry = json.loads(result)
            entry['kernel-aurora']['version'] = new[1]
            result = json.dumps(entry, indent=2, ensure_ascii=False) + '\n'
        elif path.name == 'PKGBUILD':
            result = re.sub(r'(?m)^_auroraver=.*$', f'_auroraver={new[1].replace("-rc", "rc")}', result)
            result = re.sub(r'(?m)^_aurorarel=\d+$', f'_aurorarel={new[2]}', result)
        elif path.name == 'kernel-aurora.spec':
            result = re.sub(r'(?m)^Version: \S+$', f'Version: {new[1].replace("-", "~")}', result)
            result = re.sub(r'(?m)^(Release: (?:\d+\.)?)aurora\d+\.', rf'\g<1>aurora{new[2]}.', result)
        if result != text:
            path.write_text(result)
            changed.append(str(path.relative_to(root)))

    # NixOS reads the options of its modules from a copy of the configuration.
    config = root / 'kernel/config'
    if config.is_file():
        with tarfile.open(archive) as stream:
            data = stream.extractfile(f'kernel-dist-{release}/config').read()
        if config.read_bytes() != data:
            provenance = root / 'kernel/provenance.json'
            provenance.write_text(provenance.read_text().replace(digest(config), hashlib.sha256(data).hexdigest()))
            config.write_bytes(data)
            changed.append('kernel/config')

    # Debian and Ubuntu name a download by its digest, Fedora by its file name;
    # makepkg takes a source file that lies next to the PKGBUILD.
    name = f'kernel-dist-{release}.tar.xz'
    cache = root / 'cache/sources'
    cache.mkdir(parents=True, exist_ok=True)
    copies = [cache / name, cache / f'{sha256}-{name}']
    copies += [recipe / name for recipe in recipes if (recipe / 'PKGBUILD').is_file()]
    for copy in copies:
        shutil.copyfile(archive, copy)
    if source:
        shutil.copyfile(source, cache / f'kernel-aurora-{commit}.tar.gz')
    return changed


if __name__ == '__main__':
    if len(sys.argv) not in (5, 6):
        raise SystemExit(__doc__)
    for path in retarget(Path(sys.argv[1]), Path(sys.argv[2]), *sys.argv[3:5], *map(Path, sys.argv[5:])):
        print(path)
