// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! Endpoint out-of-line (OOL) DMA buffer pair allocation, registration, and
//! bounded read/write/poison helpers.

use kernel::{
    device,
    dma,
    prelude::*,
    sync::{atomic::Relaxed, Mutex, MutexGuard},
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

/// Returns the checked half-open byte range `[off..off + len)` within `cap`,
/// rejecting arithmetic overflow and out-of-bounds endpoints.
fn ool_range(off: usize, len: usize, cap: usize) -> Option<core::ops::Range<usize>> {
    let end = off.checked_add(len)?;
    (end <= cap).then_some(off..end)
}

/// Returns the checked half-open byte range `[off..off + len)` within the
/// smaller of the endpoint's declared buffer length and its DMA allocation.
fn ool_declared_range(
    off: usize,
    len: usize,
    declared: usize,
    allocated: usize,
) -> Option<core::ops::Range<usize>> {
    ool_range(off, len, declared.min(allocated))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct OolRegistrationState {
    declared_in: usize,
    declared_out: usize,
    registered: bool,
}

/// Completes a successful OOL registration under the slot lock.
///
/// If hibernation restore cleared `enclave_registered` while `shutting_down`
/// is set, leaves `registered` untouched so teardown frees the buffers of the
/// gone enclave instead of leaking them. If the enclave is still registered
/// during normal unbind (`shutting_down && enclave_registered`), marks the
/// buffers registered so teardown does not free IOVAs held by the live enclave
/// while still returning `Err(ENODEV)` to the caller.
fn finish_ool_registration_state(
    state: &mut OolRegistrationState,
    in_len: u32,
    out_len: u32,
    shutting_down: bool,
    enclave_registered: bool,
) -> Result<()> {
    if shutting_down && !enclave_registered {
        return Err(ENODEV);
    }
    state.declared_in = in_len as usize;
    state.declared_out = out_len as usize;
    state.registered = true;
    if shutting_down {
        return Err(ENODEV);
    }
    Ok(())
}

fn valid_ool_iova(iova: u64, len: u32) -> bool {
    let unit = 1u64 << proto::IOVA_SHIFT;
    if iova == 0 || (iova & (unit - 1)) != 0 {
        return false;
    }
    if (iova >> proto::IOVA_SHIFT) > u64::from(u32::MAX) {
        return false;
    }
    let max_end = 1u64 << (32 + proto::IOVA_SHIFT);
    iova.checked_add(u64::from(len))
        .is_some_and(|end| end <= max_end)
}

fn validate_ool_registration(
    allocated: usize,
    declared_in: usize,
    declared_out: usize,
    in_iova: u64,
    out_iova: u64,
) -> Result<(u32, u32)> {
    if allocated == 0
        || declared_in == 0
        || declared_out == 0
        || declared_in > allocated
        || declared_out > allocated
    {
        return Err(EINVAL);
    }
    let in_len = u32::try_from(declared_in).map_err(|_| EINVAL)?;
    let out_len = u32::try_from(declared_out).map_err(|_| EINVAL)?;
    if !valid_ool_iova(in_iova, in_len) || !valid_ool_iova(out_iova, out_len) {
        return Err(EINVAL);
    }
    Ok((in_len, out_len))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum RegisterFailure {
    /// Failed before any DMA IOVA was submitted to the enclave; the pair can
    /// remain owned by the driver and be retried or freed normally.
    Clean(Error),
    /// Failed at or after submitting an IOVA to the enclave; the pair must be
    /// quarantined so teardown never frees pages SEP may still reference.
    Exposed(Error),
}

fn run_ool_registration_ops(
    endpoint: u8,
    in_len: u32,
    out_len: u32,
    in_iova: u64,
    out_iova: u64,
    deadline_ms: Option<u64>,
    mut now_ms: impl FnMut() -> u64,
    mut send: impl FnMut(&proto::ControlOp) -> Result<()>,
) -> core::result::Result<(), RegisterFailure> {
    let ops = [
        (false, proto::op_ool_inbound_size(endpoint, in_len)),
        (true, proto::op_ool_inbound_addr(endpoint, in_iova)),
        (false, proto::op_ool_outbound_size(endpoint, out_len)),
        (true, proto::op_ool_outbound_addr(endpoint, out_iova)),
    ];
    let mut addr_exposed = false;

    for (exposes_addr, op) in ops {
        if deadline_ms.is_some_and(|d| now_ms().saturating_add(u64::from(op.timeout_ms())) > d) {
            return Err(if addr_exposed {
                RegisterFailure::Exposed(ETIMEDOUT)
            } else {
                RegisterFailure::Clean(ETIMEDOUT)
            });
        }
        if exposes_addr {
            addr_exposed = true;
        }
        if let Err(err) = send(&op) {
            return Err(if addr_exposed {
                RegisterFailure::Exposed(err)
            } else {
                RegisterFailure::Clean(err)
            });
        }
    }
    Ok(())
}

/// Detaches a partially registered OOL pair from `slot` and leaks any
/// driver-allocated coherent DMA buffers so `remove()` cannot free pages whose
/// IOVA was already sent to SEP.
fn quarantine_ool_pair(slot: &Mutex<Option<OolPair>>) {
    let mut guard = slot.lock();
    let pair: &mut Option<OolPair> = &mut guard;
    if let Some(buffers) = pair.take() {
        if matches!(buffers.inbound, handoff::Buffer::Allocated(_))
            || matches!(buffers.outbound, handoff::Buffer::Allocated(_))
        {
            core::mem::forget(buffers);
        }
    }
}

fn ool_await_written_with(
    off: usize,
    len: usize,
    attempts: u32,
    mut shutting_down: impl FnMut() -> bool,
    mut probe_written: impl FnMut(usize, usize) -> Option<bool>,
    mut sleep_once: impl FnMut(),
) -> bool {
    for _ in 0..attempts {
        if shutting_down() {
            return false;
        }
        match probe_written(off, len) {
            Some(true) => return true,
            Some(false) => {}
            None => return false,
        }
        if shutting_down() {
            return false;
        }
        sleep_once();
    }
    false
}

impl SepData {
    pub(crate) fn alloc_ool(
        dev: &device::Device<device::Core<'_>>,
        endpoint: u8,
        allocated: usize,
        declared: (usize, usize),
    ) -> Result<OolPair> {
        if allocated == 0
            || declared.0 > allocated
            || declared.1 > allocated
            || u32::try_from(declared.0).is_err()
            || u32::try_from(declared.1).is_err()
        {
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
            || u32::try_from(declared.0).is_err()
            || u32::try_from(declared.1).is_err()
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
        if self.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        // With a deadline, a competing holder of the slot may delay us only
        // until the deadline. Every holder keeps it for a bounded copy or a
        // field update, never across a mailbox exchange, so in practice this
        // waits for at most one such holder.
        let guard = match deadline_ms {
            None => slot.lock(),
            Some(d) => lock_until(slot, d, OOL_LOCK_POLL_MS).ok_or(ETIMEDOUT)?,
        };
        if self.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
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

        let (in_len, out_len) =
            validate_ool_registration(allocated, declared_in, declared_out, in_iova, out_iova)?;

        // drop the buffer lock before blocking control requests; the drain path takes it
        drop(guard);

        match run_ool_registration_ops(
            endpoint,
            in_len,
            out_len,
            in_iova,
            out_iova,
            deadline_ms,
            boottime_ms,
            |op| self.control_request_required(op).map(|_| ()),
        ) {
            Ok(()) => {}
            Err(RegisterFailure::Clean(err)) => return Err(err),
            Err(RegisterFailure::Exposed(err)) => {
                if self.shutting_down.load(Relaxed) && !self.registered.load(Relaxed) {
                    return Err(ENODEV);
                }
                quarantine_ool_pair(slot);
                dev_warn_ratelimited!(
                    self.dev,
                    "ool: endpoint {:#04x} registration failed after exposing DMA address ({:?}); quarantining buffers\n",
                    endpoint,
                    err
                );
                return Err(err);
            }
        }

        {
            // No deadline here: if the enclave is still alive it now holds the
            // buffers, so they must be marked registered (teardown then never
            // frees them) even if that costs one short holder's wait past the
            // deadline.
            // deref first, or the guard's inherent as_mut wins over Option::as_mut
            let mut guard = slot.lock();
            let pair: &mut Option<OolPair> = &mut guard;
            let shutting_down = self.shutting_down.load(Relaxed);
            let enclave_registered = self.registered.load(Relaxed);
            let b = pair.as_mut().ok_or(ENODEV)?;
            let mut state = OolRegistrationState {
                declared_in: b.declared_in,
                declared_out: b.declared_out,
                registered: b.registered,
            };
            let res = finish_ool_registration_state(
                &mut state,
                in_len,
                out_len,
                shutting_down,
                enclave_registered,
            );
            b.declared_in = state.declared_in;
            b.declared_out = state.declared_out;
            b.registered = state.registered;
            res?;
        }
        Ok(())
    }

    pub(crate) fn ool_read(
        &self,
        slot: &Mutex<Option<OolPair>>,
        off: usize,
        len: usize,
    ) -> Result<KVec<u8>> {
        let guard = slot.lock();
        let buffers = guard.as_ref().ok_or(ENODEV)?;
        let range =
            ool_declared_range(off, len, buffers.declared_out, buffers.allocated).ok_or(EINVAL)?;

        let mut payload = KVec::new();
        if !range.is_empty() {
            // SAFETY: the SEP fills this buffer while preparing a request and
            // then waits for the host's reply, so it is quiescent here, and the
            // driver is the only other accessor.
            let src = unsafe { &buffers.outbound.as_ref()[range] };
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
        let Some(range) =
            ool_declared_range(off, out.len(), buffers.declared_out, buffers.allocated)
        else {
            return false;
        };
        if !range.is_empty() {
            // SAFETY: the region is within the allocation as checked above, and
            // the driver is the only host-side accessor.
            out.copy_from_slice(unsafe { &buffers.outbound.as_ref()[range] });
        }
        true
    }

    /// Fills `len` bytes at `off` of the outbound buffer with the poison
    /// again, once the message they held has been read.
    pub(crate) fn ool_repoison(&self, slot: &Mutex<Option<OolPair>>, off: usize, len: usize) {
        let guard = slot.lock();
        let Some(buffers) = guard.as_ref() else {
            return;
        };
        let Some(range) = ool_range(off, len, buffers.allocated) else {
            return;
        };
        if !range.is_empty() {
            // SAFETY: the region is within the allocation as checked above, and
            // the driver is the only host-side accessor. The enclave writes the
            // region only to deliver a message, and the one it held has been
            // looked at. If part of it was still landing, that part may land over
            // the fill afterwards, as a header that has not landed yet does.
            unsafe { buffers.outbound.as_mut()[range].fill(OOL_POISON_OUTBOUND) };
        }
    }

    pub(crate) fn ool_await_written(
        &self,
        slot: &Mutex<Option<OolPair>>,
        off: usize,
        len: usize,
    ) -> bool {
        ool_await_written_with(
            off,
            len,
            OOL_WRITE_POLL_ATTEMPTS,
            || self.shutting_down.load(Relaxed),
            |off, len| {
                let guard = slot.lock();
                let buffers = guard.as_ref()?;
                let range = ool_declared_range(off, len, buffers.declared_out, buffers.allocated)?;
                if range.is_empty() {
                    return Some(true);
                }
                // SAFETY: the region is within the allocation as checked above,
                // and the driver is the only host-side accessor.
                let region = unsafe { &buffers.outbound.as_ref()[range] };
                Some(region.iter().any(|&b| b != OOL_POISON_OUTBOUND))
            },
            || {
                kernel::time::delay::fsleep(kernel::time::Delta::from_millis(i64::from(
                    OOL_WRITE_POLL_MS,
                )));
            },
        )
    }

    pub(crate) fn ool_write(
        &self,
        slot: &Mutex<Option<OolPair>>,
        off: usize,
        bytes: &[u8],
    ) -> Result<()> {
        let guard = slot.lock();
        let buffers = guard.as_ref().ok_or(ENODEV)?;
        let Some(range) =
            ool_declared_range(off, bytes.len(), buffers.declared_in, buffers.allocated)
        else {
            return Err(ENOSPC);
        };
        if !range.is_empty() {
            // SAFETY: the SEP reads this buffer only after the reply message is
            // sent, which happens after this returns; the driver is the only writer.
            unsafe { buffers.inbound.as_mut()[range].copy_from_slice(bytes) };
        }
        Ok(())
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_ool)]
mod tests {
    use super::*;

    #[test]
    fn ool_range_guards_bounds_and_overflow() {
        assert_eq!(ool_range(0, 0, 0), Some(0..0));
        assert_eq!(ool_range(0x8000, 0, 0x8000), Some(0x8000..0x8000));
        assert_eq!(ool_range(0x8001, 0, 0x8000), None);
        assert_eq!(ool_range(0x4000, 0x4000, 0x8000), Some(0x4000..0x8000));
        assert_eq!(ool_range(0x4000, 0x4001, 0x8000), None);
        assert_eq!(ool_range(usize::MAX, 1, 0x8000), None);
        assert_eq!(ool_range(1, usize::MAX, 0x8000), None);
        assert_eq!(ool_range(usize::MAX, usize::MAX, usize::MAX), None);
    }

    #[test]
    fn validate_ool_registration_checks_sizes_and_iovas() {
        let valid_in = 0x1000_0000u64;
        let valid_out = 0x2000_0000u64;

        assert_eq!(
            validate_ool_registration(0x8000, 0x4000, 0x8000, valid_in, valid_out),
            Ok((0x4000, 0x8000))
        );
        // Zero allocated or declared sizes must be rejected.
        assert_eq!(
            validate_ool_registration(0, 0, 0, valid_in, valid_out),
            Err(EINVAL)
        );
        assert_eq!(
            validate_ool_registration(0x8000, 0, 0x4000, valid_in, valid_out),
            Err(EINVAL)
        );
        assert_eq!(
            validate_ool_registration(0x8000, 0x4000, 0, valid_in, valid_out),
            Err(EINVAL)
        );
        // Declared exceeding allocated must be rejected.
        assert_eq!(
            validate_ool_registration(0x4000, 0x4001, 0x4000, valid_in, valid_out),
            Err(EINVAL)
        );
        assert_eq!(
            validate_ool_registration(0x4000, 0x4000, 0x4001, valid_in, valid_out),
            Err(EINVAL)
        );
        // Sizes above u32::MAX must not truncate silently.
        if let Ok(over_u32) = usize::try_from(u64::from(u32::MAX) + 1) {
            assert_eq!(
                validate_ool_registration(over_u32, over_u32, 0x4000, valid_in, valid_out),
                Err(EINVAL)
            );
            assert_eq!(
                validate_ool_registration(over_u32, 0x4000, over_u32, valid_in, valid_out),
                Err(EINVAL)
            );
        }
        // IOVAs must be non-zero, 4 KiB-aligned, and fit in 44 bits with len.
        assert_eq!(
            validate_ool_registration(0x8000, 0x4000, 0x4000, 0, valid_out),
            Err(EINVAL)
        );
        assert_eq!(
            validate_ool_registration(0x8000, 0x4000, 0x4000, valid_in, 0),
            Err(EINVAL)
        );
        assert_eq!(
            validate_ool_registration(0x8000, 0x4000, 0x4000, valid_in + 0x100, valid_out),
            Err(EINVAL)
        );
        assert_eq!(
            validate_ool_registration(0x8000, 0x4000, 0x4000, valid_in, valid_out + 1),
            Err(EINVAL)
        );
        let over_44bit = 1u64 << (32 + proto::IOVA_SHIFT);
        assert_eq!(
            validate_ool_registration(0x8000, 0x4000, 0x4000, over_44bit, valid_out),
            Err(EINVAL)
        );
        // Last 4 KiB page below 1 << 44 fits a 0x1000 buffer, not a 0x2000 one.
        let top_page = u64::from(u32::MAX) << proto::IOVA_SHIFT;
        assert_eq!(
            validate_ool_registration(0x2000, 0x1000, 0x1000, top_page, valid_out),
            Ok((0x1000, 0x1000))
        );
        assert_eq!(
            validate_ool_registration(0x2000, 0x2000, 0x1000, top_page, valid_out),
            Err(EINVAL)
        );
    }

    #[test]
    fn register_ops_quarantine_boundary() {
        let ep = proto::EP_XARM;
        let in_iova = 0x1000_0000u64;
        let out_iova = 0x2000_0000u64;
        let timeout = u64::from(proto::CONTROL_TIMEOUT_MS);

        // Full 4-op sequence succeeds and sends ops in order.
        let mut seen = [0u8; 4];
        let mut count = 0usize;
        let res = run_ool_registration_ops(
            ep,
            0x4000,
            0x8000,
            in_iova,
            out_iova,
            Some(timeout * 4),
            || 0,
            |op| {
                let f = proto::decode(&proto::encode_control(op, 1));
                seen[count] = f.ty;
                count += 1;
                Ok(())
            },
        );
        assert_eq!(res, Ok(()));
        assert_eq!(count, 4);
        assert_eq!(seen, [0x04, 0x02, 0x05, 0x03]);

        // Failure on OOL_IN_SIZE (op 0) has not exposed any IOVA -> Clean.
        let res = run_ool_registration_ops(
            ep,
            0x4000,
            0x8000,
            in_iova,
            out_iova,
            None,
            || 0,
            |_| Err(ETIMEDOUT),
        );
        assert_eq!(res, Err(RegisterFailure::Clean(ETIMEDOUT)));

        // Deadline expiring before OOL_IN_ADDR (op 1) is sent -> Clean.
        let step = core::cell::Cell::new(0usize);
        let res = run_ool_registration_ops(
            ep,
            0x4000,
            0x8000,
            in_iova,
            out_iova,
            Some(timeout + 500),
            || if step.get() == 0 { 0 } else { 600 },
            |_| {
                step.set(step.get() + 1);
                Ok(())
            },
        );
        assert_eq!(res, Err(RegisterFailure::Clean(ETIMEDOUT)));
        assert_eq!(step.get(), 1);

        // Failure on OOL_IN_ADDR (op 1) itself -> Exposed (IOVA may be in flight).
        let mut sent = 0usize;
        let res = run_ool_registration_ops(
            ep,
            0x4000,
            0x8000,
            in_iova,
            out_iova,
            None,
            || 0,
            |_| {
                sent += 1;
                if sent == 2 {
                    Err(ETIMEDOUT)
                } else {
                    Ok(())
                }
            },
        );
        assert_eq!(res, Err(RegisterFailure::Exposed(ETIMEDOUT)));
        assert_eq!(sent, 2);

        // Deadline expiring after OOL_IN_ADDR before OOL_OUT_SIZE (op 2) -> Exposed.
        let sent = core::cell::Cell::new(0usize);
        let res = run_ool_registration_ops(
            ep,
            0x4000,
            0x8000,
            in_iova,
            out_iova,
            Some(timeout + 500),
            || if sent.get() < 2 { 0 } else { 600 },
            |_| {
                sent.set(sent.get() + 1);
                Ok(())
            },
        );
        assert_eq!(res, Err(RegisterFailure::Exposed(ETIMEDOUT)));
        assert_eq!(sent.get(), 2);

        // Failure on OOL_OUT_SIZE (op 2) or OOL_OUT_ADDR (op 3) -> Exposed.
        for fail_at in [3usize, 4usize] {
            let mut sent = 0usize;
            let res = run_ool_registration_ops(
                ep,
                0x4000,
                0x8000,
                in_iova,
                out_iova,
                None,
                || 0,
                |_| {
                    sent += 1;
                    if sent == fail_at {
                        Err(EIO)
                    } else {
                        Ok(())
                    }
                },
            );
            assert_eq!(res, Err(RegisterFailure::Exposed(EIO)));
            assert_eq!(sent, fail_at);
        }
    }

    #[test]
    fn ool_await_written_rejects_oob_and_zero_len_fast_path() {
        let mut buf = [OOL_POISON_OUTBOUND; 16];

        // Out-of-bounds and wrapping ranges must return false immediately with 0 sleeps.
        for (off, len) in [
            (0usize, 17usize),
            (16, 1),
            (17, 0),
            (usize::MAX, 1),
            (1, usize::MAX),
        ] {
            let mut sleeps = 0u32;
            let ready = ool_await_written_with(
                off,
                len,
                10,
                || false,
                |o, l| {
                    let range = ool_range(o, l, buf.len())?;
                    if range.is_empty() {
                        return Some(true);
                    }
                    Some(buf[range].iter().any(|&b| b != OOL_POISON_OUTBOUND))
                },
                || sleeps += 1,
            );
            assert!(!ready);
            assert_eq!(sleeps, 0);
        }

        // In-bounds len == 0 returns true immediately without sleeping.
        let mut sleeps = 0u32;
        let ready = ool_await_written_with(
            16,
            0,
            10,
            || false,
            |o, l| {
                let range = ool_range(o, l, buf.len())?;
                if range.is_empty() {
                    return Some(true);
                }
                Some(buf[range].iter().any(|&b| b != OOL_POISON_OUTBOUND))
            },
            || sleeps += 1,
        );
        assert!(ready);
        assert_eq!(sleeps, 0);

        // Missing slot returns false immediately without sleeping.
        let mut sleeps = 0u32;
        assert!(!ool_await_written_with(
            0,
            4,
            10,
            || false,
            |_, _| None,
            || sleeps += 1
        ));
        assert_eq!(sleeps, 0);

        // Polls until a byte differs from poison.
        let mut polls = 0u32;
        let mut sleeps = 0u32;
        let ready = ool_await_written_with(
            4,
            4,
            10,
            || false,
            |o, l| {
                polls += 1;
                if polls == 3 {
                    buf[5] = 0x11;
                }
                let range = ool_range(o, l, buf.len())?;
                Some(buf[range].iter().any(|&b| b != OOL_POISON_OUTBOUND))
            },
            || sleeps += 1,
        );
        assert!(ready);
        assert_eq!(polls, 3);
        assert_eq!(sleeps, 2);

        // All poison exhausts attempts and returns false.
        buf.fill(OOL_POISON_OUTBOUND);
        let mut sleeps = 0u32;
        let ready = ool_await_written_with(
            0,
            8,
            4,
            || false,
            |o, l| {
                let range = ool_range(o, l, buf.len())?;
                Some(buf[range].iter().any(|&b| b != OOL_POISON_OUTBOUND))
            },
            || sleeps += 1,
        );
        assert!(!ready);
        assert_eq!(sleeps, 4);
    }

    #[test]
    fn ool_declared_range_bounds_to_declared_size() {
        // J313 SKS layout: allocated=0x8000, declared_out=0x4000.
        assert_eq!(
            ool_declared_range(0, 0x4000, 0x4000, 0x8000),
            Some(0..0x4000)
        );
        assert_eq!(ool_declared_range(0, 0x4001, 0x4000, 0x8000), None);
        assert_eq!(ool_declared_range(0x4000, 1, 0x4000, 0x8000), None);

        // Undeclared (declared=0 before size_ool) rejects any non-empty access.
        assert_eq!(ool_declared_range(0, 1, 0, 0x8000), None);
        assert_eq!(ool_declared_range(0, 0, 0, 0x8000), Some(0..0));

        // Never exceeds allocated even if declared is corrupted above allocated.
        assert_eq!(
            ool_declared_range(0, 0x4000, 0x8000, 0x4000),
            Some(0..0x4000)
        );
        assert_eq!(ool_declared_range(0, 0x4001, 0x8000, 0x4000), None);
    }

    #[test]
    fn ool_await_written_stops_immediately_on_shutdown() {
        // Already shutting down: zero probes and zero sleeps.
        let mut probes = 0u32;
        let mut sleeps = 0u32;
        assert!(!ool_await_written_with(
            0,
            4,
            10,
            || true,
            |_, _| {
                probes += 1;
                Some(false)
            },
            || sleeps += 1,
        ));
        assert_eq!(probes, 0);
        assert_eq!(sleeps, 0);

        // Shutdown flips during the first probe: exits without sleeping.
        let shutting_down = core::cell::Cell::new(false);
        let mut probes = 0u32;
        let mut sleeps = 0u32;
        assert!(!ool_await_written_with(
            0,
            4,
            10,
            || shutting_down.get(),
            |_, _| {
                probes += 1;
                shutting_down.set(true);
                Some(false)
            },
            || sleeps += 1,
        ));
        assert_eq!(probes, 1);
        assert_eq!(sleeps, 0);
    }

    #[test]
    fn finish_ool_registration_handles_shutdown_and_restores_registered_sizes() {
        // Normal completion restores the exact registered sizes and sets registered.
        let mut st = OolRegistrationState {
            declared_in: 0x2000,
            declared_out: 0x2000,
            registered: false,
        };
        assert_eq!(
            finish_ool_registration_state(&mut st, 0x8000, 0x4000, false, true),
            Ok(())
        );
        assert_eq!(
            st,
            OolRegistrationState {
                declared_in: 0x8000,
                declared_out: 0x4000,
                registered: true,
            }
        );

        // Hibernation restore cleared enclave_registered + set shutting_down:
        // must not set registered=true (so unbind frees buffers of the gone enclave).
        let mut st = OolRegistrationState {
            declared_in: 0x8000,
            declared_out: 0x4000,
            registered: false,
        };
        assert_eq!(
            finish_ool_registration_state(&mut st, 0x8000, 0x4000, true, false),
            Err(ENODEV)
        );
        assert!(!st.registered);

        // Normal unbind with a live enclave (shutting_down && enclave_registered):
        // must mark registered=true to prevent DMA UAF while still returning ENODEV.
        let mut st = OolRegistrationState {
            declared_in: 0x2000,
            declared_out: 0x2000,
            registered: false,
        };
        assert_eq!(
            finish_ool_registration_state(&mut st, 0x8000, 0x4000, true, true),
            Err(ENODEV)
        );
        assert_eq!(
            st,
            OolRegistrationState {
                declared_in: 0x8000,
                declared_out: 0x4000,
                registered: true,
            }
        );
    }
}
