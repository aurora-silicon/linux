// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! xARM / xART persistent-state endpoint service and host-store accessors.

use kernel::{
    prelude::*,
    soc::apple::mailbox::Message,
    sync::atomic::{Atomic, Relaxed},
};

use crate::{
    diag, dt, module_parameters, os_identity, store, xarm, xart_store, SepData, OOL_SIZE_XARM,
};

const PROTECTED_DATA_AVAILABLE: bool = true;

pub(crate) struct XarmState {
    pub(crate) deferred_query: Option<u8>,
    pub(crate) os_uuid: Option<[u8; 16]>,
}

impl XarmState {
    pub(crate) fn new() -> Self {
        XarmState {
            deferred_query: None,
            os_uuid: None,
        }
    }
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

        let ready = self.ool_xarm.lock().as_ref().is_some_and(|b| b.registered);

        if !ready {
            if !xarm::needs_buffers(req.opcode) {
                self.xarm.lock().deferred_query = Some(req.tag);
                return;
            }

            self.fail_xarm(req.tag);
            return;
        }

        self.service_xarm(&req);
    }

    fn service_xarm(&self, req: &crate::xarm::XarmRequest) {
        let want = req.length as usize;
        if want > OOL_SIZE_XARM {
            self.fail_xarm(req.tag);
            return;
        }

        if want > 0 && !self.ool_await_written(&self.ool_xarm, 0, want) {
            self.fail_xarm(req.tag);
            return;
        }
        let payload = match self.ool_read(&self.ool_xarm, 0, want) {
            Ok(p) => p,
            Err(_) => {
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

        if done.reply.status == xarm::STATUS_OK && xarm::is_write(req.opcode) {
            self.xart_touches.fetch_add(1, Relaxed);
        }
        if done.reply.status == xarm::STATUS_OK
            && xarm::is_write(req.opcode)
            && self.xars_is_closing()
        {
            self.xars_shutdown_writes.fetch_add(1, Relaxed);
        }

        if done.reply_bytes > 0 {
            if self
                .ool_write(&self.ool_xarm, 0, &staging[..done.reply_bytes])
                .is_err()
            {
                self.fail_xarm(req.tag);
                return;
            }
        }

        if self.send_xarm_reply(&done.reply).is_ok() {
            if let Some(key) = done.read_key {
                self.with_store(|store| store.note_read_delivered(&key));
            }
        }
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
        self.send_reply(msg)
    }

    pub(crate) fn release_deferred_query(&self) {
        let Some(tag) = self.xarm.lock().deferred_query.take() else {
            return;
        };
        let mut reply = crate::xarm::XarmReply {
            tag,
            status: xarm::STATUS_OK,
            length: 0,
            args: [0; 3],
        };
        reply.args[0] = u8::from(PROTECTED_DATA_AVAILABLE);
        let _ = self.send_xarm_reply(&reply);
    }
}
