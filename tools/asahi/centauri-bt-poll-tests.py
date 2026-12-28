#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host unit tests and negative controls for Centauri Bluetooth idle poll backoff."""
import argparse
import os
from pathlib import Path
import re
import resource
import shlex
import signal
import subprocess
import tempfile


def extract_fn(source, name):
    match = re.search(
        r"^static (?:void|bool|int|unsigned int|u8|u16) "
        + re.escape(name)
        + r"\([^;]*?\)\n\{",
        source,
        re.M,
    )
    if not match:
        raise RuntimeError(f"missing production function: {name}")
    brace = source.index("{", match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


PRELUDE = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CEN_POLL_GRACE_POLLS 25
#define CEN_POLL_STEP_POLLS 4
#define CEN_POLL_CONN_MAX_MS 8
#define CEN_POLL_IDLE_MAX_MS 50

struct cen_bt {
	unsigned int idle_polls;
};
'''

TESTS = r'''
int main(void)
{
	struct cen_bt bt;
	unsigned int i;

	memset(&bt, 0, sizeof(bt));

	/* Pending ring work always re-polls immediately and resets backoff. */
	bt.idle_polls = 100;
	assert(cen_next_poll_delay_ms(&bt, false, true, false) == 0);
	assert(bt.idle_polls == 0);

	/* Active RX/TX resets backoff and keeps the 1 ms hot cadence. */
	bt.idle_polls = 100;
	assert(cen_next_poll_delay_ms(&bt, true, false, false) == 1);
	assert(bt.idle_polls == 0);

	/* Grace window holds 1 ms for CEN_POLL_GRACE_POLLS - 1 idle polls. */
	for (i = 1; i < CEN_POLL_GRACE_POLLS; i++) {
		assert(cen_next_poll_delay_ms(&bt, false, false, false) == 1);
		assert(bt.idle_polls == i);
	}

	/* Exponential backoff after grace window with no connections: 2, 4, 8, 16, 32, 50 ms. */
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false, false) == 2);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false, false) == 4);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false, false) == 8);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false, false) == 16);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false, false) == 32);
	for (i = 0; i < 16; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false, false) == 50);

	/* Active connections cap idle backoff at CEN_POLL_CONN_MAX_MS (8 ms). */
	assert(cen_poll_delay_ms(0, true) == 1);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS - 1, true) == 1);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS, true) == 2);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS + CEN_POLL_STEP_POLLS, true) == 4);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS + 2 * CEN_POLL_STEP_POLLS, true) == 8);
	assert(cen_poll_delay_ms(1000, true) == 8);

	/* Saturation prevents UINT_MAX wraparound back into the grace window. */
	bt.idle_polls = UINT_MAX;
	assert(cen_next_poll_delay_ms(&bt, false, false, false) == 50);
	assert(bt.idle_polls == UINT_MAX);

	/* Activity immediately snaps back to 1 ms from steady-state idle. */
	assert(cen_next_poll_delay_ms(&bt, true, false, false) == 1);
	assert(bt.idle_polls == 0);

	puts("PASS: Centauri Bluetooth idle poll backoff");
	return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--negative-controls", action="store_true")
    parser.add_argument("--source-root", type=Path)
    args = parser.parse_args()
    root = args.source_root or Path(__file__).resolve().parents[2]
    c_src = (root / "drivers/bluetooth/btcentauri.c").read_text()

    for sym in (
        "CEN_POLL_GRACE_POLLS 25",
        "CEN_POLL_STEP_POLLS 4",
        "CEN_POLL_CONN_MAX_MS 8",
        "CEN_POLL_IDLE_MAX_MS 50",
        "system_power_efficient_wq",
    ):
        assert sym in c_src, f"missing {sym} in btcentauri.c"

    prod = "\n\n".join(
        extract_fn(c_src, name)
        for name in (
            "cen_poll_delay_ms",
            "cen_next_poll_delay_ms",
        )
    )

    variants = [("bt-poll-production", PRELUDE + prod + TESTS, 0, None)]
    if args.negative_controls:
        controls = [
            (
                "missing-conn-cap",
                "unsigned int max_ms = has_conns ? CEN_POLL_CONN_MAX_MS : CEN_POLL_IDLE_MAX_MS;",
                "(void)has_conns; unsigned int max_ms = CEN_POLL_IDLE_MAX_MS;",
                "cen_poll_delay_ms(1000, true) == 8",
            ),
            (
                "missing-active-reset",
                "if (active) {\n\t\tbt->idle_polls = 0;\n\t\treturn 1;\n\t}",
                "if (active)\n\t\treturn 1;",
                "bt.idle_polls == 0",
            ),
            (
                "missing-wrap-saturation",
                "if (bt->idle_polls < UINT_MAX)\n\t\tbt->idle_polls++;",
                "bt->idle_polls++;",
                "cen_next_poll_delay_ms(&bt, false, false, false) == 50",
            ),
            (
                "missing-work-pending-immediate",
                "if (work_pending) {\n\t\tbt->idle_polls = 0;\n\t\treturn 0;\n\t}",
                "if (work_pending) {\n\t\tbt->idle_polls = 0;\n\t\treturn 1;\n\t}",
                "cen_next_poll_delay_ms(&bt, false, true, false) == 0",
            ),
        ]
        for name, old, new, expected_msg in controls:
            if old not in prod:
                raise RuntimeError(f"missing pattern for {name}")
            variants.append(
                (
                    name,
                    PRELUDE + prod.replace(old, new, 1) + TESTS,
                    -signal.SIGABRT,
                    expected_msg,
                )
            )

    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    compiler = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory(prefix="centauri-bt-poll-test-") as directory:
        out = args.out or Path(directory)
        out.mkdir(parents=True, exist_ok=True)
        for name, code, expected, msg in variants:
            harness, binary = out / (name + ".c"), out / name
            harness.write_text(code)
            subprocess.run(
                compiler
                + [
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    str(harness),
                    "-o",
                    str(binary),
                ],
                check=True,
            )
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            (out / (name + ".log")).write_text(result.stdout + result.stderr)
            if result.returncode != expected or (
                expected and ("Assertion" not in result.stderr or msg not in result.stderr)
            ):
                raise RuntimeError(
                    f"{name}: exit {result.returncode}, expected {expected}\n"
                    + result.stdout
                    + result.stderr
                )
            print(f"{name}: {'PASS' if expected == 0 else 'correctly rejected'}")


if __name__ == "__main__":
    main()
