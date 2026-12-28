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

/// Validate a non-zero, 4 KiB-aligned IOVA that fits in the 32-bit shifted
/// wire field and encode a cold-boot / shared-memory control message.
fn encode_cold_boot_msg(ep: u8, ty: u64, iova: u64) -> Result<Message> {
    let align_mask = (1u64 << proto::IOVA_SHIFT) - 1;
    if iova == 0 || (iova & align_mask) != 0 {
        return Err(EINVAL);
    }
    let iova_field = iova >> proto::IOVA_SHIFT;
    if iova_field > u64::from(u32::MAX) {
        return Err(EINVAL);
    }
    Ok(Message {
        msg0: u64::from(ep) | (ty << proto::MSG_TYPE_SHIFT) | (iova_field << proto::MSG_DATA_SHIFT),
        msg1: 0,
    })
}

/// Validate and encode both cold-boot handoff messages before transmitting
/// either. `shm_iova` is checked before `map_fw()` is invoked, and any fresh
/// firmware mapping whose IOVA fails validation is unmapped immediately.
fn prepare_cold_boot_handoff<M, U>(
    shm_iova: Option<u64>,
    map_fw: M,
    unmap_fw: U,
) -> Result<(u64, Message, Message)>
where
    M: FnOnce() -> Result<u64>,
    U: FnOnce(u64),
{
    let shm = shm_iova.ok_or(EINVAL)?;
    let shmem_msg = encode_cold_boot_msg(proto::EP_SHMEM, proto::MSG_SET_SHMEM, shm)?;
    let fw_iova = map_fw()?;
    match encode_cold_boot_msg(proto::EP_BOOT, proto::MSG_BOOT_IMG4, fw_iova) {
        Ok(img4_msg) => Ok((fw_iova, img4_msg, shmem_msg)),
        Err(e) => {
            unmap_fw(fw_iova);
            Err(e)
        }
    }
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
        let mbox_guard = self.mbox.lock();
        let mbox = mbox_guard.as_ref().ok_or(EINVAL)?;
        self.registered.store(true, Relaxed);
        Self::ring(mbox, msg)?;

        // no ack on 0xFE; success is the discovery burst on 0xFD
        Ok(())
    }

    /// Cold boot: send TZ0 and let the boot-endpoint acknowledgements drive the
    /// firmware and shared-memory handoff.
    fn attach_m1(&self, sep_node: &dt::DtNode) -> Result<()> {
        // The SEP stays booted after rmmod and Linux cannot reset it, so a
        // reload's TZ0 would go unanswered. Record the boot first, as the warm
        // path does, so a reload stops at probe and says to reboot instead.
        let iova = {
            let guard = self.shmem.lock();
            let buf = guard.as_ref().ok_or(EINVAL)?;
            buf.dma_address()
        };
        encode_cold_boot_msg(proto::EP_SHMEM, proto::MSG_SET_SHMEM, iova)?;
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

        let shm_iova = self.shmem.lock().as_ref().map(|buf| buf.dma_address());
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
        let (iova, img4_msg, shmem_msg) = prepare_cold_boot_handoff(
            shm_iova,
            || {
                // SAFETY: `self.dev` is live; the reserved region is owned by
                // the firmware handoff and the mapping is retained until
                // `remove()` (or unmapped immediately if IOVA validation fails).
                let mapped = unsafe {
                    bindings::dma_map_resource(
                        self.dev.as_raw(),
                        phys,
                        size,
                        bindings::dma_data_direction::DMA_TO_DEVICE,
                        0,
                    )
                };
                // SAFETY: `self.dev` is live and `mapped` came from
                // `dma_map_resource` above.
                if unsafe { bindings::dma_mapping_error(self.dev.as_raw(), mapped) } != 0 {
                    return Err(ENOMEM);
                }
                Ok(mapped)
            },
            |mapped| {
                // SAFETY: `mapped` was returned by `dma_map_resource` above
                // with `self.dev` and `size`, and has not been published.
                unsafe {
                    bindings::dma_unmap_resource(
                        self.dev.as_raw(),
                        mapped,
                        size,
                        bindings::dma_data_direction::DMA_TO_DEVICE,
                        0,
                    );
                }
            },
        )?;
        *fw_map = Some(FirmwareMap { size, iova });
        drop(fw_map);

        self.send(img4_msg)?;
        // The peer may know the address even if this send fails ambiguously, so
        // the buffer stays retained: `remove()` must never free shared memory
        // the SEP was handed.
        self.registered.store(true, Relaxed);
        self.send(shmem_msg)?;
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

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_boot_attach)]
mod tests {
    use super::*;

    #[test]
    fn encode_cold_boot_msg_rejects_invalid_iovas_and_preserves_wire_format() -> Result {
        // Zero, misaligned, and > 44-bit IOVAs must fail closed with EINVAL.
        assert_eq!(
            encode_cold_boot_msg(proto::EP_BOOT, proto::MSG_BOOT_IMG4, 0).err(),
            Some(EINVAL)
        );
        assert_eq!(
            encode_cold_boot_msg(proto::EP_SHMEM, proto::MSG_SET_SHMEM, 0x1001).err(),
            Some(EINVAL)
        );
        assert_eq!(
            encode_cold_boot_msg(proto::EP_BOOT, proto::MSG_BOOT_IMG4, 0x0fff).err(),
            Some(EINVAL)
        );
        let overflow = (u64::from(u32::MAX) + 1) << proto::IOVA_SHIFT;
        assert_eq!(
            encode_cold_boot_msg(proto::EP_BOOT, proto::MSG_BOOT_IMG4, overflow).err(),
            Some(EINVAL)
        );
        assert_eq!(
            encode_cold_boot_msg(proto::EP_SHMEM, proto::MSG_SET_SHMEM, overflow).err(),
            Some(EINVAL)
        );

        // Exact maximum 32-bit shifted IOVA and a typical aligned IOVA encode cleanly.
        let max_iova = u64::from(u32::MAX) << proto::IOVA_SHIFT;
        let max_msg = encode_cold_boot_msg(proto::EP_BOOT, proto::MSG_BOOT_IMG4, max_iova)?;
        assert_eq!(
            max_msg.msg0,
            u64::from(proto::EP_BOOT)
                | (proto::MSG_BOOT_IMG4 << proto::MSG_TYPE_SHIFT)
                | (u64::from(u32::MAX) << proto::MSG_DATA_SHIFT)
        );
        assert_eq!(max_msg.msg1, 0);

        let shm_msg = encode_cold_boot_msg(proto::EP_SHMEM, proto::MSG_SET_SHMEM, 0xdead_b000)?;
        assert_eq!(
            shm_msg.msg0,
            u64::from(proto::EP_SHMEM)
                | (proto::MSG_SET_SHMEM << proto::MSG_TYPE_SHIFT)
                | ((0xdead_b000u64 >> proto::IOVA_SHIFT) << proto::MSG_DATA_SHIFT)
        );
        assert_eq!(shm_msg.msg1, 0);
        Ok(())
    }

    #[test]
    fn prepare_cold_boot_handoff_validates_shmem_before_map_and_unmaps_bad_fw() -> Result {
        // Missing or invalid shmem aborts before mapping firmware or emitting IMG4.
        let mut mapped = false;
        let mut unmapped = false;
        let res = prepare_cold_boot_handoff(
            None,
            || {
                mapped = true;
                Ok(0x8000_0000)
            },
            |_| {
                unmapped = true;
            },
        );
        assert_eq!(res.err(), Some(EINVAL));
        assert!(!mapped);
        assert!(!unmapped);

        let mut mapped = false;
        let res = prepare_cold_boot_handoff(
            Some(0x1004),
            || {
                mapped = true;
                Ok(0x8000_0000)
            },
            |_| {},
        );
        assert_eq!(res.err(), Some(EINVAL));
        assert!(!mapped);

        // Invalid firmware IOVA after mapping unmaps it and emits neither message.
        let bad_fw = (u64::from(u32::MAX) + 1) << proto::IOVA_SHIFT;
        let mut unmapped_iova = 0u64;
        let res = prepare_cold_boot_handoff(
            Some(0x2000_0000),
            || Ok(bad_fw),
            |addr| {
                unmapped_iova = addr;
            },
        );
        assert_eq!(res.err(), Some(EINVAL));
        assert_eq!(unmapped_iova, bad_fw);

        // Valid shmem + firmware IOVA produces both ready-to-send messages.
        let (iova, img4_msg, shmem_msg) =
            prepare_cold_boot_handoff(Some(0x2000_0000), || Ok(0x8000_4000), |_| unreachable!())?;
        assert_eq!(iova, 0x8000_4000);
        assert_eq!(
            img4_msg.msg0,
            encode_cold_boot_msg(proto::EP_BOOT, proto::MSG_BOOT_IMG4, 0x8000_4000)?.msg0
        );
        assert_eq!(
            shmem_msg.msg0,
            encode_cold_boot_msg(proto::EP_SHMEM, proto::MSG_SET_SHMEM, 0x2000_0000)?.msg0
        );
        Ok(())
    }
}
