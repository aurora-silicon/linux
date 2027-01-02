.. SPDX-License-Identifier: GPL-2.0-only OR MIT

=================================
Kernel driver for the MagSafe LED
=================================

The plug of the MagSafe charging cable has a green and an amber LED. The
System Management Controller (SMC) firmware drives them without help from the
operating system. ``leds-macsmc`` lets user space override the firmware through
its ``ACLC`` key, on Macs whose SMC has that key.

The driver registers one multicolor LED, ``macsmc:multicolor:charging``, with
the colours ``green amber``. There are no brightness steps, and one colour is
lit at a time: amber when both are asked for.

The ``macsmc-auto`` trigger gives the LED to the firmware. It is the default:
loading the driver ends an override that an earlier boot may have left in the
SMC, and changes nothing else. To light the LED amber, and to give it back::

  cd /sys/class/leds/macsmc:multicolor:charging
  echo none > trigger
  echo 0 1 > multi_intensity
  echo 1 > brightness

  echo macsmc-auto > trigger

While ``macsmc-auto`` is active, writes to ``multi_intensity`` do not reach the
LED. Any write to ``brightness`` removes the trigger and takes the LED over; 0
turns it off.

The firmware also gets the LED back while the system sleeps, at shutdown and
when the driver is removed. After sleep the driver restores the state that user
space last set.

If the SMC does not take the write that hands the LED back, the driver logs a
warning, ``macsmc-auto`` stays active, and the next sleep or shutdown tries
again. Until then the LED may keep its old state.
