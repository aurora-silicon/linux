.. SPDX-License-Identifier: GPL-2.0-only

==============================================================
Apple display: the panel notch and rounded corners at run time
==============================================================

A built-in panel with a camera housing has ``apple,notch-height`` rows at its
top; the boot loader fills that property from the hardware description (ADT).
The panel always runs its native timing. The driver offers each timing in two
geometries:

* **full**: the mode covers the whole panel, the notch rows included;
* **notch-free**: the mode is ``apple,notch-height`` rows shorter. The rows
  are folded into the vertical sync, so clock, totals and refresh rate are
  the full mode's. The frame is scanned out below the notch and the notch
  rows stay black.

A panel whose bottom corners are rounded (the bottom radii of
``apple,panel-corner-radius``) can leave out the rows they cut into in the same
way, on its own or together with the notch. Those rows go into the front porch
and stay black; the frame ends above them. With both edges hidden the picture
is a rectangle with four square corners.

The mode a commit carries decides what is scanned out. All geometries are
always accepted, and a switch between two geometries of one timing is no
mode set: the CRTC stays on and the display firmware is not asked for a new
mode.

The rows at the bottom
======================

The driver works out how many rows to hide from the larger bottom radius R. It
is the smallest number after which the arc takes less than half a pixel off
each end of the picture's last row, rounded up to an even number so that mode
heights stay even. The arc is flat where it meets the side of the panel, so
that is fewer rows than R. With n rows hidden the last row's centre is n + 1/2
above the panel's edge, and n has to satisfy::

    (R - 1/2)^2 + (R - n - 1/2)^2 < R^2

===========================  ========  ====  ==============  ==============
Panel                        R         n     without bottom  without either
===========================  ========  ====  ==============  ==============
3024x1986 (K114s, K114c)     62        54    3024x1932       3024x1836
3472x2266 (K116s, K116c)     62        54    3472x2212       3472x2116
===========================  ========  ====  ==============  ==============

A superellipse (``apple,panel-corner-exponent`` above 2000) lies outside the
circle of the same radius, so the number holds for it too. If it would equal
the notch rows, two more are hidden: a mode's height alone tells its geometry.
Other panels have square bottom corners and get neither the property nor the
sysfs file below.

The ``notch`` connector property
================================

Panels with notch rows have an enum connector property ``notch`` with the
values ``hidden`` and ``shown``. It selects the geometry compositors are
offered:

``shown``
  while a DRM master owns the device, the full modes are offered;
``hidden``
  the notch-free modes are offered.

The starting value is the boot loader's ``chosen/aurora,show-notch`` (``"1"``:
shown). A compositor can set the property in an atomic commit, usually
together with the matching mode. A change sends a hotplug event, so that
compositors and the console probe the connector again; a compositor that
follows hotplug events needs no further support.

A compositor's choice lasts as long as the compositor. The next DRM master
starts from the default, whether the last one exited or only handed the
device over. One that drops master for a VT switch gets its own choice back
when it takes the device again, even if the sysfs file below was written
while it was away.

Whenever no DRM master owns the device (a text-only system, a switch to a
text VT, a compositor that dropped master or exited), only the notch-free
modes are offered whatever the property says, and the in-kernel console
probes again and uses them: the console never draws under the notch. Its
surface is notch-free, and a probe limited to that surface is offered the
notch-free modes even while a compositor shows the full panel.

``bottom corners`` is the same property for the rounded bottom corners, on
panels that have them. It starts as ``shown``. Everything above holds for each
of the two on its own: a compositor that chose only one of them gets only that
one back. The console hides both, so its text never runs into a corner.

The same choice is ``/sys/class/drm/cardN-eDP-1/notch`` for scripts (see
``Documentation/ABI/testing/sysfs-class-drm-apple-notch``). Writing it commits
the property like a compositor would, and also replaces the default that later
compositors start from. ``bottom_corners`` in the same directory is the file of
the other property.

``/sys/kernel/debug/dri/N/eDP-1/notch`` shows the notch rows, the full
panel's rows, the policy, whether a DRM master owns the device, and the rows
above the last frame scanned out, and the same for the bottom rows.

The physical height reported for the connector follows the offered
geometry: the panel's ``adj-height-mm`` for the notch-free one if the device
tree gives it, otherwise the full height scaled by the rows.

The standalone firmware 14.7 and 26.6 pipes build their one mode from the
boot framebuffer and keep the boot loader's geometry for the boot.

The touch screen
================

A touch screen on the panel (``hid-apple-mtp-kiwi``) reports positions over
the whole panel, notch rows included, and its ABS ranges never change. The
display driver publishes what it scans out with every frame it swaps in:
the panel's active rows and the rows above and below the picture
(``include/linux/soc/apple/panel-notch.h``, built in, so neither driver
depends on the other). While the picture is notch-free, the touch driver
maps the panel below the notch onto the whole ``ABS_MT_POSITION_Y`` range:
the notch band's lower edge reports 0 and the panel's bottom edge, or the
upper edge of the hidden bottom rows, the maximum, so a compositor that maps the range onto its output needs no
notch support. The geometry is the one scanned out, so it follows the
property, the sysfs attribute, the boot default and the console alike.

* A contact in the notch band is not reported until it first reaches the
  picture; a swipe down from the glass edge then starts at the picture's
  top edge, and a tap on the band is never seen.
* A reported contact that slides into the band stays on the picture's top
  edge.
* The hidden bottom rows are such a band too, at the picture's bottom edge.
* When the geometry changes with fingers down, every contact is lifted for
  one frame and touches down again under the new geometry, as a new
  contact. Userspace sees a release at the finger's position.

Without the display driver, or before its first frame, nothing is
published and positions cover the whole panel. The standalone firmware
14.7 and 26.6 pipes, which keep the boot loader's geometry for the boot,
publish nothing either. ``ABS_MT_POSITION_Y``'s
resolution stays the whole panel's; while the notch is hidden one unit is
slightly shorter on the glass.
