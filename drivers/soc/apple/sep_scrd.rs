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

use crate::{keybag, proto, OolPair, Secret, SepData, SBIO_PROBE_USER_ID};

const SCRD_MAX_CAPTURE: usize = 8;
pub(crate) const SCRD_TIMEOUT_MS: time::Msecs = 2000;

pub(crate) struct ScrdProbe {
    active: bool,
    captured: KVec<Message>,
}

impl ScrdProbe {
    pub(crate) fn new() -> Self {
        ScrdProbe {
            active: false,
            captured: KVec::new(),
        }
    }
}

impl SepData {
    pub(crate) fn on_scrd(&self, msg: Message) {
        let mut probe = self.scrd_probe.lock();
        if probe.active {
            if probe.captured.len() < SCRD_MAX_CAPTURE {
                let _ = probe.captured.push(msg, GFP_KERNEL);
            }
            drop(probe);
            self.scrd_wq.notify_all();
        }
    }

    fn scrd_arm(&self) {
        let mut probe = self.scrd_probe.lock();
        probe.captured.clear();
        probe.active = true;
    }

    fn scrd_disarm(&self) -> KVec<Message> {
        let mut probe = self.scrd_probe.lock();
        probe.active = false;
        core::mem::take(&mut probe.captured)
    }

    fn scrd_wait(&self, ms: time::Msecs, until: usize) {
        let mut remaining = time::msecs_to_jiffies(ms);
        let mut guard = self.scrd_probe.lock();
        loop {
            if self.shutting_down.load(Relaxed) || guard.captured.len() >= until || remaining == 0 {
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
            buffers.inbound.as_mut()[..buffers.allocated].fill(0);
            buffers.outbound.as_mut()[..buffers.allocated].fill(0);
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
        if self.scrd_zero_buffers().is_err() {
            return None;
        }
        if !payload.is_empty() {
            if self.ool_write(&self.ool_scrd, 0, payload).is_err() {
                return None;
            }
        }

        let msg = crate::scrd::encode_scrd(request, payload.len());
        self.scrd_arm();
        if self.send(msg).is_err() {
            let _ = self.scrd_disarm();
            return None;
        }

        let mut examined = 0usize;
        let correlating = loop {
            self.scrd_wait(timeout_ms, examined + 1);
            let next = {
                let probe = self.scrd_probe.lock();
                let m = probe.captured.get(examined).copied();
                if m.is_some() {
                    examined += 1;
                }
                m
            };
            let Some(candidate) = next else { break None };
            let decoded = crate::scrd::decode_scrd_reply(&candidate);
            if decoded.request == request {
                break Some(candidate);
            }
            if examined >= SCRD_MAX_CAPTURE {
                break None;
            }
        };

        let leftover = self.scrd_disarm();
        let correlating = match correlating {
            Some(m) => Some(m),
            None => leftover
                .iter()
                .skip(examined)
                .copied()
                .find(|m| crate::scrd::decode_scrd_reply(m).request == request),
        };

        let raw = correlating?;

        let reply = crate::scrd::decode_scrd_reply(&raw);
        let mut response = KVec::new();
        if reply.response_size > 0 {
            if let Ok(bytes) = self.ool_read(&self.ool_scrd, 0, reply.response_size as usize) {
                response = bytes;
            }
        }
        Some((reply, response))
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

        let Some((status, out)) =
            self.scrd_command(&crate::scrd::scrd_context_create_tracked(user.value()))
        else {
            dev_err_ratelimited!(self.dev, "enrol: SCRD context create did not answer\n");
            return None;
        };
        if status != 0 || out.len() < crate::scrd::SCRD_ACM_HANDLE_LEN {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SCRD context create failed (status {}, {} reply bytes)\n",
                status,
                out.len()
            );
            return None;
        }
        let mut acm_handle = [0u8; crate::scrd::SCRD_ACM_HANDLE_LEN];
        acm_handle.copy_from_slice(&out[..crate::scrd::SCRD_ACM_HANDLE_LEN]);

        let Some((status, _)) =
            self.scrd_command(&crate::scrd::scrd_context_externalize(&acm_handle))
        else {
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

        let Some(out) = self.sks_send(self.sks_req_verify_secret(special, &secret, &acm_handle))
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

        let Some((status, out)) =
            self.scrd_command(&crate::scrd::scrd_verify_touchid_enrollment(&acm_handle))
        else {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SCRD Touch ID policy check did not answer\n"
            );
            return None;
        };
        let satisfied =
            out.len() >= 4 && u32::from_le_bytes([out[0], out[1], out[2], out[3]]) != 0;
        if status != 0 || !satisfied {
            dev_err_ratelimited!(
                self.dev,
                "enrol: SCRD Touch ID policy rejected (status {}, satisfied {})\n",
                status,
                satisfied
            );
            return None;
        }

        Some(acm_handle)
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
            let (status, out) =
                self.scrd_command(&crate::scrd::scrd_context_create_tracked(user.value()))?;
            if status != 0 || out.len() < crate::scrd::SCRD_ACM_HANDLE_LEN {
                return None;
            }
            let mut acm_handle = [0u8; crate::scrd::SCRD_ACM_HANDLE_LEN];
            acm_handle.copy_from_slice(&out[..crate::scrd::SCRD_ACM_HANDLE_LEN]);
            let (status, _) =
                self.scrd_command(&crate::scrd::scrd_context_externalize(&acm_handle))?;
            if status != 0 {
                return None;
            }
            let out =
                self.sks_send(self.sks_req_verify_secret(special, stored.secret(), &acm_handle))?;
            if out.reply.status != 0 {
                return None;
            }
            let (status, out) =
                self.scrd_command(&crate::scrd::scrd_verify_touchid_enrollment(&acm_handle))?;
            let satisfied =
                out.len() >= 4 && u32::from_le_bytes([out[0], out[1], out[2], out[3]]) != 0;
            if status != 0 || !satisfied {
                return None;
            }
            Some(acm_handle)
        })();
        let ok = established.is_some();
        let live = match established {
            Some(handle) => {
                let mut contexts = self.cold_match_contexts.lock();
                if contexts.push(handle, GFP_KERNEL).is_err() {
                    dev_warn_ratelimited!(
                        self.dev,
                        "scrd: could not track the new cold-match credential\n"
                    );
                }
                contexts.len()
            }
            None => self.cold_match_contexts.lock().len(),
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
        let old = core::mem::replace(&mut *self.cold_match_contexts.lock(), KVec::new());
        let (mut deleted, mut refused) = (0usize, 0usize);
        for handle in old.iter() {
            match self.scrd_command(&crate::scrd::scrd_context_delete(handle)) {
                Some((0, _)) => deleted += 1,
                other => {
                    refused += 1;
                    dev_warn_ratelimited!(
                        self.dev,
                        "scrd: deleting a cold-match credential answered {:?}\n",
                        other.map(|(status, _)| status)
                    );
                }
            }
        }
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
        let (status, out) =
            self.scrd_command(&crate::scrd::scrd_context_create_tracked(user.value()))?;
        let Some(handle) = crate::scrd::tracked_create_reference(&out).filter(|_| status == 0)
        else {
            dev_err_ratelimited!(
                self.dev,
                "scrd: unlock evaluation: tracked create answered {} with {} reply bytes\n",
                status,
                out.len()
            );
            return None;
        };
        let opened = (|| -> Option<()> {
            let (status, _) = self.scrd_command(&crate::scrd::scrd_context_externalize(&handle))?;
            if status != 0 {
                dev_err_ratelimited!(
                    self.dev,
                    "scrd: unlock evaluation: externalize answered {}\n",
                    status
                );
                return None;
            }
            let cmd = crate::scrd::scrd_verify_unlock_policy(&handle, user.value(), true);
            let request_len = cmd.payload().len();
            let (status, out) = self.scrd_command(&cmd)?;
            let answer = crate::scrd::parse_policy_answer(&out);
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
                    out.len()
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
        if opened.is_none() {
            self.close_unlock_evaluation(&handle);
            return None;
        }
        self.match_context_generation.fetch_add(1, Relaxed);
        Some(handle)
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
            .map(|(status, out)| (status, crate::scrd::parse_policy_answer(&out)));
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
