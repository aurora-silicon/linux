// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! Tag-correlated SEP control endpoint (`EP_CONTROL`) request, wait, survey,
//! and reply delivery paths.

use kernel::{
    prelude::*,
    soc::apple::mailbox::Message,
    sync::{atomic::Relaxed, CondVarTimeoutResult},
    time,
};

use crate::{control, proto, SepData};

impl SepData {
    pub(crate) fn control_request(
        &self,
        op: &proto::ControlOp,
    ) -> Result<Option<proto::ControlReply>> {
        let (idx, tag) = self.control.lock().alloc()?;
        let msg = proto::encode_control(op, tag);

        if let Err(e) = self.send(msg) {
            self.control.lock().abandon(idx);
            return Err(e);
        }

        self.control_wait(op, idx, tag)
    }

    pub(crate) fn control_request_required(
        &self,
        op: &proto::ControlOp,
    ) -> Result<proto::ControlReply> {
        match self.control_request(op)? {
            Some(reply) => Ok(reply),
            None => Err(ETIMEDOUT),
        }
    }

    /// Waits for the answer to the request sent under `idx` and `tag`.
    pub(crate) fn control_wait(
        &self,
        op: &proto::ControlOp,
        idx: usize,
        tag: u8,
    ) -> Result<Option<proto::ControlReply>> {
        let mut remaining = time::msecs_to_jiffies(op.timeout_ms());
        let mut guard = self.control.lock();
        loop {
            if self.shutting_down.load(Relaxed) {
                guard.abandon(idx);
                return Err(ENODEV);
            }
            if let Some(reply) = guard.take_reply(idx) {
                guard.release(idx);
                drop(guard);
                if reply.tag != tag {
                    return Err(EIO);
                }
                return Ok(Some(reply));
            }

            if remaining == 0 {
                let tag = guard.abandon(idx);
                let retired = guard.retired_count();
                drop(guard);
                if op.expects_reply() {
                    self.left_unanswered.store(true, Relaxed);
                    dev_warn_ratelimited!(
                        self.dev,
                        "control <- {}: no reply within {} ms; tag 0x{:02x} retired ({} retired in total)\n",
                        op.name(),
                        op.timeout_ms(),
                        tag,
                        retired
                    );
                }
                return Ok(None);
            }

            // A reply wait sleeps uninterruptibly: with a signal pending an
            // interruptible wait returns at once with the time left unchanged,
            // so this loop would spin until the reply came, or forever.
            match self.control_wq.wait_timeout(&mut guard, remaining) {
                CondVarTimeoutResult::Woken { jiffies } => remaining = jiffies,
                CondVarTimeoutResult::Signal { .. } => remaining = 0,
                CondVarTimeoutResult::Timeout => remaining = 0,
            }
        }
    }

    pub(crate) fn control_survey(&self) {
        for param in [0x00u8, 0x01, 0xff] {
            let answered = matches!(self.control_request(&proto::op_nop(param)), Ok(Some(_)));
            if param == 0 {
                self.nop_answered.store(answered, Relaxed);
            }
        }

        let _ = self.control_request(&proto::op_security_mode());

        let _state = self.control.lock();
    }

    pub(crate) fn on_control(&self, msg: Message, f: proto::Fields) {
        if f.ty != proto::CONTROL_REPLY_TYPE {
            self.control.lock().wake_note(f.ty);
            self.control_wq.notify_all();
            return;
        }

        let reply = proto::ControlReply::from_message(&msg);
        let disposition = self.control.lock().deliver(reply);

        match disposition {
            control::Delivery::Entropy => {
                self.control_wq.notify_all();
            }
            control::Delivery::EntropyLate { recovered: true } => {
                dev_info_ratelimited!(
                    self.dev,
                    "hwrng: the enclave answered a request that had timed out; reads resume\n"
                );
                // A blocking hwrng reader may be waiting for this.
                self.control_wq.notify_all();
            }
            control::Delivery::EntropyLate { recovered: false } => {}
            control::Delivery::Matched => self.control_wq.notify_all(),
            control::Delivery::Unmatched => {}
        }
    }
}
