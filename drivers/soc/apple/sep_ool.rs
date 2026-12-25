// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! Endpoint out-of-line (OOL) DMA buffer pair allocation, registration, and
//! bounded read/write/poison helpers.

use kernel::{
    device,
    dma,
    prelude::*,
    sync::{Mutex, MutexGuard},
};

use crate::{boottime_ms, handoff, proto, shmem, SepData};

pub(crate) const OOL_WRITE_POLL_MS: u32 = 1;
pub(crate) const OOL_WRITE_POLL_ATTEMPTS: u32 = 200;

pub(crate) const OOL_POISON_INBOUND: u8 = 0xA5;
pub(crate) const OOL_POISON_OUTBOUND: u8 = 0x5A;

// transfer::take_header() tells a landed SBIO header from the fill by its
// words, which a valid reply cannot hold as four equal nonzero bytes.
static_assert!(OOL_POISON_OUTBOUND != 0);

/// How often a deadline-bound caller looks at a busy buffer-slot lock again.
const OOL_LOCK_POLL_MS: i64 = 1;

pub(crate) struct OolPair {
    pub(crate) endpoint: u8,
    pub(crate) allocated: usize,
    pub(crate) declared_in: usize,
    pub(crate) declared_out: usize,
    pub(crate) inbound: handoff::Buffer,
    pub(crate) outbound: handoff::Buffer,
    pub(crate) registered: bool,
}

/// Locks `m` once it is free, waiting no later than `deadline_ms` (boot
/// time); `None` if it is still held then. Polls every `poll_ms`, so it suits
/// locks whose holders keep them briefly. A free lock is taken even when the
/// deadline has already passed.
pub(crate) fn lock_until<T>(
    m: &Mutex<T>,
    deadline_ms: u64,
    poll_ms: i64,
) -> Option<MutexGuard<'_, T>> {
    loop {
        if let Some(guard) = m.try_lock() {
            return Some(guard);
        }
        if boottime_ms() >= deadline_ms {
            return None;
        }
        kernel::time::delay::fsleep(kernel::time::Delta::from_millis(poll_ms));
    }
}

impl SepData {
    pub(crate) fn alloc_ool(
        dev: &device::Device<device::Core<'_>>,
        endpoint: u8,
        allocated: usize,
        declared: (usize, usize),
    ) -> Result<OolPair> {
        if declared.0 > allocated || declared.1 > allocated {
            return Err(EINVAL);
        }

        // SAFETY: a failed probe drops the buffers, and `remove()` drops or
        // leaks them.
        let dma_dev = unsafe { shmem::bound_static(dev) };
        let inbound = dma::Coherent::<u8>::zeroed_slice(dma_dev, allocated, GFP_KERNEL)?;
        let outbound = dma::Coherent::<u8>::zeroed_slice(dma_dev, allocated, GFP_KERNEL)?;

        // SAFETY: nothing is registered yet, so the SEP does not know these
        // buffers exist and cannot be touching them.
        unsafe {
            inbound.as_mut().fill(OOL_POISON_INBOUND);
            outbound.as_mut().fill(OOL_POISON_OUTBOUND);
        }

        Ok(OolPair {
            endpoint,
            allocated,
            declared_in: declared.0,
            declared_out: declared.1,
            inbound: handoff::Buffer::Allocated(inbound),
            outbound: handoff::Buffer::Allocated(outbound),
            registered: false,
        })
    }

    /// Sets the sizes an endpoint's buffers are registered with, for an
    /// endpoint sized from its discovery layout. Once registered, only the
    /// same sizes are accepted.
    pub(crate) fn size_ool(
        &self,
        slot: &Mutex<Option<OolPair>>,
        declared: (usize, usize),
    ) -> Result<()> {
        let mut guard = slot.lock();
        let pair: &mut Option<OolPair> = &mut guard;
        let b = pair.as_mut().ok_or(ENODEV)?;
        if b.registered {
            return if (b.declared_in, b.declared_out) == declared {
                Ok(())
            } else {
                Err(EBUSY)
            };
        }
        if declared.0 == 0
            || declared.1 == 0
            || declared.0 > b.allocated
            || declared.1 > b.allocated
        {
            return Err(EINVAL);
        }
        b.declared_in = declared.0;
        b.declared_out = declared.1;
        Ok(())
    }

    pub(crate) fn register_ool(&self, slot: &Mutex<Option<OolPair>>) -> Result<()> {
        self.register_ool_by(slot, None)
    }

    /// As [`Self::register_ool`]. With `deadline_ms` (boot time) each control
    /// request is sent only while its whole reply timeout still ends by the
    /// deadline, so the caller's budget bounds the registration.
    pub(crate) fn register_ool_by(
        &self,
        slot: &Mutex<Option<OolPair>>,
        deadline_ms: Option<u64>,
    ) -> Result<()> {
        // With a deadline, a competing holder of the slot may delay us only
        // until the deadline. Every holder keeps it for a bounded copy or a
        // field update, never across a mailbox exchange, so in practice this
        // waits for at most one such holder.
        let guard = match deadline_ms {
            None => slot.lock(),
            Some(d) => lock_until(slot, d, OOL_LOCK_POLL_MS).ok_or(ETIMEDOUT)?,
        };
        if guard.as_ref().is_some_and(|b| b.registered) {
            return Ok(());
        }

        let (endpoint, allocated, declared_in, declared_out, in_iova, out_iova) = {
            let b = guard.as_ref().ok_or(EINVAL)?;
            (
                b.endpoint,
                b.allocated,
                b.declared_in,
                b.declared_out,
                b.inbound.dma_address(),
                b.outbound.dma_address(),
            )
        };

        if declared_in > allocated || declared_out > allocated {
            return Err(EINVAL);
        }

        // drop the buffer lock before blocking control requests; the drain path takes it
        drop(guard);

        for op in [
            proto::op_ool_inbound_size(endpoint, declared_in as u32),
            proto::op_ool_inbound_addr(endpoint, in_iova),
            proto::op_ool_outbound_size(endpoint, declared_out as u32),
            proto::op_ool_outbound_addr(endpoint, out_iova),
        ] {
            if deadline_ms
                .is_some_and(|d| boottime_ms().saturating_add(u64::from(op.timeout_ms())) > d)
            {
                return Err(ETIMEDOUT);
            }
            self.control_request_required(&op)?;
        }

        {
            // No deadline here: the enclave now holds the buffers, so they
            // must be marked registered (teardown then never frees them) even
            // if that costs one short holder's wait past the deadline.
            // deref first, or the guard's inherent as_mut wins over Option::as_mut
            let mut guard = slot.lock();
            let pair: &mut Option<OolPair> = &mut guard;
            if let Some(b) = pair.as_mut() {
                b.registered = true;
            }
        }
        Ok(())
    }

    pub(crate) fn ool_read(
        &self,
        slot: &Mutex<Option<OolPair>>,
        off: usize,
        len: usize,
    ) -> Result<KVec<u8>> {
        let mut guard = slot.lock();
        let pair: &mut Option<OolPair> = &mut guard;
        let buffers = pair.as_mut().ok_or(ENODEV)?;
        if off + len > buffers.allocated {
            return Err(EINVAL);
        }

        let mut payload = KVec::new();
        if len > 0 {
            // SAFETY: the SEP fills this buffer while preparing a request and
            // then waits for the host's reply, so it is quiescent here, and the
            // driver is the only other accessor.
            let src = unsafe { &buffers.outbound.as_ref()[off..off + len] };
            payload.extend_from_slice(src, GFP_KERNEL)?;
        }

        Ok(payload)
    }

    /// Copies `out.len()` bytes at `off` of the outbound buffer into `out`;
    /// `false` once the buffers are gone or the range is outside them.
    pub(crate) fn ool_peek(
        &self,
        slot: &Mutex<Option<OolPair>>,
        off: usize,
        out: &mut [u8],
    ) -> bool {
        let guard = slot.lock();
        let Some(buffers) = guard.as_ref() else {
            return false;
        };
        if off + out.len() > buffers.allocated {
            return false;
        }
        // SAFETY: the region is within the allocation as checked above, and
        // the driver is the only host-side accessor.
        out.copy_from_slice(unsafe { &buffers.outbound.as_ref()[off..off + out.len()] });
        true
    }

    /// Fills `len` bytes at `off` of the outbound buffer with the poison
    /// again, once the message they held has been read.
    pub(crate) fn ool_repoison(&self, slot: &Mutex<Option<OolPair>>, off: usize, len: usize) {
        let guard = slot.lock();
        let Some(buffers) = guard.as_ref() else {
            return;
        };
        if off + len > buffers.allocated {
            return;
        }
        // SAFETY: the region is within the allocation as checked above, and
        // the driver is the only host-side accessor. The enclave writes the
        // region only to deliver a message, and the one it held has been
        // looked at. If part of it was still landing, that part may land over
        // the fill afterwards, as a header that has not landed yet does.
        unsafe { buffers.outbound.as_mut()[off..off + len].fill(OOL_POISON_OUTBOUND) };
    }

    pub(crate) fn ool_await_written(
        &self,
        slot: &Mutex<Option<OolPair>>,
        off: usize,
        len: usize,
    ) -> bool {
        for _ in 0..OOL_WRITE_POLL_ATTEMPTS {
            {
                let guard = slot.lock();
                let Some(buffers) = guard.as_ref() else {
                    return false;
                };
                if off + len > buffers.allocated {
                    return true;
                }
                // SAFETY: the region is within the allocation as checked above,
                // and the driver is the only host-side accessor.
                let region = unsafe { &buffers.outbound.as_ref()[off..off + len] };
                if region.iter().any(|&b| b != OOL_POISON_OUTBOUND) {
                    return true;
                }
            }
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(i64::from(
                OOL_WRITE_POLL_MS,
            )));
        }
        false
    }

    pub(crate) fn ool_write(
        &self,
        slot: &Mutex<Option<OolPair>>,
        off: usize,
        bytes: &[u8],
    ) -> Result<()> {
        let guard = slot.lock();
        let buffers = guard.as_ref().ok_or(ENODEV)?;
        if off + bytes.len() > buffers.allocated {
            return Err(ENOSPC);
        }
        // SAFETY: the SEP reads this buffer only after the reply message is
        // sent, which happens after this returns; the driver is the only writer.
        unsafe { buffers.inbound.as_mut()[off..off + bytes.len()].copy_from_slice(bytes) };
        Ok(())
    }
}
