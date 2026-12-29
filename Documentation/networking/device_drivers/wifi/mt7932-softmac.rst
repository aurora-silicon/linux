.. SPDX-License-Identifier: GPL-2.0-only

The optional mac80211 driver for the MT7932
===========================================

The normal driver, ``mt7932-fullmac``, leaves the connection to the radio's
firmware. ``mt7932-softmac`` leaves it to mac80211. It is there for people who
want to see how that works or to change it. It is experimental.

Both modules are built from the files in
``drivers/net/wireless/mediatek/mt7932/``. The choice is made when compiling
(``MT7932_SOFTMAC``, ``mt_sta_enabled()``), so neither carries the other's
code.

How it gets the radio
---------------------

The module has no device table. Nothing loads it, and it binds only to a radio
whose ``driver_override`` names it. Loaded with ``take=1`` it asks the PCIe
host to reset the radio, as after a sleep that went wrong, and names itself on
the device that is found then. That works once for each time the module is
loaded, and within ten seconds. Bluetooth is part of the same radio and is
gone for that time.

Loading the module and taking the radio needs root. The module itself keeps
nothing: the normal driver is back after a restart.

The module can't be unloaded while it drives the radio. To go back, or to try
a changed module, restart the Mac.

When the chip fails, the host resets the radio again. Nothing names this
driver on the new device, so the normal one binds.

Leaving a network
-----------------

Frames that wait in the chip still need the key of the connection, and without
it the chip would send them in the clear. So when the station leaves, the
driver waits for the chip to give every frame back, and takes the key away last.
A data frame expires after two seconds in the chip. When the access point has
disappeared in the middle of an upload, leaving takes that long, and Wi-Fi does
nothing else meanwhile. If frames stay for more than three seconds, the driver
resets the radio, and the normal driver has it from then on. The kernel log says
so then.

Listening
---------

A monitor interface only listens, it never sends. A recording can hold other
people's traffic and addresses, so look at it before you share it.

What it doesn't do
------------------

The radio does not doze between beacons, so the Mac uses more power. There is
no 6 GHz, no channel 12 or 13, no radar channel, no access point mode, no wake
over Wi-Fi, no TKIP and no WEP. Scans are passive, so hidden networks are not
found.

Limits
------

A frame goes out only where cfg80211 lets a station start, and only while the
country's own power tables are in the firmware. The limit in them is set to
6.5 dBm per antenna for every rate that is allowed more. That is the setting,
not a calibrated measurement: the first few frames of a connection were heard
5 to 6 dB louder than the later ones. On channel 157 all that were heard were
weaker than those of the normal driver, by about 12 dB, so the range is
shorter. On channels for indoor use a beacon of the chosen access point has to
be heard first. Commands to the firmware are checked against a list, those
with text by their content. No parameter changes any of this.

On 2.4 GHz the firmware is not told about 1, 2, 5.5 and 11 Mbit/s. It sends
some frames by itself, at the lowest rate it knows, and at 1 Mbit/s those were
heard 8 to 24 dB louder than the others. Without these rates they go out at
6 Mbit/s and were as quiet as the login. Answers to a slow frame of the access
point still go out at 1 Mbit/s, and were no louder than the login within 1 dB.
That was measured once, on channel 6.

Parameters
----------

``sta_phy``, ``sta_width``, ``sta_ampdu``
        Limit the connection to older rates, a narrower channel or single
        frames.
``take``
        See above.
``failed``
        Read only: the chip failed under this driver.

``CONFIG_MT7932_SOFTMAC_DEBUG`` adds more parameters and a trace of commands,
events and frame headers in ``softmac_trace``. The trace can hold addresses of
other devices.

Building a changed module
-------------------------

With the headers of the running kernel installed, and its sources in
``linux``::

        make -C /lib/modules/$(uname -r)/build \
             M=$PWD/linux/drivers/net/wireless/mediatek/mt7932 modules

The module is ``mt7932-softmac.ko`` in that directory. The sources
have to be those of the running kernel, except for your own change.

The limits above are in the source. Whoever changes them is responsible for
keeping to the rules of their country.
