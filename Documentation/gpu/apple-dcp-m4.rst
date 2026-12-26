.. SPDX-License-Identifier: GPL-2.0-only OR MIT

Apple DCP on M4
===============

The DCP is the display processor of Apple silicon. It runs its own firmware, and
the ``appledrm`` driver talks to that firmware. This page is about the M4
(T8132) with the firmware of macOS 26.6.2, which has its own code in
``iomfb_m4.c`` and ``t8132_ext_drm.c``. With the firmware of macOS 27.2 the M4
uses the same code as other chips with firmware 27.

Requirements
------------

The kernel needs ``CONFIG_DRM_APPLE_DCP_T8132``. That option needs 16 KiB pages,
``CONFIG_APPLE_DART=y``, ``CONFIG_APPLE_DART_J713_DCP=y`` and
``CONFIG_APPLE_PMP``. ``CONFIG_APPLE_PMP`` can only be a module if
``CONFIG_DRM_APPLE`` is one too.

The boot loader must hand over a running DCP. The driver keeps the firmware that
is in memory and never loads another one. The driver must also know the panel.
The panels are in ``dcp_m4_panels`` in ``dcp-m4-profile.h``.

If something does not match, the driver leaves the screen as the boot loader set
it up. The kernel log then usually says why, for example with one of these
messages:

- ``T8132 display processor left alone without an M4 handoff``
- ``unqualified firmware 26.6.2 handoff``
- ``no qualified ... panel timing``
- ``cannot prepare retained firmware 26.6.2 backend``, for example when the DCP
  is not running

Displays
--------

The internal panel and external displays belong to one DRM device. Each external
DCP that the boot loader hands over is one output.

Sleep
-----

The panel is powered down for system sleep. External displays go off before the
sleep and come back after it.

If a display cannot be powered down, the sleep can fail. The kernel log then
usually says why, for example with ``refusing system sleep``,
``display power off refused`` or ``external DCP stop refused``.

Limits
------

The firmware keeps using its memory until the Mac restarts. ``kexec`` is
therefore refused, also for a crash kernel.

Do not change the type of the display's IOMMU groups from ``DMA`` to ``DMA-FQ``.
The DART driver needs strict DMA there, and nothing refuses the change.
