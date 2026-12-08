#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for dcp-push-sizes.py that need no kernel build.

The control instruments a made-up preprocessed source, reconciles made-up
records with its call sites and classifies them against a made-up method
table and facts: each status (ok, MISMATCH, no-fact, not-in-table) must come
out where it belongs, with the counts the summary prints. Each --mutation
changes one input and must make the control fail: a fact size, a table entry,
a record lost from a function the object still defines (an error), or a
function the compiler dropped (its call comes back as not-compiled).

Usage: tools/aurora-fwabi/dcp-push-sizes-tests.py [--mutation NAME]
"""
import argparse
import contextlib
import importlib.util
import io
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('dcp_push_sizes', HERE / 'dcp-push-sizes.py')
dps = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dps)

SOURCE = '''# 1 "drivers/gpu/drm/apple/iomfb_template.c"
int dcp_push(struct apple_dcp *dcp, int ctx, int h, long in, long out);
static void a(void *d) { dcp_push(d, 0, dcpep_alpha, 8, 4); }
static void b(void *d) { dcp_push(d, 0, dcpep_beta, 16, 4); }
static void c(void *d) { dcp_push_try(d, 0, iomfbep_gamma, 0, 4); }
static void __attribute__((unused)) e(void *d) { if (d) { dcp_push(d, 0, dcpep_delta, 4, 0); } }
static void f(void *d) { dcp_push(d, 0, dcpep_eps, 12, 12); }
'''
TABLE = '''
	IOMFB_METHOD("A100", dcpep_alpha),
	IOMFB_METHOD("A101", dcpep_beta),
	IOMFB_METHOD("A102", iomfbep_gamma),
	IOMFB_METHOD("A103", dcpep_eps),
'''
FACTS = {'A100': (8, 4), 'A101': (12, 4), 'A103': (12, 12)}
WANT = {'ok': 2, 'MISMATCH': 1, 'no-fact': 1, 'not-in-table': 1}


def run(mutation):
    text, sites = dps.instrument(SOURCE)
    assert [s[0] for s in sites] == ['dcpep_alpha', 'dcpep_beta', 'iomfbep_gamma',
                                     'dcpep_delta', 'dcpep_eps'], sites
    assert [s[2] for s in sites] == [2, 3, 4, 5, 6], sites
    assert [s[3] for s in sites] == ['a', 'b', 'c', 'e', 'f'], sites
    assert text.count('section(".fwabi_push")') == 5
    facts, table = dict(FACTS), TABLE
    # records as the object gives them back: (handle, in, out, file, line)
    recs = [(h, *{'dcpep_alpha': (8, 4), 'dcpep_beta': (16, 4), 'iomfbep_gamma': (0, 4),
                  'dcpep_delta': (4, 0), 'dcpep_eps': (12, 12)}[h], f, line)
            for h, f, line, _fn in sites]
    want, symbols = dict(WANT), {'a', 'b', 'c', 'e', 'f', 'unrelated'}
    if mutation == 'fact-size':
        facts['A100'] = (8, 8)
    elif mutation == 'unmapped':
        table = TABLE.replace('IOMFB_METHOD("A101", dcpep_beta),', '')
    elif mutation == 'drop-record':
        recs = recs[:-1]
    elif mutation == 'drop-function':
        recs, symbols = recs[:-1], symbols - {'f'}
    with contextlib.redirect_stderr(io.StringIO()):
        recs = dps.reconcile(sites, recs, symbols)
    with contextlib.redirect_stdout(io.StringIO()):
        bad, counts = dps.compare(recs, table, facts)
    assert counts == want, counts
    assert bad == want['MISMATCH'], bad
    return counts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=('fact-size', 'unmapped', 'drop-record', 'drop-function'))
    a = ap.parse_args()
    counts = run(a.mutation)
    print('PASS: dcp-push-sizes classifies ' + ', '.join(f'{v} {k}' for k, v in sorted(counts.items())))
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
