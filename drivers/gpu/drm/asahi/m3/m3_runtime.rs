// SPDX-License-Identifier: GPL-2.0-only OR MIT
use core::{mem::ManuallyDrop, sync::atomic::Ordering};
use kernel::{device::Core, platform, prelude::*, soc::apple::rtkit, sync::Arc,
    time::{Instant, Monotonic, Delta, delay::{fsleep, udelay}}};
use crate::{driver, mmu, m3::m3_device::Device, m3::m3_config::Config, m3::m3_rtkit};

#[path = "m3_batch_policy.rs"]
pub(crate) mod policy;
const _: () = assert!(policy::SLOTS == crate::m3::m3_pass_layout::SLOTS);

enum NativeJob {Compute(crate::m3::m3_compute::Compute),Render(crate::m3::m3_render::Render)}
/// Completion-worker outcome.
pub(crate) enum Service {Idle,Progress,Waiting(u64)}
/// The published batch: its commands in order, as (packet, command index).
struct Batch {
    entries: KVec<(Arc<crate::m3::m3_submit::Packet>,usize)>,
    index: usize, kind: usize, first: crate::m3::m3_submit::Command,
    preparation_ns: i64, previous_events: u64, expected_events: u64,
    start: Instant<Monotonic>, measure: bool, doorbell_counter_ns: i64,
    /// Render: first pass slot and the batch's last draw number.
    base: usize, last_draw: u64, publication_tick:u64,
    polling_ns: i64, polls: u64, stamp_ns: i64, first_event_ns: i64, events_ns: i64,
    completion_ns: [i64;4],
    /// First successful stamp observations and the preceding incomplete reads, in 24 MHz ticks.
    fragment_host_tick:u64, fragment_fw_tick:u64,
    fragment_host_pending_tick:u64, fragment_fw_pending_tick:u64,
    pipes_idle_tick:u64,
    coalesced_stamps: u64,
    mixed: Option<MixedBatch>,
}
struct MixedBatch {compute_index:usize, renders:usize, computes:usize, dependencies:usize}
#[derive(Clone, Copy, Default)]
struct GeometryTiming {
    width: u16, height: u16, samples: u8, count: u64,
    prepare_ns: i64, active_ns: i64, gpu_ns: u64,
    tiling_ns: u64, fragment_ns: u64, max_fragment_ns: u64,
    polling_ns: i64, retirement_ns: i64, sleeping_ns: i64, polls: u64,
    stamp_ns:i64, first_event_ns:i64, events_ns:i64, pickup_ns:i64, tail_ns:i64,
    completion_ns: [i64;4],
}
impl NativeJob {
    fn complete(&mut self)->Result<bool> {match self {Self::Compute(j)=>j.complete(),Self::Render(j)=>j.complete()}}
    fn log(&mut self,dev:&driver::AsahiDrmDevice)->Result {match self {Self::Compute(j)=>j.log(dev),Self::Render(j)=>j.log(dev)}}
    fn batch_gpu_span(&mut self)->Result<[u64;2]> {match self {Self::Compute(j)=>j.batch_gpu_span(),Self::Render(j)=>j.batch_gpu_span()}}
}
struct Inner {
    transport: rtkit::RtKit<m3_rtkit::Operations>,
    state: Arc<m3_rtkit::State>,
    jobs: KVec<NativeJob>,
    packets: KVec<Arc<crate::m3::m3_submit::Packet>>,
    /// Packets not yet (fully) published: (packet, next command index), most urgent first.
    pending: KVec<(Arc<crate::m3::m3_submit::Packet>,usize)>,
    /// Published batches, oldest first. More than one only with asahi.m3_pipeline_depth > 1.
    active: KVec<Batch>,
    gpu_pending: bool,
    active_power_last: Option<Instant<Monotonic>>,
    active_power_samples: u32,
    fault_captured: bool,
    timing: [[i64;7];2],
    render_batches: [u64;crate::m3::m3_pass_layout::SLOTS],
    geometry: [GeometryTiming; 32],
    geometry_overflow: u64,
    /// Whether a T8122 job verdict line was already emitted for the current job, so the
    /// execute-path fallback does not add a second one. T8122 only.
    t8122_verdict: bool,
    /// The step the firmware boot sequence has reached, for the T8122 boot verdict. T8122 only.
    boot_step: crate::m3::t8122_start::BootStep,
    /// Packets that joined a batch started by an earlier packet (debug summary).
    coalesced_packets: u64,
    coalesced_render_stamps: u64,
    mixed_batches:u64,
    /// Recent measured render GPU time per pass by VM. Smoothed over batches;
    /// replacing the least recently measured VM does not retain its mappings.
    pass_cost: policy::PassCosts,
    /// Latched only after the isolated InitBM draw fully retired.
    render_initialized: bool,
    config: Config,
    uat: mmu::Uat,
    /// The firmware's view of the host window (the shared L2 the firmware walks), kept in step
    /// with the kernel VM's shadow window before the firmware is given new kernel addresses.
    window: crate::g15::uat::Window,
    drm: driver::AsahiDevRef,
    device: Device,
}
impl Inner {
    /// Latch before allocating diagnostics, once per runtime. Called under
    /// its mutex even for errors outside the active-job polling loop.
    fn capture_fault(&mut self, primary: Error) {
        self.state.health.mark_failed();
        if self.fault_captured { return; }
        self.fault_captured = true;
        // 7.1.12 also published a devcoredump of the firmware objects here; 7.2's kernel crate
        // has no devcoredump binding, so the first error is only logged.
        dev_err!(self.drm.as_ref(), "M3: first GPU failure: {:?} (GPU work pending: {})\n",
            primary, self.gpu_pending);
    }

    /// Record a batch that failed or never retired. Mark the GPU failed first,
    /// so that a failing diagnostic read cannot leave a job that never retired
    /// behind a device that still reports itself healthy.
    fn fail(&mut self, index: usize, vm: &mmu::Vm, primary: Error) {
        self.capture_fault(primary);
        if crate::m3::t8122_start::is_t8122(self.device.soc()) {
            let pstate=self.device.pstate_register().ok();
            // The job's first GPU start timestamp: nonzero means the firmware dispatched it,
            // whatever the power state reads at the timeout.
            let start_stamp=self.jobs[index].batch_gpu_span().ok().map(|span| span[0]);
            crate::m3::t8122_start::job_failed_verdict(self.drm.as_ref().as_ref(),primary,start_stamp,pstate,self.state.health.crashed());
            self.t8122_verdict=true;
        }
        let events=self.state.event_messages.load(Ordering::Acquire);
        if let Err(e) = self.jobs[index].log(&self.drm) {
            dev_err!(self.drm.as_ref(), "M3 job diagnostics failed: {:?}\n", e);
        }
        if let Err(e) = self.device.log_engine_state(vm) {
            dev_err!(self.drm.as_ref(), "M3 engine diagnostics failed: {:?}\n", e);
        }
        let _=self.config.log_recovery_state(&self.drm,events);
        if crate::m3::m3_params::g15_debug(crate::m3::m3_params::G15Debug::M3ResumeAfterFault) {
            if let Err(e)=self.resume_experiment(index, vm) {
                dev_err!(self.drm.as_ref(),"M3: resume-after-fault: stopped by {:?}\n",e);
            }
        }
    }
    /// asahi.g15_debug bit 56. Wait up to 100 ms for the firmware to report
    /// that it halted, resume it, and log every change of the halt words,
    /// the engine state, the failed job's retirement, whether every queue
    /// message was consumed and the event count for about half a second,
    /// then the event ring entries the host has not consumed. The GPU stays
    /// marked failed; the event ring's read index is not advanced.
    fn resume_experiment(&mut self, index: usize, vm: &mmu::Vm) -> Result {
        let start=Instant::<Monotonic>::now();
        let mut halt=self.config.halt_state()?;
        while halt.1==0 && start.elapsed()<Delta::from_millis(100) {
            fsleep(Delta::from_millis(1));
            halt=self.config.halt_state()?;
        }
        if halt.1==0 {
            dev_info!(self.drm.as_ref(),"M3: resume-after-fault: the firmware did not halt within 100 ms (halt_count={} resume={}); not resuming\n",halt.0,halt.2);
            return Ok(());
        }
        dev_info!(self.drm.as_ref(),"M3: resume-after-fault: the firmware halted (halt_count={} halted={}); clearing halted and setting resume\n",halt.0,halt.1);
        self.config.resume_halted()?;
        let resumed=Instant::<Monotonic>::now();
        let mut last=None;
        for _ in 0..500 {
            let halt=self.config.halt_state()?;
            // 0: idle and no fault bits, 1: an engine is busy, 2: fault bits set.
            let engines=match self.device.check_idle() {Ok(())=>0u8,Err(e) if e==EBUSY=>1,Err(_)=>2};
            let complete=self.jobs[index].complete().unwrap_or(false);
            // 0: queues not drained, 1: every submitted queue message consumed, 2: read failed.
            let pipes=match self.config.pipes_idle() {Ok(false)=>0u8,Ok(true)=>1,Err(_)=>2};
            let events=self.state.event_messages.load(Ordering::Acquire);
            let crashed=self.state.health.crashed();
            let now=(halt,engines,complete,pipes,events,crashed);
            if last!=Some(now) {
                dev_info!(self.drm.as_ref(),"M3: resume-after-fault: +{}us: halt_count={} halted={} resume={} engines={} job_complete={} pipes_idle={} event_messages={} crashed={}\n",
                    resumed.elapsed().as_nanos()/1000,halt.0,halt.1,halt.2,engines,complete,pipes,events,crashed);
                last=Some(now);
            }
            if crashed {break;}
            fsleep(Delta::from_millis(1));
        }
        self.jobs[index].log(&self.drm)?;
        self.device.log_engine_state(vm)?;
        self.config.log_event_ring(&self.drm)?;
        let events=self.state.event_messages.load(Ordering::Acquire);
        self.config.log_recovery_state(&self.drm,events)
    }
}
impl Inner {
    /// Fail every packet not yet fully published. Their fences signal with the error. One that no
    /// batch ever included releases its VM job guard first, so its VM isn't quarantined for work
    /// the firmware never saw. One that may have been published keeps it: a partly published
    /// packet, or one whose batch `fail_active` has already drained from `active`.
    fn fail_pending(&mut self, error: Error) {
        for (packet,_) in self.pending.drain_all() {
            if policy::release_unpublished(packet.may_be_published()) {packet.release_guard();}
            packet.finish(Err(error));
        }
    }
    /// A published batch failed or never retired: latch the fault, log it, and fail its
    /// packets. The packets stay retained (with their VM job guards) until teardown, because
    /// the firmware has not provably stopped using their memory.
    fn fail_active(&mut self, error: Error) {
        let _=self.config.performance_request(self.device.soc().chip_id,false);
        if let Some((index,vm))=self.active.first().map(|b|(b.index,b.entries[0].0.vm.clone())) {
            self.log_owners(error);
            self.fail(index,&vm,error);
        } else {self.capture_fault(error);}
        for batch in self.active.drain_all() {Self::finish_all(&batch.entries,Err(error));}
        self.fail_pending(error);
    }
    /// Name the processes whose published commands were in flight when the GPU failed. Batches
    /// in flight share one VM, so this is normally one process; a VM shared between processes
    /// names each submitter once (the first four).
    fn log_owners(&self, error: Error) {
        let commands:usize=self.active.iter().map(|b|b.entries.len()).sum();
        let mut logged=[0i32;4];
        let mut count=0;
        for (packet,_) in self.active.iter().flat_map(|b|b.entries.iter()) {
            let owner=&packet.owner;
            if logged[..count].contains(&owner.pid) {continue;}
            if count==logged.len() {break;}
            dev_err!(self.drm.as_ref(),"M3 failed work owner: VM={} process {} pid {} thread {} (error {:?}, {} commands in flight)\n",
                packet.vm.id(),owner.process(),owner.pid,owner.thread(),error,commands);
            logged[count]=owner.pid;count+=1;
        }
    }
    /// Hardware completion is separate from fence signaling: cancellation can win the
    /// signal race while the DMA guard must survive until its final published batch retires.
    fn packet_active(&self, packet:&Arc<crate::m3::m3_submit::Packet>)->bool {
        self.active.iter().any(|b|b.entries.iter().any(|(p,_)|Arc::ptr_eq(p,packet)))
    }
    fn retire_packets(&mut self,entries:&[(Arc<crate::m3::m3_submit::Packet>,usize)]) {
        for (packet,_) in entries {
            let pending=self.pending.iter().any(|(p,_)|Arc::ptr_eq(p,packet));
            if policy::packet_retired(pending,self.packet_active(packet)) {packet.retired();}
        }
        // Keep exactly active DMA owners. Successful retirement may precede a VM switch.
        self.packets.retain(|p| self.active.iter().any(|b|b.entries.iter().any(|(q,_)|Arc::ptr_eq(p,q))));
    }
    fn fail_front(&mut self,error:Error) {
        if let Ok((packet,_))=self.pending.remove(0) {
            if !self.packet_active(&packet) && !self.fault_captured {packet.release_guard();}
            packet.finish(Err(error));
        }
    }
    /// Signal every packet of `entries` (packets that continue past the batch included).
    fn finish_all(entries:&[(Arc<crate::m3::m3_submit::Packet>,usize)],result:Result) {
        for (packet,_) in entries {packet.finish(result);}
    }
    /// Choose the next batch from the front of `pending`: the front packet's next commands of
    /// one engine, and for render also the leading render commands of following packets of the
    /// same VM, up to the ordered-batch limit.
    fn next_batch(&self,max:usize)->Result<KVec<(Arc<crate::m3::m3_submit::Packet>,usize)>> {
        let mut entries=KVec::new();
        let Some((packet,next))=self.pending.first() else {return Ok(entries);};
        let mixed=policy::mixed_prefix(crate::m3::m3_params::mixed_batch(),
            self.device.soc().chip_id,self.render_initialized,self.active.is_empty(),
            packet.commands[*next..].iter().map(|c|matches!(c,crate::m3::m3_submit::Command::Render{..})));
        if mixed>0 {
            for index in *next..*next+mixed {entries.push((packet.clone(),index),GFP_KERNEL)?;}
            return Ok(entries);
        }
        let render=matches!(packet.commands[*next],crate::m3::m3_submit::Command::Render{..});
        let limit=if render {
            // The first render draw initializes the shared buffer manager (InitBM) and opens
            // both queues. Publish it alone: appending later draws first advances the shared
            // manager and event counters it starts from, and on J613 the second pass's
            // fragment then fails with firmware error event 4 (draw=2 batch=2).
            let started=self.jobs.iter().any(|job| matches!(job,NativeJob::Render(j) if j.started()));
            if started {crate::m3::m3_params::render_batch_size().min(max).max(1)} else {1}
        } else {
            crate::m3::m3_params::compute_batch_size()
                .clamp(1,crate::m3::m3_compute_storage::SLOTS)
        };
        let same_engine=|c:&crate::m3::m3_submit::Command| render==matches!(c,crate::m3::m3_submit::Command::Render{..});
        let per_pass=self.pass_cost.get(packet.vm.id());
        let budget=crate::m3::m3_params::render_batch_budget_ns(self.device.soc());
        let in_flight:usize=self.active.iter().map(|b|b.entries.len()).sum();
        for (position,(candidate,start)) in self.pending.iter().enumerate() {
            // Later packets join only render batches, only from their first command, and only
            // for the VM the batch is bound to, while the batch's expected GPU time is within
            // the budget.
            if position>0 && !policy::may_join(render,*start,candidate.vm.same(&packet.vm),candidate.urgency==packet.urgency) {break;}
            let mut index=*start;
            while index<candidate.commands.len() && entries.len()<limit && same_engine(&candidate.commands[index]) {
                if render && !policy::within_budget(per_pass,budget,in_flight+entries.len()) {return Ok(entries);}
                entries.push((candidate.clone(),index),GFP_KERNEL)?;
                index+=1;
            }
            // Stop at the batch limit or where a packet continues with other commands.
            if entries.len()>=limit || index<candidate.commands.len() {break;}
        }
        Ok(entries)
    }
    /// Whether the front pending work may be published behind the in-flight batches, and if so
    /// in which pass slot it starts and how many passes it may use.
    fn pipeline_slot(&mut self)->Result<Option<(usize,usize)>> {
        let Some(last)=self.active.last() else {return Ok(Some((0,crate::m3::m3_pass_layout::SLOTS)));};
        if !self.render_initialized {return Ok(None);}
        // While the firmware's ceiling is above the runtime cap's fallback, the thermal limit
        // moves and checks the cap only at a retirement with no later batch in flight. Let the
        // pipeline drain once the last check is 500 ms old, so a client that keeps it full
        // cannot hold the cap where it is.
        if !self.config.overlap_allowed() {return Ok(None);}
        let Some((packet,next))=self.pending.first() else {return Ok(None);};
        if !matches!(packet.commands[*next],crate::m3::m3_submit::Command::Render{..})
            || self.active.iter().any(|b| b.kind!=0) || !packet.vm.same(&last.entries[0].0.vm) {return Ok(None);}
        let in_flight:usize=self.active.iter().map(|b|b.entries.len()).sum();
        let Some(room)=policy::pipeline_room(crate::m3::m3_params::pipeline_depth(self.device.soc()),
            self.active.len(),in_flight,last.base,last.entries.len()) else {return Ok(None);};
        // Yield at the next retirement when more urgent work is already waiting.
        if policy::urgent_waiting(self.pending.iter().map(|(p,_)|p.urgency),
            last.entries[0].0.urgency) {return Ok(None);}
        if !policy::within_budget(self.pass_cost.get(packet.vm.id()),
            crate::m3::m3_params::render_batch_budget_ns(self.device.soc()),in_flight) {return Ok(None);}
        if !policy::overlap_ready(self.render_initialized,true,true,true,
            self.config.pipe_free(0)? && self.config.pipe_free(1)?) {return Ok(None);}
        Ok(Some(room))
    }
    /// Stop extending the pipeline before any stamp reaches zero. The final
    /// active batch must pass poll_active's stamp/queue/event/pipe checks and
    /// configured SoC MMIO checks before either epoch can change.
    fn reseed_stamp_epochs(&mut self)->Result<bool> {
        let reseed=self.jobs.iter().any(|job|match job {
            NativeJob::Render(j)=>j.stamps_need_reseed(),
            NativeJob::Compute(j)=>j.stamps_need_reseed(),
        });
        if !reseed {return Ok(true);}
        if !self.active.is_empty() {return Ok(false);}
        for job in &mut self.jobs {
            match job {
                NativeJob::Render(j) if j.stamps_need_reseed()=>j.reseed_stamps()?,
                NativeJob::Compute(j) if j.stamps_need_reseed()=>j.reseed_stamps()?,
                _=>{},
            }
        }
        crate::m3::agx_memory::publish();
        crate::mem::sync();
        Ok(true)
    }
    /// Publish pending batches while allowed: one when none is active, more behind it with
    /// asahi.m3_pipeline_depth > 1. Returns whether anything was published or failed.
    fn publish_next(&mut self)->bool {
        let mut progress=false;
        while !self.pending.is_empty() && self.state.healthy() {
            match self.reseed_stamp_epochs() {
                Ok(true)=>{},
                Ok(false)=>break,
                Err(error)=>{self.fail_active(error);return true;},
            }
            let overlap=!self.active.is_empty();
            let (base,max)=match self.pipeline_slot() {
                Ok(Some(slot))=>slot,
                Ok(None)=>break,
                Err(error)=>{self.fail_active(error);return true;}
            };
            let entries=match self.next_batch(max) {
                Ok(entries) if !entries.is_empty()=>entries,
                _=>{self.fail_front(ENOMEM);progress=true;continue;},
            };
            match self.publish(&entries,base,overlap) {
                Ok(batch)=>{
                    // Consume the published commands from `pending`.
                    let Some((last,last_index))=entries.last().map(|(p,i)|(p.clone(),*i)) else {break;};
                    while let Some((packet,_))=self.pending.first() {
                        if Arc::ptr_eq(packet,&last) {
                            if last_index+1==last.commands.len() {let _=self.pending.remove(0);}
                            else {self.pending[0].1=last_index+1;}
                            break;
                        }
                        let _=self.pending.remove(0);
                    }
                    if self.active.push(batch,GFP_KERNEL).is_err() {
                        // Published but untracked: it can never be retired.
                        self.capture_fault(ENOMEM);Self::finish_all(&entries,Err(ENOMEM));
                        self.fail_active(ENOMEM);return true;
                    }
                    progress=true;
                }
                Err((error,published))=>{
                    if published {
                        if crate::m3::t8122_start::is_t8122(self.device.soc()) && !self.t8122_verdict {
                            crate::m3::t8122_start::job_setup_failed_verdict(self.drm.as_ref().as_ref(),error);
                            self.t8122_verdict=true;
                        }
                        // A live ring WRITE or doorbell may have been published: keep packets
                        // retained (self.packets) and fail them and everything in flight.
                        self.capture_fault(error);
                        Self::finish_all(&entries,Err(error));
                        self.fail_active(error);
                        self.fail_pending(error);
                        return true;
                    } else if overlap && error==EBUSY {
                        // Not publishable behind the running batch (new VM binding or storage
                        // growth): wait for it to retire.
                        break;
                    } else {
                        // Nothing reached the firmware: fail only the front packet, as a failed
                        // execute() did before publication.
                        self.fail_front(error);
                        progress=true;
                    }
                }
            }
        }
        progress
    }
    /// Prepare and publish one batch. On error, reports whether firmware may see its writes.
    fn publish(&mut self,entries:&[(Arc<crate::m3::m3_submit::Packet>,usize)],base:usize,overlap:bool)->core::result::Result<Batch,(Error,bool)> {
        let render=entries.iter().any(|(p,i)|matches!(p.commands[*i],crate::m3::m3_submit::Command::Render{..}));
        let compute=entries.iter().any(|(p,i)|matches!(p.commands[*i],crate::m3::m3_submit::Command::Compute(_)));
        if render && compute {return self.publish_mixed(entries,base,overlap);}
        let early=|e:Error|(e,false);
        let (packet,first_index)=(&entries[0].0,entries[0].1);
        let control=packet.commands[first_index];
        let batch_count=entries.len();
        let prepare=Instant::<Monotonic>::now();
        // All host bookkeeping is reserved before mutating shared producer state.
        // No allocation may fail after publication and lose a DMA owner.
        self.active.reserve(1,GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        self.packets.reserve(entries.len(),GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        let mut owned=KVec::with_capacity(batch_count,GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        for (p,i) in entries {owned.push((p.clone(),*i),GFP_KERNEL).map_err(|_|early(ENOMEM))?;}

        // Retain the batch's packets (and their VM job guards) until it retires; with batches
        // in flight, also those of the earlier ones.
        if !overlap {self.packets.clear();}
        for (p,_) in entries {
            if !self.packets.iter().any(|q| Arc::ptr_eq(q,p)) {self.packets.push(p.clone(),GFP_KERNEL).map_err(|_|early(ENOMEM))?;}
        }
        // Before any producer state changes: an append the overlapping firmware consumes, or a
        // partial publication, makes these packets visible to it.
        for (p,_) in entries {p.mark_published();}
        let found=self.jobs.iter().position(|job| matches!((job,control),
            (NativeJob::Compute(_),crate::m3::m3_submit::Command::Compute(_)) |
            (NativeJob::Render(_),crate::m3::m3_submit::Command::Render{..})));
        let index=found.unwrap_or(self.jobs.len());
        if found.is_none() {
            let job=match control {
                crate::m3::m3_submit::Command::Compute(c)=>NativeJob::Compute(crate::m3::m3_compute::Compute::new(&self.drm,&self.uat,&packet.vm,self.config.stats_region().map_err(early)?,c,self.device.soc().registers,self.device.firmware().profile()).map_err(early)?),
                crate::m3::m3_submit::Command::Render{..}=>NativeJob::Render(crate::m3::m3_render::Render::new(&self.drm,&self.uat,&packet.vm,self.config.render_stats().map_err(early)?,self.device.soc().clusters,self.device.soc().registers,self.device.firmware().profile()).map_err(early)?),
            };
            self.jobs.push(job,GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        } else {
            match (&mut self.jobs[index],control) {
                (NativeJob::Render(_),crate::m3::m3_submit::Command::Render{..})=>{},
                (NativeJob::Compute(j),crate::m3::m3_submit::Command::Compute(c))=>j.replay(&self.uat,&packet.vm,c).map_err(early)?,
                _=>return Err(early(ENOTSUPP)),
            }
        }
        if let NativeJob::Compute(j)=&mut self.jobs[index] {
            let prepared=(||->Result {
                for (slot,(p,next)) in entries.iter().enumerate() {
                    if slot!=0 {
                        let crate::m3::m3_submit::Command::Compute(c)=p.commands[*next] else {return Err(EINVAL);};
                        j.append(c)?;
                    }
                    let timestamps=p.timestamp_addresses(*next);
                    let coalesce=crate::m3::m3_compute_storage::coalesce_stamp_flush(
                        p.wide_visibility[*next],timestamps,slot+1==batch_count);
                    j.prepare_completion(coalesce)?;
                    j.set_user_timestamps(timestamps)?;
                    j.set_attachments(&p.attachments[*next])?;
                }
                Ok(())
            })();
            if let Err(error)=prepared {
                j.abort_batch().map_err(|e|(e,true))?;
                if found.is_none() {drop(self.jobs.remove(index).map_err(|_|early(EIO))?);}
                return Err(early(error));
            }
        }
        let mut coalesced_stamps=0;
        let coalesce_render=crate::m3::m3_params::render_stamp_coalesce();
        let internal_timestamps=crate::m3::m3_params::render_internal_timestamps();
        let chip=self.device.soc().chip_id;
        if let NativeJob::Render(j)=&mut self.jobs[index] {
            let mut commands=KVec::with_capacity(batch_count,GFP_KERNEL).map_err(|_|early(ENOMEM))?;
            for (p,next) in entries {commands.push(p.commands[*next],GFP_KERNEL).map_err(|_|early(ENOMEM))?;}
            j.begin_batch(&self.drm,&self.uat,&packet.vm,&commands,base,overlap).map_err(early)?;
            let prepared=(||->Result {
                for (slot,(p,next)) in entries.iter().enumerate() {
                    let crate::m3::m3_submit::Command::Render{command,usc}=p.commands[*next] else {return Err(EINVAL);};
                    let timestamps=p.render_timestamp_addresses(*next);
                    let coalesce=policy::coalesce_render_stamps(coalesce_render,chip,
                        overlap,slot,batch_count,timestamps);
                    let timed=timestamps.map(|pair|policy::stage_timestamps(internal_timestamps,chip,pair));
                    j.append(command,usc,coalesce,timed)?;
                    j.set_user_timestamps(timestamps)?;
                    j.set_attachments(&p.render_attachments[*next])?;
                    coalesced_stamps+=u64::from(coalesce);
                }
                Ok(())
            })();
            if let Err(error)=prepared {
                // Running firmware can consume append's WRITE updates without a new doorbell.
                // Even an append that returns an error may have changed shared counters or one
                // pipe. Do not rewind live producer state or let the caller release owners and
                // reuse these slots. Its published-error path stops scheduling and retains them.
                if overlap {return Err((error,true));}
                j.abort_batch().map_err(|e|(e,true))?;
                return Err(early(error));
            }
        }
        let preparation_ns=prepare.elapsed().as_nanos();
        // The batch's kernel objects may have created leaf tables in the host window: link
        // them into the firmware's shared L2 before it is told about the batch. A failure
        // means the window no longer matches what the firmware may walk: stop scheduling and
        // retain the batch, as for a published error.
        if let Err(error)=self.window.sync_all(&self.uat) {
            return Err((error,true));
        }
        // The command aliases live in the context-0 lower tree, which has no bind slot on the
        // adopted UAT (7.1.12 gave it the fixed slot 0), so remapping one invalidates nothing:
        // drop context 0's non-global entries before the firmware fetches the new ones.
        crate::mem::sync();
        crate::mem::tlbi_asid(0);
        crate::mem::sync();
        self.t8122_verdict=false;
        let previous_events=self.config.completed_events;
        if self.device.firmware().profile() == super::m3_profile::Profile::Extended {
            packet.vm.mark_binding_published().map_err(early)?;
        }
        let publication_tick=if crate::debug::debug_enabled(crate::debug::DebugFlags::M3PassTiming) {physical_counter()} else {0};
        self.state.health.set_gpu_pending(true);
        self.gpu_pending = true;
        let late=|e:Error|(e,true);
        let expected_events=match &self.jobs[index] {
            NativeJob::Compute(j)=>{
                self.config.submit_queue(2,j.queue(),j.head(),2,j.first()).map_err(late)?;
                Pin::new(&mut self.transport).send_message(0x21,0x0083000000000002).map_err(late)?;1
            },
            NativeJob::Render(j)=>{
                if j.first() {self.config.render_pb().map_err(late)?;}
                let queues=j.queues();
                self.config.submit_queue(1,queues[1],j.heads()[1],1,j.first()).map_err(late)?;
                Pin::new(&mut self.transport).send_message(0x21,0x0083000000000001).map_err(late)?;
                self.config.submit_queue(0,queues[0],j.heads()[0],0,j.first()).map_err(late)?;
                Pin::new(&mut self.transport).send_message(0x21,0x0083000000000000).map_err(late)?;2
            },
        };
        let measure=crate::debug::debug_enabled(crate::debug::DebugFlags::M3SubmitSummary);
        let (base,last_draw)=match &self.jobs[index] {NativeJob::Render(j)=>{let (b,_,d)=j.batch();(b,d)},_=>(0,0)};
        Ok(Batch { entries:owned, index, kind:usize::from(matches!(control,crate::m3::m3_submit::Command::Compute(_))),
            first:control, preparation_ns, previous_events, expected_events,
            start:Instant::<Monotonic>::now(), measure, doorbell_counter_ns:if measure {physical_counter() as i64 * 1000 / 24} else {0},
            polling_ns:0, polls:0, stamp_ns:-1, first_event_ns:-1, events_ns:-1, completion_ns:[-1;4],fragment_host_tick:0,fragment_fw_tick:0,fragment_host_pending_tick:0,fragment_fw_pending_tick:0,pipes_idle_tick:0, coalesced_stamps, base, last_draw, publication_tick, mixed:None })
    }
    /// Prepare both idle queues from one packet. Cross-engine changes wait on
    /// the preceding command's firmware stamp; all commands remain GPU ordered.
    /// Producer storage and DMA guards survive every partial publication error.
    fn publish_mixed(&mut self,entries:&[(Arc<crate::m3::m3_submit::Packet>,usize)],
        base:usize,overlap:bool)->core::result::Result<Batch,(Error,bool)> {
        let early=|e:Error|(e,false);
        // next_batch() builds a two-engine batch only where policy::mixed_prefix() allows one.
        if overlap || base!=0 || !self.render_initialized || entries.len()>policy::SLOTS {return Err(early(EINVAL));}
        let packet=&entries[0].0;
        if entries.iter().any(|(p,_)|!Arc::ptr_eq(packet,p)) {return Err(early(EINVAL));}
        let prepare=Instant::<Monotonic>::now();
        let internal_timestamps=crate::m3::m3_params::render_internal_timestamps();
        self.active.reserve(1,GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        self.jobs.reserve(1,GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        self.packets.reserve(1,GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        let mut owned=KVec::with_capacity(entries.len(),GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        let mut render_commands=KVec::with_capacity(entries.len(),GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        let mut first_compute=None;
        let mut computes=0;
        for (p,i) in entries {
            owned.push((p.clone(),*i),GFP_KERNEL).map_err(|_|early(ENOMEM))?;
            match p.commands[*i] {
                c@crate::m3::m3_submit::Command::Render{..}=>render_commands.push(c,GFP_KERNEL).map_err(|_|early(ENOMEM))?,
                crate::m3::m3_submit::Command::Compute(c)=>{computes+=1;first_compute.get_or_insert(c);},
            }
        }
        let renders=render_commands.len();
        if renders==0 || computes==0 {return Err(early(EINVAL));}
        let index=self.jobs.iter().position(|j|matches!(j,NativeJob::Render(r) if r.started())).ok_or(early(EINVAL))?;
        let existing=self.jobs.iter().position(|j|matches!(j,NativeJob::Compute(_)));
        let compute_index=existing.unwrap_or(self.jobs.len());
        // Keep the packet before any producer mutation. No other batch is live.
        self.packets.clear();
        self.packets.push(packet.clone(),GFP_KERNEL).map_err(|_|early(ENOMEM))?;
        packet.mark_published();
        let mut render_prepared=false;
        let mut compute_prepared=false;
        let prepared=(||->Result<usize> {
            let control=first_compute.ok_or(EINVAL)?;
            if existing.is_none() {
                let job=crate::m3::m3_compute::Compute::new(&self.drm,&self.uat,&packet.vm,
                    self.config.stats_region()?,control,self.device.soc().registers,self.device.firmware().profile())?;
                self.jobs.push(NativeJob::Compute(job),GFP_KERNEL)?;
            } else {
                let NativeJob::Compute(j)=&mut self.jobs[compute_index] else {return Err(EINVAL);};
                j.replay(&self.uat,&packet.vm,control)?;
            }
            compute_prepared=true;
            if let NativeJob::Compute(j)=&mut self.jobs[compute_index] {
                j.reserve_barriers(&self.drm,&self.uat)?;
            }
            let NativeJob::Render(j)=&mut self.jobs[index] else {return Err(EINVAL);};
            j.begin_batch(&self.drm,&self.uat,&packet.vm,&render_commands,0,false)?;
            render_prepared=true;
            let mut previous:Option<(bool,crate::m3::m3_sync_layout::CompletionDependency)>=None;
            let mut compute_slot=0;
            let mut dependencies=0;
            for (p,i) in entries {
                match p.commands[*i] {
                    crate::m3::m3_submit::Command::Render{command,usc}=>{
                        let predecessor=previous.filter(|(render,_)|!*render).map(|(_,d)|d);
                        let NativeJob::Render(j)=&mut self.jobs[index] else {return Err(EINVAL);};
                        let timestamps=p.render_timestamp_addresses(*i);
                        let timed=timestamps.map(|pair|policy::stage_timestamps(internal_timestamps,self.device.soc().chip_id,pair));
                        j.append_after(command,usc,false,predecessor,timed)?;
                        j.set_user_timestamps(timestamps)?;
                        j.set_attachments(&p.render_attachments[*i])?;
                        dependencies+=usize::from(predecessor.is_some());
                        previous=Some((true,j.completion_dependency()?));
                    },
                    crate::m3::m3_submit::Command::Compute(c)=>{
                        let NativeJob::Compute(j)=&mut self.jobs[compute_index] else {return Err(EINVAL);};
                        if compute_slot!=0 {j.append(c)?;}
                        if let Some((true,dependency))=previous {
                            j.insert_dependency(dependency)?;
                            dependencies+=1;
                        }
                        // Every cross-engine predecessor flushes its stamp.
                        // Final queue, timestamp and cache visibility are unchanged.
                        j.prepare_completion(false)?;
                        j.set_user_timestamps(p.timestamp_addresses(*i))?;
                        j.set_attachments(&p.attachments[*i])?;
                        previous=Some((false,j.completion_dependency()?));
                        compute_slot+=1;
                    },
                }
            }
            Ok(dependencies)
        })();
        let dependencies=match prepared {
            Ok(n)=>n,
            Err(error)=>{
                if render_prepared {
                    let NativeJob::Render(j)=&mut self.jobs[index] else {return Err((EIO,true));};
                    j.abort_batch().map_err(|e|(e,true))?;
                }
                if compute_prepared {
                    if existing.is_none() {drop(self.jobs.remove(compute_index).map_err(|_|(EIO,true))?);}
                    else if let NativeJob::Compute(j)=&mut self.jobs[compute_index] {
                        j.abort_batch().map_err(|e|(e,true))?;
                    }
                }
                return Err(early(error));
            },
        };
        let preparation_ns=prepare.elapsed().as_nanos();
        let previous_events=self.config.completed_events;
        let publication_tick=if crate::debug::debug_enabled(crate::debug::DebugFlags::M3PassTiming) {physical_counter()} else {0};
        self.state.health.set_gpu_pending(true);self.gpu_pending=true;
        let late=|e:Error|(e,true);
        let NativeJob::Render(j)=&self.jobs[index] else {return Err(late(EIO));};
        let queues=j.queues();let heads=j.heads();let (_,_,last_draw)=j.batch();
        self.config.submit_queue(1,queues[1],heads[1],1,false).map_err(late)?;
        Pin::new(&mut self.transport).send_message(0x21,0x0083000000000001).map_err(late)?;
        self.config.submit_queue(0,queues[0],heads[0],0,false).map_err(late)?;
        Pin::new(&mut self.transport).send_message(0x21,0x0083000000000000).map_err(late)?;
        let NativeJob::Compute(j)=&self.jobs[compute_index] else {return Err(late(EIO));};
        self.config.submit_queue(2,j.queue(),j.head(),2,j.first()).map_err(late)?;
        Pin::new(&mut self.transport).send_message(0x21,0x0083000000000002).map_err(late)?;
        Ok(Batch {entries:owned,index,kind:2,first:packet.commands[entries[0].1],
            preparation_ns,previous_events,expected_events:3,start:Instant::<Monotonic>::now(),
            measure:crate::debug::debug_enabled(crate::debug::DebugFlags::M3SubmitSummary),
            doorbell_counter_ns:0,polling_ns:0,polls:0,stamp_ns:-1,first_event_ns:-1,
            events_ns:-1,completion_ns:[-1;4],fragment_host_tick:0,fragment_fw_tick:0,fragment_host_pending_tick:0,fragment_fw_pending_tick:0,pipes_idle_tick:0,coalesced_stamps:0,base:0,last_draw,publication_tick,
            mixed:Some(MixedBatch {compute_index,renders,computes,dependencies})})
    }
    /// A mixed publication retires only after both jobs, all three queue
    /// messages, firmware health and engine idle passed the ordinary checks.
    /// Its wall time is reported once rather than charged to both engines.
    fn retire_mixed(&mut self,batch:&Batch,mixed:&MixedBatch)->Result {
        let NativeJob::Render(j)=&mut self.jobs[batch.index] else {return Err(EINVAL);};
        let render_ns=j.gpu_ns(0,mixed.renders)?;
        let stages=j.stage_ns(0,mixed.renders)?;
        j.progress(&self.drm)?;
        let NativeJob::Compute(j)=&mut self.jobs[mixed.compute_index] else {return Err(EINVAL);};
        let compute_ns=j.gpu_ns()?;
        j.progress(&self.drm)?;
        if crate::debug::debug_enabled(crate::debug::DebugFlags::M3PassTiming) {
            let vm=batch.entries[0].0.vm.id();
            let observed_tick=physical_counter();
            let NativeJob::Render(j)=&mut self.jobs[batch.index] else {return Err(EINVAL);};
            let render_span=j.gpu_ticks(0,mixed.renders)?;
            let NativeJob::Compute(j)=&mut self.jobs[mixed.compute_index] else {return Err(EINVAL);};
            let compute_span=j.batch_gpu_span()?;
            let start=render_span.0.min(compute_span[0]);
            let end=render_span.1.max(compute_span[1]);
            let valid=batch.publication_tick!=0 && start>=batch.publication_tick && end>=start && observed_tick>=end;
            dev_info!(self.drm.as_ref(),"M3_BATCH_BOUNDARY vm={} mixed=1 batch={} publication_tick={} gpu_start_tick={} gpu_end_tick={} observed_tick={} counter_hz=24000000 valid={}\n",
                vm,batch.entries.len(),batch.publication_tick,start,end,observed_tick,u32::from(valid));
            self.log_batch_milestones(batch,render_span.0,render_span.1,render_ns,stages[1]);
            // Render and compute have separate slot sequences in one mixed batch.
            let mut render_slot=0;
            let mut compute_slot=0;
            for (packet,next) in batch.entries.iter() {
                match packet.commands[*next] {
                    crate::m3::m3_submit::Command::Render{command:r,..}=>{
                        let NativeJob::Render(j)=&mut self.jobs[batch.index] else {return Err(EINVAL);};
                        let s=j.slot_stage_ns(0,mixed.renders,render_slot)?;
                        dev_info!(self.drm.as_ref(),"M3_PASS_SLOT vm={} mixed=1 slot={} batch={} vdm={:#x} width={} height={} samples={} ta_ns={} fragment_ns={} gap_ns={}\n",
                            vm,render_slot,mixed.renders,r.vdm_base,r.width,r.height,r.samples,s[0],s[1],s[2]);
                        render_slot+=1;
                    },
                    crate::m3::m3_submit::Command::Compute(c)=>{
                        let NativeJob::Compute(j)=&mut self.jobs[mixed.compute_index] else {return Err(EINVAL);};
                        let ns=j.slot_gpu_ns(compute_slot)?;
                        dev_info!(self.drm.as_ref(),"M3_COMPUTE_SLOT vm={} mixed=1 slot={} batch={} cdm={:#x} end={:#x} usc={:#x} gpu_ns={}\n",
                            vm,compute_slot,mixed.computes,c.base,c.end,c.usc_base,ns);
                        compute_slot+=1;
                    },
                }
            }
        }
        self.state.health.record_completion();
        self.render_batches[mixed.renders-1]+=1;
        self.pass_cost.record(batch.entries[0].0.vm.id(),render_ns/mixed.renders as u64);
        self.mixed_batches+=1;
        if (self.mixed_batches==1 || self.mixed_batches%128==0) && batch.measure {
            dev_info!(self.drm.as_ref(),"M3_MIXED_BATCH_RETIRED count={} commands={} render={} compute={} barriers={} prepare_ns={} active_ns={} render_gpu_ns={} compute_gpu_ns={} ta_ns={} fragment_ns={} gap_ns={} stamps=1 queues=1 events=3 idle=1\n",
                self.mixed_batches,batch.entries.len(),mixed.renders,mixed.computes,mixed.dependencies,
                batch.preparation_ns,batch.start.elapsed().as_nanos(),render_ns,compute_ns,stages[0],stages[1],stages[2]);
        }
        if self.active.is_empty() {
            self.gpu_pending=false;self.state.health.set_gpu_pending(false);
        }
        Ok(())
    }
    /// Check the active batch once. Ok(true): retired (its packets are signalled).
    fn poll_active(&mut self)->Result<bool> {
        let Some((index,measure,last_draw))=self.active.first().map(|b|(b.index,b.measure,b.last_draw)) else {return Ok(false);};
        let poll_start=measure.then(Instant::<Monotonic>::now);
        if !self.state.healthy() || self.config.drain(&self.drm).is_err() {
            self.fail_active(EIO);return Err(EIO);
        }
        // With later batches in flight, the oldest retires once its own last draw's stamps
        // have arrived; the last one is also checked for exact queue, event and engine idle.
        if self.active.len()>1 {
            let done=match &mut self.jobs[index] {NativeJob::Render(j)=>j.complete_through(last_draw),_=>Err(EINVAL)};
            match done {
                Ok(true)=>{
                    let batch=self.active.remove(0).map_err(|_|EIO)?;
                    if let Err(e)=self.retire(&batch) {
                        self.capture_fault(e);Self::finish_all(&batch.entries,Err(e));
                        self.fail_active(e);return Err(e);
                    }
                    self.retire_packets(&batch.entries);
                    return Ok(true);
                }
                Ok(false)=>{
                    let (expired,previous)=self.active.first().map(|b|(b.start.elapsed()>=Delta::from_secs(2),b.previous_events)).ok_or(EIO)?;
                    if expired {
                        dev_err!(self.drm.as_ref(),"M3 pipelined completion events={} previous={}\n",self.config.completed_events,previous);
                        self.fail_active(ETIMEDOUT);return Err(ETIMEDOUT);
                    }
                    return Ok(false);
                }
                Err(e)=>{self.fail_active(e);return Err(e);}
            }
        }
        let secondary=self.active.first().and_then(|b|b.mixed.as_ref().map(|m|m.compute_index));
        let completion=(||->Result<bool> {
            let primary=self.jobs[index].complete()?;
            let other=match secondary {Some(i)=>self.jobs[i].complete()?,None=>true};
            Ok(primary && other)
        })();
        let stamped=match completion {Ok(v)=>v,Err(e)=>{self.fail_active(e);return Err(e);}};
        if crate::debug::debug_enabled(crate::debug::DebugFlags::M3PassTiming) {
            let before=physical_counter();
            let parts=match &mut self.jobs[index] {
                NativeJob::Render(j)=>j.fragment_stamp_parts().ok(),
                _=>None,
            };
            let after=physical_counter();
            if let Some(parts)=parts {
                if let Some(batch)=self.active.first_mut() {
                    if batch.fragment_host_tick==0 {
                        if parts[0] {batch.fragment_host_tick=after;}
                        else {batch.fragment_host_pending_tick=before;}
                    }
                    if batch.fragment_fw_tick==0 {
                        if parts[1] {batch.fragment_fw_tick=after;}
                        else {batch.fragment_fw_pending_tick=before;}
                    }
                }
            }
        }
        let power_enabled=crate::m3::m3_params::active_power();
        if power_enabled {
            let since_last=self.active_power_last.map(|last|last.elapsed().as_nanos());
            if crate::m3::m3_active_power::due(power_enabled,self.device.soc().chip_id,
                                          stamped,self.active_power_samples,since_last) {
                self.active_power_last=Some(Instant::<Monotonic>::now());
                self.active_power_samples+=1;
                // Diagnostic read errors do not change job completion or recovery.
                if let Err(e)=self.config.log_active_power(&self.drm,&self.device,
                                                          self.active_power_samples) {
                    dev_info!(self.drm.as_ref(),"M3_ACTIVE_POWER sample={} unavailable={:?}\n",
                              self.active_power_samples,e);
                }
            }
        }
        let completion_parts=if measure && secondary.is_none() {
            match &mut self.jobs[index] {
                NativeJob::Render(j)=>Some(if stamped {[true;4]} else {
                    match j.completion_parts() {Ok(v)=>v,Err(e)=>{self.fail_active(e);return Err(e);}}
                }),
                _=>None,
            }
        } else {None};
        let completed=self.config.completed_events;
        let (evented,expired,previous)={
            let batch=self.active.first_mut().ok_or(EIO)?;
            let evented=completed>=batch.previous_events+batch.expected_events;
            if batch.measure {
                let at=batch.start.elapsed().as_nanos();
                if stamped && batch.stamp_ns<0 {batch.stamp_ns=at;}
                if let Some(parts)=completion_parts {
                    for (part,done) in parts.iter().enumerate() {
                        if *done && batch.completion_ns[part]<0 {batch.completion_ns[part]=at;}
                    }
                }
                if completed>batch.previous_events && batch.first_event_ns<0 {batch.first_event_ns=at;}
                if evented && batch.events_ns<0 {batch.events_ns=at;}
            }
            if let Some(t)=poll_start {batch.polling_ns+=t.elapsed().as_nanos();batch.polls+=1;}
            (evented,batch.start.elapsed()>=Delta::from_secs(2),batch.previous_events)
        };
        if stamped && evented {
            let retire_mmio=crate::m3::m3_params::retire_mmio(self.device.soc());
            match self.device.check_idle_parts(
                retire_mmio&crate::m3::m3_params::RETIRE_MMIO_BUSY!=0,
                retire_mmio&crate::m3::m3_params::RETIRE_MMIO_FAULTS!=0) {
                Ok(())=>match self.config.pipes_idle() {
                    Ok(true)=>{
                        if crate::debug::debug_enabled(crate::debug::DebugFlags::M3PassTiming) {
                            let tick=physical_counter();
                            if let Some(batch)=self.active.first_mut() {batch.pipes_idle_tick=tick;}
                        }
                        // With the firmware's ceiling above the runtime cap's fallback, this check
                        // is what moves and enforces the runtime cap: it then runs whatever
                        // asahi.m3_retire_mmio says, and the first time it overrides the
                        // parameter the log says so.
                        let read_pstate=retire_mmio&crate::m3::m3_params::RETIRE_MMIO_PSTATE!=0;
                        if read_pstate || self.config.pstate_check_required() {
                            if !read_pstate && !FORCED_PSTATE_CHECK_LOGGED.swap(true,Ordering::Relaxed) {
                                dev_info!(self.drm.as_ref(),"M3: asahi.m3_retire_mmio={} leaves out the performance-state read (bit 2); it runs anyway at every retirement with no later batch in flight while the firmware's highest state is above the runtime cap's fallback\n",retire_mmio);
                            }
                            if let Err(e)=self.config.check_pstate(&self.drm,&self.device,"after a job") {
                                if crate::m3::t8122_start::is_t8122(self.device.soc()) {
                                    crate::m3::t8122_start::cap_violated_verdict(self.drm.as_ref().as_ref(),e);
                                    self.t8122_verdict=true;
                                }
                                self.fail_active(e);return Err(e);
                            }
                        }
                        // Stamps, both queue indices, required events,
                        // firmware health, engines and pipes are verified.
                        let batch=self.active.remove(0).map_err(|_|EIO)?;
                        if let Err(e)=self.retire(&batch) {
                            self.capture_fault(e);
                            Self::finish_all(&batch.entries,Err(e));
                            self.fail_pending(e);
                            return Err(e);
                        }
                        // Signal every packet whose last command was in this batch. A packet
                        // that continues with other commands is still at the front of `pending`.
                        self.retire_packets(&batch.entries);
                        return Ok(true);
                    },
                    Ok(false)=>{}, // Firmware must consume every submitted queue message.
                    Err(e)=>{self.fail_active(e);return Err(e);}
                },
                Err(e) if e==EBUSY=>{}, // Retirement can trail the event.
                Err(e)=>{self.fail_active(e);return Err(e);}
            }
        }
        if expired {
            dev_err!(self.drm.as_ref(),"M3 completion events={} previous={}\n",completed,previous);
            self.fail_active(ETIMEDOUT);return Err(ETIMEDOUT);
        }
        Ok(false)
    }
    fn log_batch_milestones(&self,batch:&Batch,render_start:u64,render_end:u64,
        render_gpu_ns:u64,fragment_sum_ns:u64) {
        dev_info!(self.drm.as_ref(),"M3_BATCH_MILESTONE vm={} publication_tick={} draw={} mixed={} render_start_tick={} render_end_tick={} render_gpu_ns={} fragment_sum_ns={} fragment_host_tick={} fragment_fw_tick={} fragment_host_pending_tick={} fragment_fw_pending_tick={} pipes_idle_tick={} counter_hz=24000000\n",
            batch.entries[0].0.vm.id(),batch.publication_tick,batch.last_draw,u32::from(batch.mixed.is_some()),
            render_start,render_end,render_gpu_ns,fragment_sum_ns,batch.fragment_host_tick,batch.fragment_fw_tick,
            batch.fragment_host_pending_tick,batch.fragment_fw_pending_tick,batch.pipes_idle_tick);
        for (packet,command) in batch.entries.iter() {
            dev_info!(self.drm.as_ref(),"M3_BATCH_PACKET vm={} publication_tick={} packet={:#x} command={}\n",
                packet.vm.id(),batch.publication_tick,packet.profile_id(),command);
        }
    }
    /// Bookkeeping for a retired batch, then signal its completed packets.
    fn retire(&mut self,batch:&Batch)->Result {
        if let Some(mixed)=&batch.mixed {return self.retire_mixed(batch,mixed);}
        let retire_start=batch.measure.then(Instant::<Monotonic>::now);
        let index=batch.index;let batch_count=batch.entries.len();let control=batch.first;
        self.state.health.record_completion();
        if self.active.is_empty() {
            match &mut self.jobs[index] {
                NativeJob::Compute(j)=>j.progress(&self.drm)?,
                NativeJob::Render(j)=>j.progress(&self.drm)?,
            }
        }
        let retired_counter_ns=if batch.measure {physical_counter() as i64 * 1000 / 24} else {0};
        let ticks=match &mut self.jobs[index] {
            NativeJob::Render(j) if batch.measure=>Some(j.gpu_ticks(batch.base,batch_count)?),
            _=>None,
        };
        let stages=match &mut self.jobs[index] {
            NativeJob::Render(j)=>j.stage_ns(batch.base,batch_count)?,
            _=>[0;3],
        };
        let (kind,gpu_ns)=match &mut self.jobs[index] {
            NativeJob::Compute(j)=>(1,j.gpu_ns()?),
            NativeJob::Render(j)=>(0,j.gpu_ns(batch.base,batch_count)?),
        };
        if kind==0 {
            self.render_batches[batch_count-1]+=1;
            if batch.measure && batch.coalesced_stamps>0 && self.coalesced_render_stamps==0 {
                if let NativeJob::Render(j)=&mut self.jobs[index] {
                    let masks=j.stamp_flush_masks(batch.base,batch_count)?;
                    dev_info!(self.drm.as_ref(),"M3_RENDER_STAMP_FLUSH vm={} batch={} ta_mask={:#x} fs_mask={:#x} coalesced={}\n",
                        batch.entries[0].0.vm.id(),batch_count,masks[0],masks[1],batch.coalesced_stamps);
                }
            }
            self.coalesced_render_stamps+=batch.coalesced_stamps;
            let vm=batch.entries[0].0.vm.id();
            self.pass_cost.record(vm,gpu_ns/batch_count as u64);
            self.render_initialized=true;
        }
        if crate::debug::debug_enabled(crate::debug::DebugFlags::M3PassTiming) {
            let observed_tick=physical_counter();
            let (cs,span)=match (&mut self.jobs[index],control) {
                (NativeJob::Compute(j),crate::m3::m3_submit::Command::Compute(c))=>(c.base,j.batch_gpu_span()?),
                (NativeJob::Render(j),crate::m3::m3_submit::Command::Render{command:r,..})=>{let (a,b)=j.gpu_ticks(batch.base,batch_count)?;(r.vdm_base,[a,b])},
                _=>return Err(EINVAL),
            };
            let valid=batch.publication_tick!=0 && span[0]>=batch.publication_tick && span[1]>=span[0] && observed_tick>=span[1];
            dev_info!(self.drm.as_ref(),"M3_BATCH_BOUNDARY vm={} cs={:#x} batch={} publication_tick={} gpu_start_tick={} gpu_end_tick={} observed_tick={} counter_hz=24000000 valid={}\n",
                batch.entries[0].0.vm.id(),cs,batch_count,batch.publication_tick,span[0],span[1],observed_tick,u32::from(valid));
            self.log_batch_milestones(batch,
                if kind==0 {span[0]} else {0},if kind==0 {span[1]} else {0},
                if kind==0 {gpu_ns} else {0},stages[1]);
            if let NativeJob::Compute(j)=&mut self.jobs[index] {
                for (slot,(p,next)) in batch.entries.iter().enumerate() {
                    let crate::m3::m3_submit::Command::Compute(c)=p.commands[*next] else {return Err(EINVAL);};
                    let ns=j.slot_gpu_ns(slot)?;
                    dev_info!(self.drm.as_ref(),"M3_COMPUTE_SLOT vm={} slot={} batch={} cdm={:#x} end={:#x} usc={:#x} gpu_ns={}\n",p.vm.id(),slot,batch_count,c.base,c.end,c.usc_base,ns);
                }
            }
            if let NativeJob::Render(j)=&mut self.jobs[index] {
                for (slot,(p,next)) in batch.entries.iter().enumerate() {
                    let crate::m3::m3_submit::Command::Render{command:r,..}=p.commands[*next] else {return Err(EINVAL);};
                    let s=j.slot_stage_ns(batch.base,batch_count,slot)?;
                    dev_info!(self.drm.as_ref(),"M3_PASS_SLOT vm={} slot={} batch={} vdm={:#x} width={} height={} samples={} ta_ns={} fragment_ns={} gap_ns={}\n",p.vm.id(),slot,batch_count,r.vdm_base,r.width,r.height,r.samples,s[0],s[1],s[2]);
                }
            }
        }
        let preparation_ns=batch.preparation_ns;
        let active_ns=batch.start.elapsed().as_nanos();
        self.state.health.timing.record(kind==0, batch_count as u64,
            preparation_ns, active_ns, gpu_ns, stages);
        let retirement_ns=retire_start.map_or(0,|t|t.elapsed().as_nanos());
        if batch.measure {
            if let crate::m3::m3_submit::Command::Render {command:r,..}=control {
                if batch_count>1 {self.geometry_overflow+=1;} else {
                if let Some(g)=self.geometry.iter_mut().find(|g|
                    g.count==0 || (g.width==r.width && g.height==r.height && g.samples==r.samples)) {
                    g.width=r.width;g.height=r.height;g.samples=r.samples;
                    g.count+=1;g.prepare_ns+=preparation_ns;g.active_ns+=active_ns;
                    g.gpu_ns+=gpu_ns;g.tiling_ns+=stages[0];g.fragment_ns+=stages[1];
                    g.max_fragment_ns=g.max_fragment_ns.max(stages[1]);
                    g.polling_ns+=batch.polling_ns;g.retirement_ns+=retirement_ns;
                    g.polls+=batch.polls;
                    g.stamp_ns+=batch.stamp_ns;g.first_event_ns+=batch.first_event_ns;g.events_ns+=batch.events_ns;
                    for (total,observed) in g.completion_ns.iter_mut().zip(batch.completion_ns) {*total+=observed;}
                    if let Some((ta,fe))=ticks {
                        g.pickup_ns+=(ta as i64)*1000/24-batch.doorbell_counter_ns;
                        g.tail_ns+=retired_counter_ns-(fe as i64)*1000/24;
                    }
                } else {
                    self.geometry_overflow+=1;
                }
                }
            }
        }
        if crate::debug::debug_enabled(crate::debug::DebugFlags::SubmitTiming) {
            match control {
                crate::m3::m3_submit::Command::Render {command:r,..}=>
                    dev_info!(self.drm.as_ref(),"M3_PASS kind=render batch={} vdm={:#x} width={} height={} samples={} prepare_ns={} active_ns={} gpu_ns={} ta_ns={} fragment_ns={} gap_ns={}\n",batch_count,r.vdm_base,r.width,r.height,r.samples,preparation_ns,active_ns,gpu_ns,stages[0],stages[1],stages[2]),
                crate::m3::m3_submit::Command::Compute(_)=>
                    dev_info!(self.drm.as_ref(),"M3_PASS kind=compute prepare_ns={} active_ns={} gpu_ns={}\n",preparation_ns,active_ns,gpu_ns),
            }
        }
        let t=&mut self.timing[kind];
        t[0]+=1;t[1]+=preparation_ns;t[2]+=active_ns;t[3]+=gpu_ns as i64;
        for i in 0..3 {t[4+i]+=stages[i] as i64;}
        // Running totals are in debugfs `timing`; the periodic line is a SubmitTiming diagnostic.
        if t[0]==1 && crate::m3::t8122_start::is_t8122(self.device.soc()) {
            let span=match &mut self.jobs[index] {
                NativeJob::Compute(j)=>j.batch_gpu_span().ok(),
                NativeJob::Render(j)=>j.gpu_ticks(batch.base,batch_count).ok().map(|(a,b)|[a,b]),
            };
            crate::m3::t8122_start::job_completed_verdict(self.drm.as_ref().as_ref(),kind,gpu_ns,span);
        }
        if t[0]%128==0 && crate::debug::debug_enabled(crate::debug::DebugFlags::SubmitTiming) {
            dev_info!(self.drm.as_ref(),"M3_TIMING kind={} count={} prepare_ns={} active_ns={} gpu_ns={} ta_ns={} fragment_ns={} gap_ns={} ordinal={}\n",kind,t[0],t[1],t[2],t[3],t[4],t[5],t[6],
                match &self.jobs[index] {NativeJob::Render(j)=>j.ordinal(),NativeJob::Compute(j)=>j.ordinal()});
        }
        if kind==0 && t[0]%512==0 &&
            crate::debug::debug_enabled(crate::debug::DebugFlags::M3SubmitSummary) {
            let early=match &self.jobs[index] {NativeJob::Render(j)=>j.early_count(),_=>0};
            dev_info!(self.drm.as_ref(),"M3_ORDERED_BATCHES depths={:?} early={} packets={} coalesced_stamps={}\n", self.render_batches,early,self.coalesced_packets,self.coalesced_render_stamps);
            let now=<Monotonic as kernel::time::ClockSource>::ktime_get();
            dev_info!(self.drm.as_ref(),"M3_GEOMETRY_BATCH ns={} render_count={} overflow={}\n",
                now,t[0],self.geometry_overflow);
            self.geometry_overflow=0;
            for g in &mut self.geometry {
                if g.count==0 {continue;}
                dev_info!(self.drm.as_ref(),"M3_GEOMETRY ns={} width={} height={} samples={} count={} prepare_ns={} active_ns={} gpu_ns={} tiling_ns={} fragment_ns={} max_fragment_ns={} polling_ns={} retirement_ns={} sleeping_ns={} polls={} stamp_ns={} first_event_ns={} events_ns={} pickup_ns={} tail_ns={} gpu_stamp_ns={} fw_stamp_ns={} queue_done_ns={} queue_read_ns={}\n",
                    now,g.width,g.height,g.samples,g.count,g.prepare_ns,g.active_ns,g.gpu_ns,g.tiling_ns,g.fragment_ns,g.max_fragment_ns,g.polling_ns,g.retirement_ns,g.sleeping_ns,g.polls,g.stamp_ns,g.first_event_ns,g.events_ns,g.pickup_ns,g.tail_ns,g.completion_ns[0],g.completion_ns[1],g.completion_ns[2],g.completion_ns[3]);
                *g=GeometryTiming::default();
            }
        }
        if self.active.is_empty() {
            self.gpu_pending = false;
            self.state.health.set_gpu_pending(false);
        }
        for pair in batch.entries.windows(2) {
            if !Arc::ptr_eq(&pair[0].0,&pair[1].0) {self.coalesced_packets+=1;}
        }
        Ok(())
    }
}
// Keep the large graph on the heap: returning and moving it through probe,
// Registration and Mutex initialization otherwise duplicates it on the bounded
// kernel stack. ManuallyDrop retains the whole allocation on failed ASC stop.
pub(crate) struct Runtime { inner: ManuallyDrop<KBox<Inner>> }
/// Claimed before this boot's first ASC start.
static FIRMWARE_START: policy::StartLatch = policy::StartLatch::new();
/// Whether a retirement has run the performance-state check against `asahi.m3_retire_mmio`
/// (see `poll_active`); logged once per module load.
static FORCED_PSTATE_CHECK_LOGGED: core::sync::atomic::AtomicBool = core::sync::atomic::AtomicBool::new(false);
/// Takes a module reference, unless the module is already being removed.
#[cfg(CONFIG_MODULE_UNLOAD)]
fn pin_module() -> bool {
    // SAFETY: THIS_MODULE is this module, whose code is running; try_module_get fails once
    // removal has begun instead of reviving the reference count.
    unsafe { kernel::bindings::try_module_get(kernel::module::this_module::<crate::LocalModule>().as_ptr()) }
}
/// Without module unloading there is no removal to race.
#[cfg(not(CONFIG_MODULE_UNLOAD))]
fn pin_module() -> bool { true }
/// Drops a reference [`pin_module`] took.
#[cfg(CONFIG_MODULE_UNLOAD)]
fn unpin_module() {
    // SAFETY: called only to drop a reference pin_module took.
    unsafe { kernel::bindings::module_put(kernel::module::this_module::<crate::LocalModule>().as_ptr()) };
}
#[cfg(not(CONFIG_MODULE_UNLOAD))]
fn unpin_module() {}
impl Runtime {
    #[inline(never)]
    pub(crate) fn new(pdev: &platform::Device<Core<'_>>, drm: &driver::AsahiDrmDevice, device: Device, contents: crate::m3::m3_adt_config::Contents) -> Result<Self> {
        // On an armed T8122, name a setup failure before the GPU coprocessor is started (RTKit
        // state, mailbox transport, the DRM device). Captured as a Copy bool so the closure does
        // not borrow `device`, which is moved into Inner below.
        let t8122 = crate::m3::t8122_start::is_t8122(device.soc());
        let coproc_refused = |e: &Error| {
            if t8122 { crate::m3::t8122_start::coproc_setup_refused(pdev.as_ref(), *e); }
        };
        device.require_stopped(pdev).inspect_err(coproc_refused)?;
        // Reserve before starting ASC. ENOMEM must not drop firmware owners
        // while the coprocessor may still access them. Writing the completed
        // graph into this allocation is infallible.
        let owner = KBox::<Inner>::new_uninit(GFP_KERNEL)?;
        let drm: driver::AsahiDevRef = drm.into();
        let state = m3_rtkit::State::new(pdev, drm.clone(), device.firmware().resources.regions[5]).inspect_err(coproc_refused)?;
        let mut transport = rtkit::RtKit::new(pdev.as_ref(), None, 0, state.clone()).inspect_err(coproc_refused)?;
        if crate::m3::m3_adt_config::stop_before_asc(pdev.as_ref()) {
            return Err(ENODEV);
        }
        // A second start (unbind and rebind, a module reload, a retry after a failed start)
        // would set RUN while TTBAT context 0 still names the freed root of this one. An ordinary
        // (not forced) unload is blocked once the latch is claimed, so a reload can't forget it.
        // The pin comes first: a later probe can race an ordinary rmmod, and once removal has
        // begun nothing starts.
        match policy::claim_start(&FIRMWARE_START, pin_module, unpin_module) {
            Ok(()) => {}
            Err(policy::StartRefusal::Removing) => {
                dev_err!(pdev.as_ref(), "M3: the module is being removed; GPU not started\n");
                return Err(ENODEV);
            }
            Err(policy::StartRefusal::AlreadyStarted) => {
                dev_err!(pdev.as_ref(), "M3: the GPU firmware already started once this boot and can't start again; reboot to start the GPU\n");
                return Err(EBUSY);
            }
        }
        // Whether the coprocessor runs and offers its endpoints, for the T8122 verdict.
        let mut started=false;
        // The adopted UAT and its window live outside the closure: once TTBAT context 0 names
        // the kernel-owned lower root, a failure must not free those tables before ASC stops.
        let mut adopted=None;
        let prepared=(|| -> Result<_> {
            device.start_asc(pdev)?;
            Pin::new(&mut transport).wake()?;
            if !state.healthy() || !Pin::new(&transport).is_running() {return Err(EIO);}
            if super::m3_profile::lab_v27() {
                device.lab_host_block(pdev, super::m3_params::lab272() & 0x80000 != 0)?;
            }
            for ep in [0x20,0x21] {
                if !Pin::new(&mut transport).has_endpoint(ep) {return Err(ENODEV);}
                Pin::new(&mut transport).start_endpoint(ep)?;
            }
            if super::m3_profile::lab_v27() && super::m3_params::lab272() & 0x400_0000_0000 != 0 {
                // LAB T7f (J615-GPU-PWR): every endpoint the 27.2 firmware advertises; with bit
                // 0x2000_0000_0000 also start the application endpoints beyond 0x21 (0x22..0xff).
                let mut eps = [0u64; 4];
                for ep in 0..=255u8 {
                    if Pin::new(&mut transport).has_endpoint(ep) { eps[(ep / 64) as usize] |= 1u64 << (ep % 64); }
                }
                dev_info!(pdev.as_ref(), "M3 LAB T7f: advertised endpoints bitmap {:016x?}\n", eps);
                if super::m3_params::lab272() & 0x2000_0000_0000 != 0 {
                    for ep in 0x22..=255u8 {
                        if Pin::new(&mut transport).has_endpoint(ep) {
                            let r = Pin::new(&mut transport).start_endpoint(ep);
                            dev_info!(pdev.as_ref(), "M3 LAB T7f: started extra endpoint {:#x}: {:?}\n", ep, r);
                        }
                    }
                }
            }
            started=true;
            // The firmware's UAT, adopted as the G15 backend adopts it on 7.2: the handoff and
            // TTBAT of the admitted reservations, the firmware kernel root (`pagetables`) as
            // every context's upper half, and the host window (root entry 2) through the
            // shared L2. The RTKit is awake and no initdata or GPU job has been published.
            let (uat,window)=adopted.insert(adopt_uat(&drm,device.soc(),&device.firmware().resources,device.firmware().profile())?);
            let config=Config::new(&drm,uat,device.firmware(),&contents)?;
            // Link every kernel table the configuration created before the firmware sees an
            // address in it, then drop any translation cached before they existed.
            window.sync_all(uat)?;
            crate::mem::sync();crate::mem::tlbi_all();crate::mem::sync();
            Ok(config)
        })();
        let (uat,window,config)=match (prepared,adopted.take()) {
            (Ok(config),Some((uat,window)))=>(uat,window,config),
            (prepared,adopted)=>{
                let e=prepared.err().unwrap_or(EINVAL);
                crate::m3::t8122_start::prepare_verdict(pdev.as_ref(),device.soc(),started,e);
                state.health.mark_failed();
                if device.stop_asc().is_err() {
                    // Without module unloading, the C helper is an unbound no-op.
                    #[cfg(CONFIG_MODULE_UNLOAD)]
                    unsafe {kernel::bindings::__module_get(kernel::module::this_module::<crate::LocalModule>().as_ptr())};
                    core::mem::forget(transport);core::mem::forget(state);
                    core::mem::forget(adopted);
                    core::mem::forget(drm);core::mem::forget(device);
                } else {
                    // ASC has stopped: the firmware no longer walks the adopted tables.
                    drop(adopted);
                }
                return Err(e);
            }
        };
        Ok(Self { inner: ManuallyDrop::new(owner.write(Inner { transport, state, config, uat, window, drm, device,
            jobs:KVec::new(),packets:KVec::new(),pending:KVec::new(),active:KVec::new(),gpu_pending:false,active_power_last:None,active_power_samples:0,fault_captured:false,timing:[[0;7];2],render_batches:[0;crate::m3::m3_pass_layout::SLOTS],
            geometry:[GeometryTiming::default();32],geometry_overflow:0,coalesced_packets:0,coalesced_render_stamps:0,mixed_batches:0,pass_cost:policy::PassCosts::default(),render_initialized:false,t8122_verdict:false,
            boot_step:crate::m3::t8122_start::BootStep::Publish })) })
    }
    pub(crate) fn drm(&self) -> driver::AsahiDevRef { self.inner.drm.clone() }
    pub(crate) fn health(&self) -> Arc<m3_rtkit::Health> { self.inner.state.health.clone() }
    /// The RTKit callbacks' state, which owns the completion worker.
    pub(crate) fn rtkit_state(&self) -> Arc<m3_rtkit::State> { self.inner.state.clone() }
    pub(crate) fn new_vm(&mut self, id: u64, range: core::ops::Range<u64>) -> Result<mmu::Vm> {
        use crate::util::RangeExt;
        let reserved_range=0x70_0000_0000..0x80_0000_0000;
        if range.overlaps(reserved_range.clone()) {return Err(EINVAL);}
        if self.inner.gpu_pending { self.inner.state.events.record_cpu_preparation(); }
        // Status and job lifetime tracking: deferred unmaps while accepted work runs
        // (7.1.12's M3 VM job lifetime, the shared `mmu::lifetime` on 7.2).
        let vm=self.inner.uat.new_vm(id, range)?.with_tracked_status()?;
        let mut reserved=KVec::new();reserved.push(reserved_range,GFP_KERNEL)?;reserved.push(0x100_8000_0000..0x101_0000_0000,GFP_KERNEL)?;reserved.push(0x10_0000_0000..0x10_0800_0000,GFP_KERNEL)?;reserved.push(0x10_7400_0000..0x10_7402_8000,GFP_KERNEL)?;
        let mappings = self.inner.config.global_table_views(&vm)?;
        vm.install_driver_mappings(mappings,reserved)?;
        Ok(vm)
    }
    pub(crate) fn map_timestamp(&mut self,mut bo:crate::gem::ObjectRef,range:core::ops::Range<usize>)->Result<mmu::KernelMapping> {
        if self.inner.gpu_pending { self.inner.state.events.record_cpu_preparation(); }
        let mapping=bo.map_range_into_range(self.inner.uat.kernel_vm(),range,crate::m3::agx_memory::TIMESTAMP_RANGE,
            mmu::UAT_PGSZ as u64,mmu::PROT_FW_SHARED_RW,false)?;
        // A job of an overlapping batch can reach the firmware without a new publication:
        // link a new leaf table now, not only at the next batch.
        let inner: &mut Inner=&mut self.inner;
        inner.window.sync_all(&inner.uat)?;
        Ok(mapping)
    }
    /// Queue a packet and return its fence at once. The scheduler can hand over further
    /// ready jobs up to its credit limit while the GPU runs. Only the completion worker
    /// publishes: it coalesces render commands of one VM and urgency, and may keep bounded
    /// same-VM batches in flight after InitBM retirement. VM/engine changes wait for full
    /// retirement. A burst can therefore share a firmware round trip across packets.
    pub(crate) fn submit(shared:&crate::m3::m3_drm::Shared,packet:Arc<crate::m3::m3_submit::Packet>)->Result {
        crate::debug::update_debug_flags();
        let mut guard=shared.lock();
        let inner=&mut *Option::as_mut(&mut *guard).ok_or(ENODEV)?.inner;
        if !inner.state.healthy() {return Err(EIO);}
        if packet.commands.is_empty() || packet.commands.len()>256 {
            pr_err!("M3 submit limit: commands={} maximum=256\n",packet.commands.len());
            return Err(E2BIG);
        }
        // Higher urgency first, FIFO within one urgency, including unfinished packets.
        // More urgent work can overtake a continuation between retired batches.
        // Packets of one queue share an urgency, so their order is kept.
        let urgency=packet.urgency;
        let at=policy::pending_position(inner.pending.iter().map(|(p,_)|p.urgency),urgency);
        if inner.pending.len()>=policy::MAX_PACKETS {return Err(EBUSY);}
        inner.pending.reserve(1,GFP_KERNEL)?;
        inner.pending.insert_within_capacity(at,(packet,0)).map_err(|_|ENOMEM)?;
        let state=inner.state.clone();
        drop(guard);
        crate::m3::m3_completion::queue(&state);
        Ok(())
    }
    /// Withdraw a packet's unpublished remainder on cancellation or timeout. Its active
    /// commands remain owned until retirement; error signaling cannot release a DMA guard.
    pub(crate) fn withdraw(shared:&crate::m3::m3_drm::Shared,packet:&Arc<crate::m3::m3_submit::Packet>)->bool {
        let mut guard=shared.lock();
        let Some(runtime)=Option::as_mut(&mut *guard) else {return false;};
        let inner: &mut Inner=&mut runtime.inner;
        let removed=inner.pending.iter().position(|(p,_)|Arc::ptr_eq(p,packet))
            .is_some_and(|i|inner.pending.remove(i).is_ok());
        if !inner.packet_active(packet) && !inner.fault_captured {packet.release_guard();}
        removed
    }
    pub(crate) fn completion_wait(&self) -> Arc<m3_rtkit::EventWait> { self.inner.state.events.clone() }
    pub(crate) fn events(&self)->Arc<m3_rtkit::EventWait> {self.inner.state.events.clone()}
    /// One completion-worker step: retire the active batch if it has completed, then publish
    /// the next one. The worker drops the runtime lock between steps.
    pub(crate) fn service_job(&mut self)->Service {
        let chip=self.inner.device.soc().chip_id;
        let busy=self.inner.state.healthy() &&
            (!self.inner.active.is_empty() || !self.inner.pending.is_empty());
        if let Err(error)=self.inner.config.performance_request(chip,busy) {
            self.inner.fail_active(error);
            return Service::Idle;
        }
        let result=self.service_job_inner();
        if matches!(result,Service::Idle) || !self.inner.state.healthy() ||
            (self.inner.active.is_empty() && self.inner.pending.is_empty()) {
            let _=self.inner.config.performance_request(chip,false);
        }
        result
    }
    fn service_job_inner(&mut self)->Service {
        let inner: &mut Inner=&mut *self.inner;
        if inner.active.is_empty() {
            if inner.fault_captured || !inner.state.healthy() {inner.fail_pending(EIO);return Service::Idle;}
            if let Err(error)=inner.config.drain(&inner.drm) {
                inner.capture_fault(error);inner.fail_pending(EIO);return Service::Idle;
            }
            return if inner.publish_next() {Service::Progress} else {Service::Idle};
        }
        let messages=inner.state.event_messages.load(Ordering::Acquire);
        match inner.poll_active() {
            Ok(true)=>{inner.publish_next();Service::Progress},
            Ok(false)=>if inner.publish_next() {Service::Progress} else {Service::Waiting(messages)},
            Err(_)=>{inner.fail_pending(EIO);Service::Idle},
        }
    }
    pub(crate) fn boot(&mut self, pdev: &platform::Device<Core<'_>>) -> Result {
        let is_t8122 = crate::m3::t8122_start::is_t8122(self.inner.device.soc());
        self.inner.boot_step = crate::m3::t8122_start::BootStep::Publish;
        let result = self.boot_inner(pdev);
        if let Err(error) = result {
            // On T8122, log the firmware readiness words on every boot failure, so the verdict's
            // "see M3 firmware readiness" always has a line to point at. The ready-wait timeout in
            // boot_inner already logs them (on every SoC, as in 12.0), so skip that case here.
            let logged = self.inner.boot_step == crate::m3::t8122_start::BootStep::AwaitReady
                && error == ETIMEDOUT;
            if is_t8122 && !logged {
                let inner: &mut Inner = &mut *self.inner;
                let _ = inner.config.log_ready(&inner.drm);
            }
            self.inner.capture_fault(error);
        }
        if is_t8122 {
            let accepted = result.is_ok() || self.inner.config.ready().unwrap_or(false);
            crate::m3::t8122_start::boot_verdict(pdev.as_ref(), self.inner.device.firmware().initdata_magic,
                self.inner.boot_step, accepted, self.inner.state.health.crashed(), result);
        }
        result
    }
    fn boot_inner(&mut self, pdev: &platform::Device<Core<'_>>) -> Result {
        use crate::m3::t8122_start::BootStep;
        if self.inner.device.firmware().profile() == super::m3_profile::Profile::Extended {
            return self.boot_extended(pdev);
        }
        let root = self.inner.config.root();
        dev_info!(pdev.as_ref(), "M3: publishing owned initdata {:#x}\n", root);
        self.inner.boot_step = BootStep::Publish;
        Pin::new(&mut self.inner.transport).send_message(0x20, 0x0081000000000000 | (root & ((1u64<<44)-1)))?;
        self.inner.boot_step = BootStep::DeviceControl;
        self.send_control(0x13)?;
        self.send_control(9)?;
        self.inner.boot_step = BootStep::AwaitReady;
        let start = Instant::<Monotonic>::now();
        while !self.inner.config.ready()? {
            if start.elapsed() >= Delta::from_secs(2) || !self.inner.state.healthy() {
                let inner: &mut Inner=&mut *self.inner;let _=inner.config.log_ready(&inner.drm);
                return Err(ETIMEDOUT);
            }
            fsleep(Delta::from_millis(1));
        }
        self.inner.boot_step = BootStep::PostReady;
        // Import the configured idle policy again after initial power-up.
        self.send_control(0x13)?;
        let inner: &mut Inner = &mut *self.inner;
        inner.config.drain(&inner.drm)?;
        inner.config.log_ready(&inner.drm)?;
        inner.config.check_pstate(&inner.drm, &inner.device, "after boot")?;
        inner.state.health.set_gpu_pending(false);
        dev_info!(pdev.as_ref(), "M3: firmware accepted owned initdata and device controls\n");
        Ok(())
    }
    fn boot_extended(&mut self, pdev: &platform::Device<Core<'_>>) -> Result {
        use super::m3_channel_format::Action;
        use crate::m3::t8122_start::BootStep;
        // The first control is pending when the root becomes visible. Its
        // retirement comes from InitData consumption, without a work kick.
        // LAB ONLY (J615-GPU3 T2, m3_lab272 bit 0): macOS 27.2 stages nothing on device control
        // before the InitData doorbell (G14 + G16 27.2); the 26.6.2 Initialize record stays out.
        let lab = if super::m3_profile::lab_v27() { super::m3_params::lab272() } else { 0 };
        let first = if lab & 1 != 0 { 0 } else { self.inner.config.control_extended(Action::Initialize)? };
        // LAB ONLY (J615-GPU2 T1): 27.2 has no 26.6.2 host descriptor slot in DATA (measured).
        if !super::m3_profile::lab_v27() {
            self.inner.config.publish_io_table(pdev, self.inner.device.firmware())?;
        } else {
            dev_info!(pdev.as_ref(), "M3 LAB 27.2: root 0x0c8a836f039404b8, no DATA descriptor slot, no MMIO mapped\n");
        }
        let logbuf = super::m3_params::LAB_LOGBUF_VA.load(Ordering::Relaxed);
        if lab & 0x40000 != 0 && logbuf != 0 {
            let message = (0x9u64 << 52) | ((0x8000u64 >> 12) << 44) | (logbuf & ((1u64 << 44) - 1));
            Pin::new(&mut self.inner.transport).send_message(1, message)?;
            fsleep(Delta::from_millis(2));
            dev_info!(pdev.as_ref(), "M3 LAB T2: host log buffer message {:#018x} on EP 1; healthy {}\n",
                message, self.inner.state.healthy());
        }
        if lab & 0x200_0000_0000 != 0 {
            // LAB T6f (J615-GPU-DIFF): G15 26.6.2's own boot shape (its Initialize staged on device
            // control BEFORE the root, retired by InitData; = G16 25G83's staged NOP) with the
            // 26B123 renumbering: opcode 0x15 (m3_lab272_ops bits 8..15 override), no generation.
            let o = super::m3_params::lab272_ops();
            let op = if (o >> 8) & 0xff == 0 { 0x15 } else { ((o >> 8) & 0xff) as u32 };
            let w = self.inner.config.lab_boot_pair(&[op], false)?;
            dev_info!(pdev.as_ref(), "M3 LAB T6f: record {:#x} staged on device control before the root (write {})\n", op, w);
        }
        // LAB T7 (J615-GPU-PWR): read-only snapshots of the firmware's own DATA.
        let mut t7: KVec<kernel::alloc::VVec<u32>> = KVec::new();
        if lab & 0x400_0000_0000 != 0 { self.lab_t7_snap(pdev, "S0-before-root", &mut t7); }
        let root = self.inner.config.root();
        Pin::new(&mut self.inner.transport).send_message(0x20,
            0x0081_0000_0000_0000 | (root & ((1u64 << 44) - 1)))?;
        if lab & 0x1000_0000 != 0 {
            // LAB T3e: the device-control doorbell right after the InitData root, as
            // djdev/g16-272-wip-s1 boot.rs sends it on both 25G83 and 27.2.
            Pin::new(&mut self.inner.transport).send_message(0x21, 0x0083_0000_0000_0011)?;
            if lab & 0x1_0000_0000 == 0 {
                dev_info!(pdev.as_ref(), "M3 LAB T3e: 0x0083000000000011 on EP 0x21 right after the root\n");
            }
        }
        if lab & 0x1_0000_0000 != 0 && lab & 0x2_0000_0000_0000 == 0 {
            self.lab_t6_pair(pdev)?;
            if lab & 0x1000_0000 != 0 {
                dev_info!(pdev.as_ref(), "M3 LAB T6: (0x0083000000000011 was sent right after the root, before the pair)\n");
            }
        }
        self.inner.boot_step = BootStep::AwaitReady;
        let deadline = Instant::<Monotonic>::now();
        let mut t7h: KVec<[u32; 10]> = KVec::new();
        while !self.inner.config.ready()? {
            self.lab_t7h_sample(&deadline, &mut t7h);
            let inner: &mut Inner = &mut *self.inner;
            inner.config.drain(&inner.drm)?;
            if !inner.state.healthy() { return Err(EIO); }
            if deadline.elapsed() >= Delta::from_secs(2) { return Err(ETIMEDOUT); }
            fsleep(Delta::from_millis(1));
        }
        if lab & 0x4000_0000_0000 != 0 {
            // T7h: keep sampling 300 ms after READY (the CRE power-up ran ~27 ms after READY in
            // T7a); 100 us steps, no drain, no doorbell. Printed after the loop.
            let t1 = Instant::<Monotonic>::now();
            while t1.elapsed() < Delta::from_millis(300) {
                self.lab_t7h_sample(&deadline, &mut t7h);
                if lab & 0x1_0000_0000_0000 != 0 {
                    // T7l: keep the trace ring drained (512 slots) through the window.
                    let inner: &mut Inner = &mut *self.inner;
                    let _ = inner.config.drain(&inner.drm);
                }
                fsleep(Delta::from_micros(100));
            }
            self.lab_t7h_print(pdev, "root..READY+300ms", &t7h);
            if lab & 0x8000_0000_0000 != 0 {
                // LAB T7i (diagnostic): the AP restores position 34 +0x00 bit 0, then 50 ms of
                // [t, +0x00, +0x10, +0x20, devctl read, completion, write] on change.
                let r = self.inner.device.lab_t7i_enable();
                let t2 = Instant::<Monotonic>::now();
                let mut tl: KVec<[u32; 7]> = KVec::new();
                while t2.elapsed() < Delta::from_millis(50) {
                    let mut d = [0u32; 9];
                    self.inner.device.lab_t7h_dump(0xd10000, &mut d);
                    let c = self.inner.config.lab_devctl_cursors().unwrap_or([0xdead; 3]);
                    let e = [(t2.elapsed().as_nanos() / 1000) as u32, d[0], d[4], d[8], c[0], c[1], c[2]];
                    if tl.last().map_or(true, |l| l[1..] != e[1..]) && tl.len() < 64 { let _ = tl.push(e, GFP_KERNEL); }
                    udelay(Delta::from_micros(20));
                }
                dev_info!(pdev.as_ref(), "M3 LAB T7i: pos34 +0x00 |= 1 -> (old, readback) {:x?}; healthy {}\n", r, self.inner.state.healthy());
                for e in tl.iter() {
                    dev_info!(pdev.as_ref(), "M3 LAB T7i t={} us: pos34 +0x00={:#x} +0x10={:#x} +0x20={:#x} devctl [{}, {}, {}]\n", e[0], e[1], e[2], e[3], e[4], e[5], e[6]);
                }
            }
        }
        if lab & 0x3_0000_0000_0000 == 0x3_0000_0000_0000 && lab & 0x1_0000_0000 != 0 {
            // LAB T7m (J615-GPU-PWR3): the same G16 boot pair, posted only after READY (+300 ms
            // with T7h) instead of right after the root; trace drained before and after.
            {
                let inner: &mut Inner = &mut *self.inner;
                let _ = inner.config.drain(&inner.drm);
            }
            dev_info!(pdev.as_ref(), "M3 LAB T7m: posting the boot pair AFTER READY\n");
            let r = self.lab_t6_pair(pdev);
            dev_info!(pdev.as_ref(), "M3 LAB T7m: pair after READY -> {:?}; devctl {:?}; healthy {}\n",
                r.is_ok(), self.inner.config.lab_devctl_cursors(), self.inner.state.healthy());
            let inner: &mut Inner = &mut *self.inner;
            let _ = inner.config.drain(&inner.drm);
        }
        if lab != 0 && super::m3_params::lab272_go() != 0 && lab & 1 != 0 {
            // LAB T7p (J615-GPU-PWR4): the boot pair retired; continue to registration the way the
            // G16 27.2 boot does (no Register / Idle controls after IMPORT_GLOBALS + START).
            let cur = self.inner.config.lab_devctl_cursors();
            dev_info!(pdev.as_ref(), "M3 LAB T7p: continuing past READY to device registration; devctl {:?} healthy {}\n",
                cur, self.inner.state.healthy());
            if !matches!(cur, Ok([a, b, c]) if a == c && b == c && c != 0) { return Err(ETIMEDOUT); }
            self.inner.boot_step = BootStep::PostReady;
            let inner: &mut Inner = &mut *self.inner;
            let _ = inner.config.log_ready(&inner.drm);
            inner.state.health.set_gpu_pending(false);
            return Ok(());
        }
        if lab != 0 {
            return self.lab272_after_ready(pdev, lab, first, &mut t7);
        }
        self.retire_extended_control(first)?;
        self.inner.boot_step = BootStep::DeviceControl;
        // Each data master registers its two firmware engine classes.
        for ordinal in 0..6 {
            let action = Action::Register { pipe: ordinal / 2, engine: ordinal % 2 + 1 };
            self.send_extended_control(action)?;
        }
        self.inner.boot_step = BootStep::PostReady;
        self.send_extended_control(Action::Idle { enabled: true })?;
        let inner: &mut Inner = &mut *self.inner;
        inner.config.check_pstate(&inner.drm, &inner.device, "after native boot")?;
        inner.config.log_ready(&inner.drm)?;
        inner.state.health.set_gpu_pending(false);
        dev_info!(pdev.as_ref(), "M3: extended firmware ready; native controllers and idle policy admitted\n");
        Ok(())
    }

    /// LAB ONLY (J615-GPU-DIFF T6): the G16 26B123 boot (djdev/g16-272 boot.rs run(), 923d1ec2)
    /// right after the InitData root, BEFORE the firmware idles: scheduler request pending (set
    /// to 1 if 0), IMPORT_GLOBALS + START behind ONE generation/write update and ONE
    /// 0x0084000000000011 doorbell, retirement polled every 5 us for 20 ms without draining,
    /// then 0x0083000000000010. Logs the index timeline; never fails the boot on a timeout.
    fn lab_t6_pair(&mut self, pdev: &platform::Device<Core<'_>>) -> Result {
        let lab = super::m3_params::lab272();
        let o = super::m3_params::lab272_ops();
        let first = if o & 0xff == 0 { 0x35 } else { (o & 0xff) as u32 };
        let second = if (o >> 8) & 0xff == 0 { 0x0a } else { ((o >> 8) & 0xff) as u32 };
        let mut ops = KVec::new();
        if o & 0x1_0000 == 0 { ops.push(first, GFP_KERNEL)?; }
        ops.push(second, GFP_KERNEL)?;
        let t0 = Instant::<Monotonic>::now();
        let pending = self.inner.config.lab272_request()?;
        if pending == 0 { self.inner.config.lab_set_request(1)?; }
        let tp = self.inner.config.lab_tally_phase()?;
        let globals = lab & 0x10_0000_0000 == 0;
        let next = self.inner.config.lab_boot_pair(&ops, globals)?;
        let old = self.inner.device.lab_set_generation(next)?;
        Pin::new(&mut self.inner.transport).send_message(0x21, 0x0084_0000_0000_0011)?;
        let posted = t0.elapsed().as_nanos() / 1000;
        // Timeline kept in memory, printed after 0x0083..10 (no console I/O while the firmware runs).
        let mut tl = [[0u32; 7]; 24];
        let mut n = 0usize;
        let mut last = [u32::MAX; 5];
        let mut retired = false;
        loop {
            let c = self.inner.config.lab_devctl_cursors()?;
            let tp = self.inner.config.lab_tally_phase().unwrap_or([0xdead; 2]);
            let r = self.inner.config.ready().map(|b| b as u32).unwrap_or(0xdead);
            let now = [c[0], c[1], r, tp[0], tp[1]];
            if now != last && n < 24 {
                tl[n] = [(t0.elapsed().as_nanos() / 1000) as u32, c[0], c[1], c[2], r, tp[0], tp[1]];
                n += 1;
                last = now;
            }
            if c[0] == next && c[1] == next { retired = true; break; }
            if !self.inner.state.healthy() { break; }
            if t0.elapsed() > Delta::from_millis(20) { break; }
            udelay(Delta::from_micros(5));
        }
        let us = t0.elapsed().as_nanos() / 1000;
        Pin::new(&mut self.inner.transport).send_message(0x21, 0x0083_0000_0000_0010)?;
        dev_info!(pdev.as_ref(), "M3 LAB T6: boot pair {:#x?} posted {} us after the root doorbell: scheduler request was {}, tally/phase {:?}, write -> {}, SGX+0xd60000 {} -> {}, Globals gen {}\n",
            &ops[..], posted, pending, tp, next, old, next, globals);
        for e in &tl[..n] {
            dev_info!(pdev.as_ref(), "M3 LAB T6 t={} us: devctl read/completion/write [{}, {}, {}] ready {} tally {} phase {}\n",
                e[0], e[1], e[2], e[3], e[4], e[5], e[6]);
        }
        let tp = self.inner.config.lab_tally_phase()?;
        dev_info!(pdev.as_ref(), "M3 LAB T6: >>> boot pair retired: {} ({} us); cursors {:?} tally/phase {:?} ready {} +0x51b4={} healthy {}; 0x0083000000000010 sent\n",
            retired, us, self.inner.config.lab_devctl_cursors()?, tp, self.inner.config.ready().unwrap_or(false),
            self.inner.config.lab272_request().unwrap_or(0xdead), self.inner.state.healthy());
        Ok(())
    }

    /// LAB ONLY (J615-GPU3 T2): after READY, Satya's G14 27.2 order up to the boot job, then a
    /// deliberate stop (no Register controls, no compute, no MMIO): keep-powered record +
    /// DEVICE_CONTROL_KICK, then the command-handler installation request (+0x51b4) clearing.
    /// LAB ONLY (J615-GPU-PWR T7): snapshot the firmware DATA (fw-data, read-only), log the
    /// t-6750 rendezvous words (scheduler state DATA +0xa9e98, completion event DATA +0xa9c30),
    /// the host-visible power words and the u32 diff against the previous snapshot.
    fn lab_t7_snap(&mut self, pdev: &platform::Device<Core<'_>>, tag: &str, t7: &mut KVec<kernel::alloc::VVec<u32>>) {
        let t0 = Instant::<Monotonic>::now();
        let snap = match self.inner.device.firmware().lab_fwdata_snapshot(pdev) {
            Ok(v) => v,
            Err(e) => { dev_info!(pdev.as_ref(), "M3 LAB T7 {}: fw-data snapshot failed {:?}\n", tag, e); return; }
        };
        let us = t0.elapsed().as_nanos() / 1000;
        let pw = self.inner.config.lab_pwr_words();
        let cur = self.inner.config.lab_devctl_cursors();
        let ready = self.inner.config.ready().unwrap_or(false);
        dev_info!(pdev.as_ref(), "M3 LAB T7 {}: {} words in {} us; devctl {:?} ready {} healthy {}; [Globals+0xe45, fwdata+0xedc8, perf+0x10, perf+0x38, perf+0xa4, rt+0x479 lo/hi, +0x51b4] = {:x?}\n",
            tag, snap.len(), us, cur, ready, self.inner.state.healthy(), pw);
        for (name, base, n) in [("sched-state", 0xa9e80usize, 16usize), ("pwr-event", 0xa9c00, 32)] {
            let i = base / 4;
            if i + n > snap.len() { continue; }
            for k in (0..n).step_by(8) {
                dev_info!(pdev.as_ref(), "M3 LAB T7 {} {} DATA+{:#x}: {:08x?}\n", tag, name, base + k * 4, &snap[i + k..i + k + 8]);
            }
        }
        if super::m3_params::lab272() & 0x1_0000_0000_0000 != 0 {
            let inner: &mut Inner = &mut *self.inner;
            inner.config.lab_t7l_words(&inner.drm, tag);
            let d = inner.config.drain(&inner.drm);
            if d.is_err() { dev_info!(pdev.as_ref(), "M3 LAB T7l {}: drain {:?}\n", tag, d); }
        }
        if super::m3_params::lab272() & 0x4000_0000_0000 != 0 {
            let r = self.inner.device.lab_t7h_regs();
            let w = self.inner.config.lab_t7h_words();
            // T7h2: the position-34 (SGX+0xd10000) and position-31 (SGX+0xd04000) blocks
            // around the counter-enable word, read-only.
            for base in [0xd10000usize, 0xd10040, 0xd11000, 0xd04000, 0xd04040, 0xe01000] {
                let mut d = [0u32; 16];
                self.inner.device.lab_t7h_dump(base, &mut d);
                dev_info!(pdev.as_ref(), "M3 LAB T7h {} dump SGX+{:#x}: {:08x?}\n", tag, base, d);
            }
            dev_info!(pdev.as_ref(), "M3 LAB T7h {} SGX [e01000, e01014, d0d090, d53c40, d10010, d04010, d11008, d1100c] = {:08x?}; host [H+0xfc0, H+0x1054, rt+0 lo/hi, H va lo/hi, P+0, P+4, P+0x10, P+0x38, P+0xa4, rt+0x324] = {:x?}\n", tag, r, w);
        }
        // T7e: the PMP PTD read window the GPU firmware gets at register-map position 10
        // (pmp_report 0x2d03c0000, entry e at +16*e; LAB constant, read-only): PMP-STATUS 1,
        // DVFS-STATE 8, SOC-DEV-PS-REQ 0x100, SOC-DEV-PS-ACK 0x108, SOC-DEV-DVFS 0x110,
        // GFX-TO-SMC 0x172..0x179, LTS-TO-GFX 0x1b8, PMU-TO-GFX 0x1b9 (J615 ADT ptd-range).
        // SAFETY: device memory, 0x2000 bytes, volatile 8-byte loads only, unmapped below.
        let ptd = unsafe { kernel::bindings::ioremap_np(0x2_d03c_0000, 0x2000) } as *const u64;
        if !ptd.is_null() {
            let mut v = [0u64; 16];
            for (slot, e) in v.iter_mut().zip([1usize, 8, 0x100, 0x101, 0x108, 0x109, 0x110, 0x111,
                0x172, 0x173, 0x174, 0x175, 0x176, 0x177, 0x1b8, 0x1b9]) {
                // SAFETY: e * 16 + 8 <= 0x2000.
                *slot = unsafe { ptd.add(e * 2).read_volatile() };
            }
            // SAFETY: mapped above.
            unsafe { kernel::bindings::iounmap(ptd as *mut core::ffi::c_void) };
            dev_info!(pdev.as_ref(), "M3 LAB T7e {} PTD [status, dvfs, ps-req x2, ps-ack x2, soc-dvfs x2, gfx-to-smc x6, lts-to-gfx, pmu-to-gfx] = {:x?}\n", tag, v);
        }
        if let Some(prev) = t7.last() {
            let mut changed = 0usize;
            for (i, (&a, &b)) in prev.iter().zip(snap.iter()).enumerate() {
                if a != b {
                    if changed < 200 {
                        dev_info!(pdev.as_ref(), "M3 LAB T7 diff {} DATA+{:#x}: {:#x} -> {:#x}\n", tag, i * 4, a, b);
                    }
                    changed += 1;
                }
            }
            dev_info!(pdev.as_ref(), "M3 LAB T7 diff {}: {} words changed of {}\n", tag, changed, snap.len());
        }
        let _ = t7.push(snap, GFP_KERNEL);
    }

    /// LAB ONLY (J615-GPU-PWR3 T7h): one timeline sample of the SGX completion inputs and the
    /// perf phase words; kept only when a status word changed (counters excluded).
    fn lab_t7h_sample(&mut self, t0: &Instant<Monotonic>, tl: &mut KVec<[u32; 10]>) {
        if super::m3_params::lab272() & 0x4000_0000_0000 == 0 || tl.len() >= 64 { return; }
        let r = self.inner.device.lab_t7h_regs();
        let w = self.inner.config.lab_t7h_words().unwrap_or([0xdead; 12]);
        let e = [(t0.elapsed().as_nanos() / 1000) as u32, r[0], r[1], r[2], r[3], r[4], r[5], w[6], w[8], w[9]];
        if let Some(l) = tl.last() { if l[1..] == e[1..] { return; } }
        let _ = tl.push(e, GFP_KERNEL);
    }

    fn lab_t7h_print(&self, pdev: &platform::Device<Core<'_>>, tag: &str, tl: &KVec<[u32; 10]>) {
        for e in tl.iter() {
            dev_info!(pdev.as_ref(), "M3 LAB T7h tl {} t={} us: e01000={:#x} e01014={:#x} d0d090={:#x} d53c40={:#x} d10010={:#x} d04010={:#x} P+0={} P+0x10={} P+0x38={}\n",
                tag, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8], e[9]);
        }
        dev_info!(pdev.as_ref(), "M3 LAB T7h tl {}: {} distinct samples\n", tag, tl.len());
    }

    /// LAB ONLY (J615-GPU-PWR T7d): changed ranges S4 -> S5 (gap <= 4 words merged) and a
    /// dump of DATA +0xa9800..+0xaa000 and every changed word at DATA >= +0xa0000 in S5.
    fn lab_t7_ranges(&mut self, pdev: &platform::Device<Core<'_>>, t7: &KVec<kernel::alloc::VVec<u32>>) {
        let n = t7.len();
        if n < 2 { return; }
        let (a, b) = (&t7[n - 2], &t7[n - 1]);
        let mut ranges = 0usize;
        let mut i = 0usize;
        while i < b.len() {
            if a[i] == b[i] { i += 1; continue; }
            let start = i;
            let mut end = i;
            let mut j = i + 1;
            while j < b.len() && j <= end + 4 { if a[j] != b[j] { end = j; } j += 1; }
            if ranges < 400 {
                dev_info!(pdev.as_ref(), "M3 LAB T7d range DATA+{:#x}..+{:#x} ({} words)\n", start * 4, end * 4 + 4, end - start + 1);
            }
            ranges += 1;
            i = end + 1;
        }
        dev_info!(pdev.as_ref(), "M3 LAB T7d: {} changed ranges S4 -> S5\n", ranges);
        for k in (0xa9800 / 4..0xaa000 / 4).step_by(8) {
            if k + 8 > b.len() { break; }
            dev_info!(pdev.as_ref(), "M3 LAB T7d dump DATA+{:#x}: {:08x?}\n", k * 4, &b[k..k + 8]);
        }
        let mut shown = 0usize;
        for k in 0xa0000 / 4..b.len() {
            if a[k] != b[k] && shown < 600 {
                dev_info!(pdev.as_ref(), "M3 LAB T7d hi DATA+{:#x}: {:#x} -> {:#x}\n", k * 4, a[k], b[k]);
                shown += 1;
            }
        }
    }

    fn lab272_after_ready(&mut self, pdev: &platform::Device<Core<'_>>, lab: u64, first: u32, t7: &mut KVec<kernel::alloc::VVec<u32>>) -> Result {
        if lab & 0x400_0000_0000 != 0 { self.lab_t7_snap(pdev, "S1-ready", t7); }
        use super::m3_channel_format::Action;
        let t0 = Instant::<Monotonic>::now();
        {
            let inner: &mut Inner = &mut *self.inner;
            let _ = inner.config.log_ready(&inner.drm);
            let _ = inner.config.lab272_words(&inner.drm, "READY");
        }
        dev_info!(pdev.as_ref(), "M3 LAB T2 mode={:#x}: >>> firmware READY (runtime flags +0x14 = 1)\n", lab);
        if lab & 1 == 0 {
            let r = self.retire_extended_control(first);
            dev_info!(pdev.as_ref(), "M3 LAB T2: staged Initialize retired: {:?}\n", r.is_ok());
            let cur = self.inner.config.lab_devctl_cursors();
            dev_info!(pdev.as_ref(), "M3 LAB T3d: after the staged Initialize: cursors read/completion/write {:?} (expected {})\n", cur, first);
            // T3d goes on to its observation steps either way.
            if lab & 0x800_0000 == 0 { r?; }
        }
        let snap = self.inner.config.lab_snapshot();
        if let Ok(snap) = snap.as_ref() {
            fsleep(Delta::from_millis(20));
            let inner: &mut Inner = &mut *self.inner;
            let _ = inner.config.lab_diff(&inner.drm, snap, "idle-20ms");
        }
        if lab & 0x400_0000_0000 != 0 { self.lab_t7_snap(pdev, "S2-idle20ms", t7); }
        if lab & 0x2000_0000 != 0 && lab & 2 != 0 {
            return self.lab_locate(pdev, t0);
        }
        if lab & 0x800_0000 != 0 && lab & 2 != 0 {
            return self.lab_t3d(pdev, t0);
        }
        let snap = self.inner.config.lab_snapshot();
        if lab & 2 != 0 {
            let r = self.send_extended_control(Action::Idle { enabled: false });
            if let Ok(snap) = snap.as_ref() {
                let inner: &mut Inner = &mut *self.inner;
                let _ = inner.config.lab_diff(&inner.drm, snap, "after-job");
            }
            dev_info!(pdev.as_ref(), "M3 LAB T2: keep-powered + DEVICE_CONTROL_KICK acknowledged: {:?} ({} us)\n",
                r.is_ok(), t0.elapsed().as_nanos() / 1000);
            let cur = self.inner.config.lab_devctl_cursors();
            let gen = self.inner.device.lab_read_generation();
            dev_info!(pdev.as_ref(), "M3 LAB T3: device-control cursors read/completion/write {:?}, SGX+0xd60000 = {:?}, healthy {}\n",
                cur, gen, self.inner.state.healthy());
            r?;
        }
        let deadline = Instant::<Monotonic>::now();
        loop {
            let inner: &mut Inner = &mut *self.inner;
            inner.config.drain(&inner.drm)?;
            if !inner.state.healthy() { return Err(EIO); }
            if inner.config.lab272_request()? == 0 {
                dev_info!(pdev.as_ref(), "M3 LAB T2: >>> command-handler request +0x51b4 cleared ({} us after READY)\n",
                    t0.elapsed().as_nanos() / 1000);
                break;
            }
            if deadline.elapsed() >= Delta::from_secs(2) {
                dev_info!(pdev.as_ref(), "M3 LAB T2: +0x51b4 still set after 2 s\n");
                break;
            }
            fsleep(Delta::from_millis(1));
        }
        {
            let inner: &mut Inner = &mut *self.inner;
            let _ = inner.config.lab272_words(&inner.drm, "END");
        }
        fsleep(Delta::from_millis(200));
        if lab & 0x400_0000_0000 != 0 {
            self.lab_t7_snap(pdev, "S3-end", t7);
            fsleep(Delta::from_millis(100));
            self.lab_t7_snap(pdev, "S3b-end+100ms-nodoorbell", t7);
            // One more device-control doorbell with the record still pending: does the
            // scheduler's private state change (work queued for a parked scheduler)?
            let _ = Pin::new(&mut self.inner.transport).send_message(0x21, 0x0084_0000_0000_0011);
            fsleep(Delta::from_millis(50));
            self.lab_t7_snap(pdev, "S4-after-0x0084..11", t7);
            if lab & 0x1000_0000_0000 != 0 {
                // LAB T7d: the GFX ASC keeps DATA in a write-back cache (T7a: 0 DATA words moved
                // in 370 ms while the perf object moved). RTKit idle (AP, then IOP 0x201 = sleep,
                // retain state) makes the firmware write it back before powering down.
                let t = Instant::<Monotonic>::now();
                let r = Pin::new(&mut self.inner.transport).idle();
                dev_info!(pdev.as_ref(), "M3 LAB T7d: RTKit idle -> {:?} in {} us; healthy {} crashed {}\n",
                    r, t.elapsed().as_nanos() / 1000, self.inner.state.healthy(), self.inner.transport.is_crashed());
                fsleep(Delta::from_millis(20));
                self.lab_t7_snap(pdev, "S5-after-rtkit-idle", t7);
                self.lab_t7_ranges(pdev, t7);
            }
        }
        fsleep(Delta::from_millis(200));
        let healthy = self.inner.state.healthy();
        dev_info!(pdev.as_ref(), "M3 LAB T2: firmware healthy 200 ms later: {}; LAB STOP (no Register, no compute, no MMIO)\n", healthy);
        Err(ECANCELED)
    }

    /// LAB ONLY (J615-GPU4 T3d): the first job, then 27.2 doorbell variants and generation = tally,
    /// each step followed by a diff of every InitData object. Observation only; then LAB STOP.
    fn lab_t3d(&mut self, pdev: &platform::Device<Core<'_>>, t0: Instant<Monotonic>) -> Result {
        use super::m3_channel_format::Action;
        let snap = self.inner.config.lab_snapshot_all()?;
        let r = self.send_extended_control(Action::Idle { enabled: false });
        dev_info!(pdev.as_ref(), "M3 LAB T3d: step job (keep-powered + 0x0084000000000011): acknowledged {:?} ({} us)\n",
            r.is_ok(), t0.elapsed().as_nanos() / 1000);
        self.lab_t3d_after(pdev, &snap, "job")?;
        for (tag, message, gen0) in [("k83-11", 0x0083_0000_0000_0011u64, false),
                                      ("k83-10", 0x0083_0000_0000_0010, false),
                                      ("gen0-k84", 0x0084_0000_0000_0011, true)] {
            let snap = self.inner.config.lab_snapshot_all()?;
            if gen0 {
                self.inner.config.lab_set_globals_generation(0)?;
                dev_info!(pdev.as_ref(), "M3 LAB T3d: Globals +0xe45 generation -> 0 (= tally)\n");
            }
            Pin::new(&mut self.inner.transport).send_message(0x21, message)?;
            dev_info!(pdev.as_ref(), "M3 LAB T3d: step {}: sent {:#018x} on EP 0x21\n", tag, message);
            self.lab_t3d_after(pdev, &snap, tag)?;
            if !self.inner.state.healthy() { break; }
        }
        fsleep(Delta::from_millis(200));
        dev_info!(pdev.as_ref(), "M3 LAB T3d: firmware healthy at the end: {}; LAB STOP\n", self.inner.state.healthy());
        Err(ECANCELED)
    }

    /// LAB ONLY (J615-GPU5 T5): black-box ring locate. The device-control record is published
    /// (as T3c), then: doorbell sweeps, the record in the firmware-control ring, the write
    /// index in every word of both control states, then the record in all 12 submit rings
    /// (submit doorbells are never rung with a record pending). After each step every
    /// host->firmware read/completion/write word is compared. Observation only; LAB STOP.
    fn lab_locate(&mut self, pdev: &platform::Device<Core<'_>>, t0: Instant<Monotonic>) -> Result {
        use super::m3_channel_format::Action;
        let snap = self.inner.config.lab_snapshot_all()?;
        let r = self.send_extended_control(Action::Idle { enabled: false });
        dev_info!(pdev.as_ref(), "M3 LAB T5: job (keep-powered + 0x0084000000000011): acknowledged {:?} ({} us)\n",
            r.is_ok(), t0.elapsed().as_nanos() / 1000);
        self.lab_t3d_after(pdev, &snap, "t5-job")?;
        let mut base = self.inner.config.lab_host_cursors()?;
        dev_info!(pdev.as_ref(), "M3 LAB T5 base cursors (states 0..22 submit, 24 devctl, 34 fwctl) {:?}\n", base);
        let mut record = [0u8; 64];
        Action::Idle { enabled: false }.encode(&mut record).map_err(|_| EINVAL)?;
        // 1: doorbell sweep, only the device-control record pending (submit rings empty).
        let mut doorbells = KVec::new();
        for n in 0..0x20u64 { doorbells.push(0x0083_0000_0000_0000u64 | n, GFP_KERNEL)?; }
        for n in [0x10u64, 0x12, 0x13, 0x00, 0x01, 0x02, 0x0f, 0x14, 0x15, 0x16, 0x17, 0x18, 0x1f] {
            doorbells.push(0x0084_0000_0000_0000u64 | n, GFP_KERNEL)?;
        }
        if !self.lab_locate_ring(pdev, &doorbells, &mut base, "sweep")? { return self.lab_locate_end(pdev); }
        // 2: the record in the firmware-control ring (FirmwareData channel) too.
        let w = self.inner.config.lab_publish_record(crate::m3::m3_init_storage::FW_CONTROL_STATE, &record)?;
        dev_info!(pdev.as_ref(), "M3 LAB T5 step fwctl: record in the firmware-control ring, write -> {}\n", w);
        let k = [0x0084_0000_0000_0010u64, 0x0083_0000_0000_0010, 0x0084_0000_0000_0011, 0x0083_0000_0000_0011];
        if !self.lab_locate_ring(pdev, &k, &mut base, "fwctl")? { return self.lab_locate_end(pdev); }
        // 3: the write index in every word of both control states (a moved write word).
        let dc = self.inner.config.lab_host_cursors()?;
        self.inner.config.lab_fill_state(crate::m3::m3_init_storage::DEVICE_CONTROL * 2, dc[12][2])?;
        self.inner.config.lab_fill_state(crate::m3::m3_init_storage::FW_CONTROL_STATE, dc[13][2])?;
        dev_info!(pdev.as_ref(), "M3 LAB T5 step fill: devctl state words = {}, fwctl state words = {}\n", dc[12][2], dc[13][2]);
        if !self.lab_locate_ring(pdev, &k, &mut base, "fill")? { return self.lab_locate_end(pdev); }
        // 4: the record in all 12 submit rings; only the control doorbells are rung.
        for n in 0..12usize {
            let _ = self.inner.config.lab_publish_record(n * 2, &record)?;
        }
        dev_info!(pdev.as_ref(), "M3 LAB T5 step submit: record + write 1 in all 12 submit states\n");
        if !self.lab_locate_ring(pdev, &k, &mut base, "submit")? { return self.lab_locate_end(pdev); }
        self.lab_locate_end(pdev)
    }

    fn lab_locate_end(&mut self, pdev: &platform::Device<Core<'_>>) -> Result {
        fsleep(Delta::from_millis(200));
        let cur = self.inner.config.lab_host_cursors();
        dev_info!(pdev.as_ref(), "M3 LAB T5 end: cursors {:?}, healthy {}; LAB STOP\n", cur, self.inner.state.healthy());
        Err(ECANCELED)
    }

    /// Ring each doorbell, wait 60 ms draining, report any host-state word that moved.
    /// Returns false once the firmware is unhealthy.
    fn lab_locate_ring(&mut self, pdev: &platform::Device<Core<'_>>, doorbells: &[u64],
                       base: &mut [[u32; 3]; 14], tag: &str) -> Result<bool> {
        let snap = self.inner.config.lab_snapshot_all()?;
        for &message in doorbells {
            Pin::new(&mut self.inner.transport).send_message(0x21, message)?;
            for _ in 0..60 {
                let inner: &mut Inner = &mut *self.inner;
                let _ = inner.config.drain(&inner.drm);
                if !inner.state.healthy() { break; }
                fsleep(Delta::from_millis(1));
            }
            let now = self.inner.config.lab_host_cursors()?;
            let healthy = self.inner.state.healthy();
            let mut moved = 0;
            for (n, st) in Config::LAB_HOST_STATES.iter().enumerate() {
                if now[n] != base[n] {
                    dev_info!(pdev.as_ref(), "M3 LAB T5 >>> {} {:#018x}: state obj{} r/c/w {:?} -> {:?}\n",
                        tag, message, st, base[n], now[n]);
                    moved += 1;
                }
            }
            dev_info!(pdev.as_ref(), "M3 LAB T5 {} {:#018x}: {} states moved, healthy {}\n", tag, message, moved, healthy);
            *base = now;
            if !healthy { return Ok(false); }
        }
        let inner: &mut Inner = &mut *self.inner;
        let _ = inner.config.lab_diff_all(&inner.drm, &snap, tag);
        Ok(true)
    }

    fn lab_t3d_after(&mut self, pdev: &platform::Device<Core<'_>>, snap: &KVec<KVec<u32>>, tag: &str) -> Result {
        for _ in 0..500 {
            let inner: &mut Inner = &mut *self.inner;
            let _ = inner.config.drain(&inner.drm);
            if !inner.state.healthy() { break; }
            fsleep(Delta::from_millis(1));
        }
        let cur = self.inner.config.lab_devctl_cursors();
        let gen = self.inner.device.lab_read_generation();
        let req = self.inner.config.lab272_request();
        dev_info!(pdev.as_ref(), "M3 LAB T3d {}: cursors read/completion/write {:?}, SGX+0xd60000 {:?}, +0x51b4 {:?}, healthy {}\n",
            tag, cur, gen, req, self.inner.state.healthy());
        let inner: &mut Inner = &mut *self.inner;
        inner.config.lab_diff_all(&inner.drm, snap, tag)
    }

    fn send_extended_control(&mut self, action: super::m3_channel_format::Action) -> Result {
        if super::m3_params::lab272() & 0x400_0000 != 0 {
            // LAB T3c: publish the host-owned device-control generation (SGX+0xd60000 +0)
            // before the write index and the doorbell, as djdev/g16-272-wip-s1 does.
            let next = self.inner.config.lab_next_write()?;
            let old = self.inner.device.lab_set_generation(next)?;
            dev_info!(self.inner.drm.as_ref(), "M3 LAB T3c: device-control generation SGX+0xd60000 {} -> {} (read back)\n", old, next);
        }
        let cursor = self.inner.config.control_extended(action)?;
        Pin::new(&mut self.inner.transport).send_message(0x21, 0x0084_0000_0000_0011)?;
        self.retire_extended_control(cursor)
    }

    fn retire_extended_control(&mut self, expected: u32) -> Result {
        let deadline = Instant::<Monotonic>::now();
        loop {
            let inner: &mut Inner = &mut *self.inner;
            inner.config.drain(&inner.drm)?;
            if !inner.state.healthy() { return Err(EIO); }
            if inner.config.control_done(expected)? { return Ok(()); }
            if deadline.elapsed() >= Delta::from_secs(2) { return Err(ETIMEDOUT); }
            fsleep(Delta::from_millis(1));
        }
    }

    fn send_control(&mut self, opcode: u32) -> Result {
        let next = match self.inner.config.control(opcode) {
            Ok(next) => next,
            Err(error) => {
                dev_err!(self.inner.drm.as_ref(), "M3: device control {:#x} queue failed ({:?})\n", opcode, error);
                return Err(error);
            }
        };
        let send_start = Instant::<Monotonic>::now();
        if let Err(error) = Pin::new(&mut self.inner.transport).send_message(0x21, 0x0083000000000011) {
            dev_err!(self.inner.drm.as_ref(), "M3: device control {:#x} mailbox send failed ({:?}), elapsed_ns={}\n",
                opcode, error, send_start.elapsed().as_nanos());
            return Err(error);
        }
        let start = Instant::<Monotonic>::now();
        loop {
            let inner: &mut Inner = &mut *self.inner;
            inner.config.drain(&inner.drm)?;
            if !inner.state.healthy() { return Err(EIO); }
            if inner.config.control_done(next)? { return Ok(()); }
            if start.elapsed() >= Delta::from_secs(2) {
                dev_err!(self.inner.drm.as_ref(), "M3: device control {:#x} acknowledgement timed out, elapsed_ns={}\n",
                    opcode, start.elapsed().as_nanos());
                return Err(ETIMEDOUT);
            }
            fsleep(Delta::from_millis(1));
        }
    }
}
impl Drop for Runtime {
    fn drop(&mut self) {
        let chip=self.inner.device.soc().chip_id;
        let _=self.inner.config.performance_request(chip,false);
        self.inner.state.health.mark_failed();
        // Unpublished packets never reach the firmware; a published batch's packets stay
        // retained below if the GPU may still use them, but their fences must not hang.
        self.inner.fail_pending(ENODEV);
        for batch in self.inner.active.iter() {Inner::finish_all(&batch.entries,Err(ENODEV));}
        if policy::retain_runtime(self.inner.device.stop_asc().is_err(),self.inner.gpu_pending) {
            // SAFETY: a live module reference pins callbacks with retained DMA.
            #[cfg(CONFIG_MODULE_UNLOAD)]
            unsafe { kernel::bindings::__module_get(kernel::module::this_module::<crate::LocalModule>().as_ptr()) };
            return;
        }
        // SAFETY: no GPU command is pending and ASC is stopped. Field order
        // drains callbacks before dropping retained commands, UAT and power.
        unsafe { ManuallyDrop::drop(&mut self.inner) };
    }
}

/// Same scaling contract as G16's qualified publication profiler. AP counter
/// rates may differ between SoCs; firmware command timestamps use 24 MHz.
pub(crate) fn physical_counter() -> u64 {
    let tick: u64;
    let frequency: u64;
    // SAFETY: Read architectural counters only; no device state is modified.
    unsafe { core::arch::asm!("mrs {f}, cntfrq_el0", "mrs {t}, cntpct_el0",
        f = out(reg) frequency, t = out(reg) tick,
        options(nomem, nostack, preserves_flags)) };
    let frequency = frequency & 0xffff_ffff;
    if frequency == 0 { return 0; }
    (tick / frequency) * 24_000_000 + (tick % frequency) * 24_000_000 / frequency
}

/// Adopts the running firmware's UAT on `soc`: the `mmu::Uat` of the admitted reserved regions
/// (ttbs, pagetables, handoff, shared-l2) and the PPL exchange with its startup epoch, as the
/// G15 backend does it on 7.2 (`g15::uat`).
fn adopt_uat(drm: &driver::AsahiDrmDevice, soc: &'static crate::m3::m3_soc::Soc,
    resources: &crate::m3::agx_resources::Resources, profile: super::m3_profile::Profile)
    -> Result<(mmu::Uat, crate::g15::uat::Window)> {
    let cfg = soc.hwcfg.ok_or(ENODEV)?;
    let [ttbs, tables, handoff, shared_l2, ..] = resources.regions;
    let range = |r: crate::m3::agx_resources::Region| r.base..r.base + r.size;
    let geometry = mmu::UatGeometry { ias: cfg.uat_ias.into(), oas: cfg.uat_oas };
    let regions = mmu::AdoptedRegions { handoff: range(handoff), ttbs: range(ttbs), kernel_root: tables.base };
    let uat = mmu::Uat::new_adopted_ram_with_user_upper(drm, geometry, &regions,
        profile == super::m3_profile::Profile::Legacy)?;
    let mut window = crate::g15::uat::Window::from_regions(handoff.base, ttbs.base, tables.base, shared_l2.base)?;
    if super::m3_profile::lab_v27() {
        crate::g15::uat::LAB_PPL_MAGIC.store(0x4b1d_0000_0000_0003, core::sync::atomic::Ordering::Relaxed);
    }
    window.bootstrap(drm.as_ref().as_ref(), &uat)?;
    // 7.1.12 cleaned every reserved-table write to the point of coherency; these regions may be
    // reserved System RAM mapped cacheable.
    window.clean_tables();
    Ok((uat, window))
}
