// SPDX-License-Identifier: GPL-2.0-only

//! Firmware debugfs views (cached pool, power, firmware log, hardware data).

use super::*;

pub(super) struct CachedPoolView(pub(super) Arc<FwPool>);

/// debugfs `drm-aurora/render_pairs`: how G17P queues of a GPU with two render pairs per queue
/// use the second one ([`crate::queue::G17pPairPolicy`]): 1 one pair, 2 gated (default), 3 eager
/// (claim whenever idle, place by load), 4 gated with fragment-only cross-pair fragment prefixes
/// ([`crate::queue::g17p_partial_guard`]). Applies from the next render of every queue without a
/// reboot; changes nothing where probe chose one pair.
pub(super) struct RenderPairsKnob;

impl kernel::debugfs::Writer for RenderPairsKnob {
    fn write(&self, f: &mut kernel::fmt::Formatter<'_>) -> kernel::fmt::Result {
        writeln!(f, "{}", crate::queue::g17p_pair_policy_raw())
    }
}

impl kernel::debugfs::Reader for RenderPairsKnob {
    fn read_from_slice(&self, reader: &mut kernel::uaccess::UserSliceReader) -> Result {
        let mut buf = [0u8; 4];
        let n = reader.len();
        if n == 0 || n > buf.len() { return Err(EINVAL); }
        reader.read_slice(&mut buf[..n])?;
        let s = core::str::from_utf8(&buf[..n]).map_err(|_| EINVAL)?;
        crate::queue::set_g17p_pair_policy(s.trim().parse::<u8>().map_err(|_| EINVAL)?)
    }
}

impl kernel::debugfs::Writer for CachedPoolView {
    fn write(&self, f: &mut kernel::fmt::Formatter<'_>) -> kernel::fmt::Result {
        let s = self.0.inner.lock().stats;
        for (k, v) in [
            ("ctx_fresh", s.ctx_fresh), ("ctx_reused", s.ctx_reused),
            ("ctx_uncached", s.ctx_uncached), ("ctx_fence_pending", s.ctx_fence_pending),
            ("ctx_poisoned", s.ctx_poisoned), ("ctx_retained", s.ctx_retained as u64),
            ("desc_fresh", s.desc_fresh), ("desc_uncached", s.desc_uncached),
            ("desc_retained", s.desc_retained as u64), ("qrec_fresh", s.qrec_fresh),
            ("qrec_reused", s.qrec_reused), ("qrec_uncached", s.qrec_uncached),
            ("qrec_retained", s.qrec_retained as u64),
            ("render_pool_installed", s.render_pool_installed),
            ("render_pool_idle_vacated", s.render_pool_idle_vacated),
            ("render_pool_pressure_vacated", s.render_pool_pressure_vacated),
            ("queue_parked_render", s.queue_parked_render),
            ("queue_parked_qid", s.queue_parked_qid),
            ("queue_park_timeout", s.queue_park_timeout),
            ("render_pool_pressure_timeout", s.render_pool_pressure_timeout),
            ("quarantine_held_comp", u64::from(self.0.quarantine_held_comp.load(Ordering::Relaxed))),
            ("quarantine_held_render", u64::from(self.0.quarantine_held_render.load(Ordering::Relaxed))),
        ] {
            writeln!(f, "{}={}", k, v)?;
        }
        for (k, v) in crate::queue::G17P_PAIR_STATS.rows() {
            writeln!(f, "{}={}", k, v)?;
        }
        Ok(())
    }
}

/// M5 status-config offsets `[enable, target_mw, reason]` for the fast host power target:
/// single-cluster common26 builds (`is_j813_forms()`) use `[0x128, 0x12c, 0x144]`, while
/// multi-cluster M5 Pro/Max/Ultra builds use `[0x150, 0x154, 0x16c]`.
pub(crate) const fn m5_status_cfg_target_offsets(j813_forms: bool) -> [usize; 3] {
    if j813_forms {
        [0x128, 0x12c, 0x144]
    } else {
        [0x150, 0x154, 0x16c]
    }
}

/// Offset in SKSM Region C of the performance effort word the driver publishes.
pub(crate) fn region_c_effort_offset(spec: &ChipSpec) -> usize {
    if spec.is_m5_family() || spec.is_sksm_v26b123() { 0xe8 } else { 0xe4 }
}

/// Offset in Region C of the effort word the debugfs `power` file shows.
pub(crate) fn debugfs_effort_offset(spec: &ChipSpec) -> usize {
    region_c_effort_offset(spec)
}

/// Length of the non-zero prefix of a firmware buffer (trailing zero bytes omitted).
pub(crate) fn debugfs_used_len(bytes: &[u8]) -> usize {
    bytes.iter().rposition(|b| *b != 0).map_or(0, |last| last + 1)
}

#[derive(Clone, Copy)]
pub(crate) struct DebugfsBuffers {
    pub(crate) online: bool,
    log_ptr: *const u8,
    log_len: usize,
    log_cacheable: bool,
    bundle_ptr: *const u8,
    bundle_len: usize,
    hw_data_len: usize,
    policy_ptr: *const u8,
    policy_len: usize,
    policy_cacheable: bool,
    status_cfg_ptr: *const u8,
    status_cfg_len: usize,
}

// SAFETY: `DebugfsBuffers` pointers are owned by `Firmware::init_store` and cleared under
// `DebugfsState::inner` in `Firmware::shutdown()` before `init_store` is dropped.
unsafe impl Send for DebugfsBuffers {}

impl DebugfsBuffers {
    pub(crate) const fn empty() -> Self {
        Self {
            online: false,
            log_ptr: core::ptr::null(),
            log_len: 0,
            log_cacheable: false,
            bundle_ptr: core::ptr::null(),
            bundle_len: 0,
            hw_data_len: 0,
            policy_ptr: core::ptr::null(),
            policy_len: 0,
            policy_cacheable: false,
            status_cfg_ptr: core::ptr::null(),
            status_cfg_len: 0,
        }
    }

    pub(crate) fn clear(&mut self) {
        *self = Self::empty();
    }
}

#[pin_data]
pub(super) struct DebugfsState {
    pub(super) spec: &'static ChipSpec,
    #[pin]
    pub(super) inner: Mutex<DebugfsBuffers>,
    gating_held: AtomicBool,
    thermal_active: AtomicBool,
    thermal_fans_active: AtomicBool,
    thermal_budget_mw: AtomicU32,
    thermal_max_mw: AtomicU32,
    clpc_cap_mw: AtomicU32,
    pub(super) clpc_profile: AtomicU32,
}

impl DebugfsState {
    #[inline(never)]
    pub(super) fn new(spec: &'static ChipSpec) -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                spec,
                inner <- new_mutex!(DebugfsBuffers::empty()),
                gating_held: AtomicBool::new(false),
                thermal_active: AtomicBool::new(false),
                thermal_fans_active: AtomicBool::new(false),
                thermal_budget_mw: AtomicU32::new(0),
                thermal_max_mw: AtomicU32::new(0),
                clpc_cap_mw: AtomicU32::new(0),
                clpc_profile: AtomicU32::new(0),
            }),
            GFP_KERNEL,
        )
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn attach(
        &self,
        log: initdata::FwBuf,
        log_cacheable: bool,
        bundle: initdata::FwBuf,
        hw_data_len: usize,
        policy: initdata::FwBuf,
        policy_cacheable: bool,
        status_cfg: (*const u8, usize),
    ) {
        let mut g = self.inner.lock();
        g.online = true;
        g.log_ptr = log.cpu.cast_const();
        g.log_len = log.size;
        g.log_cacheable = log_cacheable;
        g.bundle_ptr = bundle.cpu.cast_const();
        g.bundle_len = bundle.size;
        g.hw_data_len = hw_data_len.min(bundle.size);
        g.policy_ptr = policy.cpu.cast_const();
        g.policy_len = policy.size;
        g.policy_cacheable = policy_cacheable;
        g.status_cfg_ptr = status_cfg.0;
        g.status_cfg_len = status_cfg.1;
    }

    pub(super) fn detach(&self) {
        self.inner.lock().clear();
    }

    #[inline]
    pub(super) fn set_gating_held(&self, held: bool) {
        self.gating_held.store(held, Ordering::Relaxed);
    }

    #[inline]
    pub(super) fn set_thermal(
        &self, active: bool, budget_mw: u32, max_mw: u32, fans_active: bool,
        cap_mw: u32, profile: u32,
    ) {
        self.thermal_active.store(active, Ordering::Relaxed);
        self.thermal_budget_mw.store(budget_mw, Ordering::Relaxed);
        self.thermal_max_mw.store(max_mw, Ordering::Relaxed);
        self.thermal_fans_active.store(fans_active, Ordering::Relaxed);
        self.clpc_cap_mw.store(cap_mw, Ordering::Relaxed);
        self.clpc_profile.store(profile, Ordering::Relaxed);
    }
}

struct PowerDebugView(Arc<DebugfsState>);

impl kernel::debugfs::Writer for PowerDebugView {
    fn write(&self, f: &mut kernel::fmt::Formatter<'_>) -> kernel::fmt::Result {
        let g = self.0.inner.lock();
        if !g.online {
            return writeln!(f, "online=0");
        }
        let spec = self.0.spec;
        writeln!(
            f,
            "online=1 chip={:#x} m5_family={} j813_forms={} gating_held={}",
            spec.chip_id,
            u8::from(spec.is_m5_family()),
            u8::from(spec.is_j813_forms()),
            u8::from(self.0.gating_held.load(Ordering::Relaxed)),
        )?;
        if !spec.is_m5_family() {
            return Ok(());
        }
        let effort_off = debugfs_effort_offset(spec);
        if !g.policy_ptr.is_null() && g.policy_len >= effort_off + 4 {
            // SAFETY: `g` holds `inner` preventing detach while `policy_ptr` covers `policy_len`.
            let (budget_mw, effort) = unsafe {
                if g.policy_cacheable {
                    // The budget (0x88) and the effort (0xe8) are in two cache lines.
                    shim::flush_inval_range(g.policy_ptr.add(0x80), 128);
                }
                let budget_mw = u32::from_le(
                    g.policy_ptr.add(M5_REGION_C_POWER_BUDGET).cast::<u32>().read_volatile(),
                );
                let effort =
                    u32::from_le(g.policy_ptr.add(effort_off).cast::<u32>().read_volatile());
                (budget_mw, effort)
            };
            writeln!(f, "region_c_budget_mw={} region_c_effort={:#x}", budget_mw, effort)?;
        }
        let [en_off, tgt_off, rsn_off] = m5_status_cfg_target_offsets(spec.is_j813_forms());
        if !g.status_cfg_ptr.is_null() && g.status_cfg_len >= rsn_off + 4 {
            // SAFETY: `status_cfg_ptr` covers `status_cfg_len` bytes of WC `priv_cluster`.
            let (en, tgt, rsn) = unsafe {
                (
                    u32::from_le(g.status_cfg_ptr.add(en_off).cast::<u32>().read_volatile()),
                    u32::from_le(g.status_cfg_ptr.add(tgt_off).cast::<u32>().read_volatile()),
                    u32::from_le(g.status_cfg_ptr.add(rsn_off).cast::<u32>().read_volatile()),
                )
            };
            writeln!(
                f,
                "status_cfg_offsets={:#x},{:#x},{:#x} status_cfg_enable={} \
status_cfg_target_mw={} status_cfg_reason={}",
                en_off, tgt_off, rsn_off, en, tgt, rsn,
            )?;
        }
        let policy_end = M5_BUNDLE_POLICY_OFF + M5_POLICY_GPU_POWER + 4;
        if !g.bundle_ptr.is_null() && g.bundle_len >= policy_end {
            // SAFETY: `bundle_ptr` covers `bundle_len` bytes of coherent WB bundle memory.
            let (mask, limit, power_mw) = unsafe {
                let base = g.bundle_ptr.add(M5_BUNDLE_POLICY_OFF);
                let mask = u32::from_le(
                    base.add(M5_POLICY_LIMITER_MASK).cast::<u32>().read_volatile(),
                );
                let limit = u32::from_le(
                    base.add(M5_POLICY_LIMITER_LIMIT).cast::<u32>().read_volatile(),
                );
                let power_mw = if !spec.is_j813_forms() {
                    u32::from_le(base.add(M5_POLICY_GPU_POWER).cast::<u32>().read_volatile())
                } else {
                    0
                };
                (mask, limit, power_mw)
            };
            writeln!(
                f,
                "policy_limiter_mask={:#x} policy_limiter_limit={} policy_gpu_power_mw={}",
                mask, limit, power_mw,
            )?;
        }
        writeln!(
            f,
            "thermal_active={} thermal_budget_mw={} thermal_max_mw={} \
thermal_fans_active={} clpc_cap_mw={} clpc_profile={}",
            u8::from(self.0.thermal_active.load(Ordering::Relaxed)),
            self.0.thermal_budget_mw.load(Ordering::Relaxed),
            self.0.thermal_max_mw.load(Ordering::Relaxed),
            u8::from(self.0.thermal_fans_active.load(Ordering::Relaxed)),
            self.0.clpc_cap_mw.load(Ordering::Relaxed),
            self.0.clpc_profile.load(Ordering::Relaxed),
        )
    }
}

struct FirmwareLogView(Arc<DebugfsState>);

impl kernel::debugfs::Writer for FirmwareLogView {
    fn write(&self, f: &mut kernel::fmt::Formatter<'_>) -> kernel::fmt::Result {
        let g = self.0.inner.lock();
        if !g.online || g.log_ptr.is_null() || g.log_len == 0 {
            return writeln!(f, "online=0");
        }
        // SAFETY: `g` holds `inner` preventing detach while `log_ptr` covers `log_len` bytes.
        let bytes = unsafe {
            if g.log_cacheable {
                shim::flush_inval_range(g.log_ptr, g.log_len);
            }
            core::slice::from_raw_parts(g.log_ptr, g.log_len)
        };
        let used = debugfs_used_len(bytes);
        writeln!(f, "size={:#x} used={:#x}", bytes.len(), used)?;
        for (index, line) in bytes[..used].chunks(32).enumerate() {
            write!(f, "  {:#06x}:", index * 32)?;
            for byte in line {
                write!(f, " {:02x}", byte)?;
            }
            writeln!(f)?;
        }
        Ok(())
    }
}

struct HardwareDataView(Arc<DebugfsState>);

impl kernel::debugfs::Writer for HardwareDataView {
    fn write(&self, f: &mut kernel::fmt::Formatter<'_>) -> kernel::fmt::Result {
        let g = self.0.inner.lock();
        if !g.online || g.bundle_ptr.is_null() || g.hw_data_len == 0 {
            return writeln!(f, "online=0");
        }
        // SAFETY: `g` holds `inner` preventing detach while `bundle_ptr` covers `hw_data_len`.
        let bytes = unsafe { core::slice::from_raw_parts(g.bundle_ptr, g.hw_data_len) };
        writeln!(f, "size={:#x}", bytes.len())?;
        for (index, line) in bytes.chunks(32).enumerate() {
            write!(f, "{:#06x}:", index * 32)?;
            for byte in line {
                write!(f, " {:02x}", byte)?;
            }
            writeln!(f)?;
        }
        Ok(())
    }
}

#[pin_data]
pub(super) struct DebugfsFiles {
    #[pin]
    _power: kernel::debugfs::File<PowerDebugView>,
    #[pin]
    _firmware_log: kernel::debugfs::File<FirmwareLogView>,
    #[pin]
    _hardware_data: kernel::debugfs::File<HardwareDataView>,
}

#[inline(never)]
pub(super) fn create_debugfs_files(
    dir: &kernel::debugfs::Dir,
    state: &Arc<DebugfsState>,
) -> Result<Pin<KBox<DebugfsFiles>>> {
    KBox::pin_init(
        pin_init!(DebugfsFiles {
            _power <- dir.read_only_file(c"power", PowerDebugView(state.clone())),
            _firmware_log <- dir.read_only_file(c"firmware_log", FirmwareLogView(state.clone())),
            _hardware_data <- dir.read_only_file(c"hardware_data", HardwareDataView(state.clone())),
        }),
        GFP_KERNEL,
    )
}
