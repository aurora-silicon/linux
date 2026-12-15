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
before turning on translation. The host uses the same tables on each CPU.
They remain fixed across context switches. The four-bit index consists
of descriptor bits 7, 6, 54 and 53, in that order.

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
  validation. The kernel does not lock the SPRR registers.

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
