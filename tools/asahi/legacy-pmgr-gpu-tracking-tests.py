#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for legacy G13/G14 apple-pmgr-misc GPU duty-cycle tracking.

Verifies structural invariants across:
  - drivers/gpu/drm/asahi/pmgr.rs
  - drivers/gpu/drm/asahi/g14_v27_2.rs
  - drivers/gpu/drm/asahi/driver.rs
  - drivers/gpu/drm/asahi/gpu.rs
  - drivers/gpu/drm/asahi/queue/mod.rs

and extracts and compiles the production `TrackingGuard` and `BusyGuard` types
from `pmgr.rs` along with the `PmgrBusyGuard` drop-ordering and error-rollback
protocol from `gpu.rs`. Kills each negative-control mutation with a Rust panic
(exit 101).
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ASAHI = ROOT / 'drivers/gpu/drm/asahi'

MUTATIONS = (
    'double-stop-tracking',
    'busy-in-submit',
    'drop-order-op-first',
    'drop-order-active-before-put',
    'no-rollback-on-eagain',
    'start-tracking-before-init',
    'duplicate-extern-in-g14',
)


def extract_item(source, signature, attributes=False):
    assert source.count(signature) == 1, (
        f'expected 1 occurrence of {signature!r}, got {source.count(signature)}'
    )
    start = source.index(signature)
    if attributes:
        while True:
            line = source.rfind('\n', 0, start - 1) + 1
            stripped = source[line:start].strip()
            if not (
                stripped.startswith('#[')
                or stripped.startswith('///')
                or stripped.startswith('//')
            ):
                break
            start = line
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        ch = source[end]
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
        end += 1
    return source[start:end]


def inspect_structure(pmgr_src, g14_src, driver_src, gpu_src, queue_src):
    cfg_gate = (
        '#[cfg(any(CONFIG_APPLE_PMGR_MISC = "y", '
        'all(CONFIG_APPLE_PMGR_MISC = "m", MODULE)))]'
    )
    pmgr_cfg_ok = (
        cfg_gate in pmgr_src
        and 'fn apple_pmgr_gpu_tracking_start();' in pmgr_src
        and 'fn apple_pmgr_gpu_tracking_stop();' in pmgr_src
        and 'fn apple_pmgr_gpu_busy_get() -> kernel::ffi::c_int;' in pmgr_src
        and 'fn apple_pmgr_gpu_busy_put();' in pmgr_src
    )
    g14_shares_pmgr = (
        'apple_pmgr_gpu_' not in g14_src and 'use crate::pmgr::{' in g14_src
    )

    probe_fn = extract_item(driver_src, "    fn probe<'bound>(")
    init_pos = probe_fn.find('gpu.init()?;')
    start_pos = probe_fn.find('crate::pmgr::GpuTracking::start()')
    reg_pos = probe_fn.find('drm::Registration::new(')
    probe_order_ok = (
        init_pos >= 0 and start_pos >= 0 and reg_pos >= 0
        and init_pos < start_pos < reg_pos
    )

    unbind_fn = extract_item(driver_src, "    fn unbind<'bound>(")
    drop_impl = extract_item(driver_src, "impl Drop for AsahiPlatformDriverData<'_> {")
    sleep_prep = extract_item(driver_src, 'unsafe extern "C" fn sleep_prepare(')
    sleep_comp = extract_item(driver_src, 'unsafe extern "C" fn sleep_complete(')
    driver_wiring_ok = (
        'tracking.stop();' in unbind_fn
        and 'gpu.sleep_unpause_s2idle();' in unbind_fn
        and 'tracking.stop();' in drop_impl
        and 'gpu.sleep_pause_s2idle()' in sleep_prep
        and 'gpu.sleep_unpause_s2idle()' in sleep_comp
    )

    qj_struct = extract_item(queue_src, 'pub(crate) struct QueueJob {')
    busy_field = qj_struct.find('pmgr_busy:')
    op_field = qj_struct.find('op_guard:')
    queue_job_field_order_ok = busy_field >= 0 and op_field >= 0 and busy_field < op_field

    q_submit = extract_item(queue_src, "    fn submit<'drm>(")
    submit_skips_busy = (
        'pmgr_busy: None,' in q_submit
        and 'acquire_pmgr_busy' not in q_submit
        and '!gpu.is_s2idle_paused()' in q_submit
    )

    q_prepare = extract_item(queue_src, '    fn prepare(job: &mut Self) -> Option<Fence> {')
    q_run = extract_item(
        queue_src, '    fn run(job: &mut Self) -> Result<Option<dma_fence::Fence>> {'
    )
    busy_pos = q_run.find('gpu.acquire_pmgr_busy()?')
    op_pos = q_run.find('gpu.start_op()?')
    sub_pos = q_run.find('wqjob.submit()?')
    store_pos = q_run.find('job.pmgr_busy = Some(busy);')
    queue_run_ok = (
        'sleep_gate_fence()' in q_prepare
        and busy_pos >= 0 and op_pos >= 0 and sub_pos >= 0 and store_pos >= 0
        and busy_pos < op_pos < sub_pos < store_pos
    )

    gpu_impl = extract_item(gpu_src, 'impl Gpu for GpuManager::ver {')
    sleep_prep_gpu = extract_item(
        gpu_impl, '    fn sleep_prepare(&self, asc_ctl: *mut u8) -> Result {'
    )
    sleep_seal_gpu = extract_item(gpu_impl, '    fn sleep_seal(&self) -> Result {')
    sleep_susp_gpu = extract_item(
        gpu_impl, '    fn sleep_suspend(&self, asc_cpu_control: *mut core::ffi::c_void) -> Result {'
    )
    gpu_sleep_drain_ok = (
        'pmgr_active_jobs.load(Ordering::Acquire) == 0' in sleep_prep_gpu
        and 'pmgr_active_jobs.load(Ordering::Acquire)' in sleep_seal_gpu
        and 'pmgr_active_jobs.load(Ordering::Acquire)' in sleep_susp_gpu
    )

    return {
        'PMGR_CFG_OK': pmgr_cfg_ok,
        'G14_SHARES_PMGR': g14_shares_pmgr,
        'PROBE_ORDER_OK': probe_order_ok,
        'DRIVER_WIRING_OK': driver_wiring_ok,
        'QUEUE_JOB_FIELD_ORDER_OK': queue_job_field_order_ok,
        'SUBMIT_SKIPS_BUSY': submit_skips_busy,
        'QUEUE_RUN_OK': queue_run_ok,
        'GPU_SLEEP_DRAIN_OK': gpu_sleep_drain_ok,
    }


def build_harness(mutation=None):
    pmgr_src = (ASAHI / 'pmgr.rs').read_text()
    g14_src = (ASAHI / 'g14_v27_2.rs').read_text()
    driver_src = (ASAHI / 'driver.rs').read_text()
    gpu_src = (ASAHI / 'gpu.rs').read_text()
    queue_src = (ASAHI / 'queue/mod.rs').read_text()

    if mutation == 'double-stop-tracking':
        old = (
            'if self.active.swap(false, Ordering::AcqRel) {\n'
            '            (self.stop_fn)();\n'
            '        }'
        )
        assert old in pmgr_src
        pmgr_src = pmgr_src.replace(old, '(self.stop_fn)();', 1)
    elif mutation == 'busy-in-submit':
        old = 'pmgr_busy: None,'
        assert old in queue_src
        queue_src = queue_src.replace(old, 'pmgr_busy: Some(gpu.acquire_pmgr_busy()?),', 1)
    elif mutation == 'drop-order-op-first':
        old = '    pmgr_busy: Option<gpu::PmgrBusyGuard>,\n    op_guard: Option<gpu::OpGuard>,'
        assert old in queue_src
        queue_src = queue_src.replace(
            old,
            '    op_guard: Option<gpu::OpGuard>,\n    pmgr_busy: Option<gpu::PmgrBusyGuard>,',
            1,
        )
    elif mutation == 'drop-order-active-before-put':
        old = '        core::mem::drop(self.busy.take());\n        self.mgr.end_pmgr_busy();'
        assert old in gpu_src
        gpu_src = gpu_src.replace(
            old,
            '        self.mgr.end_pmgr_busy();\n        core::mem::drop(self.busy.take());',
            1,
        )
    elif mutation == 'no-rollback-on-eagain':
        old = (
            '            Err(err) => {\n'
            '                self.pmgr_active_jobs.fetch_sub(1, Ordering::Release);\n'
            '                Err(err)\n'
            '            }'
        )
        assert old in gpu_src
        gpu_src = gpu_src.replace(old, '            Err(err) => Err(err)', 1)
    elif mutation == 'start-tracking-before-init':
        old = '        gpu.init()?;\n        let legacy_pmgr = crate::pmgr::GpuTracking::start();'
        assert old in driver_src
        driver_src = driver_src.replace(
            old,
            '        let legacy_pmgr = crate::pmgr::GpuTracking::start();\n        gpu.init()?;',
            1,
        )
    elif mutation == 'duplicate-extern-in-g14':
        g14_src += '\nunsafe extern "C" { fn apple_pmgr_gpu_busy_get() -> i32; }\n'

    flags = inspect_structure(pmgr_src, g14_src, driver_src, gpu_src, queue_src)
    flag_defs = '\n'.join(
        f'const {k}: bool = {"true" if v else "false"};' for k, v in flags.items()
    )

    tracking_struct = extract_item(pmgr_src, 'pub(crate) struct TrackingGuard<F: Fn() = fn()> {')
    tracking_impl = extract_item(pmgr_src, 'impl<F: Fn()> TrackingGuard<F> {')
    tracking_drop = extract_item(pmgr_src, 'impl<F: Fn()> Drop for TrackingGuard<F> {')
    busy_struct = extract_item(pmgr_src, 'pub(crate) struct BusyGuard<F: Fn() = fn()> {')
    busy_impl = extract_item(pmgr_src, 'impl<F: Fn()> BusyGuard<F> {')
    busy_drop = extract_item(pmgr_src, 'impl<F: Fn()> Drop for BusyGuard<F> {')

    pmgr_busy_guard_struct = extract_item(gpu_src, 'pub(crate) struct PmgrBusyGuard {').replace(
        'crate::pmgr::GpuBusy', 'GpuBusy'
    )
    pmgr_busy_guard_drop = extract_item(gpu_src, 'impl Drop for PmgrBusyGuard {')
    acquire_fn = (
        extract_item(
            gpu_src,
            '    pub(crate) fn acquire_pmgr_busy(\n'
            if 'acquire_pmgr_busy(\n' in gpu_src
            else '    pub(crate) fn acquire_pmgr_busy(self: &Arc<GpuManager::ver>) '
            '-> Result<PmgrBusyGuard> {',
        )
        .replace('GpuManager::ver', 'FakeGpuManager')
        .replace('crate::pmgr::GpuBusy', 'GpuBusy')
    )

    return f'''
use std::sync::atomic::{{AtomicBool, AtomicI32, AtomicU32, Ordering}};
use std::sync::{{Arc, Mutex}};

{flag_defs}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
struct Error(i32);

const ENODEV: Error = Error(-19);
const EAGAIN: Error = Error(-11);
const EBUSY: Error = Error(-16);
const ETIMEDOUT: Error = Error(-110);
const ENOMEM: Error = Error(-12);

type Result<T = ()> = core::result::Result<T, Error>;

static EVENTS: Mutex<Vec<&'static str>> = Mutex::new(Vec::new());
static PMGR_TRACKED: AtomicI32 = AtomicI32::new(0);
static PMGR_BUSY: AtomicI32 = AtomicI32::new(0);
static PMGR_NEXT_ERR: AtomicI32 = AtomicI32::new(0);

fn reset_pmgr() {{
    EVENTS.lock().unwrap().clear();
    PMGR_TRACKED.store(0, Ordering::SeqCst);
    PMGR_BUSY.store(0, Ordering::SeqCst);
    PMGR_NEXT_ERR.store(0, Ordering::SeqCst);
}}

fn record(ev: &'static str) {{
    EVENTS.lock().unwrap().push(ev);
}}

fn pmgr_gpu_tracking_start() {{
    PMGR_TRACKED.fetch_add(1, Ordering::SeqCst);
    record("tracking_start");
}}

fn pmgr_gpu_tracking_stop() {{
    let prev = PMGR_TRACKED.fetch_sub(1, Ordering::SeqCst);
    assert!(prev > 0, "apple_pmgr_gpu_tracking_stop underflow: prev={{}}", prev);
    record("tracking_stop");
}}

fn pmgr_gpu_busy_get() -> Result {{
    let err = PMGR_NEXT_ERR.swap(0, Ordering::SeqCst);
    if err != 0 {{
        record("busy_get_err");
        return Err(Error(err));
    }}
    PMGR_BUSY.fetch_add(1, Ordering::SeqCst);
    record("busy_get");
    Ok(())
}}

fn pmgr_gpu_busy_put() {{
    let prev = PMGR_BUSY.fetch_sub(1, Ordering::SeqCst);
    assert!(prev > 0, "apple_pmgr_gpu_busy_put underflow: prev={{}}", prev);
    record("busy_put");
}}

{tracking_struct}
{tracking_impl}
{tracking_drop}

type GpuTracking = TrackingGuard<fn()>;
impl GpuTracking {{
    fn start() -> Self {{
        Self::with_hooks(pmgr_gpu_tracking_start, pmgr_gpu_tracking_stop)
    }}
}}

{busy_struct}
{busy_impl}
{busy_drop}

type GpuBusy = BusyGuard<fn()>;
impl GpuBusy {{
    fn acquire() -> Result<Self> {{
        Self::with_hooks(pmgr_gpu_busy_get, pmgr_gpu_busy_put)
    }}
}}

trait GpuManagerPriv {{
    fn end_op(&self);
    fn end_pmgr_busy(&self);
}}

struct OpGuard(Arc<dyn GpuManagerPriv>);
impl Drop for OpGuard {{
    fn drop(&mut self) {{
        self.0.end_op();
    }}
}}

{pmgr_busy_guard_struct}
{pmgr_busy_guard_drop}

struct FakeGpuManager {{
    crashed: AtomicBool,
    pmgr_active_jobs: AtomicU32,
    pending_ops: AtomicU32,
}}

impl FakeGpuManager {{
    fn new() -> Arc<Self> {{
        Arc::new(Self {{
            crashed: AtomicBool::new(false),
            pmgr_active_jobs: AtomicU32::new(0),
            pending_ops: AtomicU32::new(0),
        }})
    }}

    fn is_crashed(&self) -> bool {{
        self.crashed.load(Ordering::Relaxed)
    }}

    fn start_op(self: &Arc<Self>) -> Result<OpGuard> {{
        if self.is_crashed() {{
            return Err(ENODEV);
        }}
        self.pending_ops.fetch_add(1, Ordering::AcqRel);
        record("start_op");
        Ok(OpGuard(self.clone()))
    }}

{acquire_fn}
}}

impl GpuManagerPriv for FakeGpuManager {{
    fn end_op(&self) {{
        let prev = self.pending_ops.fetch_sub(1, Ordering::Release);
        assert!(prev > 0, "pending_ops underflow");
        record("end_op");
    }}

    fn end_pmgr_busy(&self) {{
        let prev = self.pmgr_active_jobs.fetch_sub(1, Ordering::Release);
        assert!(prev > 0, "pmgr_active_jobs underflow");
        record("end_pmgr_busy");
    }}
}}

// Field order matches QueueJob in drivers/gpu/drm/asahi/queue/mod.rs.
struct SimulatedQueueJob {{
    pmgr_busy: Option<PmgrBusyGuard>,
    _op_guard: Option<OpGuard>,
}}

fn test_structural_invariants() {{
    assert!(PMGR_CFG_OK, "pmgr.rs must gate C symbols on reachable CONFIG_APPLE_PMGR_MISC");
    assert!(G14_SHARES_PMGR, "g14_v27_2.rs must share crate::pmgr without duplicate extern C");
    assert!(
        PROBE_ORDER_OK,
        "GpuTracking::start() must follow gpu.init()? and precede DRM register"
    );
    assert!(DRIVER_WIRING_OK, "driver.rs must stop tracking on unbind/Drop and wire s2idle pause");
    assert!(QUEUE_JOB_FIELD_ORDER_OK, "QueueJob must declare pmgr_busy before op_guard");
    assert!(SUBMIT_SKIPS_BUSY, "Queue::submit must not acquire PMGR busy while waiting on in_sync");
    assert!(QUEUE_RUN_OK, "QueueJob::run must acquire PMGR busy before start_op/submit");
    assert!(GPU_SLEEP_DRAIN_OK, "gpu.rs sleep paths must drain pmgr_active_jobs");
}}

fn test_tracking_probe_and_unbind() {{
    reset_pmgr();

    // Probe fails before init: never tracked.
    let probe_before_init = || -> Result<GpuTracking> {{ Err(ENODEV) }};
    assert_eq!(probe_before_init().err(), Some(ENODEV));
    assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 0);

    // Probe fails after init (e.g. DRM register fails): RAII unwinds tracking.
    let probe_after_init = || -> Result<GpuTracking> {{
        let _tracking = GpuTracking::start();
        assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 1);
        Err(ENOMEM)
    }};
    assert_eq!(probe_after_init().err(), Some(ENOMEM));
    assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 0);

    // Normal lifecycle: unbind calls stop(), then Drop calls stop() again idempotently.
    {{
        let tracking = GpuTracking::start();
        assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 1);
        tracking.stop();
        assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 0);
        tracking.stop();
        assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 0);
    }}
    assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 0);
}}

fn test_busy_refcount_and_drop_order() {{
    reset_pmgr();
    let gpu = FakeGpuManager::new();

    // Job with in_sync holds op_guard from submit, pmgr_busy only once run() executes.
    let mut job = SimulatedQueueJob {{
        pmgr_busy: None,
        _op_guard: Some(gpu.start_op().unwrap()),
    }};
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pending_ops.load(Ordering::SeqCst), 1);

    // run() acquires pmgr_busy; overlapping second job bumps 1 -> 2.
    job.pmgr_busy = Some(gpu.acquire_pmgr_busy().unwrap());
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 1);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 1);

    let job2 = SimulatedQueueJob {{
        pmgr_busy: Some(gpu.acquire_pmgr_busy().unwrap()),
        _op_guard: Some(gpu.start_op().unwrap()),
    }};
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 2);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 2);

    drop(job2);
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 1);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 1);

    EVENTS.lock().unwrap().clear();
    drop(job);
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pending_ops.load(Ordering::SeqCst), 0);
    assert_eq!(
        *EVENTS.lock().unwrap(),
        vec!["busy_put", "end_pmgr_busy", "end_op"],
        "busy_put must happen-before end_pmgr_busy and end_op"
    );
}}

fn test_errors_and_crashed_rollback() {{
    reset_pmgr();
    let gpu = FakeGpuManager::new();

    for err in [EAGAIN, ETIMEDOUT, EBUSY] {{
        PMGR_NEXT_ERR.store(err.0, Ordering::SeqCst);
        let res = gpu.acquire_pmgr_busy();
        assert_eq!(res.err(), Some(err));
        assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
        assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
    }}

    // Crashed GPU fails fast without touching PMGR.
    EVENTS.lock().unwrap().clear();
    gpu.crashed.store(true, Ordering::SeqCst);
    assert_eq!(gpu.acquire_pmgr_busy().err(), Some(ENODEV));
    assert!(EVENTS.lock().unwrap().is_empty());
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
}}

fn test_prepub_failure_drops_busy_immediately() {{
    reset_pmgr();
    let gpu = FakeGpuManager::new();
    let mut job = SimulatedQueueJob {{
        pmgr_busy: None,
        _op_guard: None,
    }};

    let run_with_submit_err = |job: &mut SimulatedQueueJob| -> Result {{
        let pmgr_busy = if job.pmgr_busy.is_none() {{
            Some(gpu.acquire_pmgr_busy()?)
        }} else {{
            None
        }};
        assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 1);
        assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 1);
        // Simulate wqjob.submit()? failure before storing into job.pmgr_busy.
        let _ = &pmgr_busy;
        Err(ENOMEM)
    }};

    assert_eq!(run_with_submit_err(&mut job), Err(ENOMEM));
    assert!(job.pmgr_busy.is_none());
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
}}

fn main() {{
    test_structural_invariants();
    test_tracking_probe_and_unbind();
    test_busy_refcount_and_drop_order();
    test_errors_and_crashed_rollback();
    test_prepub_failure_drops_busy_immediately();
    println!("legacy-pmgr-gpu-tracking-tests: PASS");
}}
'''


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--mutation', choices=MUTATIONS, default=None)
    ap.add_argument('--work-dir', default=None)
    args = ap.parse_args()

    src = build_harness(args.mutation)
    rustc = os.environ.get('HOSTRUSTC', os.environ.get('RUSTC', 'rustc'))
    if args.work_dir:
        work = Path(args.work_dir)
        work.mkdir(parents=True, exist_ok=True)
        tmp = None
    else:
        tmp = tempfile.TemporaryDirectory(prefix='legacy-pmgr-gpu-tracking-')
        work = Path(tmp.name)

    try:
        rs = work / 'harness.rs'
        exe = work / 'harness'
        rs.write_text(src)
        cmd = [rustc, '--edition=2021', '-O', str(rs), '-o', str(exe)]
        if args.mutation is None:
            cmd.extend(['-D', 'warnings'])
        subprocess.run(cmd, check=True)
        res = subprocess.run([str(exe)])
        sys.exit(res.returncode)
    finally:
        if tmp is not None:
            tmp.cleanup()


if __name__ == '__main__':
    main()
