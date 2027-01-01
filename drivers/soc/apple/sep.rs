// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray
//! Driver for the Apple SEP (Secure Enclave Processor): attaches to a running
//! SEP over the AP mailbox, drives Touch ID enrol/verify via `/dev/sep-bio`,
//! and registers a hwrng and a SEP-backed `trusted` key source.
#![recursion_limit = "2048"]

#[cfg(not(CONFIG_OF_DYNAMIC))]
compile_error!("apple_sep requires CONFIG_OF_DYNAMIC: the SEP and DART nodes ship disabled and are enabled with a device-tree changeset");

#[macro_use]
mod ratelimit;
#[cfg(CONFIG_APPLE_SEP_XART_APFS)]
mod apfs_read;
mod attach;
mod attest;
mod bio;
mod capture;
mod catacomb;
mod control;
mod der;
mod diag;
mod dt;
mod fv;
mod handoff;
mod hdcp;
mod hibe;
mod hwrng;
mod identity_create;
mod image;
mod key;
mod key_command;
mod key_context;
mod key_context_state;
mod key_device;
mod key_request;
mod key_result;
mod key_wait;
mod keybag;
mod keybag_identity;
mod os_identity;
mod pm;
mod pnon;
mod pnon_dev;
mod profile;
mod proto;
mod ready;
mod refkey;
mod refkey_seal;
mod registration;
mod rxring;
mod sbio;
mod scrd;
mod sensor;
#[cfg(CONFIG_APPLE_SEP_XART_APFS)]
mod sensor_factory;
mod sep_apfs;
mod sep_attach;
mod sep_bio;
mod sep_bringup;
mod sep_control;
mod sep_hwrng;
mod sep_ool;
mod sep_pm;
mod sep_scrd;
mod sep_work;
mod sep_xarm;
mod shim;
mod shmem;
mod skdl;
mod srep;
mod sks;
mod sse;
mod stac;
mod store;
mod transfer;
mod trusted;
mod userbag;
mod xarm;
mod xars;
#[cfg(CONFIG_APPLE_SEP_XART_APFS)]
mod xart_apfs;
mod xart_guard;
mod xart_store;

#[cfg(not(CONFIG_APPLE_SEP_XART_APFS))]
use sep_apfs::apfs_read_stub as apfs_read;
#[cfg(not(CONFIG_APPLE_SEP_XART_APFS))]
use sep_apfs::sensor_factory_stub as sensor_factory;
pub(crate) use sep_apfs::{copy_record, read_factory_records, FactoryRecords, SensorRecord};
use sep_attach::FirmwareMap;
pub(crate) use sep_bio::{
    bio_ioctl_trampoline, bio_open_trampoline, bio_ready_trampoline, bio_release_trampoline,
    rearm_ioctl_trampoline, rearm_open_trampoline, rearm_ready_trampoline,
    rearm_release_trampoline, BioSubject, CaptureWait, EnrolMaterial, ImageContext, ImageOutcome,
    LoadAnswer, OpenEnrolment, ParametersApplied, PatchLoaded, RestoreOutcome, SbioOutcome,
    SubjectScope, BIO_PREEMPT_POLL_MS, BIO_PREEMPT_WAIT_MS, BRINGUP_ESTABLISHED, BRINGUP_FRESH,
    BRINGUP_IDENTIFIED, BRINGUP_PAUSE_STEP_MS, CALIBRATION_FIRMWARE, ENROL_CAPTURE_TIMEOUT_MS,
    ENROL_IRQ_WAIT_MS, ENROL_MAX_CAPTURES, ENROL_STATUS_ENCLAVE, ENROL_STATUS_LOCKOUT,
    ENROL_STATUS_RETRY, ENROL_STATUS_SENSOR, ENROL_STATUS_TIMEOUT, ENROL_STATUS_TOO_MANY,
    ENROL_STATUS_UNFILED, LATE_ATTACH_DEFERS, LATE_ATTACH_DELAY_MS, LIFT_IRQ_WAIT_MS,
    LIFT_WAIT_MS, PATCH_POLL_ATTEMPTS, PATCH_POLL_MS, PRIVATE_TYPE_CATACOMB_MASTER,
    PRIVATE_TYPE_CATACOMB_OWNER, PRIVATE_TYPE_CATACOMB_USER, PRIVATE_TYPE_LOCKOUT,
    ROOT_KEY_FIRMWARE, SBIO_PROBE_USER_ID, SBIO_TIMEOUT_MS, SLEEP_DRAIN_MS, WORKER_EXIT_WAIT_MS,
};
pub(crate) use sep_ool::{
    lock_until, OolPair, OOL_POISON_OUTBOUND, OOL_WRITE_POLL_ATTEMPTS, OOL_WRITE_POLL_MS,
};
pub(crate) use sep_scrd::{ScrdProbe, SCRD_TIMEOUT_MS};
pub(crate) use sep_work::{
    cancel_arc_delayed_work, cancel_arc_work, publish_slot, ENROL_WORK_ID, LATE_ATTACH_WORK_ID,
    PNON_WORK_ID, SETTLE_WORK_ID, STAC_WORK_ID, VERIFY_WORK_ID,
};
use sep_xarm::XarmState;

use kernel::{
    bindings,
    device,
    dma,
    dma::Device as _,
    driver,
    new_mutex,
    of,
    platform,
    prelude::*,
    soc::apple::mailbox::{
        MailCallback,
        Mailbox,
        Message, //
    },
    sync::{
        aref::ARef,
        atomic::{
            Acquire,
            Atomic,
            Relaxed,
            Release, //
        },
        barrier::{
            dma_mb,
            Read,
            Write, //
        },
        new_condvar,
        Arc,
        CondVar,
        CondVarTimeoutResult,
        Mutex,
        MutexGuard, //
    },
    time,
    types::{
        ForeignOwnable,
        ScopeGuard, //
    },
    workqueue::{
        self,
        impl_has_delayed_work,
        impl_has_work,
        new_delayed_work,
        new_work,
        DelayedWork,
        Work, //
    }, //
};

/// Messages on an endpoint without a handler are logged this many times per
/// boot; diag/unhandled_messages counts them all.
const UNHANDLED_LOG_LIMIT: u32 = 4;
/// Users whose last logged lock state is remembered (a Mac has the system
/// user 501 and one or two Linux users).
pub(crate) const LOCK_STATE_LOG_USERS: usize = 4;

const PHASE_ATTACH: u32 = 0;
const PHASE_EXCHANGE: u32 = 1;
const PHASE_READY: u32 = 2;

const OOL_SIZE_XARM: usize = 0x8000;
const OOL_SIZE_SBIO: usize = 0x4000;
const OOL_SIZE_SCRD: usize = 0x4000;

const SKS_ALLOC: usize = 0x8000;
const SKS_SECRET_LEN: usize = 32;
const SKS_MAX_CAPTURE: usize = 8;
const SKS_TIMEOUT_MS: time::Msecs = 2000;
/// The per-try wait for the 13.5 key store.
const SKS_TIMEOUT_13_MS: time::Msecs = 6000;
const SKS_TIMEOUT_PER_KIB_MS: time::Msecs = 6000;
const SKS_TIMEOUT_MAX_MS: time::Msecs = 30_000;
const SKS_MAX_ABANDONED: usize = 8;

const fn sks_timeout_for(image_len: usize) -> time::Msecs {
    let kib = image_len / 1024;
    let kib = if kib > u16::MAX as usize {
        u16::MAX as time::Msecs
    } else {
        kib as time::Msecs
    };
    let scaled = SKS_TIMEOUT_MS.saturating_add(SKS_TIMEOUT_PER_KIB_MS.saturating_mul(kib));
    if scaled > SKS_TIMEOUT_MAX_MS {
        SKS_TIMEOUT_MAX_MS
    } else {
        scaled
    }
}

static_assert!(sks_timeout_for(64) == SKS_TIMEOUT_MS);
static_assert!(sks_timeout_for(1508) > SKS_TIMEOUT_MS);
static_assert!(sks_timeout_for(usize::MAX) == SKS_TIMEOUT_MAX_MS);

const SKS_MAX_SET_ASIDE: u32 = 16;

const DMA_RING_SIZE: usize = 4 * (1 << 12);

const MAX_ENDPOINTS: usize = 64;

#[derive(Clone, Copy)]
struct Endpoint {
    id: u8,
}

impl Endpoint {
    fn new(id: u8) -> Self {
        Endpoint { id }
    }
}

fn sks_declared_sizes() -> (usize, usize) {
    (0x8000, 0x4000)
}

fn boottime_ms() -> u64 {
    shim::boottime_ns() / 1_000_000
}

struct Hex<'a>(&'a [u8]);

impl kernel::fmt::Display for Hex<'_> {
    fn fmt(&self, f: &mut kernel::fmt::Formatter<'_>) -> kernel::fmt::Result {
        use core::fmt::Write;
        const DIGITS: &[u8; 16] = b"0123456789abcdef";
        for (i, byte) in self.0.iter().enumerate() {
            if i > 0 {
                f.write_char(' ')?;
            }
            f.write_char(DIGITS[(*byte >> 4) as usize] as char)?;
            f.write_char(DIGITS[(*byte & 0x0f) as usize] as char)?;
        }
        Ok(())
    }
}

const SKS_LOCK_STATE_VARIANT: u32 = 1;

#[derive(Clone, Copy)]
enum LockState {
    Unlocked,
}

impl LockState {
    const fn wire(self) -> i32 {
        match self {
            LockState::Unlocked => 0,
        }
    }
}

static_assert!(LockState::Unlocked.wire() == 0);

const SKS_LOCK_STATE_FLAGS: u64 = 0;

const SKS_LOAD_REPLY_LEN: usize = 8;

#[derive(Clone, Copy)]
#[must_use]
struct Healthy(());

struct SksRequest {
    name: &'static CStr,
    msg: Message,
    img: image::RequestImage,
}

struct SksOutcome {
    reply: crate::sks::SksReply,
    response: Secret,
}

pub(crate) struct Secret(pub(crate) KVec<u8>);

impl Secret {
    pub(crate) fn empty() -> Secret {
        Secret(KVec::new())
    }
}

impl core::ops::Deref for Secret {
    type Target = [u8];

    fn deref(&self) -> &[u8] {
        &self.0
    }
}

impl Drop for Secret {
    fn drop(&mut self) {
        image::wipe(&mut self.0);
    }
}

#[derive(Clone, Copy)]
struct Abandoned {
    selector: u8,
    seq: u8,
    label: &'static CStr,
    waited_ms: u64,
}

struct SksProbe {
    active: bool,
    captured: KVec<Message>,
    abandoned: [Option<Abandoned>; SKS_MAX_ABANDONED],
    abandoned_next: usize,
}

impl SksProbe {
    fn new() -> Self {
        SksProbe {
            active: false,
            captured: KVec::new(),
            abandoned: [None; SKS_MAX_ABANDONED],
            abandoned_next: 0,
        }
    }
}

struct EndpointTable {
    eps: KVec<Endpoint>,
}

impl EndpointTable {
    fn new() -> Self {
        EndpointTable { eps: KVec::new() }
    }

    fn slot(&mut self, id: u8) -> Result<usize> {
        if let Some(i) = self.eps.iter().position(|e| e.id == id) {
            return Ok(i);
        }
        if self.eps.len() >= MAX_ENDPOINTS {
            return Err(ENOSPC);
        }
        self.eps.push(Endpoint::new(id), GFP_KERNEL)?;
        Ok(self.eps.len() - 1)
    }
}

struct MachineRefKey {
    blob: KVec<u8>,
    pub_raw: KVec<u8>,
}

#[pin_data]
struct SepData {
    dev: ARef<device::Device>,

    profile: &'static profile::PlatformProfile,

    handoff: Option<handoff::SepHandoff>,

    // Serialises completion, including concurrent sysfs writers and retries.
    #[pin]
    attach_phase: Mutex<attach::Phase>,
    keystore_only: Atomic<bool>,
    // keystore_only=2: /dev/sep-bio-rearm is published in the initrd phase
    // for the password-unlock subset of the per-user key bag requests.
    keystore_user_bags: bool,
    keystore_write_refusals: Atomic<u32>,
    #[pin]
    identity_keybag: Mutex<Option<keybag::StoredKeyBag>>,
    #[pin]
    gl2_attest_refkey: Mutex<Option<KVec<u8>>>,
    gl2_attest_reg: core::sync::atomic::AtomicPtr<c_void>,

    #[pin]
    fw_map: Mutex<Option<FirmwareMap>>,

    #[pin]
    mbox: Mutex<Option<Mailbox<SepData>>>,

    #[pin]
    shmem: Mutex<Option<shmem::ShMem>>,

    #[pin]
    endpoints: Mutex<EndpointTable>,
    #[pin]
    trusted_ready: CondVar,

    #[pin]
    control: Mutex<control::ControlState>,
    #[pin]
    control_wq: CondVar,

    sks_wedged: Atomic<u32>,

    sks_seq: Atomic<u32>,

    // IPC header version negotiated by the 13.5 endpoint init; 1 otherwise.
    sks_header_version: Atomic<u32>,

    // The 13.5 endpoint init (0x4d, set_env) completed.
    sks_initialized: Atomic<bool>,

    // xARM requests that asked for a record to be changed, or that failed.
    xart_touches: Atomic<u32>,

    // u32, not u8: the kernel's Rust atomics have no u8 AtomicType
    phase: Atomic<u32>,

    // A `pm::SleepGate`.
    sleep_gate: Atomic<u32>,

    // The mailbox's receive interrupt is held off for the enclave's sleep.
    sleep_rx_held: Atomic<bool>,
    /// Told at device suspend (no sleep core commit, T6041) rather than staged for the commit.
    sleep_at_suspend: Atomic<bool>,
    /// The enclave didn't answer a sleep request or a wake this boot: no deep sleep until a
    /// reboot, as a commit over a running enclave resets the SoC.
    sleep_unanswered: Atomic<bool>,
    /// A key-store, Touch ID, boot-policy or control request got no answer this boot, so a deep
    /// sleep asks first whether the enclave still answers.
    left_unanswered: Atomic<bool>,
    /// The enclave answered a NOP at bring-up.
    nop_answered: Atomic<bool>,

    #[pin]
    ool_xarm: Mutex<Option<OolPair>>,

    #[pin]
    ool_sbio: Mutex<Option<OolPair>>,

    #[pin]
    dma_ring: Mutex<Option<shmem::ShMem>>,

    // One SBIO request/reply exchange at a time: the endpoint has a single
    // out-of-line buffer and `sbio_rx` tracks a single transfer.
    #[pin]
    sbio_exchange_lock: Mutex<()>,

    #[pin]
    sbio_rx: Mutex<transfer::Reassembly>,

    #[pin]
    sbio_wq: CondVar,

    sbio_ready: Atomic<bool>,

    templates_restored: Atomic<bool>,
    // Provisional cold restore; COMPLETE_INIT must still prove the device view.
    cold_restore_candidate: Atomic<bool>,
    /// Every attach step of the cold restore succeeded, whatever the
    /// configured user's identity count: enough for a match in a bag user's
    /// own domain, whose catacomb is loaded and checked on its own.
    components_restored: Atomic<bool>,
    // The enclave answered the stored master Catacomb with a refusal this
    // boot: the stored enrolment cannot be restored.
    stored_set_refused: Atomic<bool>,

    sensor_calibrated: Atomic<bool>,
    sensor_key_loaded: Atomic<bool>,

    // This Mac's factory sensor records, read at most once per boot and only
    // when a packaged file is missing.
    #[pin]
    factory_records: Mutex<Option<FactoryRecords>>,

    enrol_open: Atomic<bool>,

    // One warning each per boot: an xART write refused because writes are
    // off, and a Touch ID capture refused for the same reason.
    xart_refusal_logged: Atomic<bool>,
    capture_refusal_logged: Atomic<bool>,

    #[pin]
    enrol_material: Mutex<Option<EnrolMaterial>>,

    // The SCRD context whose handle every match carries, so the enclave
    // matches in the authenticated unlock scope of the Linux user. Replaced
    // by each successful SCRD verification of the designated bag (boot and
    // password re-arm); `match_context_generation` numbers them for the log.
    #[pin]
    match_context: Mutex<Option<[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>>,
    // The subject the open match operation was opened for (None for the
    // configured user): a later touch of the prompt reuses it only for the
    // same subject, at the same bag lock generation.
    #[pin]
    match_scope_subject: Mutex<Option<BioSubject>>,
    match_context_generation: Atomic<u32>,

    // Every live cold-match credential: the SCRD contexts that a flags-0
    // verification of the designated bag satisfied (two per boot: before and
    // after the Catacomb restore). Nothing deleted them, so a password re-arm
    // added a new one beside the old ones while the old ones stayed live, and
    // only a restart of the enclave dropped them. A re-arm now retires them
    // all before it sets up the new one, as a restart does.
    #[pin]
    cold_match_contexts: Mutex<KVec<[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>>,

    // Per-user bags the 13.5 key store keeps loaded between import and
    // logout (see `userbag::LoadedBags`).
    #[pin]
    user_bags: Mutex<userbag::LoadedBags>,

    // Touch ID's failed attempts, lockout and after-boot wait of each account
    // that matches in its own domain; `bio_lockout` and `bio_after_boot` are
    // the configured user's.
    #[pin]
    account_gates: Mutex<userbag::AccountGates>,

    // The biometric user a match addresses while a touch-gated call on a
    // user-bag key waits (see `BioSubject`); none means the configured user.
    #[pin]
    bio_subject: Mutex<Option<BioSubject>>,

    // The sensor stayed powered and registered after the last verify, so the
    // next verify captures without a new bring-up, as macOS does. Cleared by
    // anything that powers the sensor off or resets it.
    sensor_kept: Atomic<bool>,

    // The kept sensor reset itself under a verify capture (state 9, it asks
    // for its patch again). The verify reports a retry, ends the prompt's
    // match operation and drops the sensor, so the next try brings it up.
    sensor_reset_in_capture: Atomic<bool>,

    // The last verify capture timed out without a frame: no finger came, so
    // there is no touch to pause and the sensor is still armed and waiting.
    // The verify idles it and waits for STATE_IDLE before the next capture.
    no_frame_in_capture: Atomic<bool>,

    // The enclave announced (SBIO tag 0x03) that a background operation
    // result is ready; it waits for the host to collect it with 0x21.
    bg_ops_ready: Atomic<bool>,

    // A template update was announced and its user/master pair is not yet
    // persisted; matching stays off until it is.
    persistence_owed: Atomic<bool>,

    #[pin]
    enrol_identity_candidates: Mutex<KVec<[u8; bio::UUID_LEN]>>,

    // Boot-time clock when the sensor was paused after a touch whose finger
    // may still be down, or 0. The next capture is armed once the sensor
    // reports the finger lifted, as macOS does, instead of after a fixed pause.
    paused_at_ns: Atomic<u64>,

    // Boot-time clock at the start of the last sensor power cycle, for
    // reporting how far into a bring-up a step failed.
    sensor_power_ns: Atomic<u64>,

    device_view_synced: Atomic<bool>,

    keybag_designated: Atomic<bool>,

    bringup_started: Atomic<bool>,
    touchid_started: Atomic<bool>,
    touchid_failed: Atomic<bool>,

    bringup: Atomic<u32>,
    // The enclave accepted an identification of the sensor since it booted,
    // even if the registration it began then failed.
    sensor_held: Atomic<bool>,
    // The enclave may hold a serial registration whose session never opened;
    // see registration::authenticate.
    serial_unfinished: Atomic<bool>,
    sensor_test_fault_done: Atomic<bool>,

    // Activation left the sensor short of attached; the opener queues the
    // late attach. And how often that has been put off.
    late_attach_wanted: Atomic<bool>,
    late_attach_defers: Atomic<u32>,

    #[pin]
    ool_sks: Mutex<Option<OolPair>>,

    #[pin]
    sks_exchange_lock: Mutex<()>,
    // One SCRD request in flight at a time: the endpoint has one pair of
    // shared buffers and replies are told apart by request type only, so
    // two callers (a touch-gated /dev/sep-key call, the re-arm, a self-test)
    // would overwrite each other's payload or take each other's reply,
    // including a new credential context's handle.
    #[pin]
    scrd_exchange_lock: Mutex<()>,
    #[pin]
    sks_probe: Mutex<SksProbe>,
    #[pin]
    sks_wq: CondVar,

    #[pin]
    ool_scrd: Mutex<Option<OolPair>>,

    // The trusted-accessory endpoint (see `stac`): its buffers, its one
    // exchange, and what discovery said about it.
    #[pin]
    ool_stac: Mutex<Option<OolPair>>,
    #[pin]
    stac_rx: Mutex<stac::Exchange>,
    #[pin]
    stac_wq: CondVar,
    stac_named: Atomic<bool>,
    stac_layout: Atomic<u32>,
    stac_absent_logged: Atomic<bool>,

    // The HDCP endpoint (see `hdcp`): its buffers, the sessions per slot
    // (held for a whole step, so one exchange is in flight), the reply wait,
    // discovery state, and quarantine flag.
    #[pin]
    ool_hdcp: Mutex<Option<OolPair>>,
    #[pin]
    hdcp_state: Mutex<hdcp::State>,
    #[pin]
    hdcp_rx: Mutex<hdcp::Exchange>,
    #[pin]
    hdcp_wq: CondVar,
    hdcp_named: Atomic<bool>,
    hdcp_layout: Atomic<u32>,
    hdcp_quarantined: Atomic<bool>,

    // The boot-policy endpoint (see `pnon`): its buffers, its one
    // exchange, and what discovery said about it.
    #[pin]
    ool_pnon: Mutex<Option<OolPair>>,
    // The hibernation endpoint (see `hibe`): its one page each way, held
    // for the op0/op1 writer. Allocated here, sized from discovery, and
    // registered only when a hibernation image is prepared.
    #[pin]
    ool_hibe: Mutex<Option<OolPair>>,
    #[pin]
    pnon_rx: Mutex<pnon::Exchange>,
    #[pin]
    pnon_wq: CondVar,
    pnon_named: Atomic<bool>,
    pnon_layout: Atomic<u32>,
    pnon_done: Atomic<bool>,
    /// One request at a time on the endpoint (see `pnon::pnon_call`).
    #[pin]
    pnon_serial: Mutex<()>,
    // /dev/sep-pnon (see `pnon_dev`): the registration, whether it is open,
    // whether that file holds a nonce transaction and its owner context.
    #[pin]
    pnon_dev: Mutex<Option<shim::BioChardev>>,
    #[pin]
    attest_dev: Mutex<Option<shim::BioChardev>>,
    pnon_open: Atomic<bool>,
    pnon_txn: Atomic<u32>,
    /// A policy create or re-sign got result 0 in the open transaction.
    pnon_signed: Atomic<bool>,
    #[pin]
    pnon_owner: Mutex<Option<[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>>,
    #[pin]
    hibe_rx: Mutex<hibe::Exchange>,
    #[pin]
    hibe_wq: CondVar,
    /// Set while the system is hibernating (between PM_HIBERNATION_PREPARE
    /// and PM_POST_HIBERNATION): the enclave is told the hibernation
    /// sleep-type, and a hibernation image prepare may be driven on `hibe`.
    hibernating: Atomic<bool>,
    /// Set if a re-boot of the enclave after a hibernation resume did not
    /// finish in time: the enclave is left unused rather than hung.
    sep_unusable: Atomic<bool>,

    // The xART control endpoint (see `xars`): lazily registered buffers,
    // shutdown barrier state, single in-flight exchange and discovery facts.
    #[pin]
    ool_xars: Mutex<Option<OolPair>>,
    #[pin]
    xars_barrier_lock: Mutex<xars::BarrierState>,
    xars_barrier_state: Atomic<u32>,
    #[pin]
    xars_rx: Mutex<xars::Exchange>,
    #[pin]
    xars_wq: CondVar,
    xars_named: Atomic<bool>,
    xars_layout: Atomic<u32>,
    xars_shutdown_writes: Atomic<u32>,

    // What discovery said about the endpoints the driver checks and sends
    // nothing to (see `sse`, `hibe`, `skdl`, `srep`).
    sse_named: Atomic<bool>,
    sse_layout: Atomic<u32>,
    hibe_named: Atomic<bool>,
    hibe_layout: Atomic<u32>,
    skdl_named: Atomic<bool>,
    skdl_layout: Atomic<u32>,
    srep_named: Atomic<bool>,
    srep_layout: Atomic<u32>,
    #[pin]
    scrd_probe: Mutex<ScrdProbe>,
    #[pin]
    scrd_wq: CondVar,

    #[pin]
    bio_session: Mutex<bio::Session>,

    #[pin]
    bio_index: Mutex<bio::IdentityIndex>,

    #[pin]
    bio_dev: Mutex<Option<shim::BioChardev>>,

    // /dev/sep-bio-rearm: reports the Touch ID lockout and clears it after a
    // password authentication.
    #[pin]
    rearm_dev: Mutex<Option<shim::BioChardev>>,

    // /dev/sep-key: P-256 keys created inside the SEP (see `key`).
    #[pin]
    key_dev: Mutex<Option<key_device::Registration>>,
    key_calls: Atomic<u32>,
    key_context_generation: Atomic<u64>,
    #[pin]
    key_contexts: Mutex<KVec<Arc<key_context::Context>>>,
    key_context_queue: workqueue::OwnedQueue,
    key_auth_queue: workqueue::OwnedQueue,
    #[pin]
    key_commands: Mutex<key_command::State>,
    #[pin]
    capture: Mutex<capture::State>,
    key_sensor_waiting: Atomic<bool>,

    // /dev/sep-key: one identity-bag load, operation and unload at a time.
    // The device's ioctls run concurrently (a touch wait must not block
    // SEP_KEY_CANCEL), so this, not the chardev lock, keeps one caller from
    // unloading the bag under another's operation.
    #[pin]
    key_bag_lock: Mutex<()>,

    // /dev/sep-key: the signature a touch-gated SEP_KEY_SIGN is waiting for.
    // Set only for the length of that ioctl; while set, a verify run belongs
    // to it and not to /dev/sep-bio's session.
    #[pin]
    key_touch: Mutex<Option<crate::key::KeyTouch>>,
    key_touch_active: Atomic<bool>,
    /// `SEP_KEY_CANCEL`: ends the touch-gated operation that is waiting.
    key_touch_cancel: Atomic<bool>,
    /// `/dev/sep-bio` opens and capture starts waiting for a touch-gated call
    /// to give the sensor up.
    bio_wants_sensor: Atomic<u32>,
    /// An unconfirmed credential disposal disables private key operations.
    key_context_failed: Atomic<bool>,
    // The enclave status of the last /dev/sep-key signature (self-test).
    last_key_status: Atomic<u32>,

    // The enclave refused to match (MATCH_RESULT answered 0x1) after failed
    // attempts, or the lockout survived a restart. Every verify is refused
    // without a capture until a password authentication re-arms Touch ID.
    bio_lockout: Atomic<bool>,

    // Touch ID waits for the first password since this boot
    // (SEP_BIO_REQUIRE_PASSWORD): every verify is refused without a capture
    // until a password authentication re-arms it. Never recorded.
    bio_after_boot: Atomic<bool>,

    // SEP_BIO_REQUIRE_PASSWORD was called this boot: each account with its
    // own fingerprints then also waits for its own password (`account_gates`).
    bio_after_boot_asked: Atomic<bool>,

    // The refusal of a verify during a lockout has been logged.
    bio_lockout_logged: Atomic<bool>,

    // Failed matches since the last match or re-arm, across prompts.
    bio_nomatch_streak: Atomic<u32>,

    // A password cleared the failed attempts while a capture held the sensor
    // lock; the enclave's own count is cleared at the next authentication.
    enclave_failures_owed: Atomic<bool>,

    // A saved enclave lockout record waits to be handed back (LOAD_LOCKOUT).
    // macOS loads it only after the user's first unlock, the sensor's
    // registration and the full Catacomb restore; sent earlier, the enclave
    // refuses it (0x8002). The first password authentication sends it.
    lockout_import_pending: Atomic<bool>,

    // Opens of the Touch ID device. One open is one prompt: fprintd claims
    // the device for one PAM authentication.
    bio_open_gen: Atomic<u64>,

    // The open whose prompt holds the live match operation and the unlock
    // evaluation in `match_context`, or 0 when none is open.
    match_scope_gen: Atomic<u64>,

    // Touches in that prompt so far.
    match_scope_touches: Atomic<u32>,

    // Failed matches in that prompt so far.
    match_scope_misses: Atomic<u32>,

    // The enclave's most recent biometric lock-state notification: the
    // state in bits 0-15 and the user in bits 16-47, or 0 before the first.
    // `bio_lock_state_seq` counts them, so a waiter can tell a fresh one
    // from a stale one.
    bio_lock_state: Atomic<u64>,
    bio_lock_state_seq: Atomic<u32>,
    // The last state logged for each of the most recent users, in the same
    // layout, so a repeated notification is not logged again. Notifications
    // are handled one at a time, on the receive path.
    bio_lock_logged: [Atomic<u64>; LOCK_STATE_LOG_USERS],

    #[pin]
    store: Mutex<Option<xart_store::Store>>,

    #[pin]
    host_store: Mutex<Option<store::Store>>,

    #[pin]
    xarm: Mutex<XarmState>,

    #[pin]
    rng: Mutex<Option<hwrng::HwRngHandle>>,

    #[pin]
    machine_refkey: Mutex<Option<MachineRefKey>>,

    #[pin]
    fv_volumes: Mutex<KVec<fv::VolumeMap>>,

    #[pin]
    fv_unsettled: Mutex<KVec<fv::Unsettled>>,

    enrol_frames_accepted: Atomic<u32>,

    rng_shutdown: Atomic<bool>,

    rng_failures: Atomic<u64>,

    rng_survey_attempts: Atomic<u32>,

    rx: rxring::RxRing,

    rx_count: Atomic<u64>,
    last_rx_ns: Atomic<u64>,
    settle_start_ns: Atomic<u64>,

    registered: Atomic<bool>,

    shutting_down: Atomic<bool>,
    capture_epoch: Atomic<u64>,

    // The system is going to sleep: no capture may start. Changed under the
    // bio session lock; `sleep_over` is signalled when it clears.
    suspending: Atomic<bool>,

    #[pin]
    sleep_over: CondVar,

    // Enrol and verify work items, and deletions, between `capture_begin`
    // and `capture_end`.
    captures_running: Atomic<u32>,

    // Signalled when an enrol or verify work item has stopped.
    #[pin]
    worker_gone: CondVar,

    // Held by an enrol or verify work item for its whole run and by a
    // deletion while it removes identities and saves the Catacombs, so two
    // Catacomb save sequences never interleave.
    #[pin]
    catacomb_writer: Mutex<()>,

    // An identity has left the enclave but the Catacomb save that makes its
    // deletion durable failed; the next deletion retries the save. Changed
    // only under `catacomb_writer`.
    deletion_unsaved: Atomic<bool>,

    // PREPARE_ENROL selected the empty Linux context during this boot.
    empty_context_prepared: Atomic<bool>,

    #[pin]
    rx_work: Work<SepData>,

    #[pin]
    settle_work: DelayedWork<SepData, SETTLE_WORK_ID>,

    #[pin]
    enrol_work: Work<SepData, ENROL_WORK_ID>,

    #[pin]
    verify_work: Work<SepData, VERIFY_WORK_ID>,

    #[pin]
    late_attach_work: DelayedWork<SepData, LATE_ATTACH_WORK_ID>,

    #[pin]
    stac_work: Work<SepData, STAC_WORK_ID>,

    #[pin]
    pnon_work: Work<SepData, PNON_WORK_ID>,
}

impl_has_work! {
    impl HasWork<Self, 0> for SepData { self.rx_work }
    impl HasWork<Self, ENROL_WORK_ID> for SepData { self.enrol_work }
    impl HasWork<Self, VERIFY_WORK_ID> for SepData { self.verify_work }
    impl HasWork<Self, STAC_WORK_ID> for SepData { self.stac_work }
    impl HasWork<Self, PNON_WORK_ID> for SepData { self.pnon_work }
}

impl_has_delayed_work! {
    impl HasDelayedWork<Self, 1> for SepData { self.settle_work }
    impl HasDelayedWork<Self, LATE_ATTACH_WORK_ID> for SepData { self.late_attach_work }
}

// SAFETY: every field is either internally synchronised (the mutexes, the
// atomics, the lock-free ring) or immutable after construction. The DMA buffer
// is only touched in probe, before the SEP has been told it exists, and at
// unbind, after the mailbox has been stopped.
unsafe impl Send for SepData {}
// SAFETY: see above.
unsafe impl Sync for SepData {}

impl SepData {
    fn new(pdev: &platform::Device<device::Core<'_>>) -> Result<Arc<SepData>> {
        let profile = profile::detect()?;
        let dev: &device::Device<device::Core<'_>> = pdev.as_ref();
        dev_info_ratelimited!(dev, "SEP platform profile: {}\n", profile.name);

        let mut endpoints = EndpointTable::new();
        let handoff = handoff::SepHandoff::load(dev, &mut endpoints).inspect_err(|e| {
            dev_err_ratelimited!(
                dev,
                "invalid SEP handoff ({:?}), refusing to repeat registration\n",
                e
            );
        })?;
        let sks_seq = handoff.as_ref().map_or(0, |h| h.sks_seq);
        let buf = if handoff.is_some() {
            // The table stays in reserved memory. No CPU access is needed.
            None
        } else {
            Some(shmem::build(pdev, profile.shmem_capacity, profile.shmem_first_item)?.buf)
        };
        let pair = |ep, size, declared| {
            if let Some(h) = &handoff {
                if let Some(pair) = h.pair(dev, ep)? {
                    return Ok(pair);
                }
            }
            Self::alloc_ool(dev, ep, size, declared)
        };
        let ool_xarm = pair(xarm::EP_XARM, OOL_SIZE_XARM, (OOL_SIZE_XARM, OOL_SIZE_XARM))?;
        let ool_sbio = Self::alloc_ool(
            dev,
            proto::EP_SBIO,
            OOL_SIZE_SBIO,
            (OOL_SIZE_SBIO, OOL_SIZE_SBIO),
        )?;
        let sks_declared = sks_declared_sizes();
        let ool_sks = pair(proto::EP_SKS, SKS_ALLOC, sks_declared)?;
        let ool_scrd = Self::alloc_ool(
            dev,
            proto::EP_SCRD,
            OOL_SIZE_SCRD,
            (OOL_SIZE_SCRD, OOL_SIZE_SCRD),
        )?;
        let ool_stac = Self::alloc_ool(
            dev,
            stac::EP_STAC,
            stac::OOL_SIZE_STAC,
            (stac::OOL_SIZE_STAC, stac::OOL_SIZE_STAC),
        )?;
        let ool_hdcp = Self::alloc_ool(
            dev,
            hdcp::EP_HDCP,
            hdcp::OOL_SIZE_HDCP,
            (hdcp::OOL_SIZE_HDCP, hdcp::OOL_SIZE_HDCP),
        )?;
        // Sized from the endpoint's layout before it is registered.
        let ool_pnon = Self::alloc_ool(dev, pnon::EP_PNON, pnon::OOL_SIZE_PNON, (0, 0))?;
        // hibe: one enclave page each way; sized from its layout on discovery.
        let ool_hibe = Self::alloc_ool(dev, hibe::EP_HIBE, hibe::HIBE_OOL_INBOUND, (0, 0))?;
        let ool_xars = Self::alloc_ool(
            dev,
            xars::EP_XARS,
            xars::OOL_SIZE_XARS,
            (xars::OOL_SIZE_XARS, xars::OOL_SIZE_XARS),
        )?;
        // SAFETY: a failed probe drops the ring, and `remove()` drops or leaks it.
        let dma_dev = unsafe { shmem::bound_static(dev) };
        let dma_ring = dma::Coherent::<u8>::zeroed_slice(dma_dev, DMA_RING_SIZE, GFP_KERNEL)?;

        let keystore_only = attach::requested();
        let keystore_user_bags = keystore_only && attach::user_bags_requested();
        let xart_start = module_parameters::xart_start_sector.value();
        let xart_guard =
            xart_guard::level(module_parameters::xart_guard.value(), profile.xart_guard);
        // SEP writes are always on. Only the key-store-only initrd phase opens
        // the store read-only, until complete_attach reopens it writable.
        let xart_writes = if keystore_only {
            attach::initrd_xart_writes(keystore_user_bags, xart_guard)
        } else {
            true
        };
        if keystore_user_bags && !xart_writes {
            dev_info_ratelimited!(
                dev,
                "initrd: per-user key bags need xART writes, which the xART guard holds back until the real root (its list lives there); they wait for the real root\n"
            );
        }
        // The qualified 26.6.2 lane uses only the boot-forwarded identity.
        // Check before opening the shared xART store writable.
        if profile::j613_26_6_2() && xart_writes {
            if dt::preboot_uuid().is_none()
                || module_parameters::os_uuid_hi.value() != 0
                || module_parameters::os_uuid_lo.value() != 0
                || xart_guard.is_none()
            {
                dev_err_ratelimited!(dev, "J613 26.6.2 requires a DT identity and xART guard\n");
                return Err(EINVAL);
            }
        }
        let store = match xart_store::Store::open_owner(xart_writes, xart_start) {
            Ok(mut store) => {
                match xart_guard {
                    Some(level) if store.writes_enabled() => store.set_guard(level)?,
                    None if store.writes_enabled() => dev_info_ratelimited!(
                        dev,
                        "xART guard off: the enclave may rewrite any session record\n"
                    ),
                    _ => {}
                }
                let (slots, records, revision, malformed, duplicates, repaired, writable) =
                    store.summary();
                let base = store.base();
                dev_info_ratelimited!(
                    dev,
                    "xART: APFS-resolved .gl extent (base {:#x}); {} slots, {} live records, max revision {}, {} malformed, {} duplicate, {} repaired; writes {}\n",
                    base,
                    slots,
                    records,
                    revision,
                    malformed,
                    duplicates,
                    repaired,
                    if writable { "ENABLED" } else { "disabled" }
                );
                Some(store)
            }
            Err(e) => {
                dev_err_ratelimited!(
                    dev,
                    "xART gigalocker in the iBoot container is unavailable or invalid: {:?}\n",
                    e
                );
                return Err(e);
            }
        };

        let mut host_store = if keystore_only {
            None
        } else {
            match store::Store::open() {
                Ok(store) => Some(store),
                Err(e) => {
                    if profile::j613_26_6_2() {
                        dev_err_ratelimited!(
                            dev,
                            "J613 26.6.2 host-state store unavailable: {:?}\n",
                            e
                        );
                        return Err(e);
                    }
                    dev_warn_ratelimited!(dev, "Linux host-state store unavailable: {:?}\n", e);
                    None
                }
            }
        };

        let bio_index = match host_store.as_mut().map(bio::IdentityIndex::load) {
            Some(Ok(index)) => index,
            Some(Err(e)) if profile::j613_26_6_2() => return Err(e),
            Some(Err(_)) => bio::IdentityIndex::new(),
            None => bio::IdentityIndex::new(),
        };

        Arc::pin_init(
            try_pin_init!(SepData {
                dev: ARef::<device::Device>::from(dev),
                profile,
                attach_phase <- new_mutex!(attach::Phase::new(keystore_only)),
                keystore_only: Atomic::new(keystore_only),
                keystore_user_bags,
                keystore_write_refusals: Atomic::new(0),
                identity_keybag <- new_mutex!(None),
                gl2_attest_refkey <- new_mutex!(None),
                gl2_attest_reg: core::sync::atomic::AtomicPtr::new(core::ptr::null_mut()),
                fw_map <- new_mutex!(None),
                mbox <- new_mutex!(None),
                handoff,
                shmem <- new_mutex!(buf),
                endpoints <- new_mutex!(endpoints),
                trusted_ready <- new_condvar!("SepData::trusted_ready"),
                control <- new_mutex!(control::ControlState::new()),
                control_wq <- new_condvar!("SepData::control_wq"),
                sks_seq: Atomic::new(sks_seq),
                sks_header_version: Atomic::new(1),
                sks_initialized: Atomic::new(false),
                xart_touches: Atomic::new(0),
                sks_wedged: Atomic::new(0),
                bringup: Atomic::new(BRINGUP_FRESH),
                sensor_held: Atomic::new(false),
                serial_unfinished: Atomic::new(false),
                sensor_test_fault_done: Atomic::new(false),
                late_attach_wanted: Atomic::new(false),
                late_attach_defers: Atomic::new(0),
                keybag_designated: Atomic::new(false),
                bringup_started: Atomic::new(false),
                touchid_started: Atomic::new(false),
                touchid_failed: Atomic::new(false),
                enrol_open: Atomic::new(false),
                xart_refusal_logged: Atomic::new(false),
                capture_refusal_logged: Atomic::new(false),
                sensor_calibrated: Atomic::new(false),
                sensor_key_loaded: Atomic::new(false),
                factory_records <- new_mutex!(None),
                templates_restored: Atomic::new(false),
                cold_restore_candidate: Atomic::new(false),
                components_restored: Atomic::new(false),
                stored_set_refused: Atomic::new(false),
                enrol_material <- new_mutex!(None),
                match_context <- new_mutex!(None),
                match_scope_subject <- new_mutex!(None),
                match_context_generation: Atomic::new(0),
                cold_match_contexts <- new_mutex!(KVec::new()),
                user_bags <- new_mutex!(userbag::LoadedBags::new()),
                account_gates <- new_mutex!(userbag::AccountGates::new()),
                bio_subject <- new_mutex!(None),
                sensor_kept: Atomic::new(false),
                sensor_reset_in_capture: Atomic::new(false),
                no_frame_in_capture: Atomic::new(false),
                bg_ops_ready: Atomic::new(false),
                persistence_owed: Atomic::new(false),
                enrol_identity_candidates <- new_mutex!(KVec::new()),
                paused_at_ns: Atomic::new(0),
                sensor_power_ns: Atomic::new(0),
                device_view_synced: Atomic::new(false),
                phase: Atomic::new(PHASE_ATTACH),
                sleep_gate: Atomic::new(pm::SleepGate::Open as u32),
                sleep_rx_held: Atomic::new(false),
                sleep_at_suspend: Atomic::new(false),
                sleep_unanswered: Atomic::new(false),
                left_unanswered: Atomic::new(false),
                nop_answered: Atomic::new(false),
                ool_xarm <- new_mutex!(Some(ool_xarm)),
                ool_sbio <- new_mutex!(Some(ool_sbio)),
                ool_sks <- new_mutex!(Some(ool_sks)),
                sks_exchange_lock <- new_mutex!(()),
                scrd_exchange_lock <- new_mutex!(()),
                sks_probe <- new_mutex!(SksProbe::new()),
                sks_wq <- new_condvar!("SepData::sks_wq"),
                ool_scrd <- new_mutex!(Some(ool_scrd)),
                scrd_probe <- new_mutex!(ScrdProbe::new()),
                scrd_wq <- new_condvar!("SepData::scrd_wq"),
                ool_stac <- new_mutex!(Some(ool_stac)),
                stac_rx <- new_mutex!(stac::Exchange::new()),
                stac_wq <- new_condvar!("SepData::stac_wq"),
                stac_named: Atomic::new(false),
                stac_layout: Atomic::new(0),
                stac_absent_logged: Atomic::new(false),
                ool_hdcp <- new_mutex!(Some(ool_hdcp)),
                hdcp_state <- new_mutex!(hdcp::State::new()),
                hdcp_rx <- new_mutex!(hdcp::Exchange::new()),
                hdcp_wq <- new_condvar!("SepData::hdcp_wq"),
                hdcp_named: Atomic::new(false),
                hdcp_layout: Atomic::new(0),
                hdcp_quarantined: Atomic::new(false),
                ool_pnon <- new_mutex!(Some(ool_pnon)),
                ool_hibe <- new_mutex!(Some(ool_hibe)),
                pnon_rx <- new_mutex!(pnon::Exchange::new()),
                pnon_wq <- new_condvar!("SepData::pnon_wq"),
                pnon_named: Atomic::new(false),
                pnon_layout: Atomic::new(0),
                pnon_done: Atomic::new(false),
                pnon_serial <- new_mutex!(()),
                pnon_dev <- new_mutex!(None),
                attest_dev <- new_mutex!(None),
                pnon_open: Atomic::new(false),
                pnon_txn: Atomic::new(pnon_dev::TxnState::Idle as u32),
                pnon_signed: Atomic::new(false),
                pnon_owner <- new_mutex!(None),
                hibe_rx <- new_mutex!(hibe::Exchange::new()),
                hibe_wq <- new_condvar!("SepData::hibe_wq"),
                hibernating: Atomic::new(false),
                sep_unusable: Atomic::new(false),
                ool_xars <- new_mutex!(Some(ool_xars)),
                xars_barrier_lock <- new_mutex!(xars::BarrierState::Idle),
                xars_barrier_state: Atomic::new(xars::BarrierState::Idle as u32),
                xars_rx <- new_mutex!(xars::Exchange::new()),
                xars_wq <- new_condvar!("SepData::xars_wq"),
                xars_named: Atomic::new(false),
                xars_layout: Atomic::new(0),
                xars_shutdown_writes: Atomic::new(0),
                sse_named: Atomic::new(false),
                sse_layout: Atomic::new(0),
                hibe_named: Atomic::new(false),
                hibe_layout: Atomic::new(0),
                skdl_named: Atomic::new(false),
                skdl_layout: Atomic::new(0),
                srep_named: Atomic::new(false),
                srep_layout: Atomic::new(0),
                dma_ring <- new_mutex!(Some(dma_ring)),
                sbio_exchange_lock <- new_mutex!(()),
                sbio_rx <- new_mutex!(transfer::Reassembly::new()),
                sbio_wq <- new_condvar!("SepData::sbio_wq"),
                sbio_ready: Atomic::new(false),
                bio_session <- new_mutex!(bio::Session::new()),
                bio_index <- new_mutex!(bio_index),
                bio_dev <- new_mutex!(None),
                rearm_dev <- new_mutex!(None),
                key_dev <- new_mutex!(None),
                key_calls: Atomic::new(0),
                key_context_generation: Atomic::new(0),
                key_contexts <- new_mutex!(KVec::new()),
                key_context_queue: workqueue::OwnedQueue::new_ordered(c"sep_context")?,
                key_auth_queue: workqueue::OwnedQueue::new_ordered(c"sep_auth")?,
                key_commands <- new_mutex!(key_command::State::new()),
                capture <- new_mutex!(capture::State::new()),
                key_sensor_waiting: Atomic::new(false),
                key_bag_lock <- new_mutex!(()),
                key_touch <- new_mutex!(None),
                key_touch_active: Atomic::new(false),
                key_touch_cancel: Atomic::new(false),
                bio_wants_sensor: Atomic::new(0),
                key_context_failed: Atomic::new(false),
                last_key_status: Atomic::new(0),
                bio_lockout: Atomic::new(false),
                bio_after_boot: Atomic::new(false),
                bio_after_boot_asked: Atomic::new(false),
                bio_lockout_logged: Atomic::new(false),
                bio_nomatch_streak: Atomic::new(0),
                enclave_failures_owed: Atomic::new(false),
                lockout_import_pending: Atomic::new(false),
                bio_open_gen: Atomic::new(0),
                match_scope_gen: Atomic::new(0),
                match_scope_touches: Atomic::new(0),
                match_scope_misses: Atomic::new(0),
                bio_lock_state: Atomic::new(0),
                bio_lock_state_seq: Atomic::new(0),
                bio_lock_logged: [Atomic::new(0), Atomic::new(0), Atomic::new(0), Atomic::new(0)],
                store <- new_mutex!(store),
                host_store <- new_mutex!(host_store),
                xarm <- new_mutex!(XarmState::new()),
                rng <- new_mutex!(None),
                machine_refkey <- new_mutex!(None),
                fv_volumes <- new_mutex!(KVec::new()),
                fv_unsettled <- new_mutex!(KVec::new()),
                enrol_frames_accepted: Atomic::new(0),
                rng_shutdown: Atomic::new(false),
                rng_failures: Atomic::new(0),
                rng_survey_attempts: Atomic::new(0),
                rx: rxring::RxRing::new(),
                rx_count: Atomic::new(0),
                last_rx_ns: Atomic::new(0),
                settle_start_ns: Atomic::new(shim::monotonic_ns()),
                registered: Atomic::new(false),
                shutting_down: Atomic::new(false),
                capture_epoch: Atomic::new(0),
                suspending: Atomic::new(false),
                sleep_over <- new_condvar!("SepData::sleep_over"),
                captures_running: Atomic::new(0),
                worker_gone <- new_condvar!("SepData::worker_gone"),
                catacomb_writer <- new_mutex!(()),
                deletion_unsaved: Atomic::new(false),
                empty_context_prepared: Atomic::new(false),
                rx_work <- new_work!("SepData::rx_work"),
                enrol_work <- new_work!("SepData::enrol_work"),
                verify_work <- new_work!("SepData::verify_work"),
                settle_work <- new_delayed_work!("SepData::settle_work"),
                late_attach_work <- new_delayed_work!("SepData::late_attach_work"),
                stac_work <- new_work!("SepData::stac_work"),
                pnon_work <- new_work!("SepData::pnon_work"),
            }),
            GFP_KERNEL,
        )
    }

    /// Every endpoint out-of-line buffer pair held by this bind. Kept in one
    /// list so teardown and hibernation rebind never drop an endpoint.
    fn ool_slots(&self) -> [&Mutex<Option<OolPair>>; 9] {
        [
            &self.ool_xarm,
            &self.ool_xars,
            &self.ool_sbio,
            &self.ool_sks,
            &self.ool_scrd,
            &self.ool_stac,
            &self.ool_hdcp,
            &self.ool_pnon,
            &self.ool_hibe,
        ]
    }

    /// Wakes every endpoint reply waiter once `shutting_down` has been set.
    fn wake_all_waiters(&self) {
        self.control_wq.notify_all();
        self.sbio_wq.notify_all();
        self.sks_wq.notify_all();
        self.scrd_wq.notify_all();
        self.stac_wq.notify_all();
        self.pnon_wq.notify_all();
        self.hibe_wq.notify_all();
        self.xars_wq.notify_all();
        self.hdcp_wq.notify_all();
    }

    /// The system has just resumed from a hibernation image. The boot that
    /// restored it started the enclave again, so the session this instance
    /// holds (its registration, buffers, endpoints and bring-up state) belongs
    /// to an enclave that is gone. Nothing more goes to the enclave from it:
    /// its requests are refused and their waiters woken, the registration
    /// marker that came back with the image's device tree is dropped, and the
    /// driver is bound again, which attaches and brings the running enclave up
    /// as at boot. Runs in the PM notifier, before held requests are released,
    /// and returns at once: the new bind runs on its own thread.
    pub(crate) fn resume_after_hibernation(this: Arc<SepData>) {
        if this.shutting_down.xchg(true, Relaxed) {
            return;
        }
        // The gone enclave held these; the unbind frees them instead of
        // keeping them for it.
        this.registered.store(false, Relaxed);
        this.sbio_ready.store(false, Relaxed);
        for slot in this.ool_slots() {
            let mut guard = slot.lock();
            let pair: &mut Option<OolPair> = &mut guard;
            if let Some(b) = pair.as_mut() {
                b.registered = false;
            }
        }
        {
            let _guard = this.endpoints.lock();
            this.trusted_ready.notify_all();
        }
        this.wake_all_waiters();

        let Some(sep_node) = dt::sep_node() else {
            dev_err_ratelimited!(
                this.dev,
                "hibernation: the enclave node is gone; the enclave stays unused\n"
            );
            return;
        };
        if let Err(e) = dt::clear_registration_sent(&sep_node) {
            dev_err_ratelimited!(
                this.dev,
                "hibernation: the registration marker stays ({:?}); the enclave stays unused\n",
                e
            );
            return;
        }
        if let Err(e) = pm::rebind(&this.dev) {
            dev_err_ratelimited!(
                this.dev,
                "hibernation: the driver could not be bound again ({:?}); the enclave stays unused\n",
                e
            );
            return;
        }
        dev_info_ratelimited!(
            this.dev,
            "hibernation: the enclave was started again; binding the driver again\n"
        );
    }

    /// The system is entering hibernation (PM_HIBERNATION_PREPARE).
    pub(crate) fn hibe_flow_enter(&self) {
        self.hibernating.store(true, Relaxed);
    }

    /// Hibernation is over: written, aborted or resumed (PM_POST_HIBERNATION).
    pub(crate) fn hibe_flow_leave(&self) {
        self.hibernating.store(false, Relaxed);
    }

    fn send(&self, msg: Message) -> Result<()> {
        if self.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        // Checked with the mailbox lock held: a sender can wait for it for longer
        // than the system takes to tell the enclave it's going to sleep.
        let mbox = self.mbox.lock();
        let mbox = mbox.as_ref().ok_or(ENODEV)?;
        if !self.sleep_gate().may_request() {
            return Err(EAGAIN);
        }
        Self::ring(mbox, msg)
    }

    /// As [`Self::send`], for an answer to something the enclave asked: it
    /// waits for these before it can answer the sleep request.
    fn send_reply(&self, msg: Message) -> Result<()> {
        if self.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        let mbox = self.mbox.lock();
        let mbox = mbox.as_ref().ok_or(ENODEV)?;
        if !self.sleep_gate().may_reply() {
            return Err(EAGAIN);
        }
        Self::ring(mbox, msg)
    }

    /// Prepare a firmware-driven suspend without sending SLEEP. The platform
    /// owns the irreversible request, after every returnable refusal.
    pub(crate) fn sleep_enter(&self) -> Result<()> {
        if self.shutting_down.load(Relaxed) || !self.registered.load(Relaxed) {
            dev_warn_ratelimited!(
                self.dev,
                "sleep refused: the enclave session is no longer active\n"
            );
            return Err(ENODEV);
        }
        // T6041: its sleep driver has no sleep core commit, so the enclave is told now.
        if !pm::platform_commit() {
            return self.sleep_enter_at_suspend();
        }
        match self.sleep_gate() {
            // A failed earlier wake is not repaired by another precommit attempt.
            pm::SleepGate::Lost => return Err(EIO),
            pm::SleepGate::Open => {}
            _ => return Err(EBUSY),
        }
        // Do not commit a running enclave whose sleep protocol is not ready.
        if self.phase.load(Relaxed) != PHASE_READY || !self.endpoint_present(proto::EP_CONTROL) {
            dev_warn_ratelimited!(
                self.dev,
                "sleep refused: the enclave did not finish coming up\n"
            );
            return Err(EBUSY);
        }
        // Refused here, at once, rather than at the commit after its send wait.
        if !self.mailbox_drains() {
            dev_err_ratelimited!(
                self.dev,
                "deep sleep refused: the enclave isn't taking messages (its mailbox stays full)\n"
            );
            return Err(EBUSY);
        }

        self.set_sleep_gate(pm::SleepGate::Draining);
        let idle = control::wait_idle(
            proto::CONTROL_TIMEOUT_MS,
            10,
            || self.control.lock().requests_in_flight(),
            |ms| kernel::time::delay::fsleep(kernel::time::Delta::from_millis(i64::from(ms))),
        );
        if !idle {
            dev_err_ratelimited!(
                self.dev,
                "sleep refused: a request is still waiting for its reply\n"
            );
            self.set_sleep_gate(pm::SleepGate::Open);
            return Err(EBUSY);
        }

        if let Err(e) = self.sleep_leave_for_commit() {
            dev_err_ratelimited!(
                self.dev,
                "sleep refused: irreversible request could not be staged ({:?})\n",
                e
            );
            self.set_sleep_gate(pm::SleepGate::Open);
            return Err(e);
        }
        Ok(())
    }

    /// Stage without sending; the platform's commit owns SLEEP with IRQs off.
    fn sleep_leave_for_commit(&self) -> Result<()> {
        let request = proto::encode_control(&proto::op_sleep(), proto::TAG_SLEEP);
        match self.mbox.lock().as_ref() {
            Some(mbox) => pm::leave_for_commit(
                &self.dev,
                mbox.as_raw(),
                request,
                proto::SLEEP_REPLY,
                proto::SLEEP_REPLY_MASK,
            ),
            None => Err(ENODEV),
        }?;
        self.sleep_hold_rx();
        dev_dbg!(self.dev, "SEP SLEEP staged for the irreversible commit\n");
        Ok(())
    }

    /// Holds off the receive interrupt, whose handler reads the mailbox.
    fn sleep_hold_rx(&self) {
        if !self.sleep_rx_held.xchg(true, Relaxed) {
            if let Some(mbox) = self.mbox.lock().as_ref() {
                mbox.hold_rx();
            }
        }
    }

    fn sleep_release_rx(&self) {
        if self.sleep_rx_held.xchg(false, Relaxed) {
            if let Some(mbox) = self.mbox.lock().as_ref() {
                mbox.release_rx();
            }
        }
    }

    /// A refused precommit attempt was never sent; reopen normal admission.
    /// A sent request can be restarted only after actual physical sleep/wake.
    /// Returns whether the enclave came back from a sleep it was told of.
    pub(crate) fn sleep_exit(&self) -> bool {
        if self.sleep_at_suspend.load(Relaxed) {
            return self.sleep_exit_at_suspend();
        }
        // Staged only: an unsent refusal releases RX without a restart.
        match pm::commit_finish(&self.dev) {
            Some(true) => self.set_sleep_gate(pm::SleepGate::Told),
            Some(false) => self.sleep_release_rx(),
            None => {}
        }
        let gate = self.sleep_gate();
        if gate == pm::SleepGate::Draining {
            self.set_sleep_gate(pm::SleepGate::Open);
            return false;
        }
        if !gate.needs_wake() {
            return false;
        }
        // SAFETY: only reads a flag.
        let real = unsafe { bindings::pm_resume_via_firmware() };
        if !real && gate == pm::SleepGate::Lost {
            return false;
        }
        if !real {
            // commit_finish already terminates a current sent-without-sleep case.
            // An old lost state must not cause mailbox or DART accesses here.
            self.set_sleep_gate(pm::SleepGate::Lost);
            return false;
        }
        let answered = self.sleep_kick();
        match answered {
            Ok(()) => {
                self.set_sleep_gate(pm::SleepGate::Open);
                // One line per sleep it was told of: nothing else says it came back.
                dev_info_ratelimited!(self.dev, "the enclave is back from its sleep request\n");
                true
            }
            Err(e) => {
                dev_err_ratelimited!(
                    self.dev,
                    "the enclave did not come back ({:?}); it stays unused until a reboot\n",
                    e
                );
                self.sleep_hold_rx();
                self.set_sleep_gate(pm::SleepGate::Lost);
                false
            }
        }
    }

    /// Starts a gated enclave and waits for the messages that say it's up.
    fn sleep_kick(&self) -> Result<()> {
        pm::clear_dev_disable(&self.dev)?;
        pm::dart_restore(&self.dev);
        // Arm completion before the held receive IRQ can deliver an early wake.
        self.control.lock().wake_reset();
        self.sleep_release_rx();
        match self.mbox.lock().as_ref() {
            Some(mbox) => {
                mbox.set_recv_enabled(true);
                Self::ring(mbox, proto::WAKE_KICK)?;
            }
            None => return Err(ENODEV),
        }
        let mut remaining = time::msecs_to_jiffies(proto::CONTROL_TIMEOUT_MS);
        let mut guard = self.control.lock();
        loop {
            if guard.wake_complete() {
                return Ok(());
            }
            if remaining == 0 {
                return Err(ETIMEDOUT);
            }
            match self
                .control_wq
                .wait_interruptible_timeout(&mut guard, remaining)
            {
                CondVarTimeoutResult::Woken { jiffies } => remaining = jiffies,
                CondVarTimeoutResult::Signal { jiffies } => remaining = jiffies,
                CondVarTimeoutResult::Timeout => remaining = 0,
            }
        }
    }

    /// Puts `msg` in the mailbox once the enclave can see what the CPU wrote
    /// to the buffers before it: a request payload, an SBIO header's poison,
    /// the shared memory a registration hands over. Those are coherent
    /// allocations, which have no sync call to order them, and the mailbox
    /// write is relaxed MMIO, which is not ordered after them either.
    /// Without the barrier the enclave could read old bytes, or have its
    /// reply's header overwritten by a refill that lands late. dma_wmb() is
    /// what writel() would put there, and what RTKit puts before its sends.
    fn ring(mbox: &Mailbox<SepData>, msg: Message) -> Result<()> {
        dma_mb(Write);
        mbox.send(msg, false)
    }

    fn drain(&self) -> u32 {
        let mut n: u32 = 0;
        while let Some(msg) = self.rx.pop() {
            // Stamp before dispatch so a settle tick that observes an endpoint
            // registered by `dispatch` cannot pair it with a stale `last_rx_ns`.
            self.last_rx_ns.store(shim::monotonic_ns(), Release);
            self.dispatch(msg);
            n += 1;
        }
        if n > 0 {
            // single writer, single instance: a load/store pair suffices
            let total = self.rx_count.load(Relaxed).wrapping_add(u64::from(n));
            self.rx_count.store(total, Relaxed);
        }
        n
    }

    fn endpoint_present(&self, id: u8) -> bool {
        self.endpoints.lock().eps.iter().any(|e| e.id == id)
    }

    fn endpoint_count(&self) -> usize {
        self.endpoints.lock().eps.len()
    }

    fn dispatch(&self, msg: Message) {
        let f = proto::decode(&msg);

        match f.ep {
            proto::EP_DISCOVER => self.on_discovery(msg, f),

            proto::EP_SHMEM => {}

            proto::EP_CONTROL => self.on_control(msg, f),

            xarm::EP_XARM => self.on_xarm(msg),

            xars::EP_XARS => self.on_xars(msg),

            proto::EP_SBIO => self.on_sbio(msg),

            proto::EP_SKS => self.on_sks(msg),

            proto::EP_SCRD => self.on_scrd(msg),

            stac::EP_STAC => self.on_stac(msg),

            hdcp::EP_HDCP => self.on_hdcp(msg),

            pnon::EP_PNON => self.on_pnon(msg),

            sse::EP_SSE => self.on_sse(msg),

            hibe::EP_HIBE => self.on_hibe(msg),

            skdl::EP_SKDL => self.on_skdl(msg),

            srep::EP_SREP => self.on_srep(msg),

            proto::EP_BOOT => self.on_boot(msg),

            ep => {
                // Counted in diag/unhandled_messages; logged the first few
                // times only, so a chatty endpoint cannot flood the log.
                if diag::unhandled() <= UNHANDLED_LOG_LIMIT {
                    dev_info_ratelimited!(
                        self.dev,
                        "rx: unhandled endpoint {:#04x} (msg0 {:#018x})\n",
                        ep,
                        msg.msg0
                    );
                }
            }
        }
    }

    fn on_discovery(&self, msg: Message, f: proto::Fields) {
        let mut late_ep = None;
        {
            let mut table = self.endpoints.lock();
            match f.ty {
                proto::DISCOVER_TYPE_DESCRIPTOR | proto::DISCOVER_TYPE_CONFIG => {
                    let _ = table.slot(f.param);
                    self.stac_discovered(&f);
                    self.hdcp_discovered(&f);
                    self.pnon_discovered(&f);
                    self.xars_discovered(&f);
                    self.sse_discovered(&f);
                    self.hibe_discovered(&f);
                    self.skdl_discovered(&f);
                    self.srep_discovered(&f);
                    diag::endpoints(table.eps.len());
                    if f.ty == proto::DISCOVER_TYPE_DESCRIPTOR {
                        diag::endpoint(f.param, (msg.msg0 >> 32) as u32);
                    }
                    late_ep =
                        ready::late_refresh(self.phase.load(Relaxed) == PHASE_READY, f.param);
                    // One summary line follows at the end of the bring-up, and
                    // diag/endpoint_names lists them; keep the per-message trace
                    // at debug level.
                    dev_dbg!(
                        self.dev,
                        "discover: endpoint {:#04x} (type {}, msg0 {:#018x}); {} known\n",
                        f.param,
                        f.ty,
                        msg.msg0,
                        table.eps.len()
                    );
                }
                ty => dev_dbg!(
                    self.dev,
                    "discover: other type {} (msg0 {:#018x})\n",
                    ty,
                    msg.msg0
                ),
            }
        }
        // Refresh attach-only endpoint diagnostics if discovery arrived after
        // bring-up settled (with `self.endpoints` released).
        match late_ep {
            Some(hdcp::EP_HDCP) => self.hdcp_attach(),
            Some(sse::EP_SSE) => self.sse_attach(),
            Some(hibe::EP_HIBE) => self.hibe_attach(),
            Some(skdl::EP_SKDL) => self.skdl_attach(),
            Some(srep::EP_SREP) => self.srep_attach(),
            _ => {}
        }
    }


    fn register_gl2_attest_kernel(self: &Arc<Self>) {
        let ptr = <Arc<SepData> as kernel::types::ForeignOwnable>::into_foreign(self.clone());
        if self
            .gl2_attest_reg
            .compare_exchange(
                core::ptr::null_mut(),
                ptr,
                core::sync::atomic::Ordering::AcqRel,
                core::sync::atomic::Ordering::Relaxed,
            )
            .is_ok()
        {
            // SAFETY: `ptr` remains live until `unregister_gl2_attest_kernel` calls
            // `gl2_unregister_attest(ptr)` (synchronized by `gl2_sep_cb_lock`) and
            // reclaims `ptr` via `from_foreign`.
            unsafe { crate::shim::gl2_register_attest(ptr, gl2_attest_dak_trampoline) };
        } else {
            // SAFETY: `ptr` was just created by `into_foreign` and never published.
            let _ = unsafe { <Arc<SepData> as kernel::types::ForeignOwnable>::from_foreign(ptr) };
        }
    }

    fn unregister_gl2_attest_kernel(&self) {
        let ptr = self
            .gl2_attest_reg
            .swap(core::ptr::null_mut(), core::sync::atomic::Ordering::AcqRel);
        if !ptr.is_null() {
            crate::shim::gl2_unregister_attest(ptr);
            // SAFETY: `gl2_unregister_attest` serialized under `gl2_sep_cb_lock`,
            // so no callback can borrow `ptr` anymore.
            let _ = unsafe { <Arc<SepData> as kernel::types::ForeignOwnable>::from_foreign(ptr) };
        }
    }

    fn remove(&self) {
        // While the mailbox still takes requests: a boot-policy transaction
        // an open /dev/sep-pnon left behind is reset, its owner context
        // deleted.
        self.pnon_unbind();
        self.shutting_down.store(true, Relaxed);
        {
            let _guard = self.endpoints.lock();
            self.trusted_ready.notify_all();
        }
        bio::release(&mut self.bio_session.lock());
        self.worker_gone.notify_all();
        self.rng_shutdown.store(true, Relaxed);
        self.wake_all_waiters();
        pm::unregister();
        self.cancel_key(ENODEV);
        self.cancel_context_commands(ENODEV);
        self.revoke_key_contexts(ENODEV);
        self.key_auth_queue.drain();
        // Release any capture start still held for a resume that will not be
        // reported now.
        self.sleep_finished();
        trusted::unregister();
        self.unregister_gl2_attest_kernel();
        self.unregister_fv_kernel();
        self.unregister_hdcp_kernel();

        let dev = self.bio_dev.lock().take();
        drop(dev);
        let dev = self.rearm_dev.lock().take();
        drop(dev);
        let dev = self.attest_dev.lock().take();
        drop(dev);
        let dev = self.key_dev.lock().take();
        drop(dev);
        // Files outlive the registration; their calls end before the
        // hardware goes.
        key_device::wait_for_calls(self);
        // After the calls: a grant an AUTH still in flight set is disposed
        // of with the rest.
        self.remove_key_contexts();

        *self.mbox.lock() = None;
        self.wake_all_waiters();

        // Cancel and disable work items in producer -> consumer order so no
        // running work can re-queue a downstream item or publish a chardev /
        // hwrng after teardown:
        //   mbox (dropped above) -> rx_work -> settle_work -> stac_work, pnon_work
        //   bio_dev (dropped above) -> enrol_work, verify_work, late_attach_work
        //   pm (unregistered above) -> stac_work
        // SAFETY: all seven pointers refer to pinned work fields inside `self`
        // that are only enqueued with `Arc<SepData>`; the caller holds a live
        // `Arc<SepData>` across `remove()`.
        let owner = core::ptr::from_ref(self);
        unsafe {
            cancel_arc_work(
                owner,
                Work::raw_get(core::ptr::addr_of!(self.rx_work)).cast(),
            );
            cancel_arc_delayed_work(
                owner,
                DelayedWork::raw_as_work(core::ptr::addr_of!(self.settle_work)).cast(),
            );
            cancel_arc_work(
                owner,
                Work::raw_get(core::ptr::addr_of!(self.stac_work)).cast(),
            );
            cancel_arc_work(
                owner,
                Work::raw_get(core::ptr::addr_of!(self.pnon_work)).cast(),
            );
            cancel_arc_work(
                owner,
                Work::raw_get(core::ptr::addr_of!(self.enrol_work)).cast(),
            );
            cancel_arc_work(
                owner,
                Work::raw_get(core::ptr::addr_of!(self.verify_work)).cast(),
            );
            cancel_arc_delayed_work(
                owner,
                DelayedWork::raw_as_work(core::ptr::addr_of!(self.late_attach_work)).cast(),
            );
        }

        // Unregister hwrng and any chardev that `settle_work` could have
        // published before `shutting_down` was observed; no producer can run
        // once `settle_work` has finished and been disabled.
        self.rng_shutdown.store(true, Relaxed);
        self.wake_all_waiters();
        if let Some(mut handle) = self.rng.lock().take() {
            handle.unregister();
        }
        let dev = self.pnon_dev.lock().take();
        drop(dev);
        let dev = self.bio_dev.lock().take();
        drop(dev);
        let dev = self.rearm_dev.lock().take();
        drop(dev);
        let dev = self.key_dev.lock().take();
        drop(dev);

        self.sensor_kept.store(false, Relaxed);
        sensor::power(false);
        sensor::unregister_driver();
        self.release_firmware_mapping();

        {
            let mut store = self.store.lock();
            let _ = store.take();
            shim::set_xart_kind1_revision(None);
        }
        let _ = self.host_store.lock().take();

        for slot in self.ool_slots() {
            if let Some(buffers) = slot.lock().take() {
                // Firmware pages stay reserved without retaining CPU mappings.
                if buffers.registered && matches!(buffers.inbound, handoff::Buffer::Allocated(_)) {
                    core::mem::forget(buffers);
                }
            }
        }

        if let Some(ring) = self.dma_ring.lock().take() {
            if self.sbio_ready.load(Relaxed) {
                core::mem::forget(ring);
            }
        }

        let mut guard = self.shmem.lock();
        if let Some(buf) = guard.take() {
            if self.registered.load(Relaxed) {
                core::mem::forget(buf);
            } else {
                drop(buf);
            }
        }
    }
}

impl MailCallback for SepData {
    type Data = Arc<SepData>;

    fn recv_message(data: <Self::Data as ForeignOwnable>::Borrowed<'_>, msg: Message) {
        if data.shutting_down.load(Relaxed) {
            return;
        }
        // The message was read from the mailbox with relaxed MMIO. Read the
        // buffers the enclave wrote before it only after that, as RTKit does.
        dma_mb(Read);
        if !data.rx.push(msg) && data.rx.dropped() == 1 {
            dev_err_ratelimited!(
                data.dev,
                "receive ring full; dropping messages (first was msg0 {:#018x})\n",
                msg.msg0
            );
        }

        let this: Arc<SepData> = data.into();
        let _ = workqueue::system_dfl().enqueue::<Arc<SepData>, 0>(this);
    }
}

struct SepDriver(Arc<SepData>, attach::Attribute);

// Deliberately not exported as a module alias: udev must not load the driver
// on its own. The loader service loads it once the iBoot system container's
// partition link exists, which the xART store needs at probe, and only after
// the owner has enabled it (or chosen read-only) for this Mac.
const OF_TABLE: kernel::device_id::IdArray<of::DeviceId, (), 1> =
    kernel::device_id::IdArray::new([(of::DeviceId::new(c"apple,sep"), &())]);

impl platform::Driver for SepDriver {
    type IdInfo = ();
    type Data<'bound> = SepDriver;

    const OF_ID_TABLE: Option<of::IdTable<()>> = Some(&OF_TABLE);

    fn pm_ops() -> Option<&'static bindings::dev_pm_ops> {
        // SAFETY: a static in `pm_shim.c`, never written.
        Some(unsafe { &*core::ptr::addr_of!(pm::sep_pm_ops) })
    }

    fn probe<'bound>(
        pdev: &'bound platform::Device<device::Core<'_>>,
        _info: Option<&'bound Self::IdInfo>,
    ) -> impl PinInit<Self::Data<'bound>, Error> + 'bound {
        let dev: &device::Device<device::Core<'_>> = pdev.as_ref();
        let sep_node = dt::DtNode::of_device(dev).ok_or(ENODEV)?;

        // J700's SEP DART window starts above 4 GiB. Leave the proven masks
        // on older platforms unchanged for the M1/M2 regression run.
        if profile::detect()?.wide_dma_mask {
            // SAFETY: probe has not allocated DMA memory for this device yet.
            unsafe { pdev.dma_set_mask_and_coherent(dma::DmaMask::new::<42>())? };
        }

        if dt::registration_already_sent(&sep_node) {
            dev_err_ratelimited!(
                dev,
                "the SEP was already booted or registered on this boot by an earlier load (marker property present). Linux cannot reset it and the handoff cannot be repeated, so reloading the driver is not supported: reboot to attach again. Not probing.\n"
            );
            return Err(EBUSY);
        }

        if let Err(e) = pm::keep_domains(dev) {
            dev_err_ratelimited!(dev, "could not keep the power domains on ({:?})\n", e);
            return Err(e);
        }

        let data = SepData::new(pdev)?;

        // As soon as the fixed facts are known, so a tool can watch the attach
        // from "pending" on. Diagnostics are not worth failing the probe for.
        // Read directly under `data.store` without publishing the global
        // cached kind-1 revision until `probe()` can no longer fail.
        let (guard, writable) = {
            let store = data.store.lock();
            (
                store.as_ref().and_then(|s| s.guard_state()),
                store.as_ref().is_some_and(|s| s.writes_enabled()),
            )
        };
        let policy = diag::Policy {
            trusted_keys: module_parameters::trusted_keys.value() != 0,
            filevault_api: module_parameters::filevault_api.value() != 0,
            xarm_trace: module_parameters::xarm_trace.value() != 0,
            refkey_v2: module_parameters::refkey_v2.value() != 0,
            identity_override: module_parameters::os_uuid_hi.value() != 0
                || module_parameters::os_uuid_lo.value() != 0,
        };
        if let Err(e) = diag::register(dev, data.profile, writable, guard, policy) {
            dev_warn_ratelimited!(dev, "diag: could not add the sysfs attributes ({:?})\n", e);
        }

        // Restore names and layouts before new mailbox traffic can supersede
        // them and before the settle worker starts endpoint bring-up.
        if let Some(h) = &data.handoff {
            h.replay(|msg, fields| data.on_discovery(msg, fields));
        }
        *data.mbox.lock() = Some(Mailbox::new_byname(dev, c"mbox", data.clone())?);
        // Once the mailbox is installed, `data.mbox` and the mailbox RX
        // callback form an `Arc<SepData>` cycle; any error return below must
        // run `data.remove()` to detach the mailbox, break the cycle, and
        // cancel any work queued during attach.
        let probe_guard = ScopeGuard::new_with_data(data.clone(), |data| data.remove());

        data.attach(&sep_node)?;

        if module_parameters::filevault_api.value() != 0 {
            if let Err(e) = data.register_fv_kernel() {
                dev_err_ratelimited!(
                    dev,
                    "could not register the FileVault kernel API: {:?}\n",
                    e
                );
            }
        }

        // The display driver's HDCP 2.2 transmitter service. Nothing is sent
        // to the endpoint until the display driver starts a session.
        if let Err(e) = data.register_hdcp_kernel() {
            dev_warn_ratelimited!(dev, "hdcp: could not register the kernel API: {:?}\n", e);
        }

        if module_parameters::trusted_keys.value() != 0 {
            if let Err(e) = trusted::register(data.clone()) {
                dev_warn_ratelimited!(data.dev, "trusted-keys: registration failed ({:?})\n", e);
            }
        }
        data.register_gl2_attest_kernel();

        if let Err(e) = pm::register(data.clone()) {
            dev_warn_ratelimited!(
                data.dev,
                "sleep notifier registration failed ({:?}); a capture may run into a suspend\n",
                e
            );
        }

        if data.registered.load(Relaxed) {
            data.settle_start_ns.store(shim::monotonic_ns(), Release);
            SepData::arm_settle(&data);
        }

        let attribute = attach::Attribute::register(data.clone())?;
        if let Err(e) = data.publish_handoff() {
            dev_warn_ratelimited!(dev, "could not publish SEP boot attributes ({:?})\n", e);
        }
        if let Err(e) = data.register_attest() {
            dev_warn_ratelimited!(dev, "could not register sep-attest ({:?})\n", e);
        }
        let _ = data.xart_kind1_revision();
        probe_guard.dismiss();
        Ok(SepDriver(data, attribute))
    }
}

impl Drop for SepDriver {
    fn drop(&mut self) {
        self.0.unpublish_handoff();
        self.1.unregister();
        self.0.remove();
    }
}

#[pin_data]
struct SepModule {
    // field-init order enables the DT nodes before the driver registers; a failure here aborts module init
    _dt: (),

    #[pin]
    _driver: driver::Registration<platform::Adapter<SepDriver>>,
}

impl kernel::InPlaceModule for SepModule {
    fn init(module: &'static ThisModule) -> impl PinInit<Self, Error> {
        try_pin_init!(Self {
            // The warm-attach target enables the SEP and its DART with a runtime
            // changeset; the cold-boot target describes them statically (its DART
            // is enabled before probe), so no changeset runs there.
            _dt: {
                match profile::detect() {
                    Ok(p) => {
                        if matches!(p.bootstrap, profile::Bootstrap::WarmRegister) {
                            dt::enable_sep_and_dart(p.dart_window)?;
                        }
                    }
                    // Without this the module loads, probes nothing and logs
                    // nothing on an unlisted SoC, which is indistinguishable
                    // from a driver that started correctly.
                    Err(_) => pr_info_ratelimited!(
                        "no platform profile for this SoC; the SEP stays disabled\n"
                    ),
                }
            },

            _driver <- driver::Registration::new(
                <Self as kernel::ModuleMetadata>::NAME,
                module,
            ),
        })
    }
}

module! {
    type: SepModule,
    name: "apple_sep",
    description: "Apple SEP coprocessor: warm attach, endpoint discovery and tag-correlated control endpoint",
    license: "Dual MIT/GPL",
    params: {
        trusted_keys: u8 {
            default: 1,
            description: "Register the SEP trusted-key source; 0 leaves it disabled",
        },
        filevault_api: u8 {
            default: 1,
            description: "Register the SEP FileVault kernel API; 0 leaves it disabled",
        },
        xart_start_sector: u64 {
            default: 0,
            description: "Expected 512-byte start sector of the APFS .gl extent in the iBoot container. Zero accepts the APFS result; nonzero must match it and cannot override it",
        },
        xart_guard: i8 {
            default: -1,
            description: "-1: the platform's level, 1 on M2 and M3 Macs and 0 on M1 Macs and the MacBook Neo; 0: off; 1: refuse the enclave's writes and deletes of xART session records this Linux install did not create; 2: also refuse writes to the shared root records",
        },
        os_uuid_hi: u64 {
            default: 0,
            description: "High 64 bits of an explicit xART OS UUID",
        },
        os_uuid_lo: u64 {
            default: 0,
            description: "Low 64 bits of an explicit xART OS UUID",
        },
        sensor_trace: u8 {
            default: 0,
            description: "Trace Touch ID sensor registration steps and timing, never sensor data",
        },
        sensor_test_fault: u8 {
            default: 0,
            description: "Test only: stop the first nonce-session sensor authentication of the boot after REGISTER_SERIAL, leaving the enclave an unfinished registration to recover from",
        },
        xarm_trace: u8 {
            default: 0,
            description: "Opt-in xART opcode/status trace without payloads or key material",
        },
        probe_owner_export: u8 {
            default: 0,
            description: "Opt-in J414s diagnostic: with zero live identities, select the system context and try saving the missing owner Catacomb",
        },
        key_selftest: u8 {
            default: 0,
            description: "Test only: let root run SEP_KEY_SELFTEST, which signs with an access-controlled /dev/sep-key key under deliberately unsuitable credential contexts to show the enclave refuses",
        },
        refkey_v2: u8 {
            default: 0,
            description: "Explicit recovery slot for a new identity-bag context; preserves the original machine ref-key",
        },
        j414s_persistent_enrol: u8 {
            default: 0,
            description: "Opt-in J414s enrollment test: export owner from the fresh context, then save user before master at completion",
        },
    },
}

/// C callback invoked by `/dev/aurora-attest` (GL2+SPRR backend) to obtain a
/// live hardware-signed SEP DAK `oska(9,2)` attestation over GL2's 32-byte
/// monitor binding v1 digest `d`.
///
/// # Safety
/// `ctx` must be a live pointer from `Arc::<SepData>::into_foreign`; `digest`
/// must point to 32 readable bytes; `out_der` to `cap` writable bytes;
/// `out_len` to a writable `usize`.
unsafe extern "C" fn gl2_attest_dak_trampoline(
    ctx: *mut c_void,
    digest: *const u8,
    out_der: *mut u8,
    cap: usize,
    out_len: *mut usize,
) -> c_int {
    if ctx.is_null() || digest.is_null() || out_der.is_null() || out_len.is_null() || cap == 0 {
        return EINVAL.to_errno();
    }
    // SAFETY: `ctx` stays live until `gl2_unregister_attest` returns.
    let sep = unsafe { <Arc<SepData> as kernel::types::ForeignOwnable>::borrow(ctx) };
    let mut d = [0u8; 32];
    // SAFETY: caller provides a 32-byte digest buffer.
    unsafe { core::ptr::copy_nonoverlapping(digest, d.as_mut_ptr(), 32) };
    match sep.kernel_attest_dak(&d) {
        Ok(blob) => {
            if blob.is_empty() {
                return EIO.to_errno();
            }
            if blob.len() > cap {
                return EMSGSIZE.to_errno();
            }
            // SAFETY: caller provides `out_der` with at least `cap >= blob.len()` bytes
            // and a valid `out_len` pointer.
            unsafe {
                core::ptr::copy_nonoverlapping(blob.as_ptr(), out_der, blob.len());
                *out_len = blob.len();
            }
            0
        }
        Err(e) => e.to_errno(),
    }
}
