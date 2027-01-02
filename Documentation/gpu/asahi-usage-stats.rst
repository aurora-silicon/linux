.. SPDX-License-Identifier: GPL-2.0-only OR MIT

Asahi GPU usage
===============

Engine time per client
----------------------

The fdinfo of an open DRM file shows how long the GPU worked for it, in the
format of Documentation/gpu/drm-usage-stats.rst::

    drm-engine-vertex:   123456 ns
    drm-engine-fragment: 234567 ns
    drm-engine-compute:  345678 ns

``vertex`` and ``fragment`` are the two stages of a render command, and they can
run at the same time. ``compute`` is compute work. Copies count for the engine
that runs them.

- The time of a stage is added after the stage has ended, on some backends only
  after the whole command or a batch of commands. A long one shows nothing until
  then. A stage that fails does not count.
- The time runs from the start to the end of a stage, as the firmware reports
  it. It says nothing about how busy the shader cores were.
- Stages of one engine that overlap are counted once per file by the ``g16``
  backend and by ``g14_v27_2`` (M1 and M2 on firmware 27.2), and once per queue
  by ``g17``. The other backends add them up. An engine can therefore show more
  time than has passed.
- Some backends do not count engine time, for example ``m3``. The values stay at
  0 there.

There is no ``drm-cycles-*``. The times come from a timer with a fixed frequency
and not from the clock of the GPU.

Frequency
---------

Most GPUs from the M3 on also have these keys for each engine::

    drm-curfreq-compute: 1620000000 Hz
    drm-maxfreq-compute: 1620000000 Hz

One clock drives all engines, so the values are the same for every engine and
every client. ``drm-curfreq`` is 0 while the GPU cores are off. It is missing
while the driver does not know the performance state.

Usage of the whole GPU
----------------------

``/sys/class/drm/card*/device/agx_stats`` has the usage, performance state and
busy time of the GPU. Documentation/ABI/testing/sysfs-driver-asahi-agx-stats
describes it.

Tracing GPU memory refusals
---------------------------

The device's ``gpu_memory`` file counts refused reservations and charge
transfers in ``refused``. To identify the failing check during a short burst,
record the ``aurora_gpu:aurora_gpu_memory_refused`` trace event::

    trace-cmd record -e aurora_gpu:aurora_gpu_memory_refused

Run the workload separately, stop recording with Ctrl-C and inspect the
events with ``trace-cmd report``. This records refusals across the device.
Each event describes one increment of ``refused``. The trace records the
values used in the failed comparison, even if the caller has already
released other buffers by the next sysfs or fdinfo sample.

* ``op`` identifies a reservation or a transfer to another client's account.
  A transfer checks only the destination client. Device usage stays unchanged.
* ``scope`` is one DRM file (``client``) or the entire GPU (``device``).
  ``budget`` is all committed memory or the subset that idle reclaim cannot
  release (``unreclaimable``).
* ``bytes`` is the request size. Add it to the observed counter ``used`` and
  the device's separate ``kernel`` charge (zero for client checks) to compare
  against ``limit``. All four fields are in bytes. ``overflow=1`` means that
  ``used + bytes`` overflowed the counter, even if the limit was disabled.

Correlate the event with the operation's timestamp, task and return value.
An optional allocation can fail without failing the ioctl. The held-memory
eviction threshold, page allocation failures and GPU address space exhaustion
do not emit this event. When comparing fdinfo snapshots, group descriptors
by ``drm-client-id`` to count a shared file once.
