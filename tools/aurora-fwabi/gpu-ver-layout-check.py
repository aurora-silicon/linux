#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the per-version (#[ver]) fields of the classic GPU firmware structs against the kext facts.

The classic asahi driver (drivers/gpu/drm/asahi/fw/) defines each firmware struct once, with
#[ver(...)] conditions on the fields that exist only for some GPU generations (G) and firmware
versions (V). rust/macros/versions.rs lists the order of both and the (G, V) combinations the
driver instantiates. drivers/gpu/drm/asahi/gpu-ver-fields.json gives, for each combination and
each covered struct, the offsets and widths of every load and store the macOS kext of that
firmware (kernelcache of the release's restore image) makes to the object.

For each struct in STRUCTS this check computes its layout per combination from the Rust
definition (repr(C), the packed(1) pointer and U64 types, Pad<N>, Array<N, T>, [T; N], nested and
tuple structs, repr(u32) enums) and proves:

  FIT       every access lands on the start of a field of that combination's layout and is no
            wider than the field, or covers whole consecutive fields exactly (a paired store);
  GATES     every #[ver] field of the struct is either needed by the facts (in some combination,
            flipping its condition makes an access miss) or listed in UNEVIDENCED with its
            reason; a listed field that the facts need fails (move it out of the list).

BINDINGS are the source files whose every #[ver] is a field gate of a struct in STRUCTS: their
inventory row (`#[ver(`) is proven by this check.

Usage: tools/aurora-fwabi/gpu-ver-layout-check.py [--facts JSON] [--root DIR]
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FACTS = 'drivers/gpu/drm/asahi/gpu-ver-fields.json'
FW = 'drivers/gpu/drm/asahi/fw'
MACRO = 'rust/macros/versions.rs'

# Covered struct -> its source under drivers/gpu/drm/asahi.
STRUCTS = {
    'QueueInfo': 'fw/workqueue.rs',
}
# Gated fields no kext access needs, with the reason: struct -> {field: reason}.
UNEVIDENCED = {
    'QueueInfo': {
        'unk_b0': 'last field: it changes only the struct size, and the kext neither touches it nor '
                  'sizes the object by itself (the clear covers the whole channel block)',
    },
}

PRIM = {'u8': (1, 1), 'i8': (1, 1), 'u16': (2, 2), 'i16': (2, 2), 'u32': (4, 4), 'i32': (4, 4),
        'F32': (4, 4), 'u64': (8, 8), 'i64': (8, 8), 'bool': (1, 1), 'usize': (8, 8),
        'AtomicU32': (4, 4), 'AtomicI32': (4, 4), 'AtomicU64': (8, 8),
        # repr(C, packed(1)) wrappers (types.rs, object.rs).
        'U32': (4, 1), 'U64': (8, 1), 'GpuPointer': (8, 1), 'GpuWeakPointer': (8, 1)}


def agx_versions(root):
    """(gens, versions, combos) from rust/macros/versions.rs AGX_VERSIONS."""
    text = (root / MACRO).read_text()
    m = re.search(r'static AGX_VERSIONS: VersionConfig = VersionConfig \{(.*?)\n\};', text, re.S)
    assert m, f'{MACRO}: no AGX_VERSIONS'
    body = m[1]
    enums = re.search(r'enums: &\[(.*?)\],\n\s*versions:', body, re.S)[1]
    lists = [re.findall(r'"(\w+)"', x) for x in re.findall(r'&\[([^\]]*)\]', enums)]
    assert len(lists) == 2, f'{MACRO}: expected the G and V enums'
    combos = [tuple(re.findall(r'"(\w+)"', x)) for x in
              re.findall(r'&\[([^\]]*)\]', re.search(r'versions: &\[(.*?)\n\s*\],', body, re.S)[1])]
    assert combos and all(len(c) == 2 for c in combos), f'{MACRO}: no (G, V) combinations'
    return lists[0], lists[1], combos


class Model:
    """Struct layouts of the classic firmware sources for one (G, V)."""

    def __init__(self, text, gens, vers):
        self.gens, self.vers = gens, vers
        self.structs, self.enums = {}, set()
        for m in re.finditer(r'((?:#\[[^\]]*\]\s*)*)pub\(crate\)\s+struct\s+(\w+)(?:<[^>{]*>)?\s*\{(.*?)\n\s*\}',
                             text, re.S):
            attrs, name, body = m.groups()
            fields, cond = [], None
            for line in body.splitlines():
                line = re.sub(r'\s*//.*$', '', line).strip()
                if not line:
                    continue
                c = re.fullmatch(r'#\[ver\((.*)\)\]', line)
                if c:
                    cond = c[1]
                    continue
                f = re.fullmatch(r'(?:pub(?:\(crate\))?\s+)?(\w+)\s*:\s*(.+?),', line)
                if f:
                    fields.append((f[1], f[2], cond))
                    cond = None
            self.structs.setdefault(name, (fields, 'packed' in attrs and 'repr(C, packed' in attrs))
        for m in re.finditer(r'((?:#\[[^\]]*\]\s*)*)pub\(crate\)\s+struct\s+(\w+)\s*\(([^;]*?)\);', text, re.S):
            attrs, name, body = m.groups()
            tys = [re.sub(r'^pub(?:\(crate\))?\s+', '', x.strip()) for x in body.split(',') if x.strip()]
            self.structs.setdefault(name, ([(f'{i}', t, None) for i, t in enumerate(tys)],
                                           'repr(C, packed' in attrs))
        self.enums = set(re.findall(r'#\[repr\(u32\)\]\s*(?:#\[[^\]]*\]\s*)*pub\(crate\)\s+enum\s+(\w+)', text))

    def holds(self, cond, g, v, flip=None):
        if cond is None:
            return True
        e = re.sub(r'\bV\s*(>=|<=|<|>|==|!=)\s*(V\w+)',
                   lambda m: f'{self.vers.index(v)} {m[1]} {self.vers.index(m[2])}', cond)
        e = re.sub(r'\bG\s*(>=|<=|<|>|==|!=)\s*(G\w+)',
                   lambda m: f'{self.gens.index(g)} {m[1]} {self.gens.index(m[2])}', e)
        assert re.fullmatch(r'[\d\s<>=!&|()]+', e), f'condition not understood: {cond}'
        return eval(e.replace('&&', ' and ').replace('||', ' or '))

    @staticmethod
    def norm(t):
        t = t.strip()
        for _ in range(3):
            t = re.sub(r"<'\w+>$", '', t)
            t = re.sub(r'::ver$', '', t)
            t = re.sub(r'^(?:super::|crate::|raw::|[a-z_]\w*::)+(?=[A-Z])', '', t)
        m = re.fullmatch(r'Option<(.+)>', t)
        if m and re.match(r'Gpu\w*Pointer\b', m[1]):
            t = m[1]
        if re.match(r'Gpu(?:Weak)?Pointer\b', t):
            t = 'GpuWeakPointer' if t.startswith('GpuWeak') else 'GpuPointer'
        return t

    def layout(self, t, g, v, flip=None, pre=''):
        """(size, align, [(offset, size, path)]) of type t; flip = (struct, field) negates that field's gate."""
        t = self.norm(t)
        if t in PRIM:
            return PRIM[t][0], PRIM[t][1], [(0, PRIM[t][0], pre)]
        if t in self.enums:
            return 4, 4, [(0, 4, pre)]
        m = re.fullmatch(r'Pad<(\w+)>', t)
        if m:
            return int(m[1], 0), 1, []
        m = re.fullmatch(r'Array<(\w+),\s*(.+)>', t) or re.fullmatch(r'\[(.+);\s*(\w+)\]', t)
        if m:
            n, et = (int(m[1], 0), m[2]) if t.startswith('Array') else (int(m[2], 0), m[1])
            sz, al, leaves = self.layout(et, g, v, flip, pre + '[0]')
            return sz * n, al, leaves
        assert t in self.structs, f'type not understood: {t}'
        fields, packed = self.structs[t]
        off, align, out = 0, 1, []
        for name, ft, cond in fields:
            on = self.holds(cond, g, v)
            if flip == (t, name):
                on = not on
            if not on:
                continue
            sz, al, leaves = self.layout(ft, g, v, flip, f'{pre}.{name}' if pre else name)
            al = 1 if packed else al
            off = -(-off // al) * al
            out += [(off + o, s, p) for o, s, p in leaves]
            off += sz
            align = max(align, al)
        return -(-off // align) * align, align, out


def fits(leaves, off, width):
    """An access fits when it starts a field and is no wider, or covers whole consecutive fields exactly."""
    starts = {}
    for o, s, _ in leaves:
        starts.setdefault(o, s)
    if off not in starts:
        return False
    if width <= starts[off]:
        return True
    pos = off
    while pos < off + width:
        if pos not in starts:
            return False
        pos += starts[pos]
    return pos == off + width


def check(root, facts):
    """(errors, accesses checked, gates proven)."""
    gens, vers, combos = agx_versions(root)
    text = '\n'.join(p.read_text() for p in sorted((root / FW).glob('*.rs')))
    model = Model(text, gens, vers)
    errs, n, proven = [], 0, 0
    names = [f"{c['gen']} {c['version']}" for c in facts['combos']]
    missing = [f'{g} {v}' for g, v in combos if f'{g} {v}' not in names]
    if missing:
        errs.append(f'facts lack the instantiated combinations {", ".join(missing)}')
    for struct in STRUCTS:
        obj = facts['objects'].get(struct)
        if obj is None:
            errs.append(f'{struct}: not in the facts')
            continue
        gated = [f for f, _, c in model.structs[struct][0] if c]

        def misses(flip=None):
            bad = []
            for g, v in combos:
                acc = obj.get(f'{g} {v}', {}).get('access', [])
                _, _, leaves = model.layout(struct, g, v, flip)
                bad += [(g, v, a) for a in acc if not fits(leaves, int(a[0], 16), a[1])]
            return bad
        for g, v, (o, w, kind) in misses():
            errs.append(f'{struct} ({g} {v}): {kind} {o} width {w} is not a field of the layout')
        n += sum(len(obj.get(f'{g} {v}', {}).get('access', [])) for g, v in combos)
        listed = UNEVIDENCED.get(struct, {})
        for f in gated:
            needed = bool(misses((struct, f)))
            if needed and f in listed:
                errs.append(f'{struct}.{f} is listed as unevidenced, but the facts need its gate')
            elif not needed and f not in listed:
                errs.append(f'{struct}.{f}: no access needs its #[ver] gate (list it in UNEVIDENCED with a reason)')
            proven += needed
        for f in listed:
            if f not in gated:
                errs.append(f'{struct}.{f} is listed in UNEVIDENCED but is not a gated field')
    return errs, n, proven


def bindings(root):
    """[(path under drivers/gpu/drm/asahi, '#[ver(')] for each file whose every #[ver] gates a field of a
    struct in STRUCTS."""
    out = []
    for path in sorted(set(STRUCTS.values())):
        text = (root / 'drivers/gpu/drm/asahi' / path).read_text()
        mine = [s for s, p in STRUCTS.items() if p == path]
        inside = 0
        for s in mine:
            m = re.search(rf'pub\(crate\)\s+struct\s+{s}\b[^{{]*\{{(.*?)\n\s*\}}', text, re.S)
            inside += len(re.findall(r'#\[ver\(', m[1])) if m else 0
        if inside and inside == len(re.findall(r'#\[ver\(', text)):
            out.append((path, '#[ver('))
    return out


BINDINGS = bindings(ROOT)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--facts', default=None)
    ap.add_argument('--root', type=Path, default=ROOT)
    a = ap.parse_args()
    facts = json.loads(Path(a.facts or a.root / FACTS).read_text())
    assert facts.get('kind') == 'gpu-ver-fields', 'not a gpu-ver-fields facts file'
    errs, n, proven = check(a.root, facts)
    for e in errs:
        print(f'FAIL: {e}')
    if errs:
        return 1
    print(f'PASS: {n} kext accesses fit {len(STRUCTS)} struct layouts in every instantiated (G, V); '
          f'{proven} #[ver] gates needed by the facts, {sum(len(x) for x in UNEVIDENCED.values())} listed; '
          f'{len(bindings(a.root))} files bound')
    return 0


if __name__ == '__main__':
    sys.exit(main())
