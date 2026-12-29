#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Fail every step of drm/aurora's GPU firmware restart after a hibernation, actual bodies.

The harness compiles from drivers/gpu/drm/aurora/fw/ the restart itself (hib_cold_restore_sksm(),
hib_cold_start_sksm(), hib_halt_sksm()) with start_sksm_asc(), start_sksm_eps() and halt_asc_cpu(),
and runs them on a model of the two firmware processors. Every call that can fail fails once, each
in a run of its own, with one and with two processors, and with a mailbox that starts the
processor and without one.

What it shows:
- whichever step fails, the restart reports the error, no processor is left running and none still
  has its receive path open;
- the secondary is stopped before the primary;
- without a failure every processor runs, and none is stopped.

Not shown: kernel or GPU execution, or that the hardware obeys the stop.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

FW = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/aurora/fw'
BODIES = (
    ('sleep.rs', 'fn hib_cold_restore_sksm(&self)'),
    ('sleep.rs', 'fn hib_halt_sksm('),
    ('sleep.rs', 'fn hib_cold_start_sksm('),
    ('boot.rs', 'pub(super) fn start_sksm_asc('),
    ('boot.rs', 'pub(super) fn start_sksm_eps('),
    ('recovery.rs', 'pub(super) fn halt_asc_cpu(&self)'),
)
MUTATIONS = {
    'no-halt': ('if started.is_err() { self.hib_halt_sksm(pri, sec); }', ''),
    'secondary-runs-on': ('let _ = shim::mbox_stop_cpu(self.mbox_sec);', ''),
    'primary-runs-on': ('if !shim::mbox_stop_cpu(self.mbox_pri) { self.halt_asc_cpu(); }', ''),
    'no-register-halt': ('if !shim::mbox_stop_cpu(self.mbox_pri) { self.halt_asc_cpu(); }',
                         'let _ = shim::mbox_stop_cpu(self.mbox_pri);'),
    'receive-left-open': ('unsafe { bindings::apple_rtkit_set_recv_enabled(pri, false) };', ''),
    'halt-always': ('if started.is_err() { self.hib_halt_sksm(pri, sec); }',
                    'self.hib_halt_sksm(pri, sec);'),
}


def item(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PRELUDE = r'''
#![allow(dead_code, unused_unsafe, unexpected_cfgs, unused_macros, clippy::all)]
use std::cell::RefCell;
use std::sync::atomic::{AtomicPtr, AtomicU64, AtomicU8, Ordering};
type Error = i32;
type Result<T = (), E = Error> = std::result::Result<T, E>;
const ENODEV: Error = -19;
const EIO: Error = -5;
fn to_result(rc: i32) -> Result { if rc == 0 { Ok(()) } else { Err(rc) } }
macro_rules! dev_info { ($($t:tt)*) => { { let _ = ($($t)*); } } }

#[derive(Default)]
struct Hw {
    /// The step that fails, and how many came so far.
    fail_at: usize,
    steps: Vec<&'static str>,
    running: [bool; 2],
    receiving: [bool; 2],
    stops: Vec<usize>,
}
thread_local! { static HW: RefCell<Hw> = Default::default(); }
fn hw<T>(f: impl FnOnce(&mut Hw) -> T) -> T { HW.with(|h| f(&mut h.borrow_mut())) }
/// One call that can fail.
fn step(name: &'static str) -> i32 {
    hw(|h| {
        h.steps.push(name);
        if h.steps.len() - 1 == h.fail_at { EIO } else { 0 }
    })
}

/// The mailbox and the RTKit session of processor `0`: 0 is the primary, 1 the secondary.
pub struct AppleMbox(usize);
#[allow(non_camel_case_types)]
mod bindings {
    use super::*;
    pub struct apple_rtkit(pub usize);
    pub unsafe fn apple_rtkit_set_recv_enabled(r: *mut apple_rtkit, on: bool) {
        hw(|h| h.receiving[unsafe { (*r).0 }] = on)
    }
    pub unsafe fn apple_rtkit_boot(_: *mut apple_rtkit) -> i32 { step("boot") }
    pub unsafe fn apple_rtkit_wake(_: *mut apple_rtkit) -> i32 { step("wake") }
    pub unsafe fn apple_rtkit_start_ep(_: *mut apple_rtkit, _: u8) -> i32 { step("start endpoint") }
}
mod shim {
    use super::*;
    pub fn mbox_start_cpu(m: *mut AppleMbox) -> Result {
        to_result(step("start CPU"))?;
        hw(|h| h.running[unsafe { (*m).0 }] = true);
        Ok(())
    }
    pub fn mbox_stop_cpu(m: *mut AppleMbox) -> bool {
        if m.is_null() { return false; }
        hw(|h| {
            let cpu = unsafe { (*m).0 };
            if h.running[cpu] { h.stops.push(cpu); }
            h.running[cpu] = false;
        });
        true
    }
    pub fn mbox_forget_cpu(_: *mut AppleMbox) {}
    pub fn rtkit_reinit_cold(_: *mut bindings::apple_rtkit) -> Result { to_result(step("reinit")) }
    pub fn dsb_sy() {}
    pub fn timer_ns() -> u64 { 0 }
    pub fn flush_inval_range(_: *mut u8, _: usize) {}
}
mod regs {
    pub const ASC_CPU_CONTROL: usize = 0x44;
    pub const ASC_CPU_STATUS: usize = 0x48;
    pub const ASC_CPU_RUN: u32 = 1 << 4;
    pub const ASC_CPU_STATUS_DOWN: u32 = 1;
    pub const SGX_G17_GATING_CTRL: usize = 0;
    pub const EP_CRASHLOG: u8 = 1;
    pub const EP_FIRMWARE: u8 = 0x20;
    pub const EP_DOORBELL: u8 = 0x21;
    pub const RTKIT_MSG_POWER_ON_DONE: u64 = 1;
    pub fn rtkit_msg_log_buffer(_: u64, _: u64) -> u64 { 0 }
}
mod sleep { pub enum HibState { Running } }
unsafe fn rtkit_send(_: *mut bindings::apple_rtkit, _: u8, _: u64) -> Result { to_result(step("send")) }
fn load_ptr<T>(p: &AtomicPtr<T>) -> *mut T { p.load(Ordering::Acquire) }
fn fsleep(_: Delta) {}
struct Delta;
impl Delta { fn from_micros(_: i64) -> Delta { Delta } }

const CHIP_F_DUAL_ASC: u32 = 1;
const CHIP_F_SKSM_AWAIT_ACK: u32 = 2;
struct ChipSpec { flags: u32 }
impl ChipSpec { fn has_flag(&self, f: u32) -> bool { self.flags & f != 0 } }
#[derive(PartialEq)]
enum SksmGatingClear { PostAsc }
fn sksm_gating_clear_stage(_: &ChipSpec) -> SksmGatingClear { SksmGatingClear::PostAsc }

struct IoRegion { base: *mut u8, size: u64 }
impl IoRegion {
    fn read32(&self, off: usize) -> u32 { unsafe { self.base.add(off).cast::<u32>().read_volatile() } }
    fn write32(&self, off: usize, v: u32) { unsafe { self.base.add(off).cast::<u32>().write_volatile(v) } }
}
struct Uat;
impl Uat {
    fn cold_restore_prepare(&self) -> Result { to_result(step("prepare")) }
    fn cold_restore_reattach(&self) -> Result<([u64; 3], u64, usize)> {
        to_result(step("reattach")).map(|()| ([0; 3], 0, 0))
    }
    fn sync_and_mirror(&self) {}
    fn cold_restore_user_ttbat(&self) -> Result<usize> { to_result(step("user tables")).map(|()| 0) }
}
struct Lock(RefCell<u64>);
impl Lock { fn lock(&self) -> std::cell::RefMut<'_, u64> { self.0.borrow_mut() } }
#[repr(C)]
struct FwRingState { consumer: u32, completion: u32 }
struct Rtk { ptr: *mut bindings::apple_rtkit }
struct Firmware {
    spec: &'static ChipSpec,
    pri: *mut bindings::apple_rtkit,
    rtk_sec: AtomicPtr<bindings::apple_rtkit>,
    mbox_pri: *mut AppleMbox,
    mbox_sec: *mut AppleMbox,
    uat: Uat,
    _asc: IoRegion,
    asc_base: *mut u8,
    asc_size: u64,
    sgx_base: *mut u8,
    sgx_size: u64,
    j813_last_fragment: Lock,
    cold_hib_epoch: AtomicU64,
    sleep_epoch: AtomicU64,
    hib_state: AtomicU8,
    ring: *mut FwRingState,
}
impl Firmware {
    fn hib_cold_inplace_supported(&self) -> bool { true }
    fn is_healthy(&self) -> bool { true }
    fn stopped(&self) -> bool { false }
    fn acquire_rtk_pri(&self) -> Option<Rtk> { Some(Rtk { ptr: self.pri }) }
    fn sksm_preboot_hw_setup(&self) -> Result { to_result(step("hardware setup")) }
    fn sksm_postboot_hw_setup(&self) {}
    fn sgx_rmw32(&self, _: usize, _: u32, _: u32, _: bool) {}
    fn unpause_sleep(&self) {}
    fn stage_a_resume_workers(&self) {}
    fn dev(&self) -> Option<()> { None }
    fn reinit_sksm_initdata(&self) -> Result<(u64, u64, *mut FwRingState, *mut FwRingState)> {
        to_result(step("init data")).map(|()| (0, 0, self.ring, self.ring))
    }
    fn send_sksm_initdata(&self, _: *mut bindings::apple_rtkit, _: u64, _: bool) -> Result {
        to_result(step("send init data"))
    }
    fn poll_boot(&self, _: u32, _: u32, done: impl Fn() -> bool) -> Result {
        assert!(done());
        to_result(step("poll"))
    }
}
'''

MAIN = r'''
fn run(dual: bool, mailbox: bool, fail_at: usize) -> (Result, Hw) {
    let mut asc = vec![0u32; 0x20];
    asc[regs::ASC_CPU_STATUS / 4] = regs::ASC_CPU_STATUS_DOWN;
    let base = asc.as_mut_ptr().cast::<u8>();
    let (mut rtk, mut mbox) = ([bindings::apple_rtkit(0), bindings::apple_rtkit(1)], [AppleMbox(0), AppleMbox(1)]);
    let mut ring = FwRingState { consumer: 1u32.to_le(), completion: 1u32.to_le() };
    let null = std::ptr::null_mut::<u8>();
    hw(|h| *h = Hw { fail_at, ..Default::default() });
    let fw = Firmware {
        spec: if dual { &ChipSpec { flags: CHIP_F_DUAL_ASC } } else { &ChipSpec { flags: 0 } },
        pri: &mut rtk[0],
        rtk_sec: AtomicPtr::new(if dual { &mut rtk[1] } else { null.cast() }),
        mbox_pri: if mailbox { &mut mbox[0] } else { null.cast() },
        mbox_sec: if dual { &mut mbox[1] } else { null.cast() },
        uat: Uat,
        _asc: IoRegion { base, size: 0x80 },
        asc_base: base,
        asc_size: 0x80,
        sgx_base: null,
        sgx_size: 0,
        j813_last_fragment: Lock(RefCell::new(1)),
        cold_hib_epoch: AtomicU64::new(0),
        sleep_epoch: AtomicU64::new(0),
        hib_state: AtomicU8::new(0),
        ring: &mut ring,
    };
    let ret = fw.hib_cold_restore_sksm();
    let mut hw = HW.with(|h| h.take());
    if !mailbox { hw.running[0] = fw._asc.read32(regs::ASC_CPU_CONTROL) & regs::ASC_CPU_RUN != 0; }
    (ret, hw)
}

fn main() {
    for (dual, mailbox) in [(true, true), (true, false), (false, true), (false, false)] {
        let (ret, good) = run(dual, mailbox, usize::MAX);
        assert_eq!(ret, Ok(()));
        assert_eq!(good.running, [true, dual], "a processor does not run after a good restart");
        assert_eq!(good.receiving, [true, dual]);
        assert!(good.stops.is_empty(), "a good restart stopped a processor");
        assert!(good.steps.len() > 10, "steps {:?}", good.steps);
        for fail_at in 0..good.steps.len() {
            let (ret, hw) = run(dual, mailbox, fail_at);
            let name = good.steps[fail_at];
            assert_eq!(hw.steps.len(), fail_at + 1, "went on after {name} failed");
            assert_eq!(ret, Err(EIO), "{name} (step {fail_at}) failed unreported");
            assert_eq!(hw.running, [false; 2], "left running after {name} (step {fail_at}) failed");
            assert_eq!(hw.receiving, [false; 2], "receives after {name} (step {fail_at}) failed");
            assert!(hw.stops.is_sorted_by(|a, b| a > b), "stopped in the order {:?}", hw.stops);
        }
        println!("PASS {} failing steps, {} processor(s), {}", good.steps.len(), 1 + usize::from(dual),
                 if mailbox { "mailbox" } else { "registers" });
    }
}
'''


def build(mutation):
    bodies = [item((FW / name).read_text(), signature) for name, signature in BODIES]
    code = '\n'.join(bodies).replace('pub(super) ', '')
    if mutation:
        old, new = MUTATIONS[mutation]
        if code.count(old) != 1:
            raise SystemExit(f'mutation {mutation}: target found {code.count(old)} times')
        code = code.replace(old, new)
    return '\n'.join([PRELUDE, 'impl Firmware {', code, '}', MAIN])


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=MUTATIONS)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        out = args.out or Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        (out / 'halt.rs').write_text(build(args.mutation))
        subprocess.run(['rustc', '--edition=2021', '-O', '-C', 'debug-assertions=on',
                        '-o', out / 'halt', out / 'halt.rs'], check=True)
        raise SystemExit(subprocess.run([out / 'halt']).returncode)


if __name__ == '__main__':
    main()
