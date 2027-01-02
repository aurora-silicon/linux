// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: Submission rings, packet decoding, limits, and hostile input validation.

#[kernel::macros::kunit_tests(aurora_gpu_ring)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;

    fn pkt_hdr_put(buf: &mut [u8], ty: u32, psz: usize) -> (usize, usize) {
        let sz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>() + psz;
        let hdr = uapi::drm_aurora_pkt_hdr { type_: ty as u16, flags: 0, size_bytes: sz as u32 };
        (put_pod(buf, 0, &hdr), sz)
    }

    fn pkt_decode_render(
        r: &uapi::drm_aurora_pkt_render, lim: &ring::RenderLimits,
    ) -> kernel::error::Result {
        let mut b = [0u8; 512];
        let (o, sz) = pkt_hdr_put(&mut b, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER,
            core::mem::size_of_val(r));
        put_pod(&mut b, o, r);
        ring::decode_packet(b.get(..sz).ok_or(EFAULT)?, lim, None).map(|_| ())
    }

    fn pkt_decode_compute(
        c: &uapi::drm_aurora_pkt_compute, lim: &ring::RenderLimits,
    ) -> kernel::error::Result {
        let mut b = [0u8; 128];
        let (o, sz) = pkt_hdr_put(&mut b, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE,
            core::mem::size_of_val(c));
        put_pod(&mut b, o, c);
        ring::decode_packet(b.get(..sz).ok_or(EFAULT)?, lim, None).map(|_| ())
    }

    fn compute_resources_packet(
        buf: &mut [u8], progs: &[uapi::drm_aurora_compute_program],
        edit: impl FnOnce(&mut uapi::drm_aurora_sub_hdr),
    ) -> usize {
        use core::mem::{size_of, size_of_val};
        let sub_b = size_of::<uapi::drm_aurora_sub_hdr>() + size_of_val(progs);
        let tot = size_of::<uapi::drm_aurora_pkt_hdr>()
            + size_of::<uapi::drm_aurora_pkt_compute>() + sub_b;
        ok!(buf.get_mut(..tot)).fill(0);
        let hdr = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0, size_bytes: tot as u32,
        };
        let body = uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x40_0000_4000, cdm_ctrl_stream_end: 0x40_0000_8000,
            ..Default::default()
        };
        let mut sub = uapi::drm_aurora_sub_hdr {
            type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES as u16,
            count: progs.len() as u16, size_bytes: sub_b as u32,
        };
        edit(&mut sub);
        let mut off = put_pod(buf, 0, &hdr);
        off = put_pod(buf, off, &body);
        off = put_pod(buf, off, &sub);
        for p in progs { off = put_pod(buf, off, p); }
        off
    }

    #[inline(never)]
    fn mixed_kick_packet(buf: &mut [u8], render: bool) -> usize {
        if render {
            let pkt = uapi::drm_aurora_pkt_render {
                width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
                utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
                isp_scissor_base: 0x10_1000_1000, ..Default::default()
            };
            let (off, _) = pkt_hdr_put(buf, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER,
                core::mem::size_of_val(&pkt));
            put_pod(buf, off, &pkt)
        } else {
            let pkt = uapi::drm_aurora_pkt_compute {
                cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
                ..Default::default()
            };
            let (off, _) = pkt_hdr_put(buf, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE,
                core::mem::size_of_val(&pkt));
            put_pod(buf, off, &pkt)
        }
    }

    #[test]
    fn test_ring_wrap_and_decode() {
        let (mut buf, mut pkt, mut pkt_buf) = ([0u8; 256], [0u8; 256], [0u8; 256]);
        let hdr = pkt_hdr(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            core::mem::size_of::<uapi::drm_aurora_pkt_hdr>()
                + core::mem::size_of::<uapi::drm_aurora_pkt_compute>());
        let off = put_pod(&mut pkt, 0, &hdr);
        put_pod(&mut pkt, off, &uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
            ..Default::default()
        });
        for i in 0..hdr.size_bytes as usize {
            *ok!(buf.get_mut((240 + i) & 255)) = *ok!(pkt.get(i));
        }
        let mut cons = 240u32;
        let res = ok!(ring::read_next(
            ring::RingView::from_slice(&buf), 255, &mut cons, 240 + hdr.size_bytes,
            &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
        ));
        checks!(res.is_some());
        let (decoded, is_nop) = ok!(res);
        checks!(!is_nop);
        eqs!(decoded.compute.cdm_ctrl_stream_base => 0x10_0000_4000, cons => 240 + hdr.size_bytes);
    }

    #[test]
    fn test_ring_hostile_packets_rejected() {
        checks!(decode_kunit(&[0u8; 4]).is_err());
        let mut raw = [0u8; 8];
        for (ty, want_ok) in [
            (0xdead, false), (uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16, false),
            (uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP as u16, true),
        ] {
            put_pod(&mut raw, 0, &pkt_hdr(ty, 8));
            eqs!(decode_kunit(&raw).is_ok() => want_ok);
        }
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let mut rbuf = [0u8; 512];
        let rhdr = pkt_hdr(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16, hsz + rsz);
        for (width_px, samples) in [(65536, 1), (64, 3)] {
            let o = put_pod(&mut rbuf, 0, &rhdr);
            let n = put_pod(&mut rbuf, o, &uapi::drm_aurora_pkt_render {
                width_px, height_px: 64, layers: 1, samples, ..Default::default()
            });
            checks!(decode_kunit(ok!(rbuf.get(..n))).is_err());
        }
    }

    #[test]
    fn test_tier3_scratch_helpers() {
        use uapi::drm_aurora_scratch_helper as Helper;
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_VERTEX_SCRATCH as SCRATCH;
        let limits = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8103)));
        let classic = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8132)));
        let decode = |lim: &ring::RenderLimits, render: bool, flags, list: &[Helper], copies| {
            let mut buf = [0u8; 512];
            let start = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
            let (ty, mut off) = if render {
                (uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER,
                    put_pod(&mut buf, start, &uapi::drm_aurora_pkt_render {
                        width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
                        utile_width_px: 32, utile_height_px: 32, render_flags: flags,
                        vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
                        ..Default::default()
                    }))
            } else {
                (uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE,
                    put_pod(&mut buf, start, &uapi::drm_aurora_pkt_compute {
                        cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
                        ..Default::default()
                    }))
            };
            for _ in 0..copies {
                let size = core::mem::size_of::<uapi::drm_aurora_sub_hdr>()
                    + core::mem::size_of_val(list);
                off = put_pod(&mut buf, off, &uapi::drm_aurora_sub_hdr {
                    type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_SCRATCH_HELPERS as u16,
                    count: list.len() as u16, size_bytes: size as u32,
                });
                for h in list { off = put_pod(&mut buf, off, h); }
            }
            put_pod(&mut buf, 0, &pkt_hdr(ty as u16, off));
            ring::decode_packet(buf.get(..off).ok_or(EFAULT)?, lim, None)
        };
        let h = Helper { binary: 0x4001, config: 1 << 16, data: 0x10_0000_4000 };
        let none = Helper::default();
        let fs = ok!(decode(&limits, true, 0, &[none, h], 1));
        let vs = ok!(decode(&limits, true, SCRATCH, &[h, none], 1));
        let cs = ok!(decode(&limits, false, 0, &[h], 1));
        eqs!(fs.helpers[0].binary => 0, fs.helpers[1].data => h.data,
            vs.helpers[0].config => h.config, cs.helpers[0].binary => h.binary,
            decode(&classic, true, 0, &[none, h], 1).err() => Some(EOPNOTSUPP),
            decode(&limits, true, 0, &[h, none], 1).err() => Some(EINVAL),
            decode(&limits, true, SCRATCH, &[], 0).err() => Some(EINVAL),
            decode(&limits, true, 0, &[h], 1).err() => Some(EINVAL),
            decode(&limits, false, 0, &[h], 2).err() => Some(EINVAL));
        for bad in [none, Helper { binary: 2, ..h }, Helper { config: 1, ..h },
                    Helper { data: 1, ..h }, Helper { data: 1 << 39, ..h }] {
            eqs!(decode(&limits, false, 0, &[bad], 1).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_render_attachments_decode() {
        let (hsz, rsz, ssz) = (
            core::mem::size_of::<uapi::drm_aurora_pkt_hdr>(),
            core::mem::size_of::<uapi::drm_aurora_pkt_render>(),
            core::mem::size_of::<uapi::drm_aurora_sub_hdr>(),
        );
        let att = |pointer, size| uapi::drm_aurora_attachment { pointer, size, pad: 0, flags: 0 };
        let decode = |list: &[uapi::drm_aurora_attachment], count, lim: &ring::RenderLimits| {
            let (mut buf, sub_b) = ([0u8; 1024], ssz + core::mem::size_of_val(list));
            let off = put_pod(&mut buf, 0, &pkt_hdr(
                uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16, hsz + rsz + sub_b,
            ));
            let off = put_pod(&mut buf, off, &uapi::drm_aurora_pkt_render {
                width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
                utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
                isp_scissor_base: 0x10_1000_1000, ..Default::default()
            });
            let mut off = put_pod(&mut buf, off, &uapi::drm_aurora_sub_hdr {
                type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_ATTACHMENTS as u16,
                count, size_bytes: sub_b as u32,
            });
            for a in list { off = put_pod(&mut buf, off, a); }
            ring::decode_packet(buf.get(..off).ok_or(EFAULT)?, lim, None)
        };
        let (two, list) = (
            ring::RenderLimits::KUNIT,
            [att(0x40_0000_0000, 0x10_0000), att(0x40_0100_0000, 0x1000)],
        );
        let one = ring::RenderLimits { attachments: false, ..two };
        let (cmd, full) = (ok!(decode(&list, 2, &two)), [att(0x1000, 0x1000); 17]);
        checks!(decode(&full[..16], 16, &two).is_ok());
        eqs!(ok!(cmd.attachments.ranges.get(..cmd.attachments.count))
                => &[(0x40_0000_0000, 0x40_0010_0000), (0x40_0100_0000, 0x40_0100_1000)],
            decode(&list, 2, &one).err() => Some(EOPNOTSUPP),
            decode(&list, 1, &two).err() => Some(EINVAL),
            decode(&[], 0, &two).err() => Some(EINVAL),
            decode(&full, 17, &two).err() => Some(EINVAL));
        for a in [
            att(0x1000, 0), att(u64::MAX, 2),
            uapi::drm_aurora_attachment { pad: 1, ..att(0x1000, 0x1000) },
            uapi::drm_aurora_attachment { flags: 1, ..att(0x1000, 0x1000) },
        ] { eqs!(decode(&[a], 1, &two).err() => Some(EINVAL)); }
    }

    #[test]
    fn test_render_limits_match_stock() {
        use uapi::drm_aurora_pkt_render as Pkt;
        let dr = pkt_decode_render;
        let good = Pkt {
            width_px: 64, height_px: 64, layers: 1, samples: 4, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 16, vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000, zls_ctrl: 0x0400_0022, ppp_ctrl: 0x203,
            ..Default::default()
        };
        let m5 = ring::RenderLimits::KUNIT;
        let g17p = ring::RenderLimits { samples8: false, ..m5 };
        let classic = ring::RenderLimits { samples8: false, classic: true, ..m5 };
        let single = ring::RenderLimits { render_prior: false, ..m5 };
        let lims = [&m5, &g17p, &classic];
        for (w, h) in [(16, 16), (32, 16), (32, 32)] {
            let r = Pkt { utile_width_px: w, utile_height_px: h, ..good };
            for lim in lims { checks!(dr(&r, lim).is_ok()); }
        }
        let older = Pkt { ta_prior_render: 2, frag_prior_render: 3, ..good };
        let prior = Pkt { ta_prior_render: 1, ta_prior_compute: 2,
            frag_prior_render: 1, frag_prior_compute: 3, ..good };
        checks!(dr(&older, &m5).is_ok(), dr(&prior, &m5).is_ok());
        eqs!(dr(&older, &single).err() => Some(EINVAL));
        for id in [0x8122, 0x6030, 0x8132, 0x6040, 0x8140] {
            let one = ring::RenderLimits::for_queue(ok!(chip::lookup_by_id(id)), 1);
            checks!(dr(&older, &one).is_ok());
        }
        /* The M5 command set takes exact counts only on two render pairs. */
        let a18 = chip::select_sksm_for_fw(ok!(chip::lookup_by_id(0x8140)), [27, 2, 0]);
        let m5_pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
        for spec in [ok!(chip::lookup_by_id(0x8142)), m5_pro, a18] {
            eqs!(spec.render_pairs() => 1);
            let one = ring::RenderLimits::for_queue(spec, 1);
            checks!(spec.m5.is_some(), dr(&prior, &one).is_ok());
            eqs!(dr(&older, &one).err() => Some(EINVAL));
        }
        for bad in [
            Pkt { ta_prior_render: 1 << 32, ..good }, Pkt { ta_prior_compute: 1 << 32, ..good },
            Pkt { frag_prior_render: u64::MAX, ..good },
            Pkt { frag_prior_compute: 1 << 32, ..good },
        ] { eqs!(dr(&bad, &m5).err() => Some(EINVAL)); }
        let bad: [fn(&mut Pkt); 10] = [
            |r| { r.utile_width_px = 16; r.utile_height_px = 32; }, |r| r.utile_width_px = 8,
            |r| r.samples = 0, |r| r.samples = 3, |r| r.layers = 0, |r| r.sample_size_bytes = 64,
            |r| r.vdm_ctrl_stream_base = 0, |r| r.vdm_ctrl_stream_base |= 2,
            |r| r.isp_scissor_base = 0, |r| r.isp_scissor_base |= 1,
        ];
        for edit in bad {
            let mut r = good; edit(&mut r);
            for lim in lims { eqs!(dr(&r, lim).err() => Some(EINVAL)); }
        }
        let r8 = Pkt { samples: 8, sample_size_bytes: 4, ..good };
        let r4 = Pkt { isp_scissor_base: good.isp_scissor_base + 4, ..good };
        checks!(dr(&r8, &m5).is_ok(), dr(&r4, &classic).is_ok());
        eqs!(dr(&r8, &g17p).err() => Some(EINVAL), dr(&r4, &m5).err() => Some(EINVAL));
        let cbad: [fn(&mut Pkt); 5] = [
            |r| r.zls_ctrl = 0x2, |r| r.zls_ctrl |= 1,
            |r| r.zls_ctrl = (r.zls_ctrl & !(3 << 25)) | (1 << 25),
            |r| r.ppp_ctrl = 0x4, |r| r.isp_zls_pixels = 0x8000_0000,
        ];
        for edit in cbad {
            let mut r = good; edit(&mut r);
            eqs!(dr(&r, &classic).err() => Some(EINVAL)); checks!(dr(&r, &m5).is_ok());
        }
        /* Stock's tile buffers: 128 KiB on M6 (G18G), 64 KiB on M5,
         * 32 KiB on G13/G14, G15G and G15C, 48 KiB on G15S, G16G, G16S, G16C and G17P. */
        for c in crate::chip::CHIPS.iter() {
            let want = if c.is_hal400() {
                131072
            } else if c.m5.is_some() && !c.is_g17p_silicon() {
                65536
            } else if c.is_tier3()
                || (c.is_classic() && !c.classic_layout().supports_render_scs)
                || c.chip_id == 0x8122
            {
                32768
            } else {
                49152
            };
            assert_eq!(c.max_tile_buffer_bytes, want);
        }
        /* G18G (HAL400) admits up to 128 KiB single-sample utiles and 96 KiB 2x/4x MSAA utiles. */
        let g18 = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8152)));
        let g18_1x_128 = Pkt {
            samples: 1, utile_width_px: 32, utile_height_px: 32, sample_size_bytes: 128, ..good
        };
        let g18_1x_136 = Pkt { sample_size_bytes: 136, ..g18_1x_128 };
        let g18_4x_48 = Pkt {
            samples: 4, utile_width_px: 32, utile_height_px: 16, sample_size_bytes: 48, ..good
        };
        let g18_4x_64 = Pkt { sample_size_bytes: 64, ..g18_4x_48 };
        let g18_2x_48 = Pkt {
            samples: 2, utile_width_px: 32, utile_height_px: 32, sample_size_bytes: 48, ..good
        };
        let g18_2x_64 = Pkt { sample_size_bytes: 64, ..g18_2x_48 };
        checks!(
            dr(&g18_1x_128, &g18).is_ok(),
            dr(&g18_4x_48, &g18).is_ok(),
            dr(&g18_2x_48, &g18).is_ok(),
        );
        eqs!(
            dr(&g18_1x_136, &g18).err() => Some(EINVAL),
            dr(&g18_4x_64, &g18).err() => Some(EINVAL),
            dr(&g18_2x_64, &g18).err() => Some(EINVAL),
        );
    }

    #[test]
    fn test_compute_stream_bounds_match_stock() {
        use uapi::drm_aurora_pkt_compute as Pkt;
        let base = 0x10_0000_4000u64;
        let dc = |b, e, lim| pkt_decode_compute(&Pkt {
            cdm_ctrl_stream_base: b, cdm_ctrl_stream_end: e, ..Default::default() }, lim);
        let df = |r, c, f, lim| pkt_decode_compute(&Pkt {
            prior_render: r, prior_compute: c, compute_flags: f,
            cdm_ctrl_stream_base: base, cdm_ctrl_stream_end: base + 4, ..Default::default() }, lim);
        let sksm = ring::RenderLimits::KUNIT;
        let classic = ring::RenderLimits {
            classic: true, compute_flags: sksm.compute_flags & !ring::COST_MASK, ..sksm };
        let tier3 = ring::RenderLimits {
            scratch_va: Some((0x10_0000_0000, 0x70_0000_0000)), ..classic };
        for lim in [&sksm, &classic] {
            checks!(dc(base, base + 4, lim).is_ok());
            for (b, e) in [(0, 0x100), (base | 2, base + 0x100), (base, base + 0x102),
                (base, base), (base + 0x100, base)] { eqs!(dc(b, e, lim).err() => Some(EINVAL)); }
        }
        checks!(dc(base, base, &tier3).is_ok(), dc(base, base + 4, &tier3).is_ok());
        for (b, e) in [(0, 0), (0, 0x100), (base | 2, base | 2), (base, base + 2),
            (base + 4, base)] { eqs!(dc(b, e, &tier3).err() => Some(EINVAL)); }
        let huge = base + (1 << 31) + 4;
        checks!(dc(base, huge, &sksm).is_ok(), dc(base, huge - 4, &classic).is_ok(),
            dc(base, huge - 4, &tier3).is_ok());
        eqs!(dc(base, huge, &classic).err() => Some(EINVAL),
            dc(base, huge, &tier3).err() => Some(EINVAL));
        for f in [ring::COST_AUTO, ring::COST_LIGHT, ring::COST_HEAVY] {
            checks!(df(0, u64::from(u32::MAX), f, &sksm).is_ok());
            eqs!(df(0, 1 << 32, f, &sksm).err() => Some(EINVAL),
                df(0, 1, f, &classic).err() => Some(EINVAL));
        }
        checks!(df(1, 1, 0, &sksm).is_ok(), df(2, 0, 0, &sksm).is_ok(),
            df(u64::from(u32::MAX), 0, 0, &sksm).is_ok());
        for (r, c, f) in [(0, 1, ring::COST_LIGHT | ring::COST_HEAVY),
            (1 << 32, 0, 0), (0, 2, 0), (0, 1 << 40, 0)] {
            eqs!(df(r, c, f, &sksm).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_compute_waits_for_the_named_render_only() {
        use crate::queue::{fs_kick_through as fkt, RenderLog, RenderMark, Through, RENDER_LOG};
        let rt = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER;
        let ct = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
        let (mut renders, mut computes, mut targets) = (0, 0, [None; 10]);
        for (&(t, prior), dst) in [(rt, 0), (rt, 0), (rt, 0), (ct, 2), (rt, 0),
            (rt, 0), (ct, 4), (ct, 1), (ct, 6), (ct, 0)].iter().zip(targets.iter_mut()) {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = t as u16; c.compute.prior_render = prior;
            ring::number(&mut c, &mut renders, &mut computes);
            *dst = ring::render_target(&c);
        }
        eqs!(renders => 5,
            targets => [None, None, None, Some(2), None, None, Some(2), Some(5), None, None]);
        let (mut log, mut replay) = (ok!(RenderLog::new()), ok!(RenderLog::new()));
        let mk = |seq, pair, kick| RenderMark { seq, kick, stamp: seq, pair, initbm: false };
        for seq in 1..=5u64 { log.note(mk(seq, 0, 100 + seq)); }
        for (s, k) in [(2, 105), (4, 104)] { replay.note(mk(s, 0, k)); }
        let (last, ov) = (Some((44u32, 105u64)), Some((44, 104)));
        eqs!(log.through(2, 0) => Through::At(mk(2, 0, 102)),
            fkt(last, log.through(2, 0)) => Some((44, 102)),
            fkt(last, log.through(5, 0)) => Some((44, 105)),
            log.render_wait(2, 0, last, ov) => ov, log.render_wait(2, 0, last, last) => last,
            replay.render_wait(2, 0, last, ov) => last,
            log.through(5, 1) => Through::Nothing, fkt(None, log.through(5, 1)) => None,
            fkt(Some((44, 103)), log.through(5, 0)) => Some((44, 103)),
            fkt(None, log.through(5, 0)) => None);
        for (s, p, k) in [(6, 1, 201), (7, 0, 106)] { log.note(mk(s, p, k)); }
        eqs!(log.through(6, 1) => Through::At(mk(6, 1, 201)),
            log.through(6, 0) => Through::At(mk(5, 0, 105)),
            log.through(7, 0) => Through::At(mk(7, 0, 106)));
        log.note(mk(4, 0, 107));
        eqs!(log.through(4, 0) => Through::At(mk(4, 0, 107)),
            log.through(3, 0) => Through::At(mk(3, 0, 103)));
        let mut classic = ok!(RenderLog::new());
        for seq in 1..=3 { classic.note(mk(seq, 0, (1 << 24) - 2 + seq)); }
        for (seq, tgt) in [(1, 0xffff_ff00), (2, 0), (3, 0x100)] {
            let exp = mk(seq, 0, (1 << 24) - 2 + seq);
            eqs!(classic.through(seq, 0) => Through::At(exp), exp.classic_target() => tgt);
        }
        let (mut long, n) = (ok!(RenderLog::new()), RENDER_LOG as u64 + 3);
        for seq in 1..=n { long.note(mk(seq, 0, 1000 + seq)); }
        long.note(mk(2, 0, 9999));
        eqs!(long.through(n, 0) => Through::At(mk(n, 0, 1000 + n)),
            long.through(3, 0) => Through::Newest,
            long.through(4, 0) => Through::At(mk(4, 0, 1004)),
            long.through(n, 1) => Through::Newest);
    }

    #[test]
    fn test_g17p_render_waits_for_compute_replay() {
        use crate::queue::{render_compute_hold, CompThrough, ComputeLog, ComputeMark, KeepReason};
        let mut r = ring::DecodedCmd::zeroed();
        r.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16; r.cseq = 5;
        let mut log = ok!(ComputeLog::new());
        let mk = |seq, kick| ComputeMark { seq, kick, stamp: kick, ch: 0 };
        for (s, k) in [(2, 9), (3, 10), (4, 11)] { log.note(mk(s, k)); }
        let hold = |r: &ring::DecodedCmd, first| render_compute_hold(r, 4, first);
        eqs!(hold(&r, Some(3)) => None);
        r.render.ta_prior_compute = 4; eqs!(hold(&r, Some(3)) => None);
        r.render.frag_prior_compute = 3;
        eqs!(hold(&r, None) => None, hold(&r, Some(3)) => Some(KeepReason::Replay));
        r.render.ta_prior_compute = 1; eqs!(hold(&r, Some(3)) => Some(KeepReason::Barrier));
        log.note(mk(3, 12)); r.render.ta_prior_compute = 3;
        eqs!(hold(&r, Some(4)) => None, log.through(2, 0) => CompThrough::At(mk(2, 9)),
            log.through(3, 0) => CompThrough::At(mk(3, 12)));
        r.render.ta_prior_compute = 2;
        eqs!(hold(&r, Some(4)) => Some(KeepReason::Replay), hold(&r, None) => None);
    }

    #[test]
    fn test_render_exact_compute_prior_and_log() {
        use crate::queue::{
            comp_kick_through as ckt, resolve_render_compute_deps as rdeps, CompThrough,
            ComputeLog, ComputeMark, RenderLog, RenderMark, Through, COMPUTE_LOG, RENDER_LOG,
        };
        let (mut renders, mut computes) = (0u64, 0u64);
        for _ in 0..4 {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
            ring::number(&mut c, &mut renders, &mut computes);
        }
        let mut r = ring::DecodedCmd::zeroed();
        r.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        (r.render.ta_prior_compute, r.render.frag_prior_compute) = (3, 1);
        ring::number(&mut r, &mut renders, &mut computes);
        eqs!(computes => 4, ring::render_compute_targets(&r) => (Some(2), Some(4)));
        (r.render.ta_prior_compute, r.render.frag_prior_compute) = (5, 0);
        eqs!(ring::render_compute_targets(&r) => (None, None));
        let mut log = ok!(ComputeLog::new());
        let mk = |seq, ch, kick| ComputeMark { seq, kick, stamp: seq, ch };
        for (s, c, k) in [(1, 0, 10), (2, 1, 20), (3, 0, 11), (4, 2, 30)] { log.note(mk(s, c, k)); }
        let pk = [Some((50u32, 11u64)), Some((51, 20)), Some((52, 30))];
        eqs!(ckt(pk[0], log.through(2, 0)) => Some((50, 10)),
            ckt(pk[1], log.through(2, 1)) => Some((51, 20)),
            ckt(pk[2], log.through(2, 2)) => None);
        let (mut ta, mut fs) = ([(0u32, 0u64, 0u64); 8], [(0u32, 0u64, 0u64); 4]);
        type Dep = (u32, u64, u64);
        type Case<'a> = (Option<u64>, Option<u64>, bool, &'a [Dep], &'a [Dep]);
        let cases: [Case<'_>; 5] = [
            (Some(2), Some(4), false, &[(50, 10, 1), (51, 20, 1)], &[(50, 11, 1), (52, 30, 1)]),
            (None, Some(2), true, &[(50, 10, 1), (51, 20, 1)], &[]),
            (Some(2), Some(4), true, &[(50, 11, 1), (51, 20, 1), (52, 30, 1)], &[]),
            (Some(u64::MAX), None, false, &[(50, 11, 1), (51, 20, 1), (52, 30, 1)], &[]),
            (Some(u64::MAX), Some(4), false, &[(50, 11, 1), (51, 20, 1), (52, 30, 1)], &[]),
        ];
        for (tt, ft, prom, wta, wfs) in cases {
            let (tn, fn_) = rdeps(&log, &pk, tt, ft, prom, 1, &mut ta, &mut fs);
            eqs!(tn => wta.len(), &ta[..tn] => wta, fn_ => wfs.len(), &fs[..fn_] => wfs);
        }
        // No in-flight compute yields zero deps even with the all-compute target;
        // an empty ComputeLog still waits on every in-flight channel.
        let empty_log = ok!(ComputeLog::new());
        let (tn, fn_) = rdeps(
            &empty_log, &[None, None, None], Some(u64::MAX), None, false, 1, &mut ta, &mut fs,
        );
        eqs!(tn => 0, fn_ => 0);
        let (tn, fn_) = rdeps(
            &empty_log, &pk, Some(u64::MAX), None, false, 1, &mut ta, &mut fs,
        );
        eqs!(tn => 3, &ta[..tn] => &[(50, 11, 1), (51, 20, 1), (52, 30, 1)], fn_ => 0);
        let (mut long, n) = (ok!(ComputeLog::new()), COMPUTE_LOG as u64 + 3);
        for seq in 1..=n { long.note(mk(seq, 0, 500 + seq)); }
        eqs!(long.through(3, 0) => CompThrough::Newest,
            long.through(4, 0) => CompThrough::At(mk(4, 0, 504)),
            long.through(n, 1) => CompThrough::Newest);
        // Stale-slot hole guard: skipping seq LOG+1 must ignore 128-stale slot 1.
        let (mut ch, mut rh) = (ok!(ComputeLog::new()), ok!(RenderLog::new()));
        let rmk = |seq, pair, kick| RenderMark { seq, kick, stamp: seq, pair, initbm: false };
        for (s, k) in [(1, 10), (2, 11)] { ch.note(mk(s, 0, k)); rh.note(rmk(s, 0, k)); }
        for seq in 3..=(COMPUTE_LOG as u64) { ch.note(mk(seq, 1, 100 + seq)); }
        for seq in 3..=(RENDER_LOG as u64) { rh.note(rmk(seq, 1, 100 + seq)); }
        ch.note(mk(COMPUTE_LOG as u64 + 2, 1, 900));
        rh.note(rmk(RENDER_LOG as u64 + 2, 1, 900));
        eqs!(ch.through(5, 0) => CompThrough::Newest, ch.through(1, 0) => CompThrough::Newest,
            ch.through(5, 1) => CompThrough::At(mk(5, 1, 105)),
            rh.through(5, 0) => Through::Newest, rh.through(1, 0) => Through::Newest,
            rh.through(5, 1) => Through::At(rmk(5, 1, 105)));
    }

    #[test]
    fn test_progress_timeline_ordering() {
        use uapi::drm_aurora_queue_progress as Prog;
        let mut page = Prog { ring_cons: 0, pad: 0, completed_timeline: 0 };
        let (sa, sb) = (stamp_slot!(21, 0), stamp_slot!(22, 0));
        let ((f5, s5), (f6, _), (f7, s7), (f8, s8)) = (
            ok!(sa.push(false)), ok!(sb.push(true)), ok!(sb.push(true)), ok!(sa.push(false)),
        );
        // SAFETY: `page` outlives `tl` and `tl.detach()` runs before `page` drops.
        let tl = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page.completed_timeline) });
        let so = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        for (f, v) in [(&f5, 5), (&f6, 6), (&f7, 7), (&f8, 8)] {
            tl.arm_syncobj(ok!(shim::TimelineNode::new()), &so, f, f, v);
        }
        eqs!(page.completed_timeline => 0, sb.retire_hardirq(s7, 1) => 2,
            page.completed_timeline => 0, sa.retire_hardirq(s5, 1) => 1,
            page.completed_timeline => 7);
        tl.detach(); eqs!(sa.retire_hardirq(s8, 1) => 1, page.completed_timeline => 7);
    }

    #[test]
    fn test_packet_flags_match_stock() {
        use uapi::{
            drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD as AS_BUILD,
            drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS as NO_QUERY,
            drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_MATRIX as MATRIX,
            drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION as VISIBLE,
            drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT as DBIAS,
            drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES as FEW,
            drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT as MESH,
            drm_aurora_render_flags_DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING as NO_CLUSTER,
            drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES as EMPTY,
            drm_aurora_render_flags_DRM_AURORA_RENDER_SHADER_WRITES as WRITES,
            drm_aurora_render_flags_DRM_AURORA_RENDER_SPLIT_EMPTY_TILES as SPLIT,
            drm_aurora_render_flags_DRM_AURORA_RENDER_VERTEX_SCRATCH as SCRATCH,
            drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS as WHOLE,
        };
        const BASE_COMMON: u32 = EMPTY | DBIAS | FEW;
        const COMMON: u32 = BASE_COMMON | MESH;
        let render = |flags, lim: &ring::RenderLimits| pkt_decode_render(
            &uapi::drm_aurora_pkt_render {
                render_flags: flags, width_px: 64, height_px: 64, layers: 1, samples: 1,
                sample_size_bytes: 8, utile_width_px: 32, utile_height_px: 32,
                vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
                ..Default::default()
            },
            lim,
        );
        let compute = |flags, lim: &ring::RenderLimits| pkt_decode_compute(
            &uapi::drm_aurora_pkt_compute {
                cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
                compute_flags: flags, ..Default::default()
            },
            lim,
        );
        for (id, takes, ctakes) in [
            (0x8122, COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x6030, COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x6031, BASE_COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x6032, BASE_COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x6034, BASE_COMMON | SPLIT | NO_CLUSTER, AS_BUILD | NO_QUERY),
            (0x8132, COMMON | SPLIT, AS_BUILD | NO_QUERY),
            (0x8140, COMMON | SPLIT, AS_BUILD | NO_QUERY),
            (
                0x6050, COMMON | SPLIT | WRITES | WHOLE,
                MATRIX | VISIBLE | NO_QUERY | ring::COST_MASK,
            ),
        ] {
            let spec = ok!(chip::lookup_by_id(id));
            let lim = ring::RenderLimits::of(spec);
            checks!(render(takes, &lim).is_ok());
            for bit in 0..32 {
                let f = 1u32 << bit;
                let rexp = if takes & f != 0 { Ok(()) }
                    else if f == SCRATCH && spec.is_classic() { Err(EOPNOTSUPP) }
                    else { Err(EINVAL) };
                eqs!(render(f, &lim) => rexp,
                    compute(f, &lim) => if ctakes & f != 0 { Ok(()) } else { Err(EINVAL) });
            }
        }
        /* M1 and M2 refuse `SPLIT_EMPTY_TILES`; M3 and later and A18 Pro take it on every firmware.
         * `DRM_AURORA_FEAT_SPLIT_EMPTY_TILES` is reported exactly where it is taken. */
        let refuse = [0x8103, 0x6000, 0x6001, 0x6002, 0x8112, 0x6020, 0x6021, 0x6022];
        let take = [
            0x8122, 0x6030, 0x6031, 0x6032, 0x6034, 0x8132, 0x6040, 0x6041, 0x8140, 0x6050, 0x8142,
            0x8152,
        ];
        for spec in &chip::CHIPS {
            let takes = take.contains(&spec.chip_id);
            checks!(takes != refuse.contains(&spec.chip_id));
            let lim = ring::RenderLimits::of(spec);
            eqs!(render(SPLIT, &lim) => if takes { Ok(()) } else { Err(EINVAL) },
                lim.takes_split_empty_tiles() => takes);
        }
        /* M5 Ultra (J775D): firmware cross-queue waits and VISIBLE_COMPLETION are enabled,
         * while COMPUTE_PLACEMENT (COST_* hints and exact prior_compute > 1) stays off. */
        let j775d = ok!(chip::select_t6050(0x0b06_1100, 0x0002_040a));
        let j775d_lim = ring::RenderLimits::of(j775d);
        let j775d_ctakes = MATRIX | VISIBLE | NO_QUERY;
        for bit in 0..32 {
            let f = 1u32 << bit;
            eqs!(compute(f, &j775d_lim) => if j775d_ctakes & f != 0 { Ok(()) } else { Err(EINVAL) });
        }
        for (prior, exp) in [(0u64, Ok(())), (1, Ok(())), (2, Err(EINVAL))] {
            eqs!(
                pkt_decode_compute(
                    &uapi::drm_aurora_pkt_compute {
                        cdm_ctrl_stream_base: 0x10_0000_4000,
                        cdm_ctrl_stream_end: 0x10_0000_8000,
                        compute_flags: VISIBLE | NO_QUERY,
                        prior_compute: prior,
                        ..Default::default()
                    },
                    &j775d_lim,
                ) => exp
            );
        }
    }

    #[test] fn test_fw_wait_transitive_host_ts_and_settle() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{deferred_no_query_access, ForeignTsWriters, FwWaits, FOREIGN_TS_MAX};
        const VM: u32 = 12;
        let (slot_p, slot_q) = (stamp_slot!(31), stamp_slot!(32));
        let (f_p, s_p) = ok!(slot_p.push(true));
        let src_p = make_fw_src(31, 0x300, false, VM, 7, true);
        fence::export_source(&f_p, src_p);
        let (mut q_w, mut q_for) = (FwWaits::new(), ForeignTsWriters::new());
        let mut deps = [(0, 0, 0); 8];
        checks!(q_w.adopt(&f_p, VM, true), q_w.has_host_ts(), q_w.settled(false, 0, src_p.gen),
            q_for.can_record(&q_w));
        eqs!(q_w.take(false, 0, &mut deps) => 1);
        q_for.record(&q_w);
        let pending = q_for.first_pending();
        checks!(pending.is_some(), !slot_q.host_timestamps_pending());
        eqs!(pending.as_ref().map(|f| f.raw()) => Some(f_p.raw()));
        let (f_q1, s_q1) = ok!(slot_q.push(false));
        let exp_q = |f: &kernel::dma_fence::Fence, ts| {
            let s = make_fw_src(32, ts, true, VM, 7, slot_q.host_timestamps_pending());
            fence::export_source(f, s);
        };
        exp_q(&f_q1, 0x400);
        let snap = q_for.snapshot_pending();
        let foreign_f = ok!(snap[0].as_ref());
        eqs!(foreign_f.raw() => f_p.raw());
        let out_q1 = ok!(shim::OutFence::new()).arm(&[f_q1.raw(), foreign_f.raw()], None);
        eqs!(slot_q.retire_hardirq(s_q1, 1) => 1);
        let (mut r_w, mut q2_w, mut untaken) = (FwWaits::new(), FwWaits::new(), FwWaits::new());
        checks!(shim::fence_is_signaled(f_q1.raw()), !shim::fence_is_signaled(out_q1.raw()),
            !r_w.adopt(&out_q1, VM, false), q2_w.adopt(&out_q1, VM, true), q2_w.has_host_ts(),
            untaken.adopt(&f_p, VM, true), untaken.has_host_ts());
        let (f_q2, s_q2) = ok!(slot_q.push(false));
        exp_q(&f_q2, 0x401);
        let out_q2 = ok!(shim::OutFence::new()).arm(&[f_q2.raw(), f_p.raw()], None);
        eqs!(slot_p.retire_hardirq(s_p, 1) => 1);
        checks!(shim::fence_is_signaled(out_q1.raw()), !shim::fence_is_signaled(out_q2.raw()),
            q_for.first_pending().is_none(),
            untaken.settled(true, 0, src_p.gen), !untaken.has_host_ts(),
            q_w.settled(false, 0, src_p.gen), !q_w.has_host_ts(),
            r_w.adopt(&out_q2, VM, false), !r_w.has_host_ts());
        let mut cap_for = ForeignTsWriters::new();
        let mut cap_slots: KVec<kernel::sync::Arc<fence::StampSlot>> = KVec::new();
        let mut cap_stamps: KVec<u64> = KVec::new();
        for i in 0..=FOREIGN_TS_MAX {
            let slot = stamp_slot!(40 + i as u32);
            let (f, s) = ok!(slot.push(true));
            let src = make_fw_src(40 + i as u32, 0x500 + i as u64, false, VM, 7, true);
            fence::export_source(&f, src);
            let mut w = FwWaits::new();
            checks!(w.adopt(&f, VM, true));
            if i < FOREIGN_TS_MAX {
                checks!(cap_for.can_record(&w));
            } else {
                checks!(!cap_for.can_record(&w), w.first_host_ts_fence().is_some());
                eqs!(ok!(cap_slots.first()).retire_hardirq(*ok!(cap_stamps.first()), 1) => 1);
                checks!(cap_for.can_record(&w));
            }
            cap_for.record(&w);
            ok!(cap_slots.push(slot, GFP_KERNEL)); ok!(cap_stamps.push(s, GFP_KERNEL));
        }
        for (slot, s) in cap_slots.iter().zip(cap_stamps.iter()).skip(1) {
            eqs!(slot.retire_hardirq(*s, 1) => 1);
        }
        let mk_cmd = |ty, fl| {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = ty as u16; c.compute.compute_flags = fl; c
        };
        let r_cmd = mk_cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER, 0);
        let c_nqa = mk_cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE,
            uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS);
        let c_qa = mk_cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE, 0);
        checks!(!deferred_no_query_access(false, core::slice::from_ref(&r_cmd)),
            deferred_no_query_access(true, &[r_cmd.clone(), c_nqa.clone()]),
            !deferred_no_query_access(true, &[r_cmd, c_nqa, c_qa]));
        eqs!(slot_q.retire_hardirq(s_q2, 1) => 1);
    }

    #[test] fn test_compute_placement() {
        use queue::{compute_spread as sp, CompThrough as C, ComputeLog, ComputeMark};
        checks!(sp(ring::COST_HEAVY, false), !sp(ring::COST_LIGHT, true));
        for c in [0, ring::COST_AUTO] { checks!(!sp(c, false), sp(c, true)); }
        let mut log = ok!(ComputeLog::new());
        let mk = |seq, ch| ComputeMark { seq, ch, kick: 10 + seq, stamp: seq };
        for (seq, ch) in [(1, 1), (2, 0), (3, 1), (4, 2)] { log.note(mk(seq, ch)); }
        for (back, ch, exp) in [
            (3, 1, C::At(mk(1, 1))), (3, 2, C::Nothing), (2, 1, C::At(mk(3, 1))),
            (1, 2, C::Newest), (5, 1, C::Nothing), (0, 1, C::Nothing),
        ] { eqs!(log.compute_prior(5, back, ch) => exp); }
        log.note(mk(130, 0));
        eqs!(log.compute_prior(131, 130, 1) => C::Newest);
    }

    #[test] fn test_backlog_signal_during_arm_retry() {
        use queue::{backlog_arm_action as act, BacklogArmAction as A};
        eqs!(act(true, true, false, 1) => A::Done, act(true, true, false, 0) => A::Done,
            act(true, false, false, 1) => A::RetryNow, act(true, false, false, 0) => A::Kick,
            act(false, false, true, 1) => A::Kick, act(false, false, false, 1) => A::Done);
    }

    #[test]
    fn test_keep_plan_command_limit() {
        use queue::{After, KeepPlan, KeepReason, BUDGET_COMMANDS, LANES};
        let (cmd, why) = (ok!(ring::DecodedCmd::new_boxed()), (KeepReason::Barrier, 0));
        let mut plan = KeepPlan::new([true; LANES]);
        // Alternating lanes that wait for each other: one part per command.
        for i in 0..BUDGET_COMMANDS {
            let after = i.checked_sub(1).map(After::Part);
            ok!(plan.keep(i % LANES, &cmd, None, why, after));
        }
        eqs!(plan.parts.len() => BUDGET_COMMANDS,
            plan.keep(0, &cmd, None, why, None).err() => Some(EINVAL));
    }

    #[test]
    fn test_sksm_ring_room_on_worker() {
        use queue::{
            consume_wait as w, install_slice_ns as sl, ConsumeWait as W, RING_ROOM_LIMIT_NS as B,
        };
        eqs!(B => 40 * 250_000, w(false, true, 0, B) => W::KeepForWorker,
            w(false, false, B - 1, B) => W::RetryLater, w(false, false, B, B) => W::TimedOut,
            sl(0, B) => B, sl(B - 1_000, B) => 1_000);
    }

    #[test]
    fn test_classic_ring_room_on_worker() {
        use fw::SubmitRing::Classic;
        use queue::{
            classic_room_rings as r, consume_wait as w, ConsumeWait as W, RING_ROOM_LIMIT_NS as B,
        };
        checks!(r(true) == (Classic(2), None), r(false) == (Classic(1), Some(Classic(0))));
        eqs!(w(false, true, 0, B) => W::KeepForWorker,
            w(false, false, B - 1, B) => W::RetryLater, w(false, false, B, B) => W::TimedOut);
    }

    #[test]
    fn test_m5_compute_fanout() {
        use queue::pick_compute_channel as p;
        let mut c = ring::DecodedCmd::zeroed();
        let (two, three) = ([(2, 1), (1, 2)], [(2, 1), (1, 2), (0, 0)]);
        eqs!(c.compute.compute_flags => 0, p(&c, false, true, &two[..1], true, true) => None,
            p(&c, false, true, &two, false, true) => Some(1),
            p(&c, false, true, &two, true, true) => None,
            p(&c, false, true, &three, false, false) => Some(2),
            p(&c, false, true, &two, true, false) => Some(1),
            p(&c, true, true, &two, true, true) => Some(0),
            p(&c, false, false, &two, true, true) => Some(0));
        c.compute.prior_compute = 1;
        eqs!(p(&c, false, true, &two, true, true) => Some(0));
    }

    #[test]
    fn test_hal200_render_topology() {
        let mut wide = *ok!(chip::lookup_by_id(0x6041));
        wide.flags |= chip::CHIP_F_RENDER_ATTACHMENTS;
        for (clusters, cores, pairs) in [(4, 32, 2), (4, 40, 1), (2, 20, 1), (4, 0, 1)] {
            eqs!(wide.queue_render_pairs(clusters, cores) => pairs);
            let lim = ring::RenderLimits::for_queue(&wide, pairs);
            eqs!(lim.render_prior => true, lim.attachments => pairs == 2);
        }
        wide.flags &= !chip::CHIP_F_RENDER_CROSS_WAITS;
        eqs!(wide.queue_render_pairs(4, 32) => 1);
        for id in [0x8122, 0x8132, 0x6040, 0x8140] {
            eqs!(ok!(chip::lookup_by_id(id)).queue_render_pairs(4, 32) => 1);
        }
    }

    #[test]
    fn test_classic_fragment_attachments() {
        for (id, classic) in [(0x8122, true), (0x8132, true), (0x6030, true), (0x8140, false)] {
            eqs!(ring::RenderLimits::of(ok!(chip::lookup_by_id(id))).attachments => classic);
        }
        let ranges = [(0x10_d700_0040u64, 0x10_d700_0040 + 0x7e_9000),
            (0x10_d500_0000, 0x10_d500_0000 + 0x80), (0x10_d600_0000, 0x10_d600_0000 + 0x1f_a400)];
        for (g15, fin) in [(false, 0x288usize), (true, 0x280)] {
            let mut q = [0u8; 0x380];
            cmd::encode_classic_fs_attachments(&mut q, g15, &ranges);
            check_words!(rd64, &q; 0xa8 => 0x10_d700_0000, 0xb8 => 0x10_d500_0000);
            check_words!(rd32, &q; 0xb0 => 0x7e_9080 / 128, 0xb4 => 0x0001_0018, 0xc0 => 1,
                0xd0 => 0x1f_a400 / 128, 0x1a8 => 3);
            eqs!(q.get(fin + 0xa4).copied() => Some(1));
            q = [0u8; 0x380]; cmd::encode_classic_fs_attachments(&mut q, g15, &[]);
            eqs!(rd32(&q, 0x1a8) => 0, q.get(fin + 0xa4).copied() => Some(0));
        }
    }

    #[test]
    fn test_render_pair_independent_burst() {
        use queue::{cross_pair_prior, independent_render_burst as irb, render_pair};
        let d = queue::render_depth(true, 2);
        let mk = |rseq: u64, prior: u64, att: u64| {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
            (c.rseq, c.render.ta_prior_render, c.render.frag_prior_render) = (rseq, prior, prior);
            (c.attachments.ranges[0], c.attachments.count) = ((att, att + 0x1000), 1); c
        };
        let (mut burst, mut chain) = (KVec::new(), KVec::new());
        for i in 0..6u64 {
            ok!(burst.push(mk(11 + i, 1 + i, 0x10_0000 + i * 0x10000), GFP_KERNEL));
            ok!(chain.push(mk(11 + i, 1, 0x10_0000 + i * 0x10000), GFP_KERNEL));
        }
        let (mut pairs, mut seq, mut picked) = ([(0usize, 0u64, false); 2], 0u64, [0usize; 6]);
        for ci in 0..6usize {
            checks!(irb(&burst, ci), burst[ci].render.ta_prior_render != 0);
            let p = render_pair(&pairs, d, None, true);
            picked[ci] = p; seq += 1; pairs[p].0 += 1; pairs[p].1 = seq;
            if ci > 0 { eqs!(cross_pair_prior(&burst[ci], true) => Some(10)); }
        }
        eqs!(picked => [0, 1, 0, 1, 0, 1], (pairs[0].0, pairs[1].0) => (3, 3));
        let (mut dep, mut dseq) = ([(0usize, 0u64, false); 2], 0u64);
        for ci in 0..6usize {
            checks!(!irb(&chain, ci));
            let p = render_pair(&dep, d, None, false);
            eqs!(p => 0); dseq += 1; dep[p].0 += 1; dep[p].1 = dseq;
        }
        let (mut ov, mut med) = (KVec::new(), KVec::new());
        for c in [mk(11, 1, 0x10_0000), mk(12, 2, 0x10_0800)] { ok!(ov.push(c, GFP_KERNEL)); }
        eqs!((dep[0].0, dep[1].0) => (6, 0),
            render_pair(&[(1, 1, false), (0, 0, false)], d, Some(0), true) => 0);
        let mut comp = ring::DecodedCmd::zeroed();
        comp.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        (comp.rseq, comp.cseq, comp.compute.prior_render) = (11, 1, 1);
        let mut r1 = mk(12, 2, 0x20_0000); (r1.cseq, r1.render.ta_prior_compute) = (1, 1);
        for c in [mk(11, 1, 0x10_0000), comp, r1] { ok!(med.push(c, GFP_KERNEL)); }
        checks!(!irb(&ov, 0), !irb(&ov, 1), !irb(&med, 0), !irb(&med, 2));
    }

    #[test]
    fn test_render_live_pair_indexing() {
        use queue::{clear_live_render_pair as clr, find_live_render_overlap as find};
        use queue::LiveRender as LR;
        let mut cmd = ring::DecodedCmd::zeroed();
        (cmd.attachments.ranges[0], cmd.attachments.count) = ((0x10_0000, 0x10_1000), 1);
        let a = ok!(queue::Footprint::of(&cmd));
        let mk = |stamp, seq, ord, fs_kick| Some(LR { stamp, seq, ord, fs_kick, footprint: a });
        let (mut l1, mut l2) = (KVVec::new(), KVVec::new());
        ok!(l1.resize(64, None, GFP_KERNEL)); ok!(l2.resize(64, None, GFP_KERNEL));
        l1[45] = mk(45, 10, 45, (7, 0x4500));
        eqs!(find(&l1, 1, [0, u64::MAX], &a, Some(0), 0) => Some((0, (7, 0x4500), 45)),
            find(&l1, 1, [0, u64::MAX], &a, None, 0) => Some((0, (7, 0x4500), 45)));
        clr(&mut l1, 1, 1); checks!(l1[45].is_some());
        clr(&mut l1, 0, 1); checks!(l1[45].is_none());
        (l2[5], l2[32 + 9]) = (mk(5, 1, 5, (3, 0x500)), mk(9, 2, 12, (4, 0x900)));
        eqs!(find(&l2, 2, [0, 0], &a, Some(0), 0) => Some((0, (3, 0x500), 5)),
            find(&l2, 2, [0, 0], &a, Some(1), 0) => Some((1, (4, 0x900), 12)));
        clr(&mut l2, 0, 2); checks!(l2[5].is_none(), l2[32 + 9].is_some());
        clr(&mut l2, 1, 2); checks!(l2[32 + 9].is_none());
    }

    #[test]
    fn test_render_join() {
        use queue::{render_join as rj, render_pair as rp, Footprint};
        let fp = |start: u64, whole: bool| {
            let mut c = ring::DecodedCmd::zeroed();
            (c.attachments.ranges[0], c.attachments.count) = ((start, start + 0x1000), 1);
            if whole {
                c.render.render_flags =
                    uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS;
            }
            Footprint::of(&c)
        };
        checks!(Footprint::of(&ring::DecodedCmd::zeroed()).is_none());
        let (mine, near) = (ok!(fp(0, false)), ok!(fp(0x800, false)));
        let (nearer, far) = (ok!(fp(0x400, false)), ok!(fp(0x10000, false)));
        let (whole, d) = (ok!(fp(0, true)), queue::render_depth(true, 2));
        eqs!(rj(&mine, [(1, 3, &near)]) => Some(1), rj(&mine, [(1, 3, &far)]) => None,
            rj(&mine, [(0, 5, &near), (1, 9, &nearer)]) => Some(1),
            rj(&mine, [(0, 9, &near), (1, 5, &nearer)]) => Some(0),
            rj(&whole, [(0, 3, &ok!(fp(0xfff, true)))]) => Some(0),
            rj(&whole, [(0, 3, &ok!(fp(0x1000, true)))]) => None,
            rj(&whole, [(0, 3, &near)]) => Some(0),
            rp(&[(3, 5, false), (1, 6, false)], d, Some(0), false) => 0,
            rp(&[(d, 5, false), (1, 6, false)], d, Some(0), false) => 1,
            rp(&[(d, 5, false), (d, 6, false)], d, Some(0), false) => 0);
    }

    /// Two queues of a VM on one pipe never wait on the host for each other, and complete in
    /// ring order; on two pipes the firmware limit still holds one of them back.
    #[test]
    fn test_classic_shared_compute_ring() {
        use kernel::dma_fence::{Fence, RawDmaFence};
        let ctx = |f: &Fence| shim::fence_context_seqno(f.raw()).0;
        let sig = |f: &Fence| shim::fence_is_signaled(f.raw());
        let (now, vm, other_vm) = (1_000u64, 1u32, 2u32);
        let (ring, second) = (stamp_slot!(1), stamp_slot!(2));
        let pipe = ring.fence_context();
        let second_pipe = second.fence_context();
        checks!(pipe != second_pipe);
        let mut tr = ok!(fw::ClassicEngineTrack::new());

        /* Queues A and B in turn: nothing blocks the next one, though A's work is in flight. */
        let ((a1, sa1), (b1, sb1)) = (ok!(ring.push(true)), ok!(ring.push(true)));
        ok!(tr.note_compute_for_test(vm, a1.clone(), false));
        checks!(tr.compute_local_blocker(vm, pipe, false, 1, now).is_none());
        ok!(tr.note_compute_for_test(vm, b1.clone(), false));
        checks!(tr.compute_local_blocker(vm, pipe, false, 1, now).is_none());
        let (a2, sa2) = ok!(ring.push(true));
        ok!(tr.note_compute_for_test(vm, a2.clone(), false));

        /* A pipe of its own would wait for them, except where the VM may run two. */
        checks!(tr.compute_local_blocker(vm, second_pipe, false, 1, now).flatten().is_some(),
                tr.compute_local_blocker(vm, second_pipe, false, 2, now).is_none());
        /* Another VM is not held back. */
        checks!(tr.compute_local_blocker(other_vm, second_pipe, false, 1, now).is_none());

        /* The stamps rise over both queues, and the fences signal in that order. */
        checks!(sa1 < sb1, sb1 < sa2, ctx(&a1) == ctx(&b1), ctx(&b1) == ctx(&a2));
        let seq = |f: &Fence| shim::fence_context_seqno(f.raw()).1;
        checks!(seq(&a1) < seq(&b1), seq(&b1) < seq(&a2));
        eqs!(ring.retire_hardirq(sa1, 1) => 1);
        checks!(sig(&a1), !sig(&b1), !sig(&a2));
        eqs!(ring.retire_hardirq(sa2, 1) => 2);
        checks!(sig(&b1), sig(&a2));

        /* Ray tracing and other compute of a VM still do not overlap, whichever queue sends it. */
        let (plain, _) = ok!(ring.push(true));
        ok!(tr.note_compute_for_test(vm, plain.clone(), false));
        let wait = ok!(ok!(tr.compute_local_blocker(vm, pipe, true, 1, now)));
        eqs!(wait.raw() => plain.raw());
        ring.abort_all(ECANCELED);
        let (traced, _) = ok!(ring.push(true));
        ok!(tr.note_compute_for_test(vm, traced.clone(), true));
        let wait = ok!(ok!(tr.compute_local_blocker(vm, pipe, false, 1, now)));
        eqs!(wait.raw() => traced.raw());
        ring.abort_all(ECANCELED);
    }

    /// Waits for one ring merge to the latest, which must not lose the timestamps that the host
    /// has yet to write for a command of another queue before it.
    #[test]
    fn test_classic_shared_ring_host_ts() {
        use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
        const VM: u32 = 9;
        let ring = stamp_slot!(1);
        let submit = |own: &mut queue::OwnCompute, ts: bool| {
            let mut prep = Value::value(ring.prepare(true))?;
            let writes = if ts {
                Some(Value::value(fence::TsDropNode::new(KVec::new()))?)
            } else { None };
            let (f, stamp) = Value::value(ring.push_full(&mut prep, writes, fence::FwTimes::None))?;
            own.publish(stamp, ts);
            fence::export_source(&f, own.source(&ring, 15, VM, 4));
            Some((f, stamp))
        };
        /* Whether a new command takes a wait for `f` in firmware, and with timestamps pending. */
        let takes = |f: &Fence, no_query_access: bool| {
            let mut w = queue::FwWaits::new();
            (w.adopt(f, VM, no_query_access), w.has_host_ts())
        };

        let (mut a, mut b) = (queue::OwnCompute::default(), queue::OwnCompute::default());
        let ((a1, sa1), (b1, _)) = (ok!(submit(&mut a, true)), ok!(submit(&mut b, false)));
        checks!(b.timestamps_writer(&ring).is_none(), ring.host_timestamps_pending());
        let src = ok!(sksm_fw_src(&b1));
        eqs!((src.qid, src.ts, src.vm, src.gen) => (15, u64::from(b.target()), VM, 4));

        /* C waits for B1, which came after A1 on the ring; for both in one fence; and for a
         * timeline of both. If it reads queries, it must wait for the host each time. */
        let both = ok!(shim::OutFence::new()).arm(&[a1.raw(), b1.raw()], None);
        let tl = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        tl.add_point(ok!(FenceChain::new()), &a1, 1);
        tl.add_point(ok!(FenceChain::new()), &b1, 2);
        let line = ok!(tl.fence_get());
        for f in [&b1, &both, &line] {
            eqs!(takes(f, false) => (false, false), takes(f, true) => (true, true));
        }

        /* With them written, the ring's commands are waited for in firmware again. */
        eqs!(ring.retire_hardirq(sa1, 1) => 1);
        let (b2, _) = ok!(submit(&mut b, false));
        eqs!(takes(&b2, false) => (true, false));
        ring.abort_all(ECANCELED);
    }

    /// A failed command cancels one that waits for it from another queue on the same ring, and
    /// no other command there or on another VM's ring.
    #[test]
    fn test_classic_shared_ring_failure() {
        use kernel::dma_fence::RawDmaFence;
        let (ring, other) = (stamp_slot!(1), stamp_slot!(2));
        let ((a, sa), (o, so)) = (ok!(ring.push(true)), ok!(other.push(true)));
        let ((b, sb), (c, sc)) = (ok!(ring.push(true)), ok!(ring.push(true)));
        ring.set_producer(sb, &a);
        checks!(ring.fail_entry(sa, EIO));
        eqs!(ring.retire_hardirq(sc, 1) => 2, other.retire_hardirq(so, 1) => 1);
        eqs!(shim::fence_error(a.raw()) => EIO.to_errno(),
             shim::fence_error(b.raw()) => ECANCELED.to_errno(),
             shim::fence_error(c.raw()) => 0, shim::fence_error(o.raw()) => 0);
    }

    #[test]
    fn test_leaf_error_during_signal_check() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::dma_fence::{Fence, FenceContexts, FenceObject, FenceOps, RawDmaFence};

        struct LateError(AtomicU32);

        #[vtable]
        impl FenceOps for LateError {
            fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
                c"aurora-test"
            }

            fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
                c"late-error"
            }

            fn signaled(self: &FenceObject<Self>) -> bool {
                if self.0.fetch_sub(1, Ordering::Relaxed) != 1 {
                    return false;
                }
                self.set_error(EIO);
                true
            }
        }

        let ctx = ok!(FenceContexts::new(1, c"aurora-test", kernel::static_lock_class!()));
        for poll in [1, 2] {
            let obj = ok!(ctx.new_fence(0, LateError(AtomicU32::new(poll))));
            let f = Fence::from_fence(&obj);
            eqs!(shim::fence_leaves(&f, &mut [None]) => None,
                 shim::fence_error(f.raw()) => EIO.to_errno());
        }
    }

    #[test]
    fn test_sksm_event7_decode() {
        use abi::SksmEvent7 as Ev;
        let fault = [1, 2, 0x39, 0x300, 0xffff_fc00, 1];
        eqs!(
            abi::decode_sksm_event7(&fault, false) => Ev::ComputeFault { qid: 0x39, stamp: 0x300 },
            abi::decode_sksm_event7(&fault, true) =>
                Ev::ChannelError { class: 1, engine: abi::ENGINE_COMPUTE, qid: 0x39, stamp: 0x300 },
            abi::decode_sksm_event7(&[0, 1, 46, 0x301], true) =>
                Ev::ChannelError { class: 0, engine: 1, qid: 46, stamp: 0x301 },
        );
        for (w, m5) in [
            (&[1u32, 2, 128, 0x300][..], false), (&[1, 2, 128, 0x300][..], true),
            (&[1, 2][..], false), (&[1, 2][..], true), (&[1, 2, 9, 0x301][..], false),
            (&[5, 0, 1, 0x301][..], true), (&[0, 3, 1, 0x301][..], true),
        ] { eqs!(abi::decode_sksm_event7(w, m5) => Ev::Unknown); }
    }

    #[test]
    fn test_m5_compute_resources_decode() {
        use core::mem::size_of;
        let policy = ok!(j714s_policy());
        let res = ring::PlanResources {
            policy: &policy, priority: 2, render: true, render_v2: false,
        };
        let dec = |b: &[u8], r: Option<&ring::PlanResources<'_>>| {
            ring::decode_packet(b, &ring::RenderLimits::KUNIT, r)
        };
        let mixed = [program(0, 0, 0, 0, 0, 64), program(512, 128, 64, 256, 16384, 256)];
        let mut buf = kbuf!(uapi::DRM_AURORA_MAX_PKT_BYTES as usize);

        let n = compute_resources_packet(&mut buf, &mixed, |_| {});
        let cmd = ok!(dec(ok!(buf.get(..n)), Some(&res)));
        let want_c =
            ok!(plan_of(&policy, &[[0, 0, 0, 0, 0, 64], [512, 128, 64, 256, 16384, 256]], 2));
        checks!(cmd.has_resources);
        eqs!(cmd.compute_plan => want_c, dec(ok!(buf.get(..n)), None).err() => Some(EOPNOTSUPP));
        for cnt in [1u16, 0, 3] {
            let n = compute_resources_packet(&mut buf, &mixed, |h| h.count = cnt);
            eqs!(dec(ok!(buf.get(..n)), Some(&res)).err() => Some(EINVAL));
        }
        let (mut flagged, mut padded) = (mixed, mixed);
        flagged[1].flags = 1;
        padded[0].pad = 1;
        for bad in [
            &flagged[..], &padded[..], &[program(0, 0, 0, 0, 0, 0)][..],
            &[program(0x80_0000, 0, 0, 0, 0, 64)][..],
        ] {
            let n = compute_resources_packet(&mut buf, bad, |_| {});
            eqs!(dec(ok!(buf.get(..n)), Some(&res)).err() => Some(EINVAL));
        }
        let n = compute_resources_packet(&mut buf, &mixed, |h| h.size_bytes += 8);
        ok!(buf.get_mut(4..8)).copy_from_slice(&((n + 8) as u32).to_le_bytes());
        ok!(buf.get_mut(n..n + 8)).fill(0);
        eqs!(dec(ok!(buf.get(..n + 8)), Some(&res)).err() => Some(EINVAL));

        let n = compute_resources_packet(&mut buf, &mixed[..1], |_| {});
        let ssz = size_of::<uapi::drm_aurora_sub_hdr>();
        let sub_len = ssz + size_of::<uapi::drm_aurora_compute_program>();
        let (head, tail) = buf.split_at_mut(n);
        ok!(tail.get_mut(..sub_len)).copy_from_slice(ok!(head.get(n - sub_len..n)));
        ok!(buf.get_mut(4..8)).copy_from_slice(&((n + sub_len) as u32).to_le_bytes());
        eqs!(dec(ok!(buf.get(..n + sub_len)), Some(&res)).err() => Some(EINVAL));

        let hdr_sz = size_of::<uapi::drm_aurora_pkt_hdr>()
            + size_of::<uapi::drm_aurora_pkt_render>();
        let render = uapi::drm_aurora_pkt_render {
            width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 32,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        let rpkt = |b: &mut [u8], sub_ty: u16, ent: &[u8], count: u16| {
            let sub_b = ssz + ent.len();
            let rhdr = uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                flags: 0, size_bytes: (hdr_sz + sub_b) as u32,
            };
            let sub = uapi::drm_aurora_sub_hdr { type_: sub_ty, count, size_bytes: sub_b as u32 };
            b.fill(0);
            let mut off = put_pod(b, 0, &rhdr);
            off = put_pod(b, off, &render);
            off = put_pod(b, off, &sub);
            ok!(b.get_mut(off..off + ent.len())).copy_from_slice(ent);
            off + ent.len()
        };
        let sub_res = uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES as u16;
        let sub_v2 = uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RENDER_PROGRAMS_V2 as u16;
        let entry = |stage, aux| uapi::drm_aurora_render_program {
            secondary_bytes: 128, linked_bytes: 64, minimum_primary_bytes: 256,
            ..rprog(stage, 512, aux, 0, if stage == 1 { 128 } else { 0 }, 0)
        };
        let entries = [entry(0, 0), entry(1, 2)];
        const R1_SZ: usize = size_of::<uapi::drm_aurora_render_program>();
        let mut bytes = [0u8; 2 * R1_SZ];
        let o0 = put_pod(&mut bytes, 0, &entries[0]);
        put_pod(&mut bytes, o0, &entries[1]);
        let n = rpkt(&mut buf, sub_res, &bytes, 2);
        let cmd = ok!(dec(ok!(buf.get(..n)), Some(&res)));
        let want_r1 = ok!(policy.plan_render(
            entries.iter().map(resources::RenderProgram::from_uapi), 2, 0,
        ));
        let comp_only = ring::PlanResources { render: false, ..res };
        checks!(cmd.has_resources);
        eqs!(
            cmd.render_plan => want_r1,
            dec(ok!(buf.get(..n)), Some(&comp_only)).err() => Some(EOPNOTSUPP),
            dec(ok!(buf.get(..n)), None).err() => Some(EOPNOTSUPP),
        );
        let mut cb = [0u8; size_of::<uapi::drm_aurora_compute_program>()];
        put_pod(&mut cb, 0, &program(0, 0, 0, 0, 0, 64));
        let mut br = [0u8; R1_SZ];
        put_pod(&mut br, 0, &entry(2, 0));
        for (sl, cnt) in [
            (&bytes[..], 1u16), (&bytes[..], 3), (&[][..], 0), (&cb[..], 1), (&br[..], 1),
        ] {
            let n = rpkt(&mut buf, sub_res, sl, cnt);
            eqs!(dec(ok!(buf.get(..n)), Some(&res)).err() => Some(EINVAL));
        }

        let mesh_f = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_MESH;
        let obj_f = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_OBJECT;
        let task_f = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_TASK;
        let v2 = |legacy, threads, usage_flags| uapi::drm_aurora_render_program_v2 {
            legacy, threads, usage_flags,
        };
        let staged = uapi::drm_aurora_render_program { threadgroup_bytes: 0x4000, ..entry(0, 0) };
        let entries_v2 = [
            v2(entries[0], 0, 0), v2(entries[1], 0, 0),
            v2(staged, 64, mesh_f), v2(staged, 32, obj_f | task_f),
        ];
        const V2_SZ: usize = size_of::<uapi::drm_aurora_render_program_v2>();
        let mut bytes_v2 = [0u8; 4 * V2_SZ];
        for (i, e) in entries_v2.iter().enumerate() { put_pod(&mut bytes_v2, i * V2_SZ, e); }
        let res_v2 = ring::PlanResources { render_v2: true, ..res };
        let n = rpkt(&mut buf, sub_v2, &bytes_v2, 4);
        let cmd = ok!(dec(ok!(buf.get(..n)), Some(&res_v2)));
        let want_v2 = ok!(policy.plan_render(
            entries_v2.iter().map(|e| resources::RenderProgram::from_uapi_v2(e).map(|(p, _)| p)),
            2, 0,
        ));
        checks!(cmd.has_resources);
        eqs!(
            cmd.render_plan.mesh_class => resources::MESH_CLASS_TASK,
            cmd.render_plan =>
                resources::RenderPlan { mesh_class: resources::MESH_CLASS_TASK, ..want_v2 },
        );
        let n2 = rpkt(&mut buf, sub_v2, &bytes_v2[..2 * V2_SZ], 2);
        eqs!(
            ok!(dec(ok!(buf.get(..n2)), Some(&res_v2))).render_plan => want_r1,
            dec(ok!(buf.get(..n2)), Some(&res)).err() => Some(EOPNOTSUPP),
        );
        let n3 = rpkt(&mut buf, sub_v2, &bytes_v2[..3 * V2_SZ], 3);
        eqs!(
            ok!(dec(ok!(buf.get(..n3)), Some(&res_v2))).render_plan.mesh_class
                => resources::MESH_CLASS_MESH
        );
        let nb = rpkt(&mut buf, sub_v2, &bytes, 2);
        eqs!(dec(ok!(buf.get(..nb)), Some(&res_v2)).err() => Some(EINVAL));

        eqs!(ring::MAX_COMPUTE_PROGRAMS => 509);
        let mut many: KVec<uapi::drm_aurora_compute_program> = KVec::new();
        for i in 0..ring::MAX_COMPUTE_PROGRAMS as u32 {
            ok!(many.push(program(i * 16, 0, 0, 0, 0, 64), GFP_KERNEL));
        }
        let n = compute_resources_packet(&mut buf, &many, |_| {});
        checks!(n <= uapi::DRM_AURORA_MAX_PKT_BYTES as usize, n > 512);
        let ring_bytes = 2 * uapi::DRM_AURORA_MAX_PKT_BYTES as usize;
        let mut ring_mem = kbuf!(ring_bytes);
        ok!(ring_mem.get_mut(..n)).copy_from_slice(ok!(buf.get(..n)));
        let (mut cons, mut pkt_buf) = (0u32, kbuf!(ring::MAX_PKT_BYTES as usize));
        let (cmd, is_nop) = ok!(ok!(ring::read_next(
            ring::RingView::from_slice(&ring_mem), ring_bytes as u32 - 1, &mut cons, n as u32,
            &mut pkt_buf, &ring::RenderLimits::KUNIT, Some(&res),
        )));
        let last = (ring::MAX_COMPUTE_PROGRAMS as u32 - 1) * 16;
        checks!(!is_nop, cmd.has_resources);
        eqs!(cmd.compute_plan => ok!(plan_of(&policy, &[[last, 0, 0, 0, 0, 64]], 2)));

        ok!(many.push(program(0, 0, 0, 0, 0, 64), GFP_KERNEL));
        let mut big = kbuf!(ring_bytes);
        let n = compute_resources_packet(&mut big, &many, |_| {});
        checks!(n > uapi::DRM_AURORA_MAX_PKT_BYTES as usize);
        eqs!(dec(ok!(big.get(..n)), Some(&res)).err() => Some(EINVAL));
    }

    #[test]
    fn test_keep_plan_empty_kick() {
        use queue::{KeepPlan, KeepReason, LANE_COMPUTE, LANE_RENDER};
        let why = (KeepReason::Waits, 0);
        let mut empty = KeepPlan::new([true, true]);
        ok!(empty.ensure_part(why));
        let part = ok!(empty.parts.first());
        eqs!(empty.parts.len() => 1, part.lane => LANE_RENDER);
        checks!(part.cmds.is_empty(), part.after.is_none());
        let mut work = KeepPlan::new([true, true]);
        ok!(work.keep(LANE_COMPUTE, &ring::DecodedCmd::zeroed(), None, why, None));
        ok!(work.ensure_part(why));
        let part = ok!(work.parts.first());
        eqs!(work.parts.len() => 1, (part.lane, part.cmds.len()) => (LANE_COMPUTE, 1));
    }

    #[test]
    fn test_classic_keep_mixed_kick() {
        use queue::{KeepPlan, KeepReason, LANE_RENDER};

        let limits = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8132)));
        let mut buf = wire_buf(32768);
        let mut pkt = wire_buf(ring::MAX_PKT_BYTES as usize);
        let mut cmd = ok!(ring::DecodedCmd::new_boxed());
        for (count, nr) in [(35usize, 14usize), (44, 18), (64, 18)] {
            let mut end = 0;
            for i in 0..count {
                end += mixed_kick_packet(ok!(buf.get_mut(end..)), i < 2 * nr && i % 2 == 0);
            }
            let mut plan = KeepPlan::new([true, true]);
            ok!(plan.reserve_classic(count));
            let parts = plan.parts.as_ptr();
            let reserved = ok!(plan.classic_cmds.as_ref());
            let (ptr, cap) = (reserved.as_ptr(), reserved.capacity());
            checks!(cap >= count, plan.parts.capacity() >= 1);
            let (mut cons, mut renders, mut computes, mut index) = (0, 0, 0, 0);
            while let Some(nop) = ok!(ring::read_next_into(
                ring::RingView::from_slice(&buf), buf.len() as u32 - 1, &mut cons, end as u32,
                &mut pkt, &limits, None, &mut cmd,
            )) {
                checks!(!nop);
                ring::number(&mut cmd, &mut renders, &mut computes);
                ok!(plan.keep(LANE_RENDER, &cmd, None, (KeepReason::Waits, index), None));
                index += 1;
            }
            eqs!(cons => end as u32, plan.parts.len() => 1, index => count);
            checks!(parts == plan.parts.as_ptr());
            let cmds = &ok!(plan.parts.first()).cmds;
            checks!(ptr == cmds.as_ptr(), cap == cmds.capacity());
            for (i, c) in cmds.iter().enumerate() {
                let n = (i + 1) as u64;
                let render = n.div_ceil(2).min(nr as u64);
                eqs!((c.rseq, c.cseq) => (render, n - render));
            }
            // A rewritten ring cannot force a growth allocation on the second scan.
            eqs!(plan.keep(LANE_RENDER, &cmd, None, (KeepReason::Waits, count), None).err()
                => Some(EINVAL));
            eqs!(ok!(queue::drain_classic_for_test(ok!(plan.parts.pop()))) => (32, count));
        }
    }

    #[test]
    fn test_keep_plan_lanes() {
        use queue::{After, KeepPlan, KeepReason, LANE_COMPUTE, LANE_RENDER};
        let (c, why) = (ring::DecodedCmd::zeroed(), (KeepReason::BehindEngine, 0));
        let mut p = KeepPlan::new([true, false]);
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        eqs!(
            p.parts.len() => 1, p.parts.first().map(|x| x.cmds.len()) => Some(2),
            p.held => [true, false],
        );
        let after = p.after_other(LANE_COMPUTE, Some(7));
        checks!(matches!(after, Some(After::Part(0))));
        ok!(p.keep(LANE_COMPUTE, &c, None, (KeepReason::Barrier, 2), after));
        ok!(p.keep(LANE_RENDER, &c, None, why, None));
        eqs!(
            p.parts.len() => 3, p.held => [true, true],
            p.parts.get(1).map(|x| x.lane) => Some(LANE_COMPUTE),
            p.parts.get(2).map(|x| (x.lane, x.cmds.len())) => Some((LANE_RENDER, 1)),
        );
        let mut q = KeepPlan::new([true, false]);
        checks!(
            matches!(p.parts.get(1).and_then(|x| x.after), Some(After::Part(0))),
            matches!(q.after_other(LANE_COMPUTE, Some(7)), Some(After::Seq(7))),
            q.after_other(LANE_COMPUTE, None).is_none(),
        );
    }

    #[test]
    fn test_ring_barrier_bits() {
        let mut c = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        eqs!(ring::barrier_bits(&c) => 0);
        c.compute.prior_render = 1;
        eqs!(ring::barrier_bits(&c) => 1);
        c.compute.prior_compute = 1;
        eqs!(ring::barrier_bits(&c) => 3);
        let mut r = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        r.render.ta_prior_compute = 1;
        eqs!(ring::barrier_bits(&r) => 0b00_1010);
        r.render.frag_prior_render = 1;
        eqs!(ring::barrier_bits(&r) => 0b01_1011);
    }

    #[test]
    fn test_other_pair_render_prior() {
        let mut c = ring::DecodedCmd::zeroed();
        c.rseq = 7;
        for (frag, ta, cross, want) in [
            (0, 0, true, Some(0)), (4, 0, true, Some(3)), (4, 0, false, None),
            (4, 2, true, Some(5)), (1, 2, true, None), (0, 7, true, None),
        ] {
            c.render.frag_prior_render = frag;
            c.render.ta_prior_render = ta;
            eqs!(queue::cross_pair_prior(&c, cross) => want);
        }
    }

    /// Classic tiling waits only on `ta_prior_render` so fragment-only dependencies stay on
    /// `CL_R_FS_RING_OFF` (`classic_fs_prior_wait`) and tiling overlaps earlier fragment passes.
    #[test]
    fn test_classic_ta_fs_wait() {
        use queue::{RenderLog, RenderMark};
        let wait_pair = |log: &RenderLog, ta: u64, frag: u64, own: RenderMark, retired: u64,
                         initbm: bool| {
            let mut c = ring::DecodedCmd::zeroed();
            c.rseq = own.seq;
            c.render.ta_prior_render = ta;
            c.render.frag_prior_render = frag;
            let ta_w = queue::classic_ta_fs_wait(log, &c, own, retired, initbm);
            let fs_w = queue::classic_fs_prior_wait(log, &c, own, ta_w, retired, initbm);
            (ta_w, fs_w)
        };
        let wait = |log: &RenderLog, ta: u64, frag: u64, own: RenderMark, retired: u64,
                    initbm: bool| wait_pair(log, ta, frag, own, retired, initbm).0;
        /* The queues of a VM share the pair: its kicks run ahead of this queue's renders. */
        let mark = |seq, stamp| RenderMark { seq, kick: seq + 5, stamp, pair: 0, initbm: false };
        let at = |seq: u32| Some((seq + 5) * 0x100);
        let mut log = ok!(RenderLog::new());
        let own = RenderMark { kick: 100, ..mark(10, 3) };
        eqs!(wait(&log, 2, 2, own, 0, false) => None);
        for seq in 1..=9 { log.note(mark(seq, 3)); }
        log.note(own);
        let newest = Some(0x6300);
        let far = u64::from(u32::MAX);
        for (ta, frag, retired, initbm, want) in [
            (0, 0, 0, false, None), (0, 0, 0, true, None), (0, 1, 0, false, None),
            (0, 3, 0, false, None), (1, 0, 0, false, newest), (1, 1, 0, false, newest),
            (2, 0, 0, false, at(8)), (3, 3, 0, false, at(7)), (9, 9, 0, false, at(1)),
            /* Split TA/FS: TA waits only for ta_prior_render; FS carries frag_prior_render. */
            (3, 1, 0, false, at(7)), (3, 2, 0, false, at(7)), (5, 1, 0, false, at(5)),
            (2, 3, 0, false, at(8)), (1, 3, 0, false, newest), (3, 1, 12, false, None),
            /* The named render retired (kick 13), a later one still runs. */
            (2, 2, 12, false, at(8)), (2, 2, 13, false, None), (3, 2, 13, false, None),
            /* InitBM in flight keeps the full wait unless already retired. */
            (2, 2, 0, true, newest), (2, 2, 13, true, newest), (2, 2, 99, true, None),
            /* Past the start of the queue falls back to newest for TA, not for frag-only. */
            (10, 10, 0, false, newest), (far, 0, 0, false, newest), (3, 10, 0, false, at(7)),
        ] {
            eqs!(wait(&log, ta, frag, own, retired, initbm) => want);
        }
        /* Split TA/FS pair check: ta=5, frag=1 holds TA at render 5 and FS at newest. */
        let (ta_w, fs_w) = wait_pair(&log, 5, 1, own, 0, false);
        eqs!(ta_w => at(5), fs_w => newest);
        /* A render of an earlier pipe, one the pair cannot have kicked, an InitBM producer. */
        let old_kick = RenderMark { kick: 14, ..own };
        log.note(mark(8, 4));
        eqs!(wait(&log, 2, 2, own, 0, false) => newest, wait(&log, 3, 3, own, 0, false) => at(7),
            wait(&log, 3, 2, own, 0, false) => at(7));
        log.note(RenderMark { kick: 14, ..mark(8, 3) });
        eqs!(wait(&log, 2, 2, old_kick, 0, false) => Some(0xd00));
        log.note(RenderMark { initbm: true, ..mark(8, 3) });
        eqs!(wait(&log, 2, 2, own, 0, false) => newest);
        /* Renders the log dropped. */
        for seq in 11..=200 { log.note(mark(seq, 3)); }
        let own = RenderMark { kick: 300, ..mark(200, 3) };
        let last = Some(299 * 0x100);
        eqs!(wait(&log, 127, 127, own, 0, false) => at(73),
            wait(&log, 128, 128, own, 0, false) => last,
            wait(&log, 150, 150, own, 0, false) => last,
            wait(&log, 150, 127, own, 0, false) => last);
    }

    /// Classic fragment-only render dependencies (`ta_prior_render == 0`, `frag_prior_render != 0`)
    /// emit an explicit `rrefs.fw_stamp[1]` barrier on `CL_R_FS_RING_OFF` unless TA already waited
    /// at or past that render or the target render has retired.
    #[test]
    fn test_classic_fs_prior_wait() {
        use queue::{RenderLog, RenderMark};
        let mut c = ring::DecodedCmd::zeroed();
        let mut wait = |log: &RenderLog, frag: u64, own: RenderMark, fs_wait: Option<u32>,
                        retired: u64, initbm: bool| {
            c.rseq = own.seq;
            c.render.ta_prior_render = 0;
            c.render.frag_prior_render = frag;
            queue::classic_fs_prior_wait(log, &c, own, fs_wait, retired, initbm)
        };
        let mark = |seq, stamp| RenderMark { seq, kick: seq + 5, stamp, pair: 0, initbm: false };
        let at = |seq: u32| Some((seq + 5) * 0x100);
        let mut log = ok!(RenderLog::new());
        let own = RenderMark { kick: 100, ..mark(10, 3) };
        let newest = Some(99 * 0x100);
        eqs!(wait(&log, 0, own, None, 0, false) => None,
            wait(&log, 2, own, None, 0, false) => None,
            wait(&log, 1, own, None, 0, false) => newest,
            wait(&log, 1, own, None, 99, false) => None);
        for seq in 1..=9 { log.note(mark(seq, 3)); }
        log.note(own);
        for (frag, fs_wait, retired, initbm, want) in [
            (0, None, 0, false, None),
            (0, None, 0, true, None),
            (1, None, 0, false, newest),
            (2, None, 0, false, at(8)),
            (3, None, 0, false, at(7)),
            (9, None, 0, false, at(1)),
            /* Already covered by TA's fragment wait (equal or newer, including wrap). */
            (1, newest, 0, false, None),
            (2, at(8), 0, false, None),
            (2, at(9), 0, false, None),
            /* Older TA fragment wait does not cover a newer fragment dependency. */
            (2, at(7), 0, false, at(8)),
            (1, at(8), 0, false, newest),
            /* Target render retired. */
            (2, None, 12, false, at(8)),
            (2, None, 13, false, None),
            /* InitBM in flight conservatively waits on newest unless retired or covered. */
            (2, None, 0, true, newest),
            (2, newest, 0, true, None),
            (2, None, 99, true, None),
            /* Past the start of the queue falls back to newest. */
            (10, None, 0, false, newest),
        ] {
            eqs!(wait(&log, frag, own, fs_wait, retired, initbm) => want);
        }
        /* Earlier pipe, invalid kick, and InitBM producer fall back to newest. */
        log.note(mark(8, 4));
        eqs!(wait(&log, 2, own, None, 0, false) => newest);
        log.note(RenderMark { kick: own.kick, ..mark(8, 3) });
        eqs!(wait(&log, 2, own, None, 0, false) => newest);
        log.note(RenderMark { initbm: true, ..mark(8, 3) });
        eqs!(wait(&log, 2, own, None, 0, false) => newest);
        /* Wraparound deduplication against `fs_wait`. */
        let wrap_own = RenderMark { seq: 10, kick: 0x0100_0001, stamp: 3, pair: 0, initbm: false };
        eqs!(
            wait(&log, 1, wrap_own, Some(0x0000_0100), 0, false) => None,
            wait(&log, 1, wrap_own, Some(0xffff_ff00), 0, false) => Some(0x0000_0000)
        );
    }

    /// Tiling that names a render on HAL200's only pair waits for the later of the two stages'.
    #[test]
    fn test_hal200_one_pair_ta_wait() {
        let mut log = ok!(queue::RenderLog::new());
        for seq in 1..=9 {
            log.note(queue::RenderMark { seq, kick: seq * 10, stamp: seq, pair: 0, initbm: false });
        }
        let mut c = ring::DecodedCmd::zeroed();
        c.rseq = 10;
        for (ta, frag, retired, want) in [
            (0, 0, 0, None), (0, 1, 0, None), (0, 3, 0, None), (1, 0, 0, Some(90)),
            (1, 1, 0, Some(90)), (3, 1, 0, Some(90)), (3, 2, 0, Some(80)), (3, 0, 0, Some(70)),
            (2, 2, 7, Some(80)), (2, 2, 8, None), (3, 0, 8, None), (10, 0, 0, Some(90)),
            (40, 0, 0, Some(90)), (3, 40, 0, Some(90)),
        ] {
            c.render.ta_prior_render = ta;
            c.render.frag_prior_render = frag;
            let through = queue::hal200_ta_through(&log, &c, 0, retired);
            /* No earlier tiling on the pair named a render. */
            let mut tiling = queue::TilingWaits::default();
            eqs!(queue::hal200_ta_fs_wait(&c, through, &mut tiling, (90, 9), retired) => want);
        }
    }

    /// InitBM takes the place of its render's own TA fragment wait, and subsequent fragment-only
    /// renders (`ta_prior_render == 0`) do not inherit an earlier render's TA wait; fragment
    /// ordering stays on `CL_R_FS_RING_OFF` via `classic_fs_prior_wait`.
    #[test]
    fn test_classic_initbm_tiling_wait() {
        use queue::RenderMark;
        let mut c = ring::DecodedCmd::zeroed();
        let mut wait = |log: &queue::RenderLog, own: RenderMark, ta: u64, frag: u64,
                        initbm_live: bool| {
            c.rseq = own.seq;
            c.render.ta_prior_render = ta;
            c.render.frag_prior_render = frag;
            (
                queue::classic_ta_fs_wait(log, &c, own, 0, initbm_live),
                queue::classic_fs_prior_wait(
                    log, &c, own, queue::classic_ta_fs_wait(log, &c, own, 0, initbm_live), 0,
                    initbm_live,
                ),
            )
        };
        let mark = |seq, kick, initbm| RenderMark { seq, kick, stamp: 3, pair: 0, initbm };
        let mut log = ok!(queue::RenderLog::new());
        for seq in 1..=2 { log.note(mark(seq, seq, false)); }
        /* InitBM render skips its own TA wait, and an active InitBM holds non-InitBM TA waits
         * only when ta_prior_render != 0 (never when ta_prior_render == 0). */
        eqs!(
            wait(&log, mark(3, 3, true), 2, 2, true) => (None, Some(0x200)),
            wait(&log, mark(3, 3, false), 2, 2, false) => (Some(0x100), None),
            wait(&log, mark(4, 4, false), 0, 1, false) => (None, Some(0x300)),
            wait(&log, mark(4, 4, false), 0, 1, true) => (None, Some(0x300)),
            wait(&log, mark(4, 4, false), 2, 2, true) => (Some(0x300), None),
        );
    }

    #[test]
    fn test_doorbell_idle_after_other_engine_rings_at_once() {
        let (mb, rend, comp) = (FakeMailbox::new(), doorbell(false, 0), doorbell(true, 0));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(rend, true);
            eqs!(mb.rang_len.get() => 0);
            db.publish(comp, false);
            checks!(!db.is_pending());
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((comp, 1)));
        }
        eqs!(mb.rang_len.get() => 1);
    }

    #[test]
    fn test_doorbell_idle_rings_at_once() {
        let (mb, key) = (FakeMailbox::new(), doorbell(true, 0));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(key, false);
            checks!(!db.is_pending());
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((key, 0)));
            mb.hold_ok.set(false);
            db.publish(key, true);
            checks!(!db.is_pending());
            eqs!(mb.rh() => (2, 0));
        }
        eqs!(mb.rang_len.get() => 2);
    }

    #[test]
    fn test_doorbell_mismatch_rings_older_first() {
        let (mb, p0, p2) = (FakeMailbox::new(), doorbell(false, 0), doorbell(false, 2));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(p0, true);
            db.publish(p2, false);
        }
        eqs!(mb.rh() => (2, 0), mb.rang(0) => Some((p0, 1)), mb.rang(1) => Some((p2, 0)));
        let (mb, c1, r2) = (FakeMailbox::new(), doorbell(true, 1), doorbell(false, 2));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(c1, true);
            db.publish(r2, true);
            checks!(db.is_pending());
            eqs!(mb.rh() => (1, 1), mb.rang(0) => Some((c1, 2)));
            db.flush();
        }
        eqs!(mb.rh() => (2, 0), mb.rang(1) => Some((r2, 1)));
        let (mb, a, b) = (FakeMailbox::new(), doorbell(true, 0), doorbell(false, 1));
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            for (k, d) in [(a, true), (b, true), (a, true), (b, false)] { db.publish(k, d); }
        }
        eqs!(
            mb.rh() => (4, 0), mb.rang(0).map(|r| r.0) => Some(a),
            mb.rang(1).map(|r| r.0) => Some(b), mb.rang(2).map(|r| r.0) => Some(a),
            mb.rang(3) => Some((b, 0)),
        );
    }

    #[test]
    fn test_doorbell_last_rings_after_unlock() {
        let (mb, key) = (FakeMailbox::new(), doorbell(false, 1));
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(key, queue::may_defer_doorbell(true, false, None, true));
            checks!(db.is_pending());
            eqs!(mb.rh() => (0, 1));
            queue::unlock_then_ring(g, &mut db);
            checks!(!db.is_pending(), !mb.locked.get(), !mb.rang_locked(0));
            eqs!(
                mb.holds_at_unlock.get() => Some(1), mb.rh() => (1, 0),
                mb.rang(0) => Some((key, 1)),
            );
        }
        eqs!(mb.rang_len.get() => 1, mb.refused_len.get() => 0);
    }

    #[test]
    fn test_g17p_split_doorbell_coalesces() {
        use queue::may_defer_doorbell as defer;
        let cc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let rc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        let comp = doorbell(true, 1);
        let rend = queue::DoorbellKey { compute: false, dm: 0, prio: 1 };
        let kick = |busy: bool, next: Option<&ring::DecodedCmd>| defer(true, busy, next, false);
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(rend, kick(false, None));
            checks!(!db.is_pending(), mb.rang_locked(0));
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((rend, 0)));
            drop(g);
        }
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(rend, kick(true, Some(&rc)));
            db.publish(rend, kick(true, Some(&rc)));
            eqs!(mb.rh() => (0, 1));
            db.publish(rend, kick(true, None));
            checks!(!db.is_pending(), mb.rang_locked(0));
            eqs!(mb.rh() => (1, 0), mb.rang(0) => Some((rend, 1)));
            drop(g);
        }
        eqs!(mb.rang_len.get() => 1, mb.refused_len.get() => 0);
        // Split-DM 2-slot coalescing: alternating busy C/R at one prio holds both dm=2 and dm=0
        // under a single kick-gate hold and flushes them in FIFO enqueue order at end-of-batch.
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(comp, kick(true, Some(&cc)));
            db.publish(comp, kick(true, Some(&rc)));
            db.publish(rend, kick(true, Some(&cc)));
            eqs!(mb.rh() => (0, 1));
            db.publish(comp, kick(true, None));
            checks!(!db.is_pending());
        }
        eqs!(
            mb.rh() => (2, 0), mb.rang(0) => Some((comp, 1)), mb.rang(1) => Some((rend, 1)),
        );
        // Roblox-style 28-cmd alternating R<->C kick starting from idle pipes: R0 and C0 ring
        // immediately to wake their idle pipes, then the remaining 26 alternating kicks coalesce
        // into one (dm=0, dm=2) flush (4 doorbells total instead of 28).
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            let mut rend_busy = false;
            let mut comp_busy = false;
            for i in 0..28usize {
                let is_comp = (i & 1) == 1;
                let next = if i + 1 == 28 {
                    None
                } else if (i & 1) == 0 {
                    Some(&cc)
                } else {
                    Some(&rc)
                };
                if is_comp {
                    db.publish(comp, kick(comp_busy, next));
                    comp_busy = true;
                } else {
                    db.publish(rend, kick(rend_busy, next));
                    rend_busy = true;
                }
            }
            checks!(!db.is_pending());
        }
        eqs!(
            mb.rh() => (4, 0),
            mb.rang(0) => Some((rend, 0)),
            mb.rang(1) => Some((comp, 0)),
            mb.rang(2) => Some((rend, 1)),
            mb.rang(3) => Some((comp, 1)),
        );
        // Idle other-DM wake after a deferred DM flushes the older producer DM first, then rings
        // the newly woken DM in strict submission order.
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(rend, kick(true, Some(&cc)));
            eqs!(mb.rh() => (0, 1));
            db.publish(comp, kick(false, Some(&rc)));
            checks!(!db.is_pending());
        }
        eqs!(
            mb.rh() => (2, 0),
            mb.rang(0) => Some((rend, 1)),
            mb.rang(1) => Some((comp, 0)),
        );
        // Priority transition flushes both split-DM slots before taking the new priority.
        let comp_hi = doorbell(true, 2);
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(rend, true);
            db.publish(comp, true);
            eqs!(mb.rh() => (0, 1));
            db.publish(comp_hi, true);
            eqs!(
                mb.rh() => (2, 1),
                mb.rang(0) => Some((rend, 2)),
                mb.rang(1) => Some((comp, 2)),
            );
            db.flush();
        }
        eqs!(mb.rh() => (3, 0), mb.rang(2) => Some((comp_hi, 1)));
        // Hold refusal during recovery flushes both split-DM slots and rings the incoming key.
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(rend, true);
            db.publish(comp, true);
            mb.hold_ok.set(false);
            db.publish(rend, true);
            checks!(!db.is_pending());
            eqs!(
                mb.rh() => (2, 0),
                mb.rang(0) => Some((rend, 1)),
                mb.rang(1) => Some((comp, 1)),
            );
        }
        // unlock_then_ring flushes both split-DM slots outside the queue lock.
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(rend, true);
            db.publish(comp, true);
            eqs!(mb.rh() => (0, 1));
            queue::unlock_then_ring(g, &mut db);
            checks!(!db.is_pending(), !mb.locked.get(), !mb.rang_locked(0), !mb.rang_locked(1));
            eqs!(
                mb.holds_at_unlock.get() => Some(1),
                mb.rh() => (2, 0),
                mb.rang(0) => Some((rend, 1)),
                mb.rang(1) => Some((comp, 1)),
            );
        }
        // Flush error attempts and reports refusal for every queued key with hold released.
        let mb = FakeMailbox::new();
        {
            let mut db = queue::DoorbellBatch::new(&mb);
            db.publish(rend, kick(true, Some(&rc)));
            db.flush();
            eqs!(mb.rh() => (1, 0));
            db.publish(rend, kick(true, Some(&cc)));
            db.publish(comp, kick(true, Some(&rc)));
            mb.fail.set(true);
        }
        eqs!(mb.ref_st() => (2, Some((comp, EIO)), 0), mb.rang_len.get() => 1);
    }

    #[test]
    fn test_doorbell_error_exit_rings_under_lock() {
        let (mb, key) = (FakeMailbox::new(), doorbell(true, 1));
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            db.publish(key, true);
            db.flush();
            checks!(mb.rang_locked(0));
            eqs!(mb.rh() => (1, 0));
            queue::unlock_then_ring(g, &mut db);
        }
        eqs!(mb.rang_len.get() => 1);
        let mb = FakeMailbox::new();
        { let (_db, _g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb)); }
        eqs!(mb.rh() => (0, 0));
    }

    #[test]
    fn test_classic_16k_target() {
        let mut pkt = ring::DecodedCmd::zeroed().render;
        pkt.width_px = 16384;
        pkt.height_px = 16384;
        pkt.samples = 1;
        for (layers, uw, uh, clusters, entries) in [
            (1, 32, 32, 1, 0x4_0000),
            (1, 32, 16, 1, 0x8_0000),
            (1, 16, 16, 1, 0x10_0000),
            (2, 32, 32, 1, 0x8_0000),
            (1, 32, 32, 2, 0x4_0000),
        ] {
            pkt.layers = layers;
            pkt.utile_width_px = uw;
            pkt.utile_height_px = uh;
            let geo = cmd::ClassicGeometry::new(&pkt, 0, clusters, 16);
            eqs!(geo.tilemap_bytes => entries * 5,
                geo.tpc_bytes => entries * 8 * u64::from(clusters));
            let mut limit = None;
            let result = queue::check_classic_target(&geo, |b| limit = Some((b.need, b.avail)));
            if entries > 0x4_0000 {
                eqs!(result => Err(E2BIG), limit => Some((geo.tilemap_bytes, 0x14_0000)));
            } else if clusters > 1 {
                eqs!(result => Err(E2BIG), limit => Some((geo.tpc_bytes, 0x20_0000)));
            } else {
                eqs!(result => Ok(()), limit => None);
            }
        }
    }

    #[test]
    fn test_g16g_zls_depth_only_admission() {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let decode = |r: &uapi::drm_aurora_pkt_render, lim: &ring::RenderLimits| {
            let mut buf = [0u8; 512];
            let hdr = pkt_hdr(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16, hsz + rsz);
            let off = put_pod(&mut buf, 0, &hdr);
            put_pod(&mut buf, off, r);
            ring::decode_packet(buf.get(..hsz + rsz).ok_or(EFAULT)?, lim, None).map(|_| ())
        };
        /* Every Classic G15 and G16 advertises and admits depth-only ZLS control bit 0. */
        let zls_bit = u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_ZLS_DEPTH_ONLY);
        let prior_bits =
            u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_KICK_NO_QUERY_ACCESS)
                | u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_EXACT_COMPUTE_PRIOR)
                | u64::from(
                    uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_QUEUE_PROGRESS_TIMELINE,
                )
                | u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_PLACEMENT);
        eqs!(zls_bit => 1u64 << 21, zls_bit & prior_bits => 0);
        let supported = [0x8122, 0x6030, 0x6031, 0x6032, 0x6034, 0x8132];
        for spec in &chip::CHIPS {
            let want = supported.contains(&spec.chip_id);
            eqs!(
                spec.supports_zls_depth_only() => want,
                ring::RenderLimits::of(spec).zls_depth_only => want,
            );
        }
        let g16g = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8132)));
        let g15s = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x6030)));
        let g15g = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8122)));
        let depth_only = uapi::drm_aurora_pkt_render {
            width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 0,
            utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000, depth_base: 0x10_2000_0000, stencil_base: 0,
            zls_ctrl: 1 | (1 << 19), ..Default::default()
        };
        /* Exercise depth store, depth load and both together on each advertised layout. */
        for id in supported {
            let lim = ring::RenderLimits::of(ok!(chip::lookup_by_id(id)));
            for ctrl in [1 | (1 << 19), 1 | (1 << 15), 1 | (1 << 15) | (1 << 19)] {
                let p = uapi::drm_aurora_pkt_render { zls_ctrl: ctrl, ..depth_only };
                checks!(decode(&p, &lim).is_ok());
            }
        }
        /* G15S also refuses every depth-only precondition violation with EINVAL. */
        eqs!(
            decode(
                &uapi::drm_aurora_pkt_render { sample_size_bytes: 4, ..depth_only },
                &g15s
            ).err() => Some(EINVAL)
        );
        /* Every depth-only precondition violation is refused with EINVAL on G15G and G16G. */
        let bad: [&dyn Fn(&mut uapi::drm_aurora_pkt_render); 6] = [
            &|r| r.samples = 2, &|r| r.sample_size_bytes = 4, &|r| r.depth_base = 0,
            &|r| r.stencil_base = 0x10_3000_0000, &|r| r.zls_ctrl = 1,
            &|r| r.zls_ctrl = 1 | (1 << 19) | (1 << 20),
        ];
        for edit in bad {
            let mut pkt = depth_only;
            edit(&mut pkt);
            eqs!(decode(&pkt, &g15g).err() => Some(EINVAL),
                decode(&pkt, &g16g).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_classic_mesh_output_flag_gated_by_bound() {
        use uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT as MESH;
        let g16g = ok!(chip::lookup_by_id(0x8132));
        assert!(g16g.is_classic() && g16g.max_mesh_workgroups > 0);
        assert!(ring::RenderLimits::of(g16g).render_flags & MESH != 0);
        let g15c = ok!(chip::lookup_by_id(0x6031));
        assert!(g15c.is_classic() && g15c.max_mesh_workgroups == 0);
        assert_eq!(ring::RenderLimits::of(g15c).render_flags & MESH, 0);
        let m5 = ok!(chip::lookup_by_id(0x6050));
        assert!(m5.is_m5_family() && m5.max_mesh_workgroups == 0);
        assert!(ring::RenderLimits::of(m5).render_flags & MESH != 0);
    }

    #[test]
    fn test_stamp_slot_fence_seqno_monotonic_and_ended_isolated() {
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        use kernel::drm::syncobj::SyncObj;
        let slot = stamp_slot!(11, 100);

        /* Prepare A before B, then publish B before A (concurrent submitters on shared slot). */
        let mut prep_a = ok!(slot.prepare(true));
        let mut prep_b = ok!(slot.prepare(true));
        let (fb, sb) = ok!(slot.push_full(&mut prep_b, None, fence::FwTimes::None));
        let (fa, sa) = ok!(slot.push_full(&mut prep_a, None, fence::FwTimes::None));
        let (ctx_b, seq_b) = shim::fence_context_seqno(fb.raw());
        let (ctx_a, seq_a) = shim::fence_context_seqno(fa.raw());
        eqs!(
            sb => 101,
            sa => 102,
            ctx_b => slot.fence_context(),
            ctx_a => slot.fence_context(),
        );
        checks!(seq_b < seq_a);

        /* Deduplicating [fb, fa] through a timeline chain must keep fa (later stamp), not fb. */
        let tl = ok!(SyncObj::new_kunit());
        tl.add_point(ok!(FenceChain::new()), &fb, 1);
        tl.add_point(ok!(FenceChain::new()), &fa, 2);
        let point = ok!(ok!(ok!(tl.fence_get()).chain_find_seqno(2)));
        let mut leaves: [Option<kernel::dma_fence::Fence>; 4] = [None, None, None, None];
        let n = ok!(shim::fence_leaves(&point, &mut leaves));
        eqs!(n => 1, ok!(leaves[0].as_ref()).raw() => fa.raw());

        /* ended_fence must use a separate context so it never signals ahead of live stamps. */
        let ended = ok!(slot.ended_fence(EIO));
        let (ctx_e, _) = shim::fence_context_seqno(ended.raw());
        checks!(shim::fence_is_signaled(ended.raw()), ctx_e != slot.fence_context());
        let (fc, sc) = ok!(slot.push(true));
        let (ctx_c, seq_c) = shim::fence_context_seqno(fc.raw());
        eqs!(sc => 103, ctx_c => slot.fence_context(), seq_c => seq_a + 1);

        /* Replay reuses the original fence without consuming a new seqno; rollback + next push
         * still preserves strictly monotonic seqnos on context 0. */
        let mut rep = slot.prepare_replay(&fa, true, 1, None);
        let (frep, srep) = ok!(slot.push_full(&mut rep, None, fence::FwTimes::None));
        eqs!(srep => 104, frep.raw() => fa.raw());
        let (fd, sd) = ok!(slot.push(true));
        let (_, seq_d) = shim::fence_context_seqno(fd.raw());
        eqs!(sd => 105, seq_d => seq_c + 1);
        checks!(slot.rollback(sd, ECANCELED));
        let (fe, se) = ok!(slot.push(true));
        let (_, seq_e) = shim::fence_context_seqno(fe.raw());
        eqs!(se => 105);
        checks!(seq_e > seq_c);

        /* FenceContexts bounds check rejects context == count with EINVAL. */
        let fctx = ok!(kernel::dma_fence::FenceContexts::new(
            2, c"aurora-kunit-bounds", kernel::static_lock_class!(),
        ));
        checks!(fctx.context_id(0).is_ok(), fctx.context_id(1).is_ok());
        eqs!(fctx.context_id(2).err() => Some(EINVAL));
        let mem = ok!(fence::StampMemory::new(GFP_KERNEL));
        eqs!(fctx.new_fence_in(2, fence::AuroraFenceData::new(true), mem).err() => Some(EINVAL));

        /* Full ring push returning ENOSPC must not consume a seqno or drop prep's memory. */
        let full = stamp_slot!(12, 0);
        let mut last_seq = 0u64;
        for _ in 0..fence::STAMP_RING_SIZE {
            let (f, _) = ok!(full.push(true));
            last_seq = shim::fence_context_seqno(f.raw()).1;
        }
        let mut extra = ok!(full.prepare(true));
        eqs!(full.push_full(&mut extra, None, fence::FwTimes::None).err() => Some(ENOSPC));
        eqs!(full.retire_hardirq(1, 1) => 1);
        let (f_next, s_next) = ok!(full.push_full(&mut extra, None, fence::FwTimes::None));
        let (ctx_n, seq_n) = shim::fence_context_seqno(f_next.raw());
        eqs!(
            s_next => (fence::STAMP_RING_SIZE as u64) + 1,
            ctx_n => full.fence_context(),
            seq_n => last_seq + 1,
        );
    }

    #[test]
    fn test_hal200_mesh_ticket_cancel_and_prune() {
        use crate::admission::{Admission, Job, Ticket};

        /* 1. Aborting an uncommitted Admitted ticket must cancel its Job immediately. */
        let mut adm = Admission::new();
        let j1 = ok!(Job::new());
        let t1 = Ticket::new(j1.clone());
        checks!(adm.exclusive(1, &j1, Job::ended).is_none());
        drop(t1);
        let j2 = ok!(Job::new());
        checks!(adm.compute(2, &j2, Job::ended).is_none());
        checks!(adm.exclusive(2, &j2, Job::ended).is_none());

        /* 2. Multi-lane parked Behind tickets: matching requeued head preserves fairness on
         * retryable errors, while cancellation, replay preemption, or failed keep_suffix drops
         * only the stale lane and unblocks other VMs. */
        let mut adm = Admission::new();
        let slot = stamp_slot!(13, 0);
        let (f1, s1) = ok!(slot.push(true));
        let j_owner = ok!(Job::new());
        let t_owner = Ticket::new(j_owner.clone());
        checks!(adm.exclusive(1, &j_owner, Job::ended).is_none());
        t_owner.commit(&f1);

        let j_next = ok!(Job::new());
        let t_next = Ticket::new(j_next.clone());
        checks!(adm.exclusive(2, &j_next, Job::ended).is_some());

        let j_turn = ok!(Job::new());
        let t_turn = Ticket::new(j_turn.clone());
        checks!(adm.compute(3, &j_turn, Job::ended).is_some());

        let mut tickets = [Some((0x200u32, t_turn)), Some((0x100u32, t_next))];
        /* Both lanes requeued at their active head (e.g. d.next == 1 with end_cons 0x200/0x100):
         * tickets stay intact and VM 2 keeps its `next` place ahead of VM 4. */
        queue::prune_mesh_ticket_slot(&mut tickets[0], Some(0x200));
        queue::prune_mesh_ticket_slot(&mut tickets[1], Some(0x100));
        checks!(tickets[0].is_some(), tickets[1].is_some());

        eqs!(slot.retire_hardirq(s1, 1) => 1);
        /* VM 4 tries exclusive while VM 3's turn and VM 2's next are still live -> blocked. */
        let j4 = ok!(Job::new());
        checks!(adm.exclusive(4, &j4, Job::ended).is_some());

        /* Lane 0 (compute turn) is preempted by a replay (head end_cons changes to 0x180);
         * lane 1 (exclusive next) stays at head 0x100. */
        queue::prune_mesh_ticket_slot(&mut tickets[0], Some(0x180));
        queue::prune_mesh_ticket_slot(&mut tickets[1], Some(0x100));
        checks!(tickets[0].is_none(), tickets[1].is_some(), j_turn.ended(), !j_next.ended());
        /* VM 2 still beats VM 4 because lane 1's ticket survived. */
        checks!(adm.exclusive(4, &j4, Job::ended).is_some());

        /* Now lane 1 is cancelled/dropped (backlog head becomes None): VM 4 is unblocked. */
        queue::prune_mesh_ticket_slot(&mut tickets[1], None);
        checks!(tickets[1].is_none(), j_next.ended());
        checks!(adm.exclusive(4, &j4, Job::ended).is_none());
    }

    #[test]
    fn test_user_va_ttb1_and_compact_bounds() {
        use uapi::drm_aurora_pkt_compute as Comp;
        use uapi::drm_aurora_pkt_render as Rend;

        let m5_spec = ok!(chip::lookup_by_id(0x6050));
        let m4_spec = ok!(chip::lookup_by_id(0x8132));
        let m1_spec = ok!(chip::lookup_by_id(0x8103));
        let hal200_spec = ok!(chip::lookup_by_id(0x8140));
        let m5 = ring::RenderLimits::of(m5_spec);
        let m4 = ring::RenderLimits::of(m4_spec);
        let m1 = ring::RenderLimits::of(m1_spec);
        let hal200 = ring::RenderLimits::of(hal200_spec);

        /* 1. compact_va / try_compact_va reject aliasing below COMPACT_USER_BASE and overflow. */
        eqs!(
            cmd::try_compact_va(cmd::COMPACT_USER_BASE) => Some(0),
            cmd::try_compact_va(cmd::COMPACT_VA_END - 4) => Some((1u64 << 39) - 4),
            cmd::try_compact_va(0) => None,
            cmd::try_compact_va(0x0200_0000) => None,
            cmd::try_compact_va(cmd::COMPACT_USER_BASE - 4) => None,
            cmd::try_compact_va(cmd::COMPACT_VA_END) => None,
            cmd::try_compact_va(0x100_0000_0000) => None,
            cmd::try_compact_va(chip::TTB1_BASE_42BIT) => None,
            cmd::compact_va(0x0200_0000) => 0,
            cmd::compact_va(cmd::COMPACT_VA_END) => 0,
            cmd::compact_va(chip::TTB1_BASE_42BIT) => 0,
            cmd::compact_va(cmd::COMPACT_USER_BASE + 0x4000) => 0x4000,
        );

        /* 2. Baseline render packets with 0 sentinels and valid TTB0 user VAs are accepted. */
        let base_render = Rend {
            width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 32,
            vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        for lim in [&m5, &m4, &m1] {
            checks!(pkt_decode_render(&base_render, lim).is_ok());
        }
        /* Non-VDM user VAs may occupy the upper 42-bit TTB0 range above COMPACT_VA_END. */
        let full_42 = Rend {
            vdm_ctrl_stream_base: cmd::COMPACT_VA_END - 4,
            isp_scissor_base: 0x200_0000_1000,
            isp_dbias_base: 0x200_0000_2000,
            isp_oclqry_base: 0x200_0000_3000,
            depth_base: 0x200_0000_4000,
            depth_comp_base: 0x200_0000_8000,
            stencil_base: 0x200_0000_c000,
            stencil_comp_base: 0x200_0001_0000,
            sampler_heap: 0x200_0001_4000,
            sampler_count: 16,
            ..base_render
        };
        checks!(
            pkt_decode_render(&full_42, &m5).is_ok(),
            pkt_decode_render(&full_42, &m4).is_ok(),
            pkt_decode_render(&full_42, &m1).is_err(),
        );
        /* Tier 3 (39-bit) uses full VAs for VDM (not compact) so low TTB0 VAs work there,
         * whereas Classic and SKSM reject them to prevent compact-VA aliasing. */
        let low_vdm = Rend { vdm_ctrl_stream_base: 0x0200_0000, ..base_render };
        checks!(pkt_decode_render(&low_vdm, &m1).is_ok());
        eqs!(
            pkt_decode_render(&low_vdm, &m5).err() => Some(EINVAL),
            pkt_decode_render(&low_vdm, &m4).err() => Some(EINVAL),
        );
        for bad_vdm in [
            cmd::COMPACT_USER_BASE - 4,
            cmd::COMPACT_VA_END,
            0x100_0000_0000,
            chip::TTB1_BASE_42BIT,
            chip::TTB1_BASE_42BIT + 0x20_0000_0000,
        ] {
            let r = Rend { vdm_ctrl_stream_base: bad_vdm, ..base_render };
            eqs!(
                pkt_decode_render(&r, &m5).err() => Some(EINVAL),
                pkt_decode_render(&r, &m4).err() => Some(EINVAL),
            );
        }

        /* 3. TTB1 and out-of-range user VAs are rejected in every render VA field. */
        let bad_42 = [
            0x1000u64,
            chip::VM_END_42BIT,
            chip::VM_END_42BIT + 0x4000,
            chip::TTB1_BASE_42BIT,
            chip::TTB1_BASE_42BIT + 0x20_0000_0000,
            u64::MAX - 0x3fff,
        ];
        let bad_39 = [
            0x1000u64,
            chip::VM_END_39BIT,
            0x70_0000_0000,
            0x100_0000_0000,
            chip::TTB1_BASE_39BIT,
            chip::TTB1_BASE_39BIT + 0x20_0000_0000,
        ];
        let render_va_setters: [fn(&mut Rend, u64); 9] = [
            |r, va| r.vdm_ctrl_stream_base = va,
            |r, va| r.isp_scissor_base = va,
            |r, va| r.isp_dbias_base = va,
            |r, va| r.isp_oclqry_base = va,
            |r, va| r.depth_base = va,
            |r, va| r.depth_comp_base = va,
            |r, va| r.stencil_base = va,
            |r, va| r.stencil_comp_base = va,
            |r, va| { r.sampler_heap = va; r.sampler_count = 1; },
        ];
        for set in render_va_setters {
            for va in bad_42 {
                let mut r = base_render;
                set(&mut r, va);
                eqs!(
                    pkt_decode_render(&r, &m5).err() => Some(EINVAL),
                    pkt_decode_render(&r, &m4).err() => Some(EINVAL),
                );
            }
            for va in bad_39 {
                let mut r = base_render;
                set(&mut r, va);
                eqs!(pkt_decode_render(&r, &m1).err() => Some(EINVAL));
            }
        }

        /* Every layer of a depth, stencil or metadata surface starts in the user range. */
        let m6 = ring::RenderLimits::of(ok!(chip::lookup_by_id(0x8152)));
        let zls_setters: [(u64, u32, fn(&mut Rend, u64, u32)); 4] = [
            (0x4000, 1, |r, va, s| { r.depth_base = va; r.depth_stride_bytes = s; }),
            (0x4000, 1, |r, va, s| { r.stencil_base = va; r.stencil_stride_bytes = s; }),
            (0x80, 0, |r, va, s| { r.depth_comp_base = va; r.depth_comp_stride_bytes = s; }),
            (0x80, 0, |r, va, s| { r.stencil_comp_base = va; r.stencil_comp_stride_bytes = s; }),
        ];
        for (lim, end) in [
            (&m5, chip::VM_END_42BIT),
            (&m4, chip::VM_END_42BIT),
            (&hal200, chip::VM_END_42BIT),
            (&m6, chip::VM_END_42BIT),
            (&m1, chip::VM_END_39BIT),
        ] {
            for (unit, low, set) in zls_setters {
                let zls = |layers: u16, va: u64, stride: u32| {
                    let mut r = Rend { layers, ..base_render };
                    set(&mut r, va, stride);
                    pkt_decode_render(&r, lim)
                };
                for (layers, units) in
                    [(2u16, 1u32), (6, 240), (2048, 1), (2048, 240), (2, 1 << 18)]
                {
                    let word = ((units - 1) << 14) | low;
                    let span = u64::from(units) * unit * u64::from(layers - 1);
                    checks!(
                        zls(layers, 0x10_4000_0000, word).is_ok(),
                        zls(layers, end - span - 0x80, word).is_ok(),
                    );
                    eqs!(
                        zls(layers, end - span, word).err() => Some(EINVAL),
                        zls(layers, end - 0x80, word).err() => Some(EINVAL),
                    );
                }
                /* One layer has no stride: 0, or Mesa's zero units minus one. */
                checks!(
                    zls(1, end - 0x80, 0).is_ok(),
                    zls(1, end - 0x80, 0xffff_c000 | low).is_ok(),
                    zls(2048, 0, 0).is_ok(),
                );
                /* Page units with the largest stride leave the range from any base. */
                eqs!(
                    zls(2048, 0x10_4000_0000, 0xffff_c001).err() => Some(EINVAL),
                    zls(2048, 0, 0xffff_c001).err() => Some(EINVAL),
                    zls(2, 0x10_4000_0000, 0x4002 | low).err() => Some(EINVAL),
                );
            }
        }
        /* 8 KiB layers in 128-byte lines: HAL400 only, page units bound it elsewhere. */
        let lines = Rend {
            layers: 6,
            depth_base: chip::VM_END_42BIT - 6 * 0x2000,
            depth_stride_bytes: 63 << 14,
            ..base_render
        };
        checks!(pkt_decode_render(&lines, &m6).is_ok());
        eqs!(pkt_decode_render(&lines, &m5).err() => Some(EINVAL));

        /* 4. Alignment on isp_dbias_base / isp_oclqry_base and sampler pair consistency. */
        let dbias4 = Rend { isp_dbias_base: 0x10_1000_1004, ..base_render };
        let dbias2 = Rend { isp_dbias_base: 0x10_1000_1002, ..base_render };
        let ocl8 = Rend { isp_oclqry_base: 0x10_1000_1008, ..base_render };
        let ocl16 = Rend { isp_oclqry_base: 0x10_1000_1010, ..base_render };
        let ocl4 = Rend { isp_oclqry_base: 0x10_1000_1004, ..base_render };
        checks!(
            pkt_decode_render(&dbias4, &m4).is_ok(),
            pkt_decode_render(&dbias4, &m1).is_ok(),
            pkt_decode_render(&ocl8, &m5).is_ok(),
            pkt_decode_render(&ocl8, &m1).is_ok(),
            pkt_decode_render(&ocl16, &m4).is_ok(),
        );
        eqs!(
            pkt_decode_render(&dbias4, &m5).err() => Some(EINVAL),
            pkt_decode_render(&dbias2, &m4).err() => Some(EINVAL),
            pkt_decode_render(&dbias2, &m1).err() => Some(EINVAL),
            pkt_decode_render(&ocl8, &m4).err() => Some(EINVAL),
            pkt_decode_render(&ocl4, &m5).err() => Some(EINVAL),
            pkt_decode_render(&ocl4, &m1).err() => Some(EINVAL),
            pkt_decode_render(&Rend { sampler_count: 1, ..base_render }, &m5).err()
                => Some(EINVAL),
            pkt_decode_render(&Rend { sampler_heap: 0x20_0000_0000, ..base_render }, &m5).err()
                => Some(EINVAL),
            pkt_decode_render(
                &Rend { sampler_heap: chip::VM_END_42BIT - 8, sampler_count: 2, ..base_render },
                &m5,
            ).err() => Some(EINVAL),
        );

        /* 5. Compute stream and sampler bounds reject TTB1 and out-of-range VAs. */
        let base_comp = Comp {
            cdm_ctrl_stream_base: 0x10_0000_4000,
            cdm_ctrl_stream_end: 0x10_0000_8000,
            ..Default::default()
        };
        for lim in [&m5, &m4, &m1] {
            checks!(pkt_decode_compute(&base_comp, lim).is_ok());
        }
        checks!(
            pkt_decode_compute(&Comp {
                cdm_ctrl_stream_base: chip::VM_END_42BIT - 0x4000,
                cdm_ctrl_stream_end: chip::VM_END_42BIT,
                sampler_heap: 0x200_0000_0000,
                sampler_count: 4,
                ..Default::default()
            }, &m5).is_ok(),
            pkt_decode_compute(&Comp {
                cdm_ctrl_stream_base: chip::VM_END_39BIT - 0x4000,
                cdm_ctrl_stream_end: chip::VM_END_39BIT,
                ..Default::default()
            }, &m1).is_ok(),
        );
        for (b, e) in [
            (0x1000u64, 0x2000u64),
            (chip::VM_END_42BIT - 0x4000, chip::VM_END_42BIT + 4),
            (chip::TTB1_BASE_42BIT, chip::TTB1_BASE_42BIT + 0x1000),
            (chip::TTB1_BASE_42BIT + 0x20_0000_0000, chip::TTB1_BASE_42BIT + 0x20_0000_1000),
        ] {
            let c = Comp { cdm_ctrl_stream_base: b, cdm_ctrl_stream_end: e, ..Default::default() };
            eqs!(
                pkt_decode_compute(&c, &m5).err() => Some(EINVAL),
                pkt_decode_compute(&c, &m4).err() => Some(EINVAL),
            );
        }
        for (b, e) in [
            (0x1000u64, 0x2000u64),
            (chip::VM_END_39BIT - 0x4000, chip::VM_END_39BIT + 4),
            (0x70_0000_0000, 0x70_0000_4000),
            (chip::TTB1_BASE_39BIT, chip::TTB1_BASE_39BIT + 0x1000),
        ] {
            let c = Comp { cdm_ctrl_stream_base: b, cdm_ctrl_stream_end: e, ..Default::default() };
            eqs!(pkt_decode_compute(&c, &m1).err() => Some(EINVAL));
        }
        eqs!(
            pkt_decode_compute(&Comp { sampler_count: 1, ..base_comp }, &m5).err() => Some(EINVAL),
            pkt_decode_compute(&Comp { sampler_heap: 0x20_0000_0000, ..base_comp }, &m5).err()
                => Some(EINVAL),
            pkt_decode_compute(
                &Comp { sampler_heap: chip::TTB1_BASE_42BIT, sampler_count: 1, ..base_comp },
                &m5,
            ).err() => Some(EINVAL),
            pkt_decode_compute(
                &Comp { sampler_heap: chip::TTB1_BASE_39BIT, sampler_count: 1, ..base_comp },
                &m1,
            ).err() => Some(EINVAL),
        );

        /* 6. QUEUE_CREATE usc_exec_base bounds across 42-bit and 39-bit UAT chips. */
        checks!(
            ring::valid_usc_exec_base(m5_spec, 0x10_0000_0000),
            ring::valid_usc_exec_base(m5_spec, 0x100_0000_0000),
            ring::valid_usc_exec_base(m5_spec, chip::VM_END_42BIT - (1u64 << 32)),
            ring::valid_usc_exec_base(m4_spec, 0x10_0000_0000),
            ring::valid_usc_exec_base(m1_spec, 0x10_0000_0000),
            ring::valid_usc_exec_base(m1_spec, chip::VM_END_39BIT - (1u64 << 32)),
        );
        for bad in [
            0u64,
            0x1000,
            chip::VM_END_42BIT - (1u64 << 32) + 4,
            chip::VM_END_42BIT,
            chip::TTB1_BASE_42BIT,
            chip::TTB1_BASE_42BIT + 0x20_0000_0000,
            u64::MAX - 0x1000,
        ] {
            checks!(
                !ring::valid_usc_exec_base(m5_spec, bad),
                !ring::valid_usc_exec_base(m4_spec, bad),
            );
        }
        for bad in [
            0u64,
            0x1000,
            0x6f_0000_0000,
            chip::VM_END_39BIT - (1u64 << 32) + 4,
            0x70_0000_0000,
            0x100_0000_0000,
            chip::TTB1_BASE_39BIT,
            u64::MAX - 0x1000,
        ] {
            checks!(!ring::valid_usc_exec_base(m1_spec, bad));
        }

        /* 7. Attachment ranges and ray-query intersection tables reject TTB1 / out-of-range VAs. */
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let csz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let ssz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let asz = core::mem::size_of::<uapi::drm_aurora_attachment>();
        let mut buf = [0u8; 512];
        let decode_att = |
            buf: &mut [u8], is_comp: bool, ptr: u64, sz: u64, lim: &ring::RenderLimits,
        | {
            let body_sz = if is_comp { csz } else { rsz };
            let sub_b = ssz + asz;
            let ty = if is_comp {
                uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
            } else {
                uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
            } as u16;
            let off = put_pod(buf, 0, &pkt_hdr(ty, hsz + body_sz + sub_b));
            let off = if is_comp {
                put_pod(buf, off, &base_comp)
            } else {
                put_pod(buf, off, &base_render)
            };
            let off = put_pod(buf, off, &uapi::drm_aurora_sub_hdr {
                type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_ATTACHMENTS as u16,
                count: 1,
                size_bytes: sub_b as u32,
            });
            let off = put_pod(buf, off, &uapi::drm_aurora_attachment {
                pointer: ptr, size: sz, pad: 0, flags: 0,
            });
            ring::decode_packet(buf.get(..off).ok_or(EFAULT)?, lim, None).map(|_| ())
        };
        checks!(
            decode_att(&mut buf, false, 0x20_0000_0000, 0x4000, &m5).is_ok(),
            decode_att(&mut buf, false, 0x20_0000_0000, 0x4000, &m1).is_ok(),
            decode_att(&mut buf, true, 0x20_0000_0000, 0x4000, &hal200).is_ok(),
        );
        eqs!(
            decode_att(&mut buf, false, chip::TTB1_BASE_42BIT, 0x4000, &m5).err() => Some(EINVAL),
            decode_att(&mut buf, false, chip::TTB1_BASE_39BIT, 0x4000, &m1).err() => Some(EINVAL),
            decode_att(&mut buf, false, 0x70_0000_0000, 0x4000, &m1).err() => Some(EINVAL),
            decode_att(&mut buf, false, 0x1000, 0x1000, &m1).err() => Some(EINVAL),
            decode_att(&mut buf, true, chip::TTB1_BASE_42BIT, 0x4000, &hal200).err()
                => Some(EINVAL),
            decode_att(&mut buf, true, 0x1000, 0x1000, &hal200).err() => Some(EINVAL),
        );

        let rq_sz = rt::RAY_QUERY_SIZE;
        let decode_comp_ray = |buf: &mut [u8], q: &uapi::drm_aurora_ray_query| {
            let sub_b = ssz + rq_sz;
            let off = put_pod(buf, 0, &pkt_hdr(
                uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
                hsz + csz + sub_b,
            ));
            let off = put_pod(buf, off, &base_comp);
            let off = put_pod(buf, off, &uapi::drm_aurora_sub_hdr {
                type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RAY_QUERY as u16,
                count: 1,
                size_bytes: sub_b as u32,
            });
            let off = put_pod(buf, off, q);
            ring::decode_packet(buf.get(..off).ok_or(EFAULT)?, &hal200, None).map(|_| ())
        };
        let good_ray = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        checks!(decode_comp_ray(&mut buf, &good_ray).is_ok());
        for bad_ray in [
            uapi::drm_aurora_ray_query { intersection_pool: chip::VM_END_42BIT, ..good_ray },
            uapi::drm_aurora_ray_query {
                intersection_default_program: chip::VM_END_42BIT, ..good_ray
            },
            uapi::drm_aurora_ray_query {
                intersection_pool: chip::TTB1_BASE_42BIT, ..good_ray
            },
        ] {
            eqs!(decode_comp_ray(&mut buf, &bad_ray).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_sub_end_timestamp_copies() {
        use uapi::{drm_aurora_pkt_compute as Comp, drm_aurora_pkt_render as Rend};

        let feat = uapi::DRM_AURORA_FEAT_END_TIMESTAMP_COPIES as u64;
        eqs!(
            feat => 1u64 << 35,
            feat & u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_GEM_MADVISE) => 0,
            feat & u64::from(
                uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_G18_GRAPHICS_SCRATCH_WIDE
            ) => 0,
            feat & (uapi::DRM_AURORA_FEAT_G18_CONSTANT_SCRATCH as u64) => 0,
            ring::MAX_TIMESTAMP_COPIES => 8,
        );

        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rsz = core::mem::size_of::<Rend>();
        let csz = core::mem::size_of::<Comp>();
        let ssz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let tsz = core::mem::size_of::<uapi::drm_aurora_sub_timestamps>();
        let sub_ty = uapi::drm_aurora_sub_type_DRM_AURORA_SUB_END_TIMESTAMP_COPIES as u16;
        let ts_ty = uapi::drm_aurora_sub_type_DRM_AURORA_SUB_TIMESTAMPS as u16;
        let r_ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        let c_ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;

        let base_r = Rend {
            width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 16,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        let base_c = Comp {
            cdm_ctrl_stream_base: 0x10_2000_0000, cdm_ctrl_stream_end: 0x10_2000_1000,
            ..Default::default()
        };

        let decode_copies_into = |is_compute: bool, with_ts: bool, ts_first: bool,
                                  count: u16, pay_len: usize, vas: &[u64]| {
            let mut buf = [0u8; 512];
            let ts_block = if with_ts { ssz + tsz } else { 0 };
            let pkt_bytes = hsz + if is_compute { csz } else { rsz };
            let total = pkt_bytes + ts_block + ssz + pay_len;
            let ty = if is_compute { c_ty } else { r_ty };
            let mut o = put_pod(&mut buf, 0, &pkt_hdr(ty, total));
            o = if is_compute {
                put_pod(&mut buf, o, &base_c)
            } else {
                put_pod(&mut buf, o, &base_r)
            };
            let prim = uapi::drm_aurora_sub_timestamps {
                frag_end_va: if is_compute { 0 } else { 0x10_3000_0008 },
                compute_end_va: if is_compute { 0x10_3000_0010 } else { 0 },
                ..Default::default()
            };
            if with_ts && ts_first {
                o = put_pod(&mut buf, o, &uapi::drm_aurora_sub_hdr {
                    type_: ts_ty, count: 1, size_bytes: (ssz + tsz) as u32,
                });
                o = put_pod(&mut buf, o, &prim);
            }
            o = put_pod(&mut buf, o, &uapi::drm_aurora_sub_hdr {
                type_: sub_ty, count, size_bytes: (ssz + pay_len) as u32,
            });
            for &va in vas {
                o = put_pod(&mut buf, o, &va);
            }
            if pay_len > vas.len() * 8 {
                o += pay_len - vas.len() * 8;
            }
            if with_ts && !ts_first {
                o = put_pod(&mut buf, o, &uapi::drm_aurora_sub_hdr {
                    type_: ts_ty, count: 1, size_bytes: (ssz + tsz) as u32,
                });
                o = put_pod(&mut buf, o, &prim);
            }
            ring::decode_packet_with_copies(&buf[..o], &ring::RenderLimits::KUNIT, None)
        };

        /* DecodedCmd must stay within 1 KiB so per-command rings stay compact. */
        checks!(core::mem::size_of::<ring::DecodedCmd>() <= 1024);

        let mut all_zero_ts = decoded_pkt(r_ty);
        all_zero_ts.has_timestamps = true;
        eqs!(ok!(queue::timestamp_targets(&all_zero_ts, None, false, |_, _| Ok(()))) => 0);

        let all8: [u64; 8] = core::array::from_fn(|i| 0x10_4000_0000 + (i as u64) * 8);
        for (is_compute, expect_which) in [(false, 3usize), (true, 1usize)] {
            let (cmd1, copies1) =
                ok!(decode_copies_into(is_compute, false, false, 1, 8, &all8[..1]));
            let (cmd8, copies8) =
                ok!(decode_copies_into(is_compute, false, false, 8, 64, &all8));
            checks!(
                cmd1.has_timestamps, cmd8.has_timestamps,
                !queue::may_defer_doorbell(true, true, Some(&cmd1), true),
                !queue::may_defer_doorbell(true, true, Some(&cmd8), true),
            );
            eqs!(
                copies1.count => 1,
                copies1.vas[0] => all8[0],
                copies8.count => 8,
                copies8.vas => all8,
            );
            let mut targets = KVec::new();
            eqs!(ok!(queue::timestamp_targets(&cmd8, Some(&copies8), is_compute, |va, w| {
                targets.push((va, w), GFP_KERNEL).map_err(Into::into)
            })) => 8);
            for (i, &va) in all8.iter().enumerate() {
                eqs!(targets[i] => (va, expect_which));
            }

            /* Unmapped or failing VA lookup on a copy VA aborts timestamp resolution cleanly. */
            let mut seen = KVec::new();
            let err = queue::Queue::resolve_timestamp_writes(
                &cmd1,
                Some(&copies1),
                is_compute,
                |va| {
                    seen.push(va, GFP_KERNEL).map_err(Error::from)?;
                    Err(EINVAL)
                },
            );
            eqs!(err.err() => Some(EINVAL), seen.as_slice() => &[all8[0]]);

            let mut bad_copies = copies8.clone();
            bad_copies.count = (ring::MAX_TIMESTAMP_COPIES + 1) as u8;
            eqs!(
                queue::timestamp_targets(&cmd8, Some(&bad_copies), is_compute, |_, _| Ok(())).err()
                    => Some(EINVAL),
                queue::Queue::resolve_timestamp_writes(
                    &cmd8,
                    Some(&bad_copies),
                    is_compute,
                    |_| Err(EIO),
                )
                .err()
                    => Some(EINVAL),
            );

            /* Reusing a TimestampCopies across packets clears stale counts from prior packets. */
            let mut plain_buf = [0u8; 512];
            let plain_bytes = if is_compute {
                let mut o = put_pod(&mut plain_buf, 0, &pkt_hdr(c_ty, hsz + csz));
                o = put_pod(&mut plain_buf, o, &base_c);
                o
            } else {
                let mut o = put_pod(&mut plain_buf, 0, &pkt_hdr(r_ty, hsz + rsz));
                o = put_pod(&mut plain_buf, o, &base_r);
                o
            };
            let mut reused_cmd = decoded_pkt(r_ty);
            let mut reused_copies = copies8.clone();
            ok!(ring::decode_packet_into_with_copies(
                &plain_buf[..plain_bytes],
                &ring::RenderLimits::KUNIT,
                None,
                &mut reused_cmd,
                Some(&mut reused_copies),
            ));
            eqs!(reused_copies.count => 0, reused_cmd.has_timestamps => false);

            for ts_first in [false, true] {
                let (comb, comb_copies) =
                    ok!(decode_copies_into(is_compute, true, ts_first, 2, 16, &all8[..2]));
                let mut pairs = KVec::new();
                eqs!(ok!(queue::timestamp_targets(&comb, Some(&comb_copies), is_compute, |va, w| {
                    pairs.push((va, w), GFP_KERNEL).map_err(Into::into)
                })) => 3);
                let prim_va = if is_compute { 0x10_3000_0010 } else { 0x10_3000_0008 };
                eqs!(
                    pairs[0] => (prim_va, expect_which),
                    pairs[1] => (all8[0], expect_which),
                    pairs[2] => (all8[1], expect_which),
                );
            }
        }

        /* Invalid counts, mismatched lengths, zero/unaligned/wrapping VAs, and duplicates fail. */
        eqs!(
            decode_copies_into(false, false, false, 0, 0, &[]).err() => Some(EINVAL),
            decode_copies_into(true, false, false, 0, 0, &[]).err() => Some(EINVAL),
            decode_copies_into(false, false, false, 1, 16, &all8[..2]).err() => Some(EINVAL),
            decode_copies_into(false, false, false, 2, 8, &all8[..1]).err() => Some(EINVAL),
            decode_copies_into(false, false, false, 9, 72, &[0x10_4000_0000; 9]).err()
                => Some(EINVAL),
            decode_copies_into(false, false, false, 1, 8, &[0]).err() => Some(EINVAL),
            decode_copies_into(true, false, false, 2, 16, &[all8[0], 0]).err() => Some(EINVAL),
            decode_copies_into(false, false, false, 1, 8, &[0x10_4000_0004]).err() => Some(EINVAL),
            decode_copies_into(true, false, false, 1, 8, &[u64::MAX - 7]).err() => Some(EINVAL),
        );

        let mut dup = [0u8; 256];
        let mut o = put_pod(&mut dup, 0, &pkt_hdr(c_ty, hsz + csz + 2 * (ssz + 8)));
        o = put_pod(&mut dup, o, &base_c);
        for va in [all8[0], all8[1]] {
            o = put_pod(&mut dup, o, &uapi::drm_aurora_sub_hdr {
                type_: sub_ty, count: 1, size_bytes: (ssz + 8) as u32,
            });
            o = put_pod(&mut dup, o, &va);
        }
        eqs!(decode_kunit(&dup[..o]).err() => Some(EINVAL));
    }
}
