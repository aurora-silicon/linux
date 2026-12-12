#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for M5 RT queue credits, watchdog ownership and rt_events in_task guard."""

import argparse
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
G17 = ROOT / "drivers/gpu/drm/asahi/g17"


def item(source: str, anchor: str) -> str:
    start = source.index(anchor)
    brace = source.index("{", start)
    depth = 0
    end = brace
    while end < len(source):
        ch = source[end]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[start : end + 1]
        end += 1
    raise AssertionError(f"unterminated block for {anchor}")


def build_harness(mutation=None):
    job_src = (G17 / "job.rs").read_text()
    rt_c = (G17 / "rt_events.c").read_text()

    # Verify structural pieces in rt_events.c.
    cb_fn = item(rt_c, "static void asahi_g17_rt_sub_fence_cb(")
    if mutation == "drop-in-task-guard":
        assert "in_task() &&" in cb_fn
        cb_fn = cb_fn.replace("in_task() &&", "", 1)
    has_in_task = "in_task() &&" in cb_fn
    has_depth_int = "static int rt_inline_depth;" in rt_c
    has_dfl_wq = "queue_delayed_work(system_dfl_wq," in rt_c
    cancel_fn = item(rt_c, "void asahi_g17_rt_sub_cancel_wdog(struct asahi_g17_rt_sub *sub)\n{")
    assert "cancel_delayed_work(&sub->wdog)" in cancel_fn and "_sync(" not in cancel_fn

    # Extract reap_completed() and the watchdog head-take / put-back logic from job.rs.
    reap_fn = item(job_src, "fn reap_completed(&mut self,")
    wdog_fn = item(job_src, "fn watchdog(&self)")
    inline_fn = item(job_src, "fn inline_room(&self)")
    compact_fn = item(job_src, "fn compact_active(&mut self)")
    track_fn = item(job_src, "fn track_active(&mut self,")
    update_fn = item(job_src, "fn update_wdog(&self,")
    lock_fn = item(job_src, "fn reap_and_lock(&self)")
    reserve_fn = item(job_src, "fn reserve_entry(&self)")
    drain_fn = item(job_src, "fn drain(&self, nonblocking: bool)")
    enqueue_fn = item(job_src, "pub(crate) fn enqueue(")
    assert "GFP_KERNEL" not in reap_fn + wdog_fn + compact_fn + track_fn + lock_fn + drain_fn
    assert drain_fn.count("q.track_active(") == 2
    assert enqueue_fn.index("rt.inner.queue.lock().inline_room()") < enqueue_fn.index("self.backend.try_early")
    assert "q.track_active(" in enqueue_fn
    assert enqueue_fn.index("rt.inner.reserve_entry()") < enqueue_fn.index("q.entries.push_within_capacity(")
    assert wdog_fn.index("q.compact_active();") < wdog_fn.index("q.wdog_slot = Some(idx);")
    assert "q.update_wdog(sub, head_changed);" in drain_fn
    assert "q.update_wdog(sub, false);" in wdog_fn
    assert "asahi_g17_rt_sub_cancel_wdog(" not in drain_fn + wdog_fn

    assert "self.wdog_slot != Some(self.active_head)" in reap_fn
    assert "self.wdog_slot.is_none()" in reap_fn
    assert "q.wdog_slot = Some(idx);" in wdog_fn
    assert "q.active_head = q.active_head.min(slot_idx);" in wdog_fn

    if mutation == "drop-wdog-slot-guard":
        reap_fn = reap_fn.replace("&& self.wdog_slot != Some(self.active_head)", "", 1)
        wdog_fn = wdog_fn.replace("q.active_head = q.active_head.min(slot_idx);", "", 1)
    elif mutation == "drop-deadline-check":
        assert "if now < job.deadline_ns {" in wdog_fn
        wdog_fn = wdog_fn.replace("if now < job.deadline_ns {", "if false {", 1)
    elif mutation == "lose-watchdog-hole":
        compact_fn = compact_fn.replace("self.wdog_slot.is_some()", "false", 1)
    elif mutation == "skip-inline-credit":
        inline_fn = inline_fn.replace("self.active_live < self.credits", "true", 1)

    # A full vector must reject a push. Allocation can let the worker consume FIFO entries.
    queue_methods = (
        "\n".join((inline_fn, compact_fn, track_fn, reap_fn, update_fn))
        .replace("ActiveJob<B>", "ActiveJob")
        .replace(".push_within_capacity(", ".checked_push(")
        .replace("super::now_ns()", "now_ns()")
    )
    inner_methods = (
        "\n".join((lock_fn, reserve_fn))
        .replace("kernel::sync::MutexGuard<'_, RtQueue<B>>", "std::sync::MutexGuard<'_, RtQueue>")
        .replace("self.queue.lock()", "self.queue.lock().unwrap()")
        .replace("KVVec::with_capacity(capacity, GFP_KERNEL_ACCOUNT)?", "self.allocate_entries(capacity)?")
        .replace(".push_within_capacity(", ".checked_push(")
        .replace(".drain_all()", ".drain(..)")
        .replace("-> Result {", "-> Result<(), i32> {")
    )

    wdog_respects_deadline = "if now < job.deadline_ns {" in wdog_fn
    wdog_putback_clamps_head = "q.active_head = q.active_head.min(slot_idx);" in wdog_fn

    return f"""
use std::cell::{{Cell, RefCell}};

const TIMEOUT_MS: u32 = 2000;

thread_local! {{
    static CLOCK_NS: Cell<u64> = const {{ Cell::new(10_000_000_000) }};
    static ARMED: Cell<bool> = const {{ Cell::new(false) }};
    static ON_DROP: RefCell<Option<Box<dyn FnOnce()>>> = const {{ RefCell::new(None) }};
}}

unsafe fn asahi_g17_rt_sub_cancel_wdog(_: *mut core::ffi::c_void) {{
    ARMED.with(|timer| timer.set(false));
}}

unsafe fn asahi_g17_rt_sub_arm_wdog(_: *mut core::ffi::c_void, _: u32, _: bool) {{
    ARMED.with(|timer| timer.set(true));
}}

fn now_ns() -> u64 {{
    CLOCK_NS.with(|c| c.get())
}}

fn set_now_ns(v: u64) {{
    CLOCK_NS.with(|c| c.set(v));
}}

#[derive(Clone)]
struct Fence {{
    signaled: std::rc::Rc<Cell<bool>>,
}}

impl Fence {{
    fn new(signaled: bool) -> Self {{
        Self {{ signaled: std::rc::Rc::new(Cell::new(signaled)) }}
    }}
    fn signal(&self) {{
        self.signaled.set(true);
    }}
}}

fn completion_fence_status(f: &Fence) -> i32 {{
    if f.signaled.get() {{ 1 }} else {{ 0 }}
}}

struct ActiveJob {{
    id: u32,
    fence: Fence,
    deadline_ns: u64,
}}

impl Drop for ActiveJob {{
    fn drop(&mut self) {{
        if let Some(callback) = ON_DROP.with(|hook| hook.take()) {{
            callback();
        }}
    }}
}}

trait CheckedPush<T> {{
    fn checked_push(&mut self, value: T) -> Result<(), ()>;
}}
impl<T> CheckedPush<T> for Vec<T> {{
    fn checked_push(&mut self, value: T) -> Result<(), ()> {{
        if self.len() == self.capacity() {{ return Err(()); }}
        self.push(value);
        Ok(())
    }}
}}

const EOVERFLOW: i32 = -75;
struct RtInner {{
    queue: std::sync::Mutex<RtQueue>,
    fail: Cell<bool>,
}}
impl RtInner {{
    fn allocate_entries(&self, capacity: usize) -> Result<Vec<Option<u32>>, i32> {{
        // A worker can still retire the head while allocation is in reclaim.
        let mut q = self.queue.try_lock().expect("allocated under the RT queue lock");
        if self.fail.get() {{ return Err(-12); }}
        if !q.entries.is_empty() {{
            let head = q.head;
            q.entries[head] = None;
            q.head += 1;
        }}
        Ok(Vec::with_capacity(capacity))
    }}
    {inner_methods}
}}

struct RtQueue {{
    credits: usize,
    entries: Vec<Option<u32>>,
    head: usize,
    active: Vec<Option<ActiveJob>>,
    active_head: usize,
    active_live: usize,
    wdog_slot: Option<usize>,
    wdog_fence: Option<Fence>,
}}

impl RtQueue {{
    fn new() -> Self {{
        Self {{
            credits: 3,
            entries: Vec::new(),
            head: 0,
            active: Vec::with_capacity(3),
            active_head: 0,
            active_live: 0,
            wdog_slot: None,
            wdog_fence: None,
        }}
    }}

    fn push_active(&mut self, id: u32, fence: Fence) {{
        assert!(self.inline_room());
        let empty = self.active_live == 0;
        assert_eq!(self.track_active(ActiveJob {{ id, fence, deadline_ns: 0 }}), empty);
    }}

    {queue_methods}

    fn watchdog_take_head(&mut self) -> Result<(usize, ActiveJob), Option<u32>> {{
        loop {{
            let mut reaped = None;
            self.reap_completed(&mut reaped);
            if reaped.is_none() {{ break; }}
        }}
        if self.wdog_slot.is_some() {{
            return Err(None);
        }}
        self.compact_active();
        let now = now_ns();
        let timeout_ns = u64::from(TIMEOUT_MS) * 1_000_000;
        let active_head = self.active_head;
        for (idx, slot) in self.active.iter_mut().enumerate().skip(active_head) {{
            if let Some(job) = slot.as_mut() {{
                if job.deadline_ns == 0 {{
                    job.deadline_ns = now.saturating_add(timeout_ns);
                }}
                if {str(wdog_respects_deadline).lower()} && now < job.deadline_ns {{
                    let rem = ((job.deadline_ns - now) / 1_000_000)
                        .max(1)
                        .min(u64::from(TIMEOUT_MS)) as u32;
                    return Err(Some(rem));
                }}
                let job = self.active[idx].take().unwrap();
                self.wdog_slot = Some(idx);
                self.wdog_fence = Some(job.fence.clone());
                return Ok((idx, job));
            }}
        }}
        Err(None)
    }}

    fn watchdog_put_back(&mut self, slot_idx: usize, mut head: ActiveJob, done_now: bool) {{
        let timeout_ns = u64::from(TIMEOUT_MS) * 1_000_000;
        self.wdog_slot = None;
        self.wdog_fence = None;
        let now_after = now_ns();
        if done_now {{
            self.active_live = self.active_live.saturating_sub(1);
            while self.active_head < self.active.len() && self.active[self.active_head].is_none() {{
                self.active_head += 1;
            }}
            if self.active_head >= self.active.len() {{
                self.active.clear();
                self.active_head = 0;
            }}
        }} else {{
            head.deadline_ns = now_after.saturating_add(timeout_ns);
            self.active[slot_idx] = Some(head);
            if {str(wdog_putback_clamps_head).lower()} {{
                self.active_head = self.active_head.min(slot_idx);
            }}
        }}
    }}
}}

fn main() {{
    assert!({str(has_in_task).lower()}, "rt_events.c: missing in_task() guard in asahi_g17_rt_sub_fence_cb");
    assert!({str(has_depth_int).lower()}, "rt_events.c: missing int rt_inline_depth");
    assert!({str(has_dfl_wq).lower()}, "rt_events.c: missing system_dfl_wq");

    // Case 1: Take head -> concurrent reap_completed() (sole active job) -> put back -> next watchdog sees it.
    {{
        set_now_ns(10_000_000_000);
        let mut q = RtQueue::new();
        let f0 = Fence::new(false);
        q.push_active(10, f0.clone());

        // Advance past deadline so watchdog takes head slot 0.
        set_now_ns(12_500_000_000);
        let (slot_idx, head) = q.watchdog_take_head().expect("should take expired head");
        assert_eq!(slot_idx, 0);
        assert_eq!(head.id, 10);

        // Concurrent drain() calls reap_completed() while head is taken out.
        let mut reaped = None;
        q.reap_completed(&mut reaped);
        assert!(reaped.is_none());
        assert_eq!(q.active_head, 0, "reap_completed advanced active_head past wdog_slot!");
        assert_eq!(q.active.len(), 1, "reap_completed cleared active while wdog_slot held!");

        // Watchdog excuses head and puts it back.
        q.watchdog_put_back(slot_idx, head, false);
        assert_eq!(q.active_head, 0);
        assert_eq!(q.active_live, 1);

        // Next watchdog scan before renewed deadline must see job 10 and re-arm, not lose it.
        set_now_ns(13_000_000_000);
        match q.watchdog_take_head() {{
            Err(Some(rem)) => assert!(rem >= 1400 && rem <= 1600, "unexpected rem={{}}", rem),
            other => panic!("expected early re-arm for excused head, got {{:?}}", other.is_ok()),
        }}

        // Once renewed deadline passes, watchdog must take job 10 again.
        set_now_ns(15_000_000_000);
        let (slot2, head2) = q.watchdog_take_head().expect("excused job disappeared from watchdog scan!");
        assert_eq!(slot2, 0);
        assert_eq!(head2.id, 10);

        // Mark finished and retire.
        f0.signal();
        q.watchdog_put_back(slot2, head2, true);
        assert_eq!(q.active_live, 0);
        assert!(q.active.is_empty());
        assert_eq!(q.active_head, 0);
    }}

    // Case 2: Take head (slot 0) with a second job (slot 1) that completes concurrently.
    {{
        set_now_ns(20_000_000_000);
        let mut q = RtQueue::new();
        let f0 = Fence::new(false);
        let f1 = Fence::new(false);
        q.push_active(1, f0.clone());
        q.push_active(2, f1.clone());

        set_now_ns(22_500_000_000);
        let (slot_idx, head) = q.watchdog_take_head().expect("should take head 1");
        assert_eq!(slot_idx, 0);

        // Job 2 finishes while job 1 is being inspected by watchdog.
        f1.signal();
        let mut reaped = None;
        q.reap_completed(&mut reaped);
        assert_eq!(reaped.unwrap().id, 2);
        assert_eq!(q.active_live, 1);
        assert_eq!(q.active_head, 0, "active_head must stay pinned at wdog_slot 0");

        // Excuse job 1 and put back -> must still be visible and reclaimable.
        q.watchdog_put_back(slot_idx, head, false);
        assert_eq!(q.active_head, 0);
        f0.signal();
        let mut reaped2 = None;
        q.reap_completed(&mut reaped2);
        assert_eq!(reaped2.unwrap().id, 1);
        assert_eq!(q.active_live, 0);
        assert!(q.active.is_empty());
    }}

    // Case 3: Newly promoted head job gets a fresh deadline and is NOT prematurely timed out.
    {{
        set_now_ns(30_000_000_000);
        let mut q = RtQueue::new();
        let f0 = Fence::new(false);
        let f1 = Fence::new(false);
        q.push_active(100, f0.clone());
        q.push_active(101, f1.clone());

        // Old timer fires at +2.0s, right after job 100 completed.
        set_now_ns(32_000_000_000);
        f0.signal();
        match q.watchdog_take_head() {{
            Err(Some(rem)) => assert_eq!(rem, TIMEOUT_MS, "promoted head must get full TIMEOUT_MS"),
            other => panic!("promoted head was prematurely timed out! ok={{}}", other.is_ok()),
        }}
    }}

    // A long-running watchdog loan and a younger busy command survive repeated
    // out-of-order completions without allocating more active slots.
    {{
        set_now_ns(40_000_000_000);
        let mut q = RtQueue::new();
        q.push_active(1, Fence::new(true));
        q.push_active(2, Fence::new(false));
        q.push_active(3, Fence::new(false));
        assert!(!q.inline_room(), "full credits must defer an early kick");
        assert!(matches!(q.watchdog_take_head(), Err(Some(TIMEOUT_MS))));
        set_now_ns(43_000_000_000);
        let (slot, head) = q.watchdog_take_head().unwrap();
        assert_eq!((slot, head.id), (0, 2));
        for id in 4..100 {{
            q.push_active(id, Fence::new(true));
            assert!(!q.inline_room(), "the borrowed slot still consumes a credit");
            let mut done = None;
            q.reap_completed(&mut done);
            assert_eq!(done.unwrap().id, id);
            assert_eq!(q.active.capacity(), 3);
            assert!(q.active[0].is_none());
            assert_eq!(q.active[1].as_ref().unwrap().id, 3);
        }}
        q.watchdog_put_back(slot, head, false);
        assert_eq!(q.active[0].as_ref().unwrap().id, 2);
        assert_eq!(q.active[1].as_ref().unwrap().id, 3);
    }}

    // Releasing an old packet lets an inline kick refill the queue before
    // the drainer relocks. Keep its timer and bound this pass to the old job.
    {{
        let mut q = RtQueue::new();
        q.push_active(1, Fence::new(true));
        let inner = std::rc::Rc::new(RtInner {{ queue: std::sync::Mutex::new(q), fail: Cell::new(false) }});
        let submit = inner.clone();
        ON_DROP.with(|hook| hook.replace(Some(Box::new(move || {{
            let mut q = submit.queue.try_lock().expect("last packet dropped under the RT lock");
            assert_eq!(q.active_live, 0);
            q.push_active(2, Fence::new(true));
            ARMED.with(|timer| timer.set(true));
        }}))));
        let (q, changed, any) = inner.reap_and_lock();
        assert!(any && q.active_live == 1);
        assert_eq!(q.active[0].as_ref().unwrap().id, 2);
        q.update_wdog(std::ptr::null_mut(), changed);
        assert!(ARMED.with(|timer| timer.get()), "old empty queue disarmed the new job");
        drop(q);
        let (q, changed, any) = inner.reap_and_lock();
        assert!(any && q.active_live == 0);
        q.update_wdog(std::ptr::null_mut(), changed);
        assert!(!ARMED.with(|timer| timer.get()));
    }}

    // An allocation failure leaves existing waiters untouched. A successful
    // retry copies the live queue after the worker has advanced the head.
    {{
        let mut q = RtQueue::new();
        q.push_active(1, Fence::new(true));
        q.push_active(2, Fence::new(true));
        q.push_active(3, Fence::new(true));
        q.entries = vec![Some(30), Some(31)];
        let inner = RtInner {{ queue: std::sync::Mutex::new(q), fail: Cell::new(true) }};
        let (q, _, any) = inner.reap_and_lock();
        assert!(any && q.active.is_empty() && q.active_live == 0);
        assert!(!q.inline_room(), "the drainer already owns a FIFO entry");
        drop(q);
        assert_eq!(inner.reserve_entry(), Err(-12));
        assert_eq!(inner.queue.lock().unwrap().entries, [Some(30), Some(31)]);
        inner.fail.set(false);
        inner.reserve_entry().unwrap();
        let mut q = inner.queue.lock().unwrap();
        assert_eq!(q.head, 1);
        assert_eq!(q.entries[q.head], Some(31));
        q.entries.checked_push(Some(32)).unwrap();
        assert_eq!(q.entries, [None, Some(31), Some(32)]);
    }}

    println!("PASS g17 M5 RtScheduler credits, FIFO, watchdog slot & in_task tests");
}}
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--mutation",
        choices=[
            "drop-wdog-slot-guard",
            "drop-deadline-check",
            "drop-in-task-guard",
            "lose-watchdog-hole",
            "skip-inline-credit",
        ],
    )
    args = ap.parse_args()
    src = build_harness(args.mutation)
    with tempfile.TemporaryDirectory() as td:
        rs = pathlib.Path(td) / "test.rs"
        binp = pathlib.Path(td) / "test"
        rs.write_text(src)
        subprocess.run(["rustc", "-O", str(rs), "-o", str(binp)], check=True)
        res = subprocess.run([str(binp)], check=False)
        return res.returncode


if __name__ == "__main__":
    sys.exit(main())
