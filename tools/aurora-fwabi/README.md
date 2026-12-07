# fwabi: firmware tables from facts files

Drivers for Apple coprocessors (ANE, AVE, DCP, GPU) carry per-firmware-build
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
