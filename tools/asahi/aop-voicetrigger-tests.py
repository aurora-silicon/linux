#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Check idle AOP voice trigger probe and run the real state reads on a host."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
DRIVER = 'drivers/soc/apple/aop_voicetrigger_drv.rs'
AOP = 'rust/kernel/soc/apple/aop.rs'


def function(source, marker, indent=''):
    start = source.index(marker)
    end = source.index('\n' + indent + '}', start)
    return source[start:end + len(indent) + 2]


def program(tree):
    driver = (tree / DRIVER).read_text()
    probe = function(driver, "fn probe<'bound>", '    ')
    if re.search(r'\.(state|call|epic_call_ret)\s*\(', probe):
        raise AssertionError('Probe must not query the idle voice trigger engine')
    listen = function(driver, 'fn listen(', '    ')
    if not (listen.index('self.privacy.acquire(') <
            listen.index('self.prepare_configure(') < listen.index('self.configure(')):
        raise AssertionError('Check state after privacy admission and before configure')
    constants = ('PROP_STATE', 'SUBTYPE_GET_PROPERTY', 'SUBTYPE_RESET',
                 'STATE_READY', 'STATE_CONFIGURED', 'STATE_RUNNING')
    return '\n'.join([
        function((tree / AOP).read_text(), 'pub const fn from_fourcc('),
        function(driver, 'fn le_u32('),
        *(re.search(rf'^const {name}: .*;', driver, re.M)[0] for name in constants),
        HARNESS,
        function(driver, 'fn state(', '    '),
        function(driver, 'fn prepare_configure(', '    '),
        '}',
    ])


HARNESS = r"""
use std::cell::RefCell;
type Result<T = ()> = std::result::Result<T, i32>;
type Coherent<'a, T> = Box<T>;
const EIO: i32 = -5;
macro_rules! dev_err {
    ($log:expr, $($arg:tt)*) => { $log.borrow_mut().push(format!($($arg)*)) }
}
macro_rules! dev_warn {
    ($log:expr, $($arg:tt)*) => { panic!($($arg)*) }
}
struct Aop;
impl Aop {
    unsafe fn shared_buffer(&self, contents: &[u8]) -> Result<Coherent<'static, [u8]>> {
        Ok(contents.into())
    }
}
struct VoiceTrigger {
    aop: Aop,
    dev: RefCell<Vec<String>>,
    reply: Result<(u32, Vec<u8>)>,
    calls: RefCell<Vec<&'static str>>,
}

fn run(reply: Result<(u32, Vec<u8>)>, expected: Result, calls: &[&str]) -> Vec<String> {
    let vt = VoiceTrigger { aop: Aop, dev: RefCell::default(), reply, calls: RefCell::default() };
    let result = vt.prepare_configure(b"model");
    assert_eq!(result.map(|buf| assert_eq!(&*buf, b"model")), expected);
    assert_eq!(vt.calls.into_inner(), calls);
    vt.dev.into_inner()
}

#[test]
fn first_write_checks_state() {
    for state in [STATE_READY, STATE_CONFIGURED] {
        assert!(run(Ok((0, state.to_le_bytes().to_vec())), Ok(()), &["get"]).is_empty());
    }
}

#[test]
fn running_engine_must_stop_before_configure() {
    let reply = Ok((0, STATE_RUNNING.to_le_bytes().to_vec()));
    assert!(run(reply, Ok(()), &["get", "reset", "wait"]).is_empty());
}

#[test]
fn refused_state_read_is_logged_and_fails() {
    let log = run(Ok((0xe00002c2, vec![])), Err(EIO), &["get"]);
    assert_eq!(log.len(), 1);
    assert!(log[0].contains("0xe00002c2"));
}

#[test]
fn short_replies_fail_without_reading_past_the_end() {
    for len in 0..4 {
        let log = run(Ok((0, vec![0; len])), Err(EIO), &["get"]);
        assert_eq!(log.len(), 1);
        assert!(log[0].contains("short"));
    }
}

#[test]
fn transport_failures_propagate() {
    run(Err(-110), Err(-110), &["get"]);
}

impl VoiceTrigger {
    fn call(&self, subtype: u16, words: &[u32], len: usize) -> Result<(u32, Vec<u8>)> {
        assert_eq!((subtype, words, len), (0xa, &[0, 1][..], 4));
        self.calls.borrow_mut().push("get");
        self.reply.clone()
    }
    fn control(&self, subtype: u16) -> Result {
        assert_eq!(subtype, SUBTYPE_RESET);
        self.calls.borrow_mut().push("reset");
        Ok(())
    }
    fn wait_state(&self, state: u32) -> Result {
        assert_eq!(state, STATE_CONFIGURED);
        self.calls.borrow_mut().push("wait");
        Ok(())
    }
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=ROOT)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / 'state'
        subprocess.run([os.getenv('RUSTC', 'rustc'), '--edition=2021', '--test',
                        '-o', binary, '-'], input=program(args.tree),
                       text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == '__main__':
    main()
