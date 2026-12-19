// SPDX-License-Identifier: GPL-2.0-only
// Host model of G15 SUBMIT validation: `Prepared::validate`, `check_compute`,
// `check_attachments`, `copy_list` and their types are pasted from command.rs twice, once as
// is and once checking the compute list on every command, as before. Page-table walks are
// mocked and counted.
#![allow(dead_code, non_camel_case_types, unused_assignments, unused_variables)]
use std::cell::RefCell;
use std::collections::BTreeSet;
use std::ops::Deref;

type Result<T = ()> = std::result::Result<T, i32>;
const EINVAL: i32 = 22;
const ENOENT: i32 = 2;
const EACCES: i32 = 13;
const EPERM: i32 = 1;
const GFP_KERNEL: () = ();
const CMD_RENDER: u32 = 1;
const CMD_COMPUTE: u32 = 2;
const SET_VERTEX_ATTACHMENTS: u32 = 3;
const SET_FRAGMENT_ATTACHMENTS: u32 = 4;
const SET_COMPUTE_ATTACHMENTS: u32 = 5;
const PAGE: u64 = 0x4000;

#[derive(Default)]
struct World {
    /// Unmapped and read-only pages, and CDM stream bases the gate refuses.
    unmapped: BTreeSet<u64>,
    read_only: BTreeSet<u64>,
    gate_fail: BTreeSet<u64>,
    /// Leaf loads of writable (attachment) and other coverage checks.
    write_walks: usize,
    read_walks: usize,
}
thread_local!(static WORLD: RefCell<World> = RefCell::new(World::default()));

mod uapi {
    #[derive(Copy, Clone, Debug, PartialEq, Default)]
    pub struct drm_asahi_attachment {
        pub pointer: u64,
        pub size: u64,
        pub pad: u32,
        pub flags: u32,
    }
    #[derive(Default)]
    pub struct drm_asahi_helper_program {
        pub binary: u32,
        pub cfg: u32,
        pub data: u64,
    }
    #[derive(Default)]
    pub struct drm_asahi_cmd_compute {
        pub flags: u32,
        pub sampler_count: u32,
        pub cdm_ctrl_stream_base: u64,
        pub cdm_ctrl_stream_end: u64,
        pub sampler_heap: u64,
        pub helper: drm_asahi_helper_program,
    }
    #[derive(Default)]
    pub struct drm_asahi_cmd_render;
}
mod mmu {
    use std::marker::PhantomData;
    pub struct Vm;
    pub struct VmReadGuard<'a>(PhantomData<&'a ()>);
    impl Vm {
        pub fn read_lock(&self) -> super::Result<VmReadGuard<'_>> {
            Ok(VmReadGuard(PhantomData))
        }
    }
}
mod timestamp {
    pub struct Bound;
}
mod gate {
    pub fn cdm(_: &mut super::mmu::VmReadGuard<'_>, _: u64, base: u64) -> super::Result {
        super::WORLD.with(|w| {
            if w.borrow().gate_fail.contains(&base) {
                Err(super::EPERM)
            } else {
                Ok(())
            }
        })
    }
}
use std::sync::Arc;

struct KVec<T>(Vec<T>);
impl<T> Deref for KVec<T> {
    type Target = [T];
    fn deref(&self) -> &[T] {
        &self.0
    }
}
impl<T> KVec<T> {
    fn new() -> Self {
        KVec(Vec::new())
    }
    fn with_capacity(n: usize, _: ()) -> Result<Self> {
        Ok(KVec(Vec::with_capacity(n)))
    }
    fn push(&mut self, v: T, _: ()) -> Result {
        self.0.push(v);
        Ok(())
    }
}
struct KBox<T>(T);
impl<T> KBox<T> {
    fn new(v: T, _: ()) -> Result<Self> {
        Ok(KBox(v))
    }
}

/// Visits each page of [start, end), as the leaf walk of `cover` does.
fn cover(_: &mut mmu::VmReadGuard<'_>, start: u64, end: u64, _read: bool, write: bool) -> Result {
    WORLD.with(|w| {
        let mut w = w.borrow_mut();
        let mut page = start & !(PAGE - 1);
        while page < end {
            if write {
                w.write_walks += 1
            } else {
                w.read_walks += 1
            }
            if w.unmapped.contains(&page) {
                return Err(ENOENT);
            }
            if write && w.read_only.contains(&page) {
                return Err(EACCES);
            }
            page += PAGE;
        }
        Ok(())
    })
}

/// The test stream: per entry, kind and payload length as u32, then the payload.
struct Entry<'a> {
    kind: u32,
    barriers: [u16; 2],
    payload: &'a [u8],
}
fn stream(mut bytes: &[u8]) -> impl Iterator<Item = Result<Entry<'_>>> {
    std::iter::from_fn(move || {
        if bytes.is_empty() {
            return None;
        }
        let kind = u32::from_le_bytes(bytes[0..4].try_into().unwrap());
        let len = u32::from_le_bytes(bytes[4..8].try_into().unwrap()) as usize;
        let payload = &bytes[8..8 + len];
        bytes = &bytes[8 + len..];
        Some(Ok(Entry {
            kind,
            barriers: [0; 2],
            payload,
        }))
    })
}
fn words(bytes: &[u8]) -> Vec<u64> {
    bytes
        .chunks(8)
        .map(|c| u64::from_le_bytes(c.try_into().unwrap()))
        .collect()
}
trait Payload: Sized {
    fn decode(bytes: &[u8]) -> Self;
}
impl Payload for uapi::drm_asahi_cmd_compute {
    fn decode(bytes: &[u8]) -> Self {
        let w = words(bytes);
        Self {
            cdm_ctrl_stream_base: w[0],
            cdm_ctrl_stream_end: w[1],
            ..Default::default()
        }
    }
}
impl Payload for uapi::drm_asahi_cmd_render {
    fn decode(_: &[u8]) -> Self {
        Self
    }
}
fn payload<T: Payload>(bytes: &[u8]) -> Result<T> {
    Ok(T::decode(bytes))
}
fn attachment_list(bytes: &[u8]) -> Result<KVec<uapi::drm_asahi_attachment>> {
    let w = words(bytes);
    Ok(KVec(
        w.chunks(2)
            .map(|p| uapi::drm_asahi_attachment {
                pointer: p[0],
                size: p[1],
                ..Default::default()
            })
            .collect(),
    ))
}

mod new {
    use super::*;
    fn check_render(_: &mut CheckedContext<'_, '_>, _: &uapi::drm_asahi_cmd_render) -> Result {
        Ok(())
    }
    pub fn prepared(bytes: &[u8], n: usize) -> Prepared<'_> {
        Prepared {
            bytes,
            resolved: KVec((0..n).map(|_| [0; 4]).collect()),
            counts: [0; 2],
            timestamps: KVec::new(),
        }
    }
    /* new */
}
mod old {
    use super::*;
    fn check_render(_: &mut CheckedContext<'_, '_>, _: &uapi::drm_asahi_cmd_render) -> Result {
        Ok(())
    }
    pub fn prepared(bytes: &[u8], n: usize) -> Prepared<'_> {
        Prepared {
            bytes,
            resolved: KVec((0..n).map(|_| [0; 4]).collect()),
            counts: [0; 2],
            timestamps: KVec::new(),
        }
    }
    /* old */
}

#[derive(Clone)]
enum Op {
    SetCompute(Vec<(u64, u64)>),
    SetVertex(Vec<(u64, u64)>),
    Compute(u64),
    Render,
}

fn encode(ops: &[Op]) -> Vec<u8> {
    let mut out = Vec::new();
    for op in ops {
        let (kind, w): (u32, Vec<u64>) = match op {
            Op::SetCompute(l) => (
                SET_COMPUTE_ATTACHMENTS,
                l.iter().flat_map(|&(p, s)| [p, s]).collect(),
            ),
            Op::SetVertex(l) => (
                SET_VERTEX_ATTACHMENTS,
                l.iter().flat_map(|&(p, s)| [p, s]).collect(),
            ),
            Op::Compute(base) => (CMD_COMPUTE, vec![*base, *base + 0x100]),
            Op::Render => (CMD_RENDER, vec![]),
        };
        out.extend(kind.to_le_bytes());
        out.extend(((w.len() * 8) as u32).to_le_bytes());
        w.iter().for_each(|x| out.extend(x.to_le_bytes()));
    }
    out
}

/// What a validation produced: per command, None for a render or its compute attachments.
type Outcome = Result<Vec<Option<Vec<uapi::drm_asahi_attachment>>>>;

macro_rules! validate {
    ($m:ident, $bytes:expr, $n:expr) => {{
        WORLD.with(|w| {
            let mut w = w.borrow_mut();
            w.write_walks = 0;
            w.read_walks = 0;
        });
        let prepared = $m::prepared($bytes, $n);
        let outcome: Outcome = prepared
            .validate(&$m::Context {
                vm: &mmu::Vm,
                usc_base: 0,
            })
            .map(|s| {
                s.commands
                    .iter()
                    .map(|c| match c {
                        $m::Command::Render(_) => None,
                        $m::Command::Compute(c) => Some(c.0.attachments.0.clone()),
                    })
                    .collect()
            });
        (
            outcome,
            WORLD.with(|w| (w.borrow().write_walks, w.borrow().read_walks)),
        )
    }};
}

/// Validates with both versions; the outcomes must match. Returns (outcome, new and old
/// writable-coverage page visits).
fn both(ops: &[Op]) -> (Outcome, usize, usize) {
    let bytes = encode(ops);
    let n = ops
        .iter()
        .filter(|o| matches!(o, Op::Compute(_) | Op::Render))
        .count();
    let (new, (new_w, new_r)) = validate!(new, &bytes, n);
    let (old, (old_w, old_r)) = validate!(old, &bytes, n);
    assert_eq!(new, old);
    assert_eq!(new_r, old_r, "stream and read-only coverage is unchanged");
    (new, new_w, old_w)
}

fn world(unmapped: &[u64], read_only: &[u64], gate_fail: &[u64]) {
    WORLD.with(|w| {
        let mut w = w.borrow_mut();
        w.unmapped = unmapped.iter().copied().collect();
        w.read_only = read_only.iter().copied().collect();
        w.gate_fail = gate_fail.iter().copied().collect();
    });
}

fn pages(n: u64, at: u64) -> Vec<(u64, u64)> {
    (0..n).map(|i| (at + i * PAGE, 64)).collect()
}

#[test]
fn sixty_four_commands_walk_a_shared_list_once() {
    world(&[], &[], &[]);
    let mut ops = vec![Op::SetCompute(pages(16, 0x10_0000))];
    ops.extend((0..64).map(|i| Op::Compute(0x80_0000 + i * PAGE)));
    let (outcome, new, old) = both(&ops);
    let commands = outcome.unwrap();
    assert_eq!(commands.len(), 64);
    assert!(commands.iter().all(|c| c.as_ref().unwrap().len() == 16));
    assert_eq!((new, old), (16, 1024));
}

#[test]
fn replacement_is_checked_again_and_empty_lists_stay_empty() {
    world(&[], &[], &[]);
    let ops = [
        Op::SetCompute(pages(2, 0x10_0000)),
        Op::Compute(0x80_0000),
        Op::Compute(0x80_4000),
        Op::SetCompute(vec![]),
        Op::Compute(0x80_8000),
        Op::SetCompute(pages(3, 0x20_0000)),
        Op::Render,
        Op::Compute(0x80_c000),
        Op::Compute(0x81_0000),
    ];
    let (outcome, new, old) = both(&ops);
    let lens: Vec<_> = outcome
        .unwrap()
        .iter()
        .map(|c| c.as_ref().map(|l| l.len()))
        .collect();
    assert_eq!(lens, [Some(2), Some(2), Some(0), None, Some(3), Some(3)]);
    assert_eq!((new, old), (5, 10));
}

#[test]
fn an_unused_list_is_never_checked() {
    // The first list has no writable mapping, but no command uses it.
    world(&[], &[0x10_0000], &[]);
    let ops = [
        Op::SetCompute(pages(1, 0x10_0000)),
        Op::SetCompute(pages(1, 0x20_0000)),
        Op::Compute(0x80_0000),
    ];
    assert_eq!(both(&ops).0.unwrap().len(), 1);
    assert!(both(&[Op::SetCompute(pages(1, 0x10_0000)), Op::Render])
        .0
        .is_ok());
}

#[test]
fn errors_are_unchanged() {
    // A read-only attachment fails at its first command.
    world(&[], &[0x10_4000], &[]);
    assert_eq!(
        both(&[Op::SetCompute(pages(2, 0x10_0000)), Op::Compute(0x80_0000)]).0,
        Err(EACCES)
    );
    // The first command's stream is checked before the list.
    world(&[0x80_0000], &[0x10_4000], &[]);
    assert_eq!(
        both(&[Op::SetCompute(pages(2, 0x10_0000)), Op::Compute(0x80_0000)]).0,
        Err(ENOENT)
    );
    // A failing stream gate on the second sharer still refuses the submission.
    world(&[], &[], &[0x80_4000]);
    let ops = [
        Op::SetCompute(pages(2, 0x10_0000)),
        Op::Compute(0x80_0000),
        Op::Compute(0x80_4000),
    ];
    assert_eq!(both(&ops).0, Err(EPERM));
    // So does an unmapped stream of the second sharer.
    world(&[0x80_4000], &[], &[]);
    assert_eq!(both(&ops).0, Err(ENOENT));
}

#[test]
fn random_streams_match_the_old_validation() {
    let mut seed = 0x9e37_79b9_7f4a_7c15_u64;
    let mut rand = |n: u64| {
        seed = seed
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        (seed >> 33) % n
    };
    for _ in 0..2000 {
        let bad: Vec<u64> = (0..rand(3)).map(|_| 0x10_0000 + rand(8) * PAGE).collect();
        let ro: Vec<u64> = (0..rand(3)).map(|_| 0x10_0000 + rand(8) * PAGE).collect();
        let gate: Vec<u64> = (0..rand(2)).map(|_| 0x80_0000 + rand(8) * PAGE).collect();
        world(&bad, &ro, &gate);
        let ops: Vec<Op> = (0..rand(12) + 1)
            .map(|_| match rand(5) {
                0 => Op::SetCompute(pages(rand(4), 0x10_0000 + rand(5) * PAGE)),
                1 => Op::SetVertex(pages(rand(2), 0x10_0000 + rand(8) * PAGE)),
                2 => Op::Render,
                _ => Op::Compute(0x80_0000 + rand(8) * PAGE),
            })
            .collect();
        let (_, new, old) = both(&ops);
        assert!(new <= old);
    }
}
