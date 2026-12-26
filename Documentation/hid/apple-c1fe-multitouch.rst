.. SPDX-License-Identifier: GPL-2.0-or-later

============================
Apple C1FE multitouch report
============================

The trackpad of the Apple J700 (MacBook Neo) is driven by Apple's C1FE
controller. Its MTP firmware delivers touch data as HID report 0x75 over
the DockChannel HID transport, in a layout that differs from the one the
earlier Apple Silicon laptops use. hid-magicmouse selects this layout when
the transport's ``multi-touch`` device tree node is compatible with
``apple,c1fe-multitouch``, or with ``apple,j700-multitouch``, the name older
device trees use.

Report layout
=============

Offsets count from the report ID byte. Multi-byte fields are
little-endian. A report is a 32-byte header, N contact records of 30 bytes
each and an 8-byte trailer, so its total length is 32 + 30 * N + 8.

===================  ==================================================
Offset / size        Contents
===================  ==================================================
0 / 1                Report ID, 0x75
2 / 1                Header length, 32
3 / 1                4; meaning unknown
16 / 4               Contact section length, 30 * N
20 / 2               Trailer length, 8
22 / 1               Contact count N, at most 16
23 / 1               Bit 0: the button is pressed
32 + 30 * i / 30     Contact record i, for i < N
32 + 30 * N / 8      Trailer; not decoded
===================  ==================================================

Every report is checked against this shape before anything is decoded. A
report that does not match produces no events at all, neither touches nor
releases. The firmware also sends reports 0x60 and 0x52 when it starts;
they carry no touch data.

Contact records
===============

A contact record has the layout of ``struct tp_finger`` in hid-magicmouse:
the path ID at offset 0, the touch state at offset 1, and signed 16-bit X
at offset 4 and Y at offset 6 of the record. Y is negated, as for the other
MTP trackpads, and the axis ranges come from the same dimensions query
(feature report 0xd9). The touch and tool areas are reported as for the
other MTP trackpads. The controller has no force sensor, so orientation and
pressure are not reported, and the input device does not advertise them.

A contact with a touch area of zero is not reported. If the ``multi-touch``
node has ``apple,touch-states``, as on the J700, a contact is reported only in
the states 3 and 4, in which the finger touches the pad, and keeps the slot of
its path ID. Without the property, contacts are matched to slots by position.
Each valid report is a complete frame, so a report with N = 0 releases
every contact. The button is reported independently of the contact count.

The limit of 16 contacts is the driver's slot capacity, not a measured
property of the hardware. The header checks describe the reports captured
from one J700; firmware that sends other header values is rejected until
its layout is understood.
