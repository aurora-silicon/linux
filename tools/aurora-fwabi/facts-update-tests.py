#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""facts-update.py must merge new builds and refuse to change released ones.

Control, for each kind on the facts files in the tree: re-merging a build
already in the file changes nothing; a new build with the same values is
recorded as the same interface (also / same_as / builds); a new build with
other values is appended; and the result still passes the generator check
where one applies. A fragment that changes a released build's values is a
conflict. Mutations: a merge that overwrites instead of refusing, and one
that appends a duplicate instead of recording the same interface, must fail.

Usage: tools/aurora-fwabi/facts-update-tests.py [--mutation NAME]
"""
import argparse
import copy
import importlib.util
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent


def module(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), HERE / f'{name}.py')
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


up = module('facts-update')
FILES = {
    'ane': 'drivers/accel/ane/ane-fw-facts.json',
    'ave': 'drivers/media/platform/apple/ave/ave-fw-facts.json',
    'gpu': 'drivers/gpu/drm/asahi/gpu-fw-facts.json',
    'dcp': 'drivers/gpu/drm/apple/dcp-fw-facts.json',
}


def load(kind):
    return json.loads((ROOT / FILES[kind]).read_text())


def fragments(kind, facts):
    """(already present, same values under a new build, new values, conflicting) fragments."""
    f = lambda body: {'kind': kind, **body}
    if kind in ('ane', 'ave'):
        e = facts['builds'][0]
        same = dict(e, build='99Z999')
        same.pop('also', None)
        other = dict(same, text_size=hex(int(e['text_size'], 16) + 0x4000))
        other['build'] = '99Z998'
        bad = dict(e, text_size=hex(int(e['text_size'], 16) + 0x4000))
        return (f({'builds': [copy.deepcopy(e)]}), f({'builds': [same]}),
                f({'builds': [other]}), f({'builds': [bad]}))
    if kind == 'gpu':
        b = next(x for x in facts['builds'] if 'chips' in x)
        other = copy.deepcopy(b['chips'])
        g = next(iter(other))
        other[g]['main_secondary_kind'] += 1
        return (f({'builds': [copy.deepcopy(b)]}), f({'builds': [dict(b, build='99Z999')]}),
                f({'builds': [{'build': '99Z998', 'chips': other}]}),
                f({'builds': [dict(b, chips=other)]}))
    name, i = next(iter(facts['interfaces'].items()))
    other = dict(i, builds=['99Z998'], methods=i['methods'][:-1])
    return (f({'interfaces': {name: copy.deepcopy(i)}}),
            f({'interfaces': {'99.9': dict(i, builds=['99Z999'])}}),
            f({'interfaces': {'99.8': other}}),
            f({'interfaces': {name: dict(i, methods=i['methods'][:-1])}}))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=['overwrite', 'duplicate'])
    a = ap.parse_args()
    if a.mutation == 'overwrite':
        up.Conflict = type('NeverRaised', (Exception,), {})
        real = up.merge_soc_builds
        up.MERGE['ane'] = lambda facts, frag: (facts['builds'].__setitem__(0, frag['builds'][0]), [])[1] \
            if any(e['build'] == frag['builds'][0]['build'] for e in facts['builds']) else real(facts, frag)
    if a.mutation == 'duplicate':
        up.MERGE['ane'] = lambda facts, frag: (facts['builds'].extend(frag['builds']), ['dup'])[1]
    for kind in FILES:
        facts = load(kind)
        present, same, new, bad = fragments(kind, facts)
        f = copy.deepcopy(facts)
        assert up.merge(f, present) == [] and f == facts, f'{kind}: re-merge changed the file'
        f = copy.deepcopy(facts)
        added = up.merge(f, same)
        assert len(added) == 1 and 'same' in added[0], f'{kind}: same values not recorded as the same interface: {added}'
        assert len(json.dumps(f)) - len(json.dumps(facts)) < 200, f'{kind}: same-interface build copied its values'
        f = copy.deepcopy(facts)
        added = up.merge(f, new)
        assert len(added) == 1 and 'new' in added[0], f'{kind}: new values not appended: {added}'
        f = copy.deepcopy(facts)
        try:
            up.merge(f, bad)
        except up.Conflict:
            pass
        else:
            raise AssertionError(f'{kind}: a changed released build was not refused')
    gpu = module('gpu-fw-gen')
    f = load('gpu')
    up.merge(f, fragments('gpu', f)[1])
    p = Path('/tmp') / f'facts-update-gpu-{id(f)}.json'
    p.write_text(json.dumps(f))
    index, builds, aliases = gpu.load(p)
    p.unlink()
    errors, _ = gpu.check(index, builds, gpu.ASAHI)
    assert not errors and '99Z999' in aliases, errors
    print(f'PASS: facts-update merges and refuses correctly for {", ".join(FILES)}')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except AssertionError as e:
        tb = e.__traceback__
        while tb.tb_next:
            tb = tb.tb_next
        print(f'FAIL line {tb.tb_lineno} ({Path(tb.tb_frame.f_code.co_filename).name}): {e}')
        sys.exit(1)
