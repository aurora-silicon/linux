.. SPDX-License-Identifier: GPL-2.0-only

:orphan:

Apple JPEG codec
================

The driver exposes one V4L2 memory-to-memory encoder per JPEG engine, plus a
second V4L2 memory-to-memory decoder node on engines whose decode layout is
enabled.

The encoder takes full-range single-buffer NV12 (4:2:0), NV16 (4:2:2), NV24
(4:4:4), or GREY (greyscale) input and produces baseline JPEG with the standard
Huffman tables. On legacy32 and wide64 (M1-M4 and A18 Pro) engines it also
accepts single-plane packed 4:2:2 YUV (UYVY, YUYV, YVYU, and VYUY, encoded as
4:2:2 JPEG) and 32-bit packed RGB (ABGR32, XBGR32, RGBA32, RGBX32, ARGB32,
XRGB32, BGRA32, and BGRX32) using the engine's built-in full-range BT.601
colour-space converter. Quality, restart interval, and (for RGB inputs on
legacy32/wide64 engines) chroma subsampling (``V4L2_CID_JPEG_CHROMA_SUBSAMPLING``:
4:4:4, 4:2:2, 4:2:0, or greyscale) are V4L2 controls.

The decoder accepts baseline (SOF0) 8-bit single-interleaved-scan YCbCr
4:2:0 (``2x2 / 1x1 / 1x1``), horizontal 4:2:2 (``2x1 / 1x1 / 1x1``), 4:4:4
(``1x1 / 1x1 / 1x1``), and greyscale (``1x1``) streams, outputting NV12, NV16,
NV24, or (on legacy32/wide64 engines) single-plane GREY (default native output
for 4:0:0 greyscale JPEGs and luma-only output for colour JPEGs), single-plane
packed 4:2:2 YUV (UYVY or YUYV), or 32-bit packed RGB (ABGR32, XBGR32, RGBA32,
or RGBX32, with ``V4L2_CID_ALPHA_COMPONENT`` filling the alpha byte of ABGR32
and RGBA32 outputs). On legacy32 and wide64 (M1-M4 and A18 Pro)
engines the decoder also supports hardware IDCT downscaling by 1/2, 1/4, and
1/8: requesting a smaller CAPTURE resolution via ``VIDIOC_TRY_FMT`` /
``VIDIOC_S_FMT`` selects the nearest supported power-of-two scale factor,
shrinks the negotiated CAPTURE buffer geometry accordingly, and updates the
``V4L2_SEL_TGT_COMPOSE`` / ``V4L2_SEL_TGT_COMPOSE_DEFAULT`` rectangles to the
scaled visible size (resetting back to 1/1 on dynamic resolution changes).
Unsupported streams (including progressive SOF2, 4:1:1, and non-standard
vertical-chroma 4:2:2 such as ``2x2 / 1x2 / 1x2``) are completed with
``VB2_BUF_STATE_ERROR`` without consuming a CAPTURE buffer.

The device compatible selects immutable register-layout and identity data:

===================  =========  ========================  ========
Compatible           Layout     Masked HWREV              Decode
===================  =========  ========================  ========
apple,t8103-jpeg      legacy32   0x0d0013                  yes
apple,t6000-jpeg      legacy32   0x0d0013                  yes
apple,t8112-jpeg      wide64     0x0e0008                  yes
apple,t6020-jpeg      wide64     0x0e0010                  yes
apple,t6021-jpeg      wide64     0x0e0010                  yes
apple,t6022-jpeg      wide64     0x0e0010                  yes
apple,t8122-jpeg      wide64     0x0f0008                  yes
apple,t6030-jpeg      wide64     0x0f0008                  yes
apple,t6031-jpeg      wide64     0x0f0008                  yes
apple,t6032-jpeg      wide64     0x0f0008                  yes
apple,t6041-jpeg      wide64     0x100008                  yes
apple,t8132-jpeg      wide64     0x100008                  yes
apple,t8140-jpeg      wide64     0x110000                  yes
apple,t6050-jpeg      wide64     0x110010                  yes
apple,t8142-jpeg      wide64     0x110010                  yes
apple,t8152-jpeg      wide64     0x120008                  yes
===================  =========  ========================  ========

On the wide64 engines the HWREV readback equals the hardware description's
``hw-type`` with the stepping nibble masked (read back on T8112, T6020, T8122,
T6030, T6041, T8140, T8142, and T6050). T6020's engines read ``0x0e0010``, not
T8112's ``0x0e0008``; T6021 and T6022 bind the T6020 data without a readback.
T8132 has the T6041 identity and shares its data. T8142 (read back on a J815 and J813) has the T6050 identity and shares its
data: macOS 27.2.1 programs its engines with T6050's reset image and job
sequence, write for write. T6050 and T8142 decode jobs use the T6050 job
layout, programming output dimensions at ``0x360``/``0x364`` instead of the
removed ``0x064``/``0x068``/``0x078``/``0x07c`` plane-size registers, keeping
the reset/DMA-ID pipe limits intact, and setting ``AJ_IO_FLAGS_T6050``. T8152
shares the T6050 layout and decodes with it too. T8103 binds the T6000
``legacy32`` variant; engines whose hardware reports an unexpected HWREV
(including the legacy selector ``0x0a0103``) are refused at probe.

Identification powers the domain, writes MODE=0x147 and reads the selected
layout's HWREV register. The mask is 0xffff0fff: bits 12 through 15 are ignored.
Zero, all-ones and other identities are refused. The legacy selector 0x0a0103
is not a HWREV. The wide64 variants share register and reset data; legacy32
uses compact 32-bit DMA addresses and a separate reset image. DMA addresses
and inclusive boundaries must fit the selected address width. They are never
truncated to fit a register.

The legacy32 reset image is complete: 111 static defaults, including the
sparse scratch block, plus the tiling write the helper appends. Unlisted
registers in that block are left unwritten. T6000 completes jobs with
interrupt status bit 31.

Each engine has a 16 KiB MMIO resource and a DART stream (dedicated adjacent
DART at SID 0 on M1-M4 / A18 Pro; shared DART SIDs 0 and 1 on T6050 / T8142).
The engine's resource must not include the DART window. Engines are enabled in
their SoC/board device trees; a wrong identity is refused at probe, so an
unexpected revision leaves the engine unused rather than misprogrammed.

KUnit
-----

``VIDEO_APPLE_JPEG_KUNIT_TEST`` checks layout sharing, register offsets,
HWREV admission, quantisation tables, 4:2:0, 4:2:2, 4:4:4, greyscale, packed
4:2:2 YUV and 32-bit RGB encode job programming, decode header parsing,
YUV/GREY/packed-4:2:2/RGB32 and 1/2-1/8 downscaled decode job programming
(legacy32, wide64, and T6050), V4L2 format and selection negotiation, and
address/capacity rejection. No JPEG hardware is needed. An arm64
QEMU run can use the configuration fragment next to the driver::

  tools/testing/kunit/kunit.py run --arch=arm64 --make_options LLVM=1 \
    --kunitconfig=drivers/media/platform/apple/jpeg/.kunitconfig \
    --jobs=8 'apple-jpeg*'

Qualification
-------------

Before enabling a new board, qualify both instances: record raw HWREV,
terminal interrupt status (bit 30 or bit 31 for initial older-family
qualification), reset/idle handshakes, runtime PM, geometry, output-capacity
checks and error recovery. T8140 and T6000 use their qualified bit-31
completion mask. The other variants accept bits 30 and 31; status/error and
output-capacity checks still apply.

Check each encoder's advertised formats and use its actual video node. For
example, with a GStreamer V4L2 JPEG encoder element available::

  gst-launch-1.0 -e videotestsrc num-buffers=1 ! \
    'video/x-raw,format=NV12,width=640,height=480,colorimetry=1:4:5:4' ! \
    v4l2jpegenc device=/dev/videoN ! filesink location=encoded.jpg
  ffmpeg -v error -i encoded.jpg -frames:v 1 -f null -

Repeat with every supported sampling format, 1920x1080, non-MCU-aligned
heights, consecutive jobs, quality/restart controls and undersized capture
buffers. Record negotiated range/caps. Verify that failed reset polls and
watchdog timeouts stop DMA authority before returning buffers. After a timeout
the driver stops and resets the engine. If the reset fails, it powers the engine
off and checks that it is off. If it is not, the job keeps its buffers.
