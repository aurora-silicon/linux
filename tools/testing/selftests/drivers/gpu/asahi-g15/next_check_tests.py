#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the G15 re-check decision of poll.rs against scripted stamps and events on the host.

Then break it in each of the ways of MUTATIONS: the tests must notice every one.
"""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile

G15 = Path(__file__).resolve().parents[6] / "drivers/gpu/drm/asahi/g15"
MUTATIONS = {
    "trust-early-event": ("self.engine.chan_wait || early", "self.engine.chan_wait"),
    "event-counts-twice": ("self.engine.fired_seen = fired;", ""),
    "stale-stamps": ("self.engine.stamps_seen = stamps;", ""),
    "one-stamp-for-all": ("> ended;", "> ended.saturating_mul(2);"),
    "repoll-dropped": ("!repolled && self.engine.early", "false"),
    "repoll-kept": ("!repolled && self.engine.early", "self.engine.early"),
    "submit-repolls": ("next_check(false)", "next_check(true)"),
    "event-repolls": ("next_check(!evented)", "next_check(true)"),
    "never-repolled": ("next_check(!evented)", "next_check(false)"),
    "ended-prefix-waits": ("&& self.executing()\n        {", "{"),
    "slot-wait-waits": ("!self.engine.slot_wait\n            &&", ""),
    "frozen-waits": ("&& !self.engine.frozen", ""),
    "kill-waits": ("&& !self.recovery.needs_repoll()", ""),
    "reclaim-waits": ("&& !self.engine.reclaim_armed", ""),
    "reclaim-unnoted": ("firmware.engine.reclaim_armed = true;", ""),
    "reclaim-kept": ("firmware.engine.reclaim_armed = false;", ""),
    "fragment-ignored": ("|| !stamp_reached(fs, f.fs_target, e.fs_target)", ""),
    "vertex-ignored": ("!stamp_reached(ta, f.ta_target, e.ta_target)\n                ||", ""),
    "compute-ignored": ("|| (f.computes != 0 && !stamp_reached(ct, f.target, e.target))", ""),
    "spin-while-running": ("|| self.executing() {", "{"),
    "never-spin": ("if evented { 4 } else { 0 }", "0"),
    "timer-kept": ("Check::Event => None", "Check::Event => Some(params::resnap_us())"),
}


def item(text, marker):
    start = text.index(marker)
    depth = 0
    for end in range(text.index("{", start), len(text)):
        depth += (text[end] == "{") - (text[end] == "}")
        if not depth:
            return text[start:end + 1]
    raise ValueError(marker)


def main():
    fixture = (Path(__file__).resolve().parent / "next_check_fixture.rs").read_text()
    poll = (G15 / "poll.rs").read_text()
    logic = (G15 / "recovery/logic.rs").read_text()

    def run(tmp, name, change=None):
        source = poll
        if change:
            assert poll.count(change[0]) == 1, name
            source = poll.replace(*change)
        text = (fixture.replace("/* check */", item(source, "pub(crate) enum Check {"))
                .replace("/* shared */", "\n".join(item(source, marker) for marker in (
                    "pub(crate) fn run_poll(", "pub(crate) fn submit(", "pub(crate) fn rearm(")))
                .replace("/* stamp_reached */", item(logic, "pub(crate) const fn stamp_reached("))
                .replace("/* firmware */", "\n".join(item(source, marker) for marker in (
                    "fn stage_stamps(", "fn executing(", "pub(crate) fn next_check(",
                    "pub(crate) fn retire("))))
        path = Path(tmp) / f"{name}.rs"
        path.write_text(text)
        exe = path.with_suffix("")
        subprocess.run([os.environ.get("HOSTRUSTC", "rustc"), "--edition=2021", "--test",
                        "-Awarnings", str(path), "-o", str(exe)], check=True)
        return subprocess.run([exe], capture_output=True, text=True)

    with tempfile.TemporaryDirectory() as tmp:
        result = run(tmp, "poll")
        print(result.stdout, end="")
        result.check_returncode()
        with ThreadPoolExecutor(4) as pool:
            results = pool.map(lambda m: run(tmp, *m), MUTATIONS.items())
            for name, result in zip(MUTATIONS, results):
                assert result.returncode == 101, f"mutation {name} was not noticed"
                print(f"mutation {name}: noticed")


if __name__ == "__main__":
    main()
