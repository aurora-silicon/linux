.. SPDX-License-Identifier: GPL-2.0-only

Apple SPRR and writable code
============================

This experiment runs an arm64 Linux VHE host with Apple's permission
remapping enabled. It leaves the Linux mmap and mprotect ABI intact.
It does not implement a guarded execution environment or a security
boundary between a JIT and the rest of its process.

Build with CONFIG_ARM64_APPLE_SPRR on a 16 KiB kernel with strict kernel
permissions and CONFIG_USERFAULTFD off. Use a one-shot boot with a hardware
watchdog and a working fallback kernel. The option is off by default.
Check the kernel log for a verified SPRR configuration on every online
CPU. A boot without those messages does not demonstrate SPRR support.

Permission model
----------------

The VHE host programs separate user and privileged permission tables
before turning on translation. The host uses the same privileged table on
each CPU; by default the user table also stays fixed across context
switches. The four-bit index consists of descriptor bits 7, 6, 54 and 53,
in that order.

On M1, a translation probe on a scratch page found that setting either
descriptor bit 55 or 56 caused level-three permission faults under SPRR.
The probe tested all combinations of bits 55 through 58 on kernel and
user mappings. Setting bits 57 and 58 preserved read and write permissions.
Consequently the experimental kernel uses those bits for PTE_DIRTY and
PTE_SPECIAL. Bit 58 would otherwise collide with userfaultfd write
protection. Keep modules and kernel built with the same configuration.

Linux records both write and execute permission on an eligible VMA.
With PXN set and UXN clear, a writable user leaf selects slot 5 (RW).
An instruction permission fault write-protects that leaf, invalidates
the translation and synchronizes the instruction cache. The read-only
leaf now selects slot 13 (RX). A subsequent store goes through the usual
Linux write fault, including copy-on-write. Each process page changes
independently. JITs remain responsible for synchronizing code publication
between threads and performing their usual cache maintenance.

Per-thread fast-path JIT toggling
---------------------------------

On CPUs with FEAT_TIDCP1, the kernel also exposes an opt-in per-thread
fast path that toggles slot 5 between RW and RX in ``SPRR_UPERM_EL0``
without page-table edits or faults:

* ``SPRR_UMASK0_EL1`` is programmed to unlock only bit 1 of the normal EL0
  field in slot 5 (``0x800``). Hardware keeps all other 63 bits locked.
* Ordinary threads keep ``SCTLR_EL1.TIDCP`` set so direct EL0 accesses to
  ``SPRR_UPERM_EL0`` trap with ``SIGILL``, and continue using the
  fault-driven path above.
* A thread opts in with ``prctl(PR_AURORA_SET_JIT_PROTECT,
  PR_AURORA_JIT_PROTECT_EXEC | PR_AURORA_JIT_PROTECT_WRITE)`` and may query
  its state with ``PR_AURORA_GET_JIT_PROTECT`` or read the two exact
  register values via ``PR_AURORA_GET_JIT_SPRR_VALS`` for direct EL0
  ``msr s3_6_c15_c1_5`` + ``isb`` toggles. Passing
  ``PR_AURORA_JIT_PROTECT_OFF`` or calling ``execve`` restores RW and
  re-enables the trap. CPUs without FEAT_TIDCP1 return ``-EOPNOTSUPP``.
* The toggle affects every writable RWX mapping in the process, not a
  dedicated JIT region; kernel writes (such as ``read()``) into an RWX page
  while the thread is in EXEC mode fail with ``-EFAULT``. Signal handlers
  inherit the thread's current mode. Clearing ``SCTLR_EL1.TIDCP`` for an
  opted-in thread also allows EL0 access to other EL0-accessible
  implementation-defined registers on that thread.

Firmware
--------

SPRR gives a privileged writable executable mapping read and execute
access only. After applying the EFI memory attributes table, the kernel
checks the runtime code and data mappings. If a page still requests both
write and execute, or the check fails, it disables EFI runtime services
for that boot. This also removes runtime access to EFI variables. The
kernel does not change the firmware or temporarily turn off SPRR.

This matters on the M1 test system. U-Boot supplied a 64 KiB runtime
code region without read-only protection. Booting with runtime services
disabled reached the desktop. The automatic check allows the same boot
with the ordinary command line.

Limitations and tests
---------------------

* A store executed from its destination page cannot complete by retrying
  the instruction. It receives SIGSEGV with SEGV_ACCERR. Code and data
  can share a 16 KiB page even if they occupy different 4 KiB regions.
* The fault path handles ordinary RAM. It excludes device, PFN, mixed
  and hugetlb mappings. Transparent huge PMDs may need to split.
* This does not prevent separate writable and executable aliases.
  Threads changing the same page can cause repeated faults. Guest
  execution, suspend and other hardware generations require separate
  validation. The SPRR code itself does not lock the SPRR registers; the
  GL2 fTPM driver (CONFIG_TCG_APPLE_GL2_FTPM) has its monitor lock the
  configuration and the privileged table on every CPU unless it is loaded
  with ``tpm_apple_gl2.lock_sprr=0``.

Run the arm64 ABI selftest in tools/testing/selftests/arm64/abi/jit on
the baseline and the experimental kernel. Pass --sprr on the latter to
also check the same-page store. Test both native processes and processes
launched with the 4 KiB page size where available. Check the kernel log
for the first writable page instruction fault. Successful code execution
alone is also possible with ordinary RWX permissions.

For a multicore test, pin a writer and an executor to different CPUs
in one process. Publish each new function after clearing the instruction
cache, wait for the executor to confirm the new result, then rewrite it.
Also repeat the ABI test after cycling a secondary CPU offline and online
and check for another SPRR verification message for that CPU.
