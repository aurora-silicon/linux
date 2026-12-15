// SPDX-License-Identifier: GPL-2.0-only
//! Host fixture for the production sleep_complete, sleep_dark_finish and sleep_up methods.
#![allow(dead_code, unused_variables)]

use std::cell::{Cell, RefCell};
use std::rc::Rc;
use std::sync::{
    atomic::{AtomicBool, AtomicU64, Ordering},
    Arc,
};

type Result<T = ()> = std::result::Result<T, i32>;
type Log = Rc<RefCell<Vec<&'static str>>>;
macro_rules! dev_info {
    ($($arg:tt)*) => {};
}
macro_rules! dev_warn {
    ($($arg:tt)*) => {};
}
macro_rules! dev_err {
    ($($arg:tt)*) => {};
}

thread_local! {
    static REAL: Cell<bool> = const { Cell::new(false) };
    static DARK: Cell<bool> = const { Cell::new(false) };
    static SRAM_LOG: RefCell<Option<Log>> = const { RefCell::new(None) };
}
mod bindings {
    pub unsafe fn pm_resume_via_firmware() -> bool {
        super::REAL.with(|v| v.get())
    }
    pub unsafe fn pm_dark_wake() -> bool {
        super::DARK.with(|v| v.get())
    }
}
unsafe fn asahi_g16_sram_restore() -> i32 {
    SRAM_LOG.with(|log| log.borrow().as_ref().unwrap().borrow_mut().push("sram"));
    0
}
fn now_ns() -> u64 {
    0
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum SleepStop {
    Prepare,
    Commit,
}
struct Config {
    sleep_stop: SleepStop,
    sleep_quiet_stop: bool,
    sleep_sram: Option<()>,
}
struct Events(Log);
impl Events {
    fn invalidate_statistics(&self) {
        self.0.borrow_mut().push("statistics");
    }
}
struct Firmware {
    events: Events,
    restart_error: i32,
}
impl Firmware {
    fn sleep_restart(&mut self, held: bool) -> Result {
        self.events
            .0
            .borrow_mut()
            .push(if held { "restart-held" } else { "restart" });
        if self.restart_error == 0 {
            Ok(())
        } else {
            Err(self.restart_error)
        }
    }
}
struct State(RefCell<Option<Box<Firmware>>>);
impl State {
    fn lock(&self) -> std::cell::RefMut<'_, Option<Box<Firmware>>> {
        self.0.borrow_mut()
    }
}
struct Feed(Log);
impl Feed {
    fn resume(&self) {
        self.0.borrow_mut().push("feed");
    }
}
struct Shared {
    state: State,
    sleeping: AtomicBool,
    crashed: AtomicBool,
    sleep_dark_held: AtomicBool,
    sleep_epoch: AtomicU64,
    stopped: Cell<Option<bool>>,
    error: Cell<i32>,
    feed: Feed,
    log: Log,
    dev: (),
}
impl Shared {
    fn sleep_commit_finish(&self) -> Option<bool> {
        self.log.borrow_mut().push("finish");
        self.stopped.take()
    }
    fn sleep_hold(&self) -> bool {
        self.log.borrow_mut().push("hold");
        true
    }
    fn raise_domain(&self) -> Result {
        self.log.borrow_mut().push("raise");
        Ok(())
    }
    fn pmp_request(&self, enable: bool) {
        assert!(enable);
        self.log.borrow_mut().push("pmp");
    }
    fn poll_now(&self) {
        self.log.borrow_mut().push("poll");
    }
    fn fail_stop(&self, error: i32) {
        self.error.set(error);
        self.crashed.store(true, Ordering::Release);
        self.log.borrow_mut().push("fail-stop");
    }
}
struct Gpu {
    cfg: Config,
    shared: Arc<Shared>,
}
fn gpu(stop: SleepStop, sram: bool, stopped: Option<bool>) -> Gpu {
    REAL.with(|v| v.set(false));
    DARK.with(|v| v.set(false));
    let log: Log = Rc::default();
    SRAM_LOG.with(|v| *v.borrow_mut() = Some(log.clone()));
    Gpu {
        cfg: Config {
            sleep_stop: stop,
            sleep_quiet_stop: false,
            sleep_sram: sram.then_some(()),
        },
        shared: Arc::new(Shared {
            state: State(RefCell::new(Some(Box::new(Firmware {
                events: Events(log.clone()),
                restart_error: 0,
            })))),
            sleeping: AtomicBool::new(true),
            crashed: AtomicBool::new(false),
            sleep_dark_held: AtomicBool::new(false),
            sleep_epoch: AtomicU64::new(0),
            stopped: Cell::new(stopped),
            error: Cell::new(0),
            feed: Feed(log.clone()),
            log,
            dev: (),
        }),
    }
}
fn assert_running(gpu: &Gpu) {
    assert!(!gpu.shared.sleeping.load(Ordering::Acquire));
    assert!(!gpu.shared.crashed.load(Ordering::Acquire));
    assert_eq!(gpu.shared.error.get(), 0);
}
const RESTART: &[&str] = &[
    "finish",
    "raise",
    "pmp",
    "sram",
    "restart-held",
    "statistics",
    "feed",
    "poll",
];

#[test]
fn refused_prepare_restores_before_reopening_and_keeps_session() {
    let gpu = gpu(SleepStop::Prepare, true, Some(true));
    let session = &**gpu.shared.state.lock().as_ref().unwrap() as *const Firmware;
    gpu.sleep_complete();
    assert_eq!(&*gpu.shared.log.borrow(), RESTART);
    assert_running(&gpu);
    assert_eq!(gpu.shared.sleep_epoch.load(Ordering::Acquire), 1);
    assert_eq!(
        &**gpu.shared.state.lock().as_ref().unwrap() as *const Firmware,
        session
    );
    // A duplicate completion must not restore or restart twice.
    gpu.sleep_complete();
    assert_eq!(&*gpu.shared.log.borrow(), RESTART);
}

#[test]
fn real_prepare_wake_still_restores() {
    let gpu = gpu(SleepStop::Prepare, true, Some(true));
    REAL.with(|v| v.set(true));
    gpu.sleep_complete();
    assert_eq!(&*gpu.shared.log.borrow(), RESTART);
    assert_running(&gpu);
}

#[test]
fn refused_before_commit_does_not_restart_or_restore() {
    // G15C has a deferred stop with SRAM saved before the commit.
    let gpu = gpu(SleepStop::Commit, true, Some(false));
    gpu.sleep_complete();
    assert_eq!(
        &*gpu.shared.log.borrow(),
        &["finish", "pmp", "feed", "poll"]
    );
    assert_running(&gpu);
    assert_eq!(gpu.shared.sleep_epoch.load(Ordering::Acquire), 0);
}

#[test]
fn refused_after_commit_keeps_existing_hold() {
    let gpu = gpu(SleepStop::Commit, false, Some(true));
    gpu.sleep_complete();
    assert_eq!(&*gpu.shared.log.borrow(), &["finish", "hold"]);
    assert!(gpu.shared.sleeping.load(Ordering::Acquire));
}

#[test]
fn real_commit_wake_restarts_without_sram_or_receive_hold() {
    let gpu = gpu(SleepStop::Commit, false, Some(true));
    REAL.with(|v| v.set(true));
    gpu.sleep_complete();
    assert_eq!(
        &*gpu.shared.log.borrow(),
        &[
            "finish",
            "raise",
            "pmp",
            "restart",
            "statistics",
            "feed",
            "poll"
        ]
    );
    assert_running(&gpu);
}

#[test]
fn dark_wake_parks_then_refused_reentry_restarts_once() {
    let gpu = gpu(SleepStop::Prepare, true, Some(true));
    REAL.with(|v| v.set(true));
    DARK.with(|v| v.set(true));
    gpu.sleep_complete();
    assert_eq!(&*gpu.shared.log.borrow(), &["finish"]);
    assert!(gpu.shared.sleep_dark_held.load(Ordering::Acquire));
    assert!(gpu.shared.sleeping.load(Ordering::Acquire));
    REAL.with(|v| v.set(false));
    DARK.with(|v| v.set(false));
    gpu.shared.log.borrow_mut().clear();
    gpu.sleep_complete();
    assert_eq!(&*gpu.shared.log.borrow(), RESTART);
    assert_running(&gpu);
    assert!(!gpu.shared.sleep_dark_held.load(Ordering::Acquire));
}

#[test]
fn dark_reentry_before_prepare_uses_post_suspend_cleanup() {
    let gpu = gpu(SleepStop::Prepare, true, None);
    gpu.shared.sleep_dark_held.store(true, Ordering::Release);
    DARK.with(|v| v.set(true));
    gpu.sleep_dark_finish();
    assert!(gpu.shared.log.borrow().is_empty());
    DARK.with(|v| v.set(false));
    gpu.sleep_dark_finish();
    assert_eq!(&*gpu.shared.log.borrow(), &RESTART[1..]);
    assert_running(&gpu);
    gpu.sleep_dark_finish();
    assert_eq!(&*gpu.shared.log.borrow(), &RESTART[1..]);
}

#[test]
fn failed_restart_still_loses_device_and_does_not_resume_workers() {
    let gpu = gpu(SleepStop::Prepare, true, Some(true));
    gpu.shared.state.lock().as_mut().unwrap().restart_error = -5;
    gpu.sleep_complete();
    assert_eq!(
        &*gpu.shared.log.borrow(),
        &[
            "finish",
            "raise",
            "pmp",
            "sram",
            "restart-held",
            "fail-stop"
        ]
    );
    assert!(gpu.shared.crashed.load(Ordering::Acquire));
    assert_eq!(gpu.shared.error.get(), -5);
}
