# Changelog

Notable changes to TinyMLDelta. Each pull request adds a line under
"Unreleased". The format follows [Keep a Changelog](https://keepachangelog.com/),
and releases will be tagged with a stated wire-format compatibility policy
(roadmap 6.3). Changes before this file existed are in the git history.

## Unreleased

### Added

- An operator check (roadmap 4.8): PatchGen's `--opset-list` writes a new
  metadata tag, `OPSET_LIST` (0x07), listing each TFLite builtin operator the
  target uses with its version, read from the model or given as
  `CODE:VERSION` pairs. A core built with `TMD_FEAT_OPSET_LIST` asks the
  port's new `op_supported()` about each entry before writing anything and
  refuses the patch with `TMD_STATUS_ERR_GUARDRAIL` at the first the firmware
  does not run. The Zephyr module maps it to `CONFIG_TINYMLDELTA_OPSET_LIST`.
  Off by default; patches carry the tag only when asked.
- A Zephyr module (roadmap 4.1), in `zephyr/`: Kconfig options for the core's
  build settings, a port whose slots are the devicetree partitions
  `tmd_slot_a` and `tmd_slot_b` and whose active slot is a settings record
  (NVS or ZMS backend; an unreadable record fails `tmd_zephyr_init()`),
  and `tmd_zephyr_apply_staged()` for a patch in a `tmd_staging` partition.
  A ztest suite, which also runs the port conformance program and its reset
  stages, and the
  `apply_staged` sample run on `native_sim` in CI's new `zephyr` job and
  build for the nRF52840 DK. They have not run on a board.
- Peak stack per build (roadmap 3.4): `tests/size/measure_size.sh` reports the
  deepest call path from `tmd_apply()` or `tmd_apply_patch_from_memory()`,
  summed from gcc's `-fcallgraph-info=su` by `tests/size/stack_usage.py`, in
  the README's footprint table, and `tests/size/budget.txt` gives each build a
  stack budget. A stack with no bound (recursion, or a frame that is not
  static or cannot be read) fails the check. A new build, LZ4 with
  positional chunks, is the deepest. CI's size job also runs the
  stack-measurement tests.
- `tmd_apply()` and `tmd_patch_src_t` (roadmap 4.2): the core reads the patch
  through a callback, a `TMD_READ_SZ` (default 64 B) buffer at a time, so a
  patch can be applied from a flash partition or a file without holding it in
  RAM. The callback may return fewer bytes than asked; 0 is a failed read
  (`TMD_STATUS_ERR_FLASH`). `tmd_apply_patch_from_memory()` is now a wrapper.
  `tmd_apply()` applies COPY/ADD patches only, and with `TMD_FEAT_VERIFY_SIG`
  refuses every patch, because `verify_patch()` takes the patch in memory. The
  POSIX demo applies its patch from the file this way.
- Tests for it. The C integration tests apply PatchGen's COPY/ADD cases (at
  write block 8) from a source that returns pieces of 1, 7 and 1,025 bytes, and
  every crafted COPY/ADD rejection, a guardrail, required metadata and an update
  sequence from one that returns pieces of 7 or 1; fail a read in the header,
  the CRC pass and the build, then apply the patch again; and build the core
  with a 7-byte read buffer and with signature verification. The other cases,
  and the fault-injection tests, apply from memory only. The harness checks that
  every read lies within the patch. The fuzz target applies an input both ways
  (option bit 3) and requires the same status and slot bytes. Unit tests
  cover the reader.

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
- `TMD_FEAT_LEGACY_CHUNKS` (default 0) compiles in the positional path and
  its RLE and LZ4 chunk decoders. Without it, the core rejects positional
  patches with `TMD_STATUS_ERR_UNSUPPORTED` before writing anything. Positional
  patches need RAM-like storage or a port that keeps a flash page in RAM. A
  build with neither apply path is an `#error`.
- The COPY/ADD format, specified in `docs/wire-format.md`, in PatchGen and the
  Python reference applier: COPY/ADD records with varint fields, ADD payloads
  in RAW, RLE or LZ4 (whichever is smallest), and one CRC-32 over the whole
  patch instead of a CRC per record. PatchGen keeps the record count within u16
  and re-parses each patch before writing it.
- The device core applies COPY/ADD patches (`TMD_FEAT_COPYADD`). It
  checks the length, the whole-patch CRC, `algo` and `flags` before anything
  else, then builds the inactive slot record by record, decoding RLE and (with
  `TMD_FEAT_LZ4TINY`) LZ4 ADD payloads into the slot writer. Without
  `TMD_FEAT_COPYADD` a COPY/ADD patch is rejected with
  `TMD_STATUS_ERR_UNSUPPORTED` before any flash write.
- `TMD_REQUIRE_META`, a mask of the metadata tags a patch must carry (bit N
  for tag N, 1 to 31; default 0). A patch without a required tag is rejected
  with `TMD_STATUS_ERR_GUARDRAIL` before anything is written.
- PatchGen `--no-meta`, which writes no derived metadata, and `--slot-size
  BYTES`, which refuses a base or target model larger than the device's slot
  and writes nothing.
- `tests/c/run_fault_tests.sh`, a corruption matrix and power-fail injection
  on the NOR test port. Every single-bit flip and every truncation of four
  COPY/ADD patches must be rejected before any write, or, with the trailer CRC
  recomputed, rejected or build exactly the target. Power lost during each
  erase, program and slot flip, with the call not done and torn, must leave
  the base or the target active, and applying the patch again must leave the
  target active. The core passed without changes. `run_all.sh` and the ASan,
  valgrind and coverage CI jobs run it.
- The NOR test port can cut the power during a chosen erase, program or flip
  call, and the shared harness code is in `tests/c/harness_common.h`.
- A code-size budget: `tests/size/budget.txt` gives each configuration of
  `measure_size.sh` its largest allowed code size (2,048 B for the defaults,
  2,560 B with LZ4), and `measure_size.sh --check` fails over it.
- A libFuzzer target on the apply entry point (`tests/fuzz/`), with a
  deterministic seed corpus. `run_all.sh` replays the seeds.
- CI jobs: the C tests built `-m32`; the Cortex-M4 cross-compile with the size
  budget; 60 seconds of fuzzing under ASan and UBSan.
- A port-conformance program (`tests/conformance/`) that any port can run on
  its target: it checks the layout, erase, program and read, the CRC-32 (if
  the port sets the optional hook), the slot flip and a full apply through
  the core, and, in three stages with a reset between each, that the flip
  survives a reset. `run_conformance.sh` runs it on the NOR test port and the
  POSIX example port and checks that it catches eight port defects and a lost
  marker; `run_all.sh` and the ASan, valgrind and 32-bit CI jobs run it.
- `docs/porting-guide.md`: what a port must provide, and how to check it with
  the conformance program.
- `tests/python/test_readme_numbers.py` checks the README's patch-size table
  against PatchGen on the committed demo models, and its footprint table
  against `measure_size.sh` with the compiler the README names. CI's size job
  fails when that compiler version changes, so the table gets measured again.
- Diagrams as `.drawio.svg` files, which GitHub shows and draw.io edits,
  embedded in the README (replacing its ASCII architecture sketch) and the
  docs: the apply flow and the wire format redrawn for COPY/ADD, a flash layout
  and storage budget and an update lifecycle added, the system-architecture and
  COPY/ADD diagrams updated, and the capability-envelope and I/O-schema
  diagrams converted unchanged. `tests/python/test_diagrams.py` checks that
  each embeds an uncompressed source, uses plain-text labels, has a white
  background and is shown in a document, and checks the wire-format diagram's
  numbers against the code.
- The POSIX demo's models (`examples/modelgen/base.tflite` and
  `target.tflite`) are committed, so the demo and the README's numbers do not
  depend on the TensorFlow version. `make_models.py` takes `--seed` (default
  0) and `--out-dir` and prints the TensorFlow version; the committed pair is
  what seed 0 gives with TensorFlow 2.21.0, byte for byte.
  `run_demo.sh --regen-models` makes new ones in `examples/posix/regen/`,
  leaving the committed pair alone, and the demo honors `MAKE`.

### Changed

- The core parses the patch header and positional chunk headers field by
  field, little-endian, instead of casting patch bytes to the packed structs,
  and reads the metadata, records, RLE pairs and LZ4 blocks through the patch
  reader. The code grows (README "Footprint"); the `legacy`, `posonly` and
  `log` budgets in `tests/size/budget.txt` are raised to match.
- `TMD_STATUS_ERR_FLASH` also reports a failed read of the patch source.
- The flash-layout, system-architecture, apply-flow and lifecycle diagrams
  show the patch staged in storage as well as in RAM.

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
- The COPY/ADD format is the default. The core defaults to `TMD_FEAT_COPYADD=1`
  and `TMD_FEAT_LEGACY_CHUNKS=0`, so a default build applies COPY/ADD patches
  and rejects positional ones; PatchGen writes COPY/ADD patches unless given
  `--format positional`. The ESP32 and STM32L4 examples apply COPY/ADD patches
  with the defaults. Code on Cortex-M4 (`tests/size/measure_size.sh`): 1,396 B
  with the defaults (positional defaults: 988 B), 1,668 B plus the 4,096 B LZ4
  window with `TMD_FEAT_LZ4TINY`, 1,932 B with positional chunks as well.
- The C integration tests run every case as a COPY/ADD patch on the NOR port
  built with the default features, and as positional chunks on the RAM port.
  clang-tidy checks a positional-only configuration in place of the NOR-flash
  one, which is now the default.
- The core checks `base_len` against the slot size in every build, not only
  where the base digest is checked.
- PatchGen derives the metadata TLVs from a TFLite target by default, when the
  `tflite` package is installed, and prints each TLV and where its value came
  from. For another file type, or without the package, it writes none and says
  why. `--auto-meta` now fails when it cannot derive them, and an unreadable
  TFLite file is an error. A patch for a TFLite target gains 22 bytes of
  metadata.
- The core rejects metadata with a standard tag of the wrong length or
  repeated, or that ends inside a TLV, with `TMD_STATUS_ERR_HDR`; it ignored
  them before. PatchGen's validator and the Python reference applier apply the
  same rules.
- Each guardrail runs when the patch carries its tag, whatever the value; an
  `OPSET_HASH` or `IO_HASH` of 0 was taken as absent. Core code on Cortex-M4
  with the defaults: 1,480 B, or 1,752 B with LZ4.
- `TMD_FIRMWARE_TFLM_ABI` defaults to 3, the TFLite schema version PatchGen
  writes for every current model. It was 1, which rejected them.
- `tests/requirements.txt` adds `tflite`, and CI's C jobs install it.
- The LZ4 decode window is one static buffer shared by positional chunks and
  ADD records.
- The LZ4 decoder bounds each literal and match length as its extension bytes
  add up. An ADD length is 32 bits, so a 16.8 MB record could otherwise wrap
  the sum past the window check.
- `TMD_USE_SHA256` and `TMD_USE_CMAC_CRC` are an `#error`. Neither is
  implemented, and a build with one compiled the whole-patch CRC and the
  digests out, so it checked nothing.
- README claims corrected (roadmap 3.3): the patch-size table now uses the
  committed models and the COPY/ADD format, and says the change is synthetic; a
  footprint table; what a patch does not save (flash wear, storage) and the
  storage it needs; the UNO Q demo applies patches on its Linux side, into
  RAM; the architecture sketch shows the COPY/ADD apply order; planned work
  links to the roadmap.
- `examples/posix/run_demo.sh` uses the committed models and starts each run
  with slot A active. `setup.sh` installs `tflite` instead of TensorFlow, and
  `cli/requirements.txt` adds `tflite`, without which PatchGen writes no
  guardrail metadata.

### Removed

- `examples/posix/--size` and `examples/posix/active_slot.txt`, generated files
  that were committed by mistake; `.gitignore` already listed both.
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
- The old COPY/ADD layout (a header with flag bit 0 set and bit 1 clear), which
  the COPY/ADD format replaced: its ADD payloads were RAW only, so compressible
  changes made it larger than positional chunks. The core rejects it with
  `TMD_STATUS_ERR_UNSUPPORTED` before any flash write, and the Python reference
  applier rejects it too. PatchGen no longer writes it: `--copy-add` exits with
  an error that says to drop the option.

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
- PatchGen's TFLite metadata extractor failed on every model, so `--auto-meta`
  wrote no metadata and printed "Auto-metadata unavailable". It used the
  tflite 1.x API, packed the I/O signature's `0xDEADBEEF` separator as a signed
  int, and called the FlatBuffers accessors without an index.
- The logging macro's local variable shadowed the functions' own `P`, so log
  arguments named `P` read the macro's copy (same value; no behaviour change).
- Lint and type findings in the Python code (unused imports and variables, a
  closure that did not bind its loop variable, one-line statements in the
  STM32L4 host tool).
- Builds with CRC32 or RLE compiled out declared variables they never used, so
  they failed with `-Werror`.
- The `scattered` C test case seeded its edits from Python's string hash, which
  changes per process, so it tested a different target on every run.
- The fault tests took any rejection as correct, so a core that made an
  unaligned or repeated flash write before rejecting a patch passed. They now
  fail when the test port refuses a flash call.
