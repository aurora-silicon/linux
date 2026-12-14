#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the G17 reload paths with a persistent PMGR and a mock power word."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--mutation', choices=['skip-l2', 'skip-unwind', 'unsafe-copy', 'skip-withdraw'])
mutation = parser.parse_args().mutation

ROOT = Path(__file__).resolve().parents[2]
GPU = ROOT / 'drivers/gpu/drm/asahi/g17'
SLEEP = (GPU / 'sleep.c').read_text()
PMGR = (ROOT / 'drivers/pmdomain/apple/pmgr-pwrstate.c').read_text()


def function(source, name):
    start = re.search(r'^.*\b' + name + r'\([^;)]*\)\n\{', source, re.M).start()
    return source[start:source.index('\n}', start) + 2] + '\n'


code = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
#define EPROBE_DEFER 517
#define BIT(n) (1U << (n))
#define GENMASK(h,l) ((~0U >> (31-(h))) & (~0U << (l)))
#define FIELD_GET(m,v) (((v) & (m)) >> __builtin_ctz(m))
#define FIELD_PREP(m,v) (((v) << __builtin_ctz(m)) & (m))
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v,x) ((v) = (x))
#define cmpxchg(p,o,n) do { if (*(p) == (o)) *(p) = (n); } while (0)
#define __free(t)
#define dev_info(d,...) ((void)printf(__VA_ARGS__))
#define dev_err(d,...) dev_info(d,__VA_ARGS__)
#define dev_err_probe(d,e,...) (e)
struct device_node { struct device_node *parent; } node = { &node };
struct device { struct device_node *of_node; } dev = { &node };
struct regmap { u32 word; } map;
struct apple_pmgr_ps { u32 handoff; bool handoff_failed; } ps;
static struct apple_pmgr_ps *apple_pmgr_ps_from_node(struct device_node *n) { return &ps; }
static int asahi_g17_power_node(struct device *d, struct device_node **n, u32 *o)
{ *n = &node; *o = 0; return 0; }
static int asahi_g17_ps_map(struct device *d, struct device_node **n, struct regmap **m, u32 *o)
{ *m = &map; return asahi_g17_power_node(d, n, o); }
#define of_node_put(n) ((void)(n))
#define of_property_read_u32(...) (-ENOENT)
#define regmap_read(m,o,p) (*(p) = (m)->word, 0)
static int reset, lower, fail, step, down;
static bool t8140 = true, named, reusable;
#define SZ_16K 16384
#define IS_ALIGNED(x,n) (!((x) & ((n)-1)))
#define of_device_is_compatible(np,c) (t8140 && !strcmp(c, "apple,agx-t8140"))
#define of_property_match_string(np,p,n) (named ? 0 : -1)
#define of_find_node_by_path(p) (!strcmp(p, "/reserved-memory/uat-l2-pagetables") ? &node : NULL)
#define of_device_is_available(np) true
#define of_property_read_bool(np,p) reusable
struct resource { uintptr_t start, size; };
struct reserved_mem { uintptr_t base, size; };
static unsigned char l2[SZ_16K] __attribute__((aligned(SZ_16K)));
static struct reserved_mem l2_mem = { (uintptr_t)l2, sizeof(l2) };
#define of_reserved_mem_lookup(np) (&l2_mem)
#define DEFINE_RES_MEM(p,s) ((struct resource){ p, s })

static int asahi_g17_asc_reset(struct device *d) { return reset; }
static int asahi_g17_power_auto_off(struct device *d, u32 *saved)
{ assert(down++ == 1); return fail == 5 ? -EIO : 0; }
static int asahi_g17_power_lower(struct device *d)
{ assert(down++ == 2); if (!lower) map.word = 0; return lower; }
'''
code += '\n'.join(re.findall(r'^#define PS_.*', SLEEP, re.M)) + '\n'
code += function(PMGR, 'apple_pmgr_ps_handoff')
code += function(PMGR, 'apple_pmgr_ps_invalidate_handoff')
code += function(SLEEP, 'asahi_g17_ps_on')
code += r'''
static int asahi_g17_power_raise(struct device *d, u32 saved)
{
    assert(step++ == 0);
    map.word = asahi_g17_ps_on(d, map.word, saved) | PS_ACTUAL;
    assert(!(map.word & PS_AUTO_ENABLE));
    return fail == 1 ? -ETIMEDOUT : 0;
}
static int asahi_g17_power_auto_on(struct device *d, u32 saved)
{
    assert(step++ == 1);
    map.word |= saved & PS_AUTO_ENABLE;
    return fail == 2 ? -EIO : 0;
}
static int asahi_g17_pmp_request(struct device *d, bool on)
{
    if (!on) { assert(down++ == 0); return fail == 6 ? -EIO : 0; }
    assert(step++ == 2);
    if (fail == 4) map.word = 0;
    return fail == 3 ? -EIO : 0;
}
'''
code += function(SLEEP, 'asahi_g17_power_live')
code += function(SLEEP, 'asahi_g17_boot_l2')
code += function(SLEEP, 'asahi_g17_power_off_after_stop')
code += function(SLEEP, 'asahi_g17_power_for_probe')
code += r'''
static int probe(u32 word)
{
    step = down = 0;
    map.word = word;
    return asahi_g17_power_for_probe(&dev);
}

void controls(void)
{
    const u32 off = 0x0f002300, idle = 0x1000230f, active = 0x1b0423ff;
    const u32 policy = PS_AUTO_ENABLE | PS_AUTO | PS_MIN;

    struct resource res;
    t8140 = false;
    assert(!asahi_g17_boot_l2(&dev, &res));
    t8140 = named = true;
    assert(!asahi_g17_boot_l2(&dev, &res));
    named = false;
    reusable = true;
    assert(asahi_g17_boot_l2(&dev, &res) == -ENODEV);
    reusable = false;
    l2_mem.size--;
    assert(asahi_g17_boot_l2(&dev, &res) == -EINVAL);
    l2_mem.size++;
    assert(asahi_g17_boot_l2(&dev, &res) == 1 && res.start == (uintptr_t)l2);

    assert(probe(off) == -ENODATA && !ps.handoff && !step);
    assert(!probe(idle) && ps.handoff == idle && !step);
    assert(probe(off) == 1 && step == 3 && (map.word & policy) == (idle & policy));
    ps.handoff = 0;
    assert(!probe(active) && ps.handoff == active && !step);
    assert(!probe(idle) && ps.handoff == active && !step);
    assert(probe(0) == 1 && step == 3 && (map.word & policy) == (active & policy));
    assert(probe(PS_TARGET) == -EIO && !step);
    assert(probe(PS_BUSY) == -EIO && !step);
    for (fail = 1; fail <= 4; ++fail) {
        assert(probe(off) == (fail == 1 ? -ETIMEDOUT : -EIO));
        assert(step == (fail < 3 ? fail : 3) && down == 3 && !map.word);
        assert(probe(active) == -EIO && !step);
        ps.handoff_failed = false;
    }
    reset = -EOPNOTSUPP;
    for (fail = 5; fail <= 6; ++fail) {
        step = down = 0;
        assert(!asahi_g17_power_off_after_stop(&dev));
        assert(down == (fail == 6 ? 1 : 2) && ps.handoff_failed);
        ps.handoff_failed = false;
    }
    fail = 0;
    for (int i = 0; i < 4; ++i) {
        reset = i & 1 ? -EOPNOTSUPP : 0;
        lower = i & 2 ? -ETIMEDOUT : 0;
        step = down = 0;
        bool restore = asahi_g17_power_off_after_stop(&dev);
        assert(down == 3 && restore == (i != 3));
        assert(ps.handoff_failed == (lower != 0));
    }
}

void *setup(int mode)
{
    step = down = fail = 0;
    ps.handoff_failed = false;
    reset = -EOPNOTSUPP;
    lower = mode == 2 ? -EIO : 0;
    reusable = mode == 3;
    map.word = mode == 0 ? 0x1f0023ff : 0x0f002300;
    memset(l2, 0, sizeof(l2));
    return &dev;
}
int stopped(void) { return down == 3 && !map.word; }
unsigned char *table(void) { return l2; }
'''

# Link the production probe guard and snapshot code to the C power and DT mocks.
# One L2 descriptor names a populated MMIO leaf left over from an earlier boot.
sleep = (GPU / 'sleep.rs').read_text()
memory = (GPU.parent / 'boot_memory.rs').read_text()
types = (ROOT / 'rust/kernel/types.rs').read_text()
pg = (GPU.parent / 'pgtable.rs').read_text()
guard = types[types.index('pub struct ScopeGuard'):types.index('\n}', types.index('Drop for ScopeGuard')) + 2]
probe = sleep[sleep.index('pub(super) fn power_for_probe'):sleep.index('impl Shared {')]
snapshot = memory[memory.index('pub(crate) fn prepare'):memory.index('#[kernel::macros')]
prepare = pg[pg.index('    fn prepare_tables('):pg.index('    /// Walk IOVAs')]
rust = r'''
use std::{ptr, mem::MaybeUninit, ffi::CStr, ops::Range, sync::atomic::{AtomicU64, Ordering}};
type Result<T = ()> = std::result::Result<T, i32>;
const ENODEV: i32 = -19;
const EINVAL: i32 = -22;
const ENOENT: i32 = -2;
const EBUSY: i32 = -16;
pub mod kernel {
    pub mod error {
        pub fn to_result(n: i32) -> super::super::Result { if n < 0 { Err(n) } else { Ok(()) } }
    }
    pub mod types {
        use std::ops::{Deref,DerefMut};
''' + guard + r'''
    }
}
macro_rules! dev_info { ($dev:expr, $($arg:tt)*) => { println!($($arg)*) }; }
macro_rules! dev_err { ($dev:expr, $($arg:tt)*) => { println!($($arg)*) }; }
#[repr(C)] struct Resource { start: *mut u8, size: usize }
struct Mem(Resource);
enum MemFlag { WB }
impl Mem {
    unsafe fn try_new(r: Resource, _: MemFlag) -> Result<Self> { Ok(Self(r)) }
    fn ptr(&self) -> *mut u8 { self.0.start }
    fn size(&self) -> usize { self.0.size }
}
fn clean_invalidate_poc(_: *mut u8, _: usize) {}
fn clean_poc(_: *const u8, _: usize) {}
fn poc_barrier() {}
mod device {
    use super::*;
    pub struct Device(pub *mut (), pub std::cell::UnsafeCell<[u8; 8]>);
    impl Device {
        pub fn as_raw(&self) -> *mut () { self.0 }
        pub fn of_node(&self) -> Option<&Self> { Some(self) }
        pub fn get_property(&self, _: &CStr) -> Result<Vec<u8>> { Ok(b"pagetables\0fw-text\0".to_vec()) }
        pub fn reserved_mem_region_to_resource_byname(&self, name: &CStr) -> Result<Resource> {
            assert_eq!(name, c"pagetables");
            Ok(Resource { start: self.1.get().cast(), size: 8 })
        }
    }
}
unsafe extern "C" {
    fn controls();
    fn setup(mode: i32) -> *mut ();
    fn stopped() -> i32;
    fn table() -> *mut u8;
    fn asahi_g17_boot_l2(dev: *mut (), res: *mut Resource) -> i32;
    fn asahi_g17_power_for_probe(dev: *mut ()) -> i32;
    fn asahi_g17_power_off_after_stop(dev: *mut ()) -> bool;
}
mod boot_memory {
    use super::*;
''' + snapshot.replace('KVec', 'Vec').replace('KVVec<u8>', 'Vec<u8>').replace(
    'KVVec::from_elem(0u8, mem.size(), GFP_KERNEL)?', 'vec![0; mem.size()]').replace(
    'regions.push(Region::new(res)?, GFP_KERNEL)?;', 'regions.push(Region::new(res)?);').replace(
    'CStr::from_bytes_with_nul(name)?', 'CStr::from_bytes_with_nul(name).unwrap()') + r'''
}
use boot_memory::Carried;
''' + probe.replace('pub(super) ', '') + r'''
const UAT_PGMSK: usize = 16383;
enum Missing { Skip, Admit }
struct Table;
impl Table {
    fn with_pages(&self, _: Range<u64>, _: Missing, _: bool,
                  f: impl FnOnce(u64, &[AtomicU64]) -> Result) -> Result {
        if unsafe { *table().add(192 * 8) } == 0 { return Ok(()) }
        f(0x2180000000, &[AtomicU64::new(0x301014003)])
    }
''' + prepare + r'''
}
fn main() {
    unsafe { controls() };
    let map = || Table.prepare_tables(0xfffffc2180000000..0xfffffc2180004000, Missing::Admit);
    for mode in 0..5 {
        let dev = device::Device(unsafe { setup(mode) }, std::cell::UnsafeCell::new([0; 8]));
        let probe = power_for_probe(&dev);
        if mode == 3 {
            assert!(matches!(probe, Err(ENODEV)));
            assert_eq!(unsafe { stopped() }, 1);
            continue;
        }
        let guard = probe.unwrap();
        unsafe { *table().add(192 * 8) = 3 };
        assert_eq!(map(), Err(EBUSY));
        if mode == 4 {
            let memory = guard.dismiss();
            assert_eq!(unsafe { stopped() }, 0);
            assert_eq!(map(), Err(EBUSY));
            power_off_after_stop(&dev, memory);
        } else {
            drop(guard);
        }
        let restored = mode == 1 || mode == 4;
        assert_eq!(unsafe { stopped() }, i32::from(restored));
        assert_eq!(map(), if restored { Ok(()) } else { Err(EBUSY) });
    }
}
'''

if mutation == 'skip-l2':
    rust = rust.replace('if extra == 1 {', 'if false {')
elif mutation == 'skip-unwind':
    rust = rust.replace('if raised > 0 {', 'if false {')
elif mutation == 'unsafe-copy':
    rust = rust.replace('if unsafe { asahi_g17_power_off_after_stop(dev.as_raw().cast()) } {',
                        'if unsafe { asahi_g17_power_off_after_stop(dev.as_raw().cast()) } || true {')
elif mutation == 'skip-withdraw':
    code = code.replace('request = asahi_g17_pmp_request(dev, false);', 'request = 0;')

with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / 'reload'
    obj = Path(tmp) / 'power.o'
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-x', 'c', '-c', '-', '-o', obj],
                   input=code, text=True, check=True)
    subprocess.run(['rustc', '--edition=2021', '-', '-C', f'link-arg={obj}', '-o', binary],
                   input=rust, text=True, check=True)
    raise SystemExit(subprocess.run([binary]).returncode)
