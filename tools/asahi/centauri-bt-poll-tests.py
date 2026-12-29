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
#define CEN_POLL_ACTIVE_MAX_MS 50
#define CEN_POLL_CONNECTABLE_MAX_MS 250
#define CEN_POLL_QUIET_MAX_MS 1000
#define CEN_POLL_MAX_SHIFT 10

enum {
	HCI_PSCAN,
	HCI_ISCAN,
	HCI_INQUIRY,
};

enum {
	HCI_USER_CHANNEL,
	HCI_LE_ADV,
	HCI_LE_PER_ADV,
	HCI_LE_SCAN,
	HCI_ADVERTISING,
	HCI_CONNECTABLE,
	HCI_DISCOVERABLE,
	HCI_PERIODIC_INQ,
	HCI_PA_SYNC,
	HCI_CMD_PENDING,
};

struct hci_dev {
	unsigned long flags;
	unsigned long dev_flags;
	bool has_conns;
};

static bool test_bit(int nr, const unsigned long *addr)
{
	return (*addr & (1UL << nr)) != 0;
}

static bool hci_dev_test_flag(const struct hci_dev *hdev, int nr)
{
	return test_bit(nr, &hdev->dev_flags);
}

static bool cen_has_conns(struct hci_dev *hdev)
{
	return hdev->has_conns;
}

struct cen_bt {
	unsigned int idle_polls;
};
'''

TESTS = r'''
int main(void)
{
	struct cen_bt bt;
	struct hci_dev hdev;
	unsigned int i;

	memset(&bt, 0, sizeof(bt));
	memset(&hdev, 0, sizeof(hdev));

	/* Idle ceiling tracks controller radio/HCI state. */
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_QUIET_MAX_MS);

	hdev.flags = 1UL << HCI_PSCAN;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_CONNECTABLE_MAX_MS);
	hdev.flags = 0;
	hdev.dev_flags = 1UL << HCI_CONNECTABLE;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_CONNECTABLE_MAX_MS);

	hdev.dev_flags = 1UL << HCI_LE_SCAN;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 1UL << HCI_ADVERTISING;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 1UL << HCI_DISCOVERABLE;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 1UL << HCI_CMD_PENDING;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 1UL << HCI_USER_CHANNEL;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.dev_flags = 0;
	hdev.flags = 1UL << HCI_INQUIRY;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);
	hdev.flags = 1UL << HCI_ISCAN;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS);

	hdev.has_conns = true;
	assert(cen_poll_max_ms(&hdev) == CEN_POLL_CONN_MAX_MS);

	/* Pending ring work always re-polls immediately and resets backoff. */
	bt.idle_polls = 100;
	assert(cen_next_poll_delay_ms(&bt, false, true, CEN_POLL_QUIET_MAX_MS) == 0);
	assert(bt.idle_polls == 0);

	/* Active RX/TX resets backoff and keeps the 1 ms hot cadence. */
	bt.idle_polls = 100;
	assert(cen_next_poll_delay_ms(&bt, true, false, CEN_POLL_QUIET_MAX_MS) == 1);
	assert(bt.idle_polls == 0);

	/* Grace window holds 1 ms for CEN_POLL_GRACE_POLLS - 1 idle polls. */
	for (i = 1; i < CEN_POLL_GRACE_POLLS; i++) {
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 1);
		assert(bt.idle_polls == i);
	}

	/* Exponential backoff in quiet idle: 2..512, then 1000 ms. */
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 2);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 4);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 8);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 16);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 32);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 64);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 128);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 256);
	for (i = 0; i < CEN_POLL_STEP_POLLS; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 512);
	for (i = 0; i < 16; i++)
		assert(cen_next_poll_delay_ms(&bt, false, false,
					      CEN_POLL_QUIET_MAX_MS) == 1000);

	/* Tier caps hold at 8, 50, and 250 ms respectively. */
	assert(cen_poll_delay_ms(0, CEN_POLL_CONN_MAX_MS) == 1);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS - 1, CEN_POLL_CONN_MAX_MS) == 1);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS, CEN_POLL_CONN_MAX_MS) == 2);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS + CEN_POLL_STEP_POLLS,
				 CEN_POLL_CONN_MAX_MS) == 4);
	assert(cen_poll_delay_ms(CEN_POLL_GRACE_POLLS + 2 * CEN_POLL_STEP_POLLS,
				 CEN_POLL_CONN_MAX_MS) == 8);
	assert(cen_poll_delay_ms(1000, CEN_POLL_CONN_MAX_MS) == 8);
	assert(cen_poll_delay_ms(1000, CEN_POLL_ACTIVE_MAX_MS) == 50);
	assert(cen_poll_delay_ms(1000, CEN_POLL_CONNECTABLE_MAX_MS) == 250);
	assert(cen_poll_delay_ms(1000, CEN_POLL_QUIET_MAX_MS) == 1000);

	/* Saturation prevents UINT_MAX wraparound back into the grace window. */
	bt.idle_polls = UINT_MAX;
	assert(cen_next_poll_delay_ms(&bt, false, false,
				      CEN_POLL_QUIET_MAX_MS) == 1000);
	assert(bt.idle_polls == UINT_MAX);

	/* Activity immediately snaps back to 1 ms from steady-state idle. */
	assert(cen_next_poll_delay_ms(&bt, true, false,
				      CEN_POLL_QUIET_MAX_MS) == 1);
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
        "CEN_POLL_ACTIVE_MAX_MS 50",
        "CEN_POLL_CONNECTABLE_MAX_MS 250",
        "CEN_POLL_QUIET_MAX_MS 1000",
        "CEN_POLL_MAX_SHIFT 10",
        "system_power_efficient_wq",
    ):
        assert sym in c_src, f"missing {sym} in btcentauri.c"

    prod = "\n\n".join(
        extract_fn(c_src, name)
        for name in (
            "cen_poll_max_ms",
            "cen_poll_delay_ms",
            "cen_next_poll_delay_ms",
        )
    )

    variants = [("bt-poll-production", PRELUDE + prod + TESTS, 0, None)]
    if args.negative_controls:
        controls = [
            (
                "missing-conn-cap",
                "if (cen_has_conns(hdev))\n\t\treturn CEN_POLL_CONN_MAX_MS;",
                "if (cen_has_conns(hdev))\n\t\treturn CEN_POLL_ACTIVE_MAX_MS;",
                "cen_poll_max_ms(&hdev) == CEN_POLL_CONN_MAX_MS",
            ),
            (
                "missing-le-scan-cap",
                "hci_dev_test_flag(hdev, HCI_LE_SCAN) ||\n\t    ",
                "",
                "cen_poll_max_ms(&hdev) == CEN_POLL_ACTIVE_MAX_MS",
            ),
            (
                "missing-connectable-cap",
                "if (test_bit(HCI_PSCAN, &hdev->flags) ||\n\t    hci_dev_test_flag(hdev, HCI_CONNECTABLE))\n\t\treturn CEN_POLL_CONNECTABLE_MAX_MS;",
                "",
                "cen_poll_max_ms(&hdev) == CEN_POLL_CONNECTABLE_MAX_MS",
            ),
            (
                "stale-shift-clamp",
                "if (shift > CEN_POLL_MAX_SHIFT)\n\t\tshift = CEN_POLL_MAX_SHIFT;",
                "if (shift > 6)\n\t\tshift = 6;",
                "CEN_POLL_QUIET_MAX_MS) == 128",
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
                "CEN_POLL_QUIET_MAX_MS) == 1000",
            ),
            (
                "missing-work-pending-immediate",
                "if (work_pending) {\n\t\tbt->idle_polls = 0;\n\t\treturn 0;\n\t}",
                "if (work_pending) {\n\t\tbt->idle_polls = 0;\n\t\treturn 1;\n\t}",
                "CEN_POLL_QUIET_MAX_MS) == 0",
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
