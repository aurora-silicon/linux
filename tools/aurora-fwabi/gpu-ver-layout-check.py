#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the per-version (#[ver]) fields of the classic GPU firmware structs against the firmware facts.

The classic asahi driver (drivers/gpu/drm/asahi/fw/) defines each firmware struct once, with
#[ver(...)] conditions on the fields that exist only for some GPU generations (G) and firmware
versions (V). rust/macros/versions.rs lists the order of both and the (G, V) combinations the
driver instantiates. drivers/gpu/drm/asahi/gpu-ver-fields.json gives, for each combination and
each covered struct, the offsets and widths of every load and store made to the object by the
macOS side of that firmware release: the AGX kext of the release's restore-image kernelcache
(objects it builds or resets) or the ARM GPU firmware of the same restore image (objects it reads,
e.g. each microsequence op through the interpreter's op pointer, each Run* work command and the
objects its pointers lead to). Kind 'ptr' marks a load whose value the firmware then uses as the
base of further accesses.

For each struct in STRUCTS this check computes its layout per combination from the Rust
definition (repr(C), the packed(1) pointer and U32/U64 types, Pad<N>, Array<N, T> with literal,
const or constant-expression N, [T; N], nested and tuple structs, repr(u32) enums; op headers are
u32; a struct name resolves in its own file first) and proves:

  FIT       every access lands on the start of a field of that combination's layout and is no
            wider than the field, or covers whole consecutive fields exactly (a paired access), or
            lies inside one opaque byte array, or reads the high word of an 8-byte field; a 'ptr'
            access must be 8 bytes at the start of a GPU pointer field (or inside an opaque byte
            array); an access
            that starts inside a field listed in UNMATCHED (with the reason) may miss, and is then
            not used as evidence;
  GATES     every #[ver] field of the struct and of the structs embedded in it is either needed by
            the facts (in some combination, flipping its condition makes an access miss) or listed
            in UNEVIDENCED with its reason; a listed field that the facts need fails.

BINDINGS are the source files whose every #[ver] is a field gate of a struct in STRUCTS or of a
struct embedded in one: their inventory row (`#[ver(`) is proven by this check.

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
# Driver files outside fw/ that define types the firmware structs embed (EventValue).
EXTRA = ['drivers/gpu/drm/asahi/event.rs']

# Covered object (facts key: `module::Struct`, or the bare struct name in its own module) -> its
# source under drivers/gpu/drm/asahi.
STRUCTS = {
    'QueueInfo': 'fw/workqueue.rs',
    'microseq::Timestamp': 'fw/microseq.rs',
    'microseq::StartVertex': 'fw/microseq.rs',
    'microseq::FinalizeVertex': 'fw/microseq.rs',
    'microseq::StartFragment': 'fw/microseq.rs',
    'microseq::FinalizeFragment': 'fw/microseq.rs',
    'microseq::StartCompute': 'fw/microseq.rs',
    'microseq::FinalizeCompute': 'fw/microseq.rs',
    'vertex::RunVertex': 'fw/vertex.rs',
    'vertex::JobParameters1': 'fw/vertex.rs',
    'vertex::TilingParameters': 'fw/vertex.rs',
    'fragment::RunFragment': 'fw/fragment.rs',
    'fragment::JobParameters1': 'fw/fragment.rs',
    'fragment::JobParameters2': 'fw/fragment.rs',
    'compute::RunCompute': 'fw/compute.rs',
    'compute::JobParameters1': 'fw/compute.rs',
    'compute::JobParameters2': 'fw/compute.rs',
    'event::Notifier': 'fw/event.rs',
}
# Gated fields no access needs, with the reason: struct -> {field: reason}.
UNEVIDENCED = {
    'QueueInfo': {
        'unk_b0': 'last field: it changes only the struct size, and the kext neither touches it nor '
                  'sizes the object by itself (the clear covers the whole channel block)',
    },
    'FinalizeCompute': {
        'unk_79': 'last field (V >= V13_0B4): it changes only the op size; no firmware access '
                  'lies in it',
    },
    'RunVertex': {
        f: 'trailing (V >= V13_0B4): it changes only the command size; the firmware accesses end at '
           '0x594 (0x880 on G14X), before it'
        for f in ('unk_ts', 'unk_5dd_8')
    },
    'RunCompute': {
        'unk_flag': 'accessed as 4 bytes at 0x305 (0x865 on G14X), but with the gate flipped that '
                    'access lies inside the opaque unk_pad array, so it fits either way; V12 '
                    'accesses end at 0x2d1, before it',
        'unk_pad': 'last field (V >= V13_0B4): it changes only the command size; the firmware '
                   'accesses end at 0x309 (0x869 on G14X), before it',
    },
    'NotifierState': {
        'unk_a8_g14_0': 'trailing Pad<4> (G >= G14, V < V13_0B4): it changes only the object size; '
                        'the firmware accesses end at 0xbc, before it',
        'unk_buf': 'last field (V >= V13_0B4): it changes only the object size; the firmware '
                   'accesses end at 0xa8, before it',
    },
}
# Accesses that do not fit the Rust split of a region, with the reason (they are not evidence):
# object -> {field: reason}. A listed field excuses the accesses that start inside it and do not fit
# (in any combination); accesses there that fit stay evidence. A listed field must excuse one.
UNMATCHED = {
    'microseq::FinalizeVertex': {
        f: 'the firmware loads the 32 bytes at 0x4c..0x6c as four 8-byte words (0x4c, 0x54, 0x5c, '
           '0x64); Rust splits 0x48..0x6c into U64 and u32 fields on other boundaries (the last word, '
           '0x64, happens to cover unk_64 and unk_68 and is kept)'
        for f in ('unk_48', 'unk_54', 'unk_58')
    },
    'vertex::JobParameters1': {
        'unk_118': 'the firmware loads 8 bytes at unk_118 (0x118 on G13, 0xd0 on G14); Rust declares '
                   'it as u32 followed by padding',
    },
    'compute::JobParameters1': {
        'iogpu_unk_40': 'the firmware loads 8 bytes at 0x60; Rust declares iogpu_unk_40 as u32 '
                        'followed by padding',
    },
    'compute::JobParameters2': {
        'unk_0_0': 'the firmware stores 8 bytes at 0x0 (V >= V13_0B4); Rust splits them into '
                   'unk_0_0 (u32) and the start of the opaque unk_0 array',
    },
    'microseq::FinalizeCompute': {
        'has_attachments': 'the firmware loads 8 bytes at 0x5d and at 0x65 (V >= V13_0B4); Rust declares '
                           'has_attachments as u32 at 0x5c, so 0x5d straddles it (0x65 lies inside the '
                           'opaque unk_64 array and is kept)',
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


def split_key(key, path):
    """(module, struct name) of a STRUCTS key."""
    mod, _, name = key.rpartition('::')
    return (mod or Path(path).stem), name


class Model:
    """Struct layouts of the classic firmware sources for one module (its own file first)."""

    def __init__(self, text, gens, vers):
        self.gens, self.vers = gens, vers
        self.structs, self.consts = {}, {}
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
        for m in re.finditer(r'\bconst\s+(\w+)\s*:\s*usize\s*=\s*(0x[0-9a-fA-F]+|\d+)\s*;', text):
            self.consts.setdefault(m[1], int(m[2], 0))

    def holds(self, cond, g, v):
        if cond is None:
            return True
        e = re.sub(r'\bV\s*(>=|<=|<|>|==|!=)\s*(V\w+)',
                   lambda m: f'{self.vers.index(v)} {m[1]} {self.vers.index(m[2])}', cond)
        e = re.sub(r'\bG\s*(>=|<=|<|>|==|!=)\s*(G\w+)',
                   lambda m: f'{self.gens.index(g)} {m[1]} {self.gens.index(m[2])}', e)
        assert re.fullmatch(r'[\d\s<>=!&|()]+', e), f'condition not understood: {cond}'
        return eval(e.replace('&&', ' and ').replace('||', ' or '))

    def count(self, n):
        """Array length: a literal, a usize const, or a constant expression of literals."""
        n = n.strip()
        if n in self.consts:
            return self.consts[n]
        e = n.strip('{} ')
        assert re.fullmatch(r'[0-9a-fA-Fx+*\- ()]+', e), f'array length not understood: {n}'
        return eval(e, {'__builtins__': {}})

    @staticmethod
    def norm(t):
        t = t.strip()
        if re.fullmatch(r'op::\w+', t):
            return 'u32'           # microseq op header: struct Name(OpHeader), OpHeader(u32)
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
        """(size, align, [(offset, size, path, kind)]) of type t; flip = (struct, field) negates that
        field's gate. kind is 'bytes' for a byte array (one leaf for the whole array), 'ptr' for a GPU
        pointer, '' otherwise."""
        t = self.norm(t)
        if t in PRIM:
            return PRIM[t][0], PRIM[t][1], [(0, PRIM[t][0], pre, 'ptr' if t.startswith('Gpu') else '')]
        if t in self.enums:
            return 4, 4, [(0, 4, pre, '')]
        m = re.fullmatch(r'Pad<(.+)>', t)
        if m:
            return self.count(m[1]), 1, []
        m = re.fullmatch(r'Array<([^,]+),\s*(.+)>', t) or re.fullmatch(r'\[(.+);\s*([^;]+)\]', t)
        if m:
            n, et = (self.count(m[1]), m[2]) if t.startswith('Array') else (self.count(m[2]), m[1])
            if self.norm(et) in ('u8', 'i8'):
                return n, 1, [(0, n, pre, 'bytes')]
            sz, al, leaves = self.layout(et, g, v, flip, pre + '[0]')
            return sz * n, al, [(k * sz + o, s, re.sub(r'\[0\]', f'[{k}]', p, count=1) if k else p, q)
                                for k in range(n) for o, s, p, q in leaves]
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
            out += [(off + o, s, p, q) for o, s, p, q in leaves]
            off += sz
            align = max(align, al)
        return -(-off // align) * align, align, out

    def embedded(self, t, seen=None):
        """Struct names embedded by value in t (t included)."""
        seen = set() if seen is None else seen
        t = self.norm(t)
        m = re.fullmatch(r'Array<[^,]+,\s*(.+)>', t) or re.fullmatch(r'\[(.+);\s*[^;]+\]', t)
        if m:
            return self.embedded(m[1], seen)
        if t in self.structs and t not in seen:
            seen.add(t)
            for _, ft, _ in self.structs[t][0]:
                self.embedded(ft, seen)
        return seen


def models(root, gens, vers):
    """module -> Model, with that module's file first so its own definitions win."""
    files = sorted((root / FW).glob('*.rs'))
    extra = '\n'.join((root / p).read_text() for p in EXTRA if (root / p).exists())
    cache = {}

    def get(mod):
        if mod not in cache:
            own = [p for p in files if p.stem == mod]
            text = '\n'.join(p.read_text() for p in own + [p for p in files if p.stem != mod])
            cache[mod] = Model(text + '\n' + extra, gens, vers)
        return cache[mod]
    return get


def fits(leaves, off, width, kind='ld'):
    """An access fits when it lies inside one opaque byte array, or (kind 'ptr', a load the firmware
    uses as a base) starts a GPU pointer field and is 8 bytes wide, or (other kinds) starts a field
    and is no wider, covers whole consecutive fields exactly, or is the high word of an 8-byte
    field."""
    starts = {}
    for o, s, _, q in leaves:
        if q == 'bytes' and o <= off and off + width <= o + s:
            return True
        if kind != 'ptr' and s == 8 and width == 4 and off == o + 4:
            return True
        starts.setdefault(o, (s, q))
    if kind == 'ptr':
        return starts.get(off) == (8, 'ptr') and width == 8
    starts = {o: s for o, (s, _) in starts.items()}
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
    model_of = models(root, gens, vers)
    errs, n, proven = [], 0, 0
    names = [f"{c['gen']} {c['version']}" for c in facts['combos']]
    missing = [f'{g} {v}' for g, v in combos if f'{g} {v}' not in names]
    if missing:
        errs.append(f'facts lack the instantiated combinations {", ".join(missing)}')
    gates = {}                      # (module, struct, field) -> needed by some object's facts
    for key, path in STRUCTS.items():
        obj = facts['objects'].get(key)
        if obj is None:
            errs.append(f'{key}: not in the facts')
            continue
        mod, struct = split_key(key, path)
        model = model_of(mod)
        listed = UNMATCHED.get(key, {})

        def holder(leaves, off):
            return next((p for o, s, p, _ in leaves if o <= off < o + s), None)

        def unmatched(g, v):
            _, _, leaves = model.layout(struct, g, v)
            return [a for a in obj.get(f'{g} {v}', {}).get('access', [])
                    if holder(leaves, int(a[0], 16)) in listed and not fits(leaves, int(a[0], 16), a[1], a[2])]

        def accesses(g, v):
            skip = unmatched(g, v)
            return [a for a in obj.get(f'{g} {v}', {}).get('access', []) if a not in skip]

        def misses(flip=None):
            bad = []
            for g, v in combos:
                _, _, leaves = model.layout(struct, g, v, flip)
                bad += [(g, v, a) for a in accesses(g, v) if not fits(leaves, int(a[0], 16), a[1], a[2])]
            return bad
        for g, v, (o, w, kind) in misses():
            errs.append(f'{key} ({g} {v}): {kind} {o} width {w} is not a field of the layout')
        seen = set()
        for g, v in combos:
            _, _, leaves = model.layout(struct, g, v)
            seen |= {holder(leaves, int(o, 16)) for o, w, kind in unmatched(g, v)}
        for f in listed:
            if f not in seen:
                errs.append(f'{key}: UNMATCHED {f} excuses no access of the facts (remove it)')
        n += sum(len(accesses(g, v)) for g, v in combos)
        for t in sorted(model.embedded(struct)):
            for f, _, c in model.structs[t][0]:
                if c:
                    k = (mod, t, f)
                    gates[k] = gates.get(k, False) or bool(misses((t, f)))
    for (mod, t, f), needed in sorted(gates.items()):
        why = UNEVIDENCED.get(t, {})
        if needed and f in why:
            errs.append(f'{t}.{f} is listed as unevidenced, but the facts need its gate')
        elif not needed and f not in why:
            errs.append(f'{t}.{f}: no access needs its #[ver] gate (list it in UNEVIDENCED with a reason)')
        proven += needed
    for t, why in UNEVIDENCED.items():
        for f in why:
            if not any(k[1] == t and k[2] == f for k in gates):
                errs.append(f'{t}.{f} is listed in UNEVIDENCED but is not a gated field of a covered struct')
    return errs, n, proven


def bindings(root):
    """[(path under drivers/gpu/drm/asahi, '#[ver(')] for each file whose every #[ver] gates a field of a
    struct in STRUCTS or of a struct embedded in one, or gates an assignment `s.<field> = ...` in that
    struct's `impl Default` under the field's own condition (it exists exactly when the field does)."""
    gens, vers, _ = agx_versions(root)
    model_of = models(root, gens, vers)
    out = []
    for path in sorted(set(STRUCTS.values())):
        text = (root / 'drivers/gpu/drm/asahi' / path).read_text()
        covered, model = set(), model_of(Path(path).stem)
        for key, p in STRUCTS.items():
            if p == path:
                mod, struct = split_key(key, p)
                covered |= model_of(mod).embedded(struct)
        inside = 0
        for s in covered:
            m = re.search(rf'pub\(crate\)\s+struct\s+{s}\b[^{{;(]*\{{(.*?)\n\s*\}}', text, re.S)
            inside += len(re.findall(r'#\[ver\(', m[1])) if m else 0
            m = re.search(rf'impl\s+Default\s+for\s+{s}(?:::ver)?\s*\{{(.*?)\n\s*\}}', text, re.S)
            if m:
                conds = {f: c for f, _, c in model.structs[s][0]}
                inside += sum(conds.get(f) == c for c, f in re.findall(r'#\[ver\((.*?)\)\]\s*s\.(\w+)\s*=', m[1]))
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
    print(f'PASS: {n} kext/firmware accesses fit {len(STRUCTS)} struct layouts in every instantiated (G, V); '
          f'{proven} #[ver] gates needed by the facts, {sum(len(x) for x in UNEVIDENCED.values())} listed; '
          f'{len(bindings(a.root))} files bound')
    return 0


if __name__ == '__main__':
    sys.exit(main())
