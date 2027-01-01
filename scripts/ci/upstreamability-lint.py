#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Fail when a change adds code that upstream would not take (upstreamability-lint.yml).

  upstreamability-lint.py [BASE..HEAD]     default: HEAD^1..HEAD, a PR's merge commit

Only what the change adds counts. Code that is already in the tree never fails,
and neither does moving, re-indenting or renaming it: an added line is matched
against the lines the same change removes. Tests are left out, both test files
and code under a KUnit or selftest option.

Errors:
  board-id      a driver asks which Mac it runs on ("apple,j313")
  symbol-get    symbol_get() instead of a normal dependency
  text-include  a .c file, or a .inc file below the first code, pulled in by #include
  driver-data   a .json or .bin.gz file under drivers/

The report after them never fails: the lines changed in core kernel code, and
what dt-check-style says about the added device tree and binding lines.
"""
import collections
from bisect import bisect_left
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SOURCE = re.compile(r'(?:drivers|sound|arch/arm64|kernel|mm|fs)/.*\.(?:c|h|inc|rs)')
# A path component of a test: foo-test.c, foo_test_bar.c, foo_kunit.c, tests/, selftests/, mock_engine.c.
TEST_PATH = re.compile(r'(?:^|[-_.])(?:self|k?unit)?tests?(?:[-_.0-9]|$)|kunit|(?:^|[-_.])mock(?:[-_.]|$)')
TEST_OPTION = re.compile(r'\w*(?:KUNIT|SELFTEST)\w*|\bCONFIG_(?!COMPILE_TEST\b)\w+_TESTS?\b')

COMMENT = r'//(?:\\\n|[^\n])*|/\*.*?\*/'
CHAR = r"'(?:\\.[^'\n]*|[^\\'\n])'"
C_TOKEN = re.compile(rf'(?P<comment>{COMMENT})|"(?:\\.|[^"\\\n])*"|{CHAR}', re.S)
RUST_TOKEN = re.compile(rf'(?P<comment>{COMMENT})|\bb?r(?P<hash>#*)".*?"(?P=hash)|"(?:\\.|[^"\\])*"|{CHAR}', re.S)

BOARD_CALL = re.compile(r'\b(?:of_machine_is_compatible|fdt_node_check_compatible|machine_has)\s*(\()')
BOARD = re.compile(r'"(apple,[jk]\d\w*)(?:\\0)?"')
SYMBOL_GET = re.compile(r'\bsymbol_get\s*(\()')
INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"\n]+\.(?:c|inc))"', re.M)
# Most files hold none of the three: do not take those apart.
CANDIDATE = re.compile(r'"apple,[jk]\d|\bsymbol_get\b|include[ \t]*"[^"\n]+\.(?:c|inc)"')
DIRECTIVE = re.compile(r'\s*#\s*(if|ifdef|ifndef|elif|elifdef|elifndef|else|endif)\b(.*)', re.S)
RUST_ATTR = re.compile(r'#\[(kunit_tests\(|cfg\()([^\]]*)\]')

HINTS = {
    'board-id': 'decide from a device tree property, the compatible of the block or a probed register',
    'symbol-get': 'use a Kconfig dependency, or the framework of the provider (phy, mux, component, notifier)',
    'text-include': 'compile it as its own object and share a header',
    'driver-data': 'keep fact tables and blobs under tools/, or load them with request_firmware()',
}

Hit = collections.namedtuple('Hit', 'check path line last key')
Change = collections.namedtuple('Change', 'status old path old_blob blob added removed')


def git(*args):
    return subprocess.run(['git', *args], check=True, stdout=subprocess.PIPE).stdout


def is_test(path):
    return any(TEST_PATH.search(part) for part in path.split('/'))


def blank(text):
    return re.sub(r'[^\n]', ' ', text)


def strip(text, rust):
    """-> (text without comments, text without comments and literals), with every offset kept."""
    token = RUST_TOKEN if rust else C_TOKEN
    return (token.sub(lambda m: blank(m[0]) if m['comment'] else m[0], text),
            token.sub(lambda m: blank(m[0]), text))


def closing(bare, start):
    """Offset of the bracket that closes the one at start."""
    depth = 0
    for m in re.compile(r'[(){}\[\]]').finditer(bare, start):
        depth += 1 if m[0] in '({[' else -1
        if not depth:
            return m.start()
    return len(bare)


def condition(expr):
    """-> (is the code under #if expr only for tests, is that of its #else)."""
    def option(term):
        return TEST_OPTION.search(term) is not None

    def negated(term):
        return term.strip(' \t(').startswith('!')
    alternatives = [alt.split('&&') for alt in expr.split('||')]
    then = all(any(option(t) and not negated(t) for t in alt) for alt in alternatives)
    return then, any(len(alt) == 1 and option(alt[0]) and negated(alt[0]) for alt in alternatives)


def c_layout(bare):
    """-> (lines of test-only code, first line that is code and not a directive)."""
    tests, stack, first = set(), [], None
    lines = bare.split('\n')
    n = 0
    while n < len(lines):
        start, text = n, lines[n]
        while text.endswith('\\') and n + 1 < len(lines):
            n += 1
            text = text[:-1] + ' ' + lines[n]
        n += 1
        m = DIRECTIVE.match(text)
        if m:
            kind, expr = m[1], m[2]
            if kind.endswith('ndef'):
                expr = '!' + expr
            if kind == 'endif':
                del stack[-1:]
            elif kind.startswith('if'):
                stack.append(condition(expr))
            elif stack:
                otherwise = stack[-1][1]
                then, more = condition(expr) if kind != 'else' else (False, False)
                stack[-1] = (then or otherwise, more or otherwise)
        elif first is None and text.strip() and not text.lstrip().startswith('#'):
            first = start + 1
        if any(then for then, _ in stack):
            tests.update(range(start + 1, n + 1))
    return tests, first or len(lines) + 1


def rust_tests(code, bare):
    """Lines of the items under #[kunit_tests()] and #[cfg(CONFIG_..KUNIT..)]."""
    tests = set()
    for m in RUST_ATTR.finditer(code):
        if m[1] == 'cfg(' and (re.search(r'\b(?:not|any)\(', m[2]) or
                               not (TEST_OPTION.search(m[2]) or re.match(r'\s*test\b', m[2]))):
            continue
        end = m.end()
        while end < len(bare) and bare[end] not in ';,}':
            if bare[end] in '([{':
                body = bare[end] == '{'
                end = closing(bare, end)
                if body:
                    break
            end += 1
        tests.update(range(code.count('\n', 0, m.start()) + 1, code.count('\n', 0, end) + 2))
    return tests


def scan(path, text):
    """Every line-based hit in a file, old or new."""
    if not SOURCE.fullmatch(path) or path.startswith('arch/arm64/boot/dts/') or is_test(path):
        return []
    if not CANDIDATE.search(text):
        return []
    rust = path.endswith('.rs')
    code, bare = strip(text, rust)
    if rust:
        tests, first = rust_tests(code, bare), 0
    else:
        tests, first = c_layout(bare)
    hits = []

    def hit(check, start, end, key):
        line = text.count('\n', 0, start) + 1
        if line not in tests:
            hits.append(Hit(check, path, line, text.count('\n', 0, end) + 1, key))

    for m in BOARD_CALL.finditer(bare):
        end = closing(bare, m.start(1))
        for board in BOARD.finditer(code, m.start(1), end):
            hit('board-id', m.start(), end, board[1])
    if path.startswith(('drivers/', 'sound/')):
        for m in SYMBOL_GET.finditer(bare):
            end = closing(bare, m.start(1))
            hit('symbol-get', m.start(), end, ' '.join(code[m.start(1) + 1:end].split()))
    for m in INCLUDE.finditer(code) if not rust else ():
        late = text.count('\n', 0, m.start()) + 1 > first
        if (m[1].endswith('.c') or late) and not is_test(m[1]):
            hit('text-include', m.start(), m.end() - 1, m[1])
    return hits


def read_changes(base, head):
    """The files of the diff, with the numbers of the lines it adds and removes."""
    opts = ['-M', '--no-ext-diff', '--no-textconv', '--no-color', '--submodule=short',
            '--src-prefix=a/', '--dst-prefix=b/', base, head]
    output = git('diff', '--raw', '-z', '--no-abbrev', '--patch', '--unified=0', *opts)
    if not output:
        return []
    # A combined raw/patch diff puts the NUL-framed raw records first, then
    # a second NUL before the patch. Both list the same ordered file pairs.
    # Do not read paths back from quoted ---/+++ headers: even with
    # core.quotePath=false, Git quotes filenames containing tabs or quotes.
    raw, separator, patch = output.partition(b'\0\0')
    if not separator:
        raise SystemExit('git diff: missing raw/patch separator')
    raw = raw.decode(errors='surrogateescape').split('\0')
    changes, i = [], 0
    while i < len(raw):
        _, _, old_blob, blob, status = raw[i].split()
        names = raw[i + 1:i + 3] if status[0] in 'RC' else [raw[i + 1]] * 2
        i += 3 if status[0] in 'RC' else 2
        changes.append(Change(status[0], *names, old_blob, blob, set(), set()))
    # Git emits a deletion and an addition patch for a type change, but
    # only one raw T record. Both sections update that same file pair.
    sections = [c for c in changes for _ in range(2 if c.status == 'T' else 1)]
    index, change, skip = 0, None, 0
    for line in patch.decode(errors='surrogateescape').split('\n'):
        if skip:
            skip -= not line.startswith('\\')
        elif line.startswith('diff --git '):
            if index == len(sections):
                raise SystemExit('git diff: more patch sections than expected')
            change = sections[index]
            index += 1
        elif line.startswith('@@ ') and change:
            nums = re.match(r'@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@', line).groups()
            a, removed, b, added = (1 if n is None else int(n) for n in nums)
            change.removed.update(range(a, a + removed))
            change.added.update(range(b, b + added))
            skip = removed + added
    if index != len(sections):
        raise SystemExit('git diff: fewer patch sections than expected')
    return changes

def read_blobs(ids):
    """Blob id -> text."""
    ids = sorted({i for i in ids if i.strip('0')})
    out = subprocess.run(['git', 'cat-file', '--batch'], input=''.join(f'{i}\n' for i in ids).encode(),
                         check=True, stdout=subprocess.PIPE).stdout
    blobs, pos = {}, 0
    for i in ids:
        end = out.index(b'\n', pos)
        name, kind, *size = out[pos:end].split()
        if kind != b'blob':
            raise SystemExit(f'cannot read {name.decode()}: {kind.decode()}')
        pos = end + 1 + int(size[0])
        blobs[i] = out[end + 1:pos].decode(errors='replace')
        pos += 1
    return blobs


def new_hits(changes):
    """What the change adds, less what it only moves."""
    source = [c for c in changes if SOURCE.fullmatch(c.path) or SOURCE.fullmatch(c.old)]
    blobs = read_blobs([c.blob for c in source] + [c.old_blob for c in source])
    added, removed = [], []

    def unchanged(h, lines, sorted_lines):
        # The rank among unchanged lines is the same on both sides of a
        # diff, even if earlier lines were inserted or deleted.
        if lines.isdisjoint(range(h.line, h.last + 1)):
            offset = bisect_left(sorted_lines, h.line)
            return h.check, h.key, h.line - offset, h.last - offset
        return None

    def keyed(hits, lines):
        sorted_lines = sorted(lines)
        return [(h, unchanged(h, lines, sorted_lines)) for h in hits]

    for c in source:
        # A context or pathname change can create a hit without touching
        # the hit's own lines (late includes, renamed test files, etc.).
        # Read both sides and pair their genuinely unchanged hits first.
        old_hits = scan(c.old, blobs[c.old_blob]) if c.old_blob in blobs and c.status != 'C' else []
        new_hits = scan(c.path, blobs[c.blob]) if c.blob in blobs else []
        before, after = keyed(old_hits, c.removed), keyed(new_hits, c.added)
        common = (collections.Counter(k for _, k in before if k is not None) &
                  collections.Counter(k for _, k in after if k is not None))
        for pairs, out in ((before, removed), (after, added)):
            identical = common.copy()
            for h, k in pairs:
                if k is not None and identical[k]:
                    identical[k] -= 1
                else:
                    out.append(h)
    renamed = {c.path: c.old for c in changes}
    added = cancel_moved_hits(added, removed, renamed)
    return added + [Hit('driver-data', c.path, 1, 1, c.path.rpartition('/')[2]) for c in changes
                    if driver_data(c.path) and (c.status in 'AC' or c.status == 'R' and not driver_data(c.old))]


def cancel_moved_hits(added, removed, renamed):
    # A hit moved within its file goes first, so the report names the file
    # that gained one. Keep candidate indices in original order for each
    # key instead of searching and removing from the entire list per hit.
    if not added or not removed:
        return added
    remaining = [True] * len(added)
    for same_file in True, False:
        candidates = collections.defaultdict(collections.deque)
        for i, h in enumerate(added):
            if remaining[i]:
                key = (h.check, h.key, renamed[h.path]) if same_file else (h.check, h.key)
                candidates[key].append(i)
        unmatched = []
        for h in removed:
            key = (h.check, h.key, h.path) if same_file else (h.check, h.key)
            slots = candidates.get(key)
            if slots:
                remaining[slots.popleft()] = False
            else:
                unmatched.append(h)
        removed = unmatched
    return [h for i, h in enumerate(added) if remaining[i]]


def driver_data(path):
    return path.startswith('drivers/') and path.endswith(('.json', '.bin.gz')) and 'tools' not in path.split('/')


def core_area(path):
    for area in 'mm/', 'kernel/', 'fs/', 'drivers/base/', 'drivers/of/':
        if path.startswith(area):
            return area
    for area in 'drivers/pci/', 'drivers/gpu/drm/':
        if re.fullmatch(re.escape(area) + r'[^/]+\.c', path):
            return area + '*.c'
    if path.startswith('include/linux/') and not path.startswith('include/linux/soc/apple/'):
        return 'include/linux/'
    return None


def core_report(changes):
    areas = {}
    for c in changes:
        area = core_area(c.path) or core_area(c.old)
        if area and (c.added or c.removed):
            areas.setdefault(area, []).append(c)
    if not areas:
        return ['Core kernel code: not touched.']
    rows = [(area, len(cs), sum(len(c.added) for c in cs), sum(len(c.removed) for c in cs))
            for area, cs in sorted(areas.items())]
    total = [sum(r[i] for r in rows) for i in (1, 2, 3)]
    return [f'Core kernel code: {total[0]} file(s), +{total[1]} -{total[2]} lines. '
            'Each needs its own patch for that subsystem.', '',
            '| area | files | added | removed |', '| --- | --- | --- | --- |',
            *(f'| `{a}` | {n} | {plus} | {minus} |' for a, n, plus, minus in rows)]


def dt_report(changes, limit=50):
    """dt-check-style --mode=strict, what upstream asks of new submissions, for the added lines."""
    files = {c.path: c for c in changes if c.added and re.fullmatch(
        r'arch/arm64/boot/dts/apple/.*\.dts[io]?|Documentation/devicetree/bindings/.*\.yaml', c.path)}
    if not files:
        return ['Device tree style: no Apple device tree or binding changed.']
    blobs = read_blobs(c.blob for c in files.values())
    with tempfile.TemporaryDirectory() as tmp:
        for path, c in files.items():
            os.makedirs(os.path.join(tmp, os.path.dirname(path)), exist_ok=True)
            with open(os.path.join(tmp, path), 'w') as fh:
                fh.write(blobs[c.blob])
        try:
            out = subprocess.run([sys.executable, '-I', os.path.join(ROOT, 'scripts/dtc/dt-check-style'),
                                  '--mode=strict', *files], cwd=tmp, capture_output=True, text=True, timeout=40)
        except subprocess.TimeoutExpired:
            return ['Device tree style: not checked, dt-check-style took more than 40 s.']
    if 'Traceback' in out.stderr or out.returncode not in (0, 1):
        return ['Device tree style: not checked, dt-check-style failed: ' + (out.stderr.split('\n')[-2:] + ['?'])[0]]
    found = []
    for line in out.stderr.splitlines():
        if any(line.startswith(path + ': error reading:') or
               line.startswith(path + ': error loading YAML:') for path in files):
            return ['Device tree style: not fully checked, ' + line]
        m = re.match(r'(.+?):(\d+):', line)
        if m and m[1] in files and int(m[2]) in files[m[1]].added:
            found.append(line)
    if not found:
        return [f'Device tree style: nothing to report on the added lines of {len(files)} file(s).']
    return [f'Device tree style: {len(found)} remark(s) on the added lines.', '', '```', *found[:limit],
            *([f'[{len(found) - limit} more left out]'] if len(found) > limit else []), '```']


def escape(text):
    for char, code in ('%', '%25'), ('\r', '%0D'), ('\n', '%0A'), (':', '%3A'), (',', '%2C'):
        text = text.replace(char, code)
    return text


def main(argv):
    if len(argv) > 1 or argv and not re.fullmatch(r'[^-].*?[^.]\.\.[^.].*', argv[0]):
        sys.exit(__doc__)
    base, head = (argv[0] if argv else 'HEAD^1..HEAD').split('..', 1)
    # A base that moved on would show its own changes as removed or added by this one.
    fork = subprocess.run(['git', 'merge-base', base, head], capture_output=True, text=True)
    if fork.returncode > 1:
        sys.exit(fork.stderr.strip())
    changes = read_changes(fork.stdout.strip() or base, head)
    hits = sorted(new_hits(changes), key=lambda h: (h.path, h.line))
    lines = []
    for h in hits:
        text = f'new {h.check}: {h.key}; {HINTS[h.check]}'
        lines.append(f'{h.path}:{h.line}: {text}')
        if os.environ.get('GITHUB_ACTIONS') == 'true':
            print(f'::error file={escape(h.path)},line={h.line}::{escape(text)}')
    report = ['### Upstreamability', '',
              f'{len(hits)} error(s) in {len(changes)} changed file(s).', '',
              *(['```', *lines, '```', ''] if lines else []),
              '#### For information', '', *core_report(changes), '', *dt_report(changes)]
    print('\n'.join(report))
    if os.environ.get('GITHUB_STEP_SUMMARY'):
        with open(os.environ['GITHUB_STEP_SUMMARY'], 'a', errors='replace') as fh:
            fh.write('\n'.join(report) + '\n')
    return 1 if hits else 0


if __name__ == '__main__':
    sys.stdout.reconfigure(errors='replace')
    sys.exit(main(sys.argv[1:]))
