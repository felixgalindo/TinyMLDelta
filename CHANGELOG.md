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
  the flip; a mismatch returns `TMD_STATUS_ERR_INTEGRITY`. A `target_len`
  larger than the slot is rejected before anything is written. The Python
  reference applier checks both digests too.

### Removed

- `TMD_ALIGN_WRITE`, a config macro nothing used; `tmd_layout_t.write_block`
  replaces it.

### Fixed

- COPY/ADD patches corrupted the slot on NOR flash: the core programmed over
  the previous model without erasing it, and wrote unaligned lengths. The
  target digest was not checked, so the corrupted slot was activated.
- A positional chunk whose offset plus length wrapped past 2^32 passed the
  range check and was written into the active slot (RAW, RLE and LZ4). All
  range checks are now overflow-safe.
- With CRC32 compiled out (`TMD_NO_CHECK`), positional chunks that carried a
  CRC were misparsed, sometimes with success reported and wrong bytes written.
- The logging macro's local variable shadowed the functions' own `P`, so log
  arguments named `P` read the macro's copy (same value; no behaviour change).
- Lint and type findings in the Python code (unused imports and variables, a
  closure that did not bind its loop variable, one-line statements in the
  STM32L4 host tool).
- Builds with CRC32 or RLE compiled out declared variables they never used, so
  they failed with `-Werror`.
