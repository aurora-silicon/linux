#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Compile the production queue admission gate with controlled credentials/backends."""
from pathlib import Path
import subprocess
import tempfile
root = Path(__file__).resolve().parents[2]
s = (root / 'drivers/gpu/drm/asahi/file.rs').read_text()
a = s.index('        if data.flags & !', s.index('pub(crate) fn queue_create('))
# Keep this credential/priority fixture scoped before queue-quota accounting.
b = s.index('        let share =', a)
gate = s[a:b]
predicate = (root / 'drivers/gpu/drm/asahi/m3/m3_drm.rs').read_text().split('pub(crate) fn supports_high_priority(&self) -> bool {', 1)[1].split('\n    }', 1)[0]
submit = (root / 'drivers/gpu/drm/asahi/m3/m3_submit.rs').read_text()
ordering = submit.split('        let urgency=', 1)[1].split('        Ok(Self', 1)[0]
ordering = 'let urgency=' + ordering
assert 'uapi::drm_asahi_priority_DRM_ASAHI_PRIORITY_REALTIME - data.priority' in s
unit = r'''
#![allow(dead_code, non_upper_case_globals)]
use std::any::Any;
const EINVAL:i32=22; const EACCES:i32=13;
macro_rules! cls_pr_debug { ($($arg:tt)*) => {} }
mod uapi {
 pub const drm_asahi_priority_DRM_ASAHI_PRIORITY_REALTIME:u32=3;
 pub const drm_asahi_priority_DRM_ASAHI_PRIORITY_HIGH:u32=2;
 pub const drm_asahi_queue_create_flags_DRM_ASAHI_QUEUE_CREATE_ASYNC_SUBMIT:u32=1;
}
mod bindings { pub const CAP_SYS_NICE:u32=23;
 pub unsafe fn capable(_:i32)->bool { CAP.with(|c|c.get()) }
 thread_local! {pub static CAP:std::cell::Cell<bool>=const {std::cell::Cell::new(false)};}
}
mod g17 {pub struct Gpu;}
mod m3 {pub mod m3_drm {
 #[derive(PartialEq)] pub enum Profile {Legacy, Extended}
 pub struct Soc {pub chip_id:u32}
 pub struct Backend {pub soc:Soc,pub profile:Profile}
 impl Backend {pub fn supports_high_priority(&self)->bool { PREDICATE }}
}}
struct Gpu(Box<dyn Any>); impl Gpu {fn as_any(&self)->&dyn Any {&*self.0}}
struct Reg {gpu:Gpu}
struct Data {flags:u32,priority:u32}
struct File(bool); impl File {fn is_current_master(&self)->bool {self.0}}
fn admit(reg_data:&Reg,data:&Data,file:&File)->Result<(),i32> { GATE Ok(()) }
mod sched {
 #[derive(Debug,PartialEq)] pub enum Priority {Low,Normal,High,Kernel}
}
fn ordering(priority:u32)->Result<(u8,sched::Priority),i32> {
 ORDERING
 Ok((urgency,priority))
}
fn main() {
 use m3::m3_drm::*;
 let mut n=0;
 for backend in 0..5 { for cap in [false,true] { for master in [false,true] {
  let gpu:Box<dyn Any>=match backend {
   0=>Box::new(g17::Gpu),
   1=>Box::new(Backend{soc:Soc{chip_id:0x8122},profile:Profile::Extended}),
   2=>Box::new(Backend{soc:Soc{chip_id:0x8122},profile:Profile::Legacy}),
   3=>Box::new(Backend{soc:Soc{chip_id:0x6030},profile:Profile::Extended}),
   _=>Box::new(())};
  let reg=Reg{gpu:Gpu(gpu)};
  bindings::CAP.with(|c|c.set(cap));
  for flags in [0,1,u32::MAX] { for priority in [0,1,2,3,4,u32::MAX] {
   // The async flag passes this gate; a backend without it refuses it later.
   let expected=if flags&!1!=0 || priority>=3 {Err(EINVAL)}
    else if priority!=2 {Ok(())}
    else if backend!=0 && !(backend==1 && cfg!(CONFIG_DRM_ASAHI_M3_T8122)) {Err(EINVAL)}
    else if cap||master {Ok(())} else {Err(EACCES)};
   assert_eq!(admit(&reg,&Data{flags,priority},&File(master)),expected,
    "backend={backend} cap={cap} master={master} flags={flags} priority={priority}"); n+=1;
  }}
 }}}
 for (uapi,expected) in [(0,sched::Priority::Low),(1,sched::Priority::Normal),(2,sched::Priority::High)] {
  assert_eq!(ordering(3-uapi),Ok((uapi as u8,expected)));
 }
 assert_eq!(ordering(4),Err(EINVAL));
 println!("{n} actual admission cases and LOW/MEDIUM/HIGH host mappings passed");
}
'''.replace('PREDICATE', predicate.replace('super::m3_profile::Profile', 'Profile')).replace('GATE', gate).replace('ORDERING', ordering)
with tempfile.TemporaryDirectory(prefix='queue-priority-') as d:
    p = Path(d) / 'gate.rs'
    p.write_text(unit)
    for enabled in [False, True]:
        subprocess.run(['rustc', '--edition=2021', *(['--cfg', 'CONFIG_DRM_ASAHI_M3_T8122'] if enabled else []), str(p), '-o', str(p.with_suffix(''))], check=True)
        # Without M3 compiled only the G17 backend is admitted.
        subprocess.run([str(p.with_suffix(''))], check=True)
print('M3 enabled/disabled gate compilation passed')

# A more urgent job must not reach the runtime before a job of another queue that it depends on
# has finished. This runs the production submission tail and insertion against a model of the
# one rule of sched_entity.c that decides how long a dependency is waited for.
sched = (root / 'drivers/gpu/drm/scheduler/sched_entity.c').read_text()
assert """	if (!fence->error && s_fence && s_fence->sched == sched &&
	    !test_bit(DRM_SCHED_FENCE_DONT_PIPELINE, &fence->flags)) {""" in sched, 'dependency rule changed'
wrapper = (root / 'rust/kernel/drm/sched.rs').read_text()
helper = wrapper.split('pub fn dont_pipeline(&mut self) {', 1)[1].split('\n    }', 1)[0]
assert ''.join(helper.split('unsafe {', 1)[1].split()).startswith(
    'bindings::set_bit(bindings::DRM_SCHED_FENCE_DONT_PIPELINE,&rawmut(*self.0.job.s_fence).finished.flags,)'), helper
tail = submit.split('let mut job=job.arm();', 1)[1].split('for mut sync in syncs', 1)[0]
runtime = (root / 'drivers/gpu/drm/asahi/m3/m3_runtime.rs').read_text()
insertion = runtime.split('let urgency=packet.urgency;', 1)[1].split('\n', 1)[1].split(
    'if inner.pending.len()>=policy::MAX_PACKETS', 1)[0]
policy = root / 'drivers/gpu/drm/asahi/m3/m3_batch_policy.rs'
order = r"""
#![allow(dead_code, unused_mut)]
#[path = "POLICY"] mod policy;
struct Fence {job:usize}
struct Packet {id:usize, urgency:u8}
struct Inner {pending:Vec<(Packet,usize)>}
fn submit(inner:&mut Inner, packet:Packet) {
 let urgency=packet.urgency;
 INSERTION
 inner.pending.insert(at,(packet,0));
}
struct Queued {id:usize, queue:usize, urgency:u8, dependency:Option<usize>, dont_pipeline:bool}
// drm_sched: one scheduler, one entity per queue.
#[derive(Default)]
struct Sched {jobs:Vec<Queued>, handed:Vec<bool>, finished:Vec<bool>}
struct Fences {job:usize}
impl Fences {fn finished(&mut self)->Fence {Fence{job:self.job}}}
struct Armed<'a> {sched:&'a mut Sched, queued:Queued}
impl Armed<'_> {
 fn fences(&mut self)->Fences {Fences{job:self.queued.id}}
 fn dont_pipeline(&mut self) {self.queued.dont_pipeline=true;}
 fn push(self) {
  self.sched.jobs.push(self.queued);self.sched.handed.push(false);self.sched.finished.push(false);
 }
}
impl Sched {
 fn push(&mut self, queue:usize, urgency:u8, dependency:Option<usize>)->usize {
  let id=self.jobs.len();
  let mut job=Armed{sched:self,queued:Queued{id,queue,urgency,dependency,dont_pipeline:false}};
  TAIL
  finished.job
 }
 fn ready(&self, id:usize)->bool {
  let job=&self.jobs[id];
  // Jobs of one entity are handed over in order.
  if (0..id).any(|i|self.jobs[i].queue==job.queue && !self.handed[i]) {return false;}
  let Some(on)=job.dependency else {return true;};
  let producer=&self.jobs[on];
  if producer.queue==job.queue {true}
  else if producer.dont_pipeline {self.finished[on]}
  else {self.handed[on]}
 }
 fn hand_over(&mut self, inner:&mut Inner) {
  loop {
   let Some(id)=(0..self.jobs.len()).find(|id|!self.handed[*id] && self.ready(*id)) else {return;};
   self.handed[id]=true;
   submit(inner,Packet{id,urgency:self.jobs[id].urgency});
  }
 }
 // Publishes the front packet and retires it, as with the GPU busy until each step.
 fn run(mut self)->Vec<usize> {
  let mut inner=Inner{pending:Vec::new()};let mut out=Vec::new();
  loop {
   self.hand_over(&mut inner);
   if inner.pending.is_empty() {break;}
   let (packet,_)=inner.pending.remove(0);
   self.finished[packet.id]=true;out.push(packet.id);
  }
  assert!(self.finished.iter().all(|f|*f),"a job was never handed over");
  out
 }
}
fn main() {
 const LOW:u8=0; const MEDIUM:u8=1; const HIGH:u8=2;
 let names=["LOW","MEDIUM","HIGH"];
 let mut n=0;let mut wrong=Vec::new();
 for producer in [LOW,MEDIUM,HIGH] { for consumer in [LOW,MEDIUM,HIGH] {
  let mut s=Sched::default();
  let a=s.push(0,producer,None);
  let b=s.push(1,consumer,Some(a));
  // The consumer's next job follows it, and unrelated work keeps its place.
  let c=s.push(1,consumer,None);
  let order=s.run();
  let at=|id|order.iter().position(|o|*o==id).unwrap();
  if !(at(a)<at(b) && at(b)<at(c)) {
   wrong.push(format!("{}->{}",names[producer as usize],names[consumer as usize]));
  }
  n+=1;
 }}
 assert!(wrong.is_empty(),"consumer published before its producer: {wrong:?}");
 // A chain through three queues.
 let mut s=Sched::default();
 let a=s.push(0,LOW,None);let b=s.push(1,MEDIUM,Some(a));s.push(2,HIGH,Some(b));
 assert_eq!(s.run(),[0,1,2]);
 // Independent urgent work still goes first.
 let mut s=Sched::default();
 s.push(0,LOW,None);s.push(1,MEDIUM,None);s.push(2,HIGH,None);
 assert_eq!(s.run(),[2,1,0]);
 // Jobs of one queue are still handed over without waiting for each other.
 let mut s=Sched::default();
 let a=s.push(0,MEDIUM,None);s.push(0,MEDIUM,Some(a));
 let mut inner=Inner{pending:Vec::new()};
 s.hand_over(&mut inner);
 assert_eq!(inner.pending.len(),2);
 println!("{n} producer/consumer priority pairs keep their order");
}
""".replace('POLICY', str(policy)).replace('INSERTION', insertion)


def run_order(code, expect):
    with tempfile.TemporaryDirectory(prefix='queue-order-') as d:
        p = Path(d) / 'order.rs'
        p.write_text(order.replace('TAIL', code))
        subprocess.run(['rustc', '--edition=2021', str(p), '-o', str(p.with_suffix(''))], check=True)
        r = subprocess.run([str(p.with_suffix(''))], capture_output=True, text=True)
        if expect is None:
            print(r.stdout + r.stderr, end='')
            r.check_returncode()
        else:
            assert r.returncode and expect in r.stderr, r.stderr


run_order(tail, None)
# Without the flag the consumer passes its producer, so the test can fail.
assert 'job.dont_pipeline();' in tail, 'the finished fence is not marked before the push'
run_order(tail.replace('job.dont_pipeline();', ''),
          'consumer published before its producer: ["LOW->MEDIUM", "LOW->HIGH", "MEDIUM->HIGH"]')
print('order check fails without the flag, as it must')
