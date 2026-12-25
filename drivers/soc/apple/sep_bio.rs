// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! Touch ID (`/dev/sep-bio` and `/dev/sep-bio-rearm`) chardev C trampolines
//! and shared biometric session, capture, and restore state types.

use kernel::{prelude::*, sync::atomic::Relaxed, time};

use crate::{bio, keybag, registration, Secret, SepData};

// When an attach-time sensor bring-up falls short, one more round runs this
// long after Touch ID was activated. A round that cannot run yet, because the
// boot-time bring-up is still going or the system is going to sleep, is put
// off by the same delay, at most this many times.
pub(crate) const LATE_ATTACH_DELAY_MS: time::Msecs = 10_000;
pub(crate) const LATE_ATTACH_DEFERS: u32 = 3;

// The step in which a pause between bring-up attempts checks whether the
// result is still wanted.
pub(crate) const BRINGUP_PAUSE_STEP_MS: u32 = 100;

pub(crate) const SBIO_TIMEOUT_MS: time::Msecs = 5000;

// How long going to sleep waits for an ended capture to stop: one enclave
// request in flight, plus the capture loop's interrupt-wait backstop.
pub(crate) const SLEEP_DRAIN_MS: u32 = 6000;
static_assert!(SLEEP_DRAIN_MS as u64 > SBIO_TIMEOUT_MS as u64);

// How long an open or a capture start waits for the last enrol or verify work
// item to stop once its operation has ended. It is stopped in the same way,
// so it gets the same bound as a capture draining before sleep.
pub(crate) const WORKER_EXIT_WAIT_MS: time::Msecs = SLEEP_DRAIN_MS;

// How long a /dev/sep-bio open or capture start waits for a touch-gated
// /dev/sep-key call to give the sensor up: the call's capture ends the same
// way as one ended for sleep, so it gets the same bound.
pub(crate) const BIO_PREEMPT_WAIT_MS: u32 = SLEEP_DRAIN_MS;
pub(crate) const BIO_PREEMPT_POLL_MS: u32 = 10;

pub(crate) const BRINGUP_FRESH: u32 = registration::FRESH;
pub(crate) const BRINGUP_IDENTIFIED: u32 = registration::IDENTIFIED;
pub(crate) const BRINGUP_ESTABLISHED: u32 = registration::ESTABLISHED;

pub(crate) const ENROL_STATUS_SENSOR: u32 = 1;
pub(crate) const ENROL_STATUS_ENCLAVE: u32 = 2;
pub(crate) const ENROL_STATUS_TOO_MANY: u32 = 3;
pub(crate) const ENROL_STATUS_TIMEOUT: u32 = 4;

pub(crate) const PRIVATE_TYPE_CATACOMB_MASTER: u8 = 0xF2;
pub(crate) const PRIVATE_TYPE_CATACOMB_OWNER: u8 = 0xF3;
pub(crate) const PRIVATE_TYPE_CATACOMB_USER: u8 = 0xF4;
pub(crate) const PRIVATE_TYPE_LOCKOUT: u8 = 0xF5;
// 0xF1 is the identity index's type; a colliding type silently mis-restores
static_assert!(PRIVATE_TYPE_CATACOMB_MASTER != 0xF1);
static_assert!(PRIVATE_TYPE_CATACOMB_OWNER != PRIVATE_TYPE_CATACOMB_MASTER);
static_assert!(PRIVATE_TYPE_CATACOMB_USER != PRIVATE_TYPE_CATACOMB_OWNER);
static_assert!(PRIVATE_TYPE_CATACOMB_USER != PRIVATE_TYPE_CATACOMB_MASTER);
static_assert!(PRIVATE_TYPE_LOCKOUT != PRIVATE_TYPE_CATACOMB_USER);
static_assert!(PRIVATE_TYPE_LOCKOUT != PRIVATE_TYPE_CATACOMB_OWNER);
static_assert!(PRIVATE_TYPE_LOCKOUT != PRIVATE_TYPE_CATACOMB_MASTER);

pub(crate) const ENROL_STATUS_UNFILED: u32 = 6;
static_assert!(ENROL_STATUS_UNFILED != ENROL_STATUS_RETRY);
static_assert!(ENROL_STATUS_UNFILED != ENROL_STATUS_ENCLAVE);
static_assert!(ENROL_STATUS_UNFILED != ENROL_STATUS_SENSOR);
static_assert!(ENROL_STATUS_UNFILED != ENROL_STATUS_TIMEOUT);
static_assert!(ENROL_STATUS_UNFILED != ENROL_STATUS_TOO_MANY);

pub(crate) const ENROL_STATUS_RETRY: u32 = 5;
static_assert!(bio::ENROL_POLL_RETRY == ENROL_STATUS_RETRY);
// 7 is SEP_BIO_STATUS_REJECTED in libfprint's aurora driver.
// The enclave stopped matching after too many failed attempts. Only a
// password authentication, through /dev/sep-bio-rearm, makes it match again.
pub(crate) const ENROL_STATUS_LOCKOUT: u32 = 8;
static_assert!(ENROL_STATUS_LOCKOUT != ENROL_STATUS_UNFILED);
static_assert!(ENROL_STATUS_LOCKOUT != ENROL_STATUS_RETRY);
static_assert!(ENROL_STATUS_LOCKOUT != ENROL_STATUS_ENCLAVE);
static_assert!(ENROL_STATUS_RETRY != ENROL_STATUS_TIMEOUT);
static_assert!(ENROL_STATUS_RETRY != ENROL_STATUS_ENCLAVE);
static_assert!(ENROL_STATUS_RETRY != ENROL_STATUS_SENSOR);

// Captures per enrolment, including retries for partial contact and bad
// frames. One J414s has needed up to 22. bio::ENROL_STAGES is derived from
// this, so the stages cannot run out before the budget does.
pub(crate) const ENROL_MAX_CAPTURES: u32 = 36;

// Capture blocks on the sensor's data-ready interrupt. This is the longest a
// single wait blocks before status is read again, which bounds a missed edge;
// the interrupt wakes it as soon as the sensor has something.
pub(crate) const ENROL_IRQ_WAIT_MS: u32 = 250;

pub(crate) const ENROL_CAPTURE_TIMEOUT_MS: u32 = 60_000;

// How long the next capture waits for the last touch's finger to be lifted
// before it arms anyway: as long as a capture waits for a finger.
pub(crate) const LIFT_WAIT_MS: u32 = ENROL_CAPTURE_TIMEOUT_MS;

// The longest one wait of that blocks on the interrupt, which wakes it at the
// lift; this bounds a missed edge (macOS arms within 2 ms of the lift).
pub(crate) const LIFT_IRQ_WAIT_MS: u32 = 20;

pub(crate) const PATCH_POLL_MS: u32 = 20;
pub(crate) const PATCH_POLL_ATTEMPTS: u32 = 250;

pub(crate) const CALIBRATION_FIRMWARE: &CStr = c"apple/mesa_calibration.bin";
/// The signed root-key container on boards whose sensor node names only the
/// calibration (J700).
pub(crate) const ROOT_KEY_FIRMWARE: &CStr = c"apple/msrk-j700.bin";

pub(crate) const SBIO_PROBE_USER_ID: i32 = 1000;
static_assert!(SBIO_PROBE_USER_ID >= crate::sks::SKS_DESIGNATE_USER_MIN);
static_assert!(SBIO_PROBE_USER_ID == bio::ENROL_USER_ID);
static_assert!(SBIO_PROBE_USER_ID > 0);

/// A Unix user's own biometric user: the designation of its key bag
/// (`userbag::bag_designation`) and the uid whose catacomb file it uses.
/// A Touch ID match for one of that bag's keys runs in this user's domain,
/// as macOS matches against the logged-in user's catacomb: a match against
/// another user's templates does not satisfy the key.
///
/// `gen` is the bag's lock generation when the subject was taken
/// (`userbag::LoadedBags`): a lock or logout since then changes it, and a
/// match for a subject whose bag has moved on is not reported.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct BioSubject {
    pub(crate) user: i32,
    pub(crate) uid: u32,
    pub(crate) gen: u64,
}

/// Routes Touch ID to a bag user while a touch-gated call or an enrolment
/// runs, under `catacomb_writer`; the configured user again when it ends, on
/// every path.
pub(crate) struct SubjectScope<'a>(&'a SepData);

impl<'a> SubjectScope<'a> {
    pub(crate) fn new(sep: &'a SepData, subject: BioSubject) -> Self {
        *sep.bio_subject.lock() = Some(subject);
        SubjectScope(sep)
    }
}

impl Drop for SubjectScope<'_> {
    fn drop(&mut self) {
        *self.0.bio_subject.lock() = None;
    }
}

pub(crate) enum SbioOutcome {
    Ok(KVec<u8>),
    // status 0x01
    PrerequisiteMissing,
    // status 0x16; NOT "malformed" — that mapping is another service's status space
    Status16,
    Other,
}

pub(crate) struct PatchLoaded(pub(crate) ());

pub(crate) struct ParametersApplied(pub(crate) ());

pub(crate) struct EnrolMaterial {
    pub(crate) special: crate::sks::SpecialHandle,
    pub(crate) secret: Secret,
    pub(crate) snapshot_identity: Option<keybag::SnapshotIdentity>,
}

pub(crate) struct ImageContext<'a> {
    pub(crate) sep: &'a SepData,
}

impl Drop for ImageContext<'_> {
    fn drop(&mut self) {
        let op = crate::sbio::sbio_image_cleanup();
        let _ = self.sep.sbio_call(&op);
    }
}

pub(crate) struct OpenEnrolment<'a> {
    pub(crate) sep: &'a SepData,
    pub(crate) armed: bool,
}

impl OpenEnrolment<'_> {
    pub(crate) fn completed(mut self) {
        self.armed = false;
        self.sep.enrol_open.store(false, Relaxed);
    }
}

impl Drop for OpenEnrolment<'_> {
    fn drop(&mut self) {
        if !self.armed {
            return;
        }
        let _ = self.sep.sbio_call(&crate::sbio::sbio_cancel_operation());
        self.sep.enrol_open.store(false, Relaxed);
    }
}

pub(crate) enum ImageOutcome {
    // `complete` flag from 0xbfe
    Progress {
        stage: u32,
        percent: u32,
        complete: bool,
        has_template: bool,
    },
    // The capture did not count; the guidance says why.
    Retry(bio::Guidance),
    NoFinger,
    Failed(u32),
}

pub(crate) enum CaptureWait {
    Ready(u32),
    Timeout,
    Fault(u8),
    Abandon,
}

#[derive(Clone, Copy)]
pub(crate) enum LoadAnswer {
    StatusZero,
    ColdTransition,
    // status 0x101: SEP re-activated the component from its own xART records
    AlreadyActive,
}

impl LoadAnswer {
    pub(crate) fn describe(self) -> &'static CStr {
        match self {
            LoadAnswer::StatusZero => c"status 0",
            LoadAnswer::ColdTransition => c"the cold-transition status 0x8002",
            LoadAnswer::AlreadyActive => c"the already-active status 0x101",
        }
    }
}

#[derive(Debug)]
pub(crate) enum RestoreOutcome {
    Restored,
    AlreadyActive,
    NoStoredFile,
    Failed,
    // 0x8002 cold-transition; tolerated only for the lockout record, never a catacomb
    EmptyTolerated,
    // A bag user's catacomb answered 0x8002 and the enclave then listed none
    // of its identities: its saved templates did not come back.
    LoadedEmpty,
}

/// # Safety
///
/// Each is called only by `bio_shim.c`, with the `*const SepData` handed to
/// `BioChardev::register`, which stays valid for the whole registered window.
pub(crate) unsafe extern "C" fn bio_open_trampoline(ctx: *mut c_void) -> c_int {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    match this.bio_open() {
        Ok(()) => {
            if this.take_late_attach() {
                // SAFETY: as in `bio_ioctl_trampoline`: `ctx` is the pointer
                // the driver's own `Arc<SepData>` was made from, and that
                // `Arc` outlives every callback.
                let borrow =
                    unsafe { kernel::sync::ArcBorrow::<SepData>::from_raw(ctx.cast::<SepData>()) };
                SepData::queue_late_attach(borrow.into());
            }
            0
        }
        Err(e) => e.to_errno(),
    }
}

/// # Safety
pub(crate) unsafe extern "C" fn bio_release_trampoline(ctx: *mut c_void) {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    this.bio_release();
}

/// # Safety
pub(crate) unsafe extern "C" fn bio_ioctl_trampoline(
    ctx: *mut c_void,
    cmd: c_uint,
    arg: c_ulong,
) -> c_long {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    let handled = match this.bio_ioctl(cmd, arg) {
        Ok(h) => h,
        Err(e) => return e.to_errno() as c_long,
    };

    if handled.start_verify {
        // SAFETY: as for `start_enrol` below: same pointer, same guarantee.
        let borrow = unsafe { kernel::sync::ArcBorrow::<SepData>::from_raw(ctx.cast::<SepData>()) };
        SepData::queue_verify(borrow.into());
    }

    if handled.start_enrol {
        // SAFETY: `ctx` is the pointer the driver's own `Arc<SepData>` was made
        // from and that `Arc` outlives every callback; see the contract on the
        // registration. `ArcBorrow` is what turns that guarantee into an owned
        // reference with the refcount incremented rather than a second owner of
        // the same count.
        let borrow = unsafe { kernel::sync::ArcBorrow::<SepData>::from_raw(ctx.cast::<SepData>()) };
        SepData::queue_enrolment(borrow.into());
    }
    handled.ret as c_long
}

/// # Safety
pub(crate) unsafe extern "C" fn bio_ready_trampoline(ctx: *mut c_void) -> c_int {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    c_int::from(this.bio_ready())
}

// /dev/sep-bio-rearm has no session: any number of root openers, no poll.

/// # Safety
pub(crate) unsafe extern "C" fn rearm_open_trampoline(ctx: *mut c_void) -> c_int {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    if this.shutting_down.load(Relaxed) {
        return ENODEV.to_errno();
    }
    0
}

/// # Safety
pub(crate) unsafe extern "C" fn rearm_release_trampoline(_ctx: *mut c_void) {}

/// # Safety
pub(crate) unsafe extern "C" fn rearm_ioctl_trampoline(
    ctx: *mut c_void,
    cmd: c_uint,
    arg: c_ulong,
) -> c_long {
    // SAFETY: per the contract above.
    let this = unsafe { &*ctx.cast::<SepData>() };
    match this.rearm_ioctl(cmd, arg) {
        Ok(()) => 0,
        Err(e) => e.to_errno() as c_long,
    }
}

/// # Safety
pub(crate) unsafe extern "C" fn rearm_ready_trampoline(_ctx: *mut c_void) -> c_int {
    0
}
