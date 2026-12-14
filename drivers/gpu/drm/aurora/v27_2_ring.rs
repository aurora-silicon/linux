// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Tier 3 (G13/G14) firmware 27.2 TX submission ring, device-control ring, log payload,
//! and DmQueue pointer-ring staging encoders with no kernel or MMIO dependencies.

use super::v27_2_abi as abi;
use super::v27_2_abi::{GrowRequest, QueueError};
use super::v27_2_render::EncodeError;

/// Standard TX/RX ring capacity (256 records) and trace ring capacity (512 records).
pub(crate) const RING_SLOTS: u32 = 256;
pub(crate) const TRACE_SLOTS: u32 = 512;

/// Wire record sizes (bytes).
pub(crate) const SUBMISSION_BYTES: usize = 0x18;
pub(crate) const CONTROL_BYTES: usize = 0x40;
pub(crate) const RECEIVE_BYTES: usize = 0x48;
pub(crate) const LOG_THREADS: usize = 9;
pub(crate) const LOG_PAYLOAD_BYTES: usize = 0xd8;

/// 39-bit IAS TTB1 kernel base VA (G13/G14) for control release-address validation.
const TTB1_KERNEL_MIN: u64 = 0xffff_fc00_0000_0000;

/// Errors returned when validating or staging into a firmware ring or DmQueue.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum RingError {
    /// Ring or queue is temporarily full (`EBUSY` / retry later).
    Full,
    /// Invalid caller input or unrepresentable argument (`EINVAL`).
    InvalidInput,
    /// Shared firmware cursor or geometry is corrupted (`EIO`).
    Corrupt,
    /// Backing slice is shorter than required.
    BufferTooSmall,
}

impl From<EncodeError> for RingError {
    fn from(e: EncodeError) -> Self {
        match e {
            EncodeError::InvalidInput => Self::InvalidInput,
            EncodeError::BufferTooSmall => Self::BufferTooSmall,
        }
    }
}

/// Encodes one 0x18-byte TX submission ring entry for data master `dm` (`0=TA, 1=3D, 2=Comp`).
pub(crate) fn encode_submission_entry(
    dm: u32,
    queue_va: u64,
    position: u16,
    stamp_slot: u8,
    first: bool,
) -> Result<[u8; SUBMISSION_BYTES], EncodeError> {
    if dm > 2 {
        return Err(EncodeError::InvalidInput);
    }
    let mut entry = [0u8; SUBMISSION_BYTES];
    entry[8..16].copy_from_slice(&queue_va.to_le_bytes());
    entry[16..20].copy_from_slice(&dm.to_le_bytes());
    entry[20..22].copy_from_slice(&position.to_le_bytes());
    entry[22] = stamp_slot;
    entry[23] = u8::from(first);
    Ok(entry)
}

/// Synchronous device-control channel actions carried in 0x40-byte records.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum ControlAction {
    Initialize,
    Register {
        pipe: u32,
        engine: u32,
    },
    Idle {
        enabled: bool,
    },
    Release {
        group: u8,
        index: u8,
        weight: u8,
        address: u64,
    },
}

impl ControlAction {
    /// Computes the next idle/control generation word (`Initialize`/`Register` require 0).
    pub(crate) fn generation(self, published: u32, consumed: u32) -> Result<u32, EncodeError> {
        match self {
            Self::Initialize | Self::Register { .. } => {
                if published != 0 || consumed != 0 {
                    return Err(EncodeError::InvalidInput);
                }
                Ok(0)
            }
            Self::Idle { .. } | Self::Release { .. } => published
                .max(consumed)
                .checked_add(1)
                .ok_or(EncodeError::InvalidInput),
        }
    }

    /// Encodes the action into a 0x40-byte device-control ring record.
    pub(crate) fn encode(self, output: &mut [u8]) -> Result<(), EncodeError> {
        let mut words = [0u32; 3];
        let mut release = None;
        match self {
            Self::Initialize => words[0] = 0x16,
            Self::Register { pipe, engine } => {
                if pipe >= 3 || !(1..=2).contains(&engine) {
                    return Err(EncodeError::InvalidInput);
                }
                words = [0x1b, pipe, engine];
            }
            Self::Idle { enabled } => words = [0x0a, u32::from(enabled), 0],
            Self::Release {
                group,
                index,
                weight,
                address,
            } => {
                if index == 255
                    || weight == 255
                    || address < TTB1_KERNEL_MIN
                    || (address & 7) != 0
                {
                    return Err(EncodeError::InvalidInput);
                }
                words[0] = 0x14;
                words[2] = u32::from_le_bytes([group, index, weight, 4]);
                release = Some(address);
            }
        }
        let bytes = output
            .get_mut(..CONTROL_BYTES)
            .ok_or(EncodeError::BufferTooSmall)?;
        bytes.fill(0);
        for (i, word) in words.iter().enumerate() {
            bytes[i * 4..i * 4 + 4].copy_from_slice(&word.to_le_bytes());
        }
        if let Some(addr) = release {
            bytes[12..20].copy_from_slice(&addr.to_le_bytes());
        }
        Ok(())
    }
}

/// Encodes a 0x40-byte parameter-buffer growth reply into `output`.
pub(crate) fn encode_grow_reply(
    req: GrowRequest,
    granted: bool,
    output: &mut [u8],
) -> Result<(), EncodeError> {
    let bytes = output
        .get_mut(..CONTROL_BYTES)
        .ok_or(EncodeError::BufferTooSmall)?;
    for (i, word) in req.reply(granted).iter().enumerate() {
        bytes[i * 4..i * 4 + 4].copy_from_slice(&word.to_le_bytes());
    }
    Ok(())
}

/// Validates that the device-control ring (`[consumer, target, producer]`) is completely idle
/// and returns the cursor for the next synchronous control action.
pub(crate) fn idle_cursor(cursors: [u32; 3]) -> Result<u32, RingError> {
    if cursors.iter().any(|&v| v >= RING_SLOTS) {
        return Err(RingError::Corrupt);
    }
    if cursors[0] != cursors[2] || cursors[1] != cursors[2] {
        return Err(RingError::Full);
    }
    Ok(cursors[2])
}

/// Reserves one slot on the device-control ring (`consumer`, `target`, `producer`), returning
/// `Ok(Some((write_cursor, next_producer)))`, `Ok(None)` if full, or `Err(Corrupt)` on bad cursors.
pub(crate) fn reserve_control_cursor(
    consumer: u32,
    target: u32,
    producer: u32,
) -> Result<Option<(u32, u32)>, RingError> {
    if producer >= RING_SLOTS || consumer >= RING_SLOTS || target >= RING_SLOTS {
        return Err(RingError::Corrupt);
    }
    let next = (producer + 1) % RING_SLOTS;
    if next == consumer || next == target {
        return Ok(None);
    }
    Ok(Some((producer, next)))
}

/// Cursors returned after staging `commands` into a DmQueue pointer ring and its TX ring.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct StagedCursors {
    pub(crate) new_queue_head: u32,
    pub(crate) tx_ring_slot: u32,
    pub(crate) new_tx_producer: u32,
}

/// Validates DmQueue and TX submission ring state, writes `commands` into `pointers` (wrapping
/// around `capacity`), writes the 0x18-byte submission entry into `tx_ring`, and returns the
/// new cursors for the caller to publish with Release + PoC clean barriers.
#[allow(clippy::too_many_arguments)]
pub(crate) fn stage_dm_queue_work(
    capacity: u32,
    queue_head: u32,
    queue_retired: u32,
    first_announcement: bool,
    tx_consumer: u32,
    tx_producer: u32,
    dm: u32,
    queue_va: u64,
    stamp_slot: u8,
    commands: &[u64],
    pointers: &mut [u8],
    tx_ring: &mut [u8],
) -> Result<StagedCursors, RingError> {
    let count = u32::try_from(commands.len()).map_err(|_| RingError::InvalidInput)?;
    if (capacity as usize) * 8 > pointers.len() || (first_announcement && queue_head != queue_retired)
    {
        return Err(RingError::Corrupt);
    }
    let target = abi::queue_head(capacity, queue_head, queue_retired, count).map_err(|e| match e {
        QueueError::Geometry => RingError::Corrupt,
        QueueError::Full => RingError::Full,
    })?;
    if tx_producer >= RING_SLOTS || tx_consumer >= RING_SLOTS {
        return Err(RingError::Corrupt);
    }
    let next_tx = (tx_producer + 1) % RING_SLOTS;
    if next_tx == tx_consumer {
        return Err(RingError::Full);
    }
    let target_u16 = u16::try_from(target).map_err(|_| RingError::InvalidInput)?;
    let entry = encode_submission_entry(dm, queue_va, target_u16, stamp_slot, first_announcement)?;
    let ring_off = (tx_producer as usize) * SUBMISSION_BYTES;
    if ring_off + SUBMISSION_BYTES > tx_ring.len() {
        return Err(RingError::BufferTooSmall);
    }
    for (i, &cmd_va) in commands.iter().enumerate() {
        let at = (((queue_head as usize) + i) % (capacity as usize)) * 8;
        pointers[at..at + 8].copy_from_slice(&cmd_va.to_le_bytes());
    }
    tx_ring[ring_off..ring_off + SUBMISSION_BYTES].copy_from_slice(&entry);
    Ok(StagedCursors {
        new_queue_head: target,
        tx_ring_slot: tx_producer,
        new_tx_producer: next_tx,
    })
}

/// Returns the byte offset of firmware log thread `thread` (`0..9`) entry `slot` inside the
/// combined log payload buffer.
pub(crate) const fn log_payload_offset(thread: usize, slot: u32) -> Result<usize, EncodeError> {
    if thread >= LOG_THREADS {
        return Err(EncodeError::InvalidInput);
    }
    Ok((thread * (RING_SLOTS as usize) + ((slot & 255) as usize)) * LOG_PAYLOAD_BYTES)
}

/// Checks all preconditions required before publishing the Tier 3 boot compute job.
#[allow(clippy::too_many_arguments)]
pub(crate) const fn boot_job_ready(
    operating_point: u32,
    max_pstate: u32,
    idle_progress: [u32; 3],
    idle_ack: u32,
    idle_gen: u32,
    commands_installed: bool,
    initialized: bool,
    tx_producer: u32,
    queue_head: u32,
) -> bool {
    let idx = operating_point & 0xf;
    (operating_point & 0x10) == 0
        && idx > 0
        && idx <= max_pstate
        && idle_progress[0] == 1
        && idle_progress[1] == 1
        && idle_progress[2] == 1
        && idle_ack == idle_gen
        && commands_installed
        && initialized
        && tx_producer == 0
        && queue_head == 0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn stage_dm_queue_work_wraps_pointers_and_encodes_tx_entry() {
        let mut pointers = [0u8; 8 * 8]; // capacity = 8
        let mut tx_ring = [0u8; (RING_SLOTS as usize) * SUBMISSION_BYTES];

        // Stage 2 commands starting at head=7 (wraps to 0 -> new_head = 1).
        let staged = stage_dm_queue_work(
            8,
            7,
            4,
            false,
            0,
            255, // wraps tx_producer 255 -> 0? Wait: consumer=0 -> FULL!
            1,
            0xfa00_1000,
            5,
            &[0x1111, 0x2222],
            &mut pointers,
            &mut tx_ring,
        );
        assert_eq!(staged, Err(RingError::Full));

        // With consumer=1, producer=255 wraps cleanly to 0!
        let staged = stage_dm_queue_work(
            8,
            7,
            4,
            false,
            1,
            255,
            1,
            0xfa00_1000,
            5,
            &[0x1111, 0x2222],
            &mut pointers,
            &mut tx_ring,
        )
        .unwrap();
        assert_eq!(
            staged,
            StagedCursors {
                new_queue_head: 1,
                tx_ring_slot: 255,
                new_tx_producer: 0,
            }
        );
        assert_eq!(u64::from_le_bytes(pointers[7 * 8..8 * 8].try_into().unwrap()), 0x1111);
        assert_eq!(u64::from_le_bytes(pointers[0..8].try_into().unwrap()), 0x2222);

        let entry = &tx_ring[255 * SUBMISSION_BYTES..256 * SUBMISSION_BYTES];
        assert_eq!(u64::from_le_bytes(entry[8..16].try_into().unwrap()), 0xfa00_1000);
        assert_eq!(u32::from_le_bytes(entry[16..20].try_into().unwrap()), 1);
        assert_eq!(u16::from_le_bytes(entry[20..22].try_into().unwrap()), 1);
        assert_eq!(entry[22], 5);
        assert_eq!(entry[23], 0);
    }

    #[test]
    fn control_actions_and_cursors_and_boot_readiness() {
        let mut rec = [0xa5u8; CONTROL_BYTES];
        ControlAction::Idle { enabled: true }.encode(&mut rec).unwrap();
        assert_eq!(u32::from_le_bytes(rec[0..4].try_into().unwrap()), 0x0a);
        assert_eq!(u32::from_le_bytes(rec[4..8].try_into().unwrap()), 1);
        assert!(rec[8..].iter().all(|&b| b == 0));

        assert_eq!(idle_cursor([3, 3, 3]), Ok(3));
        assert_eq!(idle_cursor([2, 3, 3]), Err(RingError::Full));
        assert_eq!(idle_cursor([RING_SLOTS, 0, 0]), Err(RingError::Corrupt));

        assert_eq!(reserve_control_cursor(0, 0, 255), Ok(None));
        assert_eq!(reserve_control_cursor(1, 2, 255), Ok(Some((255, 0))));

        let req = GrowRequest::decode([7, 3, 9, 1, 0x44, 0]);
        encode_grow_reply(req, true, &mut rec).unwrap();
        assert_eq!(u32::from_le_bytes(rec[0..4].try_into().unwrap()), 8);
        assert_eq!(u32::from_le_bytes(rec[4..8].try_into().unwrap()), 1);
        assert_eq!(u32::from_le_bytes(rec[8..12].try_into().unwrap()), 3);

        assert!(boot_job_ready(3, 6, [1, 1, 1], 1, 1, true, true, 0, 0));
        assert!(!boot_job_ready(0x13, 6, [1, 1, 1], 1, 1, true, true, 0, 0));
        assert!(!boot_job_ready(3, 6, [1, 1, 1], 0, 1, true, true, 0, 0));

        assert_eq!(log_payload_offset(0, 0), Ok(0));
        assert_eq!(log_payload_offset(8, 255), Ok((8 * 256 + 255) * LOG_PAYLOAD_BYTES));
        assert!(log_payload_offset(9, 0).is_err());
    }
}
