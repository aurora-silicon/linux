#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Pick and run the Apple KUnit suites for a change (apple-build-kunit.yml).

  apple-kunit.py plan [--full] [--files FILE | --suites 'A B']   matrix JSON
  apple-kunit.py run SUITE...   run suites in order in one build dir

plan reads the changed files from FILE (one path per LF/CRLF line) or `git diff HEAD^1 HEAD`
(a PR's merge commit). A suite runs when the change touches its paths. A header
no table entry names selects the suites whose sources include it, or the smoke
set when none or more than four do. Other shared code (Kconfig, Makefile, rust/,
arm64, KUnit tooling) selects the smoke set. --full selects every suite, one
matrix entry (job) each; otherwise each entry holds up to four suites.
"""
import fnmatch
import functools
import json
import os
import re
import subprocess
import sys
import time

RTKIT = ['drivers/soc/apple/rtkit*', 'drivers/soc/apple/mailbox*']
MEDIA = 'drivers/media/platform/apple/'
# name, kunitconfig, Rust, paths, extra kunit.py arguments. Suites with similar
# configurations sit next to each other, so a shared build dir rebuilds less.
SUITES = [
    ('ane-boot', 'drivers/accel/ane/boot.kunitconfig', False,
     ['drivers/accel/ane/', 'include/uapi/drm/ane*'], ['--qemu_args=-smp 4']),
    ('capture-privacy', 'drivers/misc/capture_privacy.kunitconfig', False,
     ['drivers/misc/capture_privacy*', 'include/linux/capture_privacy.h'], []),
    ('clpc', 'drivers/soc/apple/clpc.kunitconfig', False, ['drivers/soc/apple/clpc*', 'drivers/pmdomain/apple/pmc*'], []),
    ('apple-mcc', 'drivers/memory/apple/mcc.kunitconfig', False,
     ['drivers/memory/apple/mcc*', 'include/linux/soc/apple/mcc.h'], []),
    ('panel-notch', 'drivers/soc/apple/panel-notch.kunitconfig', False,
     ['drivers/soc/apple/panel-notch*', 'include/linux/soc/apple/panel-notch.h', 'drivers/hid/hid-apple-mtp-kiwi.c'], []),
    ('display-gate', 'drivers/soc/apple/display-gate.kunitconfig', False,
     ['drivers/soc/apple/display-gate*', 'drivers/soc/apple/*-gate-test.dtso', 'drivers/soc/apple/*pmp.dtso'], []),
    ('display-ops', 'drivers/soc/apple/display-ops.kunitconfig', False, ['drivers/soc/apple/display-ops*'], []),
    ('ane-pm', 'tools/testing/selftests/drivers/ane/pm.kunitconfig', False,
     ['drivers/accel/ane/', 'tools/testing/selftests/drivers/ane/'], []),
    ('ane-drv', 'drivers/accel/ane/drv.kunitconfig', False,
     ['drivers/accel/ane/', 'include/uapi/drm/ane*', 'include/linux/soc/apple/ane.h'], []),
    ('dcp-fabric', 'drivers/gpu/drm/apple/tests/.kunitconfig', False, ['drivers/gpu/drm/apple/'], []),
    ('dcp-topology', 'drivers/gpu/drm/apple/tests/topology.kunitconfig', False, ['drivers/gpu/drm/apple/'] + RTKIT, []),
    ('dcp-display', 'drivers/gpu/drm/apple/tests/display.kunitconfig', False, ['drivers/gpu/drm/apple/'], []),
    ('appletbdrm', 'drivers/gpu/drm/tiny/appletbdrm.kunitconfig', False, ['drivers/gpu/drm/tiny/appletbdrm*'], []),
    ('drm-shmem', 'drivers/gpu/drm/tests/.kunitconfig', False,
     ['drivers/gpu/drm/drm_gem_shmem_helper.c', 'drivers/gpu/drm/tests/drm_gem_shmem_test.c',
      'drivers/gpu/drm/tests/.kunitconfig'],
     ['--build_dir=.kunit-16k', '--kconfig_add=CONFIG_ARM64_16K_PAGES=y',
      '--qemu_args=-m 512', 'drm_gem_shmem*']),
    ('macsmc', 'drivers/mfd/macsmc.kunitconfig', False,
     ['drivers/mfd/macsmc*', 'drivers/power/supply/macsmc*', 'include/linux/mfd/macsmc*'] + RTKIT, []),
    ('apple-spmi-nvmem', 'drivers/nvmem/apple-spmi-nvmem.kunitconfig', False, ['drivers/nvmem/apple-spmi*'], []),
    ('trusted-keys', 'security/keys/trusted-keys/tests/.kunitconfig', False,
     ['security/keys/trusted-keys/', 'include/keys/trusted*'], []),
    ('spi-hid-apple', 'drivers/hid/spi-hid/.kunitconfig', False, ['drivers/hid/spi-hid/'], []),
    ('hid-magicmouse', 'drivers/hid/hid-magicmouse.kunitconfig', False,
     ['drivers/hid/hid-magicmouse*', 'drivers/hid/hid-apple-mtp-haptic*'],
     ['hid-magicmouse*']),
    ('dockchannel-hid', 'drivers/hid/dockchannel-hid/dockchannel-hid.kunitconfig', False,
     ['drivers/hid/dockchannel-hid/', 'drivers/soc/apple/dockchannel*'], []),
    ('hid-apple-mtp-kiwi', 'drivers/hid/hid-apple-mtp-kiwi.kunitconfig', False,
     ['drivers/hid/hid-apple-mtp-kiwi*'], []),
    ('hid-appletb-kbd', 'drivers/hid/hid-appletb-kbd.kunitconfig', False, ['drivers/hid/hid-appletb-kbd*'], []),
    ('apple-z2', 'drivers/input/touchscreen/apple_z2.kunitconfig', False, ['drivers/input/touchscreen/apple_z2*'], []),
    ('macsmc-input', 'drivers/input/misc/macsmc-input.kunitconfig', False,
     ['drivers/input/misc/macsmc-input*', 'drivers/soc/apple/touchid_busy*', 'include/linux/apple-touchid.h'], []),
    ('ane-transport', 'drivers/accel/ane/transport.kunitconfig', False, ['drivers/accel/ane/'], []),
    ('io-pgtable-dart', 'drivers/iommu/io-pgtable-dart.kunitconfig', False, ['drivers/iommu/io-pgtable-dart*'], []),
    ('apple-soc-cpufreq', 'drivers/cpufreq/apple-soc-cpufreq.kunitconfig', False,
     ['drivers/cpufreq/apple-soc-cpufreq*'], ['--qemu_args=-smp 2']),
    ('apple-soc-edac', 'drivers/edac/apple_soc_edac.kunitconfig', False, ['drivers/edac/apple_soc_edac*'], []),
    ('gpio-macsmc', 'drivers/gpio/gpio-macsmc.kunitconfig', False,
     ['drivers/gpio/gpio-macsmc*', 'drivers/mfd/macsmc*'], []),
    ('macsmc-reboot', 'drivers/power/reset/macsmc-reboot.kunitconfig', False,
     ['drivers/power/reset/macsmc-reboot*', 'drivers/mfd/macsmc*'], []),
    ('rtc-macsmc', 'drivers/rtc/rtc-macsmc.kunitconfig', False, ['drivers/rtc/rtc-macsmc*', 'drivers/mfd/macsmc*'], []),
    ('rtc-apple-pmu', 'drivers/rtc/rtc-apple-pmu.kunitconfig', False, ['drivers/rtc/rtc-apple-pmu*'], []),
    ('macsmc-hwmon', 'drivers/hwmon/macsmc-hwmon.kunitconfig', False,
     ['drivers/hwmon/macsmc-hwmon*', 'drivers/mfd/macsmc*'], []),
    ('apple-aon-ptd', 'drivers/hwmon/apple-aon-ptd.kunitconfig', False, ['drivers/hwmon/apple-aon-ptd*'], []),
    ('hci-bcm4377', 'drivers/bluetooth/hci_bcm4377.kunitconfig', False, ['drivers/bluetooth/hci_bcm4377*'], []),
    ('bt-hci-sync', 'net/bluetooth/.kunitconfig', False,
     ['net/bluetooth/hci_sync*', 'net/bluetooth/.kunitconfig'], []),
    ('apple-pmgr-clks', 'drivers/clk/apple/apple-pmgr-clks.kunitconfig', False, ['drivers/clk/apple/'], []),
    ('apple-aes', 'drivers/crypto/apple-aes.kunitconfig', False, ['drivers/crypto/apple-aes*'], []),
    ('apple-admac', 'drivers/dma/apple-admac.kunitconfig', False, ['drivers/dma/apple-admac*'], []),
    ('apple-piodma', 'drivers/dma/apple-piodma.kunitconfig', False,
     ['drivers/dma/apple-piodma*', 'include/linux/soc/apple/pci-apple-piodma.h'], []),
    ('i2c-dp855', 'drivers/i2c/busses/i2c-dp855.kunitconfig', False, ['drivers/i2c/busses/i2c-dp855*'], []),
    ('i2c-pasemi', 'drivers/i2c/busses/i2c-pasemi.kunitconfig', False, ['drivers/i2c/busses/i2c-pasemi*'], []),
    ('apple-aic', 'drivers/irqchip/irq-apple-aic.kunitconfig', False,
     ['drivers/irqchip/irq-apple-aic*', 'include/linux/irqchip/irq-apple-aic.h'], []),
    ('apple-dpxbar', 'drivers/mux/apple-display-crossbar.kunitconfig', False,
     ['drivers/mux/apple-display-crossbar*'], []),
    ('avd-pm', MEDIA + 'avd/avd-pm.kunitconfig', False, [MEDIA + 'avd/'], []),
    ('centauri-t6050', 'drivers/net/wireless/apple/centauri/t6050/.kunitconfig', False,
     ['drivers/net/wireless/apple/centauri/'], []),
    ('brcmfmac', 'drivers/net/wireless/broadcom/brcm80211/brcmfmac/tests/.kunitconfig', False,
     ['drivers/net/wireless/broadcom/brcm80211/brcmfmac/'], []),
    ('mt7932-s2idle', 'drivers/net/wireless/mediatek/mt7932/s2idle.kunitconfig', False,
     ['drivers/net/wireless/mediatek/mt7932-s2idle*', 'drivers/net/wireless/mediatek/mt7932/s2idle*'], []),
    ('apple-stockholm', 'drivers/nfc/.kunitconfig', False,
     ['drivers/nfc/apple-stockholm*', 'drivers/nfc/.kunitconfig'], []),
    ('nvme-apple', 'drivers/nvme/host/apple.kunitconfig', False, ['drivers/nvme/host/apple*'], []),
    ('apple-efuses', 'drivers/nvmem/apple-efuses.kunitconfig', False, ['drivers/nvmem/apple-efuses*'], []),
    ('apple-m1-cpu-pmu', 'drivers/perf/apple_m1_cpu_pmu.kunitconfig', False, ['drivers/perf/apple_m1_cpu_pmu*'], []),
    ('apple-mcc-pmu', 'drivers/perf/apple_mcc_pmu.kunitconfig', False, ['drivers/perf/apple_mcc_pmu*'], []),
    ('apple-atc', 'drivers/phy/apple/.kunitconfig.apple-atc', False, ['drivers/phy/apple/'], []),
    ('apple-phy', 'drivers/phy/apple/.kunitconfig.apple-phy', False,
     ['drivers/phy/apple/dptx*', 'drivers/phy/apple/t6040*', 'drivers/phy/apple/atc-t6050-dp*',
      'drivers/phy/apple/.kunitconfig.apple-phy'], []),
    ('apple-pmp', 'drivers/pmdomain/apple/.kunitconfig.apple-pmp', False,
     ['drivers/pmdomain/apple/pmp*', 'drivers/pmdomain/apple/.kunitconfig.apple-pmp'], []),
    ('apple-pmp-start', 'drivers/pmdomain/apple/.kunitconfig.apple-pmp-start', False,
     ['drivers/pmdomain/apple/pmp*', 'drivers/pmdomain/apple/.kunitconfig.apple-pmp-start'], []),
    ('apple-pmp-misc', 'drivers/pmdomain/apple/.kunitconfig.apple-pmp-misc', False,
     ['drivers/pmdomain/apple/pmp*', 'drivers/pmdomain/apple/pmc*',
      'drivers/pmdomain/apple/.kunitconfig.apple-pmp-misc'], []),
    ('pinctrl-apple-gpio', 'drivers/pinctrl/pinctrl-apple-gpio.kunitconfig', False,
     ['drivers/pinctrl/pinctrl-apple-*'], []),
    ('pwm-apple', 'drivers/pwm/pwm-apple.kunitconfig', False, ['drivers/pwm/pwm-apple*'], []),
    ('reset-apple-cio', 'drivers/reset/reset-apple-cio.kunitconfig', False, ['drivers/reset/reset-apple-cio*'], []),
    ('adt-sysfs', 'drivers/soc/apple/adt-sysfs.kunitconfig', False, ['drivers/soc/apple/adt-sysfs*'], []),
    ('apple-pmgr-misc', 'drivers/soc/apple/apple-pmgr-misc.kunitconfig', False, ['drivers/soc/apple/apple-pmgr-*'], []),
    ('aura-hibernate', 'drivers/soc/apple/aura-hibernate.kunitconfig', False,
     ['drivers/soc/apple/aura-hibernate*', 'include/linux/soc/apple/aura-hibernate.h'], []),
    ('aurora-boot-security', 'drivers/soc/apple/aurora-boot-security.kunitconfig', False,
     ['drivers/soc/apple/aurora-boot-security*'], []),
    ('dbgview', 'drivers/soc/apple/dbgview.kunitconfig', False, ['drivers/soc/apple/dbgview*'], []),
    ('dockchannel', 'drivers/soc/apple/dockchannel.kunitconfig', False, ['drivers/soc/apple/dockchannel*'],
     ['--qemu_args=-smp 2']),
    ('regview', 'drivers/soc/apple/regview.kunitconfig', False, ['drivers/soc/apple/regview*'], []),
    ('rtkit-helper', 'drivers/soc/apple/rtkit-helper.kunitconfig', False, RTKIT, []),
    ('rtkit', 'drivers/soc/apple/rtkit.kunitconfig', False, RTKIT, []),
    ('sart', 'drivers/soc/apple/sart.kunitconfig', False, ['drivers/soc/apple/sart*'], []),
    ('apple-sleep', 'drivers/soc/apple/sleep.kunitconfig', False,
     ['drivers/soc/apple/sleep*', 'drivers/soc/apple/t6041-sleep*'], []),
    ('t8132-platform', 'drivers/soc/apple/t8132-platform.kunitconfig', False, ['drivers/soc/apple/t8132-platform*'], []),
    ('t6050-aop', 'drivers/soc/apple/t6050-aop.kunitconfig', False, ['drivers/soc/apple/t6050-aop*'], []),
    ('tunable', 'drivers/soc/apple/tunable.kunitconfig', False, ['drivers/soc/apple/tunable*'], []),
    ('spi-apple', 'drivers/spi/spi-apple.kunitconfig', False,
     ['drivers/spi/spi-apple.c', 'drivers/spi/spi-apple-test.c', 'drivers/spi/spi-apple.kunitconfig'], []),
    ('spmi-apple', 'drivers/spmi/spmi-apple-controller.kunitconfig', False,
     ['drivers/spmi/spmi-apple*', 'include/linux/soc/apple/spmi-fifo.h'], ['--qemu_args=-smp 2']),
    ('apple-pmp-policy', 'drivers/thermal/apple-pmp-policy.kunitconfig', False,
     ['drivers/thermal/apple-pmp*', 'include/linux/soc/apple/pmp-cooling.h',
      'include/linux/soc/apple/pmp-power-policy.h'], []),
    ('dwc3-apple', 'drivers/usb/dwc3/dwc3-apple.kunitconfig', False,
     ['drivers/usb/dwc3/dwc3-apple*', 'drivers/usb/dwc3/dwc3-host-test.c', 'drivers/usb/dwc3/host.c'], []),
    ('tipd', 'drivers/usb/typec/tipd/tipd.kunitconfig', False, ['drivers/usb/typec/tipd/'], []),
    ('apple-dpin', 'drivers/thunderbolt/.kunitconfig.apple-dpin', False, ['drivers/thunderbolt/'], []),
    ('apple-dockchannel-uart', 'drivers/tty/serial/apple_dockchannel_uart.kunitconfig', False,
     ['drivers/tty/serial/apple_dockchannel_uart*'], []),
    ('apple-dwi-bl', 'drivers/video/backlight/apple_dwi_bl.kunitconfig', False,
     ['drivers/video/backlight/apple_dwi_bl*'], []),
    ('apple-wdt', 'drivers/watchdog/apple_wdt.kunitconfig', False, ['drivers/watchdog/apple_wdt*'], []),
    ('pmgr-pwrstate', 'drivers/pmdomain/apple/.kunitconfig.pmgr-pwrstate', False, ['drivers/pmdomain/apple/'], []),
    ('macaudio', 'sound/soc/apple/macaudio.kunitconfig', False,
     ['sound/soc/apple/', 'sound/soc/codecs/tas2764*', 'sound/soc/codecs/tas2770*',
      'drivers/clk/clk-apple-nco*', 'sound/core/control.c', 'sound/soc/soc-card-test.c'],
     ['--timeout=180']),
    ('cs42l42', 'sound/soc/codecs/cs42l42.kunitconfig', False,
     ['sound/soc/codecs/cs42l42*', 'include/sound/cs42l42.h'], []),
    ('cs42l84', 'sound/soc/codecs/cs42l84.kunitconfig', False, ['sound/soc/codecs/cs42l84*'], []),
    ('avd', MEDIA + 'avd/tests/.kunitconfig', False, [MEDIA + 'avd/'], []),
    ('ave', MEDIA + 'ave/.kunitconfig', False, [MEDIA + 'ave/'], []),
    ('apple-dart', 'drivers/iommu/apple-dart.kunitconfig', False,
     ['drivers/iommu/apple-dart*', 'include/linux/soc/apple/dcp-v27-sleep.h'], ['apple-dart*']),
    ('jpeg', MEDIA + 'jpeg/.kunitconfig', False, [MEDIA + 'jpeg/', 'drivers/iommu/apple-dart*'], []),
    ('prores', MEDIA + 'prores/.kunitconfig', False, [MEDIA + 'prores/'], []),
    ('scaler', MEDIA + 'scaler/.kunitconfig', False, [MEDIA + 'scaler/'], []),
    ('isp', MEDIA + 'isp/.kunitconfig', False, [MEDIA + 'isp/'], []),
    ('apple-sio', 'drivers/dma/apple-sio.kunitconfig', False, ['drivers/dma/apple-sio*'], []),
    ('spi-apple-qspi', 'drivers/spi/spi-apple-qspi.kunitconfig', False, ['drivers/spi/spi-apple-qspi*'], []),
    ('centauri', 'drivers/net/wireless/apple/centauri/centauri.kunitconfig', False,
     ['drivers/net/wireless/apple/centauri/'], ['*centauri*']),
    ('mt7932', 'drivers/net/wireless/mediatek/mt7932/mt7932.kunitconfig', False,
     ['drivers/net/wireless/mediatek/mt7932/', 'drivers/pci/controller/pcie-apple*', 'include/linux/mt7932.h',
      'include/linux/soc/apple/pci-apple-piodma.h', 'net/wireless/', 'include/net/cfg80211.h'],
     ['--kernel_args=panic_on_warn=1']),
    ('mt7932-awdl', 'drivers/net/wireless/mediatek/mt7932/awdl-kunit.config', False,
     ['drivers/net/wireless/mediatek/mt7932/'], []),
    ('mt7932-bt-pcie', 'drivers/bluetooth/mt7932_bt_pcie.kunitconfig', False,
     ['drivers/bluetooth/mt7932_bt_pcie*', 'include/linux/mt7932.h'], []),
    ('asahi', 'drivers/gpu/drm/asahi/.kunitconfig', True, ['drivers/gpu/drm/asahi/', 'include/uapi/drm/asahi_drm.h', 'rust/'], []),
    ('aurora', 'drivers/gpu/drm/aurora/.kunitconfig', True, ['drivers/gpu/drm/aurora/', 'include/uapi/drm/aurora_drm.h', 'rust/'], ['aurora_*']),
    ('sep', 'drivers/soc/apple/sep.kunitconfig', True,
     ['drivers/soc/apple/*.rs', 'drivers/soc/apple/*_shim*', 'drivers/soc/apple/sep*', 'include/linux/apple-sep*',
      'include/uapi/linux/apple-sep.h', 'rust/'], ['apple[_-]sep*']),
    ('aop', 'drivers/soc/apple/aop.kunitconfig', True,
     ['drivers/soc/apple/aop*', 'drivers/iio/common/aop_sensors/', 'rust/'], ['*aop*']),
    ('aop-capture-gate', 'sound/soc/apple/aop_audio.kunitconfig', True,
     ['sound/soc/apple/aop_*', 'sound/soc/apple/t8152_aop_audio.rs', 'sound/soc/apple/*capture-indicator*',
      'include/linux/soc/apple/display.h', 'rust/'], ['*aop*']),
    ('core', 'tools/testing/kunit/configs/apple_core.config', False,
     ['tools/testing/kunit/configs/apple_core.config', 'arch/arm64/kernel/cpuinfo*', 'arch/arm64/kernel/process.c',
      'arch/arm64/kernel/tpidrro*', 'kernel/dma/', 'kernel/power/', 'kernel/kexec*', 'drivers/bus/simple-pm-bus.c',
      'drivers/pci/pci-sysfs*', 'drivers/thermal/thermal_*', 'drivers/thermal/gov_power_allocator*',
      'drivers/thermal/.kunitconfig.power_allocator', 'drivers/usb/core/',
      'drivers/usb/host/xhci*', 'drivers/usb/typec/mux.*', 'drivers/usb/typec/*mux-test*',
      'drivers/md/dm-inlinecrypt*', 'drivers/mmc/host/sdhci-pci-gli*', 'drivers/mmc/host/sdhci-uhs2*',
      'include/linux/suspend.h'], []),
    ('arm64-user4k', 'tools/testing/kunit/configs/arm64_user4k_mm_kasan.config', False,
     ['tools/testing/kunit/configs/arm64_user4k_mm_kasan.config', 'arch/arm64/mm/user4k*', 'mm/user-subpage*',
      'drivers/vfio/vfio_iommu_type1*'], []),
    # The suite writes the live wakeup state, so Kconfig allows it on UML only. It gets a build dir of its own.
    ('pm-wakeup', 'drivers/base/power/wakeup.kunitconfig', False,
     ['drivers/base/power/wakeup*', 'kernel/power/suspend.c', 'include/linux/suspend.h'],
     ['--arch=um', '--build_dir=.kunit-um']),
]
SMOKE = ['dcp-topology', 'asahi']
# Suites of generic files, which include almost any header.
GENERIC = ['core', 'arm64-user4k', 'pm-wakeup']
# Code every KUnit kernel builds: the smoke set covers it.
SHARED = ['include/', 'rust/', 'arch/arm64/', 'tools/testing/kunit/', 'scripts/', 'kernel/', 'mm/', 'lib/',
          'init/', 'drivers/base/', 'drivers/of/', '*/Kconfig*', 'Kconfig*', '*/Makefile', 'Makefile']
# Shared, but checked by other workflows and never built into these kernels.
IGNORE = ['arch/arm64/boot/dts/', 'scripts/dtc/', 'scripts/ci/', 'include/dt-bindings/', 'Documentation/']
SELF = ['.github/workflows/apple-build-kunit.yml', 'scripts/ci/apple-kunit.py',
        'scripts/ci/apple-apt-update.sh']
BY_NAME = {s[0]: s for s in SUITES}


def match(path, pats):
    return any(path.startswith(p) if p.endswith('/') else fnmatch.fnmatchcase(path, p) for p in pats)


@functools.cache
def mentioned_headers():
    """Suite -> every header name its own sources mention, read once per run."""
    tree = subprocess.run(['git', 'ls-files', '-z', '*.[ch]', '*.rs'], check=True, capture_output=True,
                          text=True, errors='surrogateescape').stdout.split('\0')
    suites = {s[0]: [p for p in s[3] if not p.startswith(('include/', 'rust/'))] for s in SUITES}
    # The workflow checks out no sources: add those of the suites, in one fetch.
    sparse = subprocess.run(['git', 'config', '--type=bool', 'core.sparseCheckout'], capture_output=True, text=True)
    if sparse.stdout.strip() == 'true':
        dirs = {p.rpartition('/')[0] for own in suites.values() for p in own}
        subprocess.run(['git', 'sparse-checkout', 'add', *sorted(dirs)], check=True, stdout=sys.stderr)
    names = {s: set() for s in suites}
    # Shared source directories feed several suites. Read and scan each
    # matching source once, then give its header names to every owner.
    for f in tree:
        owners = [s for s, own in suites.items() if f and match(f, own)]
        if not owners:
            continue
        with open(f, errors='replace') as fh:
            found = re.findall(r'[\w./+-]+\.h', fh.read())
        for s in owners:
            names[s].update(found)
    return {s: '\n'.join(sorted(found)) for s, found in names.items()}


def includers(header):
    """Suites whose own sources #include this header, without the GENERIC ones."""
    name = header.split('/', 1)[1]
    name = name.split('/', 1)[1] if name.startswith('uapi/') else name
    return [s for s, text in mentioned_headers().items() if name in text and s not in GENERIC]


def plan(files, full=False):
    """-> (suite names in table order, reason per file)."""
    picked, why = set(), {}
    for f in files:
        if match(f, SELF):
            full = True
        hit = [s[0] for s in SUITES if match(f, s[3])]
        if not hit and f.startswith(MEDIA):
            hit = [s[0] for s in SUITES if s[1].startswith(MEDIA)]
        if not hit and f.startswith('include/') and f.endswith('.h') and not match(f, IGNORE):
            hit = includers(f)
            hit = hit if 0 < len(hit) <= 4 else SMOKE
        if not hit and match(f, SHARED) and not match(f, IGNORE):
            hit = SMOKE
        why[f] = hit
        picked.update(hit)
    if full:
        picked = set(BY_NAME)
    return [s[0] for s in SUITES if s[0] in picked], why


def workflow_pr_paths_re(path=SELF[0]):
    """Compile apple-build-kunit.yml pull_request.paths globs into a full-match regex."""
    with open(path) as fh:
        block = fh.read().split('  pull_request:', 1)[1].split('  push:', 1)[0]
    globs = re.findall(r"^      - '([^']+)'$", block, re.M)
    return re.compile('|'.join('.*'.join(re.escape(part).replace(r'\*', '[^/]*') for part in g.split('**'))
                               for g in globs))


def untriggered():
    """Files and configs of a suite that the workflow's pull_request paths miss."""
    paths = workflow_pr_paths_re()
    tree = subprocess.run(['git', 'ls-files'], check=True, capture_output=True, text=True).stdout.split('\n')
    configs = {s[1] for s in SUITES}
    pats = [p for s in SUITES for p in s[3]]
    return [f for f in tree if f and not paths.fullmatch(f)
            and (f in configs or match(f, pats) and not match(f, IGNORE))]


def matrix(names, full):
    """--full: one job per suite. Otherwise up to four suites per job, run in order in one build dir."""
    groups = [[n] for n in names] if full else [names[i:i + 4] for i in range(0, len(names), 4)]
    return {'include': [{'suite': ' '.join(g), 'rust': any(BY_NAME[n][2] for n in g)} for g in groups]}


def print_kernel_log(path, head=2000, tail=1000):
    """kunit.py shows only the results it can parse. Print what the kernel wrote."""
    if not os.path.exists(path):
        print(f'{path}: no such file, the kernel was not started')
        return
    with open(path, errors='replace') as fh:
        lines = fh.read().splitlines()
    if not lines:
        print(f'{path}: empty, the kernel printed nothing')
        return
    print(f'::group::{path}: {len(lines)} lines')
    cut = len(lines) - head - tail
    if cut > 0:
        lines[head:-tail] = [f'[{cut} lines left out]']
    # The prefix keeps the runner from reading a line as a workflow command.
    print('\n'.join(f'| {line}' for line in lines))
    print('::endgroup::', flush=True)


def check_results(path):
    """kunit.py exits with 0 on parser errors and when every test is skipped. -> what is wrong, or ''."""
    if not os.path.exists(path):
        return 'kunit.py exited with 0 but wrote no results'
    try:
        with open(path) as fh:
            data = json.load(fh)
    except (OSError, ValueError) as exc:
        return f'kunit.py exited with 0 but wrote unreadable results: {exc}'
    misc = data.get('misc') if isinstance(data, dict) else None
    if not isinstance(misc, dict):
        return 'kunit.py exited with 0 but results JSON is missing misc counts'
    counts = {k: misc.get(k, 0) for k in ('tests', 'passed', 'failed', 'crashed', 'skipped', 'errors')}
    if any(type(v) is not int or v < 0 for v in counts.values()):
        return f'kunit.py exited with 0 but wrote invalid misc counts: {misc}'
    errors, failed, crashed = counts['errors'], counts['failed'], counts['crashed']
    tests, passed, skipped = counts['tests'], counts['passed'], counts['skipped']
    if errors:
        return f'kunit.py exited with 0 but counted errors: {errors}. Look for [ERROR] in its output'
    if failed or crashed:
        return f'kunit.py exited with 0 but reported failed={failed}, crashed={crashed}'
    if not tests:
        return 'kunit.py exited with 0 but ran 0 tests'
    if not passed:
        if skipped:
            return f'kunit.py exited with 0 but all {skipped} test(s) were skipped (0 passed)'
        return f'kunit.py exited with 0 but passed 0 of {tests} test(s)'
    return ''


def run(names, build_dir, jobs):
    failed, rows = [], []
    for n in names:
        _, kunitconfig, _, _, extra = BY_NAME[n]
        opts = [a for a in extra if a.startswith('--')]
        timeout = [] if any(a.startswith('--timeout') for a in opts) else ['--timeout=900']
        out = ([build_dir] + [a.partition('=')[2] for a in opts if a.startswith('--build_dir=')])[-1]
        log, results = f'{out}/test.log', f'{out}/results.json'
        cmd = ['./tools/testing/kunit/kunit.py', 'run', '--arch=arm64', '--make_options', 'LLVM=1',
               f'--build_dir={build_dir}', f'--kunitconfig={kunitconfig}', f'--jobs={jobs}', f'--json={results}',
               # The hardware memset of Ubuntu 24.04's QEMU 8.2.2 can write past its end (QEMU bab209af).
               '--kernel_args=arm64.nomops',
               *timeout, *opts, *[a for a in extra if not a.startswith('--')]]
        print(f'::group::KUnit {n}: {" ".join(cmd)}', flush=True)
        # Remove the files of the suite before.
        for path in log, results:
            if os.path.exists(path):
                os.remove(path)
        # UML maps its memory file executable. It would put it in /dev/shm, which is noexec on our runners.
        env = {**os.environ, 'TMPDIR': '/tmp'} if '--arch=um' in opts else None
        t = time.monotonic()
        rc = subprocess.run(cmd, env=env).returncode
        why = f'kunit.py exited with {rc}' if rc else check_results(results)
        rows.append(f'| {n} | {"FAIL" if why else "pass"} | {time.monotonic() - t:.0f} s |')
        print('::endgroup::', flush=True)
        if why:
            print(f'::error::KUnit {n} ({kunitconfig}) failed: {why}')
            print_kernel_log(log)
            failed.append(n)
    summary = '\n'.join(['| suite | result | time |', '| --- | --- | --- |', *rows])
    print(summary)
    if os.environ.get('GITHUB_STEP_SUMMARY'):
        with open(os.environ['GITHUB_STEP_SUMMARY'], 'a') as fh:
            fh.write(summary + '\n')
    return 1 if failed else 0


def main(argv):
    if argv[:1] == ['run'] and len(argv) > 1:
        names = [n for a in argv[1:] for n in a.split()]
        bad = [n for n in names if n not in BY_NAME]
        if bad:
            sys.exit(f'unknown suite(s): {" ".join(bad)}')
        return run(names, os.environ.get('KUNIT_BUILD_DIR', '.kunit'), os.environ.get('KUNIT_JOBS', os.cpu_count()))
    if argv[:1] != ['plan']:
        sys.exit(__doc__)
    full = '--full' in argv
    if '--suites' in argv:
        names = argv[argv.index('--suites') + 1].split()
        if not names or any(n not in BY_NAME for n in names):
            sys.exit(f'--suites takes names from: {" ".join(BY_NAME)}')
        print(json.dumps(matrix([n for n in BY_NAME if n in names], full), separators=(',', ':')))
        return 0
    if '--files' in argv:
        files = []
        with open(argv[argv.index('--files') + 1], errors='surrogateescape', newline='\n') as fh:
            for line in fh:
                path = line.removesuffix('\r\n') if line.endswith('\r\n') else line.removesuffix('\n')
                if path:
                    files.append(path)
    elif full:
        files = []
    else:
        changed = subprocess.run(['git', 'diff', '--name-only', '-z', '--no-renames', 'HEAD^1', 'HEAD'],
                                 check=True, capture_output=True)
        # Do not translate CR or CRLF inside a Git path.
        files = [os.fsdecode(f) for f in changed.stdout.split(b'\0') if f]
    if any(match(f, SELF) for f in files):
        missed = untriggered()
        if missed:
            sys.exit(f'{SELF[0]}: add these files to the pull_request paths:\n' + '\n'.join(missed))
    names, why = plan(files, full)
    for f, hit in why.items():
        print(f'{f}: {" ".join(hit) or "-"}', file=sys.stderr)
    print(json.dumps(matrix(names, full), separators=(',', ':')))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
