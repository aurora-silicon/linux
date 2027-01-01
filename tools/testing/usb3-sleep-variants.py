#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""usb3-sleep-variants.py: which way of starting USB again after a deep sleep keeps USB 3?

For the test branch test/m3-usb-sleep-variants-7.4 only. Plug one USB 3 device (no disk in use)
straight into a USB-C port, save your work, then:

  sudo python3 usb3-sleep-variants.py              10 rounds of 3 deep sleeps, about 20 minutes
  sudo python3 usb3-sleep-variants.py --rounds 1   a short try

The Mac goes to sleep and wakes by itself. Each round has one sleep per variant, in turning order.
If the device comes back at USB 2 speed, the script switches its port off and on. It stops when
that doesn't bring USB 3 back. It opens no disk, prints no serial numbers, sends nothing, and puts
its settings back at the end.
"""
import argparse, glob, os, re, subprocess, sys, time

USB = '/sys/bus/usb/devices/'
PAR = '/sys/module/dwc3_apple/parameters/'
BASE = {'test_pipe_reset': 'N', 'test_no_p3': 'N', 'test_start_ms': '250'}
VARIANTS = {
    'as-is': {},
    'pipe-reset': {'test_pipe_reset': 'Y'},
    'start-late': {'test_start_ms': '1500'},
    'no-p3': {'test_no_p3': 'Y'},
}

def rd(p, d=''):
    try:
        with open(p, 'rb') as f:
            return f.read().replace(b'\0', b'').decode(errors='replace').strip()
    except OSError:
        return d

def wr(p, v):
    with open(p, 'w') as f:
        f.write(v)

def klog():
    return subprocess.run(['dmesg'], capture_output=True, text=True, errors='replace').stdout

class Stop(Exception):
    pass

class Mac:
    """Everything that touches the machine."""
    def __init__(self):
        self.ctl = self.id = None
        for d, ctl, _ in self.devices():
            if self.speed_of(d) >= 5000:
                self.ctl, self.id = ctl, self.id_of(d)
                break
        if not self.ctl:
            raise Stop('no USB 3 device directly on a USB-C port (behind a dock does not count)')

    @staticmethod
    def devices():
        for d in sorted(glob.glob(USB + '*-1')):
            m = re.search(r'/([0-9a-f]+\.usb)/(xhci-hcd\.\d+\.auto)/usb\d+/\d+-1$', os.path.realpath(d))
            if m:
                yield d, m.group(1), m.group(2)

    @staticmethod
    def speed_of(d):
        return float(rd(d + '/speed', '0') or 0)

    @staticmethod
    def id_of(d):
        return rd(d + '/idVendor') + ':' + rd(d + '/idProduct')

    def speed(self):
        """Fastest speed of our device on its controller, 0 while it is gone."""
        return max([self.speed_of(d) for d, c, _ in self.devices() if c == self.ctl and self.id_of(d) == self.id] or [0])

    def disk_mounted(self):
        for dev in glob.glob('/sys/block/*'):
            if '/usb' in os.path.realpath(dev):
                n = os.path.basename(dev)
                if n in rd('/proc/self/mounts') or n in rd('/proc/swaps') or \
                   glob.glob(dev + '/holders/*') or glob.glob(dev + '/*/holders/*'):
                    return True
        return False

    def portsc(self):
        for x in glob.glob(f'/sys/devices/platform/**/{self.ctl}/xhci-hcd.*.auto', recursive=True):
            p = sorted(glob.glob(f'/sys/kernel/debug/usb/xhci/{os.path.basename(x)}/ports/port*/portsc'))
            if p:
                return rd(p[-1])
        return '?'

    def set(self, values):
        for k, v in {**BASE, **values}.items():
            wr(PAR + k, v)

    def sleep(self):
        """One deep sleep. True if the Mac really slept."""
        ok = '/sys/power/suspend_stats/success'
        before = int(rd(ok, '0'))
        subprocess.run(['rtcwake', '-d', self.rtc, '-m', 'mem', '-s', '12'], capture_output=True)
        deep = re.findall(r'suspend entry \((\w+)\)', klog())[-1:] == ['deep']
        return deep and int(rd(ok, '0')) == before + 1

    def replug(self):
        """Both halves of the port off and on."""
        ports = set()
        for root in glob.glob(USB + 'usb*'):
            if f'/{self.ctl}/' in os.path.realpath(root) + '/':
                b = os.path.basename(root)[3:]
                ports.update(glob.glob(f'{root}/{b}-0:1.0/usb{b}-port1/disable'))
        if len(ports) != 2:
            raise Stop('cannot switch the port off')
        try:
            for p in ports:
                wr(p, '1')
            time.sleep(2)
        finally:
            for p in ports:
                wr(p, '0')

    def settle(self, secs=15):
        """Seconds until USB 3 is back, None if it isn't; the speed must hold for 3 s."""
        t = time.time()
        while time.time() - t < secs:
            if self.speed() >= 5000:
                took = time.time() - t
                time.sleep(3)
                return took if self.speed() >= 5000 else None
            time.sleep(.2)
        return None

def order(names, r):
    r %= len(names)
    return names[r:] + names[:r]

def run(mac, names, rounds, out=print):
    good = dict.fromkeys(names, 0)
    done = dict.fromkeys(names, 0)
    replugs = [0, 0]
    for r in range(rounds):
        for n in order(names, r):
            if mac.disk_mounted():
                raise Stop('a USB disk is mounted, please eject it')
            mac.set(VARIANTS[n])
            if not mac.sleep():
                out(f'round {r+1} {n}: NO DEEP SLEEP, does not count')
                # the next row must still start with a device at USB 3
                if mac.settle() is None:
                    mac.replug()
                    if mac.settle() is None:
                        out('stopping: USB 3 is not back after a refused sleep')
                        return good, done, replugs
                continue
            took = mac.settle()
            done[n] += 1
            if took is not None:
                good[n] += 1
                out(f'round {r+1} {n}: USB 3 back after {took:.1f} s')
                continue
            out(f'round {r+1} {n}: LOST, speed {mac.speed():.0f}, USB 3 port: {mac.portsc()}')
            replugs[1] += 1
            mac.replug()
            if mac.settle() is None:
                out('stopping: switching the port off and on did not bring USB 3 back')
                return good, done, replugs
            replugs[0] += 1
            out('  back at USB 3 after switching the port off and on')
    return good, done, replugs

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--rounds', type=int, default=10)
    ap.add_argument('--variants', default='as-is,pipe-reset,start-late', help='of: ' + ', '.join(VARIANTS))
    a = ap.parse_args()
    names = a.variants.split(',')
    if os.geteuid():
        raise Stop('please run it with sudo')
    if not set(names) <= set(VARIANTS) or len(set(names)) != len(names):
        raise Stop('unknown or repeated variant')
    if not os.path.exists(PAR + 'test_pipe_reset'):
        raise Stop('this is not the test kernel')
    mac = Mac()
    mac.rtc = next((os.path.basename(r) for r in glob.glob('/sys/class/rtc/rtc*')
                    if rd(r + '/name').startswith('apple-pmu')), None)
    if not mac.rtc or 'deep' not in rd('/sys/power/mem_sleep'):
        raise Stop('this Mac has no deep sleep here')
    print(rd('/proc/device-tree/model'), '|', os.uname().release, '|', mac.id, 'on', mac.ctl)
    gctl = re.search(r'GCTL\s*=\s*(\S+)', rd(f'/sys/kernel/debug/usb/{mac.ctl}/regdump'))
    print('GCTL', gctl.group(1) if gctl else '?')
    old = re.sub(r'.*\[(.*)\].*', r'\1', rd('/sys/power/mem_sleep'))
    try:
        wr('/sys/power/mem_sleep', 'deep')
        good, done, rep = run(mac, names, a.rounds)
    finally:
        mac.set({})
        wr('/sys/power/mem_sleep', old)
    print('\nRESULT, USB 3 kept after the sleep:')
    for n in names:
        print(f'  {n:<11} {good[n]} of {done[n]}')
    print(f'Port switched off and on after a loss: USB 3 back {rep[0]} of {rep[1]} times')

if __name__ == '__main__':
    try:
        main()
    except Stop as e:
        print('STOP:', e)
        sys.exit(2)
