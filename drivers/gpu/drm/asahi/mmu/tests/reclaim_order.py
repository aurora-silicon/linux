#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise bind invalidation and reclaim admission using the driver's Rust bodies."""
import os
from pathlib import Path
import re
import subprocess
import tempfile


def body(text, name):
    start = text.index("fn " + name + "(")
    depth = 0
    for pos in range(text.index("{", start), len(text)):
        depth += (text[pos] == "{") - (text[pos] == "}")
        if not depth:
            return text[start:pos + 1]
    raise ValueError(name)


def main():
    here = Path(__file__).resolve().parent
    directory = here.parent
    mmu = directory.with_suffix(".rs").read_text()
    bind = body((directory / "bind.rs").read_text(), "commit_prepared_user_bind_batch")
    residency = (directory / "residency.rs").read_text()
    fixture = (here / "reclaim_fixture.rs").read_text()
    setup = bind.split("mapping_addition();", 1)[1].split("let batch_result", 1)[0]
    fixture = fixture.replace("/* setup */", setup)
    fixture = fixture.replace("/* invalidate */", body(mmu, "invalidate_or_defer"))
    fixture = fixture.replace("/* aliases */", body(residency, "reclaimable_aliases"))
    for name, release in [("purge_advised_pages", "purge_locked"),
                          ("reclaim_idle_pages", "release_idle_pages_locked")]:
        path = body(residency, name)
        visitor = path.split("for_each_private_bo(|inner, bo|", 1)[1]
        guard = re.search(r"if (!object\.idle_reclaim_candidate\(\).*?)\s*\{\s*return Ok\(true\);",
                          visitor, re.S)
        assert guard, name
        # The visitor must read every alias before the first flag/PTE mutation,
        # keep the SG lease until invalidation succeeds, drop uat.shared before
        # unmapping/freeing backing, and then release backing.
        positions = [guard.start(), visitor.index("invalidate_private_bo_mappings"),
                     visitor.index("discard_partial_map"), visitor.index("tlbi_context_mask"),
                     visitor.index("drop(shared)"), visitor.index("*segments = None"),
                     visitor.index("object." + release)]
        assert positions == sorted(positions), name
        fixture = fixture.replace(f'unimplemented!("{name}")', guard[1])
    for name in ("unmap_gpuva", "sm_step_remap"):
        source = mmu[mmu.index("fn " + name):].split("\n    }", 1)[0]
        assert source.index(".unmap_pages(") < source.index("self.invalidate_or_defer("), name
    # Advised-page purge must claim the busy residency gate and a non-blocking
    # lifetime mapping commit before mutating PTEs, so it never races with
    # restore_idle_pages(), close_idle_reclaim(), or fault quarantine.
    purge = body(residency, "purge_advised_pages")
    purge_positions = [purge.index("Gate::try_purge(gate)"),
                       purge.index("self.gpuvm.try_lock_private()"),
                       purge.index("VmLifetime::try_purge_commit"),
                       purge.index("for_each_private_bo")]
    assert purge_positions == sorted(purge_positions), "purge_advised_pages"
    assert "note_evicted(" not in purge, "purge_advised_pages"
    assert purge.count("purge.mark_changed()") >= 3, "purge_advised_pages"
    # Dropping a purge commit runs under fs_reclaim; it must release through
    # the leaf purge_state mutex rather than blocking on VmLifetime::state.
    lifetime = (directory / "lifetime.rs").read_text()
    try_purge = body(lifetime, "try_purge_commit")
    assert "-> Option<PurgeCommit>" in try_purge, "try_purge_commit"
    assert ".state.lock(" not in try_purge, "try_purge_commit"
    purge_drop = lifetime[lifetime.index("impl Drop for PurgeCommit"):].split("\n}\n", 1)[0]
    assert ".state.lock(" not in purge_drop, "Drop for PurgeCommit"
    assert ".purge_state.lock()" in purge_drop, "Drop for PurgeCommit"
    # Restore must flush published contexts (including legacy handoff roots),
    # failed legacy work must latch disable_reclaim, and legacy submit must
    # restore before tracking queued_jobs via track_queued_job().
    restore = body(residency, "restore_idle_pages")
    assert restore.count("tlbi_published_contexts(") >= 4, "restore_idle_pages"
    assert "tlbi_contexts_naming_root(" not in restore, "restore_idle_pages"
    asahi = directory.parent
    wq_src = (asahi / "workqueue.rs").read_text()
    wq_mark = body(wq_src[wq_src.index("fn mark_error(&mut self, error: WorkError) {"):], "mark_error")
    assert "self._vm_job.disable_reclaim()" in wq_mark, "workqueue mark_error"
    q_src = (asahi / "queue/mod.rs").read_text()
    q_submit = body(q_src[q_src.index("impl Queue for Queue::ver"):], "submit<'drm>")
    assert q_submit.index("self.vm.retain_first_job()") < q_submit.index("gpu.track_queued_job()"), "queue submit order"
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "test.rs"
        path.write_text(fixture)
        exe = path.with_suffix("")
        subprocess.run([os.environ.get("HOSTRUSTC", "rustc"), "--edition=2021", "--test",
                        str(path), "-o", str(exe)], check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
