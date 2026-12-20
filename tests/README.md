# Tests

Unit, integration, lint and size checks for TinyMLDelta. CI
(`.github/workflows/ci.yml`) runs the same scripts listed here, so any failure
can be reproduced locally.

## Layout

| Path | What |
|------|------|
| `python/` | pytest for PatchGen: diff/RLE/chunk-splitting units, atomic write, `--slot-size`, **LZ4**, **COPY/ADD** and **ONNX** round-trips (patch, apply, compare with target) |
| `python/test_format_copyadd.py` | The COPY/ADD format: varint encoding and malformed varints, round-trips with and without LZ4, each ADD encoding, LZ4 records within the window, the u16 record limit, size against positional chunks, and the validator and reference applier rejecting a bad CRC, header field, record or trailing bytes, and malformed metadata, an operator list's included, in either format |
| `python/test_metadata.py` | The TFLite metadata extractor on the committed models in `examples/posix/` (needs `tflite`) |
| `python/test_opset_list.py` | PatchGen's `--opset-list`: the tag from given pairs and from a TFLite target (one entry per code at its newest version, codes as TFLite reads them, as the operator hash reads them too), written with `--no-meta`, absent by default, refused for a non-TFLite target, without `tflite`, and for bad or too many pairs; `parse_metadata()`'s rule for the tag |
| `python/test_patchgen_meta.py` | PatchGen's metadata: derived from a TFLite target by default, explicit values, `--arena-factor 0`, `--no-meta`, `--auto-meta`, a non-TFLite target, no `tflite` package, an unreadable model |
| `python/applier.py` | Pure-Python reference applier used as the oracle: COPY/ADD (with the whole-patch CRC) and positional chunks (RAW, RLE, LZ4), with metadata, base and target digest checks; rejects old COPY/ADD, as the core does |
| `c/unit_tests.c` | Per-function C unit tests; reaches the core's `static` helpers by including the core source: range check, flash and memory CRC, the COPY/ADD block writer and its RLE fill, record varints, RLE length and streaming decode, LZ4 block decode, the metadata parser, required tags in every combination, guardrails, the operator list (its form, a subset, an operator or version the firmware lacks, no list, no port hook, a failed read, in pieces of 1), signature hook, the patch reader (short reads, failed reads, reads stopping at a region's end) |
| `c/run_unit_tests.sh` | Builds and runs the unit tests |
| `c/core_apply_harness.cpp` | Applies one patch, or two in a row (`--then`), through the real C core on a test port. Checks the expected status (`--expect`), that the source slot is never written, and that the active slot moves only on success; NOR options set the write block, an older model in the inactive slot, lenient programming and a failing flash operation. `--source staged:N` applies through `tmd_apply()` from a source that returns at most N bytes a read, checking that every read lies within the patch, and `--fail-read N` fails the Nth read |
| `c/run_core_tests.sh` | Drives the core byte-exact over identical, scattered, growth, shrink, RLE, >64 KB, insertion and LZ4 cases. Each case runs as a COPY/ADD patch on the NOR port built with the core's default features, at write blocks 1, 4 and 8 and with LZ4 over an older model, and on the RAM port (also with CRC32 compiled out); and as positional chunks on the RAM port. The COPY/ADD patches also apply through `tmd_apply()` at write block 8 from a staged source in pieces of 1, 7 and 1,025 bytes, and on a core with a 7-byte read buffer. Then two updates in a row, restarts after a flash failure part-way through a build, metadata (the TFLite schema version, PatchGen's default patch for a TFLite model, a build that requires tags, operator lists checked by the test port's `op_supported()` and skipped by a build without the check), and rejections: wrong base, guardrail, missing required tags, formats a build does not apply (old COPY/ADD, COPY/ADD without `TMD_FEAT_COPYADD`, positional patches on NOR), wrong target digest, oversized target, wrapping chunk ranges, a write block that does not divide the slot, flash failures, and crafted COPY/ADD patches: a bad whole-patch CRC, reserved flags and algo, malformed metadata, malformed varints and records, trailing bytes, LZ4 past the window, LZ4 lengths whose sum wraps past 2^32, ADD records in RAW, RLE and LZ4 that run past a `target_len` equal to the slot size, and a cursor short of or past `target_len`, each from memory and from a staged source; and builds that must not compile: an integrity option the core does not implement, and a required operator list (`TMD_REQUIRE_META` bit `0x80`) without the operator check. Staged only: positional and signed patches refused by `tmd_apply()`, and a read of the patch that fails in the header, the CRC pass and the build, then succeeds on a retry. `--no-writes` checks that a rejection came before any erase or program, `--writes` that a failure came during the build |
| `c/fault_harness.cpp` | Adversarial applies on the NOR port: every single-bit flip and every truncation of a valid COPY/ADD patch, as sent (rejected before any write) and with the trailer CRC recomputed (rejected, or exactly the target; a flip in the base digest rejected before any write); and power lost during each erase, program and flip, with the call not done and torn, then the patch applied again (the base or the target active after the loss, the target after the reapply, and the previous model untouched by a refused reapply). Every apply also gets the slot checks |
| `c/run_fault_tests.sh` | Runs every fault-harness mode on four COPY/ADD patches: COPY with RAW and RLE ADD records and metadata, growth, the committed TFLite models, and LZ4 (with the `lz4` package); power loss at write blocks 1 and 8, over an older model, and on lenient flash |
| `c/harness_common.h` | Status names, file reading, the staged patch source, and the checked apply shared by the harnesses and the fuzz target |
| `c/craft_patch.py` | Writes otherwise valid patches with one bad record or header field, for the rejection cases; three valid COPY/ADD patches that use every ADD encoding, a full LZ4 window and metadata tags the core skips; and an old COPY/ADD patch, which the core no longer applies |
| `c/ports/tmd_port_nor.h` | NOR-flash simulator port: sector erase, whole write blocks, each block programmed once between erases (or AND-programmed in lenient mode); counts erases and programs per sector; a failing erase or program call; power loss during a chosen erase, program or flip call, with the call not done or torn; with `TMD_FEAT_VERIFY_SIG`, a stand-in verifier that accepts every patch |
| `c/ports/tmd_port_ram.h` | RAM-backed test port, for positional patches, which rewrite bytes in place |
| `c/common.sh` | Shared compiler settings and the strict warning set |
| `lint/run_lint.sh` | Format check (clang-format, ruff format), ruff, mypy, clang-tidy and cppcheck |
| `size/measure_size.sh` | Core code size and peak stack on Cortex-M4 per feature configuration; `--check` fails over `size/budget.txt` |
| `size/stack_usage.py` | Peak stack from gcc's call graph (`-fcallgraph-info=su`): the deepest path from each entry point; fails on recursion, a frame that is not static, or a defined function whose frame size it cannot read |
| `size/budget.txt` | The largest allowed code size of each configuration (2,048 B for the defaults and 2,560 B with LZ4, and for the others a multiple of 256 B with 11% to 18% headroom over their size when the budget was set) and its largest allowed peak stack |
| `python/test_size_budget.py` | The budget check: within the committed budgets, over the code or the stack budget, a configuration without either, an unknown one, a stack without a bound, a missing size tool, and a malformed budget file (needs `arm-none-eabi-gcc`) |
| `python/test_zephyr_module.py` | The Zephyr module without Zephyr: the fixture matches its generator, every core option is mapped from Kconfig or listed as not, each mapping sets the macro its Kconfig prompt names, Kconfig defaults equal the core's, the partition layouts fit, native_sim's flash writes in 8-byte blocks |
| `python/test_stack_usage.py` | The peak-stack sum on small call graphs, one rule each (deepest path, calls not counted, recursion, dynamic frames, an unreadable frame size, a missing entry), then on the core (needs `arm-none-eabi-gcc`) |
| `python/test_diagrams.py` | The diagrams in `docs/diagrams/`: one `.drawio.svg` per diagram, with an uncompressed embedded source, plain-text labels and a white background, each shown in the README or a document; the wire-format diagram's numbers against PatchGen and `tinymldelta_internal.h`; the apply-flow diagram's statuses against those the core returns, step by step for the digest checks and the build |
| `python/test_readme_numbers.py` | The README's numbers: its patch-size table, the model and metadata sizes its prose gives and the demo output it shows, against PatchGen on the committed `examples/modelgen/` models (needs `tflite`); that `make_models.py` reproduces those models (needs the TensorFlow version `examples/modelgen/README.md` names); and its footprint table (code, data and peak stack) against `measure_size.sh` when the compiler is the version the README names (`README_FOOTPRINT_REQUIRED=1` makes another version a failure) |
| `fuzz/fuzz_apply.cpp` | libFuzzer target on the apply entry points (NOR port, default features and LZ4). Input: options, base, patch; an option recomputes the trailer CRC, and another also applies the patch through `tmd_apply()` from a staged source. Aborts on a failed slot check, a flash call the port refused, an unknown status, a success whose slot does not match the target digest, a staged read outside the patch, or a staged apply that ends differently from the apply from memory |
| `fuzz/make_corpus.py` | 56 deterministic seeds: PatchGen patches and every COPY/ADD case of `c/craft_patch.py` up to 64 KiB, most also applied from a staged source |
| `fuzz/run_fuzz.sh` | Replays the seeds without libFuzzer, or fuzzes for N seconds with clang's libFuzzer |
| `conformance/tmd_conformance.c` | Port-conformance program for any port, on its target or a host: interface, layout, active slot, CRC-32 (skipped when the optional hook is not set), erase, program and read, flip, and a full apply of a patch it builds; and, in three stages with a reset between each, that the flip survives a reset. See `docs/porting-guide.md` |
| `conformance/nor_main.cpp`, `conformance/posix_main.c` | Run it on the NOR test port (write block, lenient flash, no `crc32` hook, one injected port defect) and on the POSIX example port (also one persistence stage per process) |
| `conformance/run_conformance.sh` | Runs it on the NOR port at write blocks 1, 8 and 16, on lenient flash and without the `crc32` hook, and on the POSIX port, checking the number of checks that ran; the three persistence stages as three processes on the POSIX port, and a lost marker failing stage 2; then injects eight port defects, one at a time, and expects the check that covers each to fail |
| `run_all.sh` | Every test suite, as CI runs them (except valgrind) |

The two `examples/*/` reference implementations (`capability_envelope`,
`io_schema`) and the POSIX port (`examples/posix/`) also self-test: `make test`
exits non-zero on any unexpected result, and `run_all.sh` and CI run them. The
POSIX self-test applies a patch and its reverse to a temporary flash image and
checks the slot marker after each.

Current counts: 243 pytest, 120 C unit checks, 238 C integration cases, 32 fault
checks (20,882 corrupt patches and 160 power-loss cases), 56 fuzz seeds replayed,
19 conformance cases, 3 example self-tests. Counted with the `lz4` and `tflite` packages and
`arm-none-eabi-gcc` installed; without the compiler the 16 budget tests, the
core's peak-stack test and the README footprint test skip, and the footprint
test also skips unless the compiler is arm-none-eabi-gcc 14.2.1, as in CI.
The model test runs only with TensorFlow 2.21.0, which CI does not install.

## Run locally

First time:

```bash
pip install -r tests/requirements.txt lz4      # tests
pip install -r tests/requirements-lint.txt     # lint tools (cppcheck: package manager)
```

Then:

```bash
tests/run_all.sh                       # everything
SAN=1 tests/run_all.sh                 # C tests under ASan + UBSan
tests/lint/run_lint.sh                 # format check, lint and static analysis
tests/size/measure_size.sh --check     # sizes, peak stack and budgets; needs arm-none-eabi-gcc
tests/fuzz/run_fuzz.sh 60              # fuzz for 60 s; needs clang with libFuzzer
python -m pytest tests/python -q --cov --cov-config=tests/.coveragerc
```

All scripts honour `CC`, `CXX`, `MAKE` and `PY`; `CC` and `CXX` may contain
arguments, for example `CC="clang -isysroot <sdk>"`. Builds of the core and the C
tests always add C99 and the strict warning set from `c/common.sh` with
`-Werror`, even when you override `CFLAGS`. The example self-tests build with
their own Makefile flags (`-std=c99 -Wall -Wextra`).

## What CI runs

| Job | What |
|-----|------|
| `python-tests` | pytest with coverage (XML artifact) |
| `c-sanitizers` (gcc, clang) | unit tests, examples, core integration, fault and conformance tests under ASan + UBSan |
| `c-valgrind` | unit tests, examples, core integration, fault and conformance tests under valgrind (`--leak-check=full`) |
| `c-coverage` | unit, integration and fault tests built `--coverage`; gcovr HTML artifact; fails below 70% core line coverage |
| `lint` | `tests/lint/run_lint.sh` with every tool required |
| `c-32bit` | unit, integration, fault and conformance tests built `-m32`, so `size_t` is 32 bits as on the device |
| `size` | the core cross-compiled for Cortex-M4 in every configuration with the strict warnings; fails over a code or stack budget in `tests/size/budget.txt` or when the README's footprint table does not match |
| `zephyr` | in Zephyr's CI image, Zephyr v4.1.0: `zephyr/tests/apply` (ztest, with the conformance program) and `zephyr/samples/apply_staged` run by twister on `native_sim`, and built for the nRF52840 DK |
| `fuzz` | `fuzz/run_fuzz.sh 60`: libFuzzer with ASan and UBSan from the seed corpus; uploads any crash input |

## Notes

- valgrind is Linux-only; on macOS use `SAN=1` for memory checking.
- The C core tests do not need TensorFlow: base and target are arbitrary byte
  blobs, so they exercise the wire format and apply path directly.
