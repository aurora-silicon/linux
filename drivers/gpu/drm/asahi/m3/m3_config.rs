// SPDX-License-Identifier: GPL-2.0-only OR MIT
//! Owned RTKit 2419.140.12 configuration with named initialization references.
use kernel::prelude::*;
use crate::m3::m3_init_layout as init;
use crate::m3::m3_init_storage as storage;
use storage::{REGION_A,RUNTIME_POINTERS,HARDWARE_DATA,UNKNOWN_PAIR,FWLOG_PAYLOAD,
    UNKNOWN_C0,UNKNOWN_C1,UNKNOWN_C3,GLOBALS,GLOBALS_POWER,CONTROL_REGION,RUNTIME_FLAGS,
    FW_CONTROL_STATE,FW_CONTROL_RING};
use crate::{driver,m3::agx_memory::{self},m3::m3_memory::Buffer,mmu,pgtable::prot};
kernel::static_assert!(core::mem::size_of::<crate::fw::channels::RawFwLogMsg>() == init::fwlog::ENTRY_SIZE);
kernel::static_assert!(core::mem::size_of::<crate::fw::channels::RawFwLogPayloadMsg>() == init::fwlog::PAYLOAD_SIZE);
kernel::static_assert!(<crate::fw::channels::FwLogChannelState as crate::fw::channels::RxChannelState>::SUB_CHANNELS == init::fwlog::CHANNELS);

/// The root, runtime-pointer and firmware-control records, encoded for the owners
/// `region` describes. Config uploads them for its own allocations; the device-tree
/// InitData checks encode them for the fixed allocation table before GPU access.
pub(crate) struct Records {
    pub(crate) root: [u8; init::ROOT_SIZE],
    pub(crate) runtime: [u8; init::RUNTIME_SIZE],
    pub(crate) control: KVec<u8>,
}
impl Records {
    pub(crate) fn encode(region: impl Fn(usize) -> Result<init::Region>) -> Result<Self> {
        let root = init::Root { region_a: region(REGION_A)?, runtime: region(RUNTIME_POINTERS)?,
            globals: region(GLOBALS)?, new_a: region(RUNTIME_FLAGS)?,
            control: region(CONTROL_REGION)?, power: region(GLOBALS_POWER)? };
        let mut channels = [init::Channel { state: region(0)?, ring: region(1)? }; 17];
        for (index, channel) in channels.iter_mut().enumerate() {
            *channel = init::Channel { state: region(index * 2)?, ring: region(index * 2 + 1)? };
        }
        let runtime = init::RuntimePointers { hardware: region(HARDWARE_DATA)?,
            unknown_pair: region(UNKNOWN_PAIR)?, fwlog_payload: region(FWLOG_PAYLOAD)?,
            unknown_c0: region(UNKNOWN_C0)?, unknown_c1: region(UNKNOWN_C1)?,
            unknown_c3: region(UNKNOWN_C3)?, channels };
        let control = init::ControlRegion { channel: init::Channel {
            state: region(FW_CONTROL_STATE)?, ring: region(FW_CONTROL_RING)? } };
        let mut root_bytes = [0; init::ROOT_SIZE];
        root.encode(&mut root_bytes).map_err(|_| EINVAL)?;
        let mut runtime_bytes = [0; init::RUNTIME_SIZE];
        runtime.encode(&mut runtime_bytes).map_err(|_| EINVAL)?;
        // The control/status region is 50 KiB; use temporary heap storage,
        // never a kernel-stack array. All three owners precede firmware startup.
        let mut control_bytes = KVec::new();
        control_bytes.resize(init::CONTROL_SIZE, 0u8, GFP_KERNEL)?;
        control.encode(&mut control_bytes).map_err(|_| EINVAL)?;
        Ok(Self { root: root_bytes, runtime: runtime_bytes, control: control_bytes })
    }
}

pub(crate) struct Config {
    objects: KVec<Buffer>,
    profile: super::m3_profile::Profile,
    control_generation: u32,
    io_descriptors: Option<KVec<u8>>,
    _iomaps: KVec<mmu::KernelMapping>,
    pub(crate) completed_events: u64,
    /// LAB ONLY (J615-GPU-PWR3 T7l): binary trace records printed so far.
    pub(crate) lab_trace_seen: u64,
    pub(crate) lab_trace_printed: u64,
    pub(crate) lab_pm_count: u64,
    /// (id + arg words, count, last ts, first ts)
    pub(crate) lab_pm_hist: KVec<([u32; 5], u64, u64, u64)>,
    pstates: crate::m3::m3_adt_config::PstateWatch,
    thermal: crate::m3::m3_thermal::Governor,
    request_top: u32,
    request_value: u32,
    request_checked: bool,
    request_check_at: Option<kernel::time::Instant<kernel::time::Monotonic>>,
    request_writes: u64,
    request_observed: u32,
}
impl Config {

    pub(crate) fn new(dev: &driver::AsahiDrmDevice, uat: &mmu::Uat, firmware: &crate::m3::m3_firmware::Firmware,
        contents: &crate::m3::m3_adt_config::Contents) -> Result<Self> {
        contents.check_for_upload()?;
        if let Some(inputs) = &contents.extended {
            if firmware.profile() != super::m3_profile::Profile::Extended { return Err(EINVAL); }
            let owners = ExtendedStorage::new(dev, uat, &inputs.power, &inputs.sram_uv, inputs.bases)?;
            let thermal = crate::m3::m3_thermal::Governor::new(dev.as_ref().as_ref(), &contents.pstates)?;
            return Ok(Self { objects: owners.objects, _iomaps: owners.iomaps,
                profile: firmware.profile(), control_generation: 0, completed_events: 0, lab_trace_seen: 0, lab_trace_printed: 0, lab_pm_count: 0, lab_pm_hist: KVec::new(),
                io_descriptors: Some(owners.descriptors),
                pstates: crate::m3::m3_adt_config::PstateWatch::new(contents.pstates), thermal,
                request_top: 8, request_value: 0, request_checked: false, request_check_at: None,
                request_writes: 0, request_observed: 0 });
        }
        let mut objects = KVec::new();
        let mut iomaps = KVec::new();
        for index in 0..storage::COUNT {
            let mut a=storage::allocation(index).map_err(|_|EINVAL)?;
            let image=contents.initial(index,&a)?;
            if a.initial!=storage::Initial::Zero && image.len()!=a.size {return Err(EINVAL);}
            // The SoC may place the HwData object elsewhere and have it mapped cacheable
            // (`Soc::hwdata_object`); the records and the upload check use the live address.
            let object=if index==HARDWARE_DATA {contents.hwdata_object} else {None};
            if let Some(o)=object {a.address=o.address;}
            let mut b=match object {
                Some(o) if o.cached=>Buffer::at_prot(dev,uat.kernel_vm(),None,Some(a.address),a.size,
                    prot::PROT_FW_PRIV_RW,prot::PROT_GPU_SHARED_RW)?,
                _=>Buffer::at(dev,uat.kernel_vm(),None,Some(a.address),a.size,a.gpu_shared)?,
            };
            b.write(0,image)?;objects.push(b,GFP_KERNEL)?;
        }
        for io in contents.iomaps {
            // Read-write unless the contents say otherwise (only the T8122 start experiment).
            let protection=if contents.read_only_slots==0 {prot::PROT_FW_MMIO_RW}
                else {crate::m3::t8122_start::mmio_prot(contents.read_only_slots,io.slot)};
            let map=uat.kernel_vm().map_io_m3(io.address,io.physical.try_into()?,io.size,protection)?;
            let owned=init::Region::new(map.iova(),io.size).map_err(|_|EINVAL)?;
            let field=io.pointer_field().map_err(|_|EINVAL)?;
            objects[HARDWARE_DATA].u64(field,io.pointer(owned).map_err(|_|EINVAL)?)?;
            iomaps.push(map,GFP_KERNEL)?;
        }
        // This field is a physical address owned by the reserved GPU region,
        // unlike the firmware virtual references in the IOMapping records.
        objects[HARDWARE_DATA].u64(storage::GPU_REGION_PHYSICAL,firmware.resources.regions[0].base)?;
        Self::initialize_records(&mut objects)?;
        // The root record carries the G15 14.8.3 InitData version, which is every T6030
        // image's. Only the T8122 start experiment gives the firmware another one
        // (`asahi.t8122_initdata_version`).
        if firmware.initdata_magic!=crate::m3::m3_firmware::G15_V14_8_3_INITDATA {
            objects[storage::ROOT].u64(0,firmware.initdata_magic)?;
        }
        // Vertex/tessellation loops need not retire a primitive at every
        // firmware progress poll. The inherited interval of 10 falsely
        // declares a valid 35.7 ms TA job stuck on J514S. Keep progress
        // detection enabled, with a finite interval of 100 firmware polls.
        // This is independent of the host job bound and 60-second watchdog.
        // RTKit 2419 copies Globals+0x980 into its TA poll threshold at
        // text+0x6514; text+0xd710 checks it before sampling engine progress.
        const TA_PROGRESS_INTERVAL: usize = 0x980;
        if objects[GLOBALS].read_u32(TA_PROGRESS_INTERVAL)? != 10 { return Err(EINVAL); }
        objects[GLOBALS].u32(TA_PROGRESS_INTERVAL, 100)?;
        dev_info!(dev.as_ref(), "M3: firmware TA progress-check interval=100\n");
        // RTKit 2419 +2de48..2dec8 accepts user timestamp stores only
        // within the 64 MiB arena at HwDataB+28. Match map_timestamp().
        objects[HARDWARE_DATA].u64(0x28,agx_memory::TIMESTAMP_RANGE.start)?;
        // RTKit 2419 HwDataA follows the 0x4580-byte HwDataB. Request the
        // boot performance state through firmware (asahi.m3_boot_pstate) and cap
        // the states it may use (asahi.m3_max_pstate), retaining the voltage
        // tables, power/thermal ceilings and minimum operating state.
        // The bring-up image initialized actual/target and every base to 1
        // (338 MHz), so short desktop jobs never left that startup state.
        // The uploaded table is the SoC's (`Soc::pstates`): its highest state at +0xb58 and that
        // state's frequency in the table at +0xb5c (8 and 1380 MHz on T6030).
        let (states, top_mhz) = contents.table;
        if objects[HARDWARE_DATA].read_u32(0xb58)? != states
            || objects[HARDWARE_DATA].read_u32(0xb5c + states as usize * 4)? != top_mhz
        {
            return Err(EINVAL);
        }
        let (hwdata, globals) = objects.split_at_mut(GLOBALS);
        crate::m3::m3_adt_config::publish_pstates(dev.as_ref().as_ref(), &mut hwdata[HARDWARE_DATA], &mut globals[0], &contents.pstates)?;
        // Firmware ktrace is for explicit detailed diagnostics. Normal games
        // still drain error/events, but need not generate trace records for
        // every firmware operation on the command-processing core.
        objects[RUNTIME_FLAGS].u32(0,u32::from(crate::debug::debug_enabled(
            crate::debug::DebugFlags::SubmitTiming)))?;
        crate::m3::m3_adt_config::check_upload(dev.as_ref().as_ref(), firmware, contents.iomaps, &mut objects)?;
        agx_memory::publish();
        let thermal = crate::m3::m3_thermal::Governor::new(dev.as_ref().as_ref(), &contents.pstates)?;
        Ok(Self { objects, profile: firmware.profile(), control_generation: 0, io_descriptors: None,
            _iomaps: iomaps, completed_events: 0, lab_trace_seen: 0, lab_trace_printed: 0, lab_pm_count: 0, lab_pm_hist: KVec::new(),
            pstates: crate::m3::m3_adt_config::PstateWatch::new(contents.pstates), thermal,
            request_top:contents.table.0,request_value:0,request_checked:false,
            request_check_at:None,request_writes:0,request_observed:0 })
    }
    fn initialize_records(objects: &mut [Buffer]) -> Result {
        let records = Records::encode(|index: usize| {
            init::Region::new(objects[index].va(), objects[index].size()).map_err(|_| EINVAL)
        })?;
        objects[storage::ROOT].write(0, &records.root)?;
        objects[RUNTIME_POINTERS].write(0, &records.runtime)?;
        objects[CONTROL_REGION].write(0, &records.control)
    }
    pub(crate) fn publish_io_table(&self,
        pdev: &kernel::platform::Device<kernel::device::Core<'_>>,
        firmware: &crate::m3::m3_firmware::Firmware) -> Result {
        if let Some(descriptors) = &self.io_descriptors {
            firmware.publish_io_table(pdev, descriptors)?;
        }
        Ok(())
    }

    pub(crate) fn global_table_views(&mut self, vm: &mmu::Vm) -> Result<KVec<mmu::KernelMapping>> {
        let mut mappings = KVec::new();
        if self.profile == super::m3_profile::Profile::Extended {
            for index in [super::m3_init_26::GLOBAL_POOL, super::m3_init_26::GLOBAL_PARAMETERS] {
                mappings.push(self.objects[index].map_gpu_view(vm)?, GFP_KERNEL)?;
            }
        }
        Ok(mappings)
    }

    pub(crate) fn root(&self) -> u64 { self.objects[storage::ROOT].va() }
    pub(crate) fn performance_request(&mut self,chip:u32,busy:bool)->Result {
        // Native controller inputs supersede the legacy fixed-request interface.
        if self.profile == super::m3_profile::Profile::Extended { return Ok(()); }
        let Some(value)=crate::m3::m3_consistent_perf::request(chip,
            crate::m3::m3_params::consistent_perf(),busy,self.request_top) else {return Ok(());};
        if value==0 && self.request_value==0 {return Ok(());}
        let now=kernel::time::Instant::<kernel::time::Monotonic>::now();
        let elapsed=self.request_check_at.map(|last|(now-last).as_nanos());
        if !crate::m3::m3_consistent_perf::refresh_due(value,self.request_value,elapsed) {
            return Ok(());
        }
        type P=crate::m3::g15_raw::raw::PowerCtlBlock;
        let at=core::mem::offset_of!(P,consistent_perf_state);
        if !self.request_checked {
            let mut flag=[0];
            self.objects[GLOBALS_POWER].read(core::mem::offset_of!(P,perf_ctrl_override_active),&mut flag)?;
            if flag[0]!=0 || self.objects[GLOBALS_POWER].read_u32(at)?!=0 {return Err(EINVAL);}
            self.request_checked=true;
        }
        let observed=self.objects[GLOBALS_POWER].read_u32(at)?;
        self.request_observed=observed;
        if observed!=value {
            self.objects[GLOBALS_POWER].packed_request(at,value)?;
            agx_memory::publish();
            self.request_writes=self.request_writes.saturating_add(1);
        }
        self.request_value=value;
        self.request_check_at=Some(now);
        Ok(())
    }
    /// Move the runtime cap by temperature (the thermal limit), then check the performance
    /// state the firmware reports against the ceiling and the runtime cap. Called after boot and
    /// after every job, by the job thread.
    pub(crate) fn check_pstate(&mut self, dev: &driver::AsahiDrmDevice, device: &crate::m3::m3_device::Device, what: &str) -> Result {
        if self.profile == super::m3_profile::Profile::Extended {
            let state = device.pstate_register()? & 15;
            if state > self.request_top {
                dev_err!(dev.as_ref(), "M3: native performance state {} exceeds {} ({})\n", state, self.request_top, what);
                return Err(ERANGE);
            }
            return Ok(());
        }
        let now = kernel::time::Instant::<kernel::time::Monotonic>::now();
        if let Some(cap) = self.thermal.update(dev.as_ref().as_ref(), now) {
            crate::m3::m3_adt_config::publish_runtime_cap(&mut self.objects[GLOBALS], cap)?;
        }
        let allowed = self.thermal.allowed(now);
        let (over, peak) = self.pstates.check(dev.as_ref().as_ref(), &mut self.objects[HARDWARE_DATA], || device.pstate_register(), what, allowed)?;
        self.thermal.note_check(dev.as_ref().as_ref(), now, over, peak)?;
        self.thermal.busy(now);
        Ok(())
    }
    /// Whether [`Self::check_pstate`] must run at every retirement with no later batch in
    /// flight, whatever `asahi.m3_retire_mmio` says: the firmware's ceiling is above the runtime
    /// cap's fallback, so the runtime cap is what bounds it by temperature
    /// (`m3_thermal::Governor::enforces`).
    pub(crate) fn pstate_check_required(&self) -> bool {
        self.thermal.enforces()
    }
    /// Whether a render batch may be published behind batches still in flight. Always, unless
    /// [`Self::pstate_check_required`]; then only within 500 ms of the last
    /// [`Self::check_pstate`], which runs only at a retirement with no later batch in flight.
    pub(crate) fn overlap_allowed(&self) -> bool {
        if !self.thermal.enforces() {
            return true;
        }
        self.thermal.overlap_allowed(kernel::time::Instant::<kernel::time::Monotonic>::now())
    }
    pub(crate) fn render_stats(&self) -> Result<[init::Region;2]> {
        if self.profile==super::m3_profile::Profile::Legacy {
            let value=self.stats_region()?;return Ok([value;2]);
        }
        let region=|index:usize,offset:usize| {
            let object=&self.objects[index];
            init::Region::new(object.va().checked_add(offset as u64).ok_or(EOVERFLOW)?,
                object.size().checked_sub(offset).ok_or(EINVAL)?).map_err(|_|EINVAL)
        };
        Ok([region(UNKNOWN_C0,4)?,region(UNKNOWN_C1,8)?])
    }

    pub(crate) fn stats_region(&self) -> Result<init::Region> {
        let owner = &self.objects[if self.profile == super::m3_profile::Profile::Extended {
            UNKNOWN_C3
        } else { HARDWARE_DATA }];
        init::Region::new(owner.va(), owner.size()).map_err(|_| EINVAL)
    }

    pub(crate) fn log_active_power(&mut self, dev: &driver::AsahiDrmDevice,
                                  device: &crate::m3::m3_device::Device,
                                  sequence: u32) -> Result {
        if self.profile == super::m3_profile::Profile::Extended {
            let state = device.pstate_register()? & 15;
            let performance = &mut self.objects[super::m3_init_26::PERFORMANCE_CONTROL];
            let actual = performance.read_u32(0x2c)?;
            let target = performance.read_u32(0x30)?;
            let hardware = performance.read_u32(0x38)?;
            dev_info!(dev.as_ref(), "M3_NATIVE_POWER sample={} state={} actual={} target={} hardware={}\n",
                sequence, state, actual, target, hardware);
            return Ok(());
        }
        let cap = self.thermal.allowed(kernel::time::Instant::<kernel::time::Monotonic>::now());
        self.pstates.log_active(dev.as_ref().as_ref(), &mut self.objects[HARDWARE_DATA],
                               device.pstate_register()?, cap, sequence)?;
        type P=crate::m3::g15_raw::raw::PowerCtlBlock;
        type G=crate::m3::g15_raw::raw::GlobalsG15V14_8_3;
        let request=self.objects[GLOBALS_POWER].read_u32(core::mem::offset_of!(P,consistent_perf_state))?;
        let cap_word=self.objects[GLOBALS].read_u32(core::mem::offset_of!(G,perf_state_cap))?;
        let power_if=core::mem::offset_of!(G,power_if_target);
        let target1=self.objects[GLOBALS].read_u32(power_if+4)?;
        let target2=self.objects[GLOBALS].read_u32(power_if+8)?;
        let mut override_active=[0];
        self.objects[GLOBALS_POWER].read(core::mem::offset_of!(P,perf_ctrl_override_active),&mut override_active)?;
        dev_info!(dev.as_ref(),"M3_PERF_REQUEST sample={} level={} request={} cap_word={} target1={} target2={} writes={} observed={} override_active={}\n",
            sequence,crate::m3::m3_params::consistent_perf(),request,cap_word,target1,target2,
            self.request_writes,self.request_observed,override_active[0]);
        Ok(())
    }

    pub(crate) fn render_pb(&mut self) -> Result {
        if self.profile == super::m3_profile::Profile::Extended { return Err(EOPNOTSUPP); }
        self.objects[UNKNOWN_C1].write(0,&storage::parameter_buffer(crate::m3::m3_render::PB_PAGES).map_err(|_|EINVAL)?)
    }
    pub(crate) fn submit_queue(&mut self, kind:usize, queue:u64, head:u16,event:u8,new:bool)->Result {
        if kind>2 {return Err(EINVAL);}
        let state=kind*2;let ring=state+1;
        let w=self.objects[state].read_u32(0x20)?;
        if w>=256 || self.objects[state].read_u32(0)?!=w { return Err(EBUSY); }
        let mut message=[0u8;0x18];
        message[8..16].copy_from_slice(&queue.to_le_bytes());
        message[16..20].copy_from_slice(&(kind as u32).to_le_bytes());
        message[20..22].copy_from_slice(&head.to_le_bytes());
        message[22]=event;message[23]=u8::from(new); // New queue; caller selected the event slot.
        self.objects[ring].write(w as usize*0x18,&message)?;
        agx_memory::publish();
        self.objects[state].u32(0x20,(w+1)%256)?;
        agx_memory::publish();
        Ok(())
    }
    /// Whether the firmware has consumed every message on pipe `kind` (0 TA, 1 3D, 2 compute).
    pub(crate) fn pipe_free(&mut self, kind:usize) -> Result<bool> {
        if kind>2 {return Err(EINVAL);}
        Ok(self.objects[kind*2].read_u32(0)? == self.objects[kind*2].read_u32(0x20)?)
    }
    pub(crate) fn pipes_idle(&mut self) -> Result<bool> {
        for state in [0,2,4] {
            if self.objects[state].read_u32(0)? != self.objects[state].read_u32(0x20)? {
                return Ok(false);
            }
        }
        Ok(true)
    }
    pub(crate) fn ready(&mut self) -> Result<bool> {
        if self.profile == super::m3_profile::Profile::Extended {
            return Ok(self.objects[RUNTIME_FLAGS].read_u32(0x14)? == 1);
        }
        // NewRegionB+4 is an input initialized to 1, not an acknowledgement.
        // These are firmware-written transitions present in compute-15's
        // pre-submit snapshot; both start at zero in the exported schema.
        Ok(self.objects[RUNTIME_POINTERS].read_u32(0x314)? == 0xabcdabcd
            && self.objects[RUNTIME_FLAGS].read_u32(4)? == 1)
    }
    pub(crate) fn log_ready(&mut self, dev: &driver::AsahiDrmDevice) -> Result {
        if self.profile == super::m3_profile::Profile::Extended {
            let ready = self.objects[RUNTIME_FLAGS].read_u32(0x14)?;
            let consumed = self.objects[CONTROL_REGION].read_u32(if super::m3_profile::lab_v27() { 0xedc8 } else { 0xeae8 })?;
            dev_info!(dev.as_ref(), "M3: extended firmware ready={} control-generation={}/{}\n",
                ready, consumed, self.control_generation);
            return Ok(());
        }
        let magic=self.objects[RUNTIME_POINTERS].read_u32(0x314)?;
        let state=self.objects[RUNTIME_POINTERS].read_u32(0x2fc)?;
        let a=self.objects[RUNTIME_FLAGS].read_u32(4)?;
        let b=self.objects[RUNTIME_FLAGS].read_u32(0x14)?;
        let c=self.objects[CONTROL_REGION].read_u32(0x45c4)?;
        dev_info!(dev.as_ref(),"M3 firmware readiness: magic={:#x} runtime={} newA={}/{} newB={}\n",magic,state,a,b,c);
        Ok(())
    }
    /// The firmware's halt counter and its halted and resume flags.
    pub(crate) fn halt_state(&mut self) -> Result<(u64,u32,u32)> {
        if self.profile == super::m3_profile::Profile::Extended { return Err(EOPNOTSUPP); }
        let control=&mut self.objects[CONTROL_REGION];
        Ok((control.read_u64(0x4580)?,control.read_u32(0x4590)?,control.read_u32(0x45a0)?))
    }
    /// Let a halted firmware continue: clear halted, then set resume. These
    /// words keep the halt/resume layout of earlier Apple GPU firmware.
    pub(crate) fn resume_halted(&mut self) -> Result {
        if self.profile == super::m3_profile::Profile::Extended { return Err(EOPNOTSUPP); }
        let control=&mut self.objects[CONTROL_REGION];
        control.u32(0x4590,0)?;
        agx_memory::publish();
        control.u32(0x45a0,1)?;
        agx_memory::publish();
        Ok(())
    }
    /// Read-only snapshot of the firmware's recovery words in the control
    /// region (InitData+0xb0): the halt counter and the halted/resume flags
    /// at +0x4580/+0x4590/+0x45a0, the firmware's own recovery information
    /// at +0x40a0, and the details it leaves for a recovery event at +0x44a0.
    /// Nothing is acknowledged, cleared or resumed here.
    pub(crate) fn log_recovery_state(&mut self, dev: &driver::AsahiDrmDevice, events: u64) -> Result {
        if self.profile == super::m3_profile::Profile::Extended {
            for (owner, start, length) in [(super::m3_init_26::RECOVERY_ACTIVITY, 0, 0x60),
                (CONTROL_REGION, 0x4ebc, 0x100)] {
                for offset in (start..start + length).step_by(32) {
                    let mut bytes = [0; 32];
                    self.objects[owner].read(offset, &mut bytes)?;
                    dev_err!(dev.as_ref(), "M3: firmware recovery owner={} offset={:#x} bytes={:02x?}\n",
                        owner, offset, bytes);
                }
            }
            return Ok(());
        }
        let control=&mut self.objects[CONTROL_REGION];
        let halt_count=control.read_u64(0x4580)?;
        let halted=control.read_u32(0x4590)?;
        let resume=control.read_u32(0x45a0)?;
        let info=[control.read_u32(0x40a0)?,control.read_u32(0x40a4)?];
        let mut packet=[0u8;0x14];
        control.read(0x44a0,&mut packet)?;
        dev_info!(dev.as_ref(),"M3 firmware recovery state: halt_count={} halted={} resume={} info={:#x}/{:#x} packet={:02x?} completed_events={} event_messages={}\n",
            halt_count,halted,resume,info[0],info[1],packet,self.completed_events,events);
        Ok(())
    }
    /// Read-only: log the event ring entries from the host's read index to the firmware's write
    /// index (at most 16), as `drain` reads them. Nothing is consumed or acknowledged, and the
    /// completion count is not changed.
    pub(crate) fn log_event_ring(&mut self, dev: &driver::AsahiDrmDevice) -> Result {
        let size = if self.profile == super::m3_profile::Profile::Extended { 0x48 } else { 0x38 };
        const COUNT: usize = 256;
        let r = self.objects[storage::EVENT*2].read_u32(0)? as usize;
        let w = self.objects[storage::EVENT*2].read_u32(0x20)? as usize;
        dev_info!(dev.as_ref(), "M3 event ring: read={} write={}\n", r, w);
        if r >= COUNT || w >= COUNT { return Err(EIO); }
        let mut index = r;
        for _ in 0..16 {
            if index == w { break; }
            let mut raw = [0u8; 0x48];
            self.objects[storage::EVENT*2+1].read(index * size, &mut raw[..size])?;
            dev_info!(dev.as_ref(), "M3 event ring entry {} kind={} bytes={:02x?}\n",
                index, u32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]), raw);
            index = (index + 1) % COUNT;
        }
        Ok(())
    }
    pub(crate) fn control(&mut self, opcode: u32) -> Result<u32> {
        if !matches!(opcode, 0x13 | 9) { return Err(EINVAL); }
        let w = self.objects[storage::DEVICE_CONTROL*2].read_u32(0x20)?;
        let r = self.objects[storage::DEVICE_CONTROL*2].read_u32(0)?;
        if w >= 256 || r != w { return Err(EBUSY); }
        let mut bytes = [0; 0x38];
        bytes[..4].copy_from_slice(&opcode.to_le_bytes());
        self.objects[storage::DEVICE_CONTROL*2+1].write(w as usize * 0x38, &bytes)?;
        agx_memory::publish();
        let next = (w + 1) % 256;
        self.objects[storage::DEVICE_CONTROL*2].u32(0x20, next)?;
        agx_memory::publish();
        Ok(next)
    }
    /// Publish an extended-format synchronous control. The caller rings the
    /// doorbell after this method and waits for both retirement cursors.
    pub(crate) fn control_extended(&mut self, action: super::m3_channel_format::Action) -> Result<u32> {
        use super::m3_channel_format as format;
        if self.profile != super::m3_profile::Profile::Extended { return Err(EINVAL); }
        let state = storage::DEVICE_CONTROL * 2;
        let cursors = [self.objects[state].read_u32(0)?,
            self.objects[state].read_u32(0x10)?, self.objects[state].read_u32(0x20)?];
        let cursor = format::idle_cursor(cursors).map_err(|error| {
            if error == init::Error::Bounds { EIO } else { EBUSY }
        })?;
        let consumed = self.objects[CONTROL_REGION].read_u32(if super::m3_profile::lab_v27() { 0xedc8 } else { 0xeae8 })?;
        let generation = action.generation(self.control_generation, consumed).map_err(|_| EOVERFLOW)?;
        let mut record = [0; format::CONTROL_BYTES];
        action.encode(&mut record).map_err(|_| EINVAL)?;
        self.objects[state + 1].write(cursor as usize * format::CONTROL_BYTES, &record)?;
        if generation != 0 {
            self.objects[GLOBALS].write(if super::m3_profile::lab_v27() { 0xe45 } else { 0xe41 }, &generation.to_le_bytes())?;
        }
        agx_memory::publish();
        let next = (cursor + 1) % format::SLOTS;
        self.objects[state].u32(0x20, next)?;
        agx_memory::publish();
        self.control_generation = generation;
        Ok(next)
    }

    /// LAB ONLY (J615-GPU4 T3b): the objects the black-box diff watches (FirmwareData, Globals,
    /// Runtime, runtime flags, HW data, performance object), first 0x10000 bytes of each.
    const LAB_DIFF: [(usize, &'static str); 6] = [(CONTROL_REGION, "fwdata"), (GLOBALS, "globals"),
        (RUNTIME_POINTERS, "runtime"), (RUNTIME_FLAGS, "flags"), (HARDWARE_DATA, "hwdata"),
        (super::m3_init_26::PERFORMANCE_CONTROL, "perf")];
    pub(crate) fn lab_snapshot(&mut self) -> Result<KVec<KVec<u32>>> {
        let mut all = KVec::new();
        for (id, _) in Self::LAB_DIFF {
            let mut words = KVec::new();
            let mut at = 0;
            while at < 0x10000 {
                let Ok(w) = self.objects[id].read_u32(at) else { break };
                words.push(w, GFP_KERNEL)?;
                at += 4;
            }
            all.push(words, GFP_KERNEL)?;
        }
        Ok(all)
    }
    pub(crate) fn lab_diff(&mut self, dev: &driver::AsahiDrmDevice, before: &KVec<KVec<u32>>, tag: &str) -> Result {
        for (n, (id, name)) in Self::LAB_DIFF.iter().enumerate() {
            let old = &before[n];
            let mut changed = 0;
            for (i, &w0) in old.iter().enumerate() {
                let w1 = self.objects[*id].read_u32(i * 4)?;
                if w1 != w0 {
                    if changed < 48 {
                        dev_info!(dev.as_ref(), "M3 LAB T3 diff {} {} +{:#x}: {:#x} -> {:#x}\n", tag, name, i * 4, w0, w1);
                    }
                    changed += 1;
                }
            }
            dev_info!(dev.as_ref(), "M3 LAB T3 diff {} {}: {} words changed of {}\n", tag, name, changed, old.len());
        }
        Ok(())
    }
    /// LAB ONLY (J615-GPU4 T3d): u32 snapshot of EVERY InitData object (first 0x10000 bytes).
    pub(crate) fn lab_snapshot_all(&mut self) -> Result<KVec<KVec<u32>>> {
        let mut all = KVec::new();
        for id in 0..self.objects.len() {
            let mut words = KVec::new();
            let mut at = 0;
            while at < 0x10000 {
                let Ok(w) = self.objects[id].read_u32(at) else { break };
                words.push(w, GFP_KERNEL)?;
                at += 4;
            }
            all.push(words, GFP_KERNEL)?;
        }
        Ok(all)
    }
    pub(crate) fn lab_diff_all(&mut self, dev: &driver::AsahiDrmDevice, before: &KVec<KVec<u32>>, tag: &str) -> Result {
        let mut objects_changed = 0;
        for (id, old) in before.iter().enumerate() {
            let mut changed = 0;
            for (i, &w0) in old.iter().enumerate() {
                let w1 = self.objects[id].read_u32(i * 4)?;
                if w1 != w0 {
                    if changed < 24 {
                        dev_info!(dev.as_ref(), "M3 LAB T3d {} obj{} va {:#x} +{:#x}: {:#x} -> {:#x}\n", tag, id, self.objects[id].va(), i * 4, w0, w1);
                    }
                    changed += 1;
                }
            }
            if changed != 0 {
                dev_info!(dev.as_ref(), "M3 LAB T3d {} obj{}: {} words changed of {}\n", tag, id, changed, old.len());
                objects_changed += 1;
            }
        }
        dev_info!(dev.as_ref(), "M3 LAB T3d {}: {} of {} objects changed\n", tag, objects_changed, before.len());
        Ok(())
    }
    /// LAB ONLY (J615-GPU4 T3d): the G15 host device-control generation (27.2 Globals +0xe45).
    pub(crate) fn lab_set_globals_generation(&mut self, value: u32) -> Result {
        self.objects[GLOBALS].write(0xe45, &value.to_le_bytes())?;
        self.control_generation = value;
        agx_memory::publish();
        Ok(())
    }
    /// LAB ONLY (J615-GPU4 T3): device-control state cursors (+0 read, +0x10 completion, +0x20 write).
    pub(crate) fn lab_devctl_cursors(&mut self) -> Result<[u32; 3]> {
        let st = storage::DEVICE_CONTROL * 2;
        Ok([self.objects[st].read_u32(0)?, self.objects[st].read_u32(0x10)?, self.objects[st].read_u32(0x20)?])
    }
    /// LAB ONLY (J615-GPU4 T3c): the device-control write index the next record publishes.
    pub(crate) fn lab_next_write(&mut self) -> Result<u32> {
        let w = self.objects[storage::DEVICE_CONTROL * 2].read_u32(0x20)?;
        Ok((w + 1) % super::m3_channel_format::SLOTS)
    }
    /// LAB ONLY (J615-GPU5 T5): host->firmware channel states (12 submit, device control,
    /// firmware control) and their read/completion/write words.
    pub(crate) const LAB_HOST_STATES: [usize; 14] = [0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22,
        storage::DEVICE_CONTROL * 2, storage::FW_CONTROL_STATE];
    pub(crate) fn lab_host_cursors(&mut self) -> Result<[[u32; 3]; 14]> {
        let mut out = [[0u32; 3]; 14];
        for (n, st) in Self::LAB_HOST_STATES.iter().enumerate() {
            out[n] = [self.objects[*st].read_u32(0)?, self.objects[*st].read_u32(0x10)?,
                self.objects[*st].read_u32(0x20)?];
        }
        Ok(out)
    }
    /// LAB ONLY (J615-GPU5 T5): put one 0x40-byte record at the ring's write slot (stride 0x40)
    /// and advance that state's write word, without any idle check. Returns the new write word.
    pub(crate) fn lab_publish_record(&mut self, state: usize, record: &[u8; 64]) -> Result<u32> {
        let w = self.objects[state].read_u32(0x20)?;
        let at = (w as usize) * 0x40;
        if at + 0x40 <= self.objects[state + 1].size() {
            self.objects[state + 1].write(at, record)?;
        } else {
            self.objects[state + 1].write(0, record)?;
        }
        agx_memory::publish();
        self.objects[state].u32(0x20, w + 1)?;
        agx_memory::publish();
        Ok(w + 1)
    }
    /// LAB ONLY (J615-GPU5 T5): write `value` into every u32 of a state except the firmware's
    /// read (+0) and completion (+0x10) words, so a moved write word is covered too.
    pub(crate) fn lab_fill_state(&mut self, state: usize, value: u32) -> Result {
        let size = self.objects[state].size();
        let mut at = 4;
        while at + 4 <= size {
            if at != 0x10 { self.objects[state].u32(at, value)?; }
            at += 4;
        }
        agx_memory::publish();
        Ok(())
    }
    /// LAB ONLY (J615-GPU-DIFF T6): the G16 26B123 boot pair (djdev/g16-272 c293b128): every
    /// record at the device-control ring's write slot and on, ONE write-index update, the host
    /// generation in Globals +0xe45 too when `globals`. Returns the new write index; the caller
    /// publishes SGX+0xd60000 and rings the doorbell.
    pub(crate) fn lab_boot_pair(&mut self, ops: &[u32], globals: bool) -> Result<u32> {
        let st = storage::DEVICE_CONTROL * 2;
        let w = self.objects[st].read_u32(0x20)?;
        for (i, op) in ops.iter().enumerate() {
            let mut record = [0u8; super::m3_channel_format::CONTROL_BYTES];
            record[0..4].copy_from_slice(&op.to_le_bytes());
            let slot = (w as usize + i) % super::m3_channel_format::SLOTS as usize;
            self.objects[st + 1].write(slot * super::m3_channel_format::CONTROL_BYTES, &record)?;
        }
        let next = (w + ops.len() as u32) % super::m3_channel_format::SLOTS;
        if globals {
            self.objects[GLOBALS].write(0xe45, &next.to_le_bytes())?;
            self.control_generation = next;
        }
        agx_memory::publish();
        self.objects[st].u32(0x20, next)?;
        agx_memory::publish();
        Ok(next)
    }
    /// LAB ONLY (J615-GPU-PWR T7): the host-visible words of the prefetch power-up rendezvous
    /// (t-6750): [Globals +0xe45 (unaligned u32), FirmwareData +0xedc8, perf +0x10, perf +0x38,
    /// perf +0xa4, Runtime +0x479 lo, Runtime +0x479 hi, +0x51b4].
    pub(crate) fn lab_pwr_words(&mut self) -> Result<[u32; 8]> {
        let pf = super::m3_init_26::PERFORMANCE_CONTROL;
        let rt = self.objects[RUNTIME_POINTERS].read_u64(0x479)?;
        Ok([self.objects[GLOBALS].read_u32(0xe45)?, self.objects[CONTROL_REGION].read_u32(0xedc8)?,
            self.objects[pf].read_u32(0x10)?, self.objects[pf].read_u32(0x38)?, self.objects[pf].read_u32(0xa4)?,
            rt as u32, (rt >> 32) as u32, self.objects[CONTROL_REGION].read_u32(0x51b4)?])
    }
    /// LAB ONLY (J615-GPU-PWR3 T7h): host-visible inputs of the 27.2 cold power-up:
    /// [H +0xfc0 (DVFS transition enable), H +0x1054 (completion mode: 0 = poll), Runtime +0x00
    /// lo/hi, H gpu VA lo/hi, P +0x00, P +0x04, P +0x10, P +0x38, P +0xa4, Runtime +0x324].
    pub(crate) fn lab_t7h_words(&mut self) -> Result<[u32; 12]> {
        let pf = super::m3_init_26::PERFORMANCE_CONTROL;
        let r0 = self.objects[RUNTIME_POINTERS].read_u64(0)?;
        let h = self.objects[HARDWARE_DATA].gpu_va().unwrap_or(0);
        Ok([self.objects[HARDWARE_DATA].read_u32(0xfc0)?, self.objects[HARDWARE_DATA].read_u32(0x1054)?,
            r0 as u32, (r0 >> 32) as u32, h as u32, (h >> 32) as u32,
            self.objects[pf].read_u32(0)?, self.objects[pf].read_u32(4)?, self.objects[pf].read_u32(0x10)?,
            self.objects[pf].read_u32(0x38)?, self.objects[pf].read_u32(0xa4)?,
            self.objects[RUNTIME_POINTERS].read_u32(0x324)?])
    }
    /// LAB ONLY (J615-GPU-PWR3 T7l): t-6762 branch inputs + trace ring cursors, read-only.
    pub(crate) fn lab_t7l_words(&mut self, dev: &driver::AsahiDrmDevice, tag: &str) {
        let pf = super::m3_init_26::PERFORMANCE_CONTROL;
        let rc = super::m3_init_26::RECOVERY_ACTIVITY;
        let o = &mut self.objects;
        let r = |o: &mut KVec<Buffer>, i: usize, at: usize| o[i].read_u32(at).unwrap_or(0xdead);
        let p = [0usize, 4, 0xc, 0x10, 0x34, 0x38, 0xa4, 0x6bd0].map(|a| r(o, pf, a));
        let rec = [0usize, 4, 8].map(|a| r(o, rc, a));
        let h = [0xfc0usize, 0xff4, 0x1054, 0x1088, 0x2690, 0x2698, 0x2720].map(|a| r(o, HARDWARE_DATA, a));
        let f = [0x4040usize, 0x5168, 0x5170, 0xedc8].map(|a| r(o, CONTROL_REGION, a));
        let rt = [0x2fcusize, 0x300, 0x338, 0x20c, 0x230, 0x214, 0x238, 0x250].map(|a| r(o, RUNTIME_POINTERS, a));
        let g = r(o, GLOBALS, 0xe45);
        let tr = [0usize, 0x20].map(|a| r(o, storage::TRACE * 2, a));
        let rc_va = o[RUNTIME_POINTERS].read_u64(0x26c).unwrap_or(0);
        for e in self.lab_pm_hist.iter() {
            dev_info!(dev.as_ref(), "M3 LAB T7l {} pm-hist {:x?} n {} first ts {:#x} last ts {:#x}\n", tag, e.0, e.1, e.3, e.2);
        }
        {
            // LAB T7n (J615-GPU-PWR4, t-6767 first read): alarm-service inputs, read-only.
            let rb = o[storage::ROOT].read_u64(0xb8).unwrap_or(0);
            let cva = o[GLOBALS_POWER].va();
            let c = [0x4ecusize, 0x4f4, 0x4f8, 0x53c].map(|a| r(o, GLOBALS_POWER, a));
            let ct: [u32; 16] = core::array::from_fn(|i| r(o, GLOBALS_POWER, 0x4fc + 4 * i));
            let tgt = r(o, pf, 0x38);
            let pi = if tgt < 16 { tgt as usize } else { 0 };
            let pp = [0x62b0usize, 0x62b4, 0x62b8 + 4 * pi, 0x62f8, 0x214].map(|a| r(o, pf, a));
            let mask = o[pf].read_u64(0x6bf8).unwrap_or(0xdead);
            dev_info!(dev.as_ref(), "M3 LAB T7n {}: root+0xb8 {:#x} C va {:#x}; C[4ec,4f4,4f8,53c] {:x?} C thr {:x?}; P+0x38 {} P[62b0,62b4,thr[tgt],62f8,214] {:x?} P+0x6bf8 {:#x}\n",
                tag, rb, cva, c, ct, tgt, pp, mask);
        }
        dev_info!(dev.as_ref(), "M3 LAB T7l {}: trace [cons, prod] {:?} seen {} pm {} printed {}; P[0,4,c,10,34,38,a4,6bd0] {:x?}; rt+0x26c {:#x} (own va {:#x}) [0,4,8] {:x?}; H[fc0,ff4,1054,1088,2690,2698,2720] {:x?}; F[4040,5168,5170,edc8] {:x?}; rt[2fc,300,338,20c,230,214,238,250] {:x?}; G+0xe45 {:#x}\n",
            tag, tr, self.lab_trace_seen, self.lab_pm_count, self.lab_trace_printed, p, rc_va, o[rc].va(), rec, h, f, rt, g);
    }
    /// LAB ONLY (J615-GPU-DIFF T6): FirmwareData +0x51b4 (the 26B123 scheduler word).
    pub(crate) fn lab_set_request(&mut self, value: u32) -> Result {
        self.objects[CONTROL_REGION].u32(0x51b4, value)?;
        agx_memory::publish();
        Ok(())
    }
    /// LAB ONLY (J615-GPU-DIFF T6): FirmwareData tally/phase words of the 26B123 layout
    /// (djdev/g16-272 V26B123 FirmwareData: generation +0x5180, phase +0x5190).
    pub(crate) fn lab_tally_phase(&mut self) -> Result<[u32; 2]> {
        Ok([self.objects[CONTROL_REGION].read_u32(0x5180)?, self.objects[CONTROL_REGION].read_u32(0x5190)?])
    }
    /// LAB ONLY (J615-GPU3 T2): the 27.2 command-handler installation request word.
    pub(crate) fn lab272_request(&mut self) -> Result<u32> {
        self.objects[CONTROL_REGION].read_u32(0x51b4)
    }
    /// LAB ONLY (J615-GPU3 T2): status words after READY.
    pub(crate) fn lab272_words(&mut self, dev: &driver::AsahiDrmDevice, tag: &str) -> Result {
        let st = storage::DEVICE_CONTROL * 2;
        let flags: [u32; 8] = [0, 4, 8, 0xc, 0x10, 0x14, 0x18, 0x1c].map(|o| self.objects[RUNTIME_FLAGS].read_u32(o).unwrap_or(0xdead));
        let dc = [0, 0x10, 0x20].map(|o| self.objects[st].read_u32(o).unwrap_or(0xdead));
        let cq = [0, 0x10, 0x20].map(|o| self.objects[16].read_u32(o).unwrap_or(0xdead));
        let req = self.objects[CONTROL_REGION].read_u32(0x51b4)?;
        let gen = self.objects[CONTROL_REGION].read_u32(0xedc8)?;
        dev_info!(dev.as_ref(), "M3 LAB T2 {}: flags {:x?} devctl {:x?} compute8 {:x?} +0x51b4={} consumed-gen={}\n",
            tag, flags, dc, cq, req, gen);
        Ok(())
    }

    pub(crate) fn control_done(&mut self, next: u32) -> Result<bool> {
        Ok(self.objects[storage::DEVICE_CONTROL*2].read_u32(0)? == next && self.objects[storage::DEVICE_CONTROL*2].read_u32(0x10)? == next)
    }
    pub(crate) fn drain(&mut self, dev: &driver::AsahiDrmDevice) -> Result {
        if self.profile == super::m3_profile::Profile::Extended {
            return self.drain_extended(dev);
        }
        // Event, trace, stats and six independent firmware log rings.
        for (state, ring, size, count, channels) in [(storage::EVENT*2,storage::EVENT*2+1,0x38,256,1),
            (storage::TRACE*2,storage::TRACE*2+1,0x38,512,1),
            (storage::STATS*2,storage::STATS*2+1,0x40,256,1),
            (storage::FIRMWARE_LOG*2,storage::FIRMWARE_LOG*2+1,init::fwlog::ENTRY_SIZE,init::fwlog::SLOTS,init::fwlog::CHANNELS)] {
            for channel in 0..channels {
                let base = channel * 0x30;
                let mut r = self.objects[state].read_u32(base)? as usize;
                let w = self.objects[state].read_u32(base+0x20)? as usize;
                if r >= count || w >= count { return Err(EIO); }
                let previous_read = r;
                while r != w {
                    if (state==storage::TRACE*2 && self.completed_events<4) || state==storage::FIRMWARE_LOG*2 {
                        let mut raw=[0u8;0xd8];
                        self.objects[ring].read((channel*count+r)*size,&mut raw[..size])?;
                        dev_info!(dev.as_ref(),"M3 fw-channel {} {:02x?}\n",state,&raw[..size]);
                        if state == storage::FIRMWARE_LOG*2 && self.objects[ring].read_u32((channel*count+r)*size)? == 2 {
                            let index = self.objects[ring].read_u64((channel*count+r)*size+8)?;
                            let offset = init::fwlog::payload_offset(channel,index).map_err(|_| EIO)?;
                            let mut payload = [0u8;init::fwlog::PAYLOAD_SIZE];
                            self.objects[FWLOG_PAYLOAD].read(offset,&mut payload)?;
                            dev_info!(dev.as_ref(),"M3 fwlog payload {} {:02x?}\n",channel,payload);
                        }
                    }
                    if state == storage::EVENT*2 {
                        let kind = self.objects[ring].read_u32(r*size)?;
                        if kind == 1 {
                            let flags=self.objects[ring].read_u64(r*size+4)?;
                            self.completed_events+=u64::from((flags&7).count_ones());
                        }
                        if kind == 0 || kind == 4 {
                            let mut raw=[0u8;0x38];self.objects[ring].read(r*size,&mut raw)?;
                            dev_err!(dev.as_ref(), "M3 firmware error event {} bytes={:02x?}\n", kind,raw);
                            return Err(EIO);
                        }
                    }
                    r = (r+1) % count;
                }
                // Publish actual consumption only, as RxChannel::get does.
                // Empty polls need no write to firmware's shared state line.
                if r != previous_read { self.objects[state].u32(base, r as u32)?; }
            }
        }
        Ok(())
    }
    fn drain_extended(&mut self, dev: &driver::AsahiDrmDevice) -> Result {
        use super::m3_channel_format as format;
        // Snapshot each producer once. New arrivals remain for the next drain;
        // a corrupt cursor is rejected before reading its ring allocation.
        for (channel, capacity, threads) in [(storage::FIRMWARE_LOG, 256, 9),
            (storage::EVENT, 256, 1), (storage::TRACE, 512, 1), (storage::STATS, 256, 1)] {
            let state = channel * 2;
            for thread in 0..threads {
                let at = thread * 0x30;
                let mut read = self.objects[state].read_u32(at)?;
                let write = self.objects[state].read_u32(at + 0x20)?;
                if read >= capacity || write >= capacity { return Err(EIO); }
                let before = read;
                while read != write {
                    let offset = (thread * capacity as usize + read as usize) * format::RECEIVE_BYTES;
                    let mut record = [0; format::RECEIVE_BYTES];
                    self.objects[state + 1].read(offset, &mut record)?;
                    let kind = u32::from_le_bytes(record[..4].try_into().map_err(|_| EIO)?);
                    if channel == storage::FIRMWARE_LOG {
                        let slot = u32::from_le_bytes(record[8..12].try_into().map_err(|_| EIO)?);
                        let payload = format::payload_offset(thread, slot).map_err(|_| EIO)?;
                        if crate::debug::debug_enabled(crate::debug::DebugFlags::KTraceCh) {
                            let mut text = [0; 200];
                            self.objects[FWLOG_PAYLOAD].read(payload + 0x10, &mut text)?;
                            let len = text.iter().position(|value| *value == 0).unwrap_or(text.len());
                            dev_info!(dev.as_ref(), "M3 firmware log[{}]: {}\n", thread,
                                core::str::from_utf8(&text[..len]).unwrap_or("<non-UTF8>"));
                        }
                    } else if channel == storage::EVENT {
                        if kind != 1 {
                            dev_err!(dev.as_ref(), "M3 firmware event {}: {:02x?}\n", kind, record);
                            return Err(EIO);
                        }
                        let flags = u32::from_le_bytes(record[4..8].try_into().map_err(|_| EIO)?);
                        self.completed_events = self.completed_events.saturating_add((flags & 7).count_ones().into());
                    } else if channel == storage::TRACE && super::m3_params::lab272() & 0x1_0000_0000_0000 != 0 {
                        // LAB T7l2: PM thread-3 0x20b/0x20c pairs are counted + histogrammed by
                        // argument words (first 8 printed); every other record printed compactly.
                        let w = |o: usize| u32::from_le_bytes(record[o..o + 4].try_into().unwrap_or([0; 4]));
                        let ts = u64::from_le_bytes(record[4..12].try_into().unwrap_or([0; 8]));
                        let id = w(0x2c);
                        self.lab_trace_seen = self.lab_trace_seen.wrapping_add(1);
                        let words: [u32; 16] = core::array::from_fn(|i| w(8 + i * 4));
                        let pm = id >> 24 == 3 && (id & 0xffff == 0x20b || id & 0xffff == 0x20c);
                        if pm {
                            let key = [id, w(0xc), w(0x14), w(0x1c), w(0x24)];
                            let mut hit = false;
                            for e in self.lab_pm_hist.iter_mut() {
                                if e.0 == key { e.1 += 1; e.2 = ts; hit = true; break; }
                            }
                            if !hit && self.lab_pm_hist.len() < 16 { let _ = self.lab_pm_hist.push((key, 1, ts, ts), GFP_KERNEL); }
                            self.lab_pm_count += 1;
                        }
                        if (!pm || self.lab_pm_count <= 8) && self.lab_trace_printed < 4000 {
                            self.lab_trace_printed += 1;
                            dev_info!(dev.as_ref(), "M3 LAB T7l tr #{} ts {:#x} id {:#x} ph {:#x} w {:x?}\n",
                                self.lab_trace_seen, ts, id, w(0x30), words);
                        }
                    } else if (channel == storage::TRACE && kind != 5)
                        || (channel == storage::STATS && kind == 0x16) {
                        dev_err!(dev.as_ref(), "M3 firmware channel {} record {}: {:02x?}\n", channel, kind, record);
                        return Err(EIO);
                    }
                    read = (read + 1) % capacity;
                }
                if read != before { self.objects[state].u32(at, read)?; }
            }
        }
        agx_memory::publish();
        Ok(())
    }

}

/// All extended initialization owners, retained as one construction transaction.
/// Nothing is published to RTKit by this constructor. A failed allocation drops
/// its mappings before backing storage and leaves no root visible to firmware.
pub(crate) struct ExtendedStorage {
    pub(crate) objects: KVec<Buffer>,
    pub(crate) iomaps: KVec<mmu::KernelMapping>,
    pub(crate) descriptors: KVec<u8>,
    pub(crate) maximum_khz: u32,
}

impl ExtendedStorage {
    /// LAB ONLY (J615-GPU3 T2, never upstream): readback of the 26B123-moved words and the
    /// `m3_lab272` record variants (see m3_params). Runs before the root is published.
    fn lab272(dev: &driver::AsahiDrmDevice, uat: &mmu::Uat, objects: &mut KVec<Buffer>,
        iomaps: &mut KVec<mmu::KernelMapping>, bases: super::m3_mmio_26::RegisterBases, states: u32) -> Result {
        use super::{m3_init_26 as plan, m3_channel_format as format, m3_mmio_26 as io};
        let mode = super::m3_params::lab272();
        if mode & 0x100000 != 0 {
            // T2f: the 16 known 26.6.2 register blocks, mapped at their 27.2 register-map
            // positions (G16 26B123 renumbering); every other position stays empty.
            let mut mapped = 0;
            for position in 0..60usize {
                // T6b R1 (djdev/g16-272 1e22d276): 26B123 leaves the protected power-transition
                // block (SGX+0xe00000) empty; the firmware maps it itself during InitData.
                if mode & 0x20_0000_0000 != 0 && position == 40 {
                    dev_info!(dev.as_ref(), "M3 LAB T6b R1: 27.2 position 40 (SGX+0xe00000) left EMPTY\n");
                    continue;
                }
                let Some(logical) = io::lab_logical_27(position) else { continue };
                let Some(item) = io::area_any(logical, bases).map_err(|_| EINVAL)? else { continue };
                let address = 0xffff_fc23_0000_0000u64 + position as u64 * 0x10_0000;
                let access = if item.writable() { prot::PROT_FW_MMIO_RW } else { prot::PROT_FW_MMIO_RO };
                for (physical, bytes, offset) in item.banks() {
                    if bytes == 0 { continue; }
                    let mapping = uat.kernel_vm().map_io_m3(address + offset as u64,
                        physical.try_into()?, bytes, access)?;
                    iomaps.push(mapping, GFP_KERNEL)?;
                }
                let mut record = [0u8; io::RECORD_BYTES];
                io::lab_record(item, address, &mut record).map_err(|_| EINVAL)?;
                objects[HARDWARE_DATA].write(io::TABLE_OFFSET + position * io::RECORD_BYTES, &record)?;
                let rw = if item.writable() { "rw" } else { "ro" };
                dev_info!(dev.as_ref(), "M3 LAB T2f: 27.2 position {} <- 26.6.2 slot {}: PA {:#x} +{:#x} at {:#x} {}\n",
                    position, logical, item.physical, item.bytes, address, rw);
                mapped += 1;
            }
            if mode & 0x400_0000_0000 != 0 && super::m3_params::lab272_ptd() != 0 {
                // T6g: G16 logical slot 15 = the AON PTD (J713 aon-ptd, ptd,v1, 0x24000 RO); the
                // G15 26.6.2 map leaves it empty. PA from this Mac's ADT (m3_lab272_ptd).
                let pa = super::m3_params::lab272_ptd();
                let bytes = super::m3_params::lab272_ptd_bytes() as usize;
                if pa == 0 || pa & 0x3fff != 0 || bytes == 0 || bytes > 0x100000 { return Err(EINVAL); }
                let item = io::lab_abs_area(pa, bytes, false);
                let address = 0xffff_fc23_0000_0000u64 + 15 * 0x10_0000;
                for (physical, b, off) in item.banks() {
                    if b == 0 { continue; }
                    let mapping = uat.kernel_vm().map_io_m3(address + off as u64,
                        physical.try_into()?, b, prot::PROT_FW_MMIO_RO)?;
                    iomaps.push(mapping, GFP_KERNEL)?;
                }
                let mut record = [0u8; io::RECORD_BYTES];
                io::lab_record(item, address, &mut record).map_err(|_| EINVAL)?;
                objects[HARDWARE_DATA].write(io::TABLE_OFFSET + 15 * io::RECORD_BYTES, &record)?;
                dev_info!(dev.as_ref(), "M3 LAB T6g: 27.2 position 15 <- AON PTD PA {:#x} +{:#x} at {:#x} ro (G16 slot 15, empty in G15 26.6.2)\n",
                    pa, bytes, address);
                mapped += 1;
            }
            // T6b R2/R4: the G16 blocks the G15 26.6.2 map lacks, at their 26B123 positions:
            // logical 22 GFXCAXI2AF (SGX+0x1000000, 0x8000) keeps 22; logical 41 (SGX+0xe1f800,
            // 0x4000) moves to 46.
            for (bit, position, offset, bytes) in [(0x40_0000_0000u64, 22usize, 0x100_0000u64, 0x8000usize),
                (0x80_0000_0000, 46, 0xe1_f800, 0x4000)] {
                if mode & bit == 0 { continue; }
                let item = io::lab_sgx_area(bases, offset, bytes);
                let address = 0xffff_fc23_0000_0000u64 + position as u64 * 0x10_0000;
                for (physical, b, off) in item.banks() {
                    if b == 0 { continue; }
                    let mapping = uat.kernel_vm().map_io_m3(address + off as u64,
                        physical.try_into()?, b, prot::PROT_FW_MMIO_RW)?;
                    iomaps.push(mapping, GFP_KERNEL)?;
                }
                let mut record = [0u8; io::RECORD_BYTES];
                io::lab_record(item, address, &mut record).map_err(|_| EINVAL)?;
                objects[HARDWARE_DATA].write(io::TABLE_OFFSET + position * io::RECORD_BYTES, &record)?;
                dev_info!(dev.as_ref(), "M3 LAB T6b: 27.2 position {} <- SGX+{:#x} (PA {:#x} +{:#x}) at {:#x} rw (G16 map, absent in G15 26.6.2)\n",
                    position, offset, item.physical, bytes, address + item.page_offset() as u64);
                mapped += 1;
            }
            dev_info!(dev.as_ref(), "M3 LAB T2f: {} register blocks mapped at 27.2 positions\n", mapped);
        }
        if mode & 0x200000 != 0 {
            // T2h (Dj seq 2161, djdev/g16-272-re-c1 9d1e6c41): on 26B123 HW data +0xfa0 names the
            // FenderRegsScratchRam window (logical slot 32 = SGX+0xd60000, 27.2 position 37), which
            // the firmware saves/restores across Fender power-down; +0xfa8 stays 0.
            let at = io::TABLE_OFFSET + 37 * io::RECORD_BYTES;
            let pa = objects[HARDWARE_DATA].read_u64(at)?;
            let va = objects[HARDWARE_DATA].read_u64(at + 8)?;
            if pa != bases.gpu + 0xd60000 || mode & 0x100000 == 0 { return Err(EINVAL); }
            let old = objects[HARDWARE_DATA].read_u64(0xfa0)?;
            objects[HARDWARE_DATA].u64(0xfa0, va)?;
            objects[HARDWARE_DATA].u64(0xfa8, 0)?;
            dev_info!(dev.as_ref(), "M3 LAB T2h: main+0xfa0 = ScratchRam window {:#x} (PA {:#x}; was retention {:#x}), +0xfa8 = 0\n", va, pa, old);
        }
        if mode & 0x400000 != 0 {
            // T2h: the 26B123 Globals words the M4 Pro writes (djdev/g16-272-re-c1 globals_policy).
            for (at, value) in [(0x38usize, 1u32), (0x9dc, 50), (0xe0c, 250)] {
                let old = objects[GLOBALS].read_u32(at)?;
                objects[GLOBALS].u32(at, value)?;
                dev_info!(dev.as_ref(), "M3 LAB T2h: Globals +{:#x}: {} -> {}\n", at, old, value);
            }
        }
        if mode & 0x800000 != 0 {
            // T2h: never power the GPU off when idle (djdev/g16-272-re-c1 IDLE_OFF_KEEP_POWERED_MS
            // at 26B123 Globals 0x9c0 = 25G83/26.6.2 0x9bc + 4).
            let old = objects[GLOBALS].read_u32(0x9c0)?;
            objects[GLOBALS].u32(0x9c0, 0x1000_0000)?;
            dev_info!(dev.as_ref(), "M3 LAB T2h: Globals +0x9c0 idle power-off delay {} -> 0x10000000 ms\n", old);
        }
        if mode & 0x100_0000 != 0 {
            // T3 (Dj djdev/g16-272-wip-s1 0f4bda30): 26B123 inserts four u32s at the performance
            // object (POWER_PERFORMANCE) +0x9c; +0xa4 is the power-up target state. Zero = the
            // power-up kick returns at once and the register restore runs on an unpowered GPU.
            for at in [0x9cusize, 0xa0, 0xa4, 0xa8] {
                let old = objects[plan::PERFORMANCE_CONTROL].read_u32(at)?;
                objects[plan::PERFORMANCE_CONTROL].u32(at, 1)?;
                dev_info!(dev.as_ref(), "M3 LAB T3: perf +{:#x} power-up target word {} -> 1\n", at, old);
            }
        }
        {
            // T6 readback (J615-GPU-DIFF): the 26B123 words djdev/g16-272 923d1ec2 writes that no
            // earlier G15G run wrote, before any T6 write.
            let g = objects[GLOBALS].read_u32(0x7f0)?;
            let mut pw = [0u32; 5];
            for (slot, at) in pw.iter_mut().zip([0x44usize, 0x84, 0x2b74, 0x2f34, 0x6ac8]) {
                *slot = objects[plan::PERFORMANCE_CONTROL].read_u32(at)?;
            }
            let mut ps = [0u32; 6];
            for (slot, at) in ps.iter_mut().zip([0x29e4usize, 0x29f0, 0x29f8, 0x2b48, 0x2bbc, 0x2c10]) {
                *slot = objects[plan::PERFORMANCE_CONTROL].read_u32(at)?;
            }
            dev_info!(dev.as_ref(), "M3 LAB T6 D8 before: perf filter +0x29e4={:#x} +0x29f0={:#x} +0x29f8={:#x} period +0x2b48={:#x} +0x2bbc={:#x} +0x2c10={:#x} (G16 26B123: n*4, (n-1)/n, 1/n, us, us f32, us)\n",
                ps[0], ps[1], ps[2], ps[3], ps[4], ps[5]);
            let rt = objects[RUNTIME_POINTERS].read_u64(0x2c8)?;
            let fa0 = objects[HARDWARE_DATA].read_u64(0xfa0)?;
            let fa8 = objects[HARDWARE_DATA].read_u64(0xfa8)?;
            dev_info!(dev.as_ref(), "M3 LAB T6 before: Globals +0x7f0={} perf +0x44={} +0x84={} +0x2b74={} +0x2f34={} +0x6ac8={} runtime+0x2c8={:#x} main+0xfa0={:#x} +0xfa8={:#x} retention obj {:#x} size {:#x}\n",
                g, pw[0], pw[1], pw[2], pw[3], pw[4], rt, fa0, fa8, objects[plan::RETENTION_STATE].va(), objects[plan::RETENTION_STATE].size());
        }
        if mode & 0x2_0000_0000 != 0 {
            // T6 W1: Globals (region C) +0x7f0 = 1, as macOS 27.2's InitData on the J773g
            // (djdev/g16-272 22bda922 globals_policy).
            objects[GLOBALS].u32(0x7f0, 1)?;
            dev_info!(dev.as_ref(), "M3 LAB T6 W1: Globals +0x7f0 = 1\n");
        }
        if mode & 0x4_0000_0000 != 0 {
            // T6 W2: the 26B123 power-config words macOS 27.2 sets (djdev/g16-272 22bda922
            // power_policy tail); a word the G15 image already fills keeps its value.
            for (at, value) in [(0x44usize, 12u32), (0x84, 1), (0x2b74, 50), (0x2f34, 1), (0x6ac8, 1)] {
                let old = objects[plan::PERFORMANCE_CONTROL].read_u32(at)?;
                if old == 0 { objects[plan::PERFORMANCE_CONTROL].u32(at, value)?; }
                dev_info!(dev.as_ref(), "M3 LAB T6 W2: perf +{:#x}: {} -> {}\n", at, old,
                    objects[plan::PERFORMANCE_CONTROL].read_u32(at)?);
            }
        }
        if mode & 0x800_0000_0000 != 0 {
            // LAB T7b (J615-GPU-PWR, t-6750 bypass condition 3): POWER_PERFORMANCE +0x38 nonzero.
            let old = objects[plan::PERFORMANCE_CONTROL].read_u32(0x38)?;
            objects[plan::PERFORMANCE_CONTROL].u32(0x38, 1)?;
            dev_info!(dev.as_ref(), "M3 LAB T7b: perf +0x38: {} -> 1\n", old);
        }
        if mode & 0x1_0000_0000_0000 != 0 {
            // LAB T7l (J615-GPU-PWR3, t-6762 first lever): the existing binary trace ring
            // (Runtime +0x1e0 state / +0x1e8 ring, 512 x 0x48) is already wired; select the
            // scheduler/PM/RTKit-callback flows in the shared flags +0x00 debug mask before the
            // root. Logging input only; drained by drain_extended (T7l prints each record).
            let old = objects[RUNTIME_FLAGS].read_u32(0)?;
            objects[RUNTIME_FLAGS].u32(0, old | 0x26)?;
            dev_info!(dev.as_ref(), "M3 LAB T7l: flags +0x00 debug mask {:#x} -> {:#x}; rt+0x1e0={:#x} rt+0x1e8={:#x} state va {:#x} ring va {:#x}\n",
                old, old | 0x26, objects[RUNTIME_POINTERS].read_u64(0x1e0)?, objects[RUNTIME_POINTERS].read_u64(0x1e8)?,
                objects[storage::TRACE * 2].va(), objects[storage::TRACE * 2 + 1].va());
        }
        if mode & 0x4_0000_0000_0000 != 0 {
            // LAB T7o (J615-GPU-PWR4, t-6767 cadence A/B, DIAGNOSTIC choice, never upstream):
            // a nonzero alarm retry interval (ms, mode bits 52..55) in the cached P +0x62f8 and
            // its C +0x53c source. Mask, thresholds, hysteresis and floor are left as built.
            let ms = ((mode >> 52) & 0xf) as u32;
            if ms == 0 { return Err(EINVAL); }
            let pf = plan::PERFORMANCE_CONTROL;
            let (op, oc) = (objects[pf].read_u32(0x62f8)?, objects[GLOBALS_POWER].read_u32(0x53c)?);
            objects[pf].u32(0x62f8, ms)?;
            objects[GLOBALS_POWER].u32(0x53c, ms)?;
            dev_info!(dev.as_ref(), "M3 LAB T7o: alarm retry interval P+0x62f8 {} -> {}, C+0x53c {} -> {} ms (C+0x4ec {}, P+0x62b4 {}, root+0xb8 {:#x} C va {:#x})\n",
                op, objects[pf].read_u32(0x62f8)?, oc, objects[GLOBALS_POWER].read_u32(0x53c)?,
                objects[GLOBALS_POWER].read_u32(0x4ec)?, objects[pf].read_u32(0x62b4)?,
                objects[storage::ROOT].read_u64(0xb8)?, objects[GLOBALS_POWER].va());
        }
        if mode & 0x8_0000_0000_0000 != 0 {
            // LAB T7q (J615-GPU-PWR4): the 16 target-indexed alarm thresholds (C +0x4fc.., cached
            // P +0x62b8.., centi-degrees) from this Mac's ADT sgx gpu-fast-die0-alarm-threshold
            // (degrees C, mode bits 56..63 for the lab; production reads it from the DT/ADT).
            // Retry interval, hysteresis, floor untouched unless T7o is also set.
            let t = ((mode >> 56) & 0xff) as u32;
            if !(40..=120).contains(&t) { return Err(EINVAL); }
            let pf = plan::PERFORMANCE_CONTROL;
            for i in 0..16 {
                objects[pf].u32(0x62b8 + 4 * i, t * 100)?;
                objects[GLOBALS_POWER].u32(0x4fc + 4 * i, t * 100)?;
            }
            dev_info!(dev.as_ref(), "M3 LAB T7q: alarm thresholds P+0x62b8.. and C+0x4fc.. = {} (x16), P+0x62f8 {}, P+0x62b0 {}, P+0x62b4 {}\n",
                objects[pf].read_u32(0x62b8)?, objects[pf].read_u32(0x62f8)?, objects[pf].read_u32(0x62b0)?, objects[pf].read_u32(0x62b4)?);
        }
        {
            // LAB T7s readback: C limiter words carried from the built image, and the P caches.
            let pf = plan::PERFORMANCE_CONTROL;
            let c = &mut objects[GLOBALS_POWER];
            dev_info!(dev.as_ref(), "M3 LAB T7s: C +0x10 {} +0x1c {} +0x20 {} +0xc8 {} +0xcc {} +0x12c {} +0x14c {} +0x4f8 {}\n",
                c.read_u32(0x10)?, c.read_u32(0x1c)?, c.read_u32(0x20)?, c.read_u32(0xc8)?, c.read_u32(0xcc)?,
                c.read_u32(0x12c)?, c.read_u32(0x14c)?, c.read_u32(0x4f8)?);
            let p = &mut objects[pf];
            dev_info!(dev.as_ref(), "M3 LAB T7s: P +0x2278 {:#x} +0x2280 {} +0x22d4 {} +0xacc {} +0x28e8 {} +0x28f0 {} +0x2a1c {} +0x2a20 {} +0x62b4 {}\n",
                p.read_u32(0x2278)?, p.read_u32(0x2280)?, p.read_u32(0x22d4)?, p.read_u32(0xacc)?, p.read_u32(0x28e8)?,
                p.read_u32(0x28f0)?, p.read_u32(0x2a1c)?, p.read_u32(0x2a20)?, p.read_u32(0x62b4)?);
        }
        if super::m3_params::lab272_floor() != 0 {
            // LAB T7r (J615-GPU-PWR5, t-6770): no machine source exists for the DPE alarm block,
            // so keep that alarm OFF: its service floor (performance-state index, P +0x62b4 and
            // its C +0x4f8 source) = the DT perf-state count, i.e. above every state. Thresholds,
            // hysteresis and retry interval stay as built (zero) unless T7o/T7q are also set.
            if states == 0 { return Err(EINVAL); }
            let pf = plan::PERFORMANCE_CONTROL;
            let (op, oc) = (objects[pf].read_u32(0x62b4)?, objects[GLOBALS_POWER].read_u32(0x4f8)?);
            objects[pf].u32(0x62b4, states)?;
            objects[GLOBALS_POWER].u32(0x4f8, states)?;
            dev_info!(dev.as_ref(), "M3 LAB T7r: DPE alarm floor P+0x62b4 {} -> {}, C+0x4f8 {} -> {} (DT perf states {}); P+0x62b8 {} P+0x62f8 {} P+0x62b0 {}\n",
                op, objects[pf].read_u32(0x62b4)?, oc, objects[GLOBALS_POWER].read_u32(0x4f8)?, states,
                objects[pf].read_u32(0x62b8)?, objects[pf].read_u32(0x62f8)?, objects[pf].read_u32(0x62b0)?);
        }
        if mode & 0x8_0000_0000 != 0 {
            // T6 W3 (djdev/g16-272 3c520872): HW data +0xfa0 = no retention pointer, +0xfa8 = the
            // crash copy buffer size 0x8000, and the RETENTION object becomes the table at
            // Runtime +0x2c8 (NULL until now). Excludes T2h's +0xfa0 window (bit 0x200000).
            if mode & 0x200000 != 0 { return Err(EINVAL); }
            let va = objects[plan::RETENTION_STATE].va();
            objects[RUNTIME_POINTERS].u64(0x2c8, va)?;
            objects[HARDWARE_DATA].u64(0xfa0, 0)?;
            objects[HARDWARE_DATA].u64(0xfa8, 0x8000)?;
            dev_info!(dev.as_ref(), "M3 LAB T6 W3: runtime+0x2c8 = retention {:#x}, main+0xfa0 = 0, +0xfa8 = 0x8000\n", va);
        }
        {
            // T3 readback: the limiter words of Dj dd97ef66 at their 26B123 positions.
            let p = &mut objects[plan::PERFORMANCE_CONTROL];
            let mut w = [0u32; 12];
            for (slot, at) in w.iter_mut().zip([0xa80usize, 0xa8c, 0xa94, 0xa9c, 0xaa8, 0xaac, 0xad8, 0xae0, 0x9c, 0xa0, 0xa4, 0xa8]) {
                *slot = p.read_u32(at)?;
            }
            dev_info!(dev.as_ref(), "M3 LAB T3: perf limiter +0xa80={:#x} +0xa8c={:#x} +0xa94={:#x} +0xa9c={:#x} +0xaa8={:#x} +0xaac={:#x} +0xad8={:#x} +0xae0={:#x}; +0x9c..+0xa8 = {} {} {} {}\n",
                w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
        }
        {
            let rt = objects[RUNTIME_POINTERS].read_u64(0x479)?;
            let rt_old = objects[RUNTIME_POINTERS].read_u64(0x469)?;
            let c0 = objects[CONTROL_REGION].read_u64(0x5168)?;
            let c1 = objects[CONTROL_REGION].read_u64(0x5170)?;
            let c2 = objects[CONTROL_REGION].read_u32(0x51b4)?;
            let r = objects[HARDWARE_DATA].read_u64(0xfa0)?;
            let t = objects[plan::PERFORMANCE_CONTROL].read_u64(0x3b98)?;
            dev_info!(dev.as_ref(), "M3 LAB T2 mode={:#x}: runtime+0x479={:#x} (+0x469={:#x}) fwdata+0x5168={:#x} +0x5170={:#x} +0x51b4={} main+0xfa0={:#x} perf+0x3b98={:#x}\n",
                mode, rt, rt_old, c0, c1, c2, r, t);
            dev_info!(dev.as_ref(), "M3 LAB T2: owners perf={:#x} retention={:#x} sensor={:#x} fwctl-state={:#x} fwctl-ring={:#x}\n",
                objects[plan::PERFORMANCE_CONTROL].va(), objects[plan::RETENTION_STATE].va(),
                objects[plan::SENSOR_VALUE].va(), objects[storage::FW_CONTROL_STATE].va(),
                objects[storage::FW_CONTROL_RING].va());
        }
        if mode & 0x2 != 0 {
            // Satya's G14 27.2 root: both idle-policy records pre-encoded at device-control ring
            // slots 0 (keep powered) and 1 (allow off); the producer stays 0.
            let mut records = [0u8; 2 * format::CONTROL_BYTES];
            for (index, record) in records.chunks_exact_mut(format::CONTROL_BYTES).enumerate() {
                format::Action::Idle { enabled: index == 1 }.encode(record).map_err(|_| EINVAL)?;
            }
            objects[storage::DEVICE_CONTROL * 2 + 1].write(0, &records)?;
            dev_info!(dev.as_ref(), "M3 LAB T2: idle-policy records pre-encoded at device-control slots 0/1, producer 0\n");
        }
        if mode & 0x4 != 0 {
            // Satya's G14 27.2 boot queue, named at index 0 of the compute submission ring of
            // priority group 2 (channel 3 * 2 + 2 = 8), ring producer 0 (never published here).
            let base = 0xffff_fc21_0000_0000u64 + 60 * 0x10_0000;
            let sizes = [0x2cc0usize, 0x2860, 0x2860, 0x40, 0x18];
            let first = objects.len();
            for (k, size) in sizes.iter().enumerate() {
                let b = Buffer::at(dev, uat.kernel_vm(), None, Some(base + k as u64 * 0x10_0000), *size, false)?;
                objects.push(b, GFP_KERNEL)?;
            }
            let [queue, positions, pointers, scheduler, stamps] =
                [0, 1, 2, 3, 4].map(|k| objects[first + k].va());
            objects[first + 4].u64(8, stamps)?;
            {
                let ctx = &mut objects[first + 3];
                ctx.write(0, &u16::MAX.to_le_bytes())?;
                ctx.write(5, &[1])?;
                ctx.write(0x27, &[0xff])?;
            }
            let row = crate::fw::workqueue::raw::PRIORITY[2];
            let q = &mut objects[first];
            for (offset, value) in [(0, positions), (8, pointers), (0x10, stamps), (0x18, queue + 0x90), (0x7c, scheduler)] {
                q.u64(offset, value)?;
            }
            for offset in [0x2c, 0x4c, 0x50] {
                q.u32(offset, u32::MAX)?;
            }
            q.u32(0x30, row.0)?;
            q.u32(0x34, row.1)?;
            q.u64(0x38, row.2.0)?;
            q.u32(0x40, row.3)?;
            q.u32(0x44, row.4)?;
            q.u32(0x48, u32::MAX)?;
            objects[first + 1].u32(0x50, 0x500)?;
            let mut entry = [0u8; 0x18];
            entry[8..16].copy_from_slice(&queue.to_le_bytes());
            entry[16..20].copy_from_slice(&2u32.to_le_bytes());
            entry[20..22].copy_from_slice(&1u16.to_le_bytes());
            entry[22] = 0;
            entry[23] = 1;
            objects[8 * 2 + 1].write(0, &entry)?;
            dev_info!(dev.as_ref(), "M3 LAB T2: boot queue {:#x} (positions {:#x}, pointers {:#x}, timestamp queue {:#x} at +0x10, scheduler {:#x}) named by compute ring 8 entry 0 ({:#x}), producer 0\n",
                queue, positions, pointers, stamps, scheduler, objects[8 * 2 + 1].va());
        }
        if mode & 0x40000 != 0 {
            // macOS 27.2 hands the firmware a 0x8000 host log buffer on the crash-log endpoint
            // (djdev/g16-272-wip g16/hw.rs start_27_2::MSG_LOG_BUFFER; coredump-copy-buffer size).
            let at = 0xffff_fc21_0000_0000u64 + 68 * 0x10_0000;
            let b = Buffer::at(dev, uat.kernel_vm(), None, Some(at), 0x8000, false)?;
            super::m3_params::LAB_LOGBUF_VA.store(b.va(), core::sync::atomic::Ordering::Relaxed);
            dev_info!(dev.as_ref(), "M3 LAB T2: host log buffer {:#x} (0x8000)\n", b.va());
            objects.push(b, GFP_KERNEL)?;
        }
        let decoy = super::m3_params::lab272_decoy();
        if decoy != 0 {
            let (tag, offset) = (decoy >> 16, (decoy & 0xffff) as usize);
            let index = match tag { 1 => RUNTIME_POINTERS, 2 => storage::ROOT, _ => return Err(EINVAL) };
            let at = 0xffff_fc21_0000_0000u64 + 66 * 0x10_0000;
            let mut b = Buffer::at(dev, uat.kernel_vm(), None, Some(at), 0x4000, false)?;
            if mode & 0x40 != 0 {
                for o in (0..0x4000usize).step_by(8) {
                    b.u64(o, 0xffff_fc2e_0000_0000 | (3 << 24) | ((o as u64) << 8))?;
                }
            }
            let old = objects[index].read_u64(offset)?;
            objects[index].u64(offset, b.va())?;
            let kind = if mode & 0x40 != 0 { "poisoned tag 3" } else { "zero" };
            dev_info!(dev.as_ref(), "M3 LAB T2: decoy {:#x} (0x4000, {}) at object {} (tag {}) +{:#x} (was {:#x})\n",
                b.va(), kind, index, tag, offset, old);
            objects.push(b, GFP_KERNEL)?;
        }
        // Unique unmapped poison: 0xffff_fc2e_0000_0000 | tag << 24 | offset << 8.
        for (bit, tag, index) in [(0x8u64, 1u64, RUNTIME_POINTERS), (0x10, 2, storage::ROOT),
            (0x100, 4, REGION_A), (0x200, 5, GLOBALS_POWER), (0x400, 6, plan::DYNAMIC_STATE),
            (0x800, 7, GLOBALS), (0x1000, 8, CONTROL_REGION), (0x2000, 9, HARDWARE_DATA),
            (0x4000, 10, plan::PERFORMANCE_CONTROL), (0x8000, 11, UNKNOWN_PAIR),
            (0x10000, 12, storage::UNKNOWN_C0), (0x10000, 13, storage::UNKNOWN_C1),
            (0x10000, 14, storage::UNKNOWN_C3), (0x20000, 15, plan::RECOVERY_ACTIVITY)] {
            if mode & bit == 0 { continue; }
            let size = plan::allocation(index).map_err(|_| EINVAL)?.size;
            let mut count = 0;
            for offset in (0..size & !7).step_by(8) {
                if objects[index].read_u64(offset)? != 0 { continue; }
                objects[index].u64(offset, 0xffff_fc2e_0000_0000 | (tag << 24) | ((offset as u64) << 8))?;
                count += 1;
            }
            dev_info!(dev.as_ref(), "M3 LAB T2: poisoned {} zero qwords of object {} (tag {}): VA 0xfffffc2e{:02x}<off:04x>00 (offset < 0x10000)\n",
                count, index, tag, tag);
        }
        Ok(())
    }
    pub(crate) fn new(
        dev: &driver::AsahiDrmDevice,
        uat: &mmu::Uat,
        pwr: &super::hw::PwrConfig,
        sram_uv: &[u32],
        bases: super::m3_mmio_26::RegisterBases,
    ) -> Result<Self> {
        use super::{m3_init_26 as plan, m3_mmio_26 as io};
        let mut objects = KVec::new();
        for index in 0..plan::COUNT {
            let entry = plan::allocation(index).map_err(|_| EINVAL)?;
            let alias = match index {
                plan::GLOBAL_POOL => Some((uat.kernel_lower_vm(), 0x70_0000_0000)),
                plan::GLOBAL_PARAMETERS => Some((uat.kernel_lower_vm(), 0x70_0000_8000)),
                _ => None,
            };
            let object = if plan::cached(index) {
                Buffer::at_prot(dev, uat.kernel_vm(), alias, Some(entry.address), entry.size,
                    prot::PROT_FW_PRIV_RW, prot::PROT_GPU_SHARED_RW)?
            } else {
                Buffer::at(dev, uat.kernel_vm(), alias, Some(entry.address), entry.size, entry.gpu_shared)?
            };
            objects.push(object, GFP_KERNEL)?;
        }
        let mut descriptors = KVec::new();
        descriptors.resize(io::SLOTS * io::RECORD_BYTES, 0, GFP_KERNEL)?;
        let mut iomaps = KVec::new();
        for slot in 0..io::SLOTS {
            let mut region = None;
            if let Some(area) = io::area(slot, bases).map_err(|_| EINVAL)? {
                let address = 0xffff_fc23_0000_0000 + slot as u64 * 0x10_0000;
                let access = if area.writable() { prot::PROT_FW_MMIO_RW } else { prot::PROT_FW_MMIO_RO };
                for (physical, bytes, offset) in area.banks() {
                    if bytes == 0 { continue; }
                    let mapping = uat.kernel_vm().map_io_m3(address + offset as u64,
                        physical.try_into()?, bytes, access)?;
                    iomaps.push(mapping, GFP_KERNEL)?;
                }
                region = Some(init::Region::new(address, area.mapped_bytes()).map_err(|_| EINVAL)?);
            }
            io::encode(slot, bases, region,
                &mut descriptors[slot * io::RECORD_BYTES..(slot + 1) * io::RECORD_BYTES])
                .map_err(|_| EINVAL)?;
        }
        // Runtime+0x18 references Fender SRAM, rather than anonymous DMA RAM.
        // Retain its normal shared mapping independently of its MMIO view.
        let scratch_physical = bases.gpu.checked_add(0xd6_0000).ok_or(EOVERFLOW)?;
        let scratch = uat.kernel_vm().map_io_m3(0xffff_fc22_0000_0000,
            scratch_physical.try_into()?, 0x8000, prot::PROT_FW_SHARED_RW)?;
        let scratch_region = init::Region::new(scratch.iova(), 0x8000).map_err(|_| EINVAL)?;
        iomaps.push(scratch, GFP_KERNEL)?;
        let mut regions = [init::Region::new(0xffff_fc21_0000_0000, 1).map_err(|_| EINVAL)?; plan::COUNT];
        for (index, object) in objects.iter().enumerate() {
            regions[index] = init::Region::new(object.va(), object.size()).map_err(|_| EINVAL)?;
        }
        let graph = plan::PointerGraph { owners: &regions, scratch: scratch_region,
            pool_alias: objects[plan::GLOBAL_POOL].gpu_va()?,
            parameter_alias: objects[plan::GLOBAL_PARAMETERS].gpu_va()? };
        let mut root = [0; 0xc8];
        let mut runtime = [0; plan::RUNTIME_SIZE];
        let mut control = KVec::new();
        control.resize(plan::allocation(CONTROL_REGION).map_err(|_| EINVAL)?.size, 0, GFP_KERNEL)?;
        graph.root(&mut root).map_err(|_| EINVAL)?;
        graph.runtime(&mut runtime).map_err(|_| EINVAL)?;
        graph.firmware_control(&mut control).map_err(|_| EINVAL)?;
        let images = super::m3_power_26::PowerImages::new(pwr, sram_uv,
            objects[plan::SENSOR_VALUE].va(), objects[plan::RETENTION_STATE].va(),
            agx_memory::TIMESTAMP_RANGE.start, &descriptors)?;
        objects[storage::ROOT].write(0, &root)?;
        objects[RUNTIME_POINTERS].write(0, &runtime)?;
        objects[CONTROL_REGION].write(0, &control)?;
        objects[HARDWARE_DATA].write(0, &images.hardware)?;
        objects[plan::PERFORMANCE_CONTROL].write(0, &images.performance)?;
        objects[GLOBALS_POWER].write(0, &images.power)?;
        objects[GLOBALS].write(0, &images.globals)?;
        // Fragment scheduler entries start unassigned; these are input sentinels.
        objects[UNKNOWN_C1].u32(0xc18, u32::MAX)?;
        objects[UNKNOWN_C1].u32(0xc30, u32::MAX)?;
        if super::m3_profile::lab_v27() {
            Self::lab272(dev, uat, &mut objects, &mut iomaps, bases, pwr.perf_states.len().try_into()?)?;
        }
        agx_memory::publish();
        Ok(Self { objects, iomaps, descriptors, maximum_khz: images.maximum_khz })
    }
}
