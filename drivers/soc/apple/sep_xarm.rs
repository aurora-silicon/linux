// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! xARM / xART persistent-state endpoint service and host-store accessors.

use kernel::{
    prelude::*,
    soc::apple::mailbox::Message,
    sync::{
        atomic::{Atomic, Relaxed},
        barrier::{dma_mb, Read},
    },
};

use crate::{
    boottime_ms, diag, dt, module_parameters, os_identity, store, xarm, xart_store, SepData,
    OOL_SIZE_XARM, OOL_WRITE_POLL_ATTEMPTS, OOL_WRITE_POLL_MS,
};

const PROTECTED_DATA_AVAILABLE: bool = true;

const XARM_OP_ROOT_WRITE: u8 = 0x01;
const XARM_OP_SESSION_WRITE: u8 = 0x06;
const XARM_ROOT_WRITE_MAX: usize = 0x7fef;
const XARM_SESSION_HEADER_LEN: usize = 16;
const XARM_DMA_LAND_BUDGET_MS: u64 = (OOL_WRITE_POLL_ATTEMPTS as u64) * (OOL_WRITE_POLL_MS as u64);

pub(crate) struct XarmState {
    pub(crate) deferred_query: Option<u8>,
    deferred_released: bool,
    pub(crate) os_uuid: Option<[u8; 16]>,
}

impl XarmState {
    pub(crate) fn new() -> Self {
        XarmState {
            deferred_query: None,
            deferred_released: false,
            os_uuid: None,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum XarmDispatch {
    Service,
    Deferred,
    ReplyProtected(u8),
    Fail(u8),
}

fn decide_xarm_dispatch(
    state: &mut XarmState,
    ready: bool,
    needs_buffers: bool,
    tag: u8,
) -> XarmDispatch {
    if ready {
        return XarmDispatch::Service;
    }
    if !needs_buffers {
        if state.deferred_released {
            return XarmDispatch::ReplyProtected(tag);
        }
        if state.deferred_query.is_none() {
            state.deferred_query = Some(tag);
            return XarmDispatch::Deferred;
        }
    }
    XarmDispatch::Fail(tag)
}

fn take_deferred_query(state: &mut XarmState) -> Option<u8> {
    state.deferred_released = true;
    state.deferred_query.take()
}

fn xarm_expected_crc(req: &xarm::XarmRequest) -> Option<u16> {
    let want = req.length as usize;
    match req.opcode {
        XARM_OP_ROOT_WRITE if want > 0 && want <= XARM_ROOT_WRITE_MAX => {
            Some(u16::from_le_bytes([req.args[1], req.args[2]]))
        }
        XARM_OP_SESSION_WRITE if want >= XARM_SESSION_HEADER_LEN => {
            Some(u16::from_le_bytes([req.args[1], req.args[2]]))
        }
        _ => None,
    }
}

/// Awaits, reads, optionally CRC-verifies (retrying torn multi-KB DMA writes
/// within `deadline_ms`), and unconditionally repoisons `ool_xarm` for any
/// non-empty in-bounds request before returning to `service_xarm()`.
#[allow(clippy::too_many_arguments)]
fn read_xarm_payload_with(
    req: &xarm::XarmRequest,
    deadline_ms: u64,
    max_retries: u32,
    mut await_written: impl FnMut(usize) -> bool,
    mut read_payload: impl FnMut(usize) -> Result<KVec<u8>>,
    mut repoison: impl FnMut(usize),
    mut now_ms: impl FnMut() -> u64,
    mut shutting_down: impl FnMut() -> bool,
    mut sleep_once: impl FnMut(),
) -> Result<KVec<u8>> {
    let want = req.length as usize;
    if want > OOL_SIZE_XARM {
        return Err(EINVAL);
    }
    if want == 0 {
        return Ok(KVec::new());
    }

    if !await_written(want) {
        repoison(want);
        return Err(ETIMEDOUT);
    }

    let mut payload = match read_payload(want) {
        Ok(p) => p,
        Err(e) => {
            repoison(want);
            return Err(e);
        }
    };

    if let Some(want_crc) = xarm_expected_crc(req) {
        let mut retries = 0u32;
        while store::crc16_ccitt_false(&payload) != want_crc {
            if shutting_down() || retries >= max_retries || now_ms() >= deadline_ms {
                repoison(want);
                return Err(EIO);
            }
            retries += 1;
            sleep_once();
            payload = match read_payload(want) {
                Ok(p) => p,
                Err(e) => {
                    repoison(want);
                    return Err(e);
                }
            };
        }
    }

    repoison(want);
    Ok(payload)
}

#[allow(clippy::too_many_arguments)]
fn finish_xarm_reply_with(
    req: &xarm::XarmRequest,
    done: &xarm::Serviced,
    xars_closing: bool,
    mut write_ool: impl FnMut(usize) -> Result<()>,
    mut note_write_ok: impl FnMut(bool),
    mut send_reply: impl FnMut(&xarm::XarmReply) -> Result<()>,
    mut fail_reply: impl FnMut(u8),
    mut note_read_delivered: impl FnMut(&xart_store::Key),
) {
    if done.reply_bytes > 0 && write_ool(done.reply_bytes).is_err() {
        fail_reply(req.tag);
        return;
    }

    if done.reply.status == xarm::STATUS_OK && xarm::is_write(req.opcode) {
        note_write_ok(xars_closing);
    }

    if send_reply(&done.reply).is_ok() {
        if let Some(ref key) = done.read_key {
            note_read_delivered(key);
        }
    }
}

/// Decides whether a failed xARM reply transmission must be counted in
/// `diag/xarm_failures` and logged. Returns `(count_failure, log_warning)`.
fn xarm_send_error_action(reply_status: u8, send_err: bool, shutting_down: bool) -> (bool, bool) {
    if !send_err || shutting_down {
        return (false, false);
    }
    // `STATUS_FAILED` replies were already counted before transmission.
    (reply_status != xarm::STATUS_FAILED, true)
}

impl SepData {
    pub(crate) fn with_store<R>(&self, f: impl FnOnce(&mut xart_store::Store) -> R) -> Option<R> {
        let mut guard = self.store.lock();
        let store: &mut Option<xart_store::Store> = &mut guard;
        store.as_mut().map(f)
    }

    /// Whether the enclave's xART writes reach the store.
    pub(crate) fn xart_writable(&self) -> bool {
        self.with_store(|store| store.writes_enabled())
            .unwrap_or(false)
    }

    pub(crate) fn capture_refusal_logged(&self) -> &Atomic<bool> {
        &self.capture_refusal_logged
    }

    pub(crate) fn with_host_store<R>(&self, f: impl FnOnce(&mut store::Store) -> R) -> Option<R> {
        let mut guard = self.host_store.lock();
        let store: &mut Option<store::Store> = &mut guard;
        store.as_mut().map(f)
    }

    pub(crate) fn prepare_os_uuid(&self) {
        let hi = module_parameters::os_uuid_hi.value();
        let lo = module_parameters::os_uuid_lo.value();
        // Keep the existing lane on installed systems. The tested selector
        // never invents an identity or lets a profile override explicit params.
        match os_identity::select(hi, lo, dt::preboot_uuid) {
            os_identity::Selection::Explicit(uuid) => {
                self.xarm.lock().os_uuid = Some(uuid);
                diag::identity_source(diag::IdentitySource::Override);
                diag::os_identity(diag::OsIdentity::Explicit);
                dev_dbg!(self.dev, "xART: using explicit OS identity\n");
            }
            os_identity::Selection::Chosen(uuid) => {
                self.xarm.lock().os_uuid = Some(uuid);
                diag::identity_source(diag::IdentitySource::DeviceTree);
                diag::os_identity(diag::OsIdentity::Chosen);
                dev_dbg!(self.dev, "xART: using /chosen/apfs-preboot-uuid\n");
            }
            os_identity::Selection::Unavailable => {
                self.xarm.lock().os_uuid = None;
                diag::identity_source(diag::IdentitySource::Missing);
                diag::os_identity(diag::OsIdentity::Unavailable);
                dev_warn_ratelimited!(self.dev, "xART: /chosen/apfs-preboot-uuid is unavailable\n");
            }
        }
    }

    pub(crate) fn on_xarm(&self, msg: Message) {
        let req = crate::xarm::decode_xarm(&msg);

        if xarm::is_silent(req.opcode) {
            return;
        }

        // Hold `self.xarm` across the `ool_xarm.registered` read and the
        // `deferred_query` update (strict lock order `xarm -> ool_xarm`) so
        // `release_deferred_query()` cannot run between the check and the
        // store and strand `OP_QUERY_PROTECTED`.
        let action = {
            let mut xarm = self.xarm.lock();
            let ready = self.ool_xarm.lock().as_ref().is_some_and(|b| b.registered);
            decide_xarm_dispatch(&mut xarm, ready, xarm::needs_buffers(req.opcode), req.tag)
        };

        match action {
            XarmDispatch::Service => self.service_xarm(&req),
            XarmDispatch::Deferred => {}
            XarmDispatch::ReplyProtected(tag) => self.reply_protected_available(tag),
            XarmDispatch::Fail(tag) => self.fail_xarm(tag),
        }
    }

    fn service_xarm(&self, req: &crate::xarm::XarmRequest) {
        let deadline = boottime_ms().saturating_add(XARM_DMA_LAND_BUDGET_MS);
        let payload = match read_xarm_payload_with(
            req,
            deadline,
            OOL_WRITE_POLL_ATTEMPTS,
            |want| self.ool_await_written(&self.ool_xarm, 0, want),
            |want| {
                dma_mb(Read);
                self.ool_read(&self.ool_xarm, 0, want)
            },
            |want| self.ool_repoison(&self.ool_xarm, 0, want),
            boottime_ms,
            || self.shutting_down.load(Relaxed),
            || {
                kernel::time::delay::fsleep(kernel::time::Delta::from_millis(i64::from(
                    OOL_WRITE_POLL_MS,
                )));
            },
        ) {
            Ok(p) => p,
            Err(e) => {
                if e == EIO {
                    dev_warn_ratelimited!(
                        self.dev,
                        "xART: op 0x{:02x} ({} bytes) failed CRC after DMA landing retries\n",
                        req.opcode,
                        req.length
                    );
                }
                self.fail_xarm(req.tag);
                return;
            }
        };

        let mut staging = KVec::new();
        if staging.resize(OOL_SIZE_XARM, 0u8, GFP_KERNEL).is_err() {
            self.fail_xarm(req.tag);
            return;
        }

        let os_uuid = self.xarm.lock().os_uuid;
        let serviced = self.with_store(|store| {
            let done = xarm::service(
                req,
                &payload,
                &mut staging,
                store,
                PROTECTED_DATA_AVAILABLE,
                os_uuid,
            );
            (done, store.writes_enabled())
        });
        let Some((done, writable)) = serviced else {
            self.fail_xarm(req.tag);
            return;
        };

        if !writable
            && xarm::is_write(req.opcode)
            && done.reply.status != xarm::STATUS_OK
            && self.keystore_only.load(Relaxed)
        {
            self.keystore_write_refusals.fetch_add(1, Relaxed);
        }
        if !writable
            && xarm::is_write(req.opcode)
            && done.reply.status != xarm::STATUS_OK
            && !self.xart_refusal_logged.xchg(true, Relaxed)
        {
            dev_warn_ratelimited!(
                self.dev,
                "xART: refused the enclave's write (op 0x{:02x}): the store is open read-only (the key-store-only initrd phase, or a failed writable reopen)\n",
                req.opcode
            );
        }

        if module_parameters::xarm_trace.value() != 0 {
            dev_info!(
                self.dev,
                "xarm: op 0x{:02x} request_len {} reply_status 0x{:02x} reply_len {}\n",
                req.opcode,
                req.length,
                done.reply.status,
                done.reply.length
            );
        }

        finish_xarm_reply_with(
            req,
            &done,
            self.xars_is_closing(),
            |reply_bytes| self.ool_write(&self.ool_xarm, 0, &staging[..reply_bytes]),
            |closing| {
                self.xart_touches.fetch_add(1, Relaxed);
                if closing {
                    self.xars_shutdown_writes.fetch_add(1, Relaxed);
                }
            },
            |reply| self.send_xarm_reply(reply),
            |tag| self.fail_xarm(tag),
            |key| {
                self.with_store(|store| store.note_read_delivered(key));
            },
        );
    }

    fn reply_protected_available(&self, tag: u8) {
        let mut reply = crate::xarm::XarmReply {
            tag,
            status: xarm::STATUS_OK,
            length: 0,
            args: [0; 3],
        };
        reply.args[0] = u8::from(PROTECTED_DATA_AVAILABLE);
        let _ = self.send_xarm_reply(&reply);
    }

    fn fail_xarm(&self, tag: u8) {
        let _ = self.send_xarm_reply(&crate::xarm::XarmReply {
            tag,
            status: xarm::STATUS_FAILED,
            length: 0,
            args: [0; 3],
        });
    }

    fn send_xarm_reply(&self, reply: &crate::xarm::XarmReply) -> Result {
        if reply.status != xarm::STATUS_OK {
            self.xart_touches.fetch_add(1, Relaxed);
        }
        // Each of these used to fail the enclave's request without a trace.
        // Count them all and log the first, so a refusal is never silent.
        if reply.status == xarm::STATUS_FAILED && diag::xarm_failed() == 1 {
            dev_warn_ratelimited!(
                self.dev,
                "xART: answered a request (tag {:#04x}) with the failure status; diag/xarm_failures counts them\n",
                reply.tag
            );
        }
        let msg = crate::xarm::encode_xarm_reply(reply);
        let res = self.send_reply(msg);
        if let Err(e) = res {
            let (count_failure, log_warn) =
                xarm_send_error_action(reply.status, true, self.shutting_down.load(Relaxed));
            if count_failure {
                diag::xarm_failed();
            }
            if log_warn {
                dev_warn_ratelimited!(
                    self.dev,
                    "xART: failed to send reply (tag {:#04x}, status {:#04x}): {:?}\n",
                    reply.tag,
                    reply.status,
                    e
                );
            }
        }
        res
    }

    pub(crate) fn release_deferred_query(&self) {
        let tag = take_deferred_query(&mut self.xarm.lock());
        if let Some(tag) = tag {
            self.reply_protected_available(tag);
        }
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_xarm)]
mod tests {
    use super::*;

    fn req_with_crc(opcode: u8, tag: u8, payload: &[u8]) -> xarm::XarmRequest {
        let crc = store::crc16_ccitt_false(payload).to_le_bytes();
        xarm::XarmRequest {
            tag,
            opcode,
            length: payload.len() as u16,
            args: [0, crc[0], crc[1]],
        }
    }

    #[test]
    fn deferred_query_closes_boot_toctou_and_rejects_duplicates() {
        let mut state = XarmState::new();

        // Buffer-needing request before ready fails without modifying deferred_query.
        assert_eq!(
            decide_xarm_dispatch(&mut state, false, true, 0x11),
            XarmDispatch::Fail(0x11)
        );
        assert_eq!(state.deferred_query, None);

        // First OP_QUERY_PROTECTED before ready is deferred.
        assert_eq!(
            decide_xarm_dispatch(&mut state, false, false, 0x22),
            XarmDispatch::Deferred
        );
        assert_eq!(state.deferred_query, Some(0x22));

        // A second query while one is pending fails rather than stranding the first.
        assert_eq!(
            decide_xarm_dispatch(&mut state, false, false, 0x23),
            XarmDispatch::Fail(0x23)
        );
        assert_eq!(state.deferred_query, Some(0x22));

        // release_deferred_query() takes the deferred tag and marks release done.
        assert_eq!(take_deferred_query(&mut state), Some(0x22));
        assert_eq!(take_deferred_query(&mut state), None);

        // A query arriving after release_deferred_query() is never re-deferred
        // even if ready were momentarily false.
        assert_eq!(
            decide_xarm_dispatch(&mut state, false, false, 0x24),
            XarmDispatch::ReplyProtected(0x24)
        );
        assert_eq!(state.deferred_query, None);

        // Once ready is observed, all requests proceed to service_xarm().
        assert_eq!(
            decide_xarm_dispatch(&mut state, true, false, 0x25),
            XarmDispatch::Service
        );
        assert_eq!(
            decide_xarm_dispatch(&mut state, true, true, 0x26),
            XarmDispatch::Service
        );
    }

    #[test]
    fn read_xarm_payload_repoisons_on_every_path() -> Result {
        // Non-CRC session read: awaits, reads, and repoisons exact length.
        let req = xarm::XarmRequest {
            tag: 1,
            opcode: 0x05,
            length: 16,
            args: [0; 3],
        };
        let mut repoisoned = 0usize;
        let payload = read_xarm_payload_with(
            &req,
            1000,
            10,
            |want| want == 16,
            |want| {
                let mut v = KVec::new();
                v.resize(want, 0x42, GFP_KERNEL)?;
                Ok(v)
            },
            |want| repoisoned = want,
            || 0,
            || false,
            || {},
        )?;
        assert_eq!(payload.len(), 16);
        assert_eq!(repoisoned, 16);

        // Timeout in await_written still repoisons before failing.
        let mut repoisoned = 0usize;
        let err = read_xarm_payload_with(
            &req,
            1000,
            10,
            |_| false,
            |_| Ok(KVec::new()),
            |want| repoisoned = want,
            || 0,
            || false,
            || {},
        );
        assert_eq!(err.err(), Some(ETIMEDOUT));
        assert_eq!(repoisoned, 16);

        // Read error still repoisons before failing.
        let mut repoisoned = 0usize;
        let err = read_xarm_payload_with(
            &req,
            1000,
            10,
            |_| true,
            |_| Err(ENODEV),
            |want| repoisoned = want,
            || 0,
            || false,
            || {},
        );
        assert_eq!(err.err(), Some(ENODEV));
        assert_eq!(repoisoned, 16);

        // Zero-length request skips await/read/repoison.
        let zero_req = xarm::XarmRequest {
            tag: 2,
            opcode: xarm::OP_QUERY_PROTECTED,
            length: 0,
            args: [0; 3],
        };
        let touched = core::cell::Cell::new(false);
        let payload = read_xarm_payload_with(
            &zero_req,
            1000,
            10,
            |_| {
                touched.set(true);
                false
            },
            |_| {
                touched.set(true);
                Err(EINVAL)
            },
            |_| touched.set(true),
            || 0,
            || false,
            || {},
        )?;
        assert!(payload.is_empty());
        assert!(!touched.get());

        // Oversize request is rejected before touching OOL.
        let over_req = xarm::XarmRequest {
            tag: 3,
            opcode: XARM_OP_ROOT_WRITE,
            length: (OOL_SIZE_XARM + 1) as u16,
            args: [0; 3],
        };
        let touched = core::cell::Cell::new(false);
        let err = read_xarm_payload_with(
            &over_req,
            1000,
            10,
            |_| {
                touched.set(true);
                true
            },
            |_| {
                touched.set(true);
                Ok(KVec::new())
            },
            |_| touched.set(true),
            || 0,
            || false,
            || {},
        );
        assert_eq!(err.err(), Some(EINVAL));
        assert!(!touched.get());
        Ok(())
    }

    #[test]
    fn read_xarm_payload_retries_torn_crc_writes_before_repoison() -> Result {
        let full = [
            0x11u8, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee,
            0xff, 0x01, 0x02, 0x03, 0x04, 0x05,
        ];
        let mut torn = full;
        torn[18] = 0x5A;
        torn[19] = 0x5A;

        for opcode in [XARM_OP_ROOT_WRITE, XARM_OP_SESSION_WRITE] {
            let req = req_with_crc(opcode, 7, &full);
            let mut reads = 0u32;
            let mut sleeps = 0u32;
            let repoisons = core::cell::Cell::new(0u32);
            let mut repoison_len = 0usize;
            let got = read_xarm_payload_with(
                &req,
                200,
                10,
                |_| true,
                |want| {
                    assert_eq!(repoisons.get(), 0);
                    reads += 1;
                    let mut v = KVec::new();
                    if reads < 3 {
                        v.extend_from_slice(&torn[..want], GFP_KERNEL)?;
                    } else {
                        v.extend_from_slice(&full[..want], GFP_KERNEL)?;
                    }
                    Ok(v)
                },
                |want| {
                    repoisons.set(repoisons.get() + 1);
                    repoison_len = want;
                },
                || 10,
                || false,
                || sleeps += 1,
            )?;
            assert_eq!(got.as_slice(), &full);
            assert_eq!(reads, 3);
            assert_eq!(sleeps, 2);
            assert_eq!(repoisons.get(), 1);
            assert_eq!(repoison_len, full.len());
        }

        // Permanently corrupt CRC fails after budget expiry and still repoisons once.
        let req = req_with_crc(XARM_OP_ROOT_WRITE, 8, &full);
        let now = core::cell::Cell::new(0u64);
        let mut sleeps = 0u32;
        let mut repoisons = 0u32;
        let err = read_xarm_payload_with(
            &req,
            3,
            10,
            |_| true,
            |want| {
                let mut v = KVec::new();
                v.extend_from_slice(&torn[..want], GFP_KERNEL)?;
                Ok(v)
            },
            |_| repoisons += 1,
            || now.get(),
            || false,
            || {
                sleeps += 1;
                now.set(now.get() + 1);
            },
        );
        assert_eq!(err.err(), Some(EIO));
        assert_eq!(sleeps, 3);
        assert_eq!(repoisons, 1);

        // Short OP_SESSION_WRITE (< 16 bytes) skips CRC retry loop and repoisons immediately.
        let short_req = xarm::XarmRequest {
            tag: 9,
            opcode: XARM_OP_SESSION_WRITE,
            length: 8,
            args: [0, 0xff, 0xff],
        };
        let mut sleeps = 0u32;
        let mut repoisons = 0u32;
        let got = read_xarm_payload_with(
            &short_req,
            200,
            10,
            |_| true,
            |want| {
                let mut v = KVec::new();
                v.resize(want, 0x33, GFP_KERNEL)?;
                Ok(v)
            },
            |_| repoisons += 1,
            || 0,
            || false,
            || sleeps += 1,
        )?;
        assert_eq!(got.len(), 8);
        assert_eq!(sleeps, 0);
        assert_eq!(repoisons, 1);
        Ok(())
    }

    #[test]
    fn finish_xarm_reply_accounts_writes_only_after_ool_write() {
        let write_req = xarm::XarmRequest {
            tag: 0x41,
            opcode: XARM_OP_ROOT_WRITE,
            length: 16,
            args: [0; 3],
        };
        let write_done = xarm::Serviced {
            reply: xarm::XarmReply {
                tag: 0x41,
                status: xarm::STATUS_OK,
                length: 4,
                args: [0; 3],
            },
            reply_bytes: 4,
            read_key: None,
        };

        // ool_write failure on a write op must NOT count xart_touches twice or
        // increment xars_shutdown_writes.
        let touches = core::cell::Cell::new(0u32);
        let shutdown_writes = core::cell::Cell::new(0u32);
        let failed = core::cell::Cell::new(false);
        let sent_ok = core::cell::Cell::new(false);
        finish_xarm_reply_with(
            &write_req,
            &write_done,
            true,
            |_| Err(ENOSPC),
            |closing| {
                touches.set(touches.get() + 1);
                if closing {
                    shutdown_writes.set(shutdown_writes.get() + 1);
                }
            },
            |_| {
                sent_ok.set(true);
                Ok(())
            },
            |_| {
                failed.set(true);
                // fail_xarm() routes through send_xarm_reply(STATUS_FAILED),
                // which increments xart_touches once.
                touches.set(touches.get() + 1);
            },
            |_| {},
        );
        assert!(failed.get());
        assert!(!sent_ok.get());
        assert_eq!(touches.get(), 1);
        assert_eq!(shutdown_writes.get(), 0);

        // Successful ool_write on a write op during xars close counts both once.
        let touches = core::cell::Cell::new(0u32);
        let shutdown_writes = core::cell::Cell::new(0u32);
        let sent_ok = core::cell::Cell::new(false);
        finish_xarm_reply_with(
            &write_req,
            &write_done,
            true,
            |n| {
                assert_eq!(n, 4);
                Ok(())
            },
            |closing| {
                touches.set(touches.get() + 1);
                if closing {
                    shutdown_writes.set(shutdown_writes.get() + 1);
                }
            },
            |reply| {
                assert_eq!(reply.status, xarm::STATUS_OK);
                sent_ok.set(true);
                Ok(())
            },
            |_| panic!("unexpected fail_reply"),
            |_| {},
        );
        assert!(sent_ok.get());
        assert_eq!(touches.get(), 1);
        assert_eq!(shutdown_writes.get(), 1);

        // Read op with ool_write failure must not mark read delivered.
        let read_req = xarm::XarmRequest {
            tag: 0x42,
            opcode: 0x05,
            length: 16,
            args: [0; 3],
        };
        let read_done = xarm::Serviced {
            reply: xarm::XarmReply {
                tag: 0x42,
                status: xarm::STATUS_OK,
                length: 16,
                args: [0; 3],
            },
            reply_bytes: 16,
            read_key: Some(xart_store::Key::root(1)),
        };
        let delivered = core::cell::Cell::new(false);
        let failed = core::cell::Cell::new(false);
        finish_xarm_reply_with(
            &read_req,
            &read_done,
            false,
            |_| Err(ENOSPC),
            |_| panic!("read op should not note write"),
            |_| panic!("unexpected send_reply"),
            |_| failed.set(true),
            |_| delivered.set(true),
        );
        assert!(failed.get());
        assert!(!delivered.get());
    }

    #[test]
    fn xarm_send_error_is_accounted_outside_shutdown() {
        // Non-shutdown transport failure on a normal reply must both count and warn.
        assert_eq!(
            xarm_send_error_action(xarm::STATUS_OK, true, false),
            (true, true)
        );
        // STATUS_FAILED was already counted before send, but still logs a warning.
        assert_eq!(
            xarm_send_error_action(xarm::STATUS_FAILED, true, false),
            (false, true)
        );
        // Shutdown errors or successful sends do not count or warn.
        assert_eq!(
            xarm_send_error_action(xarm::STATUS_OK, true, true),
            (false, false)
        );
        assert_eq!(
            xarm_send_error_action(xarm::STATUS_OK, false, false),
            (false, false)
        );
    }
}
