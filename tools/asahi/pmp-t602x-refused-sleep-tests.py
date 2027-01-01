#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""A refused T602x sleep must not have taken the panel's power request back.

The T602x PMP is idled in suspend_late, before the last checks that can refuse a
sleep, and only a real sleep restarts it. A request withdrawn there can't be made
again after a refusal, and the panel's DCP restarts without it.

apple_pmp_report_sleep() and the T602x and T600x tables are taken from
pmp-report.c; the report is an array. Each mutation must fail the same checks.
"""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / "drivers/pmdomain/apple/pmp-report.c").read_text()


def block(signature, tail=""):
    start = SOURCE.index(signature)
    end = SOURCE.index("{", start) + 1
    depth = 1
    while depth:
        depth += (SOURCE[end] == "{") - (SOURCE[end] == "}")
        end += 1
    return SOURCE[start:end] + tail + "\n"


def defines():
    macro = SOURCE.index("#define PMP_PTD_OFFSETS(")
    return SOURCE[macro:SOURCE.index("\n\n", macro)] + "\n"


STUBS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define BIT_ULL(n) (1ULL << (n))
#define PMP_FLOOR_READ(n) (16 * (n))
#define PMP_FLOOR_UPDATE_BASE 0x10000
#define PMP_FLOOR_UPDATE(n) (PMP_FLOOR_UPDATE_BASE + 8 * (n))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define guard(x) (void)
#define spin_lock_irqsave(l, f) ((void)(l), (f) = 0)
#define spin_unlock_irqrestore(l, f) ((void)(l), (void)(f))
#define dev_warn(dev, ...) ((void)(dev), warned++)
#define list_for_each_entry(p, head, member) for (p = (head); p; p = NULL)
struct device { int unused; };
"""

MODEL = r"""
struct apple_pmp_report {
	struct device *dev;
	const struct apple_pmp_report_offsets *offsets;
	char *base;
	int lock;
	u64 known, commit_owned, always_on, sleep_request;
	bool defer, crashed;
};
static int warned, apple_pmp_reports_lock;
static u64 request, ack;
static struct apple_pmp_report *apple_pmp_reports_ptr;
#define apple_pmp_reports (*apple_pmp_reports_ptr)
static char window[0x20000];
static bool apple_pmp_report_of(const struct apple_pmp_report *r, const struct device *d)
{ (void)r; (void)d; return true; }
static bool apple_sleep_pmp_sram_ok(void) { return true; }
static u64 readq(const char *p)
{ return p == window + apple_pmp_reports_ptr->offsets->tgt_read ? request : ack; }
/* A running PMP follows the request word. */
static void writeq(u64 v, char *p)
{ assert(p == window + apple_pmp_reports_ptr->offsets->tgt_write); request = ack = v; }
#define readq_poll_timeout(p, v, cond, s, t) ((v) = readq(p), (cond) ? 0 : -1)
"""

CHECKS = r"""
#define GFX BIT_ULL(0xa)
#define PANEL BIT_ULL(0xd)	/* t602x-die0-aurora.dtsi: report@d */
#define EXT0 BIT_ULL(0xe)
#define FOREIGN BIT_ULL(0x30)

static u64 sleep_with(const struct apple_pmp_report_offsets *offs, u64 word)
{
	struct device dev;
	struct apple_pmp_report rep = {
		.dev = &dev, .offsets = offs, .base = window,
		.known = GFX | PANEL | EXT0, .always_on = PANEL,
	};

	apple_pmp_reports_ptr = &rep;
	request = ack = word;
	warned = 0;
	apple_pmp_report_sleep(&dev, false);
	assert(rep.defer && rep.sleep_request == word && !warned);
	return request;
}

int main(void)
{
	/* The panel's request stays, the others go, and an unowned bit is left alone. */
	assert(sleep_with(&apple_pmp_offsets_t602x, GFX | PANEL | EXT0 | FOREIGN) == (PANEL | FOREIGN));
	/* A panel that made no request gets none. */
	assert(sleep_with(&apple_pmp_offsets_t602x, GFX) == 0);
	/* T600x stops its PMP at the commit, after every refusal: nothing is kept for it. */
	assert(sleep_with(&apple_pmp_offsets_t600x, GFX | PANEL) == 0);
	return 0;
}
"""

MUTATIONS = {
    "panel's request withdrawn": ("\t.sleep_keep = BIT_ULL(13),\n", ""),
    "another display's request kept": ("BIT_ULL(13)", "BIT_ULL(14)"),
    "every display's request kept": ("BIT_ULL(13)", "(BIT_ULL(13) | BIT_ULL(14))"),
    "kept bits ignored": (" | offs->sleep_keep)", ")"),
}


def passes(code, tmp):
    (tmp / "t.c").write_text(STUBS + code + CHECKS)
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused",
                    "-fsanitize=address,undefined", "-o", tmp / "t", tmp / "t.c"], check=True)
    return subprocess.run([tmp / "t"], capture_output=True).returncode == 0


def main():
    dtsi = (ROOT / "arch/arm64/boot/dts/apple/t602x-die0-aurora.dtsi").read_text()
    assert re.search(r"pmp_report_disp0: report@d \{[^}]*reg = <0xd>;", dtsi), "report@d isn't disp0"
    code = (block("struct apple_pmp_report_offsets {", ";") + MODEL + defines() +
            block("static const struct apple_pmp_report_offsets apple_pmp_offsets_t600x =", ";") +
            block("static const struct apple_pmp_report_offsets apple_pmp_offsets_t602x =", ";") +
            block("void apple_pmp_report_sleep("))
    with tempfile.TemporaryDirectory(prefix="pmp-t602x-") as directory:
        tmp = Path(directory)
        assert passes(code, tmp), "production code fails its checks"
        for name, (old, new) in MUTATIONS.items():
            assert code.count(old) == 1, f"{name}: {old!r} found {code.count(old)} times"
            assert not passes(code.replace(old, new), tmp), f"not caught: {name}"
    print(f"ok: 1 production run, {len(MUTATIONS)} mutations caught")


if __name__ == "__main__":
    main()
