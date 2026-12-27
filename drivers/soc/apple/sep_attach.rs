// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! SEP bootstrap and attach paths: warm shared-memory registration, cold-boot
//! TZ0/IMG4 handoff, and firmware reserved-region DMA mapping lifecycle.

use kernel::{
    bindings,
    prelude::*,
    soc::apple::mailbox::Message,
    sync::atomic::{Relaxed, Release},
};

use crate::{diag, dt, profile, proto, shim, SepData};

/// One mapped firmware reserved region, unmapped exactly once in `remove()`.
pub(crate) struct FirmwareMap {
    size: usize,
    iova: u64,
}

impl SepData {
    /// Bring the shared-memory table to the SEP using the profile's bootstrap.
    pub(crate) fn attach(&self, sep_node: &dt::DtNode) -> Result<()> {
        if let Some(h) = &self.handoff {
            diag::endpoints(self.endpoint_count());
            dt::mark_registration_sent(sep_node, h.shmem_iova())?;
            self.registered.store(true, Relaxed);
            return Ok(());
        }
        match self.profile.bootstrap {
            profile::Bootstrap::WarmRegister => self.attach_warm(sep_node),
            profile::Bootstrap::Boot => self.attach_m1(sep_node),
        }
    }

    /// Warm attach: the firmware left a running SEP, so one registration message
    /// hands it the shared-memory table.
    fn attach_warm(&self, sep_node: &dt::DtNode) -> Result<()> {
        let (iova, size) = {
            let guard = self.shmem.lock();
            let buf = guard.as_ref().ok_or(EINVAL)?;
            (buf.dma_address(), buf.len())
        };

        let msg = proto::shmem_registration(iova, size)?;

        if dt::registration_already_sent(sep_node) {
            return Err(EBUSY);
        }

        if let Err(e) = dt::mark_registration_sent(sep_node, iova) {
            dev_err_ratelimited!(
                self.dev,
                "could not record the registration marker ({:?}); refusing to send, since without it an rmmod/insmod cycle could send it twice and park the SEP\n",
                e
            );
            return Err(e);
        }
        self.registered.store(true, Relaxed);

        Self::ring(self.mbox.lock().as_ref().ok_or(EINVAL)?, msg)?;

        // no ack on 0xFE; success is the discovery burst on 0xFD
        Ok(())
    }

    /// Cold boot: send TZ0 and let the boot-endpoint acknowledgements drive the
    /// firmware and shared-memory handoff.
    fn attach_m1(&self, sep_node: &dt::DtNode) -> Result<()> {
        // The SEP stays booted after rmmod and Linux cannot reset it, so a
        // reload's TZ0 would go unanswered. Record the boot first, as the warm
        // path does, so a reload stops at probe and says to reboot instead.
        let iova = self.shmem.lock().as_ref().map_or(0, |buf| buf.dma_address());
        if let Err(e) = dt::mark_registration_sent(sep_node, iova) {
            dev_err_ratelimited!(
                self.dev,
                "could not record the boot marker ({:?}); refusing to boot the SEP, since a reload could not tell it is already running\n",
                e
            );
            return Err(e);
        }
        let msg = Message {
            msg0: u64::from(proto::EP_BOOT) | (proto::MSG_BOOT_TZ0 << proto::MSG_TYPE_SHIFT),
            msg1: 0,
        };
        self.send(msg)
    }

    /// Handle a message from the boot endpoint during the cold-boot handshake.
    pub(crate) fn on_boot(&self, msg: Message) {
        if self.handoff.is_some() {
            return;
        }
        let ty = (msg.msg0 >> proto::MSG_TYPE_SHIFT) & 0xff;
        match ty {
            proto::MSG_BOOT_TZ0_ACK1 => {
                dev_info_ratelimited!(self.dev, "boot: first TZ0 acknowledgement\n");
            }
            proto::MSG_BOOT_TZ0_ACK2 => {
                dev_info_ratelimited!(
                    self.dev,
                    "boot: TZ0 accepted; handing over firmware and shared memory\n"
                );
                if let Err(e) = self.load_firmware_and_shmem() {
                    dev_err_ratelimited!(
                        self.dev,
                        "boot: firmware/shared-memory handoff failed ({:?})\n",
                        e
                    );
                }
            }
            proto::MSG_BOOT_IMG4_ACK => {
                dev_info_ratelimited!(
                    self.dev,
                    "boot: IMG4 acknowledged; the SEP owns the shared-memory table\n"
                );
                self.settle_start_ns.store(shim::monotonic_ns(), Release);
                self.registered.store(true, Relaxed);
            }
            _ => {
                dev_warn_ratelimited!(
                    self.dev,
                    "boot: unknown message type {} (msg0 {:#018x})\n",
                    ty,
                    msg.msg0
                );
            }
        }
    }

    /// Map the firmware reserved region once and hand the SEP the firmware
    /// address (IMG4) and the shared-memory table (SET_SHMEM).
    fn load_firmware_and_shmem(&self) -> Result<()> {
        if self.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }

        let (phys, size) = dt::reserved_region(&self.dev, self.profile.firmware_region)?;

        // Hold the mapping lock across the teardown re-check, the map and the
        // store: `remove()` takes the same lock, so a mapping either exists
        // before removal and is unmapped by it, or is refused here.
        let mut fw_map = self.fw_map.lock();
        if fw_map.is_some() {
            // One-shot per boot: a second acknowledgement cannot remap it.
            return Ok(());
        }
        if self.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        // SAFETY: `self.dev` is live; the reserved region is owned by the
        // firmware handoff and the mapping is retained until `remove()`.
        let iova = unsafe {
            let mapped = bindings::dma_map_resource(
                self.dev.as_raw(),
                phys,
                size,
                bindings::dma_data_direction::DMA_TO_DEVICE,
                0,
            );
            if bindings::dma_mapping_error(self.dev.as_raw(), mapped) != 0 {
                return Err(ENOMEM);
            }
            mapped
        };
        *fw_map = Some(FirmwareMap { size, iova });
        drop(fw_map);

        let msg = Message {
            msg0: u64::from(proto::EP_BOOT)
                | (proto::MSG_BOOT_IMG4 << proto::MSG_TYPE_SHIFT)
                | ((iova >> proto::IOVA_SHIFT) << proto::MSG_DATA_SHIFT),
            msg1: 0,
        };
        self.send(msg)?;

        let shm = {
            let guard = self.shmem.lock();
            let buf = guard.as_ref().ok_or(EINVAL)?;
            buf.dma_address()
        };
        let msg = Message {
            msg0: u64::from(proto::EP_SHMEM)
                | (proto::MSG_SET_SHMEM << proto::MSG_TYPE_SHIFT)
                | ((shm >> proto::IOVA_SHIFT) << proto::MSG_DATA_SHIFT),
            msg1: 0,
        };
        // The peer may know the address even if this send fails ambiguously, so
        // the buffer stays retained: `remove()` must never free shared memory
        // the SEP was handed.
        self.registered.store(true, Relaxed);
        self.send(msg)?;
        Ok(())
    }

    /// Release the firmware mapping if one is live. Called by `remove()` so a
    /// mapping created by a racing boot message cannot outlive the driver.
    pub(crate) fn release_firmware_mapping(&self) {
        if let Some(mapped) = self.fw_map.lock().take() {
            // SAFETY: created by `dma_map_resource` with these exact parameters
            // and unmapped exactly once.
            unsafe {
                bindings::dma_unmap_resource(
                    self.dev.as_raw(),
                    mapped.iova,
                    mapped.size,
                    bindings::dma_data_direction::DMA_TO_DEVICE,
                    0,
                );
            }
        }
    }
}
