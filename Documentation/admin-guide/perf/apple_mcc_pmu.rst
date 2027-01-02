.. SPDX-License-Identifier: GPL-2.0

=======================================================
Apple memory controller (MCC) DRAM traffic PMU
=======================================================

The memory controller of Apple SoCs counts the transfers to and from DRAM.
The ``apple_mcc`` PMU reports them as bytes read and bytes written, for the
whole system: CPUs, GPU and every other device that uses the unified memory.

The driver supports the T8103 (M1), T8112 (M2), T8132 (M4), T8142 (M5) and
T6050 (M5 Pro, M5 Max and M5 Ultra) memory controllers.

Events
======

+ apple_mcc/read_bytes/
+ apple_mcc/write_bytes/
+ apple_mcc/read_bytes_die0/
+ apple_mcc/write_bytes_die0/
+ apple_mcc/read_bytes_die1/
+ apple_mcc/write_bytes_die1/

All count in bytes. The per-die ``_die0`` and ``_die1`` events are exposed
only on two-die machines; single-die machines hide them from sysfs and reject
their event selectors with ``ENOENT``. Totals and per-die events are sampled
on separate perf event reads, and after a hardware counter reset on one die
they can also diverge, so ``read_bytes`` / ``write_bytes`` need not equal the
exact sum of ``die0`` and ``die1``. They are system-wide: they cannot be
attached to a task and they do not support sampling. Opening them needs the
same privilege as any other system-wide event, that is ``CAP_PERFMON`` or a
``kernel.perf_event_paranoid`` setting below 1. Unprivileged users must not
see the counts, because they reveal the memory activity of other processes.

Example::

  # perf stat -a -e apple_mcc/read_bytes/,apple_mcc/write_bytes/ -I 1000

Open the events on the CPU that ``apple_mcc/cpumask`` lists, as ``perf`` does.
An event on another CPU counts the same traffic, but it is lost when that CPU
goes offline.

Accuracy
========

The counts are estimates. The driver counts one DRAM channel on T8103, T8112
and T8132, or one controller plane per die on T8142 and T6050, and multiplies
by the number of channels or planes in the machine. Memory accesses are striped
across the channels or planes of a die, so the estimate is close for sustained
traffic.
Short intervals and access patterns that favour some channels or planes can
skew it.

On M5 Ultra the factor is the plane count of both dies, 64, for each die. That
was found by measuring known loads.

Counting
========

The hardware counters run while at least one event is enabled, and stop when
the last one is disabled or closed. An event counts the traffic from the
moment it is enabled.

The counters do not run across system sleep. Traffic between suspend and
resume is not counted, and counting continues after the resume.

If the counters are configured for another purpose, the driver leaves them
alone and logs a warning. The events then do not advance until the driver
can start the counters. It tries once a second.
