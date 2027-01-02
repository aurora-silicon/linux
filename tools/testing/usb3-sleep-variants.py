#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""usb3-sleep-variants.py: which way of starting USB again after a deep sleep keeps USB 3?

For the test branch test/m3-usb-sleep-variants-7.4 only. Plug one USB 3 device (no disk in use)
straight into a USB-C port, save your work, then:

  sudo python3 usb3-sleep-variants.py              10 rounds of 2 deep sleeps, about 15 minutes
  sudo python3 usb3-sleep-variants.py --rounds 1   a short try

The Mac goes to sleep and wakes by itself. Each round has one sleep per variant, in turning order.
If USB 3 is lost, the script asks you to unplug the device and plug it in again, and goes on. The
USB drivers' messages of every wake go into a file, so that good and bad wakes can be compared. It
opens no disk, keeps no serial numbers, sends nothing, and puts its settings back at the end.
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
DEBUG = ('drivers/phy/apple/atc.c', 'drivers/usb/dwc3/dwc3-apple.c', 'drivers/usb/typec/tipd/core.c')
DYN = '/proc/dynamic_debug/control'
KEEP = re.compile(r'phy-apple-atc|dwc3-apple|tps6598x|cd321x|tipd|typec|xhci|usb \S+: |hub \S+: |PM: suspend|TEST:')
DROP = re.compile(r'SerialNumber|Manufacturer:|Product:')

def wake_log(text):
    """The USB lines since the last sleep began, without names and serial numbers."""
    lines = text.splitlines()
    start = max([i for i, l in enumerate(lines) if 'PM: suspend entry' in l] or [0])
    return [l for l in lines[start:] if KEEP.search(l) and not DROP.search(l)]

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
        for x in glob.glob(f'/sys/bus/platform/devices/{self.ctl}/xhci-hcd.*.auto'):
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

    @staticmethod
    def debug(on):
        for f in DEBUG:
            try:
                wr(DYN, f'file {f} {"+" if on else "-"}p')
            except OSError as e:
                print(f'no driver messages from {f}: {e}')

    @staticmethod
    def plug():
        """Which way round each connected USB-C plug is."""
        seen = [(os.path.basename(p), rd(p + '/orientation')) for p in sorted(glob.glob('/sys/class/typec/port[0-9]'))]
        return ' '.join(f'{p}={o}' for p, o in seen if o in ('normal', 'reverse')) or 'no plug seen'

    def note(self, title):
        """Add the driver messages of the last wake to the file."""
        with open(self.log, 'a') as f:
            f.write(f'\n===== {title}\n' + '\n'.join(wake_log(klog())) + '\n')

    def replug(self):
        """Have the device plugged in again by hand."""
        print('  PLEASE unplug the device, wait 3 seconds, plug it in again the same way round (5 minutes time)')
        return self.settle(300) is not None

    def settle(self, secs=15):
        """Seconds until USB 3 is back, None if it isn't; the speed must hold for 3 s."""
        t = time.time()
        while time.time() - t < secs:
            if self.speed() >= 5000:
                took = time.time() - t
                time.sleep(3)
                if self.speed() >= 5000:
                    return took
            time.sleep(.2)
        return None

def order(names, r):
    r %= len(names)
    return names[r:] + names[:r]

def run(mac, names, rounds, out=print):
    good = dict.fromkeys(names, 0)
    done = dict.fromkeys(names, 0)
    for r in range(rounds):
        for n in order(names, r):
            if mac.disk_mounted():
                out('stopping: a USB disk is mounted, please eject it')
                return good, done
            mac.set(VARIANTS[n])
            before = mac.plug()
            if not mac.sleep():
                out(f'round {r+1} {n}: NO DEEP SLEEP, does not count')
                # the next row must still start with a device at USB 3
                if mac.settle() is None and not mac.replug():
                    out('stopping: USB 3 is not back after a refused sleep')
                    return good, done
                continue
            took = mac.settle()
            done[n] += 1
            plug = mac.plug()
            plug = plug if plug == before else f'{before} -> {plug}'
            if took is not None:
                good[n] += 1
                out(f'round {r+1} {n}: USB 3 back after {took:.1f} s, plug {plug}')
                mac.note(f'round {r+1} {n}: GOOD, plug {plug}')
                continue
            out(f'round {r+1} {n}: LOST, speed {mac.speed():.0f}, plug {plug}, USB 3 port: {mac.portsc()}')
            mac.note(f'round {r+1} {n}: LOST, plug {plug}')
            if not mac.replug():
                out('stopping: no USB 3 device after 5 minutes')
                return good, done
            out(f'  back at USB 3 after the replug, plug {mac.plug()}')
            mac.note(f'round {r+1} {n}: the same sleep with the replug after it')
    return good, done

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--rounds', type=int, default=10)
    ap.add_argument('--variants', default='as-is,start-late', help='of: ' + ', '.join(VARIANTS))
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
    mac.log = os.path.abspath(f'usb3-wakes-{time.strftime("%H%M%S")}.txt')
    old = re.sub(r'.*\[(.*)\].*', r'\1', rd('/sys/power/mem_sleep'))
    try:
        wr('/sys/power/mem_sleep', 'deep')
        mac.debug(True)
        good, done = run(mac, names, a.rounds)
    finally:
        mac.debug(False)
        mac.set({})
        wr('/sys/power/mem_sleep', old)
    print('\nRESULT, USB 3 kept after the sleep:')
    for n in names:
        print(f'  {n:<11} {good[n]} of {done[n]}')
    print('Driver messages of every wake:', mac.log)

if __name__ == '__main__':
    try:
        main()
    except Stop as e:
        print('STOP:', e)
        sys.exit(2)
