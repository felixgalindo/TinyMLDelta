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

### Fixed

- The logging macro's local variable shadowed the functions' own `P`, so log
  arguments named `P` read the macro's copy (same value; no behaviour change).
- Lint and type findings in the Python code (unused imports and variables, a
  closure that did not bind its loop variable, one-line statements in the
  STM32L4 host tool).
- Builds with CRC32 or RLE compiled out declared variables they never used, so
  they failed with `-Werror`.
