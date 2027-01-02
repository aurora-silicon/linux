#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for legacy G13/G14 apple-pmgr-misc GPU duty-cycle tracking.

Verifies structural invariants across:
  - drivers/soc/apple/apple-pmgr-misc.c
  - drivers/gpu/drm/asahi/sleep_pd.c
  - drivers/gpu/drm/asahi/pmgr.rs
  - drivers/gpu/drm/asahi/g14_v27_2.rs
  - drivers/gpu/drm/asahi/driver.rs
  - drivers/gpu/drm/asahi/gpu.rs
  - drivers/gpu/drm/asahi/queue/mod.rs

and extracts and compiles the production `TrackingGuard`, `BusyGuard`,
`PmgrBusyGuard`, `SleepAdmitGuard`, `PublishedPmgrGuard`, `try_admit_for_sleep`,
and `acquire_pmgr_busy` protocols. Kills each negative-control mutation with a
Rust panic (exit 101).
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ASAHI = ROOT / 'drivers/gpu/drm/asahi'
PMGR_MISC = ROOT / 'drivers/soc/apple/apple-pmgr-misc.c'

MUTATIONS = (
    'double-stop-tracking',
    'busy-in-submit',
    'drop-order-op-first',
    'drop-order-active-before-put',
    'drop-order-admit-before-busy',
    'no-rollback-on-eagain',
    'start-tracking-before-init',
    'duplicate-extern-in-g14',
    'inline-parks-on-sleep-gate',
    'pmgr-guard-attached-after-run-job',
    'no-dpm-prepare-pause',
    'pause-in-pm-notifier',
    'pmgr-gpu-sleep-in-prepare',
    'admit-outside-sleep-gate',
    'op-guard-in-submit',
    'no-queued-job-in-submit',
    'no-hib-drain-queued',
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


def inspect_structure(
    pmgr_misc_src, sleep_pd_src, pmgr_src, g14_src, driver_src, gpu_src, queue_src
):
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
        and 'register_pm_notifier' not in sleep_pd_src
        and 'PM_SUSPEND_PREPARE' not in sleep_pd_src
        and 'asahi_sleep_pm_notify' not in pmgr_src
    )
    g14_shares_pmgr = (
        'apple_pmgr_gpu_' not in g14_src and 'use crate::pmgr::{' in g14_src
    )

    pmgr_prep = extract_item(
        pmgr_misc_src, 'static int __maybe_unused apple_pmgr_misc_prepare('
    )
    pmgr_susp = extract_item(
        pmgr_misc_src, 'static int __maybe_unused apple_pmgr_misc_suspend('
    )
    pmgr_res = extract_item(
        pmgr_misc_src, 'static int __maybe_unused apple_pmgr_misc_resume('
    )
    pmgr_confirm = extract_item(
        pmgr_misc_src, 'static int apple_pmgr_gpu_confirm_rails('
    )
    pmgr_ops = extract_item(
        pmgr_misc_src, 'static const struct dev_pm_ops apple_pmgr_misc_pm_ops = {'
    )
    pmgr_dpm_order_ok = (
        'apple_pmgr_gpu_sleep_set(NULL, false);' in pmgr_prep
        and 'apple_pmgr_gpu_sleep_set(NULL, true);' not in pmgr_prep
        and 'misc->gpu_sleeping = true;' in pmgr_susp
        and 'apple_pmgr_gpu_sleep_set(NULL, true);' in pmgr_susp
        and 'misc->gpu_sleeping = false;' in pmgr_res
        and 'apple_pmgr_gpu_sleep_set(NULL, false);' in pmgr_res
        and 'if (misc->gpu_sleeping)' in pmgr_confirm
        and 'SET_SYSTEM_SLEEP_PM_OPS(apple_pmgr_misc_suspend,' in pmgr_ops
        and 'apple_pmgr_misc_resume)' in pmgr_ops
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
    prep_hib_check = sleep_prep.find('bindings::pm_suspend_in_progress()')
    prep_pause = sleep_prep.find('gpu.sleep_pause(drain_queued)')
    prep_not_deep = sleep_prep.find('if !deep {')
    prep_rollback = sleep_prep.find('gpu.sleep_unpause()')
    comp_unpause = sleep_comp.find('gpu.sleep_unpause()')
    unbind_unpause = unbind_fn.find('gpu.sleep_unpause();')
    unbind_track = unbind_fn.find('tracking.stop();')
    drop_unpause = drop_impl.find('gpu.sleep_unpause();')
    drop_track = drop_impl.find('tracking.stop();')
    driver_wiring_ok = (
        pmgr_dpm_order_ok
        and prep_hib_check >= 0 and prep_pause >= 0 and prep_not_deep >= 0
        and prep_rollback >= 0
        and prep_hib_check < prep_pause < prep_not_deep < prep_rollback
        and comp_unpause >= 0
        and unbind_unpause >= 0 and unbind_track >= 0
        and unbind_unpause < unbind_track
        and drop_unpause >= 0 and drop_track >= 0
        and drop_unpause < drop_track
    )

    qj_struct = extract_item(queue_src, 'pub(crate) struct QueueJob {')
    admit_field = qj_struct.find('sleep_admit:')
    fence_field = qj_struct.find('fence:')
    op_field = qj_struct.find('op_guard:')
    queued_field = qj_struct.find('_queued_job:')
    queue_job_field_order_ok = (
        admit_field >= 0 and fence_field >= 0 and op_field >= 0 and queued_field >= 0
        and admit_field < fence_field < op_field < queued_field
    )

    pub_guard_struct = extract_item(gpu_src, 'pub(crate) struct PublishedPmgrGuard {')
    pg_busy = pub_guard_struct.find('_pmgr_busy:')
    pg_admit = pub_guard_struct.find('_sleep_admit:')
    pub_guard_order_ok = pg_busy >= 0 and pg_admit >= 0 and pg_busy < pg_admit

    q_submit = extract_item(queue_src, "    fn submit<'drm>(")
    q_submit_code = '\n'.join(
        line.split('//', 1)[0] for line in q_submit.splitlines()
    )
    submit_skips_busy = (
        'let queued_job = gpu.track_queued_job()?;' in q_submit_code
        and 'sleep_admit: None,' in q_submit_code
        and 'op_guard: None,' in q_submit_code
        and '_queued_job: queued_job,' in q_submit_code
        and 'acquire_pmgr_busy' not in q_submit_code
        and 'start_op(' not in q_submit_code
        and 'gpu.try_admit_for_sleep()' in q_submit_code
    )

    q_prepare = extract_item(queue_src, '    fn prepare(job: &mut Self) -> Option<Fence> {')
    inline_bypass_pos = q_prepare.find('if job.inline_result != 0')
    admit_pos = q_prepare.find('gpu.try_admit_for_sleep()')
    vtx_pos = q_prepare.find('job.sj_vtx.as_ref()')
    prepare_ok = (
        inline_bypass_pos >= 0 and vtx_pos >= 0 and admit_pos >= 0
        and inline_bypass_pos < vtx_pos < admit_pos
    )

    q_run = extract_item(
        queue_src, '    fn run(job: &mut Self) -> Result<Option<dma_fence::Fence>> {'
    )
    busy_pos = q_run.find('gpu.acquire_pmgr_busy()?')
    op_pos = q_run.find('gpu.start_op()?')
    sub_pos = q_run.find('wqjob.submit()?')
    attach_pos = q_run.find('job.fence.attach_pmgr_guard(guard);')
    run_job_pos = q_run.find('gpu.run_job(a)')
    jf_complete = extract_item(queue_src, '    fn command_complete(self: &FenceObject<Self>) {')
    rel_pos = jf_complete.find('self.release_pmgr_guard();')
    sig_pos = jf_complete.find('self.signal();')
    jf_drop = extract_item(queue_src, 'impl Drop for JobFence::ver {')
    queue_run_ok = (
        prepare_ok
        and busy_pos >= 0 and op_pos >= 0 and sub_pos >= 0
        and attach_pos >= 0 and run_job_pos >= 0
        and busy_pos < op_pos < sub_pos < attach_pos < run_job_pos
        and rel_pos >= 0 and sig_pos >= 0 and rel_pos < sig_pos
        and 'self.release_pmgr_guard();' in jf_drop
    )

    gpu_impl = extract_item(gpu_src, 'impl Gpu for GpuManager::ver {')
    sleep_pause_gpu = extract_item(gpu_impl, '    fn sleep_pause(&self, drain_queued: bool) -> Result {')
    sleep_prep_gpu = extract_item(
        gpu_impl, '    fn sleep_prepare(&self, asc_ctl: *mut u8) -> Result {'
    )
    sleep_seal_gpu = extract_item(gpu_impl, '    fn sleep_seal(&self) -> Result {')
    sleep_susp_gpu = extract_item(
        gpu_impl, '    fn sleep_suspend(&self, asc_cpu_control: *mut core::ffi::c_void) -> Result {'
    )
    hib_quiesce_gpu = extract_item(
        gpu_src, '    fn hib_quiesce(&self, save_tables: bool) -> Result {'
    )
    admit_fn = extract_item(gpu_src, '    pub(crate) fn try_admit_for_sleep(')
    admit_lock = admit_fn.find('self.sleep_gate.lock()')
    admit_inc = admit_fn.find('self.sleep_admitted_jobs.fetch_add(1, Ordering::AcqRel)')
    gpu_sleep_drain_ok = (
        admit_lock >= 0 and admit_inc >= 0 and admit_lock < admit_inc
        and 'if drain_queued {' in sleep_pause_gpu
        and 'hib_quiesce_is_idle(' in sleep_pause_gpu
        and 'sleep_admitted_jobs.load(Ordering::Acquire) == 0' in sleep_pause_gpu
        and 'pmgr_active_jobs.load(Ordering::Acquire) == 0' in sleep_pause_gpu
        and 'self.pending_ops() == 0' in sleep_pause_gpu
        and 'sleep_admitted_jobs.load(Ordering::Acquire) == 0' in sleep_prep_gpu
        and 'pmgr_active_jobs.load(Ordering::Acquire) == 0' in sleep_prep_gpu
        and 'sleep_admitted_jobs.load(Ordering::Acquire)' in sleep_seal_gpu
        and 'pmgr_active_jobs.load(Ordering::Acquire)' in sleep_seal_gpu
        and 'sleep_admitted_jobs.load(Ordering::Acquire)' in sleep_susp_gpu
        and 'pmgr_active_jobs.load(Ordering::Acquire)' in sleep_susp_gpu
        and 'self.queued_jobs()' in hib_quiesce_gpu
        and 'self.pmgr_active_jobs.load(Ordering::Acquire)' in hib_quiesce_gpu
        and 'self.sleep_admitted_jobs.load(Ordering::Acquire)' in hib_quiesce_gpu
    )

    return {
        'PMGR_CFG_OK': pmgr_cfg_ok,
        'G14_SHARES_PMGR': g14_shares_pmgr,
        'PROBE_ORDER_OK': probe_order_ok,
        'DRIVER_WIRING_OK': driver_wiring_ok,
        'QUEUE_JOB_FIELD_ORDER_OK': queue_job_field_order_ok,
        'PUB_GUARD_ORDER_OK': pub_guard_order_ok,
        'SUBMIT_SKIPS_BUSY': submit_skips_busy,
        'QUEUE_RUN_OK': queue_run_ok,
        'GPU_SLEEP_DRAIN_OK': gpu_sleep_drain_ok,
    }


def build_harness(mutation=None):
    pmgr_misc_src = PMGR_MISC.read_text()
    sleep_pd_src = (ASAHI / 'sleep_pd.c').read_text()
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
        old = 'sleep_admit: None,'
        assert old in queue_src
        queue_src = queue_src.replace(
            old, 'sleep_admit: Some(gpu.acquire_pmgr_busy()?),', 1
        )
    elif mutation == 'drop-order-op-first':
        old_admit = '    sleep_admit: Option<gpu::SleepAdmitGuard>,'
        old_op = '    op_guard: Option<gpu::OpGuard>,'
        assert old_admit in queue_src and old_op in queue_src
        queue_src = queue_src.replace(old_op, '', 1)
        queue_src = queue_src.replace(old_admit, old_op + '\n' + old_admit, 1)
    elif mutation == 'drop-order-active-before-put':
        old = '        core::mem::drop(self.busy.take());\n        self.mgr.end_pmgr_busy();'
        assert old in gpu_src
        gpu_src = gpu_src.replace(
            old,
            '        self.mgr.end_pmgr_busy();\n        core::mem::drop(self.busy.take());',
            1,
        )
    elif mutation == 'drop-order-admit-before-busy':
        old = (
            '    _pmgr_busy: PmgrBusyGuard,\n'
            '    _sleep_admit: Option<SleepAdmitGuard>,'
        )
        assert old in gpu_src
        gpu_src = gpu_src.replace(
            old,
            '    _sleep_admit: Option<SleepAdmitGuard>,\n'
            '    _pmgr_busy: PmgrBusyGuard,',
            1,
        )
    elif mutation == 'no-rollback-on-eagain':
        old = (
            '            Err(err) => {\n'
            '                self.end_pmgr_busy();\n'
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
    elif mutation == 'inline-parks-on-sleep-gate':
        old = '        if job.inline_result != 0 {\n            return None;\n        }'
        assert old in queue_src
        queue_src = queue_src.replace(old, '', 1)
    elif mutation == 'pmgr-guard-attached-after-run-job':
        attach_snip = (
            '            if let Some(guard) = published_guard {\n'
            '                job.fence.attach_pmgr_guard(guard);\n'
            '            }\n'
        )
        after_snip = '            core::mem::drop(frag_job);\n'
        assert attach_snip in queue_src and after_snip in queue_src
        queue_src = queue_src.replace(attach_snip, '', 1)
        queue_src = queue_src.replace(after_snip, after_snip + attach_snip, 1)
    elif mutation == 'no-dpm-prepare-pause':
        old = '        if let Err(err) = gpu.sleep_pause(drain_queued) {'
        assert old in driver_src
        driver_src = driver_src.replace(old, '        if false {', 1)
    elif mutation == 'pause-in-pm-notifier':
        sleep_pd_src += '\n/* PM_SUSPEND_PREPARE register_pm_notifier(&n->nb) */\n'
    elif mutation == 'pmgr-gpu-sleep-in-prepare':
        old = '\t\t\tapple_pmgr_gpu_sleep_set(NULL, false);'
        assert old in pmgr_misc_src
        pmgr_misc_src = pmgr_misc_src.replace(
            old, '\t\t\tapple_pmgr_gpu_sleep_set(NULL, true);', 1
        )
    elif mutation == 'admit-outside-sleep-gate':
        old = '        self.sleep_admitted_jobs.fetch_add(1, Ordering::AcqRel);'
        assert old in gpu_src
        gpu_src = gpu_src.replace(old, '', 1)
    elif mutation == 'op-guard-in-submit':
        old = 'op_guard: None,'
        assert old in queue_src
        queue_src = queue_src.replace(old, 'op_guard: Some(gpu.start_op()?),', 1)
    elif mutation == 'no-queued-job-in-submit':
        old = '        let queued_job = gpu.track_queued_job()?;'
        assert old in queue_src
        queue_src = queue_src.replace(old, '', 1)
    elif mutation == 'no-hib-drain-queued':
        old = '        let drain_queued = !unsafe { bindings::pm_suspend_in_progress() };'
        assert old in driver_src
        driver_src = driver_src.replace(old, '        let drain_queued = false;', 1)

    flags = inspect_structure(pmgr_misc_src, sleep_pd_src, pmgr_src, g14_src, driver_src, gpu_src, queue_src)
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
    queued_guard_struct = extract_item(gpu_src, 'pub(crate) struct QueuedJobGuard {')
    queued_guard_drop = extract_item(gpu_src, 'impl Drop for QueuedJobGuard {')
    admit_guard_struct = extract_item(gpu_src, 'pub(crate) struct SleepAdmitGuard {')
    admit_guard_drop = extract_item(gpu_src, 'impl Drop for SleepAdmitGuard {')
    pub_guard_struct = extract_item(gpu_src, 'pub(crate) struct PublishedPmgrGuard {')
    pub_guard_impl = extract_item(gpu_src, 'impl PublishedPmgrGuard {')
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
    report_fn = extract_item(gpu_src, '    fn report_clpc_activity(&self) {')
    end_busy_fn = extract_item(gpu_src, '    fn end_pmgr_busy(&self) {').replace(
        '{\n', '{\n        record("end_pmgr_busy");\n', 1
    )
    admit_fn = (
        extract_item(gpu_src, '    pub(crate) fn try_admit_for_sleep(')
        .replace('GpuManager::ver', 'FakeGpuManager')
        .replace('dma_fence::Fence::from_fence(fence)', 'fence.clone()')
        .replace('dma_fence::Fence', 'FakeFence')
        .replace('self.sleep_gate.lock()', 'self.sleep_gate.lock().unwrap()')
    )

    return f'''
use std::sync::atomic::{{AtomicBool, AtomicI32, AtomicPtr, AtomicU32, Ordering}};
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

#[derive(Clone, Debug)]
struct FakeFence(Arc<AtomicBool>);
impl FakeFence {{
    fn new() -> Self {{
        Self(Arc::new(AtomicBool::new(false)))
    }}
    fn signal(&self) {{
        self.0.store(true, Ordering::Release);
    }}
    fn is_signalled(&self) -> bool {{
        self.0.load(Ordering::Acquire)
    }}
}}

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
    fn end_queued_job(&self);
    fn end_pmgr_busy(&self);
    fn end_sleep_admit(&self);
}}

struct OpGuard(Arc<dyn GpuManagerPriv>);
impl Drop for OpGuard {{
    fn drop(&mut self) {{
        self.0.end_op();
    }}
}}

{queued_guard_struct}
{queued_guard_drop}
{pmgr_busy_guard_struct}
{pmgr_busy_guard_drop}
{admit_guard_struct}
{admit_guard_drop}
{pub_guard_struct}
{pub_guard_impl}

struct SleepGateState {{
    paused: bool,
    fence: Option<FakeFence>,
}}

/// The CLPC's GPU handle (`ClpcCap` in pmgr.rs), recording the last reported activity.
/// `before_idle` runs once ahead of an idle report, as a job starting on another CPU would.
struct ClpcCap {{
    active: AtomicBool,
    before_idle: Mutex<Option<Box<dyn FnOnce()>>>,
}}
impl ClpcCap {{
    fn set_active(&self, active: bool) {{
        if !active {{
            let hook = self.before_idle.lock().unwrap().take();
            if let Some(hook) = hook {{
                hook();
            }}
        }}
        self.active.store(active, Ordering::SeqCst);
    }}
}}

struct FakeGpuManager {{
    clpc: Option<ClpcCap>,
    cooling: Option<ClpcCap>,
    crashed: AtomicBool,
    queued_jobs: AtomicU32,
    pmgr_active_jobs: AtomicU32,
    sleep_admitted_jobs: AtomicU32,
    pending_ops: AtomicU32,
    sleep_gate: Mutex<SleepGateState>,
}}

impl FakeGpuManager {{
    fn new() -> Arc<Self> {{
        Arc::new(Self {{
            clpc: Some(ClpcCap {{ active: AtomicBool::new(false), before_idle: Mutex::new(None) }}),
            cooling: Some(ClpcCap {{ active: AtomicBool::new(false), before_idle: Mutex::new(None) }}),
            crashed: AtomicBool::new(false),
            queued_jobs: AtomicU32::new(0),
            pmgr_active_jobs: AtomicU32::new(0),
            sleep_admitted_jobs: AtomicU32::new(0),
            pending_ops: AtomicU32::new(0),
            sleep_gate: Mutex::new(SleepGateState {{
                paused: false,
                fence: None,
            }}),
        }})
    }}

    fn is_crashed(&self) -> bool {{
        self.crashed.load(Ordering::Relaxed)
    }}

    fn track_queued_job(self: &Arc<Self>) -> Result<QueuedJobGuard> {{
        if self.is_crashed() {{
            return Err(ENODEV);
        }}
        self.queued_jobs.fetch_add(1, Ordering::AcqRel);
        record("track_queued_job");
        Ok(QueuedJobGuard {{ mgr: self.clone() }})
    }}

    fn start_op(self: &Arc<Self>) -> Result<OpGuard> {{
        if self.is_crashed() {{
            return Err(ENODEV);
        }}
        self.pending_ops.fetch_add(1, Ordering::AcqRel);
        record("start_op");
        Ok(OpGuard(self.clone()))
    }}

    fn pause_gate(&self) -> FakeFence {{
        let f = FakeFence::new();
        let mut gate = self.sleep_gate.lock().unwrap();
        gate.paused = true;
        gate.fence = Some(f.clone());
        f
    }}

    fn unpause_gate(&self) {{
        let f = {{
            let mut gate = self.sleep_gate.lock().unwrap();
            gate.paused = false;
            gate.fence.take()
        }};
        if let Some(f) = f {{
            f.signal();
        }}
    }}

    fn is_sleep_drained(&self) -> bool {{
        self.sleep_admitted_jobs.load(Ordering::Acquire) == 0
            && self.pmgr_active_jobs.load(Ordering::Acquire) == 0
    }}

{admit_fn}
{acquire_fn}
{report_fn}
    fn clpc_active(&self) -> bool {{
        self.clpc.as_ref().unwrap().active.load(Ordering::SeqCst)
    }}
    fn cooling_active(&self) -> bool {{
        self.cooling.as_ref().unwrap().active.load(Ordering::SeqCst)
    }}
}}

fn test_clpc_activity_follows_active_jobs() {{
    reset_pmgr();
    let mgr = FakeGpuManager::new();
    let first = mgr.acquire_pmgr_busy().unwrap();
    let second = mgr.acquire_pmgr_busy().unwrap();
    drop(first);
    assert!(mgr.clpc_active(), "a job is still on the GPU");
    assert!(mgr.cooling_active(), "cooling must still see the GPU active");
    drop(second);
    assert!(!mgr.clpc_active());
    assert!(!mgr.cooling_active());
    PMGR_NEXT_ERR.store(ENODEV.0, Ordering::SeqCst);
    assert!(mgr.acquire_pmgr_busy().is_err());
    assert!(!mgr.clpc_active(), "a failed start must not leave the GPU reported busy");
    assert!(!mgr.cooling_active(), "a failed start must not leave cooling reported busy");
    // A job that starts between the last one's end and its idle report stays reported.
    let started = Arc::new(Mutex::new(None));
    let (other, slot) = (mgr.clone(), started.clone());
    *mgr.clpc.as_ref().unwrap().before_idle.lock().unwrap() = Some(Box::new(move || {{
        *slot.lock().unwrap() = Some(other.acquire_pmgr_busy().unwrap());
    }}));
    drop(mgr.acquire_pmgr_busy().unwrap());
    assert!(mgr.clpc_active(), "a stale idle report hid a running job");
    let held = started.lock().unwrap().take();
    drop(held);
    assert!(!mgr.clpc_active());
}}

impl GpuManagerPriv for FakeGpuManager {{
    fn end_op(&self) {{
        let prev = self.pending_ops.fetch_sub(1, Ordering::Release);
        assert!(prev > 0, "pending_ops underflow");
        record("end_op");
    }}

    fn end_queued_job(&self) {{
        let prev = self.queued_jobs.fetch_sub(1, Ordering::Release);
        assert!(prev > 0, "queued_jobs underflow");
        record("end_queued_job");
    }}

{end_busy_fn}

    fn end_sleep_admit(&self) {{
        let prev = self.sleep_admitted_jobs.fetch_sub(1, Ordering::Release);
        assert!(prev > 0, "sleep_admitted_jobs underflow");
        record("end_sleep_admit");
    }}
}}

struct FakeJobFence {{
    pmgr_guard: AtomicPtr<PublishedPmgrGuard>,
}}

impl FakeJobFence {{
    fn new() -> Arc<Self> {{
        Arc::new(Self {{
            pmgr_guard: AtomicPtr::new(core::ptr::null_mut()),
        }})
    }}

    fn attach(&self, guard: Box<PublishedPmgrGuard>) {{
        let prev = self
            .pmgr_guard
            .swap(Box::into_raw(guard), Ordering::AcqRel);
        if !prev.is_null() {{
            drop(unsafe {{ Box::from_raw(prev) }});
        }}
    }}

    fn release(&self) {{
        let ptr = self
            .pmgr_guard
            .swap(core::ptr::null_mut(), Ordering::AcqRel);
        if !ptr.is_null() {{
            drop(unsafe {{ Box::from_raw(ptr) }});
        }}
    }}
}}

impl Drop for FakeJobFence {{
    fn drop(&mut self) {{
        self.release();
    }}
}}

struct SimulatedQueueJob {{
    inline_result: i32,
    sleep_admit: Option<SleepAdmitGuard>,
    fence: Arc<FakeJobFence>,
    _op_guard: Option<OpGuard>,
    _queued_job: QueuedJobGuard,
}}

fn test_structural_invariants() {{
    assert!(PMGR_CFG_OK, "pmgr.rs must gate C symbols on reachable CONFIG_APPLE_PMGR_MISC and avoid pre-freeze PM notifier");
    assert!(G14_SHARES_PMGR, "g14_v27_2.rs must share crate::pmgr without duplicate extern C");
    assert!(
        PROBE_ORDER_OK,
        "GpuTracking::start() must follow gpu.init()? and precede DRM register"
    );
    assert!(
        DRIVER_WIRING_OK,
        "driver.rs must pause in dpm_prepare with error rollback, unpause in dpm_complete/unbind/Drop, and apple-pmgr-misc must gate gpu_sleeping in .suspend/.resume"
    );
    assert!(QUEUE_JOB_FIELD_ORDER_OK, "QueueJob must declare sleep_admit before op_guard");
    assert!(PUB_GUARD_ORDER_OK, "PublishedPmgrGuard must drop _pmgr_busy before _sleep_admit");
    assert!(SUBMIT_SKIPS_BUSY, "Queue::submit must not acquire PMGR busy while waiting on in_sync");
    assert!(
        QUEUE_RUN_OK,
        "QueueJob must bypass prepare gate on inline_result != 0, attach PublishedPmgrGuard before run_job, and release before fence signal"
    );
    assert!(
        GPU_SLEEP_DRAIN_OK,
        "gpu.rs must serialize sleep admission under sleep_gate and drain both sleep_admitted_jobs and pmgr_active_jobs"
    );
}}

fn test_tracking_probe_and_unbind() {{
    reset_pmgr();

    let probe_before_init = || -> Result<GpuTracking> {{ Err(ENODEV) }};
    assert_eq!(probe_before_init().err(), Some(ENODEV));
    assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 0);

    let probe_after_init = || -> Result<GpuTracking> {{
        let _tracking = GpuTracking::start();
        assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 1);
        Err(ENOMEM)
    }};
    assert_eq!(probe_after_init().err(), Some(ENOMEM));
    assert_eq!(PMGR_TRACKED.load(Ordering::SeqCst), 0);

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

    // Job waiting on in_sync is tracked by queued_jobs (for hibernation quiesce)
    // but holds no op_guard, PMGR busy, or sleep admission yet (op_guard is
    // deferred out of Queue::submit() into QueueJob::run()).
    let mut job = SimulatedQueueJob {{
        inline_result: 0,
        sleep_admit: None,
        fence: FakeJobFence::new(),
        _op_guard: None,
        _queued_job: gpu.track_queued_job().unwrap(),
    }};
    assert_eq!(gpu.queued_jobs.load(Ordering::SeqCst), 1);
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pending_ops.load(Ordering::SeqCst), 0);

    // prepare() admits atomically; run() acquires pmgr_busy and op_guard, transferring PMGR to JobFence.
    job.sleep_admit = Some(gpu.try_admit_for_sleep().unwrap());
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 1);
    let busy1 = gpu.acquire_pmgr_busy().unwrap();
    job._op_guard = Some(gpu.start_op().unwrap());
    assert_eq!(gpu.pending_ops.load(Ordering::SeqCst), 1);
    job.fence.attach(Box::new(PublishedPmgrGuard::new(
        busy1,
        job.sleep_admit.take(),
    )));
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 1);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 1);
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 1);

    // Overlapping second job bumps 1 -> 2.
    let admit2 = gpu.try_admit_for_sleep().unwrap();
    let busy2 = gpu.acquire_pmgr_busy().unwrap();
    let fence2 = FakeJobFence::new();
    fence2.attach(Box::new(PublishedPmgrGuard::new(busy2, Some(admit2))));
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 2);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 2);
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 2);

    fence2.release();
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 1);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 1);
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 1);

    // Normal completion: command_complete releases pmgr_guard before fence signal -> QueueJob drop.
    EVENTS.lock().unwrap().clear();
    job.fence.release();
    drop(job);
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pending_ops.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.queued_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(
        *EVENTS.lock().unwrap(),
        vec!["busy_put", "end_pmgr_busy", "end_sleep_admit", "end_op", "end_queued_job"],
        "busy_put must happen-before end_pmgr_busy, end_sleep_admit, end_op, and end_queued_job"
    );
}}

fn test_sleep_gate_admission_and_inline_bypass() {{
    reset_pmgr();
    let gpu = FakeGpuManager::new();

    // Job A wins try_admit_for_sleep() before sleep_pause() closes the gate.
    let admit_a = gpu.try_admit_for_sleep().unwrap();
    let gate_fence = gpu.pause_gate();
    assert!(!gate_fence.is_signalled());

    // Sleep drain MUST NOT report drained while Job A is between prepare() and run()!
    assert!(!gpu.is_sleep_drained());

    // Job B arrives after sleep_pause() closed the gate -> parked behind SleepGateFence.
    let parked = gpu.try_admit_for_sleep().err().expect("Job B must park behind sleep gate");
    assert!(!parked.is_signalled());

    // Already-inline-submitted Job A (inline_result == 1) bypasses SleepGateFence in prepare()
    // and retires cleanly so sleep drain completes.
    let inline_job = SimulatedQueueJob {{
        inline_result: 1,
        sleep_admit: None,
        fence: FakeJobFence::new(),
        _op_guard: Some(gpu.start_op().unwrap()),
        _queued_job: gpu.track_queued_job().unwrap(),
    }};
    let busy_a = gpu.acquire_pmgr_busy().unwrap();
    inline_job.fence.attach(Box::new(PublishedPmgrGuard::new(busy_a, Some(admit_a))));
    assert!(inline_job.inline_result != 0);
    inline_job.fence.release();
    drop(inline_job);

    // Now drain succeeds with zero active/admitted jobs while Job B remains parked.
    assert!(gpu.is_sleep_drained());
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
    assert!(!parked.is_signalled());

    // PM_POST_SUSPEND unpauses and signals SleepGateFence -> Job B can now be admitted.
    gpu.unpause_gate();
    assert!(parked.is_signalled());
    let admit_b = gpu.try_admit_for_sleep().unwrap();
    drop(admit_b);
    assert!(gpu.is_sleep_drained());
}}

fn test_postpub_doorbell_error_retains_pmgr_until_fence_release() {{
    reset_pmgr();
    let gpu = FakeGpuManager::new();

    let mut job = SimulatedQueueJob {{
        inline_result: 0,
        sleep_admit: Some(gpu.try_admit_for_sleep().unwrap()),
        fence: FakeJobFence::new(),
        _op_guard: Some(gpu.start_op().unwrap()),
        _queued_job: gpu.track_queued_job().unwrap(),
    }};
    let busy = gpu.acquire_pmgr_busy().unwrap();
    // WorkQueue holds a strong reference to JobFence once commands are published.
    let wq_pending_fence = job.fence.clone();
    job.fence.attach(Box::new(PublishedPmgrGuard::new(busy, job.sleep_admit.take())));

    // Doorbell fails after publication -> drm_sched immediately drops QueueJob.
    drop(job);
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 1, "PMGR busy must stay held while published WQ entry holds fence");
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 1);
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 1);
    assert!(!gpu.is_sleep_drained());

    // Firmware completion or GPU recovery drains WorkQueue::pending -> drops last JobFence ref.
    EVENTS.lock().unwrap().clear();
    drop(wq_pending_fence);
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 0);
    assert!(gpu.is_sleep_drained());
    assert_eq!(
        *EVENTS.lock().unwrap(),
        vec!["busy_put", "end_pmgr_busy", "end_sleep_admit"],
        "post-publication fence drop must release PMGR busy before sleep_admit"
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
        inline_result: 0,
        sleep_admit: Some(gpu.try_admit_for_sleep().unwrap()),
        fence: FakeJobFence::new(),
        _op_guard: None,
        _queued_job: gpu.track_queued_job().unwrap(),
    }};

    let run_with_submit_err = |job: &mut SimulatedQueueJob| -> Result {{
        let pmgr_busy = gpu.acquire_pmgr_busy()?;
        assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 1);
        assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 1);
        let _ = (&pmgr_busy, &job.fence);
        Err(ENOMEM)
    }};

    assert_eq!(run_with_submit_err(&mut job), Err(ENOMEM));
    job.sleep_admit = None;
    assert_eq!(PMGR_BUSY.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.pmgr_active_jobs.load(Ordering::SeqCst), 0);
    assert_eq!(gpu.sleep_admitted_jobs.load(Ordering::SeqCst), 0);
}}

fn main() {{
    test_structural_invariants();
    test_tracking_probe_and_unbind();
    test_busy_refcount_and_drop_order();
    test_clpc_activity_follows_active_jobs();
    test_sleep_gate_admission_and_inline_bypass();
    test_postpub_doorbell_error_retains_pmgr_until_fence_release();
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
