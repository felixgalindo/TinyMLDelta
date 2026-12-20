# Changelog

Notable changes to TinyMLDelta. Each pull request adds a line under
"Unreleased". The format follows [Keep a Changelog](https://keepachangelog.com/),
and releases will be tagged with a stated wire-format compatibility policy
(roadmap 6.3). Changes before this file existed are in the git history.

## Unreleased

### Added

- Implementation roadmap rewritten as milestones M0–M6 (`docs/implementation-roadmap.md`).
- Lint and static analysis: ruff, mypy, clang-tidy and cppcheck through
  `tests/lint/run_lint.sh`, a CI lint job, and a pre-commit configuration.
- `tests/size/measure_size.sh`: core code and read-only data size on Cortex-M4 per
  feature configuration.
- `tests/c/run_unit_tests.sh` and shared compiler settings in `tests/c/common.sh`.
- Contributor documentation: rewritten `CONTRIBUTING.md`, `CLAUDE.md` for coding
  agents, pull request and issue templates, and this changelog.
- `tmd_layout_t.write_block`: the port reports its flash write-block size
  (0 means 1, so existing ports are unaffected).
- NOR-flash simulator test port (`tests/c/ports/tmd_port_nor.h`). The C
  integration tests run every COPY/ADD case on it at write blocks 1, 4 and 8,
  over an older model, and as two updates in a row, plus rejection cases built
  by `tests/c/craft_patch.py`.
- `make test` in `examples/posix/` (`selftest.sh`): applies a patch and its
  reverse on a temporary flash image and checks the slot marker after each.
  `tests/run_all.sh` and CI run it.
- C integration cases that apply a COPY/ADD patch again after a flash failure
  part-way through the build, as after a reset, and expect the target.
- `TMD_FEAT_LEGACY_CHUNKS` (default 1). Built with 0, the core rejects
  positional patches with `TMD_STATUS_ERR_UNSUPPORTED` before writing anything,
  and leaves out the positional path and the RLE and LZ4 decoders. NOR-flash
  ports should build with `TMD_FEAT_COPYADD=1 TMD_FEAT_LEGACY_CHUNKS=0`
  (1,152 B of code on Cortex-M4, no `.bss`, from `tests/size/measure_size.sh`). A build with neither apply path
  is an `#error`.
- PatchGen re-parses a COPY/ADD patch before writing it out
  (`validate_copyadd_file`), as it did for positional patches.
- The COPY/ADD format in PatchGen (`--format copyadd`) and the Python reference
  applier, specified in `docs/wire-format.md`: COPY/ADD records with varint
  fields, ADD payloads in RAW, RLE or LZ4 (whichever is smallest), and one
  CRC-32 over the whole patch instead of a CRC per record. PatchGen keeps the
  record count within u16 and re-parses each patch before writing it.
- The device core applies COPY/ADD patches when built with
  `TMD_FEAT_COPYADD=1`. It checks the length, the whole-patch CRC, `algo` and
  `flags` before anything else, then builds the inactive slot record by record,
  decoding RLE and (with `TMD_FEAT_LZ4TINY`) LZ4 ADD payloads into the slot
  writer. Code on Cortex-M4 for a NOR-flash build: 1,892 B, or 2,148 B with
  LZ4 (`tests/size/measure_size.sh`, which adds that configuration). Without
  `TMD_FEAT_COPYADD` a COPY/ADD patch is rejected with
  `TMD_STATUS_ERR_UNSUPPORTED` before any flash write.

### Changed

- `runtime/`, `tests/`, `cli/` and `bench/` are formatted with clang-format and
  ruff format, and the lint job and pre-commit check formatting.
- The core and the C tests build with a strict warning set and `-Werror`, and
  always as C99. clang-tidy checks three feature configurations with the same
  warnings.
- Test scripts honour `CC`, `CXX`, `MAKE` and `PY` instead of hard-coding tools.
- The RAM test port moved to `tests/c/ports/tmd_port_ram.h`.
- CI coverage uses gcovr, includes the unit tests, and fails below 70% core line
  coverage. The valgrind job also runs the unit tests.
- COPY/ADD builds erase the inactive slot first and write only whole, aligned
  write blocks in increasing address order, padding the last block with 0xFF.
  Each block is programmed once, so NOR flash needs no page cache in the port.
- Every apply reads the built slot back and checks the target digest before
  the flip; a mismatch returns `TMD_STATUS_ERR_INTEGRITY`. `TMD_NO_CHECK`
  builds and patches with no digest (algo 0) skip it. A `target_len`
  larger than the slot is rejected before anything is written. The Python
  reference applier checks both digests too.
- `TMD_FEAT_LOG` defaults to 0. The log strings were larger than the rest of
  the core; build with `-DTMD_FEAT_LOG=1` for diagnostics.
- `tinymldelta_ports.h` states the flip contract for `set_active_slot`: a true
  return is durable, and after a power loss during the call
  `get_active_slot()` must still return 0 or 1 without faulting.
- The POSIX port writes the slot marker to a temporary file, syncs it, and
  renames it over `active_slot.txt`, so the marker is never half written and a
  true return means it is on disk.
- The STM32L4 port reports a write block of 8. The ESP32 partition table no
  longer reserves a journal sector.
- PatchGen refuses `--lz4` with `--copy-add`; ADD payloads are RAW, so the
  option was ignored.
- The C integration tests build the NOR port without the positional path, as a
  NOR port should be built; clang-tidy and `measure_size.sh` add that
  configuration.
- The Python reference applier rejects an old COPY/ADD ADD payload that is not
  RAW, as the core does.
- The core checks `base_len` against the slot size in every build, not only
  where the base digest is checked.
- The LZ4 decode window is one static buffer shared by positional chunks and
  ADD records.
- The LZ4 decoder bounds each literal and match length as its extension bytes
  add up. An ADD length is 32 bits, so a 16.8 MB record could otherwise wrap
  the sum past the window check.
- `TMD_USE_SHA256` and `TMD_USE_CMAC_CRC` are an `#error`. Neither is
  implemented, and a build with one compiled the whole-patch CRC and the
  digests out, so it checked nothing.

### Removed

- `TMD_ALIGN_WRITE`, a config macro nothing used; `tmd_layout_t.write_block`
  replaces it.
- The per-chunk journal. The core wrote it for every chunk but never resumed
  from it, so it cost flash erases (a 4 KiB sector per chunk on the ESP32
  port) for nothing. Recovery needs no journal: the active slot is never
  written, and an interrupted update is applied again from the start.
  `TMD_FEAT_JOURNAL` now defaults to 0; the `journal_*` hooks and
  `tmd_journal_t` stay, unused, for resuming a staged apply (roadmap 4.2), and
  `tmd_layout_t.meta_addr`/`meta_size` are reserved. The POSIX, ESP32, STM32L4
  and UNO Q ports drop their journal code.

### Fixed

- COPY/ADD patches corrupted the slot on NOR flash: the core programmed over
  the previous model without erasing it, and wrote unaligned lengths. The
  target digest was not checked, so the corrupted slot was activated.
- A positional chunk whose offset plus length wrapped past 2^32 passed the
  range check and was written into the active slot (RAW, RLE and LZ4). All
  range checks are now overflow-safe.
- With CRC32 compiled out (`TMD_NO_CHECK`), positional chunks that carried a
  CRC were misparsed, sometimes with success reported and wrong bytes written.
- PatchGen dropped the metadata options (`--auto-meta`, `--req-arena`,
  `--tflm-abi`, `--opset-hash`, `--io-hash`) from COPY/ADD patches, so a COPY/ADD
  patch skipped every guardrail on the device.
- The logging macro's local variable shadowed the functions' own `P`, so log
  arguments named `P` read the macro's copy (same value; no behaviour change).
- Lint and type findings in the Python code (unused imports and variables, a
  closure that did not bind its loop variable, one-line statements in the
  STM32L4 host tool).
- Builds with CRC32 or RLE compiled out declared variables they never used, so
  they failed with `-Werror`.
