# SPDX-License-Identifier: MIT
"""Compile production identity readers against in-memory, device-free seams."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3] / 'drivers/soc/apple'


def body(source, signature):
    start = source.index(signature)
    at = source.index('{', start)
    depth, end = 1, at + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


COMMON = r'''
#![allow(dead_code, unused_variables, unused_imports, unused_macros, non_upper_case_globals)]
use std::cell::{Cell, RefCell};
use std::ops::{Deref,DerefMut};
use std::ffi::CStr;
type Result<T> = std::result::Result<T,i32>;
const ENOENT:i32=2; const EIO:i32=5; const EINVAL:i32=22;
const ENOTSYNC:i32=52; const EEXIST:i32=17; const GFP_KERNEL:u32=0;
#[derive(Clone)] struct KVec<T>(Vec<T>);
impl<T> KVec<T> {
 fn new()->Self {Self(Vec::new())}
 fn with_capacity(n:usize,_:u32)->Result<Self> {Ok(Self(Vec::with_capacity(n)))}
 fn push(&mut self,v:T,_:u32)->Result<()> {self.0.push(v);Ok(())}
}
impl<T:Clone> KVec<T> {
 fn resize(&mut self,n:usize,v:T,_:u32)->Result<()> {self.0.resize(n,v);Ok(())}
 fn extend_from_slice(&mut self,v:&[T],_:u32)->Result<()> {self.0.extend_from_slice(v);Ok(())}
}
impl<T> Deref for KVec<T> {type Target=Vec<T>; fn deref(&self)->&Vec<T>{&self.0}}
impl<T> DerefMut for KVec<T> {fn deref_mut(&mut self)->&mut Vec<T>{&mut self.0}}
struct Secret(KVec<u8>);
impl Deref for Secret {type Target=[u8];fn deref(&self)->&[u8]{&self.0.0}}
macro_rules! dev_err {($($x:tt)*)=>{()};}
macro_rules! dev_info_refusal {($($x:tt)*)=>{()};}
macro_rules! dev_err_ratelimited {($($x:tt)*)=>{()};}
macro_rules! dev_info_ratelimited {($($x:tt)*)=>{()};}
macro_rules! dev_dbg {($($x:tt)*)=>{()};}
macro_rules! dev_warn {($($x:tt)*)=>{()};}
macro_rules! dev_warn_ratelimited {($($x:tt)*)=>{()};}
'''

REFKEY = r'''
use std::sync::atomic::{AtomicBool, Ordering::Relaxed};
thread_local! {static OPEN_ERROR:Cell<i32>=const{Cell::new(0)};}
mod sks {pub type KeyBagHandle=u32;}
mod module_parameters {
 pub struct Param; pub static refkey_v2:Param=Param;
 impl Param {pub fn value(&self)->u8{0}}
}
mod shim {
 use super::*;
 pub struct StoreFile;
 impl StoreFile {
  pub fn open_readonly(_: &CStr)->Result<Self>{OPEN_ERROR.with(|e|if e.get()==0{Ok(Self)}else{Err(e.get())})}
  pub fn open(_: &CStr)->Result<Self>{panic!("fixture never permits persistence")}
  pub fn size(&self)->Result<u64>{Ok(1)}
  pub fn read_exact(&self,_:u64,_:&mut[u8])->Result<()>{Ok(())}
  pub fn write_all(&self,_:u64,_:&[u8])->Result<()>{panic!("write")}
  pub fn sync(&self)->Result<()>{panic!("sync")}
 }
}
struct Cache;
impl Cache {fn lock(&self)->Option<()>{None}}
struct SepData {machine_refkey:Cache,creates:Cell<usize>,keystore_only:AtomicBool}
impl SepData {
 fn sks_create_refkey(&self,_:u32,_:&[u8],_:Option<&[u8]>)->Option<KVec<u8>>{self.creates.set(self.creates.get()+1);None}
 fn cache_machine_refkey(&self,_:KVec<u8>)->bool{true}
 METHOD
}
fn main(){
 for error in [0,ENOENT,EIO,13,12,30,40] {
  OPEN_ERROR.with(|e|e.set(error));
  let s=SepData{machine_refkey:Cache,creates:Cell::new(0),keystore_only:AtomicBool::new(false)};
  s.sks_machine_refkey(0,&[]);
  assert_eq!(s.creates.get(),usize::from(error==ENOENT),"only absence permits ref-key creation");
  let s=SepData{machine_refkey:Cache,creates:Cell::new(0),keystore_only:AtomicBool::new(true)};
  s.sks_machine_refkey(0,&[]);
  assert_eq!(s.creates.get(),0,"the key-store-only initrd never creates a ref-key");
 }
 println!("refkey cases passed");
}
'''

INDEX = r'''
const UUID_LEN:usize=16; const LABEL_LEN:usize=128;const MAX_IDENTITIES:usize=32;
const INDEX_FORMAT:u32=2;
#[derive(Clone)] struct Identity{uuid:[u8;UUID_LEN],label:[u8;LABEL_LEN]}
impl Identity {const ZERO:Self=Self{uuid:[0;UUID_LEN],label:[0;LABEL_LEN]};}
struct Store(Option<Vec<u8>>);
impl Store {fn read(&mut self,_:&())->Result<Option<KVec<u8>>>{Ok(self.0.clone().map(KVec))}}
fn identity_key(){}
struct IdentityIndex{entries:KVec<Identity>}
impl IdentityIndex{
 fn new()->Self{Self{entries:KVec::new()}}
 METHOD
}
fn image(count:u32,n:usize)->Vec<u8>{
 let mut v=Vec::from(INDEX_FORMAT.to_le_bytes());v.extend(count.to_le_bytes());
 v.resize(8+n*(UUID_LEN+LABEL_LEN),0);v
}
fn main(){
 assert!(IdentityIndex::load(&mut Store(None)).unwrap().entries.is_empty());
 for n in [0,1,MAX_IDENTITIES]{assert_eq!(IdentityIndex::load(&mut Store(Some(image(n as u32,n)))).unwrap().entries.len(),n);}
 for len in 0..8 {assert!(IdentityIndex::load(&mut Store(Some(vec![0;len]))).is_err(),"short index admitted");}
 let valid=image(1,1);
 for len in 8..valid.len(){assert!(IdentityIndex::load(&mut Store(Some(valid[..len].to_vec()))).is_err(),"truncated index admitted");}
 for v in [image(2,1),image((MAX_IDENTITIES+1) as u32,MAX_IDENTITIES+1)] {
  assert!(IdentityIndex::load(&mut Store(Some(v))).is_err(),"count mismatch admitted");
 }
 let mut trailing=image(0,0);trailing.push(0);
 assert!(IdentityIndex::load(&mut Store(Some(trailing))).is_err(),"trailing index bytes admitted");
 println!("index cases passed");
}
'''

KEYBAG = r'''
const MAGIC:[u8;16]=*b"APPLE-SEP-KBAG01";
const VERSION:u32=2;const STATE_REFUSED:u32=2;const UUID_LEN:usize=16;
const OFF_VERSION:usize=16;const OFF_STATE:usize=20;const OFF_LEN:usize=24;
const OFF_CRC:usize=28;const OFF_KEY_STORE:usize=30;const OFF_UUID:usize=32;const OFF_SECRET_LEN:usize=48;
const HEADER:usize=52;const MAX_WRAPPED:usize=65536;
#[derive(Clone,Copy)] enum Slot{Identity}
impl Slot{fn path(self)->&'static CStr{c"unused"}}
enum UuidProvenance{Generated,Readback}
impl UuidProvenance{fn from_state(n:u32)->Option<Self>{match n{1=>Some(Self::Generated),3=>Some(Self::Readback),_=>None}}}
struct NoStoredKeyBag{slot:Slot}
struct StoredKeyBag{wrapped:KVec<u8>,uuid:[u8;16],secret:Secret,provenance:UuidProvenance,key_store_variant:Option<u32>,on_initramfs:bool}
enum State{Present(StoredKeyBag),Absent(NoStoredKeyBag)}
thread_local!{static IMAGE:RefCell<Vec<u8>>=const{RefCell::new(Vec::new())};}
struct RecordLock;struct RecordGuard;static RECORD_LOCK:RecordLock=RecordLock;
impl RecordLock{fn lock(&self)->RecordGuard{RecordGuard}}
mod shim{
 use super::*;pub struct StoreFile;
 impl StoreFile{
  pub fn open_readonly(_: &CStr)->Result<Self>{Ok(Self)}
  pub fn on_initramfs(&self)->bool{false}
  pub fn size(&self)->Result<u64>{Ok(IMAGE.with(|v|v.borrow().len() as u64))}
  pub fn read_exact(&self,at:u64,out:&mut[u8])->Result<()>{
   IMAGE.with(|v|{let v=v.borrow();let Some(s)=v.get(at as usize..at as usize+out.len())else{return Err(EIO)};out.copy_from_slice(s);Ok(())})
  }
 }
}
@@CRC@@
CHECKSUM
DECODE
METHOD
fn refused()->Vec<u8>{
 let mut v=vec![0;HEADER];v[..16].copy_from_slice(&MAGIC);
 v[OFF_VERSION..OFF_VERSION+4].copy_from_slice(&VERSION.to_le_bytes());
 v[OFF_STATE..OFF_STATE+4].copy_from_slice(&STATE_REFUSED.to_le_bytes());
 let crc=crc16_ccitt_false(&checksum_input(STATE_REFUSED,&[],&[0;16],&[]).unwrap());
 v[OFF_CRC..OFF_CRC+2].copy_from_slice(&crc.to_le_bytes());v
}
fn main(){
 let good=refused();IMAGE.with(|v|*v.borrow_mut()=good.clone());
 assert!(matches!(read(Slot::Identity),Ok(State::Absent(_))));
 for at in OFF_LEN..HEADER {
  let mut bad=good.clone();bad[at]^=1;IMAGE.with(|v|*v.borrow_mut()=bad);
  assert!(read(Slot::Identity).is_err(),"noncanonical refusal admitted at {}",at);
 }
 let mut long=good;long.push(0);IMAGE.with(|v|*v.borrow_mut()=long);
 assert!(read(Slot::Identity).is_err(),"trailing refusal data admitted");
 let wrapped=[1,2,3];let secret=[4,5];let uuid=[6;16];
 let mut committed=refused();committed[OFF_STATE..OFF_STATE+4].copy_from_slice(&3u32.to_le_bytes());
 committed[OFF_LEN..OFF_LEN+4].copy_from_slice(&3u32.to_le_bytes());
 committed[OFF_SECRET_LEN..OFF_SECRET_LEN+4].copy_from_slice(&2u32.to_le_bytes());
 committed[OFF_UUID..OFF_UUID+16].copy_from_slice(&uuid);
 let crc=crc16_ccitt_false(&checksum_input(3,&wrapped,&uuid,&secret).unwrap());
 committed[OFF_CRC..OFF_CRC+2].copy_from_slice(&crc.to_le_bytes());
 committed.extend(wrapped);committed.extend(secret);IMAGE.with(|v|*v.borrow_mut()=committed.clone());
 assert!(matches!(read(Slot::Identity),Ok(State::Present(ref b)) if b.key_store_variant.is_none()),"valid committed bag refused");
 // The key-store field is outside the CRC: recorded, it loads and names its store.
 for (field,expect) in [([2u8,!2u8],Some(2)),([5,!5],Some(5))] {
  let mut v=committed.clone();v[OFF_KEY_STORE..OFF_KEY_STORE+2].copy_from_slice(&field);IMAGE.with(|i|*i.borrow_mut()=v);
  assert!(matches!(read(Slot::Identity),Ok(State::Present(ref b)) if b.key_store_variant==expect),"recorded key store not read");
 }
 for field in [[5u8,0u8],[0,0xff],[5,!4]] {
  let mut v=committed.clone();v[OFF_KEY_STORE..OFF_KEY_STORE+2].copy_from_slice(&field);IMAGE.with(|i|*i.borrow_mut()=v);
  assert!(read(Slot::Identity).is_err(),"damaged key-store field admitted");
 }
 println!("keybag cases passed");
}
'''

CATACOMB = r'''
const MAGIC:[u8;8]=*b"SEPCTMB1";const HEADER:usize=16;const MAX_CATACOMB:usize=1<<20;
struct CString(std::ffi::CString);
impl CString{fn try_from_fmt(s:String)->Result<Self>{Ok(Self(std::ffi::CString::new(s).unwrap()))}}
impl Deref for CString{type Target=CStr;fn deref(&self)->&CStr{&self.0}}
macro_rules! fmt {($($x:tt)*)=>{format!($($x)*)};}
const PRIVATE_TYPE_CATACOMB_MASTER:u8=1;const PRIVATE_TYPE_CATACOMB_OWNER:u8=2;const PRIVATE_TYPE_CATACOMB_USER:u8=3;
thread_local!{static OPEN:Cell<i32>=const{Cell::new(0)};static IMAGE:RefCell<Vec<u8>>=const{RefCell::new(Vec::new())};}
mod shim{
 use super::*;pub struct StoreFile;
 impl StoreFile{
  pub fn open_readonly(_: &CStr)->Result<Self>{OPEN.with(|e|if e.get()==0{Ok(Self)}else{Err(e.get())})}
  pub fn size(&self)->Result<u64>{Ok(IMAGE.with(|v|v.borrow().len() as u64))}
  pub fn read_exact(&self,at:u64,out:&mut[u8])->Result<()>{
   IMAGE.with(|v|{let v=v.borrow();let Some(s)=v.get(at as usize..at as usize+out.len())else{return Err(EIO)};out.copy_from_slice(s);Ok(())})
  }
 }
}
@@CRC@@
PATH
METHOD
fn image(blob:&[u8])->Vec<u8>{
 let mut v=Vec::from(MAGIC);v.extend((blob.len() as u32).to_le_bytes());
 v.extend(crc16_ccitt_false(blob).to_le_bytes());v.extend([0,0]);v.extend(blob);v
}
fn main(){
 let k=PRIVATE_TYPE_CATACOMB_MASTER;
 OPEN.with(|e|e.set(ENOENT));assert!(matches!(read(k),Ok(None)),"missing file must be absence");
 for err in [EIO,13,12,30,40]{OPEN.with(|e|e.set(err));assert!(read(k).is_err(),"open error read as absence");}
 OPEN.with(|e|e.set(0));
 let good=image(&[1,2,3]);IMAGE.with(|v|*v.borrow_mut()=good.clone());
 assert_eq!(read(k).unwrap().unwrap().0,vec![1,2,3]);
 for len in 0..good.len(){IMAGE.with(|v|*v.borrow_mut()=good[..len].to_vec());assert!(read(k).is_err(),"truncated file read as absence or data");}
 let mut bad=good.clone();bad[HEADER]^=1;IMAGE.with(|v|*v.borrow_mut()=bad);assert!(read(k).is_err(),"bad checksum admitted");
 let mut bad=good;bad[0]^=1;IMAGE.with(|v|*v.borrow_mut()=bad);assert!(read(k).is_err(),"bad magic admitted");
 println!("catacomb cases passed");
}
'''


CALLERS = r'''
use std::sync::atomic::{AtomicBool, Ordering::Relaxed};
macro_rules! dev_info {($($x:tt)*)=>{()};}
const PRIVATE_TYPE_CATACOMB_MASTER:u8=0xF2;const PRIVATE_TYPE_CATACOMB_OWNER:u8=0xF3;const PRIVATE_TYPE_CATACOMB_USER:u8=0xF4;
const SBIO_PROBE_USER_ID:i32=1;
#[derive(Debug,PartialEq)] enum RestoreOutcome{Restored,AlreadyActive,NoStoredFile,Failed,EmptyTolerated,LoadedEmpty}
mod userbag{pub const USER_BAG_BASE:u32=0x0100_0000;}
enum LoadAnswer{StatusZero,ColdTransition,AlreadyActive}
// 0 = valid file, ENOENT = missing, anything else = read error.
thread_local!{
 static FILE:RefCell<[i32;3]>=const{RefCell::new([0;3])};
 static HOST:Cell<i32>=const{Cell::new(-1)};
 static ASKED_ENCLAVE:Cell<bool>=const{Cell::new(false)};
 static TRANSFERRED:Cell<bool>=const{Cell::new(false)};
}
mod catacomb{
 use super::*;
 pub enum Slot{Kind(u8),BagUser(u32)}
 impl From<u8> for Slot{fn from(kind:u8)->Self{Slot::Kind(kind)}}
 pub fn is_kind(_:u8)->bool{true}
 pub fn read(slot:impl Into<Slot>)->Result<Option<KVec<u8>>>{
  let Slot::Kind(kind)=slot.into() else {return Ok(None)};
  match FILE.with(|f|f.borrow()[(kind-PRIVATE_TYPE_CATACOMB_MASTER) as usize]){
   0=>Ok(Some(KVec(vec![1,0,0,0]))),ENOENT=>Ok(None),e=>Err(e)}
 }
 @@IS_SAVED@@
 @@IS_ABSENT@@
}
mod store{pub struct Key;impl Key{pub fn root(_:u8)->Self{Key}}}
struct Store;
impl Store{fn read(&self,_:&store::Key)->Result<Option<KVec<u8>>>{match HOST.with(|h|h.get()){0=>Ok(Some(KVec(vec![1,0,0,0]))),ENOENT=>Ok(None),e=>Err(e)}}}
mod module_parameters{pub struct Param;pub static probe_owner_export:Param=Param;impl Param{pub fn value(&self)->u8{1}}}
mod sbio{
 pub enum ComponentAction{AlreadyActive,Unsupported,Load}
 pub fn component_action(_:u32)->ComponentAction{ComponentAction::Load}
 pub const SBIO_SAVED_USER_ID_AT:usize=0;pub const SBIO_STATUS_COLD_TRANSITION:u32=0x8002;pub const SBIO_STATUS_ALREADY_ACTIVE:u32=0x101;
 pub const COMPONENT_STATE_ACTIVE:u32=1;
 pub struct SbioLoadCatacomb;
 impl SbioLoadCatacomb{pub fn new(_:&[u8])->Option<Self>{Some(Self)}pub fn opcode(&self)->u8{0}pub fn name(&self)->u8{0}pub fn payload(&self)->&[u8]{&[]}}
 pub struct NoExistingCatacomb;impl NoExistingCatacomb{pub fn from_zero_identities(_:usize)->Option<Self>{None}}
 pub enum ContextScope{SYSTEM}pub fn sbio_select_context(_:ContextScope,_:&NoExistingCatacomb){}
 pub struct ComponentStates;impl ComponentStates{pub fn new(_:&[u8])->Self{Self}pub fn state_for(&self,_:i32)->Option<u32>{None}}
 pub struct CatacombUser;impl CatacombUser{pub const MASTER:Self=Self;pub const OWNER:Self=Self;pub fn value(&self)->i32{0}}
}
struct Status;impl Status{fn is_ok(&self)->bool{true}fn answered(&self)->Option<u32>{None}}
impl std::fmt::Display for Status{fn fmt(&self,f:&mut std::fmt::Formatter<'_>)->std::fmt::Result{Ok(())}}
struct Done{status:Status}
struct Sbio{dev:(),templates_restored:AtomicBool,stored_set_refused:AtomicBool}
impl Sbio{
 fn with_host_store<R>(&self,f:impl FnOnce(&Store)->R)->Option<R>{if HOST.with(|h|h.get())<0{None}else{Some(f(&Store))}}
 fn sbio_transfer_raw(&self,_:u8,_:u8,_:&[u8])->Result<Done>{TRANSFERRED.with(|t|t.set(true));Ok(Done{status:Status})}
 fn confirm_active(&self,_:i32,_:&CStr,_:LoadAnswer)->RestoreOutcome{RestoreOutcome::Restored}
 fn log_identity_count(&self,_:&CStr)->Option<usize>{Some(1)}
 fn enclave_identities_for(&self,_:i32)->Option<Vec<u8>>{ASKED_ENCLAVE.with(|a|a.set(true));None}
 fn sbio_expect_ok(&self,_:&())->Option<()>{None}
 fn read_component_states(&self)->Option<Vec<u8>>{None}
 fn save_catacomb(&self,_:sbio::CatacombUser,_:u8,_:&CStr)->bool{false}
 @@RESTORE@@
 @@READ_STORED@@
 @@PROBE@@
}
@@BAG_COLD@@
fn set(files:[i32;3],host:i32){FILE.with(|f|*f.borrow_mut()=files);HOST.with(|h|h.set(host));ASKED_ENCLAVE.with(|a|a.set(false));TRANSFERRED.with(|t|t.set(false));}
fn main(){
 let s=Sbio{dev:(),templates_restored:AtomicBool::new(false),stored_set_refused:AtomicBool::new(false)};
 let user=PRIVATE_TYPE_CATACOMB_USER;
 set([0,0,EIO],-1);
 assert_eq!(s.restore_catacomb(Some(0),1,user,c"user"),RestoreOutcome::Failed,"unreadable catacomb restored as missing");
 assert!(!TRANSFERRED.with(|t|t.get()),"unreadable catacomb sent to the enclave");
 set([0,0,ENOENT],0);
 assert_eq!(s.restore_catacomb(Some(0),1,user,c"user"),RestoreOutcome::Restored,"host-store copy not used");
 set([0,0,ENOENT],EIO);
 assert_eq!(s.restore_catacomb(Some(0),1,user,c"user"),RestoreOutcome::Failed,"unreadable host store restored as missing");
 set([0,0,ENOENT],-1);
 assert_eq!(s.restore_catacomb(Some(0),1,user,c"user"),RestoreOutcome::NoStoredFile,"genuine absence not reported");
 // Owner probe: positive control reaches the enclave; an unreadable owner file must not.
 set([0,ENOENT,0],-1);s.probe_owner_export();
 assert!(ASKED_ENCLAVE.with(|a|a.get()),"owner probe never reached its enclave check");
 for e in [EIO,13]{set([0,e,0],-1);s.probe_owner_export();assert!(!ASKED_ENCLAVE.with(|a|a.get()),"unreadable owner catacomb treated as absent");}
 set([EIO,ENOENT,0],-1);s.probe_owner_export();
 assert!(!ASKED_ENCLAVE.with(|a|a.get()),"unreadable master catacomb treated as saved");
 println!("caller cases passed");
}
'''


KEYBAG_WRITE = r'''
CONSTS
const MAX_WRAPPED:usize=65536;
const EPERM:i32=1;
macro_rules! static_assert {($($x:tt)*)=>{};}
#[derive(Clone,Copy,PartialEq,Eq)] enum Slot{Identity}
impl Slot{fn path(self)->&'static CStr{c"unused"}}
#[derive(Clone,Copy,Debug,PartialEq,Eq)]
OUTCOME
#[derive(Clone,Copy,PartialEq,Eq,Debug)] enum UuidProvenance{AsGenerated,ReadBackFromBag}
PROVENANCE
struct NoStoredKeyBag{slot:Slot}
struct StoredKeyBag{wrapped:KVec<u8>,uuid:[u8;16],secret:Secret,provenance:UuidProvenance,key_store_variant:Option<u32>,on_initramfs:bool}
STORED
enum State{Present(StoredKeyBag),Absent(NoStoredKeyBag)}
struct SnapshotIdentity;
impl SnapshotIdentity{fn accepts(&self,_:&[u8;16],_:UuidProvenance,_:&[u8;16])->bool{true}}
thread_local!{static IMAGE:RefCell<Vec<u8>>=const{RefCell::new(Vec::new())};static OPEN_ERR:Cell<i32>=const{Cell::new(0)};
 static HELD:Cell<bool>=const{Cell::new(false)};static OPENS:Cell<u32>=const{Cell::new(0)};
 static ON_INITRAMFS:Cell<bool>=const{Cell::new(false)};}
// RECORD_LOCK: every read and write of the record must happen while it is held.
struct RecordLock;struct RecordGuard;
static RECORD_LOCK:RecordLock=RecordLock;
impl RecordLock{fn lock(&self)->RecordGuard{assert!(!HELD.with(|h|h.replace(true)),"record lock taken twice");RecordGuard}}
impl Drop for RecordGuard{fn drop(&mut self){HELD.with(|h|h.set(false));}}
fn held()->bool{HELD.with(|h|h.get())}
mod shim{
 use super::*;pub struct StoreFile;
 impl StoreFile{
  pub fn open_readonly(_: &CStr)->Result<Self>{
   assert!(held(),"the record was read without the record lock");
   OPENS.with(|o|o.set(o.get()+1));
   if IMAGE.with(|v|v.borrow().is_empty()){Err(ENOENT)}else{Ok(Self)}
  }
  pub fn open_trunc(_: &CStr)->Result<Self>{assert!(held(),"a rewrite without the record lock");IMAGE.with(|v|v.borrow_mut().clear());Ok(Self)}
  pub fn open_rw_existing(_: &CStr)->Result<Self>{
   assert!(held(),"an in-place write without the record lock");
   match OPEN_ERR.with(|e|e.get()){0=>Self::open_readonly(c""),e=>Err(e)}
  }
  pub fn on_initramfs(&self)->bool{ON_INITRAMFS.with(|o|o.get())}
  pub fn size(&self)->Result<u64>{Ok(IMAGE.with(|v|v.borrow().len() as u64))}
  pub fn read_exact(&self,at:u64,out:&mut[u8])->Result<()>{
   IMAGE.with(|v|{let v=v.borrow();let Some(s)=v.get(at as usize..at as usize+out.len())else{return Err(EIO)};out.copy_from_slice(s);Ok(())})
  }
  pub fn write_all(&self,at:u64,buf:&[u8])->Result<()>{
   IMAGE.with(|v|{let mut v=v.borrow_mut();let end=at as usize+buf.len();if v.len()<end{v.resize(end,0);}v[at as usize..end].copy_from_slice(buf);Ok(())})
  }
  pub fn sync(&self)->Result<()>{Ok(())}
 }
}
@@CRC@@
FUNCTIONS
fn image()->Vec<u8>{IMAGE.with(|v|v.borrow().clone())}
fn set(v:&[u8]){IMAGE.with(|i|*i.borrow_mut()=v.to_vec());}
fn committed(variant:Option<u32>)->Vec<u8>{
 let wrapped=[1u8,2,3];let secret=[4u8,5];let uuid=[6u8;16];
 let mut v=header(STATE_COMMITTED_BAG_UUID,&wrapped,&uuid,&secret,variant).unwrap().to_vec();
 v.extend(wrapped);v.extend(secret);v
}
fn loaded()->StoredKeyBag{match read(Slot::Identity){Ok(State::Present(b))=>b,_=>panic!("seeded bag did not read")}}
fn opens()->u32{OPENS.with(|o|o.replace(0))}
fn main(){
 // An earlier driver's record gains the field in place, and only the field.
 let before=committed(None);set(&before);
 let bag=loaded();assert!(bag.key_store_variant.is_none());opens();
 assert_eq!(record_key_store(Slot::Identity,&bag,2),Ok(RecordOutcome::Recorded));
 // The check and the write use one open file: nothing put in its place by
 // path between them is written to unchecked.
 assert_eq!(opens(),1,"the record was opened again between the check and the write");
 let after=image();assert_eq!(after.len(),before.len(),"record length changed");
 for (i,(a,b)) in before.iter().zip(after.iter()).enumerate(){
  if !(OFF_KEY_STORE..OFF_KEY_STORE+2).contains(&i){assert_eq!(a,b,"byte {} outside the field changed",i);}
 }
 assert_eq!(loaded().key_store_variant,Some(2),"recorded store not read back");
 // A recorded store is never overwritten.
 set(&committed(Some(5)));let bag=loaded();
 assert_eq!(record_key_store(Slot::Identity,&bag,2),Ok(RecordOutcome::AlreadyRecorded));
 assert_eq!(image(),committed(Some(5)),"a recorded store was rewritten");
 // A record that changed since the load is left alone.
 set(&committed(None));let mut bag=loaded();bag.wrapped.0[0]^=1;
 assert_eq!(record_key_store(Slot::Identity,&bag,2),Ok(RecordOutcome::Changed));
 assert_eq!(image(),committed(None),"a changed record was written");
 set(&committed(None));let mut bag=loaded();bag.uuid[0]^=1;
 assert_eq!(record_key_store(Slot::Identity,&bag,2),Ok(RecordOutcome::Changed));
 assert_eq!(image(),committed(None),"a record of another bag was written");
 // A record on another file system than the copy that loaded (the root's in
 // place of the initrd's, or back) is left alone too.
 set(&committed(None));ON_INITRAMFS.with(|o|o.set(true));let bag=loaded();ON_INITRAMFS.with(|o|o.set(false));
 assert_eq!(record_key_store(Slot::Identity,&bag,2),Ok(RecordOutcome::Changed));
 assert_eq!(image(),committed(None),"a record on another file system was written");
 // No record: nothing to write.
 set(&committed(None));let bag=loaded();set(&[]);
 assert_eq!(record_key_store(Slot::Identity,&bag,2),Ok(RecordOutcome::Absent));
 assert!(image().is_empty(),"a missing record was created");
 // A refused writable open is an error, never an outcome.
 set(&committed(None));let bag=loaded();OPEN_ERR.with(|e|e.set(EPERM));
 assert_eq!(record_key_store(Slot::Identity,&bag,2),Err(EPERM),"a refused open read as an outcome");
 OPEN_ERR.with(|e|e.set(0));
 assert_eq!(image(),committed(None),"a refused open still wrote");
 // replace_wrapped keeps the field, for every value.
 for variant in [None,Some(2),Some(5)]{
  set(&committed(variant));
  replace_wrapped(Slot::Identity,&[9,9,9,9],&[6;16],&SnapshotIdentity).unwrap();
  let bag=loaded();
  assert_eq!(bag.key_store_variant,variant,"replace_wrapped lost the key store");
  assert_eq!(&bag.wrapped[..],&[9,9,9,9]);
 }
 assert!(!held(),"the record lock was left held");
 println!("key-store writer cases passed");
}
'''

RECOVER = r'''
use std::sync::atomic::{AtomicBool, Ordering::Relaxed};
mod profile{
 pub struct KeybagCreate{pub variant:u32}
 pub struct PlatformProfile{pub name:&'static str,pub keybag_create:KeybagCreate}
 SPEAKS
}
mod keybag{
 pub const UUID_LEN:usize=16;
 pub struct StoredKeyBag(pub Option<u32>,pub bool);
 impl StoredKeyBag{pub fn key_store_variant(&self)->Option<u32>{self.0}pub fn read_from_initrd(&self)->bool{self.1}}
}
mod sks{pub type KeyBagHandle=u32;}
#[derive(Clone,Copy,PartialEq,Eq,Debug)]
FAILURE
static P13:profile::PlatformProfile=profile::PlatformProfile{name:"13.5",keybag_create:profile::KeybagCreate{variant:2}};
struct SepData{profile:&'static profile::PlatformProfile,dev:(),keystore_only:AtomicBool,load_ok:bool,loads:Cell<u32>,records:Cell<u32>}
impl SepData{
 fn sks_load_identity_keybag(&self,_:&keybag::StoredKeyBag)->core::result::Result<(u32,[u8;16]),RecoverFailure>{
  self.loads.set(self.loads.get()+1);if self.load_ok{Ok((1,[0;16]))}else{Err(RecoverFailure::Refused)}
 }
 fn record_identity_key_store(&self,_:&keybag::StoredKeyBag){self.records.set(self.records.get()+1);}
 METHOD
}
// keystore_only is the attach phase; from_initrd is where the bag was read.
fn run_from(stored:Option<u32>,keystore_only:bool,from_initrd:bool,load_ok:bool)->(core::result::Result<(u32,[u8;16]),RecoverFailure>,u32,u32){
 let s=SepData{profile:&P13,dev:(),keystore_only:AtomicBool::new(keystore_only),load_ok,loads:Cell::new(0),records:Cell::new(0)};
 let r=s.sks_recover_detailed(&keybag::StoredKeyBag(stored,from_initrd));(r,s.loads.get(),s.records.get())
}
fn run(stored:Option<u32>,in_initrd:bool,load_ok:bool)->(core::result::Result<(u32,[u8;16]),RecoverFailure>,u32,u32){run_from(stored,in_initrd,in_initrd,load_ok)}
fn main(){
 // The guard: another store's bag is never sent to the enclave.
 let (r,loads,records)=run(Some(5),false,true);
 assert!(matches!(r,Err(RecoverFailure::OtherKeyStore{..})),"another store's bag not refused");assert_eq!((loads,records),(0,0),"wrong store spoken to");
 // Its own store, recorded: loaded, not recorded again.
 let (r,loads,records)=run(Some(2),false,true);assert!(r.is_ok());assert_eq!((loads,records),(1,0));
 // Unrecorded: loaded, then recorded.
 let (r,loads,records)=run(None,false,true);assert!(r.is_ok());assert_eq!((loads,records),(1,1),"unrecorded bag not recorded");
 // Not in the key-store-only initrd, and not after a failed load.
 assert_eq!(run(None,true,true).2,0,"recorded in the initrd");
 // Where the bag was read decides, not the attach phase: the root's bag read
 // after switch_root but before attach finished is recorded, and an initrd
 // copy never is.
 assert_eq!(run_from(None,true,false,true).2,1,"the root's bag not recorded before attach finished");
 assert_eq!(run_from(None,false,true,true).2,0,"an initrd copy recorded");
 let (r,_,records)=run(None,false,false);assert!(r.is_err());assert_eq!(records,0,"recorded a bag that did not load");
 println!("recover cases passed");
}
'''

COMMIT = r'''
mod profile{
 pub struct KeybagCreate{pub variant:u32}
 pub struct PlatformProfile{pub keybag_create:KeybagCreate}
}
mod identity_create{use super::profile::PlatformProfile; RECORDED}
thread_local!{static WROTE:Cell<(u8,u32)>=const{Cell::new((0,0))};}
mod keybag{
 use super::*;
 pub const UUID_LEN:usize=16;
 #[derive(Clone,Copy)] pub enum Slot{Identity}
 pub fn write_bag_uuid(_:Slot,_:&[u8],_:&[u8;16],_:&[u8],k:u32)->Result<()>{WROTE.with(|w|w.set((b'b',k)));Ok(())}
 pub fn write_generated_uuid(_:Slot,_:&[u8],_:&[u8;16],_:&[u8],k:u32)->Result<()>{WROTE.with(|w|w.set((b'g',k)));Ok(())}
}
METHOD
fn main(){
 for variant in [2,5]{
  let p=profile::PlatformProfile{keybag_create:profile::KeybagCreate{variant}};
  commit_identity_keybag(&p,keybag::Slot::Identity,&[1],&[2;16],None,&[3]).unwrap();
  assert_eq!(WROTE.with(|w|w.get()),(b'g',variant),"kept bag not committed under the profile's store");
  commit_identity_keybag(&p,keybag::Slot::Identity,&[1],&[2;16],Some([4;16]),&[3]).unwrap();
  assert_eq!(WROTE.with(|w|w.get()),(b'b',variant),"host-stored bag not committed under the profile's store");
 }
 println!("commit cases passed");
}
'''


LOAD = r'''
mod profile{
 #[derive(Clone,Copy,PartialEq)] pub enum KeyStore{Sepos13{cpx_encryption_mode:u32},Variant5}
 pub struct PlatformProfile{pub key_store:KeyStore}
}
mod keybag{
 pub const UUID_LEN:usize=16;
 #[derive(Clone,Copy,PartialEq,Eq,Debug)] pub enum UuidProvenance{AsGenerated,ReadBackFromBag}
 pub struct StoredKeyBag{pub uuid:[u8;16],pub wrapped:Vec<u8>,pub provenance:UuidProvenance}
 impl StoredKeyBag{
  pub fn uuid(&self)->&[u8;16]{&self.uuid}
  pub fn wrapped(&self)->&[u8]{&self.wrapped}
  pub fn uuid_provenance(&self)->UuidProvenance{self.provenance}
 }
}
mod sks{
 use super::*;
 #[derive(Clone,Copy,PartialEq,Eq,Debug)] pub struct KeyBagHandle(pub i32);
 impl KeyBagHandle{pub fn from_load_reply(h:i32)->Self{Self(h)}}
 pub const SKS_LOAD_NAME:&CStr=c"LOAD_KEYBAG";
}
const SKS_LOAD_REPLY_LEN:usize=8;
const ENOSPC:i32=28; const ENOMEM:i32=12;
#[derive(Clone,Copy,PartialEq,Eq,Debug)]
FAILURE
struct Reply{status:i8,response_size:u16}
struct Out{reply:Reply,response:Vec<u8>,body:Option<Vec<u8>>}
struct Req{name:&'static CStr,msg:u64,img:Vec<u8>}
#[derive(Clone)] struct Script{build_ok:bool,build_errno:i32,answer:Option<(i8,Option<Vec<u8>>)>,uuid:Option<[u8;16]>}
struct SepData{profile:profile::PlatformProfile,dev:(),script:Script,uuid_reads:Cell<u32>,unloads:Cell<u32>}
impl SepData{
 fn sks_req_load_keybag(&self,_:&[u8])->Result<Req>{if self.script.build_ok{Ok(Req{name:c"LOAD_KEYBAG",msg:0,img:Vec::new()})}else{Err(self.script.build_errno)}}
 fn sks_exchange(&self,_:&CStr,_:u64,_:&Vec<u8>)->Option<Out>{
  self.script.answer.clone().map(|(status,body)|Out{reply:Reply{status,response_size:0},response:Vec::new(),body})
 }
 fn sks_report_response<'a>(&self,_:&CStr,out:&'a Out)->Option<&'a [u8]>{out.body.as_deref()}
 fn sks_read_uuid(&self,_:sks::KeyBagHandle)->Option<[u8;16]>{self.uuid_reads.set(self.uuid_reads.get()+1);self.script.uuid}
 fn sks_req_unload_keybag(&self,_:sks::KeyBagHandle){self.unloads.set(self.unloads.get()+1);}
 fn sks_send(&self,_:())->Option<()>{None}
 METHOD
}
fn body(status:i32,handle:i32)->Vec<u8>{let mut v=Vec::from(status.to_le_bytes());v.extend(handle.to_le_bytes());v}
fn run(ks:profile::KeyStore,prov:keybag::UuidProvenance,script:Script)->(core::result::Result<(sks::KeyBagHandle,[u8;16]),RecoverFailure>,u32,u32){
 let s=SepData{profile:profile::PlatformProfile{key_store:ks},dev:(),script,uuid_reads:Cell::new(0),unloads:Cell::new(0)};
 let stored=keybag::StoredKeyBag{uuid:[7;16],wrapped:vec![1,2,3],provenance:prov};
 let r=s.sks_load_identity_keybag(&stored);(r,s.uuid_reads.get(),s.unloads.get())
}
fn main(){
 use keybag::UuidProvenance::{AsGenerated,ReadBackFromBag};
 let v5=profile::KeyStore::Variant5;let s13=profile::KeyStore::Sepos13{cpx_encryption_mode:2};
 let ok=Script{build_ok:true,build_errno:ENOSPC,answer:Some((0,Some(body(0,4)))),uuid:Some([7;16])};
 let err=|sc:Script|run(v5,ReadBackFromBag,sc).0.err();
 // A record too large or malformed to send is a bad record; an
 // allocation failure while building says nothing about the bag.
 assert_eq!(err(Script{build_ok:false,build_errno:ENOSPC,..ok.clone()}),Some(RecoverFailure::BadRecord),"oversized record");
 assert_eq!(err(Script{build_ok:false,build_errno:EINVAL,..ok.clone()}),Some(RecoverFailure::BadRecord),"malformed record");
 assert_eq!(err(Script{build_ok:false,build_errno:ENOMEM,..ok.clone()}),Some(RecoverFailure::Inconclusive),"out of memory read as a bad record");
 // Nothing usable back: inconclusive.
 assert_eq!(err(Script{answer:None,..ok.clone()}),Some(RecoverFailure::Inconclusive),"no reply");
 assert_eq!(err(Script{answer:Some((0,None)),..ok.clone()}),Some(RecoverFailure::Inconclusive),"status 0 without a body");
 assert_eq!(err(Script{answer:Some((0,Some(vec![0;12]))),..ok.clone()}),Some(RecoverFailure::Inconclusive),"wrong body length");
 // A refusal status stands with or without a body.
 assert_eq!(err(Script{answer:Some((-1,None)),..ok.clone()}),Some(RecoverFailure::Refused),"refusal without a body read as silence");
 assert_eq!(err(Script{answer:Some((-1,Some(body(0,4)))),..ok.clone()}),Some(RecoverFailure::Refused),"refusal with a body");
 assert_eq!(err(Script{answer:Some((0,Some(body(-2,4)))),..ok.clone()}),Some(RecoverFailure::Refused),"inner refusal");
 assert_eq!(err(Script{answer:Some((0,Some(body(0,-1)))),..ok.clone()}),Some(RecoverFailure::Refused),"negative handle");
 // A 13.5 identity loads by its generated UUID, which is not read back.
 let (r,reads,unloads)=run(s13,AsGenerated,Script{uuid:None,..ok.clone()});
 assert_eq!(r.map(|(h,u)|(h.0,u)),Ok((4,[7;16])));assert_eq!((reads,unloads),(0,0));
 // Read back: an unreadable UUID knows nothing, a different one is a refusal; both unload.
 let (r,reads,unloads)=run(v5,ReadBackFromBag,Script{uuid:None,..ok.clone()});
 assert_eq!(r.err(),Some(RecoverFailure::Inconclusive),"unreadable UUID");assert_eq!((reads,unloads),(1,1),"unreadable UUID not unloaded");
 let (r,_,unloads)=run(v5,ReadBackFromBag,Script{uuid:Some([8;16]),..ok.clone()});
 assert_eq!(r.err(),Some(RecoverFailure::Refused),"different bag");assert_eq!(unloads,1,"different bag not unloaded");
 let (r,_,unloads)=run(v5,ReadBackFromBag,ok.clone());assert!(r.is_ok());assert_eq!(unloads,0);
 println!("load cases passed");
}
'''

ENDPOINT = r'''
use std::sync::atomic::{AtomicBool,AtomicU32,Ordering::{Relaxed,Release}};
mod profile{
 #[derive(Clone,Copy,PartialEq)] pub enum KeyStore{Sepos13{cpx_encryption_mode:u32},Variant5}
 pub struct PlatformProfile{pub key_store:KeyStore}
}
mod image{OPSTATUS}
#[derive(Clone,Copy,PartialEq,Eq,Debug)]
FAILURE
struct Reply{status:i8}
struct Out{reply:Reply,response:Vec<u8>,body:Option<Vec<u8>>}
struct SepData{profile:profile::PlatformProfile,dev:(),answers:RefCell<Vec<Option<(i8,Option<Vec<u8>>)>>>,sent:Cell<u32>,
 sks_initialized:AtomicBool,sks_header_version:AtomicU32}
impl SepData{
 fn sks_req_get_capabilities(&self)->u8{0}
 fn sks_req_set_env(&self,_:u32)->u8{1}
 fn sks_send(&self,_:u8)->Option<Out>{
  self.sent.set(self.sent.get()+1);
  let next=self.answers.borrow_mut().remove(0);
  next.map(|(status,body)|Out{reply:Reply{status},response:Vec::new(),body})
 }
 fn sks_report_response<'a>(&self,_:&CStr,out:&'a Out)->Option<&'a [u8]>{out.body.as_deref()}
 METHOD
}
fn cap(word:u64)->Vec<u8>{let mut v=vec![0u8;4];v.extend(word.to_le_bytes());v}
fn run(ks:profile::KeyStore,answers:Vec<Option<(i8,Option<Vec<u8>>)>>)->(core::result::Result<(),EndpointInitFailure>,u32,bool,u32){
 let s=SepData{profile:profile::PlatformProfile{key_store:ks},dev:(),answers:RefCell::new(answers),sent:Cell::new(0),
  sks_initialized:AtomicBool::new(false),sks_header_version:AtomicU32::new(1)};
 let r=s.sks_init_endpoint();(r,s.sent.get(),s.sks_initialized.load(Relaxed),s.sks_header_version.load(Relaxed))
}
fn main(){
 use EndpointInitFailure::{Inconclusive,Refused};
 let s13=profile::KeyStore::Sepos13{cpx_encryption_mode:2};
 // The variant-5 store has no init.
 assert_eq!(run(profile::KeyStore::Variant5,vec![]),(Ok(()),0,true,1));
 let err=|answers|run(s13,answers).0.err();
 let good_cap=Some((0i8,Some(cap(2))));
 // GET_CAPABILITIES.
 assert_eq!(err(vec![None]),Some(Inconclusive),"no reply");
 assert_eq!(err(vec![Some((-1,None))]),Some(Refused),"refusal without a body read as silence");
 assert_eq!(err(vec![Some((-1,Some(cap(2))))]),Some(Refused),"refusal with a body");
 assert_eq!(err(vec![Some((0,None))]),Some(Inconclusive),"status 0 without a body");
 assert_eq!(err(vec![Some((0,Some(vec![0;8])))]),Some(Inconclusive),"short capability body");
 assert_eq!(err(vec![Some((0,Some(cap(0))))]),Some(Refused),"capability word 0");
 // SET_ENV.
 assert_eq!(err(vec![good_cap.clone(),None]),Some(Inconclusive),"SET_ENV no reply");
 assert_eq!(err(vec![good_cap.clone(),Some((1,None))]),Some(Refused),"SET_ENV refusal without a body");
 assert_eq!(err(vec![good_cap.clone(),Some((0,None))]),Some(Inconclusive),"SET_ENV status 0 without a body");
 assert_eq!(err(vec![good_cap.clone(),Some((0,Some(vec![0;8])))]),Some(Inconclusive),"SET_ENV wrong length");
 assert_eq!(err(vec![good_cap.clone(),Some((0,Some(5i32.to_le_bytes().to_vec())))]),Some(Refused),"SET_ENV operation refusal");
 assert_eq!(run(s13,vec![good_cap.clone(),Some((0,Some(vec![0;4])))]),(Ok(()),2,true,2),"accepted init");
 assert!(!run(s13,vec![Some((0,Some(cap(0))))]).2,"initialised after a refusal");
 println!("endpoint cases passed");
}
'''


@unittest.skipUnless(shutil.which('rustc'), 'rustc required')
class Preservation(unittest.TestCase):
    def run_rust(self, text, should_pass=True):
        with tempfile.TemporaryDirectory(prefix='sep-identity-readers-') as tmp:
            p=Path(tmp);(p/'test.rs').write_text(COMMON+text)
            subprocess.run(['rustc','--edition=2021',str(p/'test.rs'),'-o',str(p/'test')],check=True)
            result=subprocess.run([str(p/'test')],capture_output=True,text=True)
            if should_pass:
                self.assertEqual(result.returncode,0,result.stderr)
            else:
                self.assertNotEqual(result.returncode,0)
                self.assertIn('panicked',result.stderr)

    def test_refkey_requires_genuine_absence(self):
        text=(ROOT/'refkey.rs').read_text()
        helpers='\n'.join((
            body(text,'    fn machine_refkey_path('),
            body(text,'    pub(crate) fn load_cached_machine_refkey('),
        ))
        method=body(text,'    pub(crate) fn sks_machine_refkey(')
        self.run_rust(REFKEY.replace('METHOD',helpers+'\n'+method))
        old=re.sub(r'        match self\.load_cached_machine_refkey\(\) \{.*?\n        \}',
                   '        if self.load_cached_machine_refkey().is_ok() { return; }',method,flags=re.S)
        self.assertNotEqual(old,method)
        self.run_rust(REFKEY.replace('METHOD',helpers+'\n'+old),should_pass=False)

    def test_index_requires_complete_record(self):
        method=body((ROOT/'bio.rs').read_text(),'    pub(crate) fn load(store:')
        self.run_rust(INDEX.replace('METHOD',method))
        old=method.replace('if raw.len() < 8 {\n            return Err(EINVAL);','if raw.len() < 8 {\n            return Ok(index);',1)
        self.assertNotEqual(old,method)
        self.run_rust(INDEX.replace('METHOD',old),should_pass=False)

    def test_refused_keybag_requires_canonical_writer_record(self):
        text=(ROOT/'keybag.rs').read_text()
        method='\n'.join(body(text,n) for n in ('pub(crate) fn read(slot:','fn read_locked(','fn read_from('))
        crc=body((ROOT/'store.rs').read_text(),'pub(crate) const fn crc16_ccitt_false(')
        checksum=body(text,'fn checksum_input(')
        decode=body(text,'fn decode_key_store(')
        make=lambda m:KEYBAG.replace('METHOD',m).replace('CHECKSUM',checksum).replace('DECODE',decode).replace('@@CRC@@',crc)
        self.run_rust(make(method))
        start=method.index('    if state == STATE_REFUSED {')
        stop=start+len(body(method[start:],'    if state == STATE_REFUSED {'))
        old=method[:start]+'    if state == STATE_REFUSED { return Ok(State::Absent(NoStoredKeyBag { slot })); }'+method[stop:]
        self.run_rust(make(old),should_pass=False)

    def test_catacomb_read_error_is_not_absence(self):
        text=(ROOT/'catacomb.rs').read_text()
        method=body(text,'pub(crate) fn read(slot: impl Into<Slot>)')
        path='\n'.join(body(text,item) for item in (
            'pub(crate) enum Slot {','impl From<u8> for Slot {','enum Path {',
            'impl core::ops::Deref for Path {','fn fixed_path(kind: u8)',
            'fn path_for(slot: impl Into<Slot>)')).replace('crate::','')
        crc=body((ROOT/'store.rs').read_text(),'pub(crate) const fn crc16_ccitt_false(')
        make=lambda m:CATACOMB.replace('METHOD',m).replace('PATH',path).replace('@@CRC@@',crc)
        self.run_rust(make(method))
        old=method.replace("Err(e) => return Err(e),","Err(e) => return Ok(None),",1)
        self.assertNotEqual(old,method)
        self.run_rust(make(old),should_pass=False)

    def test_callers_refuse_unreadable_catacombs(self):
        cat=(ROOT/'catacomb.rs').read_text();sb=(ROOT/'sbio.rs').read_text()
        parts={'IS_SAVED':body(cat,'pub(crate) fn is_saved('),'IS_ABSENT':body(cat,'pub(crate) fn is_absent('),
               'RESTORE':body(sb,'fn restore_catacomb('),'READ_STORED':body(sb,'    fn read_stored('),
               'PROBE':body(sb,'    fn probe_owner_export('),'BAG_COLD':body(sb,'fn bag_cold_load(')}
        def make(**over):
            text=CALLERS
            for key,value in {**parts,**over}.items():
                text=text.replace('@@'+key+'@@',value.replace('crate::',''))
            return text
        self.run_rust(make())
        restore=parts['RESTORE'].replace('Err(_) => return RestoreOutcome::Failed,','Err(_) => return RestoreOutcome::NoStoredFile,',1)
        absent=parts['IS_ABSENT'].replace('matches!(read(slot), Ok(None))','!matches!(read(slot), Ok(Some(_)))',1)
        for name,old in (('RESTORE',restore),('IS_ABSENT',absent)):
            self.assertNotEqual(old,parts[name])
            self.run_rust(make(**{name:old}),should_pass=False)

    def test_key_store_field_writers(self):
        text=(ROOT/'keybag.rs').read_text()
        consts='\n'.join(re.findall(r'^(?:pub\(crate\) )?const (?:MAGIC|VERSION|STATE_\w+|OFF_\w+|HEADER|UUID_LEN)\b.*;$',text,flags=re.M))
        crc=body((ROOT/'store.rs').read_text(),'pub(crate) const fn crc16_ccitt_false(')
        names=['fn checksum_input(','fn decode_key_store(','fn encode_key_store(','fn header(',
               'pub(crate) fn read(slot:','fn read_locked(','fn read_from(','fn write_with_header(','fn replaced_header(',
               'pub(crate) fn replace_wrapped(','pub(crate) fn record_key_store(']
        parts={n:body(text,n) for n in names}
        def make(**over):
            fns='\n'.join(over.get(n,parts[n]) for n in names).replace('crate::','')
            return (KEYBAG_WRITE.replace('CONSTS',consts)
                    .replace('PROVENANCE',body(text,'impl UuidProvenance {'))
                    .replace('STORED',body(text,'impl StoredKeyBag {'))
                    .replace('OUTCOME',body(text,'pub(crate) enum RecordOutcome {').replace('pub(crate) ',''))
                    .replace('FUNCTIONS',fns).replace('@@CRC@@',crc))
        self.run_rust(make())
        rec=parts['pub(crate) fn record_key_store(']
        rep=parts['fn replaced_header(']
        mutations={
            'pub(crate) fn record_key_store(':[
                re.sub(r'    if current\.key_store_variant\.is_some\(\) \{\n        return Ok\(RecordOutcome::AlreadyRecorded\);\n    \}\n','',rec),
                rec.replace('current.wrapped[..] != loaded.wrapped[..]','false',1),
                rec.replace('OFF_KEY_STORE as u64','OFF_CRC as u64',1),
                rec.replace('current.uuid != loaded.uuid\n        || ','',1)],
            'fn replaced_header(':[rep.replace('stored.key_store_variant(),','None,',1)],
        }
        mutations['pub(crate) fn record_key_store('] += [
            # The write reopens the record by path after the check.
            rec.replace('    file.write_all(OFF_KEY_STORE as u64, &field)?;',
                        '    shim::StoreFile::open_rw_existing(slot.path())?.write_all(OFF_KEY_STORE as u64, &field)?;',1),
            # A record on another file system counts as the same record.
            rec.replace('\n        || current.on_initramfs != loaded.on_initramfs','',1)]
        wrap=parts['pub(crate) fn replace_wrapped(']
        mutations['pub(crate) fn replace_wrapped(']=[
            # The check's read takes the lock again (a deadlock in the kernel).
            wrap.replace('read_locked(&held, slot)','read(slot)',1)]
        mutations['pub(crate) fn read(slot:']=[
            # A reader that does not take the lock.
            parts['pub(crate) fn read(slot:'].replace('    let held = RECORD_LOCK.lock();\n    read_locked(&held, slot)','    read_locked(&RecordGuard, slot)',1)]
        for name,olds in mutations.items():
            for old in olds:
                self.assertNotEqual(old,parts[name])
                self.run_rust(make(**{name:old}),should_pass=False)

    def test_recover_guards_the_key_store_and_records_it(self):
        sks=(ROOT/'sks.rs').read_text()
        speaks=body((ROOT/'profile.rs').read_text(),'pub(crate) fn speaks_key_store(').replace('pub(crate)','pub')
        failure=body(sks,'pub(crate) enum RecoverFailure {')
        method=body(sks,'    pub(crate) fn sks_recover_detailed(')
        make=lambda m:RECOVER.replace('SPEAKS',speaks).replace('FAILURE',failure).replace('METHOD',m.replace('crate::',''))
        self.run_rust(make(method))
        # Recording moved ahead of the load: a bag that did not load is recorded.
        m=re.search(r'(        let loaded = self\.sks_load_identity_keybag\(stored\)\?;\n)((?:        //[^\n]*\n)*)'
                    r'(        if stored\.key_store_variant\(\)\.is_none\(\)[^\n]*\{\n.*?\n        \}\n)',method,flags=re.S)
        self.assertIsNotNone(m,'record step not found after the load')
        early=method[:m.start()]+m.group(3)+m.group(1)+method[m.end():]
        for old in (method.replace('if !profile::speaks_key_store(','if profile::speaks_key_store(',1),
                    method.replace('stored.key_store_variant().is_none() && ','',1),
                    method.replace(' && !stored.read_from_initrd()','',1),
                    method.replace('!stored.read_from_initrd()','!self.keystore_only.load(Relaxed)',1),
                    early):
            self.assertNotEqual(old,method)
            self.run_rust(make(old),should_pass=False)

    def test_a_new_bag_records_the_profiles_key_store(self):
        sks=(ROOT/'sks.rs').read_text()
        recorded=body((ROOT/'identity_create.rs').read_text(),'pub(crate) fn recorded_key_store(').replace('pub(crate)','pub')
        method=body(sks,'fn commit_identity_keybag(')
        make=lambda m:COMMIT.replace('RECORDED',recorded).replace('METHOD',m.replace('crate::',''))
        self.run_rust(make(method))
        old=method.replace('crate::identity_create::recorded_key_store(profile)','5',1)
        self.assertNotEqual(old,method)
        self.run_rust(make(old),should_pass=False)
        # Provisioning commits through it, never through a writer of its own.
        provision=body(sks,'    pub(crate) fn sks_provision_identity_keybag(')
        self.assertIn('commit_identity_keybag(self.profile',provision)
        self.assertNotIn('keybag::write_',provision)

    def check_wiring(self,bringup,wrapper):
        # Endpoint-init advice comes from the probe's context, and only a
        # failed keybag reaches diag.
        at=bringup.index('if let Err(failure) = self.sks_init_endpoint()')
        init=bringup[at:]
        self.assertIn('endpoint_init_advice(&self.recover_context(None), failure)',init)
        self.assertRegex(init,r'if advice\.keybag_failed\(\) \{\s*diag::keybag\(diag::Keybag::Failed\);')
        # The ref-key wrapper: None on failure, advice from the real failure
        # and stored bag, diag only for a failed keybag, and present again
        # after a load that worked (never from the failure path).
        self.assertRegex(wrapper,r'\.ok\(\)\s*\}\s*$')
        self.assertIn('self.recover_advice(failure, stored)',wrapper)
        self.assertRegex(wrapper,r'if advice\.keybag_failed\(\) \{\s*crate::diag::keybag\(crate::diag::Keybag::Failed\);')
        self.assertRegex(wrapper,r'\.inspect\(\|_\| crate::diag::keybag\(crate::diag::Keybag::Present\)\)')
        self.assertEqual(wrapper.count('Keybag::Present'),1)
        self.assertNotIn('Keybag::Present',wrapper[wrapper.index('.inspect_err('):])

    def test_bringup_and_wrapper_wiring(self):
        bringup=body((ROOT/'sbio.rs').read_text(),'    pub(crate) fn run_keystore_bringup(')
        wrapper=body((ROOT/'sks.rs').read_text(),'    pub(crate) fn sks_recover(')
        self.check_wiring(bringup,wrapper)
        gate='if advice.keybag_failed() {'
        self.assertEqual(wrapper.count(gate),1)
        mutants=[
            (bringup.replace(gate,'if true {',1),wrapper),
            (bringup,wrapper.replace(gate,'if true {',1)),
            (bringup.replace('endpoint_init_advice(&self.recover_context(None), failure)',
                             'endpoint_init_advice(&RecoverContext { probed_keystore_only: self.key_store_from_record, ..self.recover_context(None) }, failure)',1),wrapper),
            (bringup,wrapper.replace('self.recover_advice(failure, stored)','self.recover_advice(RecoverFailure::Refused, stored)',1)),
            (bringup,wrapper[:wrapper.rindex('.ok()')]+'.unwrap_or_default()\n    }'),
            (bringup,wrapper.replace('            .inspect(|_| crate::diag::keybag(crate::diag::Keybag::Present))\n','',1)),
            (bringup,wrapper.replace('crate::diag::keybag(crate::diag::Keybag::Failed);',
                                     'crate::diag::keybag(crate::diag::Keybag::Failed);\n                }\n                if true {\n                    crate::diag::keybag(crate::diag::Keybag::Present);',1)),
        ]
        for b,w in mutants:
            self.assertTrue(b!=bringup or w!=wrapper)
            with self.assertRaises(AssertionError):
                self.check_wiring(b,w)

    def check_recover_context(self,ctx,advice):
        # Whether a refused bag is the initrd's copy follows the file that was
        # read, carried with the bag, never the attach phase.
        self.assertIn('loading_initrd_copy: loaded.is_some_and(|stored| stored.read_from_initrd()),',ctx)
        self.assertNotIn('keystore_only.load',ctx)
        self.assertIn('self.recover_context(Some(stored))',advice)

    def test_recover_context_takes_the_loads_provenance(self):
        sbio=(ROOT/'sbio.rs').read_text()
        ctx=body(sbio,'    pub(crate) fn recover_context(')
        advice=body(sbio,'    pub(crate) fn recover_advice(')
        self.check_recover_context(ctx,advice)
        for c,a in ((ctx.replace('loaded.is_some_and(|stored| stored.read_from_initrd())','self.keystore_only.load(Relaxed)',1),advice),
                    (ctx,advice.replace('self.recover_context(Some(stored))','self.recover_context(None)',1))):
            self.assertTrue(c!=ctx or a!=advice)
            with self.assertRaises(AssertionError):
                self.check_recover_context(c,a)

    def check_activation_diag(self,activate):
        # A bag Touch ID did not load never stays "present": failed advice
        # reports failed, any other reports unloaded, and only a load that
        # worked reports present.
        at=activate.index('self.sks_recover_detailed(&stored).map_err(')
        failure=activate[at:activate.index('})?;',at)]
        self.assertRegex(failure,r'diag::keybag\(if advice\.keybag_failed\(\) \{\s*diag::Keybag::Failed\s*\} else \{\s*diag::Keybag::Unloaded\s*\}\);')
        self.assertNotIn('Keybag::Present',failure)
        self.assertIn('diag::keybag(diag::Keybag::Present);',activate[activate.index('})?;',at):])

    def test_activation_reports_an_unloaded_keybag(self):
        activate=body((ROOT/'sbio.rs').read_text(),'    fn activate_touchid(')
        self.check_activation_diag(activate)
        for old,new in (('diag::Keybag::Unloaded','diag::Keybag::Present'),
                        ('diag::Keybag::Unloaded','diag::Keybag::Failed'),
                        ('if advice.keybag_failed() {\n                diag::Keybag::Failed','if true {\n                diag::Keybag::Failed')):
            self.assertIn(old,activate)
            with self.assertRaises(AssertionError):
                self.check_activation_diag(activate.replace(old,new,1))

    def test_load_classifies_refusal_and_silence(self):
        sks=(ROOT/'sks.rs').read_text()
        failure=body(sks,'pub(crate) enum RecoverFailure {')
        method=body(sks,'    fn sks_load_identity_keybag(')
        make=lambda m:LOAD.replace('FAILURE',failure).replace('METHOD',m.replace('crate::',''))
        self.run_rust(make(method))
        status=re.search(r'        // A refusal status stands with or without a reply image\.\n        if out\.reply\.status != 0 \{.*?\n        \}\n',method,flags=re.S)
        self.assertIsNotNone(status)
        late=method.replace(status.group(0),'',1)
        anchor='        if body.len() != SKS_LOAD_REPLY_LEN {'
        late=late.replace(anchor,status.group(0)+anchor,1)
        mismatch='            let _ = self.sks_send(self.sks_req_unload_keybag(handle));\n            Err(RecoverFailure::Refused)'
        for old in (late,
                    method.replace(mismatch,'            let _ = self.sks_send(self.sks_req_unload_keybag(handle));\n            Err(RecoverFailure::Inconclusive)',1),
                    method.replace(mismatch,'            Err(RecoverFailure::Refused)',1),
                    method.replace('                return Err(RecoverFailure::Inconclusive);\n            }\n        };\n        if body.len()','                return Err(RecoverFailure::Refused);\n            }\n        };\n        if body.len()',1),
                    method.replace('return Err(RecoverFailure::BadRecord);','return Err(RecoverFailure::Inconclusive);',1),
                    method.replace('nothing was sent\\n",\n                    e\n                );\n                return Err(RecoverFailure::Inconclusive);','nothing was sent\\n",\n                    e\n                );\n                return Err(RecoverFailure::BadRecord);',1)):
            self.assertNotEqual(old,method)
            self.run_rust(make(old),should_pass=False)

    def test_endpoint_init_classifies_refusal_and_silence(self):
        sks=(ROOT/'sks.rs').read_text()
        failure=body(sks,'pub(crate) enum EndpointInitFailure {')
        opstatus=body((ROOT/'image.rs').read_text(),'pub(crate) fn operation_status(').replace('pub(crate)','pub')
        method=body(sks,'    pub(crate) fn sks_init_endpoint(')
        make=lambda m:ENDPOINT.replace('FAILURE',failure).replace('OPSTATUS',opstatus).replace('METHOD',m)
        self.run_rust(make(method))
        cap_status=re.search(r'        if out\.reply\.status != 0 \{\n            dev_err_ratelimited!\(\n                self\.dev,\n                "sks: GET_CAPABILITIES refused.*?\n        \}\n',method,flags=re.S)
        self.assertIsNotNone(cap_status)
        env_status=re.search(r'        if out\.reply\.status != 0 \{\n            dev_err_ratelimited!\(\n                self\.dev,\n                "sks: SET_ENV \(cpx-encryption-mode \{\}\) refused: status.*?\n        \}\n',method,flags=re.S)
        self.assertIsNotNone(env_status)
        none_arm=re.search(r'"sks: SET_ENV reply carried no usable body.*?return Err\(EndpointInitFailure::Inconclusive\);',method,flags=re.S)
        self.assertIsNotNone(none_arm)
        for old in (method.replace(cap_status.group(0),'',1),
                    method.replace(env_status.group(0),'',1),
                    method.replace(none_arm.group(0),none_arm.group(0).replace('Inconclusive','Refused'),1),
                    method.replace('            Some(0) => {\n                dev_err_ratelimited!(self.dev, "sks: GET_CAPABILITIES answered capability word 0\\n");\n                return Err(EndpointInitFailure::Refused);','            Some(0) => {\n                return Err(EndpointInitFailure::Inconclusive);',1)):
            self.assertNotEqual(old,method)
            self.run_rust(make(old),should_pass=False)

if __name__=='__main__':
    unittest.main()
