AVD queued transport implementation status
==========================================

The pool owns sixteen independently tagged slots.  A source/destination pair
and a runtime-PM reference remain owned by the slot until in-order retirement
within its context.  A duplicate or obsolete tag cannot complete a reused
slot.  Inbox-full leaves a prepared slot reserved and retries without losing
its buffers.  Timeout or streamoff resets the whole engine before failing all
slots affected by that reset.  Slot deadlines survive inbox retries.

The first commit adding avd-queue.h is the shared interface.  Later additions
only extend it.  Codec callbacks own codec-private state and must release that
state from retire(), including when prepare() failed part way through.

Open firmware compatibility
--------------------------

The deployed, untagged open-firmware protocol has a one-frame limit.  Existing
codec run() callbacks build a DMA-visible per-slot program; only the backend
writes those instructions to the VP FIFO.  That compatibility backend retains
the old host-side PP kick.  A native frame_ops program must use the queued
avd-fw transport before it can replace the compatibility path; this backend
returns EOPNOTSUPP for native programs rather than guessing their wire format.

Partial HOLD_CAPTURE slice requests use buf_done_and_job_finish(), returning
the copied OUTPUT slice while CAPTURE remains held on the ready list. Final
slices use job_finish_detach(): it atomically transfers both ready buffers to
the frame slot and releases m2m dispatch without completing either buffer.
The next picture can prepare while the decoder still owns the earlier frame.
The slot returns those buffers only after its tagged completion or quiesced
recovery. The queue capability flags are never toggled around job_finish().
This requires the matching V4L2 m2m detach API; an external-module deployment
must install the matching m2m module as well as apple-avd.

Apple firmware transport
------------------------

T6040 and T6041 (hardware version ``0x40010``) use the Cortex-M3 firmware
transport (``avd_t6040_apple_hw``) with IMEM at ``+0x01080000`` (72 KiB),
DMEM at ``+0x01094000`` (72 KiB), eight-slot inbox at ``+0x01096cf8``
(``0x60`` bytes per command), dedicated 20-word abort slot at ``+0x01096ff8``
(notified on TX channel 1), M3 mailbox at ``+0x010a8000``, work-sequence
modulus 6, and ``0x0b8950``-byte per-slot frame-parameter buffers.

Borage (hardware version ``0x40028``/``0x40038``, ``avd_borage_hw``) is a
later generation using an Mx MCPU with IMEM at ``+0x01400000`` (64 KiB,
version word at ``+0x01400400``), DMEM at ``+0x01480000`` (64 KiB), inbox at
``+0x01482cf8``, abort slot at ``+0x01482ff8``, MCPU control/CTRR/ready
registers at ``+0x01500000``, 128-bit mailbox apertures at ``+0x01558000``
(128-bit RX/TX data at ``+0x00``/``+0x10``, FIFO status at ``+0x20``,
aperture-1 link control/state at ``+0x80 + 0x44``), work-sequence modulus 4,
and ``0x1130d0``-byte per-slot frame-parameter buffers.

Both generations share the same wire command and 20-word completion layout:
all session and decode commands carry the 10-bit client ID in word 0 bits
``[31:22]``.  Mailbox receive notifications carry the direct DMEM byte offset
of the 20-word completion record (bounds- and alignment-checked against DMEM).
In word 0 of a completion record, bits ``[4:0]`` hold the reply type
(``0``/``1``/``2``/``6`` command ACKs, ``4`` final frame done, ``7`` VP/parse
done which never releases buffer ownership), bits ``[8:5]`` hold the ACK
status (``0`` success, nonzero error/fatal/discard), bits ``[31:22]`` hold
the client ID, and word 1 holds the 32-bit frame number.  On 128-bit mailbox
transports, inbox backpressure combines a host-tracked modulo-8 consumer
index (advanced on command ACKs) with the hardware TX FIFO count; on the M3
transport, the hardware TX FIFO full bit provides backpressure directly.

Boot on the 128-bit mailbox generation checks a nonzero CTRR ITCM span and a
nonzero/non-all-ones version word before accepting a retained image; a
separately installed vendor firmware image can restore IMEM after power loss.
No Apple firmware image is embedded in this source tree.

All four stateless codecs (H.264, HEVC, VP9, AV1) implement
``struct avd_codec_frame_ops`` (``prepare``, ``pack_cmd``, ``retire``) for the
T6040/T6041 (``0x40010``) ``0x0b8950``-byte native frame-parameter layout and
42-bit IOVA command packing (``avd-apple-t6040.h``).  The queue selects
``frame_ops`` only when the Apple backend is active (or when a codec defines no
legacy ``ops``), so the existing open-queue path on T6040/T6041 is unchanged.

Activation remains disabled (``.verified = false``) in match data until
bit-exact hardware decode and power qualification are completed on T6040/T6041
with a separately installed vendor firmware image; the open queued transport
remains active by default.

Remaining activation ledger
---------------------------

==============================  ================================================
Item                            Status and remaining requirement
==============================  ================================================
T6040/T6041 codec frame_ops     Implemented for H.264, HEVC, VP9 and AV1;
                                host-tested for layout, PIO headers, 42-bit
                                IOVA packing and validation bounds; awaits
                                bit-exact framemd5 verification on silicon
Borage (0x40028/0x40038)        ``0x1130d0``-byte native frame-parameter layout
                                not yet implemented
Decode +00 bit 9                Boolean per-submission flag; left zero for
                                clear-stream decode
Vendor firmware packaging       Separately installed firmware image required
                                in vendorfw before hardware testing
DT "apple" aperture & PM        T6040/T6041 M3 maps existing ``code``/``sram``/``mbox``
                                windows and programs PIODMA base registers at
                                boot; Borage still requires a DT ``apple``
                                aperture and retention/clock floor qualification
==============================  ================================================

Licensed implementation references: eiln/avd (MIT), avd_emu.py, and
https://github.com/aurora-silicon/aura/blob/main/proxyclient/hv/trace_avd.py
(MIT).

Firmware-advertised multi-VP pools
---------------------------------

The queued open transport uses the optional ABI 2 feature bit 3 and the AVM2
pool record at SRAM +0x7f80. Its eight u32 words are magic 0x41564d32, version 1,
four codec VP masks (HEVC, H.264, VP9, AV1), an inferred-count codec mask, and a
zero reserved word. Masks must be disjoint, within the firmware VP register
limit and consistent with its codec mask. An absent or malformed extension
keeps the k4m single-VP selector and two H.264/HEVC banks. Reload clears all
cached masks and rotation state before negotiation, so an older image cannot
inherit a prior multi-VP capability.

For a valid pool the host rotates successive submissions through its hardware
VP indices. The prepared program names its private FIFO, not a VP; retrying a
busy mailbox cannot consume a rotation turn or alter the saved program/FIFO.
Separate streams share that rotation, so they also use distinct engines.
Firmware retains exclusive VP picture ownership through DONE and feeds the
SRAM programs in order. PP starts strictly in descriptor submission order,
even when VP completion order differs. Within each context, the host preserves
submission and retirement order.

H.264 and HEVC allocate one scratch bank per advertised VP plus a bank that PP
may still own, bounded by the physical FIFO count. The VP work of the next
picture reads its own bitstream and slice state; reference reconstruction is
consumed by the ordered PP stage. Buffers, instruction FIFOs and scratch banks
remain owned through PP completion, not merely VP DONE. No reference wait or
probability dependency is removed by choosing another engine.

VP9 retains its two banks and producer-side backward-adaptation barrier from
the VP-DONE implementation. Its tagged VP callback remains separate from full
PP retirement. AV1 publishes per-bank coherent CDF output after its tagged VP callback,
and a reference motion field is consumed after the producer's VP DONE, since VP
writes it. Updated segmentation maps retain their PP barriers. Only PP
retirement releases banks and saves CDFs into CAPTURE tails.
See tests/README.rst for the dependency matrix and hardware qualification limit.

Pool counts live in the firmware image, not an additional host SoC table.
The avd-fw v5-t2 T6040 counts (HEVC 4, H.264 4, VP9 1, AV1 3) are inferred from
T8132 and marked as inferred by the image. The v2/v3/v4/v5-t0/v5-t1 pools use
the public codec variant counts. The T6020 v3-t2 image reuses v3-t1 tunables;
it and all multi-engine silicon behavior still require device qualification.

The host program fixture checks negotiation, invalid/overlapping/absent pool
fallback, reset, rotation, bank limits, saved FIFO retry and unchanged legacy
programs. It emits both ordinary and multi-VP programs. Run the routed test
with ``--multi`` to verify the production H.264 submissions use all advertised
engines, retain each bank through PP, handle reversed VP DONE, and keep PP and
retirement in order. The firmware transport test covers every advertised codec
and engine and tagged VP notifications on every image. These event models do
not decode pixels or establish throughput.
