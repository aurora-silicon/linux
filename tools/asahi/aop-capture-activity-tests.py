#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the AOP microphone capture_active logic against host mocks.

Extracts the activity slot, aop_capture_gate(), aop_capture_activity_set(),
aop_capture_activity_drop() and capture_active_show() verbatim from
sound/soc/apple/aop-capture-owner.h and checks, for a client that opens the
PCM directly (raw ALSA, no sound server):

- an admission (the display answered 0, also with the internal panel off and
  another display lit) reads 1 and wakes pollers once;
- a refusal (no display lit) reads 0 and wakes nobody;
- a failed release keeps 1, a release reads 0 and wakes pollers;
- an ungated board (1) changes nothing;
- after the microphone device unbinds, the slot is gone.

--no-notify and --activate-on-refusal are mutants the tests must catch.
"""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / 'sound/soc/apple/aop-capture-owner.h'

NOTIFY = '\t\tsysfs_notify(&pcm->kobj, NULL, "capture_active");\n'
GATE = '\tif (!ret)\n\t\taop_capture_activity_set(mic, prop, on);\n'


def extract_fn(src: str, name: str) -> str:
    idx = src.index(name + '(')
    start = src.rfind('\n', 0, idx) + 1
    brace = src.index('{', idx)
    depth = 0
    for pos in range(brace, len(src)):
        if src[pos] == '{':
            depth += 1
        elif src[pos] == '}':
            depth -= 1
            if depth == 0:
                return src[start:pos + 1]
    raise AssertionError(f'unterminated {name}')


def extract_struct(src: str, name: str) -> str:
    start = src.index(f'struct {name} {{')
    return src[start:src.index('};', start) + 2]


PRELUDE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

struct kobject { int notified; };
struct device { struct kobject kobj; int refs; };
struct device_attribute { int unused; };
enum apple_dcp_capture_kind { APPLE_DCP_CAPTURE_CAMERA, APPLE_DCP_CAPTURE_HQ_MIC, APPLE_DCP_CAPTURE_LP_MIC };

static int aop_capture_owner_lock;
#define guard(type) (void)
#define scoped_guard(type, lock) for (int _once = ((void)(lock), 1); _once; _once = 0)
#define sysfs_emit sprintf
#define sysfs_notify(kobj, dir, attr) ((kobj)->notified++)

static struct device *get_device(struct device *dev) { if (dev) dev->refs++; return dev; }
static void put_device(struct device *dev) { if (dev) dev->refs--; }

static int answer;
static int apple_dcp_capture_gate_of(struct device *dev, const char *prop,
				     enum apple_dcp_capture_kind kind, bool on)
{
	(void)dev; (void)prop; (void)kind; (void)on;
	return answer;
}
'''

MAIN = r'''
static const char *show(struct device *pcm)
{
	static char buf[8];

	capture_active_show(pcm, NULL, buf);
	return buf;
}

#define HQ "apple,hpai-indicator"
#define LP "apple,lpai-indicator"

int main(void)
{
	struct device mic = {}, hq = {}, lp = {};

	aop_capture_activity[0] = (struct aop_capture_activity){ .mic = &mic, .prop = HQ, .pcm = &hq };
	aop_capture_activity[1] = (struct aop_capture_activity){ .mic = &mic, .prop = LP, .pcm = &lp };
	assert(!strcmp(show(&hq), "0\n"));

	/* Raw ALSA, internal panel off, external monitor lit: the display admits. */
	answer = 0;
	assert(aop_capture_gate(&mic, HQ, APPLE_DCP_CAPTURE_HQ_MIC, true) == 0);
	assert(!strcmp(show(&hq), "1\n") && hq.kobj.notified == 1);
	assert(!strcmp(show(&lp), "0\n") && lp.kobj.notified == 0);
	/* A second admission of the same stream wakes nobody. */
	assert(aop_capture_gate(&mic, HQ, APPLE_DCP_CAPTURE_HQ_MIC, true) == 0);
	assert(hq.kobj.notified == 1);

	/* No display lit: refused, nothing changes. */
	answer = -ENODEV;
	assert(aop_capture_gate(&mic, LP, APPLE_DCP_CAPTURE_LP_MIC, true) == -ENODEV);
	assert(!strcmp(show(&lp), "0\n") && lp.kobj.notified == 0);

	/* A failed release keeps the indicator, so capture_active stays 1. */
	answer = -EIO;
	assert(aop_capture_gate(&mic, HQ, APPLE_DCP_CAPTURE_HQ_MIC, false) == -EIO);
	assert(!strcmp(show(&hq), "1\n") && hq.kobj.notified == 1);
	answer = 0;
	assert(aop_capture_gate(&mic, HQ, APPLE_DCP_CAPTURE_HQ_MIC, false) == 0);
	assert(!strcmp(show(&hq), "0\n") && hq.kobj.notified == 2);

	/* A board that does not wire the gate. */
	answer = 1;
	assert(aop_capture_gate(&mic, HQ, APPLE_DCP_CAPTURE_HQ_MIC, true) == 1);
	assert(!strcmp(show(&hq), "0\n") && hq.kobj.notified == 2);

	/* The microphone device unbinds: its slot is gone. */
	aop_capture_activity_drop(&aop_capture_activity[0]);
	answer = 0;
	assert(aop_capture_gate(&mic, HQ, APPLE_DCP_CAPTURE_HQ_MIC, true) == 0);
	assert(!strcmp(show(&hq), "0\n") && hq.kobj.notified == 2);

	assert(hq.refs == 0 && lp.refs == 0);
	puts("PASS: capture_active follows admission and release, raw ALSA included");
	return 0;
}
'''


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path)
    ap.add_argument('--no-notify', action='store_true')
    ap.add_argument('--activate-on-refusal', action='store_true')
    args = ap.parse_args()

    src = HEADER.read_text()
    parts = [extract_struct(src, 'aop_capture_activity'),
             '#define AOP_CAPTURE_ACTIVITY_SLOTS 2',
             'static struct aop_capture_activity aop_capture_activity[AOP_CAPTURE_ACTIVITY_SLOTS];',
             extract_fn(src, 'capture_active_show'),
             extract_fn(src, 'aop_capture_activity_drop'),
             extract_fn(src, 'aop_capture_activity_set'),
             extract_fn(src, 'aop_capture_gate')]
    code = '\n\n'.join(parts)
    assert code.count(NOTIFY) == 1 and code.count(GATE) == 1
    if args.no_notify:
        code = code.replace(NOTIFY, '')
    if args.activate_on_refusal:
        code = code.replace(GATE, '\taop_capture_activity_set(mic, prop, on);\n')

    with tempfile.TemporaryDirectory() as tmp:
        work = args.out or Path(tmp)
        work.mkdir(parents=True, exist_ok=True)
        c = work / 'aop-capture-activity.c'
        exe = work / 'aop-capture-activity'
        c.write_text(PRELUDE + code + MAIN)
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-Wno-unused-function',
                        '-o', str(exe), str(c)], check=True)
        return subprocess.run([str(exe)]).returncode


if __name__ == '__main__':
    sys.exit(main())
