.. SPDX-License-Identifier: GPL-2.0-only OR MIT

Staged start of the Neural Engine
=================================

``drivers/accel/ane/ane_fw_cold.c`` starts the Neural Engine of the A18 Pro
(T8140), M5 (T8142, T6050) and M6 (T8152). Documentation/accel/apple-ane.rst
describes what a user of the driver has to know. This page is for work on the
driver.

The backend shares the channel transport, the LOAD and EXECUTE wire formats and
the UUID completion helpers with the preload backend. It does not take over an
engine that something else has started. The hand-off is read before the
platform driver registers. This avoids the platform bus's automatic genpd
power-on and default DMA attachment before the read-only probe.

Loader contract
---------------

The loader must publish ``/chosen/apple,ane-cold-boot`` with the exact string
``raw-no-xnu-ane-untouched-v1`` only when the reset path ran no XNU, SPTM,
ExclaveCore or other ANE owner and left the engine untouched. This is boot
evidence, not an operator opt-in, and no DTS supplies it. A loader that cannot
know this must omit it. kexec copies it, see Start_.

``t8140.dtsi``, ``t6050-ane.dtsi``, ``t6050-j775c.dts`` and
``t8152-j873-ane.dtsi`` carry two disabled ``/reserved-memory`` placeholders,
``ane_fw_text: ane-firmware-text@0`` and ``ane_fw_data: ane-firmware-data@0``
(``compatible = "apple,asc-mem"``, ``reg = <0 0 0 0>``, ``no-map``), which the
ANE node already references by ``memory-region`` with the names
``firmware-text`` and ``firmware-data``. The loader fills ``reg`` from that
boot's ADT ANE ``segment-ranges``, renames each node to its physical address
and sets ``status = "okay"``. The T8142 trees have no placeholders: there the
loader adds the two nodes, ``memory-region`` and ``memory-region-names``. The
nodes stay ``no-map``, never ``reusable``, and outside System RAM. The loader
always writes ``apple,firmware-iovas``.

Nothing else comes from the loader: ``reg`` and ``apple,firmware-preloaded`` of
the ANE node, the DAPF ranges and the DARTs are static DT. If the hand-off
fails, Aura sets the ANE node to ``disabled``.

The sizes and the pair of device addresses in ``apple,firmware-iovas`` must be
those of one of the chip's builds in ``ane_fw_platform.c`` (``preload_size``
and ``preload_dva``). TEXT must match a SHA-256 of that build: either that of
the segment as iBoot left it, or that of the segment with the parts that iBoot
fills in set to zero (``ane_fw_text_pinned()``). A loader may add
``apple,preload-data-sha256``, the SHA-256 of the full live DATA segment it
handed off; the driver then checks its private copy against it. Without it the
driver checks the copy against the live DATA it copied. The driver copies both
reserved segments into private memory and preserves every iBoot-written DATA
byte. No firmware image is shipped.

Start
-----

At module load (or initcall when built in), before the platform driver
registers, the driver reads the hand-off without touching the engine: the
marker, ``apple,firmware-preloaded``, both reservations and the TEXT digest.
kexec copies ``/chosen``, marker included, from the running DT, so the driver
also reads PMGR (safe whatever the power state) and starts only if the ANE CPU
and sub-block are still off, and never in a kdump kernel. On T8152 the CPU may
have power already, together with ANE_SYS.

If all of it holds, a work item runs ``probe`` and registers the accel node
with the engine off. The first request runs ``map``, ``boot`` and ``startup``.
If something is missing, the driver logs which part, binds the device so that
its power domain can go off, and leaves the engine alone. There is no accel
node then.

Stages
------

The platform device's ``firmware_stage`` attribute reports ``unverified``,
``probe``, ``map``, ``boot``, ``startup``, ``program`` or ``quarantined``. The
driver goes through them by itself.

Root can also write a stage, but only while there is no accel node, for example
because ``probe`` or the registration of the node failed. Without a valid
hand-off the attribute does not exist. Once there is a node, the driver refuses
every write with ``-EBUSY``, because the first request starts the firmware from
``probe``.

The engine block and its DARTs sit behind ANE_SYS, and an access to them while
it is off stalls the bus. ANE_SYS is no cold marker: it can read on while genpd
reports off, and generic DART runtime PM turns it off again. Every register is
therefore read only once its block is known to be powered.

``probe`` reads only PMGR: ANE_SYS and the power states of the ANE CPU and the
sub-block. It writes nothing and never touches the engine or DARTs.

``map`` repeats the PMGR check, pins the module and powers ANE_SYS through
genpd. It checks PWGATE, turns the CPU power state on, clears the PWGATE
request and turns the sub-block on. Only then does it read and check the engine
and DARTs: CPU control and status, RVBAR, IRQ pending, scratch, CE where the
chip has it, and unlocked, unfaulted DARTs of the expected revision. DAPF
records, stream enables and TTBR payloads are not judged. Nothing in the engine
has been written at that point. ``map`` then completes CE, attaches only SID0
of every ANE DART to the private paging domain, copies and maps the preload,
maps the pages of the DAPF ranges from the DT as identity MMIO, writes the
ranges and reads them back, and maps command pool, IPC and heap.

``boot`` runs the scratch handshake, checks the exact request sizes, validates
all eight channel descriptors and arms host rings. ``startup`` sends
PRINT_ENABLE, START, CONFIG_GET and RESOURCE_INFO_GET, SET_SNE_PMU_BASE2 where
the driver stops the firmware cleanly, and the mcache size and DSID commands
where the platform has a ``peer_spill_dsid``. It polls for the replies. After
that, waits use the first interrupt of the ANE node. The transport refuses the
secure-mode commands 0x27, 0x28, 0x34 and the Exclave commands 0x30, 0x31.

If ``map``, ``boot`` or ``startup`` fails, the device is quarantined until the
next boot. The exception is a ``map`` that stops before it changes anything: at
the PMGR check, at a missing reservation or when it pins the module. The stage
then stays ``probe``. If a request started that ``map``, every request still
fails until the next boot.

If the power-up itself fails half way, the CPU or the sub-block can stay on. The
driver then refuses system sleep for as long as their power words read on.

A hang after the start is recovered, and system sleep stops the firmware and
boots it again, as Documentation/accel/apple-ane.rst describes.

Programs
--------

The kernel validates the HWX and its four host-built sections, places every
section in private mappings and binds a linked program's ``__DATA`` scratch to
kernel-owned memory. Operation records with a kernel table must bind the kernel
BAR to resource index 1007; legacy tag 2 is refused before LOAD because the
measured H17 firmware asserts on it.

Several programs may run in one firmware boot. The firmware has a direct
submission path that reuses the engine's current BAR context. If that context
belongs to a different program, a job can write through the earlier program's
output binding. This happens even after that program was terminated and
unloaded. Bit 0 of the EXECUTE flags word at offset 0x30 keeps a request off
the direct path and queues it for the full execution loop, which installs a
fresh BAR context. The transport sets that bit in its copy of the first EXECUTE
after any change of program or process, and after any LOAD, CREATE, TERMINATE
or UNLOAD, since firmware IDs may be reused. Later jobs of the same process
keep the direct path. The preload backend uses the same transport, but on the M2
the transport does not set the bit. There the session alone sets it, among
others for the first request after a change of program or bank.

The firmware frees each 2 MiB process pool after UNLOAD, often only during a
later program. The response is DVA|1 with zero length and handle. The memory
stays mapped, and a later request with the same tag and size gets it again. All
such allocations of one firmware boot together are limited to 384 MiB.
Duplicate, interior and unsolicited FREEs refuse.

Provenance
----------

Register and wire facts were taken from the supplied clean H16/H17 field
specifications and the measured H17 cold-boot and harness results. No private
implementation source or firmware bytes are included. The operation-record
geometry is also documented by the MIT-licensed public ``libane/ane_m2.c`` in
https://github.com/joshuaswarren/omarchy-ane. The H17 resource-index rule
overrides that older generation's kernel-tag convention.
