// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! SCRD credential endpoint (`EP_SCRD`) transport, passcode-validated contexts,
//! cold-match credentials, and unlock policy evaluations.

use kernel::{
    prelude::*,
    soc::apple::mailbox::Message,
    sync::{atomic::Relaxed, CondVarTimeoutResult},
    time,
};

use crate::{
    boottime_ms, image, keybag, proto, scrd, OolPair, Secret, SepData, SBIO_PROBE_USER_ID,
};

const SCRD_MAX_CAPTURE: usize = 8;
pub(crate) const SCRD_TIMEOUT_MS: time::Msecs = 2000;

fn scrd_remaining_ms(deadline_ms: u64, now_ms: u64) -> time::Msecs {
    let rem = deadline_ms.saturating_sub(now_ms);
    rem.min(u64::from(time::Msecs::MAX)) as time::Msecs
}

/// RAII owner of a tracked enclave ACM context handle during setup.
///
/// Unless disarmed via [`Self::into_inner`], dropping deletes the handle from
/// the enclave and volatile-wipes its bytes from the stack.
struct TrackedHandle<F: FnOnce(&[u8; scrd::SCRD_ACM_HANDLE_LEN])> {
    handle: [u8; scrd::SCRD_ACM_HANDLE_LEN],
    cleanup: Option<F>,
}

impl<F: FnOnce(&[u8; scrd::SCRD_ACM_HANDLE_LEN])> TrackedHandle<F> {
    fn new(handle: [u8; scrd::SCRD_ACM_HANDLE_LEN], cleanup: F) -> Self {
        Self {
            handle,
            cleanup: Some(cleanup),
        }
    }

    fn as_bytes(&self) -> &[u8; scrd::SCRD_ACM_HANDLE_LEN] {
        &self.handle
    }

    fn into_inner(mut self) -> [u8; scrd::SCRD_ACM_HANDLE_LEN] {
        self.cleanup = None;
        let out = self.handle;
        image::wipe(&mut self.handle);
        out
    }
}

impl<F: FnOnce(&[u8; scrd::SCRD_ACM_HANDLE_LEN])> Drop for TrackedHandle<F> {
    fn drop(&mut self) {
        if let Some(cleanup) = self.cleanup.take() {
            cleanup(&self.handle);
        }
        image::wipe(&mut self.handle);
    }
}

#[allow(clippy::too_many_arguments)]
fn scrd_transact_with(
    request: u8,
    payload: &[u8],
    timeout_ms: time::Msecs,
    mut has_unanswered: impl FnMut() -> bool,
    mut zero_buffers: impl FnMut() -> Result<()>,
    mut write_ool: impl FnMut(&[u8]) -> Result<()>,
    mut arm: impl FnMut(u8),
    mut send: impl FnMut(Message) -> Result<()>,
    mut disarm_clean: impl FnMut(),
    mut wait_once: impl FnMut(time::Msecs, usize),
    mut next_captured: impl FnMut(usize) -> Option<Message>,
    mut disarm_or_abandon: impl FnMut(usize) -> Option<Message>,
    mut read_ool: impl FnMut(usize) -> Result<KVec<u8>>,
    mut now_ms: impl FnMut() -> u64,
) -> Option<(scrd::ScrdReply, KVec<u8>)> {
    if u16::try_from(payload.len()).is_err() {
        return None;
    }
    if has_unanswered() {
        return None;
    }
    if zero_buffers().is_err() {
        return None;
    }
    if !payload.is_empty() && write_ool(payload).is_err() {
        let _ = zero_buffers();
        return None;
    }

    let msg = scrd::encode_scrd(request, payload.len());
    arm(request);
    if send(msg).is_err() {
        disarm_clean();
        let _ = zero_buffers();
        return None;
    }

    let deadline_ms = now_ms().saturating_add(u64::from(timeout_ms));
    let mut examined = 0usize;
    let correlating = loop {
        let rem_ms = scrd_remaining_ms(deadline_ms, now_ms());
        if rem_ms > 0 {
            wait_once(rem_ms, examined + 1);
        }
        let next = next_captured(examined);
        let Some(candidate) = next else { break None };
        examined += 1;
        let decoded = scrd::decode_scrd_reply(&candidate);
        if decoded.request == request {
            break Some(candidate);
        }
        if examined >= SCRD_MAX_CAPTURE {
            break None;
        }
    };

    let raw = match correlating {
        Some(m) => {
            disarm_clean();
            m
        }
        None => {
            // The request was rung and no reply arrived before timeout or
            // shutdown: disarm_or_abandon() records it as unanswered if no
            // reply raced in. Leave both OOL buffers untouched while the
            // enclave may still read inbound or write outbound; on_scrd()
            // wipes them once the late reply arrives.
            let Some(m) = disarm_or_abandon(examined) else {
                return None;
            };
            m
        }
    };
    let reply = scrd::decode_scrd_reply(&raw);
    let response = if reply.response_size > 0 {
        match read_ool(usize::from(reply.response_size)) {
            Ok(bytes) => bytes,
            Err(_) => {
                let _ = zero_buffers();
                return None;
            }
        }
    } else {
        KVec::new()
    };
    let _ = zero_buffers();
    Some((reply, response))
}

/// Appends a live cold-match ACM handle to `contexts`. When the backing
/// buffer must grow, allocates a fresh buffer, copies existing handles plus
/// `handle` into it, and volatile-wipes every handle in the replaced buffer
/// before returning it so live ACM handles never linger in freed slab memory.
fn push_cold_match_handle_retiring(
    contexts: &mut KVec<[u8; scrd::SCRD_ACM_HANDLE_LEN]>,
    mut handle: [u8; scrd::SCRD_ACM_HANDLE_LEN],
) -> core::result::Result<(usize, Option<KVec<[u8; scrd::SCRD_ACM_HANDLE_LEN]>>), usize> {
    if contexts.len() < contexts.capacity() {
        let pushed = contexts.push(handle, GFP_KERNEL).is_ok();
        image::wipe(&mut handle);
        if !pushed {
            return Err(contexts.len());
        }
        return Ok((contexts.len(), None));
    }
    let Some(needed) = contexts.len().checked_add(1) else {
        image::wipe(&mut handle);
        return Err(contexts.len());
    };
    let max_elems = (isize::MAX as usize) / scrd::SCRD_ACM_HANDLE_LEN;
    let next_cap = match contexts.capacity().checked_mul(2) {
        Some(doubled) if doubled >= needed && doubled <= max_elems => doubled,
        _ => needed,
    };
    let mut next = match KVec::with_capacity(next_cap, GFP_KERNEL) {
        Ok(v) => v,
        Err(_) => {
            image::wipe(&mut handle);
            return Err(contexts.len());
        }
    };
    for existing in contexts.iter() {
        if next.push(*existing, GFP_KERNEL).is_err() {
            for entry in next.iter_mut() {
                image::wipe(entry);
            }
            image::wipe(&mut handle);
            return Err(contexts.len());
        }
    }
    if next.push(handle, GFP_KERNEL).is_err() {
        for entry in next.iter_mut() {
            image::wipe(entry);
        }
        image::wipe(&mut handle);
        return Err(contexts.len());
    }
    image::wipe(&mut handle);
    let mut old = core::mem::replace(contexts, next);
    for entry in old.iter_mut() {
        image::wipe(entry);
    }
    Ok((contexts.len(), Some(old)))
}

fn push_cold_match_handle_wiped(
    contexts: &mut KVec<[u8; scrd::SCRD_ACM_HANDLE_LEN]>,
    handle: [u8; scrd::SCRD_ACM_HANDLE_LEN],
) -> core::result::Result<usize, usize> {
    let (len, old) = push_cold_match_handle_retiring(contexts, handle)?;
    drop(old);
    Ok(len)
}

fn store_cold_match_handle_with(
    handle: &mut [u8; scrd::SCRD_ACM_HANDLE_LEN],
    push: impl FnOnce([u8; scrd::SCRD_ACM_HANDLE_LEN]) -> core::result::Result<usize, usize>,
    delete: impl FnOnce(&[u8; scrd::SCRD_ACM_HANDLE_LEN]),
) -> (bool, usize) {
    match push(*handle) {
        Ok(live) => {
            image::wipe(handle);
            (true, live)
        }
        Err(live) => {
            delete(handle);
            image::wipe(handle);
            (false, live)
        }
    }
}

fn retire_cold_match_handles_with(
    handles: &mut [[u8; scrd::SCRD_ACM_HANDLE_LEN]],
    mut delete: impl FnMut(&[u8; scrd::SCRD_ACM_HANDLE_LEN]) -> bool,
) -> (usize, usize) {
    let (mut deleted, mut refused) = (0usize, 0usize);
    for handle in handles.iter_mut() {
        if delete(handle) {
            deleted += 1;
        } else {
            refused += 1;
        }
        image::wipe(handle);
    }
    (deleted, refused)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ScrdRxAction {
    Wake,
    LateAnswer { request: u8 },
    Ignored,
}

pub(crate) struct ScrdProbe {
    active: bool,
    expected_request: u8,
    correlating: Option<Message>,
    captured: [Message; SCRD_MAX_CAPTURE],
    captured_len: usize,
    /// Request type of an exchange that timed out or aborted while in flight.
    /// While `Some`, the enclave may still be reading `inbound` or writing
    /// `outbound`, so no new exchange may start and neither OOL buffer may be
    /// touched; `on_scrd()` wipes both buffers and clears this once the late
    /// reply arrives.
    unanswered: Option<u8>,
}

impl ScrdProbe {
    pub(crate) fn new() -> Self {
        ScrdProbe {
            active: false,
            expected_request: 0,
            correlating: None,
            captured: [Message { msg0: 0, msg1: 0 }; SCRD_MAX_CAPTURE],
            captured_len: 0,
            unanswered: None,
        }
    }

    fn has_unanswered(&self) -> bool {
        self.unanswered.is_some()
    }

    fn arm(&mut self, request: u8) {
        self.captured_len = 0;
        self.correlating = None;
        self.expected_request = request;
        self.active = true;
    }

    fn disarm_clean(&mut self) {
        self.active = false;
        self.correlating = None;
        self.captured_len = 0;
    }

    fn captured_get(&self, idx: usize) -> Option<Message> {
        (idx < self.captured_len).then(|| self.captured[idx])
    }

    fn disarm_or_abandon(&mut self, examined: usize, request: u8) -> Option<Message> {
        self.active = false;
        let len = self.captured_len;
        self.captured_len = 0;
        if let Some(m) = self.correlating.take() {
            return Some(m);
        }
        if let Some(m) = self.captured[..len]
            .iter()
            .skip(examined)
            .copied()
            .find(|m| scrd::decode_scrd_reply(m).request == request)
        {
            return Some(m);
        }
        self.unanswered = Some(request);
        None
    }

    fn handle_rx(&mut self, msg: Message, zero_buffers: impl FnOnce()) -> ScrdRxAction {
        if self.active {
            if scrd::decode_scrd_reply(&msg).request == self.expected_request
                && self.correlating.is_none()
            {
                self.correlating = Some(msg);
            }
            if self.captured_len < SCRD_MAX_CAPTURE {
                self.captured[self.captured_len] = msg;
                self.captured_len += 1;
            }
            return ScrdRxAction::Wake;
        }

        let reply = scrd::decode_scrd_reply(&msg);
        if self.unanswered == Some(reply.request) {
            zero_buffers();
            self.unanswered = None;
            return ScrdRxAction::LateAnswer {
                request: reply.request,
            };
        }

        ScrdRxAction::Ignored
    }
}

impl SepData {
    pub(crate) fn on_scrd(&self, msg: Message) {
        let action = {
            let mut probe = self.scrd_probe.lock();
            probe.handle_rx(msg, || {
                let _ = self.scrd_zero_buffers();
            })
        };
        match action {
            ScrdRxAction::Wake => self.scrd_wq.notify_all(),
            ScrdRxAction::LateAnswer { request } => {
                dev_warn_ratelimited!(
                    self.dev,
                    "scrd: late answer for request {:#x}; buffers wiped\n",
                    request
                );
            }
            ScrdRxAction::Ignored => {}
        }
    }

    fn scrd_arm(&self, request: u8) {
        self.scrd_probe.lock().arm(request);
    }

    fn scrd_disarm_clean(&self) {
        self.scrd_probe.lock().disarm_clean();
    }

    fn scrd_wait(&self, ms: time::Msecs, until: usize) {
        let mut remaining = time::msecs_to_jiffies(ms);
        let mut guard = self.scrd_probe.lock();
        loop {
            if self.shutting_down.load(Relaxed)
                || guard.correlating.is_some()
                || guard.captured_len >= until
                || remaining == 0
            {
                return;
            }
            // A reply wait sleeps uninterruptibly: with a signal pending an
            // interruptible wait returns at once with the time left unchanged,
            // so this loop would spin until the reply came, or forever.
            match self.scrd_wq.wait_timeout(&mut guard, remaining) {
                CondVarTimeoutResult::Woken { jiffies } => remaining = jiffies,
                CondVarTimeoutResult::Signal { .. } => remaining = 0,
                CondVarTimeoutResult::Timeout => remaining = 0,
            }
        }
    }

    fn scrd_zero_buffers(&self) -> Result<()> {
        let mut guard = self.ool_scrd.lock();
        let pair: &mut Option<OolPair> = &mut guard;
        let buffers = pair.as_mut().ok_or(ENODEV)?;
        // SAFETY: nothing is outstanding on this endpoint here; the enclave
        // touches these only between a request going out and its reply, and the
        // driver is the only other accessor.
        unsafe {
            image::wipe(&mut buffers.inbound.as_mut()[..buffers.allocated]);
            image::wipe(&mut buffers.outbound.as_mut()[..buffers.allocated]);
        }
        Ok(())
    }

    pub(crate) fn scrd_transact(
        &self,
        _name: &'static CStr,
        request: u8,
        payload: &[u8],
        timeout_ms: time::Msecs,
    ) -> Option<(crate::scrd::ScrdReply, KVec<u8>)> {
        let _exchange = self.scrd_exchange_lock.lock();
        if !self.scrd_ensure_ready_locked() {
            return None;
        }
        scrd_transact_with(
            request,
            payload,
            timeout_ms,
            || {
                let unanswered = self.scrd_probe.lock().has_unanswered();
                if unanswered {
                    dev_warn_ratelimited!(
                        self.dev,
                        "scrd: refusing request {:#x} while an earlier request is unanswered\n",
                        request
                    );
                }
                unanswered
            },
            || self.scrd_zero_buffers(),
            |bytes| self.ool_write(&self.ool_scrd, 0, bytes),
            |req| self.scrd_arm(req),
            |msg| self.send(msg),
            || self.scrd_disarm_clean(),
            |ms, until| self.scrd_wait(ms, until),
            |idx| {
                let probe = self.scrd_probe.lock();
                probe.correlating.or_else(|| probe.captured_get(idx))
            },
            |examined| self.scrd_probe.lock().disarm_or_abandon(examined, request),
            |len| {
                self.ool_read(&self.ool_scrd, 0, len).inspect_err(|e| {
                    dev_warn_ratelimited!(
                        self.dev,
                        "scrd: reading {} response bytes failed ({:?})\n",
                        len,
                        e
                    );
                })
            },
            boottime_ms,
        )
    }

    fn scrd_ensure_ready_locked(&self) -> bool {
        if self.ool_registered(&self.ool_scrd) {
            return true;
        }
        if !self.endpoint_present(proto::EP_SCRD) {
            return false;
        }
        self.register_ool(&self.ool_scrd).is_ok()
    }

    pub(crate) fn scrd_ready(&self) -> bool {
        let _exchange = self.scrd_exchange_lock.lock();
        self.scrd_ensure_ready_locked()
    }

    pub(crate) fn scrd_command(&self, cmd: &crate::scrd::ScrdCommand) -> Option<(i32, KVec<u8>)> {
        let (reply, out) =
            self.scrd_transact(cmd.name(), cmd.request(), cmd.payload(), SCRD_TIMEOUT_MS)?;
        Some((reply.status, out))
    }

    pub(crate) fn establish_passcode_validated_context(
        &self,
        user: crate::sbio::UserId,
    ) -> Option<[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]> {
        if !self.scrd_ready() {
            dev_err_ratelimited!(self.dev, "enrol: SCRD endpoint is not ready\n");
            return None;
        }

        let (special, secret) = {
            let guard = self.enrol_material.lock();
            let material = guard.as_ref()?;
            let mut copy = KVec::new();
            copy.extend_from_slice(&material.secret, GFP_KERNEL).ok()?;
            (material.special, Secret(copy))
        };

        let Some((status, _)) = self.scrd_command(&crate::scrd::scrd_initialize()) else {
            dev_err_ratelimited!(self.dev, "enrol: SCRD initialize did not answer\n");
            return None;
        };
        if status != 0 {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SCRD initialize refused (status {})\n",
                status
            );
            return None;
        }

        let Some((status, mut out)) =
            self.scrd_command(&crate::scrd::scrd_context_create_tracked(user.value()))
        else {
            dev_err_ratelimited!(self.dev, "enrol: SCRD context create did not answer\n");
            return None;
        };
        let out_len = out.len();
        let created = crate::scrd::tracked_create_reference(&out).filter(|_| status == 0);
        image::wipe(&mut out);
        let Some(mut raw_handle) = created else {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SCRD context create failed (status {}, {} reply bytes)\n",
                status,
                out_len
            );
            return None;
        };
        let acm_handle = TrackedHandle::new(raw_handle, |h| self.close_unlock_evaluation(h));
        image::wipe(&mut raw_handle);

        let Some((status, _)) = self.scrd_command(&crate::scrd::scrd_context_externalize(
            acm_handle.as_bytes(),
        )) else {
            dev_err_ratelimited!(self.dev, "enrol: SCRD context externalize did not answer\n");
            return None;
        };
        if status != 0 {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SCRD context externalize refused (status {})\n",
                status
            );
            return None;
        }

        let Some(out) =
            self.sks_send(self.sks_req_verify_secret(special, &secret, acm_handle.as_bytes()))
        else {
            dev_err_ratelimited!(self.dev, "enrol: SKS verify-secret did not answer\n");
            return None;
        };
        if out.reply.status != 0 {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SKS verify-secret refused (status {})\n",
                out.reply.status
            );
            return None;
        }

        let Some((status, mut out)) = self.scrd_command(
            &crate::scrd::scrd_verify_touchid_enrollment(acm_handle.as_bytes()),
        ) else {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SCRD Touch ID policy check did not answer\n"
            );
            return None;
        };
        let satisfied = out.len() >= 4 && u32::from_le_bytes([out[0], out[1], out[2], out[3]]) != 0;
        image::wipe(&mut out);
        if status != 0 || !satisfied {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SCRD Touch ID policy rejected (status {}, satisfied {})\n",
                status,
                satisfied
            );
            return None;
        }

        Some(acm_handle.into_inner())
    }

    pub(crate) fn establish_scrd_match_context(&self, user: crate::sbio::UserId) -> bool {
        if !self.scrd_ready() {
            return false;
        }
        let Some(du) = crate::sks::DesignateUser::new(SBIO_PROBE_USER_ID) else {
            return false;
        };
        let special = du.special_handle();
        let stored = match keybag::read(keybag::Slot::Identity) {
            Ok(keybag::State::Present(s)) => s,
            _ => {
                return false;
            }
        };

        let established = (|| -> Option<[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]> {
            let (status, _) = self.scrd_command(&crate::scrd::scrd_initialize())?;
            if status != 0 {
                return None;
            }
            let (status, mut out) =
                self.scrd_command(&crate::scrd::scrd_context_create_tracked(user.value()))?;
            let created = crate::scrd::tracked_create_reference(&out).filter(|_| status == 0);
            image::wipe(&mut out);
            let mut raw_handle = created?;
            let acm_handle = TrackedHandle::new(raw_handle, |h| self.close_unlock_evaluation(h));
            image::wipe(&mut raw_handle);
            let (status, _) = self.scrd_command(&crate::scrd::scrd_context_externalize(
                acm_handle.as_bytes(),
            ))?;
            if status != 0 {
                return None;
            }
            let out = self.sks_send(self.sks_req_verify_secret(
                special,
                stored.secret(),
                acm_handle.as_bytes(),
            ))?;
            if out.reply.status != 0 {
                return None;
            }
            let (status, mut out) = self.scrd_command(
                &crate::scrd::scrd_verify_touchid_enrollment(acm_handle.as_bytes()),
            )?;
            let satisfied =
                out.len() >= 4 && u32::from_le_bytes([out[0], out[1], out[2], out[3]]) != 0;
            image::wipe(&mut out);
            if status != 0 || !satisfied {
                return None;
            }
            Some(acm_handle.into_inner())
        })();
        let (ok, live) = match established {
            Some(mut handle) => store_cold_match_handle_with(
                &mut handle,
                |h| {
                    let mut contexts = self.cold_match_contexts.lock();
                    push_cold_match_handle_wiped(&mut contexts, h)
                },
                |h| {
                    dev_warn_ratelimited!(
                        self.dev,
                        "scrd: could not track the new cold-match credential\n"
                    );
                    self.close_unlock_evaluation(h);
                },
            ),
            None => (false, self.cold_match_contexts.lock().len()),
        };
        dev_dbg!(
            self.dev,
            "scrd: cold-match credential established {} ({} live)\n",
            ok,
            live
        );
        ok
    }

    /// Deletes every cold-match credential this boot set up. Returns how many
    /// the enclave deleted and how many it refused. Logs counts only.
    pub(crate) fn retire_cold_match_contexts(&self) -> (usize, usize) {
        let mut old = core::mem::replace(&mut *self.cold_match_contexts.lock(), KVec::new());
        let (deleted, refused) = retire_cold_match_handles_with(&mut old, |handle| {
            match self.scrd_command(&crate::scrd::scrd_context_delete(handle)) {
                Some((0, _)) => true,
                other => {
                    dev_warn_ratelimited!(
                        self.dev,
                        "scrd: deleting a cold-match credential answered {:?}\n",
                        other.map(|(status, _)| status)
                    );
                    false
                }
            }
        });
        dev_info_ratelimited!(
            self.dev,
            "scrd: retired {} cold-match credential(s), {} refused\n",
            deleted,
            refused
        );
        (deleted, refused)
    }

    /// Opens the evaluation one verify matches under: a fresh tracked
    /// context for `user`, externalised, whose unlock policy preflight leaves
    /// exactly a biometric match outstanding. The context is not satisfied in
    /// advance; the match satisfies it. Logs metadata only.
    pub(crate) fn open_unlock_evaluation(
        &self,
        user: crate::sbio::UserId,
    ) -> Option<[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]> {
        if !self.scrd_ready() {
            dev_err_ratelimited!(self.dev, "scrd: unlock evaluation: endpoint not ready\n");
            return None;
        }
        let (status, _) = self.scrd_command(&crate::scrd::scrd_initialize())?;
        if status != 0 {
            dev_err_ratelimited!(
                self.dev,
                "scrd: unlock evaluation: initialize answered {}\n",
                status
            );
            return None;
        }
        let (status, mut out) =
            self.scrd_command(&crate::scrd::scrd_context_create_tracked(user.value()))?;
        let out_len = out.len();
        let created = crate::scrd::tracked_create_reference(&out).filter(|_| status == 0);
        image::wipe(&mut out);
        let Some(mut raw_handle) = created else {
            dev_err_ratelimited!(
                self.dev,
                "scrd: unlock evaluation: tracked create answered {} with {} reply bytes\n",
                status,
                out_len
            );
            return None;
        };
        let handle = TrackedHandle::new(raw_handle, |h| self.close_unlock_evaluation(h));
        image::wipe(&mut raw_handle);
        let opened = (|| -> Option<()> {
            let (status, _) =
                self.scrd_command(&crate::scrd::scrd_context_externalize(handle.as_bytes()))?;
            if status != 0 {
                dev_err_ratelimited!(
                    self.dev,
                    "scrd: unlock evaluation: externalize answered {}\n",
                    status
                );
                return None;
            }
            let cmd = crate::scrd::scrd_verify_unlock_policy(handle.as_bytes(), user.value(), true);
            let request_len = cmd.payload().len();
            let (status, mut out) = self.scrd_command(&cmd)?;
            let out_len = out.len();
            let answer = crate::scrd::parse_policy_answer(&out);
            image::wipe(&mut out);
            let generation = self.match_context_generation.load(Relaxed).wrapping_add(1);
            match answer {
                Some(a) => dev_dbg!(
                    self.dev,
                    "scrd: unlock preflight: policy device-owner-biometry, user {}, request {:#x}, parameters 1, status {}, satisfied {}, requirement {:?}, generation {}\n",
                    user.value(),
                    request_len,
                    status,
                    a.satisfied,
                    a.requirement,
                    generation
                ),
                None => dev_err_ratelimited!(
                    self.dev,
                    "scrd: unlock preflight: status {}, malformed answer of {} bytes\n",
                    status,
                    out_len
                ),
            }
            let a = answer?;
            // A biometric match must be outstanding. Flags bit 0 is opaque
            // mechanism metadata the backend may set; nothing else may be.
            let admitted = matches!(
                a.requirement,
                Some((ty, 1, flags))
                    if ty == crate::scrd::SCRD_REQUIREMENT_BIOMETRY_MATCHED && flags & !1 == 0
            );
            if status != 0 || a.satisfied || !admitted {
                return None;
            }
            if a.requirement.is_some_and(|(_, _, flags)| flags & 1 != 0) {
                dev_dbg!(
                    self.dev,
                    "scrd: unlock preflight: requirement carries acm-mechanism-bit0\n"
                );
            }
            Some(())
        })();
        opened?;
        self.match_context_generation.fetch_add(1, Relaxed);
        Some(handle.into_inner())
    }

    /// The final, non-preflight unlock policy after an enrolled match. Only a
    /// satisfied answer completes the evaluation.
    pub(crate) fn complete_unlock_evaluation(
        &self,
        handle: &[u8; crate::scrd::SCRD_ACM_HANDLE_LEN],
        user: crate::sbio::UserId,
    ) -> bool {
        let answer = self
            .scrd_command(&crate::scrd::scrd_verify_unlock_policy(
                handle,
                user.value(),
                false,
            ))
            .map(|(status, mut out)| {
                let parsed = crate::scrd::parse_policy_answer(&out);
                image::wipe(&mut out);
                (status, parsed)
            });
        let satisfied = matches!(answer, Some((0, Some(a))) if a.satisfied);
        dev_info_ratelimited!(
            self.dev,
            "scrd: unlock policy after the match: satisfied {}, generation {}\n",
            satisfied,
            self.match_context_generation.load(Relaxed)
        );
        satisfied
    }

    pub(crate) fn close_unlock_evaluation(&self, handle: &[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]) {
        let _ = self.delete_unlock_evaluation(handle);
    }

    pub(crate) fn delete_unlock_evaluation(
        &self,
        handle: &[u8; crate::scrd::SCRD_ACM_HANDLE_LEN],
    ) -> Result<()> {
        match self.scrd_command(&crate::scrd::scrd_context_delete(handle)) {
            Some((0, _)) => Ok(()),
            other => {
                dev_warn_ratelimited!(
                    self.dev,
                    "scrd: deleting the unlock evaluation answered {:?}\n",
                    other.map(|(status, _)| status)
                );
                Err(EIO)
            }
        }
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_scrd)]
mod tests {
    use super::*;

    fn reply_msg(request: u8, response_size: u16, status: i32) -> Message {
        let sz = response_size.to_le_bytes();
        let st = status.to_le_bytes();
        Message {
            msg0: u64::from_le_bytes([
                proto::EP_SCRD,
                request,
                sz[0],
                sz[1],
                st[0],
                st[1],
                st[2],
                st[3],
            ]),
            msg1: 0,
        }
    }

    #[test]
    fn scrd_transact_enforces_u16_len_and_propagates_ool_read_error() -> Result {
        // Payload larger than u16::MAX must be rejected before zeroing or writing OOL.
        let mut huge = KVec::new();
        huge.resize(usize::from(u16::MAX) + 1, 0xaa, GFP_KERNEL)?;
        let touched = core::cell::Cell::new(false);
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            &huge,
            SCRD_TIMEOUT_MS,
            || {
                touched.set(true);
                false
            },
            || {
                touched.set(true);
                Ok(())
            },
            |_| {
                touched.set(true);
                Ok(())
            },
            |_| touched.set(true),
            |_| {
                touched.set(true);
                Ok(())
            },
            || touched.set(true),
            |_, _| touched.set(true),
            |_| None,
            |_| None,
            |_| Ok(KVec::new()),
            || 0,
        );
        assert!(res.is_none());
        assert!(!touched.get());

        // ool_write error must wipe buffers before returning None.
        let zeros = core::cell::Cell::new(0u32);
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"secret",
            SCRD_TIMEOUT_MS,
            || false,
            || {
                zeros.set(zeros.get() + 1);
                Ok(())
            },
            |_| Err(ENOSPC),
            |_| {},
            |_| panic!("unexpected send"),
            || {},
            |_, _| {},
            |_| None,
            |_| None,
            |_| Ok(KVec::new()),
            || 0,
        );
        assert!(res.is_none());
        assert_eq!(zeros.get(), 2);

        // send error must disarm cleanly and wipe buffers before returning None.
        let zeros = core::cell::Cell::new(0u32);
        let disarmed = core::cell::Cell::new(false);
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"secret",
            SCRD_TIMEOUT_MS,
            || false,
            || {
                zeros.set(zeros.get() + 1);
                Ok(())
            },
            |_| Ok(()),
            |_| {},
            |_| Err(EIO),
            || disarmed.set(true),
            |_, _| {},
            |_| None,
            |_| panic!("unexpected abandon on send error"),
            |_| Ok(KVec::new()),
            || 0,
        );
        assert!(res.is_none());
        assert!(disarmed.get());
        assert_eq!(zeros.get(), 2);

        // ool_read error when response_size > 0 must fail (return None) and wipe buffers.
        let zeros = core::cell::Cell::new(0u32);
        let ok_reply = reply_msg(scrd::SCRD_REQUEST_COMMAND, 21, 0);
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"req",
            SCRD_TIMEOUT_MS,
            || false,
            || {
                zeros.set(zeros.get() + 1);
                Ok(())
            },
            |_| Ok(()),
            |_| {},
            |_| Ok(()),
            || {},
            |_, _| {},
            |idx| (idx == 0).then_some(ok_reply),
            |_| None,
            |_| Err(EINVAL),
            || 0,
        );
        assert!(res.is_none());
        assert_eq!(zeros.get(), 2);

        // Successful reply reads OOL bytes and wipes buffers afterwards.
        let zeros = core::cell::Cell::new(0u32);
        let read_before_wipe = core::cell::Cell::new(false);
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"req",
            SCRD_TIMEOUT_MS,
            || false,
            || {
                zeros.set(zeros.get() + 1);
                Ok(())
            },
            |_| Ok(()),
            |_| {},
            |_| Ok(()),
            || {},
            |_, _| {},
            |idx| (idx == 0).then_some(ok_reply),
            |_| None,
            |len| {
                read_before_wipe.set(zeros.get() == 1);
                let mut v = KVec::new();
                v.resize(len, 0x55, GFP_KERNEL)?;
                Ok(v)
            },
            || 0,
        );
        let (reply, bytes) = res.expect("expected reply");
        assert_eq!(reply.status, 0);
        assert_eq!(bytes.len(), 21);
        assert!(read_before_wipe.get());
        assert_eq!(zeros.get(), 2);
        Ok(())
    }

    #[test]
    fn scrd_transact_bounds_stray_replies_to_single_deadline() {
        assert_eq!(scrd_remaining_ms(2000, 0), 2000);
        assert_eq!(scrd_remaining_ms(2000, 1500), 500);
        assert_eq!(scrd_remaining_ms(2000, 2500), 0);

        let now = core::cell::Cell::new(1000u64);
        let stray = reply_msg(0x99, 0, 0);
        let good = reply_msg(scrd::SCRD_REQUEST_COMMAND, 0, 0);
        let mut waited = [0u32; 4];
        let wait_count = core::cell::Cell::new(0usize);

        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"req",
            SCRD_TIMEOUT_MS,
            || false,
            || Ok(()),
            |_| Ok(()),
            |_| {},
            |_| Ok(()),
            || {},
            |ms, _| {
                let i = wait_count.get();
                waited[i] = ms;
                wait_count.set(i + 1);
                now.set(now.get() + 400);
            },
            |idx| match idx {
                0..=2 => Some(stray),
                3 => Some(good),
                _ => None,
            },
            |_| None,
            |_| Ok(KVec::new()),
            || now.get(),
        );
        assert!(res.is_some());
        assert_eq!(wait_count.get(), 4);
        // Each wait uses strictly remaining time from the single 2000 ms deadline.
        assert_eq!(waited, [2000, 1600, 1200, 800]);

        // Once the deadline expires, stray replies no longer trigger further waits.
        let now = core::cell::Cell::new(1000u64);
        let wait_calls = core::cell::Cell::new(0u32);
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"req",
            500,
            || false,
            || Ok(()),
            |_| Ok(()),
            |_| {},
            |_| Ok(()),
            || {},
            |ms, _| {
                assert!(ms <= 500);
                wait_calls.set(wait_calls.get() + 1);
                now.set(now.get() + 500);
            },
            |idx| (idx == 0).then_some(stray),
            |_| None,
            |_| Ok(KVec::new()),
            || now.get(),
        );
        assert!(res.is_none());
        assert_eq!(wait_calls.get(), 1);
    }

    #[test]
    fn tracked_handle_deletes_on_abort_and_disarms_on_success() {
        let sample = [0x42u8; scrd::SCRD_ACM_HANDLE_LEN];
        let deleted = core::cell::Cell::new([0u8; scrd::SCRD_ACM_HANDLE_LEN]);
        let delete_calls = core::cell::Cell::new(0u32);

        {
            let guard = TrackedHandle::new(sample, |h| {
                deleted.set(*h);
                delete_calls.set(delete_calls.get() + 1);
            });
            assert_eq!(guard.as_bytes(), &sample);
        }
        assert_eq!(delete_calls.get(), 1);
        assert_eq!(deleted.get(), sample);

        let delete_calls = core::cell::Cell::new(0u32);
        let out = {
            let guard = TrackedHandle::new(sample, |_| {
                delete_calls.set(delete_calls.get() + 1);
            });
            guard.into_inner()
        };
        assert_eq!(out, sample);
        assert_eq!(delete_calls.get(), 0);
    }

    #[test]
    fn cold_match_push_oom_deletes_and_wipes_and_retire_wipes_all() {
        let mut handle = [0x7bu8; scrd::SCRD_ACM_HANDLE_LEN];
        let deleted = core::cell::Cell::new([0u8; scrd::SCRD_ACM_HANDLE_LEN]);
        let delete_calls = core::cell::Cell::new(0u32);
        let (ok, live) = store_cold_match_handle_with(
            &mut handle,
            |_| Err(2),
            |h| {
                deleted.set(*h);
                delete_calls.set(delete_calls.get() + 1);
            },
        );
        assert!(!ok);
        assert_eq!(live, 2);
        assert_eq!(delete_calls.get(), 1);
        assert_eq!(deleted.get(), [0x7bu8; scrd::SCRD_ACM_HANDLE_LEN]);
        assert_eq!(handle, [0u8; scrd::SCRD_ACM_HANDLE_LEN]);

        let mut handle = [0x9cu8; scrd::SCRD_ACM_HANDLE_LEN];
        let delete_calls = core::cell::Cell::new(0u32);
        let (ok, live) = store_cold_match_handle_with(
            &mut handle,
            |_| Ok(3),
            |_| delete_calls.set(delete_calls.get() + 1),
        );
        assert!(ok);
        assert_eq!(live, 3);
        assert_eq!(delete_calls.get(), 0);
        assert_eq!(handle, [0u8; scrd::SCRD_ACM_HANDLE_LEN]);

        let mut handles = [
            [0x11u8; scrd::SCRD_ACM_HANDLE_LEN],
            [0x22u8; scrd::SCRD_ACM_HANDLE_LEN],
            [0x33u8; scrd::SCRD_ACM_HANDLE_LEN],
        ];
        let mut idx = 0usize;
        let (retired, refused) = retire_cold_match_handles_with(&mut handles, |h| {
            let allow = idx != 1;
            assert_eq!(h[0], [0x11u8, 0x22, 0x33][idx]);
            idx += 1;
            allow
        });
        assert_eq!((retired, refused), (2, 1));
        for h in handles {
            assert_eq!(h, [0u8; scrd::SCRD_ACM_HANDLE_LEN]);
        }
    }

    #[test]
    fn scrd_transact_defers_ool_wipe_on_timeout_until_late_reply() {
        let probe = core::cell::RefCell::new(ScrdProbe::new());
        let zeros = core::cell::Cell::new(0u32);
        let sends = core::cell::Cell::new(0u32);

        // Timeout with no replies must leave OOL buffers untouched while the
        // request is outstanding and record it as unanswered.
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"secret-handle",
            SCRD_TIMEOUT_MS,
            || probe.borrow().has_unanswered(),
            || {
                zeros.set(zeros.get() + 1);
                Ok(())
            },
            |_| Ok(()),
            |req| probe.borrow_mut().arm(req),
            |_| {
                sends.set(sends.get() + 1);
                Ok(())
            },
            || probe.borrow_mut().disarm_clean(),
            |_, _| {},
            |idx| {
                let p = probe.borrow();
                p.correlating.or_else(|| p.captured_get(idx))
            },
            |examined| {
                probe
                    .borrow_mut()
                    .disarm_or_abandon(examined, scrd::SCRD_REQUEST_COMMAND)
            },
            |_| Ok(KVec::new()),
            || 0,
        );
        assert!(res.is_none());
        assert_eq!(sends.get(), 1);
        assert_eq!(zeros.get(), 1);
        assert!(probe.borrow().has_unanswered());

        // While the request is unanswered, new exchanges must be refused without
        // touching OOL buffers or sending another mailbox message.
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"second-handle",
            SCRD_TIMEOUT_MS,
            || probe.borrow().has_unanswered(),
            || {
                zeros.set(zeros.get() + 1);
                Ok(())
            },
            |_| panic!("unexpected write while unanswered"),
            |_| panic!("unexpected arm while unanswered"),
            |_| panic!("unexpected send while unanswered"),
            || {},
            |_, _| {},
            |_| None,
            |_| None,
            |_| Ok(KVec::new()),
            || 0,
        );
        assert!(res.is_none());
        assert_eq!(zeros.get(), 1);
        assert!(probe.borrow().has_unanswered());

        // A stray non-matching reply must be ignored without wiping buffers or
        // lifting the unanswered guard.
        let stray = reply_msg(0x99, 0, 0);
        let action = probe
            .borrow_mut()
            .handle_rx(stray, || zeros.set(zeros.get() + 1));
        assert_eq!(action, ScrdRxAction::Ignored);
        assert_eq!(zeros.get(), 1);
        assert!(probe.borrow().has_unanswered());

        // Once the late correlating reply arrives, OOL buffers are wiped and
        // subsequent exchanges may run again.
        let late = reply_msg(scrd::SCRD_REQUEST_COMMAND, 0, 0);
        let action = probe
            .borrow_mut()
            .handle_rx(late, || zeros.set(zeros.get() + 1));
        assert_eq!(
            action,
            ScrdRxAction::LateAnswer {
                request: scrd::SCRD_REQUEST_COMMAND,
            }
        );
        assert_eq!(zeros.get(), 2);
        assert!(!probe.borrow().has_unanswered());

        // A subsequent exchange succeeds and wipes before and after as usual.
        let ok_reply = reply_msg(scrd::SCRD_REQUEST_COMMAND, 0, 0);
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"third-handle",
            SCRD_TIMEOUT_MS,
            || probe.borrow().has_unanswered(),
            || {
                zeros.set(zeros.get() + 1);
                Ok(())
            },
            |_| Ok(()),
            |req| probe.borrow_mut().arm(req),
            |_| Ok(()),
            || probe.borrow_mut().disarm_clean(),
            |_, _| {
                let a = probe
                    .borrow_mut()
                    .handle_rx(ok_reply, || panic!("unexpected late wipe while active"));
                assert_eq!(a, ScrdRxAction::Wake);
            },
            |idx| {
                let p = probe.borrow();
                p.correlating.or_else(|| p.captured_get(idx))
            },
            |examined| {
                probe
                    .borrow_mut()
                    .disarm_or_abandon(examined, scrd::SCRD_REQUEST_COMMAND)
            },
            |_| Ok(KVec::new()),
            || 0,
        );
        assert!(res.is_some());
        assert_eq!(zeros.get(), 4);
        assert!(!probe.borrow().has_unanswered());

        // Only stray non-matching replies before timeout must also leave OOL
        // buffers untouched until the late correlating reply arrives.
        let zeros = core::cell::Cell::new(0u32);
        let res = scrd_transact_with(
            scrd::SCRD_REQUEST_COMMAND,
            b"secret-handle",
            500,
            || probe.borrow().has_unanswered(),
            || {
                zeros.set(zeros.get() + 1);
                Ok(())
            },
            |_| Ok(()),
            |req| probe.borrow_mut().arm(req),
            |_| Ok(()),
            || probe.borrow_mut().disarm_clean(),
            |_, until| {
                if until == 1 {
                    let a = probe
                        .borrow_mut()
                        .handle_rx(stray, || panic!("unexpected wipe"));
                    assert_eq!(a, ScrdRxAction::Wake);
                }
            },
            |idx| {
                let p = probe.borrow();
                p.correlating.or_else(|| p.captured_get(idx))
            },
            |examined| {
                probe
                    .borrow_mut()
                    .disarm_or_abandon(examined, scrd::SCRD_REQUEST_COMMAND)
            },
            |_| Ok(KVec::new()),
            || 0,
        );
        assert!(res.is_none());
        assert_eq!(zeros.get(), 1);
        assert!(probe.borrow().has_unanswered());

        let action = probe
            .borrow_mut()
            .handle_rx(late, || zeros.set(zeros.get() + 1));
        assert_eq!(
            action,
            ScrdRxAction::LateAnswer {
                request: scrd::SCRD_REQUEST_COMMAND,
            }
        );
        assert_eq!(zeros.get(), 2);
        assert!(!probe.borrow().has_unanswered());

        // A correlating reply arriving after SCRD_MAX_CAPTURE stray messages
        // must still be retained for disarm_or_abandon() so the endpoint does
        // not falsely wedge unanswered.
        probe.borrow_mut().arm(scrd::SCRD_REQUEST_COMMAND);
        for _ in 0..SCRD_MAX_CAPTURE {
            assert_eq!(
                probe
                    .borrow_mut()
                    .handle_rx(stray, || panic!("unexpected wipe")),
                ScrdRxAction::Wake
            );
        }
        assert_eq!(
            probe
                .borrow_mut()
                .handle_rx(ok_reply, || panic!("unexpected wipe")),
            ScrdRxAction::Wake
        );
        let recovered = probe
            .borrow_mut()
            .disarm_or_abandon(SCRD_MAX_CAPTURE, scrd::SCRD_REQUEST_COMMAND);
        assert!(recovered.is_some());
        assert!(!probe.borrow().has_unanswered());
    }

    #[test]
    fn push_cold_match_handle_wipes_retired_buffer_on_growth() {
        let mut contexts = KVec::with_capacity(1, GFP_KERNEL).unwrap();
        let h1 = [0x11u8; scrd::SCRD_ACM_HANDLE_LEN];
        let h2 = [0x22u8; scrd::SCRD_ACM_HANDLE_LEN];
        let h3 = [0x33u8; scrd::SCRD_ACM_HANDLE_LEN];

        let (len, retired) = push_cold_match_handle_retiring(&mut contexts, h1).unwrap();
        assert_eq!(len, 1);
        assert!(retired.is_none());

        // Growing from capacity 1 -> 2 must wipe the retired buffer containing h1.
        let (len, retired1) = push_cold_match_handle_retiring(&mut contexts, h2).unwrap();
        assert_eq!(len, 2);
        let retired1 = retired1.expect("expected reallocation on first growth");
        assert_eq!(retired1.len(), 1);
        assert_eq!(retired1[0], [0u8; scrd::SCRD_ACM_HANDLE_LEN]);

        // Growing from capacity 2 -> 4 must wipe both h1 and h2 in the retired buffer.
        let (len, retired2) = push_cold_match_handle_retiring(&mut contexts, h3).unwrap();
        assert_eq!(len, 3);
        let retired2 = retired2.expect("expected reallocation on second growth");
        assert_eq!(retired2.len(), 2);
        for entry in retired2.iter() {
            assert_eq!(*entry, [0u8; scrd::SCRD_ACM_HANDLE_LEN]);
        }

        assert_eq!(contexts.as_slice(), &[h1, h2, h3]);
    }
}
