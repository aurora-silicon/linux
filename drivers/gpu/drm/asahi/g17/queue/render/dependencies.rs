// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Render predecessors retained while a physical pair is prepared off-lock.

use super::{retirement::Tracker, Pair};
use crate::g17::{
    dependency::Frontier,
    fw::kick::KickDependency,
    job::{self, Packet},
    status::VmStatus,
};
use crate::hw::t8140::queues::RENDER_DEPTH_MAX;
use kernel::{prelude::*, sync::Arc};

struct Predecessor {
    published: u64,
    packet: Arc<Packet>,
    word: u64,
    ta_word: u64,
}

/// A loan of the graph cannot hide work already published on that pair. Fence
/// status remains live through the retained Packet, even while its storage is away.
pub(crate) struct Dependencies {
    owner: Option<u64>,
    entries: Tracker<Predecessor>,
}

fn include(
    frontier: &mut Frontier,
    status: &Arc<VmStatus>,
    prefix: Option<u64>,
    packet: &Arc<Packet>,
    word: u64,
    compute: bool,
) -> Result {
    if !Arc::ptr_eq(packet.completion.status(), status) {
        return Ok(());
    }
    if !job::Order::contains(prefix, packet.order.sequence) {
        return Ok(());
    }
    let status = packet.completion.scheduler_fence_status();
    frontier.include(prefix, packet.order.sequence, status, word)?;
    // A compute consumer's firmware wait ends once firmware retires this group, even unexecuted
    // after a restart, so it may then read output the group never wrote. Render consumers of the
    // same owner follow the group on its pair, and a replay keeps that order.
    if compute && status == 0 {
        packet.completion.note_firmware_consumer();
    }
    Ok(())
}

impl Dependencies {
    pub(crate) fn new() -> Result<Self> {
        Ok(Self {
            owner: None,
            entries: Tracker::with_capacity(RENDER_DEPTH_MAX as usize)?,
        })
    }

    pub(crate) fn clear(&mut self) {
        self.owner = None;
        self.entries.clear();
    }

    pub(crate) fn contains_packet(&self, packet: &Arc<Packet>) -> bool {
        self.entries
            .iter()
            .any(|entry| Arc::ptr_eq(&entry.packet, packet))
    }

    pub(crate) fn collect(
        &self,
        owner: u64,
        status: &Arc<VmStatus>,
        prefix: Option<u64>,
        frontier: &mut Frontier,
        compute: bool,
    ) -> Result {
        if self.owner != Some(owner) || prefix.is_none() {
            return Ok(());
        }
        for entry in self.entries.iter() {
            include(frontier, status, prefix, &entry.packet, entry.word, compute)?;
        }
        Ok(())
    }
    pub(crate) fn collect_tiling(
        &self,
        owner: u64,
        status: &Arc<VmStatus>,
        prefix: Option<u64>,
        frontier: &mut Frontier,
    ) -> Result {
        if self.owner != Some(owner) || prefix.is_none() {
            return Ok(());
        }
        for entry in self.entries.iter() {
            include(frontier, status, prefix, &entry.packet, entry.ta_word, false)?;
        }
        Ok(())
    }
}

impl Pair {
    /// Incrementally synchronizes `out` with `self.active` using each active
    /// entry's strictly monotonic `published` id. Steady-state borrows perform
    /// zero `Arc` clones/drops, publications push one entry, and retirements
    /// pop from the front; any mismatch falls back to a full rebuild.
    pub(crate) fn sync_dependencies_into(&self, out: &mut Dependencies) {
        out.owner = self.owner;
        let Some(active_front) = self.active.front() else {
            out.entries.clear();
            return;
        };
        while out
            .entries
            .front()
            .is_some_and(|entry| entry.published < active_front.published)
        {
            out.entries.pop();
        }
        let aligned = match (out.entries.front(), out.entries.back()) {
            (Some(first), Some(last)) => {
                let len = out.entries.len();
                len <= self.active.len()
                    && first.published == active_front.published
                    && Arc::ptr_eq(&first.packet, &active_front.packet)
                    && self.active.get(len - 1).is_some_and(|entry| {
                        entry.published == last.published
                            && Arc::ptr_eq(&entry.packet, &last.packet)
                    })
            }
            _ => true,
        };
        if !aligned {
            out.entries.clear();
        }
        let synced = out.entries.len();
        if synced == self.active.len() {
            return;
        }
        let ta_qid = self.qids()[0];
        let qid = self.qids()[1];
        for index in synced..self.active.len() {
            let Some(entry) = self.active.get(index) else {
                break;
            };
            let _ = out.entries.push(Predecessor {
                published: entry.published,
                packet: entry.packet.clone(),
                ta_word: KickDependency::new(ta_qid, entry.kicks[0])
                    .map_or(u64::MAX, KickDependency::word),
                word: KickDependency::new(qid, entry.kicks[1])
                    .map_or(u64::MAX, KickDependency::word),
            });
        }
    }

    pub(crate) fn collect_dependencies(
        &self,
        owner: u64,
        status: &Arc<VmStatus>,
        prefix: Option<u64>,
        frontier: &mut Frontier,
        compute: bool,
    ) -> Result {
        if self.owner != Some(owner) || prefix.is_none() {
            return Ok(());
        }
        let qid = self.qids()[1];
        for entry in self.active.iter() {
            let word =
                KickDependency::new(qid, entry.kicks[1]).map_or(u64::MAX, KickDependency::word);
            include(frontier, status, prefix, &entry.packet, word, compute)?;
        }
        Ok(())
    }
    pub(crate) fn collect_tiling_dependencies(
        &self,
        owner: u64,
        status: &Arc<VmStatus>,
        prefix: Option<u64>,
        frontier: &mut Frontier,
    ) -> Result {
        if self.owner != Some(owner) || prefix.is_none() {
            return Ok(());
        }
        let qid = self.qids()[0];
        for entry in self.active.iter() {
            let word =
                KickDependency::new(qid, entry.kicks[0]).map_or(u64::MAX, KickDependency::word);
            include(frontier, status, prefix, &entry.packet, word, false)?;
        }
        Ok(())
    }
}
