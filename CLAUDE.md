# TinyMLDelta — notes for coding agents

TinyMLDelta updates ML models on embedded devices by shipping a small binary
patch instead of the whole model. PatchGen (`cli/`, Python) builds a `.tmd`
patch from a base and a target model; the core (`runtime/`, C99) applies it on
the device into the inactive A/B slot and flips the active slot.

Read [CONTRIBUTING.md](CONTRIBUTING.md) for the quality bar and
[docs/implementation-roadmap.md](docs/implementation-roadmap.md) for planned work.

## Layout

| Path | What |
|------|------|
| `runtime/include/`, `runtime/src/` | The on-device core and its public headers. `tinymldelta_internal.h` is the wire format (specified in `docs/wire-format.md`); `tinymldelta_ports.h` is the platform interface. |
| `cli/` | PatchGen and the TFLite metadata helper. |
| `tests/python/` | pytest suite; `applier.py` is a pure-Python reference applier used as the oracle. |
| `tests/c/` | C unit tests, the integration and fault harnesses, and test ports in `tests/c/ports/`. |
| `zephyr/` | Zephyr module: Kconfig, the port (`src/tmd_port_zephyr.c`), ztest suite, `apply_staged` sample, partition layouts, the fixture generator. Tests run in CI's `zephyr` job only (native_sim needs Linux). |
| `tests/lint/`, `tests/size/`, `tests/fuzz/`, `tests/conformance/` | Lint and static-analysis script; Cortex-M4 code-size and peak-stack script and budgets; libFuzzer target and seed corpus; port-conformance program. |
| `examples/` | POSIX demo, ESP32 port, UNO Q demo, envelope and I/O-schema reference code. |
| `bench/` | Patch-size benchmarks. |
| `docs/` | Design notes, porting guide, roadmap; diagrams in `docs/diagrams/` as `.drawio.svg` (conventions in its README, checked by `tests/python/test_diagrams.py`). |

## Commands

```bash
tests/run_all.sh                    # every test suite; honours CC, CXX, MAKE, PY
SAN=1 tests/run_all.sh              # C tests under ASan and UBSan
tests/lint/run_lint.sh              # format check, ruff, mypy, clang-tidy, cppcheck
tests/size/measure_size.sh --check  # core size and peak stack on Cortex-M4 against tests/size/budget.txt
tests/fuzz/run_fuzz.sh 60           # fuzz the apply entry points (clang with libFuzzer)
```

Run the tests before and after a change, and report the counts.

## Rules

- Write the failing test first. Never weaken, skip or delete a test to get a
  green run.
- Core (`runtime/`): C99, no heap, no recursion, no VLAs, no platform headers,
  no RTOS or SDK dependency. Platform code goes through `tmd_ports_t`. New
  capabilities sit behind a `TMD_FEAT_*` flag. The strict warning set in
  `tests/c/common.sh` must stay clean with `-Werror`.
- Validate every length and offset read from a patch with arithmetic that
  cannot overflow, before use.
- Changing the wire format or `tmd_ports_t` affects every port and deployed
  device: call it out explicitly in the pull request, and update
  `docs/wire-format.md` for a wire-format change, or `docs/porting-guide.md`
  and `tests/conformance/` for a `tmd_ports_t` change.
- Every number in a document must come from a committed script, with the
  command next to it. `tests/python/test_readme_numbers.py` checks the
  README's patch-size and footprint tables; update them when it fails.
- Update the affected documentation and `CHANGELOG.md` in the same change.
- One logical change per commit; short lower-case imperative subjects.

## Never

- Commit git-ignored material, generated outputs, credentials, or
  customer or other third-party data.
- Name a company, product or customer as the motivation for a change; describe
  the technical need instead.
- Add network access to tests.
- Merge pull requests, tag releases, or push to other people's branches.
