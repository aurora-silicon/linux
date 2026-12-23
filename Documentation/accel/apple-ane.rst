.. SPDX-License-Identifier: GPL-2.0-only

==========================
Apple Neural Engine driver
==========================

``drivers/accel/ane`` drives the Neural Engine (ANE) of Macs with an M series
or A18 Pro chip. The engine is a DRM accel node, normally
``/dev/accel/accel0``. The driver loads and runs programs that are already
compiled for the engine. It does not compile models, and no compiled program
comes with the kernel. The interface is in ``include/uapi/drm/ane_accel.h``.

``CONFIG_DRM_ACCEL_ANE`` builds two modules, ``ane`` and ``ane_t6021``. Which
one drives an engine, and how, depends on the chip:

========  ===============================  =============  ===  ================
Path      Chips                            Module         ABI  Engine firmware
========  ===============================  =============  ===  ================
H13       M1: T8103, T6000, T6001, T6002   ``ane``        1    not used
H14       M2: T8112, T6020, T6021, T6022   ``ane_t6021``  2    macOS 13.5 files
preload   M2: T8112;                       ``ane_t6021``  3    left by iBoot
          M3: T8122, T6030, T6031, T6034;
          M4: T8132, T6040, T6041
staged    A18 Pro: T8140;                  ``ane_t6021``  3    left by iBoot
          M5: T8142, T6050; M6: T8152
========  ===============================  =============  ===  ================

The preload path starts the firmware at boot. The staged path starts it with the
first request, in the steps that ``firmware_stage`` in sysfs shows.

A T8112 takes the preload path if the boot loader handed over a firmware with
the sizes and device addresses that the driver knows, and the H14 path
otherwise. If the content of that firmware is unknown, the engine stays off.

The board files of these chips enable one engine each, with two exceptions: it
is disabled on the M3 Ultra (T6032) and on the M6 iMac (J833ct). The other
engines of the M1 Max, M1 Ultra and M2 Ultra are disabled, and the second one
of the M5 Ultra has no node. An enabled node does not say that the engine was
tested on that board.


Firmware and boot loader
========================

H13
  The driver writes to the engine's task manager itself. It needs nothing from
  the boot loader.

H14
  The driver loads ``apple/ane/t602x_ane0_fw_selene_rc4x.macho`` (T602x) or
  ``apple/ane/h14_ane_fw_bia_j4xx.macho`` (T8112) with ``request_firmware()``
  and accepts only the files of macOS 13.5, by their SHA-256. If the file is
  missing, the driver logs one line and leaves the engine off.

Preload and staged
  iBoot leaves the engine firmware in memory, and the boot loader has to tell
  the kernel where it is. The Aura boot loader does this in its
  ``src/kboot.c``. The driver needs:

  * Two children of ``/reserved-memory`` that cover the TEXT and DATA segments
    of this boot. Each one is enabled and ``no-map``, not ``reusable``, and
    outside System RAM. Some board files have disabled placeholders, which the
    loader fills in.
  * In the ANE node, ``memory-region`` with these two regions,
    ``memory-region-names = "firmware-text", "firmware-data"`` and
    ``apple,firmware-iovas`` with the two device addresses.
  * ``apple,firmware-preloaded`` in the ANE node. The device trees have it,
    except on T8112, where the loader adds it.
  * On T8112, T6030, T6031, T6034 and all staged chips,
    ``/chosen/apple,ane-cold-boot = "raw-no-xnu-ane-untouched-v1"``. The loader
    may write this only if nothing has used the engine since the reset. So macOS
    has not run, and Linux is not the guest of a hypervisor.
  * On T8112, a device tree with ``t8112-ane-fw27.dtsi``, which makes the engine
    ``dma-coherent``.

  The rest of the ANE node does not come from the loader: the registers, the
  DARTs and ``apple,dapf-ranges`` are in the device trees.

  The driver compares the firmware with the digests of the builds it knows and
  refuses every other build. When this was written, it knew builds of these
  macOS releases:

  =================================  ===========================
  Chip                               macOS
  =================================  ===========================
  T8112, T8122, T6030, T6031, T6034  27.2
  T6040, T6041                       26.5.2, 26.6.2, 27.0, 27.2
  T8132, T8140                       26.6.2, 27.2
  T6050                              27.0, 27.2, 27.3 (26C5035r)
  T8142, T8152                       27.0, 27.2
  =================================  ===========================

  The exact builds are in ``ane_fw_platform.c`` and ``ane_h16_boot_data.h``.
  iBoot changes some bytes of the firmware when it loads it. For some builds the
  driver knows only the result on one Mac, so it can refuse a release from this
  table on another one. If the layout fits but the digest is unknown, the
  kernel log shows the digest.

See Documentation/devicetree/bindings/npu/apple,ane.yaml for the ANE node.


When there is no accel node
===========================

The kernel log usually says why:

* ``firmware ... is not installed, so the ANE stays off``: the H14 file is
  missing.
* ``H16 firmware preload not handed off by the bootloader``, ``H16 requires
  bootloader-reserved no-map TEXT/DATA preload ranges`` or ``ANE: cold-boot
  ownership evidence missing``: the hand-off for the preload path is missing or
  incomplete.
* ``H16 preload matches none of ... firmware profiles``: unknown build on the
  preload path.
* ``H17 ANE: no loader hand-off (...)``: a part of the hand-off for the staged
  path is missing or unknown. The brackets name it.
* ``H17 ANE: engine not cold (...)``: the engine has power already, as after a
  kexec, or this is a kdump kernel.
* No message from the driver: the ANE node is disabled. Some board files do
  that. Aura does it too, except on T8112, if it cannot hand the firmware over,
  and prints ``FDT: ANE disabled:`` with the reason before it starts the kernel.

``ane_t6021`` stays loaded in all these cases, because the camera driver uses
its symbols.


Interface
=========

``DRM_IOCTL_VERSION`` returns the name ``ane`` and the ABI version as the major
number. ``DRM_IOCTL_ANE_GET_CAPS`` returns the ABI version and the engine
generation: 13 for M1, 14 for M2, 15 for M3, 16 for M4, 17 for A18 Pro and M5,
18 for M6.

ABI 1
  ``BO_INIT``, ``BO_FREE`` and ``SUBMIT``. ``SUBMIT`` runs one chain of task
  descriptors and returns when it is done. Only one runs at a time.

ABI 2
  ``BO_INIT``, ``BO_FREE``, ``PROG_LOAD``, ``PROC_CREATE`` and ``EXEC``.
  ``PROG_LOAD`` copies the sections of the program. Files that load identical
  sections share one program. The firmware holds up to eight programs at a time,
  and the driver exchanges them as they are used, without a change of their IDs.
  ``EXEC`` returns when the program is done, or after ``timeout_ms`` but at most
  5 seconds.

ABI 3
  ``H16_LOAD`` takes an unmodified HWX file and four sections that userspace
  builds from it. An HWX is a program compiled for one engine generation, in a
  Mach-O container. ``h16-sections.py`` builds the sections, see Testing_.
  ``DRM_IOCTL_ANE_GET_CAPS`` returns how many surfaces, which are the inputs and
  outputs, a program may have.

  An open file holds one program until it is closed. Open the node again for the
  next one. Up to 160 programs can be loaded at a time. The M2 is an exception:
  the driver does not refuse a second program there, but it does not claim that
  several work. No chip needs an opt-in.

  ``H16_EXEC`` copies the inputs in and the outputs out, or runs in place on the
  mapped surfaces. ``H16_EXEC_SYNC`` and ``H16_EXEC_TIMELINE`` always run in
  place and take sync files or timeline syncobjs. ``H16_EXPORT_DMABUF`` and
  ``H16_SURFACE_CREATE`` share surfaces as dma-bufs. ``mmap()`` of a surface
  needs a kernel with 16 KiB pages.

A program that uses the driver has to know this about its data:

* ABI 1 and 2: the engine works directly in the buffers of the caller. An output
  can be partly written after an error.
* ABI 3: the driver does not clear the outputs before a request. Bytes that the
  engine does not write keep their value from the previous request of this file,
  and ``H16_EXEC`` copies them out with the rest. If a request fails,
  ``H16_EXEC`` copies nothing out.
* ABI 3: when the engine was off, the driver clears the scratch memory of the
  program and all surfaces that are neither mapped nor exported. The engine goes
  off after 2 seconds without a request, so do not keep state there.
* ABI 3: if ``H16_EXEC_SYNC`` or ``H16_EXEC_TIMELINE`` returns before the
  program ran, a later error is only in the fence.

These errors have a special meaning. "Wedged" is explained under `Recovery after
a hang`_.

===  ==============  ==========================================================
ABI  Error           Meaning
===  ==============  ==========================================================
1    ``-ETIMEDOUT``  The job did not end within 1 second
1    ``-EIO``        The job accessed an address that it has no buffer for
1    ``-ECANCELED``  ``SUBMIT`` while the engine is wedged
1    ``-ENODEV``     ``BO_INIT`` or ``BO_FREE`` while the engine is wedged
2    ``-ENOTTY``     ``SUBMIT``, which only ABI 1 has
2    ``-ETIMEDOUT``  The program did not end in time, or the engine is wedged
2    ``-EIO``        ``BO_INIT`` while the engine is wedged
2    ``-EHOSTDOWN``  The firmware did not stop or start around a system sleep
2    ``-EINVAL``     ``PROG_LOAD`` of a program with wrong flags in its tasks,
                     which could hang the firmware
2    ``-ENOENT``     This file has not loaded the program
2    ``-ESTALE``     The program is gone: load it again
2    ``-ENOSPC``     All buffers together exceed ``bo_total_max_mb`` (12 GiB),
                     or 250 programs are loaded
3    ``-ENOEXEC``    The HWX is not valid, is for another engine generation, or
                     needs ``DRM_ANE_H16_LOAD_SURFACES``
3    ``-EBUSY``      ``H16_LOAD`` on a file that already has a program
3    ``-E2BIG``      The program needs more than 512 MiB
3    ``-ENOSPC``     No room for another program in the firmware
3    ``-EAGAIN``     Try again. This can happen on every file, see below
3    ``-ETIMEDOUT``  The program did not end within 3 seconds, or the firmware
                     did not answer in that time
3    ``-EIO``        The program failed, or the engine is wedged
3    ``-ENODEV``     The program was lost in a restart: load it again
===  ==============  ==========================================================

In ABI 3, ``-EAGAIN`` is not limited to files with ``O_NONBLOCK``:

* ``mmap()`` never waits. On every file, it returns ``-EAGAIN`` if the engine is
  off, asleep or busy, and it starts an engine that is off.
* ``H16_EXEC_TIMELINE`` with a ``signal_syncobj`` returns it on every file if
  the wait point has no fence yet.
* ``H16_LOAD`` and ``H16_SURFACE_CREATE`` return it on every file if a system
  sleep begins at that moment.
* With ``O_NONBLOCK``, a request returns it instead of waiting for a fence or
  for an engine that is off, asleep or busy. It also starts an engine that is
  off. A synchronous request still waits until its own program is done.

ABI 2 and 3 return ``-ENOMEM`` for a large allocation that would leave less than
an eighth of the RAM free (at most 2 GiB).


Power and system sleep
======================

H13
  The engine goes off 1.5 seconds after its last use. The module parameter
  ``autosuspend_ms`` sets another time.

H14
  The firmware starts when the driver binds. The engine then stays on, except
  during a system sleep. After the sleep the firmware starts again in the
  background. Loaded programs stay usable.

Preload and staged
  The engine goes off 2 seconds after its last use. The next request starts the
  firmware again and loads the programs of all open files. The request waits for
  that and takes longer, except ``mmap()`` and requests with ``O_NONBLOCK``,
  which return ``-EAGAIN``. ``power/autosuspend_delay_ms`` of the device changes
  the time, and a negative value keeps the engine on.

  System sleep and hibernation switch the engine off in the same way. The
  driver refuses the sleep if the firmware is still starting or a request does
  not end. A camera stream that uses the engine stops for the sleep and starts
  again after it.

``ane_t6021`` cannot be unloaded once the accel node exists. If it is built in,
it also blocks kexec on the staged path.


Recovery after a hang
=====================

The engine is wedged if a request hangs or its result is unknown, and in ABI 3
also if the firmware reports that a program failed. In ABI 3, the other requests
that run at that moment fail too. The ``wedged`` file in sysfs is then 1. The
driver tries to recover by itself, and open files stay usable:

* H13 power-cycles the engine. If the next jobs hang too, the engine stays off
  until the next boot, and ``wedge_reason`` says why.
* H14 restarts the firmware. Open files keep their programs.
* The preload path power-cycles the engine and loads the programs again. If this
  fails, the next system sleep tries again.
* The staged path does the same, at most 5 times in 60 seconds and with growing
  pauses. After that it waits for the next system sleep.

On H13 and H14, a write to ``reset`` in sysfs starts another attempt. The module
parameter ``hung_stop=0`` of ``ane_t6021`` turns recovery off on the preload
path, and on H14 if the firmware's CPU does not stop.

If the firmware does not start after a boot, the engine stays out of use until
the next boot.


Files for diagnosis
===================

In ``/sys/class/accel/accel0/device/``:

==================  =======================  ================================
File                Paths                    Content
==================  =======================  ================================
``wedged``          all                      1 while requests are refused
``ane_stats``       all                      busy time and number of jobs
``reset``           H13, H14                 write to try a recovery
``wedge_reason``    H13                      why only a reboot helps
``firmware_stage``  staged                   how far the firmware has started
==================  =======================  ================================

H13 also has ``performance_level``, ``memory_vote`` and ``performance_error``.
The module parameter ``stats=0`` removes ``ane_stats`` on H13 and H14. See
Documentation/ABI/testing/sysfs-class-accel-ane and
Documentation/ABI/testing/sysfs-driver-ane-performance.

Do not write to ``firmware_stage`` while the accel node exists. It is never
needed, and before the first request it breaks the start of the firmware,
because the driver does not refuse it.

In debugfs:

* ``accel/<device>/ane_timeline`` lists the last jobs of H13 and H14, unless
  ``stats=0`` is set.
* ``accel/<device>/fw_memory`` shows what the H14 firmware has allocated and how
  many programs it holds.
* ``ane-h16/<device>/`` (preload) and ``ane-h17/<device>/`` (staged) have
  counters for interrupts and recoveries, and ``execute`` with the timing of the
  requests. ``ane-h16/<device>/stage`` shows how far the preload path has
  started.


Testing
=======

The KUnit tests need no Mac::

  ./tools/testing/kunit/kunit.py run --arch=arm64 --make_options LLVM=1 \
          --kunitconfig=drivers/accel/ane/transport.kunitconfig

``boot.kunitconfig`` and ``drv.kunitconfig`` in the same directory and
``tools/testing/selftests/drivers/ane/pm.kunitconfig`` cover the rest. CI runs
all four with ``scripts/ci/apple-kunit.py``.

On a Mac with ABI 3, the tools in ``tools/testing/selftests/drivers/ane`` run a
program of your own and compare its output::

  python3 h16-sections.py --hwx program.hwx --out-dir sections
  python3 ane-run.py --hwx program.hwx --sections sections \
          --case in.bin:expected.bin

``h16-sections.py`` knows the engine generations 14 to 17, and ``ane-run.py`` 15
to 17. Neither knows the M6. ``h16-load-admission.py`` checks what ``H16_LOAD``
refuses.

``recovery.py`` hangs an M1 engine on purpose and checks the recovery. Do not
run it while something else uses the engine. It needs two files and checks their
SHA-256. One is ``fixtures/h13-anec/add/program-0.anec`` of
https://github.com/joshuaswarren/omarchy-ane at v0.5.7. The other one is built
from a clean checkout of https://github.com/aurora-silicon/mil-hwx-compiler at
the commit that ``make-hang-fixture.py`` names::

  python3 make-hang-fixture.py /path/to/mil-hwx-compiler hang.anec --cxx clang++
  python3 recovery.py --check-fixtures program-0.anec hang.anec
  python3 recovery.py program-0.anec hang.anec

To test system sleep, keep a client with a loaded program open. Sleep a few
times with ``platform`` in ``/sys/power/pm_test``, then with ``none``. After
each time, run the program in the old client and in a new one, with other inputs
than before, and compare the whole output. The ``platform`` test does not
replace the real sleep. ``pm_test`` needs ``CONFIG_PM_DEBUG``, see
Documentation/power/basic-pm-debugging.rst.


Source files
============

==============================================  ===============================
File                                            Content
==============================================  ===============================
``ane_drv.c``, ``ane_tm.c``, ``ane_dart.c``     H13
``ane_perf.c``, ``ane_boost.c``                 H13 clocks and CPU floor
``ane_t6021_rtclient_main.c``                   choice of the path, and H14
``ane_t6021_fwload.c``, ``ane_t6021_boot.c``    H14 firmware file and start
``ane_fw_platform.c``                           chip data, hand-off checks
``ane_h16_backend.c``, ``ane_h16_boot.h``       preload path
``ane_fw_cold.c``                               staged path
``ane_fw_transport.h``                          messages to the firmware
``ane_h16_hwx.c``, ``ane_h16_program.c``        HWX checks, programs
``ane_h16_accel.c``                             ABI 3
==============================================  ===============================

The camera driver (ISP) also runs networks on the engine, through
``include/linux/soc/apple/ane.h``.
