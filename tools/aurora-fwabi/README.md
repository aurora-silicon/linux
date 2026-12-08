# fwabi: firmware tables from facts files

Drivers for Apple coprocessors (ANE, AVE, DCP, GPU, ISP) carry per-firmware-build
tables: code pins, preload sizes, command sizes, method numbers. fwabi
computes these facts from each macOS restore image and writes them to a facts
file next to the driver. The generators here turn a facts file into the C or
Rust table the driver uses.

Phase 1 is equivalence: a generator's `--check` must reproduce the hand-written
table exactly before any table is replaced. The tests run under
`tools/asahi/run-host-tests.py` (suites `fwabi-*`). Each test has mutations
that must fail.

- `ane-fw-gen.py`: `drivers/accel/ane/ane-fw-facts.json` to the ANE code pins
  and preload fields (`ane_fw_platform.c`).
- `ave-fw-gen.py`: `drivers/media/platform/apple/ave/ave-fw-facts.json` to the
  build CRC defines (`ave.h`) and build rows (`ave-drv.c`); the check also
  covers variants that carry their sizes in `.fw_text_size`/`.fw_data_size`.
- `dcp-fw-gen.py`: `drivers/gpu/drm/apple/dcp-fw-facts.json` (method tags and
  payload sizes per firmware interface) to a method shape table; the check
  proves every tag in `iomfb_v27.c`'s 27.2 table is a method of that interface.
- `gpu-fw-gen.py`: `drivers/gpu/drm/asahi/gpu-fw-facts.json` (per firmware
  build and GPU: the 24-entry InitData allocation size table, the root
  version word, the main secondary kind) to Rust constants. The check binds
  each hand table to the fact it models (allocation arrays, version words, the
  u16 interface-version array, fixed-size structs) across `g17/fw/m5/`,
  `g18/fw/` and `g17/fw/initdata/v26b123.rs`. `--coverage` lists the facts no
  driver table carries yet (27.2: G17P, the T8140 work). A build marked
  `same_as` has the same interface as another (27.2.1 = 27.2).
- `isp-fw-gen.py`: `drivers/media/platform/apple/isp/isp-fw-facts.json` (the
  opcode the ISP firmware's own command table gives each command, and the
  size of the set-file-load command the macOS camera driver builds per
  release) checked against `isp-cmd.h`, the 0x14/0x18 set-file-load layout
  switch in `isp-cmd.c` and the release mapping in `isp_read_fw_version()`.
  The opcodes are the same in every ISP image from 12.4 to 27.2.1; the
  set-file-load command is 0x14 bytes (32-bit address) on 12.x and 0x18
  (64-bit) from 13.5 on. A release the driver does not admit is listed, not
  failed (it falls back to the 12.x layout, which such firmware refuses).

## Adding a release

`facts-update.py FACTS FRAGMENT` merges the facts an ingest emits for a new
build. A build with the same values as an earlier one is recorded as the same
interface (`also` for ANE/AVE, `same_as` for the GPU, the interface's `builds`
for DCP); new values are appended; a fragment that changes a released build
is refused (exit 2) and nothing is written. Run the generator's `--check`
after a merge: a new interface fails it until the driver table follows.

## IPSW sweep

`ipsw-sweep.json` is the result of running the whole chain (ingest, facts
merge, every generator check) on every macOS release the drivers support:
12.3 to 27.3 beta 1, 14 builds, from Apple's restore images, full OTAs (14.7+)
and debug kits. It records the value the ingest computed for each firmware
identity constant the drivers ship (DCP/PMP UUIDs, AVE CRCs, GPU digests, ANE
pins), the DCP method tags of each build, and the GPU allocation tables and
version words per build and chip. Report:
`traces/fwabi/20261208-ipsw-validation/README.md` on the swarm store.

`ipsw-sweep-check.py` (suite `fwabi-ipsw-sweep`) re-reads the constants from
the tree. It fails when a swept constant changes value, a DCP method table
names a tag that is not a method of a build it serves, or a matched GPU
allocation table or version word equals no computed one. A constant the
sweep has not seen, or a changed per-board loaded-image GPU digest (the
`LOADED` verdict: iBoot-written board values are hashed, so no restore image
reproduces it), is a warning; `--strict` makes warnings fail. Refresh the
file with the private sweep after a release; do not hand-edit it.

## Inventory

`inventory.py [--aura DIR] [--out FILE]` lists every firmware-version-dependent
table in the kernel (and an aura checkout) with its file and line, marked
GENERATED (a generator --check binds it), COMPUTED (fwabi computes it, the
driver still carries a hand copy), PLANNED (no stage yet, owner named) or
CANNOT (not in a restore image, reason named). GENERATED comes from the
generators' own bindings. `INVENTORY.md` is its output; rerun it after a
table moves. `inventory-tests.py` (suite `fwabi-inventory`) fails when a
generator binding is not seen or a rule stops matching.

## DCP payload sizes

`dcp-push-sizes.py BUILD` is the size half of the DCP check. It needs a build
directory that compiled `drivers/gpu/drm/apple/iomfb_v27.o` (arm64,
`CONFIG_DRM_APPLE`). It preprocesses that file with the build's own command
line, records every `dcp_push()`/`dcp_push_try()` call site (method handle,
constant input and output length, source line) in an ELF section, compiles
it, and compares each call of a 27.2 table method with the firmware's sizes
in `dcp-fw-facts.json`. No kernel change and no hardware are needed.

First run (27.2 facts, 46 call sites): 42 agree. The four that do not:

- `iomfb_template.c` `IOMFB_THUNK_INOUT(abort_swaps_dcp)`, A529: the driver
  pushes 20 bytes and expects 20 back; the 27.2 firmware method takes 8 and
  returns 4 (the `iomfb_abort_swaps_dcp_req_v26_6` shape). The first 8 bytes
  of the driver's request are the client address, and no caller reads the
  reply, so today it only over-sends.
- Three `dcpep_swap_submit` (A458) calls with the 7472-byte
  `dcp_swap_submit_req_v27_a407`: these run only with the J714s A407 table
  (`dcp->v27_a407`), not the 27.2 table, so the comparison does not apply.
