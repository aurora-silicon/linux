.. SPDX-License-Identifier: GPL-2.0-only

Apple AVE video encoder
=======================

AVE is the hardware video encoder of Apple silicon. It encodes H.264 and HEVC.
``CONFIG_VIDEO_APPLE_AVE`` builds the ``apple-ave`` driver, a V4L2
memory-to-memory encoder that follows
Documentation/userspace-api/media/v4l/dev-encoder.rst.

Supported Macs
--------------

The driver knows the chips from the M1 to the M6 and the A18 Pro. The list is
``ave_of_match`` in ``drivers/media/platform/apple/ave/ave-drv.c``.

The encoder runs its own firmware. The Mac loads it at power-on, and the Aurora
boot loader passes it on to Linux. No firmware file is needed on the disk. The
firmware belongs to the macOS version that the Linux installation was set up
with, and the driver only encodes with builds it knows. They are listed in
``ave_known_text_crc`` in ``ave-fw.c``, and in ``ave-drv.c`` for each chip.

With some builds the driver loads but cannot encode. On the M3 Max with 14 CPU
cores this is always so. On the M3 Ultra the encoders are off in the device
tree, and there is no video device.

Some Max and Ultra chips have more than one encoder. Each one that is enabled in
the device tree is a video device of its own.

Usage
-----

GStreamer and ffmpeg can use the encoder::

  gst-launch-1.0 -e videotestsrc num-buffers=300 ! \
    video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1 ! \
    v4l2h264enc extra-controls="controls,video_bitrate_mode=0,video_bitrate=8000000" ! \
    h264parse ! filesink location=out.h264

  ffmpeg -i in.mkv -pix_fmt nv12 -c:v h264_v4l2m2m -b:v 8M -g 30 out.h264

For HEVC, use ``v4l2h265enc`` with ``h265parse``, or ``hevc_v4l2m2m``.

Checking that it works
----------------------

``v4l2-ctl --list-devices`` shows an "Apple AVE video encoder" and its device,
``/dev/videoN``. While a program encodes with it, this number goes up::

  cat /sys/class/video4linux/videoN/device/frames

Documentation/ABI/testing/sysfs-platform-apple-ave describes this file and two
more counters.

If there is no such device, or a stream does not start, look for ``apple-ave``
in the kernel log:

No line, and no video device
  The driver is not loaded, the encoder is off in the device tree, or the boot
  loader turned it off because it had no usable firmware to pass on. With a
  video device, an empty log is normal.

``no preloaded firmware``
  The boot loader did not pass on any firmware.

``unexpected firmware segment sizes``, ``unsupported firmware``
  The driver does not know this firmware build.

``probe only``, ``encoding refused``
  The driver does not encode with this chip or firmware build. Starting a stream
  fails with ``EOPNOTSUPP``.

``firmware data is not in its boot state``
  The firmware has already run since the Mac started. Restart the Mac.

``encoder DMA domain is not strict``
  The IOMMU group of the encoder must have the type ``DMA``, not ``DMA-FQ``.
  Starting a stream fails with ``EPERM``.

Formats
-------

===============  ==================================  =====================
Coded format     Profiles                            Input
===============  ==================================  =====================
H.264            Baseline, Constrained Baseline,     NV12, NV12M
                 Main, High
HEVC             Main                                NV12, NV12M
HEVC             Main 10                             P010, P010M
===============  ==================================  =====================

The coded stream is Annex B. P010 is only offered while the coded format is
HEVC, so set the CAPTURE format first. Setting P010 also selects Main 10.

Limits
------

- Pictures are from 320x240 to 4096x4096 pixels, in steps of two. The area is
  limited too: at a width of 4096, the height is at most 2176 for HEVC and 2304
  for H.264. ``VIDIOC_S_FMT`` lowers the height of a larger picture.
- The frame rate is between 1 and 240 frames per second.
- Size, frame rate and bit rate together must fit H.264 level 5.2 or HEVC level
  5.1 (Main tier). 3840x2160 fits up to 64 frames per second, and HEVC up to
  40 Mbit/s. With a size or frame rate above that, ``VIDIOC_STREAMON`` fails with
  ``EINVAL``. A higher bit rate is lowered to the limit, with a line in the kernel
  log when the stream starts. The level controls set a minimum, and the driver
  raises it as needed.
- The level is chosen when the stream starts and does not change after that. A
  bit rate set during the stream is only held to the highest level's limit, so it
  can be above what the stream's own level allows.
- Each encoder runs two streams at a time, or one with the firmware of macOS
  13.5. One more fails with ``EBUSY``.
- A queue has at most 16 buffers. The CAPTURE queue gets fewer for large
  pictures. The OUTPUT queue gets at least eight.
- The firmware holds up to five frames. CAPTURE buffers come in bitstream order,
  and each has the timestamp of its frame.
- Lines of the input are padded to 64 bytes, as ``VIDIOC_S_FMT`` reports. For
  NV12 and P010 the driver also takes frames without that padding, and copies
  them.

Rate control
------------

- The bit rate modes are VBR, CBR and constant quality. The default is VBR, or
  constant quality with the firmware of macOS 13.5. There, a bit rate does not
  change the rate of the stream until ``video_bitrate_mode`` is set, as in the
  GStreamer example. The encoders of ffmpeg do not set it, so ``-b:v`` does not
  change the rate either. The bit rate still counts for the level, up to the
  highest one.
- CBR pads the stream with filler data when the pictures need less.
- The bit rate is between 100 kbit/s and 100 Mbit/s.
- In VBR mode ``V4L2_CID_MPEG_VIDEO_BITRATE_PEAK`` limits the data of any one
  second. 0 stands for twice the bit rate.
- ``V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY`` goes from 0 to 100, and 100 is best.
- The bit rate can change while streaming, and
  ``V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME`` makes the next frame a key frame.
  Neither works with some M5 and M6 firmware builds, including the M6
  firmware from macOS 27.0 and 27.0.1. For these builds,
  ``ave_layout_for_crc()`` in ``ave-layout.c`` returns ``ave_layout_26a428``.
  There, a new bit rate ends the stream with an error, and the key frame control
  fails with ``EOPNOTSUPP``.
- ``V4L2_CID_MPEG_VIDEO_B_FRAMES`` is 3 or 0. H.264 Baseline and H.264 with a
  GOP size of 1 have no B-frames.
- "Prioritize Speed Over Quality" is a control of this driver
  (``V4L2_CID_APPLE_AVE_PRIORITIZE_SPEED`` in ``ave.h``), and it is off by
  default. It is for HEVC above 1280x720 with the firmware of macOS 26. With the
  firmware of macOS 13.5 a stream does not start while it is on. In all other
  cases it does nothing.

Sleep and errors
----------------

The firmware starts with the first stream and stops with the last. Two seconds
later the encoder is powered down.

Open streams go on after a system sleep. The first frame after it is a key
frame.

If the firmware does not answer for some seconds, its streams fail with ``EIO``.
The driver restarts the firmware for the next stream. Until then, system sleep
can fail with ``EBUSY``. There are at most three restarts in ten minutes. The
count starts again when the last open stream ends normally.

Noise filter
------------

With some firmware builds there is a second device, "Apple AVE MCTF". It is a
temporal noise filter for 1920x1080 video. It takes and returns Apple's
compressed format ``V4L2_PIX_FMT_APPLE_L8V0``, which the ``apple-scaler`` driver
converts from and to NV12. The table in ``ave-mctf.c`` lists the builds. Streams
on this device count toward the two that an encoder runs at a time.

Debugging
---------

``/sys/kernel/debug/apple-ave-<device>/`` has the log of the firmware
(``fw_log``) and the last commands that the driver sent. With the firmware of
macOS 13.5 it only has ``lifecycle_test``, which starts and stops the firmware
without encoding. ``abi.rst`` and ``tests/README`` in the directory of the
driver have more for developers.
